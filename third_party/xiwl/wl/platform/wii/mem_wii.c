// SPDX-License-Identifier: MIT
// Wii memory backend: claims the MEM1/MEM2 arenas for wl/platform/mem.c, the
// data-cache helpers for GPU/DMA buffers, and the heap lock. Only this directory may include
// <ogc/*.h>.
//
// MEM1: libogc's malloc (newlib sbrk), the XFBs and the libraries' own allocations grow from the
// arena lo; the budgeted heaps take the top of the arena, so the part below stays libogc's.
// MEM1_SYSTEM_LEAVE is the least it keeps (about 1.5 MiB of XFBs plus libc, libfat and wiiuse).
// MEM2: libogc already took its IOS heap below the arena lo and above the hi before main; the
// arena's hi is checked against the end IOS publishes (mem2_bounds). Of the rest, the drivers'
// reserve (mem_bats.h WL_MEM2_DRIVER_RESERVE, 168 KB: what lwbt, USB storage and the network carve
// from the arena's hi when they start) is held out of the claim and out of malloc's reach, and
// handed to the drivers just before WPAD starts (wl_platform_mem_drivers_open, input_wii.c): the
// SDK deducts the drivers' work area from MEM2's arena before the program sees it (man
// OSGetMEM2ArenaHi); libogc carves it lazily and its Bluetooth stack ignores a refusal
// (lwbt/physbusif.c). Switch "noreserve2": the whole arena claimed, as before. The budgets leave
// wl_mem's reserve free inside the claim.
// A limit (wl_platform_mem_region_limit) claims only the top of either arena: malloc keeps the
// rest, and spills from MEM1 into the bottom of MEM2 as it does without wl_mem.
// Claiming = shrinking the libogc arena (SYS_SetArena1Hi; MEM2's lo and hi put around the held
// reserve, mem_bats.h wl_mem2_claim_plan) so nothing else allocates there afterwards. A fixed claim
// (wl_platform_mem_claim_fixed) moves the arena's end past itself before the region is claimed:
// MEM2's lo up, MEM1's hi down.
#include <ogc/cache.h>
#include <ogc/irq.h>
#include <ogc/lwp.h>
#include <ogc/mutex.h>
#include <ogc/system.h>

#include <malloc.h>
#include <reent.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/thread.h>

#include "wl/base/hash.h"
#include "wl/base/endian.h"
#include "wl/platform/mem.h"
#include "wl/platform/mem_bats.h"
#include "wl/platform/mem_census.h"
#include "wl/platform/platform.h"
#include "wl/platform/wii/mem_wii.h"

#define MEM1_SYSTEM_LEAVE (4u * 1024u * 1024u) // the default; wl_platform_mem1_leave sets another
static size_t g_mem1_leave = MEM1_SYSTEM_LEAVE;
#define ALIGN 32u

static struct {
    bool claimed[2];
    size_t limit[2]; // 0 = the whole arena
    void *base[2];
    size_t size[2];
    mutex_t lock;
    bool lock_ready;
    bool noreserve2;   // switch "noreserve2": no drivers' reserve in MEM2
    bool mem2_checked; // IOS's MEM2 words read (mem2_bounds)
    WlIosLowMem ios;
    WlMem2Top mem2_top;
    WlMem2Claim mem2; // MEM2's split, once claimed
    bool mem2_held;   // the drivers' reserve still held
} g;

// MEM2's top against what IOS publishes in low memory (mem_bats.h; man OSGetMEM2ArenaHi: the
// drivers' reserved area "may change in the future"): read once, before MEM2's first claim. An
// arena reaching past IOS's end is lowered to it, so no heap, page table or loan overlaps IOS's
// work area.
static void mem2_bounds(void) {
    if (g.mem2_checked) {
        return;
    }
    g.mem2_checked = true;
    // (through the uncached view: IOS writes these words behind the processor's cache)
    const volatile uint32_t *w =
        (const volatile uint32_t *)(WL_IOS_LOWMEM_FIRST - 0x80000000u + 0xC0000000u);
    g.ios = (WlIosLowMem){w[0], w[1], w[2], w[3], w[4], w[6], w[7], w[8], w[10]};
    uint32_t hi = (uint32_t)(uintptr_t)SYS_GetArena2Hi();
    wl_mem2_top_check(&g.ios, hi, &g.mem2_top);
    if (g.mem2_top.verdict == WL_MEM2_TOP_LOWERED) {
        SYS_SetArena2Hi((void *)(uintptr_t)g.mem2_top.top);
        WL_LOG_E("MEM",
                 "MEM2: the arena reached %08x, past IOS's end for the program %08x (IOS %u): "
                 "lowered to it",
                 (unsigned)hi, (unsigned)g.mem2_top.top, (unsigned)(g.ios.ios >> 16));
    }
}

static void lock_init(void) {
    if (!g.lock_ready) {
        LWP_MutexInit(&g.lock, true); // recursive
        g.lock_ready = true;
    }
}

WlResult wl_platform_mem_region(WlMemRegion region, void **out_base, size_t *out_size) {
    if ((unsigned)region > WL_MEM2 || out_base == NULL || out_size == NULL) {
        return WL_ERR_ARG;
    }
    lock_init();
    if (!g.claimed[region]) {
        uintptr_t lo, hi;
        if (region == WL_MEM1) {
            lo = (uintptr_t)SYS_GetArena1Lo();
            hi = (uintptr_t)SYS_GetArena1Hi();
            lo += g_mem1_leave;
        } else {
            mem2_bounds();
            lo = (uintptr_t)SYS_GetArena2Lo();
            hi = (uintptr_t)SYS_GetArena2Hi();
        }
        lo = (lo + (ALIGN - 1)) & ~(uintptr_t)(ALIGN - 1);
        hi &= ~(uintptr_t)(ALIGN - 1);
        if (lo >= hi) {
            return WL_ERR_NOMEM;
        }
        if (region == WL_MEM1) {
            if (g.limit[region] != 0u && g.limit[region] < hi - lo) {
                lo = (hi - g.limit[region]) & ~(uintptr_t)(ALIGN - 1);
            }
            SYS_SetArena1Hi((void *)lo); // libogc keeps [arena lo, lo)
        } else {
            // all of it but the drivers' reserve, or the top `limit` bytes with the reserve under
            // them (libogc keeps [arena lo, reserve) for malloc's spill); the arena's hi at the
            // reserve's bottom holds it (mem_bats.h wl_mem2_claim_plan)
            WlMem2Claim c;
            uint32_t reserve = g.noreserve2 ? 0u : WL_MEM2_DRIVER_RESERVE;
            if (wl_mem2_claim_plan((uint32_t)lo, (uint32_t)hi, (uint32_t)g.limit[region], reserve,
                                   &c) != WL_OK) {
                return WL_ERR_NOMEM;
            }
            SYS_SetArena2Lo((void *)(uintptr_t)c.arena_lo);
            SYS_SetArena2Hi((void *)(uintptr_t)c.arena_hi);
            g.mem2 = c;
            g.mem2_held = c.held_hi > c.held_lo;
            lo = c.claim_lo;
            hi = c.claim_hi;
            if (g.mem2_held) {
                WL_LOG_I("MEM",
                         "MEM2: wl_mem's claim %08x-%08x; the drivers' reserve %u KB at %08x held "
                         "for them (noreserve2: none)",
                         (unsigned)c.claim_lo, (unsigned)c.claim_hi,
                         (unsigned)((c.held_hi - c.held_lo) >> 10), (unsigned)c.held_lo);
            } else if (reserve != 0u) {
                WL_LOG_W("MEM",
                         "MEM2: wl_mem's claim %08x-%08x leaves no room for the drivers' reserve",
                         (unsigned)c.claim_lo, (unsigned)c.claim_hi);
            }
        }
        g.base[region] = (void *)lo;
        g.size[region] = hi - lo;
        g.claimed[region] = true;
    }
    *out_base = g.base[region];
    *out_size = g.size[region];
    return WL_OK;
}

WlResult wl_platform_mem_region_limit(WlMemRegion region, size_t max_size) {
    if ((unsigned)region > WL_MEM2 || max_size == 0u) {
        return WL_ERR_ARG;
    }
    lock_init();
    if (g.claimed[region]) {
        return WL_ERR_STATE;
    }
    g.limit[region] = (max_size + (ALIGN - 1)) & ~(size_t)(ALIGN - 1);
    return WL_OK;
}

WlResult wl_platform_mem1_leave(size_t bytes) {
    lock_init();
    if (g.claimed[WL_MEM1]) {
        return WL_ERR_STATE;
    }
    g_mem1_leave = (bytes + (ALIGN - 1)) & ~(size_t)(ALIGN - 1);
    return WL_OK;
}

WlResult wl_platform_mem_claim_fixed(WlMemRegion region, void *address, size_t size) {
    if ((unsigned)region > WL_MEM2 || size == 0u || ((uintptr_t)address & (ALIGN - 1)) != 0u ||
        (size & (ALIGN - 1)) != 0u) {
        return WL_ERR_ARG;
    }
    lock_init();
    if (g.claimed[region]) {
        return WL_ERR_STATE;
    }
    if (region == WL_MEM2) {
        mem2_bounds();
    }
    uintptr_t lo = (uintptr_t)(region == WL_MEM1 ? SYS_GetArena1Lo() : SYS_GetArena2Lo());
    uintptr_t hi = (uintptr_t)(region == WL_MEM1 ? SYS_GetArena1Hi() : SYS_GetArena2Hi());
    uintptr_t start = (uintptr_t)address;
    if (start < lo || size > hi - start) {
        return WL_ERR_RANGE;
    }
    if (region == WL_MEM1) {
        if (start + size < hi) {
            WL_LOG_W("MEM", "fixed MEM1 claim at %p leaves %u bytes above it unused", address,
                     (unsigned)(hi - start - size));
        }
        SYS_SetArena1Hi((void *)start); // the region now ends below the claim
    } else {
        if (start > lo) {
            WL_LOG_W("MEM", "fixed MEM2 claim at %p leaves %u bytes below it unused", address,
                     (unsigned)(start - lo));
        }
        SYS_SetArena2Lo((void *)(start + size)); // the region now starts above the claim
    }
    return WL_OK;
}

void wl_platform_mem_lock(void) {
    if (g.lock_ready) {
        LWP_MutexLock(g.lock);
    }
}

void wl_platform_mem_unlock(void) {
    if (g.lock_ready) {
        LWP_MutexUnlock(g.lock);
    }
}

// ---- Code in MEM2 (platform.h wl_platform_mem2_code_load) ---------------------------------------

// The build's linker script defines both (around .wl_mem2) when the program has code in MEM2: weak, so a
// program linked with the compiler's own script has none.
extern uint8_t __wl_mem2_code_start[] __attribute__((weak));
extern uint8_t __wl_mem2_code_end[] __attribute__((weak));
// The magic and the code's CRC-32, written into the DOL by the build (xbox/tools/xbox_mem2_code.py split, which
// finds this symbol): a file is this program's code only if its CRC is this one. Volatile: read from memory.
__attribute__((used)) const volatile uint32_t wl_mem2_code_stamp[2] = {0x574C4D32u, 0u};

#define MEM2_CODE_HEADER 32u
#define MEM2_CODE_MAGIC 0x574C4D32u // "WLM2"

static bool g_mem2_code_loaded;

static size_t mem2_code_bytes(void) {
    uintptr_t start = (uintptr_t)__wl_mem2_code_start, end = (uintptr_t)__wl_mem2_code_end;
    if (start == 0u || end <= start) {
        return 0;
    }
    return (size_t)(end - start);
}

size_t wl_platform_mem2_code_bytes(void) {
    return mem2_code_bytes();
}

bool wl_platform_mem2_code_loaded(void) {
    return g_mem2_code_loaded;
}

// One file: WL_OK once its code is in place; otherwise why not (logged by the caller).
static WlResult mem2_code_try(const char *path, const char **why) {
    uint32_t start = (uint32_t)(uintptr_t)__wl_mem2_code_start;
    uint32_t bytes = (uint32_t)mem2_code_bytes();
    uint32_t want_crc = wl_mem2_code_stamp[1];
    WlPlatformFile *f = NULL;
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ, &f);
    if (r != WL_OK) {
        *why = r == WL_ERR_NOT_FOUND ? "no such file" : "cannot be opened";
        return r;
    }
    uint8_t h[MEM2_CODE_HEADER] __attribute__((aligned(32)));
    r = wl_platform_fs_size(f) == (uint64_t)MEM2_CODE_HEADER + bytes ? wl_platform_fs_read_at(f, 0, h, sizeof h)
                                                                     : WL_ERR_RANGE;
    if (r != WL_OK) {
        wl_platform_fs_close(f);
        *why = r == WL_ERR_RANGE ? "not this program's size" : "unreadable header";
        return r == WL_ERR_RANGE ? WL_ERR_NOT_FOUND : WL_ERR_IO;
    }
    if (wl_rd_be32(h) != MEM2_CODE_MAGIC || wl_rd_be32(h + 4) != 1u || wl_rd_be32(h + 8) != start ||
        wl_rd_be32(h + 12) != bytes || wl_rd_be32(h + 16) != want_crc) {
        wl_platform_fs_close(f);
        *why = wl_rd_be32(h) != MEM2_CODE_MAGIC ? "not a MEM2 code file" : "another build's (address, size or CRC)";
        return WL_ERR_NOT_FOUND;
    }
    // (straight into place: the arena starts past it, so nothing else lives there)
    r = wl_platform_fs_read_at(f, MEM2_CODE_HEADER, __wl_mem2_code_start, bytes);
    wl_platform_fs_close(f);
    if (r != WL_OK) {
        *why = "the read failed";
        return WL_ERR_IO;
    }
    if (wl_crc32(__wl_mem2_code_start, bytes) != want_crc) {
        *why = "the code read differs from its CRC (the card?)";
        return WL_ERR_IO;
    }
    DCFlushRange(__wl_mem2_code_start, bytes);
    ICInvalidateRange(__wl_mem2_code_start, bytes);
    return WL_OK;
}

WlResult wl_platform_mem2_code_load(const char *const *paths, unsigned count) {
    size_t bytes = mem2_code_bytes();
    if (bytes == 0u || g_mem2_code_loaded) {
        return WL_OK;
    }
    uintptr_t arena = (uintptr_t)SYS_GetArena2Lo();
    if (arena < (uintptr_t)__wl_mem2_code_end) {
        // (the linker script's __Arena2Lo is past the code: anything else is a build without it)
        WL_LOG_E("MEM", "MEM2 code: %08x-%08x lies in the arena (its lo %08x): not loaded",
                 (unsigned)(uintptr_t)__wl_mem2_code_start, (unsigned)(uintptr_t)__wl_mem2_code_end, (unsigned)arena);
        return WL_ERR_STATE;
    }
    WlResult worst = WL_ERR_NOT_FOUND;
    for (unsigned i = 0; i < count; i++) {
        if (paths[i] == NULL || paths[i][0] == '\0') {
            continue;
        }
        const char *why = "";
        uint64_t t0 = wl_platform_time_us();
        WlResult r = mem2_code_try(paths[i], &why);
        if (r == WL_OK) {
            g_mem2_code_loaded = true;
            WL_LOG_I("MEM", "MEM2 code: %u KB at %08x-%08x from %s (CRC %08x) in %u ms", (unsigned)(bytes >> 10),
                     (unsigned)(uintptr_t)__wl_mem2_code_start, (unsigned)(uintptr_t)__wl_mem2_code_end, paths[i],
                     (unsigned)wl_mem2_code_stamp[1], (unsigned)((wl_platform_time_us() - t0) / 1000u));
            return WL_OK;
        }
        WL_LOG_W("MEM", "MEM2 code: %s: %s", paths[i], why);
        if (r == WL_ERR_IO) {
            worst = WL_ERR_IO;
        }
    }
    WL_LOG_E("MEM", "MEM2 code: %u KB (CRC %08x) found in none of %u files: the program cannot run", (unsigned)(bytes >> 10),
             (unsigned)wl_mem2_code_stamp[1], count);
    return worst;
}

// ---- The drivers' reserve (mem_wii.h) ----------------------------------------------------------

uint32_t wl_platform_mem_drivers_open(void) {
    u32 level = IRQ_Disable(); // (the arena's words are libogc's, touched with the interrupts off)
    uint32_t now = (uint32_t)(uintptr_t)SYS_GetArena2Hi();
    bool held = g.mem2_held, opened = false;
    uint32_t hi = held ? wl_mem2_reserve_open(&g.mem2, now, &opened) : now;
    if (opened) {
        SYS_SetArena2Hi((void *)(uintptr_t)hi);
    }
    g.mem2_held = false;
    IRQ_Restore(level);
    if (held && !opened) {
        WL_LOG_W("MEM",
                 "MEM2: the drivers' reserve %08x-%08x is out of reach (the arena's hi is %08x: "
                 "something carved below it first)",
                 (unsigned)g.mem2.held_lo, (unsigned)g.mem2.held_hi, (unsigned)now);
    }
    return hi;
}

void wl_platform_mem_drivers_check(const char *who, uint32_t hi_before) {
    if (hi_before == 0u) {
        return;
    }
    uint32_t lo = (uint32_t)(uintptr_t)SYS_GetArena2Lo(),
             hi = (uint32_t)(uintptr_t)SYS_GetArena2Hi();
    if (hi < hi_before) {
        WL_LOG_I("MEM", "MEM2: %s carved %u KB at %08x-%08x (the arena %08x-%08x left)", who,
                 (unsigned)((hi_before - hi) >> 10), (unsigned)hi, (unsigned)hi_before,
                 (unsigned)lo, (unsigned)hi);
    } else {
        WL_LOG_E("MEM",
                 "MEM2: %s carved nothing (the arena %08x-%08x): its buffers are not in memory and "
                 "it may DMA to physical 0 (noreserve2 or a full heap?)",
                 who, (unsigned)lo, (unsigned)hi);
    }
}

// The commits' syncs (platform.h). DCFlushRange is dcbf over the range and then PPCSync (libogc
// tuxedo/ppc/cache.h): interrupts off, HID0's ABE set, isync, a sync that completes only once its
// broadcast has drained the bus's pending writes, HID0 back, isync (Broadway manual table 2-4 p.61,
// HID0 bit 28). The SDK's rule for several ranges (RVL OS man DCFlushRange, DCFlushRangeNoSync;
// OS programmer's guide 5.3 p.38): flush each without the sync, then one PPCSync before the data is
// relied on. `owed` is set after a range's dcbf loop and cleared before the sync that pays it, so
// that a thread switch in between leaves a sync owed rather than a range unpaid (one core: program
// order is all that is needed).
static struct {
    volatile bool owed;
    uint32_t commits, nosync, paid;
} g_commit;

void wl_gpu_buffer_commit(void *ptr, size_t size) {
    WL_ASSERT(((uintptr_t)ptr & (WL_ARENA_ALIGN_GPU - 1)) == 0 &&
              (size & (WL_ARENA_ALIGN_GPU - 1)) == 0);
    DCFlushRange(ptr, (u32)size);
    g_commit.commits++;
}

void wl_gpu_buffer_commit_nosync(void *ptr, size_t size) {
    WL_ASSERT(((uintptr_t)ptr & (WL_ARENA_ALIGN_GPU - 1)) == 0 &&
              (size & (WL_ARENA_ALIGN_GPU - 1)) == 0);
    DCFlushRangeNoSync(ptr, (u32)size);
    g_commit.owed = true;
    g_commit.nosync++;
}

void wl_gpu_buffer_sync(void) {
    if (g_commit.owed) {
        g_commit.owed = false;
        PPCSync();
        g_commit.paid++;
    }
}

void wl_gpu_buffer_commit_stats(WlGpuCommitStats *out) {
    out->commits = g_commit.commits;
    out->nosync = g_commit.nosync;
    out->paid = g_commit.paid;
}

void wl_gpu_buffer_invalidate(void *ptr, size_t size) {
    WL_ASSERT(((uintptr_t)ptr & (WL_ARENA_ALIGN_GPU - 1)) == 0 &&
              (size & (WL_ARENA_ALIGN_GPU - 1)) == 0);
    DCInvalidateRange(ptr, (u32)size);
}

void wl_gpu_buffer_unready(void *ptr, size_t size, bool given_back) {
    (void)ptr, (void)size, (void)given_back; // (xi dyntrans: the host's FIFO checker's alone, platform.h)
}

size_t wl_gpu_buffer_unflushed(const void *ptr, size_t size) {
    uintptr_t a = (uintptr_t)ptr;
    size_t i, words = size / 4u;

    // (MEM1's and MEM2's cached views alone: their uncached mirrors are 0xC0000000 and 0xD0000000)
    if ((a & 3u) != 0 || !((a - 0x80000000u < 0x01800000u && a + size - 0x80000000u <= 0x01800000u) ||
                           (a - 0x90000000u < 0x04000000u && a + size - 0x90000000u <= 0x04000000u))) {
        return size;
    }
    const uint32_t *cached = (const uint32_t *)ptr;
    const volatile uint32_t *memory = (const volatile uint32_t *)((a & 0x1FFFFFFFu) | 0xC0000000u);
    for (i = 0; i < words; i++) {
        if (cached[i] != memory[i]) {
            return i * 4u;
        }
    }
    return size;
}

// ---- the heap's figures (mem_census.h) --------------------------------------------------------
//
// newlib's mallinfo, and the arena libogc's sbrk has not handed out yet: it grows from MEM1's
// arena lo and, once MEM1 cannot hold a request, from MEM2's (for good, until it shrinks back to
// MEM2's start), and newlib trims the top back to it whenever more than 128 KB lies free there.

void *_sbrk_r(struct _reent *reent, ptrdiff_t incr);
void __malloc_lock(struct _reent *reent);
void __malloc_unlock(struct _reent *reent);
// newlib's own high-water mark of its arena (mallocr.c's max_sbrked_mem, a global of libc.a's
// mallocr.o): _malloc_r raises it each time it takes more from sbrk, and mallinfo's arena is
// the arena now (sbrked_mem). The marks below are read from it: no cost on malloc's path.
extern unsigned long __malloc_max_sbrked_mem;
// newlib's bins (mallocr.c's av_; mem_census.h, wl_heap_shape_newlib), walked for the free memory's shape
extern void *__malloc_av_[2u * WL_NEWLIB_NAV + 2u];
static const uintptr_t k_heap_ranges[2][2] = {{0x80000000u, 0x81800000u}, {0x90000000u, 0x94000000u}};

static size_t g_mark_arena;   // the arena at wl_platform_heap_mark (0: the program's start)
static size_t g_mark_top;     // `top` then
static bool g_marked;

void wl_platform_heap_info(WlPlatformHeapInfo *out) {
    memset(out, 0, sizeof *out);
    __malloc_lock(_REENT);
    struct mallinfo mi = mallinfo();
    uintptr_t top = (uintptr_t)_sbrk_r(_REENT, 0); // (where the next sbrk would start)
    size_t max_arena = (size_t)__malloc_max_sbrked_mem;
    wl_heap_shape_newlib(__malloc_av_, k_heap_ranges, 2u, 1u << 16, &out->shape);
    __malloc_unlock(_REENT);
    uintptr_t mem2_lo = (uintptr_t)SYS_GetArena2Lo(), mem2_hi = (uintptr_t)SYS_GetArena2Hi();
    if (top == (uintptr_t)-1) {
        top = 0;
    }
    out->known = true;
    out->arena = (size_t)mi.arena;
    out->in_use = (size_t)mi.uordblks;
    out->free_inside = (size_t)mi.fordblks;
    if (top >= 0x90000000u) {
        out->top = mem2_hi > top ? mem2_hi - top : 0;
        // newlib counts the hole between sbrk's last end in MEM1 (MEM1's arena lo, which stays
        // there) and its start in MEM2 as a block in use: taken back out (to MEM2's first byte, so
        // the figure is a few KB high, not exact). The part of it inside MEM1's arena, up to its hi,
        // is memory malloc can no longer reach: stranded.
        uintptr_t mem1_lo = (uintptr_t)SYS_GetArena1Lo(), mem1_hi = (uintptr_t)SYS_GetArena1Hi();
        uintptr_t hole = 0x90000000u - mem1_lo;
        out->in_use = out->in_use > hole ? out->in_use - hole : out->in_use;
        out->stranded = mem1_hi > mem1_lo ? mem1_hi - mem1_lo : 0;
    } else {
        uintptr_t mem1_hi = (uintptr_t)SYS_GetArena1Hi();
        out->top = mem1_hi > top ? mem1_hi - top : 0;
        out->elsewhere = mem2_hi > mem2_lo ? mem2_hi - mem2_lo : 0;
    }
    out->free_total = out->free_inside + out->top + out->elsewhere;
    // the arena grows only at its top, so what it grew past the mark's is what it took of the
    // mark's `top` (sbrk moving on to MEM2 after the mark would count MEM1's hole too: boot marks
    // after its probe has moved it)
    out->peak_known = true;
    out->peak = max_arena > g_mark_arena ? max_arena - g_mark_arena : 0;
    out->low_top = !g_marked ? SIZE_MAX : g_mark_top > out->peak ? g_mark_top - out->peak : 0;
    wl_heap_info_finish(out);
}

void wl_platform_heap_mark(void) {
    WlPlatformHeapInfo h;
    wl_platform_heap_info(&h);
    __malloc_lock(_REENT);
    struct mallinfo mi = mallinfo();
    __malloc_max_sbrked_mem = (unsigned long)mi.arena;
    g_mark_arena = (size_t)mi.arena;
    __malloc_unlock(_REENT);
    g_mark_top = h.top;
    g_marked = true;
}

WlResult wl_platform_heap_cap(size_t bytes) {
    (void)bytes;
    return WL_ERR_UNSUPPORTED;
}

WlResult wl_platform_heap_cap_add(size_t bytes) {
    (void)bytes;
    return WL_ERR_UNSUPPORTED;
}

// Who holds the heap by call site: the wrap's accounting (heap_wrap_wii.c, heap_overflow.h), when it is
// linked in (weak here, as its malloc below)
WlResult wl_heap_overflow_track_sites(void *storage, size_t bytes, uint32_t sites, size_t min_tracked)
    __attribute__((weak));
void wl_heap_overflow_log_sites(size_t count) __attribute__((weak));
size_t wl_heap_overflow_sites_text(bool at_peak, size_t count, char *buf, size_t size) __attribute__((weak));

WlResult wl_platform_heap_track_sites(void *storage, size_t bytes, uint32_t sites, size_t min_tracked) {
    WlResult (*track)(void *, size_t, uint32_t, size_t) = wl_heap_overflow_track_sites;
    __asm__("" : "+r"(track)); // not folded: weak, so it may be null
    return track != NULL ? track(storage, bytes, sites, min_tracked) : WL_ERR_UNSUPPORTED;
}

void wl_platform_heap_log_sites(size_t count) {
    void (*log)(size_t) = wl_heap_overflow_log_sites;
    __asm__("" : "+r"(log));
    if (log != NULL) {
        log(count);
    }
}

size_t wl_platform_heap_sites_text(bool at_peak, size_t count, char *buf, size_t size) {
    size_t (*text)(bool, size_t, char *, size_t) = wl_heap_overflow_sites_text;
    __asm__("" : "+r"(text));
    if (size != 0) {
        buf[0] = '\0';
    }
    return text != NULL ? text(at_peak, count, buf, size) : 0u;
}

// The reclaimer is called by the wrap (heap_wrap_wii.c), when it is linked in: its malloc, weak
// here so that asking does not pull it in
void *__wrap_malloc(size_t size) __attribute__((weak));

bool wl_platform_heap_reclaims(void) {
    void *(*wrap)(size_t) = __wrap_malloc;
    __asm__("" : "+r"(wrap)); // not folded: weak, so it may be null
    return wrap != NULL;
}

void wl_platform_heap_exempt(bool on) {
    (void)on;
}

// ---- The memory interface's faults (platform.h: wl_platform_mem_faults) ------------------------
//
// Hollywood's memory interface (MI, 0xCC004000) checks every access to MEM1 by every master (the
// processor, the GP, VI, DI, the DSP) and raises an interrupt for an address between MEM1's end and
// 64 MB, or one that breaks a protected range's rights (Revolution SDK OS man pages
// OSSetErrorHandler, OS_ERROR_PROTECTION, and OSProtectRange; OS guide 4.2, p.20-21). The SDK's
// handler reports the fault (cause, then the address in the MI's registers 0x11/0x12) through the
// error handler; libogc's (system.c, __MEMInterruptHandler) only acknowledges it, so a GP that
// fetched a texture or wrote an EFB copy at a wild address left no trace. This one counts and
// keeps the first and the last fault, and wl_platform_mem_fault_report logs them in thread
// context. The interrupt is asynchronous (the SDK's note): the thread and pc are where the
// processor was when it came, near a processor's access, unrelated to the GP's.
//
// The guard (switch "nomiguard" to leave it off): three of the MI's four ranges (OS guide 4.2,
// p.28-29: any master, MEM1 only), each shrunk to whole KB inside, are made read-only, so a write
// there by any master (a stray EFB copy, DMA or store) is reported; reads and the processor's
// instruction fetches are allowed:
//   0: the program's code, from crt0 (`__app_start`, the .init section) to the start of .rodata
//      (`__sys_versioninfo` is the first object the link script places there);
//   1: the exception vectors, 0x80000400-0x80001800 (libogc's PPCExcptInit writes them once, at
//      crt0; the first KB holds the OS globals and libogc's save area at 0x800000d0, so DSI's
//      0x300 stays open; 0x80001800 up is the loader's stub and the globals IOS rewrites). A DMA
//      to physical 0 longer than 1 KB (a driver on a NULL buffer: mem_bats.h) hits it;
//   2: .rodata, from the KB that holds `__sys_versioninfo` to `g_rodata_end` (in .rodata1, which
//      the link script places after every .rodata input).
// MEM1 only: the MI cannot protect MEM2.
#define MI_REG ((volatile uint16_t *)0xCC004000u)
enum {
    MI_RANGE0_START = 0, // (range n: 2n start, 2n + 1 end, in KB of physical address, end exclusive)
    MI_CONTROL = 8,      // two bits a range: 1 reads allowed, 2 writes allowed (3: no check)
    MI_CAUSE = 15,
    MI_ACK = 16,
    MI_ADDR_LO = 17,
    MI_ADDR_HI = 18,
};
#define MI_CAUSE_PAST_END 0x10u
#define MI_RANGES 3u

extern void __app_start(void);
extern const char __sys_versioninfo[];
__attribute__((section(".rodata1"), used)) static const char g_rodata_end[1] = {0};

static struct {
    bool armed;
    bool guard;
    uint32_t guard_lo, guard_hi; // range 0 (cached addresses)
    uint32_t range_lo[MI_RANGES], range_hi[MI_RANGES];
    volatile uint32_t count, past_end, hits[4];
    WlPlatformMemFault first, last;
    uint32_t reported; // count at the last report
} g_mi;

static void mi_fault(u32 irq, void *ctx) {
    (void)ctx;
    uint16_t cause = MI_REG[MI_CAUSE];
    uint32_t address = ((uint32_t)(MI_REG[MI_ADDR_HI] & 0x3FFu) << 16) | MI_REG[MI_ADDR_LO];
    MI_REG[MI_ACK] = 0;
    KThread *self = KThreadGetSelf(); // the interrupted thread: its pc and lr were saved on entry
    WlPlatformMemFault f = {address, cause, (uint16_t)irq, self->ctx.pc, self->ctx.lr, ~(uint32_t)(uintptr_t)self};
    if (g_mi.count == 0u) {
        g_mi.first = f;
    }
    g_mi.last = f;
    g_mi.count = g_mi.count + 1u;
    if ((cause & MI_CAUSE_PAST_END) != 0u) {
        g_mi.past_end = g_mi.past_end + 1u;
    }
    for (unsigned n = 0; n < 4u; n++) {
        if ((cause & (1u << n)) != 0u) {
            g_mi.hits[n] = g_mi.hits[n] + 1u;
        }
    }
}

void wl_platform_mem_watch_arm(bool guard) {
    if (g_mi.armed) {
        return;
    }
    g_mi.armed = true;
    for (u32 irq = IRQ_MEM0; irq <= IRQ_MEMADDRESS; irq++) {
        (void)IRQ_Request(irq, mi_fault, NULL);
    }
    const uint32_t lo[MI_RANGES] = {(uint32_t)(uintptr_t)__app_start, 0x80000400u,
                                    (uint32_t)(uintptr_t)__sys_versioninfo & ~1023u};
    const uint32_t hi[MI_RANGES] = {(uint32_t)(uintptr_t)__sys_versioninfo, 0x80001800u,
                                    (uint32_t)(uintptr_t)g_rodata_end};
    unsigned set = 0;
    for (unsigned n = 0; guard && n < MI_RANGES; n++) {
        uint16_t start_kb, end_kb;
        if (!wl_mi_range_kb(lo[n], hi[n], &start_kb, &end_kb)) {
            continue;
        }
        uint32_t a = 0x80000000u + ((uint32_t)start_kb << 10),
                 b = 0x80000000u + ((uint32_t)end_kb << 10);
        // (OSProtectRange's order: the range's lines out of the cache first, then the range set
        // with its interrupt masked, the rights, the interrupt unmasked)
        DCFlushRange((void *)a, b - a);
        u32 level = IRQ_Disable();
        __MaskIrq(IRQMASK(IRQ_MEM0 + n));
        MI_REG[MI_RANGE0_START + 2u * n] = start_kb;
        MI_REG[MI_RANGE0_START + 2u * n + 1u] = end_kb;
        MI_REG[MI_CONTROL] = wl_mi_control(MI_REG[MI_CONTROL], n, 1u); // reads only
        __UnmaskIrq(IRQMASK(IRQ_MEM0 + n));
        IRQ_Restore(level);
        g_mi.range_lo[n] = a;
        g_mi.range_hi[n] = b;
        set |= 1u << n;
    }
    g_mi.guard = (set & 1u) != 0u;
    g_mi.guard_lo = g_mi.range_lo[0];
    g_mi.guard_hi = g_mi.range_hi[0];
    __UnmaskIrq(IM_MEMADDRESS);
    if (set != 0u) {
        WL_LOG_I("MEM",
                 "memory interface: faults watched; read-only for every master: the code "
                 "%08x-%08x, the vectors %08x-%08x, .rodata %08x-%08x (nomiguard: none)",
                 (unsigned)g_mi.range_lo[0], (unsigned)g_mi.range_hi[0], (unsigned)g_mi.range_lo[1],
                 (unsigned)g_mi.range_hi[1], (unsigned)g_mi.range_lo[2],
                 (unsigned)g_mi.range_hi[2]);
    } else {
        WL_LOG_I("MEM", "memory interface: faults watched; nothing guarded%s",
                 guard ? " (no range)" : " (nomiguard)");
    }
}

void wl_platform_mem_faults(WlPlatformMemFaults *out) {
    memset(out, 0, sizeof *out);
    u32 level = IRQ_Disable();
    out->watched = g_mi.armed;
    out->guarded = g_mi.guard;
    out->guard_lo = g_mi.guard_lo;
    out->guard_hi = g_mi.guard_hi;
    out->count = g_mi.count;
    out->past_end = g_mi.past_end;
    out->guard_hits = g_mi.hits[0];
    for (unsigned n = 0; n < 4u; n++) {
        out->range_hits[n] = g_mi.hits[n];
    }
    out->first = g_mi.first;
    out->last = g_mi.last;
    IRQ_Restore(level);
}

void wl_platform_mem_fault_report(void) {
    WlPlatformMemFaults m;
    wl_platform_mem_faults(&m);
    if (!m.watched || m.count == g_mi.reported) {
        return;
    }
    WL_LOG_W("MEM",
             "memory interface: %u faults (+%u; %u past MEM1's end, writes: %u to the code, %u to "
             "the vectors, %u to .rodata)",
             (unsigned)m.count, (unsigned)(m.count - g_mi.reported), (unsigned)m.past_end,
             (unsigned)m.range_hits[0], (unsigned)m.range_hits[1], (unsigned)m.range_hits[2]);
    WL_LOG_W("MEM", "memory interface: first at %08x cause %x (thread %08x pc %08x lr %08x), last at %08x cause %x "
             "(thread %08x pc %08x lr %08x)", (unsigned)m.first.address, (unsigned)m.first.cause,
             (unsigned)m.first.thread, (unsigned)m.first.pc, (unsigned)m.first.lr, (unsigned)m.last.address,
             (unsigned)m.last.cause, (unsigned)m.last.thread, (unsigned)m.last.pc, (unsigned)m.last.lr);
    g_mi.reported = m.count;
}

// ---- The cached views (switch "batwide") --------------------------------------------------------
//
// libogc's start-up (tuxedo/early_init.S) maps 256 MB cached from 0x80000000 and from 0x90000000,
// so a wild pointer into the hole after MEM1, the device registers at 0x8C000000/0x8D000000 (a
// cached, unguarded view: line fills and castouts on registers) or MEM2's missing half answers
// silently, or hangs the bus. Only MEM1 and MEM2 are memory (OS guide 3.1, p.18-19), and the SDK
// sizes its BATs to them (OSMemory.c Config24MB): these are made the same (mem_bats.h
// wl_bat_plan_exact), so such an access takes a precise DSI (ISI for code) naming the address. The
// segment registers behind them are libogc's direct-store segments, which fault on every load and
// store. MEM2 gets no instruction BAT (OS guide 3.5, p.26). The uncached views (DBAT1, DBAT5) and
// the locked cache (DBAT3) stay.
//
// Written as the SDK does, with translation off (its RealMode): each BAT's upper word cleared,
// then its lower word, then its upper word, isync after each pair (Broadway manual 5.1, p.186;
// HID4[SBE] p.65 for BATs 4-7). r3: the plan's words (upper, lower): DBAT0, IBAT0, DBAT2, IBAT2,
// DBAT4, IBAT4.
// clang-format off
#define BAT_LOAD(u, l, off)                                                                          \
    "  lwz 9," #off "(3)\n  lwz 10," #off "+4(3)\n  mtspr " #u ",8\n  mtspr " #l ",10\n  mtspr " #u \
    ",9\n  isync\n"
void wl_bat_load_real(const uint32_t *words);
__asm__(".section .text.wl_bat_load_real,\"ax\",@progbits\n"
        "  .align 2\n"
        "  .globl wl_bat_load_real\n"
        "  .type wl_bat_load_real,@function\n"
        "wl_bat_load_real:\n"
        "  mflr 0\n"
        "  mfmsr 5\n"
        "  lis 6,1f@ha\n"
        "  addi 6,6,1f@l\n"
        "  clrlwi 6,6,2\n"   // (its physical address)
        "  mtsrr0 6\n"
        "  rlwinm 7,5,0,28,25\n" // (MSR without IR and DR)
        "  mtsrr1 7\n"
        "  clrlwi 3,3,2\n"
        "  rfi\n"
        "1: li 8,0\n"
        "  isync\n"
        BAT_LOAD(536, 537, 0) BAT_LOAD(528, 529, 8) BAT_LOAD(540, 541, 16) BAT_LOAD(532, 533, 24)
        BAT_LOAD(568, 569, 32) BAT_LOAD(560, 561, 40)
        "  mtsrr0 0\n"
        "  mtsrr1 5\n"
        "  rfi\n"
        "  .size wl_bat_load_real,.-wl_bat_load_real\n"
        "  .previous\n");

#define MFSPR(n) __extension__({ uint32_t v_; __asm__ volatile("mfspr %0," #n : "=r"(v_)); v_; })

static void bats_read(WlBat d[8], WlBat i[8]) {
    d[0] = (WlBat){MFSPR(536), MFSPR(537)}, d[1] = (WlBat){MFSPR(538), MFSPR(539)};
    d[2] = (WlBat){MFSPR(540), MFSPR(541)}, d[3] = (WlBat){MFSPR(542), MFSPR(543)};
    d[4] = (WlBat){MFSPR(568), MFSPR(569)}, d[5] = (WlBat){MFSPR(570), MFSPR(571)};
    d[6] = (WlBat){MFSPR(572), MFSPR(573)}, d[7] = (WlBat){MFSPR(574), MFSPR(575)};
    i[0] = (WlBat){MFSPR(528), MFSPR(529)}, i[1] = (WlBat){MFSPR(530), MFSPR(531)};
    i[2] = (WlBat){MFSPR(532), MFSPR(533)}, i[3] = (WlBat){MFSPR(534), MFSPR(535)};
    i[4] = (WlBat){MFSPR(560), MFSPR(561)}, i[5] = (WlBat){MFSPR(562), MFSPR(563)};
    i[6] = (WlBat){MFSPR(564), MFSPR(565)}, i[7] = (WlBat){MFSPR(566), MFSPR(567)};
}

// clang-format on

#define MEM1_BYTES                                                                                 \
    (24u * 1024u * 1024u) // (OS guide 3.1 Fig 3-2: physical 0x00000000-0x017FFFFF; HID4_SBE,
                          // libogc spr.h: BATs 4-7, Broadway manual p.65)

static void bats_exact(void) {
    WlBat d[8], i[8];
    WlBatPlan plan;
    const char *why = NULL;
    uint32_t hid4 = MFSPR(1011);
    if ((hid4 & HID4_SBE) == 0u) {
        WL_LOG_W("MEM", "BATs: HID4 %08x has no BATs 4-7: the cached views left as they are",
                 (unsigned)hid4);
        return;
    }
    if (wl_bat_plan_exact(MEM1_BYTES, g.mem2_top.mem2_size, &plan) != WL_OK) {
        WL_LOG_W("MEM", "BATs: no exact plan for MEM2 %u MB: the cached views left as they are",
                 (unsigned)(g.mem2_top.mem2_size >> 20));
        return;
    }
    // (code linked into MEM2: IBAT4 over MEM2's first 8 or 16 MB, as the SDK's OSEnableCodeExecOnMEM2Lo*)
    uint32_t code_end = mem2_code_bytes() != 0u ? (uint32_t)(uintptr_t)__wl_mem2_code_end - 0x90000000u : 0u;
    if (wl_bat_plan_mem2_code(&plan, code_end) != WL_OK) {
        WL_LOG_E("MEM", "BATs: MEM2's code ends %u KB in, past the SDK's 16 MB: the cached views left as they are",
                 (unsigned)(code_end >> 10));
        return;
    }
    u32 level = IRQ_Disable();
    bats_read(d, i);
    bool fits = wl_bat_plan_fits(d, i, &why);
    if (fits) {
        const uint32_t words[12] = {plan.dbat0.upper, plan.dbat0.lower, plan.ibat0.upper,
                                    plan.ibat0.lower, plan.dbat2.upper, plan.dbat2.lower,
                                    plan.ibat2.upper, plan.ibat2.lower, plan.dbat4.upper,
                                    plan.dbat4.lower, plan.ibat4.upper, plan.ibat4.lower};
        DCFlushRange((void *)words, sizeof words); // (read with translation off: from memory)
        wl_bat_load_real(words);
        bats_read(d, i);
    }
    IRQ_Restore(level);
    if (!fits) {
        WL_LOG_W("MEM",
                 "BATs: %s is not libogc's cached view (DBAT0 %08x DBAT2 %08x DBAT4 %08x): the "
                 "cached views left as they are",
                 why, (unsigned)d[0].upper, (unsigned)d[2].upper, (unsigned)d[4].upper);
        return;
    }
    bool same = d[0].upper == plan.dbat0.upper && d[0].lower == plan.dbat0.lower &&
                d[2].upper == plan.dbat2.upper && d[2].lower == plan.dbat2.lower &&
                d[4].upper == plan.dbat4.upper && d[4].lower == plan.dbat4.lower &&
                i[0].upper == plan.ibat0.upper && i[2].upper == plan.ibat2.upper &&
                i[4].upper == plan.ibat4.upper;
    WL_LOG_I("MEM",
             "BATs: the cached views exact%s: DBAT0 %08x/%08x DBAT2 %08x/%08x DBAT4 %08x/%08x "
             "IBAT4 %08x; any other cached address faults (batwide: libogc's 256 MB views)",
             same ? "" : " (read back DIFFERENT)", (unsigned)d[0].upper, (unsigned)d[0].lower,
             (unsigned)d[2].upper, (unsigned)d[2].lower, (unsigned)d[4].upper, (unsigned)d[4].lower,
             (unsigned)i[4].upper);
}

// The BATs made exact on their own (platform.h wl_platform_mem_bats_exact): the port's way to them, as it does not
// call wl_platform_mem_options (whose other switches act on the claim and the memory watch).
void wl_platform_mem_bats_exact(void) {
    mem2_bounds();
    bats_exact();
}

// ---- This file's switches (platform.h wl_platform_mem_options) ----------------------------------

void wl_platform_mem_options(const char *dir) {
    char flag[WL_FS_PATH_MAX];
    snprintf(flag, sizeof flag, "%s/noreserve2", dir != NULL ? dir : "");
    bool late = dir != NULL && wl_platform_fs_exists(flag) && g.mem2.held_hi != 0u;
    if (late) {
        // MEM2 was claimed (with the reserve) before the switch could be read: an Xbox title mounts the card only
        // after wl_mem_init, so the switch acts only where the switches are read before the claim
        WL_LOG_W("MEM", "MEM2: noreserve2 found after MEM2's claim: the drivers' reserve stays held (the switch "
                        "acts only when read before wl_mem_init)");
    } else {
        g.noreserve2 = dir != NULL && wl_platform_fs_exists(flag);
    }
    mem2_bounds();
    const WlIosLowMem *lm = &g.ios;
    WL_LOG_I("MEM",
             "MEM2: IOS %u rev %u (Hollywood %x): MEM2 %u MB, the program's %08x-%08x, IPC "
             "%08x-%08x; the arena's hi %08x %s; the drivers' reserve %s",
             (unsigned)(lm->ios >> 16), (unsigned)(lm->ios & 0xFFFFu), (unsigned)lm->hollywood,
             (unsigned)(lm->mem2_size >> 20), (unsigned)lm->usable_lo, (unsigned)lm->usable_hi,
             (unsigned)lm->ipc_lo, (unsigned)lm->ipc_hi, (unsigned)(uintptr_t)SYS_GetArena2Hi(),
             g.mem2_top.verdict == WL_MEM2_TOP_INSIDE    ? "inside"
             : g.mem2_top.verdict == WL_MEM2_TOP_LOWERED ? "LOWERED to IOS's end"
                                                         : "kept (no map published)",
             g.noreserve2 ? "off (noreserve2)" : "168 KB");
    snprintf(flag, sizeof flag, "%s/batwide", dir != NULL ? dir : "");
    if (dir != NULL && wl_platform_fs_exists(flag)) {
        WL_LOG_I("MEM", "BATs: libogc's 256 MB cached views kept (batwide)");
    } else {
        bats_exact();
    }
    snprintf(flag, sizeof flag, "%s/nomiguard", dir != NULL ? dir : "");
    wl_platform_mem_watch_arm(!(dir != NULL && wl_platform_fs_exists(flag)));
}
