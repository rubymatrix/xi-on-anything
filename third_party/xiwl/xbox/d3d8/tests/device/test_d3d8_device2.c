// SPDX-License-Identifier: MIT
// xbox/d3d8's device drawn by the host's software GX (wl/gxsoft), its second part: render targets (drawn into,
// sampled, read back), cube maps (as sphere maps) and volumes (by slice), the stencil as depth layers, lighting
// (GX's lights and the processor's), texture-coordinate generation and vertex blending. Small synthetic scenes,
// their pixels probed; guest memory a flat little-endian arena.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"
#include "xbox/d3d8/device/target.h"
#include "xbox/gpu/xbox_tex.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x10000u, TEX2 = BASE + 0x30000u };

static uint8_t *g_arena;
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

static void begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static void present(void) {
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

static uint32_t px(int x, int y) {
    const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static bool near_rgb(uint32_t got, uint32_t want, int tol) {
    int k;

    for (k = 0; k < 3; k++) {
        int a = (int)((got >> (8 * k)) & 0xFFu), b = (int)((want >> (8 * k)) & 0xFFu);

        if (abs(a - b) > tol) {
            return false;
        }
    }
    return true;
}

#define ASSERT_RGB(got, want, tol)                                                                          \
    do {                                                                                                    \
        uint32_t got_ = (got);                                                                              \
        if (!near_rgb(got_, (want), (tol))) {                                                               \
            fprintf(stderr, "line %d: pixel %06X, want %06X\n", __LINE__, (unsigned)got_, (unsigned)(want)); \
            FAIL();                                                                                         \
        }                                                                                                   \
    } while (0)

// ---- vertices ----

enum {
    FVF_RHW = 0x004 | 0x040 | 0x100,              // XYZRHW, DIFFUSE, TEX1 (two numbers): 28 bytes
    FVF_RHW3 = 0x004 | 0x040 | 0x100 | 1u << 16,  // ... its set of three numbers: 32 bytes
};

// a pre-transformed vertex: x, y, z (0..1 of the depth buffer), rhw 1, colour, `n` texture numbers
static uint32_t rhw_vertex(uint32_t va, float x, float y, float z, uint32_t argb, const float *t, unsigned n) {
    unsigned k;

    putf(va, x);
    putf(va + 4, y);
    putf(va + 8, z * 16777215.0f);
    putf(va + 12, 1.0f);
    put32(va + 16, argb);
    for (k = 0; k < n; k++) {
        putf(va + 20 + 4 * k, t[k]);
    }
    return va + 20u + 4u * n;
}

// a quad (x0, y0)-(x1, y1) as a strip, its corners' texture numbers t[0..3][n] (NULL: 0, 0 .. 1, 1)
static void rhw_quad_t(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb,
                       const float (*t)[3], unsigned n) {
    static const float uv[4][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};

    t = t != NULL ? t : uv;
    va = rhw_vertex(va, x0, y0, z, argb, t[0], n);
    va = rhw_vertex(va, x1, y0, z, argb, t[1], n);
    va = rhw_vertex(va, x0, y1, z, argb, t[2], n);
    (void)rhw_vertex(va, x1, y1, z, argb, t[3], n);
}

static void rhw_quad(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb) {
    rhw_quad_t(va, x0, y0, x1, y1, z, argb, NULL, 2);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

// a quad of one texture direction (each corner the same three numbers)
static void rhw_quad_dir(uint32_t va, float x0, float y0, float d0, float d1, float d2) {
    const float t[4][3] = {{d0, d1, d2}, {d0, d1, d2}, {d0, d1, d2}, {d0, d1, d2}};

    rhw_quad_t(va, x0, y0, x0 + 40.0f, y0 + 40.0f, 0.5f, 0xFFFFFFFFu, t, 3);
    wl_d3d8_set_fvf(g_dev, FVF_RHW3);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 32);
}

static const float g_ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

// ---- render targets ----

// a linear A8R8G8B8 surface of w x h (pitch w * 4, a multiple of 64)
static void linear_target(uint32_t va, uint32_t w, uint32_t h, WlD3d8Image *im) {
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x12u << 8 | 1u << 16;
    im->size = (w - 1u) | (h - 1u) << 12 | (w * 4u / 64u - 1u) << 24;
}

TEST a_target_drawn_sampled_and_read_back(void) {
    WlD3d8Image rt, depth;
    const float tex[4][3] = {{0, 0, 0}, {64, 0, 0}, {0, 64, 0}, {64, 64, 0}}; // (a linear texture's texels)
    uint8_t *g;

    begin();
    memset(&depth, 0, sizeof depth);
    depth.data_va = BASE + 0xF0000u;
    linear_target(TEX, 64, 64, &rt);
    // the back buffer drawn first, where the target will be drawn too (the EFB's corner): parked and put back
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF0000FFu, 1.0f, 0);
    rhw_quad(VB, 8, 8, 56, 56, 0.5f, 0xFFFFFF00u);
    // into the target: red, a green square, and a white corner cleared through a viewport
    wl_d3d8_set_render_target(g_dev, &rt, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFFFF0000u, 1.0f, 0);
    rhw_quad(VB + 0x100u, 16, 16, 40, 40, 0.5f, 0xFF00FF00u);
    {
        WlD3d8Viewport vp = {48, 48, 16, 16, 0.0f, 1.0f};

        wl_d3d8_set_viewport(g_dev, &vp);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFFFFFFFFu, 1.0f, 0);
    }
    // back to the back buffer: the target sampled (stage 0 modulates the white diffuse)
    wl_d3d8_set_render_target(g_dev, NULL, &depth);
    wl_d3d8_set_texture(g_dev, 0, &rt);
    rhw_quad_t(VB + 0x200u, 200, 200, 264, 264, 0.5f, 0xFFFFFFFFu, tex, 2);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    present();
    ASSERT_RGB(px(30, 30), 0xFFFF00u, 0);   // the back buffer's own, put back
    ASSERT_RGB(px(100, 100), 0x0000FFu, 0);
    ASSERT_RGB(px(204, 204), 0xFF0000u, 0); // the target's red
    ASSERT_RGB(px(228, 228), 0x00FF00u, 0); // ...its green square
    ASSERT_RGB(px(260, 260), 0xFFFFFFu, 0); // ...the corner its viewport's clear made white
    ASSERT_RGB(px(244, 220), 0xFF0000u, 0);
    // the guest's memory: untouched until read back, then the picture in A8R8G8B8 (bytes B, G, R, A)
    g = g_arena + (TEX - BASE);
    ASSERT_EQ(0u, wl_rd_le32(g + (28u * 64u + 28u) * 4u));
    ASSERT_EQ(WL_OK, wl_d3d8_read_back(g_dev, TEX, 64u * 64u * 4u));
    ASSERT_EQ(0xFF00FF00u, wl_rd_le32(g + (28u * 64u + 28u) * 4u));
    ASSERT_EQ(0xFFFF0000u, wl_rd_le32(g + (2u * 64u + 2u) * 4u));
    ASSERT_EQ(0xFFFFFFFFu, wl_rd_le32(g + (60u * 64u + 60u) * 4u));
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_d3d8_read_back(g_dev, TEX, 16u)); // (nothing newer)
    // the guest writes the texture itself: its bytes are drawn again
    memset(g, 0x80, 64u * 64u * 4u);
    wl_d3d8_invalidate(g_dev, TEX, 64u * 64u * 4u);
    wl_d3d8_set_texture(g_dev, 0, &rt);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    present();
    ASSERT_RGB(px(228, 228), 0x808080u, 0);
    end();
    PASS();
}

TEST a_swizzled_r5g6b5_target_read_back(void) {
    WlD3d8Image rt;
    uint16_t lin[32 * 32];

    begin();
    memset(&rt, 0, sizeof rt);
    rt.key = 0x7000u;
    rt.data_va = TEX;
    rt.format = 0x2u << 4 | 0x05u << 8 | 1u << 16 | 5u << 20 | 5u << 24; // swizzled R5G6B5, 32 x 32
    wl_d3d8_set_render_target(g_dev, &rt, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF0000FFu, 1.0f, 0);
    rhw_quad(VB, 0, 0, 16, 32, 0.5f, 0xFFFF0000u);
    wl_d3d8_set_render_target(g_dev, NULL, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u, 1.0f, 0);
    present();
    ASSERT_EQ(WL_OK, wl_d3d8_read_back(g_dev, TEX, 32u * 32u * 2u));
    ASSERT(wl_xbox_unswizzle(g_arena + (TEX - BASE), sizeof lin, 32, 32, 2, lin, sizeof lin) == sizeof lin);
    ASSERT_EQ(0xF800u, (unsigned)wl_rd_le16((const uint8_t *)&lin[5 * 32 + 3]));
    ASSERT_EQ(0x001Fu, (unsigned)wl_rd_le16((const uint8_t *)&lin[20 * 32 + 28]));
    end();
    PASS();
}

// game-burnout3f: twelve targets drawn in one frame (Burnout 3's race: a cube map's six faces, its scene and a chain
// of blurs), then the first and the last sampled: sixteen slots keep every picture (targets16). With the switch
// d3d8targets16old (eight slots) the ninth took the first one's slot: its texture the guest's memory again (zeros).
static void twelve_targets_sampled(WlD3d8Image *rt) {
    const float tex[4][3] = {{0, 0, 0}, {16, 0, 0}, {0, 16, 0}, {16, 16, 0}};
    unsigned i;

    for (i = 0; i < 12u; i++) {
        linear_target(TEX + 0x400u * i, 16, 16, &rt[i]);
        wl_d3d8_set_render_target(g_dev, &rt[i], NULL);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u | (i + 1u) * 0x10u << 16 | 0x40u, 1.0f, 0);
    }
    wl_d3d8_set_render_target(g_dev, NULL, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF0000FFu, 1.0f, 0);
    wl_d3d8_set_texture(g_dev, 0, &rt[0]);
    rhw_quad_t(VB, 100, 100, 132, 132, 0.5f, 0xFFFFFFFFu, tex, 2);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    wl_d3d8_set_texture(g_dev, 0, &rt[11]);
    rhw_quad_t(VB + 0x100u, 200, 100, 232, 132, 0.5f, 0xFFFFFFFFu, tex, 2);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x100u, 28);
    present();
}

TEST twelve_targets_in_a_frame_keep_their_pictures(void) {
    WlD3d8Image rt[12];

    begin();
    twelve_targets_sampled(rt);
    ASSERT_RGB(px(116, 116), 0x100040u, 0); // the first target's picture
    ASSERT_RGB(px(216, 116), 0xC00040u, 0); // the twelfth's
    ASSERT_RGB(px(50, 50), 0x0000FFu, 0);
    end();
    // the switch: eight slots, the first target's slot taken by the ninth
    wl_d3d8_set_targets16_old(true);
    begin();
    twelve_targets_sampled(rt);
    ASSERT_RGB(px(116, 116), 0x000000u, 0); // (the guest's memory: zeros)
    ASSERT_RGB(px(216, 116), 0xC00040u, 0);
    end();
    wl_d3d8_set_targets16_old(false);
    PASS();
}

// game-burnout3f (targetreload): a target drawn red, a smaller one drawn green over its corner of the EFB, then the
// first drawn into again (a blue square, no clear) and sampled: its corner red still (drawn back from its memory), not
// the smaller one's green. With the switch d3d8targetreloadold the green is what it keeps.
static void target_taken_again(void) {
    const float tex[4][3] = {{0, 0, 0}, {64, 0, 0}, {0, 64, 0}, {64, 64, 0}};
    WlD3d8Image a, b;

    linear_target(TEX, 64, 64, &a);
    linear_target(TEX2, 32, 32, &b);
    wl_d3d8_set_render_target(g_dev, &a, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFFFF0000u, 1.0f, 0);
    wl_d3d8_set_render_target(g_dev, &b, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF00FF00u, 1.0f, 0);
    wl_d3d8_set_render_target(g_dev, &a, NULL);
    rhw_quad(VB, 48, 48, 56, 56, 0.5f, 0xFF0000FFu);
    wl_d3d8_set_render_target(g_dev, NULL, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_texture(g_dev, 0, &a);
    rhw_quad_t(VB + 0x100u, 100, 100, 164, 164, 0.5f, 0xFFFFFFFFu, tex, 2);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x100u, 28);
    present();
}

TEST a_target_taken_again_keeps_its_picture(void) {
    begin();
    target_taken_again();
    ASSERT_RGB(px(108, 108), 0xFF0000u, 0); // its corner: its own red, drawn back
    ASSERT_RGB(px(140, 108), 0xFF0000u, 0);
    ASSERT_RGB(px(152, 152), 0x0000FFu, 0); // the square drawn after
    end();
    wl_d3d8_set_targetreload_old(true);
    begin();
    target_taken_again();
    ASSERT_RGB(px(108, 108), 0x00FF00u, 0); // (the smaller target's green, as before)
    ASSERT_RGB(px(152, 152), 0x0000FFu, 0);
    end();
    wl_d3d8_set_targetreload_old(false);
    PASS();
}

// ---- cube maps and volumes ----

static const uint32_t g_face[6] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u, 0xFF00FFFFu, 0xFFFF00FFu};

// a swizzled A8R8G8B8 cube map of 8 x 8 faces, each one colour
static void cube_texture(uint32_t va, WlD3d8Image *im) {
    uint32_t f, i;

    for (f = 0; f < 6; f++) {
        for (i = 0; i < 64; i++) {
            put32(va + f * 256u + i * 4u, g_face[f]);
        }
    }
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 4u | 0x2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24;
}

TEST a_cube_map_by_direction(void) {
    WlD3d8Image im;
    static const float dirs[5][3] = {{1, 0, 0}, {-1, 0.1f, 0.2f}, {0, 1, 0}, {0.1f, -1, 0}, {0.1f, 0.2f, 1}};
    static const unsigned faces[5] = {0, 1, 2, 3, 4};
    unsigned k;
    uint32_t def[60];

    begin();
    cube_texture(TEX, &im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    for (k = 0; k < 5; k++) {
        rhw_quad_dir(VB + k * 0x100u, 50.0f + 60.0f * (float)k, 50, dirs[k][0], dirs[k][1], dirs[k][2]);
    }
    // the same through a pixel shader whose stage 0 is CUBEMAP: r0 = t0 (xi trim: not taken, counted unsupported; the
    // texture stages' defaults, the texture times the white diffuse, draw the same)
    memset(def, 0, sizeof def);
    def[34] = 0x08200000u;           // PSRGBINPUTS0: A t0, B one (the zero register inverted, 0x20)
    def[0] = 0x18300000u;            // PSALPHAINPUTS0: A t0.a, B one's alpha
    def[26] = def[45] = 0x000000C0u; // AB to r0
    def[53] = 1u;                    // one combiner
    def[54] = 3u;                    // PSTEXTUREMODES: stage 0 CUBEMAP
    wl_d3d8_set_pixel_shader(g_dev, def, 60);
    for (k = 0; k < 5; k++) {
        rhw_quad_dir(VB + 0x800u + k * 0x100u, 50.0f + 60.0f * (float)k, 150, dirs[k][0], dirs[k][1], dirs[k][2]);
    }
    present();
    for (k = 0; k < 5; k++) {
        ASSERT_RGB(px(70 + 60 * (int)k, 70), g_face[faces[k]] & 0xFFFFFFu, 0);
        ASSERT_RGB(px(70 + 60 * (int)k, 170), g_face[faces[k]] & 0xFFFFFFu, 0);
    }
    end();
    PASS();
}

// texel (x, y, z) of a w x h x d volume at its 3D Morton index (x, y, z interleaved while each has bits)
static uint32_t morton3(uint32_t x, uint32_t y, uint32_t z, uint32_t w, uint32_t h, uint32_t d) {
    uint32_t i = 0, bit = 0, sx = 1, sy = 1, sz = 1;

    while (sx < w || sy < h || sz < d) {
        if (sx < w) {
            i |= (x & 1u) << bit++;
            x >>= 1;
            sx <<= 1;
        }
        if (sy < h) {
            i |= (y & 1u) << bit++;
            y >>= 1;
            sy <<= 1;
        }
        if (sz < d) {
            i |= (z & 1u) << bit++;
            z >>= 1;
            sz <<= 1;
        }
    }
    return i;
}

TEST a_volume_by_slice(void) {
    static const uint32_t slice[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
    WlD3d8Image im;
    uint32_t x, y, z;

    begin();
    for (z = 0; z < 4; z++) {
        for (y = 0; y < 4; y++) {
            for (x = 0; x < 8; x++) {
                // (each slice its colour, its first column black: the slice's own 2D layout is checked too)
                put32(TEX + morton3(x, y, z, 8, 4, 4) * 4u, x == 0 ? 0xFF000000u : slice[z]);
            }
        }
    }
    memset(&im, 0, sizeof im);
    im.key = 0x9000u;
    im.data_va = TEX;
    im.format = 0x3u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 2u << 24 | 2u << 28; // 8 x 4 x 4
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    for (z = 0; z < 4; z++) {
        rhw_quad_dir(VB + z * 0x100u, 50.0f + 60.0f * (float)z, 50, 0.5f, 0.5f, ((float)z + 0.5f) / 4.0f);
    }
    rhw_quad_dir(VB + 0x400u, 300, 50, 0.01f, 0.5f, 0.6f); // (column 0 of slice 2)
    present();
    for (z = 0; z < 4; z++) {
        ASSERT_RGB(px(70 + 60 * (int)z, 70), slice[z] & 0xFFFFFFu, 0);
    }
    ASSERT_RGB(px(320, 70), 0x000000u, 0);
    end();
    PASS();
}

// ---- the stencil ----

enum { CMP_EQUAL = 0x202, CMP_NOTEQUAL = 0x205, CMP_ALWAYS = 0x207, CMP_NEVER = 0x200, OP_REPLACE = 0x1e01 };

TEST the_stencil_as_a_depth_layer(void) {
    begin();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF3u, 0xFF000000u, 1.0f, 0);
    // a weapon that marks bit 0, far away
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_ALWAYS);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, OP_REPLACE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 1);
    rhw_quad(VB, 100, 100, 200, 200, 0.9f, 0xFFFF0000u);
    // the world, nearer, kept off the marked pixels (EQUAL 0)
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_EQUAL);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0x1e00);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0);
    rhw_quad(VB + 0x100u, 150, 150, 250, 250, 0.1f, 0xFF00FF00u);
    // without the stencil the world's depth test still keeps off the layer (every draw behind it)
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 0);
    rhw_quad(VB + 0x200u, 90, 90, 110, 110, 0.05f, 0xFF808080u);
    // a test of the bit set with no depth test: only on the marked pixels
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_NOTEQUAL);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    rhw_quad(VB + 0x300u, 180, 60, 260, 120, 0.5f, 0xFF0000FFu);
    // ...and of the bit clear with none: everywhere else
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_EQUAL);
    rhw_quad(VB + 0x400u, 180, 180, 260, 215, 0.5f, 0xFFFFFF00u);
    // a test that fails everywhere draws nothing
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_NEVER);
    rhw_quad(VB + 0x500u, 0, 0, 640, 480, 0.5f, 0xFFFFFFFFu);
    present();
    ASSERT_RGB(px(175, 175), 0xFF0000u, 0); // the world did not draw over the weapon
    ASSERT_RGB(px(225, 225), 0x00FF00u, 0);
    ASSERT_RGB(px(105, 105), 0xFF0000u, 0); // nor did a draw without the stencil
    ASSERT_RGB(px(95, 95), 0x808080u, 0);
    ASSERT_RGB(px(190, 110), 0x0000FFu, 0); // bit set: on the weapon
    ASSERT_RGB(px(230, 110), 0x000000u, 0); // ...not beside it
    ASSERT_RGB(px(190, 210), 0xFFFF00u, 0); // bit clear: over the world
    ASSERT_RGB(px(190, 195), 0xFF0000u, 0);
    ASSERT_RGB(px(300, 300), 0x000000u, 0);
    end();
    PASS();
}

// game-doa3c: a mark of several bits (an identity of what drew the pixel: DOA3's stage 0xFE, its fighters 0) is no
// depth layer: the depth test orders the draws as without the stencil
TEST a_mark_of_several_bits_is_no_layer(void) {
    begin();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF3u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_ALWAYS);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, OP_REPLACE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0xFE);
    rhw_quad(VB, 100, 100, 200, 200, 0.9f, 0xFFFF0000u); // the stage, far
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0);
    rhw_quad(VB + 0x100u, 150, 150, 250, 250, 0.1f, 0xFF00FF00u); // a fighter, nearer
    present();
    ASSERT_RGB(px(175, 175), 0x00FF00u, 0); // the fighter in front of the stage
    ASSERT_RGB(px(125, 125), 0xFF0000u, 0);
    end();
    PASS();
}

// game-doa3d: a shadow volume's count (DOA3's per bone: LEQUAL 1 of mask 3, INVERT, colour off; then the volume
// again EQUAL 1 of mask 3, ZERO, with colour) is not kept, so its test is not drawn: no shadow, not the volume's hull
// darkened; a test that reads other bits too (DOA3's health bars, EQUAL 0 of mask 0xFF) still drawn as if it passed
TEST a_stencil_counts_test_is_not_drawn(void) {
    begin();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF3u, 0xFF000000u, 1.0f, 0);
    rhw_quad(VB, 0, 0, 640, 480, 0.9f, 0xFF808080u); // the floor
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, 0x203u); // LEQUAL
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILMASK, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILWRITEMASK, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0x150au); // INVERT
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0);
    rhw_quad(VB + 0x100u, 100, 100, 200, 200, 0.5f, 0xFF000000u); // the volume's faces
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0x01010101u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_EQUAL);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0); // ZERO
    rhw_quad(VB + 0x200u, 100, 100, 200, 200, 0.5f, 0xFF000000u); // its darkening
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILMASK, 0xFF);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0x1e00);
    rhw_quad(VB + 0x300u, 300, 100, 400, 200, 0.5f, 0xFF00FF00u); // a health bar
    present();
    ASSERT_RGB(px(150, 150), 0x808080u, 0); // no dark block
    ASSERT_RGB(px(350, 150), 0x00FF00u, 0);
    end();
    PASS();
}

// game-ngb3: a count tested with the depth layer's bit (NGB: the world marked 0 and its characters 0xFE of mask 3,
// the layer's bit 1; the volumes counted by INVERT in bit 0; the darkening EQUAL 1 of mask 3) reads the count as 0:
// not drawn, where the layer's test drew the hull black over the world
TEST a_count_tested_with_the_layers_bit_is_read_as_zero(void) {
    begin();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF3u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_ALWAYS);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, OP_REPLACE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILMASK, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILWRITEMASK, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0);
    rhw_quad(VB, 0, 0, 640, 480, 0.9f, 0xFF808080u); // the world
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0xFE);
    rhw_quad(VB + 0x100u, 300, 300, 400, 400, 0.5f, 0xFF00FF00u); // a character
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILWRITEMASK, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0x150au); // INVERT
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0);
    rhw_quad(VB + 0x200u, 100, 100, 200, 200, 0.5f, 0xFF000000u); // the volume's faces
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0x01010101u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_EQUAL);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILWRITEMASK, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, 0); // ZERO
    rhw_quad(VB + 0x300u, 50, 50, 250, 250, 0.5f, 0xFF000000u); // its darkening (a hull larger than the volume)
    present();
    ASSERT_RGB(px(75, 75), 0x808080u, 0); // no dark block
    ASSERT_RGB(px(350, 350), 0x00FF00u, 0);
    end();
    PASS();
}

// game-ngb4: a mark of one bit that a later draw writes clear (NGB: parts of its world 0xFE of mask 3, the bit 1, its
// characters 0 of mask 3, ALWAYS and REPLACE) is no layer: from the clear on the depth test orders the draws, so the
// character stands in front of the ground the frame after (the first frame's marks were drawn nearest)
TEST a_mark_a_later_draw_clears_is_no_layer(void) {
    begin();
    int f;
    for (f = 0; f < 2; f++) {
        wl_d3d8_clear(g_dev, 0, NULL, 0xF3u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILFUNC, CMP_ALWAYS);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILPASS, OP_REPLACE);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILMASK, 3);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILWRITEMASK, 3);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0xFE);
        rhw_quad(VB, 100, 100, 200, 200, 0.9f, 0xFFFF0000u); // the ground, far, marked
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILREF, 0);
        rhw_quad(VB + 0x100u, 150, 150, 250, 250, 0.1f, 0xFF00FF00u); // the character, nearer, the bit cleared
        present();
    }
    ASSERT_RGB(px(175, 175), 0x00FF00u, 0); // the character in front of the ground
    ASSERT_RGB(px(125, 125), 0xFF0000u, 0);
    end();
    PASS();
}

// ---- lighting ----

// a quad at z 0.5 facing the camera, (x, y) in -0.5..0.5, XYZ | NORMAL: through the transform unit, an
// orthographic projection over the back buffer (160..480, 120..360 on the screen)
static void lit_quad(uint32_t va, const float n[3]) {
    static const float xy[4][2] = {{-0.5f, 0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, -0.5f}};
    unsigned k;

    for (k = 0; k < 4; k++) {
        putf(va + 24u * k, xy[k][0]);
        putf(va + 24u * k + 4u, xy[k][1]);
        putf(va + 24u * k + 8u, 0.5f);
        putf(va + 24u * k + 12u, n[0]);
        putf(va + 24u * k + 16u, n[1]);
        putf(va + 24u * k + 20u, n[2]);
    }
    wl_d3d8_set_fvf(g_dev, 0x002 | 0x010);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 24);
}

static void lit_scene(void) {
    WlD3d8Material mat;

    wl_d3d8_set_transform(g_dev, 0, g_ident);
    wl_d3d8_set_transform(g_dev, 1, g_ident);
    wl_d3d8_set_transform(g_dev, 6, g_ident);
    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 1.0f, mat.diffuse[1] = 0.5f, mat.diffuse[2] = 0.25f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.2f;
    mat.specular[1] = 1.0f;
    mat.power = 1.0f;
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF404040u); // (0.25: ambient 0.05)
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
}

static void light(uint32_t i, uint32_t type, float dx, float dy, float dz) {
    WlD3d8Light l;

    memset(&l, 0, sizeof l);
    l.type = type;
    l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = 1.0f;
    l.specular[0] = l.specular[1] = l.specular[2] = 1.0f;
    l.direction[0] = dx, l.direction[1] = dy, l.direction[2] = dz;
    l.position[2] = -1000.0f;
    l.range = 5000.0f;
    l.attenuation0 = 1.0f;
    l.theta = 0.1f;
    l.phi = 0.2f;
    l.falloff = 1.0f;
    wl_d3d8_set_light(g_dev, i, &l);
    wl_d3d8_light_enable(g_dev, i, 1);
}

TEST directional_point_spot_and_specular_light(void) {
    static const float facing[3] = {0, 0, -1};
    WlD3d8Light l;

    begin();
    lit_scene();
    // directional, straight on (GX's lights): 0.05 + (1, 0.5, 0.25)
    light(0, 3, 0, 0, 1);
    lit_quad(VB, facing);
    ASSERT_EQ(1u, (unsigned)wl_host_gx_direct()->layout.lit); // (GX's lit channel)
    present();
    ASSERT_RGB(px(320, 240), 0xFF8C4Du, 2);
    ASSERT_RGB(px(100, 100), 0x000000u, 0);
    // at an angle: N.L 0.8
    lit_scene();
    light(0, 3, 0, -0.6f, 0.8f);
    lit_quad(VB, facing);
    present();
    ASSERT_RGB(px(320, 240), 0xD97340u, 2);
    // two lights, one from behind (clamped to 0): the first's alone
    lit_scene();
    light(1, 3, 0, 0, -1);
    lit_quad(VB, facing);
    ASSERT_EQ(1u, (unsigned)wl_host_gx_direct()->layout.lit);
    ASSERT_EQ(1u, (unsigned)wl_host_gx_direct()->lighting.extra[0]); // (the second light an extra of COLOR0's)
    present();
    ASSERT_RGB(px(320, 240), 0xD97340u, 2);
    wl_d3d8_light_enable(g_dev, 1, 0);
    // a point light far in front, its constant attenuation 2 (the processor's): half the diffuse
    lit_scene();
    light(0, 1, 0, 0, 1);
    memset(&l, 0, sizeof l);
    l.type = 1;
    l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = 1.0f;
    l.position[2] = -1000.0f;
    l.range = 5000.0f;
    l.attenuation0 = 2.0f;
    wl_d3d8_set_light(g_dev, 0, &l);
    lit_quad(VB, facing);
    ASSERT_EQ(0u, (unsigned)wl_host_gx_direct()->layout.lit); // (the processor's)
    present();
    ASSERT_RGB(px(320, 240), 0x8C4D2Du, 2);
    // ...out of its range: the ambient alone
    l.range = 10.0f;
    wl_d3d8_set_light(g_dev, 0, &l);
    lit_scene();
    lit_quad(VB, facing);
    present();
    ASSERT_RGB(px(320, 240), 0x0D0D0Du, 2);
    // a spot whose cone holds the quad, then one pointed away
    lit_scene();
    light(0, 2, 0, 0, 1);
    lit_quad(VB, facing);
    present();
    ASSERT_RGB(px(320, 240), 0xFF8C4Du, 2);
    lit_scene();
    light(0, 2, 1, 0, 0);
    lit_quad(VB, facing);
    present();
    ASSERT_RGB(px(320, 240), 0x0D0D0Du, 2);
    // specular (the processor's): the directional light straight on, the material's specular green
    lit_scene();
    light(0, 3, 0, 0, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SPECULARENABLE, 1);
    lit_quad(VB, facing);
    present();
    ASSERT_RGB(px(320, 240), 0xFFFF4Du, 2);
    end();
    PASS();
}

// ---- texture-coordinate generation ----

// a swizzled 2 x 2 A8R8G8B8: (0, 0) red, (1, 0) green, (0, 1) blue, (1, 1) white
static void quad_texture(uint32_t va, WlD3d8Image *im) {
    put32(va, 0xFFFF0000u);
    put32(va + 4, 0xFF00FF00u);
    put32(va + 8, 0xFF0000FFu);
    put32(va + 12, 0xFFFFFFFFu);
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

TEST generated_texture_coordinates(void) {
    WlD3d8Image im, cube;
    float tt[16];
    const float n1[3] = {0.25f, 0.25f, -0.9354143f}, n2[3] = {0.75f, 0.25f, -0.6123724f};
    const float nx[3] = {0.7071068f, 0, -0.7071068f}, ny[3] = {0, 0.7071068f, -0.7071068f};

    begin();
    lit_scene();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    quad_texture(TEX, &im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    // the camera-space normal as (s, t)
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXCOORDINDEX, 0x10000u);
    lit_quad(VB, n1);
    present();
    ASSERT_RGB(px(320, 240), 0xFF0000u, 0);
    lit_scene();
    lit_quad(VB, n2);
    present();
    ASSERT_RGB(px(320, 240), 0x00FF00u, 0);
    // the camera-space position through a texture transform: (x + 1/2, y + 1/2)
    lit_scene();
    memcpy(tt, g_ident, sizeof tt);
    tt[12] = 0.5f;
    tt[13] = 0.5f;
    wl_d3d8_set_transform(g_dev, 2, tt);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXCOORDINDEX, 0x20000u);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 2);
    lit_quad(VB, n1);
    present();
    ASSERT_RGB(px(200, 150), 0x0000FFu, 0); // top left: y 1/2 and over, t 1
    ASSERT_RGB(px(440, 150), 0xFFFFFFu, 0);
    ASSERT_RGB(px(200, 330), 0xFF0000u, 0);
    ASSERT_RGB(px(440, 330), 0x00FF00u, 0);
    // the reflection vector into a cube map: N at 45 degrees to the eye's -z reflects along x, then y
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 0);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXCOORDINDEX, 0x30000u);
    cube_texture(TEX2, &cube);
    wl_d3d8_set_texture(g_dev, 0, &cube);
    lit_scene();
    lit_quad(VB, nx);
    present();
    ASSERT_RGB(px(320, 240), g_face[0] & 0xFFFFFFu, 0);
    lit_scene();
    lit_quad(VB, ny);
    present();
    ASSERT_RGB(px(320, 240), g_face[2] & 0xFFFFFFu, 0);
    end();
    PASS();
}

// ---- vertex blending ----

TEST vertex_blending_by_weights(void) {
    float w0[16], w1[16];
    static const float weights[3] = {1.0f, 0.0f, 0.5f};
    unsigned k, v;

    begin();
    lit_scene();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    memcpy(w0, g_ident, sizeof w0);
    memcpy(w1, g_ident, sizeof w1);
    w0[12] = -0.5f; // WORLD: half the screen to the left
    w1[12] = 0.5f;  // WORLD1: to the right
    wl_d3d8_set_transform(g_dev, 6, w0);
    wl_d3d8_set_transform(g_dev, 7, w1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_VERTEXBLEND, 1); // one weight, two matrices
    // XYZB1 | DIFFUSE: x, y, z, weight, colour (20 bytes); a small quad at the origin, three weights
    for (k = 0; k < 3; k++) {
        static const float xy[4][2] = {{-0.05f, 0.05f}, {0.05f, 0.05f}, {-0.05f, -0.05f}, {0.05f, -0.05f}};
        uint32_t va = VB + k * 0x100u;

        for (v = 0; v < 4; v++) {
            putf(va + 20u * v, xy[v][0]);
            putf(va + 20u * v + 4u, xy[v][1] + 0.5f * (float)k - 0.5f);
            putf(va + 20u * v + 8u, 0.5f);
            putf(va + 20u * v + 12u, weights[k]);
            put32(va + 20u * v + 16u, 0xFF00FF00u);
        }
        wl_d3d8_set_fvf(g_dev, 0x006 | 0x040);
        wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 20);
    }
    present();
    // weight 1: WORLD (x -0.5: column 160), on row 360 (y -0.5); weight 0: WORLD1 (480), row 240; 1/2: between
    ASSERT_RGB(px(160, 360), 0x00FF00u, 0);
    ASSERT_RGB(px(480, 360), 0x000000u, 0);
    ASSERT_RGB(px(480, 240), 0x00FF00u, 0);
    ASSERT_RGB(px(160, 240), 0x000000u, 0);
    ASSERT_RGB(px(320, 120), 0x00FF00u, 0);
    end();
    PASS();
}

SUITE(d3d8_device2) {
    RUN_TEST(a_target_drawn_sampled_and_read_back);
    RUN_TEST(a_swizzled_r5g6b5_target_read_back);
    RUN_TEST(a_cube_map_by_direction);
    RUN_TEST(a_volume_by_slice);
    RUN_TEST(the_stencil_as_a_depth_layer);
    RUN_TEST(a_mark_of_several_bits_is_no_layer); // (game-doa3c)
    RUN_TEST(a_stencil_counts_test_is_not_drawn); // (game-doa3d)
    RUN_TEST(a_count_tested_with_the_layers_bit_is_read_as_zero); // (game-ngb3)
    RUN_TEST(a_mark_a_later_draw_clears_is_no_layer);              // (game-ngb4)
    RUN_TEST(directional_point_spot_and_specular_light);
    RUN_TEST(generated_texture_coordinates);
    RUN_TEST(vertex_blending_by_weights);
    RUN_TEST(twelve_targets_in_a_frame_keep_their_pictures); // (game-burnout3f)
    RUN_TEST(a_target_taken_again_keeps_its_picture); // (game-burnout3f)
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_device2);
    GREATEST_MAIN_END();
}
