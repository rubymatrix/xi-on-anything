/*
 * The Wii launcher's logic, with no libogc calls, so a host test can drive
 * it. It reads and writes settings.ini, runs the menu and its on-screen
 * keyboard as a state machine (presses in, settings and an action out),
 * makes the game's arguments from the settings, and checks the game's DOL
 * and gives it a command line before the launcher jumps to it.
 *
 * The launcher is its own program, the card's boot.dol (launcher_main.c).
 * launcher_wii.c draws its menus with GX.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* ---- The settings ---- */

enum {
	XI_LS_HORIZON = 0, /* HorizonXI, with LandSandBoat's sign-in */
	XI_LS_CUSTOM = 1 /* a server of the player's own: host */
};

enum {
	XI_LW_FOLLOW = 0, /* FFXI_WII_WIDESCREEN unset: Wii Settings decide */
	XI_LW_43 = 1, /* FFXI_WII_WIDESCREEN=0 */
	XI_LW_169 = 2 /* FFXI_WII_WIDESCREEN=1 */
};

#define XI_L_HORIZON_HOST "play.horizonxi.com"
#define XI_L_GAME_SD "sd:/xi/FINAL FANTASY XI"
#define XI_L_GAME_USB "usb:/xi/FINAL FANTASY XI"
#define XI_L_PATH 128
#define XI_L_NAME 64
#define XI_L_EXTRA 1024

struct XiLSettings {
	int server; /* XI_LS_* */
	/* 0, the default, never writes the password to the card. */
	int remember;
	int wide; /* XI_LW_* */
	char host[XI_L_PATH];
	char user[XI_L_NAME];
	char pass[XI_L_NAME];
	char game[XI_L_PATH];
	/* Empty: "data" beside the game folder (sd:/xi/data). */
	char data_dir[XI_L_PATH];
	/* Lines with keys the launcher does not own, written back as read. */
	char extra[XI_L_EXTRA];
};

void xi_ls_default(struct XiLSettings *s);
/* settings.ini's text into s, over s's defaults. */
void xi_ls_parse(struct XiLSettings *s, const char *text);
/*
 * s as settings.ini's text. Returns its length. When cap is too small, the
 * output is cut and the return is the length it needs.
 */
size_t xi_ls_write(const struct XiLSettings *s, char *out, size_t cap);
void xi_ls_data_dir(const struct XiLSettings *s, char *out, size_t cap);
const char *xi_ls_host(const struct XiLSettings *s);
/* The Wii's game settings, wii.reg beside the game folder (sd:/xi/wii.reg). */
void xi_ls_reg_path(const struct XiLSettings *s, char *out, size_t cap);
/*
 * The game's arguments as a network boot gives them: --game, --data-dir,
 * --reg-final (only when reg_final is not NULL, so the caller has seen the
 * file), --server, --user, --pass, then FFXI_WII_WIDESCREEN=0 or 1 unless
 * Wii Settings decide. The pointers point into buf. Returns their number,
 * or -1 if buf or argv is too small.
 */
int xi_ls_args(const struct XiLSettings *s, const char *reg_final,
	       const char **argv, int max, char *buf, size_t cap);

/*
 * The game's full arguments: the launcher's own (a network boot's net= and
 * run=, variables, meta.xml's) passed on without the launcher-only ones,
 * then xi_ls_args'. Pointers into in or buf. Returns their number, or -1 if
 * out or buf is too small.
 */
int xi_l_game_args(int argc, char *const *in, const struct XiLSettings *s,
		   const char *reg_final, const char **out, int max, char *buf,
		   size_t cap);
/*
 * An argument for the launcher, not the game: FFXI_WII_LAUNCHER=...,
 * FFXI_WII_UPDATE...=... or FFXI_WII_GAME_DOL=....
 */
int xi_l_own_arg(const char *a);
/* FFXI_WII_LAUNCHER=0: no menu, start the game with settings.ini's settings. */
int xi_l_menu_wanted(int argc, char *const *argv);

/*
 * ---- The game's DOL ----
 *
 * The launcher reads the game's DOL into MEM2 and starts it as the resident
 * loader does: go.S copies the sections into place from the top of MEM1 and
 * jumps. Big-endian fields go byte by byte, so the host test runs on either
 * byte order.
 */
#define XI_DOL_ARGS_AT 0x817E0000u /* the command line; the loader's too */
#define XI_DOL_ARGS_ROOM 0x8000u
#define XI_DOL_GO_AT 0x817F0000u /* where go.S runs */
#define XI_DOL_GO_ROOM 0x1000u
/*
 * NULL when the DOL (size bytes, copied at copy_at) can start: every section
 * inside the file and in memory (MEM1 from 0x80003400 up to the command line,
 * or MEM2), clear of the copy, go.S and the resident loader's area. Otherwise
 * the reason.
 */
const char *xi_dol_check(const uint8_t *dol, uint32_t size, uint32_t copy_at);
/*
 * The command line as the Homebrew Channel gives it: each argument ended by
 * a 0, argv[0] the program's path. Returns the bytes used, or 0 if it does
 * not fit in cap.
 */
uint32_t xi_dol_cmdline(char *line, uint32_t cap, int argc,
			const char *const *argv);
/*
 * Writes line_at and used into the DOL's argument block, which libogc's crt0
 * keeps after the entry's first word ('_arg', then the magic, the line's
 * address and length, read by __CheckARGV). Returns 0 if the DOL has none.
 */
int xi_dol_put_args(uint8_t *dol, uint32_t size, uint32_t line_at,
		    uint32_t used);
uint32_t xi_dol_entry(const uint8_t *dol);

/* ---- The controls ---- */

enum {
	XI_LI_UP = 1 << 0,
	XI_LI_DOWN = 1 << 1,
	XI_LI_LEFT = 1 << 2,
	XI_LI_RIGHT = 1 << 3,
	XI_LI_A = 1 << 4,
	XI_LI_B = 1 << 5,
	XI_LI_PLUS = 1 << 6, /* the keyboard's Done */
	XI_LI_MINUS = 1 << 7, /* the keyboard's Shift */
	XI_LI_HOME = 1 << 8,
};
#define XI_LI_DIRS (XI_LI_UP | XI_LI_DOWN | XI_LI_LEFT | XI_LI_RIGHT)

/*
 * Remote 1's held word as the launcher's buttons. WPAD keeps the Remote's
 * buttons in the low half and the Classic Controller's in the high half.
 * lang and lmag are the Classic's left stick: degrees clockwise from up,
 * and 0..1. The Remote is held pointing at the TV, so its D-pad maps as is.
 * The Classic's X is Shift (-) and Y is Done (+).
 */
uint32_t xi_l_buttons(uint32_t wpad_held, int classic, float lang, float lmag);

/*
 * Held buttons into presses: a press when a button goes down. Held
 * directions repeat after XI_LI_REPEAT_FIRST frames, then every
 * XI_LI_REPEAT_NEXT.
 */
#define XI_LI_REPEAT_FIRST 20
#define XI_LI_REPEAT_NEXT 5
struct XiLRepeat {
	uint32_t held;
	int frames;
};

uint32_t xi_l_presses(struct XiLRepeat *r, uint32_t held);

/* ---- The menu ---- */

enum {
	XI_LR_PLAY,
	XI_LR_SERVER,
	XI_LR_HOST,
	XI_LR_USER,
	XI_LR_PASS,
	XI_LR_REMEMBER,
	XI_LR_WIDE,
	XI_LR_GAME,
	XI_LR_UPDATE, /* disabled when the updater is not linked */
	XI_LR_EXIT,
	XI_LR_COUNT
};

enum { XI_LSCR_MENU, XI_LSCR_KEYBOARD };

enum {
	XI_LA_NONE,
	/* Start the game with xi_ls_args, saving changed settings first. */
	XI_LA_PLAY,
	XI_LA_EXIT, /* back to the loader */
	XI_LA_UPDATE, /* the updater's screen */
};

/* The keyboard: XI_LK_ROWS rows of XI_LK_COLS keys in three layouts. */
#define XI_LK_ROWS 4
#define XI_LK_COLS 10
/* The row of special keys under them. */
enum {
	XI_LK_SHIFT,
	XI_LK_SYMBOLS,
	XI_LK_SPACE,
	XI_LK_DELETE,
	XI_LK_DONE,
	XI_LK_SPECIALS
};
extern const char xi_lk_layouts[3][XI_LK_ROWS][XI_LK_COLS + 1];
extern const char *const xi_lk_special_names[XI_LK_SPECIALS];

/*
 * The screen's layout in the launcher's 640 x 480 column. launcher_wii.c
 * draws at these, and the pointer hits them.
 */
#define XI_LM_TOP 104 /* the menu's first row */
#define XI_LM_PITCH 30 /* its rows' spacing */
#define XI_LM_X0 40
#define XI_LM_X1 600
#define XI_LK_X 45 /* the keyboard's keys */
#define XI_LK_Y 196
#define XI_LK_W 55
#define XI_LK_H 44

struct XiLauncher {
	struct XiLSettings s;
	int screen; /* XI_LSCR_* */
	int cursor; /* the menu's row */
	int dirty; /* the settings differ from the card's copy */
	int have_usb; /* usb: is mounted, the game folder's other place */
	int have_update; /* the updater is linked */
	/*
	 * Play asked for something missing (account, password, host): go on
	 * to start the game once the keyboard is done.
	 */
	int playing;
	/* The keyboard's state. */
	int kfield; /* the row being edited */
	int krow, kcol, klayout;
	char ktext[XI_L_PATH];
	int kmax; /* ktext's room, with the NUL */
	/* The pointer's last place: it moves the cursor only when it moves. */
	int lptr, lpx, lpy;
};

void xi_l_init(struct XiLauncher *l, const struct XiLSettings *s, int have_usb,
	       int have_update);
/*
 * One frame: the presses from xi_l_presses and the pointer (ptr: on the
 * screen, at px, py in the 640 x 480 column). Returns an XI_LA_* action.
 */
int xi_l_step(struct XiLauncher *l, uint32_t pressed, int ptr, int px, int py);

/* A row's label, its value (may be empty), and whether it can be chosen. */
const char *xi_l_row_label(int row);
void xi_l_row_value(const struct XiLauncher *l, int row, char *out, size_t cap);
int xi_l_row_enabled(const struct XiLauncher *l, int row);
/* The keyboard's heading for the row being edited, and whether it hides it. */
const char *xi_l_field_prompt(int row);
int xi_l_field_secret(int row);
/*
 * What is under the pointer. xi_l_menu_hit: a menu row, or -1.
 * xi_l_key_hit: a key as row * XI_LK_COLS + col, a special key as
 * XI_LK_ROWS * XI_LK_COLS + i, or -1.
 */
int xi_l_menu_hit(int px, int py);
int xi_l_key_hit(int px, int py);
/* A special key's x and width. */
void xi_l_special_rect(int i, int *x, int *w);
