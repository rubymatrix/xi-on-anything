// SPDX-License-Identifier: MIT
// The host's FIFO checker (host/gx_fifo_check_host.h): the vertices the Wii's direct layer stores read
// back as GX's command processor reads them. Synthetic layouts: a made-ring draw whose coordinates leave
// a gap (a10's of 2026-10-24: coordinate 2 read through GX_VA_TEX1's array on the console), a wrong
// array register, a vertex of the wrong size.
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/host/gx_vcache_model_host.h"
#include "wl/platform/tev.h"

// three vertices of ten words each, as a made ring holds them: the position, a colour, coordinates 0, 2, 3
static uint32_t g_ring[3][10];

static void ring_fill(void) {
    unsigned v, k;

    for (v = 0; v < 3u; v++) {
        for (k = 0; k < 10u; k++) {
            float f = (float)(v * 16u + k) + 0.25f;

            memcpy(&g_ring[v][k], &f, sizeof f);
        }
        g_ring[v][3] = 0x11223300u + v; // (the colour: RGBA8)
    }
}

static WlGxDirectLayout gap_layout(void) {
    WlGxDirectLayout layout;

    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.texcoords = 0x0D;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION | 1u << WL_GX_DIRECT_ARRAY_COLOR0 |
                     1u << WL_GX_DIRECT_ARRAY_TEXCOORD0 | 1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + 2) |
                     1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + 3);
    return layout;
}

static void gap_arrays(void) {
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, &g_ring[0][0], sizeof g_ring[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_COLOR0, &g_ring[0][3], sizeof g_ring[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0, &g_ring[0][4], sizeof g_ring[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + 2, &g_ring[0][6], sizeof g_ring[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + 3, &g_ring[0][8], sizeof g_ring[0]);
}

static void reset(void) {
    WlGxBisect bisect;

    memset(&bisect, 0, sizeof bisect);
    wl_gx_bisect_set(&bisect);
    wl_host_gx_direct_reset();
    wl_host_gx_fifo_check(true);
    wl_host_gx_fifo_check_reset();
    ring_fill();
}

static void draw3(void) {
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_TRIANGLES, 3);
    wl_gx_direct_vertices_index(NULL, 0, 3, NULL, 0);
    wl_gx_direct_primitive_end();
}

// coordinates 0, 2, 3 in slots 0, 1, 2: each read through its slot's array, the arrays set after the
// layout or before it
TEST gap_layout_reads_each_coordinate_through_its_slot(void) {
    WlGxDirectLayout layout = gap_layout();
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    float f;

    reset();
    wl_gx_direct_layout(&layout);
    gap_arrays();
    draw3();
    ASSERT_EQ(1u, (unsigned)r->primitives);
    ASSERT_EQ(3u, (unsigned)r->vertices);
    ASSERT_EQ(3u * 10u, (unsigned)r->bytes); // (five indices a vertex)
    ASSERT_EQ(0u, r->desyncs);
    ASSERT_EQ(0u, r->mismatches);
    memcpy(&f, &g_ring[1][6], sizeof f);
    ASSERT(wl_host_gx_direct()->vertices[1].texcoord[2][0] == f);

    // the arrays first, then a layout with no gap, then the gap's again
    reset();
    gap_arrays();
    wl_gx_direct_layout(&layout);
    draw3();
    layout.texcoords = 0x07;
    layout.indexed = (uint16_t)(layout.indexed & ~(1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + 3))) |
                     (uint16_t)(1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + 1));
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + 1, &g_ring[0][6], sizeof g_ring[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + 2, &g_ring[0][8], sizeof g_ring[0]);
    draw3();
    layout = gap_layout();
    wl_gx_direct_layout(&layout);
    gap_arrays();
    draw3();
    ASSERT_EQ(3u, (unsigned)r->primitives);
    ASSERT_EQ(0u, r->desyncs + r->mismatches);

    // the switch gxtexgap: each coordinate in its own slot
    {
        WlGxBisect bisect;

        reset();
        memset(&bisect, 0, sizeof bisect);
        bisect.texcoord_gaps = true;
        wl_gx_bisect_set(&bisect);
        wl_gx_direct_layout(&layout);
        gap_arrays();
        draw3();
        ASSERT_EQ(0u, r->desyncs + r->mismatches);
    }
    wl_host_gx_fifo_check(false);
    PASS();
}

// an array register holding another attribute's array: the coordinate read from it differs
TEST wrong_array_register_is_a_mismatch(void) {
    WlGxDirectLayout layout = gap_layout();
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();

    reset();
    wl_gx_direct_layout(&layout);
    gap_arrays();
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_TRIANGLES, 3);
    // (coordinate 2's slot, 1, holding coordinate 0's array)
    wl_gx_fifo_check_array(WL_GX_DIRECT_ARRAY_TEXCOORD0 + 1, &g_ring[0][4], sizeof g_ring[0], true);
    wl_gx_direct_vertices_index(NULL, 0, 3, NULL, 0);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(0u, r->desyncs);
    ASSERT_EQ(1u, r->mismatches);
    ASSERT(strstr(r->first, "coordinate 2 (slot 1, indexed)") != NULL);
    wl_host_gx_fifo_check(false);
    PASS();
}

// a vertex of fewer words than the descriptor reads: a desync
TEST short_vertex_is_a_desync(void) {
    WlGxDirectLayout layout;
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    uint32_t words[2] = {0x3F800000u, 0x40000000u};

    reset();
    memset(&layout, 0, sizeof layout);
    layout.texcoords = 1;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, &g_ring[0][0], sizeof g_ring[0]);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 2, words, 2);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(0u, r->desyncs + r->mismatches);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 2, words, 1);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(1u, r->desyncs);
    ASSERT(strstr(r->first, "12 bytes sent for 2 vertices, GX reads 20") != NULL);
    // a primitive of no vertices: the layer refuses it before its command, the checker counts one a desync
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_LINE_STRIP, 0);
    wl_gx_direct_vertices_index(NULL, 0, 0, words, 2);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(1u, r->desyncs);
    wl_gx_fifo_check_begin(99, 0);
    wl_gx_fifo_check_end(NULL, 0);
    ASSERT_EQ(2u, r->desyncs);
    wl_host_gx_fifo_check(false);
    PASS();
}

TEST maps_sharing_texture_memory(void) {
    // (a30's of 2026-10-24: two mipmapped C8 textures on maps 4 and 5, map 4's even-bank-only set on map 5's
    // even half in the layout before; apart now) and a texture GX refuses
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxFifoCheckMap maps[8];

    reset();
    memset(maps, 0, sizeof maps);
    maps[4] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_C8, 256, 256, 9, 1, 0, 0};
    maps[5] = maps[4];
    wl_gx_fifo_check_maps(1, maps, 0x30u, true, false, false);
    ASSERT_EQ(1u, r->tmem_overlaps);
    ASSERT_EQ(1u, r->tmem_overlaps_used);
    ASSERT(strstr(r->tmem_first, "map 4's odd half (70000") != NULL);
    wl_gx_fifo_check_maps(2, maps, 0x30u, false, false, false);
    wl_gx_fifo_check_maps(3, maps, 0x30u, true, false, true); // (libogc's regions: not looked at)
    ASSERT_EQ(1u, r->tmem_overlaps);
    ASSERT_EQ(0u, r->textures_refused);
    maps[5].address = 0x1010u;
    wl_gx_fifo_check_maps(4, maps, 0x30u, false, false, false);
    maps[5].address = 0x1000u;
    maps[5].mips = 10;
    wl_gx_fifo_check_maps(5, maps, 0x30u, false, false, false);
    ASSERT_EQ(2u, r->textures_refused);
    ASSERT_EQ(4u, r->texture_first_draw);
    ASSERT(strstr(r->texture_first, "not 32-byte aligned") != NULL);
    wl_host_gx_fifo_check(false);
    PASS();
}

// a mipmapped colour-indexed texture whose levels are blended (a10's hang, card 20: a C8 512x512 of 10 levels
// drawn trilinear): counted as bound; the bind's rule (wl_gx_min_filter_legal) takes the nearest level instead
TEST colour_indexed_levels_not_blended(void) {
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxFifoCheckMap maps[8];

    reset();
    memset(maps, 0, sizeof maps);
    maps[1] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_C8, 512, 512, 10, 1, WL_GX_FILTER_LINEAR_MIP_LINEAR, 0};
    maps[2] = (WlGxFifoCheckMap){0x2000u, WL_GX_TEX_CMPR, 512, 512, 10, 0, WL_GX_FILTER_LINEAR_MIP_LINEAR, 0};
    wl_gx_fifo_check_maps(1, maps, 0x04u, 0, false, false); // (a CMPR texture may blend its levels)
    ASSERT_EQ(0u, r->ci_mip_linear);
    wl_gx_fifo_check_maps(2, maps, 0x06u, 0, false, false);
    ASSERT_EQ(1u, r->ci_mip_linear);
    ASSERT_EQ(2u, r->ci_mip_linear_first_draw);
    ASSERT(strstr(r->ci_mip_linear_first, "map 1: format 9, 512x512, 10 levels, filter 5") != NULL);
    maps[1].min_filter = wl_gx_min_filter_legal(WL_GX_FILTER_LINEAR_MIP_LINEAR, WL_GX_TEX_C8, 10);
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_NEAREST, maps[1].min_filter);
    wl_gx_fifo_check_maps(3, maps, 0x06u, 0, false, false);
    ASSERT_EQ(1u, r->ci_mip_linear);
    // (the rule: CI levels not blended unless kept; no mip filter without levels; other formats as asked)
    ASSERT_EQ(WL_GX_FILTER_NEAREST_MIP_NEAREST,
              wl_gx_min_filter_legal(WL_GX_FILTER_NEAREST_MIP_LINEAR, WL_GX_TEX_C4, 4));
    ASSERT_EQ(WL_GX_FILTER_LINEAR, wl_gx_min_filter_legal(WL_GX_FILTER_LINEAR_MIP_LINEAR, WL_GX_TEX_C8, 1));
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_LINEAR,
              wl_gx_min_filter_legal(WL_GX_FILTER_LINEAR_MIP_LINEAR, WL_GX_TEX_CMPR, 4));
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_NEAREST,
              wl_gx_min_filter_legal(WL_GX_FILTER_LINEAR_MIP_NEAREST, WL_GX_TEX_C8, 4));
    wl_gx_set_ci_mip_linear(true);
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_LINEAR, wl_gx_min_filter_legal(WL_GX_FILTER_LINEAR_MIP_LINEAR, WL_GX_TEX_C8, 4));
    wl_gx_set_ci_mip_linear(false);
    wl_host_gx_fifo_check(false);
    PASS();
}

// an array read by index past the end of the memory it lies in (a block of two of the ring's three slots)
TEST arrays_read_inside_their_memory(void) {
    WlGxDirectLayout layout = gap_layout();
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();

    reset();
    wl_gx_fifo_check_memory(g_ring, sizeof g_ring, "the ring");
    wl_gx_direct_layout(&layout);
    gap_arrays();
    draw3();
    ASSERT_EQ(5u, (unsigned)r->arrays_checked);
    ASSERT_EQ(0u, r->arrays_outside + r->arrays_unknown);
    // (the position's: index 2 * 40 bytes + its 12)
    ASSERT_EQ(92u, r->largest_reach);
    wl_gx_fifo_check_memory(g_ring, 2u * sizeof g_ring[0], "two slots");
    draw3();
    ASSERT_EQ(5u, r->arrays_outside);
    ASSERT(strstr(r->array_first, "index 2 * 40 bytes + 12 reads 92 bytes on from two slots's byte 0, 12 past") !=
           NULL);
    wl_gx_fifo_check_memory_gone(g_ring);
    wl_gx_fifo_check_memory_gone(g_ring);
    draw3();
    ASSERT_EQ(5u, r->arrays_unknown);
    ASSERT_EQ(0u, r->desyncs + r->mismatches);
    wl_host_gx_fifo_check(false);
    PASS();
}

// GX's vertex cache (the model): the elements read by index after the processor's write of their memory is
// committed, with no GX_InvVtxCache between, are read stale (the console's cache keeps the old lines: GX.pdf
// 4.5.1, Appendix E.3.2); after an invalidate, or once their lines were replaced, they are read anew
TEST vertex_cache_reads_stale_after_a_write_without_invalidate(void) {
    WlGxDirectLayout layout = gap_layout();
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    uint32_t misses = 0;
    unsigned n;

    reset();
    wl_gx_direct_layout(&layout);
    gap_arrays();
    draw3();
    ASSERT_EQ(15u, (unsigned)r->vc_reads);
    ASSERT(r->vc_misses >= 1u && r->vc_misses <= 5u); // (the ring's 120 bytes: four or five lines)
    ASSERT_EQ(0u, r->vc_stale);
    wl_gx_fifo_check_written(g_ring, sizeof g_ring); // (as wl_gpu_buffer_commit tells it)
    draw3();
    ASSERT_EQ(15u, r->vc_stale);
    ASSERT(strstr(r->vc_stale_first, "vertex 0 slot 0: index 0") != NULL);
    wl_gx_direct_arrays_changed(); // (GX_InvVtxCache)
    draw3();
    ASSERT_EQ(15u, r->vc_stale);
    wl_host_gx_fifo_check(false);
    // (the model alone: nine lines of one set, the first replaced by the ninth, its write then harmless)
    wl_gx_vc_model_invalidate();
    for (n = 0; n < 9u; n++) {
        ASSERT_FALSE(wl_gx_vc_model_read(0x100000u + n * WL_GX_VC_SETS * WL_GX_VC_LINE, 4, &misses));
    }
    ASSERT_EQ(9u, misses);
    wl_gx_vc_model_written(0x100000u, 0x100000u + WL_GX_VC_LINE);
    ASSERT_FALSE(wl_gx_vc_model_read(0x100000u, 4, &misses));
    ASSERT_EQ(10u, misses);
    // (the second, still held, read stale after its write)
    wl_gx_vc_model_written(0x100000u + 2u * WL_GX_VC_SETS * WL_GX_VC_LINE, 0x100000u + 2u * WL_GX_VC_SETS * WL_GX_VC_LINE + 4u);
    ASSERT(wl_gx_vc_model_read(0x100000u + 2u * WL_GX_VC_SETS * WL_GX_VC_LINE, 4, &misses));
    PASS();
}

// a command counted while the primitive owes vertices (on the console: read as vertices)
TEST command_inside_a_primitive(void) {
    WlGxDirectLayout layout;
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    uint32_t words[4] = {0x3F800000u, 0x40000000u, 0x3F800000u, 0x40000000u};

    reset();
    memset(&layout, 0, sizeof layout);
    layout.texcoords = 1;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, &g_ring[0][0], sizeof g_ring[0]);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 2);
    wl_gx_direct_vertices_index(NULL, 1, 1, words + 2, 2);
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, 5u); // (after the last vertex: the primitive is whole)
    wl_gx_direct_primitive_end();
    ASSERT_EQ(0u, r->commands_inside);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 2);
    wl_gx_shadow_fifo(WL_GX_FIFO_MATRIX, 9u);
    wl_gx_direct_vertices_index(NULL, 1, 1, words + 2, 2);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(1u, r->commands_inside);
    ASSERT(strstr(r->command_first, "a matrix command (9 bytes) after 10 of the primitive's 20 bytes") != NULL);
    ASSERT_EQ(0u, r->desyncs + r->mismatches);
    wl_host_gx_fifo_check(false);
    PASS();
}

// an EFB copy GX refuses: a destination not 32-byte aligned, a width not of whole tiles, past its memory
TEST copies_by_gx_rules(void) {
    static uint8_t dst[4096] __attribute__((aligned(32)));
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();

    reset();
    wl_gx_fifo_check_copy(dst, 0, 0, 16, 16, WL_GX_TEX_RGBA8);
    ASSERT_EQ(0u, r->copies_refused);
    wl_gx_fifo_check_copy(dst + 16, 0, 0, 16, 16, WL_GX_TEX_RGBA8);
    ASSERT_EQ(1u, r->copies_refused);
    ASSERT(strstr(r->copy_first, "not 32-byte aligned") != NULL);
    wl_gx_fifo_check_copy(dst, 0, 0, 12, 8, WL_GX_TEX_I8);
    ASSERT_EQ(2u, r->copies_refused);
    wl_gx_fifo_check_memory(dst, 1024u, "a target");
    wl_gx_fifo_check_copy(dst, 0, 0, 32, 32, WL_GX_TEX_RGBA8); // (4096 bytes)
    ASSERT_EQ(3u, r->copies_refused);
    wl_gx_fifo_check_memory_gone(dst);
    ASSERT_EQ(4u, r->copies_checked);
    wl_host_gx_fifo_check(false);
    PASS();
}

// The switch targetverify's rule: a copy not invalidated first (a resident target's, wl_gx_copy_efb_texture_again)
// into a range the processor wrote (a commit) since the copy before is counted; a copy that invalidates starts the
// range anew; one not invalidated into memory no copy wrote is counted apart. On with the check, or alone.
TEST resident_copies_over_processor_writes(void) {
    static uint8_t dst[4096] __attribute__((aligned(32))), other[4096] __attribute__((aligned(32)));
    static uint8_t third[4096] __attribute__((aligned(32)));
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();

    reset();
    wl_gx_copy_efb_texture(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(2u, r->target_copies);
    ASSERT_EQ(1u, r->target_resident);
    ASSERT_EQ(0u, r->target_overwritten);
    // (planted: an image made over the target's second kilobyte, then the copy that does not invalidate)
    wl_gpu_buffer_commit(dst + 1024, 64);
    ASSERT_EQ(1u, r->target_written);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(1u, r->target_overwritten);
    ASSERT(strstr(r->target_first, "not invalidated") != NULL);
    // (the copy that invalidates: the memory made anew, no finding; the next resident copy is clean)
    wl_gpu_buffer_commit(dst, 4096);
    wl_gx_copy_efb_texture(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(1u, r->target_overwritten);
    // (not invalidated into memory no copy wrote, and past the range a copy wrote)
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, other, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(1u, r->target_unknown);
    wl_gx_copy_efb_texture(0, 0, 16, 16, third, WL_GX_TEX_RGBA8, false);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, third, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(2u, r->target_unknown);
    // (a smaller copy not invalidated inside a larger one's range keeps the larger range clean: no finding)
    wl_gx_copy_efb_texture_again(0, 0, 16, 16, third, WL_GX_TEX_RGBA8, false);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, third, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(2u, r->target_unknown);
    // (a write outside an invalidating copy's own range stays: the next resident copy over it is counted)
    wl_gpu_buffer_commit(third + 2048, 64);
    wl_gx_copy_efb_texture(0, 0, 16, 16, third, WL_GX_TEX_RGBA8, false);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, third, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(2u, r->target_overwritten);
    // (the rule alone, the switch targetverify, without the rest of the check)
    wl_host_gx_fifo_check(false);
    wl_host_gx_fifo_check_targets(true);
    wl_gpu_buffer_commit(dst + 2048, 64);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(3u, r->target_overwritten);
    wl_host_gx_fifo_check_targets(false);
    wl_gpu_buffer_commit(dst + 2048, 64);
    wl_gx_copy_efb_texture_again(0, 0, 32, 32, dst, WL_GX_TEX_RGBA8, false);
    ASSERT_EQ(3u, r->target_overwritten);
    PASS();
}

// GX's texture cache: memory written (an EFB copy, an image the processor made) and then sampled with no
// invalidate between; stale when it was sampled before the write too
TEST texture_cache_invalidated_after_writes(void) {
    static uint8_t image[2048] __attribute__((aligned(32)));
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxFifoCheckMap maps[8];

    reset();
    memset(maps, 0, sizeof maps);
    maps[0] = (WlGxFifoCheckMap){(uintptr_t)image, WL_GX_TEX_RGBA8, 16, 16, 1, 0, 0, 0}; // (1024 bytes)
    wl_gx_fifo_check_maps(1, maps, 0x1u, 0, false, false);
    ASSERT_EQ(0u, r->tex_unsynced);
    // (the image made again in place, then sampled: its old lines served)
    wl_gx_fifo_check_written(image, 1024u);
    wl_gx_fifo_check_maps(2, maps, 0x1u, 0, false, false);
    ASSERT_EQ(1u, r->tex_unsynced);
    ASSERT_EQ(1u, r->tex_stale);
    ASSERT_EQ(2u, r->tex_unsynced_first_draw);
    ASSERT(strstr(r->tex_unsynced_first, "sampled before the write") != NULL);
    // (invalidated: nothing owed)
    wl_gx_fifo_check_tex_invalidate();
    wl_gx_fifo_check_maps(3, maps, 0x1u, 0, false, false);
    ASSERT_EQ(1u, r->tex_unsynced);
    // (an EFB copy into memory not sampled since: written, not stale; beside the image, not on it)
    wl_gx_fifo_check_copy(image + 1024, 0, 0, 16, 16, WL_GX_TEX_RGBA8);
    wl_gx_fifo_check_maps(4, maps, 0x1u, 0, false, false);
    ASSERT_EQ(1u, r->tex_unsynced);
    maps[1] = (WlGxFifoCheckMap){(uintptr_t)image + 1024, WL_GX_TEX_RGBA8, 16, 16, 1, 0, 0, 0};
    wl_gx_fifo_check_maps(5, maps, 0x3u, 0, false, false);
    ASSERT_EQ(2u, r->tex_unsynced);
    ASSERT_EQ(1u, r->tex_stale);
    ASSERT_EQ(2u, r->tex_writes);
    ASSERT_EQ(1u, r->tex_invalidates);
    wl_host_gx_fifo_check(false);
    PASS();
}

// the texture memory as Dolphin reads it, and where libogc's regions never put a texture
TEST maps_by_footprint_and_libogc(void) {
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxFifoCheckMap maps[8];

    reset();
    memset(maps, 0, sizeof maps);
    // (two mipmapped CMPR textures on maps 0 and 1: 128K even halves apart, 256K footprints over each other)
    maps[0] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_CMPR, 256, 256, 9, 0, 0, 0};
    maps[1] = maps[0];
    wl_gx_fifo_check_maps(1, maps, 0x03u, false, false, false);
    ASSERT_EQ(0u, r->tmem_overlaps);
    ASSERT_EQ(1u, r->tmem_footprint_overlaps);
    ASSERT(strstr(r->tmem_footprint_first, "map 0's even footprint (00000, 256K") != NULL);
    ASSERT_EQ(0u, r->tmem_unlike_libogc);
    // (an RGBA8 texture on map 0: its odd half 32K beside a 128K even one; the layout before: 128K both)
    maps[0] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_RGBA8, 64, 64, 1, 0, 0, 0};
    wl_gx_fifo_check_maps(2, maps, 0x01u, false, false, false);
    wl_gx_fifo_check_maps(3, maps, 0x01u, true, false, false);
    ASSERT_EQ(1u, r->tmem_unlike_libogc);
    ASSERT_EQ(1u, r->tmem_unlike_why[1]);
    // (on map 5: both halves in the odd bank; a C8 there: in the TLUTs' bank)
    maps[5] = maps[0];
    wl_gx_fifo_check_maps(4, maps, 0x20u, false, false, false);
    maps[5] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_C8, 64, 64, 1, 1, 0, 0};
    wl_gx_fifo_check_maps(5, maps, 0x20u, false, false, false);
    ASSERT_EQ(3u, r->tmem_unlike_libogc);
    ASSERT_EQ(1u, r->tmem_unlike_why[0]);
    ASSERT_EQ(1u, r->tmem_unlike_why[2]);
    // (Wii-strict, in layout C: a 64x64 RGBA8 fits its 32K halves (8K each); a 256x256 one's 128K halves do not,
    // and the CMPR footprints of maps 0 and 1 no longer meet)
    ASSERT_EQ(0u, r->tmem_strict);
    maps[0] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_RGBA8, 64, 64, 1, 0, 0, 0};
    wl_gx_fifo_check_maps(6, maps, 0x01u, WL_GX_TMEM_C, false, false);
    ASSERT_EQ(0u, r->tmem_strict);
    maps[0].width = maps[0].height = 256;
    wl_gx_fifo_check_maps(7, maps, 0x01u, WL_GX_TMEM_C, false, false);
    ASSERT_EQ(1u, r->tmem_strict);
    ASSERT_EQ(1u, r->tmem_strict_why[0]);
    ASSERT_EQ(1u, r->tmem_strict_why[1]);
    ASSERT_EQ(7u, r->tmem_strict_first_draw);
    maps[0] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_CMPR, 256, 256, 9, 0, 0, 0};
    maps[1] = maps[0];
    wl_gx_fifo_check_maps(8, maps, 0x03u, WL_GX_TMEM_C, false, false);
    ASSERT_EQ(1u, r->tmem_footprint_overlaps);
    ASSERT_EQ(3u, r->tmem_unlike_libogc);
    wl_host_gx_fifo_check(false);
    PASS();
}

TEST tlut_slots_by_the_console(void) {
    // (a30's of card 20: C8 textures through slots 0-3; packed 512 bytes apart, each load copies its entries 16
    // times and overwrites the next 15 slots, and slots 1-3 are not 8K aligned; 8K apart now)
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxFifoCheckMap maps[8];
    unsigned k;

    memset(maps, 0, sizeof maps);
    for (k = 0; k < 2u; k++) {
        bool packed = k == 0;

        reset();
        maps[0] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_C8, 64, 64, 1, 1, 0, 0};
        maps[1] = (WlGxFifoCheckMap){0x2000u, WL_GX_TEX_C8, 64, 64, 1, 1, 0, 1};
        wl_gx_fifo_check_tlut(1, WL_GX_TMEM_C, packed, false);
        wl_gx_fifo_check_tlut(0, WL_GX_TMEM_C, packed, false); // (packed: over slot 1)
        wl_gx_fifo_check_maps(1, maps, 0x03u, WL_GX_TMEM_C, packed, false);
        ASSERT_EQ(2u, r->tlut_loads);
        ASSERT_EQ(2u, r->tlut_reads);
        ASSERT_EQ(packed ? 1u : 0u, r->tlut_stomped);
        ASSERT_EQ(packed ? 1u : 0u, r->tlut_stomped_upper);
        ASSERT_EQ(packed ? 1u : 0u, r->tlut_misaligned);
        ASSERT_EQ(0u, r->tlut_unloaded);
        ASSERT_EQ(0u, r->tlut_tmem_overlaps); // (the slots out of every map's region)
        ASSERT_EQ(packed, strstr(r->tlut_first, "slot 1 at 0xf8200") != NULL);
        // (slot 2 never loaded; libogc's regions not looked at)
        maps[1].tlut = 2;
        wl_gx_fifo_check_maps(2, maps, 0x03u, WL_GX_TMEM_C, packed, false);
        ASSERT_EQ(1u, r->tlut_unloaded);
        wl_gx_fifo_check_maps(3, maps, 0x03u, WL_GX_TMEM_C, packed, true);
        ASSERT_EQ(4u, r->tlut_reads);
    }
    // (gxtmemshare's maps 5 and 7 take 0xF0000..0xF8000: its four slots above them)
    reset();
    maps[5] = (WlGxFifoCheckMap){0x1000u, WL_GX_TEX_C8, 64, 64, 1, 0, 0, 3};
    wl_gx_fifo_check_tlut(3, WL_GX_TMEM_SHARED, false, false);
    wl_gx_fifo_check_maps(1, maps, 0x20u, WL_GX_TMEM_SHARED, false, false);
    ASSERT_EQ(0u, r->tlut_tmem_overlaps);
    ASSERT_EQ(0u, r->tlut_stomped + r->tlut_unloaded + r->tlut_misaligned);
    wl_host_gx_fifo_check(false);
    PASS();
}

// the texel coordinate space (the SDK's GX.pdf 8.3.4 p64: +/-64K texels, at most 128K across a primitive; the
// range bias on a GX_REPEAT axis only, man GXSetTexCoordBias): an 8x8 texture, so 16384 repeats are 128K texels
static void texel_triangle(WlGxDirectPrim prim, const float st[][2], uint32_t count) {
    WlGxDirectVertex v[4];
    uint32_t i;

    memset(v, 0, sizeof v);
    for (i = 0; i < count; i++) {
        v[i].position[0] = (float)i;
        v[i].texcoord[0][0] = st[i][0];
        v[i].texcoord[0][1] = st[i][1];
    }
    wl_gx_direct_draw(prim, v, count);
}

TEST texel_coordinates_in_the_setup_units_range(void) {
    static uint8_t image[64] __attribute__((aligned(32)));
    static const float fits[3][2] = {{-8191, 0}, {8191, 0}, {0, 1}}, spans[3][2] = {{0, 0}, {16385, 0}, {0, 1}},
                       far[3][2] = {{9000, 0}, {9001, 0}, {9000, 1}}, strip[4][2] = {{0, 0}, {1, 0}, {0, 1}, {0, 20000}};
    const float scale[2][4] = {{3, 0, 0, 0}, {0, 1, 0, 0}};
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    WlGxDirectLayout layout;
    WlGxTexObj tex;
    WlTevProgram tev;

    reset();
    memset(&layout, 0, sizeof layout);
    layout.texcoords = 1;
    wl_gx_direct_layout(&layout);
    ASSERT_EQ(WL_OK, wl_gx_tex_init(&tex, image, 8, 8, WL_GX_TEX_I8, true, false));
    wl_gx_direct_texture(0, &tex, NULL, NULL);
    wl_tev_recipe(&tev, WL_GX_RECIPE_TEX_REPLACE);
    wl_tev_apply_unchecked(&tev);
    texel_triangle(WL_GX_DIRECT_TRIANGLES, fits, 3);
    ASSERT_EQ(1u, (unsigned)r->texel_prims);
    ASSERT_EQ(0u, r->texel_span_over + r->texel_absolute_over + r->texel_biased);
    ASSERT(r->texel_span_largest == 16382.0f * 8.0f);
    texel_triangle(WL_GX_DIRECT_TRIANGLES, spans, 3);
    ASSERT_EQ(1u, r->texel_span_over);
    ASSERT_EQ(2u, r->texel_first_draw);
    ASSERT(strstr(r->texel_first, "s spans over 128K texels, coordinate 0 map 0 (8x8 format 1 wrap 1/1)") != NULL);
    // (far from 0 but narrow: right through the range bias on a GX_REPEAT axis; outside the space without it)
    texel_triangle(WL_GX_DIRECT_TRIANGLES, far, 3);
    ASSERT_EQ(2u, r->texel_biased); // (and the spanning one)
    ASSERT_EQ(0u, r->texel_absolute_over);
    // (a strip: its second triangle spans 160000 texels in t)
    texel_triangle(WL_GX_DIRECT_TRIANGLE_STRIP, strip, 4);
    ASSERT_EQ(2u, r->texel_span_over);
    // (the coordinate as the texgen makes it: s three times 6000 repeats)
    {
        const float st[3][2] = {{0, 0}, {6000, 0}, {0, 1}};

        wl_gx_direct_texgen(0, WL_GX_DIRECT_TG_TEXCOORD, scale);
        texel_triangle(WL_GX_DIRECT_TRIANGLES, st, 3);
        ASSERT_EQ(3u, r->texel_span_over);
        wl_gx_direct_texgen(0, WL_GX_DIRECT_TG_TEXCOORD, NULL);
        texel_triangle(WL_GX_DIRECT_TRIANGLES, st, 3);
        ASSERT_EQ(3u, r->texel_span_over);
    }
    ASSERT_EQ(6u, (unsigned)r->texel_prims);
    // clamped: no range bias, so 72000 texels is outside the space
    ASSERT_EQ(WL_OK, wl_gx_tex_init(&tex, image, 8, 8, WL_GX_TEX_I8, false, false));
    wl_gx_direct_texture(0, &tex, NULL, NULL);
    texel_triangle(WL_GX_DIRECT_TRIANGLES, far, 3);
    ASSERT_EQ(1u, r->texel_absolute_over);
    ASSERT(r->texel_absolute_largest == 9001.0f * 8.0f);
    // (a texture of one colour draws the same wrapped: told apart from one of more colours)
    ASSERT_EQ(4u, r->texel_over_uniform);
    ASSERT_EQ(0, r->texel_visible_first[0]);
    image[1] = 0x80;
    texel_triangle(WL_GX_DIRECT_TRIANGLES, far, 3);
    ASSERT_EQ(2u, r->texel_absolute_over);
    ASSERT_EQ(4u, r->texel_over_uniform);
    ASSERT(strstr(r->texel_visible_first, "draw 8: s outside +/-64K texels unbiased") != NULL);
    image[1] = 0;
    PASS();
}

SUITE(fifo_check_suite) {
    RUN_TEST(gap_layout_reads_each_coordinate_through_its_slot);
    RUN_TEST(wrong_array_register_is_a_mismatch);
    RUN_TEST(short_vertex_is_a_desync);
    RUN_TEST(maps_sharing_texture_memory);
    RUN_TEST(colour_indexed_levels_not_blended);
    RUN_TEST(arrays_read_inside_their_memory);
    RUN_TEST(vertex_cache_reads_stale_after_a_write_without_invalidate);
    RUN_TEST(command_inside_a_primitive);
    RUN_TEST(copies_by_gx_rules);
    RUN_TEST(resident_copies_over_processor_writes);
    RUN_TEST(texture_cache_invalidated_after_writes);
    RUN_TEST(maps_by_footprint_and_libogc);
    RUN_TEST(tlut_slots_by_the_console);
    RUN_TEST(texel_coordinates_in_the_setup_units_range);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fifo_check_suite);
    GREATEST_MAIN_END();
}
