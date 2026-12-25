/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB522FU_SPEAKER_H
#define TB522FU_SPEAKER_H

#define SP_LANES 6
#define SP_ALL ((1U << SP_LANES) - 1)
#define SP_COLD_MS 36
/* Keep the observed ~120 ms steady cadence including timer quantization. */
#define SP_POLL_MS 116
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
/* SP_RX VMAX is a signed Q16.16 offset from a fixed factory base. A GET
 * returns base + offset; a write receives the offset. Board probe 2026-12-25:
 * write 0 -> base 0xffb4e687 (ch0/1) / 0xffe1ff41 (ch2..5), and every
 * nonzero write X read back as base + X modulo 2^32. See README.md. */
static inline unsigned int sp_vmax_base(unsigned int ch)
{
	return ch < 2 ? 0xffb4e687U : 0xffe1ff41U;
}

static inline unsigned int sp_vmax_expected(unsigned int ch,
					    unsigned int offset)
{
	return sp_vmax_base(ch) + offset;
}

static inline int sp_validate(const struct sp_lane *p, unsigned int ch,
			      unsigned int vmax_offset)
{
	static const unsigned int re[] = {26750, 27238, 26546, 26963, 27324, 26218};
	unsigned int tolerance = re[ch] / 20;

	if (p->re != re[ch] ||
	    p->vmax != sp_vmax_expected(ch, vmax_offset))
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

enum sp_event { SP_OPEN, SP_READY, SP_PROGRESS, SP_GOOD, SP_LOST, SP_CLOSE, SP_STILL };
struct sp_meter {
	unsigned int periods, done, peak, limited, mmap;
};
struct q6apm_graph;
void tb522fu_sp_notify(enum sp_event event, unsigned long sampled);
void tb522fu_guard_stream(struct q6apm_graph *fe, struct sp_meter *meter);
#endif
