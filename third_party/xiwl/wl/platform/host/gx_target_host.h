// SPDX-License-Identifier: MIT
// Host stub of the render targets' GPU half (gx_target.h): the portable bookkeeping runs as on the
// console, and what it would have asked of the GPU is recorded for host tests.
#pragma once

#include "wl/platform/gx_target_internal.h"

typedef enum {
    WL_HOST_TARGET_COPY_BEGIN = 0, // a run of copies out of the EFB starts (the copy filter off)
    WL_HOST_TARGET_COPY,           // one copy: dst, w x h from column x of the first row, what
    WL_HOST_TARGET_COPY_END,       // ...and ends (the filter back on, the texture cache invalidated)
    WL_HOST_TARGET_SCISSOR,        // (x, 0, w, h)
    WL_HOST_TARGET_RESTORE,        // the parked colour and depth over the EFB: colour, depth, w x h at column x, back buffer's size
    WL_HOST_TARGET_CLEAR,          // a clear quad
    WL_HOST_TARGET_SQUEEZE,        // the finished back buffer narrowed: colour block, x, w, back buffer's size
    WL_HOST_TARGET_RESTORE_DEPTH   // the depth alone over the EFB (wl_gx_target_depth_restore): depth_src, w x h at column x
} WlHostTargetOpKind;

typedef struct {
    uint8_t kind;           // WlHostTargetOpKind
    uint8_t what;           // WlGxTargetCopy of a COPY
    bool colour, depth;     // a CLEAR's
    uint32_t w, h;          // a COPY's, a SCISSOR's and a RESTORE's size; a CLEAR's rectangle size
    int32_t x, y;           // a CLEAR's rectangle origin; the column of a COPY, a SCISSOR, a RESTORE
    uint32_t back_w, back_h; // a CLEAR's and a RESTORE's back buffer
    uint32_t rgba;          // a CLEAR's colour
    float z;                // a CLEAR's depth
    const void *dst;        // a COPY's destination; a RESTORE's and a SQUEEZE's colour block
    const void *depth_src;  // a RESTORE's depth
} WlHostTargetOp;

// The operations since the last wl_host_target_clear_ops (the first WL_HOST_TARGET_OPS_MAX are kept).
#define WL_HOST_TARGET_OPS_MAX 64u
const WlHostTargetOp *wl_host_target_ops(uint32_t *count);
void wl_host_target_clear_ops(void);
// The copies out of the EFB (COPY and SQUEEZE) since the start, for WlGxStats.efb_copies.
uint32_t wl_host_gx_target_copies(void);
