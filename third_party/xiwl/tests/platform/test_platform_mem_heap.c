// SPDX-License-Identifier: MIT
// Heap core (wl/platform/mem_heap.c): alignment, coalescing, determinism, corruption checks.
#include "wl/platform/mem_heap.h"

#include <stdint.h>
#include <string.h>

#include "greatest.h"

static _Alignas(64) uint8_t g_mem[64 * 1024];

static bool count_cb(void *user, const WlHeapLive *b) {
    (void)b;
    (*(uint32_t *)user)++;
    return true;
}

TEST alloc_is_32_aligned_and_disjoint(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, sizeof g_mem, "t");
    void *p[20];
    for (int i = 0; i < 20; i++) {
        p[i] = wl_heap_alloc(&h, (size_t)(1 + i * 7), (size_t)1 << (i % 6), "a.c", 1, 0);
        ASSERT(p[i] != NULL);
        ASSERT_EQ(0u, (unsigned)((uintptr_t)p[i] & 31u));
        ASSERT(wl_heap_usable_size(&h, p[i]) >= (size_t)(1 + i * 7));
        memset(p[i], i, (size_t)(1 + i * 7));
    }
    for (int i = 0; i < 20; i++) { // no overlap: contents intact
        for (int j = 0; j < 1 + i * 7; j++) {
            ASSERT_EQ(i, ((uint8_t *)p[i])[j]);
        }
    }
    ASSERT(wl_heap_check(&h));
    for (int i = 0; i < 20; i++) {
        ASSERT(wl_heap_free(&h, p[i]));
    }
    ASSERT_EQ(0u, h.used);
    ASSERT_EQ(0u, h.live);
    ASSERT(wl_heap_check(&h));
    PASS();
}

TEST unaligned_base_is_trimmed(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem + 5, 4000, "t");
    ASSERT_EQ(0u, (unsigned)((uintptr_t)h.base & 31u));
    ASSERT_EQ(0u, h.size % 32u);
    void *p = wl_heap_alloc(&h, 100, 8, "a.c", 1, 0);
    ASSERT(p != NULL && wl_heap_owns(&h, p));
    PASS();
}

TEST coalesces_back_to_one_block(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, sizeof g_mem, "t");
    size_t whole = wl_heap_largest_free(&h);
    void *a = wl_heap_alloc(&h, 1000, 8, "a.c", 1, 0);
    void *b = wl_heap_alloc(&h, 2000, 8, "a.c", 2, 0);
    void *c = wl_heap_alloc(&h, 3000, 8, "a.c", 3, 0);
    ASSERT(a && b && c);
    ASSERT(wl_heap_free(&h, b)); // hole in the middle
    ASSERT(wl_heap_check(&h));
    ASSERT(wl_heap_free(&h, a)); // merges with the hole (next)
    ASSERT(wl_heap_free(&h, c)); // merges both sides and the tail
    ASSERT(wl_heap_check(&h));
    ASSERT_EQ(whole, wl_heap_largest_free(&h));
    PASS();
}

TEST exhaustion_and_budget(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, 4096, "t");
    ASSERT(wl_heap_alloc(&h, 8192, 8, "a.c", 1, 0) == NULL);
    ASSERT_EQ(1u, h.fails);
    void *p = wl_heap_alloc(&h, wl_heap_largest_free(&h), 8, "a.c", 2, 0);
    ASSERT(p != NULL);
    ASSERT(wl_heap_alloc(&h, 1, 8, "a.c", 3, 0) == NULL);
    ASSERT_EQ(2u, h.fails);
    ASSERT_EQ(h.size, h.peak);
    ASSERT(wl_heap_free(&h, p));
    ASSERT(wl_heap_alloc(&h, 1, 8, "a.c", 3, 0) != NULL);
    PASS();
}

TEST zero_size_and_null_free(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, 4096, "t");
    void *p = wl_heap_alloc(&h, 0, 1, "a.c", 1, 0);
    ASSERT(p != NULL);
    ASSERT(wl_heap_free(&h, NULL));
    ASSERT(wl_heap_free(&h, p));
    PASS();
}

TEST bad_free_is_rejected(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, 8192, "t");
    uint8_t other[64];
    void *p = wl_heap_alloc(&h, 100, 8, "a.c", 1, 0);
    ASSERT(!wl_heap_free(&h, other));          // foreign
    ASSERT(!wl_heap_free(&h, (uint8_t *)p + 8)); // interior (unaligned)
    ASSERT(wl_heap_free(&h, p));
    ASSERT(!wl_heap_free(&h, p)); // double free
    ASSERT(wl_heap_check(&h));
    PASS();
}

TEST check_detects_corruption(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, 8192, "t");
    uint8_t *p = wl_heap_alloc(&h, 100, 8, "a.c", 1, 0);
    uint8_t *q = wl_heap_alloc(&h, 100, 8, "a.c", 2, 0);
    ASSERT(p && q && wl_heap_check(&h));
    memset(p, 0xFF, 160); // runs past p's payload into q's header
    ASSERT(!wl_heap_check(&h));
    PASS();
}

TEST live_walk_reports_sites_and_scene(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, 8192, "t");
    void *a = wl_heap_alloc(&h, 10, 8, "a.c", 11, 7);
    void *b = wl_heap_alloc(&h, 20, 8, "b.c", 22, 8);
    uint32_t n = 0;
    wl_heap_walk_live(&h, count_cb, &n);
    ASSERT_EQ(2u, n);
    ASSERT(wl_heap_free(&h, a));
    n = 0;
    wl_heap_walk_live(&h, count_cb, &n);
    ASSERT_EQ(1u, n);
    ASSERT(wl_heap_free(&h, b));
    PASS();
}

// Same operations, same addresses (offsets from the heap base).
static uint32_t run_script(uint8_t *mem, uint32_t *offsets, int cap) {
    WlHeap h;
    wl_heap_init(&h, mem, 32768, "t");
    void *live[32] = {0};
    uint32_t state = 12345;
    int n = 0;
    for (int i = 0; i < 400; i++) {
        state = state * 1664525u + 1013904223u;
        unsigned slot = (state >> 16) % 32u;
        if (live[slot] != NULL) {
            wl_heap_free(&h, live[slot]);
            live[slot] = NULL;
        } else {
            live[slot] = wl_heap_alloc(&h, (state >> 8) % 700u, 8, "a.c", 1, 0);
            if (n < cap) {
                offsets[n++] = live[slot] != NULL ? (uint32_t)((uint8_t *)live[slot] - h.base) : 0xFFFFFFFFu;
            }
        }
        if (!wl_heap_check(&h)) {
            return 0xFFFFFFFFu;
        }
    }
    return (uint32_t)n;
}

// wl_heap_alloc_top: the highest free block that fits, its top part; the space below stays one block
// (man mem/exp_heap, "Allocating Memory Blocks from the Top of the Heap Region")
TEST top_end_keeps_the_free_space_below_whole(void) {
    WlHeap h;
    wl_heap_init(&h, g_mem, sizeof g_mem, "t");
    void *low = wl_heap_alloc(&h, 1000, 32, "a.c", 1, 0);
    void *top = wl_heap_alloc_top(&h, 4000, 32, "a.c", 2, 0);
    ASSERT(low != NULL && top != NULL);
    ASSERT((uint8_t *)top + wl_heap_usable_size(&h, top) == h.base + h.size); // (the heap's last block)
    void *top2 = wl_heap_alloc_top(&h, 100, 32, "a.c", 3, 0);
    ASSERT(top2 != NULL && (uint8_t *)top2 < (uint8_t *)top);
    ASSERT(wl_heap_check(&h));
    // one free block between: as large as the heap less the three
    ASSERT_EQ(h.size - h.used - 32u, wl_heap_largest_free(&h));
    // the bottom's next block comes after `low`, not between the top ones
    void *low2 = wl_heap_alloc(&h, 64, 32, "a.c", 4, 0);
    ASSERT((uint8_t *)low2 > (uint8_t *)low && (uint8_t *)low2 < (uint8_t *)top2);
    // a top block freed coalesces with the free space below it
    ASSERT(wl_heap_free(&h, top2));
    ASSERT(wl_heap_free(&h, top));
    ASSERT(wl_heap_check(&h));
    ASSERT_EQ(h.size - h.used - 32u, wl_heap_largest_free(&h));
    // a free block too small for a split: taken whole (the heap's last free bytes)
    ASSERT(wl_heap_free(&h, low2));
    size_t rest = wl_heap_largest_free(&h);
    void *all = wl_heap_alloc_top(&h, rest, 32, "a.c", 5, 0);
    ASSERT(all != NULL && all == (uint8_t *)low + wl_heap_usable_size(&h, low) + 32u);
    ASSERT(wl_heap_alloc_top(&h, 1, 32, "a.c", 6, 0) == NULL);
    ASSERT_EQ(1u, h.fails);
    ASSERT(wl_heap_check(&h));
    PASS();
}

static unsigned g_flushed;

static bool g_flush_unaligned;

static void count_flush(void *user, void *memory, size_t bytes) {
    (void)user;
    g_flushed += (unsigned)bytes;
    g_flush_unaligned |= ((uintptr_t)memory | bytes) % WL_HEAP_GRANULE != 0; // (a device's flush: whole lines)
}

static bool all_fill(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (p[i] != WL_HEAP_FREE_FILL) {
            return false;
        }
    }
    return true;
}

// The debug fill (man mem/common_heap, MEM_HEAP_OPT_DEBUG_FILL): a freed block reads the fill (flushed
// for a device), through coalescing too; a store after the free is found at the block's next
// allocation; off, nothing is written.
TEST free_fill_shows_use_after_free(void) {
    WlHeap h;
    memset(g_mem, 0, sizeof g_mem);
    wl_heap_init(&h, g_mem, sizeof g_mem, "t");
    void *a = wl_heap_alloc(&h, 1000, 32, "a.c", 1, 0);
    ASSERT(wl_heap_free(&h, a));
    ASSERT(((uint8_t *)a)[100] != WL_HEAP_FREE_FILL); // (off: the freed bytes as they were)
    memset(g_mem, 0, sizeof g_mem);
    wl_heap_init(&h, g_mem, sizeof g_mem, "t");
    g_flushed = 0;
    wl_heap_set_fill(&h, true, count_flush, NULL);
    ASSERT(g_flushed >= h.size - 64u); // (the free block filled at once)
    a = wl_heap_alloc(&h, 1000, 32, "a.c", 1, 0);
    void *b = wl_heap_alloc(&h, 2000, 32, "a.c", 2, 0);
    void *c = wl_heap_alloc_top(&h, 3000, 32, "a.c", 3, 0);
    ASSERT_EQ(0u, h.fill_broken);
    memset(a, 1, 1000);
    memset(b, 2, 2000);
    memset(c, 3, 3000);
    g_flushed = 0;
    ASSERT(wl_heap_free(&h, b));
    ASSERT(all_fill((uint8_t *)b + 16, 2000 - 16)); // (its first bytes the free list's links)
    ASSERT(g_flushed >= 2000u);
    ASSERT(wl_heap_free(&h, a)); // (coalesced with b's: the header between filled too)
    ASSERT(all_fill((uint8_t *)a + 16, 3000));
    ASSERT(wl_heap_free(&h, c));
    ASSERT(all_fill(c, 3000));
    ASSERT(wl_heap_check(&h));
    // a store after the free: seen when the block is given again
    a = wl_heap_alloc(&h, 1000, 32, "a.c", 4, 0);
    ASSERT_EQ(0u, h.fill_broken);
    ASSERT(wl_heap_free(&h, a));
    ((uint8_t *)a)[500] = 0;
    void *again = wl_heap_alloc(&h, 1000, 32, "a.c", 5, 0);
    ASSERT(again == a);
    ASSERT_EQ(1u, h.fill_broken);
    ASSERT(h.fill_broken_at == a);
    ASSERT(!g_flush_unaligned);
    ASSERT(wl_heap_check(&h));
    PASS();
}

TEST deterministic_and_stress(void) {
    static _Alignas(64) uint8_t other[32768 + 64];
    uint32_t o1[400], o2[400];
    uint32_t n1 = run_script(g_mem, o1, 400);
    uint32_t n2 = run_script(other + 32, o2, 400); // different absolute address
    ASSERT(n1 != 0xFFFFFFFFu && n1 == n2);
    ASSERT_MEM_EQ(o1, o2, n1 * sizeof o1[0]);
    PASS();
}

SUITE(mem_heap_suite) {
    RUN_TEST(alloc_is_32_aligned_and_disjoint);
    RUN_TEST(unaligned_base_is_trimmed);
    RUN_TEST(coalesces_back_to_one_block);
    RUN_TEST(exhaustion_and_budget);
    RUN_TEST(zero_size_and_null_free);
    RUN_TEST(bad_free_is_rejected);
    RUN_TEST(check_detects_corruption);
    RUN_TEST(live_walk_reports_sites_and_scene);
    RUN_TEST(top_end_keeps_the_free_space_below_whole);
    RUN_TEST(free_fill_shows_use_after_free);
    RUN_TEST(deterministic_and_stress);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(mem_heap_suite);
    GREATEST_MAIN_END();
}
