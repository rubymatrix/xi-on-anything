/*
 * What switch_main.c tells sdl_nx.c (the Switch's stand-in for SDL3), as
 * uwp_bridge.h does for the Xbox app and web_bridge.h for the browser shell.
 */
#pragma once

/*
 * The screen size in pixels: 1280x720 handheld, 1920x1080 docked. A change
 * while the game runs becomes a window size event.
 */
void nx_set_view_size(int w, int h);

/* The face buttons: 0 Nintendo's (A confirms, B cancels), 1 Xbox's by position (B, the bottom one, confirms). */
void nx_set_layout(int xbox);

/*
 * Where the picture is on the screen, in screen pixels: all of it, or the
 * middle for a 4:3 resolution (gfx_gl.c's present). Touches are mapped
 * through it.
 */
void nx_present_rect(int x, int y, int w, int h);

/* Whether the system has asked the game to close (the player closed it from the HOME menu). */
int nx_exit_requested(void);
