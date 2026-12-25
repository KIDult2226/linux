/*
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * AW88461 (PID 0x2308) ACF monitor parser and derating core.
 *
 * Portable: compiled both into the host regression tests and into the kernel
 * driver.  No allocations, no libc, no floating point.
 *
 * Semantics are a faithful port of the public GPL-2.0 Awinic aw882xx monitor
 * (aw882xx_monitor.c / aw882xx_monitor.h, rockchip-linux 6.1) restricted to
 * the ACF v0.1.2 monitor format used by the TB522FU firmware, plus explicit
 * safety gates (range checks, clock-stop gate).
 */
#ifndef AW_MONITOR_CORE_H
#define AW_MONITOR_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#ifndef __always_inline
#define __always_inline inline
#endif
typedef s16 awm_s16;
typedef s32 awm_s32;
typedef u16 awm_u16;
typedef u32 awm_u32;
typedef u8 awm_u8;
typedef _Bool awm_bool;
#else
#include <stdbool.h>
#include <stdint.h>
typedef int16_t awm_s16;
typedef int32_t awm_s32;
typedef uint16_t awm_u16;
typedef uint32_t awm_u32;
typedef uint8_t awm_u8;
typedef bool awm_bool;
#endif

#define AWM_ACF_ID		0xA15F908u
#define AWM_HDR_VER		0x00000001u
#define AWM_MONITOR_DDE		10u
#define AWM_MONITOR_VER		0x00010200u
#define AWM_DDE_SIZE		64u
#define AWM_HDR_SIZE		80u
#define AWM_MON_HDR_SIZE	84u
#define AWM_TABLE_SIZE		12u
#define AWM_MAX_TABLES		8u
#define AWM_MAX_DDE		64u
#define AWM_MAX_MON_TIME_MS	60000u
#define AWM_MIN_MON_TIME_MS	100u
#define AWM_MAX_MON_COUNT	1000u

#define AWM_IPEAK_NONE		0x00FFu
#define AWM_GAIN_NONE		0x00FFu
#define AWM_VMAX_NONE		0xFFFFFFFFu

/* SYSST (0x01) bits used by the clock-stop gate */
#define AWM_SYSST_PLLS		(1u << 0)
#define AWM_SYSST_CLKS		(1u << 4)
#define AWM_SYSST_NOCLKS	(1u << 5)

/* SYSCTRL (0x04) bits */
#define AWM_SYSCTRL_PWDN	(1u << 0)
#define AWM_SYSCTRL_AMPPD	(1u << 1)
#define AWM_SYSCTRL_HMUTE	(1u << 8)
#define AWM_SYSCTRL_ULS_HMUTE	(1u << 15)

/* Register map, PID 0x2308, from aw882xx_pid_2308_reg.h */
#define AWM_REG_VBAT		0x21u
#define AWM_REG_TEMP		0x22u
#define AWM_REG_SYSCTRL2	0x05u
#define AWM_REG_BSTCTRL2	0x61u
#define AWM_VBAT_RANGE_MV	6025u
#define AWM_VBAT_INT_BITS	1023u
#define AWM_IPEAK_MASK		0xF000u

/* Error codes: kept independent of errno so the header stays portable. */
enum awm_err {
	AWM_OK = 0,
	AWM_E_INVAL = -22,
	AWM_E_NOENT = -2,
	AWM_E_NOSUP = -95,
	AWM_E_RANGE = -34,
	AWM_E_CHECKSUM = -74,
};

struct awm_table {
	awm_s16 min_val;
	awm_s16 max_val;
	awm_u16 ipeak;
	awm_u16 gain;
	awm_u32 vmax;
};

struct awm_cfg {
	awm_u32 monitor_time;
	awm_u32 monitor_count;
	awm_u32 enable_flag;
	awm_u32 temp_alpha;
	awm_u32 vol_alpha;
	awm_u16 ui_ver;
	awm_u8 monitor_switch;
	awm_u8 logic_switch;
	awm_u8 ipeak_switch;
	awm_u8 gain_switch;
	awm_u8 vmax_switch;
	awm_u8 temp_switch;
	awm_u8 vol_switch;
	awm_u8 temp_source;
	awm_u8 vol_source;
	awm_u8 vol_mode;
	awm_u8 temp_num;
	awm_u8 vol_num;
	awm_u8 chip[16];
	struct awm_table temp[AWM_MAX_TABLES];
	struct awm_table vol[AWM_MAX_TABLES];
	awm_bool valid;
};

struct awm_state {
	awm_bool first_entry;
	awm_u32 samp_count;
	awm_s32 temp_sum;
	awm_s32 vbat_sum;
	awm_s32 temp_prev;
	awm_s32 vbat_prev;
	struct awm_table temp_cur;
	struct awm_table vol_cur;
	awm_u32 pre_vmax;
};

struct awm_result {
	awm_bool valid;
	awm_u16 ipeak;	/* BST_IPEAK field value, e.g. 0x2000, or NONE */
	awm_u16 gain;	/* attenuation floor, 0..1023, or NONE */
	awm_u32 vmax;	/* raw DSP-domain value, or NONE */
};

static __always_inline awm_u16 awm_le16(const awm_u8 *p)
{
	return (awm_u16)((awm_u16)p[0] | ((awm_u16)p[1] << 8));
}

static __always_inline awm_u32 awm_le32(const awm_u8 *p)
{
	return (awm_u32)p[0] | ((awm_u32)p[1] << 8) |
	       ((awm_u32)p[2] << 16) | ((awm_u32)p[3] << 24);
}

/* TEMP 0x22: 10-bit two's complement degrees C (0x019 = 25, 0x3D8 = -40). */
static __always_inline awm_s32 awm_temp_from_reg(awm_u16 raw)
{
	awm_u16 v = raw & 0x03FFu;

	if (v & 0x0200u)
		v |= 0xFC00u;
	return (awm_s16)v;
}

/* VBAT 0x21: 10-bit raw, 6025 mV full scale (aw_pid_2308 reg header). */
static __always_inline awm_s32 awm_vbat_from_reg(awm_u16 raw)
{
	return ((awm_s32)(raw & 0x03FFu) * (awm_s32)AWM_VBAT_RANGE_MV) /
	       (awm_s32)AWM_VBAT_INT_BITS;
}

static __always_inline void awm_table_from_le(struct awm_table *t,
					      const awm_u8 *p)
{
	t->min_val = (awm_s16)awm_le16(p + 0);
	t->max_val = (awm_s16)awm_le16(p + 2);
	t->ipeak = awm_le16(p + 4);
	t->gain = awm_le16(p + 6);
	t->vmax = awm_le32(p + 8);
}

static __always_inline void awm_state_reset(struct awm_state *st)
{
	awm_u8 *p = (awm_u8 *)st;
	awm_u32 i;

	for (i = 0; i < sizeof(*st); i++)
		p[i] = 0;
	st->first_entry = 1;
	st->pre_vmax = AWM_VMAX_NONE;
}

static __always_inline int awm_parse_monitor(const awm_u8 *p, awm_u32 len,
					     struct awm_cfg *cfg)
{
	awm_u32 check, ver, i, sum = 0;
	awm_u32 tnum, tsize, toff, vnum, vsize, voff;

	if (!p || !cfg || len < AWM_MON_HDR_SIZE)
		return AWM_E_INVAL;

	check = awm_le32(p + 0);
	ver = awm_le32(p + 4);
	if (ver != AWM_MONITOR_VER)
		return AWM_E_NOSUP;

	/* aw_monitor_param_check_sum(): sum of bytes [4, len). */
	for (i = 4; i < len; i++)
		sum += p[i];
	if ((sum & 0xFFFFFFFFu) != check)
		return AWM_E_CHECKSUM;

	for (i = 0; i < 16; i++)
		cfg->chip[i] = p[8 + i];
	cfg->chip[15] = 0;
	cfg->ui_ver = (awm_u16)awm_le32(p + 24);
	cfg->monitor_time = awm_le32(p + 28);
	cfg->monitor_count = awm_le32(p + 32);
	cfg->enable_flag = awm_le32(p + 36);
	cfg->temp_alpha = awm_le32(p + 40);
	tnum = awm_le32(p + 44);
	tsize = awm_le32(p + 48);
	toff = awm_le32(p + 52);
	cfg->vol_alpha = awm_le32(p + 56);
	vnum = awm_le32(p + 60);
	vsize = awm_le32(p + 64);
	voff = awm_le32(p + 68);

	if (cfg->monitor_time < AWM_MIN_MON_TIME_MS ||
	    cfg->monitor_time > AWM_MAX_MON_TIME_MS)
		return AWM_E_RANGE;
	if (cfg->monitor_count == 0 || cfg->monitor_count > AWM_MAX_MON_COUNT)
		return AWM_E_RANGE;
	if (cfg->temp_alpha > 1000 || cfg->vol_alpha > 1000)
		return AWM_E_RANGE;
	if (tnum == 0 || tnum > AWM_MAX_TABLES ||
	    vnum == 0 || vnum > AWM_MAX_TABLES)
		return AWM_E_RANGE;
	if (tsize != AWM_TABLE_SIZE || vsize != AWM_TABLE_SIZE)
		return AWM_E_RANGE;
	if (toff > len || (awm_u32)(len - toff) < tnum * AWM_TABLE_SIZE ||
	    voff > len || (awm_u32)(len - voff) < vnum * AWM_TABLE_SIZE)
		return AWM_E_RANGE;
	if (toff < AWM_MON_HDR_SIZE || voff < AWM_MON_HDR_SIZE)
		return AWM_E_RANGE;

	cfg->temp_num = (awm_u8)tnum;
	cfg->vol_num = (awm_u8)vnum;
	cfg->monitor_switch = (cfg->enable_flag >> 0) & 1;
	cfg->logic_switch = (cfg->enable_flag >> 1) & 1;
	cfg->ipeak_switch = (cfg->enable_flag >> 2) & 1;
	cfg->gain_switch = (cfg->enable_flag >> 3) & 1;
	cfg->vmax_switch = (cfg->enable_flag >> 4) & 1;
	cfg->temp_switch = (cfg->enable_flag >> 5) & 1;
	cfg->vol_switch = (cfg->enable_flag >> 6) & 1;
	cfg->temp_source = (cfg->enable_flag >> 7) & 1;
	cfg->vol_source = (cfg->enable_flag >> 8) & 1;
	cfg->vol_mode = (cfg->enable_flag >> 9) & 1;

	for (i = 0; i < tnum; i++)
		awm_table_from_le(&cfg->temp[i], p + toff + i * AWM_TABLE_SIZE);
	for (i = 0; i < vnum; i++)
		awm_table_from_le(&cfg->vol[i], p + voff + i * AWM_TABLE_SIZE);

	cfg->valid = 1;
	return AWM_OK;
}

/*
 * Locate the monitor DDE for dev_index and parse it.  The ACF is the exact
 * v1 container used by aw88461_acf.bin (header version 0x1, 64-byte DDEs).
 */
static __always_inline int awm_parse_acf(const awm_u8 *d, awm_u32 len,
					 awm_u16 dev_index,
					 struct awm_cfg *cfg)
{
	awm_u32 ddt_num, hdr_off, hdr_ver, i;
	awm_u32 act = 0;

	if (!d || !cfg)
		return AWM_E_INVAL;
	for (i = 0; i < sizeof(*cfg); i++)
		((awm_u8 *)cfg)[i] = 0;

	if (len < AWM_HDR_SIZE)
		return AWM_E_INVAL;
	if (awm_le32(d + 0) != AWM_ACF_ID)
		return AWM_E_INVAL;

	ddt_num = awm_le32(d + 56);
	hdr_off = awm_le32(d + 60);
	hdr_ver = awm_le32(d + 64);
	if (hdr_ver != AWM_HDR_VER)
		return AWM_E_NOSUP;
	if (ddt_num == 0 || ddt_num > AWM_MAX_DDE)
		return AWM_E_RANGE;
	if (hdr_off < AWM_HDR_SIZE || hdr_off > len ||
	    (awm_u32)(len - hdr_off) < ddt_num * AWM_DDE_SIZE)
		return AWM_E_RANGE;

	/* The vendor checks the container size exactly; mirror it. */
	act = hdr_off + ddt_num * AWM_DDE_SIZE;
	for (i = 0; i < ddt_num; i++) {
		const awm_u8 *o = d + hdr_off + i * AWM_DDE_SIZE;
		awm_u32 size = awm_le32(o + 32);

		if (act > 0xFFFFFFFFu - size)
			return AWM_E_RANGE;
		act += size;
	}
	if (act != len)
		return AWM_E_RANGE;

	for (i = 0; i < ddt_num; i++) {
		const awm_u8 *o = d + hdr_off + i * AWM_DDE_SIZE;
		awm_u32 dtype = awm_le32(o + 28);
		awm_u32 size = awm_le32(o + 32);
		awm_u32 off = awm_le32(o + 36);
		awm_u16 idx = awm_le16(o + 20);

		if (dtype != AWM_MONITOR_DDE || idx != dev_index)
			continue;
		if (off > len || (awm_u32)(len - off) < size)
			return AWM_E_RANGE;
		return awm_parse_monitor(d + off, size, cfg);
	}
	return AWM_E_NOENT;
}

/* Vendor first-entry lookup: first table with value >= min. */
static __always_inline void awm_lookup_first(const struct awm_table *t,
					     awm_u32 num, awm_s32 v,
					     struct awm_table *cur)
{
	awm_u32 i;

	for (i = 0; i < num; i++) {
		if (v >= t[i].min_val) {
			*cur = t[i];
			return;
		}
	}
}

/* Vendor steady-state lookup: min <= value <= max, otherwise keep previous. */
static __always_inline void awm_lookup_range(const struct awm_table *t,
					     awm_u32 num, awm_s32 v,
					     struct awm_table *cur)
{
	awm_u32 i;

	for (i = 0; i < num; i++) {
		if (v >= t[i].min_val && v <= t[i].max_val) {
			*cur = t[i];
			return;
		}
	}
}

static __always_inline awm_u16 awm_max_u16(awm_u16 a, awm_u16 b)
{
	return a > b ? a : b;
}

static __always_inline awm_u16 awm_min_u16(awm_u16 a, awm_u16 b)
{
	return a < b ? a : b;
}

static __always_inline awm_u32 awm_max_u32(awm_u32 a, awm_u32 b)
{
	return a > b ? a : b;
}

static __always_inline awm_u32 awm_min_u32(awm_u32 a, awm_u32 b)
{
	return a < b ? a : b;
}

/*
 * Combine the temperature and VBAT tables exactly like aw_monitor_get_cfg().
 * |t| and |v| already have their fields set to NONE when the corresponding
 * temp/vol switch is disabled.  The ipeak/gain/vmax output switches are
 * applied last, so a NONE result means "do not write".
 */
static __always_inline void awm_combine(const struct awm_cfg *cfg,
					const struct awm_table *t,
					const struct awm_table *v,
					struct awm_result *r)
{
	awm_u16 ipeak, gain;
	awm_u32 vmax;

	if (t->ipeak == AWM_IPEAK_NONE && v->ipeak == AWM_IPEAK_NONE) {
		ipeak = t->ipeak;
		gain = t->gain;
		vmax = t->vmax;
	} else if (t->ipeak == AWM_IPEAK_NONE) {
		ipeak = v->ipeak;
		gain = v->gain;
		vmax = v->vmax;
	} else if (v->ipeak == AWM_IPEAK_NONE) {
		ipeak = t->ipeak;
		gain = t->gain;
		vmax = t->vmax;
	} else if (cfg->logic_switch == 0) {	/* OR: most protective */
		ipeak = awm_min_u16(t->ipeak, v->ipeak);
		gain = awm_max_u16(t->gain, v->gain);
		vmax = awm_max_u32(t->vmax, v->vmax);
	} else {				/* AND */
		ipeak = awm_max_u16(t->ipeak, v->ipeak);
		gain = awm_min_u16(t->gain, v->gain);
		vmax = awm_min_u32(t->vmax, v->vmax);
	}

	r->ipeak = cfg->ipeak_switch ? ipeak : AWM_IPEAK_NONE;
	r->gain = cfg->gain_switch ? gain : AWM_GAIN_NONE;
	r->vmax = cfg->vmax_switch ? vmax : AWM_VMAX_NONE;
	r->valid = 1;
}

/*
 * One monitor sample.  Returns AWM_OK and res->valid=1 when a decision is
 * available, AWM_OK/res->valid=0 when more samples are needed.
 *
 * temp_c and vbat_mv are already scaled (see awm_temp_from_reg()/
 * awm_vbat_from_reg()).  The state machine mirrors aw_monitor_work():
 * first sample uses the >= min lookup, later samples use the averaged and
 * alpha-filtered range lookup, and a missing range keeps the previous table.
 */
static __always_inline int awm_step(const struct awm_cfg *cfg,
				    struct awm_state *st,
				    awm_s32 temp_c, awm_s32 vbat_mv,
				    struct awm_result *res)
{
	struct awm_table t, v;
	awm_s32 tavg, vavg, tfil, vfil;

	if (!cfg || !st || !res)
		return AWM_E_INVAL;
	res->valid = 0;
	res->ipeak = AWM_IPEAK_NONE;
	res->gain = AWM_GAIN_NONE;
	res->vmax = AWM_VMAX_NONE;
	if (!cfg->valid)
		return AWM_E_INVAL;
	if (!cfg->monitor_switch)
		return AWM_OK;

	st->temp_sum += temp_c;
	st->vbat_sum += vbat_mv;
	st->samp_count++;

	if (!st->first_entry && st->samp_count < cfg->monitor_count)
		return AWM_OK;

	if (st->first_entry) {
		awm_lookup_first(cfg->temp, cfg->temp_num, st->temp_sum,
				 &st->temp_cur);
		awm_lookup_first(cfg->vol, cfg->vol_num, st->vbat_sum,
				 &st->vol_cur);
	} else {
		tavg = st->temp_sum / (awm_s32)st->samp_count;
		vavg = st->vbat_sum / (awm_s32)st->samp_count;
		tfil = ((awm_s32)cfg->temp_alpha * tavg +
			(1000 - (awm_s32)cfg->temp_alpha) * st->temp_prev) / 1000;
		vfil = ((awm_s32)cfg->vol_alpha * vavg +
			(1000 - (awm_s32)cfg->vol_alpha) * st->vbat_prev) / 1000;
		st->temp_sum = tfil;
		st->vbat_sum = vfil;
		awm_lookup_range(cfg->temp, cfg->temp_num, tfil, &st->temp_cur);
		awm_lookup_range(cfg->vol, cfg->vol_num, vfil, &st->vol_cur);
	}

	t = st->temp_cur;
	v = st->vol_cur;
	if (!cfg->temp_switch) {
		t.ipeak = AWM_IPEAK_NONE;
		t.gain = AWM_GAIN_NONE;
		t.vmax = AWM_VMAX_NONE;
	}
	if (!cfg->vol_switch) {
		v.ipeak = AWM_IPEAK_NONE;
		v.gain = AWM_GAIN_NONE;
		v.vmax = AWM_VMAX_NONE;
	}
	awm_combine(cfg, &t, &v, res);

	st->temp_prev = st->temp_sum;
	st->vbat_prev = st->vbat_sum;
	st->temp_sum = 0;
	st->vbat_sum = 0;
	st->samp_count = 0;
	st->first_entry = 0;
	st->pre_vmax = res->vmax;
	return AWM_OK;
}

/*
 * Volume floor.  The user control is loudness (higher = louder); the monitor
 * gain is an attenuation step (higher = quieter).  The driver converts the
 * user value to attenuation first.  The monitor can only increase it.
 */
static __always_inline awm_u16 awm_apply_gain_floor(awm_u16 user_att,
						    awm_u16 mon_gain)
{
	if (mon_gain == AWM_GAIN_NONE)
		return user_att;
	return user_att > mon_gain ? user_att : mon_gain;
}

/*
 * Clock-stop gate.  The monitor must not write when the amplifier is powered
 * down/muted or when the I2S clocks/PLL are not stable.  NOCLKS means the
 * bit clock stopped; treat it as "no update", never as a fault.
 */
static __always_inline awm_bool awm_can_update(awm_u16 sysst, awm_u16 sysctrl,
					       awm_bool powered,
					       awm_bool running)
{
	if (!powered || !running)
		return 0;
	if (sysctrl & (AWM_SYSCTRL_PWDN | AWM_SYSCTRL_AMPPD |
		       AWM_SYSCTRL_HMUTE | AWM_SYSCTRL_ULS_HMUTE))
		return 0;
	if ((sysst & (AWM_SYSST_PLLS | AWM_SYSST_CLKS)) !=
	    (AWM_SYSST_PLLS | AWM_SYSST_CLKS))
		return 0;
	if (sysst & AWM_SYSST_NOCLKS)
		return 0;
	return 1;
}

#endif /* AW_MONITOR_CORE_H */
