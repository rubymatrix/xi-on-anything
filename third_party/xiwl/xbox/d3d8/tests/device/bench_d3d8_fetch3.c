// SPDX-License-Identifier: MIT
// What a draw's vertex fetch costs the device at the sizes the test title draws (a30's fight: ~350 draws a frame of 32 vertices
// on average copied from the kept conversions, fetchcache.c, and ~9 of 1100 fetched whole), counted under qemu
// (tools/qemu_icount.py --per) on a ppc-be build: each frame `ranges` draws of m vertices of one buffer, each range its
// own, through the kept conversions or the fetch as draw.c's fetch_range takes them, under a write watch that sees no
// store (the second frame's draws make the conversions kept, the third's on copy them), the registers the elements give
// read (no current value filled in):
//
//     bench_d3d8_fetch3 <frames> <world|skinned|grass|floats|colour> <m> <ranges>
//                       [fetch3old|fetchcacheold|direct|fetchexpold|draw4old]
//
// world: v0 FLOAT3, v1 FLOAT1, v2 NORMPACKED3, v4 NORMSHORT2, v5 NORMSHORT2 (bench_d3d8_vsh's); skinned: v0 FLOAT3, v2,
// v3, v4 NORMPACKED3, v5 NORMSHORT2, v6 PBYTE2, v7 NORMSHORT1 (a character's); grass: v0 PBYTE3, v9 PBYTE3, v8 SHORT1
// (bd61d04d's billboards); floats: v0 FLOAT3, v5 FLOAT2 (nothing kept); colour: v0 FLOAT3, v3 D3DCOLOR, v4 SHORT2,
// v5 PBYTE4, v6 SHORT4, v7 NORMSHORT4, v8 FLOAT2H, v9 PBYTE1 (the rarer types). fetch3old: the switch d3d8fetch3old;
// fetchcacheold: nothing kept (wl_d3d8_set_fetchcache(dev, 0)); direct: every draw fetched (d3d8_fetch_draw alone);
// fetchexpold: the floats' fetch and the kept copies as before (wl_d3d8_set_fetchexp_old). draw4old: the plans and
// lists as before (wl_d3d8_set_draw4_old).
// Prints a sum of the inputs' bits, so that two builds can show they made the same inputs.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum { BASE = 0x10000u, ARENA = 0x400000u, VB = BASE + 0x1000u, VERTS = 65536u, STRIDE = 52u };

static uint8_t *g_arena;
static float g_inputs[2048][D3D8_REGS][4];

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t still_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return 1u;
}

static bool still_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes, (void)stamp;
    return false;
}

int main(int argc, char **argv) {
    static const uint32_t world[] = {0x20000000u, 0x40320000u | 0, 0x40120000u | 1, 0x40160000u | 2,
                                     0x40210000u | 4, 0x40210000u | 5, 0xFFFFFFFFu};
    static const uint32_t skinned[] = {0x20000000u,     0x40320000u | 0, 0x40160000u | 2, 0x40160000u | 3,
                                       0x40160000u | 4, 0x40210000u | 5, 0x40240000u | 6, 0x40110000u | 7,
                                       0xFFFFFFFFu};
    static const uint32_t grass[] = {0x20000000u, 0x40340000u | 0, 0x40340000u | 9, 0x40150000u | 8, 0xFFFFFFFFu};
    static const uint32_t floats[] = {0x20000000u, 0x40320000u | 0, 0x40220000u | 5, 0xFFFFFFFFu};
    static const uint32_t colour[] = {0x20000000u,     0x40320000u | 0, 0x40400000u | 3, 0x40250000u | 4,
                                      0x40440000u | 5, 0x40450000u | 6, 0x40410000u | 7, 0x40720000u | 8,
                                      0x40140000u | 9, 0xFFFFFFFFu};
    const uint32_t frames = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 4u;
    const char *layout = argc > 2 ? argv[2] : "skinned";
    const uint32_t m = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 0) : 32u;
    const uint32_t ranges = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) : 64u;
    const char *opt = argc > 5 ? argv[5] : "";
    const bool direct = strcmp(opt, "direct") == 0;
    const uint32_t *tokens = strcmp(layout, "world") == 0     ? world
                             : strcmp(layout, "grass") == 0   ? grass
                             : strcmp(layout, "floats") == 0  ? floats
                             : strcmp(layout, "colour") == 0  ? colour
                                                              : skinned;
    uint32_t words = 0, f, r, i, sum = 0;
    WlD3d8Config cfg;
    WlD3d8Device *dev = NULL;
    D3d8Decl decl;

    if (m == 0 || m > 2048u || (uint64_t)m * ranges > VERTS) {
        return 1;
    }
    while (tokens[words++] != 0xFFFFFFFFu) {
    }
    g_arena = calloc(1, ARENA);
    if (g_arena == NULL) {
        return 1;
    }
    // finite floats at every float's place, any bytes elsewhere: each 4 bytes a float of [-2, 2] whose bytes all vary
    for (i = 0; i < VERTS * STRIDE / 4u && 4u * i + 4u <= ARENA - (VB - BASE); i++) {
        float x = (float)((i * 2654435761u) >> 8 & 0xFFFFu) * (4.0f / 65536.0f) - 2.0f;
        uint32_t u;

        memcpy(&u, &x, sizeof u);
        wl_wr_le32(g_arena + (VB - BASE) + 4u * i, u);
    }
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.mem.watch = still_watch;
    cfg.mem.written = still_written;
    wl_d3d8_set_fetch3_old(strcmp(opt, "fetch3old") == 0); // (before the device: its cache made with it)
    wl_d3d8_set_fetchexp_old(strcmp(opt, "fetchexpold") == 0);
    wl_d3d8_set_draw4_old(strcmp(opt, "draw4old") == 0); // (the switch d3d8draw4old)
    if (wl_d3d8_create(&cfg, &dev) != WL_OK || !d3d8_decl_parse(dev, tokens, words, &decl)) {
        return 1;
    }
    if (strcmp(opt, "fetchcacheold") == 0) {
        wl_d3d8_set_fetchcache(dev, 0);
    }
    wl_d3d8_set_stream_source(dev, 0, VB, STRIDE);
    for (f = 0; f < frames; f++) {
        for (r = 0; r < ranges; r++) {
            const uint32_t lo = r * m;

            if ((direct || !d3d8_fetchcache_draw(dev, &decl, lo, m, decl.regs, g_inputs)) &&
                !d3d8_fetch_draw(dev, &decl, lo, m, NULL, m, 0, 0, decl.regs, g_inputs)) {
                return 1;
            }
            for (i = 0; f + 1u == frames && i < m; i++) {
                uint32_t k, u;

                for (k = 0; k < D3D8_REGS * 4u; k++) {
                    if (decl.regs >> (k / 4u) & 1u) {
                        memcpy(&u, &g_inputs[i][k / 4u][k % 4u], sizeof u);
                        sum = sum * 31u + u;
                    }
                }
            }
        }
        dev->frame++;
    }
    printf("%s m %u ranges %u frames %u: inputs' sum %08x\n", layout, (unsigned)m, (unsigned)ranges, (unsigned)frames,
           (unsigned)sum);
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(g_arena);
    return 0;
}
