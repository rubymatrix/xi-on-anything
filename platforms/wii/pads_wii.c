#include "pads_wii.h"

#include <pthread.h>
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
static void ir_preset(void)
{
	static int tries;
	s32 f = WPAD_SetDataFormat(WPAD_CHAN_ALL, WPAD_FMT_BTNS_ACC_IR);
	s32 v = WPAD_SetVRes(WPAD_CHAN_ALL, (u32)XI_PAD_IR_W, (u32)XI_PAD_IR_H);

	g_preset = f == WPAD_ERR_NONE && v == WPAD_ERR_NONE;
	if (!g_preset && !tries++)
		xi_logf("[wii] controls: no pointer format (%d, %d), trying again",
			(int)f, (int)v);
}

static void ir_check(int chan, const WPADData *d, u32 type, uint32_t now_ms)
{
	int irrep = (d->data_present & WPAD_DATA_IR) != 0;
	int a = xi_pad_ir_step(&g_ir[chan], g_preset, (int)type, irrep, now_ms);

	if (a == XI_PAD_IR_SET_ON) {
		WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC_IR);
		WPAD_SetVRes(chan, (u32)XI_PAD_IR_W, (u32)XI_PAD_IR_H);
	} else if (a == XI_PAD_IR_SET_OFF) {
		WPAD_SetDataFormat(chan, WPAD_FMT_BTNS_ACC);
	}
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
	int home = 0;

	pthread_mutex_lock(&g_lock);
	WPAD_ScanPads();
	if (!in) {
		PAD_ScanPads();
		__atomic_store_n(&g_gc_start,
				 (PAD_ButtonsHeld(0) & PAD_BUTTON_START) != 0,
				 __ATOMIC_RELAXED);
	}
	if (wd && !g_preset)
		ir_preset();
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
				ir_check(chan, d, type, now_ms);
			reading(d, type, g_ir[chan].phase == XI_PAD_IR_ON, &r);
		}
		xi_pad_grace(&g_grace[chan], d != NULL,
			     res == WPAD_ERR_NOT_READY ||
				     res == WPAD_ERR_TRANSFER,
			     now_ms, &r);
		if (!r.connected)
			xi_pad_ir_gone(&g_ir[chan]);
		home |= xi_pad_home(&r);
		if (chan == 0 && in)
			*in = r;
	}
	note_home(home, gettime());
	pthread_mutex_unlock(&g_lock);
}

uint32_t xi_wii_pads_home_ms(void)
{
	return __atomic_load_n(&g_home_ms, __ATOMIC_RELAXED);
}

int xi_wii_pads_gc_start(void)
{
	return __atomic_load_n(&g_gc_start, __ATOMIC_RELAXED);
}
