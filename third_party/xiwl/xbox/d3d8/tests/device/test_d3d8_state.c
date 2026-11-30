// SPDX-License-Identifier: MIT
// The draws' TEV programs kept by their state (combine.c, wave d3d8-fps): a draw finds the program an earlier draw of
// the same state made, and every input of that state changed between draws makes another. A run of draws, each
// changing one input (the texture bound and its kind, the stages' operations and arguments, the factor, a second
// stage, the specular sum, the vertex's fog and its colour), drawn with the programs kept and again with each made at
// its draw (the switch d3d8stateold): the pictures byte for byte the same, and each change seen. Synthetic scenes,
// drawn by wl/gxsoft. (xi trim: the run's first steps and steps 20 to 23 were a pixel shader's, its words, constants
// and texture modes, set and unset; they are the texture stages' now, the same number of steps: the device makes no
// pixel shader.)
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
enum { STEPS = 26, FVF = 0x004 | 0x040 | 0x080 | 0x100 }; // XYZRHW, DIFFUSE, SPECULAR, TEX1: 32 bytes
enum { FVF_XYZ = 0x002 | 0x040 | 0x080 | 0x100 };          // XYZ, DIFFUSE, SPECULAR, TEX1: 36 bytes

static uint8_t *g_arena;
static uint8_t g_frame[3][W * H * 4];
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

static void begin(bool cache) {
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
    wl_d3d8_set_state_cache(g_dev, cache);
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

// a swizzled 2 x 2 texture of D3DFMT `fmt` (A8R8G8B8 0x06, A8 0x19, L8 0x00), every texel `texel`'s low bytes
static void flat_texture(uint32_t va, uint32_t fmt, uint32_t texel, WlD3d8Image *im) {
    uint32_t i, bytes = fmt == 0x06u ? 4u : 1u;

    for (i = 0; i < 4u * bytes; i++) {
        g_arena[va - BASE + i] = (uint8_t)(texel >> (8u * (i % bytes)));
    }
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | fmt << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

// a DXT3 texture of 4 x 4 texels (one block), every texel R5G6B5 `rgb` with 4-bit alpha `a`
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

// step k's quad, its diffuse `diffuse`, its specular `specular` (alpha: the vertex's fog factor)
static void quad(uint32_t k, uint32_t diffuse, uint32_t specular) {
    float x0 = 12.0f + 78.0f * (float)(k % 8u), y0 = 20.0f + 110.0f * (float)(k / 8u), x1 = x0 + 64.0f, y1 = y0 + 64.0f;
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    uint32_t va = VB + k * 0x100u, i;

    for (i = 0; i < 4; i++, va += 32u) {
        putf(va, v[i][0]);
        putf(va + 4, v[i][1]);
        putf(va + 8, 0.5f * 16777215.0f);
        putf(va + 12, 1.0f);
        put32(va + 16, diffuse);
        put32(va + 20, specular);
        putf(va + 24, v[i][2]);
        putf(va + 28, v[i][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + k * 0x100u, 32);
}

// step k's quad as untransformed vertices (the transforms the identity: clip space; lighting off)
static void quad_xyz(uint32_t k, uint32_t diffuse, uint32_t specular) {
    float x0 = 12.0f + 78.0f * (float)(k % 8u), y0 = 20.0f + 110.0f * (float)(k / 8u), x1 = x0 + 64.0f, y1 = y0 + 64.0f;
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    uint32_t va = VB + k * 0x100u, i;

    for (i = 0; i < 4; i++, va += 36u) {
        putf(va, v[i][0] / (W / 2.0f) - 1.0f);
        putf(va + 4, 1.0f - v[i][1] / (H / 2.0f));
        putf(va + 8, 0.5f);
        put32(va + 12, diffuse);
        put32(va + 16, specular);
        putf(va + 20, v[i][2]);
        putf(va + 24, v[i][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF_XYZ);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB + k * 0x100u, 36);
}

static void tss(uint32_t stage, WlD3d8Tss t, uint32_t v) {
    wl_d3d8_set_texture_stage_state(g_dev, stage, t, v);
}

// (the pixel shaders the run drew with, as the texture stages) t0 v0, colour and alpha, stage 1 off
static void stages_tex(void) {
    tss(0, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_ALPHAARG2, D3D8_TA_DIFFUSE);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
}

// ... t0 c0, then that times v0 (c0 the factor)
static void stages_const(uint32_t c0) {
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, c0);
    tss(0, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_TFACTOR);
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_ALPHAARG2, D3D8_TA_TFACTOR);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE);
    tss(1, WL_D3D8_TSS_COLORARG1, D3D8_TA_CURRENT);
    tss(1, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_MODULATE);
    tss(1, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_CURRENT);
    tss(1, WL_D3D8_TSS_ALPHAARG2, D3D8_TA_DIFFUSE);
}

// The run: each step changes one input of the state (or none: found again), then draws its quad
static void run(void) {
    WlD3d8Image red, green, alpha, lum, dxt;
    const uint32_t grey = 0xFF808080u, white = 0xFFFFFFFFu;

    flat_texture(TEX, 0x06u, 0xFFFF0000u, &red);
    flat_texture(TEX + 0x100u, 0x06u, 0xFF00FF00u, &green);
    flat_texture(TEX + 0x200u, 0x19u, 0x80u, &alpha);
    flat_texture(TEX + 0x300u, 0x00u, 0x60u, &lum);
    dxt3_texture(TEX + 0x400u, 0x001Fu, 0x8u, &dxt);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, D3D8_BLEND_SRCALPHA);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, D3D8_BLEND_INVSRCALPHA);
    // (the stages as the device starts them: a second run the first's)
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0xFFFFFFFFu);
    // ---- the texture times the diffuse (a pixel shader's r0 = t0 v0 before the xi trim)
    stages_tex();
    wl_d3d8_set_texture(g_dev, 0, &red);
    quad(0, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &green); // (the same state: the texture bound is the draw's)
    quad(1, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &alpha); // contents: alpha alone
    quad(2, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &lum); // contents: colour alone
    quad(3, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &dxt); // its alpha a map of its own
    quad(4, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &red);
    stages_const(grey); // the operations: two stages, the factor
    quad(5, white, 0);
    stages_const(0xFF4080FFu); // the factor
    quad(6, white, 0);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TFACTOR); // stage 0 reads no texture
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TFACTOR);
    quad(7, white, 0);
    stages_const(grey); // (found again)
    quad(8, white, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, white); // the factor set alone
    quad(9, white, 0);
    // ---- one stage again, as the run began
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
    tss(0, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE);
    tss(0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    quad(10, 0xFF808080u, 0);
    tss(0, WL_D3D8_TSS_COLOROP, D3D8_TOP_ADD); // an operation
    quad(11, 0xFF0000FFu, 0);
    tss(0, WL_D3D8_TSS_COLORARG2, D3D8_TA_TFACTOR); // an argument
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0xFF002000u);
    quad(12, white, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0xFF000060u); // the factor
    quad(13, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &dxt); // the texture's alpha map
    tss(0, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(0, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_TEXTURE);
    quad(14, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &red);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_MODULATE); // a second stage
    tss(1, WL_D3D8_TSS_COLORARG1, D3D8_TA_CURRENT);
    tss(1, WL_D3D8_TSS_COLORARG2, D3D8_TA_DIFFUSE);
    tss(1, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
    tss(1, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_CURRENT);
    quad(15, 0xFF808080u, 0);
    tss(1, WL_D3D8_TSS_RESULTARG, D3D8_TA_TEMP); // its result
    quad(16, 0xFF808080u, 0);
    tss(1, WL_D3D8_TSS_RESULTARG, D3D8_TA_CURRENT);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SPECULARENABLE, 1); // the specular sum
    quad(17, 0xFF808080u, 0xFF004000u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SPECULARENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1); // the vertex's fog
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGTABLEMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF0000FFu);
    quad(18, 0xFF808080u, 0x40000000u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF00FF00u); // its colour
    quad(19, 0xFF808080u, 0x40000000u);
    // the first steps' stages with the vertex's fog, black (its colour 0: the fog alone tells it from step 21)
    stages_tex();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, white);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0);
    quad(20, white, 0x40000000u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 0);
    quad(21, white, 0); // (step 0's program)
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_ADD); // a second stage alone (step 15's arguments: current plus diffuse)
    quad(22, white, 0);
    tss(1, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE); // ... and off again
    quad(23, white, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF0000FFu);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0); // (for step 25)
    quad(24, white, 0x40000000u);
    quad_xyz(25, white, 0x40000000u); // the vertex's fog alone: none for untransformed vertices
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1);
}

static uint32_t step_px(const uint8_t *frame, uint32_t k) {
    uint32_t x = 12u + 78u * (k % 8u) + 32u, y = 20u + 110u * (k / 8u) + 32u;
    const uint8_t *p = frame + ((size_t)y * W + x) * 4u;

    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

TEST every_input_of_the_state_changes_the_program(void) {
    WlD3d8DrawStats on, off;
    uint32_t k;

    // made at each draw
    begin(false);
    run();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[0], W, H));
    wl_d3d8_draw_stats(g_dev, &off);
    end();
    // kept: the run twice, the second's programs all found
    begin(true);
    run();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[1], W, H));
    run();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[2], W, H));
    wl_d3d8_draw_stats(g_dev, &on);
    end();
    fprintf(stderr, "kept: %u found, %u made, %u not kept; made at each draw: %u\n", (unsigned)on.state_found,
            (unsigned)on.state_made, (unsigned)on.state_unkept, (unsigned)off.state_unkept);
    ASSERT_EQ(0u, off.state_found);
    ASSERT_EQ((uint32_t)STEPS, off.state_unkept);
    ASSERT_EQ(0u, on.state_unkept);
    ASSERT(on.state_made < STEPS);
    ASSERT_EQ(2u * STEPS, on.state_found + on.state_made);
    for (k = 0; k < STEPS; k++) {
        if (step_px(g_frame[0], k) != step_px(g_frame[1], k) || step_px(g_frame[0], k) != step_px(g_frame[2], k)) {
            fprintf(stderr, "step %u: %06X made, %06X kept, %06X found\n", (unsigned)k,
                    (unsigned)step_px(g_frame[0], k), (unsigned)step_px(g_frame[1], k),
                    (unsigned)step_px(g_frame[2], k));
        }
    }
    ASSERT_MEM_EQ(g_frame[0], g_frame[1], sizeof g_frame[0]);
    ASSERT_MEM_EQ(g_frame[0], g_frame[2], sizeof g_frame[0]);
    // each change seen (the steps that find an earlier program aside: 8 is 5's, 21 is 0's, 23 is 21's)
    for (k = 1; k < STEPS; k++) {
        if (step_px(g_frame[0], k) == step_px(g_frame[0], k - 1u)) {
            fprintf(stderr, "step %u drew as step %u: %06X\n", (unsigned)k, (unsigned)(k - 1u),
                    (unsigned)step_px(g_frame[0], k));
            FAIL();
        }
    }
    PASS();
}

// The run, then draws that repeat a draw (its bind and apply held: GX holds them), change a texture's sampler states
// alone, and bind another texture and the first again; drawn with the binds and applies GX holds not sent and with
// every one sent (the switch d3d8combine2old): the pictures byte for byte the same, the held ones counted
static void run_held(void) {
    WlD3d8Image grad, red;
    const uint32_t white = 0xFFFFFFFFu;

    run();
    // (a swizzled 2 x 2 A8R8G8B8 texture of four texels: a point sample at a quad's centre one of them, a linear one
    // their mean)
    put32(TEX + 0x500u, 0xFFFF0000u);
    put32(TEX + 0x504u, 0xFF00FF00u);
    put32(TEX + 0x508u, 0xFF0000FFu);
    put32(TEX + 0x50Cu, 0xFFFFFFFFu);
    memset(&grad, 0, sizeof grad);
    grad.key = TEX + 0x8500u;
    grad.data_va = TEX + 0x500u;
    grad.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
    flat_texture(TEX + 0x600u, 0x06u, 0xFFFF0000u, &red);
    stages_tex();
    wl_d3d8_set_texture(g_dev, 0, &grad);
    tss(0, WL_D3D8_TSS_MAGFILTER, D3D8_TEXF_POINT);
    tss(0, WL_D3D8_TSS_MINFILTER, D3D8_TEXF_POINT);
    quad(26, white, 0);
    quad(27, white, 0); // (held)
    tss(0, WL_D3D8_TSS_MAGFILTER, D3D8_TEXF_LINEAR); // the sampler alone
    tss(0, WL_D3D8_TSS_MINFILTER, D3D8_TEXF_LINEAR);
    quad(28, white, 0);
    quad(29, white, 0); // (held)
    wl_d3d8_set_texture(g_dev, 0, &red); // another texture
    quad(30, white, 0);
    wl_d3d8_set_texture(g_dev, 0, &grad); // ... and the first again
    quad(31, white, 0);
}

TEST the_binds_and_applies_gx_holds_are_not_sent(void) {
    WlD3d8DrawStats on, off;

    begin(true);
    g_dev->combine2_off = true;
    run_held();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[0], W, H));
    run_held(); // (a second frame: the maps and the TEV forgotten at its start)
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[1], W, H));
    wl_d3d8_draw_stats(g_dev, &off);
    end();
    begin(true);
    run_held();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[2], W, H));
    ASSERT_MEM_EQ(g_frame[0], g_frame[2], sizeof g_frame[0]);
    run_held();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[2], W, H));
    ASSERT_MEM_EQ(g_frame[1], g_frame[2], sizeof g_frame[0]);
    wl_d3d8_draw_stats(g_dev, &on);
    end();
    fprintf(stderr, "binds held %u, applies held %u (off: %u, %u)\n", (unsigned)on.binds_held,
            (unsigned)on.applies_held, (unsigned)off.binds_held, (unsigned)off.applies_held);
    ASSERT_EQ(0u, off.binds_held);
    ASSERT_EQ(0u, off.applies_held);
    ASSERT(on.binds_held >= 4u);
    ASSERT(on.applies_held >= 4u);
    // the sampler's change, the other texture and the first again each seen
    ASSERT(step_px(g_frame[2], 27) != step_px(g_frame[2], 28));
    ASSERT(step_px(g_frame[2], 29) != step_px(g_frame[2], 30));
    ASSERT_EQ(step_px(g_frame[2], 29), step_px(g_frame[2], 31));
    PASS();
}

// psh3 (texture.c d3d8_texture): two textures whose keys share a bucket of hints, drawn in turn, are each found by a
// hint after their first draw; with one hint a bucket (the switch d3d8psh3old) every draw but the first looked
// through the whole cache. The pictures byte for byte the same.
static uint32_t hint_bucket_of(uint32_t key) {
    return (key ^ (key >> 9) ^ (key >> 18)) & (D3D8_TEX_HINTS - 1u); // (texture.c hint_bucket's)
}

static void run_hints(void) {
    WlD3d8Image a, b;
    uint32_t va = TEX + 0x700u, vb = va + 0x10u, k;

    while (hint_bucket_of(vb + 0x8000u) != hint_bucket_of(va + 0x8000u)) {
        vb += 0x10u;
    }
    flat_texture(va, 0x06u, 0xFFFF0000u, &a);
    flat_texture(vb, 0x06u, 0xFF0000FFu, &b);
    stages_tex();
    for (k = 0; k < 8u; k++) {
        wl_d3d8_set_texture(g_dev, 0, k % 2u ? &b : &a);
        quad(k, 0xFFFFFFFFu, 0);
    }
}

TEST two_textures_of_one_bucket_are_found_by_their_hints(void) {
    WlD3d8DrawStats on, off;

    begin(true);
    g_dev->psh3_off = true;
    run_hints();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[0], W, H));
    wl_d3d8_draw_stats(g_dev, &off);
    end();
    begin(true);
    run_hints();
    wl_d3d8_present(g_dev);
    ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, g_frame[1], W, H));
    wl_d3d8_draw_stats(g_dev, &on);
    end();
    ASSERT_MEM_EQ(g_frame[0], g_frame[1], sizeof g_frame[0]);
    ASSERT(step_px(g_frame[1], 0) != step_px(g_frame[1], 1));
    ASSERT_EQ(step_px(g_frame[1], 0), step_px(g_frame[1], 6));
    ASSERT_EQ(step_px(g_frame[1], 1), step_px(g_frame[1], 7));
    fprintf(stderr, "textures looked through %u (one hint a bucket: %u)\n", (unsigned)on.tex_scans,
            (unsigned)off.tex_scans);
    ASSERT_EQ(2u, on.tex_scans); // (each texture's first draw)
    ASSERT_EQ(8u, off.tex_scans);
    PASS();
}

SUITE(d3d8_state) {
    RUN_TEST(every_input_of_the_state_changes_the_program);
    RUN_TEST(the_binds_and_applies_gx_holds_are_not_sent);
    RUN_TEST(two_textures_of_one_bucket_are_found_by_their_hints);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_state);
    GREATEST_MAIN_END();
}
