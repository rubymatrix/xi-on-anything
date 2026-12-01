// SPDX-License-Identifier: MIT
// The host's model of GX's vertex cache, for the FIFO checker (gx_fifo_check_host.h). The console's
// command processor reads every indexed attribute through an 8 KB, 8-way set-associative cache of
// 32-byte lines (RVL SDK GX.pdf 4.1 p12; a miss fetches 32 bytes, man GXSetArray), which is not coherent
// with the processor's writes: memory the processor writes after GX cached its lines is read stale
// until GXInvalidateVtxCache empties the cache (GX.pdf 4.5.1 p25, Appendix E.3.2; man
// GXInvalidateVtxCache). The model keeps the cache's tags as the console would (32 sets by the line's
// address, least recently used of 8 replaced), marks a cached line stale when the processor's write
// of its memory is committed (wl_gpu_buffer_commit: what GX may read), and counts the elements GX
// reads through a stale line: each a vertex drawn with old data (a spike, a wrong colour or texture
// coordinate) on the console, where the host's GX and Dolphin read memory as it is.
#ifndef WL_PLATFORM_HOST_GX_VCACHE_MODEL_HOST_H
#define WL_PLATFORM_HOST_GX_VCACHE_MODEL_HOST_H

#include <stdbool.h>
#include <stdint.h>

enum {
    WL_GX_VC_LINE = 32,
    WL_GX_VC_WAYS = 8,
    WL_GX_VC_SETS = 8192 / (WL_GX_VC_LINE * WL_GX_VC_WAYS),
};

// the cache emptied (power-on, GX_InvVtxCache)
void wl_gx_vc_model_invalidate(void);
// the processor's write of [start, end) committed: the lines the cache holds there go stale
void wl_gx_vc_model_written(uintptr_t start, uintptr_t end);
// GX reads an element of `bytes` at `at` through the cache: the lines missed (filled) counted in
// *misses; true when a line it was served from is stale
bool wl_gx_vc_model_read(uintptr_t at, uint32_t bytes, uint32_t *misses);

#endif
