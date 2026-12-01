/*
 * The Wii's audio without the game: dsound.c's direct output and
 * sdl_wii.c's mix, on the host.
 *
 * Part 1: the integer mixer (dsound_mix.h) against dsound.c's float mixer's
 * arithmetic, written out again below. Random buffers of every format, sizes
 * down to one frame, rates from 8 to 96 kHz, output at 32 and 48 kHz, gains,
 * start cursors and block lengths. The cursors and the notifications'
 * crossings must match exactly and the samples within 4 steps of 16 bits.
 * The walk alone (no samples) must give the same cursors and crossings.
 * Also the pages a buffer's unpin leaves to the others.
 *
 * Part 2: dsound.c through its COM thunks with sdl_wii.c's direct output,
 * the test rendering the blocks (FFXI_WII_AUDIO_PACED=0, xi_audio_render).
 * Wrapped: xi_audio_pin (a pin that fails), SDL_TryLockMutex (g_mix busy)
 * and k_event_try_set (the objects' lock busy). Checked: a looping buffer
 * heard as the core says, its notifications set as its cursor crosses them;
 * a buffer whose pin fails silent while its cursor walks; a block whose
 * g_mix is busy silent and owed; a notification whose lock is busy set
 * later; pins let go by the pump; a bound stream mixed in.
 * FFXI_WII_AUDIO=0: no direct output, the output dropped, the game's sound
 * left as wii.reg has it.
 *
 * Built on Linux (GNU ld's --wrap) with -DXI_WII_HOST_TEST, linked with the
 * portable runtime, user32.c, input.c, dsound.c, memsites.c and
 * platforms/wii/sdl_wii.c, with --wrap for the four functions above.
 *
 * usage: wii_audio_test                exit status 0 when every check passes
 *        wii_audio_test --live         sdl_wii.c's threads, the game stalled
 *        wii_audio_test --bench-run n  n blocks of 10 ms at 32 kHz of 8
 *                                      playing buffers, timed
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "dsound.h"
#include "ai_ring.h"
#include "dsound_mix.h"
#include "gthread.h"
#include "gwin.h"
#include "kobj.h"
#include "plat.h"
#include "runtime.h"
#include "thunk.h"
#include "wii_audio_test.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

/* no translation in this test */
const RtEntry rt_table[1];
const unsigned int rt_table_count;
const unsigned char rt_table_patch[1];
const uint32_t rt_image_base = 0x10000000u, rt_image_timestamp, rt_image_size,
	       rt_image_text_rva, rt_image_text_size, rt_image_packed_rva,
	       rt_image_packed_len, rt_image_oep, rt_image_reloc_rva;

/* (the translation's table has it) */
int rt_rdata_check(void)
{
	return 1;
}
/* (a back end's: user32.c's window) */
uint64_t gfx_window_flags(void)
{
	return 0;
}

static int g_fails, g_checks;
#define CHECK(cond, ...)                                                    \
	do {                                                                \
		g_checks++;                                                 \
		if (!(cond)) {                                              \
			if (g_fails < 40) {                                 \
				printf("FAIL %s:%d: ", __FILE__, __LINE__); \
				printf(__VA_ARGS__);                        \
				printf("\n");                               \
			}                                                   \
			g_fails++;                                          \
		}                                                           \
	} while (0)

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng >> 16);
}

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* --- part 1: the core against the float mixer --- */
struct Cross {
	uint32_t from, to;
	int wrapped, stopped;
};
struct Log {
	struct Cross c[16];
	int n;
};
static void log_crossed(void *u, uint32_t from, uint32_t to, int wrapped)
{
	struct Log *l = (struct Log *)u;

	if (l->n < 16)
		l->c[l->n++] = (struct Cross){ from, to, wrapped, 0 };
}
static void log_stopped(void *u)
{
	struct Log *l = (struct Log *)u;

	if (l->n < 16)
		l->c[l->n++] = (struct Cross){ 0, 0, 0, 1 };
}

/* dsound.c's sample() and mix() loop for one buffer, as they are (float) */
static float ref_sample(const uint8_t *m, const struct DsmBuf *d,
			uint32_t frame, int ch)
{
	const uint8_t *p = m + (size_t)frame * d->block +
			   (ch < (int)d->chans ? ch : 0) * (d->bits / 8);
	return d->bits == 8 ? ((float)*p - 128.0f) / 128.0f :
			      (float)(int16_t)(p[0] | (p[1] << 8)) / 32768.0f;
}
static int ref_block(float *out, uint32_t frames, const struct DsmBuf *b,
		     const uint8_t *m, float gl, float gr, uint64_t *pos_io,
		     struct Log *lg)
{
	uint32_t nframes = b->nframes;
	uint64_t step = b->step, end = (uint64_t)nframes << 32, pos = *pos_io;
	uint32_t start = (uint32_t)(pos >> 32) * b->block;
	int wrapped = 0, playing = 1;

	for (uint32_t f = 0; f < frames; ++f) {
		if (m) {
			uint32_t fr = (uint32_t)(pos >> 32),
				 nx = fr + 1 < nframes ? fr + 1 :
							 (b->looping ? 0 : fr);
			float t = (float)(uint32_t)pos / 4294967296.0f;
			float l = ref_sample(m, b, fr, 0) * (1 - t) +
				  ref_sample(m, b, nx, 0) * t;
			float r = b->chans > 1 ?
					  ref_sample(m, b, fr, 1) * (1 - t) +
						  ref_sample(m, b, nx, 1) * t :
					  l;
			out[2 * f] += l * gl;
			out[2 * f + 1] += r * gr;
		}
		pos += step;
		if (pos >= end) {
			if (!b->looping) {
				pos = 0;
				playing = 0;
				log_crossed(lg, start, b->size, 0);
				log_stopped(lg);
				start = 0;
				break;
			}
			pos -= end;
			wrapped = 1;
		}
	}
	*pos_io = pos;
	if (playing)
		log_crossed(lg, start, (uint32_t)(pos >> 32) * b->block,
			    wrapped);
	return playing;
}

static struct {
	uint32_t lo, hi, cl, ch, first, n, calls;
} g_up;
static int up_covered(void *u, uint32_t page)
{
	(void)u;
	return (page == g_up.lo && g_up.cl) || (page == g_up.hi && g_up.ch);
}
static void up_unpin(void *u, uint32_t page, uint32_t pages)
{
	(void)u;
	g_up.first = page;
	g_up.n = pages;
	g_up.calls++;
}

static void part_core(void)
{
	static const uint32_t rates[] = { 8000,	 11025, 16000, 22050,
					  32000, 44100, 48000, 96000 };
	static const uint32_t sizes[] = { 1, 2, 3, 5, 17, 100, 1000, 4096 };
	static uint8_t mem[4096 * 4];
	static int32_t acc[2 * 700];
	static float ref[2 * 700];
	int worst = 0, cases = 0;

	for (int it = 0; it < 6000; ++it) {
		struct DsmBuf d;

		memset(&d, 0, sizeof(d));
		d.bits = rnd() & 1 ? 16 : 8;
		d.chans = rnd() & 1 ? 2 : 1;
		d.block = d.chans * d.bits / 8;
		d.nframes = sizes[rnd() % 8];
		d.size = d.nframes * d.block;
		d.looping = rnd() & 1;
		uint32_t out_rate = rnd() & 1 ? 32000 : 48000,
			 rate = rates[rnd() % 8];
		if (rnd() % 4 == 0)
			rate = 100 +
			       rnd() % 199900; /* (SetFrequency's range) */
		d.step = ((uint64_t)rate << 32) / out_rate;
		/*
		 * (a looping buffer shorter than a step: the float mixer takes
		 * its end off once a frame and its cursor runs past the end,
		 * reading past the buffer; the core wraps until it is inside.
		 * Checked apart below)
		 */
		if (d.looping && d.step > ((uint64_t)d.nframes << 32)) {
			uint64_t p = (uint64_t)(rnd() % d.nframes) << 32;
			int32_t one[2 * 64];

			memset(one, 0, sizeof(one));
			for (uint32_t i = 0; i < d.size; ++i)
				mem[i] = (uint8_t)rnd();
			d.mem = mem;
			d.gl = d.gr = 32768;
			int live = dsm_block(one, 64, &d, &p, NULL, NULL, NULL);

			CHECK(live && p < ((uint64_t)d.nframes << 32),
			      "a looping buffer shorter than a step: the cursor %#llx past its end",
			      (unsigned long long)p);
			continue;
		}
		for (uint32_t i = 0; i < d.size; ++i)
			mem[i] = (uint8_t)rnd();
		if (it % 7 == 0) /* full scale */
			for (uint32_t i = 0; i < d.size; ++i)
				mem[i] = i & 1 ? 0x80 : 0x00;
		d.mem = mem;
		float g[2];

		for (int k = 0; k < 2; ++k) {
			uint32_t r = rnd() % 5;

			g[k] = r == 0 ? 0.0f :
			       r == 1 ? 1.0f :
					(float)(rnd() % 10000) / 10000.0f;
		}
		d.gl = dsm_q15(g[0]);
		d.gr = dsm_q15(g[1]);
		float fgl = (float)d.gl / 32768.0f,
		      fgr = (float)d.gr / 32768.0f;
		uint64_t pos = ((uint64_t)(rnd() % d.nframes) << 32) |
			       rnd() << 16 | (rnd() & 0xFFFF);
		uint64_t rpos = pos, wpos = pos;
		int live = 1, rlive = 1;

		for (int blk = 0; blk < 3 && live && rlive; ++blk) {
			uint32_t frames = 1 + rnd() % 600;

			memset(acc, 0, sizeof(acc));
			memset(ref, 0, sizeof(ref));
			struct Log la = { .n = 0 }, lr = { .n = 0 },
				   lw = { .n = 0 };
			live = dsm_block(acc, frames, &d, &pos, log_crossed,
					 log_stopped, &la);
			rlive = ref_block(ref, frames, &d, mem, fgl, fgr, &rpos,
					  &lr);
			struct DsmBuf walk = d;

			walk.mem = NULL;
			/* (adds nothing) */
			int wlive = dsm_block(acc, frames, &walk, &wpos,
					      log_crossed, log_stopped, &lw);
			CHECK(live == rlive && pos == rpos,
			      "case %d block %d: playing %d/%d cursor %#llx/%#llx (bits %u ch %u frames %u step %#llx looping %d)",
			      it, blk, live, rlive, (unsigned long long)pos,
			      (unsigned long long)rpos, d.bits, d.chans,
			      d.nframes, (unsigned long long)d.step, d.looping);
			CHECK(wlive == live && wpos == pos,
			      "case %d block %d: the walk's cursor %#llx, the mix's %#llx",
			      it, blk, (unsigned long long)wpos,
			      (unsigned long long)pos);
			CHECK(la.n == lr.n && !memcmp(la.c, lr.c,
						      sizeof(struct Cross) *
							      (size_t)la.n),
			      "case %d block %d: crossings differ (%d/%d)", it,
			      blk, la.n, lr.n);
			CHECK(lw.n == la.n && !memcmp(lw.c, la.c,
						      sizeof(struct Cross) *
							      (size_t)la.n),
			      "case %d block %d: the walk's crossings differ",
			      it, blk);
			int bad = 0;

			for (uint32_t i = 0; i < 2 * frames; ++i) {
				float want = ref[i] * 32768.0f;
				int diff =
					(int)(acc[i] - want +
					      (acc[i] >= want ? 0.5f : -0.5f));
				diff = diff < 0 ? -diff : diff;
				if (diff > worst)
					worst = diff;
				if (diff > 4)
					bad++;
			}
			CHECK(!bad,
			      "case %d block %d: %d samples more than 4 from the float mixer's",
			      it, blk, bad);
			cases++;
		}
	}
	printf("core: %d blocks against the float mixer: the cursors and crossings the same, the samples within %d\n",
	       cases, worst);

	/* the pages an unpin leaves to the others */
	static const struct {
		uint32_t lo, hi, cov_lo, cov_hi, want_first, want_n, want_kept;
	} pc[] = {
		{ 10, 10, 0, 0, 10, 1, 0 },  { 10, 10, 1, 1, 0, 0, 1 },
		{ 10, 11, 1, 0, 11, 1, 1 },  { 10, 11, 0, 1, 10, 1, 1 },
		{ 10, 11, 1, 1, 0, 0, 2 },   { 10, 20, 1, 1, 11, 9, 2 },
		{ 10, 20, 0, 0, 10, 11, 0 }, { 10, 12, 1, 1, 11, 1, 2 },
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(pc); ++i) {
		uint32_t kept;

		g_up.lo = pc[i].lo;
		g_up.hi = pc[i].hi;
		g_up.cl = pc[i].cov_lo;
		g_up.ch = pc[i].cov_hi;
		g_up.first = g_up.n = g_up.calls = 0;
		kept = dsm_unpin_pages(pc[i].lo, pc[i].hi, up_covered, up_unpin,
				       NULL);
		CHECK(kept == pc[i].want_kept &&
			      g_up.calls == (pc[i].want_n ? 1u : 0u) &&
			      g_up.first == pc[i].want_first &&
			      g_up.n == pc[i].want_n,
		      "unpin case %u: kept %u, %u calls, pages %u+%u", i, kept,
		      g_up.calls, g_up.first, g_up.n);
	}
}

/* --- part 2: dsound.c through its thunks, sdl_wii.c's direct output --- */
/*
 * the wraps (linked with --wrap): a pin that fails, g_mix busy, the objects'
 * lock busy
 */
static int g_pin_ok = 1, g_trylock_fail, g_busy, g_pin_calls;
static uint32_t g_busy_last;
static uint32_t g_unpin_page[256], g_unpin_pages[256];
static int g_unpins;
int __wrap_xi_audio_pin(uint32_t ea, uint32_t size)
{
	g_pin_calls++;
	return g_pin_ok ? __real_xi_audio_pin(ea, size) : 0;
}
void __wrap_xi_audio_unpin(uint32_t ea, uint32_t size)
{
	if (g_unpins < 256) {
		g_unpin_page[g_unpins] = ea / 4096u;
		g_unpin_pages[g_unpins] = size / 4096u;
		g_unpins++;
	}
	__real_xi_audio_unpin(ea, size);
}
bool __wrap_SDL_TryLockMutex(struct SDL_Mutex *m)
{
	if (g_trylock_fail > 0) {
		g_trylock_fail--;
		return false;
	}
	return __real_SDL_TryLockMutex(m);
}
int __wrap_k_event_try_set(uint32_t h)
{
	if (g_busy > 0) {
		g_busy--;
		g_busy_last = h;
		return 0;
	}
	return __real_k_event_try_set(h);
}
/* was page p let go by an unpin since the log's mark */
static int unpinned_since(int mark, uint32_t p)
{
	for (int i = mark; i < g_unpins; ++i)
		if (p >= g_unpin_page[i] &&
		    p < g_unpin_page[i] + g_unpin_pages[i])
			return 1;
	return 0;
}

static uint32_t galloc(uint32_t n)
{
	gt_lock();
	uint32_t p = gheap_alloc(n, 1);

	gt_unlock();
	return p;
}

static uint32_t call(uint32_t obj, int slot, int n, ...)
{
	uint32_t args[12] = { obj };
	va_list ap;

	va_start(ap, n);
	for (int i = 0; i < n; ++i)
		args[1 + i] = va_arg(ap, uint32_t);
	va_end(ap);
	return guest_call(rd32(rd32(obj) + 4u * (uint32_t)slot),
			  (unsigned int)n + 1, args);
}

enum /* the vtables' slots */
{
	DS_Release = 2,
	DS_CreateSoundBuffer = 3,
	B_QueryInterface = 0,
	B_Release = 2,
	B_GetCurrentPosition = 4,
	B_GetStatus = 9,
	B_Lock = 11,
	B_Play = 12,
	B_SetCurrentPosition = 13,
	B_SetVolume = 15,
	B_Stop = 18,
	B_Unlock = 19,
	N_SetNotificationPositions = 3,
};

static uint32_t g_ds, g_out, g_out2, g_out3, g_out4;

struct TBuf {
	uint32_t com, mem, size, rate;
	struct DsmBuf d; /* the shadow: the core run on the same samples */
	uint64_t pos;
	int playing;
};

static void make(struct TBuf *t, uint32_t chans, uint32_t bits, uint32_t rate,
		 uint32_t bytes, int fill)
{
	memset(t, 0, sizeof(*t));
	uint32_t desc = galloc(36), wfx = galloc(20);

	wr16(wfx, 1);
	wr16(wfx + 2, (uint16_t)chans);
	wr32(wfx + 4, rate);
	wr32(wfx + 8, rate * chans * bits / 8);
	wr16(wfx + 12, (uint16_t)(chans * bits / 8));
	wr16(wfx + 14, (uint16_t)bits);
	wr16(wfx + 16, 0);
	wr32(desc, 36);
	/* CTRLPOSITIONNOTIFY, VOLUME, PAN, FREQUENCY */
	wr32(desc + 4, 0x100u | 0x80u | 0x40u | 0x20u);
	wr32(desc + 8, bytes);
	wr32(desc + 12, 0);
	wr32(desc + 16, wfx);
	uint32_t hr = call(g_ds, DS_CreateSoundBuffer, 3, desc, g_out, 0);

	t->com = rd32(g_out);
	CHECK(hr == 0 && t->com, "CreateSoundBuffer: %08x", hr);
	hr = call(t->com, B_Lock, 7, 0, 0, g_out, g_out2, g_out3, g_out4,
		  2 /* ENTIREBUFFER */);
	t->mem = rd32(g_out);
	t->size = rd32(g_out2);
	t->rate = rate;
	CHECK(hr == 0 && t->mem &&
		      t->size == bytes - bytes % (chans * bits / 8),
	      "Lock: %08x %u", hr, t->size);
	uint32_t block = chans * bits / 8;

	for (uint32_t i = 0; i < t->size / block; ++i)
		for (uint32_t c = 0; c < chans; ++c) {
			int v = fill == 0 ? (int)(rnd() & 0xFFFF) - 32768 :
					    (int)(12000.0 *
						  ((i * (c + 1) * 37u) % 200u) /
						  200.0) -
						    6000;
			if (bits == 16)
				wr16(t->mem + i * block + 2 * c,
				     (uint16_t)(int16_t)v);
			else
				*(uint8_t *)GUEST_PTR(t->mem + i * block + c) =
					(uint8_t)((v >> 8) + 128);
		}
	call(t->com, B_Unlock, 4, t->mem, t->size, 0, 0);
	t->d.mem = (const uint8_t *)GUEST_PTR(t->mem);
	t->d.size = t->size;
	t->d.block = block;
	t->d.nframes = t->size / block;
	t->d.chans = chans;
	t->d.bits = bits;
	t->d.step = ((uint64_t)rate << 32) / 32000u;
	t->d.gl = t->d.gr = 32768;
}

static void play(struct TBuf *t, int looping)
{
	t->d.looping = looping;
	t->playing = 1;
	uint32_t hr = call(t->com, B_Play, 3, 0, 0, looping ? 1u : 0u);

	CHECK(hr == 0, "Play: %08x", hr);
}

static uint32_t cursor(struct TBuf *t)
{
	call(t->com, B_GetCurrentPosition, 2, g_out, g_out2);
	return rd32(g_out);
}

static int status(struct TBuf *t)
{
	call(t->com, B_GetStatus, 1, g_out);
	return (int)rd32(g_out);
}

/*
 * the shadow's block: what the output should hold (acc; NULL: the walk alone)
 */
static void shadow(struct TBuf *t, int32_t *acc, uint32_t frames)
{
	if (t->playing)
		t->playing = dsm_block(acc, frames, &t->d, &t->pos, NULL, NULL,
				       NULL);
}

static int signaled(uint32_t h)
{
	return k_wait(&h, 1, 0, 0) == K_WAIT_OBJECT_0;
}

#define BLOCK 320u /* (10 ms at 32 kHz: the output's block) */

static void part_dsound(void)
{
	static int16_t out[2 * BLOCK], want16[2 * BLOCK];
	static int32_t want[2 * BLOCK];
	uint32_t a1 = 1;

	g_out = galloc(4), g_out2 = galloc(4), g_out3 = galloc(4),
	g_out4 = galloc(4);
	uint32_t args[3] = { 0, g_out, 0 };
	uint32_t hr = guest_call(thunk_for("dsound.dll", "DirectSoundCreate8"),
				 3, args);
	g_ds = rd32(g_out);
	CHECK(hr == 0 && g_ds, "DirectSoundCreate8: %08x", hr);
	CHECK(xi_wii_audio_on() == 1 && xi_audio_output_dropped() == 0 &&
		      xi_audio_direct_open(NULL) == 32000,
	      "the direct output is not on");
	(void)a1;

	/*
	 * 1. a looping stereo buffer heard as the core says, notifications
	 *    every 4
	 *    KB set as its cursor crosses them
	 */
	struct TBuf A;

	make(&A, 2, 16, 44100, 65536, 1);
	uint32_t iid = galloc(16);
	static const uint8_t IID_NOTIFY[16] = { 0x83, 0x07, 0x21, 0xB0,
						0xCD, 0x89, 0xD0, 0x11,
						0xAF, 0x08, 0x00, 0xA0,
						0xC9, 0x25, 0xCD, 0x16 };
	memcpy(GUEST_PTR(iid), IID_NOTIFY, 16);
	hr = call(A.com, B_QueryInterface, 2, iid, g_out);
	uint32_t notify = rd32(g_out);

	CHECK(hr == 0 && notify, "QueryInterface(IDirectSoundNotify): %08x",
	      hr);
	enum { NN = 16 };
	uint32_t ev[NN], pos = galloc(8 * NN);

	for (int i = 0; i < NN; ++i) {
		ev[i] = k_event(1, 0);
		wr32(pos + 8u * (uint32_t)i, (uint32_t)i * 4096u);
		wr32(pos + 8u * (uint32_t)i + 4, ev[i]);
	}
	hr = call(notify, N_SetNotificationPositions, 2, NN, pos);
	CHECK(hr == 0, "SetNotificationPositions: %08x", hr);
	int pins_before = g_pin_calls;

	play(&A, 1);
	int nonzero = 0, mismatched = 0;

	for (int blk = 0; blk < 120; ++blk) {
		uint32_t from = cursor(&A);

		xi_audio_render(out, BLOCK);
		memset(want, 0, sizeof(want));
		shadow(&A, want, BLOCK);
		dsm_to_s16(want, want16, 2 * BLOCK);
		mismatched += memcmp(out, want16, sizeof(out)) != 0;
		for (uint32_t i = 0; i < 2 * BLOCK; ++i)
			nonzero += out[i] != 0;
		uint32_t to = cursor(&A);

		CHECK(to == (uint32_t)(A.pos >> 32) * 4u,
		      "block %d: the cursor %u, the core's %u", blk, to,
		      (uint32_t)(A.pos >> 32) * 4u);
		for (int i = 0; i < NN; ++i) {
			uint32_t o = (uint32_t)i * 4096u;
			int crossed = to >= from ? (o >= from && o < to) :
						   (o >= from || o < to);
			CHECK(signaled(ev[i]) == crossed,
			      "block %d: notification %d (offset %u, cursor %u -> %u) %s",
			      blk, i, o, from, to, crossed ? "not set" : "set");
			k_event_set(ev[i], 0);
		}
	}
	CHECK(!mismatched && nonzero > 1000,
	      "the looping buffer: %d blocks not the core's, %d samples not 0",
	      mismatched, nonzero);
	CHECK(g_pin_calls == pins_before + 1, "Play pinned its pages %d times",
	      g_pin_calls - pins_before);
	printf("dsound: a looping buffer, 120 blocks as the core mixes them, its 16 notifications as its cursor crosses them\n");

	/*
	 * 2. g_mix busy for a block: silent, owed; the next block's cursor
	 *    where
	 *    two put it, its samples from there
	 */
	{
		uint32_t c0 = cursor(&A);

		g_trylock_fail = 1;
		xi_audio_render(out, BLOCK);
		int silent = 1;

		for (uint32_t i = 0; i < 2 * BLOCK; ++i)
			silent &= out[i] == 0;
		CHECK(silent && cursor(&A) == c0,
		      "a busy g_mix: the block not silent, or the cursor moved");
		xi_audio_render(out, BLOCK);
		shadow(&A, NULL, BLOCK);
		memset(want, 0, sizeof(want));
		shadow(&A, want, BLOCK);
		dsm_to_s16(want, want16, 2 * BLOCK);
		CHECK(!memcmp(out, want16, sizeof(out)) &&
			      cursor(&A) == (uint32_t)(A.pos >> 32) * 4u,
		      "the owed block: not walked, or the next not mixed from there");
		for (int i = 0; i < NN; ++i)
			k_event_set(ev[i], 0);
		/*
		 * the pump's walk while the output gives no blocks (sdl_wii.c's
		 * guard)
		 */
		dsound_direct_walk(3 * BLOCK);
		shadow(&A, NULL, 3 * BLOCK);
		CHECK(cursor(&A) == (uint32_t)(A.pos >> 32) * 4u,
		      "the pump's walk: the cursor %u, the core's %u",
		      cursor(&A), (uint32_t)(A.pos >> 32) * 4u);
		printf("dsound: a block g_mix was busy for silent and owed, the next from where two blocks put the cursor; the pump's walk\n");
	}

	/*
	 * 3. a notification whose lock is busy: deferred, set the block after;
	 *    all
	 *    busy: set by the pump
	 */
	{
		DsStats s0, s1;

		dsound_stats(&s0);
		uint32_t from = cursor(&A);
		int crossed_any = 0;

		g_busy = 1;
		g_busy_last = 0;
		for (int blk = 0; blk < 20 && !g_busy_last; ++blk) {
			xi_audio_render(out, BLOCK);
			shadow(&A, NULL, BLOCK);
		}
		crossed_any = g_busy_last != 0;
		dsound_stats(&s1);
		CHECK(crossed_any && s1.deferred == s0.deferred + 1 &&
			      !signaled(g_busy_last),
		      "a busy lock: no notification deferred (%u -> %u), or set at once",
		      s0.deferred, s1.deferred);
		uint32_t h = g_busy_last;

		xi_audio_render(out, BLOCK);
		shadow(&A, NULL, BLOCK);
		CHECK(signaled(h),
		      "the deferred notification not set the block after");
		(void)from;
		for (int i = 0; i < NN; ++i)
			k_event_set(ev[i], 0);
		g_busy = 1000000;
		for (int blk = 0; blk < 20; ++blk) {
			xi_audio_render(out, BLOCK);
			shadow(&A, NULL, BLOCK);
		}
		int set_before = 0;

		for (int i = 0; i < NN; ++i)
			set_before += signaled(ev[i]);
		g_busy = 0;
		/* (the pump: a game's thread, it waits for the lock) */
		dsound_report();
		int set_after = 0;

		for (int i = 0; i < NN; ++i)
			set_after += signaled(ev[i]);
		CHECK(set_before == 0 && set_after > 0,
		      "all busy: %d set before the pump, %d after", set_before,
		      set_after);
		for (int i = 0; i < NN; ++i)
			k_event_set(ev[i], 0);
		printf("dsound: notifications whose lock is busy set the next block, or by the pump\n");
	}
	call(A.com, B_Stop, 0);
	A.playing = 0;
	dsound_report();

	/* 4. a pin that fails: silent, its cursor walked as a pinned one's */
	{
		struct TBuf B;

		make(&B, 1, 16, 22050, 20000, 0);
		g_pin_ok = 0;
		play(&B, 1);
		g_pin_ok = 1;
		DsStats s;

		dsound_stats(&s);
		CHECK(s.pin_refused >= 1, "the failed pin not counted");
		int silent = 1;

		for (int blk = 0; blk < 30; ++blk) {
			xi_audio_render(out, BLOCK);
			shadow(&B, NULL, BLOCK);
			for (uint32_t i = 0; i < 2 * BLOCK; ++i)
				silent &= out[i] == 0;
			CHECK(cursor(&B) == (uint32_t)(B.pos >> 32) * 2u,
			      "the unpinned buffer's cursor %u, the core's %u",
			      cursor(&B), (uint32_t)(B.pos >> 32) * 2u);
		}
		CHECK(silent, "a buffer whose pin failed was heard");
		call(B.com, B_Stop, 0);
		/* played again with the pin working: heard */
		uint32_t at = cursor(&B);
		/*
		 * (the frame's start: the fraction dropped, as the core's
		 * below)
		 */
		call(B.com, B_SetCurrentPosition, 1, at);
		B.pos = (uint64_t)(at / 2u) << 32;
		play(&B, 1);
		xi_audio_render(out, BLOCK);
		memset(want, 0, sizeof(want));
		shadow(&B, want, BLOCK);
		dsm_to_s16(want, want16, 2 * BLOCK);
		CHECK(!memcmp(out, want16, sizeof(out)),
		      "played again, pinned: not heard as the core mixes it");
		call(B.com, B_Stop, 0);
		call(B.com, B_Release, 0);
		dsound_report();
		printf("dsound: a buffer whose pin failed silent, its cursor as a pinned one's\n");
	}

	/*
	 * 5. pins let go: a buffer that ends, by the pump; a page shared with a
	 *    buffer still playing kept
	 */
	{
		int mark = g_unpins;
		struct TBuf F, G;
		/* (small heap blocks: likely on one page with the next) */
		make(&F, 1, 16, 32000, 1000, 1);
		make(&G, 1, 16, 32000, 1000, 1);
		uint32_t f_last = (F.mem + F.size - 1) / 4096u,
			 g_first = G.mem / 4096u,
			 g_last = (G.mem + G.size - 1) / 4096u;
		play(&G, 1);
		play(&F, 0);
		for (int blk = 0; blk < 4 && status(&F); ++blk)
			xi_audio_render(out, BLOCK);
		CHECK(!status(&F), "the one-shot buffer still plays");
		dsound_report();
		if (f_last == g_first || f_last == g_last)
			CHECK(!unpinned_since(mark, f_last),
			      "the page shared with a buffer still playing was unpinned");
		else
			printf("dsound: (the two small buffers share no page here: the shared page's case not exercised)\n");
		if (F.mem / 4096u != f_last ||
		    (f_last != g_first && f_last != g_last))
			CHECK(unpinned_since(mark, F.mem / 4096u) ||
				      F.mem / 4096u == g_first ||
				      F.mem / 4096u == g_last,
			      "the ended buffer's pages not unpinned");
		call(G.com, B_Stop, 0);
		dsound_report();
		CHECK(unpinned_since(mark, g_first) &&
			      unpinned_since(mark, g_last),
		      "the stopped buffer's pages not unpinned");
		DsStats s;

		dsound_stats(&s);
		CHECK(s.pinned_bytes == 0, "%u bytes still pinned",
		      s.pinned_bytes);
		/* released while it plays: unpinned there */
		int m2 = g_unpins;

		play(&G, 1);
		xi_audio_render(out, BLOCK);
		call(G.com, B_Release, 0);
		CHECK(unpinned_since(m2, g_first),
		      "the buffer released while playing not unpinned");
		dsound_stats(&s);
		CHECK(s.pinned_bytes == 0,
		      "%u bytes still pinned after the release",
		      s.pinned_bytes);
		call(F.com, B_Release, 0);
		printf("dsound: pins let go by the pump once a buffer ends or stops, a shared page kept while the other plays, and at a release\n");
	}

	/* 6. a bound stream (the sign-in's effects) mixed in */
	{
		SDL_AudioSpec src = { SDL_AUDIO_S16LE, 1, 16000 };
		SDL_AudioDeviceID dev = SDL_OpenAudioDevice(
			SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, NULL);
		SDL_AudioStream *s = SDL_CreateAudioStream(&src, NULL);

		CHECK(dev && s && SDL_BindAudioStream(dev, s),
		      "a stream bound");
		static int16_t pcm[1600];

		for (int i = 0; i < 1600; ++i)
			pcm[i] = 10000;
		SDL_SetAudioStreamGain(s, 0.5f);
		SDL_PutAudioStreamData(s, pcm, (int)sizeof(pcm));
		xi_audio_render(out, BLOCK);
		CHECK(out[0] == 5000 && out[1] == 5000 &&
			      out[2 * BLOCK - 1] == 5000,
		      "the stream: %d %d", out[0], out[1]);
		for (int i = 0; i < 20; ++i)
			xi_audio_render(out, BLOCK);
		CHECK(out[0] == 0, "the stream not done after its 100 ms");
		SDL_DestroyAudioStream(s);
		printf("dsound: a bound stream mixed in at its gain\n");
	}
}

/*
 * --- part 3: the output's ring (ai_ring.h) against a fake audio interface ---
 * The fake holds two registers as
 * the hardware does: at each interrupt the latched block begins playing and the
 * callback's answer is latched for the next. A block is a sequence number
 * written into its slot by the mixer; the fake checks that every block it plays
 * is the next in order or the mute block, that the mixer never takes a slot the
 * fake holds, and that the frames handed to the cursors (blocks mixed and mute
 * blocks walked) stay within the ring's latency of the interrupts' count: [T, T
 * + AIR_N - 2] blocks after the first mixed one. The mixer's schedule: on time,
 * random runs (0-3 wakes a tick), and stalls of 1-60 ticks.
 */
static void part_ring(void)
{
	struct AiRing r;

	air_init(&r);
	uint32_t slot_seq[AIR_N] = { 0 }, seq = 0, want = 1, walked = 0,
		 pre = 0, bad_order = 0, bad_take = 0, bad_span = 0;
	int hw_latched = AIR_MUTE, hw_playing = AIR_MUTE;
	int stall = 0;

	for (uint32_t t = 0; t < 200000; ++t) {
		/* the mixer's wakes before this tick */
		int wakes = stall > 0 ? (stall--, 0) : (int)(rnd() % 4u);

		if (stall == 0 && rnd() % 500u == 0)
			stall = 1 + (int)(rnd() % 60u);
		for (int w = 0; w < wakes; ++w) {
			walked += air_owed(&r);
			for (int s; (s = air_take(&r)) >= 0;) {
				if (s == hw_latched || s == hw_playing)
					bad_take++;
				slot_seq[s] = ++seq;
				air_ready(&r);
			}
		}
		/* the interrupt */
		hw_playing = hw_latched;
		if (hw_playing != AIR_MUTE) {
			if (slot_seq[hw_playing] != want)
				bad_order++;
			want++;
		}
		hw_latched = air_tick(&r);
		if (!r.primed)
			pre++;
		/*
		 * the cursors' frames against the clock: blocks mixed + mutes
		 * walked (or owed) vs interrupts since primed
		 */
		uint32_t told = seq + walked + (r.mutes - r.mutes_seen),
			 since = r.ticks - pre;
		if (r.primed && (told < since || told > since + AIR_N - 2u))
			bad_span++;
	}
	CHECK(!bad_order && !bad_take && !bad_span && r.mutes > 0,
	      "the ring: %u blocks out of order, %u slots taken from the hardware, %u ticks off the clock (%u mutes)",
	      bad_order, bad_take, bad_span, r.mutes);
	/* on time: no mute block after the first */
	air_init(&r);
	for (int t = 0; t < 1000; ++t) {
		for (int s; (s = air_take(&r)) >= 0;)
			air_ready(&r);
		air_tick(&r);
	}
	CHECK(r.mutes == 0 && r.ticks == 1000, "the ring on time: %u mutes",
	      r.mutes);
	printf("ring: 200000 ticks of a fake interface, the mixer late, early and stalled: every block in order, none written while the hardware held it, the cursors' frames within %u blocks of the clock\n",
	       AIR_N - 2u);
}

/*
 * sdl_wii.c's output through its interrupt (xi_audio_tick) and mixer
 * (xi_audio_mix_step), on this thread (FFXI_WII_AUDIO_PACED=0): with g_mix held
 * by the game (its try failing) for a second the blocks still go out, one an
 * interrupt, and the frames walked later; with the mixer kept from running for
 * half a second, mute blocks, their frames walked when it runs; a new buffer's
 * cursor after it all where the core puts it after those frames
 */
static void part_ring_sdl(void)
{
	const uint32_t F = 320u;
	struct TBuf B;

	make(&B, 2, 16, 22050, 131072, 1);
	play(&B, 1);
	uint32_t t0, m0, x0, w0, l0, t1, m1, x1, w1, l1;

	xi_audio_counters(&t0, &m0, &x0, &w0, &l0);
	xi_audio_mix_step();
	for (int i = 0; i < 50; ++i) {
		xi_audio_tick();
		xi_audio_mix_step();
	}
	g_trylock_fail = 1000000; /* g_mix held (the game faulting under it) */
	for (int i = 0; i < 100; ++i) {
		xi_audio_tick();
		xi_audio_mix_step();
	}
	xi_audio_counters(&t1, &m1, &x1, &w1, &l1);
	CHECK(t1 - t0 == 150 && m1 == m0 && x1 - x0 == 150 + AIR_N - 2u,
	      "g_mix held: %u ticks, %u mutes, %u mixed", t1 - t0, m1 - m0,
	      x1 - x0);
	g_trylock_fail = 0;
	for (int i = 0; i < 50; ++i) /* (the mixer kept from running) */
		xi_audio_tick();
	xi_audio_mix_step();
	for (int i = 0; i < 20; ++i) {
		xi_audio_tick();
		xi_audio_mix_step();
	}
	xi_audio_counters(&t1, &m1, &x1, &w1, &l1);
	uint32_t frames = (x1 - x0) * F + (w1 - w0);

	CHECK(m1 - m0 == 50 - (AIR_N - 2u),
	      "the mixer kept 50 ticks: %u mutes, want %u", m1 - m0,
	      50 - (AIR_N - 2u));
	CHECK(frames >= (t1 - t0) * F && frames <= (t1 - t0 + AIR_N - 2u) * F,
	      "the cursors' frames %u against %u ticks of %u", frames, t1 - t0,
	      F);
	shadow(&B, NULL, frames);
	CHECK(cursor(&B) == (uint32_t)(B.pos >> 32) * 4u,
	      "after the held g_mix and the kept mixer: the cursor %u, the core's %u",
	      cursor(&B), (uint32_t)(B.pos >> 32) * 4u);
	call(B.com, B_Stop, 0);
	printf("output: g_mix held 100 blocks, a block an interrupt still; the mixer kept 50, %u mute blocks walked; the cursor where the core puts it\n",
	       m1 - m0);
}

/*
 * --live: sdl_wii.c's threads (the ticking one in the interface's place, the
 * mixer): the game's thread (this one) stalled for a second with g_mix held,
 * then a second more free; the interrupts 100 a second through it, blocks mixed
 * for each (none mute), the cursors walked after
 */
static void part_live(void)
{
	struct TBuf B;

	make(&B, 2, 16, 44100, 65536, 1);
	play(&B, 1);
	struct timespec half = { 0, 500000000 };

	nanosleep(&half, NULL);
	uint32_t t0, m0, x0, w0, l0, t1, m1, x1, w1, l1, t2, m2, x2, w2, l2;

	xi_audio_counters(&t0, &m0, &x0, &w0, &l0);
	uint64_t a = now_ns();

	g_trylock_fail = 1000000; /* (only the mixer's thread tries g_mix) */
	struct timespec one = { 1, 0 };

	nanosleep(&one, NULL); /* the game stalled */
	xi_audio_counters(&t1, &m1, &x1, &w1, &l1);
	uint64_t b = now_ns();

	g_trylock_fail = 0;
	nanosleep(&one, NULL);
	xi_audio_counters(&t2, &m2, &x2, &w2, &l2);
	uint64_t c = now_ns();
	double r1 = (t1 - t0) / ((b - a) / 1e9),
	       r2 = (t2 - t1) / ((c - b) / 1e9);
	printf("live: %.1f blocks/s with the game stalled and g_mix held (%u mixed, %u mute), %.1f after (%u mixed, %u mute)\n",
	       r1, x1 - x0, m1 - m0, r2, x2 - x1, m2 - m1);
	CHECK(r1 > 97.0 && r1 < 103.0 && r2 > 97.0 && r2 < 103.0,
	      "live: %.1f and %.1f blocks a second", r1, r2);
	CHECK(m2 - m0 <= 2u && x2 - x0 + 2u >= t2 - t0,
	      "live: %u mute blocks, %u mixed for %u interrupts", m2 - m0,
	      x2 - x0, t2 - t0);
	uint32_t c1 = cursor(&B);

	nanosleep(&half, NULL);
	CHECK(cursor(&B) != c1,
	      "live: the cursor does not move after g_mix was let go");
}

/* FFXI_WII_AUDIO=0: as before */
static void part_off(void)
{
	CHECK(xi_wii_audio_on() == 0 && xi_audio_output_dropped() == 1 &&
		      xi_audio_direct_open(NULL) == 0,
	      "FFXI_WII_AUDIO=0: the direct output on");
	g_out = galloc(4), g_out2 = galloc(4), g_out3 = galloc(4),
	g_out4 = galloc(4);
	uint32_t args[3] = { 0, g_out, 0 };
	uint32_t hr = guest_call(thunk_for("dsound.dll", "DirectSoundCreate8"),
				 3, args);
	g_ds = rd32(g_out);
	CHECK(hr == 0 && g_ds, "DirectSoundCreate8: %08x", hr);
	struct TBuf A;

	make(&A, 2, 16, 44100, 65536, 1);
	play(&A, 1);
	struct timespec t = { 0, 200000000 };

	nanosleep(&t, NULL);
	CHECK(cursor(&A) > 0 && g_pin_calls == 0,
	      "FFXI_WII_AUDIO=0: the cursor does not move (the dropped thread), or a pin");
	printf("FFXI_WII_AUDIO=0: no direct output, the output dropped, the cursors paced by the dropped thread\n");
}

/* --bench-run n: 8 buffers playing, n blocks of 10 ms at 32 kHz */
static void bench(int n)
{
	g_out = galloc(4), g_out2 = galloc(4), g_out3 = galloc(4),
	g_out4 = galloc(4);
	uint32_t args[3] = { 0, g_out, 0 };

	guest_call(thunk_for("dsound.dll", "DirectSoundCreate8"), 3, args);
	g_ds = rd32(g_out);
	static struct TBuf b[8];

	for (int i = 0; i < 4; ++i) {
		make(&b[i], 2, 16, 44100, 65536, 0);
		play(&b[i], 1);
	}
	make(&b[4], 1, 16, 22050, 32768, 0);
	play(&b[4], 1);
	make(&b[5], 1, 16, 22050, 32768, 0);
	play(&b[5], 1);
	make(&b[6], 2, 16, 48000, 65536, 0);
	play(&b[6], 1);
	make(&b[7], 1, 8, 11025, 16384, 0);
	play(&b[7], 1);
	static int16_t out[2 * 320];
	uint64_t t0 = now_ns();

	for (int i = 0; i < n; ++i)
		xi_audio_render(out, 320);
	uint64_t ns = now_ns() - t0;

	printf("%.0f ns a 10 ms block (8 buffers at 32 kHz)\n",
	       n ? (double)ns / n : 0.0);
}

int main(int argc, char **argv)
{
	int live = argc > 1 && !strcmp(argv[1], "--live");

	if (!live)
		setenv("FFXI_WII_AUDIO_PACED", "0", 1);
	if (!gwin_init()) {
		printf("cannot reserve the guest window\n");
		return 1;
	}
	gt_init();
	rt_set_native_handler(thunk_dispatch);
	dsound_init();
	dsound_setup();
	if (argc > 2 && !strcmp(argv[1], "--bench-run")) {
		bench(atoi(argv[2]));
		return 0;
	}
	const char *e = getenv("FFXI_WII_AUDIO");

	if (e && e[0] == '0')
		part_off();
	else {
		if (live) {
			g_out = galloc(4), g_out2 = galloc(4),
			g_out3 = galloc(4), g_out4 = galloc(4);
			uint32_t args[3] = { 0, g_out, 0 };

			guest_call(thunk_for("dsound.dll",
					     "DirectSoundCreate8"),
				   3, args);
			g_ds = rd32(g_out);
			part_live();
			printf("%s: %d checks, %d failed\n",
			       g_fails ? "FAIL" : "ok", g_checks, g_fails);
			return g_fails ? 1 : 0;
		}
		part_core();
		part_ring();
		part_dsound();
		part_ring_sdl();
		if (argc > 1 && !strcmp(argv[1], "--bench"))
			bench(1000);
	}
	printf("%s: %d checks, %d failed\n", g_fails ? "FAIL" : "ok", g_checks,
	       g_fails);
	return g_fails ? 1 : 0;
}
