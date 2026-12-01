// SPDX-License-Identifier: MIT
// Render targets on GX's one EFB (gx_target.h): who owns the EFB, when the back buffer is parked and
// put back, when a target's pixels are copied out. Portable: the GPU's part is the backend's
// (gx_target_internal.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_fallback.h"
#include "wl/platform/gx_target_internal.h"
#include "wl/platform/tex_trace.h"

#define TAG "TARGET"

static struct {
    bool size_set;
    uint32_t back_w, back_h;
    WlGxTargetAlloc alloc;
    WlGxTargetFree release;
    // the surface the EFB holds: a target (the copy of its descriptor), or the back buffer
    bool owner_is_target;
    WlGxTarget owner;
    WlGxTarget resolved; // the last one wl_gx_target_use returned
    bool drawn;          // the back buffer has had something drawn or cleared this frame
    bool parked;         // its colour and depth are in `colour` and `depth`, (parked_x, 0) to (+parked_w, parked_h)
    bool depth_parked;   // ...its depth too (always, unless lazy_depth: then from wl_gx_target_depth_write)
    bool lazy_depth;     // wl_gx_target_set_lazy_depth
    bool park_whole;     // wl_gx_target_set_park_whole
    bool squeeze_warned; // the lack of memory for wl_gx_target_squeeze has been told
    uint32_t parked_x, parked_w, parked_h;
    // wl_gx_target_depth_save: the back buffer's depth kept in `colour`, (saved_x, 0) to (+saved_w, saved_h)
    bool depth_saved;
    uint32_t saved_x, saved_w, saved_h;
    // the part of the EFB a target can draw over that the park covers, from the EFB's origin (the
    // whole back buffer for a whole park): a larger target has it parked again
    uint32_t cover_w, cover_h;
    // the picture's columns (wl_gx_target_set_picture; pic_w 0: all of the back buffer), and whether
    // its bars may hold anything but black (a target drew there, the frame's clear was not black)
    uint32_t pic_x, pic_w;
    bool bars_dirty;
    bool bars_hidden; // wl_gx_target_set_bars_shown(false): the columns beside the picture are not shown
    // the part of it the targets since the park can have drawn over: their scissors' bounds (a target draws
    // within its scissor), all a restore puts back (the switch restore_whole: the part parked)
    uint32_t spill_w, spill_h;
    void *colour, *depth;
    size_t colour_bytes, depth_bytes; // the blocks' sizes
    // the bytes of each block from its start that the GPU has been copied into: the processor does not
    // touch the blocks, so what a copy has invalidated stays out of its cache
    size_t colour_clean, depth_clean;
    WlGxTargetStats stats;
    bool efb_targets; // wl_gx_target_set_efb_targets
    bool owner_dirty; // (side targets) the owning target drawn into since its last resolve
    uint32_t frame_clear; // wl_gx_target_frame_begun's colour: what the EFB holds where nothing was drawn this frame
} t;

// Side targets (gx_target.h wl_gx_target_set_side): a target drawn in the EFB's columns right of the owner's, the
// owner kept there
static struct {
    bool on;          // wl_gx_target_set_side
    bool live;        // `target`'s picture is in the EFB at (x, 0)
    bool current;     // the draws go into it, not the owner
    bool dirty;       // drawn into since its last resolve (its memory is not its picture)
    uint32_t x;
    WlGxTarget target;   // (the layer's copy of its descriptor)
    WlGxTarget resolved; // its last resolve's copy, returned by wl_gx_target_side_resolved
    bool resolved_now;   // ...by the last call
    // the columns [x0, x1) and rows [0, h) the side targets drew in since the back buffer last had the EFB: cleared
    // to the frame's colour when it takes the EFB back undrawn (side_wipe)
    uint32_t used_x0, used_x1, used_h;
} side;

// ---- what a copy is for, and a finding's memory named (the switch targetverify: gx_target.h) ---------------

static struct {
    const char *kind;         // NULL outside this file's copies
    const WlGxTarget *target; // a resolve's
    size_t block;             // the block copied into (a park's, the depth's)
} g_copying;

static struct {
    WlGxTargetDescribeFn fn;
    void *user;
} g_describe;

// wl_gx_target_set_clean_old: a depth save's copy counted clean as far as the back buffer's size, as before
static bool g_clean_old;

void wl_gx_target_set_clean_old(bool old) {
    g_clean_old = old;
}

static void copying(const char *kind, const WlGxTarget *target, size_t block) {
    g_copying.kind = kind;
    g_copying.target = target;
    g_copying.block = block;
}

void wl_gx_target_set_describer(WlGxTargetDescribeFn fn, void *user) {
    g_describe.fn = fn;
    g_describe.user = user;
}

size_t wl_gx_target_describe(uintptr_t addr, char *out, size_t size) {
    if (size != 0) {
        out[0] = '\0';
    }
    return g_describe.fn != NULL && size != 0 ? g_describe.fn(g_describe.user, addr, out, size) : 0u;
}

size_t wl_gx_target_copy_owner(char *out, size_t size) {
    const WlGxTarget *o = g_copying.target;
    int n;

    if (size == 0) {
        return 0;
    }
    out[0] = '\0';
    if (g_copying.kind == NULL) {
        return 0;
    }
    if (o != NULL) {
        n = snprintf(out, size, "%s (surface %08x, %ux%u %s, %u bytes%s)", g_copying.kind, (unsigned)o->user,
                     (unsigned)o->width, (unsigned)o->height, o->format == WL_GX_TEX_RGB565 ? "RGB565" : "RGBA8",
                     (unsigned)wl_gx_target_bytes(o), o->resident ? ", resident" : "");
    } else {
        n = snprintf(out, size, "%s (a block of %u bytes)", g_copying.kind, (unsigned)g_copying.block);
    }
    return n < 0 ? 0u : (size_t)n < size ? (size_t)n : size - 1u;
}

static void *default_alloc(size_t bytes) {
    return aligned_alloc(32, (bytes + 31u) & ~(size_t)31u);
}

static void default_free(void *memory) {
    free(memory);
}

// ---- blocks the GPU may still copy into or read (frame overlap) ----------------------------------
// GX.pdf 13.6 p145: memory the GP reads stays until it is done; 13.6.1 p145: a wait for it may fail, which
// proves nothing. A block given back after a wait that timed out is kept here instead, and given back at the
// next wait that passes (more than LATE_BLOCKS of them: kept for good, never reused early).
enum { LATE_BLOCKS = 8 };

static struct {
    bool old;                 // wl_gx_target_set_fence_old
    uint32_t kept;            // wl_gx_target_fence_kept
    struct {
        void *block;
        WlGxTargetFree release; // (the allocator's then: wl_gx_target_set_allocator may change it)
    } late[LATE_BLOCKS];      // given back after a wait that timed out
    unsigned late_count;
} g_fence;

void wl_gx_target_set_fence_old(bool old) {
    g_fence.old = old;
}

uint32_t wl_gx_target_fence_kept(void) {
    return g_fence.kept;
}

// The GPU waited for before blocks it may read are given back: true when it is done with everything sent (the
// blocks kept for an earlier timeout given back then too); with the old way, true whatever the wait found
static bool gpu_done(void) {
    if (!wl_gx_sync()) {
        g_fence.kept++;
        if (!g_fence.old) {
            return false;
        }
    }
    while (g_fence.late_count != 0) {
        g_fence.late_count--;
        g_fence.late[g_fence.late_count].release(g_fence.late[g_fence.late_count].block);
    }
    return true;
}

// a block given back: at once when the GPU is done with it, else once a later wait passes
static void give_back(void *block, bool done) {
    WlGxTargetFree release = t.release != NULL ? t.release : default_free;

    if (block == NULL) {
        return;
    }
    if (done) {
        release(block);
    } else if (g_fence.late_count < LATE_BLOCKS) {
        g_fence.late[g_fence.late_count].block = block;
        g_fence.late[g_fence.late_count++].release = release;
    } else {
        wl_gx_fb(WL_GX_FB_TARGET_BLOCK_KEPT); // (kept for good: gx_fallback.h)
    }
}

static void free_parked(void) {
    bool done = true;

    if (t.colour != NULL || t.depth != NULL) {
        done = gpu_done(); // (the GPU may still copy into them or read them: frame overlap)
    }
    give_back(t.colour, done);
    give_back(t.depth, done);
    t.colour = t.depth = NULL;
    t.colour_bytes = t.depth_bytes = 0;
    t.colour_clean = t.depth_clean = 0;
    t.parked = false;
    t.depth_saved = false;
}

// A block of at least `bytes` in *block: the one there, or a new one (the old given back). False,
// and *block NULL, when the allocator has none.
static bool block_at_least(void **block, size_t *size, size_t *clean, size_t bytes) {
    WlGxTargetAlloc alloc = t.alloc != NULL ? t.alloc : default_alloc;
    WlGxTargetFree release = t.release != NULL ? t.release : default_free;
    if (*block != NULL && *size >= bytes) {
        return true;
    }
    if (g_fence.late_count != 0) {
        (void)gpu_done(); // (blocks kept for an earlier timeout: given back first, if the GPU is done now)
    }
    if (*block != NULL) {
        // (the GPU may still copy into it or read it: frame overlap. A wait that timed out keeps it, the
        // larger one not taken: false, as for no memory)
        if (!gpu_done()) {
            return false;
        }
        release(*block);
    }
    *block = alloc(bytes);
    *size = *block != NULL ? bytes : 0;
    *clean = 0;
    return *block != NULL;
}

static void back_size(uint32_t *w, uint32_t *h) {
    if (!t.size_set) {
        wl_gx_target_be_default_size(&t.back_w, &t.back_h);
        t.size_set = true;
    }
    *w = t.back_w;
    *h = t.back_h;
}

void wl_gx_target_set_back_buffer_size(uint32_t width, uint32_t height) {
    if (t.size_set && t.back_w == width && t.back_h == height) {
        return;
    }
    free_parked();
    t.back_w = width;
    t.back_h = height;
    t.size_set = true;
}

void wl_gx_target_set_allocator(WlGxTargetAlloc alloc, WlGxTargetFree release) {
    free_parked();
    t.alloc = alloc;
    t.release = release;
}

size_t wl_gx_target_bytes(const WlGxTarget *target) {
    if (target == NULL || (target->format != WL_GX_TEX_RGBA8 && target->format != WL_GX_TEX_RGB565)) {
        return 0;
    }
    return wl_gx_tex_bytes((WlGxTexFormat)target->format, target->width, target->height);
}

// The room a target has from the EFB's origin: the back buffer's size, or with EFB targets the EFB's (640 by 528)
// where that is larger
void wl_gx_target_room(uint32_t *w, uint32_t *h) {
    back_size(w, h);
    if (t.efb_targets) {
        *w = *w > WL_GX_TARGET_EFB_W ? *w : WL_GX_TARGET_EFB_W;
        *h = *h > WL_GX_TARGET_EFB_H ? *h : WL_GX_TARGET_EFB_H;
    }
}

void wl_gx_target_set_efb_targets(bool on) {
    t.efb_targets = on;
}

bool wl_gx_target_resolvable(const WlGxTarget *target, uint32_t back_w, uint32_t back_h) {
    return target != NULL && target->memory != NULL && ((uintptr_t)target->memory & 31u) == 0 &&
           wl_gx_target_bytes(target) != 0 && target->width != 0 && target->height != 0 &&
           target->width <= back_w && target->height <= back_h && (target->width & 3u) == 0 &&
           (target->height & 3u) == 0;
}

void wl_gx_target_scissor_size(const WlGxTarget *target, uint32_t back_w, uint32_t back_h, uint32_t *w, uint32_t *h) {
    *w = target->width < back_w ? target->width : back_w;
    *h = target->height < back_h ? target->height : back_h;
}

void wl_gx_target_frame_begun(uint32_t clear_rgba) {
    // (a side target is given up with the owner at the frame's end: none here)
    side.live = side.current = side.dirty = false;
    side.used_x1 = side.used_h = 0;
    t.frame_clear = clear_rgba;
    t.owner_is_target = false;
    t.drawn = false;
    t.parked = false;
    t.depth_parked = false;
    t.depth_saved = false;
    // (the bars are cleared with the rest of the EFB: to the frame's colour)
    t.bars_dirty = t.bars_dirty || (clear_rgba >> 8) != 0;
}

// the picture's columns: [*x, *x + *w) of a back buffer `bw` wide
static void picture_columns(uint32_t bw, uint32_t *x, uint32_t *w) {
    if (t.pic_w == 0u || t.pic_x + t.pic_w > bw) {
        *x = 0;
        *w = bw;
    } else {
        *x = t.pic_x;
        *w = t.pic_w;
    }
}

void wl_gx_target_set_picture(uint32_t x, uint32_t w) {
    // (from an even column, whole tiles wide: GX's copy rectangle)
    t.pic_x = w != 0u ? x & ~1u : 0u;
    t.pic_w = w != 0u ? (w + 3u) & ~3u : 0u;
    t.bars_dirty = true;
}

void wl_gx_target_set_bars_shown(bool shown) {
    t.bars_hidden = !shown;
}

bool wl_gx_target_picture(uint32_t *x, uint32_t *w) {
    uint32_t bw, bh;
    back_size(&bw, &bh);
    picture_columns(bw, x, w);
    return *w < bw;
}

// The bars of a picture drawn narrow blackened when something may have drawn over them (at the end of
// the frame, once the back buffer has the EFB again)
static void bars_blacken(void) {
    uint32_t bw, bh, x, w;
    back_size(&bw, &bh);
    picture_columns(bw, &x, &w);
    if (w >= bw || !t.bars_dirty || t.bars_hidden) {
        return;
    }
    wl_gx_target_be_scissor(0, bw, bh);
    if (x != 0u) {
        wl_gx_target_be_clear(true, false, 0x000000FFu, 1.0f, 0, 0, (int)x, (int)bh, bw, bh);
    }
    if (x + w < bw) {
        wl_gx_target_be_clear(true, false, 0x000000FFu, 1.0f, (int)(x + w), 0, (int)(bw - x - w), (int)bh, bw, bh);
    }
    t.bars_dirty = false;
    t.stats.bar_clears++;
}

void wl_gx_target_shutdown(void) {
    free_parked();
    side.live = side.current = side.dirty = side.resolved_now = false;
    side.used_x1 = side.used_h = 0;
    memset(&t.owner, 0, sizeof t.owner);
    t.owner_is_target = false;
    t.drawn = false;
}

// The part of the EFB a target of scissor `w` by `h` can draw over (from the EFB's origin), which a
// park covers: in whole 4 by 4 tiles of the copies, within the back buffer.
static void park_size(uint32_t w, uint32_t h, uint32_t *cw, uint32_t *ch) {
    uint32_t bw, bh;
    back_size(&bw, &bh);
    if (t.park_whole) {
        w = bw;
        h = bh;
    }
    w = (w + 3u) & ~3u;
    h = (h + 3u) & ~3u;
    *cw = w < bw ? w : bw;
    *ch = h < bh ? h : bh;
}

// The back buffer's colour and depth where targets of `cw` by `ch` from the EFB's origin can draw over
// its picture (park_size; the picture's columns: wl_gx_target_set_picture), out of the EFB, into blocks
// asked for at the first park and again, larger, when a park needs more (with lazy depth, the depth's
// at its first copy). Targets over the bars alone park nothing.
static void park(uint32_t cw, uint32_t ch) {
    uint32_t bw, bh, x, pw, w, h = ch;
    back_size(&bw, &bh);
    picture_columns(bw, &x, &pw);
    w = cw > x ? cw - x : 0u;
    w = w < pw ? (w + 3u) & ~3u : pw;
    w = x + w > bw ? bw - x : w;
    t.cover_w = cw;
    t.cover_h = ch;
    if (w == 0u || h == 0u) {
        t.parked = true;
        t.depth_parked = true; // (nothing of the picture to keep)
        t.parked_x = x;
        t.parked_w = t.parked_h = 0;
        t.spill_w = t.spill_h = 0;
        t.stats.bars_parks++;
        return;
    }
    size_t bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, w, h);
    // (the colour's block may be there already, and larger: wl_gx_target_squeeze's)
    if (!block_at_least(&t.colour, &t.colour_bytes, &t.colour_clean, bytes) ||
        (!t.lazy_depth && !block_at_least(&t.depth, &t.depth_bytes, &t.depth_clean, bytes))) {
        free_parked();
        wl_gx_fb(WL_GX_FB_TARGET_PARK_FAILED); // (gx_fallback.h)
        WL_LOG_W(TAG, "no memory to park the back buffer (%u bytes twice), or the GPU still reads the blocks: a "
                      "target's draws go over it",
                 (unsigned)bytes);
        return;
    }
    wl_gx_target_be_copy_begin();
    copying("the back buffer's park, its colour", NULL, t.colour_bytes);
    wl_gx_target_be_copy(t.colour, x, w, h, WL_GX_TARGET_COPY_RGBA8, t.colour_clean < bytes);
    WL_TEX_TRACE(wl_tex_trace_copy(WL_TEX_TRACE_COPY_PARK, t.colour, x, w, h, WL_GX_TEX_RGBA8, bytes));
    t.stats.park_bytes += bytes;
    if (!t.lazy_depth) {
        copying("the back buffer's park, its depth", NULL, t.depth_bytes);
        wl_gx_target_be_copy(t.depth, x, w, h, WL_GX_TARGET_COPY_Z24X8, t.depth_clean < bytes);
        WL_TEX_TRACE(wl_tex_trace_copy(WL_TEX_TRACE_COPY_PARK_Z, t.depth, x, w, h, WL_GX_TEX_RGBA8, bytes));
        t.depth_clean = t.depth_clean > bytes ? t.depth_clean : bytes;
        t.stats.depths++;
        t.stats.depth_bytes += bytes;
    }
    t.colour_clean = t.colour_clean > bytes ? t.colour_clean : bytes;
    copying(NULL, NULL, 0);
    wl_gx_target_be_copy_end();
    t.parked = true;
    t.depth_parked = !t.lazy_depth;
    t.parked_x = x;
    t.parked_w = w;
    t.parked_h = h;
    t.spill_w = t.spill_h = 0;
    t.stats.parks++;
}

// The back buffer put back over a target's pixels, if it was parked: the part the targets drew over, within
// a scissor of its size (a park of the whole back buffer, wl_gx_target_set_park_whole, is 640 by 480 where
// the targets drew 64 by 64 of it: the restore's quad no longer fills and textures the rest, which holds
// the back buffer still), or with the switch restore_whole the part parked.
static void restore(void) {
    uint32_t w, h, rw, rh;
    back_size(&w, &h);
    if (!t.parked) {
        wl_gx_target_be_scissor(0, w, h);
        return;
    }
    rw = t.parked_w;
    rh = t.parked_h;
    if (!wl_gx_bisect()->restore_whole) {
        // (the targets drew over columns [0, spill_w): of the part parked, from its column parked_x)
        uint32_t spill = t.spill_w > t.parked_x ? t.spill_w - t.parked_x : 0u;
        rw = spill < rw ? spill : rw;
        rh = t.spill_h < rh ? t.spill_h : rh;
    }
    // (the quad over the part parked, within the scissor of the part to put back: the back buffer's
    // when that is all of it)
    bool all = rw == t.parked_w && rh == t.parked_h;
    wl_gx_target_be_scissor(all ? 0u : t.parked_x, all ? w : rw, all ? h : rh);
    if (rw != 0 && rh != 0) {
        // (a depth not parked is the back buffer's still: no target wrote it)
        wl_gx_target_be_restore(t.colour, t.depth_parked ? t.depth : NULL, t.parked_x, t.parked_w, t.parked_h, w,
                                h);
        WL_TEX_TRACE(wl_tex_trace_copy(WL_TEX_TRACE_COPY_RESTORE, t.colour, t.parked_x, t.parked_w, t.parked_h,
                                       WL_GX_TEX_RGBA8, 0));
        t.stats.restored_pixels += (uint64_t)rw * rh;
        t.stats.restores++;
    }
    if (!all) {
        wl_gx_target_be_scissor(0, w, h);
    }
    t.parked = false;
    t.depth_parked = false;
}

// A target's pixels, from the EFB's column `x`, into its memory; false when it has no copy.
static bool resolve_at(const WlGxTarget *o, uint32_t x, const char *what) {
    uint32_t w, h;
    wl_gx_target_room(&w, &h); // (the back buffer's size, or with EFB targets the EFB's)
    if (!wl_gx_target_resolvable(o, w, h) || x + o->width > w) {
        t.stats.skipped++;
        return false;
    }
    wl_gx_target_be_copy_begin();
    copying(what, o, 0);
    wl_gx_target_be_copy(o->memory, x, o->width, o->height,
                         o->format == WL_GX_TEX_RGB565 ? WL_GX_TARGET_COPY_RGB565 : WL_GX_TARGET_COPY_RGBA8,
                         !o->resident);
    copying(NULL, NULL, 0);
    WL_TEX_TRACE(wl_tex_trace_copy(WL_TEX_TRACE_COPY_RESOLVE, o->memory, x, o->width, o->height, o->format,
                                   wl_gx_target_bytes(o)));
    wl_gx_target_be_copy_end();
    t.stats.resolves++;
    t.stats.resolve_bytes += wl_gx_target_bytes(o);
    return true;
}

// The owning target's pixels into its memory; the target when it was copied.
static const WlGxTarget *resolve(void) {
    t.owner_dirty = false;
    if (!resolve_at(&t.owner, 0, "a render target's image")) {
        return NULL;
    }
    t.resolved = t.owner;
    return &t.resolved;
}

// The side target's pixels into its memory, if it was drawn into since its last resolve (wl_gx_target_side_resolved
// names it then)
static void side_resolve(void) {
    if (!side.live || !side.dirty) {
        return;
    }
    side.dirty = false;
    if (!resolve_at(&side.target, side.x, "a render target's image, beside the owner")) {
        return;
    }
    t.stats.side_resolves++;
    // (its memory is the GPU's now, as the caller marks its own descriptor at a resolve: resident)
    side.target.resident = true;
    side.resolved = side.target;
    side.resolved_now = true;
}

// The columns the side targets drew in, when the back buffer takes the EFB back undrawn: cleared to the frame's colour,
// as they were before. A target at the EFB's origin leaves its pixels where the back buffer's picture will not reach
// (FFXI's world, under the stretch drawn over it), but none reached the columns right of the owner before; a picture
// drawn narrower, its bars shown, would show the tile there. (The back buffer drawn: the side was placed only where its
// park covers, and the put-back covers it: restore.) One colour quad of the tile's size
static void side_wipe(void) {
    uint32_t bw, bh, x1, h;
    if (side.used_x1 <= side.used_x0 || side.used_h == 0u) {
        return;
    }
    if (!t.drawn) {
        back_size(&bw, &bh);
        x1 = side.used_x1 < bw ? side.used_x1 : bw;
        h = side.used_h < bh ? side.used_h : bh;
        if (side.used_x0 < x1 && h != 0u) {
            wl_gx_target_be_scissor(0, bw, bh);
            wl_gx_target_be_clear(true, false, t.frame_clear, 1.0f, (int)side.used_x0, 0, (int)(x1 - side.used_x0),
                                  (int)h, bw, bh);
            t.stats.side_wipes++;
        }
    }
    side.used_x1 = side.used_h = 0;
}

// The side given up: its picture resolved first if it has a new one
static void side_drop(void) {
    side_resolve();
    side.live = false;
    side.current = false;
}

void wl_gx_target_set_side(bool on) {
    side.on = on;
}

bool wl_gx_target_side_on(void) {
    return side.on;
}

const WlGxTarget *wl_gx_target_side_resolved(void) {
    return side.resolved_now ? &side.resolved : NULL;
}

uint32_t wl_gx_target_origin(void) {
    return side.current ? side.x : 0u;
}

bool wl_gx_target_on_side(void) {
    return side.current;
}

static const void *key_of(const WlGxTarget *target) {
    return target->id != NULL ? target->id : target->memory;
}

bool wl_gx_target_is_side(const void *id) {
    return side.live && id != NULL && key_of(&side.target) == id;
}

bool wl_gx_target_held(const void *id) {
    return id != NULL && ((t.owner_is_target && key_of(&t.owner) == id) || wl_gx_target_is_side(id));
}

const WlGxTarget *wl_gx_target_flush(const void *id) {
    side.resolved_now = false;
    if (wl_gx_target_is_side(id) && !side.current) {
        side_resolve();
        return wl_gx_target_side_resolved();
    }
    if (side.current && t.owner_is_target && id != NULL && key_of(&t.owner) == id && t.owner_dirty) {
        // (the owner, kept in the EFB under the side target's draws: copied out, kept there)
        return resolve();
    }
    return NULL;
}

// Where `target` can be drawn beside the owning target (its column in *x), if it can: within the room, right of the
// owner's scissor, over none of the back buffer's pixels that are not parked
static bool side_fits(const WlGxTarget *target, uint32_t *x) {
    uint32_t rw, rh, bw, bh, ow, oh, sw, sh, at;
    if (!side.on || !t.owner_is_target || target == NULL) {
        return false;
    }
    wl_gx_target_room(&rw, &rh);
    back_size(&bw, &bh);
    wl_gx_target_scissor_size(&t.owner, rw, rh, &ow, &oh);
    wl_gx_target_scissor_size(target, rw, rh, &sw, &sh);
    at = (ow + 7u) & ~7u; // (the copy's source from a column of whole tiles)
    // (the whole target, resolvable from there: one that is clipped or has no copy takes the EFB the usual way)
    if (sw != target->width || sh != target->height || at + sw > rw || sh > rh ||
        !wl_gx_target_resolvable(target, rw, rh)) {
        return false;
    }
    // (nothing larger than the owner: the world beside a 16x16 probe or a shadow at the origin would be copied out
    // whole at its first draw with depth, and kept from the side for good. The side is for the small target that
    // comes and goes while the large one stays)
    if ((uint64_t)sw * sh > (uint64_t)ow * oh) {
        return false;
    }
    // (the back buffer's pixels there, when it was drawn this frame: parked, or the target cannot draw over them.
    // Undrawn, it is the frame's clear as under the owner, which a target at the origin draws over as well)
    if (t.drawn && at < bw) {
        uint32_t need_w = at + sw < bw ? at + sw : bw, need_h = sh < bh ? sh : bh;
        if (!t.parked || t.cover_w < need_w || t.cover_h < need_h) {
            t.stats.side_refused++;
            return false;
        }
    }
    *x = at;
    return true;
}

const WlGxTarget *wl_gx_target_use(const WlGxTarget *target) {
    return wl_gx_target_use_ex(target, true);
}

const WlGxTarget *wl_gx_target_use_ex(const WlGxTarget *target, bool may_side) {
    const WlGxTarget *resolved = NULL;
    uint32_t at;
    side.resolved_now = false;
    if (side.live) {
        if (target != NULL && key_of(&side.target) == key_of(target)) {
            side.target = *target; // (the descriptor as the caller has it now)
            if (may_side) {
                // (the side target again: its pictures so far are there still)
                if (!side.current) {
                    uint32_t rw, rh, sw, sh;
                    wl_gx_target_room(&rw, &rh);
                    wl_gx_target_scissor_size(target, rw, rh, &sw, &sh);
                    wl_gx_target_be_scissor(side.x, sw, sh);
                    side.current = true;
                    t.stats.side_returns++;
                }
                side.dirty = true;
                return NULL;
            }
            // (to the EFB's origin: its picture copied out first, for the caller to draw back there)
            side_drop();
        } else if (side.current && target != NULL && t.owner_is_target && key_of(&t.owner) == key_of(target)) {
            // (the owner again: it never left)
            uint32_t rw, rh, sw, sh;
            t.owner = *target;
            t.owner_dirty = true;
            wl_gx_target_room(&rw, &rh);
            wl_gx_target_scissor_size(&t.owner, rw, rh, &sw, &sh);
            wl_gx_target_be_scissor(0, sw, sh);
            side.current = false;
            return NULL;
        } else if (!side.current &&
                   (target == NULL ? !t.owner_is_target : (t.owner_is_target && key_of(&t.owner) == key_of(target)))) {
            if (target != NULL) {
                t.owner = *target;
                t.owner_dirty = true;
            }
            return NULL;
        } else {
            // (another surface: the side's picture copied out, its columns given up)
            side_drop();
        }
    } else if (target == NULL ? !t.owner_is_target : (t.owner_is_target && key_of(&t.owner) == key_of(target))) {
        if (target != NULL) {
            t.owner = *target; // (the descriptor as the caller has it now)
            t.owner_dirty = true;
        }
        return NULL;
    }
    if (may_side && side_fits(target, &at)) {
        // (beside the owner: nothing resolved, the back buffer's put-back to cover its columns too)
        uint32_t rw, rh, sw, sh;
        wl_gx_target_room(&rw, &rh);
        wl_gx_target_scissor_size(target, rw, rh, &sw, &sh);
        wl_gx_target_be_scissor(at, sw, sh);
        t.bars_dirty = true;
        t.spill_w = at + sw > t.spill_w ? at + sw : t.spill_w;
        t.spill_h = sh > t.spill_h ? sh : t.spill_h;
        side.live = side.current = side.dirty = true;
        side.x = at;
        side.target = *target;
        if (side.used_x1 <= side.used_x0) {
            side.used_x0 = at;
            side.used_x1 = at + sw;
        } else {
            side.used_x0 = at < side.used_x0 ? at : side.used_x0;
            side.used_x1 = at + sw > side.used_x1 ? at + sw : side.used_x1;
        }
        side.used_h = sh > side.used_h ? sh : side.used_h;
        t.stats.sides++;
        return NULL;
    }
    uint32_t w, h, sw = 0, sh = 0, pw, ph;
    back_size(&w, &h);
    if (target != NULL) {
        uint32_t rw, rh;
        wl_gx_target_room(&rw, &rh); // (the back buffer's size, or with EFB targets the EFB's)
        wl_gx_target_scissor_size(target, rw, rh, &sw, &sh);
    }
    // the one leaving (the back buffer leaves only for a target)
    if (!t.owner_is_target) {
        wl_gx_target_depth_restore(); // (the depth it keeps is the back buffer's, and its block the park's)
        if (t.drawn && !t.parked) {
            park_size(sw, sh, &pw, &ph);
            park(pw, ph);
        }
    } else {
        resolved = resolve();
    }
    // the one coming
    if (target == NULL) {
        restore();
        side_wipe();
        t.owner_is_target = false;
    } else {
        park_size(sw, sh, &pw, &ph);
        if (t.parked && (pw > t.cover_w || ph > t.cover_h)) {
            // a target larger than the part parked (or one with whole parks asked for since the
            // park): the back buffer put back (the last target's pixels are resolved), then parked
            // again, the larger part
            park_size(pw > t.cover_w ? pw : t.cover_w, ph > t.cover_h ? ph : t.cover_h, &pw, &ph);
            restore();
            park(pw, ph);
        }
        wl_gx_target_be_scissor(0, sw, sh);
        t.bars_dirty = true;
        t.spill_w = sw > t.spill_w ? sw : t.spill_w;
        t.spill_h = sh > t.spill_h ? sh : t.spill_h;
        t.owner = *target;
        t.owner_is_target = true;
        t.owner_dirty = true;
    }
    return resolved;
}

const WlGxTarget *wl_gx_target_current(void) {
    return side.current ? &side.target : t.owner_is_target ? &t.owner : NULL;
}

const void *wl_gx_target_parked_colour(uint32_t *w, uint32_t *h) {
    if (!t.parked || !t.owner_is_target || t.colour == NULL || t.parked_w == 0u) {
        return NULL;
    }
    *w = t.parked_w;
    *h = t.parked_h;
    return t.colour;
}

void wl_gx_target_set_lazy_depth(bool on) {
    t.lazy_depth = on;
}

void wl_gx_target_set_park_whole(bool on) {
    t.park_whole = on;
}

// (the restore's quad over the target's own memory, colour alone, within a scissor of the part; then the target's
// scissor again)
bool wl_gx_target_reload(uint32_t w, uint32_t h) {
    uint32_t rw, rh, sw, sh;
    // (a side target's at its column)
    const WlGxTarget *o = side.current ? &side.target : &t.owner;
    uint32_t x = side.current ? side.x : 0u;
    if (!t.owner_is_target || o->memory == NULL || o->format != WL_GX_TEX_RGBA8) {
        return false;
    }
    wl_gx_target_room(&rw, &rh); // (the back buffer's size, or with EFB targets the EFB's)
    wl_gx_target_scissor_size(o, rw, rh, &sw, &sh);
    w = w < sw ? w : sw;
    h = h < sh ? h : sh;
    if (w == 0u || h == 0u) {
        return false;
    }
    wl_gx_target_be_scissor(x, w, h);
    wl_gx_target_be_restore(o->memory, NULL, x, o->width, o->height, rw, rh);
    wl_gx_target_be_scissor(x, sw, sh);
    t.stats.reloads++;
    t.stats.reload_pixels += (uint64_t)w * h;
    return true;
}

bool wl_gx_target_depth_write(void) {
    size_t bytes;
    if (!t.owner_is_target || !t.parked || t.depth_parked) {
        return false;
    }
    // (the EFB's depth there is still the back buffer's, copied before the draw that is to write it,
    // into a block asked for now)
    bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, t.parked_w, t.parked_h);
    if (!block_at_least(&t.depth, &t.depth_bytes, &t.depth_clean, bytes)) {
        wl_gx_fb(WL_GX_FB_TARGET_DEPTH_PARK_FAILED);
        WL_LOG_W(TAG, "no memory to park the back buffer's depth (%u bytes): a target's draws go over it",
                 (unsigned)bytes);
        return false;
    }
    wl_gx_target_be_copy_begin();
    copying("the back buffer's park, its depth", NULL, t.depth_bytes);
    wl_gx_target_be_copy(t.depth, t.parked_x, t.parked_w, t.parked_h, WL_GX_TARGET_COPY_Z24X8, t.depth_clean < bytes);
    copying(NULL, NULL, 0);
    wl_gx_target_be_copy_end();
    t.depth_clean = t.depth_clean > bytes ? t.depth_clean : bytes;
    t.depth_parked = true;
    t.stats.depths++;
    t.stats.depth_bytes += bytes;
    return true;
}

bool wl_gx_target_depth_save(void) {
    uint32_t bw, bh, x, w;
    size_t bytes;
    if (t.depth_saved) {
        return true;
    }
    if (t.owner_is_target) {
        return false;
    }
    back_size(&bw, &bh);
    picture_columns(bw, &x, &w);
    // (the colour's block, the size of the back buffer's RGBA8 as a Z24X8 copy is: no park is made while the back
    // buffer owns the EFB, and a target taking it puts this depth back first)
    bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, bw, bh);
    if (w == 0u || bh == 0u || !block_at_least(&t.colour, &t.colour_bytes, &t.colour_clean, bytes)) {
        t.stats.depth_save_failed++;
        return false;
    }
    // (the copy is the picture's columns, `w` wide: it invalidates, and makes clean, its own bytes alone, not the
    // block's. The switch "targetcleanold": the back buffer's whole size counted clean, as before, so that a later
    // copy as wide as the back buffer, a squeeze, left the lines past the picture's in the processor's cache)
    size_t copy_bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, w, bh);
    size_t made_clean = g_clean_old ? bytes : copy_bytes;
    wl_gx_target_be_copy_begin();
    copying("the back buffer's depth kept, in the park's colour block", NULL, t.colour_bytes);
    wl_gx_target_be_copy(t.colour, x, w, bh, WL_GX_TARGET_COPY_Z24X8, t.colour_clean < made_clean);
    copying(NULL, NULL, 0);
    wl_gx_target_be_copy_end();
    WL_TEX_TRACE(wl_tex_trace_copy(WL_TEX_TRACE_COPY_PARK_Z, t.colour, x, w, bh, WL_GX_TEX_RGBA8, bytes));
    t.colour_clean = t.colour_clean > made_clean ? t.colour_clean : made_clean;
    t.depth_saved = true;
    t.saved_x = x;
    t.saved_w = w;
    t.saved_h = bh;
    t.stats.depth_saves++;
    t.stats.depth_bytes += wl_gx_tex_bytes(WL_GX_TEX_RGBA8, w, bh);
    return true;
}

void wl_gx_target_depth_restore(void) {
    uint32_t bw, bh;
    if (!t.depth_saved) {
        return;
    }
    t.depth_saved = false;
    if (t.owner_is_target) {
        return; // (not reached: a target taking the EFB puts it back first)
    }
    back_size(&bw, &bh);
    wl_gx_target_be_scissor(0, bw, bh);
    wl_gx_target_be_restore_depth(t.colour, t.saved_x, t.saved_w, t.saved_h, bw, bh);
    t.stats.depth_restores++;
}

bool wl_gx_target_depth_saved(void) {
    return t.depth_saved;
}

const void *wl_gx_target_depth_copy(uint32_t *x, uint32_t *w, uint32_t *h) {
    if (!t.depth_saved || t.owner_is_target || t.colour == NULL) {
        return NULL;
    }
    *x = t.saved_x;
    *w = t.saved_w;
    *h = t.saved_h;
    return t.colour;
}

void wl_gx_target_drawn(void) {
    if (!t.owner_is_target) {
        t.drawn = true;
    }
}

void wl_gx_target_frame_ending(void) {
    t.depth_saved = false; // (the frame's depth is not shown)
    if (t.owner_is_target) {
        (void)wl_gx_target_use(NULL);
    }
    bars_blacken();
}

void wl_gx_target_clear(bool colour, bool depth, uint32_t rgba, float z, int x, int y, int w, int h) {
    uint32_t bw, bh;
    // (the clear's quad is projected over this size: with a target larger than the back buffer owning the EFB, the
    // EFB's room, or GX clips the rows past the back buffer's height and they keep the EFB's old pixels)
    if (t.owner_is_target) {
        wl_gx_target_room(&bw, &bh);
    } else {
        back_size(&bw, &bh);
    }
    z = z < 0.0f ? 0.0f : z > 1.0f ? 1.0f : z;
    if (depth) {
        (void)wl_gx_target_depth_write();
    }
    wl_gx_target_be_clear(colour, depth, rgba, z, x, y, w, h, bw, bh);
    t.stats.clears++;
    t.stats.clear_pixels += (uint64_t)(w > 0 ? w : 0) * (uint64_t)(h > 0 ? h : 0);
}

bool wl_gx_target_squeeze(uint32_t x, uint32_t w) {
    uint32_t bw, bh;
    back_size(&bw, &bh);
    if (w == 0u || x + w > bw) {
        return false;
    }
    // (the block a park copies the colour into, free at the end of a frame: made as large as the
    // back buffer where a park's is smaller)
    size_t squeeze_bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, bw, bh);
    if (!block_at_least(&t.colour, &t.colour_bytes, &t.colour_clean, squeeze_bytes)) {
        wl_gx_fb(WL_GX_FB_TARGET_SQUEEZE_FAILED);
        if (!t.squeeze_warned) {
            t.squeeze_warned = true;
            WL_LOG_W(TAG, "no memory to narrow the picture (%u bytes): it is shown the full width",
                     (unsigned)wl_gx_tex_bytes(WL_GX_TEX_RGBA8, bw, bh));
        }
        return false;
    }
    t.parked = false;
    t.depth_parked = false;
    t.depth_saved = false;
    copying("the picture narrowed, in the park's colour block", NULL, t.colour_bytes);
    wl_gx_target_be_squeeze(t.colour, bw, bh, x, w, t.colour_clean < squeeze_bytes);
    copying(NULL, NULL, 0);
    t.colour_clean = t.colour_clean > squeeze_bytes ? t.colour_clean : squeeze_bytes;
    t.stats.squeezes++;
    t.stats.squeeze_bytes += squeeze_bytes;
    return true;
}

void wl_gx_target_stats(WlGxTargetStats *out, bool reset) {
    *out = t.stats;
    out->held = t.colour_bytes + t.depth_bytes;
    if (reset) {
        memset(&t.stats, 0, sizeof t.stats);
    }
}
