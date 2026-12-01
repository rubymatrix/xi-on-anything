// SPDX-License-Identifier: MIT
// The FIFO read back's record and search (gx_fifo_verify.h, the switch "fifoverify"): the record of what a
// primitive's writer meant against the pipe's own loops (gx_pipe_words.h) over a recorder, and the search
// through windows of synthetic FIFO bytes (a transform unit's flush strip before the primitive, a primitive at an
// odd address, byte-swapped indices, a window cut short).
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_fifo_verify.h"

// the pipe as the FIFO sees it: each store's bytes, big-endian, in order
typedef struct {
    uint8_t byte[8192];
    unsigned count;
} Rec;

static void rec_push(Rec *r, unsigned size, uint32_t value) {
    unsigned i;

    for (i = 0; i < size; i++) {
        if (r->count < sizeof r->byte) {
            r->byte[r->count++] = (uint8_t)(value >> (8u * (size - 1u - i)));
        }
    }
}

#define WL_PIPE_T Rec *
#define WL_PIPE_W32(pipe, v) rec_push((pipe), 4, (v))
#define WL_PIPE_W16(pipe, v) rec_push((pipe), 2, (v))
#include "wl/platform/gx_pipe_words.h"

static WlGxFifoRecord g_rec;
static Rec g_pipe;

static uint32_t words_of[4][16];
static const uint32_t *vertex_ptr[4];

static void make_words(void) {
    unsigned v, i;

    for (v = 0; v < 4; v++) {
        for (i = 0; i < 16; i++) {
            words_of[v][i] = 0x3F800000u ^ (v * 0x01010101u + i * 0x9e3779b9u);
        }
        vertex_ptr[v] = words_of[v];
    }
}

// the record's vertex bytes (after the command's three) against the pipe's
static bool record_is_pipe(void) {
    return g_rec.count == 3u + g_pipe.count && g_rec.count <= WL_GX_FIFO_VERIFY_BYTES &&
           memcmp(g_rec.byte + 3, g_pipe.byte, g_pipe.count) == 0;
}

TEST record_matches_the_index_loops(void) {
    // (layouts as gx_direct_wii.c orders them: indices alone, indices around words, words around indices)
    static const uint8_t orders[][6] = {{0}, {0, 0, 0, 0, 0}, {0, 1, 0}, {0, 2, 0, 0}, {0, 0, 1, 0, 0, 0},
                                        {3, 0}, {0, 1, 0, 2, 0}};
    static const uint8_t counts[] = {1, 5, 3, 4, 6, 2, 5};
    uint32_t indices[9], n, words, wide, o;

    make_words();
    for (n = 0; n < 9; n++) {
        indices[n] = 0x1000u + n * 0x0101u + (n & 1u) * 0x3Cu; // (two different bytes in each)
    }
    for (o = 0; o < sizeof counts; o++) {
        for (n = 0; n <= 9; n++) {
            for (words = 0; words <= 3; words++) {
                for (wide = 0; wide < 2; wide++) {
                    wl_gx_fifo_record_begin(&g_rec, 0x97, (uint16_t)n);
                    wl_gx_fifo_record_vertices_index(&g_rec, orders[o], counts[o], indices, 0x10u, n, words_of[0],
                                                     words);
                    g_pipe.count = 0;
                    if (wide) {
                        wl_gx_pipe_vertices_index64(&g_pipe, orders[o], counts[o], indices, 0x10u, n, words_of[0],
                                                    words);
                    } else {
                        wl_gx_pipe_vertices_index(&g_pipe, orders[o], counts[o], indices, 0x10u, n, words_of[0],
                                                  words);
                    }
                    ASSERT_EQ(0x97, g_rec.byte[0]);
                    ASSERT_EQ(n, (uint32_t)(g_rec.byte[1] << 8 | g_rec.byte[2]));
                    ASSERTm("the record is the pipe's stream", record_is_pipe());
                    ASSERT(g_rec.indices <= n);
                    if (n != 0) {
                        ASSERT_EQ((uint16_t)(indices[0] - 0x10u), g_rec.index[0]);
                    }
                }
            }
        }
    }
    // (indices NULL: vertex v's index is v)
    wl_gx_fifo_record_begin(&g_rec, 0x90, 3);
    wl_gx_fifo_record_vertices_index(&g_rec, orders[1], counts[1], NULL, 0, 3, NULL, 0);
    g_pipe.count = 0;
    wl_gx_pipe_vertices_index64(&g_pipe, orders[1], counts[1], NULL, 0, 3, NULL, 0);
    ASSERT(record_is_pipe());
    ASSERT_EQ(3u, g_rec.indices);
    PASS();
}

TEST record_matches_the_word_and_position_loops(void) {
    uint32_t indices[4] = {7, 300, 9, 0x1857}, n, v;

    make_words();
    for (n = 0; n <= 4; n++) {
        wl_gx_fifo_record_begin(&g_rec, 0x98 | 7, (uint16_t)n);
        for (v = 0; v < n; v++) {
            wl_gx_fifo_record_words(&g_rec, vertex_ptr[v], 7);
        }
        g_pipe.count = 0;
        wl_gx_pipe_vertices64(&g_pipe, vertex_ptr, n, 7);
        ASSERT(record_is_pipe());

        // (wl_gx_direct_vertices_position_index's stores: the index, then the vertex's words past `skip`)
        wl_gx_fifo_record_begin(&g_rec, 0x90 | 7, (uint16_t)n);
        wl_gx_fifo_record_position_index(&g_rec, indices, 2, 0, n, vertex_ptr, 3, 4);
        g_pipe.count = 0;
        for (v = 0; v < n; v++) {
            rec_push(&g_pipe, 2, (uint16_t)(indices[v] - 2u));
            wl_gx_pipe_words64(&g_pipe, vertex_ptr[v] + 3, 4);
        }
        ASSERT(record_is_pipe());
    }
    PASS();
}

// a window: `before` bytes of other commands, then what the record meant from byte `from` on, at most `take`
static uint32_t window_of(uint8_t *w, uint32_t before, uint32_t take) {
    uint32_t i, n = g_rec.count < take ? g_rec.count : take;

    for (i = 0; i < before; i++) {
        w[i] = (uint8_t)(0x61 + i * 7u); // (BP writes and such)
    }
    memcpy(w + before, g_rec.byte, n);
    return before + n;
}

TEST search_finds_the_primitive_after_a_flush_strip(void) {
    static const uint8_t five[] = {0, 0, 0, 0, 0};
    uint32_t indices[8] = {0x1840, 0x1857, 0x1858, 0x1859, 0x185a, 0x185b, 0x185d, 0x185e};
    const uint32_t zeros[8] = {0};
    uint8_t w[512];
    uint32_t bytes;
    WlGxFifoMatch m;

    // (the flush strip: the same command and count, every index 0, just before)
    wl_gx_fifo_record_begin(&g_rec, 0x9F, 8);
    wl_gx_fifo_record_vertices_index(&g_rec, five, 5, zeros, 0, 8, NULL, 0);
    bytes = window_of(w, 13, 1024);
    ASSERT_EQ(13u + 3u + 80u, bytes);
    wl_gx_fifo_record_begin(&g_rec, 0x9F, 8);
    wl_gx_fifo_record_vertices_index(&g_rec, five, 5, indices, 0, 8, NULL, 0);
    memcpy(w + bytes, g_rec.byte, g_rec.count);
    m = wl_gx_fifo_find(&g_rec, w, bytes + g_rec.count);
    ASSERT_EQ(WL_GX_FIFO_MATCH, m.verdict);
    ASSERT_EQ(bytes, m.at);
    PASS();
}

TEST search_finds_an_odd_address_and_tells_swapped_indices(void) {
    // (card 19's hang dumps: 5 indices a vertex, read in 16-bit halves from an even address the bytes
    // "57 18 57 18" look swapped; the stream begins at an odd byte, and from there it is "18 57 18 57")
    static const uint8_t five[] = {0, 0, 0, 0, 0};
    uint32_t indices[6] = {0x1856, 0x1840, 0x1857, 0x1858, 0x1859, 0x185a}, v, k;
    uint8_t w[256];
    uint32_t bytes;
    WlGxFifoMatch m;

    wl_gx_fifo_record_begin(&g_rec, 0x90 | 7, 6);
    wl_gx_fifo_record_vertices_index(&g_rec, five, 5, indices, 0, 6, NULL, 0);
    bytes = window_of(w, 5, 1024); // (a BP write's five bytes: the command at an odd address)
    m = wl_gx_fifo_find(&g_rec, w, bytes);
    ASSERT_EQ(WL_GX_FIFO_MATCH, m.verdict);
    ASSERT_EQ(5u, m.at);
    ASSERT_EQ(0x18, w[5 + 3 + 20]);
    ASSERT_EQ(0x57, w[5 + 3 + 21]);
    ASSERT_EQ(6u, g_rec.indices);

    // (the same with each index's bytes swapped: found, differing at the first index's first byte)
    for (v = 0; v < 6u; v++) {
        for (k = 0; k < 5u; k++) {
            w[5 + 3 + v * 10u + k * 2u] = (uint8_t)indices[v];
            w[5 + 3 + v * 10u + k * 2u + 1u] = (uint8_t)(indices[v] >> 8);
        }
    }
    m = wl_gx_fifo_find(&g_rec, w, bytes);
    ASSERT_EQ(WL_GX_FIFO_DIFFER, m.verdict);
    ASSERT_EQ(5u, m.at);
    ASSERT_EQ(3u, m.first_difference);
    PASS();
}

TEST search_tells_a_missing_command_and_a_short_window(void) {
    static const uint8_t one[] = {0};
    uint32_t indices[40], i;
    uint8_t w[256];
    uint32_t bytes;
    WlGxFifoMatch m;

    for (i = 0; i < 40u; i++) {
        indices[i] = i * 3u;
    }
    wl_gx_fifo_record_begin(&g_rec, 0x90 | 7, 40);
    wl_gx_fifo_record_vertices_index(&g_rec, one, 1, indices, 0, 40, NULL, 0);
    bytes = window_of(w, 9, 50); // (cut off within the primitive)
    m = wl_gx_fifo_find(&g_rec, w, bytes);
    ASSERT_EQ(WL_GX_FIFO_SHORT, m.verdict);
    ASSERT_EQ(9u, m.at);
    ASSERT_EQ(50u, m.first_difference);
    m = wl_gx_fifo_find(&g_rec, w, 9);
    ASSERT_EQ(WL_GX_FIFO_NOT_FOUND, m.verdict);
    // (a primitive longer than the record keeps: its first bytes compared, all counted)
    wl_gx_fifo_record_begin(&g_rec, 0x90 | 7, 2000);
    for (i = 0; i < 2000u; i++) {
        wl_gx_fifo_record_index(&g_rec, (uint16_t)i);
    }
    ASSERT_EQ(3u + 4000u, g_rec.count);
    ASSERT_EQ((unsigned)WL_GX_FIFO_VERIFY_INDICES, g_rec.indices);
    PASS();
}

SUITE(gx_fifo_verify_suite) {
    RUN_TEST(record_matches_the_index_loops);
    RUN_TEST(record_matches_the_word_and_position_loops);
    RUN_TEST(search_finds_the_primitive_after_a_flush_strip);
    RUN_TEST(search_finds_an_odd_address_and_tells_swapped_indices);
    RUN_TEST(search_tells_a_missing_command_and_a_short_window);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_fifo_verify_suite);
    GREATEST_MAIN_END();
}
