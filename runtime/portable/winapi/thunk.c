/* Synthetic import addresses and shim dispatch. See thunk.h. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gthread.h"
#include "../plat.h"
#include "thunk.h"

#if defined(_MSC_VER)
#define stricmp_ _stricmp
#else
#include <strings.h>
#define stricmp_ strcasecmp
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

typedef struct Thunk {
	Shim shim;
	ThunkPre pre; /* run before the shim (thunk_pre_rule) */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	void (*table_pre)(void); /* thunk_register_pre's */
#endif
	char name[96]; /* DLL!name */
	uint64_t prof_ns,
		prof_calls; /* the game thread's time in it since the last report */
	uint64_t frame_ns; /* ... in this frame (thunk_frame_end), when frame_tag is the frame's */
	uint32_t frame_calls, frame_tag;
} Thunk;

static uint32_t g_frame_tag = 1;
static unsigned g_touched[256],
	g_ntouched; /* the thunks the game thread called this frame */

static Thunk *g_thunks;
static unsigned g_count, g_cap;
static const ShimDef *g_tables[32];
static unsigned g_ntables;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
static void (*g_table_pres[32])(void);
#endif
static struct {
	const char *dll;
	ThunkPre pre;
	int (*exempt)(const char *name);
} g_pre_rules[4];
static unsigned g_npre_rules;

static ThunkPre pre_for(const char *full)
{
	for (unsigned r = 0; r < g_npre_rules; ++r) {
		const char *d = g_pre_rules[r].dll;
		size_t n = 0;
		while (d[n] && full[n] &&
		       tolower((unsigned char)d[n]) ==
			       tolower((unsigned char)full[n]))
			n++;
		if (!d[n] && full[n] == '!' &&
		    !(g_pre_rules[r].exempt &&
		      g_pre_rules[r].exempt(full + n + 1)))
			return g_pre_rules[r].pre;
	}
	return NULL;
}

void thunk_pre_rule(const char *dll, ThunkPre pre,
		    int (*exempt)(const char *name))
{
	if (g_npre_rules >= sizeof g_pre_rules / sizeof g_pre_rules[0])
		return;
	g_pre_rules[g_npre_rules].dll = dll,
	g_pre_rules[g_npre_rules].pre = pre,
	g_pre_rules[g_npre_rules].exempt = exempt;
	g_npre_rules++;
	for (unsigned i = 0; i < g_count; ++i)
		if (!g_thunks[i].pre)
			g_thunks[i].pre = pre_for(g_thunks[i].name);
}

void thunk_register(const ShimDef *defs)
{
	if (g_ntables < sizeof g_tables / sizeof g_tables[0])
		g_tables[g_ntables++] = defs;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/* The pre of the table that holds this thunk's shim, or NULL. */
static void (*table_pre_for(const char *full, Shim shim))(void)
{
	const char *bang = strchr(full, '!');

	if (!bang || !shim)
		return NULL;
	for (unsigned int t = 0; t < g_ntables; ++t)
		for (const ShimDef *d = g_tables[t]; d->name && g_table_pres[t];
		     ++d)
			if (d->fn == shim && !strcmp(d->name, bang + 1))
				return g_table_pres[t];
	return NULL;
}

void thunk_register_pre(const ShimDef *defs, void (*pre)(void))
{
	for (unsigned int t = 0; t < g_ntables; ++t)
		if (g_tables[t] == defs)
			g_table_pres[t] = pre;
	/* Thunks made before this call get it too. */
	for (unsigned int i = 0; i < g_count; ++i)
		g_thunks[i].table_pre =
			table_pre_for(g_thunks[i].name, g_thunks[i].shim);
}

#endif
static Shim find_shim(const char *dll, const char *name)
{
	for (unsigned t = 0; t < g_ntables; ++t)
		for (const ShimDef *d = g_tables[t]; d->name; ++d)
			if (!strcmp(d->name, name) &&
			    (!d->dll || !stricmp_(d->dll, dll)))
				return d->fn;
	return NULL;
}

uint32_t thunk_for(const char *dll, const char *name)
{
	char full[96];
	snprintf(full, sizeof full, "%s!%s", dll, name);
	for (unsigned i = 0; i < g_count; ++i)
		if (!stricmp_(g_thunks[i].name, full))
			return THUNK_BASE + i * THUNK_STRIDE;
	if (g_count == g_cap) {
		g_cap = g_cap ? g_cap * 2 : 512;
		if (g_cap > THUNK_MAX)
			return 0;
		g_thunks = (Thunk *)realloc(g_thunks, g_cap * sizeof *g_thunks);
	}
	Thunk *t = &g_thunks[g_count];
	memset(t, 0, sizeof *t);
	strcpy(t->name, full);
	t->shim = find_shim(dll, name);
	t->pre = pre_for(full);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	t->table_pre = table_pre_for(full, t->shim);
#endif
	return THUNK_BASE + g_count++ * THUNK_STRIDE;
}

const char *thunk_name_at(uint32_t thunk)
{
	return thunk < g_count ? g_thunks[thunk].name : NULL;
}

const char *thunk_name(uint32_t addr)
{
	if (addr < THUNK_BASE || (addr - THUNK_BASE) % THUNK_STRIDE)
		return NULL;
	uint32_t i = (addr - THUNK_BASE) / THUNK_STRIDE;
	return i < g_count ? g_thunks[i].name : NULL;
}

/* FFXI_RECOMP_TRACE=1: every shim call, with its call site, first four arguments and the result
 * (the portable counterpart of R2's boundary trace, runtime/win32/bridge.c). */
static int g_trace = -1;

void (*thunk_timer)(uint64_t ns);
void (*thunk_scope)(const char *name, int enter);
uint32_t thunk_prof_thread;
static _Thread_local int t_depth;

/* the shims the game thread spent the most time in since the last call, one line, then reset */
void thunk_prof_report(void)
{
	unsigned top[8] = { 0 }, n = 0;
	for (unsigned i = 0; i < g_count; ++i) {
		if (!g_thunks[i].prof_calls)
			continue;
		unsigned k = n < 8 ? n++ : 8;
		while (k > 0 &&
		       g_thunks[top[k - 1]].prof_ns < g_thunks[i].prof_ns) {
			if (k < 8)
				top[k] = top[k - 1];
			k--;
		}
		if (k < 8)
			top[k] = i;
	}
	if (!n)
		return;
	char line[1024];
	int o = snprintf(line, sizeof line, "[gfx]   API time (2 s):");
	for (unsigned k = 0; k < n && o < (int)sizeof line - 100; ++k) {
		const Thunk *t = &g_thunks[top[k]];
		const char *nm = strchr(t->name, '!');
		o += snprintf(line + o, sizeof line - (size_t)o,
			      " %s %.0f ms/%llu", nm ? nm + 1 : t->name,
			      (double)t->prof_ns * 1e-6,
			      (unsigned long long)t->prof_calls);
	}
	rt_log("%s\n", line);
	for (unsigned i = 0; i < g_count; ++i)
		g_thunks[i].prof_ns = g_thunks[i].prof_calls = 0;
}

/*
 * A game-thread frame ended (gfx_queue.c, at its present). A slow one
 * (FFXI_PROFILE) is logged with the shims it spent the most time in and its
 * waits. The rest of the frame was translated code.
 */
void thunk_frame_end(uint32_t frame, uint64_t frame_ns, uint64_t render_wait_ns,
		     uint64_t lock_wait_ns)
{
	static int watching;
	if (!watching)
		gt_watch(plat_thread_id()), watching = 1;
	GtHold h;
	gt_take_long_hold(&h);
	if (frame_ns >= 60000000ull && g_ntouched) {
		unsigned top[5], n = 0;
		uint64_t in_shims = 0;
		for (unsigned j = 0; j < g_ntouched; ++j) {
			unsigned i = g_touched[j];
			in_shims += g_thunks[i].frame_ns;
			unsigned k = n < 5 ? n++ : 5;
			while (k > 0 && g_thunks[top[k - 1]].frame_ns <
						g_thunks[i].frame_ns) {
				if (k < 5)
					top[k] = top[k - 1];
				k--;
			}
			if (k < 5)
				top[k] = i;
		}
		char line[768];
		int o = snprintf(
			line, sizeof line,
			"[switch] long frame #%u: %.1f ms; waiting for the render thread %.1f, the guest lock %.1f; "
			"translated code and the rest %.1f; in shims:",
			frame, (double)frame_ns * 1e-6,
			(double)render_wait_ns * 1e-6,
			(double)lock_wait_ns * 1e-6,
			(double)(frame_ns > in_shims ? frame_ns - in_shims :
						       0) *
				1e-6);
		for (unsigned k = 0; k < n && o < (int)sizeof line - 100; ++k) {
			const Thunk *t = &g_thunks[top[k]];
			const char *nm = strchr(t->name, '!');
			o += snprintf(line + o, sizeof line - (size_t)o,
				      " %s %.1f ms/%u", nm ? nm + 1 : t->name,
				      (double)t->frame_ns * 1e-6,
				      t->frame_calls);
		}
		if (h.ns >= 2000000ull && o < (int)sizeof line - 160) {
			const char *hn = h.in ? strchr(h.in, '!') : NULL;
			o += snprintf(
				line + o, sizeof line - (size_t)o,
				"; the lock held by thread %u for up to %.1f ms (in %s %.1f ms)",
				h.tid, (double)h.ns * 1e-6,
				hn   ? hn + 1 :
				h.in ? h.in :
				       "translated code",
				(double)h.in_ns * 1e-6);
		}
		rt_log("%s\n", line);
	}
	g_frame_tag++, g_ntouched = 0;
}

static int dispatch(Guest *g, uint32_t target, uint32_t idx)
{
	const Thunk *t = &g_thunks[idx];
	Shim s = t->shim;
	ThunkPre pre = t->pre;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	void (*table_pre)(void) = t->table_pre;

	if (table_pre)
		table_pre();
#endif
	if (gt_hold_log)
		gt_shim_in(g_thunks[idx].name);
	if (pre && s)
		pre(idx);
	if (!s) {
		char buf[160];

		snprintf(buf, sizeof(buf),
			 "no shim yet for %s (called from %08x)",
			 g_thunks[idx].name, rd32(g->esp));
		rt_fatal(g, target, buf);
	}
	if (g_trace != 0) {
		if (g_trace < 0) {
			const char *e = getenv("FFXI_RECOMP_TRACE");

			g_trace = e && *e == '1';
		}
		if (g_trace) {
			uint32_t site = rd32(g->esp), a0 = rd32(g->esp + 4),
				 a1 = rd32(g->esp + 8), a2 = rd32(g->esp + 12),
				 a3 = rd32(g->esp + 16);

			s(g);
			rt_log("[trace] %08x %-44s (%08x %08x %08x %08x) = %08x\n",
			       site, g_thunks[idx].name, a0, a1, a2, a3,
			       g->eax);
			return 1;
		}
	}
	if (!thunk_timer) {
		/*
		 * Depth belongs to the timer; on the Switch each TLS read is a
		 * helper call.
		 */
		s(g);
		return 1;
	}
	if (!t_depth) {
		uint64_t t0 = rt_monotonic_ns();
		uint64_t ns;

		t_depth++;
		s(g);
		t_depth--;
		ns = rt_monotonic_ns() - t0;
		thunk_timer(ns);
		gt_note_shim(g_thunks[idx].name, ns);
		if (plat_thread_id() == thunk_prof_thread) {
			Thunk *pt = &g_thunks[idx];

			pt->prof_ns += ns;
			pt->prof_calls++;
			if (pt->frame_tag != g_frame_tag) {
				pt->frame_tag = g_frame_tag;
				pt->frame_ns = 0;
				pt->frame_calls = 0;
				if (g_ntouched < ARRAY_SIZE(g_touched))
					g_touched[g_ntouched++] = idx;
			}
			pt->frame_ns += ns;
			pt->frame_calls++;
		}
		return 1;
	}
	t_depth++;
	s(g);
	t_depth--;
	return 1;
}

int thunk_dispatch(Guest *g, uint32_t target)
{
	uint32_t off = target - THUNK_BASE;
	uint32_t idx;
	/*
	 * Read once: a trace can stop while a shim blocks (a guest thread's
	 * wait), and the leave must not read the cleared pointer.
	 */
	void (*scope)(const char *, int) = thunk_scope;
	int r;

	if (target < THUNK_BASE || (off & (THUNK_STRIDE - 1u)))
		return 0;
	idx = off / THUNK_STRIDE;
	if (idx >= g_count)
		return 0;
	if (!scope)
		return dispatch(g, target, idx);
	scope(g_thunks[idx].name, 1);
	r = dispatch(g, target, idx);
	scope(g_thunks[idx].name, 0);
	return r;
}

unsigned thunk_report_missing(void)
{
	/* gamecore's 1,560 table slots are thunks too; most are never called, so they are only counted */
	unsigned n = 0, slots = 0;
	for (unsigned i = 0; i < g_count; ++i)
		if (!g_thunks[i].shim) {
			if (!strncmp(g_thunks[i].name, "gamecore!", 12))
				slots++;
			else {
				rt_log("[recomp]   no shim: %s\n",
				       g_thunks[i].name);
				n++;
			}
		}
	rt_log("[recomp] %u bound imports have no shim yet (and %u gamecore slots)\n",
	       n, slots);
	return n;
}
