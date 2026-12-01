// SPDX-License-Identifier: MIT
// A vertex buffer's converted inputs kept across draws (fetchcache.c): every kept draw's input registers are the
// fetch's (vertex.c d3d8_fetch_draw) to the bit, over a declaration of every kept type (NORMPACKED3, D3DCOLOR,
// NORMSHORT2, NORMSHORT1, PBYTE2, SHORT2) with a float, a register no element gives and a second stream; bytes stored
// into the buffer (seen by the write watch) or under a Lock (wl_d3d8_invalidate) of part of one range are fetched again
// while another range stays kept; without a watch or with a budget too small nothing is kept, and a budget that holds
// one of a frame's two ranges keeps that one without giving it up for the other. Then the workload-shaped scene of
// d3d8_fetch_scene.h drawn by wl/gxsoft with the cache and without (wl_d3d8_set_fetchcache(dev, 0)): the same
// pictures. The write watch is the test's: every store the test makes counts against every stamp.
// vbmem: a frame of more ranges than the cache has entries keeps the same ones each frame (none given up for another,
// as before every one was: nothing kept); a device arena with room to spare lends a piece to a frame beyond the budget,
// given back for a texture's room before any texture; with the switch d3d8vbmemold neither.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum { VB0 = FS_BASE + 0x30000u, VB1 = FS_BASE + 0x40000u, STRIDE0 = 32, STRIDE1 = 4, VERTS = 400, MAXM = 256 };

static WlD3d8Device *g_dev;
static D3d8Decl g_decl;
static uint32_t g_stores; // the test's stores to the arena the watch has seen
static uint32_t g_seed;
static float g_want[MAXM][D3D8_REGS][4], g_got[MAXM][D3D8_REGS][4];

// (v0 FLOAT3, v2 NORMPACKED3, v3 D3DCOLOR, v4 NORMSHORT2, v5 NORMSHORT1, v6 PBYTE2, v7 SHORT2 from stream 0;
// v8 NORMPACKED3 from stream 1; v1 no element's: the current value)
static const uint32_t g_tokens[] = {0x20000000u, 0x40320000u | 0, 0x40160000u | 2, 0x40400000u | 3, 0x40210000u | 4,
                                    0x40110000u | 5, 0x40240000u | 6, 0x40250000u | 7, 0x20000001u, 0x40160000u | 8,
                                    0xFFFFFFFFu};
static const uint32_t LIVE = 0x1FFu;

static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_stores + 1u;
}

static bool arena_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != g_stores + 1u;
}

static uint32_t rnd(void) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8 ^ g_seed << 13;
}

// vertices [first, first + n) of both streams written anew (finite floats in v0, any bytes elsewhere)
static void fill(uint32_t first, uint32_t n) {
    uint32_t i, k;

    for (i = first; i < first + n; i++) {
        uint32_t va = VB0 + i * STRIDE0;

        for (k = 0; k < 3; k++) {
            fs_putf(va + 4u * k, (float)(int32_t)(rnd() % 20001u - 10000u) / 64.0f);
        }
        for (k = 12; k < STRIDE0; k += 4) {
            fs_put32(va + k, rnd());
        }
        fs_put32(VB1 + i * STRIDE1, rnd());
    }
}

static uint32_t g_darena_bytes; // (vbmem) a device arena of this size (textures, the inputs' lent piece); 0: none
static void *g_darena;

static int begin(uint32_t kb, bool watch) {
    WlD3d8Config cfg;
    const float cur[4] = {0.25f, -2.0f, 3.5f, 0.75f};

    fs_arena = calloc(1, FS_ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    if (watch) {
        cfg.mem.watch = arena_watch;
        cfg.mem.written = arena_written;
    }
    if (g_darena_bytes != 0) {
        g_darena = aligned_alloc(32, g_darena_bytes);
        cfg.arena = g_darena;
        cfg.arena_bytes = g_darena != NULL ? g_darena_bytes : 0u;
    }
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK ||
        !d3d8_decl_parse(g_dev, g_tokens, sizeof g_tokens / sizeof g_tokens[0], &g_decl)) {
        return -1;
    }
    wl_d3d8_set_fetchcache(g_dev, kb);
    wl_d3d8_set_stream_source(g_dev, 0, VB0, STRIDE0);
    wl_d3d8_set_stream_source(g_dev, 1, VB1, STRIDE1);
    memcpy(g_dev->current[1], cur, sizeof cur);
    g_seed = 12345u;
    fill(0, VERTS);
    return 0;
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_host_gx_direct_count_only(false);
    wl_gx_shutdown();
    free(fs_arena);
    fs_arena = NULL;
    free(g_darena);
    g_darena = NULL;
}

// one draw of m vertices from lo through the cache: 1 kept (its live registers the fetch's, else -1), 0 not kept
static int draw(uint32_t lo, uint32_t m) {
    uint32_t i, r;

    memset(g_got, 0xA5, sizeof g_got);
    if (!d3d8_fetchcache_draw(g_dev, &g_decl, lo, m, LIVE, g_got)) {
        return 0;
    }
    if (!d3d8_fetch_draw(g_dev, &g_decl, lo, m, NULL, m, 0, 0, LIVE, g_want)) {
        return -1;
    }
    for (i = 0; i < m; i++) {
        for (r = 0; r < D3D8_REGS; r++) {
            if ((LIVE >> r & 1u) && memcmp(g_got[i][r], g_want[i][r], sizeof g_got[i][r]) != 0) {
                uint32_t a[4], w[4];

                memcpy(a, g_got[i][r], sizeof a);
                memcpy(w, g_want[i][r], sizeof w);
                fprintf(stderr, "vertex %u v%u: %08x %08x %08x %08x, the fetch's %08x %08x %08x %08x\n", (unsigned)(lo + i),
                        (unsigned)r, a[0], a[1], a[2], a[3], w[0], w[1], w[2], w[3]);
                return -1;
            }
        }
    }
    return 1;
}

TEST kept_inputs_are_the_fetchs(void) {
    WlD3d8DrawStats st;

    ASSERT_EQ(0, begin(64u, true));
    ASSERT_EQ(0, draw(10, 200)); // (seen)
    g_dev->frame++;
    ASSERT_EQ(1, draw(10, 200)); // (made from the fetch)
    ASSERT_EQ(1, draw(10, 200)); // (copied)
    g_dev->frame++;
    ASSERT_EQ(1, draw(10, 200));
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(4u, st.fc_asked);
    ASSERT_EQ(1u, st.fc_seen);
    ASSERT_EQ(1u, st.fc_made);
    ASSERT_EQ(2u, st.fc_draws);
    ASSERT_EQ(400u, st.fc_vertices);
    end();
    PASS();
}

// bytes of a range rewritten between draws (the watch sees them, or a Lock of part of them says so): that range fetched
// again, the other kept
static enum greatest_test_res rewritten(bool lock) {
    WlD3d8DrawStats st;
    uint32_t f;

    ASSERT_EQ(0, begin(64u, true));
    for (f = 0; f < 3; f++) {
        ASSERT_EQ(f == 0 ? 0 : 1, draw(0, 100));
        ASSERT_EQ(f == 0 ? 0 : 1, draw(200, 50));
        g_dev->frame++;
    }
    fill(220, 5); // (inside the second range alone)
    if (lock) {
        wl_d3d8_invalidate(g_dev, VB0 + 220u * STRIDE0, 5u * STRIDE0); // (the watch saw nothing)
    } else {
        g_stores++;
    }
    ASSERT_EQ(lock ? 1 : 0, draw(0, 100)); // (the watch: every range changed, as far as it can tell)
    ASSERT_EQ(0, draw(200, 50));           // (found changed: seen again)
    g_dev->frame++;
    ASSERT_EQ(1, draw(0, 100));
    ASSERT_EQ(1, draw(200, 50)); // (made again from the new bytes)
    ASSERT_EQ(1, draw(200, 50));
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(lock ? 1u : 2u, st.fc_changed);
    ASSERT_EQ(lock ? 3u : 4u, st.fc_made);
    // (a Lock of the second stream's bytes of the first range: that range alone fetched again)
    fill(30, 1);
    wl_d3d8_invalidate(g_dev, VB1 + 30u * STRIDE1, STRIDE1);
    ASSERT_EQ(0, draw(0, 100));
    ASSERT_EQ(1, draw(200, 50));
    ASSERT_EQ(1, draw(0, 100));
    end();
    PASS();
}

TEST bytes_the_watch_saw_stored_are_fetched_again(void) {
    CHECK_CALL(rewritten(false));
    PASS();
}

TEST a_lock_of_part_of_a_range_has_it_fetched_again(void) {
    CHECK_CALL(rewritten(true));
    PASS();
}

TEST nothing_is_kept_without_a_watch_room_or_the_switch(void) {
    WlD3d8DrawStats st;
    uint32_t pass, f;

    for (pass = 0; pass < 3; pass++) {
        // (no watch; a budget of 1 KB under the range's 6800 bytes; the switch d3d8fetchcacheold)
        ASSERT_EQ(0, begin(pass == 0 ? 64u : pass == 1 ? 1u : 0u, pass != 0));
        for (f = 0; f < 3; f++) {
            ASSERT_EQ(0, draw(0, 100));
            g_dev->frame++;
        }
        wl_d3d8_draw_stats(g_dev, &st);
        ASSERT_EQ(0u, st.fc_made);
        ASSERT_EQ(pass == 1 ? 3u : 0u, st.fc_asked);
        end();
    }
    PASS();
}

// a register given twice: the fetch's (the later element's), never kept
TEST a_register_given_twice_is_not_kept(void) {
    static const uint32_t twice[] = {0x20000000u, 0x40320000u | 0, 0x40160000u | 2, 0x40400000u | 2, 0xFFFFFFFFu};
    uint32_t f;

    ASSERT_EQ(0, begin(64u, true));
    ASSERT(d3d8_decl_parse(g_dev, twice, sizeof twice / sizeof twice[0], &g_decl));
    for (f = 0; f < 3; f++) {
        ASSERT_EQ(0, draw(0, 100));
        g_dev->frame++;
    }
    end();
    PASS();
}

// a budget that holds one of a frame's two ranges: the other fetched at each frame, the first not given up for it
TEST a_frame_beyond_the_budget_fetches_the_rest(void) {
    WlD3d8DrawStats st;
    uint32_t f;

    ASSERT_EQ(0, begin(8u, true)); // (each range's floats 6800 bytes)
    for (f = 0; f < 6; f++) {
        ASSERT_EQ(f == 0 ? 0 : 1, draw(0, 100));
        ASSERT_EQ(0, draw(100, 100));
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.fc_made);
    ASSERT_EQ(4u, st.fc_draws);
    ASSERT_EQ(0u, st.fc_evicted);
    // (the first range no longer drawn: given up for the second once the frame before did not draw it either)
    for (f = 0; f < 4; f++) {
        ASSERT_EQ(f < 1 ? 0 : 1, draw(100, 100));
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.fc_evicted);
    end();
    PASS();
}

// vbmem: each frame draws more ranges (of one and two vertices) than the cache has entries: the first ones kept, drawn from the
// cache at every frame from the third on, the rest fetched (no entry drawn this frame or the one before given up for
// one); the switch d3d8vbmemold: each given up for the next, nothing kept
TEST a_frame_of_more_ranges_than_entries_keeps_the_same_ones(bool old) {
    WlD3d8DrawStats st2, st;
    const uint32_t ranges = 2u * VERTS - 1u;
    uint32_t f, lo, m;
    int r;

    wl_d3d8_set_vbmem_old(old);
    ASSERT_EQ(0, begin(256u, true));
    for (f = 0; f < 6; f++) {
        for (m = 1; m <= 2u; m++) {
            for (lo = 0; lo + m <= VERTS; lo++) {
                r = draw(lo, m);
                ASSERT(r >= 0);
            }
        }
        g_dev->frame++;
        if (f == 2) {
            wl_d3d8_draw_stats(g_dev, &st2);
        }
    }
    wl_d3d8_draw_stats(g_dev, &st);
    if (old) {
        ASSERT_EQ(0u, st.fc_draws);
        ASSERT_EQ(6u * ranges, st.fc_seen);
    } else {
        ASSERT(st.fc_made > 0u && st.fc_made < ranges);
        ASSERT_EQ(st.fc_made, st.fc_seen);                  // (each entry seen once, made at its second sight)
        ASSERT_EQ(3u * st.fc_made, st.fc_draws - st2.fc_draws); // (every kept one drawn at every frame)
        ASSERT_EQ(6u * (ranges - st.fc_made), st.fc_slots_full);
        ASSERT_EQ(0u, st.fc_evicted);
    }
    end();
    wl_d3d8_set_vbmem_old(false);
    PASS();
}

// vbmem: a budget that holds one of a frame's two ranges and a device arena with room to spare: the other's floats in a
// piece the arena lends, given back for a texture's room the arena holds only without it (no texture given back), the
// other range fetched from then on; the switch d3d8vbmemold: nothing lent
TEST a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture(bool old) {
    WlD3d8DrawStats st;
    WlD3d8MemoryStats ms;
    uint32_t f;
    void *p, *fill;

    wl_d3d8_set_vbmem_old(old);
    g_darena_bytes = (uint32_t)(D3D8_FC_LEND_KB + D3D8_LEND_MARGIN_KB + 512u) << 10;
    ASSERT_EQ(0, begin(8u, true)); // (each range's floats 6800 bytes)
    g_dev->frame += D3D8_LEND_SETTLE_FRAMES; // (no texture made since the start: settled, as a level's are)
    for (f = 0; f < 6; f++) {
        ASSERT_EQ(f == 0 ? 0 : 1, draw(0, 100));
        ASSERT_EQ(f == 0 || old ? 0 : 1, draw(100, 100));
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 1u : 2u, st.fc_made);
    ASSERT_EQ(old ? 0u : 1u, st.fc_lends);
    // (the arena's free memory taken, then a texture's room: had with the lent piece given back)
    wl_d3d8_memory_stats(g_dev, &ms);
    fill = d3d8_mem_get(g_dev, ms.largest_free, false);
    ASSERT(fill != NULL);
    p = d3d8_mem_get(g_dev, 512u << 10, false);
    ASSERT_EQ(old, p == NULL);
    d3d8_mem_put(g_dev, p);
    d3d8_mem_put(g_dev, fill);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 0u : 1u, st.fc_lent_back);
    ASSERT_EQ(0u, st.textures_evicted);
    for (f = 0; f < 3; f++) {
        ASSERT_EQ(1, draw(0, 100));
        ASSERT_EQ(0, draw(100, 100)); // (not lent again for a while)
        g_dev->frame++;
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 0u : 1u, st.fc_lends);
    end();
    g_darena_bytes = 0;
    wl_d3d8_set_vbmem_old(false);
    PASS();
}

// the workload-shaped scene's picture (three frames, the last read) with the cache's budget `kb` (0: off); ffold: its
// fixed-function draws fetched (the switch d3d8ffarraysold), else from the vertex buffers' arrays (ffarrays)
static int scene(uint32_t kb, bool ffold, uint8_t *rgba, WlD3d8DrawStats *ds) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    uint32_t f;

    fs_arena = calloc(1, FS_ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    cfg.mem.watch = arena_watch;
    cfg.mem.written = arena_written;
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK || fs_setup(g_dev) != 0) {
        return -1;
    }
    wl_d3d8_set_fetchcache(g_dev, kb);
    wl_d3d8_set_ffarrays_old(ffold);
    for (f = 0; f < 3; f++) {
        fs_frame(g_dev);
    }
    wl_d3d8_set_ffarrays_old(false);
    (void)wl_d3d8_read_frame(g_dev, rgba, 640, 480);
    wl_d3d8_draw_stats(g_dev, ds);
    fs_teardown(g_dev);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(fs_arena);
    fs_arena = NULL;
    return 0;
}

TEST the_scene_draws_what_it_drew_without_the_cache(void) {
    static uint8_t a[640 * 480 * 4], b[640 * 480 * 4];
    WlD3d8DrawStats da, db;
    uint32_t i, lit = 0;

    // (the fixed function's draws fetched, as the cache's: ffarrays would draw them from the arrays)
    ASSERT_EQ(0, scene(0u, true, a, &da));
    ASSERT_EQ(0, scene(D3D8_FC_DEFAULT_KB, true, b, &db));
    ASSERT_EQ(0u, da.fc_draws);
    ASSERT(db.fc_draws > 0u);
    for (i = 0; i < 640u * 480u; i++) {
        lit += (a[4 * i] | a[4 * i + 1] | a[4 * i + 2]) != 0 ? 1u : 0u;
    }
    ASSERT(lit > 1000u);
    ASSERT_MEM_EQ(a, b, sizeof a);
    // (ffarrays: the two-stream declaration's and the FVF's draws from the arrays, the same picture)
    ASSERT_EQ(0, scene(D3D8_FC_DEFAULT_KB, false, b, &db));
    ASSERT(db.ffa_draws > 0u);
    ASSERT_MEM_EQ(a, b, sizeof a);
    PASS();
}

SUITE(d3d8_fetchcache) {
    RUN_TEST(kept_inputs_are_the_fetchs);
    RUN_TEST(bytes_the_watch_saw_stored_are_fetched_again);
    RUN_TEST(a_lock_of_part_of_a_range_has_it_fetched_again);
    RUN_TEST(nothing_is_kept_without_a_watch_room_or_the_switch);
    RUN_TEST(a_register_given_twice_is_not_kept);
    RUN_TEST(a_frame_beyond_the_budget_fetches_the_rest);
    RUN_TEST(the_scene_draws_what_it_drew_without_the_cache);
    RUN_TEST1(a_frame_of_more_ranges_than_entries_keeps_the_same_ones, false);
    RUN_TEST1(a_frame_of_more_ranges_than_entries_keeps_the_same_ones, true);
    RUN_TEST1(a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture, false);
    RUN_TEST1(a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture, true);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_fetchcache);
    GREATEST_MAIN_END();
}
