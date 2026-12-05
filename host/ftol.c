/*
 * _ftol natively: the glue. The wrap takes the value in ST(0) and leaves what
 * the translation leaves: edx:eax the truncated integer, the x87 stack popped,
 * esp past the return address. ebp, the flags, the control word and the
 * stack's slots stay as they were (the translation's stores below esp are
 * dead). Without FFXI_FTOL=1 or the ftolnat lever the wrap is never set and
 * the game runs its own function.
 */
#include "ftol.h"

#include <stdio.h>
#include <stdlib.h>

#include "build.h"
#include "ftol_core.h"
#include "runtime.h"

#if defined(FFXI_WRAP_FTOL)
static uint32_t g_fast, g_exact; /* calls by path */
static uint32_t g_fast0, g_exact0;
static uint64_t g_since;
static int g_on, g_log;

static void ftol_wrap(Guest *g)
{
	uint32_t lo, hi;

	if (ftol_core(g->st[g->top & 7u], &lo, &hi))
		g_fast++;
	else
		g_exact++;
	g->eax = lo;
	g->edx = hi;
	g->esp += 4;
	g->top = (g->top + 1u) & 7u;
}

void ftol_setup(void)
{
	const char *on = getenv("FFXI_FTOL");
#if !defined(FFXI_WII) && !defined(XI_WII_HOST_TEST)
	if (!on || !*on)
		on = "1";
#endif
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_FTOL_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	if (on && on[0] == '1')
		ftol_set(1);
}

int ftol_set(int on)
{
	if (!g_since)
		g_since = rt_monotonic_ns();
	g_on = on != 0;
	rt_wrap_ftol = g_on ? ftol_wrap : NULL;
	fprintf(stderr,
		"[ftol] _ftol (f_%08x) %s (FFXI_FTOL, the ftolnat lever)\n",
		FFXI_WRAP_FTOL, g_on ? "native" : "the translation's");
	return 0;
}

int ftol_get(void)
{
	return g_on;
}

void ftol_frame(void)
{
	if (!g_log)
		return;
	if (!g_on && g_fast == g_fast0 && g_exact == g_exact0)
		return;
	uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	fprintf(stderr,
		"[ftol] %s: %u calls in %.1f s (%u by the 32-bit conversion, %u by the exact path)\n",
		g_on ? "on" : "off", g_fast - g_fast0 + g_exact - g_exact0,
		(double)(now - g_since) / 1e9, g_fast - g_fast0,
		g_exact - g_exact0);
	g_fast0 = g_fast;
	g_exact0 = g_exact;
	g_since = now;
}
#else
void ftol_setup(void)
{
	fprintf(stderr,
		"[ftol] build %s has no ftol wrap: _ftol stays the translation's\n",
		FFXI_BUILD);
}

int ftol_set(int on)
{
	(void)on;
	return -1;
}

int ftol_get(void)
{
	return 0;
}

void ftol_frame(void)
{
}
#endif
