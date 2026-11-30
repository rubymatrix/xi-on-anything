/*
 * Decisions for the pager's write-behind cleaner (mmu_wii.c, FFXI_WII_CLEAN=N),
 * as pure functions so tests/wii_clean_test.c can check them on the host.
 *
 * The cleaner writes dirty pages near the clock's hand to swap ahead of time,
 * so a fault's reclaim finds clean victims and does not wait for the card.
 * Each pass runs under the slow path's lock, except the write:
 *
 *   1. Snapshot. With interrupts off, clear the page's PTE C bit (plus tlbie)
 *      and F_DIRTY, then copy its bytes, set F_CLEANING and reserve a slot.
 *      The Broadway has one core, so no store can land in between. A store
 *      after the clear sets C again; one before it is in the copy.
 *   2. Write the copies to the reserved slots, lock dropped.
 *   3. Commit with clean_verdict(). Clean: the new slot becomes the page's
 *      copy. Redirtied: the new slot is freed and F_DIRTY set. Lost: the new
 *      slot is freed and the page left alone.
 */
#pragma once

#include <stdint.h>

/* PTE referenced and changed bits (mmu_wii.c PTE_R, PTE_C) */
#define CLEAN_PTE_R 0x100u
#define CLEAN_PTE_C 0x080u

/* page flags the cleaner reads (mmu_wii.c F_*) */
#define CLEAN_F_DIRTY 0x01u
#define CLEAN_F_PIN 0x04u
#define CLEAN_F_BUSY 0x08u
#define CLEAN_F_FREED 0x40u
#define CLEAN_F_CLEANING 0x80u

/* a page's state as the cleaner sees it */
struct CleanPage {
	uint32_t flags; /* F_* */
	int framed; /* it has a frame */
	int has_pte; /* a PTE maps it */
	uint32_t pte_w1; /* that PTE's word 1 (R and C) */
};

/*
 * A candidate has a frame, is changed (F_DIRTY or C), and is not pinned, busy,
 * freed-marked or already being cleaned. A page with R set is skipped: the
 * clock will pass over it once anyway, and it will likely change again.
 */
static inline int clean_candidate(const struct CleanPage *p, int hw_ref)
{
	if (!p->framed || (p->flags & (CLEAN_F_PIN | CLEAN_F_BUSY |
				       CLEAN_F_FREED | CLEAN_F_CLEANING)))
		return 0;
	if (p->has_pte && hw_ref && (p->pte_w1 & CLEAN_PTE_R))
		return 0;
	return (p->flags & CLEAN_F_DIRTY) != 0 ||
	       (p->has_pte && (p->pte_w1 & CLEAN_PTE_C) != 0);
}

enum {
	/* nothing changed it since the snapshot: its new slot is its copy */
	CLEAN_CLEAN,
	CLEAN_REDIRTIED, /* changed during the write: stays dirty */
	CLEAN_LOST /* no longer the page that was snapshotted */
};

/*
 * The commit's verdict from the page's flags now, whether it still has the
 * snapshot's frame, and its PTE word 1. A dropped PTE's C bit is already in
 * F_DIRTY. recheck 0 skips the C check; the model test uses it to show the
 * check is needed.
 */
static inline int clean_verdict(uint32_t flags, int same_frame, int has_pte,
				uint32_t pte_w1, int recheck)
{
	if (!(flags & CLEAN_F_CLEANING) || !same_frame)
		return CLEAN_LOST;
	if ((flags & CLEAN_F_DIRTY) ||
	    (recheck && has_pte && (pte_w1 & CLEAN_PTE_C)))
		return CLEAN_REDIRTIED;
	return CLEAN_CLEAN;
}

/*
 * How the cleaner gives way to faults. active is the number of slow faults in
 * flight or waiting; skips is how many turns in a row the cleaner gave up. A
 * fault's read waits for at most the one command already running.
 */
enum {
	CLEAN_GO, /* write now */
	CLEAN_WAIT, /* wait a few ms, then look again */
	/* the game is stalled on the pager: no card command now */
	CLEAN_STOP
};
/* more faults waiting than this means the game is stalled */
#define CLEAN_FROZEN_QUEUE 2u
/* after this many turns given up, the cleaner writes anyway */
#define CLEAN_MAX_SKIPS 4u

static inline int clean_pace(uint32_t active, uint32_t skips)
{
	if (active > CLEAN_FROZEN_QUEUE)
		return CLEAN_STOP;
	if (active == 0)
		return CLEAN_GO;
	return skips >= CLEAN_MAX_SKIPS ? CLEAN_GO : CLEAN_WAIT;
}

/*
 * Clean only when free frames drop below the target. With a full pool the
 * pages would change again before the clock reached them.
 */
static inline int clean_wanted(uint32_t nfree, uint32_t target)
{
	return target != 0 && nfree < target;
}

/* Pages a pass takes: whole groups only, at most max. */
static inline uint32_t clean_take(uint32_t found, uint32_t group, uint32_t max)
{
	uint32_t n = found / group * group;

	return n > max ? max / group * group : n;
}
