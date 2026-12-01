/*
 * Reuse distances for the pager's slow faults (FFXI_WII_REUSE=1, mmu_wii.c).
 * For a fault on a page the clock took back, count the pages taken after it
 * that are still out. With k more frames the fault would not have happened if
 * that count is under k. This is exact for LRU (Mattson's stack algorithm),
 * which the clock approximates.
 *
 * Out pages sit in a list, most recent first, capped at cap nodes (cap is the
 * MB measured x 256). A hash by page finds a page's node.
 *
 * Pure code: the caller holds the slow path's lock. tests/wii_reuse_test.c
 * checks it on the host against LRU pools.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define REUSE_NIL 0xFFFFu
/* not in the list: never taken back, or `cap` or more since */
#define REUSE_FAR 0xFFFFFFFFu

struct ReuseDist {
	uint32_t cap, n; /* nodes, and in the list */
	/* the hash's slots - 1 (a power of two, at least 2 x cap) */
	uint32_t hmask;
	/* list ends (head: most recent) and the free node list */
	uint16_t head, tail, free;
	uint32_t *page; /* [node] page + 1 */
	uint16_t *prev, *next; /* [node] */
	uint32_t *hkey; /* [slot] page + 1, 0 empty */
	uint16_t *hnode; /* [slot] its node */
	/* pages dropped at the tail (`cap` or more out after them) */
	uint32_t dropped;
};

static inline uint32_t reuse_hash_slots(uint32_t cap)
{
	uint32_t h = 1;

	while (h < 2u * cap)
		h <<= 1;
	return h;
}

/* bytes for reuse_init's `mem` with `cap` nodes (cap at most 65534) */
static inline size_t reuse_bytes(uint32_t cap)
{
	uint32_t h = reuse_hash_slots(cap);

	return (size_t)cap * (4u + 2u + 2u) + (size_t)h * (4u + 2u) + 8u;
}

static inline void reuse_init(struct ReuseDist *r, uint32_t cap, void *mem)
{
	uint32_t h = reuse_hash_slots(cap);
	uint8_t *m = (uint8_t *)mem;

	memset(m, 0, reuse_bytes(cap));
	r->cap = cap;
	r->n = 0;
	r->hmask = h - 1u;
	r->dropped = 0;
	r->page = (uint32_t *)m, m += (size_t)cap * 4u;
	r->hkey = (uint32_t *)m, m += (size_t)h * 4u;
	r->prev = (uint16_t *)m, m += (size_t)cap * 2u;
	r->next = (uint16_t *)m, m += (size_t)cap * 2u;
	r->hnode = (uint16_t *)m;
	r->head = r->tail = REUSE_NIL;
	for (uint32_t i = 0; i < cap; ++i)
		r->next[i] = (uint16_t)(i + 1u < cap ? i + 1u : REUSE_NIL);
	r->free = cap ? 0 : REUSE_NIL;
}

static inline uint32_t reuse_home(const struct ReuseDist *r, uint32_t key)
{
	return (key * 2654435761u >> 7) & r->hmask;
}

/* the hash's slot holding page + 1 = key, or ~0u */
static inline uint32_t reuse_find(const struct ReuseDist *r, uint32_t key)
{
	for (uint32_t i = reuse_home(r, key);; i = (i + 1u) & r->hmask) {
		if (r->hkey[i] == key)
			return i;
		if (!r->hkey[i])
			return ~0u;
	}
}

/* Linear probing delete without tombstones: later entries move back. */
static inline void reuse_hash_del(struct ReuseDist *r, uint32_t i)
{
	for (uint32_t j = i;;) {
		j = (j + 1u) & r->hmask;
		if (!r->hkey[j])
			break;
		uint32_t k = reuse_home(r, r->hkey[j]);
		/* stays when its home is cyclically in (i, j] */
		if (i <= j ? (i < k && k <= j) : (i < k || k <= j))
			continue;
		r->hkey[i] = r->hkey[j];
		r->hnode[i] = r->hnode[j];
		i = j;
	}
	r->hkey[i] = 0;
}

static inline void reuse_unlink(struct ReuseDist *r, uint16_t x)
{
	uint16_t p = r->prev[x], q = r->next[x];

	if (p != REUSE_NIL)
		r->next[p] = q;
	else
		r->head = q;
	if (q != REUSE_NIL)
		r->prev[q] = p;
	else
		r->tail = p;
	r->page[x] = 0;
	r->next[x] = r->free;
	r->free = x;
	--r->n;
}

/* A page read back in or decommitted leaves the list. */
static inline void reuse_forget(struct ReuseDist *r, uint32_t page)
{
	uint32_t i = reuse_find(r, page + 1u);

	if (i == ~0u)
		return;
	uint16_t x = r->hnode[i];

	reuse_hash_del(r, i);
	reuse_unlink(r, x);
}

/* The clock took page's frame. */
static inline void reuse_evicted(struct ReuseDist *r, uint32_t page)
{
	if (!r->cap)
		return;
	reuse_forget(r, page);
	if (r->n == r->cap) {
		uint16_t t = r->tail;
		uint32_t i = reuse_find(r, r->page[t]);

		if (i != ~0u)
			reuse_hash_del(r, i);
		reuse_unlink(r, t);
		++r->dropped;
	}
	uint16_t x = r->free;

	r->free = r->next[x];
	r->page[x] = page + 1u;
	r->prev[x] = REUSE_NIL;
	r->next[x] = r->head;
	if (r->head != REUSE_NIL)
		r->prev[r->head] = x;
	else
		r->tail = x;
	r->head = x;
	++r->n;
	uint32_t i = reuse_home(r, page + 1u);

	while (r->hkey[i])
		i = (i + 1u) & r->hmask;
	r->hkey[i] = page + 1u;
	r->hnode[i] = x;
}

/*
 * A slow fault on page: returns how many pages were taken after it and are
 * still out, or REUSE_FAR. Removes the page from the list.
 */
static inline uint32_t reuse_back(struct ReuseDist *r, uint32_t page)
{
	uint32_t i = reuse_find(r, page + 1u);

	if (i == ~0u)
		return REUSE_FAR;
	uint16_t x = r->hnode[i];
	uint32_t d = 0;

	for (uint16_t y = r->head; y != x && y != REUSE_NIL; y = r->next[y])
		++d;
	reuse_hash_del(r, i);
	reuse_unlink(r, x);
	return d;
}
