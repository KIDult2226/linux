// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW88461 I2S amplifier (PID 0x2308).
 * Register layout and power sequencing follow the AWINIC PID 2308 driver.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/i2c.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "aw88395/aw88395_device.h"
#include "aw_monitor_core.h"

/* Optional q6apm sink. decl only: q6apm may be absent, so use symbol_get. */
void tb522fu_sp_vmax(u32 ch, u32 vmax);

static bool aw88461_monitor_enable = true;
module_param_named(monitor, aw88461_monitor_enable, bool, 0444);
MODULE_PARM_DESC(monitor, "Enable factory ACF temperature/VBAT ipeak and gain derating (default 1)");

static unsigned int continuous_iv_mask;
module_param(continuous_iv_mask, uint, 0400);
MODULE_PARM_DESC(continuous_iv_mask, "Disable PSM on selected channels for the next playback");

/*
 * Fixed ACF profile_volume bias (22 on TB522FU, so SYSCTRL2 sits at 0xc016).
 * Writing 1 removes that constant bias from the attenuation calculation and
 * immediately refreshes SYSCTRL2 on every online amplifier to 0xc000 at max
 * volume.  The ACF monitor gain floor (awm_apply_gain_floor) still applies.
 */
static bool aw88461_waive_profile_volume;
static LIST_HEAD(aw88461_amps);
static DEFINE_MUTEX(aw88461_amps_lock);

static int aw88461_refresh_online_amps(void);

static int aw88461_waive_profile_volume_set(const char *val,
					    const struct kernel_param *kp)
{
	bool old, new;
	int ret;

	ret = kstrtobool(val, &new);
	if (ret)
		return ret;
	old = READ_ONCE(aw88461_waive_profile_volume);
	if (old == new)
		return 0;
	WRITE_ONCE(aw88461_waive_profile_volume, new);
	ret = aw88461_refresh_online_amps();
	if (ret) {
		pr_err("aw88461: profile_volume waiver=%u refresh failed: %d; restoring %u\n",
		       new, ret, old);
		WRITE_ONCE(aw88461_waive_profile_volume, old);
		aw88461_refresh_online_amps();
	}
	return ret;
}

static const struct kernel_param_ops aw88461_waive_profile_volume_ops = {
	.set = aw88461_waive_profile_volume_set,
	.get = param_get_bool,
};
module_param_cb(waive_profile_volume, &aw88461_waive_profile_volume_ops,
		&aw88461_waive_profile_volume, 0644);
MODULE_PARM_DESC(waive_profile_volume,
	"Waive fixed ACF profile_volume bias at runtime (default 0; 1 refreshes online amplifiers' SYSCTRL2 without bypassing the monitor gain floor)");

#define AW88461_ID		0x00
#define AW88461_SYSST		0x01
#define AW88461_SYSINTM		0x03
#define AW88461_SYSCTRL		0x04
#define AW88461_SYSCTRL2		0x05
#define AW88461_BSTCTRL2	0x61
#define AW88461_I2SCTRL1		0x06
#define AW88461_TEMP		0x22
#define AW88461_VBAT		0x21
#define AW88461_NGCTRL3		0x5e
#define AW88461_CHANNELS		6
#define AW88461_CHIP_ID		0x2308
#define AW88461_SOFT_RESET	0x55aa
#define AW88461_PWDN		BIT(0)
#define AW88461_AMPPD		BIT(1)
#define AW88461_HMUTE		BIT(8)
#define AW88461_TXEN		BIT(13)
#define AW88461_ULS_HMUTE	BIT(15)
#define AW88461_PSM_EN		BIT(14)
#define AW88461_VOLUME		GENMASK(9, 0)
#define AW88461_NOISE_GATE	BIT(0)
#define AW88461_PLL_LOCK		(BIT(4) | BIT(0))
#define AW88461_BOOST_READY	BIT(9)
#define AW88461_SWITCHING	BIT(8)
#define AW88461_FAULTS		(BIT(14) | BIT(11) | BIT(5) | BIT(3) | BIT(1))

struct aw88461 {
	struct aw_device aw_dev;
	struct reset_control *reset;
	/* Serialize DAPM power transitions and mixer/DAI register access. */
	struct mutex lock;
	struct work_struct start_work;
	struct delayed_work mon_work;
	struct awm_cfg mon_cfg;
	struct awm_state mon_state;
	struct awm_result mon_last;
	unsigned int mon_samples;
	unsigned int mon_errors;
	unsigned long mon_last_jiffies;
	u16 mon_last_temp_raw;
	u16 mon_last_vbat_raw;
	bool mon_last_valid;
	bool mon_running;
	bool mon_failed;
	u16 mon_gain;
	u16 ipeak_ceiling;
	bool ipeak_ceiling_valid;
	bool mon_vmax_logged;
	u32 last_vmax;
	bool last_vmax_valid;
	unsigned int volume;
	unsigned int volume_limit;
	unsigned int profile_volume;
	unsigned int profile_txen;
	unsigned int profile_psm;
	bool enabled;
	bool running;
	bool powered;
	bool faulted;
	bool reset_deasserted;
	bool tdm;
	struct list_head list;
};

static const struct regmap_config aw88461_regmap_config = {
	.reg_bits = 8,
	.val_bits = 16,
	.val_format_endian = REGMAP_ENDIAN_BIG,
	.max_register = 0x7f,
};

static void aw88461_reset(void *data)
{
	struct aw88461 *amp = data;

	if (amp->reset_deasserted) {
		reset_control_assert(amp->reset);
		amp->reset_deasserted = false;
	}
}

static int aw88461_fault(struct aw88461 *amp, int error)
{
	/* A shared reset must not reset other active amplifiers. */
	regmap_update_bits(amp->aw_dev.regmap, AW88461_SYSCTRL,
			   AW88461_HMUTE | AW88461_ULS_HMUTE |
			   AW88461_AMPPD | AW88461_PWDN | AW88461_TXEN,
			   AW88461_HMUTE | AW88461_ULS_HMUTE |
			   AW88461_AMPPD | AW88461_PWDN);
	amp->powered = false;
	amp->faulted = true;
	aw88461_reset(amp);
	return error;
}

static int aw88461_set_volume(struct aw88461 *amp, unsigned int attenuation)
{
	return regmap_update_bits(amp->aw_dev.regmap, AW88461_SYSCTRL2,
				  AW88461_VOLUME, min(attenuation, 1023U));
}

static int aw88461_fade(struct aw88461 *amp, int from, int to,
			unsigned int delay_us)
{
	int step = from < to ? 64 : -64;
	int ret;

	while (from != to) {
		ret = aw88461_set_volume(amp, from);
		if (ret)
			return ret;
		usleep_range(delay_us, delay_us + 10);
		from = step > 0 ? min(from + step, to) : max(from + step, to);
	}
	return aw88461_set_volume(amp, to);
}

static unsigned int aw88461_effective_att_for(struct aw88461 *amp,
					      unsigned int volume)
{
	unsigned int bias = READ_ONCE(aw88461_waive_profile_volume) ?
			    0U : amp->profile_volume;
	unsigned int att;

	if (volume > 1023U)
		volume = 1023U;
	att = 1023U - volume + bias;
	if (att > 1023U)
		att = 1023U;
	return awm_apply_gain_floor((awm_u16)att, amp->mon_gain);
}

static unsigned int aw88461_effective_att(struct aw88461 *amp)
{
	return aw88461_effective_att_for(amp, amp->volume);
}

static int aw88461_refresh_online_amps(void)
{
	struct aw88461 *amp;
	unsigned int waive = READ_ONCE(aw88461_waive_profile_volume);
	int online = 0, updated = 0, errors = 0, first_err = 0;

	mutex_lock(&aw88461_amps_lock);
	list_for_each_entry(amp, &aw88461_amps, list) {
		unsigned int att, cur = 0;
		int ret;

		mutex_lock(&amp->lock);
		if (!amp->powered || amp->faulted) {
			mutex_unlock(&amp->lock);
			continue;
		}
		online++;
		att = aw88461_effective_att(amp);
		ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL2, &cur);
		if (ret)
			goto amp_error;
		if ((cur & AW88461_VOLUME) != att) {
			ret = aw88461_set_volume(amp, att);
			if (ret)
				goto amp_error;
			ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL2,
					  &cur);
			if (ret)
				goto amp_error;
			updated++;
		}
		dev_info(amp->aw_dev.dev,
			 "profile_volume waiver=%u: profile_volume=%u mon_gain=0x%x att=%u SYSCTRL2=0x%04x\n",
			 waive, amp->profile_volume, amp->mon_gain, att, cur);
		mutex_unlock(&amp->lock);
		continue;
amp_error:
		errors++;
		if (!first_err)
			first_err = ret;
		dev_err(amp->aw_dev.dev,
			"profile_volume waiver=%u refresh failed: %d (SYSCTRL2 readback=0x%04x)\n",
			waive, ret, cur);
		mutex_unlock(&amp->lock);
	}
	mutex_unlock(&aw88461_amps_lock);
	pr_info("aw88461: profile_volume waiver=%u refresh: online=%d updated=%d errors=%d\n",
		waive, online, updated, errors);
	return first_err;
}

/*
 * Stock AW882XX kernel monitor: ACF temperature/VBAT tables apply an ipeak
 * ceiling and a gain floor. VMAX is forwarded asynchronously to q6apm's
 * stock SP_RX setParam lane when present (the vendor kernel VMAX builder
 * is a no-op; userspace PAL normally owns this write path). Without the
 * q6apm sink it stays log-only.
 */
static void aw88461_monitor_stop(struct aw88461 *amp)
{
	WRITE_ONCE(amp->mon_running, false);
	cancel_delayed_work(&amp->mon_work);
}

static void aw88461_monitor_start(struct aw88461 *amp)
{
	if (!aw88461_monitor_enable || !amp->mon_cfg.valid || amp->mon_failed)
		return;
	if (!amp->mon_cfg.monitor_switch)
		return;
	WRITE_ONCE(amp->mon_running, true);
	amp->mon_errors = 0;
	/* A new playback owns a new SP_RX graph; resend the current VMAX.
	 * Keep skip-zero for the first VMAX=0 (the graph default is base). */
	amp->last_vmax_valid = false;
	mod_delayed_work(system_wq, &amp->mon_work, 0);
}

static void aw88461_dsp_write_vmax(struct aw88461 *amp, u32 vmax)
{
	typeof(&tb522fu_sp_vmax) send = symbol_get(tb522fu_sp_vmax);

	if (send) {
		send(amp->aw_dev.channel, vmax);
		symbol_put(tb522fu_sp_vmax);
	}
	if (!amp->mon_vmax_logged) {
		dev_info(amp->aw_dev.dev,
			 "ACF monitor VMAX=0x%08x %s\n", vmax,
			 send ? "forwarded to q6apm SP_RX setParam path" :
				"left log-only (q6apm VMAX sink absent)");
		amp->mon_vmax_logged = true;
	}
}

static void aw88461_monitor_work(struct work_struct *work)
{
	struct aw88461 *amp = container_of(work, struct aw88461,
					  mon_work.work);
	struct regmap *map = amp->aw_dev.regmap;
	struct awm_result r;
	unsigned int sysst = 0, sysctrl = 0, temp = 0, vbat = 0, cur;
	int ret;

	guard(mutex)(&amp->lock);
	if (!READ_ONCE(amp->mon_running) || amp->mon_failed ||
	    !amp->mon_cfg.valid)
		return;
	if (!amp->powered || amp->faulted ||
	    !READ_ONCE(amp->enabled) || !READ_ONCE(amp->running))
		return;

	ret = regmap_read(map, AW88461_SYSST, &sysst);
	if (ret)
		goto monitor_error;
	ret = regmap_read(map, AW88461_SYSCTRL, &sysctrl);
	if (ret)
		goto monitor_error;
	if (!awm_can_update((awm_u16)sysst, (awm_u16)sysctrl,
			    amp->powered, amp->running)) {
		WRITE_ONCE(amp->mon_running, false);
		dev_dbg(amp->aw_dev.dev,
			"monitor stopped: clock/mute gate sysst=%#x sysctrl=%#x\n",
			sysst, sysctrl);
		return;
	}

	ret = regmap_read(map, AW88461_TEMP, &temp);
	if (ret)
		goto monitor_error;
	ret = regmap_read(map, AW88461_VBAT, &vbat);
	if (ret)
		goto monitor_error;

	amp->mon_last_temp_raw = (u16)temp;
	amp->mon_last_vbat_raw = (u16)vbat;
	amp->mon_last_jiffies = jiffies;
	amp->mon_samples++;
	ret = awm_step(&amp->mon_cfg, &amp->mon_state,
		       awm_temp_from_reg((awm_u16)temp),
		       awm_vbat_from_reg((awm_u16)vbat), &r);
	if (ret)
		goto monitor_error;
	amp->mon_last_valid = r.valid;
	if (r.valid)
		amp->mon_last = r;
	amp->mon_errors = 0;
	if (!r.valid)
		goto reschedule;

	if (r.ipeak != AWM_IPEAK_NONE) {
		u16 target = r.ipeak & AWM_IPEAK_MASK;

		if (!amp->ipeak_ceiling_valid) {
			dev_warn_once(amp->aw_dev.dev,
				      "monitor ipeak skipped: static ceiling unknown\n");
		} else {
			if (target > amp->ipeak_ceiling)
				target = amp->ipeak_ceiling;
			ret = regmap_read(map, AW88461_BSTCTRL2, &cur);
			if (ret)
				goto monitor_error;
			if ((cur & AWM_IPEAK_MASK) != target) {
				ret = regmap_update_bits(map, AW88461_BSTCTRL2,
							 AWM_IPEAK_MASK, target);
				if (ret)
					goto monitor_error;
			}
		}
	}

	if (r.gain != AWM_GAIN_NONE && r.gain <= 1023) {
		amp->mon_gain = r.gain;
		ret = regmap_read(map, AW88461_SYSCTRL2, &cur);
		if (ret)
			goto monitor_error;
		if ((cur & AW88461_VOLUME) !=
		    aw88461_effective_att(amp)) {
			ret = aw88461_set_volume(amp,
						 aw88461_effective_att(amp));
			if (ret)
				goto monitor_error;
		}
	}

	if (r.vmax != AWM_VMAX_NONE &&
	    (!amp->last_vmax_valid || amp->last_vmax != r.vmax)) {
		if (r.vmax != 0 || amp->last_vmax_valid)
			aw88461_dsp_write_vmax(amp, r.vmax);
		amp->last_vmax = r.vmax;
		amp->last_vmax_valid = true;
	}

reschedule:
	if (READ_ONCE(amp->mon_running))
		schedule_delayed_work(&amp->mon_work,
				      msecs_to_jiffies(amp->mon_cfg.monitor_time));
	return;

monitor_error:
	amp->mon_last_valid = false;
	WRITE_ONCE(amp->mon_running, false);
	amp->mon_failed = true;
	dev_err(amp->aw_dev.dev,
		"monitor disabled after error %d; audio path unchanged, no reset\n",
		ret);
}

static ssize_t monitor_state_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct aw88461 *amp = dev_get_drvdata(dev);
	struct awm_state st;
	struct awm_cfg cfg;
	struct awm_result last;
	int n = 0;

	if (!amp)
		return -ENODEV;
	mutex_lock(&amp->lock);
	st = amp->mon_state;
	cfg = amp->mon_cfg;
	last = amp->mon_last;
	n += scnprintf(buf + n, PAGE_SIZE - n,
		       "channel=%u powered=%u enabled=%u running=%u faulted=%u "
		       "monitor_running=%u monitor_failed=%u acf_valid=%u "
		       "monitor_time=%u monitor_count=%u enable=0x%x "
		       "raw_temp=0x%x raw_vbat=0x%x last_valid=%u "
		       "ipeak=0x%x gain=0x%x vmax=0x%x "
		       "temp_row=%d..%d tipeak=0x%x tgain=0x%x tvmax=0x%x "
		       "vbat_row=%d..%d vipeak=0x%x vgain=0x%x vvmax=0x%x "
		       "samples=%u errors=%u last_jiffies=%lu "
		       "mon_gain=0x%x ipeak_ceiling=0x%x ipeak_ceiling_valid=%u "
		       "writes=ipeak/gain\n",
		       amp->aw_dev.channel,
		       amp->powered, READ_ONCE(amp->enabled),
		       READ_ONCE(amp->running), amp->faulted,
		       READ_ONCE(amp->mon_running), amp->mon_failed,
		       cfg.valid, cfg.monitor_time, cfg.monitor_count,
		       cfg.enable_flag, amp->mon_last_temp_raw,
		       amp->mon_last_vbat_raw, amp->mon_last_valid,
		       last.ipeak, last.gain, last.vmax,
		       st.temp_cur.min_val, st.temp_cur.max_val,
		       st.temp_cur.ipeak, st.temp_cur.gain, st.temp_cur.vmax,
		       st.vol_cur.min_val, st.vol_cur.max_val,
		       st.vol_cur.ipeak, st.vol_cur.gain, st.vol_cur.vmax,
		       amp->mon_samples, amp->mon_errors,
		       amp->mon_last_jiffies,
		       amp->mon_gain, amp->ipeak_ceiling,
		       amp->ipeak_ceiling_valid);
	mutex_unlock(&amp->lock);
	return n;
}

static DEVICE_ATTR_RO(monitor_state);

static void aw88461_remove_monitor_file(void *data)
{
	struct aw88461 *amp = data;

	device_remove_file(&amp->aw_dev.i2c->dev, &dev_attr_monitor_state);
}

static int aw88461_pm_suspend(struct device *dev)
{
	struct aw88461 *amp = dev_get_drvdata(dev);

	if (!amp)
		return 0;
	WRITE_ONCE(amp->mon_running, false);
	disable_work_sync(&amp->start_work);
	cancel_delayed_work_sync(&amp->mon_work);
	return 0;
}

static int aw88461_pm_resume(struct device *dev)
{
	struct aw88461 *amp = dev_get_drvdata(dev);

	if (!amp)
		return 0;
	enable_work(&amp->start_work);
	return 0;
}

static SIMPLE_DEV_PM_OPS(aw88461_pm_ops, aw88461_pm_suspend,
			 aw88461_pm_resume);

static int aw88461_check_psm(struct aw88461 *amp, unsigned int expected)
{
	unsigned int value, ctl;
	int ret;

	if (amp->powered) {
		ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL, &ctl);
		if (ret)
			return ret;
		if (ctl != 0x7250)
			return -EIO;
	}

	ret = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL2, &value);
	if (ret)
		return ret;
	return (value & AW88461_PSM_EN) == expected ? 0 : -EIO;
}

static int aw88461_stop(struct aw88461 *amp)
{
	struct regmap *map = amp->aw_dev.regmap;
	int ret;

	aw88461_monitor_stop(amp);
	if (!amp->powered)
		return 0;
	amp->powered = false;
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_ULS_HMUTE, AW88461_ULS_HMUTE);
	if (ret)
		return aw88461_fault(amp, ret);
	ret = aw88461_fade(amp, aw88461_effective_att(amp), 1023, 500);
	if (ret)
		return aw88461_fault(amp, ret);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_HMUTE, AW88461_HMUTE);
	if (ret)
		return aw88461_fault(amp, ret);
	usleep_range(10000, 10500);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_TXEN, 0);
	if (ret)
		return aw88461_fault(amp, ret);
	usleep_range(1000, 1200);
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_AMPPD | AW88461_PWDN,
				 AW88461_AMPPD | AW88461_PWDN);
	if (!ret)
		ret = regmap_update_bits(map, AW88461_SYSCTRL2,
					 AW88461_PSM_EN, amp->profile_psm);
	if (!ret)
		ret = aw88461_check_psm(amp, amp->profile_psm);
	return ret ? aw88461_fault(amp, ret) : 0;
}

static bool aw88461_active(struct aw88461 *amp)
{
	return READ_ONCE(amp->enabled) && READ_ONCE(amp->running);
}

static int aw88461_start(struct aw88461 *amp)
{
	struct regmap *map = amp->aw_dev.regmap;
	unsigned int status = 0, noise_gate, ready;
	unsigned int psm = amp->profile_psm;
	int ret;

	if (amp->faulted)
		return -EIO;
	if (amp->powered || !aw88461_active(amp))
		return 0;
	if (amp->aw_dev.channel < AW88461_CHANNELS &&
	    (READ_ONCE(continuous_iv_mask) & BIT(amp->aw_dev.channel)))
		psm = 0;
	ret = regmap_update_bits(map, AW88461_SYSCTRL2, AW88461_PSM_EN, psm);
	if (ret)
		goto stop;
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_PWDN, 0);
	if (ret)
		goto stop;
	amp->powered = true;
	usleep_range(2000, 2200);
	ret = regmap_read_poll_timeout(map, AW88461_SYSST, status,
				       (status & AW88461_PLL_LOCK) == AW88461_PLL_LOCK ||
				       !aw88461_active(amp),
				       2000, 100000);
	if (ret) {
		dev_err(amp->aw_dev.dev, "PLL lock failed: %d, status %#x\n", ret, status);
		goto stop;
	}
	if (!aw88461_active(amp))
		return aw88461_stop(amp);
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_AMPPD, 0);
	if (ret)
		goto stop;
	usleep_range(1000, 1200);
	ret = regmap_read(map, AW88461_NGCTRL3, &noise_gate);
	if (ret)
		goto stop;
	ready = AW88461_PLL_LOCK | AW88461_BOOST_READY;
	if (!(noise_gate & AW88461_NOISE_GATE))
		ready |= AW88461_SWITCHING;
	ret = regmap_read_poll_timeout(map, AW88461_SYSST, status,
				       (status & ready) == ready || !aw88461_active(amp),
				       2000, 20000);
	if (ret) {
		dev_err(amp->aw_dev.dev, "amplifier ready failed: %d, status %#x\n", ret, status);
		goto stop;
	}
	if (!aw88461_active(amp))
		return aw88461_stop(amp);
	if (status & AW88461_FAULTS) {
		ret = -EIO;
		goto stop;
	}
	ret = regmap_update_bits(map, AW88461_SYSCTRL, AW88461_TXEN,
				 amp->profile_txen);
	if (ret)
		goto stop;
	ret = regmap_update_bits(map, AW88461_SYSCTRL,
				 AW88461_HMUTE | AW88461_ULS_HMUTE, 0);
	if (ret)
		goto stop;
	ret = aw88461_fade(amp, 1023, aw88461_effective_att(amp), 100);
	if (ret)
		goto stop;
	aw88461_monitor_start(amp);
	return 0;
stop:
	return aw88461_fault(amp, ret);
}

/*
 * Pick the Music profile. V1 ACF images are renumbered sequentially by
 * aw_dev_create_prof_name_list_v1(), so the id is useless there and the
 * name the library built for each entry has to be used instead.
 */
static int aw88461_music_profile(struct aw_device *aw_dev, u32 hdr_version)
{
	struct aw_prof_info *info = &aw_dev->prof_info;
	unsigned int i;

	if (hdr_version == AW88395_CFG_HDR_VER_V1) {
		for (i = 0; i < info->count; i++) {
			if (info->prof_name_list &&
			    info->prof_name_list[i] &&
			    !strncasecmp(info->prof_name_list[i], "Music",
					 PROFILE_STR_MAX))
				return i;
		}
	} else {
		for (i = 0; i < info->count; i++) {
			if (info->prof_desc[i].id == AW88395_PROFILE_MUSIC)
				return i;
		}
	}
	/* Single-profile images carry no usable name. */
	if (info->count == 1)
		return 0;
	return -ENOENT;
}

static int aw88461_load_profile(struct aw88461 *amp)
{
	struct aw_device *aw_dev = &amp->aw_dev;
	const struct firmware *fw;
	struct aw_container *cfg;
	struct aw_cfg_hdr *hdr;
	struct aw_sec_data_desc *regs = NULL;
	const char *name;
	unsigned int i, address, value;
	int idx, ret;

	ret = device_property_read_string(aw_dev->dev, "firmware-name", &name);
	if (ret)
		return ret;
	ret = request_firmware(&fw, name, aw_dev->dev);
	if (ret)
		return ret;
	if (fw->size < sizeof(struct aw_cfg_hdr)) {
		ret = -EINVAL;
		goto release;
	}
	if (fw->size > INT_MAX) {
		ret = -EFBIG;
		goto release;
	}
	cfg = devm_kzalloc(aw_dev->dev, struct_size(cfg, data, fw->size), GFP_KERNEL);
	if (!cfg) {
		ret = -ENOMEM;
		goto release;
	}
	cfg->len = fw->size;
	memcpy(cfg->data, fw->data, fw->size);
	ret = aw88395_dev_load_acf_check(aw_dev, cfg);
	if (ret)
		goto release;
	ret = aw88395_dev_cfg_load(aw_dev, cfg);
	if (ret)
		goto release;
	{
		int mret = awm_parse_acf(fw->data, (awm_u32)fw->size,
					 (awm_u16)aw_dev->channel,
					 &amp->mon_cfg);

		if (mret) {
			dev_warn(aw_dev->dev,
				 "ACF monitor unavailable for channel %u: %d; static profile only\n",
				 aw_dev->channel, mret);
		} else {
			dev_info(aw_dev->dev,
				 "ACF monitor: %u ms, count=%u, enable=0x%x, temp=%u vol=%u chip=%s\n",
				 amp->mon_cfg.monitor_time,
				 amp->mon_cfg.monitor_count,
				 amp->mon_cfg.enable_flag,
				 amp->mon_cfg.temp_num,
				 amp->mon_cfg.vol_num,
				 (char *)amp->mon_cfg.chip);
		}
	}
	hdr = (struct aw_cfg_hdr *)cfg->data;
	idx = aw88461_music_profile(aw_dev, hdr->hdr_version);
	if (idx < 0) {
		ret = idx;
		goto release;
	}
	regs = &aw_dev->prof_info.prof_desc[idx].sec_desc[AW88395_DATA_TYPE_REG];
	ret = -EINVAL;
	if (!regs || !regs->len || regs->len % 4)
		goto release;
	/* Validate the entire section before writing any of its registers. */
	for (i = 0; i < regs->len; i += 4) {
		address = get_unaligned_le16(regs->data + i);
		value = get_unaligned_le16(regs->data + i + 2);
		if (address == 0xff && !value)
			continue;
		if (!((address >= 3 && address <= 0x1f) ||
		      (address >= 0x30 && address <= 0x38) ||
		      (address >= 0x3a && address <= 0x3f) ||
		      (address >= 0x50 && address <= 0x6d)))
			goto release;
	}
	ret = regmap_write(aw_dev->regmap, AW88461_ID, AW88461_SOFT_RESET);
	if (ret)
		goto release;
	usleep_range(1000, 1200);
	for (i = 0; i < regs->len; i += 4) {
		address = get_unaligned_le16(regs->data + i);
		value = get_unaligned_le16(regs->data + i + 2);
		/* PID 2308 has no software VCALB register; ff is its sentinel. */
		if (address == 0xff)
			continue;
		if (address == AW88461_SYSINTM)
			value = 0xffff;
		if (address == AW88461_SYSCTRL) {
			amp->profile_txen = value & AW88461_TXEN;
			value |= AW88461_PWDN | AW88461_AMPPD |
				 AW88461_HMUTE | AW88461_ULS_HMUTE;
			value &= ~AW88461_TXEN;
		}
		if (address == AW88461_SYSCTRL2) {
			amp->profile_volume = value & AW88461_VOLUME;
			amp->profile_psm = value & AW88461_PSM_EN;
			value |= AW88461_VOLUME;
		}
		ret = regmap_write(aw_dev->regmap, address, value);
		if (ret)
			goto release;
	}
	{
		unsigned int bst = 0;
		int rret = regmap_read(aw_dev->regmap, AW88461_BSTCTRL2, &bst);

		if (rret) {
			dev_warn(aw_dev->dev,
				 "cannot read BSTCTRL2 ipeak ceiling: %d; monitor ipeak writes disabled\n",
				 rret);
		} else {
			amp->ipeak_ceiling = bst & AWM_IPEAK_MASK;
			amp->ipeak_ceiling_valid = true;
		}
	}
release:
	release_firmware(fw);
	return ret;
}

static int aw88461_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);
	unsigned int frame, width;
	int ret;

	if (params_rate(params) != 48000)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->tdm) {
		/* The board ACF owns the TDM mode and this amplifier's slot. */
		if (params_channels(params) != 8 || params_width(params) != 32 ||
		    params_physical_width(params) != 32)
			return -EINVAL;
		return amp->faulted ? -EIO : 0;
	}
	if (params_channels(params) != 2)
		return -EINVAL;
	switch (params_width(params)) {
	case 16:
		width = 0;
		break;
	case 24:
		width = 2;
		break;
	case 32:
		width = 3;
		break;
	default:
		return -EINVAL;
	}
	frame = params_physical_width(params) == 16 ? 0 : 2;
	if (amp->faulted)
		return -EIO;
	ret = regmap_update_bits(amp->aw_dev.regmap, AW88461_I2SCTRL1,
				 GENMASK(9, 0), FIELD_PREP(GENMASK(7, 6), width) |
				 FIELD_PREP(GENMASK(5, 4), frame) | 8);
	return ret ? aw88461_fault(amp, ret) : 0;
}

static int aw88461_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	unsigned int format = fmt & SND_SOC_DAIFMT_FORMAT_MASK;

	if ((format != SND_SOC_DAIFMT_I2S && format != SND_SOC_DAIFMT_DSP_B) ||
	    (fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF ||
	    (fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_BC_FC)
		return -EINVAL;
	return 0;
}

static int aw88461_set_tdm_slot(struct snd_soc_dai *dai, unsigned int tx_mask,
				unsigned int rx_mask, int slots, int slot_width)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);

	/* Stock AW88461 profiles select one of the eight 32-bit receive slots. */
	if (tx_mask || rx_mask != 0xff || slots != 8 || slot_width != 32)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->faulted)
		return -EBUSY;
	/*
	 * Playback and read-only VI capture are separate backend links sharing
	 * this codec DAI.  The second identical TDM configuration must succeed
	 * while playback owns the amplifier; it changes no hardware state.
	 */
	if (amp->powered && !amp->tdm)
		return -EBUSY;
	amp->tdm = true;
	return 0;
}

static int aw88461_trigger(struct snd_pcm_substream *substream, int cmd,
			   struct snd_soc_dai *dai)
{
	struct aw88461 *amp = snd_soc_component_get_drvdata(dai->component);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		WRITE_ONCE(amp->running, true);
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH:
		WRITE_ONCE(amp->running, false);
		break;
	default:
		return -EINVAL;
	}
	/* Trigger may be atomic; all I2C and power sequencing runs in work. */
	schedule_work(&amp->start_work);
	return 0;
}

static const struct snd_soc_dai_ops aw88461_dai_ops = {
	.hw_params = aw88461_hw_params,
	.set_fmt = aw88461_set_fmt,
	.set_tdm_slot = aw88461_set_tdm_slot,
	.trigger = aw88461_trigger,
};

static struct snd_soc_dai_driver aw88461_dai = {
	.name = "aw88461-aif",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 2,
		.channels_max = 8,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE |
			   SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &aw88461_dai_ops,
};

static int aw88461_volume_info(struct snd_kcontrol *kcontrol,
			       struct snd_ctl_elem_info *info)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 1;
	info->value.integer.min = 0;
	info->value.integer.max = amp->volume_limit;
	return 0;
}

static int aw88461_volume_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	guard(mutex)(&amp->lock);
	value->value.integer.value[0] = amp->volume;
	return 0;
}

static int aw88461_volume_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *value)
{
	struct snd_soc_component *component = snd_kcontrol_chip(kcontrol);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);
	long volume = value->value.integer.value[0];
	int ret;

	if (volume < 0 || volume > amp->volume_limit)
		return -EINVAL;
	guard(mutex)(&amp->lock);
	if (amp->volume == volume)
		return READ_ONCE(amp->faulted) ? -EIO : 0;
	if (amp->faulted)
		return -EIO;
	amp->volume = volume;
	if (amp->powered) {
		ret = aw88461_set_volume(amp, aw88461_effective_att(amp));
		if (ret)
			return aw88461_fault(amp, ret);
	}
	return 1;
}

static const struct snd_kcontrol_new aw88461_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Playback Volume",
		.info = aw88461_volume_info,
		.get = aw88461_volume_get,
		.put = aw88461_volume_put,
	},
};

static int aw88461_event(struct snd_soc_dapm_widget *w,
			 struct snd_kcontrol *kcontrol, int event)
{
	struct snd_soc_component *component = snd_soc_dapm_to_component(w->dapm);
	struct aw88461 *amp = snd_soc_component_get_drvdata(component);

	if (event == SND_SOC_DAPM_POST_PMU) {
		/* The I2S source may not start its clocks until PCM trigger. */
		WRITE_ONCE(amp->enabled, true);
		schedule_work(&amp->start_work);
		return 0;
	}
	WRITE_ONCE(amp->enabled, false);
	cancel_work_sync(&amp->start_work);
	guard(mutex)(&amp->lock);
	return aw88461_stop(amp);
}

static void aw88461_start_work(struct work_struct *work)
{
	struct aw88461 *amp = container_of(work, struct aw88461, start_work);
	int ret;

	guard(mutex)(&amp->lock);
	ret = aw88461_active(amp) ? aw88461_start(amp) : aw88461_stop(amp);
	if (ret)
		dev_err(amp->aw_dev.dev, "amplifier power transition failed: %d\n", ret);
}

static void aw88461_cancel_work(void *data)
{
	struct aw88461 *amp = data;

	WRITE_ONCE(amp->enabled, false);
	disable_work_sync(&amp->start_work);
	WRITE_ONCE(amp->mon_running, false);
	cancel_delayed_work_sync(&amp->mon_work);
}

static const struct snd_soc_dapm_widget aw88461_widgets[] = {
	SND_SOC_DAPM_AIF_IN("AIFIN", "Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_PGA_E("Amplifier", SND_SOC_NOPM, 0, 0, NULL, 0,
			   aw88461_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route aw88461_routes[] = {
	{ "Amplifier", NULL, "AIFIN" },
	{ "OUT", NULL, "Amplifier" },
};

static const struct snd_soc_component_driver aw88461_component = {
	.controls = aw88461_controls,
	.num_controls = ARRAY_SIZE(aw88461_controls),
	.dapm_widgets = aw88461_widgets,
	.num_dapm_widgets = ARRAY_SIZE(aw88461_widgets),
	.dapm_routes = aw88461_routes,
	.num_dapm_routes = ARRAY_SIZE(aw88461_routes),
};

static void aw88461_unregister_amp(void *data)
{
	struct aw88461 *amp = data;

	mutex_lock(&aw88461_amps_lock);
	list_del(&amp->list);
	mutex_unlock(&aw88461_amps_lock);
}

static int aw88461_probe(struct i2c_client *client)
{
	struct aw88461 *amp;
	unsigned int id;
	int ret;

	amp = devm_kzalloc(&client->dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->aw_dev.dev = &client->dev;
	amp->aw_dev.i2c = client;
	amp->aw_dev.chip_id = AW88461_CHIP_ID;
	amp->aw_dev.prof_info.prof_type = AW88395_DEV_NONE_TYPE_ID;
	amp->mon_gain = AWM_GAIN_NONE;
	amp->volume_limit = 1023;
	ret = device_property_read_u32(&client->dev, "awinic,maximum-volume",
				      &amp->volume_limit);
	if ((ret && device_property_present(&client->dev, "awinic,maximum-volume")) ||
	    amp->volume_limit != 1023)
		return -EINVAL;
	amp->volume = amp->volume_limit;
	ret = device_property_read_u32(&client->dev, "awinic,audio-channel", &amp->aw_dev.channel);
	if (ret && device_property_present(&client->dev, "awinic,audio-channel"))
		return ret;
	if (amp->aw_dev.channel >= AW88461_CHANNELS)
		return -EINVAL;
	mutex_init(&amp->lock);
	INIT_WORK(&amp->start_work, aw88461_start_work);
	INIT_DELAYED_WORK(&amp->mon_work, aw88461_monitor_work);
	i2c_set_clientdata(client, amp);
	amp->aw_dev.regmap = devm_regmap_init_i2c(client, &aw88461_regmap_config);
	if (IS_ERR(amp->aw_dev.regmap))
		return PTR_ERR(amp->aw_dev.regmap);
	amp->reset = devm_reset_control_get_shared(&client->dev, NULL);
	if (IS_ERR(amp->reset))
		return dev_err_probe(&client->dev, PTR_ERR(amp->reset), "shared reset unavailable\n");
	/* The GPIO reset controller initially holds the line asserted. Only the
	 * first consumer's deassert changes it; later consumers cannot pulse it.
	 */
	usleep_range(1000, 1200);
	ret = reset_control_deassert(amp->reset);
	if (ret)
		return ret;
	amp->reset_deasserted = true;
	ret = devm_add_action_or_reset(&client->dev, aw88461_reset, amp);
	if (ret)
		return ret;
	usleep_range(2000, 2500);
	ret = regmap_read(amp->aw_dev.regmap, AW88461_ID, &id);
	if (ret)
		return ret;
	if (id != AW88461_CHIP_ID)
		return dev_err_probe(&client->dev, -ENODEV, "unexpected chip ID %#x\n", id);
	ret = aw88461_load_profile(amp);
	if (ret)
		return dev_err_probe(&client->dev, ret, "amplifier profile load failed\n");
	ret = device_create_file(&client->dev, &dev_attr_monitor_state);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&client->dev,
				       aw88461_remove_monitor_file, amp);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(&client->dev, aw88461_cancel_work, amp);
	if (ret)
		return ret;
	mutex_lock(&aw88461_amps_lock);
	list_add_tail(&amp->list, &aw88461_amps);
	mutex_unlock(&aw88461_amps_lock);
	ret = devm_add_action_or_reset(&client->dev, aw88461_unregister_amp, amp);
	if (ret)
		return ret;
	return devm_snd_soc_register_component(&client->dev, &aw88461_component,
					       &aw88461_dai, 1);
}

static void aw88461_shutdown(struct i2c_client *client)
{
	struct aw88461 *amp = i2c_get_clientdata(client);

	aw88461_cancel_work(amp);
	guard(mutex)(&amp->lock);
	aw88461_stop(amp);
	aw88461_reset(amp);
}

static const struct of_device_id aw88461_of_match[] = {
	{ .compatible = "awinic,aw88461" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw88461_of_match);

static struct i2c_driver aw88461_driver = {
	.driver = {
		.name = "aw88461",
		.of_match_table = aw88461_of_match,
		.pm = &aw88461_pm_ops,
	},
	.probe = aw88461_probe,
	.shutdown = aw88461_shutdown,
};
module_i2c_driver(aw88461_driver);

MODULE_DESCRIPTION("Awinic AW88461 I2S amplifier driver");
MODULE_LICENSE("GPL");
