/*
 * Slots of the kept swap file (mmu_wii.c). Slots are 4 KB, eight to a 32 KB
 * group. A group is one page of libdvm's cache, and one cluster on a card
 * with 32 KB clusters, so writing whole free groups sends one transfer with
 * no read first. A cursor walks the file so writes go in order, which SD
 * cards take fastest. A group is reused once all eight slots are free. With
 * no free group, single slots are handed out, one write each.
 *
 * Pure code: the caller holds the slow path's lock.
 * tests/wii_swap_slots_test.c checks it on the host.
 */
#pragma once

#include <stdint.h>
#include <string.h>

#define SWAP_GROUP 8u /* slots a group */

struct SwapSlots {
	uint32_t groups; /* the file's */
	uint8_t *live; /* [group] its slots in use, 0..8 */
	uint32_t *bits; /* [slot / 32] bit slot % 32: in use */
	uint32_t cursor; /* the next group to look at */
	uint32_t one; /* the next slot to look at for a single one */
	uint32_t used, peak; /* slots in use, now and at most */
	uint32_t free_groups;
};

/* live: `groups` bytes; bits: (groups * 8 + 31) / 32 words */
static inline void swap_slots_init(struct SwapSlots *s, uint32_t groups,
				   uint8_t *live, uint32_t *bits)
{
	memset(s, 0, sizeof(*s));
	s->groups = groups;
	s->live = live;
	s->bits = bits;
	s->free_groups = groups;
	memset(live, 0, groups);
	memset(bits, 0, (groups * SWAP_GROUP + 31u) / 32u * 4u);
}

static inline int swap_slot_used(const struct SwapSlots *s, uint32_t slot)
{
	return (s->bits[slot >> 5] >> (slot & 31u)) & 1u;
}

static inline void swap_slot_use(struct SwapSlots *s, uint32_t slot)
{
	uint32_t g = slot / SWAP_GROUP;

	s->bits[slot >> 5] |= 1u << (slot & 31u);
	if (s->live[g]++ == 0)
		--s->free_groups;
	if (++s->used > s->peak)
		s->peak = s->used;
}

static inline void swap_slot_free(struct SwapSlots *s, uint32_t slot)
{
	uint32_t g = slot / SWAP_GROUP;

	if (!swap_slot_used(s, slot))
		/* a double free would mark a live group free */
		return;
	s->bits[slot >> 5] &= ~(1u << (slot & 31u));
	if (--s->live[g] == 0)
		++s->free_groups;
	--s->used;
}

/*
 * Up to `want` free groups from the cursor on, as runs of neighbours
 * (run_start[i], run_count[i]; at most max_runs runs): the number of groups
 * had. Their slots are not in use until swap_slot_use.
 */
static inline uint32_t
swap_slots_take_groups(struct SwapSlots *s, uint32_t want, uint32_t *run_start,
		       uint32_t *run_count, uint32_t max_runs,
		       uint32_t *runs_out)
{
	uint32_t got = 0, runs = 0,
		 g = s->cursor % (s->groups ? s->groups : 1u);
	for (uint32_t step = 0;
	     step < s->groups && got < want && s->free_groups > got;
	     ++step, g = (g + 1u) % s->groups) {
		if (s->live[g])
			continue;
		if (runs && run_start[runs - 1] + run_count[runs - 1] == g)
			++run_count[runs - 1];
		else if (runs < max_runs)
			run_start[runs] = g, run_count[runs] = 1, ++runs;
		else
			break;
		++got;
		s->cursor = (g + 1u) % s->groups;
	}
	*runs_out = runs;
	return got;
}

/*
 * One free slot anywhere, ~0u when every slot is in use. Not marked in use
 * until swap_slot_use.
 */
static inline uint32_t swap_slots_take_one(struct SwapSlots *s)
{
	uint32_t slots = s->groups * SWAP_GROUP;

	if (s->used >= slots)
		return ~0u;
	uint32_t w = (s->one % slots) >> 5, words = (slots + 31u) / 32u;

	for (uint32_t step = 0; step <= words; ++step, w = (w + 1u) % words) {
		uint32_t free = ~s->bits[w];

		if (w == words - 1u && (slots & 31u))
			free &= (1u << (slots & 31u)) - 1u;
		if (free) {
			uint32_t slot =
				(w << 5) + (uint32_t)__builtin_ctz(free);
			s->one = slot + 1u;
			return slot;
		}
	}
	return ~0u;
}

/*
 * Plans a fault's reads over the n slots of its window. want[i] marks the
 * slots to read. Returns the runs (offsets from the window start), at most
 * max_runs; the last run stretches over any rest. A gap of up to gap unwanted
 * slots is read through, since a 4 KB slot costs about 0.33 ms on the card and
 * an extra command costs more.
 */
static inline uint32_t swap_read_plan(const uint8_t *want, uint32_t n,
				      uint32_t gap, uint32_t *run_start,
				      uint32_t *run_count, uint32_t max_runs)
{
	uint32_t runs = 0;

	for (uint32_t i = 0; i < n && max_runs; ++i) {
		if (!want[i])
			continue;
		if (runs &&
		    i - (run_start[runs - 1] + run_count[runs - 1]) <= gap)
			run_count[runs - 1] = i + 1u - run_start[runs - 1];
		else if (runs < max_runs)
			run_start[runs] = i, run_count[runs] = 1, ++runs;
		else
			run_count[runs - 1] = i + 1u - run_start[runs - 1];
	}
	return runs;
}
