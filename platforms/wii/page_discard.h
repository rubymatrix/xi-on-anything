/*
 * Drops the pager's pages inside guest heap blocks the game frees, so they are
 * never written to swap or read back. The PS2 client frees a file's raw image
 * right after parsing it; on the Wii those dead pages used to cost card time.
 *
 * host/host64.c hooks the game's heap free (f_100288d0) at entry and return.
 * A block's header is 0x20 bytes: [+4] nonzero while in use, [+8] the next
 * header, [+0xc] the previous one, [+0x10]/[+0x14] the free list links. The
 * whole pages inside the merged free block, [header + 0x20, next header), that
 * meet what this free gave back go to xi_mmu_freed(). No live header lies in
 * them.
 *
 * FFXI_WII_DISCARD picks what the pager does with them:
 *   1 (default)  discard: frame and swap slot freed, page still committed.
 *                Its next touch gets a zero page, as new heap memory would.
 *   count        mark the page F_FREED and drop its PTE so the next touch is
 *                seen. Count what the discard would save.
 *   check        as count, and also count and log a first load from a page
 *                that is not all zeros (a read of freed memory).
 *   0            off: the hooks are not set.
 *
 * Pure code: the caller holds the slow path's lock with interrupts off.
 * tests/wii_datfree_test.c runs it on the host.
 */
#pragma once

#include <stdint.h>
#include <string.h>

/*
 * FFXI_WII_DISCARD's modes, equal to mmu_wii.h's XI_MMU_DISCARD_*. Unset,
 * empty and "0" are off. Any unknown value is off with *unknown set, so a typo
 * never turns it on.
 */
#define FREED_MODE_OFF 0
#define FREED_MODE_ON 1
#define FREED_MODE_COUNT 2
#define FREED_MODE_CHECK 3
static inline int freed_mode_parse(const char *v, int *unknown)
{
	*unknown = 0;
	if (!v || !*v || !strcmp(v, "0"))
		return FREED_MODE_OFF;
	if (!strcmp(v, "1"))
		return FREED_MODE_ON;
	if (!strcmp(v, "count"))
		return FREED_MODE_COUNT;
	if (!strcmp(v, "check"))
		return FREED_MODE_CHECK;
	*unknown = 1;
	return FREED_MODE_OFF;
}

#define FREED_PAGE 4096u /* mmu_wii.h XI_MMU_PAGE */
#define FREED_HEADER 0x20u /* heap block header size */

/* The pager's page flags, equal to mmu_wii.c's F_* */
#define FREED_F_DIRTY 0x01u
#define FREED_F_SWAP 0x02u
#define FREED_F_PIN 0x04u
#define FREED_F_BUSY 0x08u
#define FREED_F_AHEAD 0x10u
#define FREED_F_TAKEN 0x20u
#define FREED_F_FREED 0x40u /* inside a freed block and not touched since */

/*
 * The whole pages inside [start, end) and below window: returns the count and
 * sets *first. A range that is empty or ends past the window is not trusted
 * and gives 0.
 */
static inline uint32_t freed_pages(uint32_t start, uint32_t end,
				   uint32_t window, uint32_t *first)
{
	*first = 0;
	if (end <= start || end > window)
		return 0;
	uint32_t lo = (start + FREED_PAGE - 1u) / FREED_PAGE,
		 hi = end / FREED_PAGE;
	if (hi <= lo)
		return 0;
	*first = lo;
	return hi - lo;
}

/*
 * At the free's entry: the end of what this free gives back. When the next
 * block is free the free merges it, so its header becomes free bytes too.
 */
static inline uint32_t freed_gave_end(uint32_t next, uint32_t next_used)
{
	return next && !next_used ? next + FREED_HEADER : next;
}

/*
 * At the free's return: whether m (eax) is the merged free block holding the
 * freed block b. The free's loops hold safepoints, so another guest thread may
 * take the block back before the return. Anything unexpected gives nothing.
 */
static inline int freed_merged_ok(uint32_t m, uint32_t m_used, uint32_t m_next,
				  uint32_t b)
{
	return b && m && !m_used && m <= b && b < m_next;
}

/*
 * The pages a free made dead: the whole pages of the merged block
 * [mstart, mend) that meet what this free gave back, [dstart, dend). A free
 * next to a large free block then walks only its own pages, not the whole
 * merged block again.
 */
static inline uint32_t freed_new_pages(uint32_t mstart, uint32_t mend,
				       uint32_t dstart, uint32_t dend,
				       uint32_t window, uint32_t *first)
{
	uint32_t f, n = freed_pages(mstart, mend, window, &f);
	*first = 0;
	if (!n || dend <= dstart)
		return 0;
	uint32_t lo = dstart / FREED_PAGE,
		 hi = dend / FREED_PAGE + ((dend % FREED_PAGE) != 0u);
	lo = lo > f ? lo : f;
	hi = hi < f + n ? hi : f + n;
	if (hi <= lo)
		return 0;
	*first = lo;
	return hi - lo;
}

/* The pager's tables (mmu_wii.c g_flags, g_frame_of, ...) */
struct FreedTables {
	uint8_t *flags; /* [page] F_* */
	uint16_t *frame_of; /* [page] frame + 1, or 0 */
	uint32_t *page_of; /* [frame] page + 1, or 0 */
	uint32_t *slot; /* [page] swap slot + 1, or 0 */
	uint16_t *free; /* free frames, a stack */
	uint32_t *nfree;
};

/* freed_page() result bits */
#define FREED_SKIP_UNCOMMITTED 0x001u
#define FREED_SKIP_PIN 0x002u
#define FREED_SKIP_BUSY 0x004u
#define FREED_DONE 0x010u /* discarded, or marked */
#define FREED_HAD_FRAME 0x020u
#define FREED_WAS_DIRTY 0x040u
/* discard: *slot_out is the slot + 1, for the caller to free */
#define FREED_HAD_SLOT 0x080u
/* discard: the caller removes it from the reuse list */
#define FREED_WAS_TAKEN 0x100u
#define FREED_WAS_AHEAD 0x200u
#define FREED_AGAIN 0x400u /* already marked */

/*
 * One page of a freed block. With discard, the frame goes back to the pool,
 * the slot to the caller, and the flags become F_FREED alone. Otherwise the
 * page is only marked F_FREED. The caller drops the page's PTEs before a
 * discard, or after a mark that returns FREED_HAD_FRAME.
 */
static inline uint32_t freed_page(struct FreedTables *t, uint32_t page,
				  int committed, int discard,
				  uint32_t *slot_out)
{
	*slot_out = 0;
	if (!committed)
		return FREED_SKIP_UNCOMMITTED;
	uint8_t fl = t->flags[page];

	if (fl & FREED_F_PIN)
		return FREED_SKIP_PIN;
	if (fl & FREED_F_BUSY)
		return FREED_SKIP_BUSY;
	uint32_t r = FREED_DONE;
	uint32_t f = t->frame_of[page];

	if (f)
		r |= FREED_HAD_FRAME |
		     ((fl & FREED_F_DIRTY) ? FREED_WAS_DIRTY : 0u);
	if (t->slot[page])
		r |= FREED_HAD_SLOT;
	if (fl & FREED_F_TAKEN)
		r |= FREED_WAS_TAKEN;
	if (fl & FREED_F_AHEAD)
		r |= FREED_WAS_AHEAD;
	if (fl & FREED_F_FREED)
		r |= FREED_AGAIN;
	if (!discard) {
		t->flags[page] = (uint8_t)(fl | FREED_F_FREED);
		return r;
	}
	if (f) {
		t->frame_of[page] = 0;
		t->page_of[f - 1u] = 0;
		t->free[(*t->nfree)++] = (uint16_t)(f - 1u);
	}
	if (t->slot[page]) {
		*slot_out = t->slot[page];
		t->slot[page] = 0;
	}
	t->flags[page] = FREED_F_FREED;
	return r;
}
