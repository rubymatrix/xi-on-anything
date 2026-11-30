// SPDX-License-Identifier: MIT
// Who holds the host's heap (wl/platform/mem_census.c): the reporters, the rows' order, "other",
// and on a glibc host (host/heap_host.c) the heap's figures, the cap and the exempt blocks.
// Byte-order independent: also runs on the big-endian build.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/mem_census.h"

static void report_fixed(void *user, WlMemCensusReport *out) {
    out->bytes = *(const size_t *)user;
}

static void report_noted(void *user, WlMemCensusReport *out) {
    out->bytes = *(const size_t *)user;
    strcpy(out->note, "3 of them");
}

TEST reporters_rows_and_other(void) {
    static size_t small = 1000, large = 50000, replaced = 7;
    static WlMemCensus c;
    ASSERT_EQ(WL_ERR_ARG, wl_mem_census_add(NULL, report_fixed, &small));
    ASSERT_EQ(WL_ERR_ARG, wl_mem_census_add("x", NULL, &small));
    ASSERT_EQ(WL_OK, wl_mem_census_add("small", report_fixed, &small));
    ASSERT_EQ(WL_OK, wl_mem_census_add("large", report_noted, &large));
    // a name already there is replaced, not added
    ASSERT_EQ(WL_OK, wl_mem_census_add("small", report_fixed, &replaced));
    // (volatile: GCC may otherwise drop a malloc whose block is only tested for NULL and freed,
    // leaving the heap with nothing in use)
    void *volatile held = malloc(100000); // (something on the heap)
    ASSERT(held != NULL);
    ((char *volatile)held)[0] = 1;
    wl_mem_census_take(&c);
    free(held);
    ASSERT_EQ(2u, c.count);
    ASSERT_STR_EQ("large", c.rows[0].name); // largest first
    ASSERT_STR_EQ("3 of them", c.rows[0].report.note);
    ASSERT_EQ(7u, c.rows[1].report.bytes);
    ASSERT_EQ(50007u, c.claimed);
    if (c.heap.known) {
        ASSERT(c.heap.in_use > 0);
        ASSERT_EQ(c.heap.in_use > c.claimed ? c.heap.in_use - c.claimed : 0u, c.other);
    } else {
        ASSERT_EQ(0u, c.other);
    }
    wl_mem_census_log("test", false);
    wl_mem_census_log("test", true);
    wl_mem_census_remove("large");
    wl_mem_census_remove("absent");
    wl_mem_census_take(&c);
    ASSERT_EQ(1u, c.count);
    ASSERT_STR_EQ("small", c.rows[0].name);
    wl_mem_census_remove("small");
    // the registry has a limit
    {
        static char names[WL_MEM_CENSUS_MAX + 1][8];
        unsigned i;
        for (i = 0; i < WL_MEM_CENSUS_MAX; i++) {
            names[i][0] = (char)('a' + i);
            ASSERT_EQ(WL_OK, wl_mem_census_add(names[i], report_fixed, &small));
        }
        ASSERT_EQ(WL_ERR_LIMIT, wl_mem_census_add("one more", report_fixed, &small));
        for (i = 0; i < WL_MEM_CENSUS_MAX; i++) {
            wl_mem_census_remove(names[i]);
        }
        wl_mem_census_take(&c);
        ASSERT_EQ(0u, c.count);
    }
    PASS();
}

TEST heap_text(void) {
    WlPlatformHeapInfo h;
    char buf[200];
    memset(&h, 0, sizeof h);
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT(strstr(buf, "not known") != NULL);
    h.known = true;
    h.in_use = 3u << 20;
    h.free_inside = 100u << 10;
    h.top = 2u << 20;
    h.elsewhere = 1u << 20;
    h.free_total = h.free_inside + h.top + h.elsewhere;
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT_STR_EQ("heap: 3072 KB in use, 3172 KB free (100 inside, 2048 above the top, 1024 in MEM2)", buf);
    h.elsewhere = 0;
    h.free_total = h.free_inside + h.top;
    h.cap = 4u << 20;
    h.cap_used = 1u << 20;
    h.cap_peak = 2u << 20;
    h.cap_refused = 3;
    h.cap_largest_refused = 5000;
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT_STR_EQ("heap: 3072 KB in use, 2148 KB free (100 inside, 2048 above the top); cap 4096 KB: 1024 used, "
                  "2048 at most, 3 refused (largest 5000 B)",
                  buf);
    // (a short buffer is cut, not overrun)
    wl_mem_census_heap_text(&h, buf, 16);
    ASSERT_EQ(15u, strlen(buf));
    // the Wii once sbrk has moved on to MEM2: MEM1's rest out of malloc's reach, said beside
    memset(&h, 0, sizeof h);
    h.known = true;
    h.in_use = 3u << 20;
    h.top = 2u << 20;
    h.free_total = h.top;
    h.stranded = 7u << 20;
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT_STR_EQ("heap: 3072 KB in use, 2048 KB free (0 inside, 2048 above the top); 7168 KB of MEM1 out of "
                  "malloc's reach",
                  buf);
    // the high-water marks: the least top only where there is one
    h.stranded = 0;
    h.peak_known = true;
    h.peak = 9u << 20;
    h.low_top = 3u << 20;
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT_STR_EQ("heap: 3072 KB in use, 2048 KB free (0 inside, 2048 above the top); peak +9216 KB, least top 3072 KB",
                  buf);
    h.low_top = SIZE_MAX;
    wl_mem_census_heap_text(&h, buf, sizeof buf);
    ASSERT(strstr(buf, "; peak +9216 KB") != NULL && strstr(buf, "least") == NULL);
    PASS();
}

// The census's rows wrap before the Wii's log cuts a line (log_wii.c: 160 characters, the level and
// tag included: "[I][xbirq] " before the text).
static unsigned g_lines, g_longest;
static void sink_lengths(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    (void)level;
    size_t n = 6u + strlen(tag) + strlen(line);
    g_lines++;
    g_longest = n > g_longest ? (unsigned)n : g_longest;
}

// newlib's bins (wl_heap_shape_newlib) as mallocr.c lays them out: bin i's head is the chunk at
// &av[2i], av[2] the top chunk; free chunks linked by fd. Card 30's heap refused malloc(65544) 6248
// times with 3401 KB free: the walk tells such a heap (no piece that large) from a full one.
typedef struct TestChunk {
    size_t prev_size, size;
    struct TestChunk *fd, *bk;
} TestChunk;

static void *g_av[2u * WL_NEWLIB_NAV + 2u];
static uint64_t g_arena[16384]; // 128 KB

static void av_reset(void) {
    for (uint32_t i = 0; i < WL_NEWLIB_NAV; i++) {
        g_av[2u * i + 2u] = g_av[2u * i + 3u] = &g_av[2u * i];
    }
}

static TestChunk *chunk_at(size_t offset, size_t size, size_t flags) {
    TestChunk *c = (TestChunk *)(void *)((uint8_t *)g_arena + offset);
    c->prev_size = 0;
    c->size = size | flags;
    return c;
}

// pushes c on the front of bin i
static void bin_push(uint32_t i, TestChunk *c) {
    c->fd = (TestChunk *)g_av[2u * i + 2u];
    c->bk = (TestChunk *)(void *)&g_av[2u * i];
    g_av[2u * i + 2u] = c;
}

TEST newlib_shape_walk(void) {
    uintptr_t ranges[1][2] = {{(uintptr_t)g_arena, (uintptr_t)g_arena + sizeof g_arena}};
    WlHeapShape s;
    av_reset();
    wl_heap_shape_newlib(g_av, (const uintptr_t (*)[2])ranges, 1u, 1000u, &s);
    ASSERT(s.known && !s.cut);
    ASSERT_EQ(0u, s.blocks);
    ASSERT_EQ(0u, s.top_chunk); // (no top chunk yet: bin 0's head)

    bin_push(1u, chunk_at(0u, 512u, 1u));       // the last split's remainder, PREV_INUSE set
    bin_push(64u, chunk_at(1024u, 20000u, 1u)); // two in one bin
    bin_push(64u, chunk_at(21504u, 2048u, 0u));
    bin_push(127u, chunk_at(24576u, 70000u, 1u));
    g_av[2] = chunk_at(98304u, 4096u, 1u); // the top chunk
    wl_heap_shape_newlib(g_av, (const uintptr_t (*)[2])ranges, 1u, 1000u, &s);
    ASSERT(s.known && !s.cut);
    ASSERT_EQ(4u, s.blocks);
    ASSERT_EQ(512u + 20000u + 2048u + 70000u, s.bytes);
    ASSERT_EQ(70000u, s.largest);
    ASSERT_EQ(4096u, s.top_chunk);
    ASSERT_EQ(1u, s.count[0]);
    ASSERT_EQ(1u, s.count[1]);
    ASSERT_EQ(1u, s.count[2]);
    ASSERT_EQ(1u, s.count[3]);
    ASSERT_EQ(20000u, s.class_bytes[2]);

    // the walk's limit, and a chunk that does not fit the range, cut it
    wl_heap_shape_newlib(g_av, (const uintptr_t (*)[2])ranges, 1u, 3u, &s);
    ASSERT(s.cut);
    ASSERT_EQ(3u, s.blocks);
    chunk_at(24576u, sizeof g_arena, 1u); // runs past the arena's end
    wl_heap_shape_newlib(g_av, (const uintptr_t (*)[2])ranges, 1u, 1000u, &s);
    ASSERT(s.cut);
    chunk_at(24576u, 70000u, 1u);
    g_av[2u * 127u + 2u] = (void *)(uintptr_t)8u; // a link out of range
    wl_heap_shape_newlib(g_av, (const uintptr_t (*)[2])ranges, 1u, 1000u, &s);
    ASSERT(s.cut);
    av_reset();

    // the figures: the largest piece is the top chunk and what sbrk has above it, or a free chunk
    WlPlatformHeapInfo h;
    memset(&h, 0, sizeof h);
    h.known = true;
    h.shape.known = true;
    h.shape.largest = 63u << 10;
    h.shape.top_chunk = 10u << 10;
    h.shape.blocks = 812u;
    h.top = 48u << 10;
    h.free_total = 3459u << 10;
    wl_heap_info_finish(&h);
    ASSERT_EQ(63u << 10, h.largest);
    ASSERT_EQ(98u, wl_heap_info_fragmented_pct(&h));
    char buf[192];
    wl_heap_fail_text_of(&h, 65544u, buf, sizeof buf);
    ASSERT_STR_EQ("fragmented: 3459 KB free, largest 63 KB", buf);
    wl_heap_fail_text_of(&h, 4u << 20, buf, sizeof buf);
    ASSERT_STR_EQ("full: 3459 KB free, largest 63 KB", buf);
    wl_mem_census_free_text(&h, buf, sizeof buf);
    ASSERT(strncmp(buf, "free: 3459 KB, largest 63 KB (98% fragmented); 812 blocks:", 58) == 0);
    ASSERT(strlen(buf) < 150u);
    h.top = 100u << 10;
    wl_heap_info_finish(&h);
    ASSERT_EQ(110u << 10, h.largest);
    h.shape.known = false;
    wl_heap_info_finish(&h);
    ASSERT_EQ(0u, h.largest);
    ASSERT_EQ(0u, wl_heap_info_fragmented_pct(&h));
    wl_heap_fail_text_of(&h, 65544u, buf, sizeof buf);
    ASSERT_STR_EQ("full (its free memory not walked here)", buf);
    PASS();
}

TEST rows_fit_the_wii_log(void) {
    static size_t bytes = 12345678u;
    static char names[WL_MEM_CENSUS_MAX][16];
    unsigned i;
    for (i = 0; i < WL_MEM_CENSUS_MAX; i++) {
        snprintf(names[i], sizeof names[i], "row number %u", i);
        ASSERT_EQ(WL_OK, wl_mem_census_add(names[i], report_noted, &bytes));
    }
    wl_log_set_sink(sink_lengths, NULL);
    wl_mem_census_log("xbirq", false);
    wl_log_set_sink(NULL, NULL);
    for (i = 0; i < WL_MEM_CENSUS_MAX; i++) {
        wl_mem_census_remove(names[i]);
    }
    ASSERT(g_lines > 3u);
    ASSERT(g_longest <= 160u);
    PASS();
}

TEST cap_and_exempt(void) {
    WlPlatformHeapInfo h;
    if (wl_platform_heap_cap(1u << 20) == WL_ERR_UNSUPPORTED) {
        SKIPm("no cap on this host");
    }
    wl_platform_heap_info(&h);
    ASSERT(h.known);
    ASSERT_EQ((size_t)1u << 20, h.cap);
    ASSERT_EQ(0u, h.cap_refused);
    // within the cap
    // (volatile: GCC may otherwise fold or drop the allocations it can see through)
    void *volatile a = malloc(256u << 10);
    ASSERT(a != NULL);
    wl_platform_heap_info(&h);
    ASSERT(h.cap_used >= (256u << 10));
    ASSERT(h.top <= h.cap - (256u << 10));
    // beyond it: refused, counted, nothing changes
    size_t used = h.cap_used;
    void *volatile b = malloc(900u << 10);
    ASSERT(b == NULL);
    void *volatile c900 = calloc(900u, 1024u);
    ASSERT(c900 == NULL);
    void *volatile grown = realloc(a, 2u << 20);
    ASSERT(grown == NULL); // (a stays)
    wl_platform_heap_info(&h);
    ASSERT_EQ(3u, h.cap_refused);
    // (the largest: the realloc's growth, 2 MB less the block's 256 KB)
    ASSERT(h.cap_largest_refused >= (1700u << 10) && h.cap_largest_refused <= (2u << 20));
    ASSERT_EQ(used, h.cap_used);
    // exempt blocks are neither held to the cap nor counted, their free neither
    wl_platform_heap_exempt(true);
    b = malloc(2u << 20);
    wl_platform_heap_exempt(false);
    ASSERT(b != NULL);
    memset(b, 1, 2u << 20);
    wl_platform_heap_info(&h);
    ASSERT_EQ(used, h.cap_used);
    b = realloc(b, 3u << 20); // (still exempt, whoever grows it)
    ASSERT(b != NULL);
    free(b);
    wl_platform_heap_info(&h);
    ASSERT_EQ(used, h.cap_used);
    free(a);
    wl_platform_heap_info(&h);
    ASSERT(h.cap_used < used);
    ASSERT(h.cap_peak >= used);
    // lifted
    ASSERT_EQ(WL_OK, wl_platform_heap_cap(0));
    b = malloc(2u << 20);
    ASSERT(b != NULL);
    free(b);
    wl_platform_heap_info(&h);
    ASSERT_EQ(0u, h.cap);
    PASS();
}

// (volatile: GCC may otherwise drop a malloc whose block is freed unused)
static void *volatile g_block;

TEST peak_marks(void) {
    WlPlatformHeapInfo h;
    wl_platform_heap_info(&h);
    if (!h.peak_known) {
        SKIPm("no high-water marks on this host");
    }
    wl_platform_heap_mark();
    wl_platform_heap_info(&h);
    ASSERT(h.peak < (64u << 10)); // (from the mark: nothing yet, or little)
    // a block held and given back: the peak keeps it
    g_block = malloc(3u << 20);
    ASSERT(g_block != NULL);
    memset(g_block, 1, 3u << 20);
    free(g_block);
    wl_platform_heap_info(&h);
    ASSERT(h.peak >= (3u << 20));
    // grown by realloc: the larger counts
    g_block = malloc(1u << 20);
    ASSERT(g_block != NULL);
    g_block = realloc(g_block, 5u << 20);
    ASSERT(g_block != NULL);
    wl_platform_heap_info(&h);
    ASSERT(h.peak >= (5u << 20) && h.peak < (8u << 20));
    free(g_block);
    // a mark starts again; the cap's least top follows its own peak
    wl_platform_heap_mark();
    wl_platform_heap_info(&h);
    ASSERT(h.peak < (64u << 10));
    if (wl_platform_heap_cap(4u << 20) == WL_OK) {
        g_block = malloc(1u << 20);
        ASSERT(g_block != NULL);
        free(g_block);
        wl_platform_heap_info(&h);
        ASSERT(h.peak >= (1u << 20));
        ASSERT(h.low_top <= (3u << 20) && h.low_top > (2u << 20));
        ASSERT_EQ(WL_OK, wl_platform_heap_cap(0));
    }
    PASS();
}


// ---- the heap's floor (mem_census.h) ----------------------------------------------------------

// figures of a model heap: `free_kb` free, `largest_kb` its largest piece (0: not walked)
static WlPlatformHeapInfo model_heap(size_t free_kb, size_t largest_kb) {
    WlPlatformHeapInfo h;
    memset(&h, 0, sizeof h);
    h.known = true;
    h.free_total = free_kb << 10;
    h.top = h.free_total;
    h.shape.known = largest_kb != 0u;
    h.largest = largest_kb << 10;
    return h;
}

TEST floor_wants_the_difference(void) {
    const size_t F = WL_HEAP_FLOOR_FREE, L = WL_HEAP_FLOOR_LARGEST;
    WlPlatformHeapInfo h = model_heap(2048, 1024);
    ASSERT_EQ(0u, wl_heap_floor_want(&h, F, L)); // above it
    h = model_heap(358, 148);                     // card 32's first census
    ASSERT_EQ(F - (358u << 10), wl_heap_floor_want(&h, F, L));
    h = model_heap(1545, 33);                      // enough free, no piece of 256 KB: the piece itself
    ASSERT_EQ(L, wl_heap_floor_want(&h, F, L));
    h = model_heap(900, 33);                       // both: the larger
    ASSERT_EQ(L, wl_heap_floor_want(&h, F, L));
    h = model_heap(100, 33);
    ASSERT_EQ(F - (100u << 10), wl_heap_floor_want(&h, F, L));
    h = model_heap(1545, 0); // the largest not walked (the host): the free memory alone
    ASSERT_EQ(0u, wl_heap_floor_want(&h, F, L));
    h.free_total = SIZE_MAX; // no limit
    ASSERT_EQ(0u, wl_heap_floor_want(&h, F, L));
    h.known = false;
    ASSERT_EQ(0u, wl_heap_floor_want(&h, F, L));
    ASSERT_EQ(0u, wl_heap_floor_want(&h, 0, 0));
    PASS();
}

// A model of xboxrt's loan (frame_loan.c's rule): what was asked and 64 KB more, in whole steps of
// 256 KB, at most what is still lent. `g_lent` in 4 KB frames.
static uint32_t g_lent;
static uint32_t g_reclaims;
static size_t loan_model(void *user, size_t want) {
    (void)user;
    g_reclaims++;
    uint32_t pages = (uint32_t)((want + (64u << 10) + 4095u) / 4096u);
    uint32_t need = pages < g_lent ? pages : g_lent;
    need = (need + 63u) / 64u * 64u;
    need = need < g_lent ? need : g_lent;
    g_lent -= need;
    return (size_t)need * 4096u;
}

TEST floor_asks_the_reclaimer(void) {
    WlHeapFloorStats st;
    wl_platform_heap_set_floor(0, 0);
    (void)wl_platform_heap_set_reclaim(loan_model, NULL);
    g_lent = 1280u; // 5 MB
    g_reclaims = 0;
    WlPlatformHeapInfo h = model_heap(358, 148);
    ASSERT_EQ(0u, wl_heap_floor_check_of(&h)); // no floor: nothing looked at
    wl_platform_heap_floor_stats(&st);
    ASSERT_EQ(0u, st.checks);
    char line[200];
    wl_heap_floor_text(line, sizeof line);
    ASSERT_STR_EQ("", line);
    wl_platform_heap_set_floor(WL_HEAP_FLOOR_FREE, WL_HEAP_FLOOR_LARGEST);
    // 666 KB short, its largest piece 148 KB: 256 KB wanted at least; 666 + 64 KB is 768 KB in steps
    ASSERT_EQ((size_t)768u << 10, wl_heap_floor_check_of(&h));
    ASSERT_EQ(1280u - 192u, g_lent);
    h = model_heap(1126, 900);
    ASSERT_EQ(0u, wl_heap_floor_check_of(&h)); // above it now: the reclaimer not asked
    ASSERT_EQ(1u, g_reclaims);
    g_lent = 0; // nothing left: under it, dry
    h = model_heap(210, 33);
    ASSERT_EQ(0u, wl_heap_floor_check_of(&h));
    wl_platform_heap_floor_stats(&st);
    ASSERT_EQ(3u, st.checks);
    ASSERT_EQ(2u, st.under);
    ASSERT_EQ(1u, st.gives);
    ASSERT_EQ(1u, st.dry);
    ASSERT_EQ((size_t)768u << 10, st.given);
    ASSERT_EQ((size_t)210u << 10, st.least_free);
    ASSERT_EQ((size_t)33u << 10, st.least_largest);
    wl_heap_floor_text(line, sizeof line);
    ASSERT_STR_EQ("floor 1024 KB free, largest 256 KB: least 210 KB free, largest 33 KB in 3 looks; under it 2 (768 KB "
                  "given back in 1, 1 dry)",
                  line);
    // the census's line within the Wii's 160 characters, with large counts
    char full[220];
    snprintf(full, sizeof full, "[I][xbirq] census: floor 1024 KB free, largest 256 KB: least 99999 KB free, largest "
                                "99999 KB in 4294967295 looks; under it 4294967295 (99999 KB given back in 99999, 99999 dry)");
    ASSERT(strlen(full) <= 180u); // (a worst case; the counts of a run are far shorter)
    wl_platform_heap_set_floor(0, 0);
    (void)wl_platform_heap_set_reclaim(NULL, NULL);
    PASS();
}

// Card 32 (2026-10-27, log-00.log's census every 10 s): the heap's free memory and the loan's frames
// still lent, where they changed. The host side's use of the heap between two rows is what the two
// figures lost together (free + lent at the first row, 3686 KB, less both). Three shots asked the
// heap for 1.2 MB while the bands' reserve waited on the log's writer: tex_30 and tex_50 from 140 s
// and 180 s (written at 270 s), d40_30 from 410 s (written at 510 s).
typedef struct {
    uint16_t t, free_kb, lent_kb;
} Card32Row;
static const Card32Row k_card32[] = {
    {10, 358, 3328},   {20, 360, 3328},   {30, 363, 3328},   {40, 355, 3328},   {50, 644, 2304},   {60, 643, 2304},
    {70, 642, 2304},   {140, 210, 1536},  {180, 289, 256},   {210, 545, 0},     {270, 2689, 0},    {280, 2711, 0},
    {290, 2393, 0},    {310, 2392, 0},    {340, 2393, 0},    {390, 2392, 0},    {410, 1191, 0},    {460, 1192, 0},
    {500, 1191, 0},    {510, 2373, 0},    {530, 2374, 0},    {550, 2373, 0},    {740, 1795, 0},    {750, 2170, 0},
    {760, 1852, 0},    {850, 1868, 0},    {920, 1546, 0},    {930, 1545, 0},
};
static uint32_t card32_heap_shots(uint32_t t) {
    return (uint32_t)(t >= 140u && t < 270u) + (uint32_t)(t >= 180u && t < 270u) + (uint32_t)(t >= 410u && t < 510u);
}

typedef struct {
    int32_t least_before, least_after; // KB: before a row's look, after it
    uint32_t failed;                   // requests the heap could not hold with the loan's frames given too
    uint32_t lent_kb;                  // at the end
} Card32Run;

// The series replayed on a model heap, the loan's rule giving back: a request the heap cannot hold
// gets frames back as it fails (the guest's threads: card 32's gives), then the floor looks
// (`floor`); `shots_wait`: the shots' bands never from the heap (the shot waits for the reserve).
static Card32Run card32_replay(bool shots_wait, bool floor) {
    const int32_t K = 358 + 3328;
    Card32Run run = {INT32_MAX, INT32_MAX, 0, 0};
    (void)wl_platform_heap_set_reclaim(loan_model, NULL);
    wl_platform_heap_set_floor(floor ? WL_HEAP_FLOOR_FREE : 0u, floor ? WL_HEAP_FLOOR_LARGEST : 0u);
    g_lent = 3328u / 4u;
    for (size_t i = 0; i < sizeof k_card32 / sizeof k_card32[0]; i++) {
        const Card32Row *r = &k_card32[i];
        int32_t used = K - r->free_kb - r->lent_kb; // the host side's, card 32's shots included
        used -= shots_wait ? 1200 * (int32_t)card32_heap_shots(r->t) : 0;
        int32_t free_kb = K - used - (int32_t)g_lent * 4;
        if (free_kb < 0) {
            free_kb += (int32_t)(wl_platform_heap_reclaim((size_t)-free_kb << 10) >> 10);
            run.failed += free_kb < 0;
        }
        run.least_before = free_kb < run.least_before ? free_kb : run.least_before;
        WlPlatformHeapInfo h = model_heap(free_kb > 0 ? (size_t)free_kb : 0u, 0);
        free_kb += (int32_t)(wl_heap_floor_check_of(&h) >> 10);
        run.least_after = free_kb < run.least_after ? free_kb : run.least_after;
    }
    run.lent_kb = g_lent * 4u;
    wl_platform_heap_set_floor(0, 0);
    (void)wl_platform_heap_set_reclaim(NULL, NULL);
    return run;
}

TEST card32_on_a_budget(void) {
    // as card 32 ran: the shots from the heap, no floor; the loan all given by 210 s
    Card32Run old = card32_replay(false, false);
    ASSERT(old.least_after < 256);
    // the floor alone: the shots' 2.4 MB take the loan whole, and the heap is under its floor
    Card32Run floor_only = card32_replay(false, true);
    ASSERT_EQ(0u, floor_only.lent_kb);
    ASSERT(floor_only.least_after < 1024);
    // the shots alone: the loan kept, but the heap as low as card 32's first minutes (no look gives ahead)
    Card32Run wait_only = card32_replay(true, false);
    ASSERT(wait_only.least_after < 400);
    // both: never under 1 MB once looked at (the first look at 10 s gave 768 KB), nothing failed, and
    // the loan still lends 512 KB at the end (card 32: 0)
    Card32Run both = card32_replay(true, true);
    ASSERT_EQ(0u, both.failed);
    ASSERT(both.least_after >= 1024);
    ASSERT(both.least_before >= 358); // (before a look: card 32's first census, then a request's)
    ASSERT_EQ(512u, both.lent_kb);
    PASS();
}

// ---- the floor's margin, the spare memory, the nudges (card 33) ------------------------------

TEST floor_margin_wants_the_floor_and_more(void) {
    const size_t F = WL_HEAP_FLOOR_FREE, L = WL_HEAP_FLOOR_LARGEST, M = WL_HEAP_FLOOR_MARGIN;
    WlPlatformHeapInfo h = model_heap(2000, 900);
    ASSERT_EQ(0u, wl_heap_floor_want_margin(&h, F, L, M)); // past the margin: nothing
    h = model_heap(1100, 900);
    ASSERT_EQ(F + M - (1100u << 10), wl_heap_floor_want_margin(&h, F, L, M)); // in the margin: the rest of it
    ASSERT_EQ(0u, wl_heap_floor_want_margin(&h, F, L, 0));                     // (no margin: card 33's)
    h = model_heap(900, 600);
    ASSERT_EQ(F + M - (900u << 10), wl_heap_floor_want_margin(&h, F, L, M));
    h = model_heap(2000, 100); // past the margin, no piece of 256 KB: the piece itself
    ASSERT_EQ(L, wl_heap_floor_want_margin(&h, F, L, M));
    PASS();
}

static size_t g_spare_bytes, g_spare_largest;
static void spare_model(size_t *bytes, size_t *largest) {
    *bytes = g_spare_bytes;
    *largest = g_spare_largest;
}

TEST floor_counts_the_spare_memory(void) {
    WlPlatformHeapInfo h = model_heap(700, 100);
    wl_heap_floor_figures(&h); // none registered: as it was
    ASSERT_EQ((size_t)700u << 10, h.free_total);
    wl_platform_heap_set_spare(spare_model);
    g_spare_bytes = 448u << 10; // card 33's kept blocks at the end
    g_spare_largest = 320u << 10;
    wl_heap_floor_figures(&h);
    ASSERT_EQ((size_t)1148u << 10, h.free_total);
    ASSERT_EQ((size_t)320u << 10, h.largest); // a kept block is a piece
    ASSERT_EQ(0u, wl_heap_floor_want(&h, WL_HEAP_FLOOR_FREE, WL_HEAP_FLOOR_LARGEST));
    wl_platform_heap_floor_spare_counted(false); // "floorold"
    h = model_heap(700, 100);
    wl_heap_floor_figures(&h);
    ASSERT_EQ((size_t)700u << 10, h.free_total);
    wl_platform_heap_floor_spare_counted(true);
    h = model_heap(0, 0);
    h.free_total = SIZE_MAX; // no limit: left alone
    wl_heap_floor_figures(&h);
    ASSERT_EQ(SIZE_MAX, h.free_total);
    wl_platform_heap_set_spare(NULL);
    PASS();
}

TEST floor_nudges_are_taken_once(void) {
    WlHeapFloorWindow w0, w;
    wl_platform_heap_floor_window(&w0);
    ASSERT(!wl_platform_heap_floor_take_nudge());
    wl_platform_heap_floor_nudge();
    wl_platform_heap_floor_nudge();
    ASSERT(wl_platform_heap_floor_take_nudge());
    ASSERT(!wl_platform_heap_floor_take_nudge());
    wl_platform_heap_floor_window(&w);
    ASSERT_EQ(w0.nudges + 1u, w.nudges);
    PASS();
}

TEST floor_window_line(void) {
    char line[200];
    wl_platform_heap_set_floor(WL_HEAP_FLOOR_FREE, WL_HEAP_FLOOR_LARGEST);
    wl_platform_heap_set_floor_margin(0);
    wl_platform_heap_set_spare(NULL);
    wl_heap_floor_window_text(line, sizeof line);
    ASSERT_STR_EQ("", line); // card 33's floor: one line
    (void)wl_platform_heap_set_reclaim(loan_model, NULL);
    g_lent = 0;
    wl_platform_heap_set_floor_margin(WL_HEAP_FLOOR_MARGIN);
    wl_platform_heap_set_spare(spare_model);
    g_spare_bytes = 448u << 10;
    g_spare_largest = 320u << 10;
    WlPlatformHeapInfo h = model_heap(1100, 600);
    wl_heap_floor_figures(&h);
    (void)wl_heap_floor_check_of(&h);
    h = model_heap(500, 300);
    wl_heap_floor_figures(&h);
    (void)wl_heap_floor_check_of(&h); // 948 counted: under, dry (nothing lent)
    wl_heap_floor_window_text(line, sizeof line);
    WlHeapFloorWindow w;
    wl_platform_heap_floor_window(&w);
    char want[200];
    snprintf(want, sizeof want,
             "floor window: margin 768 KB, kept counted (448 KB); least 500 KB free (948 with the kept) in 2 looks, 1 "
             "under; %u nudges",
             (unsigned)w.nudges);
    ASSERT_STR_EQ(want, line);
    ASSERT(strlen("[I][xbirq] census: ") + strlen(line) <= 160u); // (the Wii's log keeps 160 characters)
    ASSERT_EQ(0u, w.checks); // begun again
    wl_heap_floor_window_text(line, sizeof line);
    ASSERT(strstr(line, "no look in 0 looks") != NULL);
    wl_platform_heap_set_floor(0, 0);
    wl_platform_heap_set_floor_margin(0);
    wl_platform_heap_set_spare(NULL);
    (void)wl_platform_heap_set_reclaim(NULL, NULL);
    PASS();
}

// Card 33 (2026-10-27, log-00.log): in log order, the two allocations that failed at boot (lines 61
// and 79: the reclaimer asked for 448 and 192 KB, giving 512 and 256), the old floor's looks under 1 MB (the free memory
// the least the look's piece allows: a 256 KB piece is 832 KB or more, 512 KB 576, 768 KB 320; the
// boot's first look at the logged least, 170 KB; one dry look), and the census rows where the free
// memory or the loan changed. A rule's heap differs from card 33's only by the frames still lent:
// free = card 33's free + (card 33's lent - the rule's). The kept blocks are not counted (the
// conservative case: they only add).
#define WL_XB_AHEAD_KB 2048u // (xbox/runtime/frame_loan.h's WL_XB_LOAN_AHEAD)
typedef struct {
    uint8_t kind; // 0 an allocation failed (free_kb: what was asked), 1 a look under 1 MB, 2 a census row
    uint16_t free_kb, lent_kb;
} Card33Point;
static const Card33Point k_card33[] = {
    {0, 448, 5120}, {0, 192, 4608}, {1, 170, 4352}, {1, 832, 3328}, {2, 1057, 3072}, {1, 320, 3072},
    {2, 1137, 2304}, {1, 576, 2304}, {2, 1388, 1792}, {1, 576, 1792}, {2, 1242, 1280}, {2, 1179, 1280},
    {2, 1178, 1280}, {2, 1050, 1280}, {1, 832, 1280}, {2, 1242, 1024}, {2, 1241, 1024}, {2, 1242, 1024},
    {2, 1241, 1024}, {2, 1599, 1024}, {1, 832, 1024}, {2, 1049, 768}, {2, 1114, 768}, {2, 1050, 768},
    {2, 1049, 768}, {2, 1048, 768}, {2, 1414, 768}, {2, 1287, 768}, {2, 1286, 768}, {2, 1287, 768},
    {2, 1286, 768}, {2, 1287, 768}, {2, 1095, 768}, {2, 1565, 768}, {1, 832, 768}, {1, 832, 512},
    {2, 1117, 512}, {2, 1182, 512}, {2, 1053, 512}, {2, 1118, 512}, {2, 1054, 512}, {2, 1070, 512},
    {1, 832, 512}, {2, 1326, 256}, {2, 1323, 256},
};

typedef struct {
    int32_t least;      // KB free at the points, the least
    uint32_t under;     // points under 1 MB
    uint32_t failed;    // allocations that would fail with all the loan given
    uint32_t pieces;    // pieces given back (separate holes in the heap)
    uint32_t lent_kb;   // at the end
} Card33Run;

static Card33Run card33_replay(size_t margin, uint32_t ahead_kb) {
    Card33Run run = {INT32_MAX, 0, 0, 0, 0};
    (void)wl_platform_heap_set_reclaim(loan_model, NULL);
    wl_platform_heap_set_floor(WL_HEAP_FLOOR_FREE, WL_HEAP_FLOOR_LARGEST);
    wl_platform_heap_set_floor_margin(margin);
    g_lent = 5120u / 4u;
    if (ahead_kb != 0u) {
        run.pieces += loan_model(NULL, (size_t)(ahead_kb - 64u) << 10) != 0u; // (frame_loan.c: exactly that)
    }
    for (size_t i = 0; i < sizeof k_card33 / sizeof k_card33[0]; i++) {
        const Card33Point *p = &k_card33[i];
        int32_t extra = (int32_t)p->lent_kb - (int32_t)g_lent * 4; // what this rule gave that card 33 had not
        int32_t free_kb = p->kind == 0 ? extra - (int32_t)p->free_kb : (int32_t)p->free_kb + extra;
        if (p->kind == 0) {
            // the request (free_kb: what card 33's reclaimer was asked) on a heap with nothing free but
            // what this rule gave ahead: given back as it fails, as card 33's were; no look before
            if (free_kb < 0) {
                size_t got = loan_model(NULL, (size_t)-free_kb << 10);
                run.pieces += got != 0u;
                run.failed += got == 0u;
                free_kb += (int32_t)(got >> 10);
            }
            run.least = free_kb < run.least ? free_kb : run.least;
            run.under += free_kb < 1024;
            continue;
        }
        run.least = free_kb < run.least ? free_kb : run.least;
        run.under += free_kb < 1024;
        WlPlatformHeapInfo h = model_heap(free_kb > 0 ? (size_t)free_kb : 0u, 0);
        size_t got = wl_heap_floor_check_of(&h);
        run.pieces += got != 0u;
    }
    run.lent_kb = g_lent * 4u;
    printf("card 33 replayed: margin %u KB, %u KB ahead: least %d KB free, %u points under 1 MB, %u failed, %u pieces, "
           "%u KB still lent\n",
           (unsigned)(margin >> 10), (unsigned)ahead_kb, (int)run.least, (unsigned)run.under, (unsigned)run.failed,
           (unsigned)run.pieces, (unsigned)run.lent_kb);
    wl_platform_heap_set_floor(0, 0);
    wl_platform_heap_set_floor_margin(0);
    (void)wl_platform_heap_set_reclaim(NULL, NULL);
    return run;
}

TEST card33_holds_the_floor(void) {
    // card 33's rule: under 1 MB at 11 of the points (the two failures, nine of its ten looks: the dry one
    // follows a piece), 256 KB still lent at the end, as card 33
    Card33Run old = card33_replay(0, 0);
    ASSERT(old.least < 256);
    ASSERT_EQ(11u, old.under);
    ASSERT_EQ(256u, old.lent_kb);
    // the margin alone: the boot still fails twice before the service's first look
    Card33Run margin = card33_replay(WL_HEAP_FLOOR_MARGIN, 0);
    ASSERT(margin.least < 1024);
    // the margin and the boot given ahead: never under 1 MB (the least 1088 KB, after the first draws'
    // 768 KB at 15 s), in fewer pieces; the loan all given by 264 s (auto_03), the heap's own from there
    Card33Run both = card33_replay(WL_HEAP_FLOOR_MARGIN, WL_XB_AHEAD_KB);
    ASSERT_EQ(0u, both.failed);
    ASSERT_EQ(0u, both.under);
    ASSERT(both.least >= 1024);
    ASSERT(both.pieces < old.pieces);
    ASSERT_EQ(0u, both.lent_kb);
    PASS();
}

// Every test starts with an empty census: a test that fails early leaves its rows behind, and
// without this the later tests' adds would hit WL_MEM_CENSUS_MAX and fail with it.
static void census_clear(void *udata) {
    static WlMemCensus c;
    wl_platform_heap_exempt(false);
    (void)wl_platform_heap_cap(0); // (a test that failed under its cap must not leave it on)
    const char *names[WL_MEM_CENSUS_MAX];
    unsigned n, i;
    (void)udata;
    wl_mem_census_take(&c);
    n = c.count;
    for (i = 0; i < n; i++) {
        names[i] = c.rows[i].name;
    }
    for (i = 0; i < n; i++) {
        wl_mem_census_remove(names[i]);
    }
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    GREATEST_SET_SETUP_CB(census_clear, NULL);
    GREATEST_SET_TEARDOWN_CB(census_clear, NULL);
    RUN_TEST(reporters_rows_and_other);
    RUN_TEST(heap_text);
    RUN_TEST(newlib_shape_walk);
    RUN_TEST(rows_fit_the_wii_log);
    RUN_TEST(cap_and_exempt);
    RUN_TEST(peak_marks);
    RUN_TEST(floor_wants_the_difference);
    RUN_TEST(floor_asks_the_reclaimer);
    RUN_TEST(card32_on_a_budget);
    RUN_TEST(floor_margin_wants_the_floor_and_more);
    RUN_TEST(floor_counts_the_spare_memory);
    RUN_TEST(floor_nudges_are_taken_once);
    RUN_TEST(floor_window_line);
    RUN_TEST(card33_holds_the_floor);
    GREATEST_MAIN_END();
}
