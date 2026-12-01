// SPDX-License-Identifier: MIT
// A texture's bytes changed between two of its uses in one frame (wave d3d8-4: the test title's font cache writes each
// string's new glyphs with the processor, no Lock, between the strings it draws; the subtitle "Reveille" was drawn
// "Re ei e", its later glyphs from the copy made at the texture's first use in the frame). With the write watch
// (WlD3d8Memory.watch/written, here a page-granular fake of the runtime's) a store is seen at the next draw and the
// bytes are not read when there was none; without it the bytes are hashed at the first use in each frame and, once
// they were found changed, at every draw. Synthetic scenes, drawn by wl/gxsoft.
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

enum { BASE = 0x10000u, ARENA = 0x40000u, PAGES = ARENA / 4096u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x8000u, PAL_TEX = BASE + 0xA000u, PAL = BASE + 0xC000u };

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4];
static WlD3d8Device *g_dev;
// the fake watch: each page's last store's epoch, the epoch now, the looks asked
static uint32_t g_page_epoch[PAGES], g_now, g_looks;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t fake_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    return arena_ptr(NULL, va, bytes) != NULL ? g_now : 0u;
}

static bool fake_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    uint32_t p;

    (void)ctx;
    g_looks++;
    if (stamp == 0 || arena_ptr(NULL, va, bytes) == NULL) {
        return true;
    }
    for (p = (va - BASE) / 4096u; p <= (va - BASE + bytes - 1u) / 4096u; p++) {
        if (g_page_epoch[p] > stamp) {
            return true;
        }
    }
    return false;
}

static void put32(uint32_t va, uint32_t v) {
    wl_wr_le32(g_arena + (va - BASE), v);
}

// a store the watch sees (the guest's, through the MMU)
static void store32(uint32_t va, uint32_t v) {
    put32(va, v);
    g_page_epoch[(va - BASE) / 4096u] = ++g_now;
}

static void putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put32(va, u);
}

static void begin(bool watch) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    memset(g_page_epoch, 0, sizeof g_page_epoch);
    g_now = 1;
    g_looks = 0;
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    if (watch) {
        cfg.mem.watch = fake_watch;
        cfg.mem.written = fake_written;
    }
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

// a white quad (x0, y0)-(x1, y1) as a strip, the whole texture on it, drawn (its vertices at VB + 0x200 * slot)
static void draw_at(unsigned slot, float x0, float y0, float x1, float y1) {
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    uint32_t va = VB + 0x200u * slot, at = va;
    unsigned k;

    for (k = 0; k < 4; k++, at += 28u) {
        putf(at, v[k][0]);
        putf(at + 4, v[k][1]);
        putf(at + 8, 0.5f * 16777215.0f);
        putf(at + 12, 1.0f);
        put32(at + 16, 0xFFFFFFFFu);
        putf(at + 20, v[k][2]);
        putf(at + 24, v[k][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

// a 2 x 2 swizzled A8R8G8B8 texture at TEX (as the test title's font cache: its header stays, its texels are rewritten)
static void font_texture(WlD3d8Image *im) {
    memset(im, 0, sizeof *im);
    im->key = TEX + 0x1800u;
    im->data_va = TEX;
    im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 1u << 20 | 1u << 24;
}

static void fill(uint32_t argb, bool seen) {
    unsigned i;

    for (i = 0; i < 4; i++) {
        if (seen) {
            store32(TEX + 4u * i, argb);
        } else {
            put32(TEX + 4u * i, argb);
        }
    }
}

// Under the watch: the glyphs written between two strings of one frame are drawn by the second
TEST a_store_between_two_draws_of_a_frame_is_drawn(void) {
    WlD3d8Image im;
    WlD3d8DrawStats st;

    begin(true);
    fill(0xFFFF0000u, true);
    font_texture(&im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    draw_at(0, 10, 10, 50, 50);
    fill(0xFF00FF00u, true);
    draw_at(1, 60, 10, 100, 50);
    fill(0xFF0000FFu, true);
    draw_at(2, 110, 10, 150, 50);
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    ASSERT_PX(80, 30, 0x00FF00);
    ASSERT_PX(130, 30, 0x0000FF);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(2u, st.textures_remade);
    ASSERT_EQ(2u, st.textures_remade_in_frame);
    end();
    PASS();
}

// Under the watch: no store, no read of the bytes (frame after frame); a store outside its pages reads nothing either
TEST the_watch_answers_without_reading_the_bytes(void) {
    WlD3d8Image im;
    WlD3d8DrawStats st;
    uint32_t checked;
    unsigned f;

    begin(true);
    fill(0xFFFF0000u, true);
    font_texture(&im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    draw_at(0, 10, 10, 50, 50);
    present();
    wl_d3d8_draw_stats(g_dev, &st);
    checked = st.textures_checked;
    for (f = 0; f < 3; f++) {
        draw_at(0, 10, 10, 50, 50);
        store32(VB + 0x3000u, f); // (another page)
        draw_at(1, 60, 10, 100, 50);
        present();
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(checked, st.textures_checked);
    ASSERT_EQ(6u, st.textures_watched);
    ASSERT_EQ(6u, g_looks);
    ASSERT_PX(80, 30, 0xFF0000);
    // a store to its page with the same bytes: read, the same, not made again
    store32(TEX, 0xFFFF0000u);
    draw_at(0, 10, 10, 50, 50);
    present();
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(checked + 1u, st.textures_checked);
    ASSERT_EQ(0u, st.textures_remade);
    end();
    PASS();
}

// Without the watch: a change is found at the next frame's first use; after it, at every draw for a while
TEST without_the_watch_a_changed_texture_is_checked_at_every_draw(void) {
    WlD3d8Image im;
    WlD3d8DrawStats st;

    begin(false);
    fill(0xFFFF0000u, false);
    font_texture(&im);
    wl_d3d8_set_texture(g_dev, 0, &im);
    draw_at(0, 10, 10, 50, 50);
    fill(0xFF00FF00u, false);
    draw_at(1, 60, 10, 100, 50);
    present();
    ASSERT_PX(80, 30, 0xFF0000); // (once a frame: not seen in the frame it was first made)
    draw_at(0, 10, 10, 50, 50);
    fill(0xFF0000FFu, false);
    draw_at(1, 60, 10, 100, 50);
    present();
    ASSERT_PX(30, 30, 0x00FF00);
    ASSERT_PX(80, 30, 0x0000FF);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(2u, st.textures_remade);
    ASSERT_EQ(1u, st.textures_remade_in_frame);
    ASSERT_EQ(0u, st.textures_watched);
    end();
    PASS();
}

// A palette's change between two draws is seen through the watch as the texels' are
TEST a_palette_stored_to_between_two_draws_is_drawn(void) {
    WlD3d8Image im;
    unsigned i;

    begin(true);
    for (i = 0; i < 4; i++) {
        g_arena[PAL_TEX - BASE + i] = 1; // (P8: every texel entry 1)
    }
    store32(PAL + 4u, 0xFFFF0000u);
    memset(&im, 0, sizeof im);
    im.key = PAL_TEX + 0x800u;
    im.data_va = PAL_TEX;
    im.format = 0x2u << 4 | 0x0Bu << 8 | 1u << 16 | 1u << 20 | 1u << 24;
    im.palette_va = PAL;
    im.palette_size = 256;
    wl_d3d8_set_texture(g_dev, 0, &im);
    draw_at(0, 10, 10, 50, 50);
    store32(PAL + 4u, 0xFF00FF00u);
    draw_at(1, 60, 10, 100, 50);
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    ASSERT_PX(80, 30, 0x00FF00);
    end();
    PASS();
}

SUITE(d3d8_glyph) {
    RUN_TEST(a_store_between_two_draws_of_a_frame_is_drawn);
    RUN_TEST(the_watch_answers_without_reading_the_bytes);
    RUN_TEST(without_the_watch_a_changed_texture_is_checked_at_every_draw);
    RUN_TEST(a_palette_stored_to_between_two_draws_is_drawn);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_glyph);
    GREATEST_MAIN_END();
}
