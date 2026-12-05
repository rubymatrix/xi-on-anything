/* Input state for the DirectInput layer. See input.h.
 *
 * Keys are kept by DIK code - the PC set-1 scan code, with 0x80 for the E0-prefixed keys - which
 * is what DirectInput's keyboard reports whatever the layout. The mouse is relative motion, as
 * DirectInput's mouse is. Gamepads are SDL gamepads, presented in the layout an Xbox controller
 * has under DirectInput (the one FFXI's gamepad configuration is written around). */
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

#include "input.h"
#include "runtime.h"

#define RING 1024

static SDL_Mutex *g_lock;
static uint8_t g_keys[256];
static int32_t g_dx, g_dy, g_dz;
static uint8_t g_buttons[8];

static struct {
	InputEvent ev[RING];
	uint32_t seq; /* the next sequence number; events are ev[seq % RING] */
	void (*notify)(int kind);
} g_ring[INPUT_KINDS];

static uint32_t g_seq =
	1; /* DirectInput's sequence numbers are shared by every device */

#define MAX_PADS 16
static SDL_AtomicU32 g_prefer; /* input_prefer_pad */
static SDL_Gamepad *g_pads[MAX_PADS];
static int g_pad_count, g_pad_total, g_pad_dirty;
static uint32_t g_pad_cached_prefer;
static uint64_t g_pad_refresh_ns;

static void lock(void)
{
	if (!g_lock)
		g_lock = SDL_CreateMutex();
	SDL_LockMutex(g_lock);
}

static void unlock(void)
{
	SDL_UnlockMutex(g_lock);
}

static uint8_t dik_of(SDL_Scancode sc);
uint8_t input_dik(int sdl_scancode)
{
	return dik_of((SDL_Scancode)sdl_scancode);
}

static uint8_t dik_of(SDL_Scancode sc)
{
	static const char row1[] = "QWERTYUIOP", row2[] = "ASDFGHJKL",
			  row3[] = "ZXCVBNM";
	if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
		char c = (char)('A' + (sc - SDL_SCANCODE_A));
		for (int i = 0; row1[i]; ++i)
			if (row1[i] == c)
				return (uint8_t)(0x10 + i);
		for (int i = 0; row2[i]; ++i)
			if (row2[i] == c)
				return (uint8_t)(0x1E + i);
		for (int i = 0; row3[i]; ++i)
			if (row3[i] == c)
				return (uint8_t)(0x2C + i);
	}
	if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) /* 1..9, 0 */
		return (uint8_t)(0x02 + (sc - SDL_SCANCODE_1));
	if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F10)
		return (uint8_t)(0x3B + (sc - SDL_SCANCODE_F1));
	switch (sc) {
	case SDL_SCANCODE_ESCAPE:
		return 0x01;
	case SDL_SCANCODE_MINUS:
		return 0x0C;
	case SDL_SCANCODE_EQUALS:
		return 0x0D;
	case SDL_SCANCODE_BACKSPACE:
		return 0x0E;
	case SDL_SCANCODE_TAB:
		return 0x0F;
	case SDL_SCANCODE_LEFTBRACKET:
		return 0x1A;
	case SDL_SCANCODE_RIGHTBRACKET:
		return 0x1B;
	case SDL_SCANCODE_RETURN:
		return 0x1C;
	case SDL_SCANCODE_LCTRL:
		return 0x1D;
	case SDL_SCANCODE_SEMICOLON:
		return 0x27;
	case SDL_SCANCODE_APOSTROPHE:
		return 0x28;
	case SDL_SCANCODE_GRAVE:
		return 0x29;
	case SDL_SCANCODE_LSHIFT:
		return 0x2A;
	case SDL_SCANCODE_BACKSLASH:
		return 0x2B;
	case SDL_SCANCODE_COMMA:
		return 0x33;
	case SDL_SCANCODE_PERIOD:
		return 0x34;
	case SDL_SCANCODE_SLASH:
		return 0x35;
	case SDL_SCANCODE_RSHIFT:
		return 0x36;
	case SDL_SCANCODE_KP_MULTIPLY:
		return 0x37;
	case SDL_SCANCODE_LALT:
		return 0x38;
	case SDL_SCANCODE_SPACE:
		return 0x39;
	case SDL_SCANCODE_CAPSLOCK:
		return 0x3A;
	case SDL_SCANCODE_NUMLOCKCLEAR:
		return 0x45;
	case SDL_SCANCODE_SCROLLLOCK:
		return 0x46;
	case SDL_SCANCODE_KP_7:
		return 0x47;
	case SDL_SCANCODE_KP_8:
		return 0x48;
	case SDL_SCANCODE_KP_9:
		return 0x49;
	case SDL_SCANCODE_KP_MINUS:
		return 0x4A;
	case SDL_SCANCODE_KP_4:
		return 0x4B;
	case SDL_SCANCODE_KP_5:
		return 0x4C;
	case SDL_SCANCODE_KP_6:
		return 0x4D;
	case SDL_SCANCODE_KP_PLUS:
		return 0x4E;
	case SDL_SCANCODE_KP_1:
		return 0x4F;
	case SDL_SCANCODE_KP_2:
		return 0x50;
	case SDL_SCANCODE_KP_3:
		return 0x51;
	case SDL_SCANCODE_KP_0:
		return 0x52;
	case SDL_SCANCODE_KP_PERIOD:
		return 0x53;
	case SDL_SCANCODE_NONUSBACKSLASH:
		return 0x56;
	case SDL_SCANCODE_F11:
		return 0x57;
	case SDL_SCANCODE_F12:
		return 0x58;
	case SDL_SCANCODE_KP_ENTER:
		return 0x9C;
	case SDL_SCANCODE_RCTRL:
		return 0x9D;
	case SDL_SCANCODE_KP_DIVIDE:
		return 0xB5;
	case SDL_SCANCODE_PRINTSCREEN:
		return 0xB7;
	case SDL_SCANCODE_RALT:
		return 0xB8;
	case SDL_SCANCODE_PAUSE:
		return 0xC5;
	case SDL_SCANCODE_HOME:
		return 0xC7;
	case SDL_SCANCODE_UP:
		return 0xC8;
	case SDL_SCANCODE_PAGEUP:
		return 0xC9;
	case SDL_SCANCODE_LEFT:
		return 0xCB;
	case SDL_SCANCODE_RIGHT:
		return 0xCD;
	case SDL_SCANCODE_END:
		return 0xCF;
	case SDL_SCANCODE_DOWN:
		return 0xD0;
	case SDL_SCANCODE_PAGEDOWN:
		return 0xD1;
	case SDL_SCANCODE_INSERT:
		return 0xD2;
	case SDL_SCANCODE_DELETE:
		return 0xD3;
	case SDL_SCANCODE_LGUI:
		return 0xDB;
	case SDL_SCANCODE_RGUI:
		return 0xDC;
	case SDL_SCANCODE_APPLICATION:
		return 0xDD;
	default:
		return 0;
	}
}

/* under the lock */
static void push(int kind, uint32_t ofs, uint32_t data)
{
	InputEvent *e = &g_ring[kind].ev[g_ring[kind].seq % RING];
	e->ofs = ofs;
	e->data = data;
	e->time = (uint32_t)(rt_monotonic_ns() / 1000000u);
	e->seq = g_seq++;
	g_ring[kind].seq++;
}

void input_sdl_event(const void *ev)
{
	const SDL_Event *e = (const SDL_Event *)ev;
	int kind = -1;
	lock();
	switch (e->type) {
	case SDL_EVENT_KEY_DOWN:
	case SDL_EVENT_KEY_UP: {
		uint8_t k = dik_of(e->key.scancode);
		uint8_t v = e->type == SDL_EVENT_KEY_DOWN ? 0x80 : 0;
		if (k && (g_keys[k] !=
			  v)) /* auto-repeat is not a DirectInput event */
		{
			g_keys[k] = v;
			push(INPUT_KEYBOARD, k, v);
			kind = INPUT_KEYBOARD;
		}
		break;
	}
	case SDL_EVENT_MOUSE_MOTION: {
		int32_t dx = (int32_t)e->motion.xrel,
			dy = (int32_t)e->motion.yrel;
		g_dx += dx, g_dy += dy;
		if (dx)
			push(INPUT_MOUSE, 0, (uint32_t)dx);
		if (dy)
			push(INPUT_MOUSE, 4, (uint32_t)dy);
		kind = INPUT_MOUSE;
		break;
	}
	case SDL_EVENT_MOUSE_WHEEL: {
		int32_t dz =
			(int32_t)(e->wheel.y * 120); /* WHEEL_DELTA per notch */
		g_dz += dz;
		push(INPUT_MOUSE, 8, (uint32_t)dz);
		kind = INPUT_MOUSE;
		break;
	}
	case SDL_EVENT_MOUSE_BUTTON_DOWN:
	case SDL_EVENT_MOUSE_BUTTON_UP: {
		/* SDL: 1 left, 2 middle, 3 right; DirectInput: 0 left, 1 right, 2 middle */
		static const int map[] = { -1, 0, 2, 1, 3, 4 };
		int b = e->button.button < 6 ? map[e->button.button] : -1;
		if (b >= 0) {
			g_buttons[b] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ?
					       0x80 :
					       0;
			push(INPUT_MOUSE, 12u + (uint32_t)b, g_buttons[b]);
			kind = INPUT_MOUSE;
		}
		break;
	}
	case SDL_EVENT_GAMEPAD_ADDED:
		if (!SDL_OpenGamepad(e->gdevice.which))
			rt_log("[recomp] input: cannot open gamepad: %s\n",
			       SDL_GetError());
		else
			rt_log("[recomp] input: gamepad %s\n",
			       SDL_GetGamepadNameForID(e->gdevice.which));
		g_pad_dirty = 1;
		break;
	case SDL_EVENT_JOYSTICK_ADDED:
		/* one SDL has no gamepad mapping for: its sticks and buttons are never read (no
         * SDL_EVENT_GAMEPAD_ADDED), so the log says what it is */
		if (!SDL_IsGamepad(e->jdevice.which)) {
			char guid[64];
			SDL_GUIDToString(
				SDL_GetJoystickGUIDForID(e->jdevice.which),
				guid, sizeof guid);
			rt_log("[recomp] input: joystick %s (%s) is not a gamepad SDL knows\n",
			       SDL_GetJoystickNameForID(e->jdevice.which),
			       guid);
		}
		break;
	case SDL_EVENT_GAMEPAD_REMOVED: {
		SDL_Gamepad *p = SDL_GetGamepadFromID(e->gdevice.which);

		g_pad_count = 0;
		g_pad_total = 0;
		g_pad_dirty = 1;
		if (p)
			SDL_CloseGamepad(p);
		break;
	}
	default:
		break;
	}
	void (*notify)(int) = kind >= 0 ? g_ring[kind].notify : NULL;
	unlock();
	if (notify)
		notify(kind);
}

void input_inject_key(uint8_t dik, int down)
{
	uint8_t v = down ? 0x80 : 0;
	lock();
	int changed = dik && g_keys[dik] != v;
	if (changed) {
		g_keys[dik] = v;
		push(INPUT_KEYBOARD, dik, v);
	}
	void (*notify)(int) = changed ? g_ring[INPUT_KEYBOARD].notify : NULL;
	unlock();
	if (notify)
		notify(INPUT_KEYBOARD);
}

void input_release_all(void)
{
	lock();
	for (int k = 0; k < 256; ++k)
		if (g_keys[k]) {
			g_keys[k] = 0;
			push(INPUT_KEYBOARD, (uint32_t)k, 0);
		}
	for (int b = 0; b < 8; ++b)
		if (g_buttons[b]) {
			g_buttons[b] = 0;
			push(INPUT_MOUSE, 12u + (uint32_t)b, 0);
		}
	unlock();
}

void input_keyboard(uint8_t state[256])
{
	lock();
	memcpy(state, g_keys, 256);
	unlock();
}

void input_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[8],
		 int reset)
{
	lock();
	*dx = g_dx, *dy = g_dy, *dz = g_dz;
	memcpy(buttons, g_buttons, 8);
	if (reset)
		g_dx = g_dy = g_dz = 0;
	unlock();
}
#ifdef FFXI_WII

void input_mouse_set(int32_t dx, int32_t dy)
{
	lock();
	g_dx = dx;
	g_dy = dy;
	unlock();
}
#endif

uint32_t input_cursor_now(int kind)
{
	lock();
	uint32_t c = g_ring[kind].seq;
	unlock();
	return c;
}

unsigned input_events(int kind, uint32_t *cursor, InputEvent *out, unsigned max,
		      int *lost)
{
	lock();
	uint32_t head = g_ring[kind].seq;
	*lost = head - *cursor > RING;
	if (*lost)
		*cursor = head - RING;
	unsigned n = 0;
	while (*cursor != head && n < max)
		out[n++] = g_ring[kind].ev[(*cursor)++ % RING];
	unlock();
	return n;
}

void input_set_notify(int kind, void (*fn)(int kind))
{
	lock();
	g_ring[kind].notify = fn;
	unlock();
}

/* --- gamepads -------------------------------------------------------------------------------------- */
void input_prefer_pad(uint32_t id)
{
	SDL_SetAtomicU32(&g_prefer, id);
}

/* Under lock(): refreshes cached gamepad handles from SDL. */
static void pad_refresh(uint32_t first, uint64_t now)
{
	int n = 0;
	SDL_JoystickID *ids = SDL_GetGamepads(&n);

	for (int i = 1; first && ids && i < n; ++i) {
		if (ids[i] == first) {
			memmove(ids + 1, ids, sizeof(*ids) * (size_t)i);
			ids[0] = first;
			break;
		}
	}
	int count = !ids || n <= 0 ? 0 : (n > MAX_PADS ? MAX_PADS : n);

	for (int i = 0; i < count; ++i)
		g_pads[i] = SDL_GetGamepadFromID(ids[i]);
	g_pad_count = count;
	g_pad_total = ids && n > 0 ? n : 0;
	SDL_free(ids);
	g_pad_cached_prefer = first;
	g_pad_dirty = 0;
	g_pad_refresh_ns = now;
}

static void pad_ensure(void)
{
	uint32_t first = SDL_GetAtomicU32(&g_prefer);
	uint64_t now = rt_monotonic_ns();

	if (g_pad_dirty || !g_pad_refresh_ns || first != g_pad_cached_prefer ||
	    now - g_pad_refresh_ns >= 1000000000ull)
		pad_refresh(first, now);
}

static SDL_Gamepad *pad(int index)
{
	SDL_Gamepad *p;

	lock();
	pad_ensure();
	p = index >= 0 && index < g_pad_count ? g_pads[index] : NULL;
	unlock();
	return p;
}

int input_pad_count(void)
{
	int n;

	lock();
	pad_ensure();
	n = g_pad_total;
	unlock();
	return n;
}

const char *input_pad_name(int index)
{
	SDL_Gamepad *p = pad(index);
	return p ? SDL_GetGamepadName(p) : NULL;
}

/* Config > Controller recording a control (host/padmap.c): every pad reads as connected and at rest */
static SDL_AtomicInt g_hold;
void input_hold_pads(int hold)
{
	if (SDL_GetAtomicInt(&g_hold) != (hold != 0))
		rt_log("[recomp] input: the pads %s\n",
		       hold ? "held at rest (a control being recorded)" :
			      "read again");
	SDL_SetAtomicInt(&g_hold, hold != 0);
}

/*
 * Camera zoom from the pad. Hold L and push the right stick up or down:
 * that turns the mouse wheel, which the game zooms with on a PC. Up zooms
 * in. One step comes at once, then 8 to 30 a second as the stick goes
 * further.
 *
 * L is the game's Autorun by default, so its press waits. Released within
 * ZOOM_WAIT_NS without the stick, the game gets a short tap of L. Held
 * longer, the game sees it held. If the stick moves first, the press
 * belongs to the zoom and the game never sees it. While L waits or zooms,
 * the game sees the stick's up and down at rest; left and right still
 * turn the camera.
 *
 * On by default on the Switch (FFXI_PAD_ZOOM=0 turns it off), elsewhere
 * with FFXI_PAD_ZOOM=1.
 */
#define ZOOM_DEAD 10000 /* stick travel (of 32767) before the wheel turns */
#define ZOOM_WAIT_NS 300000000ull /* L alone this long is the game's */
#define ZOOM_TAP_NS 80000000ull /* a tap of L: a few game frames */

static int zoom_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_PAD_ZOOM");
#if defined(__SWITCH__)
		on = !(e && *e == '0');
#else
		on = e && *e == '1';
#endif
	}
	return on;
}

enum { Z_IDLE, Z_WAIT, Z_ZOOM, Z_PASS };
static int g_zstate; /* L, as the zoom has it */
static uint64_t g_zsince; /* when L went down */
static uint64_t g_ztap_until; /* a tap of L the game sees until then */

/*
 * Called on each read of the pad (the game reads it every frame): tracks
 * L and sends the wheel steps owed since the last read.
 */
static void zoom_tick(SDL_Gamepad *p)
{
	/* acc: the steps owed, in billionths of a step */
	static uint64_t last, acc;
	static int was;

	if (!zoom_on())
		return;
	uint64_t now = rt_monotonic_ns(),
		 dt = last && now > last ? now - last : 0;
	last = now;
	if (dt > 100000000u)
		dt = 100000000u; /* (a gap between reads: no burst after it) */
	int l = !SDL_GetAtomicInt(&g_hold) &&
		SDL_GetGamepadButton(p, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
	int v = SDL_GetGamepadAxis(p, SDL_GAMEPAD_AXIS_RIGHTY);
	int a = v < 0 ? -v : v;

	if (!l) {
		if (g_zstate == Z_WAIT) /* a tap: the game's L now */
			g_ztap_until = now + ZOOM_TAP_NS;
		g_zstate = Z_IDLE;
	} else if (g_zstate == Z_IDLE) {
		g_zstate = Z_WAIT;
		g_zsince = now;
	}
	if (g_zstate == Z_WAIT && a >= ZOOM_DEAD)
		g_zstate = Z_ZOOM;
	else if (g_zstate == Z_WAIT && now - g_zsince >= ZOOM_WAIT_NS)
		g_zstate = Z_PASS;
	if (g_zstate != Z_ZOOM || a < ZOOM_DEAD) {
		was = 0;
		acc = 0;
		return;
	}
	if (!was) {
		was = 1;
		acc = 1000000000u; /* the first step at once */
	}
	acc += dt * (uint64_t)(8 + 22 * (a - ZOOM_DEAD) / (32767 - ZOOM_DEAD));
	/*
	 * An SDL wheel event at the window's centre, as a real wheel sends.
	 * user32.c's pump turns it into WM_MOUSEWHEEL, which the game zooms
	 * on, and DirectInput's wheel (input_sdl_event).
	 */
	SDL_Window *win = SDL_GetKeyboardFocus();
	int ww = 0, wh = 0;

	if (win)
		SDL_GetWindowSize(win, &ww, &wh);
	while (acc >= 1000000000u) {
		acc -= 1000000000u;
		SDL_Event e;

		memset(&e, 0, sizeof(e));
		e.type = SDL_EVENT_MOUSE_WHEEL;
		e.wheel.timestamp = SDL_GetTicksNS();
		e.wheel.windowID = win ? SDL_GetWindowID(win) : 0;
		/* Stick up is negative; the wheel turned forward zooms in. */
		e.wheel.y = v < 0 ? 1.0f : -1.0f;
		e.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
		e.wheel.mouse_x = (float)ww * 0.5f,
		e.wheel.mouse_y = (float)wh * 0.5f;
		SDL_PushEvent(&e);
	}
}

static Sint16 pad_axis(SDL_Gamepad *p, SDL_GamepadAxis a)
{
	if (SDL_GetAtomicInt(&g_hold))
		return 0;
	if (a == SDL_GAMEPAD_AXIS_RIGHTY && zoom_on() &&
	    (g_zstate == Z_WAIT || g_zstate == Z_ZOOM))
		return 0;
	return SDL_GetGamepadAxis(p, a);
}

static bool pad_button(SDL_Gamepad *p, SDL_GamepadButton b)
{
	if (SDL_GetAtomicInt(&g_hold))
		return false;
	if (b == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER && zoom_on())
		return g_zstate == Z_PASS || rt_monotonic_ns() < g_ztap_until;
	return SDL_GetGamepadButton(p, b);
}

static uint32_t pad_pov(SDL_Gamepad *p)
{
	int up = pad_button(p, SDL_GAMEPAD_BUTTON_DPAD_UP);
	int down = pad_button(p, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
	int left = pad_button(p, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
	int right = pad_button(p, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
	int dx = right - left, dy = down - up;

	if (dx || dy) {
		static const uint32_t angle[3][3] = { { 31500, 0, 4500 },
						      { 27000, 0xFFFFFFFFu,
							9000 },
						      { 22500, 18000, 13500 } };
		return angle[dy + 1][dx + 1];
	}
	return 0xFFFFFFFFu;
}

static int16_t flip(int16_t v)
{
	return v == -32768 ? 32767 : (int16_t)-v;
}

int input_xpad(int index, XPad *x)
{
	SDL_Gamepad *p = pad(index);

	if (p)
		zoom_tick(p);
	memset(x, 0, sizeof *x);
	if (!p)
		return 0;
	static const struct {
		SDL_GamepadButton b;
		uint16_t bit;
	} MAP[] = {
		{ SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0001 },
		{ SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0002 },
		{ SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0004 },
		{ SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0008 },
		{ SDL_GAMEPAD_BUTTON_START, 0x0010 },
		{ SDL_GAMEPAD_BUTTON_BACK, 0x0020 },
		{ SDL_GAMEPAD_BUTTON_LEFT_STICK, 0x0040 },
		{ SDL_GAMEPAD_BUTTON_RIGHT_STICK, 0x0080 },
		{ SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0100 },
		{ SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0200 },
		{ SDL_GAMEPAD_BUTTON_SOUTH, 0x1000 },
		{ SDL_GAMEPAD_BUTTON_EAST, 0x2000 },
		{ SDL_GAMEPAD_BUTTON_WEST, 0x4000 },
		{ SDL_GAMEPAD_BUTTON_NORTH, 0x8000 },
	};
	for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; ++i)
		if (pad_button(p, MAP[i].b))
			x->buttons |= MAP[i].bit;
	x->lt = (uint8_t)(pad_axis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
	x->rt = (uint8_t)(pad_axis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
	x->lx = pad_axis(p, SDL_GAMEPAD_AXIS_LEFTX);
	x->ly = flip(pad_axis(
		p, SDL_GAMEPAD_AXIS_LEFTY)); /* SDL: down is positive */
	x->rx = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTX);
	x->ry = flip(pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTY));
	return 1;
}

int input_pad_dinput(int index, uint8_t state[80], uint32_t xbits[32])
{
	SDL_Gamepad *p = pad(index);

	if (p)
		zoom_tick(p);
	memset(state, 0, 80);
	memset(xbits, 0, 32 * sizeof *xbits);
	if (!p)
		return 0;
#define B(name) SDL_GAMEPAD_BUTTON_##name
	enum { LT = B(COUNT), RT, NONE };
	/* each pad's buttons in its own DirectInput order (XIUI's device schemes, after tCrossBar) */
	static const int SONY[] = { B(WEST),
				    B(SOUTH),
				    B(EAST),
				    B(NORTH),
				    B(LEFT_SHOULDER),
				    B(RIGHT_SHOULDER),
				    LT,
				    RT,
				    B(BACK),
				    B(START),
				    B(LEFT_STICK),
				    B(RIGHT_STICK),
				    B(GUIDE),
				    B(TOUCHPAD),
				    B(MISC1) };
	static const int SWITCH[] = { B(SOUTH),
				      B(EAST),
				      B(WEST),
				      B(NORTH),
				      B(LEFT_SHOULDER),
				      B(RIGHT_SHOULDER),
				      LT,
				      RT,
				      B(BACK),
				      B(START),
				      B(LEFT_STICK),
				      B(RIGHT_STICK),
				      B(GUIDE),
				      B(MISC1) };
	static const int STADIA[] = { B(SOUTH),
				      B(EAST),
				      B(WEST),
				      B(NORTH),
				      B(LEFT_SHOULDER),
				      B(RIGHT_SHOULDER),
				      B(LEFT_STICK),
				      B(RIGHT_STICK),
				      B(BACK),
				      B(START),
				      B(GUIDE),
				      RT,
				      LT,
				      NONE /* the assistant: SDL has no name */,
				      B(MISC1) };
	static const int XBOX[] = {
		B(SOUTH),	  B(EAST),	     B(WEST), B(NORTH),
		B(LEFT_SHOULDER), B(RIGHT_SHOULDER), B(BACK), B(START),
		B(LEFT_STICK),	  B(RIGHT_STICK),    B(GUIDE)
	};
	static const uint32_t XBIT[NONE] = {
		/* the XPad buttons (input_xpad) each is */
		[B(DPAD_UP)] = 0x0001,	     [B(DPAD_DOWN)] = 0x0002,
		[B(DPAD_LEFT)] = 0x0004,     [B(DPAD_RIGHT)] = 0x0008,
		[B(START)] = 0x0010,	     [B(BACK)] = 0x0020,
		[B(LEFT_STICK)] = 0x0040,    [B(RIGHT_STICK)] = 0x0080,
		[B(LEFT_SHOULDER)] = 0x0100, [B(RIGHT_SHOULDER)] = 0x0200,
		[B(SOUTH)] = 0x1000,	     [B(EAST)] = 0x2000,
		[B(WEST)] = 0x4000,	     [B(NORTH)] = 0x8000,
		[LT] = INPUT_XPAD_LT,	     [RT] = INPUT_XPAD_RT,
	};
#undef B
	SDL_GamepadType type = SDL_GetGamepadType(p);
	const int *order = XBOX;
	size_t n = sizeof XBOX / sizeof *XBOX;
	if (type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5)
		order = SONY, n = sizeof SONY / sizeof *SONY;
	else if (type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO)
		order = SWITCH, n = sizeof SWITCH / sizeof *SWITCH;
	else if (SDL_GetGamepadVendor(p) == 0x18D1 &&
		 SDL_GetGamepadProduct(p) == 0x9400) /* Stadia */
		order = STADIA, n = sizeof STADIA / sizeof *STADIA;
	int32_t lt = pad_axis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
	int32_t rt = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
	for (size_t i = 0; i < n; ++i) {
		int b = order[i];
		int down;
		if (b == LT || b == RT)
			down = (b == LT ? lt : rt) >
			       8192; /* a quarter of the way down */
		else
			down = b != NONE && pad_button(p, (SDL_GamepadButton)b);
		state[48 + i] = down ? 0x80 : 0;
		xbits[i] = b == NONE ? 0 : XBIT[b];
	}
	/* axes 0..65535, centred at 32768; the triggers 0 when up. X Y the left stick; Z Rz the right
     * stick and Rx Ry the triggers, or as the Xbox pad has them: Z both triggers, Rx Ry the right stick */
	int32_t lx = pad_axis(p, SDL_GAMEPAD_AXIS_LEFTX) + 32768;
	int32_t ly = pad_axis(p, SDL_GAMEPAD_AXIS_LEFTY) + 32768;
	int32_t rx = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTX) + 32768;
	int32_t ry = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTY) + 32768;
	int32_t axes[6] = { lx, ly, rx, lt * 2, rt * 2, ry };
	if (order == XBOX)
		axes[2] = 32768 + (lt - rt) / 2, axes[3] = rx, axes[4] = ry,
		axes[5] = 32768;
	memcpy(state, axes, sizeof axes);
	uint32_t pov = pad_pov(p);

	memcpy(state + 32, &pov, 4);
	memset(state + 36, 0xFF, 12); /* the other three POVs: centred */
	return 1;
}

void input_rumble(int index, uint16_t low, uint16_t high)
{
	SDL_Gamepad *p = pad(index);
	if (p)
		SDL_RumbleGamepad(p, low, high,
				  (low || high) ? 0xFFFFFFFFu : 0);
}

int input_pad_state(int index, PadState *s)
{
	SDL_Gamepad *p = pad(index);

	if (p)
		zoom_tick(p);
	memset(s, 0, sizeof *s);
	s->pov = 0xFFFFFFFFu;
	if (!p)
		return 0;
	s->x = pad_axis(p, SDL_GAMEPAD_AXIS_LEFTX);
	s->y = pad_axis(p, SDL_GAMEPAD_AXIS_LEFTY);
	s->rx = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTX);
	s->ry = pad_axis(p, SDL_GAMEPAD_AXIS_RIGHTY);
	/* triggers 0..32767 each: one axis, as XInput devices show in DirectInput */
	s->z = (pad_axis(p, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) -
		pad_axis(p, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)) /
	       2;
	static const SDL_GamepadButton order[11] = {
		SDL_GAMEPAD_BUTTON_SOUTH,
		SDL_GAMEPAD_BUTTON_EAST,
		SDL_GAMEPAD_BUTTON_WEST,
		SDL_GAMEPAD_BUTTON_NORTH,
		SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
		SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
		SDL_GAMEPAD_BUTTON_BACK,
		SDL_GAMEPAD_BUTTON_START,
		SDL_GAMEPAD_BUTTON_LEFT_STICK,
		SDL_GAMEPAD_BUTTON_RIGHT_STICK,
		SDL_GAMEPAD_BUTTON_GUIDE
	};
	for (int i = 0; i < 11; ++i)
		s->buttons[i] = pad_button(p, order[i]) ? 0x80 : 0;
	s->pov = pad_pov(p);
	return 1;
}
