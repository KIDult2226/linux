/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB522FU_SPEAKER_H
#define TB522FU_SPEAKER_H

#define SP_LANES 6
#define SP_ALL ((1U << SP_LANES) - 1)
#define SP_COLD_MS 36
/* Keep the observed ~120 ms steady cadence including timer quantization. */
#define SP_POLL_MS 116
#define SP_STEP_MS 72
#define SP_STEP 8U
/* Protected high mode target is SP_FULL (raw ACF profile att 22).
 * SP_BASE is the safe park/fallback level used before feedback health
 * qualification and after timeout/stop/fault. */
#define SP_BASE 767U
#define SP_FULL 1023U
#define SP_DEADLINE_MS 320

/* Check both sides of each I2C operation, including the last readback.
 * The age is unsigned so a jiffies wrap cannot grant another window. */
static inline bool sp_write_valid(unsigned long now, unsigned long sampled,
				  unsigned long budget, bool stopped)
{
	return !stopped && now - sampled < budget;
}

struct sp_lane {
	unsigned int re, vmax;
	int st, r0, te, t0;
};

/* Preserve the CP178 measured cold window. RE/25 is a normal estimate,
 * not proof that the transport stalled. A bad GET is never a silent frame. */
static inline int sp_validate(const struct sp_lane *p, unsigned int ch)
{
	static const unsigned int re[] = {26750, 27238, 26546, 26963, 27324, 26218};
	unsigned int tolerance = re[ch] / 20;

	if (p->re != re[ch] || p->vmax != (ch < 2 ? 0xffb4e687U : 0xffe1ff41U))
		return -EUCLEAN;
	/* Only the complete factory cold tuple is pending. A mixed tuple,
	 * invalid temperature or a transport -EAGAIN is a failure. */
	if (p->st == -4096 && p->r0 == -4096 && p->te == 25 && p->t0 == 25)
		return -EAGAIN;
	if (p->te < 0 || p->te >= 45 || p->t0 < 0 || p->t0 >= 45 ||
	    p->st <= 0 || p->r0 <= 0 ||
	    (unsigned int)p->st < p->re - tolerance || (unsigned int)p->st > p->re + tolerance ||
	    (unsigned int)p->r0 < p->re - tolerance || (unsigned int)p->r0 > p->re + tolerance)
		return -ERANGE;
	return 0;
}

/* A lane which has initialized must never return to its cold tuple.
 * Only a new lane and new PCM progress together can advance startup. */
static inline int sp_progress(unsigned int settled, unsigned int pending, bool advanced)
{
	if (settled & pending)
		return -EPIPE;
	return advanced && (settled | pending) != SP_ALL;
}

/* All times have the same unsigned clock as the watchdog. The only
 * actuator is the codec group. Its lock serializes votes with cutouts. */
struct sp_recovery {
	unsigned long parked, previous, last_step, min_step;
	unsigned int timeouts, recoveries, votes, steps;
	bool active;
};

static inline void sp_timeout(struct sp_recovery *r, unsigned long now, bool eligible)
{
	r->timeouts++;
	r->active = eligible && r->timeouts == 1;
	r->parked = r->previous = now;
	r->votes = 0;
}

/* Called only for a complete GET with advancing PCM and six checked amps.
 * A reply spanning the drop cannot qualify. Require three new frames
 * within two lease periods at base, never join votes across another gap. */
enum sp_action { SP_HOLD, SP_RAISE, SP_LOCK };
static inline enum sp_action sp_vote(struct sp_recovery *r, unsigned long sample,
				   unsigned long now, unsigned long budget,
				   unsigned long spacing)
{
	if (!r->active || now - sample >= budget ||
	    now - r->parked >= (r->steps ? 24 : 2) * budget)
		return SP_LOCK;
	if (now - sample >= now - r->previous)
		return SP_HOLD;
	if (r->votes && now - r->previous >= budget)
		return SP_LOCK;
	r->previous = sample;
	if (r->votes < 3)
		r->votes++;
	if (r->votes < 3 || (r->steps && now - r->last_step < spacing))
		return SP_HOLD;
	return SP_RAISE;
}

/* Publish a step only after all six writes AND readbacks completed. */
static inline void sp_applied(struct sp_recovery *r, unsigned long now)
{
	if (r->steps && (!r->min_step || now - r->last_step < r->min_step))
		r->min_step = now - r->last_step;
	r->last_step = now;
	r->steps++;
	if (SP_BASE + SP_STEP * r->steps == SP_FULL) {
		r->active = false;
		r->recoveries++;
	}
}

enum sp_event { SP_OPEN, SP_READY, SP_PROGRESS, SP_GOOD, SP_LOST, SP_CLOSE, SP_STILL };
struct sp_meter {
	unsigned int periods, done, peak, limited, mmap;
};
struct q6apm_graph;
void tb522fu_sp_notify(enum sp_event event, unsigned long sampled);
void tb522fu_guard_stream(struct q6apm_graph *fe, struct sp_meter *meter);
#endif
