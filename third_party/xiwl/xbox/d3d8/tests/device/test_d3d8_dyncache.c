// SPDX-License-Identifier: MIT
// dyncache: dynarrays' arrays made from the guest's bytes in one pass (vbcache.c d3d8_dyn_make: a vertex's words at a
// time, each line of the block zeroed in the data cache before its first word, the guest's bytes asked for ahead) give
// the words of the columns (the switch d3d8dyncacheold: an element a pass, as before) to the bit, for every shape the
// direct path takes and more (v0; 0 to 4 coordinate sets; the normal or none; colour 0, colour 1, both or none), with
// the elements in one stream, in two (v0 and the normal, the rest) or each in its own, strides from 12 to 80 bytes,
// streams starting at two phases of a line, and every vertex count from 1 to 70 (the block's last line, the vertices
// that zero what they write themselves) and some to 4095 (blocks to 256 KB, past the data cache's 32 KB and the L2's);
// then strides under the elements' bytes (4: each vertex's v0 overlapping the next's) and past two lines (68, 200, and
// 1100 past the distance's 1024 bytes: the lanes stepping an element a vertex). The block alone is written: the lines
// around it never (on PowerPC, the big-endian build's, dcbz is qemu's own and zeroes 32 bytes, so a line zeroed past
// the block, or after a word was stored in it, shows here), and its padding past the last word is the pattern it held
// or zero. Off PowerPC, where the pass has no dcbz or dcbt, the test's hooks stand in for them (d3d8_dyn_set_hooks) and
// watch them: every line zeroed is the block's and holds no stored word yet, every line of the block is zeroed, every
// line asked for is in an element's bytes (from the line after its first read's to the last byte dyn_element checks)
// and asked for once, and v0's lines from its 16th vertex to the middle of a draw of 40 or more are asked for.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum { GUARD = 96, ARENA = 3u << 20, PATTERN = 0xA5, COUNT_MAX = 4095, LINES_MAX = COUNT_MAX * 2u + 8u };

static uint8_t *g_arena;      // the guest's bytes (random)
static uint8_t *g_mem[2];     // a block with GUARD bytes of the pattern on each side, rows and columns
static size_t g_mem_bytes;
static uint32_t g_seed = 0x2545F491u;

static uint32_t rnd(void) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

// the stream layouts: every element in stream 0; v0 and the normal in 0, the rest in 1; each its own
enum { ONE = 0, TWO, EACH, LAYOUTS };

typedef struct Shape {
    uint32_t nreg, colors, m, layout, pad, phase, stride; // (stride: every stream's, else its elements' bytes + pad)
    bool lit;
} Shape;

#if !(defined(__powerpc__) || defined(__PPC__))
// (the hooks in dcbz's and dcbt's place, off PowerPC: what they were asked for, the one pass's block and elements)
#define HOOKS 1
static struct {
    uintptr_t lo, hi;              // the block (none: lo == hi, as for the columns)
    uint8_t zeroed[LINES_MAX];     // its lines zeroed
    uint32_t zeros, zero_out, zero_stored, touches, touch_out, touch_twice, nt;
    const uint8_t *el[9];          // the elements' bytes at the first vertex, their strides and own bytes
    uint32_t el_s[9], el_bytes[9], nel, m;
    uint32_t touched[4u * COUNT_MAX + 64u]; // (the arena's lines asked for, g_touch_count's to clear)
} g_w;
static uint8_t g_touch_count[ARENA / 32u];

// dcbz's: the line holding `at` zeroed, where it is the block's and none of its words is stored yet (the words are the
// arena's, never zero, and were the pattern before)
static void watch_zero(uintptr_t at) {
    const uintptr_t line = at & ~(uintptr_t)31u;
    uint32_t *const q = (uint32_t *)line;
    uint32_t i;

    g_w.zeros++;
    if (line < g_w.lo || line >= g_w.hi) {
        g_w.zero_out++; // (not zeroed: not the test's to write)
        return;
    }
    for (i = 0; i < 8u; i++) {
        g_w.zero_stored += q[i] != 0u && q[i] != 0xA5A5A5A5u ? 1u : 0u;
    }
    memset(q, 0, 32u);
    g_w.zeroed[(line - g_w.lo) / 32u] = 1;
}

// dcbt's: the line holding `at` in one of the draw's elements' checked bytes, from the line after its first read's
static void watch_touch(uintptr_t at) {
    uint32_t k;

    g_w.touches++;
    for (k = 0; k < g_w.nel; k++) {
        const uintptr_t p = (uintptr_t)g_w.el[k];

        if (at >= (p & ~(uintptr_t)31u) + 32u && at <= p + (g_w.m - 1u) * g_w.el_s[k] + g_w.el_bytes[k] - 1u) {
            break;
        }
    }
    if (k == g_w.nel || at < (uintptr_t)g_arena || at >= (uintptr_t)g_arena + ARENA) {
        g_w.touch_out++;
        return;
    }
    k = (uint32_t)((at - (uintptr_t)g_arena) / 32u);
    if (g_touch_count[k]++ != 0) {
        g_w.touch_twice++;
    } else if (g_w.nt < sizeof g_w.touched / sizeof g_w.touched[0]) {
        g_w.touched[g_w.nt++] = k;
    }
}

static void watch_element(const uint8_t *p, uint32_t s, uint32_t bytes) {
    g_w.el[g_w.nel] = p;
    g_w.el_s[g_w.nel] = s;
    g_w.el_bytes[g_w.nel++] = bytes;
}

// (before a make: the block it may zero, nothing seen yet)
static void watch_start(const D3d8DynEls *e, uint32_t m, const uint32_t *block, uint32_t bytes) {
    uint32_t j;

    while (g_w.nt != 0) {
        g_touch_count[g_w.touched[--g_w.nt]] = 0;
    }
    g_w.lo = (uintptr_t)block;
    g_w.hi = (uintptr_t)block + bytes;
    memset(g_w.zeroed, 0, bytes / 32u);
    g_w.zeros = g_w.zero_out = g_w.zero_stored = g_w.touches = g_w.touch_out = g_w.touch_twice = 0;
    g_w.nel = 0;
    g_w.m = m;
    watch_element(e->pos, e->s_pos, 12u);
    for (j = 0; j < e->nreg; j++) {
        watch_element(e->coord[j], e->s_coord[j], 8u);
    }
    if (e->lit) {
        watch_element(e->normal, e->s_normal, 12u);
    }
    for (j = 0; j < 2u; j++) {
        if (e->colors >> j & 1u) {
            watch_element(e->color[j], e->s_color[j], 4u);
        }
    }
}
#else
#define HOOKS 0
#endif

// the elements at the arena's start (plus `phase` bytes) as the layout lays them, each stream's stride its elements'
// bytes plus `pad`
static void lay_out(const Shape *sh, D3d8DynEls *e) {
    uint32_t off[3] = {0}, stride[3], j, k, n = 0;
    const uint8_t *base[3];
    uint8_t st[16], *at[16];
    uint32_t size[16];

    memset(e, 0, sizeof *e);
    e->nreg = sh->nreg;
    e->lit = sh->lit;
    e->colors = sh->colors;
    // (the elements in the words' order: v0, the coordinate sets, the normal, the colours)
    size[n] = 12u, st[n++] = 0;
    for (j = 0; j < sh->nreg; j++) {
        size[n] = 8u, st[n++] = sh->layout == ONE ? 0u : sh->layout == TWO ? 1u : (uint8_t)(1u + j);
    }
    if (sh->lit) {
        size[n] = 12u, st[n++] = sh->layout == EACH ? 5u : 0u;
    }
    for (j = 0; j < 2u; j++) {
        if (sh->colors >> j & 1u) {
            size[n] = 4u, st[n++] = sh->layout == ONE ? 0u : sh->layout == TWO ? 1u : (uint8_t)(6u + j);
        }
    }
    // (EACH: each element its own stream, laid one after another; else stream 0 then stream 1)
    if (sh->layout == EACH) {
        uint32_t place = sh->phase;

        for (k = 0; k < n; k++) {
            at[k] = g_arena + place;
            stride[0] = sh->stride != 0 ? sh->stride : size[k] + sh->pad;
            place += stride[0] * sh->m + 64u;
            size[k] |= stride[0] << 8; // (the stride kept with it)
        }
    } else {
        for (k = 0; k < n; k++) {
            const uint32_t s = st[k] != 0 ? 1u : 0u;

            off[s] += size[k];
        }
        stride[0] = sh->stride != 0 ? sh->stride : off[0] + sh->pad;
        stride[1] = sh->stride != 0 ? sh->stride : off[1] + sh->pad;
        base[0] = g_arena + sh->phase;
        base[1] = base[0] + stride[0] * sh->m + 64u + sh->phase;
        off[0] = off[1] = 0;
        for (k = 0; k < n; k++) {
            const uint32_t s = st[k] != 0 ? 1u : 0u;

            at[k] = (uint8_t *)base[s] + off[s];
            off[s] += size[k];
            size[k] |= stride[s] << 8;
        }
    }
    k = 0;
    e->pos = at[k], e->s_pos = size[k] >> 8, e->st_pos = st[k], k++;
    for (j = 0; j < sh->nreg; j++, k++) {
        e->coord[j] = at[k], e->s_coord[j] = size[k] >> 8, e->st_coord[j] = st[k];
    }
    if (sh->lit) {
        e->normal = at[k], e->s_normal = size[k] >> 8, e->st_normal = st[k], k++;
    }
    for (j = 0; j < 2u; j++) {
        if (sh->colors >> j & 1u) {
            e->color[j] = at[k], e->s_color[j] = size[k] >> 8, e->st_color[j] = st[k], k++;
        }
    }
}

static uint32_t words_of(const Shape *sh) {
    return 3u + 2u * sh->nreg + (sh->lit ? 3u : 0u) + (sh->colors & 1u) + (sh->colors >> 1 & 1u);
}

// vertex v's word i as the arrays hold it (a FLOAT's bits; a D3DCOLOR's ARGB as RGBA)
static uint32_t expect(const D3d8DynEls *e, uint32_t v, uint32_t i) {
    uint32_t j;

    if (i < 3u) {
        return wl_rd_le32(e->pos + v * e->s_pos + 4u * i);
    }
    i -= 3u;
    for (j = 0; j < e->nreg; j++, i -= 2u) {
        if (i < 2u) {
            return wl_rd_le32(e->coord[j] + v * e->s_coord[j] + 4u * i);
        }
    }
    if (e->lit) {
        if (i < 3u) {
            return wl_rd_le32(e->normal + v * e->s_normal + 4u * i);
        }
        i -= 3u;
    }
    for (j = 0; j < 2u; j++) {
        if (e->colors >> j & 1u) {
            if (i == 0) {
                const uint32_t argb = wl_rd_le32(e->color[j] + v * e->s_color[j]);

                return argb << 8 | argb >> 24;
            }
            i--;
        }
    }
    return 0xDEADBEEFu;
}

// the shape made both ways into blocks GUARD bytes into g_mem[0] (one pass) and g_mem[1] (columns): every word the
// reference's, the padding the pattern or zero, the guards the pattern
static enum greatest_test_res one_shape(const Shape *sh) {
    const uint32_t count = words_of(sh), bytes = (sh->m * count * 4u + 31u) & ~31u;
    D3d8DynEls e;
    uint32_t k, v, i;

    lay_out(sh, &e);
    ASSERT(bytes + 2u * GUARD <= g_mem_bytes);
    ASSERT(sh->m <= COUNT_MAX);
    // (every element's bytes in the arena)
    ASSERT(e.pos + (sh->m - 1u) * e.s_pos + 12u <= g_arena + ARENA);
    for (i = 0; i < e.nreg; i++) {
        ASSERT(e.coord[i] + (sh->m - 1u) * e.s_coord[i] + 8u <= g_arena + ARENA);
    }
    ASSERT(!e.lit || e.normal + (sh->m - 1u) * e.s_normal + 12u <= g_arena + ARENA);
    for (i = 0; i < 2u; i++) {
        ASSERT(!(e.colors >> i & 1u) || e.color[i] + (sh->m - 1u) * e.s_color[i] + 4u <= g_arena + ARENA);
    }
    for (k = 0; k < 2u; k++) {
        uint8_t *const mem = g_mem[k];
        uint32_t *const block = (uint32_t *)(void *)(mem + GUARD);

        memset(mem, PATTERN, bytes + 2u * GUARD);
#if HOOKS
        watch_start(&e, sh->m, block, k != 0 ? 0u : bytes); // (the columns: no line theirs to zero)
#endif
        ASSERT(d3d8_dyn_make(&e, sh->m, block, bytes, k != 0));
#if HOOKS
        if (g_w.zero_out != 0 || g_w.zero_stored != 0 || g_w.touch_out != 0 || g_w.touch_twice != 0) {
            fprintf(stderr, "dyncache: nreg %u lit %d colors %u layout %u pad %u stride %u phase %u m %u: %u of %u "
                    "zeroed outside the block, %u stored words zeroed, %u of %u touches outside the elements, %u "
                    "twice\n", (unsigned)sh->nreg, sh->lit, (unsigned)sh->colors, (unsigned)sh->layout,
                    (unsigned)sh->pad, (unsigned)sh->stride, (unsigned)sh->phase, (unsigned)sh->m,
                    (unsigned)g_w.zero_out, (unsigned)g_w.zeros, (unsigned)g_w.zero_stored, (unsigned)g_w.touch_out,
                    (unsigned)g_w.touches, (unsigned)g_w.touch_twice);
            FAIL();
        }
        if (k != 0) {
            ASSERT_EQ(0u, g_w.zeros + g_w.touches); // (the columns: neither)
        } else {
            for (i = 0; i < bytes / 32u; i++) {
                if (!g_w.zeroed[i]) {
                    fprintf(stderr, "dyncache: nreg %u lit %d colors %u layout %u pad %u stride %u phase %u m %u: "
                            "line %u of %u not zeroed\n", (unsigned)sh->nreg, sh->lit, (unsigned)sh->colors,
                            (unsigned)sh->layout, (unsigned)sh->pad, (unsigned)sh->stride, (unsigned)sh->phase,
                            (unsigned)sh->m, (unsigned)i, (unsigned)(bytes / 32u));
                    FAIL();
                }
            }
            if (sh->m >= 40u) {
                // (v0's lane: its element's line at each vertex from the 16th (past any distance's 16 vertices of 4
                // bytes) to the middle asked for, before the last vertices that ask for none)
                for (v = 16u; v <= sh->m / 2u; v++) {
                    const uintptr_t at = (uintptr_t)(e.pos + v * e.s_pos);

                    if (g_touch_count[(at - (uintptr_t)g_arena) / 32u] == 0) {
                        fprintf(stderr, "dyncache: nreg %u lit %d colors %u layout %u pad %u stride %u phase %u m "
                                "%u: v0's line at vertex %u not asked for\n", (unsigned)sh->nreg, sh->lit,
                                (unsigned)sh->colors, (unsigned)sh->layout, (unsigned)sh->pad,
                                (unsigned)sh->stride, (unsigned)sh->phase, (unsigned)sh->m, (unsigned)v);
                        FAIL();
                    }
                }
            }
        }
#endif
        for (v = 0; v < sh->m; v++) {
            for (i = 0; i < count; i++) {
                const uint32_t want = expect(&e, v, i), got = block[v * count + i];

                if (want != got) {
                    fprintf(stderr, "dyncache: %s, nreg %u lit %d colors %u layout %u pad %u phase %u m %u: vertex %u "
                            "word %u %08x, not %08x\n", k != 0 ? "columns" : "one pass", (unsigned)sh->nreg, sh->lit,
                            (unsigned)sh->colors, (unsigned)sh->layout, (unsigned)sh->pad, (unsigned)sh->phase,
                            (unsigned)sh->m, (unsigned)v, (unsigned)i, (unsigned)got, (unsigned)want);
                    FAIL();
                }
            }
        }
        for (i = sh->m * count; i < bytes / 4u; i++) {
            ASSERT(block[i] == 0u || block[i] == 0xA5A5A5A5u); // (the padding: zeroed with its line, or as it was)
        }
        for (i = 0; i < GUARD; i++) {
            ASSERT_EQ(PATTERN, mem[i]);                   // (no line before the block)
            ASSERT_EQ(PATTERN, mem[GUARD + bytes + i]); // (nor past it)
        }
    }
    PASS();
}

static const uint32_t k_counts[] = {127, 128, 129, 255, 256, 257, 511, 1001, 1025, 2047, 4095};

// every shape, layout, padding and phase: the vertex counts 1 to 70, then the larger ones
TEST every_shape_and_layout_gives_the_columns_words_and_writes_its_block_alone(void) {
    Shape sh;
    uint32_t nreg, colors, lit, layout, pad, phase, n;

    for (nreg = 0; nreg <= D3D8_STAGES; nreg++) {
        for (lit = 0; lit < 2u; lit++) {
            for (colors = 0; colors < 4u; colors++) {
                for (layout = 0; layout < LAYOUTS; layout++) {
                    for (pad = 0; pad < 2u; pad++) {
                        for (phase = 0; phase < 2u; phase++) {
                            memset(&sh, 0, sizeof sh);
                            sh.nreg = nreg;
                            sh.lit = lit != 0;
                            sh.colors = colors;
                            sh.layout = layout;
                            sh.pad = pad != 0 ? (layout == ONE ? 16u : 4u) : 0u; // (strides 12 to 80)
                            sh.phase = phase != 0 ? 20u : 0u;
                            // (the larger counts at the first padding and phase: their blocks' middles alike)
                            const uint32_t larger = pad == 0 && phase == 0 ? sizeof k_counts / sizeof k_counts[0] : 0;

                            for (n = 1; n <= 70u + larger; n++) {
                                sh.m = n <= 70u ? n : k_counts[n - 71u];
                                CHECK_CALL(one_shape(&sh));
                            }
                        }
                    }
                }
            }
        }
    }
    PASS();
}

// every shape and layout at strides under the elements' bytes and past two lines (the lanes stepping an element a
// vertex, the generic loop's), the counts 1 to 40 and three more (arena room for 1100 bytes a vertex in 9 streams)
TEST strides_overlapping_and_wide_give_the_columns_words_and_ask_for_the_elements_lines_alone(void) {
    static const uint32_t strides[] = {4, 64, 68, 200, 1100}, more[] = {70, 127, 300};
    Shape sh;
    uint32_t nreg, colors, lit, layout, phase, n, k;

    for (k = 0; k < sizeof strides / sizeof strides[0]; k++) {
        for (nreg = 0; nreg <= D3D8_STAGES; nreg++) {
            for (lit = 0; lit < 2u; lit++) {
                for (colors = 0; colors < 4u; colors++) {
                    for (layout = 0; layout < LAYOUTS; layout++) {
                        for (phase = 0; phase < 2u; phase++) {
                            memset(&sh, 0, sizeof sh);
                            sh.nreg = nreg;
                            sh.lit = lit != 0;
                            sh.colors = colors;
                            sh.layout = layout;
                            sh.stride = strides[k];
                            sh.phase = phase != 0 ? 20u : 0u;
                            for (n = 1; n <= 40u + sizeof more / sizeof more[0]; n++) {
                                sh.m = n <= 40u ? n : more[n - 41u];
                                CHECK_CALL(one_shape(&sh));
                            }
                        }
                    }
                }
            }
        }
    }
    PASS();
}

// a block of the largest shape (16 words a vertex: two lines, each vertex zeroing two ahead) taken at every line of a
// buffer, its words and nothing around it
TEST the_largest_shape_at_every_line_of_a_buffer(void) {
    Shape sh;
    uint32_t at;

    memset(&sh, 0, sizeof sh);
    sh.nreg = D3D8_STAGES;
    sh.lit = true;
    sh.colors = 3u;
    sh.layout = TWO;
    for (at = 0; at < 8u; at++) {
        uint8_t *const keep = g_mem[0];

        g_mem[0] = keep + 32u * at; // (the block's line moved on; the guard still the pattern around it)
        for (sh.m = 1; sh.m <= 40u; sh.m++) {
            CHECK_CALL(one_shape(&sh));
        }
        g_mem[0] = keep;
    }
    PASS();
}

SUITE(d3d8_dyncache) {
    RUN_TEST(every_shape_and_layout_gives_the_columns_words_and_writes_its_block_alone);
    RUN_TEST(strides_overlapping_and_wide_give_the_columns_words_and_ask_for_the_elements_lines_alone);
    RUN_TEST(the_largest_shape_at_every_line_of_a_buffer);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    uint8_t *raw[2];
    uint32_t i, k;

    g_arena = malloc(ARENA);
    g_mem_bytes = (size_t)COUNT_MAX * 64u + 2u * GUARD + 64u;
    for (k = 0; k < 2u; k++) {
        // (32-byte aligned, as the ring's blocks; room for the moved block of the second test)
        raw[k] = malloc(g_mem_bytes + 32u + 8u * 32u);
        g_mem[k] = raw[k] == NULL ? NULL : (uint8_t *)(((uintptr_t)raw[k] + 31u) & ~(uintptr_t)31u);
    }
    if (g_arena == NULL || raw[0] == NULL || raw[1] == NULL) {
        return 1;
    }
    for (i = 0; i < ARENA / 4u; i++) {
        wl_wr_le32(g_arena + 4u * i, rnd());
    }
#if HOOKS
    d3d8_dyn_set_hooks(watch_zero, watch_touch);
#endif
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_dyncache);
    free(raw[0]);
    free(raw[1]);
    free(g_arena);
    GREATEST_MAIN_END();
}
