// SPDX-License-Identifier: MIT
// A texture made again many times a frame (the test title's font cache: a glyph written between two draws of a string) is never
// given an address one of its earlier copies had in the last frames (xbox/d3d8/device/memory.c d3d8_mem_old_copy).
// With the old copies retired and given back as soon as GX was past them, the copies took turns at two addresses, and
// an emulator's texture cache that knows a texture by its address and a sample of its texels (Dolphin's by default)
// showed the copy of two glyphs before when the glyphs written since missed its samples: "Re ei e" for "Reveille" in
// a10's cryo room. The host's GX passes every fence at once, as an emulator's GX that keeps up does. Synthetic scenes,
// drawn by wl/gxsoft.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x40000u, PAGES = ARENA / 4096u, W = 640, H = 480 };
// a 128 x 128 swizzled A4R4G4B4 texture (32 KB: the font cache's shape) and the vertices
enum { VB = BASE + 0x1000u, TEX = BASE + 0x10000u, TEX_BYTES = 128u * 128u * 2u, VERSIONS = 24 };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static uint8_t g_frame[W * H * 4];
static WlD3d8Device *g_dev;
static uint32_t g_page_epoch[PAGES], g_now;
static unsigned g_emu_count, g_emu_stale; // (the emulator's cache below: its entries, the copies it showed stale)

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

// the write watch (a page-granular fake of the runtime's, as test_d3d8_glyph.c's)
static uint32_t fake_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    return arena_ptr(NULL, va, bytes) != NULL ? g_now : 0u;
}

static bool fake_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    uint32_t p;

    (void)ctx;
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

static void put16(uint32_t va, uint16_t v) {
    wl_wr_le16(g_arena + (va - BASE), v);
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

    g_emu_count = g_emu_stale = 0;
    g_arena = calloc(1, ARENA);
    g_gpu = aligned_alloc(32, 1u << 20);
    memset(g_page_epoch, 0, sizeof g_page_epoch);
    g_now = 1;
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_set_stalled(false);
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.mem.watch = fake_watch;
    cfg.mem.written = fake_written;
    cfg.arena = g_gpu;
    cfg.arena_bytes = 1u << 20;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    // (stage 0: the texture's colour and alpha, blended over the clear)
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 2);   // SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 2);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MINFILTER, 1); // POINT
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MAGFILTER, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302u);  // D3DBLEND_SRCALPHA
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303u); // D3DBLEND_INVSRCALPHA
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

static void present(void) {
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

static uint32_t px(int x, int y) {
    const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

// the Xbox's swizzled offset of texel (x, y) of a 128 x 128 texture: x and y bits interleaved, x first
static uint32_t swizzle(uint32_t x, uint32_t y) {
    uint32_t o = 0, b;

    for (b = 0; b < 7u; b++) {
        o |= ((x >> b) & 1u) << (2u * b) | ((y >> b) & 1u) << (2u * b + 1u);
    }
    return o;
}

// glyph g: an opaque white 6 x 8 block, two to each 32 columns (x 6 and 18 of them: clear of the texels an emulator
// samples, below), eight to a row, stored as the guest stores it (the watch sees it)
static void glyph_at(unsigned g, uint32_t *gx, uint32_t *gy) {
    *gx = 32u * ((g % 8u) / 2u) + (g & 1u ? 18u : 6u);
    *gy = 8u + 12u * (g / 8u);
}
static void write_glyph(unsigned g) {
    uint32_t gx, gy, x, y;

    glyph_at(g, &gx, &gy);
    for (y = gy; y < gy + 8u; y++) {
        for (x = gx; x < gx + 6u; x++) {
            put16(TEX + 2u * swizzle(x, y), 0xFFFFu);
        }
    }
    g_page_epoch[(TEX - BASE) / 4096u + 2u * swizzle(gx, gy) / 4096u] = ++g_now;
    for (x = 0; x < TEX_BYTES; x += 4096u) {
        g_page_epoch[(TEX + x - BASE) / 4096u] = g_now; // (the page granular watch: any of the cache's pages)
    }
}

static void use_texture(void) {
    WlD3d8Image im;

    memset(&im, 0, sizeof im);
    im.key = 0x1000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x04u << 8 | 1u << 16 | 7u << 20 | 7u << 24; // 2D, A4R4G4B4 swizzled, 128 x 128
    wl_d3d8_set_texture(g_dev, 0, &im);
}

enum { FVF_RHW = 0x004 | 0x040 | 0x100 }; // XYZRHW, DIFFUSE, TEX1: 28 bytes

// glyph g's texels drawn 4 times their size at (sx, sy): a quad as a fan, normalized coordinates (the texture is
// swizzled), as the test title draws a glyph (Begin(D3DPT_TRIANGLEFAN), four vertices)
static void draw_glyph(unsigned g, float sx, float sy) {
    uint32_t gx, gy, va = VB + 0x80u * (g % 32u), at = va;
    unsigned k;

    glyph_at(g, &gx, &gy);
    const float u0 = (float)gx / 128.0f, v0 = (float)gy / 128.0f, u1 = (float)(gx + 6u) / 128.0f,
                v1 = (float)(gy + 8u) / 128.0f;
    const float v[4][4] = {{sx, sy, u0, v0}, {sx + 24, sy, u1, v0}, {sx + 24, sy + 32, u1, v1}, {sx, sy + 32, u0, v1}};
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
    wl_d3d8_draw_vertices_up(g_dev, 7, 4, va, 28);
}

// An emulator's texture cache as Dolphin's is by default: a texture known by its address and a hash of 128 of its
// eight-byte words (one every 256 bytes of GX's copy: the first row of every eighth 4 x 4 tile, texels x 0..3 of
// each 32 columns); a copy at an address whose last copy had the same sample but other bytes is shown as that one
typedef struct EmuEntry {
    const void *p;
    uint32_t sample, all;
} EmuEntry;
static EmuEntry g_emu[256];

static uint32_t fnv(uint32_t h, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

static void emulator_loads(const D3d8Texture *t) {
    const uint8_t *img = t->image;
    uint32_t sample = 2166136261u, all = fnv(2166136261u, img, TEX_BYTES), k;
    unsigned i;

    for (k = 0; k < 128u; k++) {
        sample = fnv(sample, img + 256u * k, 8u);
    }
    for (i = 0; i < g_emu_count; i++) {
        if (g_emu[i].p == t->image) {
            g_emu_stale += g_emu[i].sample == sample && g_emu[i].all != all;
            g_emu[i].sample = sample;
            g_emu[i].all = all;
            return;
        }
    }
    if (g_emu_count < 256u) {
        g_emu[g_emu_count].p = t->image;
        g_emu[g_emu_count].sample = sample;
        g_emu[g_emu_count++].all = all;
    }
}

static const D3d8Texture *cached(void) {
    unsigned i;

    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        if (g_dev->cache[i].valid && g_dev->cache[i].key == 0x1000u) {
            return &g_dev->cache[i];
        }
    }
    return NULL;
}

// a frame of VERSIONS glyphs, each written just before its draw (a copy made again at each draw after the first);
// the copies' addresses into at[]
static void string_frame(const void **at) {
    unsigned g;

    wl_d3d8_clear(g_dev, 0, NULL, 1u, 0xFF000000u, 1.0f, 0);
    use_texture();
    for (g = 0; g < VERSIONS; g++) {
        write_glyph(g);
        draw_glyph(g, 20.0f + 26.0f * (float)(g % 16u), 100.0f + 40.0f * (float)(g / 16u));
        at[g] = cached() != NULL ? cached()->image : NULL;
        if (cached() != NULL) {
            emulator_loads(cached());
        }
    }
    present();
}

static bool all_drawn(void) {
    unsigned g;

    for (g = 0; g < VERSIONS; g++) {
        if (px(20 + 26 * (int)(g % 16u) + 12, 100 + 40 * (int)(g / 16u) + 16) != 0xFFFFFF) {
            fprintf(stderr, "glyph %u not drawn\n", g);
            return false;
        }
    }
    return true;
}

// Each copy made again within a frame takes an address no earlier copy had
TEST copies_made_again_never_take_an_earlier_copys_address(void) {
    const void *at[VERSIONS];
    WlD3d8MemoryStats ms;
    unsigned i, j;

    begin();
    string_frame(at);
    ASSERT(all_drawn());
    for (i = 0; i < VERSIONS; i++) {
        ASSERT(at[i] != NULL);
        for (j = 0; j < i; j++) {
            if (at[i] == at[j]) {
                fprintf(stderr, "copy %u at copy %u's address\n", i, j);
                FAIL();
            }
        }
    }
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT(ms.readdressed > 0u); // (the old copies given back at once, GX past them: passed over)
    ASSERT_EQ(0u, ms.readdress_kept);
    ASSERT_EQ(0u, g_emu_stale); // (an emulator's cache by address and sample shows every copy)
    end();
    PASS();
}

// The way before (the switch d3d8sameaddr): the copies take turns at two addresses
TEST with_the_switch_off_the_copies_take_turns_at_two_addresses(void) {
    const void *at[VERSIONS];
    WlD3d8MemoryStats ms;
    unsigned i;

    begin();
    wl_d3d8_set_new_address(g_dev, false);
    string_frame(at);
    ASSERT(all_drawn()); // (GX's own cache invalidated: the console and wl/gxsoft draw it right either way)
    for (i = 2; i < VERSIONS; i++) {
        ASSERT_EQ(at[i - 2], at[i]);
    }
    // (an emulator's cache by address and sample shows the copy of two glyphs before for nearly every one: "Re ei e")
    ASSERT(g_emu_stale >= VERSIONS - 4u);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.readdressed);
    end();
    PASS();
}

// An old copy's address is kept from the texture's copies for a while only: frames later it is free for them again
TEST an_old_copys_address_is_kept_for_a_while_only(void) {
    const void *at[VERSIONS], *again[VERSIONS];
    unsigned f, i;
    bool reused = false;

    begin();
    string_frame(at);
    for (f = 0; f < 120u; f++) {
        present(); // (no use of the texture: its old copies' frames pass)
    }
    memset(g_arena + (TEX - BASE), 0, TEX_BYTES);
    string_frame(again);
    ASSERT(all_drawn());
    for (i = 0; i < VERSIONS; i++) {
        reused |= again[i] == at[0] || again[i] == at[1];
    }
    ASSERT(reused); // (the arena's first pieces taken again)
    end();
    PASS();
}

// A texture made again, given back (for room, or released) and made anew: its new copy is kept from its old copies'
// addresses too
TEST a_texture_given_back_and_made_anew_keeps_off_its_old_copies(void) {
    const void *at[VERSIONS];
    const D3d8Texture *t;
    unsigned i;

    begin();
    string_frame(at);
    d3d8_textures_forget(g_dev, 0x1000u);
    ASSERT(cached() == NULL);
    write_glyph(VERSIONS);
    wl_d3d8_clear(g_dev, 0, NULL, 1u, 0xFF000000u, 1.0f, 0);
    use_texture();
    draw_glyph(VERSIONS, 20.0f, 300.0f);
    t = cached();
    ASSERT(t != NULL);
    for (i = 0; i < VERSIONS; i++) {
        ASSERT(t->image != at[i]);
    }
    present();
    ASSERT_EQ(0xFFFFFFu, px(32, 316));
    end();
    PASS();
}

SUITE(d3d8_readdress) {
    RUN_TEST(copies_made_again_never_take_an_earlier_copys_address);
    RUN_TEST(with_the_switch_off_the_copies_take_turns_at_two_addresses);
    RUN_TEST(an_old_copys_address_is_kept_for_a_while_only);
    RUN_TEST(a_texture_given_back_and_made_anew_keeps_off_its_old_copies);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_readdress);
    GREATEST_MAIN_END();
}
