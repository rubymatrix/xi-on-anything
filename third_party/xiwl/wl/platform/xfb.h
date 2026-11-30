// SPDX-License-Identifier: MIT
// The XFB: the picture the video interface scans out, as GX's display copy writes it: 4:2:2 YCbCr
// ("YUYV": Y0 Cb Y1 Cr for each two pixels, two bytes a pixel; VI.txt 3.7 and 7.6, GX.txt 12.1.4 and
// 12.5). Its encoder as the copy encodes (for the host's model of the display copy, wl/gxsoft) and
// its decoder (for the console's picture of what the TV showed and the model's alike, so that the
// two come out as the same RGB); and the console's grab of the XFB one frame went to (the Wii backend,
// video_wii.c), the picture beside the EFB's in a set (xbox/runtime/shotkey.h). Portable: the grab's
// state machine is tested on the host.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// two black pixels as a word of the XFB (Y 16, Cb Cr 128: VI.txt 7.6)
#define WL_XFB_BLACK 0x10801080u

// A line of `width` RGBA8 pixels (alpha unread; an even width) into the XFB's 4:2:2 as GX's copy
// encodes it: Y, Cb and Cr by VI.txt 7.6's formulas (Y = 0.257 R + 0.504 G + 0.098 B + 16, Cb =
// -0.148 R - 0.291 G + 0.439 B + 128, Cr = 0.439 R - 0.368 G - 0.071 B + 128: Y 16..235, Cb Cr
// 16..240), in 8.8 fixed point rounded to the nearest; the chroma down-sampled at each even pixel
// U'(i) = U(i-1)/4 + U(i)/2 + U(i+1)/4, the line's first and last pixels clamped (GX.txt 12.5).
void wl_xfb_encode_line(const uint8_t *rgba, uint32_t width, uint8_t *yuyv);

// A line of the XFB back to RGB: each pixel its own Y and its pair's Cb and Cr (BT.601's inverse
// in 8.8 fixed point, clamped to 0..255). `step` bytes a pixel out (3; or 4, alpha 255); `bgr`:
// B, G, R order (a BMP's), else R, G, B.
void wl_xfb_decode_line(const uint8_t *yuyv, uint32_t width, uint8_t *out, uint32_t step, bool bgr);

// ---- the grab ---------------------------------------------------------------------------------
// One frame's XFB copied out, the picture the TV showed: asked for with a destination (arm), its frame
// chosen at its display copy (mark: the XFB being drawn, before the frame is presented), its time on
// the screen counted at each retrace (retrace: the XFB the interface scanned), and copied out when the
// display queue next hands that XFB back to be drawn (take: never while the GPU or the processor
// writes it, and its picture the frame's until then). The console's backend drives it (video_wii.c:
// mark from gx_wii.c's end_frame, retrace in the retrace interrupt, take in the back buffer's
// acquisition); callers keep its calls apart from the interrupt (video_wii.c disables it).

typedef enum {
    WL_XFB_GRAB_IDLE = 0,
    WL_XFB_GRAB_ARMED,   // a destination, no frame yet
    WL_XFB_GRAB_MARKED,  // its frame's XFB known, not yet handed back
    WL_XFB_GRAB_COPYING, // being copied out
    WL_XFB_GRAB_DONE,    // copied out (dst holds it)
} WlXfbGrabState;

// What the grab copied and when it was on the screen
typedef struct WlXfbGrabInfo {
    int32_t xfb;             // the XFB (0..buffers - 1)
    uint32_t buffers;        // the XFBs in the display queue
    uint32_t present;        // the frame's number among the frames presented (1: the first)
    uint32_t marked_retrace; // the retrace count when its display copy was queued
    uint32_t first_retrace;  // the retrace that first scanned it (0: never on the screen)
    uint32_t retraces;       // retraces it was scanned at (fields, interlaced; frames, progressive)
    uint32_t taken_retrace;  // the retrace count when it was copied out
    uint32_t width, lines;   // pixels a line, lines
    uint32_t bytes;          // copied (width * 2 * lines)
    // the mode it was scanned in (the Wii's render mode object, which GX's display copy is set up from too)
    bool progressive;     // else interlaced: one field of its even lines, one of its odd
    bool field_rendering; // the XFB a field (each its own picture)
    bool aa;              // the copy's antialiasing (its sample pattern used)
    uint8_t vfilter[7];   // the copy's vertical filter, in 64ths (the line above: [0], [1]; the line: [2]..[4]; below: [5], [6])
    uint32_t vi_width;    // the line the interface widens the XFB's width to
    uint32_t vi_height;   // the lines it scans (twice the XFB's: each line in both fields)
    uint32_t efb_height;  // the copy's source lines (its Y scale: lines / efb_height)
} WlXfbGrabInfo;

typedef struct WlXfbGrab {
    uint32_t state; // WlXfbGrabState
    void *dst;
    size_t cap;
    WlXfbGrabInfo info;
} WlXfbGrab;

// A destination of `cap` bytes for the next marked frame's XFB; false while one is armed, marked or
// being copied (cancel it first).
bool wl_xfb_grab_arm(WlXfbGrab *g, void *dst, size_t cap);
// The frame being drawn into XFB `xfb` is the one (its display copy queued), presented as frame
// number `present`, at retrace `retrace`; nothing when none is armed.
void wl_xfb_grab_mark(WlXfbGrab *g, int xfb, uint32_t present, uint32_t retrace);
// At each retrace: the interface scans XFB `scanned` (-1: none of ours).
void wl_xfb_grab_retrace(WlXfbGrab *g, int scanned, uint32_t retrace);
// The display queue hands XFB `xfb` back to be drawn: the destination, when it is the marked one and
// at least `bytes` long (the grab then COPYING: the caller copies, then take_end), else NULL (a marked
// grab whose destination is too small ends DONE with no bytes).
void *wl_xfb_grab_take(WlXfbGrab *g, int xfb, uint32_t bytes, uint32_t retrace);
void wl_xfb_grab_take_end(WlXfbGrab *g);
// Copied out: its description (out may be NULL), the grab IDLE again
bool wl_xfb_grab_collect(WlXfbGrab *g, WlXfbGrabInfo *out);
// Back to IDLE; false when it is being copied (the caller waits and asks again)
bool wl_xfb_grab_cancel(WlXfbGrab *g);

// The console's grab (video_wii.c; the host has no XFB, and these are not linked there). arm: the
// XFB's bytes at most `cap` (wl_platform_video_xfb_bytes); mark: gx_wii.c's end_frame, at the frame
// whose EFB a shot copies (the XFB being drawn); done: the frame's XFB copied out, `out` its
// description; cancel: none any more (waits out a copy under way).
uint32_t wl_platform_video_xfb_bytes(void);
bool wl_platform_video_grab_arm(void *dst, size_t cap);
void wl_platform_video_grab_mark(void);
bool wl_platform_video_grab_done(WlXfbGrabInfo *out);
void wl_platform_video_grab_cancel(void);

#ifdef __cplusplus
}
#endif
