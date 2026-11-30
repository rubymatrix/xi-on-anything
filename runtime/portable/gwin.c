/* The guest window: pages and heap. See gwin.h. */
#include <stdlib.h>
#include <string.h>

#include "gwin.h"
#include "plat.h"
#include "runtime.h"

unsigned char *rt_guest_base;

#define GRANULE 0x10000u
#ifdef FFXI_WII
/* The Wii's window is 512 MB, so its tables cover only that. */
#define GRANULES ((uint32_t)(WINDOW / GRANULE))
#else
#define GRANULES 0x10000u /* 4 GB / 64 KB */
#endif
#define PAGE 0x1000u
#define LOW_RESERVED 0x00100000u /* never handed out: null pointer region */
#define HIGH_RESERVED \
	0xFFF00000u /* never handed out: the thunk range and the top */
/* The window's size. iOS: the 2 GB of a 32-bit process (all the game asks for: GetSystemInfo says
 * 0x7FFEFFFF, k32_misc.c), as an app may reserve without the Extended Virtual Addressing entitlement;
 * nothing is handed out above it. The thunks above (thunk.h) are call targets, never memory.
 * FFXI_GUEST_2GB: the same window elsewhere (the Switch, where every committed page is physical memory). */
#if defined(FFXI_WII)
/* The Wii: the MMU's addresses 0 to 512 MB (mmu_wii.h). Guest addresses are
 * host addresses there, and FFXiMain sits at its own base, 0x10000000.
 */
#define WINDOW 0x20000000ull
#elif defined(FFXI_IOS) || defined(FFXI_GUEST_2GB)
#define WINDOW 0x80000000ull
#else
#define WINDOW 0x100000000ull
#endif
#ifdef FFXI_WII
/* Whether a range ending at end (exclusive) reaches past the tables. */
static inline int past_tables(uint64_t end)
{
	return end > (uint64_t)GRANULES * GRANULE;
}
#endif

static uint32_t
	g_res[GRANULES]; /* granules in the reservation starting here, else 0 */
static uint8_t g_used[GRANULES]; /* granule belongs to a reservation */
static uint8_t g_committed[GRANULES * (GRANULE / PAGE) / 8];
static volatile uint32_t g_lock;
static uint32_t g_hint = LOW_RESERVED / GRANULE;
static uint32_t g_pages, g_pages_peak,
	g_top; /* committed pages now and at most; end of the highest reservation */

static void lock(void)
{
	while (plat_atomic_cas32(&g_lock, 0, 1) != 0)
		plat_yield();
}

static void unlock(void)
{
	plat_atomic_cas32(&g_lock, 1, 0);
}

int gwin_init(void)
{
#if defined(RT_GUEST_WINDOW)
	/* the window plus a guard page: an unaligned access at its last byte reaches past it */
	rt_guest_base = (unsigned char *)plat_reserve(WINDOW + PAGE);
	if (!rt_guest_base)
		return 0;
	for (uint32_t g = 0; g < LOW_RESERVED / GRANULE; ++g)
		g_used[g] = 1;
#elif defined(FFXI_WII)
	if (!plat_window((uint32_t)WINDOW))
		return 0;
	for (uint32_t g = 0; g < LOW_RESERVED / GRANULE; ++g)
		g_used[g] = 1;
#else
	/* Flat (the browser): guest addresses are host addresses, and the host's own memory is everything
     * below PLAT_HOST_TOP. The guest gets what is above it, first fit from the bottom, so the memory
     * (which only grows) tracks the guest's working set. */
	for (uint32_t g = 0; g < PLAT_HOST_TOP / GRANULE; ++g)
		g_used[g] = 1;
	g_hint = PLAT_HOST_TOP / GRANULE;
#endif
	for (uint32_t g = (uint32_t)(WINDOW < HIGH_RESERVED ? WINDOW :
							      HIGH_RESERVED) /
			  GRANULE;
	     g < GRANULES; ++g)
		g_used[g] = 1;
	return 1;
}

static uint32_t granules_for(uint32_t size)
{
	return (uint32_t)(((uint64_t)size + GRANULE - 1) / GRANULE);
}

uint32_t gwin_reserve(uint32_t addr, uint32_t size)
{
	uint32_t n = granules_for(size);
	if (!n)
		return 0;
	lock();
	uint32_t start = 0;
	if (addr) {
		start = addr / GRANULE;
		for (uint32_t g = start; g < start + n; ++g)
			if (g >= GRANULES || g_used[g]) {
				unlock();
				return 0;
			}
	} else {
		/* first fit from the hint, then from the bottom */
		for (int pass = 0; pass < 2 && !start; ++pass) {
			uint32_t run = 0;
			for (uint32_t g = pass ? LOW_RESERVED / GRANULE :
						 g_hint;
			     g < GRANULES; ++g) {
				run = g_used[g] ? 0 : run + 1;
				if (run == n) {
					start = g + 1 - n;
					break;
				}
			}
		}
		if (!start) {
			unlock();
			return 0;
		}
#if defined(RT_GUEST_WINDOW)
		g_hint = start + n;
#endif
	}
	for (uint32_t g = start; g < start + n; ++g)
		g_used[g] = 1;
	g_res[start] = n;
	if ((start + n) * GRANULE > g_top)
		g_top = (start + n) * GRANULE;
	unlock();
	return start * GRANULE;
}

int gwin_commit(uint32_t addr, uint32_t size)
{
#ifdef FFXI_WII
	if (past_tables((uint64_t)addr + size))
		return 0;
#endif
	uint32_t lo = addr & ~(PAGE - 1),
		 hi = (uint32_t)(((uint64_t)addr + size + PAGE - 1) &
				 ~(uint64_t)(PAGE - 1));
	if (!plat_commit(GUEST_PTR(lo), (size_t)hi - lo))
		return 0;
	lock();
	for (uint32_t p = lo / PAGE; p < hi / PAGE; ++p)
		if (!(g_committed[p >> 3] & (1u << (p & 7))))
			g_committed[p >> 3] |= (uint8_t)(1u << (p & 7)),
				++g_pages;
	if (g_pages > g_pages_peak)
		g_pages_peak = g_pages;
	unlock();
	return 1;
}

void gwin_decommit(uint32_t addr, uint32_t size)
{
#ifdef FFXI_WII
	if (past_tables((uint64_t)addr + 1u))
		return;
	if (past_tables((uint64_t)addr + size))
		size = (uint32_t)((uint64_t)GRANULES * GRANULE - addr);
#endif
	uint32_t lo = addr & ~(PAGE - 1),
		 hi = (uint32_t)(((uint64_t)addr + size + PAGE - 1) &
				 ~(uint64_t)(PAGE - 1));
	plat_decommit(GUEST_PTR(lo), (size_t)hi - lo);
	lock();
	for (uint32_t p = lo / PAGE; p < hi / PAGE; ++p)
		if (g_committed[p >> 3] & (1u << (p & 7)))
			g_committed[p >> 3] &= (uint8_t)~(1u << (p & 7)),
				--g_pages;
	unlock();
}

void gwin_release(uint32_t addr)
{
#ifdef FFXI_WII
	if (past_tables((uint64_t)addr + 1u))
		return;
#endif
	uint32_t start = addr / GRANULE, n = g_res[start];
	if (!n)
		return;
	gwin_decommit(start * GRANULE, n * GRANULE);
	lock();
	for (uint32_t g = start; g < start + n; ++g)
		g_used[g] = 0;
	g_res[start] = 0;
	if (start < g_hint)
		g_hint = start;
	unlock();
}

uint32_t gwin_alloc(uint32_t size)
{
	uint32_t a = gwin_reserve(0, size);
	if (a && !gwin_commit(a, size)) {
		gwin_release(a);
		return 0;
	}
	return a;
}

void gwin_stats(GwinStats *s)
{
	lock();
	s->committed = (uint64_t)g_pages * PAGE;
	s->committed_peak = (uint64_t)g_pages_peak * PAGE;
	s->top = g_top;
	unlock();
}

int gwin_is_committed(uint32_t addr)
{
#ifdef FFXI_WII
	if (past_tables((uint64_t)addr + 1u))
		return 0;
#endif
	uint32_t p = addr / PAGE;
	return (g_committed[p >> 3] >> (p & 7)) & 1;
}

/* --- heap -------------------------------------------------------------------------------------
 *
 * Each block has an 8-byte header just below it: the requested size, and a tag with the size
 * class (CLASS_LARGE for blocks that own their own reservation). Small blocks are carved from
 * 256 KB runs per class and recycled through a per-class free list threaded through the blocks.
 * Blocks are 8-byte aligned, as the Win32 heap guarantees on x86. */
#define TAG 0x48500000u
#define CLASS_LARGE 0xFFFFu
#define RUN 0x40000u

static const uint32_t CLASS_SIZE[] = {
	16,   32,   48,	  64,	80,   96,   112,   128,	  144,	 160,
	176,  192,  208,  224,	240,  256,  384,   512,	  768,	 1024,
	1536, 2048, 3072, 4096, 6144, 8192, 12288, 16384, 24576, 32768,
};
#define CLASSES (sizeof CLASS_SIZE / sizeof CLASS_SIZE[0])

static uint32_t g_free[CLASSES], g_bump[CLASSES], g_bump_end[CLASSES];

/*
 * The heap's lock. It is off until a host thread allocates beside the
 * game's (gheap_threaded): the d3d8 worker makes textures while the game's
 * thread runs. Two threads on one free list can hand out the same block
 * twice, and the game then reads our data as its own pointers.
 * It waits rather than spins, because the worker runs at a lower priority
 * than the game's threads.
 */
static uint32_t g_hlock; /* 0 free, 1 held, 2 held with waiters */
static int g_heap_mt;

void gheap_threaded(void)
{
	g_heap_mt = 1;
}

static void hlock(void)
{
	if (!g_heap_mt)
		return;
	uint32_t c = plat_atomic_cas32(&g_hlock, 0, 1);

	while (c != 0) {
		if (c == 2 || plat_atomic_cas32(&g_hlock, 1, 2) != 0)
			plat_wait32(&g_hlock, 2);
		c = plat_atomic_cas32(&g_hlock, 0, 2);
	}
}

static void hunlock(void)
{
	if (!g_heap_mt)
		return;
	if (plat_atomic_add32(&g_hlock, (uint32_t)-1) != 1) {
		plat_atomic_cas32(&g_hlock, 1, 0);
		plat_wake_all32(&g_hlock);
	}
}

static unsigned class_for(uint32_t total)
{
	for (unsigned c = 0; c < CLASSES; ++c)
		if (total <= CLASS_SIZE[c])
			return c;
	return CLASS_LARGE;
}

uint32_t gheap_alloc(uint32_t size, int zero)
{
	uint64_t total = (uint64_t)size + 8;
	if (total > 0xFFF00000u)
		return 0;
	unsigned c = class_for((uint32_t)total);
	uint32_t h;
	if (c == CLASS_LARGE) {
		h = gwin_alloc((uint32_t)total);
		if (!h)
			return 0;
		wr32(h, size);
		wr32(h + 4, TAG | c);
	} else {
		hlock();
		if (g_free[c]) {
			h = g_free[c];
			g_free[c] = rd32(h + 8);
			/*
			 * A recycled block is cleared like new memory. The
			 * game sends some heap blocks it never fills (the 4
			 * bytes after the version in the lobby login), and
			 * what our own code left in them would go out too.
			 */
			zero = 1;
		} else {
			if (g_bump[c] + CLASS_SIZE[c] > g_bump_end[c]) {
				uint32_t run = gwin_alloc(RUN);

				if (!run) {
					hunlock();
					return 0;
				}
				g_bump[c] = run;
				g_bump_end[c] = run + RUN;
			}
			h = g_bump[c];
			g_bump[c] += CLASS_SIZE[c];
		}
		/* The header too: freeing this block reads it. */
		wr32(h, size);
		wr32(h + 4, TAG | c);
		hunlock();
	}
	if (zero)
		memset(GUEST_PTR(h + 8), 0, size);
	return h + 8;
}

static int live(uint32_t p)
{
	return p >= 8 && gwin_is_committed(p - 8) &&
	       (rd32(p - 4) & 0xFFFF0000u) == TAG;
}

void gheap_free(uint32_t p)
{
	if (!p || !live(p))
		return;
	uint32_t h = p - 8;

	hlock();
	if ((rd32(h + 4) & 0xFFFF0000u) != TAG) {
		hunlock(); /* the other thread freed it first */
		return;
	}
	unsigned c = rd32(h + 4) & 0xFFFFu;
	wr32(h + 4, 0); /* no longer live: a double free is ignored */
	if (c != CLASS_LARGE) {
		wr32(h + 8, g_free[c]);
		g_free[c] = h;
	}
	hunlock();
	if (c == CLASS_LARGE)
		gwin_release(h);
}

uint32_t gheap_size(uint32_t p)
{
	return live(p) ? rd32(p - 8) : ~0u;
}

uint32_t gheap_realloc(uint32_t p, uint32_t size, int zero, int in_place_only)
{
	if (!p)
		return in_place_only ? 0 : gheap_alloc(size, zero);
	if (!live(p))
		return 0;
	uint32_t old = rd32(p - 8);
	unsigned c = rd32(p - 4) & 0xFFFFu;
	uint64_t capacity =
		c == CLASS_LARGE ?
#ifdef FFXI_WII
			(past_tables((uint64_t)p - 7u) ?
				 0 :
				 (uint64_t)g_res[(p - 8) / GRANULE] * GRANULE) :
#else
			(uint64_t)g_res[(p - 8) / GRANULE] * GRANULE :
#endif
			CLASS_SIZE[c];
	if ((uint64_t)size + 8 <= capacity) {
		if (c == CLASS_LARGE &&
		    !gwin_commit(
			    p - 8,
			    size + 8)) /* the reservation's tail may not be committed yet */
			return 0;
		if (zero && size > old)
			memset(GUEST_PTR(p + old), 0, size - old);
		wr32(p - 8, size);
		return p;
	}
	if (in_place_only)
		return 0;
	uint32_t q = gheap_alloc(size, zero);
	if (!q)
		return 0;
	memcpy(GUEST_PTR(q), GUEST_PTR(p), old < size ? old : size);
	gheap_free(p);
	return q;
}

uint32_t gheap_strdup(const char *s)
{
	uint32_t n = (uint32_t)strlen(s) + 1;
	uint32_t p = gheap_alloc(n, 0);
	if (p)
		memcpy(GUEST_PTR(p), s, n);
	return p;
}
