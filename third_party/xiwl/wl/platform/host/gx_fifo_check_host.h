// SPDX-License-Identifier: MIT
// The host's FIFO checker: the vertices the Wii's direct layer would send read back as GX's command
// processor reads them, strictly. The host's direct layer (gx_direct_host.h) decodes a vertex by what
// each attribute IS (an indexed coordinate n from the array set for coordinate n, its words where the
// layout says), and gxsoft draws that, so it draws right whatever the console's GPU makes of the bytes.
// The console reads them by the registers alone: the vertex descriptor and formats
// (wl_gx_direct_descriptor, which gx_direct_wii.c sets GX's from), the array registers by slot (as
// gx_direct_wii.c's wl_gx_direct_array sets them, mirrored by the host's), and the bytes the FIFO
// writer's loops store (gx_pipe_words.h, run here into a buffer, in the 32-bit or 64-bit form the
// switch gxpipe32 picks). With the check on, every primitive sent as words or indices is:
//   - a desync when it has no vertices (GX's command of a count of 0: the direct layers refuse one before
//     its command), or when its bytes are not `count` vertices of the descriptor's size (on the console the
//     command processor then reads vertex data as commands: a hung GPU, Dolphin's resync a mess);
//   - a mismatch when a vertex read that way differs from the host's decoding (its position, normal,
//     colours as sent, coordinates and their q), bit for bit (an array register holding another
//     attribute's array: stripes, spikes).
// A primitive of WlGxDirectVertex vertices (wl_gx_direct_vertex: libogc's GX_Position3f32 and kin on
// the Wii) is counted as unchecked. The BP, XF and CP loads around the vertices are not modelled (the host
// writes none), but each is counted where the console sends it (gx_shadow.h's FIFO model), and one counted
// while a primitive has some of its bytes and owes more is a command inside it. Each indexed slot is read to
// its largest index (index * stride + the element) inside the memory its array lies in, when that memory was
// told (wl_gx_fifo_check_memory: the replay's allocators). Off by default (no cost); on with
// WL_XB_FIFOCHECK in the environment (a title's host run logs the first failure under [GXFIFO], and what
// was checked as it exits),
// `xbox_nv2a_replay --fifo-check`, or wl_host_gx_fifo_check(true).
#ifndef WL_PLATFORM_HOST_GX_FIFO_CHECK_HOST_H
#define WL_PLATFORM_HOST_GX_FIFO_CHECK_HOST_H

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_direct.h"

typedef struct WlGxFifoCheck {
    uint64_t primitives, vertices, bytes; // checked
    uint32_t desyncs, mismatches;         // primitives of a wrong size; primitives with a vertex read otherwise
    uint32_t unchecked;                   // primitives of WlGxDirectVertex vertices
    // the first failure: its draw (wl_host_gx_direct()'s stats.draws then), its layout, and what it was
    uint32_t first_draw;
    WlGxDirectLayout first_layout;
    char first[200];
    // the texture maps the draws read (wl_gx_fifo_check_maps): draws reading two maps whose texture memory
    // overlaps, draws reading a texture GX's rules refuse, the first of each (its draw, what)
    uint32_t maps_checked, tmem_overlaps, textures_refused;
    uint32_t tmem_overlaps_used; // of the overlaps, those on a half its texture uses (an odd half: mipmapped)
    uint64_t tmem_pairs;         // the pairs of maps found overlapping: bit n * 8 + k for maps n < k
    uint32_t tmem_first_draw, texture_first_draw;
    char tmem_first[160], texture_first[160];
    // the texture memory by Dolphin's reading of the hardware (TMEM.cpp): a 32-bit texture uses its odd half
    // too (its green and blue), and a mipmapped one twice its even half's bytes (a 32-bit one its odd half's
    // too): draws reading two maps whose footprints so read overlap, the first; and the draws reading a
    // texture where libogc's own regions never put one, by why (a 32-bit texture with its halves in one bank,
    // or of two sizes, a colour-indexed one in the odd bank: the TLUTs')
    uint32_t tmem_footprint_overlaps, tmem_unlike_libogc, tmem_unlike_why[3];
    uint32_t tmem_footprint_first_draw, tmem_unlike_first_draw;
    char tmem_footprint_first[160], tmem_unlike_first[160];
    // the Wii-strict reading (gx_shadow.h's WL_GX_TMEM_STRICT): draws reading a map whose even half cannot hold
    // its texture's level 0 (a 32-bit one's 16 bits a texel), whose odd half cannot hold a 32-bit texture's other
    // 16 bits or a mipmapped one's level 1, by which, and the first
    uint32_t tmem_strict, tmem_strict_why[2], tmem_strict_first_draw;
    char tmem_strict_first[160];
    // the draws reading a mipmapped colour-indexed texture with a filter that blends two levels (GX_NEAR_MIP_LIN,
    // GX_LIN_MIP_LIN as bound: the SDK's verifier refuses it, platform.h's wl_gx_min_filter_legal), the first
    uint32_t ci_mip_linear, ci_mip_linear_first_draw;
    char ci_mip_linear_first[120];
    // the arrays GX reads by index (each indexed slot of each primitive): checked against the memory they lie
    // in (wl_gx_fifo_check_memory), those not in any memory told, those GX reads past their memory's end or
    // with a stride over 255 (GX_SetArray's eight bits), the first such; the most bytes one read reached
    // from its array's base (the largest index times the stride, and the element)
    uint64_t arrays_checked;
    uint32_t arrays_unknown, arrays_outside;
    uint32_t largest_reach;
    uint32_t array_first_draw;
    char array_first[200];
    // the commands counted (gx_shadow.h's wl_gx_shadow_fifo_watch) while a primitive still owed vertices (on
    // the console the processor reads them as vertices: a desync), the first
    uint32_t commands_inside;
    uint32_t command_first_draw;
    char command_first[160];
    // the EFB copies to a texture (wl_gx_fifo_check_copy): those GX's rules refuse (a destination not 32-byte
    // aligned or outside its memory, a source rectangle or size of odd numbers, a width not of whole tiles)
    uint32_t copies_checked, copies_refused;
    // EFB copies to a texture by the processor's cache (wl_gx_fifo_check_target; on with the check, or alone with
    // the switch targetverify, wl_gx_target_verify): the copies, those not invalidated first (a resident target's,
    // wl_gx_copy_efb_texture_again's: gx_target.h), the processor's writes (wl_gx_fifo_check_written: a commit, an
    // image made) over a range a copy wrote, and the copies not invalidated into a range so written since the copy
    // before (on the console a line of the write can stay in the processor's cache across the copy and be written
    // back over the picture when cast out, OS 5.3 p.36; and the memory has two owners), those into a range no copy
    // wrote while the checker watched (or past it), the ranges not kept; the first overwritten
    uint32_t target_copies, target_resident, target_written, target_overwritten, target_unknown, target_lost;
    char target_first[200];
    char target_unknown_first[200]; // (the first copy not invalidated into memory no copy wrote, or past it)
    char copy_first[160];
    // GX's vertex cache invalidated (wl_gx_fifo_check_vc_invalidate: GX_InvVtxCache, CP command 0x48), and of
    // those the ones whose last primitive read indexed attributes (the cache's queue may still wait for its lines
    // when the console's command processor reads the invalidate: the made ring's suspected GPU hang)
    uint32_t vc_invalidates, vc_invalidates_after_indexed;
    // GX's texture cache (the SDK's rule, GXCopyTex and GXInvalidateTexAll: memory a texture may be cached from,
    // once written, is sampled only after the texture cache is invalidated): the invalidates
    // (wl_gx_fifo_check_tex_invalidate), the writes (EFB copies to a texture, wl_gx_fifo_check_copy; images the
    // processor made, wl_gx_fifo_check_written), the draws reading a map whose image was written since the last
    // invalidate, of those the draws whose image had been sampled after that invalidate and before the write (its
    // old lines in the console's cache: stale texels served until an invalidate, white, red, cyan or purple in a
    // 32-bit texture), the ranges not kept (more than the checker holds between two invalidates: counted unsynced
    // no more), and the first such draw
    uint32_t tex_invalidates, tex_writes, tex_unsynced, tex_stale, tex_ranges_lost;
    uint32_t tex_unsynced_first_draw;
    char tex_unsynced_first[200];
    // the TLUT slots by the console's rules (wl_gx_fifo_check_tlut; the SDK's GX.pdf 8.6.3: each entry copied 16
    // times, a load of a 256-entry region writing 8K from its address, the texel's index times 32 bytes ORed into
    // it): the loads, and the colour-indexed maps the draws read (a draw reading two counts two): those whose slot
    // a later load into another slot overwrote (of them, through slots 1-3), whose slot was never loaded where it
    // lies now, whose slot's address the index's OR leaves (a C8 slot not 8K aligned, a C4 one not 512 bytes),
    // and whose slot's memory a map the draw reads shares; the first of the first two
    uint32_t tlut_loads, tlut_reads, tlut_stomped, tlut_stomped_upper, tlut_unloaded, tlut_misaligned;
    uint32_t tlut_tmem_overlaps;
    uint32_t tlut_first_draw;
    char tlut_first[160];
    // the primitives whose vertices send colour 1 without colour 0 (colour 0 GX's channel register) while channel 1
    // reads the vertex's colour: the console's transform unit takes the colours by count (as the texture
    // coordinates), so channel 1 reads a colour no vertex sends (the SDK verifier's warning 070), and the first
    uint32_t color1_alone, color1_alone_first_draw;
    char color1_alone_first[120];
    // GX's vertex cache by the model (gx_vcache_model_host.h): the elements read by index, the 32-byte lines
    // missed, the elements served from a line the processor wrote after GX cached it with no GX_InvVtxCache
    // between (old data on the console), and the first
    uint64_t vc_reads, vc_misses;
    uint32_t vc_stale, vc_stale_first_draw;
    char vc_stale_first[200];
    // the texture coordinates against the setup unit's range (the SDK's GX.pdf 8.3.4 p64: a texel coordinate
    // within +/-64K texels, at most 128K texels across a primitive; man GXSetTexCoordBias: GX's range bias, set
    // for a GX_REPEAT axis only, moves a primitive's coordinates towards zero by whole repeats). Each coordinate a
    // TEV stage reads a texture through, as the transform unit makes it (the vertex's, or its texgen matrix's),
    // times the texture's size: the primitives looked at, those with a triangle (a line, a point: what the setup
    // unit takes) spanning more than 128K texels on an axis, those with a vertex outside +/-64K texels on an axis
    // the range bias does not move (GX_CLAMP, GX_MIRROR), or not a number; those drawn right only through the
    // range bias (a GX_REPEAT axis outside +/-64K), those of projected coordinates (divided by q per pixel:
    // measured as s/q and t/q at the vertices) and of them those over, those with a triangle not measured (a
    // projected coordinate's q not above 0 at a vertex); the largest span and the largest value seen on an
    // unbiased axis (texels), the first offender; of the offenders, those whose every texture out of range is of one
    // colour (its level 0: a wrap draws the same), and the first offender on a texture of more colours
    uint64_t texel_prims;
    uint32_t texel_span_over, texel_absolute_over, texel_biased, texel_projected, texel_projected_over;
    uint32_t texel_unmeasured, texel_over_uniform;
    float texel_span_largest, texel_absolute_largest;
    uint32_t texel_first_draw;
    char texel_first[200], texel_visible_first[200];
    // dynlit (gx_rules.h WL_GXR_LIT_NRM_ROWS): the primitives a lit channel draws with its normal read by index, and of
    // them those whose normal's array is not its own (its stride not the normal's 12 bytes, or its base not 32-byte
    // aligned: interleaved rows, the console's wrong colours), the first
    uint32_t lit_indexed_normals, lit_row_normals, lit_row_first_draw;
    char lit_row_first[160];
    // (xi dyntrans, 2026-11-23) memory the processor wrote for GX and has not committed (wl_gpu_buffer_unready: a
    // commit owed before GX may read it, or given back to its owner unread): the arrays read by index from such
    // memory (on the console GX reads what the processor's data cache has not written back: stale vertices), the
    // ranges given back that GX read in a frame not yet retired (on the console it may read them still while their
    // next use writes them), the ranges not kept (more than the checker holds), and the first of the first two
    uint32_t arrays_unready, arrays_given_back, unready_lost;
    uint32_t unready_first_draw;
    char unready_first[200];
} WlGxFifoCheck;

void wl_host_gx_fifo_check(bool on);
bool wl_host_gx_fifo_checking(void);
const WlGxFifoCheck *wl_host_gx_fifo_check_result(void);
void wl_host_gx_fifo_check_reset(void);

// ---- the host's direct layer's hooks (gx_direct_host.c) ----------------------------------------
// a layout set (its descriptor as the Wii's; `gaps` the switch gxtexgap)
void wl_gx_fifo_check_layout(const WlGxDirectLayout *layout, bool gaps);
// an array register of GX's (a slot: wl_gx_direct_array_slot), its elements the processor's words or
// GX's bytes
void wl_gx_fifo_check_array(unsigned slot, const void *data, uint32_t stride, bool words);
// a primitive of `count` vertices begun (draw: the host's draw number)
void wl_gx_fifo_check_begin(uint32_t draw, uint32_t count);
// the vertices' stores, through the Wii's loops (`pipe32`: the 32-bit forms)
void wl_gx_fifo_check_words(const uint32_t *words, uint32_t count, bool pipe32);
void wl_gx_fifo_check_vertices(const uint32_t *const *vertices, uint32_t n, uint32_t count, bool pipe32);
void wl_gx_fifo_check_vertex_index(uint16_t index, const uint32_t *words, uint32_t count);
void wl_gx_fifo_check_vertices_index(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *words,
                                     uint32_t count, bool pipe32);
// dynlit: vertices of indices and gathered words (wl_gx_direct_vertices_gather), through the Wii's loop
void wl_gx_fifo_check_vertices_gather(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *const *src,
                                      const uint32_t *stride, const uint32_t *cnt, unsigned sources);
// skinarrays: a matrix_index layout's indexed vertices, each its matrix byte(s) first (matrix[i], two a vertex with a
// texture matrix's)
void wl_gx_fifo_check_vertices_matrix_index(const uint8_t *matrix, const uint32_t *indices, uint32_t base, uint32_t n,
                                            const uint32_t *words, uint32_t count);
void wl_gx_fifo_check_vertices_position_index(const uint32_t *indices, uint32_t base, uint32_t first, uint32_t n,
                                              const uint32_t *const *vertices, uint32_t skip, uint32_t count,
                                              bool pipe32);
// GX's vertex cache invalidated (wl_gx_direct_arrays_changed: GX_InvVtxCache on the Wii), counted
void wl_gx_fifo_check_vc_invalidate(void);
// a vertex sent as a WlGxDirectVertex (the primitive left unchecked)
void wl_gx_fifo_check_struct_vertex(void);
// the primitive's end: its bytes read back and checked against the host's `received` vertices (NULL:
// sizes alone); the material registers for colours the layout takes from them
void wl_gx_fifo_check_end(const WlGxDirectVertex *vertices, uint32_t received);

// ---- the texture maps a draw reads, by the console's rules ----------------------------------------
// GX's texture unit fetches every map a draw's TEV stages read through the texture cache, each map in its
// region of the 1 MB texture memory (gx_shadow.h's wl_gx_shadow_tmem); Dolphin keeps no texture cache, the
// console's GPU hangs when two of those maps' regions overlap. A texture is refused when its image is not
// 32-byte aligned, its size is outside 1..1024, its format is not GX's, or its mipmaps are not of a
// power-of-two size or go below 1x1.
typedef struct WlGxFifoCheckMap {
    uintptr_t address;                    // the image (0: not looked at)
    uint32_t format, width, height, mips; // WlGxTexFormat, mips 1 = none
    uint32_t set;                         // its region set (wl_gx_shadow_texture_region)
    uint32_t min_filter;                  // WlGxFilter as bound (0, NEAREST, when not told)
    uint32_t tlut;                        // a colour-indexed texture's TLUT slot
} WlGxFifoCheckMap;
// A draw (`draw`, the host's number) reading the maps of the mask `read` (bit n: map n, maps[n] what it holds);
// `layout` the switches' layout (gx_shadow.h's WlGxTmemLayout: gxtmemshare, gxtmemb); `packed` the switch tlut512
// (the TLUT slots 512 bytes apart); `libogc` the switch gxregions (libogc's regions: not checked).
void wl_gx_fifo_check_maps(uint32_t draw, const WlGxFifoCheckMap maps[8], uint32_t read, uint32_t layout, bool packed,
                           bool libogc);
// A TLUT load the console sends into slot `slot` (the direct layer's: only when gx_shadow.h's
// wl_gx_shadow_tlut_differs says so), its region by gx_shadow.h's wl_gx_shadow_tlut_tmem in `layout` and
// `packed` (the switch tlut512); `libogc` the switch gxregions (libogc's slots: not checked).
void wl_gx_fifo_check_tlut(uint32_t slot, uint32_t layout, bool packed, bool libogc);

// ---- the memory GX reads and writes, by the console's rules -----------------------------------------
// The memory the GPU reads (vertex arrays, texture images) and EFB copies write: an allocation of `bytes`
// from `start` (a replay's allocators and arenas: the console's are 32-byte aligned blocks of MEM1 or MEM2,
// so an array read inside its block is inside RAM), and its end. A later one inside an earlier keeps its own
// bounds (the innermost found first).
void wl_gx_fifo_check_memory(const void *start, size_t bytes, const char *what);
void wl_gx_fifo_check_memory_gone(const void *start);
// An EFB copy of the w x h pixels at (x, y) to `dst` as a texture of `format` (WlGxTexFormat).
void wl_gx_fifo_check_copy(const void *dst, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t format);
// Memory the processor wrote for the GPU (wl_gpu_buffer_commit: an image made, a vertex array copied)
void wl_gx_fifo_check_written(const void *start, size_t bytes);
// (xi dyntrans) Memory the processor wrote and has not committed (wl_gpu_buffer_unready: GX may not read it until a
// commit covers it), or (given_back) gave back to its owner unread: a read of it by GX in a frame not yet retired
// (wl_gx_frame_retired) counted given back. Each range is kept until a commit (wl_gx_fifo_check_written) or an
// invalidate of the processor's lines (wl_gx_fifo_check_invalidated) covers it, or the check is reset.
void wl_gx_fifo_check_unready(const void *start, size_t bytes, bool given_back);
void wl_gx_fifo_check_invalidated(const void *start, size_t bytes);
// GX's texture cache invalidated (GX_InvalidateTexAll on the Wii: every path's)
void wl_gx_fifo_check_tex_invalidate(void);
// An EFB copy to a texture of `bytes` at `dst`; `resident`: its range not invalidated first (the console's
// wl_gx_copy_efb_texture_again, a resident target's resolve, a squeeze into the park's block). The rule's on switch
// alone (without the rest of the check): wl_host_gx_fifo_check_targets (wl_gx_target_verify).
void wl_gx_fifo_check_target(const void *dst, size_t bytes, bool resident);
void wl_host_gx_fifo_check_targets(bool on);

#endif
