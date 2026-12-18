// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/soc/qcom,gpr.h>

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/soc/qcom/apr.h>
#include <linux/wait.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include "audioreach.h"
#include "q6apm.h"
#include "aw_pair.h"

/* OOB command tokens use the timestamp/high-token half of the 32-bit space.
 * Normal graph data tokens also use bits 31:16 (length/timestamp), so OOB
 * matching must additionally require an OOB response opcode. */
#define Q6APM_OOB_TOKEN_FLAG	0x80000000u
#define Q6APM_OOB_MAX_ORPHANS	2

static struct q6apm_oob *q6apm_find_oob(struct q6apm *apm, u32 token);

static void q6apm_oob_quarantine(struct q6apm *apm, struct q6apm_oob *oob)
{
	if (!oob->quarantined) {
		oob->quarantined = true;
		atomic_inc(&apm->oob_orphans);
	}
}

/* Graph Management */
struct apm_graph_mgmt_cmd {
	struct apm_module_param_data param_data;
	uint32_t num_sub_graphs;
	uint32_t sub_graph_id_list[];
} __packed;

#define APM_GRAPH_MGMT_PSIZE(p, n) ALIGN(struct_size(p, sub_graph_id_list, n), 8)

/* Published only while this ADSP protection domain is bound and ready. */
static bool spf_ready;

/* Private allocation wrapper: struct q6apm_graph layout stays ABI-identical. */
struct q6apm_graph_obj {
	struct q6apm_graph graph;
	refcount_t ref;
	struct audioreach_graph *ar_graph; /* owned ref until wrapper final put */
};

static void q6apm_put_audioreach_graph(struct kref *ref);

/* Serialize graph lookup/open/close and the final CLOSE decision.  This is
 * distinct from apm->lock, which is never held across a sync APM command. */
static DEFINE_MUTEX(q6apm_graph_lifecycle_lock);

static void sp_quiesce(struct q6apm *apm, unsigned int id);
static void sp_backend_started(struct q6apm *apm);
static void sp_poll(struct work_struct *work);
static DECLARE_DELAYED_WORK(sp_work, sp_poll);

static void q6apm_graph_put(struct q6apm_graph *graph)
{
	struct q6apm_graph_obj *obj = container_of(graph, struct q6apm_graph_obj, graph);

	if (refcount_dec_and_test(&obj->ref)) {
		if (obj->ar_graph)
			kref_put(&obj->ar_graph->refcount, q6apm_put_audioreach_graph);
		kfree(obj);
	}
}

DEFINE_MUTEX(q6apm_oob_call_lock);
atomic_t q6apm_oob_removed = ATOMIC_INIT(0);
static LIST_HEAD(q6apm_oob_isolated);
static DEFINE_SPINLOCK(q6apm_oob_isolated_lock);
static atomic_t q6apm_oob_isolated_count = ATOMIC_INIT(0);

int q6apm_send_cmd_sync(struct q6apm *apm, const struct gpr_pkt *pkt,
			uint32_t rsp_opcode)
{
	gpr_device_t *gdev = apm->gdev;

	return audioreach_send_cmd_sync(&gdev->dev, gdev, &apm->result, &apm->lock,
					NULL, &apm->wait, pkt, rsp_opcode);
}

static struct audioreach_graph *
q6apm_get_audioreach_graph_locked(struct q6apm *apm, uint32_t graph_id)
{
	struct audioreach_graph_info *info;
	struct audioreach_graph *graph;
	int id;

	mutex_lock(&apm->lock);
	graph = idr_find(&apm->graph_idr, graph_id);
	if (graph)
		kref_get(&graph->refcount);
	mutex_unlock(&apm->lock);

	if (graph)
		return graph;

	info = idr_find(&apm->graph_info_idr, graph_id);

	if (!info)
		return ERR_PTR(-ENODEV);

	graph = kzalloc_obj(*graph);
	if (!graph)
		return ERR_PTR(-ENOMEM);

	graph->apm = apm;
	graph->info = info;
	graph->id = graph_id;

	graph->graph = audioreach_alloc_graph_pkt(apm, info);
	if (IS_ERR(graph->graph)) {
		void *err = graph->graph;

		kfree(graph);
		return ERR_CAST(err);
	}

	kref_init(&graph->refcount);

	mutex_lock(&apm->lock);
	id = idr_alloc(&apm->graph_idr, graph, graph_id, graph_id + 1, GFP_KERNEL);
	if (id < 0) {
		dev_err(apm->dev, "Unable to allocate graph id (%d)\n", graph_id);
		kfree(graph->graph);
		kfree(graph);
		mutex_unlock(&apm->lock);
		return ERR_PTR(id);
	}
	mutex_unlock(&apm->lock);

	{
		int ret = q6apm_send_cmd_sync(apm, graph->graph, 0);

		if (ret) {
			mutex_lock(&apm->lock);
			idr_remove(&apm->graph_idr, graph->id);
			mutex_unlock(&apm->lock);
			kfree(graph->graph);
			kfree(graph);
			return ERR_PTR(ret);
		}
	}

	return graph;
}

static int audioreach_graph_mgmt_cmd(struct audioreach_graph *graph, uint32_t opcode)
{
	struct audioreach_graph_info *info = graph->info;
	int num_sub_graphs = info->num_sub_graphs;
	struct apm_module_param_data *param_data;
	struct apm_graph_mgmt_cmd *mgmt_cmd;
	struct audioreach_sub_graph *sg;
	struct q6apm *apm = graph->apm;
	int i = 0, payload_size = APM_GRAPH_MGMT_PSIZE(mgmt_cmd, num_sub_graphs);

	struct gpr_pkt *pkt __free(kfree) = audioreach_alloc_apm_cmd_pkt(payload_size, opcode, 0);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	mgmt_cmd = (void *)pkt + GPR_HDR_SIZE + APM_CMD_HDR_SIZE;

	mgmt_cmd->num_sub_graphs = num_sub_graphs;

	param_data = &mgmt_cmd->param_data;
	param_data->module_instance_id = APM_MODULE_INSTANCE_ID;
	param_data->param_id = APM_PARAM_ID_SUB_GRAPH_LIST;
	param_data->param_size = sizeof(u32) * (1 + num_sub_graphs);

	list_for_each_entry(sg, &info->sg_list, node)
		mgmt_cmd->sub_graph_id_list[i++] = sg->sub_graph_id;

	return q6apm_send_cmd_sync(apm, pkt, 0);
}

static void q6apm_remove_graph_idr_locked(struct audioreach_graph *graph)
{
	struct q6apm *apm = graph->apm;

	mutex_lock(&apm->lock);
	idr_remove(&apm->graph_idr, graph->id);
	mutex_unlock(&apm->lock);
}

static void q6apm_put_audioreach_graph(struct kref *ref)
{
	struct audioreach_graph *graph = container_of(ref, struct audioreach_graph, refcount);

	/* IDR removal and CLOSE happen under the lifecycle lock at the last
	 * logical close; a draining old wrapper must not remove a newly
	 * reopened graph that has the same graph_id. */
	kfree(graph->graph);
	kfree(graph);
}

static void q6apm_release_ar_graph_locked(struct audioreach_graph *graph)
{
	if (graph->open_count == 0) {
		audioreach_graph_mgmt_cmd(graph, APM_CMD_GRAPH_CLOSE);
		q6apm_remove_graph_idr_locked(graph);
	}
	kref_put(&graph->refcount, q6apm_put_audioreach_graph);
}

static void q6apm_abort_graph_locked(struct q6apm_graph *graph)
{
	struct q6apm_graph_obj *obj = container_of(graph, struct q6apm_graph_obj, graph);

	if (obj->ar_graph && obj->ar_graph->open_count == 0) {
		audioreach_graph_mgmt_cmd(obj->ar_graph, APM_CMD_GRAPH_CLOSE);
		q6apm_remove_graph_idr_locked(obj->ar_graph);
	}
	q6apm_graph_put(graph);
}


static int q6apm_get_apm_state(struct q6apm *apm)
{
	struct gpr_pkt *pkt __free(kfree) = NULL;
	unsigned long start = jiffies;
	int attempt, ret;

	/* PDR UP can precede APM registration with GPR. Like GSL, send a
	 * header-only request and poll until the actual four-byte READY reply.
	 * A basic EFAILED reply during registration is not an SPF state.
	 */
	pkt = audioreach_alloc_apm_pkt(0, APM_CMD_GET_SPF_STATE, 0,
				       GPR_APM_MODULE_IID);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	for (attempt = 1; attempt <= 50; attempt++) {
		ret = gpr_send_pkt(apm->gdev, pkt);
		if (ret < 0 && ret != -EAGAIN)
			return ret;
		if (wait_event_timeout(apm->wait,
				       READ_ONCE(apm->state) == APM_SPF_STATE_READY,
				       msecs_to_jiffies(100))) {
			dev_info(apm->dev, "SPF ready after %d queries (%u ms)\n",
				 attempt, jiffies_to_msecs(jiffies - start));
			return 0;
		}
	}
	return -ETIMEDOUT;
}

bool q6apm_is_adsp_ready(void)
{
	return READ_ONCE(spf_ready);
}
EXPORT_SYMBOL_GPL(q6apm_is_adsp_ready);

static struct audioreach_module *__q6apm_find_module_by_mid(struct q6apm *apm,
						    struct audioreach_graph_info *info,
						    uint32_t mid)
{
	struct audioreach_container *container;
	struct audioreach_sub_graph *sgs;
	struct audioreach_module *module;

	list_for_each_entry(sgs, &info->sg_list, node) {
		list_for_each_entry(container, &sgs->container_list, node) {
			list_for_each_entry(module, &container->modules_list, node) {
				if (mid == module->module_id)
					return module;
			}
		}
	}

	return NULL;
}

int q6apm_graph_media_format_shmem(struct q6apm_graph *graph,
				   struct audioreach_module_config *cfg)
{
	struct audioreach_module *module;

	if (cfg->direction == SNDRV_PCM_STREAM_CAPTURE) {
		module = q6apm_find_module_by_mid(graph, MODULE_ID_SH_MEM_PUSH_MODE);
		if (!module)
			module = q6apm_find_module_by_mid(graph, MODULE_ID_RD_SHARED_MEM_EP);
	} else {
		module = q6apm_find_module_by_mid(graph, MODULE_ID_SH_MEM_PULL_MODE);
		if (!module)
			module = q6apm_find_module_by_mid(graph, MODULE_ID_WR_SHARED_MEM_EP);
	}

	if (!module) {
		dev_err(graph->dev, "No SHMEM module found in graph\n");
		return -ENODEV;
	}

	return audioreach_set_media_format(graph, module, cfg);
}
EXPORT_SYMBOL_GPL(q6apm_graph_media_format_shmem);

static int __q6apm_map_memory_fixed_region(struct device *dev, unsigned int graph_id,
					   phys_addr_t phys, size_t sz, bool is_pos_buf)
{
	struct audioreach_graph_info *info;
	struct q6apm *apm = dev_get_drvdata(dev->parent);
	struct apm_shared_map_region_payload *mregions;
	struct apm_cmd_shared_mem_map_regions *cmd;
	int payload_size = sizeof(*cmd) + (sizeof(*mregions));
	uint32_t buf_sz;
	void *p;
	uint32_t pos_mask = is_pos_buf ? APM_MMAP_TOKEN_MAP_TYPE_POS_BUF : 0;
	struct gpr_pkt *pkt __free(kfree) = audioreach_alloc_apm_cmd_pkt(payload_size,
					APM_CMD_SHARED_MEM_MAP_REGIONS, (graph_id | pos_mask));

	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	info = idr_find(&apm->graph_info_idr, graph_id);
	if (!info)
		return -ENODEV;

	if (is_pos_buf) {
		if (info->pos_buf_mem_map_handle)
			return 0;
	} else {
		if (info->mem_map_handle)
			return 0;
	}

	/* DSP expects size should be aligned to 4K */
	buf_sz = ALIGN(sz, 4096);

	p = (void *)pkt + GPR_HDR_SIZE;
	cmd = p;
	cmd->mem_pool_id = APM_MEMORY_MAP_SHMEM8_4K_POOL;
	cmd->num_regions = 1;
	if (is_pos_buf)
		cmd->property_flag = 0x2;
	else
		cmd->property_flag = 0x0;

	mregions = p + sizeof(*cmd);

	mregions->shm_addr_lsw = lower_32_bits(phys);
	mregions->shm_addr_msw = upper_32_bits(phys);
	mregions->mem_size_bytes = buf_sz;

	return q6apm_send_cmd_sync(apm, pkt, APM_CMD_RSP_SHARED_MEM_MAP_REGIONS);
}

int q6apm_map_pos_buffer(struct device *dev, unsigned int graph_id, phys_addr_t phys, size_t sz)
{
	return __q6apm_map_memory_fixed_region(dev, graph_id, phys, sz, true);
}
EXPORT_SYMBOL_GPL(q6apm_map_pos_buffer);

int q6apm_map_memory_fixed_region(struct device *dev, unsigned int graph_id,
				  phys_addr_t phys, size_t sz)
{
	return __q6apm_map_memory_fixed_region(dev, graph_id, phys, sz, false);
}
EXPORT_SYMBOL_GPL(q6apm_map_memory_fixed_region);

int q6apm_alloc_fragments(struct q6apm_graph *graph, unsigned int dir, phys_addr_t phys,
				size_t period_sz, unsigned int periods)
{
	struct audioreach_graph_data *data;
	struct audio_buffer *buf;
	int cnt;

	if (dir == SNDRV_PCM_STREAM_PLAYBACK)
		data = &graph->rx_data;
	else
		data = &graph->tx_data;

	mutex_lock(&graph->lock);

	data->dsp_buf = 0;

	if (data->buf) {
		mutex_unlock(&graph->lock);
		return 0;
	}

	buf = kzalloc_objs(struct audio_buffer, periods);
	if (!buf) {
		mutex_unlock(&graph->lock);
		return -ENOMEM;
	}

	if (dir == SNDRV_PCM_STREAM_PLAYBACK)
		data = &graph->rx_data;
	else
		data = &graph->tx_data;

	data->buf = buf;

	buf[0].phys = phys;
	buf[0].size = period_sz;

	for (cnt = 1; cnt < periods; cnt++) {
		if (period_sz > 0) {
			buf[cnt].phys = buf[0].phys + (cnt * period_sz);
			buf[cnt].size = period_sz;
		}
	}
	data->num_periods = periods;

	mutex_unlock(&graph->lock);

	return 0;
}
EXPORT_SYMBOL_GPL(q6apm_alloc_fragments);

static int __q6apm_unmap_memory_fixed_region(struct device *dev, unsigned int graph_id,
					     bool is_pos_buf)
{
	struct apm_cmd_shared_mem_unmap_regions *cmd;
	struct q6apm *apm = dev_get_drvdata(dev->parent);
	struct audioreach_graph_info *info;
	uint32_t mem_map_handle;
	struct gpr_pkt *pkt __free(kfree) = audioreach_alloc_apm_cmd_pkt(sizeof(*cmd),
						APM_CMD_SHARED_MEM_UNMAP_REGIONS, graph_id);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	info = idr_find(&apm->graph_info_idr, graph_id);
	if (!info)
		return -ENODEV;

	if (is_pos_buf) {
		if (!info->pos_buf_mem_map_handle)
			return 0;
		mem_map_handle = info->pos_buf_mem_map_handle;
	} else {

		if (!info->mem_map_handle)
			return 0;
		mem_map_handle = info->mem_map_handle;
	}

	cmd = (void *)pkt + GPR_HDR_SIZE;
	cmd->mem_map_handle = mem_map_handle;

	return q6apm_send_cmd_sync(apm, pkt, APM_CMD_SHARED_MEM_UNMAP_REGIONS);
}

int q6apm_unmap_memory_fixed_region(struct device *dev, unsigned int graph_id)
{
	return __q6apm_unmap_memory_fixed_region(dev, graph_id, false);
}
EXPORT_SYMBOL_GPL(q6apm_unmap_memory_fixed_region);

int q6apm_unmap_pos_buffer(struct device *dev, unsigned int graph_id)
{
	return __q6apm_unmap_memory_fixed_region(dev, graph_id, true);
}
EXPORT_SYMBOL_GPL(q6apm_unmap_pos_buffer);


#define Q6APM_OOB_SID_MASK	0xF

static int q6apm_oob_dai_match(struct device *dev, const void *data)
{
	return dev->of_node &&
	       of_device_is_compatible(dev->of_node, "qcom,q6apm-dais");
}

int q6apm_oob_map(struct q6apm *apm, struct q6apm_oob *oob, size_t size)
{
	struct of_phandle_args args;
	struct device *dai;
	dma_addr_t dma_addr;
	u32 sid;
	int rc;
	struct apm_cmd_shared_mem_map_regions *cmd;
	struct apm_shared_map_region_payload *region;
	struct gpr_pkt *pkt;
	int payload_size, ret;
	unsigned long left;

	if (!apm || !oob || !size)
		return -EINVAL;
	if (atomic_read(&apm->oob_orphans) +
	    atomic_read(&q6apm_oob_isolated_count) >= Q6APM_OOB_MAX_ORPHANS)
		return -EBUSY;
	dai = device_find_child(apm->dev, NULL, q6apm_oob_dai_match);
	if (!dai)
		return -EPROBE_DEFER;
	rc = of_parse_phandle_with_fixed_args(dai->of_node, "iommus", 1, 0, &args);
	if (rc < 0) {
		put_device(dai);
		return -ENODEV;
	}
	sid = args.args[0] & Q6APM_OOB_SID_MASK;
	of_node_put(args.np);
	if (!sid) {
		put_device(dai);
		return -ENODEV;
	}
	oob->dma_dev = dai;
	oob->sid = sid;
	oob->size = ALIGN(size, 4096);
	oob->buf = dma_alloc_coherent(dai, oob->size, &dma_addr, GFP_KERNEL);
	if (!oob->buf) {
		put_device(dai);
		oob->dma_dev = NULL;
		return -ENOMEM;
	}
	oob->dma_addr = dma_addr;
	oob->phys = dma_addr;
	oob->phys |= ((dma_addr_t)(sid & Q6APM_OOB_SID_MASK)) << 32;
	memset(oob->buf, 0, oob->size);
	dma_wmb();
	init_completion(&oob->map_done);
	init_completion(&oob->set_done);
	init_completion(&oob->unmap_done);
	oob->map_token = Q6APM_OOB_TOKEN_FLAG | atomic_inc_return(&apm->oob_seq);
	spin_lock(&apm->oob_lock);
	list_add_tail(&oob->node, &apm->oob_list);
	spin_unlock(&apm->oob_lock);
	oob->dsp_owned = true;   /* MAP is about to be sent; DSP may own it */

	payload_size = sizeof(*cmd) + sizeof(*region);
	pkt = audioreach_alloc_apm_cmd_pkt(payload_size,
					   APM_CMD_SHARED_MEM_MAP_REGIONS,
					   oob->map_token);
	if (IS_ERR(pkt)) {
		ret = PTR_ERR(pkt);
		oob->dsp_owned = false;
		return ret;
	}
	cmd = (void *)pkt + GPR_HDR_SIZE;
	cmd->mem_pool_id = APM_MEMORY_MAP_SHMEM8_4K_POOL;
	cmd->num_regions = 1;
	cmd->property_flag = 0;
	region = (void *)(cmd + 1);
	region->shm_addr_lsw = lower_32_bits(oob->phys);
	region->shm_addr_msw = upper_32_bits(oob->phys);
	region->mem_size_bytes = oob->size;
	ret = gpr_send_pkt(apm->gdev, pkt);
	kfree(pkt);
	if (ret < 0) {
		oob->dsp_owned = false;   /* MAP was not sent */
		return ret;
	}
	left = wait_for_completion_timeout(&oob->map_done, msecs_to_jiffies(1000));
	if (!left) {
		oob->map_timed_out = true;
		q6apm_oob_quarantine(apm, oob);
		return -ETIMEDOUT;   /* DSP may own; caller must not free */
	}
	if (oob->map_failed) {
		oob->dsp_owned = false;   /* only explicit DSP failure may free */
		dev_info(apm->dev, "q6apm_oob: map handle=%#x size=%zu owned=%d token=%#x rc=%d\n",
			 oob->handle, oob->size, oob->dsp_owned, oob->map_token, -EIO);
		return -EIO;
	}
	if (!oob->handle) {
		oob->map_timed_out = true;
		q6apm_oob_quarantine(apm, oob);
		dev_info(apm->dev, "q6apm_oob: map ambiguous handle=0 size=%zu owned=%d token=%#x\n",
			 oob->size, oob->dsp_owned, oob->map_token);
		return -ETIMEDOUT;
	}
	dev_info(apm->dev, "q6apm_oob: map handle=%#x size=%zu owned=%d token=%#x rc=0\n",
		 oob->handle, oob->size, oob->dsp_owned, oob->map_token);
	return 0;
}

int q6apm_oob_unmap(struct q6apm *apm, struct q6apm_oob *oob)
{
	struct apm_cmd_shared_mem_unmap_regions *cmd;
	struct gpr_pkt *pkt;
	int ret;
	unsigned long left;

	if (!apm || !oob || !oob->dsp_owned)
		return 0;
	oob->unmap_token = Q6APM_OOB_TOKEN_FLAG | atomic_inc_return(&apm->oob_seq);
	reinit_completion(&oob->unmap_done);
	pkt = audioreach_alloc_apm_cmd_pkt(sizeof(*cmd),
					   APM_CMD_SHARED_MEM_UNMAP_REGIONS,
					   oob->unmap_token);
	if (IS_ERR(pkt)) {
		q6apm_oob_quarantine(apm, oob);
		return PTR_ERR(pkt);
	}
	cmd = (void *)pkt + GPR_HDR_SIZE;
	cmd->mem_map_handle = oob->handle;
	ret = gpr_send_pkt(apm->gdev, pkt);
	kfree(pkt);
	if (ret < 0) {
		q6apm_oob_quarantine(apm, oob);
		return ret;
	}
	left = wait_for_completion_timeout(&oob->unmap_done, msecs_to_jiffies(1000));
	if (!left || oob->unmap_failed) {
		oob->unmap_timed_out = true;
		q6apm_oob_quarantine(apm, oob);
		if (oob->unmap_failed)
			return -EIO;
		return -ETIMEDOUT;   /* DSP still owns; NEVER free/reuse */
	}
	oob->dsp_owned = false;
	dev_info(apm->dev, "q6apm_oob: unmap handle=%#x owned=%d token=%#x status=%d rc=0\n",
		 oob->handle, oob->dsp_owned, oob->unmap_token, oob->unmap_status);
	if (oob->quarantined) {
		oob->quarantined = false;
		atomic_dec(&apm->oob_orphans);
	}
	return q6apm_oob_free(apm, oob);
}

int q6apm_oob_set_cfg(struct q6apm *apm, struct q6apm_oob *oob,
		      const void *payload, size_t len)
{
	struct apm_cmd_header *h;
	struct gpr_pkt *pkt;
	int ret;

	if (!apm || !oob || !oob->dsp_owned || !oob->handle || !payload || !len ||
	    len > oob->size)
		return -EINVAL;
	oob->set_token = Q6APM_OOB_TOKEN_FLAG | atomic_inc_return(&apm->oob_seq);
	oob->set_failed = false;
	reinit_completion(&oob->set_done);
	pkt = audioreach_alloc_apm_cmd_pkt(0, APM_CMD_SET_CFG,
					   oob->set_token);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);
	h = (void *)pkt + GPR_HDR_SIZE;
	h->payload_address_lsw = lower_32_bits(oob->phys);
	h->payload_address_msw = upper_32_bits(oob->phys);
	h->mem_map_handle = oob->handle;
	h->payload_size = len;
	memcpy(oob->buf, payload, len);
	dma_wmb();
	ret = gpr_send_pkt(apm->gdev, pkt);
	kfree(pkt);
	if (ret < 0)
		return ret;
	if (!wait_for_completion_timeout(&oob->set_done, msecs_to_jiffies(1000))) {
		oob->set_timed_out = true;
		q6apm_oob_quarantine(apm, oob);
		dev_info(apm->dev, "q6apm_oob: set handle=%#x len=%zu owned=%d token=%#x rc=%d\n",
			 oob->handle, len, oob->dsp_owned, oob->set_token, -ETIMEDOUT);
		return -ETIMEDOUT;
	}
	if (oob->set_failed)
		q6apm_oob_quarantine(apm, oob);
	dev_info(apm->dev, "q6apm_oob: set handle=%#x len=%zu owned=%d token=%#x rc=%d\n",
		 oob->handle, len, oob->dsp_owned, oob->set_token,
		 oob->set_failed ? -EIO : 0);
	return oob->set_failed ? -EIO : 0;
}

int q6apm_oob_free(struct q6apm *apm, struct q6apm_oob *oob)
{
	if (!apm || !oob)
		return -EINVAL;
	if (oob->dsp_owned)
		return -EBUSY;   /* late/timeout isolation: no free, no reuse */
	if (!oob->buf)
		return 0;
	spin_lock(&apm->oob_lock);
	list_del_init(&oob->node);
	spin_unlock(&apm->oob_lock);
	dma_free_coherent(oob->dma_dev, oob->size, oob->buf, oob->dma_addr);
	if (oob->dma_dev)
		put_device(oob->dma_dev);
	oob->dma_dev = NULL;
	oob->buf = NULL;
	oob->size = 0;
	return 0;
}

void q6apm_oob_put(struct q6apm_oob *oob)
{
	if (oob && refcount_dec_and_test(&oob->ref))
		kfree(oob);
}

int q6apm_free_fragments(struct q6apm_graph *graph, unsigned int dir)
{
	audioreach_graph_free_buf(graph);

	return 0;
}
EXPORT_SYMBOL_GPL(q6apm_free_fragments);

int q6apm_remove_initial_silence(struct device *dev, struct q6apm_graph *graph, uint32_t samples)
{
	struct audioreach_module *module;

	module = q6apm_find_module_by_mid(graph, MODULE_ID_PLACEHOLDER_DECODER);
	if (!module)
		return -ENODEV;

	return audioreach_send_u32_param(graph, module, PARAM_ID_REMOVE_INITIAL_SILENCE, samples);
}
EXPORT_SYMBOL_GPL(q6apm_remove_initial_silence);

int q6apm_remove_trailing_silence(struct device *dev, struct q6apm_graph *graph, uint32_t samples)
{
	struct audioreach_module *module;

	module = q6apm_find_module_by_mid(graph, MODULE_ID_PLACEHOLDER_DECODER);
	if (!module)
		return -ENODEV;

	return audioreach_send_u32_param(graph, module, PARAM_ID_REMOVE_TRAILING_SILENCE, samples);
}
EXPORT_SYMBOL_GPL(q6apm_remove_trailing_silence);

int q6apm_enable_compress_module(struct device *dev, struct q6apm_graph *graph, bool en)
{
	struct audioreach_module *module;

	module = q6apm_find_module_by_mid(graph, MODULE_ID_PLACEHOLDER_DECODER);
	if (!module)
		return -ENODEV;

	return audioreach_send_u32_param(graph, module, PARAM_ID_MODULE_ENABLE, en);
}
EXPORT_SYMBOL_GPL(q6apm_enable_compress_module);

int q6apm_set_real_module_id(struct device *dev, struct q6apm_graph *graph,
			     uint32_t codec_id)
{
	struct audioreach_module *module;
	uint32_t module_id;

	module = q6apm_find_module_by_mid(graph, MODULE_ID_PLACEHOLDER_DECODER);
	if (!module)
		return -ENODEV;

	switch (codec_id) {
	case SND_AUDIOCODEC_MP3:
		module_id = MODULE_ID_MP3_DECODE;
		break;
	case SND_AUDIOCODEC_AAC:
		module_id = MODULE_ID_AAC_DEC;
		break;
	case SND_AUDIOCODEC_FLAC:
		module_id = MODULE_ID_FLAC_DEC;
		break;
	case SND_AUDIOCODEC_OPUS_RAW:
		module_id = MODULE_ID_OPUS_DEC;
		break;
	default:
		return -EINVAL;
	}

	return audioreach_send_u32_param(graph, module, PARAM_ID_REAL_MODULE_ID,
					 module_id);
}
EXPORT_SYMBOL_GPL(q6apm_set_real_module_id);

int q6apm_graph_media_format_pcm(struct q6apm_graph *graph, struct audioreach_module_config *cfg)
{
	struct audioreach_graph_info *info = graph->info;
	struct audioreach_sub_graph *sgs;
	struct audioreach_container *container;
	struct audioreach_module *module;
	int ret;

	list_for_each_entry(sgs, &info->sg_list, node) {
		list_for_each_entry(container, &sgs->container_list, node) {
			list_for_each_entry(module, &container->modules_list, node) {
				if ((module->module_id == MODULE_ID_WR_SHARED_MEM_EP) ||
					(module->module_id == MODULE_ID_RD_SHARED_MEM_EP) ||
					(module->module_id == MODULE_ID_SH_MEM_PULL_MODE) ||
					(module->module_id == MODULE_ID_SH_MEM_PUSH_MODE))
					continue;

				ret = audioreach_set_media_format(graph, module, cfg);
				if (ret)
					return ret;
			}
		}
	}

	return graph->id == AW_GRAPH ? aw_configure(graph->apm) : 0;

}
EXPORT_SYMBOL_GPL(q6apm_graph_media_format_pcm);

int q6apm_write_async(struct q6apm_graph *graph, uint32_t len, uint32_t msw_ts,
		      uint32_t lsw_ts, uint32_t wflags)
{
	struct apm_data_cmd_wr_sh_mem_ep_data_buffer_v2 *write_buffer;
	struct audio_buffer *ab;

	struct gpr_pkt *pkt __free(kfree) = audioreach_alloc_pkt(sizeof(*write_buffer),
					DATA_CMD_WR_SH_MEM_EP_DATA_BUFFER_V2,
					graph->rx_data.dsp_buf | (len << APM_WRITE_TOKEN_LEN_SHIFT),
					graph->port->id, graph->shm_iid);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	write_buffer = (void *)pkt + GPR_HDR_SIZE;

	mutex_lock(&graph->lock);
	ab = &graph->rx_data.buf[graph->rx_data.dsp_buf];

	write_buffer->buf_addr_lsw = lower_32_bits(ab->phys);
	write_buffer->buf_addr_msw = upper_32_bits(ab->phys);
	write_buffer->buf_size = len;
	write_buffer->timestamp_lsw = lsw_ts;
	write_buffer->timestamp_msw = msw_ts;
	write_buffer->mem_map_handle = graph->info->mem_map_handle;
	write_buffer->flags = wflags;

	graph->rx_data.dsp_buf++;

	if (graph->rx_data.dsp_buf >= graph->rx_data.num_periods)
		graph->rx_data.dsp_buf = 0;

	mutex_unlock(&graph->lock);

	return gpr_send_port_pkt(graph->port, pkt);
}
EXPORT_SYMBOL_GPL(q6apm_write_async);

int q6apm_read(struct q6apm_graph *graph)
{
	struct data_cmd_rd_sh_mem_ep_data_buffer_v2 *read_buffer;
	struct audioreach_graph_data *port;
	struct audio_buffer *ab;

	struct gpr_pkt *pkt __free(kfree) = audioreach_alloc_pkt(sizeof(*read_buffer),
					DATA_CMD_RD_SH_MEM_EP_DATA_BUFFER_V2,
					graph->tx_data.dsp_buf, graph->port->id, graph->shm_iid);
	if (IS_ERR(pkt))
		return PTR_ERR(pkt);

	read_buffer = (void *)pkt + GPR_HDR_SIZE;

	mutex_lock(&graph->lock);
	port = &graph->tx_data;
	ab = &port->buf[port->dsp_buf];

	read_buffer->buf_addr_lsw = lower_32_bits(ab->phys);
	read_buffer->buf_addr_msw = upper_32_bits(ab->phys);
	read_buffer->mem_map_handle = graph->info->mem_map_handle;
	read_buffer->buf_size = ab->size;

	port->dsp_buf++;

	if (port->dsp_buf >= port->num_periods)
		port->dsp_buf = 0;

	mutex_unlock(&graph->lock);

	return gpr_send_port_pkt(graph->port, pkt);
}
EXPORT_SYMBOL_GPL(q6apm_read);

int q6apm_get_hw_pointer(struct q6apm_graph *graph, int dir)
{
	struct audioreach_graph_data *data;

	if (dir == SNDRV_PCM_STREAM_PLAYBACK)
		data = &graph->rx_data;
	else
		data = &graph->tx_data;

	return (int)atomic_read(&data->hw_ptr);
}
EXPORT_SYMBOL_GPL(q6apm_get_hw_pointer);

static int graph_callback(const struct gpr_resp_pkt *data, void *priv, int op)
{
	struct data_cmd_rsp_rd_sh_mem_ep_data_buffer_done_v2 *rd_done;
	struct data_cmd_rsp_wr_sh_mem_ep_data_buffer_done_v2 *done;
	struct apm_module_event *event;
	const struct gpr_ibasic_rsp_result_t *result;
	struct q6apm_graph *graph = priv;
	struct q6apm_graph_obj *obj = container_of(graph, struct q6apm_graph_obj, graph);
	const struct gpr_hdr *hdr = &data->hdr;
	struct device *dev = graph->dev;
	uint32_t client_event;
	phys_addr_t phys;
	int token;

	refcount_inc(&obj->ref);
	result = data->payload;

	switch (hdr->opcode) {
	case APM_EVENT_MODULE_TO_CLIENT:
		if (!data->payload || data->payload_size < (int)sizeof(*event))
			break;
		event = data->payload;
		switch (event->event_id) {
		case EVENT_ID_SH_MEM_PULL_PUSH_MODE_WATERMARK:
			client_event = APM_CLIENT_EVENT_WATERMARK_EVENT;
			if (graph->cb)
				graph->cb(client_event, hdr->token, data->payload,
					  graph->priv);
			break;
		}

		break;
	case DATA_CMD_RSP_WR_SH_MEM_EP_DATA_BUFFER_DONE_V2:
		if (!graph->ar_graph)
			break;
		client_event = APM_CLIENT_EVENT_DATA_WRITE_DONE;
		if (!data->payload || data->payload_size < (int)sizeof(*done))
			break;
		mutex_lock(&graph->lock);
		token = hdr->token & APM_WRITE_TOKEN_MASK;

		done = data->payload;
		if (!graph->rx_data.buf || token >= graph->rx_data.num_periods) {
			mutex_unlock(&graph->lock);
			break;
		}
		phys = graph->rx_data.buf[token].phys;
		mutex_unlock(&graph->lock);
		/* token numbering starts at 0 */
		atomic_set(&graph->rx_data.hw_ptr, token + 1);
		if (lower_32_bits(phys) == done->buf_addr_lsw &&
		    upper_32_bits(phys) == done->buf_addr_msw) {
			graph->result.opcode = hdr->opcode;
			graph->result.status = done->status;
			if (graph->cb)
				graph->cb(client_event, hdr->token, data->payload, graph->priv);
		} else {
			dev_err(dev, "WR BUFF Unexpected addr %08x-%08x\n", done->buf_addr_lsw,
				done->buf_addr_msw);
		}

		break;
	case DATA_CMD_RSP_RD_SH_MEM_EP_DATA_BUFFER_V2:
		if (!graph->ar_graph)
			break;
		client_event = APM_CLIENT_EVENT_DATA_READ_DONE;
		if (!data->payload || data->payload_size < (int)sizeof(*rd_done))
			break;
		mutex_lock(&graph->lock);
		rd_done = data->payload;
		if (!graph->tx_data.buf ||
		    hdr->token >= graph->tx_data.num_periods) {
			mutex_unlock(&graph->lock);
			break;
		}
		phys = graph->tx_data.buf[hdr->token].phys;
		mutex_unlock(&graph->lock);
		/* token numbering starts at 0 */
		atomic_set(&graph->tx_data.hw_ptr, hdr->token + 1);

		if (upper_32_bits(phys) == rd_done->buf_addr_msw &&
		    lower_32_bits(phys) == rd_done->buf_addr_lsw) {
			graph->result.opcode = hdr->opcode;
			graph->result.status = rd_done->status;
			if (graph->cb)
				graph->cb(client_event, hdr->token, data->payload, graph->priv);
		} else {
			dev_err(dev, "RD BUFF Unexpected addr %08x-%08x\n", rd_done->buf_addr_lsw,
				rd_done->buf_addr_msw);
		}
		break;
	case DATA_CMD_WR_SH_MEM_EP_EOS_RENDERED:
		client_event = APM_CLIENT_EVENT_CMD_EOS_DONE;
		if (graph->cb)
			graph->cb(client_event, hdr->token, data->payload, graph->priv);
		break;
	case GPR_BASIC_RSP_RESULT:
		if (!data->payload || data->payload_size < (int)sizeof(*result))
			break;
		switch (result->opcode) {
		case APM_CMD_SHARED_MEM_MAP_REGIONS:
		case DATA_CMD_WR_SH_MEM_EP_MEDIA_FORMAT:
		case APM_CMD_REGISTER_MODULE_EVENTS:
		case APM_CMD_SET_CFG:
			graph->result.opcode = result->opcode;
			graph->result.status = result->status;
			if (result->status)
				dev_err(dev, "Error (%d) Processing 0x%08x cmd\n",
					result->status, result->opcode);
			wake_up(&graph->cmd_wait);
			break;
		default:
			break;
		}
		break;
	default:
		break;
	}
	q6apm_graph_put(graph);
	return 0;
}

int q6apm_register_watermark_event(struct q6apm_graph *graph, int water_mark_level_bytes,
				   int num_levels)
{
	return audioreach_shmem_register_event(graph, water_mark_level_bytes, num_levels);
}
EXPORT_SYMBOL_GPL(q6apm_register_watermark_event);

int q6apm_push_pull_config(struct q6apm_graph *graph, phys_addr_t bphys,
			   phys_addr_t pphys, uint32_t size)
{
	struct audioreach_graph_info *info = graph->info;

	return audioreach_setup_push_pull(graph, bphys, pphys, info->mem_map_handle,
					  info->pos_buf_mem_map_handle, size);
}
EXPORT_SYMBOL_GPL(q6apm_push_pull_config);

bool q6apm_is_graph_in_push_pull_mode_from_id(struct device *dev, unsigned int graph_id, int dir)
{
	struct audioreach_graph_info *info;
	struct q6apm *apm = dev_get_drvdata(dev->parent);
	struct audioreach_module *module;

	info = idr_find(&apm->graph_info_idr, graph_id);
	if (!info)
		return false;

	if (dir == SNDRV_PCM_STREAM_PLAYBACK)
		module = __q6apm_find_module_by_mid(apm, info, MODULE_ID_SH_MEM_PULL_MODE);
	else
		module = __q6apm_find_module_by_mid(apm, info, MODULE_ID_SH_MEM_PUSH_MODE);

	return !!module;

}
EXPORT_SYMBOL_GPL(q6apm_is_graph_in_push_pull_mode_from_id);

bool q6apm_is_graph_in_push_pull_mode(struct q6apm_graph *graph)
{
	return graph->info->is_push_pull_mode;
}
EXPORT_SYMBOL_GPL(q6apm_is_graph_in_push_pull_mode);

static int q6apm_graph_get_module_iid(struct q6apm_graph *graph, uint32_t mid)
{
	struct audioreach_module *module;

	module = q6apm_find_module_by_mid(graph, mid);
	if (!module)
		return -ENODEV;

	return module->instance_id;
}

struct q6apm_graph *q6apm_graph_open(struct device *dev, q6apm_cb cb,
				     void *priv, int graph_id, int dir)
{
	struct q6apm *apm = dev_get_drvdata(dev->parent);
	struct audioreach_graph *ar_graph;
	struct q6apm_graph_obj *obj;
	struct q6apm_graph *graph;
	int ret, iid = 0;

	mutex_lock(&q6apm_graph_lifecycle_lock);
	ar_graph = q6apm_get_audioreach_graph_locked(apm, graph_id);
	if (IS_ERR(ar_graph)) {
		dev_err(dev, "No graph found with id %d\n", graph_id);
		mutex_unlock(&q6apm_graph_lifecycle_lock);
		return ERR_CAST(ar_graph);
	}

	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (!obj) {
		q6apm_release_ar_graph_locked(ar_graph);
		mutex_unlock(&q6apm_graph_lifecycle_lock);
		return ERR_PTR(-ENOMEM);
	}
	refcount_set(&obj->ref, 1);
	obj->ar_graph = ar_graph;
	graph = &obj->graph;

	graph->apm = apm;
	graph->priv = priv;
	graph->cb = cb;
	graph->info = ar_graph->info;
	graph->ar_graph = ar_graph;
	graph->id = ar_graph->id;
	graph->dev = dev;

	if (dir == SNDRV_PCM_STREAM_PLAYBACK) {
		iid = q6apm_graph_get_module_iid(graph, MODULE_ID_SH_MEM_PULL_MODE);
		if (iid < 0)
			iid = q6apm_graph_get_module_iid(graph, MODULE_ID_WR_SHARED_MEM_EP);
		else
			graph->info->is_push_pull_mode = true;

	} else {
		iid = q6apm_graph_get_module_iid(graph, MODULE_ID_SH_MEM_PUSH_MODE);
		if (iid < 0)
			iid = q6apm_graph_get_module_iid(graph, MODULE_ID_RD_SHARED_MEM_EP);
		else
			graph->info->is_push_pull_mode = true;
	}

	if (iid > 0)
		graph->shm_iid = iid;

	mutex_init(&graph->lock);
	init_waitqueue_head(&graph->cmd_wait);

	graph->port = gpr_alloc_port(apm->gdev, dev, graph_callback, graph);
	if (IS_ERR(graph->port)) {
		ret = PTR_ERR(graph->port);
		graph->port = NULL;
		q6apm_abort_graph_locked(graph);
		mutex_unlock(&q6apm_graph_lifecycle_lock);
		return ERR_PTR(ret);
	}

	ar_graph->open_count++;
	mutex_unlock(&q6apm_graph_lifecycle_lock);
	return graph;
}
EXPORT_SYMBOL_GPL(q6apm_graph_open);

int q6apm_graph_close(struct q6apm_graph *graph)
{
	struct audioreach_graph *ar_graph;
	int ret = 0;

	mutex_lock(&q6apm_graph_lifecycle_lock);
	ar_graph = graph->ar_graph;
	if (ar_graph) {
		sp_quiesce(graph->apm, ar_graph->id);
		if (ar_graph->open_count > 0)
			ar_graph->open_count--;
		if (ar_graph->open_count == 0) {
			ret = audioreach_graph_mgmt_cmd(ar_graph, APM_CMD_GRAPH_CLOSE);
			q6apm_remove_graph_idr_locked(ar_graph);
		}
		/* The wrapper owns the ar_graph reference until its final put;
		 * gpr_free_port() makes new callbacks silent and drains (or defers
		 * for a callback-context close) before the wrapper can disappear. */
		if (graph->port)
			gpr_free_port(graph->port);
		graph->port = NULL;
		graph->ar_graph = NULL;
	}
	q6apm_graph_put(graph);
	mutex_unlock(&q6apm_graph_lifecycle_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6apm_graph_close);

int q6apm_graph_prepare(struct q6apm_graph *graph)
{
	return audioreach_graph_mgmt_cmd(graph->ar_graph, APM_CMD_GRAPH_PREPARE);
}
EXPORT_SYMBOL_GPL(q6apm_graph_prepare);

int q6apm_graph_start(struct q6apm_graph *graph)
{
	struct audioreach_graph *ar_graph = graph->ar_graph;
	int ret;
	guard(mutex)(&q6apm_graph_lifecycle_lock);

	if (ar_graph->start_count == 0) {
		ret = audioreach_graph_mgmt_cmd(ar_graph, APM_CMD_GRAPH_START);
		if (ret)
			return ret;
	}

	ar_graph->start_count++;
	if (ar_graph->id == AW_GRAPH && ar_graph->start_count == 1)
		sp_backend_started(graph->apm);

	return 0;
}
EXPORT_SYMBOL_GPL(q6apm_graph_start);

int q6apm_graph_stop(struct q6apm_graph *graph)
{
	struct audioreach_graph *ar_graph = graph->ar_graph;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (ar_graph->start_count == 0)
		return 0;

	sp_quiesce(graph->apm, ar_graph->id);
	if (--ar_graph->start_count > 0)
		return 0;

	return audioreach_graph_mgmt_cmd(ar_graph, APM_CMD_GRAPH_STOP);
}
EXPORT_SYMBOL_GPL(q6apm_graph_stop);

int q6apm_graph_flush(struct q6apm_graph *graph)
{
	return audioreach_graph_mgmt_cmd(graph->ar_graph, APM_CMD_GRAPH_FLUSH);
}
EXPORT_SYMBOL_GPL(q6apm_graph_flush);

static int q6apm_audio_probe(struct snd_soc_component *component)
{
	return audioreach_tplg_init(component);
}

static void q6apm_audio_remove(struct snd_soc_component *component)
{
	/* remove topology */
	snd_soc_tplg_component_remove(component);
}

#define APM_AUDIO_DRV_NAME "q6apm-audio"

static const struct snd_soc_component_driver q6apm_audio_component = {
	.name		= APM_AUDIO_DRV_NAME,
	.probe		= q6apm_audio_probe,
	.remove		= q6apm_audio_remove,
	.remove_order   = SND_SOC_COMP_ORDER_LAST,
};

static int apm_probe(gpr_device_t *gdev)
{
	struct device *dev = &gdev->dev;
	struct q6apm *apm;
	int ret;

	apm = devm_kzalloc(dev, sizeof(*apm), GFP_KERNEL);
	if (!apm)
		return -ENOMEM;

	mutex_init(&apm->lock);
	apm->dev = dev;
	apm->gdev = gdev;
	init_waitqueue_head(&apm->wait);

	INIT_LIST_HEAD(&apm->widget_list);
	INIT_LIST_HEAD(&apm->oob_list);
	spin_lock_init(&apm->oob_lock);
	atomic_set(&apm->oob_seq, 0);
	atomic_set(&apm->oob_orphans, 0);
	atomic_set(&q6apm_oob_removed, 0);
	idr_init(&apm->graph_idr);
	idr_init(&apm->graph_info_idr);
	idr_init(&apm->sub_graphs_idr);
	idr_init(&apm->containers_idr);

	idr_init(&apm->modules_idr);

	dev_set_drvdata(dev, apm);

	ret = q6apm_get_apm_state(apm);
	if (ret)
		return dev_err_probe(dev, ret, "SPF readiness check failed\n");

	ret = snd_soc_register_component(dev, &q6apm_audio_component, NULL, 0);
	if (ret < 0) {
		dev_err(dev, "failed to register q6apm: %d\n", ret);
		return ret;
	}

	ret = of_platform_populate(dev->of_node, NULL, NULL, dev);
	if (ret)
		snd_soc_unregister_component(dev);
	else
		WRITE_ONCE(spf_ready, true);

	return ret;
}

static void q6apm_oob_isolate(struct q6apm *apm)
{
	struct q6apm_oob *oob, *tmp;
	LIST_HEAD(local);

	if (!apm)
		return;
	spin_lock(&apm->oob_lock);
	list_splice_init(&apm->oob_list, &local);
	spin_unlock(&apm->oob_lock);

	/* Keep every unconfirmed mapping and its DMA/device reference isolated.
	 * Never dma_free_coherent here: the DSP may still own the mapping, and
	 * teardown must not free on a depopulated device. These objects stay in
	 * the module isolation list until DSP confirmation/reboot. */
	list_for_each_entry_safe(oob, tmp, &local, node) {
		refcount_inc(&oob->ref);
		list_del_init(&oob->node);
		spin_lock(&q6apm_oob_isolated_lock);
		list_add_tail(&oob->node, &q6apm_oob_isolated);
		spin_unlock(&q6apm_oob_isolated_lock);
		atomic_inc(&q6apm_oob_isolated_count);
		dev_warn(apm->dev, "q6apm_oob: isolated handle=%#x dsp_owned=%d\n",
			 oob->handle, oob->dsp_owned);
	}
}

static void apm_remove(gpr_device_t *gdev)
{
	struct q6apm *apm = dev_get_drvdata(&gdev->dev);

	WRITE_ONCE(spf_ready, false);
	mutex_lock(&q6apm_graph_lifecycle_lock);
	sp_quiesce(apm, AW_GRAPH);
	mutex_unlock(&q6apm_graph_lifecycle_lock);
	cancel_delayed_work_sync(&sp_work);
	/* Block new SKT calls, wait for an in-flight caller, then tear down
	 * children and isolate unconfirmed mappings without freeing them. */
	mutex_lock(&q6apm_oob_call_lock);
	atomic_set(&q6apm_oob_removed, 1);
	of_platform_depopulate(&gdev->dev);
	snd_soc_unregister_component(&gdev->dev);
	q6apm_oob_isolate(apm);
	mutex_unlock(&q6apm_oob_call_lock);
}

struct audioreach_module *q6apm_find_module_by_mid(struct q6apm_graph *graph, uint32_t mid)
{
	struct audioreach_graph_info *info = graph->info;
	struct q6apm *apm = graph->apm;

	return __q6apm_find_module_by_mid(apm, info, mid);

}

static struct q6apm_oob *q6apm_find_oob(struct q6apm *apm, u32 token)
{
	struct q6apm_oob *oob;

	spin_lock(&apm->oob_lock);
	list_for_each_entry(oob, &apm->oob_list, node) {
		if (oob->map_token == token || oob->set_token == token ||
		    oob->unmap_token == token) {
			refcount_inc(&oob->ref);
			spin_unlock(&apm->oob_lock);
			return oob;
		}
	}
	spin_unlock(&apm->oob_lock);
	return NULL;
}

static int apm_callback(const struct gpr_resp_pkt *data, void *priv, int op)
{
	gpr_device_t *gdev = priv;
	struct audioreach_graph_info *info;
	struct q6apm *apm = dev_get_drvdata(&gdev->dev);
	struct apm_cmd_rsp_shared_mem_map_regions *rsp;
	struct device *dev = &gdev->dev;
	struct gpr_ibasic_rsp_result_t *result;
	const struct gpr_hdr *hdr = &data->hdr;
	int graph_id, is_pos_buf;

	if (!apm)
		return 0;

	result = data->payload;

	if (hdr->token & Q6APM_OOB_TOKEN_FLAG) {
		bool oob_rsp = false;
		struct q6apm_oob *oob;

		if (hdr->opcode == APM_CMD_RSP_SHARED_MEM_MAP_REGIONS) {
			oob_rsp = true;
		} else if (hdr->opcode == GPR_BASIC_RSP_RESULT) {
			/* High-token GPR command responses are OOB space; malformed/short
			 * ones must still be dropped rather than reaching normal waiters. */
			oob_rsp = true;
			if (data->payload_size >= (int)sizeof(*result)) {
				result = data->payload;
				oob_rsp = result->opcode == APM_CMD_SHARED_MEM_MAP_REGIONS ||
					  result->opcode == APM_CMD_SET_CFG ||
					  result->opcode == APM_CMD_SHARED_MEM_UNMAP_REGIONS;
			}
		}
		oob = q6apm_find_oob(apm, hdr->token);
		if (oob) {
			if (oob_rsp) {
				if (hdr->opcode == APM_CMD_RSP_SHARED_MEM_MAP_REGIONS &&
				    hdr->token == oob->map_token) {
					if (data->payload_size >= (int)sizeof(*rsp)) {
						rsp = data->payload;
						if (rsp->mem_map_handle) {
							oob->handle = rsp->mem_map_handle;
							oob->map_failed = false;
							complete(&oob->map_done);
						}
						/* truncated/zero handle: wait for timeout/quarantine */
					}
				} else if (hdr->opcode == GPR_BASIC_RSP_RESULT &&
					   data->payload_size >= (int)sizeof(*result)) {
					if (hdr->token == oob->set_token &&
					    result->opcode == APM_CMD_SET_CFG) {
						oob->set_failed = result->status != 0;
						oob->set_status = result->status;
						complete(&oob->set_done);
					} else if (hdr->token == oob->unmap_token &&
						   result->opcode == APM_CMD_SHARED_MEM_UNMAP_REGIONS) {
						oob->unmap_failed = result->status != 0;
						oob->unmap_status = result->status;
						complete(&oob->unmap_done);
					} else if (hdr->token == oob->map_token &&
						   result->opcode == APM_CMD_SHARED_MEM_MAP_REGIONS) {
						if (result->status) {
							oob->map_failed = true;
							oob->map_status = result->status;
							complete(&oob->map_done);
						}
					}
				}
				q6apm_oob_put(oob);
				return 0;   /* consume OOB response, never ordinary completion */
			}
			/* Normal graph data token may share bits 31:16; do not consume it. */
			q6apm_oob_put(oob);
		} else if (oob_rsp) {
			/* Late/unmatched OOB command response: drop, never pollute apm/graph waiters. */
			return 0;
		}
	}

	switch (hdr->opcode) {
	case APM_CMD_RSP_GET_SPF_STATE:
		/* Late replies must not complete or overwrite a graph command. */
		if (data->payload_size == sizeof(result->opcode) &&
		    result->opcode == APM_SPF_STATE_READY) {
			WRITE_ONCE(apm->state, APM_SPF_STATE_READY);
			wake_up(&apm->wait);
		}
		break;
	case GPR_BASIC_RSP_RESULT:
		if (!data->payload || data->payload_size < (int)sizeof(*result)) {
			apm->result.opcode = hdr->opcode;
			apm->result.status = 1;
			wake_up(&apm->wait);
			break;
		}
		switch (result->opcode) {
		case APM_CMD_GET_SPF_STATE:
			dev_info_once(dev, "SPF query basic reply: %u\n", result->status);
			break;
		case APM_CMD_SHARED_MEM_MAP_REGIONS:
		case APM_CMD_GRAPH_START:
		case APM_CMD_GRAPH_OPEN:
		case APM_CMD_GRAPH_PREPARE:
		case APM_CMD_GRAPH_CLOSE:
		case APM_CMD_GRAPH_FLUSH:
		case APM_CMD_GRAPH_STOP:
		case APM_CMD_SET_CFG:
			apm->result.opcode = result->opcode;
			apm->result.status = result->status;
			if (result->status)
				dev_err(dev, "Error (%d) Processing 0x%08x cmd\n", result->status,
					result->opcode);
			wake_up(&apm->wait);
			break;
		case APM_CMD_SHARED_MEM_UNMAP_REGIONS:
			apm->result.opcode = result->opcode;
			apm->result.status = result->status;
			if (result->status) {
				dev_err(dev, "Error (%d) Processing 0x%08x cmd\n",
					result->status, result->opcode);
			} else {
				info = idr_find(&apm->graph_info_idr, hdr->token);
				if (info)
					info->mem_map_handle = 0;
				else
					dev_err(dev, "Error (%d) Processing 0x%08x cmd\n",
						result->status, result->opcode);
			}
			wake_up(&apm->wait);
			break;
		default:
			break;
		}
		break;
	case APM_CMD_RSP_SHARED_MEM_MAP_REGIONS:
		if (!data->payload || data->payload_size < (int)sizeof(*rsp)) {
			apm->result.opcode = hdr->opcode;
			apm->result.status = 1;
			wake_up(&apm->wait);
			break;
		}
		apm->result.opcode = hdr->opcode;
		apm->result.status = 0;
		rsp = data->payload;
		if (!rsp->mem_map_handle) {
			apm->result.status = 1;
			wake_up(&apm->wait);
			break;
		}
		graph_id = hdr->token & APM_MMAP_TOKEN_GID_MASK;
		is_pos_buf = hdr->token & APM_MMAP_TOKEN_MAP_TYPE_POS_BUF;

		info = idr_find(&apm->graph_info_idr, graph_id);
		if (info) {
			if (is_pos_buf)
				info->pos_buf_mem_map_handle = rsp->mem_map_handle;
			else
				info->mem_map_handle = rsp->mem_map_handle;
		} else {
			dev_err(dev, "Error (%d) Processing 0x%08x cmd\n", result->status,
				result->opcode);
		}

		wake_up(&apm->wait);
		break;
	default:
		break;
	}

	return 0;
}

#include "speaker_session.h"

#ifdef CONFIG_OF
static const struct of_device_id apm_device_id[]  = {
	{ .compatible = "qcom,q6apm" },
	{},
};
MODULE_DEVICE_TABLE(of, apm_device_id);
#endif

static gpr_driver_t apm_driver = {
	.probe = apm_probe,
	.remove = apm_remove,
	.gpr_callback = apm_callback,
	.driver = {
		.name = "qcom-apm",
		.of_match_table = of_match_ptr(apm_device_id),
		.dev_groups = aw_groups,
	},
};

module_gpr_driver(apm_driver);
MODULE_DESCRIPTION("Audio Process Manager");
MODULE_LICENSE("GPL");
