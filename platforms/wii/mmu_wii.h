/*
 * Guest memory and paged code on the Wii. The Broadway's MMU translates EAs
 * 0x00000000..0x3FFFFFFF (segment registers 0 to 3) through a hashed page
 * table this file fills on demand. libogc keeps 0x80000000 and up in BATs.
 *
 * Data, EAs 0..512 MB (XI_MMU_WINDOW), is the guest's memory. A guest address
 * is the host address of its byte, so the game keeps its own image bases. A
 * committed page gets a frame on its first touch (a DSI). When the pool is
 * empty, a clock over the frames takes one back using the referenced bits. A
 * changed page is written to the swap file first, and read back on its next
 * touch along with its neighbours. A touch of an uncommitted page goes to
 * libogc's handler (the crash screen), like an access violation on Windows.
 *
 * Code, EAs 0x20000000..0x3FFFFFFF (XI_MMU_CODE), is the `xicode` section,
 * linked there and kept in a file, not in the DOL. An instruction fetch from a
 * page with no frame (an ISI) reads it into the code pool and maps it read
 * only. Code never changes, so taking a code frame back just drops it.
 *
 * A first touch that has a free frame and nothing to read is served inside
 * the exception (the fast path). Anything that waits for the card is served
 * in the faulting thread's own context (the slow path), so other threads run.
 *
 * Hardware never sees a guest EA. IOS and the GPU take physical addresses, so
 * guest bytes go through a host buffer, or their pages are pinned
 * (xi_mmu_pin) and the frames' physical addresses used. A guest EA must never
 * reach libfat or xiwl either: a fault there, with the card's lock held, would
 * wait for the slow path, which needs the card.
 *
 * The swap file is kept on the card between runs at full size
 * (FFXI_WII_SWAP_MB, default 256) so no run leaks clusters. Its slots come in
 * 32 KB groups (swap_slots.h). With xiwl it uses xiwl's fixed-size handle,
 * which goes straight to the card and never syncs.
 *
 * Environment switches:
 *   FFXI_WII_AHEAD      pages read from a faulting one on (default 16)
 *   FFXI_WII_AHEADGAP   unwanted slots read through in one run (default 8)
 *   FFXI_WII_AHEADOLD=1 read the whole window, not only pages that are out
 *   FFXI_WII_SWAPBATCH  frames one reclaim takes back with xiwl (default 32)
 *   FFXI_WII_SWAPOLD=1  a swap file made anew each run, grown as used
 *   FFXI_WII_SWAPCHECK=1 hash each slot on write, check it on read
 *   FFXI_WII_ZEROSKIP=0 write all-zero changed pages too
 *   FFXI_WII_SLOTCHECK=0 skip the check of a swapped page's slot
 *   FFXI_WII_PANICOLD=1 a fatal error spins on screen, no clean exit
 *   FFXI_WII_PTEOLD=1   the old PTE handling, for the pager test's race
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "region_map.h"

#define XI_MMU_PAGE 4096u
#define XI_MMU_WINDOW 0x20000000u /* data EAs 0 .. 512 MB */
#define XI_MMU_CODE 0x20000000u /* code EAs from here, up to 0x40000000 */

/*
 * Sets up the page table and the data frame pool (frame_bytes of MEM2, rounded
 * down to pages) and installs the DSI and ISI entries. swap_path: the swap file
 * (created; NULL or "" for none: a pool that runs dry is then a crash). 1 on
 * success.
 */
int xi_mmu_init(uint32_t frame_bytes, const char *swap_path);
/*
 * Called before xi_mmu_init for plat_window's keep (plat_posix.c).
 * xi_mmu_tables_kb returns the heap KB the page table and tables take before
 * the frames, or UINT32_MAX when they do not come first. xi_mmu_keep sets the
 * MEM2 KB the frames must leave the host (0: as many frames as asked).
 */
uint32_t xi_mmu_tables_kb(uint32_t nframes, const char *swap_path);
void xi_mmu_keep(uint32_t kb);
int xi_mmu_ready(void);

/*
 * Code paging: the code region's bytes are in `path` (code_bytes long, linked
 * at XI_MMU_CODE); its pages come from a pool of pool_bytes. 1 on success.
 */
int xi_mmu_code_init(const char *path, uint32_t code_bytes,
		     uint32_t pool_bytes);

/*
 * Commit: pages become valid (zero on their first touch). Decommit: their
 * frames and swap copies go, and the pages fault again. Both take whole pages
 * and any thread.
 */
int xi_mmu_commit(uint32_t ea, uint32_t size);
void xi_mmu_decommit(uint32_t ea, uint32_t size);
int xi_mmu_committed(uint32_t ea);

/*
 * The guest heap freed a block (host/host64.c heap_free hooks). [start, end)
 * is the merged free block, [gave, gave_end) what this free gave back. Whole
 * pages in both are handled by FFXI_WII_DISCARD (page_discard.h). Called with
 * the guest lock held; takes the slow path's lock.
 */
#define XI_MMU_DISCARD_OFF 0
#define XI_MMU_DISCARD_ON 1
#define XI_MMU_DISCARD_COUNT 2
#define XI_MMU_DISCARD_CHECK 3
void xi_mmu_freed(uint32_t start, uint32_t end, uint32_t gave,
		  uint32_t gave_end);
int xi_mmu_discard_mode(void); /* XI_MMU_DISCARD_* (OFF without the pager) */

/*
 * Pinned pages are never taken back (buffers the hardware reads); pinning maps
 * them now. Unpin lets the clock have them again.
 */
int xi_mmu_pin(uint32_t ea, uint32_t size);
void xi_mmu_unpin(uint32_t ea, uint32_t size);

struct XiMmuStats {
	uint32_t frames, frames_used, frames_peak; /* the data pool, in pages */
	/* fast path: first touches and PTEs faulted back in */
	uint32_t faults;
	uint32_t slow;
	/* PTEs given up for a full group */
	uint32_t evictions;
	/* frames taken back; pages written to and read from swap */
	uint32_t reclaimed, written, read;
	/* pages read in with another page's run */
	uint32_t prefetched;
	/* swap writes (each up to 16 pages) */
	uint32_t writes;
	/* faults passed to libogc: not committed, or no frame */
	uint32_t refused;
	uint32_t last_refused_ea;
	/* inserts of a page that already had a PTE (two threads faulted) */
	uint32_t dup_pte;
	/* ... whose PTE named another frame (a bug) */
	uint32_t dup_bad;
	uint32_t code_frames, code_faults, code_reclaimed; /* the code pool */
	uint32_t htab_bytes;
	/* the hardware keeps the referenced / changed bits (checked at init) */
	uint8_t hw_ref, hw_change;
	uint64_t swap_ns, code_ns; /* time spent waiting for the card */
	/* swap_ns split into reads and writes */
	uint64_t read_ns, write_ns;
	/* all slow faults, including the wait for the slow path's lock */
	uint64_t slow_ns;
	/* ... with the guest lock held, so other guest threads waited too */
	uint64_t locked_ns;
	/* ... on the game's own thread (the one that presents) */
	uint64_t game_ns;
	/* the longest slow fault since xi_mmu_max_reset */
	uint32_t fault_max_us;
	/* read-ahead pages touched / taken back untouched */
	uint32_t prefetch_used, prefetch_dropped;
	/* frames taken back: dropped as they were / written out first */
	uint32_t ev_clean, ev_dirty;
	/* changed victims that were all zeros; of them, not written */
	uint32_t zero_dirty, zero_skipped;
	/* swap writes by size in pages: 1, 2-3, 4-7, 8-15, 16-31, 32+ */
	uint32_t write_hist[6];
	/* the swap's bytes read and written */
	uint32_t read_kb, write_kb;
	/* swap slots in use now and at most, and the file's total */
	uint32_t slots_live, slots_peak, slots_cap;
	/* pages written to a single slot (no free group) */
	uint32_t single_writes;
	/* FFXI_WII_SWAPCHECK: pages read back and checked */
	uint32_t checked;
	/* 0 none, 1 the old file (FFXI_WII_SWAPOLD), 2 the kept file */
	uint32_t swap_mode;
	/* frames held back by xi_mmu_test_hold */
	uint32_t held;
	/*
	 * "no PTE" DSIs whose DAR named a page that has one: the first page
	 * of an access that straddles two
	 */
	uint32_t dsi_mapped, last_dsi_mapped_dar;
	/*
	 * Swap read calls, window slots skipped by the exact reads, whether
	 * xiwl's fixed handle is in use, and the reclaim batch size.
	 */
	uint32_t read_runs, ahead_skipped, swap_fixed, batch;
	/*
	 * FFXI_WII_DISCARD (xi_mmu_freed): the mode, then frees and their
	 * pages by what they had. Then first touches since the free, and in
	 * check mode stale loads with the last one's EA and PC. Then marked
	 * pages read back, written, or dropped before any touch.
	 */
	uint32_t discard, freed_blocks, freed_pages, freed_frames, freed_dirty,
		freed_slots, freed_again, freed_skipped;
	uint32_t freed_touched, freed_loads, freed_stale, last_stale_ea,
		last_stale_pc;
	uint32_t freed_swapin, freed_written, freed_dropped;
	/* fault counts by region (region_map.h) */
	uint32_t reg[XI_REG_N][XI_REGC_N];
	/*
	 * The write-behind cleaner (FFXI_WII_CLEAN). clean_n is its target, 0
	 * off. clean_cleaned counts pages written and left unchanged.
	 * clean_dirtied, clean_lost and clean_failed count wasted writes.
	 * clean_yields and clean_frozen count turns given up to faults.
	 * clean_dead is 1 after a failed write, 2 after a hung one.
	 * clean_lock_ns counts lock wait and hold for nonempty batches only.
	 * reclaim_waited and reclaim_clean count reclaims that did or did not
	 * have to write a changed victim.
	 */
	uint32_t clean_n, clean_cleaned, clean_batches, clean_cmds, clean_kb,
		clean_dirtied, clean_lost, clean_failed;
	uint32_t clean_yields, clean_frozen, clean_dead, clean_cmd_max_ms;
	uint32_t reclaim_waited, reclaim_clean;
	uint64_t clean_ns, clean_lock_ns;
};
/*
 * The write-behind cleaner (clean_ahead.h): a low-priority thread that writes
 * changed pages in the N frames after the clock's hand, so reclaims find clean
 * victims. FFXI_WII_CLEAN=N sets it at start. frames 0 stops it after the
 * batch in flight (2 s at most). Returns 1 when running. It needs the kept
 * swap file, the hardware C bit and no FFXI_WII_PTEOLD; the log says why not.
 */
int xi_mmu_clean_set(uint32_t frames);
uint32_t xi_mmu_clean_get(void);
/*
 * Cleaner diagnostics, on with FFXI_WII_CLEAN_DIAG=1. Times are in ns.
 * The scan outcomes split scanned: no_frame, blocked (pin, busy, freed,
 * cleaning), referenced, unchanged, zero (skipped as all zeros), candidates.
 * The first matching reason counts. passes includes stopped passes; scans
 * does not. slot_short counts slot requests granted fewer groups than asked,
 * slot_missing the pages short. recheck counts candidates rejected at
 * snapshot. locks, wait_ns and held_ns cover every snapshot and commit lock;
 * held_ns is wall time.
 */
struct XiMmuCleanDiag {
	uint32_t passes, scans, no_batch, taken;
	uint32_t scanned, no_frame, blocked, referenced, unchanged, zero,
		candidates;
	uint32_t slot_short, slot_missing, recheck, locks;
	uint64_t wait_ns, held_ns;
};
/* Copies the diagnostics. Returns 0 and leaves out alone when off. */
int xi_mmu_clean_diag(struct XiMmuCleanDiag *out);
/*
 * Sets the region ranges (region_map.h, at most XI_REG_MAX_RANGES) and the
 * host heap's lookup for other addresses (NULL: other). The pager starts with
 * FFXiMain's sections.
 */
void xi_mmu_regions_set(const struct XiMmuRegion *r, uint32_t n,
			uint8_t (*gwkind)(uint32_t ea));
void xi_mmu_stats(struct XiMmuStats *s);
/* Resets fault_max_us. The heartbeat calls it every beat. */
void xi_mmu_max_reset(void);
/*
 * The pager's pressure for host64.c's character cap, cheap enough to read
 * every frame: slow data faults so far, their time in ms from taking the slow
 * path's lock, and free data frames now. Returns 0 and all zeros without the
 * pager.
 */
struct XiMmuPressure {
	uint32_t data, data_ms, free_frames;
};
int xi_mmu_pressure(struct XiMmuPressure *p);

/*
 * FFXI_WII_REUSE=1: slow faults by how many more MB of frames would have saved
 * them (reuse_dist.h), up to FFXI_WII_REUSE_MB (default 16). It costs 20 bytes
 * of host heap per page measured. Bucket m < mb counts faults that m + 1 more
 * MB would have saved. Then come faults further out, first touches, faults
 * that needed no frame, and code faults. Times start when the slow path's lock
 * is taken, so a queued fault does not count another's card read.
 */
#define XI_MMU_REUSE_MB 64
enum {
	XI_MMU_REUSE_FAR = XI_MMU_REUSE_MB,
	XI_MMU_REUSE_COLD,
	XI_MMU_REUSE_NONE,
	XI_MMU_REUSE_CODE,
	XI_MMU_REUSE_CLASSES
};
struct XiMmuReuse {
	uint32_t on, mb; /* measuring; up to this many MB more */
	uint32_t n[XI_MMU_REUSE_CLASSES]; /* faults */
	uint64_t us[XI_MMU_REUSE_CLASSES]; /* their time */
	uint32_t dropped; /* pages that went past mb MB out */
};
/* 0 when not measuring */
int xi_mmu_reuse(struct XiMmuReuse *out);

/*
 * For tests and diagnostics: one data page as the pager holds it. frame and
 * slot are + 1 (0 for none). ptes counts its valid PTEs (more than one is a
 * bug); w1 holds the first ones' word 1.
 */
#define XI_MMU_PF_DIRTY 0x01u
#define XI_MMU_PF_SWAP 0x02u
#define XI_MMU_PF_PIN 0x04u
#define XI_MMU_PF_BUSY 0x08u
#define XI_MMU_PF_AHEAD 0x10u
/* the clock took it back since its commit (FFXI_WII_REUSE) */
#define XI_MMU_PF_TAKEN 0x20u
/* inside a freed heap block, not touched since */
#define XI_MMU_PF_FREED 0x40u
/* the cleaner is writing it */
#define XI_MMU_PF_CLEANING 0x80u
struct XiMmuPage {
	uint32_t committed, frame, flags, slot, ptes, w1[4], frame_phys;
};
int xi_mmu_page_info(uint32_t ea, struct XiMmuPage *out);

/*
 * Checks the whole page table against the pager's tables, with interrupts off
 * for a few ms. Each valid data PTE must be the only one for its EA and map
 * its page's frame.
 */
struct XiMmuAudit {
	uint32_t data_ptes; /* valid PTEs for the data window */
	/* PTEs for an EA an earlier PTE in search order already maps */
	uint32_t duplicates;
	/* of those, ones that point at another frame than the first */
	uint32_t dup_other_frame;
	/* PTEs of a committed page with no frame (stale) */
	uint32_t unframed;
	/* PTEs of a page with a frame that point elsewhere */
	uint32_t wrong_frame;
	uint32_t uncommitted; /* PTEs of a page that is not committed */
	/* the first PTE counted above (ea | 1) */
	uint32_t first_bad_ea, first_bad_w1, first_bad_frame_phys;
};
void xi_mmu_audit(struct XiMmuAudit *out);

/*
 * For tests: holds back free frames so only `frames` stay usable (0 releases
 * them). Returns how many are usable.
 */
uint32_t xi_mmu_test_hold(uint32_t frames);

/*
 * Shutdown (exit_wii.h). xi_mmu_exit_lock takes the slow path's lock within ms
 * and keeps it, so no swap or code I/O runs (returns 1). xi_mmu_exit_close
 * then syncs and closes swap.bin and writes a log line to note. The code file
 * stays open.
 */
int xi_mmu_exit_lock(uint32_t ms);
void xi_mmu_exit_close(char *note, size_t n);

/* The pager's assembly entries, in mmu_wii.c. Only mmu_wii.c uses them. */
void xi_mmu_table_set(uint32_t sdr1, uint32_t sr0);
void xi_mmu_dsi_entry(void);
void xi_mmu_isi_entry(void);
