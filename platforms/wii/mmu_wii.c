/*
 * Guest memory and paged code on the Wii: the page table, the frame pools, the
 * swap file, and the DSI and ISI entries. See mmu_wii.h for the overview.
 *
 * PTE layout and hashing follow the PowerPC Operating Environment Architecture
 * (Book III), "Hashed Page Tables". A PTEG is 8 PTEs of two words:
 * word 0 is V | VSID | H | API, word 1 is RPN | R | C | WIMG | PP. The primary
 * hash is VSID[5:23] ^ page index; the secondary is its complement. The
 * Broadway keeps R and C in the table. Emulators may not, so init checks and
 * the clock and dirty tracking fall back without them.
 *
 * libogc's general exception entry calls a handler with translation on and
 * external interrupts off. r11/r12 are saved in SPRG0/SPRG1, SRR0/SRR1 at
 * __ppc_excpt_buf+0/+4 and CR at +8.
 */
#include "mmu_wii.h"
#include "app_wii.h"

#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__wii__)
#include <fcntl.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/mutex.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <tuxedo/ppc/exception.h>
#include <unistd.h>

#include "clean_ahead.h"
#include "exit_wii.h"
#include "page_discard.h"
#include "reuse_dist.h"
#include "swap_slots.h"
#if defined(XI_WII_XIWL)
#include "wl/platform/platform.h"
#endif

#define PAGES (XI_MMU_WINDOW / XI_MMU_PAGE)
#define VSID_BASE 0x00058000u /* segment n's VSID is VSID_BASE + n */
#define PTE_V 0x80000000u
#define PTE_R 0x100u
#define PTE_C 0x080u
#define PTE_PP_RW 0x002u
#define PTE_PP_RO 0x003u
#define DSISR_NO_PTE 0x40000000u
#define DSISR_STORE 0x02000000u
#define SRR1_NO_PTE 0x40000000u
/* default pages per swap write; g_batch can raise it to BATCH_MAX */
#define BATCH 16u
#define BATCH_MAX 64u
/* a kept swap file group: 32 KB, one page of libdvm's cache */
#define GROUP_BYTES (SWAP_GROUP * XI_MMU_PAGE)
/*
 * Unused tail of the kept file. With FFXI_WII_SWAPREAD=card, xiwl reads the
 * last cluster through libfat once, which leaves it in libdvm's cache.
 */
#define KEPT_PAD (1u << 20)
#define AHEAD_MAX 64u
/* most slots in one fault's read window */
#define WINDOW_MAX ((AHEAD_MAX / SWAP_GROUP + 2u) * SWAP_GROUP)
#define PLAN_RUNS 16u
/*
 * Default gap of unwanted slots read through (FFXI_WII_AHEADGAP). 8 slots take
 * about 2.6 ms on the card, close to the 2.5 ms fixed cost of one command.
 */
#define AHEAD_GAP 8u

/* page flags (g_flags) */
/* changed since its frame was filled (C bit harvested, or no C bit at all) */
#define F_DIRTY 0x01u
/* its contents are in the swap file, at g_slot[page] - 1 */
#define F_SWAP 0x02u
#define F_PIN 0x04u /* never taken back */
/* the slow path is moving it: a touch waits for the slow path's lock */
#define F_BUSY 0x08u
/* read ahead with another page and not touched since (for the counts) */
#define F_AHEAD 0x10u
/* taken back by the clock since its commit (FFXI_WII_REUSE) */
#define F_TAKEN 0x20u
/* inside a freed heap block, not touched since (page_discard.h) */
#define F_FREED 0x40u
/* being written by the cleaner; the clock leaves it alone (clean_ahead.h) */
#define F_CLEANING 0x80u
_Static_assert(F_CLEANING == CLEAN_F_CLEANING && F_DIRTY == CLEAN_F_DIRTY &&
		       F_PIN == CLEAN_F_PIN && F_BUSY == CLEAN_F_BUSY &&
		       F_FREED == CLEAN_F_FREED && PTE_R == CLEAN_PTE_R &&
		       PTE_C == CLEAN_PTE_C,
	       "clean_ahead.h's flags are the pager's");
_Static_assert(F_DIRTY == FREED_F_DIRTY && F_SWAP == FREED_F_SWAP &&
		       F_PIN == FREED_F_PIN && F_BUSY == FREED_F_BUSY &&
		       F_AHEAD == FREED_F_AHEAD && F_TAKEN == FREED_F_TAKEN &&
		       F_FREED == FREED_F_FREED && XI_MMU_PAGE == FREED_PAGE,
	       "page_discard.h's flags are the pager's");
_Static_assert(FREED_MODE_OFF == XI_MMU_DISCARD_OFF, "discard modes");
_Static_assert(FREED_MODE_ON == XI_MMU_DISCARD_ON, "discard modes");
_Static_assert(FREED_MODE_COUNT == XI_MMU_DISCARD_COUNT, "discard modes");
_Static_assert(FREED_MODE_CHECK == XI_MMU_DISCARD_CHECK, "discard modes");

/* the handlers the entries pass a fault on to */
PPCExcptHandlerFn g_xi_prev_dsi, g_xi_prev_isi;

static uint32_t *g_htab;
static uint32_t g_htab_bytes, g_pteg_mask, g_evict_next;
static int g_ready, g_hw_ref, g_hw_change;
static struct XiMmuStats g_st;
static mutex_t g_slow_lock;

/* the data frame pool */
static uint8_t *g_frames;
static uint32_t g_nframes, g_hand;
static uint16_t *g_free; /* free frame numbers, a stack */
static uint32_t g_nfree;
static uint16_t *g_frame_of; /* [page] frame + 1, or 0 */
static uint32_t *g_page_of; /* [frame] page + 1, or 0 */
static uint8_t *g_flags; /* [page] F_* */
static uint32_t g_committed[PAGES / 32];

/* the swap file: 4 KB slots. g_swap and the stack are the old file's. */
static FILE *g_swap;
static uint32_t *g_slot; /* [page] slot + 1, or 0 */
/* [slot] page + 1, or 0: whose copy a slot holds */
static uint32_t *g_slot_page;
static uint32_t *g_slot_free; /* freed slots, a stack */
static uint32_t g_nslot_free, g_slot_top, g_slot_cap;
/* staging buffer for swap I/O; host memory, never a guest EA */
static uint8_t *g_stage;
static int g_swap_mode; /* 0 none, 1 the old file, 2 the kept one */
static int g_swap_fd = -1;
static struct SwapSlots g_slots;
static uint32_t g_stage_groups; /* g_stage's size in groups (kept file) */
/* g_stage's size; allocated after the frames (stage_alloc) */
static uint32_t g_stage_bytes;
/* MEM2 KB the frames must leave the host (xi_mmu_keep) */
static uint32_t g_keep_kb;
/* FFXI_WII_AHEAD: pages read from a faulting one on */
static uint32_t g_ahead = BATCH;
/* FFXI_WII_SWAPCHECK: [slot] hash of its bytes when written */
static uint32_t *g_slot_hash;
static int g_zeroskip = 1, g_panic_old;
/*
 * FFXI_WII_PTEOLD=1 restores the old PTE handling, which could leave two PTEs
 * for a page, so the pager test can show its race. FFXI_WII_SLOTCHECK=0 skips
 * the slot check in data_fault.
 */
static int g_pte_old, g_slot_check = 1;
#if defined(XI_WII_XIWL)
/* FFXI_WII_SWAPREAD=card: reads straight from the card */
static struct WlPlatformFile *g_swap_card;
/*
 * The kept file on xiwl's fixed-size handle: every sector goes straight
 * between the card and g_stage, never through libfat, so nothing waits for a
 * sync. FFXI_WII_SWAPSYNCOLD=1 uses libfat instead.
 */
static struct WlPlatformFile *g_swap_fixed;
#endif
/*
 * With the fixed handle, a fault reads only the window slots whose pages are
 * out (FFXI_WII_AHEADOLD=1 reads them all), and a reclaim takes back up to
 * g_batch frames (FFXI_WII_SWAPBATCH, 8 to 64, default 32; 16 otherwise).
 */
static int g_ahead_old;
static uint32_t g_ahead_gap = AHEAD_GAP;
static uint32_t g_batch = BATCH;
/*
 * FFXI_WII_REUSE=1 (reuse_dist.h). The list is guarded by the slow path's
 * lock. The counts in g_rs change with interrupts off, since the beat reads
 * them.
 */
static struct ReuseDist g_reuse;
static int g_reuse_on;
/* XI_MMU_REUSE_* class of the fault being served */
static uint32_t g_reuse_class;
static struct XiMmuReuse g_rs;
/* xi_mmu_pressure's counts, changed with interrupts off */
static uint32_t g_data_slow;
static uint64_t g_data_ns;
/* FFXI_WII_DISCARD mode, XI_MMU_DISCARD_* (page_discard.h) */
static int g_discard = XI_MMU_DISCARD_ON;
/* FFXI_WII_FAULTMAP regions: FFXiMain's sections until the host sets more */
static struct XiRegionMap g_regmap = {
	{ { 0x10001000u, 0x10327000u, XI_REG_TEXT },
	  { 0x10327000u, 0x109CA000u, XI_REG_DATA },
	  { 0x109CA000u, 0x10BF0000u, XI_REG_POL1 } },
	3u,
	NULL
};
/* the write-behind cleaner (clean_ahead.h) */
/* pages per pass at most: the bounce buffer, 4 groups */
#define CLEAN_STAGE_PAGES 32u
/* pages per write call (64 KB, about 5 ms): the most a fault's read waits */
#define CLEAN_CMD_PAGES 16u
#define CLEAN_IDLE_US 8000u /* sleep when there is nothing to do */
/* a write call this slow means the card hung: the cleaner stops for the run */
#define CLEAN_HANG_MS 1500u
/* a pass drops the rest of its writes after waiting this long for faults */
#define CLEAN_DEFER_MS 150u
/* LWP priority: below the game's threads (64 and up), above the beat's 40 */
#define CLEAN_PRIO 42u
/* FFXI_WII_CLEAN: frames kept clean ahead of the hand; 0 off */
static uint32_t g_clean_n;
/* the bounce buffer, allocated on first use */
static uint8_t *g_clean_stage;
/* shutdown: no new batch or write (xi_mmu_exit_lock) */
static int g_clean_stop;
/* inside a batch's card writes */
static int g_clean_io;
/* a batch between its snapshot and its commit */
static int g_clean_batch;
/* gave up: 1 a write failed, 2 one hung */
static int g_clean_dead;
static int g_clean_started;
/* FFXI_WII_CLEAN_DIAG=1: counts only, no change in behaviour */
static int g_clean_diag_on;
/* changed and read with interrupts off */
static struct XiMmuCleanDiag g_clean_diag;
static lwp_t g_clean_thread;
static uint8_t g_clean_stack[16384] __attribute__((aligned(32)));
/* slow faults in flight or waiting for the lock; the cleaner gives way */
static uint32_t g_slow_active;
/* the libfat fd has one position: the cleaner and a fault take turns */
static mutex_t g_io_lock;
/* frames held back by xi_mmu_test_hold */
static uint16_t *g_held;
static uint32_t g_nheld;

/* gthread.c's guest lock and game thread; weak, the plat-test has neither */
#pragma weak gt_holds
int gt_holds(void);
#pragma weak gt_is_game
int gt_is_game(void);

/* the code pool */
static FILE *g_code;
static uint32_t g_code_pages;
static uint8_t *g_cframes;
static uint32_t g_ncframes, g_chand, g_ncfree;
static uint16_t *g_cfree;
static uint16_t *g_cframe_of; /* [code page] frame + 1 */
static uint32_t *g_cpage_of; /* [code frame] code page + 1 */

/*
 * Shared with the exception handlers and the cleaner thread. GCC emits
 * relaxed atomic loads and stores as single lwz/stw that it never drops,
 * merges or moves past each other, the same code volatile gave.
 */
static inline uint32_t rd_u32(const uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline void wr_u32(uint32_t *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELAXED);
}
static inline int rd_int(const int *p)
{
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}
static inline void wr_int(int *p, int v)
{
	__atomic_store_n(p, v, __ATOMIC_RELAXED);
}

/*
 * The page table is RAM the MMU also writes (R and C), so every read and
 * write of it must happen, in order. The barriers PEM needs are explicit.
 */
static inline uint32_t pte_rd(const uint32_t *p)
{
	return rd_u32(p);
}
static inline void pte_wr(uint32_t *p, uint32_t v)
{
	wr_u32(p, v);
}

/*
 * g_st is updated from the fast path, the slow path and the cleaner, and read
 * by the beat. An update is a separate load and store, not an atomic
 * read-modify-write: callers that need more turn interrupts off.
 */
static inline void stat_add(uint32_t *p, uint32_t n)
{
	wr_u32(p, rd_u32(p) + n);
}
static inline void stat_inc(uint32_t *p)
{
	stat_add(p, 1u);
}
static inline void stat_set(uint32_t *p, uint32_t v)
{
	wr_u32(p, v);
}
static inline void stat_max(uint32_t *p, uint32_t v)
{
	if (v > rd_u32(p))
		wr_u32(p, v);
}
/*
 * 32-bit PowerPC has no 64-bit atomic load or store. Callers turn interrupts
 * off; the compiler barriers keep the access in place.
 */
static inline void stat_add64(uint64_t *p, uint64_t n)
{
	__asm__ volatile("" ::: "memory");
	*p += n;
	__asm__ volatile("" ::: "memory");
}

static inline uint32_t vsid_of(uint32_t ea)
{
	return VSID_BASE + (ea >> 28);
}
static inline uint32_t pte_w0(uint32_t ea, uint32_t h)
{
	return PTE_V | (vsid_of(ea) << 7) | (h << 6) |
	       (((ea >> 12) & 0xFFFFu) >> 10);
}
static inline uint32_t hash_of(uint32_t ea)
{
	return (vsid_of(ea) & 0x7FFFFu) ^ ((ea >> 12) & 0xFFFFu);
}
static inline uint32_t *pteg(uint32_t hash)
{
	return g_htab + ((hash & g_pteg_mask) << 4);
}
static inline void tlb_flush(uint32_t ea)
{
	__asm__ volatile("sync; tlbie %0; sync" ::"r"(ea) : "memory");
}
static inline int is_committed(uint32_t page)
{
	return (g_committed[page >> 5] >> (page & 31)) & 1u;
}
static inline uint32_t phys_of(const uint8_t *p)
{
	return MEM_VIRTUAL_TO_PHYSICAL(p);
}

/* the EA that a valid PTE word 0 in group index maps */
static uint32_t pte_ea(uint32_t w0, uint32_t index)
{
	uint32_t vsid = (w0 >> 7) & 0xFFFFFFu, h = (w0 >> 6) & 1u,
		 api = w0 & 0x3Fu;
	uint32_t low = ((h ? ~index : index) ^ vsid) & 0x3FFu;

	return ((vsid - VSID_BASE) << 28) | (((api << 10) | low) << 12);
}

static uint32_t *pte_find(uint32_t ea)
{
	uint32_t hash = hash_of(ea);

	for (uint32_t h = 0; h < 2; ++h) {
		uint32_t *g = pteg(h ? ~hash : hash);
		uint32_t w0 = pte_w0(ea, h);

		for (int i = 0; i < 8; ++i)
			if (pte_rd(&g[2 * i]) == w0)
				return &g[2 * i];
	}
	return NULL;
}

/* A dropped data PTE's C bit is kept in F_DIRTY. */
static void harvest(uint32_t ea, uint32_t w1)
{
	if (ea < XI_MMU_WINDOW && ((w1 & PTE_C) || !g_hw_change))
		g_flags[ea / XI_MMU_PAGE] |= F_DIRTY;
}

static void pte_drop(uint32_t *e, uint32_t ea)
{
	/* PEM 7.6.3.3: clear V, sync, tlbie, sync, then read R and C */
	pte_wr(&e[0], 0);
	__asm__ volatile("sync" ::: "memory");
	tlb_flush(ea);
	__asm__ volatile("sync" ::: "memory");
	harvest(ea, pte_rd(&e[1]));
}

/*
 * Drops every PTE of ea, interrupts off. There should be one at most: a second
 * one would keep mapping the frame after it goes to another page. Returns how
 * many there were.
 */
static uint32_t pte_drop_all(uint32_t ea)
{
	uint32_t n = 0;

	for (uint32_t *e; (e = pte_find(ea)) != NULL;) {
		pte_drop(e, ea);
		++n;
		if (g_pte_old)
			break;
	}
	return n;
}

/*
 * Drops every PTE of ea even with FFXI_WII_PTEOLD. A discard frees the frame,
 * so a PTE left behind would map a frame another page then owns.
 */
static uint32_t pte_drop_every(uint32_t ea)
{
	uint32_t n = 0;

	for (uint32_t *e; (e = pte_find(ea)) != NULL; ++n)
		pte_drop(e, ea);
	return n;
}

/*
 * Enters ea's PTE for physical page phys, interrupts off. R and C start clear
 * where the hardware keeps them, so C later says whether the page changed. When
 * both groups are full, a primary group entry is evicted round robin and its C
 * bit kept.
 */
static void pte_insert(uint32_t ea, uint32_t phys, uint32_t pp)
{
	/*
	 * Another thread may have mapped the page while this one waited for
	 * the slow path's lock. Keep that PTE. Never add a second one: it would
	 * outlive the first and map a frame another page then owns.
	 */
	uint32_t *old = pte_find(ea);

	if (old && !g_pte_old) {
		stat_inc(&g_st.dup_pte);
		if (!((pte_rd(&old[1]) ^ phys) & 0xFFFFF000u) &&
		    (pte_rd(&old[1]) & 3u) == pp)
			return;
		stat_inc(&g_st.dup_bad);
		pte_drop_all(ea);
	} else if (old)
		stat_inc(&g_st.dup_pte);
	uint32_t hash = hash_of(ea);
	uint32_t *slot = NULL;
	uint32_t h;

	for (h = 0; h < 2 && !slot; ++h) {
		uint32_t *g = pteg(h ? ~hash : hash);

		for (int i = 0; i < 8; ++i)
			if (!(pte_rd(&g[2 * i]) & PTE_V)) {
				slot = &g[2 * i];
				break;
			}
	}
	if (slot)
		--h;
	else {
		h = 0;
		slot = &pteg(hash)[2 * (g_evict_next++ & 7)];
		pte_drop(slot, pte_ea(pte_rd(&slot[0]), hash & g_pteg_mask));
		stat_inc(&g_st.evictions);
	}
	uint32_t rc = (g_hw_ref ? 0 : PTE_R) | (g_hw_change ? 0 : PTE_C);
	/* PEM 7.6.3.2: word 1, eieio, word 0 with V, sync */
	pte_wr(&slot[1], (phys & 0xFFFFF000u) | rc | pp);
	__asm__ volatile("eieio" ::: "memory");
	pte_wr(&slot[0], pte_w0(ea, h));
	__asm__ volatile("sync" ::: "memory");
}

static void zero_frame(uint8_t *p)
{
	for (uint32_t o = 0; o < XI_MMU_PAGE; o += 32)
		__asm__ volatile("dcbz 0,%0" ::"r"(p + o) : "memory");
}

static inline uint8_t *frame_ptr(uint32_t f)
{
	return g_frames + (f - 1u) * XI_MMU_PAGE;
}

static void count_used(void)
{
	uint32_t used = g_nframes - g_nfree - g_nheld;

	stat_set(&g_st.frames_used, used);
	stat_max(&g_st.frames_peak, used);
}

/*
 * The fast path for a data page, interrupts off. Returns 1 when mapped, 0 when
 * the slow path must serve it (swapped out, no free frame, or busy).
 */
static int fast_map(uint32_t page)
{
	if (g_flags[page] & F_BUSY)
		return 0;
	uint32_t f = g_frame_of[page];

	if (!f) {
		if ((g_flags[page] & F_SWAP) || !g_nfree)
			return 0;
		f = (uint32_t)g_free[--g_nfree] + 1u;
		g_frame_of[page] = (uint16_t)f;
		g_page_of[f - 1u] = page + 1u;
		g_flags[page] &= (uint8_t)~F_DIRTY;
		zero_frame(frame_ptr(f));
		count_used();
	} else if (g_flags[page] & F_AHEAD) {
		g_flags[page] &= (uint8_t)~F_AHEAD;
		stat_inc(&g_st.prefetch_used);
	}
	pte_insert(page * XI_MMU_PAGE, phys_of(frame_ptr(f)), PTE_PP_RW);
	stat_inc(&g_st.faults);
	return 1;
}

static int code_fast_map(uint32_t cpage)
{
	uint32_t f = g_cframe_of[cpage];

	if (!f)
		return 0;
	pte_insert(XI_MMU_CODE + cpage * XI_MMU_PAGE,
		   phys_of(g_cframes + (f - 1u) * XI_MMU_PAGE), PTE_PP_RO);
	stat_inc(&g_st.code_faults);
	return 1;
}

static int in_code(uint32_t ea)
{
	return g_code && ea >= XI_MMU_CODE &&
	       (ea - XI_MMU_CODE) / XI_MMU_PAGE < g_code_pages;
}

/*
 * The first touch of a page in a freed block, interrupts off. In check mode, a
 * load from a page that is not all zeros is a read of freed memory before any
 * write: count it as stale and keep its EA and PC for the beat.
 */
static int page_is_zero(const uint8_t *p);

static void freed_stale(uint32_t page, uint32_t pc, const uint8_t *contents)
{
	if (!page_is_zero(contents)) {
		stat_inc(&g_st.freed_stale);
		stat_inc(&g_st.reg[region_of(&g_regmap, page * XI_MMU_PAGE)]
				  [XI_REGC_STALE]);
		stat_set(&g_st.last_stale_ea, page * XI_MMU_PAGE);
		stat_set(&g_st.last_stale_pc, pc);
	}
}

static void freed_touch(uint32_t page, int load, uint32_t pc,
			const uint8_t *contents)
{
	g_flags[page] &= (uint8_t)~F_FREED;
	stat_inc(&g_st.freed_touched);
	if (load) {
		stat_inc(&g_st.freed_loads);
		if (g_discard == XI_MMU_DISCARD_CHECK)
			stat_inc(&g_st.reg[region_of(&g_regmap,
						     page * XI_MMU_PAGE)]
					  [XI_REGC_FIRST_LOAD]);
	}
	if (g_discard == XI_MMU_DISCARD_CHECK && load && contents)
		freed_stale(page, pc, contents);
}

/*
 * The same from the fast path. A page with no frame that is swapped out or
 * being taken back is left to the slow path, which counts the touch once the
 * page is in.
 */
static inline void freed_fast(uint32_t page, uint32_t dsisr, uint32_t srr0)
{
	if (!(g_flags[page] & F_FREED))
		return;
	uint32_t f = g_frame_of[page];

	if (!f && (g_flags[page] & (F_SWAP | F_BUSY)))
		return;
	freed_touch(page, !(dsisr & DSISR_STORE), srr0,
		    f ? frame_ptr(f) : NULL);
}

/*
 * Called from the DSI entry in exception context. Returns 1 when mapped (retry
 * the access), 0 for the slow path, 2 for libogc's handler (not ours). For an
 * access that straddles two pages, the second page is mapped too when it can
 * be.
 */
int xi_mmu_dsi_fast(uint32_t dar, uint32_t dsisr, uint32_t srr0)
{
	(void)srr0;
	if (!g_ready || !(dsisr & DSISR_NO_PTE))
		return 2;
	/* a data read of the code region (constants, jump tables) */
	if (in_code(dar))
		return code_fast_map((dar - XI_MMU_CODE) / XI_MMU_PAGE);
	if (dar >= XI_MMU_WINDOW)
		return 2;
	uint32_t page = dar / XI_MMU_PAGE;

	if (!is_committed(page)) {
		stat_inc(&g_st.refused);
		stat_set(&g_st.last_refused_ea, dar);
		return 2;
	}
	if (pte_find(page * XI_MMU_PAGE)) {
		stat_inc(&g_st.dsi_mapped);
		stat_set(&g_st.last_dsi_mapped_dar, dar);
		if (!g_pte_old) {
			/*
			 * A "no PTE" DSI whose DAR page has a PTE: the access
			 * straddles into the next page, which is the missing
			 * one. Map that page here, or point DAR at it for the
			 * slow entry. Mapping the DAR page again would retry
			 * forever when the next page is swapped out.
			 */
			uint32_t next = page + 1u;

			if (next >= PAGES || !is_committed(next)) {
				stat_inc(&g_st.refused);
				stat_set(&g_st.last_refused_ea,
					 next * XI_MMU_PAGE);
				return 2;
			}
			freed_fast(next, dsisr, srr0);
			if (fast_map(next))
				return 1;
			/* SPR 19 is DAR */
			__asm__ volatile(
				"mtspr 19,%0" ::"r"(next * XI_MMU_PAGE));
			return 0;
		}
	}
	freed_fast(page, dsisr, srr0);
	int r = fast_map(page);
	uint32_t next = (dar + 7u) / XI_MMU_PAGE;
	/*
	 * Map the second page of a straddling access too, if it has no PTE
	 * (FFXI_WII_PTEOLD: if it has no frame).
	 */
	if (r && next != page && next < PAGES && is_committed(next) &&
	    (g_pte_old ? !g_frame_of[next] : !pte_find(next * XI_MMU_PAGE))) {
		freed_fast(next, dsisr, srr0);
		fast_map(next);
	}
	return r;
}

/* Called from the ISI entry: the same for an instruction fetch. */
int xi_mmu_isi_fast(uint32_t srr0, uint32_t srr1)
{
	if (!g_ready || !(srr1 & SRR1_NO_PTE) || !in_code(srr0))
		return 2;
	return code_fast_map((srr0 - XI_MMU_CODE) / XI_MMU_PAGE);
}

/*
 * The slow path runs in the faulting thread's own context, with interrupts as
 * that thread had them.
 */

/*
 * A fatal error: logs the line and exits to the loader (xi_wii_fatal).
 * FFXI_WII_PANICOLD=1 spins on screen instead, which looks like a hang.
 */
static void panicf(const char *fmt, ...)
	__attribute__((format(printf, 1, 2), noreturn));
static void panicf(const char *fmt, ...)
{
	char line[320];
	int n = snprintf(line, sizeof(line), "[mmu] fatal: ");
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	if (g_panic_old) {
		SYS_Report("%s\n", line);
		printf("%s\n", line);
		for (;;)
			VIDEO_WaitVSync();
	}
	xi_wii_fatal(line);
}

static void panic(const char *what, uint32_t ea) __attribute__((noreturn));
static void panic(const char *what, uint32_t ea)
{
	panicf("%s at %08x", what, ea);
}

static inline uint64_t ns_since(uint64_t t0)
{
	return (uint64_t)ticks_to_microsecs(gettime() - t0) * 1000u;
}

/*
 * FFXI_WII_SWAPCHECK's hash: FNV-1a over the words, mixed with the page number
 * so a slot read back for the wrong page fails too. Never 0, which means none.
 */
static uint32_t page_hash(const uint8_t *p, uint32_t page)
{
	const uint32_t *w = (const uint32_t *)p;
	uint32_t h = 2166136261u;

	for (uint32_t i = 0; i < XI_MMU_PAGE / 4u; ++i)
		h = (h ^ w[i]) * 16777619u;
	return (h ^ (page + 1u) * 0x9E3779B1u) | 1u;
}

/* whether a frame is all zeros */
static int page_is_zero(const uint8_t *p)
{
	const uint32_t *w = (const uint32_t *)p;

	for (uint32_t i = 0; i < XI_MMU_PAGE / 4u; i += 8)
		if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] |
		    w[i + 5] | w[i + 6] | w[i + 7])
			return 0;
	return 1;
}

static void count_write(uint32_t pages, uint32_t bytes)
{
	stat_inc(&g_st.writes);
	stat_inc(&g_st.write_hist[pages <= 1u  ? 0 :
				  pages <= 3u  ? 1 :
				  pages <= 7u  ? 2 :
				  pages <= 15u ? 3 :
				  pages <= 31u ? 4 :
						 5]);
	stat_add(&g_st.write_kb, bytes >> 10);
}

static void count_slots(void)
{
	uint32_t live = g_swap_mode == 2 ? g_slots.used :
			g_swap_mode == 1 ? g_slot_top - g_nslot_free :
					   0;
	stat_set(&g_st.slots_live, live);
	stat_max(&g_st.slots_peak, live);
}

static uint32_t slot_take(void)
{
	if (g_nslot_free)
		return g_slot_free[--g_nslot_free];
	if (g_slot_top >= g_slot_cap)
		return ~0u;
	return g_slot_top++;
}

static void slot_give(uint32_t slot)
{
	g_slot_page[slot] = 0;
	if (g_swap_mode == 2)
		swap_slot_free(&g_slots, slot);
	else
		g_slot_free[g_nslot_free++] = slot;
}

static void slot_set(uint32_t page, uint32_t slot)
{
	g_slot[page] = slot + 1u;
	g_slot_page[slot] = page + 1u;
}

static int swap_write(uint32_t slot, const void *p, uint32_t pages)
{
	xi_wii_sd_pager(1);
	int ok = fseek(g_swap, (long)slot * XI_MMU_PAGE, SEEK_SET) == 0 &&
		 fwrite(p, XI_MMU_PAGE, pages, g_swap) == pages;
	xi_wii_sd_pager(0);
	return ok;
}

/*
 * Reads or writes the kept file at offset. buf is g_stage, never a guest EA.
 * Through libfat, whole groups at group offsets are whole pages of libdvm's
 * cache, so each goes to the card in one transfer.
 */
static int kept_io_raw(int out, uint32_t offset, uint8_t *buf, uint32_t bytes)
{
#if defined(XI_WII_XIWL)
	if (g_swap_fixed) {
		WlResult r = out ? wl_platform_fs_write_at(g_swap_fixed, offset,
							   buf, bytes) :
				   wl_platform_fs_read_at(g_swap_fixed, offset,
							  buf, bytes);
		return r == WL_OK;
	}
#endif
	LWP_MutexLock(g_io_lock);
	int ok = lseek(g_swap_fd, (off_t)offset, SEEK_SET) == (off_t)offset;

	for (uint32_t done = 0; ok && done < bytes;) {
		ssize_t r = out ? write(g_swap_fd, buf + done, bytes - done) :
				  read(g_swap_fd, buf + done, bytes - done);
		if (r <= 0)
			ok = 0;
		else
			done += (uint32_t)r;
	}
	LWP_MutexUnlock(g_io_lock);
#if defined(XI_WII_XIWL)
	/*
	 * FFXI_WII_SWAPREAD=card reads bypass libdvm's cache, so flush what
	 * this write left there.
	 */
	if (ok && out && g_swap_card)
		ok = fsync(g_swap_fd) == 0;
#endif
	return ok;
}

/*
 * kept_io_raw marked as the pager's own card time (xi_wii_sd_pager). The
 * cleaner runs beside the faults, so it calls kept_io_raw directly.
 */
static int kept_io(int out, uint32_t offset, uint8_t *buf, uint32_t bytes)
{
	xi_wii_sd_pager(1);
	int ok = kept_io_raw(out, offset, buf, bytes);

	xi_wii_sd_pager(0);
	return ok;
}

struct Victim {
	uint32_t page, frame;
	int dirty, zero;
};

/*
 * Writes the changed victims to the kept file, slow path's lock held. They go
 * in page order into whole free groups, one write per run, so a read-back
 * brings the neighbours too. Any left over when no group is free get a single
 * slot and a write each.
 */
static void swap_out_kept(struct Victim *v, uint32_t n, uint32_t ndirty)
{
	uint32_t idx[BATCH_MAX], m = 0;

	for (uint32_t i = 0; i < n; ++i) {
		if (!v[i].dirty)
			continue;
		uint32_t j = m++;

		for (; j > 0 && v[idx[j - 1]].page > v[i].page; --j)
			idx[j] = idx[j - 1];
		idx[j] = i;
	}
	uint32_t want = (ndirty + SWAP_GROUP - 1u) / SWAP_GROUP, rs[8], rc[8],
		 runs = 0, k = 0;
	if (want > g_stage_groups)
		want = g_stage_groups;
	swap_slots_take_groups(&g_slots, want, rs, rc, 8, &runs);
	for (uint32_t r = 0; r < runs && k < m; ++r) {
		uint32_t first = rs[r] * SWAP_GROUP, used = 0;

		for (; used < rc[r] * SWAP_GROUP && k < m; ++used, ++k) {
			const struct Victim *x = &v[idx[k]];
			uint32_t slot = first + used;

			memcpy(g_stage + used * XI_MMU_PAGE,
			       frame_ptr(x->frame), XI_MMU_PAGE);
			if (g_slot_hash)
				g_slot_hash[slot] = page_hash(
					g_stage + used * XI_MMU_PAGE, x->page);
			uint32_t old = g_slot[x->page];

			if (old)
				slot_give(old - 1u);
			swap_slot_use(&g_slots, slot);
			slot_set(x->page, slot);
			stat_inc(&g_st.written);
		}
		/*
		 * Whole groups: slots past the last page get stale stage bytes
		 * and stay free. The fixed handle writes only the pages.
		 */
		uint32_t bytes =
			(used + SWAP_GROUP - 1u) / SWAP_GROUP * GROUP_BYTES;
#if defined(XI_WII_XIWL)
		if (g_swap_fixed)
			bytes = used * XI_MMU_PAGE;
#endif
		if (!kept_io(1, first * XI_MMU_PAGE, g_stage, bytes))
			panicf("a swap write failed (kept file, slot %u, %u KB)",
			       (unsigned int)first,
			       (unsigned int)(bytes >> 10));
		count_write(used, bytes);
	}
	for (; k < m; ++k) {
		const struct Victim *x = &v[idx[k]];
		uint32_t slot = swap_slots_take_one(&g_slots);

		if (slot == ~0u)
			panicf("the swap file is full: %u slots in use (FFXI_WII_SWAP_MB), page %08x",
			       (unsigned int)g_slots.used,
			       (unsigned int)(x->page * XI_MMU_PAGE));
		memcpy(g_stage, frame_ptr(x->frame), XI_MMU_PAGE);
		if (g_slot_hash)
			g_slot_hash[slot] = page_hash(g_stage, x->page);
		if (!kept_io(1, slot * XI_MMU_PAGE, g_stage, XI_MMU_PAGE))
			panicf("a swap write failed (kept file, single slot %u)",
			       (unsigned int)slot);
		uint32_t old = g_slot[x->page];

		if (old)
			slot_give(old - 1u);
		swap_slot_use(&g_slots, slot);
		slot_set(x->page, slot);
		stat_inc(&g_st.written);
		stat_inc(&g_st.single_writes);
		count_write(1, XI_MMU_PAGE);
	}
}

/*
 * Takes back up to g_batch data frames, slow path's lock held. The clock skips
 * pinned pages and pages referenced since its last pass (clearing R). Changed
 * victims are written out together where free slots allow. A changed page of
 * all zeros is not written; it comes back as a fresh zero page. Returns the
 * number of free frames.
 */
static uint32_t reclaim(void)
{
	struct Victim v[BATCH_MAX];
	uint32_t n = 0;
	uint32_t level = IRQ_Disable();

	for (uint32_t step = 0; step < 3u * g_nframes && n < g_batch; ++step) {
		uint32_t f = g_hand;

		g_hand = (g_hand + 1u) % g_nframes;
		uint32_t pp = g_page_of[f];

		if (!pp)
			continue;
		uint32_t page = pp - 1u;

		if (g_flags[page] & (F_PIN | F_BUSY | F_CLEANING))
			continue;
		uint32_t *e = pte_find(page * XI_MMU_PAGE);

		if (g_hw_ref && e && (pte_rd(&e[1]) & PTE_R)) {
			pte_wr(&e[1], pte_rd(&e[1]) & ~PTE_R);
			__asm__ volatile("sync" ::: "memory");
			tlb_flush(page * XI_MMU_PAGE);
			continue;
		}
		pte_drop_all(page * XI_MMU_PAGE);
		if (g_flags[page] & F_AHEAD) {
			g_flags[page] &= (uint8_t)~F_AHEAD;
			stat_inc(&g_st.prefetch_dropped);
		}
		g_flags[page] |= F_BUSY;
		if (g_reuse_on)
			g_flags[page] |= F_TAKEN;
		g_frame_of[page] = 0;
		g_page_of[f] = 0;
		v[n].page = page;
		v[n].frame = f + 1u;
		v[n].dirty = (g_flags[page] & F_DIRTY) != 0;
		v[n].zero = 0;
		++n;
	}
	IRQ_Restore(level);
	/* in the clock's order, the last the most recent */
	if (g_reuse_on)
		for (uint32_t i = 0; i < n; ++i)
			reuse_evicted(&g_reuse, v[i].page);

	/* changed pages of all zeros are not written; their old copy goes */
	uint32_t ndirty = 0;

	for (uint32_t i = 0; i < n; ++i) {
		if (v[i].dirty && page_is_zero(frame_ptr(v[i].frame))) {
			stat_inc(&g_st.zero_dirty);
			if (g_zeroskip) {
				v[i].dirty = 0;
				v[i].zero = 1;
				stat_inc(&g_st.zero_skipped);
				uint32_t old = g_slot[v[i].page];

				if (old) {
					slot_give(old - 1u);
					g_slot[v[i].page] = 0;
				}
			}
		}
		ndirty += v[i].dirty;
		if (v[i].dirty) {
			stat_inc(&g_st.ev_dirty);
			stat_inc(&g_st.reg[region_of(&g_regmap,
						     v[i].page * XI_MMU_PAGE)]
					  [XI_REGC_WRITTEN]);
		} else
			stat_inc(&g_st.ev_clean);
		/* count, check: what the discard would have saved */
		if (g_flags[v[i].page] & F_FREED) {
			if (v[i].dirty) {
				stat_inc(&g_st.freed_written);
				stat_inc(&g_st.reg[region_of(
					&g_regmap, v[i].page * XI_MMU_PAGE)]
						  [XI_REGC_FREED_OUT]);
			} else
				stat_inc(&g_st.freed_dropped);
		}
	}

	/*
	 * Write the changed pages: to the kept file's groups, or to the old
	 * file as a run of fresh slots if it can grow, else a slot each.
	 */
	{
		uint32_t lv = IRQ_Disable();

		if (n) {
			if (ndirty)
				stat_inc(&g_st.reclaim_waited);
			else
				stat_inc(&g_st.reclaim_clean);
		}
		IRQ_Restore(lv);
	}
	if (ndirty) {
		if (!g_swap_mode)
			panic("out of frames, and no swap file",
			      v[0].page * XI_MMU_PAGE);
		uint64_t t0 = gettime();

		if (g_swap_mode == 2)
			swap_out_kept(v, n, ndirty);
		else {
			int batched = g_slot_top + ndirty <= g_slot_cap;
			uint32_t run = batched ? g_slot_top : 0, k = 0;

			if (batched)
				g_slot_top += ndirty;
			for (uint32_t i = 0; i < n; ++i) {
				if (!v[i].dirty)
					continue;
				uint32_t old = g_slot[v[i].page];
				uint32_t slot = batched ? run + k :
							  (old ? old - 1u :
								 slot_take());
				if (slot == ~0u)
					panic("the swap file is full",
					      v[i].page * XI_MMU_PAGE);
				if (batched) {
					memcpy(g_stage + k * XI_MMU_PAGE,
					       frame_ptr(v[i].frame),
					       XI_MMU_PAGE);
					if (old)
						slot_give(old - 1u);
				} else if (!swap_write(slot,
						       frame_ptr(v[i].frame),
						       1))
					panic("a swap write failed",
					      v[i].page * XI_MMU_PAGE);
				if (g_slot_hash)
					g_slot_hash[slot] =
						page_hash(frame_ptr(v[i].frame),
							  v[i].page);
				slot_set(v[i].page, slot);
				++k;
				stat_inc(&g_st.written);
				if (!batched)
					count_write(1, XI_MMU_PAGE);
			}
			if (batched) {
				if (!swap_write(run, g_stage, ndirty))
					panic("a swap write failed",
					      v[0].page * XI_MMU_PAGE);
				count_write(ndirty, ndirty * XI_MMU_PAGE);
			}
			fflush(g_swap);
		}
		uint64_t ns = ns_since(t0);
		/* the beat must not see half of a 64-bit add */
		uint32_t lv = IRQ_Disable();

		stat_add64(&g_st.swap_ns, ns);
		stat_add64(&g_st.write_ns, ns);
		IRQ_Restore(lv);
	}
	level = IRQ_Disable();
	for (uint32_t i = 0; i < n; ++i) {
		uint8_t fl = g_flags[v[i].page];

		if (v[i].dirty)
			fl |= F_SWAP;
		/* no copy: the next touch gets a zero page */
		if (v[i].zero)
			fl &= (uint8_t)~F_SWAP;
		fl &= (uint8_t)~(F_BUSY | F_DIRTY);
		g_flags[v[i].page] = fl;
		g_free[g_nfree++] = (uint16_t)(v[i].frame - 1u);
		stat_inc(&g_st.reclaimed);
	}
	count_used();
	count_slots();
	uint32_t free_now = g_nfree;

	IRQ_Restore(level);
	return free_now;
}

/*
 * The write-behind cleaner (FFXI_WII_CLEAN). clean_ahead.h has the protocol.
 *
 * A thread writes changed pages ahead of the clock's hand so reclaim finds
 * them clean. The card has one command path and a write call holds it for a
 * few ms. So a pass writes CLEAN_CMD_PAGES per call, checks for waiting
 * faults between calls (clean_pace), and gives up the rest after
 * CLEAN_DEFER_MS. A write that fails or hangs stops the cleaner for the run;
 * its pages stay dirty, so nothing is lost. Writes only go to freshly
 * reserved slots.
 */
struct CleanBatch {
	uint32_t n;
	uint32_t page[CLEAN_STAGE_PAGES], frame[CLEAN_STAGE_PAGES],
		slot[CLEAN_STAGE_PAGES];
	uint8_t done[CLEAN_STAGE_PAGES]; /* its bytes are on the card */
};

/* Counts why a frame was rejected, interrupts off. First reason wins. */
static void clean_scan_rejected(const struct CleanPage *p)
{
	if (!p->framed)
		++g_clean_diag.no_frame;
	else if (p->flags & (F_PIN | F_BUSY | F_FREED | F_CLEANING))
		++g_clean_diag.blocked;
	else if (p->has_pte && g_hw_ref && (p->pte_w1 & PTE_R))
		++g_clean_diag.referenced;
	else
		++g_clean_diag.unchanged;
}

/*
 * Up to max candidate pages from the g_clean_n frames after the hand, in page
 * order. Slow path's lock held. Inlined twice so the loop has no diagnostic
 * code when diagnostics are off.
 */
static inline __attribute__((always_inline)) uint32_t
clean_scan_impl(uint32_t *out, uint32_t max, int diag)
{
	uint32_t found = 0,
		 window = g_clean_n < g_nframes ? g_clean_n : g_nframes;
	for (uint32_t i = 0; i < window && found < max;) {
		/* a few frames at a time, so the game's threads keep running */
		uint32_t level = IRQ_Disable();

		for (uint32_t k = 0; k < 16u && i < window && found < max;
		     ++k, ++i) {
			uint32_t f = (g_hand + i) % g_nframes,
				 pp = g_page_of[f];
			if (diag)
				++g_clean_diag.scanned;
			if (!pp) {
				if (diag)
					++g_clean_diag.no_frame;
				continue;
			}
			uint32_t page = pp - 1u;
			uint32_t *e = pte_find(page * XI_MMU_PAGE);
			struct CleanPage cp = { g_flags[page],
						g_frame_of[page] != 0,
						e != NULL,
						e ? pte_rd(&e[1]) : 0u };
			if (!clean_candidate(&cp, g_hw_ref)) {
				if (diag)
					clean_scan_rejected(&cp);
				continue;
			}
			/* the clock drops a changed page of zeros unwritten */
			if (g_zeroskip &&
			    page_is_zero(frame_ptr(g_frame_of[page]))) {
				if (diag)
					++g_clean_diag.zero;
				continue;
			}
			if (diag)
				++g_clean_diag.candidates;
			uint32_t j = found++;

			for (; j > 0 && out[j - 1] > page; --j)
				out[j] = out[j - 1];
			out[j] = page;
		}
		IRQ_Restore(level);
	}
	return found;
}

static uint32_t clean_scan(uint32_t *out, uint32_t max)
{
	if (!g_clean_diag_on)
		return clean_scan_impl(out, max, 0);
	uint32_t level = IRQ_Disable();
	++g_clean_diag.scans;
	IRQ_Restore(level);
	return clean_scan_impl(out, max, 1);
}

/*
 * Snapshot, slow path's lock held: clears each page's C bit, copies it to the
 * bounce buffer and reserves a fresh slot. Returns the pages taken.
 */
static uint32_t clean_snapshot(struct CleanBatch *b)
{
	uint32_t cand[CLEAN_STAGE_PAGES * 2u];

	b->n = 0;
	uint32_t found = clean_scan(cand, CLEAN_STAGE_PAGES * 2u);
	/*
	 * At most a quarter of the usable frames at once: the clock skips them,
	 * and a fault must always find a victim.
	 */
	uint32_t cap = (g_nframes - g_nheld) / 4u / SWAP_GROUP * SWAP_GROUP;
	uint32_t take =
		clean_take(found, SWAP_GROUP,
			   cap < CLEAN_STAGE_PAGES ? cap : CLEAN_STAGE_PAGES);
	if (!take)
		return 0;
	uint32_t rs[8], rc[8],
		runs = 0,
		got = swap_slots_take_groups(&g_slots, take / SWAP_GROUP, rs,
					     rc, 8, &runs);
	if (g_clean_diag_on && got < take / SWAP_GROUP) {
		uint32_t level = IRQ_Disable();
		++g_clean_diag.slot_short;
		g_clean_diag.slot_missing += take - got * SWAP_GROUP;
		IRQ_Restore(level);
	}
	if (!got)
		return 0;
	uint32_t slots[CLEAN_STAGE_PAGES], ns = 0;

	for (uint32_t r = 0; r < runs; ++r)
		for (uint32_t s = rs[r] * SWAP_GROUP;
		     s < (rs[r] + rc[r]) * SWAP_GROUP && ns < CLEAN_STAGE_PAGES;
		     ++s)
			slots[ns++] = s;
	if (take > ns)
		take = ns;
	for (uint32_t i = 0; i < found && b->n < take; ++i) {
		uint32_t page = cand[i], k = b->n;
		uint32_t level = IRQ_Disable();
		uint32_t *e = pte_find(page * XI_MMU_PAGE);
		struct CleanPage cp = { g_flags[page], g_frame_of[page] != 0,
					e != NULL, e ? pte_rd(&e[1]) : 0u };
		/* the fast path may have changed it since the scan */
		if (!clean_candidate(&cp, g_hw_ref)) {
			if (g_clean_diag_on)
				++g_clean_diag.recheck;
			IRQ_Restore(level);
			continue;
		}
		uint32_t f = g_frame_of[page];
		/* clear C and flush the TLB entry so the next store sets C */
		if (e) {
			pte_wr(&e[1], pte_rd(&e[1]) & ~PTE_C);
			__asm__ volatile("sync" ::: "memory");
			tlb_flush(page * XI_MMU_PAGE);
			__asm__ volatile("sync" ::: "memory");
		}
		g_flags[page] =
			(uint8_t)((g_flags[page] & ~F_DIRTY) | F_CLEANING);
		IRQ_Restore(level);
		/* after the clear: any later store sets C again */
		memcpy(g_clean_stage + k * XI_MMU_PAGE, frame_ptr(f),
		       XI_MMU_PAGE);
		b->page[k] = page;
		b->frame[k] = f;
		b->slot[k] = slots[k];
		b->done[k] = 0;
		swap_slot_use(&g_slots, slots[k]);
		if (g_slot_hash)
			g_slot_hash[slots[k]] = page_hash(
				g_clean_stage + k * XI_MMU_PAGE, page);
		++b->n;
	}
	return b->n;
}

/*
 * Writes the batch, no lock held, in runs of neighbouring slots of up to
 * CLEAN_CMD_PAGES. Returns 0 if it stopped early (a write failed or hung, or
 * faults kept it waiting); done[] says which pages were written.
 */
static int clean_write(struct CleanBatch *b)
{
	uint32_t skips = 0;
	uint64_t t_start = gettime();

	for (uint32_t i = 0; i < b->n;) {
		uint32_t j = i + 1u;

		while (j < b->n && b->slot[j] == b->slot[j - 1] + 1u &&
		       j - i < CLEAN_CMD_PAGES)
			++j;
		/* a fault's read goes before the next command */
		for (;;) {
			if (rd_int(&g_clean_stop) || xi_wii_exiting())
				return 0;
			int pace = clean_pace(rd_u32(&g_slow_active), skips);

			if (pace == CLEAN_GO)
				break;
			if (ticks_to_millisecs(gettime() - t_start) >=
			    CLEAN_DEFER_MS)
				return 0;
			uint32_t lv = IRQ_Disable();

			if (pace == CLEAN_STOP)
				stat_inc(&g_st.clean_frozen);
			else
				stat_inc(&g_st.clean_yields);
			IRQ_Restore(lv);
			skips += pace == CLEAN_WAIT;
			usleep(pace == CLEAN_STOP ? 5000u : 1500u);
		}
		skips = 0;
		uint64_t t0 = gettime();
		int ok;
#if defined(XI_WII_XIWL)
		if (g_swap_fixed)
			ok = wl_platform_fs_write_at(
				     g_swap_fixed,
				     (uint64_t)b->slot[i] * XI_MMU_PAGE,
				     g_clean_stage + i * XI_MMU_PAGE,
				     (j - i) * XI_MMU_PAGE) == WL_OK;
		else
#endif
			ok = kept_io_raw(1, b->slot[i] * XI_MMU_PAGE,
					 g_clean_stage + i * XI_MMU_PAGE,
					 (j - i) * XI_MMU_PAGE);
		uint64_t ns = ns_since(t0);
		uint32_t ms = (uint32_t)(ns / 1000000u);
		/* the beat must not see half of a 64-bit add */
		uint32_t lv = IRQ_Disable();

		stat_add64(&g_st.clean_ns, ns);
		stat_inc(&g_st.clean_cmds);
		stat_add(&g_st.clean_kb, ((j - i) * XI_MMU_PAGE) >> 10);
		stat_max(&g_st.clean_cmd_max_ms, ms);
		IRQ_Restore(lv);
		if (!ok || ms >= CLEAN_HANG_MS) {
			g_clean_dead = ok ? 2 : 1;
			stat_set(&g_st.clean_dead, (uint32_t)g_clean_dead);
			xi_logf("[mmu] the cleaner gave up: a write of %u pages at slot %u %s (%u ms); no more writes ahead this run",
				(unsigned int)(j - i), (unsigned int)b->slot[i],
				ok ? "took too long" : "failed",
				(unsigned int)ms);
			if (ok)
				for (uint32_t k = i; k < j; ++k)
					b->done[k] = 1;
			return 0;
		}
		for (uint32_t k = i; k < j; ++k)
			b->done[k] = 1;
		i = j;
	}
	return 1;
}

/* Commit, slow path's lock held: each page by clean_verdict(). */
static void clean_commit(struct CleanBatch *b)
{
	for (uint32_t i = 0; i < b->n; ++i) {
		uint32_t page = b->page[i], slot = b->slot[i];
		uint32_t level = IRQ_Disable();
		uint32_t *e = pte_find(page * XI_MMU_PAGE);
		int v = clean_verdict(g_flags[page],
				      g_frame_of[page] == b->frame[i],
				      e != NULL, e ? pte_rd(&e[1]) : 0u, 1);
		/* never written: still dirty */
		if (v == CLEAN_CLEAN && !b->done[i])
			v = CLEAN_REDIRTIED;
		if (v == CLEAN_CLEAN) {
			uint32_t old = g_slot[page];

			if (old)
				slot_give(old - 1u);
			slot_set(page, slot);
			g_flags[page] =
				(uint8_t)((g_flags[page] & ~F_CLEANING) |
					  F_SWAP);
			stat_inc(&g_st.clean_cleaned);
		} else {
			slot_give(slot);
			if (v == CLEAN_REDIRTIED) {
				g_flags[page] = (uint8_t)((g_flags[page] &
							   ~F_CLEANING) |
							  F_DIRTY);
				if (b->done[i])
					stat_inc(&g_st.clean_dirtied);
				else
					stat_inc(&g_st.clean_failed);
			} else
				stat_inc(&g_st.clean_lost);
		}
		IRQ_Restore(level);
	}
	count_slots();
}

/*
 * Counts one lock hold for the diagnostics, even with no batch. Called just
 * before the unlock; never covers card I/O.
 */
static void clean_diag_lock(uint64_t start, uint64_t acquired)
{
	uint64_t end = gettime();
	uint64_t wait = (uint64_t)ticks_to_microsecs(acquired - start) * 1000u;
	uint64_t held = (uint64_t)ticks_to_microsecs(end - acquired) * 1000u;
	uint32_t level = IRQ_Disable();
	++g_clean_diag.locks;
	g_clean_diag.wait_ns += wait;
	g_clean_diag.held_ns += held;
	IRQ_Restore(level);
}

/* One pass: snapshot, write, commit. Returns the pages taken. */
static uint32_t clean_pass(void)
{
	static struct CleanBatch b; /* the cleaner thread's own */
	uint64_t t0 = gettime();

	LWP_MutexLock(g_slow_lock);
	uint64_t acquired = g_clean_diag_on ? gettime() : 0;
	uint32_t level = IRQ_Disable();
	int go = !rd_int(&g_clean_stop) && !g_clean_dead && !xi_wii_exiting();

	if (go)
		wr_int(&g_clean_batch, 1);
	IRQ_Restore(level);
	uint32_t n = go ? clean_snapshot(&b) : 0;

	if (!n)
		wr_int(&g_clean_batch, 0);
	uint64_t locked = ns_since(t0);

	if (g_clean_diag_on) {
		level = IRQ_Disable();
		++g_clean_diag.passes;
		g_clean_diag.no_batch += n == 0;
		g_clean_diag.taken += n;
		IRQ_Restore(level);
		clean_diag_lock(t0, acquired);
	}
	LWP_MutexUnlock(g_slow_lock);
	if (!n)
		return 0;
	level = IRQ_Disable();
	go = !rd_int(&g_clean_stop);
	if (go)
		wr_int(&g_clean_io, 1);
	IRQ_Restore(level);
	int ok = go && clean_write(&b);
	(void)ok;
	wr_int(&g_clean_io, 0);
	uint64_t t1 = gettime();

	LWP_MutexLock(g_slow_lock);
	if (g_clean_diag_on)
		acquired = gettime();
	clean_commit(&b);
	wr_int(&g_clean_batch, 0);
	locked += ns_since(t1);
	level = IRQ_Disable();
	stat_inc(&g_st.clean_batches);
	stat_add64(&g_st.clean_lock_ns, locked);
	IRQ_Restore(level);
	if (g_clean_diag_on)
		clean_diag_lock(t1, acquired);
	LWP_MutexUnlock(g_slow_lock);
	return n;
}

static void *clean_main(void *arg)
{
	(void)arg;
	for (;;) {
		if (rd_int(&g_clean_stop) || g_clean_dead || !g_clean_n ||
		    !g_ready || !clean_wanted(g_nfree, g_clean_n)) {
			usleep(CLEAN_IDLE_US);
			continue;
		}
		/* the game is stalled on the pager: not even a scan */
		if (rd_u32(&g_slow_active) > CLEAN_FROZEN_QUEUE) {
			uint32_t lv = IRQ_Disable();

			stat_inc(&g_st.clean_frozen);
			IRQ_Restore(lv);
			usleep(5000);
			continue;
		}
		if (!clean_pass())
			usleep(CLEAN_IDLE_US);
	}
	return NULL;
}

int xi_mmu_clean_set(uint32_t frames)
{
	if (!g_ready)
		return 0;
	if (frames > g_nframes)
		frames = g_nframes;
	if (!frames) {
		g_clean_n = 0;
		stat_set(&g_st.clean_n, 0);
		/* let the batch in flight finish */
		for (uint64_t t0 = gettime();
		     rd_int(&g_clean_batch) &&
		     ticks_to_millisecs(gettime() - t0) < 2000u;)
			usleep(2000);
		return 0;
	}
	const char *why = NULL;

	if (g_swap_mode != 2)
		why = "it needs the kept swap file (FFXI_WII_SWAPOLD=0)";
	else if (!g_hw_change)
		why = "the hardware keeps no changed bit";
	else if (g_pte_old)
		why = "FFXI_WII_PTEOLD=1";
	else if (g_nframes - g_nheld < 64u)
		why = "fewer than 64 frames (a fault must always find a victim among those not being cleaned)";
#if defined(XI_WII_XIWL)
	else if (g_swap_card)
		why = "FFXI_WII_SWAPREAD=card";
#endif
	else if (g_clean_dead)
		why = "it gave up earlier in this run";
	else if (rd_int(&g_clean_stop))
		why = "the way out is under way";
	if (!why && !g_clean_stage) {
		g_clean_stage = (uint8_t *)memalign(32, CLEAN_STAGE_PAGES *
								XI_MMU_PAGE);
		if (!g_clean_stage)
			why = "no memory for its bounce buffer";
	}
	if (!why && !g_clean_started) {
		if (LWP_CreateThread(&g_clean_thread, clean_main, NULL,
				     g_clean_stack, sizeof(g_clean_stack),
				     CLEAN_PRIO) < 0)
			why = "its thread could not be made";
		else
			g_clean_started = 1;
	}
	if (why) {
		xi_logf("[mmu] FFXI_WII_CLEAN=%u: no write-behind cleaner: %s",
			(unsigned int)frames, why);
		g_clean_n = 0;
		stat_set(&g_st.clean_n, 0);
		return 0;
	}
	g_clean_n = frames;
	stat_set(&g_st.clean_n, frames);
	xi_logf("[mmu] cleaner: %u frames ahead of the hand while fewer than %u are free, %u KB calls, paused above %u waiting faults (%s)",
		(unsigned int)frames, (unsigned int)frames,
		(unsigned int)(CLEAN_CMD_PAGES * XI_MMU_PAGE >> 10),
		(unsigned int)CLEAN_FROZEN_QUEUE,
#if defined(XI_WII_XIWL)
		g_swap_fixed ? "xiwl's fixed handle" : "through libfat's fd");
#else
		"through libfat's fd");
#endif
	return 1;
}

uint32_t xi_mmu_clean_get(void)
{
	return g_ready ? g_clean_n : 0u;
}

/*
 * FFXI_WII_REUSE=1: the fault's class, set before it is served. The slow path's
 * lock is held, so whether the page has a frame cannot change.
 */
static void reuse_classify(uint32_t page)
{
	uint32_t level = IRQ_Disable();
	int framed = g_frame_of[page] != 0,
	    taken = (g_flags[page] & F_TAKEN) != 0;
	IRQ_Restore(level);
	if (framed)
		g_reuse_class = XI_MMU_REUSE_NONE;
	else if (!taken)
		g_reuse_class = XI_MMU_REUSE_COLD;
	else {
		uint32_t d = reuse_back(&g_reuse, page);

		g_reuse_class = d == REUSE_FAR ? XI_MMU_REUSE_FAR : d / 256u;
	}
}

static void data_fault(uint32_t ea, int load, uint32_t pc)
{
	uint32_t page = ea / XI_MMU_PAGE;

	if (g_reuse_on && page < PAGES)
		reuse_classify(page);
	/* check mode: a load is the first touch of a freed page */
	int freed_check = 0;

	for (;;) {
		uint32_t level = IRQ_Disable();

		if (!is_committed(page)) {
			IRQ_Restore(level);
			panic("a touch of a page that is not committed (slow path)",
			      ea);
		}
		/* its first touch since the free */
		if (g_flags[page] & F_FREED) {
			if ((g_flags[page] & F_SWAP) && !g_frame_of[page]) {
				stat_inc(&g_st.freed_swapin);
				stat_inc(&g_st.reg[region_of(&g_regmap, ea)]
						  [XI_REGC_FREED_IN]);
			}
			freed_touch(page, load, pc, NULL);
			freed_check = g_discard == XI_MMU_DISCARD_CHECK && load;
		}
		/* mapped meanwhile, or only its PTE was gone */
		if (g_frame_of[page]) {
			if (freed_check)
				freed_stale(page, pc,
					    frame_ptr(g_frame_of[page]));
			fast_map(page);
			IRQ_Restore(level);
			return;
		}
		if (!g_nfree) {
			IRQ_Restore(level);
			if (!reclaim())
				panic("out of frames: every frame pinned or in motion",
				      ea);
			continue;
		}
		uint32_t f = (uint32_t)g_free[--g_nfree] + 1u;

		g_flags[page] |= F_BUSY;
		count_used();
		IRQ_Restore(level);
		uint8_t *p = frame_ptr(f);

		if (g_flags[page] & F_SWAP) {
			/*
			 * Read ahead: FFXI_WII_AHEAD slots from this page's
			 * on, rounded to whole groups in the kept file, in one
			 * read. The other pages in them go into free frames
			 * and are mapped on first touch. The old file reads
			 * BATCH slots, as they were written.
			 */
			uint64_t t0 = gettime();
			uint32_t slot = g_slot[page] - 1u, lo = slot, hi;
			/* exact reads: which window slots were read */
			uint8_t rd[WINDOW_MAX];
			/* how many were read; ~0u: the whole window */
			uint32_t rd_slots = ~0u;
			{
				/*
				 * The slot must belong to this page and be in
				 * use. A bookkeeping slip would otherwise hand
				 * back another page's bytes unseen.
				 */
				uint32_t cap =
					g_swap_mode == 2 ?
						g_slots.groups * SWAP_GROUP :
						g_slot_cap;
				if (g_slot_check &&
				    (!g_slot[page] || slot >= cap ||
				     g_slot_page[slot] != page + 1u ||
				     (g_swap_mode == 2 &&
				      !swap_slot_used(&g_slots, slot))))
					panicf("page %08x is in the swap file, but its slot does not hold it: slot %d of %u, its page %d, %s",
					       (unsigned int)ea & ~0xFFFu,
					       (int)slot, (unsigned int)cap,
					       slot < cap ?
						       (int)g_slot_page[slot] -
							       1 :
						       -1,
					       g_swap_mode == 2 && slot < cap &&
							       !swap_slot_used(
								       &g_slots,
								       slot) ?
						       "free" :
						       "in use");
			}
			if (g_swap_mode == 2) {
				hi = slot + g_ahead;
				int exact = 0;
#if defined(XI_WII_XIWL)
				exact = g_swap_fixed && !g_ahead_old;
				if (!g_swap_card)
#endif
				{
					/*
					 * Whole groups: the page's own and
					 * those FFXI_WII_AHEAD fully covers.
					 * Exact reads use the same window and
					 * read fewer of its slots.
					 */
					lo = slot / SWAP_GROUP * SWAP_GROUP;
					hi = hi / SWAP_GROUP * SWAP_GROUP;
					if (hi < lo + SWAP_GROUP)
						hi = lo + SWAP_GROUP;
				}
				if (hi - lo > g_stage_groups * SWAP_GROUP)
					hi = lo + g_stage_groups * SWAP_GROUP;
				if (exact && hi - lo > WINDOW_MAX)
					hi = lo + WINDOW_MAX;
				if (hi > g_slots.groups * SWAP_GROUP)
					hi = g_slots.groups * SWAP_GROUP;
				int ok = 1;

				if (exact) {
					/*
					 * Exact reads: the fault's own slot
					 * and those whose page is out and has
					 * a free frame to go to, in runs
					 * (swap_read_plan).
					 */
					uint8_t want[WINDOW_MAX];
					uint32_t rs[PLAN_RUNS], rc[PLAN_RUNS],
						placeable = 0;
					uint32_t lv = IRQ_Disable();

					for (uint32_t k = lo; k < hi; ++k) {
						uint32_t pp = g_slot_page[k],
							 q = pp - 1u;
						want[k - lo] =
							k == slot ||
							(pp &&
							 placeable < g_nfree &&
							 is_committed(q) &&
							 (g_flags[q] &
							  F_SWAP) &&
							 !(g_flags[q] &
							   F_BUSY) &&
							 !g_frame_of[q] &&
							 g_slot[q] == k + 1u);
						placeable += k != slot &&
							     want[k - lo];
					}
					IRQ_Restore(lv);
					uint32_t runs = swap_read_plan(
							 want, hi - lo,
							 g_ahead_gap, rs, rc,
							 PLAN_RUNS),
						 got = 0;
					memset(rd, 0, hi - lo);
					for (uint32_t r = 0; ok && r < runs;
					     ++r) {
						uint32_t at =
							rs[r] * XI_MMU_PAGE;

						ok = kept_io(
							0,
							lo * XI_MMU_PAGE + at,
							g_stage + at,
							rc[r] * XI_MMU_PAGE);
						memset(rd + rs[r], 1, rc[r]);
						got += rc[r];
					}
					rd_slots = got;
					stat_add(&g_st.read_runs, runs);
					stat_add(&g_st.ahead_skipped,
						 (hi - lo) - got);
				}
#if defined(XI_WII_XIWL)
				else if (g_swap_card) {
					xi_wii_sd_pager(1);
					ok = wl_platform_fs_read_at(
						     g_swap_card,
						     (uint64_t)lo * XI_MMU_PAGE,
						     g_stage,
						     (hi - lo) * XI_MMU_PAGE) ==
					     WL_OK;
					xi_wii_sd_pager(0);
					stat_inc(&g_st.read_runs);
				}
#endif
				else {
					ok = kept_io(0, lo * XI_MMU_PAGE,
						     g_stage,
						     (hi - lo) * XI_MMU_PAGE);
					stat_inc(&g_st.read_runs);
				}
				if (!ok)
					panicf("a swap read failed (kept file, slots %u-%u) at %08x",
					       (unsigned int)lo,
					       (unsigned int)hi,
					       (unsigned int)ea);
			} else {
				hi = slot + BATCH;
				if (hi > g_slot_top)
					hi = g_slot_top;
				xi_wii_sd_pager(1);
				int ok = fseek(g_swap, (long)slot * XI_MMU_PAGE,
					       SEEK_SET) == 0 &&
					 fread(g_stage, XI_MMU_PAGE, hi - lo,
					       g_swap) == hi - lo;
				xi_wii_sd_pager(0);
				stat_inc(&g_st.read_runs);
				if (!ok)
					panic("a swap read failed", ea);
			}
			uint64_t ns = ns_since(t0);
			/* the beat must not see half of a 64-bit add */
			uint32_t lv0 = IRQ_Disable();

			stat_add64(&g_st.swap_ns, ns);
			stat_add64(&g_st.read_ns, ns);
			IRQ_Restore(lv0);
			stat_add(&g_st.read_kb,
				 ((rd_slots == ~0u ? hi - lo : rd_slots) *
				  XI_MMU_PAGE) >>
					 10);
			const uint8_t *mine =
				g_stage + (slot - lo) * XI_MMU_PAGE;
			if (g_slot_hash) {
				uint32_t h = page_hash(mine, page);

				if (h != g_slot_hash[slot])
					panicf("FFXI_WII_SWAPCHECK: page %08x read back from slot %u hashes %08x, written as %08x",
					       (unsigned int)ea & ~0xFFFu,
					       (unsigned int)slot,
					       (unsigned int)h,
					       (unsigned int)g_slot_hash[slot]);
				stat_inc(&g_st.checked);
			}
			memcpy(p, mine, XI_MMU_PAGE);
			stat_inc(&g_st.read);
			stat_inc(&g_st.reg[region_of(&g_regmap, ea)]
					  [XI_REGC_READ]);
			for (uint32_t k = lo; k < hi; ++k) {
				uint32_t pp = k == slot || (rd_slots != ~0u &&
							    !rd[k - lo]) ?
						      0 :
						      g_slot_page[k];
				if (!pp)
					continue;
				uint32_t q = pp - 1u;
				const uint8_t *src =
					g_stage + (k - lo) * XI_MMU_PAGE;
				/*
				 * Hash the stage's copy, not the frame: once
				 * interrupts are on, another thread may map the
				 * page and write to it.
				 */
				uint32_t h = g_slot_hash ? page_hash(src, q) :
							   0u,
					 want = 0;
				int got = 0;
				uint32_t lv = IRQ_Disable();

				if (g_nfree && is_committed(q) &&
				    (g_flags[q] & F_SWAP) &&
				    !(g_flags[q] & F_BUSY) && !g_frame_of[q] &&
				    g_slot[q] == k + 1u) {
					uint32_t qf =
						(uint32_t)g_free[--g_nfree] +
						1u;
					memcpy(frame_ptr(qf), src, XI_MMU_PAGE);
					g_frame_of[q] = (uint16_t)qf;
					g_page_of[qf - 1u] = q + 1u;
					g_flags[q] = (uint8_t)((g_flags[q] &
								~F_DIRTY) |
							       F_AHEAD);
					count_used();
					stat_inc(&g_st.prefetched);
					want = g_slot_hash ? g_slot_hash[k] : 0;
					got = 1;
				}
				IRQ_Restore(lv);
				if (got && g_reuse_on)
					reuse_forget(&g_reuse, q);
				if (want) {
					if (h != want)
						panicf("FFXI_WII_SWAPCHECK: page %08x read ahead from slot %u (with page %08x's) hashes %08x, written as %08x",
						       (unsigned int)q *
							       XI_MMU_PAGE,
						       (unsigned int)k,
						       (unsigned int)ea &
							       ~0xFFFu,
						       (unsigned int)h,
						       (unsigned int)want);
					stat_inc(&g_st.checked);
				}
			}
		} else
			zero_frame(p);
		level = IRQ_Disable();
		if (freed_check)
			freed_stale(page, pc, p);
		g_frame_of[page] = (uint16_t)f;
		g_page_of[f - 1u] = page + 1u;
		g_flags[page] &= (uint8_t)~(F_BUSY | F_DIRTY);
		pte_insert(page * XI_MMU_PAGE, phys_of(p), PTE_PP_RW);
		IRQ_Restore(level);
		return;
	}
}

static void code_fault(uint32_t ea)
{
	uint32_t cpage = (ea - XI_MMU_CODE) / XI_MMU_PAGE;
	uint32_t level = IRQ_Disable();

	if (code_fast_map(cpage)) {
		IRQ_Restore(level);
		return;
	}
	uint32_t f;

	if (g_ncfree)
		f = (uint32_t)g_cfree[--g_ncfree] + 1u;
	else {
		/* the clock over the code frames: a victim is just dropped */
		for (;;) {
			uint32_t c = g_chand;

			g_chand = (g_chand + 1u) % g_ncframes;
			uint32_t cp = g_cpage_of[c];

			if (!cp)
				continue;
			uint32_t vea = XI_MMU_CODE + (cp - 1u) * XI_MMU_PAGE;
			uint32_t *e = pte_find(vea);

			if (g_hw_ref && e && (pte_rd(&e[1]) & PTE_R)) {
				pte_wr(&e[1], pte_rd(&e[1]) & ~PTE_R);
				__asm__ volatile("sync" ::: "memory");
				tlb_flush(vea);
				continue;
			}
			pte_drop_all(vea);
			g_cframe_of[cp - 1u] = 0;
			g_cpage_of[c] = 0;
			f = c + 1u;
			stat_inc(&g_st.code_reclaimed);
			break;
		}
	}
	IRQ_Restore(level);
	uint8_t *p = g_cframes + (f - 1u) * XI_MMU_PAGE;
	uint64_t t0 = gettime();
	/* code page reads count as the pager's card time too */
	xi_wii_sd_pager(1);
	int ok = fseek(g_code, (long)cpage * XI_MMU_PAGE, SEEK_SET) == 0 &&
		 fread(p, 1, XI_MMU_PAGE, g_code) != 0;
	xi_wii_sd_pager(0);
	if (!ok)
		panic("a code page could not be read", ea);
	DCStoreRange(p, XI_MMU_PAGE);
	ICInvalidateRange(p, XI_MMU_PAGE);
	uint64_t ns = ns_since(t0);

	level = IRQ_Disable();
	stat_add64(&g_st.code_ns, ns);
	g_cframe_of[cpage] = (uint16_t)f;
	g_cpage_of[f - 1u] = cpage + 1u;
	code_fast_map(cpage);
	IRQ_Restore(level);
}

/*
 * Called from the trampoline with the slow entry's frame: kind at +4 (1 data,
 * 2 instruction fetch), SRR0 at +0x90, DAR at +0xA8, DSISR at +0xAC. One fault
 * at a time; the others wait on the lock.
 */
void xi_mmu_slow(uint8_t *frame)
{
	uint32_t kind = *(uint32_t *)(frame + 4),
		 srr0 = *(uint32_t *)(frame + 0x90),
		 dar = *(uint32_t *)(frame + 0xA8);
	uint32_t ea = kind == 2 ? srr0 : dar;
	/* the wait for the lock counts as the fault's time */
	uint64_t t0 = gettime();
	/*
	 * During shutdown a new fault from a game thread parks here, before the
	 * lock, so no swap or code I/O starts (exit_wii.h).
	 */
	if (xi_wii_exiting() && xi_wii_exit_parkable())
		xi_wii_exit_park("a pager fault");
	{
		/* the cleaner reads this without the lock */
		uint32_t lv = IRQ_Disable();

		wr_u32(&g_slow_active, rd_u32(&g_slow_active) + 1u);
		IRQ_Restore(lv);
	}
	LWP_MutexLock(g_slow_lock);
	/* FFXI_WII_REUSE's time starts here, without other faults' reads */
	uint64_t t1 = gettime();

	stat_inc(&g_st.slow);
	g_reuse_class = XI_MMU_REUSE_NONE;
	int code = in_code(ea);

	stat_inc(&g_st.reg[code ? XI_REG_CODE : region_of(&g_regmap, ea)]
			  [XI_REGC_SLOW]);
	if (code) {
		g_reuse_class = XI_MMU_REUSE_CODE;
		code_fault(ea);
	} else
		data_fault(ea, !(*(uint32_t *)(frame + 0xAC) & DSISR_STORE),
			   srr0);
	/*
	 * A thread holding the guest lock keeps every other guest thread
	 * waiting. The game's own thread is the one that presents.
	 */
	uint64_t t2 = gettime();
	uint32_t us = (uint32_t)ticks_to_microsecs(t2 - t0),
		 own_us = (uint32_t)ticks_to_microsecs(t2 - t1);
	int locked = gt_holds && gt_holds(), game = gt_is_game && gt_is_game();
	/* the beat reads these and resets the longest */
	uint32_t level = IRQ_Disable();

	stat_add64(&g_st.slow_ns, (uint64_t)us * 1000u);
	if (locked)
		stat_add64(&g_st.locked_ns, (uint64_t)us * 1000u);
	if (game)
		stat_add64(&g_st.game_ns, (uint64_t)us * 1000u);
	stat_max(&g_st.fault_max_us, us);
	if (!code) {
		++g_data_slow;
		g_data_ns += (uint64_t)own_us * 1000u;
	}
	if (g_reuse_on) {
		++g_rs.n[g_reuse_class];
		g_rs.us[g_reuse_class] += own_us;
		g_rs.dropped = g_reuse.dropped;
	}
	wr_u32(&g_slow_active, rd_u32(&g_slow_active) - 1u);
	IRQ_Restore(level);
	LWP_MutexUnlock(g_slow_lock);
}

/* Set-up */

/*
 * Checks whether this machine keeps R and C in the table: maps a page with
 * both clear, reads it, then writes it.
 */
static void check_rc(void)
{
	/* below the 1 MB that gwin never hands out */
	const uint32_t ea = 0x000FF000u;

	/* so that the insert leaves both clear */
	g_hw_ref = 1;
	g_hw_change = 1;
	xi_mmu_commit(ea, XI_MMU_PAGE);
	uint32_t *p = (uint32_t *)(uintptr_t)ea;
	uint32_t sink = __atomic_load_n(p, __ATOMIC_RELAXED);
	(void)sink;
	uint32_t level = IRQ_Disable();
	uint32_t *e = pte_find(ea);
	int r = e && (pte_rd(&e[1]) & PTE_R);

	IRQ_Restore(level);
	__atomic_store_n(p, 1, __ATOMIC_RELAXED);
	level = IRQ_Disable();
	e = pte_find(ea);
	int c = e && (pte_rd(&e[1]) & PTE_C);

	IRQ_Restore(level);
	xi_mmu_decommit(ea, XI_MMU_PAGE);
	g_hw_ref = r;
	g_hw_change = c;
	__atomic_store_n(&g_st.hw_ref, (uint8_t)r, __ATOMIC_RELAXED);
	__atomic_store_n(&g_st.hw_change, (uint8_t)c, __ATOMIC_RELAXED);
}

static int env_is(const char *name, const char *value)
{
	const char *e = getenv(name);

	return e && !strcmp(e, value);
}

/*
 * The old swap file (FFXI_WII_SWAPOLD=1, and the fallback): made anew each run,
 * with slots handed out at its end.
 */
static int old_open(const char *swap_path)
{
	g_swap = fopen(swap_path, "w+b");
	/* the file grows as it is used, up to the window's size */
	g_slot_cap = PAGES;
	g_slot_free = (uint32_t *)malloc(g_slot_cap * sizeof(uint32_t));
	g_slot_page = (uint32_t *)calloc(PAGES, sizeof(uint32_t));
	g_stage_bytes = BATCH * XI_MMU_PAGE;
	if (!g_swap || !g_slot_free || !g_slot_page) {
		xi_logf("[mmu] no swap file at %s", swap_path);
		if (g_swap)
			fclose(g_swap);
		g_swap = NULL;
		return 0;
	}
	/* writes are whole pages already */
	setvbuf(g_swap, NULL, _IONBF, 0);
	g_swap_mode = 1;
	xi_logf("[mmu] the swap file %s: the old one (FFXI_WII_SWAPOLD=1: made anew, grown as it is used)",
		swap_path);
	return 1;
}

/*
 * The kept file: FFXI_WII_SWAP_MB (default 256) of slots plus KEPT_PAD. It is
 * made or grown once with ftruncate (FatFs allocates clusters, writes no data)
 * and synced, so its size is in the card's directory and no run leaks
 * clusters. It is never shrunk; its bytes mean nothing across runs.
 */
static uint32_t kept_mb(void)
{
	const char *e = getenv("FFXI_WII_SWAP_MB");
	uint32_t mb = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 256u;

	return mb < 8u ? 8u : mb > 1024u ? 1024u : mb;
}

static int kept_open(const char *swap_path)
{
	uint32_t mb = kept_mb();
	uint32_t groups = mb * ((1u << 20) / GROUP_BYTES),
		 slots = groups * SWAP_GROUP;
	off_t want = (off_t)groups * GROUP_BYTES + KEPT_PAD;
	uint64_t t0 = gettime();
	int fd = open(swap_path, O_RDWR | O_CREAT, 0644);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0) {
		xi_logf("[mmu] the swap file %s could not be opened: the old one instead",
			swap_path);
		if (fd >= 0)
			close(fd);
		return 0;
	}
	const char *how = "kept";

	if (st.st_size < want) {
		how = st.st_size ? "grown" : "made";
		if (ftruncate(fd, want) != 0 || fsync(fd) != 0) {
			xi_logf("[mmu] the swap file %s could not be %s to %u MB (the card full?): the old one instead",
				swap_path, how, (unsigned int)(want >> 20));
			close(fd);
			return 0;
		}
	}
	uint32_t ms = (uint32_t)ticks_to_millisecs(gettime() - t0);
	const char *fixed = "";
#if defined(XI_WII_XIWL)
	/*
	 * Use xiwl's fixed-size handle. Close the libfat fd first: the file
	 * must never be open twice. If xiwl cannot open it, reopen the fd.
	 */
	if (!env_is("FFXI_WII_SWAPSYNCOLD", "1")) {
		close(fd);
		WlResult r = wl_platform_fs_open(swap_path, WL_FILE_FIXED,
						 &g_swap_fixed);
		if (r == WL_OK) {
			fd = -1;
			fixed = "; xiwl's fixed-size handle: every sector straight to and from the card, never synced";
			const char *e = getenv("FFXI_WII_SWAPBATCH");

			g_batch = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 32u;
			g_batch = g_batch < 8u	      ? 8u :
				  g_batch > BATCH_MAX ? BATCH_MAX :
							g_batch;
		} else {
			g_swap_fixed = NULL;
			fd = open(swap_path, O_RDWR);
			fixed = "; no fixed-size handle (xiwl could not): through libfat";
			xi_logf("[mmu] the swap file %s: xiwl's fixed-size handle not had (%s): through libfat as before",
				swap_path, wl_result_name(r));
			if (fd < 0) {
				xi_logf("[mmu] the swap file %s could not be opened again: the old one instead",
					swap_path);
				return 0;
			}
		}
	} else
		fixed = "; FFXI_WII_SWAPSYNCOLD=1: through libfat";
#endif
	g_stage_groups =
		(SWAP_GROUP - 1u + g_ahead + SWAP_GROUP - 1u) / SWAP_GROUP;
	if (g_stage_groups < (g_batch + SWAP_GROUP - 1u) / SWAP_GROUP)
		g_stage_groups = (g_batch + SWAP_GROUP - 1u) / SWAP_GROUP;
	g_slot_page = (uint32_t *)calloc(slots, sizeof(uint32_t));
	uint8_t *live = (uint8_t *)malloc(groups);
	uint32_t *bits = (uint32_t *)malloc((slots + 31u) / 32u * 4u);

	g_stage_bytes = g_stage_groups * GROUP_BYTES;
	if (!g_slot_page || !live || !bits) {
		xi_logf("[mmu] out of memory for the swap file's tables (%u slots): the old file instead",
			(unsigned int)slots);
		free(g_slot_page);
		free(live);
		free(bits);
		g_slot_page = NULL;
		if (fd >= 0)
			close(fd);
#if defined(XI_WII_XIWL)
		if (g_swap_fixed) {
			wl_platform_fs_close(g_swap_fixed);
			g_swap_fixed = NULL;
		}
#endif
		g_batch = BATCH;
		return 0;
	}
	swap_slots_init(&g_slots, groups, live, bits);
	g_swap_fd = fd;
	g_swap_mode = 2;
	stat_set(&g_st.slots_cap, slots);
	const char *rd = "through libfat, whole groups";
#if defined(XI_WII_XIWL)
	/*
	 * FFXI_WII_SWAPREAD=card reads straight from the card through xiwl's
	 * read-only handle, with a sync after each write. Only for a file kept
	 * from an earlier run: libdvm's cache may still hold old bytes of
	 * clusters made or grown in this run.
	 */
	if (g_swap_fixed) {
		rd = g_ahead_old ?
			     "straight from the card, whole groups (FFXI_WII_AHEADOLD=1)" :
			     "straight from the card, only the slots of pages out (FFXI_WII_AHEADOLD=1: whole groups)";
		stat_set(&g_st.swap_fixed, 1);
	} else if (env_is("FFXI_WII_SWAPREAD", "card")) {
		if (strcmp(how, "kept") != 0)
			rd = "through libfat, whole groups (FFXI_WII_SWAPREAD=card takes a file kept from an earlier run)";
		else if (wl_platform_fs_open(swap_path, WL_FILE_READ,
					     &g_swap_card) == WL_OK)
			rd = "straight from the card (FFXI_WII_SWAPREAD=card), a sync after each write";
		else {
			g_swap_card = NULL;
			rd = "through libfat, whole groups (FFXI_WII_SWAPREAD=card: no xiwl handle)";
		}
	}
#endif
	stat_set(&g_st.batch, g_batch);
	xi_logf("[mmu] the swap file %s: %s, %u MB in %u slots (groups of %u KB), in %u ms; read %u pages from a fault on, %s; up to %u pages taken back at once%s",
		swap_path, how, (unsigned int)mb, (unsigned int)slots,
		(unsigned int)(GROUP_BYTES >> 10), (unsigned int)ms,
		(unsigned int)g_ahead, rd, (unsigned int)g_batch, fixed);
	/*
	 * A group is whole pages of libdvm's cache only when the card's
	 * clusters are, and its data area starts on a page. Otherwise libdvm
	 * loads a page or two before each group write. Logged so the run's
	 * numbers can be read.
	 */
	struct XiSdLayout ly;

	xi_wii_sd_layout(&ly);
	if (!ly.cluster_sectors || !ly.page_sectors)
		xi_logf("[mmu] the swap file's groups against libdvm's cache: the card's layout is not known");
	else {
		int whole = GROUP_BYTES % (ly.page_sectors * 512u) == 0 &&
			    ly.cluster_sectors % ly.page_sectors == 0 &&
			    ly.data_sector % ly.page_sectors == 0;
		xi_logf("[mmu] the swap file's groups %s whole pages of libdvm's cache: clusters of %u KB, the data at sector %u (%s), pages of %u KB%s",
			whole ? "are" : "are NOT",
			(unsigned int)(ly.cluster_sectors / 2u),
			(unsigned int)ly.data_sector,
			ly.data_sector % ly.page_sectors == 0 ? "on a page" :
								"not on a page",
			(unsigned int)(ly.page_sectors / 2u),
			whole ? "" :
				": each group's write loads a page or two first (FFXI_WII_SWAPOLD=1 is the other choice)");
	}
	return 1;
}

static int reuse_wanted(uint32_t *mb_out)
{
	const char *e = getenv("FFXI_WII_REUSE");

	if (!e || !e[0] || e[0] == '0')
		return 0;
	const char *m = getenv("FFXI_WII_REUSE_MB");
	uint32_t mb = m && atoi(m) > 0 ? (uint32_t)atoi(m) : 16u;
	*mb_out = mb > XI_MMU_REUSE_MB ? XI_MMU_REUSE_MB : mb;
	return 1;
}

/*
 * The heap KB xi_mmu_init takes before the frames: the page table with its
 * alignment waste, the pager's and swap file's tables, and some slack for
 * malloc. They land in MEM1 when it has room. UINT32_MAX when the tables do
 * not come first (FFXI_WII_FRAMES_FIRST=1, or FFXI_WII_SWAPOLD=1).
 */
uint32_t xi_mmu_tables_kb(uint32_t nframes, const char *swap_path)
{
	int swap = swap_path && *swap_path;

	if (env_is("FFXI_WII_FRAMES_FIRST", "1") ||
	    (swap && env_is("FFXI_WII_SWAPOLD", "1")))
		return UINT32_MAX;
	/* the page table, memalign'd to its own size */
	uint32_t b = 2u * (256u << 10) + PAGES * 7u + nframes * 6u;

	if (swap) {
		uint32_t groups = kept_mb() * ((1u << 20) / GROUP_BYTES),
			 slots = groups * SWAP_GROUP;
		b += slots * 4u + groups + (slots + 31u) / 32u * 4u;
		if (env_is("FFXI_WII_SWAPCHECK", "1"))
			b += slots * 4u;
	}
	uint32_t mb = 0;

	if (reuse_wanted(&mb))
		b += (uint32_t)reuse_bytes(mb * 256u);
	b += 64u << 10;
	return (b + 1023u) >> 10;
}

void xi_mmu_keep(uint32_t kb)
{
	g_keep_kb = kb;
}

/*
 * The swap staging buffer, allocated after the frames so it stays in MEM2.
 * libfat and xiwl's card reads have only been tested into MEM2.
 */
static int stage_alloc(void)
{
	if (!g_swap_mode || g_stage)
		return 1;
	g_stage = (uint8_t *)memalign(32, g_stage_bytes);
	if (!g_stage)
		xi_logf("[mmu] out of memory for the swap file's staging buffer (%u KB)",
			(unsigned int)(g_stage_bytes >> 10));
	return g_stage != NULL;
}

/*
 * Carves the page table and the pager's tables from the top of MEM1 instead
 * of using malloc (on unless FFXI_WII_TABLES_TOP=0). memalign wastes up to the
 * table's size below it, and a table that just misses MEM1 moves sbrk to MEM2
 * for good, leaving the rest of MEM1 idle.
 *
 * The page table goes at the highest 256 KB-aligned address below MEM1's top.
 * Each table goes above it, below it or to malloc, picking the placement of
 * the 3^5 that leaves malloc the least.
 */
enum {
	/* MEM1 left to the heap for small requests */
	MEM1_KEEP_KB = 16,
	CARVE_N = 5
};
struct Mem1Carve {
	uintptr_t lo, cur; /* the heap keeps [lo, cur): cur moves down */
	uintptr_t gap, gap_hi; /* above the page table: [gap, gap_hi) */
	uint8_t where[CARVE_N]; /* 0 malloc, 1 above the table, 2 under it */
	uint32_t kb_top, kb_out;
};

/*
 * Plans the carve. Returns 1 with the page table placed at *t, or 0 when MEM1
 * is too small.
 */
static int carve_plan(struct Mem1Carve *c, uint32_t htab_bytes,
		      const uint32_t bytes[CARVE_N], void **t)
{
	const uintptr_t keep = (uintptr_t)MEM1_KEEP_KB << 10;
	const uintptr_t lo = ((uintptr_t)SYS_GetArena1Lo() + 31u) &
			     ~(uintptr_t)31u,
			hi = (uintptr_t)SYS_GetArena1Hi() & ~(uintptr_t)31u;
	if (hi < lo + htab_bytes + keep)
		return 0;
	const uintptr_t at = (hi - htab_bytes) & ~(uintptr_t)(htab_bytes - 1u);

	if (at < lo + keep)
		return 0;
	memset(c, 0, sizeof(*c));
	c->lo = lo;
	c->cur = at;
	c->gap = at + htab_bytes;
	c->gap_hi = hi;
	const uintptr_t room_gap = hi - c->gap, room_under = at - lo - keep;
	uint32_t best_out = UINT32_MAX, best_gap = 0, combos = 1;

	for (unsigned int i = 0; i < CARVE_N; ++i)
		combos *= 3u;
	for (uint32_t k = 0; k < combos; ++k) {
		uintptr_t g = 0, u = 0;
		uint32_t out = 0, w = k;
		uint8_t wh[CARVE_N];

		for (unsigned int i = 0; i < CARVE_N; ++i, w /= 3u) {
			const uint32_t n = (bytes[i] + 31u) & ~31u;

			wh[i] = (uint8_t)(w % 3u);
			if (wh[i] == 1)
				g += n;
			else if (wh[i] == 2)
				u += n;
			else
				out += n;
		}
		if (g > room_gap || u > room_under)
			continue;
		if (out < best_out || (out == best_out && g > best_gap)) {
			best_out = out;
			best_gap = (uint32_t)g;
			memcpy(c->where, wh, sizeof(wh));
		}
	}
	c->kb_top = htab_bytes >> 10;
	*t = (void *)at;
	return 1;
}

/* Table i's planned place, zeroed, or NULL to use malloc. */
static void *carve_take(struct Mem1Carve *c, unsigned int i, size_t bytes)
{
	const uintptr_t n = (bytes + 31u) & ~(uintptr_t)31u;
	void *p = NULL;

	if (c->where[i] == 1) {
		p = (void *)c->gap;
		c->gap += n;
	} else if (c->where[i] == 2) {
		c->cur -= n;
		p = (void *)c->cur;
	}
	if (p) {
		memset(p, 0, bytes);
		c->kb_top += (uint32_t)(n >> 10);
	} else
		c->kb_out += (uint32_t)((bytes + 1023u) >> 10);
	return p;
}

int xi_mmu_init(uint32_t frame_bytes, const char *swap_path)
{
	if (g_ready)
		return 1;
	g_panic_old = env_is("FFXI_WII_PANICOLD", "1");
	g_zeroskip = !env_is("FFXI_WII_ZEROSKIP", "0");
	g_pte_old = env_is("FFXI_WII_PTEOLD", "1");
	g_slot_check = !env_is("FFXI_WII_SLOTCHECK", "0");
	int discard_unknown = 0;
	{
		/* FFXI_WII_DISCARD: 1 (default), 0, count, check */
		const char *dv = getenv("FFXI_WII_DISCARD");

		g_discard = freed_mode_parse(dv && *dv ? dv : "1",
					     &discard_unknown);
		stat_set(&g_st.discard, (uint32_t)g_discard);
	}
	{
		const char *e = getenv("FFXI_WII_AHEAD");

		g_ahead = e && atoi(e) > 0 ? (uint32_t)atoi(e) : BATCH;
		g_ahead = g_ahead > AHEAD_MAX ? AHEAD_MAX : g_ahead;
		g_ahead_old = env_is("FFXI_WII_AHEADOLD", "1");
		const char *gp = getenv("FFXI_WII_AHEADGAP");

		g_ahead_gap = gp && atoi(gp) >= 0 ? (uint32_t)atoi(gp) :
						    AHEAD_GAP;
		g_ahead_gap = g_ahead_gap > WINDOW_MAX ? WINDOW_MAX :
							 g_ahead_gap;
	}
	/*
	 * Allocate the frames last. The heap is still in MEM1 here, and
	 * libogc's sbrk moves to MEM2 for good at the first request MEM1
	 * cannot hold. Allocating the tables first puts them in MEM1 while it
	 * has room. FFXI_WII_FRAMES_FIRST=1 allocates the frames first.
	 */
	int frames_first = env_is("FFXI_WII_FRAMES_FIRST", "1");
	uint32_t mem1_was = (uint32_t)((uintptr_t)SYS_GetArena1Hi() -
				       (uintptr_t)SYS_GetArena1Lo());
	uint32_t mem2_was = (uint32_t)((uintptr_t)SYS_GetArena2Hi() -
				       (uintptr_t)SYS_GetArena2Lo());
	/* 32768 PTEs in 4096 groups, aligned to its size for SDR1's HTABORG */
	g_htab_bytes = 256u * 1024u;
	g_nframes = frame_bytes / XI_MMU_PAGE;
	if (g_nframes > 0xFFFFu)
		g_nframes = 0xFFFFu;
	void *t = NULL;
	struct Mem1Carve mc;
	const uint32_t tb[CARVE_N] = { PAGES * (uint32_t)sizeof(uint32_t),
				       PAGES * (uint32_t)sizeof(uint16_t),
				       PAGES,
				       g_nframes * (uint32_t)sizeof(uint32_t),
				       g_nframes * (uint32_t)sizeof(uint16_t) };
	const int top = !env_is("FFXI_WII_TABLES_TOP", "0") &&
			carve_plan(&mc, g_htab_bytes, tb, &t);
	if (top) {
		/* tables planned for malloc are allocated below */
		g_slot = (uint32_t *)carve_take(&mc, 0, tb[0]);
		g_frame_of = (uint16_t *)carve_take(&mc, 1, tb[1]);
		g_flags = (uint8_t *)carve_take(&mc, 2, tb[2]);
		g_page_of = (uint32_t *)carve_take(&mc, 3, tb[3]);
		g_free = (uint16_t *)carve_take(&mc, 4, tb[4]);
		/* the heap's MEM1 now ends below the carve */
		SYS_SetArena1Hi((void *)mc.cur);
	} else
		t = memalign(g_htab_bytes, g_htab_bytes);
	if (frames_first)
		g_frames = (uint8_t *)memalign(XI_MMU_PAGE,
					       (size_t)g_nframes * XI_MMU_PAGE);
	if (!g_free)
		g_free = (uint16_t *)malloc(g_nframes * sizeof(uint16_t));
	if (!g_page_of)
		g_page_of = (uint32_t *)calloc(g_nframes, sizeof(uint32_t));
	if (!g_frame_of)
		g_frame_of = (uint16_t *)calloc(PAGES, sizeof(uint16_t));
	if (!g_flags)
		g_flags = (uint8_t *)calloc(PAGES, 1);
	if (!g_slot)
		g_slot = (uint32_t *)calloc(PAGES, sizeof(uint32_t));
	if (top)
		xi_logf("[mmu] the tables at MEM1's top (FFXI_WII_TABLES_TOP=1): the page table at %08x, the slot table at %08x, frame_of %08x, flags %08x, page_of %08x, free %08x; %u KB carved, %u KB left to malloc, the room above the table %u KB unused; MEM1's heap %08x-%08x",
			(unsigned int)(uintptr_t)t,
			(unsigned int)(uintptr_t)g_slot,
			(unsigned int)(uintptr_t)g_frame_of,
			(unsigned int)(uintptr_t)g_flags,
			(unsigned int)(uintptr_t)g_page_of,
			(unsigned int)(uintptr_t)g_free,
			(unsigned int)mc.kb_top, (unsigned int)mc.kb_out,
			(unsigned int)((mc.gap_hi - mc.gap) >> 10),
			(unsigned int)(uintptr_t)SYS_GetArena1Lo(),
			(unsigned int)(uintptr_t)SYS_GetArena1Hi());
	if (!t || (frames_first && !g_frames) || !g_free || !g_page_of ||
	    !g_frame_of || !g_flags || !g_slot) {
		xi_logf("[mmu] out of memory for the page table, %u frames or the tables",
			g_nframes);
		return 0;
	}
	{
		uint32_t mb = 0;

		if (reuse_wanted(&mb)) {
			void *mem = malloc(reuse_bytes(mb * 256u));

			if (mem) {
				reuse_init(&g_reuse, mb * 256u, mem);
				g_rs.on = 1;
				g_rs.mb = mb;
				g_reuse_on = 1;
			}
			xi_logf("[mmu] FFXI_WII_REUSE=1: the slow faults by the MB more frames that would have saved them, up to %u MB more, %u KB%s",
				(unsigned int)mb,
				(unsigned int)(reuse_bytes(mb * 256u) >> 10),
				mem ? "" : ": no memory for it, not measured");
		}
	}
	memset(t, 0, g_htab_bytes);
	DCFlushRange(t, g_htab_bytes);
	g_htab = (uint32_t *)t;
	g_pteg_mask = (g_htab_bytes >> 6) - 1u;
	stat_set(&g_st.htab_bytes, g_htab_bytes);
	LWP_MutexInit(&g_slow_lock, false);
	LWP_MutexInit(&g_io_lock, false);

	if (swap_path && *swap_path) {
		{
			/* free space and cluster size, for reading the run */
			struct statvfs vs;

			if (statvfs(swap_path, &vs) == 0)
				xi_logf("[mmu] the card: %llu MB free of %llu MB, clusters of %u KB",
					(unsigned long long)vs.f_bavail *
							vs.f_frsize >>
						20,
					(unsigned long long)vs.f_blocks *
							vs.f_frsize >>
						20,
					(unsigned int)(vs.f_bsize >> 10));
		}
		if (env_is("FFXI_WII_SWAPOLD", "1") || !kept_open(swap_path))
			old_open(swap_path);
		if (g_swap_mode && env_is("FFXI_WII_SWAPCHECK", "1")) {
			uint32_t cap = g_swap_mode == 2 ?
					       g_slots.groups * SWAP_GROUP :
					       g_slot_cap;
			g_slot_hash = (uint32_t *)calloc(cap, sizeof(uint32_t));
			xi_logf("[mmu] FFXI_WII_SWAPCHECK=1: every slot's bytes hashed when written, checked when read back%s",
				g_slot_hash ?
					"" :
					": no memory for the hashes, not checked");
		}
	}
	stat_set(&g_st.swap_mode, (uint32_t)g_swap_mode);
	if (!frames_first) {
		/*
		 * plat_window sized the keep assuming the tables went to MEM1.
		 * Any that went to MEM2 come out of the frames, not the keep.
		 */
		uint32_t free2_kb = (uint32_t)((uintptr_t)SYS_GetArena2Hi() -
					       (uintptr_t)SYS_GetArena2Lo()) >>
				    10;
		uint32_t frames_kb = g_nframes * (XI_MMU_PAGE >> 10);

		if (g_keep_kb && free2_kb < g_keep_kb + frames_kb) {
			uint32_t kb = free2_kb > g_keep_kb + 1024u ?
					      (free2_kb - g_keep_kb) & ~63u :
					      1024u;
			xi_logf("[mmu] the tables took %u KB of MEM2, not MEM1: %u frames, not %u, so that the host keeps its %u KB",
				(unsigned int)((mem2_was >> 10) - free2_kb),
				(unsigned int)(kb / (XI_MMU_PAGE >> 10)),
				(unsigned int)g_nframes,
				(unsigned int)g_keep_kb);
			g_nframes = kb / (XI_MMU_PAGE >> 10);
		}
		g_frames = (uint8_t *)memalign(XI_MMU_PAGE,
					       (size_t)g_nframes * XI_MMU_PAGE);
		if (!g_frames) {
			xi_logf("[mmu] out of memory for %u frames", g_nframes);
			return 0;
		}
	}
	if (!stage_alloc())
		return 0;
	for (uint32_t i = 0; i < g_nframes; ++i)
		g_free[i] = (uint16_t)(g_nframes - 1u - i);
	g_nfree = g_nframes;
	stat_set(&g_st.frames, g_nframes);
	xi_logf("[mmu] the page table and the tables: MEM1 %u -> %u KB unclaimed, MEM2 %u -> %u KB (the frames %s, at %08x)",
		(unsigned int)(mem1_was >> 10),
		(unsigned int)(((uintptr_t)SYS_GetArena1Hi() -
				(uintptr_t)SYS_GetArena1Lo()) >>
			       10),
		(unsigned int)(mem2_was >> 10),
		(unsigned int)(((uintptr_t)SYS_GetArena2Hi() -
				(uintptr_t)SYS_GetArena2Lo()) >>
			       10),
		frames_first ? "first (FFXI_WII_FRAMES_FIRST=1)" : "last",
		(unsigned int)(uintptr_t)g_frames);

	/*
	 * SDR1 holds the table's physical address and size mask (HTABMASK, in
	 * 64 KB units). Segment registers 0 to 3 get Ks = Kp = 1, so PP 2 is
	 * read/write and PP 3 read only, and their VSIDs.
	 */
	uint32_t sdr1 = MEM_VIRTUAL_TO_PHYSICAL(t) |
			((g_htab_bytes >> 16) - 1u);
	uint32_t level = IRQ_Disable();

	g_xi_prev_dsi = PPCExcptGetHandler(PPC_EXCPT_DSI);
	g_xi_prev_isi = PPCExcptGetHandler(PPC_EXCPT_ISI);
	xi_mmu_table_set(sdr1, 0x60000000u | VSID_BASE);
	PPCExcptSetHandler(PPC_EXCPT_DSI, xi_mmu_dsi_entry);
	PPCExcptSetHandler(PPC_EXCPT_ISI, xi_mmu_isi_entry);
	g_ready = 1;
	IRQ_Restore(level);
	check_rc();
	xi_logf("[mmu] freed heap blocks' pages: %s%s",
		g_discard == XI_MMU_DISCARD_ON ?
			"discarded (FFXI_WII_DISCARD=0 off, =count counted only, =check also checked)" :
		g_discard == XI_MMU_DISCARD_COUNT ?
			"counted, kept (FFXI_WII_DISCARD=count)" :
		g_discard == XI_MMU_DISCARD_CHECK ?
			"counted, kept, first loads checked (FFXI_WII_DISCARD=check)" :
			"kept, as before (FFXI_WII_DISCARD=0)",
		discard_unknown ?
			"; FFXI_WII_DISCARD's value not one of 1, 0, count, check: taken as 0" :
			"");
	xi_logf("[mmu] page table %u KB, %u frames (%u MB), swap %s; the hardware keeps R %s, C %s; changed pages of zeros %s%s%s",
		g_htab_bytes >> 10, g_nframes, g_nframes / 256u,
		g_swap_mode == 2 ? "the kept file" :
		g_swap_mode == 1 ? "the old file" :
				   "none",
		g_hw_ref ? "yes" : "no", g_hw_change ? "yes" : "no",
		g_zeroskip ? "not written" : "written (FFXI_WII_ZEROSKIP=0)",
		g_pte_old ?
			"; FFXI_WII_PTEOLD=1: old PTE layout (two a page possible)" :
			"",
		g_slot_check ?
			"" :
			"; FFXI_WII_SLOTCHECK=0: swapped pages' slots not checked");
	{
		/* FFXI_WII_CLEAN=N frames ahead of the hand; default 256 */
		const char *ce = getenv("FFXI_WII_CLEAN");
		const int cn = ce && *ce ? atoi(ce) : 256;
		const char *cd = getenv("FFXI_WII_CLEAN_DIAG");

		g_clean_diag_on = cd && !strcmp(cd, "1");
		if (g_clean_diag_on)
			xi_logf("[mmu] cleaner diagnostics on: scan outcomes and lock WAIT/HELD, including empty passes");
		if (cn > 0)
			xi_mmu_clean_set((uint32_t)cn);
	}
	return 1;
}

int xi_mmu_ready(void)
{
	return g_ready;
}

int xi_mmu_code_init(const char *path, uint32_t code_bytes, uint32_t pool_bytes)
{
	if (!g_ready || g_code || !code_bytes || code_bytes > 0x20000000u)
		return 0;
	g_code_pages = (code_bytes + XI_MMU_PAGE - 1u) / XI_MMU_PAGE;
	g_ncframes = pool_bytes / XI_MMU_PAGE;
	if (g_ncframes > 0xFFFFu)
		g_ncframes = 0xFFFFu;
	if (g_ncframes < 4)
		return 0;
	g_cframes = (uint8_t *)memalign(XI_MMU_PAGE,
					(size_t)g_ncframes * XI_MMU_PAGE);
	g_cfree = (uint16_t *)malloc(g_ncframes * sizeof(uint16_t));
	g_cpage_of = (uint32_t *)calloc(g_ncframes, sizeof(uint32_t));
	g_cframe_of = (uint16_t *)calloc(g_code_pages, sizeof(uint16_t));
	FILE *f = fopen(path, "rb");

	if (!g_cframes || !g_cfree || !g_cpage_of || !g_cframe_of || !f) {
		printf("[mmu] code paging: no memory or no %s\n", path);
		if (f)
			fclose(f);
		return 0;
	}
	for (uint32_t i = 0; i < g_ncframes; ++i)
		g_cfree[i] = (uint16_t)(g_ncframes - 1u - i);
	g_ncfree = g_ncframes;
	stat_set(&g_st.code_frames, g_ncframes);
	/* last: in_code() sees the region from here on */
	g_code = f;
	printf("[mmu] code region: %u KB from %s, %u frames\n",
	       g_code_pages * 4u, path, g_ncframes);
	return 1;
}

int xi_mmu_commit(uint32_t ea, uint32_t size)
{
	if (!g_ready || ea >= XI_MMU_WINDOW || size > XI_MMU_WINDOW - ea)
		return 0;
	uint32_t lo = ea / XI_MMU_PAGE,
		 hi = (ea + size + XI_MMU_PAGE - 1u) / XI_MMU_PAGE;
	uint32_t level = IRQ_Disable();

	for (uint32_t p = lo; p < hi; ++p)
		g_committed[p >> 5] |= 1u << (p & 31);
	IRQ_Restore(level);
	return 1;
}

void xi_mmu_decommit(uint32_t ea, uint32_t size)
{
	if (!g_ready || ea >= XI_MMU_WINDOW)
		return;
	if (size > XI_MMU_WINDOW - ea)
		size = XI_MMU_WINDOW - ea;
	uint32_t lo = ea / XI_MMU_PAGE,
		 hi = (ea + size + XI_MMU_PAGE - 1u) / XI_MMU_PAGE;
	/* not while the slow path moves a page of the range */
	LWP_MutexLock(g_slow_lock);
	for (uint32_t p = lo; p < hi; ++p) {
		/* a page at a time: the game's threads keep running between */
		uint32_t level = IRQ_Disable();

		g_committed[p >> 5] &= ~(1u << (p & 31));
		uint32_t f = g_frame_of[p];

		if (f) {
			for (uint32_t *e;
			     (e = pte_find(p * XI_MMU_PAGE)) != NULL;) {
				pte_wr(&e[0], 0);
				__asm__ volatile("sync" ::: "memory");
				tlb_flush(p * XI_MMU_PAGE);
				__asm__ volatile("sync" ::: "memory");
				if (g_pte_old)
					break;
			}
			g_frame_of[p] = 0;
			g_page_of[f - 1u] = 0;
			g_free[g_nfree++] = (uint16_t)(f - 1u);
			count_used();
		}
		if (g_slot[p]) {
			slot_give(g_slot[p] - 1u);
			g_slot[p] = 0;
		}
		/* its next touch is a first one */
		if (g_reuse_on && (g_flags[p] & F_TAKEN))
			reuse_forget(&g_reuse, p);
		g_flags[p] = 0;
		IRQ_Restore(level);
	}
	count_slots();
	LWP_MutexUnlock(g_slow_lock);
}

/*
 * Handles the whole pages of a freed heap block (page_discard.h). Runs under
 * the slow path's lock, so no fault moves a page meanwhile, and does one page
 * at a time with interrupts off, so the fast path never sees half a change.
 * Pinned pages are left alone. A discarded page loses its PTEs, frame and
 * swap slot but stays committed. A marked page loses its PTEs so its next
 * touch is counted.
 */
void xi_mmu_freed(uint32_t start, uint32_t end, uint32_t gave,
		  uint32_t gave_end)
{
	/* shutdown holds the lock for good */
	if (!g_ready || g_discard == XI_MMU_DISCARD_OFF || xi_wii_exiting())
		return;
	uint32_t first, n = freed_new_pages(start, end, gave, gave_end,
					    XI_MMU_WINDOW, &first);
	if (!n)
		return;
	int discard = g_discard == XI_MMU_DISCARD_ON;
	struct FreedTables t = { g_flags, g_frame_of, g_page_of,
				 g_slot,  g_free,     &g_nfree };
	uint32_t done = 0, frames = 0, dirty = 0, slots = 0, skipped = 0,
		 again = 0;
	LWP_MutexLock(g_slow_lock);
	for (uint32_t p = first; p < first + n; ++p) {
		/* a page at a time: the game's threads keep running between */
		uint32_t level = IRQ_Disable();
		int committed = is_committed(p);

		/* drop the PTEs before the frame goes; C goes into F_DIRTY */
		if (discard && committed && !(g_flags[p] & (F_PIN | F_BUSY)) &&
		    g_frame_of[p])
			pte_drop_every(p * XI_MMU_PAGE);
		uint32_t slot = 0,
			 r = freed_page(&t, p, committed, discard, &slot);
		/* a marked page's next touch must fault so it is counted */
		if (!discard && (r & FREED_HAD_FRAME))
			pte_drop_every(p * XI_MMU_PAGE);
		if (slot)
			slot_give(slot - 1u);
		if (discard && (r & FREED_WAS_TAKEN) && g_reuse_on)
			reuse_forget(&g_reuse, p);
		if (r & FREED_DONE) {
			++done;
			frames += (r & FREED_HAD_FRAME) != 0;
			dirty += (r & FREED_WAS_DIRTY) != 0;
			slots += (r & FREED_HAD_SLOT) != 0;
			again += (r & FREED_AGAIN) != 0;
		} else
			++skipped;
		count_used();
		IRQ_Restore(level);
	}
	count_slots();
	uint32_t level = IRQ_Disable();

	stat_inc(&g_st.freed_blocks);
	stat_add(&g_st.freed_pages, done);
	stat_add(&g_st.freed_frames, frames);
	stat_add(&g_st.freed_dirty, dirty);
	stat_add(&g_st.freed_slots, slots);
	stat_add(&g_st.freed_skipped, skipped);
	stat_add(&g_st.freed_again, again);
	IRQ_Restore(level);
	LWP_MutexUnlock(g_slow_lock);
}

int xi_mmu_discard_mode(void)
{
	return g_ready ? g_discard : XI_MMU_DISCARD_OFF;
}

/* Sets the regions for FFXI_WII_FAULTMAP, swapped in with interrupts off. */
void xi_mmu_regions_set(const struct XiMmuRegion *r, uint32_t n,
			uint8_t (*gwkind)(uint32_t ea))
{
	struct XiRegionMap m;

	memset(&m, 0, sizeof(m));
	m.n = n > XI_REG_MAX_RANGES ? XI_REG_MAX_RANGES : n;
	memcpy(m.r, r, m.n * sizeof(m.r[0]));
	m.gwkind = gwkind;
	uint32_t level = IRQ_Disable();

	g_regmap = m;
	IRQ_Restore(level);
}

int xi_mmu_committed(uint32_t ea)
{
	return ea < XI_MMU_WINDOW && is_committed(ea / XI_MMU_PAGE);
}

int xi_mmu_pin(uint32_t ea, uint32_t size)
{
	if (!g_ready || ea >= XI_MMU_WINDOW || size > XI_MMU_WINDOW - ea)
		return 0;
	uint32_t lo = ea / XI_MMU_PAGE,
		 hi = (ea + size + XI_MMU_PAGE - 1u) / XI_MMU_PAGE;
	for (uint32_t p = lo; p < hi; ++p) {
		if (!is_committed(p))
			return 0;
		/* pin first, so the clock cannot take it after the touch */
		uint32_t level = IRQ_Disable();

		g_flags[p] |= F_PIN;
		IRQ_Restore(level);
		/* the touch makes the page resident */
		(void)__atomic_load_n((uint8_t *)(uintptr_t)(p * XI_MMU_PAGE),
				      __ATOMIC_RELAXED);
	}
	return 1;
}

void xi_mmu_unpin(uint32_t ea, uint32_t size)
{
	if (!g_ready || ea >= XI_MMU_WINDOW)
		return;
	uint32_t lo = ea / XI_MMU_PAGE,
		 hi = (ea + size + XI_MMU_PAGE - 1u) / XI_MMU_PAGE;
	for (uint32_t p = lo; p < hi && p < PAGES; ++p) {
		uint32_t level = IRQ_Disable();

		g_flags[p] &= (uint8_t)~F_PIN;
		IRQ_Restore(level);
	}
}

void xi_mmu_stats(struct XiMmuStats *s)
{
	uint32_t level = IRQ_Disable();

	memcpy(s, &g_st, sizeof(*s));
	IRQ_Restore(level);
}

int xi_mmu_clean_diag(struct XiMmuCleanDiag *out)
{
	if (!g_clean_diag_on)
		return 0;
	uint32_t level = IRQ_Disable();

	memcpy(out, &g_clean_diag, sizeof(*out));
	IRQ_Restore(level);
	return 1;
}

int xi_mmu_pressure(struct XiMmuPressure *p)
{
	/* interrupts off: no torn read of the 64-bit sum */
	uint32_t level = IRQ_Disable();

	p->data = g_data_slow;
	p->data_ms = (uint32_t)(g_data_ns / 1000000u);
	p->free_frames = g_nfree;
	IRQ_Restore(level);
	return g_ready;
}

int xi_mmu_reuse(struct XiMmuReuse *out)
{
	if (!g_reuse_on)
		return 0;
	uint32_t level = IRQ_Disable();

	memcpy(out, &g_rs, sizeof(*out));
	IRQ_Restore(level);
	return 1;
}

void xi_mmu_max_reset(void)
{
	uint32_t level = IRQ_Disable();

	stat_set(&g_st.fault_max_us, 0);
	IRQ_Restore(level);
}

int xi_mmu_page_info(uint32_t ea, struct XiMmuPage *o)
{
	memset(o, 0, sizeof(*o));
	if (!g_ready || ea >= XI_MMU_WINDOW)
		return 0;
	uint32_t page = ea / XI_MMU_PAGE;

	ea = page * XI_MMU_PAGE;
	uint32_t level = IRQ_Disable();

	o->committed = (uint32_t)is_committed(page);
	o->frame = g_frame_of[page];
	o->flags = g_flags[page];
	o->slot = g_slot[page];
	if (o->frame)
		o->frame_phys = phys_of(frame_ptr(o->frame));
	uint32_t hash = hash_of(ea);

	for (uint32_t h = 0; h < 2; ++h) {
		uint32_t *g = pteg(h ? ~hash : hash);
		uint32_t w0 = pte_w0(ea, h);

		for (int i = 0; i < 8; ++i)
			if (pte_rd(&g[2 * i]) == w0) {
				if (o->ptes < 4)
					o->w1[o->ptes] = pte_rd(&g[2 * i + 1]);
				++o->ptes;
			}
	}
	IRQ_Restore(level);
	return 1;
}

void xi_mmu_audit(struct XiMmuAudit *a)
{
	memset(a, 0, sizeof(*a));
	if (!g_ready)
		return;
	uint32_t level = IRQ_Disable();

	for (uint32_t gi = 0; gi <= g_pteg_mask; ++gi) {
		uint32_t *g = g_htab + (gi << 4);

		for (int i = 0; i < 8; ++i) {
			uint32_t w0 = pte_rd(&g[2 * i]);

			if (!(w0 & PTE_V))
				continue;
			uint32_t vsid = (w0 >> 7) & 0xFFFFFFu;
			/* segments 0 and 1: the data window */
			if (vsid < VSID_BASE || vsid >= VSID_BASE + 2u)
				continue;
			uint32_t ea = pte_ea(w0, gi),
				 w1 = pte_rd(&g[2 * i + 1]),
				 page = ea / XI_MMU_PAGE;
			uint32_t f = g_frame_of[page],
				 fphys = f ? phys_of(frame_ptr(f)) : 0;
			++a->data_ptes;
			int bad = 0;
			uint32_t *first = pte_find(ea);

			if (first != &g[2 * i]) {
				++a->duplicates;
				bad = 1;
				if (first &&
				    ((pte_rd(&first[1]) ^ w1) & 0xFFFFF000u))
					++a->dup_other_frame;
			}
			if (!is_committed(page)) {
				++a->uncommitted;
				bad = 1;
			} else if (!f) {
				++a->unframed;
				bad = 1;
			} else if ((w1 ^ fphys) & 0xFFFFF000u) {
				++a->wrong_frame;
				bad = 1;
			}
			if (bad && !a->first_bad_ea) {
				/* | 1 because EA 0 is a page too */
				a->first_bad_ea = ea | 1u;
				a->first_bad_w1 = w1;
				a->first_bad_frame_phys = fphys;
			}
		}
	}
	IRQ_Restore(level);
}

/* Shutdown (exit_wii.h) */
int xi_mmu_exit_lock(uint32_t ms)
{
	if (!g_ready)
		return 1;
	/*
	 * Stop the cleaner first, so its writes end before the swap file
	 * closes. The stop is set with interrupts off, and the cleaner sets
	 * g_clean_io with them off after checking it: either it sees the stop
	 * or we see it writing. A half-done batch is never committed.
	 */
	{
		uint32_t lv = IRQ_Disable();

		wr_int(&g_clean_stop, 1);
		IRQ_Restore(lv);
	}
	for (uint64_t t0 = gettime();;) {
		if (!rd_int(&g_clean_io) &&
		    LWP_MutexTryLock(g_slow_lock) == 0) {
			/* keep the lock: no fault is served after this */
			if (!rd_int(&g_clean_io))
				return 1;
			LWP_MutexUnlock(g_slow_lock);
		}
		if (ticks_to_millisecs(gettime() - t0) >= ms)
			return 0;
		usleep(5000);
	}
}

void xi_mmu_exit_close(char *note, size_t n)
{
	int sync = -2, closed = -2;
#if defined(XI_WII_XIWL)
	if (g_swap_mode == 2 && g_swap_fixed) {
		/* nothing went through libfat, so nothing to sync */
		wl_platform_fs_close(g_swap_fixed);
		g_swap_fixed = NULL;
		sync = closed = 0;
	}
#endif
	if (g_swap_mode == 2 && g_swap_fd >= 0) {
		sync = fsync(g_swap_fd);
		closed = close(g_swap_fd);
		g_swap_fd = -1;
	} else if (g_swap_mode == 1 && g_swap) {
		sync = fflush(g_swap);
		closed = fclose(g_swap);
		g_swap = NULL;
	}
#if defined(XI_WII_XIWL)
	if (g_swap_card) {
		wl_platform_fs_close(g_swap_card);
		g_swap_card = NULL;
	}
#endif
	/* the code file stays open: in_code() tests it in the fast path */
	snprintf(note, n, "swap.bin (%s): sync %d, close %d",
		 g_swap_mode == 2 ? "kept" :
		 g_swap_mode == 1 ? "old" :
				    "none",
		 sync, closed);
}

uint32_t xi_mmu_test_hold(uint32_t frames)
{
	if (!g_ready)
		return 0;
	if (!g_held) {
		g_held = (uint16_t *)malloc(g_nframes * sizeof(uint16_t));
		if (!g_held)
			return g_nframes;
	}
	LWP_MutexLock(g_slow_lock);
	uint32_t level = IRQ_Disable();

	while (g_nheld)
		g_free[g_nfree++] = g_held[--g_nheld];
	while (frames && g_nframes - g_nheld > frames && g_nfree)
		g_held[g_nheld++] = g_free[--g_nfree];
	stat_set(&g_st.frames, g_nframes - g_nheld);
	stat_set(&g_st.held, g_nheld);
	count_used();
	uint32_t usable = g_nframes - g_nheld;

	IRQ_Restore(level);
	LWP_MutexUnlock(g_slow_lock);
	return usable;
}

/*
 * The exception entries, in top-level assembly. Registers are numbered
 * because the assembler is not given -mregnames.
 *
 * A fast entry saves r0, r3..r10, LR, CTR and XER in a 0x60-byte frame below
 * the faulting stack and calls the C fast path. Its result picks the exit:
 *   1  retry the access
 *   2  pass the fault to the previous handler (libogc's crash screen), with
 *      r11 the exception id and CR0 not "eq", as the entry had them
 *   0  go to the slow entry with r11 = 1 (data) or 2 (instruction fetch)
 *
 * The slow entry builds the whole faulting context 0x2C0 bytes below its
 * stack and rfi's to the trampoline with the faulting code's MSR. The
 * trampoline then runs as that thread, with its interrupts, so the C code can
 * wait for the card. It saves every FPR both as a double (stfd) and as paired
 * singles (psq_st, GQR0 0), and restores psq_l then lfd as libogc's context
 * switch does. Interrupts go off for the restore so SRR0/SRR1 survive to the
 * rfi. A thread that does not own the FP unit (SPRG3 != SPRG2, libogc's lazy
 * FP switch) gets MSR[FP] cleared first, so the restores trap and make it the
 * owner.
 *
 * Frame: +0 back chain, +4 kind, +0x10 r0..r31, +0x90 SRR0, +0x94 SRR1,
 * +0x98 CR, +0x9C LR, +0xA0 CTR, +0xA4 XER, +0xA8 DAR, +0xAC DSISR,
 * +0xB0 FPSCR, +0xB8 f0..f31, +0x1B8 their paired halves.
 */
#define FAST_ENTRY(name, cfn, setup, prev, exid, kind)      \
	"    .section .text." name ",\"ax\",@progbits\n"    \
	"    .globl " name "\n" name ":\n"                  \
	"    addi    12, 1, -0x60\n"                        \
	"    rlwinm  12, 12, 0, 0, 27\n"                    \
	"    stw     1, 0(12)\n"                            \
	"    stw     0, 0x10(12)\n"                         \
	"    stw     3, 0x14(12)\n"                         \
	"    stw     4, 0x18(12)\n"                         \
	"    stw     5, 0x1c(12)\n"                         \
	"    stw     6, 0x20(12)\n"                         \
	"    stw     7, 0x24(12)\n"                         \
	"    stw     8, 0x28(12)\n"                         \
	"    stw     9, 0x2c(12)\n"                         \
	"    stw     10, 0x30(12)\n"                        \
	"    mflr    0\n"                                   \
	"    stw     0, 0x34(12)\n"                         \
	"    mfctr   0\n"                                   \
	"    stw     0, 0x38(12)\n"                         \
	"    mfxer   0\n"                                   \
	"    stw     0, 0x3c(12)\n"                         \
	"    mr      1, 12\n" setup "    bl      " cfn "\n" \
	"    mr      11, 3\n"                               \
	"    lwz     0, 0x34(1)\n"                          \
	"    mtlr    0\n"                                   \
	"    lwz     0, 0x38(1)\n"                          \
	"    mtctr   0\n"                                   \
	"    lwz     0, 0x3c(1)\n"                          \
	"    mtxer   0\n"                                   \
	"    lwz     0, 0x10(1)\n"                          \
	"    lwz     3, 0x14(1)\n"                          \
	"    lwz     4, 0x18(1)\n"                          \
	"    lwz     5, 0x1c(1)\n"                          \
	"    lwz     6, 0x20(1)\n"                          \
	"    lwz     7, 0x24(1)\n"                          \
	"    lwz     8, 0x28(1)\n"                          \
	"    lwz     9, 0x2c(1)\n"                          \
	"    lwz     10, 0x30(1)\n"                         \
	"    lwz     1, 0(1)\n"                             \
	"    cmpwi   11, 1\n"                               \
	"    beq     1f\n"                                  \
	"    cmpwi   11, 2\n"                               \
	"    beq     2f\n"                                  \
	"    li      11, " kind "\n"                        \
	"    b       xi_mmu_slow_entry\n"                   \
	"1:\n"                                              \
	"    lis     11, __ppc_excpt_buf@ha\n"              \
	"    addi    11, 11, __ppc_excpt_buf@l\n"           \
	"    lwz     12, 8(11)\n"                           \
	"    mtcr    12\n"                                  \
	"    lwz     12, 0(11)\n"                           \
	"    mtsrr0  12\n"                                  \
	"    lwz     12, 4(11)\n"                           \
	"    mtsrr1  12\n"                                  \
	"    mfsprg  11, 0\n"                               \
	"    mfsprg  12, 1\n"                               \
	"    rfi\n"                                         \
	"2:\n"                                              \
	"    lis     12, " prev "@ha\n"                     \
	"    lwz     12, " prev "@l(12)\n"                  \
	"    mtsrr0  12\n"                                  \
	"    mfmsr   12\n"                                  \
	"    mtsrr1  12\n"                                  \
	"    li      11, " exid "\n"                        \
	"    cmpwi   11, 0\n"                               \
	"    rfi\n"

__asm__(FAST_ENTRY(
	"xi_mmu_dsi_entry", "xi_mmu_dsi_fast",
	"    mfdar   3\n    mfdsisr 4\n    lis 5, __ppc_excpt_buf@ha\n    lwz 5, __ppc_excpt_buf@l(5)\n",
	"g_xi_prev_dsi", "3",
	"1") FAST_ENTRY("xi_mmu_isi_entry", "xi_mmu_isi_fast",
			"    lis     5, __ppc_excpt_buf@ha\n    addi 5, 5, __ppc_excpt_buf@l\n    lwz 3, 0(5)\n    lwz 4, 4(5)\n",
			"g_xi_prev_isi", "4",
			"2") "    .section .text.xi_mmu_slow_entry,\"ax\",@progbits\n"
			     "xi_mmu_slow_entry:\n"
			     "    addi    12, 1, -0x2c0\n"
			     "    rlwinm  12, 12, 0, 0, 27\n"
			     "    stw     11, 0x004(12)\n"
			     "    stw     0, 0x010(12)\n"
			     "    stw     1, 0x014(12)\n"
			     "    stw     1, 0(12)\n"
			     "    stmw    2, 0x018(12)\n"
			     /* the faulting code's r11 and r12, from SPRG0/1 */
			     "    mfsprg  11, 0\n    stw 11, 0x03c(12)\n"
			     "    mfsprg  11, 1\n    stw 11, 0x040(12)\n"
			     "    lis     11, __ppc_excpt_buf@ha\n    addi 11, 11, __ppc_excpt_buf@l\n"
			     "    lwz     0, 0(11)\n    stw 0, 0x090(12)\n"
			     "    lwz     0, 4(11)\n    stw 0, 0x094(12)\n    mtsrr1 0\n"
			     "    lwz     0, 8(11)\n    stw 0, 0x098(12)\n"
			     "    mflr    0\n    stw 0, 0x09c(12)\n"
			     "    mfctr   0\n    stw 0, 0x0a0(12)\n"
			     "    mfxer   0\n    stw 0, 0x0a4(12)\n"
			     "    mfdar   0\n    stw 0, 0x0a8(12)\n"
			     "    mfdsisr 0\n    stw 0, 0x0ac(12)\n"
			     "    mr      1, 12\n"
			     "    lis     11, xi_mmu_trampoline@ha\n    addi 11, 11, xi_mmu_trampoline@l\n"
			     "    mtsrr0  11\n"
			     "    rfi\n"
			     "    .section .text.xi_mmu_trampoline,\"ax\",@progbits\n"
			     "xi_mmu_trampoline:\n"
			     "    stfd 0, 0x0b8(1)\n  stfd 1, 0x0c0(1)\n  stfd 2, 0x0c8(1)\n  stfd 3, 0x0d0(1)\n"
			     "    stfd 4, 0x0d8(1)\n  stfd 5, 0x0e0(1)\n  stfd 6, 0x0e8(1)\n  stfd 7, 0x0f0(1)\n"
			     "    stfd 8, 0x0f8(1)\n  stfd 9, 0x100(1)\n  stfd 10, 0x108(1)\n stfd 11, 0x110(1)\n"
			     "    stfd 12, 0x118(1)\n stfd 13, 0x120(1)\n stfd 14, 0x128(1)\n stfd 15, 0x130(1)\n"
			     "    stfd 16, 0x138(1)\n stfd 17, 0x140(1)\n stfd 18, 0x148(1)\n stfd 19, 0x150(1)\n"
			     "    stfd 20, 0x158(1)\n stfd 21, 0x160(1)\n stfd 22, 0x168(1)\n stfd 23, 0x170(1)\n"
			     "    stfd 24, 0x178(1)\n stfd 25, 0x180(1)\n stfd 26, 0x188(1)\n stfd 27, 0x190(1)\n"
			     "    stfd 28, 0x198(1)\n stfd 29, 0x1a0(1)\n stfd 30, 0x1a8(1)\n stfd 31, 0x1b0(1)\n"
			     "    psq_st 0, 0x1b8(1), 0, 0\n  psq_st 1, 0x1c0(1), 0, 0\n  psq_st 2, 0x1c8(1), 0, 0\n"
			     "    psq_st 3, 0x1d0(1), 0, 0\n  psq_st 4, 0x1d8(1), 0, 0\n  psq_st 5, 0x1e0(1), 0, 0\n"
			     "    psq_st 6, 0x1e8(1), 0, 0\n  psq_st 7, 0x1f0(1), 0, 0\n  psq_st 8, 0x1f8(1), 0, 0\n"
			     "    psq_st 9, 0x200(1), 0, 0\n  psq_st 10, 0x208(1), 0, 0\n psq_st 11, 0x210(1), 0, 0\n"
			     "    psq_st 12, 0x218(1), 0, 0\n psq_st 13, 0x220(1), 0, 0\n psq_st 14, 0x228(1), 0, 0\n"
			     "    psq_st 15, 0x230(1), 0, 0\n psq_st 16, 0x238(1), 0, 0\n psq_st 17, 0x240(1), 0, 0\n"
			     "    psq_st 18, 0x248(1), 0, 0\n psq_st 19, 0x250(1), 0, 0\n psq_st 20, 0x258(1), 0, 0\n"
			     "    psq_st 21, 0x260(1), 0, 0\n psq_st 22, 0x268(1), 0, 0\n psq_st 23, 0x270(1), 0, 0\n"
			     "    psq_st 24, 0x278(1), 0, 0\n psq_st 25, 0x280(1), 0, 0\n psq_st 26, 0x288(1), 0, 0\n"
			     "    psq_st 27, 0x290(1), 0, 0\n psq_st 28, 0x298(1), 0, 0\n psq_st 29, 0x2a0(1), 0, 0\n"
			     "    psq_st 30, 0x2a8(1), 0, 0\n psq_st 31, 0x2b0(1), 0, 0\n"
			     "    mffs    0\n    stfd 0, 0x0b0(1)\n"
			     "    addi    3, 1, 0\n"
			     "    stwu    1, -16(1)\n"
			     "    bl      xi_mmu_slow\n"
			     "    addi    1, 1, 16\n"
			     "    mfmsr   3\n"
			     /* MSR[EE] off: SRR0/SRR1 must last to the rfi */
			     "    rlwinm  3, 3, 0, 17, 15\n"
			     "    mtmsr   3\n    isync\n"
			     "    andi.   4, 3, 0x2000\n    beq 7f\n"
			     "    mfsprg  4, 3\n    mfsprg 5, 2\n    cmplw 4, 5\n    beq 7f\n"
			     /* MSR[FP] off: this thread does not own the FPU */
			     "    rlwinm  3, 3, 0, 19, 17\n"
			     "    mtmsr   3\n    isync\n"
			     "7:\n"
			     "    lfd     0, 0x0b0(1)\n    mtfsf 0xff, 0\n"
			     "    psq_l 0, 0x1b8(1), 0, 0\n  lfd 0, 0x0b8(1)\n   psq_l 1, 0x1c0(1), 0, 0\n  lfd 1, 0x0c0(1)\n"
			     "    psq_l 2, 0x1c8(1), 0, 0\n  lfd 2, 0x0c8(1)\n   psq_l 3, 0x1d0(1), 0, 0\n  lfd 3, 0x0d0(1)\n"
			     "    psq_l 4, 0x1d8(1), 0, 0\n  lfd 4, 0x0d8(1)\n   psq_l 5, 0x1e0(1), 0, 0\n  lfd 5, 0x0e0(1)\n"
			     "    psq_l 6, 0x1e8(1), 0, 0\n  lfd 6, 0x0e8(1)\n   psq_l 7, 0x1f0(1), 0, 0\n  lfd 7, 0x0f0(1)\n"
			     "    psq_l 8, 0x1f8(1), 0, 0\n  lfd 8, 0x0f8(1)\n   psq_l 9, 0x200(1), 0, 0\n  lfd 9, 0x100(1)\n"
			     "    psq_l 10, 0x208(1), 0, 0\n lfd 10, 0x108(1)\n  psq_l 11, 0x210(1), 0, 0\n lfd 11, 0x110(1)\n"
			     "    psq_l 12, 0x218(1), 0, 0\n lfd 12, 0x118(1)\n  psq_l 13, 0x220(1), 0, 0\n lfd 13, 0x120(1)\n"
			     "    psq_l 14, 0x228(1), 0, 0\n lfd 14, 0x128(1)\n  psq_l 15, 0x230(1), 0, 0\n lfd 15, 0x130(1)\n"
			     "    psq_l 16, 0x238(1), 0, 0\n lfd 16, 0x138(1)\n  psq_l 17, 0x240(1), 0, 0\n lfd 17, 0x140(1)\n"
			     "    psq_l 18, 0x248(1), 0, 0\n lfd 18, 0x148(1)\n  psq_l 19, 0x250(1), 0, 0\n lfd 19, 0x150(1)\n"
			     "    psq_l 20, 0x258(1), 0, 0\n lfd 20, 0x158(1)\n  psq_l 21, 0x260(1), 0, 0\n lfd 21, 0x160(1)\n"
			     "    psq_l 22, 0x268(1), 0, 0\n lfd 22, 0x168(1)\n  psq_l 23, 0x270(1), 0, 0\n lfd 23, 0x170(1)\n"
			     "    psq_l 24, 0x278(1), 0, 0\n lfd 24, 0x178(1)\n  psq_l 25, 0x280(1), 0, 0\n lfd 25, 0x180(1)\n"
			     "    psq_l 26, 0x288(1), 0, 0\n lfd 26, 0x188(1)\n  psq_l 27, 0x290(1), 0, 0\n lfd 27, 0x190(1)\n"
			     "    psq_l 28, 0x298(1), 0, 0\n lfd 28, 0x198(1)\n  psq_l 29, 0x2a0(1), 0, 0\n lfd 29, 0x1a0(1)\n"
			     "    psq_l 30, 0x2a8(1), 0, 0\n lfd 30, 0x1a8(1)\n  psq_l 31, 0x2b0(1), 0, 0\n lfd 31, 0x1b0(1)\n"
			     "    lwz     0, 0x090(1)\n    mtsrr0 0\n"
			     "    lwz     0, 0x094(1)\n    mtsrr1 0\n"
			     "    lwz     0, 0x098(1)\n    mtcr 0\n"
			     "    lwz     0, 0x09c(1)\n    mtlr 0\n"
			     "    lwz     0, 0x0a0(1)\n    mtctr 0\n"
			     "    lwz     0, 0x0a4(1)\n    mtxer 0\n"
			     "    lwz     0, 0x010(1)\n"
			     "    lmw     2, 0x018(1)\n"
			     "    lwz     1, 0x014(1)\n"
			     "    rfi\n"
			     /*
			      * xi_mmu_table_set(sdr1 r3, sr0 r4), interrupts
			      * off. In real mode it sets segment registers 0
			      * to 3 (sr0, sr0 + 1, ...) and SDR1, then clears
			      * the TLB's 64 sets. SDR1 must not change with
			      * MSR[IR] or MSR[DR] set and needs a sync before
			      * it. mtsr needs a context sync before and after
			      * (PEM 2.3.17). One CPU needs no tlbsync. The code
			      * runs at its physical address and touches no
			      * memory.
			      */
			     "    .section .text.xi_mmu_table_set,\"ax\",@progbits\n"
			     "    .globl xi_mmu_table_set\n"
			     "xi_mmu_table_set:\n"
			     "    mfmsr   6\n"
			     "    lis     8, .Lxi_real@ha\n    addi 8, 8, .Lxi_real@l\n"
			     "    clrlwi  8, 8, 2\n"
			     "    mtsrr0  8\n"
			     /* MSR[IR] 0x20 and MSR[DR] 0x10 off */
			     "    rlwinm  9, 6, 0, 28, 25\n"
			     "    mtsrr1  9\n"
			     "    rfi\n"
			     ".Lxi_real:\n"
			     "    sync\n"
			     "    mtsr    0, 4\n    addi 4, 4, 1\n"
			     "    mtsr    1, 4\n    addi 4, 4, 1\n"
			     "    mtsr    2, 4\n    addi 4, 4, 1\n"
			     "    mtsr    3, 4\n"
			     "    isync\n    sync\n"
			     "    mtsdr1  3\n    isync\n"
			     "    li      8, 64\n    mtctr 8\n    li 8, 0\n"
			     ".Lxi_tlbie:\n"
			     "    tlbie   8\n    addi 8, 8, 0x1000\n    bdnz .Lxi_tlbie\n"
			     "    sync\n"
			     "    lis     8, .Lxi_virtual@ha\n    addi 8, 8, .Lxi_virtual@l\n"
			     "    mtsrr0  8\n    mtsrr1 6\n"
			     "    rfi\n"
			     ".Lxi_virtual:\n"
			     "    blr\n"
			     "    .previous\n");

#else /* a host build of the Wii port's code (its tests): no MMU */
int xi_mmu_init(uint32_t frame_bytes, const char *swap_path)
{
	(void)frame_bytes;
	(void)swap_path;
	return 0;
}
uint32_t xi_mmu_tables_kb(uint32_t nframes, const char *swap_path)
{
	(void)nframes;
	(void)swap_path;
	return UINT32_MAX;
}
void xi_mmu_keep(uint32_t kb)
{
	(void)kb;
}
int xi_mmu_ready(void)
{
	return 0;
}
int xi_mmu_code_init(const char *path, uint32_t code_bytes, uint32_t pool_bytes)
{
	(void)path;
	(void)code_bytes;
	(void)pool_bytes;
	return 0;
}
int xi_mmu_commit(uint32_t ea, uint32_t size)
{
	(void)ea;
	(void)size;
	return 0;
}
void xi_mmu_decommit(uint32_t ea, uint32_t size)
{
	(void)ea;
	(void)size;
}
void xi_mmu_freed(uint32_t start, uint32_t end, uint32_t gave,
		  uint32_t gave_end)
{
	(void)start;
	(void)end;
	(void)gave;
	(void)gave_end;
}
int xi_mmu_discard_mode(void)
{
	return XI_MMU_DISCARD_OFF;
}
int xi_mmu_committed(uint32_t ea)
{
	(void)ea;
	return 0;
}
int xi_mmu_pin(uint32_t ea, uint32_t size)
{
	(void)ea;
	(void)size;
	return 0;
}
void xi_mmu_unpin(uint32_t ea, uint32_t size)
{
	(void)ea;
	(void)size;
}
void xi_mmu_stats(struct XiMmuStats *s)
{
	memset(s, 0, sizeof(*s));
}
int xi_mmu_clean_diag(struct XiMmuCleanDiag *out)
{
	(void)out;
	return 0;
}
void xi_mmu_regions_set(const struct XiMmuRegion *r, uint32_t n,
			uint8_t (*gwkind)(uint32_t ea))
{
	(void)r;
	(void)n;
	(void)gwkind;
}
void xi_mmu_max_reset(void)
{
}
int xi_mmu_pressure(struct XiMmuPressure *p)
{
	memset(p, 0, sizeof(*p));
	return 0;
}
int xi_mmu_reuse(struct XiMmuReuse *out)
{
	memset(out, 0, sizeof(*out));
	return 0;
}
int xi_mmu_page_info(uint32_t ea, struct XiMmuPage *o)
{
	(void)ea;
	memset(o, 0, sizeof(*o));
	return 0;
}
void xi_mmu_audit(struct XiMmuAudit *a)
{
	memset(a, 0, sizeof(*a));
}
uint32_t xi_mmu_test_hold(uint32_t frames)
{
	(void)frames;
	return 0;
}
int xi_mmu_exit_lock(uint32_t ms)
{
	(void)ms;
	return 1;
}
int xi_mmu_clean_set(uint32_t frames)
{
	(void)frames;
	return 0;
}
uint32_t xi_mmu_clean_get(void)
{
	return 0;
}
void xi_mmu_exit_close(char *note, size_t n)
{
	snprintf(note, n, "no pager");
}
#endif
