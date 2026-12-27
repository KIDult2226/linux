// SPDX-License-Identifier: GPL-2.0
/*
 * camss-vfe-gen4.c
 *
 * Qualcomm MSM Camera Subsystem - VFE (Video Front End) Module gen4
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <linux/interrupt.h>
#include <linux/vmalloc.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/of.h>
#include <dt-bindings/clock/qcom,sm8750-camcc.h>

#include "camss.h"
#include "camss-vfe.h"

#define IS_VFE_980(vfe)		((vfe)->camss->res->version == CAMSS_8750)

#define BUS_REG_BASE_980	(vfe_is_lite(vfe) ? 0x200 : 0x800)
#define BUS_REG_BASE_1080	(vfe_is_lite(vfe) ? 0x800 : 0x1000)
#define BUS_REG_BASE \
	    (IS_VFE_980(vfe) ? BUS_REG_BASE_980 : BUS_REG_BASE_1080)

#define VFE_BUS_WM_CGC_OVERRIDE			(BUS_REG_BASE + 0x08)
#define		WM_CGC_OVERRIDE_ALL			(0x7FFFFFF)

#define VFE_BUS_WM_TEST_BUS_CTRL		(BUS_REG_BASE + 0x128)

#define VFE_BUS_WM_CFG(n)			(BUS_REG_BASE + 0x500 + (n) * 0x100)
#define		WM_CFG_EN				BIT(0)
#define		WM_VIR_FRM_EN				BIT(1)
#define		WM_CFG_MODE				BIT(16)
#define VFE_BUS_WM_IMAGE_ADDR(n)		(BUS_REG_BASE + 0x504 + (n) * 0x100)
#define VFE_BUS_WM_FRAME_INCR(n)		(BUS_REG_BASE + 0x508 + (n) * 0x100)
#define VFE_BUS_WM_IMAGE_CFG_0(n)		(BUS_REG_BASE + 0x50C + (n) * 0x100)
#define		WM_IMAGE_CFG_0_DEFAULT_WIDTH		(0xFFFF)
#define VFE_BUS_WM_IMAGE_CFG_1(n)		(BUS_REG_BASE + 0x510 + (n) * 0x100)
#define VFE_BUS_WM_CTXT_CFG(n)			(BUS_REG_BASE + 0x578 + (n) * 0x100)
#define VFE_BUS_WM_ADDR_CFG(n)			(BUS_REG_BASE + 0x570 + (n) * 0x100)
#define VFE_BUS_WM_IMAGE_CFG_2(n)		(BUS_REG_BASE + 0x514 + (n) * 0x100)
#define		WM_IMAGE_CFG_2_DEFAULT_STRIDE		(0xFFFF)
#define VFE_BUS_WM_PACKER_CFG(n)		(BUS_REG_BASE + 0x518 + (n) * 0x100)

#define VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(n)	(BUS_REG_BASE + 0x530 + (n) * 0x100)
#define VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(n)	(BUS_REG_BASE + 0x534 + (n) * 0x100)

/* VFE lite has no such registers */
#define VFE_BUS_WM_FRAMEDROP_PERIOD(n)		(BUS_REG_BASE + 0x538 + (n) * 0x100)
#define VFE_BUS_WM_FRAMEDROP_PATTERN(n)		(BUS_REG_BASE + 0x53C + (n) * 0x100)

#define VFE_BUS_WM_MMU_PREFETCH_CFG(n)		(BUS_REG_BASE + 0x560 + (n) * 0x100)
#define VFE_BUS_WM_MMU_PREFETCH_MAX_OFFSET(n)	(BUS_REG_BASE + 0x564 + (n) * 0x100)

/*
 * IFE write master client IDs
 *
 * VIDEO_FULL			0
 * VIDEO_DC4_Y			1
 * VIDEO_DC4_C			2
 * VIDEO_DC16_Y			3
 * VIDEO_DC16_C			4
 * DISPLAY_DS2_Y		5
 * DISPLAY_DS2_C		6
 * FD_Y				7
 * FD_C				8
 * RAW_OUT(1080)/IR_OUT(980)	9
 * STATS_AEC_BG			10
 * STATS_AEC_BHIST		11
 * STATS_TINTLESS_BG		12
 * STATS_AWB_BG			13
 * STATS_AWB_BFW		14
 * STATS_AF_BHIST		15
 * STATS_ALSC_BG		16
 * STATS_FLICKER_BAYERRS	17
 * STATS_TMC_BHIST		18
 * PDAF_0			19
 * PDAF_1			20
 * PDAF_2			21
 * PDAF_3			22
 * RDI0				23
 * RDI1				24
 * RDI2				25
 * RDI3				26
 * RDI4				27
 *
 * IFE Lite write master client IDs
 *
 * RDI0			0
 * RDI1			1
 * RDI2			2
 * RDI3			3
 * GAMMA		4
 * STATES_BE		5
 */
#define RDI_WM(n) ((vfe_is_lite(vfe) ? 0x0 : 0x17) + (n))

#define VFE980_FD_Y 7
#define VFE980_FD_C 8
#define VFE980_FD_AE_BG 10
#define VFE980_FD_CAF 22
#define VFE980_NV12_PACKER 3
#define VFE980_PLAIN64_PACKER 10

static bool vfe_is_fd(struct vfe_device *vfe, u8 line)
{
	return IS_VFE_980(vfe) && !vfe_is_lite(vfe) && line == VFE_LINE_PIX;
}

static void vfe_fd_wm_start(struct vfe_device *vfe, unsigned int wm,
			    unsigned int width, unsigned int height, unsigned int stride)
{
	writel(0, vfe->base + VFE_BUS_WM_CFG(wm));
	writel(stride * height >> 8, vfe->base + VFE_BUS_WM_FRAME_INCR(wm));
	writel(height << 16 | width, vfe->base + VFE_BUS_WM_IMAGE_CFG_0(wm));
	writel(0, vfe->base + VFE_BUS_WM_IMAGE_CFG_1(wm));
	writel(stride, vfe->base + VFE_BUS_WM_IMAGE_CFG_2(wm));
	writel(VFE980_NV12_PACKER, vfe->base + VFE_BUS_WM_PACKER_CFG(wm));
	writel(0, vfe->base + VFE_BUS_WM_ADDR_CFG(wm));
	writel(BIT(0), vfe->base + VFE_BUS_WM_CTXT_CFG(wm));
	writel(0, vfe->base + VFE_BUS_WM_FRAMEDROP_PERIOD(wm));
	writel(1, vfe->base + VFE_BUS_WM_FRAMEDROP_PATTERN(wm));
	writel(0, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(wm));
	writel(1, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(wm));
	writel(0, vfe->base + VFE_BUS_WM_MMU_PREFETCH_CFG(wm));
}

static void vfe_wm_start(struct vfe_device *vfe, u8 wm, struct vfe_line *line)
{
	struct v4l2_pix_format_mplane *pix =
		&line->video_out.active_fmt.fmt.pix_mp;

	if (vfe_is_fd(vfe, wm)) {
		writel(WM_CGC_OVERRIDE_ALL, vfe->base + VFE_BUS_WM_CGC_OVERRIDE);
		writel(0, vfe->base + 0x924); /* Select write and read context 0. */
		vfe_fd_wm_start(vfe, VFE980_FD_Y, pix->width, pix->height,
				pix->plane_fmt[0].bytesperline);
		vfe_fd_wm_start(vfe, VFE980_FD_C, pix->width, pix->height / 2,
				pix->plane_fmt[0].bytesperline);
		if (vfe->fd_iq.ae_bg_cpu) {
			writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_AE_BG));
			writel(READ_ONCE(vfe->fd_iq.ae_bg_frame_bytes) >> 8,
			       vfe->base + VFE_BUS_WM_FRAME_INCR(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_IMAGE_CFG_0(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_IMAGE_CFG_1(VFE980_FD_AE_BG));
			writel(1, vfe->base + VFE_BUS_WM_IMAGE_CFG_2(VFE980_FD_AE_BG));
			writel(VFE980_PLAIN64_PACKER,
			       vfe->base + VFE_BUS_WM_PACKER_CFG(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_ADDR_CFG(VFE980_FD_AE_BG));
			writel(BIT(0), vfe->base + VFE_BUS_WM_CTXT_CFG(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_FRAMEDROP_PERIOD(VFE980_FD_AE_BG));
			writel(1, vfe->base + VFE_BUS_WM_FRAMEDROP_PATTERN(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(VFE980_FD_AE_BG));
			writel(1, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(VFE980_FD_AE_BG));
			writel(0, vfe->base + VFE_BUS_WM_MMU_PREFETCH_CFG(VFE980_FD_AE_BG));
			writel(vfe->fd_iq.ae_bg_dma >> 8,
			       vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_AE_BG));
			writel(WM_CFG_EN | WM_CFG_MODE,
			       vfe->base + VFE_BUS_WM_CFG(VFE980_FD_AE_BG));
		}
		if (vfe->fd_iq.caf_cpu) {
			writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_CAF));
			writel(VFE980_FD_CAF_DMA_SIZE >> 8,
			       vfe->base + VFE_BUS_WM_FRAME_INCR(VFE980_FD_CAF));
			writel(VFE980_FD_CAF_DMA_SIZE,
			       vfe->base + VFE_BUS_WM_IMAGE_CFG_0(VFE980_FD_CAF));
			writel(0, vfe->base + VFE_BUS_WM_IMAGE_CFG_1(VFE980_FD_CAF));
			writel(VFE980_FD_CAF_DMA_SIZE,
			       vfe->base + VFE_BUS_WM_IMAGE_CFG_2(VFE980_FD_CAF));
			writel(BIT(0), vfe->base + VFE_BUS_WM_CTXT_CFG(VFE980_FD_CAF));
			writel(VFE980_PLAIN64_PACKER,
			       vfe->base + VFE_BUS_WM_PACKER_CFG(VFE980_FD_CAF));
			writel(0, vfe->base + VFE_BUS_WM_ADDR_CFG(VFE980_FD_CAF));
			writel(0, vfe->base + VFE_BUS_WM_FRAMEDROP_PERIOD(VFE980_FD_CAF));
			writel(1, vfe->base + VFE_BUS_WM_FRAMEDROP_PATTERN(VFE980_FD_CAF));
			writel(0, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(VFE980_FD_CAF));
			writel(1, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(VFE980_FD_CAF));
			writel(0, vfe->base + VFE_BUS_WM_MMU_PREFETCH_CFG(VFE980_FD_CAF));
			writel(vfe->fd_iq.caf_dma >> 8,
			       vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_CAF));
			writel(WM_CFG_EN | WM_CFG_MODE,
			       vfe->base + VFE_BUS_WM_CFG(VFE980_FD_CAF));
		}
		dev_info(vfe->camss->dev, "IFE980 FD configured write-master geometry\n");
		writel(U32_MAX, vfe->base + 0x84);
		writel(BIT(0), vfe->base + 0x7c);
		vfe980_program_fd(vfe, line->fmt[MSM_VFE_PAD_SINK].code,
				  line->fmt[MSM_VFE_PAD_SINK].width,
				  line->fmt[MSM_VFE_PAD_SINK].height,
				  pix->width, pix->height);
		dev_info(vfe->camss->dev, "IFE980 FD configured fixed IQ\n");
		return;
	}

	wm = RDI_WM(wm);

	/* no clock gating at bus input */
	writel(WM_CGC_OVERRIDE_ALL, vfe->base + VFE_BUS_WM_CGC_OVERRIDE);

	writel(0x0, vfe->base + VFE_BUS_WM_TEST_BUS_CTRL);

	writel(ALIGN(pix->plane_fmt[0].bytesperline, 16) * pix->height >> 8,
	       vfe->base + VFE_BUS_WM_FRAME_INCR(wm));
	writel((WM_IMAGE_CFG_0_DEFAULT_WIDTH & 0xFFFF),
	       vfe->base + VFE_BUS_WM_IMAGE_CFG_0(wm));
	writel(WM_IMAGE_CFG_2_DEFAULT_STRIDE,
	       vfe->base + VFE_BUS_WM_IMAGE_CFG_2(wm));
	writel(0, vfe->base + VFE_BUS_WM_PACKER_CFG(wm));

	/* no dropped frames, one irq per frame */
	if (!vfe_is_lite(vfe)) {
		writel(0, vfe->base + VFE_BUS_WM_FRAMEDROP_PERIOD(wm));
		writel(1, vfe->base + VFE_BUS_WM_FRAMEDROP_PATTERN(wm));
	}

	writel(0, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PERIOD(wm));
	writel(1, vfe->base + VFE_BUS_WM_IRQ_SUBSAMPLE_PATTERN(wm));

	writel(1, vfe->base + VFE_BUS_WM_MMU_PREFETCH_CFG(wm));
	writel(0xFFFFFFFF, vfe->base + VFE_BUS_WM_MMU_PREFETCH_MAX_OFFSET(wm));

	writel(WM_CFG_EN | WM_CFG_MODE, vfe->base + VFE_BUS_WM_CFG(wm));
}

static void vfe_wm_stop(struct vfe_device *vfe, u8 wm)
{
	if (vfe_is_fd(vfe, wm)) {
		writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_Y));
		writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_C));
		writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_AE_BG));
		writel(0, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_CAF));
		return;
	}

	wm = RDI_WM(wm);
	writel(0, vfe->base + VFE_BUS_WM_CFG(wm));
}

static void vfe_wm_update(struct vfe_device *vfe, u8 wm, u32 addr,
			  struct vfe_line *line)
{
	if (vfe_is_fd(vfe, wm)) {
		const struct v4l2_pix_format_mplane *pix = &line->video_out.active_fmt.fmt.pix_mp;
		u32 chroma = addr + pix->plane_fmt[0].bytesperline * pix->height;

		writel(addr >> 8, vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_Y));
		writel(chroma >> 8, vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_C));
		writel(WM_CFG_EN, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_Y));
		writel(WM_CFG_EN, vfe->base + VFE_BUS_WM_CFG(VFE980_FD_C));
		if (vfe->fd_iq.ae_bg_cpu) {
			writel(READ_ONCE(vfe->fd_iq.ae_bg_frame_bytes) >> 8,
			       vfe->base + VFE_BUS_WM_FRAME_INCR(VFE980_FD_AE_BG));
			writel(vfe->fd_iq.ae_bg_dma >> 8,
			       vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_AE_BG));
		}
		if (vfe->fd_iq.caf_cpu)
			writel(vfe->fd_iq.caf_dma >> 8,
			       vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_CAF));
		return;
	}

	wm = RDI_WM(wm);
	writel(addr >> 8, vfe->base + VFE_BUS_WM_IMAGE_ADDR(wm));

	dev_dbg(vfe->camss->dev, "wm:%d, image buf addr:0x%x\n", wm, addr);
}

static void vfe_reg_update(struct vfe_device *vfe, enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_reg_update(vfe->camss, vfe->id, port_id, false);
}

static inline void vfe_reg_update_clear(struct vfe_device *vfe,
					enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_reg_update(vfe->camss, vfe->id, port_id, true);
}

static void vfe_addr_update(struct vfe_device *vfe, enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_addr_update(vfe->camss, vfe->id, port_id, false);
}

static void vfe_addr_update_clear(struct vfe_device *vfe,
				  enum vfe_line_id line_id)
{
	int port_id = line_id;

	camss_addr_update(vfe->camss, vfe->id, port_id, true);
}

static const struct camss_video_ops vfe_video_ops_gen4 = {
	.queue_buffer = vfe_queue_buffer_v2,
	.flush_buffers = vfe_flush_buffers,
};

static void vfe_subdev_init(struct device *dev, struct vfe_device *vfe)
{
	vfe->video_ops = vfe_video_ops_gen4;
}

static void vfe_global_reset(struct vfe_device *vfe)
{
	vfe_isr_reset_ack(vfe);
}

static irqreturn_t vfe_isr(int irq, void *dev)
{
	/* nop */
	return IRQ_HANDLED;
}

static int vfe_halt(struct vfe_device *vfe)
{
	/* rely on vfe_disable_output() to stop the VFE */
	return 0;
}

static int vfe_fd_enable_clocks(struct vfe_device *vfe)
{
	static const unsigned int bayer_ids[3][3] = {
		[0] = {
			CAM_CC_TFE_0_BAYER_FAST_AHB_CLK,
			CAM_CC_TFE_0_BAYER_CLK,
			CAM_CC_CAMNOC_RT_TFE_0_BAYER_CLK,
		},
		[1] = {
			CAM_CC_TFE_1_BAYER_FAST_AHB_CLK,
			CAM_CC_TFE_1_BAYER_CLK,
			CAM_CC_CAMNOC_RT_TFE_1_BAYER_CLK,
		},
		[2] = {
			CAM_CC_TFE_2_BAYER_FAST_AHB_CLK,
			CAM_CC_TFE_2_BAYER_CLK,
			CAM_CC_CAMNOC_RT_TFE_2_BAYER_CLK,
		},
	};
	static const unsigned int main_ids[3] = {
		CAM_CC_TFE_0_MAIN_CLK,
		CAM_CC_TFE_1_MAIN_CLK,
		CAM_CC_TFE_2_MAIN_CLK,
	};
	static const char *const clk_names[3] = { "vfe0", "vfe1", "vfe2" };
	struct device_node *node = vfe->camss->dev->of_node;
	struct of_phandle_args spec;
	int index, ret;
	unsigned int i;

	if (vfe->id >= ARRAY_SIZE(bayer_ids))
		return -EINVAL;

	/*
	 * The 7.3.7 board DT lists only the main IFE clocks. Use this VFE's
	 * main clock phandle to obtain its Bayer gates from the same CAMCC.
	 */
	index = of_property_match_string(node, "clock-names", clk_names[vfe->id]);
	if (index < 0)
		return index;
	ret = of_parse_phandle_with_args(node, "clocks", "#clock-cells", index, &spec);
	if (ret)
		return ret;
	if (spec.args_count != 1 || spec.args[0] != main_ids[vfe->id]) {
		ret = -EINVAL;
		goto put_node;
	}

	for (i = 0; i < ARRAY_SIZE(bayer_ids[0]); i++) {
		struct clk *clk;

		spec.args[0] = bayer_ids[vfe->id][i];
		clk = of_clk_get_from_provider(&spec);
		if (IS_ERR(clk)) {
			ret = PTR_ERR(clk);
			goto put_clocks;
		}
		vfe->fd_clocks[i].clk = clk;
	}
	ret = clk_bulk_prepare_enable(i, vfe->fd_clocks);
	if (ret)
		goto put_clocks;
	of_node_put(spec.np);

	return 0;

put_clocks:
	clk_bulk_put(i, vfe->fd_clocks);
put_node:
	of_node_put(spec.np);
	return ret;
}

static void vfe_fd_disable_clocks(struct vfe_device *vfe)
{
	clk_bulk_disable_unprepare(ARRAY_SIZE(vfe->fd_clocks), vfe->fd_clocks);
	clk_bulk_put(ARRAY_SIZE(vfe->fd_clocks), vfe->fd_clocks);
}

static int vfe_gen4_enable(struct vfe_line *line)
{
	struct vfe_device *vfe = to_vfe(line);
	struct iommu_domain *domain;
	struct media_pad *pad;
	struct v4l2_subdev *sensor;
	bool ae_new = false, caf_new = false;
	int ret;

	if (!vfe_is_fd(vfe, line->id))
		return vfe_enable_v2(line);

	domain = iommu_get_domain_for_dev(vfe->camss->dev);
	if (!domain || !iommu_is_dma_domain(domain))
		return -ENODEV;

	pad = camss_find_sensor_pad(&line->subdev.entity);
	if (!pad)
		return -ENOLINK;
	sensor = media_entity_to_v4l2_subdev(pad->entity);
	if (!sensor->dev)
		return -EINVAL;

	ret = vfe_fd_enable_clocks(vfe);
	if (ret)
		return ret;

	if (!vfe->fd_iq.ae_bg_snapshot) {
		vfe->fd_iq.ae_bg_snapshot = devm_kzalloc(vfe->camss->dev,
							 VFE980_FD_AE_BG_BUF_SIZE,
							 GFP_KERNEL);
		if (!vfe->fd_iq.ae_bg_snapshot) {
			vfe_fd_disable_clocks(vfe);
			return -ENOMEM;
		}
	}

	if (!vfe->fd_iq.ae_bg64_snapshot) {
		vfe->fd_iq.ae_bg64_snapshot = vzalloc(VFE980_FD_AE_BG64_BUF_SIZE);
		if (!vfe->fd_iq.ae_bg64_snapshot) {
			vfe_fd_disable_clocks(vfe);
			return -ENOMEM;
		}
	}

	/*
	 * Keep the AE/CAF coherent buffers allocated across enable/disable.
	 * The VFE write masters can still have posted writes in flight while
	 * the stream is being torn down; unmapping these buffers in
	 * vfe_gen4_disable() raced with those writes and produced SMMU
	 * translation faults (SID 0x1c00).  They are freed once at device
	 * removal in msm_vfe_unregister_entities().
	 */
	if (!vfe->fd_iq.ae_bg_cpu) {
		vfe->fd_iq.ae_bg_cpu = dma_alloc_coherent(vfe->camss->dev,
							  VFE980_FD_AE_BG_DMA_ALLOC_SIZE,
							  &vfe->fd_iq.ae_bg_dma,
							  GFP_KERNEL);
		if (!vfe->fd_iq.ae_bg_cpu) {
			vfe_fd_disable_clocks(vfe);
			return -ENOMEM;
		}
		ae_new = true;
	}

	if (!vfe->fd_iq.caf_snapshot) {
		vfe->fd_iq.caf_snapshot = devm_kzalloc(vfe->camss->dev,
						       VFE980_FD_CAF_BUF_SIZE,
						       GFP_KERNEL);
		if (!vfe->fd_iq.caf_snapshot) {
			if (ae_new) {
				dma_free_coherent(vfe->camss->dev,
						  VFE980_FD_AE_BG_DMA_ALLOC_SIZE,
						  vfe->fd_iq.ae_bg_cpu,
						  vfe->fd_iq.ae_bg_dma);
				vfe->fd_iq.ae_bg_cpu = NULL;
				vfe->fd_iq.ae_bg_dma = 0;
			}
			vfe_fd_disable_clocks(vfe);
			return -ENOMEM;
		}
	}

	if (!vfe->fd_iq.caf_cpu) {
		vfe->fd_iq.caf_cpu = dma_alloc_coherent(vfe->camss->dev,
							VFE980_FD_CAF_DMA_SIZE,
							&vfe->fd_iq.caf_dma,
							GFP_KERNEL);
		if (!vfe->fd_iq.caf_cpu) {
			if (ae_new) {
				dma_free_coherent(vfe->camss->dev,
						  VFE980_FD_AE_BG_DMA_ALLOC_SIZE,
						  vfe->fd_iq.ae_bg_cpu,
						  vfe->fd_iq.ae_bg_dma);
				vfe->fd_iq.ae_bg_cpu = NULL;
				vfe->fd_iq.ae_bg_dma = 0;
			}
			vfe_fd_disable_clocks(vfe);
			return -ENOMEM;
		}
		caf_new = true;
	}

	dev_info(vfe->camss->dev, "IFE980 FD enabled Bayer clocks\n");
	ret = vfe_enable_v2(line);
	if (ret) {
		if (caf_new) {
			dma_free_coherent(vfe->camss->dev,
					  VFE980_FD_CAF_DMA_SIZE,
					  vfe->fd_iq.caf_cpu,
					  vfe->fd_iq.caf_dma);
			vfe->fd_iq.caf_cpu = NULL;
			vfe->fd_iq.caf_dma = 0;
		}
		if (ae_new) {
			dma_free_coherent(vfe->camss->dev,
					  VFE980_FD_AE_BG_DMA_ALLOC_SIZE,
					  vfe->fd_iq.ae_bg_cpu,
					  vfe->fd_iq.ae_bg_dma);
			vfe->fd_iq.ae_bg_cpu = NULL;
			vfe->fd_iq.ae_bg_dma = 0;
		}
		vfe_fd_disable_clocks(vfe);
	}

	return ret;
}

static int vfe_gen4_disable(struct vfe_line *line)
{
	struct vfe_device *vfe = to_vfe(line);
	int ret;

	if (vfe_is_fd(vfe, line->id))
		dev_info(vfe->camss->dev,
			 "IFE980 FD top=%#x ipp=%#x bus=%#x ccif=%#x overflow=%#x image=%#x ae_dma=%pad caf_dma=%pad pix_y=%#x pix_c=%#x\n",
			 readl(vfe->base + 0x88), readl(vfe->base + 0x90),
			 readl(vfe->base + 0x828),
			 readl(vfe->base + 0x864), readl(vfe->base + 0x868),
			 readl(vfe->base + 0x870),
			 &vfe->fd_iq.ae_bg_dma, &vfe->fd_iq.caf_dma,
			 readl(vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_Y)),
			 readl(vfe->base + VFE_BUS_WM_IMAGE_ADDR(VFE980_FD_C)));
	ret = vfe_disable(line);

	if (vfe_is_fd(vfe, line->id)) {
		unsigned long flags;

		/*
		 * vfe_disable() resets the VFE and waits for the reset ack,
		 * but the write masters may still have posted writes in
		 * flight.  Let them drain before returning to vb2 (which
		 * unmaps the output buffers) and before disabling clocks.
		 * The AE/CAF coherent buffers remain mapped across stop/start
		 * and are freed at device removal.
		 */
		usleep_range(2000, 3000);
		mb();

		spin_lock_irqsave(&vfe->fd_iq.lock, flags);
		if (vfe->fd_iq.ae_bg_cpu && vfe->fd_iq.ae_bg_snapshot)
			memcpy(vfe->fd_iq.ae_bg_snapshot, vfe->fd_iq.ae_bg_cpu,
			       VFE980_FD_AE_BG_BUF_SIZE);
		if (vfe->fd_iq.caf_cpu && vfe->fd_iq.caf_snapshot)
			memcpy(vfe->fd_iq.caf_snapshot, vfe->fd_iq.caf_cpu,
			       VFE980_FD_CAF_BUF_SIZE);
		spin_unlock_irqrestore(&vfe->fd_iq.lock, flags);

		vfe_fd_disable_clocks(vfe);
	}

	return ret;
}

const struct vfe_hw_ops vfe_ops_gen4 = {
	.addr_update = vfe_addr_update,
	.addr_update_clear = vfe_addr_update_clear,
	.global_reset = vfe_global_reset,
	.hw_version = vfe_hw_version,
	.isr = vfe_isr,
	.pm_domain_off = vfe_pm_domain_off,
	.pm_domain_on = vfe_pm_domain_on,
	.reg_update = vfe_reg_update,
	.reg_update_clear = vfe_reg_update_clear,
	.subdev_init = vfe_subdev_init,
	.vfe_disable = vfe_gen4_disable,
	.vfe_enable = vfe_gen4_enable,
	.vfe_halt = vfe_halt,
	.vfe_wm_start = vfe_wm_start,
	.vfe_wm_stop = vfe_wm_stop,
	.vfe_buf_done = vfe_buf_done,
	.vfe_wm_update = vfe_wm_update,
};
