// SPDX-License-Identifier: MIT
// xi texfirst S2 (2026-11-23): a DXT3 or DXT5 texture whose alpha is one value in every texel drawn without an I4 plane
// of its own: none for 0xF (CMPR's alpha, 255), the device's shared 8x8 tile of the value for another. The scenes are
// drawn twice, with the switch dxtalphaold (a plane each, as before) and without, and must give the same pixels: an
// opaque DXT3, one of alpha 0x8 blended, a DXT3 of varying alpha and DXT5s (one of one value, one whose six-alpha
// blocks' indices 6 and 7 make 0 and 255 beside the endpoints, one varying) blended over a background, and the alpha
// test at ALPHAREF 0x80 over textures of alpha 0x8 and 0x7. Opaque DXT3s whose colour blocks have c0 < c1 and c0 == c1
// (CMPR's converter makes them four-colour, opaque, xbox_tex.c: else a texel of index 3 would read alpha 0). Textures
// with mip levels: one of alpha 0x8 keeps its plane (the tile has no levels), an opaque one has none, an 8 x 8 whose
// levels 2 x 2 and 1 x 1 are smaller than their blocks (the blocks' other texels, alpha 0, not looked at), and one whose
// last level's alpha differs keeps its plane. The arena holds less by the planes not made. With the switch the
// one-alpha textures are not looked for (the census off): the makes cost what they did.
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

enum { BASE = 0x10000u, ARENA = 0x100000u, GPU = 1u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x20000u, SLOT = 0x2000u }; // (a 64 x 64 DXT3/5 is 4 KB)
enum { PLANE = 64u * 64u / 2u };                                    // (its I4 plane's bytes)

static uint8_t *g_arena;
static uint8_t *g_gpu;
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

static uint32_t px(int x, int y) {
    const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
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

// a colour block: endpoints c0 and c1, each row's texels indices 0, 1, 2, 3
static void colour_block2(uint8_t *c, uint16_t c0, uint16_t c1) {
    wl_wr_le16(c, c0);
    wl_wr_le16(c + 2, c1);
    c[4] = c[5] = c[6] = c[7] = 0xE4u;
}

// red and blue, four-colour (c0 > c1)
static void colour_block(uint8_t *c) {
    colour_block2(c, 0xF800u, 0x001Fu);
}

// a DXT3 of 16 x 16 blocks: every alpha nibble `a`, or (a < 0) varying from texel to texel
static void dxt3(unsigned slot, int a) {
    uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
    unsigned b, k;

    for (b = 0; b < 256u; b++, p += 16) {
        for (k = 0; k < 8u; k++) {
            unsigned lo = a >= 0 ? (unsigned)a : (b + 2u * k) & 15u, hi = a >= 0 ? (unsigned)a : (b + 2u * k + 7u) & 15u;

            p[k] = (uint8_t)(hi << 4 | lo);
        }
        colour_block(p + 8);
    }
}

// a DXT5 of 16 x 16 blocks: endpoints a0, a1 and every texel's 3-bit index `index` (index < 0: varying)
static void dxt5(unsigned slot, unsigned a0, unsigned a1, int index) {
    uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
    unsigned b, k;

    for (b = 0; b < 256u; b++, p += 16) {
        uint64_t bits = 0;

        for (k = 0; k < 16u; k++) {
            bits |= (uint64_t)(index >= 0 ? (unsigned)index : (b + k) & 7u) << (3u * k);
        }
        p[0] = (uint8_t)a0;
        p[1] = (uint8_t)a1;
        for (k = 0; k < 6u; k++) {
            p[2 + k] = (uint8_t)(bits >> (8u * k));
        }
        colour_block(p + 8);
    }
}

// an opaque DXT3 (every alpha nibble 0xF) whose colour blocks are c0, c1
static void dxt3_colours(unsigned slot, uint16_t c0, uint16_t c1) {
    uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
    unsigned b;

    for (b = 0; b < 256u; b++, p += 16) {
        memset(p, 0xFF, 8);
        colour_block2(p + 8, c0, c1);
    }
}

// a DXT3 of 2^lg x 2^lg and `levels` levels: every texel's alpha nibble `a`, the last level's `last`; a block's texels
// past its level's edge (2 x 2, 1 x 1) alpha 0
static void dxt3_mips(unsigned slot, unsigned lg, unsigned levels, unsigned a, unsigned last) {
    uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
    unsigned l, lw, bx, by, k;

    for (l = 0, lw = 1u << lg; l < levels; l++, lw = lw > 1u ? lw / 2u : 1u) {
        unsigned cols = (lw + 3u) / 4u, v = l + 1u == levels ? last : a;

        for (by = 0; by < cols; by++) {
            for (bx = 0; bx < cols; bx++, p += 16) {
                memset(p, 0, 8);
                for (k = 0; k < 16u; k++) {
                    bool in = bx * 4u + (k & 3u) < lw && by * 4u + (k >> 2) < lw;

                    p[k / 2u] |= (uint8_t)((in ? v : 0u) << (k & 1u ? 4 : 0));
                }
                colour_block(p + 8);
            }
        }
    }
}

static void draw_slot_mips(unsigned slot, uint32_t f, unsigned lg, unsigned levels, float x, float y) {
    WlD3d8Image im;
    uint32_t va;

    memset(&im, 0, sizeof im);
    im.key = 0x6000u + slot;
    im.data_va = TEX + slot * SLOT;
    im.format = 0x2u << 4 | f << 8 | levels << 16 | lg << 20 | lg << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    va = rhw_vertex(VB, x, y, 0, 0);
    va = rhw_vertex(va, x + 64, y, 1, 0);
    va = rhw_vertex(va, x, y + 64, 0, 1);
    (void)rhw_vertex(va, x + 64, y + 64, 1, 1);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
}

static void draw_slot(unsigned slot, uint32_t f, float x, float y) {
    draw_slot_mips(slot, f, 6, 1, x, y);
}

enum { DXT3 = 0x0E, DXT5 = 0x0F };

// the scenes: blended (SRCALPHA, INVSRCALPHA over grey), then the alpha test at 0x80 (GREATEREQUAL); the frame kept
// in `frame`, the arena's bytes given out and the census
static void scenes(bool old, uint8_t *frame, uint32_t *used, WlD3d8TexCensus *c) {
    WlD3d8MemoryStats ms;

    wl_d3d8_set_dxtalpha_old(old);
    begin();
    dxt3(0, 15);        // opaque
    dxt3(1, 8);         // alpha 0x88
    dxt3(2, -1);        // varying
    dxt5(3, 0x80, 0x80, 0); // one value: a0 == a1, six-alpha mode, index 0
    dxt5(4, 0x80, 0x80, -1); // a0 == a1, but indices 6 and 7: 0 and 255
    dxt5(5, 0xFF, 0x00, -1); // eight-alpha, varying
    dxt3(6, 7);         // alpha 0x77
    dxt3_colours(7, 0x001Fu, 0xF800u); // opaque, c0 < c1 (index 3 a colour, not transparent)
    dxt3_colours(8, 0x07E0u, 0x07E0u); // opaque, c0 == c1
    dxt3_mips(9, 3, 4, 15, 15);        // opaque, 8 x 8 and 4 levels: 2 x 2 and 1 x 1 in blocks of their own
    dxt3_mips(10, 6, 3, 8, 8);         // alpha 0x88, 3 levels: keeps its plane
    dxt3_mips(11, 6, 3, 15, 14);       // opaque but its last level's alpha 0xE: keeps its plane
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF808080u, 1.0f, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302);  // SRCALPHA
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303); // INVSRCALPHA
    draw_slot(0, DXT3, 10, 10);
    draw_slot(1, DXT3, 90, 10);
    draw_slot(2, DXT3, 170, 10);
    draw_slot(3, DXT5, 250, 10);
    draw_slot(4, DXT5, 330, 10);
    draw_slot(5, DXT5, 410, 10);
    draw_slot(7, DXT3, 490, 10);
    draw_slot(8, DXT3, 570, 10);
    draw_slot_mips(9, DXT3, 3, 4, 10, 190);
    draw_slot_mips(10, DXT3, 6, 3, 90, 190);
    draw_slot_mips(11, DXT3, 6, 3, 170, 190);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x80);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x206); // GREATEREQUAL
    draw_slot(1, DXT3, 10, 100);
    draw_slot(6, DXT3, 90, 100);
    draw_slot(2, DXT3, 170, 100);
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, frame, W, H);
    wl_d3d8_memory_stats(g_dev, &ms);
    *used = ms.used;
    wl_d3d8_texture_census(g_dev, c);
    end();
    wl_d3d8_set_dxtalpha_old(false);
}

static uint8_t g_old[W * H * 4];

TEST one_alpha_drawn_without_a_plane_the_same(void) {
    WlD3d8TexCensus co, cn;
    uint32_t used_old, used_new;

    scenes(true, g_old, &used_old, &co);
    scenes(false, g_frame, &used_new, &cn);
    // the same pixels, byte for byte
    ASSERT_EQ(0, memcmp(g_old, g_frame, sizeof g_frame));
    // what was drawn: the opaque one's red unblended, 0x88's half over grey, the cutouts (0x88 passes, 0x77 does not)
    ASSERT_EQ(0xFF0000u, px(11, 12)); // (the red endpoint's texels, the quad's second column)
    ASSERT(px(91, 12) != 0x808080u && px(91, 12) != 0xFF0000u); // (0x88 of the red over the grey)
    ASSERT_EQ(0xFF0000u, px(11, 102));
    ASSERT_EQ(0x808080u, px(91, 102));
    // c0 < c1: index 0 blue, index 3 drawn opaque (the c0 <= c1 three-colour mode would make it transparent: grey);
    // c0 == c1: the colour opaque everywhere
    ASSERT_EQ(0x0000FFu, px(490 + 1, 12));
    ASSERT(px(490 + 4, 12) != 0x808080u); // (index 3)
    ASSERT_EQ(0x00FF00u, px(570 + 62, 12));
    ASSERT_EQ(0x00FF00u, px(570 + 1, 12));
    ASSERT_EQ(0xFF0000u, px(11, 192)); // (the 8 x 8 of levels, opaque)
    // the planes: before, every DXT3/5's; now none for the opaque ones (with levels too), the shared tile for 0x8 (twice)
    // and the DXT5 of one value, a plane for 0x8 with levels and for the one whose last level differs
    ASSERT_EQ(12u, co.count[WL_D3D8_TC_CMPR_I4]);
    ASSERT_EQ(0u, co.alpha_const); // (with the switch, the census off: not looked for)
    ASSERT_EQ(5u, cn.count[WL_D3D8_TC_CMPR_I4]); // (the varying DXT3, the two DXT5 whose alpha varies, two of levels)
    ASSERT_EQ(7u, cn.count[WL_D3D8_TC_CMPR]);
    ASSERT_EQ(8u, cn.alpha_const); // (slot 11 not: its last level)
    ASSERT_EQ(4u, cn.alpha_none);
    ASSERT_EQ(3u, cn.alpha_tile);
    ASSERT_EQ(2u, cn.alpha_const_i4_kb); // (slot 10's plane of three levels, 2688 bytes)
    {
        uint32_t small = (uint32_t)((wl_gx_tex_bytes_mips(WL_GX_TEX_I4, 8, 8, 4) + 31u) & ~(size_t)31u);

        fprintf(stderr, "arena given out: %u bytes with a plane each, %u without (%u planes of %u, one of %u)\n",
                (unsigned)used_old, (unsigned)used_new, 6u, (unsigned)PLANE, (unsigned)small);
        ASSERT_EQ(used_old - 6u * PLANE - small, used_new);
    }
    PASS();
}

SUITE(d3d8_dxtalpha_suite) {
    RUN_TEST(one_alpha_drawn_without_a_plane_the_same);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_dxtalpha_suite);
    GREATEST_MAIN_END();
}
