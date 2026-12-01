// SPDX-License-Identifier: MIT
// The shadow of a texture map's registers and of the vertex arrays (wl/platform/gx_shadow.c): what a
// bind writes (nothing, the registers that differ, the whole load), the switches for the old ways,
// forgetting, and the counts; Dolphin's batches (a model) and the fences' tokens put off, also through
// wl_gx_fence (sent at a cut, at the latest primitive, at a poll; at once with gxfenceeager).
#include "wl/platform/gx_shadow.h"

#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"

static void regs_of(uint32_t regs[WL_GX_TEXREGS], uintptr_t address, uint32_t width, uint32_t wrap) {
    wl_gx_shadow_texture_model(regs, address, WL_GX_TEX_CMPR, width, 256, 9, wrap, wrap, WL_GX_FILTER_LINEAR_MIP_LINEAR,
                               WL_GX_FILTER_LINEAR, 0.0f, 0, wl_gx_shadow_texture_region(WL_GX_TEX_CMPR, 9, false));
}

TEST texture_binds_write_what_differs(void) {
    uint32_t a[WL_GX_TEXREGS], b[WL_GX_TEXREGS], c[WL_GX_TEXREGS], binds, changed, loads, writes;

    wl_gx_shadow_texture_forget(0xFFu);
    regs_of(a, 0x10000, 256, WL_GX_WRAP_REPEAT);
    regs_of(b, 0x20000, 256, WL_GX_WRAP_REPEAT); // (another address: image 3 alone)
    regs_of(c, 0x30000, 128, WL_GX_WRAP_REPEAT); // (another size: the whole load)
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(2, a, 6, false));
    ASSERT_EQ(0u, wl_gx_shadow_texture(2, a, 6, false));
    ASSERT_EQ(1u << WL_GX_TEXREG_IMAGE3, wl_gx_shadow_texture(2, b, 6, false));
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(2, c, 6, false));
    regs_of(c, 0x30000, 128, WL_GX_WRAP_CLAMP); // (another mode 0: the whole load)
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(2, c, 6, false));
    // (another map knows nothing yet; the switch gxtexload loads whole at every bind)
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(3, c, 6, false));
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(3, c, 6, true));
    // (forgotten: loaded whole again)
    wl_gx_shadow_texture_forget(1u << 2);
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(2, c, 6, false));
    wl_gx_shadow_texture_kept();
    wl_gx_shadow_texture_counts(&binds, &changed, &loads, &writes);
    ASSERT(binds >= 9u && changed + 2u <= binds && loads + 1u <= changed);
    PASS();
}

TEST texture_tlut_register(void) {
    uint32_t a[WL_GX_TEXREGS], b[WL_GX_TEXREGS];

    wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_texture_model(a, 0x10000, WL_GX_TEX_C8, 64, 64, 1, 0, 0, 1, 1, 0.0f, 3,
                               wl_gx_shadow_texture_region(WL_GX_TEX_C8, 1, false));
    memcpy(b, a, sizeof b);
    b[WL_GX_TEXREG_TLUT] = 4;
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x7Fu, wl_gx_shadow_texture(0, a, 7, false));
    ASSERT_EQ(1u << WL_GX_TEXREG_TLUT, wl_gx_shadow_texture(0, b, 7, false));
    // (a texture without a TLUT after one with: the whole load)
    ASSERT_EQ(WL_GX_TEXREG_LOAD | 0x3Fu, wl_gx_shadow_texture(0, b, 6, false));
    PASS();
}

TEST texture_regions(void) {
    // (the even bank alone for colour-indexed textures and CMPR without mipmaps; libogc's three sets)
    ASSERT_EQ(1u, wl_gx_shadow_texture_region(WL_GX_TEX_C4, 1, false));
    ASSERT_EQ(1u, wl_gx_shadow_texture_region(WL_GX_TEX_CMPR, 1, false));
    ASSERT_EQ(0u, wl_gx_shadow_texture_region(WL_GX_TEX_CMPR, 4, false));
    ASSERT_EQ(0u, wl_gx_shadow_texture_region(WL_GX_TEX_RGBA8, 1, false));
    ASSERT_EQ(0u, wl_gx_shadow_texture_region(WL_GX_TEX_C8, 1, true));
    ASSERT_EQ(2u, wl_gx_shadow_texture_region(WL_GX_TEX_RGBA8, 3, true));
    ASSERT_EQ(1u, wl_gx_shadow_texture_region(WL_GX_TEX_RGBA8, 1, true));
    PASS();
}

static bool spans_meet(uint32_t a, uint32_t a_bytes, uint32_t b, uint32_t b_bytes) {
    return a < b + b_bytes && b < a + a_bytes;
}

// no two maps' regions, of either set, share texture memory in `layout`, nor reach the TLUTs at
// 0xF8000..0xFC000; a region lies on its size
static enum greatest_test_res tmem_apart_in(WlGxTmemLayout layout) {
    uint32_t a[4], b[4];
    unsigned m, n, sm, sn, h, k;

    for (m = 0; m < 8u; m++) {
        for (sm = 0; sm < 2u; sm++) {
            wl_gx_shadow_tmem(m, sm, layout, a);
            for (h = 0; h < 2u; h++) {
                ASSERT(a[2u * h + 1u] == 0x8000u || a[2u * h + 1u] == 0x20000u);
                ASSERT_EQ(0u, a[2u * h] % a[2u * h + 1u]);
                ASSERT(a[2u * h] + a[2u * h + 1u] <= 0xF8000u);
            }
            ASSERT_FALSE(spans_meet(a[0], a[1], a[2], a[3]));
            for (n = m + 1u; n < 8u; n++) {
                for (sn = 0; sn < 2u; sn++) {
                    wl_gx_shadow_tmem(n, sn, layout, b);
                    for (h = 0; h < 2u; h++) {
                        for (k = 0; k < 2u; k++) {
                            ASSERT_FALSE(spans_meet(a[2u * h], a[2u * h + 1u], b[2u * k], b[2u * k + 1u]));
                        }
                    }
                }
            }
        }
    }
    PASS();
}

TEST texture_memory_apart(void) {
    // (the layout before had maps 4 and 5 on each other's halves)
    uint32_t a[4], b[4];
    bool before = false;

    CHECK_CALL(tmem_apart_in(WL_GX_TMEM_APART));
    CHECK_CALL(tmem_apart_in(WL_GX_TMEM_B));
    wl_gx_shadow_tmem(4, 1, WL_GX_TMEM_SHARED, a);
    wl_gx_shadow_tmem(5, 0, WL_GX_TMEM_SHARED, b);
    before = spans_meet(a[2], a[3], b[0], b[1]);
    ASSERT(before);
    PASS();
}

TEST texture_memory_b_as_libogc(void) {
    // (layout B, the switch gxtmemb: a map's own set has its halves in opposite banks and of one size, as each
    // of libogc's sets has, map 0 128K; the even-bank-only set (colour-indexed textures, on maps 0-5) both halves
    // in the even bank, out of the TLUTs' 512K..1M; gx-hang's layout had maps 0-2's halves of two sizes and
    // maps 5-7's in one bank)
    uint32_t a[4];
    unsigned m;
    bool apart_unlike = false;

    for (m = 0; m < 8u; m++) {
        wl_gx_shadow_tmem(m, 0, WL_GX_TMEM_B, a);
        ASSERT_EQ(a[1], a[3]);
        ASSERT_EQ(m == 0u ? 0x20000u : 0x8000u, a[1]);
        ASSERT((a[0] < 0x80000u) != (a[2] < 0x80000u));
        wl_gx_shadow_tmem(m, 1, WL_GX_TMEM_B, a);
        ASSERT(a[0] + a[1] <= 0x80000u);
        ASSERT_EQ(0x8000u, a[1]);
        ASSERT(m >= 6u || a[2] + a[3] <= 0x80000u);
        wl_gx_shadow_tmem(m, 0, WL_GX_TMEM_APART, a);
        apart_unlike = apart_unlike || a[1] != a[3] || (a[0] < 0x80000u) == (a[2] < 0x80000u);
    }
    ASSERT(apart_unlike);
    // (the switches: gxtmemshare first)
    ASSERT_EQ(WL_GX_TMEM_C, wl_gx_shadow_tmem_layout(false, false, false));
    ASSERT_EQ(WL_GX_TMEM_APART, wl_gx_shadow_tmem_layout(false, false, true));
    ASSERT_EQ(WL_GX_TMEM_B, wl_gx_shadow_tmem_layout(false, true, true));
    ASSERT_EQ(WL_GX_TMEM_SHARED, wl_gx_shadow_tmem_layout(true, true, true));
    PASS();
}

// layout C: apart, every region a kind libogc gives a texture (a 32-bit one in set 0 of maps 0-5, a
// colour-indexed one in set 1 of any map), and room for the levels Dolphin's TMEM.cpp reads a mipmapped
// texture to take (the even half twice; a 32-bit one's odd half twice, maps 0-5) without two maps meeting
TEST texture_memory_layout_c(void) {
    uint32_t a[4], b[4];
    unsigned m, n, sm, sn, h, k;

    CHECK_CALL(tmem_apart_in(WL_GX_TMEM_C));
    for (m = 0; m < 8u; m++) {
        wl_gx_shadow_tmem(m, 0, WL_GX_TMEM_C, a);
        ASSERT_EQ(0u, wl_gx_shadow_tmem_unlike(WL_GX_TEX_RGBA8, 64, 64, 7, a) & WL_GX_TMEM_UNLIKE_LIBOGC);
        ASSERT_EQ(0u, wl_gx_shadow_tmem_unlike(WL_GX_TEX_RGBA8, 64, 64, 7, a) & WL_GX_TMEM_STRICT);
        wl_gx_shadow_tmem(m, 1, WL_GX_TMEM_C, a);
        ASSERT_EQ(0u, wl_gx_shadow_tmem_unlike(WL_GX_TEX_C8, 128, 128, 8, a) & WL_GX_TMEM_UNLIKE_LIBOGC);
        for (sm = 0; sm < 2u; sm++) {
            wl_gx_shadow_tmem(m, sm, WL_GX_TMEM_C, a);
            a[1] *= 2u;
            a[3] *= m < 6u && sm == 0u ? 2u : 1u;
            ASSERT(a[2] + a[3] <= 0xF8000u);
            for (n = m + 1u; n < 8u; n++) {
                for (sn = 0; sn < 2u; sn++) {
                    wl_gx_shadow_tmem(n, sn, WL_GX_TMEM_C, b);
                    b[1] *= 2u;
                    b[3] *= n < 6u && sn == 0u ? 2u : 1u;
                    for (h = 0; h < 2u; h++) {
                        for (k = 0; k < 2u; k++) {
                            ASSERT_FALSE(spans_meet(a[2u * h], a[2u * h + 1u], b[2u * k], b[2u * k + 1u]));
                        }
                    }
                }
            }
        }
    }
    // (gx-hang's: a 32-bit texture's halves of two sizes on map 0; the strict check: 256x256 RGBA8 is 128K a
    // half, more than a 32K half holds)
    wl_gx_shadow_tmem(0, 0, WL_GX_TMEM_APART, a);
    ASSERT(wl_gx_shadow_tmem_unlike(WL_GX_TEX_RGBA8, 64, 64, 1, a) & WL_GX_TMEM_TWO_SIZES);
    wl_gx_shadow_tmem(5, 1, WL_GX_TMEM_APART, a);
    ASSERT(wl_gx_shadow_tmem_unlike(WL_GX_TEX_C8, 64, 64, 1, a) & WL_GX_TMEM_CI_TLUT_BANK);
    wl_gx_shadow_tmem(1, 0, WL_GX_TMEM_C, a);
    ASSERT_EQ(WL_GX_TMEM_EVEN_SHORT | WL_GX_TMEM_ODD_SHORT, wl_gx_shadow_tmem_unlike(WL_GX_TEX_RGBA8, 256, 256, 1, a));
    PASS();
}

TEST tlut_slots_8k_apart(void) {
    // (the SDK's GX.pdf 8.6.3: each entry copied 16 times, a 256-entry table 8K on an 8K boundary, in the odd
    // bank, out of every map's region; 8 slots, 4 with gxtmemshare)
    static const WlGxTmemLayout k_layouts[4] = {WL_GX_TMEM_APART, WL_GX_TMEM_SHARED, WL_GX_TMEM_B, WL_GX_TMEM_C};
    static const uint16_t pal[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    uint32_t a[2], b[2], m[4];
    unsigned l, n, k, set, h;

    for (l = 0; l < 4u; l++) {
        unsigned slots = k_layouts[l] == WL_GX_TMEM_SHARED ? 4u : 8u;

        for (n = 0; n < WL_GX_TLUT_REGIONS; n++) {
            wl_gx_shadow_tlut_tmem(n, k_layouts[l], false, a);
            ASSERT_EQ(0x2000u, a[1]);
            ASSERT_EQ(0u, a[0] % 0x2000u);
            ASSERT(a[0] >= 0x80000u && a[0] + a[1] <= 0x100000u);
            for (k = 0; k < WL_GX_TLUT_REGIONS; k++) {
                wl_gx_shadow_tlut_tmem(k, k_layouts[l], false, b);
                ASSERT_EQ(n % slots == k % slots, a[0] == b[0]);
            }
            for (k = 0; k < 8u; k++) {
                for (set = 0; set < 2u; set++) {
                    wl_gx_shadow_tmem(k, set, k_layouts[l], m);
                    for (h = 0; h < 2u; h++) {
                        ASSERT_FALSE(spans_meet(a[0], a[1], m[2u * h], m[2u * h + 1u]));
                    }
                }
            }
        }
    }
    // (tlut512: as before card 20)
    wl_gx_shadow_tlut_tmem(3, WL_GX_TMEM_C, true, a);
    ASSERT_EQ(0xF8600u, a[0]);
    ASSERT_EQ(0x200u, a[1]);
    wl_gx_shadow_tlut_tmem(17, WL_GX_TMEM_C, true, a);
    ASSERT_EQ(0xFA800u, a[0]);
    // a slot's bytes valid while no load overlapped them: slots 0 and 8 share 8K, slots 0 and 1 do not
    wl_gx_shadow_tlut_layout(WL_GX_TMEM_C, false);
    ASSERT_EQ(0x0101u, wl_gx_shadow_tlut_sharing(8));
    ASSERT(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2));
    ASSERT(wl_gx_shadow_tlut_differs(1, pal[1], sizeof pal[1], 2));
    ASSERT_FALSE(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2));
    ASSERT(wl_gx_shadow_tlut_differs(8, pal[1], sizeof pal[1], 2));
    ASSERT(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2)); // (slot 8's load overwrote it)
    ASSERT_FALSE(wl_gx_shadow_tlut_differs(1, pal[1], sizeof pal[1], 2));
    wl_gx_shadow_tlut_forget(8); // (wl_gx_tlut_load's: slot 0 too)
    ASSERT(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2));
    // packed, the shadow as before: no slot forgets another
    wl_gx_shadow_tlut_layout(WL_GX_TMEM_C, true);
    ASSERT_EQ(0x0001u, wl_gx_shadow_tlut_sharing(0));
    ASSERT(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2));
    ASSERT(wl_gx_shadow_tlut_differs(8, pal[1], sizeof pal[1], 2));
    ASSERT_FALSE(wl_gx_shadow_tlut_differs(0, pal[0], sizeof pal[0], 2));
    wl_gx_shadow_tlut_layout(WL_GX_TMEM_C, false);
    PASS();
}

// The TLUTs' memory out of every texture cache's reach in layout C, as far as a cache can reach: a mipmapped
// texture's even half taken twice and a 32-bit mipmapped one's odd half twice (the SDK's GX.pdf 8.6.1: "the actual
// cache memory usage will be twice the sum of the even and odd sizes"; Dolphin's TMEM.cpp). Maps 6 and 7 have no
// room for a doubled odd half: only the separate alphas' I4 go there, as the maps' cache never puts the textures
// of logical maps 0-5 on them.
TEST tlut_memory_out_of_every_cache(void) {
    uint32_t t[2], m[4];
    unsigned slot, map, set, l;
    bool held;

    for (slot = 0; slot < 8u; slot++) {
        wl_gx_shadow_tlut_tmem(slot, WL_GX_TMEM_C, false, t);
        for (map = 0; map < 8u; map++) {
            for (set = 0; set < 2u; set++) {
                wl_gx_shadow_tmem(map, set, WL_GX_TMEM_C, m);
                ASSERT_FALSE(spans_meet(t[0], t[1], m[0], 2u * m[1]));
                ASSERT_FALSE(spans_meet(t[0], t[1], m[2], (map < 6u ? 2u : 1u) * m[3]));
            }
        }
    }
    wl_gx_shadow_maps_cache(true);
    (void)wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_maps_begin();
    for (l = 0; l < 64u; l++) {
        const uint32_t key[WL_GX_MAP_KEY_WORDS] = {l, 2, 3, 0x100u + l, 0xFFFFFF};

        ASSERT(wl_gx_shadow_map_bind(l % 6u, key, &held) < 6u);
    }
    (void)wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_maps_begin();
    PASS();
}

// A frame's start forgets every slot (each palette a frame reads loaded in it), but with the switch tlutkeep.
TEST tlut_slots_forgotten_each_frame(void) {
    static const uint16_t pal[4] = {1, 2, 3, 4};

    wl_gx_shadow_tlut_layout(WL_GX_TMEM_C, false);
    ASSERT_FALSE(wl_gx_shadow_tlut_kept());
    ASSERT(wl_gx_shadow_tlut_differs(2, pal, sizeof pal, 2));
    ASSERT_FALSE(wl_gx_shadow_tlut_differs(2, pal, sizeof pal, 2));
    ASSERT(wl_gx_shadow_tlut_frame());
    ASSERT(wl_gx_shadow_tlut_differs(2, pal, sizeof pal, 2));
    wl_gx_shadow_tlut_keep(true);
    ASSERT(wl_gx_shadow_tlut_kept());
    ASSERT_FALSE(wl_gx_shadow_tlut_frame());
    ASSERT_FALSE(wl_gx_shadow_tlut_differs(2, pal, sizeof pal, 2));
    wl_gx_shadow_tlut_keep(false);
    wl_gx_shadow_tlut_forget(WL_GX_SHADOW_TLUT_SLOTS);
    PASS();
}

TEST arrays_sent_when_they_differ(void) {
    static uint8_t data[64];
    uint32_t calls, sent, calls0, sent0;

    wl_gx_shadow_forget();
    wl_gx_shadow_array_counts(&calls0, &sent0);
    ASSERT(wl_gx_shadow_array(0, data, 12, false));
    ASSERT_FALSE(wl_gx_shadow_array(0, data, 12, false));
    ASSERT(wl_gx_shadow_array(0, data, 16, false));
    ASSERT(wl_gx_shadow_array(0, data + 16, 16, false));
    ASSERT(wl_gx_shadow_array(0, data + 16, 16, true)); // (gxarrayall)
    wl_gx_shadow_array_forget();
    ASSERT(wl_gx_shadow_array(0, data + 16, 16, false));
    wl_gx_shadow_forget();
    ASSERT(wl_gx_shadow_array(0, data + 16, 16, false));
    wl_gx_shadow_array_counts(&calls, &sent);
    ASSERT_EQ(7u, calls - calls0);
    ASSERT_EQ(6u, sent - sent0);
    PASS();
}

static void stats_now(WlGxDirectStats *out) {
    memset(out, 0, sizeof *out);
    wl_gx_shadow_stats(out);
}

// The transform unit's flush after every token (gx_direct.h): a point through the host's direct layer, which
// counts what the console sends; if a token was sent since the point before, the point is flushed first.
static WlGxDirectStats g_last;

static int flushed_point(void) {
    const uint32_t words[3] = {0, 0, 0};
    WlGxDirectStats now;
    int flushes;

    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words, 3);
    wl_gx_direct_primitive_end();
    wl_gx_direct_stats(&now);
    flushes = (int)(now.flushes - g_last.flushes);
    if (now.tokens != g_last.tokens && flushes == 0) {
        flushes = -1; // (a token, put off or not, and no flush after it)
    }
    g_last = now;
    return flushes;
}

// Every token is followed by the flush before the next direct primitive: a fence's token put off past the
// flush its caller asked for (sent at a change of state, at the latest primitive, at a poll or a wait), one
// sent at once (the switch gxfenceeager), wl_gx_sync's.
TEST every_token_followed_by_the_flush(void) {
    WlGxDirectStats a, b;
    WlGxDirectLayout layout;
    WlGxBisect bisect;
    const uint8_t blend[3] = {1, 2, 3}, blend2[3] = {3, 2, 1};
    uint32_t f;
    unsigned n;

    ASSERT_EQ(WL_OK, wl_gx_init());
    memset(&bisect, 0, sizeof bisect);
    wl_gx_bisect_set(&bisect);
    memset(&layout, 0, sizeof layout);
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_stats(&g_last);
    ASSERT(flushed_point() >= 0); // (the flush after begin)
    // (a fence put off, the caller's flush spent by the next point; the token at a change of state, flushed)
    (void)wl_gx_fence();
    wl_gx_direct_flush_after(); // (as xbox/gpu's made_fence asks)
    ASSERT(wl_gx_shadow_token_deferred());
    wl_gx_direct_stats(&a);
    ASSERT(flushed_point() >= 0);
    ASSERT(flushed_point() >= 0);
    ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, blend, sizeof blend));
    ASSERT(flushed_point() >= 0);
    wl_gx_direct_stats(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_EQ(2u, b.flushes - a.flushes); // (the caller's, and the one after the token)
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    // (at the latest primitive of the same state)
    (void)wl_gx_fence();
    wl_gx_direct_flush_after();
    wl_gx_direct_stats(&a);
    for (n = 0; n < WL_GX_SHADOW_TOKEN_LATE; n++) {
        ASSERT(flushed_point() >= 0);
    }
    wl_gx_direct_stats(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_EQ(2u, b.flushes - a.flushes);
    // (a poll, and a wait: the token sent then, the next point flushed)
    f = wl_gx_fence();
    ASSERT(flushed_point() >= 0);
    ASSERT(wl_gx_fence_passed(f));
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    ASSERT_EQ(1, flushed_point());
    f = wl_gx_fence();
    ASSERT(flushed_point() >= 0);
    ASSERT(wl_gx_fence_wait(f));
    ASSERT_EQ(1, flushed_point());
    ASSERT_EQ(0, flushed_point());
    // (wl_gx_sync's token)
    ASSERT(wl_gx_sync());
    ASSERT_EQ(1, flushed_point());
    // (the switch gxfenceeager: at once, flushed after)
    bisect.fence_eager = true;
    wl_gx_bisect_set(&bisect);
    (void)wl_gx_fence();
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, blend2, sizeof blend2));
    ASSERT_EQ(1, flushed_point());
    bisect.fence_eager = false;
    wl_gx_bisect_set(&bisect);
    wl_gx_shutdown();
    PASS();
}

// The switch gxdrawsync (wl_gx_direct_draw_sync): off, a primitive's end waits for nothing and sends no token; on,
// each primitive's end is one wait (WlGxDirectStats.draw_syncs) with its token, the next primitive flushed after it.
TEST draw_sync_waits_after_each_primitive(void) {
    WlGxDirectStats a, b;
    WlGxDirectLayout layout;
    WlGxBisect bisect;

    ASSERT_EQ(WL_OK, wl_gx_init());
    memset(&bisect, 0, sizeof bisect);
    wl_gx_bisect_set(&bisect);
    memset(&layout, 0, sizeof layout);
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_stats(&g_last);
    ASSERT(flushed_point() >= 0); // (the flush after begin)
    wl_gx_direct_stats(&a);
    ASSERT_EQ(0, flushed_point());
    ASSERT_EQ(0, flushed_point());
    wl_gx_direct_stats(&b);
    ASSERT_EQ(0u, b.draw_syncs - a.draw_syncs);
    ASSERT_EQ(0u, b.tokens - a.tokens);
    wl_gx_direct_draw_sync(true);
    wl_gx_direct_stats(&a);
    ASSERT_EQ(-1, flushed_point()); // (no flush before it, its own token after it: the next one's flush)
    ASSERT_EQ(1, flushed_point());
    ASSERT_EQ(1, flushed_point());
    wl_gx_direct_stats(&b);
    ASSERT_EQ(3u, b.draw_syncs - a.draw_syncs);
    ASSERT_EQ(3u, b.tokens - a.tokens);
    ASSERT_EQ(0u, b.draw_sync_timeouts - a.draw_sync_timeouts);
    wl_gx_direct_draw_sync(false);
    ASSERT_EQ(1, flushed_point()); // (the last wait's token)
    ASSERT_EQ(0, flushed_point());
    wl_gx_direct_stats(&a);
    ASSERT_EQ(b.draw_syncs, a.draw_syncs);
    wl_gx_shutdown();
    PASS();
}

TEST batches_cut_by_state_and_tokens(void) {
    WlGxDirectStats a, b;
    static uint8_t data[16];
    const uint8_t blend[3] = {1, 2, 3};

    wl_gx_shadow_forget();
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u); // (whatever came before: a primitive of its own)
    stats_now(&a);
    // (two primitives of the same state: one batch; the arrays' writes cut none)
    ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, blend, sizeof blend));
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    ASSERT(wl_gx_shadow_array(1, data, 12, false));
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    // (a token between two primitives cuts the batch, alone)
    wl_gx_shadow_token();
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    stats_now(&b);
    ASSERT_EQ(3u, b.primitives - a.primitives);
    ASSERT_EQ(2u, b.batches - a.batches);
    ASSERT_EQ(1u, b.batch_breaks[WL_GX_FIFO_STATE] - a.batch_breaks[WL_GX_FIFO_STATE]);
    ASSERT_EQ(1u, b.batch_alone[WL_GX_FIFO_STATE] - a.batch_alone[WL_GX_FIFO_STATE]);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_EQ(1u, b.token_alone - a.token_alone);
    PASS();
}

TEST tokens_put_off_to_a_cut(void) {
    WlGxDirectStats a, b;
    const uint8_t blend[3] = {4, 5, 6};
    unsigned n;

    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    stats_now(&a);
    // (put off: not due before a primitive of the same state, due before one after a change of state)
    wl_gx_shadow_token_defer();
    wl_gx_shadow_token_defer(); // (two fences, one token)
    ASSERT(wl_gx_shadow_token_deferred());
    ASSERT_FALSE(wl_gx_shadow_token_due());
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, blend, sizeof blend));
    ASSERT(wl_gx_shadow_token_due());
    wl_gx_shadow_token();
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_EQ(1u, b.batches - a.batches); // (the token and the state cut the same batch)
    ASSERT_EQ(0u, b.token_alone - a.token_alone);
    // (due at the latest before the WL_GX_SHADOW_TOKEN_LATE'th primitive of one batch)
    wl_gx_shadow_token_defer();
    for (n = 1; n < WL_GX_SHADOW_TOKEN_LATE; n++) {
        ASSERT_FALSE(wl_gx_shadow_token_due());
        wl_gx_shadow_fifo(WL_GX_FIFO_VERTEX, 3u);
    }
    ASSERT(wl_gx_shadow_token_due());
    wl_gx_shadow_token();
    // (a token sent for another reason takes the one put off with it)
    wl_gx_shadow_token_defer();
    wl_gx_shadow_token();
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    PASS();
}

// A point through the direct layer (the host's, which counts what the console's sends)
static void fence_point(void) {
    const uint32_t words[3] = {0, 0, 0};

    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words, 3);
    wl_gx_direct_primitive_end();
}

// A fence (wl_gx_fence) through the GX layer: its token put off, sent before the next primitive after a
// change of state, before the WL_GX_SHADOW_TOKEN_LATE'th primitive at the latest, and at once when the
// fence (or a later one) is polled or waited for, not for an older one; with the switch gxfenceeager
// (WlGxBisect.fence_eager) at once.
TEST a_fence_token_waits_for_a_cut_or_a_poll(void) {
    WlGxDirectStats a, b;
    WlGxDirectLayout layout;
    WlGxBisect bisect;
    const uint8_t blend_a[3] = {7, 8, 9};
    uint32_t f1, f2, f3, f4;
    unsigned n;

    ASSERT_EQ(WL_OK, wl_gx_init());
    memset(&bisect, 0, sizeof bisect);
    wl_gx_bisect_set(&bisect);
    memset(&layout, 0, sizeof layout);
    wl_gx_direct_layout(&layout);
    fence_point();
    // (the next primitive of the same state: still put off; one after a change of state: sent before it)
    stats_now(&a);
    f1 = wl_gx_fence();
    ASSERT(f1 != 0u);
    ASSERT(wl_gx_shadow_token_deferred());
    fence_point();
    stats_now(&b);
    ASSERT_EQ(0u, b.tokens - a.tokens);
    ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_BLEND, blend_a, sizeof blend_a));
    fence_point();
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    // (at the latest before the WL_GX_SHADOW_TOKEN_LATE'th primitive of the same state)
    stats_now(&a);
    (void)wl_gx_fence();
    for (n = 1; n < WL_GX_SHADOW_TOKEN_LATE; n++) {
        fence_point();
    }
    stats_now(&b);
    ASSERT_EQ(0u, b.tokens - a.tokens);
    fence_point();
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    // (polled: at once, one token for two fences; a poll of an older fence, or of one already sent, sends none)
    stats_now(&a);
    f2 = wl_gx_fence();
    f3 = wl_gx_fence();
    ASSERT(wl_gx_fence_passed(f1));
    stats_now(&b);
    ASSERT_EQ(0u, b.tokens - a.tokens);
    ASSERT(wl_gx_shadow_token_deferred());
    ASSERT(wl_gx_fence_passed(f2));
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    ASSERT(wl_gx_fence_passed(f3));
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    // (waited for: at once too)
    f4 = wl_gx_fence();
    ASSERT(wl_gx_fence_wait(f4));
    stats_now(&b);
    ASSERT_EQ(2u, b.tokens - a.tokens);
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    // (the switch gxfenceeager: the token at once)
    bisect.fence_eager = true;
    wl_gx_bisect_set(&bisect);
    stats_now(&a);
    (void)wl_gx_fence();
    stats_now(&b);
    ASSERT_EQ(1u, b.tokens - a.tokens);
    ASSERT_FALSE(wl_gx_shadow_token_deferred());
    bisect.fence_eager = false;
    wl_gx_bisect_set(&bisect);
    wl_gx_shutdown();
    PASS();
}

// GX's maps as a cache: a texture found where it is, a new one put where nothing another stage reads is, the
// TEV's orders following the maps, wl/platform's own loads making their maps their own again, and the switch off.
TEST maps_as_a_cache(void) {
    static const uint32_t ka[WL_GX_MAP_KEY_WORDS] = {1, 2, 3, 0x100, 0xFFFFFF};
    static const uint32_t kb[WL_GX_MAP_KEY_WORDS] = {1, 2, 3, 0x200, 0xFFFFFF};
    static const uint32_t kc[WL_GX_MAP_KEY_WORDS] = {1, 2, 3, 0x300, 0xFFFFFF};
    WlTevProgram p;
    WlTevSend send;
    WlGxDirectStats st;
    bool held = true;

    wl_gx_shadow_maps_cache(true);
    ASSERT(wl_gx_shadow_maps_cache_on());
    (void)wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_forget();
    wl_gx_shadow_maps_followed();
    // (map 0 empty: A there; B then to an empty map, A's kept)
    ASSERT_EQ(0u, wl_gx_shadow_map_bind(0, ka, &held));
    ASSERT_FALSE(held);
    ASSERT_FALSE(wl_gx_shadow_maps_moved());
    ASSERT_EQ(1u, wl_gx_shadow_map_bind(0, kb, &held));
    ASSERT_FALSE(held);
    ASSERT_EQ(1u, wl_gx_shadow_map_of(0));
    ASSERT(wl_gx_shadow_maps_moved());
    // (a program applied reads the map its logical map went to: its order held, the maps followed)
    wl_tev_recipe(&p, WL_GX_RECIPE_TEX_MODULATE);
    ASSERT_EQ(0, p.stages[0].texmap);
    wl_tev_shadow_plan(&p, WL_TEV_APPLY_CHANGES, &send);
    ASSERT_FALSE(wl_gx_shadow_maps_moved());
    ASSERT_FALSE(wl_tev_shadow_order_moved(0, p.stages[0].texcoord, 1, p.stages[0].channel));
    // (A again: held in map 0, the order moved back, sent once)
    wl_gx_shadow_stats(&st);
    ASSERT_EQ(0u, wl_gx_shadow_map_bind(0, ka, &held));
    ASSERT(held);
    ASSERT(wl_gx_shadow_maps_moved());
    ASSERT(wl_tev_shadow_order_moved(0, p.stages[0].texcoord, 0, p.stages[0].channel));
    ASSERT_FALSE(wl_tev_shadow_order_moved(0, p.stages[0].texcoord, 0, p.stages[0].channel));
    {
        WlGxDirectStats after;

        wl_gx_shadow_stats(&after);
        ASSERT_EQ(1u, after.tex_map_hits - st.tex_map_hits);
        ASSERT_EQ(1u, after.tex_map_orders - st.tex_map_orders);
    }
    // (another logical map's bind of A shares map 0; its C then goes to an empty map, not over map 0 that
    // logical map 0 reads, nor over map 1)
    ASSERT_EQ(0u, wl_gx_shadow_map_bind(1, ka, &held));
    ASSERT(held);
    ASSERT_EQ(2u, wl_gx_shadow_map_bind(1, kc, &held));
    ASSERT_FALSE(held);
    // (B found in map 1, which no logical map read)
    ASSERT_EQ(1u, wl_gx_shadow_map_bind(2, kb, &held));
    ASSERT(held);
    // (the empty maps filled, then the one bound longest ago that no other logical map reads; maps 6 and 7
    // never another logical map's)
    {
        uint32_t k[WL_GX_MAP_KEY_WORDS] = {1, 2, 3, 0x400, 0xFFFFFF};

        ASSERT_EQ(3u, wl_gx_shadow_map_bind(3, k, &held));
        k[3] = 0x500;
        ASSERT_EQ(4u, wl_gx_shadow_map_bind(3, k, &held));
        k[3] = 0x600;
        ASSERT_EQ(5u, wl_gx_shadow_map_bind(3, k, &held));
        k[3] = 0x700;
        ASSERT_EQ(3u, wl_gx_shadow_map_bind(3, k, &held));
        ASSERT_FALSE(held);
    }
    // (wl/platform's own loads: the maps they load their own logical maps' again; all forgotten frees all)
    ASSERT(wl_gx_shadow_texture_forget(0xFFu));
    ASSERT_EQ(1u, wl_gx_shadow_map_of(1));
    ASSERT_EQ(5u, wl_gx_shadow_map_bind(5, ka, &held));
    ASSERT_FALSE(held);
    // (off: every texture on its logical map)
    wl_gx_shadow_maps_cache(false);
    ASSERT_EQ(4u, wl_gx_shadow_map_bind(4, ka, &held));
    ASSERT_FALSE(held);
    ASSERT_EQ(2u, wl_gx_shadow_map_of(2));
    wl_gx_shadow_maps_cache(true);
    PASS();
}

// The TEV's plan (wl_tev_shadow_plan, its stages compared as words): each stage's calls those of the fields
// that differ from the stage GX holds, field by field as before (texture maps moved by the cache included),
// every call for a stage GX does not hold, for random programs changed a few fields at a time.
static uint32_t g_plan_rng = 0x1234567u;
static unsigned plan_rnd(unsigned n) {
    g_plan_rng = g_plan_rng * 1664525u + 1013904223u;
    return (g_plan_rng >> 8) % n;
}

static uint8_t plan_reference(const WlTevStage *now, const WlTevStage *was) {
    uint8_t send = 0;

    if (now->texcoord != was->texcoord || now->texmap != was->texmap || now->channel != was->channel) {
        send |= WL_TEV_SEND_ORDER;
    }
    if (now->ras_swap != was->ras_swap || now->tex_swap != was->tex_swap) {
        send |= WL_TEV_SEND_SWAP;
    }
    send |= now->kcsel != was->kcsel ? WL_TEV_SEND_KCSEL : 0;
    send |= now->kasel != was->kasel ? WL_TEV_SEND_KASEL : 0;
    send |= memcmp(now->color.in, was->color.in, 4) ? WL_TEV_SEND_COLOR_IN : 0;
    send |= memcmp(&now->color.op, &was->color.op, 5) ? WL_TEV_SEND_COLOR_OP : 0;
    send |= memcmp(now->alpha.in, was->alpha.in, 4) ? WL_TEV_SEND_ALPHA_IN : 0;
    send |= memcmp(&now->alpha.op, &was->alpha.op, 5) ? WL_TEV_SEND_ALPHA_OP : 0;
    return send;
}

static void plan_byte_change(WlTevStage *st) {
    uint8_t *b = (uint8_t *)st;
    unsigned at = plan_rnd(sizeof *st);

    b[at] = at == 1 ? (uint8_t)(plan_rnd(3) == 0 ? WL_TEV_NONE : plan_rnd(WL_TEV_TEXMAPS)) : (uint8_t)plan_rnd(256);
}

TEST tev_plan_sends_the_fields_that_differ(void) {
    static const uint32_t ka[WL_GX_MAP_KEY_WORDS] = {9, 2, 3, 0x100, 0xFFFFFF};
    static const uint32_t kb[WL_GX_MAP_KEY_WORDS] = {9, 2, 3, 0x200, 0xFFFFFF};
    WlTevStage held[WL_TEV_MAX_STAGES];
    uint32_t known = 0;
    WlTevProgram p;
    WlTevSend send;
    bool kept;

    // (logical map 0 on map 1: the stages that read it held as reading map 1)
    wl_gx_shadow_maps_cache(true);
    (void)wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_forget();
    (void)wl_gx_shadow_map_bind(0, ka, &kept);
    (void)wl_gx_shadow_map_bind(0, kb, &kept);
    ASSERT_EQ(1u, wl_gx_shadow_map_of(0));
    memset(&p, 0, sizeof p);
    p.stage_count = WL_TEV_MAX_STAGES;
    for (unsigned i = 0; i < WL_TEV_MAX_STAGES; i++) {
        for (unsigned n = 0; n < 8; n++) {
            plan_byte_change(&p.stages[i]);
        }
        p.stages[i].ras_swap &= 3u;
        p.stages[i].tex_swap &= 3u;
    }
    for (unsigned round = 0; round < 2000; round++) {
        p.stage_count = (uint8_t)(1u + plan_rnd(WL_TEV_MAX_STAGES));
        for (unsigned n = plan_rnd(4); n > 0; n--) {
            WlTevStage *st = &p.stages[plan_rnd(p.stage_count)];

            plan_byte_change(st);
            st->ras_swap &= 3u;
            st->tex_swap &= 3u;
        }
        wl_tev_shadow_plan(&p, WL_TEV_APPLY_CHANGES, &send);
        for (unsigned i = 0; i < p.stage_count; i++) {
            WlTevStage moved = p.stages[i];
            uint8_t expect;

            if (moved.texmap < WL_TEV_TEXMAPS) {
                moved.texmap = (uint8_t)wl_gx_shadow_map_of(moved.texmap);
            }
            expect = (known & (1u << i)) ? plan_reference(&moved, &held[i]) : (uint8_t)WL_TEV_SEND_STAGE;
            ASSERT_EQ(expect, send.stages[i]);
            if (expect != 0) {
                held[i] = moved;
                known |= 1u << i;
            }
        }
    }
    PASS();
}

// wl_gx_shadow_same is memcmp's == 0 at every length up to a projection's and every misalignment, a byte changed
// anywhere (a float's sign alone too: -0 and 0 differ, as the bytes do)
TEST same_is_memcmp(void) {
    static uint8_t a[80], b[80];
    unsigned n, oa, ob, at, i;

    for (i = 0; i < sizeof a; i++) {
        a[i] = (uint8_t)(i * 37u + 5u);
    }
    for (oa = 0; oa < 4; oa++) {
        for (ob = 0; ob < 4; ob++) {
            for (n = 0; n <= WL_GX_SHADOW_VALUE_MAX; n++) {
                memcpy(b + ob, a + oa, n);
                ASSERT(wl_gx_shadow_same(a + oa, b + ob, n));
                for (at = 0; at < n; at++) {
                    b[ob + at] ^= 0x80u;
                    ASSERT_FALSE(wl_gx_shadow_same(a + oa, b + ob, n));
                    b[ob + at] ^= 0x80u;
                }
            }
        }
    }
    PASS();
}

// One run of the shadows' decisions over a fixed sequence of setters, binds and matrix loads (values drawn from
// small sets, so that most repeat): each answer and the FIFO's bytes after it, as a hash.
static uint32_t g_rng;

static uint32_t rng(void) {
    g_rng = g_rng * 1664525u + 1013904223u;
    return g_rng >> 8;
}

static uint32_t mix(uint32_t h, uint32_t v) {
    return (h ^ v) * 16777619u;
}

// (mode 0: as by default; 1: the switch gxshadowold; 2: d3d8glue4old's, no setter's test in place)
static uint32_t shadow_run(int mode) {
    static const float pick[4] = {0.0f, -0.0f, 1.0f, 0.5f};
    uint64_t fifo[WL_GX_FIFO_KINDS], start[WL_GX_FIFO_KINDS];
    uint32_t h = 2166136261u, step, k, calls, sent, calls0, sent0;
    bool held;

    wl_gx_shadow_set_old(mode == 1);
    wl_gx_shadow_set_inline(mode != 2);
    g_rng = 12345u;
    wl_gx_shadow_maps_cache(true);
    (void)wl_gx_shadow_texture_forget(0xFFu);
    wl_gx_shadow_forget();
    wl_gx_direct_position_matrix(NULL);
    wl_gx_shadow_fifo_counts(start);
    wl_gx_shadow_counts(&calls0, &sent0);
    for (step = 0; step < 20000u; step++) {
        uint32_t what = rng() % 6u;

        if (what == 0) {
            // (a setter's value: bytes at an odd place, every key's length)
            static const uint8_t lengths[WL_GX_SHADOW_KEYS] = {68, 16, 16, 4, 3, 1, 5, 2, 1};
            uint8_t value[1 + WL_GX_SHADOW_VALUE_MAX];
            WlGxShadowKey key = (WlGxShadowKey)(rng() % WL_GX_SHADOW_KEYS);

            memset(value, 0, sizeof value);
            value[1 + rng() % lengths[key]] = (uint8_t)(rng() % 2u);
            h = mix(h, wl_gx_shadow_differs(key, value + 1, lengths[key]));
        } else if (what == 1) {
            uint32_t key[WL_GX_MAP_KEY_WORDS] = {1, 2, 3, 0x100u * (rng() % 12u), 0xFFFFFFu};

            key[rng() % WL_GX_MAP_KEY_WORDS] ^= rng() % 2u;
            h = mix(h, wl_gx_shadow_map_bind(rng() % 8u, key, &held));
            h = mix(h, held);
        } else if (what == 2) {
            float m[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};

            m[rng() % 3u][rng() % 4u] = pick[rng() % 4u];
            wl_gx_direct_position_matrix(rng() % 8u == 0 ? NULL : (const float(*)[4])m);
        } else if (what == 3) {
            float m[4][3][4];

            memset(m, 0, sizeof m);
            for (k = 0; k < 4; k++) {
                m[k][rng() % 3u][rng() % 4u] = pick[rng() % 4u];
            }
            wl_gx_direct_position_matrices((const float(*)[3][4])m, 1u + rng() % 4u);
        } else if (what == 4) {
            float m[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};

            m[rng() % 2u][rng() % 4u] = pick[rng() % 4u];
            wl_gx_direct_texgen(rng() % 3u, (WlGxDirectTexSource)(rng() % 2u), rng() % 8u == 0 ? NULL : m);
        } else if (rng() % 64u == 0) {
            wl_gx_shadow_forget();
        }
        wl_gx_shadow_fifo_counts(fifo);
        for (k = 0; k < WL_GX_FIFO_KINDS; k++) {
            h = mix(h, (uint32_t)(fifo[k] - start[k]));
        }
        wl_gx_shadow_counts(&calls, &sent);
        h = mix(mix(h, calls - calls0), sent - sent0);
    }
    wl_gx_shadow_set_old(false);
    wl_gx_shadow_set_inline(true);
    return h;
}

// The switch gxshadowold changes how the shadows compare, not what they decide: the same answers and the same
// commands counted (each kind's FIFO bytes after each step) for the same sequence
// (and the setters' calls counted: the switch d3d8glue4old's, every setter's compare a call, decides alike too)
TEST old_compares_decide_alike(void) {
    uint32_t now = shadow_run(0);

    ASSERT_EQ(shadow_run(1), now);
    ASSERT_EQ(shadow_run(2), now);
    ASSERT_EQ(shadow_run(0), now);
    PASS();
}

SUITE(gx_shadow_suite) {
    RUN_TEST(tev_plan_sends_the_fields_that_differ);
    RUN_TEST(batches_cut_by_state_and_tokens);
    RUN_TEST(tokens_put_off_to_a_cut);
    RUN_TEST(a_fence_token_waits_for_a_cut_or_a_poll);
    RUN_TEST(texture_binds_write_what_differs);
    RUN_TEST(texture_tlut_register);
    RUN_TEST(texture_regions);
    RUN_TEST(texture_memory_apart);
    RUN_TEST(texture_memory_layout_c);
    RUN_TEST(texture_memory_b_as_libogc);
    RUN_TEST(tlut_slots_8k_apart);
    RUN_TEST(tlut_memory_out_of_every_cache);
    RUN_TEST(tlut_slots_forgotten_each_frame);
    RUN_TEST(arrays_sent_when_they_differ);
    RUN_TEST(maps_as_a_cache);
    RUN_TEST(every_token_followed_by_the_flush);
    RUN_TEST(draw_sync_waits_after_each_primitive);
    RUN_TEST(same_is_memcmp);
    RUN_TEST(old_compares_decide_alike);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_shadow_suite);
    GREATEST_MAIN_END();
}
