/*
 * Config > Advanced (modern.c). Adds pages to the game's own Config menu:
 * Display, Graphics, Lighting, Atmosphere, Interface and Addons. The game's
 * menu code draws and runs them (window, cursor, sounds, open and close
 * effects). They switch this port's additions: the back ends' scene effects,
 * draw distance, frame rate, interface shape and nameplates. They also show or
 * hide items of the game's own menus, at once or when the menu next opens.
 */
#pragma once

#include <stdint.h>

#include "guest.h"

typedef struct ModernSetup {
	const char *
		game; /* the game folder as the game sees it: menu DAT source */
	const char *
		data_dir; /* modern.cfg's folder: frame rate, UI shape, menus */
	uint32_t *fps_divisor; /* host64's: 1 is 60 fps, 2 is 30 */
	int fps_given,
		ui_aspect_given; /* from the command line: cfg won't override */
	const char *
		settings_reg; /* Config > Display's regs (0001-0004, 0037/38) */
	int *nameplate_fix; /* host64's: 1 keeps overhead names 4:3, 0 game's */
	float *nameplate_sx,
		*nameplate_sy; /* nameplate width and height scale */
	int nameplates_given; /* --nameplates or --nameplate-scale were given */
	void (*fps_chosen)(
		void); /* host64's: player picked a rate, even the shown one */
	uint32_t *fps_limit; /* host64's: fps cap at divisor 0; 0 is no cap */
} ModernSetup;

/* Reads modern.cfg. The command line wins over it. */
void modern_init(const ModernSetup *setup);
/*
 * Called from the Present hook on the game's thread. Adds the items and pages
 * to the game's menus once its menu data is loaded, and again if it reloads.
 */
void modern_frame(void);
#ifdef FFXI_WII

/* FFXI_PS2: the PS2 client's limits as the defaults (on unless 0). */
int xi_ps2_limits(void);
/*
 * FFXI_WII_CHARCAP: host64.c's character cap. 0 off (Config 60 as the
 * profile sets it), 1 the pager's pressure, 2 the PS2's rule on the Data
 * heap. 1 with FFXI_PS2 on, and 0 in builds without the hook.
 */
int xi_chars_cap_mode(void);
/*
 * levers.inc's Config levers, on the game's thread. xi_config_get returns
 * the game's value of Config id, or -1 before there is a Config.
 * xi_config_lever sets it as the Config menu would and has the PS2 profile
 * hold it (v < 0 lets go and puts the character's own value back). It
 * returns 0 when done, -1 when not yet (set at the next zone-in), -2 when
 * refused. xi_config_want returns the value the profile holds id at, or -1.
 */
int xi_config_get(int id);
int xi_config_lever(int id, int v);
int xi_config_want(int id);
#endif

/*
 * The window has a new size (in the browser: the page was resized). menu_w and
 * menu_h are the menus' size for it, or 0 for the window's size over the UI
 * scale. Applied between frames, as when Config > Display picks a size.
 */
void modern_window_size(int w, int h, int menu_w, int menu_h);
/* The UI Scale the player picked, from data_dir's modern.cfg. 0 if none. */
float modern_saved_ui_scale(const char *data_dir);

/*
 * Config > Interface > Addons: back buffer pixels per addon pixel. Addons draw
 * in their own pixels and are told the screen size in them (the back buffer's
 * size over this). The overlay scales them up as it draws. Separate from the
 * game's UI Scale. 1 unless the player chose another.
 */
float modern_addon_scale(void);

/*
 * Config > Addons: the addon host's installed addons, one row each
 * (host/addons/manage.c). Every call is on the game's thread.
 */
typedef struct ModernAddons {
	int (*scan)(void); /* reads the folders again; returns the count */
	const char *(*name)(int i); /* sorted by name, ignoring case */
	const char *(*kind)(int i); /* "xi", "Ashita", "Windower" */
	int (*is_new)(int i); /* installed since the page last closed */
	int (*get)(int i); /* on, or asked to be */
	void (*set)(
		int i,
		int on); /* loads or unloads on the next frame, and remembers it */
	void (*seen)(void); /* the page closed: clears every is_new */
} ModernAddons;

/*
 * Call before the menus are added (the first modern_frame). If ops is NULL or
 * this is never called, there is no Addons page.
 */
void modern_set_addons(const ModernAddons *ops);

/*
 * Opens Config > Gamepad at the next frame, over whatever is up. For the touch
 * controls' Pad. Any thread. Does nothing before the game's menus are in (the
 * sign-in screen).
 */
void modern_open_gamepad(void);

/*
 * Tests' hold on Config's rows (/menu). modern_menu_set sets the first row
 * with that key as the menu would, then saves; 0 if no row has it.
 * modern_menu_dump logs every row's shown choice and value.
 */
int modern_menu_set(const char *key, float v);
void modern_menu_dump(void);

/*
 * The Gamepad window: Config > Gamepad's rows in the overlay
 * (host/addons/gui.cpp). F12 opens it on a client without Config > Advanced
 * (the 2009 one). Game thread only.
 */
int modern_pad_window(void); /* nonzero while it is up */
void modern_pad_window_set(int open);
void modern_pad_window_frame(void); /* each frame it is up, before drawing */
/*
 * Row i, from 0. Returns its label, or NULL past the last row. kind is 0 for a
 * heading, 1 for a game function (its button), 2 for a stick axis (the
 * controller's own, host/padmap.c). help gets the row's help line.
 */
const char *modern_pad_row(int i, int *kind, const char **help);
int modern_pad_choices(int i);
const char *modern_pad_choice(int i, int c);
int modern_pad_get(int i);
void modern_pad_set(int i, int choice); /* written and applied at once */
void modern_pad_record(
	int i); /* the next button or stick push becomes row i; -1 stops */
int modern_pad_recording(void); /* the row being recorded, or -1 */
const char *modern_pad_device(void); /* the controller's name, NULL with none */

/* The game's Config setter, wrapped to follow its volumes (modern.c). */
extern GuestFn rt_wrap_config_set;
extern const GuestFn rt_orig_config_set;
