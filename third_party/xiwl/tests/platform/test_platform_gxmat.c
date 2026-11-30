// SPDX-License-Identifier: MIT
// gxmat (wave fps13): the projection's shadow compared where the matrix is (gx_shadow.h
// wl_gx_shadow_projection_differs) gives wl_gx_shadow_differs' answers and counts for the 68-byte value made as before,
// with the setters' test in place on and off and with gxshadowold; wl_gx_shadow_copy copies; the display lists'
// recorders with a store a store (gx_direct_list_words.c) write the bytes of the byte-at-a-time ones (gx_direct_list.c,
// the switch d3d8gxmatold) for layouts of indices, runs of words and matrix bytes, at every byte alignment, and fail
// alike.
#include "wl/platform/gx_shadow.h"

#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_direct_list.h"

static uint32_t g_rng = 0x12345678u;

static uint32_t rnd(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

// a pool of projections: four bases, and copies of them with one word changed (a bit, -0.0 for 0.0, a NaN's payload)
#define POOL 12
static float g_pool[POOL][4][4];

static void pool_make(void) {
    unsigned p, r, c;

    for (p = 0; p < 4; p++) {
        for (r = 0; r < 4; r++) {
            for (c = 0; c < 4; c++) {
                g_pool[p][r][c] = (float)(p + 1u) * 0.25f + (float)(r * 4u + c) * 0.5f;
            }
        }
        g_pool[p][3][0] = 0.0f;
    }
    for (p = 4; p < POOL; p++) {
        uint32_t w;
        const unsigned at = rnd() % 16u;

        memcpy(g_pool[p], g_pool[p % 4u], sizeof g_pool[p]);
        memcpy(&w, &g_pool[p][at / 4u][at % 4u], sizeof w);
        w ^= p == 5 ? 0x80000000u : p == 6 ? 0x7FC00001u : 1u << (rnd() % 32u);
        memcpy(&g_pool[p][at / 4u][at % 4u], &w, sizeof w);
    }
    {
        const uint32_t neg_zero = 0x80000000u;

        memcpy(&g_pool[7][3][0], &neg_zero, sizeof neg_zero); // (-0.0 where base 3 has 0.0: another value)
    }
}

// the answers of `n` calls of a sequence (the same seed: the same sequence) by the way asked for, and the counts
static void run_projections(bool gxmat_old, uint32_t seed, unsigned n, uint8_t *answers, uint32_t *calls,
                            uint32_t *sent) {
    unsigned i;
    uint32_t c0, s0;

    wl_gx_shadow_set_gxmat_old(gxmat_old);
    wl_gx_shadow_forget();
    wl_gx_shadow_counts(&c0, &s0);
    g_rng = seed;
    for (i = 0; i < n; i++) {
        const unsigned p = rnd() % 3u == 0 ? rnd() % POOL : (i / 8u) % 2u; // (mostly runs of two: many hits)
        const bool ortho = rnd() % 5u == 0;

        if (gxmat_old) {
            float value[17];

            memcpy(value, g_pool[p], 16 * sizeof(float));
            value[16] = ortho ? 1.0f : 0.0f;
            answers[i] = wl_gx_shadow_differs(WL_GX_SHADOW_PROJECTION, value, sizeof value);
        } else {
            answers[i] = wl_gx_shadow_projection_differs((const float(*)[4])g_pool[p], ortho);
        }
        if (rnd() % 97u == 0) {
            wl_gx_shadow_forget(); // (GX set behind the shadow)
        }
    }
    wl_gx_shadow_counts(calls, sent);
    *calls -= c0;
    *sent -= s0;
    wl_gx_shadow_set_gxmat_old(false);
}

TEST projection_in_place_answers_as_the_value_did(void) {
    static uint8_t a[4000], b[4000];
    unsigned way;

    pool_make();
    // (way 0: the test in place on; 1: off, every call by the call (d3d8glue4old); 2: gxshadowold's memcmp)
    for (way = 0; way < 3; way++) {
        uint32_t ca, sa, cb, sb, hits = 0, seed;

        wl_gx_shadow_set_inline(way != 1);
        wl_gx_shadow_set_old(way == 2);
        for (seed = 1; seed < 6; seed++) {
            run_projections(true, seed * 7919u, sizeof a, a, &ca, &sa);
            run_projections(false, seed * 7919u, sizeof b, b, &cb, &sb);
            ASSERT_MEM_EQ(a, b, sizeof a);
            ASSERT_EQ(ca, cb);
            ASSERT_EQ(sa, sb);
            ASSERT(sa < ca); // (some held)
            ASSERT(sa > 100u); // (and many sent)
            hits += ca - sa;
        }
        ASSERT(hits > 1000u);
    }
    wl_gx_shadow_set_inline(true);
    wl_gx_shadow_set_old(false);
    PASS();
}

TEST projection_held_is_the_value(void) {
    // (what the call keeps: m's words then 1.0f or 0.0f, as the value the old way made)
    float m[4][4];
    float one = 1.0f;
    uint32_t one_bits;
    unsigned i;

    for (i = 0; i < 16; i++) {
        m[i / 4u][i % 4u] = (float)i - 3.5f;
    }
    memcpy(&one_bits, &one, sizeof one_bits);
    ASSERT_EQ(one_bits, WL_GX_SHADOW_ORTHO_WORD(true));
    ASSERT_EQ(0u, WL_GX_SHADOW_ORTHO_WORD(false));
    wl_gx_shadow_forget();
    ASSERT(wl_gx_shadow_projection_differs((const float(*)[4])m, true));
    ASSERT_MEM_EQ(m, wl_gx_shadow_keys.values[WL_GX_SHADOW_PROJECTION], sizeof m);
    ASSERT_EQ(one_bits, wl_gx_shadow_keys.values[WL_GX_SHADOW_PROJECTION][16]);
    ASSERT_FALSE(wl_gx_shadow_projection_differs((const float(*)[4])m, true));
    ASSERT(wl_gx_shadow_projection_differs((const float(*)[4])m, false)); // (the kind alone)
    {
        float value[17];

        memcpy(value, m, sizeof m);
        value[16] = 0.0f;
        ASSERT_FALSE(wl_gx_shadow_differs(WL_GX_SHADOW_PROJECTION, value, sizeof value)); // (the old way's value)
        value[16] = 1.0f;
        ASSERT(wl_gx_shadow_differs(WL_GX_SHADOW_PROJECTION, value, sizeof value));
        ASSERT_FALSE(wl_gx_shadow_projection_differs((const float(*)[4])m, true));
    }
    PASS();
}

TEST shadow_copy_copies(void) {
    uint32_t src[16], dst[18];
    const uint32_t *copied = dst + 1;
    unsigned i, words;

    for (words = 1; words <= 16; words++) {
        for (i = 0; i < 16; i++) {
            src[i] = rnd();
        }
        memset(dst, 0xA5, sizeof dst);
        switch (words) { // (constant lengths, as the matrices' copies are)
        case 9: wl_gx_shadow_copy(dst + 1, src, 36); break;
        case 12: wl_gx_shadow_copy(dst + 1, src, 48); break;
        case 16: wl_gx_shadow_copy(dst + 1, src, 64); break;
        default: wl_gx_shadow_copy(dst + 1, src, 4u * words); break;
        }
        ASSERT_MEM_EQ(src, copied, 4u * words);
        ASSERT_EQ(0xA5A5A5A5u, dst[0]);
        ASSERT_EQ(0xA5A5A5A5u, dst[1 + words]);
    }
    PASS();
}

// ---- the lists' recorders ------------------------------------------------------------------------------------------

#define LIST_MEM 8192u
static uint8_t g_mem_a[LIST_MEM] __attribute__((aligned(32)));
static uint8_t g_mem_b[LIST_MEM] __attribute__((aligned(32)));

typedef struct {
    uint8_t order[12];
    unsigned order_count;
    uint32_t count; // words a vertex
    unsigned nb;    // matrix bytes (0: wl_gx_list_rec_index)
    uint32_t indices[64];
    uint8_t matrix[2 * 64]; // (by a vertex's index: indices less the base under 64)
    uint32_t words[64];
    uint32_t base;
    bool no_indices;
} ListCase;

static void case_make(ListCase *c) {
    unsigned i;
    uint32_t total = 0;

    memset(c, 0, sizeof *c);
    c->order_count = 1u + rnd() % 8u;
    for (i = 0; i < c->order_count; i++) {
        c->order[i] = rnd() % 3u == 0 ? 0u : (uint8_t)(1u + rnd() % 5u);
        total += c->order[i];
    }
    c->count = rnd() % 4u == 0 ? 0u : total - (total != 0 && rnd() % 3u == 0 ? 1u : 0u);
    c->nb = rnd() % 3u;
    c->base = rnd() % 4u == 0 ? 0u : rnd() % 1000u;
    c->no_indices = rnd() % 6u == 0;
    for (i = 0; i < 64; i++) {
        c->indices[i] = c->base + rnd() % 64u;
        c->matrix[2u * i] = (uint8_t)rnd();
        c->matrix[2u * i + 1u] = (uint8_t)rnd();
    }
    for (i = 0; i < 64; i++) {
        c->words[i] = rnd();
    }
}

// a recording of `prims` primitives of the case's vertices by the way asked for: its bytes (0: failed) in mem
static uint32_t record(const ListCase *c, bool bytes_way, uint8_t *mem, unsigned prims, bool overfill,
                       WlGxListRec *out) {
    WlGxListRec r;
    unsigned p;

    wl_gx_shadow_set_gxmat_old(bytes_way);
    memset(mem, 0xEE, LIST_MEM);
    if (!wl_gx_list_rec_begin(&r, mem, LIST_MEM)) {
        return 0xFFFFFFFFu;
    }
    for (p = 0; p < prims; p++) {
        const uint32_t n = 1u + (rnd() % 40u), first = rnd() % 20u, split = n / 2u; // (first + n <= 64)

        wl_gx_list_rec_primitive(&r, (WlGxDirectPrim)(rnd() % 7u), n + (overfill && p == prims - 1u ? 1u : 0u));
        // (two calls into the one primitive, the second starting where the first ended)
        if (c->nb == 0) {
            wl_gx_list_rec_index(&r, c->order, c->order_count, c->no_indices ? NULL : c->indices + first, c->base,
                                 split, c->words, c->count);
            wl_gx_list_rec_index(&r, c->order, c->order_count, c->no_indices ? NULL : c->indices + first + split,
                                 c->base, n - split, c->words, c->count);
        } else {
            wl_gx_list_rec_matrix_index(&r, c->nb, c->matrix, c->order, c->order_count,
                                        c->no_indices ? NULL : c->indices + first, c->base, split, c->words, c->count);
            wl_gx_list_rec_matrix_index(&r, c->nb, c->matrix, c->order, c->order_count,
                                        c->no_indices ? NULL : c->indices + first + split, c->base, n - split,
                                        c->words, c->count);
        }
    }
    *out = r;
    wl_gx_shadow_set_gxmat_old(false);
    return wl_gx_list_rec_end(&r);
}

TEST list_words_write_the_bytes(void) {
    unsigned k, made = 0, failed = 0;

    for (k = 0; k < 3000; k++) {
        ListCase c;
        WlGxListRec ra, rb;
        uint32_t ba, bb, seed;
        const unsigned prims = 1u + rnd() % 6u;
        const bool overfill = rnd() % 10u == 0;

        case_make(&c);
        seed = rnd();
        g_rng = seed;
        ba = record(&c, true, g_mem_a, prims, overfill, &ra);
        g_rng = seed;
        bb = record(&c, false, g_mem_b, prims, overfill, &rb);
        ASSERT_EQ(ba, bb);
        ASSERT_MEM_EQ(g_mem_a, g_mem_b, LIST_MEM); // (the bytes, and nothing past them written)
        ASSERT_EQ(ra.at - ra.start, rb.at - rb.start);
        ASSERT_EQ(ra.primitives, rb.primitives);
        ASSERT_EQ(ra.vertices, rb.vertices);
        ASSERT_EQ(ra.failed, rb.failed);
        made += ba != 0 ? 1u : 0u;
        failed += ra.failed ? 1u : 0u;
    }
    ASSERT(made > 1500u);
    ASSERT(failed > 50u);
    PASS();
}

TEST list_words_fail_where_the_bytes_do(void) {
    // (room for less than the vertices: both fail and write nothing past the room)
    ListCase c;
    WlGxListRec ra, rb;
    static uint8_t a[64] __attribute__((aligned(32))), b[64] __attribute__((aligned(32)));
    unsigned way;

    case_make(&c);
    c.order_count = 2;
    c.order[0] = 0;
    c.order[1] = 3;
    c.count = 3;
    c.nb = 0;
    for (way = 0; way < 2; way++) {
        WlGxListRec *r = way == 0 ? &ra : &rb;
        uint8_t *m = way == 0 ? a : b;

        memset(m, 0xEE, 64);
        wl_gx_shadow_set_gxmat_old(way == 0);
        ASSERT(wl_gx_list_rec_begin(r, m, 32));
        wl_gx_list_rec_primitive(r, WL_GX_DIRECT_TRIANGLES, 3);
        wl_gx_list_rec_index(r, c.order, c.order_count, c.indices, c.base, 3, c.words, c.count); // (3 x 14 > 29)
        ASSERT(r->failed);
        ASSERT_EQ(0u, wl_gx_list_rec_end(r));
    }
    wl_gx_shadow_set_gxmat_old(false);
    ASSERT_MEM_EQ(a, b, sizeof a);
    PASS();
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_TEST(projection_in_place_answers_as_the_value_did);
    RUN_TEST(projection_held_is_the_value);
    RUN_TEST(shadow_copy_copies);
    RUN_TEST(list_words_write_the_bytes);
    RUN_TEST(list_words_fail_where_the_bytes_do);
    GREATEST_MAIN_END();
}
