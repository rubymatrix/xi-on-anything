// SPDX-License-Identifier: MIT
// xbox/d3d8's device: immediate mode's draws gathered and drawn as one where nothing changed between them give the
// pictures each drawn at its End gave (the switch d3d8batchold, wl_d3d8_set_batch_old): scenes of the test title's text
// (d3d8_imm_scene.h) with the states it sets again between two glyphs, and every way a pending draw is drawn - a
// texture, a render state, a constant, a matrix changed, another draw, a clear, primitives that do not merge, the
// fixed function's, draws at their own depth through a perspective (merged, then drawn one at a time), a flush between
// Begin and End - drawn both ways by the host's software GX, compared byte for byte.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_imm_scene.h"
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

    is_arena = calloc(1, IS_ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = is_arena_ptr;
    if (is_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK) {
        return -1;
    }
    return is_setup(g_dev);
}

static void end(void) {
    is_teardown(g_dev);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(is_arena);
    is_arena = NULL;
}

// XYZRHW | DIFFUSE vertices for a DrawVerticesUP between the glyphs: a triangle
static void up_triangle(WlD3d8Device *dev) {
    static const float p[3][2] = {{300, 300}, {400, 310}, {340, 420}};
    uint32_t i;

    for (i = 0; i < 3; i++) {
        is_putf(IS_UP + 20u * i, p[i][0]);
        is_putf(IS_UP + 20u * i + 4u, p[i][1]);
        is_putf(IS_UP + 20u * i + 8u, 0.25f);
        is_putf(IS_UP + 20u * i + 12u, 1.0f);
        is_put32(IS_UP + 20u * i + 16u, 0xFF30A0F0u - i * 0x00102000u);
    }
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_set_fvf(dev, 0x004 | 0x040);
    wl_d3d8_draw_vertices_up(dev, 5, 3, IS_UP, 20);
}

// a strip and a fan of 6, a list of 2 triangles and 2 quads, each its own draw, the same state
static void shapes(WlD3d8Device *dev, float x, float y) {
    static const float k[6][2] = {{0, 0}, {0, 20}, {14, 2}, {16, 24}, {30, 0}, {32, 22}};
    static const uint32_t prims[4] = {6, 7, 5, 8};
    float c[4] = {0.2f, 0.9f, 0.5f, 1.0f}, t[4] = {0.5f, 0.5f, 0, 1};
    uint32_t s, i;

    is_state(dev, &is_tex, is_ortho);
    for (s = 0; s < 4; s++) {
        uint32_t n = prims[s] == 8 ? 8u : 6u;

        wl_d3d8_begin(dev, prims[s]);
        for (i = 0; i < n; i++) {
            float p[4] = {x + 40.0f * (float)s + k[i % 6][0] + (i >= 6 ? 8.0f : 0.0f), y + k[i % 6][1], 0.4f, 1.0f};

            c[0] = 0.1f * (float)i;
            t[0] = 0.1f * (float)i;
            wl_d3d8_set_vertex_data(dev, 3, c);
            wl_d3d8_set_vertex_data(dev, 9, t);
            wl_d3d8_set_vertex_data(dev, 0, p);
        }
        wl_d3d8_end(dev);
    }
}

// the scene: every way the pending draws are drawn (each step's draws should merge where nothing changed)
static void scene(WlD3d8Device *dev) {
    static const float far_c[4] = {0.3f, 0.6f, 0.9f, 1.0f};
    float half[16];
    uint32_t i;

    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF101820u, 1.0f, 0);
    is_string(dev, 70, 4.0f, 8.0f, 0xFFE0C080u); // (over the 256 vertices: drawn as it fills)
    // the other texture
    for (i = 0; i < 10; i++) {
        is_state(dev, i < 5 ? &is_tex : &is_tex2, is_ortho);
        is_glyph(dev, 7, 4.0f + 9.0f * (float)i, 60.0f, 8.0f, 12.0f, 0.5f, 0xFFFFFFFFu);
    }
    // a render state between two glyphs (blending off), then back
    for (i = 0; i < 6; i++) {
        is_state(dev, &is_tex, is_ortho);
        wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE, i == 3 ? 0u : 1u);
        is_glyph(dev, 7, 120.0f + 9.0f * (float)i, 60.0f, 8.0f, 12.0f, 0.5f, 0x80FFFFFFu);
    }
    // the matrix (a constant) halved between two glyphs
    memcpy(half, is_ortho, sizeof half);
    for (i = 0; i < 4; i++) {
        half[i] *= 0.5f;
    }
    for (i = 0; i < 6; i++) {
        is_state(dev, &is_tex, i >= 3 ? half : is_ortho);
        is_glyph(dev, 7, 200.0f + 9.0f * (float)i, 60.0f, 8.0f, 12.0f, 0.5f, 0xFF80FF80u);
    }
    // another draw between the glyphs, and a clear of a rectangle
    is_string(dev, 3, 300.0f, 60.0f, 0xFF4080FFu);
    up_triangle(dev);
    is_string(dev, 3, 340.0f, 60.0f, 0xFF4080FFu);
    {
        const int32_t r[1][4] = {{380, 50, 420, 80}};

        wl_d3d8_clear(dev, 1, r, 0xF0u, 0xFF00FF00u, 1.0f, 0);
    }
    is_string(dev, 3, 400.0f, 60.0f, 0xFFFF4080u);
    // the primitives that merge with fans (strips, lists) and those that do not (quads after them)
    shapes(dev, 20.0f, 100.0f);
    shapes(dev, 200.0f, 100.0f);
    // a line strip (drawn alone), then fans
    is_state(dev, &is_tex, is_ortho);
    wl_d3d8_begin(dev, 4);
    for (i = 0; i < 5; i++) {
        float p[4] = {20.0f + 30.0f * (float)i, 140.0f + (float)(i & 1u) * 20.0f, 0.3f, 1.0f};

        wl_d3d8_set_vertex_data(dev, 0, p);
    }
    wl_d3d8_end(dev);
    is_string(dev, 4, 200.0f, 150.0f, 0xFFFFFF00u);
    // through a perspective, each glyph at its own depth: merged, then drawn one at a time (each its own fit)
    for (i = 0; i < 5; i++) {
        is_state(dev, &is_tex, is_persp);
        is_glyph(dev, 7, 40.0f + 30.0f * (float)i, 200.0f + 5.0f * (float)i, 24.0f, 30.0f, 1.0f + 0.25f * (float)i,
                 0xFFC0C0FFu);
    }
    // the same depth for every glyph through the perspective: one w, orthographic, merged
    for (i = 0; i < 5; i++) {
        is_state(dev, &is_tex, is_persp);
        is_glyph(dev, 7, 220.0f + 30.0f * (float)i, 200.0f, 24.0f, 30.0f, 1.5f, 0xFFFFC0C0u);
    }
    // a flush between Begin and End (a clear the title should not make there): the open draw kept
    is_state(dev, &is_tex, is_ortho);
    is_glyph(dev, 7, 400.0f, 200.0f, 8.0f, 12.0f, 0.5f, 0xFFFFFFFFu);
    wl_d3d8_begin(dev, 7);
    for (i = 0; i < 4; i++) {
        float p[4] = {420.0f + 10.0f * (float)(i == 1 || i == 2), 200.0f + 12.0f * (float)(i >= 2), 0.5f, 1.0f};

        wl_d3d8_set_vertex_data(dev, 3, far_c);
        wl_d3d8_set_vertex_data(dev, 0, p);
        if (i == 1) {
            const int32_t r[1][4] = {{500, 200, 520, 220}};

            wl_d3d8_clear(dev, 1, r, 0xF0u, 0xFF0000FFu, 1.0f, 0);
        }
    }
    wl_d3d8_end(dev);
    // the fixed function's own (an XYZ FVF through GX's transform unit: drawn alone), then glyphs
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_set_fvf(dev, 0x002 | 0x040);
    wl_d3d8_set_texture(dev, 0, NULL);
    wl_d3d8_begin(dev, 7);
    for (i = 0; i < 4; i++) {
        float p[4] = {-0.9f + 0.2f * (float)(i == 1 || i == 2), -0.9f + 0.2f * (float)(i >= 2), 0.5f, 1.0f};

        wl_d3d8_set_vertex_data(dev, 3, far_c);
        wl_d3d8_set_vertex_data(dev, 0, p);
    }
    wl_d3d8_end(dev);
    is_string(dev, 5, 300.0f, 300.0f, 0xFF80C0FFu);
}

static int picture(bool old, uint8_t *rgba, WlD3d8DrawStats *ds, WlD3d8Stats *st) {
    wl_d3d8_set_batch_old(old);
    if (begin() != 0) {
        wl_d3d8_set_batch_old(false);
        return -1;
    }
    scene(g_dev);
    wl_d3d8_batch_flush(g_dev); // (the counts of the frame's draws, read before its present)
    wl_d3d8_stats(g_dev, st);
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, rgba, W, H);
    wl_d3d8_draw_stats(g_dev, ds);
    end();
    wl_d3d8_set_batch_old(false);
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
    WlD3d8Stats sa, sb;
    uint32_t lit = 0, d;
    size_t first, i;

    ASSERT_EQ(0, picture(true, a, &oa, &sa));
    ASSERT_EQ(0, picture(false, b, &ob, &sb));
    for (i = 0; i < sizeof b; i += 4) {
        lit += b[i] != 0x10 || b[i + 1] != 0x18 || b[i + 2] != 0x20;
    }
    ASSERT(lit > 20000u); // (the glyphs, the shapes and the rectangles drawn)
    d = differing(a, b, sizeof a, &first);
    if (d != 0) {
        fprintf(stderr, "%u bytes differ, the first at pixel %zu (%zu, %zu)\n", (unsigned)d, first / 4,
                first / 4 % W, first / 4 / W);
    }
    fprintf(stderr, "draws %u (vertices %u); merged %u in %u merged draws, %u split; pixels not the clear's %u\n",
            (unsigned)sb.draws, (unsigned)sb.vertices, (unsigned)ob.batch_merged, (unsigned)ob.batch_draws,
            (unsigned)ob.batch_split, (unsigned)lit);
    ASSERT_EQ(0u, d);
    // each draw at its End before; now most merged, the perspective's split, the title's draws counted the same
    ASSERT_EQ(0u, oa.batch_merged);
    ASSERT_EQ(0u, oa.batch_draws);
    ASSERT(ob.batch_merged > 100u);
    ASSERT(ob.batch_draws >= 10u && ob.batch_draws < ob.batch_merged / 3u);
    ASSERT_EQ(1u, ob.batch_split);
    ASSERT_EQ(sa.draws, sb.draws);
    ASSERT_EQ(sa.vertices, sb.vertices);
    ASSERT_EQ(sa.unsupported, sb.unsupported);
    PASS();
}

SUITE(batch) {
    RUN_TEST(the_scene_is_drawn_the_same_both_ways);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(batch);
    GREATEST_MAIN_END();
}
