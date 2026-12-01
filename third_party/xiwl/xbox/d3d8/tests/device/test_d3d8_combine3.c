// SPDX-License-Identifier: MIT
// combine3 (wave fps11, combine.c): a draw's textures looked up for the stages its TEV program reads alone (the fixed
// function's up to its first disabled), the programs' cache made with the device. Draws with textures left bound on
// stages their program does not read (the test title's way), drawn with and without (the switch d3d8combine3old): the pictures
// byte for byte the same, a texture bound only where nothing reads it never made, and the cache there before the first
// draw. Synthetic scenes, drawn by wl/gxsoft. (xi trim: the draws of stage 0, and of stages 0 and 1, were a pixel
// shader's, r0 = t0 v0 and r0 = t0 t1, its texture modes naming the stages read; they are the texture stages' now, the
// same stages read: the device makes no pixel shader.)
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
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x10000u };
enum { FVF = 0x004 | 0x040 | 0x080 | 0x100 }; // XYZRHW, DIFFUSE, SPECULAR, TEX1: 32 bytes

static uint8_t *g_arena;
static uint8_t g_frame[2][W * H * 4];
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

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    wl_d3d8_set_combine3_old(old);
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
    wl_d3d8_set_combine3_old(false);
}

// a swizzled 2 x 2 A8R8G8B8 texture, every texel `argb`
static void flat_texture(uint32_t va, uint32_t argb, WlD3d8Image *im) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        put32(va + 4u * i, argb);
    }
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

// a DXT3 texture of 4 x 4 texels (one block), every texel R5G6B5 `rgb` with 4-bit alpha `a` (its alpha a map of its own)
static void dxt3_texture(uint32_t va, uint32_t rgb, uint32_t a, WlD3d8Image *im) {
    uint32_t i;

    for (i = 0; i < 8; i++) {
        g_arena[va - BASE + i] = (uint8_t)(a | a << 4);
    }
    put32(va + 8, rgb | rgb << 16);
    put32(va + 12, 0);
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x0Eu << 8 | 1u << 16 | 2u << 20 | 2u << 24;
}

// step k's quad
static void quad(uint32_t k, uint32_t diffuse) {
    float x0 = 12.0f + 78.0f * (float)(k % 8u), y0 = 20.0f + 110.0f * (float)(k / 8u), x1 = x0 + 64.0f, y1 = y0 + 64.0f;
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    uint32_t va = VB + k * 0x100u, i;

    for (i = 0; i < 4; i++, va += 32u) {
        putf(va, v[i][0]);
        putf(va + 4, v[i][1]);
        putf(va + 8, 0.5f * 16777215.0f);
        putf(va + 12, 1.0f);
        put32(va + 16, diffuse);
        put32(va + 20, 0);
        putf(va + 24, v[i][2]);
        putf(va + 28, v[i][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + k * 0x100u, 32);
}

static void tss(uint32_t stage, WlD3d8Tss t, uint32_t v) {
    wl_d3d8_set_texture_stage_state(g_dev, stage, t, v);
}

// (the pixel shaders the run drew with, as the texture stages) t0 v0, colour and alpha (stage 0 read alone), or with
// `two` t0 t1 (stages 0 and 1): stage 0 the texture, stage 1 its texture times stage 0's
static void stages(bool two) {
    tss(0, WL_D3D8_TSS_COLOROP, two ? D3D8_TOP_SELECTARG1 : D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    tss(0, WL_D3D8_TSS_ALPHAOP, two ? D3D8_TOP_SELECTARG1 : D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_ALPHAARG2, D3D8_TA_DIFFUSE);
    tss(1, WL_D3D8_TSS_COLOROP, two ? D3D8_TOP_MODULATE : D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLORARG2, D3D8_TA_CURRENT);
    tss(1, WL_D3D8_TSS_ALPHAOP, two ? D3D8_TOP_MODULATE : D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_ALPHAARG2, D3D8_TA_CURRENT);
}

// The run: textures left bound on stages the draws' programs do not read
static void run(void) {
    WlD3d8Image red, green, blue, grey, dxt;
    const uint32_t white = 0xFFFFFFFFu;

    flat_texture(TEX, 0xFFFF0000u, &red);
    flat_texture(TEX + 0x100u, 0xFF00FF00u, &green);
    flat_texture(TEX + 0x200u, 0xFF0000FFu, &blue); // (bound on stage 3 alone, which no draw reads)
    flat_texture(TEX + 0x300u, 0xFF808080u, &grey);
    dxt3_texture(TEX + 0x400u, 0x001Fu, 0x8u, &dxt);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, D3D8_BLEND_SRCALPHA);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, D3D8_BLEND_INVSRCALPHA);
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
    wl_d3d8_set_texture(g_dev, 0, &red);
    wl_d3d8_set_texture(g_dev, 1, &green);
    wl_d3d8_set_texture(g_dev, 2, &dxt);
    wl_d3d8_set_texture(g_dev, 3, &blue);
    // ---- stage 0 (stages 1 to 3 bound, not read)
    stages(false);
    quad(0, white);
    quad(1, 0xFF808080u); // (no state set: the draw before's program, its stages)
    wl_d3d8_set_texture(g_dev, 1, &grey); // a stage not read changed
    quad(2, white);
    wl_d3d8_set_texture(g_dev, 0, &dxt); // stage 0's texture of another kind (its alpha map)
    quad(3, white);
    // ---- stages 0 and 1
    wl_d3d8_set_texture(g_dev, 0, &red);
    stages(true);
    quad(4, white);
    wl_d3d8_set_texture(g_dev, 1, &green);
    quad(5, white);
    // ---- stage 0 alone (stage 1 disabled) as the run began, then two stages, the second the DXT3's
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
    tss(0, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    quad(6, 0xFF808080u);
    quad(7, white);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_ADD);
    tss(1, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLORARG2, D3D8_TA_CURRENT);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(1, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_CURRENT);
    quad(8, 0xFF404040u);
    wl_d3d8_set_texture(g_dev, 1, &dxt); // (its alpha map read: map 5)
    tss(1, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    quad(9, white);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE); // stage 1 off again: its texture left bound
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
    quad(10, 0xFF808080u);
    // ---- the first stages again (its program found kept)
    stages(false);
    quad(11, white);
}

TEST the_stages_not_read_are_not_looked_up(void) {
    WlD3d8DrawStats on, off;

    begin(true);
    ASSERT_EQ(NULL, g_dev->state_cache); // (made at the first draw, as before)
    run();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[0], W, H));
    wl_d3d8_draw_stats(g_dev, &off);
    end();
    begin(false);
    ASSERT(g_dev->state_cache != NULL); // (made with the device)
    run();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[1], W, H));
    wl_d3d8_draw_stats(g_dev, &on);
    end();
    fprintf(stderr, "textures made %u (as before %u); programs found %u, made %u (as before %u, %u)\n",
            (unsigned)on.textures_made, (unsigned)off.textures_made, (unsigned)on.state_found,
            (unsigned)on.state_made, (unsigned)off.state_found, (unsigned)off.state_made);
    ASSERT_MEM_EQ(g_frame[0], g_frame[1], sizeof g_frame[0]);
    ASSERT_EQ(off.state_found, on.state_found);
    ASSERT_EQ(off.state_made, on.state_made);
    ASSERT_EQ(off.state_repeated, on.state_repeated);
    ASSERT_EQ(off.ps_draws, on.ps_draws);
    // (the blue texture, bound on stage 3 alone, which nothing reads: made as before, not now)
    ASSERT_EQ(off.textures_made, on.textures_made + 1u);
    PASS();
}

SUITE(d3d8_combine3) {
    RUN_TEST(the_stages_not_read_are_not_looked_up);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_combine3);
    GREATEST_MAIN_END();
}
