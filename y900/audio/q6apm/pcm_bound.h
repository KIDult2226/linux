/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TB522FU_PCM_BOUND_H
#define TB522FU_PCM_BOUND_H

/* WR_SH, stereo 48 kHz S16 only. One pass over the shared input. No
 * statistics or scale decisions ever re-read a user-mappable sample. */
#define SP_BLOCK 120
#define SP_PEAK 3072
#define SP_RMS 1030
#define SP_LINEAR 6144 /* 3/32 in Q16; +3.51 dB nominal with the 256-step lift */
struct sp_filter {
	int x1[2], x2[2], y1[2], y2[2];
	int block[2 * SP_BLOCK];
	unsigned int gain;
};

/* Butterworth high-pass, 100 Hz at 48 kHz, Q28 coefficients, Q12 history.
 * The SP's own VI pilot is generated downstream, never filtered here. */
static inline int sp_hp(struct sp_filter *f, int side, int sample)
{
	int x = sample * 4096;
	long long sum = 265962279LL * (x - 2LL * f->x1[side] + f->x2[side]) +
		531901772LL * f->y1[side] - 263511889LL * f->y2[side];
	int y = (sum + (1LL << 27)) >> 28;

	f->x2[side] = f->x1[side];
	f->x1[side] = x;
	f->y2[side] = f->y1[side];
	f->y1[side] = y;
	return (y + 2048) >> 12;
}

/* Five whole 120-frame blocks cover ANY sliding 10 ms window, even
 * straddling periods/ring wrap. 5*120*1030^2 < 480*1152^2. Linked gain
 * preserves stereo, with fast attack and ~50 ms release only on overload. */
static inline void sp_bound(struct sp_filter *f, struct sp_meter *m,
			    const short *src, short *dst)
{
	unsigned long long energy[2] = {};
	unsigned int i, peak = 0, rms, cap = SP_LINEAR, actual = 0;

	for (i = 0; i < 2 * SP_BLOCK; i++) {
		int y = sp_hp(f, i & 1, READ_ONCE(src[i]));
		unsigned int mag = y < 0 ? -y : y;

		f->block[i] = y;
		energy[i & 1] += (long long)y * y;
		if (peak < mag)
			peak = mag;
	}
	rms = int_sqrt((energy[0] > energy[1] ? energy[0] : energy[1]) / SP_BLOCK) + 1;
	if (peak > 32768U)
		cap = (SP_PEAK << 16) / peak;
	if (rms * cap > (SP_RMS << 16))
		cap = (SP_RMS << 16) / rms;
	if (cap < SP_LINEAR)
		WRITE_ONCE(m->limited, m->limited + 1);
	if (f->gain < cap) {
		unsigned int next = f->gain + (SP_LINEAR - f->gain + 19) / 20;
		if (next < cap)
			cap = next;
	}
	f->gain = cap;
	for (i = 0; i < 2 * SP_BLOCK; i++) {
		int y = f->block[i] * (int)cap / 65536;
		unsigned int mag = y < 0 ? -y : y;

		dst[i] = y;
		if (actual < mag)
			actual = mag;
	}
	if (m->peak < actual)
		WRITE_ONCE(m->peak, actual);
}
#endif
