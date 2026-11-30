// SPDX-License-Identifier: MIT
// xbox/d3d8's device: a draw's 16-bit indices read once straight into its primitives' references, and its integer
// elements made floats through their bits, give the pictures the way before gave (the switch d3d8drawold,
// wl_d3d8_set_draw_old: the indices read into 32-bit ones, scanned, made references and copied; the integers made
// floats through a double): the workload-shaped scene of d3d8_fetch_scene.h and every Xbox primitive drawn from indices
// whose smallest is not 0, with and without a base vertex and from the caller's vertices, by the host's software GX,
// compared byte for byte; and every integer of the integer types made the same float both ways.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "greatest.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"

enum {
    W = 640,
    H = 480,
    IB_ROWS = FS_BASE + 0x40000u, // the strip's indices of the grid's rows 5..14 (their smallest 80)
    BASE_VERTEX = 100u,           // (the stream moved back as many vertices)
    PRIMS = 10
};

static WlD3d8Device *g_dev;
static uint32_t g_rows;

static int begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    uint32_t k = 0;
    int x, y;

    fs_arena = calloc(1, FS_ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK) {
        return -1;
    }
    for (y = 5; y + 1 < FS_GRID; y++) {
        for (x = 0; x < FS_GRID; x++) {
            fs_put16(IB_ROWS + 2u * k++, (uint16_t)(y * FS_GRID + x));
            fs_put16(IB_ROWS + 2u * k++, (uint16_t)((y + 1) * FS_GRID + x));
        }
    }
    g_rows = k;
    return fs_setup(g_dev);
}

static void end(void) {
    fs_teardown(g_dev);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(fs_arena);
    fs_arena = NULL;
}

// every Xbox primitive (1 points .. 10 polygon) from the rows' indices: through the compressed declaration (a vertex
// program's before the xi trim) from the streams, with the
// base vertex, of an odd count and of too few for one, from the caller's vertices; the strip by the fixed function
static void primitives(WlD3d8Device *dev) {
    uint32_t prim;

    wl_d3d8_set_vertex_shader(dev, fs_vs_prog);
    for (prim = 1; prim <= PRIMS; prim++) {
        wl_d3d8_set_stream_source(dev, 0, FS_VB_HALO, 24);
        wl_d3d8_set_base_vertex(dev, 0);
        wl_d3d8_draw_indexed_vertices(dev, prim, g_rows, IB_ROWS);
        wl_d3d8_draw_indexed_vertices(dev, prim, 7, IB_ROWS + 2u * 9u);
        wl_d3d8_draw_indexed_vertices(dev, prim, 2, IB_ROWS);
        wl_d3d8_set_stream_source(dev, 0, FS_VB_HALO - 24u * BASE_VERTEX, 24);
        wl_d3d8_set_base_vertex(dev, BASE_VERTEX);
        wl_d3d8_draw_indexed_vertices(dev, prim, g_rows - 3u, IB_ROWS + 2u * 3u);
        wl_d3d8_draw_indexed_vertices_up(dev, prim, g_rows, IB_ROWS, FS_VB_HALO, 24);
    }
    wl_d3d8_set_base_vertex(dev, 0);
    wl_d3d8_set_vertex_shader(dev, fs_vs_ff);
    wl_d3d8_set_stream_source(dev, 0, FS_VB_POS, 12);
    wl_d3d8_set_stream_source(dev, 1, FS_VB_CT, 12);
    wl_d3d8_draw_indexed_vertices(dev, 6, g_rows, IB_ROWS);
}

// the scene's picture (frame 0) or the primitives' (1) drawn the way before (old) or of now
static int picture(bool old, int frame, uint8_t *rgba, WlD3d8Stats *st, WlD3d8DrawStats *ds) {
    wl_d3d8_set_draw_old(old);
    if (begin() != 0) {
        wl_d3d8_set_draw_old(false);
        return -1;
    }
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    if (frame == 0) {
        fs_draws(g_dev);
    } else {
        primitives(g_dev);
    }
    wl_d3d8_stats(g_dev, st);
    wl_d3d8_draw_stats(g_dev, ds);
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, rgba, W, H);
    end();
    wl_d3d8_set_draw_old(false);
    return 0;
}

static uint32_t differing(const uint8_t *a, const uint8_t *b, size_t n, size_t *first) {
    uint32_t d = 0;
    size_t i;

    *first = n;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            *first = *first == n ? i : *first;
            d++;
        }
    }
    return d;
}

static int same_both_ways(int frame, WlD3d8DrawStats *now) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    WlD3d8Stats sa, sb;
    WlD3d8DrawStats da;
    uint32_t lit = 0, d;
    size_t first, i;

    if (picture(true, frame, a, &sa, &da) != 0 || picture(false, frame, b, &sb, now) != 0) {
        return -1;
    }
    for (i = 0; i < sizeof b; i += 4) {
        lit += (b[i] | b[i + 1] | b[i + 2]) != 0;
    }
    d = differing(a, b, sizeof a, &first);
    if (d != 0) {
        fprintf(stderr, "frame %d: %u bytes differ, the first at pixel %zu\n", frame, (unsigned)d, first / 4);
    }
    if (lit < W * H / 8 || d != 0 || sa.draws != sb.draws || sa.vertices != sb.vertices ||
        sa.unsupported != sb.unsupported || da.index_draws != 0) {
        fprintf(stderr, "frame %d: lit %u, draws %u %u, vertices %u %u, unsupported %u %u, before's index draws %u\n",
                frame, (unsigned)lit, (unsigned)sa.draws, (unsigned)sb.draws, (unsigned)sa.vertices,
                (unsigned)sb.vertices, (unsigned)sa.unsupported, (unsigned)sb.unsupported, (unsigned)da.index_draws);
        return -1;
    }
    return 0;
}

TEST the_scene_is_drawn_the_same_both_ways(void) {
    WlD3d8DrawStats ds;

    ASSERT_EQ(0, same_both_ways(0, &ds));
    // the five indexed draws read straight (their smallest index 0), the spread one's references its distinct
    // indices' slots
    ASSERT_EQ(5u, ds.index_draws);
    ASSERT_EQ(0u, ds.index_based);
    PASS();
}

TEST every_primitive_is_drawn_the_same_both_ways(void) {
    WlD3d8DrawStats ds;

    ASSERT_EQ(0, same_both_ways(1, &ds));
    // each primitive's four draws of a whole primitive or more, the two-index draw of the points and lines (1-4), the
    // fixed function's strip: their smallest index not 0 (80, or more)
    ASSERT_EQ(PRIMS * 4u + 4u + 1u, ds.index_draws);
    ASSERT_EQ(PRIMS * 4u + 4u + 1u, ds.index_based);
    PASS();
}

// Indices not all guest memory, and spread indices whose vertices are not all (the far ones past the arena: fetched
// one at a time after all, which finds them): reported, nothing drawn, as before
TEST indices_out_of_memory_are_reported_as_before(void) {
    WlD3d8Stats st[2];
    int k;

    for (k = 0; k < 2; k++) {
        wl_d3d8_set_draw_old(k == 0);
        ASSERT_EQ(0, begin());
        wl_d3d8_set_vertex_shader(g_dev, fs_vs_prog);
        wl_d3d8_set_stream_source(g_dev, 0, FS_VB_HALO, 24);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, 300, FS_BASE + FS_ARENA - 100u);
        wl_d3d8_set_stream_source(g_dev, 0, FS_BASE + FS_ARENA - 24u * (FS_FAR + 1u), 24);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, FS_LIST + 3u, FS_IB_SPARSE);
        wl_d3d8_stats(g_dev, &st[k]);
        end();
    }
    wl_d3d8_set_draw_old(false);
    ASSERT_EQ(2u, st[0].unsupported);
    ASSERT_EQ(st[0].unsupported, st[1].unsupported);
    ASSERT_EQ(0u, st[0].draws);
    ASSERT_EQ(0u, st[1].draws);
    PASS();
}

// Every 16-bit integer of the signed and normalized types, every 11- and 10-bit field of NORMPACKED3, made the same
// floats from their bits as through a double (d3d8_fetch_draw both ways, register by register, bit for bit)
enum { INT_VERTS = 65536u, INT_STRIDE = 28u, INT_CHUNK = 1024u };
static uint8_t *g_ints;

static void *ints_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < FS_BASE || va - FS_BASE > INT_VERTS * INT_STRIDE || bytes > INT_VERTS * INT_STRIDE - (va - FS_BASE)) {
        return NULL;
    }
    return g_ints + (va - FS_BASE);
}

TEST integers_are_made_the_same_floats_both_ways(void) {
    // v1 NORMSHORT2, v2 SHORT2, v3 NORMPACKED3, v4 NORMSHORT3, v5 SHORT4, v6 NORMSHORT1 (28 bytes)
    static const uint32_t decl[] = {0x20000000u, 0x40210000u | 1, 0x40250000u | 2, 0x40160000u | 3,
                                    0x40310000u | 4, 0x40450000u | 5, 0x40110000u | 6, 0xFFFFFFFFu};
    static float a[INT_CHUNK][D3D8_REGS][4], b[INT_CHUNK][D3D8_REGS][4];
    WlD3d8VertexShader *vs = NULL;
    WlD3d8Device *dev = NULL;
    WlD3d8Config cfg;
    uint32_t i, k, r, differ = 0, extreme = 0;

    g_ints = calloc(INT_VERTS, INT_STRIDE);
    ASSERT(g_ints != NULL);
    for (i = 0; i < INT_VERTS; i++) {
        uint8_t *p = g_ints + i * INT_STRIDE;
        uint32_t packed = (i & 0x7FFu) | ((i * 5u) & 0x7FFu) << 11 | ((i >> 1) & 0x3FFu) << 22;

        wl_wr_le16(p, (uint16_t)i);
        wl_wr_le16(p + 2, (uint16_t)~i);
        wl_wr_le16(p + 4, (uint16_t)i);
        wl_wr_le16(p + 6, (uint16_t)(i * 3u));
        wl_wr_le32(p + 8, packed);
        wl_wr_le16(p + 12, (uint16_t)i);
        wl_wr_le16(p + 14, (uint16_t)(i ^ 0x5555u));
        wl_wr_le16(p + 16, (uint16_t)(0u - i));
        for (k = 0; k < 4; k++) {
            wl_wr_le16(p + 18 + 2 * k, (uint16_t)(i + k));
        }
        wl_wr_le16(p + 26, (uint16_t)(i * 7u));
    }
    wl_gx_init();
    wl_host_gx_direct_reset();
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = ints_ptr;
    ASSERT_EQ(WL_OK, wl_d3d8_create(&cfg, &dev));
    ASSERT_EQ(WL_OK, wl_d3d8_create_vertex_shader(dev, decl, sizeof decl / sizeof decl[0], NULL, 0, &vs));
    wl_d3d8_set_vertex_shader(dev, vs);
    wl_d3d8_set_stream_source(dev, 0, FS_BASE, INT_STRIDE);
    for (i = 0; i < INT_VERTS; i += INT_CHUNK) {
        const D3d8Decl *d = d3d8_decl_current(dev);

        wl_d3d8_set_draw_old(true);
        ASSERT(d3d8_fetch_draw(dev, d, i, INT_CHUNK, NULL, INT_CHUNK, 0, 0, 0x7Eu, a));
        wl_d3d8_set_draw_old(false);
        ASSERT(d3d8_fetch_draw(dev, d, i, INT_CHUNK, NULL, INT_CHUNK, 0, 0, 0x7Eu, b));
        for (k = 0; k < INT_CHUNK; k++) {
            for (r = 1; r <= 6; r++) {
                differ += memcmp(a[k][r], b[k][r], sizeof a[k][r]) != 0;
            }
            extreme += a[k][1][0] == -1.0f; // (-32768 and -32767: the clamp)
        }
    }
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_delete_vertex_shader(dev, vs);
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(g_ints);
    g_ints = NULL;
    ASSERT_EQ(0u, differ);
    ASSERT(extreme >= 1u);
    PASS();
}

SUITE(indices) {
    RUN_TEST(the_scene_is_drawn_the_same_both_ways);
    RUN_TEST(every_primitive_is_drawn_the_same_both_ways);
    RUN_TEST(indices_out_of_memory_are_reported_as_before);
    RUN_TEST(integers_are_made_the_same_floats_both_ways);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(indices);
    GREATEST_MAIN_END();
}
