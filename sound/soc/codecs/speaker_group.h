/* SPDX-License-Identifier: GPL-2.0-only */
/* TB522FU: single six-chip group. Lock order is graph -> group -> ONE amp.
 * The deadline worker never calls into q6apm and never takes its mutex. */
#include "speaker.h"
static DEFINE_MUTEX(group_lock);
static struct aw88461 *members[SP_LANES];
static unsigned long good_until;
static int restored_ms = -1;
static bool paired, link_ready;
static bool boost;
static struct sp_recovery recovery;
static unsigned int renewals, drop_ms, drop_good, max_health_ms;
static unsigned int entry_id, entry_ms, entry_level, muted_mask;
static atomic_long_t trigger_time = ATOMIC_LONG_INIT(0);
static const char *cutout;
static atomic_t stopped = ATOMIC_INIT(0);
static void aw_deadline(struct work_struct *w);
static DECLARE_DELAYED_WORK(deadline_work, aw_deadline);

static unsigned int aw_level(void)
{
	if (!boost)
		return SP_BASE;
	return recovery.active ? SP_BASE + recovery.steps * SP_STEP : SP_FULL;
}

/* ALSA request is 0..1023; actual output is parked at 767 unless the
 * six-amp group lease is active. */
static unsigned int aw_base_level(struct aw88461 *a)
{
	return min_t(unsigned int, a->volume, SP_BASE);
}

static const char *aw_reason(void)
{
	if (cutout)
		return cutout;
	if (recovery.active)
		return boost ? "ramp" : "timeout";
	return "none";
}

static int aw_checked_volume(struct aw88461 *amp, unsigned int level)
{
	unsigned int raw, att = aw88461_effective_att_for(amp, level);
	int rc = aw88461_set_volume(amp, att);

	if (!rc)
		rc = regmap_read(amp->aw_dev.regmap, AW88461_SYSCTRL2, &raw);
	if (rc || raw != (0xc000 | att))
		return -EIO;
	return 0;
}

/* Never report a successfully parked group after a partial bus transaction.
 * Hard mute all channels first, including any whose write may have landed.
 * A failed restore leaves all chips off until reprobe. */
static void aw_hard_stop(void)
{
	unsigned int i;

	boost = recovery.active = false;
	cancel_delayed_work(&deadline_work);
	for (i = 0; i < SP_LANES; i++) {
		struct aw88461 *a = members[i];
		if (!a)
			continue;
		guard(mutex)(&a->lock);
		regmap_update_bits(a->aw_dev.regmap, AW88461_SYSCTRL,
				   AW88461_HMUTE, AW88461_HMUTE);
	}
	for (i = 0; i < SP_LANES; i++) {
		struct aw88461 *a = members[i];
		if (!a)
			continue;
		guard(mutex)(&a->lock);
		WRITE_ONCE(a->mon_running, false);
		aw88461_fault(a, -EIO);
	}
	cutout = "bus";
	pr_err("TB522FU: speaker group powered down after bus/readback failure\n");
}

static bool aw_park_locked(void)
{
	unsigned int i;
	bool complete = true;

	lockdep_assert_held(&group_lock);
	boost = false;
	cancel_delayed_work(&deadline_work);
	for (i = 0; i < SP_LANES; i++) {
		struct aw88461 *a = members[i];
		int rc;

		if (!a) {
			complete = false;
			continue;
		}
		mutex_lock(&a->lock);
		if (!a->powered || a->volume != SP_FULL)
			complete = false;
		rc = a->powered ? aw_checked_volume(a, aw_base_level(a)) : 0;
		mutex_unlock(&a->lock);
		if (rc) {
			aw_hard_stop();
			return false;
		}
	}
	/* The deadline starts demotion; bus writes/readbacks take extra time. */
	restored_ms = jiffies_to_msecs(jiffies - (good_until - msecs_to_jiffies(SP_DEADLINE_MS)));
	return complete;
}

/* All other exits are terminal for this prepare, even when the gain
 * was already low waiting for qualification. */
static void aw_drop_locked(const char *why, bool bus_error)
{
	lockdep_assert_held(&group_lock);
	if (paired && !cutout)
		cutout = why;
	if (bus_error && (boost || recovery.active)) {
		aw_hard_stop();
		return;
	}
	recovery.active = false;
	if (boost)
		aw_park_locked();
}

static void aw_monitor_cut_workfn(struct work_struct *w)
{
	guard(mutex)(&group_lock);
	aw_drop_locked("monitor", false);
}

static DECLARE_WORK(monitor_cut_work, aw_monitor_cut_workfn);

static void aw_monitor_bypass_high(void)
{
	schedule_work(&monitor_cut_work);
}

static void aw_timeout_locked(const char *where)
{
	bool parked;

	lockdep_assert_held(&group_lock);
	drop_ms = jiffies_to_msecs(jiffies - atomic_long_read(&trigger_time));
	drop_good = renewals;
	parked = aw_park_locked();
	sp_timeout(&recovery, jiffies, parked && paired && link_ready && !cutout &&
		   entry_level == SP_FULL && !atomic_read(&stopped));
	if (!recovery.active && !cutout)
		cutout = "timeout";
	pr_info("TB522FU: speaker entry=%u expiry=%s at_ms=%u good=%u health_max_ms=%u parked_ms=%d retry=%u\n",
		entry_id, where, drop_ms, drop_good, max_health_ms, restored_ms, recovery.active);
}

static void aw_cut(const char *why)
{
	guard(mutex)(&group_lock);
	aw_drop_locked(why, false);
}

static void aw_deadline(struct work_struct *w)
{
	guard(mutex)(&group_lock);
	unsigned long now = jiffies;

	if (!boost)
		return;
	if (time_after_eq(now, good_until))
		aw_timeout_locked("worker");
	else
		mod_delayed_work(system_highpri_wq, &deadline_work, good_until - now);
}

static bool aw_normal(struct aw88461 *a)
{
	return a->mon_last_valid && !a->mon_failed && !a->mon_errors && a->mon_cfg.valid &&
	       a->ipeak_ceiling_valid &&
	       (a->mon_gain == AWM_GAIN_NONE || a->mon_gain == 0) &&
	       !a->mon_last.gain && !a->mon_last.vmax &&
	       a->mon_last.ipeak == (a->aw_dev.channel < 2 ? 0x2000 : 0x8000) &&
	       a->volume_limit == SP_FULL && a->volume == SP_FULL &&
	       a->profile_volume == 22 && !continuous_iv_mask;
}

static bool aw_in_range(unsigned int t, unsigned int v)
{
	int temp = awm_temp_from_reg(t), mv = awm_vbat_from_reg(v);

	return temp >= 6 && temp < 45 && mv >= 4000 && mv <= 5000;
}

static int aw_health(struct aw88461 *a)
{
	struct regmap *map = a->aw_dev.regmap;
	unsigned int st, ctl, raw, t, v;
	bool running;

	guard(mutex)(&a->lock);
	if (boost && time_after_eq(jiffies, good_until))
		return -ETIMEDOUT;
	running = READ_ONCE(a->running);
	if (!running || atomic_read(&stopped))
		return -ECANCELED;
	if (!a->powered || !READ_ONCE(a->enabled) ||
	    !READ_ONCE(a->mon_running) || !a->mon_last_valid)
		return -EAGAIN;
	if (a->faulted || !aw_normal(a) ||
	    time_after_eq(jiffies, a->mon_last_jiffies + msecs_to_jiffies(3600)))
		return -EPERM;
	if (regmap_read(map, AW88461_SYSST, &st) || regmap_read(map, AW88461_SYSCTRL, &ctl) ||
	    regmap_read(map, AW88461_SYSCTRL2, &raw) || regmap_read(map, AW88461_TEMP, &t) ||
	    regmap_read(map, AW88461_VBAT, &v))
		return -EIO;
	if ((st & AW88461_FAULTS) || ctl != 0x7250 ||
	    !awm_can_update(st, ctl, a->powered, running) ||
	    raw != (0xc000U | aw88461_effective_att_for(a, aw_level())))
		return -EUCLEAN;
	return aw_in_range(t, v) ? 0 : -ERANGE;
}

/* Each worker samples only its own chip. Both hardware mutes are still
 * asserted. This is the first ACF sample, not a synthetic monitor result. */
static int aw_prepare_muted(struct aw88461 *a)
{
	struct regmap *map = a->aw_dev.regmap;
	unsigned int t, v, ctl;

	lockdep_assert_held(&a->lock);
	if (regmap_read(map, AW88461_SYSCTRL, &ctl) || ctl != 0xf350 ||
	    regmap_read(map, AW88461_TEMP, &t) || regmap_read(map, AW88461_VBAT, &v))
		return -EIO;
	a->muted_ready = true;
	a->mon_last_valid = false;
	if (!aw88461_monitor_enable || !a->mon_cfg.valid ||
	    !a->mon_cfg.monitor_switch || a->mon_failed)
		return 0;
	awm_state_reset(&a->mon_state);
	if (awm_step(&a->mon_cfg, &a->mon_state, awm_temp_from_reg(t),
		     awm_vbat_from_reg(v), &a->mon_last))
		return -EIO;
	a->mon_last_valid = a->mon_last.valid;
	a->mon_last_temp_raw = t;
	a->mon_last_vbat_raw = v;
	a->mon_last_jiffies = jiffies;
	a->mon_samples++;
	a->mon_errors = 0;
	if (a->mon_last.valid && a->mon_last.gain != AWM_GAIN_NONE &&
	    a->mon_last.gain <= 1023)
		a->mon_gain = a->mon_last.gain;
	return 0;
}

static bool aw88461_active(struct aw88461 *amp);
static void aw88461_monitor_start(struct aw88461 *amp);

/* Only a fresh, muted group can enter directly at full gain. A live
 * stream can rise only through individually verified recovery steps. */
static void aw_commit_locked(void)
{
	unsigned long start, now, budget = msecs_to_jiffies(SP_DEADLINE_MS);
	unsigned int i;
	int rc;

	lockdep_assert_held(&group_lock);
	if (muted_mask != SP_ALL || (paired && !link_ready && !cutout))
		return;
	for (i = 0; i < SP_LANES; i++) {
		struct aw88461 *a = members[i];

		if (!a)
			return;
		guard(mutex)(&a->lock);
		if (!a->powered || !a->muted_ready || a->faulted || !aw88461_active(a))
			return;
		if (!aw_normal(a) || !aw_in_range(a->mon_last_temp_raw, a->mon_last_vbat_raw))
			cutout = cutout ?: "health";
	}
	start = atomic_long_read(&trigger_time);
	now = jiffies;
	if (!sp_write_valid(now, start, budget, atomic_read(&stopped)))
		cutout = cutout ?: "interrupted";
	boost = paired && link_ready && !cutout && !entry_level && !recovery.active;
	if (boost) {
		good_until = start + budget;
		mod_delayed_work(system_highpri_wq, &deadline_work, good_until - now);
	}
	/* Commit all six readbacks before the first unmute. The deadline is
	 * armed before any write, independent of the sleeping graph worker. */
	for (i = 0; i < 2 * SP_LANES; i++) {
		struct aw88461 *a = members[i % SP_LANES];
		struct regmap *map = a->aw_dev.regmap;
		unsigned int ctl;

		mutex_lock(&a->lock);
		if (!a->powered || !aw88461_active(a) ||
		    (boost && !sp_write_valid(jiffies, start, budget, atomic_read(&stopped)))) {
			mutex_unlock(&a->lock);
			aw_drop_locked("interrupted", false);
			return;
		}
		if (i < SP_LANES) {
			rc = aw_checked_volume(a, boost ? SP_FULL : aw_base_level(a));
		} else {
			rc = regmap_update_bits(map, AW88461_SYSCTRL,
						AW88461_HMUTE | AW88461_ULS_HMUTE, 0);
			if (!rc)
				rc = regmap_read(map, AW88461_SYSCTRL, &ctl);
			if (!rc && ctl != 0x7250)
				rc = -EIO;
			if (!rc) {
				a->muted_ready = false;
				aw88461_monitor_start(a);
			}
		}
		mutex_unlock(&a->lock);
		if (rc) {
			/* Includes a failed base-level write before the first unmute. */
			aw_hard_stop();
			return;
		}
		if (boost && !sp_write_valid(jiffies, start, budget, atomic_read(&stopped))) {
			aw_drop_locked("interrupted", false);
			return;
		}
	}
	muted_mask = 0;
	entry_level = boost ? 1023 : 0;
	entry_ms = jiffies_to_msecs(jiffies - start);
}

static void aw_join(struct aw88461 *amp)
{
	guard(mutex)(&group_lock);
	if (!amp->muted_ready || !aw88461_active(amp))
		return;
	muted_mask |= BIT(amp->aw_dev.channel);
	aw_commit_locked();
}

/* The group lease is armed before the first write. If STOP races a write,
 * park even the channels whose new readbacks have not yet been published. */
static void aw_step_locked(unsigned long sampled)
{
	unsigned int i, next = SP_BASE + (recovery.steps + 1) * SP_STEP;
	unsigned long budget = msecs_to_jiffies(SP_DEADLINE_MS);

	for (i = 0; i < SP_LANES; i++) {
		struct aw88461 *a = members[i];
		int rc;

		mutex_lock(&a->lock);
		if (!aw88461_active(a) || !a->powered || a->faulted ||
		    !READ_ONCE(a->mon_running) || !aw_normal(a) ||
		    !sp_write_valid(jiffies, sampled, budget, atomic_read(&stopped))) {
			mutex_unlock(&a->lock);
			aw_drop_locked("interrupted", false);
			return;
		}
		rc = aw_checked_volume(a, next);
		mutex_unlock(&a->lock);
		if (rc || !sp_write_valid(jiffies, sampled, budget, atomic_read(&stopped))) {
			aw_drop_locked("interrupted", rc != 0);
			return;
		}
	}
	sp_applied(&recovery, jiffies);
}

void tb522fu_sp_notify(enum sp_event event, unsigned long sampled)
{
	unsigned int i;
	unsigned long now, checking, budget = msecs_to_jiffies(SP_DEADLINE_MS);
	enum sp_action action = SP_HOLD;
	int rc;

	guard(mutex)(&group_lock);
	if (event == SP_OPEN || event == SP_CLOSE) {
		aw_drop_locked("close", false);
		paired = event == SP_OPEN;
		link_ready = false;
		if (paired) {
			cutout = NULL;
			restored_ms = -1;
			recovery = (struct sp_recovery){};
			renewals = drop_ms = drop_good = max_health_ms = 0;
			atomic_long_set(&trigger_time, 0);
			muted_mask = entry_level = entry_ms = 0;
			entry_id++;
			atomic_set(&stopped, 0);
		}
		return;
	}
	if (!paired || cutout)
		return;
	if (event == SP_READY) {
		link_ready = true;
		aw_commit_locked();
		return;
	}
	if (event == SP_LOST || atomic_read(&stopped)) {
		aw_drop_locked(event == SP_LOST ? "feedback" : "stop", false);
		if (!link_ready && !atomic_read(&stopped))
			aw_commit_locked();
		return;
	}
	if (!boost && !recovery.active)
		return;
	if (boost && time_after_eq(jiffies, good_until)) {
		aw_timeout_locked("reply");
		return;
	}
	if (event == SP_STILL) {
		if (recovery.active && !boost)
			recovery.votes = 0;
		return;
	}
	if (event != SP_GOOD && event != SP_PROGRESS) {
		aw_drop_locked("feedback", false);
		return;
	}
	/* No prefill, duplicate, or in-flight feedback across a demotion. */
	if (!time_after(sampled, boost ? good_until - budget : recovery.parked))
		return;
	if (event == SP_PROGRESS && (recovery.active || recovery.timeouts ||
	    !sp_write_valid(sampled, atomic_long_read(&trigger_time), budget, false)))
		return;
	checking = jiffies;
	for (i = 0; i < SP_LANES; i++) {
		rc = members[i] ? aw_health(members[i]) : -ENODEV;
		if (!rc)
			continue;
		max_health_ms = max(max_health_ms, jiffies_to_msecs(jiffies - checking));
		if (rc == -ETIMEDOUT)
			aw_timeout_locked("health");
		else
			aw_drop_locked(rc == -ECANCELED ? "stop" : "health", rc == -EIO);
		return;
	}
	now = jiffies;
	max_health_ms = max(max_health_ms, jiffies_to_msecs(now - checking));
	if (atomic_read(&stopped)) {
		aw_drop_locked("stop", false);
		return;
	}
	if (boost && time_after_eq(now, good_until)) {
		aw_timeout_locked("checked");
		return;
	}
	if (!sp_write_valid(now, sampled, budget, false)) {
		aw_drop_locked("stale", false);
		return;
	}
	if (event == SP_GOOD)
		renewals++;
	if (recovery.active) {
		action = sp_vote(&recovery, sampled, now, budget, msecs_to_jiffies(SP_STEP_MS) + 1);
		if (action == SP_LOCK) {
			aw_drop_locked("expired", false);
			return;
		}
		if (!boost && action != SP_RAISE)
			return;
		boost = true;
	}
	good_until = sampled + budget;
	mod_delayed_work(system_highpri_wq, &deadline_work, good_until - now);
	if (action == SP_RAISE)
		aw_step_locked(sampled);
}
EXPORT_SYMBOL_GPL(tb522fu_sp_notify);

static int aw_entry_stats(char *buf, int off)
{
	return off + sysfs_emit_at(buf, off,
		" level=%u timeouts=%u recoveries=%u votes=%u steps=%u min_step_ms=%u drop_ms=%u drop_good=%u health_max_ms=%u\n",
		aw_level(), recovery.timeouts, recovery.recoveries, recovery.votes, recovery.steps,
		jiffies_to_msecs(recovery.min_step), drop_ms, drop_good, max_health_ms);
}

static ssize_t speaker_guard_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct aw88461 *a = dev_get_drvdata(dev);
	unsigned int raw, t, v;
	int len;
	guard(mutex)(&group_lock);
	mutex_lock(&a->lock);
	if (!a->powered) {
		mutex_unlock(&a->lock);
		return sysfs_emit(buf, "off\n");
	}
	if (regmap_read(a->aw_dev.regmap, AW88461_SYSCTRL2, &raw) ||
	    regmap_read(a->aw_dev.regmap, AW88461_TEMP, &t) ||
	    regmap_read(a->aw_dev.regmap, AW88461_VBAT, &v)) {
		mutex_unlock(&a->lock);
		aw_drop_locked("readback", true);
		return -EIO;
	}
	mutex_unlock(&a->lock);
	len = sysfs_emit(buf, "ch=%u paired=%u high=%u raw=%#x reason=%s temp=%d mv=%d restored_ms=%d",
			 a->aw_dev.channel, paired, aw_level() == SP_FULL, raw, aw_reason(),
			 awm_temp_from_reg(t), awm_vbat_from_reg(v), restored_ms);
	len += sysfs_emit_at(buf, len, " entry=%u entry_level=%u entry_ms=%u",
			     entry_id, entry_level, entry_ms);
	return aw_entry_stats(buf, len);
}
static DEVICE_ATTR_RO(speaker_guard);

static ssize_t speaker_entry_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int len;
	guard(mutex)(&group_lock);
	len = sysfs_emit(buf, "entry=%u entry_level=%u entry_ms=%u reason=%s restored_ms=%d",
			 entry_id, entry_level, entry_ms, aw_reason(), restored_ms);
	return aw_entry_stats(buf, len);
}
static DEVICE_ATTR_RO(speaker_entry);

static void aw_leave(struct aw88461 *a)
{
	mutex_lock(&group_lock);
	aw_drop_locked("remove", false);
	if (members[a->aw_dev.channel] == a)
		members[a->aw_dev.channel] = NULL;
	mutex_unlock(&group_lock);
	cancel_delayed_work_sync(&deadline_work);
}
