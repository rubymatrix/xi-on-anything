/*
 * Sizes the game for its screen on iOS and Android
 * (docs/platforms/ios-dev.md). The back buffer uses the safe area's
 * pixels within a pixel budget. The interface uses about ui_points points
 * per pixel, between 640x480 and 1200 lines (the web port's rule,
 * platforms/web/hud.js). The game is presented into the safe area.
 */
#pragma once

typedef struct DisplayIn {
	int win_w, win_h; /* the window, in points */
	float density; /* pixels per point */
	int safe_x, safe_y, safe_w, safe_h; /* the safe area, in points */
	float ui_points; /* points per interface pixel the player wants */
	double max_pixels; /* the back buffer's budget */
	float ui_scale; /* buffer pixels per UI pixel; 0 for the fit */
} DisplayIn;

typedef struct DisplayOut {
	int w, h; /* the back buffer */
	int menu_w, menu_h; /* the interface */
	int rect_x, rect_y, rect_w,
		rect_h; /* where it is presented, in the drawable's pixels */
} DisplayOut;

/* The sizes for a screen (no SDL: tests/host/display_fit_test.c). */
void display_policy(const DisplayIn *in, DisplayOut *out);

/*
 * Takes the sign-in window and writes the game's first size to the
 * registry before the game reads it: 0001/0002 the back buffer, 0037/0038
 * the interface. Uses the UI Scale saved in data_dir's modern.cfg, if the
 * player picked one.
 */
void display_fit_start(void *sdl_window, const char *data_dir);
/*
 * Called each frame from host64's present hook. When the window size or
 * safe area changes, it resizes the game (modern_window_size), presents
 * it into the safe area and maps the pointer to match.
 */
void display_fit_frame(void);
/*
 * Sets the player's UI Scale (Config > Display). It overrides the fit's
 * interface size. 0 uses the fit. display_fit_start reads the saved value
 * from modern.cfg.
 */
void display_fit_scale(float scale);
