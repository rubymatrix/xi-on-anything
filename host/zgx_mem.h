/*
 * zonegx's run-time memory: the room rule its allocations obey and the plans by
 * model, apart from GX so that a host test drives them
 * (tests/wii/wii_gxworld_test.c).
 *
 * The room rule: zonegx allocates only while MEM2's unclaimed arena
 * (host/gxroom.h) stays at least its own floor after the allocation - gxroom's
 * floor (FFXI_GX_MEM_FLOOR_KB, 1024) and FFXI_GX_ZONEGX_ROOM_KB (256) above it
 * - so that zonegx is never the one that takes the arena under gxroom_low()'s
 *   floor, where the palette skin, gxzone's lists and zone4's records stop: it
 *   stops first. The floor off (0) is no rule. A refused allocation is a model
 *   or draw drawn the old way (the d3d8 path's body: exact by construction).
 *
 * The plans: a block a model (the caller's head and its submeshes), found
 * through ZGX_PLAN_BUCKETS buckets by the model's address (one plan a bucket,
 * another model's replacing it), held under a cap (FFXI_GX_ZONEGX_PLAN_KB, 80:
 * the crowd's frame needs at most ~68 KB), the least recently used given up for
 * a new one, and all of them at a zone-in (zgx_plans_clear: the old zone's
 * models are gone, and the new zone's plans then take the heap's blocks they
 * leave). Under the room rule a new plan takes the block of a plan not drawn
 * for ZGX_PLAN_IDLE frames (no allocation) or is refused; and once a frame
 * there (zgx_plans_give) the plans not drawn for that long are given back to
 * the heap - its free blocks, which the arena's count does not see, for the
 * heap's next allocations.
 */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gxroom.h"

enum {
	/* (frames: a plan not drawn for so long is given up first) */
	ZGX_PLAN_BUCKETS = 1024,
	ZGX_PLAN_IDLE = 256,
	ZGX_ROOM_KB = 256,
	ZGX_PLAN_KB = 80
};
#if defined(__GNUC__)
/* the plans' rare steps, kept out of the hot path's code */
#define ZGX_COLD __attribute__((noinline, cold, unused))
#else
#define ZGX_COLD
#endif

/*
 * the head every plan begins with (the caller's own fields after it, then its
 * submeshes)
 */
struct ZgxPlanHead {
	uint32_t model, groups, ngroups, nsub;
	uint32_t last; /* the frame it was last found or made in */
	uint32_t bytes; /* its block's */
};

/* why a plan or a value was not had */
enum {
	/* MEM2's room under zonegx's floor */
	/* the plans' cap, every plan drawn this frame */
	/* the heap had none */
	ZGXR_ROOM,
	ZGXR_CAP,
	ZGXR_HEAP,
	ZGXR_N
};

struct ZgxPlans {
	/* ZGX_PLAN_BUCKETS buckets (allocated with the first plan) */
	struct ZgxPlanHead **at;
	uint32_t head_bytes, sub_bytes, cap;
	uint32_t held, most, live, subs;
	uint64_t made, reused, replaced, evicted, recycled, given, given_bytes,
		cleared, cleared_bytes, refused[ZGXR_N];
};

static inline uint32_t zgx_env_u32(const char *k, uint32_t def)
{
	const char *e = getenv(k);

	return e && e[0] ? (uint32_t)atoi(e) : def;
}

/* zonegx's floor (KB): gxroom's and the margin above it; 0 no rule */
static inline uint32_t zgx_floor_kb(void)
{
	static int have;
	static uint32_t margin;

	if (!have)
		margin = zgx_env_u32("FFXI_GX_ZONEGX_ROOM_KB", ZGX_ROOM_KB),
		have = 1;
	const uint32_t f = gxroom_floor_kb();

	return f ? f + margin : 0;
}

/*
 * 1: `bytes` may be allocated (MEM2's unclaimed arena stays at least zonegx's
 *    floor after them)
 */
static inline int zgx_room_ok(uint32_t bytes)
{
	const uint32_t f = zgx_floor_kb();

	if (!f)
		return 1;
	const uint32_t u = gxroom_unclaimed_kb(), need = (bytes + 1023u) >> 10;

	return u >= f && u - f >= need;
}

/* 1: under zonegx's floor now */
static inline int zgx_room_low(void)
{
	return !zgx_room_ok(0);
}

static inline void zgx_plans_init(struct ZgxPlans *p, uint32_t head_bytes,
				  uint32_t sub_bytes)
{
	memset(p, 0, sizeof(*p));
	p->head_bytes = head_bytes;
	p->sub_bytes = sub_bytes;
	p->cap = zgx_env_u32("FFXI_GX_ZONEGX_PLAN_KB", ZGX_PLAN_KB) << 10;
}

static inline uint32_t zgx_plan_bucket(uint32_t model)
{
	return (model >> 4) * 2654435761u >> 22 & (ZGX_PLAN_BUCKETS - 1u);
}

/* the plan of the model under these groups (stamped this frame), or NULL */
static inline struct ZgxPlanHead *
zgx_plans_find(struct ZgxPlans *p, uint32_t model, uint32_t groups,
	       uint32_t ngroups, uint32_t frame)
{
	struct ZgxPlanHead *h = p->at ? p->at[zgx_plan_bucket(model)] : NULL;

	if (h && h->model == model && h->groups == groups &&
	    h->ngroups == ngroups) {
		h->last = frame;
		return h;
	}
	return NULL;
}

static inline void zgx_plans_unlink(struct ZgxPlans *p, uint32_t b)
{
	struct ZgxPlanHead *h = p->at[b];

	p->at[b] = NULL;
	p->held -= h->bytes;
	p->live--;
	p->subs -= h->nsub;
}

/*
 * the least recently drawn plan not drawn since `before` (and at least `bytes`
 * big where bytes), its bucket; ZGX_PLAN_BUCKETS none
 */
static ZGX_COLD uint32_t zgx_plans_oldest(const struct ZgxPlans *p,
					  uint32_t before, uint32_t bytes)
{
	uint32_t best = ZGX_PLAN_BUCKETS, best_last = 0;

	for (uint32_t b = 0; p->at && b < ZGX_PLAN_BUCKETS; ++b) {
		const struct ZgxPlanHead *h = p->at[b];

		if (h && (int32_t)(before - h->last) > 0 && h->bytes >= bytes &&
		    (best == ZGX_PLAN_BUCKETS ||
		     (int32_t)(best_last - h->last) > 0)) {
			best = b;
			best_last = h->last;
		}
	}
	return best;
}

/*
 * a new plan for the model (its head's fields set, the rest zeroed), replacing
 * its bucket's; NULL refused (*why)
 */
static ZGX_COLD struct ZgxPlanHead *
zgx_plans_make(struct ZgxPlans *p, uint32_t model, uint32_t groups,
	       uint32_t ngroups, uint32_t nsub, uint32_t frame, int *why)
{
	const uint32_t bytes =
		p->head_bytes + (nsub ? nsub : 1u) * p->sub_bytes;
	*why = ZGXR_N;
	if (!p->at) {
		const uint32_t tb = ZGX_PLAN_BUCKETS * (uint32_t)sizeof(*p->at);

		if (!zgx_room_ok(tb))
			return *why = ZGXR_ROOM, p->refused[ZGXR_ROOM]++,
			       (struct ZgxPlanHead *)NULL;
		p->at = (struct ZgxPlanHead **)calloc(ZGX_PLAN_BUCKETS,
						      sizeof(*p->at));
		if (!p->at)
			return *why = ZGXR_HEAP, p->refused[ZGXR_HEAP]++,
			       (struct ZgxPlanHead *)NULL;
		p->held += tb;
	}
	const uint32_t b = zgx_plan_bucket(model);
	struct ZgxPlanHead *h = p->at[b];

	if (h) {
		/*
		 * (another model's, or this one's under other groups: its block
		 * taken where it is big enough, else given up)
		 */
		zgx_plans_unlink(p, b);
		p->replaced++;
		if (h->bytes < bytes) {
			free(h);
			h = NULL;
		}
	}
	/*
	 * the cap: the least recently drawn given up (not those of this frame)
	 */
	while (p->held + (h ? h->bytes : bytes) > p->cap) {
		const uint32_t o = zgx_plans_oldest(p, frame, 0);

		if (o == ZGX_PLAN_BUCKETS) {
			free(h);
			return *why = ZGXR_CAP, p->refused[ZGXR_CAP]++,
			       (struct ZgxPlanHead *)NULL;
		}
		struct ZgxPlanHead *e = p->at[o];

		zgx_plans_unlink(p, o);
		p->evicted++;
		if (!h && e->bytes >= bytes)
			h = e; /* (its block reused) */
		else
			free(e);
	}
	if (!h && !zgx_room_ok(bytes)) {
		/*
		 * (under zonegx's floor: an idle plan's block of the size
		 * taken, no allocation; else refused)
		 */
		const uint32_t o =
			zgx_plans_oldest(p, frame - ZGX_PLAN_IDLE, bytes);
		if (o == ZGX_PLAN_BUCKETS)
			return *why = ZGXR_ROOM, p->refused[ZGXR_ROOM]++,
			       (struct ZgxPlanHead *)NULL;
		h = p->at[o];
		zgx_plans_unlink(p, o);
		p->recycled++;
	}
	uint32_t have = bytes;

	if (h) {
		have = h->bytes;
		p->reused++;
	} else {
		h = (struct ZgxPlanHead *)malloc(bytes);
		if (!h)
			return *why = ZGXR_HEAP, p->refused[ZGXR_HEAP]++,
			       (struct ZgxPlanHead *)NULL;
	}
	memset(h, 0, have);
	h->model = model, h->groups = groups, h->ngroups = ngroups,
	h->nsub = nsub, h->last = frame, h->bytes = have;
	p->at[b] = h;
	p->held += have;
	p->live++;
	p->subs += nsub;
	p->made++;
	if (p->held > p->most)
		p->most = p->held;
	return h;
}

/* the plan given up (its bucket emptied, its block freed) */
static inline void zgx_plans_drop(struct ZgxPlans *p, struct ZgxPlanHead *h)
{
	const uint32_t b = zgx_plan_bucket(h->model);

	if (p->at && p->at[b] == h) {
		zgx_plans_unlink(p, b);
		free(h);
	}
}

/*
 * under zonegx's floor, the plans not drawn for ZGX_PLAN_IDLE frames given back
 * to the heap (once a frame; the count)
 */
static ZGX_COLD uint32_t zgx_plans_give(struct ZgxPlans *p, uint32_t frame)
{
	uint32_t n = 0;

	for (uint32_t b = 0; p->at && b < ZGX_PLAN_BUCKETS; ++b) {
		struct ZgxPlanHead *h = p->at[b];

		if (h && (int32_t)(frame - ZGX_PLAN_IDLE - h->last) > 0) {
			p->given_bytes += h->bytes;
			zgx_plans_unlink(p, b);
			free(h);
			++n;
		}
	}
	p->given += n;
	return n;
}

/*
 * every plan given back (a zone-in: the old zone's models gone); the table
 * kept; the count
 */
static ZGX_COLD uint32_t zgx_plans_clear(struct ZgxPlans *p)
{
	uint32_t n = 0;

	for (uint32_t b = 0; p->at && b < ZGX_PLAN_BUCKETS; ++b) {
		struct ZgxPlanHead *h = p->at[b];

		if (h) {
			p->cleared_bytes += h->bytes;
			zgx_plans_unlink(p, b);
			free(h);
			++n;
		}
	}
	p->cleared += n;
	return n;
}
