// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/of.h>
#include <linux/debugfs.h>
#include <linux/videodev2.h>
#include <linux/uaccess.h>
#include <linux/platform_device.h>
#include <linux/delay.h>
#include <linux/timer.h>
#include <linux/iopoll.h>
#include <linux/kthread.h>
#include <linux/atomic.h>
#include <linux/clk.h>
#include "cam_io_util.h"
#include "cam_hw.h"
#include "cam_hw_intf.h"
#include "ipe_core.h"
#include "ipe_soc.h"
#include "cam_soc_util.h"
#include "cam_io_util.h"
#include "cam_ipe_hw_intf.h"
#include "cam_icp_hw_mgr_intf.h"
#include "cam_cpas_api.h"
#include "cam_debug_util.h"
#include "hfi_reg.h"
#include "cam_common_util.h"

extern bool y900_ipe_reset_init;
extern bool y900_ipe_reg_dbg;

static bool y900_ipe_poll;
module_param(y900_ipe_poll, bool, 0644);
MODULE_PARM_DESC(y900_ipe_poll, "Enable IPE register polling kthread (pcoff overlay only)");

static struct cam_hw_info *g_ipe_dump_dev;
static struct task_struct *y900_ipe_poll_task;
static atomic_t y900_ipe_irq_count = ATOMIC_INIT(0);

#define Y900_IPE_REG_COUNT 23

static void y900_ipe_dump_clk_rates(struct cam_hw_soc_info *soc_info,
	const char *tag)
{
	int i;

	if (!soc_info)
		return;

	for (i = 0; i < soc_info->num_clk; i++) {
		if (!soc_info->clk[i])
			continue;
		CAM_INFO(CAM_ICP, "[IPE-CLK %s] %s=%lu\n", tag,
			soc_info->clk_name[i] ? soc_info->clk_name[i] : "?",
			clk_get_rate(soc_info->clk[i]));
	}
}

static void y900_ipe_read_regs(void __iomem *b, u32 *v)
{
	v[0] = readl(b + 0x100C);
	v[1] = readl(b + 0x1010);
	v[2] = readl(b + 0x1014);
	v[3] = readl(b + 0x101C);
	v[4] = readl(b + 0x2010);
	v[5] = readl(b + 0x2014);
	v[6] = readl(b + 0xC028);
	v[7] = readl(b + 0xC02C);
	v[8] = readl(b + 0x90);
	v[9] = readl(b + 0x94);
	v[10] = readl(b + 0x1C);
	v[11] = readl(b + 0x18);
	v[12] = readl(b + 0x30);
	v[13] = readl(b + 0x44);
	v[14] = readl(b + 0x84);
	v[15] = readl(b + 0xF4);
	v[16] = readl(b + 0xD0);
	v[17] = readl(b + 0xD4);
	v[18] = readl(b + 0x1070);
	v[19] = readl(b + 0x10108);
	v[20] = readl(b + 0x1048);
	v[21] = readl(b + 0x10018);
	v[22] = readl(b + 0x1001c);
}

static void y900_ipe_dump_regs_vals(const char *tag, const u32 *v)
{
	CAM_INFO(CAM_ICP,
		"[IPE-REGS %s] top_irq=%08x mask=%08x top14=%08x top1c=%08x busrd_sts=%08x busrd_cmd=%08x buswr0=%08x buswr1=%08x scr0=%08x scr1=%08x cdm_en=%08x cdm_cfg=%08x cdm_imask=%08x cdm_istat=%08x cdm_wait=%08x cdm_dbg=%08x last_ahb=%08x/%08x nps_idle=%08x pps_idle=%08x nps_viol=%08x pps_viol=%08x mfhdr_viol=%08x\n",
		tag, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7],
		v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15],
		v[16], v[17], v[18], v[19], v[20], v[21], v[22]);
}

void y900_ipe_dump_regs(const char *tag)
{
	struct cam_hw_soc_info *soc_info;
	void __iomem *b;
	u32 v[Y900_IPE_REG_COUNT];

	if (!g_ipe_dump_dev)
		return;
	soc_info = &g_ipe_dump_dev->soc_info;
	y900_ipe_dump_clk_rates(soc_info, tag);
	if (!soc_info->reg_map[0].mem_base)
		return;
	b = soc_info->reg_map[0].mem_base;
	y900_ipe_read_regs(b, v);
	y900_ipe_dump_regs_vals(tag, v);
}

static void y900_ipe_poll_read(u32 *v)
{
	struct cam_hw_soc_info *soc_info;
	void __iomem *b;

	v[0] = atomic_read(&y900_ipe_irq_count);
	if (!g_ipe_dump_dev)
		return;
	soc_info = &g_ipe_dump_dev->soc_info;
	if (!soc_info->reg_map[0].mem_base)
		return;
	b = soc_info->reg_map[0].mem_base;
	y900_ipe_read_regs(b, &v[1]);
}

static int y900_ipe_poll_fn(void *unused)
{
	u32 last[Y900_IPE_REG_COUNT + 1] = { 0 };
	bool have_last = false;

	while (!kthread_should_stop()) {
		struct cam_hw_soc_info *soc_info;
		struct cam_ipe_device_core_info *core_info;
		u32 cur[Y900_IPE_REG_COUNT + 1] = { 0 };

		if (!g_ipe_dump_dev)
			goto sleep;
		soc_info = &g_ipe_dump_dev->soc_info;
		core_info = (struct cam_ipe_device_core_info *)g_ipe_dump_dev->core_info;
		if (!core_info || !soc_info->reg_map[0].mem_base ||
		    !core_info->clk_enable || !core_info->cpas_start)
			goto sleep;
		y900_ipe_poll_read(cur);
		if (!have_last || memcmp(cur, last, sizeof(last)) != 0) {
			CAM_INFO(CAM_ICP,
				"[IPE-POLL] irq=%u top_irq=%08x mask=%08x top14=%08x top1c=%08x busrd_sts=%08x busrd_cmd=%08x buswr0=%08x buswr1=%08x scr0=%08x scr1=%08x cdm_en=%08x cdm_cfg=%08x cdm_imask=%08x cdm_istat=%08x cdm_wait=%08x cdm_dbg=%08x last_ahb=%08x/%08x nps_idle=%08x pps_idle=%08x nps_viol=%08x pps_viol=%08x mfhdr_viol=%08x\n",
				cur[0], cur[1], cur[2], cur[3], cur[4], cur[5],
				cur[6], cur[7], cur[8], cur[9], cur[10], cur[11],
				cur[12], cur[13], cur[14], cur[15], cur[16],
				cur[17], cur[18], cur[19], cur[20], cur[21],
				cur[22], cur[23]);
			memcpy(last, cur, sizeof(last));
			have_last = true;
		}
sleep:
		msleep(5);
	}
	return 0;
}

static void y900_ipe_poll_start(void)
{
	if (!y900_ipe_poll || y900_ipe_poll_task)
		return;
	y900_ipe_poll_task = kthread_run(y900_ipe_poll_fn, NULL, "ipe_reg_poll");
	if (IS_ERR(y900_ipe_poll_task)) {
		y900_ipe_poll_task = NULL;
		CAM_ERR(CAM_ICP, "failed to start IPE poll thread\n");
	}
}

void y900_ipe_poll_stop(void)
{
	if (y900_ipe_poll_task) {
		kthread_stop(y900_ipe_poll_task);
		y900_ipe_poll_task = NULL;
	}
	g_ipe_dump_dev = NULL;
}

static int cam_ipe_cmd_reset(struct cam_hw_soc_info *soc_info,
	struct cam_ipe_device_core_info *core_info);

static int cam_ipe_cpas_vote(struct cam_ipe_device_core_info *core_info,
	struct cam_icp_cpas_vote *cpas_vote)
{
	int rc = 0;

	if (cpas_vote->ahb_vote_valid)
		rc = cam_cpas_update_ahb_vote(core_info->cpas_handle,
			&cpas_vote->ahb_vote);
	if (cpas_vote->axi_vote_valid)
		rc = cam_cpas_update_axi_vote(core_info->cpas_handle,
			&cpas_vote->axi_vote);

	if (rc)
		CAM_ERR(CAM_PERF, "cpas vote is failed: %d", rc);

	return rc;
}

int cam_ipe_init_hw(void *device_priv,
	void *init_hw_args, uint32_t arg_size)
{
	struct cam_hw_info *ipe_dev = device_priv;
	struct cam_hw_soc_info *soc_info = NULL;
	struct cam_ipe_device_core_info *core_info = NULL;
	struct cam_icp_cpas_vote cpas_vote;
	int rc = 0;

	if (!device_priv) {
		CAM_ERR(CAM_ICP, "Invalid cam_dev_info");
		return -EINVAL;
	}

	soc_info = &ipe_dev->soc_info;
	core_info = (struct cam_ipe_device_core_info *)ipe_dev->core_info;
	g_ipe_dump_dev = ipe_dev;

	if ((!soc_info) || (!core_info)) {
		CAM_ERR(CAM_ICP, "soc_info = %pK core_info = %pK",
			soc_info, core_info);
		return -EINVAL;
	}

	cpas_vote.ahb_vote.type = CAM_VOTE_ABSOLUTE;
	cpas_vote.ahb_vote.vote.level = CAM_LOWSVS_D1_VOTE;
	cpas_vote.axi_vote.num_paths = 1;
	cpas_vote.axi_vote.axi_path[0].path_data_type =
		CAM_IPE_DEFAULT_AXI_PATH;
	cpas_vote.axi_vote.axi_path[0].transac_type =
		CAM_IPE_DEFAULT_AXI_TRANSAC;
	cpas_vote.axi_vote.axi_path[0].camnoc_bw =
		CAM_CPAS_DEFAULT_AXI_BW;
	cpas_vote.axi_vote.axi_path[0].mnoc_ab_bw =
		CAM_CPAS_DEFAULT_AXI_BW;
	cpas_vote.axi_vote.axi_path[0].mnoc_ib_bw =
		CAM_CPAS_DEFAULT_AXI_BW;

	rc = cam_cpas_start(core_info->cpas_handle,
		&cpas_vote.ahb_vote, &cpas_vote.axi_vote);
	if (rc) {
		CAM_ERR(CAM_ICP, "cpas start failed: %d", rc);
		goto error;
	}
	core_info->cpas_start = true;

	rc = cam_ipe_enable_soc_resources(soc_info);
	if (rc) {
		CAM_ERR(CAM_ICP, "soc enable is failed : %d", rc);
		if (cam_cpas_stop(core_info->cpas_handle))
			CAM_ERR(CAM_ICP, "cpas stop is failed");
		else
			core_info->cpas_start = false;
	} else {
		core_info->clk_enable = true;
		y900_ipe_dump_clk_rates(soc_info, "init_hw");
	}

error:
	if (!rc && y900_ipe_reset_init) {
		int rrc = cam_ipe_cmd_reset(soc_info, core_info);
		CAM_INFO(CAM_ICP, "[ICP-TRACE] y900_ipe_reset_init rc=%d\n", rrc);
	}
	if (y900_ipe_reg_dbg)
		y900_ipe_dump_regs(rc ? "init_fail" : "init_done");
	if (!rc && y900_ipe_poll)
		y900_ipe_poll_start();
	return rc;
}

int cam_ipe_deinit_hw(void *device_priv,
	void *init_hw_args, uint32_t arg_size)
{
	struct cam_hw_info *ipe_dev = device_priv;
	struct cam_hw_soc_info *soc_info = NULL;
	struct cam_ipe_device_core_info *core_info = NULL;
	int rc = 0;

	y900_ipe_poll_stop();
	if (!device_priv) {
		CAM_ERR(CAM_ICP, "Invalid cam_dev_info");
		return -EINVAL;
	}

	soc_info = &ipe_dev->soc_info;
	core_info = (struct cam_ipe_device_core_info *)ipe_dev->core_info;
	if ((!soc_info) || (!core_info)) {
		CAM_ERR(CAM_ICP, "soc_info = %pK core_info = %pK",
			soc_info, core_info);
		return -EINVAL;
	}

	rc = cam_ipe_disable_soc_resources(soc_info, core_info->clk_enable);
	if (rc)
		CAM_ERR(CAM_ICP, "soc disable is failed : %d", rc);
	core_info->clk_enable = false;

	if (core_info->cpas_start) {
		if (cam_cpas_stop(core_info->cpas_handle))
			CAM_ERR(CAM_ICP, "cpas stop is failed");
		else
			core_info->cpas_start = false;
	}

	return rc;
}

static int cam_ipe_handle_pc(struct cam_hw_info *ipe_dev)
{
	struct cam_hw_soc_info *soc_info = NULL;
	struct cam_ipe_device_core_info *core_info = NULL;
	struct cam_ipe_device_hw_info *hw_info = NULL;
	int rc = 0;
	int pwr_ctrl;
	int pwr_status;

	soc_info = &ipe_dev->soc_info;
	core_info = (struct cam_ipe_device_core_info *)ipe_dev->core_info;
	hw_info = core_info->ipe_hw_info;

	if (!core_info->cpas_start) {
		CAM_DBG(CAM_ICP, "CPAS IPE client not started");
		return 0;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_ctrl,
			true, &pwr_ctrl);
	if (rc) {
		CAM_ERR(CAM_ICP, "power ctrl read failed rc=%d", rc);
		return rc;
	}

	if (!(pwr_ctrl & IPE_COLLAPSE_MASK)) {
		rc = cam_cpas_reg_read(core_info->cpas_handle,
				CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_status,
				true, &pwr_status);
		if (rc) {
			CAM_ERR(CAM_ICP, "power status read failed rc=%d", rc);
			return rc;
		}

		cam_cpas_reg_write(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP,
			hw_info->pwr_ctrl, true, 0x1);

		if (pwr_status >> IPE_PWR_ON_MASK)
			CAM_WARN(CAM_PERF, "BPS: pwr_status(%x):pwr_ctrl(%x)",
				pwr_status, pwr_ctrl);

	}

	rc = cam_ipe_get_gdsc_control(soc_info);
	if (rc) {
		CAM_ERR(CAM_ICP, "failed to get gdsc control rc=%d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_ctrl,
			true, &pwr_ctrl);
	if (rc) {
		CAM_ERR(CAM_ICP, "power ctrl read failed rc=%d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_status,
			true, &pwr_status);
	if (rc) {
		CAM_ERR(CAM_ICP, "power status read failed rc=%d", rc);
		return rc;
	}

	CAM_DBG(CAM_PERF, "pwr_ctrl=%x pwr_status=%x", pwr_ctrl, pwr_status);

	return 0;
}

static int cam_ipe_handle_resume(struct cam_hw_info *ipe_dev)
{
	struct cam_hw_soc_info *soc_info = NULL;
	struct cam_ipe_device_core_info *core_info = NULL;
	struct cam_ipe_device_hw_info *hw_info = NULL;
	int pwr_ctrl;
	int pwr_status;
	int rc = 0;

	soc_info = &ipe_dev->soc_info;
	core_info = (struct cam_ipe_device_core_info *)ipe_dev->core_info;
	hw_info = core_info->ipe_hw_info;

	if (!core_info->cpas_start) {
		CAM_DBG(CAM_ICP, "CPAS IPE client not started");
		return 0;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_ctrl,
			true, &pwr_ctrl);
	if (rc) {
		CAM_ERR(CAM_ICP, "power ctrl read failed rc=%d", rc);
		return rc;
	}

	if (pwr_ctrl & IPE_COLLAPSE_MASK) {
		CAM_DBG(CAM_PERF, "IPE pwr_ctrl set(%x)", pwr_ctrl);
		cam_cpas_reg_write(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP,
			hw_info->pwr_ctrl, true, 0);
	}

	rc = cam_ipe_transfer_gdsc_control(soc_info);
	if (rc) {
		CAM_ERR(CAM_ICP, "failed to transfer gdsc control rc=%d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_ctrl,
			true, &pwr_ctrl);
	if (rc) {
		CAM_ERR(CAM_ICP, "power ctrl read failed rc=%d", rc);
		return rc;
	}

	rc = cam_cpas_reg_read(core_info->cpas_handle,
			CAM_CPAS_REGBASE_CPASTOP, hw_info->pwr_status,
			true, &pwr_status);
	if (rc) {
		CAM_ERR(CAM_ICP, "power status read failed rc=%d", rc);
		return rc;
	}

	CAM_DBG(CAM_PERF, "pwr_ctrl=%x pwr_status=%x", pwr_ctrl, pwr_status);
	CAM_INFO(CAM_PERF, "[ICP-TRACE] IPE resume pwr_ctrl=%x pwr_status=%x clk_enable=%d cpas_start=%d\n",
		pwr_ctrl, pwr_status, core_info->clk_enable, core_info->cpas_start);
	{
		void __iomem *g = ioremap(0x0adf017c, 8);
		u32 gv = g ? readl(g) : 0xdeadbeef;
		u32 gc = g ? readl(g + 4) : 0xdeadbeef;
		if (g)
			iounmap(g);
		CAM_INFO(CAM_PERF, "[ICP-TRACE] IPE genpd num=%d pm_domain=%px pm_status=%d gdsc_ipe0=%08x cfg=%08x\n",
			soc_info->num_genpd, soc_info->dev->pm_domain,
			soc_info->dev->power.runtime_status, gv, gc);
	}

	y900_ipe_dump_clk_rates(soc_info, "resume");
	if (y900_ipe_reg_dbg)
		y900_ipe_dump_regs("resume");
	return rc;
}

static int cam_ipe_cmd_reset(struct cam_hw_soc_info *soc_info,
	struct cam_ipe_device_core_info *core_info)
{
	int pwr_ctrl, pwr_status, rc = 0;
	uint32_t status = 0, retry_cnt = 0;
	bool reset_ipe_cdm_fail = false;
	bool reset_ipe_top_fail = false;
	struct cam_ipe_device_hw_info *hw_info = NULL;

	CAM_DBG(CAM_ICP, "CAM_ICP_IPE_CMD_RESET");
	if (!core_info->clk_enable || !core_info->cpas_start) {
		CAM_DBG(CAM_ICP, "IPE not powered on clk_en %d cpas_start %d",
				core_info->clk_enable, core_info->cpas_start);
		return 0;
	}

	hw_info = core_info->ipe_hw_info;

	/* IPE CDM core reset*/
	cam_io_w_mb(hw_info->cdm_rst_val,
		soc_info->reg_map[0].mem_base + hw_info->cdm_rst_cmd);
	while (retry_cnt < HFI_MAX_POLL_TRY) {
		cam_common_read_poll_timeout((soc_info->reg_map[0].mem_base +
			hw_info->cdm_irq_status),
			PC_POLL_DELAY_US, PC_POLL_TIMEOUT_US,
			IPE_RST_DONE_IRQ_STATUS_BIT, IPE_RST_DONE_IRQ_STATUS_BIT,
			&status);

		CAM_DBG(CAM_ICP, "ipe_cdm_irq_status = %u", status);
		if ((status & IPE_RST_DONE_IRQ_STATUS_BIT) == 0x1)
			break;
		retry_cnt++;
	}

	if (retry_cnt == HFI_MAX_POLL_TRY) {
		CAM_ERR(CAM_ICP, "IPE CDM rst failed status 0x%x", status);
		reset_ipe_cdm_fail = true;
	}

	/* IPE reset*/
	status = 0;
	retry_cnt = 0;
	cam_io_w_mb((uint32_t)0x3,
		soc_info->reg_map[0].mem_base + hw_info->top_rst_cmd);
	while (retry_cnt < HFI_MAX_POLL_TRY) {
		cam_common_read_poll_timeout((soc_info->reg_map[0].mem_base +
			hw_info->top_irq_status),
			PC_POLL_DELAY_US, PC_POLL_TIMEOUT_US,
			IPE_RST_DONE_IRQ_STATUS_BIT, IPE_RST_DONE_IRQ_STATUS_BIT,
			&status);

		CAM_DBG(CAM_ICP, "ipe_top_irq_status = %u", status);

		if ((status & IPE_RST_DONE_IRQ_STATUS_BIT) == 0x1)
			break;
		retry_cnt++;
	}

	if (retry_cnt == HFI_MAX_POLL_TRY) {
		CAM_ERR(CAM_ICP, "IPE top rst failed status 0x%x", status);
		reset_ipe_top_fail = true;
	}

	cam_cpas_reg_read(core_info->cpas_handle,
		CAM_CPAS_REGBASE_CPASTOP, core_info->ipe_hw_info->pwr_ctrl,
		true, &pwr_ctrl);
	cam_cpas_reg_read(core_info->cpas_handle,
		CAM_CPAS_REGBASE_CPASTOP, core_info->ipe_hw_info->pwr_status,
		true, &pwr_status);
	CAM_DBG(CAM_ICP, "(After)pwr_ctrl = %x pwr_status = %x",
		pwr_ctrl, pwr_status);

	if (reset_ipe_cdm_fail || reset_ipe_top_fail)
		rc = -EAGAIN;
	else
		CAM_DBG(CAM_ICP, "IPE cdm and IPE top reset success");

	return rc;
}

int cam_ipe_process_cmd(void *device_priv, uint32_t cmd_type,
	void *cmd_args, uint32_t arg_size)
{
	struct cam_hw_info *ipe_dev = device_priv;
	struct cam_hw_soc_info *soc_info = NULL;
	struct cam_ipe_device_core_info *core_info = NULL;
	struct cam_ipe_device_hw_info *hw_info = NULL;
	int rc = 0;

	if (!device_priv) {
		CAM_ERR(CAM_ICP, "Invalid arguments");
		return -EINVAL;
	}

	if (cmd_type >= CAM_ICP_DEV_CMD_MAX) {
		CAM_ERR(CAM_ICP, "Invalid command : %x", cmd_type);
		return -EINVAL;
	}

	soc_info = &ipe_dev->soc_info;
	core_info = (struct cam_ipe_device_core_info *)ipe_dev->core_info;
	hw_info = core_info->ipe_hw_info;

	switch (cmd_type) {
	case CAM_ICP_DEV_CMD_VOTE_CPAS: {
		struct cam_icp_cpas_vote *cpas_vote = cmd_args;

		if (!cmd_args)
			return -EINVAL;

		cam_ipe_cpas_vote(core_info, cpas_vote);
		break;
	}

	case CAM_ICP_DEV_CMD_CPAS_START: {
		struct cam_icp_cpas_vote *cpas_vote = cmd_args;

		if (!cmd_args)
			return -EINVAL;

		if (!core_info->cpas_start) {
			rc = cam_cpas_start(core_info->cpas_handle,
				&cpas_vote->ahb_vote, &cpas_vote->axi_vote);
			core_info->cpas_start = true;
		}
		break;
	}

	case CAM_ICP_DEV_CMD_CPAS_STOP:
		if (core_info->cpas_start) {
			cam_cpas_stop(core_info->cpas_handle);
			core_info->cpas_start = false;
		}
		break;
	case CAM_ICP_DEV_CMD_POWER_COLLAPSE:
		rc = cam_ipe_handle_pc(ipe_dev);
		break;
	case CAM_ICP_DEV_CMD_POWER_RESUME:
		rc = cam_ipe_handle_resume(ipe_dev);
		break;
	case CAM_ICP_DEV_CMD_UPDATE_CLK: {
		struct cam_icp_dev_clk_update_cmd *clk_upd_cmd = cmd_args;
		struct cam_ahb_vote ahb_vote;
		uint32_t clk_rate = clk_upd_cmd->curr_clk_rate;
		int32_t clk_level  = 0, err = 0;

		CAM_DBG(CAM_PERF, "ipe_src_clk rate = %d", (int)clk_rate);
		if (!core_info->clk_enable) {
			if (clk_upd_cmd->dev_pc_enable) {
				cam_ipe_handle_pc(ipe_dev);
				cam_cpas_reg_write(core_info->cpas_handle,
					CAM_CPAS_REGBASE_CPASTOP,
					hw_info->pwr_ctrl, true, 0x0);
			}
			rc = cam_ipe_toggle_clk(soc_info, true);
			if (rc)
				CAM_ERR(CAM_ICP, "Enable failed");
			else
				core_info->clk_enable = true;
			if (clk_upd_cmd->dev_pc_enable) {
				rc = cam_ipe_handle_resume(ipe_dev);
				if (rc)
					CAM_ERR(CAM_ICP, "bps resume failed");
			}
		}
		CAM_DBG(CAM_PERF, "clock rate %d", clk_rate);

		rc = cam_ipe_update_clk_rate(soc_info, &clk_rate);
		if (rc)
			CAM_ERR(CAM_PERF, "Failed to update clk %d", clk_rate);

		err = cam_soc_util_get_clk_level(soc_info,
			clk_rate, soc_info->src_clk_idx,
			&clk_level);

		if (!err) {
			clk_upd_cmd->clk_level = clk_level;
			ahb_vote.type = CAM_VOTE_ABSOLUTE;
			ahb_vote.vote.level = clk_level;
			cam_cpas_update_ahb_vote(
				core_info->cpas_handle,
				&ahb_vote);
		}
		break;
	}
	case CAM_ICP_DEV_CMD_DISABLE_CLK:
		if (core_info->clk_enable == true)
			cam_ipe_toggle_clk(soc_info, false);
		core_info->clk_enable = false;
		break;
	case CAM_ICP_DEV_CMD_RESET:
		rc = cam_ipe_cmd_reset(soc_info, core_info);
		break;
	case CAM_ICP_DEV_CMD_DUMP_CLK: {
		rc = cam_soc_util_dump_clk(soc_info);
		break;
	}
	default:
		CAM_ERR(CAM_ICP, "Invalid Cmd Type:%u", cmd_type);
		rc = -EINVAL;
		break;
	}
	return rc;
}

irqreturn_t cam_ipe_irq(int irq_num, void *data)
{
	if (y900_ipe_reg_dbg || y900_ipe_poll)
		atomic_inc(&y900_ipe_irq_count);
	return IRQ_HANDLED;
}
