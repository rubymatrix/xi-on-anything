// SPDX-License-Identifier: MIT
// texbind (wave fps13): a colour-indexed texture's bind held while its map and its TLUT slot hold it, its palette known
// by a key (gx_shadow.h wl_gx_shadow_tlut_differs_key: textures of the same palette's bytes share one, as the test title's bump
// maps), its sampler and object kept, give the pictures the way before gave (the switch d3d8texbindold,
// wl_d3d8_set_texbind_old). Draws of up to three stages each, of five textures (one A8R8G8B8, two P8 of one palette, two
// P8 of their own), each texture on several stages, the stages' address modes and filters changing, materials repeated
// and alternated, over three frames: drawn by the host's software GX both ways, compared byte for byte, with the TLUT
// loads and the binds counted. (The host's GX draws a map with the TLUT of its last bind whatever the shadow answered,
// so a palette wrongly believed in its slot shows as a TLUT load fewer, not in the picture: the loads compared.)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    W = 640,
    H = 480,
    BASE = 0x10000u,
    ARENA = 0x20000u,
    VB = BASE + 0x1000u,       // the quads: XYZRHW | DIFFUSE | TEX3, 36 bytes a vertex
    TEX = BASE + 0x8000u,      // the textures' texels, 0x100 apart
    PAL = BASE + 0x10000u,     // the palettes, 0x400 apart
    TEXTURES = 5,
    CELLS = 48,                // the draws of a frame, each in a cell of an 8 x 6 grid
    FRAMES = 3,
    STRIDE = 36
};

static uint8_t *g_arena;
static WlD3d8Device *g_dev;
static WlD3d8Image g_tex[TEXTURES];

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

// palette p: 256 colours of their own
static void palette(uint32_t p) {
    uint32_t k;

    for (k = 0; k < 256u; k++) {
        put32(PAL + 0x400u * p + 4u * k,
              0xFF000000u | (((k * 0x00050301u + p * 0x00402010u) & 0x00FFFFFFu) ^ (p * 0x00300C60u)));
    }
}

// texture n: 8 x 8 texels, P8 of palette `pal` (or A8R8G8B8 for pal < 0), its texels its own
static void texture(uint32_t n, int pal) {
    WlD3d8Image *im = &g_tex[n];
    uint32_t va = TEX + 0x100u * n, i;

    memset(im, 0, sizeof *im);
    im->key = BASE + 0x100u + 0x10u * n;
    im->data_va = va;
    if (pal < 0) {
        for (i = 0; i < 64u; i++) {
            put32(va + 4u * i, 0xFF000000u | (i * 0x00040810u + n * 0x00203040u));
        }
        im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24;
        return;
    }
    for (i = 0; i < 64u; i++) {
        g_arena[va - BASE + i] = (uint8_t)(i * 3u + n * 37u + (i >> 3) * 11u);
    }
    im->format = 0x2u << 4 | 0x0Bu << 8 | 1u << 16 | 3u << 20 | 3u << 24;
    im->palette_va = PAL + 0x400u * (uint32_t)pal;
    im->palette_size = 256u;
}

static void quad(uint32_t cell) {
    static const float st[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    float x = 8.0f + 78.0f * (float)(cell % 8u), y = 8.0f + 78.0f * (float)(cell / 8u);
    uint32_t i, k;

    for (i = 0; i < 4; i++) {
        uint32_t va = VB + STRIDE * i;

        putf(va, x + 70.0f * st[i][0]);
        putf(va + 4, y + 70.0f * st[i][1]);
        putf(va + 8, 0.5f * 16777215.0f);
        putf(va + 12, 1.0f);
        put32(va + 16, 0xFFFFFFFFu - cell * 0x00030201u);
        for (k = 0; k < 3; k++) {
            // (each stage's coordinates their own: repeats, so wraps and mirrors show)
            putf(va + 20 + 8 * k, st[i][0] * (1.0f + (float)k) - 0.25f * (float)k);
            putf(va + 24 + 8 * k, st[i][1] * (2.0f - 0.5f * (float)k));
        }
    }
}

static int begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    if (g_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK) {
        return -1;
    }
    palette(0);
    palette(1);
    palette(2);
    texture(0, -1);
    texture(1, 0); // (1 and 2: one palette's bytes, two copies)
    texture(2, 0);
    texture(3, 1);
    texture(4, 2);
    return 0;
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

// the frame's draws: material m = (cell / run) of a frame-dependent order, each its textures on stages 0-2, its address
// modes and filters
static void draws(uint32_t frame) {
    static const uint32_t ops[3] = {D3D8_TOP_SELECTARG1, D3D8_TOP_MODULATE, D3D8_TOP_ADD};
    static const uint32_t addr[3] = {D3D8_TADDRESS_WRAP, D3D8_TADDRESS_MIRROR, D3D8_TADDRESS_CLAMP};
    uint32_t cell, s;

    wl_d3d8_set_vertex_shader(g_dev, NULL);
    wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x300);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    for (cell = 0; cell < CELLS; cell++) {
        // (runs of one material: 1, 2 or 3 draws; the stages' textures rotate, so one texture meets every stage)
        uint32_t m = (cell / (1u + (cell + frame) % 3u) + frame * 5u) % 11u;
        uint32_t stages = 1u + m % 3u;

        for (s = 0; s < 3; s++) {
            if (s < stages) {
                uint32_t t = (m + 2u * s) % TEXTURES;

                wl_d3d8_set_texture(g_dev, s, &g_tex[t]);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLOROP, ops[s]);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG2, s == 0 ? D3D8_TA_DIFFUSE : D3D8_TA_CURRENT);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_SELECTARG1);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_ALPHAARG1, D3D8_TA_DIFFUSE);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_ADDRESSU, addr[(m + s) % 3u]);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_ADDRESSV, addr[(m + 2u * s + frame) % 3u]);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_MINFILTER, (m + s) % 2u ? D3D8_TEXF_LINEAR : D3D8_TEXF_POINT);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_MAGFILTER, (m + frame) % 2u ? D3D8_TEXF_POINT : D3D8_TEXF_LINEAR);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_TEXCOORDINDEX, s);
            } else {
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLOROP, D3D8_TOP_DISABLE);
                wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_ALPHAOP, D3D8_TOP_DISABLE);
                wl_d3d8_set_texture(g_dev, s, NULL);
            }
        }
        quad(cell);
        wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, STRIDE);
    }
}

typedef struct {
    WlD3d8DrawStats ds;
    WlGxDirectStats gs; // (the run's own: the counts since its start)
} Counts;

static int picture(bool old, uint8_t rgba[FRAMES][W * H * 4], Counts *c) {
    WlGxDirectStats at;
    uint32_t f;

    wl_d3d8_set_texbind_old(old);
    if (begin() != 0) {
        wl_d3d8_set_texbind_old(false);
        return -1;
    }
    wl_gx_direct_stats(&at); // (the shadow's counts run on from process start)
    for (f = 0; f < FRAMES; f++) {
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        draws(f);
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, rgba[f], W, H);
    }
    wl_d3d8_draw_stats(g_dev, &c->ds);
    wl_gx_direct_stats(&c->gs);
    c->gs.tlut_calls -= at.tlut_calls;
    c->gs.tlut_keyed -= at.tlut_keyed;
    c->gs.tlut_sent -= at.tlut_sent;
    c->gs.tex_loads -= at.tex_loads;
    end();
    wl_d3d8_set_texbind_old(false);
    return 0;
}

static uint8_t g_a[FRAMES][W * H * 4], g_b[FRAMES][W * H * 4];

TEST colour_indexed_binds_draw_the_same_both_ways(void) {
    Counts a, b;
    uint32_t f, lit = 0, d = 0;
    size_t i, first = 0;

    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    ASSERT_EQ(0, picture(true, g_a, &a));
    ASSERT_EQ(0, picture(false, g_b, &b));
    for (f = 0; f < FRAMES; f++) {
        for (i = 0; i < sizeof g_a[f]; i++) {
            if (g_a[f][i] != g_b[f][i]) {
                first = d == 0 ? f * sizeof g_a[f] + i : first;
                d++;
            }
            lit += i % 4u == 0 && (g_b[f][i] | g_b[f][i + 1] | g_b[f][i + 2]) != 0;
        }
    }
    fprintf(stderr, "colour-indexed binds %u, held %u (old %u); binds held %u (old %u); TLUTs asked %u, by key %u, sent"
            " %u (old %u, %u, %u); GX's loads %u (old %u)\n", (unsigned)b.ds.tb_c8_binds, (unsigned)b.ds.tb_c8_held,
            (unsigned)a.ds.tb_c8_held, (unsigned)b.ds.binds_held, (unsigned)a.ds.binds_held, (unsigned)b.gs.tlut_calls,
            (unsigned)b.gs.tlut_keyed, (unsigned)b.gs.tlut_sent, (unsigned)a.gs.tlut_calls, (unsigned)a.gs.tlut_keyed,
            (unsigned)a.gs.tlut_sent, (unsigned)b.gs.tex_loads, (unsigned)a.gs.tex_loads);
    if (d != 0) {
        fprintf(stderr, "%u bytes differ, the first in frame %zu at pixel %zu\n", (unsigned)d, first / (W * H * 4),
                first % (W * H * 4) / 4);
    }
    ASSERT_EQ(0u, d);
    ASSERT(lit > (uint32_t)(FRAMES * W * H / 4));
    ASSERT_EQ(a.ds.tb_c8_binds, b.ds.tb_c8_binds);
    ASSERT(b.ds.tb_c8_binds > 50u);
    ASSERT(b.ds.tb_c8_held > 0u); // (held: the map and the slot holding it)
    ASSERT_EQ(0u, a.ds.tb_c8_held);
    ASSERT(b.gs.tlut_keyed > 0u); // (the palettes found by their key)
    ASSERT_EQ(0u, a.gs.tlut_keyed);
    ASSERT_EQ(a.gs.tlut_sent, b.gs.tlut_sent); // (the same loads of the TLUTs)
    ASSERT(b.gs.tlut_sent > (uint32_t)FRAMES);
    PASS();
}

// texture_bind's object for the stage: a texture bound on a stage, then on another whose TLUT slot holds another
// palette, reads its own palette there (the kept object is the stage's)
TEST a_texture_moved_to_another_stage_reads_its_palette_there(void) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    int way;

    for (way = 0; way < 2; way++) {
        uint8_t *out = way == 0 ? a : b;

        wl_d3d8_set_texbind_old(way == 0);
        ASSERT_EQ(0, begin());
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_set_vertex_shader(g_dev, NULL);
        wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x300);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
        for (uint32_t cell = 0; cell < 8u; cell++) {
            uint32_t t0 = cell & 1u ? 3u : 4u, t1 = cell & 1u ? 4u : 3u; // (3 and 4 swap stages)

            wl_d3d8_set_texture(g_dev, 0, &g_tex[t0]);
            wl_d3d8_set_texture(g_dev, 1, &g_tex[t1]);
            wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, D3D8_TOP_SELECTARG1);
            wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
            wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, cell < 4u ? D3D8_TOP_ADD : D3D8_TOP_SELECTARG1);
            wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, D3D8_TA_TEXTURE);
            wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, D3D8_TA_CURRENT);
            wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_TEXCOORDINDEX, 1);
            quad(cell);
            wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, STRIDE);
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, out, W, H);
        end();
    }
    wl_d3d8_set_texbind_old(false);
    ASSERT_EQ(0, memcmp(a, b, sizeof a));
    // (cell 4 shows t3 alone, from stage 1, and cell 5 t4: two palettes, other pixels)
    ASSERT(memcmp(a + (size_t)(43 * W + 8 + 78 * 4) * 4, a + (size_t)(43 * W + 8 + 78 * 5) * 4, 60 * 4) != 0);
    PASS();
}

SUITE(texbind) {
    RUN_TEST(colour_indexed_binds_draw_the_same_both_ways);
    RUN_TEST(a_texture_moved_to_another_stage_reads_its_palette_there);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(texbind);
    GREATEST_MAIN_END();
}
