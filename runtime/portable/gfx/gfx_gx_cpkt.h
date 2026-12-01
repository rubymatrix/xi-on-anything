/*
 * The characters' packet runtime, the back end's half. A stage B group whose
 * way names a record is drawn by xiwl's wl_d3d8_cpkt_draw inside a zone-style
 * segment: lists only where GX holds another record's, then the instance's
 * matrices, light set, fog and texture factor where they moved. Records are
 * Z4 records in a second store with its own cap and LRU, so zone and character
 * churn do not evict each other. A miss captures a record on the whole path
 * (cpkt_arm_next, cpkt_begin, cpkt_first, cpkt_key). Included by gfx_gx.c and
 * by its host test.
 */
#pragma once
#include <stdint.h>
#include <string.h>

#include "gfx_gx_zone4.h"
#include "hitclock_probe.h"

struct GxCpktStats {
	/*
	 * the runs: asked, drawn, refused (the device's why), and the back
	 * end's own refusals
	 */
	uint64_t asked, drawn, refused, why[WL_D3D8_PKT_WHY_COUNT];
	uint64_t no_list, wv_zero, not_armed;
	/*
	 * captures: armed, refused before begin (the build budget, the MEM2
	 * floor), made, not made by the device's why, a record without lists
	 * (the raw list refused), the same key's record found (shared), kept
	 * new, evicted for room, refused for the cap
	 */
	uint64_t armed, over_build, over_floor, made,
		nocap[WL_D3D8_Z4_NOCAP_COUNT], nolists, shared, kept, evicted,
		over_cap, replaced;
	/* (a refused record kept: its refusal the device's state's) */
	uint64_t kept_refused;
	/*
	 * (a capture armed whose whole path never reached cpkt_begin: op by op
	 * for a point light, the fallback)
	 */
	uint64_t unbegun;
	/*
	 * a capture armed whose key's record the store holds: bound to it with
	 * nothing captured (pre_shared); the light set not known at begin:
	 * nothing captured, the record of the key the whole path's set takes
	 * bound after it (post_shared) or none (deferred: armed again once the
	 * set is known); a bound record's half not the one the whole path's set
	 * took (pre_half_diff: unbound); refused before anything was compiled
	 * for the cap (over_cap_pre); records not drawn lately given back for a
	 * capture under MEM2's floor (recycled) and at a frame's start for
	 * their age (aged); the group's key made (keys_made) or not needed
	 * (keys_skipped)
	 */
	uint64_t pre_shared, post_shared, deferred, pre_half_diff, over_cap_pre,
		recycled, aged, keys_made, keys_skipped;
	/*
	 * a run's clock by part (the back end's, timed with the [cpkt] line):
	 * before the device's draw (the view, the arrays' write-back, the
	 * palette's list), the palette's blocks asked (composed or found), the
	 * device's draw but the blocks; runs timed, blocks asked
	 */
	uint64_t run_prep_ns, run_blocks_ns, run_dev_ns, run_timed,
		blocks_asked;
	/*
	 * the palette groups: runs asked and drawn, captures made; a capture
	 * given up where the palette left the group to the old way (cpkt_fell);
	 * the dry check's matrices (the run's blocks' against the whole path's
	 * begin's) compared, different
	 */
	uint64_t pal_asked, pal_drawn, pal_made, pal_fell, dry_pal,
		dry_pal_compared, dry_pal_different;
	/*
	 * the bind's conflict (a way's live record of another key under the
	 * same tag: "tag incomplete"), its first
	 */
	uint64_t incomplete, taken;
	char first[200];
	/*
	 * the dry check: draws, register files compared, different (and the
	 * first register), unread; the second half's arrays
	 */
	uint64_t dry, dry_compared, dry_different, dry_unread,
		dry_half_compared, dry_half_different, dry_tag;
	char dry_first[200];
	struct GxZone4Stats
		dry_regs; /* (zone4_raw_compare's counts by register) */
};

struct GxCpkt {
	int armed;
	struct Zone4 store; /* the characters' records */
	struct ZpTab *tab; /* their handles (the heap's) */
	uint32_t sets; /* the light sets' slots (FFXI_GX_CPKT_SETS) */
	/* the whole path's next group, as the front armed it */
	int pend, pend_cap, pend_cmp, began;
	uint64_t pend_lkey;
	/*
	 * the record the way named under the tag (the bind's conflict test, the
	 * dry check's tag test)
	 */
	const struct Z4Entry *pend_old;
	int cap_live;
	uint64_t cap_key; /* the whole path's key of the group (cpkt_key) */
	uint32_t took_slot, took_gen;
	/*
	 * 0 none taken; else what refused the capture (1 + a nocap reason, 32
	 * no lists, 33 the cap, 34 no handle)
	 */
	unsigned int took_why;
	/*
	 * the dry check (the heap's, made at the first dry draw): the runtime's
	 * register files, then the whole path's compared
	 */
	struct CpktDry {
		/*
		 * (r2: a palette record's whole-path file with the matrix
		 * palette's words of the run's: cpkt_dry_whole)
		 */
		WlGxRegs r1, r1b, r2;
	} *dry;
	int dry_want, dry_have, dry_have_b, dry_pal;
	/*
	 * (the last run's refusal: one of the device's state, not the record's,
	 * arms no capture)
	 */
	unsigned int last_why;
	/*
	 * age: frames a record may go undrawn before a frame's start gives it
	 * back (0 never); pre: the capture's group bound at begin to the record
	 * of its key (pre_half the half that key took); defer: the light set
	 * unknown at begin, the record looked for after the whole path
	 */
	uint32_t age;
	int pre, pre_half, defer;
	void *(*alloc)(
		size_t bytes); /* (the tables' allocator: cpkt_init_a's) */
	struct GxCpktStats st;
};
enum {
	CPKT_AGE = 256,
	/*
	 * (frames undrawn before a record is given back for a capture under
	 * MEM2's floor)
	 */
	CPKT_STALE = 32,
	/*
	 * (a record's bytes before the store holds any: its struct Z4Entry and
	 * its raw record)
	 */
	CPKT_EST = 1024
};

/*
 * the record's key: the group's, with the half its light set took (another half
 * is another TEV program)
 */
static inline uint64_t cpkt_key_half(uint64_t key, int half)
{
	return half ? key ^ 0x9E3779B97F4A7C15ull : key;
}

/*
 * alloc: the tables' (zeroed, never given back; NULL the heap's calloc: the
 * console's takes MEM1's idle arena first, gfx_gx.c cpkt_mem)
 */
static void cpkt_init_a(struct GxCpkt *c, uint32_t cap_bytes, uint32_t build,
			uint32_t sets, void *(*alloc)(size_t bytes))
{
	memset(c, 0, sizeof(*c));
	zone4_init(&c->store, cap_bytes, build);
	c->tab = (struct ZpTab *)(alloc ? alloc(sizeof(*c->tab)) : NULL);
	if (!c->tab)
		c->tab = (struct ZpTab *)calloc(1, sizeof(*c->tab));
	c->store.zp = c->tab;
	c->sets = sets;
	c->age = CPKT_AGE;
	c->alloc = alloc;
	wl_d3d8_cpkt_mem(alloc);
	wl_d3d8_cpkt_arm(true, sets);
	c->armed = c->tab != NULL;
}
/*
 * every record given up (a switch moved, the lever's flush rule): their handles
 * stale, the device's programs and sets with them
 */
static void cpkt_flush(struct GxCpkt *c)
{
	if (c->store.count)
		c->store.st.flushed++;
	while (c->store.lru_head)
		zone4_drop(&c->store, c->store.lru_head);
	wl_d3d8_cpkt_reset();
}

/*
 * at each present: the frame's build budget again; the programs' table made new
 * when no record is kept or it is nearly full; records not drawn for `age`
 * frames given back, a few a frame from the least recently drawn (a zone's or a
 * scene's left behind)
 */
static void cpkt_frame(struct GxCpkt *c)
{
	struct Zone4 *z = &c->store;

	z->frame++;
	z->built = 0;
	const unsigned int np = wl_d3d8_cpkt_programs();

	if ((z->count == 0 && np) || np + 4u >= wl_d3d8_cpkt_programs_cap()) {
		cpkt_flush(c);
		return;
	}
	for (unsigned int k = 0; k < 8u && c->age && z->lru_tail &&
				 z->frame - z->lru_tail->frame > c->age;
	     ++k)
		zone4_drop(z, z->lru_tail), c->st.aged++;
}

/*
 * a record given up for room: the record the way named under the tag (pend_old)
 * forgotten with it, so that nothing reads it after (the tag's test, the
 * replacement at the put)
 */
static void cpkt_drop(struct GxCpkt *c, struct Z4Entry *e)
{
	if (e == c->pend_old)
		c->pend_old = NULL;
	zone4_drop(&c->store, e);
}
/* a record's likely bytes (the store's mean; CPKT_EST before it holds any) */
static inline uint32_t cpkt_est(const struct Zone4 *z)
{
	return z->count ? z->bytes / z->count : (uint32_t)CPKT_EST;
}
/*
 * room under the cap for a capture of about est bytes, made before anything is
 * compiled: the least recently drawn given up, none drawn this frame
 * (cpkt_put's own rule, run first); 1 there is room
 */
static int cpkt_room(struct GxCpkt *c, uint32_t est)
{
	struct Zone4 *z = &c->store;

	while (z->bytes + est > z->cap && z->lru_tail &&
	       z->lru_tail->frame != z->frame)
		cpkt_drop(c, z->lru_tail), z->st.evicted++, c->st.evicted++;
	return z->bytes + est <= z->cap;
}
/*
 * MEM2 under the floor: records not drawn for CPKT_STALE frames given back (the
 * heap's free list holds their bytes, the arena not grown by a capture that
 * takes them), up to twice est (the record and the capture's own buffers); 1
 * when a record's worth was given back
 */
static int cpkt_recycle(struct GxCpkt *c, uint32_t est)
{
	struct Zone4 *z = &c->store;
	uint32_t freed = 0;

	while (freed < 2u * est && z->lru_tail &&
	       z->frame - z->lru_tail->frame >= (uint32_t)CPKT_STALE)
		freed += z->lru_tail->bytes, cpkt_drop(c, z->lru_tail),
			c->st.recycled++;
	return freed >= est;
}
/*
 * the record of key under half bound to the whole path's group with nothing
 * captured (the store holds it, not the record the way named, which a capture
 * replaces): its handle taken, it made the most recent (not counted as a draw);
 * 1 bound
 */
static int cpkt_share(struct GxCpkt *c, uint64_t key, int half)
{
	struct Zone4 *z = &c->store;
	struct Z4Entry *e = zone4_find(z, cpkt_key_half(key, half));

	if (!e || e == c->pend_old || !e->has_head)
		return 0;
	const uint32_t slot = zp_ref(c->tab, &e->zslot, e);

	if (!slot)
		return 0;
	if (e->frame != z->frame) {
		if (z->lru_head != e) {
			zone4_unlink(z, e);
			zone4_front(z, e);
		}
		e->frame = z->frame;
	}
	c->took_slot = slot;
	c->took_gen = zp_handle(c->tab, slot).gen;
	c->st.taken++;
	return 1;
}
/*
 * whether the whole path's group needs its key (cpkt_key): a capture armed, or
 * a way's record to test it against; else the group's begin notes the light set
 * alone and the key is not made
 */
static inline int cpkt_need_key(const struct GxCpkt *c)
{
	return c->pend && (c->pend_cap || c->pend_old);
}

/*
 * the front's arm for the whole path's next group: a capture (cap), its light
 * set kept under lkey (or, cmp, compared: the dry check), old the record the
 * way named under the tag (NULL none)
 */
static void cpkt_arm_next(struct GxCpkt *c, uint64_t lkey, int cap, int cmp,
			  const struct Z4Entry *old)
{
	/*
	 * (a record refused for the device's own state, not for its own: the
	 * frame not open yet, a flush owed, the target's copy, a list's call:
	 * no capture, the record stays)
	 */
	if (old && (c->last_why == WL_D3D8_PKT_STATE ||
		    c->last_why == WL_D3D8_PKT_TARGET ||
		    c->last_why == WL_D3D8_PKT_CALL))
		cap = 0, c->st.kept_refused++;
	c->last_why = 0;
	c->pend = 1, c->pend_cap = cap, c->pend_cmp = cmp, c->pend_lkey = lkey,
	c->pend_old = old, c->began = 0;
	c->took_slot = c->took_gen = 0;
	c->took_why = 0;
	c->pre = c->defer = 0;
}

/*
 * before the whole path's begin (gfx_gx.c's native_group_body): the capture
 * begun where armed and in the budget, else the light set kept or compared;
 * key: the group's (cpkt_key)
 */
static void cpkt_begin(struct GxCpkt *c, WlD3d8Device *dev, uint64_t key)
{
	if (!c->pend)
		return;
	c->cap_key = key;
	c->began = 1;
	c->st.keys_made += cpkt_need_key(c) != 0,
		c->st.keys_skipped += !cpkt_need_key(c);
	if (c->pend_cap) {
		struct Zone4 *z = &c->store;
		const int half =
			c->pend_lkey ? wl_d3d8_cpkt_set_half(c->pend_lkey) : 0;
		const uint32_t est = cpkt_est(z);

		if (half < 0)
			c->defer = 1;
		else if (cpkt_share(c, key, half)) {
			c->pre = 1;
			c->pre_half = half;
			c->st.pre_shared++;
		} else if (z->built >= z->build)
			c->st.over_build++,
				c->took_why = 1 + WL_D3D8_Z4_NOCAP_REFUSED;
		else if ((gxroom_low() ||
			  (z->room && z->room() < z->floor_bytes)) &&
			 !cpkt_recycle(c, est))
			c->st.over_floor++,
				c->took_why = 1 + WL_D3D8_Z4_NOCAP_MEMORY;
		else if (!cpkt_room(c, est)) {
			c->st.over_cap_pre++;
			c->took_why = 33;
		} else {
			c->st.armed++;
			c->cap_live = 1;
			wl_d3d8_cpkt_capture(dev, c->pend_lkey);
			if (z->raw)
				wl_d3d8_z4raw_begin();
			return;
		}
	}
	if (c->pend_lkey)
		wl_d3d8_cpkt_set_next(c->pend_lkey, c->pend_cmp ? 2u : 1u);
}

/*
 * the record of a key kept (another way's first sight of the same state:
 * shared), or the new one put in (the cap: the least recently drawn given up,
 * none drawn this frame); the record the refused way named, of the same key,
 * replaced by the new one (its textures' copies made again, as zone4_done
 * replaces: the ways that named it bind again, to the new one by its key)
 */
static struct Z4Entry *cpkt_put(struct GxCpkt *c, uint64_t key, WlD3d8Z4Rec *r)
{
	struct Zone4 *z = &c->store;
	struct Z4Entry *old = zone4_find(z, key);

	if (old && old == c->pend_old) {
		c->pend_old = NULL;
		zone4_drop(z, old);
		z->st.replaced++;
		c->st.replaced++;
		old = NULL;
	}
	if (old) {
		wl_d3d8_z4_free(r);
		c->st.shared++;
		zone4_touch(z, old);
		return old;
	}
	const uint32_t bytes =
		wl_d3d8_z4_rec_bytes(r) + (uint32_t)sizeof(struct Z4Entry);
	while (z->bytes + bytes > z->cap && z->lru_tail &&
	       z->lru_tail->frame != z->frame)
		cpkt_drop(c, z->lru_tail), z->st.evicted++, c->st.evicted++;
	struct Z4Entry *e = z->bytes + bytes > z->cap ?
				    NULL :
				    (struct Z4Entry *)calloc(1, sizeof(*e));
	if (!e) {
		c->st.over_cap++;
		wl_d3d8_z4_free(r);
		return NULL;
	}
	e->key = key, e->owner = NULL, e->rec = r, e->bytes = bytes,
	e->frame = z->frame;
	e->next = z->bucket[e->key % Z4_BUCKETS];
	z->bucket[e->key % Z4_BUCKETS] = e;
	zone4_front(z, e);
	z->bytes += bytes;
	z->count++;
	z->built++;
	z->st.captured++;
	c->st.kept++;
	return e;
}

/*
 * after the whole path's first half's list call (its span ends at it): the
 * record taken, its raw list made, kept; the way's slot
 */
static void cpkt_first(struct GxCpkt *c, const GfxDraw *d)
{
	if (!c->cap_live)
		return;
	c->cap_live = 0;
	unsigned int why = 0;
	WlD3d8Z4Rec *r = wl_d3d8_z4_take(&why);

	if (c->store.raw)
		wl_d3d8_z4raw_compile(r);
	if (!r) {
		c->st.nocap[why < WL_D3D8_Z4_NOCAP_COUNT ? why : 0]++;
		c->took_why = 1 + (why < WL_D3D8_Z4_NOCAP_COUNT ? why : 0);
		return;
	}
	if (!wl_d3d8_z4_has_lists(r)) {
		/*
		 * (its raw list refused, or none made: nothing the runtime can
		 * call; the console's raw lists only, the host's model else)
		 */
		wl_d3d8_z4_free(r);
		c->st.nolists++;
		c->took_why = 32;
		return;
	}
	c->st.made++;
	c->st.pal_made += wl_d3d8_z4_rec_palette(r) >= 0;
	struct Z4Entry *e = cpkt_put(
		c, cpkt_key_half(c->cap_key, wl_d3d8_z4_rec_half(r)), r);
	if (!e) {
		c->took_why = 33;
		return;
	}
	z4_head_of(&e->head, d);
	e->has_head = 1;
	const uint32_t slot = zp_ref(c->tab, &e->zslot, e);

	if (!slot) {
		c->took_why = 34;
		return;
	}
	c->took_slot = slot;
	c->took_gen = zp_handle(c->tab, slot).gen;
	c->st.taken++;
}

/*
 * the whole path's group over: a capture not taken given up, a set left pending
 * dropped; the tag's test (the way's live record of another key, the whole
 * path's key the one its state makes)
 */
static void cpkt_end(struct GxCpkt *c, int half)
{
	if (!c->pend)
		return;
	if (c->pend_cap && !c->began)
		c->st.unbegun++;
	if (c->cap_live) {
		c->cap_live = 0;
		wl_d3d8_z4_abort();
		unsigned int why = 0;
		WlD3d8Z4Rec *r = wl_d3d8_z4_take(&why);

		if (r)
			wl_d3d8_z4_free(r);
		if (c->store.raw)
			wl_d3d8_z4raw_compile(NULL);
		c->took_why = 1 + WL_D3D8_Z4_NOCAP_NOBEGIN;
		/*
		 * (begun, but the whole path reached no list call: drawn op by
		 * op, refused)
		 */
		c->st.nocap[WL_D3D8_Z4_NOCAP_NOBEGIN]++;
	}
	wl_d3d8_cpkt_set_next(0, 0);
	if (c->pre && c->pend_lkey &&
	    wl_d3d8_cpkt_set_half(c->pend_lkey) != c->pre_half) {
		c->took_slot = c->took_gen = 0,
		c->took_why = 1 + WL_D3D8_Z4_NOCAP_REFUSED;
		c->st.pre_half_diff++;
	} else if (c->defer) {
		const int h =
			c->pend_lkey ? wl_d3d8_cpkt_set_half(c->pend_lkey) : -1;
		if (h >= 0 && cpkt_share(c, c->cap_key, h))
			c->st.post_shared++;
		else
			c->took_why = 1 + WL_D3D8_Z4_NOCAP_REFUSED,
			c->st.deferred++;
	}
	c->pre = c->defer = 0;
	if (c->pend_old && half >= 0 &&
	    c->pend_old->key != cpkt_key_half(c->cap_key, half)) {
		if (c->pend_cmp)
			c->st.dry_tag++;
		else if (!c->st.incomplete++)
			snprintf(
				c->st.first, sizeof(c->st.first),
				"a way's record of key %016llx, the whole path's %016llx under the same tag",
				(unsigned long long)c->pend_old->key,
				(unsigned long long)cpkt_key_half(c->cap_key,
								  half));
	}
	c->pend = 0;
	c->pend_old = NULL;
}

/*
 * a palette group's whole path that the palette left to the old way
 * (gfx_gx_palskin.h: a point light, no declaration, the device's begin refused,
 * no list or block, a call refused): its capture given up, no record of it made
 * (the old way's draw that follows is not the palette's, whose record the way's
 * tag names), the light set's note dropped; the way's negative mark the front's
 * (D3D8_CPKT_TOOK_OWN: not armed again for 32 frames)
 */
static void cpkt_fell(struct GxCpkt *c)
{
	if (!c->pend)
		return;
	if (c->cap_live) {
		c->cap_live = 0;
		wl_d3d8_z4_abort();
		unsigned int why = 0;
		WlD3d8Z4Rec *r = wl_d3d8_z4_take(&why);

		if (r)
			wl_d3d8_z4_free(r);
		if (c->store.raw)
			wl_d3d8_z4raw_compile(NULL);
	}
	if (c->pend_cap) {
		c->took_why = 1 + WL_D3D8_Z4_NOCAP_NOBEGIN;
		c->st.pal_fell++;
	}
	/*
	 * (a record taken at the first half's call, or bound at begin, the
	 * second half left: not bound)
	 */
	c->took_slot = c->took_gen = 0;
	c->pre = c->defer = 0;
	wl_d3d8_cpkt_set_next(0, 0);
	c->pend = 0;
	c->pend_old = NULL;
}

/*
 * the way's record as the front reads it (its head: the packet's vertex,
 * fragment, blend and depth keys)
 */
static inline int cpkt_head(void *rec, GfxDraw *hd)
{
	const struct Z4Entry *e = (const struct Z4Entry *)rec;

	if (!e || !e->has_head)
		return 0;
	z4_head_to(hd, &e->head);
	return 1;
}

/* the slot's vertex list of the record's shape (native_group_list's chain) */
static inline const WlGxDirectList *cpkt_glist(const struct GfxNative *x,
					       uint64_t shape)
{
	for (struct NativeList *k = x->list ? (struct NativeList *)*x->list :
					      NULL;
	     k; k = k->alt)
		if (k->gl.shape == shape && k->gl.bytes)
			return &k->gl;
	return NULL;
}

/*
 * a runtime hit: 1 drawn; 0 not (the segment closed: the caller's whole path
 * draws it). dry: 1 or 2, a dry check's draw: its state and both halves' arrays
 * sent and read (the register files kept for the whole path's compare), the
 * segment closed, 0 returned
 */
static int cpkt_draw(struct GxCpkt *c, WlD3d8Device *dev,
		     const struct GfxNative *x, struct Z4Entry *e,
		     const WlD3d8CpktIn *in_, unsigned int dry,
		     unsigned int *why)
{
	c->st.asked++;
	const int pal = wl_d3d8_z4_rec_palette(e->rec);

	c->st.pal_asked += pal >= 0;
	/*
	 * (a palette record's list the caller's: the segment's palette list of
	 * the record's shape; else the slot's of its layout)
	 */
	const WlGxDirectList *g =
		pal >= 0 ? in_->list :
			   cpkt_glist(x, wl_d3d8_z4_rec_shape(e->rec));
	if (!g) {
		c->st.no_list++;
		*why = WL_D3D8_PKT_NOLIST;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	WlD3d8CpktIn in = *in_;

	in.list = g;
	if (dry)
		wl_d3d8_pkt_dry_next(dry == 1);
	HC_BEGIN(WL_HC_CDEV);
	const bool drawn = wl_d3d8_cpkt_draw(dev, e->rec, &in, why);

	HC_END(WL_HC_CDEV);
	if (!drawn) {
		c->last_why = *why;
		c->st.refused++,
			c->st.why[*why < WL_D3D8_PKT_WHY_COUNT ? *why : 0]++;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	zone4_touch(&c->store, e);
	if (dry) {
		c->st.dry++;
		c->st.dry_pal += pal >= 0;
		c->dry_pal = pal >= 0;
		const WlGxRegs *r = wl_gx_direct_raw_regs();

		if (!c->dry && c->alloc)
			c->dry = (struct CpktDry *)c->alloc(sizeof(*c->dry));
		if (!c->dry)
			c->dry = (struct CpktDry *)calloc(1, sizeof(*c->dry));
		c->dry_have = c->dry_have_b = 0;
		if (r && c->dry)
			memcpy(&c->dry->r1, r, sizeof(c->dry->r1)),
				c->dry_have = 1;
		if (in.halves == 2) {
			wl_d3d8_cpkt_dry_half(dev, &in);
			r = wl_gx_direct_raw_regs();
			if (r && c->dry)
				memcpy(&c->dry->r1b, r, sizeof(c->dry->r1b)),
					c->dry_have_b = 1;
		}
		c->dry_want = 1;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_DRY);
		return 0;
	}
	c->st.drawn++;
	c->st.pal_drawn += pal >= 0;
	return 1;
}

/*
 * a palette record's register file compared over all but the matrix palette's
 * words: GX's position matrices 0-9 (XF 0x000-0x077) and normal matrices 0-9
 * (XF 0x400-0x459), which the whole path's list call loads from the half's
 * block and the dry draw, calling no list, does not (the block's identity is CP
 * 0xAC's and 0xAD's, compared; its numbers the matrices it was composed for,
 * compared at the whole path's first call: cpkt_dry_pal)
 */
static void cpkt_pal_words(WlGxRegs *dst, const WlGxRegs *src)
{
	for (unsigned int w = 0; w < 0x45Au; w = w == 0x77u ? 0x400u : w + 1u) {
		const uint32_t bit = 1u << (w & 31u);

		dst->xf[w] = src->xf[w];
		dst->xf_known[w >> 5] = (dst->xf_known[w >> 5] & ~bit) |
					(src->xf_known[w >> 5] & bit);
	}
}
/*
 * before the whole path's first half's palette list call: the matrices its
 * begin loaded (the palette's blocks are composed for them) against the dry
 * draw's, bit for bit
 */
static void cpkt_dry_pal(struct GxCpkt *c, WlD3d8Device *dev)
{
	if (!c->dry_want || !c->dry_pal)
		return;
	float p1[3][4], n1[3][3], p2[3][4], n2[3][3];

	c->st.dry_pal_compared++;
	if (!wl_d3d8_cpkt_dry_matrices(p1, n1) ||
	    !wl_d3d8_external_matrices(dev, p2, n2) ||
	    memcmp(p1, p2, sizeof(p1)) || memcmp(n1, n2, sizeof(n1))) {
		if (!c->st.dry_pal_different++ && !c->st.dry_first[0])
			snprintf(
				c->st.dry_first, sizeof(c->st.dry_first),
				"a palette record's matrices: the run's blocks composed for another position or normal matrix than the whole path's begin loaded");
	}
}

/*
 * the whole path's register file after its first half's list call (h 0) and
 * after its second's re-point and call (h 1), compared with the dry hit's: the
 * first over every register a draw's state is (zone4_raw_compare), the second
 * over CP's array bases
 */
static void cpkt_dry_whole(struct GxCpkt *c, unsigned int h,
			   unsigned int halves)
{
	if (!c->dry_want)
		return;
	const WlGxRegs *r = wl_gx_direct_raw_regs();

	if (h == 0 && r && c->dry_pal && c->dry) {
		/*
		 * (a palette record's: the whole path's file with the matrix
		 * palette's words the run's, cpkt_pal_words)
		 */
		memcpy(&c->dry->r2, r, sizeof(c->dry->r2));
		cpkt_pal_words(&c->dry->r2, &c->dry->r1);
		r = &c->dry->r2;
	}
	if (h == 0) {
		c->st.dry_compared++;
		if (!r || !c->dry_have)
			c->st.dry_unread++;
		else if (zone4_raw_compare(
				 &c->dry->r1, r,
				 c->st.dry_first[0] ? NULL : c->st.dry_first,
				 c->st.dry_first[0] ? 0 :
						      sizeof(c->st.dry_first),
				 &c->st.dry_regs))
			c->st.dry_different++;
		if (halves < 2)
			c->dry_want = 0;
		return;
	}
	c->dry_want = 0;
	if (!r || !c->dry_have_b)
		return;
	c->st.dry_half_compared++;
	for (unsigned int k = 0xA0; k <= 0xAF; ++k)
		if (wl_gx_regs_cp_known(r, k) &&
		    wl_gx_regs_cp_known(&c->dry->r1b, k) &&
		    r->cp[k] != c->dry->r1b.cp[k]) {
			c->st.dry_half_different++;
			if (!c->st.dry_first[0])
				snprintf(
					c->st.dry_first,
					sizeof(c->st.dry_first),
					"CP %02x after the second half's re-point: the run %08x, the whole path %08x",
					k, c->dry->r1b.cp[k], r->cp[k]);
			break;
		}
}
/*
 * the whole path did not reach its list calls (a refusal, op by op): the dry
 * draw's register files not compared
 */
static inline void cpkt_dry_done(struct GxCpkt *c)
{
	if (c->dry_want) {
		c->dry_want = 0;
		c->st.dry_unread++;
	}
}

/*
 * the front's taken: the record the whole path's capture made or found (its
 * slot, 0 none), why none (d3d8.h D3D8_CPKT_TOOK_*)
 */
static uint32_t cpkt_taken(struct GxCpkt *c, uint32_t *gen, unsigned int *why)
{
	if (c->pend)
		/*
		 * (the whole path ended before its group's end: nothing of it
		 * drawn)
		 */
		cpkt_end(c, -1);
	const uint32_t slot = c->took_slot;
	*gen = c->took_gen;
	*why = slot || !c->took_why ? D3D8_CPKT_TOOK_NONE :
	       c->took_why == 1u + WL_D3D8_Z4_NOCAP_REFUSED ?
				      D3D8_CPKT_TOOK_LATER :
	       c->took_why == 1u + WL_D3D8_Z4_NOCAP_MEMORY ||
			       c->took_why == 33u || c->took_why == 34u ?
				      D3D8_CPKT_TOOK_ROOM :
				      D3D8_CPKT_TOOK_OWN;
	c->took_slot = c->took_gen = 0;
	c->took_why = 0;
	return slot;
}
