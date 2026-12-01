/*
 * Character group records, counted only. A stage B group is the PS2's group
 * packet: a state per (mesh segment, material variant) plus loads per actor
 * and frame. This keeps a table of records keyed by (slot, state hash without
 * the loads) and counts how many groups would find one, how many records a
 * window needs, and how often light sets repeat. It makes no lists.
 * Included by gfx_gx.c and by its host test.
 */
#pragma once
#include <stdint.h>
#include <string.h>

enum {
	CL_RECS = 1024, /* (the table: 4-way buckets) */
	CL_SLOTS = 512, /* (the segments holding records) */
	CL_LIGHTS = 64, /* (the light-set table: the design's 6.3) */
	/* (the variants a slot keeps, LRU within: the design's section 5) */
	CL_VARIANTS = 4,
	/* (a record's list and header, the design's section 9) */
	CL_REC_BYTES = 500
};

struct ClRec {
	uint64_t key;
	const void *slot;
	/* (the frame it was last drawn; the window it was last drawn in) */
	uint32_t last, win;
	uint8_t used;
};

struct ClSlot {
	const void *slot;
	uint16_t nvar;
	uint8_t used;
};

struct ClLight {
	uint64_t key;
	uint8_t used;
};

/* what a window counts (taken and cleared at each log line) */
struct ClWindow {
	uint64_t groups, hits, new_rec, over_variants, evicted;
	uint64_t ls_hits, ls_derived;
	/* (groups the list would not serve, by reason) */
	uint64_t point, interleave, no_decl, unlit;
};

struct Charslist {
	struct ClRec rec[CL_RECS];
	struct ClSlot slot[CL_SLOTS];
	struct ClLight ls[CL_LIGHTS];
	struct ClWindow w;
	uint64_t flushes, total_groups, total_hits;
	/* (the window's number: a record drawn in it is live in it) */
	uint32_t win;
	uint32_t live_max; /* (the most records live in one window) */
	uint32_t held; /* (records now in the table) */
};

static inline uint32_t cl_mix(uint64_t k)
{
	return (uint32_t)(k ^ (k >> 32) ^ (k >> 17));
}

static inline struct ClSlot *cl_slot_find(struct Charslist *c, const void *slot,
					  int make)
{
	const uint32_t h =
		cl_mix((uint64_t)(uintptr_t)slot * 0x9E3779B97F4A7C15ull);
	struct ClSlot *hole = NULL;

	for (uint32_t i = 0; i < 8; ++i) {
		struct ClSlot *s = &c->slot[(h + i) % CL_SLOTS];

		if (s->used && s->slot == slot)
			return s;
		if (!s->used && !hole)
			hole = s;
	}
	if (!make)
		return NULL;
	/*
	 * (a full run: the first of them gives way, its count lost with it: the
	 * variant limit is then a floor)
	 */
	if (!hole)
		hole = &c->slot[h % CL_SLOTS];
	hole->slot = slot;
	hole->nvar = 0;
	hole->used = 1;
	return hole;
}

/*
 * one group of a stage B draw: its slot, its key (never 0) and its light set's
 * key (0: unlit). Returns 1 when the slot has a record of this key (the list
 * would be called), 0 when it has none (the record is then made in the book, as
 * a capture would make it)
 */
static inline int cl_note(struct Charslist *c, const void *slot, uint64_t key,
			  uint64_t lskey, uint32_t frame)
{
	const uint32_t h = cl_mix(key);
	struct ClRec *hole = NULL, *oldest = NULL;

	c->w.groups++;
	c->total_groups++;
	if (lskey) {
		struct ClLight *l = &c->ls[lskey % CL_LIGHTS];

		if (l->used && l->key == lskey)
			c->w.ls_hits++;
		else {
			c->w.ls_derived++;
			l->key = lskey;
			l->used = 1;
		}
	} else
		c->w.unlit++;
	for (uint32_t i = 0; i < 4; ++i) {
		struct ClRec *r = &c->rec[(h & ~3u) % CL_RECS + i];

		if (r->used && r->key == key && r->slot == slot) {
			r->last = frame;
			r->win = c->win;
			c->w.hits++;
			c->total_hits++;
			return 1;
		}
		if (!r->used) {
			if (!hole)
				hole = r;
		} else if (!oldest || r->last < oldest->last)
			oldest = r;
	}
	struct ClRec *r = hole;

	if (!r) {
		r = oldest;
		struct ClSlot *es = cl_slot_find(c, r->slot, 0);

		if (es && es->nvar)
			es->nvar--;
		c->w.evicted++;
		c->held--;
	}
	r->key = key, r->slot = slot, r->last = frame, r->win = c->win,
	r->used = 1;
	c->held++;
	c->w.new_rec++;
	struct ClSlot *s = cl_slot_find(c, slot, 1);

	if (++s->nvar > CL_VARIANTS)
		c->w.over_variants++;
	return 0;
}

/*
 * every record given up (a switch moved, a device Reset, a zone change); the
 * window's counts stay
 */
static inline void cl_flush(struct Charslist *c)
{
	memset(c->rec, 0, sizeof(c->rec));
	memset(c->slot, 0, sizeof(c->slot));
	memset(c->ls, 0, sizeof(c->ls));
	c->held = 0;
	c->flushes++;
}

/*
 * a mesh's segments are gone (its cache gave it up): the records of this slot
 * end with it
 */
static inline void cl_drop_slot(struct Charslist *c, const void *slot)
{
	struct ClSlot *s = cl_slot_find(c, slot, 0);

	if (!s)
		return;
	for (uint32_t i = 0; i < CL_RECS; ++i)
		if (c->rec[i].used && c->rec[i].slot == slot) {
			c->rec[i].used = 0;
			c->held--;
		}
	s->used = 0;
}

/*
 * the records drawn in this window, and the window's figures (cleared; the next
 * window begins)
 */
static inline struct ClWindow cl_window_take(struct Charslist *c,
					     uint32_t *live)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < CL_RECS; ++i)
		n += c->rec[i].used && c->rec[i].win == c->win;
	if (n > c->live_max)
		c->live_max = n;
	if (live)
		*live = n;
	struct ClWindow w = c->w;

	memset(&c->w, 0, sizeof(c->w));
	c->win++;
	return w;
}
