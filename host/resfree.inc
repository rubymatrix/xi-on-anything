/*
 * Free a resource at its last release (resfree.h has the rules). Included
 * by ps2limits.inc.
 *
 * The res_subref hook sits at the exit of the game's SubRef (f_10071ec0),
 * where esi is the last resource walked: a root whose count word is 0. Its
 * handle at +0x14 points into the handle pool, whose slot holds the
 * resource. The hook only notes the handle. At the next frame's ps2_frame
 * hook (ps2eng.inc) the handle is decided again and destroyed through the
 * game's own destroy-if-unreferenced (f_10073b20, the pool as this), which
 * runs its own checks again.
 *
 *   FFXI_PS2_RESFREE=1       on at start. The lever "resfree" sets or
 *                            clears the hook; off drops the queue.
 *   FFXI_PS2_RESFREE=alert   destroyed only under the memory alert, as the
 *                            2004 PS2 client purges idle files only when
 *                            memory runs short. The Wii's default.
 *   FFXI_PS2_RESFREE=0       off. The default elsewhere.
 *   FFXI_PS2_RESFREE_MS      the grace: how long a resource must stay at 0.
 *                            Default 0, as the PS2: the next frame.
 *   FFXI_PS2_RESFREE_BUSY=1  nothing destroyed while loads are in flight.
 *   FFXI_HEAP_POISON=1       fill a destroyed resource's block with
 *                            0xDEADBEEF, so a use after free shows.
 *
 * The [heap] line carries the counts. One thing is not known: whether a load
 * of the same file holds a count. Bit 15 and the lock bit are what guard it.
 */
#if defined(FFXI_HOOK_RES_SUBREF) && defined(FFXI_RES_POOL) &&  \
	defined(FFXI_RES_TASKS) && defined(FFXI_RES_DESTROY) && \
	defined(FFXI_RES_LIST) && defined(FFXI_HEAP_RANGES) &&  \
	defined(FFXI_HOOK_PS2_FRAME)
#define HAVE_RESFREE 1
#include "resfree.h"
extern GuestFn rt_hook_res_subref;
static struct Rf g_rf;
/* 1 on, 2 only under the memory alert (ps2eng.inc pe_mem_alert) */
static int g_rf_on, g_rf_busy, g_rf_poison;
static int pe_mem_alert(void);
static uint32_t g_rf_seen, g_rf_poisoned; /* hook calls, blocks poisoned */

static int rf_handle_ok(uint32_t pool, uint32_t h)
{
	return pool && h >= pool + 8u && h <= pool + 0x40004u;
}

/* esi: the last resource walked. */
static void resfree_subref(Guest *g)
{
	uint32_t res = g->esi, pool = rd32(FFXI_RES_POOL + RD);
	++g_rf_seen;
	if (!res_ok(res) || (rd16(res + 0x18u) & 0x7fffu))
		return;
	uint32_t h = rd32(res + 0x14u), link = rd32(res + 0x28u);
	if (!rf_handle_ok(pool, h) || !res_ok(link) || rd32(link) != res ||
	    rd32(h) != res)
		return; /* not a root, or not this resource's handle */
	rf_note(&g_rf, h, res, rt_monotonic_ns() / 1000000ull);
}

static int rf_facts(void *ctx, uint32_t h, uint32_t res, struct RfFacts *f)
{
	(void)ctx;
	uint32_t pool = rd32(FFXI_RES_POOL + RD);
	memset(f, 0, sizeof(*f));
	if (!rf_handle_ok(pool, h) || rd32(h) != res || !res_ok(res))
		return 1; /* valid 0: stale */
	uint32_t link = rd32(res + 0x28u);
	f->valid = 1;
	f->root = res_ok(link) && rd32(link) == res;
	f->word = rd16(res + 0x18u);
	f->lock = rd8(res + 0x1au);
	return 1;
}

static void rf_destroy(void *ctx, uint32_t h)
{
	(void)ctx;
	uint32_t res = rd32(h), size = g_rf_poison ? res_block_size(res) : 0;
	guest_thiscall(FFXI_RES_DESTROY, rd32(FFXI_RES_POOL + RD), 1,
		       (uint32_t[]){ h });
	/* Poison the payload, unless the game kept the resource. */
	if (size && rd32(h) != res) {
		for (uint32_t o = 0; o + 4 <= size; o += 4)
			wr32(res + o, 0xDEADBEEFu);
		++g_rf_poisoned;
	}
}

static void resfree_frame(void)
{
	if (!g_rf_on) {
		g_rf.n = 0;
		return;
	}
	struct RfOps ops = { 0, rf_facts, rf_destroy,
			     g_rf_busy &&
				     (int32_t)rd32(FFXI_RES_TASKS + RD) > 0,
			     g_rf_on == 2 && !pe_mem_alert() };
	rf_frame(&g_rf, rt_monotonic_ns() / 1000000ull, &ops);
}

static int resfree_wanted(void)
{
	return g_rf_on != 0;
}
static void resfree_set(int on)
{
	g_rf_on = on;
	rt_hook_res_subref = on ? resfree_subref : NULL;
	if (!on)
		g_rf.n = 0;
}

static void resfree_setup(void)
{
	const char *e = getenv("FFXI_PS2_RESFREE");
	const char *ms = getenv("FFXI_PS2_RESFREE_MS");
	const char *p = getenv("FFXI_HEAP_POISON");
	rf_init(&g_rf, ms && *ms ? (uint32_t)atol(ms) : 0u);
	g_rf_busy = getenv("FFXI_PS2_RESFREE_BUSY") &&
		    getenv("FFXI_PS2_RESFREE_BUSY")[0] == '1';
	g_rf_poison = p && p[0] == '1';
#if defined(FFXI_WII)
	int mode = e && *e ? (e[0] == '1' ? 1 : e[0] == 'a' ? 2 : 0) : 2;
#else
	int mode = e && *e ? (e[0] == '1' ? 1 : e[0] == 'a' ? 2 : 0) : 0;
#endif
	if (mode) {
		resfree_set(1);
		g_rf_on = mode;
		fprintf(stderr,
			"[ps2] resources freed at their last release%s (FFXI_PS2_RESFREE=%s), grace %u ms%s%s\n",
			mode == 2 ? " while the memory alert is up" : "",
			mode == 2 ? "alert" : "1", g_rf.grace_ms,
			g_rf_busy ? ", not while loads are in flight" : "",
			g_rf_poison ? ", the freed blocks poisoned" : "");
	}
}

/* The [heap] line's part. Empty until the lever has been on. */
static void resfree_log(char *out, size_t cap)
{
	out[0] = 0;
	if (!g_rf_on && !g_rf_seen)
		return;
	int o = snprintf(out, cap,
			 " resfree %s: freed at last release %u, skipped",
			 g_rf_on == 2 ? "under alert" :
			 g_rf_on      ? "on" :
					"off",
			 g_rf.by[RF_FREED]);
	for (int r = 1; r < RF_REASONS && o < (int)cap; ++r)
		o += snprintf(out + o, cap - (size_t)o, " %s %u%s",
			      rf_reason(r), g_rf.by[r],
			      r + 1 < RF_REASONS ? "," : "");
	if (o < (int)cap)
		o += snprintf(
			out + o, cap - (size_t)o,
			"; noted %u (queue full %u, most %u, grace waits %u, %u hook calls%s);",
			g_rf.noted, g_rf.full, g_rf.most, g_rf.kept_grace,
			g_rf_seen, g_rf_poison ? ", poisoned" : "");
}
#else
static inline void resfree_frame(void)
{
}
static inline int resfree_wanted(void)
{
	return 0;
}
static inline void resfree_setup(void)
{
	if (getenv("FFXI_PS2_RESFREE") && getenv("FFXI_PS2_RESFREE")[0] == '1')
		fprintf(stderr,
			"[ps2] build %s has no res_subref hook (or no ps2_frame): FFXI_PS2_RESFREE does nothing\n",
			FFXI_BUILD);
}
static inline void resfree_log(char *out, size_t cap)
{
	if (cap)
		out[0] = 0;
}
#endif
