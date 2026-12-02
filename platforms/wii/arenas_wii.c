/* MEM2's arenas by role. See arenas_wii.h. */
#include "arenas_wii.h"

#include <stdio.h>
#include <stdlib.h>

#include <gccore.h>
#include <ogc/mutex.h>

#include "wl/platform/mem_heap.h"

static const char *const NAMES[XI_ARENA_N] = { "characters", "zone lists" };
static const char *const ENVS[XI_ARENA_N] = { "FFXI_WII_ARENA_CHARS_KB",
					      "FFXI_WII_ARENA_ZONE_KB" };
static const uint32_t DEFAULT_KB[XI_ARENA_N] = { 2304u, 512u };

static WlHeap g_heap[XI_ARENA_N];
static uint32_t g_kb[XI_ARENA_N], g_spills[XI_ARENA_N];
static mutex_t g_lock;
static int g_up;

void xi_arenas_init(void)
{
	if (g_up)
		return;
	LWP_MutexInit(&g_lock, false);
	for (int r = 0; r < XI_ARENA_N; ++r) {
		const char *e = getenv(ENVS[r]);
		uint32_t kb = e && *e ? (uint32_t)strtoul(e, NULL, 10) :
					DEFAULT_KB[r];
		uintptr_t hi = (uintptr_t)SYS_GetArena2Hi(),
			  lo = (uintptr_t)SYS_GetArena2Lo();
		uintptr_t base = (hi - ((uintptr_t)kb << 10)) & ~(uintptr_t)31;

		if (!kb || kb > 16384u || base <= lo + (8u << 20))
			continue;
		SYS_SetArena2Hi((void *)base);
		wl_heap_init(&g_heap[r], (void *)base, hi - base, NAMES[r]);
		/* (the large blocks of a role kept whole for its large asks) */
		g_heap[r].best_fit = true;
		g_kb[r] = kb;
	}
	g_up = 1;
}

uint32_t xi_arenas_kb(void)
{
	uint32_t kb = 0;

	for (int r = 0; r < XI_ARENA_N; ++r)
		kb += g_kb[r];
	return kb;
}

void *xi_arena_alloc(int role, size_t bytes)
{
	void *p;

	if (!g_up || role < 0 || role >= XI_ARENA_N || !g_kb[role])
		return NULL;
	LWP_MutexLock(g_lock);
	p = wl_heap_alloc(&g_heap[role], bytes, 32, NAMES[role], 0, 0);
	if (!p)
		++g_spills[role];
	LWP_MutexUnlock(g_lock);
	return p;
}

int xi_arena_free(void *p)
{
	if (!g_up || !p)
		return 0;
	for (int r = 0; r < XI_ARENA_N; ++r)
		if (g_kb[r] && wl_heap_owns(&g_heap[r], p)) {
			LWP_MutexLock(g_lock);
			wl_heap_free(&g_heap[r], p);
			LWP_MutexUnlock(g_lock);
			return 1;
		}
	return 0;
}

uint32_t xi_arena_largest(int role)
{
	uint32_t n;

	if (!g_up || role < 0 || role >= XI_ARENA_N || !g_kb[role])
		return 0;
	LWP_MutexLock(g_lock);
	n = (uint32_t)wl_heap_largest_free(&g_heap[role]);
	LWP_MutexUnlock(g_lock);
	return n;
}

int xi_arenas_text(char *out, size_t cap)
{
	int o = 0;

	if (cap)
		out[0] = 0;
	for (int r = 0; r < XI_ARENA_N && o >= 0 && (size_t)o < cap; ++r) {
		if (!g_kb[r])
			continue;
		LWP_MutexLock(g_lock);
		const WlHeap *h = &g_heap[r];
		uint32_t used = (uint32_t)(h->used >> 10),
			 peak = (uint32_t)(h->peak >> 10),
			 big = (uint32_t)(wl_heap_largest_free(h) >> 10),
			 live = h->live;
		LWP_MutexUnlock(g_lock);
		o += snprintf(
			out + o, cap - (size_t)o,
			"%s%s %u KB: %u used, %u peak, largest free %u, %u blocks, %u to the heap",
			o ? "; " : "", NAMES[r], g_kb[r], used, peak, big, live,
			g_spills[r]);
	}
	return o;
}
