// SPDX-License-Identifier: MIT
// fetch3 (wave fps11): a draw's vertex fetch and its kept conversions with less work, the inputs the same to the bit.
// Every D3DVSDT type converted by d3d8_fetch_draw's loop of its own (PBYTE3, SHORT1 and the rarer ones no longer through
// element_fast's switch at each vertex) gives each vertex the registers d3d8_fetch gives it one vertex at a time, ranged
// and spread (indices), with the switch d3d8fetch3old and without. Draws kept by fetchcache.c's plans give the fetch's
// inputs: a declaration made anew at the same address, more declarations than the plans kept, more elements than an
// entry keeps, two streams, elements the draw does not read; a buffer's ranges a stride apart all kept. The cache and
// its block are made with the device (none with d3d8fetch3old or without a watch).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum { BASE = 0x10000u, ARENA = 0x80000u, VB0 = BASE + 0x1000u, VB1 = BASE + 0x40000u, STRIDE0 = 64, STRIDE1 = 8,
       VERTS = 600, MAXM = 300 };

static uint8_t *g_mem;
static WlD3d8Device *g_dev;
static D3d8Decl g_decl;
static uint32_t g_stores, g_seed;
static float g_want[MAXM][D3D8_REGS][4], g_got[MAXM][D3D8_REGS][4];

static void *mem_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_mem + (va - BASE);
}

static uint32_t mem_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_stores + 1u;
}

static bool mem_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != g_stores + 1u;
}

static uint32_t rnd(void) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8 ^ g_seed << 13;
}

// both streams' bytes anew: any bytes, but a finite float of [-4, 4] at each 4-byte place of `floats` (a mask of the
// 4-byte words of a vertex of stream 0)
static void fill(uint64_t floats) {
    uint32_t i, k;

    for (i = 0; i < VERTS; i++) {
        for (k = 0; k < STRIDE0 / 4u; k++) {
            uint32_t u = rnd();

            if (floats >> k & 1u) {
                float f = (float)(int32_t)(u >> 8 & 0xFFFFu) * (8.0f / 65536.0f) - 4.0f;

                memcpy(&u, &f, sizeof u);
            }
            wl_wr_le32(g_mem + (VB0 - BASE) + i * STRIDE0 + 4u * k, u);
        }
        wl_wr_le32(g_mem + (VB1 - BASE) + i * STRIDE1, rnd());
        wl_wr_le32(g_mem + (VB1 - BASE) + i * STRIDE1 + 4u, rnd());
    }
    g_stores++;
}

static int begin(bool watch, bool old) {
    WlD3d8Config cfg;

    wl_d3d8_set_fetch3_old(old);
    g_mem = calloc(1, ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = mem_ptr;
    if (watch) {
        cfg.mem.watch = mem_watch;
        cfg.mem.written = mem_written;
    }
    if (g_mem == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK) {
        return -1;
    }
    wl_d3d8_set_stream_source(g_dev, 0, VB0, STRIDE0);
    wl_d3d8_set_stream_source(g_dev, 1, VB1, STRIDE1);
    g_seed = 777u;
    fill(0x0Fu);
    return 0;
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_host_gx_direct_count_only(false);
    wl_gx_shutdown();
    free(g_mem);
    g_mem = NULL;
    wl_d3d8_set_fetch3_old(false);
}

static int parse(const uint32_t *tokens) {
    uint32_t words = 0;

    while (tokens[words++] != 0xFFFFFFFFu) {
    }
    return d3d8_decl_parse(g_dev, tokens, words, &g_decl) ? 0 : -1;
}

// the registers `live` of vertices i < m the same in g_got and g_want (-1 and the first that differs printed if not)
static int same(uint32_t m, uint32_t live, const char *what) {
    uint32_t i, r;

    for (i = 0; i < m; i++) {
        for (r = 0; r < D3D8_REGS; r++) {
            if ((live >> r & 1u) && memcmp(g_got[i][r], g_want[i][r], sizeof g_got[i][r]) != 0) {
                uint32_t a[4], w[4];

                memcpy(a, g_got[i][r], sizeof a);
                memcpy(w, g_want[i][r], sizeof w);
                fprintf(stderr, "%s: vertex %u v%u: %08x %08x %08x %08x, wanted %08x %08x %08x %08x\n", what,
                        (unsigned)i, (unsigned)r, a[0], a[1], a[2], a[3], w[0], w[1], w[2], w[3]);
                return -1;
            }
        }
    }
    return 0;
}

// one draw of m vertices from lo through the cache: 1 kept (the registers `live` the fetch's, else -1), 0 not kept
static int draw(uint32_t lo, uint32_t m, uint32_t live) {
    memset(g_got, 0xA5, sizeof g_got);
    if (!d3d8_fetchcache_draw(g_dev, &g_decl, lo, m, live, g_got)) {
        return 0;
    }
    if (!d3d8_fetch_draw(g_dev, &g_decl, lo, m, NULL, m, 0, 0, live, g_want)) {
        return -1;
    }
    return same(m, live, "kept") == 0 ? 1 : -1;
}

static const uint32_t g_types[] = {
    D3D8_VSDT_FLOAT1,     D3D8_VSDT_FLOAT2,     D3D8_VSDT_FLOAT3,     D3D8_VSDT_FLOAT4,  D3D8_VSDT_D3DCOLOR,
    D3D8_VSDT_SHORT1,     D3D8_VSDT_SHORT2,     D3D8_VSDT_SHORT3,     D3D8_VSDT_SHORT4,  D3D8_VSDT_NORMSHORT1,
    D3D8_VSDT_NORMSHORT2, D3D8_VSDT_NORMSHORT3, D3D8_VSDT_NORMSHORT4, D3D8_VSDT_NORMPACKED3, D3D8_VSDT_PBYTE1,
    D3D8_VSDT_PBYTE2,     D3D8_VSDT_PBYTE3,     D3D8_VSDT_PBYTE4,     D3D8_VSDT_FLOAT2H,
};

// each type at v3 (after a FLOAT4 at v0: its bytes floats) and again at v9 two bytes later in the vertex: every vertex
// the registers d3d8_fetch gives it, the draw ranged and spread
TEST every_type_converts_as_the_fetch_of_one_vertex(bool old) {
    uint32_t t, i, idx[MAXM];
    const uint32_t first = 7, m = 83, live = 1u << 0 | 1u << 3 | 1u << 9;

    ASSERT_EQ(0, begin(false, old));
    for (t = 0; t < sizeof g_types / sizeof g_types[0]; t++) {
        const uint32_t ty = g_types[t];
        // (v0 FLOAT4 at 0; v3 the type at 16; a SKIP of 2 bytes; v9 the type)
        const uint32_t tokens[] = {0x20000000u, 0x40420000u | 0, 0x40000000u | ty << 16 | 3, 0x58020000u,
                                   0x40000000u | ty << 16 | 9, 0xFFFFFFFFu};

        ASSERT_EQ(0, parse(tokens));
        fill(ty >> 4 == 7u || (ty & 0xFu) == 2u ? 0xFFFFu : 0x0Fu); // (a float type: floats at every place)
        // ranged
        memset(g_got, 0xA5, sizeof g_got);
        ASSERT(d3d8_fetch_draw(g_dev, &g_decl, first, m, NULL, m, 0, 0, live, g_got));
        for (i = 0; i < m; i++) {
            ASSERT(d3d8_fetch(g_dev, &g_decl, first + i, 0, 0, g_want[i]));
        }
        ASSERT_EQ(0, same(m, live, "ranged"));
        // spread: each third vertex of a span, backwards
        for (i = 0; i < m; i++) {
            idx[i] = first + 3u * (m - 1u - i);
        }
        memset(g_got, 0xA5, sizeof g_got);
        ASSERT(d3d8_fetch_draw(g_dev, &g_decl, first, 3u * m, idx, m, 0, 0, live, g_got));
        for (i = 0; i < m; i++) {
            ASSERT(d3d8_fetch(g_dev, &g_decl, idx[i], 0, 0, g_want[i]));
        }
        ASSERT_EQ(0, same(m, live, "spread"));
    }
    end();
    PASS();
}

// (v0 FLOAT3, v2 NORMPACKED3, v3 PBYTE3, v4 NORMSHORT2, v5 SHORT1, v6 D3DCOLOR, v7 NORMSHORT4 from stream 0; v8 PBYTE4
// from stream 1)
static const uint32_t g_a[] = {0x20000000u, 0x40320000u | 0, 0x40160000u | 2, 0x40340000u | 3, 0x40210000u | 4,
                               0x40150000u | 5, 0x40400000u | 6, 0x40410000u | 7, 0x20000001u, 0x40440000u | 8,
                               0xFFFFFFFFu};
// (the same registers, other types and places: v0 FLOAT3, v2 SHORT4, v3 NORMPACKED3, v4 PBYTE2, v5 NORMSHORT3,
// v6 PBYTE1, v7 SHORT2; v8 NORMSHORT2 from stream 1)
static const uint32_t g_b[] = {0x20000000u, 0x40320000u | 0, 0x40450000u | 2, 0x40160000u | 3, 0x40240000u | 4,
                               0x40310000u | 5, 0x40140000u | 6, 0x40250000u | 7, 0x20000001u, 0x40210000u | 8,
                               0xFFFFFFFFu};

// a declaration made anew where the one planned was (its elements other types at other places): its draws the fetch's,
// never the plan of before's
TEST a_declaration_made_anew_in_place_is_planned_again(void) {
    const uint32_t live = 0x1FDu;
    uint32_t f;

    ASSERT_EQ(0, begin(true, false));
    ASSERT(g_dev->fc != NULL);
    ASSERT_EQ(0, parse(g_a));
    for (f = 0; f < 3; f++) {
        ASSERT_EQ(f == 0 ? 0 : 1, draw(10, 50, live));
        g_dev->frame++;
    }
    ASSERT_EQ(0, parse(g_b));
    for (f = 0; f < 3; f++) {
        ASSERT_EQ(f == 0 ? 0 : 1, draw(10, 50, live));
        g_dev->frame++;
    }
    ASSERT_EQ(0, parse(g_a));
    ASSERT_EQ(1, draw(10, 50, live)); // (the first's entry still kept)
    ASSERT_EQ(0, draw(10, 50, live & ~(1u << 3))); // (v3 not read: another plan, another entry: seen)
    g_dev->frame++;
    ASSERT_EQ(1, draw(10, 50, live & ~(1u << 3)));
    end();
    PASS();
}

// more declarations than the plans kept, one draw of each in turn (the plans made again each time): every draw kept
// from the third frame the fetch's; more kept elements than an entry keeps (the rest fetched); registers not read
TEST many_declarations_and_elements_are_the_fetchs(void) {
    enum { DECLS = 7 };
    uint32_t tokens[DECLS][16], d, f, k, live[DECLS], kept = 0;
    bool keepable[DECLS];
    D3d8Decl decls[DECLS];
    WlD3d8DrawStats st0, st;

    ASSERT_EQ(0, begin(true, false));
    for (d = 0; d < DECLS; d++) {
        uint32_t n = 0;

        // (d + 4 elements of stream 0 from v0, of types turned by d; the last few beyond an entry's eight)
        tokens[d][n++] = 0x20000000u;
        for (k = 0; k < d + 4u && k < 12u; k++) {
            const uint32_t ty = k == 0 ? D3D8_VSDT_FLOAT3 : g_types[(d * 5u + k * 3u) % (sizeof g_types / sizeof g_types[0])];

            tokens[d][n++] = 0x40000000u | ty << 16 | k;
        }
        tokens[d][n++] = 0xFFFFFFFFu;
        ASSERT(d3d8_decl_parse(g_dev, tokens[d], n, &decls[d]));
        live[d] = d % 3u == 2u ? 0x0FF5u : 0x0FFFu; // (some not reading v1 and v3)
        // (kept: an element read of a type not a float's)
        keepable[d] = false;
        for (k = 0; k < decls[d].count; k++) {
            const uint32_t ty = decls[d].el[k].type;

            keepable[d] = keepable[d] || ((live[d] >> decls[d].el[k].reg & 1u) && (ty & 0xFu) != 2u);
        }
        kept += keepable[d];
    }
    ASSERT(kept >= 4u);
    fill(0x0Fu);
    for (f = 0; f < 4; f++) {
        if (f == 2) {
            wl_d3d8_draw_stats(g_dev, &st0);
        }
        for (d = 0; d < DECLS; d++) {
            int r;

            memcpy(&g_decl, &decls[d], sizeof g_decl); // (each in turn in the same place)
            r = draw(20u * d, 30u + d, live[d]);
            ASSERT(r >= 0);
            ASSERT(f < 2 || r == (keepable[d] ? 1 : 0));
        }
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(2u * kept, st.fc_draws - st0.fc_draws);
    end();
    PASS();
}

// a buffer's ranges a stride apart (a model's parts): every one made at the second frame, copied from the third
TEST a_buffers_ranges_are_all_kept(void) {
    WlD3d8DrawStats st0, st;
    const uint32_t ranges = 120, m = 4, live = 0x1FDu;
    uint32_t f, r;

    ASSERT_EQ(0, begin(true, false));
    ASSERT_EQ(0, parse(g_a));
    for (f = 0; f < 5; f++) {
        if (f == 2) {
            wl_d3d8_draw_stats(g_dev, &st0);
        }
        for (r = 0; r < ranges; r++) {
            ASSERT_EQ(f == 0 ? 0 : 1, draw(r * m, m, live)); // (seen, then made from the fetch, then copied)
        }
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(3u * ranges, st.fc_draws - st0.fc_draws);
    end();
    PASS();
}

// the cache and its block made with the device, before any draw; none with the switch d3d8fetch3old or without a watch
TEST the_cache_is_made_with_the_device(void) {
    ASSERT_EQ(0, begin(true, false));
    ASSERT(g_dev->fc != NULL);
    end();
    ASSERT_EQ(0, begin(true, true));
    ASSERT(g_dev->fc == NULL);
    end();
    ASSERT_EQ(0, begin(false, false));
    ASSERT(g_dev->fc == NULL);
    end();
    PASS();
}

SUITE(d3d8_fetch3) {
    RUN_TEST1(every_type_converts_as_the_fetch_of_one_vertex, false);
    RUN_TEST1(every_type_converts_as_the_fetch_of_one_vertex, true);
    RUN_TEST(a_declaration_made_anew_in_place_is_planned_again);
    RUN_TEST(many_declarations_and_elements_are_the_fetchs);
    RUN_TEST(a_buffers_ranges_are_all_kept);
    RUN_TEST(the_cache_is_made_with_the_device);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_fetch3);
    GREATEST_MAIN_END();
}
