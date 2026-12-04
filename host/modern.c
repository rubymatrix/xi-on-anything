/*
 * Config > Advanced and its pages. See modern.h.
 *
 * How the game's menus work (FFXiMain 2026-09-03):
 * - Menus are layouts from the menu DAT (English: ROM/119/51.DAT, chunk type
 *   0x30). The menu manager (0x10621838) opens them by name.
 * - A static menu table (0x103722d8) names each menu's handler: name, a
 *   pointer to the global that holds the handler, flags.
 * - What a menu shows is sprites (chunk type 0x31 sheets: quads of the game's
 *   textures). A Config page is one panel sprite (background, title strip,
 *   bullets, captions in the menu font's glyphs) plus a sprite per button. The
 *   page's handler draws the rest each frame (the red underline under the
 *   current choice, a slider's fill).
 * - The game draws and animates the window, moves the pointing hand, plays
 *   the sounds and closes it on cancel.
 *
 * We build ours the same way, with no change to the game's code:
 * - Our own sprite sheet, "menu    modernps", cut from the game's textures:
 *   panels, captions, buttons, the Config list's label, underlines and slider
 *   fills. Registered with the game's sheets.
 * - The Config list's layout, rebuilt from the DAT with our Advanced item
 *   after its last. It replaces the original, which is renamed out of the
 *   way. Advanced opens a list of the pages, drawn like the game's Config
 *   lists (Window's).
 * - Each page's layout: buttons and sliders over its panel.
 * - The menu table has no free entry. But it has one the game never finds
 *   (the second of two "conf1win" entries) and room for one more in its end
 *   marker. Each becomes ours, pointing at a global of our own. The pages
 *   share one, renamed for each page as it opens (open_page). The Advanced
 *   list takes the other.
 * - A page's handler is a Config page (the game's base class, ctor
 *   0x10196980) whose vtable points at shims here. The Config list's handler
 *   gets a copy of its vtable whose select slot comes here first. To add a
 *   page, add a row to PAGES.
 *
 * Config > Menus hides items of the game's own menus the same way. The combat
 * menu's action lists lose Trust, and Magic's, Status's and Abilities' layouts
 * are rebuilt with the hidden items empty.
 *
 * Everything is checked before anything is written. On another build the menus
 * are left alone.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "build.h"
#include "cachedir.h"
#include "prefpath.h"
#include "../runtime/portable/winapi/d3d8.h"
#include "ui/datui.h"
#include "frame.h"
#include "frametrace.h"
#include "gfx.h"
#include "../runtime/portable/gfx/gfx_queue.h" /* -DGFX_QUEUE: the calls go through the render queue */
#include "gthread.h"
#include "gwin.h"
#include "../runtime/portable/winapi/k32.h"
#include "modern.h"
#include "addons/host.h"
#ifdef FFXI_MOBILE
#include "display_fit.h"
#endif
#include "padmap.h"
#include "plat.h"
#include "../runtime/portable/winapi/thunk.h"
#include "../runtime/portable/winapi/user32.h"
#include "vfs.h"

/*
 * The game. Addresses come from the build (recomp/meta/builds.json "modern",
 * generated/build.h). Comments give 2026-09-03's. A build missing any has
 * FFXI_MODERN 0, and then nothing here calls the game.
 */
enum {
	MGR = FFXI_MODERN_MGR, /* 0x10621838 the menu manager */
	LAYOUT_FIND =
		FFXI_MODERN_LAYOUT_FIND, /* 0x1015e030 thiscall mgr (const char name[16]): the layout, or 0 */
	LAYOUT_ADD =
		FFXI_MODERN_LAYOUT_ADD, /* 0x1015df80 thiscall mgr (const void** payload): parses and registers it */
	SHEETS = FFXI_MODERN_SHEETS, /* 0x104e1bf8 the sprite sheets */
	SHEET_ADD =
		FFXI_MODERN_SHEET_ADD, /* 0x10120290 thiscall SHEETS (const void** payload) */
	SHEET_FIND =
		FFXI_MODERN_SHEET_FIND, /* 0x10120450 thiscall SHEETS (const char name[16]): the sheet; [sheet] its sprites */
	MENU_OPEN =
		FFXI_MODERN_MENU_OPEN, /* 0x1015e350 thiscall mgr (const char* name, bool, bool) */
	PAGE_CTOR =
		FFXI_MODERN_PAGE_CTOR, /* 0x10196980 thiscall: a Config page */
	PAGE_VTBL = FFXI_MODERN_PAGE_VTBL, /* 0x10336a38 */
	PAGE_MARK =
		FFXI_MODERN_PAGE_MARK, /* 0x10196a20 thiscall page (v, a, b): sprite +0x14 at item (v ? b : a), +0x25, +4 */
	PAGE_FILL =
		FFXI_MODERN_PAGE_FILL, /* 0x10196b10 thiscall page (item, float, colour): sprite +0x1c across item, scaled */
	CONFIG_INST =
		FFXI_MODERN_CONFIG_INST, /* 0x10662718 the global holding the Config list's handler */
	CONFIG_VTBL = FFXI_MODERN_CONFIG_VTBL, /* 0x10337798 */
	WINDOW_PART =
		FFXI_MODERN_WINDOW_PART, /* 0x101181d0 thiscall window (short item): its part */
	LOBBY_INST =
		FFXI_MODERN_LOBBY_INST, /* 0x10662784 the global holding the lobby's Config window's handler */
	LOBBY_VTBL = FFXI_MODERN_LOBBY_VTBL, /* 0x10337140 */
	LOBBY_INPUT = FFXI_MODERN_LOBBY_INPUT, /* 0x1019ddd0 its slot 6 */
	LOBBY_HELP =
		FFXI_MODERN_LOBBY_HELP, /* 0x10669078 the global holding the lobby's help line ("lobyhelp"): +0x2c its text's index */
	/* the display as the game keeps it, read from the registry once at its start */
	DISP_WIN_W =
		FFXI_MODERN_DISP_WIN_W, /* 0x10456a58 0001: the window's (back buffer's) width */
	DISP_WIN_H = FFXI_MODERN_DISP_WIN_H, /* 0x10456c08 0002 */
	DISP_MODE =
		FFXI_MODERN_DISP_MODE, /* 0x10456a7c 0034: the window mode */
	DISP_GFX =
		FFXI_MODERN_DISP_GFX, /* 0x1045666c the global holding its graphics object: +0x15c/+0x160 the back
                                            * buffer's size, +0x98 a stack of viewports (24 bytes each, depth at
                                            * +0x158), the screen's first; +0x1e0 the menu target (0: none) */
	DISP_VIEWPORT =
		FFXI_MODERN_DISP_VIEWPORT, /* 0x10009d20 thiscall gfx (): the top viewport the whole back buffer, set */
	DISP_SCENE =
		FFXI_MODERN_DISP_SCENE, /* 0x104568fc the global holding its scene: +0x10/+0x12 (16 bits) the back
                                            * buffer's size, +0x14/+0x16 the menus' */
	DISP_DEVICE =
		FFXI_MODERN_DISP_DEVICE, /* 0x103d3cbc the global holding its device: +0xc/+0x10 the present
                                            * parameters' size, +0x28 windowed */
	DISP_MENU_W =
		FFXI_MODERN_DISP_MENU_W, /* 0x10456ac8 0037: the menus' width */
	DISP_MENU_H = FFXI_MODERN_DISP_MENU_H, /* 0x10456a90 0038 */
	DISP_RT =
		FFXI_MODERN_DISP_RT, /* 0x1000a6e0 thiscall gfx (w, h, void** out, usage, pool): a render-target
                                            * texture, as the menu target is made at its start */
	DISP_DEPTH =
		FFXI_MODERN_DISP_DEPTH, /* 0x1000ad70 thiscall gfx (w, h): a depth surface */
	WIN_SETPOS =
		FFXI_MODERN_WIN_SETPOS, /* 0x10119110 thiscall window (x, y): moved there, its parts with it,
                                            * its handler told (OnMove) */
	LOG_INST =
		FFXI_MODERN_LOG_INST, /* 0x1062193c the global holding the chat log's handler ("logwindo") */
	LOG2_INST =
		FFXI_MODERN_LOG2_INST, /* 0x10621940 ... the second log's ("logwin2") */
	LOG_FIT =
		FFXI_MODERN_LOG_FIT, /* 0x10162d90 thiscall log handler (): its window to its width */
	CONFIG_GET =
		FFXI_MODERN_CONFIG_GET, /* 0x10193850 cdecl (id): a setting of the game's Config */
	CONFIG_SET =
		FFXI_MODERN_CONFIG_SET, /* 0x10193830 cdecl (id, value): changed as the Config menu does, its
                                            * callbacks run; 1 if it changed */
	HELP_INST =
		FFXI_MODERN_HELP_INST, /* 0x105781f8 the global holding the help line's handler ("helpwind") */
	HELP_SETRECT =
		FFXI_MODERN_WIN_SETRECT, /* 0x1011a5a0 thiscall window (x, y, w, h, 1, 0, 0): its frame there, at once */
	SPRITE_DRAW =
		FFXI_MODERN_SPRITE_DRAW, /* 0x1011fb60 thiscall sprite (x, y, colour, 0, 0): drawn there (PAGE_MARK's) */
	WINDOW_RECT =
		FFXI_MODERN_WINDOW_RECT, /* 0x10118900 thiscall window (short rect[4], item, 1, 1): where its item is,
                                            * x and y first, in the coordinates SPRITE_DRAW takes */
	WINDOW_CURSOR =
		FFXI_MODERN_WINDOW_CURSOR, /* 0x10118db0 thiscall window (item, hand): the cursor to the item; the
                                                * window's +0x4c (16 bits) the item it is on */
	WINDOW_HELP =
		FFXI_MODERN_WINDOW_HELP, /* 0x101186a0 thiscall window: the help line made the cursor's item's (its
                                            * part's +0x4c, else its layout's text), if it is the window in front.
                                            * The game runs it as the cursor moves */
	WINDOW_SCROLL =
		FFXI_MODERN_WINDOW_SCROLL, /* 0x10118530 thiscall window (total, shown): its scroll bar (made if it
                                                * has none) at its right edge, for a list of total entries showing
                                                * shown at a time; the window's +0x88 the bar, +0x14 in it the first
                                                * entry shown. The game draws it with the window (the Effects page's) */
	VTBL_SLOTS = 17,
	CONFIG_ITEMS = 13, /* the Config list's own */
	CONFIG_GAMEPAD = 13, /* its Gamepad, the last */
	CONFIG_OURS = 1, /* ours after them: Advanced */
	EV_DOWN = 1,
	EV_UP = 2,
	EV_RIGHT = 3,
	EV_LEFT = 4,
	EV_SELECT =
		5, /* a menu's input events (OnInput); the game's own sliders go up on 3 */
	EV_WHEEL_UP = 22,
	EV_WHEEL_DOWN =
		23, /* a step of the mouse wheel over the window (the game's Effects page
                                           * scrolls on them) */
};

/*
 * The first bytes of WINDOW_HELP and WINDOW_SCROLL in 2025-11-12 (WINDOW_HELP's
 * holds MGR: mov ecx, MGR). The 2025-12-26 and 2026-09-03 addresses are
 * 2025-11-12's shifted the same way as the window functions round them (+0x10,
 * +0x410), not read from those builds. setup() checks the bytes. If they don't
 * match, the help line waits for the cursor to move and the Addons page draws
 * its own scroll bar.
 */
static const uint8_t WINDOW_HELP_KNOWN[] = { 0x53, 0x55, 0x56, 0x8b,
					     0xe9, 0x57, 0xb9 };
static const uint8_t WINDOW_SCROLL_KNOWN[] = { 0x56, 0x8b, 0xf1, 0x8b, 0x86,
					       0x88, 0x00, 0x00, 0x00, 0x85,
					       0xc0, 0x75, 0x14, 0x6a, 0x2c };
static int g_help_ok, g_scroll_ok; /* their bytes are as known (setup) */

static const char CONFIG_NAME[] = "menu    configwi",
		  SHEET_NAME[] = "menu    modernps",
		  RENAMED[] = "menu    configw_";

/* What the pages set */

enum {
	TOGGLE, /* ON / OFF */
	CHOICE, /* one button per option */
	SLIDER, /* Min to Max */
	LIST, /* one of a List: a slider, with the value's words after Max */
	PICK, /* one of a List in a box; left/right step it, select steps on */
	HEADER, /* no setting: names the group of rows under it */
};

typedef struct Row {
	const char *label;
	const char *key; /* a settings file key; "@..." is host64's */
	int kind;
	int nopt;
	const char *opt[5];
	float val[5];
	float lo, hi; /* a slider's range */
	const char *help;
} Row;

/* The game's items the Menus page can hide, one bit each in g_hide. */
enum {
	HIDE_TRUST, /* the combat menu's and Magic's */
	HIDE_MAGIC_GEOMANCY,
	HIDE_OLD_MAGIC_TRUST, /* older files: Magic only; read as HIDE_TRUST */
	HIDE_MASTER_LEVELS,
	HIDE_UNITY,
	HIDE_JOB_POINTS,
	HIDE_ALTER_EGO,
	HIDE_MOUNTS, /* Abilities' Mount, the combat menu's and the main menu's */
	NHIDE,
};

static ModernSetup g_setup;
static char g_data_dir[1024], g_game[1024];
static float g_ui_aspect;
static unsigned g_hide;
static float g_addon_px =
	1.0f; /* Addon Scale: back buffer pixels an addon's pixel */
static void hide_apply(void);
static int g_own_shadows =
	-1; /* the player's Config > Shadows while host64 holds it at Off (game_shadows_follow) */
static int g_fx_touched, g_host_touched;
/*
 * Config's sound effect and music volumes (ids 9 and 10, 0..100) for every
 * character, from modern.cfg (effects_volume, music_volume). -1: each
 * character keeps its own (volume_follow).
 */
static int g_volume[2] = { -1, -1 };
/*
 * UI Scale as the player picked it (modern.cfg's ui_scale), 0 before any pick.
 * A phone's interface is refitted to its screen at every start (display_fit.c),
 * which uses this instead of its own.
 */
static float g_ui_scale;
static void save(void);
static char g_fx_keys[64][24]; /* changed scene settings, to write */
static int g_nfx_keys;

/*
 * Config > Addons: one row per installed addon (host/addons/manage.c),
 * ADDON_VIS at a time, starting at g_addon_top.
 *
 * It scrolls like the inventory. Up from the top row or down from the bottom
 * one moves the list under the cursor, wrapping past the end. The mouse wheel
 * moves it a row per step, like the game's Effects page.
 *
 * The rows are fixed. Names, kinds and the list's place are drawn each frame
 * (addons_draw), one sprite per glyph, so an addon installed while the game
 * runs shows the next time the page opens.
 *
 * The page's height follows the list's length up to ADDON_VIS rows. There is a
 * layout for each count, "menu addonw01" to "menu addonw10", and the page's
 * menu table entry is renamed to the one that fits as it opens.
 */
enum {
	ADDON_VIS = 10,
};
#define ADDON_ROW          \
	{ "",              \
	  "@addon",        \
	  TOGGLE,          \
	  2,               \
	  { "ON", "OFF" }, \
	  { 1, 0 },        \
	  0,               \
	  0,               \
	  "ON loads it now and each time the game starts. OFF unloads it." }
static const Row ADDON_ROWS[ADDON_VIS] = { ADDON_ROW, ADDON_ROW, ADDON_ROW,
					   ADDON_ROW, ADDON_ROW, ADDON_ROW,
					   ADDON_ROW, ADDON_ROW, ADDON_ROW,
					   ADDON_ROW };
static const ModernAddons *g_addons;
static int g_addon_n, g_addon_top, g_addon_cursor;
static uint32_t
	g_addon_bar; /* the window whose scroll bar is the game's (WINDOW_SCROLL), or 0 */

void modern_set_addons(const ModernAddons *ops)
{
	g_addons = ops;
}

/*
 * The display: the game's own settings (settings.reg), read when it starts. The
 * window size is 0001 x 0002, the background's 0003 x 0004 (square), the menus'
 * 0037 x 0038. The menus' size is the window's over the UI scale, in the
 * interface's shape if it has one. Written to the settings file as they change.
 * The game takes them at its next start.
 */
enum {
	MAX_LIST = 48,
};

typedef struct List {
	const char *key;
	int n;
	char text[MAX_LIST][16];
	int w[MAX_LIST], h[MAX_LIST]; /* @res: a size */
	float v[MAX_LIST]; /* @menu: a scale */
	int spr[MAX_LIST]; /* its value's sprite (list_sprites) */
} List;

static List g_res = { "@res" }, g_scale = { "@menu" };
static char g_settings_reg[1100];
static int g_win_w, g_win_h, g_bg, g_menu_w, g_menu_h,
	g_mode; /* as the settings file has them; g_mode 0034 */
static int
	g_display_live; /* the window's mode or size changed: display_apply, between frames */
/*
 * The window size the compositor keeps when it differs from the one chosen (a
 * tiling compositor, or one that refused it: user32_resize_hook). For this run
 * only. 0 when it matches.
 */
static int g_now_w, g_now_h;

/*
 * The gamepad: the game's own button map (registry padsin000), as
 * FFXiPadConfig.exe sets it.
 *
 * It holds 32 numbers, one per function, in the order the game reads them
 * (10005130). The game's default and older files have 27, the rest none. Each
 * is the button that does the function. Under XInput: 0 B, 1 X, 2 Y, 3 A, 4
 * right, 5 left, 6 up, 7 down, 8 LB, 9 LT, 10 L stick, 11 RB, 12 RT, 13 R
 * stick, 14 Start, 15 Back (the table at 10329810), -1 none. Sticks are 32 lX,
 * 33 lY, 35 lRx, 36 lRy (negated: up or left).
 *
 * Config > Gamepad has a row per function ("@pad<n>": function n), each a list
 * of the buttons. Giving a button to one function takes it from the one that
 * had it, which is left with none. Changes are written at once and the game is
 * told (its window message 0x800b rereads the pad values, as the tool's save
 * does), so no restart is needed.
 */
static const char PAD_KEY
	[] = "HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI",
 PAD_DEFAULT[] =
	 "8,9,13,12,10,0,1,3,2,15,-1,-1,14,-33,-33,32,32,-36,-36,35,35,6,7,5,4,11,-1",
 PAD_MODE_DEFAULT[] = "1,1,0,0,0,1"; /* padmode000, as ffxi.reg has it */
enum {
	PAD_FUNCS = 32,
	PAD_RELOAD =
		0x800b, /* to window proc 10016870: reread the pad's registry */
};
static const struct {
	const char *name;
	int code;
} PAD_BUTTONS[] = {
	{ "None", -1 },	     { "A", 3 },	   { "B", 0 },
	{ "X", 1 },	     { "Y", 2 },	   { "LB", 8 },
	{ "RB", 11 },	     { "LT", 9 },	   { "RT", 12 },
	{ "L Stick", 10 },   { "R Stick", 13 },	   { "Start", 14 },
	{ "Back", 15 },	     { "D-Pad Up", 6 },	   { "D-Pad Down", 7 },
	{ "D-Pad Left", 5 }, { "D-Pad Right", 4 },
};
enum {
	PAD_NBUTTONS = sizeof PAD_BUTTONS / sizeof PAD_BUTTONS[0],
};
static List g_pad = { "@pad" };
/*
 * Config > Gamepad's Sticks: which of the controller's own axes each stick axis
 * is (host/padmap.c). "@pmap<n>" is padmap's control n.
 */
static List g_pmap_axis = { "@pmapa" };
static int pmap_ctl(const char *key)
{
	return !strncmp(key, "@pmap", 5) ? atoi(key + 5) : -1;
}

/* The map as the registry has it, or the game's default if it has none. */
static void pad_read(int v[PAD_FUNCS])
{
	char s[256];
	const char *p = reg_get_string(PAD_KEY, "padsin000", s, sizeof s) ?
				s :
				PAD_DEFAULT;
	for (int i = 0; i < PAD_FUNCS; ++i) {
		char *end;
		long n = strtol(p, &end, 10);
		v[i] = end == p ? -1 : (int)n;
		p = *end == ',' ? end + 1 : end;
	}
}

/*
 * The button function f has: its index in PAD_BUTTONS, or None for a stick's
 * direction.
 */
static int pad_get(int f)
{
	int v[PAD_FUNCS];
	pad_read(v);
	for (int i = 0; f >= 0 && f < PAD_FUNCS && i < PAD_NBUTTONS; ++i)
		if (PAD_BUTTONS[i].code == v[f])
			return i;
	return 0;
}

static void pad_set(int f, int i)
{
	if (f < 0 || f >= PAD_FUNCS || i < 0 || i >= PAD_NBUTTONS)
		return;
	int v[PAD_FUNCS], code = PAD_BUTTONS[i].code;
	pad_read(v);
	if (v[f] == code)
		return;
	for (int k = 0; k < PAD_FUNCS && code >= 0; ++k)
		if (k != f && v[k] == code)
			v[k] = -1; /* the function that had it loses it */
	v[f] = code;
	char s[256];
	size_t n = 0;
	for (int k = 0; k < PAD_FUNCS && n < sizeof s; ++k)
		n += (size_t)snprintf(s + n, sizeof s - n, k ? ",%d" : "%d",
				      v[k]);
	reg_set_string(PAD_KEY, "padsin000", s);
	/*
	 * The reload reads padmode000 first (10002840). With none, it sets the
	 * pad up with nothing and the gamepad is off. So a registry without it
	 * (no ffxi.reg loaded) gets the game's default, which keeps the pad on.
	 */
	char mode[64];
	if (!reg_get_string(PAD_KEY, "padmode000", mode, sizeof mode))
		reg_set_string(PAD_KEY, "padmode000", PAD_MODE_DEFAULT);
	reg_flush();
#if defined(FFXI_PAD_CONFIG) && defined(FFXI_PAD_RELOAD)
	/*
	 * A client whose window has no 0x800b (2009's): call its pad settings'
	 * own reader (the one its ctor runs) on the object holding them. From
	 * the game's thread, between its frames.
	 */
	uint32_t pad_config = rd32(FFXI_PAD_CONFIG);
	if (pad_config)
		guest_thiscall(FFXI_PAD_RELOAD, pad_config, 0, NULL);
#else
	uint32_t hwnd = d3d8_window();
	if (hwnd)
		user32_post(hwnd, PAD_RELOAD, 0, 0);
#endif
	fprintf(stderr, "[modern] gamepad: padsin000 %s\n", s);
}

static List *list_of(const char *key)
{
	if (pmap_ctl(key) >= 0)
		return &g_pmap_axis;
	return !strcmp(key, "@res")	? &g_res :
	       !strcmp(key, "@menu")	? &g_scale :
	       !strncmp(key, "@pad", 4) ? &g_pad :
					  NULL;
}

/*
 * The menus' size for a window and a scale: w x h over the scale, as wide as
 * the interface's shape.
 */
static void menu_size(int ww, int wh, float scale, int *mw, int *mh)
{
	int h = (int)lroundf((float)wh / scale),
	    w = (int)lroundf((float)ww / scale);
	if (g_ui_aspect > 0.0f && (int)lroundf((float)h * g_ui_aspect) < w)
		w = (int)lroundf((float)h * g_ui_aspect);
	*mw = (w + 1) & ~1, *mh = (h + 1) & ~1;
}

/* The list entry nearest the settings file's value. */
static int list_at(const List *l)
{
	int best = 0;
	float bd = 1e30f;
	for (int i = 0; i < l->n; ++i) {
		float d = l == &g_res ? (float)(abs(l->w[i] - g_win_w) +
						abs(l->h[i] - g_win_h)) :
					fabsf(l->v[i] -
					      (g_menu_h > 0 ?
						       (float)g_win_h /
							       (float)g_menu_h :
						       1.0f));
		if (d < bd)
			bd = d, best = i;
	}
	return best;
}

/* The menus' current scale, as a step of its list. */
static float scale_now(void)
{
	return g_scale.n ? g_scale.v[list_at(&g_scale)] : 1.0f;
}

static void list_set(List *l, int i)
{
	if (i < 0 || i >= l->n)
		return;
	float scale = scale_now(); /* before the window changes it */
	if (l == &g_res)
		g_win_w = l->w[i], g_win_h = l->h[i];
	else {
		scale = l->v[i];
		g_ui_scale = scale, g_host_touched = 1;
#ifdef FFXI_MOBILE
		display_fit_scale(scale);
#endif
	}
	menu_size(g_win_w, g_win_h, scale, &g_menu_w, &g_menu_h);
}

/*
 * Graphics' Overall Quality: the scene renderer's settings at each level. The
 * older effects' lighting is off under it.
 * - Low: lit per vertex; no shadows, lamps, occlusion or post effects.
 * - Medium: lit per pixel into a float target, hard sun shadows (3 x 1536,
 *   no character layers), lamps with two shadowed, occlusion low,
 *   highlights, shafts and bloom.
 * - Max: everything at its highest, as in tools/replay/showcase-fx.txt.
 * - Classic: the game as it shipped. The original renderer, with every added
 *   effect off (CLASSIC_OFF too).
 * Any other mix is Custom.
 *
 * QUALITY_KEYS are compared to find the level. TUNING_KEYS are set by a level
 * but not compared: they have no row, and an older settings file may not
 * name them. quality_fill gives a matched level's tuning to the keys the file
 * leaves out.
 */
static const char *const QUALITY_KEYS[] = { "scene",
					    "scene_hdr",
					    "tonemap",
					    "scene_shadows",
					    "shadow_softness",
					    "shadow_soft_q",
					    "scene_shadow_size",
					    "scene_lamps",
					    "scene_lamp_shadows",
					    "scene_gi",
					    "scene_gi_q",
					    "scene_ao",
					    "scene_ao_q",
					    "scene_spec",
					    "post_shafts",
					    "post_bloom",
					    "post_dof",
					    "fog_modern",
					    "light",
					    "sun",
					    "ao",
					    "gi",
					    "shadow",
					    "rays",
					    "bloom" };
enum { NTUNING_KEYS = 8 };
static const char *const TUNING_KEYS[NTUNING_KEYS] = {
	"scene_shadow_cascades", "scene_shadow_chars", "scene_shadow_band",
	"scene_shadow_roll",	 "scene_shadow_fine",  "scene_ao_res",
	"scene_gi_rate",	 "upscale_native"
};
enum {
	NQUALITY_KEYS = sizeof QUALITY_KEYS / sizeof QUALITY_KEYS[0],
	NQUALITY = 4,
	/* listed first in the menu, but kept after Max here */
	CLASSIC = 3,
	TUNING_ROLL = 3,
};
static const float QUALITY[NQUALITY][NQUALITY_KEYS] = {
	{ 1, 0, 0, 0, 0, 1, 2048, 0, 0, 0, 2, 0, 1,
	  0, 0, 0, 0, 0, 0, 0,	  0, 0, 0, 0, 0 }, /* Low */
	{ 2, 1, 1, 1, 1, 0, 1536, 1, 2, 0, 2, 1, 1,
	  1, 1, 1, 0, 1, 0, 0,	  0, 0, 0, 0, 0 }, /* Medium */
	{ 2, 1, 1, 1, 1, 2, 2048, 1, 4, 1, 2, 1, 2,
	  1, 1, 1, 1, 1, 0, 0,	  0, 0, 0, 0, 0 }, /* Max */
	{ 0, 0, 0, 0, 1, 2, 2048, 0, 4, 0, 2, 0, 1,
	  0, 0, 0, 0, 0, 0, 0,	  0, 0, 0, 0, 0 }, /* Classic */
};
static const float TUNING[NQUALITY][NTUNING_KEYS] = {
	{ 4, 1, 1, 0, 0.004f, 2, 0, 0 }, /* Low */
	{ 3, 0, 0, 3, 0.008f, 2, 0, 0 }, /* Medium */
	{ 4, 1, 1, 3, 0.004f, 2, 0, 0 }, /* Max */
	{ 4, 1, 1, 0, 0.004f, 2, 0, 0 }, /* Classic */
};

/*
 * Added effects outside the levels' keys. Classic turns them off, and the
 * other levels put back the ones that are on by default (gfx_fx.c).
 */
enum { NCLASSIC_OFF = 8 };
static const struct {
	const char *key;
	float on;
} CLASSIC_OFF[NCLASSIC_OFF] = {
	{ "sharpen", 0.3f },	     { "grade", 1.0f },	     { "aa", 1.0f },
	{ "water", 1.0f },	     { "fog_volume", 1.0f }, { "grass", 0.0f },
	{ "scene_lamp_glow", 0.0f }, { "upscale", 0.0f },
};

/* Medium as older builds saved it: 4 x 2048 maps, Low soft taps. */
static const float OLD_MEDIUM[NQUALITY_KEYS] = { 2, 1, 1, 1, 1, 1, 2048, 1, 2,
						 0, 2, 1, 1, 1, 1, 1,	 0, 1,
						 0, 0, 0, 0, 0, 0, 0 };

/* Roll 3 needs every cascade drawable in one frame; elsewhere roll 0. */
static float tuning(int q, int i)
{
	if (i == TUNING_ROLL && !gfx_shadow_multi)
		return 0.0f;
	return TUNING[q][i];
}

static int quality_is(const float *v)
{
	for (int i = 0; i < NQUALITY_KEYS; ++i)
		if (fabsf(gfx_fx_get(QUALITY_KEYS[i]) - v[i]) >
		    1e-3f * (v[i] > 1 ? v[i] : 1))
			return 0;
	return 1;
}

static int classic_off(void)
{
	for (int i = 0; i < NCLASSIC_OFF; ++i)
		if (gfx_fx_get(CLASSIC_OFF[i].key) != 0.0f)
			return 0;
	return 1;
}

/* The level the settings are at, or NQUALITY (Custom) for none. */
static int quality_now(void)
{
	for (int q = 0; q < NQUALITY; ++q)
		if (quality_is(QUALITY[q]) && (q != CLASSIC || classic_off()))
			return q;
	return NQUALITY;
}

static void fx_put(const char *key, float v);

/*
 * Once the renderer is up: a settings file at a level gets that level's
 * tuning for the keys it does not name. An older file's Medium takes
 * today's Medium. The file keeps its old values until the next save.
 */
static void quality_fill(void)
{
	int q = quality_now();

	if (q == NQUALITY && quality_is(OLD_MEDIUM)) {
		int was = g_fx_touched;

		q = 1;
		for (int i = 0; i < NQUALITY_KEYS; ++i)
			if (fabsf(gfx_fx_get(QUALITY_KEYS[i]) - QUALITY[q][i]) >
			    1e-3f)
				fx_put(QUALITY_KEYS[i], QUALITY[q][i]);
		g_fx_touched = was;
		fprintf(stderr,
			"[modern] Overall Quality: an older Medium, set to today's\n");
	}
	if (q == NQUALITY)
		return;
	for (int i = 0; i < NTUNING_KEYS; ++i)
		gfx_fx_default(TUNING_KEYS[i], tuning(q, i));
}

static float get(const Row *r)
{
	if (pmap_ctl(r->key) >= 0)
		return (float)padmap_get(pmap_ctl(r->key));
	if (!strncmp(r->key, "@pad", 4))
		return (float)pad_get(atoi(r->key + 4));
	const List *l = list_of(r->key);
	if (l)
		return (float)list_at(l);
	if (!strcmp(r->key, "@mode"))
		return (float)g_mode;
	if (!strcmp(r->key,
		    "@fps")) /* 2 is 30 fps, 1 is 60, else the cap; 0 none */
	{
		uint32_t d = g_setup.fps_divisor ? *g_setup.fps_divisor : 1u;
		uint32_t n = g_setup.fps_limit ? *g_setup.fps_limit : 0u;
		/* a cap of 60 (--fps-limit 60) shows as the 60 choice */
		return d ? (float)d : n == 60u ? 1.0f : (float)n;
	}
	if (!strcmp(r->key, "@ui"))
		return g_ui_aspect;
	if (!strcmp(r->key, "@quality"))
		return (float)quality_now();
	if (!strcmp(r->key,
		    "@renderer")) /* old Per Vertex (1) shows as Deferred */
		return gfx_fx_get("scene") >= 0.5f ? 2.0f : 0.0f;
	if (!strcmp(r->key, "@nameplates"))
		return g_setup.nameplate_fix ? (float)*g_setup.nameplate_fix :
					       1.0f;
	if (!strcmp(r->key, "@nameplate_size"))
		return g_setup.nameplate_sy ? *g_setup.nameplate_sy : 1.0f;
	if (!strncmp(r->key, "@hide", 5))
		return g_hide >> atoi(r->key + 5) & 1 ? 0.0f : 1.0f;
	if (!strcmp(r->key, "@addon_scale"))
		return g_addon_px;
	if (!strcmp(r->key, "@cmd_ctrl"))
		return (float)user32_cmd_as_ctrl();
	if (!strcmp(r->key, "@hires_glyphs"))
		return (float)d3d8_hires_glyphs();
	if (!strcmp(r->key, "@addon"))
		return g_addons && g_addon_top + (r - ADDON_ROWS) < g_addon_n ?
			       (float)g_addons->get(g_addon_top +
						    (int)(r - ADDON_ROWS)) :
			       0.0f;
	return gfx_fx_get(r->key);
}

static void save_display(void);

/* Sets a scene setting and keeps it to write to the settings file (save_fx). */
static void fx_put(const char *key, float v)
{
	gfx_fx_set(key, v);
	int known = 0;
	for (int i = 0; i < g_nfx_keys; ++i)
		known |= !strcmp(g_fx_keys[i], key);
	if (!known && g_nfx_keys < 64)
		SDL_strlcpy(g_fx_keys[g_nfx_keys++], key, sizeof g_fx_keys[0]);
	g_fx_touched = 1;
}

static void set(const Row *r, float v)
{
	List *l = list_of(r->key);
	if (pmap_ctl(r->key) >=
	    0) /* the controller's mapping, applied and saved at once (padmap.c) */
		padmap_set(pmap_ctl(r->key), (int)v);
	else if (l == &g_pad)
		pad_set(atoi(r->key + 4), (int)v);
	else if (l || !strcmp(r->key, "@mode")) {
		if (l)
			list_set(l, (int)v);
		else
			g_mode = (int)v;
		if (l || !strcmp(r->key, "@mode"))
			g_display_live = 1,
			g_now_w =
				0; /* at once (display_apply), the size chosen asked again */
		/*
		 * Written at once, so a window closed some other way (the
		 * lobby's) still keeps it.
		 */
		save_display();
		if (l ==
		    &g_scale) /* and the pick, which a phone keeps next start */
			save();
	} else if (!strcmp(r->key, "@fps")) {
		int divisor = v > 0.5f && v < 2.5f ? (int)v : 0;
		if (!divisor && !frame_supported())
			return; /* the world would run at the frame rate */
		if (g_setup.fps_divisor)
			*g_setup.fps_divisor = (uint32_t)divisor;
		if (g_setup.fps_limit)
			*g_setup.fps_limit = divisor ? 0u : (uint32_t)v;
		if (g_setup.fps_chosen)
			g_setup.fps_chosen();
		g_host_touched = 1;
	} else if (!strcmp(r->key, "@ui")) {
		g_ui_aspect = v;
		user32_set_ui_aspect(v);
		g_host_touched = 1;
	} else if (!strcmp(r->key, "@renderer")) {
		fx_put("scene", v);
	} else if (!strcmp(r->key, "@quality")) {
		if ((int)v < NQUALITY) { /* Custom: the settings as they are */
			for (int i = 0; i < NQUALITY_KEYS; ++i)
				fx_put(QUALITY_KEYS[i], QUALITY[(int)v][i]);
			for (int i = 0; i < NTUNING_KEYS; ++i)
				fx_put(TUNING_KEYS[i], tuning((int)v, i));
			for (int i = 0; i < NCLASSIC_OFF; ++i) {
				float on = (int)v == CLASSIC ?
						   0.0f :
						   CLASSIC_OFF[i].on;

				if ((int)v == CLASSIC || on)
					fx_put(CLASSIC_OFF[i].key, on);
			}
		}
	} else if (!strcmp(r->key, "@nameplates") ||
		   !strcmp(r->key, "@nameplate_size")) {
		if (r->key[10] == 's' && g_setup.nameplate_fix)
			*g_setup.nameplate_fix = v != 0.0f;
		else if (g_setup.nameplate_sx && g_setup.nameplate_sy)
			*g_setup.nameplate_sx = *g_setup.nameplate_sy = v;
		g_host_touched = 1;
	} else if (!strncmp(r->key, "@hide", 5)) {
		unsigned bit = 1u << atoi(r->key + 5);
		g_hide = v != 0.0f ? g_hide & ~bit : g_hide | bit;
		g_host_touched = 1;
		hide_apply();
	} else if (!strcmp(r->key, "@addon_scale")) {
		g_addon_px = v;
		g_host_touched = 1;
	} else if (!strcmp(r->key, "@cmd_ctrl")) {
		user32_set_cmd_as_ctrl(v != 0.0f);
		g_host_touched = 1;
	} else if (!strcmp(r->key, "@hires_glyphs")) {
		d3d8_set_hires_glyphs(v != 0.0f);
		g_host_touched = 1;
	} else if (!strcmp(r->key, "@addon")) {
		int i = g_addon_top + (int)(r - ADDON_ROWS);
		if (g_addons && i < g_addon_n)
			g_addons->set(i, v != 0.0f);
	} else
		fx_put(r->key, v);
}

/*
 * How many options a row offers. Frame Rate offers more than 60 only where this
 * build can run them (frame.c).
 */
static int options(const Row *r)
{
	return !strcmp(r->key, "@fps") && !frame_supported() ? 2 : r->nopt;
}

/* The option the setting is at, or -1 if none. */
static int option(const Row *r)
{
	float v = get(r);
	for (int i = 0, n = options(r); i < n; ++i)
		if (fabsf(v - r->val[i]) <=
		    1e-3f * (fabsf(r->val[i]) > 1 ? fabsf(r->val[i]) : 1))
			return i;
	return -1;
}

enum {
	SLIDER_STEPS = 20,
};

/*
 * A slider's place, 0 to 1. Below its range is 0 (draw distance's 0 means "as
 * the command line says").
 */
static float place(const Row *r)
{
	float t = (get(r) - r->lo) / (r->hi - r->lo);
	return t < 0 ? 0 : t > 1 ? 1 : t;
}

static void slide(const Row *r, int dir)
{
	float t = roundf(place(r) * SLIDER_STEPS) + (float)dir;
	t = t < 0 ? 0 : t > SLIDER_STEPS ? SLIDER_STEPS : t;
	set(r, r->lo + (r->hi - r->lo) * t / SLIDER_STEPS);
}

/*
 * The pages' rows, matching the tree in docs/options.md. A HEADER row names the
 * group under it. Android's renderer has no scene effects (its gfx_fx_get
 * returns 0), so rows set through them, effects and draw distances alike, are
 * hidden there, as are pages with nothing else.
 */
#define HEADER_ROW(s) { s, "", HEADER, 0, { 0 }, { 0 }, 0, 0, "" }

static const Row DISPLAY_ROWS[] = {
	HEADER_ROW("Window"),
	/*
	 * 0034: 1 is a window, 3 borderless over the whole screen, 0 full
	 * screen. 2 (a borderless window) reads as none.
	 */
	{ "Window Mode",
	  "@mode",
	  CHOICE,
	  3,
	  { "Windowed", "Borderless", "Full" },
	  { 1, 3, 0 },
	  0,
	  0,
	  "A window, borderless over the whole screen, or full screen." },
	{ "Resolution",
	  "@res",
	  LIST,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0,
	  "The window's size." },
	HEADER_ROW("Scaling"),
	{ "UI Scale",
	  "@menu",
	  LIST,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0,
	  "How large the menus and text are drawn." },
	{ "Interface Shape",
	  "@ui",
	  CHOICE,
	  3,
	  { "Full", "16:9", "4:3" },
	  { 0, 16.0f / 9.0f, 4.0f / 3.0f },
	  0,
	  0,
	  "Keeps the menus in a box of this shape on a wide screen." },
	{ "Render Scale",
	  "render_scale",
	  CHOICE,
	  5,
	  { "50%", "67%", "85%", "100%", "150%" },
	  { 0.5f, 0.67f, 0.85f, 1.0f, 1.5f },
	  0,
	  0,
#ifdef __APPLE__
	  "How many pixels the world is drawn with, against the window. Lower is faster. The menus stay sharp." },
#else
	  "How many pixels the world is drawn with, against the window. Lower is faster. The menus stay sharp. From the next start." },
#endif
	HEADER_ROW("Performance"),
	{ "Frame Rate",
	  "@fps",
	  CHOICE,
	  5,
	  { "30", "60", "120", "144", "Uncapped" },
	  { 2, 1, 120, 144, 0 },
	  0,
	  0,
	  "The game's frame rate in the world. Uncapped, where offered: as fast as the display shows frames. Menus before the game keep their 30 fps pace." },
#if !defined(FFXI_ANDROID_VULKAN)
	{ "FPS Counter",
	  "fps",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "The frame rate, in the screen's top left corner." },
#endif
};

#if !defined(FFXI_ANDROID_VULKAN)
static const Row GRAPHICS_ROWS[] = {
	HEADER_ROW("Quality"),
	{ "Overall Quality",
	  "@quality",
	  CHOICE,
	  5,
	  { "Classic", "Low", "Medium", "Max", "Custom" },
	  { CLASSIC, 0, 1, 2, NQUALITY },
	  0,
	  0,
	  "Sets the renderer, shadows, lighting and post effects. Classic is the game as it shipped, with nothing added. Low is lightest; Max has everything on. Custom: as you set them." },
	{ "Renderer",
	  "@renderer",
	  CHOICE,
	  2,
	  { "Original", "Deferred" },
	  { 0, 2 },
	  0,
	  0,
	  "How the world is drawn: the game's own draws, as it shipped, or the modern renderer, lit per pixel." },
	{ "Anti-Aliasing",
	  "aa",
	  CHOICE,
	  2,
	  { "Off", "FXAA" },
	  { 0, 1 },
	  0,
	  0,
	  "Smooths the world's jagged edges. Skipped while Temporal upscaling runs; it anti-aliases itself." },
	{ "Texture Filtering",
	  "aniso",
	  CHOICE,
	  4,
	  { "Off", "4x", "8x", "16x" },
	  { 1, 4, 8, 16 },
	  0,
	  0,
	  "Sharper ground and walls at an angle." },
	{ "Sharpening",
	  "sharpen",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "Crisper detail over the whole screen." },
	{ "PS2 Accuracy",
	  "fix_ps2",
	  TOGGLE,
	  2,
	  { "PS2", "PC" },
	  { 1, 0 },
	  0,
	  0,
	  "Draws what the PC version got wrong as the PS2 does: metal's shine, summons' halos, the Shadow Lord's break-up, Port Bastok's sea, menu buttons." },
	HEADER_ROW("Upscaling"),
#ifdef __APPLE__
	{ "Upscaling",
	  "upscale",
	  CHOICE,
	  3,
	  { "Off", "Spatial", "Temporal (beta)" },
	  { 0, 1, 2 },
	  0,
	  0,
	  "Draws the world at fewer pixels and fills in the rest with MetalFX. Works when Render Scale is under 100%. Temporal is sharper but new: thin posts can show dark specks." },
#elif defined(_WIN32)
	{ "Upscaling",
	  "upscale",
	  CHOICE,
	  3,
	  { "Off", "FSR 1", "FSR 4 / 3.1" },
	  { 0, 1, 2 },
	  0,
	  0,
	  "Draws the world at fewer pixels and makes it up to the window's. FSR 4 on a Radeon RX 6000 or later, FSR 3.1 on other GPUs. From the next start." },
#else
	{ "Upscaling",
	  "upscale",
	  CHOICE,
	  2,
	  { "Off", "FSR 1" },
	  { 0, 1 },
	  0,
	  0,
	  "Draws the world at fewer pixels and makes it up to the window's with FSR 1. From the next start." },
#endif
	{ "Upscale Sharpening",
	  "upscale_sharpen",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "Crisper detail after upscaling." },
	HEADER_ROW("Color"),
	{ "High Dynamic Range",
	  "scene_hdr",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "Bright lights, highlights and glows keep their brightness past white, then roll off. Modern renderer." },
	{ "Tone Mapping",
	  "tonemap",
	  CHOICE,
	  3,
	  { "Neutral", "Soft", "Film" },
	  { 0, 1, 2 },
	  0,
	  0,
	  "How the brightest parts roll off to white, with High Dynamic Range." },
	{ "Exposure",
	  "exposure",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.5f,
	  2.0f,
	  "How bright the whole scene is, with High Dynamic Range." },
	{ "Color Grading",
	  "grade",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "Richer color and contrast." },
	{ "Saturation",
	  "sat",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.5f,
	  1.5f,
	  "How strong the colors are, with Color Grading." },
	{ "Contrast",
	  "contrast",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0.5f,
	  "Darker darks and brighter lights, with Color Grading." },
	HEADER_ROW("World Detail"),
	{ "Draw Distance",
	  "draw",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  1,
	  6,
	  "How far out the world is drawn." },
	{ "Character Distance",
	  "draw_entities",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  1,
	  4,
	  "How far out characters are drawn." },
};

static const Row SHADOWS_ROWS[] = {
	HEADER_ROW("Sun and Moon"),
	{ "Shadows",
	  "scene_shadows",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "How dark the sun's and moon's shadows are. Off at the left." },
	{ "Softness",
	  "shadow_softness",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  3.0f,
	  "Shadows sharp where things meet the ground and softer farther out. Off at the left: one even edge." },
	{ "Sun Size",
	  "sun_size",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.5f,
	  6.0f,
	  "A larger sun softens shadows more. It grows near the horizon." },
	{ "Soft Quality",
	  "shadow_soft_q",
	  CHOICE,
	  3,
	  { "Hard", "Low", "High" },
	  { 0, 1, 2 },
	  0,
	  0,
	  "How many samples a soft edge takes. Hard takes one and is lightest on the GPU." },
	{ "Detail",
	  "scene_shadow_size",
	  CHOICE,
	  5,
	  { "Low", "Medium", "Normal", "High", "Ultra" },
	  { 1024, 1536, 2048, 4096, 8192 },
	  0,
	  0,
	  "Sharper shadows close up. Higher uses more video memory." },
	HEADER_ROW("Night"),
	{ "Moon Shadows",
	  "moon_shadow",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "How dark the moon's shadows are next to the sun's." },
	{ "Lamp Fill",
	  "shadow_fill",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "How much a lamp's light fills the sun's and moon's shadows around it. Off at the left." },
	HEADER_ROW("Lamps"),
	{ "Lamp Shadows",
	  "scene_lamp_shadows",
	  CHOICE,
	  4,
	  { "Off", "1", "2", "4" },
	  { 0, 1, 2, 4 },
	  0,
	  0,
	  "How many of the nearest lamps cast shadows of characters." },
	{ "Walls Cast",
	  "scene_lamp_zone",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "Walls and props cast lamp shadows too, not only characters." },
};

static const Row LIGHTING_ROWS[] = {
	HEADER_ROW("Lamps"),
	{ "Lamp Light",
	  "scene_lamps",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "Every lit lamp and torch lights the world around it. Off at the left: the game's few nearby lights." },
	HEADER_ROW("Night"),
	{ "Night Brightness",
	  "night_exposure",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.3f,
	  1.0f,
	  "How bright the moon and sky light are at midnight. Lamps stay as bright. At the right: as the game has it." },
	{ "Night Tint",
	  "night_tint",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "A cool, grey moonlight at night." },
	HEADER_ROW("Bounce Light"),
	{ "Strength",
	  "scene_gi",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "Sunlit ground and walls light what stands near them. Off at the left." },
	{ "Quality",
	  "scene_gi_q",
	  CHOICE,
	  3,
	  { "Low", "High", "Per Pixel" },
	  { 1, 2, 3 },
	  0,
	  0,
	  "How finely the bounce light is worked out. Low is lightest on the GPU." },
	HEADER_ROW("Ambient Occlusion"),
	{ "Strength",
	  "scene_ao",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.5f,
	  "Soft shade where surfaces meet. Off at the left." },
	{ "Quality",
	  "scene_ao_q",
	  CHOICE,
	  2,
	  { "Low", "High" },
	  { 1, 2 },
	  0,
	  0,
	  "How many samples the shade takes a frame. Low is lightest on the GPU." },
	{ "Radius",
	  "scene_ao_radius",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.25f,
	  3.0f,
	  "How far from a corner the shade reaches." },
	HEADER_ROW("Highlights"),
	{ "Strength",
	  "scene_spec",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "The sun's, moon's and lamps' glint on stone and armor. Off at the left." },
	{ "Wetness",
	  "scene_spec_wet",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "Surfaces as if after rain: sharper, brighter highlights." },
};

static const Row ATMOSPHERE_ROWS[] = {
	HEADER_ROW("Fog"),
	{ "Modern Fog",
	  "fog_modern",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "Haze that scatters light instead of fading to grey: bluer far away, warm toward the sun, halos round lamps. OFF: the game's fog." },
	{ "Density",
	  "fog_density",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.25f,
	  3.0f,
	  "How thick the haze is next to the game's own fog distance." },
	{ "Ground Fog",
	  "fog_thin",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0.15f,
	  "How fast the haze thins as the ground rises: valleys fill, ridges stand clear." },
	{ "Lamp Halos",
	  "fog_lamps",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  3.0f,
	  "Lamplight glowing in the haze round each lamp." },
	{ "Volume",
	  "fog_volume",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "The haze as one volume with the sun shafts: light shafts through the mist, shadowed by the world. OFF is lighter on the GPU." },
	{ "Drifting Mist",
	  "fog_ground",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "Patches of mist drifting low over the ground, with Volume. Off at the left." },
	HEADER_ROW("Sun Shafts"),
	{ "Strength",
	  "post_shafts",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "Shafts of sunlight through the air, shadowed by the world. Off at the left." },
	{ "Quality",
	  "shafts_q",
	  CHOICE,
	  2,
	  { "Low", "High" },
	  { 1, 2 },
	  0,
	  0,
	  "How many steps the shafts take. Low is lightest on the GPU." },
	HEADER_ROW("Bloom"),
	{ "Strength",
	  "post_bloom",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "A glow around bright lights and the sky. Off at the left." },
	{ "Effect Glow",
	  "bloom_emissive_fx",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  4.0f,
	  "How strongly spells and effects glow." },
	{ "Lamp Glow",
	  "bloom_emissive_lights",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  4.0f,
	  "How strongly lamps and lanterns glow." },
	HEADER_ROW("Depth of Field"),
	{ "Strength",
	  "post_dof",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  2.0f,
	  "Softens the far distance, keeping you sharp. Off at the left." },
	{ "Sharp Distance",
	  "dof_range",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  10.0f,
	  150.0f,
	  "How far behind you the world stays sharp." },
};

static const Row WATER_ROWS[] = {
	HEADER_ROW("Water"),
	{ "Modern Water",
	  "water",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "Water that bends and reflects the world, with foam at its edges. OFF: as the game draws it." },
	{ "Reflection",
	  "water_reflect",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "How much of the sky the water mirrors." },
	{ "Sun Highlight",
	  "water_spec",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  4.0f,
	  "The sun's glint on the water." },
	{ "Foam",
	  "water_foam",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  1.0f,
	  "Foam where the water meets the shore." },
	{ "Surface Lift",
	  "water_lift",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0.5f,
	  "Raises the water over shallow ground it would sink into." },
	HEADER_ROW("Grass"),
	{ "Grass",
	  "grass",
	  TOGGLE,
	  2,
	  { "ON", "OFF" },
	  { 1, 0 },
	  0,
	  0,
	  "Tufts of grass on grassy ground around you." },
	{ "Density",
	  "grass_density",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  1.0f,
	  16.0f,
	  "Tufts to a square yalm near you." },
	{ "Distance",
	  "grass_radius",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  10.0f,
	  100.0f,
	  "How far from you the grass grows, in yalms." },
	{ "Height",
	  "grass_height",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.2f,
	  1.5f,
	  "How tall the grass grows, in yalms." },
	{ "Wind",
	  "grass_wind",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0,
	  0.5f,
	  "How far the wind bends the grass. Still at the left." },
};

#endif

/*
 * Config > Gamepad: one row per padsin000 function, in FFXiPadConfig.exe's
 * words (its slots are the dialog's control ids, 0x6ef318).
 *
 * Sticks is ours, not the game's. It sets which of the controller's own axes
 * each stick axis is (host/padmap.c), for controllers SDL reads wrong (a
 * handheld's built-in sticks). Select records the stick pushed.
 *
 * Left out: the sticks' directions (13-20), the tool's movement-control toggles
 * (10, 11, 26), Shutdown (27), Jump (30) and the button combination (29,
 * padexsin000). 25 is the tool's Take Screenshot. This game opens its soft
 * keyboard with it (action 0x24), and iOS keeps it at none (host64.c
 * soft_keyboard_off).
 */
#define PAD_ROW(label, f, help) \
	{ label, "@pad" #f, PICK, 0, { 0 }, { 0 }, 0, 0, help }
static const Row GAMEPAD_ROWS[] = {
	HEADER_ROW("Buttons"),
	PAD_ROW("Select / Confirm", 7,
		"Select or confirm; target the nearest; talk to an NPC."),
	PAD_ROW("Cancel", 5, "Cancel or go back."),
	PAD_ROW("Active Window", 8,
		"Switch the active window; open a window's options."),
	PAD_ROW("Main Menu", 6, "Open the main menu."),
	PAD_ROW("Autorun", 0, "Run on while moving."),
	PAD_ROW("Macro Palette (Ctrl)", 1, "Hold for the first macro palette."),
	PAD_ROW("Macro Palette (Alt)", 3, "Hold for the second macro palette."),
	PAD_ROW("Heal / Lock Target", 4,
		"Heal with no target; lock on with one."),
	PAD_ROW("Change View", 2, "First or third person."),
	PAD_ROW("Target Nearby NPC", 28, "Target the nearest NPC."),
	PAD_ROW("Map", 31, "Open the map."),
	PAD_ROW("Hide Menus", 9, "Hide every window; again to show them."),
	PAD_ROW("Logout", 12, "The logout menu."),
#ifndef FFXI_IOS
	PAD_ROW("Soft Keyboard", 25,
		"The game's on-screen keyboard, to type with the pad."),
#endif
	HEADER_ROW("Sticks"),
	{ "Left Stick Across", "@pmap16", PICK, 0, { 0 }, { 0 }, 0, 0, "" },
	{ "Left Stick Up / Down", "@pmap17", PICK, 0, { 0 }, { 0 }, 0, 0, "" },
	{ "Right Stick Across", "@pmap18", PICK, 0, { 0 }, { 0 }, 0, 0, "" },
	{ "Right Stick Up / Down", "@pmap19", PICK, 0, { 0 }, { 0 }, 0, 0, "" },
	HEADER_ROW("Menu Directions"),
	PAD_ROW("Up", 21, "Up in menus."),
	PAD_ROW("Down", 22, "Down in menus."),
	PAD_ROW("Left", 23, "Left in menus."),
	PAD_ROW("Right", 24, "Right in menus."),
};

static const Row INTERFACE_ROWS[] = {
	HEADER_ROW("Nameplates"),
	{ "Shape",
	  "@nameplates",
	  CHOICE,
	  2,
	  { "Fixed", "Stretched" },
	  { 1, 0 },
	  0,
	  0,
	  "Fixed keeps names over heads their 4:3 shape in a wide window; Stretched widens them as the game does." },
	{ "Size",
	  "@nameplate_size",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.5f,
	  2.0f,
	  "How large the names over heads are." },
	HEADER_ROW("Menus: Content"),
	{ "Trust",
	  "@hide0",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Trust in the combat menu and in the main menu's Magic." },
	{ "Mounts",
	  "@hide7",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Mount in Abilities, the combat menu's and the main menu's." },
	{ "Geomancy",
	  "@hide1",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Geomancy in the main menu's Magic." },
	HEADER_ROW("Menus: Status Pages"),
	{ "Master Levels",
	  "@hide3",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Master Levels in the main menu's Status." },
	{ "Unity",
	  "@hide4",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Unity in the main menu's Status." },
	{ "Job Points",
	  "@hide5",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Job Points in the main menu's Status." },
	{ "Alter Ego Points",
	  "@hide6",
	  TOGGLE,
	  2,
	  { "Show", "Hide" },
	  { 1, 0 },
	  0,
	  0,
	  "Alter Ego Points in the main menu's Status." },
	HEADER_ROW("Text"),
	{ "High Res Glyphs",
	  "@hires_glyphs",
	  CHOICE,
	  2,
	  { "Off", "On" },
	  { 0, 1 },
	  0,
	  0,
	  "The menus' and nameplates' letters redrawn to stay sharp at any UI Scale. Off: the game's own." },
	HEADER_ROW("Addons"),
	{ "Addon Scale",
	  "@addon_scale",
	  SLIDER,
	  0,
	  { 0 },
	  { 0 },
	  0.5f,
	  3.0f,
	  "How large addons draw, apart from UI Scale. Their windows and text grow with it." },
#ifdef __APPLE__
	HEADER_ROW("Keyboard"),
	{ "Command Key",
	  "@cmd_ctrl",
	  CHOICE,
	  2,
	  { "Command", "Ctrl" },
	  { 0, 1 },
	  0,
	  0,
	  "Ctrl makes Command the game's Ctrl key, for keyboards without a right Ctrl. The menu bar's Command "
	  "shortcuts are off meanwhile, all but Quit." },
#endif
};

/* Saving settings */

static void join(const char *dir, const char *name, char *out, size_t n)
{
	size_t len = strlen(dir);
	snprintf(out, n, "%s%s%s", dir,
		 len && (dir[len - 1] == '/' || dir[len - 1] == '\\') ? "" :
									"/",
		 name);
}

/*
 * The scene effects' settings file, where the graphics back ends find it
 * (cachedir.h).
 */
static int fx_file(char *out, size_t n)
{
	const char *file = getenv("FFXI_FX_FILE");
	char dir[900];
	if (file && *file)
		return snprintf(out, n, "%s", file), 1;
	if (cache_dir(dir, sizeof dir))
		return snprintf(out, n, "%s/fx.txt", dir), 1;
	return 0;
}

/*
 * Writes the changed scene settings into the settings file. An existing line
 * for a key is rewritten in place, and the rest of the file (other keys, notes)
 * is kept. Missing keys go at the end.
 */
static void save_fx(void)
{
	char path[1100], tmp[1200];
	if (!fx_file(path, sizeof path))
		return;
	char *dir = SDL_strdup(path);
	char *slash = strrchr(dir, '/'), *back = strrchr(dir, '\\');
	if (back > slash)
		slash = back;
	if (slash)
		*slash = 0, SDL_CreateDirectory(dir);
	SDL_free(dir);
	snprintf(tmp, sizeof tmp, "%s.new", path);
	FILE *in = fopen(path, "r");
	FILE *out = fopen(tmp, "w");
	if (!out) {
		if (in)
			fclose(in);
		fprintf(stderr, "[modern] cannot write %s\n", tmp);
		return;
	}
	int written[64] = { 0 };
	char line[512], key[64];
	float v;
	while (in && fgets(line, sizeof line, in)) {
		int k = -1;
		if (sscanf(line, " %63[a-z_] = %f", key, &v) == 2)
			for (int i = 0; i < g_nfx_keys; ++i)
				if (!strcmp(g_fx_keys[i], key))
					k = i;
		if (k < 0)
			fputs(line, out);
		else if (!written[k]) {
			fprintf(out, "%s=%g\n", key, (double)gfx_fx_get(key));
			written[k] = 1;
		}
	}
	if (in)
		fclose(in);
	for (int i = 0; i < g_nfx_keys; ++i)
		if (!written[i])
			fprintf(out, "%s=%g\n", g_fx_keys[i],
				(double)gfx_fx_get(g_fx_keys[i]));
	if (fclose(out) ||
	    !SDL_RenamePath(
		    tmp,
		    path)) /* SDL_RenamePath: rename() on Windows will not replace a file */
		fprintf(stderr, "[modern] cannot replace %s\n", path);
}

/*
 * Writes the display values into the settings file. Their lines are rewritten
 * in place, the rest kept, and any missing ones added. The background's
 * lines (0003, 0004) are kept as they are and never added: the host sizes
 * the world from the window (host64.c world_size), and never saves it.
 */
static void save_display(void)
{
	static const char *const NAMES[7] = { "0001", "0002", "0003", "0004",
					      "0037", "0038", "0034" };
	const int v[7] = { g_win_w,  g_win_h,  g_bg,  g_bg,
			   g_menu_w, g_menu_h, g_mode };
	char tmp[1200], line[512];
	if (!g_settings_reg[0])
		return;
	snprintf(tmp, sizeof tmp, "%s.new", g_settings_reg);
	FILE *in = fopen(
		g_settings_reg,
		"rb"); /* bytes as they are: its line endings are kept (crlf) */
	FILE *out = fopen(tmp, "wb");
	if (!out) {
		if (in)
			fclose(in);
		fprintf(stderr, "[modern] cannot write %s\n", tmp);
		return;
	}
	int written[7] = { 0 }, crlf = 1, any = 0;
	while (in && fgets(line, sizeof line, in)) {
		size_t n = strlen(line);
		if (!any)
			crlf = n >= 2 && line[n - 2] == '\r', any = 1;
		int k = -1;
		for (int i = 0; i < 7; ++i)
			if (line[0] == '"' && !strncmp(line + 1, NAMES[i], 4) &&
			    line[5] == '"')
				k = i;
		if (k < 0 || k == 2 || k == 3)
			fputs(line, out);
		else if (!written[k]) {
			fprintf(out, "\"%s\"=dword:%08x%s", NAMES[k],
				(unsigned)v[k], crlf ? "\r\n" : "\n");
			written[k] = 1;
		}
	}
	if (in)
		fclose(in);
	else
		fprintf(out,
			"REGEDIT4\r\n\r\n[HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI]\r\n");
	for (int i = 0; i < 7; ++i)
		if (!written[i] && i != 2 && i != 3)
			fprintf(out, "\"%s\"=dword:%08x%s", NAMES[i],
				(unsigned)v[i], crlf ? "\r\n" : "\n");
	if (fclose(out) || !SDL_RenamePath(tmp, g_settings_reg))
		fprintf(stderr, "[modern] cannot replace %s\n", g_settings_reg);
	else
		fprintf(stderr,
			"[modern] display from the next start: mode %d, %dx%d, menus %dx%d, background %d\n",
			g_mode, g_win_w, g_win_h, g_menu_w, g_menu_h, g_bg);
}

static void save(void)
{
	/* keys put without a touch (quality_fill) wait for the next save */
	if (g_fx_touched)
		save_fx(), g_nfx_keys = 0;
	g_fx_touched = 0;
	if (g_host_touched && g_data_dir[0]) {
		char path[1100];
		join(g_data_dir, "modern.cfg", path, sizeof path);
		FILE *f = fopen(path, "w");
		if (f) {
			fprintf(f,
				"fps_divisor=%u\nfps_limit=%u\nui_aspect=%g\nhide=%u\n",
				g_setup.fps_divisor ? *g_setup.fps_divisor : 1u,
				g_setup.fps_limit ? *g_setup.fps_limit : 0u,
				(double)g_ui_aspect, g_hide);
			if (g_own_shadows >= 0)
				fprintf(f, "game_shadows=%d\n", g_own_shadows);
			fprintf(f, "cmd_ctrl=%d\n", user32_cmd_as_ctrl());
			fprintf(f, "hires_glyphs=%d\n", d3d8_hires_glyphs());
			fprintf(f, "addon_scale=%g\n", (double)g_addon_px);
			if (g_ui_scale > 0.0f)
				fprintf(f, "ui_scale=%g\n", (double)g_ui_scale);
			if (g_volume[0] >= 0)
				fprintf(f, "effects_volume=%d\n", g_volume[0]);
			if (g_volume[1] >= 0)
				fprintf(f, "music_volume=%d\n", g_volume[1]);
			if (g_setup.nameplate_fix && g_setup.nameplate_sx &&
			    g_setup.nameplate_sy)
				fprintf(f,
					"nameplates=%d\nnameplate_scale=%gx%g\n",
					*g_setup.nameplate_fix,
					(double)*g_setup.nameplate_sx,
					(double)*g_setup.nameplate_sy);
			fclose(f);
		} else
			fprintf(stderr, "[modern] cannot write %s\n", path);
	}
	g_host_touched = 0;
}

/* A key=value file's value for key, or NULL. */
static const char *cfg_value(const char *path, const char *key, char *buf,
			     size_t n)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return NULL;
	const char *found = NULL;
	char line[512];
	size_t klen = strlen(key);
	while (!found && fgets(line, sizeof line, f))
		if (!strncmp(line, key, klen) && line[klen] == '=') {
			line[strcspn(line, "\r\n")] = 0;
			SDL_strlcpy(buf, line + klen + 1, n);
			found = buf;
		}
	fclose(f);
	return found;
}

/* modern.cfg's UI Scale in data_dir, or 0 if the player picked none. */
static float saved_ui_scale(const char *path)
{
	char buf[64];
	float v = cfg_value(path, "ui_scale", buf, sizeof buf) ?
			  (float)atof(buf) :
			  0.0f;
	return v >= 0.5f && v <= 4.0f ? v : 0.0f;
}

float modern_saved_ui_scale(const char *data_dir)
{
	char path[1100];
	if (!data_dir || !data_dir[0])
		return 0.0f;
	join(data_dir, "modern.cfg", path, sizeof path);
	return saved_ui_scale(path);
}

/*
 * A DWORD from the settings file ("name"=dword:hex). Else the value the game
 * runs with (the registry as loaded, since the file may not exist yet or lack
 * it). Else dflt.
 */
static int settings_dword(const char *name, int dflt)
{
	char line[256], want[16];
	snprintf(want, sizeof want, "\"%s\"=dword:", name);
	int v = dflt, found = 0;
	FILE *f = g_settings_reg[0] ? fopen(g_settings_reg, "r") : NULL;
	if (f) {
		while (fgets(line, sizeof line, f))
			if (!strncmp(line, want, strlen(want)))
				v = (int)strtoul(line + strlen(want), NULL, 16),
				found = 1;
		fclose(f);
	}
	uint32_t r;
	if (!found &&
	    reg_get_dword(
		    "HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI",
		    name, &r))
		v = (int)r;
	return v;
}

static void res_add(int w, int h)
{
	if (w < 640 || h < 480)
		return;
	for (int i = 0; i < g_res.n; ++i)
		if (g_res.w[i] == w && g_res.h[i] == h)
			return;
	if (g_res.n == MAX_LIST)
		return;
	int at = g_res.n++;
	/* Sort narrowest first, then shortest. */
	while (at > 0 && (g_res.w[at - 1] > w ||
			  (g_res.w[at - 1] == w && g_res.h[at - 1] > h))) {
		g_res.w[at] = g_res.w[at - 1], g_res.h[at] = g_res.h[at - 1];
		memcpy(g_res.text[at], g_res.text[at - 1],
		       sizeof g_res.text[0]);
		--at;
	}
	g_res.w[at] = w, g_res.h[at] = h;
	snprintf(g_res.text[at], sizeof g_res.text[0], "%dx%d", w, h);
}

/*
 * The sizes the window can be: the modes of the display the game's window is
 * on, plus the size in the settings file. A few common sizes when SDL knows no
 * display yet.
 */
static void lists_fill(void)
{
	if (!g_pad.n)
		for (int i = 0; i < PAD_NBUTTONS; ++i)
			SDL_strlcpy(g_pad.text[g_pad.n++], PAD_BUTTONS[i].name,
				    sizeof g_pad.text[0]);
	if (!g_pmap_axis.n)
		for (int i = 0; i < PADMAP_NAXIS_CHOICES; ++i)
			SDL_strlcpy(g_pmap_axis.text[g_pmap_axis.n++],
				    padmap_choice(1, i),
				    sizeof g_pmap_axis.text[0]);
	if (!g_scale.n)
		for (int i = 0; i <= 10; ++i) {
			g_scale.v[g_scale.n] = 0.5f + 0.25f * (float)i;
			snprintf(g_scale.text[g_scale.n++],
				 sizeof g_scale.text[0], "%gx",
				 (double)(0.5f + 0.25f * (float)i));
		}
	if (g_res.n)
		return;
	int nwin = 0, nmodes = 0;
	SDL_DisplayID display = 0;
	if (SDL_WasInit(SDL_INIT_VIDEO)) {
		SDL_Window **wins = SDL_GetWindows(&nwin);
		display = wins && nwin > 0 ? SDL_GetDisplayForWindow(wins[0]) :
					     0;
		SDL_free(wins);
		if (!display)
			display = SDL_GetPrimaryDisplay();
	}
	SDL_DisplayMode **modes =
		display ? SDL_GetFullscreenDisplayModes(display, &nmodes) :
			  NULL;
	for (int i = 0; modes && i < nmodes; ++i)
		res_add(modes[i]->w, modes[i]->h);
	SDL_free(modes);
	const SDL_DisplayMode *desk =
		display ? SDL_GetDesktopDisplayMode(display) : NULL;
	if (desk)
		res_add(desk->w, desk->h);
	if (g_res.n < 2) {
		static const int COMMON[][2] = {
			{ 1280, 720 },	{ 1600, 900 },	{ 1920, 1080 },
			{ 2560, 1440 }, { 3440, 1440 }, { 3840, 2160 }
		};
		for (size_t i = 0; i < sizeof COMMON / sizeof COMMON[0]; ++i)
			res_add(COMMON[i][0], COMMON[i][1]);
	}
	res_add(g_win_w, g_win_h);
	fprintf(stderr,
		"[modern] display: %dx%d, menus %dx%d, background %d (%s); %d sizes, at %s; scale at %s\n",
		g_win_w, g_win_h, g_menu_w, g_menu_h, g_bg, g_settings_reg,
		g_res.n, g_res.text[list_at(&g_res)],
		g_scale.text[list_at(&g_scale)]);
}

/* Guest memory */

static uint32_t gbytes(const void *p, uint32_t n)
{
	uint32_t a = gheap_alloc(n, 1);
	if (a)
		memcpy(GUEST_PTR(a), p, n);
	return a;
}

static uint32_t gstr(const char *s)
{
	return gbytes(s, (uint32_t)strlen(s) + 1);
}

static int guest_is(uint32_t addr, const void *bytes, size_t n)
{
	return !memcmp(GUEST_PTR(addr), bytes, n);
}

/* Layouts */

/*
 * A copy of the payload of the chunk called name, of the given type (0x30
 * layout, 0x31 sprite sheet), in an install DAT such as "ROM\\119\\51.DAT".
 * NULL if not found.
 */
static uint8_t *dat_chunk(const char *file, int type, const char *name,
			  size_t *size)
{
	/*
	 * The game's path for it, then the file it opens: a DAT overlay's, else
	 * the install's.
	 */
	char guest[1200], path[1200];
	snprintf(guest, sizeof guest, "%s\\%s", g_game, file);
	if (!vfs_overlay_path(guest, path, sizeof path) &&
	    !vfs_host_path(guest, path, sizeof path))
		return NULL;
	size_t got = 0;
	uint8_t *d = plat_read_file(
		path,
		&got); /* the platform's: in the browser the install is served */
	if (!d)
		return NULL;
	long n = (long)got;
	uint8_t *out = NULL;
	for (long o = 0; d && o + 16 <= n;) {
		uint32_t info = (uint32_t)d[o + 4] | d[o + 5] << 8 |
				d[o + 6] << 16 | (uint32_t)d[o + 7] << 24;
		long len = (long)((info >> 7) & 0x7FFFF) * 16;
		if (len < 16 || o + len > n)
			break;
		if ((int)(info & 0x7F) == type && len >= 48 &&
		    !memcmp(d + o + 16, name, 16)) {
			*size = (size_t)len - 16;
			out = malloc(*size);
			if (out)
				memcpy(out, d + o + 16, *size);
			break;
		}
		o += len;
	}
	free(d);
	return out;
}

/* The layout called name in the menu DAT (the lobby's: 50.DAT). */
static uint8_t *dat_layout_in(const char *file, const char *name, size_t *size)
{
	return dat_chunk(file, 0x30, name, size);
}

static uint8_t *dat_layout(const char *name, size_t *size)
{
	return dat_layout_in("ROM\\119\\51.DAT", name, size);
}

static void w16(uint8_t *p, int v)
{
	p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8);
}

static int r16(const uint8_t *p)
{
	return (int16_t)(p[0] | p[1] << 8);
}

typedef struct Ref {
	int slot, index;
	const char *name; /* 16 characters */
} Ref;

/*
 * A layout block, the window (id < 0) or an item, a multiple of 16 bytes:
 *   +0 size, +2 x, +4 y, +0xa w, +0xc h, +0xe/+0x10 offset (the title tab's)
 *   window: +0x13 flag, +0x14 refs, +0x15/+0x16 its strings' lengths
 *   item: +0x12 id, +0x15 previous, next, up, down, right, left (ids; 0xff
 *     none), +0x1b refs, +0x1d/+0x1e its strings' lengths
 *   +0x20: the refs (u16 slot, i16 sprite, sheet name[16]), then two strings
 *     (the help line's and title's text ids; "-1" for none)
 */
static size_t block(uint8_t *p, int x, int y, int w, int h, int id,
		    const uint8_t links[6], const Ref *refs, int nrefs,
		    const char *s1, const char *s2, int flag)
{
	size_t l1 = strlen(s1), l2 = strlen(s2),
	       size = (0x20 + 20 * (size_t)nrefs + l1 + 1 + l2 + 1 + 15) &
		      ~(size_t)15;
	memset(p, 0, size);
	w16(p, (int)size), w16(p + 2, x), w16(p + 4, y), w16(p + 0xa, w),
		w16(p + 0xc, h);
	if (id < 0)
		p[0x13] = (uint8_t)flag, p[0x14] = (uint8_t)nrefs,
		p[0x15] = (uint8_t)l1, p[0x16] = (uint8_t)l2;
	else {
		w16(p + 0x12, id);
		memcpy(p + 0x15, links, 6);
		p[0x1b] = (uint8_t)nrefs, p[0x1d] = (uint8_t)l1,
		p[0x1e] = (uint8_t)l2;
	}
	uint8_t *q = p + 0x20;
	for (int i = 0; i < nrefs; ++i, q += 20) {
		w16(q, refs[i].slot), w16(q + 2, refs[i].index);
		memcpy(q + 4, refs[i].name, 16);
	}
	memcpy(q, s1, l1 + 1);
	memcpy(q + l1 + 1, s2, l2 + 1);
	return size;
}

/*
 * The menu font's small glyphs in "font font" (datui.h), which the game's
 * captions and buttons are made of.
 */
typedef UiGlyph Glyph;

static const Glyph *glyph(char c)
{
	return ui_menu_glyph(c);
}

static int text_width(const char *s)
{
	return ui_menu_text_width(s);
}

static const char NEWTEX[] = "menu    newtex  ", GAUGE[] = "menu    gauge   ",
		  BUTTONTO[] = "menu    buttonto", FONT[] = "font    font    ",
		  HFR1[] = "menu    hfr1    ", MENU2FON[] = "menu    menu2fon";

/*
 * Colours are RGBA per vertex (TL, TR, BL, BR). 0x7f leaves the texel as it is.
 * Modes are as the game's sheets have them (their bytes in order).
 */
enum {
	WHITE = 0x7f7f7f7fu,
	SHADOW = 0x7f7f7f20u, /* a button's words' drop shadow */
	PILL_COL = 0x60607f70u, /* a button */
	PILL_SHADOW = 0x00000070u,
	HEADER_COL =
		0x7f6c207fu, /* a group's name: the gold of the game's own headings */
	M_PANEL = 0x01000101u, /* a panel's own parts */
	M_ITEM = 0x01000201u, /* a button's */
	M_SHADOW = 0x01020001u,
	M_GAUGE = 0x00000201u,
};

#ifdef FFXI_WII
/*
 * The sheet being built, then copied to the guest. On the Wii it lives in a
 * block of the guest's heap only while the sheets are built, so its pages
 * are touched only as far as written. XI_WII_BSS_OLD keeps it static.
 */
#define SHEET_BYTES (512u * 1024u)
#if !defined(FFXI_WII_BSS_OLD)
#define SHEET_IN_GUEST 1
static uint32_t g_sheet_scratch;
#else
#define SHEET_IN_GUEST 0
static uint8_t g_sheet_static[SHEET_BYTES];
#endif
static struct {
	uint8_t *p;
	size_t cap, n, count_at;
	int sprites, overflow;
} S;

static void sheet_start(void)
{
	S.n = 0;
	S.sprites = 0;
	S.overflow = 0;
#if SHEET_IN_GUEST
	if (!g_sheet_scratch) {
		g_sheet_scratch = gheap_alloc(SHEET_BYTES, 0);
		if (g_sheet_scratch) {
			S.p = GUEST_PTR(g_sheet_scratch);
			S.cap = SHEET_BYTES;
		}
	}
#else
	S.p = g_sheet_static;
	S.cap = sizeof(g_sheet_static);
#endif
	if (!S.p)
		S.overflow = 1;
}

/* The sheets are built (or not): the scratch goes back to the heap. */
static void sheet_done(void)
{
#if SHEET_IN_GUEST
	if (g_sheet_scratch)
		gheap_free(g_sheet_scratch);
	g_sheet_scratch = 0;
	S.p = NULL;
	S.cap = 0;
#endif
}

static void put(const void *b, size_t n)
{
	if (S.overflow || S.n + n > S.cap) {
#else
static struct {
	uint8_t p[512 * 1024];
	size_t n, count_at;
	int sprites, overflow;
} S;

static void put(const void *b, size_t n)
{
	if (S.n + n > sizeof S.p) {
#endif
		S.overflow = 1;
		return;
	}
	memcpy(S.p + S.n, b, n);
	S.n += n;
}

static int sprite_begin(void)
{
	S.count_at = S.n;
	put("", 1);
	return S.sprites++;
}

static void part4(int x0, int y0, int x1, int y1, int uw, int uh, int u, int v,
		  const uint32_t col[4], uint32_t mode, const char *image)
{
	if (S.overflow || S.p[S.count_at] == 255)
		return;
	uint8_t b[61] = { 0 };
	int16_t xy[12] = { (int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y0,
			   (int16_t)x0, (int16_t)y1, (int16_t)x1, (int16_t)y1,
			   (int16_t)uw, (int16_t)uh, (int16_t)u,  (int16_t)v };
	for (int i = 0; i < 12; ++i)
		b[2 * i] = (uint8_t)xy[i],
		      b[2 * i + 1] = (uint8_t)((uint16_t)xy[i] >> 8);
	for (int k = 0; k < 4; ++k)
		for (int i = 0; i < 4; ++i)
			b[25 + 4 * k + i] = (uint8_t)(col[k] >> (24 - 8 * i));
	for (int i = 0; i < 4; ++i)
		b[41 + i] = (uint8_t)(mode >> (24 - 8 * i));
	memcpy(b + 45, image, 16);
	put(b, sizeof b);
	S.p[S.count_at]++;
}

static void part(int x0, int y0, int x1, int y1, int uw, int uh, int u, int v,
		 uint32_t col, uint32_t mode, const char *image)
{
	const uint32_t c[4] = { col, col, col, col };
	part4(x0, y0, x1, y1, uw, uh, u, v, c, mode, image);
}

/*
 * Draws s with its line's top at x, y: a button's words (a drop shadow under
 * each glyph) or a panel's.
 */
static const char *g_font =
	FONT; /* the glyphs' image: the lobby's panel names it "FONT    font    " */

static void words(int x, int y, const char *s, int button)
{
	for (int pass = button ? 0 : 1; pass < 2; ++pass) {
		int at = x, d = pass ? 0 : 2;
		for (const char *c = s; *c; ++c) {
			const Glyph *g = glyph(*c);
			if (!g) {
				at += 4;
				continue;
			}
			int top = y + g->v - g->top + d;
			part(at + d, top, at + d + g->w, top + g->h, g->w, g->h,
			     g->u, g->v, pass ? WHITE : SHADOW,
			     pass ? (button ? M_ITEM : M_PANEL) : M_SHADOW,
			     g_font);
			at += g->w - 1;
		}
	}
}

/* A panel's words in their own colour. */
static void words_in(int x, int y, const char *s, uint32_t col)
{
	for (int at = x; *s; ++s) {
		const Glyph *g = glyph(*s);
		if (!g) {
			at += 4;
			continue;
		}
		int top = y + g->v - g->top;
		part(at, top, at + g->w, top + g->h, g->w, g->h, g->u, g->v,
		     col, M_PANEL, g_font);
		at += g->w - 1;
	}
}

/*
 * The menu pill, w wide and 16 tall. "menu/buttonto" holds it in two strips:
 * left end and body (row 0 from u 16), body and right end (row 16). The game's
 * own 88-wide buttons put them side by side, but at other widths the bodies
 * meet in a seam. So we draw the left end, one stretched body, then the right
 * end.
 */
static void pill(int x, int y, int w, uint32_t col, uint32_t mode)
{
	part(x, y, x + 8, y + 16, 8, 16, 16, 0, col, mode, BUTTONTO);
	part(x + 8, y, x + w - 8, y + 16, 32, 16, 0, 16, col, mode, BUTTONTO);
	part(x + w - 8, y, x + w, y + 16, 8, 16, 32, 16, col, mode, BUTTONTO);
}

/* A button: its pill and words, left-aligned as the game's are. */
static int button_sprite(const char *s, int w)
{
	int i = sprite_begin();
	pill(0, 0, w, PILL_COL, M_ITEM);
	words(5, 1, s, 1);
	return i;
}

/*
 * The red line the game draws under the current choice's button. Drawn at the
 * button's x + 0x25, y + 4 (PAGE_MARK), from 6 to w - 3 across its foot.
 */
static int underline_sprite(int w)
{
	int i = sprite_begin(), x0 = 6 - 0x25, x1 = w - 3 - 0x25;
	part(x0, 13, x0 + 9, 16, 9, 3, 9, 22, WHITE, M_ITEM, GAUGE);
	part(x0 + 9, 13, x1 - 8, 16, 8, 3, 10, 22, WHITE, M_ITEM, GAUGE);
	part(x1 - 8, 13, x1, 16, 8, 3, 11, 22, WHITE, M_ITEM, GAUGE);
	return i;
}

/*
 * A list window's title tab, like "comwin" sprite 21 (Config's): a bar of the
 * theme's frame under the words, centred over a window w wide, its ends fading
 * out. The words use the menus' title font ("menu2fon", ROM/0/1.DAT). The glyph
 * places are as the game's own tabs have them, for the letters our titles need.
 * Returns where the bar starts and how wide it is, for the tab's layout block.
 */
static const struct {
	char c;
	short u, v, w, h;
} TITLE_GLYPHS[] = {
	{ 'A', 3, 161, 8, 9 },	 { 'a', 23, 175, 6, 7 },
	{ 'c', 41, 175, 6, 7 },	 { 'd', 50, 173, 6, 9 },
	{ 'e', 59, 175, 6, 7 },	 { 'n', 136, 175, 7, 7 },
	{ 'v', 207, 175, 8, 7 },
};

static int title_sprite(const char *s, int w, int *bar_x, int *bar_w)
{
	int i = sprite_begin(), tw = 0;
	for (const char *c = s; *c; ++c)
		for (size_t k = 0;
		     k < sizeof TITLE_GLYPHS / sizeof TITLE_GLYPHS[0]; ++k)
			if (TITLE_GLYPHS[k].c == *c)
				tw += TITLE_GLYPHS[k].w;
	int x0 = (w - tw) / 2, x1 = x0 + tw;
	const uint32_t mid[4] = { 0x7f7f7f40u, 0x7f7f7f40u, 0x7f7f7f40u,
				  0x7f7f7f40u },
		       left[4] = { 0x7f7f7f00u, 0x7f7f7f40u, 0x7f7f7f00u,
				   0x7f7f7f40u },
		       right[4] = { 0x7f7f7f40u, 0x7f7f7f00u, 0x7f7f7f40u,
				    0x7f7f7f00u };
	part4(x0, 0, x1, 4, tw, 4, 0, 1, mid, M_SHADOW, HFR1);
	part4(x0 - 8, 0, x0, 4, 8, 4, 24, 1, left, M_SHADOW, HFR1);
	part4(x1, 0, x1 + 8, 4, 8, 4, 0, 1, right, M_SHADOW, HFR1);
	for (int at = x0; *s; ++s)
		for (size_t k = 0;
		     k < sizeof TITLE_GLYPHS / sizeof TITLE_GLYPHS[0]; ++k)
			if (TITLE_GLYPHS[k].c == *s) {
				const int gw = TITLE_GLYPHS[k].w,
					  gh = TITLE_GLYPHS[k].h,
					  top = TITLE_GLYPHS[k].v == 175 ? -1 :
									   -3;
				part(at, top, at + gw, top + gh, gw, gh,
				     TITLE_GLYPHS[k].u, TITLE_GLYPHS[k].v,
				     WHITE, M_PANEL, MENU2FON);
				at += gw;
			}
	*bar_x = x0 - 8, *bar_w = tw + 16;
	return i;
}

/* The pages */

enum {
	PAGE_X =
		16, /* where the Config pages open, in the menus' coordinates */
	PAGE_Y = 48,
	MIN_W = 424,
	TITLE_H = 30, /* the title strip, and room under it */
	SCROLL_BAR_W =
		8, /* the game's scroll bar, at a window's right edge (WINDOW_SCROLL) */
	ROW_H = 22,
	TRACK_W =
		150, /* a slider's, from 32 right of its row's controls' column */
	LIST_VALUE_X = 32 + TRACK_W + 12 +
		36, /* a list's value's words, from its row's controls' column: after Max */
	MAX_ROWS = 28,
	MAX_ITEMS = 64,
};

typedef struct Item {
	int row, opt; /* opt -1: a slider */
	int x, w, sprite;
} Item;

typedef struct Page {
	const char *
		name; /* its layout's, and its menu table entry's while it is open */
	const char *
		title; /* on its title strip, and its item in the Advanced list */
	const char *config_help;
	uint32_t modes; /* its entry's +0x28: the game modes it opens in (0x08 the lobby's, 0x01 the field's) and more */
	const Row *rows;
	int nrows;
	/* made at setup */
	Item items[MAX_ITEMS];
	int nitems, row_item[MAX_ROWS + 1], w, h,
		cx; /* cx: the controls' column */
	int spr_panel, spr_caption, spr_config, spr_line[MAX_ROWS];
	uint32_t layout, layout_size, handler, global, str_name, str_title,
		str_config_help, str_help[MAX_ROWS];
} Page;

static Page PAGES[] = {
	{ "menu    displayw", "Display",
	  "Window mode, resolution, the interface's size and shape, and the frame rate.",
	  0x1c0209u, DISPLAY_ROWS,
	  sizeof DISPLAY_ROWS / sizeof DISPLAY_ROWS[0] },
#if !defined(FFXI_ANDROID_VULKAN)
	{ "menu    graphicw", "Graphics",
	  "Overall quality, the renderer, anti-aliasing, filtering, upscaling, color and draw distance.",
	  0x1c0201u, GRAPHICS_ROWS,
	  sizeof GRAPHICS_ROWS / sizeof GRAPHICS_ROWS[0] },
	{ "menu    shadowsw", "Shadows",
	  "Sun, moon and lamp shadows: how dark, how soft, how detailed.",
	  0x1c0201u, SHADOWS_ROWS,
	  sizeof SHADOWS_ROWS / sizeof SHADOWS_ROWS[0] },
	{ "menu    lightinw", "Lighting",
	  "Lamps, night, bounce light, ambient occlusion and highlights.",
	  0x1c0201u, LIGHTING_ROWS,
	  sizeof LIGHTING_ROWS / sizeof LIGHTING_ROWS[0] },
	{ "menu    atmosphw", "Atmosphere",
	  "Fog, sun shafts, bloom and depth of field.", 0x1c0201u,
	  ATMOSPHERE_ROWS, sizeof ATMOSPHERE_ROWS / sizeof ATMOSPHERE_ROWS[0] },
	{ "menu    waterw  ", "Nature",
	  "Modern water, and grass that sways in wind.", 0x1c0201u, WATER_ROWS,
	  sizeof WATER_ROWS / sizeof WATER_ROWS[0] },
#endif
#ifdef __APPLE__
	{ "menu    interfaw", "Interface",
	  "Nameplates, items of the game's own menus shown or hidden, addons' size, and the Command key.",
	  0x1c0201u,
#else
	{ "menu    interfaw", "Interface",
	  "Nameplates, items of the game's own menus shown or hidden, and addons' size.",
	  0x1c0201u,
#endif
	  INTERFACE_ROWS, sizeof INTERFACE_ROWS / sizeof INTERFACE_ROWS[0] },
	{ "menu    gamepadw", "Gamepad",
	  "Which button does what: the game's gamepad settings.", 0x1c0209u,
	  GAMEPAD_ROWS, sizeof GAMEPAD_ROWS / sizeof GAMEPAD_ROWS[0] },
	/* last: there only with the addon host (g_npages) */
	{ "menu    addonw10", "Addons",
	  "Turn the installed addons (Ashita, Windower and xi) on and off.",
	  0x1c0201u, ADDON_ROWS, ADDON_VIS },
};
enum {
	NPAGES = sizeof PAGES / sizeof PAGES[0],
	PAGE_DISPLAY = 0, /* the one the lobby's Config window opens */
	PAGE_GAMEPAD = NPAGES - 2, /* the one the game's Gamepad buttons open */
	PAGE_ADDONS = NPAGES - 1,
};

/*
 * The menu table has no free entry, but some entries the game never finds: the
 * second of two with the same name (the game only finds the first), or one
 * whose menu is in no DAT and that nothing opens. The pages share one, renamed
 * for a page and pointed at its handler as it opens (open_page). Only one page
 * is open at a time. The Advanced list takes another.
 */
typedef struct Spare {
	uint32_t at;
	const char *was; /* its name (a duplicate's: after one of the same) */
	int dup;
} Spare;

enum {
	PAGES_ENTRY = FFXI_MODERN_MENUS_DISPLAY, /* tkdebug dbdelsel */
	ADVANCED_ENTRY = FFXI_MODERN_MENUS_CONF1WIN, /* the second conf1win */
};

static const Spare SPARES[] = {
	{ PAGES_ENTRY, "tkdebug dbdelsel", 0 },
	{ ADVANCED_ENTRY, "menu    conf1win", 1 },
};

static int
	g_npages; /* the pages there are: all but Addons without the addon host */
static int g_spr_track,
	g_spr_fill; /* a slider's hit area (nothing to see) and its fill */
/*
 * Addons' sprites: one per glyph (' ' + 1 to '~'), the kinds' words, "New", the
 * scroll bar's track and thumb (a 4-tall piece each, repeated down its length),
 * and the panel for each row count.
 */
static int g_spr_glyph[95], g_spr_kind[3], g_spr_new, g_spr_bar_track,
	g_spr_bar_thumb, g_addon_panel[ADDON_VIS + 1];
static uint32_t g_addon_layout[ADDON_VIS + 1], g_addon_size[ADDON_VIS + 1],
	g_addon_str[ADDON_VIS + 1];

/*
 * Config > Gamepad scrolls, like the Addons page, when it is taller than the
 * interface. It shows as many rows as fit, with a layout for each count from
 * SCROLL_MIN. Every row is an item that only holds the cursor. scroll_draw
 * draws each row's content every frame from the top row: a group's name, or a
 * row's bullet, words, box and value. The cursor skips the groups' names.
 */
enum {
	SCROLL_MIN = 6,
};
typedef struct Scroll {
	int vis, top, cursor,
		dir; /* rows shown (0: all, no scrolling), the first, the cursor's item last frame, its way */
	uint32_t bar; /* the window whose scroll bar is the game's */
	int panel[MAX_ROWS + 1];
	uint32_t layout[MAX_ROWS + 1], size[MAX_ROWS + 1], str[MAX_ROWS + 1];
	int spr_bullet, spr_box, spr_rule;
} Scroll;
static Scroll g_gp; /* Config > Gamepad's */
static int
	g_spr_blank; /* nothing to see: what a hidden item of the game's draws */
static int g_spr_listen,
	g_spr_listen_button; /* a stick or button row's box while it records: what to do */
/*
 * Config > Advanced: its item in the Config list, and its list's title tab
 * (where its bar is).
 */
static int g_spr_main, g_spr_adv_title, g_adv_tab_x, g_adv_tab_w;
enum {
	ADV_X = 384, /* the list's window, where and as wide as the Config list's */
	ADV_Y = 48,
	ADV_W = 112,
};

static int row_top(int r)
{
	return TITLE_H + r * ROW_H;
}

/*
 * A row's buttons: as wide as its longest word needs, at least the game's small
 * or middling width.
 */
static void layout_items(Page *p)
{
	p->nitems = 0, p->w = MIN_W, p->cx = 150;
	for (int r = 0; r < p->nrows; ++r)
		if (p->rows[r].kind != HEADER &&
		    32 + text_width(p->rows[r].label) + 24 > p->cx)
			p->cx = 32 + text_width(p->rows[r].label) + 24;
	for (int r = 0; r < p->nrows; ++r) {
		const Row *row = &p->rows[r];
		p->row_item[r] = p->nitems;
		if (row->kind == HEADER)
			continue;
		if (row->kind == SLIDER)
			p->items[p->nitems++] =
				(Item){ r, -1, p->cx + 32, TRACK_W, 0 };
		else if (row->kind == PICK) {
			p->items[p->nitems++] =
				(Item){ r, -1, p->cx + 32, TRACK_W, 0 };
			if (p->cx + 32 + TRACK_W + 16 > p->w)
				p->w = p->cx + 32 + TRACK_W + 16;
		} else if (row->kind == LIST) {
			const List *l = list_of(row->key);
			int widest = 0;
			for (int i = 0; l && i < l->n; ++i)
				widest = text_width(l->text[i]) > widest ?
						 text_width(l->text[i]) :
						 widest;
			p->items[p->nitems++] =
				(Item){ r, -1, p->cx + 32, TRACK_W, 0 };
			if (p->cx + LIST_VALUE_X + widest + 16 > p->w)
				p->w = p->cx + LIST_VALUE_X + widest + 16;
		} else {
			int n = options(row), w = n > 3 ? 52 : 64;
			for (int o = 0; o < n; ++o)
				if (text_width(row->opt[o]) + 20 > w)
					w = (text_width(row->opt[o]) + 21) & ~1;
			for (int o = 0; o < n; ++o)
				p->items[p->nitems++] =
					(Item){ r, o, p->cx + o * (w + 12), w,
						0 };
			if (p->cx + n * (w + 12) + 12 > p->w)
				p->w = p->cx + n * (w + 12) + 12;
		}
	}
	p->row_item[p->nrows] = p->nitems;
	p->h = TITLE_H + p->nrows * ROW_H + 8;
}

/*
 * A page's sprites. First its panel, like the Config pages': the theme's
 * background darkening downward, the title strip fading to red, a bullet per
 * row, the buttons' shadows, the sliders' tracks. Then each row's words
 * separately (a sprite holds at most 255 parts), a row's underline, a list's
 * values, then a button per item.
 */
static int panel_sprite(const Page *p, int nrows)
{
	int i = sprite_begin(), h = TITLE_H + nrows * ROW_H + 8;
	const uint32_t bg[4] = { WHITE, WHITE, 0x40404040u, 0x40404040u };
	part4(0, 0, p->w, h, p->w, h, 0, 0, bg, M_PANEL, NEWTEX);
	const uint32_t strip[4] = { 0x7f7f7f20u, 0x7f404010u, 0x7f7f7f20u,
				    0x7f404010u };
	/*
	 * A full Addons page may have the game's scroll bar down its right
	 * edge, title strip included (known only when the list turns out longer
	 * than the page, as it opens). The strip stops short of it, or it would
	 * show through the bar's track.
	 */
	int strip_w = p == &PAGES[PAGE_ADDONS] && nrows == ADDON_VIS ?
			      p->w - SCROLL_BAR_W :
			      p->w;
	part4(0, 4, strip_w, 20, 64, 8, 0, 0, strip, M_ITEM, GAUGE);
	words(8, 6, p->title, 0);
	const uint32_t rule[4] = { 0x7f7f7f10u, 0x7f404000u, 0x7f7f7f10u,
				   0x7f404000u };
	for (int r = 0; r < nrows; ++r) {
		int y = row_top(r);
		if (p->rows[r].kind == HEADER) {
			/*
			 * A group's name, over a strip that fades out like the
			 * title's.
			 */
			part4(8, y + 2, p->w - 8, y + 16, 64, 8, 0, 0, rule,
			      M_ITEM, GAUGE);
			continue;
		}
		part(20, y + 4, 28, y + 12, 8, 8, 0, 8, WHITE, M_GAUGE, GAUGE);
		int tx = p->cx + 32;
		if (p->rows[r].kind == SLIDER || p->rows[r].kind == LIST) {
			part(tx - 8, y, tx, y + 16, 4, 8, 0, 8, WHITE, M_GAUGE,
			     GAUGE);
			part(tx + TRACK_W, y, tx + TRACK_W + 8, y + 16, 4, 8, 4,
			     8, WHITE, M_GAUGE, GAUGE);
			part(tx, y, tx + TRACK_W, y + 16, 64, 8, 0, 0, SHADOW,
			     M_ITEM, GAUGE);
		} else if (p->rows[r].kind == PICK) {
			/*
			 * A box with an arrow at each end. page_draw draws the
			 * value in it.
			 */
			part(tx, y, tx + TRACK_W, y + 16, 64, 8, 0, 0, SHADOW,
			     M_ITEM, GAUGE);
			words(tx + 4, y + 2, "<", 0);
			words(tx + TRACK_W - 4 - text_width(">"), y + 2, ">",
			      0);
		}
	}
	for (int k = 0; k < p->row_item[nrows]; ++k)
		if (p->items[k].opt >= 0)
			pill(p->items[k].x + 2, row_top(p->items[k].row) + 2,
			     p->items[k].w, PILL_SHADOW, M_PANEL);
	return i;
}

/*
 * A scrolling page's panel for nrows rows: its background and title. The rows
 * are drawn each frame.
 */
static int scroll_panel_sprite(const Page *p, int nrows)
{
	int i = sprite_begin(), h = TITLE_H + nrows * ROW_H + 8;
	const uint32_t bg[4] = { WHITE, WHITE, 0x40404040u, 0x40404040u };
	part4(0, 0, p->w, h, p->w, h, 0, 0, bg, M_PANEL, NEWTEX);
	const uint32_t strip[4] = { 0x7f7f7f20u, 0x7f404010u, 0x7f7f7f20u,
				    0x7f404010u };
	part4(0, 4, p->w - SCROLL_BAR_W, 20, 64, 8, 0, 0, strip, M_ITEM,
	      GAUGE); /* short of the scroll bar */
	words(8, 6, p->title, 0);
	return i;
}

static void page_sprites(Page *p)
{
	p->spr_panel = panel_sprite(p, p->nrows);
	p->spr_caption = S.sprites;
	for (int r = 0; r < p->nrows; ++r) {
		sprite_begin();
		if (p->rows[r].kind == HEADER) {
			words_in(12, 2, p->rows[r].label, HEADER_COL);
			continue;
		}
		words(32, 2, p->rows[r].label, 0);
		if (p->rows[r].kind == SLIDER || p->rows[r].kind == LIST)
			words(p->cx, 2, "Min", 0),
				words(p->cx + 32 + TRACK_W + 12, 2, "Max", 0);
	}
	for (int r = 0; r < p->nrows; ++r) {
		p->spr_line[r] = -1;
		if (p->rows[r].kind != SLIDER && p->rows[r].kind != LIST &&
		    p->rows[r].kind != PICK && p->rows[r].kind != HEADER)
			p->spr_line[r] =
				underline_sprite(p->items[p->row_item[r]].w);
	}
	for (int i = 0; i < p->nitems; ++i)
		if (p->items[i].opt >= 0)
			p->items[i].sprite = button_sprite(
				p->rows[p->items[i].row].opt[p->items[i].opt],
				p->items[i].w);
		else
			p->items[i].sprite = g_spr_track;
	p->spr_config = button_sprite(p->title, 88);
}

/*
 * A list's values, each drawn after the slider's Max by PAGE_MARK at the item's
 * x + 0x25, y + 4 (the item is the track, 32 right of the controls' column).
 */
static void list_sprites(List *l)
{
	for (int i = 0; i < l->n; ++i) {
		l->spr[i] = sprite_begin();
		if (l == &g_pad ||
		    l == &g_pmap_axis) /* a PICK row's: centred in its box */
			words((TRACK_W - text_width(l->text[i])) / 2 - 0x25,
			      2 - 4, l->text[i], 0);
		else
			words(LIST_VALUE_X - 32 - 0x25, 2 - 4, l->text[i], 0);
	}
}

#ifdef FFXI_WII
static int build_sheet(void)
{
	sheet_start();
#else
static int build_sheet(void)
{
	S.n = 0, S.sprites = 0, S.overflow = 0;
#endif
	put(SHEET_NAME, 16);
	put("\x06", 1);
	put(NEWTEX, 16), put(GAUGE, 16), put(BUTTONTO, 16), put(FONT, 16),
		put(HFR1, 16), put(MENU2FON, 16);
	size_t count = S.n;
	put("\0\0", 2);
	g_spr_track = sprite_begin();
	part(0, 0, TRACK_W, 16, 64, 8, 0, 0, 0x7f7f7f00u, M_ITEM, GAUGE);
	g_spr_fill = sprite_begin();
	part(0, 2, TRACK_W, 14, 64, 6, 0, 1, 0x60607f7fu, M_GAUGE, GAUGE);
	g_spr_blank = sprite_begin();
	part(0, 0, 1, 1, 1, 1, 0, 0, 0x7f7f7f00u, M_ITEM, GAUGE);
	for (int k = 0; k < NPAGES; ++k) {
		layout_items(&PAGES[k]);
		page_sprites(&PAGES[k]);
	}
	const Page *ap = &PAGES[PAGE_ADDONS];
	for (int k = 1; k < ADDON_VIS; ++k)
		g_addon_panel[k] = panel_sprite(ap, k);
	g_addon_panel[ADDON_VIS] = ap->spr_panel;
	{
		const Page *gp = &PAGES[PAGE_GAMEPAD];
		for (int v = SCROLL_MIN; v < gp->nrows; ++v)
			g_gp.panel[v] = scroll_panel_sprite(gp, v);
		g_gp.spr_bullet = sprite_begin();
		part(20, 4, 28, 12, 8, 8, 0, 8, WHITE, M_GAUGE, GAUGE);
		g_gp.spr_box =
			sprite_begin(); /* as panel_sprite's PICK box, at its row's controls */
		part(0, 0, TRACK_W, 16, 64, 8, 0, 0, SHADOW, M_ITEM, GAUGE);
		words(4, 2, "<", 0);
		words(TRACK_W - 4 - text_width(">"), 2, ">", 0);
		g_gp.spr_rule = sprite_begin();
		const uint32_t rule[4] = { 0x7f7f7f10u, 0x7f404000u,
					   0x7f7f7f10u, 0x7f404000u };
		part4(8, 2, gp->w - 8, 16, 64, 8, 0, 0, rule, M_ITEM, GAUGE);
	}
	for (int c = 0; c < 95; ++c) {
		char one[2] = { (char)(' ' + 1 + c), 0 };
		g_spr_glyph[c] = sprite_begin();
		words(0, 0, one, 0);
	}
	static const char *const KINDS[3] = { "xi", "Ashita", "Windower" };
	for (int k = 0; k < 3; ++k) {
		g_spr_kind[k] = sprite_begin();
		words_in(0, 0, KINDS[k], 0x5a5a5a7fu);
	}
	g_spr_new = sprite_begin();
	words_in(0, 0, "New", 0x7f6c207fu);
	g_spr_bar_track = sprite_begin();
	part(0, 0, 6, 4, 64, 8, 0, 0, 0x7f7f7f20u, M_ITEM, GAUGE);
	g_spr_bar_thumb = sprite_begin();
	part(0, 0, 6, 4, 64, 6, 0, 1, 0x60607f7fu, M_GAUGE, GAUGE);
	list_sprites(&g_res);
	list_sprites(&g_scale);
	list_sprites(&g_pad);
	list_sprites(&g_pmap_axis);
	g_spr_listen =
		sprite_begin(); /* as a PICK row's value, centred in its box */
	words((TRACK_W - text_width("Push the stick...")) / 2 - 0x25, 2 - 4,
	      "Push the stick...", 0);
	g_spr_listen_button = sprite_begin();
	words((TRACK_W - text_width("Press a button...")) / 2 - 0x25, 2 - 4,
	      "Press a button...", 0);
	g_spr_main = button_sprite("Advanced", 88);
	g_spr_adv_title =
#ifdef FFXI_WII
		title_sprite("Advanced", ADV_W, &g_adv_tab_x, &g_adv_tab_w);
	if (!S.overflow) {
		S.p[count] = (uint8_t)S.sprites;
		S.p[count + 1] = (uint8_t)(S.sprites >> 8);
	}
#else
		title_sprite("Advanced", ADV_W, &g_adv_tab_x, &g_adv_tab_w);
	S.p[count] = (uint8_t)S.sprites,
	S.p[count + 1] = (uint8_t)(S.sprites >> 8);
#endif
	return !S.overflow;
}

/*
 * The row of items dir rows (1 down, -1 up) from row r among the first rows.
 * Wraps past the ends and skips the groups' names.
 */
static int item_row(const Page *p, int r, int dir, int rows)
{
	for (int k = 0; k < rows; ++k) {
		r = (r + dir + rows) % rows;
		if (p->row_item[r + 1] > p->row_item[r])
			break;
	}
	return r;
}

/* The item of row r nearest x across. */
static int nearest(const Page *p, int r, int x)
{
	int best = p->row_item[r];
	for (int i = p->row_item[r]; i < p->row_item[r + 1]; ++i)
		if (abs(p->items[i].x - x) < abs(p->items[best].x - x))
			best = i;
	return best;
}

/*
 * A page's layout for its first nrows rows, under that panel and name. The
 * panel holds the cursor. Each option is a button and each range a slider. Up
 * and down go to the nearest item in the next row, left and right along the
 * row. Each row's words are a part that takes no cursor (like the Config list's
 * title tab). With scroll, up from the top row and down from the bottom one
 * stay put (page_input scrolls).
 */
static uint8_t *page_layout_rows(const Page *p, int rows, int panel,
				 const char *name, int scroll, size_t *out_size)
{
	const Ref window[2] = { { 0, panel, SHEET_NAME },
				{ 6, 0, "anc     anc_s   " } };
	static const uint8_t NONE[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	int nitems = p->row_item[rows], n = nitems + rows;
	uint8_t *dst = calloc(1, 0x20 + 96 + (size_t)n * 64);
	if (!dst)
		return NULL;
	memcpy(dst, name, 16);
	dst[0x10] = 1, dst[0x11] = (uint8_t)n;
	size_t to = 0x20;
	to += block(dst + to, PAGE_X, PAGE_Y, p->w, TITLE_H + rows * ROW_H + 8,
		    -1, NULL, window, 2, "-1", "-1", 0);
	for (int i = 0; i < nitems; ++i) {
		const Item *it = &p->items[i];
		int r = it->row, first = p->row_item[r],
		    across = p->row_item[r + 1] - first, k = i - first;
		uint8_t links[6] = {
			(uint8_t)((i + nitems - 1) % nitems + 1),
			(uint8_t)((i + 1) % nitems + 1),
			(uint8_t)(scroll && r == 0 ?
					  i + 1 :
					  nearest(p, item_row(p, r, -1, rows),
						  it->x) +
						  1),
			(uint8_t)(scroll && r == rows - 1 ?
					  i + 1 :
					  nearest(p, item_row(p, r, 1, rows),
						  it->x) +
						  1),
			(uint8_t)(first + (k + 1) % across + 1),
			(uint8_t)(first + (k + across - 1) % across + 1)
		};
		Ref ref = { 0, it->sprite, SHEET_NAME };
		to += block(dst + to, it->x, row_top(r), it->w, 16, i + 1,
			    links, &ref, 1, "-1", "-1", 0);
	}
	for (int r = 0; r < rows; ++r) {
		Ref ref = { 0, p->spr_caption + r, SHEET_NAME };
		to += block(dst + to, 0, row_top(r), 16, 16, nitems + 1 + r,
			    NONE, &ref, 1, "-1", "-1", 0);
	}
	*out_size = to;
	return dst;
}

static uint8_t *page_layout(const Page *p, size_t *out_size)
{
	return page_layout_rows(p, p->nrows, p->spr_panel, p->name, 0,
				out_size);
}

/*
 * A scrolling page's layout for vis rows: one item per row at its controls,
 * none of them drawn (scroll_draw draws them). Up from the top row and down
 * from the bottom one stay put (page_input scrolls).
 */
static uint8_t *scroll_layout(const Page *p, int vis, int panel,
			      const char *name, size_t *out_size)
{
	const Ref window[2] = { { 0, panel, SHEET_NAME },
				{ 6, 0, "anc     anc_s   " } };
	uint8_t *dst = calloc(1, 0x20 + 96 + (size_t)vis * 64);
	if (!dst)
		return NULL;
	memcpy(dst, name, 16);
	dst[0x10] = 1, dst[0x11] = (uint8_t)vis;
	size_t to = 0x20;
	to += block(dst + to, PAGE_X, PAGE_Y, p->w, TITLE_H + vis * ROW_H + 8,
		    -1, NULL, window, 2, "-1", "-1", 0);
	for (int i = 0; i < vis; ++i) {
		uint8_t self = (uint8_t)(i + 1);
		const uint8_t links[6] = { (uint8_t)((i + vis - 1) % vis + 1),
					   (uint8_t)((i + 1) % vis + 1),
					   i == 0 ? self : (uint8_t)i,
					   i == vis - 1 ? self :
							  (uint8_t)(i + 2),
					   self,
					   self };
		Ref ref = { 0, g_spr_track, SHEET_NAME };
		to += block(dst + to, p->cx + 32, row_top(i), TRACK_W, 16,
			    i + 1, links, &ref, 1, "-1", "-1", 0);
	}
	*out_size = to;
	return dst;
}

/*
 * The Config list with Advanced after its last item. Every block stays as it
 * is, the window grows taller, ours is linked between the last item and the
 * first, and the title tab is renumbered after it.
 */
static uint8_t *config_layout(size_t *out_size)
{
	size_t size;
	uint8_t *src = dat_layout(CONFIG_NAME, &size);
	if (!src)
		return NULL;
	int count = src[0x11];
	uint8_t *dst = calloc(1, size + 128 * CONFIG_OURS);
	size_t at = 0x20, to = 0x20;
	memcpy(dst, src, 0x20);
	int last = 0, lastx = 0, lasty = -1, lastw = 0, lasth = 0, ok = 1;
	for (int b = -1; b < count; ++b) {
		size_t n = at + 0x20 <= size ? (size_t)r16(src + at) : 0;
		if (n < 0x20 || at + n > size) {
			ok = 0;
			break;
		}
		if (b >= 0 && src[at + 0x15] == 0xFF) {
			/* The title tab: ours goes in before it. */
			for (int k = 0; k < CONFIG_OURS; ++k) {
				int id = last + 1 + k, up = id - 1,
				    down = k + 1 < CONFIG_OURS ? id + 1 : 1;
				uint8_t links[6] = { (uint8_t)up, (uint8_t)down,
						     (uint8_t)up, (uint8_t)down,
						     (uint8_t)id, (uint8_t)id };
				Ref ref = { 0, g_spr_main, SHEET_NAME };
				to += block(dst + to, lastx,
					    lasty + lasth * (k + 1), lastw,
					    lasth, id, links, &ref, 1, "-1",
					    "-1", 0);
			}
			memcpy(dst + to, src + at, n);
			w16(dst + to + 0x12, last + CONFIG_OURS + 1);
		} else {
			memcpy(dst + to, src + at, n);
			if (b < 0) {
				/*
				 * The window: taller, its frame one button well
				 * more ("comwin" sprite k has k + 1).
				 */
				w16(dst + to + 0xc,
				    r16(dst + to + 0xc) + 16 * CONFIG_OURS);
				if (dst[to + 0x14] >= 1 &&
				    !memcmp(dst + to + 0x24, "menu    comwin  ",
					    16))
					w16(dst + to + 0x22,
					    r16(dst + to + 0x22) + CONFIG_OURS);
			} else if (r16(src + at + 4) > lasty)
				last = r16(src + at + 0x12),
				lastx = r16(src + at + 2),
				lasty = r16(src + at + 4),
				lastw = r16(src + at + 0xa),
				lasth = r16(src + at + 0xc);
		}
		to += n;
		at += n;
	}
	free(src);
	if (!ok || last != CONFIG_ITEMS) {
		free(dst);
		return NULL;
	}
	dst[0x11] = (uint8_t)(count + CONFIG_OURS);
	/* The last item leads down to ours, the first up to it. */
	at = 0x20 + (size_t)r16(dst + 0x20);
	for (int b = 0; b < count + CONFIG_OURS;
	     ++b, at += (size_t)r16(dst + at)) {
		int id = r16(dst + at + 0x12);
		if (id == last)
			dst[at + 0x16] = dst[at + 0x18] = (uint8_t)(last + 1);
		if (id == 1)
			dst[at + 0x15] = dst[at + 0x17] =
				(uint8_t)(last + CONFIG_OURS);
	}
	*out_size = to;
	return dst;
}

static const char ADV_NAME[] = "menu    advancew";

/*
 * Advanced's list, drawn like the Config list in the same place: its frame with
 * a well per button, a button per page, its title tab.
 */
static uint8_t *adv_layout(size_t *out_size)
{
	static const uint8_t NONE[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	int n = g_npages;
	const Ref window[2] = { { 0, n - 1, "menu    comwin  " },
				{ 6, 0, "anc     anc_s   " } };
	uint8_t *dst = calloc(1, 0x20 + 96 + (size_t)(n + 1) * 64);
	if (!dst)
		return NULL;
	memcpy(dst, ADV_NAME, 16);
	dst[0x10] = 1, dst[0x11] = (uint8_t)(n + 1);
	size_t to = 0x20;
	to += block(dst + to, ADV_X, ADV_Y, ADV_W, 6 + 16 * n + 4, -1, NULL,
		    window, 2, "-1", "-1", 1);
	for (int k = 0; k < n; ++k) {
		uint8_t up = (uint8_t)((k + n - 1) % n + 1),
			down = (uint8_t)((k + 1) % n + 1),
			id = (uint8_t)(k + 1);
		const uint8_t links[6] = { up, down, up, down, id, id };
		Ref ref = { 0, PAGES[k].spr_config, SHEET_NAME };
		to += block(dst + to, 16, 6 + 16 * k, 88, 16, k + 1, links,
			    &ref, 1, "-1", "-1", 0);
	}
	Ref tab = { 0, g_spr_adv_title, SHEET_NAME };
	size_t at = to;
	to += block(dst + to, 0, 0, g_adv_tab_w, 11, n + 1, NONE, &tab, 1, "-1",
		    "-1", 0);
	w16(dst + at + 0xe, g_adv_tab_x), w16(dst + at + 0x10, -3);
	*out_size = to;
	return dst;
}

/* The handlers */

static uint32_t g_config_slots[VTBL_SLOTS]; /* the Config list's own */
static uint32_t g_adv_guest, g_adv_str, g_adv_help,
	g_adv_title; /* Config > Advanced's list: its layout, name, item's help, title */
static void lobby_input(Guest *g);
static void lobby_setup(void);
static uint32_t g_scratch; /* guest memory for a name and a cursor */
static uint32_t g_sheet_guest, g_config_guest,
	g_config_size; /* the game keeps pointers into these */

static uint32_t window_of(uint32_t handler)
{
	return rd32(handler + 8);
}

static uint32_t find_sheet(void)
{
	memcpy(GUEST_PTR(g_scratch + 16), SHEET_NAME, 16);
	return guest_thiscall(SHEET_FIND, SHEETS, 1,
			      (uint32_t[]){ g_scratch + 16 });
}

static int g_nsprites; /* our sheet's */

/* One of our sprites, as the game holds it. */
static uint32_t sprite(int i)
{
	uint32_t sheet = find_sheet(), list = sheet ? rd32(sheet) : 0;
	return list && i >= 0 && i < g_nsprites ?
		       rd32(list + 4u * (uint32_t)i) :
		       0;
}

/*
 * Shows item's help in the game's help line while the cursor is on it. The game
 * reads it as the cursor moves. If the cursor is already there (a page just
 * opened), the line is rebuilt now.
 */
static void help(uint32_t window, int item, uint32_t str)
{
	uint32_t part = window ?
				guest_thiscall(WINDOW_PART, window, 1,
					       (uint32_t[]){ (uint32_t)item }) :
				0;
	if (part && rd32(part + 0x4c) != str) {
		wr8(part + 0x4a, 1);
		wr32(part + 0x4c, str);
		if (g_help_ok && (int16_t)rd16(window + 0x4c) == item)
			guest_thiscall(WINDOW_HELP, window, 0, NULL);
	}
}

static Page *page_of(uint32_t handler)
{
	for (int k = 0; k < NPAGES; ++k)
		if (PAGES[k].handler == handler)
			return &PAGES[k];
	return NULL;
}

/* Config > Addons */

/*
 * Rereads the folders and resets the list to its start. Returns the name of the
 * layout with as many rows as needed, to open it by.
 */
static uint32_t addons_open(void)
{
	Page *p = &PAGES[PAGE_ADDONS];
	g_addon_n = g_addons->scan();
	int rows = g_addon_n < 1	 ? 1 :
		   g_addon_n > ADDON_VIS ? ADDON_VIS :
					   g_addon_n;
	g_addon_top = 0, g_addon_cursor = 0, g_addon_bar = 0;
	p->nrows = rows, p->nitems = p->row_item[rows],
	p->h = TITLE_H + rows * ROW_H + 8;
	return g_addon_str[rows];
}

/*
 * Config > Gamepad as tall as the interface allows, above the help line at its
 * foot. All of it if it fits, else the layout of the rows that do, from the
 * top.
 */
static uint32_t scroll_open(Page *p)
{
	int room = (g_menu_h > 0 ? g_menu_h : 540) - PAGE_Y - TITLE_H - 8 - 72,
	    vis = room / ROW_H;
	g_gp.top = 0, g_gp.cursor = 0, g_gp.dir = 1, g_gp.bar = 0;
	g_gp.vis = vis >= p->nrows ? 0 : vis < SCROLL_MIN ? SCROLL_MIN : vis;
	return g_gp.vis ? g_gp.str[g_gp.vis] : p->str_name;
}

/*
 * Opens page k over what is open. The pages' menu table entry is renamed for it
 * (for Addons and Gamepad, the layout that fits), pointed at its handler, then
 * opened by that name.
 */
static void open_page(int k)
{
	Page *p = &PAGES[k];
	uint32_t name = k == PAGE_ADDONS  ? addons_open() :
			k == PAGE_GAMEPAD ? scroll_open(p) :
					    p->str_name;
	uint8_t *e = GUEST_PTR(PAGES_ENTRY);
	memcpy(e, GUEST_PTR(name), 16);
	memset(e + 16, 0, 16);
	wr32(PAGES_ENTRY + 0x20, p->global);
	wr32(PAGES_ENTRY + 0x24, 0x20000u);
	wr32(PAGES_ENTRY + 0x28, p->modes);
	guest_thiscall(MENU_OPEN, MGR, 3, (uint32_t[]){ name, 1, 0 });
}

static void draw_at(uint32_t list, int spr, int x, int y)
{
	uint32_t s = list && spr >= 0 && spr < g_nsprites ?
			     rd32(list + 4u * (uint32_t)spr) :
			     0;
	if (s)
		guest_thiscall(SPRITE_DRAW, s, 5,
			       (uint32_t[]){ (uint32_t)x, (uint32_t)y,
					     0x80808080u, 0, 0 });
}

/*
 * Draws s a glyph at a time from x, no wider than w (cut short with "..").
 * Returns its width.
 */
static int draw_text(uint32_t list, const char *s, int x, int y, int w)
{
	char buf[80];
	SDL_strlcpy(buf, s, sizeof buf);
	if (text_width(buf) > w) {
		size_t n = strlen(buf);
		while (n &&
		       (buf[n] = 0, text_width(buf) + text_width("..") > w))
			buf[--n] = 0;
		SDL_strlcat(buf, "..", sizeof buf);
	}
	int at = x;
	for (const char *c = buf; *c; ++c) {
		const Glyph *gl = glyph(*c);
		if (gl && *c > ' ' && *c < 127)
			draw_at(list, g_spr_glyph[*c - ' ' - 1], at, y);
		at += gl ? gl->w - 1 : 4; /* as words() */
	}
	return at - x;
}

/*
 * Each frame: each row's addon name and kind (and New). When the list is longer
 * than the page, its place in the title strip and on a scroll bar (the game's,
 * else one drawn here).
 */
static void addons_draw(const Page *p, uint32_t window)
{
	uint32_t sheet = find_sheet(), list = sheet ? rd32(sheet) : 0;
	if (!list || !window)
		return;
	/* Item 1 follows the window; exclude its cursor and press offsets so the whole overlay stays put. */
	guest_thiscall(WINDOW_RECT, window, 4,
		       (uint32_t[]){ g_scratch + 48, 1, 0, 0 });
	int ox = (int16_t)rd16(g_scratch + 48) - p->items[0].x,
	    oy = (int16_t)rd16(g_scratch + 50) - row_top(0);
	for (int r = 0; r < p->nrows; ++r) {
		int i = g_addon_top + r, y = oy + row_top(r) + 2;
		if (i >= g_addon_n) {
			if (!g_addon_n)
				draw_text(list, "No addons installed", ox + 32,
					  y, p->cx + 200);
			continue;
		}
		draw_text(list, g_addons->name(i), ox + 32, y, p->cx - 32 - 8);
		const Item *last = &p->items[p->row_item[r + 1] - 1];
		const char *kind = g_addons->kind(i);
		int k = !strcmp(kind, "Ashita")	  ? 1 :
			!strcmp(kind, "Windower") ? 2 :
						    0,
		    kx = ox + last->x + last->w + 12;
		draw_at(list, g_spr_kind[k], kx, y);
		if (g_addons->is_new(i))
			draw_at(list, g_spr_new,
				kx + text_width("Windower") + 8, y);
	}
	if (g_addon_n > p->nrows) {
		char where[32];
		SDL_snprintf(where, sizeof where, "%d-%d of %d",
			     g_addon_top + 1, g_addon_top + p->nrows,
			     g_addon_n);
		draw_text(list, where, ox + p->w - 14 - text_width(where),
			  oy + 6, 200);
		/*
		 * The game's scroll bar, like its Effects page's. Set up once
		 * per window and kept at the list's place.
		 */
		if (g_scroll_ok && g_addon_bar != window) {
			guest_thiscall(WINDOW_SCROLL, window, 2,
				       (uint32_t[]){ (uint32_t)g_addon_n,
						     (uint32_t)p->nrows });
			g_addon_bar = rd32(window + 0x88) ? window : 0;
		}
		uint32_t bar = g_addon_bar == window ? rd32(window + 0x88) : 0;
		if (bar)
			wr32(bar + 0x14, (uint32_t)g_addon_top);
		else {
			int x = ox + p->w - 12, top = oy + TITLE_H,
			    h = p->nrows * ROW_H - 6;
			int th = h * p->nrows / g_addon_n,
			    max = g_addon_n - p->nrows;
			th = th < 8 ? 8 : th;
			int ty = top + (h - th) * g_addon_top / max;
			for (int y = top; y < top + h; y += 4)
				draw_at(list,
					y >= ty && y < ty + th ?
						g_spr_bar_thumb :
						g_spr_bar_track,
					x, y);
		}
	}
	g_addon_cursor = (int16_t)rd16(window + 0x4c);
}

/*
 * Up on the top row or down on the bottom one (the cursor stays, as their links
 * say): the list moves a row under it, or wraps to the other end with the
 * cursor.
 */
static void addons_scroll(const Page *p, uint32_t window, int id, int ev)
{
	if (!window || (int16_t)rd16(window + 0x4c) != id ||
	    g_addon_cursor != id)
		return; /* the cursor moved: not at an edge */
	int r = p->items[id - 1].row, rows = p->nrows,
	    max = g_addon_n > rows ? g_addon_n - rows : 0, to;
	if (ev == EV_UP && r == 0) {
		if (g_addon_top > 0) {
			g_addon_top--;
			return;
		}
		g_addon_top = max, to = rows - 1;
	} else if (ev == EV_DOWN && r == rows - 1) {
		if (g_addon_top < max) {
			g_addon_top++;
			return;
		}
		g_addon_top = 0, to = 0;
	} else
		return;
	int item = p->row_item[to] + (id - 1 - p->row_item[r]) + 1;
	if (item != id)
		guest_thiscall(WINDOW_CURSOR, window, 2,
			       (uint32_t[]){ (uint32_t)item, 1 });
	g_addon_cursor = item;
}

/*
 * A wheel step, like the game's Effects page. The list moves a row (not past
 * either end) and the cursor a row the other way, so it stays on its addon
 * until that addon leaves the page.
 */
static void addons_wheel(const Page *p, uint32_t window, int ev)
{
	int max = g_addon_n > p->nrows ? g_addon_n - p->nrows : 0,
	    step = ev == EV_WHEEL_DOWN ? 1 : -1;
	if (!window || g_addon_top + step < 0 || g_addon_top + step > max)
		return;
	g_addon_top += step;
	int id = (int16_t)rd16(window + 0x4c);
	if (id < 1 || id > p->nitems)
		return;
	int r = p->items[id - 1].row, to = r - step < 0		? 0 :
					   r - step >= p->nrows ? p->nrows - 1 :
								  r - step;
	int item = p->row_item[to] + (id - 1 - p->row_item[r]) + 1;
	if (item != id)
		guest_thiscall(WINDOW_CURSOR, window, 2,
			       (uint32_t[]){ (uint32_t)item, 1 });
	g_addon_cursor = item;
}

/*
 * Gamepad's Sticks: guest strings made at setup for the help line. The
 * controller's name, what to push while recording, and why nothing was
 * recorded.
 */
static uint32_t g_pmap_help, g_pmap_prompt[PADMAP_NCTL], g_pmap_none,
	g_pmap_missed, g_pad_prompt;
static int g_pmap_missed_ctl =
	-1; /* the row whose recording was cancelled: a stick's control, or PAD_ROW + its function */
static int g_pad_listen =
	-1; /* the game function whose button is being recorded, or -1 */
static int g_pmap_nopad_ctl =
	-1; /* the row selected to record with no controller connected (rec_key) */
enum {
	PAD_ROW = 1000,
};

/*
 * A row's recording key: a stick's control, PAD_ROW + function for a button
 * row, -1 for others.
 */
static int rec_key(const Row *row)
{
	int c = pmap_ctl(row->key);
	if (c >= 0)
		return c;
	return !strncmp(row->key, "@pad", 4) && row->key[4] >= '0' &&
			       row->key[4] <= '9' ?
		       PAD_ROW + atoi(row->key + 4) :
		       -1;
}

/*
 * An SDL gamepad button (padmap_button: SDL_GAMEPAD_BUTTON_COUNT and + 1 are
 * the triggers) as the game's map codes it (PAD_BUTTONS), or -1.
 */
static int pad_code(int b)
{
	switch (b) {
	case SDL_GAMEPAD_BUTTON_SOUTH:
		return 3;
	case SDL_GAMEPAD_BUTTON_EAST:
		return 0;
	case SDL_GAMEPAD_BUTTON_WEST:
		return 1;
	case SDL_GAMEPAD_BUTTON_NORTH:
		return 2;
	case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:
		return 8;
	case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:
		return 11;
	case SDL_GAMEPAD_BUTTON_LEFT_STICK:
		return 10;
	case SDL_GAMEPAD_BUTTON_RIGHT_STICK:
		return 13;
	case SDL_GAMEPAD_BUTTON_START:
		return 14;
	case SDL_GAMEPAD_BUTTON_BACK:
		return 15;
	case SDL_GAMEPAD_BUTTON_DPAD_UP:
		return 6;
	case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
		return 7;
	case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
		return 5;
	case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
		return 4;
	case SDL_GAMEPAD_BUTTON_COUNT:
		return 9;
	case SDL_GAMEPAD_BUTTON_COUNT + 1:
		return 12;
	default:
		return -1;
	}
}

/* The row recording now, as rec_key gives it, or -1. */
static int rec_now(void)
{
	int c = padmap_listening();
	return c < 0 ? -1 :
	       c == PADMAP_BUTTONS ?
		       (g_pad_listen >= 0 ? PAD_ROW + g_pad_listen : -1) :
		       c;
}
enum {
	PMAP_HELP_N = 200,
};

/* A scrolling page (Config > Gamepad) */

static uint32_t row_help(const Page *p, int r, int listening);

/* Moves the cursor to row r (not a group's name), scrolling to show it. */
static void scroll_to(const Page *p, uint32_t window, int r)
{
	Scroll *v = &g_gp;
	(void)p;
	if (r < v->top)
		v->top = r;
	if (r >= v->top + v->vis)
		v->top = r - v->vis + 1;
	int item = r - v->top + 1;
	if ((int16_t)rd16(window + 0x4c) != item)
		guest_thiscall(WINDOW_CURSOR, window, 2,
			       (uint32_t[]){ (uint32_t)item, 1 });
	v->cursor = item;
}

/*
 * Each frame: draws the rows from the top in the page's places (a group's name
 * over its rule, or a row's bullet, words, box and value), their help, and the
 * list's place (the title strip, a scroll bar).
 */
static void scroll_draw(Page *p, uint32_t self, uint32_t window, int listening)
{
	Scroll *v = &g_gp;
	uint32_t sheet = find_sheet(), list = sheet ? rd32(sheet) : 0;
	if (!list || !window)
		return;
	/*
	 * The cursor is on a group's name: move past it, the way it was going.
	 */
	int id = (int16_t)rd16(window + 0x4c);
	if (id >= 1 && id <= v->vis &&
	    p->rows[v->top + id - 1].kind == HEADER) {
		int r = v->top + id - 1;
		do
			r = (r + v->dir + p->nrows) % p->nrows;
		while (p->rows[r].kind == HEADER);
		scroll_to(p, window, r);
	}
	/*
	 * Item 1's place, without the cursor's and a press's offsets, is the
	 * rows' origin.
	 */
	guest_thiscall(WINDOW_RECT, window, 4,
		       (uint32_t[]){ g_scratch + 48, 1, 0, 0 });
	int ox = (int16_t)rd16(g_scratch + 48) - (p->cx + 32),
	    oy = (int16_t)rd16(g_scratch + 50) - row_top(0);
	for (int k = 0; k < v->vis; ++k) {
		int r = v->top + k, y = oy + row_top(k);
		const Row *row = &p->rows[r];
		if (row->kind == HEADER) {
			draw_at(list, v->spr_rule, ox, y);
			draw_at(list, p->spr_caption + r, ox, y);
			continue;
		}
		draw_at(list, v->spr_bullet, ox, y);
		draw_at(list, p->spr_caption + r, ox, y);
		draw_at(list, v->spr_box, ox + p->cx + 32, y);
		const List *l = list_of(row->key);
		int c = rec_key(row);
		uint32_t value =
			!l || !l->n ?
				0 :
				sprite(c >= 0 && c == listening ?
					       (c >= PAD_ROW ?
							g_spr_listen_button :
							g_spr_listen) :
					       l->spr[(int)get(row)]);
		if (value) {
			wr32(self + 0x14, value);
			guest_thiscall(PAGE_MARK, self, 3,
				       (uint32_t[]){ 0, (uint32_t)k + 1,
						     (uint32_t)k + 1 });
		}
		help(window, k + 1, row_help(p, r, listening));
	}
	char where[32];
	SDL_snprintf(where, sizeof where, "%d-%d of %d", v->top + 1,
		     v->top + v->vis, p->nrows);
	draw_text(list, where, ox + p->w - 14 - text_width(where), oy + 6, 200);
	if (g_scroll_ok && v->bar != window) {
		guest_thiscall(WINDOW_SCROLL, window, 2,
			       (uint32_t[]){ (uint32_t)p->nrows,
					     (uint32_t)v->vis });
		v->bar = rd32(window + 0x88) ? window : 0;
	}
	uint32_t bar = v->bar == window ? rd32(window + 0x88) : 0;
	if (bar)
		wr32(bar + 0x14, (uint32_t)v->top);
	else {
		int x = ox + p->w - 12, top = oy + TITLE_H,
		    h = v->vis * ROW_H - 6, max = p->nrows - v->vis;
		int th = h * v->vis / p->nrows;
		th = th < 8 ? 8 : th;
		int ty = top + (h - th) * v->top / (max > 0 ? max : 1);
		for (int yy = top; yy < top + h; yy += 4)
			draw_at(list,
				yy >= ty && yy < ty + th ? g_spr_bar_thumb :
							   g_spr_bar_track,
				x, yy);
	}
	v->cursor = (int16_t)rd16(window + 0x4c);
}

/*
 * Up on the top row or down on the bottom one (the cursor stays, as its links
 * say): the rows move one under it, or wrap to the other end. A wheel step
 * moves them one, not past either end.
 */
static void scroll_input(const Page *p, uint32_t window, int id, int ev)
{
	Scroll *v = &g_gp;
	int max = p->nrows - v->vis, k = id - 1;
	if (ev == EV_UP || ev == EV_DOWN)
		v->dir = ev == EV_UP ? -1 : 1;
	if (!window)
		return;
	if (ev == EV_WHEEL_UP || ev == EV_WHEEL_DOWN) {
		int step = ev == EV_WHEEL_DOWN ? 1 : -1;
		if (v->top + step >= 0 && v->top + step <= max)
			v->top += step, v->dir = step;
		return;
	}
	if ((int16_t)rd16(window + 0x4c) != id || v->cursor != id)
		return; /* the cursor moved: not at an edge */
	if (ev == EV_UP && k == 0) {
		if (v->top > 0)
			v->top--;
		else
			scroll_to(p, window, p->nrows - 1);
	} else if (ev == EV_DOWN && k == v->vis - 1) {
		if (v->top < max)
			v->top++;
		else
			v->top = 0, scroll_to(p, window, 0);
	}
}

/*
 * The Config list's select: ours opens the Advanced list, the rest go to the
 * game.
 */
static void config_input(Guest *g)
{
	uint32_t self = g->ecx, ev = ARG(0), item = ARG(1);
	if ((int16_t)ev == EV_SELECT && (int16_t)item == CONFIG_ITEMS + 1)
		guest_thiscall(MENU_OPEN, MGR, 3,
			       (uint32_t[]){ g_adv_str, 1, 0 });
	else if ((int16_t)ev == EV_SELECT && (int16_t)item == CONFIG_GAMEPAD)
		open_page(
			PAGE_GAMEPAD); /* the game's runs FFXiPadConfig.exe (101bcb60): Windows' alone */
	else
		guest_thiscall(g_config_slots[6], self, 2,
			       (uint32_t[]){ ev, item });
	RET(0, 2);
}

/* The Config list's drawing: our item's help. */
static void config_draw(Guest *g)
{
	uint32_t self = g->ecx;
	guest_thiscall(g_config_slots[4], self, 0, NULL);
	help(window_of(self), CONFIG_ITEMS + 1, g_adv_help);
	RET(0, 0);
}

/*
 * Escape while a stick row records (the keyboard's, or Android's Back) cancels
 * the recording. It and its release are kept from the game, which would close
 * the page (user32_key_filter).
 */
static int g_gp_open; /* Config > Gamepad is up */
static SDL_AtomicInt g_gp_want,
	g_menus_in; /* the touch controls' Pad: Gamepad opened (modern_frame), once the menus are in */

void modern_open_gamepad(void)
{
	if (SDL_GetAtomicInt(&g_menus_in))
		SDL_SetAtomicInt(&g_gp_want, 1);
}
static int
	g_gp_clear; /* Backspace or Delete on it: the row under the cursor to None (page_draw) */

static int
	g_pw_open; /* the Gamepad window (F12) is up: builds without Config > Advanced */
void modern_pad_window_set(int open);

static int pmap_key(int scancode, int down)
{
	static int held;
	/*
	 * F12 opens the Gamepad window on a client without Config > Advanced to
	 * hold Config > Gamepad. Escape closes it unless a button is being
	 * recorded (then it cancels the recording, below).
	 */
	if (!FFXI_MODERN && (scancode == SDL_SCANCODE_F12 ||
			     (scancode == SDL_SCANCODE_ESCAPE && g_pw_open &&
			      padmap_listening() < 0))) {
		if (down && !held)
			modern_pad_window_set(
				scancode == SDL_SCANCODE_F12 ? !g_pw_open : 0);
		held = down;
		return 1;
	}
	/*
	 * Backspace or Delete on Config > Gamepad clears the row under the
	 * cursor, and any recording.
	 */
	if (g_gp_open && (scancode == SDL_SCANCODE_BACKSPACE ||
			  scancode == SDL_SCANCODE_DELETE)) {
		if (down)
			g_gp_clear = 1;
		return 1;
	}
	if (scancode != SDL_SCANCODE_ESCAPE)
		return 0;
	if (down && padmap_listening() >= 0) {
		g_pmap_missed_ctl = rec_now();
		padmap_listen(-1), g_pad_listen = -1;
		return held = 1;
	}
	if (!down && held)
		return held = 0, 1;
	return 0;
}

/*
 * The Gamepad window (F12), for builds without Config > Advanced: Config >
 * Gamepad's rows, drawn by the overlay (host/addons/gui.cpp xi_gui_gamepad).
 */
int modern_pad_window(void)
{
	return g_pw_open;
}

void modern_pad_window_set(int open)
{
	open = open != 0;
	if (open == g_pw_open)
		return;
	g_pw_open = open;
	padmap_listen(-1), g_pad_listen = -1;
	if (open)
		padmap_open();
	else
		padmap_close();
}

enum {
	PAD_NROWS = (int)(sizeof GAMEPAD_ROWS / sizeof GAMEPAD_ROWS[0]),
};

const char *modern_pad_row(int i, int *kind, const char **help)
{
	if (i < 0 || i >= PAD_NROWS)
		return NULL;
	const Row *r = &GAMEPAD_ROWS[i];
	int c = rec_key(r);
	*kind = r->kind == HEADER ? 0 : c >= PAD_ROW ? 1 : 2;
	*help = r->help;
	return r->label;
}

int modern_pad_choices(int i)
{
	int kind;
	const char *help;
	if (!modern_pad_row(i, &kind, &help) || !kind)
		return 0;
	return kind == 1 ? PAD_NBUTTONS : PADMAP_NAXIS_CHOICES;
}

const char *modern_pad_choice(int i, int c)
{
	int kind;
	const char *help;
	if (!modern_pad_row(i, &kind, &help) || !kind || c < 0 ||
	    c >= modern_pad_choices(i))
		return "";
	return kind == 1 ? PAD_BUTTONS[c].name : padmap_choice(1, c);
}

int modern_pad_get(int i)
{
	int c = i >= 0 && i < PAD_NROWS ? rec_key(&GAMEPAD_ROWS[i]) : -1;
	return c < 0 ? 0 : c >= PAD_ROW ? pad_get(c - PAD_ROW) : padmap_get(c);
}

void modern_pad_set(int i, int choice)
{
	int c = i >= 0 && i < PAD_NROWS ? rec_key(&GAMEPAD_ROWS[i]) : -1;
	if (c < 0)
		return;
	if (rec_now() == c)
		padmap_listen(-1), g_pad_listen = -1;
	if (c >= PAD_ROW)
		pad_set(c - PAD_ROW, choice);
	else
		padmap_set(c, choice);
}

/*
 * Records row i from the next button pressed (for a stick's row, the stick
 * pushed). -1 stops.
 */
void modern_pad_record(int i)
{
	int c = i >= 0 && i < PAD_NROWS ? rec_key(&GAMEPAD_ROWS[i]) : -1;
	padmap_listen(-1), g_pad_listen = -1;
	if (c < 0 || !padmap_open())
		return;
	if (c >= PAD_ROW)
		g_pad_listen = c - PAD_ROW, padmap_listen(PADMAP_BUTTONS);
	else
		padmap_listen(c);
}

int modern_pad_recording(void)
{
	int c = rec_now();
	for (int i = 0; c >= 0 && i < PAD_NROWS; ++i)
		if (rec_key(&GAMEPAD_ROWS[i]) == c)
			return i;
	return -1;
}

/*
 * Each frame the window is up: puts a recorded button into the game's map
 * (padmap applies a stick's).
 */
void modern_pad_window_frame(void)
{
	if (padmap_poll() > 0 && g_pad_listen >= 0) {
		int code = pad_code(padmap_button());
		for (int i = 1; code >= 0 && i < PAD_NBUTTONS; ++i)
			if (PAD_BUTTONS[i].code == code)
				pad_set(g_pad_listen, i);
		g_pad_listen = -1;
	}
}

const char *modern_pad_device(void)
{
	return padmap_open() ? padmap_device() : NULL;
}

static void page_open(Guest *g)
{
	if (page_of(g->ecx) == &PAGES[PAGE_GAMEPAD]) {
		g_pmap_missed_ctl = -1, g_gp_open = 1, g_gp_clear = 0;
		if (padmap_open() && g_pmap_help)
			SDL_snprintf(
				(char *)GUEST_PTR(g_pmap_help), PMAP_HELP_N,
				"%.60s: select, then push that stick. Backspace clears; left and right pick the axis.",
				padmap_device());
	}
	RET(0, 0);
}

static void page_close(Guest *g)
{
	Page *p = page_of(g->ecx);
	if (p == &PAGES[PAGE_ADDONS] && g_addons)
		g_addons->seen();
	if (p == &PAGES[PAGE_GAMEPAD])
		padmap_close(), g_gp_open = 0, g_pad_listen = -1;
	save();
	RET(0, 0);
}

/*
 * Each frame the page is up: the red line under each row's current choice, each
 * slider's fill and a list's value. Drawn as a Config page draws them, with our
 * sprites in the page's slots for them.
 */
static void page_draw(Guest *g)
{
	uint32_t self = g->ecx, window = window_of(self),
		 fill = sprite(g_spr_fill);
	Page *p = page_of(self);
	if (p == &PAGES[PAGE_ADDONS] && g_addons)
		addons_draw(p, window);
	int listening = -1;
	if (p == &PAGES[PAGE_GAMEPAD]) /* a stick being recorded */
	{
		/*
		 * Backspace or Delete sets the row under the cursor to None and
		 * stops a recording on it.
		 */
		if (g_gp_clear) {
			g_gp_clear = 0;
			int id = window ? (int16_t)rd16(window + 0x4c) : 0,
			    r = -1;
			if (g_gp.vis && id >= 1 && id <= g_gp.vis)
				r = g_gp.top + id - 1;
			else if (!g_gp.vis && id >= 1 && id <= p->nitems)
				r = p->items[id - 1].row;
			const Row *row = r >= 0 ? &p->rows[r] : NULL;
			int c = row ? rec_key(row) : -1;
			if (c >= 0) {
				padmap_listen(-1), g_pad_listen = -1,
						   g_pmap_missed_ctl = -1,
						   g_pmap_nopad_ctl = -1;
				if (c >= PAD_ROW)
					pad_set(c - PAD_ROW, 0); /* None */
				else
					padmap_set(c, 0);
			}
		}
		/*
		 * A button recorded for a game function goes into its map
		 * (SDL's button to the game's code).
		 */
		if (padmap_poll() > 0 && g_pad_listen >= 0) {
			int code = pad_code(padmap_button());
			for (int i = 1; code >= 0 && i < PAD_NBUTTONS; ++i)
				if (PAD_BUTTONS[i].code == code)
					pad_set(g_pad_listen, i);
			g_pad_listen = -1;
		}
		listening = rec_now();
		if (g_gp.vis) {
			scroll_draw(p, self, window, listening);
			RET(0, 0);
			return;
		}
	}
	for (int r = 0; p && r < p->nrows; ++r) {
		const Row *row = &p->rows[r];
		uint32_t id = (uint32_t)p->row_item[r] + 1;
		const List *l = list_of(row->key);
		if (row->kind == HEADER)
			continue;
		if (row->kind == PICK && l && l->n) {
			int c = rec_key(row);
			uint32_t value = sprite(
				c >= 0 && c == listening ?
					(c >= PAD_ROW ? g_spr_listen_button :
							g_spr_listen) :
					l->spr[(int)get(row)]);
			if (value) {
				wr32(self + 0x14, value);
				guest_thiscall(PAGE_MARK, self, 3,
					       (uint32_t[]){ 0, id, id });
			}
		} else if (row->kind == LIST && l && l->n) {
			int at = (int)get(row);
			float t = l->n > 1 ? (float)at / (float)(l->n - 1) :
					     1.0f;
			uint32_t bits, value = sprite(l->spr[at]);
			memcpy(&bits, &t, 4);
			if (fill) {
				wr32(self + 0x1c, fill);
				guest_thiscall(PAGE_FILL, self, 3,
					       (uint32_t[]){ id, bits,
							     0x80808080u });
			}
			if (value) {
				wr32(self + 0x14, value);
				guest_thiscall(PAGE_MARK, self, 3,
					       (uint32_t[]){ 0, id, id });
			}
		} else if (row->kind == SLIDER) {
			float t = place(row);
			uint32_t bits;
			memcpy(&bits, &t, 4);
			if (fill) {
				wr32(self + 0x1c, fill);
				guest_thiscall(PAGE_FILL, self, 3,
					       (uint32_t[]){ id, bits,
							     0x80808080u });
			}
		} else {
			int o = option(row);
			uint32_t line = sprite(p->spr_line[r]);
			if (o >= 0 && line) {
				wr32(self + 0x14, line);
				guest_thiscall(
					PAGE_MARK, self, 3,
					(uint32_t[]){ 0, id + (uint32_t)o,
						      id + (uint32_t)o });
			}
		}
		for (int i = p->row_item[r]; i < p->row_item[r + 1]; ++i)
			help(window, i + 1, row_help(p, r, listening));
	}
	RET(0, 0);
}

/* Row r's help: for a recording stick, what to push; else what the row does. */
static uint32_t row_help(const Page *p, int r, int listening)
{
	int c = rec_key(&p->rows[r]);
	if (c < 0)
		return p->str_help[r];
	if (c == listening)
		return c >= PAD_ROW ? g_pad_prompt : g_pmap_prompt[c];
	if (c == g_pmap_missed_ctl)
		return g_pmap_missed;
	if (c == g_pmap_nopad_ctl && !padmap_device())
		return g_pmap_none;
	if (c >= PAD_ROW) /* a button row: what it does */
		return p->str_help[r];
	return !padmap_device() ? g_pmap_none : g_pmap_help;
}

/*
 * Input on a page. Select sets a button's option. A slider's own left and right
 * (it links to itself both ways) step it.
 */
static void page_input(Guest *g)
{
	int ev = (int16_t)ARG(0), id = (int16_t)ARG(1);
	Page *p = page_of(g->ecx);
	if (p == &PAGES[PAGE_ADDONS] && g_addons && id >= 1 &&
	    id <= p->nitems && (ev == EV_UP || ev == EV_DOWN))
		addons_scroll(p, window_of(g->ecx), id, ev);
	else if (p == &PAGES[PAGE_ADDONS] && g_addons &&
		 (ev == EV_WHEEL_UP || ev == EV_WHEEL_DOWN))
		addons_wheel(p, window_of(g->ecx), ev);
	else if (p == &PAGES[PAGE_GAMEPAD] && g_gp.vis &&
		 (ev == EV_WHEEL_UP || ev == EV_WHEEL_DOWN || id < 1 ||
		  id > g_gp.vis))
		scroll_input(p, window_of(g->ecx), id, ev);
	else if (p && id >= 1 &&
		 id <= (p == &PAGES[PAGE_GAMEPAD] && g_gp.vis ? g_gp.vis :
								p->nitems)) {
		int scrolled = p == &PAGES[PAGE_GAMEPAD] && g_gp.vis;
		if (scrolled)
			scroll_input(p, window_of(g->ecx), id, ev);
		/*
		 * A scrolling page's item is only a place: use the row there
		 * now, its one item.
		 */
		const Item *it =
			scrolled ? &p->items[p->row_item[g_gp.top + id - 1]] :
				   &p->items[id - 1];
		const Row *row =
			&p->rows[scrolled ? g_gp.top + id - 1 : it->row];
		if (scrolled && row->kind == HEADER)
			it = NULL, row = NULL;
		const List *l = row ? list_of(row->key) : NULL;
		if (!row) /* a group's name */
			;
		else if (row->kind == PICK && l &&
			 (pmap_ctl(row->key) >= 0 || l == &g_pad) &&
			 ev == EV_SELECT) {
			/*
			 * Select records the next stick pushed or button
			 * pressed (left and right step the list). With no
			 * controller, it only says so.
			 */
			g_pmap_missed_ctl = -1, g_pad_listen = -1;
			g_pmap_nopad_ctl = padmap_device() ? -1 : rec_key(row);
			if (pmap_ctl(row->key) >= 0)
				padmap_listen(pmap_ctl(row->key));
			else {
				padmap_listen(PADMAP_BUTTONS);
				g_pad_listen = padmap_listening() ==
							       PADMAP_BUTTONS ?
						       atoi(row->key + 4) :
						       -1;
			}
		} else if (row->kind == PICK && l && l->n) {
			int at = (int)get(row);
			if (ev == EV_LEFT)
				set(row, (float)((at + l->n - 1) % l->n));
			else if (ev == EV_RIGHT || ev == EV_SELECT)
				set(row, (float)((at + 1) % l->n));
		} else if (row->kind == LIST && l && l->n) {
			int at = (int)get(row);
			if (ev == EV_LEFT || ev == EV_RIGHT)
				set(row,
				    (float)(ev == EV_RIGHT ?
						    (at + 1 < l->n ? at + 1 :
								     at) :
					    at > 0 ? at - 1 :
						     0));
		} else if (it->opt >= 0 && ev == EV_SELECT)
			set(row, row->val[it->opt]);
		else if (it->opt < 0 && (ev == EV_LEFT || ev == EV_RIGHT))
			slide(row, ev == EV_RIGHT ? 1 : -1);
	}
	RET(0, 2);
}

/* Config > Advanced */

/* The Advanced list: each item shows a page's help, and select opens it. */
static void adv_draw(Guest *g)
{
	uint32_t window = window_of(g->ecx);
	for (int k = 0; k < g_npages; ++k)
		help(window, k + 1, PAGES[k].str_config_help);
	RET(0, 0);
}

static void adv_input(Guest *g)
{
	int ev = (int16_t)ARG(0), id = (int16_t)ARG(1);
	if (ev == EV_SELECT && id >= 1 && id <= g_npages)
		open_page(id - 1);
	RET(0, 2);
}

static void adv_close(Guest *g)
{
	RET(0, 0);
}

static const ShimDef SHIMS[] = {
	{ "modern", "adv_draw", adv_draw },
	{ "modern", "adv_input", adv_input },
	{ "modern", "adv_close", adv_close },
	{ "modern", "config_input", config_input },
	{ "modern", "config_draw", config_draw },
	{ "modern", "page_open", page_open },
	{ "modern", "page_close", page_close },
	{ "modern", "page_draw", page_draw },
	{ "modern", "page_input", page_input },
	{ "modern", "lobby_input", lobby_input },
	{ NULL, NULL, NULL },
};

/* Installing into the game */

static uint32_t find_layout(const char *name16)
{
	memcpy(GUEST_PTR(g_scratch + 16), name16, 16);
	return guest_thiscall(LAYOUT_FIND, MGR, 1,
			      (uint32_t[]){ g_scratch + 16 });
}

/* The game's parse of a chunk payload into one of its lists. */
static void add(uint32_t fn, uint32_t list, uint32_t payload)
{
	wr32(g_scratch + 40, payload);
	guest_thiscall(fn, list, 1, (uint32_t[]){ g_scratch + 40 });
}

/* Hiding the game's own items */

/*
 * The combat menu is not a layout. As it opens, the game fills it from a list
 * of action ids for that kind of menu (13 each, 0x1c ends one) and picks the
 * window ("actionm<n>") for its length. Trust is action 25, so a list without
 * it is a menu without it.
 */
enum {
	ACTION_LISTS = FFXI_MODERN_ACTION_LISTS, /* 0x1036f390 */
	ACTION_KINDS = 8,
	ACTION_LEN = 13,
	ACTION_TRUST = 25,
};

static const uint8_t ACTIONS_KNOWN[ACTION_KINDS][ACTION_LEN] = {
	{ 4, 8, 7, 25, 9, 12, 13, 22, 24, 28 },
	{ 4, 14, 12, 15, 28 },
	{ 4, 8, 7, 25, 9, 19, 16, 12, 22, 24, 27, 10, 28 },
	{ 4, 14, 16, 12, 15, 27, 10, 28 },
	{ 1, 8, 7, 25, 9, 12, 22, 24, 11, 28 },
	{ 21, 14, 12, 11, 28 },
	{ 18, 8, 7, 25, 9, 3, 12, 24, 11, 28 },
	{ 6, 8, 7, 25, 9, 20, 17, 12, 26, 28 },
};

static int g_hide_ready, g_actions_ok;

static void actions_install(void)
{
	if (!g_actions_ok)
		return;
	uint8_t *d = GUEST_PTR(ACTION_LISTS);
	for (int k = 0; k < ACTION_KINDS; ++k) {
		int n = 0;
		for (int i = 0; i < ACTION_LEN; ++i)
			if (!(ACTIONS_KNOWN[k][i] == ACTION_TRUST &&
			      g_hide >> HIDE_TRUST & 1))
				d[k * ACTION_LEN + n++] = ACTIONS_KNOWN[k][i];
		while (n < ACTION_LEN)
			d[k * ACTION_LEN + n++] = 0;
	}
}

/*
 * Magic, Status and Abilities are layouts whose handlers go by item id. The
 * game keeps its cursor within the item count, so a hidden item stays, with its
 * id and the count unchanged, but empty: no size, an empty sprite, and the
 * links that led to it lead past it. The rows under it move up and the window
 * gets shorter.
 */
typedef struct HiddenItem {
	int id, bit, sprite; /* sprite: its first ref's, as known */
} HiddenItem;

typedef struct Menu {
	const char *name, *renamed;
	int blocks; /* its items, the title tab one of them */
	HiddenItem items[4];
	int nitems;
	int from_bottom; /* 1: it stands on the combat menu, its foot where it was */
	unsigned installed; /* the hide bits of ours in the game's list */
	uint32_t guest, size; /* ours, which the game keeps pointers into */
} Menu;

static Menu MENUS[] = {
	{ "menu    mgcmenu ",
	  "menu    mgcmenu_",
	  9,
	  { { 7, HIDE_MAGIC_GEOMANCY, 496 }, { 8, HIDE_TRUST, 505 } },
	  2 },
	{ "menu    abimenu ",
	  "menu    abimenu_",
	  7,
	  { { 6, HIDE_MOUNTS, 551 } },
	  1 },
	{ "menu    abiselec",
	  "menu    abisele_",
	  6,
	  { { 5, HIDE_MOUNTS, 551 } },
	  1,
	  1 },
	{ "menu    statcom2",
	  "menu    statcom_",
	  14,
	  { { 12, HIDE_MASTER_LEVELS, 564 },
	    { 11, HIDE_UNITY, 529 },
	    { 8, HIDE_JOB_POINTS, 669 },
	    { 13, HIDE_ALTER_EGO, 843 } },
	  4 },
};
enum {
	NMENUS = sizeof MENUS / sizeof MENUS[0],
	MENU_MAX_BLOCKS = 32,
};

/*
 * The menu's layout from the DAT with the items in hide emptied. NULL if it
 * isn't the known one.
 */
static uint8_t *menu_layout(const Menu *m, unsigned hide, size_t *out_size)
{
	size_t size;
	uint8_t *p = dat_layout(m->name, &size);
	if (!p)
		return NULL;
	size_t at[MENU_MAX_BLOCKS], o = 0x20, win = 0x20;
	int y[MENU_MAX_BLOCKS], hidden[MENU_MAX_BLOCKS] = { 0 }, n = p[0x11],
				ok = n == m->blocks && n < MENU_MAX_BLOCKS;
	uint8_t links[MENU_MAX_BLOCKS][6];
	for (int b = -1; ok && b < n; ++b) {
		size_t len = o + 0x20 <= size ? (size_t)r16(p + o) : 0;
		if (len < 0x20 || o + len > size)
			ok = 0;
		else if (b >= 0) {
			at[b] = o, y[b] = r16(p + o + 4);
			memcpy(links[b], p + o + 0x15, 6);
			if (r16(p + o + 0x12) !=
			    b + 1) /* the known ones number their items in order */
				ok = 0;
		}
		o += len;
	}
	int nhidden = 0;
	for (int i = 0; ok && i < m->nitems; ++i) {
		int b = m->items[i].id - 1;
		if (b < 0 || b >= n || p[at[b] + 0x1b] < 1 ||
		    r16(p + at[b] + 0x22) != m->items[i].sprite)
			ok = 0;
		else if (hide >> m->items[i].bit & 1)
			hidden[b] = 1, ++nhidden;
	}
	if (!ok) {
		free(p);
		return NULL;
	}
	for (int b = 0; b < n; ++b) {
		uint8_t *q = p + at[b];
		if (hidden[b]) {
			w16(q + 2, 0), w16(q + 4, 0), w16(q + 0xa, 0),
				w16(q + 0xc, 0);
			for (int r = 0; r < q[0x1b]; ++r) {
				w16(q + 0x20 + 20 * r + 2, g_spr_blank);
				memcpy(q + 0x20 + 20 * r + 4, SHEET_NAME, 16);
			}
			continue;
		}
		if (links[b][0] == 0xFF)
			continue; /* the title tab */
		int above = 0;
		for (int c = 0; c < n; ++c)
			above += hidden[c] && y[c] < y[b];
		w16(q + 4, y[b] - 16 * above);
		for (int j = 0; j < 6; ++j) {
			int t = links[b][j];
			for (int guard = 0;
			     guard < n && t >= 1 && t <= n && hidden[t - 1];
			     ++guard)
				t = links[t - 1][j];
			q[0x15 + j] = (uint8_t)t;
		}
	}
	/*
	 * Shorten the window and its frame. "comwin" sprite k is a panel with k
	 * + 1 button wells.
	 */
	w16(p + win + 0xc, r16(p + win + 0xc) - 16 * nhidden);
	if (m->from_bottom)
		w16(p + win + 4, r16(p + win + 4) + 16 * nhidden);
	if (p[win + 0x14] >= 1 &&
	    !memcmp(p + win + 0x24, "menu    comwin  ", 16) &&
	    r16(p + win + 0x22) >= nhidden)
		w16(p + win + 0x22, r16(p + win + 0x22) - nhidden);
	*out_size = size;
	return p;
}

/*
 * Puts ours in the game's list in place of what is there, when that hides the
 * wrong items.
 */
static void menu_install(Menu *m)
{
	unsigned want = 0;
	for (int i = 0; i < m->nitems; ++i)
		want |= g_hide & 1u << m->items[i].bit;
	uint32_t cur = find_layout(m->name);
	if (!cur)
		return;
	uint32_t parsed = rd32(cur + 8), block = parsed ? rd32(parsed) : 0;
	int ours = m->guest && block >= m->guest && block < m->guest + m->size;
	if (ours ? want == m->installed : !want)
		return;
	size_t n;
	uint8_t *l = menu_layout(m, want, &n);
	if (!l) {
		fprintf(stderr,
			"[modern] %.16s in the menu DAT is not the one known: its items stay\n",
			m->name);
		m->nitems = 0;
		return;
	}
	m->guest = gbytes(l, (uint32_t)n), m->size = (uint32_t)n;
	free(l);
	memcpy(GUEST_PTR(cur + 0x46), m->renamed, 16);
	if (!find_layout(m->name))
		add(LAYOUT_ADD, MGR, m->guest);
	m->installed = want;
}

/*
 * Applies the settings to the game's menus. Each shows them when it next opens.
 */
static void hide_apply(void)
{
	if (!g_hide_ready)
		return;
	actions_install();
	for (int k = 0; k < NMENUS; ++k)
		menu_install(&MENUS[k]);
}

/*
 * The lobby's Config window gets a Display Settings row.
 *
 * The title screen's Config ("menu lobycwin", in the lobby's menu DAT, 50.DAT)
 * is its own Config page: music, volume, where logging out goes, the
 * background's shape and a Gamepad button. Its panel is sprite 184 of "menu
 * lobbywin".
 *
 * We add a Display button under Gamepad that opens Config > Display. The panel
 * is copied from the DAT, 38 taller, with the row's bullet, words and button
 * shadow. The layout puts the button after Gamepad. The handler's input comes
 * here first. Its help line is the lobby's own (a text by index), so ours has
 * none.
 */
enum {
	LOBBY_ITEMS = 13, /* the window's own; Gamepad the last */
	LOBBY_GAMEPAD = 13,
	LOBBY_OURS = 14,
	LOBBY_ROW = 38, /* between its rows */
	LOBBY_PANEL = 184,
};

static const char LOBBY_NAME[] = "menu    lobycwin",
		  LOBBY_RENAMED[] = "menu    lobycwi_",
		  LOBBY_SHEET[] = "menu    modernlb",
		  LOBBY_WIN_SHEET[] = "menu    lobbywin",
		  FONT_LOBBY[] = "FONT    font    ";
static uint32_t g_lobby_sheet, g_lobby_layout, g_lobby_size,
	g_lobby_slots[VTBL_SLOTS], g_lobby_vt;
static int g_lobby_ok;

/*
 * A sprite's parts in a sheet payload (name, images, sprites of 61-byte parts):
 * where they start and their count. NULL if there is no such sprite.
 */
static const uint8_t *sheet_sprite(const uint8_t *p, size_t n, int index,
				   int *nparts)
{
	size_t at = 17 + 16 * (size_t)(n > 16 ? p[16] : 0);
	if (at + 2 > n)
		return NULL;
	int count = p[at] | p[at + 1] << 8;
	at += 2;
	for (int i = 0; i < count && at < n; ++i) {
		int k = p[at++];
		if (at + 61 * (size_t)k > n)
			return NULL;
		if (i == index)
			return *nparts = k, p + at;
		at += 61 * (size_t)k;
	}
	return NULL;
}

/*
 * The lobby's sheet: the Config window's panel a row taller, and the Display
 * button.
 */
static int lobby_sheet(void)
{
	size_t n;
	uint8_t *win = dat_chunk("ROM\\119\\50.DAT", 0x31, LOBBY_WIN_SHEET, &n);
	int nparts = 0;
	const uint8_t *parts =
		win ? sheet_sprite(win, n, LOBBY_PANEL, &nparts) : NULL;
	/*
	 * The panel as known: its background (newtex) first, then the window's
	 * size.
	 */
	if (!parts || nparts < 2 || nparts > 200 ||
	    memcmp(parts + 45, NEWTEX, 16) || r16(parts + 10) != 248 ||
	    r16(parts + 18) != 248) {
		free(win);
		return 0;
	}
#ifdef FFXI_WII
	sheet_start();
	put(LOBBY_SHEET, 16);
#else
	S.n = 0, S.sprites = 0, S.overflow = 0;
	put(LOBBY_SHEET, 16);
#endif
	put("\x05", 1);
	put(NEWTEX, 16), put(GAUGE, 16), put(BUTTONTO, 16), put(FONT_LOBBY, 16),
		put(FONT, 16);
	size_t count = S.n;
	put("\0\0", 2);
	sprite_begin();
	for (int i = 0; i < nparts; ++i) {
		uint8_t b[61];
		memcpy(b, parts + 61 * i, 61);
		if (i == 0) {
			/*
			 * The background: down to the new foot, its texture as
			 * tall.
			 */
			int h = 248 + LOBBY_ROW;
			w16(b + 10, h), w16(b + 14, h), w16(b + 18, h);
		}
#ifdef FFXI_WII
		put(b, 61);
		if (!S.overflow)
			S.p[S.count_at]++;
	}
	free(win);
#else
		put(b, 61);
		S.p[S.count_at]++;
	}
	free(win);
#endif
	int y = 177 + LOBBY_ROW; /* the Gamepad row's words' top, a row down */
	g_font = FONT_LOBBY;
	part(20, y + 2, 28, y + 10, 8, 8, 0, 8, WHITE, M_GAUGE, GAUGE);
	words(32, y, "Display Settings", 0);
	pill(64, 191 + LOBBY_ROW + 2, 88, PILL_SHADOW, M_PANEL);
	button_sprite("Display", 88);
#ifdef FFXI_WII
	g_font = FONT;
	if (!S.overflow) {
		S.p[count] = (uint8_t)S.sprites;
		S.p[count + 1] = (uint8_t)(S.sprites >> 8);
	}
	return !S.overflow;
}
#else
	g_font = FONT;
	S.p[count] = (uint8_t)S.sprites,
	S.p[count + 1] = (uint8_t)(S.sprites >> 8);
	return !S.overflow;
}
#endif

/*
 * The window's layout from the DAT with ours after Gamepad. The window is a row
 * taller on our panel. Gamepad leads down and on to ours, and the music row
 * (the top) leads up to ours.
 */
static uint8_t *lobby_layout(size_t *out_size)
{
	size_t size;
	uint8_t *src = dat_layout_in("ROM\\119\\50.DAT", LOBBY_NAME, &size);
	if (!src || src[0x11] != LOBBY_ITEMS) {
		free(src);
		return NULL;
	}
	uint8_t *dst = calloc(1, size + 128);
	memcpy(dst, src, size);
	free(src);
	size_t at = 0x20, win = 0x20;
	int ok = 0, gy = 0, gx = 0;
	for (int b = -1; b < LOBBY_ITEMS; ++b) {
		size_t n = at + 0x20 <= size ? (size_t)r16(dst + at) : 0;
		if (n < 0x20 || at + n > size) {
			ok = 0;
			break;
		}
		if (b >= 0) {
			uint8_t *q = dst + at;
			int id = r16(q + 0x12);
			if (id == LOBBY_GAMEPAD) {
				q[0x16] = q[0x18] = LOBBY_OURS; /* next, down */
				gx = r16(q + 2), gy = r16(q + 4), ok = 1;
			}
			if (q[0x17] == LOBBY_GAMEPAD && id != LOBBY_GAMEPAD &&
			    r16(q + 4) < 60)
				q[0x17] = LOBBY_OURS; /* the top row's up */
			if (q[0x15] == LOBBY_GAMEPAD && id != LOBBY_GAMEPAD &&
			    r16(q + 4) < 60)
				q[0x15] = LOBBY_OURS; /* the first's previous */
		}
		at += n;
	}
	uint8_t *w = dst + win;
	if (!ok || gy != 191 || r16(w + 0xc) != 248 || w[0x14] < 1 ||
	    r16(w + 0x22) != LOBBY_PANEL ||
	    memcmp(w + 0x24, LOBBY_WIN_SHEET, 16)) {
		free(dst);
		return NULL;
	}
	w16(w + 0xc, 248 + LOBBY_ROW);
	w16(w + 0x22, 0);
	memcpy(w + 0x24, LOBBY_SHEET, 16);
	static const uint8_t links[6] = { LOBBY_GAMEPAD, 5,
					  LOBBY_GAMEPAD, 5,
					  LOBBY_OURS,	 LOBBY_OURS };
	Ref ref = { 0, 1, LOBBY_SHEET };
	at += block(dst + at, gx, gy + LOBBY_ROW, 88, 16, LOBBY_OURS, links,
		    &ref, 1, "-1", "-1", 0);
	dst[0x11] = LOBBY_ITEMS + 1;
	*out_size = at;
	return dst;
}

/*
 * The lobby Config window's input: ours opens Config > Display, the rest go to
 * the game.
 */
static void lobby_input(Guest *g)
{
	uint32_t self = g->ecx, ev = ARG(0), item = ARG(1);
	int idle = !rd8(self + 0x24) &&
		   !rd8(self + 0x2c); /* no slider of its own held */
	if ((int16_t)ev == EV_SELECT && (int16_t)item == LOBBY_OURS && idle)
		open_page(PAGE_DISPLAY);
	else if ((int16_t)ev == EV_SELECT && (int16_t)item == LOBBY_GAMEPAD &&
		 idle)
		open_page(
			PAGE_GAMEPAD); /* the game's runs FFXiPadConfig.exe (101bcb60): Windows' alone */
	else
		guest_thiscall(g_lobby_slots[6], self, 2,
			       (uint32_t[]){ ev, item });
	/*
	 * No help on ours. The game's help for an id past its own is the
	 * volume's.
	 */
	uint32_t window = window_of(self), help = rd32(LOBBY_HELP);
	if (window && help && (int16_t)rd16(window + 0x4c) == LOBBY_OURS)
		wr32(help + 0x2c, 0);
	RET(0, 2);
}

static void lobby_setup(void)
{
	size_t n;
	uint8_t *l = lobby_sheet() ? lobby_layout(&n) : NULL;
	if (!l) {
		fprintf(stderr,
			"[modern] the lobby's Config window is not the one known: no Display Settings there\n");
		return;
	}
	g_lobby_sheet = gbytes(S.p, (uint32_t)S.n);
	g_lobby_layout = gbytes(l, (uint32_t)n), g_lobby_size = (uint32_t)n;
	free(l);
	g_lobby_vt = gheap_alloc(4 * (VTBL_SLOTS + 1), 1);
	for (int i = 0; i < VTBL_SLOTS; ++i)
		g_lobby_slots[i] = rd32(LOBBY_VTBL + 4u * i),
		wr32(g_lobby_vt + 4u * i, g_lobby_slots[i]);
	wr32(g_lobby_vt + 4 * 6, thunk_for("modern", "lobby_input"));
	g_lobby_ok = g_lobby_slots[6] == LOBBY_INPUT;
}

/*
 * Installs ours into the lobby: its sheet, its layout in place of the game's,
 * its handler's input.
 */
static void lobby_install(void)
{
	if (!g_lobby_ok)
		return;
	memcpy(GUEST_PTR(g_scratch + 16), LOBBY_SHEET, 16);
	if (!guest_thiscall(SHEET_FIND, SHEETS, 1,
			    (uint32_t[]){ g_scratch + 16 }))
		add(SHEET_ADD, SHEETS, g_lobby_sheet);
	uint32_t h = rd32(LOBBY_INST);
	if (h && rd32(h) == LOBBY_VTBL)
		wr32(h, g_lobby_vt);
	uint32_t cur = find_layout(LOBBY_NAME);
	uint32_t parsed = cur ? rd32(cur + 8) : 0,
		 block = parsed ? rd32(parsed) : 0;
	if (cur && !(block >= g_lobby_layout &&
		     block < g_lobby_layout + g_lobby_size)) {
		memcpy(GUEST_PTR(cur + 0x46), LOBBY_RENAMED, 16);
		if (!find_layout(LOBBY_NAME))
			add(LAYOUT_ADD, MGR, g_lobby_layout);
		fprintf(stderr,
			"[modern] the lobby's Config: Display Settings added\n");
	}
}

/*
 * Puts a page's name on its window's title tab, like a game page's
 * ("Gameplay"). The game keeps a layout's title as text, looked up from the
 * text id in its window block when the layout is parsed (the window's record,
 * the layout's +8: +0xc that text, +8 the help line's). Our pages' blocks have
 * none (the game's tables have no "Display"), so ours is put there afterwards.
 */
static void title(uint32_t layout, uint32_t str)
{
	uint32_t parsed = layout ? rd32(layout + 8) : 0;
	if (parsed && rd32(parsed + 0xc) != str)
		wr32(parsed + 0xc, str);
}

/*
 * Installs ours in the game's lists: the sheet, the Config list in place of the
 * game's (renamed), the pages. The game could load its menu data again, so this
 * is checked now and then.
 */
static void install(void)
{
	if (!find_sheet())
		add(SHEET_ADD, SHEETS, g_sheet_guest);
	uint32_t cur = find_layout(CONFIG_NAME);
	/*
	 * The game's parsed window keeps a pointer to its block in the payload.
	 */
	uint32_t parsed = cur ? rd32(cur + 8) : 0,
		 block = parsed ? rd32(parsed) : 0;
	if (cur && !(block >= g_config_guest &&
		     block < g_config_guest + g_config_size)) {
		memcpy(GUEST_PTR(cur + 0x46), RENAMED, 16);
		if (!find_layout(CONFIG_NAME))
			add(LAYOUT_ADD, MGR, g_config_guest);
		fprintf(stderr, "[modern] Config list: Advanced added\n");
	}
	for (int k = 0; k < g_npages; ++k)
		if (k == PAGE_ADDONS) {
			for (int r = 1; r <= ADDON_VIS; ++r) {
				const char *name =
					(const char *)GUEST_PTR(g_addon_str[r]);
				uint32_t layout = find_layout(name);
				if (!layout)
					add(LAYOUT_ADD, MGR, g_addon_layout[r]),
						layout = find_layout(name);
				title(layout, PAGES[k].str_title);
			}
		} else {
			uint32_t layout = find_layout(PAGES[k].name);
			if (!layout)
				add(LAYOUT_ADD, MGR, PAGES[k].layout),
					layout = find_layout(PAGES[k].name);
			title(layout, PAGES[k].str_title);
			for (int v = SCROLL_MIN;
			     k == PAGE_GAMEPAD && v < PAGES[k].nrows; ++v) {
				const char *name =
					(const char *)GUEST_PTR(g_gp.str[v]);
				uint32_t sl = find_layout(name);
				if (!sl)
					add(LAYOUT_ADD, MGR, g_gp.layout[v]),
						sl = find_layout(name);
				title(sl, PAGES[k].str_title);
			}
		}
	uint32_t adv = find_layout(ADV_NAME);
	if (!adv)
		add(LAYOUT_ADD, MGR, g_adv_guest), adv = find_layout(ADV_NAME);
	title(adv, g_adv_title);
	hide_apply();
	lobby_install();
}

/*
 * Config > Advanced: the list's layout and its handler (a Config page's, with
 * slots of its own) in its menu table entry, flagged like the game's Config
 * lists (Window's "conf5m").
 */
static int adv_setup(uint32_t page_vt)
{
	size_t n;
	uint8_t *l = adv_layout(&n);
	if (!l)
		return 0;
	g_adv_guest = gbytes(l, (uint32_t)n);
	free(l);
	g_adv_str = gstr(ADV_NAME);
	g_adv_help = gstr(
		"Display, graphics, shadows, lighting, atmosphere, water, the interface and addons.");
	g_adv_title = gstr("Advanced");
	uint32_t vt = gheap_alloc(4 * (VTBL_SLOTS + 1), 1);
	for (int i = 0; i < VTBL_SLOTS; ++i)
		wr32(vt + 4u * i, rd32(page_vt + 4u * i));
	wr32(vt + 4 * 3, thunk_for("modern", "adv_close"));
	wr32(vt + 4 * 4, thunk_for("modern", "adv_draw"));
	wr32(vt + 4 * 6, thunk_for("modern", "adv_input"));
	uint32_t global = gheap_alloc(4, 1), handler = gheap_alloc(0x60, 1);
	guest_thiscall(PAGE_CTOR, handler, 0, NULL);
	wr32(handler, vt);
	wr32(global, handler);
	uint8_t *e = GUEST_PTR(ADVANCED_ENTRY);
	memcpy(e, ADV_NAME, 16);
	memset(e + 16, 0, 16);
	wr32(ADVANCED_ENTRY + 0x20, global);
	wr32(ADVANCED_ENTRY + 0x24, 0x220000u);
	wr32(ADVANCED_ENTRY + 0x28, 0x810201u);
	return 1;
}

/* Returns 0 when this is not the build the addresses are for. */
static int setup(void)
{
	static const uint32_t CONFIG_KNOWN[7] = { FFXI_MODERN_CONFIG_SLOT0,
						  FFXI_MODERN_CONFIG_SLOT1,
						  0,
						  0,
						  FFXI_MODERN_CONFIG_SLOT4,
						  0,
						  FFXI_MODERN_CONFIG_SLOT6 };
	uint32_t cfg = rd32(CONFIG_INST);
	if (!cfg || rd32(cfg) != CONFIG_VTBL ||
	    rd32(PAGE_VTBL + 16) != FFXI_MODERN_CONFIG_SLOT4)
		return 0;
	for (int i = 0; i < 7; ++i)
		if (CONFIG_KNOWN[i] &&
		    rd32(CONFIG_VTBL + 4u * i) != CONFIG_KNOWN[i])
			return 0;
	g_npages = g_addons ? NPAGES : NPAGES - 1;
	for (size_t k = 0; k < sizeof SPARES / sizeof SPARES[0]; ++k)
		if (!guest_is(SPARES[k].at, SPARES[k].was, 16) ||
		    (SPARES[k].dup &&
		     !guest_is(SPARES[k].at - 0x2c, SPARES[k].was, 16)) ||
		    find_layout(SPARES[k].was))
			return 0;
	g_actions_ok =
		guest_is(ACTION_LISTS, ACTIONS_KNOWN, sizeof ACTIONS_KNOWN);
	g_help_ok = guest_is(WINDOW_HELP, WINDOW_HELP_KNOWN,
			     sizeof WINDOW_HELP_KNOWN) &&
		    rd32(WINDOW_HELP + sizeof WINDOW_HELP_KNOWN) == MGR;
	g_scroll_ok = guest_is(WINDOW_SCROLL, WINDOW_SCROLL_KNOWN,
			       sizeof WINDOW_SCROLL_KNOWN);
	if (!g_help_ok)
		fprintf(stderr,
			"[modern] window_help is not the function known: the help line waits for the cursor to move\n");
	if (!g_scroll_ok)
		fprintf(stderr,
			"[modern] window_scroll is not the function known: Config > Addons draws its own scroll bar\n");
	lists_fill();
	size_t csize;
	if (!build_sheet()) {
#ifdef FFXI_WII
		fprintf(stderr,
			"[modern] the menus' sprite sheet is over %u bytes (or has no room): no Config > Modern\n",
			SHEET_BYTES);
#else
		fprintf(stderr,
			"[modern] the menus' sprite sheet is over %zu bytes: no Config > Modern\n",
			sizeof S.p);
#endif
		return 0;
	}
	uint8_t *c = config_layout(&csize);
	if (!c) {
		fprintf(stderr,
			"[modern] the Config list in %s\\ROM\\119\\51.DAT is not the one known\n",
			g_game);
		return 0;
	}
	g_sheet_guest = gbytes(S.p, (uint32_t)S.n), g_nsprites = S.sprites;
	g_config_guest = gbytes(c, (uint32_t)csize),
	g_config_size = (uint32_t)csize;
	free(c);

	thunk_register(SHIMS);
	/* A page's handler: a Config page with our slots. */
	uint32_t vt = gheap_alloc(4 * (VTBL_SLOTS + 1), 1);
	for (int i = 0; i < VTBL_SLOTS; ++i)
		wr32(vt + 4u * i, rd32(PAGE_VTBL + 4u * i));
	wr32(vt + 4 * 1, thunk_for("modern", "page_open"));
	wr32(vt + 4 * 3, thunk_for("modern", "page_close"));
	wr32(vt + 4 * 4, thunk_for("modern", "page_draw"));
	wr32(vt + 4 * 6, thunk_for("modern", "page_input"));
	for (int k = 0; k < g_npages; ++k) {
		Page *p = &PAGES[k];
		size_t n;
		if (k == PAGE_ADDONS)
			for (int r = 1; r <= ADDON_VIS; ++r) {
				char name[17];
				SDL_snprintf(name, sizeof name,
					     "menu    addonw%02d", r);
				uint8_t *l = page_layout_rows(
					p, r, g_addon_panel[r], name, 1, &n);
				if (!l)
					return 0;
				g_addon_layout[r] = gbytes(l, (uint32_t)n),
				g_addon_size[r] = (uint32_t)n;
				g_addon_str[r] = gstr(name);
				free(l);
			}
		if (k ==
		    PAGE_GAMEPAD) /* a layout for each count of rows it may show (scroll_open) */
			for (int v = SCROLL_MIN; v < p->nrows; ++v) {
				char name[17];
				SDL_snprintf(name, sizeof name,
					     "menu    gamepd%02d", v);
				uint8_t *sl = scroll_layout(p, v, g_gp.panel[v],
							    name, &n);
				if (!sl)
					return 0;
				g_gp.layout[v] = gbytes(sl, (uint32_t)n),
				g_gp.size[v] = (uint32_t)n;
				g_gp.str[v] = gstr(name);
				free(sl);
			}
		uint8_t *l = page_layout(p, &n);
		if (!l)
			return 0;
		p->layout = gbytes(l, (uint32_t)n),
		p->layout_size = (uint32_t)n;
		free(l);
		p->str_name = gstr(p->name), p->str_title = gstr(p->title),
		p->str_config_help = gstr(p->config_help);
		for (int r = 0; r < p->nrows; ++r)
			p->str_help[r] = gstr(p->rows[r].help);
		if (k == PAGE_GAMEPAD) {
			g_pmap_help = gheap_alloc(PMAP_HELP_N, 1);
			SDL_strlcpy(
				(char *)GUEST_PTR(g_pmap_help),
				"Select, then push that stick. Backspace clears; left and right pick the axis.",
				PMAP_HELP_N);
			for (int c = 0; c < PADMAP_NCTL; ++c) {
				char prompt[160];
				SDL_snprintf(
					prompt, sizeof prompt,
					"%s Escape cancels; Backspace clears.",
					padmap_prompt(c));
				g_pmap_prompt[c] = gstr(prompt);
			}
			g_pmap_none = gstr(
				"No controller is connected: connect one, and it is taken in a moment.");
			g_pad_prompt = gstr(
				"Press the button for it on the controller. Escape cancels; Backspace clears.");
			g_pmap_missed = gstr("Cancelled: it is as it was.");
		}
		p->global = gheap_alloc(4, 1);
		p->handler = gheap_alloc(0x60, 1);
		guest_thiscall(PAGE_CTOR, p->handler, 0, NULL);
		wr32(p->handler, vt);
		wr32(p->global, p->handler);
	}
	/*
	 * The pages' menu table entry (open_page names it for each as it
	 * opens). Flagged like the Config pages, except for cancel, which the
	 * game handles by closing it.
	 */
	uint8_t *e = GUEST_PTR(PAGES_ENTRY);
	memcpy(e, PAGES[PAGE_DISPLAY].name, 16);
	memset(e + 16, 0, 16);
	wr32(PAGES_ENTRY + 0x20, PAGES[PAGE_DISPLAY].global);
	wr32(PAGES_ENTRY + 0x24, 0x20000u);
	wr32(PAGES_ENTRY + 0x28, PAGES[PAGE_DISPLAY].modes);
	if (!adv_setup(vt))
		return 0;

	/*
	 * The Config list's handler: a copy of its vtable, with select and draw
	 * ours.
	 */
	uint32_t cvt = gheap_alloc(4 * (VTBL_SLOTS + 1), 1);
	for (int i = 0; i < VTBL_SLOTS; ++i)
		g_config_slots[i] = rd32(CONFIG_VTBL + 4u * i),
		wr32(cvt + 4u * i, g_config_slots[i]);
	wr32(cvt + 4 * 4, thunk_for("modern", "config_draw"));
	wr32(cvt + 4 * 6, thunk_for("modern", "config_input"));
	wr32(cfg, cvt);
	g_hide_ready = 1;
	if (!g_actions_ok)
		fprintf(stderr,
			"[modern] the combat menu's lists are not the ones known: its items stay\n");
	fprintf(stderr,
		"[modern] Config > Modern ready (%d sprites, %zu bytes)\n",
		g_nsprites, S.n);
	lobby_setup();
	return 1;
}

/* Releases one of the game's COM objects (IUnknown::Release, stdcall). */
static void com_release(uint32_t o)
{
	if (o)
		guest_thiscall(rd32(rd32(o) + 8), 0, 1, (uint32_t[]){ o });
}

/*
 * Sets the menus to mw x mh. Remakes the menu target the game draws its
 * interface into at that size, as at its start (none when it matches the back
 * buffer, which then gets the interface directly). Updates the game's copies of
 * the size: the registry's, its scene's, and the menu manager's area, which its
 * windows are laid out and kept within.
 */
/*
 * Keeps open windows in place when the area grows from w0 x h0 by dw x dh. Each
 * moves as its layout anchors it on opening (its window block's +0x13: 1 right
 * edge, 2 bottom, 3 both, 0 top left). Its place as opened (+0x42..+0x48) and
 * its place now move alike. The manager's list: +0 the first node; a node has
 * +0 next, +0x10 its window, +0x14 set to skip.
 */
static void windows_follow(int w0, int h0, int w1, int h1)
{
	int dw = w1 - w0, dh = h1 - h0, n = 0;
	for (uint32_t node = rd32(MGR); node && n < 512;
	     node = rd32(node), ++n) {
		uint32_t win = rd32(node + 0x10);
		if (!win || rd8(node + 0x14))
			continue;
		uint32_t layout = rd32(win + 4),
			 parsed = layout ? rd32(layout + 8) : 0,
			 blk = parsed ? rd32(parsed) : 0;
		if (!blk)
			continue;
		int a = rd8(blk + 0x13);
		int x = (int16_t)rd16(win + 0x52),
		    y = (int16_t)rd16(win + 0x54), ax, ay;
		fprintf(stderr,
			"[modern] window %.16s: anchor %d at %d,%d, opened at %d,%d, block %d,%d, scaled %d\n",
			(const char *)GUEST_PTR(layout + 0x46), a, x, y,
			(int16_t)rd16(win + 0x42), (int16_t)rd16(win + 0x44),
			(int16_t)rd16(blk + 2), (int16_t)rd16(blk + 4),
			rd8(win + 0x99)); /* TODO: drop */
		if (rd8(win + 0x99)) {
			/*
			 * Laid out in proportion to the area (the lobby's
			 * backgrounds).
			 */
			ax = w0 ? x * w1 / w0 - x : 0,
			ay = h0 ? y * h1 / h0 - y : 0;
		} else if (!a &&
			   x == (int16_t)rd16(win + 0x42) + (w0 - 512) / 2 &&
			   y == (int16_t)rd16(win + 0x44) + (h0 - 448) / 2) {
			/*
			 * Centred as it opened (0x1011acc0: its place as opened
			 * plus half the area's room past 512 x 448).
			 */
			ax = (w1 - 512) / 2 - (w0 - 512) / 2,
			ay = (h1 - 448) / 2 - (h0 - 448) / 2;
			if (ax || ay)
				guest_thiscall(
					WIN_SETPOS, win, 2,
					(uint32_t[]){ (uint32_t)(x + ax),
						      (uint32_t)(y + ay) });
			continue;
		} else
			ax = a == 1 || a == 3 ? dw : 0,
			ay = a == 2 || a == 3 ? dh : 0;
		if (!ax && !ay)
			continue;
		for (int k = 0; k < 4; ++k)
			wr16(win + 0x42 + 2 * k,
			     (uint16_t)((int16_t)rd16(win + 0x42 + 2 * k) +
					(k & 1 ? ay : ax)));
		guest_thiscall(WIN_SETPOS, win, 2,
			       (uint32_t[]){ (uint32_t)(x + ax),
					     (uint32_t)(y + ay) });
	}
	/*
	 * Things that lay themselves out from the area only once: the logs'
	 * width (the Config chat width settings) and the help line's stretch.
	 */
	static const struct {
		uint32_t inst;
		int setting;
	} LOGS[] = { { LOG_INST, 0x9c }, { LOG2_INST, 0xc5 } };
	for (int i = 0; i < 2; ++i) {
		uint32_t h = rd32(LOGS[i].inst);
		if (!h || !rd32(h + 8))
			continue;
		uint32_t pct =
			guest_call(CONFIG_GET, 1,
				   (uint32_t[]){ (uint32_t)LOGS[i].setting });
		guest_thiscall(rd32(rd32(h) + 0x5c), h, 1, (uint32_t[]){ pct });
		guest_thiscall(LOG_FIT, h, 0, NULL);
	}
	/*
	 * The help line. Its open (0x1013a250) sizes it to its layout's width
	 * plus a share of the area past 512. That is measured from its width at
	 * the time, so it can't be run again. Instead we find the share from
	 * its width now and apply it to the new area.
	 */
	uint32_t help = rd32(HELP_INST), hw = help ? rd32(help + 8) : 0;
	uint32_t hl = hw ? rd32(hw + 4) : 0, hp = hl ? rd32(hl + 8) : 0,
		 hb = hp ? rd32(hp) : 0;
	if (hb && w0 > 0) {
		int x1 = (int16_t)rd16(hw + 0x3a),
		    y1 = (int16_t)rd16(hw + 0x3c),
		    x2 = (int16_t)rd16(hw + 0x3e),
		    y2 = (int16_t)rd16(hw + 0x40), lw = (int16_t)rd16(hb + 0xa);
		int width = (int)lroundf((float)(x2 - x1 - lw + 512) *
					 (float)w1 / (float)w0) +
			    lw - 512;
		if (width > 16)
			guest_thiscall(HELP_SETRECT, hw, 7,
				       (uint32_t[]){ (uint32_t)x1, (uint32_t)y1,
						     (uint32_t)width,
						     (uint32_t)(y2 - y1), 1, 0,
						     0 });
	}
}

static void menu_apply(int mw, int mh)
{
	uint32_t gfx = rd32(DISP_GFX), scene = rd32(DISP_SCENE);
	if (!gfx || !scene || mw < 64 || mh < 64)
		return;
	int bw = rd16(scene + 0x10), bh = rd16(scene + 0x12);
	int w0 = (int16_t)rd16(MGR + 0x80) - (int16_t)rd16(MGR + 0x7c),
	    h0 = (int16_t)rd16(MGR + 0x82) - (int16_t)rd16(MGR + 0x7e);
	if (mw == rd16(scene + 0x14) && mh == rd16(scene + 0x16) &&
	    (rd32(gfx + 0x1e0) != 0) == (mw != bw || mh != bh))
		return;
	com_release(rd32(gfx + 0x1e0)), com_release(rd32(gfx + 0x1e8));
	wr32(gfx + 0x1e0, 0), wr32(gfx + 0x1e8, 0);
	if (mw != bw || mh != bh) {
		/*
		 * The render target's out pointer. modern_frame makes room for
		 * it every 30 frames, and a window the compositor resizes at
		 * once (a phone's) brings display_apply here on the first
		 * frame.
		 */
		if (!g_scratch)
			g_scratch = gheap_alloc(64, 1);
		uint32_t tex =
			guest_thiscall(DISP_RT, gfx, 5,
				       (uint32_t[]){ (uint32_t)mw, (uint32_t)mh,
						     g_scratch + 48, 1, 0 });
		uint32_t depth =
			tex ? guest_thiscall(DISP_DEPTH, gfx, 2,
					     (uint32_t[]){ (uint32_t)mw,
							   (uint32_t)mh }) :
			      0;
		if (tex && depth)
			wr32(gfx + 0x1e0, tex), wr32(gfx + 0x1e8, depth);
		else {
			/*
			 * As the game does when it can't: draw the interface on
			 * the back buffer, at its size.
			 */
			com_release(tex), com_release(depth);
			mw = bw, mh = bh;
		}
	}
	wr32(DISP_MENU_W, (uint32_t)mw), wr32(DISP_MENU_H, (uint32_t)mh);
	wr16(scene + 0x14, (uint16_t)mw), wr16(scene + 0x16, (uint16_t)mh);
	wr16(MGR + 0x80, (uint16_t)mw), wr16(MGR + 0x82, (uint16_t)mh);
	windows_follow(w0, h0, mw, mh);
}

float modern_addon_scale(void)
{
	return g_addon_px < 0.5f ? 0.5f : g_addon_px > 4.0f ? 4.0f : g_addon_px;
}

void modern_window_size(int w, int h, int menu_w, int menu_h)
{
	w &= ~1, h &= ~1;
	if (w < 320 || h < 240 ||
	    (w == g_win_w && h == g_win_h && menu_w == g_menu_w &&
	     menu_h == g_menu_h))
		return;
	g_win_w = w, g_win_h = h;
	if (menu_w > 0 && menu_h > 0)
		menu_size(menu_w, menu_h, 1.0f, &g_menu_w,
			  &g_menu_h); /* in the interface's shape */
	else {
		float scale = g_scale.n ? g_scale.v[list_at(&g_scale)] : 1.0f;
		menu_size(w, h, scale, &g_menu_w, &g_menu_h);
	}
	g_display_live = 1; /* display_apply, after this frame's Present */
}

/*
 * Applies the window's mode and size between frames (after Present): the window
 * (user32), the back buffer (d3d8), then the game's own copies. Those are the
 * registry values it read at start, its graphics object's and first viewport
 * (made once at start), its scene's, and its device's present parameters.
 * Without a menu target (menus at the back buffer's size) the menus' size
 * follows. What the size decides at start (the menu target's size) stays until
 * the game restarts.
 */
static void display_apply(void)
{
	frametrace_presented(); /* the one hook after each present */
	uint32_t hwnd = g_display_live ? d3d8_window() : 0;
	if (!hwnd) /* nothing changed, or no device yet: kept for when there is one */
		return;
	g_display_live = 0;
	if (!FFXI_MODERN)
		return;
	int w = g_win_w, h = g_win_h, mw = g_menu_w, mh = g_menu_h;
	if (g_now_w) /* the size the window has already: the game drawn at it, the menus at the scale chosen */
	{
		w = g_now_w, h = g_now_h;
		menu_size(w, h, scale_now(), &mw, &mh);
	} else
		user32_set_window(hwnd, g_mode, w, h);
	if (!d3d8_resize((uint32_t)w, (uint32_t)h))
		return;
	wr32(DISP_WIN_W, (uint32_t)w), wr32(DISP_WIN_H, (uint32_t)h),
		wr32(DISP_MODE, (uint32_t)g_mode);
	uint32_t gfx = rd32(DISP_GFX), scene = rd32(DISP_SCENE),
		 dev = rd32(DISP_DEVICE);
	if (gfx) {
		wr32(gfx + 0x15c, (uint32_t)w), wr32(gfx + 0x160, (uint32_t)h);
		if (!rd8(gfx + 0x158))
			guest_thiscall(DISP_VIEWPORT, gfx, 0, NULL);
		else
			wr32(gfx + 0xa0, (uint32_t)w),
				wr32(gfx + 0xa4,
				     (uint32_t)
					     h); /* the screen's, under the others */
	}
	if (scene)
		wr16(scene + 0x10, (uint16_t)w),
			wr16(scene + 0x12, (uint16_t)h);
	if (dev)
		wr32(dev + 0xc, (uint32_t)w), wr32(dev + 0x10, (uint32_t)h),
			wr32(dev + 0x28, g_mode != 0);
	menu_apply(mw, mh);
	fprintf(stderr, "[modern] display now: mode %d, %dx%d, menus %dx%d%s\n",
		g_mode, w, h, mw, mh,
		g_now_w ? " (the window's size as the compositor keeps it)" :
			  "");
}

/*
 * user32_resize_hook: the compositor chose a size other than ours. Draw the
 * game at it from the next frame instead of stretching its picture.
 */
static void window_resized(uint32_t hwnd, int w, int h)
{
	uint32_t dev = d3d8_window();
	if (!dev ||
	    hwnd == dev) /* before the device: its window, made at the size the compositor keeps */
		g_now_w = w, g_now_h = h, g_display_live = 1;
}

/*
 * The game's own character shadows, Config > Shadows (option 58: 0 Normal, the
 * blob under each character; 1 Off; 2 High). Held at Off while the sun's
 * shadows are on and characters cast them. gameshadows decides the projected
 * one draw by draw (d3d8.c game_shadow_hidden): 0 auto, 1 always the game's, 2
 * never. Restored after two seconds without them (night, a Mog House, effects
 * off), so it doesn't flip every frame. The player's value is kept in
 * modern.cfg while held, because the game saves Off into cnf.dat at logout and
 * loads it with the character.
 */
static void game_shadows_follow(void)
{
	enum { SHADOWS = 58, OFF = 1 };
	static int idle;
	float mode = gfx_fx_get("gameshadows");
	int off = mode == 2.0f || (mode != 1.0f && gfx_sun_shadows_on());
	idle = off ? 0 : idle + 1;
	if (!off && (g_own_shadows < 0 || idle < 4))
		return;
	int cur = (int)guest_call(CONFIG_GET, 1, (uint32_t[]){ SHADOWS });
	if (cur < 0 || cur > 2) /* not yet: no config */
		return;
	int own = g_own_shadows;
	if (off && cur != OFF) {
		guest_call(CONFIG_SET, 2, (uint32_t[]){ SHADOWS, OFF });
		own = cur;
	} else if (!off) {
		if (cur == OFF)
			guest_call(CONFIG_SET, 2,
				   (uint32_t[]){ SHADOWS,
						 (uint32_t)g_own_shadows });
		own = -1;
	}
	if (own != g_own_shadows) {
		fprintf(stderr, "[modern] the game's shadows: %s\n",
			own >= 0 ? "off while the sun's are drawn" :
				   "the player's again");
		g_own_shadows = own, g_host_touched = 1;
		save();
	}
}

/*
 * The volumes shared with the launcher. The game keeps them per character in
 * cnf.dat and loads that file at login and at each zone change, without going
 * through CONFIG_SET. The Config menu's sliders do go through it, so the wrap
 * tells a player's change from a load: a change becomes modern.cfg's, and a
 * load is set back to modern.cfg's. The launcher writes the file while the
 * game runs, so it is read again when it changes.
 */
enum { VOLUME_IDS = 9 }; /* 9 sound effects, 10 music */
static const char *const VOLUME_KEYS[2] = { "effects_volume", "music_volume" };

static void volume_read(const char *path)
{
	char buf[64];

	for (int k = 0; k < 2; ++k) {
		long v = -1;

		if (cfg_value(path, VOLUME_KEYS[k], buf, sizeof(buf)))
			v = strtol(buf, NULL, 10);
		g_volume[k] = v >= 0 && v <= 100 ? (int)v : -1;
	}
}

#ifdef FFXI_WRAP_CONFIG_SET
static int g_volume_setting, g_volume_changed;
static SDL_Time g_volume_mtime;

static SDL_Time volume_file_time(const char *path)
{
	SDL_PathInfo info;

	return SDL_GetPathInfo(path, &info) ? info.modify_time : 0;
}

static void volume_wrap(Guest *g)
{
	uint32_t id = rt_arg(g, 0);
	int k = (int)id - VOLUME_IDS;

	rt_orig_config_set(g);
	if (g_volume_setting || k < 0 || k > 1)
		return;

	uint32_t eax = g->eax;
	int v = (int)guest_call(CONFIG_GET, 1, (uint32_t[]){ id });

	g->eax = eax;
	if (v >= 0 && v <= 100 && v != g_volume[k]) {
		g_volume[k] = v;
		g_volume_changed = 1;
	}
}

static void volume_follow(void)
{
	char path[1100];
	uint8_t b[8];
	uint64_t when;

	join(g_data_dir, "modern.cfg", path, sizeof(path));
	if (g_volume_changed) {
		g_volume_changed = 0;
		g_host_touched = 1;
		save();
		g_volume_mtime = volume_file_time(path);
		fprintf(stderr,
			"[modern] volumes from the game's Config: effects %d, music %d\n",
			g_volume[0], g_volume[1]);
	}

	SDL_Time t = volume_file_time(path);

	if (t != g_volume_mtime) {
		g_volume_mtime = t;
		volume_read(path);
	}
	/* Not in the world yet: the lobby has its own volume. */
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) < 8)
		return;
	for (int k = 0; k < 2; ++k) {
		uint32_t id = (uint32_t)(VOLUME_IDS + k);
		int cur = (int)guest_call(CONFIG_GET, 1, (uint32_t[]){ id });

		if (g_volume[k] < 0 || cur < 0 || cur > 100 ||
		    cur == g_volume[k])
			continue;
		g_volume_setting = 1;
		guest_call(CONFIG_SET, 2,
			   (uint32_t[]){ id, (uint32_t)g_volume[k] });
		g_volume_setting = 0;
		fprintf(stderr, "[modern] %s: %d -> %d (modern.cfg)\n",
			VOLUME_KEYS[k], cur, g_volume[k]);
	}
}
#endif

#ifdef FFXI_WII
/*
 * The PS2 client's limits (FFXI_PS2, on by default on the Wii): host64.c's
 * Data heap at the PS2's size, and the Config profile below.
 */
int xi_ps2_limits(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_PS2");

		on = !e || !*e || strcmp(e, "0") != 0;
	}
	return on;
}

int xi_chars_cap_mode(void)
{
	static int mode = -1;

	if (mode < 0) {
#if defined(FFXI_HOOK_CHARS_CAP) && defined(FFXI_CHARS_DRAWN)
		const char *e = getenv("FFXI_WII_CHARCAP");

		mode = e && *e ? atoi(e) : xi_ps2_limits();
		if (mode < 0 || mode > 2)
			mode = 0;
#else
		mode = 0;
#endif
	}
	return mode;
}

/*
 * The Config profile: the PS2 client's settings, or the nearest this client
 * has, set as the Config menu would after each zone-in and held for
 * FFXI_PS2_HOLD_SECS (120). The character's cnf.dat is read after the
 * defaults, so a value set in the lobby would not last. With FFXI_PS2 on:
 *   60 = 25   characters drawn, only with the character cap off
 *             (FFXI_WII_CHARCAP=0); with it on, host64.c's chars_cap sets
 *             the cap every frame and the profile leaves 60 alone
 *   62 = 10   draw distance
 *   63 = 1    footstep effects off
 *   200 = 0   the blur effect off (a full-screen pass)
 * FFXI_PS2_<id>=<v> sets another value, FFXI_PS2_<id>=- leaves one alone.
 * The game saves its values into cnf.dat at logout, so the character's own
 * values are kept in <data dir>/ps2-<character id>.cfg the first time one is
 * changed, and put back once the profile no longer sets that id.
 */
enum {
	PS2_IDS = 300,
};
static short g_ps2_want[PS2_IDS], g_ps2_own[PS2_IDS]; /* -1 none */
static unsigned char g_ps2_tries[PS2_IDS];
static int g_ps2_ready, g_ps2_wants;
static uint32_t g_ps2_player; /* whose g_ps2_own is (the zone-in's id) */

static void ps2_own_path(uint32_t player, char *path, size_t n)
{
	char name[32];

	snprintf(name, sizeof(name), "ps2-%08x.cfg", (unsigned int)player);
	join(g_data_dir, name, path, n);
}

static void ps2_own_save(void)
{
	char path[1100];
	int any = 0;
	FILE *f;

	ps2_own_path(g_ps2_player, path, sizeof(path));
	for (int i = 0; i < PS2_IDS; ++i)
		any |= g_ps2_own[i] >= 0;
	if (!any) {
		remove(path);
		return;
	}
	f = fopen(path, "w");
	if (!f) {
		fprintf(stderr, "[ps2] cannot write %s\n", path);
		return;
	}
	fprintf(f,
		"# the character's own Config values while the PS2 profile holds them\n");
	for (int i = 0; i < PS2_IDS; ++i)
		if (g_ps2_own[i] >= 0)
			fprintf(f, "%d=%d\n", i, g_ps2_own[i]);
	fclose(f);
}

static void ps2_own_load(uint32_t player)
{
	char path[1100], line[64];
	int id, v, any = 0;
	FILE *f;

	g_ps2_player = player;
	for (int i = 0; i < PS2_IDS; ++i)
		g_ps2_own[i] = -1;
	ps2_own_path(player, path, sizeof(path));
	f = fopen(path, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%d=%d", &id, &v) == 2 && id >= 0 &&
		    id < PS2_IDS && v >= 0 && v < 0x8000) {
			g_ps2_own[id] = (short)v;
			any = 1;
		}
	fclose(f);
	if (any)
		fprintf(stderr,
			"[ps2] the character's own Config values are kept in %s\n",
			path);
}

static void ps2_setup(void)
{
	char list[256];
	int o = 0;

	g_ps2_ready = 1;
	for (int i = 0; i < PS2_IDS; ++i)
		g_ps2_want[i] = g_ps2_own[i] = -1;
	if (xi_ps2_limits()) {
		g_ps2_want[60] = xi_chars_cap_mode() ? -1 : 25;
		g_ps2_want[62] = 10;
		g_ps2_want[63] = 1;
		g_ps2_want[200] = 0;
	}
	for (int i = 0; i < PS2_IDS; ++i) {
		char name[32];
		const char *v;

		snprintf(name, sizeof(name), "FFXI_PS2_%d", i);
		v = getenv(name);
		if (v)
			g_ps2_want[i] = (short)(*v && *v != '-' ? atoi(v) : -1);
	}
	for (int i = 0; i < PS2_IDS; ++i)
		if (g_ps2_want[i] >= 0 && o < (int)sizeof(list) - 16)
			o += snprintf(list + o, sizeof(list) - (size_t)o,
				      " %d=%d", i, g_ps2_want[i]);
	g_ps2_wants = o > 0;
	if (o)
		fprintf(stderr, "[ps2] the Config profile:%s\n", list);
}

static int config_get(int id)
{
	return (int)guest_call(CONFIG_GET, 1, (uint32_t[]){ (uint32_t)id });
}

/* Whether the game has its Config yet (setting 60 is in its range). */
static int config_there(void)
{
	int v = config_get(60);

	return v >= 25 && v <= 51;
}

/* A zone-in: whose it is, and whether anything is to set or put back. */
static int ps2_zone_in(const uint8_t *b)
{
	static int loaded;
	uint32_t player = (uint32_t)b[4] | (uint32_t)b[5] << 8 |
			  (uint32_t)b[6] << 16 | (uint32_t)b[7] << 24;
	int any = 0;

	memset(g_ps2_tries, 0, sizeof(g_ps2_tries));
	if (!loaded || player != g_ps2_player) {
		ps2_own_load(player);
		loaded = 1;
	}
	for (int i = 0; i < PS2_IDS; ++i)
		any |= g_ps2_own[i] >= 0;
	return g_ps2_wants || any;
}

/* One Config id brought to the profile's value; 1 when g_ps2_own changed. */
static int ps2_config_one(int id)
{
	int want = g_ps2_want[id], own = g_ps2_own[id], changed = 0;
	int target = want >= 0 ? want : own;
	int cur, got;

	if (want < 0 && own < 0)
		return 0;
	cur = config_get(id);
	if (cur == target) {
		if (want >= 0)
			return 0;
		g_ps2_own[id] = -1;
		return 1;
	}
	/* The game does not take it, or the player keeps changing it. */
	if (g_ps2_tries[id] >= 3)
		return 0;
	g_ps2_tries[id]++;
	if (want >= 0 && own < 0 && cur >= 0 && cur < 0x8000) {
		g_ps2_own[id] = (short)cur;
		changed = 1;
	}
	guest_call(CONFIG_SET, 2,
		   (uint32_t[]){ (uint32_t)id, (uint32_t)target });
	got = config_get(id);
	fprintf(stderr, "[ps2] config %d: %d -> %d%s\n", id, cur, got,
		got != target ? " (not taken: out of its range?)" :
		want < 0      ? " (the character's own again)" :
				"");
	if (want < 0 && got == target) {
		g_ps2_own[id] = -1;
		changed = 1;
	}
	return changed;
}

static void ps2_config_follow(void)
{
	static uint64_t zone_when, seen_ms;
	static int open;
	const char *h = getenv("FFXI_PS2_HOLD_SECS");
	uint64_t hold = (uint64_t)(h && *h ? atoi(h) : 120) * 1000u;
	uint64_t when = 0, now = SDL_GetTicks();
	uint8_t b[8];
	int own_changed = 0;

	if (!g_ps2_ready)
		ps2_setup();
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) < 8)
		return;
	if (when != zone_when) {
		zone_when = when;
		seen_ms = now;
		open = ps2_zone_in(b);
	}
	if (!open || now - seen_ms < 2000)
		return;
	if (now - seen_ms > hold) {
		open = 0;
		return;
	}
	if (!config_there())
		return;
	for (int id = 0; id < PS2_IDS; ++id)
		own_changed |= ps2_config_one(id);
	if (own_changed)
		ps2_own_save();
}

/*
 * levers.inc's Config levers. A lever's value becomes the profile's, so it
 * is held after each zone-in too.
 */
static int config_ready(void)
{
	return config_there() && g_ps2_player;
}

int xi_config_get(int id)
{
	if (!FFXI_MODERN || id < 0 || id >= PS2_IDS || !config_ready())
		return -1;
	return config_get(id);
}

int xi_config_want(int id)
{
	if (!FFXI_MODERN || id < 0 || id >= PS2_IDS)
		return -1;
	if (!g_ps2_ready)
		ps2_setup();
	return g_ps2_want[id];
}

int xi_config_lever(int id, int v)
{
	int cur, own, target, got;

	if (!FFXI_MODERN || id < 0 || id >= PS2_IDS || v >= 0x8000)
		return -2;
	/*
	 * game_shadows_follow holds 58 at Off while the host draws the sun's
	 * shadows, and would take the lever's value for the player's own.
	 */
	if (id == 58 && v >= 0) {
		float mode = gfx_fx_get("gameshadows");

		if (mode == 2.0f || (mode != 1.0f && gfx_sun_shadows_on())) {
			fprintf(stderr,
				"[ps2] config 58: not a lever while the sun's shadows are drawn\n");
			return -2;
		}
	}
	if (!g_ps2_ready)
		ps2_setup();
	g_ps2_want[id] = (short)(v < 0 ? -1 : v);
	if (v >= 0)
		g_ps2_wants = 1;
	if (!config_ready())
		return -1;
	cur = config_get(id);
	own = g_ps2_own[id];
	target = v >= 0 ? v : own;
	if (target < 0 || cur == target) {
		if (v < 0 && own >= 0) {
			g_ps2_own[id] = -1;
			ps2_own_save();
		}
		return 0;
	}
	if (v >= 0 && own < 0 && cur >= 0 && cur < 0x8000) {
		g_ps2_own[id] = (short)cur;
		ps2_own_save();
	}
	guest_call(CONFIG_SET, 2,
		   (uint32_t[]){ (uint32_t)id, (uint32_t)target });
	got = config_get(id);
	fprintf(stderr, "[ps2] config %d: %d -> %d (a lever%s)%s\n", id, cur,
		got, v < 0 ? ": the character's own again" : "",
		got != target ? " (not taken: out of its range?)" : "");
	if (got != target)
		return -2;
	if (v < 0) {
		g_ps2_own[id] = -1;
		ps2_own_save();
	}
	return 0;
}
#endif
void modern_frame(void)
{
	static int state; /* 0 waiting for the menus, 1 in, -1 not this build */
	static unsigned frames;
	if (state == 2 &&
	    SDL_GetAtomicInt(&g_gp_want)) /* the touch controls' Pad */
	{
		SDL_SetAtomicInt(&g_gp_want, 0);
		if (!g_gp_open)
			open_page(PAGE_GAMEPAD);
	}
#ifdef FFXI_WII
	if (state < 0 || ++frames % 30)
		return;
	if (FFXI_MODERN)
		ps2_config_follow();
	if (!g_scratch)
		g_scratch = gheap_alloc(64, 1);
#else
	if (state < 0 || ++frames % 30)
		return;
	if (!g_scratch)
		g_scratch = gheap_alloc(64, 1);
#endif
	if (frames == 30)
		quality_fill();
	if (state == 0) {
		/*
		 * Without this build's addresses there is nothing to call. A
		 * wrong address need not even be a function (FATAL: no
		 * translation).
		 */
		if (!FFXI_MODERN) {
			fprintf(stderr,
				"[modern] build %s has no menu addresses (recomp/meta/builds.json): no Config > Modern\n",
				FFXI_BUILD);
			state = -1;
			return;
		}
		/*
		 * The menus are in once the Config list's layout is, or the
		 * lobby's Config window's.
		 */
		if (!find_layout(CONFIG_NAME) && !find_layout(LOBBY_NAME))
			return;
#ifdef FFXI_WII
		int ok = setup();

		sheet_done();
		if (!ok) {
			fprintf(stderr,
				"[modern] this build's menus are not the ones known: no Config > Modern\n");
#else
		if (!setup()) {
			fprintf(stderr,
				"[modern] this build's menus are not the ones known: no Config > Modern\n");
#endif
			state = -1;
			return;
		}
		state = 1;
	}
	if (frames % 120 == 0 || state == 1) {
		install();
		state = 2;
		SDL_SetAtomicInt(&g_menus_in, 1);
	}
	game_shadows_follow();
#ifdef FFXI_WRAP_CONFIG_SET
	volume_follow();
#endif
}

void modern_init(const ModernSetup *setup)
{
	g_setup = *setup;
	d3d8_set_after_present(display_apply);
	user32_resize_hook = window_resized;
	SDL_strlcpy(g_game, setup->game ? setup->game : "", sizeof g_game);
	if (setup->data_dir)
		SDL_strlcpy(g_data_dir, setup->data_dir, sizeof g_data_dir);
	else {
		/* The sign-in screen's default. */
		char *pref = SDL_GetPrefPath(XI_PREF_ORG, XI_PREF_APP);
		SDL_strlcpy(g_data_dir, pref ? pref : "", sizeof g_data_dir);
		SDL_free(pref);
	}
	g_ui_aspect = user32_ui_aspect();
	if (setup->settings_reg)
		SDL_strlcpy(g_settings_reg, setup->settings_reg,
			    sizeof g_settings_reg);
	g_win_w = settings_dword("0001", 1280),
	g_win_h = settings_dword("0002", 720);
	g_bg = settings_dword("0003", 4096);
	g_mode = settings_dword("0034", 1);
	g_menu_w = settings_dword("0037", g_win_w),
	g_menu_h = settings_dword("0038", g_win_h);
	char path[1100], buf[64];
	join(g_data_dir, "modern.cfg", path, sizeof path);
	padmap_init(
		g_data_dir); /* the controllers' own mappings (Config > Gamepad's Sticks) */
	user32_key_filter = pmap_key;
	if (!setup->fps_given && setup->fps_divisor &&
	    cfg_value(path, "fps_divisor", buf, sizeof buf)) {
		long d = strtol(buf, NULL, 10);
		if ((d >= 1 && d <= 4) || (d == 0 && frame_supported()))
			*setup->fps_divisor = (uint32_t)d;
		if (*setup->fps_divisor == 0 && setup->fps_limit &&
		    cfg_value(path, "fps_limit", buf, sizeof buf)) {
			long n = strtol(buf, NULL, 10);
			*setup->fps_limit = n >= 30 && n <= 1000 ? (uint32_t)n :
								   0u;
		}
	}
	g_ui_scale = saved_ui_scale(path);
	if (!setup->ui_aspect_given &&
	    cfg_value(path, "ui_aspect", buf, sizeof buf)) {
		float v = (float)atof(buf);
		if (v == 0.0f || (v >= 0.5f && v <= 8.0f))
			g_ui_aspect = v, user32_set_ui_aspect(v);
	}
	if (cfg_value(path, "hide", buf, sizeof buf)) {
		g_hide = (unsigned)strtoul(buf, NULL, 10) & ((1u << NHIDE) - 1);
		if (g_hide >> HIDE_OLD_MAGIC_TRUST & 1)
			g_hide = (g_hide & ~(1u << HIDE_OLD_MAGIC_TRUST)) |
				 1u << HIDE_TRUST;
	}
	if (!setup->nameplates_given && setup->nameplate_fix &&
	    cfg_value(path, "nameplates", buf, sizeof buf))
		*setup->nameplate_fix = atoi(buf) != 0;
	float sx, sy;
	if (!setup->nameplates_given && setup->nameplate_sx &&
	    cfg_value(path, "nameplate_scale", buf, sizeof buf) &&
	    sscanf(buf, "%fx%f", &sx, &sy) == 2 && sx >= 0.25f && sx <= 4.0f &&
	    sy >= 0.25f && sy <= 4.0f)
		*setup->nameplate_sx = sx, *setup->nameplate_sy = sy;
	if (cfg_value(path, "cmd_ctrl", buf, sizeof buf))
		user32_set_cmd_as_ctrl(atoi(buf) != 0);
	/* FFXI_HIRES_GLYPHS=0 wins over the file, for a run */
	if (cfg_value(path, "hires_glyphs", buf, sizeof(buf)) &&
	    !getenv("FFXI_HIRES_GLYPHS"))
		d3d8_set_hires_glyphs(atoi(buf) != 0);
	if (cfg_value(path, "addon_scale", buf, sizeof buf)) {
		float v = strtof(buf, NULL);
		if (v >= 0.5f && v <= 4.0f)
			g_addon_px = v;
	}
	if (cfg_value(path, "game_shadows", buf, sizeof buf)) {
		long v = strtol(buf, NULL, 10);
		if (v == 0 || v == 2)
			g_own_shadows = (int)v;
	}
	volume_read(path);
#ifdef FFXI_WRAP_CONFIG_SET
	g_volume_mtime = volume_file_time(path);
	if (FFXI_MODERN)
		rt_wrap_config_set = volume_wrap;
#endif
}

/*
 * /menu set and /menu dump (host/addons/cmd.c): the Config rows as a test
 * drives them, with no screen. A row's own rules run (Overall Quality,
 * Renderer), unlike /fx set.
 */
int modern_menu_set(const char *key, float v)
{
	for (int p = 0; p < NPAGES; ++p) {
		if (PAGES[p].rows == ADDON_ROWS)
			continue;
		for (int i = 0; i < PAGES[p].nrows; ++i) {
			const Row *r = &PAGES[p].rows[i];

			if (r->kind == HEADER || strcmp(r->key, key))
				continue;
			set(r, v);
			save();
			return 1;
		}
	}
	return 0;
}

void modern_menu_dump(void)
{
	for (int p = 0; p < NPAGES; ++p) {
		const char *head = PAGES[p].title;

		if (PAGES[p].rows == ADDON_ROWS)
			continue;
		for (int i = 0; i < PAGES[p].nrows; ++i) {
			const Row *r = &PAGES[p].rows[i];
			int o = r->kind == HEADER ? -1 : option(r);
			char shown[32];

			if (r->kind == HEADER) {
				head = r->label;
				continue;
			}
			if (o >= 0 && r->nopt)
				SDL_strlcpy(shown, r->opt[o], sizeof(shown));
			else if (r->kind == CHOICE || r->kind == TOGGLE)
				SDL_strlcpy(shown, "none", sizeof(shown));
			else
				snprintf(shown, sizeof(shown), "%g",
					 (double)get(r));
			fprintf(stderr, "[modern] menu: %s > %s = %s (%s=%g)\n",
				head, r->label, shown, r->key, (double)get(r));
		}
	}
}
