/*
 * MEM2 carved by role at boot, as the PS2's XiHardInitialize carves its heaps
 * once and never again. The characters' arrays and the zone's lists each get
 * an arena of their own at MEM2's top, so a burst of other allocations (a
 * screenshot's buffers, a zone's DAT parse) cannot split the space they need.
 * The general heap is that much smaller: the arenas come out of the host's
 * keep (plat_posix.c frames_kb), not out of the guest's frames.
 *
 * The sizes are a Dolphin run's peaks over the Markets with 30 players and
 * the Mines (1745 KB and 94 KB), with room above.
 *
 * Each arena is a first-fit heap (xiwl's mem_heap.h). A role asks its arena
 * first and the general heap when the arena has no room, so a wrong size
 * costs speed, never a draw.
 *
 *   FFXI_WII_ARENA_CHARS_KB   the characters' arena (2304; 0 none)
 *   FFXI_WII_ARENA_ZONE_KB    the zone lists' arena (512; 0 none)
 *
 * The host code reaches these through weak symbols, so tests and other ports
 * link without them.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

enum { XI_ARENA_CHARS, XI_ARENA_ZONE, XI_ARENA_N };

/* Carves the arenas from MEM2's top. Before the pager takes its frames. */
void xi_arenas_init(void);
/* KB carved, for the host's keep */
uint32_t xi_arenas_kb(void);
/* 32-byte aligned bytes from the role's arena, NULL when it has no room */
void *xi_arena_alloc(int role, size_t bytes);
/* 1 when p was an arena's (now freed), 0 when it is the heap's */
int xi_arena_free(void *p);
/* The largest free block of the role's arena, in bytes (0: no arena) */
uint32_t xi_arena_largest(int role);
/* One log line's text: each arena's size, use, peak, largest free, fails */
int xi_arenas_text(char *out, size_t cap);
