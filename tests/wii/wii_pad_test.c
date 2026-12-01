/*
 * platforms/wii/wii_pad.h (the Wii Remote and Classic Controller as the SDL
 * gamepad and mouse) and wii_wide.h (the 16:9 decision) on the host.
 * `wii_pad_test wide <expect>` checks the decision under the caller's
 * environment (run it with each value of FFXI_WII_WIDESCREEN and WL_XB_WIDE),
 * and `keep <expect>` 16:9's host keep (FFXI_WII_WIDE_KEEP_KB).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wii_pad.h"
#include "wii_wide.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static int g_fail, g_checks;
#define CHECK(c)                                                            \
	do {                                                                \
		++g_checks;                                                 \
		if (!(c))                                                   \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c), \
				++g_fail;                                   \
	} while (0)
#define BIT(b) (1u << SDL_GAMEPAD_BUTTON_##b)
static const struct XiPadView V43 = { 640, 480, 0, 0 },
			      V169 = { XI_WIDE_W, 480, 0, 0 },
			      VPIL = { 640, 480, XI_PAD_PILLAR_X,
				       XI_PAD_PILLAR_W };

static struct XiPadIn remote(uint32_t buttons)
{
	struct XiPadIn in;

	memset(&in, 0, sizeof(in));
	in.connected = 1;
	in.buttons = buttons;
	return in;
}

static struct XiPadIn classic(uint32_t buttons)
{
	struct XiPadIn in = remote(buttons);

	in.classic = 1;
	return in;
}

static void buttons(void)
{
	struct XiPadState s;
	struct XiPadOut o;

	memset(&s, 0, sizeof(s));
	static const struct {
		uint32_t wii, sdl;
	} MAP[] = {
		{ XI_CC_A, BIT(SOUTH) },
		{ XI_CC_B, BIT(EAST) },
		{ XI_CC_X, BIT(NORTH) },
		{ XI_CC_Y, BIT(WEST) },
		{ XI_CC_PLUS, BIT(START) },
		{ XI_CC_MINUS, BIT(BACK) },
		{ XI_CC_HOME, BIT(GUIDE) },
		{ XI_CC_L, BIT(LEFT_SHOULDER) },
		{ XI_CC_R, BIT(RIGHT_SHOULDER) },
		{ XI_CC_UP, BIT(DPAD_UP) },
		{ XI_CC_DOWN, BIT(DPAD_DOWN) },
		{ XI_CC_LEFT, BIT(DPAD_LEFT) },
		{ XI_CC_RIGHT, BIT(DPAD_RIGHT) },
		{ XI_CC_ZL, 0 },
		{ XI_CC_ZR, 0 },
	};
	for (size_t i = 0; i < ARRAY_SIZE(MAP); ++i) {
		struct XiPadIn in = classic(MAP[i].wii);

		xi_pad_map(&s, &in, &V43, &o);
		CHECK(o.connected && o.buttons == MAP[i].sdl && !o.left &&
		      !o.right && !o.wheel);
	}
	struct XiPadIn in = classic(XI_CC_ZL | XI_CC_ZR);

	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] == 32767 &&
	      o.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] == 32767 && !o.buttons);
	in = classic(XI_CC_ZL);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] == 32767 &&
	      o.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] == 0);

	/*
	 * the Remote's own: its D-pad the gamepad's, 1 and 2 the stick presses,
	 * HOME Guide, A and B the mouse's
	 */
	in = remote(XI_WM_UP | XI_WM_1 | XI_WM_2 | XI_WM_HOME | XI_WM_A |
		    XI_WM_B);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.buttons == (BIT(DPAD_UP) | BIT(LEFT_STICK) | BIT(RIGHT_STICK) |
			    BIT(GUIDE)) &&
	      o.left && o.right);
	/*
	 * without a Classic Controller the high half is not its buttons (a
	 * Nunchuk's, say): none of them
	 */
	in = remote(XI_CC_A | XI_CC_HOME | XI_CC_ZR);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.connected && o.buttons == 0 &&
	      o.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] == 0);
	/*
	 * opposite directions: left over right, up over down, the Remote's and
	 * the Classic's together
	 */
	in = classic(XI_CC_LEFT | XI_WM_RIGHT | XI_CC_UP | XI_CC_DOWN);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.buttons == (BIT(DPAD_LEFT) | BIT(DPAD_UP)));
	/* HOME on either is the way out's */
	in = remote(XI_WM_HOME);
	CHECK(xi_pad_home(&in));
	in = classic(XI_CC_HOME);
	CHECK(xi_pad_home(&in));
	in = remote(XI_CC_HOME);
	CHECK(!xi_pad_home(&in));
	in.connected = 0;
	in.buttons = XI_WM_HOME;
	CHECK(!xi_pad_home(&in));
}

static void sticks(void)
{
	struct XiPadState s;
	struct XiPadOut o;

	memset(&s, 0, sizeof(s));
	static const struct {
		float ang;
		int x, y; /* the sign each axis takes (SDL: y down) */
	} DIR[] = { { 0, 0, -1 },
		    { 90, 1, 0 },
		    { 180, 0, 1 },
		    { 270, -1, 0 },
		    { 45, 1, -1 } };
	for (size_t i = 0; i < ARRAY_SIZE(DIR); ++i) {
		struct XiPadIn in = classic(0);

		in.lang = DIR[i].ang, in.lmag = 1.0f, in.rang = DIR[i].ang,
		in.rmag = 0.5f;
		xi_pad_map(&s, &in, &V43, &o);
		int lx = o.axes[SDL_GAMEPAD_AXIS_LEFTX],
		    ly = o.axes[SDL_GAMEPAD_AXIS_LEFTY];
		int rx = o.axes[SDL_GAMEPAD_AXIS_RIGHTX],
		    ry = o.axes[SDL_GAMEPAD_AXIS_RIGHTY];
		int sx = lx > 1000  ? 1 :
			 lx < -1000 ? -1 :
				      0,
		    sy = ly > 1000  ? 1 :
			 ly < -1000 ? -1 :
				      0;
		CHECK(sx == DIR[i].x && sy == DIR[i].y);
		CHECK(rx * 2 - lx <= 2 && rx * 2 - lx >= -2 &&
		      ry * 2 - ly <= 2 && ry * 2 - ly >= -2);
		if (DIR[i].ang == 90.0f)
			CHECK(lx == 32767 && ly == 0);
	}
	struct XiPadIn in = classic(0);

	/* left inside the dead zone, right past full: full */
	in.lang = 10;
	in.lmag = 0.05f;
	in.rang = 0;
	in.rmag = 3.0f;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.axes[SDL_GAMEPAD_AXIS_LEFTX] == 0 &&
	      o.axes[SDL_GAMEPAD_AXIS_LEFTY] == 0);
	CHECK(o.axes[SDL_GAMEPAD_AXIS_RIGHTY] == -32767);
	/* the sticks are the Classic's alone */
	in = remote(0);
	in.lang = 90;
	in.lmag = 1;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.axes[SDL_GAMEPAD_AXIS_LEFTX] == 0);
}

static void pointer(void)
{
	struct XiPadState s;
	struct XiPadOut o;

	memset(&s, 0, sizeof(s));
	struct XiPadIn in = classic(0);

	in.ir_valid = 1;
	in.ir_x = 320;
	in.ir_y = 240;
	xi_pad_map(&s, &in, &V169, &o);
	CHECK(o.move && o.mx == XI_WIDE_W / 2 &&
	      o.my == 240.0f); /* (16:9: the client is 850 wide) */
	/*
	 * a tremor: the cursor stays where it is (the game may have moved it)
	 */
	in.ir_x = 321;
	in.ir_y = 241;
	xi_pad_map(&s, &in, &V169, &o);
	CHECK(!o.move);
	in.ir_x = 330;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.move && o.mx == 330.0f && o.my == 241.0f);
	in.ir_valid = 0; /* off the screen: no move */
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(!o.move);
	/* back on it: a move, even within a tremor of the last */
	in.ir_valid = 1;
	in.ir_x = 331;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.move && o.mx == 331.0f);
	in.ir_x = 640; /* the edge is off it */
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(!o.move);
	in.ir_x = 0;
	in.ir_y = 0;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.move && o.mx == 0.0f && o.my == 0.0f);

	/* the wheel: a notch a press of + (up) or - (down), not while held */
	in = remote(XI_WM_PLUS);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.wheel == 1);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.wheel == 0);
	in = remote(XI_WM_MINUS);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.wheel == -1);
	in = remote(XI_WM_MINUS | XI_WM_PLUS);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.wheel == 1); /* (+ newly down, - still held) */

	/* gone: nothing, and the next reading starts afresh */
	in.connected = 0;
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(!o.connected && !o.buttons && !o.move && !o.left && !s.buttons &&
	      !s.ir_was);
	in = remote(XI_WM_PLUS);
	xi_pad_map(&s, &in, &V43, &o);
	CHECK(o.connected && o.wheel == 1);
}

/*
 * a 16:9 TV showing the 4:3 picture pillarboxed: the pointer over the bars is
 * off the picture, over it the client's
 */
static void pillarbox(void)
{
	struct XiPadState s;
	struct XiPadOut o;

	memset(&s, 0, sizeof(s));
	struct XiPadIn in = remote(0);

	in.ir_valid = 1;
	in.ir_x = 320;
	in.ir_y = 100;
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(o.move && o.mx == 320.0f &&
	      o.my == 100.0f); /* (the middle is the middle) */
	in.ir_x = 80;
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(o.move && o.mx == 0.0f);
	in.ir_x = 440; /* three quarters across the picture */
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(o.move && o.mx == 480.0f);
	in.ir_x = 79; /* the left bar */
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(!o.move && !s.ir_was);
	in.ir_x = 560; /* the right bar */
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(!o.move);
	in.ir_x = 559;
	xi_pad_map(&s, &in, &VPIL, &o);
	CHECK(o.move && o.mx > 638.0f && o.mx < 640.0f);
}

/*
 * a moment's error keeps the last reading (its pointer off) for
 * XI_PAD_GRACE_MS; past it, or any other error: gone
 */
static void grace(void)
{
	struct XiPadGrace g;

	memset(&g, 0, sizeof(g));
	struct XiPadIn in = classic(XI_CC_A | XI_CC_HOME);

	in.ir_valid = 1;
	in.ir_x = 10;
	xi_pad_grace(&g, 1, 0, 1000, &in);
	CHECK(in.connected && in.buttons == (XI_CC_A | XI_CC_HOME));
	struct XiPadIn r;

	memset(&r, 0, sizeof(r));
	xi_pad_grace(&g, 0, 1, 1100,
		     &r); /* (a Classic Controller plugged in: "not ready") */
	CHECK(r.connected && r.classic && r.buttons == (XI_CC_A | XI_CC_HOME) &&
	      !r.ir_valid && xi_pad_home(&r));
	memset(&r, 0, sizeof(r));
	xi_pad_grace(&g, 0, 1, 1100 + XI_PAD_GRACE_MS, &r);
	CHECK(r.connected);
	memset(&r, 0, sizeof(r));
	xi_pad_grace(&g, 0, 1, 1101 + XI_PAD_GRACE_MS, &r); /* too long: gone */
	CHECK(!r.connected && !r.buttons);
	xi_pad_grace(&g, 0, 1, 1102 + XI_PAD_GRACE_MS, &r);
	CHECK(!r.connected);
	in = remote(XI_WM_A); /* back */
	xi_pad_grace(&g, 1, 0, 5000, &in);
	CHECK(in.connected);
	memset(&r, 0, sizeof(r));
	xi_pad_grace(&g, 0, 0, 5001,
		     &r); /* not a moment's (no controller): gone at once */
	CHECK(!r.connected);
	in = remote(XI_WM_A);
	xi_pad_grace(&g, 1, 0, 6000, &in);
	memset(&r, 0, sizeof(r));
	xi_pad_grace(&g, 0, 1, 6001, &r); /* a new error: its own grace */
	CHECK(r.connected && r.buttons == XI_WM_A);
	/* through the mapping, the game sees no change across the moment */
	struct XiPadState s;
	struct XiPadOut a, b;

	memset(&s, 0, sizeof(s));
	xi_pad_map(&s, &in, &V43, &a);
	xi_pad_map(&s, &r, &V43, &b);
	CHECK(a.connected && b.connected && a.buttons == b.buttons &&
	      a.left == b.left && b.left);
}

/*
 * the pointer kept on (xi_pad_ir_step): set at the first sighting unless
 * preset, re-armed (off, then on once the reports have no IR) when the
 * extension changes or no IR comes, at most XI_PAD_IR_REARMS times a connection
 */
static void ir(void)
{
	struct XiPadIr s;

	memset(&s, 0, sizeof(s));
	CHECK(xi_pad_ir_step(&s, 0, 0, 0, 1000) ==
	      XI_PAD_IR_SET_ON); /* (not preset: set now) */
	xi_pad_ir_gone(&s);
	CHECK(xi_pad_ir_step(&s, 1, 0, 0, 1000) ==
	      XI_PAD_IR_NONE); /* preset: libogc set it at the connection */
	CHECK(xi_pad_ir_step(&s, 1, 0, 1, 1050) == XI_PAD_IR_NONE);
	CHECK(xi_pad_ir_step(&s, 1, 0, 1, 9000) ==
	      XI_PAD_IR_NONE); /* IR in the reports: nothing to do */
	/*
	 * the Classic Controller's handshake can end after the Remote is
	 * seen
	 */
	CHECK(xi_pad_ir_step(&s, 1, 2, 1, 9050) == XI_PAD_IR_SET_OFF &&
	      s.exp == 2 && s.rearms == 1);
	CHECK(xi_pad_ir_step(&s, 1, 2, 1, 9100) ==
	      XI_PAD_IR_NONE); /* (the reports still carry IR) */
	CHECK(xi_pad_ir_step(&s, 1, 2, 0, 9200) ==
	      XI_PAD_IR_NONE); /* (off, but not long enough) */
	CHECK(xi_pad_ir_step(&s, 1, 2, 0, 9050 + XI_PAD_IR_OFF_MS) ==
		      XI_PAD_IR_SET_ON &&
	      s.phase == XI_PAD_IR_ON);
	CHECK(xi_pad_ir_step(&s, 1, 2, 0, 9400) == XI_PAD_IR_NONE);
	CHECK(xi_pad_ir_step(&s, 1, 2, 1, 20000) == XI_PAD_IR_NONE);
	/*
	 * the off never shows in the reports: on again after
	 * XI_PAD_IR_OFF_MAX_MS
	 */
	CHECK(xi_pad_ir_step(&s, 1, 0, 1, 20050) == XI_PAD_IR_SET_OFF);
	CHECK(xi_pad_ir_step(&s, 1, 0, 1, 20050 + XI_PAD_IR_OFF_MAX_MS - 1) ==
	      XI_PAD_IR_NONE);
	CHECK(xi_pad_ir_step(&s, 1, 0, 1, 20050 + XI_PAD_IR_OFF_MAX_MS) ==
	      XI_PAD_IR_SET_ON);
	/*
	 * no IR in the reports XI_PAD_IR_CHECK_MS after the format was set:
	 * re-armed, until the re-arms run out
	 */
	xi_pad_ir_gone(&s);
	uint32_t t = 30000;

	CHECK(xi_pad_ir_step(&s, 1, 0, 0, t) == XI_PAD_IR_NONE);
	int offs = 0, ons = 0;

	for (t += 50; t < 30000 + XI_PAD_IR_CHECK_MS; t += 50)
		CHECK(xi_pad_ir_step(&s, 1, 0, 0, t) == XI_PAD_IR_NONE);
	for (int i = 0; i < 1000; ++i, t += 50) {
		int a = xi_pad_ir_step(&s, 1, 0, 0, t);

		offs += a == XI_PAD_IR_SET_OFF;
		ons += a == XI_PAD_IR_SET_ON;
		if (a == XI_PAD_IR_SET_OFF)
			CHECK(s.exp == 0); /* (no IR, not the extension) */
	}
	CHECK(s.rearms == XI_PAD_IR_REARMS && offs == XI_PAD_IR_REARMS &&
	      ons == offs && s.phase == XI_PAD_IR_ON);
	CHECK(xi_pad_ir_step(&s, 1, 1, 0, t) == XI_PAD_IR_NONE &&
	      s.exp == 1); /* (out of re-arms) */
	xi_pad_ir_gone(&s); /* a new connection: its own re-arms */
	CHECK(xi_pad_ir_step(&s, 1, 0, 0, t) == XI_PAD_IR_NONE &&
	      s.rearms == 0);
	CHECK(xi_pad_ir_step(&s, 1, 2, 0, t + 50) == XI_PAD_IR_SET_OFF);
}

/*
 * A fake game for the cursor (f_10005e60 / f_10124160): DirectInput's motion
 * pending until the game reads it, then added to its cursor times a gain,
 * clamped to the interface; its menus may warp the cursor
 */
struct FakeGame {
	int32_t cx, cy, px, py; /* the cursor; the motion not read yet */
	float gain;
	int uw, uh;
};

static void fake_read(struct FakeGame *f)
{
	f->cx += (int32_t)lrintf((float)f->px * f->gain);
	f->cy += (int32_t)lrintf((float)f->py * f->gain);
	f->px = f->py = 0;
	f->cx = f->cx < 0 ? 0 : f->cx > f->uw - 1 ? f->uw - 1 : f->cx;
	f->cy = f->cy < 0 ? 0 : f->cy > f->uh - 1 ? f->uh - 1 : f->cy;
}

/*
 * one frame: the pump (the pointer at mx, my when move), then the game's read
 */
static void fake_frame(struct FakeGame *f, struct XiPadCursor *c, int move,
		       float mx, float my, int reads)
{
	struct XiPadOut o;

	memset(&o, 0, sizeof(o));
	o.move = move;
	o.mx = mx;
	o.my = my;
	xi_pad_cursor_aim(c, &o);
	int32_t dx, dy;

	if (xi_pad_cursor_step(c, 640, 480, f->uw, f->uh, f->cx, f->cy, &dx,
			       &dy))
		f->px = dx, f->py = dy; /* (replaces: input_mouse_set) */
	for (int i = 0; i < reads; ++i)
		fake_read(f);
}

static void cursor(void)
{
	/*
	 * the game's own gain (1): there in one frame, from anywhere, whatever
	 * the game did before
	 */
	struct FakeGame f = { 100, 100, 0, 0, 1.0f, 512, 384 };
	struct XiPadCursor c;

	memset(&c, 0, sizeof(c));
	fake_frame(&f, &c, 1, 320, 240, 1);
	CHECK(f.cx == 256 && f.cy == 192);
	fake_frame(&f, &c, 0, 0, 0,
		   1); /* (converged: the motion 0, then nothing more) */
	CHECK(f.cx == 256 && f.cy == 192 && c.settle == 0);
	/* a pump twice before the game reads: no motion counted twice */
	fake_frame(&f, &c, 1, 0, 0, 0);
	fake_frame(&f, &c, 0, 0, 0, 1);
	CHECK(f.cx == 0 && f.cy == 0);
	/* the far edges: clamped to the interface, no pull past it */
	fake_frame(&f, &c, 1, 639.9f, 479.9f, 1);
	CHECK(f.cx == 511 && f.cy == 383);
	/* a sweep across the TV: the cursor on the pointer every frame */
	int off = 0;

	for (int i = 0; i < 200; ++i) {
		float mx = 3.0f * (float)i, my = 479.0f - 2.2f * (float)i;

		fake_frame(&f, &c, 1, mx, my, 1);
		off += f.cx != (int32_t)(mx * 512 / 640) ||
		       f.cy != (int32_t)(my * 384 / 480);
	}
	CHECK(off == 0);
	/*
	 * a menu's warp after the pointer has settled stands: the pointer does
	 * not pull the cursor back
	 */
	for (int i = 0; i < XI_PAD_SETTLE + 2; ++i)
		fake_frame(&f, &c, 0, 0, 0, 1);
	f.cx = 40;
	f.cy = 50;
	for (int i = 0; i < 30; ++i)
		fake_frame(&f, &c, 0, 0, 0, 1);
	CHECK(f.cx == 40 && f.cy == 50);
	/* the pointer moved again: back on it */
	fake_frame(&f, &c, 1, 100, 100, 1);
	CHECK(f.cx == 80 && f.cy == 80);
	/*
	 * another gain (a mouse speed): measured against the cursor, it still
	 * converges within XI_PAD_SETTLE frames
	 */
	float gains[] = { 0.5f, 0.8f, 1.25f, 1.6f };

	for (unsigned int g = 0; g < ARRAY_SIZE(gains); ++g) {
		struct FakeGame h = { 10, 370, 0, 0, gains[g], 512, 384 };

		memset(&c, 0, sizeof(c));
		fake_frame(&h, &c, 1, 600, 20, 1);
		for (int i = 1; i < XI_PAD_SETTLE; ++i)
			fake_frame(&h, &c, 0, 0, 0, 1);
		CHECK(abs(h.cx - 480) <= 1 && abs(h.cy - 16) <= 1);
	}
	/*
	 * why a relative mouse fails: a mouse read as relative motion by a
	 * game that takes the change of an absolute reading moves by the change
	 * of the motion: a jump of 100 then nothing is +100, then -100, back
	 * where it was
	 */
	int32_t pos = 0, prev = 0, reading[] = { 100, 0, 0 };

	for (int i = 0; i < 3; ++i) {
		pos += reading[i] - prev;
		prev = reading[i];
	}
	CHECK(pos == 0);
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "wide")) {
		int want = atoi(argv[2]), got = xi_wii_wide(),
		    w = xi_wii_view_w(), pil = xi_wii_pillarbox();
		printf("FFXI_WII_WIDESCREEN=%s WL_XB_WIDE=%s: %s, the client %dx480\n",
		       getenv("FFXI_WII_WIDESCREEN") ?
			       getenv("FFXI_WII_WIDESCREEN") :
			       "(unset)",
		       getenv("WL_XB_WIDE") ? getenv("WL_XB_WIDE") : "(unset)",
		       got ? "16:9" :
		       pil ? "4:3 pillarboxed" :
			     "4:3",
		       w);
		return got == want && w == (want ? XI_WIDE_W : 640) &&
				       pil == (!want &&
					       getenv("WL_XB_WIDE") != NULL) &&
				       xi_wii_wide_keep_kb() ==
					       (want ? XI_WIDE_KEEP_KB : 0u) ?
			       0 :
			       1;
	}
	/*
	 * `wii_pad_test keep <expect>`: the host's keep at 16:9 (KB) under the
	 * caller's FFXI_WII_WIDESCREEN and FFXI_WII_WIDE_KEEP_KB
	 */
	if (argc == 3 && !strcmp(argv[1], "keep")) {
		unsigned int want = (unsigned int)atoi(argv[2]),
			     got = xi_wii_wide_keep_kb();
		printf("FFXI_WII_WIDESCREEN=%s FFXI_WII_WIDE_KEEP_KB=%s: 16:9's keep %u KB\n",
		       getenv("FFXI_WII_WIDESCREEN") ?
			       getenv("FFXI_WII_WIDESCREEN") :
			       "(unset)",
		       getenv("FFXI_WII_WIDE_KEEP_KB") ?
			       getenv("FFXI_WII_WIDE_KEEP_KB") :
			       "(unset)",
		       got);
		return got == want ? 0 : 1;
	}
	buttons();
	sticks();
	pointer();
	pillarbox();
	grace();
	ir();
	cursor();
	printf("wii_pad_test: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail != 0;
}
