/* The host heap and thread stacks, watched. See heap_watch.c. */
#pragma once

#include <stddef.h>
#include <stdint.h>

struct XiHeapRoom {
	/* MEM1's and MEM2's arenas past what the heap has taken */
	uint32_t unclaimed1, unclaimed2;
	/* the heap's size and what it holds free */
	uint32_t heap, heap_free;
	/* allocations that returned nothing, and the largest of them */
	uint32_t failed, largest_failed;
	uint32_t last_failed_size, last_failed_from;
	/* the large allocations held (16 KB or more), and their bytes */
	uint32_t big_live, big_bytes;
	/* MEM2's least unclaimed since the start (after any allocation) */
	uint32_t low2;
	/* large allocations not kept in the table (it was full) */
	uint32_t big_dropped;
};

void xi_heap_room(struct XiHeapRoom *r);
/*
 * Takes zeroed bytes from the top of MEM1's arena, which lies idle once
 * libogc's sbrk has moved to MEM2. Never given back. Returns NULL when fewer
 * than keep bytes would be left.
 */
void *xi_mem1_take(uint32_t bytes, uint32_t keep);
/*
 * Writes the callers holding the most large allocations into out, at most
 * count of them (64 at most), separated by ", ". Returns the text's length.
 */
int xi_heap_top(char *out, int cap, int count);

/*
 * Thread stack depths. Call xi_stack_paint(base, size, fn) at a thread's
 * start: base may be NULL when unknown, fn is a game thread's start function
 * (0 for the host thread). It returns a slot, or -1. A guest thread calls
 * xi_stack_tag(guest start). Call xi_stack_done(slot) at the thread's end.
 * xi_stack_stats reports the deepest use seen, scanning running threads too.
 */
struct XiStackStats {
	/* the painted threads running, and all painted */
	uint32_t live, seen;
	/* the deepest use in bytes (host thread included), its stack size */
	uint32_t deepest, deepest_of;
	/* the deepest of the game's threads, and its stack size */
	uint32_t game_deepest, game_of;
	/* that thread's start function and guest start (0: not a guest) */
	uint32_t game_fn, game_tag;
	/* bumped at each new deepest of the game's threads */
	uint32_t game_records;
	/* the first game thread past 3/4 of its stack (0: none) */
	uint32_t warn_depth, warn_of, warn_fn, warn_tag;
};
int xi_stack_paint(void *base, uint32_t size, uint32_t fn);
void xi_stack_tag(uint32_t tag);
void xi_stack_done(int slot);
void xi_stack_stats(struct XiStackStats *out);

/* The allocator's own calls, reached through the linker's --wrap. */
void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);
void *__real_memalign(size_t a, size_t n);
void *__real_aligned_alloc(size_t a, size_t n);
