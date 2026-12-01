/*
 * The zone's instances drawn natively (FFXI_GX_WORLD, on by default on the
 * Wii).
 *
 * The PS2 drew a zone instance with one small packet per model group. The PC
 * client's DrawBGModel (f_1017df90) makes about 55 device calls an instance,
 * each a guest call into d3d8.c, and on the Wii that is what the frame waits
 * for. Here the part of DrawBGModel after its model pick runs as C from the
 * pick's hook (lod_pick, host64.c calls gxworld_pick), which then returns model
 * 0 so the game's own body skips to its end.
 *
 * The body makes the same device calls in the same order, from the host
 * (d3d8_host_*), and writes every cache of the map as the game does:
 * - the pick counter, the four point-light slots, the shaders, the
 *   environment's fog, sun, ambient and the sun's copy when the environment
 *   changes, the world matrix and the cached raster states;
 * - then each submesh: the sun, blend, z write and z bias, cull mode, the
 *   texture, the stream and the draw. Each draw goes through d3d8.c's
 *   DrawPrimitive steps, so gxzone's display lists and the effects work as for
 *   the game's draw. Left to the game: morphing and bump-mapped models,
 *   animated ones, a device that draws twice, no device.
 *
 * FFXI_GX_WORLD_DRY=1 checks it: the body runs without drawing, then the
 * game's, and their draws, device states, end states and guest writes are
 * compared ("different N" and the first difference in the log).
 * FFXI_GX_WORLD_LOG=1 logs a "[gxworld]" line every 2 s.
 */
#include "gxworld.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "d3d8.h"
#include "gthread.h"
#include "gwin.h"
#include "gxroom.h"
#include "gxzone.h"
#include "runtime.h"
#if defined(FFXI_WII)
#include "zone_time.h"
#endif

#if defined(FFXI_HOOK_LOD_PICK) && defined(FFXI_SCENE_DEV) &&                \
	defined(FFXI_SCENE_LIGHT_FACTOR) && defined(FFXI_SCENE_FOG) &&       \
	defined(FFXI_SCENE_SUN) && defined(FFXI_SCENE_SUN_PAIR) &&           \
	defined(FFXI_SCENE_AMBIENT) && defined(FFXI_SCENE_ZBIAS_BLEND) &&    \
	defined(FFXI_SCENE_ZBIAS_OPAQUE) && defined(FFXI_SCENE_ZONE_DRAW) && \
	defined(FFXI_SCENE_ZONE_DRAW_END) && defined(FFXI_CHARS_B_DOUBLE) && \
	defined(FFXI_ZONE_SUN_COPY)
#define HAVE_GXWORLD 1
#endif

/*
 * KO_MapLocation (the map, ebp in DrawBGModel), its instances, models and
 * submeshes: the offsets f_1017df90 reads
 */
enum {
	/* the last instance's CULLMODE choice (+0xd4) */
	/* the four point lights' last handles */
	/* the last +0xd6 */
	/* the last submesh's blend word */
	/* 0 the fixed function's path last, 1 a vertex shader's */
	/* the last environment (-1 none yet) */
	/*
	 * with no environment: the sun, the second light, ambient, fog colour,
	 * end, start
	 */
	/*
	 * the getters' outputs: the sun, the second light, ambient, fog colour,
	 * end, start
	 */
	/* the four point lights' D3DLIGHT8 (entry + 8), 0 off */
	/* 1: SetPixelShader(0) before the fixed function's draws */
	/* a second directional light */
	/* the device's light indices: the sun, the second, the four points */
	/*
	 * the device wrapper: its IDirect3DDevice8, the world's copy, the
	 * second target's switch
	 */
	/* byte */
	/* word */
	/* word: 0 wrapped, 1 alpha test, 2 clamped */
	/* 4 handles, 1-based into the light list */
	/*
	 * 0 list, 1 strip (the fixed function's FVF 0x152), 2 morphing, 3 bump
	 */
	/* f_1017b9c0 runs for the instance */
	/*
	 * DrawBGModel's arguments up its stack at the hook: the light list, the
	 * instance, moving
	 */
	/*
	 * the moving instance's world x the sub-map's matrix
	 * (D3DXMatrixMultiply at its start)
	 */
	MGR_MIRROR = 0x390fc,
	MGR_HANDLES = 0x39100,
	MGR_MODE = 0x39110,
	MGR_BLEND = 0x39114,
	MGR_NORMALIZE = 0x39118,
	MGR_TWOSIDED = 0x39120,
	MGR_VSPATH = 0x39134,
	MGR_ENV = 0x39138,
	MGR_DEF_SUN = 0x39180,
	MGR_DEF_SUN2 = 0x391e8,
	MGR_DEF_AMBIENT = 0x39250,
	MGR_DEF_FOGCOL = 0x39254,
	MGR_DEF_FOGEND = 0x39258,
	MGR_DEF_FOGSTART = 0x3925c,
	MGR_SUN = 0x39260,
	MGR_SUN2 = 0x392c8,
	MGR_AMBIENT = 0x39330,
	MGR_FOGCOL = 0x39334,
	MGR_FOGEND = 0x39338,
	MGR_FOGSTART = 0x3933c,
	MGR_PRIMS = 0x3942c,
	MGR_DRAWS = 0x39430,
	MGR_PICKS = 0x39448,
	MGR_LIGHTPTR = 0x3945c,
	MGR_PSPATH = 0x3949c,
	MGR_SECOND = 0x394a4,
	MGR_SLOT_SUN = 0x394a8,
	MGR_SLOT_SUN2 = 0x394ac,
	MGR_SLOT_POINT = 0x394b0,
	DEV_D3D = 0x0c,
	DEV_WORLD = 0x93c,
	DEV_DOUBLE = 0x828,
	INST_NORMALIZE = 0x0e,
	INST_WORLD = 0x40,
	INST_MIRRORED = 0xd4,
	INST_MODE = 0xd6,
	INST_ENV = 0xe0,
	INST_LIGHTS = 0xe4,
	MODEL_KIND = 0x1c,
	MODEL_STRIDE = 0x24,
	MODEL_PRIM = 0x2c,
	MODEL_NGROUPS = 0x44,
	MODEL_GROUPS = 0x60,
	MODEL_ANIM = 0x68,
	GROUP_SIZE = 0x24,
	SUB_SIZE = 0xc0,
	SUB_TEX = 0x04,
	SUB_PRIMS = 0x18,
	SUB_BLEND = 0x20,
	SUB_TWOSIDED = 0x24,
	SUB_VB = 0x28,
	STACK_LIGHTS = 0x1d8,
	STACK_MOVING = 0x1e0,
	STACK_PRODUCT = 0x114,
	SUN_BYTES = 0x68,
};

enum { WHY_KIND, WHY_ANIM, WHY_DOUBLE, WHY_DEVICE, WHY_PAUSED, WHY_COUNT };
static const char *const WHY[WHY_COUNT] = { "kind", "animation", "double draw",
					    "device", "paused" };

static int g_mode; /* FFXI_GX_WORLD */
static int g_dry; /* FFXI_GX_WORLD_DRY */
static int g_log; /* FFXI_GX_WORLD_LOG */
static int g_ready; /* armed */
static int g_paused;
/* zonecull: a submesh whose gxzone box is outside the view frustum not drawn */
static int g_cull;
static uint32_t g_frame;

static struct {
	uint32_t picks, taken, left[WHY_COUNT], subs, draws, nodraw;
	uint32_t boxed, outside, outside_prims, culled;
	uint32_t dry_bodies, dry_draws, dry_bad, dry_ends, dry_unchecked,
		dry_interrupted;
	char dry_first[320];
	uint64_t since, body_ns;
} g_n;

#if defined(FFXI_WII)
static uint32_t reported_picks;
void gxworld_zone_counts(uint32_t *picks, uint32_t *lists)
{
	struct D3d8ZgxStats stats;
	/* a book for each successful list call in DrawBGModel, never reset */
	d3d8_zgx_stats(&stats);
	*picks = reported_picks + g_n.picks;
	*lists = (uint32_t)stats.books;
}
#endif

static int env_int(const char *k, int def)
{
	const char *e = getenv(k);

	return e && e[0] ? atoi(e) : def;
}

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#ifdef HAVE_GXWORLD
static inline float u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/*
 * the windowed factor per channel this frame and whether it applies: f_1000be50
 * scales whenever the windowed flag (0x10457c2c) is set, a factor of 0 too (the
 * gamma ramp's word 0: that channel 0), so the gate is its answer (al), not the
 * factor
 */
static float g_wf[3];
static int g_wf_on;
static uint32_t g_wf_frame = ~0u, g_wf_scratch;
static void wf_frame(uint32_t dev)
{
	if (g_wf_frame == g_frame)
		return;
	g_wf_frame = g_frame;
	g_wf[0] = g_wf[1] = g_wf[2] = 0.0f;
	g_wf_on = 0;
	if (!g_wf_scratch)
		g_wf_scratch = gheap_alloc(SUN_BYTES, 1);
	uint32_t l = g_wf_scratch;

	if (!l || !dev)
		return;
	for (uint32_t k = 0; k < SUN_BYTES; k += 4)
		wr32(l + k, 0);
	wr32(l, 3);
	for (uint32_t c = 0; c < 3; ++c)
		wrf32(l + 4 + 4 * c, 0.0009765625f);
	wrf32(l + 0x44, 1.0f);
	if (guest_thiscall(FFXI_SCENE_LIGHT_FACTOR, dev, 1, (uint32_t[]){ l }) &
	    0xff) {
		g_wf_on = 1;
		for (uint32_t c = 0; c < 3; ++c)
			g_wf[c] = rdf32(l + 4 + 4 * c) * 1024.0f;
	}
}

/*
 * the device calls, as the game makes them (counted: the dry check's end
 * compares only bodies that made as many)
 */
struct Rec {
	uint8_t *st; /* n * d3d8_state_bytes() */
	uint32_t *dp; /* n * 3: prim, start, primitives */
	uint32_t n, cap;
};
static struct Rec g_rec_walk, g_rec_game;
static struct Rec
	*g_rec_to; /* the dry check's: the body's draws recorded, not drawn */

static void rec_draw(struct Rec *r, uint32_t prim, uint32_t start,
		     uint32_t count)
{
	uint32_t sb = d3d8_state_bytes();

	if (r->n == r->cap) {
		/*
		 * (doubling from 8: held, the largest instance's draws rounded
		 * up)
		 */
		uint32_t c = r->cap ? 2 * r->cap : 8;
		uint8_t *st = (uint8_t *)realloc(r->st, (size_t)c * sb);

		if (st)
			r->st = st;
		uint32_t *dp = st ? (uint32_t *)realloc(r->dp, (size_t)c * 12) :
				    NULL;
		if (!st || !dp)
			return;
		r->dp = dp;
		r->cap = c;
	}
	d3d8_state_save(r->st + (size_t)r->n * sb);
	r->dp[3 * r->n] = prim, r->dp[3 * r->n + 1] = start,
		  r->dp[3 * r->n + 2] = count;
	r->n++;
}

static void dry_touch(void);
/*
 * whether a box (lo[3], hi[3] in the model's space) lies wholly outside one
 * plane of the clip volume under m (the world x view x projection, row vectors:
 * x' = x m): D3D's -w <= x <= w, -w <= y <= w, 0 <= z <= w. All eight corners
 * past the same plane means no point of the box, so no triangle of the draw, is
 * inside the volume: a draw with no pixel. The planes are widened by a margin
 * (the rounding of the products), so only a box clearly outside is. NaN is
 * never outside. (PS2: DrawBGModel f_10126100's VisibleCheck of each group.)
 */
static int box_outside(const float m[16], const float b[6])
{
	unsigned int all = 63u;

	for (int k = 0; k < 8 && all; ++k) {
		const float x = b[k & 1 ? 3 : 0], y = b[k & 2 ? 4 : 1],
			    z = b[k & 4 ? 5 : 2];
		float c[4];

		for (int j = 0; j < 4; ++j)
			c[j] = x * m[j] + y * m[4 + j] + z * m[8 + j] +
			       m[12 + j];
		const float e = 1e-3f * (1.0f + fabsf(c[3]));
		unsigned int out = 0;

		out |= c[0] < -c[3] - e ? 1u : 0u;
		out |= c[0] > c[3] + e ? 2u : 0u;
		out |= c[1] < -c[3] - e ? 4u : 0u;
		out |= c[1] > c[3] + e ? 8u : 0u;
		out |= c[2] < -e ? 16u : 0u;
		out |= c[2] > c[3] + e ? 32u : 0u;
		all &= out;
	}
	return all != 0;
}

/*
 * the body's draws by the level of the model drawn (the instance's near +0x18,
 * middle +0x14, far +0x10; "one": a model in every slot), their vertices, and
 * of them those the back end lit on the processor (its own count around each
 * draw: the Wii's GX)
 */
enum { LV_NEAR, LV_MID, LV_FAR, LV_ONE, LV_N };
static int g_lodlog;
static int g_lv_now = LV_ONE;
static struct {
	uint32_t draws[LV_N], verts[LV_N], cpu_draws[LV_N], cpu_verts[LV_N],
		frames;
	uint64_t since;
} g_lv;

static void dev_draw(uint32_t prim, uint32_t start, uint32_t count)
{
	if (g_lodlog && !g_rec_to) {
		const struct D3d8NativeBackend *be = d3d8_native_backend_get();
		uint32_t d0 = 0, v0 = 0, d1 = 0, v1 = 0;

		if (be && be->cpu_lit)
			be->cpu_lit(&d0, &v0);
		d3d8_host_draw(prim, start, count);
		++g_n.draws;
		if (be && be->cpu_lit)
			be->cpu_lit(&d1, &v1);
		g_lv.draws[g_lv_now]++,
			g_lv.verts[g_lv_now] += !count	  ? 0 :
						prim == 4 ? 3 * count :
						prim == 5 ? count + 2 :
							    0;
		g_lv.cpu_draws[g_lv_now] += d1 - d0,
			g_lv.cpu_verts[g_lv_now] += v1 - v0;
		return;
	}
	if (g_rec_to)
		/* (counted as the game's DrawPrimitive is: d3d8.c) */
		rec_draw(g_rec_to, prim, start, count), dry_touch();
	else {
		d3d8_host_draw(prim, start, count);
		++g_n.draws;
	}
}

/*
 * SetLight through f_1000bf30: a point light with a negative range or quadratic
 * term refused (its `fcomp 0.0; test ah,5; jp`: below 0 alone; 0 and NaN
 * taken), a directional one without a direction, any other type; the windowed
 * factor on the copy whose colours are all below 0.8, each product at most 1
 */
/* the words set_light stores (0: it stores none) */
static int light_words(uint32_t lp, uint32_t w[26])
{
	for (uint32_t k = 0; k < 26; ++k)
		w[k] = rd32(lp + 4 * k);
	if (w[0] == 1) {
		if (u2f(w[19]) < 0.0f || u2f(w[23]) < 0.0f)
			return 0;
	} else if (w[0] == 3) {
		if (u2f(w[16]) == 0.0f && u2f(w[17]) == 0.0f &&
		    u2f(w[18]) == 0.0f)
			return 0;
	} else
		return 0;
	float d[3] = { u2f(w[1]), u2f(w[2]), u2f(w[3]) };

	if (g_wf_on && d[0] < 0.8f && d[1] < 0.8f && d[2] < 0.8f)
		for (int i = 0; i < 3; ++i) {
			float p = d[i] * g_wf[i];

			w[1 + i] = f2u(p < 1.0f ? p : 1.0f);
		}
	return 1;
}

static void set_light(uint32_t index, uint32_t lp)
{
	uint32_t w[26];

	if (light_words(lp, w))
		d3d8_host_light(index, w);
}

/*
 * the sun of each submesh (1017f09c) where the device holds it already: the
 * store, which would change nothing, left out (d3d8_host_light_held: no state
 * block recording, the same words)
 */
static uint32_t g_sun_held;
static void set_light_once(uint32_t index, uint32_t lp)
{
	uint32_t w[26];

	if (!light_words(lp, w))
		return;
	if (d3d8_host_light_held(index, w)) {
		++g_sun_held;
		return;
	}
	d3d8_host_light(index, w);
}

static void copy_guest(uint32_t to, uint32_t from, uint32_t bytes)
{
	for (uint32_t k = 0; k < bytes; k += 4)
		wr32(to + k, rd32(from + k));
}

/*
 * zonecull's box of a submesh: gxzone's entry's (the buffer's memory found
 * first)
 */
static int box_of(uint32_t vb, uint32_t prim, uint32_t count, float box[6])
{
	const uint32_t mem = vb ? d3d8_host_zone_vb(vb) : 0;

	return mem && gxzone_box(vb, mem, 0, prim, count, box);
}

/*
 * the box kept by the submesh's address, checked by its buffer, primitive type
 * and count, and gxzone's generation (another at every entry built or dropped,
 * a pause): the buffer's lookup and gxzone's not made again while they would
 * give the same
 */
struct BoxMemo {
	uint32_t sub, vb, prim, count, gen;
	uint8_t has;
	float box[6];
};
/*
 * (1,024 of them, the heap's: made at the first use, nothing in MEM1's statics)
 */
static struct BoxMemo *g_boxm;
static uint32_t g_boxm_hits, g_boxm_made;
static int box_once(uint32_t sub, uint32_t vb, uint32_t prim, uint32_t count,
		    float box[6])
{
	if (!g_boxm)
		g_boxm = (struct BoxMemo *)calloc(1024, sizeof(*g_boxm));
	if (!g_boxm)
		return box_of(vb, prim, count, box);
	struct BoxMemo *m = &g_boxm[(sub >> 3) * 2654435761u >> 22 & 1023u];
	const uint32_t gen = gxzone_gen();

	if (m->sub == sub && m->vb == vb && m->prim == prim &&
	    m->count == count && m->gen == gen && sub) {
		++g_boxm_hits;
		if (m->has)
			memcpy(box, m->box, sizeof(m->box));
		return m->has;
	}
	++g_boxm_made;
	m->sub = sub, m->vb = vb, m->prim = prim, m->count = count,
	m->gen = gen;
	m->has = (uint8_t)box_of(vb, prim, count, m->box);
	if (m->has)
		memcpy(box, m->box, sizeof(m->box));
	return m->has;
}

/*
 * zonecull for one submesh: its box counted, and 1 when it lies outside the
 * view and zonecull is on (no pixel: no states, no draw)
 */
static int sub_culled(int trims, uint32_t s, uint32_t prim, const float wvp[16])
{
	const uint32_t vb = rd32(s + SUB_VB), n = rd32(s + SUB_PRIMS);
	float box[6];

	if (!(trims ? box_once(s, vb, prim, n, box) : box_of(vb, prim, n, box)))
		return 0;
	++g_n.boxed;
	if (!box_outside(wvp, box))
		return 0;
	++g_n.outside;
	g_n.outside_prims += n;
	if (!g_cull)
		return 0;
	++g_n.culled;
	return 1;
}

/*
 * the translation's safepoint count (guest.h RT_SAFEPOINT: a yield every
 * RT_SAFEPOINT_EVERY back edges while another guest thread waits for the lock),
 * kept across instances as the body's loops are short
 */
static uint32_t rt_sp_n;

/*
 * DrawBGModel from its model pick on (f_1017df90 0x1017e178 .. 0x1017f3cf), the
 * fixed function's path (kinds 0 and 1): map, instance, model, the light list
 * and the moving flag its own; esp its stack at the hook (the moving product)
 */
static void body(uint32_t mgr, uint32_t inst, uint32_t model, uint32_t list,
		 int moving, uint32_t esp)
{
	const uint32_t dev = rd32(FFXI_SCENE_DEV);

	wf_frame(dev);
	if (g_lodlog) {
		const uint32_t nr = rd32(inst + 0x18), md = rd32(inst + 0x14),
			       fr = rd32(inst + 0x10);
		g_lv_now = nr == md && md == fr ? LV_ONE :
			   model == nr		? LV_NEAR :
			   model == md		? LV_MID :
			   model == fr		? LV_FAR :
						  LV_ONE;
	}
	wr32(mgr + MGR_PICKS, rd32(mgr + MGR_PICKS) + 1); /* (1017e18b) */
	/*
	 * the four point lights (1017e192 .. 1017e3f5): a slot changes only
	 * when the handle does
	 */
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
		/* (edi + h * 19 * 4 - 0x48: the list's entry h, 1-based) */
		uint32_t e = rd32(list + 0x4c * h - 0x48);

		if (!e || !rd32(e + 8) || rd8(e) == 'c')
			continue;
		wr32(mgr + MGR_LIGHTPTR + 4 * k, e + 8);
		d3d8_host_light_enable(slot, 1);
		set_light(slot, e + 8);
	}
	/*
	 * kinds 0 and 1 (1017e44d): the FVF, the pixel shader off where the map
	 * says
	 */
	d3d8_host_vs(0x152);
	if (rd32(mgr + MGR_PSPATH) == 1)
		d3d8_host_ps(0);
	/* (1017e9ae: from a vertex shader's path, the environment set again) */
	if (rd32(mgr + MGR_VSPATH) != 0) {
		wr32(mgr + MGR_VSPATH, 0);
		wr32(mgr + MGR_ENV, 0xffffffffu);
	}
	/*
	 * the environment (1017e9c6 .. 1017edc7), when it is not the last one
	 */
	uint32_t env = rd32(inst + INST_ENV);

	if (env != rd32(mgr + MGR_ENV)) {
		wr32(mgr + MGR_ENV, env);
		if (env) {
			guest_thiscall(FFXI_SCENE_FOG, env, 4,
				       (uint32_t[]){ mgr + MGR_FOGCOL,
						     mgr + MGR_FOGEND,
						     mgr + MGR_FOGSTART, 0 });
			d3d8_host_rs(34, rd32(mgr + MGR_FOGCOL)); /* FOGCOLOR */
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
			/* AMBIENT */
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
	/*
	 * the world (1017ec20, f_1000bd50: its copy at the device's +0x93c,
	 * then SetTransform(D3DTS_WORLD))
	 */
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
	/* the raster states the map keeps (1017ef31 .. 1017f044) */
	uint32_t nz = rd8(inst + INST_NORMALIZE);

	if (rd32(mgr + MGR_NORMALIZE) != nz)
		/* NORMALIZENORMALS */
		wr32(mgr + MGR_NORMALIZE, nz), d3d8_host_rs(143, nz ? 1 : 0);
	uint32_t mir = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MIRRORED);

	if (rd32(mgr + MGR_MIRROR) != mir) {
		wr32(mgr + MGR_MIRROR, mir);
		/* CULLMODE: CW mirrored, else CCW */
		d3d8_host_rs(22, mir ? 2 : 3);
		wr32(mgr + MGR_TWOSIDED, 0);
	}
	uint32_t mode = (uint32_t)(int32_t)(int16_t)rd16(inst + INST_MODE);

	if (rd32(mgr + MGR_MODE) != mode) {
		wr32(mgr + MGR_MODE, mode);
		if (mode <= 2) {
			/* (clamped, else wrapped) */
			uint32_t addr = mode == 2 ? 3 : 1;

			d3d8_host_rs(15, mode == 1); /* ALPHATESTENABLE */
			d3d8_host_tss(0, 13, addr); /* ADDRESSU */
			d3d8_host_tss(0, 14, addr); /* ADDRESSV */
		}
	}
	/*
	 * the world x view x projection for the boxes (counted when the log is
	 * on, culled when zonecull is; not in the dry check's body: its draws
	 * are the ones compared)
	 */
	float wvp[16];
	const int boxes = (g_cull || g_log) && !g_rec_to;

	if (boxes) {
		uint32_t vw[16], pw[16];

		d3d8_host_get_transform(2, vw);
		d3d8_host_get_transform(3, pw);
		float wm[16], vm[16], pm[16], wv[16];

		for (int k = 0; k < 16; ++k)
			wm[k] = u2f(rd32((moving ? esp + STACK_PRODUCT :
						   inst + INST_WORLD) +
					 4 * (uint32_t)k)),
			vm[k] = u2f(vw[k]), pm[k] = u2f(pw[k]);
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;

				for (int k = 0; k < 4; ++k)
					a += wm[4 * r + k] * vm[4 * k + c];
				wv[4 * r + c] = a;
			}
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c) {
				float a = 0;

				for (int k = 0; k < 4; ++k)
					a += wv[4 * r + k] * pm[4 * k + c];
				wvp[4 * r + c] = a;
			}
	}
	/* the submeshes (1017f053 .. 1017f3c9) */
	const uint32_t stride = rd32(model + MODEL_STRIDE),
		       prim = rd32(model + MODEL_PRIM);
	const int32_t ngroups = (int32_t)rd32(model + MODEL_NGROUPS);
	uint32_t grp = rd32(model + MODEL_GROUPS);
	/*
	 * the model's record, with a pair of ways for each of its submeshes:
	 * found by the model's address once an instance (a model whose groups
	 * moved is made again), the submesh's slot by the running index k of
	 * this loop. Not in the dry check's body (its draws are recorded, not
	 * drawn). With the ways on, a model without a record (the cap, MEM2's
	 * floor) is drawn by the whole path
	 */
	const int ways = !g_rec_to && d3d8_zone4_ways_on();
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
	uint32_t sk = 0;

	for (int32_t gi = 0; gi < ngroups; ++gi, grp += GROUP_SIZE) {
		/*
		 * (the game's loops are safepoints at their back edges,
		 * 1017f06d and 1017f082: other guest threads may run there. Not
		 * in the dry check's body, whose writes are put back before the
		 * game's: no other thread may see them)
		 */
		if (!g_rec_to)
			RT_SAFEPOINT;
		uint32_t s = rd32(grp + 4);

		for (int32_t si = 0; si < (int32_t)rd32(grp);
		     ++si, s += SUB_SIZE) {
			if (!g_rec_to)
				RT_SAFEPOINT;
			++g_n.subs;
			const uint32_t k = sk++;

			if (boxes && sub_culled(trims, s, prim, wvp))
				continue;
			if (trims)
				/* (1017f09c: the sun again, each submesh) */
				set_light_once(rd32(mgr + MGR_SLOT_SUN),
					       FFXI_ZONE_SUN_COPY);
			else
				/* (1017f09c: the sun again, each submesh) */
				set_light(rd32(mgr + MGR_SLOT_SUN),
					  FFXI_ZONE_SUN_COPY);
			uint32_t blend =
				(uint32_t)(int32_t)(int16_t)rd16(s + SUB_BLEND);
			if (blend != rd32(mgr + MGR_BLEND)) {
				wr32(mgr + MGR_BLEND, blend);
				/* ALPHABLENDENABLE */
				d3d8_host_rs(27, blend ? 1 : 0);
				/* ZWRITEENABLE */
				d3d8_host_rs(14, blend ? 0 : 1);
				/* ZBIAS */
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
				continue;
			}
			d3d8_host_stream(0, vb, stride);
			uint32_t count = rd32(s + SUB_PRIMS);

			/*
			 * (f_1000cb20: one draw, its second target's gate
			 * refused above)
			 */
			if (g_rec_to ||
			    !(ways ? d3d8_host_zone4_way(prim, count, zm, k) :
				     d3d8_host_zone4_draw(prim, count)))
				dev_draw(prim, 0, count);
			else
				++g_n.draws;
			wr32(mgr + MGR_DRAWS, rd32(mgr + MGR_DRAWS) + 1);
			wr32(mgr + MGR_PRIMS, rd32(mgr + MGR_PRIMS) + count);
		}
	}
	/*
	 * (the review) the submeshes counted by the loop are not the record's
	 * (a group's count moved with the groups array and their count the
	 * same: another model at the address): the record made again at the
	 * model's next instance, its ways for the new count
	 */
	if (zm && sk != zm->nsub)
		zp_model_forget(zm);
}

/* why the instance is the game's (WHY_*), -1 none */
static int why_left(uint32_t model)
{
	if (g_paused)
		return WHY_PAUSED;
	if (rd32(model + MODEL_KIND) > 1)
		return WHY_KIND;
	if (rd32(model + MODEL_ANIM))
		return WHY_ANIM;
	uint32_t dev = rd32(FFXI_SCENE_DEV);

	if (!dev)
		return WHY_DEVICE;
	if (rd8(dev + DEV_DOUBLE)) {
		/*
		 * (the DrawPrimitive wrapper f_1000cb20 draws twice when
		 * f_1000ca00 says so: +0x828, the feature, and the target one
		 * of the second-target pair's; asked of the game once an
		 * instance: its draws all go into one target)
		 */
		static uint32_t out;

		if (!out)
			out = gheap_alloc(8, 1);
		if (!out || (guest_thiscall(FFXI_CHARS_B_DOUBLE, dev, 2,
					    (uint32_t[]){ out, out + 4 }) &
			     0xff))
			return WHY_DOUBLE;
	}
	return -1;
}

#include "zonegx.inc"

/*
 * the dry check
 * The guest's memory the body writes (and the environment's getters write into
 * the map): kept from before the body, its own after it, put back for the
 * game's; the game's after it compared with the body's
 */
struct Region {
	/* off from the map (dev: from the device, sun: the copy's address) */
	uint32_t off, bytes;
	int base; /* 0 the map, 1 the device wrapper, 2 absolute */
};
static const struct Region REGIONS[] = {
	/* the caches 0x390fc .. 0x3913b */
	/* the getters' outputs 0x39260 .. 0x3933f */
	/* the counters */
	{ MGR_MIRROR, 0x40, 0 },
	{ MGR_SUN, 0xe0, 0 },
	{ MGR_PRIMS, 8, 0 },
	{ MGR_PICKS, 4, 0 },
	{ MGR_LIGHTPTR, 16, 0 },
	{ DEV_WORLD, 64, 1 },
#ifdef FFXI_ZONE_SUN_COPY
	{ FFXI_ZONE_SUN_COPY, SUN_BYTES, 2 },
#endif
};
enum {
	NREGIONS = ARRAY_SIZE(REGIONS),
	REGION_BYTES = 0x40 + 0xe0 + 8 + 4 + 16 + 64 + SUN_BYTES
};
static void regions(uint32_t mgr, uint32_t dev, uint8_t *out, int load)
{
	for (uint32_t i = 0, at = 0; i < NREGIONS;
	     at += REGIONS[i].bytes, ++i) {
		uint32_t a = REGIONS[i].base == 0 ? mgr + REGIONS[i].off :
			     REGIONS[i].base == 1 ? dev + REGIONS[i].off :
						    REGIONS[i].off;
		if (REGIONS[i].base == 1 && !dev)
			continue;
		for (uint32_t k = 0; k < REGIONS[i].bytes; k += 4) {
			if (load)
				wr32(a + k,
				     (uint32_t)out[at + k] |
					     (uint32_t)out[at + k + 1] << 8 |
					     (uint32_t)out[at + k + 2] << 16 |
					     (uint32_t)out[at + k + 3] << 24);
			else {
				uint32_t v = rd32(a + k);

				out[at + k] = (uint8_t)v,
					 out[at + k + 1] = (uint8_t)(v >> 8),
					 out[at + k + 2] = (uint8_t)(v >> 16),
					 out[at + k + 3] = (uint8_t)(v >> 24);
			}
		}
	}
}
static const char *region_name(uint32_t at, uint32_t *off)
{
	static const char *const names[] = { "the map's caches +0x390fc",
					     "the getters' outputs +0x39260",
					     "the counters +0x3942c",
					     "the pick counter +0x39448",
					     "the light pointers +0x3945c",
					     "the device's world copy +0x93c",
					     "the sun's copy" };
	for (uint32_t i = 0, b = 0; i < NREGIONS; b += REGIONS[i].bytes, ++i)
		if (at < b + REGIONS[i].bytes)
			return *off = at - b, names[i];
	return *off = at, "?";
}

static struct {
	int pending; /* the game's body runs (its draws traced) */
	uint32_t mgr, dev;
	/* the device calls since the hook, and the body's */
	uint32_t touch, walk_touch;
	/* a DrawPrimitive from elsewhere came before the next pick */
	int interrupted;
	/*
	 * the device's state at the body's end, before the body and at the
	 * game's end: made once
	 */
	uint8_t *fin, *s0, *now_st;
	uint8_t before[REGION_BYTES], walk[REGION_BYTES], now[REGION_BYTES];
} g_d;

static void dry_touch(void)
{
	++g_d.touch;
}

static void dry_dp(uint32_t prim, uint32_t start, uint32_t count, int site)
{
	if (!g_rec_to)
		return;
	if (!site) {
		/* (another's draw: the game's body is over) */
		g_d.interrupted = 1;
		g_rec_to = NULL;
		return;
	}
	rec_draw(g_rec_to, prim, start, count);
}

static void dry_bad(const char *what)
{
	if (!g_n.dry_bad++)
		snprintf(g_n.dry_first, sizeof(g_n.dry_first), "%s", what);
	if (g_n.dry_bad <= 4)
		rt_log("[gxworld] dry: different: %s\n", what);
}

/*
 * the game's body against the walk's: at the next pick (at_pick 1), or the
 * frame's end
 */
static void dry_finish(int at_pick)
{
	if (!g_d.pending)
		return;
	g_d.pending = 0;
	g_rec_to = NULL;
	d3d8_set_dp_trace(NULL, 0, 0);
	d3d8_set_state_touch(NULL);
	const uint32_t sb = d3d8_state_bytes();
	char what[320], d[160];

	what[0] = 0;
	if (g_rec_walk.n != g_rec_game.n)
		snprintf(what, sizeof(what), "draws %u, the game's %u",
			 g_rec_walk.n, g_rec_game.n);
	for (uint32_t i = 0; !what[0] && i < g_rec_walk.n; ++i) {
		if (memcmp(g_rec_walk.dp + 3 * i, g_rec_game.dp + 3 * i, 12))
			snprintf(
				what, sizeof(what),
				"draw %u: (%u, %u, %u), the game's (%u, %u, %u)",
				i, g_rec_walk.dp[3 * i],
				g_rec_walk.dp[3 * i + 1],
				g_rec_walk.dp[3 * i + 2], g_rec_game.dp[3 * i],
				g_rec_game.dp[3 * i + 1],
				g_rec_game.dp[3 * i + 2]);
		else if (d3d8_state_diff(g_rec_walk.st + (size_t)i * sb,
					 g_rec_game.st + (size_t)i * sb, d,
					 sizeof(d)))
			snprintf(what, sizeof(what),
				 "draw %u's state: %s (the body's/the game's)",
				 i, d);
	}
	g_n.dry_draws += g_rec_game.n;
	if (g_d.interrupted)
		++g_n.dry_interrupted;
	if (!what[0] && at_pick && !g_d.interrupted &&
	    g_d.touch == g_d.walk_touch) {
		/*
		 * nothing but the game's body since the hook (as many device
		 * calls as the body made): its end, and its writes
		 */
		d3d8_state_save(g_d.now_st);
		if (d3d8_state_diff(g_d.fin, g_d.now_st, d, sizeof(d)))
			snprintf(what, sizeof(what),
				 "the end's state: %s (the body's/the game's)",
				 d);
		regions(g_d.mgr, g_d.dev, g_d.now, 0);
		for (uint32_t k = 0; !what[0] && k < REGION_BYTES; k += 4)
			if (memcmp(g_d.walk + k, g_d.now + k, 4)) {
				uint32_t off;
				const char *n = region_name(k, &off);

				snprintf(
					what, sizeof(what),
					"%s + 0x%x: %02x%02x%02x%02x/%02x%02x%02x%02x (the body's/the game's)",
					n, off, g_d.walk[k + 3],
					g_d.walk[k + 2], g_d.walk[k + 1],
					g_d.walk[k], g_d.now[k + 3],
					g_d.now[k + 2], g_d.now[k + 1],
					g_d.now[k]);
			}
		++g_n.dry_ends;
	} else if (!what[0])
		++g_n.dry_unchecked;
	if (what[0])
		dry_bad(what);
	++g_n.dry_bodies;
}

/*
 * the body without drawing, the device and the guest put back; then the game's
 * body, traced
 */
static void dry_begin(uint32_t mgr, uint32_t inst, uint32_t model,
		      uint32_t list, int moving, uint32_t esp)
{
	const uint32_t sb = d3d8_state_bytes(), dev = rd32(FFXI_SCENE_DEV);

	if (!g_d.fin) {
		/*
		 * (made once, kept: three device states, not one malloc an
		 * instance)
		 */
		uint8_t *b = (uint8_t *)malloc((size_t)3 * sb);

		if (!b)
			return;
		g_d.fin = b;
		g_d.s0 = b + sb;
		g_d.now_st = b + 2 * (size_t)sb;
	}
	uint8_t *s0 = g_d.s0;

	d3d8_state_save(s0);
	/*
	 * (what the body unbinds may have no other reference: kept for the put
	 * back)
	 */
	d3d8_state_hold(s0, 1);
	regions(mgr, dev, g_d.before, 0);
	g_d.touch = 0;
	d3d8_set_state_touch(dry_touch);
	g_rec_walk.n = 0;
	g_rec_to = &g_rec_walk;
	body(mgr, inst, model, list, moving, esp);
	g_rec_to = NULL;
	g_d.walk_touch = g_d.touch;
	d3d8_state_save(g_d.fin);
	regions(mgr, dev, g_d.walk, 0);
	regions(mgr, dev, g_d.before, 1);
	d3d8_state_load(s0);
	d3d8_state_hold(s0, 0);
	g_d.mgr = mgr, g_d.dev = dev, g_d.touch = 0, g_d.interrupted = 0,
	g_d.pending = 1;
	g_rec_game.n = 0;
	g_rec_to = &g_rec_game;
	d3d8_set_dp_trace(dry_dp, FFXI_SCENE_ZONE_DRAW,
			  FFXI_SCENE_ZONE_DRAW_END);
}
#endif /* HAVE_GXWORLD */

uint32_t gxworld_dry_held(void)
{
#ifdef HAVE_GXWORLD
	const size_t sb = d3d8_state_bytes();

	return (uint32_t)((g_d.fin ? 3 * sb : 0) +
			  ((size_t)g_rec_walk.cap + g_rec_game.cap) *
				  (sb + 12));
#else
	return 0;
#endif
}

#if !defined(ZGX_BUILT)
/* (zonegx: not in this build, the Wii's alone) */
int gxworld_zonegx_set(int on)
{
	return on ? -1 : 0;
}
int gxworld_zonegx_get(void)
{
	return 0;
}
#endif

int gxworld_in_body;

uint32_t gxworld_pick(Guest *g, uint32_t model)
{
#ifdef HAVE_GXWORLD
	if (!g_ready)
		return model;
	if (g_dry)
		/*
		 * (the last instance's body: the game's is over, only the
		 * walk's own code since)
		 */
		dry_finish(1);
	if (!model)
		return 0;
	++g_n.picks;
	int why = why_left(model);

	if (why >= 0)
		return ++g_n.left[why], model;
	const uint32_t mgr = g->ebp, inst = g->ecx,
		       list = rd32(g->esp + STACK_LIGHTS);
	const int moving = rd32(g->esp + STACK_MOVING) != 0;
	uint64_t t0 = g_log ? rt_monotonic_ns() : 0;
#if defined(ZGX_BUILT)
	if (__builtin_expect((g_zg.on | g_zg.dry_every) != 0, 0) && !g_dry &&
	    zg_pick(mgr, inst, model, list, moving, g->esp)) {
		if (g_log)
			g_n.body_ns += rt_monotonic_ns() - t0;
		return 0;
	}
#endif
	if (g_dry) {
		dry_begin(mgr, inst, model, list, moving, g->esp);
		if (g_log)
			g_n.body_ns += rt_monotonic_ns() - t0;
		return model;
	}
	gxworld_in_body = 1;
	body(mgr, inst, model, list, moving, g->esp);
	gxworld_in_body = 0;
	if (g_log)
		g_n.body_ns += rt_monotonic_ns() - t0;
	++g_n.taken;
	return 0;
#else
	(void)g;
	return model;
#endif
}

void gxworld_setup(void)
{
	memset(&g_n, 0, sizeof(g_n));
	g_paused = 0;
	g_ready = 0;
#if defined(FFXI_WII)
	/* gxworld on by default on the Wii, as zone4's ground */
	g_mode = env_int("FFXI_GX_WORLD", 1);
#else
	g_mode = env_int("FFXI_GX_WORLD", 0);
#endif
	g_dry = env_int("FFXI_GX_WORLD_DRY", 0);
	g_log = env_int("FFXI_GX_WORLD_LOG", 0);
	g_lodlog = env_int("FFXI_LODLOG", 0) != 0;
	memset(&g_lv, 0, sizeof(g_lv));
	g_cull = env_int("FFXI_GX_ZONECULL", 0) != 0;
	if (!g_mode && !g_dry)
		return;
#ifdef HAVE_GXWORLD
	if (g_dry && g_mode)
		rt_log("[gxworld] FFXI_GX_WORLD_DRY=1 with FFXI_GX_WORLD=1: the dry check alone (the game draws)\n"),
			g_mode = 0;
	g_ready = 1;
	g_n.since = rt_monotonic_ns();
	/*
	 * (FFXI_GPU_TIMES: the body's draws have no guest stack; their site the
	 * hook in DrawBGModel, DrawBGModel up)
	 */
	d3d8_set_host_site((uint64_t)FFXI_SCENE_ZONE_DRAW << 32 |
			   FFXI_HOOK_LOD_PICK);
#if defined(ZGX_BUILT)
	zg_setup();
#endif
	rt_log("[gxworld] %s\n",
	       g_dry ? "the dry check: the game draws its zone, DrawBGModel's body run here first without drawing and compared (FFXI_GX_WORLD_DRY=1)" :
		       "the zone's instances drawn here: DrawBGModel's body after its pick (gxworld, FFXI_GX_WORLD=1)");
#else
	rt_log("[gxworld] FFXI_GX_WORLD: build %s has no gxworld addresses (lod_pick, scene_*, chars_b_double, zone_sun_copy); the game draws its zone\n",
	       FFXI_BUILD);
	g_mode = g_dry = 0;
#endif
}

int gxworld_on(void)
{
	return g_ready;
}

int gxworld_pause(int paused)
{
	if (!g_ready || g_dry)
		return -1;
	if (g_paused != !!paused)
		rt_log("[gxworld] gxworld %s (a lever)\n",
		       paused ? "paused: every instance DrawBGModel's own" :
				"back");
	g_paused = !!paused;
	return 0;
}

int gxworld_paused(void)
{
	return g_paused;
}

int gxworld_cull_set(int on)
{
	if (!g_ready || g_dry)
		return -1;
	if (g_cull != !!on)
		rt_log("[gxworld] zonecull %s (a lever)\n",
		       on ? "on: a submesh whose box is outside the frustum is not drawn" :
			    "off");
	g_cull = !!on;
	return 0;
}
int gxworld_cull_get(void)
{
	return g_cull;
}

void gxworld_frame(void)
{
	if (!g_ready)
		return;
#ifdef HAVE_GXWORLD
	if (g_dry)
		dry_finish(0);
#endif
	++g_frame;
	uint64_t now = rt_monotonic_ns();

	if (g_lodlog) {
		if (!g_lv.since)
			g_lv.since = now;
		if (++g_lv.frames >= 2 && now - g_lv.since >= 2000000000ull) {
			static const char *const name[LV_N] = { "near", "mid",
								"far",
								"one model" };
			const double fr = (double)g_lv.frames;

			rt_log("[gxworld] lod: a frame, the body's draws by the level drawn:");
			for (int k = 0; k < LV_N; ++k)
				rt_log("%s %s %.1f (%.0f vertices; the processor's %.1f draws, %.0f vertices)",
				       k ? "," : "", name[k],
				       g_lv.draws[k] / fr, g_lv.verts[k] / fr,
				       g_lv.cpu_draws[k] / fr,
				       g_lv.cpu_verts[k] / fr);
			rt_log("\n");
			memset(&g_lv, 0, sizeof(g_lv));
			g_lv.since = now;
		}
	}
#if defined(ZGX_BUILT)
	zg_frame_log(now);
#endif
	if (!g_log || now - g_n.since < 2000000000ull)
		return;
	double s = (double)(now - g_n.since) * 1e-9;

	rt_log("[gxworld] %.1f s: picks %u, taken %u (%u submeshes, %u draws, %u without a buffer; the body %.2f ms), left: %s %u, %s %u, %s %u, %s %u, %s %u; zonecull %s: %u of the submeshes with a box, %u outside the frustum (%u primitives), %u culled; the runtime's trims: the sun held %u, boxes kept %u (made %u)",
	       s, g_n.picks, g_n.taken, g_n.subs, g_n.draws, g_n.nodraw,
	       (double)g_n.body_ns * 1e-6, WHY[0], g_n.left[0], WHY[1],
	       g_n.left[1], WHY[2], g_n.left[2], WHY[3], g_n.left[3], WHY[4],
	       g_n.left[4], g_cull ? "on" : "off", g_n.boxed, g_n.outside,
	       g_n.outside_prims, g_n.culled, g_sun_held, g_boxm_hits,
	       g_boxm_made);
	g_sun_held = g_boxm_hits = g_boxm_made = 0;
	if (g_dry)
		rt_log("; dry: bodies compared %u (%u of the game's draws), different %u%s%s; ends compared %u, not (another's device calls between) %u, of them a draw of another's %u; held %u KB\n",
		       g_n.dry_bodies, g_n.dry_draws, g_n.dry_bad,
		       g_n.dry_bad ? ", the first: " : "",
		       g_n.dry_bad ? g_n.dry_first : "", g_n.dry_ends,
		       g_n.dry_unchecked, g_n.dry_interrupted,
		       gxworld_dry_held() >> 10);
	else
		rt_log("\n");
#if defined(FFXI_WII)
	if (xi_zone_time_on)
		reported_picks += g_n.picks;
#endif
	memset(&g_n, 0, sizeof(g_n));
	g_n.since = now;
}
