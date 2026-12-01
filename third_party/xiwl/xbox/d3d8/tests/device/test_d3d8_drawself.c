// SPDX-License-Identifier: MIT
// xbox/d3d8's device: the processor's orthographic draws sent with their strips and fans as they are when no vertex is
// behind the eye, every w the same seen without a division, a depth bias of 0 not taken, and a fixed-function vertex's
// coordinates and colour 1 made only for what GX is sent give the pictures the way before gave (the switch
// d3d8drawselfold, wl_d3d8_set_drawself_old: every primitive made a list and looked at to cull, every coordinate and
// colour made): pre-transformed draws of every Xbox primitive (every w the same, one vertex behind the eye, w that
// differ, a depth bias, two colours and two coordinate sets of which GX is sent one) and the workload-shaped scene of
// d3d8_fetch_scene.h, drawn by the host's software GX, compared byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    W = 640,
    H = 480,
    VB_SCREEN = FS_BASE + 0x40000u, // XYZRHW | DIFFUSE | SPECULAR | TEX2: 40 bytes a vertex
    STRIDE = 40,
    COUNT = 24, // a primitive's vertices: two rows of 12 across the screen
    PRIMS = 10
};

static WlD3d8Device *g_dev;

// vertex i of a band at row `band`: rhw 1 (or a slope of rhw when `slope`; -1 at `behind`), two colours, two sets
static void band(uint32_t va, int band, bool slope, int behind) {
    uint32_t i;

    for (i = 0; i < COUNT; i++) {
        uint32_t at = va + i * STRIDE;
        float rhw = slope ? 1.0f / (1.0f + 0.1f * (float)i) : 1.0f;

        fs_putf(at, 16.0f + 50.0f * (float)(i / 2u) + ((i & 3u) == 3u ? 7.0f : 0.0f));
        fs_putf(at + 4, 20.0f + 42.0f * (float)band + ((i & 1u) ? 36.0f : 0.0f));
        fs_putf(at + 8, (0.2f + 0.02f * (float)i) * 16777215.0f);
        fs_putf(at + 12, (int)i == behind ? -1.0f : rhw);
        fs_put32(at + 16, 0xFF102030u + i * 0x0A0703u);
        fs_put32(at + 20, 0x80FFFFFFu - i * 0x030507u);
        fs_putf(at + 24, (float)i / 6.0f);
        fs_putf(at + 28, (float)(i & 1u));
        fs_putf(at + 32, 3.0f - (float)i / 5.0f);
        fs_putf(at + 36, 0.5f);
    }
}

static int begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    int b;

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
    for (b = 0; b < PRIMS; b++) {
        // (bands 0-9 every w in front the same, 1, 4 and 7 with a vertex behind the eye; then one whose w differ)
        band(VB_SCREEN + (uint32_t)b * COUNT * STRIDE, b, false, b % 3 == 1 ? 5 : -1);
    }
    band(VB_SCREEN + PRIMS * COUNT * STRIDE, PRIMS, true, -1);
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

// every Xbox primitive (1 points .. 10 polygon) pre-transformed, a band each, then the band of w that differ as a strip,
// a strip with a depth bias, the scene
static void draws(WlD3d8Device *dev) {
    uint32_t prim;

    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_set_fvf(dev, 0x004 | 0x040 | 0x080 | 0x200);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 0);
    for (prim = 1; prim <= PRIMS; prim++) {
        wl_d3d8_draw_vertices_up(dev, prim, COUNT, VB_SCREEN + (prim - 1u) * COUNT * STRIDE, STRIDE);
    }
    wl_d3d8_draw_vertices_up(dev, 6, COUNT, VB_SCREEN + PRIMS * COUNT * STRIDE, STRIDE);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZBIAS, 3);
    wl_d3d8_draw_vertices_up(dev, 6, COUNT, VB_SCREEN, STRIDE);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZBIAS, 0);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
    fs_draws(dev);
}

static int picture(bool old, uint8_t *rgba, WlD3d8Stats *st, WlD3d8DrawStats *ds) {
    wl_d3d8_set_drawself_old(old);
    if (begin() != 0) {
        wl_d3d8_set_drawself_old(false);
        return -1;
    }
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    draws(g_dev);
    wl_d3d8_stats(g_dev, st);
    wl_d3d8_draw_stats(g_dev, ds);
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, rgba, W, H);
    end();
    wl_d3d8_set_drawself_old(false);
    return 0;
}

TEST the_draws_are_drawn_the_same_both_ways(void) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    WlD3d8Stats sa, sb;
    WlD3d8DrawStats da, db;
    uint32_t lit = 0, d = 0;
    size_t i, first = sizeof a;

    ASSERT_EQ(0, picture(true, a, &sa, &da));
    ASSERT_EQ(0, picture(false, b, &sb, &db));
    for (i = 0; i < sizeof b; i += 4) {
        lit += (b[i] | b[i + 1] | b[i + 2]) != 0;
    }
    for (i = 0; i < sizeof a; i++) {
        if (a[i] != b[i]) {
            first = first == sizeof a ? i : first;
            d++;
        }
    }
    if (d != 0) {
        fprintf(stderr, "%u bytes differ, the first at pixel %zu (%zu, %zu)\n", (unsigned)d, first / 4,
                first / 4 % W, first / 4 / W);
    }
    ASSERT_EQ(0u, d);
    ASSERT(lit > W * H / 8);
    ASSERT_EQ(sa.draws, sb.draws);
    ASSERT_EQ(sa.vertices, sb.vertices);
    ASSERT_EQ(da.orthographic, db.orthographic);
    ASSERT_EQ(da.perspective, db.perspective);
    // (the bands with a vertex behind the eye culled both ways; the others sent as they are now, none before)
    ASSERT(da.culled > 0u);
    ASSERT_EQ(da.culled, db.culled);
    ASSERT_EQ(0u, da.self_ortho_kept);
    ASSERT_EQ(0u, da.self_ortho_flat);
    // (every band but the one whose w differ seen flat, that one by no fit; the seven bands in front, the band of w
    // that differ and the depth bias's strip kept)
    ASSERT(db.self_ortho_flat >= PRIMS + 1u);
    ASSERT(db.orthographic > db.self_ortho_flat);
    ASSERT(db.self_ortho_kept >= 9u);
    PASS();
}

SUITE(drawself) {
    RUN_TEST(the_draws_are_drawn_the_same_both_ways);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(drawself);
    GREATEST_MAIN_END();
}
