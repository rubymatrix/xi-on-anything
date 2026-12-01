/*
 * The SDL3 calls the runtime and the sign-in screen make, for the Wii,
 * which has no SDL3. Like platforms/switch/sdl_nx.c without libnx: built
 * against SDL3's headers for the types and linked in place of SDL3.
 *
 * One window, the TV. Wii Remote 1 and its Classic Controller are the
 * gamepad and the Remote's pointer the mouse. No keyboard yet. Audio goes
 * to the audio interface's DMA (the direct output, below); with
 * FFXI_WII_AUDIO=0 it is mixed and dropped, paced to the clock, as the game
 * still needs DirectSound's cursors to move and its notifications to fire.
 *
 * Off the console (host tests, the big-endian host under qemu-ppc) it builds
 * without libogc: no controller, and the audio interface is a thread that
 * ticks every 10 ms by the clock and drops what is mixed.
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
#ifdef __wii__
#include <malloc.h>
#include <ogc/audio.h>
#include <ogc/cache.h>
#include <ogc/irq.h>
#include <ogc/lwp.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/semaphore.h>
#else
#include <semaphore.h>
#endif

#include "ai_ring.h"
#include "dsound.h"
#include "dsound_mix.h"
#ifdef __wii__
#include "exit_wii.h"
#include "mmu_wii.h"
#endif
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

#ifdef __wii__
#define APP_DIR "sd:/apps/xi-on-anything"
#else
/* The working directory's, unless FFXI_DATA_DIR says. */
#define APP_DIR "wii-host"
#endif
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
/* The files host64 checks and removes: the SD card through the C library. */
bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info)
{
	struct stat st;

	if (info)
		memset(info, 0, sizeof(*info));
	if (!path || stat(path, &st) != 0)
		return false;
	if (info) {
		info->type = S_ISDIR(st.st_mode) ? SDL_PATHTYPE_DIRECTORY :
			     S_ISREG(st.st_mode) ? SDL_PATHTYPE_FILE :
						   SDL_PATHTYPE_OTHER;
		info->size = (Uint64)st.st_size;
		info->modify_time = (SDL_Time)st.st_mtime * 1000000000;
		info->access_time = (SDL_Time)st.st_atime * 1000000000;
		info->create_time = (SDL_Time)st.st_ctime * 1000000000;
	}
	return true;
}

bool SDL_RemovePath(const char *path)
{
	struct stat st;

	if (!path || stat(path, &st) != 0)
		return errno == ENOENT;
	return (S_ISDIR(st.st_mode) ? rmdir(path) : unlink(path)) == 0;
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
/* The game's own SetCursorPos calls, for FFXI_WII_PAD_LOG. */
static uint32_t g_warps;
static float g_warp_x, g_warp_y;
bool SDL_WarpMouseGlobal(float x, float y)
{
	++g_warps;
	g_warp_x = x;
	g_warp_y = y;
	mouse_move(x, y);
	return true;
}
void SDL_WarpMouseInWindow(SDL_Window *w, float x, float y)
{
	(void)w;
	SDL_WarpMouseGlobal(x, y);
}

#ifdef __wii__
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
#endif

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

#ifdef __wii__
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
 * FFXI_WII_PAD_LOG=1: [padlog] lines with the readings and what the game
 * is given, when the buttons, the connection or the pointer change, at
 * most 400 of them. pads_wii.c logs the pointer's own state.
 */
static int pad_log(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_PAD_LOG");

		on = e && *e && *e != '0';
	}
	return on;
}

static int log_reading(const struct XiPadIn *in, const struct XiPadOut *out)
{
	static int lines, conn = -1, ir = -1;
	static uint32_t ib, ob;

	if (lines >= 400 || (in->buttons == ib && out->buttons == ob &&
			     in->connected == conn && in->ir_valid == ir))
		return 0;
	ib = in->buttons;
	ob = out->buttons;
	conn = in->connected;
	ir = in->ir_valid;
	return ++lines;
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
	static uint32_t log_ms, given;
	static int32_t last_dx, last_dy;
	int32_t cx = -1, cy = -1, uw = 0, uh = 0, dx, dy;
	uint32_t now;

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
				       &dx, &dy)) {
			input_mouse_set(dx, dy);
			++given;
			last_dx = dx;
			last_dy = dy;
		}
	} else if (out->move) {
		if (lx >= 0)
			input_mouse_set((int32_t)lrintf(out->mx - lx),
					(int32_t)lrintf(out->my - ly));
		lx = out->mx;
		ly = out->my;
	}
	now = (uint32_t)ticks_to_millisecs(gettime());
	if (!pad_log() || now - log_ms < 1000u)
		return;
	log_ms = now;
	rt_log("[padlog] cursor: the game's at (%d, %d) of %dx%d%s, the pointer's (%.0f, %.0f) of %.0fx%.0f, settling %d, motion given %u times (last %d, %d), the game's warps %u (last at %.0f, %.0f)\n",
	       (int)cx, (int)cy, (int)uw, (int)uh,
	       uw > 0 ? "" : " (not measured: the pointer's own motion)",
	       (double)c.tx, (double)c.ty, (double)view->w, (double)view->h,
	       c.settle, given, (int)last_dx, (int)last_dy, g_warps,
	       (double)g_warp_x, (double)g_warp_y);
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

/* The reads' cost, every 4096 of them: about two minutes of frames. */
static void pad_cost(void)
{
	uint32_t polls, worst;
	uint64_t ticks;

	xi_wii_pads_cost(&polls, &ticks, &worst);
	if (polls && !(polls & 4095u))
		rt_log("[wii] controls: %u reads, %.1f us a read on average, %.1f us at most\n",
		       polls, (double)ticks_to_microsecs(ticks) / polls,
		       (double)ticks_to_microsecs(worst));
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
	if (pad_log() && log_reading(&in, &out))
		rt_log("[padlog] Remote 1 %s, buttons %08x, pointer %s (%.0f, %.0f), left stick %.2f -> the game: buttons %08x, cursor %s (%.0f, %.0f), mouse %s, left stick %d,%d\n",
		       !in.connected ? "none" :
		       in.classic    ? "with its Classic Controller" :
				       "alone",
		       in.buttons, in.ir_valid ? "on the TV" : "off",
		       (double)in.ir_x, (double)in.ir_y, (double)in.lmag,
		       out.buttons, out.move ? "moved" : "still",
		       (double)out.mx, (double)out.my,
		       out.left	 ? "left" :
		       out.right ? "right" :
				   "up",
		       (int)out.axes[SDL_GAMEPAD_AXIS_LEFTX],
		       (int)out.axes[SDL_GAMEPAD_AXIS_LEFTY]);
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
	pad_cost();
}
#endif

/*
 * The game's pump, every frame on its thread. Once the way out has begun,
 * the game's thread parks here (exit_wii.h).
 */
static void poll_input(void)
{
#ifdef __wii__
	xi_wii_exit_point();
	pad_poll();
#endif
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

/*
 * dsound.c asks: what the device gets is dropped (FFXI_WII_AUDIO=0, or the
 * direct output did not start), so its mixer need not read the game's
 * samples, only move the cursors.
 */
static int g_live;
int xi_audio_output_dropped(void)
{
	return !__atomic_load_n(&g_live, __ATOMIC_ACQUIRE);
}

static int audio_on(void);
static int direct_start(void);
static void direct_guard(void);
static void direct_report(void);
/* The direct output's rate: FFXI_WII_AUDIO_RATE, 32000 or 48000. */
static uint32_t g_rate = 32000;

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

	if (audio_on()) {
		direct_guard();
		direct_report();
		return;
	}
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

/*
 * The thread starts once, for whichever client needs it first; or the
 * direct output, when on.
 */
static int audio_start(void)
{
	static int started;
	static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;

	if (audio_on())
		return direct_start();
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
		spec->freq = audio_on() ? (int)g_rate : OUT_RATE;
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
 * The direct output, on by default (FFXI_WII_AUDIO=0: the dropped thread
 * above). The audio interface's DMA is the clock: every 10 ms block it
 * plays, it interrupts, and its callback (out_tick: no lock, no wait, no
 * allocation) latches the next block, a mixed one from the ring
 * (ai_ring.h) or the mute block, and wakes the mixer.
 *
 * The mixer's thread runs above the game's (MIX_PRIO). It walks the
 * cursors for any mute block latched since it last ran, then fills every
 * slot the ring gives it: dsound.c's buffers (its integer mixer, g_mix
 * only tried) and the bound streams (g_voice_lock only tried), added into
 * an int32 accumulator, made s16 and flushed from the data cache. Nothing
 * on that thread waits for a lock a game thread may hold while it faults,
 * nor for the pager: it reads only pinned guest pages and its own memory.
 * The blocks, the accumulator and its stack come from the heap at the
 * start, MEM2 by then, not .bss.
 */
/* A block's most frames: 10 ms at 48 kHz. */
#define DIRECT_MAXF 480u
#ifdef __wii__
#define al32(n) memalign(32, (n))
#else
/* n is a multiple of 32. */
#define al32(n) aligned_alloc(32, (n))
#endif
/*
 * The mixer's LWP priority: above the game's 64 and net_stream's 70,
 * under the way out's 72 and the watchdog's 75.
 */
#define MIX_PRIO 71
/* dsound.c's mixer and its callbacks: the stack xiwl's audio thread had. */
#define MIX_STACK (24u << 10)
/* FFXI_WII_AUDIO, default on; 0 once the output failed to start. */
static int g_on = -1;
/* dsound.c's direct mixer, once it has one. */
static void (*g_ds_mix)(int32_t *acc, uint32_t frames);
/* A block's frames: g_rate / 100. */
static uint32_t g_bframes = 320u;
static struct AiRing g_ring;
/* The ring's blocks, g_bframes stereo s16 frames each, 32-byte aligned. */
static int16_t *g_blk[AIR_N];
static int16_t *g_mute;
/* 2 * DIRECT_MAXF */
static int32_t *g_acc;
static void *g_mix_stack;
static uint32_t g_d_mixed, g_d_mix_max_us, g_d_voice_missed, g_d_stalls,
	g_d_late, g_d_walked;
/* The mix's time; the last interrupt's, in time base microseconds. */
static uint64_t g_d_mix_ns, g_d_tick_us;

/*
 * The Wii has no 64-bit atomics. These two are read and written whole
 * between compiler barriers; a torn read only skews one report or tick.
 */
static inline uint64_t ld64(const uint64_t *p)
{
	uint64_t v;

	__asm__ __volatile__("" ::: "memory");
	v = *p;
	__asm__ __volatile__("" ::: "memory");
	return v;
}

static inline void st64(uint64_t *p, uint64_t v)
{
	__asm__ __volatile__("" ::: "memory");
	*p = v;
	__asm__ __volatile__("" ::: "memory");
}
static sem_t g_mix_sem;

#ifdef __wii__
/* The time base: safe in the interrupt. */
static uint64_t out_us(void)
{
	return ticks_to_microsecs(gettime());
}
#else
static uint64_t out_us(void)
{
	return now_ns() / 1000u;
}
#endif

static uint32_t ld32(const uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}

static void st32(uint32_t *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELAXED);
}

static int audio_on(void)
{
	if (g_on < 0) {
		const char *e = getenv("FFXI_WII_AUDIO");
		const char *r = getenv("FFXI_WII_AUDIO_RATE");

		g_on = !(e && e[0] == '0');
		/* The interface's two rates. */
		g_rate = r && !strcmp(r, "48000") ? 48000u : 32000u;
		g_bframes = g_rate / 100u;
	}
	return g_on;
}

/*
 * host64.c asks before the game reads its settings: the game's sound is
 * turned on ("0007" = 1 over wii.reg's 0).
 */
int xi_wii_audio_on(void);
int xi_wii_audio_on(void)
{
	return audio_on();
}

/*
 * The bound streams into the accumulator at Q15 gains. g_voice_lock is
 * only tried: a game thread holds it only while it queues a sound, and
 * those frames come next block.
 */
static void voices_i32(int32_t *acc, uint32_t frames)
{
	if (pthread_mutex_trylock(&g_voice_lock) != 0) {
		st32(&g_d_voice_missed, ld32(&g_d_voice_missed) + 1);
		return;
	}
	for (int v = 0; v < AUD_VOICES; ++v) {
		SDL_AudioStream *s = g_voices[v];

		if (!s || !s->frames)
			continue;
		uint64_t step = ((uint64_t)s->rate << 32) / g_rate;
		uint64_t end = (uint64_t)s->frames << 32;
		const int32_t g = dsm_q15(s->gain);
		const int ch = s->channels;
		int32_t *o = acc;

		for (uint32_t f = 0; f < frames && s->pos < end;
		     ++f, s->pos += step, o += 2) {
			size_t i = (size_t)(s->pos >> 32);
			size_t nx = i + 1 < s->frames ? i + 1 : i;
			int32_t t = (int32_t)((uint32_t)s->pos >> 17);
			const int16_t *a = s->pcm + i * (size_t)ch;
			const int16_t *b = s->pcm + nx * (size_t)ch;
			int32_t l = a[0] + (((b[0] - a[0]) * t) >> 15);
			int32_t r =
				ch > 1 ? a[1] + (((b[1] - a[1]) * t) >> 15) : l;

			o[0] += (l * g) >> 15;
			o[1] += (r * g) >> 15;
		}
		if (s->pos >= end) {
			s->frames = 0;
			s->pos = 0;
		}
	}
	pthread_mutex_unlock(&g_voice_lock);
}

/* One block of frames (at most DIRECT_MAXF) stereo frames of s16 into out. */
static void direct_fill(int16_t *out, uint32_t frames)
{
	uint64_t t0 = now_ns(), ns;
	void (*mix)(int32_t *acc, uint32_t frames);
	uint32_t us;

	mix = __atomic_load_n(&g_ds_mix, __ATOMIC_ACQUIRE);

	memset(g_acc, 0, (size_t)frames * 2 * sizeof(g_acc[0]));
	if (mix)
		mix(g_acc, frames);
	voices_i32(g_acc, frames);
	dsm_to_s16(g_acc, out, 2 * frames);
	ns = now_ns() - t0;
	us = (uint32_t)(ns / 1000u);
	if (us > ld32(&g_d_mix_max_us))
		st32(&g_d_mix_max_us, us);
	st64(&g_d_mix_ns, ld64(&g_d_mix_ns) + ns);
	st32(&g_d_mixed, ld32(&g_d_mixed) + 1);
}

/*
 * The interface's DMA interrupt: the latched block begins, the next is
 * latched (a mixed one or the mute block), and the mixer is woken.
 * Interrupts are off; nothing here waits.
 */
static void out_tick(void)
{
	uint64_t now = out_us();
	uint64_t was = ld64(&g_d_tick_us);
	const int16_t *p;
	int b;

	/* 1.5 blocks: the interrupt itself was late. */
	if (was && now - was > 15000u)
		st32(&g_d_late, ld32(&g_d_late) + 1);
	st64(&g_d_tick_us, now);
	b = air_tick(&g_ring);
	p = b == AIR_MUTE ? g_mute : g_blk[b];
#ifdef __wii__
	AUDIO_InitDMA((u32)(uintptr_t)p, g_bframes * 4u);
	LWP_SemPost(g_mix_sem);
#else
	(void)p;
	sem_post(&g_mix_sem);
#endif
}

/*
 * The mixer's work for one wake: the mute blocks' frames walked, which
 * keeps the cursors to the interface's clock (dsound.c's walk-only mix),
 * then every slot the ring gives filled.
 */
static void mix_step(void)
{
	uint32_t owed = air_owed(&g_ring);
	void (*mix)(int32_t *acc, uint32_t frames);

	mix = __atomic_load_n(&g_ds_mix, __ATOMIC_ACQUIRE);
	if (owed && mix) {
		/* 6 s at most a wake; the rest is lost. */
		uint32_t f = owed > 600u ? 600u * g_bframes : owed * g_bframes;

		mix(NULL, f);
		st32(&g_d_walked, ld32(&g_d_walked) + f);
	}
	for (int s; (s = air_take(&g_ring)) >= 0;) {
		direct_fill(g_blk[s], g_bframes);
#ifdef __wii__
		DCFlushRange(g_blk[s], g_bframes * 4u);
#endif
		air_ready(&g_ring);
	}
}

#ifdef __wii__
static void *mix_thread(void *arg)
{
	(void)arg;
	for (;;) {
		LWP_SemWait(g_mix_sem);
		mix_step();
	}
	return NULL;
}
#else
static void mix_thread(void *arg)
{
	(void)arg;
	for (;;) {
		while (sem_wait(&g_mix_sem) != 0 && errno == EINTR)
			;
		mix_step();
	}
}

/*
 * The interface off the console: a tick every 10 ms by the clock. Late
 * ticks are made up at once, which the hardware's are not.
 */
static void tick_thread(void *arg)
{
	uint64_t start = now_ns(), n = 0;

	(void)arg;
	for (;;) {
		uint64_t due = start + ++n * 10000000ull, now = now_ns();

		if (due > now)
			sleep_ns(due - now);
		out_tick();
	}
}
#endif

/*
 * Every pump, on the game's thread: when the interface has given no
 * interrupt for 250 ms (its DMA stopped), the pump walks the cursors by
 * the clock until interrupts come again, since the game's sound threads
 * wait on them. Keyed on the interrupt, not the mixer: a mixer kept from
 * running is the mute blocks' walk's business.
 */
static void direct_guard(void)
{
	static uint64_t walked_to;
	static int stalled;
	uint64_t last = ld64(&g_d_tick_us);
	uint64_t now, frames;

	if (!__atomic_load_n(&g_live, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&g_ds_mix, __ATOMIC_ACQUIRE) || !last)
		return;
	now = out_us();
	if (now - last < 250000u) {
		stalled = 0;
		return;
	}
	if (!stalled) {
		stalled = 1;
		walked_to = last;
		st32(&g_d_stalls, ld32(&g_d_stalls) + 1);
		rt_log("[audio] the interface gave no interrupt for %u ms: the cursors walked by the clock until it does\n",
		       (unsigned int)((now - last) / 1000u));
	}
	frames = (now - walked_to) * g_rate / 1000000u;
	if (frames) {
		frames = frames > 48000u ? 48000u : frames;
		dsound_direct_walk((uint32_t)frames);
		walked_to += frames * 1000000u / g_rate;
	}
}

/*
 * For tests: one block rendered on the calling thread; the interrupt's
 * work; the mixer's; the counters.
 */
void xi_audio_render(int16_t *out, uint32_t frames);
void xi_audio_render(int16_t *out, uint32_t frames)
{
	if (!g_acc) {
		memset(out, 0, (size_t)frames * 4u);
		return;
	}
	for (uint32_t done = 0; done < frames;) {
		uint32_t n = frames - done < DIRECT_MAXF ? frames - done :
							   DIRECT_MAXF;

		direct_fill(out + 2 * done, n);
		done += n;
	}
}

void xi_audio_tick(void);
void xi_audio_tick(void)
{
	out_tick();
}

void xi_audio_mix_step(void);
void xi_audio_mix_step(void)
{
	mix_step();
}

void xi_audio_counters(uint32_t *ticks, uint32_t *mutes, uint32_t *mixed,
		       uint32_t *walked, uint32_t *late);
void xi_audio_counters(uint32_t *ticks, uint32_t *mutes, uint32_t *mixed,
		       uint32_t *walked, uint32_t *late)
{
	*ticks = air_load(&g_ring.ticks);
	*mutes = air_load(&g_ring.mutes);
	*mixed = ld32(&g_d_mixed);
	*walked = ld32(&g_d_walked);
	*late = ld32(&g_d_late);
}

/* The output's memory, from the heap: 1 when it is all there. */
static int direct_alloc(size_t bytes)
{
	int ok;

	air_init(&g_ring);
	g_acc = (int32_t *)malloc(2 * DIRECT_MAXF * sizeof(*g_acc));
	g_mute = (int16_t *)al32(bytes);
	for (unsigned int i = 0; i < AIR_N; ++i)
		g_blk[i] = (int16_t *)al32(bytes);
	ok = g_acc && g_mute;
	for (unsigned int i = 0; i < AIR_N; ++i)
		ok = ok && g_blk[i];
	if (!ok) {
		rt_log("[audio] the output's %u bytes were not there: dropped, as with FFXI_WII_AUDIO=0\n",
		       (unsigned int)((AIR_N + 1) * bytes +
				      2 * DIRECT_MAXF * 4u));
		return 0;
	}
	memset(g_mute, 0, bytes);
	for (unsigned int i = 0; i < AIR_N; ++i)
		memset(g_blk[i], 0, bytes);
#ifdef __wii__
	DCFlushRange(g_mute, bytes);
	for (unsigned int i = 0; i < AIR_N; ++i)
		DCFlushRange(g_blk[i], bytes);
#endif
	return 1;
}

#ifdef __wii__
/* The mixer's thread and the interface's DMA, the mute block first. */
static int direct_run(size_t bytes)
{
	lwp_t t;
	u32 level;

	if (LWP_SemInit(&g_mix_sem, 0, 1u << 30) != 0)
		return 0;
	g_mix_stack = memalign(32, MIX_STACK);
	if (!g_mix_stack || LWP_CreateThread(&t, mix_thread, NULL, g_mix_stack,
					     MIX_STACK, MIX_PRIO) != 0) {
		rt_log("[audio] the mixer's thread did not start: dropped, as with FFXI_WII_AUDIO=0\n");
		return 0;
	}
	AUDIO_Init(NULL);
	AUDIO_SetDSPSampleRate(g_rate == 48000u ? AI_SAMPLERATE_48KHZ :
						  AI_SAMPLERATE_32KHZ);
	level = IRQ_Disable();
	AUDIO_RegisterDMACallback(out_tick);
	AUDIO_InitDMA((u32)(uintptr_t)g_mute, (u32)bytes);
	AUDIO_StartDMA();
	IRQ_Restore(level);
	/* The ring's first blocks mixed before the first interrupt asks. */
	LWP_SemPost(g_mix_sem);
	return 1;
}
#else
/*
 * The mixer's thread and the clock's ticks. FFXI_WII_AUDIO_PACED=0 starts
 * neither: the test ticks and mixes itself.
 */
static int direct_run(size_t bytes)
{
	const char *e = getenv("FFXI_WII_AUDIO_PACED");

	(void)bytes;
	if (e && e[0] == '0')
		return 1;
	return sem_init(&g_mix_sem, 0, 0) == 0 &&
	       plat_thread_start(mix_thread, NULL) &&
	       plat_thread_start(tick_thread, NULL);
}
#endif

/*
 * The output, once (dsound's direct open, or a voice's first sound): 1
 * when it runs. A failure turns the direct output off for the run, and
 * dsound and the voices take the dropped thread, as with FFXI_WII_AUDIO=0.
 */
static int direct_start(void)
{
	/* 0 not tried, 1 running, -1 failed. */
	static int state;
	static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;
	const size_t bytes = (size_t)g_bframes * 4u;
	int ok;

	lock(&start_lock);
	if (!state) {
		state = direct_alloc(bytes) && direct_run(bytes) ? 1 : -1;
		if (state > 0) {
			__atomic_store_n(&g_live, 1, __ATOMIC_RELEASE);
			rt_log("[audio] the output: %s, %u Hz, %u blocks of %u bytes at %p, mute %p, accumulator %p, mixer's stack %p (%u KB) at priority %d (FFXI_WII_AUDIO=0: dropped)\n",
#ifdef __wii__
			       "the interface's DMA",
#else
			       "ticked by the clock, dropped",
#endif
			       (unsigned int)g_rate, AIR_N, (unsigned int)bytes,
			       (void *)g_blk[0], (void *)g_mute, (void *)g_acc,
			       g_mix_stack, (unsigned int)(MIX_STACK >> 10),
			       MIX_PRIO);
		} else {
			g_on = 0;
		}
	}
	ok = state > 0;
	unlock(&start_lock);
	return ok;
}

/*
 * dsound.c's direct open: mix NULL asks the rate it would run at (0: no
 * direct output). Else the output starts with mix as dsound's mixer, and
 * the rate is returned, or 0 when it could not start.
 */
uint32_t xi_audio_direct_open(void (*mix)(int32_t *acc, uint32_t frames));
uint32_t xi_audio_direct_open(void (*mix)(int32_t *acc, uint32_t frames))
{
	if (!audio_on())
		return 0;
	if (!mix)
		return g_rate;
	if (!direct_start())
		return 0;
	__atomic_store_n(&g_ds_mix, mix, __ATOMIC_RELEASE);
	return g_rate;
}

/* A playing buffer's pages kept resident, or 0 when not all of them. */
int xi_audio_pin(uint32_t ea, uint32_t size);
int xi_audio_pin(uint32_t ea, uint32_t size)
{
#ifdef __wii__
	return !xi_mmu_ready() || xi_mmu_pin(ea, size);
#else
	(void)ea;
	(void)size;
	return 1;
#endif
}

void xi_audio_unpin(uint32_t ea, uint32_t size);
void xi_audio_unpin(uint32_t ea, uint32_t size)
{
#ifdef __wii__
	if (xi_mmu_ready())
		xi_mmu_unpin(ea, size);
#else
	(void)ea;
	(void)size;
#endif
}

/*
 * The way out (app_wii.c, exit_wii.c): the output silenced at once and its
 * DMA stopped, so the loader is not reached with the interface playing the
 * ring's last blocks. No lock, no wait: safe with interrupts off.
 */
void xi_audio_exit(void);
void xi_audio_exit(void)
{
#ifdef __wii__
	if (__atomic_load_n(&g_live, __ATOMIC_ACQUIRE)) {
		AUDIO_RegisterDMACallback(NULL);
		AUDIO_StopDMA();
	}
#endif
	__atomic_store_n(&g_live, 0, __ATOMIC_RELEASE);
}

/*
 * Every 10 s while the output runs, on the game's thread: the interface's
 * blocks a second (100 by the clock), those mixed, the underruns, late
 * interrupts, the mix's time and dsound's direct counters.
 */
static void direct_report(void)
{
	static uint64_t last, was_ns;
	static uint32_t was_ticks, was_mutes, was_mixed;
	uint64_t now = now_ns(), mix_ns;
	uint32_t ticks = air_load(&g_ring.ticks), mutes, mixed, mix_max, avg;
	double secs;
	DsStats d;

	if (!last) {
		last = now;
		was_ticks = ticks;
		was_mutes = air_load(&g_ring.mutes);
		was_mixed = ld32(&g_d_mixed);
		was_ns = ld64(&g_d_mix_ns);
		return;
	}
	if (now - last < 10000000000ull || ticks == was_ticks)
		return;
	secs = (double)(now - last) / 1e9;
	mutes = air_load(&g_ring.mutes);
	mixed = ld32(&g_d_mixed);
	mix_max = __atomic_exchange_n(&g_d_mix_max_us, 0, __ATOMIC_RELAXED);
	mix_ns = ld64(&g_d_mix_ns);
	avg = mixed != was_mixed ? (uint32_t)((mix_ns - was_ns) / 1000u /
					      (mixed - was_mixed)) :
				   0;
	memset(&d, 0, sizeof(d));
	dsound_stats(&d);
	rt_log("[audio] %.1f blocks/s (%.1f mixed, %.1f underruns/s; %u late interrupts), mix %u us a block (max %u), walked %u frames for underruns; dsound: playing %u (peak %u), pinned %u KB (peak %u, %u pins, %u refused), silent %u, missed %u (%u frames owed), notifies %u (%u deferred); buffers %u (%u KB, largest %u KB); voices missed %u; stalls %u\n",
	       (ticks - was_ticks) / secs, (mixed - was_mixed) / secs,
	       (mutes - was_mutes) / secs, ld32(&g_d_late), avg, mix_max,
	       ld32(&g_d_walked), d.playing_now, d.peak_playing,
	       d.pinned_bytes >> 10, d.pinned_peak >> 10, d.pins, d.pin_refused,
	       d.silent, dsound_missed(), d.owed, d.notifies, d.deferred,
	       d.live, d.live_bytes >> 10, d.largest >> 10,
	       ld32(&g_d_voice_missed), ld32(&g_d_stalls));
	last = now;
	was_ticks = ticks;
	was_mutes = mutes;
	was_mixed = mixed;
	was_ns = mix_ns;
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
