// SPDX-License-Identifier: MIT
// xbox/d3d8's device: a draw's vertices fetched at once (each element's bytes a range, a loop of its type) and GX's
// vertices made once each as words give the pictures the fetch vertex by vertex and the cleared structures gave (the
// switch d3d8fetchold, wl_d3d8_set_fetch_old): the workload-shaped scene of d3d8_fetch_scene.h drawn both ways by the
// host's software GX, compared byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"

enum { W = 640, H = 480 };

static WlD3d8Device *g_dev;

static int begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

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

// the scene's picture drawn with the fetch of before (old) or of now
static int scene(bool old, uint8_t *rgba, WlD3d8DrawStats *ds) {
    wl_d3d8_set_fetch_old(old);
    if (begin() != 0) {
        wl_d3d8_set_fetch_old(false);
        return -1;
    }
    fs_frame(g_dev);
    (void)wl_d3d8_read_frame(g_dev, rgba, W, H);
    wl_d3d8_draw_stats(g_dev, ds);
    end();
    wl_d3d8_set_fetch_old(false);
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

TEST the_scene_is_drawn_the_same_both_ways(void) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    WlD3d8DrawStats oa, ob;
    uint32_t lit = 0, d;
    size_t first, i;

    ASSERT_EQ(0, scene(true, a, &oa));
    ASSERT_EQ(0, scene(false, b, &ob));
    for (i = 0; i < sizeof b; i += 4) {
        lit += (b[i] | b[i + 1] | b[i + 2]) != 0;
    }
    ASSERT(lit > W * H / 4); // (the scene covers the screen's middle)
    d = differing(a, b, sizeof a, &first);
    if (d != 0) {
        fprintf(stderr, "%u bytes differ, the first at pixel %zu\n", (unsigned)d, first / 4);
    }
    ASSERT_EQ(0u, d);
    // the way before: each vertex fetched alone, each GX vertex a structure
    ASSERT_EQ(FS_DRAWS, oa.fetch_each);
    ASSERT_EQ(0u, oa.fetch_ranged);
    ASSERT_EQ(FS_DRAWS, oa.emit_structs);
    ASSERT_EQ(0u, oa.emit_words);
    // now: every draw a range, every GX vertex made once as words (256 a grid draw, 259 the spread one, 64 the strip)
    ASSERT_EQ(FS_DRAWS, ob.fetch_ranged);
    ASSERT_EQ(0u, ob.fetch_each);
    ASSERT_EQ(FS_DRAWS, ob.emit_words);
    ASSERT_EQ(5u * FS_VERTS + 3u + FS_RHW_VERTS, ob.emit_vertices);
    ASSERT_EQ(oa.cpu_draws, ob.cpu_draws);
    ASSERT_EQ(oa.xf_draws, ob.xf_draws);
    // (both routes drawn: the processor's and GX's transform unit; a vertex program's positions affine in v0, GX's too
    // before the xi trim, vsh_xf_draws, are not drawn now)
    ASSERT(ob.cpu_draws >= 1u && ob.xf_draws >= 1u);
    PASS();
}

// A stream whose range is not all guest memory: fetched vertex by vertex, which reports it and draws nothing, as before
TEST a_range_out_of_memory_is_reported_as_before(void) {
    WlD3d8Stats st[2];
    WlD3d8DrawStats ds;
    int k;

    for (k = 0; k < 2; k++) {
        wl_d3d8_set_fetch_old(k == 0);
        ASSERT_EQ(0, begin());
        wl_d3d8_set_vertex_shader(g_dev, fs_vs_prog);
        // (the last 64 vertices past the arena's end)
        wl_d3d8_set_stream_source(g_dev, 0, FS_BASE + FS_ARENA - 24u * (FS_VERTS - 64u), 24);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, FS_LIST, FS_IB_LIST);
        wl_d3d8_stats(g_dev, &st[k]);
        wl_d3d8_draw_stats(g_dev, &ds);
        ASSERT_EQ(1u, ds.fetch_each);
        ASSERT_EQ(0u, ds.fetch_ranged);
        end();
    }
    wl_d3d8_set_fetch_old(false);
    ASSERT_EQ(1u, st[0].unsupported);
    ASSERT_EQ(st[0].unsupported, st[1].unsupported);
    ASSERT_EQ(0u, st[1].draws);
    PASS();
}

SUITE(fetch) {
    RUN_TEST(the_scene_is_drawn_the_same_both_ways);
    RUN_TEST(a_range_out_of_memory_is_reported_as_before);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fetch);
    GREATEST_MAIN_END();
}
