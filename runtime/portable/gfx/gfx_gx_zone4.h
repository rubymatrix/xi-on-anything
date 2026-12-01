/*
 * Stage Z4: the zone draw as a list call, like the PS2's DrawBGModel, which
 * builds a group's state once and then sends a matrix and a DMA CALL per
 * instance. A draw's state is kept as a record (WlD3d8Z4Rec) under a 64-bit
 * key of every state field the back end reads. A hit the device validates
 * skips the whole path: the record replayed, the draw's matrices and fog, then
 * Z1's display list. Fog values and the texture factor are sent per run. A miss
 * takes the old path with a capture. At most `build` captures a frame; bytes
 * are capped, least recently drawn first out. FFXI_GX_ZONE4_DRY=N compares one
 * hit in N with the old path. Included by gfx_gx.c and by its host test.
 */
#pragma once
#include <stdint.h>
#include <string.h>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#include "gfx_zpkt.h"
#include "gfx_z4hoist.h"
#include "wl/platform/gx_raw.h"
#include "wl/platform/gx_record.h"
#include "gxroom.h"

struct Z4Entry {
	struct Z4Entry *next, *lru_prev, *lru_next;
	/*
	 * (zpktfast 8) the head's number in the heads' table (gfx_z4hoist.h
	 * struct Z4Heads): 0 not asked yet (and wherever the head is written
	 * again), Z4_HEAD_NONE the table had no room; in the line a hit reads
	 * anyway (the padding before the key on the Wii)
	 */
	uint16_t head_id;
	uint64_t key;
	/* (the zone entry the record is of: its list's release ends it) */
	const void *owner;
	WlD3d8Z4Rec *rec;
	uint32_t bytes, frame; /* (the record's; the frame it was last drawn) */
	struct Z4Head head;
	int has_head;
	/*
	 * the record's slot in the handle table (gfx_zpkt.h), 0: none; given
	 * back before the record is freed
	 */
	uint16_t zslot;
	/*
	 * (z4neg 2) 1 once a lookup or a handle has found the record since its
	 * capture
	 */
	uint8_t hit;
};

enum { Z4_BUCKETS = 512 };

struct GxZone4Stats {
	uint64_t asked, hits, runs, miss, captured, replaced, evicted, flushed,
		over_build, over_cap, paused;
	uint64_t over_floor;
	uint64_t refused[WL_D3D8_Z4_WHY_COUNT];
	uint64_t nocap[WL_D3D8_Z4_NOCAP_COUNT];
	/*
	 * the "texture" not-kept captures by what the stage read and by the
	 * caller (0 the guest's DrawPrimitive wrapper f_1000ca00, 1 the zone's
	 * body gxworld)
	 */
	uint64_t texwhy[2][WL_D3D8_Z4_TEX_COUNT];
	/* the negative cache: arms not made, by why; entries made */
	uint64_t neg_skipped[WL_D3D8_Z4_NOCAP_COUNT], neg_made, neg_dropped;
	/*
	 * (z4neg 2) the churn slots: arms not made, slots blocked, blocks run
	 * out
	 */
	uint64_t churn_skipped, churn_made, churn_dropped;
	/* the dry check */
	uint64_t compared, different, begin_refused, key_incomplete;
	uint64_t diff_fifo[WL_GX_FIFO_KINDS];
	uint64_t diff_field;
	char first[200];
	/*
	 * the raw lists' dry check: the register files after the run and after
	 * begin's draw compared
	 */
	uint64_t raw_compared, raw_different, raw_unread;
	uint64_t raw_diff_class[3]; /* (BP, CP, XF) */
	char raw_first[200];
	/*
	 * by register: the hits where it differed (key: unit << 16 | register,
	 * unit 1 BP, 2 CP, 3 XF), the first 24 registers seen; the differences
	 * of the others counted together
	 */
	struct {
		uint32_t key;
		uint64_t n;
	} raw_regs[24];
	uint64_t raw_regs_other;
	/*
	 * registers that differed only in the fields of a TEV stage past the
	 * stage count (genMode's, the same in both): the other half of a pair
	 * (TEV orders BP 0x28-0x2F, konst selects 0xF6-0xFD) that
	 * GX_SetTevOrder and GX_SetTevKColorSel write from libogc's copy, a
	 * stage no pixel reads; not counted different (in raw_regs as unit 4,
	 * "past")
	 */
	uint64_t raw_past;
};

/*
 * a key whose capture was not kept for a reason of its own state: not armed
 * again until `until` (a frame)
 */
enum { Z4_NEG_SLOTS = 512, Z4_NEG_FRAMES = 32 };
struct Z4Neg {
	uint64_t key;
	const void *owner;
	uint32_t until;
	uint8_t why;
};

/*
 * (z4neg 2, the effects' element meshes: N6-host) a draw outside the zone's
 * body, named by its (owner, list, nverts) hashed (`id`, the caller's, never 0:
 * gfx_gx.c zone4_churn_id), whose key is new at each miss: its last capture's
 * key and frame and the misses in a row whose last capture, from an earlier
 * frame 2 frames ago or less, was never hit (`strikes`). At Z4_CHN_STRIKES the
 * id is not armed until `until` (Z4_NEG_FRAMES on); the draw is the old path's
 * either way. Ended as z4neg's entries are: the frames, the owner's release, a
 * switch (zone4_neg_clear)
 */
enum {
	Z4_CHN_SLOTS =
		256, /* (8 KB; the effects have 10-15 such draws a frame) */
	Z4_CHN_STRIKES = 2,
	Z4_CHN_AGE = 2
};
struct Z4Chn {
	uint64_t key; /* the last capture's */
	const void *owner;
	uint32_t id, frame, until;
	uint8_t strikes;
};

struct Zone4 {
	struct Z4Entry *bucket[Z4_BUCKETS];
	struct Z4Entry *lru_head, *lru_tail; /* head: the most recently drawn */
	uint32_t bytes, cap, count, frame, built, build;
	uint32_t dry_tick;
	int paused;
	/*
	 * the negative cache: neg_on 0 off; neg direct mapped by key; `caller`
	 * 1 while the body draws
	 */
	int neg_on, caller;
	struct Z4Neg neg[Z4_NEG_SLOTS];
	struct Z4Chn chn[Z4_CHN_SLOTS]; /* (neg_on 2) */
	/* the capture draws' FIFO bytes kept as raw lists (wl_d3d8_z4raw_*) */
	int raw;
	/*
	 * the MEM2 floor: a capture is not made while room (KB of MEM2
	 * unclaimed, bytes) is under it; room NULL: no floor
	 */
	uint32_t (*room)(void);
	uint32_t floor_bytes;
	/* the handle table the entries' slots are in (NULL: none made) */
	struct ZpTab *zp;
	/*
	 * the packet runtime's dry draw: the register file its state left (the
	 * back end's copy), compared with begin's of the same draw by zone4_dry
	 * (in pkt_st: zone4_raw_compare's counts, apart from the raw lists'
	 * own)
	 */
	const struct WlGxRegs *pkt_regs;
	struct GxZone4Stats *pkt_st;
	/* a capture pending (armed before begin, finished after) */
	uint64_t pend_key;
	const void *pend_owner;
	int pending, replace;
	/*
	 * (zpktfast 8) every zone4_flush, records or none: the heads' table
	 * emptied at the next hit (z4_heads_sync)
	 */
	uint32_t flushes;
	struct GxZone4Stats st;
};

static void zone4_unlink(struct Zone4 *z, struct Z4Entry *e)
{
	if (e->lru_prev)
		e->lru_prev->lru_next = e->lru_next;
	else
		z->lru_head = e->lru_next;
	if (e->lru_next)
		e->lru_next->lru_prev = e->lru_prev;
	else
		z->lru_tail = e->lru_prev;
	e->lru_prev = e->lru_next = NULL;
}

static void zone4_front(struct Zone4 *z, struct Z4Entry *e)
{
	e->lru_prev = NULL;
	e->lru_next = z->lru_head;
	if (z->lru_head)
		z->lru_head->lru_prev = e;
	z->lru_head = e;
	if (!z->lru_tail)
		z->lru_tail = e;
}

static void zone4_drop(struct Zone4 *z, struct Z4Entry *e)
{
	struct Z4Entry **pp = &z->bucket[e->key % Z4_BUCKETS];

	while (*pp && *pp != e)
		pp = &(*pp)->next;
	if (*pp)
		*pp = e->next;
	zone4_unlink(z, e);
	z->bytes -= e->bytes;
	z->count--;
	if (z->zp && e->zslot)
		zp_unref(z->zp, e->zslot);
	wl_d3d8_z4_free(e->rec);
	free(e);
}

/*
 * every record given up (a switch moved, an entry dropped, the lever paused:
 * the device's table of programs and light sets with them)
 */
static void zone4_flush(struct Zone4 *z)
{
	if (z->count)
		z->st.flushed++;
	z->flushes++;
	while (z->lru_head)
		zone4_drop(z, z->lru_head);
	wl_d3d8_z4_reset();
}

/*
 * the zone entry `owner`'s list released (the entry dropped): its records ended
 */
static void zone4_neg_clear(struct Zone4 *z)
{
	memset(z->neg, 0, sizeof(z->neg));
	memset(z->chn, 0, sizeof(z->chn));
}

static void zone4_forget_owner(struct Zone4 *z, const void *owner)
{
	wl_d3d8_pkt_forget_owner(owner);
	for (unsigned int i = 0; i < Z4_NEG_SLOTS; ++i)
		if (z->neg[i].until && z->neg[i].owner == owner)
			memset(&z->neg[i], 0, sizeof(z->neg[i]));
	for (unsigned int i = 0; i < Z4_CHN_SLOTS; ++i)
		if (z->chn[i].id && z->chn[i].owner == owner)
			memset(&z->chn[i], 0, sizeof(z->chn[i]));
	for (struct Z4Entry *e = z->lru_head; e;) {
		struct Z4Entry *nx = e->lru_next;

		if (e->owner == owner)
			zone4_drop(z, e);
		e = nx;
	}
}

static void zone4_init(struct Zone4 *z, uint32_t cap_bytes, uint32_t build)
{
	memset(z, 0, sizeof(*z));
	z->cap = cap_bytes;
	z->build = build;
}

/* at each present: the frame's build budget again */
static void zone4_frame(struct Zone4 *z)
{
	z->frame++;
	z->built = 0;
	/*
	 * (the device's table of programs is never given back one by one: at a
	 * frame's start it is made new when no record is kept or it is nearly
	 * full)
	 */
	if (z->count == 0 || wl_d3d8_z4_programs() >= 36u)
		zone4_flush(z);
}

static struct Z4Entry *zone4_find(struct Zone4 *z, uint64_t key)
{
	for (struct Z4Entry *e = z->bucket[key % Z4_BUCKETS]; e; e = e->next)
		if (e->key == key)
			return e;
	return NULL;
}

/*
 * a draw's record, or NULL; asked and found counted, the record made the most
 * recent
 */
static struct Z4Entry *zone4_lookup(struct Zone4 *z, uint64_t key)
{
	z->st.asked++;
	if (z->paused)
		return z->st.paused++, NULL;
	struct Z4Entry *e = zone4_find(z, key);

	if (e) {
		z->st.hits++;
		if (z->lru_head != e) {
			zone4_unlink(z, e);
			zone4_front(z, e);
		}
		e->frame = z->frame;
		e->hit = 1;
	} else
		z->st.miss++;
	return e;
}

/*
 * a hit by handle: counted as a lookup's, the record made the most recent once
 * a frame (a lookup by key does it at every hit; the way does not look up, so
 * that hot records would reach the tail first and be the first given up at the
 * next capture)
 */
static inline void zone4_touch(struct Zone4 *z, struct Z4Entry *e)
{
	z->st.asked++;
	z->st.hits++;
	if (e->frame != z->frame) {
		if (z->lru_head != e) {
			zone4_unlink(z, e);
			zone4_front(z, e);
		}
		e->frame = z->frame;
		e->hit = 1;
	}
}

/*
 * (z4neg 2) whether the churn slot of `id` lets the miss of `key` be armed: 0
 * not (counted)
 */
static int zone4_churn_lets(struct Zone4 *z, uint64_t key, uint32_t id)
{
	struct Z4Chn *c = &z->chn[id % Z4_CHN_SLOTS];

	if (c->id != id)
		return 1;
	if (c->until) {
		if (c->until > z->frame)
			return z->st.churn_skipped++, 0;
		/* (run out: tried again) */
		memset(c, 0, sizeof(*c));
		z->st.churn_dropped++;
		return 1;
	}
	if (c->key == key || c->frame == z->frame)
		/*
		 * (the same key: a record not kept or given up; the same frame:
		 * another instance's state, not seen a frame yet)
		 */
		return 1;
	if (z->frame - c->frame > Z4_CHN_AGE) {
		c->strikes = 0;
		return 1;
	}
	/*
	 * (a record not found, flushed or evicted or never kept, tells nothing:
	 * no strike)
	 */
	const struct Z4Entry *e = zone4_find(z, c->key);

	if (!e)
		return 1;
	if (e->hit) {
		c->strikes = 0;
		return 1;
	}
	if (++c->strikes < Z4_CHN_STRIKES)
		return 1;
	c->until = z->frame + Z4_NEG_FRAMES;
	c->strikes = 0;
	z->st.churn_made++;
	z->st.churn_skipped++;
	return 0;
}

/* (z4neg 2) an armed miss of `id` noted in its slot */
static void zone4_churn_armed(struct Zone4 *z, uint64_t key, const void *owner,
			      uint32_t id)
{
	struct Z4Chn *c = &z->chn[id % Z4_CHN_SLOTS];

	if (c->id != id) {
		memset(c, 0, sizeof(*c));
		c->id = id;
	}
	c->key = key;
	c->owner = owner;
	c->frame = z->frame;
}

/*
 * before the old path's begin: whether to capture (the frame's budget, the
 * lever), and the capture armed. `churn_id`: the draw's (owner, list, nverts)
 * hashed for z4neg 2's churn slot, outside the zone's body only; 0 none
 */
static int zone4_arm_x(struct Zone4 *z, WlD3d8Device *dev, uint64_t key,
		       const void *owner, uint64_t lskey, uint32_t churn_id)
{
	if (z->paused)
		return 0;
	if (z->neg_on) {
		/*
		 * (a key not kept for its own state, 32 frames ago or less: not
		 * captured again; the draw is the old path's either way, only
		 * the capture's log and re-planning go. Ended by: 32 frames,
		 * the owner's release (zone4_forget_owner), a switch
		 * (gfx_gx_zone4_flush) or the key changing, which it does with
		 * the draw's state and the epoch)
		 */
		struct Z4Neg *n = &z->neg[key % Z4_NEG_SLOTS];

		if (n->until && n->key == key) {
			if (n->until > z->frame)
				return z->st.neg_skipped[n->why]++, 0;
			memset(n, 0, sizeof(*n));
			z->st.neg_dropped++;
		}
	}
	churn_id = z->neg_on >= 2 ? churn_id : 0;
	if (churn_id && !zone4_churn_lets(z, key, churn_id))
		return 0;
	if (z->built >= z->build)
		return z->st.over_build++, 0;
	if (gxroom_low() || (z->room && z->room() < z->floor_bytes))
		/*
		 * (the arena under a floor: the characters' arrays come first)
		 */
		return z->st.over_floor++, 0;
	if (churn_id)
		zone4_churn_armed(z, key, owner, churn_id);
	z->pend_key = key;
	z->pend_owner = owner;
	z->pending = 1;
	wl_d3d8_z4_capture(dev, lskey);
	if (z->raw)
		wl_d3d8_z4raw_begin();
	return 1;
}
/*
 * after begin (and the list call): the record it made kept under the key, a
 * record of the key before it replaced
 */
static void zone4_done(struct Zone4 *z)
{
	if (!z->pending)
		return;
	z->pending = 0;
	unsigned int why = 0;
	WlD3d8Z4Rec *r = wl_d3d8_z4_take(&why);

	if (z->raw)
		/*
		 * (the capture's FIFO bytes kept in the record; r NULL: the
		 * mark dropped)
		 */
		wl_d3d8_z4raw_compile(r);
	if (!r) {
		z->st.nocap[why < WL_D3D8_Z4_NOCAP_COUNT ? why : 0]++;
		if (why == WL_D3D8_Z4_NOCAP_TEXTURE) {
			unsigned int tw = wl_d3d8_z4_texwhy_last();

			z->st.texwhy[z->caller != 0][tw]++;
		}
		/*
		 * (only the reasons that the draw's own state sets, or that the
		 * in-game clock settles: not MEMORY, PROGRAMS (the table's,
		 * which a frame's start empties) or REFUSED, which are the
		 * device's)
		 */
		if (z->neg_on && (why == WL_D3D8_Z4_NOCAP_UNARMED ||
				  why == WL_D3D8_Z4_NOCAP_TEXTURE ||
				  why == WL_D3D8_Z4_NOCAP_NOBEGIN ||
				  why == WL_D3D8_Z4_NOCAP_OVERFLOW)) {
			struct Z4Neg *n = &z->neg[z->pend_key % Z4_NEG_SLOTS];

			n->key = z->pend_key, n->owner = z->pend_owner,
			n->until = z->frame + Z4_NEG_FRAMES,
			n->why = (uint8_t)why;
			z->st.neg_made++;
		}
		return;
	}
	const uint32_t bytes =
		wl_d3d8_z4_rec_bytes(r) + (uint32_t)sizeof(struct Z4Entry);
	struct Z4Entry *old = zone4_find(z, z->pend_key);

	if (old) {
		zone4_drop(z, old);
		z->st.replaced++;
	}
	/* the cap: the least recently drawn given up, none drawn this frame */
	while (z->bytes + bytes > z->cap && z->lru_tail &&
	       z->lru_tail->frame != z->frame)
		zone4_drop(z, z->lru_tail), z->st.evicted++;
	struct Z4Entry *e = z->bytes + bytes > z->cap ?
				    NULL :
				    (struct Z4Entry *)calloc(1, sizeof(*e));
	if (!e) {
		z->st.over_cap += e == NULL;
		wl_d3d8_z4_free(r);
		return;
	}
	e->key = z->pend_key, e->owner = z->pend_owner, e->rec = r,
	e->bytes = bytes, e->frame = z->frame;
	e->next = z->bucket[e->key % Z4_BUCKETS];
	z->bucket[e->key % Z4_BUCKETS] = e;
	zone4_front(z, e);
	z->bytes += bytes;
	z->count++;
	z->built++;
	z->st.captured++;
}

/*
 * a hit's record run for the draw, its list called and the draw ended: 1 drawn,
 * 0 refused (the old path; *recapture: the refusal is one a new capture mends:
 * the lights' set not known, a colour range, a texture)
 */
static int zone4_run_draw(struct Zone4 *z, WlD3d8Device *dev,
			  const struct GfxNative *x, struct Z4Entry *e,
			  const float world[16], uint64_t lskey,
			  const WlD3d8Z4Per *per, uint32_t prim, uint32_t n,
			  uint32_t gx_frame, struct GxZoneStats *st,
			  int *recapture)
{
	WlD3d8External ext;
	unsigned int why = 0;

	zone_external(x, &ext);
	*recapture = 0;
	if (!*x->list)
		return 0;
	if (!wl_d3d8_z4_run(dev, e->rec, &ext, world, lskey, per, &why)) {
		z->st.refused[why < WL_D3D8_Z4_WHY_COUNT ? why : 0]++;
		*recapture = why == WL_D3D8_Z4_LIGHT ||
			     why == WL_D3D8_Z4_RANGE ||
			     why == WL_D3D8_Z4_TEXTURE;
		return 0;
	}
	z->st.runs++;
	if (!zone_device_lists(dev, x, prim, n, gx_frame, st, &ext))
		/*
		 * (no list under its layout and none recorded: the old path,
		 * the device's world the draw's)
		 */
		return 0;
	return 1;
}

/* a register's difference counted by register (struct GxZone4Stats.raw_regs) */
static void zone4_raw_reg_count(struct GxZone4Stats *st, uint32_t key)
{
	const unsigned int n = (unsigned int)ARRAY_SIZE(st->raw_regs);

	for (unsigned int i = 0; i < n; ++i) {
		if (st->raw_regs[i].n && st->raw_regs[i].key == key) {
			st->raw_regs[i].n++;
			return;
		}
		if (!st->raw_regs[i].n) {
			st->raw_regs[i].key = key;
			st->raw_regs[i].n = 1;
			return;
		}
	}
	st->raw_regs_other++;
}

/*
 * the fields of BP register `r` that belong to TEV stages at or past `ntev`
 * (the stage count): a pair register's other half. BP 0x28-0x2F (RAS1_TREF):
 * stage 2k bits 0-9 (map, coordinate, enable, colour), stage 2k + 1 bits 12-21;
 * 0xF6-0xFD (TEV_KSEL): stage 2k's konst selects bits 4-13, 2k + 1's bits 14-23
 * (bits 0-3 a swap table's, always read)
 */
static uint32_t zone4_raw_past_mask(unsigned int r, unsigned int ntev)
{
	uint32_t m = 0;

	if (r >= 0x28 && r <= 0x2F) {
		const unsigned int k = r - 0x28;

		m |= 2 * k >= ntev ? 0x0003FFu : 0u;
		m |= 2 * k + 1 >= ntev ? 0x3FF000u : 0u;
	} else if (r >= 0xF6 && r <= 0xFD) {
		const unsigned int k = r - 0xF6;

		m |= 2 * k >= ntev ? 0x003FF0u : 0u;
		m |= 2 * k + 1 >= ntev ? 0xFFC000u : 0u;
	}
	return m;
}

/*
 * the fields of a matrix-index register (CP 0x30 and XF 0x1018 `hi` 0: the
 * position's bits 0-5, coordinates 0-3's bits 6-29; CP 0x40 and XF 0x1019 `hi`
 * 1: coordinates 4-7's bits 0-23) of the coordinates at or past `ncoord` (the
 * coordinate count): no coordinate generated reads them, and libogc writes both
 * registers whole from its copies at any generator's set (GX_SetTexCoordGen's
 * bit 0x04000000), a layout's own included
 */
static uint32_t zone4_raw_mtx_unread(unsigned int hi, unsigned int ncoord)
{
	uint32_t m = 0;

	for (unsigned int n = hi ? 4u : 0u; n < (hi ? 8u : 4u); ++n)
		m |= n >= ncoord ? 0x3Fu << (hi ? 6u * (n - 4u) : 6u + 6u * n) :
				   0u;
	return m;
}

/*
 * the fields of a vertex format's word `word` (0: CP 0x70 + f, VAT A; 1: 0x80 +
 * f, B; 2: 0x90 + f, C) of the attributes the vertex descriptor (CP 0x50 `lo`,
 * 0x60 `hi`) does not send: no vertex reads them, and libogc writes a format's
 * three words whole from its copies at any attribute's set (GX_SetVtxAttrFmt's
 * bit 0x0010). A: the normal's bits 9-12 and its index3 bit 31, colour 0's
 * 13-16, colour 1's 17-20, coordinate 0's 21-29; B: coordinates 1-3's nine bits
 * each from 0, 4's count and size 27-30; C: 4's shift 0-4, 5-7's nine bits each
 * from 5
 */
static uint32_t zone4_raw_vat_unread(unsigned int word, uint32_t lo,
				     uint32_t hi)
{
	uint32_t m = 0;
#define Z4_TEX_SENT(n) (((hi >> (2u * (n))) & 3u) != 0u)
	if (word == 0) {
		m |= (lo >> 11 & 3u) ? 0u : 0x80001E00u;
		m |= (lo >> 13 & 3u) ? 0u : 0x0001E000u;
		m |= (lo >> 15 & 3u) ? 0u : 0x001E0000u;
		m |= Z4_TEX_SENT(0) ? 0u : 0x3FE00000u;
	} else if (word == 1) {
		for (unsigned int n = 1; n < 4u; ++n)
			m |= Z4_TEX_SENT(n) ? 0u : 0x1FFu << (9u * (n - 1u));
		m |= Z4_TEX_SENT(4) ? 0u : 0x78000000u;
	} else {
		m |= Z4_TEX_SENT(4) ? 0u : 0x1Fu;
		for (unsigned int n = 5; n < 8u; ++n)
			m |= Z4_TEX_SENT(n) ? 0u :
					      0x1FFu << (5u + 9u * (n - 5u));
	}
#undef Z4_TEX_SENT
	return m;
}

/*
 * the five registers that differed most often, "BP 30 x43000,..." (and the
 * others' count); "none" when none
 */
static int zone4_raw_regs_text(char *out, size_t size,
			       const struct GxZone4Stats *st)
{
	const unsigned int n = (unsigned int)ARRAY_SIZE(st->raw_regs);
	uint8_t used[ARRAY_SIZE(st->raw_regs)] = { 0 };
	uint64_t rest = st->raw_regs_other;
	int at = 0;

	if (size)
		out[0] = 0;
	for (unsigned int k = 0; k < 5u; ++k) {
		unsigned int best = n;

		for (unsigned int i = 0; i < n; ++i)
			if (st->raw_regs[i].n && !used[i] &&
			    (best == n ||
			     st->raw_regs[i].n > st->raw_regs[best].n))
				best = i;
		if (best == n || at < 0 || (size_t)at >= size)
			break;
		used[best] = 1;
		const uint32_t key = st->raw_regs[best].key, unit = key >> 16;

		at += snprintf(out + at, size - (size_t)at, "%s%s %0*x%s x%llu",
			       at ? ", " : "",
			       unit == 3 || unit == 6 ? "XF" :
			       unit == 2 || unit == 5 ? "CP" :
							"BP",
			       unit == 3 || unit == 6 ? 4 : 2,
			       (unsigned int)(key & 0xFFFFu),
			       unit >= 4 ? " past" : "",
			       (unsigned long long)st->raw_regs[best].n);
	}
	for (unsigned int i = 0; i < n; ++i)
		rest += st->raw_regs[i].n && !used[i] ? st->raw_regs[i].n : 0;
	if (at >= 0 && (size_t)at < size && at && rest)
		at += snprintf(out + at, size - (size_t)at,
			       " (the others x%llu)", (unsigned long long)rest);
	if (!at && size)
		at = snprintf(out, size, "none");
	return at;
}

/*
 * Two register files compared over the registers a draw's state uses. Fields
 * libogc writes whole but the draw does not read (stages past the count,
 * matrix indices past the coordinate count, unused attributes) are left out.
 * The first difference is named and counts kept in st. 0: the same.
 */
static int zone4_raw_compare(const WlGxRegs *a, const WlGxRegs *b, char *first,
			     size_t nfirst, struct GxZone4Stats *st)
{
	uint64_t *cls = st->raw_diff_class;
	int diff = 0;
	const unsigned int ntev =
		wl_gx_regs_bp_known(a, 0) && wl_gx_regs_bp_known(b, 0) &&
				!((a->bp[0] ^ b->bp[0]) & 0x3C00u) ?
			((b->bp[0] >> 10) & 15u) + 1u :
			16u;
	/*
	 * (the coordinate count both hold: XF 0x103F's, else genMode's; the
	 * descriptor both hold)
	 */
	const unsigned int ncoord =
		wl_gx_regs_xf_known(a, 0x103F) &&
				wl_gx_regs_xf_known(b, 0x103F) &&
				a->xf[0x103F] == b->xf[0x103F] ?
			(b->xf[0x103F] & 15u) :
		wl_gx_regs_bp_known(a, 0) && wl_gx_regs_bp_known(b, 0) &&
				!((a->bp[0] ^ b->bp[0]) & 15u) ?
			(b->bp[0] & 15u) :
			8u;
	const int vcd =
		wl_gx_regs_cp_known(a, 0x50) && wl_gx_regs_cp_known(b, 0x50) &&
		a->cp[0x50] == b->cp[0x50] && wl_gx_regs_cp_known(a, 0x60) &&
		wl_gx_regs_cp_known(b, 0x60) && a->cp[0x60] == b->cp[0x60];
	for (unsigned int r = 0; r < 256; ++r) {
		const unsigned int c = wl_gx_raw_bp_class(r, 0, 0);

		if (c == WL_GX_RAW_REFUSED || c == WL_GX_RAW_PASS_CLASS ||
		    r == 0xFE)
			continue;
		if (wl_gx_regs_bp_known(a, r) && wl_gx_regs_bp_known(b, r) &&
		    a->bp[r] != b->bp[r]) {
			if (!((a->bp[r] ^ b->bp[r]) &
			      ~zone4_raw_past_mask(r, ntev))) {
				st->raw_past++;
				zone4_raw_reg_count(st, 4u << 16 | r);
				continue;
			}
			if (!diff++ && nfirst)
				snprintf(
					first, nfirst,
					"BP %02x: the run left %06x, begin %06x",
					r, a->bp[r], b->bp[r]);
			cls[0]++;
			zone4_raw_reg_count(st, 1u << 16 | r);
		}
	}
	for (unsigned int r = 0; r < 256; ++r)
		if (wl_gx_regs_cp_known(a, r) && wl_gx_regs_cp_known(b, r) &&
		    a->cp[r] != b->cp[r]) {
			const uint32_t unread =
				r == 0x30 || r == 0x40 ?
					zone4_raw_mtx_unread(r == 0x40,
							     ncoord) :
				vcd && r >= 0x70 && r <= 0x97 &&
						(r & 15u) < 8u ?
					zone4_raw_vat_unread((r >> 4) - 7u,
							     b->cp[0x50],
							     b->cp[0x60]) :
					0u;
			if (!((a->cp[r] ^ b->cp[r]) & ~unread)) {
				st->raw_past++;
				zone4_raw_reg_count(st, 5u << 16 | r);
				continue;
			}
			if (!diff++ && nfirst)
				snprintf(
					first, nfirst,
					"CP %02x: the run left %08x, begin %08x",
					r, a->cp[r], b->cp[r]);
			cls[1]++;
			zone4_raw_reg_count(st, 2u << 16 | r);
		}
	for (unsigned int w = 0; w < WL_GX_XF_WORDS; ++w) {
		const int c = wl_gx_raw_xf_class(w, 1);

		if (c != WL_GX_RAW_KEPT && c != WL_GX_RAW_DRAW)
			continue;
		if (wl_gx_regs_xf_known(a, w) && wl_gx_regs_xf_known(b, w) &&
		    a->xf[w] != b->xf[w]) {
			const uint32_t unread =
				w == 0x1018 || w == 0x1019 ?
					zone4_raw_mtx_unread(w == 0x1019,
							     ncoord) :
					0u;
			if (!((a->xf[w] ^ b->xf[w]) & ~unread)) {
				st->raw_past++;
				zone4_raw_reg_count(st, 6u << 16 | w);
				continue;
			}
			if (!diff++ && nfirst)
				snprintf(
					first, nfirst,
					"XF %04x: the run left %08x, begin %08x",
					w, a->xf[w], b->xf[w]);
			cls[2]++;
			zone4_raw_reg_count(st, 3u << 16 | w);
		}
	}
	return diff;
}

/*
 * the dry check of a hit (the old path's state set already, its world too): the
 * record run, its sends and the FIFO's accounts kept, the draw ended undrawn;
 * begin's own then (its beliefs forgotten, its log kept) whose FIFO bytes of
 * every kind but the vertices' must be none and whose sends, values and log
 * must be the run's, to the bit; the list called under begin's draw. 1 drawn
 * (begin's), 0 the old path (nothing begun)
 */
static int zone4_dry(struct Zone4 *z, WlD3d8Device *dev,
		     const struct GfxNative *x, struct Z4Entry *e,
		     const float world[16], uint64_t lskey,
		     const WlD3d8Z4Per *per, uint32_t prim, uint32_t n,
		     uint32_t gx_frame, struct GxZoneStats *st)
{
	WlD3d8External ext;
	unsigned int why = 0;
	uint64_t f0[WL_GX_FIFO_KINDS], f1[WL_GX_FIFO_KINDS];
	static WlGxRegs raw_run_regs;
	int raw_have = 0;

	zone_external(x, &ext);
	if (*x->list && wl_d3d8_z4_rec_ilit(e->rec) && z->pkt_regs &&
	    z->pkt_st) {
		if (!wl_d3d8_external_begin(dev, &ext, &why)) {
			/*
			 * (begin refused the draw the runtime took, the
			 * processor's: a difference, as zone4_dry's "begin
			 * refused")
			 */
			z->pkt_st->raw_compared++;
			z->pkt_st->raw_different++;
			if (!z->pkt_st->raw_first[0])
				snprintf(
					z->pkt_st->raw_first,
					sizeof(z->pkt_st->raw_first),
					"begin refused a draw the runtime took (an instance's set: %s)",
					wl_d3d8_ext_why_name(why));
			z->pkt_regs = NULL;
			return zone_refused(why, st) ? 1 : 0;
		}
		const int drawn =
			zone_device_lists(dev, x, prim, n, gx_frame, st, &ext) ?
				1 :
				0;
		const WlGxRegs *g2 = wl_gx_direct_raw_regs();
		struct GxZone4Stats *ps = z->pkt_st;

		ps->raw_compared++;
		if (!g2)
			ps->raw_unread++;
		else if (zone4_raw_compare(
				 z->pkt_regs, g2,
				 ps->raw_first[0] ? NULL : ps->raw_first,
				 ps->raw_first[0] ? 0 : sizeof(ps->raw_first),
				 ps))
			ps->raw_different++;
		z->pkt_regs = NULL;
		return drawn;
	}
	if (!*x->list ||
	    !wl_d3d8_z4_run(dev, e->rec, &ext, world, lskey, per, &why)) {
		z->st.refused[why < WL_D3D8_Z4_WHY_COUNT ? why : 0]++;
		return 0;
	}
	z->st.runs++;
	/*
	 * a run that called a raw list: GX's registers as the run left them,
	 * read back once every command is in the ring, compared with begin's
	 * own draw of the same at its end. The shadows were forgotten by the
	 * list, so begin sends all it sets and the FIFO's accounts below are
	 * not the check; the registers are
	 */
	const int raw_run = wl_d3d8_z4raw_used();

	if (raw_run) {
		const WlGxRegs *g = wl_gx_direct_raw_regs();

		if (g)
			memcpy(&raw_run_regs, g, sizeof(raw_run_regs)),
				raw_have = 1;
		else
			z->st.raw_unread++;
	}
	wl_d3d8_external_end(dev); /* (nothing drawn: no draw counted) */
	wl_gx_shadow_fifo_counts(f0);
	wl_d3d8_z4_capture(dev, lskey);
	const char *what = NULL;
	int diff = 0;

	if (!wl_d3d8_external_begin(dev, &ext, &why)) {
		wl_d3d8_z4_abort();
		z->st.begin_refused++;
		z->st.different++;
		z->st.compared++;
		if (z->st.different == 1)
			snprintf(z->st.first, sizeof(z->st.first),
				 "begin refused a draw the run took (%s)",
				 wl_d3d8_ext_why_name(why));
		return zone_refused(why, st) ? 1 : 0;
	}
	unsigned int nocap = 0;
	WlD3d8Z4Rec *r2 = wl_d3d8_z4_take(&nocap);

	wl_gx_shadow_fifo_counts(f1);
	for (unsigned int k = 0; k < WL_GX_FIFO_KINDS; ++k)
		if (!raw_run && k != WL_GX_FIFO_VERTEX && f1[k] != f0[k]) {
			z->st.diff_fifo[k]++;
			if (!diff)
				what = k == WL_GX_FIFO_STATE ?
					       "begin sent state bytes" :
				       k == WL_GX_FIFO_TEV ?
					       "begin sent TEV bytes" :
				       k == WL_GX_FIFO_TEXTURE ?
					       "begin sent texture bytes" :
				       k == WL_GX_FIFO_TLUT ?
					       "begin sent TLUT bytes" :
				       k == WL_GX_FIFO_ARRAY ?
					       "begin sent array bytes" :
				       k == WL_GX_FIFO_MATRIX ?
					       "begin sent matrix bytes" :
					       "begin sent layout bytes";
			diff = 1;
		}
	if (!diff) {
		const char *f = wl_d3d8_z4_compare_sent();

		if (f) {
			what = f;
			diff = 1;
			z->st.diff_field++;
		}
	}
	if (!diff && r2 && !wl_d3d8_z4_same_ops(e->rec, r2))
		what = "key incomplete: begin's setters are not the record's",
		diff = 1, z->st.key_incomplete++;
	if (r2)
		wl_d3d8_z4_free(r2);
	if (diff) {
		if (!z->st.different && what)
			snprintf(
				z->st.first, sizeof(z->st.first),
				"%s (FIFO bytes after the run: state %llu tev %llu tex %llu matrix %llu layout %llu)",
				what,
				(unsigned long long)(f1[WL_GX_FIFO_STATE] -
						     f0[WL_GX_FIFO_STATE]),
				(unsigned long long)(f1[WL_GX_FIFO_TEV] -
						     f0[WL_GX_FIFO_TEV]),
				(unsigned long long)(f1[WL_GX_FIFO_TEXTURE] -
						     f0[WL_GX_FIFO_TEXTURE]),
				(unsigned long long)(f1[WL_GX_FIFO_MATRIX] -
						     f0[WL_GX_FIFO_MATRIX]),
				(unsigned long long)(f1[WL_GX_FIFO_LAYOUT] -
						     f0[WL_GX_FIFO_LAYOUT]));
		z->st.different++;
	}
	z->st.compared++;
	const int drawn =
		zone_device_lists(dev, x, prim, n, gx_frame, st, &ext) ? 1 : 0;
	if (z->pkt_regs && z->pkt_st) {
		const WlGxRegs *g2 = wl_gx_direct_raw_regs();
		struct GxZone4Stats *ps = z->pkt_st;

		ps->raw_compared++;
		if (!g2)
			ps->raw_unread++;
		else if (zone4_raw_compare(
				 z->pkt_regs, g2,
				 ps->raw_first[0] ? NULL : ps->raw_first,
				 ps->raw_first[0] ? 0 : sizeof(ps->raw_first),
				 ps))
			ps->raw_different++;
		z->pkt_regs = NULL;
	}
	if (raw_have) {
		const WlGxRegs *g2 = wl_gx_direct_raw_regs();

		z->st.raw_compared++;
		if (!g2)
			z->st.raw_unread++;
		else if (zone4_raw_compare(
				 &raw_run_regs, g2,
				 z->st.raw_first[0] ? NULL : z->st.raw_first,
				 z->st.raw_first[0] ? 0 :
						      sizeof(z->st.raw_first),
				 &z->st))
			z->st.raw_different++;
	}
	return drawn;
}

/*
 * the world and the projection the device is given where they changed
 * (gfx_gx.c's L keeps what it holds), for a hit's run: the world itself the
 * run's to give (L's copy updated to it once the run took it) unless set_world:
 * the dry check's, the world set whatever the run does
 */
static int zone4_world_prep(WlD3d8Device *dev, const float wv[16],
			    const float proj[16], int *valid, float lwv[16],
			    float lproj[16], int set_world)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	if (!*valid || memcmp(lproj, proj, 64)) {
		wl_d3d8_set_transform(dev, 6, wv);
		wl_d3d8_set_transform(dev, 0, ident);
		wl_d3d8_set_transform(dev, 1, proj);
		memcpy(lwv, wv, 64);
		memcpy(lproj, proj, 64);
	}
	if (set_world && memcmp(lwv, wv, 64))
		/*
		 * (the dry check: the old path's world, whether the run takes
		 * it or not)
		 */
		wl_d3d8_set_transform(dev, 6, wv), memcpy(lwv, wv, 64);
	*valid = 1;
	return 1;
}

/*
 * the [gxzone4] clock: every zone draw timed from gfx_gx.c's zone_draw to its
 * return, by the lever's state at it ([0] paused, [1] on), so that an A/B's
 * windows of either state read alike (the frame's noise is as large as the
 * effect)
 */
struct GxZone4Clock {
	uint64_t ns[2], draws[2], runs[2], frames[2];
};

static inline void zone4_clock_frame(struct GxZone4Clock *c, int on)
{
	c->frames[on != 0]++;
}

static inline int zone4_clock_text(char *out, size_t size,
				   const struct GxZone4Clock *now,
				   const struct GxZone4Clock *then, int timed)
{
	int at = 0;

	if (size)
		out[0] = 0;
	for (int k = 1; k >= 0; --k) {
		const uint64_t f = now->frames[k] - then->frames[k],
			       d = now->draws[k] - then->draws[k];
		const uint64_t ns = now->ns[k] - then->ns[k],
			       r = now->runs[k] - then->runs[k];
		if (!f || at < 0 || (size_t)at >= size)
			continue;
		at += snprintf(
			out + at, size - (size_t)at,
			timed ? "%s%s: %llu frames, zone draws %.1f a frame (runs %.1f), zone_draw %.2f ms a frame, %.1f us a draw" :
				"%s%s: %llu frames, zone draws %.1f a frame (runs %.1f), untimed",
			at ? "; " : "", k ? "on" : "paused",
			(unsigned long long)f, (double)d / (double)f,
			(double)r / (double)f, (double)ns / (double)f / 1e6,
			d ? (double)ns / (double)d / 1e3 : 0.0);
	}
	if (!at && size)
		at = snprintf(out, size, "no frames");
	return at;
}

/*
 * --- the key's values (gfx_gx.c's zone4_key, which has the rest of the key,
 * and the test's) -------------------------------
 */
/*
 * g_z4_key: the lever z4key (the values the draw's state does not read left
 * out); g_z4_fogkey: FFXI_GX_ZONE4_FOGKEY: the fog's values, fog colour and
 * texture factor in the key as before, for an A/B.
 */
static int g_z4_key = -1, g_z4_fogkey = -1;
static inline uint8_t z4_sat8(float v)
{
	return v <= 0 ? 0 : v >= 1 ? 255 : (uint8_t)(v * 255.0f + 0.5f);
}
static inline uint32_t z4_argb(const float c[4])
{
	return (uint32_t)z4_sat8(c[3]) << 24 | (uint32_t)z4_sat8(c[0]) << 16 |
	       (uint32_t)z4_sat8(c[1]) << 8 | z4_sat8(c[2]);
}
/*
 * whether the draw's fog values, fog colour and texture factor go with the run
 * and not in the key (they do not when a shader's program may read them in ways
 * the record does not follow, or FFXI_GX_ZONE4_FOGKEY=1)
 */
static int zone4_per_draw(const GfxDraw *d)
{
	return g_z4_fogkey <= 0 && d->fs.prog == 0 && d->vs.prog == 0;
}

/*
 * the draw's own values the record does not keep (what set_raster and
 * set_stages give the device's render states)
 */
static void zone4_per_of(const GfxDraw *d, WlD3d8Z4Per *per)
{
	per->fog_start = d->u.params[2], per->fog_end = d->u.params[3],
	per->fog_density = d->u.params2[0];
	per->fog_color = z4_argb(d->u.fogcolor);
	per->tfactor = z4_argb(d->u.tfactor);
}

/*
 * what the draw's state set reads (the lever z4key leaves out what it does
 * not): the fog values when no fog is on (set_raster's mode), the alpha
 * reference when no alpha test is on and no pixel shader, the texture factor
 * when no stage's argument or operation reads it and no pixel shader
 */
static void zone4_reads(const GfxDraw *d, int *fog, int *aref, int *tf)
{
	const GfxFsKey *k = &d->fs;
	/* (a vertex shader may read any constant: all kept) */
	const int vprog = d->vs.prog != 0;
	const uint8_t mode = d->vs.rhw		  ? 0 :
			     k->fog && k->fog < 4 ? k->fog :
						    d->vs.fog_vertex;
	*fog = mode != 0 || k->prog != 0 || vprog;
	*aref = (k->alpha_func != 0 && k->alpha_func != 8) || k->prog != 0 ||
		vprog;
	int t = k->prog != 0 || vprog;

	for (int i = 0; i < k->nstages && i < 8 && !t; ++i) {
		const GfxStage *s = &k->st[i];

		t = (s->ca1 & 0xF) == 3 || (s->ca2 & 0xF) == 3 ||
		    (s->ca0 & 0xF) == 3 || (s->aa1 & 0xF) == 3 ||
		    (s->aa2 & 0xF) == 3 || (s->aa0 & 0xF) == 3 ||
		    s->cop == 14 || s->aop == 14;
	}
	*tf = t;
}

/*
 * the key's values the state set reads and the record does not follow by
 * itself: the alpha reference, the fog's start, end and density, the texture
 * factor and the fog colour, each where the draw reads it (the lever z4key's
 * rules) and, but for FOGKEY or a shader's program, the fog's and the texture
 * factor's not at all: the draw sends them with the run
 */
static void zone4_key_values(struct Z4Hash *h, const GfxDraw *d)
{
	int rfog = 1, raref = 1, rtf = 1;

	if (g_z4_key > 0)
		zone4_reads(d, &rfog, &raref, &rtf);
	if (zone4_per_draw(d))
		rfog = rtf = 0; /* (sent with the run) */
	if (raref)
		z4h_put(h, &d->u.params[1], 4); /* (alpha ref) */
	if (rfog)
		/* (fog start, fog end, density) */
		z4h_put(h, &d->u.params[2], 8), z4h_put(h, d->u.params2, 4);
	if (rtf)
		z4h_put(h, d->u.tfactor, 16);
	if (rfog)
		z4h_put(h, d->u.fogcolor, 16);
}
