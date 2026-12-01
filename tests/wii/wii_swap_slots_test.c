/*
 * platforms/wii/swap_slots.h on the host: the kept swap file's groups and
 * slots. Taken in order from the cursor, round the file; a group taken again
 * only once its every slot is free; single slots when no group is; full; and a
 * long random run against a model (every slot in use by at most one page, the
 * counts right).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "swap_slots.h"

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

#define GROUPS 64u
static uint8_t g_live[GROUPS];
static uint32_t g_bits[GROUPS * SWAP_GROUP / 32u];

static uint32_t take(struct SwapSlots *s, uint32_t want, uint32_t *first)
{
	uint32_t rs[4], rc[4], runs = 0;
	uint32_t got = swap_slots_take_groups(s, want, rs, rc, 4, &runs);

	if (first)
		*first = runs ? rs[0] : ~0u;
	for (uint32_t r = 0; r < runs; ++r)
		for (uint32_t g = rs[r]; g < rs[r] + rc[r]; ++g)
			for (uint32_t k = 0; k < SWAP_GROUP; ++k)
				swap_slot_use(s, g * SWAP_GROUP + k);
	return got;
}

int main(void)
{
	struct SwapSlots s;

	swap_slots_init(&s, GROUPS, g_live, g_bits);
	uint32_t first = 0;

	check(take(&s, 2, &first) == 2 && first == 0 && s.used == 16 &&
		      s.free_groups == GROUPS - 2,
	      "two groups from the start");
	check(take(&s, 1, &first) == 1 && first == 2,
	      "the next one after them");
	/*
	 * a slot of group 0 freed: the group is still taken; all eight: free
	 * again, but the cursor goes on first
	 */
	swap_slot_free(&s, 3);
	check(s.free_groups == GROUPS - 3 && s.used == 23,
	      "one slot freed: its group still taken");
	for (uint32_t k = 0; k < SWAP_GROUP; ++k)
		swap_slot_free(&s, k);
	check(s.free_groups == GROUPS - 2 && s.used == 16,
	      "all eight freed (one twice): the group is free");
	check(take(&s, 1, &first) == 1 && first == 3,
	      "the cursor goes on, not back");
	/*
	 * round the file: everything up to the end taken, then the free group 0
	 * again
	 */
	check(take(&s, GROUPS - 4, &first) == GROUPS - 4 && first == 4,
	      "the rest of the file");
	check(take(&s, 1, &first) == 1 && first == 0,
	      "round the end of the file to the free group at its start");
	check(s.free_groups == 0 && take(&s, 1, NULL) == 0, "no group left");
	/* single slots */
	swap_slot_free(&s, 5 * SWAP_GROUP + 2);
	swap_slot_free(&s, 9 * SWAP_GROUP + 7);
	uint32_t a = swap_slots_take_one(&s);

	swap_slot_use(&s, a);
	uint32_t b = swap_slots_take_one(&s);

	swap_slot_use(&s, b);
	check(a == 5 * SWAP_GROUP + 2 && b == 9 * SWAP_GROUP + 7,
	      "single slots: the free ones, in order");
	check(swap_slots_take_one(&s) == ~0u && s.used == GROUPS * SWAP_GROUP,
	      "full: none");
	check(s.peak == GROUPS * SWAP_GROUP, "the peak");

	/*
	 * a random run against a model: pages written (a group for a batch of
	 * up to 16, partly used), freed, rewritten
	 */
	swap_slots_init(&s, GROUPS, g_live, g_bits);
	enum { PAGES = 300 };
	uint32_t slot_of[PAGES];

	memset(slot_of, 0xFF, sizeof(slot_of));
	int owner[GROUPS * SWAP_GROUP];

	memset(owner, 0xFF, sizeof(owner));
	uint32_t bad = 0, singles = 0, fulls = 0;

	srand(7);
	for (int it = 0; it < 200000; ++it) {
		uint32_t n = 1u + (uint32_t)rand() % 16u, pages[16];

		for (uint32_t i = 0; i < n; ++i)
			pages[i] = (uint32_t)rand() % PAGES;
		uint32_t rs[4], rc[4], runs = 0, k = 0;
		uint32_t got = swap_slots_take_groups(
			&s, (n + SWAP_GROUP - 1u) / SWAP_GROUP, rs, rc, 4,
			&runs);
		(void)got;
		for (uint32_t r = 0; r < runs; ++r)
			for (uint32_t g = rs[r]; g < rs[r] + rc[r]; ++g)
				bad += s.live[g] != 0;
		for (uint32_t i = 0; i < n; ++i) {
			uint32_t p = pages[i], slot = ~0u;
			/* the group's slots in order, then singles */
			uint32_t idx = k++;

			for (uint32_t r = 0, base = 0; r < runs;
			     base += rc[r] * SWAP_GROUP, ++r)
				if (idx < base + rc[r] * SWAP_GROUP) {
					slot = rs[r] * SWAP_GROUP +
					       (idx - base);
					break;
				}
			if (slot == ~0u) {
				slot = swap_slots_take_one(&s);
				++singles;
			}
			if (slot == ~0u) {
				++fulls;
				continue;
			}
			bad += swap_slot_used(&s, slot) || owner[slot] != -1;
			if (slot_of[p] != ~0u) {
				swap_slot_free(&s, slot_of[p]);
				owner[slot_of[p]] = -1;
			}
			swap_slot_use(&s, slot);
			owner[slot] = (int)p;
			slot_of[p] = slot;
		}
		/* a page decommitted or found zero: its copy goes */
		if (rand() % 4 == 0) {
			uint32_t p = (uint32_t)rand() % PAGES;

			if (slot_of[p] != ~0u) {
				swap_slot_free(&s, slot_of[p]);
				owner[slot_of[p]] = -1;
				slot_of[p] = ~0u;
			}
		}
	}
	uint32_t live = 0, groups_free = 0;

	for (uint32_t p = 0; p < PAGES; ++p)
		live += slot_of[p] != ~0u;
	for (uint32_t g = 0; g < GROUPS; ++g) {
		uint32_t c = 0;

		for (uint32_t k = 0; k < SWAP_GROUP; ++k)
			c += swap_slot_used(&s, g * SWAP_GROUP + k);
		bad += c != s.live[g];
		groups_free += c == 0;
	}
	printf("random: %u pages live, %u groups free, %u single slots, %u batches' pages found the file full, peak %u\n",
	       live, groups_free, singles, fulls, s.peak);
	check(bad == 0,
	      "random run: a group taken only when empty, a slot held by one page, the counts per group right");
	check(live == s.used && groups_free == s.free_groups,
	      "random run: the totals right");
	check(fulls == 0, "random run: 300 pages never fill 512 slots");
	{
		/*
		 * swap_read_plan: the wanted slots as runs, gaps of at most
		 * `gap` read through, max_runs kept
		 */
		static const uint8_t w1[16] = { 1, 1, 0, 1, 0, 0, 1, 0,
						0, 0, 0, 1, 1, 1, 0, 0 };
		uint32_t rs[8], rc[8];
		uint32_t r = swap_read_plan(w1, 16, 1, rs, rc, 8);

		check(r == 3 && rs[0] == 0 && rc[0] == 4 && rs[1] == 6 &&
			      rc[1] == 1 && rs[2] == 11 && rc[2] == 3,
		      "read plan: gaps of one read through, of two or more a run apart");
		r = swap_read_plan(w1, 16, 0, rs, rc, 8);
		check(r == 4 && rs[0] == 0 && rc[0] == 2 && rs[1] == 3 &&
			      rc[1] == 1 && rs[3] == 11 && rc[3] == 3,
		      "read plan: gap 0, every run exact");
		r = swap_read_plan(w1, 16, 0, rs, rc, 2);
		check(r == 2 && rs[1] == 3 && rc[1] == 11,
		      "read plan: past max_runs the last run stretched over the rest");
		static const uint8_t w0[8] = { 0 };

		check(swap_read_plan(w0, 8, 1, rs, rc, 8) == 0,
		      "read plan: nothing wanted, nothing read");
		uint32_t bytes = 0, wanted = 0;

		r = swap_read_plan(w1, 16, 1, rs, rc, 8);
		for (uint32_t i = 0; i < r; ++i)
			bytes += rc[i];
		for (uint32_t i = 0; i < 16; ++i)
			wanted += w1[i];
		check(wanted == 7 && bytes == 8,
		      "read plan: 7 slots wanted of 16, 8 read (one gap read through), not 16");
		/*
		 * (the pager's default, mmu_wii.c AHEAD_GAP: a command ~ 8
		 * slots)
		 */
		r = swap_read_plan(w1, 16, 8, rs, rc, 8);
		check(r == 1 && rs[0] == 0 && rc[0] == 14,
		      "read plan: gap 8, one run from the first wanted to the last (14 of 16)");
		static const uint8_t w2[24] = { 1, 0, 0, 0, 0, 0, 0, 0,
						0, 0, 1, 1, 0, 0, 0, 0,
						0, 0, 0, 0, 0, 0, 0, 1 };
		r = swap_read_plan(w2, 24, 8, rs, rc, 8);
		check(r == 3 && rs[1] == 10 && rc[1] == 2 && rs[2] == 23 &&
			      rc[2] == 1,
		      "read plan: gap 8, gaps of nine or more slots a run apart");
	}
	printf("slots-test: done, %d passed, %d failed: %s\n", g_passed,
	       g_failed, g_failed ? "FAILED" : "ALL PASSED");
	return g_failed ? 1 : 0;
}
