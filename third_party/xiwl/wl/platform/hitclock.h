// SPDX-License-Identifier: MIT
// (xi, 2026-11-26) The hit clock: the Broadway's performance monitor read at the entry and exit of each part of one
// draw hit in N, for the packet runtime's two hits (and, xi nui, the native interface's quad and its crossing out): a zone submesh draw (d3d8.c's d3d8_host_zone4_way through
// gfx_gx.c's z4h_pkt_run to the device's wl_d3d8_pkt_draw) and a character group (d3d8.c's d3d8_chars_group through
// gfx_gx.c's cpkt_run_fn to the device's wl_d3d8_cpkt_draw). Where hwcount.h says what the whole frame waits for, this
// says what each part of one hit costs: cycles, instructions completed, L1 instruction misses and L1 data misses.
//
// Off unless wl_hitclock_init found FFXI_WII_HITCLOCK=1 (and hwcount.h is not armed: both program MMCR0 and MMCR1).
// Off, a probe is a load and a branch; on, PMC1 counts cycles, PMC2 L1 instruction misses (event 5), PMC3 L1 data
// misses (event 5) and PMC4 instructions completed (event 2): hwcount.c's "icache" group, programmed once and left.
//
//   wl_hitclock_hit_begin(kind)  the hit's entry: one call in FFXI_WII_HITCLOCK_N (default 64) is sampled
//   wl_hitclock_begin(part)      a part's entry, inside a sampled hit (nothing otherwise)
//   wl_hitclock_end(part)        its exit: the counters' deltas added to the part's (a part entered twice adds both)
//   wl_hitclock_drawn()          the hit was drawn by the runtime: the sample is kept at the hit's end
//   wl_hitclock_hit_end(kind)    the hit's exit: a drawn sample's parts added to the window's, else thrown away
//
// Every 2 s the window's means are logged, one [hitclock] line a part (wl_hitclock_init's `line`), and reset.
// The counters count everything the processor does between two reads: an interrupt or a thread switch inside a
// part counts too (a sample over WL_HITCLOCK_DROP cycles is dropped and counted). A part's figures include its
// children's probes: each begin/end pair costs what the "probe" line measures (an empty pair, once a sample).
#ifndef WL_PLATFORM_HITCLOCK_H
#define WL_PLATFORM_HITCLOCK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The parts. A hit's own entry is the first of its kind (ZONE, CHARS, UI, UIOUT); a derived part (the glue: the back end's run
// less the device's) is made at the log. Names in hitclock.c's table and tools/wii_hitclock_text.py.
typedef enum WlHitclockPart {
    WL_HC_ZONE = 0,  // d3d8_host_zone4_way, a runtime hit, whole
    WL_HC_ZFRONT,    //   z4h_front: the gates, the shape, the world-view, the flushes, the menus
    WL_HC_ZWAY,      //   the way: the tag, the pair's compare, the record, the texture generations, way_find, the Z1 entry
    WL_HC_ZTAIL,     //   z4h_tail_pkt to the run: the values (lights included), the shadow, the scene, the targets
    WL_HC_ZLIGHTS,   //     z4h_values' lights (zq_lights, the light set's copy on d3d8.c's side)
    WL_HC_ZRUN,      //   the back end's run (gfx_gx.c z4h_pkt_run), whole
    WL_HC_ZLSKEY,    //     the run's light set key (the flags' compare, zone4_lskey)
    WL_HC_ZDEV,      //     the device's wl_d3d8_pkt_draw, whole
    WL_HC_ZDLIGHT,   //       its light set step: the set found (ls_found, z4_light_find) and loaded (the lights, material)
    WL_HC_ZNOTE,     //   after the run: the notes (menus, probes, counts)
    WL_HC_CHARS,     // d3d8_chars_group, a runtime hit, whole
    WL_HC_CFRONT,    //   to the run: the prelude, the gate, the tag, the key, the way, the record, the head, the scene
    WL_HC_CLKEY,     //     the light key (cq_lkey) and the set's half (set_half)
    WL_HC_CRUN,      //   the back end's run (gfx_gx.c cpkt_run_fn), whole
    WL_HC_CDEV,      //     the device's wl_d3d8_cpkt_draw, whole
    WL_HC_CDLIGHT,   //       its light set step: the set found (cpkt_set_find) and loaded (the lights, material)
    WL_HC_CNOTE,     //   after the run: cq_note and the books
    // (xi nui, 2026-11-26) the interface drawn natively into GX (runtime/portable/gx_nui.c, FFXI_GX_NATIVE_UI=1)
    WL_HC_UI,        // a native UI quad, whole: the key, the recipe, the texture, the words into the FIFO (a hit of kind UI)
    WL_HC_UIIN,      //   the crossing in, inside the first quad of a segment: d3d8.c's books and targets, the view, the shadow unknown
    WL_HC_UIREC,     //   a recipe made (the device's derivation, once a key): inside the quad that missed
    WL_HC_UIOUT,     // the crossing out (a hit of kind UIOUT): the owed fields settled into d3d8.c, the books, GX unknown above
    // (xi zonegx, 2026-11-27) the zone natively into GX (the port's host/zonegx.inc, FFXI_GX_ZONEGX=1). Each kind's parts follow
    // it, together: a zgx kind's sample commits its own parts alone (the old path's parts a lent instance runs are not its)
    WL_HC_ZGX,       // a native zone submesh, whole: the words' compare, the box, the set and recipe, the sends, the CALL (kind ZGX)
    WL_HC_ZGXMAKE,   //   a recipe or light set made whole (State settled, the draw built, the device's derivation): inside the submesh
    WL_HC_ZGXWORDS,  //   the plan's words against the submesh's (the texture's interface read again), the segment's live test
    WL_HC_ZGXZONE,   //   the Z1 entry: the plan's (its generation the zone cache's) or the lookup's
    WL_HC_ZGXBOX,    //   zonecull's box test (none where the model is wholly inside the view)
    WL_HC_ZGXTEX,    //   stage 0's texture as a draw takes it (d3d8_zgx_tex) and its device copy where it moved
    WL_HC_ZGXCLASS,  //   the instance's class for the z bias (made at its first submesh of a bias: wl_d3d8_zgx_class)
    WL_HC_ZGXSET,    //   the light set: the held one's, the plan's or the table's (its key, eye, owner and range tests)
    WL_HC_ZGXLMAKE,  //   a light set made alone (the device's light step, no recipe): inside the submesh
    WL_HC_ZGXREC,    //   the recipe's key and its find
    WL_HC_ZGXLIST,   //   the Z1 list of the recipe's layout (gfx_gx_zgx_list)
    WL_HC_ZGXAPPLY,  //   the recipe applied (gx_native.c's shadowed sends)
    WL_HC_ZGXBIND,   //   the texture bound (another), else its touch (the write watch, the use stamp)
    WL_HC_ZGXXF,     //   the position matrix and projection where the class moved
    WL_HC_ZGXLIGHTS, //   the lights and material where the set or class moved
    WL_HC_ZGXFOG,    //   the fog made and sent where it moved
    WL_HC_ZGXCALL,   //   the list's CALL
    WL_HC_ZGXBOOKS,  //   after the CALL: the device's counts, the half, the guest's caches and counters, State owed, the book
    // (zonegx 3) parts inside the parts above (the submesh's rest is its own less the siblings above alone)
    WL_HC_ZGXLMSET,  //     inside zgx.lmake: the back end's lights given the device (gfx_gx.c set_lighting)
    WL_HC_ZGXLMDEV,  //     inside zgx.lmake: the device's light step (wl_d3d8_zgx_lmake)
    WL_HC_ZGXCSTATE, //     inside zgx.call: the state a primitive is sent after (the maps' follow, their loads' sync, a token, the strip)
    WL_HC_ZGXCGX,    //     inside zgx.call: the list's write-back's sync and libogc's call (its lazy state flushed, the CALL)
    WL_HC_ZGXI,      // a native instance's head: body's guest writes, its stores, the world owed, the lights' key, the boxes' matrix
    WL_HC_ZGXILAMPS, //   the four point lights, the shaders, the environment's stores (fog, sun, ambient)
    WL_HC_ZGXIWORLD, //   the world into the guest's device and the owed block, the normalize, mirror and mode stores
    WL_HC_ZGXIKEY,   //   the sun's words (once a frame) and the lights' key where it is dirty
    WL_HC_ZGXIBOX,   //   the world-view and the boxes' world x view x projection, the model's inside test
    WL_HC_ZGXIN,     // the crossing in at the zone's start (a hit of kind ZGXIN): the gates, the flushes, the pass, the view
    WL_HC_ZGXOUT,    // a crossing out the native way makes (a fall: kind ZGXOUT): the books, State settled, GX unknown above
    WL_HC_ZGXTAIL,   // a lent instance's rest, body's loop (kind ZGXTAIL): port/wii's ways for each submesh, else the whole path
    WL_HC_ZGXTDEV,   //   its whole path's draws (dev_draw: the fetch, the vertex cache, the processor's lights, the words emitted)
    WL_HC_PROBE,     // an empty begin/end pair, once a kept sample: what a probe adds to its parent
    WL_HC_PARTS
} WlHitclockPart;

#define WL_HC_KIND_ZONE 1u
#define WL_HC_KIND_CHARS 2u
#define WL_HC_KIND_UI 3u    // (xi nui) a native UI quad (WL_HC_UI)
#define WL_HC_KIND_UIOUT 4u // (xi nui) the crossing out (WL_HC_UIOUT)
#define WL_HC_KIND_ZGX 5u    // (xi zonegx) a native zone submesh (WL_HC_ZGX)
#define WL_HC_KIND_ZGXI 6u   // (xi zonegx) a native instance's head (WL_HC_ZGXI)
#define WL_HC_KIND_ZGXIN 7u  // (xi zonegx) the zone's crossing in (WL_HC_ZGXIN)
#define WL_HC_KIND_ZGXOUT 8u // (xi zonegx) a crossing out (WL_HC_ZGXOUT)
#define WL_HC_KIND_ZGXTAIL 9u // (xi zonegx) a lent instance's rest (WL_HC_ZGXTAIL)
#define WL_HC_KINDS 10u
#define WL_HITCLOCK_DROP 2000000u // cycles (2.7 ms at 729 MHz): a sample this long held a switch or an interrupt

// What a part's path is in text (tools/wii_hitclock_text.py from the ELF), logged with it: the static call graph's
// closure from the part's roots less the cold functions (an upper bound), and the roots with their direct callees.
typedef struct WlHitclockText {
    uint32_t bytes;
    uint32_t functions;
    uint32_t near_bytes;
    uint32_t near_functions;
} WlHitclockText;

#if defined(__PPC__) && !defined(__linux__) && !defined(WL_HITCLOCK_NONE)
#define WL_HITCLOCK_BUILT 1

typedef struct WlHitclockHot {
    uint32_t on;    // armed
    uint32_t live;  // the kind of the hit being sampled (0: none), | 0x100 once drawn
    uint32_t tick;
    uint32_t every; // FFXI_WII_HITCLOCK_N
} WlHitclockHot;
extern WlHitclockHot wl_hitclock_hot;

// (cold: their calls' blocks are put apart from the hot path's, in the callers' .cold parts where GCC splits them)
__attribute__((cold)) void wl_hitclock_hit_begin_slow(uint32_t kind);
__attribute__((cold)) void wl_hitclock_begin_slow(uint32_t part);
__attribute__((cold)) void wl_hitclock_end_slow(uint32_t part);
__attribute__((cold)) void wl_hitclock_hit_end_slow(uint32_t kind);

static inline void wl_hitclock_hit_begin(uint32_t kind) {
    if (__builtin_expect(wl_hitclock_hot.on != 0u, 0) && wl_hitclock_hot.live == 0u &&
        ++wl_hitclock_hot.tick >= wl_hitclock_hot.every) {
        wl_hitclock_hit_begin_slow(kind);
    }
}
static inline void wl_hitclock_begin(uint32_t part) {
    if (__builtin_expect(wl_hitclock_hot.live != 0u, 0)) {
        wl_hitclock_begin_slow(part);
    }
}
static inline void wl_hitclock_end(uint32_t part) {
    if (__builtin_expect(wl_hitclock_hot.live != 0u, 0)) {
        wl_hitclock_end_slow(part);
    }
}
static inline void wl_hitclock_drawn(void) {
    if (__builtin_expect(wl_hitclock_hot.live != 0u, 0)) {
        wl_hitclock_hot.live |= 0x100u;
    }
}
static inline void wl_hitclock_hit_end(uint32_t kind) {
    if (__builtin_expect(wl_hitclock_hot.live != 0u, 0)) {
        wl_hitclock_hit_end_slow(kind);
    }
}

// FFXI_WII_HITCLOCK=1 arms it (FFXI_WII_HITCLOCK_N: one hit in N, default 64, 1 to 65536); `line` prints one log
// line (the port's: "[hitclock] ..."); `text`: WL_HC_PARTS entries, or NULL. Call after hwcount's arming.
void wl_hitclock_init(void (*line)(const char *text), const WlHitclockText *text);
#else
static inline void wl_hitclock_hit_begin(uint32_t kind) { (void)kind; }
static inline void wl_hitclock_begin(uint32_t part) { (void)part; }
static inline void wl_hitclock_end(uint32_t part) { (void)part; }
static inline void wl_hitclock_drawn(void) {}
static inline void wl_hitclock_hit_end(uint32_t kind) { (void)kind; }
#endif

#ifdef __cplusplus
}
#endif

#endif
