/*
 * Which translated functions run, window by window: the code a console that
 * pages its code must hold. Only with the translation built by clang with
 * XI_GEN_CFLAGS=-finstrument-functions-after-inlining, which calls
 * __cyg_profile_func_enter at every function's entry, and with
 * FFXI_CODE_SETS=<file>. Then every 15 s, at a Present, the functions
 * entered since the last line are written as one line: "W <seconds> <n>",
 * then each function's address less codesets_frame's, in hex. The host is
 * position-independent, so tools/wii_hotset.py turns that offset back into
 * a name with the host's symbols. Desktop only.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "runtime.h"

void codesets_frame(void);

#if defined(__linux__) || defined(__APPLE__)
/* A power of two, several times the translation's ~22,000 functions. */
#define SLOTS (1u << 17)

struct Slot {
	void *fn;
	uint32_t epoch;
};

static struct Slot g_slots[SLOTS];
static uint32_t g_epoch = 1;
static int g_on = -1;
static FILE *g_out;
static uint64_t g_last_ns, g_start_ns;

__attribute__((no_instrument_function)) static void codesets_init(void)
{
	const char *e = getenv("FFXI_CODE_SETS");

	g_out = e && *e ? fopen(e, "w") : NULL;
	g_on = g_out != NULL;
}

__attribute__((no_instrument_function)) void
__cyg_profile_func_enter(void *fn, void *site)
{
	uint32_t h;
	uint32_t epoch = __atomic_load_n(&g_epoch, __ATOMIC_RELAXED);

	(void)site;
	if (g_on <= 0)
		return;
	h = (uint32_t)(((uintptr_t)fn >> 2) * 2654435761u) & (SLOTS - 1u);
	for (uint32_t n = 0; n < SLOTS; ++n, h = (h + 1u) & (SLOTS - 1u)) {
		void *cur = __atomic_load_n(&g_slots[h].fn, __ATOMIC_RELAXED);

		if (cur != fn &&
		    !(!cur && __atomic_compare_exchange_n(
				      &g_slots[h].fn, &cur, fn, 0,
				      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) &&
		    cur != fn)
			continue;
		/* Threads that race write the same value. */
		if (__atomic_load_n(&g_slots[h].epoch, __ATOMIC_RELAXED) !=
		    epoch)
			__atomic_store_n(&g_slots[h].epoch, epoch,
					 __ATOMIC_RELAXED);
		return;
	}
}

__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void *fn,
								     void *site)
{
	(void)fn;
	(void)site;
}

__attribute__((no_instrument_function)) void codesets_frame(void)
{
	uint64_t now;
	uint32_t e, n = 0;

	if (g_on < 0)
		codesets_init();
	if (!g_on)
		return;
	now = rt_monotonic_ns();
	if (!g_start_ns)
		g_start_ns = g_last_ns = now;
	if (now - g_last_ns < 15000000000ull)
		return;
	g_last_ns = now;
	e = g_epoch;
	__atomic_store_n(&g_epoch, e + 1u, __ATOMIC_RELAXED);
	for (uint32_t i = 0; i < SLOTS; ++i)
		n += g_slots[i].fn && g_slots[i].epoch == e;
	fprintf(g_out, "W %.1f %u", (double)(now - g_start_ns) / 1e9, n);
	for (uint32_t i = 0; i < SLOTS; ++i)
		if (g_slots[i].fn && g_slots[i].epoch == e)
			fprintf(g_out, " %lx",
				(long)((intptr_t)g_slots[i].fn -
				       (intptr_t)(void *)codesets_frame));
	fputc('\n', g_out);
	fflush(g_out);
	rt_log("[codesets] %u functions ran in the last 15 s\n", n);
}
#else
void codesets_frame(void)
{
}
#endif
