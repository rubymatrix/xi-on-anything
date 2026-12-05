/*
 * DirectSound 8 for 64-bit hosts (R3.1), on SDL3 audio (chosen 2026-09-24 for
 * window, input and audio).
 *
 * FFXiMain plays everything through DirectSound secondary buffers: PCM in a
 * ring it refills from its own sound thread, positioned by the play and write
 * cursors. Those cursors must move in real time, so this is a software mixer,
 * not a stub. SDL pulls 48 kHz stereo float from us, and we mix every playing
 * buffer into it: linear resampling from the buffer's frequency, volume and pan
 * in DirectSound's hundredths of a decibel. Each buffer's play cursor advances,
 * loops or stops at the end, and signals the IDirectSoundNotify events it
 * crosses.
 *
 * Buffer memory lives in the guest window, where the game's Lock pointers
 * point. The mixer reads it from SDL's audio thread, as the Windows mixer reads
 * a locked-and-written buffer. Buffer state is shared with that thread under
 * one mutex.
 */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * The Wii's direct output (sdl_wii.c xi_audio_direct_open) has no SDL
 * stream. The output's thread calls ds_mix_direct for each block: an
 * integer mixer (dsound_mix.h) into its stereo int32 accumulator at the
 * output's rate. That thread runs above the game's, so it never waits:
 * g_mix is only tried, and a miss is owed (the cursors walk those frames
 * first next time); notification events are set only when their lock is
 * free (the rest next block, or from the game's pump); and it reads only
 * buffers whose pages are pinned, so the pager never takes them back.
 * Play pins them on the game's thread before taking g_mix, under g_pin;
 * the pump lets them go once nothing plays them. Any other buffer plays
 * silence while its cursor walks.
 */
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsound.h"
#include "../gthread.h"
#include "../gwin.h"
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
#include "dsound_mix.h"
#include "../memsites.h"
#endif
#include "k32.h"
#include "kobj.h"
#include "../plat.h"
#include "thunk.h"
#include "user32.h"

#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_INVALIDCALL 0x88780032u
#define DSERR_BADFORMAT 0x88780064u
#define DSERR_NOAGGREGATION 0x80040110u
#define DSERR_CONTROLUNAVAIL 0x8878001Eu
#define DSERR_OUTOFMEMORY 0x8007000Eu
#define DSERR_NODRIVER 0x88780078u
#define E_NOINTERFACE 0x80004002u

#define DSBCAPS_PRIMARYBUFFER 0x00000001u
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x00000100u
#define DSBCAPS_LOCSOFTWARE 0x00000008u
#define DSBSTATUS_PLAYING 1u
#define DSBSTATUS_LOOPING 4u
#define DSBLOCK_FROMWRITECURSOR 1u
#define DSBLOCK_ENTIREBUFFER 2u
#define DSBPLAY_LOOPING 1u
#define DSBPN_OFFSETSTOP 0xFFFFFFFFu

#define OUT_RATE 48000
#define WRITE_LEAD_MS \
	20 /* how far the write cursor runs ahead of the play cursor */
#define MAX_BUFS 512
#define MAX_NOTIFY 64

typedef struct Data /* the sample memory, shared by DuplicateSoundBuffer */
{
	uint32_t mem, size;
	int refs;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	/* Its pages are pinned and the mixer may read it; the sweep's mark. */
	int pinned, mark;
#endif
} Data;

typedef struct Buf {
	int used, primary;
	int32_t refs;
	uint32_t guest,
		notify_guest; /* COM pointers: IDirectSoundBuffer8, IDirectSoundNotify */
	uint32_t flags;
	Data *data;
	uint16_t channels, bits, block;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	/*
	 * Notifications the mixer could not set yet, marked by bit 0 of
	 * their notify_ev (a handle's bit 0 is 0).
	 */
	uint16_t pend_n;
#endif
	uint32_t rate, freq;
	int32_t volume, pan;
	float gain_l, gain_r;
	int playing, looping;
	uint64_t pos; /* frames, 32.32 fixed point */
	uint32_t nnotify;
	uint32_t notify_off[MAX_NOTIFY], notify_ev[MAX_NOTIFY];
} Buf;

static Buf g_bufs[MAX_BUFS];
static SDL_Mutex *g_mix;
static SDL_AudioStream *g_stream;
static uint32_t g_ds; /* the IDirectSound8 object */
static int32_t g_ds_refs;
static uint32_t g_vtbl_ds, g_vtbl_buf, g_vtbl_notify;
static float g_master = 1.0f;
static DsStats g_st;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * The output is dropped (FFXI_WII_AUDIO=0, or the direct output did not
 * start): the mixer moves the cursors, stops, loops and signals as before,
 * but reads no samples, so the playing buffers' pages are not paged in and
 * the mix holds g_mix for no card waits. FFXI_WII_MIXREAD=1 reads and
 * mixes them anyway.
 */
static int g_mix_skip;
/*
 * sdl_wii.c; weak, since the tests link none. xi_audio_direct_open starts
 * the output with mix as its mixer and returns its rate, 0 for none (mix
 * NULL only asks the rate). xi_audio_pin keeps [ea, ea + size) resident:
 * 1, or 0 when not all of it is. xi_audio_unpin lets the pager have it.
 */
uint32_t xi_audio_direct_open(void (*mix)(int32_t *acc, uint32_t frames))
	__attribute__((weak));
int xi_audio_pin(uint32_t ea, uint32_t size) __attribute__((weak));
void xi_audio_unpin(uint32_t ea, uint32_t size) __attribute__((weak));
/* The direct output runs: the integer mixer at g_out_rate. */
static int g_direct;
static uint32_t g_out_rate = OUT_RATE;
/* A Play's pin and the unpins: game threads only, taken before g_mix. */
static SDL_Mutex *g_pin;
/* Under g_mix: a buffer stopped (an unpin is due); notifications pend. */
static int g_sweep, g_pend_any;
/* Under g_mix: the direct mixer runs, so notifications never wait. */
static int g_try_signals;
static uint32_t g_pinned_bytes, g_pin_cap;
/* The output's thread: blocks g_mix was busy for. */
static uint32_t g_missed;
#endif

static const uint8_t IID_IUnknown[16] = { 0,	0, 0, 0, 0, 0, 0, 0,
					  0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
static const uint8_t IID_IDirectSoundBuffer[16] = { 0x85, 0xFA, 0x9A, 0x27,
						    0x81, 0x49, 0xCE, 0x11,
						    0xA5, 0x21, 0x00, 0x20,
						    0xAF, 0x0B, 0xE5, 0x60 };
static const uint8_t IID_IDirectSoundBuffer8[16] = { 0x49, 0xA4, 0x25, 0x68,
						     0x24, 0x75, 0x82, 0x4D,
						     0x92, 0x0F, 0x50, 0xE3,
						     0x6A, 0xB3, 0xAB, 0x1E };
static const uint8_t IID_IDirectSoundNotify[16] = { 0x83, 0x07, 0x21, 0xB0,
						    0xCD, 0x89, 0xD0, 0x11,
						    0xAF, 0x08, 0x00, 0xA0,
						    0xC9, 0x25, 0xCD, 0x16 };

static float db_gain(int32_t hundredths)
{
	return hundredths <= -10000 ? 0.0f :
				      powf(10.0f, (float)hundredths / 2000.0f);
}

static void update_gain(Buf *b)
{
	float v = db_gain(b->volume);
	b->gain_l = v * (b->pan > 0 ? db_gain(-b->pan) : 1.0f);
	b->gain_r = v * (b->pan < 0 ? db_gain(b->pan) : 1.0f);
}

static Buf *buf(uint32_t p)
{
	if (!p)
		return NULL;
	uint32_t i = rd32(p + 4);
	return i < MAX_BUFS && g_bufs[i].used &&
			       (g_bufs[i].guest == p ||
				g_bufs[i].notify_guest == p) ?
		       &g_bufs[i] :
		       NULL;
}

/*
 * The buffer of a COM pointer and the index read from it. buf_index runs
 * before g_mix is taken, so no guest memory is touched while g_mix is held.
 */
static uint32_t buf_index(uint32_t p)
{
	return p ? rd32(p + 4) : ~0u;
}

static Buf *buf_at(uint32_t p, uint32_t i)
{
	return p && i < MAX_BUFS && g_bufs[i].used &&
			       (g_bufs[i].guest == p ||
				g_bufs[i].notify_guest == p) ?
		       &g_bufs[i] :
		       NULL;
}

/*
 * Acquires g_mix without holding gt_lock across a wait on the audio thread.
 * Callers must not access guest memory between mix_lock and mix_unlock.
 */
static int mix_lock(void)
{
#if !defined(__SWITCH__) && !defined(__EMSCRIPTEN__) && !defined(FFXI_UWP)
	if (SDL_TryLockMutex(g_mix))
		return 0;
	if (gt_holds()) {
		gt_unlock();
		SDL_LockMutex(g_mix);
		return 1;
	}
#endif
	SDL_LockMutex(g_mix);
	return 0;
}

static void mix_unlock(int dropped_gt)
{
	SDL_UnlockMutex(g_mix);
	if (dropped_gt)
		gt_lock();
}
/* --- the mixer (SDL's audio thread) ------------------------------------------------------------------ */
static uint32_t cursor_bytes(const Buf *b)
{
	return (uint32_t)(b->pos >> 32) * b->block;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * Under g_mix: sets notification i's event. The direct mixer sets it only
 * when the objects' lock is free, else leaves it pending (pend_flush).
 */
static void notify_signal(Buf *b, uint32_t i)
{
	uint32_t h = b->notify_ev[i];

	if (!g_try_signals) {
		k_event_set(h & ~1u, 1);
	} else if (k_event_try_set(h & ~1u) == 0) {
		if (!(h & 1u)) {
			b->notify_ev[i] = h | 1u;
			b->pend_n++;
		}
		g_pend_any = 1;
		g_st.deferred++;
		return;
	}
	if (h & 1u) {
		b->notify_ev[i] = h & ~1u;
		b->pend_n--;
	}
	g_st.notifies++;
}

/*
 * Under g_mix: sets the pending notifications. try_only: the mixer's, only
 * those whose lock is free; else a game thread's, all of them.
 */
static void pend_flush(int try_only)
{
	int left = 0;

	for (int i = 0; i < MAX_BUFS; ++i) {
		Buf *b = &g_bufs[i];

		if (!b->used || !b->pend_n)
			continue;
		for (uint32_t k = 0; k < b->nnotify; ++k) {
			uint32_t h = b->notify_ev[k];

			if (!(h & 1u))
				continue;
			if (try_only && k_event_try_set(h & ~1u) == 0)
				continue;
			if (!try_only)
				k_event_set(h & ~1u, 1);
			b->notify_ev[k] = h & ~1u;
			b->pend_n--;
			g_st.notifies++;
		}
		left |= b->pend_n != 0;
	}
	g_pend_any = left;
}

#endif
static void notify_crossed(Buf *b, uint32_t from, uint32_t to, int wrapped)
{
	for (uint32_t i = 0; i < b->nnotify; ++i) {
		uint32_t o = b->notify_off[i];
		if (o != DSBPN_OFFSETSTOP &&
		    (wrapped ? (o >= from || o < to) : (o >= from && o < to))) {
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
			notify_signal(b, i);
#else
			k_event_set(b->notify_ev[i], 1);
			g_st.notifies++;
#endif
		}
	}
}

static void notify_stop(Buf *b)
{
	for (uint32_t i = 0; i < b->nnotify; ++i)
		if (b->notify_off[i] == DSBPN_OFFSETSTOP) {
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
			notify_signal(b, i);
#else
			k_event_set(b->notify_ev[i], 1);
			g_st.notifies++;
#endif
		}
}

static float sample(const uint8_t *m, const Buf *b, uint32_t frame, int ch)
{
	const uint8_t *p = m + (size_t)frame * b->block +
			   (ch < b->channels ? ch : 0) * (b->bits / 8);
	return b->bits == 8 ? ((float)*p - 128.0f) / 128.0f :
			      (float)(int16_t)(p[0] | (p[1] << 8)) / 32768.0f;
}

static void mix(float *out, int frames)
{
	memset(out, 0, sizeof(float) * 2 * (size_t)frames);
	unsigned playing = 0;
	for (int i = 0; i < MAX_BUFS; ++i) {
		Buf *b = &g_bufs[i];
		if (!b->used || b->primary || !b->playing || !b->data ||
		    !b->data->mem)
			continue;
		playing++;
		const uint8_t *m = GUEST_PTR(b->data->mem);
		uint32_t nframes = b->data->size / b->block;
		if (!nframes)
			continue;
		uint64_t step = ((uint64_t)b->freq << 32) / OUT_RATE,
			 end = (uint64_t)nframes << 32;
		uint32_t start = cursor_bytes(b);
		int wrapped = 0;
		for (int f = 0; f < frames; ++f) {
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
			/* Skipped: only the cursor's walk below. */
			if (g_mix_skip)
				goto walk;
#endif
			uint32_t fr = (uint32_t)(b->pos >> 32),
				 nx = fr + 1 < nframes ? fr + 1 :
							 (b->looping ? 0 : fr);
			float t = (float)(uint32_t)b->pos / 4294967296.0f;
			float l = sample(m, b, fr, 0) * (1 - t) +
				  sample(m, b, nx, 0) * t;
			float r = b->channels > 1 ?
					  sample(m, b, fr, 1) * (1 - t) +
						  sample(m, b, nx, 1) * t :
					  l;
			out[2 * f] += l * b->gain_l;
			out[2 * f + 1] += r * b->gain_r;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
walk:
#endif
			b->pos += step;
			if (b->pos >= end) {
				if (!b->looping) {
					b->pos = 0;
					b->playing = 0;
					notify_crossed(b, start, b->data->size,
						       0);
					notify_stop(b);
					start = 0;
					break;
				}
				b->pos -= end;
				wrapped = 1;
			}
		}
		if (b->playing)
			notify_crossed(b, start, cursor_bytes(b), wrapped);
	}
	if (playing > g_st.peak_playing)
		g_st.peak_playing = playing;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	/* Silence, as cleared above. */
	if (g_mix_skip)
		return;
#endif
	for (int f = 0; f < 2 * frames; ++f) {
		float v = out[f] * g_master;
		out[f] = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
	}
}

static void SDLCALL audio_callback(void *user, SDL_AudioStream *stream,
				   int additional, int total)
{
	(void)user;
	(void)total;
	float chunk[2 * 512];
	int frames = additional / (int)(2 * sizeof(float));
	while (frames > 0) {
		int n = frames < 512 ? frames : 512;
		SDL_LockMutex(g_mix);
		mix(chunk, n);
		SDL_UnlockMutex(g_mix);
		SDL_PutAudioStreamData(stream, chunk,
				       n * (int)(2 * sizeof(float)));
		frames -= n;
	}
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/* --- the direct output: its thread is above the game's and never waits --- */

/* The output's thread: frames it could not take g_mix for. */
static uint32_t g_owed;

static void ds_crossed(void *u, uint32_t from, uint32_t to, int wrapped)
{
	notify_crossed((Buf *)u, from, to, wrapped);
}

static void ds_stopped(void *u)
{
	Buf *b = (Buf *)u;

	b->playing = 0;
	notify_stop(b);
	/* Its pages are let go from the game's pump. */
	g_sweep = 1;
}

/*
 * Under g_mix: every playing buffer's block, mixed into acc if its pages
 * are pinned. Otherwise, or with acc NULL, only its cursor walks, with the
 * float mixer's notifications and stops.
 */
DSM_HOT static void mix_direct(int32_t *acc, uint32_t frames)
{
	unsigned int playing = 0;
	const float master = g_master;

	for (int i = 0; i < MAX_BUFS; ++i) {
		Buf *b = &g_bufs[i];
		struct DsmBuf d;

		if (!b->used || b->primary || !b->playing || !b->data ||
		    !b->data->mem || !b->block)
			continue;
		playing++;
		d.size = b->data->size;
		d.block = b->block;
		d.nframes = d.size / b->block;
		d.chans = b->channels;
		d.bits = b->bits;
		d.looping = b->looping;
		d.step = ((uint64_t)b->freq << 32) / g_out_rate;
		d.gl = dsm_q15(b->gain_l * master);
		d.gr = dsm_q15(b->gain_r * master);
		d.mem = acc && b->data->pinned ?
				(const uint8_t *)GUEST_PTR(b->data->mem) :
				NULL;
		if (acc && !b->data->pinned)
			g_st.silent++;
		dsm_block(acc, frames, &d, &b->pos, ds_crossed, ds_stopped, b);
	}
	if (playing > g_st.peak_playing)
		g_st.peak_playing = playing;
	g_st.playing_now = playing;
}

/* The output's mixer: a block of stereo frames added into acc. */
static void ds_mix_direct(int32_t *acc, uint32_t frames)
{
	if (!SDL_TryLockMutex(g_mix)) {
		g_owed += frames;
		__atomic_add_fetch(&g_missed, 1, __ATOMIC_RELAXED);
		return;
	}
	g_try_signals = 1;
	if (g_pend_any)
		pend_flush(1);
	if (g_owed) {
		uint32_t o = g_owed;

		g_owed = 0;
		g_st.owed += o;
		mix_direct(NULL, o);
	}
	mix_direct(acc, frames);
	g_try_signals = 0;
	SDL_UnlockMutex(g_mix);
}

void dsound_direct_walk(uint32_t frames)
{
	if (!g_direct || !frames)
		return;
	SDL_LockMutex(g_mix);
	mix_direct(NULL, frames);
	SDL_UnlockMutex(g_mix);
}

/* Under g_mix: whether another pinned buffer has bytes on this page. */
static int pin_covered(void *self, uint32_t page)
{
	for (int i = 0; i < MAX_BUFS; ++i) {
		const Data *d = g_bufs[i].used ? g_bufs[i].data : NULL;

		if (d && d != self && d->pinned && d->size &&
		    d->mem / 4096u <= page &&
		    (d->mem + d->size - 1u) / 4096u >= page)
			return 1;
	}
	return 0;
}

static void pin_unpin(void *self, uint32_t page, uint32_t pages)
{
	(void)self;
	if (xi_audio_unpin)
		xi_audio_unpin(page * 4096u, pages * 4096u);
}

/*
 * Under g_pin and g_mix, with d->pinned already 0: lets d's pages go, but
 * those it shares with a buffer still pinned.
 */
static void data_unpin(Data *d)
{
	if (d->size)
		dsm_unpin_pages(d->mem / 4096u, (d->mem + d->size - 1u) / 4096u,
				pin_covered, pin_unpin, d);
}

/* A game thread, under g_pin but not g_mix: it may wait for the card. */
static int pin_range(uint32_t ea, uint32_t size)
{
	return xi_audio_pin ? xi_audio_pin(ea, size) : 1;
}

/*
 * From the game's pump: sets the notifications the mixer could not, and
 * lets go of the pages of buffers that stopped.
 */
static void direct_sweep(void)
{
	/* A hint, checked again under g_mix. */
	if (!g_direct || (!__atomic_load_n(&g_sweep, __ATOMIC_RELAXED) &&
			  !__atomic_load_n(&g_pend_any, __ATOMIC_RELAXED)))
		return;
	SDL_LockMutex(g_pin);
	SDL_LockMutex(g_mix);
	if (g_pend_any)
		pend_flush(0);
	if (g_sweep) {
		g_sweep = 0;
		for (int i = 0; i < MAX_BUFS; ++i)
			if (g_bufs[i].used && g_bufs[i].data)
				g_bufs[i].data->mark = 0;
		for (int i = 0; i < MAX_BUFS; ++i)
			if (g_bufs[i].used && g_bufs[i].data &&
			    g_bufs[i].playing)
				g_bufs[i].data->mark = 1;
		for (int i = 0; i < MAX_BUFS; ++i) {
			Data *d = g_bufs[i].used ? g_bufs[i].data : NULL;

			if (d && d->pinned && !d->mark) {
				d->pinned = 0;
				g_pinned_bytes -= d->size;
				data_unpin(d);
				g_st.unpins++;
			}
		}
	}
	g_st.pinned_bytes = g_pinned_bytes;
	SDL_UnlockMutex(g_mix);
	SDL_UnlockMutex(g_pin);
}

/*
 * The direct output, when sdl_wii.c has one: 1 when it started. Else the
 * SDL path, whose output may be dropped: then the mixer reads no samples.
 */
static int audio_open_direct(void)
{
	const char *e;
	uint32_t rate = 0;

	if (xi_audio_direct_open) {
		e = getenv("FFXI_WII_AUDIO_PIN_KB");
		g_pin_cap = (e && *e ? (uint32_t)strtoul(e, NULL, 10) : 2048u)
			    << 10;
		if (!g_pin)
			g_pin = SDL_CreateMutex();
		/* NULL: only the rate it would run at. */
		rate = g_pin ? xi_audio_direct_open(NULL) : 0;
	}
	if (rate) {
		g_out_rate = rate;
		g_direct = 1;
		if (xi_audio_direct_open(ds_mix_direct)) {
			rt_log("[recomp] dsound: the direct output at %u Hz: an integer mix of the buffers whose pages are pinned (at most %u KB pinned: FFXI_WII_AUDIO_PIN_KB)\n",
			       rate, g_pin_cap >> 10);
			return 1;
		}
		g_direct = 0;
		g_out_rate = OUT_RATE;
		rt_log("[recomp] dsound: the direct output did not start\n");
	}
	e = getenv("FFXI_WII_MIXREAD");
	g_mix_skip = xi_audio_output_dropped() && !(e && e[0] == '1');
	rt_log("[recomp] dsound: %s\n",
	       g_mix_skip ?
		       "the output is dropped: the mixer moves the cursors and reads no samples (FFXI_WII_MIXREAD=1 reads them)" :
		       "the mixer reads the samples");
	return 0;
}

#endif
static int audio_open(void)
{
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_direct)
		return 1;
	if (!g_stream && audio_open_direct())
		return 1;
#endif
	if (g_stream)
		return 1;
	if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
		rt_log("[recomp] dsound: SDL audio: %s\n", SDL_GetError());
		return 0;
	}
	SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES,
		    "480"); /* 10 ms: the cursors move in steps this size */
	SDL_AudioSpec spec = { SDL_AUDIO_F32, 2, OUT_RATE };
	g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
					     &spec, audio_callback, NULL);
	if (!g_stream) {
		rt_log("[recomp] dsound: no audio device: %s\n",
		       SDL_GetError());
		return 0;
	}
	SDL_ResumeAudioStreamDevice(g_stream);
	return 1;
}

/* --- objects ---------------------------------------------------------------------------------------------- */
static uint32_t com_new(uint32_t vtbl, uint32_t index)
{
	uint32_t p = gheap_alloc(8, 1);
	wr32(p, vtbl);
	wr32(p + 4, index);
	return p;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
static void buf_free(Buf *b)
{
	if (b->data && --b->data->refs == 0) {
		/* Released while playing or before the sweep, under g_pin. */
		if (b->data->pinned) {
			b->data->pinned = 0;
			g_pinned_bytes -= b->data->size;
			g_st.pinned_bytes = g_pinned_bytes;
			data_unpin(b->data);
			g_st.unpins++;
		}
		g_st.live_bytes -= b->data->size;
		if (b->data->mem)
			gheap_free(b->data->mem);
		free(b->data);
	}
	gheap_free(b->guest);
	if (b->notify_guest)
		gheap_free(b->notify_guest);
	memset(b, 0, sizeof *b);
	g_st.live--;
}

static Buf *buf_new(void)
{
	for (int i = 0; i < MAX_BUFS; ++i)
		if (!g_bufs[i].used) {
			Buf *b = &g_bufs[i];
			memset(b, 0, sizeof *b);
			b->used = 1;
			b->refs = 1;
			b->guest = com_new(g_vtbl_buf, (uint32_t)i);
			if (++g_st.live > g_st.peak_live)
				g_st.peak_live = g_st.live;
			return b;
		}
	return NULL;
}
#endif

static Buf *buf_take_slot(uint32_t com, uint32_t *slot_out)
{
	for (int i = 0; i < MAX_BUFS; ++i)
		if (!g_bufs[i].used) {
			Buf *b = &g_bufs[i];

			memset(b, 0, sizeof(*b));
			b->used = 1;
			b->refs = 1;
			b->guest = com;
			if (++g_st.live > g_st.peak_live)
				g_st.peak_live = g_st.live;
			*slot_out = (uint32_t)i;
			return b;
		}
	return NULL;
}

/* WAVEFORMATEX: PCM (tag 1) only, 8/16 bit, 1/2 channels */
static int read_format(uint32_t w, Buf *b)
{
	if (!w || rd16(w) != 1)
		return 0;
	uint16_t ch = rd16(w + 2), bits = rd16(w + 14);
	uint32_t rate = rd32(w + 4);
	if ((ch != 1 && ch != 2) || (bits != 8 && bits != 16) || rate < 100 ||
	    rate > 200000)
		return 0;
	b->channels = ch, b->bits = bits, b->rate = b->freq = rate,
	b->block = (uint16_t)(ch * bits / 8);
	return 1;
}

/* --- IDirectSound8 -------------------------------------------------------------------------------------- */
static void DS_QueryInterface(Guest *g)
{
	wr32(ARG(2), 0);
	RET(E_NOINTERFACE, 3);
}
static void DS_AddRef(Guest *g)
{
	RET((uint32_t)++g_ds_refs, 1);
}
static void DS_Release(Guest *g)
{
	RET((uint32_t)(g_ds_refs > 0 ? --g_ds_refs : 0), 1);
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/* Each format the game makes, logged once: the mixer is tuned by them. */
static void format_seen(const Buf *f, const Data *data)
{
	static uint32_t seen[12];
	static unsigned int nseen;
	uint32_t key = f->rate << 8 | (uint32_t)f->channels << 6 | f->bits;
	unsigned int i = 0;

	while (i < nseen && seen[i] != key)
		++i;
	if (i < nseen || nseen == 12)
		return;
	seen[nseen++] = key;
	rt_log("[recomp] dsound: a buffer of %u Hz, %u channel(s), %u bits (%u KB) first made\n",
	       f->rate, (unsigned int)f->channels, (unsigned int)f->bits,
	       data->size >> 10);
}

/*
 * The format and the sample memory are read and made before g_mix, so no
 * guest page is touched with it held.
 */
static void DS_CreateSoundBuffer(Guest *g)
{
	uint32_t d = ARG(1);

	wr32(ARG(2), 0);
	if (ARG(3))
		RET(DSERR_NOAGGREGATION, 4);
	if (!d || rd32(d) < 20)
		RET(DSERR_INVALIDPARAM, 4);
	uint32_t flags = rd32(d + 4), bytes = rd32(d + 8), wfx = rd32(d + 16);
	const int primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
	uint32_t fail_tag = 0, fail_ch = 0, fail_bits = 0, fail_rate = 0;
	Data *data = NULL;
	Buf f;
	int good;

	memset(&f, 0, sizeof(f));
	good = primary ||
	       (read_format(wfx, &f) && bytes >= 4 && bytes <= 0x0FFFFFFFu);

	if (!good) {
		fail_tag = wfx ? rd16(wfx) : 0xFFFFu;
		fail_ch = wfx ? rd16(wfx + 2) : 0;
		fail_bits = wfx ? rd16(wfx + 14) : 0;
		fail_rate = wfx ? rd32(wfx + 4) : bytes;
	} else if (!primary) {
		data = (Data *)calloc(1, sizeof(Data));
		data->refs = 1;
		data->size = bytes - bytes % f.block;
		memsites_label("DirectSound buffers");
		data->mem = gheap_alloc(data->size, 1);
		memsites_label(NULL);
		if (f.bits == 8)
			memset(GUEST_PTR(data->mem), 0x80, data->size);
	}
	SDL_LockMutex(g_mix);
	Buf *b = buf_new();

	if (!b) {
		g_st.failed++;
		SDL_UnlockMutex(g_mix);
		if (data) {
			gheap_free(data->mem);
			free(data);
		}
		RET(DSERR_OUTOFMEMORY, 4);
	}
	b->flags = flags | DSBCAPS_LOCSOFTWARE;
	b->primary = primary;
	if (b->primary) {
		b->channels = 2, b->bits = 16, b->rate = b->freq = 22050,
		b->block = 4;
	} else if (!good) {
		g_st.failed++;
		g_st.fail_flags = flags;
		g_st.fail_tag = fail_tag;
		g_st.fail_ch = fail_ch;
		g_st.fail_bits = fail_bits;
		g_st.fail_rate = fail_rate;
		buf_free(b);
		SDL_UnlockMutex(g_mix);
		RET(bytes < 4 ? DSERR_INVALIDPARAM : DSERR_BADFORMAT, 4);
	} else {
		b->channels = f.channels, b->bits = f.bits,
		b->rate = b->freq = f.rate, b->block = f.block;
		b->data = data;
		g_st.live_bytes += data->size;
		if (data->size > g_st.largest)
			g_st.largest = data->size;
	}
	update_gain(b);
	uint32_t com = b->guest;

	g_st.made++;
	SDL_UnlockMutex(g_mix);
	wr32(ARG(2), com);
	if (g_direct && data)
		format_seen(&f, data);
	RET(DS_OK, 4);
}
#else
/* CreateSoundBuffer(pcDSBufferDesc, ppDSBuffer, pUnkOuter) */
static void DS_CreateSoundBuffer(Guest *g)
{
	uint32_t d = ARG(1);

	wr32(ARG(2), 0);
	if (ARG(3))
		RET(DSERR_NOAGGREGATION, 4);
	if (!d || rd32(d) < 20)
		RET(DSERR_INVALIDPARAM, 4);
	uint32_t flags = rd32(d + 4), bytes = rd32(d + 8), wfx = rd32(d + 16);
	const int primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
	uint32_t fail_tag = 0, fail_ch = 0, fail_bits = 0, fail_rate = 0;
	Data *data = NULL;
	uint32_t com = 0, slot = 0;
	Buf f;
	int good;

	memset(&f, 0, sizeof(f));
	good = primary ||
	       (read_format(wfx, &f) && bytes >= 4 && bytes <= 0x0FFFFFFFu);
	if (!good) {
		fail_tag = wfx ? rd16(wfx) : 0xFFFFu;
		fail_ch = wfx ? rd16(wfx + 2) : 0;
		fail_bits = wfx ? rd16(wfx + 14) : 0;
		fail_rate = wfx ? rd32(wfx + 4) : bytes;
	} else {
		if (!primary) {
			data = (Data *)calloc(1, sizeof(Data));
			if (!data)
				RET(DSERR_OUTOFMEMORY, 4);
			data->refs = 1;
			data->size = bytes - bytes % f.block;
			data->mem = gheap_alloc(data->size, 1);
			if (!data->mem) {
				free(data);
				RET(DSERR_OUTOFMEMORY, 4);
			}
			if (f.bits == 8)
				memset(GUEST_PTR(data->mem), 0x80, data->size);
		}
		com = gheap_alloc(8, 1);
		if (!com) {
			if (data) {
				gheap_free(data->mem);
				free(data);
			}
			RET(DSERR_OUTOFMEMORY, 4);
		}
	}
	int dropped = mix_lock();

	if (!good) {
		g_st.failed++;
		g_st.fail_flags = flags;
		g_st.fail_tag = fail_tag;
		g_st.fail_ch = fail_ch;
		g_st.fail_bits = fail_bits;
		g_st.fail_rate = fail_rate;
		mix_unlock(dropped);
		RET(bytes < 4 ? DSERR_INVALIDPARAM : DSERR_BADFORMAT, 4);
	}
	Buf *b = buf_take_slot(com, &slot);

	if (!b) {
		g_st.failed++;
		mix_unlock(dropped);
		gheap_free(com);
		if (data) {
			gheap_free(data->mem);
			free(data);
		}
		RET(DSERR_OUTOFMEMORY, 4);
	}
	b->flags = flags | DSBCAPS_LOCSOFTWARE;
	b->primary = primary;
	if (b->primary) {
		b->channels = 2;
		b->bits = 16;
		b->rate = b->freq = 22050;
		b->block = 4;
	} else {
		b->channels = f.channels;
		b->bits = f.bits;
		b->rate = b->freq = f.rate;
		b->block = f.block;
		b->data = data;
	}
	update_gain(b);
	g_st.made++;
	mix_unlock(dropped);
	wr32(com, g_vtbl_buf);
	wr32(com + 4, slot);
	wr32(ARG(2), com);
	RET(DS_OK, 4);
}
#endif

static void DS_GetCaps(Guest *g)
{
	uint32_t c = ARG(1);
	memset(GUEST_PTR(c + 4), 0, 92);
	wr32(c + 4,
	     0x00000F5Fu); /* primary and secondary mono/stereo/8/16-bit, continuous rate */
	wr32(c + 8, 100); /* dwMinSecondarySampleRate */
	wr32(c + 12, 200000); /* dwMaxSecondarySampleRate */
	wr32(c + 16, 1); /* dwPrimaryBuffers */
	RET(DS_OK, 2);
}

/* DuplicateSoundBuffer(pDSBufferOriginal, ppDSBufferDuplicate): the same samples, its own cursor */
static void DS_DuplicateSoundBuffer(Guest *g)
{
	uint32_t op = ARG(1), oi = buf_index(op);
	uint32_t com = gheap_alloc(8, 1), slot = 0;

	wr32(ARG(2), 0);
	if (!com)
		RET(DSERR_OUTOFMEMORY, 3);
	int dropped = mix_lock();
	Buf *o = buf_at(op, oi);
	Buf *b = o && !o->primary ? buf_take_slot(com, &slot) : NULL;

	if (!b) {
		mix_unlock(dropped);
		gheap_free(com);
		RET(DSERR_INVALIDPARAM, 3);
	}
	b->flags = o->flags;
	b->data = o->data;
	b->data->refs++;
	b->channels = o->channels;
	b->bits = o->bits;
	b->block = o->block;
	b->rate = o->rate;
	b->freq = o->freq;
	b->volume = o->volume;
	b->pan = o->pan;
	update_gain(b);
	g_st.dups++;
	mix_unlock(dropped);
	wr32(com, g_vtbl_buf);
	wr32(com + 4, slot);
	wr32(ARG(2), com);
	RET(DS_OK, 3);
}

static void DS_SetCooperativeLevel(Guest *g)
{
	RET(DS_OK, 3);
}
static void DS_Compact(Guest *g)
{
	RET(DS_OK, 1);
}

static void DS_GetSpeakerConfig(Guest *g)
{
	wr32(ARG(1), 0x00000004u); /* DSSPEAKER_STEREO */
	RET(DS_OK, 2);
}

static void DS_SetSpeakerConfig(Guest *g)
{
	RET(DS_OK, 2);
}
static void DS_Initialize(Guest *g)
{
	RET(DS_OK, 2);
}

/* --- IDirectSoundBuffer8 ---------------------------------------------------------------------------------- */
static int iid_is(uint32_t p, const uint8_t *iid)
{
	return !memcmp(GUEST_PTR(p), iid, 16);
}

static void DSB_QueryInterface(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self), iid = ARG(1);
	int want_buf = iid && (iid_is(iid, IID_IUnknown) ||
			       iid_is(iid, IID_IDirectSoundBuffer) ||
			       iid_is(iid, IID_IDirectSoundBuffer8));
	int want_notify = !want_buf && iid &&
			  iid_is(iid, IID_IDirectSoundNotify);
	uint32_t new_notify = 0, out = 0;

	if (want_notify) {
		Buf *b = buf_at(self, idx);

		if (b && !b->primary &&
		    (b->flags & DSBCAPS_CTRLPOSITIONNOTIFY) && !b->notify_guest)
			new_notify = com_new(g_vtbl_notify, idx);
	}
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);

	if (b && want_buf) {
		out = b->guest;
		b->refs++;
	} else if (b && want_notify && !b->primary &&
		   (b->flags & DSBCAPS_CTRLPOSITIONNOTIFY)) {
		if (!b->notify_guest && new_notify) {
			b->notify_guest = new_notify;
			new_notify = 0;
		}
		out = b->notify_guest;
		if (out)
			b->refs++;
	}
	mix_unlock(dropped);
	if (new_notify)
		gheap_free(new_notify);
	wr32(ARG(2), out);
	if (!out) {
		g_st.qi_missed++;
		g_st.qi_last = iid ? rd32(iid) : 0;
		RET(E_NOINTERFACE, 3);
	}
	RET(DS_OK, 3);
}

static void DSB_AddRef(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	uint32_t n = 0;

	if (b) {
		b->refs++;
		n = (uint32_t)b->refs;
	}
	mix_unlock(dropped);
	RET(n, 1);
}

static void DSB_Release(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_direct)
		SDL_LockMutex(g_pin);
	SDL_LockMutex(g_mix);
	Buf *b = buf_at(self, idx);
	uint32_t n = 0;

	if (b && (n = (uint32_t)--b->refs) == 0)
		buf_free(b);
	SDL_UnlockMutex(g_mix);
	if (g_direct)
		SDL_UnlockMutex(g_pin);
	RET(n, 1);
#else
	Data *free_data = NULL;
	uint32_t free_mem = 0, free_guest = 0, free_notify = 0;
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	uint32_t n = 0;

	if (b) {
		b->refs--;
		n = (uint32_t)b->refs;
		if (n == 0) {
			if (b->data && --b->data->refs == 0) {
				free_data = b->data;
				free_mem = b->data->mem;
			}
			free_guest = b->guest;
			free_notify = b->notify_guest;
			memset(b, 0, sizeof(*b));
			g_st.live--;
		}
	}
	mix_unlock(dropped);
	if (free_mem)
		gheap_free(free_mem);
	free(free_data);
	if (free_guest)
		gheap_free(free_guest);
	if (free_notify)
		gheap_free(free_notify);
	RET(n, 1);
#endif
}

static void DSB_GetCaps(Guest *g)
{
	Buf *b = buf(ARG(0));
	if (!b)
		RET(DSERR_INVALIDPARAM, 2);
	wr32(ARG(1) + 4, b->flags);
	wr32(ARG(1) + 8, b->data ? b->data->size : 0);
	wr32(ARG(1) + 12, 0);
	wr32(ARG(1) + 16, 0);
	RET(DS_OK, 2);
}

/* GetCurrentPosition(pdwCurrentPlayCursor, pdwCurrentWriteCursor) */
static void DSB_GetCurrentPosition(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
	uint32_t p_play = ARG(1), p_write = ARG(2);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	uint32_t play = 0, write = 0;
	int ok = b != NULL;

	if (b && b->data && b->data->size) {
		play = cursor_bytes(b);
		write = play;
		if (b->playing) {
			uint32_t lead =
				(b->freq * WRITE_LEAD_MS / 1000) * b->block;
			write = (play + lead) % b->data->size;
		}
	}
	mix_unlock(dropped);
	if (p_play)
		wr32(p_play, play);
	if (p_write)
		wr32(p_write, write);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 3);
}

/* GetFormat(pwfxFormat, dwSizeAllocated, pdwSizeWritten) */
static void DSB_GetFormat(Guest *g)
{
	Buf *b = buf(ARG(0));
	if (!b)
		RET(DSERR_INVALIDPARAM, 4);
	if (ARG(3))
		wr32(ARG(3), 18);
	if (ARG(1) && ARG(2) >= 16) {
		uint32_t w = ARG(1);
		wr16(w, 1);
		wr16(w + 2, b->channels);
		wr32(w + 4, b->rate);
		wr32(w + 8, b->rate * b->block);
		wr16(w + 12, b->block);
		wr16(w + 14, b->bits);
		if (ARG(2) >= 18)
			wr16(w + 16, 0);
	}
	RET(DS_OK, 4);
}

static void DSB_GetVolume(Guest *g)
{
	Buf *b = buf(ARG(0));
	wr32(ARG(1), b ? (uint32_t)b->volume : 0);
	RET(b ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_GetPan(Guest *g)
{
	Buf *b = buf(ARG(0));
	wr32(ARG(1), b ? (uint32_t)b->pan : 0);
	RET(b ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_GetFrequency(Guest *g)
{
	Buf *b = buf(ARG(0));
	wr32(ARG(1), b ? b->freq : 0);
	RET(b ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_GetStatus(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self), p_out = ARG(1);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	uint32_t s = b && b->playing ?
			     DSBSTATUS_PLAYING |
				     (b->looping ? DSBSTATUS_LOOPING : 0) :
			     0;
	int ok = b != NULL;

	mix_unlock(dropped);
	wr32(p_out, s);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 2);
}

/* Lock(dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2, pdwAudioBytes2, dwFlags) */
static void DSB_Lock(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
	uint32_t off = ARG(1), n = ARG(2), flags = ARG(7);
	Buf *b = buf_at(self, idx);

	if (!b || b->primary || !b->data) {
		g_st.lock_failed++;
		RET(DSERR_INVALIDCALL, 8);
	}
	if (flags & DSBLOCK_FROMWRITECURSOR) {
		int dropped = mix_lock();

		b = buf_at(self, idx);
		if (b && !b->primary && b->data && b->data->size) {
			off = cursor_bytes(b);
			if (b->playing)
				off = (off + (b->freq * WRITE_LEAD_MS / 1000) *
						     b->block) %
				      b->data->size;
		}
		mix_unlock(dropped);
		b = buf_at(self, idx);
		if (!b || b->primary || !b->data) {
			g_st.lock_failed++;
			RET(DSERR_INVALIDCALL, 8);
		}
	}
	uint32_t size = b->data->size;
	if (flags & DSBLOCK_ENTIREBUFFER)
		n = size;
	if (off >= size || n > size || !n) {
		g_st.lock_failed++;
		RET(DSERR_INVALIDPARAM, 8);
	}
	uint32_t first = n < size - off ? n : size - off;
	wr32(ARG(3), b->data->mem + off);
	wr32(ARG(4), first);
	if (ARG(5))
		wr32(ARG(5), n > first ? b->data->mem : 0);
	if (ARG(6))
		wr32(ARG(6), n - first);
	RET(DS_OK, 8);
}

/* Play(dwReserved1, dwPriority, dwFlags) */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * The direct output pins the buffer's pages before it plays, on this
 * thread and without g_mix, since the pin may wait for the card. g_pin
 * keeps any unpin or release out meanwhile.
 */
static void play_direct(Guest *g, uint32_t self, uint32_t idx, uint32_t flags)
{
	SDL_LockMutex(g_pin);
	SDL_LockMutex(g_mix);
	Buf *b = buf_at(self, idx);
	Data *d = b && !b->primary && b->data && b->data->mem &&
				  !b->data->pinned ?
			  b->data :
			  NULL;

	if (d && g_pinned_bytes + d->size > g_pin_cap) {
		g_st.pin_refused++;
		d = NULL;
	}
	uint32_t mem = d ? d->mem : 0, size = d ? d->size : 0;

	SDL_UnlockMutex(g_mix);
	int ok = d ? pin_range(mem, size) : 0;

	SDL_LockMutex(g_mix);
	if (d && ok) {
		d->pinned = 1;
		g_pinned_bytes += size;
		g_st.pinned_bytes = g_pinned_bytes;
		if (g_pinned_bytes > g_st.pinned_peak)
			g_st.pinned_peak = g_pinned_bytes;
		g_st.pins++;
	} else if (d) {
		g_st.pin_refused++;
		/* The pages pinned before the one that failed. */
		data_unpin(d);
	}
	if (b) {
		b->playing = 1;
		b->looping = (flags & DSBPLAY_LOOPING) != 0;
		g_st.plays++;
	}
	SDL_UnlockMutex(g_mix);
	SDL_UnlockMutex(g_pin);
	RET(b ? DS_OK : DSERR_INVALIDPARAM, 4);
}

#endif
static void DSB_Play(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self), flags = ARG(3);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_direct) {
		play_direct(g, self, idx, flags);
		return;
	}
#endif
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b) {
		b->playing = 1;
		b->looping = (flags & DSBPLAY_LOOPING) != 0;
		g_st.plays++;
	}
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 4);
}

static void DSB_SetCurrentPosition(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self), pos = ARG(1);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b && b->data && pos < b->data->size)
		b->pos = (uint64_t)(pos / b->block) << 32;
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 2);
}

/* the primary buffer's format is the output's business, not ours: accepted and remembered */
static void DSB_SetFormat(Guest *g)
{
	Buf *b = buf(ARG(0));
	if (!b || !b->primary)
		RET(DSERR_INVALIDCALL, 2);
	Buf tmp = *b;
	if (!read_format(ARG(1), &tmp))
		RET(DSERR_BADFORMAT, 2);
	b->channels = tmp.channels, b->bits = tmp.bits,
	b->rate = b->freq = tmp.rate, b->block = tmp.block;
	RET(DS_OK, 2);
}

static void DSB_SetVolume(Guest *g)
{
	int32_t v = (int32_t)ARG(1);
	if (v > 0 || v < -10000)
		RET(DSERR_INVALIDPARAM, 2);
	uint32_t self = ARG(0), idx = buf_index(self);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b) {
		b->volume = v;
		update_gain(b);
		if (b->primary)
			g_master = db_gain(v);
	}
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_SetPan(Guest *g)
{
	int32_t p = (int32_t)ARG(1);
	if (p > 10000 || p < -10000)
		RET(DSERR_INVALIDPARAM, 2);
	uint32_t self = ARG(0), idx = buf_index(self);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b) {
		b->pan = p;
		update_gain(b);
	}
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_SetFrequency(Guest *g)
{
	uint32_t f = ARG(1);
	if (f && (f < 100 || f > 200000))
		RET(DSERR_INVALIDPARAM, 2);
	uint32_t self = ARG(0), idx = buf_index(self);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b && !b->primary)
		b->freq = f ? f : b->rate; /* DSBFREQUENCY_ORIGINAL */
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 2);
}

static void DSB_Stop(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);
	int ok = b != NULL;

	if (b && b->playing) {
		b->playing = 0;
		notify_stop(b);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
		/* Its pages are let go from the pump. */
		g_sweep = 1;
#endif
	}
	mix_unlock(dropped);
	RET(ok ? DS_OK : DSERR_INVALIDPARAM, 1);
}

static void DSB_Unlock(Guest *g)
{
	RET(buf(ARG(0)) ? DS_OK : DSERR_INVALIDPARAM, 5);
}
static void DSB_Restore(Guest *g)
{
	RET(DS_OK, 1);
}

/* --- IDirectSoundNotify: shares the buffer's reference count ------------------------------------------------ */
/* SetNotificationPositions(dwPositionNotifies, pcPositionNotifies): DSBPOSITIONNOTIFY {offset, event} */
static void DSN_SetNotificationPositions(Guest *g)
{
	uint32_t self = ARG(0), idx = buf_index(self);
	uint32_t n = ARG(1), p = ARG(2);
	/* Read before g_mix. */
	uint32_t off[MAX_NOTIFY], ev[MAX_NOTIFY];

	for (uint32_t i = 0; p && i < n && i < MAX_NOTIFY; ++i) {
		off[i] = rd32(p + 8 * i);
		ev[i] = rd32(p + 8 * i + 4);
	}
	int dropped = mix_lock();
	Buf *b = buf_at(self, idx);

	if (!b || b->playing || n > MAX_NOTIFY) {
		uint32_t err = b && b->playing ? DSERR_INVALIDCALL :
						 DSERR_INVALIDPARAM;

		g_st.notify_refused++;
		mix_unlock(dropped);
		RET(err, 3);
	}
	b->nnotify = n;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	b->pend_n = 0;
	/* A handle's bit 0 is 0 (kobj.c's are 0x100 + 4n): it marks pending. */
	for (uint32_t i = 0; i < n; ++i) {
		b->notify_off[i] = off[i];
		b->notify_ev[i] = ev[i] & ~1u;
	}
#else
	for (uint32_t i = 0; i < n; ++i) {
		b->notify_off[i] = off[i];
		b->notify_ev[i] = ev[i];
	}
#endif
	mix_unlock(dropped);
	RET(DS_OK, 3);
}

/* --- entry point and registration ---------------------------------------------------------------------------- */
/* DirectSoundCreate8(pcGuidDevice, ppDS8, pUnkOuter): ordinal 11 */
static void sh_DirectSoundCreate8(Guest *g)
{
	wr32(ARG(1), 0);
	if (ARG(2))
		RET(DSERR_NOAGGREGATION, 3);
	if (!g_mix)
		g_mix = SDL_CreateMutex();
	if (!audio_open())
		RET(DSERR_NODRIVER, 3);
	if (!g_ds)
		g_ds = com_new(g_vtbl_ds, 0);
	g_ds_refs++;
	wr32(ARG(1), g_ds);
	RET(DS_OK, 3);
}

#define S(i, m, f) { "dsound.dll", i "::" m, f }
static const ShimDef DSOUND[] = {
	{ "dsound.dll", "#11", sh_DirectSoundCreate8 },
	{ "dsound.dll", "DirectSoundCreate8", sh_DirectSoundCreate8 },
	S("IDirectSound8", "QueryInterface", DS_QueryInterface),
	S("IDirectSound8", "AddRef", DS_AddRef),
	S("IDirectSound8", "Release", DS_Release),
	S("IDirectSound8", "CreateSoundBuffer", DS_CreateSoundBuffer),
	S("IDirectSound8", "GetCaps", DS_GetCaps),
	S("IDirectSound8", "DuplicateSoundBuffer", DS_DuplicateSoundBuffer),
	S("IDirectSound8", "SetCooperativeLevel", DS_SetCooperativeLevel),
	S("IDirectSound8", "Compact", DS_Compact),
	S("IDirectSound8", "GetSpeakerConfig", DS_GetSpeakerConfig),
	S("IDirectSound8", "SetSpeakerConfig", DS_SetSpeakerConfig),
	S("IDirectSound8", "Initialize", DS_Initialize),
	S("IDirectSoundBuffer8", "QueryInterface", DSB_QueryInterface),
	S("IDirectSoundBuffer8", "AddRef", DSB_AddRef),
	S("IDirectSoundBuffer8", "Release", DSB_Release),
	S("IDirectSoundBuffer8", "GetCaps", DSB_GetCaps),
	S("IDirectSoundBuffer8", "GetCurrentPosition", DSB_GetCurrentPosition),
	S("IDirectSoundBuffer8", "GetFormat", DSB_GetFormat),
	S("IDirectSoundBuffer8", "GetVolume", DSB_GetVolume),
	S("IDirectSoundBuffer8", "GetPan", DSB_GetPan),
	S("IDirectSoundBuffer8", "GetFrequency", DSB_GetFrequency),
	S("IDirectSoundBuffer8", "GetStatus", DSB_GetStatus),
	S("IDirectSoundBuffer8", "Lock", DSB_Lock),
	S("IDirectSoundBuffer8", "Play", DSB_Play),
	S("IDirectSoundBuffer8", "SetCurrentPosition", DSB_SetCurrentPosition),
	S("IDirectSoundBuffer8", "SetFormat", DSB_SetFormat),
	S("IDirectSoundBuffer8", "SetVolume", DSB_SetVolume),
	S("IDirectSoundBuffer8", "SetPan", DSB_SetPan),
	S("IDirectSoundBuffer8", "SetFrequency", DSB_SetFrequency),
	S("IDirectSoundBuffer8", "Stop", DSB_Stop),
	S("IDirectSoundBuffer8", "Unlock", DSB_Unlock),
	S("IDirectSoundBuffer8", "Restore", DSB_Restore),
	S("IDirectSoundNotify", "QueryInterface", DSB_QueryInterface),
	S("IDirectSoundNotify", "AddRef", DSB_AddRef),
	S("IDirectSoundNotify", "Release", DSB_Release),
	S("IDirectSoundNotify", "SetNotificationPositions",
	  DSN_SetNotificationPositions),
	{ NULL, NULL, NULL },
};

static const char *const kDS8[] = { "QueryInterface",
				    "AddRef",
				    "Release",
				    "CreateSoundBuffer",
				    "GetCaps",
				    "DuplicateSoundBuffer",
				    "SetCooperativeLevel",
				    "Compact",
				    "GetSpeakerConfig",
				    "SetSpeakerConfig",
				    "Initialize",
				    "VerifyCertification",
				    NULL };
static const char *const kDSB8[] = { "QueryInterface",
				     "AddRef",
				     "Release",
				     "GetCaps",
				     "GetCurrentPosition",
				     "GetFormat",
				     "GetVolume",
				     "GetPan",
				     "GetFrequency",
				     "GetStatus",
				     "Initialize",
				     "Lock",
				     "Play",
				     "SetCurrentPosition",
				     "SetFormat",
				     "SetVolume",
				     "SetPan",
				     "SetFrequency",
				     "Stop",
				     "Unlock",
				     "Restore",
				     "SetFX",
				     "AcquireResources",
				     "GetObjectInPath",
				     NULL };
static const char *const kNotify[] = { "QueryInterface", "AddRef", "Release",
				       "SetNotificationPositions", NULL };

static uint32_t make_vtbl(const char *iface, const char *const *names)
{
	uint32_t n = 0;
	while (names[n])
		n++;
	uint32_t v = gheap_alloc(4 * n, 1);
	char full[96];
	for (uint32_t i = 0; i < n; ++i) {
		SDL_snprintf(full, sizeof full, "%s::%s", iface, names[i]);
		wr32(v + 4 * i, thunk_for("dsound.dll", full));
	}
	return v;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
unsigned int dsound_missed(void)
{
	return __atomic_load_n(&g_missed, __ATOMIC_RELAXED);
}

#endif
void dsound_stats(DsStats *out)
{
	int dropped = mix_lock();

	*out = g_st;
	mix_unlock(dropped);
}

void dsound_report(void)
{
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	direct_sweep();
#endif
#if !defined(__SWITCH__)
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("FFXI_AUDIO_STATS");
		on = e && *e && *e != '0';
	}
	if (!on)
		return;
#endif
	static uint64_t last;
	static DsStats was;
	uint64_t now = rt_monotonic_ns();
	if (!g_mix || now - last < 10000000000ull)
		return;
	last = now;
	DsStats s;
	dsound_stats(&s);
	uint32_t prio[K32_PRIO_LEVELS];
	k32_thread_priorities(prio);
	if (!memcmp(&s, &was, sizeof s) && !s.live)
		return;
	was = s;
	rt_log("[dsound] buffers made %u dup %u failed %u live %u peak %u; plays %u peak playing %u; lock failed %u;"
	       " notifies %u refused %u; QI missed %u (last %08x); last refused tag %u ch %u bits %u rate %u flags %x;"
	       " SetThreadPriority idle/-2/-1/0/1/2/crit/other %u/%u/%u/%u/%u/%u/%u/%u\n",
	       s.made, s.dups, s.failed, s.live, s.peak_live, s.plays,
	       s.peak_playing, s.lock_failed, s.notifies, s.notify_refused,
	       s.qi_missed, s.qi_last, s.fail_tag, s.fail_ch, s.fail_bits,
	       s.fail_rate, s.fail_flags, prio[0], prio[1], prio[2], prio[3],
	       prio[4], prio[5], prio[6], prio[7]);
}

void dsound_init(void)
{
	user32_pump_hook = dsound_report;
	thunk_register(DSOUND);
}

void dsound_setup(void)
{
	g_vtbl_ds = make_vtbl("IDirectSound8", kDS8);
	g_vtbl_buf = make_vtbl("IDirectSoundBuffer8", kDSB8);
	g_vtbl_notify = make_vtbl("IDirectSoundNotify", kNotify);
}
