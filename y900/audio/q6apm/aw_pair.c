// SPDX-License-Identifier: GPL-2.0-only
/* TB522FU normal playback only. The TDM endpoints exchange VI directly on
 * ADSP. The host never simulates, rescales, or writes a feedback sample. */
#define pr_fmt(fmt) "tb522fu-sp: " fmt
#include "aw_pair.h"
#define aw_trace pr_debug
#include "aw_request.h"

#define AW_TX_ENABLE 0x10013d13
#define AW_RX_ENABLE 0x10013d11
extern bool tb522fu_mbdrc_enabled(void);

size_t aw_control_size(void)
{
	static_assert(sizeof(imcl) == 72);
	return sizeof(imcl);
}

void aw_control_copy(void *dest)
{
	memcpy(dest, &imcl, sizeof(imcl));
}

static int check_enable(struct q6apm *apm, u32 iid, u32 pid)
{
	struct transaction result;
	int ret;

	ret = request(apm, param(APM_CMD_GET_CFG, iid, pid, NULL, sizeof(u32)),
		      "enable", &result);
	if (ret)
		return ret;
	return result.length == sizeof(u32) && result.words[0] == 1 ? 0 : -EIO;
}

int aw_configure(struct q6apm *apm)
{
	const u32 on = 1, vote[2] = {}, preset = 3;
	int ret;

	ret = exchange(apm, param(APM_CMD_SET_CFG, AW_TX_IID, AW_TX_ENABLE,
				  &on, sizeof(on)), "tx");
	if (!ret)
		ret = exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, AW_RX_ENABLE,
					  &on, sizeof(on)), "rx");
	if (!ret)
		ret = skt_stereo_send_oob(apm, aw_bank_packet, sizeof(aw_bank_packet));
	if (!ret)
		ret = exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, 0x10013d30,
					  vote, sizeof(vote)), "rx30");
	if (!ret)
		ret = exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, 0x10013d48,
					  &preset, sizeof(preset)), "rx48");
	dev_info(apm->dev, "AW pair configured bytes=%u rc=%d\n", AW_BANK_BYTES, ret);
	return ret;
}

int aw_read_vmax(struct q6apm *apm, u32 ch, u32 *vmax)
{
	if (ch >= SP_LANES || !vmax)
		return -EINVAL;
	return read_aw(apm, ch, (ch & 1) ? 0x10013d18 : 0x10013d17,
		       vmax, sizeof(*vmax));
}

int aw_write_vmax(struct q6apm *apm, u32 ch, u32 vmax)
{
	if (ch >= SP_LANES)
		return -EINVAL;
	return write_aw(apm, ch, (ch & 1) ? 0x10013d18 : 0x10013d17, vmax);
}

int aw_start(struct q6apm *apm, u32 mbdrc_iid)
{
	int ret;

	ret = exchange(apm, param(APM_CMD_SET_CFG, AW_RX_IID, 0x10013d32,
				  aw_factory_re, sizeof(aw_factory_re)), "factory-re");
	if (!ret)
		ret = aw_snapshot(apm, NULL, mbdrc_iid, NULL);
	dev_info(apm->dev, "AW pair started rc=%d\n", ret);
	return ret;
}

/* A NULL lane array is the muted startup check of both endpoints, the crossover
 * and all six factory calibrations. During playback return the pending lane
 * mask only after all six replies passed framing, RE, VMAX and range checks. */
int aw_snapshot(struct q6apm *apm, struct sp_lane *lanes, u32 mbdrc_iid,
		const u32 *vmax_offsets)
{
	int ret;
	u32 ch, pending = 0;

	ret = check_enable(apm, AW_TX_IID, AW_TX_ENABLE);
	if (!ret)
		ret = check_enable(apm, AW_RX_IID, AW_RX_ENABLE);
	if (ret)
		return ret;
	if (mbdrc_iid != 0x4017)
		return -ENODEV;
	{
		struct transaction enable, xover;

		ret = request(apm, param(APM_CMD_GET_CFG, mbdrc_iid, PARAM_ID_MODULE_ENABLE,
					 NULL, sizeof(u32)), "drc-enable", &enable);
		if (!ret)
			ret = request(apm, param(APM_CMD_GET_CFG, mbdrc_iid, MBDRC_XOVER,
						 NULL, 48), "drc-xover", &xover);
		if (ret)
			return ret;
		if (enable.length != sizeof(u32) ||
		    enable.words[0] != (tb522fu_mbdrc_enabled() ? 1u : 0u) ||
		    xover.length != 48 || xover.words[0] != 1 || xover.words[1] != 6 ||
		    xover.words[3] != 600 || xover.words[4] != 1200 ||
		    xover.words[5] != 2400 || xover.words[6] != 4000)
			return -EBADMSG;
	}
	for (ch = 0; ch < SP_LANES; ch++) {
		const u32 side = ch % 2;
		u32 re, st[8], vmax;

		ret = read_aw(apm, ch, 0x10013d1b + side, &re, sizeof(re));
		if (ret)
			return ret;
		if (re != get_unaligned_le32(aw_factory_re + ch * 8 + 4))
			return -EUCLEAN;
		if (!lanes)
			continue;
		ret = read_aw(apm, ch, 7, st, sizeof(st));
		if (ret)
			return ret;
		ret = read_aw(apm, ch, 0x10013d17 + side, &vmax, sizeof(vmax));
		if (ret)
			return ret;
		lanes[ch] = (struct sp_lane) {
			.re = re, .st = st[4 * side], .r0 = st[4 * side + 1],
			.te = st[4 * side + 2], .t0 = st[4 * side + 3], .vmax = vmax,
		};
		ret = sp_validate(&lanes[ch], ch,
				  vmax_offsets ? vmax_offsets[ch] : 0);
		if (ret == -EAGAIN)
			pending |= BIT(ch);
		else if (ret)
			return ret;
	}
	return pending;
}
