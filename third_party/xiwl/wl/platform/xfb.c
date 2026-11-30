// SPDX-License-Identifier: MIT
// The XFB's 4:2:2 YCbCr and the grab of one frame's XFB (xfb.h).
#include "wl/platform/xfb.h"

#include <string.h>

static uint8_t clamp8(int32_t v) {
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// VI.txt 7.6's formulas in 8.8: 0.257 0.504 0.098 / -0.148 -0.291 0.439 / 0.439 -0.368 -0.071
static int32_t luma256(const uint8_t *p) {
    return 66 * p[0] + 129 * p[1] + 25 * p[2];
}
static int32_t cb256(const uint8_t *p) {
    return -38 * p[0] - 74 * p[1] + 112 * p[2];
}
static int32_t cr256(const uint8_t *p) {
    return 112 * p[0] - 94 * p[1] - 18 * p[2];
}

// (x / 2^shift rounded to the nearest, for a signed x)
static int32_t round_shift(int32_t x, unsigned shift) {
    int32_t half = (int32_t)1 << (shift - 1u);
    return x >= 0 ? (x + half) >> shift : -((-x + half) >> shift);
}

void wl_xfb_encode_line(const uint8_t *rgba, uint32_t width, uint8_t *yuyv) {
    for (uint32_t x = 0; x + 1u < width; x += 2u) {
        const uint8_t *p0 = rgba + (size_t)x * 4u, *p1 = p0 + 4u;
        const uint8_t *pl = x == 0u ? p0 : p0 - 4u; // (the line's edges clamped: GX.txt 12.5)
        int32_t u = cb256(pl) + 2 * cb256(p0) + cb256(p1), v = cr256(pl) + 2 * cr256(p0) + cr256(p1);
        uint8_t *o = yuyv + (size_t)x * 2u;
        o[0] = clamp8(round_shift(luma256(p0), 8) + 16);
        o[1] = clamp8(round_shift(u, 10) + 128);
        o[2] = clamp8(round_shift(luma256(p1), 8) + 16);
        o[3] = clamp8(round_shift(v, 10) + 128);
    }
}

void wl_xfb_decode_line(const uint8_t *yuyv, uint32_t width, uint8_t *out, uint32_t step, bool bgr) {
    for (uint32_t x = 0; x < width; x++) {
        const uint8_t *w = yuyv + (size_t)(x & ~1u) * 2u;
        int32_t c = 298 * ((int32_t)w[(x & 1u) * 2u] - 16), d = (int32_t)w[1] - 128, e = (int32_t)w[3] - 128;
        uint8_t r = clamp8((c + 409 * e + 128) >> 8), g = clamp8((c - 100 * d - 208 * e + 128) >> 8),
                b = clamp8((c + 516 * d + 128) >> 8);
        uint8_t *o = out + (size_t)x * step;
        o[0] = bgr ? b : r;
        o[1] = g;
        o[2] = bgr ? r : b;
        if (step >= 4u) {
            o[3] = 255;
        }
    }
}

bool wl_xfb_grab_arm(WlXfbGrab *g, void *dst, size_t cap) {
    if (g->state != WL_XFB_GRAB_IDLE && g->state != WL_XFB_GRAB_DONE) {
        return false;
    }
    memset(&g->info, 0, sizeof g->info);
    g->info.xfb = -1;
    g->dst = dst;
    g->cap = cap;
    g->state = dst != NULL ? WL_XFB_GRAB_ARMED : WL_XFB_GRAB_IDLE;
    return dst != NULL;
}

void wl_xfb_grab_mark(WlXfbGrab *g, int xfb, uint32_t present, uint32_t retrace) {
    if (g->state != WL_XFB_GRAB_ARMED || xfb < 0) {
        return;
    }
    g->info.xfb = xfb;
    g->info.present = present;
    g->info.marked_retrace = retrace;
    g->state = WL_XFB_GRAB_MARKED;
}

void wl_xfb_grab_retrace(WlXfbGrab *g, int scanned, uint32_t retrace) {
    if (g->state != WL_XFB_GRAB_MARKED || scanned != g->info.xfb) {
        return;
    }
    if (g->info.retraces++ == 0u) {
        g->info.first_retrace = retrace;
    }
}

void *wl_xfb_grab_take(WlXfbGrab *g, int xfb, uint32_t bytes, uint32_t retrace) {
    if (g->state != WL_XFB_GRAB_MARKED || xfb != g->info.xfb) {
        return NULL;
    }
    g->info.taken_retrace = retrace;
    if (bytes > g->cap) {
        g->info.bytes = 0; // (a destination too small: done with nothing)
        g->state = WL_XFB_GRAB_DONE;
        return NULL;
    }
    g->info.bytes = bytes;
    g->state = WL_XFB_GRAB_COPYING;
    return g->dst;
}

void wl_xfb_grab_take_end(WlXfbGrab *g) {
    if (g->state == WL_XFB_GRAB_COPYING) {
        g->state = WL_XFB_GRAB_DONE;
    }
}

bool wl_xfb_grab_collect(WlXfbGrab *g, WlXfbGrabInfo *out) {
    if (g->state != WL_XFB_GRAB_DONE) {
        return false;
    }
    if (out != NULL) {
        *out = g->info;
    }
    g->state = WL_XFB_GRAB_IDLE;
    g->dst = NULL;
    return true;
}

bool wl_xfb_grab_cancel(WlXfbGrab *g) {
    if (g->state == WL_XFB_GRAB_COPYING) {
        return false;
    }
    g->state = WL_XFB_GRAB_IDLE;
    g->dst = NULL;
    return true;
}
