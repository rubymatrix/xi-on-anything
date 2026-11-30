// SPDX-License-Identifier: MIT
// What gx_wii.c gives the other GX files of this directory (gx_target_wii.c). Not for applications.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// The copy filter for EFB copies to textures: off (the display copy's deflicker filter blurs them),
// or the video mode's own for the copy to the XFB. Writes GX_SetCopyFilter.
void wl_gx_wii_copy_filter(bool display);
// GX commands were submitted behind the shadow's back (wl_gx_peek_rgba then syncs first).
void wl_gx_wii_note_commands(void);
// a texture copy out of the EFB made (WlGxStats.efb_copies)
void wl_gx_wii_note_efb_copy(void);
// GX's texture cache invalidated (GX_InvalidateTexAll) by any file (WlGxStats.tex_invalidates)
void wl_gx_wii_note_tex_invalidate(void);
// Texture maps loaded behind gx_direct_wii.c's back (bit n: GX_TEXMAPn): what they hold is unknown
// to it, so its next wl_gx_direct_texture on them loads.
void wl_gx_wii_texmaps_forget(uint32_t maps);
// Texture maps given a texture behind its back (forgotten, as above, and counted as loaded by
// WL_GX_CHECK's empty-map finding).
void wl_gx_wii_texmaps_loaded(uint32_t maps);
// wl_gx_invalidate_shadow forgetting only the texture maps of the mask `maps` (wl_gx_direct_begin's, with the
// maps as a cache: gx_shadow.h)
void wl_gx_wii_invalidate_shadow_maps(uint32_t maps);
// The same after wl/platform's own GX work, which forgot the maps it loaded (wl_gx_wii_texmaps_loaded): the
// others' textures kept with the maps as a cache (gx_shadow.h), all forgotten without it.
void wl_gx_wii_invalidate_shadow_own(void);
// TLUT slot `slot` loaded behind wl_gx_tlut_load's back (by the direct layer): its next load sends.
void wl_gx_wii_tlut_forget(uint32_t slot);
// The texture memory's cache and TLUT regions set up as WlGxBisect.regions_libogc says (after GX_Init and
// whenever the switch changes): texture maps and TLUT slots forgotten, GX's texture cache invalidated.
void wl_gx_wii_regions_apply(void);
// A frame begun: the bisection's count of primitives (WlGxBisect.max_draws) starts again.
void wl_gx_wii_bisect_frame(void);
// A draw-sync token sent into the FIFO now (0 before wl_gx_init): hwcount.h's marks.
uint32_t wl_gx_wii_mark_token(void);
// A draw-sync token sent now and waited for with wl_gx_sync's timeout, no wait work run and no idle call (the
// caller's lock kept): the switch gxdrawsync's wait after a primitive (gx_direct.h, wl_gx_direct_draw_sync). false
// on timeout or before wl_gx_init.
bool wl_gx_wii_draw_sync(void);
// Before a primitive (its state given, not its command): a fence's token put off (wl_gx_fence) sent if it is due
// now (gx_shadow.h, wl_gx_shadow_token_due).
void wl_gx_wii_token_due(void);

// The GPU hang report (gx_hang_wii.c): started by wl_gx_init; an event for its ring of the last
// GX events (kind a letter, gx_hang_wii.c's event_name; two numbers); and what gx_wii.c knows of
// the frame (safe in an interrupt: plain reads).
void wl_gx_wii_hang_init(void);
void wl_gx_wii_hang_event(char kind, uint32_t a, uint32_t b);
// The GP metric group hwcount last selected ("none" before any; hwcount_wii.c): what the CP's counters count.
const char *wl_gx_wii_gp_group(void);
#ifdef WL_GX_CHECK
#include "wl/platform/tev.h"
// the TEV program last applied (wl_tev_apply), NULL before the first: WL_GX_CHECK builds only
const WlTevProgram *wl_gx_wii_tev_last(void);
#endif
void wl_gx_wii_hang_state(uint32_t *token_sent, uint32_t *frames_ended, bool *in_frame);
// The calling thread made libogc's GX thread (the one it suspends at the FIFO's high-water mark)
// when it is not already.
void wl_gx_wii_own_thread(void);
// Whether a primitive's vertices are being written (gx_direct_wii.c: between its GX_Begin and GX_End).
bool wl_gx_wii_in_primitive(void);
// The primitive ended: a draw-sync token asked for inside it is sent now (gx_wii.c's send_token).
void wl_gx_wii_primitive_ended(void);
// A frame begins: the GX rules' feed (gx_direct_wii.c, armed with fifoverify: gx_rules.h) started or caught up.
void wl_gx_wii_rules_frame(void);
// The GX recording (gx_record_wii.c, gx_record.h): its shadow begun right after GX_Init (armed before), the ring read
// at a frame's start (a request begun or ended there) and at a primitive's end
void wl_gx_wii_record_start(void *fifo, uint32_t bytes);
void wl_gx_wii_record_frame(void);
void wl_gx_wii_record_pump(void);
struct WlGxRegs;
const struct WlGxRegs *wl_gx_wii_record_regs(void); // (xi W5-1: the recorder's register file, every command sent so far read; NULL none)
extern bool wl_gx_wii_record_on; // (the shadow runs: a primitive's end calls wl_gx_wii_record_pump)
// The switch gxstatefull (gx_statefull.h): at a frame's start, the shadow's register file sent to GX (the pipe flushed,
// the ring read first)
extern bool wl_gx_wii_statefull_on;
void wl_gx_wii_statefull_frame(void);
// The recorded frame's picture copied at its end (wl_gx_end_frame, after a shot's copies), into the recorder's own
// bands: never the shot's, which wl_gx_shot_done widens in place (card 38's menu.gxf: its bands shared with a set's
// shot, widened to 640 and read as the 480 copied)
void wl_gx_wii_record_copy(void);
// The finished picture into `count` bands of `band_rows` rows (GX's RGBA8 tiles) as a shot copies it, never widened:
// with the display copy narrow, the picture's columns alone. The copy's EFB column and width to *x, *w. Within
// wl_gx_end_frame only (before its display copy)
void wl_gx_wii_copy_picture(void *const *bands, uint32_t count, uint32_t band_rows, uint32_t *x, uint32_t *w);

// ---- (xi W5-1) a zone draw's raw display list and libogc's lazy state (gx_raw_wii.c; docs/wii/zone-raw-design.md 6a) ----
// The list called (GX_CallDispList: libogc's lazy state flushed first, then the list) and the shadows it wrote behind
// forgotten, sending nothing after it (the TEV's applied orders given up before the maps' forget would follow them)
void wl_gx_wii_raw_call(const void *list, uint32_t bytes);
// A TEV colour register loaded after a raw list (`reg`, `rgba`: wl_tev_preload_one's): with tevregsync's sync, BP 0x43
// written with the list's own PE control `pe` (WlGxDirectRaw.pe; 0xFFFFFFFF none: libogc's copy, GX_PixModeSync). true
// when the list's was written
bool wl_gx_wii_raw_preload(unsigned reg, uint32_t rgba, uint32_t pe);
// The raw run's own loads done: libogc's dirty bits that would rewrite a register of the list from a copy of another draw
// (every bit but the channels' colours and controls, WL_GX_WII_LAZY_DRAW) dropped; the bits dropped (0: none)
#define WL_GX_WII_LAZY_DRAW 0x0000FF00u
uint32_t wl_gx_wii_raw_close(void);
// Whether libogc's dirty word was found (gx.o's __gxregs + 0x30, from GX_Flush's and GX_PixModeSync's code)
bool wl_gx_wii_lazy_known(void);
// (xi packet runtime, slice 2) libogc's dirty word now (0: no bit owed, or the word not found)
uint32_t wl_gx_wii_lazy_bits(void);
// (c217) Right before the raw hit's vertex list (gx_direct_wii.c's primitive_state, once after a close): libogc's dirty
// bits raised since the close (every bit but the channels') dropped as the close drops them; the bits (0: none, or no
// close since the last check or wl_gx_wii_raw_disarm). wl_gx_wii_raw_armed: a close passed, its draw's check not yet made
extern bool wl_gx_wii_raw_armed;
uint32_t wl_gx_wii_raw_late(void);
// The raw hit's draw ended (or none followed its close): no check owed
void wl_gx_wii_raw_disarm(void);
// (c217) libogc's copies of a layout's packed registers - genMode's coordinate and colour counts (BP 0x00; XF 0x103F,
// 0x1009), the vertex descriptor (CP 0x50/0x60, XF 0x1008), the formats (CP 0x70-0x97), the generators (XF 0x1040-0x1057),
// the matrix indices (CP 0x30/0x40, XF 0x1018/0x1019) - behind GX's: a raw list wrote the registers and not the copies,
// and the direct layer's layout is the list's own by its host side alone (gx_direct_wii.c's layout_host). Set by
// wl_gx_wii_raw_call, cleared when a layout's setters go through libogc again (wl_gx_direct_layout's, wl_gx_wii_layout_sent).
// While set, a layout the direct layer holds is not libogc's: left out, the next lazy flush of genMode (a TEV stage count's,
// a cull mode's) writes another draw's coordinate and colour counts from the copy, and a generator's set the matrix indices
// of the others (c217's dry check: genMode "the run left 004811, begin 004810")
extern bool wl_gx_wii_layout_behind;
// whether wl_gx_direct_layout may leave out the layout the direct layer holds: libogc's copies hold it too
static inline bool wl_gx_wii_layout_held(void) {
    return !wl_gx_wii_layout_behind;
}
// a layout's setters went through libogc (wl_gx_direct_layout's): its copies are the layout's
static inline void wl_gx_wii_layout_sent(void) {
    wl_gx_wii_layout_behind = false;
}
