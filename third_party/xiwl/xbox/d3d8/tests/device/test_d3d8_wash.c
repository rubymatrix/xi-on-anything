// SPDX-License-Identifier: MIT
// The device's combiner (wave d3d8-4): a fixed-function stage that reads a texture it has not. (xi trim: this suite's
// pixel shaders' cases, signed sums made unsigned first by psh_bias.h, a bumped reflection's lookups made per vertex
// and a pixel shader's projective stages, went with xbox/gpu's pixel shaders; the device makes none now.)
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
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u };
enum { TEX = BASE + 0x10000u };

static uint8_t *g_arena;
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

// a swizzled A8R8G8B8 texture of 2 x 2 texels, all `argb`
static void flat_texture(uint32_t va, uint32_t argb, WlD3d8Image *im) {
    unsigned i;

    for (i = 0; i < 4; i++) {
        put32(va + 4u * i, argb);
    }
    memset(im, 0, sizeof *im);
    im->key = va + 0x8000u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

// game-mc3c: a fixed-function stage that reads D3DTA_TEXTURE where it has no texture passes CURRENT on (the XDK's
// LazySetCombiners), its operation dropped; the switch d3d8nulltexold reads it as 1, as before
TEST a_stage_of_no_texture_passes_current_on(void) {
    WlD3d8Image flat;
    D3d8Combine comb;
    const WlTevStage *s1;

    begin();
    flat_texture(TEX, 0xFF8080FFu, &flat);
    wl_d3d8_set_texture(g_dev, 0, &flat);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 4);   // MODULATE(TEXTURE, DIFFUSE)
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 2);   // SELECTARG1(TEXTURE): no texture
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAOP, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAARG1, 2);
    ASSERT(d3d8_combine(g_dev, false, &comb));
    ASSERT(comb.tev.stage_count >= 2u);
    s1 = &comb.tev.stages[1];
    ASSERT_EQ(WL_TEV_CC_CPREV, s1->color.in[0]);
    ASSERT_EQ(WL_TEV_CA_APREV, s1->alpha.in[0]);
    end();
    wl_d3d8_set_nulltex_old(true);
    begin();
    flat_texture(TEX, 0xFF8080FFu, &flat);
    wl_d3d8_set_texture(g_dev, 0, &flat);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 4);
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 2);
    ASSERT(d3d8_combine(g_dev, false, &comb));
    ASSERT_EQ(WL_TEV_CC_ONE, comb.tev.stages[1].color.in[0]);
    end();
    wl_d3d8_set_nulltex_old(false);
    PASS();
}

SUITE(d3d8_wash) {
    RUN_TEST(a_stage_of_no_texture_passes_current_on);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_wash);
    GREATEST_MAIN_END();
}
