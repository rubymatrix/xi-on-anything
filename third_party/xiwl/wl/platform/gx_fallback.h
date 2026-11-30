// SPDX-License-Identifier: MIT
// What wl/platform's GX layer did other than its caller asked, counted (gx_common.c holds the counts): a draw it
// refused, a wrap or filter GX cannot take put in another's place, a park or squeeze it could not make. A counter is
// a word incremented on that path, the same on the console and the host (gx_direct_wii.c and gx_direct_host.c alike),
// so that a console run's counts and a host replay's line up. Read by xbox/gpu/nv2a_fallback.h's status lines and
// frames' "why" lines beside its own; the names are in xbox/gpu/README.md's "Fallbacks" table.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// X(ID, name, kind): kind as nv2a_fallback.h's (S left out, C clamped, U substituted, A approximated, I ignored)
#define WL_GX_FB_LIST(X) \
    X(DIRECT_DRAW_REFUSED, "gx.direct-draw-refused", S) \
    X(DIRECT_WRAP_NPOT, "gx.direct-wrap-npot", U) \
    X(MIN_FILTER_LEGAL, "gx.min-filter-legal", U) \
    X(TARGET_PARK_FAILED, "target.park-failed", S) \
    X(TARGET_DEPTH_PARK_FAILED, "target.depth-park-failed", S) \
    X(TARGET_SQUEEZE_FAILED, "target.squeeze-failed", S) \
    X(TARGET_BLOCK_KEPT, "target.block-kept", S)

typedef enum WlGxFb {
#define WL_GX_FB_ENUM(id, name, kind) WL_GX_FB_##id,
    WL_GX_FB_LIST(WL_GX_FB_ENUM)
#undef WL_GX_FB_ENUM
    WL_GX_FB_COUNT
} WlGxFb;

// the counts since the start (the GX thread's; a reader elsewhere may see one a step late)
extern uint32_t wl_gx_fb_counts[WL_GX_FB_COUNT];
static inline void wl_gx_fb(WlGxFb id) {
    wl_gx_fb_counts[id]++;
}
static inline void wl_gx_fb_n(WlGxFb id, uint32_t n) {
    wl_gx_fb_counts[id] += n;
}
// a counter's name ("?" beyond the list)
const char *wl_gx_fb_name(unsigned id);

#ifdef __cplusplus
}
#endif
