/*
 * The Wii's controllers as the SDL gamepad and mouse the game reads. A pure
 * mapping from one reading of Wii Remote 1 (and a Classic Controller on it)
 * to the gamepad and the mouse, plus what it keeps between readings. No
 * libogc calls: pads_wii.c reads WPAD and sdl_wii.c hands the result on.
 *
 * The Classic Controller is the PC client's gamepad, laid out as on the
 * Switch: A confirms (SDL's south), B cancels (east), X and Y by position,
 * + Start, - Back, HOME Guide, L and R the shoulders, ZL and ZR the
 * triggers. It has no stick presses, so the Remote's 1 and 2 stand in.
 *
 * The Remote's pointer is the mouse. It moves the cursor only past a hand's
 * tremor, so the game's own moves of the cursor stay. A is the left button,
 * B the right, + and - the wheel and the D-pad the gamepad's D-pad. HOME
 * held on any controller is the way out (main_wii.c).
 */
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#include <SDL3/SDL_gamepad.h>

/* libogc's WPAD button bits. pads_wii.c checks they match. */
enum {
	XI_WM_2 = 0x0001,
	XI_WM_1 = 0x0002,
	XI_WM_B = 0x0004,
	XI_WM_A = 0x0008,
	XI_WM_MINUS = 0x0010,
	XI_WM_HOME = 0x0080,
	XI_WM_LEFT = 0x0100,
	XI_WM_RIGHT = 0x0200,
	XI_WM_DOWN = 0x0400,
	XI_WM_UP = 0x0800,
	XI_WM_PLUS = 0x1000,
};
#define XI_CC_UP (0x0001u << 16)
#define XI_CC_LEFT (0x0002u << 16)
#define XI_CC_ZR (0x0004u << 16)
#define XI_CC_X (0x0008u << 16)
#define XI_CC_A (0x0010u << 16)
#define XI_CC_Y (0x0020u << 16)
#define XI_CC_B (0x0040u << 16)
#define XI_CC_ZL (0x0080u << 16)
#define XI_CC_R (0x0200u << 16)
#define XI_CC_PLUS (0x0400u << 16)
#define XI_CC_HOME (0x0800u << 16)
#define XI_CC_MINUS (0x1000u << 16)
#define XI_CC_L (0x2000u << 16)
#define XI_CC_DOWN (0x4000u << 16)
#define XI_CC_RIGHT (0x8000u << 16)

/* The pointer's units (WPAD_SetVRes) and a hand's tremor in them. */
#define XI_PAD_IR_W 640.0f
#define XI_PAD_IR_H 480.0f
#define XI_PAD_JITTER 3.0f

struct XiPadIn {
	int connected;
	/* A Classic Controller is on it: buttons' high half and the sticks. */
	int classic;
	uint32_t buttons;
	/* The sticks as wiiuse gives them: degrees clockwise from up, 0..1. */
	float lang, lmag;
	float rang, rmag;
	/* The pointer is on the screen, in XI_PAD_IR units. */
	int ir_valid;
	float ir_x, ir_y;
};

/*
 * Where the game's picture is on the TV, in the pointer's units: all of it
 * (pic_w 0), or a 4:3 picture pillarboxed on a 16:9 TV, whose bars are off
 * the picture.
 */
struct XiPadView {
	/* The game's client: 640 x 480, or 850 x 480 at 16:9. */
	float w, h;
	float pic_x, pic_w;
};
/* xiwl's pillarbox: the middle three quarters. */
#define XI_PAD_PILLAR_X 80.0f
#define XI_PAD_PILLAR_W 480.0f

struct XiPadOut {
	int connected;
	/* Bit n is SDL_GamepadButton n. */
	uint32_t buttons;
	int16_t axes[SDL_GAMEPAD_AXIS_COUNT];
	/* The cursor moves to mx, my, in the client's pixels. */
	int move;
	float mx, my;
	int left, right;
	/* Wheel notches this reading, up positive. */
	int wheel;
};

struct XiPadState {
	uint32_t buttons;
	int ir_was;
	/* Where the pointer last moved the cursor, in XI_PAD_IR units. */
	float ax, ay;
};

/* A Classic stick as SDL's two axes, y down, with a small dead zone. */
static inline void xi_pad_stick(float ang, float mag, int16_t *x, int16_t *y)
{
	/* Written this way to catch NaN too. */
	if (!(mag > 0.08f)) {
		*x = *y = 0;
		return;
	}
	float m = mag > 1.0f ? 1.0f : mag, r = ang * (3.14159265f / 180.0f);
	float fx = m * sinf(r) * 32767.0f, fy = -m * cosf(r) * 32767.0f;
	*x = (int16_t)(fx > 32767.0f  ? 32767 :
		       fx < -32767.0f ? -32767 :
					lrintf(fx));
	*y = (int16_t)(fy > 32767.0f  ? 32767 :
		       fy < -32767.0f ? -32767 :
					lrintf(fy));
}

static inline int xi_pad_home(const struct XiPadIn *in)
{
	return in->connected && ((in->buttons & XI_WM_HOME) ||
				 (in->classic && (in->buttons & XI_CC_HOME)));
}

/* One reading mapped. s carries what the next needs. */
static inline void xi_pad_map(struct XiPadState *s, const struct XiPadIn *in,
			      const struct XiPadView *v, struct XiPadOut *out)
{
	memset(out, 0, sizeof(*out));
	if (!in->connected) {
		s->buttons = 0;
		s->ir_was = 0;
		return;
	}
	out->connected = 1;
	uint32_t b = in->buttons, was = s->buttons, o = 0;

	if (!in->classic)
		b &= 0xFFFFu;
#define MAP(bit, sdl)                     \
	do {                              \
		if (b & (bit))            \
			o |= 1u << (sdl); \
	} while (0)
	MAP(XI_CC_A, SDL_GAMEPAD_BUTTON_SOUTH);
	MAP(XI_CC_B, SDL_GAMEPAD_BUTTON_EAST);
	MAP(XI_CC_X, SDL_GAMEPAD_BUTTON_NORTH);
	MAP(XI_CC_Y, SDL_GAMEPAD_BUTTON_WEST);
	MAP(XI_CC_PLUS, SDL_GAMEPAD_BUTTON_START);
	MAP(XI_CC_MINUS, SDL_GAMEPAD_BUTTON_BACK);
	MAP(XI_CC_HOME | XI_WM_HOME, SDL_GAMEPAD_BUTTON_GUIDE);
	MAP(XI_CC_L, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
	MAP(XI_CC_R, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
	MAP(XI_CC_UP | XI_WM_UP, SDL_GAMEPAD_BUTTON_DPAD_UP);
	MAP(XI_CC_DOWN | XI_WM_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
	MAP(XI_CC_LEFT | XI_WM_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
	MAP(XI_CC_RIGHT | XI_WM_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
	MAP(XI_WM_1, SDL_GAMEPAD_BUTTON_LEFT_STICK);
	MAP(XI_WM_2, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
#undef MAP
	/* A real D-pad never reads opposite directions at once. */
	if (o & (1u << SDL_GAMEPAD_BUTTON_DPAD_LEFT))
		o &= ~(1u << SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
	if (o & (1u << SDL_GAMEPAD_BUTTON_DPAD_UP))
		o &= ~(1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN);
	out->buttons = o;
	if (in->classic) {
		xi_pad_stick(in->lang, in->lmag,
			     &out->axes[SDL_GAMEPAD_AXIS_LEFTX],
			     &out->axes[SDL_GAMEPAD_AXIS_LEFTY]);
		xi_pad_stick(in->rang, in->rmag,
			     &out->axes[SDL_GAMEPAD_AXIS_RIGHTX],
			     &out->axes[SDL_GAMEPAD_AXIS_RIGHTY]);
		out->axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] =
			(b & XI_CC_ZL) ? 32767 : 0;
		out->axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] =
			(b & XI_CC_ZR) ? 32767 : 0;
	}
	/* The pointer moves the cursor past a tremor, or back on screen. */
	float px = v->pic_w > 0.0f ?
			   (in->ir_x - v->pic_x) * XI_PAD_IR_W / v->pic_w :
			   in->ir_x;
	int on = in->ir_valid && px >= 0.0f && in->ir_y >= 0.0f &&
		 px < XI_PAD_IR_W && in->ir_y < XI_PAD_IR_H;
	if (on) {
		float dx = in->ir_x - s->ax, dy = in->ir_y - s->ay;

		if (!s->ir_was ||
		    dx * dx + dy * dy > XI_PAD_JITTER * XI_PAD_JITTER) {
			s->ax = in->ir_x;
			s->ay = in->ir_y;
			out->move = 1;
			out->mx = px * v->w / XI_PAD_IR_W;
			out->my = in->ir_y * v->h / XI_PAD_IR_H;
		}
	}
	s->ir_was = on;
	out->left = (b & XI_WM_A) != 0;
	out->right = (b & XI_WM_B) != 0;
	uint32_t down = b & ~was;

	out->wheel =
		((down & XI_WM_PLUS) ? 1 : 0) - ((down & XI_WM_MINUS) ? 1 : 0);
	s->buttons = b;
}

/*
 * WPAD answers "not ready" or "transfer" for a moment while a Classic
 * Controller is plugged in or a report is lost. That must not read as the
 * Remote leaving and coming back. For up to XI_PAD_GRACE_MS the last good
 * reading stands, its pointer off. Past that, or on any other error, the
 * Remote is gone.
 */
#define XI_PAD_GRACE_MS 2000u
struct XiPadGrace {
	/* The last good reading. last.connected 0: none, or gone. */
	struct XiPadIn last;
	uint32_t since;
	int failing;
};

/* ok: in is a good reading. Else momentary says if the error is brief. */
static inline void xi_pad_grace(struct XiPadGrace *g, int ok, int momentary,
				uint32_t now_ms, struct XiPadIn *in)
{
	if (ok) {
		g->last = *in;
		g->failing = 0;
		return;
	}
	if (!g->failing) {
		g->failing = 1;
		g->since = now_ms;
	}
	if (momentary && g->last.connected &&
	    now_ms - g->since <= XI_PAD_GRACE_MS) {
		*in = g->last;
		in->ir_valid = 0;
		return;
	}
	memset(in, 0, sizeof(*in));
	g->last.connected = 0;
}

/*
 * Keeping the Remote's pointer on. libogc turns the IR camera on when a
 * Remote connects if the format asks for it, so pads_wii.c asks on every
 * channel before any Remote connects. Asked later, during a Classic
 * Controller's handshake, the camera's setup gets mixed into the
 * extension's and the pointer never comes. Two checks fix that by turning
 * the format off and on again, since libogc sends the camera's whole setup
 * only from off: the extension changing under a Remote, and the reports
 * carrying no IR XI_PAD_IR_CHECK_MS after the format was set.
 */
#define XI_PAD_IR_CHECK_MS 1500u
#define XI_PAD_IR_OFF_MS 250u
#define XI_PAD_IR_OFF_MAX_MS 1000u
#define XI_PAD_IR_REARMS 6
/* What to ask of WPAD. */
enum {
	XI_PAD_IR_NONE,
	/* The format with IR on, and the pointer's units. */
	XI_PAD_IR_SET_ON,
	/* The format with IR off. */
	XI_PAD_IR_SET_OFF,
};
enum {
	XI_PAD_IR_GONE,
	XI_PAD_IR_ON,
	XI_PAD_IR_OFF,
};
struct XiPadIr {
	int phase;
	/* The extension when the format was set. */
	int exp;
	uint32_t since;
	int rearms;
	/* The last re-arm's reason: XI_PAD_IR_WHY_EXP or XI_PAD_IR_WHY_NOIR. */
	int why;
};
#define XI_PAD_IR_WHY_EXP 1
#define XI_PAD_IR_WHY_NOIR 2

/*
 * A Remote seen with extension exp, its last report carrying IR or not.
 * preset: the format was already asked for on every channel.
 */
static inline int xi_pad_ir_step(struct XiPadIr *s, int preset, int exp,
				 int ir_reports, uint32_t now_ms)
{
	switch (s->phase) {
	case XI_PAD_IR_GONE:
		s->phase = XI_PAD_IR_ON;
		s->exp = exp;
		s->since = now_ms;
		s->rearms = 0;
		return preset ? XI_PAD_IR_NONE : XI_PAD_IR_SET_ON;
	case XI_PAD_IR_ON: {
		int stale = !ir_reports &&
			    now_ms - s->since >= XI_PAD_IR_CHECK_MS;

		if (s->rearms < XI_PAD_IR_REARMS && (exp != s->exp || stale)) {
			s->why = exp != s->exp ? XI_PAD_IR_WHY_EXP :
						 XI_PAD_IR_WHY_NOIR;
			s->phase = XI_PAD_IR_OFF;
			s->exp = exp;
			s->since = now_ms;
			++s->rearms;
			return XI_PAD_IR_SET_OFF;
		}
		s->exp = exp;
		return XI_PAD_IR_NONE;
	}
	default:
		if ((!ir_reports && now_ms - s->since >= XI_PAD_IR_OFF_MS) ||
		    now_ms - s->since >= XI_PAD_IR_OFF_MAX_MS) {
			s->phase = XI_PAD_IR_ON;
			s->exp = exp;
			s->since = now_ms;
			return XI_PAD_IR_SET_ON;
		}
		return XI_PAD_IR_NONE;
	}
}

/* The Remote is gone. The next sighting is a new connection. */
static inline void xi_pad_ir_gone(struct XiPadIr *s)
{
	s->phase = XI_PAD_IR_GONE;
}

/*
 * The game's cursor follows the pointer. Full screen without the hardware
 * cursor, the game moves its own cursor by DirectInput's mouse alone: it
 * adds each read's motion to its cursor and clamps it to the interface. So
 * the pointer gives the motion from where the cursor is to where the Remote
 * points, measured against the cursor itself, for XI_PAD_SETTLE frames
 * after the pointer last moved. After that the game's own placements stand
 * (its menus put the cursor on the item they select).
 */
#define XI_PAD_SETTLE 12
struct XiPadCursor {
	/* Where the pointer last moved the cursor, in the client's pixels. */
	float tx, ty;
	int settle;
};

static inline void xi_pad_cursor_aim(struct XiPadCursor *c,
				     const struct XiPadOut *out)
{
	if (out->move) {
		c->tx = out->mx;
		c->ty = out->my;
		c->settle = XI_PAD_SETTLE;
	}
}

/*
 * The motion for the game's next read. (cx, cy) is its cursor in an
 * interface of uw x uh, the client is vw x vh. Returns 0 when there is
 * nothing to give, else 1 with *dx, *dy to replace the unread motion.
 */
static inline int xi_pad_cursor_step(struct XiPadCursor *c, float vw, float vh,
				     int uw, int uh, int32_t cx, int32_t cy,
				     int32_t *dx, int32_t *dy)
{
	int32_t tx, ty;

	if (c->settle <= 0 || uw <= 0 || uh <= 0 || vw <= 0.0f || vh <= 0.0f)
		return 0;
	tx = (int32_t)(c->tx * (float)uw / vw);
	ty = (int32_t)(c->ty * (float)uh / vh);
	tx = tx < 0 ? 0 : tx > uw - 1 ? uw - 1 : tx;
	ty = ty < 0 ? 0 : ty > uh - 1 ? uh - 1 : ty;
	*dx = tx - cx;
	*dy = ty - cy;
	if (!*dx && !*dy)
		c->settle = 0;
	else
		--c->settle;
	return 1;
}
