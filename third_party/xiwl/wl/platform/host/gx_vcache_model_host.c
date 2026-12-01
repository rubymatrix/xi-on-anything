// SPDX-License-Identifier: MIT
// The host's model of GX's vertex cache (gx_vcache_model_host.h).
#include "wl/platform/host/gx_vcache_model_host.h"

#include <string.h>

static struct {
    uintptr_t tag[WL_GX_VC_SETS][WL_GX_VC_WAYS]; // the line's address, 0: empty
    uint32_t used[WL_GX_VC_SETS][WL_GX_VC_WAYS]; // the last read's tick (least recently used replaced)
    bool stale[WL_GX_VC_SETS][WL_GX_VC_WAYS];
    uint32_t tick;
} vc;

void wl_gx_vc_model_invalidate(void) {
    memset(&vc, 0, sizeof vc);
}

void wl_gx_vc_model_written(uintptr_t start, uintptr_t end) {
    unsigned s, w;

    if (end <= start) {
        return;
    }
    // (a write wider than the cache: every line looked at once; else each line of the write looked up)
    if (end - start >= (uintptr_t)WL_GX_VC_SETS * WL_GX_VC_LINE) {
        for (s = 0; s < WL_GX_VC_SETS; s++) {
            for (w = 0; w < WL_GX_VC_WAYS; w++) {
                if (vc.tag[s][w] != 0 && vc.tag[s][w] + WL_GX_VC_LINE > start && vc.tag[s][w] < end) {
                    vc.stale[s][w] = true;
                }
            }
        }
        return;
    }
    for (uintptr_t line = start & ~(uintptr_t)(WL_GX_VC_LINE - 1); line < end; line += WL_GX_VC_LINE) {
        s = (unsigned)(line / WL_GX_VC_LINE) % WL_GX_VC_SETS;
        for (w = 0; w < WL_GX_VC_WAYS; w++) {
            if (vc.tag[s][w] == line) {
                vc.stale[s][w] = true;
            }
        }
    }
}

bool wl_gx_vc_model_read(uintptr_t at, uint32_t bytes, uint32_t *misses) {
    bool stale = false;

    if (bytes == 0) {
        return false;
    }
    for (uintptr_t line = at & ~(uintptr_t)(WL_GX_VC_LINE - 1); line < at + bytes; line += WL_GX_VC_LINE) {
        unsigned s = (unsigned)(line / WL_GX_VC_LINE) % WL_GX_VC_SETS, w, victim = 0;

        vc.tick++;
        for (w = 0; w < WL_GX_VC_WAYS; w++) {
            if (vc.tag[s][w] == line) {
                break;
            }
            if (vc.used[s][w] < vc.used[s][victim]) {
                victim = w;
            }
        }
        if (w == WL_GX_VC_WAYS) {
            // (a miss: the least recently used way filled from memory as it is now)
            w = victim;
            vc.tag[s][w] = line;
            vc.stale[s][w] = false;
            ++*misses;
        } else if (vc.stale[s][w]) {
            stale = true;
        }
        vc.used[s][w] = vc.tick;
    }
    return stale;
}
