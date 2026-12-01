// SPDX-License-Identifier: MIT
// xi texfirst S1 (2026-11-23): the back buffer's depth parked for a render target only when the target writes depth
// (gx_target.h wl_gx_target_set_lazy_depth; the device asks wl_gx_target_depth_write before a draw or clear that writes
// depth into a target). Each scene is drawn twice, lazy and with the switch d3d8lazydepthold (parked at every park, as
// before), and must give the same pixels: the world drawn with depth; a menus-like target drawn with no depth surface;
// the target composited; world draws after it that read the world's depth (one hidden behind it, one in front). Then a
// target that clears and writes depth, and one that writes depth with no clear first: the world's depth must come back
// after them. The lazy park holds no depth block where no target writes depth: the arena that much lower.
// xi targets P1 (2026-11-23, docs/wii.md "Render targets: the UI straight into the back buffer"): FFXI's menus' target
// bound with its depth surface, as the game binds it, against bound without it (the front end's FFXI_UI_DEPTH): every
// menus' draw is at z = 0 under LESSEQUAL, which always passes, so the picture is the same; without the depth surface no
// draw writes depth into the target, and the park holds the back buffer's colour alone.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_target.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, GPU = 8u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, RT = BASE + 0x20000u, RT_W = 128, RT_H = 128, DEPTH = BASE + 0xF0000u };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static uint8_t g_frame[W * H * 4];
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static void put32(uint32_t va, uint32_t v) {
    wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put32(va, u);
}

static void begin(bool old) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    WlGxTargetStats ignored;

    wl_d3d8_set_lazydepth_old(old);
    g_arena = calloc(1, ARENA);
    g_gpu = aligned_alloc(32, GPU);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.arena = g_gpu;
    cfg.arena_bytes = GPU;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203); // LESSEQUAL
    wl_gx_target_stats(&ignored, true);
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    free(g_gpu);
    g_arena = NULL;
    g_gpu = NULL;
    wl_d3d8_set_lazydepth_old(false);
}

static uint32_t px(int x, int y) {
    const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

enum { FVF_RHW = 0x004 | 0x040 | 0x100 }; // XYZRHW, DIFFUSE, TEX1: 28 bytes

static uint32_t rhw_vertex(uint32_t va, float x, float y, float z, uint32_t argb, float u, float v) {
    putf(va, x);
    putf(va + 4, y);
    putf(va + 8, z * 16777215.0f);
    putf(va + 12, 1.0f);
    put32(va + 16, argb);
    putf(va + 20, u);
    putf(va + 24, v);
    return va + 28u;
}

// a quad of one colour at depth z (its texture coordinates the target's texels, for the composite)
static void quad(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb) {
    uint32_t v = rhw_vertex(va, x0, y0, z, argb, 0, 0);
    v = rhw_vertex(v, x1, y0, z, argb, RT_W, 0);
    v = rhw_vertex(v, x0, y1, z, argb, 0, RT_H);
    (void)rhw_vertex(v, x1, y1, z, argb, RT_W, RT_H);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

enum { MENUS, TARGET_CLEARS_DEPTH, TARGET_WRITES_DEPTH };

// The scene: the world (red at depth 0.5 over the EFB's corner the target draws over), the target, the composite, then
// blue at 0.7 (behind the world: hidden where the world's depth came back) and yellow at 0.3 (in front: shown)
static void scene(int kind, uint8_t *frame, uint32_t *park_kb, uint32_t *depths) {
    WlD3d8Image rt, depth;
    WlD3d8TexCensus c;
    WlGxTargetStats st;
    int f;

    memset(&depth, 0, sizeof depth);
    depth.data_va = DEPTH;
    memset(&rt, 0, sizeof rt);
    rt.key = RT + 0x8000u;
    rt.data_va = RT;
    rt.format = 0x2u << 4 | 0x12u << 8 | 1u << 16; // LIN_A8R8G8B8
    rt.size = (RT_W - 1u) | (RT_H - 1u) << 12 | (RT_W * 4u / 64u - 1u) << 24;
    for (f = 0; f < 2; f++) {
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        quad(VB, 0, 0, 200, 200, 0.5f, 0xFFFF0000u);
        // the target: no depth surface (the menus), or one whose depth it clears and writes, or writes alone
        wl_d3d8_set_render_target(g_dev, &rt, kind == MENUS ? NULL : &depth);
        wl_d3d8_clear(g_dev, 0, NULL, kind == TARGET_CLEARS_DEPTH ? 0xF1u : 0xF0u, 0x00000000u, 1.0f, 0);
        quad(VB + 0x100u, 16, 16, 112, 112, 0.1f, 0xFF00FF00u);
        quad(VB + 0x200u, 32, 32, 96, 96, 0.9f, 0xFF00FFFFu); // (behind the green where depth is written)
        // the composite and the world after it
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, &rt);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
        quad(VB + 0x300u, 300, 300, 300 + RT_W, 300 + RT_H, 0.0f, 0xFFFFFFFFu);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        quad(VB + 0x400u, 0, 0, 150, 150, 0.7f, 0xFF0000FFu);
        quad(VB + 0x500u, 40, 40, 80, 80, 0.3f, 0xFFFFFF00u);
        wl_d3d8_present(g_dev);
    }
    (void)wl_d3d8_read_frame(g_dev, frame, W, H);
    wl_d3d8_texture_census(g_dev, &c);
    wl_gx_target_stats(&st, false);
    *park_kb = c.owner_kb[WL_D3D8_OWNER_PARK];
    *depths = st.depths;
}

static uint8_t g_old[W * H * 4];

static enum greatest_test_res same_pixels(int kind, bool depth_parked) {
    uint32_t park_old, park_new, depths_old, depths_new;

    begin(true);
    scene(kind, g_old, &park_old, &depths_old);
    end();
    begin(false);
    scene(kind, g_frame, &park_new, &depths_new);
    end();
    fprintf(stderr, "scene %d: park %u KB, %u depth copies as before; %u KB, %u lazy\n", kind, (unsigned)park_old,
            (unsigned)depths_old, (unsigned)park_new, (unsigned)depths_new);
    ASSERT_EQ(0, memcmp(g_old, g_frame, sizeof g_frame));
    // the world's depth back after the target: blue hidden behind the red, yellow in front
    ASSERT_EQ(0xFF0000u, px(140, 20));
    ASSERT_EQ(0xFF0000u, px(20, 140));
    ASSERT_EQ(0xFFFF00u, px(60, 60));
    ASSERT_EQ(0xFF0000u, px(120, 120));
    // the composite: the target's green over its clear, its cyan behind the green only where depth is written
    ASSERT_EQ(0x00FF00u, px(300 + 20, 300 + 20));
    ASSERT_EQ(kind == MENUS ? 0x00FFFFu : 0x00FF00u, px(300 + 64, 300 + 64));
    ASSERT_EQ(2u, depths_old); // (one park a frame, its depth with it)
    if (depth_parked) {
        ASSERT_EQ(2u, depths_new);
        ASSERT_EQ(park_old, park_new);
    } else {
        ASSERT_EQ(0u, depths_new);
        ASSERT_EQ(park_old / 2u, park_new); // (no depth block: the colour's alone, RT_W x RT_H RGBA8)
        ASSERT_EQ((uint32_t)(RT_W * RT_H * 4 / 1024), park_new);
    }
    PASS();
}

// ---- xi targets P1: the menus' target with and without its depth ----

enum { UI = BASE + 0x80000u };

static void quad_uv(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb, float u1, float v1) {
    uint32_t v = rhw_vertex(va, x0, y0, z, argb, 0, 0);
    v = rhw_vertex(v, x1, y0, z, argb, u1, 0);
    v = rhw_vertex(v, x0, y1, z, argb, 0, v1);
    (void)rhw_vertex(v, x1, y1, z, argb, u1, v1);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

static void blend_test(bool blend, uint32_t src, uint32_t dst, bool test, uint32_t ref) {
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, blend);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, src);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, dst);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, test);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204); // GREATER
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, ref);
}

// FFXI's frame (f_100118a0), twice: the world into its target with depth; stretched onto the back buffer with Z off;
// the menus' 640x480 target (with the depth surface or none) given the stretch at alpha 0 with Z off, then the menus'
// quads at z = 0 with Z on and writes on, LESSEQUAL (SRCALPHA/INVSRCALPHA and SRCALPHA/ONE, alpha test GREATER 0); the
// composite, alpha test GREATER 0, no blend, Z off
static void menus_scene(bool ui_depth, uint8_t *frame, uint32_t *park_kb, uint32_t *depths) {
    WlD3d8Image rt, ui, depth;
    WlD3d8TexCensus c;
    WlGxTargetStats st;
    int f;

    memset(&depth, 0, sizeof depth);
    depth.data_va = DEPTH;
    memset(&rt, 0, sizeof rt);
    rt.key = RT + 0x8000u;
    rt.data_va = RT;
    rt.format = 0x2u << 4 | 0x12u << 8 | 1u << 16; // LIN_A8R8G8B8
    rt.size = (RT_W - 1u) | (RT_H - 1u) << 12 | (RT_W * 4u / 64u - 1u) << 24;
    ui = rt;
    ui.key = UI + 0x8000u;
    ui.data_va = UI;
    ui.size = (W - 1u) | (H - 1u) << 12 | (W * 4u / 64u - 1u) << 24;
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MINFILTER, 1); // POINT
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MAGFILTER, 1);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 2); // SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, 2);
    for (f = 0; f < 2; f++) {
        wl_d3d8_set_render_target(g_dev, &rt, &depth);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 0); // DIFFUSE
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 0);
        blend_test(false, 0, 0, false, 0);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 1);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF102030u, 1.0f, 0);
        quad(VB, 0, 0, 64, 128, 0.5f, 0xFFFF0000u);
        quad(VB + 0x80u, 32, 32, 96, 96, 0.3f, 0x8000FF00u);
        // the stretch, Z off
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, &rt);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 2);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
        quad_uv(VB + 0x100u, 0, 0, W, H, 0.0f, 0xFF808080u, RT_W, RT_H);
        // the menus' target: the stretch at alpha 0, Z off, then the menus at z = 0
        wl_d3d8_set_render_target(g_dev, &ui, ui_depth ? &depth : NULL);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 0); // DIFFUSE
        quad_uv(VB + 0x180u, 0, 0, W, H, 0.0f, 0x00808080u, RT_W, RT_H);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 0);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 1);
        blend_test(true, 0x302, 0x303, true, 0); // SRCALPHA/INVSRCALPHA
        quad(VB + 0x200u, 100, 100, 300, 200, 0.0f, 0x80FFFF00u);
        quad(VB + 0x280u, 150, 150, 350, 250, 0.0f, 0xC00000FFu); // (over the first: z = 0 passes LESSEQUAL)
        blend_test(true, 0x302, 1, true, 0); // SRCALPHA/ONE
        quad(VB + 0x300u, 200, 50, 500, 120, 0.0f, 0x6040FF40u);
        // the composite
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, &ui);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 2);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
        blend_test(false, 0, 0, true, 0);
        quad_uv(VB + 0x380u, 0, 0, W, H, 1.0f, 0xFF808080u, W, H);
        blend_test(false, 0, 0, false, 0);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_present(g_dev);
    }
    (void)wl_d3d8_read_frame(g_dev, frame, W, H);
    wl_d3d8_texture_census(g_dev, &c);
    wl_gx_target_stats(&st, false);
    *park_kb = c.owner_kb[WL_D3D8_OWNER_PARK];
    *depths = st.depths;
}

// (xi targets P0) the census's slot of a target's address, or NULL
static const WlD3d8TargetCensus *census_of(const WlD3d8TargetCensus *c, unsigned n, uint32_t va) {
    unsigned i;

    for (i = 0; i < n; i++) {
        if (c[i].data_va == va) {
            return &c[i];
        }
    }
    return NULL;
}

TEST a_ui_target_with_depth_at_z0_matches_one_without(void) {
    uint32_t park_with, park_without, depths_with, depths_without;
    unsigned differ = 0, n;
    size_t i;
    WlD3d8TargetCensus cen[WL_D3D8_TARGET_SLOTS];
    const WlD3d8TargetCensus *menus, *world;

    begin(false);
    menus_scene(true, g_old, &park_with, &depths_with);
    // (xi targets P0: wl_d3d8_target_census) the two targets, their takes and the two frames' counts
    n = wl_d3d8_target_census(g_dev, cen, WL_D3D8_TARGET_SLOTS);
    menus = census_of(cen, n, UI);
    world = census_of(cen, n, RT);
    ASSERT(menus != NULL && world != NULL);
    fprintf(stderr, "census: menus %u KB taken %d at %u, draws %u clears %u samples %u resolves %u zwrites %u; world %u KB "
            "draws %u clears %u samples %u resolves %u\n", (unsigned)menus->kb, (int)menus->taken,
            (unsigned)menus->taken_frame, (unsigned)menus->draws, (unsigned)menus->clears, (unsigned)menus->samples,
            (unsigned)menus->resolves, (unsigned)menus->zwrites, (unsigned)world->kb, (unsigned)world->draws,
            (unsigned)world->clears, (unsigned)world->samples, (unsigned)world->resolves);
    ASSERT(menus->taken && world->taken);
    ASSERT_EQ((uint32_t)(W * H * 4 / 1024), menus->kb);
    ASSERT_EQ((uint32_t)(RT_W * RT_H * 4 / 1024), world->kb);
    ASSERT_EQ(8u, menus->draws); // (the stretch at alpha 0 and three menus' quads, twice)
    ASSERT_EQ(0u, menus->clears);
    ASSERT_EQ(4u, world->draws);
    ASSERT_EQ(2u, world->clears);
    ASSERT(menus->samples >= 2u && world->samples >= 4u && menus->resolves >= 2u && world->resolves >= 2u);
    ASSERT(menus->zwrites >= 1u); // (the menus' depth writes while the back buffer is parked)
    end();
    begin(false);
    menus_scene(false, g_frame, &park_without, &depths_without);
    end();
    for (i = 0; i < sizeof g_frame; i += 4) { // (the colours; the alpha is the EFB's)
        differ += memcmp(g_old + i, g_frame + i, 3) != 0;
    }
    fprintf(stderr, "menus: with depth park %u KB, %u depth copies; without %u KB, %u; %u pixels differ\n",
            (unsigned)park_with, (unsigned)depths_with, (unsigned)park_without, (unsigned)depths_without, differ);
    ASSERT_EQ(0u, differ);
    ASSERT(px(200, 175) != px(20, 400)); // (the menus are there)
    ASSERT_EQ(2u, depths_with);          // (the menus' writes park the depth: one a frame)
    ASSERT_EQ((uint32_t)(2 * W * H * 4 / 1024), park_with);
    ASSERT_EQ(0u, depths_without);
    ASSERT_EQ((uint32_t)(W * H * 4 / 1024), park_without); // (the colour block alone)
    PASS();
}

TEST a_target_with_no_depth_parks_none(void) {
    CHECK_CALL(same_pixels(MENUS, false));
    PASS();
}

TEST a_target_that_clears_depth_parks_it(void) {
    CHECK_CALL(same_pixels(TARGET_CLEARS_DEPTH, true));
    PASS();
}

TEST a_target_that_writes_depth_parks_it(void) {
    CHECK_CALL(same_pixels(TARGET_WRITES_DEPTH, true));
    PASS();
}

SUITE(d3d8_lazydepth_suite) {
    RUN_TEST(a_target_with_no_depth_parks_none);
    RUN_TEST(a_target_that_clears_depth_parks_it);
    RUN_TEST(a_target_that_writes_depth_parks_it);
    RUN_TEST(a_ui_target_with_depth_at_z0_matches_one_without);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_lazydepth_suite);
    GREATEST_MAIN_END();
}
