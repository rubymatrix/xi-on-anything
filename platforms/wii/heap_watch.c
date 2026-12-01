/*
 * The host heap, watched for the heartbeat in main_wii.c. It counts failed
 * allocations and logs the first few with their size and caller. The linker
 * wraps malloc, calloc, realloc, memalign and aligned_alloc (build_wii.py's
 * link_dol). It also reports the room left: the arenas libogc's sbrk has not
 * claimed yet. A program that runs out goes wrong quietly wherever a caller
 * does not check, so this makes it visible.
 *
 * The counters are written from any thread and read by the watchdog without
 * a lock, so they use atomic builtins.
 */
#include "heap_watch.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gccore.h>
#include <ogc/machine/processor.h>

static uint32_t g_failed;
static size_t g_failed_bytes, g_largest_failed;
static void *g_last_failed_from;
static uint32_t g_last_failed_size;

/*
 * The large allocations still held (BIG bytes or more) and their callers,
 * to show where the heap went when it runs out. A hash table by address,
 * changed with interrupts off: the allocator runs on every thread, and the
 * watchdog reads the table without waiting on a lock.
 */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#define BIG (16u << 10)
#define SLOTS 4096u
struct Big {
	void *p; /* 0: empty; (void*)1: deleted */
	uint32_t size;
	void *from[2];
};
static struct Big g_big[SLOTS];
static uint32_t g_big_live, g_big_bytes, g_big_dropped;

static uint32_t slot_of(const void *p)
{
	return (uint32_t)(((uintptr_t)p >> 5) * 2654435761u) & (SLOTS - 1);
}

static void big_add(void *p, size_t n, void *f0, void *f1)
{
	if (!p || n < BIG)
		return;
	u32 level;

	_CPU_ISR_Disable(level);
	uint32_t i = slot_of(p), k;

	for (k = 0; k < SLOTS; ++k, i = (i + 1) & (SLOTS - 1))
		if ((uintptr_t)g_big[i].p <= 1) {
			g_big[i].p = p;
			g_big[i].size = (uint32_t)n;
			g_big[i].from[0] = f0;
			g_big[i].from[1] = f1;
			++g_big_live;
			g_big_bytes += (uint32_t)n;
			break;
		}
	if (k == SLOTS)
		++g_big_dropped;
	_CPU_ISR_Restore(level);
}

static void big_remove(void *p)
{
	if (!p || !g_big_live)
		return;
	u32 level;

	_CPU_ISR_Disable(level);
	uint32_t i = slot_of(p);

	for (uint32_t k = 0; k < SLOTS && g_big[i].p;
	     ++k, i = (i + 1) & (SLOTS - 1))
		if (g_big[i].p == p) {
			--g_big_live;
			g_big_bytes -= g_big[i].size;
			g_big[i].p = (void *)1;
			break;
		}
	_CPU_ISR_Restore(level);
}

/*
 * The caller's caller. PowerPC keeps the back chain, and a function that
 * calls malloc has saved its LR.
 */
#define FROM1 __builtin_extract_return_addr(__builtin_return_address(1))

/*
 * MEM2's low-water mark of unclaimed bytes, checked after each allocation.
 * It shows how far FFXI_WII_HOST_MB could be lowered. Zone-ins are the low
 * points, and they fall between two heartbeats.
 */
static uint32_t g_low2 = 0xFFFFFFFFu;

static inline void low_note(void)
{
	uint32_t u = (uint32_t)((uintptr_t)SYS_GetArena2Hi() -
				(uintptr_t)SYS_GetArena2Lo());

	/* Two racing threads leave one of their two lows. Either was seen. */
	if (u < __atomic_load_n(&g_low2, __ATOMIC_RELAXED))
		__atomic_store_n(&g_low2, u, __ATOMIC_RELAXED);
}

static void note_failure(const char *what, size_t n, void *caller)
{
	uint32_t k = __atomic_add_fetch(&g_failed, 1u, __ATOMIC_RELAXED);

	__atomic_fetch_add(&g_failed_bytes, n, __ATOMIC_RELAXED);
	if (n > __atomic_load_n(&g_largest_failed, __ATOMIC_RELAXED))
		__atomic_store_n(&g_largest_failed, n, __ATOMIC_RELAXED);
	__atomic_store_n(&g_last_failed_from, caller, __ATOMIC_RELAXED);
	__atomic_store_n(&g_last_failed_size, (uint32_t)n, __ATOMIC_RELAXED);
	if (k <= 8 || !(k & (k - 1)))
		SYS_Report(
			"[heap] %s(%u) failed (from %p; %u failures so far)\n",
			what, (unsigned int)n, caller, (unsigned int)k);
}

void *__wrap_malloc(size_t n)
{
	void *p = __real_malloc(n);

	if (!p && n)
		note_failure("malloc", n, __builtin_return_address(0));
	low_note();
	big_add(p, n, __builtin_return_address(0), FROM1);
	return p;
}
void *__wrap_calloc(size_t n, size_t m)
{
	void *p = __real_calloc(n, m);

	if (!p && n && m)
		note_failure("calloc", n * m, __builtin_return_address(0));
	low_note();
	big_add(p, n * m, __builtin_return_address(0), FROM1);
	return p;
}
void *__wrap_realloc(void *q, size_t n)
{
	void *p = __real_realloc(q, n);

	if (!p && n)
		note_failure("realloc", n, __builtin_return_address(0));
	low_note();
	if (p || !n) {
		big_remove(q);
		big_add(p, n, __builtin_return_address(0), FROM1);
	}
	return p;
}
void *__wrap_memalign(size_t a, size_t n)
{
	void *p = __real_memalign(a, n);

	if (!p && n)
		note_failure("memalign", n, __builtin_return_address(0));
	low_note();
	big_add(p, n, __builtin_return_address(0), FROM1);
	return p;
}
/* newlib's aligned_alloc calls _memalign_r directly, not memalign. */
void *__wrap_aligned_alloc(size_t a, size_t n)
{
	void *p = __real_aligned_alloc(a, n);

	if (!p && n)
		note_failure("aligned_alloc", n, __builtin_return_address(0));
	low_note();
	big_add(p, n, __builtin_return_address(0), FROM1);
	return p;
}
void __wrap_free(void *p)
{
	big_remove(p);
	__real_free(p);
}

void *xi_mem1_take(uint32_t bytes, uint32_t keep)
{
	bytes = (bytes + 31u) & ~31u;
	/* sbrk moves the arena's bounds with interrupts off too. */
	const uint32_t level = IRQ_Disable();
	const uintptr_t lo = (uintptr_t)SYS_GetArena1Lo(),
			hi = (uintptr_t)SYS_GetArena1Hi() & ~(uintptr_t)31u;
	void *p = NULL;

	if (hi > lo && hi - lo >= (uintptr_t)bytes + keep) {
		p = (void *)(hi - bytes);
		SYS_SetArena1Hi(p);
	}
	IRQ_Restore(level);
	if (p)
		memset(p, 0, bytes);
	return p;
}

void xi_heap_room(struct XiHeapRoom *r)
{
	/*
	 * No mallinfo: it takes the heap's lock, and the watchdog must never
	 * wait on a lock a stalled game may hold.
	 */
	r->unclaimed1 = (uint32_t)((uintptr_t)SYS_GetArena1Hi() -
				   (uintptr_t)SYS_GetArena1Lo());
	r->unclaimed2 = (uint32_t)((uintptr_t)SYS_GetArena2Hi() -
				   (uintptr_t)SYS_GetArena2Lo());
	r->heap = 0;
	r->heap_free = 0;
	r->failed = __atomic_load_n(&g_failed, __ATOMIC_RELAXED);
	r->largest_failed =
		(uint32_t)__atomic_load_n(&g_largest_failed, __ATOMIC_RELAXED);
	r->last_failed_size =
		__atomic_load_n(&g_last_failed_size, __ATOMIC_RELAXED);
	r->last_failed_from = (uint32_t)(uintptr_t)__atomic_load_n(
		&g_last_failed_from, __ATOMIC_RELAXED);
	r->big_live = g_big_live;
	r->big_bytes = g_big_bytes;
	uint32_t low2 = __atomic_load_n(&g_low2, __ATOMIC_RELAXED);

	r->low2 = low2 == 0xFFFFFFFFu ? r->unclaimed2 : low2;
	r->big_dropped = g_big_dropped;
}

/*
 * Each entry reads "<KB> KB in <n> from <caller>/<its caller>". Resolve the
 * addresses with powerpc-eabi-addr2line -f against the program's ELF.
 */
int xi_heap_top(char *out, int cap, int count)
{
	enum { TOP = 64 }; /* FFXI_HEAP_TOP's limit */
	/* Only the watchdog calls this: static, off its stack. */
	static struct {
		void *f[2];
		uint32_t bytes, n;
	} top[256];
	int kinds = 0;
	u32 level;

	_CPU_ISR_Disable(level);
	for (uint32_t i = 0; i < SLOTS; ++i) {
		if ((uintptr_t)g_big[i].p <= 1)
			continue;
		int k;

		for (k = 0; k < kinds; ++k)
			if (top[k].f[0] == g_big[i].from[0] &&
			    top[k].f[1] == g_big[i].from[1])
				break;
		if (k == kinds) {
			if (kinds == (int)ARRAY_SIZE(top))
				continue;
			top[k].f[0] = g_big[i].from[0];
			top[k].f[1] = g_big[i].from[1];
			top[k].bytes = 0;
			top[k].n = 0;
			++kinds;
		}
		top[k].bytes += g_big[i].size;
		++top[k].n;
	}
	_CPU_ISR_Restore(level);
	int len = 0;

	out[0] = 0;
	if (count > TOP)
		count = TOP;
	for (int c = 0; c < count; ++c) {
		int best = -1;

		for (int k = 0; k < kinds; ++k)
			if (top[k].n &&
			    (best < 0 || top[k].bytes > top[best].bytes))
				best = k;
		if (best < 0)
			break;
		int w = snprintf(out + len, (size_t)(cap - len),
				 "%s%u KB in %u from %08x/%08x", c ? ", " : "",
				 (unsigned int)(top[best].bytes >> 10),
				 (unsigned int)top[best].n,
				 (unsigned int)(uintptr_t)top[best].f[0],
				 (unsigned int)(uintptr_t)top[best].f[1]);
		if (w < 0 || len + w >= cap)
			break;
		len += w;
		top[best].n = 0;
	}
	return len;
}

/*
 * Thread stack depths, to size FFXI_WII_STACK_KB. Each stack is painted at
 * the thread's start below where it stands, and the deepest touch is found
 * by scanning up from the painted floor. A finished thread's depth is kept
 * in the deepest. Game threads (those with a start function) are kept apart
 * from the host thread, with the function and guest start of the deepest,
 * for the heartbeat's "[stack]" line.
 */
#define STACK_PAINT 0xa5c3a5c3u
#define STACKS 64
static struct {
	uintptr_t lo, top;
	uint32_t size, fn, tag;
} g_stack[STACKS];
static uint32_t g_stack_deepest, g_stack_deepest_of, g_stacks_seen;
/* game_records: bumped per new deepest */
static uint32_t g_game_deepest, g_game_of, g_game_fn, g_game_tag,
	g_game_records;
/* the first game thread seen past 3/4 of its stack */
static uint32_t g_warn_depth, g_warn_of, g_warn_fn, g_warn_tag;

static uint32_t depth_of(uintptr_t lo, uintptr_t top)
{
	const uint32_t *w = (const uint32_t *)lo;

	while ((uintptr_t)w < top && *w == STACK_PAINT)
		++w;
	return (uint32_t)(top - (uintptr_t)w);
}

/* Records a depth seen. Interrupts must be off. */
static void depth_note(int k, uint32_t d)
{
	if (d > g_stack_deepest) {
		g_stack_deepest = d;
		g_stack_deepest_of = g_stack[k].size;
	}
	if (g_stack[k].fn && d > g_game_deepest) {
		g_game_deepest = d;
		g_game_of = g_stack[k].size;
		g_game_fn = g_stack[k].fn;
		g_game_tag = g_stack[k].tag;
		++g_game_records;
	}
	if (g_stack[k].fn && !g_warn_depth &&
	    (uint64_t)d * 4u > (uint64_t)g_stack[k].size * 3u) {
		g_warn_depth = d;
		g_warn_of = g_stack[k].size;
		g_warn_fn = g_stack[k].fn;
		g_warn_tag = g_stack[k].tag;
	}
}

int xi_stack_paint(void *base, uint32_t size, uint32_t fn)
{
	/*
	 * FFXI_WII_STACK_PAINT=0 turns this off. The paint writes the stack's
	 * unused part at each thread's start, about 28 KB for a 32 KB stack.
	 */
	static int paint = -1;

	if (paint < 0) {
		const char *e = getenv("FFXI_WII_STACK_PAINT");

		paint = !(e && e[0] == '0');
	}
	if (!paint)
		return -1;
	uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
	/*
	 * The thread's start is a few hundred bytes under its top. With the
	 * base known, paint from just above it. Otherwise estimate the base
	 * from sp, and leave an eighth of the stack (2 to 32 KB) unpainted:
	 * libogc's KThread may lie beside the stack's floor.
	 */
	uintptr_t top = (sp + 1024) & ~(uintptr_t)31;
	uintptr_t lo;

	if (base)
		lo = ((uintptr_t)base + 64) & ~(uintptr_t)31;
	else {
		uint32_t floor = size >> 3;

		if (floor < (2u << 10))
			floor = 2u << 10;
		else if (floor > (32u << 10))
			floor = 32u << 10;
		lo = (sp - size + floor) & ~(uintptr_t)31;
	}
	if (base && top > (uintptr_t)base + size)
		top = (uintptr_t)base + size;
	uintptr_t end = (sp - 512) & ~(uintptr_t)31;

	if (size < (8u << 10) || lo >= end)
		return -1;
	/*
	 * No memset: its frame would land in the painted range. Atomic stores
	 * keep GCC from turning the loop into a memset call.
	 */
	for (uint32_t *w = (uint32_t *)lo; (uintptr_t)w < end; ++w)
		__atomic_store_n(w, STACK_PAINT, __ATOMIC_RELAXED);
	u32 level;

	_CPU_ISR_Disable(level);
	int k = -1;

	for (int i = 0; i < STACKS; ++i)
		if (!g_stack[i].top) {
			g_stack[i].lo = lo;
			g_stack[i].top = top;
			g_stack[i].size = size;
			g_stack[i].fn = fn;
			g_stack[i].tag = 0;
			k = i;
			break;
		}
	++g_stacks_seen;
	_CPU_ISR_Restore(level);
	return k;
}

void xi_stack_tag(uint32_t tag)
{
	uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
	u32 level;

	_CPU_ISR_Disable(level);
	for (int i = 0; i < STACKS; ++i)
		if (g_stack[i].top && sp >= g_stack[i].lo &&
		    sp < g_stack[i].top) {
			g_stack[i].tag = tag;
			break;
		}
	_CPU_ISR_Restore(level);
}

void xi_stack_done(int k)
{
	if (k < 0 || k >= STACKS || !g_stack[k].top)
		return;
	uint32_t d = depth_of(g_stack[k].lo, g_stack[k].top);
	u32 level;

	_CPU_ISR_Disable(level);
	depth_note(k, d);
	g_stack[k].top = 0;
	_CPU_ISR_Restore(level);
}

void xi_stack_stats(struct XiStackStats *out)
{
	uint32_t live = 0;

	for (int i = 0; i < STACKS; ++i) {
		uintptr_t lo = g_stack[i].lo;
		uintptr_t top = g_stack[i].top;

		if (!top)
			continue;
		++live;
		/* Scanning a running thread's stack only reads it. */
		uint32_t d = depth_of(lo, top);
		u32 level;

		_CPU_ISR_Disable(level);
		/* The slot may have been reused meanwhile. */
		if (g_stack[i].top == top)
			depth_note(i, d);
		_CPU_ISR_Restore(level);
	}
	out->live = live;
	out->seen = g_stacks_seen;
	out->deepest = g_stack_deepest;
	out->deepest_of = g_stack_deepest_of;
	out->game_deepest = g_game_deepest;
	out->game_of = g_game_of;
	out->game_fn = g_game_fn;
	out->game_tag = g_game_tag;
	out->game_records = g_game_records;
	out->warn_depth = g_warn_depth;
	out->warn_of = g_warn_of;
	out->warn_fn = g_warn_fn;
	out->warn_tag = g_warn_tag;
}
