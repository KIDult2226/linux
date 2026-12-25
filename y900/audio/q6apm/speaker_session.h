/* SPDX-License-Identifier: GPL-2.0-only */
void tb522fu_sp_vmax(u32 ch, u32 vmax);

/* Private to q6apm.c. The only playback FE on TB522FU is MM1. All graph,
 * cache and meter lifetimes below are under q6apm_graph_lifecycle_lock.
 * Do not hold an amp lock across a DSP call; the watchdog runs separately. */
static struct {
	struct q6apm *apm;
	struct sp_meter *meter;
	struct sp_lane lanes[SP_LANES];
	u32 vmax_offset[SP_LANES];
	unsigned long last_done, sampled;
	unsigned long ready_at, last_poll, defer_until;
	unsigned int first_ms, max_gap_ms, max_get_ms, max_check_ms;
	unsigned int sequence, done, changed, settled;
	int error;
	bool inhibited, ready, gap_used;
} tb522fu_session;
static unsigned int sp_generation;

/* Monotonic across close, under the graph lock. Scheduler accounting is
 * approximate at the two ends of a work item. No audio or task IDs. */
static struct {
	u64 polls, cpu_ns, wall_ns, sleeps;
} sp_load;

static void sp_notify(enum sp_event event, unsigned long sampled)
{
	/* The codec and processor can probe in either order. A missing codec
	 * can never enable a high level, and no static dependency is added. */
	typeof(&tb522fu_sp_notify) notify = symbol_get(tb522fu_sp_notify);

	if (notify) {
		notify(event, sampled);
		symbol_put(tb522fu_sp_notify);
	}
}

static void sp_quiesce(struct q6apm *apm, unsigned int id)
{
	lockdep_assert_held(&q6apm_graph_lifecycle_lock);
	if (tb522fu_session.apm != apm || (id != AW_GRAPH && id != 0))
		return;
	cancel_delayed_work(&sp_work);
	sp_notify(SP_CLOSE, 0);
	memset(&tb522fu_session, 0, sizeof(tb522fu_session));
}

/* The later of MM1 prepare and BE start schedules a single muted preflight.
 * START holds the ALSA stream lock. Never wait for an APR port drain there.
 * Queued work holds no graph pointer; it resolves the current pair under
 * the lifetime lock. Quiesce clears the whole session on either STOP. */
static void sp_backend_started(struct q6apm *apm)
{
	lockdep_assert_held(&q6apm_graph_lifecycle_lock);
	if (tb522fu_session.apm == apm && !tb522fu_session.inhibited)
		mod_delayed_work(system_wq, &sp_work, 0);
}

void tb522fu_guard_stream(struct q6apm_graph *fe, struct sp_meter *meter)
{
	struct audioreach_graph *be;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (fe->id || !READ_ONCE(spf_ready) || !fe->ar_graph->start_count)
		return;
	sp_quiesce(fe->apm, 0);
	tb522fu_session.apm = fe->apm;
	tb522fu_session.meter = meter;
	sp_generation++;
	sp_notify(SP_OPEN, 0);
	be = idr_find(&fe->apm->graph_idr, AW_GRAPH);
	if (be && be->start_count)
		sp_backend_started(fe->apm);
}
EXPORT_SYMBOL_GPL(tb522fu_guard_stream);

/* Stock PAL monitor work publishes one signed Q16.16 VMAX offset per channel
 * through the six-channel SP_RX setParam path. Keep the same asynchronous
 * boundary: the amp monitor never waits for ADSP; pending values are delivered
 * under the q6apm graph lifetime lock after the SP preflight is ready. */
static DEFINE_SPINLOCK(tb522fu_vmax_lock);
static u32 tb522fu_vmax_value[SP_LANES];
static unsigned long tb522fu_vmax_mask;
static void tb522fu_vmax_workfn(struct work_struct *work);
static DECLARE_DELAYED_WORK(tb522fu_vmax_work, tb522fu_vmax_workfn);

void tb522fu_sp_vmax(u32 ch, u32 vmax)
{
	unsigned long flags;

	if (ch >= SP_LANES)
		return;
	spin_lock_irqsave(&tb522fu_vmax_lock, flags);
	tb522fu_vmax_value[ch] = vmax;
	tb522fu_vmax_mask |= BIT(ch);
	spin_unlock_irqrestore(&tb522fu_vmax_lock, flags);
	schedule_delayed_work(&tb522fu_vmax_work, 0);
}
EXPORT_SYMBOL_GPL(tb522fu_sp_vmax);

static void tb522fu_vmax_workfn(struct work_struct *work)
{
	u32 values[SP_LANES];
	unsigned long flags, mask, failed = 0;
	unsigned int i;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	spin_lock_irqsave(&tb522fu_vmax_lock, flags);
	mask = tb522fu_vmax_mask;
	memcpy(values, tb522fu_vmax_value, sizeof(values));
	tb522fu_vmax_mask = 0;
	spin_unlock_irqrestore(&tb522fu_vmax_lock, flags);

	if (!tb522fu_session.apm || !mask)
		return;
	if (!tb522fu_session.ready || tb522fu_session.inhibited) {
		spin_lock_irqsave(&tb522fu_vmax_lock, flags);
		for (i = 0; i < SP_LANES; i++)
			if (mask & BIT(i))
				tb522fu_vmax_value[i] = values[i];
		tb522fu_vmax_mask |= mask;
		spin_unlock_irqrestore(&tb522fu_vmax_lock, flags);
		if (!tb522fu_session.inhibited)
			schedule_delayed_work(&tb522fu_vmax_work, msecs_to_jiffies(100));
		return;
	}
	for (i = 0; i < SP_LANES; i++) {
		int rc;

		if (!(mask & BIT(i)))
			continue;
		rc = aw_write_vmax(tb522fu_session.apm, i, values[i]);
		if (rc) {
			dev_warn(tb522fu_session.apm->dev,
				 "SP VMAX ch=%u value=%#x rc=%d\n",
				 i, values[i], rc);
			failed |= BIT(i);
		} else {
			tb522fu_session.vmax_offset[i] = values[i];
		}
	}
	if (failed && !tb522fu_session.inhibited) {
		spin_lock_irqsave(&tb522fu_vmax_lock, flags);
		for (i = 0; i < SP_LANES; i++) {
			if (!(failed & BIT(i)))
				continue;
			if (!(tb522fu_vmax_mask & BIT(i)))
				tb522fu_vmax_value[i] = values[i];
			tb522fu_vmax_mask |= BIT(i);
		}
		spin_unlock_irqrestore(&tb522fu_vmax_lock, flags);
		schedule_delayed_work(&tb522fu_vmax_work,
				      msecs_to_jiffies(100));
	}
}

static void sp_poll(struct work_struct *work)
{
	struct audioreach_graph *be, *fe;
	struct audioreach_module *drc;
	struct sp_lane sample[SP_LANES];
	unsigned long start, returned, now, interval;
	unsigned int done, i;
	u64 began, cpu;
	unsigned long sleeps;
	bool advanced;
	int rc;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (!tb522fu_session.apm || tb522fu_session.inhibited || !READ_ONCE(spf_ready))
		return;
	fe = idr_find(&tb522fu_session.apm->graph_idr, 0);
	be = idr_find(&tb522fu_session.apm->graph_idr, AW_GRAPH);
	if (!fe || !be || !fe->start_count || !be->start_count)
		return;
	drc = __q6apm_find_module_by_mid(tb522fu_session.apm, be->info, MODULE_ID_IIR_MBDRC);
	if (!tb522fu_session.ready) {
		rc = drc ? aw_start(tb522fu_session.apm, drc->instance_id) : -ENOLINK;
		if (rc || !READ_ONCE(spf_ready)) {
			rc = rc ?: -ENOLINK;
			dev_warn(tb522fu_session.apm->dev, "speaker preflight failed: %d\n", rc);
			goto lost;
		}
		tb522fu_session.ready = true;
		sp_notify(SP_READY, 0);
		tb522fu_session.ready_at = jiffies;
		schedule_delayed_work(&sp_work, msecs_to_jiffies(SP_COLD_MS));
		return;
	}
	start = jiffies;
	if (tb522fu_session.defer_until) {
		if (time_before(start, tb522fu_session.defer_until)) {
			schedule_delayed_work(&sp_work, tb522fu_session.defer_until - start);
			return;
		}
		tb522fu_session.defer_until = 0;
	}
	done = READ_ONCE(tb522fu_session.meter->done);
	if (!READ_ONCE(tb522fu_session.meter->periods) || !done) {
		if (!tb522fu_session.sequence)
			goto again;
		rc = -ENOLINK;
		goto lost;
	}
	/* A pilot without progressing PCM is not a playback client. Even the
	 * largest 64 KiB S16 period completes within 342 ms at 48 kHz. */
	if (tb522fu_session.last_poll) {
		unsigned int gap = jiffies_to_msecs(start - tb522fu_session.last_poll);
		tb522fu_session.max_gap_ms = max(tb522fu_session.max_gap_ms, gap);
		if (gap >= SP_DEADLINE_MS / 2)
			dev_info(tb522fu_session.apm->dev, "SP generation=%u seq=%u settled=%#x gap_ms=%u done=%u/%u\n",
				 sp_generation, tb522fu_session.sequence, tb522fu_session.settled,
				 gap, tb522fu_session.done, done);
	}
	tb522fu_session.last_poll = start;
	advanced = tb522fu_session.done != done;
	if (advanced) {
		tb522fu_session.done = done;
		tb522fu_session.last_done = start;
	} else if (time_after_eq(start, tb522fu_session.last_done + msecs_to_jiffies(500))) {
		rc = -EPIPE;
		goto lost;
	}
	began = ktime_get_ns();
	cpu = READ_ONCE(current->se.sum_exec_runtime);
	sleeps = READ_ONCE(current->nvcsw);
	rc = aw_snapshot(tb522fu_session.apm, sample, drc ? drc->instance_id : 0,
			 tb522fu_session.vmax_offset);
	returned = jiffies;
	tb522fu_session.max_get_ms = max(tb522fu_session.max_get_ms, jiffies_to_msecs(returned - start));
	if (rc < 0)
		goto lost;
	if (!READ_ONCE(spf_ready) || time_after_eq(jiffies, start + msecs_to_jiffies(SP_DEADLINE_MS))) {
		rc = -ETIMEDOUT;
		goto lost;
	}
	if (rc) {
		unsigned int pending = rc;

		rc = sp_progress(tb522fu_session.settled, pending, advanced);
		if (rc < 0)
			goto lost;
		tb522fu_session.error = -EAGAIN;
		tb522fu_session.settled = SP_ALL ^ pending;
		if (rc)
			sp_notify(SP_PROGRESS, start);
		goto checked;
	}
	tb522fu_session.settled = SP_ALL;
	tb522fu_session.error = 0;
	if (!tb522fu_session.sequence)
		tb522fu_session.first_ms = jiffies_to_msecs(returned - tb522fu_session.ready_at);
	tb522fu_session.sampled = start;
	tb522fu_session.changed = 0;
	for (i = 0; i < SP_LANES; i++)
		if (sample[i].st != (int)sample[i].re || sample[i].te != 25)
			tb522fu_session.changed |= BIT(i);
	memcpy(tb522fu_session.lanes, sample, sizeof(sample));
	tb522fu_session.sequence++;
	sp_notify(advanced ? SP_GOOD : SP_STILL, start);
checked:
	tb522fu_session.max_check_ms = max(tb522fu_session.max_check_ms, jiffies_to_msecs(jiffies - returned));
	sp_load.polls++;
	sp_load.cpu_ns += READ_ONCE(current->se.sum_exec_runtime) - cpu;
	sp_load.wall_ns += ktime_get_ns() - began;
	sp_load.sleeps += READ_ONCE(current->nvcsw) - sleeps;
again:
	/* Measure the period from the GET start, not from the end of six
	 * sleeping health checks. Never accumulate a catch-up backlog. */
	interval = msecs_to_jiffies(tb522fu_session.sequence ? SP_POLL_MS : SP_COLD_MS);
	now = jiffies;
	schedule_delayed_work(&sp_work, now - start < interval ? interval - (now - start) : 1);
	return;
lost:
	tb522fu_session.error = rc;
	tb522fu_session.inhibited = true;
	sp_notify(SP_LOST, 0);
}

static ssize_t aw_feedback_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	unsigned int i, age;
	int off;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (!tb522fu_session.apm || tb522fu_session.apm != dev_get_drvdata(dev))
		return sysfs_emit(buf, "idle\n");
	age = tb522fu_session.sequence ? jiffies_to_msecs(jiffies - tb522fu_session.sampled) : 0;
	off = sysfs_emit(buf, "generation=%u seq=%u age_ms=%u errno=%d inhibit=%u periods=%u done=%u mmap=%u peak=%u limited=%u changed=%#x settled=%#x first_ms=%u gap_max_ms=%u get_max_ms=%u check_max_ms=%u gap_used=%u\n",
		sp_generation, tb522fu_session.sequence, age, tb522fu_session.error, tb522fu_session.inhibited,
		READ_ONCE(tb522fu_session.meter->periods), READ_ONCE(tb522fu_session.meter->done), tb522fu_session.meter->mmap,
		READ_ONCE(tb522fu_session.meter->peak), READ_ONCE(tb522fu_session.meter->limited),
		tb522fu_session.changed, tb522fu_session.settled, tb522fu_session.first_ms,
		tb522fu_session.max_gap_ms, tb522fu_session.max_get_ms, tb522fu_session.max_check_ms,
		tb522fu_session.gap_used);
	if (!tb522fu_session.sequence || tb522fu_session.error ||
	    tb522fu_session.inhibited || age >= SP_DEADLINE_MS)
		return off;
	/* Every field in this invariant line was checked by aw_snapshot(). */
	off += sysfs_emit_at(buf, off, "tx=1 rx=1 mbdrc=1 mask=0x6 xover=600,1200,2400,4000\n");
	for (i = 0; i < SP_LANES; i++) {
		struct sp_lane *v = &tb522fu_session.lanes[i];
		off += sysfs_emit_at(buf, off, "ch=%u re=%u st=%d r0=%d te=%d t0=%d vmax=%#x\n",
			i, v->re, v->st, v->r0, v->te, v->t0, v->vmax);
	}
	return off;
}

/* Neither command writes gain or generates a vote. '1' remains irreversible.
 * 'gap' defers one real poll only on an established, entirely silent stream. */
static ssize_t aw_inhibit_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (!sysfs_streq(buf, "1") && !sysfs_streq(buf, "gap"))
		return -EINVAL;
	if (!tb522fu_session.apm || tb522fu_session.apm != dev_get_drvdata(dev))
		return -ENODEV;
	if (sysfs_streq(buf, "gap")) {
		if (tb522fu_session.inhibited || tb522fu_session.gap_used ||
		    tb522fu_session.sequence < 5 || tb522fu_session.error ||
		    tb522fu_session.settled != SP_ALL || READ_ONCE(tb522fu_session.meter->peak) ||
		    READ_ONCE(tb522fu_session.meter->limited) ||
		    jiffies - tb522fu_session.sampled >= msecs_to_jiffies(SP_POLL_MS))
			return -EPERM;
		tb522fu_session.gap_used = true;
		tb522fu_session.defer_until = tb522fu_session.sampled + msecs_to_jiffies(420);
		return count;
	}
	tb522fu_session.inhibited = true;
	cancel_delayed_work(&sp_work);
	return count;
}

static ssize_t aw_load_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	guard(mutex)(&q6apm_graph_lifecycle_lock);
	return sysfs_emit(buf, "polls=%llu cpu_ns=%llu wall_ns=%llu sleeps=%llu\n",
			  sp_load.polls, sp_load.cpu_ns, sp_load.wall_ns, sp_load.sleeps);
}

/* Root-only diagnostic used to verify the exact stock PAL VMAX lane against
 * the live SP_RX graph. It does not affect the default audio path. */
static u32 vmax_probe_read[SP_LANES];
static u32 vmax_probe_written[SP_LANES];
static int vmax_probe_rc;
static bool vmax_probe_have_read;

static ssize_t aw_vmax_probe_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	unsigned int i;
	int off = 0;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (!tb522fu_session.apm || tb522fu_session.apm != dev_get_drvdata(dev))
		return sysfs_emit(buf, "idle\n");
	off += sysfs_emit_at(buf, off, "ready=%u inhibit=%u rc=%d\n",
			     tb522fu_session.ready, tb522fu_session.inhibited,
			     vmax_probe_rc);
	for (i = 0; i < SP_LANES; i++)
		off += sysfs_emit_at(buf, off,
			"ch=%u read=%s%#x written=%#x\n", i,
			vmax_probe_have_read ? "" : "none ",
			vmax_probe_read[i], vmax_probe_written[i]);
	return off;
}

static ssize_t aw_vmax_probe_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	unsigned int ch;
	u32 value;
	int rc = 0;

	guard(mutex)(&q6apm_graph_lifecycle_lock);
	if (!tb522fu_session.apm || tb522fu_session.apm != dev_get_drvdata(dev))
		return -ENODEV;
	if (!tb522fu_session.ready)
		return -EAGAIN;
	if (sysfs_streq(buf, "read")) {
		for (ch = 0; ch < SP_LANES; ch++) {
			rc = aw_read_vmax(tb522fu_session.apm, ch,
					  &vmax_probe_read[ch]);
			if (rc)
				break;
		}
		vmax_probe_have_read = !rc;
	} else if (sscanf(buf, "read %u", &ch) == 1) {
		if (ch >= SP_LANES)
			return -EINVAL;
		rc = aw_read_vmax(tb522fu_session.apm, ch,
				  &vmax_probe_read[ch]);
		vmax_probe_have_read = !rc;
	} else if (sscanf(buf, "write %u %x", &ch, &value) == 2) {
		if (ch >= SP_LANES)
			return -EINVAL;
		rc = aw_write_vmax(tb522fu_session.apm, ch, value);
		vmax_probe_written[ch] = value;
		if (!rc) {
			tb522fu_session.vmax_offset[ch] = value;
			rc = aw_read_vmax(tb522fu_session.apm, ch,
					  &vmax_probe_read[ch]);
			if (!rc && vmax_probe_read[ch] !=
				   sp_vmax_expected(ch, value)) {
				dev_warn(dev,
					 "SP VMAX ch=%u expected=%#x read=%#x\n",
					 ch, sp_vmax_expected(ch, value),
					 vmax_probe_read[ch]);
				rc = -EIO;
			}
		}
		if (!rc)
			vmax_probe_have_read = true;
		dev_info(dev, "SP VMAX probe write ch=%u value=%#x read=%#x rc=%d\n",
			 ch, value, vmax_probe_read[ch], rc);
	} else {
		return -EINVAL;
	}
	vmax_probe_rc = rc;
	return rc ? rc : count;
}

static DEVICE_ATTR(aw_load, 0400, aw_load_show, NULL);
static DEVICE_ATTR(aw_feedback, 0400, aw_feedback_show, NULL);
static DEVICE_ATTR(aw_inhibit, 0200, NULL, aw_inhibit_store);
static DEVICE_ATTR(aw_vmax_probe, 0600, aw_vmax_probe_show, aw_vmax_probe_store);
static struct attribute *aw_attrs[] = {
	&dev_attr_aw_feedback.attr, &dev_attr_aw_inhibit.attr,
	&dev_attr_aw_load.attr, &dev_attr_aw_vmax_probe.attr, NULL
};
ATTRIBUTE_GROUPS(aw);
