// SPDX-License-Identifier: MIT
// A fault a checker found, told to whoever listens (one listener: xbox/gpu/nv2a_flight.c, which
// keeps it with the draw and the frame it fell in and asks for a set of evidence:
// xbox/runtime/shotkey.h's automatic sets). The checkers call wl_fault_note where they count a
// fault: the geometry's (xbox/gpu/nv2a_geocheck.c), the draw watch's (xbox/gpu/nv2a_drawwatch.c), the textures' (xbox/gpu/nv2a_gx.c's coherency
// check, the texture checks), GX's rules (gx_rules.c) and a target's copy found in the processor's
// cache (targetverify, wii/gx_target_wii.c). No listener: one load and a branch. The listener may
// be called from any thread that checks (the GPU's, GX's pump); it must be quick and must not log.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WL_FAULT_GEOMETRY,  // kind: WlNv2aGeoKind
    WL_FAULT_TEXTURE,   // kind: 0 not in memory after its flush; 1-6 texverify's (nv2a_texverify.c)
    WL_FAULT_GX_RULE,   // kind: the broken rule (gx_rules.h)
    WL_FAULT_COHERENCY, // kind: 0 (a target's copy not invalidated, found in the processor's cache); the pager's
                        // integrity check (xbox/runtime/paging.c): 1 a page back with other bytes, 2 a frame changed after its page went;
                        // the buffer guard's (xbox/gpu/nv2a_bufguard.h): 3 changed under the GPU, 4 not in memory, 5 in use
                        // the arena guard's (xbox/gpu/nv2a_arenaguard.h): 6 an image changed, 7 freed in use, 8 overlap
    WL_FAULT_DRAW,      // kind: WlNv2aDrawwatchKind (xbox/gpu/nv2a_drawwatch.h: every draw's positions and screen box)
    WL_FAULT_SOURCES
} WlFaultSource;

// `draw`: the NV2A draw's serial the fault fell in (0: not known); `what`: a static string (the
// kind's name)
typedef void (*WlFaultNoteFn)(WlFaultSource source, unsigned kind, uint32_t draw, const char *what);
extern WlFaultNoteFn wl_fault_note_fn; // (NULL: none)

void wl_fault_note_set(WlFaultNoteFn fn);
const char *wl_fault_source_name(WlFaultSource source);

static inline void wl_fault_note(WlFaultSource source, unsigned kind, uint32_t draw,
                                 const char *what) {
    WlFaultNoteFn fn = wl_fault_note_fn;

    if (fn != 0) {
        fn(source, kind, draw, what);
    }
}

#ifdef __cplusplus
}
#endif
