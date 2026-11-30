// SPDX-License-Identifier: MIT
// xbox/d3d8's device drawn by the host's software GX (wl/gxsoft): small synthetic scenes, their pixels probed.
// Guest memory is a flat little-endian arena; every vertex, index and texel is written into it as a title's
// would be.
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
#include "xbox/gpu/xbox_tex.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, IB = BASE + 0x8000u, TEX = BASE + 0x10000u, PAL = BASE + 0x30000u };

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

static void begin(uint32_t back_format) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.back_format = back_format;
    (void)wl_d3d8_create(&cfg, &g_dev);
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

// a pre-transformed vertex (XYZRHW | DIFFUSE | TEX1): 28 bytes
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

enum { FVF_RHW = 0x004 | 0x040 | 0x100 };

// a quad (x0, y0)-(x1, y1) as a strip at depth z, clockwise on the screen
static void rhw_quad(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb) {
    va = rhw_vertex(va, x0, y0, z, argb, 0, 0);
    va = rhw_vertex(va, x1, y0, z, argb, 1, 0);
    va = rhw_vertex(va, x0, y1, z, argb, 0, 1);
    (void)rhw_vertex(va, x1, y1, z, argb, 1, 1);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
}

TEST clear_fills_the_back_buffer(void) {
    begin(0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF336699u, 1.0f, 0);
    present();
    ASSERT_RGB(px(0, 0), 0x336699u, 0);
    ASSERT_RGB(px(320, 240), 0x336699u, 0);
    ASSERT_RGB(px(639, 479), 0x336699u, 0);
    {
        int32_t r[1][4] = {{100, 100, 200, 150}};
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_clear(g_dev, 1, (const int32_t (*)[4])r, 0xF0u, 0xFFFF0000u, 1.0f, 0);
        present();
        ASSERT_RGB(px(150, 120), 0xFF0000u, 0);
        ASSERT_RGB(px(99, 120), 0x000000u, 0);
        ASSERT_RGB(px(150, 151), 0x000000u, 0);
    }
    {
        WlD3d8Stats st;
        wl_d3d8_stats(g_dev, &st);
        ASSERT_EQ(2u, st.frames);
    }
    end();
    PASS();
}

TEST a_triangle_inside_and_out(void) {
    uint32_t va = VB;

    begin(0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    // clockwise on the screen: drawn with D3D's default CULLMODE CCW
    va = rhw_vertex(va, 100, 100, 0.5f, 0xFF00FF00u, 0, 0);
    va = rhw_vertex(va, 300, 100, 0.5f, 0xFF00FF00u, 0, 0);
    (void)rhw_vertex(va, 100, 300, 0.5f, 0xFF00FF00u, 0, 0);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 5, 3, VB, 28);
    // the same counter-clockwise: culled
    va = VB + 0x400u;
    va = rhw_vertex(va, 400, 100, 0.5f, 0xFFFF0000u, 0, 0);
    va = rhw_vertex(va, 400, 300, 0.5f, 0xFFFF0000u, 0, 0);
    (void)rhw_vertex(va, 600, 100, 0.5f, 0xFFFF0000u, 0, 0);
    wl_d3d8_draw_vertices_up(g_dev, 5, 3, VB + 0x400u, 28);
    present();
    ASSERT_RGB(px(150, 150), 0x00FF00u, 0);
    ASSERT_RGB(px(250, 250), 0x000000u, 0);
    ASSERT_RGB(px(450, 150), 0x000000u, 0);
    // with culling off it is drawn
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_draw_vertices_up(g_dev, 5, 3, VB + 0x400u, 28);
    present();
    ASSERT_RGB(px(450, 150), 0xFF0000u, 0);
    end();
    PASS();
}

TEST depth_orders_and_blending_mixes(void) {
    begin(0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFFFF0000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    rhw_quad(VB, 100, 100, 300, 300, 0.2f, 0xFF0000FFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    rhw_quad(VB + 0x200u, 200, 200, 400, 400, 0.8f, 0xFF00FF00u);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    // blue half over the red clear
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    // (the default ALPHAOP selects the texture's alpha, 1 with none bound: the diffuse's instead)
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 0);
    rhw_quad(VB + 0x400u, 500, 50, 600, 150, 0.5f, 0x800000FFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x400u, 28);
    present();
    ASSERT_RGB(px(250, 250), 0x0000FFu, 0); // the near quad over the far one
    ASSERT_RGB(px(350, 350), 0x00FF00u, 0);
    ASSERT_RGB(px(150, 150), 0x0000FFu, 0);
    ASSERT_RGB(px(550, 100), 0x7F0080u, 2);
    end();
    PASS();
}

// a 4x4 A8R8G8B8 texture, each texel its own colour, swizzled into guest memory
static uint32_t texel_color(uint32_t x, uint32_t y) {
    return 0xFF000000u | (x * 60u) << 16 | (y * 60u) << 8 | (uint32_t)((x + y) * 30u);
}

TEST a_swizzled_texture_and_dxt1(void) {
    uint8_t lin[4 * 4 * 4];
    uint32_t x, y;
    WlD3d8Image im;

    begin(0);
    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            wl_wr_le32(lin + (y * 4 + x) * 4, texel_color(x, y));
        }
    }
    ASSERT(wl_xbox_swizzle(lin, sizeof lin, 4, 4, 4, g_arena + (TEX - BASE), 64) == 64);
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    // 2D, A8R8G8B8 (0x06), one level, 4 x 4 (log2 2 and 2)
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    rhw_quad(VB, 100, 100, 164, 164, 0.5f, 0xFFFFFFFFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);

    // DXT1: one 4x4 block, c0 red, c1 blue, the indices by row 0, 1, 2, 3
    {
        uint32_t d = TEX + 0x1000u;

        g_arena[d - BASE + 0] = 0x00, g_arena[d - BASE + 1] = 0xF8; // c0 0xF800 (red)
        g_arena[d - BASE + 2] = 0x1F, g_arena[d - BASE + 3] = 0x00; // c1 0x001F (blue)
        g_arena[d - BASE + 4] = 0x00, g_arena[d - BASE + 5] = 0x55, g_arena[d - BASE + 6] = 0xAA,
        g_arena[d - BASE + 7] = 0xFF;
        im.key = 0x5100u;
        im.data_va = d;
        im.format = 0x2u << 4 | 0x0Cu << 8 | 1u << 16 | 2u << 20 | 2u << 24;
        wl_d3d8_set_texture(g_dev, 0, &im);
        rhw_quad(VB + 0x200u, 300, 100, 364, 164, 0.5f, 0xFFFFFFFFu);
        wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    }
    present();
    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            ASSERT_RGB(px(100 + 16 * (int)x + 8, 100 + 16 * (int)y + 8), texel_color(x, y) & 0xFFFFFFu, 0);
        }
    }
    ASSERT_RGB(px(308, 108), 0xFF0000u, 0);  // index 0: c0
    ASSERT_RGB(px(308, 124), 0x0000FFu, 0);  // index 1: c1
    // index 2 and 3: GX's CMPR blends 5/8 : 3/8 (the S3TC's 2/3 : 1/3; wl/gxsoft/README.md)
    ASSERT_RGB(px(308, 140), 0x9F005Fu, 2);
    ASSERT_RGB(px(308, 156), 0x5F009Fu, 2);
    // the texels rewritten in place: drawn anew at the next frame's first use
    put32(TEX, 0xFFFFFFFFu);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    present();
    ASSERT_RGB(px(108, 108), 0xFFFFFFu, 0);
    end();
    PASS();
}

// world, view and projection on GX's transform unit: a triangle at z 5 in front of a 90-degree camera
TEST fixed_function_transform(void) {
    float proj[16], ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float zn = 1.0f, zf = 100.0f, q = zf / (zf - zn);
    uint32_t va = VB;
    WlD3d8DrawStats ds;
    int k;

    begin(0);
    memset(proj, 0, sizeof proj);
    proj[0] = 0.75f; // (4:3, 90 degrees across the height)
    proj[5] = 1.0f;
    proj[10] = q;
    proj[11] = 1.0f;
    proj[14] = -q * zn;
    wl_d3d8_set_transform(g_dev, 1, proj);
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 6, ident);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    // XYZ | DIFFUSE: (x, y, z, colour), 16 bytes; a triangle around the centre of the view
    {
        static const float tri[3][3] = {{-1, 1, 5}, {1, 1, 5}, {0, -1, 5}};
        for (k = 0; k < 3; k++) {
            putf(va, tri[k][0]);
            putf(va + 4, tri[k][1]);
            putf(va + 8, tri[k][2]);
            put32(va + 12, 0xFFFFFF00u);
            va += 16;
        }
    }
    wl_d3d8_set_fvf(g_dev, 0x002 | 0x040);
    wl_d3d8_set_stream_source(g_dev, 0, VB, 16);
    wl_d3d8_draw_vertices(g_dev, 5, 0, 3);
    present();
    // y = 1 at z 5 is 1/5 of the half height above the centre: row 240 - 48 = 192; x = +-1 is +-0.15 of 320
    ASSERT_RGB(px(320, 240), 0xFFFF00u, 0);
    ASSERT_RGB(px(320, 200), 0xFFFF00u, 0);
    ASSERT_RGB(px(320, 185), 0x000000u, 0);
    ASSERT_RGB(px(380, 200), 0x000000u, 0);
    wl_d3d8_draw_stats(g_dev, &ds);
    ASSERT_EQ(1u, ds.xf_draws);
    end();
    PASS();
}

// mov oPos, the position by c[0..3], captured, divided by w, moved to the viewport (c[-38], c[-37]); oD0 v3
// (xbox/tests/gpu/nv2a_frames.h's f_clip_program, assembled by xbox/tests/gpu/vsh_programs.py)
static const uint32_t g_clip_program[] = {
    0x00002078u | 9u << 16,
    0x00000000, 0x00EC001B, 0x0836186C, 0x08C00000, // dp4 r12.x, v0, c[0]
    0x00000000, 0x00EC201B, 0x0836186C, 0x04C00000, // dp4 r12.y, v0, c[1]
    0x00000000, 0x00EC401B, 0x0836186C, 0x02C00000, // dp4 r12.z, v0, c[2]
    0x00000000, 0x00EC601B, 0x0836186C, 0x01C00000, // dp4 r12.w, v0, c[3]
    0x00000000, 0x0600001B, 0x003603FF, 0x10180000, // ircc r1.x, r12.w
    0x00000000, 0x0040001B, 0xC400286C, 0x0EC00000, // mul r12.xyz, r12, r1.x
    0x00000000, 0x0027601B, 0x0C36006C, 0x0F200000, // mov r2, c[-37]
    0x00000000, 0x0087401B, 0xC436186C, 0x9000E800, // mad oPos.xyz, r12, c[-38], r2
    0x00000000, 0x0020061B, 0x0836006C, 0x0000F819, // mov oD0, v3 (the last)
};

// (xi trim) the device makes no vertex program: a shader with a function is counted unsupported and not made (the
// call fails, as for a program too long for the NV2A); the same declaration without one is the fixed function's
TEST a_vertex_program_is_counted_unsupported(void) {
    // v0 FLOAT3 and v3 D3DCOLOR from stream 0
    static const uint32_t decl[] = {0x20000000u, 0x40320000u | 0, 0x40400000u | 3, 0xFFFFFFFFu};
    WlD3d8VertexShader *vs = (WlD3d8VertexShader *)&vs;
    WlD3d8Stats st;
    WlD3d8DrawStats ds;

    begin(0);
    ASSERT_EQ(WL_ERR_ARG, wl_d3d8_create_vertex_shader(g_dev, decl, 4, g_clip_program, 37, &vs));
    ASSERT_EQ(NULL, vs);
    wl_d3d8_stats(g_dev, &st);
    ASSERT_EQ(1u, st.unsupported);
    ASSERT_EQ(WL_OK, wl_d3d8_create_vertex_shader(g_dev, decl, 4, NULL, 0, &vs));
    ASSERT(vs != NULL);
    wl_d3d8_set_vertex_shader(g_dev, vs);
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    wl_d3d8_delete_vertex_shader(g_dev, vs);
    wl_d3d8_draw_stats(g_dev, &ds);
    ASSERT_EQ(0u, ds.vsh_programs);
    end();
    PASS();
}

TEST two_texture_stages_combine(void) {
    begin(0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    // stage 0: the diffuse; stage 1: CURRENT times TFACTOR, plus (ADD in stage 2) TEMP... kept simple:
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 2);        // SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 0);      // DIFFUSE
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 4);        // MODULATE
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 1);      // CURRENT
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 3);      // TFACTOR
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAOP, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAARG1, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0xFF808080u);
    rhw_quad(VB, 100, 100, 200, 200, 0.5f, 0xFFFF8000u);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    // stage 1: ADD of the complement of TFACTOR (1 - 0x80 = 0x7F) to the current
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 7);   // ADD
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 0x13); // TFACTOR | COMPLEMENT
    rhw_quad(VB + 0x200u, 300, 100, 400, 200, 0.5f, 0xFF000040u);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    present();
    ASSERT_RGB(px(150, 150), 0x804000u, 1);
    ASSERT_RGB(px(350, 150), 0x7F7FBFu, 1);
    end();
    PASS();
}

TEST primitives_and_what_is_not_drawn(void) {
    WlD3d8Stats st;
    uint32_t va = VB;
    int k;

    begin(0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    // a quad list, a quad strip of two quads, a polygon (a fan) and immediate mode's triangle
    rhw_quad(VB, 0, 0, 0, 0, 0.5f, 0);
    va = rhw_vertex(VB, 10, 10, 0.5f, 0xFFFF0000u, 0, 0);
    va = rhw_vertex(va, 50, 10, 0.5f, 0xFFFF0000u, 0, 0);
    va = rhw_vertex(va, 50, 50, 0.5f, 0xFFFF0000u, 0, 0);
    (void)rhw_vertex(va, 10, 50, 0.5f, 0xFFFF0000u, 0, 0);
    wl_d3d8_draw_vertices_up(g_dev, 8, 4, VB, 28);
    va = VB + 0x200u;
    for (k = 0; k < 3; k++) {
        va = rhw_vertex(va, 100 + 40.0f * (float)k, 10, 0.5f, 0xFF00FF00u, 0, 0);
        va = rhw_vertex(va, 100 + 40.0f * (float)k, 50, 0.5f, 0xFF00FF00u, 0, 0);
    }
    wl_d3d8_draw_vertices_up(g_dev, 9, 6, VB + 0x200u, 28);
    va = VB + 0x400u;
    va = rhw_vertex(va, 300, 10, 0.5f, 0xFF0000FFu, 0, 0);
    va = rhw_vertex(va, 340, 10, 0.5f, 0xFF0000FFu, 0, 0);
    va = rhw_vertex(va, 360, 30, 0.5f, 0xFF0000FFu, 0, 0);
    va = rhw_vertex(va, 340, 50, 0.5f, 0xFF0000FFu, 0, 0);
    (void)rhw_vertex(va, 300, 50, 0.5f, 0xFF0000FFu, 0, 0);
    wl_d3d8_draw_vertices_up(g_dev, 10, 5, VB + 0x400u, 28);
    {
        float p[4], c[4] = {1, 1, 1, 1};
        wl_d3d8_set_vertex_data(g_dev, 3, c);
        wl_d3d8_begin(g_dev, 5);
        p[2] = 0.5f * 16777215.0f, p[3] = 1.0f;
        p[0] = 400, p[1] = 10;
        wl_d3d8_set_vertex_data(g_dev, 0, p);
        p[0] = 450, p[1] = 10;
        wl_d3d8_set_vertex_data(g_dev, 0, p);
        p[0] = 400, p[1] = 60;
        wl_d3d8_set_vertex_data(g_dev, 0, p);
        wl_d3d8_end(g_dev);
    }
    wl_d3d8_stats(g_dev, &st);
    ASSERT_EQ(0u, st.unsupported);
    ASSERT_EQ(4u, st.draws);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_STENCILENABLE, 1);
    wl_d3d8_draw_vertices_up(g_dev, 8, 4, VB, 28);
    present();
    ASSERT_RGB(px(30, 30), 0xFF0000u, 0);
    ASSERT_RGB(px(110, 30), 0x00FF00u, 0);
    ASSERT_RGB(px(170, 30), 0x00FF00u, 0);
    ASSERT_RGB(px(345, 30), 0x0000FFu, 0);
    ASSERT_RGB(px(410, 20), 0xFFFFFFu, 0);
    ASSERT_RGB(px(440, 50), 0x000000u, 0);
    wl_d3d8_stats(g_dev, &st);
    ASSERT_EQ(0u, st.unsupported); // (a stencil test that always passes and writes nothing: drawn as asked, stencil.c)
    end();
    PASS();
}

// a swizzled 4x4 texture of one colour (A8R8G8B8) at va
static void solid_texture(uint32_t va, uint32_t argb, WlD3d8Image *im) {
    uint32_t i;

    for (i = 0; i < 16; i++) {
        put32(va + 4 * i, argb);
    }
    memset(im, 0, sizeof *im);
    im->key = va;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
}

// (xi trim) the device makes no pixel shader: a definition is counted unsupported and not taken, and the draw is the
// texture stages' (stage 0's default: the texture times the diffuse), as with none. (The definition was r0 = t0 v0 in
// combiner 0, r0 = r0 c0 in combiner 1, which drew 0x804020 here; the texture stages draw the texture, 0xFF8040.)
TEST a_pixel_shader_is_counted_unsupported(void) {
    uint32_t def[60];
    WlD3d8Image im;
    WlD3d8Stats st;
    WlD3d8DrawStats ds;

    begin(0);
    solid_texture(TEX, 0xFFFF8040u, &im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    memset(def, 0, sizeof def);
    def[0] = 0x18140000u;  // PSALPHAINPUTS0: t0.a, v0.a
    def[1] = 0x1C110000u;  // PSALPHAINPUTS1: r0.a, c0.a
    def[34] = 0x08040000u; // PSRGBINPUTS0: t0, v0
    def[35] = 0x0C010000u; // PSRGBINPUTS1: r0, c0
    def[26] = def[27] = 0x000000C0u; // PSALPHAOUTPUTS0, 1: AB to r0
    def[45] = def[46] = 0x000000C0u; // PSRGBOUTPUTS0, 1
    def[11] = 0xFF808080u; // PSCONSTANT0_1: combiner 1's c0
    def[53] = 2u | 0x1000u; // PSCOMBINERCOUNT: two, each its own c0
    def[54] = 1;           // PSTEXTUREMODES: stage 0 PROJECT2D
    wl_d3d8_set_pixel_shader(g_dev, def, 60);
    wl_d3d8_stats(g_dev, &st);
    ASSERT_EQ(1u, st.unsupported);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    rhw_quad(VB, 100, 100, 200, 200, 0.5f, 0xFFFFFFFFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    present();
    ASSERT_RGB(px(150, 150), 0xFF8040u, 2);
    wl_d3d8_draw_stats(g_dev, &ds);
    ASSERT_EQ(0u, ds.ps_draws);
    wl_d3d8_set_pixel_shader(g_dev, NULL, 0); // (none: nothing counted)
    wl_d3d8_stats(g_dev, &st);
    ASSERT_EQ(1u, st.unsupported);
    end();
    PASS();
}

TEST palettes_linear_textures_and_dxt5_alpha(void) {
    WlD3d8Image im;
    uint32_t i, d;

    begin(0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    // P8: a 4x4 of index 2, the palette's entry 2 orange (D3DCOLOR 0xFFFF8000)
    for (i = 0; i < 16; i++) {
        g_arena[TEX - BASE + i] = 2;
    }
    put32(PAL + 8, 0xFFFF8000u);
    memset(&im, 0, sizeof im);
    im.key = 0x6000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x0Bu << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    im.palette_va = PAL;
    im.palette_size = 256;
    wl_d3d8_set_texture(g_dev, 0, &im);
    rhw_quad(VB, 10, 10, 50, 50, 0.5f, 0xFFFFFFFFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
    // LIN_A8R8G8B8 3 x 2, pitch 64: coordinates in texels; texel (2, 1) blue, the rest red
    d = TEX + 0x1000u;
    for (i = 0; i < 6; i++) {
        put32(d + (i / 3u) * 64u + (i % 3u) * 4u, i == 5 ? 0xFF0000FFu : 0xFFFF0000u);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x6100u;
    im.data_va = d;
    im.format = 0x2u << 4 | 0x12u << 8;
    im.size = 2u | 1u << 12 | 0u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    {
        uint32_t va = VB + 0x200u;
        va = rhw_vertex(va, 100, 10, 0.5f, 0xFFFFFFFFu, 0, 0);
        va = rhw_vertex(va, 160, 10, 0.5f, 0xFFFFFFFFu, 3, 0);
        va = rhw_vertex(va, 100, 50, 0.5f, 0xFFFFFFFFu, 0, 2);
        (void)rhw_vertex(va, 160, 50, 0.5f, 0xFFFFFFFFu, 3, 2);
        wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x200u, 28);
    }
    // DXT5: alpha 255 but row 1 (a1 = 0); white; drawn alpha-tested (GREATER 0x80): row 1 not drawn
    d = TEX + 0x2000u;
    {
        static const uint8_t block[16] = {0xFF, 0x00, 0x00, 0x90, 0x24, 0x00, 0x00, 0x00,
                                          0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
        memcpy(g_arena + (d - BASE), block, sizeof block);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x6200u;
    im.data_va = d;
    im.format = 0x2u << 4 | 0x0Fu << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x80);
    rhw_quad(VB + 0x400u, 200, 10, 264, 74, 0.5f, 0xFFFFFFFFu);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 0x400u, 28);
    present();
    ASSERT_RGB(px(30, 30), 0xFF8000u, 8); // (the palette's RGB5A3: five bits a channel)
    ASSERT_RGB(px(110, 20), 0xFF0000u, 0);
    ASSERT_RGB(px(150, 40), 0x0000FFu, 0);
    ASSERT_RGB(px(230, 18), 0xFFFFFFu, 0);
    ASSERT_RGB(px(230, 34), 0x000000u, 0);
    ASSERT_RGB(px(230, 50), 0xFFFFFFu, 0);
    end();
    PASS();
}

TEST a_vertex_fog_factor(void) {
    uint32_t va = VB;
    int k;

    begin(0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF00FF00u);
    // XYZRHW | DIFFUSE | SPECULAR: the specular alpha the fog factor (0: all fog; 0x80: half)
    for (k = 0; k < 8; k++) {
        static const float xy[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
        float x0 = k < 4 ? 100.0f : 300.0f;

        putf(va, x0 + 100.0f * xy[k % 4][0]);
        putf(va + 4, 100.0f + 100.0f * xy[k % 4][1]);
        putf(va + 8, 0.5f * 16777215.0f);
        putf(va + 12, 1.0f);
        put32(va + 16, 0xFFFF0000u);
        put32(va + 20, k < 4 ? 0x00000000u : 0x80000000u);
        va += 24;
    }
    wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x080);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 24);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + 96u, 24);
    present();
    ASSERT_RGB(px(150, 150), 0x00FF00u, 0);
    ASSERT_RGB(px(350, 150), 0x807F00u, 2);
    end();
    PASS();
}

// a 90-degree (4:3) projection from 1 to 100, D3D's row-vector matrix
static void projection(float *m) {
    float zn = 1.0f, zf = 100.0f, q = zf / (zf - zn);

    memset(m, 0, 16u * sizeof *m);
    m[0] = 0.75f;
    m[5] = 1.0f;
    m[10] = q;
    m[11] = 1.0f;
    m[14] = -q * zn;
}

// (x, y, z, colour) vertices of FLOAT3 + D3DCOLOR
static uint32_t xyz_vertex(uint32_t va, float x, float y, float z, uint32_t argb) {
    putf(va, x);
    putf(va + 4, y);
    putf(va + 8, z);
    put32(va + 12, argb);
    return va + 16u;
}

// fog by the table (D3DFOG_LINEAR from 0 to 10) on the transform unit's draw: GX's fog of the eye's distance
TEST table_fog_on_the_transform_unit(void) {
    float p[16], ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, f;
    uint32_t va = VB, u;

    begin(0);
    projection(p);
    wl_d3d8_set_transform(g_dev, 1, p);
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 6, ident);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGTABLEMODE, 3);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF0000FFu);
    f = 0.0f;
    memcpy(&u, &f, 4);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGSTART, u);
    f = 10.0f;
    memcpy(&u, &f, 4);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGEND, u);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    va = xyz_vertex(va, -1, 1, 5, 0xFFFFFFFFu);
    va = xyz_vertex(va, 1, 1, 5, 0xFFFFFFFFu);
    va = xyz_vertex(va, -1, -1, 5, 0xFFFFFFFFu);
    (void)xyz_vertex(va, 1, -1, 5, 0xFFFFFFFFu);
    wl_d3d8_set_fvf(g_dev, 0x002 | 0x040);
    wl_d3d8_set_stream_source(g_dev, 0, VB, 16);
    wl_d3d8_draw_vertices(g_dev, 6, 0, 4);
    present();
    // half way: white half fogged blue (GX's fog arithmetic: a few steps either way)
    ASSERT_RGB(px(320, 240), 0x8080FFu, 12);
    end();
    PASS();
}

// A fixed-function shader whose FVF has no diffuse sets the diffuse register white as it is set, whatever SetVertexData
// left there before ("Persistent Vertex Attributes", XDK 4361 help: the fixed function's defaults overwrite the
// persistent ones); one set after it counts (`after`). The switch d3d8ffcolorold (wl_d3d8_set_ffcolor_old): the
// persistent value, as before.
static uint32_t ff_no_diffuse(bool old, bool after) {
    float proj[16], ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, black[4] = {0, 0, 0, 1};
    float green[4] = {0, 1, 0, 1};
    float zn = 1.0f, zf = 100.0f, q = zf / (zf - zn);
    static const float tri[3][3] = {{-1, 1, 5}, {1, 1, 5}, {0, -1, 5}};
    uint32_t va = VB, got;
    int k;

    begin(0);
    wl_d3d8_set_ffcolor_old(old);
    memset(proj, 0, sizeof proj);
    proj[0] = 0.75f;
    proj[5] = 1.0f;
    proj[10] = q;
    proj[11] = 1.0f;
    proj[14] = -q * zn;
    wl_d3d8_set_transform(g_dev, 1, proj);
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 6, ident);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF0000FFu, 1.0f, 0);
    wl_d3d8_set_vertex_data(g_dev, 3, black); // (a Begin/End block's last colour, say)
    for (k = 0; k < 3; k++) {
        putf(va, tri[k][0]);
        putf(va + 4, tri[k][1]);
        putf(va + 8, tri[k][2]);
        va += 12;
    }
    wl_d3d8_set_fvf(g_dev, 0x002); // XYZ alone
    if (after) {
        wl_d3d8_set_vertex_data(g_dev, 3, green);
    }
    wl_d3d8_set_stream_source(g_dev, 0, VB, 12);
    wl_d3d8_draw_vertices(g_dev, 5, 0, 3);
    present();
    got = px(320, 220);
    wl_d3d8_set_ffcolor_old(false);
    end();
    return got;
}

TEST a_missing_diffuse_is_white(void) {
    ASSERT_RGB(ff_no_diffuse(false, false), 0xFFFFFFu, 0);
    ASSERT_RGB(ff_no_diffuse(true, false), 0x000000u, 0);
    ASSERT_RGB(ff_no_diffuse(false, true), 0x00FF00u, 0);
    PASS();
}

SUITE(d3d8_device_suite) {
    RUN_TEST(clear_fills_the_back_buffer);
    RUN_TEST(a_triangle_inside_and_out);
    RUN_TEST(depth_orders_and_blending_mixes);
    RUN_TEST(a_swizzled_texture_and_dxt1);
    RUN_TEST(fixed_function_transform);
    RUN_TEST(a_vertex_program_is_counted_unsupported);
    RUN_TEST(two_texture_stages_combine);
    RUN_TEST(primitives_and_what_is_not_drawn);
    RUN_TEST(a_pixel_shader_is_counted_unsupported);
    RUN_TEST(palettes_linear_textures_and_dxt5_alpha);
    RUN_TEST(a_vertex_fog_factor);
    RUN_TEST(table_fog_on_the_transform_unit);
    RUN_TEST(a_missing_diffuse_is_white);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_device_suite);
    GREATEST_MAIN_END();
}
