// SPDX-License-Identifier: MIT
// The device's back buffer read as a texture and its textures made again (wave d3d8-4, the test title's a10 drawn as the
// translation path draws it): a screen effect's blur reads the picture drawn so far through the back buffer's
// memory while a target is drawn into (the test title's wake-up blur, black without it); a texture whose bytes change is
// made again into new memory (the test title's font cache, whose new glyphs an emulator kept by address missed). Synthetic
// scenes, drawn by wl/gxsoft.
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

enum { BASE = 0x10000u, ARENA = 0x300000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x2000u, BACK = BASE + 0x10000u, RT = BASE + 0x140000u };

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

#define ASSERT_PX(x, y, want)                                                                                 \
    do {                                                                                                      \
        uint32_t got_ = px((x), (y));                                                                         \
        if (got_ != (uint32_t)(want)) {                                                                       \
            fprintf(stderr, "line %d: pixel %06X, want %06X\n", __LINE__, (unsigned)got_, (unsigned)(want)); \
            FAIL();                                                                                           \
        }                                                                                                     \
    } while (0)

enum { FVF_RHW = 0x004 | 0x040 | 0x100 }; // XYZRHW, DIFFUSE, TEX1: 28 bytes

// a quad (x0, y0)-(x1, y1) as a strip, white, its texture coordinates (s0, t0)-(s1, t1)
static void quad(uint32_t va, float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1) {
    const float v[4][4] = {{x0, y0, s0, t0}, {x1, y0, s1, t0}, {x0, y1, s0, t1}, {x1, y1, s1, t1}};
    unsigned k;

    for (k = 0; k < 4; k++, va += 28u) {
        putf(va, v[k][0]);
        putf(va + 4, v[k][1]);
        putf(va + 8, 0.5f * 16777215.0f);
        putf(va + 12, 1.0f);
        put32(va + 16, 0xFFFFFFFFu);
        putf(va + 20, v[k][2]);
        putf(va + 24, v[k][3]);
    }
}

static void draw_quad(uint32_t va) {
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

// a linear A8R8G8B8 surface of w x h (pitch w * 4, a multiple of 64)
static void linear_surface(uint32_t va, uint32_t w, uint32_t h, WlD3d8Image *im) {
    memset(im, 0, sizeof *im);
    im->key = va - 0x20u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x12u << 8 | 1u << 16;
    im->size = (w - 1u) | (h - 1u) << 12 | (w * 4u / 64u - 1u) << 24;
}

// the test title's wake-up blur: the back buffer's memory (its surface's Data, linear A8R8G8B8 640 x 480) sampled into a
// target of its size (the test title's: the depth buffer's memory), then that target drawn back. The texture is the picture
// drawn so far, parked for the target, not the guest's memory (zeros: a black screen)
TEST the_back_buffer_sampled_while_a_target_is_drawn(void) {
    WlD3d8Image back, rt;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};

    begin();
    linear_surface(BACK, W, H, &back);
    linear_surface(RT, W, H, &rt);
    wl_d3d8_set_back_buffer(g_dev, &back);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF0000FFu, 1.0f, 0);
    quad(VB, 100, 100, 200, 200, 0, 0, 0, 0);
    draw_quad(VB); // (no texture: the white diffuse)
    // into the target: the back buffer's picture, shifted 50 pixels right (texels: a linear texture's coordinates)
    wl_d3d8_set_render_target(g_dev, &rt, NULL);
    wl_d3d8_set_texture(g_dev, 0, &back);
    quad(VB + 0x100u, 0, 0, W, H, -50, 0, W - 50, H);
    draw_quad(VB + 0x100u);
    // back: the target over the whole back buffer
    wl_d3d8_set_render_target(g_dev, NULL, NULL);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_texture(g_dev, 0, &rt);
    quad(VB + 0x200u, 0, 0, W, H, 0, 0, W, H);
    draw_quad(VB + 0x200u);
    present();
    ASSERT_PX(200, 150, 0xFFFFFF); // the white square, 50 pixels right
    ASSERT_PX(240, 150, 0xFFFFFF);
    ASSERT_PX(140, 150, 0x0000FF);
    ASSERT_PX(400, 300, 0x0000FF);
    // with no target drawn into, nothing is parked: the guest's memory, as before (drawn as it is: black)
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF00FF00u, 1.0f, 0);
    wl_d3d8_set_texture(g_dev, 0, &back);
    quad(VB + 0x300u, 0, 0, 64, 64, 0, 0, 64, 64);
    draw_quad(VB + 0x300u);
    present();
    ASSERT_PX(32, 32, 0x000000);
    ASSERT_PX(100, 100, 0x00FF00);
    end();
    PASS();
}

// a 2 x 2 swizzled A8R8G8B8 texture, all `argb`
static void flat_texture(uint32_t va, uint32_t argb, WlD3d8Image *im) {
    unsigned i;

    for (i = 0; i < 4; i++) {
        put32(va + 4u * i, argb);
    }
    memset(im, 0, sizeof *im);
    im->key = va + 0x800u;
    im->data_va = va;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

// a texture the guest writes without telling the device (the test title's font cache: new glyphs as they are shown) is
// found changed at its first use of the next frame and made again: drawn with its new texels, from new memory
TEST a_texture_changed_is_made_again_elsewhere(void) {
    WlD3d8Image im;
    WlD3d8DrawStats st;
    const void *first;
    D3d8Texture *t;

    begin();
    flat_texture(TEX, 0xFFFF0000u, &im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    quad(VB, 10, 10, 50, 50, 0, 0, 1, 1);
    draw_quad(VB);
    t = d3d8_texture(g_dev, 0); // (in the frame that drew it: checked already)
    ASSERT(t != NULL);
    first = t->image;
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    put32(TEX, 0xFF00FF00u);
    put32(TEX + 4u, 0xFF00FF00u);
    put32(TEX + 8u, 0xFF00FF00u);
    put32(TEX + 12u, 0xFF00FF00u);
    draw_quad(VB);
    present();
    ASSERT_PX(30, 30, 0x00FF00);
    t = d3d8_texture(g_dev, 0);
    ASSERT(t != NULL && t->valid);
    ASSERT(t->image != first);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.textures_remade);
    end();
    PASS();
}

SUITE(d3d8_haze) {
    RUN_TEST(the_back_buffer_sampled_while_a_target_is_drawn);
    RUN_TEST(a_texture_changed_is_made_again_elsewhere);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_haze);
    GREATEST_MAIN_END();
}
