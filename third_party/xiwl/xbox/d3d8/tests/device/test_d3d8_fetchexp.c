// SPDX-License-Identifier: MIT
// fetchexp (wave fps12): the floats and NORMPACKED3 of vertices in sequence converted two vertices a turn (vertex.c
// rows_float, rows_packed), a kept draw's conversions copied two a turn (fetchcache.c expand2) and its other elements
// fetched from its plan's list (d3d8_fetch_draw_els): the inputs the same to the bit as the switch d3d8fetchexpold's.
// Every type, odd and even vertex counts, any bits in a float's place (NaNs, denormals, -0 moved as they are), every
// NORMPACKED3 field's value, and kept draws of every kept type's component count against the fetch.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, VB0 = BASE + 0x1000u, STRIDE0 = 40, VERTS = 2100, MAXM = 2100 };

static uint8_t *g_mem;
static WlD3d8Device *g_dev;
static D3d8Decl g_decl;
static uint32_t g_stores, g_seed;
static float g_new[MAXM][D3D8_REGS][4], g_old[MAXM][D3D8_REGS][4];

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

// the buffer's bytes anew, any bits (packed: each vertex's first word NORMPACKED3's fields x = i % 2048, y = 2047 - x,
// z = i % 1024 for vertex i, every field's every value)
static void fill(bool packed) {
    uint32_t i, k;

    for (i = 0; i < VERTS; i++) {
        for (k = 0; k < STRIDE0 / 4u; k++) {
            uint32_t u = rnd();

            if (k % 3u == 1u) {
                u = (u & 0x807FFFFFu) | (k & 4u ? 0x7F800000u : 0u); // (NaNs and infinities, denormals and zeros)
            }
            if (packed && k == 0) {
                u = (i % 2048u) | (2047u - i % 2048u) << 11 | (i % 1024u) << 22;
            }
            wl_wr_le32(g_mem + (VB0 - BASE) + i * STRIDE0 + 4u * k, u);
        }
    }
    g_stores++;
}

static int begin(bool watch) {
    WlD3d8Config cfg;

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
    g_seed = 4242u;
    fill(false);
    return 0;
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_host_gx_direct_count_only(false);
    wl_gx_shutdown();
    free(g_mem);
    g_mem = NULL;
    wl_d3d8_set_fetchexp_old(false);
}

static int parse(const uint32_t *tokens) {
    uint32_t words = 0;

    while (tokens[words++] != 0xFFFFFFFFu) {
    }
    return d3d8_decl_parse(g_dev, tokens, words, &g_decl) ? 0 : -1;
}

// vertices i < m the same in g_new and g_old, every register (-1 and the first that differs printed if not)
static int same(uint32_t m, const char *what, uint32_t ty) {
    uint32_t i, r;

    for (i = 0; i < m; i++) {
        for (r = 0; r < D3D8_REGS; r++) {
            if (memcmp(g_new[i][r], g_old[i][r], sizeof g_new[i][r]) != 0) {
                uint32_t a[4], w[4];

                memcpy(a, g_new[i][r], sizeof a);
                memcpy(w, g_old[i][r], sizeof w);
                fprintf(stderr, "%s type %02x m %u: vertex %u v%u: %08x %08x %08x %08x, wanted %08x %08x %08x %08x\n",
                        what, (unsigned)ty, (unsigned)m, (unsigned)i, (unsigned)r, a[0], a[1], a[2], a[3], w[0], w[1],
                        w[2], w[3]);
                return -1;
            }
        }
    }
    return 0;
}

static const uint32_t g_types[] = {
    D3D8_VSDT_FLOAT1,     D3D8_VSDT_FLOAT2,     D3D8_VSDT_FLOAT3,     D3D8_VSDT_FLOAT4,  D3D8_VSDT_D3DCOLOR,
    D3D8_VSDT_SHORT1,     D3D8_VSDT_SHORT2,     D3D8_VSDT_SHORT3,     D3D8_VSDT_SHORT4,  D3D8_VSDT_NORMSHORT1,
    D3D8_VSDT_NORMSHORT2, D3D8_VSDT_NORMSHORT3, D3D8_VSDT_NORMSHORT4, D3D8_VSDT_NORMPACKED3, D3D8_VSDT_PBYTE1,
    D3D8_VSDT_PBYTE2,     D3D8_VSDT_PBYTE3,     D3D8_VSDT_PBYTE4,     D3D8_VSDT_FLOAT2H,
};

// each type at v1 (at byte 0) and v6 (after v0's FLOAT4 and a skipped byte: unaligned), v2 not given (its current
// value): d3d8_fetch_draw's registers those of d3d8fetchexpold, ranged at odd and even counts and spread
TEST every_type_is_the_old_ways(void) {
    static const uint32_t ms[] = {1, 2, 3, 4, 5, 83, 300, 2048};
    const uint32_t live = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 6;
    uint32_t t, k, i, idx[64];

    ASSERT_EQ(0, begin(false));
    for (t = 0; t < sizeof g_types / sizeof g_types[0]; t++) {
        const uint32_t ty = g_types[t];
        const uint32_t tokens[] = {0x20000000u, 0x40000000u | ty << 16 | 1, 0x40420000u | 0, 0x58010000u,
                                   0x40000000u | ty << 16 | 6, 0xFFFFFFFFu};

        ASSERT_EQ(0, parse(tokens));
        fill(ty == D3D8_VSDT_NORMPACKED3);
        for (k = 0; k < sizeof ms / sizeof ms[0]; k++) {
            const uint32_t m = ms[k], first = (k * 7u) % 50u;

            if (first + m > VERTS) {
                continue;
            }
            memset(g_new, 0xA5, sizeof g_new);
            memset(g_old, 0xA5, sizeof g_old);
            wl_d3d8_set_fetchexp_old(false);
            ASSERT(d3d8_fetch_draw(g_dev, &g_decl, first, m, NULL, m, 0, 0, live, g_new));
            wl_d3d8_set_fetchexp_old(true);
            ASSERT(d3d8_fetch_draw(g_dev, &g_decl, first, m, NULL, m, 0, 0, live, g_old));
            ASSERT_EQ(0, same(m, "ranged", ty));
        }
        // spread (the indexed loops: as before either way)
        for (i = 0; i < 64; i++) {
            idx[i] = 3u + 5u * (63u - i);
        }
        memset(g_new, 0xA5, sizeof g_new);
        memset(g_old, 0xA5, sizeof g_old);
        wl_d3d8_set_fetchexp_old(false);
        ASSERT(d3d8_fetch_draw(g_dev, &g_decl, 3, 5u * 64u, idx, 64, 0, 0, live, g_new));
        wl_d3d8_set_fetchexp_old(true);
        ASSERT(d3d8_fetch_draw(g_dev, &g_decl, 3, 5u * 64u, idx, 64, 0, 0, live, g_old));
        ASSERT_EQ(0, same(64, "spread", ty));
    }
    end();
    PASS();
}

// every NORMPACKED3 field's value through rows_packed: element()'s (d3d8_fetch, one vertex at a time)
TEST every_packed_field_is_the_fetchs(void) {
    const uint32_t tokens[] = {0x20000000u, 0x40160000u | 3, 0xFFFFFFFFu}, m = 2048;
    uint32_t i;

    ASSERT_EQ(0, begin(false));
    ASSERT_EQ(0, parse(tokens));
    fill(true);
    memset(g_new, 0xA5, sizeof g_new);
    memset(g_old, 0xA5, sizeof g_old);
    ASSERT(d3d8_fetch_draw(g_dev, &g_decl, 0, m, NULL, m, 0, 0, 1u << 3, g_new));
    for (i = 0; i < m; i++) {
        ASSERT(d3d8_fetch(g_dev, &g_decl, i, 0, 0, g_old[i]));
        memset(g_new[i], 0, 3 * sizeof g_new[i][0]); // (only v3 compared: d3d8_fetch's others are its own)
        memset(g_old[i], 0, 3 * sizeof g_old[i][0]);
        memset(g_new[i][4], 0, (D3D8_REGS - 4) * sizeof g_new[i][0]);
        memset(g_old[i][4], 0, (D3D8_REGS - 4) * sizeof g_old[i][0]);
    }
    ASSERT_EQ(0, same(m, "packed", D3D8_VSDT_NORMPACKED3));
    end();
    PASS();
}

// (v0 FLOAT3, v1 NORMSHORT1, v2 NORMPACKED3, v3 PBYTE2, v4 D3DCOLOR, v5 FLOAT2, v6 SHORT3, v7 NORMSHORT2, v8 FLOAT1,
// v9 PBYTE4: every kept component count, floats left to the fetch between them)
static const uint32_t g_k[] = {0x20000000u, 0x40320000u | 0, 0x40110000u | 1, 0x40160000u | 2, 0x40240000u | 3,
                               0x40400000u | 4, 0x40220000u | 5, 0x40350000u | 6, 0x40210000u | 7, 0x40120000u | 8,
                               0x40440000u | 9, 0xFFFFFFFFu};

// kept draws (seen, made, then copied) of odd and even counts with the switch on and off: every register the fetch's
TEST kept_draws_are_the_fetchs(void) {
    static const uint32_t ms[] = {1, 2, 7, 32, 33, 300};
    uint32_t k, f, s;
    const uint32_t live = 0x3FFu & ~(1u << 6); // (v6 not read: its element still looked at, not converted)

    for (s = 0; s < 2; s++) {
        ASSERT_EQ(0, begin(true));
        wl_d3d8_set_fetchexp_old(s == 1);
        ASSERT(g_dev->fc != NULL);
        ASSERT_EQ(0, parse(g_k));
        for (f = 0; f < 4; f++) {
            for (k = 0; k < sizeof ms / sizeof ms[0]; k++) {
                const uint32_t m = ms[k], lo = 400u * k + 3u;
                bool kept;

                memset(g_new, 0xA5, sizeof g_new);
                memset(g_old, 0xA5, sizeof g_old);
                kept = d3d8_fetchcache_draw(g_dev, &g_decl, lo, m, live, g_new);
                ASSERT_EQ(f >= 1, kept);
                ASSERT(d3d8_fetch_draw(g_dev, &g_decl, lo, m, NULL, m, 0, 0, live, g_old));
                if (kept) { // (the registers neither writes: 0xA5 bytes in both)
                    ASSERT_EQ(0, same(m, s == 1 ? "kept (old)" : "kept", 0));
                }
            }
            g_dev->frame++;
        }
        end();
    }
    PASS();
}

SUITE(fetchexp) {
    RUN_TEST(every_type_is_the_old_ways);
    RUN_TEST(every_packed_field_is_the_fetchs);
    RUN_TEST(kept_draws_are_the_fetchs);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fetchexp);
    GREATEST_MAIN_END();
}
