// SPDX-License-Identifier: GPL-2.0
/*
 * SM8750 IFE2 FD pipeline configuration and IQ parameter programming.
 * Input: even SBGGR10 Bayer, VC0, single exposure in context 0.
 * Output: dynamic NV12 via MNDS23 + CRC13 + WM7/WM8.
 * IQ blocks: CC131 (3x3 CCM + WB in [G, B, R]), GLUT160 (64-entry MMIO DMI
 * gamma LUT with ping-pong bank switching), and CST120 (RGB->YUV).
 */
#include <linux/io.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "camss-vfe.h"

#define VFE980_CC131_CTX_CFG		0x65f4
#define VFE980_CC131_MODULE_CFG		0x6460
#define VFE980_CC131_COEFF_BASE		0x6468
#define VFE980_WB141_GAIN_BASE		0xe068
#define VFE980_CG142_GAIN0_REG		0xda70
#define VFE980_CG142_GAIN1_REG		0xda74
#define VFE980_CG142_BLS_BASE		0xda78
#define VFE980_CG142_OFFSET_BASE	0xda88

#define VFE980_GLUT_DMI_CFG		0x6b08
#define VFE980_GLUT_DMI_LUT_CFG		0x6b0c
#define VFE980_GLUT_DMI_DATA		0x6b10
#define VFE980_GLUT_DMI_BANK_CFG	0x6b58
#define VFE980_GLUT_MOD_BANK_CFG	0x6b5c
#define VFE980_GLUT_MODULE_CFG		0x6b60
#define VFE980_GLUT_CTX_CFG		0x6cf4

#define VFE980_CST120_CTX_CFG		0x6ef4
#define VFE980_CST120_MODULE_CFG	0x6d60
#define VFE980_CST120_COEFF_BASE	0x6d68

#define VFE980_LSC_DMI_CFG		0xdc08
#define VFE980_LSC_DMI_LUT_CFG		0xdc0c
#define VFE980_LSC_DMI_DATA		0xdc10
#define VFE980_LSC_DMI_BANK_CFG		0xdc58
#define VFE980_LSC_MOD_BANK_CFG		0xdc5c
#define VFE980_LSC_MODULE_CFG		0xdc60
#define VFE980_LSC_MODULE_EN_BASE	0x00000025
#define VFE980_LSC_MODULE_EN_VAL	0x22003025
#define VFE980_LSC_RADIAL_ENTRIES	256
#define VFE980_LSC_CTX_CFG		0xddf4

#define VFE980_ABF_DMI_CFG		0xd808
#define VFE980_ABF_DMI_LUT_CFG		0xd80c
#define VFE980_ABF_DMI_DATA		0xd810
#define VFE980_ABF_DMI_BANK_CFG		0xd858
#define VFE980_ABF_MOD_BANK_CFG		0xd85c
#define VFE980_ABF_MODULE_CFG		0xd860
#define VFE980_ABF_MODULE_EN_VAL	0x10101
#define VFE980_ABF_D860_MASK		0x00111101U
#define VFE980_PDPC_CFG_MASK		0x0001b301U
#define VFE980_PDPC_CFG_REG		0xd460
#define VFE980_ABF_LUT_ENTRIES		64

#define VFE980_AE_BG_BASE		0x5260
#define VFE980_AE_BG_CTX_CFG		0x53f4
#define VFE980_HAF_DMI_CFG		0x9308
#define VFE980_HAF_DMI_LUT_CFG		0x930c
#define VFE980_HAF_DMI_DATA		0x9310
#define VFE980_HAF_DMI_BANK_CFG		0x9358

struct vfe980_register {
	u16 offset;
	u32 value;
};

/*
 * Static single-context front-end profile. Dynamic geometry and IQ blocks
 * (CC131, GLUT160, CST120) are programmed separately.
 */
static const struct vfe980_register vfe980_fd_profile[] = {
	/* Common input and FD throttles. */
	{ 0x0024, 0 }, { 0x0028, 0 }, { 0x002c, 0 },
	{ 0x0048, 0 }, { 0x004c, 0 },
	/* Disable the separate comp/decomp bypass branch for FD-only capture. */
	{ 0x8ef4, 0 }, { 0x8d60, 0 },

	/* Fixed BGGR input phase, with unity defaults. */
	{ 0xdbf4, 0 }, { 0xda60, 0x100001 },
	{ 0xda68, 0xca }, { 0xda6c, 0x9c },
	{ 0xda70, 0x4620462 }, { 0xda74, 0x4620462 },
	{ 0xda78, 0x402 }, { 0xda7c, 0x401 },
	{ 0xda80, 0x401 }, { 0xda84, 0x401 },
	{ 0xda88, 0 }, { 0xda8c, 0 }, { 0xda90, 0 }, { 0xda94, 0 },
	{ 0xe1f4, 0 }, { 0xe060, 1 },
	{ 0xe068, 0x400 }, { 0xe06c, 0x400 }, { 0xe070, 0x400 },
	{ 0xe074, 0 }, { 0xe078, 0 }, { 0xe07c, 0 },
	{ 0xe080, 0 }, { 0xe084, 0 }, { 0xe088, 0 },

	/* Front-end compander (CompDecomp20 type 2): 14-bit linear -> companded. */
	{ 0xe3f4, 0 }, { 0xe260, 9 },
	{ 0xe268, 0x0 }, { 0xe26c, 0x400 }, { 0xe270, 0x5e8 },
	{ 0xe274, 0x830 }, { 0xe278, 0xac8 }, { 0xe27c, 0xdcc },
	{ 0xe280, 0x112c }, { 0xe284, 0x14ec }, { 0xe288, 0x18f8 },
	{ 0xe28c, 0x1d74 }, { 0xe290, 0x224c }, { 0xe294, 0x2784 },
	{ 0xe298, 0x2d1c }, { 0xe29c, 0x32f8 }, { 0xe2a0, 0x394c },
	{ 0xe2b4, 0x0 }, { 0xe2b8, 0x0 }, { 0xe2bc, 0x100 },
	{ 0xe2c0, 0x137 }, { 0xe2c4, 0x16e }, { 0xe2c8, 0x1a4 },
	{ 0xe2cc, 0x1db }, { 0xe2d0, 0x212 }, { 0xe2d4, 0x249 },
	{ 0xe2d8, 0x27f }, { 0xe2dc, 0x2b6 }, { 0xe2e0, 0x2ed },
	{ 0xe2e4, 0x324 }, { 0xe2e8, 0x35b }, { 0xe2ec, 0x391 },
	{ 0xe2f0, 0x3c8 },
	{ 0xe300, 0x20000000 }, { 0xe304, 0x303839b4 }, { 0xe308, 0x247a29a3 },
	{ 0xe30c, 0x3aab2098 }, { 0xe310, 0x310f3560 }, { 0xe314, 0x2a282d6b },
	{ 0xe318, 0x24dd2754 }, { 0xe31c, 0x20d722c4 },
	{ 0xe334, 0xf000e }, { 0xe338, 0x110011 }, { 0xe33c, 0x110011 },
	{ 0xe340, 0x120011 }, { 0xe344, 0x120012 }, { 0xe348, 0x120012 },
	{ 0xe34c, 0x120012 }, { 0xe350, 0x120012 },

	/* BDS2 demosaic. */
	{ 0x78f4, 0 }, { 0x7760, 1 }, { 0x7794, 0x100 },
	{ 0x7768, 0 }, { 0x776c, 0 }, { 0x7770, 0 }, { 0x7774, 0 },
	{ 0x7778, 0 }, { 0x777c, 0 }, { 0x7780, 0 }, { 0x7784, 0 },
	{ 0x7788, 0 }, { 0x778c, 0 }, { 0x7790, 0 },
	{ 0x78a0, 0x4001 }, { 0x78a4, 0x80 }, { 0x78a8, 0x80 },
	{ 0x78ac, 0x66 }, { 0x78e4, 1 },

	/* FD comp/decomp. */
	{ 0x63f4, 0x400 }, { 0x6260, 9 },
	{ 0x6268, 0 }, { 0x626c, 0x400 }, { 0x6270, 0x4dc },
	{ 0x6274, 0x5b8 }, { 0x6278, 0x690 }, { 0x627c, 0x76c },
	{ 0x6280, 0x848 }, { 0x6284, 0x924 }, { 0x6288, 0x9fc },
	{ 0x628c, 0xad8 }, { 0x6290, 0xbb4 }, { 0x6294, 0xc90 },
	{ 0x6298, 0xd6c }, { 0x629c, 0xe44 }, { 0x62a0, 0xf20 },
	{ 0x62b4, 0 }, { 0x62b8, 0 }, { 0x62bc, 0x100 },
	{ 0x62c0, 0x17a }, { 0x62c4, 0x20c }, { 0x62c8, 0x2b2 },
	{ 0x62cc, 0x373 }, { 0x62d0, 0x44b }, { 0x62d4, 0x53b },
	{ 0x62d8, 0x63e }, { 0x62dc, 0x75d }, { 0x62e0, 0x893 },
	{ 0x62e4, 0x9e1 }, { 0x62e8, 0xb47 }, { 0x62ec, 0xcbe },
	{ 0x62f0, 0xe53 },
	{ 0x6300, 0x20000000 }, { 0x6304, 0x2a79237e }, { 0x6308, 0x3825312f },
	{ 0x630c, 0x22e93ed6 }, { 0x6310, 0x29bf265f }, { 0x6314, 0x30952d17 },
	{ 0x6318, 0x378e3413 }, { 0x631c, 0x3d6b3ae9 },
	{ 0x6334, 0xf000e }, { 0x6338, 0xe000e }, { 0x633c, 0xe000e },
	{ 0x6340, 0xd000e }, { 0x6344, 0xd000d }, { 0x6348, 0xd000d },
	{ 0x634c, 0xd000d }, { 0x6350, 0xd000d },

	/* Bypass GTM; GLUT160 is programmed via MMIO DMI. */
	{ 0x6660, 0 },

	/* MNDS23 and CRC13 static controls. */
	{ 0x6f60, 1 }, { 0x6f64, 0x600 },
	{ 0x6f70, 0 },
	{ 0x6f78, 0 }, { 0x6f7c, 0 }, { 0x6f80, 0 }, { 0x6f84, 0 },
	{ 0x7160, 1 }, { 0x7164, 0x600 },
	{ 0x7170, 0 },
	{ 0x7178, 0 }, { 0x717c, 0 }, { 0x7180, 0 }, { 0x7184, 0 },
	{ 0x7360, 0xe01 },
	{ 0x7370, 0 }, { 0x7374, 0x10 }, { 0x7378, 0 }, { 0x737c, 0 },
	{ 0x7380, 0 }, { 0x7384, 0 }, { 0x7388, 0xff },
	{ 0x738c, 0 }, { 0x7390, 0 }, { 0x7394, 0 },
	{ 0x7560, 0x3e01 },
	{ 0x7570, 0 }, { 0x7574, 0x10 }, { 0x7578, 0 }, { 0x757c, 0x10 },
	{ 0x7580, 0 }, { 0x7584, 0 }, { 0x7588, 0xff }, { 0x758c, 0xff },
	{ 0x7590, 0 }, { 0x7594, 0 },
};

/* Identity 3x3 CCM in Q8 (1.0 = 0x100, range -8.0..+7.996) in [G, B, R] order. */
static const u32 vfe980_fd_default_cc131[VFE980_FD_CC131_WORDS] = {
	0x00000100, 0x00000000,
	0x01000000, 0x00000000,
	0x00000000, 0x00000100,
	0x00000000, 0x00000000, 0x00000000, 0x00000001,
};

/*
 * 64-entry piecewise-linear sRGB (gamma 1/2.2) LUT for GLUT160:
 * [9:0]   = 10-bit unsigned base (0..1023)
 * [19:10] = 10-bit signed delta (next_base - base)
 */
static const u32 vfe980_fd_default_srgb_lut[VFE980_FD_GLUT_ENTRIES] = {
	0x26800, 0x0e89a, 0x0acd4, 0x08cff, 0x07d22, 0x07141, 0x0655d, 0x06176,
	0x0558e, 0x055a3, 0x04db8, 0x04dcb, 0x049de, 0x045f0, 0x04201, 0x04211,
	0x03e21, 0x03e30, 0x03a3f, 0x03a4d, 0x0365b, 0x03a68, 0x03276, 0x03682,
	0x0328f, 0x0329b, 0x032a7, 0x032b3, 0x02ebf, 0x02eca, 0x02ed5, 0x02ee0,
	0x02aeb, 0x02af5, 0x02eff, 0x02b0a, 0x02714, 0x02b1d, 0x02b27, 0x02731,
	0x02b3a, 0x02744, 0x0274d, 0x02756, 0x0275f, 0x02368, 0x02770, 0x02779,
	0x02382, 0x0238a, 0x02792, 0x0239b, 0x023a3, 0x023ab, 0x023b3, 0x023bb,
	0x023c3, 0x01fcb, 0x023d2, 0x01fda, 0x023e1, 0x01fe9, 0x023f0, 0x01ff8,
};

/* BT.601 10-bit full-range RGB([G, B, R]) -> YUV matrix. */
static const u32 vfe980_fd_default_cst120[VFE980_FD_CST120_WORDS] = {
	0x00750259, 0x00000132, 0x00000000, 0x00000000, 0x00000000, 0x000003ff,
	0x01fe1eae, 0x00001f54, 0x00000200, 0x00000000, 0x00000000, 0x000003ff,
	0x1fad1e55, 0x000001fe, 0x00000200, 0x00000000, 0x00000000, 0x000003ff,
};

static const u32 vfe980_fd_abf_d870[VFE980_FD_ABF_D870_WORDS] = {
	0x32103210, 0x0, 0x10100303, 0x40, 0x3ff, 0x68ae80,
	0xa, 0x28f, 0x5c20a3c, 0xffffffff, 0xffffffff, 0x0,
};
static const u32 vfe980_fd_abf_d900[VFE980_FD_ABF_D900_WORDS] = {
	0x0, 0x0, 0x4000a0, 0x9cf, 0x9cf, 0x1f9e8,
	0x1f7c8, 0x1000100, 0x1000100, 0x8,
};
static const u32 vfe980_fd_abf_d928[VFE980_FD_ABF_D928_WORDS] = {
	0x0, 0x0, 0x01010000, 0x02020101,
	0x05040403, 0x0b090806, 0x14110f0d, 0x221e1a17,
	0x37312b27, 0x524b443d, 0x746b635a, 0x9a91877d,
	0xc0b7ada4, 0xe1d9d1c9, 0xf7f2ede7, 0xfffefdfa,
};

void vfe980_fd_iq_init(struct vfe_device *vfe)
{
	struct vfe980_fd_iq *iq = &vfe->fd_iq;
	unsigned int ch;

	spin_lock_init(&iq->lock);
	mutex_init(&iq->ae_bg64_lock);
	iq->dirty = 0;
	iq->glut_enable = true;
	iq->lsc_enable = false;
	iq->lsc_module_cfg = VFE980_LSC_MODULE_EN_VAL;
	iq->glut_bank = 0;
	iq->lsc_bank = 0;
	iq->abf_bank = 0;
	iq->abf_strength = 32;
	for (ch = 0; ch < VFE980_FD_WB141_WORDS; ch++)
		iq->wb141[ch] = VFE980_FD_WB141_GAIN_UNITY;
	/* TFEChannelGain142 verified defaults: gains 0x462, BLS {1026,1025..}, offsets 0. */
	for (ch = 0; ch < 4; ch++) {
		iq->bls_gain[0][ch] = 0x462;
		iq->bls_gain[1][ch] = (ch == 0) ? 1026 : 1025;
		iq->bls_gain[2][ch] = 0;
	}
	memcpy(iq->cc131, vfe980_fd_default_cc131, sizeof(iq->cc131));
	for (ch = 0; ch < 3; ch++)
		memcpy(iq->glut[ch], vfe980_fd_default_srgb_lut, sizeof(iq->glut[ch]));
	memcpy(iq->cst120, vfe980_fd_default_cst120, sizeof(iq->cst120));
	for (ch = 0; ch < VFE980_FD_LSC_CHANNELS; ch++) {
		unsigned int j;

		for (j = 0; j < VFE980_FD_LSC_MESH_NODES; j++)
			iq->lsc_mesh[ch][j] = VFE980_FD_LSC_GAIN_UNITY;
	}
	/* ABF custom config mirrors current boot defaults; custom mode off until set. */
	iq->abf_lut_custom = false;
	iq->abf_cfg[0] = VFE980_ABF_MODULE_EN_VAL;
	for (ch = 0; ch < VFE980_FD_ABF_D870_WORDS; ch++)
		iq->abf_cfg[1 + ch] = vfe980_fd_abf_d870[ch];
	for (ch = 0; ch < VFE980_FD_ABF_D900_WORDS; ch++)
		iq->abf_cfg[1 + VFE980_FD_ABF_D870_WORDS + ch] =
			vfe980_fd_abf_d900[ch];
	for (ch = 0; ch < VFE980_FD_ABF_D928_WORDS; ch++)
		iq->abf_cfg[1 + VFE980_FD_ABF_D870_WORDS + VFE980_FD_ABF_D900_WORDS + ch] =
			vfe980_fd_abf_d928[ch];
	for (ch = 0; ch < VFE980_FD_ABF_LUT_WORDS; ch++)
		iq->abf_cfg[1 + VFE980_FD_ABF_D870_WORDS + VFE980_FD_ABF_D900_WORDS +
			     VFE980_FD_ABF_D928_WORDS + ch] = 64; /* 2048 / default strength 32 */
	iq->pdpc_cfg = 0;
	iq->ae_bg_grid = 0;
	iq->ae_bg_frame_bytes = VFE980_FD_AE_BG_BUF_SIZE;
	iq->ae_bg_in_w = 0;
	iq->ae_bg_in_h = 0;
	iq->ae_bg64_page = 0;
	iq->ae_bg64_frozen = false;
	iq->ae_bg64_snapshot = NULL;
	iq->caf_seq = 0;
}

static void vfe980_fd_fill_ae_bg(u32 *ae_bg, u32 in_width, u32 in_height,
				 bool grid64);

static void vfe980_fd_write_iq_locked(struct vfe_device *vfe, u32 dirty,
				      bool ping_pong)
{
	struct vfe980_fd_iq *iq = &vfe->fd_iq;
	unsigned int i, ch;

	if (dirty & VFE980_FD_DIRTY_WB141) {
		u32 g = clamp_t(u32, iq->wb141[0], 1U, VFE980_FD_WB141_GAIN_MAX);
		u32 b = clamp_t(u32, iq->swap_rb ? iq->wb141[2] : iq->wb141[1],
				1U, VFE980_FD_WB141_GAIN_MAX);
		u32 r = clamp_t(u32, iq->swap_rb ? iq->wb141[1] : iq->wb141[2],
				1U, VFE980_FD_WB141_GAIN_MAX);

		writel(g, vfe->base + VFE980_WB141_GAIN_BASE + 0);
		writel(b, vfe->base + VFE980_WB141_GAIN_BASE + 4);
		writel(r, vfe->base + VFE980_WB141_GAIN_BASE + 8);
	}

	if (dirty & VFE980_FD_DIRTY_CC131) {
		if (!ping_pong) {
			writel(0x400, vfe->base + VFE980_CC131_CTX_CFG);
			writel(1, vfe->base + VFE980_CC131_MODULE_CFG);
		}
		for (i = 0; i < 3; i++) {
			unsigned int src = i;

			if (iq->swap_rb && i > 0)
				src = 3 - i;
			writel(iq->cc131[src * 2],
			       vfe->base + VFE980_CC131_COEFF_BASE + (i * 2) * 4);
			writel(iq->cc131[src * 2 + 1],
			       vfe->base + VFE980_CC131_COEFF_BASE + (i * 2 + 1) * 4);
		}
		for (i = 6; i < VFE980_FD_CC131_WORDS; i++)
			writel(iq->cc131[i],
			       vfe->base + VFE980_CC131_COEFF_BASE + i * 4);
	}

	if (dirty & VFE980_FD_DIRTY_GLUT_LUT) {
		u8 bank = ping_pong ? (iq->glut_bank ^ 1) : 0;

		if (!ping_pong)
			writel(0x400, vfe->base + VFE980_GLUT_CTX_CFG);
		writel(bank, vfe->base + VFE980_GLUT_DMI_BANK_CFG);
		for (ch = 0; ch < 3; ch++) {
			writel(ch + 1, vfe->base + VFE980_GLUT_DMI_LUT_CFG);
			writel(0, vfe->base + VFE980_GLUT_DMI_CFG);
			for (i = 0; i < VFE980_FD_GLUT_ENTRIES; i++)
				writel(iq->glut[ch][i],
				       vfe->base + VFE980_GLUT_DMI_DATA);
		}
		writel(0, vfe->base + VFE980_GLUT_DMI_LUT_CFG);
		writel(bank, vfe->base + VFE980_GLUT_MOD_BANK_CFG);
		iq->glut_bank = bank;
	}

	if (dirty & VFE980_FD_DIRTY_GLUT_EN)
		writel(iq->glut_enable ? 1 : 0,
		       vfe->base + VFE980_GLUT_MODULE_CFG);

	if (dirty & VFE980_FD_DIRTY_CST120) {
		if (!ping_pong) {
			writel(0x400, vfe->base + VFE980_CST120_CTX_CFG);
			writel(1, vfe->base + VFE980_CST120_MODULE_CFG);
		}
		for (i = 0; i < VFE980_FD_CST120_WORDS; i++)
			writel(iq->cst120[i],
			       vfe->base + VFE980_CST120_COEFF_BASE + i * 4);
	}

	if (dirty & VFE980_FD_DIRTY_LSC_MESH) {
		u8 bank = ping_pong ? (iq->lsc_bank ^ 1) : 0;
		const u16 *r = iq->swap_rb ? iq->lsc_mesh[3] : iq->lsc_mesh[0];
		const u16 *gr = iq->lsc_mesh[1];
		const u16 *gb = iq->lsc_mesh[2];
		const u16 *b = iq->swap_rb ? iq->lsc_mesh[0] : iq->lsc_mesh[3];
		const u32 unity_pair = (VFE980_FD_LSC_GAIN_UNITY << 14) |
				       VFE980_FD_LSC_GAIN_UNITY;

		if (!ping_pong) {
			unsigned int bidx;

			for (bidx = 0; bidx < 2; bidx++) {
				writel(bidx, vfe->base + VFE980_LSC_DMI_BANK_CFG);
				for (ch = 4; ch <= 7; ch++) {
					writel(ch, vfe->base + VFE980_LSC_DMI_LUT_CFG);
					writel(0, vfe->base + VFE980_LSC_DMI_CFG);
					for (i = 0; i < VFE980_LSC_RADIAL_ENTRIES; i++)
						writel(0, vfe->base + VFE980_LSC_DMI_DATA);
				}
			}
		}

		writel(bank, vfe->base + VFE980_LSC_DMI_BANK_CFG);
		writel(1, vfe->base + VFE980_LSC_DMI_LUT_CFG);
		writel(0, vfe->base + VFE980_LSC_DMI_CFG);
		for (i = 0; i < VFE980_FD_LSC_MESH_NODES; i++)
			writel(((u32)(gr[i] & VFE980_FD_LSC_GAIN_MAX) << 14) |
			       (r[i] & VFE980_FD_LSC_GAIN_MAX),
			       vfe->base + VFE980_LSC_DMI_DATA);

		writel(2, vfe->base + VFE980_LSC_DMI_LUT_CFG);
		writel(0, vfe->base + VFE980_LSC_DMI_CFG);
		for (i = 0; i < VFE980_FD_LSC_MESH_NODES; i++)
			writel(((u32)(gb[i] & VFE980_FD_LSC_GAIN_MAX) << 14) |
			       (b[i] & VFE980_FD_LSC_GAIN_MAX),
			       vfe->base + VFE980_LSC_DMI_DATA);

		writel(3, vfe->base + VFE980_LSC_DMI_LUT_CFG);
		writel(0, vfe->base + VFE980_LSC_DMI_CFG);
		for (i = 0; i < VFE980_FD_LSC_MESH_NODES; i++)
			writel(unity_pair, vfe->base + VFE980_LSC_DMI_DATA);

		writel(0, vfe->base + VFE980_LSC_DMI_LUT_CFG);
		writel(bank, vfe->base + VFE980_LSC_MOD_BANK_CFG);
		iq->lsc_bank = bank;
	}

	if (dirty & VFE980_FD_DIRTY_LSC_EN)
		writel(iq->lsc_enable ? iq->lsc_module_cfg : 0,
		       vfe->base + VFE980_LSC_MODULE_CFG);

	if (dirty & VFE980_FD_DIRTY_ABF) {
		if (iq->abf_lut_custom) {
			/*
			 * ABF451 64-entry DMI sel=1 LUT + verified control words:
			 * d870 (12), d900 (10), d928 (16), then d860 masked cfg.
			 * Programmed at SOF via ping-pong DMI bank like legacy path.
			 */
			u8 bank = ping_pong ? (iq->abf_bank ^ 1) : 0;
			u32 d860 = iq->abf_cfg[0] & VFE980_ABF_D860_MASK;
			const u32 *lut = iq->abf_cfg + 1 + VFE980_FD_ABF_D870_WORDS +
				VFE980_FD_ABF_D900_WORDS + VFE980_FD_ABF_D928_WORDS;

			for (i = 0; i < VFE980_FD_ABF_D870_WORDS; i++)
				writel(iq->abf_cfg[1 + i],
				       vfe->base + 0xd870 + i * 4);
			for (i = 0; i < VFE980_FD_ABF_D900_WORDS; i++)
				writel(iq->abf_cfg[1 + VFE980_FD_ABF_D870_WORDS + i],
				       vfe->base + 0xd900 + i * 4);
			for (i = 0; i < VFE980_FD_ABF_D928_WORDS; i++)
				writel(iq->abf_cfg[1 + VFE980_FD_ABF_D870_WORDS +
						   VFE980_FD_ABF_D900_WORDS + i],
				       vfe->base + 0xd928 + i * 4);

			if (!d860) {
				writel(0, vfe->base + VFE980_ABF_MODULE_CFG);
			} else {
				writel(bank, vfe->base + VFE980_ABF_DMI_BANK_CFG);
				writel(1, vfe->base + VFE980_ABF_DMI_LUT_CFG);
				writel(0, vfe->base + VFE980_ABF_DMI_CFG);
				for (i = 0; i < VFE980_FD_ABF_LUT_WORDS; i++)
					writel(lut[i], vfe->base + VFE980_ABF_DMI_DATA);
				writel(0, vfe->base + VFE980_ABF_DMI_LUT_CFG);
				writel(bank, vfe->base + VFE980_ABF_MOD_BANK_CFG);
				writel(d860, vfe->base + VFE980_ABF_MODULE_CFG);
				iq->abf_bank = bank;
			}
		} else if (!iq->abf_strength) {
			writel(0, vfe->base + VFE980_ABF_MODULE_CFG);
		} else {
			u8 bank = ping_pong ? (iq->abf_bank ^ 1) : 0;

			writel(bank, vfe->base + VFE980_ABF_DMI_BANK_CFG);
			writel(1, vfe->base + VFE980_ABF_DMI_LUT_CFG);
			writel(0, vfe->base + VFE980_ABF_DMI_CFG);
			u32 inv_sigma = max_t(u32, 8U, 2048U / iq->abf_strength);

			for (i = 0; i < VFE980_ABF_LUT_ENTRIES; i++)
				writel(inv_sigma,
				       vfe->base + VFE980_ABF_DMI_DATA);
			writel(0, vfe->base + VFE980_ABF_DMI_LUT_CFG);
			writel(bank, vfe->base + VFE980_ABF_MOD_BANK_CFG);
			writel(VFE980_ABF_MODULE_EN_VAL,
			       vfe->base + VFE980_ABF_MODULE_CFG);
			iq->abf_bank = bank;
		}
	}

	if (dirty & VFE980_FD_DIRTY_BLS_GAIN) {
		/*
		 * TFEChannelGain142 (verified libcamxhwlfrontend.so
		 * TFEChannelGain142Apollo980 PackIQRegisterSetting):
		 *  - 0xda70: [14:0] gain0, [30:16] gain1; bit15/bit31 preserved.
		 *  - 0xda74: [14:0] gain2, [30:16] gain3; bit15/bit31 preserved.
		 *  - 0xda78..0xda84 (BLS) & 0xda88..0xda94 (offsets):
		 *    [15:0] value, [23:16] zeroed, [31:24] preserved.
		 */
		u32 g01 = (readl(vfe->base + VFE980_CG142_GAIN0_REG) & 0x80008000U) |
			((u32)(iq->bls_gain[0][0] & 0x7fffU)) |
			((u32)(iq->bls_gain[0][1] & 0x7fffU) << 16);
		u32 g23 = (readl(vfe->base + VFE980_CG142_GAIN1_REG) & 0x80008000U) |
			((u32)(iq->bls_gain[0][2] & 0x7fffU)) |
			((u32)(iq->bls_gain[0][3] & 0x7fffU) << 16);

		writel(g01, vfe->base + VFE980_CG142_GAIN0_REG);
		writel(g23, vfe->base + VFE980_CG142_GAIN1_REG);
		for (i = 0; i < VFE980_FD_BLS_GAIN_CHANNELS; i++) {
			u32 off_bls = VFE980_CG142_BLS_BASE + i * 4;
			u32 off_off = VFE980_CG142_OFFSET_BASE + i * 4;

			writel((readl(vfe->base + off_bls) & 0xff000000U) |
			       (u32)(iq->bls_gain[1][i] & 0xffffU),
			       vfe->base + off_bls);
			writel((readl(vfe->base + off_off) & 0xff000000U) |
			       (u32)(iq->bls_gain[2][i] & 0xffffU),
			       vfe->base + off_off);
		}
	}

	if (dirty & VFE980_FD_DIRTY_PDPC) {
		/*
		 * TFEPDPCGIC331 0xd460 verified bits:
		 * bit0 enable, bit8/bit9, bit12/bit13, bit15/bit16 sub-enables.
		 * Only masked verified bits written; 0xd48c geometry untouched.
		 */
		writel(iq->pdpc_cfg & VFE980_PDPC_CFG_MASK,
		       vfe->base + VFE980_PDPC_CFG_REG);
	}

	if (dirty & VFE980_FD_DIRTY_AE_BG_GRID && iq->ae_bg_in_w && iq->ae_bg_in_h) {
		/*
		 * TFEAWBBGStats191 grid fields verified in PackIQRegisterSetting
		 * (0xc1a90): 0x526c[21:16] = grid_w-1 (6 bits), [13:0] = h_off
		 * (14 bits); 0x5270[8:0] = rgn_w-1 (9 bits); 0x5274[21:16] =
		 * grid_h-1 (6 bits), [13:0] = v_off (14 bits); 0x5278[8:0] =
		 * rgn_h-1 (9 bits).  At SOF only geometry words change; other
		 * words (0x5268 weights etc.) keep current boot values.
		 */
		u32 regs[19];

		vfe980_fd_fill_ae_bg(regs, iq->ae_bg_in_w, iq->ae_bg_in_h,
				     iq->ae_bg_grid != 0);
		if (!ping_pong)
			writel(0, vfe->base + VFE980_AE_BG_CTX_CFG);
		writel(regs[3], vfe->base + VFE980_AE_BG_BASE + 3 * 4);
		writel(regs[4], vfe->base + VFE980_AE_BG_BASE + 4 * 4);
		writel(regs[5], vfe->base + VFE980_AE_BG_BASE + 5 * 4);
		writel(regs[6], vfe->base + VFE980_AE_BG_BASE + 6 * 4);
	}
}

static u32 vfe980_fd_phase(unsigned int input, unsigned int output)
{
	u64 step = DIV_ROUND_CLOSEST_ULL((u64)input << 21, output);
	u32 interp_reso;

	if (step <= (16ULL << 21))
		interp_reso = 3;
	else if (step <= (32ULL << 21))
		interp_reso = 2;
	else if (step <= (64ULL << 21))
		interp_reso = 1;
	else
		interp_reso = 0;

	return (interp_reso << 30) | (u32)(step & GENMASK(28, 0));
}

static void vfe980_fd_geometry(struct vfe_device *vfe,
			       unsigned int width_in, unsigned int height_in,
			       unsigned int width, unsigned int height)
{
	const u32 source_size = (width_in - 1) << 16 | (height_in - 1);
	unsigned int scaled_w = width;
	unsigned int scaled_h = height;
	unsigned int crop_x = 0;
	unsigned int crop_y = 0;

	/*
	 * Keep square pixels (isotropic MNDS downscaling) and center-crop
	 * excess width or height in CRC13 when sensor and output aspect
	 * ratios differ.
	 */
	if ((u64)width_in * height > (u64)height_in * width) {
		unsigned int max_w = width_in > 4 ? (width_in - 4) & ~1U : width;

		scaled_w = DIV_ROUND_CLOSEST_ULL((u64)width_in * height, height_in);
		scaled_w = clamp_t(unsigned int, ALIGN(scaled_w, 2), width, max(width, max_w));
		crop_x = ((scaled_w - width) / 2) & ~1U;
	} else if ((u64)width_in * height < (u64)height_in * width) {
		unsigned int max_h = height_in & ~1U;

		scaled_h = DIV_ROUND_CLOSEST_ULL((u64)height_in * width, width_in);
		scaled_h = clamp_t(unsigned int, ALIGN(scaled_h, 2), height, max(height, max_h));
		crop_y = ((scaled_h - height) / 2) & ~1U;
	}

	/* MNDS supplies two extra samples on each side to the CRC. */
	writel(source_size, vfe->base + 0x6f68);
	writel(vfe980_fd_phase(width_in, scaled_w + 4), vfe->base + 0x6f6c);
	writel(vfe980_fd_phase(height_in, scaled_h), vfe->base + 0x6f74);
	writel(source_size, vfe->base + 0x7168);
	writel(vfe980_fd_phase(width_in, scaled_w / 2 + 2), vfe->base + 0x716c);
	writel(vfe980_fd_phase(height_in, scaled_h / 2), vfe->base + 0x7174);

	/* Inclusive CRC coordinates, center-cropped with 2-px Y / 1-px C margin. */
	writel((crop_y << 16) | (crop_y + height - 1), vfe->base + 0x7368);
	writel(((crop_x + 2U) << 16) | (crop_x + width + 1), vfe->base + 0x736c);
	writel(((crop_y / 2) << 16) | (crop_y / 2 + height / 2 - 1), vfe->base + 0x7568);
	writel(((crop_x / 2 + 1U) << 16) | (crop_x / 2 + width / 2), vfe->base + 0x756c);
}

static void vfe980_program_caf(struct vfe_device *vfe,
			       unsigned int in_width, unsigned int in_height)
{
	static const struct {
		u16 base;
		u8 count;
	} caf_zero_ranges[] = {
		{ 0x9534, 9 }, { 0x9558, 9 }, { 0x957c, 5 }, { 0x9590, 2 },
		{ 0x9598, 2 }, { 0x9600, 14 }, { 0x9638, 6 }, { 0x9650, 4 },
		{ 0x9660, 3 }, { 0x966c, 2 }, { 0x9674, 3 }, { 0x9680, 8 },
		{ 0x9700, 5 }, { 0x9714, 13 }, { 0x9748, 1 }, { 0x974c, 2 },
	};
	static const struct vfe980_register caf_defaults[] = {
		{ 0x9544, 0x00000fb9 }, { 0x9548, 0x1f5ff047 }, { 0x954c, 0x0fb9df72 },
		{ 0x9550, 0xf0470000 }, { 0x9554, 0xdf721f5f }, { 0x9568, 0x00000fb9 },
		{ 0x956c, 0x5222f047 }, { 0x9570, 0x0fb9df72 }, { 0x9574, 0xf0470000 },
		{ 0x9578, 0xdf725222 }, { 0x957c, 0x00000fb9 }, { 0x9580, 0x1f5ff047 },
		{ 0x9584, 0x0fb9df72 }, { 0x9588, 0xf0470000 }, { 0x958c, 0xdf725222 },
		{ 0x9590, 0x00000111 }, { 0x9620, 0x00000010 }, { 0x9624, 0x00000010 },
		{ 0x9628, 0x00000010 }, { 0x962c, 0x00000010 }, { 0x9630, 0x00000010 },
		{ 0x9634, 0x00000010 }, { 0x963c, 0x00000100 }, { 0x9644, 0x00000100 },
		{ 0x964c, 0x00000100 }, { 0x9650, 0x00040006 }, { 0x9654, 0x00000007 },
		{ 0x9658, 0x00020006 }, { 0x965c, 0x00000700 }, { 0x966c, 0x04f80b47 },
		{ 0x9670, 0x03cc0833 }, { 0x9674, 0x00000009 }, { 0x9678, 0x00000006 },
		{ 0x9680, 0x00000007 }, { 0x9704, 0x000000ff }, { 0x970c, 0x00000080 },
		{ 0x9714, 0x00000007 }, { 0x9718, 0x000000ff }, { 0x9720, 0x00000080 },
		{ 0x9748, 0x00000022 }, { 0x974c, 0x00000011 }, { 0x9750, 0x00000005 },
	};
	u32 crop_x0 = ALIGN_DOWN(in_width / 8U, 16U);
	u32 crop_x1 = ALIGN_DOWN(in_width * 7U / 8U, 16U) - 1U;
	u32 crop_y0 = ALIGN_DOWN(in_height / 8U, 16U);
	u32 crop_y1 = ALIGN_DOWN(in_height * 7U / 8U, 16U) - 1U;
	u32 crop_w = crop_x1 - crop_x0 + 1U;
	u32 crop_h = crop_y1 - crop_y0 + 1U;
	u32 h_start = 6U;
	u32 v_start = 6U;
	u32 cell_w_dmi = max_t(u32, (crop_w / 16U - h_start * 2U) / VFE980_FD_CAF_GRID_W, 12U);
	u32 cell_h_dmi = max_t(u32, (crop_h / 16U - v_start * 2U) / VFE980_FD_CAF_GRID_H, 8U);
	unsigned int i, j, bank;

	for (i = 0; i < ARRAY_SIZE(caf_zero_ranges); i++)
		for (j = 0; j < caf_zero_ranges[i].count; j++)
			writel(0, vfe->base + caf_zero_ranges[i].base + j * 4);

	for (i = 0; i < ARRAY_SIZE(caf_defaults); i++)
		writel(caf_defaults[i].value, vfe->base + caf_defaults[i].offset);

	writel(((VFE980_FD_CAF_GRID_W - 1U) << 16) | (h_start & 0x3fffU),
	       vfe->base + 0x9650);
	writel(((VFE980_FD_CAF_GRID_H - 1U) << 16) | (v_start & 0x3fffU),
	       vfe->base + 0x9658);
	writel((crop_x0 << 16) | (crop_x1 & 0x7fffU), vfe->base + 0x966c);
	writel((crop_y0 << 16) | (crop_y1 & 0x3fffU), vfe->base + 0x9670);

	writel(0, vfe->base + 0x9754);
	writel(0, vfe->base + 0x9758);
	writel(0, vfe->base + 0x975c);
	writel(0, vfe->base + 0x9760);

	/* Program CAF gamma (selectors 8, 9) and H/V grid ROI (10, 11) in both banks. */
	for (bank = 0; bank < 2; bank++) {
		writel(bank, vfe->base + VFE980_HAF_DMI_BANK_CFG);
		writel(bank, vfe->base + 0x935c);

		for (j = 8; j <= 9; j++) {
			writel(j, vfe->base + VFE980_HAF_DMI_LUT_CFG);
			writel(0, vfe->base + VFE980_HAF_DMI_CFG);
			for (i = 0; i < 32; i++) {
				u32 base_val = i * 512U;
				u32 slope = (i == 31) ? 511U : 512U;
				writel((slope << 14) | base_val,
				       vfe->base + VFE980_HAF_DMI_DATA);
			}
		}

		writel(10, vfe->base + VFE980_HAF_DMI_LUT_CFG);
		writel(0, vfe->base + VFE980_HAF_DMI_CFG);
		for (i = 0; i < 48; i++)
			writel(i < VFE980_FD_CAF_GRID_W ? cell_w_dmi : 0,
			       vfe->base + VFE980_HAF_DMI_DATA);

		writel(11, vfe->base + VFE980_HAF_DMI_LUT_CFG);
		writel(0, vfe->base + VFE980_HAF_DMI_CFG);
		for (i = 0; i < 48; i++)
			writel(i < VFE980_FD_CAF_GRID_H ? cell_h_dmi : 0,
			       vfe->base + VFE980_HAF_DMI_DATA);
	}
	writel(0, vfe->base + VFE980_HAF_DMI_LUT_CFG);

	/* HAF10 top enables for CAF-only operation (all CAF filters, PDAF off). */
	writel(1, vfe->base + 0x9358);
	writel(1, vfe->base + 0x935c);
	writel(1, vfe->base + 0x9360);
	writel(0, vfe->base + 0x9368);
	writel(0, vfe->base + 0x936c);
	writel(0x0001fae6, vfe->base + 0x9370);
	writel(3, vfe->base + 0x9764);
}


static void vfe980_fd_fill_ae_bg(u32 *ae_bg, u32 in_width, u32 in_height,
				 bool grid64)
{
	u32 grid_w = grid64 ? VFE980_FD_AE_BG64_GRID_W : VFE980_FD_AE_BG_GRID_W;
	u32 grid_h = grid64 ? VFE980_FD_AE_BG64_GRID_H : VFE980_FD_AE_BG_GRID_H;
	u32 rgn_w = (in_width / grid_w) & ~1U;
	u32 rgn_h = (in_height / grid_h) & ~1U;
	u32 h_off, v_off;
	u32 tmpl[19] = {
		0xffff0001, 0x0, 0x20905,
		0, 0, 0, 0,
		0x0,
		0x3fff, 0x3fff, 0x3fff, 0x3fff, 0x3fff,
		0x0, 0x0, 0x0, 0x0, 0x0,
		0x800,
	};

	if (rgn_w < 2)
		rgn_w = 2;
	if (rgn_h < 2)
		rgn_h = 2;
	h_off = (((in_width - rgn_w * grid_w) / 2) & ~1U) & 0x3fffU;
	v_off = (((in_height - rgn_h * grid_h) / 2) & ~1U) & 0x3fffU;

	tmpl[3] = (((grid_w - 1U) & 0x3fU) << 16) | h_off;
	tmpl[4] = (rgn_w - 1U) & 0x1ffU;
	tmpl[5] = (((grid_h - 1U) & 0x3fU) << 16) | v_off;
	tmpl[6] = (rgn_h - 1U) & 0x1ffU;
	memcpy(ae_bg, tmpl, sizeof(tmpl));
}

void vfe980_program_fd(struct vfe_device *vfe, u32 sink_code,
		       unsigned int in_width, unsigned int in_height,
		       unsigned int out_width, unsigned int out_height)
{
	bool is_rggb = sink_code == MEDIA_BUS_FMT_SRGGB10_1X10;
	unsigned long flags;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(vfe980_fd_profile); i++)
		writel(vfe980_fd_profile[i].value,
		       vfe->base + vfe980_fd_profile[i].offset);

	if (is_rggb) {
		writel(0xc9, vfe->base + 0xda68);
		writel(0xac, vfe->base + 0xda6c);
	}

	{
		static const u32 d478_base[5] = {
			0x20b1, 0x17e7, 0x7d5, 0xab6, 0x80008,
		};
		static const u32 d4d4[6] = {
			0x7d0, 0x14, 0x64, 0x40, 0x60, 0x14,
		};

		static const u32 lsc_dc68[23] = {
			0xbf, 0x870087, 0xf0f0010, 0xf0f0010, 0x20002, 0x0,
			0x1e1e0, 0x4000000, 0x40, 0x106f0000, 0xc2f0000, 0x0,
			0x400, 0x2f70565, 0x2f70565, 0x2f70565, 0x2f70565,
			0x68ae80, 0x68ae80, 0x37c839e8, 0x0, 0x0, 0x0,
		};
		static const u32 lsc_dcc4[9] = {
			0x0, 0x0, 0x15133, 0x10001f93, 0x19120000,
			0x2030c, 0x101010, 0x3fff, 0xc00,
		};
		u32 grid_w = VFE980_FD_LSC_MESH_W - 1;
		u32 grid_h = VFE980_FD_LSC_MESH_H - 1;
		u32 half_w = in_width >> 1;
		u32 half_h = in_height >> 1;
		u32 level, sub_w = 9, sub_h = 9, blk_w = 18, blk_h = 9;
		u32 pad_w = 0, pad_h = 0, x_off = 0, y_off = 0;
		u32 sub_w_reg, sub_h_reg, blk_w_reg, blk_h_reg;
		u32 inv_sub_w, inv_sub_h, init_sub_x, init_sub_y;
		u32 init_blk_x, init_blk_y, init_sg_x, init_sg_y;
		u32 init_px_x, init_px_y, init_interp_y;

		for (level = 3; ; level--) {
			u32 subgrid = 1U << level;

			sub_w = DIV_ROUND_UP(DIV_ROUND_UP(half_w, grid_w), subgrid);
			blk_w = sub_w << level;
			pad_w = blk_w * grid_w - half_w;
			sub_h = DIV_ROUND_UP(DIV_ROUND_UP(half_h, grid_h), subgrid);
			blk_h = sub_h << level;
			pad_h = blk_h * grid_h - half_h;
			x_off = (pad_w + 1) >> 1;

			if (blk_w >= 18 && blk_h >= 9 &&
			    sub_w >= 9 && sub_h >= 9 &&
			    pad_w < blk_w && pad_h < blk_h &&
			    blk_w - x_off >= 18 &&
			    sub_w - (x_off % sub_w) >= 9)
				break;
			if (level == 0)
				break;
		}
		y_off = (pad_h + 1) >> 1;
		sub_w_reg = clamp_t(u32, sub_w - 1, 8U, 2047U);
		sub_h_reg = clamp_t(u32, sub_h - 1, 8U, 1023U);
		blk_w_reg = clamp_t(u32, blk_w - 1, 17U, 2047U);
		blk_h_reg = clamp_t(u32, blk_h - 1, 8U, 1023U);
		inv_sub_w = (1U << 20) / (sub_w_reg + 1);
		inv_sub_h = (1U << 20) / (sub_h_reg + 1);
		init_sub_x = x_off / (sub_w_reg + 1);
		init_sub_y = y_off / (sub_h_reg + 1);
		init_blk_x = min_t(u32, init_sub_x >> level, 15U);
		init_blk_y = min_t(u32, init_sub_y >> level, 15U);
		init_sg_x = min_t(u32, init_sub_x & ((1U << level) - 1), 7U);
		init_sg_y = min_t(u32, init_sub_y & ((1U << level) - 1), 7U);
		init_px_x = x_off % (sub_w_reg + 1);
		init_px_y = y_off % (sub_h_reg + 1);
		init_interp_y = init_px_y ? min_t(u32, init_px_y * inv_sub_h, 0xfffffU) : 0U;
		vfe->fd_iq.lsc_module_cfg = VFE980_LSC_MODULE_EN_BASE |
					    (level << 12) |
					    (init_blk_x << 16) |
					    (init_blk_y << 20) |
					    (init_sg_x << 24) |
					    (init_sg_y << 28);

		/* Bayer front-end (0xd000/0xd400/0xd800); clears IPP violation. */
		writel(0, vfe->base + 0xd058);
		writel(0, vfe->base + 0xd05c);
		writel(0x80d, vfe->base + 0xd060);
		writel(0x240000, vfe->base + 0xd074);
		writel(0, vfe->base + 0xd5f4);
		writel(1, vfe->base + 0xd458);
		writel(1, vfe->base + 0xd45c);
		/* Bypass hardcoded 0xd400 BPC/PDPC; keep 0xd48c geometry for ipp=0. */
		writel(0, vfe->base + 0xd460);
		writel(0x100, vfe->base + 0xd468);
		writel(0x6020, vfe->base + 0xd470);
		for (i = 0; i < ARRAY_SIZE(d478_base); i++)
			writel(d478_base[i], vfe->base + 0xd478 + i * 4);
		writel((in_height << 16) | in_width, vfe->base + 0xd48c);
		writel(0, vfe->base + 0xd4b4);
		writel(0x4080, vfe->base + 0xd4b8);
		for (i = 0; i < ARRAY_SIZE(d4d4); i++)
			writel(d4d4[i], vfe->base + 0xd4d4 + i * 4);
		writel(0, vfe->base + 0xd5ec);
		writel(0, vfe->base + 0xd9f4);
		writel(0, vfe->base + 0xd864);
		writel(0, vfe->base + 0xd868);
		for (i = 0; i < VFE980_FD_ABF_D870_WORDS; i++)
			writel(vfe980_fd_abf_d870[i], vfe->base + 0xd870 + i * 4);
		for (i = 0; i < VFE980_FD_ABF_D900_WORDS; i++)
			writel(vfe980_fd_abf_d900[i], vfe->base + 0xd900 + i * 4);
		for (i = 0; i < VFE980_FD_ABF_D928_WORDS; i++)
			writel(vfe980_fd_abf_d928[i], vfe->base + 0xd928 + i * 4);

		/* LSC502 (0xdc00) static + dynamic frame geometry. */
		writel(0, vfe->base + VFE980_LSC_CTX_CFG);
		writel(0, vfe->base + 0xddec);
		for (i = 0; i < ARRAY_SIZE(lsc_dc68); i++) {
			u32 val = lsc_dc68[i];

			if (i == 1)
				val = (blk_h_reg << 16) | blk_w_reg;
			else if (i == 2)
				val = ((inv_sub_w & 0x1ffffU) << 12) | sub_w_reg;
			else if (i == 3)
				val = ((inv_sub_h & 0x1ffffU) << 12) | sub_h_reg;
			else if (i == 4)
				val = (init_px_y << 16) | init_px_x;
			else if (i == 6)
				val = init_interp_y;
			else if (i == 9)
				val = (in_width - 1) << 16;
			else if (i == 10)
				val = (in_height - 1) << 16;
			writel(val, vfe->base + 0xdc68 + i * 4);
		}
		for (i = 0; i < ARRAY_SIZE(lsc_dcc4); i++)
			writel(lsc_dcc4[i], vfe->base + 0xdcc4 + i * 4);
	}

	{
		u32 ae_bg[19];
		bool g64;

		spin_lock_irqsave(&vfe->fd_iq.lock, flags);
		vfe->fd_iq.ae_bg_in_w = in_width;
		vfe->fd_iq.ae_bg_in_h = in_height;
		vfe->fd_iq.ae_bg_frame_bytes = vfe->fd_iq.ae_bg_grid ?
			VFE980_FD_AE_BG64_BUF_SIZE : VFE980_FD_AE_BG_BUF_SIZE;
		vfe->fd_iq.caf_seq = 0;
		g64 = (vfe->fd_iq.ae_bg_grid != 0);
		spin_unlock_irqrestore(&vfe->fd_iq.lock, flags);

		vfe980_fd_fill_ae_bg(ae_bg, in_width, in_height, g64);
		writel(0, vfe->base + VFE980_AE_BG_CTX_CFG);
		for (i = 0; i < ARRAY_SIZE(ae_bg); i++)
			writel(ae_bg[i], vfe->base + VFE980_AE_BG_BASE + i * 4);
	}

	vfe980_program_caf(vfe, in_width, in_height);

	vfe980_fd_geometry(vfe, in_width, in_height, out_width, out_height);

	spin_lock_irqsave(&vfe->fd_iq.lock, flags);
	vfe->fd_iq.swap_rb = is_rggb;
	vfe->fd_iq.dirty = 0;
	vfe980_fd_write_iq_locked(vfe, VFE980_FD_DIRTY_ALL, false);
	spin_unlock_irqrestore(&vfe->fd_iq.lock, flags);
}

bool vfe980_fd_apply_pending_iq(struct vfe_device *vfe)
{
	unsigned long flags;
	u32 dirty;

	spin_lock_irqsave(&vfe->fd_iq.lock, flags);
	dirty = vfe->fd_iq.dirty;
	if (dirty) {
		vfe980_fd_write_iq_locked(vfe, dirty, true);
		vfe->fd_iq.dirty = 0;
	}
	/*
	 * CSID SOF frame boundary: snapshot previous frame's CAF DMA output
	 * into frozen snapshot and advance sequence.  Readers under the same
	 * iq->lock read caf_snapshot (never live DMA memory), so CAF_STATS and
	 * CAF_SEQ pair cleanly.
	 */
	if (vfe->fd_iq.caf_cpu && vfe->fd_iq.caf_snapshot) {
		memcpy(vfe->fd_iq.caf_snapshot, vfe->fd_iq.caf_cpu,
		       VFE980_FD_CAF_BUF_SIZE);
		vfe->fd_iq.caf_seq++;
	}
	spin_unlock_irqrestore(&vfe->fd_iq.lock, flags);

	return dirty != 0;
}

#define V4L2_CID_QCOM_IFE980_CC131		(V4L2_CID_USER_BASE + 0x1000)
#define V4L2_CID_QCOM_IFE980_GLUT160		(V4L2_CID_USER_BASE + 0x1001)
#define V4L2_CID_QCOM_IFE980_GLUT160_ENABLE	(V4L2_CID_USER_BASE + 0x1002)
#define V4L2_CID_QCOM_IFE980_LSC502_ENABLE	(V4L2_CID_USER_BASE + 0x1003)
#define V4L2_CID_QCOM_IFE980_LSC502_MESH	(V4L2_CID_USER_BASE + 0x1004)
#define V4L2_CID_QCOM_IFE980_AE_BG_STATS	(V4L2_CID_USER_BASE + 0x1005)
#define V4L2_CID_QCOM_IFE980_ABF451_STRENGTH	(V4L2_CID_USER_BASE + 0x1006)
#define V4L2_CID_QCOM_IFE980_WB141		(V4L2_CID_USER_BASE + 0x1007)
#define V4L2_CID_QCOM_IFE980_CAF_STATS		(V4L2_CID_USER_BASE + 0x1008)
#define V4L2_CID_QCOM_IFE980_BLS_GAIN		(V4L2_CID_USER_BASE + 0x1009)
#define V4L2_CID_QCOM_IFE980_PDPC_CFG		(V4L2_CID_USER_BASE + 0x100a)
#define V4L2_CID_QCOM_IFE980_ABF451_LUT		(V4L2_CID_USER_BASE + 0x100b)
#define V4L2_CID_QCOM_IFE980_CAF_SEQ		(V4L2_CID_USER_BASE + 0x100c)
#define V4L2_CID_QCOM_IFE980_AE_BG_GRID		(V4L2_CID_USER_BASE + 0x100d)
#define V4L2_CID_QCOM_IFE980_AE_BG64_PAGE	(V4L2_CID_USER_BASE + 0x100e)
#define V4L2_CID_QCOM_IFE980_AE_BG64_DATA	(V4L2_CID_USER_BASE + 0x100f)

static int vfe980_fd_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct vfe_line *line = container_of(ctrl->handler, struct vfe_line, ctrls);
	struct vfe_device *vfe = to_vfe(line);
	struct vfe980_fd_iq *iq = &vfe->fd_iq;
	unsigned long flags;
	u32 wb_gain;

	/*
	 * Page index is serialized with page data reads via ae_bg64_lock
	 * (mutex, process context).  Writing page 0 freezes a coherent
	 * 64x48 snapshot of the current AE BG DMA buffer so all 12 page
	 * reads come from the same frame.
	 */
	if (ctrl->id == V4L2_CID_QCOM_IFE980_AE_BG64_PAGE) {
		mutex_lock(&iq->ae_bg64_lock);
		if (ctrl->val == 0) {
			if (iq->ae_bg_cpu && iq->ae_bg64_snapshot &&
			    READ_ONCE(iq->ae_bg_grid)) {
				memcpy(iq->ae_bg64_snapshot, iq->ae_bg_cpu,
				       VFE980_FD_AE_BG64_BUF_SIZE);
				iq->ae_bg64_frozen = true;
			} else {
				iq->ae_bg64_frozen = false;
			}
		}
		iq->ae_bg64_page = (u32)ctrl->val;
		mutex_unlock(&iq->ae_bg64_lock);
		return 0;
	}

	spin_lock_irqsave(&iq->lock, flags);
	switch (ctrl->id) {
	case V4L2_CID_RED_BALANCE:
		/* V4L2 Q10 (1024 = 1x) matches WB141 Q10 unity (0x400 = 1024). */
		wb_gain = clamp_t(u32, ctrl->val, 1U, VFE980_FD_WB141_GAIN_MAX);
		iq->wb141[iq->swap_rb ? 1 : 2] = wb_gain;
		iq->dirty |= VFE980_FD_DIRTY_WB141;
		break;
	case V4L2_CID_BLUE_BALANCE:
		wb_gain = clamp_t(u32, ctrl->val, 1U, VFE980_FD_WB141_GAIN_MAX);
		iq->wb141[iq->swap_rb ? 2 : 1] = wb_gain;
		iq->dirty |= VFE980_FD_DIRTY_WB141;
		break;
	case V4L2_CID_QCOM_IFE980_BLS_GAIN:
		memcpy(iq->bls_gain, ctrl->p_new.p_u16, sizeof(iq->bls_gain));
		iq->dirty |= VFE980_FD_DIRTY_BLS_GAIN;
		break;
	case V4L2_CID_QCOM_IFE980_CC131:
		memcpy(iq->cc131, ctrl->p_new.p_u32, sizeof(iq->cc131));
		iq->dirty |= VFE980_FD_DIRTY_CC131;
		break;
	case V4L2_CID_QCOM_IFE980_GLUT160:
		memcpy(iq->glut, ctrl->p_new.p_u32, sizeof(iq->glut));
		iq->dirty |= VFE980_FD_DIRTY_GLUT_LUT;
		break;
	case V4L2_CID_QCOM_IFE980_GLUT160_ENABLE:
		iq->glut_enable = !!ctrl->val;
		iq->dirty |= VFE980_FD_DIRTY_GLUT_EN;
		break;
	case V4L2_CID_QCOM_IFE980_LSC502_ENABLE:
		iq->lsc_enable = !!ctrl->val;
		iq->dirty |= VFE980_FD_DIRTY_LSC_EN;
		break;
	case V4L2_CID_QCOM_IFE980_LSC502_MESH:
		memcpy(iq->lsc_mesh, ctrl->p_new.p_u16, sizeof(iq->lsc_mesh));
		iq->dirty |= VFE980_FD_DIRTY_LSC_MESH;
		break;
	case V4L2_CID_QCOM_IFE980_ABF451_STRENGTH:
		iq->abf_strength = ctrl->val;
		iq->abf_lut_custom = false;
		iq->dirty |= VFE980_FD_DIRTY_ABF;
		break;
	case V4L2_CID_QCOM_IFE980_ABF451_LUT:
		memcpy(iq->abf_cfg, ctrl->p_new.p_u32, sizeof(iq->abf_cfg));
		iq->abf_cfg[0] &= VFE980_ABF_D860_MASK;
		iq->abf_lut_custom = true;
		iq->dirty |= VFE980_FD_DIRTY_ABF;
		break;
	case V4L2_CID_QCOM_IFE980_PDPC_CFG:
		iq->pdpc_cfg = (u32)ctrl->val & VFE980_PDPC_CFG_MASK;
		iq->dirty |= VFE980_FD_DIRTY_PDPC;
		break;
	case V4L2_CID_QCOM_IFE980_WB141:
		memcpy(iq->wb141, ctrl->p_new.p_u32, sizeof(iq->wb141));
		iq->dirty |= VFE980_FD_DIRTY_WB141;
		break;
	case V4L2_CID_QCOM_IFE980_AE_BG_GRID:
		iq->ae_bg_grid = ctrl->val ? 1 : 0;
		iq->ae_bg_frame_bytes = iq->ae_bg_grid ?
			VFE980_FD_AE_BG64_BUF_SIZE : VFE980_FD_AE_BG_BUF_SIZE;
		iq->dirty |= VFE980_FD_DIRTY_AE_BG_GRID;
		break;
	default:
		spin_unlock_irqrestore(&iq->lock, flags);
		return -EINVAL;
	}
	spin_unlock_irqrestore(&iq->lock, flags);

	return 0;
}

static int vfe980_fd_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct vfe_line *line = container_of(ctrl->handler, struct vfe_line, ctrls);
	struct vfe_device *vfe = to_vfe(line);
	struct vfe980_fd_iq *iq = &vfe->fd_iq;
	unsigned long flags;

	if (ctrl->id == V4L2_CID_QCOM_IFE980_AE_BG64_DATA) {
		u32 page;
		size_t bytes = VFE980_FD_AE_BG64_PAGE_CELLS *
			VFE980_FD_AE_BG_CELL_WORDS * sizeof(u32);
		size_t off;

		mutex_lock(&iq->ae_bg64_lock);
		page = iq->ae_bg64_page;
		if (iq->ae_bg64_frozen && iq->ae_bg64_snapshot &&
		    page < VFE980_FD_AE_BG64_PAGES) {
			off = (size_t)page * VFE980_FD_AE_BG64_PAGE_CELLS *
				VFE980_FD_AE_BG_CELL_WORDS;
			memcpy(ctrl->p_new.p_u32,
			       (u8 *)iq->ae_bg64_snapshot + off * sizeof(u32),
			       bytes);
		} else {
			memset(ctrl->p_new.p_u32, 0, bytes);
		}
		mutex_unlock(&iq->ae_bg64_lock);
		return 0;
	}

	spin_lock_irqsave(&iq->lock, flags);
	switch (ctrl->id) {
	case V4L2_CID_QCOM_IFE980_AE_BG_STATS:
		/* ABI dims {256, 20} kept; returns zeros while 64x48 mode active. */
		if (iq->ae_bg_grid) {
			memset(ctrl->p_new.p_u32, 0, VFE980_FD_AE_BG_BUF_SIZE);
		} else if (iq->ae_bg_cpu) {
			memcpy(ctrl->p_new.p_u32, iq->ae_bg_cpu, VFE980_FD_AE_BG_BUF_SIZE);
		} else if (iq->ae_bg_snapshot) {
			memcpy(ctrl->p_new.p_u32, iq->ae_bg_snapshot, VFE980_FD_AE_BG_BUF_SIZE);
		} else {
			memset(ctrl->p_new.p_u32, 0, VFE980_FD_AE_BG_BUF_SIZE);
		}
		break;
	case V4L2_CID_QCOM_IFE980_CAF_STATS:
		/* Read frozen SOF snapshot paired with CAF_SEQ (dims unchanged). */
		if (iq->caf_snapshot)
			memcpy(ctrl->p_new.p_u32, iq->caf_snapshot, VFE980_FD_CAF_BUF_SIZE);
		else
			memset(ctrl->p_new.p_u32, 0, VFE980_FD_CAF_BUF_SIZE);
		break;
	case V4L2_CID_QCOM_IFE980_CAF_SEQ:
		ctrl->p_new.p_u32[0] = iq->caf_seq;
		break;
	default:
		spin_unlock_irqrestore(&iq->lock, flags);
		return -EINVAL;
	}
	spin_unlock_irqrestore(&iq->lock, flags);

	return 0;
}

static const struct v4l2_ctrl_ops vfe980_fd_ctrl_ops = {
	.g_volatile_ctrl = vfe980_fd_g_volatile_ctrl,
	.s_ctrl = vfe980_fd_s_ctrl,
};

static const struct v4l2_ctrl_config vfe980_fd_cc131_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_CC131,
	.name = "IFE980 CC131 Matrix",
	.type = V4L2_CTRL_TYPE_U32,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
	.dims = { VFE980_FD_CC131_WORDS },
};

static const struct v4l2_ctrl_config vfe980_fd_glut160_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_GLUT160,
	.name = "IFE980 GLUT160 LUT",
	.type = V4L2_CTRL_TYPE_U32,
	.min = 0,
	.max = 0x000fffff,
	.step = 1,
	.dims = { 3, VFE980_FD_GLUT_ENTRIES },
};

static const struct v4l2_ctrl_config vfe980_fd_glut160_enable_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_GLUT160_ENABLE,
	.name = "IFE980 GLUT160 Enable",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 1,
};

static const struct v4l2_ctrl_config vfe980_fd_lsc502_enable_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_LSC502_ENABLE,
	.name = "IFE980 LSC502 Enable",
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config vfe980_fd_lsc502_mesh_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_LSC502_MESH,
	.name = "IFE980 LSC502 Mesh",
	.type = V4L2_CTRL_TYPE_U16,
	.min = VFE980_FD_LSC_GAIN_UNITY,
	.max = VFE980_FD_LSC_GAIN_MAX,
	.step = 1,
	.def = VFE980_FD_LSC_GAIN_UNITY,
	.dims = { VFE980_FD_LSC_CHANNELS, VFE980_FD_LSC_MESH_NODES },
};

static const struct v4l2_ctrl_config vfe980_fd_wb141_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_WB141,
	.name = "IFE980 WB141 Gains",
	.type = V4L2_CTRL_TYPE_U32,
	.min = 1,
	.max = VFE980_FD_WB141_GAIN_MAX,
	.step = 1,
	.def = VFE980_FD_WB141_GAIN_UNITY,
	.dims = { VFE980_FD_WB141_WORDS },
};

static const struct v4l2_ctrl_config vfe980_fd_abf451_strength_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_ABF451_STRENGTH,
	.name = "IFE980 ABF451 Strength",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 100,
	.step = 1,
	.def = 32,
};

static const struct v4l2_ctrl_config vfe980_fd_bls_gain_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_BLS_GAIN,
	.name = "IFE980 ChannelGain142 BLS/Gain",
	.type = V4L2_CTRL_TYPE_U16,
	.min = 0,
	.max = 0xffff,
	.step = 1,
	.def = 0,
	.dims = { VFE980_FD_BLS_GAIN_GROUPS, VFE980_FD_BLS_GAIN_CHANNELS },
};

static const struct v4l2_ctrl_config vfe980_fd_ae_bg_stats_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_AE_BG_STATS,
	.name = "IFE980 AE BG Stats",
	.type = V4L2_CTRL_TYPE_U32,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
	.dims = { VFE980_FD_AE_BG_CELLS, VFE980_FD_AE_BG_CELL_WORDS },
};

static const struct v4l2_ctrl_config vfe980_fd_caf_stats_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_CAF_STATS,
	.name = "IFE980 CAF Stats",
	.type = V4L2_CTRL_TYPE_U32,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
	.dims = { VFE980_FD_CAF_CELLS, VFE980_FD_CAF_CELL_WORDS },
};

static const struct v4l2_ctrl_config vfe980_fd_pdpc_cfg_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_PDPC_CFG,
	.name = "IFE980 PDPCGIC331 Config",
	.type = V4L2_CTRL_TYPE_U32,
	.min = 0,
	.max = VFE980_PDPC_CFG_MASK,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config vfe980_fd_abf451_lut_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_ABF451_LUT,
	.name = "IFE980 ABF451 LUT And Config",
	.type = V4L2_CTRL_TYPE_U32,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
	.dims = { VFE980_FD_ABF_CFG_WORDS },
};

static const struct v4l2_ctrl_config vfe980_fd_caf_seq_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_CAF_SEQ,
	.name = "IFE980 CAF Sequence",
	.type = V4L2_CTRL_TYPE_U32,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
};

static const struct v4l2_ctrl_config vfe980_fd_ae_bg_grid_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_AE_BG_GRID,
	.name = "IFE980 AE BG 64x48 Enable",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config vfe980_fd_ae_bg64_page_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_AE_BG64_PAGE,
	.name = "IFE980 AE BG 64x48 Page Index",
	.type = V4L2_CTRL_TYPE_INTEGER,
	.min = 0,
	.max = VFE980_FD_AE_BG64_PAGES - 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config vfe980_fd_ae_bg64_data_ctrl = {
	.ops = &vfe980_fd_ctrl_ops,
	.id = V4L2_CID_QCOM_IFE980_AE_BG64_DATA,
	.name = "IFE980 AE BG 64x48 Page Data",
	.type = V4L2_CTRL_TYPE_U32,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_READ_ONLY,
	.min = 0,
	.max = U32_MAX,
	.step = 1,
	.dims = { VFE980_FD_AE_BG64_PAGE_CELLS, VFE980_FD_AE_BG_CELL_WORDS },
};

int vfe980_fd_init_ctrls(struct vfe_line *line)
{
	struct vfe_device *vfe = to_vfe(line);
	struct v4l2_ctrl *cc131_ctrl, *glut_ctrl, *lsc_ctrl, *bls_ctrl, *abf_lut_ctrl;
	int ret;

	ret = v4l2_ctrl_handler_init(&line->ctrls, 24);
	if (ret)
		return ret;

	v4l2_ctrl_new_std(&line->ctrls, &vfe980_fd_ctrl_ops,
			  V4L2_CID_RED_BALANCE, 0, 8191, 1, 1024);
	v4l2_ctrl_new_std(&line->ctrls, &vfe980_fd_ctrl_ops,
			  V4L2_CID_BLUE_BALANCE, 0, 8191, 1, 1024);
	cc131_ctrl = v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_cc131_ctrl, NULL);
	glut_ctrl = v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_glut160_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_glut160_enable_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_lsc502_enable_ctrl, NULL);
	lsc_ctrl = v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_lsc502_mesh_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_ae_bg_stats_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_abf451_strength_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_wb141_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_caf_stats_ctrl, NULL);
	bls_ctrl = v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_bls_gain_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_pdpc_cfg_ctrl, NULL);
	abf_lut_ctrl = v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_abf451_lut_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_caf_seq_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_ae_bg_grid_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_ae_bg64_page_ctrl, NULL);
	v4l2_ctrl_new_custom(&line->ctrls, &vfe980_fd_ae_bg64_data_ctrl, NULL);

	if (line->ctrls.error) {
		ret = line->ctrls.error;
		v4l2_ctrl_handler_free(&line->ctrls);
		return ret;
	}

	if (cc131_ctrl)
		memcpy(cc131_ctrl->p_cur.p_u32, vfe->fd_iq.cc131,
		       sizeof(vfe->fd_iq.cc131));
	if (glut_ctrl)
		memcpy(glut_ctrl->p_cur.p_u32, vfe->fd_iq.glut,
		       sizeof(vfe->fd_iq.glut));
	if (lsc_ctrl)
		memcpy(lsc_ctrl->p_cur.p_u16, vfe->fd_iq.lsc_mesh,
		       sizeof(vfe->fd_iq.lsc_mesh));
	if (bls_ctrl)
		memcpy(bls_ctrl->p_cur.p_u16, vfe->fd_iq.bls_gain,
		       sizeof(vfe->fd_iq.bls_gain));
	if (abf_lut_ctrl)
		memcpy(abf_lut_ctrl->p_cur.p_u32, vfe->fd_iq.abf_cfg,
		       sizeof(vfe->fd_iq.abf_cfg));

	line->subdev.ctrl_handler = &line->ctrls;
	return 0;
}

void vfe980_fd_free_ctrls(struct vfe_line *line)
{
	v4l2_ctrl_handler_free(&line->ctrls);
	line->subdev.ctrl_handler = NULL;
}
