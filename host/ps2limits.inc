/*
 * The PS2 client's limits on the Wii, included by host64.c.
 *
 * The game cuts one memory pool into five heaps when it starts: the Data
 * heap (resources and the DAT cache, 64 MB on a small PC), then 10 MB, 16 MB
 * and two of 4 KB, 0x1A02000 past the Data heap's size. Its cache frees only
 * what nothing refers to, and only when the Data heap's largest free block is
 * under twice the next load, so it grows to fill the heap. The PS2 client ran
 * the same cache in 19.44 MiB.
 *
 * Here: the Data heap's size (data_heap), the PS2's adaptive character cap
 * (chars_cap), a heap and resource log (FFXI_HEAP_LOG), the pager's discard of
 * freed blocks (heap_free), the zone-change visitor made safe for discarded
 * pages (mcb_visit), and the pager's region names (FFXI_WII_FAULTMAP). Then
 * resfree.inc, ps2eng.inc, dispobj.inc and gxshadow.inc, which use them.
 * setup_ps2_heap() sets it all up from main().
 */
#include <stdarg.h>

#include "addons/host.h"
#include "mmu_wii.h"
#include "page_discard.h"
#include "region_map.h"

/*
 * data_heap: hooked where the pool's two sizes meet. The Data heap becomes
 * FFXI_POOL_DATA_MB (rounded to 64 KB; 28 with FFXI_PS2 on, else the game's)
 * and the other four stay as the game has them. A heap too small for what one
 * scene refers to makes the game free nothing, load again and wait for ever,
 * so heap_log's evict-nothing and 0x7d2 counts must stay at 0.
 */
#if defined(FFXI_HOOK_DATA_HEAP)
extern GuestFn rt_hook_data_heap;
static uint32_t g_data_heap; /* bytes; 0 the game's */

static void data_heap(Guest *g)
{
	uint32_t was = g->edi;

	g->edi = g_data_heap;
	g->ecx = g_data_heap + 0x1A02000u;
	fprintf(stderr,
		"[ps2] the Data heap: %.2f MB in place of the game's %.2f (the pool %.2f MB in place of %.2f)\n",
		g_data_heap / 1048576.0, was / 1048576.0,
		(g_data_heap + 0x1A02000u) / 1048576.0,
		(was + 0x1A02000u) / 1048576.0);
}
#endif

/*
 * chars_cap: the PS2 client's adaptive character cap. The PS2 starts its
 * DISPOBJMAX at 50 and moves it by its data heap: +1 every 128th frame while
 * the first free block over 1 MB is over 1.5 MB, -1 a frame while no block is
 * over 1 MB, down to 15. This client reads its cap from Config 60 every frame
 * into FFXI_CHARS_DRAWN + 4 and counts characters against it (the cap N draws
 * N - 1). The hook, right after that store, writes its own cap there.
 *
 * Nominal FFXI_WII_CHARS_MAX (15 with FFXI_PS2 on; 0 is Config 60 less one),
 * floor FFXI_WII_CHARS_MIN (15), +1 every FFXI_WII_CHARCAP_GROW (128) frames
 * with room, -1 under pressure. Pressure (xi_chars_cap_mode):
 *   1  the pager, judged over windows of a second: data faults busy for more
 *      than FFXI_WII_CHARCAP_SLOW ms a second (400), or free frames under
 *      FFXI_WII_CHARCAP_FREE (0: off). Room is at most FFXI_WII_CHARCAP_ROOM
 *      ms (100). No decision for FFXI_WII_CHARCAP_HOLD s (10) after a
 *      zone-in, whose loads are not the characters'.
 *   2  the PS2's own rule on the Data heap, every frame. It walks the heap's
 *      headers, touching every page that has a block: for comparison only.
 * Changes are logged at most every 5 s.
 */
#if defined(FFXI_HOOK_CHARS_CAP) && defined(FFXI_CHARS_DRAWN)
#define HAVE_CHARS_CAP 1
extern GuestFn rt_hook_chars_cap;
static int g_cap_mode; /* xi_chars_cap_mode() when the hook is set */
/* characters drawn (the PS2's DISPOBJMAX) */
static int g_cap = -1, g_cap_nominal, g_cap_min = 15, g_cap_max_env;
static unsigned int g_cap_grow = 128, g_cap_frame;
static uint32_t g_cap_hi_ms = 400, g_cap_lo_ms = 100, g_cap_free_lo;
static uint32_t g_cap_hold_ms = 10000;
/* the last window's measure (UINT32_MAX: none yet) */
static uint32_t g_cap_rate_ms = UINT32_MAX, g_cap_rate_n;
static uint32_t g_cap_free = UINT32_MAX;
static int g_cap_held; /* in the hold after a zone-in */
/* rule 2: MB of the first free block over 1 MB, 0 none */
static double g_cap_heap_first = -1.0;
/* since the last [charcap] line */
static int g_cap_changes, g_cap_from = -1, g_cap_low, g_cap_high;
static void chars_cap_log(void);

/* The PS2's rule: the first free block over 1 MB, in address order. */
static int chars_cap_heap(void)
{
#if defined(FFXI_HEAP_RANGES)
	uint32_t b = rd32(FFXI_HEAP_RANGES), end = rd32(FFXI_HEAP_RANGES + 4);
	uint32_t n = 0, first = 0;

	if (!b || b >= end)
		return 0;
	while (b && b < end && n++ < 1000000u) {
		uint32_t next = rd32(b + 8);
		uint32_t size;

		if (next <= b || next > end)
			break;
		size = next - b - 0x20u;
		if (!rd32(b + 4) && size > 0x100000u) {
			first = size;
			break;
		}
		b = next;
	}
	g_cap_heap_first = first / 1048576.0;
	if (!first)
		return -1;
	return first > 0x180000u ? 1 : 0;
#else
	return 0;
#endif
}

/*
 * -1 a step down now, +1 room, 0 hold. The pager's rule judges a window from
 * the last decision to the first frame a second or more later. Its verdict is
 * the room until the next one, so it steps down at most once a window.
 */
static int chars_cap_pressure(uint64_t now_ms)
{
	static uint64_t base_at, hold_until, zone_when;
	static uint32_t base_ms, base_n;
	static int verdict;
	struct XiMmuPressure p;
	uint64_t when = 0, span;
	uint8_t b[4];

	if (g_cap_mode == 2)
		return chars_cap_heap();
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) &&
	    when != zone_when) {
		zone_when = when;
		hold_until = now_ms + g_cap_hold_ms;
		base_at = 0;
		verdict = 0;
	}
	if (!xi_mmu_pressure(&p))
		return 0;
	g_cap_free = p.free_frames;
	g_cap_held = now_ms < hold_until;
	if (g_cap_held)
		return 0;
	if (!base_at) {
		base_at = now_ms;
		base_ms = p.data_ms;
		base_n = p.data;
		return 0;
	}
	span = now_ms - base_at;
	if (span < 1000)
		return verdict > 0;
	g_cap_rate_ms =
		(uint32_t)((uint64_t)(p.data_ms - base_ms) * 1000u / span);
	g_cap_rate_n = (uint32_t)((uint64_t)(p.data - base_n) * 1000u / span);
	base_at = now_ms;
	base_ms = p.data_ms;
	base_n = p.data;
	if (g_cap_rate_ms > g_cap_hi_ms ||
	    (g_cap_free_lo && p.free_frames < g_cap_free_lo))
		verdict = -1;
	else if (g_cap_rate_ms <= g_cap_lo_ms &&
		 (!g_cap_free_lo || p.free_frames >= 2 * g_cap_free_lo))
		verdict = 1;
	else
		verdict = 0;
	return verdict;
}

static void chars_cap_why(char *out, size_t n)
{
	if (g_cap_heap_first >= 0)
		snprintf(out, n,
			 "the Data heap's first free block over 1 MB %.2f MB",
			 g_cap_heap_first);
	else if (g_cap_held)
		snprintf(out, n, "held after a zone-in");
	else if (g_cap_rate_ms != UINT32_MAX)
		snprintf(
			out, n,
			"data faults %u ms a second (%u of them), %u frames free",
			g_cap_rate_ms, g_cap_rate_n, g_cap_free);
	else
		snprintf(out, n, "no measure yet");
}

/* eax holds Config 60 as the game stored it (its cap, one more than drawn). */
static void chars_cap(Guest *g)
{
	uint64_t now = rt_monotonic_ns() / 1000000ull;
	int config = (int)g->eax;
	int nominal, was = g_cap, d;

	if (g_cap_max_env > 0)
		nominal = g_cap_max_env;
	else
		nominal = config > 1 && config < 256 ? config - 1 : 50;
	if (nominal < g_cap_min)
		nominal = g_cap_min;
	if (g_cap < 0 || nominal != g_cap_nominal) {
		if (g_cap < 0 || g_cap > nominal)
			g_cap = nominal;
		if (g_cap_nominal && nominal != g_cap_nominal)
			fprintf(stderr,
				"[charcap] nominal %d -> %d characters (Config 60 %d)\n",
				g_cap_nominal, nominal, config);
		g_cap_nominal = nominal;
	}
	d = chars_cap_pressure(now);
	++g_cap_frame;
	if (d < 0)
		g_cap -= g_cap > g_cap_min;
	else if (d > 0 && g_cap_frame % g_cap_grow == 0)
		g_cap += g_cap < nominal;
	wr32(FFXI_CHARS_DRAWN + 4, (uint32_t)g_cap + 1u);
	if (was >= 0 && g_cap != was) {
		if (g_cap_from < 0) {
			g_cap_from = was;
			g_cap_low = was;
			g_cap_high = was;
		}
		g_cap_changes++;
		if (g_cap < g_cap_low)
			g_cap_low = g_cap;
		if (g_cap > g_cap_high)
			g_cap_high = g_cap;
	}
	chars_cap_log();
}

/*
 * The first change at once, then at most a line every 5 s. present_hook
 * calls it too, so a change shows even while the game stops calling the hook
 * (a loading screen).
 */
static void chars_cap_log(void)
{
	static uint64_t last_ms;
	uint64_t now;
	char why[112];

	if (!g_cap_changes)
		return;
	now = rt_monotonic_ns() / 1000000ull;
	if (last_ms && now - last_ms < 5000)
		return;
	chars_cap_why(why, sizeof(why));
	fprintf(stderr,
		"[charcap] %d -> %d characters (%d change%s, %d to %d; nominal %d, floor %d): %s\n",
		g_cap_from, g_cap, g_cap_changes, g_cap_changes == 1 ? "" : "s",
		g_cap_low, g_cap_high, g_cap_nominal, g_cap_min, why);
	last_ms = now;
	g_cap_changes = 0;
	g_cap_from = -1;
}

/* An integer switch clamped to lo..hi; def when unset or empty. */
static int chars_cap_env(const char *name, int lo, int hi, int def)
{
	const char *e = getenv(name);
	int v;

	if (!e || !*e)
		return def;
	v = atoi(e);
	return v < lo ? lo : v > hi ? hi : v;
}

static void setup_chars_cap(void)
{
	char rule[200], nominal[48];

	g_cap_mode = xi_chars_cap_mode();
	if (!g_cap_mode)
		return;
	g_cap_min = chars_cap_env("FFXI_WII_CHARS_MIN", 1, 254, 15);
	/* 15, the PS2's floor: each character in a crowd costs ~2.8 ms. */
	g_cap_max_env = chars_cap_env("FFXI_WII_CHARS_MAX", 0, 254,
				      xi_ps2_limits() ? 15 : 0);
	g_cap_grow = (unsigned int)chars_cap_env("FFXI_WII_CHARCAP_GROW", 1,
						 1000000, 128);
	g_cap_hi_ms =
		(uint32_t)chars_cap_env("FFXI_WII_CHARCAP_SLOW", 0, 1000, 400);
	g_cap_lo_ms =
		(uint32_t)chars_cap_env("FFXI_WII_CHARCAP_ROOM", 0, 1000, 100);
	g_cap_free_lo =
		(uint32_t)chars_cap_env("FFXI_WII_CHARCAP_FREE", 0, 65535, 0);
	g_cap_hold_ms =
		(uint32_t)chars_cap_env("FFXI_WII_CHARCAP_HOLD", 0, 3600, 10) *
		1000u;
	rt_hook_chars_cap = chars_cap;
	if (g_cap_mode == 1)
		snprintf(
			rule, sizeof(rule),
			"the pager's, a decision a second: down over %u ms a second on data faults%s, room at %u or less; none for %u s after a zone-in",
			g_cap_hi_ms,
			g_cap_free_lo ? " or under the free frames given" : "",
			g_cap_lo_ms, g_cap_hold_ms / 1000u);
	else
		snprintf(
			rule, sizeof(rule),
			"the PS2's on the Data heap: up while its first free block over 1 MB is over 1.5, down while none is over 1");
	if (g_cap_max_env)
		snprintf(nominal, sizeof(nominal), "%d (FFXI_WII_CHARS_MAX)",
			 g_cap_max_env);
	else
		snprintf(nominal, sizeof(nominal), "Config 60's less one");
	fprintf(stderr,
		"[charcap] the PS2's character cap: nominal %s, floor %d, +1 every %u frames with room, -1 under pressure; pressure %s (FFXI_WII_CHARCAP=0: Config 60's)\n",
		nominal, g_cap_min, g_cap_grow, rule);
}
#else
static void setup_chars_cap(void)
{
	const char *e = getenv("FFXI_WII_CHARCAP");

	if (e && strcmp(e, "0"))
		fprintf(stderr,
			"[charcap] build %s has no chars_cap hook: FFXI_WII_CHARCAP does nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * heap_log: with FFXI_HEAP_LOG=<seconds>, a line every that many seconds and
 * at each zone-in. It gives the five heaps' use, the Data heap's free blocks,
 * the resource census, resfree's counts, the largest allocation of each kind
 * since the last line, the allocator's errors (0x7d2: a heap full), the
 * times the cache found nothing to free, and the most characters drawn in a
 * frame against the cap. The heaps are read while the game may allocate: a
 * figure, not an audit.
 */
#if defined(FFXI_HOOK_HEAP_ALLOC) && defined(FFXI_HOOK_HEAP_ERROR) && \
	defined(FFXI_HOOK_EVICT_NONE) && defined(FFXI_HEAP_RANGES) && \
	defined(FFXI_CHARS_DRAWN)
#define HAVE_HEAP_LOG 1
extern GuestFn rt_hook_heap_alloc, rt_hook_heap_error, rt_hook_evict_none;
static uint32_t g_alloc_max[7], g_alloc_calls, g_heap_errors, g_heap_full;
static uint32_t g_evict_none, g_heap_log_ms, g_chars_max;

static void heap_log_line(const char *why);

/* The game's allocator: (size, kind). */
static void heap_alloc(Guest *g)
{
	static unsigned int big;
	uint32_t size = rd32(g->esp + 4), kind = rd32(g->esp + 8);

	g_alloc_calls++;
	if (kind < 7 && size > g_alloc_max[kind])
		g_alloc_max[kind] = size;
	/* What a small Data heap has to find in one piece. */
	if (size >= (2u << 20) && ++big <= 50)
		fprintf(stderr, "[ps2] the game asks %.2f MB of heap kind %u\n",
			size / 1048576.0, kind);
}

/* The game's error report: (code). Silent unless its log is on. */
static void heap_error(Guest *g)
{
	uint32_t code = rd32(g->esp + 4);

	g_heap_errors++;
	if (code == 0x7d2)
		g_heap_full++;
	if (g_heap_errors <= 20)
		fprintf(stderr,
			"[ps2] the game's error %#x (%u so far, %u of them 0x7d2)\n",
			code, g_heap_errors, g_heap_full);
	if (code == 0x7d2 && g_heap_full <= 3)
		heap_log_line("full");
}

/* The cache found no resource that nothing refers to. */
static void evict_none(Guest *g)
{
	(void)g;
	if (++g_evict_none <= 20 || g_evict_none % 1000 == 0)
		fprintf(stderr,
			"[ps2] the cache found nothing to free (%u times)\n",
			g_evict_none);
}

/*
 * Heap k's blocks in address order. A block's 0x20-byte header has +4
 * nonzero while in use and +8 the next header. mb: used, free and largest
 * free MB, then the block count.
 */
static void heap_walk(int k, double mb[4])
{
	uint32_t b = rd32(FFXI_HEAP_RANGES + 8u * (uint32_t)k);
	uint32_t end = rd32(FFXI_HEAP_RANGES + 8u * (uint32_t)k + 4);
	uint32_t used = 0, free_ = 0, largest = 0, n = 0;

	while (b && b < end && n++ < 2000000u) {
		uint32_t next = rd32(b + 8);
		uint32_t size;

		if (next <= b || next > end)
			break;
		size = next - b - 0x20u;
		if (rd32(b + 4)) {
			used += size;
		} else {
			free_ += size;
			if (size > largest)
				largest = size;
		}
		b = next;
	}
	mb[0] = used / 1048576.0;
	mb[1] = free_ / 1048576.0;
	mb[2] = largest / 1048576.0;
	mb[3] = n;
}

#endif

/* The game's resource objects, for the census and resfree.inc. */
#if defined(FFXI_RES_LIST) && defined(FFXI_RES_POOL) && \
	defined(FFXI_RES_TASKS) && defined(FFXI_HEAP_RANGES)
#define HAVE_RES_WALK 1
static int res_ok(uint32_t a)
{
	return a >= 0x01000000u && a < 0xF0000000u && !(a & 3u);
}

/* The size of the in-use heap block whose payload is res, or 0. */
static uint32_t res_block_size(uint32_t res)
{
	uint32_t h = res - 0x20u;

	for (uint32_t k = 0; k < 5; ++k) {
		uint32_t b = rd32(FFXI_HEAP_RANGES + 8u * k);
		uint32_t end = rd32(FFXI_HEAP_RANGES + 8u * k + 4u);
		uint32_t next;

		if (h < b || h >= end)
			continue;
		next = rd32(h + 8u);
		if (!rd32(h + 4u) || next <= h + 0x20u || next > end)
			return 0;
		return next - h - 0x20u;
	}
	return 0;
}
#endif

/* Free a resource at its last release (the resfree lever). */
#include "resfree.inc"

#ifdef HAVE_HEAP_LOG

/*
 * The resource census: what the game's file list holds. FFXI_RES_LIST holds
 * the list's head. Each object's next is [[obj + 0x10]], its root is the
 * object whose [+0x28] link points back at itself, and the root's resource
 * [[root + 0x14]] keeps the reference count the cache tests at +0x18. Read
 * while the game may change them: a figure, as heap_walk's.
 */
#ifdef HAVE_RES_WALK
static uint32_t res_root(uint32_t o)
{
	for (int i = 0; i < 64 && res_ok(o); ++i) {
		uint32_t link = rd32(o + 0x28);
		uint32_t parent = link && res_ok(link) ? rd32(link) : 0u;

		if (parent == o)
			return o;
		o = parent;
	}
	return 0;
}

struct res_counts {
	uint32_t n, roots, ref0, ref0_bytes, roots_bytes, unsized, bad;
};

static void res_count_root(uint32_t o, struct res_counts *c)
{
	uint32_t slot = rd32(o + 0x14);
	uint32_t res = res_ok(slot) ? rd32(slot) : 0u;
	uint32_t sz;

	++c->roots;
	if (!res_ok(res)) {
		++c->bad;
		return;
	}
	sz = res_block_size(res);
	c->unsized += sz == 0;
	c->roots_bytes += sz;
	if (rd32(res + 0x18) == 0) {
		++c->ref0;
		c->ref0_bytes += sz;
	}
}

static void res_census(char *out, size_t cap)
{
	struct res_counts c = { 0 };
	uint32_t head = rd32(FFXI_RES_LIST), pool;
	uint32_t o = res_ok(head) ? rd32(head) : 0u;

	while (res_ok(o) && c.n < 300000u) {
		uint32_t link;

		++c.n;
		if (res_root(o) == o)
			res_count_root(o, &c);
		link = rd32(o + 0x10);
		o = res_ok(link) ? rd32(link) : 0u;
	}
	pool = rd32(FFXI_RES_POOL);
	snprintf(
		out, cap,
		" resources: %u on the list, %u roots (their own blocks %u KB, %u unsized, %u unreadable), %u ref-0 roots (%u KB); tasks in flight %d; handles %u;",
		c.n, c.roots, c.roots_bytes >> 10, c.unsized, c.bad, c.ref0,
		c.ref0_bytes >> 10, (int)rd32(FFXI_RES_TASKS),
		res_ok(pool) ? rd32(pool + 0x4000cu) : 0u);
}
#else
static void res_census(char *out, size_t cap)
{
	if (cap)
		out[0] = 0;
}
#endif

/* Heap k's free blocks: how many, the largest and the second largest. */
static void heap_free_shape(int k, uint32_t *n, uint32_t *l1, uint32_t *l2)
{
	uint32_t b = rd32(FFXI_HEAP_RANGES + 8u * (uint32_t)k);
	uint32_t end = rd32(FFXI_HEAP_RANGES + 8u * (uint32_t)k + 4);
	uint32_t steps = 0;

	*n = 0;
	*l1 = 0;
	*l2 = 0;
	while (b && b < end && steps++ < 2000000u) {
		uint32_t next = rd32(b + 8);
		uint32_t size;

		if (next <= b || next > end)
			break;
		size = next - b - 0x20u;
		if (!rd32(b + 4)) {
			++*n;
			if (size > *l1) {
				*l2 = *l1;
				*l1 = size;
			} else if (size > *l2) {
				*l2 = size;
			}
		}
		b = next;
	}
}

/* Appends to line[*o], keeping *o within cap. */
static void heap_put(char *line, size_t cap, int *o, const char *fmt, ...)
	__attribute__((format(printf, 4, 5)));
static void heap_put(char *line, size_t cap, int *o, const char *fmt, ...)
{
	va_list ap;

	if (*o >= (int)cap)
		return;
	va_start(ap, fmt);
	*o += vsnprintf(line + *o, cap - (size_t)*o, fmt, ap);
	va_end(ap);
}

static void heap_log_line(const char *why)
{
	static const char *const NAMES[5] = { "data", "elem", "extend", "temp",
					      "k6" };
	uint32_t fn = 0, f1 = 0, f2 = 0;
	char line[1600], rc[200], rf[420];
	int o = 0;

	heap_put(line, sizeof(line), &o, "[heap] %s:", why);
	for (int k = 0; k < 5; ++k) {
		double mb[4];

		heap_walk(k, mb);
		heap_put(line, sizeof(line), &o,
			 " %s %.2f used %.2f free %.2f largest;", NAMES[k],
			 mb[0], mb[1], mb[2]);
	}
	heap_free_shape(0, &fn, &f1, &f2);
	heap_put(line, sizeof(line), &o,
		 " data free blocks %u (%.2f, %.2f MB);", fn, f1 / 1048576.0,
		 f2 / 1048576.0);
	res_census(rc, sizeof(rc));
	heap_put(line, sizeof(line), &o, "%s", rc);
	resfree_log(rf, sizeof(rf));
	heap_put(line, sizeof(line), &o, "%s", rf);
	heap_put(line, sizeof(line), &o,
		 " largest asked (KB) 0/1 %u/%u 2/3 %u/%u 4 %u;",
		 g_alloc_max[0] >> 10, g_alloc_max[1] >> 10,
		 g_alloc_max[2] >> 10, g_alloc_max[3] >> 10,
		 g_alloc_max[4] >> 10);
	heap_put(
		line, sizeof(line), &o,
		" %u allocations, errors %u (0x7d2 %u), evict-nothing %u, characters %u of %u",
		g_alloc_calls, g_heap_errors, g_heap_full, g_evict_none,
		g_chars_max, rd32(FFXI_CHARS_DRAWN + 4));
#ifdef HAVE_CHARS_CAP
	if (g_cap_mode && g_cap >= 0) {
		char cw[112];

		chars_cap_why(cw, sizeof(cw));
		heap_put(line, sizeof(line), &o,
			 "; the cap %d characters (nominal %d, floor %d; %s)",
			 g_cap, g_cap_nominal, g_cap_min, cw);
	}
#endif
	if (o > (int)sizeof(line) - 2)
		o = (int)sizeof(line) - 2;
	line[o] = '\n';
	line[o + 1] = 0;
	fputs(line, stderr);
	memset(g_alloc_max, 0, sizeof(g_alloc_max));
	g_alloc_calls = 0;
	g_chars_max = 0;
}
#endif

static void heap_log_frame(void)
{
#ifdef HAVE_HEAP_LOG
	static uint64_t last, zone_when;
	uint64_t now, when = 0;
	uint32_t c;
	uint8_t b[4];

	if (!g_heap_log_ms)
		return;
	c = rd32(FFXI_CHARS_DRAWN);
	if (c > g_chars_max && c < 10000)
		g_chars_max = c;
	now = rt_monotonic_ns() / 1000000ull;
	if (!last)
		last = now;
	if (xi_packet_last(0, 0x00A, b, sizeof(b), &when) &&
	    when != zone_when) {
		zone_when = when;
		heap_log_line("zone-in");
		last = now;
	} else if (now - last >= g_heap_log_ms) {
		heap_log_line("every");
		last = now;
	}
#endif
}

/*
 * heap_free, heap_freed: the game's block free, hooked at its entry and at
 * its ret. At the entry the block and its neighbour are noted for this
 * thread. At the ret eax is the merged free block. The free's walk loops
 * hold safepoints, so another thread may have taken the block by then: the
 * ret checks it again (freed_merged_ok) before the pager discards the whole
 * pages this free gave back (FFXI_WII_DISCARD, 1 by default). The PS2's heap
 * reuses a freed load buffer; here its pages would otherwise be written to
 * the swap file. gxchars also drops what it read from a freed block.
 */
#if defined(FFXI_HOOK_HEAP_FREE) && defined(FFXI_HOOK_HEAP_FREED)
extern GuestFn rt_hook_heap_free, rt_hook_heap_freed;
/* 0 when no free is under way on this thread */
static RT_TLS uint32_t t_free_block, t_free_gave_end;

/* [esp + 4] is the block's header. */
static void heap_free(Guest *g)
{
	uint32_t b = rd32(g->esp + 4u), next;

	t_free_block = 0;
	if (!b || !rd32(b + 4u))
		return; /* free already: the call does nothing */
	next = rd32(b + 8u);
	/* The heap's last block has no known end: all above it. */
	if ((next > b || !next) && gxchars_on())
		gxchars_freed(b, next ? next : 0xFFFFFFFFu);
	t_free_block = b;
	t_free_gave_end = freed_gave_end(next, next ? rd32(next + 4u) : 1u);
}

static void heap_freed(Guest *g)
{
	uint32_t m = g->eax, b = t_free_block, m_next;

	t_free_block = 0;
	if (!b || !m)
		return;
	m_next = rd32(m + 8u);
	if (!freed_merged_ok(m, rd32(m + 4u), m_next, b))
		return;
	xi_mmu_freed(m + FREED_HEADER, m_next, b, t_free_gave_end);
}

static void setup_heap_free(void)
{
	int mode = xi_mmu_discard_mode();
	const char *what =
		mode == XI_MMU_DISCARD_ON ?
			"their pages discarded (FFXI_WII_DISCARD=1, the default; the mcb_visit hooks keep the zone-change visitor safe)" :
		mode == XI_MMU_DISCARD_COUNT ?
			"their pages counted, kept (FFXI_WII_DISCARD=count)" :
		mode == XI_MMU_DISCARD_CHECK ?
			"their pages counted, kept, first loads checked (FFXI_WII_DISCARD=check)" :
			"kept (FFXI_WII_DISCARD=1 discards, count or check measure)";

	if (mode != XI_MMU_DISCARD_OFF) {
		rt_hook_heap_free = heap_free;
		rt_hook_heap_freed = heap_freed;
	} else if (gxchars_on()) {
		rt_hook_heap_free = heap_free; /* gxchars' cache alone */
	}
	fprintf(stderr, "[ps2] freed heap blocks: %s\n", what);
}
#else
static void setup_heap_free(void)
{
	fprintf(stderr,
		"[ps2] build %s has no heap_free and heap_freed hooks: FFXI_WII_DISCARD does nothing\n",
		FFXI_BUILD);
}
#endif

/*
 * mcb_visit: on a zone change the game visits each in-use block of a heap
 * and calls slot 1 of the vtable in its first dword. The hook sits after the
 * vtable's load into edx: esi is the block's header, [edi] the call's code. A
 * block carved out of a discarded range before any object was written there
 * has first dword 0. With the fix on, edx becomes Mcb's own vtable
 * (FFXI_MCB_NOP_VT), whose slot 1 is `ret 4`, so the visit does nothing.
 *
 * The visit may free the visited block itself, merged into a free
 * neighbour; the game then reads its next header from a header that is no
 * longer one, and reads 0 where the discard zeroed its page.
 * mcb_visit_next, after that load, then walks the heap from its start to the
 * first live block above the visited one.
 *
 *   FFXI_MCB_VISIT=1  the first dword fix; 2 also the walk; 0 off.
 *                     Unset: 2 where the pager discards (on or check).
 *   FFXI_VISIT_LOG=1  a census: each code's vtables and slot-1 targets, the
 *                     blocks with first dword 0 or outside .rdata, printed
 *                     once the visits stop and at exit.
 */
#if defined(FFXI_HOOK_MCB_VISIT) && defined(FFXI_HOOK_MCB_VISIT_NEXT) && \
	defined(FFXI_MCB_NOP_VT) && defined(FFXI_HEAP_RANGES) &&         \
	defined(FFXI_IMAGE_RDATA) && defined(FFXI_IMAGE_DATA)
extern GuestFn rt_hook_mcb_visit, rt_hook_mcb_visit_next;
#define VISIT_ROWS 400
struct visit_row {
	uint32_t code, vt, target, n;
};
static struct visit_row g_visit_row[VISIT_ROWS];
static uint32_t g_visit_odd, g_visit_rows, g_visit_total, g_visit_zero;
static uint32_t g_visit_fixed, g_visit_nonvt, g_visit_bit0, g_visit_over;
static uint64_t g_visit_last_ms;
/* g_visit_fix: 0 off, 1 the first dword, 2 and the next block */
static int g_visit_fix, g_visit_log;
static uint32_t g_visit_next0, g_visit_next_fixed, g_visit_next_lost;
static RT_TLS uint32_t t_visit_cur, t_visit_armed;

static void visit_log_dump(const char *why)
{
	if (!g_visit_total)
		return;
	fprintf(stderr,
		"[visit] %s: %u blocks visited, %u with first dword 0%s, %u first dwords outside .rdata, %u with header bit 0 set\n",
		why, g_visit_total, g_visit_zero,
		g_visit_fixed ? " (made no-ops)" : "", g_visit_nonvt,
		g_visit_bit0);
	if (g_visit_next0)
		fprintf(stderr,
			"[visit] %u visited blocks whose next block read as 0 afterwards: %u recovered, %u not\n",
			g_visit_next0, g_visit_next_fixed, g_visit_next_lost);
	g_visit_next0 = 0;
	g_visit_next_fixed = 0;
	g_visit_next_lost = 0;
	for (uint32_t i = 0; i < g_visit_rows; ++i)
		fprintf(stderr,
			"[visit]   code %u vtable %08x slot1 -> %08x: %u\n",
			g_visit_row[i].code, g_visit_row[i].vt,
			g_visit_row[i].target, g_visit_row[i].n);
	if (g_visit_over)
		fprintf(stderr,
			"[visit]   (%u visits of more distinct vtables than the %d rows)\n",
			g_visit_over, VISIT_ROWS);
	g_visit_rows = 0;
	g_visit_total = 0;
	g_visit_zero = 0;
	g_visit_fixed = 0;
	g_visit_nonvt = 0;
	g_visit_bit0 = 0;
	g_visit_over = 0;
}

static void visit_census(uint32_t blk, uint32_t vt, uint32_t code, int in_rdata)
{
	uint32_t target = in_rdata ? rd32(vt + 4u) : 0u, i = 0;

	g_visit_last_ms = rt_monotonic_ns() / 1000000ull;
	g_visit_bit0 += (rd32(blk + 0x18u) & 1u) != 0;
	while (i < g_visit_rows &&
	       !(g_visit_row[i].code == code && g_visit_row[i].vt == vt))
		++i;
	if (i < g_visit_rows)
		++g_visit_row[i].n;
	else if (g_visit_rows < VISIT_ROWS)
		g_visit_row[g_visit_rows++] =
			(struct visit_row){ code, vt, target, 1 };
	else
		++g_visit_over;
}

static void mcb_visit(Guest *g)
{
	uint32_t blk = g->esi, vt = g->edx;
	uint32_t code = g->edi >= 0x01000000u ? rd32(g->edi) : 0xFFFFFFFFu;
	int in_rdata = vt >= FFXI_IMAGE_RDATA && vt < FFXI_IMAGE_DATA;

	t_visit_cur = g->esi;
	t_visit_armed = 1;
	++g_visit_total;
	if (g_visit_log)
		visit_census(blk, vt, code, in_rdata);
	/* The first few odd blocks at once: a crash may follow. */
	if ((vt == 0 || !in_rdata) && g_visit_log && g_visit_odd < 12) {
		++g_visit_odd;
		fprintf(stderr,
			"[visit] code %u: block %08x (header +4 %08x +8 %08x +0x18 %08x) first dwords %08x %08x %08x %08x\n",
			code, blk, rd32(blk + 4u), rd32(blk + 8u),
			rd32(blk + 0x18u), vt, rd32(blk + 0x24u),
			rd32(blk + 0x28u), rd32(blk + 0x2cu));
		fflush(stderr);
	}
	if (vt == 0) {
		++g_visit_zero;
		if (g_visit_fix) {
			g->edx = FFXI_MCB_NOP_VT;
			++g_visit_fixed;
		}
	} else if (!in_rdata) {
		++g_visit_nonvt;
	}
}

/* ebp is the end of the heap being walked. */
static void mcb_visit_next(Guest *g)
{
	uint32_t start = 0, cur = t_visit_cur, h;

	if (!t_visit_armed)
		return;
	t_visit_armed = 0;
	if (g->esi)
		return;
	++g_visit_next0;
	if (g_visit_fix < 2)
		return;
	for (uint32_t k = 0; k < 6 && !start; ++k)
		if (rd32(FFXI_HEAP_RANGES + 8u * k + 4u) == g->ebp)
			start = rd32(FFXI_HEAP_RANGES + 8u * k);
	h = start;
	for (uint32_t steps = 0; h && h <= cur && steps < 4000000u; ++steps) {
		uint32_t next = rd32(h + 8u);

		h = next > h ? next : 0u;
	}
	if (h && h <= g->ebp) {
		g->esi = h;
		++g_visit_next_fixed;
	} else {
		++g_visit_next_lost;
	}
}

static void visit_log_atexit(void)
{
	visit_log_dump("at exit");
}

/* Each frame: the census, once the visits have stopped for 2 s. */
static void visit_log_poll(void)
{
	if (g_visit_log && g_visit_total &&
	    rt_monotonic_ns() / 1000000ull - g_visit_last_ms > 2000)
		visit_log_dump("after a zone change");
}

static void setup_mcb_visit(void)
{
	const char *v = getenv("FFXI_MCB_VISIT");
	const char *l = getenv("FFXI_VISIT_LOG");
	int mode = xi_mmu_discard_mode();

	g_visit_log = l && l[0] == '1';
	if (v && v[0])
		g_visit_fix = v[0] == '1' ? 1 : v[0] == '2' ? 2 : 0;
	else
		g_visit_fix = mode == XI_MMU_DISCARD_ON ||
					      mode == XI_MMU_DISCARD_CHECK ?
				      2 :
				      0;
	if (!g_visit_fix && !g_visit_log)
		return;
	rt_hook_mcb_visit = mcb_visit;
	rt_hook_mcb_visit_next = mcb_visit_next;
	if (g_visit_log)
		atexit(visit_log_atexit);
	fprintf(stderr, "[ps2] the zone-change visitor: first dword 0 %s%s\n",
		!g_visit_fix ?
			"left as the game has it" :
		g_visit_fix > 1 ?
			"visited as Mcb's ret 4, and the walk past a freed block kept (FFXI_MCB_VISIT=2)" :
			"visited as Mcb's ret 4 (FFXI_MCB_VISIT=1)",
		g_visit_log ? ", census logged (FFXI_VISIT_LOG=1)" : "");
}
#else
static void visit_log_poll(void)
{
}

static void setup_mcb_visit(void)
{
	const char *v = getenv("FFXI_MCB_VISIT");
	const char *l = getenv("FFXI_VISIT_LOG");

	if ((v && v[0] == '1') || (l && l[0] == '1'))
		fprintf(stderr,
			"[ps2] build %s has no mcb_visit hook: FFXI_MCB_VISIT and FFXI_VISIT_LOG do nothing\n",
			FFXI_BUILD);
}
#endif

/*
 * FFXI_WII_FAULTMAP=1: names the pager's regions for its fault counts. The
 * game sets the five heaps' spans when it builds them, so they are read
 * again every 2 s. The host heap's reservations are looked up by granule.
 */
#if defined(FFXI_HEAP_RANGES) && defined(FFXI_IMAGE_TEXT) &&      \
	defined(FFXI_IMAGE_RDATA) && defined(FFXI_IMAGE_DATA1) && \
	defined(FFXI_IMAGE_END)
static uint8_t faultmap_kind(uint32_t ea)
{
	return gwin_kind(ea);
}

static void faultmap_frame(void)
{
	static int on = -1;
	static uint64_t last;
	struct XiMmuRegion r[XI_REG_MAX_RANGES];
	uint64_t now = rt_monotonic_ns() / 1000000ull;
	uint32_t n = 0;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_FAULTMAP");

		on = e && e[0] == '1';
	}
	if (!on || now - last < 2000)
		return;
	last = now;
	for (uint32_t k = 0; k < 5; ++k) {
		uint32_t b = rd32(FFXI_HEAP_RANGES + 8u * k);
		uint32_t e = rd32(FFXI_HEAP_RANGES + 8u * k + 4u);

		if (b && e > b)
			r[n++] = (struct XiMmuRegion){ b, e,
						       XI_REG_HEAP_DATA + k };
	}
	r[n++] = (struct XiMmuRegion){ FFXI_IMAGE_TEXT, FFXI_IMAGE_RDATA,
				       XI_REG_TEXT };
	r[n++] = (struct XiMmuRegion){ FFXI_IMAGE_RDATA, FFXI_IMAGE_DATA1,
				       XI_REG_DATA };
	r[n++] = (struct XiMmuRegion){ FFXI_IMAGE_DATA1, FFXI_IMAGE_END,
				       XI_REG_POL1 };
	xi_mmu_regions_set(r, n, faultmap_kind);
}
#else
static void faultmap_frame(void)
{
}
#endif

/* The PS2 client's engine behaviours (ps2eng.h decides, ps2eng.inc hooks). */
#include "ps2eng.inc"
/* The PS2's object cap on its own variable: FFXI_DISPOBJ. */
#include "dispobj.inc"
/* The characters' ground shadow walked natively: FFXI_GX_SHADOWRX. */
#include "gxshadow.inc"

static void setup_ps2_heap(void)
{
	int capped = 0;
#if defined(FFXI_HOOK_DATA_HEAP)
	const char *e = getenv("FFXI_POOL_DATA_MB");
	/*
	 * The PS2's own 19.44 MB hangs this client in Bastok Markets. 24 MB
	 * passes with 0.8 MB free; 28 MB leaves the Markets twice their
	 * largest load (2.4 MB) on top.
	 */
	double mb = e && *e ? atof(e) : xi_ps2_limits() ? 28.0 : 0.0;

	if (mb > 0) {
		mb = mb < 4 ? 4 : mb > 256 ? 256 : mb;
		g_data_heap = ((uint32_t)(mb * 1048576.0) + 0x8000u) & ~0xFFFFu;
		rt_hook_data_heap = data_heap;
		capped = 1;
	}
#else
	if (getenv("FFXI_POOL_DATA_MB"))
		fprintf(stderr,
			"[ps2] build %s has no data_heap hook: FFXI_POOL_DATA_MB does nothing\n",
			FFXI_BUILD);
#endif
	setup_heap_free();
	setup_mcb_visit();
#ifdef HAVE_HEAP_LOG
	{
		const char *l = getenv("FFXI_HEAP_LOG");
		double s = l && *l ? atof(l) : 0.0;

		if (s > 0)
			g_heap_log_ms = (uint32_t)(s * 1000.0);
		/*
		 * The signs of a Data heap too small are logged as they
		 * happen whenever its size is not the game's.
		 */
		if (s > 0 || capped) {
			rt_hook_heap_alloc = heap_alloc;
			rt_hook_heap_error = heap_error;
			rt_hook_evict_none = evict_none;
		}
	}
#endif
	(void)capped;
	setup_chars_cap();
	setup_ps2_engine();
	dispobj_setup();
	gxshadow_setup();
}
