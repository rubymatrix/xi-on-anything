/*
 * The platform layer on POSIX hosts (R3.1): arm64 macOS first, Linux too. See
 * plat.h.
 *
 * macOS and Linux. Waiting on an address uses os_sync_wait_on_address on macOS
 * 14.4+ (the supported form of libc++'s __ulock calls) and futex on Linux. The
 * address space is one PROT_NONE reservation. Commit is mprotect. Decommit maps
 * fresh zero pages over the range, since Win32 decommit then commit gives
 * zeroed memory.
 *
 * The browser (Emscripten, wasm32). There is no address space to reserve. Guest
 * addresses are linear-memory addresses (guest.h without RT_GUEST_WINDOW;
 * gwin.c keeps the host's region below the images). Commit grows memory to
 * cover the range, and decommit zeroes it (wasm memory never shrinks). Waiting
 * uses Emscripten's futex (Atomics.wait).
 *
 * Nintendo Switch (libnx, newlib). No mmap and no overcommit. See the two
 * window modes below. Waiting uses the kernel's address arbiter
 * (svcWaitForAddress / svcSignalToAddress).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(__SWITCH__)
#ifndef FFXI_WII
#include <sys/mman.h>
#endif
#endif
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <os/os_sync_wait_on_address.h>
#include <sys/sysctl.h>
#elif defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#include <emscripten/heap.h>
#include <emscripten/threading.h>
#include "httpfs_web.h"
#elif defined(__SWITCH__)
#include <switch.h>
#elif defined(FFXI_WII)
#include <gccore.h>
#include <malloc.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/machine/processor.h>
#include <tuxedo/thread.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/ppc/spr.h>
#include "app_wii.h"
#include "dat_direct.h"
#include "mmu_wii.h"
#include "ticks_ns.h"
#include "tls_wii.h"
#include "wii_wide.h"
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#endif

#include "plat.h"
#include "runtime.h"

const char plat_path_sep = '/';

/* The browser: the game install and host64's files are the local server's (httpfs_web.c), read only;
 * everything else (the data folder) is Emscripten's file system. */
#if defined(__EMSCRIPTEN__)
#define HTTP(path) httpfs_owns(path)
#else
#define HTTP(path) 0
typedef struct HttpFile HttpFile;
typedef struct HttpDir HttpDir;
#endif

#if defined(__EMSCRIPTEN__)
void *plat_reserve(size_t size)
{
	(void)size;
	return NULL; /* gwin.c's flat mode never reserves */
}

int plat_commit(void *p, size_t size)
{
	size_t end = (size_t)(uintptr_t)p + size;
	return end <= emscripten_get_heap_size() || emscripten_resize_heap(end);
}

void plat_decommit(void *p, size_t size)
{
	memset(p, 0, size);
}

/* The host's malloc (sbrk) may not grow into the guest's part of memory: linked with
 * -Wl,--wrap=sbrk, every sbrk comes here first. */
void *__real_sbrk(intptr_t increment);
void *__wrap_sbrk(intptr_t increment)
{
	uintptr_t now = (uintptr_t)__real_sbrk(0);
	if (increment > 0 && now + (uintptr_t)increment > PLAT_HOST_TOP) {
		errno = ENOMEM;
		return (void *)-1;
	}
	return __real_sbrk(increment);
}
#elif defined(__SWITCH__)
/*
 * Two ways to give the guest its window, chosen at start-up.
 *
 * Physical: the process has a system resource for its page tables, which
 * svcMapPhysicalMemory needs (an application whose NPDM asks for one, as
 * hbloader's does). The C heap is capped at FFXI_SWITCH_HEAP_MB (malloc, the
 * host's buffers, the GPU driver's memory). The window is a stretch of the
 * alias region, which libnx leaves alone. Commit maps physical memory there,
 * only for pages not yet mapped, so a partly committed range keeps its
 * contents. Decommit unmaps it, and the next commit gets fresh zeroed pages.
 * The guest has what it commits and no more.
 *
 * Heap: no system resource (an applet, or an emulator running a bare .nro). The
 * heap takes all of memory, as libnx's default does, and the window is a block
 * of it, always backed. Commit does nothing and decommit zeroes the range.
 *
 * We replace libnx's __libnx_initheap to make that choice. hbloader hands over
 * its heap sized to all of memory. We shrink it to the cap here and grow it
 * back at exit, so the next homebrew it starts gets the heap it expects.
 */
#ifndef FFXI_SWITCH_HEAP_MB
#define FFXI_SWITCH_HEAP_MB 1024
#endif
#define SWITCH_HEAP_CAP ((size_t)FFXI_SWITCH_HEAP_MB << 20)

static int g_physical; /* commits are svcMapPhysicalMemory */
static size_t g_heap_given; /* hbloader's heap size, when it was shrunk */
static void *g_window; /* the reservation (physical mode) */
static size_t g_window_size;

extern char *fake_heap_start;
extern char *fake_heap_end;

void __libnx_initheap(void)
{
	uint64_t sysres = 0, total = 0, used = 0;
	svcGetInfo(&sysres, InfoType_SystemResourceSizeTotal,
		   CUR_PROCESS_HANDLE, 0);
	g_physical = sysres != 0;
	void *addr = NULL;
	size_t size = 0;
	if (envHasHeapOverride()) {
		addr = envGetHeapOverrideAddr();
		size = envGetHeapOverrideSize();
		if (g_physical && size > SWITCH_HEAP_CAP &&
		    R_SUCCEEDED(svcSetHeapSize(&addr, SWITCH_HEAP_CAP))) {
			g_heap_given = size;
			size = SWITCH_HEAP_CAP;
		}
	} else {
		svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE,
			   0);
		svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE,
			   0);
		if (total > used + 0x200000)
			size = (size_t)(total - used - 0x200000) &
			       ~(size_t)0x1FFFFF;
		if (g_physical && size > SWITCH_HEAP_CAP)
			size = SWITCH_HEAP_CAP;
		if (!size)
			size = 0x2000000 * 16;
		if (R_FAILED(svcSetHeapSize(&addr, size)))
			diagAbortWithResult(MAKERESULT(
				Module_Libnx, LibnxError_HeapAllocFailed));
	}
	fake_heap_start = (char *)addr;
	fake_heap_end = (char *)addr + size;
}

/* at exit: the guest's physical memory back, then hbloader's heap at the size it handed over */
__attribute__((destructor)) static void switch_memory_exit(void)
{
	if (g_physical && g_window)
		svcUnmapPhysicalMemory(g_window, g_window_size);
	if (g_heap_given) {
		void *addr = NULL;
		svcSetHeapSize(&addr, g_heap_given);
	}
}

int plat_physical_memory(void)
{
	return g_physical;
}

void *plat_reserve(size_t size)
{
	size = (size + 0x1FFFFF) & ~(size_t)0x1FFFFF;
	if (!g_physical) {
		/* the top of the heap, before malloc reaches it (newlib's malloc takes no 2 GB block): the heap's
         * end comes down below it, so sbrk never hands it out */
		uintptr_t end = (uintptr_t)fake_heap_end & ~(uintptr_t)0x1FFFFF;
		uintptr_t brk = (uintptr_t)sbrk(0);
		if (end < size ||
		    end - size <
			    brk + (64u
				   << 20)) /* keep the C heap at least 64 MB more */
			return NULL;
		char *p = (char *)(end - size);
		fake_heap_end = p;
		memset(p, 0, size); /* every commit is zero until written */
		return p;
	}
	static uint64_t
		next; /* the first address of the alias region not handed out yet */
	uint64_t base = 0, len = 0;
	if (R_FAILED(svcGetInfo(&base, InfoType_AliasRegionAddress,
				CUR_PROCESS_HANDLE, 0)) ||
	    R_FAILED(svcGetInfo(&len, InfoType_AliasRegionSize,
				CUR_PROCESS_HANDLE, 0)))
		return NULL;
	void *p = NULL;
	virtmemLock();
	if (!next)
		next = base;
	uint64_t at = (next + 0x1FFFFF) & ~(uint64_t)0x1FFFFF;
	if (at + size <= base + len) {
		virtmemAddReservation(
			(void *)(uintptr_t)at,
			size); /* nothing else libnx finds lands here */
		next = at + size;
		p = (void *)(uintptr_t)at;
		g_window = p;
		g_window_size = size;
	}
	virtmemUnlock();
	return p;
}

int plat_commit(void *p, size_t size)
{
	if (!g_physical)
		return 1;
	Result rc = svcMapPhysicalMemory(p, size);
	if (R_FAILED(rc)) {
		char line[128];
		snprintf(
			line, sizeof line,
			"plat_commit: svcMapPhysicalMemory(%p, 0x%zx) failed: 0x%x\n",
			p, size, rc);
		plat_debug(line);
		return 0;
	}
	return 1;
}

void plat_decommit(void *p, size_t size)
{
	if (g_physical)
		svcUnmapPhysicalMemory(p, size);
	else
		memset(p, 0, size);
}
#elif defined(FFXI_WII)
uint32_t xi_arenas_kb(void) __attribute__((weak));

/*
 * The Wii (libogc, newlib with its pthreads). Guest addresses are the MMU's
 * effective addresses 0 to 512 MB (mmu_wii.h), so a guest address is a host
 * address. Commit and decommit are the MMU's, and pages get zeroed frames on
 * first touch. gwin.c calls plat_window, never plat_reserve.
 */

/*
 * KB of MEM2 to give the guest as frames. The host keeps 11 MB for its heap
 * when the MMU's tables fit in MEM1, else 12. Graphics add the texture budget
 * plus 4 MB, and the profiler or screenshot buffers 1 MB more. At 16:9 the
 * wider view's zone lists are kept too. FFXI_WII_HOST_MB sets the whole keep.
 * FFXI_WII_FRAMES_OLD=1 rounds to whole MB, as older builds did.
 */
static uint32_t frames_kb(const char *swap)
{
	uint32_t free1_kb = (uint32_t)(((uintptr_t)SYS_GetArena1Hi() -
					(uintptr_t)SYS_GetArena1Lo()) >>
				       10);
	uint32_t free2_kb = (uint32_t)(((uintptr_t)SYS_GetArena2Hi() -
					(uintptr_t)SYS_GetArena2Lo()) >>
				       10);
	uint32_t free2 = free2_kb >> 10;
	const char *h = getenv("FFXI_WII_HOST_MB");
	const char *gfx = getenv("FFXI_WII_GFX");
	const char *tex = getenv("FFXI_WII_TEX_MB");
	const char *prof = getenv("FFXI_WII_PROFILE");
	const char *shot = getenv("FFXI_GX_SHOT");
	const char *old = getenv("FFXI_WII_FRAMES_OLD");
	int whole_mb = old && old[0] == '1';
	uint32_t pics = 0;

	if (!(gfx && gfx[0] == '0'))
		pics = 4u + (tex ? (uint32_t)strtoul(tex, NULL, 10) : 12u);
	uint32_t diag = (prof && *prof) || (shot && *shot) ? 1u : 0u;
	uint32_t cut_kb = (11u + pics + diag) << 10;
	uint32_t need_kb = xi_mmu_tables_kb(
		free2_kb > cut_kb ? (free2_kb - cut_kb) >> 2 : 0u, swap);
	int cut = need_kb != UINT32_MAX && free1_kb >= need_kb;
	uint32_t keep = h ? (uint32_t)strtoul(h, NULL, 10) :
			    (cut ? 11u : 12u) + pics + diag;
	uint32_t wide_kb = h || whole_mb ? 0u : xi_wii_wide_keep_kb();
	/*
	 * The role arenas (arenas_wii.h) are carved already and part of the
	 * keep: the heap's share is that much smaller, the guest's the same.
	 */
	uint32_t arenas_kb = xi_arenas_kb ? xi_arenas_kb() : 0u;
	uint32_t kb;

	if (arenas_kb > (keep << 10) / 2u)
		arenas_kb = (keep << 10) / 2u;
	free2_kb += arenas_kb;
	if (whole_mb)
		kb = (free2 > keep + 1 ? free2 - keep : 1) << 10;
	else if (free2_kb > ((keep + 1) << 10) + wide_kb)
		kb = (free2_kb - (keep << 10) - wide_kb) & ~63u;
	else
		kb = 1024u;
	if (kb + 1024u > free2_kb - arenas_kb)
		kb = free2_kb - arenas_kb > 2048u ?
			     (free2_kb - arenas_kb - 1024u) & ~63u :
			     1024u;
	/* The cut counts on the tables going to MEM1. */
	if (cut && !h)
		xi_mmu_keep((keep << 10) + wide_kb - arenas_kb);
	xi_logf("[mmu] frames: %u KB of MEM2's %u KB free", (unsigned int)kb,
		(unsigned int)(free2_kb - arenas_kb));
	xi_logf("[mmu] host keeps %u MB + %u KB, of it %u KB in arenas (%s)",
		(unsigned int)keep, (unsigned int)wide_kb,
		(unsigned int)arenas_kb,
		h   ? "FFXI_WII_HOST_MB" :
		cut ? "tables in MEM1" :
		      "tables in MEM2");
	xi_logf("[mmu] MEM1 %u KB free, %08x-%08x; MEM2 %08x-%08x",
		(unsigned int)free1_kb,
		(unsigned int)(uintptr_t)SYS_GetArena1Lo(),
		(unsigned int)(uintptr_t)SYS_GetArena1Hi(),
		(unsigned int)(uintptr_t)SYS_GetArena2Lo(),
		(unsigned int)(uintptr_t)SYS_GetArena2Hi());
	return kb;
}

int plat_window(uint32_t size)
{
	if (size > XI_MMU_WINDOW)
		return 0;
	if (xi_mmu_ready())
		return 1;
	/* The swap file. FFXI_WII_SWAP="" turns it off. */
	const char *swap = getenv("FFXI_WII_SWAP");

	if (!swap)
		swap = "sd:/apps/xi-on-anything/swap.bin";
	if (!*swap)
		swap = NULL;
	const char *e = getenv("FFXI_WII_FRAMES_MB");
	uint32_t kb = (e ? (uint32_t)strtoul(e, NULL, 10) : 0) << 10;

	if (!kb)
		kb = frames_kb(swap);
	return xi_mmu_init(kb << 10, swap);
}

void *plat_reserve(size_t size)
{
	(void)size;
	return NULL;
}

int plat_commit(void *p, size_t size)
{
	return xi_mmu_commit((uint32_t)(uintptr_t)p, (uint32_t)size);
}

void plat_decommit(void *p, size_t size)
{
	xi_mmu_decommit((uint32_t)(uintptr_t)p, (uint32_t)size);
}
#else
#ifdef FFXI_FLAT_GUEST
/*
 * The Wii's flat window (gwin.c) on a 32-bit Linux host: guest addresses are
 * host addresses from 0 to size. The program is linked above the window, and
 * this reserves the window before the host's own memory can take any of it.
 */
int plat_window(uint32_t size)
{
	void *p = mmap(
		(void *)(uintptr_t)0x00100000u, size - 0x00100000u, PROT_NONE,
		MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
		-1, 0);

	return p == (void *)(uintptr_t)0x00100000u;
}
#endif
void *plat_reserve(size_t size)
{
	void *p = mmap(NULL, size, PROT_NONE,
		       MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

int plat_commit(void *p, size_t size)
{
	return mprotect(p, size, PROT_READ | PROT_WRITE) == 0;
}

void plat_decommit(void *p, size_t size)
{
	mmap(p, size, PROT_NONE,
	     MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0);
}
#endif

/* --- threads ------------------------------------------------------------------------------------- */
uint32_t plat_thread_id(void)
{
#if defined(__APPLE__)
	uint64_t id = 0;
	pthread_threadid_np(NULL, &id);
	return (uint32_t)id;
#elif defined(__EMSCRIPTEN__)
	return (uint32_t)(uintptr_t)pthread_self();
#elif defined(__SWITCH__)
	static RT_TLS uint32_t t_id;
	if (!t_id) {
		uint64_t id = 0;
		svcGetThreadId(&id, CUR_THREAD_HANDLE);
		t_id = (uint32_t)id;
	}
	return t_id;
#elif defined(FFXI_WII)
	return (uint32_t)LWP_GetSelf() + 1u; /* never 0 */
#else
	/* once per thread: gettid is a system call, and the critical sections (kobj.c) and the profile's
     * per-shim timing (thunk.c) ask on every call - with FFXI_PROFILE, about 1.3 million times a second
     * in a crowd */
	static RT_TLS uint32_t t_id;
	if (!t_id)
		t_id = (uint32_t)syscall(SYS_gettid);
	return t_id;
#endif
}

typedef struct ThreadStart {
	void (*fn)(void *);
	void *arg;
#ifdef FFXI_WII
	uint32_t stack; /* its stack's size */
	int reap; /* joined once it has ended */
	void *stack_mem; /* a cached stack, or NULL for libogc's own */
#endif
} ThreadStart;

#ifdef FFXI_WII
/*
 * libogc's pthread_create mallocs a thread's KThread and stack as one block.
 * It ignores PTHREAD_CREATE_DETACHED and frees the block only in pthread_join.
 * So each finished thread is put on this list, and later joined once it has
 * gone, which frees its 129 KB. FFXI_WII_REAP=0 turns this off.
 */
#define REAP_SLOTS 64u
static pthread_t g_reap[REAP_SLOTS];
static void *g_reap_stack[REAP_SLOTS]; /* each one's cached stack, or NULL */
static uint32_t g_reap_n, g_reaped, g_reap_lost; /* interrupts off */

/*
 * 64 KB host buffers for file calls on guest memory. IOS reads the card by
 * DMA to physical addresses, and a guest page is not one. Each buffer is held
 * for one call only, and nothing waits for one, so they cannot deadlock.
 * FFXI_WII_BOUNCE_POOL=<n> (default 2, at most 8) shares n of them. A call
 * that finds them all busy mallocs its own. With 0, each thread keeps its own
 * and frees them at its end, unless FFXI_WII_BOUNCE_FREE=0.
 */
#define BOUNCE_BYTES (64u << 10)
#define BOUNCE_POOL_DEFAULT 2
#define BOUNCE_POOL_MAX 8
static RT_TLS unsigned char *t_bounce_small, *t_bounce_read, *t_bounce_write;
static uint32_t g_bounces_freed, g_bounce_spills; /* atomic */
static unsigned char *g_bounce_pool[BOUNCE_POOL_MAX];
static uint32_t g_bounce_busy; /* a bit per pool buffer; interrupts off */
static int g_bounce_pool_n = -1;

static int bounce_pool_n(void)
{
	if (g_bounce_pool_n < 0) {
		const char *e = getenv("FFXI_WII_BOUNCE_POOL");
		int n = e ? atoi(e) : BOUNCE_POOL_DEFAULT;

		g_bounce_pool_n = n < 0		      ? 0 :
				  n > BOUNCE_POOL_MAX ? BOUNCE_POOL_MAX :
							n;
	}
	return g_bounce_pool_n;
}

/* A buffer for one call, or NULL. Give it back with bounce_give. */
static unsigned char *bounce_take(unsigned char **tls)
{
	const int n = bounce_pool_n();
	int k = -1;
	u32 level;

	if (!n) {
		if (!*tls)
			*tls = (unsigned char *)memalign(32, BOUNCE_BYTES);
		return *tls;
	}
	_CPU_ISR_Disable(level);
	for (int i = 0; i < n && k < 0; ++i)
		if (!(g_bounce_busy & (1u << i))) {
			g_bounce_busy |= 1u << i;
			k = i;
		}
	_CPU_ISR_Restore(level);
	if (k < 0) {
		plat_atomic_add32(&g_bounce_spills, 1);
		return (unsigned char *)memalign(32, BOUNCE_BYTES);
	}
	/* Made on first use. The slot is this call's alone. */
	if (!g_bounce_pool[k])
		g_bounce_pool[k] = (unsigned char *)memalign(32, BOUNCE_BYTES);
	if (g_bounce_pool[k])
		return g_bounce_pool[k];
	_CPU_ISR_Disable(level);
	g_bounce_busy &= ~(1u << k);
	_CPU_ISR_Restore(level);
	return NULL;
}

static void bounce_give(unsigned char *b)
{
	const int n = bounce_pool_n();

	if (!n || !b)
		return; /* a thread's own stays until the thread ends */
	for (int i = 0; i < n; ++i)
		if (g_bounce_pool[i] == b) {
			u32 level;

			_CPU_ISR_Disable(level);
			g_bounce_busy &= ~(1u << i);
			_CPU_ISR_Restore(level);
			return;
		}
	free(b);
}

static void bounces_free(void)
{
	static int on = -1;
	unsigned char *b[3] = { t_bounce_small, t_bounce_read, t_bounce_write };

	if (on < 0) {
		const char *e = getenv("FFXI_WII_BOUNCE_FREE");

		on = !(e && e[0] == '0');
	}
	if (!on)
		return;
	t_bounce_small = t_bounce_read = t_bounce_write = NULL;
	for (int i = 0; i < 3; ++i)
		if (b[i]) {
			free(b[i]);
			plat_atomic_add32(&g_bounces_freed, 1);
		}
}

void plat_wii_bounce_stats(uint32_t *freed, uint32_t *pool, uint32_t *spills)
{
	*freed = __atomic_load_n(&g_bounces_freed, __ATOMIC_RELAXED);
	*pool = (uint32_t)(g_bounce_pool_n < 0 ? 0 : g_bounce_pool_n);
	*spills = __atomic_load_n(&g_bounce_spills, __ATOMIC_RELAXED);
}

/*
 * Stacks of finished threads kept for the next one. FFXI_WII_STACK_CACHE=<n>,
 * default 0 (off): tests showed no gain, and idle stacks cost memory. A stack
 * is free for reuse only once its thread is joined, so this needs the reaper.
 */
#define STACK_CACHE_DEFAULT 0u
#define STACK_CACHE_MAX 16u
static void *g_stack_cache[STACK_CACHE_MAX];
static uint32_t g_stack_cache_n, g_stack_cache_cap, g_stack_cache_size;
static uint32_t g_stacks_reused, g_stacks_made; /* interrupts off */

/* A stack of size bytes, kept or new; NULL when the heap is out. */
static void *stack_take(uint32_t size)
{
	void *p = NULL;
	u32 level;

	_CPU_ISR_Disable(level);
	if (g_stack_cache_n && g_stack_cache_size == size) {
		p = g_stack_cache[--g_stack_cache_n];
		++g_stacks_reused;
	}
	_CPU_ISR_Restore(level);
	if (!p) {
		p = memalign(32, size);
		if (p) {
			_CPU_ISR_Disable(level);
			++g_stacks_made;
			_CPU_ISR_Restore(level);
		}
	}
	return p;
}

static void stack_give(void *p, uint32_t size)
{
	int kept = 0;
	u32 level;

	if (!p)
		return;
	_CPU_ISR_Disable(level);
	if (g_stack_cache_n < g_stack_cache_cap && size == g_stack_cache_size) {
		g_stack_cache[g_stack_cache_n++] = p;
		kept = 1;
	}
	_CPU_ISR_Restore(level);
	if (!kept)
		free(p);
}

void plat_wii_stack_stats(uint32_t *reused, uint32_t *made, uint32_t *kept)
{
	u32 level;

	_CPU_ISR_Disable(level);
	*reused = g_stacks_reused;
	*made = g_stacks_made;
	*kept = g_stack_cache_n;
	_CPU_ISR_Restore(level);
}

uint32_t plat_wii_reap(void)
{
	uint32_t n = 0;

	for (;;) {
		pthread_t t = NULL;
		void *stack = NULL;
		u32 level;

		/*
		 * Join only threads that have finished. A join of one still on
		 * its way out would wait, and a busy game thread could keep it
		 * from finishing.
		 */
		_CPU_ISR_Disable(level);
		for (uint32_t i = 0; i < g_reap_n; ++i) {
			if (((const KThread *)g_reap[i])->state !=
			    KTHR_STATE_FINISHED)
				continue;
			t = g_reap[i];
			stack = g_reap_stack[i];
			--g_reap_n;
			g_reap[i] = g_reap[g_reap_n];
			g_reap_stack[i] = g_reap_stack[g_reap_n];
			/*
			 * libogc's lazy FPU: SPRG3 names the thread whose
			 * registers the FPU holds, and a thread's exit leaves
			 * it set. The next FP exception would then save them
			 * into the block the join frees. Clear it.
			 */
			u32 owner = PPCMfspr(SPRG3);

			if (owner >= (u32)(uintptr_t)t &&
			    owner < (u32)(uintptr_t)t + (u32)sizeof(KThread))
				PPCMtspr(SPRG3, 0);
			break;
		}
		_CPU_ISR_Restore(level);
		if (!t)
			break;
		pthread_join(t, NULL); /* returns at once and frees the block */
		stack_give(stack, g_stack_cache_size);
		++n;
	}
	if (n) {
		u32 level;

		_CPU_ISR_Disable(level);
		g_reaped += n;
		_CPU_ISR_Restore(level);
	}
	return n;
}

void plat_wii_reap_stats(uint32_t *reaped, uint32_t *waiting, uint32_t *lost)
{
	*reaped = g_reaped;
	*waiting = g_reap_n;
	*lost = g_reap_lost;
}

static int wii_reap_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_REAP");

		on = !(e && e[0] == '0');
	}
	return on;
}

/*
 * Game threads get FFXI_WII_STACK_KB, default 48. They were measured at under
 * 12 KB deep. The rest is margin for page faults and card waits, which run on
 * the thread's own stack. At 512 KB a zone's threads ran the heap out.
 */
#define GAME_STACK_KB_DEFAULT 48u
static void wii_stack_attr(struct ThreadStart *s, pthread_attr_t *a)
{
	static uint32_t stack_bytes;

	if (!stack_bytes) {
		const char *e = getenv("FFXI_WII_STACK_KB");
		uint32_t kb = e ? (uint32_t)strtoul(e, NULL, 10) : 0;

		stack_bytes = (kb ? kb : GAME_STACK_KB_DEFAULT) << 10;
		e = getenv("FFXI_WII_STACK_CACHE");
		uint32_t n = e ? (uint32_t)strtoul(e, NULL, 10) :
				 STACK_CACHE_DEFAULT;
		g_stack_cache_cap = n > STACK_CACHE_MAX ? STACK_CACHE_MAX : n;
		g_stack_cache_size = stack_bytes;
	}
	s->stack = stack_bytes;
	s->stack_mem = NULL;
	if (g_stack_cache_cap && s->reap)
		s->stack_mem = stack_take(s->stack);
	if (s->stack_mem)
		pthread_attr_setstack(a, s->stack_mem, s->stack);
	else
		pthread_attr_setstacksize(a, s->stack);
}

/* Weak: the tests link no heap watch or xiwl. */
extern void wl_platform_wii_gqr_init(void) __attribute__((weak));
extern int xi_stack_paint(void *base, uint32_t size, uint32_t fn)
	__attribute__((weak));
extern void xi_stack_done(int slot) __attribute__((weak));
/* Weak: the tests link no runtime. runtime.h declares them. */
#pragma weak rt_lookup_thread_entries
#pragma weak rt_lookup_thread_exit

/*
 * FFXI_WII_TLS_LOOKUP_KB, default 6: a game thread's indirect-call cache
 * (runtime.c). The game's other threads (sound, timers, loaders) do short
 * work and went 10 KB deep at most. 48 is the host thread's full cache. A
 * miss only looks the target up again.
 */
static void wii_lookup_size(void)
{
	static uint32_t entries;

	if (!rt_lookup_thread_entries)
		return;
	if (!entries) {
		const char *e = getenv("FFXI_WII_TLS_LOOKUP_KB");
		uint32_t kb = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 6u;

		/* 12 bytes an entry on the Wii. */
		entries = (kb << 10) / 12u;
		if (!entries)
			entries = 1;
	}
	rt_lookup_thread_entries(entries);
}

/* Set up a new thread before it reads any thread-local. */
static pthread_t wii_thread_begin(void)
{
	pthread_t self = pthread_self();

	xi_tls_thread_init();
	/* xiwl's quantisation registers are per thread under libogc 3. */
	if (wl_platform_wii_gqr_init)
		wl_platform_wii_gqr_init();
	LWP_SetThreadPriority(LWP_GetSelf(), 64); /* below the watchdog */
	wii_lookup_size();
	return self;
}

static int wii_stack_paint(const ThreadStart *s)
{
	if (!xi_stack_paint)
		return -1;
	return xi_stack_paint(s->stack_mem, s->stack,
			      (uint32_t)(uintptr_t)s->fn);
}

static void wii_thread_end(const ThreadStart *s, pthread_t self, int slot)
{
	if (xi_stack_done)
		xi_stack_done(slot);
	bounces_free();
	if (rt_lookup_thread_exit)
		rt_lookup_thread_exit();
	xi_tls_thread_exit();
	if (s->reap) {
		/*
		 * Nothing after this may take a lock or read a thread-local.
		 * Once the thread returns, a join can free this stack.
		 */
		u32 level;

		_CPU_ISR_Disable(level);
		if (g_reap_n < REAP_SLOTS) {
			g_reap[g_reap_n] = self;
			g_reap_stack[g_reap_n++] = s->stack_mem;
		} else {
			++g_reap_lost;
		}
		_CPU_ISR_Restore(level);
	}
}
#endif
static void *thread_entry(void *p)
{
#ifdef FFXI_WII
	pthread_t self = wii_thread_begin();
#endif
	ThreadStart s = *(ThreadStart *)p;
	free(p);
#ifdef FFXI_WII
	int slot = wii_stack_paint(&s);
#endif
	s.fn(s.arg);
#ifdef FFXI_WII
	wii_thread_end(&s, self, slot);
#endif
	return NULL;
}

#if defined(__SWITCH__)
/*
 * Threads that finish their job wait here for the next one. FFXiMain starts a
 * thread for every sound it plays (a hit, a footstep). A Horizon thread holds
 * its 8 MB stack and its slot in the process thread limit until its handle is
 * closed and it is joined, and nobody joins a detached thread. On the console,
 * CreateThread failed 73 sounds in and every later sound was lost.
 */
typedef struct NxWorker {
	Thread t;
	struct NxWorker *next;
	void (*fn)(void *);
	void *arg;
	s32 prio;
	int core;
	CondVar cv;
	volatile uint32_t started;
	void *stack;
	int pooled;
} NxWorker;
/* The pool's idle threads kept for the next job; one more ends when its job does, and reap frees its Thread and
 * stack (8 MB, taken from the heap, all of it memory) at the next start. The pool had grown to 28 in a long session,
 * 18 of them idle: 144 MB held for nothing (heap_sites.c found it) */
#define POOL_KEEP 6u
static Mutex g_pool_lock;
static NxWorker *g_idle;
static NxWorker *g_dead; /* ended, their Thread not yet closed */
static uint32_t g_workers, g_idle_n;

/* the jobs the threads were given, in order (g_pool_lock): plat_thread_list, for the main thread to print */
#define NX_TLOG 48
static struct {
	void (*fn)(void *);
	int core, prio;
} g_tlog[NX_TLOG];
static uint32_t g_tlog_n;
static void tlog(void (*fn)(void *), int core, int prio)
{
	if (g_tlog_n < NX_TLOG)
		g_tlog[g_tlog_n].fn = fn, g_tlog[g_tlog_n].core = core,
		g_tlog[g_tlog_n].prio = prio;
	__atomic_store_n(&g_tlog_n, g_tlog_n + 1, __ATOMIC_RELEASE);
}
uint32_t plat_thread_list(char *out, size_t n)
{
	extern void _start(
		void); /* the .nro's base: the jobs as offsets, for aarch64-none-elf-nm of the .elf */
	mutexLock(&g_pool_lock);
	uint32_t count = g_tlog_n;
	size_t at = 0;
	out[0] = 0;
	for (uint32_t i = 0; i < count && i < NX_TLOG && at + 1 < n; ++i) {
		int w = snprintf(out + at, n - at, "%s0x%lx core %d prio 0x%x",
				 i ? "; " : "",
				 (unsigned long)((uintptr_t)g_tlog[i].fn -
						 (uintptr_t)_start),
				 g_tlog[i].core, g_tlog[i].prio);
		if (w < 0)
			break;
		at += (size_t)w;
	}
	mutexUnlock(&g_pool_lock);
	return count;
}

static void worker_main(void *p)
{
	NxWorker *w = (NxWorker *)p;
	__atomic_store_n(&w->started, 1, __ATOMIC_SEQ_CST);
	svcSignalToAddress((void *)&w->started, SignalType_Signal, 0, -1);
	for (;;) {
		w->fn(w->arg);
		svcSetThreadPriority(
			CUR_THREAD_HANDLE,
			(u32)w->prio); /* a job may have raised it (sdl_nx's audio) */
		mutexLock(&g_pool_lock);
		w->fn = NULL;
		if (w->pooled == 1 && g_idle_n >= POOL_KEEP) {
			w->next = g_dead;
			g_dead = w;
			g_workers--;
			mutexUnlock(&g_pool_lock);
			return; /* (libnx's entry ends the thread) */
		}
		w->next = g_idle;
		g_idle = w;
		g_idle_n++;
		while (!w->fn)
			condvarWait(&w->cv, &g_pool_lock);
		mutexUnlock(&g_pool_lock);
	}
}

void plat_thread_counts(uint32_t *made, uint32_t *idle)
{
	mutexLock(&g_pool_lock);
	*made = g_workers, *idle = g_idle_n;
	mutexUnlock(&g_pool_lock);
}
#endif

#if defined(__SWITCH__)
static int nx_thread_new(void (*fn)(void *), void *arg, int core, int pooled);
#endif
static int plat_thread_start_posix(void (*fn)(void *), void *arg);

/* a thread that never ends, on a core of its own choosing where the platform lets it (the Switch: 0-2) */
int plat_thread_start_core(void (*fn)(void *), void *arg, int core)
{
#if defined(__SWITCH__)
	mutexLock(&g_pool_lock);
	return nx_thread_new(fn, arg, core, 0);
#else
	(void)core;
	return plat_thread_start(fn, arg);
#endif
}

/* the render thread (gfx_queue.c): one that never ends, on the Switch on core 1 at the main thread's priority, the
 * core's only thread (the pool's threads go to core 2: nx_thread_new) */
int plat_thread_start_render(void (*fn)(void *), void *arg)
{
#if defined(__SWITCH__)
	mutexLock(&g_pool_lock);
	return nx_thread_new(fn, arg, 1, 2);
#else
	return plat_thread_start(fn, arg);
#endif
}

#if defined(__SWITCH__)
/* (g_pool_lock held) the threads that ended: each has, or is about to (it let go of the lock last) */
static void reap(void)
{
	while (g_dead) {
		NxWorker *d = g_dead;
		g_dead = d->next;
		threadWaitForExit(&d->t);
		threadClose(&d->t);
		free(d->stack);
		free(d);
	}
}
#endif

int plat_thread_start(void (*fn)(void *), void *arg)
{
#if defined(__SWITCH__)
	mutexLock(&g_pool_lock);
	reap();
	NxWorker *w = g_idle;
	if (w) {
		g_idle = w->next;
		g_idle_n--;
		w->fn = fn, w->arg = arg;
		tlog(fn, w->core, w->prio);
		condvarWakeOne(&w->cv);
		mutexUnlock(&g_pool_lock);
		return 1;
	}
	return nx_thread_new(fn, arg, -1, 1);
#else
	return plat_thread_start_posix(fn, arg);
#endif
}

#if defined(__SWITCH__)
/* (called with g_pool_lock held; unlocks it) core -1: the pool's choice. pooled: 1 the pool's (main's priority, back
 * to the pool when its job ends), 0 one of its own a step below, 2 one of its own at the main thread's priority */
static int nx_thread_new(void (*fn)(void *), void *arg, int core_want,
			 int pooled)
{
	NxWorker *w;
	/* Horizon doesn't share a core between threads of one priority: a thread runs until it waits. The
     * application's main thread (the game's) has core 0, the render thread core 1 (plat_thread_start_render), and
     * the pool's threads core 2 - a game thread on core 1 took it whenever the render thread waited for its next
     * batch, and kept it until it waited itself. FFXI_SWITCH_RENDER_CORE=0: the pool takes cores 1 and 2 in turn,
     * as before. libnx's pthread_create can't choose a core. A reused thread keeps its core. */
	static int alone = -1;
	if (alone < 0) {
		const char *e = getenv("FFXI_SWITCH_RENDER_CORE");
		alone = !(e && e[0] == '0');
	}
	int core = core_want >= 0 ? core_want :
		   alone	  ? 2 :
				    1 + (int)(g_workers % 2);
	s32 prio = 0x2C;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	/* one of its own core's (plat_thread_start_core: the d3d8 worker) a step below the game's threads: on a core it
     * shares with them it would otherwise run until it waits, while one of them with a ticket for the guest lock
     * couldn't run - and the game's main thread waited behind that ticket (8% of its time) */
	if (pooled == 0 && prio < 0x3F)
		prio += 1;
	/* the stack page-aligned and whole pages (libnx carves the TLS and reent out of its top) */
	const size_t stack_sz = 8u << 20; /* translated frames are large */
	void *stack = aligned_alloc(0x1000, stack_sz);
	w = (NxWorker *)calloc(1, sizeof *w);
	if (!stack || !w) {
		free(stack);
		free(w);
		mutexUnlock(&g_pool_lock);
		return 0;
	}
	w->fn = fn, w->arg = arg, w->prio = prio, w->core = core,
	w->stack = stack, w->pooled = pooled;
	condvarInit(&w->cv);
	if (R_FAILED(threadCreate(&w->t, worker_main, w, stack, stack_sz, prio,
				  core)) ||
	    R_FAILED(threadStart(&w->t))) {
		free(stack);
		free(w);
		mutexUnlock(&g_pool_lock);
		return 0;
	}
	if (pooled == 1)
		g_workers++;
	tlog(fn, core, prio);
	mutexUnlock(&g_pool_lock);
	/* until it has started (as libnx's pthread_create waits) */
	while (!__atomic_load_n(&w->started, __ATOMIC_SEQ_CST))
		svcWaitForAddress((void *)&w->started,
				  ArbitrationType_WaitIfEqual, 0, 1000000000ll);
	return 1; /* its Thread and stack are kept for the next start (up to POOL_KEEP idle) */
}
#endif

static int plat_thread_start_posix(void (*fn)(void *), void *arg)
{
#ifdef FFXI_WII
	/* Free the blocks of threads that have ended before making another. */
	if (wii_reap_on())
		plat_wii_reap();
#endif
	ThreadStart *s = (ThreadStart *)malloc(sizeof *s);
	if (!s)
		return 0;
	s->fn = fn;
	s->arg = arg;
#ifdef FFXI_WII
	s->reap = wii_reap_on();
#endif
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
#if defined(__EMSCRIPTEN__)
	/* only the C shadow stack (locals whose address is taken): wasm keeps its own call stack, and
     * gate 0 measured 20 KB of native stack at most */
	pthread_attr_setstacksize(&a, 1u << 20);
#elif defined(FFXI_WII)
	wii_stack_attr(s, &a);
#else
	pthread_attr_setstacksize(
		&a,
		8u << 20); /* translated frames are large; Windows gives 1 MB+ and grows */
#endif
	pthread_t t;
	int r = pthread_create(&t, &a, thread_entry, s);
	pthread_attr_destroy(&a);
	if (r) {
#ifdef FFXI_WII
		stack_give(s->stack_mem, s->stack);
#endif
		free(s);
		return 0;
	}
	return 1;
}

#ifdef FFXI_WII
/*
 * The way out (exit_wii.h). Once the exit is under way, a game thread parks at
 * its next file call or sleep. That is above libfat, with none of the card's
 * locks held, so the card can be closed under it. Weak: the tests link no exit.
 */
void xi_wii_exit_point(void) __attribute__((weak));
#define EXIT_POINT()                         \
	do {                                 \
		if (xi_wii_exit_point)       \
			xi_wii_exit_point(); \
	} while (0)

/*
 * Threads inside libfat for a file call, and files open for writing. The way
 * out waits for the first to reach 0 before it closes the card, and does not
 * unmount while the second is not 0: an unmount commits a half-written file.
 * Copies into guest memory stay outside the count, since their faults may park.
 */
static uint32_t g_wf_inside, g_wf_writing; /* atomic */
#define WF_IN() ((void)plat_atomic_add32(&g_wf_inside, 1u))
#define WF_OUT() ((void)plat_atomic_add32(&g_wf_inside, ~0u))
/* One libfat call, counted. */
#define WF(x)                              \
	({                                 \
		WF_IN();                   \
		__typeof__(x) wf_r_ = (x); \
		WF_OUT();                  \
		wf_r_;                     \
	})
/* One libfat call, counted, after a park point. */
#define WF_CALL(x)            \
	({                    \
		EXIT_POINT(); \
		WF(x);        \
	})

uint32_t plat_wii_files_inside(void)
{
	return __atomic_load_n(&g_wf_inside, __ATOMIC_SEQ_CST);
}

uint32_t plat_wii_files_writing(void)
{
	return __atomic_load_n(&g_wf_writing, __ATOMIC_SEQ_CST);
}
#endif
void plat_sleep_us(uint32_t us)
{
	struct timespec t = { (time_t)(us / 1000000u),
			      (long)(us % 1000000u) * 1000L };
	while (nanosleep(&t, &t) != 0 && errno == EINTR) {
	}
}

void plat_sleep_ms(uint32_t ms)
{
#ifdef FFXI_WII
	EXIT_POINT();
#endif
	if (ms == ~0u) {
		for (;;)
#if defined(__SWITCH__)
			svcSleepThread(INT64_MAX);
#elif defined(FFXI_WII)
			sleep(1000);
#else
			pause();
#endif
	}
	struct timespec t = { (time_t)(ms / 1000),
			      (long)(ms % 1000) * 1000000L };
	while (nanosleep(&t, &t) != 0 && errno == EINTR) {
	}
}

void plat_yield(void)
{
#ifdef FFXI_WII
	EXIT_POINT();
	LWP_YieldThread(); /* devkitPPC's sched_yield is a stub */
#else
	sched_yield();
#endif
}

/* --- waiting on an address ------------------------------------------------------------------------ */
#ifdef FFXI_WII
/*
 * No futex. Each bucket of addresses has a mutex and a condition variable. A
 * waiter checks the value and sleeps under the mutex, and a waker takes the
 * mutex before it broadcasts, so no wake is lost. Other addresses in a bucket
 * wake too, so plat_wait32 may return early.
 *
 * These are newlib's pthread objects, not libogc's LWP ones. LWP objects come
 * from 64 slots per kind for the whole program, and 64 buckets took them all.
 */
#define WAIT_BUCKETS 64u
static pthread_mutex_t g_wait_lock[WAIT_BUCKETS];
static pthread_cond_t g_wait_cond[WAIT_BUCKETS];
static uint32_t g_wait_ready; /* 0 none, 1 being made, 2 ready */

static uint32_t wait_bucket(uintptr_t a)
{
	if (__atomic_load_n(&g_wait_ready, __ATOMIC_ACQUIRE) != 2) {
		uint32_t expected = 0;

		if (__atomic_compare_exchange_n(&g_wait_ready, &expected, 1, 0,
						__ATOMIC_SEQ_CST,
						__ATOMIC_SEQ_CST)) {
			for (uint32_t i = 0; i < WAIT_BUCKETS; ++i) {
				pthread_mutex_init(&g_wait_lock[i], NULL);
				pthread_cond_init(&g_wait_cond[i], NULL);
			}
			__atomic_store_n(&g_wait_ready, 2, __ATOMIC_RELEASE);
		} else {
			while (__atomic_load_n(&g_wait_ready,
					       __ATOMIC_ACQUIRE) != 2)
				LWP_YieldThread();
		}
	}
	return (uint32_t)((a >> 2) ^ (a >> 9)) & (WAIT_BUCKETS - 1u);
}

static void wii_wait(uintptr_t addr, uint32_t expected, uint32_t ms)
{
	uint32_t b = wait_bucket(addr);

	pthread_mutex_lock(&g_wait_lock[b]);
	if (__atomic_load_n((uint32_t *)addr, __ATOMIC_SEQ_CST) == expected) {
		if (ms == ~0u) {
			pthread_cond_wait(&g_wait_cond[b], &g_wait_lock[b]);
		} else {
			struct timespec t;

			clock_gettime(CLOCK_REALTIME, &t);
			t.tv_sec += (time_t)(ms / 1000);
			t.tv_nsec += (long)(ms % 1000) * 1000000L;
			if (t.tv_nsec >= 1000000000L) {
				t.tv_nsec -= 1000000000L;
				++t.tv_sec;
			}
			pthread_cond_timedwait(&g_wait_cond[b], &g_wait_lock[b],
					       &t);
		}
	}
	pthread_mutex_unlock(&g_wait_lock[b]);
}

static void wii_wake_all(uintptr_t addr)
{
	uint32_t b = wait_bucket(addr);

	pthread_mutex_lock(&g_wait_lock[b]);
	pthread_cond_broadcast(&g_wait_cond[b]);
	pthread_mutex_unlock(&g_wait_lock[b]);
}
#endif
void plat_wait32(volatile uint32_t *addr, uint32_t expected)
{
#if defined(__APPLE__)
	os_sync_wait_on_address((void *)addr, expected, 4,
				OS_SYNC_WAIT_ON_ADDRESS_NONE);
#elif defined(__EMSCRIPTEN__)
	emscripten_futex_wait(addr, expected, INFINITY);
#elif defined(__SWITCH__)
	svcWaitForAddress((void *)addr, ArbitrationType_WaitIfEqual,
			  (int32_t)expected, -1);
#elif defined(FFXI_WII)
	wii_wait((uintptr_t)addr, expected, ~0u);
#else
	syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
#endif
}

void plat_wait32_ms(volatile uint32_t *addr, uint32_t expected, uint32_t ms)
{
	if (ms == ~0u) {
		plat_wait32(addr, expected);
		return;
	}
#if defined(__APPLE__)
	os_sync_wait_on_address_with_timeout((void *)addr, expected, 4,
					     OS_SYNC_WAIT_ON_ADDRESS_NONE,
					     OS_CLOCK_MACH_ABSOLUTE_TIME,
					     (uint64_t)ms * 1000000u);
#elif defined(__EMSCRIPTEN__)
	emscripten_futex_wait(addr, expected, (double)ms);
#elif defined(__SWITCH__)
	svcWaitForAddress((void *)addr, ArbitrationType_WaitIfEqual,
			  (int32_t)expected, (int64_t)ms * 1000000);
#elif defined(FFXI_WII)
	wii_wait((uintptr_t)addr, expected, ms);
#else
	struct timespec t = { (time_t)(ms / 1000),
			      (long)(ms % 1000) * 1000000L };
	syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, &t, NULL, 0);
#endif
}

void plat_wake_all32(volatile uint32_t *addr)
{
#if defined(__APPLE__)
	os_sync_wake_by_address_all((void *)addr, 4,
				    OS_SYNC_WAKE_BY_ADDRESS_NONE);
#elif defined(__EMSCRIPTEN__)
	emscripten_futex_wake(addr, 0x7FFFFFFF);
#elif defined(__SWITCH__)
	svcSignalToAddress((void *)addr, SignalType_Signal, 0,
			   -1); /* -1: every waiter */
#elif defined(FFXI_WII)
	wii_wake_all((uintptr_t)addr);
#else
	syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 0x7FFFFFFF, NULL, NULL, 0);
#endif
}

/* --- atomics and time ------------------------------------------------------------------------------- */
uint32_t plat_atomic_add32(volatile uint32_t *p, uint32_t v)
{
	return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST);
}

uint32_t plat_atomic_cas32(volatile uint32_t *p, uint32_t expected,
			   uint32_t desired)
{
	__atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_SEQ_CST);
	return expected; /* the old value either way */
}

uint64_t rt_monotonic_ns(void)
{
#if defined(__EMSCRIPTEN__)
	/*
	 * performance.now() directly. Emscripten's clock_gettime goes through
	 * JS with 64-bit (BigInt) arguments and took most of the game thread's
	 * busy time. The guest lock's quantum, the game's timers and the
	 * profiler all read this.
	 */
	return (uint64_t)(emscripten_get_now() * 1e6);
#elif defined(__SWITCH__)
	/*
	 * The CPU's counter (19.2 MHz) directly. newlib's clock_gettime around
	 * it cost 4% of the game thread's time, since the game reads its timers
	 * through this thousands of times a frame (docs/switch.md).
	 */
	return armTicksToNs(armGetSystemTick());
#elif defined(FFXI_WII)
	/* The time base to ns with no 64-bit division (ticks_ns.h). */
	_Static_assert((unsigned long long)PPC_TIMER_CLOCK * XI_TICKS_NS_NUM ==
			       1000000000ull * XI_TICKS_NS_DEN,
		       "ticks_ns.h must match the time base");
	return xi_ticks_to_ns(gettime());
#endif
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

uint64_t plat_wall_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

unsigned char *plat_read_file(const char *path, size_t *size)
{
#if defined(__EMSCRIPTEN__)
	if (HTTP(path))
		return httpfs_read_all(path, size);
#endif
#ifdef FFXI_WII
	/* Counted from the open to the close. */
	EXIT_POINT();
	WF_IN();
#endif
	FILE *f = fopen(path, "rb");
#ifdef FFXI_WII
	if (!f)
		WF_OUT();
#endif
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	unsigned char *buf = (unsigned char *)malloc(n > 0 ? (size_t)n : 1);
	if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
		free(buf);
		buf = NULL;
	}
	fclose(f);
#ifdef FFXI_WII
	WF_OUT();
#endif
	if (buf)
		*size = (size_t)n;
	return buf;
}

void plat_debug(const char *text)
{
	fputs(text, stderr);
}

/* --- files ---------------------------------------------------------------------------------------- */
static RT_TLS PlatError t_error;

PlatError plat_error(void)
{
	return t_error;
}

/* errno to PlatError; ENOENT is "file" or "path" depending on whether the parent exists */
static void set_error(const char *path)
{
	switch (errno) {
	case ENOENT: {
		t_error = PLAT_NOT_FOUND;
		if (path) {
			char parent[1400];
			snprintf(parent, sizeof parent, "%s", path);
			char *s = strrchr(parent, '/');
			struct stat st;
			if (s && s != parent) {
				*s = 0;
				if (stat(parent, &st) != 0 ||
				    !S_ISDIR(st.st_mode))
					t_error = PLAT_PATH_NOT_FOUND;
			}
		}
		break;
	}
	case ENOTDIR:
	case ENAMETOOLONG:
		t_error = PLAT_PATH_NOT_FOUND;
		break;
	case EACCES:
	case EPERM:
	case EROFS:
	case EISDIR:
		t_error = PLAT_ACCESS;
		break;
	case EEXIST:
		t_error = PLAT_EXISTS;
		break;
	case ENOTEMPTY:
		t_error = PLAT_NOT_EMPTY;
		break;
	default:
		t_error = PLAT_FAILED;
		break;
	}
}

struct PlatFile {
	int fd;
	HttpFile *h; /* the browser's served files */
	uint32_t path_hash; /* (the Switch's read profile) */
	uint64_t path64; /* PLAT_CACHED on the Switch: read through the block cache (bc_read), by this */
#ifdef FFXI_WII
	int writing; /* opened for writing: counted in g_wf_writing */
	void *direct; /* a DAT read sector-direct: its handle, which owns fd */
	uint64_t pos, size; /* the direct read's position and size */
	uint32_t dhash; /* dat_path_hash of its path */
	int direct_off; /* read through libfat from now on */
#endif
};

#if defined(__SWITCH__)
/* FFXI_PROFILE: what the game reads, on any thread (atomics; the game thread reports it, plat_read_report): reads,
 * bytes and time by size, and of them those of a file, offset and size read before (what a cache would save) */
static int g_read_prof = -1;
static uint64_t g_rd_n[4], g_rd_bytes[4], g_rd_ns[4], g_rd_again_n,
	g_rd_again_bytes, g_rd_again_ns;
static uint64_t g_rd_seen[1u << 16];

static uint32_t path_hash(const char *p)
{
	uint32_t h = 2166136261u;
	for (; *p; ++p)
		h = (h ^ (uint8_t)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p)) *
		    16777619u;
	return h;
}

static void read_note(const PlatFile *f, int64_t off, int64_t got, uint64_t ns)
{
	if (got <= 0)
		return;
	int b = got < 4096 ? 0 : got < 65536 ? 1 : got < 1048576 ? 2 : 3;
	__atomic_fetch_add(&g_rd_n[b], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g_rd_bytes[b], (uint64_t)got, __ATOMIC_RELAXED);
	__atomic_fetch_add(&g_rd_ns[b], ns, __ATOMIC_RELAXED);
	uint64_t key = ((uint64_t)f->path_hash << 32) ^
		       ((uint64_t)off * 0x9E3779B97F4A7C15ull) ^ (uint64_t)got;
	key |= 1;
	uint64_t *slot = &g_rd_seen[(key ^ (key >> 29)) & 0xFFFFu];
	if (__atomic_load_n(slot, __ATOMIC_RELAXED) == key) {
		__atomic_fetch_add(&g_rd_again_n, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&g_rd_again_bytes, (uint64_t)got,
				   __ATOMIC_RELAXED);
		__atomic_fetch_add(&g_rd_again_ns, ns, __ATOMIC_RELAXED);
	} else
		__atomic_store_n(slot, key, __ATOMIC_RELAXED);
}

/* FFXI_FILE_TRACE=1 (with FFXI_PROFILE): every open, read, write and close of the game's files, by any thread, into a
 * ring the game's thread logs from each frame (plat_file_trace_next; another thread's stdio breaks the main one's):
 * the time, the thread, the call, the file (its name's end), the offset and size, and how long it took. */
typedef struct FtRec {
	uint64_t at_us, us;
	uint32_t hash, thread;
	int64_t off, n;
	char op; /* o open, r read, w write, c close */
} FtRec;
#define FT_N 8192u
static int g_ft = -1;
static FtRec g_ft_rec[FT_N];
static uint32_t g_ft_head, g_ft_tail,
	g_ft_lost; /* head: next written (atomic); tail: next logged */
static struct {
	uint32_t hash;
	char name[40];
} g_ft_names[1024];

static int ft_on(void)
{
	if (g_ft < 0) {
		const char *e = getenv("FFXI_FILE_TRACE");
		g_ft = e && *e == '1' && g_read_prof > 0;
	}
	return g_ft;
}

static void ft_name(uint32_t hash, const char *path)
{
	size_t l = strlen(path);
	const char *s = l > sizeof g_ft_names[0].name - 1 ?
				path + l - (sizeof g_ft_names[0].name - 1) :
				path;
	uint32_t k = hash & 1023u;
	g_ft_names[k].hash = hash;
	snprintf(g_ft_names[k].name, sizeof g_ft_names[k].name, "%s", s);
}

static void ft_note(char op, uint32_t hash, int64_t off, int64_t n, uint64_t t0,
		    uint64_t t1)
{
	uint32_t i = __atomic_fetch_add(&g_ft_head, 1, __ATOMIC_RELAXED);
	if (i - __atomic_load_n(&g_ft_tail, __ATOMIC_RELAXED) >= FT_N) {
		__atomic_fetch_add(&g_ft_lost, 1, __ATOMIC_RELAXED);
		return; /* (the slot is still to be logged: this one is lost, counted) */
	}
	FtRec *r = &g_ft_rec[i % FT_N];
	static uint64_t start;
	if (!start)
		start = t0;
	r->at_us = (t0 - start) / 1000u, r->us = (t1 - t0) / 1000u,
	r->hash = hash, r->thread = (uint32_t)threadGetCurHandle();
	r->off = off, r->n = n;
	__atomic_store_n(&r->op, op, __ATOMIC_RELEASE);
}

int plat_file_trace_next(char *out, size_t n)
{
	if (g_ft <= 0)
		return 0;
	uint32_t t = g_ft_tail;
	if (t == __atomic_load_n(&g_ft_head, __ATOMIC_ACQUIRE)) {
		uint32_t lost =
			__atomic_exchange_n(&g_ft_lost, 0, __ATOMIC_RELAXED);
		if (!lost)
			return 0;
		snprintf(out, n, "[file] %u calls not traced (the ring full)",
			 lost);
		return 1;
	}
	FtRec *r = &g_ft_rec[t % FT_N];
	char op = __atomic_load_n(&r->op, __ATOMIC_ACQUIRE);
	if (!op)
		return 0; /* (being written) */
	uint32_t k = r->hash & 1023u;
	const char *name = g_ft_names[k].hash == r->hash ? g_ft_names[k].name :
							   "?";
	snprintf(
		out, n,
		"[file] %llu.%03llu s thread %x %s %s at %lld, %lld bytes, %.2f ms",
		(unsigned long long)(r->at_us / 1000000u),
		(unsigned long long)(r->at_us / 1000u % 1000u), r->thread,
		op == 'o' ? "open" :
		op == 'r' ? "read" :
		op == 'w' ? "write" :
			    "close",
		name, (long long)r->off, (long long)r->n, (double)r->us * 1e-3);
	r->op = 0;
	__atomic_store_n(&g_ft_tail, t + 1, __ATOMIC_RELEASE);
	return 1;
}

int plat_read_report(char *out, size_t n)
{
	if (g_read_prof <= 0)
		return 0;
	static const char *names[4] = { "under 4 KB", "4-64 KB", "64 KB-1 MB",
					"1 MB and over" };
	int o = snprintf(out, n, "reads:");
	for (int b = 0; b < 4; ++b) {
		uint64_t c =
			__atomic_exchange_n(&g_rd_n[b], 0, __ATOMIC_RELAXED);
		uint64_t by = __atomic_exchange_n(&g_rd_bytes[b], 0,
						  __ATOMIC_RELAXED);
		uint64_t ns =
			__atomic_exchange_n(&g_rd_ns[b], 0, __ATOMIC_RELAXED);
		if (c && o < (int)n)
			o += snprintf(
				out + o, n - (size_t)o,
				" %s %llu (%.1f MB, %.0f ms, %.2f ms each);",
				names[b], (unsigned long long)c,
				(double)by / 1048576.0, (double)ns * 1e-6,
				(double)ns * 1e-6 / (double)c);
	}
	uint64_t an = __atomic_exchange_n(&g_rd_again_n, 0, __ATOMIC_RELAXED);
	uint64_t ab =
		__atomic_exchange_n(&g_rd_again_bytes, 0, __ATOMIC_RELAXED);
	uint64_t ans = __atomic_exchange_n(&g_rd_again_ns, 0, __ATOMIC_RELAXED);
	if (o < (int)n)
		snprintf(out + o, n - (size_t)o,
			 " read before: %llu (%.1f MB, %.0f ms)",
			 (unsigned long long)an, (double)ab / 1048576.0,
			 (double)ans * 1e-6);
	return 1;
}
#endif

#if defined(__SWITCH__)
/* The game's DATs through a block cache (PLAT_CACHED: k32_io.c's read-only opens of them). On the Switch's card a read
 * costs ~1 ms however small (a request to the file system service), and in a crowd the game reads 100-400 times in
 * 10 s, under 64 KB mostly and 40-60% of them a file, offset and size read before. Reads under 256 KB go through 64 KB
 * blocks, the last 32 MB of them kept (4-way sets, least recently used out); bigger ones go to the card as they are.
 * The DATs are never written while the game runs (k32_io.c opens them so only read-only), so a block stays good. */
#define BC_BLOCK 65536u
#define BC_WAYS 4u
#define BC_SETS 128u /* 512 blocks: 32 MB */
#define BC_DIRECT (256u * 1024u)

typedef struct BcBlock {
	uint64_t path,
		block; /* path: the file's FNV-1a 64 (case folded); 0 empty */
	uint32_t len; /* < BC_BLOCK only for a file's last */
	uint64_t used;
	uint8_t *data;
} BcBlock;

static BcBlock g_bc[BC_SETS][BC_WAYS];
static pthread_mutex_t g_bc_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_bc_tick;

static uint64_t path_hash64(const char *p)
{
	uint64_t h = 1469598103934665603ull;
	for (; *p; ++p)
		h = (h ^ (uint8_t)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p)) *
		    1099511628211ull;
	return h ? h : 1;
}

/* a block's bytes into out (at most len), from the cache or the card; its length, or -1 */
static int64_t bc_block(PlatFile *f, uint64_t block, uint8_t *out)
{
	unsigned set =
		(unsigned)((f->path64 ^ (block * 0x9E3779B97F4A7C15ull)) >> 7) %
		BC_SETS;
	pthread_mutex_lock(&g_bc_mu);
	for (unsigned w = 0; w < BC_WAYS; ++w) {
		BcBlock *b = &g_bc[set][w];
		if (b->path == f->path64 && b->block == block && b->data) {
			b->used = ++g_bc_tick;
			uint32_t len = b->len;
			memcpy(out, b->data, len);
			pthread_mutex_unlock(&g_bc_mu);
			return len;
		}
	}
	pthread_mutex_unlock(&g_bc_mu);
	/* a miss: from the card, outside the cache's lock */
	ssize_t r;
	if (lseek(f->fd, (off_t)(block * BC_BLOCK), SEEK_SET) < 0)
		return -1;
	do
		r = read(f->fd, out, BC_BLOCK);
	while (r < 0 && errno == EINTR);
	if (r < 0)
		return -1;
	pthread_mutex_lock(&g_bc_mu);
	BcBlock *victim = &g_bc[set][0];
	for (unsigned w = 0; w < BC_WAYS; ++w) {
		BcBlock *b = &g_bc[set][w];
		if (b->path == f->path64 && b->block == block) {
			victim = b; /* (another thread read it meanwhile) */
			break;
		}
		if (!b->data || b->used < victim->used)
			victim = b;
	}
	if (!victim->data)
		victim->data = (uint8_t *)malloc(BC_BLOCK);
	if (victim->data) {
		memcpy(victim->data, out, (size_t)r);
		victim->path = f->path64, victim->block = block,
		victim->len = (uint32_t)r, victim->used = ++g_bc_tick;
	}
	pthread_mutex_unlock(&g_bc_mu);
	return r;
}

/*
 * Read a cached file at its position through the blocks, then move the position
 * past what was read.
 */
static int64_t bc_read(PlatFile *f, void *buf, uint32_t n)
{
	off_t pos = lseek(f->fd, 0, SEEK_CUR);
	if (pos < 0)
		return -1;
	if (n >= BC_DIRECT) {
		ssize_t r;
		do
			r = read(f->fd, buf, n);
		while (r < 0 && errno == EINTR);
		return r;
	}
	static __thread uint8_t *tmp;
	if (!tmp && !(tmp = (uint8_t *)malloc(BC_BLOCK)))
		return -1;
	uint64_t done = 0;
	while (done < n) {
		uint64_t at = (uint64_t)pos + done, block = at / BC_BLOCK,
			 in = at % BC_BLOCK;
		int64_t len = bc_block(f, block, tmp);
		if (len < 0) {
			if (!done)
				return -1;
			break;
		}
		if ((uint64_t)len <= in)
			break; /* the end of the file */
		uint64_t take = (uint64_t)len - in;
		if (take > n - done)
			take = n - done;
		memcpy((uint8_t *)buf + done, tmp + in, (size_t)take);
		done += take;
		if ((uint64_t)len < BC_BLOCK)
			break;
	}
	lseek(f->fd, pos + (off_t)done, SEEK_SET);
	return (int64_t)done;
}
#endif

#if defined(FFXI_WII) || defined(FFXI_FLAT_GUEST)
/*
 * FFXI_FILE_TRACE=<file>: every path opened, once, appended to <file>. It
 * lists the game files a run reads, which are the ones the SD card needs.
 */
static void file_trace(const char *path)
{
	static int on = -1;
	static FILE *out;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static char **seen;
	static size_t nseen, cap;
	size_t i = 0;

	if (on == 0)
		return;
	pthread_mutex_lock(&lock);
	if (on < 0) {
		const char *t = getenv("FFXI_FILE_TRACE");

		out = t && *t ? fopen(t, "a") : NULL;
		on = out != NULL;
	}
	if (!out)
		goto done;
	while (i < nseen && strcmp(seen[i], path))
		++i;
	if (i < nseen)
		goto done;
	if (nseen == cap) {
		size_t ncap = cap ? cap * 2 : 256;
		char **n = (char **)realloc(seen, ncap * sizeof(*n));

		if (!n)
			goto done;
		seen = n;
		cap = ncap;
	}
	seen[nseen] = strdup(path);
	if (seen[nseen])
		++nseen;
	fprintf(out, "%s\n", path);
	fflush(out);
done:
	pthread_mutex_unlock(&lock);
}
#endif
#ifdef FFXI_WII
/*
 * Log a file the game could not open, with its error, once per path. Missing
 * DATs on the card otherwise fail silently. The first 200 paths are logged,
 * then every 100th. FFXI_WII_OPENLOG=0 turns this off.
 */
#define OPEN_SEEN 1024u
static void open_failed_note(const char *path, int flags, int err)
{
	static int on = -1;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static uint32_t seen[OPEN_SEEN], nseen, failed;
	uint32_t h = 2166136261u;
	int fresh = 1;

	if (on < 0) {
		const char *e = getenv("FFXI_WII_OPENLOG");

		on = !(e && e[0] == '0');
	}
	if (!on)
		return;
	for (const unsigned char *c = (const unsigned char *)path; *c; ++c)
		h = (h ^ *c) * 16777619u;
	h |= 1u; /* 0 marks an empty slot */
	pthread_mutex_lock(&lock);
	if (nseen < OPEN_SEEN * 3u / 4u) {
		uint32_t i = h & (OPEN_SEEN - 1u);

		while (seen[i] && seen[i] != h)
			i = (i + 1u) & (OPEN_SEEN - 1u);
		fresh = !seen[i];
		if (fresh) {
			seen[i] = h;
			++nseen;
		}
	}
	uint32_t k = fresh ? ++failed : 0u;

	pthread_mutex_unlock(&lock);
	if (!k || (k > 200u && k % 100u))
		return;
	xi_logf("[file] CreateFile failed (path %u): %s (%s, errno %d; for %s)",
		(unsigned int)k, path, strerror(err), err,
		(flags & PLAT_WRITE) ? "writing" : "reading");
}

/* plat_wii_file_stats. Every thread adds to these, so atomically. */
static uint32_t g_wf_opens, g_wf_open_us, g_wf_reads, g_wf_read_bytes,
	g_wf_read_us, g_wf_copy_us;
static uint32_t g_wf_d_opens, g_wf_d_reads, g_wf_d_bytes, g_wf_d_us,
	g_wf_d_copy_us, g_wf_d_failed;
static uint32_t g_wf_l_reads, g_wf_l_bytes, g_wf_l_us;

static inline uint32_t wf_us(uint64_t t0)
{
	return (uint32_t)((rt_monotonic_ns() - t0) / 1000u);
}

#define WF_LOAD(v) __atomic_load_n(&(v), __ATOMIC_RELAXED)
void plat_wii_file_stats(struct PlatWiiFileStats *out)
{
	out->opens = WF_LOAD(g_wf_opens);
	out->open_us = WF_LOAD(g_wf_open_us);
	out->reads = WF_LOAD(g_wf_reads);
	out->read_bytes = WF_LOAD(g_wf_read_bytes);
	out->read_us = WF_LOAD(g_wf_read_us);
	out->copy_us = WF_LOAD(g_wf_copy_us);
	out->direct_opens = WF_LOAD(g_wf_d_opens);
	out->direct_reads = WF_LOAD(g_wf_d_reads);
	out->direct_bytes = WF_LOAD(g_wf_d_bytes);
	out->direct_us = WF_LOAD(g_wf_d_us);
	out->direct_copy_us = WF_LOAD(g_wf_d_copy_us);
	out->direct_failed = WF_LOAD(g_wf_d_failed);
	out->libfat_reads = WF_LOAD(g_wf_l_reads);
	out->libfat_bytes = WF_LOAD(g_wf_l_bytes);
	out->libfat_us = WF_LOAD(g_wf_l_us);
}

/*
 * DATs read sector-direct (dat_direct.h): the ops, and a pool of host buffers
 * for reads into guest memory. g_direct_lock guards the pool, the list of DATs
 * opened for writing, and each direct file's pos and direct_off. It is held
 * for a few instructions only, never across a transfer or a park point.
 */
#define DIRECT_POOL_MAX 8u
static const struct PlatWiiDirect *g_direct;
static uint32_t g_direct_bounce = 256u << 10, g_direct_n = 2;
static unsigned char *g_direct_pool[DIRECT_POOL_MAX];
static uint32_t g_direct_busy; /* bit i: g_direct_pool[i] in use */
static pthread_mutex_t g_direct_lock = PTHREAD_MUTEX_INITIALIZER;
static struct DatWritten g_dat_written;

void plat_wii_direct_set(const struct PlatWiiDirect *ops, uint32_t bounce_kb,
			 uint32_t bounces)
{
	if (bounce_kb < 32u)
		bounce_kb = 32u;
	if (bounce_kb > 2048u)
		bounce_kb = 2048u;
	g_direct_bounce = bounce_kb << 10;
	g_direct_n = bounces > DIRECT_POOL_MAX ? DIRECT_POOL_MAX : bounces;
	g_direct = ops;
}

/* A pool buffer, made on first use, or -1 if none is free. */
static int direct_claim(void)
{
	int got = -1;

	pthread_mutex_lock(&g_direct_lock);
	for (uint32_t i = 0; i < g_direct_n && got < 0; ++i) {
		if (g_direct_busy & (1u << i))
			continue;
		if (!g_direct_pool[i])
			g_direct_pool[i] =
				(unsigned char *)memalign(32, g_direct_bounce);
		if (g_direct_pool[i]) {
			g_direct_busy |= 1u << i;
			got = (int)i;
		}
	}
	pthread_mutex_unlock(&g_direct_lock);
	return got;
}

static void direct_release(int i)
{
	pthread_mutex_lock(&g_direct_lock);
	g_direct_busy &= ~(1u << i);
	pthread_mutex_unlock(&g_direct_lock);
}

/*
 * A DAT opened read-only goes on xiwl's read-only fixed handle and is read
 * sector-direct. Returns NULL to open it through libfat instead. A DAT once
 * opened for writing is never read direct again.
 */
static PlatFile *direct_open(const char *path, int o, uint64_t t_open)
{
	int written = 0;

	if (!g_direct)
		return NULL;
	if (o != O_RDONLY) {
		if (dat_is_dat(path)) {
			pthread_mutex_lock(&g_direct_lock);
			dat_written_add(&g_dat_written, dat_path_hash(path));
			pthread_mutex_unlock(&g_direct_lock);
		}
		return NULL;
	}
	if (!dat_direct_path_ok(path))
		return NULL;
	pthread_mutex_lock(&g_direct_lock);
	written = dat_written_has(&g_dat_written, dat_path_hash(path));
	pthread_mutex_unlock(&g_direct_lock);
	if (written)
		return NULL;

	int dfd = -1;
	uint64_t dsize = 0;
	void *h = WF(g_direct->open(path, &dfd, &dsize));

	if (!h)
		return NULL;
	plat_atomic_add32(&g_wf_opens, 1);
	plat_atomic_add32(&g_wf_d_opens, 1);
	plat_atomic_add32(&g_wf_open_us, wf_us(t_open));
	PlatFile *f = (PlatFile *)calloc(1, sizeof(*f));

	f->fd = dfd;
	f->direct = h;
	f->size = dsize;
	f->dhash = dat_path_hash(path);
	t_error = PLAT_OK;
	file_trace(path);
	return f;
}

/*
 * A read through libfat from fd's position. Guest memory goes through a host
 * buffer. counted: a direct read that fell back, already in the totals.
 */
static int64_t fd_read(PlatFile *f, void *buf, uint32_t n, int counted)
{
	ssize_t r;
	uint64_t t0;
	uint32_t us;

	if (!counted)
		plat_atomic_add32(&g_wf_reads, 1);
	plat_atomic_add32(&g_wf_l_reads, 1);
	if ((uintptr_t)buf >= XI_MMU_WINDOW) {
		t0 = rt_monotonic_ns();
		WF_IN();
		do
			r = read(f->fd, buf, n);
		while (r < 0 && errno == EINTR);
		WF_OUT();
		us = wf_us(t0);
		plat_atomic_add32(&g_wf_read_us, us);
		plat_atomic_add32(&g_wf_l_us, us);
		if (r < 0) {
			set_error(NULL);
			return r;
		}
		plat_atomic_add32(&g_wf_read_bytes, (uint32_t)r);
		plat_atomic_add32(&g_wf_l_bytes, (uint32_t)r);
		return r;
	}

	unsigned char *bounce = bounce_take(&t_bounce_read);
	int64_t done = 0;

	if (!bounce) {
		t_error = PLAT_FAILED;
		return -1;
	}
	while ((uint32_t)done < n) {
		uint32_t want = n - (uint32_t)done;

		if (want > BOUNCE_BYTES)
			want = BOUNCE_BYTES;
		/* A zone's read spends most of its time here. */
		if (done)
			EXIT_POINT();
		t0 = rt_monotonic_ns();
		r = WF(read(f->fd, bounce, want));
		us = wf_us(t0);
		plat_atomic_add32(&g_wf_read_us, us);
		plat_atomic_add32(&g_wf_l_us, us);
		if (r < 0) {
			set_error(NULL);
			bounce_give(bounce);
			return done ? done : -1;
		}
		/* The guest pages fault in this copy. */
		t0 = rt_monotonic_ns();
		memcpy((unsigned char *)buf + done, bounce, (size_t)r);
		plat_atomic_add32(&g_wf_copy_us, wf_us(t0));
		plat_atomic_add32(&g_wf_read_bytes, (uint32_t)r);
		plat_atomic_add32(&g_wf_l_bytes, (uint32_t)r);
		done += r;
		if ((uint32_t)r < want)
			break;
	}
	bounce_give(bounce);
	return done;
}

/* Read whole sectors through a host buffer into guest memory. */
static uint32_t direct_read_bounced(PlatFile *f, uint64_t start, void *buf,
				    uint32_t n)
{
	int slot = direct_claim();
	unsigned char *bounce = slot >= 0 ? g_direct_pool[slot] :
					    bounce_take(&t_bounce_small);
	uint32_t size = slot >= 0 ? g_direct_bounce : BOUNCE_BYTES;
	uint32_t done = 0;

	if (!bounce)
		return 0; /* libfat has its own buffer */
	while (done < n) {
		/* A parked thread keeps the buffer. The exit needs none. */
		if (done)
			EXIT_POINT();
		struct DatChunk c = dat_chunk(start + done, n - done, size);
		uint64_t t0 = rt_monotonic_ns();
		int ok = WF(g_direct->read(f->direct, c.at, bounce, c.span, 1));
		uint32_t us = wf_us(t0);

		plat_atomic_add32(&g_wf_read_us, us);
		plat_atomic_add32(&g_wf_d_us, us);
		if (!ok)
			break;
		t0 = rt_monotonic_ns();
		memcpy((unsigned char *)buf + done, bounce + c.skip, c.take);
		us = wf_us(t0);
		plat_atomic_add32(&g_wf_copy_us, us);
		plat_atomic_add32(&g_wf_d_copy_us, us);
		done += c.take;
	}
	if (slot >= 0)
		direct_release(slot);
	else
		bounce_give(bounce);
	return done;
}

/*
 * A sector-direct DAT read. The span is taken from the position under the
 * lock first, so two threads on one handle each get their own span, as
 * Windows serialises a synchronous handle's reads. A failed read, or a
 * writer's open of the same file, turns the handle to libfat for good.
 */
static int64_t direct_read(PlatFile *f, void *buf, uint32_t n)
{
	uint32_t done = 0;

	pthread_mutex_lock(&g_direct_lock);
	if (f->pos >= f->size || !n) {
		pthread_mutex_unlock(&g_direct_lock);
		t_error = PLAT_OK;
		return 0;
	}
	if ((uint64_t)n > f->size - f->pos)
		n = (uint32_t)(f->size - f->pos);
	uint64_t start = f->pos;

	f->pos = start + n;
	if (!f->direct_off && dat_written_has(&g_dat_written, f->dhash))
		f->direct_off = 1;
	int straight = !f->direct_off;

	pthread_mutex_unlock(&g_direct_lock);

	if (straight) {
		plat_atomic_add32(&g_wf_reads, 1);
		plat_atomic_add32(&g_wf_d_reads, 1);
		if ((uintptr_t)buf >= XI_MMU_WINDOW) {
			uint64_t t0 = rt_monotonic_ns();
			int ok =
				WF(g_direct->read(f->direct, start, buf, n, 0));
			uint32_t us = wf_us(t0);

			plat_atomic_add32(&g_wf_read_us, us);
			plat_atomic_add32(&g_wf_d_us, us);
			if (ok)
				done = n;
		} else {
			done = direct_read_bounced(f, start, buf, n);
		}
		plat_atomic_add32(&g_wf_read_bytes, done);
		plat_atomic_add32(&g_wf_d_bytes, done);
		if (done < n) {
			plat_atomic_add32(&g_wf_d_failed, 1);
			pthread_mutex_lock(&g_direct_lock);
			f->direct_off = 1;
			pthread_mutex_unlock(&g_direct_lock);
		}
	}
	if (done < n) {
		/* The rest through libfat, from where the direct read ended. */
		off_t at = (off_t)(start + done);
		int64_t r = -1;

		if (WF(lseek(f->fd, at, SEEK_SET)) != at)
			set_error(NULL);
		else
			r = fd_read(f, (unsigned char *)buf + done, n - done,
				    straight);
		if (r > 0)
			done += (uint32_t)r;
		if (done < n) {
			pthread_mutex_lock(&g_direct_lock);
			/* If nothing seeked, leave pos where the read ended. */
			if (f->pos == start + n)
				f->pos = start + done;
			pthread_mutex_unlock(&g_direct_lock);
		}
		if (!done && r < 0)
			return -1;
	}
	t_error = PLAT_OK;
	return done;
}

static int64_t wii_file_write(PlatFile *f, const void *buf, uint32_t n)
{
	ssize_t r;

	if ((uintptr_t)buf >= XI_MMU_WINDOW) {
		WF_IN();
		do
			r = write(f->fd, buf, n);
		while (r < 0 && errno == EINTR);
		WF_OUT();
		if (r < 0)
			set_error(NULL);
		return r;
	}

	unsigned char *bounce = bounce_take(&t_bounce_write);
	int64_t done = 0;

	if (!bounce) {
		t_error = PLAT_FAILED;
		return -1;
	}
	while ((uint32_t)done < n) {
		uint32_t want = n - (uint32_t)done;

		if (want > BOUNCE_BYTES)
			want = BOUNCE_BYTES;
		if (done)
			EXIT_POINT();
		memcpy(bounce, (const unsigned char *)buf + done, want);
		r = WF(write(f->fd, bounce, want));
		if (r < 0) {
			set_error(NULL);
			bounce_give(bounce);
			return done ? done : -1;
		}
		done += r;
		if ((uint32_t)r < want)
			break;
	}
	bounce_give(bounce);
	return done;
}
#endif
PlatFile *plat_file_open(const char *path, int flags)
{
#if defined(__SWITCH__)
	uint64_t open_t0 = rt_monotonic_ns(); /* (FFXI_FILE_TRACE) */
#endif
#if defined(__EMSCRIPTEN__)
	if (HTTP(path)) {
		int64_t size;
		int dir;
		if (!httpfs_stat(path, &size, &dir)) {
			t_error = (flags & PLAT_CREATE) ? PLAT_ACCESS :
							  PLAT_NOT_FOUND;
			return NULL;
		}
		HttpFile *h =
			(flags & (PLAT_WRITE | PLAT_TRUNCATE | PLAT_EXCL)) ||
					dir ?
				NULL :
				httpfs_open(path);
		if (!h) {
			t_error = PLAT_ACCESS;
			return NULL;
		}
		PlatFile *f = (PlatFile *)calloc(1, sizeof *f);
		f->fd = -1, f->h = h;
		t_error = PLAT_OK;
		return f;
	}
#endif
	int rw = (flags & PLAT_READ) && (flags & PLAT_WRITE) ? O_RDWR :
		 (flags & PLAT_WRITE)			     ? O_WRONLY :
							       O_RDONLY;
	int o = rw | ((flags & PLAT_CREATE) ? O_CREAT : 0) |
		((flags & PLAT_EXCL) ? O_CREAT | O_EXCL : 0) |
		((flags & PLAT_TRUNCATE) ? O_TRUNC : 0);
#ifdef FFXI_WII
	EXIT_POINT();
	uint64_t t_open = rt_monotonic_ns();
	PlatFile *df = direct_open(path, o, t_open);

	if (df)
		return df;
	/* Counted until the fstat below is done. */
	WF_IN();
#endif
	int fd = open(path, o | O_CLOEXEC, 0644);
#ifdef FFXI_WII
	plat_atomic_add32(&g_wf_opens, 1);
	plat_atomic_add32(&g_wf_open_us, wf_us(t_open));
	if (fd < 0) {
		int err = errno;

		WF_OUT();
		set_error(path);
		open_failed_note(path, flags, err);
		return NULL;
	}
#endif
	if (fd < 0) {
		set_error(path);
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) == 0 &&
	    S_ISDIR(st.st_mode)) /* CreateFile does not open directories */
	{
		close(fd);
#ifdef FFXI_WII
		WF_OUT();
#endif
		t_error = PLAT_ACCESS;
		return NULL;
	}
#ifdef FFXI_WII
	WF_OUT();
#endif
	PlatFile *f = (PlatFile *)calloc(1, sizeof *f);
	f->fd = fd;
#ifdef FFXI_WII
	if (flags & (PLAT_WRITE | PLAT_TRUNCATE)) {
		f->writing = 1;
		plat_atomic_add32(&g_wf_writing, 1u);
	}
#endif
#if defined(__SWITCH__)
	if (g_read_prof < 0) {
		const char *e = getenv("FFXI_PROFILE");
		g_read_prof = e && *e && *e != '0';
	}
	if (g_read_prof)
		f->path_hash = path_hash(path);
	if ((flags & PLAT_CACHED) && !(flags & PLAT_WRITE))
		f->path64 = path_hash64(path);
	if (g_read_prof > 0 && ft_on())
		ft_name(f->path_hash, path),
			ft_note('o', f->path_hash, (flags & PLAT_WRITE) ? 1 : 0,
				0, open_t0, rt_monotonic_ns());
#endif
#if defined(FFXI_WII) || defined(FFXI_FLAT_GUEST)
	file_trace(path);
#endif
	t_error = PLAT_OK;
	return f;
}

int64_t plat_file_read(PlatFile *f, void *buf, uint32_t n)
{
#ifdef FFXI_WII
	EXIT_POINT();
	if (f->direct)
		return direct_read(f, buf, n);
	return fd_read(f, buf, n, 0);
#else
#if defined(__EMSCRIPTEN__)
	if (f->h) {
		int64_t r = httpfs_read(f->h, buf, n);
		if (r < 0)
			t_error = PLAT_FAILED;
		return r;
	}
#endif
	ssize_t r;
#if defined(__SWITCH__)
	int64_t off = g_read_prof > 0 ? (int64_t)lseek(f->fd, 0, SEEK_CUR) : 0;
	uint64_t t0 = g_read_prof > 0 ? rt_monotonic_ns() : 0;
#endif
#if defined(__SWITCH__)
	if (f->path64)
		r = (ssize_t)bc_read(f, buf, n);
	else
#endif
		do
			r = read(f->fd, buf, n);
		while (r < 0 && errno == EINTR);
	if (r < 0)
		set_error(NULL);
#if defined(__SWITCH__)
	if (g_read_prof > 0) {
		uint64_t t1 = rt_monotonic_ns();
		read_note(f, off, r, t1 - t0);
		if (ft_on())
			ft_note('r', f->path_hash, off, r, t0, t1);
	}
#endif
	return r;
#endif
}

int64_t plat_file_write(PlatFile *f, const void *buf, uint32_t n)
{
#ifdef FFXI_WII
	EXIT_POINT();
#endif
	if (f->h) {
		t_error = PLAT_ACCESS;
		return -1;
	}
#ifdef FFXI_WII
	return wii_file_write(f, buf, n);
#else
	ssize_t r;
#if defined(__SWITCH__)
	uint64_t t0 = g_read_prof > 0 && ft_on() ? rt_monotonic_ns() : 0;
	int64_t off = t0 ? (int64_t)lseek(f->fd, 0, SEEK_CUR) : 0;
#endif
	do
		r = write(f->fd, buf, n);
	while (r < 0 && errno == EINTR);
	if (r < 0)
		set_error(NULL);
#if defined(__SWITCH__)
	if (t0)
		ft_note('w', f->path_hash, off, r, t0, rt_monotonic_ns());
#endif
	return r;
#endif
}

int64_t plat_file_seek(PlatFile *f, int64_t offset, int whence)
{
#if defined(__EMSCRIPTEN__)
	if (f->h)
		return httpfs_seek(f->h, offset, whence);
#endif
#ifdef FFXI_WII
	/* A direct file keeps its own position. */
	if (f->direct) {
		pthread_mutex_lock(&g_direct_lock);
		int64_t at = (whence == 1 ? (int64_t)f->pos :
			      whence == 2 ? (int64_t)f->size :
					    0) +
			     offset;
		if (at >= 0)
			f->pos = (uint64_t)at;
		pthread_mutex_unlock(&g_direct_lock);
		if (at < 0)
			t_error = PLAT_FAILED;
		return at < 0 ? -1 : at;
	}
#endif
	off_t r = lseek(f->fd, (off_t)offset,
			whence == 1 ? SEEK_CUR :
			whence == 2 ? SEEK_END :
				      SEEK_SET);
	if (r < 0)
		set_error(NULL);
	return r;
}

int64_t plat_file_size(PlatFile *f)
{
#if defined(__EMSCRIPTEN__)
	if (f->h)
		return httpfs_size(f->h);
#endif
	struct stat st;
	return fstat(f->fd, &st) == 0 ? (int64_t)st.st_size : -1;
}

int plat_file_truncate(PlatFile *f)
{
	if (f->h)
		return 0;
#ifdef FFXI_WII
	off_t at = WF_CALL(lseek(f->fd, 0, SEEK_CUR));

	return at >= 0 && WF(ftruncate(f->fd, at)) == 0;
#else
	off_t at = lseek(f->fd, 0, SEEK_CUR);
	return at >= 0 && ftruncate(f->fd, at) == 0;
#endif
}

int plat_file_flush(PlatFile *f)
{
	if (f->h)
		return 1;
#ifdef FFXI_WII
	return WF_CALL(fsync(f->fd)) == 0;
#else
	return fsync(f->fd) == 0;
#endif
}

void plat_file_close(PlatFile *f)
{
#if defined(__SWITCH__)
	uint64_t t0 = g_read_prof > 0 && ft_on() ? rt_monotonic_ns() : 0;
#endif
#ifdef FFXI_WII
	/* No park point: a file open for writing must be closed to be kept. */
	WF_IN();
	if (f->direct)
		g_direct->close(f->direct); /* closes fd too */
	else
		close(f->fd);
	WF_OUT();
	if (f->writing)
		plat_atomic_add32(&g_wf_writing, ~0u);
#else
#if defined(__EMSCRIPTEN__)
	if (f->h)
		httpfs_close(f->h);
	else
#endif
		close(f->fd);
#endif
#if defined(__SWITCH__)
	if (t0)
		ft_note('c', f->path_hash, 0, 0, t0, rt_monotonic_ns());
#endif
	free(f);
}

static uint64_t ts_ms(struct timespec t)
{
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

int plat_stat(const char *path, PlatStat *st)
{
#if defined(__EMSCRIPTEN__)
	if (HTTP(path)) {
		int64_t size;
		int dir;
		if (!httpfs_stat(path, &size, &dir)) {
			t_error = PLAT_NOT_FOUND;
			return 0;
		}
		memset(st, 0, sizeof *st);
		st->is_dir = dir, st->readonly = 1, st->size = (uint64_t)size;
		return 1;
	}
#endif
	struct stat s;
#ifdef FFXI_WII
	if (WF_CALL(stat(path, &s)) != 0) {
		set_error(path);
		return 0;
	}
	st->is_dir = S_ISDIR(s.st_mode);
	st->readonly = WF(access(path, W_OK)) != 0;
#else
	if (stat(path, &s) != 0) {
		set_error(path);
		return 0;
	}
	st->is_dir = S_ISDIR(s.st_mode);
	st->readonly = access(path, W_OK) != 0;
#endif
	st->size = (uint64_t)s.st_size;
#if defined(__APPLE__)
	st->ctime_ms = ts_ms(s.st_birthtimespec);
	st->atime_ms = ts_ms(s.st_atimespec);
	st->mtime_ms = ts_ms(s.st_mtimespec);
#else
	st->ctime_ms = ts_ms(s.st_ctim);
	st->atime_ms = ts_ms(s.st_atim);
	st->mtime_ms = ts_ms(s.st_mtim);
#endif
	return 1;
}

int plat_mkdir(const char *path)
{
	if (HTTP(path)) {
		t_error = PLAT_ACCESS;
		return 0;
	}
#ifdef FFXI_WII
	if (WF_CALL(mkdir(path, 0755)) == 0)
#else
	if (mkdir(path, 0755) == 0)
#endif
		return 1;
	set_error(path);
	return 0;
}

int plat_rmdir(const char *path)
{
	if (HTTP(path)) {
		t_error = PLAT_ACCESS;
		return 0;
	}
#ifdef FFXI_WII
	if (WF_CALL(rmdir(path)) == 0)
#else
	if (rmdir(path) == 0)
#endif
		return 1;
	set_error(path);
	return 0;
}

int plat_unlink(const char *path)
{
	if (HTTP(path)) {
		t_error = PLAT_ACCESS;
		return 0;
	}
#ifdef FFXI_WII
	if (WF_CALL(unlink(path)) == 0)
#else
	if (unlink(path) == 0)
#endif
		return 1;
	set_error(path);
	return 0;
}

int plat_rename(const char *from, const char *to)
{
	if (HTTP(from) || HTTP(to)) {
		t_error = PLAT_ACCESS;
		return 0;
	}
#ifdef FFXI_WII
	if (WF_CALL(rename(from, to)) == 0)
#else
	if (rename(from, to) == 0)
#endif
		return 1;
	set_error(from);
	return 0;
}

struct PlatDir {
	DIR *d;
	HttpDir *h;
};

PlatDir *plat_dir_open(const char *path)
{
#if defined(__EMSCRIPTEN__)
	if (HTTP(path)) {
		HttpDir *h = httpfs_dir_open(path);
		if (!h) {
			t_error = PLAT_PATH_NOT_FOUND;
			return NULL;
		}
		PlatDir *p = (PlatDir *)calloc(1, sizeof *p);
		p->h = h;
		return p;
	}
#endif
#ifdef FFXI_WII
	DIR *d = WF_CALL(opendir(path));
#else
	DIR *d = opendir(path);
#endif
	if (!d) {
		set_error(path);
		return NULL;
	}
	PlatDir *p = (PlatDir *)calloc(1, sizeof *p);
	p->d = d;
	return p;
}

const char *plat_dir_next(PlatDir *d)
{
#if defined(__EMSCRIPTEN__)
	if (d->h)
		return httpfs_dir_next(d->h);
#endif
#ifdef FFXI_WII
	for (struct dirent *e; (e = WF_CALL(readdir(d->d)));)
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			return e->d_name;
#else
	for (struct dirent *e; (e = readdir(d->d));)
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			return e->d_name;
#endif
	return NULL;
}

void plat_dir_close(PlatDir *d)
{
#ifdef FFXI_WII
	WF(closedir(d->d));
#else
#if defined(__EMSCRIPTEN__)
	if (d->h)
		httpfs_dir_close(d->h);
	else
#endif
		closedir(d->d);
#endif
	free(d);
}

/* --- time and memory ------------------------------------------------------------------------------- */
void plat_split_time(uint64_t ms, int local, PlatTime *t)
{
	time_t s = (time_t)(ms / 1000);
	struct tm tm;
	if (local)
		localtime_r(&s, &tm);
	else
		gmtime_r(&s, &tm);
	t->year = tm.tm_year + 1900;
	t->month = tm.tm_mon + 1;
	t->day_of_week = tm.tm_wday;
	t->day = tm.tm_mday;
	t->hour = tm.tm_hour;
	t->minute = tm.tm_min;
	t->second = tm.tm_sec;
	t->ms = (int)(ms % 1000);
}

int32_t plat_utc_bias_minutes(void)
{
	time_t now = time(NULL);
	struct tm tm;
	localtime_r(&now, &tm);
#if defined(__SWITCH__)
	/*
	 * newlib's struct tm has no tm_gmtoff. UTC time read back as local time
	 * is now - offset.
	 */
	struct tm utc;
	gmtime_r(&now, &utc);
	utc.tm_isdst = tm.tm_isdst;
	return (int32_t)((mktime(&utc) - now) / 60);
#elif defined(FFXI_WII)
	/* newlib's struct tm has no tm_gmtoff, as on the Switch. */
	struct tm gm;

	gmtime_r(&now, &gm);
	gm.tm_isdst = tm.tm_isdst;
	return (int32_t)((mktime(&gm) - now) / 60);
#else
	return (int32_t)(-tm.tm_gmtoff / 60); /* Win32: UTC = local + bias */
#endif
}

void plat_memory(uint64_t *total, uint64_t *avail)
{
#if defined(__APPLE__)
	uint64_t mem = 0;
	size_t len = sizeof mem;
	sysctlbyname("hw.memsize", &mem, &len, NULL, 0);
	*total = mem;
	*avail = mem /
		 2; /* the guest only uses this for a "memory load" figure */
#elif defined(__EMSCRIPTEN__)
	*total = 4ull << 30; /* wasm32's whole memory */
	*avail = *total - emscripten_get_heap_size();
#elif defined(__SWITCH__)
	uint64_t used = 0;
	*total = 0;
	svcGetInfo(total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
	svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
	*avail = *total > used ? *total - used : 0;
#elif defined(FFXI_WII)
	/* The guest's frames are all the memory the game can use. */
	struct XiMmuStats s;

	xi_mmu_stats(&s);
	*total = (uint64_t)s.frames * XI_MMU_PAGE;
	*avail = (uint64_t)(s.frames - s.frames_used) * XI_MMU_PAGE;
#else
	struct sysinfo si;
	sysinfo(&si);
	*total = (uint64_t)si.totalram * si.mem_unit;
	*avail = (uint64_t)si.freeram * si.mem_unit;
#endif
}
