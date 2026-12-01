/*
 * The interface's sprites and glyphs as native writers (wraps ui_sprite,
 * ui_build, ui_build2, ui_glyph, ui_scaled): they write their vertices and set
 * device state through d3d8.c's d3d8_ui_* entries, joining FFXI_UI_BATCH's
 * batch on an incremental key. FFXI_UI_PKT=1 or the lever turns it on (2 also
 * checks the key against the full compare at every quad); FFXI_UI_PKT_DRY=1
 * runs the game's function and the native plan and compares. Off by default.
 */
#pragma once

#include "guest.h"

/* at the start (host64.c): the variables read, the wraps set when asked */
void uipkt_setup(void);
/*
 * host/levers.inc's uipkt: 0 the game's, 1 native, 2 native with the key
 * checked; -1 when this build has no wraps (or its image is not the one the
 * native code was written for), -2 held by the dry check
 */
int uipkt_set(int mode);
int uipkt_get(void);
/* the dry check's differences and its compared calls so far (the tests') */
unsigned int uipkt_dry_bad(void);
unsigned int uipkt_dry_calls(void);
/* the calls the native code made, and those it gave the game (the tests') */
unsigned int uipkt_native_calls(void);
unsigned int uipkt_game_calls(void);
/*
 *  at each present (host64.c): the [uifast] uipkt line every 5 s while it is on
 */
void uipkt_frame(void);

/* The translation's wrap and hook slots this module uses. */
extern GuestFn rt_wrap_ui_sprite, rt_wrap_ui_build, rt_wrap_ui_build2,
	rt_wrap_ui_glyph, rt_wrap_ui_scaled;
extern const GuestFn rt_orig_ui_sprite, rt_orig_ui_build, rt_orig_ui_build2,
	rt_orig_ui_glyph, rt_orig_ui_scaled;
