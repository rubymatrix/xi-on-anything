/*
 * MEM2's room, for the caches that grow while the characters' ring needs the
 * heap. gxzone's lists and zone4's records are made only while MEM2's unclaimed
 * arena is at least FFXI_GX_MEM_FLOOR_KB (1024; 0 turns the floor off): the
 * characters' arrays that do not fit the ring come from the heap
 * (host/gxchars.c's spills), and an arena the caches had emptied refused them
 * (the heap line's "allocations failed"), every one of them a mesh drawn by the
 * game's own skin. What the caches already hold is kept; only new lists and
 * records wait. Off the Wii there is no arena: the room is unlimited, unless a
 * test sets gxroom_probe.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>

#if defined(FFXI_WII)
#include "heap_watch.h"
#endif

/*
 * a test's stand-in for the arena (KB), set where it links; the Wii and a host
 * build leave it out
 */
#if defined(__GNUC__)
extern uint32_t (*gxroom_probe)(void) __attribute__((weak));
#define GXROOM_HAS_PROBE (&gxroom_probe != NULL && gxroom_probe != NULL)
#else
#define GXROOM_HAS_PROBE 0
#define gxroom_probe NULL
#endif

static inline uint32_t gxroom_unclaimed_kb(void)
{
	if (GXROOM_HAS_PROBE)
		return gxroom_probe();
#if defined(FFXI_WII)
	struct XiHeapRoom hr;

	xi_heap_room(&hr);
	return hr.unclaimed2 >> 10;
#else
	return 0xFFFFFFFFu;
#endif
}

static inline uint32_t gxroom_floor_kb(void)
{
	static int have;
	static uint32_t kb = 1024;

	if (!have) {
		const char *e = getenv("FFXI_GX_MEM_FLOOR_KB");

		if (e && e[0])
			kb = (uint32_t)atoi(e);
		have = 1;
	}
	return kb;
}

/* 1 when the arena is under the floor (a new list or record waits) */
static inline int gxroom_low(void)
{
	const uint32_t f = gxroom_floor_kb();

	return f && gxroom_unclaimed_kb() < f;
}
