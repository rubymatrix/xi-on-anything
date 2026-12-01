// SPDX-License-Identifier: MIT
// xi targets P2 (2026-11-23, docs/wii.md "Render targets: the UI straight into the back buffer"): FFXI's frame, as
// f_100118a0 draws it, against the same frame with its menus drawn straight into the back buffer (what the front end's
// FFXI_UI_DIRECT gives the device). The old frame: the world drawn into its target (with depth); the world stretched
// onto the back buffer (point-sampled, Z off); the menus' 640x480 target with the same stretch at alpha 0, then the
// menus' quads (SRCALPHA/INVSRCALPHA, SRCALPHA/ONE, opaque with an alpha test) at z = 0, LESSEQUAL, writing depth; then
// the composite: the menus' target over the back buffer, alpha test GREATER 0, no blend, Z off. The new frame: the
// same menus' quads straight onto the back buffer after the stretch, bound with no depth. With point sampling and the
// menus' alphas above the EFB's 6-bit floor the two must give the same picture, byte for byte, and the new one holds
// only the world's target in the arena (no park, no menus' target). A menus' alpha of 0x08 shows the one difference
// the front end accepts: the old frame's composite dropped that pixel (its blended alpha 0 in six bits), the new one
// shows it, as a PC does.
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

enum { BASE = 0x10000u, ARENA = 0x400000u, GPU = 8u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, WORLD = BASE + 0x40000u, WORLD_W = 256, WORLD_H = 256, MENUS = BASE + 0x100000u,
       DEPTH = BASE + 0x300000u };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static WlD3d8Device *g_dev;
static uint32_t g_vb;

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

static void begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    WlGxTargetStats ignored;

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
    cfg.back_format = 0x12u; // A8R8G8B8: the EFB with alpha (RGBA6), as runtime/portable/gfx_gx.c makes it
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203); // LESSEQUAL
    wl_gx_target_stats(&ignored, true);
    g_vb = VB;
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

// a quad from (x0, y0) to (x1, y1) at depth z, its texture coordinates (texels of a linear texture) u0..u1, v0..v1
static void quad_uv(float x0, float y0, float x1, float y1, float z, uint32_t argb, float u0, float v0, float u1,
                    float v1) {
    uint32_t va = g_vb, v = rhw_vertex(va, x0, y0, z, argb, u0, v0);

    v = rhw_vertex(v, x1, y0, z, argb, u1, v0);
    v = rhw_vertex(v, x0, y1, z, argb, u0, v1);
    (void)rhw_vertex(v, x1, y1, z, argb, u1, v1);
    g_vb += 0x80u;
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

static void quad(float x0, float y0, float x1, float y1, float z, uint32_t argb) {
    quad_uv(x0, y0, x1, y1, z, argb, 0, 0, 0, 0);
}

static void tss(uint32_t s, uint32_t k, uint32_t v) {
    wl_d3d8_set_texture_stage_state(g_dev, s, k, v);
}

static void rs(uint32_t k, uint32_t v) {
    wl_d3d8_set_render_state(g_dev, k, v);
}

// stage 0: colour and alpha each from the texture (2) or the diffuse (0), point-sampled
static void stage0(uint32_t colour_arg, uint32_t alpha_arg) {
    tss(0, WL_D3D8_TSS_COLOROP, 2); // SELECTARG1
    tss(0, WL_D3D8_TSS_COLORARG1, colour_arg);
    tss(0, WL_D3D8_TSS_ALPHAOP, 2);
    tss(0, WL_D3D8_TSS_ALPHAARG1, alpha_arg);
    tss(0, WL_D3D8_TSS_MINFILTER, 1); // POINT
    tss(0, WL_D3D8_TSS_MAGFILTER, 1);
    tss(1, WL_D3D8_TSS_COLOROP, 1); // DISABLE
    tss(1, WL_D3D8_TSS_ALPHAOP, 1);
}

static void blend(bool on, uint32_t src, uint32_t dst) {
    rs(WL_D3D8_RS_ALPHABLENDENABLE, on);
    rs(WL_D3D8_RS_SRCBLEND, src);
    rs(WL_D3D8_RS_DESTBLEND, dst);
}

static void alpha_test(bool on, uint32_t func, uint32_t ref) {
    rs(WL_D3D8_RS_ALPHATESTENABLE, on);
    rs(WL_D3D8_RS_ALPHAFUNC, func);
    rs(WL_D3D8_RS_ALPHAREF, ref);
}

enum { SRCALPHA = 0x302, INVSRCALPHA = 0x303, ONE = 1, GREATER = 0x204, ALWAYS = 0x207 };

static void image(WlD3d8Image *im, uint32_t va, uint32_t w, uint32_t h) {
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x12u << 8 | 1u << 16; // LIN_A8R8G8B8
    im->size = (w - 1u) | (h - 1u) << 12 | (w * 4u / 64u - 1u) << 24;
}

// the menus' quads, drawn wherever the target is: translucent (SRCALPHA/INVSRCALPHA), added (SRCALPHA/ONE), opaque
// with an alpha test GREATER 0x60 (one of them under it: not drawn), at z = 0 with the depth test (LESSEQUAL) and writes
// on, as FFXI's are; `faint`: one more at alpha 0x08 over the world's clear colour
static void menus(bool faint) {
    wl_d3d8_set_texture(g_dev, 0, NULL);
    stage0(0, 0); // (the diffuse's colour and alpha)
    rs(WL_D3D8_RS_ZENABLE, 1);
    rs(WL_D3D8_RS_ZWRITEENABLE, 1);
    blend(true, SRCALPHA, INVSRCALPHA);
    alpha_test(true, GREATER, 0);
    quad(100, 100, 300, 200, 0.0f, 0x80FF8000u);
    quad(150, 20, 600, 60, 0.0f, 0x40FFFFFFu);
    blend(true, SRCALPHA, ONE);
    quad(250, 150, 450, 300, 0.0f, 0x6000FF40u);
    blend(false, 0, 0);
    alpha_test(true, GREATER, 0x60);
    quad(50, 300, 200, 400, 0.0f, 0xC00000FFu);
    quad(400, 350, 500, 450, 0.0f, 0x40FFFFFFu); // (under the reference: not drawn)
    if (faint) {
        blend(true, SRCALPHA, INVSRCALPHA);
        alpha_test(true, GREATER, 0);
        quad(560, 400, 620, 460, 0.0f, 0x08FFFFFFu);
    }
    blend(false, 0, 0);
    alpha_test(false, ALWAYS, 0);
}

typedef struct {
    uint32_t target_kb, park_kb, parks, depths, resolves;
} Census;

// Two frames of FFXI's; direct: the menus straight onto the back buffer
static void frames(bool direct, bool faint, uint8_t *frame, Census *out) {
    WlD3d8Image world, menus_rt, depth;
    WlD3d8TexCensus c;
    WlGxTargetStats st;
    int f;

    memset(&depth, 0, sizeof depth);
    depth.data_va = DEPTH;
    image(&world, WORLD, WORLD_W, WORLD_H);
    image(&menus_rt, MENUS, W, H);
    for (f = 0; f < 2; f++) {
        g_vb = VB;
        // the world, into its target with depth (an alpha that varies: the stretch carries it)
        wl_d3d8_set_render_target(g_dev, &world, &depth);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        stage0(0, 0);
        blend(false, 0, 0);
        alpha_test(false, ALWAYS, 0);
        rs(WL_D3D8_RS_ZENABLE, 1);
        rs(WL_D3D8_RS_ZWRITEENABLE, 1);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF203040u, 1.0f, 0);
        quad(0, 0, 128, 256, 0.5f, 0xFFC02020u);
        quad(64, 64, 192, 192, 0.3f, 0x8020C040u);
        quad(100, 20, 240, 120, 0.7f, 0xFF2020E0u); // (behind the green where they meet)
        // the back buffer: the world stretched over it, point-sampled, Z off
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, &world);
        stage0(2, 2);
        rs(WL_D3D8_RS_ZENABLE, 0);
        quad_uv(0, 0, W, H, 0.0f, 0xFF808080u, 0, 0, WORLD_W, WORLD_H);
        if (direct) {
            // (FFXI_UI_DIRECT: the menus' surface bound as the back buffer, with no depth)
            wl_d3d8_set_render_target(g_dev, NULL, NULL);
            menus(faint);
        } else {
            // the menus' target with its depth: the stretch again at alpha 0, Z off, then the menus
            wl_d3d8_set_render_target(g_dev, &menus_rt, &depth);
            wl_d3d8_set_texture(g_dev, 0, &world);
            stage0(2, 0);
            quad_uv(0, 0, W, H, 0.0f, 0x00808080u, 0, 0, WORLD_W, WORLD_H);
            menus(faint);
            // the composite: alpha test GREATER 0, no blend, Z off; from -0.5, each pixel its texel's centre (the game's
            // starts at 0 with its coordinates 0..1: each pixel samples its texel's corner, and point-sampled here the
            // texel up and to the left, the menus one pixel down and right of where they were drawn; the game's is
            // bilinear, the four texels round the corner averaged, which the menus straight into the back buffer lose)
            wl_d3d8_set_render_target(g_dev, NULL, &depth);
            wl_d3d8_set_texture(g_dev, 0, &menus_rt);
            stage0(2, 2);
            rs(WL_D3D8_RS_ZENABLE, 0);
            alpha_test(true, GREATER, 0);
            quad_uv(-0.5f, -0.5f, W - 0.5f, H - 0.5f, 1.0f, 0xFF808080u, 0, 0, W, H);
            alpha_test(false, ALWAYS, 0);
        }
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_present(g_dev);
    }
    (void)wl_d3d8_read_frame(g_dev, frame, W, H);
    wl_d3d8_texture_census(g_dev, &c);
    wl_gx_target_stats(&st, false);
    out->target_kb = c.owner_kb[WL_D3D8_OWNER_TARGET];
    out->park_kb = c.owner_kb[WL_D3D8_OWNER_PARK];
    out->parks = st.parks;
    out->depths = st.depths;
    out->resolves = st.resolves;
}

static uint8_t g_old[W * H * 4], g_new[W * H * 4];

static uint32_t px(const uint8_t *frame, int x, int y) {
    const uint8_t *p = frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

// the pixels' colours that differ between the two pictures (their alpha is the EFB's: not compared)
static unsigned rgb_differences(int *fx, int *fy) {
    unsigned n = 0;
    int x, y;

    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            if (px(g_old, x, y) != px(g_new, x, y)) {
                if (n++ == 0) {
                    *fx = x, *fy = y;
                }
            }
        }
    }
    return n;
}

static void both(bool faint, Census *old, Census *now) {
    begin();
    frames(false, faint, g_old, old);
    end();
    begin();
    frames(true, faint, g_new, now);
    end();
    fprintf(stderr, "%s: through the target: targets %u KB, park %u KB, %u parks, %u depths, %u resolves; straight: "
            "targets %u KB, park %u KB, %u parks, %u depths, %u resolves\n", faint ? "faint" : "menus",
            (unsigned)old->target_kb, (unsigned)old->park_kb, (unsigned)old->parks, (unsigned)old->depths,
            (unsigned)old->resolves, (unsigned)now->target_kb, (unsigned)now->park_kb, (unsigned)now->parks,
            (unsigned)now->depths, (unsigned)now->resolves);
}

TEST the_menus_straight_into_the_back_buffer_give_the_same_picture(void) {
    Census old, now;
    int fx = -1, fy = -1;
    unsigned n;

    both(false, &old, &now);
    n = rgb_differences(&fx, &fy);
    if (n != 0) {
        int x, y, x0 = W, y0 = H, x1 = -1, y1 = -1;
        for (y = 0; y < H; y++) {
            for (x = 0; x < W; x++) {
                if (px(g_old, x, y) != px(g_new, x, y)) {
                    x0 = x < x0 ? x : x0, x1 = x > x1 ? x : x1, y0 = y < y0 ? y : y0, y1 = y > y1 ? y : y1;
                }
            }
        }
        fprintf(stderr, "%u pixels differ, the first at %d,%d: %06x through the target, %06x straight; within %d,%d-%d,%d\n",
                n, fx, fy, (unsigned)px(g_old, fx, fy), (unsigned)px(g_new, fx, fy), x0, y0, x1, y1);
    }
    ASSERT_EQ(0u, n);
    // the menus are there: the translucent one over the world, the opaque one, not the one under its reference
    ASSERT(px(g_new, 200, 150) != px(g_new, 200, 230));
    ASSERT_EQ(0x0000FFu & 0xFCFCFCu, px(g_new, 100, 350) & 0xFCFCFCu);
    // the old way: the world's and the menus' targets, the park (colour and the depth the menus wrote), a park and
    // two resolves a frame
    ASSERT_EQ((uint32_t)(WORLD_W * WORLD_H * 4 / 1024 + W * H * 4 / 1024), old.target_kb);
    ASSERT_EQ((uint32_t)(2 * W * H * 4 / 1024), old.park_kb);
    ASSERT_EQ(2u, old.parks);
    ASSERT_EQ(2u, old.depths);
    ASSERT_EQ(4u, old.resolves);
    // straight: the world's target alone, no park, the world's resolve alone
    ASSERT_EQ((uint32_t)(WORLD_W * WORLD_H * 4 / 1024), now.target_kb);
    ASSERT_EQ(0u, now.park_kb);
    ASSERT_EQ(0u, now.parks);
    ASSERT_EQ(0u, now.depths);
    ASSERT_EQ(2u, now.resolves);
    PASS();
}

TEST a_faint_menus_pixel_shows_straight_and_not_through_the_target(void) {
    Census old, now;
    int fx = -1, fy = -1;
    unsigned n;

    both(true, &old, &now);
    n = rgb_differences(&fx, &fy);
    fprintf(stderr, "faint: %u pixels differ, the first at %d,%d: %06x through the target, %06x straight\n", n, fx, fy,
            fx >= 0 ? (unsigned)px(g_old, fx, fy) : 0u, fx >= 0 ? (unsigned)px(g_new, fx, fy) : 0u);
    // through the target: the faint quad's pixels are the world's (the composite's alpha test dropped them)
    ASSERT_EQ(px(g_old, 630, 470), px(g_old, 590, 430));
    // straight: they are the faint white over the world, lighter
    ASSERT(px(g_new, 590, 430) != px(g_new, 630, 470));
    ASSERT(((px(g_new, 590, 430) >> 16) & 0xFFu) > ((px(g_new, 630, 470) >> 16) & 0xFFu));
    // and nothing else differs
    ASSERT_EQ(60u * 60u, n);
    ASSERT_EQ(560, fx);
    ASSERT_EQ(400, fy);
    PASS();
}

SUITE(d3d8_uidirect_suite) {
    RUN_TEST(the_menus_straight_into_the_back_buffer_give_the_same_picture);
    RUN_TEST(a_faint_menus_pixel_shows_straight_and_not_through_the_target);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_uidirect_suite);
    GREATEST_MAIN_END();
}
