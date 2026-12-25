// SPDX-License-Identifier: GPL-2.0
/*
 * camss-csid-980.c
 *
 * Qualcomm MSM Camera Subsystem - CSID (CSI Decoder) Module
 *
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include "camss.h"
#include "camss-csid.h"
#include "camss-csid-gen3.h"

/* Reset and Command Registers */
#define CSID_RST_CFG				0xC
#define		RST_MODE				BIT(0)
#define		RST_LOCATION				BIT(4)

/* Reset and Command Registers */
#define CSID_RST_CMD				0x10
#define		SELECT_HW_RST				BIT(0)
#define		SELECT_IRQ_RST				BIT(2)
#define CSID_IRQ_CMD				0x14
#define		IRQ_CMD_CLEAR				BIT(0)

/* Register Update Commands, RUP/AUP */
#define CSID_RUP_CMD				0x18
#define CSID_AUP_CMD				0x1C
#define		CSID_RUP_AUP_RDI(rdi)			(BIT(8) << (rdi))
#define CSID_RUP_AUP_CMD			0x20
#define		RUP_SET					BIT(0)
#define		MUP					BIT(4)

#define CSID_LITE_RUP_AUP_CMD			0x18
#define		CSID_LITE_RUP_RDI(rdi)		(BIT(4) << (rdi))
#define		CSID_LITE_AUP_RDI(rdi)		(BIT(20) << (rdi))

/* Top level interrupt registers */
#define CSID_TOP_IRQ_STATUS			(csid_is_lite(csid) ? 0x7C : 0x84)
#define CSID_TOP_IRQ_MASK			(csid_is_lite(csid) ? 0x80 : 0x88)
#define CSID_TOP_IRQ_CLEAR			(csid_is_lite(csid) ? 0x84 : 0x8C)
#define CSID_TOP_IRQ_SET			(csid_is_lite(csid) ? 0x88 : 0x90)
#define		INFO_RST_DONE				BIT(0)
#define		CSI2_RX_IRQ_STATUS			BIT(2)
#define		BUF_DONE_IRQ_STATUS			BIT(csid_is_lite(csid) ? 13 : 3)

/* Buffer done interrupt registers */
#define CSID_BUF_DONE_IRQ_STATUS		(csid_is_lite(csid) ? 0x8C : 0xA4)
#define		BUF_DONE_IRQ_STATUS_RDI_OFFSET		(csid_is_lite(csid) ? 1 : 16)
#define CSID_BUF_DONE_IRQ_MASK			(csid_is_lite(csid) ? 0x90 : 0xA8)
#define CSID_BUF_DONE_IRQ_CLEAR			(csid_is_lite(csid) ? 0x94 : 0xAC)
#define CSID_BUF_DONE_IRQ_SET			(csid_is_lite(csid) ? 0x98 : 0xB0)

/* CSI2 RX interrupt registers */
#define CSID_CSI2_RX_IRQ_STATUS			(csid_is_lite(csid) ? 0x9C : 0xB4)
#define CSID_CSI2_RX_IRQ_MASK			(csid_is_lite(csid) ? 0xA0 : 0xB8)
#define CSID_CSI2_RX_IRQ_CLEAR			(csid_is_lite(csid) ? 0xA4 : 0xBC)
#define CSID_CSI2_RX_IRQ_SET			(csid_is_lite(csid) ? 0xA8 : 0xC0)

/* CSI2 RX Configuration */
#define CSID_CSI2_RX_CFG0			(csid_is_lite(csid) ? 0x200 : 0x400)
#define		CSI2_RX_CFG0_NUM_ACTIVE_LANES		0
#define		CSI2_RX_CFG0_PHY_SEL_BASE_IDX		1
#define		CSI2_RX_CFG0_DL0_INPUT_SEL		4
#define		CSI2_RX_CFG0_PHY_NUM_SEL		20
#define CSID_CSI2_RX_CFG1			(csid_is_lite(csid) ? 0x204 : 0x404)
#define		CSI2_RX_CFG1_ECC_CORRECTION_EN		BIT(0)
#define		CSI2_RX_CFG1_VC_MODE			BIT(2)

#define MSM_CSID_MAX_SRC_STREAMS_980		(csid_is_lite(csid) ? 4 : 5)

#define CSID_RDI_CFG0(rdi) \
	(csid_is_lite(csid) ? 0x500 + 0x100 * (rdi) : \
			      0xe00 + 0x200 * (rdi))
#define		RDI_CFG0_RETIME_BS			BIT(5)
#define		RDI_CFG0_TIMESTAMP_EN			BIT(6)
#define		RDI_CFG0_TIMESTAMP_STB_SEL		BIT(8)
#define		RDI_CFG0_DECODE_FORMAT			12
#define		RDI_CFG0_DT				16
#define		RDI_CFG0_VC				22
#define		RDI_CFG0_DT_ID				27
#define		RDI_CFG0_EN				BIT(31)

/* RDI Control and Configuration */
#define CSID_RDI_CTRL(rdi) \
	(csid_is_lite(csid) ? 0x504 + 0x100 * (rdi) : \
			      0xe04 + 0x200 * (rdi))
#define		RDI_CTRL_START_CMD			BIT(0)

#define CSID_RDI_CFG1(rdi) \
	(csid_is_lite(csid) ? 0x510 + 0x100 * (rdi) : \
			      0xe10 + 0x200 * (rdi))
#define		RDI_CFG1_DROP_H_EN			BIT(5)
#define		RDI_CFG1_DROP_V_EN			BIT(6)
#define		RDI_CFG1_CROP_H_EN			BIT(7)
#define		RDI_CFG1_CROP_V_EN			BIT(8)
#define		RDI_CFG1_PACKING_FORMAT_MIPI		BIT(15)

/* RDI Pixel Store Configuration */
#define CSID_RDI_PIX_STORE_CFG0(rdi)		(0xE14 + 0x200 * (rdi))
#define		RDI_PIX_STORE_CFG0_EN			BIT(0)
#define		RDI_PIX_STORE_CFG0_MIN_HBI		1

/* RDI IRQ Status in wrapper */
#define CSID_CSI2_RDIN_IRQ_STATUS(rdi) \
	((csid_is_lite(csid) ? 0xEC : 0x114) + 0x10 * (rdi))
#define CSID_CSI2_RDIN_IRQ_CLEAR(rdi) \
	((csid_is_lite(csid) ? 0xF4 : 0x11C) + 0x10 * (rdi))
#define		INFO_RUP_DONE				BIT(23)

/* IFE980 FD IPP0 + PPP registers (full CSID only). */
#define CSID_IPP0_CFG0			0x600
#define CSID_IPP0_CTRL			0x604
#define CSID_IPP0_FRAME_CFG		0x638
#define CSID_IPP0_FRAME_CFG_SINGLE	BIT(25)
#define CSID_IPP0_SUBSAMPLE_PATTERN	0x688
#define CSID_IPP0_SUBSAMPLE_PERIOD	0x68c
#define CSID_IPP0_IRQ_STATUS		0xd4
#define CSID_IPP0_IRQ_MASK		0xd8
#define CSID_IPP0_IRQ_CLEAR		0xdc
#define CSID_IPP0_TOP_IRQ		BIT(8)
#define CSID_IPP0_SOF			BIT(4)
#define CSID_IPP0_EOF			BIT(3)
#define CSID_IPP0_RUP_AUP		(BIT(0) | BIT(16))
#define CSID_FD_BUF_DONE		BIT(3)

static u32 csid_fd_update_mask(struct csid_device *csid, int port_id)
{
	if (csid->ipp_linked && port_id == VFE_LINE_PIX)
		return CSID_IPP0_RUP_AUP | CSID_RUP_AUP_RDI(0);

	return CSID_RUP_AUP_RDI(port_id);
}

static void __csid_full_aup_rup_trigger(struct csid_device *csid)
{
	/* trigger SET in combined register */
	writel(RUP_SET, csid->base + CSID_RUP_AUP_CMD);
}

static void __csid_addr_update(struct csid_device *csid, int port_id)
{
	if (csid_is_lite(csid)) {
		csid->addr_update |= CSID_LITE_AUP_RDI(port_id);
		/* Issue only AUP: this command register also contains RUP bits. */
		writel(CSID_LITE_AUP_RDI(port_id), csid->base + CSID_LITE_RUP_AUP_CMD);
	} else {
		u32 mask = csid_fd_update_mask(csid, port_id);

		csid->addr_update |= mask;
		/* Each command consumes one address for this path only. */
		writel(mask, csid->base + CSID_AUP_CMD);
		__csid_full_aup_rup_trigger(csid);
	}
}

static void __csid_addr_update_clear(struct csid_device *csid, int port_id)
{
	csid->addr_update &= ~(csid_is_lite(csid) ? CSID_LITE_AUP_RDI(port_id) :
						 csid_fd_update_mask(csid, port_id));
}

static void __csid_reg_update(struct csid_device *csid, int port_id)
{
	if (csid_is_lite(csid)) {
		csid->reg_update |= CSID_LITE_RUP_RDI(port_id);
		/* Do not repeat AUP while latching register configuration. */
		writel(CSID_LITE_RUP_RDI(port_id), csid->base + CSID_LITE_RUP_AUP_CMD);
	} else {
		u32 mask = csid_fd_update_mask(csid, port_id);

		csid->reg_update |= mask;
		writel(mask, csid->base + CSID_RUP_CMD);
		__csid_full_aup_rup_trigger(csid);
	}
}

static void __csid_reg_update_clear(struct csid_device *csid, int port_id)
{
	csid->reg_update &= ~(csid_is_lite(csid) ? CSID_LITE_RUP_RDI(port_id) :
						csid_fd_update_mask(csid, port_id));
}

static void __csid_configure_rx(struct csid_device *csid,
				struct csid_phy_config *phy)
{
	int val;

	val = (phy->lane_cnt - 1) << CSI2_RX_CFG0_NUM_ACTIVE_LANES;
	val |= phy->lane_assign << CSI2_RX_CFG0_DL0_INPUT_SEL;
	val |= (phy->csiphy_id + CSI2_RX_CFG0_PHY_SEL_BASE_IDX)
	       << CSI2_RX_CFG0_PHY_NUM_SEL;
	writel(val, csid->base + CSID_CSI2_RX_CFG0);

	val = CSI2_RX_CFG1_ECC_CORRECTION_EN;
	writel(val, csid->base + CSID_CSI2_RX_CFG1);
}

static void __csid_configure_rx_vc(struct csid_device *csid, int vc)
{
	int val;

	if (vc > 3) {
		val = readl(csid->base + CSID_CSI2_RX_CFG1);
		val |= CSI2_RX_CFG1_VC_MODE;
		writel(val, csid->base + CSID_CSI2_RX_CFG1);
	}
}

static void __csid_ctrl_rdi(struct csid_device *csid, int enable, u8 rdi)
{
	u32 rdi_ctrl_offset = CSID_RDI_CTRL(rdi);
	int val = 0;

	if (enable)
		val = RDI_CTRL_START_CMD;

	writel(val, csid->base + rdi_ctrl_offset);
}

static void __csid_configure_rdi_pix_store(struct csid_device *csid, u8 rdi)
{
	u32 val;

	/*
	 * Configure pixel store to allow absorption of hblanking or idle time.
	 * This helps with horizontal crop and prevents line buffer conflicts.
	 * Reset state is 0x8 which has MIN_HBI=4, we keep the default MIN_HBI
	 * and just enable the pixel store functionality.
	 */
	val = (4 << RDI_PIX_STORE_CFG0_MIN_HBI) | RDI_PIX_STORE_CFG0_EN;
	writel(val, csid->base + CSID_RDI_PIX_STORE_CFG0(rdi));
}

static void __csid_configure_rdi_stream(struct csid_device *csid, u8 enable, u8 port, u8 vc)
{
	u32 val;

	/* Source pads matching RDI channels on hardware.
	 * E.g. Pad 1 -> RDI0, Pad 2 -> RDI1, etc.
	 */
	struct v4l2_mbus_framefmt *input_format = &csid->fmt[MSM_CSID_PAD_FIRST_SRC + port];
	const struct csid_format_info *format = csid_get_fmt_entry(csid->res->formats->formats,
								   csid->res->formats->nformats,
								   input_format->code);

	/*
	 * DT_ID is a two bit bitfield that is concatenated with
	 * the four least significant bits of the five bit VC
	 * bitfield to generate an internal CID value.
	 *
	 * CSID_RDI_CFG0(vc)
	 * DT_ID : 28:27
	 * VC    : 26:22
	 * DT    : 21:16
	 *
	 * CID   : VC 3:0 << 2 | DT_ID 1:0
	 */
	u8 dt_id = vc & 0x03;
	u32 rdi_cfg0_offset = CSID_RDI_CFG0(port);
	u32 rdi_cfg1_offset = CSID_RDI_CFG1(port);
	u32 rdi_ctrl_offset = CSID_RDI_CTRL(port);

	val = RDI_CFG0_TIMESTAMP_EN;
	val |= RDI_CFG0_TIMESTAMP_STB_SEL;
	val |= RDI_CFG0_RETIME_BS;

	/* note: for non-RDI path, this should be format->decode_format */
	val |= DECODE_FORMAT_PAYLOAD_ONLY << RDI_CFG0_DECODE_FORMAT;
	val |= vc << RDI_CFG0_VC;
	val |= format->data_type << RDI_CFG0_DT;
	val |= dt_id << RDI_CFG0_DT_ID;
	writel(val, csid->base + rdi_cfg0_offset);

	val = RDI_CFG1_PACKING_FORMAT_MIPI;
	writel(val, csid->base + rdi_cfg1_offset);

	/* Configure pixel store using dedicated register in 980 */
	if (!csid_is_lite(csid))
		__csid_configure_rdi_pix_store(csid, port);

	val = 0;
	writel(val, csid->base + rdi_ctrl_offset);

	val = readl(csid->base + rdi_cfg0_offset);

	if (enable)
		val |= RDI_CFG0_EN;

	writel(val, csid->base + rdi_cfg0_offset);
}

static void csid_configure_ipp0(struct csid_device *csid, bool enable)
{
	const struct csid_format_info *format;
	u32 cfg;

	writel(0, csid->base + CSID_IPP0_CTRL);
	writel(0, csid->base + 0xc04);

	if (!enable) {
		writel(0, csid->base + CSID_IPP0_IRQ_MASK);
		writel(0, csid->base + CSID_BUF_DONE_IRQ_MASK);
		writel(0, csid->base + CSID_IPP0_CFG0);
		writel(0, csid->base + 0x28);
		writel(0, csid->base + 0xc00);
		writel(0, csid->base + 0xe04);
		writel(0, csid->base + 0xe00);
		return;
	}

	format = csid_get_fmt_entry(csid->res->formats->formats,
				   csid->res->formats->nformats,
				   csid->fmt[MSM_CSID_PAD_IPP].code);

	cfg = RDI_CFG0_TIMESTAMP_EN | RDI_CFG0_RETIME_BS | (2 << 8);
	cfg |= format->data_type << RDI_CFG0_DT;
	cfg |= format->decode_format << RDI_CFG0_DECODE_FORMAT;
	writel(cfg, csid->base + CSID_IPP0_CFG0);
	writel(CSID_IPP0_FRAME_CFG_SINGLE, csid->base + CSID_IPP0_FRAME_CFG);
	writel(1, csid->base + CSID_IPP0_SUBSAMPLE_PATTERN);
	writel(0, csid->base + CSID_IPP0_SUBSAMPLE_PERIOD);
	writel(CSID_IPP0_SOF | CSID_IPP0_EOF | INFO_RUP_DONE,
	       csid->base + CSID_IPP0_IRQ_CLEAR);
	writel(CSID_IPP0_SOF | CSID_IPP0_EOF | INFO_RUP_DONE,
	       csid->base + CSID_IPP0_IRQ_MASK);
	writel(CSID_FD_BUF_DONE, csid->base + CSID_BUF_DONE_IRQ_CLEAR);
	writel(CSID_FD_BUF_DONE, csid->base + CSID_BUF_DONE_IRQ_MASK);
	writel(IRQ_CMD_CLEAR, csid->base + CSID_IRQ_CMD);
	writel(cfg | RDI_CFG0_EN, csid->base + CSID_IPP0_CFG0);

	/* Enable PPP (feeds IFE980 TFEHAF10 CAF) slaved to RDI0 via SHDR cfg. */
	writel(cfg, csid->base + 0xc00);
	writel(0, csid->base + 0xc18);
	writel(0, csid->base + 0xc38);
	writel(0, csid->base + 0xc40);
	writel(0, csid->base + 0xc44);
	writel(0, csid->base + 0xc80);
	writel(0, csid->base + 0xc84);
	writel(1, csid->base + 0xc88);
	writel(0, csid->base + 0xc8c);
	writel(0, csid->base + 0x690);
	writel(0, csid->base + 0xc90);
	writel(0, csid->base + 0xcc8);
	writel(cfg | RDI_CFG0_EN, csid->base + 0xc00);

	writel(cfg, csid->base + 0xe00);
	writel(0, csid->base + 0xe10);
	writel(0, csid->base + 0xe48);
	writel(0, csid->base + 0xe4c);
	writel(1, csid->base + 0xe50);
	writel(0, csid->base + 0xe54);
	writel(cfg | RDI_CFG0_EN, csid->base + 0xe00);
	writel(0x10011, csid->base + 0x28);

	/* Commit startup RUP + AUP together for IPP0, PPP, and RDI0. */
	{
		u32 mask = CSID_IPP0_RUP_AUP | CSID_RUP_AUP_RDI(0);

		csid->reg_update |= mask;
		csid->addr_update |= mask;
		writel(csid->reg_update, csid->base + CSID_RUP_CMD);
		writel(csid->addr_update, csid->base + CSID_AUP_CMD);
		writel(RUP_SET, csid->base + CSID_RUP_AUP_CMD);
	}
	writel(RDI_CTRL_START_CMD, csid->base + CSID_IPP0_CTRL);
	writel(RDI_CTRL_START_CMD, csid->base + 0xc04);
	writel(RDI_CTRL_START_CMD, csid->base + 0xe04);
}

static void csid_configure_stream(struct csid_device *csid, u8 enable)
{
	u32 top_mask = INFO_RST_DONE;
	u32 buf_mask = 0;
	u8 i, k;

	if (csid->ipp_linked) {
		if (enable)
			__csid_configure_rx(csid, &csid->phy);
		csid_configure_ipp0(csid, enable);
		return;
	}

	__csid_configure_rx(csid, &csid->phy);

	for (i = 0; i < MSM_CSID_MAX_SRC_STREAMS_980; i++) {
		u32 mask = 0;

		if (enable && (csid->phy.en_vc & BIT(i))) {
			mask = INFO_RUP_DONE;
			top_mask |= BIT((csid_is_lite(csid) ? 8 : 16) + i);
			buf_mask |= BIT(BUF_DONE_IRQ_STATUS_RDI_OFFSET + i);
		}
		writel(mask, csid->base + CSID_CSI2_RDIN_IRQ_STATUS(i) + 4);
		writel(~0U, csid->base + CSID_CSI2_RDIN_IRQ_CLEAR(i));
	}
	if (enable)
		top_mask |= BUF_DONE_IRQ_STATUS;
	writel(buf_mask, csid->base + CSID_BUF_DONE_IRQ_MASK);
	writel(~0U, csid->base + CSID_BUF_DONE_IRQ_CLEAR);
	writel(top_mask, csid->base + CSID_TOP_IRQ_MASK);
	writel(~0U, csid->base + CSID_TOP_IRQ_CLEAR);
	writel(IRQ_CMD_CLEAR, csid->base + CSID_IRQ_CMD);

	for (i = 0; i < MSM_CSID_MAX_SRC_STREAMS_980; i++) {
		if (!(csid->phy.en_vc & BIT(i)))
			continue;

		__csid_configure_rdi_stream(csid, enable, i, 0);
		__csid_configure_rx_vc(csid, 0);

		/* Match initial queued buffers; stream-off must not enqueue AUP. */
		if (enable)
			for (k = 0; k < CAMSS_INIT_BUF_COUNT; k++)
				__csid_addr_update(csid, i);
		__csid_reg_update(csid, i);
		__csid_ctrl_rdi(csid, enable, i);
	}
}

static int csid_configure_testgen_pattern(struct csid_device *csid, s32 val)
{
	return 0;
}

static void csid_subdev_reg_update(struct csid_device *csid, int port_id, bool clear)
{
	if (clear)
		__csid_reg_update_clear(csid, port_id);
	else
		__csid_reg_update(csid, port_id);
}

static void csid_subdev_addr_update(struct csid_device *csid, int port_id, bool clear)
{
	if (clear)
		__csid_addr_update_clear(csid, port_id);
	else
		__csid_addr_update(csid, port_id);
}

/**
 * csid_isr - CSID module interrupt service routine
 * @irq: Interrupt line
 * @dev: CSID device
 *
 * Return IRQ_HANDLED on success
 */
static irqreturn_t csid_isr(int irq, void *dev)
{
	struct csid_device *csid = dev;
	u32 val, buf_done_val;
	u8 reset_done;
	int i;

	val = readl(csid->base + CSID_TOP_IRQ_STATUS);
	writel(val, csid->base + CSID_TOP_IRQ_CLEAR);

	reset_done = val & INFO_RST_DONE;

	buf_done_val = readl(csid->base + CSID_BUF_DONE_IRQ_STATUS);
	writel(buf_done_val, csid->base + CSID_BUF_DONE_IRQ_CLEAR);

	if (csid->ipp_linked) {
		u32 ipp = readl(csid->base + CSID_IPP0_IRQ_STATUS);

		writel(ipp, csid->base + CSID_IPP0_IRQ_CLEAR);

		if (ipp & INFO_RUP_DONE) {
			__csid_addr_update_clear(csid, VFE_LINE_PIX);
			__csid_reg_update_clear(csid, VFE_LINE_PIX);
		}
		if ((ipp & CSID_IPP0_SOF) &&
		    camss_vfe_fd_sof(csid->camss, csid->id))
			__csid_reg_update(csid, VFE_LINE_PIX);
		if (buf_done_val & CSID_FD_BUF_DONE)
			camss_buf_done(csid->camss, csid->id, VFE_LINE_PIX);
		dev_dbg_ratelimited(csid->camss->dev,
				    "CSID%u IPP0 status %#x, done %#x\n",
				    csid->id, ipp, buf_done_val);
	}

	for (i = 0; i < MSM_CSID_MAX_SRC_STREAMS_980; i++) {
		if (csid->phy.en_vc & BIT(i)) {
			val = readl(csid->base + CSID_CSI2_RDIN_IRQ_STATUS(i));
			writel(val, csid->base + CSID_CSI2_RDIN_IRQ_CLEAR(i));

			if (val & INFO_RUP_DONE) {
				__csid_addr_update_clear(csid, i);
				__csid_reg_update_clear(csid, i);
			}

			if (buf_done_val & BIT(BUF_DONE_IRQ_STATUS_RDI_OFFSET + i))
				camss_buf_done(csid->camss, csid->id, i);
		}
	}

	val = IRQ_CMD_CLEAR;
	writel(val, csid->base + CSID_IRQ_CMD);

	if (reset_done)
		complete(&csid->reset_complete);

	return IRQ_HANDLED;
}

/**
 * csid_reset - Trigger reset on CSID module and wait to complete
 * @csid: CSID device
 *
 * Return 0 on success or a negative error code otherwise
 */
static int csid_reset(struct csid_device *csid)
{
	unsigned long time;
	u32 val;
	int i;

	reinit_completion(&csid->reset_complete);

	val = INFO_RST_DONE | BUF_DONE_IRQ_STATUS;
	if (csid->ipp_linked)
		val |= CSID_IPP0_TOP_IRQ;
	writel(val, csid->base + CSID_TOP_IRQ_CLEAR);
	writel(val, csid->base + CSID_TOP_IRQ_MASK);

	val = 0;
	for (i = 0; i < MSM_CSID_MAX_SRC_STREAMS_980; i++) {
		if (csid->phy.en_vc & BIT(i)) {
			/*
			 * Only need to clear buf done IRQ status here,
			 * RUP done IRQ status will be cleared once isr
			 * strobe generated by CSID_RST_CMD
			 */
			val |= BIT(BUF_DONE_IRQ_STATUS_RDI_OFFSET + i);
		}
	}
	if (csid->ipp_linked)
		val |= CSID_FD_BUF_DONE;
	writel(val, csid->base + CSID_BUF_DONE_IRQ_CLEAR);
	writel(val, csid->base + CSID_BUF_DONE_IRQ_MASK);

	/* Clear all IRQ status with CLEAR bits set */
	val = IRQ_CMD_CLEAR;
	writel(val, csid->base + CSID_IRQ_CMD);

	val = RST_LOCATION | RST_MODE;
	writel(val, csid->base + CSID_RST_CFG);

	val = SELECT_HW_RST | SELECT_IRQ_RST;
	writel(val, csid->base + CSID_RST_CMD);

	time = wait_for_completion_timeout(&csid->reset_complete,
					   msecs_to_jiffies(CSID_RESET_TIMEOUT_MS));

	if (!time) {
		dev_err(csid->camss->dev, "CSID reset timeout\n");
		return -ETIMEDOUT;
	}

	return 0;
}

static void csid_subdev_init(struct csid_device *csid)
{
	csid->testgen.nmodes = CSID_PAYLOAD_MODE_DISABLED;
}

const struct csid_hw_ops csid_ops_980 = {
	.configure_stream = csid_configure_stream,
	.configure_testgen_pattern = csid_configure_testgen_pattern,
	.hw_version = csid_hw_version,
	.isr = csid_isr,
	.reset = csid_reset,
	.src_pad_code = csid_src_pad_code,
	.subdev_init = csid_subdev_init,
	.reg_update = csid_subdev_reg_update,
	.addr_update = csid_subdev_addr_update,
};
