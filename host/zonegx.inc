/*
 * The zone natively into GX, end to end (zonegx, as the PS2's DrawBGModel did).
 * Included by host/gxworld.c (its statics: body's helpers, the map's offsets,
 * the counters).
 * FFXI_GX_ZONEGX=1 or 2: decided once a frame, at the zone's first pick. On,
 * every instance body() would draw is drawn here, by one path that owns GX
 * through runtime/portable/gx_native.c:
 *  - the segment: opened once at the zone's start (d3d8_zgx_open: the gates,
 *    the target, the flushes, the menus' and probes' notes, the runtime's
 *    segment and the interface's period closed, the pass interned, the view),
 *    closed at the first entry of d3d8.c's from elsewhere (the thunks'
 *    pre-hook, the state's touch: the zone's end) or here; nothing of the
 *    packet runtime inside;
 *  - a plan per model kept across frames (its submeshes' guest words, compared
 *    at each draw: made again where they moved);
 *  - per instance: body's guest writes in its order and under its compares, the
 *    environment's and the lamps' State stores as body makes them (rare), the
 *    world and the per-submesh states owed to State (settled once,
 *    d3d8_zgx_owe), its world-view and class;
 *  - per submesh: zonecull's box, the light set by its key (made where its
 *    lights or the entry's colour range moved), the recipe by its key (the
 *    pass, the material's words, the texture's kind, the set's half), the
 *    texture bound where the map holds another, the lights, matrices and fog
 *    where they moved, and one CALL of the gxzone entry's list of the recipe's
 *    layout;
 *  - a recipe or light set not kept is made cold: State settled to the draw's
 *    values, the draw built, the back end's and the device's derivation of
 *    begin's state (d3d8_zgx_make);
 *  - the books (the counts, the scene's steady state per draw in order) owed
 *    and made as one batch under State's lights. What cannot be drawn so is the
 *    d3d8 path's from there: the segment closed, the instance's other submeshes
 *    body's, and (FFXI_GX_ZONEGX=1) every later instance of the frame the d3d8
 *    path's - never interleaved. FFXI_GX_ZONEGX=2: only that instance is lent
 *    to the d3d8 path's.
 *
 * The oracle (FFXI_GX_ZONEGX_DRY=N):
 *  - switch off: the whole frame the d3d8 path's; one instance in N has body's
 *    tuple a draw logged (State after its stream's store, a culled or
 *    bufferless submesh at its continue), then the native decision of the same
 *    instance from the guest's caches as they were before body (nothing
 *    written) logged too, and the two compared exactly;
 *  - switch on: one native draw in N has its kept recipe and light set compared
 *    with the ones made again from State settled at it.
 */
#include "gx_nui.h" /* (NUI_BUILT: the native GX foundation is in this build) */
#if defined(NUI_BUILT)
#define ZGX_BUILT 1
#include "gfx.h"
#include "gx_native.h"
#include "hitclock_probe.h"
#include "wl/platform/gx_shadow.h" /* (wl_gx_shadow_epoch) */
#include "xbox/d3d8/device/device.h"
/* (the room rule and the plans by model: zonegx's run-time memory) */
#include "zgx_mem.h"

extern int gxworld_in_body; /* (gxworld.c's, below) */
/* (host/addons/host.h: a zone-in) */
size_t xi_packet_last(int outgoing, uint16_t id, uint8_t *out, size_t cap,
		      uint64_t *when_ms);
/* the back end's side (runtime/portable/gfx_gx.c) */
WlD3d8Device *gfx_gx_zgx_device(void);
const WlGxDirectList *gfx_gx_zgx_list(const struct GfxNative *x, uint32_t tag,
				      int market);
void *gfx_gx_nui_texture(void *gpu, int half, const uint32_t sampler[5],
			 uint8_t *kind, int *refused);

enum {
	/* an instance's submeshes past it: the d3d8 path's */
	/*
	 * (found through ZGX_SET_BUCKETS chains by key, replaced by a clock;
	 * 256 bought nothing and cost MEM2)
	 */
	/*
	 * the classes kept across instances and frames, by the instance and z
	 * bias (static: no heap)
	 */
	/*
	 * the recipes' slots and their values made in chunks as they are made
	 * (gxn_cache_new_lazy): the crowd keeps 101; 1024 slots of a value each
	 * took 589 KB of MEM2 at the boot
	 */
	ZGX_SUBS = 160,
	ZGX_SETS = 64,
	ZGX_SET_BUCKETS = 32,
	ZGX_CLASSES = 64,
	ZGX_RECIPES = 256,
	ZGX_RECIPE_CHUNK = 16
};
/*
 * round 3's cuts, each its own bit (FFXI_GX_ZONEGX_CUTS, all by default; 0
 * round 2's way)
 */
enum {
	/* the plan's kept bind: the touch and the binds, no stage-0 lookup */
	/*
	 * the held light set's normal matrix alone (or nothing) where only the
	 * class moved
	 */
	/*
	 * the classes kept by the world-view, z bias, eye form and the device's
	 * inputs
	 */
	/*
	 * the lights' key by words, VIEW and PROJECTION in the segment's seed
	 */
	/* the list's call with the layout's shape kept */
	ZC_BIND = 1,
	ZC_LIGHTS = 2,
	ZC_CLASS = 4,
	ZC_KEY = 8,
	ZC_CALL = 16,
	ZC_ALL = 31
};
enum {
	/* the segment refused (d3d8_zgx_open) */
	/* more submeshes than ZGX_SUBS */
	/* the model's stride or primitive */
	/* no gxzone entry (water, dynamic, not built yet) */
	/* a texture the native way does not take */
	/* a blended submesh under the pass's fog off (the scene's effects) */
	/* the device's derivation refused (by its why below) */
	/*
	 * no gxzone list of the recipe's layout yet (the d3d8 path's draw
	 * records it)
	 */
	/* the instance's depth not of begin's kinds */
	/*
	 * the segment closed under us (an entry of d3d8.c's from elsewhere at a
	 * safepoint)
	 */
	/*
	 * a plan or recipe refused for MEM2's room (host/zgx_mem.h: under
	 * zonegx's floor) or the plans' cap
	 */
	ZF_SEGMENT,
	ZF_MANY,
	ZF_SHAPE,
	ZF_BUFFER,
	ZF_TEXTURE,
	ZF_SPLIT,
	ZF_MADE,
	ZF_LIST,
	ZF_CLASS,
	ZF_ENTRY,
	ZF_ROOM,
	ZF_N
};
static const char *const ZF_NAME[ZF_N] = { "segment",
					   "too many submeshes",
					   "shape",
					   "no gxzone entry",
					   "texture",
					   "split (blended, fog off)",
					   "the derivation refused",
					   "no list of the layout",
					   "depth",
					   "closed under us",
					   "room" };

struct ZgSub {
	uint32_t s, texo, iface, vb, count;
	int16_t blend, ts;
	void *gpu; /* d3d8_zgx_tex's (GfxTex) */
	void *dt; /* the device's texture (gfx_gx_nui_texture's) */
	/*
	 * the gxzone entry the lookup found for these words, under the zone
	 * cache's generation zgen
	 */
	const void *owner;
	uint32_t zgen;
	/*
	 * the bind kept (made at this submesh's last whole bind of dt) and the
	 * recipe's sampler words and map bits it was made under; dropped
	 * wherever dt is looked up again
	 */
	WlD3d8ZgxBind bk;
	uint32_t bk_samp[5];
	uint8_t bk_bits;
	/* dt's kind (beside bk_bits: 128 bytes a submesh, not 132) */
	uint8_t kind;
};
/* a model's plan: one block (host/zgx_mem.h's plans), its submeshes after it */
struct ZgModel {
	/*
	 * (the model, its groups and their count, the submeshes, the frame last
	 * drawn, the block's bytes)
	 */
	struct ZgxPlanHead h;
	uint32_t stride, prim;
	/*
	 * the model's box: its submeshes' gxzone boxes together (every submesh
	 * with a buffer had an entry with a box, at an instance drawn natively
	 * whole), under the zone cache's generation box_gen
	 */
	float box[6];
	uint32_t box_gen;
	uint8_t box_ok;
	struct ZgSub sub[];
};

/*
 * a light set: the lights' key (State's enabled lights with the sun's words,
 * the material, ambient, normalize, the pass), the entry and world where its
 * point lights' choice is the instance's; the range it was made for
 */
struct ZgSet {
	uint64_t key;
	const void *owner;
	uint32_t world[16];
	uint32_t used, zgen;
	/*
	 * the frame it was last found or made in (a replaced set's: the table
	 * too small for a frame)
	 */
	uint32_t frame;
	/* its bucket's next set (index + 1, 0 none) */
	uint16_t next;
	/* the clock's mark (found since the hand passed), its bucket */
	uint8_t ref, bucket;
	/*
	 * (its light set's fields: lit, vtx_material, eye, half, used_range,
	 * half_fast, inst, lh, c, lighting, material)
	 */
	WlD3d8ZgxMat m;
};
struct ZgKey {
	uint32_t pass, rs27, rs14, rs22, rs15, addru, addrv, rs143, tex_kind,
		flags, zbias;
};
/*
 * a class kept: the world-view, z bias and eye form it was made for under the
 * device's inputs env_id (wl_d3d8_zgx_class_env)
 */
struct ZgCls {
	uint32_t wv[16], zbias, env_id, serial;
	uint8_t lit_eye, ok;
	WlD3d8ZgxClass c;
};
struct ZgRec {
	struct GxnRecipe gxn;
	uint32_t tag, sampler[5];
	uint8_t fog_type, bind, bind_alpha, has_tex, lit, vtx_material, half,
		eye;
};

static struct {
	int want, on, dry_every, log, mode, market;
	uint32_t frame_decided;
	int frame_on; /* this frame's zone native (decided at its first pick) */
	int frame_fell; /* this frame fell back: the rest the d3d8 path's */
	struct D3d8ZgxSeg seg;
	int seg_ok;
	WlD3d8Device *dev;
	struct ZgxPlans plans; /* the models' plans (host/zgx_mem.h) */
	/*
	 * the last zone-in's packet's time (the plans given back at a newer
	 * one)
	 */
	uint64_t zone_when;
	struct ZgSet sets[ZGX_SETS];
	uint32_t set_clock;
	/* each bucket's first set (index + 1) */
	uint16_t set_head[ZGX_SET_BUCKETS];
	uint32_t set_hand;
	/*
	 * the cuts on (ZC_*), the segment's seed, the classes kept and the
	 * device's inputs they are made under
	 */
	uint32_t cuts;
	uint64_t seed, seed_frame_first;
	uint32_t seed_frame;
	struct ZgCls cc[ZGX_CLASSES];
	uint32_t env[WL_D3D8_ZGX_ENV_WORDS], env_id;
	int env_dirty;
	/* the normal rows GX holds with held_set's light (held_nrm_ok) */
	float held_nrm[3][3];
	int held_nrm_ok;
	struct GxnCache *recipes;
	/*
	 * the lights' key: made again where the instance's stores moved the
	 * lights
	 */
	int lkey_dirty;
	uint64_t lkey;
	uint32_t sunw[26];
	int sun_has, sun_ok;
	uint32_t sun_frame, sun_slot;
	/* what GX holds (by identity) */
	const struct ZgSet *held_set;
	uint32_t held_cls, held_lcls, epoch;
	int held_eye, held_fog_ok;
	WlGxDirectFog held_fog;
	const void *held_tex;
	uint32_t held_samp[5];
	uint8_t held_bind;
	/* the instance's classes (two z biases) */
	WlD3d8ZgxClass cls[2];
	const WlD3d8ZgxClass *cls_at[2]; /* (the kept class's, or cls[i]) */
	uint32_t cls_zb[2], cls_serial[2], serial;
	int ncls;
	/* FOGSTART, FOGEND, FOGDENSITY as floats; [3] the colour's bits */
	float fogv[4];
	uint32_t dry_tick;
	struct {
		uint64_t frames, frames_on, inst, subs, draws, culled, nodraw,
			fell[ZF_N], made_why[WL_D3D8_ZGX_WHY_COUNT + 1];
		uint64_t rec_made, set_made, rec_hits, set_hits, binds, touches,
			xf, lights, fogs, lent, segs, plans;
		/*
		 * a light set's miss by why (no set of the key; the instance's
		 * owner or world; the range; the eye or the flags), sets made
		 * alone (refused by why, the recipe of their flags not kept:
		 * made whole), the plan's gxzone entries against the lookups,
		 * the box tests left out (instances wholly inside), a lent
		 * instance's rest (the ways, the whole path, no buffer)
		 */
		uint64_t set_miss[4], lmade,
			lmade_why[WL_D3D8_ZGX_WHY_COUNT + 1], lmade_whole,
			zone_plan, zone_look, box_skip, box_inside;
		uint64_t tail_ways, tail_whole, tail_nodraw;
		uint64_t market_point, market_bright, market_refs;
		/*
		 * binds kept (no lookup) and refused by the touch; light sends:
		 * the normal matrix alone, nothing (the same normal rows);
		 * classes kept and made; sets replaced while found this frame
		 * or the last; frames whose first segment's VIEW or PROJECTION
		 * moved since the frame before's; keys made
		 */
		uint64_t binds_kept, binds_kept_refused, lights_nrm,
			lights_same, cls_kept, cls_made, set_evict_hot,
			set_evict, view_moved;
		uint64_t keys;
		uint64_t dry_box, dry_box_bad, dry_zone, dry_zone_bad,
			dry_lset_bad[5];
		uint64_t dry_inst, dry_tuples, dry_bad, rdry, rdry_bad;
		/*
		 * instances drawn the old way for a plan refused (room or the
		 * cap), draws for a recipe refused (its chunk: room or the
		 * heap), the frames under zonegx's floor and the plans given
		 * back in them
		 */
		uint64_t plan_refused, rec_refused, low_frames, given, zone_ins;
		char dry_first[300];
	} n;
	uint64_t since;
} g_zg;

static void zgx_count_fell(unsigned int why)
{
	g_zg.n.fell[why < ZF_N ? why : 0]++;
}

/*
 * the plan
 */
/*
 * the model's plan (made where it has none under these groups), or NULL: *fell
 * why (too many submeshes, or refused for room or the plans' cap: the instance
 * body's whole)
 */
static struct ZgModel *zg_model(uint32_t model, uint32_t groups,
				uint32_t ngroups, unsigned int *fell)
{
	struct ZgModel *m = (struct ZgModel *)zgx_plans_find(
		&g_zg.plans, model, groups, ngroups, g_frame);
	if (m)
		return m;
	uint32_t nsub = 0, g = groups;
	for (uint32_t gi = 0; gi < ngroups; ++gi, g += GROUP_SIZE)
		nsub += rd32(g);
	if (nsub > ZGX_SUBS)
		return *fell = ZF_MANY, (struct ZgModel *)NULL;
	int why = ZGXR_N;
	m = (struct ZgModel *)zgx_plans_make(&g_zg.plans, model, groups,
					     ngroups, nsub, g_frame, &why);
	if (!m)
		return g_zg.n.plan_refused++, *fell = ZF_ROOM,
					      (struct ZgModel *)NULL;
	/* (zeroed: no box, no submesh's words yet) */
	m->stride = rd32(model + MODEL_STRIDE),
	m->prim = rd32(model + MODEL_PRIM);
	g_zg.n.plans++;
	return m;
}

/*
 * the light set and the recipe
 */
static uint32_t zg_world_hash_eq(const uint32_t *a, const uint32_t *b)
{
	return !memcmp(a, b, 64);
}

static struct ZgSet *zg_set_find_x(uint64_t key, const struct GfxNative *x,
				   const uint32_t *world, int eye,
				   int count_miss);
static struct ZgSet *zg_set_find(uint64_t key, const struct GfxNative *x,
				 const uint32_t *world, int eye)
{
	return zg_set_find_x(key, x, world, eye, 0);
}
static struct ZgSet *zg_set_find_x(uint64_t key, const struct GfxNative *x,
				   const uint32_t *world, int eye,
				   int count_miss)
{
	/*
	 * (the miss's: 0 no set of the key, 1 the owner or world, 2 the range,
	 * 3 the eye)
	 */
	unsigned int why = 0;
	/*
	 * the key's bucket's chain (every set of the key in it) in place of the
	 * whole table's walk
	 */
	for (unsigned int at = g_zg.set_head[(uint32_t)(key ^ key >> 32) &
					     (ZGX_SET_BUCKETS - 1u)];
	     at; at = g_zg.sets[at - 1u].next) {
		struct ZgSet *e = &g_zg.sets[at - 1u];
		if (!e->used || e->key != key)
			continue;
		if (!e->m.inst && e->m.eye != (eye != 0)) {
			why = why > 3 ? why : 3;
			continue;
		}
		if (e->m.inst &&
		    (e->owner != x->owner ||
		     !zg_world_hash_eq(e->world, world) ||
		     (e->m.market_why && e->zgen != gxzone_gen()))) {
			why = why ? why : 1;
			continue;
		}
		if (e->m.used_range &&
		    (memcmp(x->crange, e->m.c_lo, 12) ||
		     memcmp(x->crange + 3, e->m.c_hi, 12)) &&
		    !(e->m.half_fast &&
		      wl_d3d8_zgx_half_holds(x->crange, x->crange + 3,
					     e->m.lh_b, e->m.lh_a))) {
			why = why == 3 ? 3 : 2;
			continue;
		}
		e->used = ++g_zg.set_clock;
		e->ref = 1;
		e->frame = g_frame;
		return e;
	}
	if (count_miss)
		g_zg.n.set_miss[why]++;
	return NULL;
}
/*
 * a set taken by the clock (one not found since the hand last passed it; a free
 * one first), out of its bucket's chain, into the key's: the 64 sets as before
 */
static struct ZgSet *zg_set_put(uint64_t key, const struct GfxNative *x,
				const uint32_t *world, const WlD3d8ZgxMat *m)
{
	struct ZgSet *lo = NULL;
	for (unsigned int n = 0; n <= 2u * ZGX_SETS && !lo; ++n) {
		struct ZgSet *e = &g_zg.sets[g_zg.set_hand];
		g_zg.set_hand = (g_zg.set_hand + 1u) % ZGX_SETS;
		if (e->used && e->ref)
			e->ref = 0;
		else
			lo = e;
	}
	if (lo->used) {
		/* (out of its bucket's chain) */
		g_zg.n.set_evict++;
		g_zg.n.set_evict_hot += lo->frame + 1u >= g_frame;
		uint16_t *at = &g_zg.set_head[lo->bucket];
		const uint16_t me = (uint16_t)(lo - g_zg.sets + 1);
		while (*at && *at != me)
			at = &g_zg.sets[*at - 1u].next;
		if (*at)
			*at = lo->next;
	}
	if (lo == g_zg.held_set)
		g_zg.held_set = NULL;
	lo->key = key;
	lo->owner = x->owner;
	memcpy(lo->world, world, 64);
	lo->m = *m;
	lo->used = ++g_zg.set_clock;
	lo->zgen = m->market_why ? gxzone_gen() : 0;
	lo->ref = 1;
	lo->frame = g_frame;
	lo->bucket =
		(uint8_t)((uint32_t)(key ^ key >> 32) & (ZGX_SET_BUCKETS - 1u));
	lo->next = g_zg.set_head[lo->bucket];
	g_zg.set_head[lo->bucket] = (uint16_t)(lo - g_zg.sets + 1);
	return lo;
}

/* a recipe key's flags for a make's light set */
static uint32_t zg_set_flags(const WlD3d8ZgxMat *m)
{
	return (uint32_t)m->half | (uint32_t)m->eye << 1 |
	       (uint32_t)m->vtx_material << 2 | 8u;
}

/* a make's verdict as an index of the counters (the last is "other") */
static unsigned int zg_why(unsigned int w)
{
	return w <= WL_D3D8_ZGX_WHY_COUNT ? w : WL_D3D8_ZGX_WHY_COUNT;
}

/*
 * the light set a make asks for: the one kept for the key when it matches the
 * make's form (and its market colours when market is set), else a new one
 */
static struct ZgSet *zg_set_for(const struct GfxNative *x,
				const uint32_t *world, const WlD3d8ZgxMat *m,
				int market)
{
	struct ZgSet *set = zg_set_find(g_zg.lkey, x, world, m->eye);

	if (!set || set->m.half != m->half || set->m.eye != m->eye ||
	    set->m.vtx_material != m->vtx_material ||
	    (market && set->m.market_why != m->market_why)) {
		set = zg_set_put(g_zg.lkey, x, world, m);
		g_zg.n.set_made++;
	}
	return set;
}

static void zg_rec_of(const WlD3d8ZgxMat *m, struct ZgRec *r)
{
	memset(r, 0, sizeof(*r));
	r->gxn.tev = m->tev;
	struct GxnPixel *p = &r->gxn.px;
	p->ztest = m->r.ztest, p->zfunc = m->r.zfunc, p->zwrite = m->r.zwrite,
	p->zearly = m->r.zearly;
	p->acomp = m->r.acomp;
	p->aref = m->r.aref;
	p->bmode = m->r.bmode, p->bsrc = m->r.bsrc, p->bdst = m->r.bdst,
	p->blogic = m->r.blogic;
	p->cupd = m->r.cupd, p->aupd = m->r.aupd, p->cull = m->r.cull,
	p->dither = m->r.dither;
	r->gxn.layout = m->layout;
	r->tag = m->tag;
	memcpy(r->sampler, m->sampler, sizeof(r->sampler));
	r->fog_type = m->fog_type, r->bind = m->bind,
	r->bind_alpha = m->bind_alpha, r->has_tex = m->has_tex;
	r->lit = m->lit, r->vtx_material = m->vtx_material, r->half = m->half,
	r->eye = m->eye;
}

static int zg_market_why(unsigned int why)
{
	return why == WL_D3D8_FFWHY_POINT_ATTEN ||
	       why == WL_D3D8_FFWHY_BRIGHT_INEXACT;
}

/*
 * the instance
 */
static void zg_class_forget(void)
{
	g_zg.ncls = 0;
}
/*
 * the device's inputs of a class (wl_d3d8_zgx_class_env) as an identity: the
 * same words the same number (made again at the segment's open and after a
 * make, which give the device the draw's view and projection)
 */
static uint32_t zg_env(void)
{
	if (__builtin_expect(g_zg.env_dirty, 0)) {
		uint32_t w[WL_D3D8_ZGX_ENV_WORDS];
		wl_d3d8_zgx_class_env(g_zg.dev, w);
		if (!g_zg.env_id || memcmp(w, g_zg.env, sizeof(w))) {
			memcpy(g_zg.env, w, sizeof(w));
			++g_zg.env_id;
		}
		g_zg.env_dirty = 0;
	}
	return g_zg.env_id;
}
/*
 * the class of the instance at inst for this world-view, z bias and eye form:
 * the one kept where all of them and the device's inputs are the same (the
 * make's inputs: the same numbers), else made and kept (its serial new)
 */
static const WlD3d8ZgxClass *zg_class_kept(uint32_t inst, const float wv[16],
					   uint32_t zbias, int lit_eye,
					   uint32_t *serial, int i)
{
	const uint32_t env = zg_env();
	struct ZgCls *e =
		&g_zg.cc[((inst >> 2) ^ zbias * 0x9e37u) * 2654435761u >> 24 &
			 (ZGX_CLASSES - 1u)];
	if (g_zg.ncls == 2 && g_zg.cls_at[i ^ 1] == &e->c) {
		/*
		 * (the instance's other bias in this slot: made into the
		 * instance's own, the slot left as it is)
		 */
		if (!wl_d3d8_zgx_class(g_zg.dev, wv, zbias, lit_eye != 0,
				       &g_zg.cls[i]))
			return NULL;
		g_zg.n.cls_made++;
		return *serial = ++g_zg.serial, &g_zg.cls[i];
	}
	if (e->ok && e->env_id == env && e->zbias == zbias &&
	    e->lit_eye == (lit_eye != 0) && !memcmp(e->wv, wv, 64)) {
		wl_d3d8_zgx_class_again(g_zg.dev, wv, &e->c);
		g_zg.n.cls_kept++;
		return *serial = e->serial, &e->c;
	}
	e->ok = 0;
	if (!wl_d3d8_zgx_class(g_zg.dev, wv, zbias, lit_eye != 0, &e->c))
		return NULL;
	memcpy(e->wv, wv, 64);
	e->zbias = zbias, e->lit_eye = (uint8_t)(lit_eye != 0), e->env_id = env,
	e->serial = ++g_zg.serial, e->ok = 1;
	g_zg.n.cls_made++;
	return *serial = e->serial, &e->c;
}
static const WlD3d8ZgxClass *zg_class(uint32_t inst, const float wv[16],
				      uint32_t zbias, int lit_eye,
				      uint32_t *serial)
{
	for (int i = 0; i < g_zg.ncls; ++i)
		if (g_zg.cls_zb[i] == zbias)
			return *serial = g_zg.cls_serial[i], g_zg.cls_at[i];
	const int i = g_zg.ncls < 2 ? g_zg.ncls++ : 1;
	if (g_zg.cuts & ZC_CLASS) {
		const WlD3d8ZgxClass *c = zg_class_kept(
			inst, wv, zbias, lit_eye, &g_zg.cls_serial[i], i);
		if (!c)
			return g_zg.ncls = i, NULL;
		g_zg.cls_zb[i] = zbias;
		g_zg.cls_at[i] = c;
		return *serial = g_zg.cls_serial[i], c;
	}
	if (!wl_d3d8_zgx_class(g_zg.dev, wv, zbias, lit_eye != 0, &g_zg.cls[i]))
		return g_zg.ncls = i, NULL;
	g_zg.cls_zb[i] = zbias, g_zg.cls_serial[i] = ++g_zg.serial,
	g_zg.cls_at[i] = &g_zg.cls[i];
	return *serial = g_zg.cls_serial[i], &g_zg.cls[i];
}

/*
 * every corner of the box inside every plane box_outside tests, by
 * box_outside's own margin: a box within it (a submesh's of the model's) is
 * outside none (its corners' coordinates within the hull's, their rounding far
 * under the two margins)
 */
static int box_inside(const float m[16], const float b[6])
{
	for (int k = 0; k < 8; ++k) {
		const float x = b[k & 1 ? 3 : 0], y = b[k & 2 ? 4 : 1],
			    z = b[k & 4 ? 5 : 2];
		float c[4];
		for (int j = 0; j < 4; ++j)
			c[j] = x * m[j] + y * m[4 + j] + z * m[8 + j] +
			       m[12 + j];
		const float e = 1e-3f * (1.0f + fabsf(c[3]));
		if (c[0] < -c[3] + e || c[0] > c[3] - e || c[1] < -c[3] + e ||
		    c[1] > c[3] - e || c[2] < e || c[2] > c[3] - e)
			return 0;
	}
	return 1;
}

/*
 * the decision's and the oracle's shared step: body's per-submesh values (the
 * guest's caches as given)
 */
struct ZgVals {
	uint32_t blend_last, ts_last, mir;
	struct D3d8ZgxOwe o;
};

/* the bind kept for the next draw of the submesh (the bind cut on) */
static void zg_bind_keep(struct ZgSub *p, void *dt, const struct ZgRec *rec,
			 uint8_t bits)
{
	if ((g_zg.cuts & ZC_BIND) &&
	    wl_d3d8_zgx_bind_keep(g_zg.dev, dt, rec->bind, rec->bind_alpha,
				  &p->bk)) {
		memcpy(p->bk_samp, rec->sampler, sizeof(p->bk_samp));
		p->bk_bits = bits;
	}
}

/* the zone's z bias for a submesh's blend */
static uint32_t zg_zbias(uint32_t blend)
{
	return rd32(blend ? FFXI_SCENE_ZBIAS_BLEND : FFXI_SCENE_ZBIAS_OPAQUE);
}

/* the dry check's first difference (what NULL: a market recipe refused) */
static void zg_dry_note(uint32_t model, uint32_t k, const char *what)
{
	char *d = g_zg.n.dry_first;

	if (what)
		snprintf(d, sizeof(g_zg.n.dry_first),
			 "recipe of model %08x submesh %u: %s", model, k, what);
	else
		snprintf(
			d, sizeof(g_zg.n.dry_first),
			"market recipe of model %08x submesh %u refused on reread",
			model, k);
}

/* the model's box grown to take in a submesh's (NaN never taken) */
static void zg_box_merge(float mbox[6], const float b[6])
{
	for (int j = 0; j < 3; ++j) {
		mbox[j] = b[j] < mbox[j] ? b[j] : mbox[j];
		mbox[3 + j] = b[3 + j] > mbox[3 + j] ? b[3 + j] : mbox[3 + j];
	}
}

/*
 * the light set sent to GX: where only the class moved from the held set,
 * its normal rows (the send's own call) loaded alone where they differ from
 * the ones GX holds, else nothing; another set (or none held): the light whole
 */
static void zg_lights_send(struct ZgSet *set, const WlD3d8ZgxClass *c,
			   const struct ZgRec *rec)
{
	float nrm[3][3];

	if (!(g_zg.cuts & ZC_LIGHTS) || g_zg.held_set != set ||
	    !g_zg.held_nrm_ok) {
		wl_d3d8_zgx_lights(&set->m, c, rec->eye);
		if (g_zg.cuts & ZC_LIGHTS) {
			wl_d3d8_zgx_normal_rows(c, rec->eye, g_zg.held_nrm);
			g_zg.held_nrm_ok = 1;
		}
		g_zg.n.lights++;
		return;
	}
	wl_d3d8_zgx_normal_rows(c, rec->eye, nrm);
	if (!memcmp(nrm, g_zg.held_nrm, sizeof(nrm))) {
		g_zg.n.lights_same++;
	} else if (wl_gx_direct_lighting_normal_rows((const float (*)[3])nrm)) {
		memcpy(g_zg.held_nrm, nrm, sizeof(nrm));
		g_zg.n.lights_nrm++;
	} else {
		wl_d3d8_zgx_lights(&set->m, c, rec->eye);
		memcpy(g_zg.held_nrm, nrm, sizeof(nrm));
		g_zg.n.lights++;
	}
}

/*
 * the dry check's light set: what differs between a set made again (m2) and
 * the kept one, counted, or NULL
 */
static const char *zg_lset_diff(const WlD3d8ZgxMat *m2, const struct ZgSet *set)
{
	static const char *const lw[5] = {
		"the light set's directions or positions",
		"the light set's colours", "the light set's channels",
		"the light set's material",
		"the light set's half, eye or vertex material"
	};
	const WlGxDirectLighting *a = &m2->lighting, *b = &set->m.lighting;
	const int dirs =
		memcmp(a->direction, b->direction, sizeof(a->direction)) ||
		memcmp(a->extra_direction, b->extra_direction,
		       sizeof(a->extra_direction)) ||
		memcmp(a->position, b->position, sizeof(a->position));
	const int cols =
		memcmp(a->color, b->color, sizeof(a->color)) ||
		memcmp(a->ambient, b->ambient, sizeof(a->ambient)) ||
		memcmp(a->extra_color, b->extra_color,
		       sizeof(a->extra_color)) ||
		memcmp(a->attenuation, b->attenuation, sizeof(a->attenuation));
	const int chans = memcmp(a->extra, b->extra, sizeof(a->extra)) ||
			  memcmp(a->shared, b->shared, sizeof(a->shared)) ||
			  a->clamped != b->clamped || a->point != b->point;
	const int flags = m2->half != set->m.half || m2->eye != set->m.eye ||
			  m2->vtx_material != set->m.vtx_material ||
			  m2->market_why != set->m.market_why;
	int bad = -1;

	if (dirs)
		bad = 0;
	else if (cols)
		bad = 1;
	else if (chans)
		bad = 2;
	else if (m2->material != set->m.material)
		bad = 3;
	else if (flags)
		bad = 4;
	if (bad < 0)
		return NULL;
	g_zg.n.dry_lset_bad[bad]++;
	return lw[bad];
}

/*
 * the instance drawn: 1 drawn natively (its submeshes from `from` on); 0 the
 * segment fell (the caller's body for the rest, the submesh index where it fell
 * in *at, the guest's writes and State made up to there)
 */
static int zg_instance(uint32_t mgr, uint32_t inst, uint32_t model,
		       uint32_t list, int moving, uint32_t esp, uint32_t *at_k,
		       struct ZgVals *v_out)
{
	const uint32_t dev = rd32(FFXI_SCENE_DEV);
	wf_frame(dev);
	HC_HIT_BEGIN(WL_HC_KIND_ZGXI);
	if (g_lodlog) {
		const uint32_t nr = rd32(inst + 0x18), md = rd32(inst + 0x14),
			       fr = rd32(inst + 0x10);
		g_lv_now = nr == md && md == fr ? LV_ONE :
			   model == nr		? LV_NEAR :
			   model == md		? LV_MID :
			   model == fr		? LV_FAR :
						  LV_ONE;
	}
	const int32_t ngroups = (int32_t)rd32(model + MODEL_NGROUPS);
	const uint32_t grp0 = rd32(model + MODEL_GROUPS);
	unsigned int mfell = ZF_SHAPE;
	struct ZgModel *zm = zg_model(
		model, grp0, (uint32_t)(ngroups > 0 ? ngroups : 0), &mfell);
	*at_k = 0;
	if (!zm || zm->stride != 36 || (zm->prim != 4 && zm->prim != 5)) {
		HC_HIT_END(WL_HC_KIND_ZGXI);
		zgx_count_fell(!zm ? mfell : ZF_SHAPE);
		/* (before any write: body draws the whole instance) */
		return -1;
	}
	HC_BEGIN(WL_HC_ZGXILAMPS);
	d3d8_zgx_self(1);
	wr32(mgr + MGR_PICKS, rd32(mgr + MGR_PICKS) + 1);
	/*
	 * the four point lights (body's: State's stores at once, the lights'
	 * key made again; the books owed first, under the lights they were
	 * drawn with)
	 */
	int flushed = 0;
	for (uint32_t k = 0; k < 4; ++k) {
		uint32_t h = rd32(inst + INST_LIGHTS + 4 * k);
		if (h == rd32(mgr + MGR_HANDLES + 4 * k))
			continue;
		if (!flushed++)
			d3d8_zgx_books_flush();
		g_zg.lkey_dirty = 1;
		wr32(mgr + MGR_HANDLES + 4 * k, h);
		uint32_t slot = rd32(mgr + MGR_SLOT_POINT + 4 * k);
		if (!h) {
			d3d8_host_light_enable(slot, 0);
			wr32(mgr + MGR_LIGHTPTR + 4 * k, 0);
			continue;
		}
		uint32_t e = rd32(list + 0x4c * h - 0x48);
		if (!e || !rd32(e + 8) || rd8(e) == 'c')
			continue;
		wr32(mgr + MGR_LIGHTPTR + 4 * k, e + 8);
		d3d8_host_light_enable(slot, 1);
		set_light(slot, e + 8);
	}
	if (!d3d8_zgx_shaders_held(0x152, rd32(mgr + MGR_PSPATH) == 1)) {
		d3d8_host_vs(0x152);
		if (rd32(mgr + MGR_PSPATH) == 1)
			d3d8_host_ps(0);
	}
	if (rd32(mgr + MGR_VSPATH) != 0) {
		wr32(mgr + MGR_VSPATH, 0);
		wr32(mgr + MGR_ENV, 0xffffffffu);
	}
	uint32_t env = rd32(inst + INST_ENV);
	if (__builtin_expect(env != rd32(mgr + MGR_ENV), 0)) {
		/* (the books under the lights they were drawn with) */
		d3d8_zgx_books_flush();
		g_zg.lkey_dirty = 1;
		g_zg.sun_ok = 0;
		wr32(mgr + MGR_ENV, env);
		if (env) {
			guest_thiscall(FFXI_SCENE_FOG, env, 4,
				       (uint32_t[]){ mgr + MGR_FOGCOL,
						     mgr + MGR_FOGEND,
						     mgr + MGR_FOGSTART, 0 });
			d3d8_host_rs(34, rd32(mgr + MGR_FOGCOL));
			if (rd32(mgr + MGR_SECOND)) {
				guest_thiscall(FFXI_SCENE_SUN_PAIR, env, 2,
					       (uint32_t[]){ mgr + MGR_SUN,
							     mgr + MGR_SUN2 });
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  mgr + MGR_SUN);
				set_light(rd32(mgr + MGR_SLOT_SUN2),
					  mgr + MGR_SUN2);
			} else {
				guest_thiscall(FFXI_SCENE_SUN, env, 2,
					       (uint32_t[]){ mgr + MGR_SUN,
							     0 });
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  mgr + MGR_SUN);
			}
			copy_guest(FFXI_ZONE_SUN_COPY, mgr + MGR_SUN,
				   SUN_BYTES);
			guest_thiscall(FFXI_SCENE_AMBIENT, env, 2,
				       (uint32_t[]){ mgr + MGR_AMBIENT, 0 });
			d3d8_host_rs(139, rd32(mgr + MGR_AMBIENT));
			d3d8_host_rs(36, rd32(mgr + MGR_FOGSTART));
			d3d8_host_rs(37, rd32(mgr + MGR_FOGEND));
		} else {
			set_light(rd32(mgr + MGR_SLOT_SUN), mgr + MGR_DEF_SUN);
			copy_guest(FFXI_ZONE_SUN_COPY, mgr + MGR_DEF_SUN,
				   SUN_BYTES);
			if (rd32(mgr + MGR_SECOND))
				set_light(rd32(mgr + MGR_SLOT_SUN2),
					  mgr + MGR_DEF_SUN2);
			d3d8_host_rs(139, rd32(mgr + MGR_DEF_AMBIENT));
			d3d8_host_rs(36, rd32(mgr + MGR_DEF_FOGSTART));
			d3d8_host_rs(37, rd32(mgr + MGR_DEF_FOGEND));
			d3d8_host_rs(34, rd32(mgr + MGR_DEF_FOGCOL));
		}
		d3d8_zgx_fog_values(g_zg.fogv);
	}
	HC_END(WL_HC_ZGXILAMPS);
	/*
	 * the world: the guest's copy at once, State's owed (the owed block
	 * written in place)
	 */
	HC_BEGIN(WL_HC_ZGXIWORLD);
	struct ZgVals v;
	struct D3d8ZgxOwe *const o = d3d8_zgx_owed_block();
	{
		const uint32_t src = moving ? esp + STACK_PRODUCT :
					      inst + INST_WORLD;
		for (uint32_t k = 0; k < 16; ++k)
			o->world[k] = rd32(src + 4 * k);
		if (dev)
			for (uint32_t k = 0; k < 16; ++k)
				wr32(dev + DEV_WORLD + 4 * k, o->world[k]);
		o->has_world = 1;
	}
	uint32_t nz = rd8(inst + INST_NORMALIZE);
	if (rd32(mgr + MGR_NORMALIZE) != nz)
		wr32(mgr + MGR_NORMALIZE, nz), d3d8_host_rs(143, nz ? 1 : 0),
			g_zg.lkey_dirty = 1;
	v.mir = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MIRRORED);
	if (rd32(mgr + MGR_MIRROR) != v.mir) {
		wr32(mgr + MGR_MIRROR, v.mir);
		o->rs22 = v.mir ? 2 : 3;
		wr32(mgr + MGR_TWOSIDED, 0);
	}
	const uint32_t mode =
		(uint32_t)(int32_t)(int16_t)rd16(inst + INST_MODE);
	if (rd32(mgr + MGR_MODE) != mode) {
		wr32(mgr + MGR_MODE, mode);
		if (mode <= 2) {
			const uint32_t addr = mode == 2 ? 3 : 1;
			o->rs15 = mode == 1;
			o->addru = o->addrv = addr;
		}
	}
	d3d8_zgx_self(0);
	/*
	 * (the instance's own: its world, the mirror's cull, the mode's alpha
	 * test and addressing)
	 */
	d3d8_zgx_owe_mark();
	HC_END(WL_HC_ZGXIWORLD);
	/*
	 * the sun each submesh sets (1017f09c): the copy's words, the same at
	 * every one
	 */
	HC_BEGIN(WL_HC_ZGXIKEY);
	const uint32_t sun_slot = rd32(mgr + MGR_SLOT_SUN);
	if (!g_zg.sun_ok || g_zg.sun_frame != g_frame ||
	    g_zg.sun_slot != sun_slot) {
		uint32_t w[26];
		const int has = light_words(FFXI_ZONE_SUN_COPY, w);
		if (has != g_zg.sun_has ||
		    (has && memcmp(w, g_zg.sunw, sizeof(w))) ||
		    g_zg.sun_slot != sun_slot)
			g_zg.lkey_dirty = 1;
		if (has)
			memcpy(g_zg.sunw, w, sizeof(w));
		g_zg.sun_has = has, g_zg.sun_ok = 1, g_zg.sun_frame = g_frame,
		g_zg.sun_slot = sun_slot;
	}
	o->sun_slot = sun_slot;
	o->has_sun = (uint8_t)g_zg.sun_has;
	if (g_zg.sun_has)
		memcpy(o->sun, g_zg.sunw, sizeof(o->sun));
	if (__builtin_expect(g_zg.lkey_dirty, 0)) {
		g_zg.lkey = (g_zg.cuts & ZC_KEY) ?
				    d3d8_zgx_lights_key_seeded(
					    sun_slot,
					    g_zg.sun_has ? g_zg.sunw : NULL,
					    g_zg.seed) :
				    d3d8_zgx_lights_key(
					    sun_slot,
					    g_zg.sun_has ? g_zg.sunw : NULL,
					    g_zg.seg.pass);
		g_zg.lkey_dirty = 0;
		g_zg.n.keys++;
	}
	HC_END(WL_HC_ZGXIKEY);
	/*
	 * the instance's world-view (build_draw's), the boxes' world x view x
	 * projection (body's)
	 */
	HC_BEGIN(WL_HC_ZGXIBOX);
	float wv[16], wvp[16];
	d3d8_zgx_wv(o->world, wv);
	const int boxes = g_cull || g_log;
	if (boxes) {
		float wm[16];
		for (int k = 0; k < 16; ++k)
			wm[k] = u2f(o->world[k]);
		float t[16];
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int k = 0; k < 4; ++k)
					a += wm[4 * r + k] *
					     g_zg.seg.view[4 * k + c];
				t[4 * r + c] = a;
			}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int k = 0; k < 4; ++k)
					a += t[4 * r + k] *
					     g_zg.seg.proj[4 * k + c];
				wvp[4 * r + c] = a;
			}
	}
	/*
	 * the model wholly inside the view (its box, every submesh's within
	 * it): no submesh's box tested (none is outside)
	 */
	const uint32_t zgen = gxzone_gen();
	int inside = boxes && zm->box_ok && zm->box_gen == zgen &&
		     box_inside(wvp, zm->box);
	g_zg.n.box_inside += inside != 0;
	float mbox[6] = { 0, 0, 0, 0, 0, 0 };
	int mbox_ok = boxes && !(zm->box_ok && zm->box_gen == zgen), mbox_n = 0;
	zg_class_forget();
	HC_END(WL_HC_ZGXIBOX);
	HC_DRAWN();
	HC_HIT_END(WL_HC_KIND_ZGXI);
	/*
	 * the submeshes (1017f053 .. 1017f3c9), in body's order. The hit
	 * clock's parts are siblings (none inside another; a fall ends the one
	 * it is in): zgx.rest is the submesh's own less them
	 */
	const uint32_t prim = zm->prim;
	v.blend_last = rd32(mgr + MGR_BLEND),
	v.ts_last = rd32(mgr + MGR_TWOSIDED);
	uint32_t k = 0, grp = grp0;
#define ZG_FALL(why, part)    \
	do {                  \
		HC_END(part); \
		fell = (why); \
		goto fall;    \
	} while (0)
	for (int32_t gi = 0; gi < ngroups; ++gi, grp += GROUP_SIZE) {
		RT_SAFEPOINT;
		uint32_t s = rd32(grp + 4);
		for (int32_t si = 0; si < (int32_t)rd32(grp);
		     ++si, s += SUB_SIZE, ++k) {
			RT_SAFEPOINT;
			HC_HIT_BEGIN(WL_HC_KIND_ZGX);
			unsigned int fell = ZF_N;
			const uint32_t tex_was = o->tex0, vb_was = o->vb;
			const uint8_t has_tex_was = o->has_tex,
				      has_vb_was = o->has_vb;
			/*
			 * (a make settled State to this draw's values: a fall
			 * then keeps them, the sequence's next)
			 */
			int made_k = 0;
			HC_BEGIN(WL_HC_ZGXWORDS);
			if (__builtin_expect(k >= zm->h.nsub, 0)) {
				/*
				 * (a group's count moved under the same groups
				 * array: the plan made again at the model's
				 * next instance)
				 */
				HC_END(WL_HC_ZGXWORDS);
				zgx_plans_drop(&g_zg.plans, &zm->h);
				fell = ZF_MANY;
				*at_k = k, v.o = *o, *v_out = v;
				HC_HIT_END(WL_HC_KIND_ZGX);
				zgx_count_fell(fell);
				return 0;
			}
			struct ZgSub *p = &zm->sub[k];
			if (__builtin_expect(!d3d8_zgx_live(), 0))
				ZG_FALL(ZF_ENTRY, WL_HC_ZGXWORDS);
			/* the submesh's words, against the plan's */
			const uint32_t texo = rd32(s + SUB_TEX),
				       vb = rd32(s + SUB_VB),
				       count = rd32(s + SUB_PRIMS);
			const int16_t blend16 = (int16_t)rd16(s + SUB_BLEND),
				      ts16 = (int16_t)rd16(s + SUB_TWOSIDED);
			if (__builtin_expect(p->s != s || p->texo != texo ||
						     p->vb != vb ||
						     p->count != count ||
						     p->blend != blend16 ||
						     p->ts != ts16,
					     0)) {
				p->s = s, p->texo = texo, p->vb = vb,
				p->count = count, p->blend = blend16,
				p->ts = ts16;
				p->iface = !texo ? 0 :
					   rd32(texo + 0x40) ?
						   rd32(texo + 0x40) :
						   rd32(texo + 0x44);
				p->gpu = NULL, p->dt = NULL, p->kind = 0,
				p->bk.ok = 0;
				p->owner = NULL;
				/*
				 * (the model's box made again at its next
				 * instance drawn whole)
				 */
				zm->box_ok = 0, mbox_ok = 0, inside = 0;
			} else if (texo) {
				const uint32_t iface =
					rd32(texo + 0x40) ? rd32(texo + 0x40) :
							    rd32(texo + 0x44);
				if (iface != p->iface)
					p->iface = iface, p->gpu = NULL,
					p->dt = NULL, p->kind = 0, p->bk.ok = 0;
			}
			HC_END(WL_HC_ZGXWORDS);
			++g_n.subs;
			++g_zg.n.subs;
			/*
			 * the gxzone entry: the plan's where the zone cache has
			 * built or dropped none since its lookup (the lookup's
			 * answer the same), else the lookup's
			 */
			HC_BEGIN(WL_HC_ZGXZONE);
			const struct GfxNative *x = NULL;
			if (vb) {
				if (__builtin_expect(
					    g_zg.market &&
						    d3d8_zgx_market_locked(vb),
					    0))
					ZG_FALL(ZF_BUFFER, WL_HC_ZGXZONE);
				/*
				 * (the generation now: a lookup of this
				 * instance's may have built an entry, and
				 * dropped others for its room)
				 */
				const uint32_t gen_now = gxzone_gen();
				if (p->owner && p->zgen == gen_now &&
				    (x = d3d8_zgx_zone_of(p->owner)) != NULL)
					g_zg.n.zone_plan++;
				else {
					x = d3d8_zgx_zone(vb, prim, count);
					p->owner = x ? x->owner : NULL,
					p->zgen = gxzone_gen();
					g_zg.n.zone_look++;
				}
			}
			HC_END(WL_HC_ZGXZONE);
			HC_BEGIN(WL_HC_ZGXBOX);
			if (inside && gxzone_gen() != zgen)
				/*
				 * (an entry built or dropped since the head:
				 * the model's box the cache's before)
				 */
				inside = 0, mbox_ok = 0;
			if (boxes && x && x->box) {
				++g_n.boxed;
				if (mbox_ok) {
					const float *b = x->box;
					if (!mbox_n++)
						memcpy(mbox, b, sizeof(mbox));
					else
						zg_box_merge(mbox, b);
				}
				if (inside) {
					g_zg.n.box_skip++;
					/*
					 * (the oracle: one skip in N tested
					 * anyway; outside would be the skip's
					 * error)
					 */
					if (__builtin_expect(
						    g_zg.dry_every != 0, 0) &&
					    (g_zg.n.box_skip %
					     (uint32_t)g_zg.dry_every) == 0)
						g_zg.n.dry_box++,
							g_zg.n.dry_box_bad +=
							box_outside(wvp,
								    x->box) !=
							0;
				} else if (box_outside(wvp, x->box)) {
					++g_n.outside,
						g_n.outside_prims += count;
					if (g_cull) {
						++g_n.culled;
						++g_zg.n.culled;
						HC_END(WL_HC_ZGXBOX);
						/*
						 * (not drawn: thrown, as
						 * before)
						 */
						HC_HIT_END(WL_HC_KIND_ZGX);
						continue;
					}
				}
			} else if (boxes && vb) {
				ZG_FALL(ZF_BUFFER, WL_HC_ZGXBOX);
			}
			HC_END(WL_HC_ZGXBOX);
			/*
			 * (the oracle: one plan's entry in N against the
			 * lookup's)
			 */
			if (__builtin_expect(g_zg.dry_every != 0, 0) && x &&
			    (g_zg.n.zone_plan + g_zg.n.zone_look) %
					    (uint32_t)g_zg.dry_every ==
				    0) {
				const void *own = x->owner;
				const struct GfxNative *y =
					d3d8_zgx_zone(vb, prim, count);
				g_zg.n.dry_zone++, g_zg.n.dry_zone_bad +=
						   !y || y->owner != own;
				x = y;
				if (!x) {
					fell = ZF_BUFFER;
					goto fall;
				}
			}
			/*
			 * body's setters' values at this draw (the guest's
			 * caches as body writes them)
			 */
			{
				const uint32_t blend =
					(uint32_t)(int32_t)blend16;
				if (blend != v.blend_last) {
					v.blend_last = blend;
					o->rs27 = blend ? 1 : 0,
					o->rs14 = blend ? 0 : 1,
					o->rs47 = zg_zbias(blend);
				}
				const uint32_t ts = (uint32_t)(int32_t)ts16;
				if (ts != v.ts_last)
					v.ts_last = ts, o->rs22 = ts	? 1 :
								  v.mir ? 2 :
									  3;
				if (__builtin_expect(blend && !g_zg.seg.fog,
						     0)) {
					fell = ZF_SPLIT;
					goto fall;
				}
			}
			if (!vb) {
				/*
				 * (body's "without a buffer": its states and
				 * texture set, no draw)
				 */
				wr32(mgr + MGR_BLEND, v.blend_last),
					wr32(mgr + MGR_TWOSIDED, v.ts_last);
				o->tex0 = p->iface;
				o->has_tex = 1;
				d3d8_zgx_owe_mark();
				++g_n.nodraw;
				++g_zg.n.nodraw;
				HC_HIT_END(WL_HC_KIND_ZGX);
				continue;
			}
			if (!x) {
				fell = ZF_BUFFER;
				goto fall;
			}
			/*
			 * the texture as a draw takes it (uploaded where
			 * written)
			 */
			HC_BEGIN(WL_HC_ZGXTEX);
			int refused = 0;
			void *gpu = p->iface ?
					    d3d8_zgx_tex(p->iface, &refused) :
					    NULL;
			if (__builtin_expect(refused, 0))
				ZG_FALL(ZF_TEXTURE, WL_HC_ZGXTEX);
			if (__builtin_expect(gpu != p->gpu || (gpu && !p->dt),
					     0)) {
				/*
				 * (the texture's device copy and kind, looked
				 * up with the pass's sampler for now: the
				 * recipe's set at the bind)
				 */
				static const uint32_t samp0[5] = { 1, 1, 2, 2,
								   0 };
				int ref2 = 0;
				p->gpu = gpu;
				p->dt = gpu ? gfx_gx_nui_texture(gpu, -1, samp0,
								 &p->kind,
								 &ref2) :
					      NULL;
				p->bk.ok = 0;
				/*
				 * (the device's stage 0 given another: bound
				 * again below)
				 */
				g_zg.held_tex = NULL;
				if (gpu && !p->dt)
					ZG_FALL(ZF_TEXTURE, WL_HC_ZGXTEX);
			}
			HC_END(WL_HC_ZGXTEX);
			/*
			 * the draw's values (what State is owed after it), in
			 * the owed block: a fall before the draw leaves them
			 * unmarked; State is settled from the block, so a fall
			 * puts the last drawn submesh's texture and stream back
			 * first
			 */
			struct D3d8ZgxOwe *const at_p = o;
			o->tex0 = p->iface, o->has_tex = 1, o->vb = vb,
			o->has_vb = 1;
#define at (*at_p)
			/* the light set and the recipe */
			const int lit = g_zg.seg.lit;
			const int market = g_zg.market && prim == 5;
			/*
			 * the class: the instance's matrices for this z bias
			 * (its eye form where lit)
			 */
			HC_BEGIN(WL_HC_ZGXCLASS);
			uint32_t cser = 0;
			const WlD3d8ZgxClass *c =
				zg_class(inst, wv, at.rs47, lit, &cser);
			if (!c)
				ZG_FALL(ZF_CLASS, WL_HC_ZGXCLASS);
			HC_END(WL_HC_ZGXCLASS);
			HC_BEGIN(WL_HC_ZGXSET);
			struct ZgSet *set = NULL;
			if (lit) {
				set = (struct ZgSet *)g_zg.held_set;
				if (!set || set->key != g_zg.lkey ||
				    (!set->m.inst && set->m.eye != c->eye) ||
				    (set->m.inst &&
				     (set->owner != x->owner ||
				      !zg_world_hash_eq(set->world,
							o->world))) ||
				    (set->m.market_why &&
				     set->zgen != gxzone_gen()) ||
				    (set->m.used_range &&
				     (memcmp(x->crange, set->m.c_lo, 12) ||
				      memcmp(x->crange + 3, set->m.c_hi, 12)) &&
				     !(set->m.half_fast &&
				       wl_d3d8_zgx_half_holds(
					       x->crange, x->crange + 3,
					       set->m.lh_b, set->m.lh_a))))
					set = zg_set_find_x(g_zg.lkey, x,
							    o->world, c->eye,
							    1);
				else
					/* (the clock's mark) */
					g_zg.n.set_hits++, set->ref = 1,
							   set->frame = g_frame;
			}
			HC_END(WL_HC_ZGXSET);
			struct ZgKey key;
			memset(&key, 0, sizeof(key));
			key.pass = g_zg.seg.pass, key.rs27 = at.rs27,
			key.rs14 = at.rs14, key.rs22 = at.rs22,
			key.rs15 = at.rs15;
			key.addru = at.addru, key.addrv = at.addrv,
			key.rs143 = nz ? 1 : 0,
			key.tex_kind = gpu ? p->kind : 0;
			key.zbias = at.rs47;
			/*
			 * a light set not kept made alone, by the device's
			 * light step, where a recipe of the draw's key and the
			 * new set's flags is kept (a make of the same key
			 * passed every refusal before the light step); else, or
			 * no such recipe, made whole
			 */
			if (__builtin_expect(lit && !set, 0)) {
				struct ZgKey k2 = key;
				k2.flags = 8u;
				if (gxn_cache_count(g_zg.recipes)) {
					WlD3d8ZgxMat lm;
					HC_BEGIN(WL_HC_ZGXLMAKE);
					memset(&lm, 0, sizeof(lm));
					const unsigned int w = d3d8_zgx_lmake(
						&at, prim, count, wv, &lm);
					/*
					 * (State perhaps settled to this draw's
					 * values: a fall keeps them, as a
					 * make's)
					 */
					made_k = 1;
					g_zg.n.lmade++;
					if (w == WL_D3D8_ZGX_COLORS ||
					    (w == WL_D3D8_ZGX_CPULIT &&
					     !(market &&
					       zg_market_why(lm.market_why)))) {
						/*
						 * (the processor's lights: the
						 * make's own verdict, which its
						 * earlier steps never turn into
						 * another fall)
						 */
						g_zg.n.lmade_why[w]++;
						g_zg.n.made_why[w]++;
						ZG_FALL(ZF_MADE,
							WL_HC_ZGXLMAKE);
					}
					if (!w) {
						k2.flags = zg_set_flags(&lm);
						if (gxn_cache_find(g_zg.recipes,
								   &k2))
							set = zg_set_for(
								x, o->world,
								&lm, 0);
						else
							g_zg.n.lmade_whole++;
					} else
						g_zg.n.lmade_why[zg_why(w)]++;
					HC_END(WL_HC_ZGXLMAKE);
				}
			}
			HC_BEGIN(WL_HC_ZGXREC);
			struct ZgRec *rec = NULL;
			if (!lit || set) {
				key.flags = set ? zg_set_flags(&set->m) : 0u;
				rec = (struct ZgRec *)gxn_cache_find(
					g_zg.recipes, &key);
			}
			HC_END(WL_HC_ZGXREC);
			if (__builtin_expect(!rec || (lit && !set), 0)) {
				/*
				 * cold: State settled to this draw's values,
				 * the draw built, the device's derivation
				 */
				WlD3d8ZgxMat m;
				HC_BEGIN(WL_HC_ZGXMAKE);
				/*
				 * no recipe and none can be kept (its chunk
				 * refused for MEM2's room): the old way, before
				 * the make
				 */
				if (!rec && gxn_cache_need(g_zg.recipes) &&
				    !zgx_room_ok(
					    gxn_cache_need(g_zg.recipes))) {
					g_zg.n.rec_refused++;
					ZG_FALL(ZF_ROOM, WL_HC_ZGXMAKE);
				}
				const unsigned int w = d3d8_zgx_make(
					&at, prim, count, &m, market);
				made_k = 1;
				/*
				 * (the device's stage 0 given the draw's: bound
				 * again below)
				 */
				g_zg.held_tex = NULL;
				/*
				 * (the device given the draw's view
				 * and projection)
				 */
				g_zg.env_dirty = 1;
				if (w) {
					g_zg.n.made_why[zg_why(w)]++;
					ZG_FALL(ZF_MADE, WL_HC_ZGXMAKE);
				}
				if (lit) {
					set = zg_set_for(x, o->world, &m, 1);
					key.flags = zg_set_flags(&m);
				}
				rec = (struct ZgRec *)gxn_cache_find(
					g_zg.recipes, &key);
				if (!rec) {
					int emptied = 0;
					rec = (struct ZgRec *)gxn_cache_add(
						g_zg.recipes, &key, &emptied);
					if (__builtin_expect(!rec, 0)) {
						/*
						 * (its chunk refused for room
						 * or not had: the old way from
						 * this submesh, State settled
						 * as the make left it)
						 */
						g_zg.n.rec_refused++;
						ZG_FALL(ZF_ROOM, WL_HC_ZGXMAKE);
					}
					zg_rec_of(&m, rec);
					gxn_recipe_seal(&rec->gxn);
					if (emptied)
						gxn_unknown();
					g_zg.n.rec_made++;
				}
				/*
				 * (the device's texture looked up again under
				 * the derivation's state)
				 */
				p->dt = NULL;
				int ref2 = 0;
				p->dt = gpu ? gfx_gx_nui_texture(gpu, -1,
								 rec->sampler,
								 &p->kind,
								 &ref2) :
					      NULL;
				p->bk.ok = 0;
				g_zg.held_tex = NULL;
				if (gpu && !p->dt)
					ZG_FALL(ZF_TEXTURE, WL_HC_ZGXMAKE);
				HC_END(WL_HC_ZGXMAKE);
			} else
				g_zg.n.rec_hits++;
			/* the gxzone list of the recipe's layout */
			HC_BEGIN(WL_HC_ZGXLIST);
			const unsigned int market_why =
				set ? set->m.market_why : 0;
			const WlGxDirectList *gl =
				gfx_gx_zgx_list(x, rec->tag, market_why != 0);
			if (__builtin_expect(!gl, 0))
				ZG_FALL(ZF_LIST, WL_HC_ZGXLIST);
			HC_END(WL_HC_ZGXLIST);
			/*
			 * ---- GX: the recipe, the texture, the matrices, the
			 * lights, the fog, the list (all of it again where
			 * another layer wrote GX since the last native draw: a
			 * texture lookup's forget, a make's)
			 */
			HC_BEGIN(WL_HC_ZGXAPPLY);
			if (__builtin_expect(wl_gx_shadow_epoch() != g_zg.epoch,
					     0)) {
				gxn_unknown();
				g_zg.held_tex = NULL, g_zg.held_set = NULL,
				g_zg.held_cls = 0, g_zg.held_fog_ok = 0,
				g_zg.held_nrm_ok = 0;
			}
			gxn_apply(&rec->gxn);
			HC_END(WL_HC_ZGXAPPLY);
			HC_BEGIN(WL_HC_ZGXBIND);
			if (rec->has_tex) {
				const uint8_t bits =
					(uint8_t)(rec->bind | rec->bind_alpha
								      << 4);
				if (p->dt != g_zg.held_tex ||
				    memcmp(g_zg.held_samp, rec->sampler,
					   sizeof(rec->sampler)) ||
				    g_zg.held_bind != bits) {
					/*
					 * the plan's bind where it was made for
					 * these sampler words and map bits: the
					 * touch, then the binds with the kept
					 * states and sampler
					 * (wl_d3d8_zgx_bind_send), the stage-0
					 * lookup left out; else the lookup and
					 * the bind, kept
					 */
					if ((g_zg.cuts & ZC_BIND) && p->bk.ok &&
					    p->bk.t == p->dt &&
					    p->bk_bits == bits &&
					    !memcmp(p->bk_samp, rec->sampler,
						    sizeof(p->bk_samp)) &&
					    wl_d3d8_zgx_bind_send(g_zg.dev,
								  &p->bk))
						g_zg.n.binds_kept++;
					else {
						g_zg.n.binds_kept_refused +=
							(g_zg.cuts & ZC_BIND) &&
							p->bk.ok;
						int ref2 = 0;
						uint8_t kind = 0;
						void *dt = gfx_gx_nui_texture(
							p->gpu, -1,
							rec->sampler, &kind,
							&ref2);
						if (!dt || dt != p->dt)
							ZG_FALL(ZF_TEXTURE,
								WL_HC_ZGXBIND);
						wl_d3d8_nui_bind(
							g_zg.dev, dt, rec->bind,
							rec->bind_alpha);
						zg_bind_keep(p, dt, rec, bits);
					}
					g_zg.held_tex = p->dt,
					memcpy(g_zg.held_samp, rec->sampler,
					       sizeof(rec->sampler));
					g_zg.held_bind = bits;
					g_zg.n.binds++;
				} else if (!wl_d3d8_zgx_touch(g_zg.dev,
							      p->dt)) {
					/*
					 * (written since, or another copy:
					 * looked up again)
					 */
					int ref2 = 0;
					uint8_t kind = 0;
					void *dt = gfx_gx_nui_texture(
						p->gpu, -1, rec->sampler, &kind,
						&ref2);
					if (!dt || kind != p->kind)
						ZG_FALL(ZF_TEXTURE,
							WL_HC_ZGXBIND);
					p->dt = dt;
					wl_d3d8_nui_bind(g_zg.dev, dt,
							 rec->bind,
							 rec->bind_alpha);
					p->bk.ok = 0;
					zg_bind_keep(p, dt, rec,
						     g_zg.held_bind);
					g_zg.held_tex = dt;
					g_zg.n.binds++;
				} else
					g_zg.n.touches++;
			}
			HC_END(WL_HC_ZGXBIND);
			HC_BEGIN(WL_HC_ZGXXF);
			const int eye = lit && rec->eye && !c->ortho;
			if (g_zg.held_cls != cser || g_zg.held_eye != eye) {
				wl_gx_direct_position_matrix(
					eye ? (const float (*)[4])c->pos_e :
					      (const float (*)[4])c->pos);
				wl_gx_direct_projection(
					eye ? (const float (*)[4])c->proj_e :
					      (const float (*)[4])c->proj,
					c->ortho);
				g_zg.held_cls = cser;
				g_zg.held_eye = eye;
				g_zg.n.xf++;
			}
			HC_END(WL_HC_ZGXXF);
			HC_BEGIN(WL_HC_ZGXLIGHTS);
			if (lit) {
				if (g_zg.held_set != set ||
				    g_zg.held_lcls != cser) {
					/*
					 * the held set's light where only the
					 * class moved: its normal rows (the
					 * send's own call) loaded alone where
					 * they differ from the ones GX holds,
					 * else nothing; another set (or none
					 * held): the light whole
					 */
					zg_lights_send(set, c, rec);
					g_zg.held_set = set,
					g_zg.held_lcls = cser;
				}
				if (!set->m.vtx_material)
					wl_gx_direct_material(0,
							      set->m.material);
			}
			HC_END(WL_HC_ZGXLIGHTS);
			HC_BEGIN(WL_HC_ZGXFOG);
			{
				WlGxDirectFog f;
				const WlGxDirectFog *fp = NULL;
				if (rec->fog_type) {
					WlD3d8ZgxMat fm;
					fm.fog_type = rec->fog_type;
					wl_d3d8_zgx_fog(&fm, c, g_zg.fogv[0],
							g_zg.fogv[1],
							g_zg.fogv[2],
							d3d8_zgx_fog_color(),
							&f);
					fp = &f;
				}
				if (!g_zg.held_fog_ok ||
				    (fp ? memcmp(&g_zg.held_fog, fp,
						 sizeof(f)) :
					  g_zg.held_fog.type != 0)) {
					wl_d3d8_zgx_fog_set(fp);
					if (fp)
						g_zg.held_fog = f;
					else
						memset(&g_zg.held_fog, 0,
						       sizeof(g_zg.held_fog));
					g_zg.held_fog_ok = 1;
					g_zg.n.fogs++;
				}
			}
			HC_END(WL_HC_ZGXFOG);
			HC_BEGIN(WL_HC_ZGXCALL);
			if (!((g_zg.cuts & ZC_CALL) ?
				      wl_gx_direct_list_call_zgx(gl) :
				      wl_gx_direct_list_call(gl)))
				ZG_FALL(ZF_LIST, WL_HC_ZGXCALL);
			HC_END(WL_HC_ZGXCALL);
			HC_DRAWN();
			HC_BEGIN(WL_HC_ZGXBOOKS);
			g_zg.epoch = wl_gx_shadow_epoch();
			wl_d3d8_zgx_counts(g_zg.dev, 1,
					   market_why ? count + 2 :
							gl->vertices);
			d3d8_zgx_half(rec->half && !market_why);
			if (__builtin_expect(market_why != 0, 0)) {
				wl_d3d8_zgx_market_committed(g_zg.dev);
				g_zg.n.market_point +=
					market_why == WL_D3D8_FFWHY_POINT_ATTEN;
				g_zg.n.market_bright +=
					market_why ==
					WL_D3D8_FFWHY_BRIGHT_INEXACT;
				g_zg.n.market_refs += count + 2;
			}
			/*
			 * the guest's caches and counters, State owed, the
			 * books
			 */
			wr32(mgr + MGR_BLEND, v.blend_last),
				wr32(mgr + MGR_TWOSIDED, v.ts_last);
			d3d8_zgx_owe_mark();
			d3d8_zgx_book((uint8_t)(v.blend_last != 0),
				      !count	? 0 :
				      prim == 4 ? 3 * count :
						  count + 2,
				      lit);
			++g_n.draws;
			++g_zg.n.draws;
			wr32(mgr + MGR_DRAWS, rd32(mgr + MGR_DRAWS) + 1);
			wr32(mgr + MGR_PRIMS, rd32(mgr + MGR_PRIMS) + count);
			HC_END(WL_HC_ZGXBOOKS);
			/*
			 * (the oracle's second leg: this draw's recipe and set
			 * made again whole from State settled at it, compared:
			 * the light set's every field a send reads, its normal
			 * matrix the instance's at the send
			 * (wl_d3d8_zgx_lights) and so not the set's)
			 */
			if (__builtin_expect(g_zg.dry_every != 0, 0) &&
			    ++g_zg.dry_tick >= (uint32_t)g_zg.dry_every) {
				g_zg.dry_tick = 0;
				WlD3d8ZgxMat m2;
				g_zg.env_dirty = 1;
				if (!d3d8_zgx_make(&at, prim, count, &m2,
						   market)) {
					struct ZgRec r2;
					zg_rec_of(&m2, &r2);
					r2.gxn.tev_id = rec->gxn.tev_id;
					g_zg.n.rdry++;
					const char *what =
						memcmp(&r2.gxn.tev,
						       &rec->gxn.tev,
						       sizeof(r2.gxn.tev)) ?
							"the program" :
						memcmp(&r2.gxn.px, &rec->gxn.px,
						       sizeof(r2.gxn.px)) ?
							"the raster" :
						memcmp(&r2.gxn.layout,
						       &rec->gxn.layout,
						       sizeof(r2.gxn.layout)) ?
							"the layout" :
						memcmp(&r2, rec, sizeof(r2)) ?
							"the tag, sampler or fog" :
							NULL;
					if (!what && lit)
						what = zg_lset_diff(&m2, set);
					if (what && !g_zg.n.rdry_bad++)
						zg_dry_note(model, k, what);
				} else if (market_why) {
					g_zg.n.rdry++;
					if (!g_zg.n.rdry_bad++)
						zg_dry_note(model, k, NULL);
				}
				g_zg.held_tex = NULL;
			}
			HC_HIT_END(WL_HC_KIND_ZGX);
			continue;
#undef at
fall:
			HC_HIT_END(WL_HC_KIND_ZGX);
			zgx_count_fell(fell);
			/*
			 * the guest's caches as body's loop has them at this
			 * submesh's start; State owed the sequence so far (the
			 * block's texture and stream the last drawn one's again
			 * where this one's were written in)
			 */
			if (!made_k)
				o->tex0 = tex_was, o->vb = vb_was,
				o->has_tex = has_tex_was,
				o->has_vb = has_vb_was;
			*at_k = k;
			v.o = *o;
			*v_out = v;
			return 0;
		}
	}
#undef ZG_FALL
	/*
	 * (the model's box: every submesh with a buffer boxed, at an instance
	 * drawn whole)
	 */
	if (mbox_ok && mbox_n && gxzone_gen() == zgen)
		memcpy(zm->box, mbox, sizeof(zm->box)), zm->box_gen = zgen,
							zm->box_ok = 1;
	*at_k = k;
	v.o = *o;
	*v_out = v;
	g_zg.n.inst++;
	return 1;
}

/*
 * body's submesh loop from submesh `from` on, State as body's sequence holds it
 * there (the segment closed: its owed values settled), the guest's caches as
 * the native way left them (the same as body's)
 */
struct ZgTuple {
	/* flag 0 drawn, 1 culled, 2 without a buffer */
	uint32_t k, s, flag, prim, count;
	struct D3d8ZgxTuple t;
};
static struct {
	struct ZgTuple a[ZGX_SUBS + 8], b[ZGX_SUBS + 8];
	uint32_t na, nb;
	/*
	 * (the oracle's: a the native way's decisions, b body's, the heap's at
	 * the first)
	 */
} *g_zt;
static void zg_tuple_b(uint32_t mgr, uint32_t k, uint32_t s, uint32_t flag,
		       uint32_t prim, uint32_t count)
{
	if (!g_zt || g_zt->nb >= ZGX_SUBS + 8)
		return;
	struct ZgTuple *t = &g_zt->b[g_zt->nb++];
	memset(t, 0, sizeof(*t));
	t->k = k;
	t->s = s;
	t->flag = flag;
	if (flag == 1)
		return;
	t->prim = flag ? 0 : prim;
	t->count = flag ? 0 : count;
	d3d8_zgx_tuple(&t->t, rd32(mgr + MGR_SLOT_SUN),
		       rd32(mgr + MGR_SECOND) ? rd32(mgr + MGR_SLOT_SUN2) :
						~0u);
	if (flag == 2) {
		const uint32_t tex0 = t->t.tex0;
		memset(&t->t, 0, sizeof(t->t));
		t->t.tex0 = tex0;
	}
}
static void zg_tail_x(uint32_t mgr, uint32_t inst, uint32_t model,
		      uint32_t from, const struct ZgVals *v, int log);
static void zg_tail(uint32_t mgr, uint32_t inst, uint32_t model, uint32_t from,
		    const struct ZgVals *v)
{
	zg_tail_x(mgr, inst, model, from, v, 0);
}
static void zg_tail_x(uint32_t mgr, uint32_t inst, uint32_t model,
		      uint32_t from, const struct ZgVals *v, int log)
{
	(void)inst;
	const uint32_t stride = rd32(model + MODEL_STRIDE),
		       prim = rd32(model + MODEL_PRIM);
	const int32_t ngroups = (int32_t)rd32(model + MODEL_NGROUPS);
	uint32_t grp = rd32(model + MODEL_GROUPS), k = 0;
	float wvp[16];
	const int boxes = g_cull || g_log;
	if (boxes) {
		uint32_t vw[16], pw[16];
		d3d8_host_get_transform(2, vw);
		d3d8_host_get_transform(3, pw);
		float wm[16], vm[16], pm[16], wv[16];
		for (int i = 0; i < 16; ++i)
			wm[i] = u2f(v->o.world[i]), vm[i] = u2f(vw[i]),
			pm[i] = u2f(pw[i]);
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int j = 0; j < 4; ++j)
					a += wm[4 * r + j] * vm[4 * j + c];
				wv[4 * r + c] = a;
			}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int j = 0; j < 4; ++j)
					a += wv[4 * r + j] * pm[4 * j + c];
				wvp[4 * r + c] = a;
			}
	}
	/*
	 * body's own draw for each submesh: the packet runtime's ways where
	 * they are on (the model's record by its address, the submesh's slot by
	 * the running index), its trims (the sun once a body, zonecull's box
	 * memo), else the zone4 draw; the whole path where neither takes it.
	 * The rest of a lent instance does not go to the zone4 draw, which the
	 * ways' runtime refuses.
	 */
	const int ways = d3d8_zone4_ways_on();
	const int trims = ways && d3d8_zone4_pkt_get() == 2;
	struct ZpModel *zm = NULL;
	if (ways && ngroups > 0) {
		zm = d3d8_zone4_model_find(model, grp, (uint32_t)ngroups);
		if (!zm) {
			uint32_t nsub = 0, g = grp;
			for (int32_t gi = 0; gi < ngroups;
			     ++gi, g += GROUP_SIZE)
				nsub += rd32(g);
			zm = d3d8_zone4_model_make(model, grp,
						   (uint32_t)ngroups, nsub,
						   gxroom_low());
		}
	}
	for (int32_t gi = 0; gi < ngroups; ++gi, grp += GROUP_SIZE) {
		uint32_t s = rd32(grp + 4);
		for (int32_t si = 0; si < (int32_t)rd32(grp);
		     ++si, s += SUB_SIZE, ++k) {
			if (k < from)
				continue;
			RT_SAFEPOINT;
			/* (the fallen submesh counted by the native loop) */
			if (k > from)
				++g_n.subs;
			if (boxes) {
				float box[6];
				const uint32_t bvb = rd32(s + SUB_VB);
				if (trims ? box_once(s, bvb, prim,
						     rd32(s + SUB_PRIMS), box) :
					    box_of(bvb, prim,
						   rd32(s + SUB_PRIMS), box)) {
					++g_n.boxed;
					if (box_outside(wvp, box)) {
						++g_n.outside,
							g_n.outside_prims +=
							rd32(s + SUB_PRIMS);
						if (g_cull) {
							++g_n.culled;
							if (log)
								zg_tuple_b(mgr,
									   k, s,
									   1,
									   prim,
									   0);
							continue;
						}
					}
				}
			}
			if (trims)
				set_light_once(rd32(mgr + MGR_SLOT_SUN),
					       FFXI_ZONE_SUN_COPY);
			else
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  FFXI_ZONE_SUN_COPY);
			uint32_t blend =
				(uint32_t)(int32_t)(int16_t)rd16(s + SUB_BLEND);
			if (blend != rd32(mgr + MGR_BLEND)) {
				wr32(mgr + MGR_BLEND, blend);
				d3d8_host_rs(27, blend ? 1 : 0);
				d3d8_host_rs(14, blend ? 0 : 1);
				d3d8_host_rs(
					47,
					rd32(blend ? FFXI_SCENE_ZBIAS_BLEND :
						     FFXI_SCENE_ZBIAS_OPAQUE));
			}
			uint32_t ts = (uint32_t)(int32_t)(int16_t)rd16(
				s + SUB_TWOSIDED);
			if (ts != rd32(mgr + MGR_TWOSIDED)) {
				wr32(mgr + MGR_TWOSIDED, ts);
				d3d8_host_rs(22, ts			? 1 :
						 rd32(mgr + MGR_MIRROR) ? 2 :
									  3);
			}
			uint32_t texo = rd32(s + SUB_TEX), iface = 0;
			if (texo)
				iface = rd32(texo + 0x40) ? rd32(texo + 0x40) :
							    rd32(texo + 0x44);
			d3d8_host_texture(0, iface);
			uint32_t vb = rd32(s + SUB_VB);
			if (!vb) {
				++g_n.nodraw;
				++g_zg.n.tail_nodraw;
				if (log)
					zg_tuple_b(mgr, k, s, 2, prim, 0);
				continue;
			}
			d3d8_host_stream(0, vb, stride);
			uint32_t count = rd32(s + SUB_PRIMS);
			if (log)
				zg_tuple_b(mgr, k, s, 0, prim, count);
			if (!(ways ? d3d8_host_zone4_way(prim, count, zm, k) :
				     d3d8_host_zone4_draw(prim, count))) {
				HC_BEGIN(WL_HC_ZGXTDEV);
				dev_draw(prim, 0, count);
				HC_END(WL_HC_ZGXTDEV);
				++g_zg.n.tail_whole;
			} else {
				++g_n.draws;
				++g_zg.n.tail_ways;
			}
			wr32(mgr + MGR_DRAWS, rd32(mgr + MGR_DRAWS) + 1);
			wr32(mgr + MGR_PRIMS, rd32(mgr + MGR_PRIMS) + count);
		}
	}
	/*
	 * (body's: the submeshes counted are not the record's, another model at
	 * the address: the record made again)
	 */
	if (zm && k != zm->nsub)
		zp_model_forget(zm);
}

/*
 * the oracle (FFXI_GX_ZONEGX_DRY=N with the switch off)
 * One
 * instance in N: body's code (its head, a copy of body's lines, and its loop,
 * zg_tail's, which draws as the d3d8 path's whole path) with a tuple logged a
 * draw from State after its stream's store; then the native way's decision of
 * the same instance from the guest's caches and State as they were before it
 * (nothing written): its own values a draw, the states the instance's head
 * stores (the same lines both ways) from State after body. Compared exactly.
 */
static void zg_body_head(uint32_t mgr, uint32_t inst, uint32_t list, int moving,
			 uint32_t esp)
{
	const uint32_t dev = rd32(FFXI_SCENE_DEV);
	wf_frame(dev);
	wr32(mgr + MGR_PICKS, rd32(mgr + MGR_PICKS) + 1);
	for (uint32_t k = 0; k < 4; ++k) {
		uint32_t h = rd32(inst + INST_LIGHTS + 4 * k);
		if (h == rd32(mgr + MGR_HANDLES + 4 * k))
			continue;
		wr32(mgr + MGR_HANDLES + 4 * k, h);
		uint32_t slot = rd32(mgr + MGR_SLOT_POINT + 4 * k);
		if (!h) {
			d3d8_host_light_enable(slot, 0);
			wr32(mgr + MGR_LIGHTPTR + 4 * k, 0);
			continue;
		}
		uint32_t e = rd32(list + 0x4c * h - 0x48);
		if (!e || !rd32(e + 8) || rd8(e) == 'c')
			continue;
		wr32(mgr + MGR_LIGHTPTR + 4 * k, e + 8);
		d3d8_host_light_enable(slot, 1);
		set_light(slot, e + 8);
	}
	d3d8_host_vs(0x152);
	if (rd32(mgr + MGR_PSPATH) == 1)
		d3d8_host_ps(0);
	if (rd32(mgr + MGR_VSPATH) != 0) {
		wr32(mgr + MGR_VSPATH, 0);
		wr32(mgr + MGR_ENV, 0xffffffffu);
	}
	uint32_t env = rd32(inst + INST_ENV);
	if (env != rd32(mgr + MGR_ENV)) {
		wr32(mgr + MGR_ENV, env);
		if (env) {
			guest_thiscall(FFXI_SCENE_FOG, env, 4,
				       (uint32_t[]){ mgr + MGR_FOGCOL,
						     mgr + MGR_FOGEND,
						     mgr + MGR_FOGSTART, 0 });
			d3d8_host_rs(34, rd32(mgr + MGR_FOGCOL));
			if (rd32(mgr + MGR_SECOND)) {
				guest_thiscall(FFXI_SCENE_SUN_PAIR, env, 2,
					       (uint32_t[]){ mgr + MGR_SUN,
							     mgr + MGR_SUN2 });
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  mgr + MGR_SUN);
				set_light(rd32(mgr + MGR_SLOT_SUN2),
					  mgr + MGR_SUN2);
			} else {
				guest_thiscall(FFXI_SCENE_SUN, env, 2,
					       (uint32_t[]){ mgr + MGR_SUN,
							     0 });
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  mgr + MGR_SUN);
			}
			copy_guest(FFXI_ZONE_SUN_COPY, mgr + MGR_SUN,
				   SUN_BYTES);
			guest_thiscall(FFXI_SCENE_AMBIENT, env, 2,
				       (uint32_t[]){ mgr + MGR_AMBIENT, 0 });
			d3d8_host_rs(139, rd32(mgr + MGR_AMBIENT));
			d3d8_host_rs(36, rd32(mgr + MGR_FOGSTART));
			d3d8_host_rs(37, rd32(mgr + MGR_FOGEND));
		} else {
			set_light(rd32(mgr + MGR_SLOT_SUN), mgr + MGR_DEF_SUN);
			copy_guest(FFXI_ZONE_SUN_COPY, mgr + MGR_DEF_SUN,
				   SUN_BYTES);
			if (rd32(mgr + MGR_SECOND))
				set_light(rd32(mgr + MGR_SLOT_SUN2),
					  mgr + MGR_DEF_SUN2);
			d3d8_host_rs(139, rd32(mgr + MGR_DEF_AMBIENT));
			d3d8_host_rs(36, rd32(mgr + MGR_DEF_FOGSTART));
			d3d8_host_rs(37, rd32(mgr + MGR_DEF_FOGEND));
			d3d8_host_rs(34, rd32(mgr + MGR_DEF_FOGCOL));
		}
	}
	{
		uint32_t src = moving ? esp + STACK_PRODUCT : inst + INST_WORLD,
			 w[16];
		for (uint32_t k = 0; k < 16; ++k)
			w[k] = rd32(src + 4 * k);
		if (dev)
			for (uint32_t k = 0; k < 16; ++k)
				wr32(dev + DEV_WORLD + 4 * k, w[k]);
		d3d8_host_transform(0x100, w);
	}
	uint32_t nz = rd8(inst + INST_NORMALIZE);
	if (rd32(mgr + MGR_NORMALIZE) != nz) {
		wr32(mgr + MGR_NORMALIZE, nz);
		d3d8_host_rs(143, nz ? 1 : 0);
	}
	uint32_t mir = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MIRRORED);
	if (rd32(mgr + MGR_MIRROR) != mir) {
		wr32(mgr + MGR_MIRROR, mir);
		d3d8_host_rs(22, mir ? 2 : 3);
		wr32(mgr + MGR_TWOSIDED, 0);
	}
	uint32_t mode = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MODE);
	if (rd32(mgr + MGR_MODE) != mode) {
		wr32(mgr + MGR_MODE, mode);
		if (mode <= 2) {
			uint32_t addr = mode == 2 ? 3 : 1;
			d3d8_host_rs(15, mode == 1);
			d3d8_host_tss(0, 13, addr);
			d3d8_host_tss(0, 14, addr);
		}
	}
}

static const char *zg_tuple_field(const struct ZgTuple *x,
				  const struct ZgTuple *y)
{
#define ZGF(f, name)                                    \
	do {                                            \
		if (memcmp(&x->f, &y->f, sizeof(x->f))) \
			return name;                    \
	} while (0)
	ZGF(k, "the submesh's index");
	ZGF(s, "the submesh");
	ZGF(flag, "drawn, culled or without a buffer");
	ZGF(prim, "the primitive");
	ZGF(count, "the count");
	ZGF(t.rs27, "ALPHABLENDENABLE");
	ZGF(t.rs14, "ZWRITEENABLE");
	ZGF(t.rs47, "ZBIAS");
	ZGF(t.rs22, "CULLMODE");
	ZGF(t.rs15, "ALPHATESTENABLE");
	ZGF(t.rs143, "NORMALIZENORMALS");
	ZGF(t.addru, "ADDRESSU");
	ZGF(t.addrv, "ADDRESSV");
	ZGF(t.vs, "the vertex shader");
	ZGF(t.ps, "the pixel shader");
	ZGF(t.tex0, "stage 0's texture");
	ZGF(t.vb, "stream 0");
	ZGF(t.stride, "its stride");
	ZGF(t.on, "the lights' enables");
	ZGF(t.sun, "the sun");
	ZGF(t.sun2, "the second light");
	ZGF(t.ambient, "AMBIENT");
	ZGF(t.fogcol, "FOGCOLOR");
	ZGF(t.fogstart, "FOGSTART");
	ZGF(t.fogend, "FOGEND");
	ZGF(t.world, "WORLD");
#undef ZGF
	return NULL;
}

static int zg_dry(uint32_t mgr, uint32_t inst, uint32_t model, uint32_t list,
		  int moving, uint32_t esp)
{
	if (++g_zg.dry_tick < (uint32_t)g_zg.dry_every)
		return 0;
	const int32_t ngroups = (int32_t)rd32(model + MODEL_NGROUPS);
	const uint32_t stride = rd32(model + MODEL_STRIDE),
		       prim = rd32(model + MODEL_PRIM),
		       grp0 = rd32(model + MODEL_GROUPS);
	uint32_t nsub = 0;
	for (int32_t gi = 0, g = (int32_t)grp0; gi < ngroups;
	     ++gi, g += GROUP_SIZE)
		nsub += rd32((uint32_t)g);
	if (stride != 36 || (prim != 4 && prim != 5) || nsub > ZGX_SUBS)
		return 0;
	if (!g_zt && !(g_zt = calloc(1, sizeof(*g_zt))))
		return 0;
	g_zg.dry_tick = 0;
	/* the caches and State before body */
	struct ZgVals v;
	d3d8_zgx_owed(&v.o);
	const uint32_t blend0 = rd32(mgr + MGR_BLEND),
		       ts0 = rd32(mgr + MGR_TWOSIDED),
		       mir0 = rd32(mgr + MGR_MIRROR),
		       mode0 = rd32(mgr + MGR_MODE);
	/* body's: drawn as the d3d8 path's, logged */
	g_zt->na = g_zt->nb = 0;
	gxworld_in_body = 1;
	zg_body_head(mgr, inst, list, moving, esp);
	{
		struct ZgVals bv;
		memset(&bv, 0, sizeof(bv));
		const uint32_t src = moving ? esp + STACK_PRODUCT :
					      inst + INST_WORLD;
		for (uint32_t k = 0; k < 16; ++k)
			bv.o.world[k] = rd32(src + 4 * k);
		zg_tail_x(mgr, inst, model, 0, &bv, 1);
	}
	gxworld_in_body = 0;
	/* the native way's decision from before */
	const uint32_t src = moving ? esp + STACK_PRODUCT : inst + INST_WORLD;
	for (uint32_t k = 0; k < 16; ++k)
		v.o.world[k] = rd32(src + 4 * k);
	v.mir = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MIRRORED);
	v.ts_last = ts0;
	v.blend_last = blend0;
	if (mir0 != v.mir) {
		v.o.rs22 = v.mir ? 2 : 3;
		v.ts_last = 0;
	}
	const uint32_t mode =
		(uint32_t)(int32_t)(int16_t)rd16(inst + INST_MODE);
	if (mode0 != mode && mode <= 2) {
		v.o.rs15 = mode == 1;
		v.o.addru = v.o.addrv = mode == 2 ? 3 : 1;
	}
	struct D3d8ZgxTuple base;
	d3d8_zgx_tuple(&base, rd32(mgr + MGR_SLOT_SUN),
		       rd32(mgr + MGR_SECOND) ? rd32(mgr + MGR_SLOT_SUN2) :
						~0u);
	uint32_t sunw[26];
	const int sun_has = light_words(FFXI_ZONE_SUN_COPY, sunw);
	float wvp[16];
	const int boxes = g_cull || g_log;
	if (boxes) {
		uint32_t vw[16], pw[16];
		d3d8_host_get_transform(2, vw);
		d3d8_host_get_transform(3, pw);
		float wm[16], t[16];
		for (int k = 0; k < 16; ++k)
			wm[k] = u2f(v.o.world[k]);
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int j = 0; j < 4; ++j)
					a += wm[4 * r + j] * u2f(vw[4 * j + c]);
				t[4 * r + c] = a;
			}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;
				for (int j = 0; j < 4; ++j)
					a += t[4 * r + j] * u2f(pw[4 * j + c]);
				wvp[4 * r + c] = a;
			}
	}
	uint32_t k = 0, grp = grp0;
	for (int32_t gi = 0; gi < ngroups; ++gi, grp += GROUP_SIZE) {
		uint32_t s = rd32(grp + 4);
		for (int32_t si = 0; si < (int32_t)rd32(grp);
		     ++si, s += SUB_SIZE, ++k) {
			struct ZgTuple *t = &g_zt->a[g_zt->na++];
			memset(t, 0, sizeof(*t));
			t->k = k;
			t->s = s;
			const uint32_t texo = rd32(s + SUB_TEX),
				       vb = rd32(s + SUB_VB),
				       count = rd32(s + SUB_PRIMS);
			const struct GfxNative *x =
				vb ? d3d8_zgx_zone(vb, prim, count) : NULL;
			if (boxes && x && x->box && box_outside(wvp, x->box) &&
			    g_cull) {
				t->flag = 1;
				continue;
			}
			const uint32_t blend = (uint32_t)(int32_t)(int16_t)rd16(
					       s + SUB_BLEND),
				       ts = (uint32_t)(int32_t)(int16_t)rd16(
					       s + SUB_TWOSIDED);
			if (blend != v.blend_last)
				v.blend_last = blend, v.o.rs27 = blend ? 1 : 0,
				v.o.rs14 = blend ? 0 : 1,
				v.o.rs47 =
					rd32(blend ? FFXI_SCENE_ZBIAS_BLEND :
						     FFXI_SCENE_ZBIAS_OPAQUE);
			if (ts != v.ts_last)
				v.ts_last = ts, v.o.rs22 = ts	 ? 1 :
							   v.mir ? 2 :
								   3;
			const uint32_t iface = !texo ? 0 :
					       rd32(texo + 0x40) ?
						       rd32(texo + 0x40) :
						       rd32(texo + 0x44);
			if (!vb) {
				t->flag = 2;
				t->t.tex0 = iface;
				continue;
			}
			t->prim = prim;
			t->count = count;
			t->t = base;
			t->t.rs27 = v.o.rs27, t->t.rs14 = v.o.rs14,
			t->t.rs47 = v.o.rs47, t->t.rs22 = v.o.rs22,
			t->t.rs15 = v.o.rs15;
			t->t.addru = v.o.addru, t->t.addrv = v.o.addrv,
			t->t.tex0 = iface, t->t.vb = vb, t->t.stride = 36;
			if (sun_has)
				memcpy(t->t.sun, sunw, sizeof(sunw));
			memcpy(t->t.world, v.o.world, 64);
		}
	}
	/* compared */
	g_zg.n.dry_inst++;
	g_zg.n.dry_tuples += g_zt->nb;
	const char *bad = g_zt->na != g_zt->nb ? "the number of submeshes" :
						 NULL;
	uint32_t at = 0;
	for (uint32_t i = 0; !bad && i < g_zt->na; ++i)
		if ((bad = zg_tuple_field(&g_zt->a[i], &g_zt->b[i])) != NULL)
			at = i;
	if (bad && !g_zg.n.dry_bad++)
		snprintf(
			g_zg.n.dry_first, sizeof(g_zg.n.dry_first),
			"model %08x submesh %u: %s (native %u tuples, body %u)",
			model, at, bad, g_zt->na, g_zt->nb);
	++g_n.taken;
	return 1;
}

/*
 * the frame's decision at its zone's first pick, the segment opened where it is
 * not
 */
static int zg_take(void)
{
	if (g_zg.frame_decided != g_frame + 1u) {
		g_zg.frame_decided = g_frame + 1u;
		g_zg.frame_on = g_zg.on;
		g_zg.frame_fell = 0;
		g_zg.n.frames++;
		g_zg.n.frames_on += g_zg.frame_on != 0;
		/*
		 * under zonegx's floor: the plans not drawn lately given back
		 * to the heap (host/zgx_mem.h), new ones refused
		 */
		if (__builtin_expect(zgx_room_low(), 0))
			g_zg.n.low_frames++,
				g_zg.n.given +=
				zgx_plans_give(&g_zg.plans, g_frame);
		/*
		 * a zone-in (its packet, 0x00A, newer): every plan given back,
		 * the old zone's models gone (their blocks for the new zone's
		 * plans: MEM2's arena only grows)
		 */
		{
			uint8_t zb[4];
			uint64_t when = 0;
			if (xi_packet_last(0, 0x00A, zb, sizeof(zb), &when) &&
			    when != g_zg.zone_when)
				g_zg.zone_when = when, g_zg.n.zone_ins++,
				zgx_plans_clear(&g_zg.plans);
		}
	}
	if (!g_zg.frame_on || g_zg.frame_fell)
		return 0;
	if (d3d8_zgx_live())
		return 1;
	HC_HIT_BEGIN(WL_HC_KIND_ZGXIN);
	const int r = d3d8_zgx_open(&g_zg.seg);
	if (r == D3D8_ZGXE_OK) {
		g_zg.dev = gfx_gx_zgx_device();
		gxn_unknown();
		g_zg.held_tex = NULL, g_zg.held_set = NULL, g_zg.held_cls = 0,
		g_zg.held_fog_ok = 0, g_zg.held_eye = 0;
		g_zg.lkey_dirty = 1;
		g_zg.sun_ok = 0;
		g_zg.epoch = wl_gx_shadow_epoch();
		g_zg.held_nrm_ok = 0;
		g_zg.env_dirty = 1;
		/*
		 * the segment's seed (VIEW, PROJECTION, the pass), and whether
		 * the frame's first moved from the frame before's
		 */
		g_zg.seed = d3d8_zgx_view_seed(g_zg.seg.pass);
		if (g_zg.seed_frame != g_frame + 1u) {
			g_zg.n.view_moved += g_zg.seed_frame &&
					     g_zg.seed != g_zg.seed_frame_first;
			g_zg.seed_frame = g_frame + 1u,
			g_zg.seed_frame_first = g_zg.seed;
		}
		d3d8_zgx_fog_values(g_zg.fogv);
		wl_gx_direct_viewport(g_zg.seg.vp[0], g_zg.seg.vp[1],
				      g_zg.seg.vp[2], g_zg.seg.vp[3]);
		wl_gx_direct_scissor(g_zg.seg.sc[0], g_zg.seg.sc[1],
				     g_zg.seg.sc[2], g_zg.seg.sc[3]);
		g_zg.n.segs++;
	}
	HC_DRAWN(); /* (kept: the crossing is the sample, drawn or not) */
	HC_HIT_END(WL_HC_KIND_ZGXIN);
	if (r != D3D8_ZGXE_OK || !g_zg.dev) {
		if (r == D3D8_ZGXE_OK)
			d3d8_zgx_close();
		zgx_count_fell(ZF_SEGMENT);
		if (g_zg.mode != 2 || r == D3D8_ZGXE_PASS)
			g_zg.frame_fell = 1;
		return 0;
	}
	return 1;
}

/*
 * the pick's: 1 drawn here (natively, or fallen and its rest body's), 0 not
 * taken (the caller's body)
 */
static int zg_pick(uint32_t mgr, uint32_t inst, uint32_t model, uint32_t list,
		   int moving, uint32_t esp)
{
	if (!g_zg.on)
		return g_zg.dry_every &&
		       zg_dry(mgr, inst, model, list, moving, esp);
	if (!zg_take())
		return 0;
	uint32_t at = 0;
	struct ZgVals v;
	gxworld_in_body = 1;
	const int ok =
		zg_instance(mgr, inst, model, list, moving, esp, &at, &v);
	if (ok < 0) {
		gxworld_in_body = 0;
		return 0; /* (refused before any write: body's whole) */
	}
	if (!ok) {
		/*
		 * fallen: the segment closed (State settled to the sequence so
		 * far, the books), the rest body's
		 */
		HC_HIT_BEGIN(WL_HC_KIND_ZGXOUT);
		d3d8_zgx_close();
		HC_DRAWN();
		HC_HIT_END(WL_HC_KIND_ZGXOUT);
		if (g_zg.mode != 2)
			g_zg.frame_fell = 1;
		else
			g_zg.n.lent++;
		HC_HIT_BEGIN(WL_HC_KIND_ZGXTAIL);
		zg_tail(mgr, inst, model, at, &v);
		HC_DRAWN();
		HC_HIT_END(WL_HC_KIND_ZGXTAIL);
	}
	gxworld_in_body = 0;
	++g_n.taken;
	return 1;
}

/*
 * the recipes: the slots at once, their values in chunks as made, each chunk
 * under the room rule (host/zgx_mem.h)
 */
static struct GxnCache *zg_recipes_new(void)
{
	return gxn_cache_new_lazy(sizeof(struct ZgKey), sizeof(struct ZgRec),
				  ZGX_RECIPES, ZGX_RECIPE_CHUNK, zgx_room_ok);
}

static void zg_setup(void)
{
	memset(&g_zg, 0, sizeof(g_zg));
	zgx_plans_init(&g_zg.plans, (uint32_t)sizeof(struct ZgModel),
		       (uint32_t)sizeof(struct ZgSub));
#if defined(FFXI_WII)
	const int market_default = 1;
	{
		const char *e = getenv("FFXI_GX_ZONEGX");
		g_zg.want = g_zg.on = !e || !e[0] ? 2 : atoi(e);
	}
#else
	const int market_default = 0;
	g_zg.want = g_zg.on = env_int("FFXI_GX_ZONEGX", 0);
#endif
	g_zg.mode = g_zg.on;
	g_zg.market = env_int("FFXI_GX_ZONEGX_MARKET_LIGHTS", market_default) !=
		      0;
	d3d8_zgx_market_enable(g_zg.market);
	g_zg.dry_every = env_int("FFXI_GX_ZONEGX_DRY", 0);
	g_zg.cuts = (uint32_t)env_int("FFXI_GX_ZONEGX_CUTS", ZC_ALL) & ZC_ALL;
	g_zg.log = env_int("FFXI_GX_ZONEGX_LOG",
			   g_zg.on || g_zg.dry_every ? 1 : 0);
	g_zg.since = rt_monotonic_ns();
	if (!g_zg.on && !g_zg.dry_every)
		return;
	g_zg.recipes = zg_recipes_new();
	if (!g_zg.recipes) {
		rt_log("[zonegx] no memory for the recipes or the light sets: off\n");
		g_zg.on = 0;
		return;
	}
	d3d8_zgx_arm();
	d3d8_zgx_room_hook(zgx_room_ok);
	rt_log("[zonegx] the zone natively into GX: %s%s (FFXI_GX_ZONEGX=%d, FFXI_GX_ZONEGX_DRY=%d); round 3's cuts %#x (FFXI_GX_ZONEGX_CUTS: 1 the plan's binds, 2 the normal matrix alone, 4 the classes kept, 8 the key by words, 16 the call's shape kept)\n",
	       g_zg.on ? "on" : "off",
	       g_zg.on == 2 ?
		       ", an instance that cannot lent to the d3d8 path's" :
		       "",
	       g_zg.on, g_zg.dry_every, (unsigned int)g_zg.cuts);
}

int gxworld_zonegx_set(int on)
{
	if (!g_zg.recipes) {
		if (!on)
			return 0;
		if (!g_zg.recipes)
			g_zg.recipes = zg_recipes_new();
		if (!g_zg.recipes)
			return -1;
		d3d8_zgx_arm();
		d3d8_zgx_room_hook(zgx_room_ok);
	}
	/*
	 * (from the next frame: decided at its zone's start; 2 the Wii's way)
	 */
	g_zg.on = on ? (g_zg.mode ? g_zg.mode : 2) : 0;
	return 0;
}
int gxworld_zonegx_get(void)
{
	return g_zg.on != 0;
}

static void zg_frame_log(uint64_t now)
{
	if (!g_zg.log || now - g_zg.since < 2000000000ull)
		return;
	const double f = g_zg.n.frames ? (double)g_zg.n.frames : 1.0;
	struct D3d8ZgxStats ds;
	d3d8_zgx_stats(&ds);
	struct GxnStats gs;
	gxn_stats(&gs);
	char fell[400];
	int at = 0;
	fell[0] = 0;
	for (int i = 0; i < ZF_N && at < (int)sizeof(fell) - 40; ++i)
		if (g_zg.n.fell[i])
			at += snprintf(fell + at, sizeof(fell) - (size_t)at,
				       "%s%s %.2f", at ? ", " : "", ZF_NAME[i],
				       g_zg.n.fell[i] / f);
	char mw[200];
	int am = 0;
	mw[0] = 0;
	for (int i = 1; i <= WL_D3D8_ZGX_WHY_COUNT && am < (int)sizeof(mw) - 30;
	     ++i)
		if (g_zg.n.made_why[i])
			am += snprintf(mw + am, sizeof(mw) - (size_t)am,
				       "%s%d:%llu", am ? " " : "", i,
				       (unsigned long long)g_zg.n.made_why[i]);
	rt_log("[zonegx] %.1f s, %llu frames (%llu on): a frame, instances %.1f, submeshes %.1f, draws natively %.1f, culled %.1f, without a buffer %.1f; fell a frame: %s%s; the derivation's refusals by why: %s; segments %.2f (closed by an entry %llu, refused %llu); recipes made %llu (kept %u, hits %llu), light sets made %llu (hits %llu); binds %llu, touches %llu, matrices %llu, lights %llu, fogs %llu; settles %llu, book batches %llu (slow %llu, flushes %llu); gx: applies %llu held %llu tev %llu px %llu layout %llu; lent %llu; dry: instances %llu (%llu tuples), different %llu; recipes compared %llu, different %llu%s%s\n",
	       (double)(now - g_zg.since) * 1e-9,
	       (unsigned long long)g_zg.n.frames,
	       (unsigned long long)g_zg.n.frames_on, g_zg.n.inst / f,
	       g_zg.n.subs / f, g_zg.n.draws / f, g_zg.n.culled / f,
	       g_zg.n.nodraw / f, at ? fell : "none", "", am ? mw : "none",
	       g_zg.n.segs / f, (unsigned long long)ds.closes_entry,
	       (unsigned long long)(ds.refused[1] + ds.refused[2] +
				    ds.refused[3] + ds.refused[4] +
				    ds.refused[5] + ds.refused[6]),
	       (unsigned long long)g_zg.n.rec_made,
	       gxn_cache_count(g_zg.recipes),
	       (unsigned long long)g_zg.n.rec_hits,
	       (unsigned long long)g_zg.n.set_made,
	       (unsigned long long)g_zg.n.set_hits,
	       (unsigned long long)g_zg.n.binds,
	       (unsigned long long)g_zg.n.touches,
	       (unsigned long long)g_zg.n.xf, (unsigned long long)g_zg.n.lights,
	       (unsigned long long)g_zg.n.fogs, (unsigned long long)ds.settles,
	       (unsigned long long)ds.batches,
	       (unsigned long long)ds.batch_slow,
	       (unsigned long long)ds.flushes, (unsigned long long)gs.applies,
	       (unsigned long long)gs.held, (unsigned long long)gs.tev_sends,
	       (unsigned long long)gs.px_sends,
	       (unsigned long long)gs.layout_sends,
	       (unsigned long long)g_zg.n.lent,
	       (unsigned long long)g_zg.n.dry_inst,
	       (unsigned long long)g_zg.n.dry_tuples,
	       (unsigned long long)g_zg.n.dry_bad,
	       (unsigned long long)g_zg.n.rdry,
	       (unsigned long long)g_zg.n.rdry_bad,
	       (g_zg.n.dry_bad || g_zg.n.rdry_bad) ? "; the first: " : "",
	       (g_zg.n.dry_bad || g_zg.n.rdry_bad) ? g_zg.n.dry_first : "");
	/*
	 * the light sets' misses by why and the sets made alone, the plan's
	 * gxzone entries, the box tests left out, a lent instance's rest, the
	 * oracle's cross-checks of the cuts (the box's skip, the plan's entry)
	 * and its light set differences by field
	 */
	char lw[160];
	int al = 0;
	lw[0] = 0;
	for (int i = 1; i <= WL_D3D8_ZGX_WHY_COUNT && al < (int)sizeof(lw) - 30;
	     ++i)
		if (g_zg.n.lmade_why[i])
			al += snprintf(lw + al, sizeof(lw) - (size_t)al,
				       "%s%d:%llu", al ? " " : "", i,
				       (unsigned long long)g_zg.n.lmade_why[i]);
	rt_log("[zonegx] a frame: set misses %.2f (no set of the key %.2f, owner or world %.2f, range %.2f, eye %.2f), sets made alone %.2f (refused by why: %s; their recipe not kept, made whole %.2f; d3d8.c %llu, refused %llu); gxzone entries the plan's %.1f, looked up %.1f; instances inside the view %.1f, box tests left out %.1f; lent rest: ways %.1f, whole path %.1f, no buffer %.1f; dry: box skips tested %llu (outside %llu), plan entries %llu (another %llu), light sets different by field %llu %llu %llu %llu %llu\n",
	       (g_zg.n.set_miss[0] + g_zg.n.set_miss[1] + g_zg.n.set_miss[2] +
		g_zg.n.set_miss[3]) /
		       f,
	       g_zg.n.set_miss[0] / f, g_zg.n.set_miss[1] / f,
	       g_zg.n.set_miss[2] / f, g_zg.n.set_miss[3] / f, g_zg.n.lmade / f,
	       al ? lw : "none", g_zg.n.lmade_whole / f,
	       (unsigned long long)ds.lmakes,
	       (unsigned long long)ds.lmade_refused, g_zg.n.zone_plan / f,
	       g_zg.n.zone_look / f, g_zg.n.box_inside / f, g_zg.n.box_skip / f,
	       g_zg.n.tail_ways / f, g_zg.n.tail_whole / f,
	       g_zg.n.tail_nodraw / f, (unsigned long long)g_zg.n.dry_box,
	       (unsigned long long)g_zg.n.dry_box_bad,
	       (unsigned long long)g_zg.n.dry_zone,
	       (unsigned long long)g_zg.n.dry_zone_bad,
	       (unsigned long long)g_zg.n.dry_lset_bad[0],
	       (unsigned long long)g_zg.n.dry_lset_bad[1],
	       (unsigned long long)g_zg.n.dry_lset_bad[2],
	       (unsigned long long)g_zg.n.dry_lset_bad[3],
	       (unsigned long long)g_zg.n.dry_lset_bad[4]);
	/*
	 * round 3's cuts at work: the plan's binds, the light's sends by kind,
	 * the classes, the keys, the set table's replacements (of sets found
	 * this frame or the last: the table too small for a frame), the frames
	 * whose view moved
	 */
	rt_log("[zonegx] (cuts %#x), a frame: binds kept %.1f (the touch refused %llu); the light sent whole %.1f, its normal matrix alone %.1f, nothing (the same rows) %.1f; classes kept %.1f, made %.1f; keys made %.1f; sets replaced %.2f (found this frame or the last %.2f); frames whose first VIEW or PROJECTION moved from the frame before's %llu of %llu\n",
	       (unsigned int)g_zg.cuts, g_zg.n.binds_kept / f,
	       (unsigned long long)g_zg.n.binds_kept_refused, g_zg.n.lights / f,
	       g_zg.n.lights_nrm / f, g_zg.n.lights_same / f,
	       g_zg.n.cls_kept / f, g_zg.n.cls_made / f, g_zg.n.keys / f,
	       g_zg.n.set_evict / f, g_zg.n.set_evict_hot / f,
	       (unsigned long long)g_zg.n.view_moved,
	       (unsigned long long)g_zg.n.frames);
	if (g_zg.market)
		rt_log("[zonegx] market lights: a frame %.1f point strips, %.1f bright strips, %.1f refs\n",
		       g_zg.n.market_point / f, g_zg.n.market_bright / f,
		       g_zg.n.market_refs / f);
	/*
	 * zonegx's heap (MEM2): the recipes' slots and chunks, the plans, the
	 * passes' identities (the oracle's tuples only with the dry check);
	 * what was refused for room (host/zgx_mem.h: under zonegx's floor,
	 * gxroom's and the margin) and given back
	 */
	{
		uint32_t rch = 0, np = 0;
		uint64_t rref = 0, pref = 0;
		const uint32_t rb = gxn_cache_bytes(g_zg.recipes, &rch, &rref),
			       pb = d3d8_zgx_pass_bytes(&np, &pref);
		const struct ZgxPlans *pl = &g_zg.plans;
		const uint32_t zt = g_zt ? (uint32_t)sizeof(*g_zt) : 0u,
			       held = rb + pl->held + pb + zt;
		const uint32_t un = gxroom_unclaimed_kb();
		rt_log("[zonegx] memory: %u KB of the heap (recipes %u KB: %u kept, %u chunks of %u; plans %u KB: %u models, %u submeshes, most %u KB of %u; passes %u KB: %u; the oracle's %u KB); refused for room since the last line: instances %llu, draws %llu; since the start: plans by room %llu, cap %llu, heap %llu, recipe chunks %llu, passes %llu; frames under zonegx's floor %llu, plans given back %llu (%llu KB since the start; blocks reused in place %llu, recycled %llu, evicted %llu); zone-ins %llu since the last line, their plans given back %llu (%llu KB since the start); MEM2 %u KB unclaimed, zonegx's floor %u KB (gxroom's %u)\n",
		       (held + 1023u) >> 10, (rb + 1023u) >> 10,
		       gxn_cache_count(g_zg.recipes), rch,
		       (unsigned int)ZGX_RECIPE_CHUNK, (pl->held + 1023u) >> 10,
		       pl->live, pl->subs, (pl->most + 1023u) >> 10,
		       pl->cap >> 10, (pb + 1023u) >> 10, np,
		       (zt + 1023u) >> 10,
		       (unsigned long long)g_zg.n.plan_refused,
		       (unsigned long long)g_zg.n.rec_refused,
		       (unsigned long long)pl->refused[ZGXR_ROOM],
		       (unsigned long long)pl->refused[ZGXR_CAP],
		       (unsigned long long)pl->refused[ZGXR_HEAP],
		       (unsigned long long)rref, (unsigned long long)pref,
		       (unsigned long long)g_zg.n.low_frames,
		       (unsigned long long)g_zg.n.given,
		       (unsigned long long)(pl->given_bytes >> 10),
		       (unsigned long long)pl->reused,
		       (unsigned long long)pl->recycled,
		       (unsigned long long)pl->evicted,
		       (unsigned long long)g_zg.n.zone_ins,
		       (unsigned long long)pl->cleared,
		       (unsigned long long)(pl->cleared_bytes >> 10),
		       un == 0xFFFFFFFFu ? 0u : un, zgx_floor_kb(),
		       gxroom_floor_kb());
	}
	const uint64_t keep_dry = g_zg.n.dry_bad + g_zg.n.rdry_bad;
	char first[300];
	memcpy(first, g_zg.n.dry_first, sizeof(first));
	memset(&g_zg.n, 0, sizeof(g_zg.n));
	if (keep_dry)
		memcpy(g_zg.n.dry_first, first, sizeof(first));
	g_zg.since = now;
}
#endif /* NUI_BUILT */
