/*
 * The SDL3 calls the runtime and the sign-in screen make, for the Wii,
 * which has no SDL3. Like platforms/switch/sdl_nx.c without libnx: built
 * against SDL3's headers for the types and linked in place of SDL3.
 *
 * One window, the TV. Wii Remote 1 and its Classic Controller are the
 * gamepad and the Remote's pointer the mouse. No keyboard yet. Audio is
 * mixed and dropped, paced to the clock: the game still needs DirectSound's
 * cursors to move and its notifications to fire.
 */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <ogc/lwp_watchdog.h>

#include "exit_wii.h"
#include "input.h"
#include "pads_wii.h"
#include "plat.h"
#include "runtime.h"
#include "wii_wide.h"
#if __has_include("build.h")
/* FFXI_MOUSE_CURSOR, FFXI_UI_RECT: the game's cursor, per build. */
#include "build.h"
#endif

#define lock(l) pthread_mutex_lock(l)
#define unlock(l) pthread_mutex_unlock(l)

#define APP_DIR "sd:/apps/xi-on-anything"
/* 640, or 850 when the game draws for 16:9. */
#define VIEW_W xi_wii_view_w()
#define VIEW_H 480

static void sleep_ns(uint64_t ns)
{
	struct timespec t = { (time_t)(ns / 1000000000u),
			      (long)(ns % 1000000000u) };
	while (nanosleep(&t, &t) != 0 && errno == EINTR)
		;
}

struct SDL_Mutex {
	/* Recursive, as SDL's are. */
	pthread_mutex_t m;
};

SDL_Mutex *SDL_CreateMutex(void)
{
	SDL_Mutex *m = (SDL_Mutex *)calloc(1, sizeof(*m));

	if (m) {
		pthread_mutexattr_t a;

		pthread_mutexattr_init(&a);
		pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
		pthread_mutex_init(&m->m, &a);
		pthread_mutexattr_destroy(&a);
	}
	return m;
}
void SDL_LockMutex(SDL_Mutex *m)
{
	if (m)
		pthread_mutex_lock(&m->m);
}
bool SDL_TryLockMutex(SDL_Mutex *m)
{
	return !m || pthread_mutex_trylock(&m->m) == 0;
}
void SDL_UnlockMutex(SDL_Mutex *m)
{
	if (m)
		pthread_mutex_unlock(&m->m);
}
void SDL_DestroyMutex(SDL_Mutex *m)
{
	if (m) {
		pthread_mutex_destroy(&m->m);
		free(m);
	}
}

const char *SDL_GetError(void)
{
	return "not available in the Wii build";
}
void SDL_free(void *p)
{
	free(p);
}
void *SDL_malloc(size_t n)
{
	return malloc(n);
}
int SDL_snprintf(char *text, size_t maxlen, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(text, maxlen, fmt, ap);

	va_end(ap);
	return n;
}
bool SDL_SetHint(const char *name, const char *value)
{
	(void)name;
	(void)value;
	return true;
}
const char *SDL_GetHint(const char *name)
{
	(void)name;
	return NULL;
}
bool SDL_GetHintBoolean(const char *name, bool default_value)
{
	(void)name;
	return default_value;
}
bool SDL_SetAppMetadata(const char *name, const char *version, const char *id)
{
	(void)name;
	(void)version;
	(void)id;
	return true;
}
bool SDL_Init(SDL_InitFlags flags)
{
	(void)flags;
	return true;
}
bool SDL_InitSubSystem(SDL_InitFlags flags)
{
	(void)flags;
	return true;
}
void SDL_QuitSubSystem(SDL_InitFlags flags)
{
	(void)flags;
}
void SDL_Quit(void)
{
}
/*
 * Nothing is reported initialized, so callers that check take their
 * paths for no SDL.
 */
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags)
{
	(void)flags;
	return 0;
}

static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
Uint64 SDL_GetTicks(void)
{
	return now_ns() / 1000000u;
}
Uint64 SDL_GetTicksNS(void)
{
	return now_ns();
}
void SDL_Delay(Uint32 ms)
{
	sleep_ns((uint64_t)ms * 1000000u);
}

static char *g_clipboard;
bool SDL_SetClipboardText(const char *text)
{
	free(g_clipboard);
	g_clipboard = text ? strdup(text) : NULL;
	return true;
}
bool SDL_HasClipboardText(void)
{
	return g_clipboard && *g_clipboard;
}
/* Freed with SDL_free. */
char *SDL_GetClipboardText(void)
{
	return strdup(g_clipboard ? g_clipboard : "");
}

#define QUEUE 1024
static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static SDL_Event g_queue[QUEUE];
static unsigned int g_qhead, g_qtail;
/* SDL_EVENT_TEXT_INPUT points at these. */
static char g_text[QUEUE][32];

static int push(const SDL_Event *e)
{
	lock(&g_qlock);
	unsigned int next = (g_qtail + 1) % QUEUE;
	int ok = next != g_qhead;

	if (ok) {
		g_queue[g_qtail] = *e;
		if (e->type == SDL_EVENT_TEXT_INPUT) {
			snprintf(g_text[g_qtail], sizeof(g_text[0]), "%s",
				 e->text.text);
			g_queue[g_qtail].text.text = g_text[g_qtail];
		}
		g_qtail = next;
	}
	unlock(&g_qlock);
	return ok;
}

static void poll_input(void);

bool SDL_PollEvent(SDL_Event *e)
{
	poll_input();
	lock(&g_qlock);
	int any = g_qhead != g_qtail;

	if (any) {
		*e = g_queue[g_qhead];
		g_qhead = (g_qhead + 1) % QUEUE;
	}
	unlock(&g_qlock);
	return any;
}
void SDL_PumpEvents(void)
{
	poll_input();
}
bool SDL_PushEvent(SDL_Event *e)
{
	return push(e);
}

/* The one window is the screen. */
#define WINDOW_ID 1
struct SDL_Window {
	int w, h;
	SDL_WindowFlags flags;
};
static SDL_Window g_window;
static int g_have_window;

SDL_Window *SDL_CreateWindow(const char *title, int w, int h,
			     SDL_WindowFlags flags)
{
	(void)title;
	g_window.w = w, g_window.h = h,
	g_window.flags = flags & SDL_WINDOW_HIDDEN;
	g_have_window = 1;
	return &g_window;
}
void SDL_DestroyWindow(SDL_Window *w)
{
	(void)w;
	g_have_window = 0;
}
SDL_WindowID SDL_GetWindowID(SDL_Window *w)
{
	return w ? WINDOW_ID : 0;
}
SDL_Window *SDL_GetWindowFromID(SDL_WindowID id)
{
	return id == WINDOW_ID && g_have_window ? &g_window : NULL;
}
bool SDL_SetWindowPosition(SDL_Window *w, int x, int y)
{
	(void)w;
	(void)x;
	(void)y;
	return true;
}
bool SDL_GetWindowPosition(SDL_Window *w, int *x, int *y)
{
	(void)w;
	if (x)
		*x = 0;
	if (y)
		*y = 0;
	return true;
}
bool SDL_SetWindowSize(SDL_Window *w, int width, int height)
{
	if (w) {
		w->w = width;
		w->h = height;
	}
	return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *width, int *height)
{
	(void)w;
	if (width)
		*width = VIEW_W;
	if (height)
		*height = VIEW_H;
	return true;
}
bool SDL_GetWindowSize(SDL_Window *w, int *width, int *height)
{
	return SDL_GetWindowSizeInPixels(w, width, height);
}
bool SDL_GetWindowSafeArea(SDL_Window *w, SDL_Rect *r)
{
	if (r) {
		r->x = r->y = 0;
		SDL_GetWindowSizeInPixels(w, &r->w, &r->h);
	}
	return true;
}
bool SDL_SetTextInputArea(SDL_Window *w, const SDL_Rect *r, int cursor)
{
	(void)w;
	(void)r;
	(void)cursor;
	return true;
}
SDL_Window *SDL_GetWindowFromEvent(const SDL_Event *e)
{
	(void)e;
	return g_have_window ? &g_window : NULL;
}
SDL_Window *SDL_GetKeyboardFocus(void)
{
	return g_have_window ? &g_window : NULL;
}
SDL_Window *SDL_GetMouseFocus(void)
{
	return g_have_window ? &g_window : NULL;
}
bool SDL_ShowWindow(SDL_Window *w)
{
	if (w)
		w->flags &= ~SDL_WINDOW_HIDDEN;
	return true;
}
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w)
{
	return w ? w->flags | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_INPUT_FOCUS :
		   0;
}
bool SDL_SetWindowTitle(SDL_Window *w, const char *title)
{
	(void)w;
	(void)title;
	return true;
}
bool SDL_HideWindow(SDL_Window *w)
{
	if (w)
		w->flags |= SDL_WINDOW_HIDDEN;
	return true;
}
bool SDL_SetWindowFullscreen(SDL_Window *w, bool on)
{
	(void)w;
	(void)on;
	return true;
} /* the screen is the window */
bool SDL_SyncWindow(SDL_Window *w)
{
	(void)w;
	return true;
}
bool SDL_RaiseWindow(SDL_Window *w)
{
	(void)w;
	return true;
}
float SDL_GetWindowPixelDensity(SDL_Window *w)
{
	(void)w;
	return 1.0f;
}
float SDL_GetWindowDisplayScale(SDL_Window *w)
{
	(void)w;
	return 1.0f;
}
bool SDL_SetWindowFullscreenMode(SDL_Window *w, const SDL_DisplayMode *m)
{
	(void)w;
	(void)m;
	return true;
}
bool SDL_SetWindowBordered(SDL_Window *w, bool on)
{
	(void)w;
	(void)on;
	return true;
}
bool SDL_SetWindowResizable(SDL_Window *w, bool on)
{
	(void)w;
	(void)on;
	return true;
}
bool SDL_SetWindowMinimumSize(SDL_Window *w, int x, int y)
{
	(void)w;
	(void)x;
	(void)y;
	return true;
}
bool SDL_SetWindowMaximumSize(SDL_Window *w, int x, int y)
{
	(void)w;
	(void)x;
	(void)y;
	return true;
}
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w)
{
	(void)w;
	return 1;
}
SDL_Window **SDL_GetWindows(int *count)
{
	SDL_Window **w = (SDL_Window **)calloc(2, sizeof(*w));
	int n = g_have_window && w ? 1 : 0;

	if (n)
		w[0] = &g_window;
	if (count)
		*count = n;
	return w;
}

/* Properties: only the ones the callers here pass and read. */
#define PROPS 8
struct Props {
	int used;
	Sint64 type;
	int has_text;
	/* "xi.textinput.text" */
	char text[256];
};
static struct Props g_props[PROPS];
static pthread_mutex_t g_prlock = PTHREAD_MUTEX_INITIALIZER;

SDL_PropertiesID SDL_CreateProperties(void)
{
	lock(&g_prlock);
	SDL_PropertiesID id = 0;

	for (int i = 0; i < PROPS && !id; ++i)
		if (!g_props[i].used) {
			memset(&g_props[i], 0, sizeof(g_props[i]));
			g_props[i].used = 1;
			g_props[i].type = SDL_TEXTINPUT_TYPE_TEXT;
			id = (SDL_PropertiesID)(i + 1);
		}
	unlock(&g_prlock);
	return id;
}
static struct Props *props(SDL_PropertiesID id)
{
	return id >= 1 && id <= PROPS && g_props[id - 1].used ?
		       &g_props[id - 1] :
		       NULL;
}
void SDL_DestroyProperties(SDL_PropertiesID id)
{
	struct Props *p = props(id);

	if (p)
		p->used = 0;
}
bool SDL_SetNumberProperty(SDL_PropertiesID id, const char *name, Sint64 value)
{
	struct Props *p = props(id);

	if (p && !strcmp(name, SDL_PROP_TEXTINPUT_TYPE_NUMBER))
		p->type = value;
	return true;
}
Sint64 SDL_GetNumberProperty(SDL_PropertiesID id, const char *name,
			     Sint64 default_value)
{
	struct Props *p = props(id);

	return p && !strcmp(name, SDL_PROP_TEXTINPUT_TYPE_NUMBER) ?
		       p->type :
		       default_value;
}
bool SDL_SetStringProperty(SDL_PropertiesID id, const char *name,
			   const char *value)
{
	struct Props *p = props(id);

	if (p && !strcmp(name, "xi.textinput.text")) {
		snprintf(p->text, sizeof(p->text), "%s", value ? value : "");
		p->has_text = 1;
	}
	return true;
}
const char *SDL_GetStringProperty(SDL_PropertiesID id, const char *name,
				  const char *default_value)
{
	struct Props *p = props(id);

	return p && !strcmp(name, "xi.textinput.text") ? p->text :
							 default_value;
}
bool SDL_SetBooleanProperty(SDL_PropertiesID id, const char *name, bool value)
{
	(void)id;
	(void)name;
	(void)value;
	return true;
}
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *w)
{
	(void)w;
	return 0;
}
void *SDL_GetPointerProperty(SDL_PropertiesID id, const char *name,
			     void *default_value)
{
	(void)id;
	(void)name;
	return default_value;
}

/* No text input yet. */
bool SDL_StartTextInput(SDL_Window *w)
{
	(void)w;
	return true;
}
bool SDL_StartTextInputWithProperties(SDL_Window *w, SDL_PropertiesID id)
{
	(void)w;
	(void)id;
	return true;
}
bool SDL_StopTextInput(SDL_Window *w)
{
	(void)w;
	return true;
}
bool SDL_TextInputActive(SDL_Window *w)
{
	(void)w;
	return false;
}
bool SDL_ScreenKeyboardShown(SDL_Window *w)
{
	(void)w;
	return false;
}
bool SDL_HasScreenKeyboardSupport(void)
{
	return false;
}

SDL_DisplayID SDL_GetPrimaryDisplay(void)
{
	return 1;
}
const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID id)
{
	static SDL_DisplayMode m;
	(void)id;
	m.displayID = 1;
	m.format = SDL_PIXELFORMAT_XRGB8888;
	m.w = VIEW_W;
	m.h = VIEW_H;
	m.pixel_density = 1.0f;
	m.refresh_rate = 60.0f;
	return &m;
}
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID id)
{
	return SDL_GetDesktopDisplayMode(id);
}
/* The one mode: the screen. */
SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID id, int *count)
{
	SDL_DisplayMode **list = (SDL_DisplayMode **)calloc(
		1, 2 * sizeof(*list) + sizeof(SDL_DisplayMode));
	if (!list) {
		if (count)
			*count = 0;
		return NULL;
	}
	SDL_DisplayMode *m = (SDL_DisplayMode *)(list + 2);
	*m = *SDL_GetDesktopDisplayMode(id);
	list[0] = m;
	if (count)
		*count = 1;
	return list;
}
SDL_DisplayID *SDL_GetDisplays(int *count)
{
	SDL_DisplayID *d = (SDL_DisplayID *)calloc(2, sizeof(*d));

	if (d)
		d[0] = 1;
	if (count)
		*count = d ? 1 : 0;
	return d;
}
bool SDL_GetDisplayBounds(SDL_DisplayID id, SDL_Rect *r)
{
	(void)id;
	if (r) {
		r->x = r->y = 0;
		r->w = VIEW_W;
		r->h = VIEW_H;
	}
	return true;
}
bool SDL_GetDisplayUsableBounds(SDL_DisplayID id, SDL_Rect *r)
{
	return SDL_GetDisplayBounds(id, r);
}

/* The mouse is the Remote's pointer. No keyboard. */
static pthread_mutex_t g_mlock = PTHREAD_MUTEX_INITIALIZER;
static float g_mx, g_my;
static SDL_MouseButtonFlags g_mbuttons;
static bool g_keystate[SDL_SCANCODE_COUNT];

const bool *SDL_GetKeyboardState(int *numkeys)
{
	if (numkeys)
		*numkeys = SDL_SCANCODE_COUNT;
	return g_keystate;
}
bool SDL_OpenURL(const char *url)
{
	(void)url;
	return false;
}

SDL_Keymod SDL_GetModState(void)
{
	return 0;
}

SDL_MouseButtonFlags SDL_GetMouseState(float *x, float *y)
{
	lock(&g_mlock);
	if (x)
		*x = g_mx;
	if (y)
		*y = g_my;
	SDL_MouseButtonFlags b = g_mbuttons;

	unlock(&g_mlock);
	return b;
}
SDL_MouseButtonFlags SDL_GetGlobalMouseState(float *x, float *y)
{
	return SDL_GetMouseState(x, y);
}
SDL_MouseButtonFlags SDL_GetRelativeMouseState(float *x, float *y)
{
	if (x)
		*x = 0;
	if (y)
		*y = 0;
	return 0;
}
bool SDL_SetWindowRelativeMouseMode(SDL_Window *w, bool on)
{
	(void)w;
	(void)on;
	return true;
}
bool SDL_ShowCursor(void)
{
	return true;
}
bool SDL_HideCursor(void)
{
	return true;
}
bool SDL_CursorVisible(void)
{
	return false;
}

/* The game puts the pointer somewhere (SetCursorPos). It moves there. */
static void mouse_move(float x, float y)
{
	lock(&g_mlock);
	g_mx = x;
	g_my = y;
	SDL_MouseButtonFlags b = g_mbuttons;

	unlock(&g_mlock);
	SDL_Event e;

	memset(&e, 0, sizeof(e));
	e.type = SDL_EVENT_MOUSE_MOTION;
	e.motion.windowID = WINDOW_ID;
	e.motion.state = b;
	/* No xrel: DirectInput's motion comes from cursor_follow. */
	e.motion.x = x;
	e.motion.y = y;
	push(&e);
}
bool SDL_WarpMouseGlobal(float x, float y)
{
	mouse_move(x, y);
	return true;
}
void SDL_WarpMouseInWindow(SDL_Window *w, float x, float y)
{
	(void)w;
	SDL_WarpMouseGlobal(x, y);
}

static void mouse_button(int button, int down)
{
	lock(&g_mlock);
	if (down)
		g_mbuttons |= SDL_BUTTON_MASK(button);
	else
		g_mbuttons &= ~SDL_BUTTON_MASK(button);
	float x = g_mx, y = g_my;

	unlock(&g_mlock);
	SDL_Event e;

	memset(&e, 0, sizeof(e));
	e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
	e.button.windowID = WINDOW_ID;
	e.button.button = (Uint8)button;
	e.button.down = down != 0;
	e.button.clicks = 1;
	e.button.x = x;
	e.button.y = y;
	push(&e);
}

static void mouse_wheel(int notches)
{
	lock(&g_mlock);
	float x = g_mx, y = g_my;

	unlock(&g_mlock);
	SDL_Event e;

	memset(&e, 0, sizeof(e));
	e.type = SDL_EVENT_MOUSE_WHEEL;
	e.wheel.windowID = WINDOW_ID;
	e.wheel.y = (float)notches;
	e.wheel.integer_y = notches;
	e.wheel.mouse_x = x;
	e.wheel.mouse_y = y;
	push(&e);
}

/*
 * The controller: Wii Remote 1 and its Classic Controller, read once a
 * frame from the game's pump (poll_input) and mapped by wii_pad.h. One
 * gamepad, there while Remote 1 is. FFXI_WII_PAD=0: none, and the mouse
 * never moves.
 */
#define PAD_ID 1
struct SDL_Gamepad {
	int open;
};
static SDL_Gamepad g_pad;
static pthread_mutex_t g_plock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	int connected;
	/* Bit n is SDL_GamepadButton n. */
	uint32_t buttons;
	int16_t axes[SDL_GAMEPAD_AXIS_COUNT];
} g_padstate;

static void audio_report(void);

static void gamepad_event(Uint32 type, int button, int down)
{
	SDL_Event e;

	memset(&e, 0, sizeof(e));
	e.type = type;
	if (type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
	    type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
		e.gbutton.which = PAD_ID;
		e.gbutton.button = (Uint8)button;
		e.gbutton.down = down != 0;
	} else {
		e.gdevice.which = PAD_ID;
	}
	push(&e);
}

/*
 * Brings the game's cursor to the pointer (xi_pad_cursor_step). It is
 * measured against the cursor object (FFXI_MOUSE_CURSOR) in the
 * interface's units (FFXI_UI_RECT). A build without those addresses gets
 * the pointer's own motion instead, which drifts with the interface's
 * scale and the game's clamping.
 */
static void cursor_follow(const struct XiPadOut *out,
			  const struct XiPadView *view)
{
	static struct XiPadCursor c;
	static float lx = -1, ly;
	int32_t cx = -1, cy = -1, uw = 0, uh = 0, dx, dy;

#if defined(FFXI_MOUSE_CURSOR) && defined(FFXI_UI_RECT)
	uint32_t obj = rd32(FFXI_MOUSE_CURSOR);

	if (obj >= 0x10000u) {
		cx = (int32_t)rd32(obj + 4);
		cy = (int32_t)rd32(obj + 8);
		uw = (int16_t)rd16(FFXI_UI_RECT + 4) -
		     (int16_t)rd16(FFXI_UI_RECT);
		uh = (int16_t)rd16(FFXI_UI_RECT + 6) -
		     (int16_t)rd16(FFXI_UI_RECT + 2);
	}
#endif
	xi_pad_cursor_aim(&c, out);
	if (uw > 0 && uh > 0 && uw <= 4096 && uh <= 4096) {
		if (xi_pad_cursor_step(&c, view->w, view->h, uw, uh, cx, cy,
				       &dx, &dy))
			input_mouse_set(dx, dy);
	} else if (out->move) {
		if (lx >= 0)
			input_mouse_set((int32_t)lrintf(out->mx - lx),
					(int32_t)lrintf(out->my - ly));
		lx = out->mx;
		ly = out->my;
	}
}

static int pads_wanted(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_PAD");

		on = !(e && e[0] == '0');
		rt_log("[wii] controls: %s; the picture %s, the client %dx480\n",
		       on ? "Wii Remote 1 and its Classic Controller" : "none",
		       xi_wii_wide()	  ? "16:9" :
		       xi_wii_pillarbox() ? "4:3, pillarboxed" :
					    "4:3",
		       VIEW_W);
	}
	return on;
}

static void pad_store(const struct XiPadIn *in, const struct XiPadOut *out)
{
	uint32_t changed;
	int was;

	lock(&g_plock);
	was = g_padstate.connected;
	changed = g_padstate.buttons ^ out->buttons;
	g_padstate.connected = out->connected;
	g_padstate.buttons = out->buttons;
	memcpy(g_padstate.axes, out->axes, sizeof(out->axes));
	unlock(&g_plock);
	if (!was != !out->connected) {
		gamepad_event(out->connected ? SDL_EVENT_GAMEPAD_ADDED :
					       SDL_EVENT_GAMEPAD_REMOVED,
			      0, 0);
		rt_log("[wii] controls: Wii Remote 1 %s%s\n",
		       out->connected ? "connected" : "gone",
		       out->connected && in->classic ?
			       ", a Classic Controller on it" :
			       "");
	}
	for (int i = 0; changed && i < 32; ++i) {
		uint32_t down = out->buttons >> i & 1u;

		if (changed >> i & 1u)
			gamepad_event(down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN :
					     SDL_EVENT_GAMEPAD_BUTTON_UP,
				      i, (int)down);
	}
}

static void pad_poll(void)
{
	static struct XiPadState st;
	static struct XiPadView view;
	static int left, right;
	struct XiPadIn in;
	struct XiPadOut out;

	if (!pads_wanted())
		return;
	if (!view.w) {
		view.w = (float)VIEW_W;
		view.h = (float)VIEW_H;
		/* The pointer over a pillarbox's bars is off the picture. */
		if (xi_wii_pillarbox()) {
			view.pic_x = XI_PAD_PILLAR_X;
			view.pic_w = XI_PAD_PILLAR_W;
		}
	}
	xi_wii_pads_scan(&in);
	xi_pad_map(&st, &in, &view, &out);
	pad_store(&in, &out);
	if (out.move)
		mouse_move(out.mx, out.my);
	cursor_follow(&out, &view);
	if (out.left != left) {
		left = out.left;
		mouse_button(SDL_BUTTON_LEFT, left);
	}
	if (out.right != right) {
		right = out.right;
		mouse_button(SDL_BUTTON_RIGHT, right);
	}
	if (out.wheel)
		mouse_wheel(out.wheel);
}

/*
 * The game's pump, every frame on its thread. Once the way out has begun,
 * the game's thread parks here (exit_wii.h).
 */
static void poll_input(void)
{
	xi_wii_exit_point();
	pad_poll();
	audio_report();
}

static int pad_connected(void)
{
	lock(&g_plock);
	int c = g_padstate.connected;

	unlock(&g_plock);
	return c;
}

SDL_JoystickID *SDL_GetGamepads(int *count)
{
	int n = pad_connected() ? 1 : 0;
	SDL_JoystickID *ids = (SDL_JoystickID *)calloc(2, sizeof(*ids));

	if (ids && n)
		ids[0] = PAD_ID;
	if (count)
		*count = ids ? n : 0;
	return ids;
}
bool SDL_HasGamepad(void)
{
	return pad_connected();
}
bool SDL_IsGamepad(SDL_JoystickID id)
{
	return id == PAD_ID;
}
SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id)
{
	if (id != PAD_ID)
		return NULL;
	g_pad.open = 1;
	return &g_pad;
}
void SDL_CloseGamepad(SDL_Gamepad *p)
{
	if (p)
		p->open = 0;
}
SDL_Gamepad *SDL_GetGamepadFromID(SDL_JoystickID id)
{
	return id == PAD_ID && pad_connected() ? &g_pad : NULL;
}
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *p)
{
	return p ? PAD_ID : 0;
}
bool SDL_GamepadConnected(SDL_Gamepad *p)
{
	return p && pad_connected();
}
const char *SDL_GetGamepadNameForID(SDL_JoystickID id)
{
	(void)id;
	return "Wii Classic Controller";
}
const char *SDL_GetGamepadName(SDL_Gamepad *p)
{
	(void)p;
	return "Wii Classic Controller";
}
const char *SDL_GetJoystickNameForID(SDL_JoystickID id)
{
	return id == PAD_ID ? "Wii Classic Controller" : NULL;
}
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID id)
{
	SDL_GUID g;

	(void)id;
	memset(&g, 0, sizeof(g));
	return g;
}
void SDL_GUIDToString(SDL_GUID guid, char *out, int n)
{
	static const char HEX[] = "0123456789abcdef";
	int i = 0;

	for (; i < (int)sizeof(guid.data) && 2 * i + 2 < n; ++i) {
		out[2 * i] = HEX[guid.data[i] >> 4];
		out[2 * i + 1] = HEX[guid.data[i] & 15];
	}
	if (n > 0)
		out[2 * i < n ? 2 * i : n - 1] = 0;
}
/*
 * No raw joysticks: the Classic Controller is only a gamepad, so
 * Config > Controller (host/padmap.c) finds nothing to map.
 */
SDL_JoystickID *SDL_GetJoysticks(int *count)
{
	if (count)
		*count = 0;
	return (SDL_JoystickID *)calloc(1, sizeof(SDL_JoystickID));
}

bool SDL_IsJoystickVirtual(SDL_JoystickID id)
{
	(void)id;
	return false;
}

SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID id)
{
	(void)id;
	return NULL;
}

void SDL_CloseJoystick(SDL_Joystick *j)
{
	(void)j;
}

bool SDL_JoystickConnected(SDL_Joystick *j)
{
	(void)j;
	return false;
}

const char *SDL_GetJoystickName(SDL_Joystick *j)
{
	(void)j;
	return NULL;
}

SDL_GUID SDL_GetJoystickGUID(SDL_Joystick *j)
{
	(void)j;
	return SDL_GetJoystickGUIDForID(0);
}

int SDL_GetNumJoystickAxes(SDL_Joystick *j)
{
	(void)j;
	return 0;
}

int SDL_GetNumJoystickHats(SDL_Joystick *j)
{
	(void)j;
	return 0;
}

int SDL_GetNumJoystickButtons(SDL_Joystick *j)
{
	(void)j;
	return 0;
}

Sint16 SDL_GetJoystickAxis(SDL_Joystick *j, int axis)
{
	(void)j;
	(void)axis;
	return 0;
}

Uint8 SDL_GetJoystickHat(SDL_Joystick *j, int hat)
{
	(void)j;
	(void)hat;
	return SDL_HAT_CENTERED;
}

bool SDL_GetJoystickButton(SDL_Joystick *j, int button)
{
	(void)j;
	(void)button;
	return false;
}

void SDL_UpdateJoysticks(void)
{
}

int SDL_AddGamepadMapping(const char *mapping)
{
	(void)mapping;
	return -1;
}

int SDL_AddGamepadMappingsFromFile(const char *file)
{
	(void)file;
	return 0;
}

char *SDL_GetGamepadMappingForID(SDL_JoystickID id)
{
	(void)id;
	return NULL;
}

const char *SDL_GetPlatform(void)
{
	return "Nintendo Wii";
}

/* Nintendo's. */
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *p)
{
	(void)p;
	return 0x057E;
}
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *p)
{
	(void)p;
	return 0;
}
/* Standard: dinput.c gives DirectInput's buttons in the Xbox order. */
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *p)
{
	(void)p;
	return SDL_GAMEPAD_TYPE_STANDARD;
}
SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID id)
{
	(void)id;
	return SDL_GAMEPAD_TYPE_STANDARD;
}
bool SDL_GetGamepadButton(SDL_Gamepad *p, SDL_GamepadButton b)
{
	if (!p || b < 0 || b >= 32)
		return false;
	lock(&g_plock);
	bool down = (g_padstate.buttons >> b) & 1u;

	unlock(&g_plock);
	return down;
}
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *p, SDL_GamepadAxis a)
{
	if (!p || a < 0 || a >= SDL_GAMEPAD_AXIS_COUNT)
		return 0;
	lock(&g_plock);
	Sint16 v = g_padstate.axes[a];

	unlock(&g_plock);
	return v;
}
bool SDL_RumbleGamepad(SDL_Gamepad *p, Uint16 low, Uint16 high, Uint32 ms)
{
	(void)p;
	(void)low;
	(void)high;
	(void)ms;
	return true;
}
void SDL_SetGamepadEventsEnabled(bool on)
{
	(void)on;
}
void SDL_UpdateGamepads(void)
{
	poll_input();
}

/*
 * Audio: one device, 48 kHz stereo, made in 10 ms blocks by one thread
 * paced to the clock, then dropped. Two clients mix into each block, as on
 * the Switch: dsound.c's callback stream (the game's DirectSound mix) and
 * the streams bound to the device (sewave.c's voices, the sign-in screen's
 * effects), resampled here. The callback must run: it moves DirectSound's
 * cursors and signals the events the game's sound threads wait on.
 */
/* dsound.c's cursors move in steps this size. */
#define FRAMES 480
#define OUT_RATE 48000
struct SDL_AudioStream {
	/* Set on the callback stream, g_stream. */
	SDL_AudioStreamCallback callback;
	void *user;
	/* A voice: its queued samples and the play position, 32.32. */
	int voice, channels;
	uint32_t rate;
	float gain;
	int16_t *pcm;
	size_t frames, cap;
	uint64_t pos;
};
static SDL_AudioStream g_stream;
/* dsound's callback is pulled (SDL_ResumeAudioStreamDevice). */
static int g_stream_on;

#define AUD_VOICES 16
static pthread_mutex_t g_voice_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_AudioStream *g_voices[AUD_VOICES];
/* The block being made, and how much of it dsound's callback has put. */
static float *g_mix;
static int g_mix_frames;
static uint32_t g_aud_blocks, g_aud_mix_max_us, g_aud_behind_max;

static void mix_voices(float *out)
{
	lock(&g_voice_lock);
	for (int v = 0; v < AUD_VOICES; ++v) {
		SDL_AudioStream *s = g_voices[v];

		if (!s || !s->frames)
			continue;
		uint64_t step = ((uint64_t)s->rate << 32) / OUT_RATE;
		uint64_t end = (uint64_t)s->frames << 32;
		int ch = s->channels;

		for (int f = 0; f < FRAMES && s->pos < end;
		     ++f, s->pos += step) {
			size_t i = (size_t)(s->pos >> 32);
			size_t nx = i + 1 < s->frames ? i + 1 : i;
			float t = (float)(uint32_t)s->pos / 4294967296.0f;
			float g = s->gain / 32768.0f;

			for (int c = 0; c < 2; ++c) {
				int k = c < ch ? c : 0;
				float a = s->pcm[i * ch + k];
				float b = s->pcm[nx * ch + k];

				out[2 * f + c] += (a + (b - a) * t) * g;
			}
		}
		if (s->pos >= end) {
			s->frames = 0;
			s->pos = 0;
		}
	}
	unlock(&g_voice_lock);
}

static void audio_block(void)
{
	uint64_t t0 = now_ns();
	uint32_t us;

	memset(g_mix, 0, FRAMES * 2 * sizeof(*g_mix));
	g_mix_frames = 0;
	if (__atomic_load_n(&g_stream_on, __ATOMIC_ACQUIRE))
		g_stream.callback(g_stream.user, &g_stream,
				  FRAMES * 2 * (int)sizeof(float),
				  FRAMES * 2 * (int)sizeof(float));
	mix_voices(g_mix);
	us = (uint32_t)((now_ns() - t0) / 1000u);
	if (us > __atomic_load_n(&g_aud_mix_max_us, __ATOMIC_RELAXED))
		__atomic_store_n(&g_aud_mix_max_us, us, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_aud_blocks, 1, __ATOMIC_RELAXED);
}

/* Every 10 s while the device runs: blocks made and the longest mix. */
static void audio_report(void)
{
	static uint64_t last;
	static uint32_t was;
	uint64_t now = now_ns();
	uint32_t blocks = __atomic_load_n(&g_aud_blocks, __ATOMIC_RELAXED);
	uint32_t mix, behind;

	if (now - last < 10000000000ull || blocks == was)
		return;
	last = now;
	was = blocks;
	mix = __atomic_exchange_n(&g_aud_mix_max_us, 0, __ATOMIC_RELAXED);
	behind = __atomic_exchange_n(&g_aud_behind_max, 0, __ATOMIC_RELAXED);
	rt_log("[audio] blocks %u, mix max %u us, at most %u behind (dropped)\n",
	       blocks, mix, behind);
}

/*
 * Every block is made, paced to the clock: the game follows DirectSound's
 * cursors, and with blocks skipped when behind it stalled. But it sleeps
 * every few blocks while catching up. libogc does not share the CPU between
 * threads of one priority, and this one runs at the game's.
 */
static void audio_thread(void *arg)
{
	uint64_t start = now_ns(), done = 0;

	(void)arg;
	for (;;) {
		uint64_t due = (now_ns() - start) * OUT_RATE / 1000000000u;
		uint32_t behind =
			due > done ? (uint32_t)((due - done) / FRAMES) : 0;
		int made = 0;

		if (behind >
		    __atomic_load_n(&g_aud_behind_max, __ATOMIC_RELAXED))
			__atomic_store_n(&g_aud_behind_max, behind,
					 __ATOMIC_RELAXED);
		while (done + FRAMES <= due) {
			audio_block();
			done += FRAMES;
			if (++made % 4 == 0)
				sleep_ns(1000000);
		}
		sleep_ns(5000000);
	}
}

/* The thread starts once, for whichever client needs it first. */
static int audio_start(void)
{
	static int started;
	static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;

	lock(&start_lock);
	if (!g_mix)
		g_mix = (float *)calloc(FRAMES * 2, sizeof(*g_mix));
	if (!started && g_mix)
		started = plat_thread_start(audio_thread, NULL);
	unlock(&start_lock);
	return started;
}

SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID dev,
					   const SDL_AudioSpec *spec,
					   SDL_AudioStreamCallback callback,
					   void *user)
{
	/* dsound.c asks for 48 kHz stereo float. */
	(void)dev;
	(void)spec;
	g_stream.callback = callback;
	g_stream.user = user;
	return &g_stream;
}

bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s)
{
	if (s != &g_stream || !s->callback || !audio_start())
		return false;
	__atomic_store_n(&g_stream_on, 1, __ATOMIC_RELEASE);
	return true;
}
bool SDL_PauseAudioStreamDevice(SDL_AudioStream *s)
{
	if (s == &g_stream)
		__atomic_store_n(&g_stream_on, 0, __ATOMIC_RELEASE);
	return true;
}

bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *buf, int len)
{
	if (!s || !buf || len <= 0)
		return false;
	if (s == &g_stream) {
		/* dsound's mix, from its callback, into the block. */
		int frames = len / (int)(2 * sizeof(float));

		if (!g_mix)
			return false;
		if (frames > FRAMES - g_mix_frames)
			frames = FRAMES - g_mix_frames;
		memcpy(g_mix + g_mix_frames * 2, buf,
		       (size_t)frames * 2 * sizeof(float));
		g_mix_frames += frames;
		return true;
	}
	if (!s->voice || !audio_start())
		return false;
	size_t n = (size_t)len / (2 * (size_t)s->channels);

	lock(&g_voice_lock);
	/* What has played goes first. */
	size_t used = (size_t)(s->pos >> 32);

	if (used >= s->frames) {
		s->frames = 0;
		s->pos = 0;
	} else if (used) {
		memmove(s->pcm, s->pcm + used * s->channels,
			(s->frames - used) * s->channels * sizeof(*s->pcm));
		s->frames -= used;
		s->pos -= (uint64_t)used << 32;
	}
	int ok = 1;

	if (s->frames + n > s->cap) {
		size_t cap = s->frames + n;
		int16_t *p = (int16_t *)realloc(s->pcm,
						cap * s->channels * sizeof(*p));
		if (p) {
			s->pcm = p;
			s->cap = cap;
		} else {
			ok = 0;
		}
	}
	if (ok) {
		memcpy(s->pcm + s->frames * s->channels, buf,
		       n * s->channels * sizeof(*s->pcm));
		s->frames += n;
	}
	unlock(&g_voice_lock);
	return ok;
}

/* No addons on the Wii, so no WAV loads. */
bool SDL_LoadWAV(const char *path, SDL_AudioSpec *spec, Uint8 **buf,
		 Uint32 *len)
{
	(void)path;
	(void)spec;
	(void)buf;
	(void)len;
	return false;
}

/* The device's own streams (sewave.c): s16, mono or stereo, any rate. */
SDL_AudioDeviceID SDL_OpenAudioDevice(SDL_AudioDeviceID dev,
				      const SDL_AudioSpec *spec)
{
	(void)dev;
	(void)spec;
	return 1;
}
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID dev, SDL_AudioSpec *spec,
			      int *frames)
{
	(void)dev;
	if (spec)
		spec->format = SDL_AUDIO_F32, spec->channels = 2,
		spec->freq = OUT_RATE;
	if (frames)
		*frames = FRAMES;
	return true;
}
SDL_AudioStream *SDL_CreateAudioStream(const SDL_AudioSpec *src,
				       const SDL_AudioSpec *dst)
{
	/* Always the device's. */
	(void)dst;
	if (!src || src->format != SDL_AUDIO_S16LE || src->channels < 1 ||
	    src->channels > 2 || src->freq <= 0 || src->freq > 200000)
		return NULL;
	SDL_AudioStream *s = (SDL_AudioStream *)calloc(1, sizeof(*s));

	if (s)
		s->voice = 1, s->channels = src->channels,
		s->rate = (uint32_t)src->freq, s->gain = 1.0f;
	return s;
}
bool SDL_BindAudioStream(SDL_AudioDeviceID dev, SDL_AudioStream *s)
{
	if (!dev || !s || !s->voice)
		return false;
	int ok = 0;

	lock(&g_voice_lock);
	for (int v = 0; v < AUD_VOICES && !ok; ++v)
		if (g_voices[v] == s)
			ok = 1;
	for (int v = 0; v < AUD_VOICES && !ok; ++v)
		if (!g_voices[v]) {
			g_voices[v] = s;
			ok = 1;
		}
	unlock(&g_voice_lock);
	return ok;
}
bool SDL_ClearAudioStream(SDL_AudioStream *s)
{
	if (s && s->voice) {
		lock(&g_voice_lock);
		s->frames = 0;
		s->pos = 0;
		unlock(&g_voice_lock);
	}
	return true;
}
bool SDL_SetAudioStreamGain(SDL_AudioStream *s, float gain)
{
	if (!s || !s->voice || gain < 0)
		return false;
	lock(&g_voice_lock);
	s->gain = gain;
	unlock(&g_voice_lock);
	return true;
}
int SDL_GetAudioStreamQueued(SDL_AudioStream *s)
{
	if (!s || !s->voice)
		return 0;
	lock(&g_voice_lock);
	size_t used = (size_t)(s->pos >> 32),
	       left = used < s->frames ? s->frames - used : 0;
	unlock(&g_voice_lock);
	return (int)(left * 2 * (size_t)s->channels);
}
bool SDL_FlushAudioStream(SDL_AudioStream *s)
{
	(void)s;
	return true;
}
void SDL_DestroyAudioStream(SDL_AudioStream *s)
{
	if (!s || !s->voice)
		return;
	lock(&g_voice_lock);
	for (int v = 0; v < AUD_VOICES; ++v)
		if (g_voices[v] == s)
			g_voices[v] = NULL;
	unlock(&g_voice_lock);
	free(s->pcm);
	free(s);
}
void SDL_CloseAudioDevice(SDL_AudioDeviceID dev)
{
	(void)dev;
}

/*
 * host64's own files (the sign-in's settings, saved logins): FFXI_DATA_DIR,
 * else the app's data folder. host64's --data-dir wins over both.
 */
char *SDL_GetPrefPath(const char *org, const char *app)
{
	(void)org;
	(void)app;
	const char *d = getenv("FFXI_DATA_DIR");
	char dir[1024];

	snprintf(dir, sizeof(dir), "%s", d && *d ? d : APP_DIR "/data");
	mkdir(dir, 0777);
	char buf[1040];

	snprintf(buf, sizeof(buf), "%s/", dir);
	return strdup(buf);
}
const char *SDL_GetBasePath(void)
{
	return APP_DIR "/";
}
bool SDL_CreateDirectory(const char *path)
{
	char p[1024];

	snprintf(p, sizeof(p), "%s", path);
	/* Past the device's "sd:/". */
	char *c = strstr(p, ":/");

	for (c = c ? c + 2 : p + 1; *c; ++c)
		if (*c == '/') {
			*c = 0;
			mkdir(p, 0777);
			*c = '/';
		}
	return mkdir(p, 0777) == 0 || errno == EEXIST;
}
bool SDL_RenamePath(const char *from, const char *to)
{
	return rename(from, to) == 0;
}
char *SDL_strdup(const char *s)
{
	return strdup(s);
}
size_t SDL_strlcpy(char *dst, const char *src, size_t n)
{
	size_t len = strlen(src);

	if (n) {
		size_t c = len < n - 1 ? len : n - 1;

		memcpy(dst, src, c);
		dst[c] = 0;
	}
	return len;
}
size_t SDL_strlcat(char *dst, const char *src, size_t n)
{
	size_t d = strnlen(dst, n);
	return d == n ? n + strlen(src) : d + SDL_strlcpy(dst + d, src, n - d);
}
Uint32 SDL_GetAtomicU32(SDL_AtomicU32 *a)
{
	return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
}
Uint32 SDL_SetAtomicU32(SDL_AtomicU32 *a, Uint32 v)
{
	return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST);
}
void SDL_LockSpinlock(SDL_SpinLock *l)
{
	while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
		sched_yield();
}
void SDL_UnlockSpinlock(SDL_SpinLock *l)
{
	__atomic_store_n(l, 0, __ATOMIC_RELEASE);
}
int SDL_GetAtomicInt(SDL_AtomicInt *a)
{
	return __atomic_load_n(&a->value, __ATOMIC_SEQ_CST);
}
int SDL_SetAtomicInt(SDL_AtomicInt *a, int v)
{
	return __atomic_exchange_n(&a->value, v, __ATOMIC_SEQ_CST);
}
