/*
 * The integer mixer of dsound.c's direct output (the Wii's audio,
 * sdl_wii.c). One DirectSound buffer's block: its samples read where the
 * game wrote them (little-endian PCM, 8 or 16 bits, mono or stereo),
 * resampled linearly to the output's rate and added at Q15 gains into a
 * stereo int32 accumulator. Its play cursor walks as dsound.c's float mixer
 * walks it: a frame mixed at the cursor, then the cursor a step on; at the
 * end the buffer loops or stops. The work is done in runs up to the
 * buffer's end, not frame by frame. With no samples (mem NULL) only the
 * cursor walks, by the same steps. Header-only, so tests can include it.
 */
#pragma once

#include <stdint.h>

/*
 * The mix's own functions at -O2 in a file the Wii's build makes -Os for
 * MEM1's room. Elsewhere nothing.
 */
#if defined(FFXI_WII) && defined(__GNUC__) && !defined(__clang__)
#define DSM_HOT __attribute__((optimize("O2")))
#else
#define DSM_HOT
#endif

struct DsmBuf {
	/* The samples; NULL walks the cursor only. */
	const uint8_t *mem;
	/* Bytes (whole frames) and frames. */
	uint32_t size, nframes;
	/* Bytes a frame; 1 or 2 channels; 8 or 16 bits. */
	uint32_t block, chans, bits;
	/* The cursor's step an output frame, in frames, 32.32. */
	uint64_t step;
	/* Q15 gains: 32768 is 1. */
	int32_t gl, gr;
	int looping;
};

/* Q15 of a gain from 0 to 1, clamped. */
static inline int32_t dsm_q15(float g)
{
	return g <= 0.0f ? 0 :
	       g >= 1.0f ? 32768 :
			   (int32_t)(g * 32768.0f + 0.5f);
}

/* A little-endian 16-bit sample: a byte-reversed load on the Broadway. */
static inline int32_t dsm_ld16(const uint8_t *p)
{
	uint16_t v;

	__builtin_memcpy(&v, p, 2);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap16(v);
#endif
	return (int16_t)v;
}

/* A little-endian 32-bit word: a stereo 16-bit frame, left in the low half. */
static inline uint32_t dsm_ld32(const uint8_t *p)
{
	uint32_t v;

	__builtin_memcpy(&v, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	v = __builtin_bswap32(v);
#endif
	return v;
}

/* Output frames until the cursor reaches end: ceil((end - pos) / step). */
static inline uint32_t dsm_until(uint64_t pos, uint64_t end, uint64_t step)
{
	uint64_t n;

	if (pos >= end)
		return 0;
	n = (end - pos + step - 1) / step;
	return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
}

/*
 * The frames whose next frame is inside the buffer, in a loop of their own
 * for each format, so the block size is a constant. On the Broadway a
 * stereo 16-bit frame is two byte-reversed word loads and four multiplies.
 */
#define DSM_SAFE(BLK, LOADS)                                        \
	for (uint32_t i = 0; i < safe; ++i, pos += step) {          \
		const uint32_t off = (uint32_t)(pos >> 32) * (BLK); \
		const int32_t t = (int32_t)((uint32_t)pos >> 17);   \
		int32_t l0, l1, r0, r1, l, r;                       \
		LOADS;                                              \
		l = l0 + (((l1 - l0) * t) >> 15);                   \
		r = r0 + (((r1 - r0) * t) >> 15);                   \
		acc[0] += (l * gl) >> 15;                           \
		acc[1] += (r * gr) >> 15;                           \
		acc += 2;                                           \
	}

/* Two words: the frame and the next, each with its left sample low. */
#define DSM_S16S                                                              \
	do {                                                                  \
		const uint32_t a = dsm_ld32(m + off), b = dsm_ld32(m4 + off); \
		l0 = (int16_t)a;                                              \
		r0 = (int32_t)a >> 16;                                        \
		l1 = (int16_t)b;                                              \
		r1 = (int32_t)b >> 16;                                        \
	} while (0)
#define DSM_S16M                                 \
	do {                                     \
		l0 = r0 = dsm_ld16(m + off);     \
		l1 = r1 = dsm_ld16(m + off + 2); \
	} while (0)
#define DSM_U8S                                        \
	do {                                           \
		l0 = ((int32_t)m[off] - 128) << 8;     \
		r0 = ((int32_t)m[off + 1] - 128) << 8; \
		l1 = ((int32_t)m[off + 2] - 128) << 8; \
		r1 = ((int32_t)m[off + 3] - 128) << 8; \
	} while (0)
#define DSM_U8M                                             \
	do {                                                \
		l0 = r0 = ((int32_t)m[off] - 128) << 8;     \
		l1 = r1 = ((int32_t)m[off + 1] - 128) << 8; \
	} while (0)

static inline int32_t dsm_sample(const struct DsmBuf *d, const uint8_t *p,
				 int ch)
{
	p += ch < (int)d->chans ? ch * (int)(d->bits / 8) : 0;
	return d->bits == 16 ? dsm_ld16(p) : ((int32_t)p[0] - 128) << 8;
}

/*
 * One run of n frames from pos, mixed into acc; pos + (n - 1) * step is
 * before the end. The frames whose next frame is the first (looping) or
 * the last again (not) go one by one, as the float mixer does them.
 */
static inline void dsm_run(int32_t *acc, uint32_t n, const struct DsmBuf *d,
			   uint64_t pos)
{
	const uint8_t *m = d->mem, *m4 = m + 4;
	const uint64_t step = d->step;
	const int32_t gl = d->gl, gr = d->gr;
	/* Before the cursor reaches the last frame. */
	uint32_t safe =
		d->nframes > 1 ?
			dsm_until(pos, (uint64_t)(d->nframes - 1) << 32, step) :
			0;

	if (safe > n)
		safe = n;
	if (d->bits == 16 && d->chans == 2)
		DSM_SAFE(4u, DSM_S16S)
	else if (d->bits == 16)
		DSM_SAFE(2u, DSM_S16M)
	else if (d->chans == 2)
		DSM_SAFE(2u, DSM_U8S)
	else
		DSM_SAFE(1u, DSM_U8M)
	for (uint32_t i = safe; i < n; ++i, pos += step) {
		const uint32_t fr = (uint32_t)(pos >> 32);
		const uint32_t nx = fr + 1 < d->nframes ? fr + 1 :
				    d->looping		? 0 :
							  fr;
		const uint8_t *p = m + fr * d->block, *q = m + nx * d->block;
		const int32_t t = (int32_t)((uint32_t)pos >> 17);
		const int32_t l0 = dsm_sample(d, p, 0),
			      l1 = dsm_sample(d, q, 0);
		const int32_t r0 = dsm_sample(d, p, 1),
			      r1 = dsm_sample(d, q, 1);
		const int32_t l = l0 + (((l1 - l0) * t) >> 15);
		const int32_t r = r0 + (((r1 - r0) * t) >> 15);

		acc[0] += (l * gl) >> 15;
		acc[1] += (r * gr) >> 15;
		acc += 2;
	}
}

/*
 * A block of frames output frames of one playing buffer: mixed into acc
 * (2 * frames int32; skipped when d->mem or acc is NULL, or both gains are
 * 0), its cursor *pos_io walked. Returns 1 while it plays, 0 when it
 * stopped at its end (*pos_io is then 0). crossed(user, from, to, wrapped)
 * reports the bytes the cursor crossed, as the float mixer reports them;
 * stopped(user) runs when it stops, after [from, size) was crossed.
 */
static inline int dsm_block(int32_t *acc, uint32_t frames,
			    const struct DsmBuf *d, uint64_t *pos_io,
			    void (*crossed)(void *user, uint32_t from,
					    uint32_t to, int wrapped),
			    void (*stopped)(void *user), void *user)
{
	const uint64_t end = (uint64_t)d->nframes << 32, step = d->step;
	const int mix = acc && d->mem && (d->gl || d->gr);
	uint64_t pos = *pos_io;
	uint32_t start, f = 0;
	int wrapped = 0;

	if (!d->nframes || !d->step)
		return 1;
	start = (uint32_t)(pos >> 32) * d->block;
	while (f < frames) {
		uint32_t n = dsm_until(pos, end, step);

		if (n > frames - f)
			n = frames - f;
		if (mix && n)
			dsm_run(acc + 2 * f, n, d, pos);
		pos += (uint64_t)n * step;
		f += n;
		if (pos < end)
			continue;
		if (!d->looping) {
			*pos_io = 0;
			if (crossed)
				crossed(user, start, d->size, 0);
			if (stopped)
				stopped(user);
			return 0;
		}
		/* A buffer shorter than a step wraps more than once. */
		pos = pos - end < end ? pos - end : pos % end;
		wrapped = 1;
	}
	*pos_io = pos;
	if (crossed)
		crossed(user, start, (uint32_t)(pos >> 32) * d->block, wrapped);
	return 1;
}

/* The accumulator to the output's native-endian s16 samples, clamped. */
static inline void dsm_to_s16(const int32_t *acc, int16_t *out,
			      uint32_t samples)
{
	for (uint32_t i = 0; i < samples; ++i) {
		int32_t v = acc[i];

		out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
}

/*
 * Of the pages [lo, hi] of a range being unpinned, which to leave pinned.
 * Heap blocks share pages and a pin is a flag, not a count, so a range's
 * first and last page may hold another pinned range's bytes; its others
 * cannot. covered(user, page) says whether another pinned range has bytes
 * on a page. unpin(user, first, pages) runs for the run to unpin. Returns
 * the pages left pinned for the others.
 */
static inline uint32_t dsm_unpin_pages(
	uint32_t lo, uint32_t hi, int (*covered)(void *user, uint32_t page),
	void (*unpin)(void *user, uint32_t page, uint32_t pages), void *user)
{
	uint32_t kept = 0, a = lo, b = hi;

	if (hi < lo)
		return 0;
	if (covered(user, lo)) {
		++a;
		++kept;
	}
	if (hi > lo && covered(user, hi)) {
		--b;
		++kept;
	} else if (hi == lo && kept) {
		return kept;
	}
	if (a <= b && b != 0xFFFFFFFFu)
		unpin(user, a, b - a + 1);
	return kept;
}
