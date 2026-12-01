// SPDX-License-Identifier: MIT
// Render targets on GX's one frame buffer. GX draws into a single EFB; the back buffer has it for
// the frame, and a draw into any other surface (a texture to render into, a reflection, a
// screen-in-the-world) takes it over:
//
//  - the back buffer, if anything was drawn into it, is parked first: its colour and its depth, as
//    much of them as the target can draw over (its scissor, from the EFB's origin), are copied out
//    of the EFB into memory of the layer's own; a larger target coming while it is parked has the
//    back buffer put back and parked again, the larger part;
//  - the target is drawn at the EFB's origin, within a scissor of its size, which the caller's draws
//    and clears must keep to (the part of the back buffer outside it is not parked);
//  - when another surface takes the EFB, the target's pixels are copied into its own memory in
//    GX's texture format (resolved), so that a texture object over that memory shows them;
//  - the back buffer is put back by a quad that writes the parked colour and, through a Z texture,
//    the parked depth.
//
// Once the frame has begun, a clear of part of the EFB is a quad too (wl_gx_target_clear): GX's
// own clear belongs to the display copy.
//
// The layer decides nothing about what a target is for; the caller says which surface it draws
// into (wl_gx_target_use) before each draw, and the layer does the rest. The target descriptors
// are the caller's: the layer keeps a copy of the owner's.
//
// Not allowed with a display list recording. The functions that draw bypass the wl_gx state
// shadow and call wl_gx_invalidate_shadow themselves; what they leave in GX, for a caller that
// draws with GX itself, is listed with wl_gx_target_use. The host backend keeps the same
// bookkeeping and records what the GPU would have been asked (host/gx_target_host.h).
#pragma once

#include "wl/platform/platform.h"

typedef struct {
    const void *id;    // what makes a surface the same surface: any address the caller owns (never the back buffer's: that is NULL)
    void *memory;      // where a resolve writes the image: 32-byte aligned, wl_gx_tex_bytes(format, width, height) bytes; NULL: not resolved
    uint16_t width, height; // pixels: multiples of 4, within the back buffer's size to be resolved (a larger target can still be drawn)
    uint8_t format;    // WlGxTexFormat: WL_GX_TEX_RGBA8 or WL_GX_TEX_RGB565 (anything else is not resolved)
    uintptr_t user;    // the caller's own word, handed back with the target when it is resolved
    // `memory` has been resolved into already (or filled by wl_gx_copy_efb_texture) and the processor has
    // not touched it since: the resolve then leaves the processor's cache alone, which holds none of it.
    // false (the zero value): the resolve invalidates the range first
    bool resident;
} WlGxTarget;

typedef struct {
    uint32_t parks;     // back buffers parked
    uint32_t restores;  // ...and put back (a restore with nothing parked, or nothing drawn over, is not counted)
    uint64_t restored_pixels; // the pixels the restores put back (the parts the targets drew over)
    uint32_t resolves;  // targets copied into their memory
    uint32_t skipped;   // targets left without a copy (no memory, a format or size that has none)
    uint32_t clears;    // wl_gx_target_clear quads
    uint64_t clear_pixels; // ...their rectangles' pixels
    uint32_t squeezes;  // wl_gx_target_squeeze: finished pictures narrowed
    uint32_t depths;    // back buffer depths parked (each park's, or with lazy depth only those a target wrote over)
    uint32_t bars_parks; // targets that took the EFB without a park: they draw only over the bars of a picture
                         // drawn narrow (wl_gx_target_set_picture)
    uint32_t bar_clears; // the bars of a picture drawn narrow blackened at the end of a frame (targets drew there)
    // the bytes copied out of the EFB, by kind (wl_gx_tex_bytes of each copy): the back buffer's colour and
    // depth parked, the targets resolved, the finished pictures narrowed
    uint64_t park_bytes, depth_bytes, resolve_bytes, squeeze_bytes;
    uint32_t depth_saves, depth_restores; // wl_gx_target_depth_save's copies, wl_gx_target_depth_restore's quads
    uint32_t depth_save_failed;           // ...saves with no memory for the copy
    size_t held;        // the bytes the park's blocks hold now, from the allocator (not reset: a census's)
    uint32_t reloads;   // wl_gx_target_reload's quads
    uint64_t reload_pixels; // ...the pixels they drew back
    // side targets (wl_gx_target_set_side): targets placed beside the owner, the times the draws went back into one
    // already there, its resolves (counted in `resolves` too), and the targets that would have fitted but for the
    // back buffer's pixels under them (drawn and not parked there); the side's columns cleared to the frame's colour
    // when the back buffer took the EFB back undrawn (one quad each)
    uint32_t sides, side_returns, side_resolves, side_refused, side_wipes;
} WlGxTargetStats;

// Whether a target can be resolved at all in a back buffer of `back_w` by `back_h` pixels, and the
// bytes its image takes (0 when it cannot). Pure.
bool wl_gx_target_resolvable(const WlGxTarget *target, uint32_t back_w, uint32_t back_h);
size_t wl_gx_target_bytes(const WlGxTarget *target);
// The scissor a target is drawn within: its size, but no larger than the back buffer.
void wl_gx_target_scissor_size(const WlGxTarget *target, uint32_t back_w, uint32_t back_h, uint32_t *w, uint32_t *h);

// The part of the EFB the back buffer is: parked and put back, the bounds of a target's copy, the
// coordinates of the quads. Default: the video mode's framebuffer width by its EFB height.
void wl_gx_target_set_back_buffer_size(uint32_t width, uint32_t height);

// Where the parked colour and depth come from: two blocks of wl_gx_tex_bytes(WL_GX_TEX_RGBA8, w, h)
// bytes (the part parked: a target's scissor, in whole 4 by 4 tiles), 32-byte aligned, asked for at
// the first park and kept; a park that needs more gives them back and asks for larger ones. `alloc`
// returns NULL when it has none: the back buffer is then not parked (a target's draws go over it)
// and the next park asks again. Default: aligned_alloc and free. The blocks are given back to
// `release` by wl_gx_shutdown and when the back buffer's size changes. The processor never touches
// the blocks: the layer invalidates its cache over a block once, at the first copy into it.
typedef void *(*WlGxTargetAlloc)(size_t bytes);
typedef void (*WlGxTargetFree)(void *memory);
void wl_gx_target_set_allocator(WlGxTargetAlloc alloc, WlGxTargetFree release);

// The surface the next draws (and clears) are into: `target`, or the back buffer for NULL. A
// target that is not the owner already takes the EFB: the owner leaves it (a back buffer with
// something drawn into it is parked, as much as `target` can draw over; a target is resolved) and
// `target` comes (the back buffer is put back, with the scissor of the whole of it; a target gets a
// scissor of its size, and the back buffer is parked again, the larger part, if the target is
// larger than the part parked). The
// owner at the start of a frame is the back buffer (wl_gx_begin_frame), and wl_gx_end_frame puts
// it back if a target has the EFB.
//
// Returns the target that was resolved by the change (the layer's copy of its descriptor, valid
// until the next call), or NULL when none was: the owner was the back buffer, was already the
// owner, or had nothing to copy to (counted in the stats' `skipped`).
//
// What this leaves in GX, for a caller that draws with GX itself: the scissor, which its draws into a
// target must keep (set it again after anything that changes it); and, after a back buffer is put
// back, everything wl_gx_target_clear leaves. Nothing else changes.
const WlGxTarget *wl_gx_target_use(const WlGxTarget *target);
// The owner (the layer's copy of its descriptor), or NULL for the back buffer; while the draws go into a side target
// (below), that target.
const WlGxTarget *wl_gx_target_current(void);

// Side targets (xi shadow, 2026-11-23; off by default): GX's EFB is 640 by 528, and a target at its origin narrower
// than that leaves columns free. With sides on, a target that comes while another target owns the EFB, and fits in the
// columns right of the owner's scissor (from its width rounded up to 8: that column plus its own width within the
// room, wl_gx_target_room, its height within the room's), is drawn there instead, the owner kept in the EFB:
//  - the owner is not resolved, and its draws need nothing drawn back when they come again;
//  - the side target's picture is copied out (resolved) only when it must be: when wl_gx_target_flush asks (a draw
//    is about to sample it, it is read back), when another surface takes the EFB, and at the frame's end (and the
//    owner's, while the draws go into the side target, only when wl_gx_target_flush asks or it leaves);
//  - a draw into the side target while it is there keeps the pictures drawn before (nothing reloaded).
// The caller draws into it with its viewport and scissor moved right by wl_gx_target_origin (the scissor is set here,
// at (origin, 0) of its size). Nothing else is placed: not over the back buffer (the owner must be a target), not when
// the back buffer was drawn this frame and its park does not cover those columns (counted, `side_refused`), not a
// target that cannot be resolved or is larger than the room, not one of more pixels than the owner (the world beside a
// small target at the origin would leave at its first draw with depth: the side is for the small target that comes and
// goes), not when the caller says no (wl_gx_target_use_ex: a target drawn with a depth test or writes, whose depth
// there is not its own). When the back buffer takes the EFB back undrawn, the columns the side targets drew in are
// cleared to the frame's colour (wl_gx_target_frame_begun's; counted, `side_wipes`), as nothing at the origin reached
// them before. The PS2's GS draws a character's shadow into its second drawing context, beside the frame it is drawing
// (FFXI's ko_shadow.cpp); this is that, for any target that fits. Taken at once (a target already beside the owner stays there until it leaves).
void wl_gx_target_set_side(bool on);
bool wl_gx_target_side_on(void);
// wl_gx_target_use, with `may_side` false when `target` must be drawn at the EFB's origin: one beside the owner then
// leaves the side (resolved) and takes the EFB the usual way, its picture to be drawn back by the caller
// (wl_gx_target_reload). wl_gx_target_use(target) is wl_gx_target_use_ex(target, true).
const WlGxTarget *wl_gx_target_use_ex(const WlGxTarget *target, bool may_side);
// The side target the last wl_gx_target_use or _use_ex resolved (the layer's copy, valid until the next of those
// calls or wl_gx_target_flush), or NULL. wl_gx_target_use returns the owner's resolve alone: a caller that keeps
// pictures by their resolves asks this after each.
const WlGxTarget *wl_gx_target_side_resolved(void);
// A target with its picture in the EFB that the draws are not going into now, resolved if it has been drawn into
// since its last resolve: the side target while the draws go into the owner, or the owner while they go into the side
// target (a draw is about to sample it, or it is read back). That target (the layer's copy, valid until the next call
// of these), or NULL: no such target of `id` (its id, or memory), or nothing new to copy. The EFB, and which target
// the draws go into, are unchanged.
const WlGxTarget *wl_gx_target_flush(const void *id);
// The EFB's column the surface drawn into starts at: a side target's, else 0.
uint32_t wl_gx_target_origin(void);
// Whether the draws go into a side target now.
bool wl_gx_target_on_side(void);
// Whether the target of `id` (its id, or memory) has its picture in the EFB now: the owner, or the side target.
bool wl_gx_target_held(const void *id);
// Whether the side target is the one of `id` (its picture beside the owner now).
bool wl_gx_target_is_side(const void *id);
// The back buffer's colour as it was parked, while it is (a target has the EFB): a texture's image
// in WL_GX_TEX_RGBA8 of *w by *h pixels (the part parked, from the EFB's origin, or from the picture's
// first column: wl_gx_target_set_picture), valid until the
// back buffer is put back. NULL when nothing is parked. For a caller that reads the picture it
// was drawing as a texture while drawing into a target.
const void *wl_gx_target_parked_colour(uint32_t *w, uint32_t *h);
// The columns [x, x + w) of the back buffer that hold its picture, which its caller draws there narrow
// itself (a 4:3 picture on a 16:9 screen: video_mode.h's pillarbox, drawn into the middle three quarters
// instead of narrowed by wl_gx_target_squeeze); the rest of it (the bars) is black. Parks and restores
// keep to those columns (a target that draws only over the bars, from the EFB's origin, parks nothing;
// wl_gx_target_parked_colour is the picture's columns alone), and wl_gx_end_frame blackens the bars
// when a target or a clear of another colour drew over them. w 0 (the default): all of the back buffer.
// Taken at the next park; give it between frames.
void wl_gx_target_set_picture(uint32_t x, uint32_t w);
// The picture's columns (wl_gx_target_set_picture): false when it is all of the back buffer.
bool wl_gx_target_picture(uint32_t *x, uint32_t *w);
// Whether the columns beside the picture are shown (true, the default: the bars of a pillarbox, blackened as
// wl_gx_target_set_picture says) or not (false: the display copy takes the picture's columns alone, so that
// the rest of the EFB is free for targets and is never blackened).
void wl_gx_target_set_bars_shown(bool shown);
// Whole parks (off by default): a park keeps all of the back buffer, not only the part the target
// coming can draw over, so that wl_gx_target_parked_colour has the whole picture so far, for a
// caller that reads it as a texture while drawing into a smaller target. Taken at the next park, and
// by a target taking the EFB from another while the back buffer is parked in part (it is put back and
// parked again whole): a caller may turn it on for the targets that read the picture alone.
void wl_gx_target_set_park_whole(bool on);
// The target that has the EFB given its own picture back, as its last resolve left it in its memory (RGBA8
// only), over [0, w) by [0, h) of it (within its scissor): for a caller whose target took the EFB again after
// other targets drew over that part of it, whose pictures are surfaces that keep what was drawn into them
// (Direct3D's render targets). The depth is left as it is. False when nothing was drawn back (no target has
// the EFB, it has no memory, it is RGB565, or the part is empty). While the draws go into a side target, its
// picture, at its column.
bool wl_gx_target_reload(uint32_t w, uint32_t h);
// EFB targets (off by default): a target may be as large as the EFB (WL_GX_TARGET_EFB_W by _H, larger than a back
// buffer of 640 by 480): it draws and is resolved within that room, its rows past the back buffer's in the EFB's
// rows below the picture (never shown; a park and its put-back keep to the back buffer). Off: a target is clipped to
// the back buffer's size and one larger is not resolved. wl_gx_target_room: the room a target has now.
#define WL_GX_TARGET_EFB_W 640u
#define WL_GX_TARGET_EFB_H 528u
void wl_gx_target_set_efb_targets(bool on);
void wl_gx_target_room(uint32_t *w, uint32_t *h);
// Lazy depth (off by default): a park copies the back buffer's colour alone, and its depth only when
// a target is about to write depth (wl_gx_target_depth_write), so that targets drawn without a depth
// test (a shadow's picture, a blur) cost one copy out of the EFB fewer and a put-back without a Z
// texture. A caller that turns it on calls wl_gx_target_depth_write before every draw that writes
// depth into a target (wl_gx_target_clear does it for its own).
void wl_gx_target_set_lazy_depth(bool on);
// The park's blocks given back only once the GPU is done with them (RVL SDK GX.pdf 13.6 p145): a wait for it that
// timed out keeps them (a larger block not taken, the park refused; given back at the next wait that passes), and
// wl_gx_target_fence_kept counts those times. `old`: given back after the wait whatever it found, as before (the
// times it timed out counted all the same).
void wl_gx_target_set_fence_old(bool old);
uint32_t wl_gx_target_fence_kept(void);
// With lazy depth: the next draw writes depth into the target that owns the EFB. The back buffer's
// depth is parked first if it is not yet (it is still in the EFB: no target has written depth since
// the park). Nothing for the back buffer, without a park, or once it is parked. (xi texfirst, 2026-11-23) True when it
// sent the depth's copy out of the EFB (the caller's GX state then to be set again), false otherwise.
bool wl_gx_target_depth_write(void);
// The back buffer's depth kept, for a title's draws that write depths only to have later draws fail GX's depth
// test there (xbox/gpu/nv2a_stencil.h, a second stencil bit): a copy of its picture's columns out of the EFB into
// the block a park keeps for the colour (idle while the back buffer owns the EFB; as large as the back buffer, as
// wl_gx_target_squeeze makes it). false, nothing kept, when a target owns the EFB or there is no memory; true when
// a depth is kept already.
bool wl_gx_target_depth_save(void);
// The depth wl_gx_target_depth_save kept, written back over the back buffer's by a quad that writes depth alone
// (its colour and alpha untouched); nothing when none is kept. A target taking the EFB, and the frame's end, put
// it back first. Leaves in GX what wl_gx_target_clear does, the scissor all of the back buffer, and texture
// maps 0 and 1.
void wl_gx_target_depth_restore(void);
bool wl_gx_target_depth_saved(void);
// The depth wl_gx_target_depth_save keeps: its block (a Z24X8 copy, which reads as RGBA8 with A 0xFF and the depth's
// bytes from the highest in R, G, B: RVL SDK GXSetTexCopyDst, GC Graphics Programmer's Guide 8.x), the back buffer's
// columns [x, x + w) and rows [0, h) it holds; NULL when none is kept (xbox/gpu/nv2a_stencil.h's lift reads it).
const void *wl_gx_target_depth_copy(uint32_t *x, uint32_t *w, uint32_t *h);
// The caller is drawing into the owner now. Only the back buffer's is recorded: it decides whether
// a target taking the EFB parks it.
void wl_gx_target_drawn(void);

// Clears a rectangle of the owner (pixels from its top left, within its size) with a quad: its
// colour and alpha (`rgba`, 0xRRGGBBAA) where `colour`, its depth (`z`, 0 near to 1 far, clamped)
// where `depth`. The frame must have begun.
//
// Leaves in GX: the projection (an orthographic one over the back buffer's pixels), the viewport
// (all of the back buffer), the position matrix 0 (the identity, current), blending off, the alpha
// test always passing, culling off, the colour and alpha update as asked, the depth test always
// passing and writing only where `depth`, the vertex descriptor and format 0 (positions, and
// texture coordinate 0 for a restore), the texture coordinate generator 0, no colour channels, one
// or two TEV stages, and no indirect stages. The caller sets again what it needs from that.
void wl_gx_target_clear(bool colour, bool depth, uint32_t rgba, float z, int x, int y, int w, int h);

// The finished back buffer narrowed into columns [x, x + w) of itself, black on each side: the
// picture of a 4:3 game on a 16:9 screen (video_mode.h). For the end of the frame, once the back
// buffer owns the EFB again (wl_gx_end_frame does it before the display copy); the EFB's contents
// are replaced and its depth cleared. It borrows the memory a park keeps for the back buffer's
// colour (asked from the allocator, as large as the back buffer, at the first call, the park's
// smaller block given back; parks then use it, so a program that parks pays the 1.2 MiB once).
// Returns false, leaving the EFB as it was, for a bad range or
// when there is no memory. Leaves in GX what wl_gx_target_clear does, and the texture map 0.
bool wl_gx_target_squeeze(uint32_t x, uint32_t w);

void wl_gx_target_stats(WlGxTargetStats *out, bool reset);

// The switch targetverify (off by default; WL_XB_TARGETVERIFY on the host): whether a copy into memory that is not
// invalidated again (a resident target's resolve, wl_gx_copy_efb_texture_again, a squeeze into the park's block)
// finds a line of it in the processor's cache. A modified line there is written back whenever it is cast out (OS
// 5.3 p.36), over the GPU's picture; a clean one is what a read returns instead of it. On the console one such copy
// in `every` (0: off) is waited for (wl_gx_sync), its range read cached and through the uncached mirror and
// compared line by line (gx_reach.h, wl_gx_reach_lines_differ), then invalidated (the compare's own lines dropped,
// the picture kept); logged ("TARGETVERIFY") at the first findings and at 1, 10, 100... copies sampled. A line
// whose bytes the copy wrote again the same is not seen: the counts are a floor. On the host (one memory) the
// FIFO checker's rule instead (host/gx_fifo_check_host.h: a processor's write over a copy's range before a copy
// into it that is not invalidated again).
void wl_gx_target_verify(uint32_t every);
// (the console's backends, after an EFB copy to a texture: gx_wii.c's, gx_target_wii.c's) `resident`: the copy
// did not invalidate its range first.
void wl_gx_target_verify_copy(void *dst, size_t bytes, bool resident, const char *what);
typedef struct {
    uint32_t copies;    // EFB copies to a texture seen while on
    uint32_t resident;  // ...of them not invalidated first
    uint32_t sampled;   // ...of those compared
    uint32_t with_lines; // ...of those with a line that differed
    uint32_t lines;     // the lines that differed, in all
    uint32_t timeouts;  // samples whose wait for the GPU timed out (not compared)
    // a finding's first line looked at again (the first TV logged in full): its memory changed after a second
    // wait (the GPU's write late, not the cache), the line modified in the processor's cache (a store: a dcbst
    // moved its bytes to memory, the GPU's put back after), clean there (a load brought it in), the data address
    // breakpoint armed on its first differing doubleword, and the accesses it caught
    uint32_t late, modified, clean, armed, caught;
} WlGxTargetVerifyStats;
void wl_gx_target_verify_stats(WlGxTargetVerifyStats *out);

// A finding's memory named (targetverify): `out` gets what the program knows of the bytes at `addr` (its
// regions, a guest frame's pool, the pages that map it): the runtime's; NULL (the default) names nothing.
typedef size_t (*WlGxTargetDescribeFn)(void *user, uintptr_t addr, char *out, size_t size);
void wl_gx_target_set_describer(WlGxTargetDescribeFn fn, void *user);
size_t wl_gx_target_describe(uintptr_t addr, char *out, size_t size);
// What the copy being made now is for (gx_target.c's own copies: a target's resolve, the back buffer's park,
// its depth), for a finding's log line: "" outside one.
size_t wl_gx_target_copy_owner(char *out, size_t size);
// The switch "targetcleanold" (WL_XB_TARGETCLEANOLD): a depth save (wl_gx_target_depth_save) counts the park's colour
// block clean as far as the back buffer's size, as before, though its copy (the picture's columns) invalidated
// only its own bytes: a squeeze after it then left the rest of the block's lines in the processor's cache.
void wl_gx_target_set_clean_old(bool old);
