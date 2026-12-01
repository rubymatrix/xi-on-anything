// SPDX-License-Identifier: MIT
// xi texfirst S0 (2026-11-23): the textures' census (wl_d3d8_texture_census): one texture of each format drawn gives its
// GX copy's count and KB; the arena's KB by owner add up to what it has given out; a DXT3 whose alpha is 0xF everywhere
// is counted as one of one alpha value, one whose alpha varies is not; A8R8G8B8 textures' colours and alpha classes
// and grey texels apart (wl_d3d8_set_texcensus); duplicates (the same bytes at two addresses); a P8's TLUT owned as one;
// the makes' KB and time (WlD3d8DrawStats.textures_made_kb, make_us). Synthetic textures, drawn by wl/gxsoft.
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

enum { BASE = 0x10000u, ARENA = 0x200000u, GPU = 2u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x20000u, SLOT = 0x8000u }; // (a texture every 32 KB from TEX)
enum { PAL = TEX + 16u * SLOT, P8 = 0x0B };                         // (the P8's palette: 256 colours)

static uint8_t *g_arena;
static uint8_t *g_gpu;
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
    wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x100);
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

static uint32_t rhw_vertex(uint32_t va, float x, float y, float u, float v) {
    putf(va, x);
    putf(va + 4, y);
    putf(va + 8, 0.5f * 16777215.0f);
    putf(va + 12, 1.0f);
    put32(va + 16, 0xFFFFFFFFu);
    putf(va + 20, u);
    putf(va + 24, v);
    return va + 28u;
}

// texture `slot` (64 x 64, its format field `f`, its bytes written by the caller) drawn as a quad
static void draw_slot(unsigned slot, uint32_t f) {
    WlD3d8Image im;
    uint32_t va;
    float x = 10.0f + (float)(slot % 8u) * 70.0f, y = 10.0f + (float)(slot / 8u) * 70.0f;

    memset(&im, 0, sizeof im);
    im.key = 0x5000u + slot;
    im.data_va = TEX + slot * SLOT;
    im.format = 0x2u << 4 | f << 8 | 1u << 16 | 6u << 20 | 6u << 24;
    if (f == P8) {
        im.palette_va = PAL;
        im.palette_size = 256u;
    }
    wl_d3d8_set_texture(g_dev, 0, &im);
    va = rhw_vertex(VB, x, y, 0, 0);
    va = rhw_vertex(va, x + 64, y, 1, 0);
    va = rhw_vertex(va, x, y + 64, 0, 1);
    (void)rhw_vertex(va, x + 64, y + 64, 1, 1);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
}

// a 64 x 64 texture's 4096 texels of 4, 2 or 1 bytes
static void fill(unsigned slot, unsigned bpp, uint32_t (*texel)(unsigned i)) {
    unsigned i, k;

    for (i = 0; i < 64u * 64u; i++) {
        uint32_t v = texel(i);

        for (k = 0; k < bpp; k++) {
            g_arena[TEX + slot * SLOT - BASE + i * bpp + k] = (uint8_t)(v >> (8u * k));
        }
    }
}

// DXT blocks (16 x 16 of them): DXT3's alpha nibbles all `a` (a < 0: each block's own value, varying), or DXT1's
static void fill_dxt(unsigned slot, bool dxt1, int a) {
    uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
    unsigned b, k;

    for (b = 0; b < 256u; b++) {
        uint8_t *c = p;

        if (!dxt1) {
            for (k = 0; k < 8u; k++) {
                unsigned v = a >= 0 ? (unsigned)a : (b + k) & 15u;

                p[k] = (uint8_t)(v << 4 | v);
            }
            c = p + 8;
        }
        wl_wr_le16(c, 0xF800u);     // (red)
        wl_wr_le16(c + 2, 0x001Fu); // (blue: four-colour)
        c[4] = c[5] = c[6] = c[7] = 0x1Bu;
        p += dxt1 ? 8 : 16;
    }
}

static uint32_t two_colours(unsigned i) {
    return i & 1u ? 0xFFFF0000u : 0xFF00FF00u;
}

static uint32_t grey_half(unsigned i) {
    uint32_t g = i & 0xFFu;
    return 0x80000000u | g << 16 | g << 8 | g;
}

static uint32_t many_5a3(unsigned i) {
    return (i & 1u ? 0x24000000u : 0xFF000000u) | (i * 2654435761u >> 8);
}

static uint32_t half16(unsigned i) {
    return 0x8000u | (i & 0x7FFFu);
}

static uint32_t grey8(unsigned i) {
    return i & 0xFFu;
}

// a P8's palette: 256 colours of their own, opaque
static void palette(void) {
    unsigned i;

    for (i = 0; i < 256u; i++) {
        put32(PAL + 4u * i, 0xFF000000u | i * 0x010307u);
    }
}

// the entry holding the texture whose key is `key` (draw_slot's 0x5000 + slot), NULL: none
static const D3d8Texture *entry_of(uint32_t key) {
    unsigned i;

    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        if (g_dev->cache[i].valid && g_dev->cache[i].key == key) {
            return &g_dev->cache[i];
        }
    }
    return NULL;
}

// the arena's owner of the piece at p (memory.c d3d8_mem_set_owner), 0xFF: not one of its pieces
static unsigned owner_of(const void *p) {
    const D3d8Arena *a = &g_dev->memory.arena;
    uint32_t i = d3d8_arena_piece(a, p);

    return i < a->count && a->owners != NULL ? a->owners[i] : 0xFFu;
}

TEST one_texture_of_each_format_counted(void) {
    WlD3d8TexCensus c;
    WlD3d8MemoryStats ms;
    WlD3d8DrawStats d;
    const D3d8Texture *pt;
    uint32_t sum = 0, k;

    wl_d3d8_set_texcensus(true);
    wl_d3d8_set_dxtalpha_old(false);
    begin();
    fill(0, 4, two_colours);      // A8R8G8B8: 2 colours, opaque
    fill(1, 4, grey_half);        // A8R8G8B8: grey, alpha 0x80 (not one of RGB5A3's)
    fill(2, 4, many_5a3);         // A8R8G8B8: many colours, alpha 0xFF and 0x24 (both RGB5A3's)
    fill(3, 4, two_colours);      // ... the same bytes as slot 0: a duplicate
    fill(4, 2, half16);           // R5G6B5
    fill(5, 2, half16);           // A1R5G5B5
    fill(6, 1, grey8);            // L8
    fill(7, 2, half16);           // A8L8
    fill_dxt(8, true, 0);         // DXT1
    fill_dxt(9, false, -1);       // DXT3, its alpha varying
    fill_dxt(10, false, 15);      // DXT3, alpha 0xF everywhere
    fill(11, 4, grey_half);       // X8R8G8B8 below: grey, its alpha read as 0xFF (an I8 candidate)
    fill(12, 1, grey8);           // P8: indices
    palette();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u, 1.0f, 0);
    draw_slot(0, 0x06);
    draw_slot(1, 0x06);
    draw_slot(2, 0x06);
    draw_slot(3, 0x06);
    draw_slot(4, 0x05);
    draw_slot(5, 0x02);
    draw_slot(6, 0x00);
    draw_slot(7, 0x1A);
    draw_slot(8, 0x0C);
    draw_slot(9, 0x0E);
    draw_slot(10, 0x0E);
    draw_slot(11, 0x07); // (X8R8G8B8)
    draw_slot(12, P8);
    wl_d3d8_present(g_dev);
    wl_d3d8_texture_census(g_dev, &c);
    ASSERT_EQ(13u, c.live);
    ASSERT_EQ(5u, c.count[WL_D3D8_TC_RGBA8]);
    ASSERT_EQ(80u, c.kb[WL_D3D8_TC_RGBA8]);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_RGB565]);
    ASSERT_EQ(8u, c.kb[WL_D3D8_TC_RGB565]);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_RGB5A3]);
    ASSERT_EQ(8u, c.kb[WL_D3D8_TC_RGB5A3]);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_I8]);
    ASSERT_EQ(4u, c.kb[WL_D3D8_TC_I8]);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_IA8]);
    ASSERT_EQ(8u, c.kb[WL_D3D8_TC_IA8]);
    ASSERT_EQ(2u, c.count[WL_D3D8_TC_CMPR]); // (DXT1, and the DXT3 of alpha 0xF: no plane)
    ASSERT_EQ(4u, c.kb[WL_D3D8_TC_CMPR]);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_CMPR_I4]);
    ASSERT_EQ(2u, c.kb[WL_D3D8_TC_CMPR_I4]);
    ASSERT_EQ(2u, c.i4_kb);
    ASSERT_EQ(1u, c.count[WL_D3D8_TC_C8]);
    ASSERT_EQ(4u, c.kb[WL_D3D8_TC_C8]); // (its 4 KB of indices and its TLUT's 512 bytes)
    ASSERT_EQ(80u + 8u + 8u + 4u + 8u + 4u + 2u + 2u + 4u, c.live_kb);
    // the DXT3 of one alpha flagged (drawn with no plane), the varying one not
    ASSERT_EQ(1u, c.alpha_const);
    ASSERT_EQ(1u, c.alpha_none);
    ASSERT_EQ(0u, c.alpha_tile);
    ASSERT_EQ(0u, c.alpha_const_i4_kb);
    // the A8R8G8B8 ones measured: 2 colours opaque (twice), grey with alpha 0x80, many colours of RGB5A3's alphas, and
    // grey as X8R8G8B8 (alpha read 0xFF). Grey counted apart from the alpha: the opaque grey one is alpha FF and grey
    ASSERT_EQ(5u, c.rgba8_measured);
    ASSERT_EQ(2u, c.rgba8_colours[D3D8_CENSUS_COLOURS_16]);
    ASSERT_EQ(2u, c.rgba8_colours[D3D8_CENSUS_COLOURS_256]); // (the grey ramps: 256 values each)
    ASSERT_EQ(1u, c.rgba8_colours[D3D8_CENSUS_COLOURS_MORE]);
    ASSERT_EQ(3u, c.rgba8_alpha[D3D8_CENSUS_ALPHA_FF]); // (the two-colour pair, X8R8G8B8's grey)
    ASSERT_EQ(1u, c.rgba8_alpha[D3D8_CENSUS_ALPHA_5A3]);
    ASSERT_EQ(1u, c.rgba8_alpha[D3D8_CENSUS_ALPHA_OTHER]); // (grey of alpha 0x80)
    ASSERT_EQ(2u, c.rgba8_grey);
    ASSERT_EQ(1u, c.rgba8_grey_ff);
    // slot 3: slot 0's bytes
    ASSERT_EQ(1u, c.dup);
    ASSERT_EQ(16u, c.dup_kb);
    // the arena by owner: the textures' copies, the draws' scratch; adding up to what it gave out
    wl_d3d8_memory_stats(g_dev, &ms);
    for (k = 0; k < WL_D3D8_OWNER_COUNT; k++) {
        sum += c.owner_kb[k];
    }
    fprintf(stderr, "arena %u KB given out; by owner: textures %u, scratch %u, the sum %u\n", (unsigned)(ms.used >> 10),
            (unsigned)c.owner_kb[WL_D3D8_OWNER_TEXTURE], (unsigned)c.owner_kb[WL_D3D8_OWNER_SCRATCH], (unsigned)sum);
    ASSERT(sum <= ms.used >> 10 && sum + WL_D3D8_OWNER_COUNT >= ms.used >> 10);
    ASSERT_EQ(c.live_kb, c.owner_kb[WL_D3D8_OWNER_TEXTURE]); // (the TLUT's 512 bytes below a KB)
    ASSERT_EQ(0u, c.owner_kb[WL_D3D8_OWNER_TARGET] + c.owner_kb[WL_D3D8_OWNER_PARK]);
    // the P8's pieces: its indices a texture's, its TLUT a TLUT's
    pt = entry_of(0x5000u + 12u);
    ASSERT(pt != NULL && pt->tlut_entries != NULL);
    ASSERT_EQ((unsigned)WL_D3D8_OWNER_TEXTURE, owner_of(pt->image));
    ASSERT_EQ((unsigned)WL_D3D8_OWNER_TLUT, owner_of(pt->tlut_entries));
    // the makes' KB
    wl_d3d8_draw_stats(g_dev, &d);
    ASSERT_EQ(13u, d.textures_made);
    ASSERT_EQ(c.live_kb, d.textures_made_kb);
    end();
    wl_d3d8_set_texcensus(false);
    PASS();
}

// With the switch dxtalphaold the DXT3 of alpha 0xF keeps a plane of its own, counted with its I4's KB. Its alpha is
// looked at only with the census on (the make's cost as before otherwise): one of one alpha then, none without
static int dxt3_with_plane(bool census) {
    WlD3d8TexCensus c;

    wl_d3d8_set_texcensus(census);
    wl_d3d8_set_dxtalpha_old(true);
    begin();
    fill_dxt(0, false, 15);
    fill_dxt(1, false, -1);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u, 1.0f, 0);
    draw_slot(0, 0x0E);
    draw_slot(1, 0x0E);
    wl_d3d8_present(g_dev);
    wl_d3d8_texture_census(g_dev, &c);
    ASSERT_EQ(2u, c.count[WL_D3D8_TC_CMPR_I4]);
    ASSERT_EQ(4u, c.i4_kb);
    ASSERT_EQ(census ? 1u : 0u, c.alpha_const);
    ASSERT_EQ(census ? 2u : 0u, c.alpha_const_i4_kb);
    ASSERT_EQ(0u, c.alpha_none + c.alpha_tile);
    ASSERT_EQ(0u, c.rgba8_measured); // (no A8R8G8B8)
    end();
    wl_d3d8_set_dxtalpha_old(false);
    wl_d3d8_set_texcensus(false);
    PASS();
}

TEST a_dxt3_of_one_alpha_with_its_plane(void) {
    CHECK_CALL(dxt3_with_plane(false));
    CHECK_CALL(dxt3_with_plane(true));
    PASS();
}

SUITE(d3d8_texcensus_suite) {
    RUN_TEST(one_texture_of_each_format_counted);
    RUN_TEST(a_dxt3_of_one_alpha_with_its_plane);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_texcensus_suite);
    GREATEST_MAIN_END();
}
