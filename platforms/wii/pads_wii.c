#include "pads_wii.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>

#include "app_wii.h"

/* Our button bits must be libogc's: any difference shows in the XOR. */
_Static_assert(!((XI_WM_A ^ WPAD_BUTTON_A) | (XI_WM_B ^ WPAD_BUTTON_B) |
		 (XI_WM_1 ^ WPAD_BUTTON_1) | (XI_WM_2 ^ WPAD_BUTTON_2) |
		 (XI_WM_PLUS ^ WPAD_BUTTON_PLUS) |
		 (XI_WM_MINUS ^ WPAD_BUTTON_MINUS) |
		 (XI_WM_HOME ^ WPAD_BUTTON_HOME) | (XI_WM_UP ^ WPAD_BUTTON_UP) |
		 (XI_WM_DOWN ^ WPAD_BUTTON_DOWN) |
		 (XI_WM_LEFT ^ WPAD_BUTTON_LEFT) |
		 (XI_WM_RIGHT ^ WPAD_BUTTON_RIGHT)),
	       "the Remote's button bits are libogc's");
_Static_assert(!((XI_CC_A ^ WPAD_CLASSIC_BUTTON_A) |
		 (XI_CC_B ^ WPAD_CLASSIC_BUTTON_B) |
		 (XI_CC_X ^ WPAD_CLASSIC_BUTTON_X) |
		 (XI_CC_Y ^ WPAD_CLASSIC_BUTTON_Y) |
		 (XI_CC_L ^ WPAD_CLASSIC_BUTTON_FULL_L) |
		 (XI_CC_R ^ WPAD_CLASSIC_BUTTON_FULL_R) |
		 (XI_CC_ZL ^ WPAD_CLASSIC_BUTTON_ZL) |
		 (XI_CC_ZR ^ WPAD_CLASSIC_BUTTON_ZR) |
		 (XI_CC_PLUS ^ WPAD_CLASSIC_BUTTON_PLUS) |
		 (XI_CC_MINUS ^ WPAD_CLASSIC_BUTTON_MINUS) |
		 (XI_CC_HOME ^ WPAD_CLASSIC_BUTTON_HOME) |
		 (XI_CC_UP ^ WPAD_CLASSIC_BUTTON_UP) |
		 (XI_CC_DOWN ^ WPAD_CLASSIC_BUTTON_DOWN) |
		 (XI_CC_LEFT ^ WPAD_CLASSIC_BUTTON_LEFT) |
		 (XI_CC_RIGHT ^ WPAD_CLASSIC_BUTTON_RIGHT)),
	       "the Classic Controller's button bits are libogc's");

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct XiPadIr g_ir[WPAD_MAX_WIIMOTES];
/* The pointer's format was asked for on every channel. */
static int g_preset;
static struct XiPadGrace g_grace[WPAD_MAX_WIIMOTES];
static uint64_t g_home_since;
static uint32_t g_home_ms;
static int g_gc_start;
static uint32_t g_ir_log_ms;
/* The game's reads: how many, their time and the longest, in ticks. */
static uint32_t g_polls, g_max;
static uint64_t g_ticks;

/* Lines noted under the lock and logged after it. */
#define NOTES 2
struct notes {
	char line[NOTES][200];
	int n;
};

static void note(struct notes *n, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void note(struct notes *n, const char *fmt, ...)
{
	va_list ap;

	if (n->n >= NOTES)
		return;
	va_start(ap, fmt);
	vsnprintf(n->line[n->n++], sizeof(n->line[0]), fmt, ap);
	va_end(ap);
}

/* FFXI_WII_PAD_LOG=1: the pointer's state once a second. */
static int pad_log(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_PAD_LOG");

		on = e && *e && *e != '0';
	}
	return on;
}

/* FFXI_WII_PAD=0: no controller, and the Remotes stay buttons only. */
static int pads_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_PAD");

		on = !(e && e[0] == '0');
	}
	return on;
}

/*
 * The pointer's format, from the watchdog's scan. Asked for on every
 * channel at once, so libogc turns each Remote's camera on as it connects,
 * before a Classic Controller's handshake.
 */
static void ir_preset(struct notes *n)
{
	static int tries;
	s32 f = WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
	s32 v = WPAD_SetVRes(WPAD_CHAN_ALL, (u32)XI_PAD_IR_W, (u32)XI_PAD_IR_H);

	g_preset = f == WPAD_ERR_NONE && v == WPAD_ERR_NONE;
	if (g_preset || !tries++)
		note(n,
		     "[wii] controls: the pointer's format asked for on every channel (WPAD_SetDataFormat %d, SetVRes %d)%s",
		     (int)f, (int)v,
		     g_preset ? "" : ": failed, again at every scan");
}

static void ir_check(int chan, const WPADData *d, u32 type, uint32_t now_ms,
		     struct notes *n)
{
	struct XiPadIr *ir = &g_ir[chan];
	int irrep = (d->data_present & WPAD_DATA_IR) != 0;
	int a = xi_pad_ir_step(ir, g_preset, (int)type, irrep, now_ms);
	s32 f = WPAD_ERR_NONE, v = WPAD_ERR_NONE;
	char err[64] = "";

	if (a == XI_PAD_IR_SET_ON) {
		f = WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC_IR);
		v = WPAD_SetVRes(chan, (u32)XI_PAD_IR_W, (u32)XI_PAD_IR_H);
	} else if (a == XI_PAD_IR_SET_OFF) {
		f = WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC);
	}
	if (f != WPAD_ERR_NONE || v != WPAD_ERR_NONE)
		snprintf(err, sizeof(err),
			 ": WPAD_SetDataFormat %d, SetVRes %d", (int)f, (int)v);
	else if (a != XI_PAD_IR_SET_OFF)
		return;
	note(n,
	     "[wii] controls: Wii Remote %d's pointer %s (%s; re-arm %d of %d)%s",
	     chan + 1,
	     a == XI_PAD_IR_SET_OFF ? "turned off, to be turned on again" :
				      "turned on",
	     !ir->rearms		  ? "first seen" :
	     ir->why == XI_PAD_IR_WHY_EXP ? "its extension changed" :
					    "no IR in its reports",
	     ir->rearms, XI_PAD_IR_REARMS, err);
}

static void ir_log(const WPADData *d, u32 type, struct notes *n)
{
	const struct XiPadIr *ir = &g_ir[0];

	note(n,
	     "[wii] pointer: Wii Remote 1 format %s, its reports %s IR, extension %d, sensor bar %s, dots %d, on the TV %d at (%.0f, %.0f), re-arms %d",
	     ir->phase == XI_PAD_IR_ON	? "on" :
	     ir->phase == XI_PAD_IR_OFF ? "off (re-arming)" :
					  "unset",
	     (d->data_present & WPAD_DATA_IR) ? "carry" : "carry no", (int)type,
	     d->ir.raw_valid ? "seen" : "not seen", (int)d->ir.num_dots,
	     d->ir.valid, (double)d->ir.x, (double)d->ir.y, ir->rearms);
}

static void reading(const WPADData *d, u32 type, int ir_on, struct XiPadIn *r)
{
	r->connected = 1;
	r->classic = type == WPAD_EXP_CLASSIC &&
		     d->exp.type == WPAD_EXP_CLASSIC;
	r->buttons = d->btns_h;
	if (r->classic) {
		r->lang = d->exp.classic.ljs.ang;
		r->lmag = d->exp.classic.ljs.mag;
		r->rang = d->exp.classic.rjs.ang;
		r->rmag = d->exp.classic.rjs.mag;
	}
	r->ir_valid = ir_on && d->ir.valid;
	r->ir_x = d->ir.x;
	r->ir_y = d->ir.y;
}

static void note_home(int home, uint64_t now)
{
	uint32_t ms;

	if (!home) {
		g_home_since = 0;
		ms = 0;
	} else if (!g_home_since) {
		/* At least 1, so a hold of 0 ms answers at once. */
		g_home_since = now;
		ms = 1;
	} else {
		ms = (uint32_t)ticks_to_millisecs(now - g_home_since) + 1u;
	}
	__atomic_store_n(&g_home_ms, ms, __ATOMIC_RELAXED);
}

void xi_wii_pads_scan(struct XiPadIn *in)
{
	uint64_t t0 = gettime();
	uint32_t now_ms = (uint32_t)ticks_to_millisecs(t0);
	int wd = !in && pads_on();
	int home = 0, log_now;
	struct notes n = { .n = 0 };
	uint64_t now;

	pthread_mutex_lock(&g_lock);
	WPAD_ScanPads();
	if (!in) {
		PAD_ScanPads();
		__atomic_store_n(&g_gc_start,
				 (PAD_ButtonsHeld(0) & PAD_BUTTON_START) != 0,
				 __ATOMIC_RELAXED);
	}
	if (wd && !g_preset)
		ir_preset(&n);
	log_now = wd && pad_log() && now_ms - g_ir_log_ms >= 1000u;
	if (log_now)
		g_ir_log_ms = now_ms;
	for (int chan = 0; chan < WPAD_MAX_WIIMOTES; ++chan) {
		u32 type = 0;
		s32 res = WPAD_Probe(chan, &type);
		const WPADData *d = res == WPAD_ERR_NONE ? WPAD_Data(chan) :
							   NULL;
		struct XiPadIn r;

		if (d && d->err != WPAD_ERR_NONE) {
			res = d->err;
			d = NULL;
		}
		memset(&r, 0, sizeof(r));
		if (d) {
			if (wd)
				ir_check(chan, d, type, now_ms, &n);
			if (log_now && chan == 0)
				ir_log(d, type, &n);
			reading(d, type, g_ir[chan].phase == XI_PAD_IR_ON, &r);
		}
		xi_pad_grace(&g_grace[chan], d != NULL,
			     res == WPAD_ERR_NOT_READY ||
				     res == WPAD_ERR_TRANSFER,
			     now_ms, &r);
		if (!r.connected)
			xi_pad_ir_gone(&g_ir[chan]);
		else if (log_now && chan == 0 && !d)
			note(&n,
			     "[wii] pointer: Wii Remote 1 not ready (WPAD %d)",
			     (int)res);
		home |= xi_pad_home(&r);
		if (chan == 0 && in)
			*in = r;
	}
	now = gettime();
	note_home(home, now);
	if (in) {
		uint64_t t = now - t0;

		++g_polls;
		g_ticks += t;
		if (t > g_max)
			g_max = (uint32_t)t;
	}
	pthread_mutex_unlock(&g_lock);
	for (int i = 0; i < n.n; ++i)
		xi_logf("%s", n.line[i]);
}

uint32_t xi_wii_pads_home_ms(void)
{
	return __atomic_load_n(&g_home_ms, __ATOMIC_RELAXED);
}

int xi_wii_pads_gc_start(void)
{
	return __atomic_load_n(&g_gc_start, __ATOMIC_RELAXED);
}

void xi_wii_pads_cost(uint32_t *polls, uint64_t *ticks, uint32_t *max_ticks)
{
	pthread_mutex_lock(&g_lock);
	*polls = g_polls;
	*ticks = g_ticks;
	*max_ticks = g_max;
	pthread_mutex_unlock(&g_lock);
}
