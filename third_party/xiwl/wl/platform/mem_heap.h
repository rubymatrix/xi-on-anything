// SPDX-License-Identifier: MIT
// Platform-independent tagged-heap core: first-fit with immediate coalescing over
// a caller-supplied block. Integer only, no globals, no locking (wl/platform/mem.c locks),
// deterministic: the same call sequence always yields the same addresses. Every block carries a
// 32-byte header, so every returned pointer is 32-byte aligned (GPU/DMA safe).
// Free blocks sit on a LIFO free list; the header records the allocation site for leak reports.
// A block may also be taken from the heap's top end (wl_heap_alloc_top), so that short-lived blocks
// do not divide the free space the long-lived ones are given from below, and a debug fill
// (wl_heap_set_fill) writes every freed byte so that a use after free reads a known value.
#pragma once

#include "wl/base/base.h"

#define WL_HEAP_GRANULE 32u // block sizes and user pointers are multiples of / aligned to this
// the debug fill's byte (wl_heap_set_fill): what a freed block reads until it is given again
#define WL_HEAP_FREE_FILL 0xD3u

// writes the CPU made back to memory for a device (the Wii's DCFlushRange), for the debug fill
typedef void (*WlHeapFlushFn)(void *user, void *memory, size_t bytes);

typedef struct WlHeapBlock WlHeapBlock;

typedef struct WlHeap {
    uint8_t *base; // 32-byte aligned
    size_t size;   // multiple of WL_HEAP_GRANULE
    const char *name;
    WlHeapBlock *free_head;
    size_t used; // bytes in live blocks, headers included (what the budget counts)
    size_t peak;
    uint32_t allocs; // successful allocations ever
    uint32_t frees;
    uint32_t live;  // allocs - frees
    uint32_t fails; // allocation requests that returned NULL
    // false (wl_heap_init's): the first free block that fits; true: the smallest that fits (slower
    // with a long free list, but it keeps the large free blocks whole for large requests)
    bool best_fit;
    // the debug fill (wl_heap_set_fill): on, its flush, the allocations that found their block's
    // fill written over (a store after a free), and the last such block's payload
    bool fill;
    WlHeapFlushFn fill_flush;
    void *fill_user;
    uint32_t fill_broken;
    const void *fill_broken_at;
} WlHeap;

// `memory` may be unaligned: the heap trims it to 32-byte alignment. Needs >= 128 bytes.
void wl_heap_init(WlHeap *heap, void *memory, size_t size, const char *name);

// `align` is 1..32 (a power of two); every result is 32-byte aligned regardless. `site` is a
// static string (usually __FILE__) kept for leak reports; `scene` is an opaque stamp.
// Returns NULL when no free block fits (counts a fail). size 0 allocates the minimum block.
void *wl_heap_alloc(WlHeap *heap, size_t size, size_t align, const char *site, uint32_t line,
                    uint32_t scene);

// wl_heap_alloc from the heap's top end: the free block at the highest address that fits, its top
// part taken (the rest stays free below it). For short-lived or large blocks among long-lived ones:
// the free space below stays whole (man mem/exp_heap, "Allocating Memory Blocks from the Top of the
// Heap Region": a temporary block from the far end so that the free region is not divided).
void *wl_heap_alloc_top(WlHeap *heap, size_t size, size_t align, const char *site, uint32_t line,
                        uint32_t scene);

// The debug fill (the RVL SDK's man mem/common_heap, MEM_HEAP_OPT_DEBUG_FILL: a fill at free to find
// memory access bugs): on, every byte of a block freed from then on (and of the free blocks now) is
// WL_HEAP_FREE_FILL, written back with `flush` (NULL: none) so that a device reading freed memory
// reads the fill too; an allocation checks its block's fill and counts it broken (fill_broken) when
// a store after a free changed it. Off by default; on, a free costs a write of the block.
void wl_heap_set_fill(WlHeap *heap, bool on, WlHeapFlushFn flush, void *user);

// False (and nothing changes) when `ptr` is not a live block of this heap: foreign pointer,
// double free or corrupted header. NULL is a successful no-op.
bool wl_heap_free(WlHeap *heap, void *ptr);

bool wl_heap_owns(const WlHeap *heap, const void *ptr);

// Usable bytes of a live block (>= the size requested), 0 if not a live block.
size_t wl_heap_usable_size(const WlHeap *heap, const void *ptr);

// Largest single allocation that would succeed now (payload bytes).
size_t wl_heap_largest_free(const WlHeap *heap);

// Walks all blocks verifying sizes, back links, magic and the free list. Returns true if sound.
bool wl_heap_check(const WlHeap *heap);

typedef struct {
    const void *ptr;
    size_t size; // payload bytes
    const char *site;
    uint32_t line;
    uint32_t scene;
} WlHeapLive;

// Calls `fn` for each live block in address order; stops early when it returns false.
typedef bool (*WlHeapWalkFn)(void *user, const WlHeapLive *block);
void wl_heap_walk_live(const WlHeap *heap, WlHeapWalkFn fn, void *user);
