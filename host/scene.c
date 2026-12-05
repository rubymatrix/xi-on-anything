/*
 * The scene renderer. It draws the zone from the game's own data
 * (gfx_world_draw) instead of from its D3D8 draws. Defaults to 1 on desktop
 * back ends with gfx_world_supported() (fx.txt "scene", FFXI_FX_SCENE): 0 off,
 * 1 lights per vertex as the game does, 2 lights per pixel.
 *
 * The game walks its zone (CTsZoneMap, 1017b510) and picks a model by distance
 * for each instance that passes its distance and frustum tests. host64's
 * level-of-detail hook runs right after that pick (1017cb9c) and hands the
 * instance here. We record the instance (world matrix, model, raster flags,
 * environment, point lights) and return model 0, so the game draws none of it.
 * The batch is drawn before the next piece of work (d3d8_set_world_flush), so
 * the game's doors, characters and effects still land after it in the same
 * target and depth. Morphing (kind 2) models stay the game's. Submeshes
 * without a texture draw white, and submeshes without a vertex buffer are
 * skipped as the game does. A bump-mapped model (kind 3, the game's Bump
 * Mapping setting) is taken like kind 1.
 *
 * Lighting comes from the same places as the game's fixed-function draw
 * (1017c9c0): the environment's sun and moon, ambient and fog through
 * the game's getters, the windowed brightness factor through 1000be50, and four
 * point lights from the instance's handles. The game keeps a point light in its
 * D3D slot while the next instance's handle is unchanged or names an unlit
 * light. We follow that, in draw order.
 *
 * All addresses are the 2026-09-03 build's (recomp/meta/builds.json "scene_*").
 * A build without them never turns this on. Design: docs, "FFXI Scene Data and
 * a Replacement Renderer", Phase 0.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#include "build.h"
#include "../runtime/portable/winapi/d3d8.h"
#include "gfx.h"
/* -DGFX_QUEUE: characters' buffers and draws use the render queue */
#include "../runtime/portable/gfx/gfx_queue.h"
#include "gthread.h"
#include "gwin.h"
#ifdef FFXI_WII
#include "gxchars.h"
#endif
#include "scene.h"

#if defined(FFXI_SCENE_MGR) && defined(FFXI_SCENE_DEV) &&                 \
	defined(FFXI_SCENE_LIGHT_FACTOR) && defined(FFXI_SCENE_FOG) &&    \
	defined(FFXI_SCENE_SUN) && defined(FFXI_SCENE_SUN_PAIR) &&        \
	defined(FFXI_SCENE_AMBIENT) && defined(FFXI_SCENE_ZBIAS_BLEND) && \
	defined(FFXI_SCENE_ZBIAS_OPAQUE) && defined(FFXI_HOOK_LOD_PICK)
#define HAVE_SCENE 1
#endif
/*
 * The characters can run without the zone's addresses. FFXI_SCENE_CHARS=1 draws
 * them alone while the game draws its zone (2025-12-26 has the characters'
 * addresses but not the zone's).
 */
#if defined(FFXI_WRAP_MESH_DRAW) && defined(FFXI_SCENE_RES_MGR) &&        \
	defined(FFXI_SCENE_RES_GET) && defined(FFXI_SCENE_PALETTE) &&     \
	defined(FFXI_SCENE_BONES) && defined(FFXI_SCENE_ACTOR_LIGHTS) &&  \
	defined(FFXI_SCENE_ACTOR_AMBIENT) &&                              \
	defined(FFXI_SCENE_ACTOR_MATERIAL) && defined(FFXI_SCENE_TINT) && \
	defined(FFXI_SCENE_SHINE) && defined(FFXI_SCENE_SHADOW_MODE) &&   \
	defined(FFXI_SCENE_TEX_MGR) && defined(FFXI_SCENE_TEX_FIND) &&    \
	defined(FFXI_SCENE_DEV) && defined(FFXI_SCENE_LIGHT_FACTOR)
#define HAVE_CHARS 1
/*
 * Stage 1 of environment-mapped materials (1002da20's material record,
 * 2025-12-26). Taken where the back end draws it (gfx_chars_env).
 */
#if defined(FFXI_SCENE_ENV_NORMAL) && defined(FFXI_SCENE_ENV_NORMAL_XF) && \
	defined(FFXI_SCENE_ENV_CUBE) && defined(FFXI_SCENE_ENV_CUBE_XF)
#define HAVE_CHARS_ENV 1
#endif
#endif

/* CTsZoneMap (mgr) and its instances, models and submeshes (2026-09-03) */
enum {
	MGR_VIEW = 0x38d9c, /* D3DMATRIX view, projection after it */
	MGR_PROJ = 0x38ddc,
	MGR_MOVING = 0x38e1c, /* the moving sub-map's matrix (a ship) */
	MGR_BUMP_PATH = 0x3949c, /* 1: zones drawn with the bump shaders */
	MGR_SECOND = 0x394a4, /* a second directional light */
	MGR_DEF_SUN =
		0x39180, /* no env: sun, light 2, ambient, fog rgb/end/start */
	MGR_DEF_SUN2 = 0x391e8,
	MGR_DEF_AMBIENT = 0x39250,
	MGR_DEF_FOGCOL = 0x39254,
	MGR_DEF_FOGEND = 0x39258,
	MGR_DEF_FOGSTART = 0x3925c,
	INST_DEFERRED = 0x0f, /* byte: drawn after the walk (translucent) */
	INST_NORMALIZE = 0x0e,
	INST_WORLD = 0x40,
	INST_INV = 0x80,
	INST_MIRRORED = 0xd4, /* word */
	INST_MODE = 0xd6, /* word: 1 alpha test, 2 clamped addressing */
	INST_ENV = 0xe0,
	INST_LIGHTS = 0xe4, /* 4 handles, 1-based into the light list */
	MODEL_KIND = 0x1c, /* 0 list, 1 strip, 2 morphing, 3 bump */
	MODEL_STRIDE = 0x24,
	MODEL_PRIM = 0x2c,
	MODEL_NGROUPS = 0x44,
	MODEL_GROUPS = 0x60,
	MODEL_ANIM = 0x68,
	SUB_TEX = 0x04,
	SUB_PRIMS = 0x18,
	SUB_BLEND = 0x20,
	SUB_TWOSIDED = 0x24,
	SUB_VB = 0x28,
};

typedef struct Pick {
	uint32_t inst, env;
	float world[16], inv[16], wvp[16];
	uint32_t light
		[GFX_WORLD_LIGHTS]; /* pool entries (D3DLIGHT8 at +8), 0 none */
	uint32_t flags; /* GFX_WORLD_NORMALIZE */
	uint8_t has_wvp;
} Pick;

typedef struct List {
	GfxWorldItem *v;
	uint32_t n, cap;
} List;

static int g_have,
	g_on; /* build and back end can; this frame's setting (1, 2) */
static int g_log; /* FFXI_SCENELOG=1: counts every two seconds */
#ifdef HAVE_SCENE
static int g_cull = 1; /* FFXI_SCENE_CULL=0 disables submesh frustum culling */
#endif
static Pick *g_picks;
static uint32_t g_npicks, g_cappicks;
static List g_opaque, g_blend,
	g_late; /* walk's opaque and blended submeshes; deferred instances' */
static int g_pending, g_flushing;
static uint32_t g_frame_no; /* frames since start (scene_frame) */
static uint32_t g_scratch; /* guest memory for the getters' results */
/*
 * The game's point-light slots as the walk leaves them (1017c9c0): the handles
 * last seen and the lights enabled.
 */
static uint32_t g_slot_list, g_slot_handle[GFX_WORLD_LIGHTS],
	g_slot_light[GFX_WORLD_LIGHTS];
static GfxWorldInst *g_inst;
static GfxWorldLight *g_lights;
static uint32_t g_capinst, g_caplights;
static struct {
	uint32_t picks, left, items, culled, flushes, fx_calls, frames;
	uint32_t left_kind, left_prim, left_tex, left_vb, left_size, left_cap,
		left_anim;
} g_count;

static void list_reserve(List *l, uint32_t need)
{
	if (need <= l->cap)
		return;
	uint32_t cap = l->cap ? l->cap : 1024;

	while (cap < need)
		cap *= 2;
	l->v = (GfxWorldItem *)realloc(l->v, cap * sizeof(*l->v));
	l->cap = cap;
}

static void list_add(List *l, const GfxWorldItem *it)
{
	if (l->n == l->cap)
		list_reserve(l, l->cap ? l->cap * 2 : 1024);
	l->v[l->n++] = *it;
}

static void mat_mul(float *out, const float *a, const float *b)
{
#ifdef __SSE2__
	__m128 b0 = _mm_loadu_ps(b);
	__m128 b1 = _mm_loadu_ps(b + 4);
	__m128 b2 = _mm_loadu_ps(b + 8);
	__m128 b3 = _mm_loadu_ps(b + 12);
	__m128 r0, r1, r2, r3;

	r0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[0]), b0),
				   _mm_mul_ps(_mm_set1_ps(a[1]), b1)),
			_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[2]), b2),
				   _mm_mul_ps(_mm_set1_ps(a[3]), b3)));
	r1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[4]), b0),
				   _mm_mul_ps(_mm_set1_ps(a[5]), b1)),
			_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[6]), b2),
				   _mm_mul_ps(_mm_set1_ps(a[7]), b3)));
	r2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[8]), b0),
				   _mm_mul_ps(_mm_set1_ps(a[9]), b1)),
			_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[10]), b2),
				   _mm_mul_ps(_mm_set1_ps(a[11]), b3)));
	r3 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[12]), b0),
				   _mm_mul_ps(_mm_set1_ps(a[13]), b1)),
			_mm_add_ps(_mm_mul_ps(_mm_set1_ps(a[14]), b2),
				   _mm_mul_ps(_mm_set1_ps(a[15]), b3)));
	_mm_storeu_ps(out, r0);
	_mm_storeu_ps(out + 4, r1);
	_mm_storeu_ps(out + 8, r2);
	_mm_storeu_ps(out + 12, r3);
#else
	float r[16];
	for (int i = 0; i < 4; ++i)
		for (int j = 0; j < 4; ++j)
			r[i * 4 + j] = a[i * 4] * b[j] +
				       a[i * 4 + 1] * b[4 + j] +
				       a[i * 4 + 2] * b[8 + j] +
				       a[i * 4 + 3] * b[12 + j];
	memcpy(out, r, sizeof r);
#endif
}

static int mat_eq(const float a[16], const float b[16])
{
	uint32_t diff = 0;

	for (int i = 0; i < 16; ++i) {
		uint32_t ua, ub;

		memcpy(&ua, &a[i], 4);
		memcpy(&ub, &b[i], 4);
		diff |= ua ^ ub;
	}
	return diff == 0;
}

static void
mat_inv(float *out,
	const float *m) /* general 4x4 (the moving sub-map's instances) */
{
	float inv[16];
	inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] -
		 m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
		 m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
	inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] +
		 m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
		 m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
	inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] -
		 m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
		 m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
	inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] +
		  m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
		  m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
	inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] +
		 m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
		 m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
	inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] -
		 m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
		 m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
	inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] +
		 m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
		 m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
	inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] -
		  m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
		  m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
	inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] -
		 m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
		 m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
	inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] +
		 m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
		 m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
	inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] -
		  m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
		  m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
	inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] +
		  m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
		  m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
	inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] +
		 m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
		 m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
	inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] -
		 m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
		 m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
	inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] +
		  m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
		  m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
	inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] -
		  m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
		  m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
	float det =
		m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
	det = det != 0.0f ? 1.0f / det : 0.0f;
	for (int i = 0; i < 16; ++i)
		out[i] = inv[i] * det;
}

static void read_mat(float *m, uint32_t a)
{
#if defined(RT_GUEST_WINDOW) && !defined(FFXI_WII)
	memcpy(m, GUEST_PTR(a), 64);
#else
	for (int i = 0; i < 16; ++i)
		m[i] = rdf32(a + 4u * i);
#endif
}

#ifdef HAVE_SCENE
static uint32_t shadow_zone_key(uint32_t mgr);

/*
 * Per-zone submesh AABB and model metadata caches, plus a per-batch texture
 * lookup cache. Cleared on zone change; batch-resolved GPU handles expire
 * after every flush or frame end so released D3D8 objects are never reused.
 */
enum {
	SUB_BOX_SLOTS = 4096,
	SUB_BOX_MASK = SUB_BOX_SLOTS - 1,
	ZMODEL_SLOTS = 4096,
	ZMODEL_MASK = ZMODEL_SLOTS - 1,
	ZTEX_SLOTS = 256,
	ZTEX_MASK = ZTEX_SLOTS - 1,
	ZONE_MAX_GROUPS = 4096,
	ZONE_MAX_SUBS = 16384,
};

enum {
	ZLEFT_NONE = 0,
	ZLEFT_KIND,
	ZLEFT_PRIM,
	ZLEFT_TEX,
	ZLEFT_VB,
	ZLEFT_SIZE,
	ZLEFT_CAP,
};

struct sub_box {
	uint32_t vb, count, prim;
	float center[3], extent[3];
	uint8_t used, valid;
};

struct zone_sub {
	uint32_t texo, vb, count, need;
	uint8_t blend, twosided, has_box;
	float center[3], extent[3];
	GfxTex *tex;
	GfxBuf *buf;
	GfxSampler samp;
};

struct zone_model {
	uint32_t model, kind, prim, ngroups, groups;
	uint32_t g0_nsub, g0_subs;
	uint32_t sub_at, nsub;
	uint32_t res_batch;
	uint8_t batch_ok, fail_why;
};

struct zone_tex_slot {
	uint32_t batch, iface;
	GfxTex *tex;
	GfxSampler samp;
};

static struct sub_box *g_sboxes;
static uint32_t g_nsboxes;
static struct zone_model *g_zmodels;
static uint32_t g_nzmodels;
static struct zone_sub *g_zsubs;
static uint32_t g_nzsubs, g_capzsubs;
static struct zone_sub *g_zsub_tmp;
static uint32_t g_zsub_tmp_cap;
static GfxTex *g_zone_white;
static struct zone_tex_slot g_ztex[ZTEX_SLOTS];
static uint32_t g_zm_zone_key;
static uint32_t g_batch_no = 1;
static uint32_t g_pick_batch;
static float g_pick_view[16], g_pick_proj[16], g_pick_vp[16];
static int g_pick_vp_ok;

static void zone_cache_clear(void)
{
	if (g_sboxes)
		memset(g_sboxes, 0, SUB_BOX_SLOTS * sizeof(*g_sboxes));
	g_nsboxes = 0;
	if (g_zmodels)
		memset(g_zmodels, 0, ZMODEL_SLOTS * sizeof(*g_zmodels));
	g_nzmodels = 0;
	g_nzsubs = 0;
}

static void batch_advance(void)
{
	if (++g_batch_no == 0) {
		g_batch_no = 1;
		memset(g_ztex, 0, sizeof(g_ztex));
		if (g_zmodels)
			for (uint32_t i = 0; i < ZMODEL_SLOTS; ++i)
				g_zmodels[i].res_batch = 0;
		g_pick_batch = 0;
	}
}

static void zone_default_sampler(GfxSampler *s)
{
	memset(s, 0, sizeof(*s));
	s->addr_u = 1;
	s->addr_v = 1;
	s->addr_w = 1;
	s->mag = 2;
	s->min = 2;
}

static GfxTex *zone_white_tex(void)
{
	if (!g_zone_white) {
		GfxTex *t =
			gfx_tex_create(GFX_TEX_2D, 21, 1, 1, 1, GFX_USE_SAMPLE);

		if (t) {
			uint32_t px = 0xffffffffu;

			gfx_tex_upload(t, 0, 0, &px, 4);
			g_zone_white = t;
		}
	}
	return g_zone_white;
}

static void zone_left_note(int why, int anim)
{
	++g_count.left;
	if (anim)
		++g_count.left_anim;
	switch (why) {
	case ZLEFT_KIND:
		++g_count.left_kind;
		break;
	case ZLEFT_PRIM:
		++g_count.left_prim;
		break;
	case ZLEFT_TEX:
		++g_count.left_tex;
		break;
	case ZLEFT_VB:
		++g_count.left_vb;
		break;
	case ZLEFT_SIZE:
		++g_count.left_size;
		break;
	case ZLEFT_CAP:
		++g_count.left_cap;
		break;
	default:
		break;
	}
}

static GfxTex *zone_tex_resolve(uint32_t iface, GfxSampler *samp_out)
{
	if (!iface)
		return NULL;
	uint32_t h = ((iface >> 3) * 2654435761u) & ZTEX_MASK;
	struct zone_tex_slot *e = &g_ztex[h];

	if (e->batch == g_batch_no && e->iface == iface) {
		*samp_out = e->samp;
		return e->tex;
	}
	GfxTex *t = d3d8_world_texture(iface);

	if (!t)
		return NULL;
	GfxSampler s;

	memset(&s, 0, sizeof(s));
	d3d8_world_sampler(iface, &s);
	e->batch = g_batch_no;
	e->iface = iface;
	e->tex = t;
	e->samp = s;
	*samp_out = s;
	return t;
}

static int sub_box_get(uint32_t vb, uint32_t prim, uint32_t count,
		       float center[3], float extent[3])
{
	if (!g_sboxes) {
		g_sboxes = (struct sub_box *)calloc(SUB_BOX_SLOTS,
						    sizeof(*g_sboxes));
		if (!g_sboxes)
			return 0;
	}
	if (g_nsboxes >= (SUB_BOX_SLOTS * 3) / 4) {
		memset(g_sboxes, 0, SUB_BOX_SLOTS * sizeof(*g_sboxes));
		g_nsboxes = 0;
	}
	uint32_t h = ((vb >> 3) * 2654435761u ^ count * 2246822519u ^
		      prim * 668265263u) &
		     SUB_BOX_MASK;

	for (uint32_t k = 0; k < SUB_BOX_SLOTS; ++k) {
		struct sub_box *e = &g_sboxes[(h + k) & SUB_BOX_MASK];

		if (e->used) {
			if (e->vb == vb && e->count == count &&
			    e->prim == prim) {
				if (e->valid) {
					memcpy(center, e->center, 12);
					memcpy(extent, e->extent, 12);
				}
				return e->valid;
			}
			continue;
		}
		uint32_t nverts = prim == GFX_TRIANGLESTRIP ? count + 2u :
							      count * 3u;
		uint32_t vsize = 0;
		uint32_t vmem = d3d8_world_vmem(vb, &vsize);
		int ok = 0;
		float lo[3] = { 1e30f, 1e30f, 1e30f };
		float hi[3] = { -1e30f, -1e30f, -1e30f };

		if (vmem && nverts && (uint64_t)nverts * 36u <= vsize) {
			ok = 1;
#if defined(RT_GUEST_WINDOW) && !defined(FFXI_WII)
			const uint8_t *vp = (const uint8_t *)GUEST_PTR(vmem);

			for (uint32_t vi = 0; vi < nverts; ++vi, vp += 36) {
				float p[3];

				memcpy(p, vp, 12);
				if (!isfinite(p[0]) || !isfinite(p[1]) ||
				    !isfinite(p[2])) {
					ok = 0;
					break;
				}
				if (p[0] < lo[0])
					lo[0] = p[0];
				if (p[0] > hi[0])
					hi[0] = p[0];
				if (p[1] < lo[1])
					lo[1] = p[1];
				if (p[1] > hi[1])
					hi[1] = p[1];
				if (p[2] < lo[2])
					lo[2] = p[2];
				if (p[2] > hi[2])
					hi[2] = p[2];
			}
#else
			for (uint32_t vi = 0; vi < nverts; ++vi) {
				uint32_t a = vmem + vi * 36u;
				float x = rdf32(a), y = rdf32(a + 4u),
				      z = rdf32(a + 8u);

				if (!isfinite(x) || !isfinite(y) ||
				    !isfinite(z)) {
					ok = 0;
					break;
				}
				if (x < lo[0])
					lo[0] = x;
				if (x > hi[0])
					hi[0] = x;
				if (y < lo[1])
					lo[1] = y;
				if (y > hi[1])
					hi[1] = y;
				if (z < lo[2])
					lo[2] = z;
				if (z > hi[2])
					hi[2] = z;
			}
#endif
		}
		e->vb = vb;
		e->count = count;
		e->prim = prim;
		e->used = 1;
		e->valid = (uint8_t)ok;
		++g_nsboxes;
		if (ok) {
			for (int a = 0; a < 3; ++a) {
				e->center[a] = 0.5f * (lo[a] + hi[a]);
				e->extent[a] = 0.5f * (hi[a] - lo[a]);
			}
			memcpy(center, e->center, 12);
			memcpy(extent, e->extent, 12);
		}
		return ok;
	}
	return 0;
}

/*
 * Six D3D8 clip planes (-w <= x, y <= w, 0 <= z <= w) from row-major wvp.
 * Side planes carry a 0.2% guard band for pixel-centre fixup and rounding.
 * Near and far stay exact because z/w approaches f/(f-n) asymptotically.
 */
static void frustum_planes(const float m[16], float pl[6][4], float apl[6][3])
{
	const float g = 1.002f;

	pl[0][0] = g * m[3] + m[0];
	pl[0][1] = g * m[7] + m[4];
	pl[0][2] = g * m[11] + m[8];
	pl[0][3] = g * m[15] + m[12];

	pl[1][0] = g * m[3] - m[0];
	pl[1][1] = g * m[7] - m[4];
	pl[1][2] = g * m[11] - m[8];
	pl[1][3] = g * m[15] - m[12];

	pl[2][0] = g * m[3] + m[1];
	pl[2][1] = g * m[7] + m[5];
	pl[2][2] = g * m[11] + m[9];
	pl[2][3] = g * m[15] + m[13];

	pl[3][0] = g * m[3] - m[1];
	pl[3][1] = g * m[7] - m[5];
	pl[3][2] = g * m[11] - m[9];
	pl[3][3] = g * m[15] - m[13];

	pl[4][0] = m[2];
	pl[4][1] = m[6];
	pl[4][2] = m[10];
	pl[4][3] = m[14];

	pl[5][0] = m[3] - m[2];
	pl[5][1] = m[7] - m[6];
	pl[5][2] = m[11] - m[10];
	pl[5][3] = m[15] - m[14];

	for (int k = 0; k < 6; ++k) {
		apl[k][0] = fabsf(pl[k][0]);
		apl[k][1] = fabsf(pl[k][1]);
		apl[k][2] = fabsf(pl[k][2]);
	}
}

static int frustum_outside(const float pl[6][4], const float apl[6][3],
			   const float c[3], const float e[3])
{
	for (int k = 0; k < 6; ++k) {
		float dist = pl[k][0] * c[0] + pl[k][1] * c[1] +
			     pl[k][2] * c[2] + pl[k][3];
		float rad =
			apl[k][0] * e[0] + apl[k][1] * e[1] + apl[k][2] * e[2];

		if (dist + rad < -1e-3f)
			return 1;
	}
	return 0;
}

static int zone_sub_tmp_grow(uint32_t need)
{
	if (need <= g_zsub_tmp_cap)
		return 1;
	uint32_t cap = g_zsub_tmp_cap ? g_zsub_tmp_cap * 2 : 256;

	while (cap < need)
		cap *= 2;
	struct zone_sub *nt =
		(struct zone_sub *)realloc(g_zsub_tmp, cap * sizeof(*nt));

	if (!nt)
		return 0;
	g_zsub_tmp = nt;
	g_zsub_tmp_cap = cap;
	return 1;
}

static int zone_collect_subs(uint32_t prim, uint32_t ngroups, uint32_t groups,
			     uint32_t *out_n, int *out_why)
{
	uint32_t n = 0;

	for (uint32_t gi = 0; gi < ngroups; ++gi) {
		uint32_t g = groups + gi * 0x24;
		uint32_t nsub = rd32(g), subs = rd32(g + 4);

		if ((int32_t)nsub <= 0 || !subs)
			continue;
		if (nsub > ZONE_MAX_SUBS) {
			*out_why = ZLEFT_CAP;
			return 0;
		}
		for (uint32_t si = 0; si < nsub; ++si) {
			uint32_t s = subs + si * 0xc0;
			uint32_t count = rd32(s + SUB_PRIMS);
			uint32_t vb = rd32(s + SUB_VB);

			if (!count || !vb)
				continue;
			uint64_t nverts = prim == GFX_TRIANGLESTRIP ?
						  (uint64_t)count + 2u :
						  (uint64_t)count * 3u;
			uint64_t need64 = nverts * 36u;
			uint32_t size = 0;
			GfxBuf *b = d3d8_world_vbuf(vb, &size);

			if (!b) {
				*out_why = ZLEFT_VB;
				return 0;
			}
			if (need64 > size) {
				*out_why = ZLEFT_SIZE;
				return 0;
			}
			uint32_t texo = rd32(s + SUB_TEX);
			uint32_t iface = texo ? rd32(texo + 0x40) : 0;

			if (texo && !iface)
				iface = rd32(texo + 0x44);
			GfxSampler samp;
			GfxTex *t;

			if (iface) {
				t = zone_tex_resolve(iface, &samp);
				if (!t) {
					*out_why = ZLEFT_TEX;
					return 0;
				}
			} else {
				/*
				 * The game calls SetTexture(0, NULL) here; a
				 * 1x1 white texture gives the same vertex-only
				 * result on every back end.
				 */
				t = zone_white_tex();
				zone_default_sampler(&samp);
			}
			if (n == ZONE_MAX_SUBS || !zone_sub_tmp_grow(n + 1)) {
				*out_why = ZLEFT_CAP;
				return 0;
			}
			struct zone_sub *sub = &g_zsub_tmp[n++];

			sub->texo = texo;
			sub->vb = vb;
			sub->count = count;
			sub->need = (uint32_t)need64;
			sub->blend = rd16(s + SUB_BLEND) != 0;
			sub->twosided = rd16(s + SUB_TWOSIDED) != 0;
			sub->has_box = (uint8_t)sub_box_get(
				vb, prim, count, sub->center, sub->extent);
			sub->tex = t;
			sub->buf = b;
			sub->samp = samp;
		}
	}
	*out_n = n;
	return 1;
}

static void zone_model_refresh(struct zone_model *zm)
{
	int ok = 1, why = ZLEFT_NONE;
	struct zone_sub *subs = g_zsubs + zm->sub_at;

	for (uint32_t i = 0; i < zm->nsub; ++i) {
		struct zone_sub *sub = &subs[i];
		uint32_t size = 0;
		GfxBuf *b = d3d8_world_vbuf(sub->vb, &size);

		if (!b) {
			why = ZLEFT_VB;
			ok = 0;
			break;
		}
		if (size < sub->need) {
			why = ZLEFT_SIZE;
			ok = 0;
			break;
		}
		sub->buf = b;
		if (!sub->texo) {
			if (!sub->tex)
				sub->tex = zone_white_tex();
			continue;
		}
		uint32_t iface = rd32(sub->texo + 0x40);

		if (!iface)
			iface = rd32(sub->texo + 0x44);
		if (!iface) {
			sub->tex = zone_white_tex();
			zone_default_sampler(&sub->samp);
			continue;
		}
		GfxTex *t = zone_tex_resolve(iface, &sub->samp);

		if (!t) {
			why = ZLEFT_TEX;
			ok = 0;
			break;
		}
		sub->tex = t;
	}
	zm->batch_ok = (uint8_t)ok;
	zm->fail_why = (uint8_t)why;
	zm->res_batch = g_batch_no;
}

static struct zone_model *zone_model_get(uint32_t model, uint32_t kind,
					 uint32_t prim, uint32_t ngroups,
					 uint32_t groups, int *out_why)
{
	*out_why = ZLEFT_CAP;
	if (!g_zmodels) {
		g_zmodels = (struct zone_model *)calloc(ZMODEL_SLOTS,
							sizeof(*g_zmodels));
		if (!g_zmodels)
			return NULL;
	}
	if (g_nzmodels >= (ZMODEL_SLOTS * 3) / 4)
		zone_cache_clear();
	uint32_t g0_nsub = ngroups ? rd32(groups) : 0;
	uint32_t g0_subs = ngroups ? rd32(groups + 4) : 0;
	uint32_t h = ((model >> 4) * 2654435761u) & ZMODEL_MASK;

	for (uint32_t k = 0; k < ZMODEL_SLOTS; ++k) {
		struct zone_model *zm = &g_zmodels[(h + k) & ZMODEL_MASK];

		if (zm->model == model) {
			if (zm->kind != kind || zm->prim != prim ||
			    zm->ngroups != ngroups || zm->groups != groups ||
			    zm->g0_nsub != g0_nsub || zm->g0_subs != g0_subs) {
				zone_cache_clear();
				zm = &g_zmodels[h];
				goto build;
			}
			if (zm->res_batch != g_batch_no)
				zone_model_refresh(zm);
			if (!zm->batch_ok) {
				*out_why = zm->fail_why;
				return NULL;
			}
			return zm;
		}
		if (zm->model)
			continue;
build:;
		uint32_t n = 0;

		if (!zone_collect_subs(prim, ngroups, groups, &n, out_why))
			return NULL;
		if (g_nzsubs + n > g_capzsubs) {
			uint32_t cap = g_capzsubs ? g_capzsubs * 2 : 1024;

			while (cap < g_nzsubs + n)
				cap *= 2;
			struct zone_sub *ns = (struct zone_sub *)realloc(
				g_zsubs, cap * sizeof(*g_zsubs));

			if (!ns) {
				*out_why = ZLEFT_CAP;
				return NULL;
			}
			g_zsubs = ns;
			g_capzsubs = cap;
		}
		if (n)
			memcpy(g_zsubs + g_nzsubs, g_zsub_tmp,
			       n * sizeof(*g_zsubs));
		zm->model = model;
		zm->kind = kind;
		zm->prim = prim;
		zm->ngroups = ngroups;
		zm->groups = groups;
		zm->g0_nsub = g0_nsub;
		zm->g0_subs = g0_subs;
		zm->sub_at = g_nzsubs;
		zm->nsub = n;
		zm->res_batch = g_batch_no;
		zm->batch_ok = 1;
		zm->fail_why = ZLEFT_NONE;
		g_nzsubs += n;
		++g_nzmodels;
		return zm;
	}
	return NULL;
}

/*
 * Tracks the walk's point lights as 1017c9c0 enables them. A slot changes only
 * when the instance's handle differs from the last one seen there. Handle 0
 * turns it off. A handle naming a lit light turns the slot to that light. Any
 * other handle leaves it as it was. 'c' lights and lights no effect has
 * registered count as unlit.
 */
static void slot_lights(uint32_t inst, uint32_t list, int deferred,
			uint32_t *out)
{
	if (list != g_slot_list && !deferred) {
		g_slot_list =
			list; /* walk's new slot (MZB): 1017b510 clears all 4 */
		memset(g_slot_handle, 0, sizeof g_slot_handle),
			memset(g_slot_light, 0, sizeof g_slot_light);
	}
	for (int k = 0; k < GFX_WORLD_LIGHTS; ++k) {
		uint32_t h = rd32(inst + INST_LIGHTS + 4u * k);
		if (h == g_slot_handle[k])
			continue;
		g_slot_handle[k] = h;
		if (!h) {
			g_slot_light[k] = 0;
			continue;
		}
		uint32_t e = list ? rd32(list + 4 + (h - 1) * 0x4c) : 0;
		if (e && rd32(e + 8) && rd8(e) != 'c')
			g_slot_light[k] = e;
	}
	memcpy(out, g_slot_light, sizeof g_slot_light);
}

static void pick_vp_load(uint32_t mgr)
{
	g_pick_vp_ok = 0;
	if (!mgr)
		return;
	read_mat(g_pick_view, mgr + MGR_VIEW);
	read_mat(g_pick_proj, mgr + MGR_PROJ);
	if (g_pick_proj[0] != 0.0f && g_pick_proj[5] != 0.0f &&
	    (g_pick_proj[11] != 0.0f || g_pick_proj[15] != 0.0f)) {
		mat_mul(g_pick_vp, g_pick_view, g_pick_proj);
		g_pick_vp_ok = 1;
	}
}

uint32_t scene_zone_pick(uint32_t inst, uint32_t model, uint32_t lights,
			 int moving)
{
	if (!g_on || !model || !inst)
		return model;
	if (g_pick_batch != g_batch_no) {
		uint32_t mgr = rd32(FFXI_SCENE_MGR);

		g_pick_batch = g_batch_no;
		if (mgr) {
			uint32_t zkey = shadow_zone_key(mgr);

			if (zkey != g_zm_zone_key) {
				zone_cache_clear();
				g_zm_zone_key = zkey;
			}
		}
		pick_vp_load(mgr);
	} else if (!g_pick_vp_ok) {
		pick_vp_load(rd32(FFXI_SCENE_MGR));
	}
	int deferred = rd8(inst + INST_DEFERRED) != 0;
	Pick p;
	slot_lights(
		inst, lights, deferred,
		p.light); /* every drawn instance moves the slots, ours too */
	++g_count.picks;
	uint32_t kind = rd32(model + MODEL_KIND),
		 prim = rd32(model + MODEL_PRIM);
	uint32_t ngroups = rd32(model + MODEL_NGROUPS),
		 groups = rd32(model + MODEL_GROUPS);
	/*
	 * A bump-mapped model (kind 3) keeps the strip buffer of kind 1 beside
	 * the one its shaders read, so it is taken as a strip. Morphing models
	 * stay the game's.
	 */
	if (kind == 2 || kind > 3) {
		zone_left_note(ZLEFT_KIND, 0);
		return model;
	}
	if (prim != GFX_TRIANGLELIST && prim != GFX_TRIANGLESTRIP) {
		zone_left_note(ZLEFT_PRIM, 0);
		return model;
	}
	if (rd32(model + MODEL_STRIDE) != 36) {
		zone_left_note(ZLEFT_SIZE, 0);
		return model;
	}
	if ((int32_t)ngroups <= 0)
		return 0;
	if (!groups || ngroups > ZONE_MAX_GROUPS) {
		zone_left_note(ZLEFT_CAP, 0);
		return model;
	}
	uint16_t mirrored = rd16(inst + INST_MIRRORED),
		 mode = rd16(inst + INST_MODE);
	uint32_t inst_flags =
		(mirrored ? GFX_WORLD_MIRRORED : 0) |
		(mode == 1 ? GFX_WORLD_ATEST : 0) |
		(mode == 2 ? GFX_WORLD_CLAMP : 0) |
		(rd8(inst + INST_NORMALIZE) ? GFX_WORLD_NORMALIZE : 0);
	uint32_t anim = rd32(model + MODEL_ANIM);
	const struct zone_sub *subs = NULL;
	uint32_t n = 0;
	int why = ZLEFT_NONE;

	/*
	 * Every submesh must be drawable before the game is told to skip the
	 * instance. Static models reuse their cached submesh list and AABBs.
	 */
	if (!anim) {
		struct zone_model *zm = zone_model_get(model, kind, prim,
						       ngroups, groups, &why);

		if (!zm) {
			zone_left_note(why, 0);
			return model;
		}
		subs = g_zsubs + zm->sub_at;
		n = zm->nsub;
	} else {
		if (!zone_collect_subs(prim, ngroups, groups, &n, &why)) {
			zone_left_note(why, 1);
			return model;
		}
		subs = g_zsub_tmp;
	}
	if (!n)
		return 0;
	p.inst = inst, p.env = rd32(inst + INST_ENV), p.flags = 0;
	p.has_wvp = 0;
	read_mat(p.world, inst + INST_WORLD);
	read_mat(p.inv, inst + INST_INV);
	if (moving) {
		float mv[16];
		read_mat(mv, rd32(FFXI_SCENE_MGR) + MGR_MOVING);
		mat_mul(p.world, p.world, mv);
		mat_inv(p.inv, p.world);
	}
	uint32_t vis = 0;
	float pl[6][4], apl[6][3];
	int do_cull = g_cull && !moving && g_pick_vp_ok;

	if (g_pick_vp_ok) {
		mat_mul(p.wvp, p.world, g_pick_vp);
		p.has_wvp = 1;
		if (do_cull)
			frustum_planes(p.wvp, pl, apl);
	}
	for (uint32_t i = 0; i < n; ++i) {
		const struct zone_sub *sub = &subs[i];

		if (do_cull && sub->has_box &&
		    frustum_outside(pl, apl, sub->center, sub->extent)) {
			++g_count.culled;
			continue;
		}
		GfxWorldItem it;

		it.vb = sub->buf;
		it.tex = sub->tex;
		it.first = 0;
		it.count = sub->count;
		it.prim = prim;
		it.inst = g_npicks;
		it.samp = sub->samp;
		it.flags = (sub->blend ? GFX_WORLD_BLEND : 0) |
			   (sub->twosided ? GFX_WORLD_TWOSIDED : 0) |
			   inst_flags;
		list_add(deferred   ? &g_late :
			 sub->blend ? &g_blend :
				      &g_opaque,
			 &it);
		++vis;
	}
	if (!vis)
		return 0;
	if (g_npicks == g_cappicks) {
		g_cappicks = g_cappicks ? g_cappicks * 2 : 1024;
		g_picks =
			(Pick *)realloc(g_picks, g_cappicks * sizeof *g_picks);
	}
	g_picks[g_npicks++] = p;
	g_count.items += vis;
	g_pending = 1;
	return 0;
}

/* Lighting, through the game's own getters */
static void color4(float *out, uint32_t c) /* D3DCOLOR */
{
	out[0] = (float)((c >> 16) & 255) / 255.0f,
	out[1] = (float)((c >> 8) & 255) / 255.0f,
	out[2] = (float)(c & 255) / 255.0f;
	out[3] = (float)(c >> 24) / 255.0f;
}

/*
 * Applies the windowed brightness factor (1000be50) to a copy of a D3DLIGHT8 in
 * guest memory, as the game's SetLight wrapper (1000bf30) does.
 */
static void light_factor(uint32_t l)
{
	uint32_t dev = rd32(FFXI_SCENE_DEV);
	if (dev)
		guest_thiscall(FFXI_SCENE_LIGHT_FACTOR, dev, 1,
			       (uint32_t[]){ l });
}

static void dir_light(float *dir, float *col,
		      uint32_t l) /* a directional D3DLIGHT8 at l */
{
	float d[3] = { rdf32(l + 0x40), rdf32(l + 0x44), rdf32(l + 0x48) };
	float n = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (rd32(l) != 3 || n <= 0.0f) {
		memset(dir, 0, 16), memset(col, 0, 16);
		return;
	}
	dir[0] = -d[0] / n, dir[1] = -d[1] / n, dir[2] = -d[2] / n,
	dir[3] = 1.0f;
	col[0] = rdf32(l + 4), col[1] = rdf32(l + 8), col[2] = rdf32(l + 12),
	col[3] = 1.0f;
}

typedef struct EnvLight {
	uint32_t env;
	float sun_dir[4], sun_col[4], sun2_dir[4], sun2_col[4], ambient[4],
		fog[4], fog_col[4];
} EnvLight;

#endif /* HAVE_SCENE */
#if defined(HAVE_SCENE) || defined(HAVE_CHARS)
#include "sky.inc"

/*
 * How much it is day, 0 to 1, eased through dusk and dawn. It comes from the
 * sun's height (the environment's +0xa4, placed by the clock). The game's y
 * points down, and the sun is the main light while y is at least 0, so it rises
 * through 0. Returns 1 where the zone's lights are fixed (no sky, no night) or
 * there is no environment.
 */
static float scene_day(void)
{
#ifdef FFXI_SCENE_ENV
	static uint32_t cached_frame = ~0u, cached_env;
	static float cached_day = 1.0f;
	static int last_fixed = -1;
	uint32_t env = rd32(FFXI_SCENE_ENV);

	if (!env)
		return 1.0f;
	if (cached_frame == g_frame_no && cached_env == env)
		return cached_day;
	uint32_t rec = rd32(env + 0x18);
	int fixed = rec && (rd8(rec) & 1);

	if (fixed != last_fixed) {
		gfx_set_fixed_light(fixed);
		last_fixed = fixed;
	}
	float day = 1.0f;

	if (!fixed) {
		float y = sky_sun_y(env);
		float t = (y + 0.05f) / 0.25f;

		t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
		day = t * t * (3.0f - 2.0f * t);
	}
	cached_frame = g_frame_no;
	cached_env = env;
	cached_day = day;
	return day;
#else
	return 1.0f;
#endif
}

/*
 * Grades the sun or moon colour and the ambient for night, never the lamps. As
 * day fades, scales toward night_exposure and shifts cool and grey by
 * night_tint.
 */
static void night_grade(float *c, float day)
{
	static uint32_t night_at = ~0u;
	static float cached_k = 1.0f, cached_tint;

	if (night_at != g_frame_no) {
		night_at = g_frame_no;
		cached_k = gfx_fx_get("night_exposure");
		cached_tint = gfx_fx_get("night_tint");
	}
	float k = cached_k <= 0.0f ? 1.0f : cached_k;
	float tint = cached_tint;
	float n = 1.0f - day, e = 1.0f + (k - 1.0f) * n,
	      w = (tint > 1.0f ? 1.0f :
		   tint < 0.0f ? 0.0f :
				 tint) *
		  n;
	float l = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
	static const float cool[3] = { 0.80f, 0.95f, 1.25f };
	for (int i = 0; i < 3; ++i)
		c[i] = (c[i] + (l * cool[i] - c[i]) * w) * e;
}

#endif
#ifdef HAVE_SCENE
static void env_light(EnvLight *e, uint32_t env, uint32_t mgr)
{
	memset(e, 0, sizeof *e);
	e->env = env;
	uint32_t L1 = g_scratch, L2 = g_scratch + 0x80,
		 V = g_scratch +
		     0x100; /* two lights; colour, end, start, ambient */
	uint32_t amb, fogc;
	float fend, fstart;
	if (env) {
		guest_thiscall(FFXI_SCENE_FOG, env, 4,
			       (uint32_t[]){ V, V + 4, V + 8, 0 });
		fogc = rd32(V), fend = rdf32(V + 4), fstart = rdf32(V + 8);
		/*
		 * Both directional lights, always. The game drops the second
		 * while its bump mapping shaders are on, and those draw
		 * nothing taken here.
		 */
		guest_thiscall(FFXI_SCENE_SUN_PAIR, env, 2,
			       (uint32_t[]){ L1, L2 });
		guest_thiscall(FFXI_SCENE_AMBIENT, env, 2,
			       (uint32_t[]){ V + 12, 0 });
		amb = rd32(V + 12);
	} else {
		memcpy(GUEST_PTR(L1), GUEST_PTR(mgr + MGR_DEF_SUN), 0x68);
		memcpy(GUEST_PTR(L2), GUEST_PTR(mgr + MGR_DEF_SUN2), 0x68);
		amb = rd32(mgr + MGR_DEF_AMBIENT),
		fogc = rd32(mgr + MGR_DEF_FOGCOL);
		fend = rdf32(mgr + MGR_DEF_FOGEND),
		fstart = rdf32(mgr + MGR_DEF_FOGSTART);
	}
	light_factor(L1);
	dir_light(e->sun_dir, e->sun_col, L1);
	sky_turn(e->sun_dir);
	if (env) {
		float k = sky_swap();

		e->sun_col[0] *= k, e->sun_col[1] *= k, e->sun_col[2] *= k;
	}
	light_factor(L2);
	dir_light(e->sun2_dir, e->sun2_col, L2);
	sky_turn(e->sun2_dir);
	color4(e->ambient, amb);
	color4(e->fog_col, fogc);
	float day = scene_day();
	if (day < 1.0f)
		night_grade(e->sun_col, day), night_grade(e->sun2_col, day),
			night_grade(e->ambient, day);
	/* no env: the manager's defaults, keyed by 1, never a guest pointer */
	sky_colours(env ? env : 1, e->ambient, e->sun_col);
	e->fog[0] = fstart, e->fog[1] = fend > fstart ? fend : fstart + 1.0f;
	e->fog[2] =
		gfx_fx_get("fog_modern") > 0.0f ?
			0.0f :
			1.0f; /* modern fog instead (gfx_metal.m scene_fog) */
}

/* Adds a pool light (its D3DLIGHT8 at entry + 8) to the frame's list once. */
static int32_t frame_light(uint32_t entry, uint32_t *seen, uint32_t *nlights)
{
	for (uint32_t i = 0; i < *nlights; ++i)
		if (seen[i] == entry)
			return (int32_t)i;
	if (*nlights == g_caplights)
		return -1;
	uint32_t l = g_scratch + 0x180;
	memcpy(GUEST_PTR(l), GUEST_PTR(entry + 8), 0x68);
	light_factor(l);
	GfxWorldLight *w = &g_lights[*nlights];
	memset(w, 0, sizeof *w);
	w->diffuse[0] = rdf32(l + 4), w->diffuse[1] = rdf32(l + 8),
	w->diffuse[2] = rdf32(l + 12);
	w->ambient[0] = rdf32(l + 0x24), w->ambient[1] = rdf32(l + 0x28),
	w->ambient[2] = rdf32(l + 0x2c);
	w->pos[0] = rdf32(l + 0x34), w->pos[1] = rdf32(l + 0x38),
	w->pos[2] = rdf32(l + 0x3c), w->pos[3] = rdf32(l + 0x4c);
	w->att[0] = rdf32(l + 0x54), w->att[1] = rdf32(l + 0x58),
	w->att[2] = rdf32(l + 0x5c);
	if (rd32(l) != 1 || w->pos[3] <= 0.0f ||
	    w->att[2] <= 0.0f) /* what the SetLight wrapper refuses */
		return -1;
	seen[*nlights] = entry;
	return (int32_t)(*nlights)++;
}

#ifdef HAVE_CHARS
static int chars_frame_of(GfxCharFrame *f, const uint32_t vp[6],
			  const uint32_t gvp[6]);
static void chars_reset(void);
static void chars_shadow_reset(void);
static void chars_shadow_frame(GfxCharFrame *out, const GfxCharFrame *f);
#define CHARS_FRAME(f, vp, gvp) chars_frame_of(f, vp, gvp)
#define CHARS_RESET() chars_reset()
#define CHARS_SHADOW_RESET() chars_shadow_reset()
#define CHARS_SHADOW_FRAME(out, f) chars_shadow_frame(out, f)
#else
#define CHARS_FRAME(f, vp, gvp) 0
#define CHARS_SHADOW_RESET() ((void)0)
#define CHARS_SHADOW_FRAME(out, f) (*(out) = *(f))
#define CHARS_RESET() ((void)0)
#endif

/*
 * Sun and moon shadows (doc phase 3, gfx_shadow_begin).
 *
 * Four cascades round the camera, out to scene_shadow_far. Each is a square of
 * fixed size in a light space built from the main light's direction (the
 * environment's +0x14c). That is the sun while it is up, else the moon, which
 * the game eases 10% a frame. The maps are drawn from that light tilted south
 * and kept off the horizon (shadow_cast); the draws are lit by the light
 * itself.
 *
 * scene_shadow_roll picks how the maps follow the moving light:
 * - 0: the direction is held until it turns scene_shadow_step degrees or the
 *   sun and moon swap. Then every cascade is redrawn, one a frame.
 * - 1: one cascade a frame, always, from that frame's light: 0, 1, 0, 2 ...
 * - 2: cascade 0 every frame and one other a frame, round robin.
 * - 3: cascade k when its own light is off by scene_shadow_fine x 2^k
 *   degrees. Far cascades' shadows are far away, so they can lag more.
 *   Cascade 0 when due, and at most one other a frame, the one furthest past
 *   its step. Without gfx_shadow_multi, one cascade a frame in all.
 * Each cascade keeps the light it was drawn from for its normal offset.
 *
 * A cascade's centre is the camera's place snapped to whole texels. It stays
 * until the camera moves a quarter of the cascade's reach. So texels never
 * slide under a still camera, and the zone's layer is redrawn then too,
 * nearest first. After a camera jump, or with cascade 0 not drawn, every
 * stale cascade is drawn at once where the back end can (gfx_shadow_multi).
 * A new zone key without a jump keeps the old maps until each is redrawn.
 *
 * Casters are the zone's instances from both slots' arrays, not the game's
 * visible set, so what stands behind the camera casts too. Each uses the model
 * the game would pick at that distance. Hidden (state 1) and translucent
 * instances, blended submeshes, the moving sub-map and morphing models do not
 * cast. Characters cast every frame (gfx_metal.m's own layer).
 */
enum {
	ENV_MAIN_DIR =
		0x14c, /* float3: main light direction (D3D's: where it goes) */
	ENV_RECORD =
		0x18, /* blended weather record; byte 0 bit 0: fixed (no sky) */
	SLOT_BASE = 0x60,
	SLOT_SIZE = 0x78,
	SLOT_COUNT = 0x24,
	SLOT_INSTS = 0x28,
	INST_SIZE = 0x16c,
	INST_STATE = 0x08,
	INST_POS = 0x1c,
	INST_LOD_NEAR =
		0xc8, /* distance² from near model to mid, then to far */
	INST_LOD_FAR = 0xcc,
	INST_BOX = 0xf4, /* 8 world corners */
	MGR_CAM = 0x390f0,
};
static const float k_shadow_reach[GFX_SHADOW_CASCADES] = {
	0.06f, 0.18f, 0.45f, 1.0f
}; /* of scene_shadow_far */

static struct {
	float L[3]; /* toward the light the maps are drawn from, as held */
	float R[3], U[3],
		F[3]; /* the light space: across, up, away from the light */
	uint32_t stale; /* cascades to draw again: the light stepped */
	uint32_t zone_key, size, nc; /* what the cascades were drawn for */
	float far;
	float centre[GFX_SHADOW_CASCADES][3]; /* in light space */
	GfxShadowCascade c[GFX_SHADOW_CASCADES];
	uint32_t frame; /* frame the zone layer was last drawn (one a frame) */
	uint32_t next; /* roll: the next of cascades 1-3 */
	float cam[3]; /* the camera last frame */
	int cam_known;
	int was_on;
	int why; /* SUN_SEEN and the rest, as last told (sun_unseen) */
	float up, turn; /* the light's own height (sine), shadow_turn's dip */
	float *world;
	uint32_t nworld, capworld;
	List items;
	struct {
		uint32_t redraws, casters, items, steps;
	} count;
} g_sh;

static float dot3(const float *a, const float *b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void cross3(float *o, const float *a, const float *b)
{
	float r[3] = { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
		       a[0] * b[1] - a[1] * b[0] };
	memcpy(o, r, sizeof r);
}

static void norm3(float *v)
{
	float n = sqrtf(dot3(v, v));
	if (n > 0.0f)
		v[0] /= n, v[1] /= n, v[2] /= n;
}

/*
 * Builds the light space for toward-light L: F points away from the light, R
 * and U across it, built from the world axis least along it.
 */
static void shadow_basis(const float *L)
{
	memcpy(g_sh.L, L, sizeof g_sh.L);
	g_sh.F[0] = -L[0], g_sh.F[1] = -L[1], g_sh.F[2] = -L[2];
	float ax[3] = { 0.0f, 0.0f, 0.0f };
	float x = fabsf(L[0]), y = fabsf(L[1]), z = fabsf(L[2]);
	ax[x <= y && x <= z ? 0 : y <= z ? 1 : 2] = 1.0f;
	cross3(g_sh.R, ax, g_sh.F);
	norm3(g_sh.R);
	cross3(g_sh.U, g_sh.F, g_sh.R);
}

/*
 * The light the maps are drawn from, c, for toward-light L: turned
 * scene_shadow_tilt degrees south about the east-west axis, then lifted to at
 * least scene_shadow_low degrees over the horizon with its bearing kept. The
 * world's y points down and z north.
 */
static void shadow_cast(float *c, const float *L)
{
	const float rad = 3.14159265f / 180.0f;
	float tilt = gfx_fx_get("scene_shadow_tilt") * rad,
	      low = gfx_fx_get("scene_shadow_low") * rad;
	float up = -L[1], north = L[2];

	tilt = tilt < -0.8f ? -0.8f : tilt > 0.8f ? 0.8f : tilt;
	c[0] = L[0];
	c[1] = -(up * cosf(tilt) + north * sinf(tilt));
	c[2] = north * cosf(tilt) - up * sinf(tilt);
	if (!(low > 0.0f) || -c[1] >= sinf(low))
		return;
	float h = sqrtf(c[0] * c[0] + c[2] * c[2]);

	if (h < 1e-4f) { /* straight below: no bearing to keep */
		c[0] = 0.0f, c[1] = -1.0f, c[2] = 0.0f;
		return;
	}
	low = low > 1.5f ? 1.5f : low;
	float k = cosf(low) / h;

	c[0] *= k, c[1] = -sinf(low), c[2] *= k;
}

/*
 * The game turns its main light from the sun to the moon, or back, where the
 * sun's height (the environment's +0xa4 y) crosses 0. That swings every shadow
 * across the ground in one frame. Shadows dip out over this much height either
 * side, some twenty seconds in all. The game's own character shadows stand in
 * through the middle of it.
 */
#define SHADOW_TURN_DIP 0.02f

static float shadow_turn(uint32_t env)
{
	float t = fabsf(sky_sun_y(env)) / SHADOW_TURN_DIP;

	t = t > 1.0f ? 1.0f : t;
	return t * t * (3.0f - 2.0f * t);
}

/* The zone the cascades were drawn for: both slots' instance arrays. */
static uint32_t shadow_zone_key(uint32_t mgr)
{
	uint32_t k = 0;
	for (uint32_t s = 0; s < 2; ++s) {
		uint32_t slot = mgr + SLOT_BASE + s * SLOT_SIZE;
		k = k * 31u + rd32(slot) * 7u + rd32(slot + SLOT_COUNT) * 131u +
		    rd32(slot + SLOT_INSTS);
	}
	return k;
}

/*
 * Cascade i centred on the camera (lc, in the held light space): its matrix and
 * reach.
 */
static void shadow_fit(int i, const float *lc)
{
	float r = g_sh.far * k_shadow_reach[i], m = 0.25f * r;
	float half = r + m, texel = 2.0f * half / (float)g_sh.size;
	half += 4.0f *
		texel; /* the filters' and normal offset's reach past edges */
	texel = 2.0f * half / (float)g_sh.size;
	float cx = floorf(lc[0] / texel + 0.5f) * texel,
	      cy = floorf(lc[1] / texel + 0.5f) * texel, cz = lc[2];
	float D = half + 16.0f;
	GfxShadowCascade *c = &g_sh.c[i];
	float *M = c->lmat;
	for (int k = 0; k < 3; ++k)
		M[4 * k] = g_sh.R[k] / half, M[4 * k + 1] = g_sh.U[k] / half,
		      M[4 * k + 2] = g_sh.F[k] / (2.0f * D),
		      M[4 * k + 3] = 0.0f;
	M[12] = -cx / half, M[13] = -cy / half, M[14] = (D - cz) / (2.0f * D),
	M[15] = 1.0f;
	c->radius = r, c->texel = texel, c->depth = 2.0f * D, c->valid = 1;
	g_sh.centre[i][0] = cx, g_sh.centre[i][1] = cy, g_sh.centre[i][2] = cz;
}

/* Adds cascade i's casters from the zone to g_sh.world and g_sh.items. */
static void shadow_gather(uint32_t mgr, int i, const float *cam)
{
	const float *M = g_sh.c[i].lmat;
	float edge =
		1.0f + 16.0f / (float)g_sh.size; /* 8 texels past the side */
	for (uint32_t s = 0; s < 2; ++s) {
		uint32_t slot = mgr + SLOT_BASE + s * SLOT_SIZE,
			 state = rd32(slot), n = rd32(slot + SLOT_COUNT),
			 arr = rd32(slot + SLOT_INSTS);
		if (!state || state == 3 || !arr ||
		    n > 65536) /* empty, or the moving sub-map (a ship) */
			continue;
		for (uint32_t k = 0; k < n; ++k) {
			uint32_t inst = arr + k * INST_SIZE;
			if (rd32(inst + INST_STATE) == 1 ||
			    rd8(inst + INST_DEFERRED))
				continue;
			/*
			 * Its box must fall across the square and nearer the
			 * light than the farthest receiver.
			 */
			float lo[3] = { 1e30f, 1e30f, 1e30f },
			      hi[3] = { -1e30f, -1e30f, -1e30f };
			for (int v = 0; v < 8; ++v) {
				float p[3] = {
					rdf32(inst + INST_BOX + 12u * v),
					rdf32(inst + INST_BOX + 12u * v + 4),
					rdf32(inst + INST_BOX + 12u * v + 8)
				};
				for (int a = 0; a < 3; ++a) {
					float q = p[0] * M[a] +
						  p[1] * M[4 + a] +
						  p[2] * M[8 + a] + M[12 + a];
					lo[a] = q < lo[a] ? q : lo[a],
					hi[a] = q > hi[a] ? q : hi[a];
				}
			}
			if (lo[0] > edge || hi[0] < -edge || lo[1] > edge ||
			    hi[1] < -edge || lo[2] > 1.0f)
				continue;
			float dx = rdf32(inst + INST_POS) - cam[0],
			      dy = rdf32(inst + INST_POS + 4) - cam[1],
			      dz = rdf32(inst + INST_POS + 8) - cam[2];
			float d2 = dx * dx + dy * dy + dz * dz;
			uint32_t model = rd32(
				inst +
				(d2 >= rdf32(inst + INST_LOD_FAR)  ? 0x10 :
				 d2 >= rdf32(inst + INST_LOD_NEAR) ? 0x14 :
								     0x18));
			if (!model)
				continue;
			uint32_t kind = rd32(model + MODEL_KIND),
				 prim = rd32(model + MODEL_PRIM);
			uint32_t ngroups = rd32(model + MODEL_NGROUPS),
				 groups = rd32(model + MODEL_GROUPS);
			if (kind == 2 || kind > 3 ||
			    (prim != GFX_TRIANGLELIST &&
			     prim != GFX_TRIANGLESTRIP) ||
			    rd32(model + MODEL_STRIDE) != 36 ||
			    (int32_t)ngroups <= 0 || !groups ||
			    ngroups > ZONE_MAX_GROUPS)
				continue;
			int atest = rd16(inst + INST_MODE) == 1, added = 0;
			for (uint32_t gi = 0; gi < ngroups; ++gi) {
				uint32_t g = groups + gi * 0x24, nsub = rd32(g),
					 subs = rd32(g + 4);
				for (uint32_t si = 0;
				     si < nsub && subs && nsub < 4096; ++si) {
					uint32_t sb = subs + si * 0xc0,
						 vb = rd32(sb + SUB_VB),
						 count = rd32(sb + SUB_PRIMS);
					if (!count || !vb ||
					    rd16(sb + SUB_BLEND))
						continue;
					uint32_t size = 0;
					GfxBuf *b = d3d8_world_vbuf(vb, &size);
					if (!b ||
					    size < (prim == GFX_TRIANGLESTRIP ?
							    count + 2 :
							    count * 3) *
							    36u)
						continue;
					GfxWorldItem it;
					memset(&it, 0, sizeof it);
					if (atest) {
						uint32_t
							texo = rd32(sb +
								    SUB_TEX),
							iface = texo ? rd32(texo +
									    0x40) :
								       0;
						if (texo && !iface)
							iface = rd32(texo +
								     0x44);
						it.tex =
							iface ? d3d8_world_texture(
									iface) :
								NULL;
						it.flags =
							it.tex ?
								GFX_WORLD_ATEST :
								0;
						it.samp.addr_u =
							it.samp.addr_v =
								it.samp.addr_w =
									1,
						it.samp.mag = it.samp.min = 2;
					}
					it.vb = b, it.count = count,
					it.prim = prim, it.inst = g_sh.nworld;
					list_add(&g_sh.items, &it);
					added = 1;
				}
			}
			if (!added)
				continue;
			if (g_sh.nworld == g_sh.capworld) {
				g_sh.capworld = g_sh.capworld ?
							g_sh.capworld * 2 :
							4096;
				g_sh.world = (float *)realloc(
					g_sh.world, (size_t)g_sh.capworld * 64);
			}
			read_mat(g_sh.world + 16 * (size_t)g_sh.nworld++,
				 inst + INST_WORLD);
		}
	}
	g_sh.count.casters += g_sh.nworld, g_sh.count.items += g_sh.items.n;
}

enum { SUN_SEEN = 1, SUN_FIXED, SUN_NO_DIR, SUN_LOW, SUN_TURN };

/*
 * Whether characters' sun shadows can be seen, told to the back end so the
 * game's own stand aside only then (gfx_set_sun_shadows_unseen).
 */
static void sun_unseen(int why)
{
	static const char *const said[] = {
		[SUN_SEEN] = "drawn",
		[SUN_FIXED] = "skipped: the zone's light is fixed",
		[SUN_NO_DIR] = "skipped: no light direction",
		[SUN_LOW] = "drawn, too low for characters' shadows to show",
		[SUN_TURN] = "faded: the light turns between sun and moon",
	};

	if (why == g_sh.why)
		return;
	rt_log("[recomp] scene: sun shadows %s\n", said[why]);
	g_sh.why = why;
	gfx_set_sun_shadows_unseen(why != SUN_SEEN);
}

#define SHADOW_JUMP 20.0f /* camera move in a frame taken as a jump */

/*
 * Roll 3's pick. over[k] is how far cascade k's light is past its step (1:
 * at it). Stale cascades count as furthest, nearest first.
 */
static uint32_t shadow_due(uint32_t nc, uint32_t stale, const float *over)
{
	uint32_t m = (stale & 1) || over[0] > 1.0f, k = 0;
	float best = 1.0f;

	if (m && !gfx_shadow_multi)
		return 1;
	for (uint32_t i = 1; i < nc; ++i) {
		float o = stale >> i & 1 ? 1e9f - (float)i : over[i];

		if (o > best) {
			best = o;
			k = i;
		}
	}
	return k ? m | 1u << k : m;
}

/*
 * The cascades to draw this frame. Stale ones come first, nearest first. Every
 * stale one at once after a camera jump or with cascade 0 not drawn, where the
 * back end can. Then scene_shadow_roll's own while the light moves.
 */
static uint32_t shadow_pick(uint32_t nc, int roll, int jumped, int moving,
			    const float *over)
{
	uint32_t all = (1u << nc) - 1, stale = g_sh.stale & all, m = 0;

	if (stale && gfx_shadow_multi && (jumped || !g_sh.c[0].valid))
		return stale;
	if (roll == 3)
		return shadow_due(nc, stale, over);
	if (!roll || !moving) {
		for (uint32_t i = 0; i < nc && stale; ++i)
			if (stale >> i & 1)
				return 1u << i;
		return 0;
	}
	if (roll == 2 || !(g_frame_no & 1) || nc == 1)
		m = 1; /* cascade 0 */
	if (nc > 1 && (roll == 2 || !m)) {
		uint32_t k = 0;

		for (uint32_t i = 1; i < nc && !k; ++i)
			if (stale >> i & 1)
				k = i;
		if (!k) {
			k = 1 + g_sh.next % (nc - 1);
			g_sh.next = k;
		}
		m |= 1u << k;
	}
	if (stale & 1)
		m |= 1;
	if (!gfx_shadow_multi && m & 1)
		m = 1;
	return m;
}

/*
 * Roll 3: how far each cascade's light (the one it was drawn from) is from
 * the held one, in steps of scene_shadow_fine x 2^k degrees. The angle comes
 * from the cross product: at these sizes a cosine cannot tell it from 0.
 */
static void shadow_over(float *over, uint32_t nc)
{
	float fine = gfx_fx_get("scene_shadow_fine") * 3.14159265f / 180.0f;

	for (uint32_t i = 0; i < nc; ++i) {
		float x[3];

		if (!g_sh.c[i].valid) {
			over[i] = 1e9f;
			continue;
		}
		cross3(x, g_sh.L, g_sh.c[i].sdir);
		float a = sqrtf(dot3(x, x));

		over[i] = fine > 0.0f ? a / (fine * (float)(1u << i)) :
			  a > 0.0f    ? 1e9f :
					0.0f;
	}
}

/*
 * Sets up this batch's shadows: the held light, the cascades, and which zone
 * layer to redraw. Off when the setting is off, the build lacks the
 * environment, or the light is a zone's fixed one (no sky: its "sun" would
 * shine through the roof).
 */
static void shadow_frame(GfxShadowFrame *sf, uint32_t mgr, const float *view)
{
	memset(sf, 0, sizeof *sf);
	sf->redraw = -1;
	float want = gfx_fx_get("scene_shadows");
#ifdef FFXI_SCENE_ENV
	uint32_t env = rd32(FFXI_SCENE_ENV);
#else
	uint32_t env = 0;
#endif
	if (want <= 0.0f || !env) {
		g_sh.was_on = 0;
		return;
	}
	uint32_t rec = rd32(env + ENV_RECORD);
	int fixed = rec && (rd8(rec) & 1);
	float d[3] = { rdf32(env + ENV_MAIN_DIR), rdf32(env + ENV_MAIN_DIR + 4),
		       rdf32(env + ENV_MAIN_DIR + 8) };
	float n = sqrtf(dot3(d, d));

	if (fixed || !(n > 1e-6f)) {
		sun_unseen(fixed ? SUN_FIXED : SUN_NO_DIR);
		g_sh.was_on = 0;
		return;
	}
	float L[3] = { -d[0] / n, -d[1] / n, -d[2] / n }, C[3];

	sky_turn(L);
	float tsun = gfx_fx_get("scene_sun_test");

	shadow_cast(C, L);
	if (tsun > 0.0f) {
		/*
		 * For testing. scene_sun_test puts the shadows' light that many
		 * degrees above the horizon, ahead of the camera, as it is.
		 * scene_sun_test_turn turns it that many degrees from the
		 * camera's facing when it was set. It is held there, so shadows
		 * point at the camera wherever a replay looks. The draws are
		 * still lit by the game's light.
		 */
		static float held[3];
		static float held_at = -1.0f, held_turn;
		float turn = gfx_fx_get("scene_sun_test_turn");
		if (held_at != tsun || held_turn != turn) {
			float iv[16];
			mat_inv(iv, view);
			float f[3] = { -iv[8], 0.0f, -iv[10] },
			      fl = sqrtf(
				      f[0] * f[0] +
				      f[2] * f[2]); /* (the view looks down -z) */
			if (fl > 1e-4f) {
				float a = turn * 3.14159265f / 180.0f,
				      c = cosf(a), sn = sinf(a),
				      e = tsun * 3.14159265f / 180.0f;
				float fx = (f[0] * c - f[2] * sn) / fl,
				      fz = (f[0] * sn + f[2] * c) / fl;
				held[0] = fx * cosf(e), held[1] = -sinf(e),
				held[2] = fz * cosf(e); /* y down: up is -y */
				held_at = tsun, held_turn = turn;
			}
		}
		if (held_at == tsun)
			memcpy(C, held, sizeof(C));
	}
	/*
	 * Within a few degrees of the horizon the terrain shades the ground
	 * around a character, and its own shadow is lost in it. The game's
	 * shadows come back below 5 degrees, and stand aside again above 7.
	 * Only with scene_shadow_low under that.
	 */
	float up = -C[1]; /* (y down) */
	int low = g_sh.why == SUN_LOW ? up < 0.122f : up < 0.087f;
	float turn = tsun > 0.0f ? 1.0f : shadow_turn(env);

	g_sh.up = -L[1], g_sh.turn = turn;
	sun_unseen(turn < 0.5f ? SUN_TURN : low ? SUN_LOW : SUN_SEEN);
	uint32_t size = (uint32_t)gfx_fx_get("scene_shadow_size");
	size = size < 512 ? 512 : size > 8192 ? 8192 : size;
	float far = gfx_fx_get("scene_shadow_far");
	far = far < 16.0f ? 16.0f : far;
	uint32_t key = shadow_zone_key(mgr);
	/* Fewer cascades end the shadows nearer: the last one's reach. */
	float fnc = gfx_fx_get("scene_shadow_cascades");
	uint32_t nc = fnc < 1.0f		? 1 :
		      fnc > GFX_SHADOW_CASCADES ? GFX_SHADOW_CASCADES :
						  (uint32_t)fnc;
	uint32_t all = (1u << nc) - 1;

	/*
	 * The step shrinks as the light nears the horizon. A shadow's length
	 * goes as 1 / tan(elevation), so at dawn a quarter degree moved long
	 * shadows by several percent at once. Scale by sin(elevation) /
	 * sin(30), at least a twentieth. The game's y points down, so the
	 * light's height is |L.y|.
	 *
	 * It is never under one texel of the far cascade, seen across that
	 * cascade (2 / size radians). sky_chase turns the light a little
	 * every frame, and at dawn the shrunk step alone redrew every
	 * cascade every few frames.
	 */
	float lift = fabsf(C[1]) / 0.5f;
	float step = gfx_fx_get("scene_shadow_step") * 3.14159265f / 180.0f *
		     (lift < 0.05f ? 0.05f :
		      lift > 1.0f  ? 1.0f :
				     lift);
	if (step >= 0.0f && step < 2.0f / (float)size)
		step = 2.0f / (float)size;
	float iv[16];

	mat_inv(iv, view);
	float cam[3] = { iv[12], iv[13], iv[14] };
	float mv[3] = { cam[0] - g_sh.cam[0], cam[1] - g_sh.cam[1],
			cam[2] - g_sh.cam[2] };
	float jump2 = SHADOW_JUMP * SHADOW_JUMP;
	int jumped = g_sh.cam_known && dot3(mv, mv) >= jump2;
	int roll = (int)(gfx_fx_get("scene_shadow_roll") + 0.5f);
	float moved[3];

	memcpy(g_sh.cam, cam, sizeof(cam));
	g_sh.cam_known = 1;
	roll = roll < 0 ? 0 : roll > 3 ? 3 : roll;
	if (roll == 2 && !gfx_shadow_multi)
		roll = 1;
	cross3(moved, C, g_sh.L);
	if (!g_sh.was_on || size != g_sh.size || far != g_sh.far ||
	    nc != g_sh.nc || (key != g_sh.zone_key && jumped)) {
		/* Redraw everything. No cascade is valid until drawn. */
		shadow_basis(C);
		g_sh.zone_key = key, g_sh.size = size, g_sh.far = far;
		g_sh.nc = nc;
		memset(g_sh.c, 0, sizeof g_sh.c);
		g_sh.stale = all;
	} else if (key != g_sh.zone_key) {
		/* The old maps stand until each is drawn again. */
		shadow_basis(C);
		g_sh.zone_key = key;
		g_sh.stale = all;
	} else if (roll) {
		shadow_basis(C);
	} else if (step < 0.0f ||
		   dot3(C, g_sh.L) <
			   cosf(step)) /* step < 0: every frame, to time it */
	{
		shadow_basis(
			C); /* redraw one a frame, each with its old matrix */
		g_sh.stale = all;
		++g_sh.count.steps;
	}
	g_sh.was_on = 1;
	float lc[3] = { dot3(cam, g_sh.R), dot3(cam, g_sh.U),
			dot3(cam, g_sh.F) };
	/*
	 * Redraw a cascade once the camera moves a quarter of its reach (in the
	 * light space it was drawn in).
	 */
	for (uint32_t i = 0; i < nc; ++i) {
		const GfxShadowCascade *c = &g_sh.c[i];
		if (!c->valid || (g_sh.stale >> i & 1))
			continue;
		const float *M = c->lmat;
		float half =
			1.0f / sqrtf(M[0] * M[0] + M[4] * M[4] + M[8] * M[8]);
		float q[3];
		for (int a = 0; a < 3; ++a)
			q[a] = cam[0] * M[a] + cam[1] * M[4 + a] +
			       cam[2] * M[8 + a] + M[12 + a];
		float m = 0.25f * c->radius;
		if (fabsf(q[0]) * half > m || fabsf(q[1]) * half > m ||
		    fabsf(q[2] - 0.5f) * c->depth > m)
			g_sh.stale |= 1u << i;
	}
	int turned = sqrtf(dot3(moved, moved)) > 1e-7f;
	float over[GFX_SHADOW_CASCADES] = { 0 };

	if (roll == 3)
		shadow_over(over, nc);
	uint32_t drawn = g_sh.frame != g_frame_no ?
				 shadow_pick(nc, roll, jumped, turned, over) :
				 0;

	g_sh.nworld = 0;
	g_sh.items.n = 0;
	for (uint32_t i = 0; i < nc; ++i) {
		if (!(drawn >> i & 1))
			continue;
		g_sh.stale &= ~(1u << i);
		sf->item_at[i] = g_sh.items.n;
		shadow_fit((int)i, lc);
		memcpy(g_sh.c[i].sdir, g_sh.L, sizeof(g_sh.L));
		g_sh.c[i].sdir[3] = 1.0f;
		shadow_gather(mgr, (int)i, cam);
		sf->item_n[i] = g_sh.items.n - sf->item_at[i];
		if (sf->redraw < 0)
			sf->redraw = (int32_t)i;
		++g_sh.count.redraws;
	}
	if (drawn)
		g_sh.frame = g_frame_no;
	sf->redraw_mask = drawn;
	if (gfx_tracing) {
		static uint32_t frame, mask;
		uint32_t bad = 0;

		for (uint32_t i = 0; i < nc; ++i)
			bad += !g_sh.c[i].valid;
		/* Every batch of a frame: a later one draws none. */
		if (frame != g_frame_no) {
			frame = g_frame_no;
			mask = 0;
		}
		mask |= drawn;
		gfx_trace.scene.sh_invalid = (float)bad;
		gfx_trace.scene.sh_redraw = (float)mask;
	}
	sf->size = size, sf->ncascades = nc, sf->nchar = 2;
	memcpy(sf->dir, L, sizeof(L));
	sf->dir[3] = 1.0f;
	memcpy(sf->sdir, g_sh.L, sizeof(g_sh.L));
	sf->sdir[3] = 1.0f;
	memcpy(sf->cam, cam, sizeof cam),
		sf->cam[3] = gfx_fx_get("scene_shadow_debug") > 0.0f ? 2.0f :
								       1.0f;
	/*
	 * The moon's shadows are weaker and softer than the sun's, eased
	 * through dusk and dawn.
	 */
	float day = scene_day(), ms = gfx_fx_get("moon_shadow"),
	      msoft = gfx_fx_get("moon_soft");
	sf->strength =
		(want > 1.0f ? 1.0f : want) * (ms + (1.0f - ms) * day) * turn;
	sf->soft = msoft > 1.0f ? msoft + (1.0f - msoft) * day : 1.0f;
	/*
	 * The light's size for soft shadows (shadow_softness). The sun is wider
	 * low in the sky (haze).
	 */
	float soft = gfx_fx_get("shadow_softness");
	if (soft > 0.0f) {
		float up = -L[1], haze = 1.0f - up / 0.35f; /* (y down) */
		haze = haze < 0.0f ? 0.0f : haze > 1.0f ? 1.0f : haze;
		float sun = gfx_fx_get("sun_size") * (1.0f + 2.0f * haze),
		      moon = gfx_fx_get("moon_size");
		float deg = (moon + (sun - moon) * day) * soft;
		sf->soft_tan = tanf(0.5f * deg * 3.14159265f / 180.0f);
	}
	memcpy(sf->c, g_sh.c, sizeof sf->c);
	sf->world = g_sh.world, sf->nworld = g_sh.nworld,
	sf->item = g_sh.items.v, sf->nitem = sf->redraw >= 0 ? g_sh.items.n : 0;
}

#include "scene_gi.inc"

/*
 * Hands every lit lamp to the back end's clustered lamps (gfx_lamps,
 * scene_lamps) once a frame. These are the light pool's point lights with a
 * colour, as the game's SetLight wrapper takes them.
 *
 * Each pool slot fades in when the game lights it, and out (at its last colour)
 * when the game puts it out, over scene_lamp_fade seconds, so dusk and dawn
 * don't pop. For LAMP_ZONE_IN seconds after the zone last changed, lamps come
 * on at once: the zone is new, so its lamps were never off. A fire-coloured
 * lamp (red well over blue: torches, lanterns) flickers by scene_lamp_flicker,
 * with its own phase per slot. The pool's own colours hold still frame to
 * frame.
 */
#define LAMP_ZONE_IN 3.0

static void lamps_frame(uint32_t mgr)
{
	(void)mgr;
	static uint32_t done;
	if (done == g_frame_no)
		return;
	done = g_frame_no;
	static GfxWorldLight lamps[256], last[256];
	static float level[256];
	static uint64_t t_last;

	g_lamp_nfaded = 0;
	uint64_t now = gfx_now_ns();
	float dt = t_last ? (float)((double)(now - t_last) * 1e-9) : 0.0f;
	t_last = now;
	dt = dt > 0.25f ? 0.25f : dt;
	uint32_t n = 0;
#ifdef FFXI_SCENE_LIGHT_POOL
	static uint32_t zone;
	static uint64_t zone_at;
	uint32_t key = shadow_zone_key(mgr);

	if (key != zone)
		zone = key, zone_at = now;
	int zone_in = (double)(now - zone_at) * 1e-9 < LAMP_ZONE_IN;

	if (gfx_fx_get("scene_lamps") > 0.0f) {
		float fade = gfx_fx_get("scene_lamp_fade"),
		      step = fade > 0.01f && !zone_in ? dt / fade : 1.0f;
		float fl = gfx_fx_get("scene_lamp_flicker"),
		      ts = (float)fmod((double)now * 1e-9, 1000.0);
		uint32_t l = g_scratch + 0x180;
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t e = FFXI_SCENE_LIGHT_POOL + i * 0x70u + 8u;
			int on = rd32(e) == 1 && rdf32(e + 0x4c) > 0.0f &&
				 rdf32(e + 0x5c) > 0.0f &&
				 (rdf32(e + 4) > 0.0f || rdf32(e + 8) > 0.0f ||
				  rdf32(e + 12) > 0.0f);
			if (on) {
				memcpy(GUEST_PTR(l), GUEST_PTR(e), 0x68);
				light_factor(l);
				GfxWorldLight *w = &last[i];
				float np[3] = { rdf32(l + 0x34),
						rdf32(l + 0x38),
						rdf32(l + 0x3c) };
				float dx = np[0] - w->pos[0],
				      dy = np[1] - w->pos[1],
				      dz = np[2] - w->pos[2];
				if (level[i] > 0.0f &&
				    dx * dx + dy * dy + dz * dz > 4.0f)
					level[i] =
						0.0f; /* (the slot reused for another lamp: from dark) */
				memset(w, 0, sizeof *w);
				w->diffuse[0] = rdf32(l + 4),
				w->diffuse[1] = rdf32(l + 8),
				w->diffuse[2] = rdf32(l + 12);
				w->ambient[0] = rdf32(l + 0x24),
				w->ambient[1] = rdf32(l + 0x28),
				w->ambient[2] = rdf32(l + 0x2c);
				w->pos[0] = np[0], w->pos[1] = np[1],
				w->pos[2] = np[2], w->pos[3] = rdf32(l + 0x4c);
				w->att[0] = rdf32(l + 0x54),
				w->att[1] = rdf32(l + 0x58),
				w->att[2] = rdf32(l + 0x5c);
				level[i] = level[i] + step > 1.0f ?
						   1.0f :
						   level[i] + step;
			} else if (level[i] > 0.0f)
				level[i] = level[i] - step < 0.0f ?
						   0.0f :
						   level[i] - step;
			if (level[i] <= 0.0f)
				continue;
			GfxWorldLight *w = &lamps[n++];
			*w = last[i];
			float k =
				level[i] * level[i] * (3.0f - 2.0f * level[i]);
			if (g_lamp_nfaded < GI_LAMPS) {
				uint32_t j = g_lamp_nfaded++;
				GfxWorldLight *g = &g_lamp_faded[j];

				*g = *w;
				for (int c = 0; c < 3; ++c) {
					g->diffuse[c] *= k;
					g->ambient[c] *= k;
				}
			}
			if (fl > 0.0f &&
			    w->diffuse[0] > 1.5f * w->diffuse[2] + 0.05f) {
				float ph = (float)i * 2.399f;
				float f = 0.5f * sinf(ts * 7.3f + ph) +
					  0.3f * sinf(ts * 13.1f + 1.7f * ph) +
					  0.2f * sinf(ts * 23.7f + 2.9f * ph);
				k *= 1.0f + fl * f;
			}
			for (int c = 0; c < 3; ++c)
				w->diffuse[c] *= k, w->ambient[c] *= k;
		}
	}
#endif
	gfx_lamps(lamps, n);
}

/*
 * The zone-in veil (scene_veil, gfx_scene_done). A zone shows before its light
 * is ready: shadow cascades still to draw, no occlusion from a frame before,
 * bounce light not yet traced. The scene is held black until those are
 * ready, then fades in over VEIL_FADE seconds. VEIL_MAX bounds the hold.
 *
 * It holds when the zone is drawn again after VEIL_GAP frames without it (the
 * first zone after the lobby, a slow zone change). It also holds when the
 * zone's key changes while the camera jumps VEIL_JUMP or more, the frame
 * before, that frame or the next. A quick zone change draws again within
 * VEIL_GAP frames, but always moves the camera.
 */
#define VEIL_GAP 10
#define VEIL_FADE 0.35
#define VEIL_MAX 2.5
#define VEIL_JUMP 20.0f

static struct {
	int ran, held;
	uint32_t drawn_at, held_at, ticked; /* frames */
	uint64_t since, last; /* ns: the hold's start, the last call */
	float k, shown;
	uint32_t key, key_at; /* the zone's key, the frame it last changed */
	uint32_t old_key;
	int cam_known, told; /* told: the key change was logged */
	float cam[3], jump; /* the camera last frame; the change's largest */
	float last_jump; /* the camera's move the frame before */
} g_veil;

static void veil_hold(uint64_t now)
{
	g_veil.held = 1;
	g_veil.held_at = g_frame_no;
	g_veil.since = now;
	g_veil.k = 0.0f;
}

/*
 * A zone key change with a camera jump the frame before, this frame or the
 * next holds the veil.
 * Each change is logged once, when it is decided.
 */
static void veil_key(uint32_t mgr, uint64_t now)
{
	uint32_t key = shadow_zone_key(mgr);
	float cam[3] = { rdf32(mgr + MGR_CAM), rdf32(mgr + MGR_CAM + 4),
			 rdf32(mgr + MGR_CAM + 8) };
	float d[3] = { cam[0] - g_veil.cam[0], cam[1] - g_veil.cam[1],
		       cam[2] - g_veil.cam[2] };
	float jump = g_veil.cam_known ? sqrtf(dot3(d, d)) : 0.0f;

	float before = g_veil.last_jump;

	memcpy(g_veil.cam, cam, sizeof(cam));
	g_veil.cam_known = 1;
	g_veil.last_jump = jump;
	if (key != g_veil.key) {
		g_veil.old_key = g_veil.key;
		g_veil.key = key;
		g_veil.key_at = g_frame_no;
		g_veil.jump = before;
		g_veil.told = 0;
	}
	if (g_veil.told || g_frame_no - g_veil.key_at > 1)
		return;
	g_veil.jump = fmaxf(g_veil.jump, jump);
	if (g_veil.jump >= VEIL_JUMP && !g_veil.held)
		veil_hold(now);
	if (g_veil.jump < VEIL_JUMP && g_frame_no == g_veil.key_at)
		return; /* the camera may jump next frame */
	g_veil.told = 1;
	rt_log("[recomp] scene: zone key %08x -> %08x, camera jumped %.1f, veil %s\n",
	       g_veil.old_key, key, (double)g_veil.jump,
	       g_veil.held ? "held" : "not held");
}

/* The zone's light is ready: its shadows drawn, its bounce light traced. */
static int veil_ready(uint32_t mgr)
{
	if (g_frame_no - g_veil.held_at < 2) /* occlusion from a frame before */
		return 0;
	if (g_sh.was_on && g_sh.stale)
		return 0;
	int gi = gfx_fx_get("scene_gi") > 0.0f ||
		 (gfx_fx_get("scene_ao") > 0.0f &&
		  gfx_fx_get("scene_ao_q") >= 2.5f);

	return !gi || (g_gi.given == shadow_zone_key(mgr) &&
		       g_gi.sent_frame < g_frame_no);
}

/* Once a frame: drawn says the zone was drawn this frame. */
static void veil_frame(uint32_t mgr, int drawn)
{
	uint64_t now = gfx_now_ns();
	double dt = g_veil.last ? (double)(now - g_veil.last) * 1e-9 : 0.0;

	g_veil.last = now;
	g_veil.ticked = g_frame_no;
	if (!g_veil.ran && !drawn) {
		g_veil.k = 1.0f;
		g_veil.shown = 1.0f;
		if (gfx_tracing)
			gfx_trace.scene.veil = 1.0f;
		return;
	}
	if (drawn) {
		if (!g_veil.ran || g_frame_no - g_veil.drawn_at > VEIL_GAP)
			veil_hold(now);
		g_veil.ran = 1;
		g_veil.drawn_at = g_frame_no;
		veil_key(mgr, now);
	}
	if (g_veil.held && ((drawn && veil_ready(mgr)) ||
			    (double)(now - g_veil.since) * 1e-9 > VEIL_MAX)) {
		g_veil.held = 0;
		rt_log("[recomp] scene: zone-in veil lifted after %.2f s\n",
		       (double)(now - g_veil.since) * 1e-9);
	}
	if (!g_veil.held && g_veil.k < 1.0f)
		g_veil.k = fminf(g_veil.k + (float)(dt / VEIL_FADE), 1.0f);
	float k = g_veil.k * g_veil.k * (3.0f - 2.0f * g_veil.k);

	if (k != g_veil.shown) {
		g_veil.shown = k;
		gfx_fx_set("scene_veil", k);
	}
	if (gfx_tracing)
		gfx_trace.scene.veil = k;
}

static void flush(void)
{
	if (!g_pending || g_flushing)
		return;
	g_pending = 0;
	g_flushing = 1;
	uint32_t mgr = rd32(FFXI_SCENE_MGR), vp[6], gvp[6];
	if (!mgr || !d3d8_world_begin(vp, gvp))
		goto done;
	if (g_capinst < g_npicks) {
		g_capinst = g_npicks + 256;
		g_inst = (GfxWorldInst *)realloc(g_inst,
						 g_capinst * sizeof *g_inst);
	}
	if (!g_caplights) {
		g_caplights = 256;
		g_lights =
			(GfxWorldLight *)malloc(g_caplights * sizeof *g_lights);
	}
	float f_view[16], f_proj[16], vp_mat[16];

	read_mat(f_view, mgr + MGR_VIEW);
	read_mat(f_proj, mgr + MGR_PROJ);
	int same_vp = g_pick_vp_ok && mat_eq(f_view, g_pick_view) &&
		      mat_eq(f_proj, g_pick_proj);

	if (!same_vp)
		mat_mul(vp_mat, f_view, f_proj);
	static EnvLight envs[64];
	uint32_t nenvs = 0, nlights = 0, seen[256];
	for (uint32_t i = 0; i < g_npicks; ++i) {
		const Pick *p = &g_picks[i];
		GfxWorldInst *w = &g_inst[i];
		const EnvLight *e = NULL;
		for (uint32_t k = 0; k < nenvs && !e; ++k)
			if (envs[k].env == p->env)
				e = &envs[k];
		if (!e) {
			EnvLight *ne = &envs[nenvs < 64 ? nenvs++ : 63];
			env_light(ne, p->env, mgr);
			e = ne;
		}
		if (same_vp && p->has_wvp)
			memcpy(w->wvp, p->wvp, sizeof(w->wvp));
		else
			mat_mul(w->wvp, p->world, vp_mat);
		memcpy(w->world, p->world, sizeof(w->world));
		memcpy(w->world_inv, p->inv, sizeof w->world_inv);
		memcpy(w->sun_dir, e->sun_dir, sizeof w->sun_dir),
			memcpy(w->sun_col, e->sun_col, sizeof w->sun_col);
		memcpy(w->sun2_dir, e->sun2_dir, sizeof w->sun2_dir),
			memcpy(w->sun2_col, e->sun2_col, sizeof w->sun2_col);
		memcpy(w->ambient, e->ambient, sizeof w->ambient);
		memcpy(w->fog, e->fog, sizeof w->fog),
			memcpy(w->fog_col, e->fog_col, sizeof w->fog_col);
		for (int k = 0; k < GFX_WORLD_LIGHTS; ++k)
			w->light[k] = p->light[k] ?
					      frame_light(p->light[k], seen,
							  &nlights) :
					      -1;
	}
	uint32_t total = g_opaque.n + g_blend.n + g_late.n;
	static List all;

	list_reserve(&all, total);
	all.n = total;
	if (g_opaque.n)
		memcpy(all.v, g_opaque.v, g_opaque.n * sizeof(*all.v));
	if (g_blend.n)
		memcpy(all.v + g_opaque.n, g_blend.v,
		       g_blend.n * sizeof(*all.v));
	if (g_late.n)
		memcpy(all.v + g_opaque.n + g_blend.n, g_late.v,
		       g_late.n * sizeof(*all.v));
	GfxWorldFrame f;
	memset(&f, 0, sizeof f);
	memcpy(f.view, f_view, sizeof f_view);
	memcpy(f.proj, f_proj, sizeof f_proj);
	memcpy(f.vp, vp, sizeof vp);
	f.pixel[0] = gvp[2] ? 1.0f / (float)gvp[2] : 0.0f,
	f.pixel[1] = gvp[3] ? 1.0f / (float)gvp[3] : 0.0f;
	f.mode = g_on >= 2 ? 2 : 1;
	f.alpha_ref = 96.0f; /* the walk's ALPHAREF 0x60, GREATER */
	f.zbias_opaque = (int32_t)rd32(FFXI_SCENE_ZBIAS_OPAQUE),
	f.zbias_blend = (int32_t)rd32(FFXI_SCENE_ZBIAS_BLEND);
	f.inst = g_inst, f.ninst = g_npicks, f.item = all.v, f.nitem = total,
	f.light = g_lights, f.nlight = nlights;
	GfxCharFrame cf;
	int have_chars = CHARS_FRAME(&cf, vp, gvp);
	GfxShadowFrame sf;
	shadow_frame(&sf, mgr, f_view);
	GfxCharFrame scf;
	if (have_chars && sf.dir[3] > 0.0f)
		CHARS_SHADOW_FRAME(
			&scf,
			&cf); /* all of the frame's characters cast so far */
	sf.chars = have_chars && sf.dir[3] > 0.0f ? &scf : NULL;
	gfx_shadow_begin(sf.dir[3] > 0.0f ? &sf : NULL);
	gi_frame(mgr, g_npicks ? &g_inst[0] : NULL);
	lamps_frame(mgr);
	veil_frame(mgr, total > 0);
	if (total)
		gfx_world_draw(&f);
	if (have_chars && cf.nitem)
		gfx_chars_draw(
			&cf); /* characters after the zone, as the game does */
	if (total || (have_chars && cf.nitem))
		d3d8_world_scene(
			f_view, f_proj,
			vp); /* the effects' scene: the game's draws in view */
	++g_count.flushes;
done:
	/*
	 * The next batch starts empty (a second walk this frame: the game's
	 * reflections, a menu's model view).
	 */
	g_npicks = 0, g_opaque.n = g_blend.n = g_late.n = 0;
	batch_advance();
	CHARS_RESET();
	g_flushing = 0;
}

/*
 * Characters.
 *
 * The game draws each character mesh (Os2, kind 0) through its mesh instance's
 * slot 7 (1002a000, the "mesh_draw" wrap). It resolves the resource, skins the
 * bone-space vertices into world space on the CPU (1002f1d0), and walks the
 * mesh's command stream: materials (hide class, light scale, colour), texture
 * names, triangle lists and strips. Each is drawn with the game's per-actor
 * lights and state.
 *
 * We take that over. The mesh's vertices go to the GPU once (both bones and
 * both mirror bones per vertex, in the order of the game's skinned buffers,
 * duplicates included). The palette and this draw's per-actor state are copied.
 * The command stream becomes draw items that gfx_chars_draw skins and lights.
 *
 * Meshes with an environment map, the shine pass, the silhouette shadows, or a
 * fading actor (drawn into its own target) stay the game's. Environment-mapped
 * meshes (shiny plate armour) are still recorded so they cast in the scene
 * renderer's shadows (g_soitems). Without that their shadows had pieces
 * missing.
 */
#endif /* HAVE_SCENE */
#ifdef HAVE_CHARS
extern GuestFn rt_wrap_mesh_draw;
extern const GuestFn rt_orig_mesh_draw;

enum {
	CHAR_OP_MAT = 0,
	CHAR_OP_TEX = 1,
	CHAR_OP_DRAW = 2,
};

struct char_op {
	uint8_t kind;
	uint8_t prim; /* GFX_TRIANGLELIST or GFX_TRIANGLESTRIP */
	uint8_t cls; /* base hide class */
	uint8_t cls8; /* rd16(rec + 0x1c) != 0 */
	uint8_t env_norm; /* rd16(rec + 0xe) != 0 */
	uint8_t env_cube; /* rdf32(rec + 0x28) != 0.0f */
	uint8_t tex_done; /* stream op bit 0 set and tex_obj cached */
	uint32_t at; /* guest addr of op (TEX) or record (MAT) */
	uint32_t a; /* MAT: color; TEX: tex_obj; DRAW: first index */
	uint32_t b; /* MAT: env_alpha; DRAW: prim count */
	uint32_t nidx; /* DRAW: index count */
	float scale; /* MAT: light scale */
};

struct Mesh {
	uint32_t res, src,
		n; /* the resource, its source vertices, vertices built */
	uint32_t vbuf, cmd;
	GfxBuf *vb,
		*uv; /* the vertices; their texture coordinates (the game's buffer is a dynamic one) */
	struct char_op *ops;
	uint32_t nops;
	uint8_t plan_ok, has_env, draw_before_tex;
};
enum { MESH_SLOTS = 4096 };
static struct Mesh g_meshes[MESH_SLOTS];
static int
	g_chars_only; /* FFXI_SCENE_CHARS=1: the characters only (chars_flush) */
static uint32_t
	g_cmask; /* this batch is an actor's shadow picture's (self_shadow) */
static GfxCharItem *g_citems;
static GfxCharItem *
	g_soitems; /* cast only: env-mapped meshes the game draws; our shadow */
static uint32_t g_nsoitems, g_capsoitems;
static GfxCharState *g_cstates;
static GfxCharEnv *g_cenv; /* the items' environment layers (GfxCharItem.env) */
static uint32_t g_ncenv, g_capcenv;
static float *g_pal;
static uint32_t g_ncitems, g_capcitems, g_ncstates, g_capcstates, g_npal,
	g_cappal; /* g_npal in bones */
static uint32_t g_char_last_model, g_char_last_head, g_char_last_part,
	g_char_last_mesh, g_char_last_pal, g_char_last_nb;
static float g_char_v[16], g_char_p[16], g_char_vp[16];
static int g_char_vp_valid;
static float g_wf
	[3]; /* the windowed brightness factor per channel this frame (1000be50), 0 when it is off */
static struct {
	uint32_t meshes, left, items, built,
		why[8]; /* left: kind, bufs, state, stream, vb, uv, ib, pal */
	uint32_t stale; /* the game's palette was another actor's (used) */
	uint32_t state_why
		[3]; /* why[2]: fading actor, shine pass, silhouette shadow */
	uint32_t buf_why
		[3]; /* why[1]: no buffer/stream/counts; +0x68 unset; no ib */
	uint64_t left_ns
		[8]; /* FFXI_SCENELOG: the game's draws of those left, by why */
	uint32_t env_meshes; /* taken with their environment layer (take_env) */
} g_ccount;

/*
 * A batch to draw before the work after it. d3d8's world flush finds it. With
 * the worker on, d3d8 calls the front flush for it (chars_send).
 */
static void chars_pending(void)
{
	g_pending = 1;
	if (d3d8_world_front())
		d3d8_world_front_mark();
}

/*
 * The hide flags a mesh's header byte (+0x33) sets on its model (CYyModel +0xa8
 * + class), as 1002dc10's jump table does.
 */
static void hide_set(uint32_t model, uint8_t v)
{
	static const uint8_t classes[][6] = {
		{ 2, 1 },	   { 3, 1, 2 },
		{ 4, 1, 2, 3 },	   { 5, 1, 2, 3, 8, 4 },
		{ 6, 1, 2, 3, 8 }, { 0x12, 5 },
		{ 0x22, 7 },	   { 0x32, 6 }
	};
	for (size_t i = 0; i < sizeof classes / sizeof classes[0]; ++i)
		if (classes[i][0] == v)
			for (int k = 1; k < 6 && classes[i][k]; ++k)
				wr8(model + 0xa8 + classes[i][k], 1);
}

static void cv_bones(GfxCharVertex *v, uint16_t da, uint16_t db, uint32_t remap)
{
	uint32_t ba = da & 0x7f, bb = db & 0x7f, ma = (da >> 7) & 0x7f,
		 mb = (db >> 7) & 0x7f;
	if (remap)
		ba = rd16(remap + 2 * ba), bb = rd16(remap + 2 * bb),
		ma = rd16(remap + 2 * ma), mb = rd16(remap + 2 * mb);
	v->bones = (ba & 0xff) | (bb & 0xff) << 8 | (ma & 0xff) << 16 |
		   (mb & 0xff) << 24;
	v->mirror = (uint32_t)(da >> 14) | (uint32_t)(db >> 14) << 2;
}

#ifdef FFXI_WII
/*
 * The guest's little-endian texture coordinates as the host's floats. The
 * GPU back ends copy at the upload; GX keeps the pointer but never comes
 * here (gfx_world_supported is 0 there).
 */
static void upload_uv(GfxBuf *uv, uint32_t uvmem, uint32_t total)
{
	float *u = (float *)malloc((size_t)total * 8);

	for (uint32_t i = 0; u && i < 2 * total; ++i)
		u[i] = rdf32(uvmem + 4 * i);
	if (u)
		gfx_buf_upload(uv, u, total * 8);
	free(u);
}
#endif
/*
 * Looks up a cached character mesh. Returns NULL when not yet built or when
 * the resource moved.
 */
static struct Mesh *mesh_find(uint32_t res, uint32_t vbuf, uint32_t src,
			      uint32_t total)
{
	uint32_t h = (res >> 4) * 2654435761u % MESH_SLOTS;

	for (uint32_t k = 0; k < 64; ++k) {
		struct Mesh *m = &g_meshes[(h + k) % MESH_SLOTS];

		if (m->res == res)
			return m->vbuf == vbuf && m->src == src &&
					       m->n == total ?
				       m :
				       NULL;
		if (!m->res)
			return NULL;
	}
	return NULL;
}

/*
 * The mesh's vertices and texture coordinates on the GPU, built the first time
 * it is drawn.
 */
static struct Mesh *mesh_build(uint32_t res, uint32_t vbuf, uint32_t total)
{
	uint32_t counts = rd32(res + 0x42), desc = rd32(res + 0x48),
		 src = rd32(res + 0x4e);
	uint32_t nr = rd16(counts), nw = rd16(counts + 2),
		 nd = rd32(vbuf + 0x60), dup = rd32(vbuf + 0x5c);
	uint32_t remap = (rd8(res + 0x32) & 0x80) ? rd32(res + 0x3c) : 0;
	uint32_t h = (res >> 4) * 2654435761u % MESH_SLOTS;
	for (uint32_t k = 0; k < 64; ++k) {
		struct Mesh *m = &g_meshes[(h + k) % MESH_SLOTS];

		if (m->res == res && m->vbuf == vbuf && m->src == src &&
		    m->n == total)
			return m;
		if (!m->res || m->res == res || k == 63) {
			uint32_t uvsize = 0,
				 uvmem = d3d8_world_vmem(rd32(vbuf + 0x4c),
							 &uvsize);
			if (!src || !desc || nr + nw + nd != total ||
			    total > 65536 || (nd && !dup) || !uvmem ||
			    uvsize < total * 8)
				return NULL;
			GfxCharVertex *v =
				(GfxCharVertex *)calloc(total, sizeof *v);
			for (uint32_t i = 0; i < nr; ++i) {
				uint32_t r = src + 24 * i;
				v[i].a[0] = rdf32(r), v[i].a[1] = rdf32(r + 4),
				v[i].a[2] = rdf32(r + 8), v[i].a[3] = 1.0f;
				v[i].na[0] = rdf32(r + 12),
				v[i].na[1] = rdf32(r + 16),
				v[i].na[2] = rdf32(r + 20);
				uint16_t d = rd16(
					desc +
					4 * i); /* a descriptor is 4 bytes a vertex: a rigid one uses its first word */
				cv_bones(&v[i], d, d, remap);
			}
			for (uint32_t i = 0; i < nw; ++i) {
				uint32_t r = src + 24 * nr + 56 * i;
				GfxCharVertex *o = &v[nr + i];
				for (int c = 0; c < 4; ++c)
					o->a[c] = rdf32(r + 8 * c),
					o->b[c] = rdf32(r + 8 * c + 4);
				for (int c = 0; c < 3; ++c)
					o->na[c] = rdf32(r + 32 + 8 * c),
					o->nb[c] = rdf32(r + 32 + 8 * c + 4);
				cv_bones(o, rd16(desc + 4 * (nr + i)),
					 rd16(desc + 4 * (nr + i) + 2), remap);
			}
			for (uint32_t i = 0; i < nd; ++i) {
				uint32_t s = rd16(dup + 2 * i);
				v[nr + nw + i] = s < nr + nw ? v[s] : v[0];
			}
			if (m->vb)
				gfx_buf_destroy(m->vb), gfx_buf_destroy(m->uv);
			free(m->ops);
			m->ops = NULL;
			m->nops = 0;
			m->cmd = 0;
			m->plan_ok = 0;
			m->vb = gfx_buf_create(total * (uint32_t)sizeof(*v));
			gfx_buf_upload(m->vb, v, total * (uint32_t)sizeof(*v));
			free(v);
			m->uv = gfx_buf_create(total * 8);
#ifdef FFXI_WII
			upload_uv(m->uv, uvmem, total);
#else
			gfx_buf_upload(m->uv, GUEST_PTR(uvmem), total * 8);
#endif
			m->res = res, m->vbuf = vbuf, m->src = src,
			m->n = total;
			++g_ccount.built;
			return m;
		}
	}
	return NULL;
}

/*
 * Compiles an Os2 command stream into a flat array of material, texture and
 * draw ops so chars_take skips decoding bytecode from guest RAM every frame.
 * Writes into buf when the stream fits, or allocates on the heap.
 */
static int char_plan_compile(uint32_t cmd, struct char_op *buf,
			     uint32_t buf_cap, struct char_op **ops_out,
			     uint32_t *nops_out, uint8_t *has_env_out,
			     uint8_t *dbt_out)
{
	struct char_op *ops = buf;
	uint32_t nops = 0, cap = buf_cap;
	uint32_t idx = 0;
	int have_tex = 0, has_env = 0, dbt = 0, ended = 0;

	for (uint32_t p = cmd, guard = 0; guard < 100000; ++guard) {
		uint16_t op = rd16(p);

		if (op == 0xffff) {
			ended = 1;
			break;
		}
		if (op & 0x8000) {
			uint32_t k = (op >> 4) & 15;

			if (k != 0 && k != 1)
				goto fail;
			if (nops == cap) {
				uint32_t ncap = cap * 2;
				struct char_op *no = (struct char_op *)malloc(
					ncap * sizeof(*no));

				if (!no)
					goto fail;
				memcpy(no, ops, nops * sizeof(*no));
				if (ops != buf)
					free(ops);
				ops = no;
				cap = ncap;
			}
			struct char_op *co = &ops[nops++];

			memset(co, 0, sizeof(*co));
			if (k == 1) {
				uint32_t rec = p + 2;

				co->kind = CHAR_OP_MAT;
				co->at = rec;
				co->cls =
					(uint8_t)((rd32(rec + 0xc) >> 8) & 15);
				co->cls8 = rd16(rec + 0x1c) != 0;
				co->a = rd32(rec);
				co->scale = rdf32(rec + 0x10);
				co->env_norm = rd16(rec + 0xe) != 0;
				co->env_cube = rdf32(rec + 0x28) != 0.0f;
				if (co->env_norm || co->env_cube) {
					int32_t ea =
						(int32_t)(rdf32(rec + 0x24) *
							  0.5f);

					has_env = 1;
					co->b = ((uint32_t)ea & 0xffu) << 24;
				}
				p += 0x2e;
			} else {
				have_tex = 1;
				co->kind = CHAR_OP_TEX;
				co->at = p;
				if (op & 1) {
					co->tex_done = 1;
					co->a = rd32(p + 2);
				}
				p += 0x12;
			}
			continue;
		}
		uint32_t n = rd16(p + 2);

		if (op == 0x54 || op == 0x5453) {
			if (!have_tex)
				dbt = 1;
			if (nops == cap) {
				uint32_t ncap = cap * 2;
				struct char_op *no = (struct char_op *)malloc(
					ncap * sizeof(*no));

				if (!no)
					goto fail;
				memcpy(no, ops, nops * sizeof(*no));
				if (ops != buf)
					free(ops);
				ops = no;
				cap = ncap;
			}
			struct char_op *co = &ops[nops++];
			uint32_t nidx = op == 0x54 ? n * 3u : n + 2u;

			memset(co, 0, sizeof(*co));
			co->kind = CHAR_OP_DRAW;
			co->prim = op == 0x54 ? GFX_TRIANGLELIST :
						GFX_TRIANGLESTRIP;
			co->a = idx;
			co->b = n;
			co->nidx = nidx;
			idx += nidx;
			p += op == 0x54 ? 4 + n * 30 : 0x18 + n * 10;
		} else if (op == 0x43) {
			p += 4 + n * 10;
		} else if (op == 0x4353) {
			p += 0xc + n * 2;
		} else {
			goto fail;
		}
	}
	if (!ended)
		goto fail;
	*ops_out = ops;
	*nops_out = nops;
	*has_env_out = (uint8_t)has_env;
	*dbt_out = (uint8_t)dbt;
	return 1;
fail:
	if (ops != buf)
		free(ops);
	return 0;
}

/*
 * The material's texture factor, as 1002dc10 computes it from the material
 * colour and the actor's tint.
 */
static uint32_t tfactor(uint32_t c, uint32_t t)
{
	uint32_t g = (((c >> 7) & 0xfffffffeu) * (t >> 8)) & 0xff00u;
	uint32_t r = (((c >> 7) & 0xfffffe00u) * (t >> 16 & 0xffffu)) &
		     0xff0000u;
	uint32_t b = ((c * t) >> 7) & 0xffu;
	return g | r | b | 0x80000000u;
}

static void state_light(GfxCharLight *o, uint32_t l, float scale, float day)
{
	memset(o, 0, sizeof *o);
	uint32_t type = rd32(l);
	float d[3] = { rdf32(l + 4) * scale, rdf32(l + 8) * scale,
		       rdf32(l + 12) * scale };
	if (g_wf[0] > 0.0f && d[0] < 0.8f && d[1] < 0.8f &&
	    d[2] < 0.8f) /* the windowed factor, as the SetLight wrapper's */
		for (int c = 0; c < 3; ++c)
			d[c] = d[c] * g_wf[c] < 1.0f ? d[c] * g_wf[c] : 1.0f;
	o->diffuse[0] = d[0], o->diffuse[1] = d[1], o->diffuse[2] = d[2];
	o->ambient[0] = rdf32(l + 0x24), o->ambient[1] = rdf32(l + 0x28),
	o->ambient[2] = rdf32(l + 0x2c);
	if (type == 3) {
		if (day < 1.0f)
			night_grade(o->diffuse, day),
				night_grade(o->ambient, day);
		float x = rdf32(l + 0x40), y = rdf32(l + 0x44),
		      z = rdf32(l + 0x48), n = sqrtf(x * x + y * y + z * z);
		if (n > 0.0f)
			o->dir[0] = -x / n, o->dir[1] = -y / n,
			o->dir[2] = -z / n, o->dir[3] = 1.0f;
		sky_turn(o->dir);
	} else if (type == 1 && rdf32(l + 0x4c) > 0.0f &&
		   rdf32(l + 0x5c) > 0.0f) {
		o->pos[0] = rdf32(l + 0x34), o->pos[1] = rdf32(l + 0x38),
		o->pos[2] = rdf32(l + 0x3c), o->pos[3] = rdf32(l + 0x4c);
		o->att[0] = rdf32(l + 0x54), o->att[1] = rdf32(l + 0x58),
		o->att[2] = rdf32(l + 0x5c);
		o->dir[3] = 2.0f;
	}
}

/*
 * The material a mesh's draws are lit with: the last material record the game
 * walked (its colour and light scale). It stays set on the device until the
 * next. Some meshes draw before their first record (some shields, the chocobo).
 * The game draws those with the record before, often the previous mesh's of the
 * same actor, and so do we.
 */
static uint32_t g_mat_color = 0x80808080u;
static float g_mat_f = 1.0f;

/*
 * The per-draw state for the current material: the actor's lights and ambient
 * at the material's scale, the device's material, the texture factor from the
 * material colour and the actor's tint, and the fog.
 */
static uint32_t char_state(const float *W, const float *WVP, uint32_t amb,
			   uint32_t mat, uint32_t tint, uint32_t fog_on,
			   uint32_t fog_col, uint32_t fs, uint32_t fe)
{
	float f = g_mat_f;
	float day = scene_day();

	if (g_ncstates == g_capcstates) {
		g_capcstates = g_capcstates ? g_capcstates * 2 : 256;
		g_cstates = (GfxCharState *)realloc(
			g_cstates, g_capcstates * sizeof *g_cstates);
	}
	GfxCharState *s = &g_cstates[g_ncstates];
	memset(s, 0, sizeof *s);
	memcpy(s->wvp, WVP, sizeof(s->wvp));
	memcpy(s->world, W, sizeof(s->world));
	for (int k = 0; k < 4; ++k)
		state_light(&s->light[k], FFXI_SCENE_ACTOR_LIGHTS + 0x68u * k,
			    f, day);
	/* ambient bytes times material scale, truncated, max 255 */
	for (int c = 0; c < 3; ++c) {
		float v = (float)((amb >> (8 * (2 - c))) & 255) * f;
		uint32_t b = v > 0.0f ? (uint32_t)v : 0;
		s->ambient[c] = (float)(b > 255 ? 255 : b) / 255.0f;
	}
	if (day < 1.0f)
		night_grade(s->ambient, day);
	for (int c = 0; c < 4; ++c)
		s->mat_diffuse[c] = rdf32(mat + 4u * c),
		s->mat_ambient[c] = rdf32(mat + 16 + 4u * c),
		s->mat_emissive[c] = rdf32(mat + 48 + 4u * c);
	uint32_t tf = tfactor(g_mat_color, tint);
	s->tfactor[0] = (float)((tf >> 16) & 255) / 255.0f,
	s->tfactor[1] = (float)((tf >> 8) & 255) / 255.0f;
	s->tfactor[2] = (float)(tf & 255) / 255.0f,
	s->tfactor[3] = (float)(tf >> 24) / 255.0f;
	float fsf, fef;
	memcpy(&fsf, &fs, 4), memcpy(&fef, &fe, 4);
	/*
	 * Read once a frame. gfx_fx_get compares names, and calling it per
	 * material cost 0.08 ms a frame on the Switch.
	 */
	static uint32_t modern_at = ~0u;
	static float modern;
	if (modern_at != g_frame_no)
		modern_at = g_frame_no, modern = gfx_fx_get("fog_modern");
	s->fog[0] = fsf, s->fog[1] = fef > fsf ? fef : fsf + 1.0f,
	s->fog[2] = fog_on && modern <= 0.0f ? 1.0f : 0.0f;
	s->fog_col[0] = (float)((fog_col >> 16) & 255) / 255.0f,
	s->fog_col[1] = (float)((fog_col >> 8) & 255) / 255.0f;
	s->fog_col[2] = (float)(fog_col & 255) / 255.0f;
	s->fog_col[3] =
		f; /* (the material's light scale, for the back end's lamps) */
	return g_ncstates++;
}

/*
 * Stage 1 of an environment-mapped material, as 1002da20 sets it from its
 * record. Returns 0 for none: not environment-mapped, or the device has
 * environment mapping off, so the game draws it like any other. Returns 1 for
 * the camera-space normal with [[[ENV_NORMAL]]+0x30]'s texture through
 * ENV_NORMAL_XF. Returns 2 for the reflection vector with [ENV_CUBE]'s texture
 * through ENV_CUBE_XF. Also gives the texture's interface (0: the game's stage
 * 1 keeps what it had), D3DTS_TEXTURE1's address, and the texture factor's
 * alpha.
 */
static int env_of_op(const struct char_op *co, uint32_t *iface, uint32_t *xf,
		     uint32_t *alpha)
{
#ifdef HAVE_CHARS_ENV
	uint32_t dev = rd32(FFXI_SCENE_DEV);

	if (!dev || rd8(dev + 0x921) != 1) /* (1002da48) */
		return 0;
	uint32_t a = rd32(FFXI_SCENE_ENV_NORMAL), b = a ? rd32(a) : 0, o;
	int k;

	if (co->env_norm && b)
		k = 1, o = rd32(b + 0x30), *xf = FFXI_SCENE_ENV_NORMAL_XF;
	else if (co->env_cube)
		k = 2, o = rd32(FFXI_SCENE_ENV_CUBE),
		*xf = FFXI_SCENE_ENV_CUBE_XF;
	else
		return 0;
	*iface = !o ? 0 : rd32(o + 0x40) ? rd32(o + 0x40) : rd32(o + 0x44);
	*alpha = co->b;
	return k;
#else
	(void)co, (void)iface, (void)xf, (void)alpha;
	return 0;
#endif
}

/*
 * Environment-mapped materials are drawn here when the back end draws their
 * layer and FFXI_CHARS_ENV isn't 0.
 */
static int take_env(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("FFXI_CHARS_ENV");
#ifdef HAVE_CHARS_ENV
		on = gfx_chars_env() && !(e && *e == '0');
#else
		(void)e, on = 0;
#endif
	}
	return on;
}

/*
 * Actors with a shadow of their own shape (the player, when
 * [FFXI_SCENE_SHADOW_MODE] is 1). 1002da20 draws each of their lists as for any
 * actor. Then it draws them again between 10033610 and 10033880, flat and
 * without depth, into the actor's shadow picture as the light sees it
 * (self_shadow). We take those too where the back end supports it (deko3d).
 * FFXI_SCENE_SELF=0 leaves those actors to the game. Addresses are
 * 2025-12-26's.
 */
#if defined(GFX_DEKO3D) && FFXI_SCENE_SHADOW_MODE == 0x1045960a
#define HAVE_SELF 1
/*
 * SELF_BEGIN is a thiscall on the actor's model + 0x48, with the texture
 * factor to restore (0x104594d8). It returns 1 when the shadow picture is now
 * the target (cleared the first time) and the light's camera is set.
 * SELF_END (the same, 0) restores the target, the camera and the states.
 */
#define SELF_BEGIN \
	0x10033610u /* thiscall(model + 0x48, 0x104594d8): 1 = target set */
#define SELF_END \
	0x10033880u /* thiscall(model + 0x48, 0): target, camera, states back */
#define SELF_TEXTURES 0x104594d8u
#endif
static int self_on(void)
{
#if defined(HAVE_SELF)
	static int on = -1;
	if (on < 0)
		on = g_chars_only && !(getenv("FFXI_SCENE_SELF") &&
				       atoi(getenv("FFXI_SCENE_SELF")) == 0);
	return on;
#else
	return 0;
#endif
}

static uint32_t char_env_push(const float wv[16], uint32_t env_xf, int cur_env,
			      int front, uint32_t env_iface,
			      const GfxSampler *base_samp, GfxSampler *out_samp)
{
	if (g_ncenv == g_capcenv) {
		g_capcenv = g_capcenv ? g_capcenv * 2 : 64;
		g_cenv = (GfxCharEnv *)realloc(g_cenv,
					       g_capcenv * sizeof(*g_cenv));
	}
	GfxCharEnv *e = &g_cenv[g_ncenv++];

	memcpy(e->wv, wv, sizeof(e->wv));
	memcpy(e->tex, GUEST_PTR(env_xf), sizeof(e->tex));
	e->kind[0] = (float)cur_env;
	e->kind[1] = 0.0f;
	e->kind[2] = 0.0f;
	e->kind[3] = 0.0f;
	*out_samp = *base_samp;
	if (!front)
		d3d8_world_sampler(env_iface, out_samp);
	return g_ncenv;
}

/*
 * Takes one mesh draw. Returns 1 when taken and its draw items recorded, 0 when
 * left to the game. An environment-mapped mesh left to the game still has its
 * items recorded, to cast only, where the back end doesn't draw its layer.
 */
static int chars_take(Guest *g, uint32_t res, uint32_t model)
{
	if (!res || rd8(res + 0x30) > 1 || (rd8(res + 0x32) & 0x7f) != 0)
		return ++g_ccount.why[0], 0;
	uint32_t vbuf = rd32(res + 0x5e), cmd = rd32(res + 0x36),
		 counts = rd32(res + 0x42);
	if (!vbuf || !cmd || !counts || !rd8(vbuf + 0x68) ||
	    !rd32(vbuf + 0x40) || !rd32(vbuf + 0x4c))
		return ++g_ccount.buf_why[!vbuf || !cmd || !counts ? 0 :
					  !rd8(vbuf + 0x68)	   ? 1 :
								     2],
		       ++g_ccount.why[1], 0;
	uint32_t tint = rd32(FFXI_SCENE_TINT);
	if ((tint >> 24) != 0x80 || rd8(FFXI_SCENE_SHINE) ||
	    (rd8(FFXI_SCENE_SHADOW_MODE) == 1 && !self_on()))
		return ++g_ccount.state_why[(tint >> 24) != 0x80  ? 0 :
					    rd8(FFXI_SCENE_SHINE) ? 1 :
								    2],
		       ++g_ccount.why[2],
		       0; /* fading actor (own target), shine, silhouettes */
	if (d3d8_disint_capturing(rd32(FFXI_SCENE_PALETTE)))
		return ++g_ccount.why[2],
		       0; /* disintegrating: game draws it, d3d8.c splits it */
	uint32_t total = rd16(counts) + rd16(counts + 2) + rd32(vbuf + 0x60);
	uint32_t src = rd32(res + 0x4e);
	struct Mesh *mesh = mesh_find(res, vbuf, src, total);
	struct char_op stack_ops[64];
	struct char_op *tmp_ops = NULL;
	struct char_op *plan_ops = NULL;
	uint32_t plan_nops = 0;
	uint8_t plan_has_env = 0, plan_dbt = 0;
	int compiled = 0;

	if (mesh && mesh->cmd == cmd && mesh->plan_ok) {
		plan_ops = mesh->ops;
		plan_nops = mesh->nops;
		plan_has_env = mesh->has_env;
		plan_dbt = mesh->draw_before_tex;
	} else {
		if (!char_plan_compile(cmd, stack_ops, 64, &tmp_ops, &plan_nops,
				       &plan_has_env, &plan_dbt))
			return ++g_ccount.why[3], 0;
		plan_ops = tmp_ops;
		compiled = 1;
	}
	int envmap = 0, envs = take_env(), env_mats = 0;

	if (plan_has_env && envs) {
		for (uint32_t oi = 0; oi < plan_nops; ++oi) {
			const struct char_op *co = &plan_ops[oi];
			uint32_t ei = 0, ex, ea;

			if (co->kind != CHAR_OP_MAT ||
			    (!co->env_norm && !co->env_cube))
				continue;
			if (!env_of_op(co, &ei, &ex, &ea))
				continue;
			if (!ei) {
				if (tmp_ops != stack_ops)
					free(tmp_ops);
				return ++g_ccount.why[3], 0;
			}
			++env_mats;
		}
	} else if (plan_has_env) {
		/*
		 * Only record shadow-only items for env-mapped meshes when
		 * scene shadows are actually enabled.
		 */
		static uint32_t envmap_at = ~0u;
		static float envmap_on;

		if (envmap_at != g_frame_no) {
			envmap_at = g_frame_no;
			envmap_on = gfx_fx_get("scene_shadows") > 0.0f ?
					    gfx_fx_get("scene_shadow_envmap") :
					    0.0f;
		}
		if (envmap_on <= 0.0f) {
			if (tmp_ops != stack_ops)
				free(tmp_ops);
			return ++g_ccount.why[3], 0;
		}
		envmap = 1;
	}
	if (plan_dbt && !envmap) {
		if (tmp_ops != stack_ops)
			free(tmp_ops);
		return ++g_ccount.why[3], 0;
	}
	if (envmap)
		++g_ccount.why[3];
	if (!mesh)
		mesh = mesh_build(res, vbuf, total);
	if (mesh && compiled) {
		struct char_op *owned = NULL;
		int store = 1;

		if (plan_nops) {
			if (tmp_ops != stack_ops) {
				owned = tmp_ops;
				tmp_ops = NULL;
			} else {
				owned = (struct char_op *)malloc(
					plan_nops * sizeof(*owned));
				if (owned)
					memcpy(owned, tmp_ops,
					       plan_nops * sizeof(*owned));
				else
					store = 0;
			}
		}
		if (store) {
			free(mesh->ops);
			mesh->ops = owned;
			mesh->nops = plan_nops;
			mesh->cmd = cmd;
			mesh->has_env = plan_has_env;
			mesh->draw_before_tex = plan_dbt;
			mesh->plan_ok = 1;
			plan_ops = mesh->ops;
		}
	}
	if (tmp_ops && tmp_ops != stack_ops)
		free(tmp_ops);
	GfxBuf *uv = mesh ? mesh->uv : NULL;
	GfxBuf *vb = mesh ? mesh->vb : NULL;
	uint32_t uvsize = total * 8, ibsize = 0, isize = 2;
	/*
	 * With the worker on, the batch is sent from here (d3d8_world_front).
	 * Its index buffer and textures stay the game's interfaces, carried in
	 * the items' pointers, until the worker resolves them (chars_run).
	 */
	int front = d3d8_world_front();
	uint32_t ib_iface = rd32(vbuf + 0x40);
	GfxBuf *ib = !front ? d3d8_world_ibuf(ib_iface, &ibsize, &isize) :
		     d3d8_world_ibuf_info(ib_iface, &ibsize, &isize) ?
			      (GfxBuf *)(uintptr_t)ib_iface :
			      NULL;
	/*
	 * Find the mesh's own skeleton: the part of its model whose mesh list
	 * holds it (CYyModel +0x44 -> CYyModelBase, next +4; meshes at +0x20,
	 * next +4; CYySkl at +8: Sk2 handle +0xc, palette +0x14). The game's
	 * current palette ([0x1045ec20]) is the last actor it posed. In a crowd
	 * its animation level of detail skips posing some actors for a frame
	 * and draws their old skinned buffers, so that palette can belong to
	 * another actor.
	 */
	uint32_t pal = 0, nb = 0;
	uint32_t head = rd32(model + 0x44);

	if (model == g_char_last_model && head == g_char_last_head &&
	    g_char_last_part) {
		if (g_char_last_mesh && rd32(g_char_last_mesh + 4) == g->ecx) {
			g_char_last_mesh = g->ecx;
			pal = g_char_last_pal;
			nb = g_char_last_nb;
		} else {
			for (uint32_t m = rd32(g_char_last_part + 0x20), j = 0;
			     m && j < 256; m = rd32(m + 4), ++j) {
				if (m == g->ecx) {
					g_char_last_mesh = m;
					pal = g_char_last_pal;
					nb = g_char_last_nb;
					break;
				}
			}
		}
	}
	if (!pal) {
		for (uint32_t part = head, k = 0; part && k < 16 && !pal;
		     part = rd32(part + 4), ++k) {
			for (uint32_t m = rd32(part + 0x20), j = 0;
			     m && j < 256; m = rd32(m + 4), ++j) {
				if (m == g->ecx) {
					uint32_t h = rd32(part + 0xc);
					uint32_t sk2 = h ? rd32(h) : 0;

					pal = rd32(part + 0x14);
					nb = sk2 ? rd16(sk2 + 0x32) : 0;
					if (pal) {
						g_char_last_model = model;
						g_char_last_head = head;
						g_char_last_part = part;
						g_char_last_mesh = m;
						g_char_last_pal = pal;
						g_char_last_nb = nb;
					}
					break;
				}
			}
		}
	}
	if (!pal || !nb)
		pal = rd32(FFXI_SCENE_PALETTE),
		nb = rd32(FFXI_SCENE_BONES) & 0xff;
	else if (pal != rd32(FFXI_SCENE_PALETTE))
		++g_ccount.stale;
	if (!vb || !uv || !ib || uvsize < total * 8 || !pal || !nb ||
	    nb > 128) {
		static int told;
		if (g_log && told < 12 && (!uv || uvsize < total * 8))
			++told, rt_log("[recomp] scene: characters: uv %p size %u for %u vertices (%u rigid, %u weighted, +0x60 %u, +0x58 %u)\n",
				       (void *)uv, uvsize, total, rd16(counts),
				       rd16(counts + 2), rd32(vbuf + 0x60),
				       rd32(vbuf + 0x58));
		return ++g_ccount.why[!vb			? 4 :
				      !uv || uvsize < total * 8 ? 5 :
				      !ib			? 6 :
								  7],
		       0;
	}
	/* Taken. Copy this draw's per-actor state. */
	hide_set(model, rd8(res + 0x33));
	static uint32_t last_pal, last_base, last_nb,
		last_npal; /* an actor's meshes share a palette: copy once */
	uint32_t palbase;
	if (pal == last_pal && nb == last_nb && g_npal == last_npal &&
	    g_npal >= nb)
		palbase = last_base;
	else {
		if (g_npal + nb > g_cappal) {
			g_cappal = (g_npal + nb) * 2 + 1024;
			g_pal = (float *)realloc(g_pal, (size_t)g_cappal * 64);
		}
		palbase = g_npal;
#ifdef FFXI_WII
		for (uint32_t i = 0; i < 16 * nb; ++i)
			g_pal[16 * (size_t)g_npal + i] = rdf32(pal + 4 * i);
#else
		memcpy(g_pal + 16 * (size_t)g_npal, GUEST_PTR(pal),
		       (size_t)nb * 64);
#endif
		g_npal += nb;
		last_pal = pal, last_base = palbase, last_nb = nb,
		last_npal = g_npal;
	}
	float W[16], V[16], P[16], WV[16], WVP[16];

	if (!d3d8_get_transform(256, W) || !d3d8_get_transform(2, V) ||
	    !d3d8_get_transform(3, P))
		return 0;
	if (!g_char_vp_valid || !mat_eq(V, g_char_v) || !mat_eq(P, g_char_p)) {
		memcpy(g_char_v, V, sizeof(g_char_v));
		memcpy(g_char_p, P, sizeof(g_char_p));
		mat_mul(g_char_vp, V, P);
		g_char_vp_valid = 1;
	}
	if (env_mats) {
		mat_mul(WV, W, V);
		mat_mul(WVP, WV, P);
	} else {
		mat_mul(WVP, W, g_char_vp);
	}
	uint32_t fog_on = 0, fog_col = 0, fs = 0, fe = 0;
	d3d8_get_render_state(28, &fog_on), d3d8_get_render_state(34, &fog_col),
		d3d8_get_render_state(36, &fs), d3d8_get_render_state(37, &fe);
	uint32_t amb = rd32(FFXI_SCENE_ACTOR_AMBIENT),
		 mat = FFXI_SCENE_ACTOR_MATERIAL;
	int mirror = rd8(res + 0x34) & 1;
	uint8_t vbuf_cls8 = rd8(vbuf + 0x69);
	uint32_t cur_state = ~0u, drawn = 0;
	uint32_t max_idx = ibsize / isize;
	GfxTex *tex = NULL;
	uint32_t tex_iface = 0, last_tex_iface = 0;
	GfxSampler tex_samp, front_samp, env_samp;
	int front_samp_ok = 0;
	int hidden = 0;

	memset(&tex_samp, 0, sizeof(tex_samp));
	memset(&front_samp, 0, sizeof(front_samp));
	memset(&env_samp, 0, sizeof(env_samp));
	/*
	 * The material's environment layer (env_of_op): its kind, texture,
	 * D3DTS_TEXTURE1 and factor alpha. Made at its first draw.
	 */
	int cur_env = 0;
	uint32_t env_iface = 0, env_xf = 0, env_alpha = 0, env_index = 0;
	GfxTex *env_tex = NULL;

	for (uint32_t oi = 0; oi < plan_nops; ++oi) {
		struct char_op *co = &plan_ops[oi];

		if (co->kind == CHAR_OP_MAT) {
			uint32_t cls = (vbuf_cls8 && co->cls8) ? 8 : co->cls;

			hidden = rd8(model + 0xa8 + cls) != 0;
			g_mat_color = co->a;
			g_mat_f = co->scale;
			cur_state = ~0u; /* made at its first draw */
			cur_env = (env_mats && (co->env_norm || co->env_cube)) ?
					  env_of_op(co, &env_iface, &env_xf,
						    &env_alpha) :
					  0;
			env_index = 0;
			continue;
		}
		if (co->kind == CHAR_OP_TEX) {
			if (!co->tex_done || !(rd16(co->at) & 1)) {
				if (!(rd16(co->at) & 1)) {
					uint32_t o = guest_thiscall(
						FFXI_SCENE_TEX_FIND,
						rd32(FFXI_SCENE_TEX_MGR), 2,
						(uint32_t[]){ co->at + 2,
							      res });
					wr8(co->at, rd8(co->at) | 1);
					wr32(co->at + 2, o);
				}
				co->a = rd32(co->at + 2);
				co->tex_done = 1;
			}
			uint32_t o = co->a;

			if (o) {
				tex_iface = rd32(o + 0x40);
				if (!tex_iface)
					tex_iface = rd32(o + 0x44);
				if (!tex_iface) {
					tex = NULL;
					last_tex_iface = 0;
				} else if (front) {
					tex = (GfxTex *)(uintptr_t)tex_iface;
				} else if (tex_iface != last_tex_iface) {
					tex = d3d8_world_texture(tex_iface);
					last_tex_iface = tex_iface;
					if (tex) {
						memset(&tex_samp, 0,
						       sizeof(tex_samp));
						d3d8_world_sampler(tex_iface,
								   &tex_samp);
					}
				}
			}
			continue;
		}
		/* CHAR_OP_DRAW */
		uint32_t idx = co->a, n = co->b, nidx = co->nidx;

		if (!hidden && tex && idx + nidx <= max_idx) {
			if (front && !front_samp_ok) {
				d3d8_world_sampler_front(&front_samp);
				front_samp_ok = 1;
			}
			if (cur_state == ~0u) {
				cur_state = char_state(W, WVP, amb, mat, tint,
						       fog_on, fog_col, fs, fe);
				if (cur_env) {
					/*
					 * The factor 1002da20 sets for it: the
					 * tint over 0x80808080 ([0x1034f5cc])
					 * with the record's alpha. The layer
					 * uses world x view, D3DTS_TEXTURE1 as
					 * the game has it now, and the texture.
					 */
					uint32_t tf =
						(tfactor(0x80808080u, tint) &
						 0xffffffu) |
						env_alpha;
					float *t4 =
						g_cstates[cur_state].tfactor;
					t4[0] = (float)((tf >> 16) & 255) /
						255.0f,
					t4[1] = (float)((tf >> 8) & 255) /
						255.0f;
					t4[2] = (float)(tf & 255) / 255.0f,
					t4[3] = (float)(tf >> 24) / 255.0f;
					env_tex =
						front ? (GfxTex *)(uintptr_t)
								env_iface :
							d3d8_world_texture_any(
								env_iface);
					if (env_tex)
						env_index = char_env_push(
							WV, env_xf, cur_env,
							front, env_iface,
							front ? &front_samp :
								&tex_samp,
							&env_samp);
				}
			}
			for (int m = 0; m <= mirror; ++m) {
				GfxCharItem **list = envmap ? &g_soitems :
							      &g_citems;
				uint32_t *nl = envmap ? &g_nsoitems :
							&g_ncitems,
					 *cap = envmap ? &g_capsoitems :
							 &g_capcitems;
				if (*nl == *cap) {
					*cap = *cap ? *cap * 2 : 1024;
					*list = (GfxCharItem *)realloc(
						*list, *cap * sizeof **list);
				}
				GfxCharItem *it = &(*list)[(*nl)++];

				it->vb = vb;
				it->uv = uv;
				it->ib = ib;
				it->index_size = isize;
				it->first = idx;
				it->count = n;
				it->prim = co->prim;
				it->palette = palbase;
				it->state = cur_state;
				it->mirror = (uint32_t)m;
				it->tex = tex;
				it->samp = front ? front_samp : tex_samp;
				it->env = env_index;
				it->env_tex = env_index ? env_tex : NULL;
				if (env_index)
					it->env_samp = env_samp;
				++g_ccount.items;
			}
		}
		drawn += nidx;
	}
	if (envmap) {
		chars_pending();
		return 0; /* the game draws it (its shadow is ours) */
	}
	/*
	 * Leave what 1002dc10 leaves: the model skinned this frame, and the
	 * index count in its fifth argument.
	 */
	wr8(model + 0xb8, 1);
	uint32_t a5 = rt_arg(g, 4), a6 = rt_arg(g, 5);
	if (a5)
		wr32(a5, drawn);
	if (a6)
		wr32(a6, 0);
	g_ccount.env_meshes += env_mats > 0;
	chars_pending();
	return 1;
}

static int g_chars_off; /* FFXI_SCENE_CHARS=0: the zone only */
/*
 * A take is running. Its game calls (resource and texture lookups) may reach
 * d3d8's front flush, which waits for the take to end, because the take's items
 * point into the arrays that flush would send and empty.
 */
static int g_taking, g_send_put_off;
static void chars_send(void);
static void chars_flush(void);

#if defined(HAVE_SELF)
static GfxCharItem
	*g_self_items; /* the mesh's items as taken, for its shadow picture */
static uint32_t g_self_n, g_self_cap, g_self_nb;
static float g_self_pal[128 * 16];

/*
 * After a take in shadow mode 1, before anything can send the batch: keep the
 * items from n0 on and their palette.
 */
static void self_keep(uint32_t n0)
{
	g_self_n = g_ncitems > n0 ? g_ncitems - n0 : 0;
	if (!g_self_n)
		return;
	if (g_self_n > g_self_cap)
		g_self_cap = g_self_n * 2,
		g_self_items = (GfxCharItem *)realloc(
			g_self_items, g_self_cap * sizeof *g_self_items);
	memcpy(g_self_items, g_citems + n0, g_self_n * sizeof *g_self_items);
	uint32_t base =
		g_self_items[0]
			.palette; /* one palette a mesh, the batch's last */
	g_self_nb = g_npal - base;
	if (g_self_nb > 128)
		g_self_n = 0;
	else
		memcpy(g_self_pal, g_pal + 16 * (size_t)base,
		       (size_t)g_self_nb * 64);
}

static void self_send(void)
{
	d3d8_world_front() ? chars_send() : chars_flush();
}

static void self_shadow(uint32_t model)
{
	if (!g_self_n)
		return;
	uint32_t tf = 0x80808080u;
	d3d8_get_render_state(60, &tf);
	self_send(); /* (what is recorded so far, into the target as it is) */
	if (!(guest_thiscall(SELF_BEGIN, model + 0x48, 2,
			     (uint32_t[]){ SELF_TEXTURES, tf }) &
	      0xff))
		return; /* too far, or no picture: the game draws none */
	float W[16], V[16], P[16], WV[16];
	if (d3d8_get_transform(256, W) && d3d8_get_transform(2, V) &&
	    d3d8_get_transform(3, P)) {
		if (g_npal + g_self_nb > g_cappal)
			g_cappal = (g_npal + g_self_nb) * 2 + 1024,
			g_pal = (float *)realloc(g_pal, (size_t)g_cappal * 64);
		memcpy(g_pal + 16 * (size_t)g_npal, g_self_pal,
		       (size_t)g_self_nb * 64);
		if (g_ncstates == g_capcstates)
			g_capcstates = g_capcstates ? g_capcstates * 2 : 256,
			g_cstates = (GfxCharState *)realloc(
				g_cstates, g_capcstates * sizeof *g_cstates);
		GfxCharState *s = &g_cstates[g_ncstates];
		memset(s, 0, sizeof *s);
		mat_mul(WV, W, V);
		mat_mul(s->wvp, WV, P);
		memcpy(s->world, W, sizeof s->world);
		s->fog[1] = 1.0f;
		if (g_ncitems + g_self_n > g_capcitems)
			g_capcitems = (g_ncitems + g_self_n) * 2,
			g_citems = (GfxCharItem *)realloc(
				g_citems, g_capcitems * sizeof *g_citems);
		for (uint32_t i = 0; i < g_self_n; ++i) {
			GfxCharItem *it = &g_citems[g_ncitems++];
			*it = g_self_items[i];
			it->palette = g_npal, it->state = g_ncstates,
			it->env = 0, it->env_tex = NULL;
		}
		g_npal += g_self_nb, ++g_ncstates;
		g_cmask = 1;
		chars_pending();
		self_send();
		g_cmask = 0;
	}
	guest_thiscall(SELF_END, model + 0x48, 1, (uint32_t[]){ 0 });
}
#endif

#ifdef FFXI_WII
static void mesh_draw_body(Guest *g);

/* A mesh's draws are a character's for the GX back end, whoever draws them. */
static void mesh_draw(Guest *g)
{
	d3d8_chars_scope(1);
	mesh_draw_body(g);
	d3d8_chars_scope(0);
}

/*
 * The mesh's own skeleton's palette and bone count, from the part of its
 * model whose mesh list holds it. Both 0 when not found.
 */
static void own_palette(uint32_t mesh, uint32_t model, uint32_t *pal,
			uint32_t *nb)
{
	*pal = 0;
	*nb = 0;
	for (uint32_t part = rd32(model + 0x44), k = 0; part && k < 16 && !*pal;
	     part = rd32(part + 4), ++k)
		for (uint32_t m = rd32(part + 0x20), j = 0; m && j < 256;
		     m = rd32(m + 4), ++j)
			if (m == mesh) {
				uint32_t h = rd32(part + 0xc);
				uint32_t sk2 = h ? rd32(h) : 0;

				*pal = rd32(part + 0x14);
				*nb = sk2 ? rd16(sk2 + 0x32) : 0;
				break;
			}
}

/* With the scene renderer off, gxchars may draw the mesh: 1 when it did. */
static int mesh_draw_gx(Guest *g)
{
	uint32_t model = rt_arg(g, 1), handle = rd32(g->ecx + 8);
	uint32_t mgr = rd32(FFXI_SCENE_RES_MGR), pal, nb;
	uint32_t res = mgr && handle ?
			       guest_thiscall(FFXI_SCENE_RES_GET, mgr, 1,
					      (uint32_t[]){ handle }) :
			       0;

	own_palette(g->ecx, model, &pal, &nb);
	return gxchars_mesh_draw(g, res, model, pal, nb);
}

static void mesh_draw_body(Guest *g)
{
	if ((!g_on && !g_chars_only) || g_flushing || g_chars_off) {
		if (!g_on && !g_flushing && gxchars_on() && mesh_draw_gx(g))
			return;
		rt_orig_mesh_draw(g);
#else
static void mesh_draw(Guest *g)
{
	if ((!g_on && !g_chars_only) || g_flushing || g_chars_off) {
		rt_orig_mesh_draw(g);
#endif
		return;
	}
	uint32_t mesh = g->ecx, model = rt_arg(g, 1), handle = rd32(mesh + 8);
	uint32_t mgr = rd32(FFXI_SCENE_RES_MGR);
	uint32_t res = mgr && handle ?
			       guest_thiscall(FFXI_SCENE_RES_GET, mgr, 1,
					      (uint32_t[]){ handle }) :
			       0;
	++g_ccount.meshes;
	++g_taking;
	uint32_t why0[8], sil0 = g_ccount.state_why[2];
	memcpy(why0, g_ccount.why, sizeof why0);
#if defined(HAVE_SELF)
	uint32_t n0 = g_ncitems;
	int self = rd8(FFXI_SCENE_SHADOW_MODE) == 1;
	g_self_n = 0;
#endif
	gfx_cpu_enter(GFX_CPU_SCENE);
	int took = chars_take(g, res, model);

	gfx_cpu_leave(GFX_CPU_SCENE);
#if defined(HAVE_SELF)
	if (took && self)
		self_keep(n0);
#endif
	--g_taking;
	if (g_send_put_off)
		g_send_put_off = 0,
		chars_send(); /* a flush the take's game calls requested */
	if (!took) {
		++g_ccount.left;
		/*
		 * FFXI_SILPROBE (with FFXI_D3D_WORKER=0): logs the state of the
		 * game's draws for a few meshes left to it, by kind (silhouette
		 * shadows, environment-mapped), every 10 s, up to 4 times each.
		 */
		static int probe = -1, probed[2];
		static uint32_t probe_at[2];
		if (probe < 0)
			probe = getenv("FFXI_SILPROBE") &&
						*getenv("FFXI_SILPROBE") ?
					1 :
					0;
		int pk = g_ccount.state_why[2] != sil0 ? 0 :
			 g_ccount.why[3] != why0[3]    ? 1 :
							 -1;
		if (probe && pk >= 0 && probed[pk] < 4 &&
		    g_frame_no - probe_at[pk] > 600) {
			probe_at[pk] = g_frame_no, ++probed[pk];
			float W[16], V[16], P[16];
			int x = d3d8_get_transform(256, W) &&
				d3d8_get_transform(2, V) &&
				d3d8_get_transform(3, P);
			rt_log("[recomp] scene: probe, a mesh left to the game (%s), frame %u, model %08x, shadow mode %u, tint %08x; "
			       "P %.3f %.3f %.3f %.3f / %.3f %.3f; V %.2f %.2f %.2f %.2f; W %.2f %.2f %.2f\n",
			       pk ? "environment-mapped" : "silhouette",
			       g_frame_no, model, rd16(FFXI_SCENE_SHADOW_MODE),
			       rd32(FFXI_SCENE_TINT), x ? P[0] : 0,
			       x ? P[5] : 0, x ? P[10] : 0, x ? P[11] : 0,
			       x ? P[14] : 0, x ? P[15] : 0, x ? V[12] : 0,
			       x ? V[13] : 0, x ? V[14] : 0, x ? V[0] : 0,
			       x ? W[12] : 0, x ? W[13] : 0, x ? W[14] : 0);
			d3d8_probe_draws = 3;
		}
		uint64_t t0 = g_log ? rt_monotonic_ns() : 0;
		rt_orig_mesh_draw(g);
		d3d8_probe_draws = 0;
		if (t0) {
			int w = 0;
			while (w < 7 && g_ccount.why[w] == why0[w])
				++w;
			g_ccount.left_ns[w] += rt_monotonic_ns() - t0;
		}
		return;
	}
#if defined(HAVE_SELF)
	if (self)
		self_shadow(model);
#endif
	rt_return(g, 0, 0x18);
}

static void chars_reset(void)
{
	g_ncitems = g_nsoitems = g_ncstates = g_npal = g_ncenv = 0;
	g_char_last_model = 0;
	g_char_vp_valid = 0;
}

/*
 * Every character taken so far this frame, for the shadows. A frame has a batch
 * for each run of the game's draws between the scene renderer's (several in a
 * crowd). Each batch's shadow layer is drawn from all of them, so a character
 * casts on those in later batches and receives from earlier ones, the same
 * every frame.
 */
static GfxCharItem *g_shitems;
static GfxCharState *g_shstates;
static float *g_shpal;
static uint32_t g_nshitems, g_capshitems, g_nshstates, g_capshstates, g_nshpal,
	g_capshpal;

static void chars_shadow_reset(void)
{
	g_nshitems = g_nshstates = g_nshpal = 0;
}

/*
 * Adds this batch's characters to the frame's, and returns the frame's so far
 * as one character frame (f's viewport).
 */
static void chars_shadow_frame(GfxCharFrame *out, const GfxCharFrame *f)
{
	if (g_nshitems + f->nitem + g_nsoitems > g_capshitems)
		g_capshitems = (g_nshitems + f->nitem + g_nsoitems) * 2,
		g_shitems = (GfxCharItem *)realloc(
			g_shitems, g_capshitems * sizeof *g_shitems);
	if (g_nshstates + f->nstate > g_capshstates)
		g_capshstates = (g_nshstates + f->nstate) * 2,
		g_shstates = (GfxCharState *)realloc(
			g_shstates, g_capshstates * sizeof *g_shstates);
	if (g_nshpal + f->nbones > g_capshpal)
		g_capshpal = (g_nshpal + f->nbones) * 2,
		g_shpal = (float *)realloc(g_shpal, (size_t)g_capshpal * 64);
	memcpy(g_shpal + 16 * (size_t)g_nshpal, f->palette,
	       (size_t)f->nbones * 64);
	memcpy(g_shstates + g_nshstates, f->state,
	       f->nstate * sizeof *f->state);
	for (uint32_t i = 0; i < f->nitem + g_nsoitems;
	     ++i) /* (and those that only cast) */
	{
		GfxCharItem it = i < f->nitem ? f->item[i] :
						g_soitems[i - f->nitem];
		it.palette += g_nshpal, it.state += g_nshstates;
		g_shitems[g_nshitems + i] = it;
	}
	g_nshitems += f->nitem + g_nsoitems, g_nshstates += f->nstate,
		g_nshpal += f->nbones;
	*out = *f;
	out->palette = g_shpal, out->nbones = g_nshpal, out->state = g_shstates,
	out->nstate = g_nshstates;
	out->item = g_shitems, out->nitem = g_nshitems;
	out->env = NULL,
	out->nenv = 0; /* (the shadow layer has no environment layer) */
}

static int chars_frame_of(GfxCharFrame *fp, const uint32_t vp[6],
			  const uint32_t gvp[6])
{
	if (!g_ncitems && !g_nsoitems)
		return 0;
	GfxCharFrame f;
	memset(&f, 0, sizeof f);
	memcpy(f.vp, vp, sizeof f.vp);
	f.pixel[0] = gvp[2] ? 1.0f / (float)gvp[2] : 0.0f,
	f.pixel[1] = gvp[3] ? 1.0f / (float)gvp[3] : 0.0f;
	f.alpha_ref = 69.0f; /* the model state's ALPHAREF 0x45, GREATER */
	f.palette = g_pal, f.nbones = g_npal, f.state = g_cstates,
	f.nstate = g_ncstates, f.item = g_citems, f.nitem = g_ncitems;
	f.env = g_cenv, f.nenv = g_ncenv;
	f.mask = g_cmask;
	*fp = f;
	return 1;
}

/*
 * This frame's windowed brightness factor per channel (1000be50 on a grey
 * light). 0 when the game isn't windowed.
 */
static void chars_frame(void)
{
	uint32_t l = g_scratch + 0x180, dev = rd32(FFXI_SCENE_DEV);
	memset(GUEST_PTR(l), 0, 0x68);
	wr32(l, 3);
#ifdef FFXI_WII
	for (int c = 0; c < 3; ++c)
		wrf32(l + 4 + 4u * c, 0.5f);
	wrf32(l + 0x44, 1.0f);
#else
	float half = 0.5f, one = 1.0f;
	for (int c = 0; c < 3; ++c)
		memcpy(GUEST_PTR(l + 4 + 4u * c), &half, 4);
	memcpy(GUEST_PTR(l + 0x44), &one, 4);
#endif
	g_wf[0] = g_wf[1] = g_wf[2] = 0.0f;
	if (dev && (guest_thiscall(FFXI_SCENE_LIGHT_FACTOR, dev, 1,
				   (uint32_t[]){ l }) &
		    0xff))
		for (int c = 0; c < 3; ++c)
			g_wf[c] = rdf32(l + 4 + 4u * c) / 0.5f;
}

/*
 * FFXI_SCENE_CHARS=1 with the scene renderer off (or a build without the zone's
 * addresses). Only the characters are taken, and the game draws the rest. Their
 * batch is drawn at the game's next draw that isn't a character's (the world
 * flush), into the game's targets as they are then, with none of the zone
 * renderer's effects.
 */

static void chars_flush(void)
{
	if (!g_pending || g_flushing)
		return;
	g_pending = 0;
	g_flushing = 1;
	uint32_t vp[6], gvp[6];
	GfxCharFrame cf;
	if (d3d8_world_begin(vp, gvp) && chars_frame_of(&cf, vp, gvp) &&
	    cf.nitem)
		gfx_chars_draw(&cf);
	chars_reset();
	g_flushing = 0;
}

/*
 * With the worker on (d3d8_world_front). Copies the batch's palette, states and
 * items on the game's thread and sends them to the worker (d3d8_host_call)
 * before the next call. The worker resolves the index buffers, textures, each
 * sampler's texture part and the current targets, then draws.
 */
typedef struct CharsRec {
	uint32_t nbones, nstate, nitem, nenv, mask, pad[3];
} CharsRec;

/*
 * FFXI_SCENELOG: what the worker made of the batches. Counted on the worker,
 * logged from the game's thread, because stdio from any thread but the main one
 * breaks on the Switch.
 */
static volatile uint32_t g_cr_batches, g_cr_items, g_cr_no_ib, g_cr_no_tex,
	g_cr_no_begin;
static uint32_t g_cs_sends, g_cs_items;

static void chars_run(const void *data)
{
	const CharsRec *h = (const CharsRec *)data;
	const uint8_t *p = (const uint8_t *)(h + 1);
	const float *pal = (const float *)p;
	p += (size_t)h->nbones * 64;
	const GfxCharState *st = (const GfxCharState *)p;
	p += (size_t)h->nstate * sizeof *st;
	GfxCharItem *it = (GfxCharItem *)(uintptr_t)
		p; /* (the record is the worker's to change) */
	p += (size_t)h->nitem * sizeof *it;
	const GfxCharEnv *env = (const GfxCharEnv *)p;
	for (uint32_t i = 0; i < h->nitem; ++i) {
		uint32_t ib_iface = (uint32_t)(uintptr_t)it[i].ib,
			 tex_iface = (uint32_t)(uintptr_t)it[i].tex, size = 0,
			 isize = 2;
		it[i].ib = d3d8_world_ibuf(ib_iface, &size, &isize);
		it[i].tex = d3d8_world_texture(tex_iface);
		d3d8_world_sampler_fix(tex_iface, &it[i].samp);
		g_cr_no_ib += !it[i].ib, g_cr_no_tex += !it[i].tex;
		if (it[i].env) {
			uint32_t env_iface = (uint32_t)(uintptr_t)it[i].env_tex;
			it[i].env_tex = d3d8_world_texture_any(env_iface);
			d3d8_world_sampler_fix(env_iface, &it[i].env_samp);
		}
	}
	g_cr_batches++, g_cr_items += h->nitem;
	uint32_t vp[6], gvp[6];
	if (!d3d8_world_begin(vp, gvp)) {
		g_cr_no_begin++;
		return;
	}
	GfxCharFrame f;
	memset(&f, 0, sizeof f);
	memcpy(f.vp, vp, sizeof f.vp);
	f.pixel[0] = gvp[2] ? 1.0f / (float)gvp[2] : 0.0f,
	f.pixel[1] = gvp[3] ? 1.0f / (float)gvp[3] : 0.0f;
	f.alpha_ref =
		69.0f; /* the model state's ALPHAREF 0x45, GREATER (chars_frame_of's) */
	f.palette = pal, f.nbones = h->nbones, f.state = st,
	f.nstate = h->nstate, f.item = it, f.nitem = h->nitem;
	f.env = env, f.nenv = h->nenv, f.mask = h->mask;
	gfx_chars_draw(&f);
}

static void chars_send(void)
{
	if (g_taking) {
		g_send_put_off = 1;
		return;
	}
	if (!g_pending || g_flushing)
		return;
	g_pending = 0;
	if (g_ncitems && g_npal) {
		static uint8_t *buf;
		static size_t cap;
		size_t n = sizeof(CharsRec) + (size_t)g_npal * 64 +
			   (size_t)g_ncstates * sizeof *g_cstates +
			   (size_t)g_ncitems * sizeof *g_citems +
			   (size_t)g_ncenv * sizeof *g_cenv;
		uint8_t *to =
			(uint8_t *)d3d8_host_call_begin(chars_run, (uint32_t)n);
		if (!to && n > cap)
			cap = n * 2, buf = (uint8_t *)realloc(buf, cap);
		CharsRec *h = (CharsRec *)(to ? to : buf);
		h->nbones = g_npal, h->nstate = g_ncstates,
		h->nitem = g_ncitems, h->nenv = g_ncenv, h->mask = g_cmask;
		uint8_t *p = (uint8_t *)(h + 1);
		memcpy(p, g_pal, (size_t)g_npal * 64), p += (size_t)g_npal * 64;
		memcpy(p, g_cstates, (size_t)g_ncstates * sizeof *g_cstates),
			p += (size_t)g_ncstates * sizeof *g_cstates;
		memcpy(p, g_citems, (size_t)g_ncitems * sizeof *g_citems),
			p += (size_t)g_ncitems * sizeof *g_citems;
		if (g_ncenv)
			memcpy(p, g_cenv, (size_t)g_ncenv * sizeof *g_cenv);
		if (to)
			d3d8_host_call_end();
		else
			d3d8_host_call(chars_run, buf, (uint32_t)n);
		g_cs_sends++, g_cs_items += g_ncitems;
	}
	chars_reset();
}

/* A frame of the characters alone (for scene_frame). */
static void chars_only_frame(void)
{
	if (g_pending)
		d3d8_world_front() ? chars_send() : chars_flush();
	++g_frame_no; /* chars_take's per-frame caches need it */
	chars_reset();
#if defined(FFXI_SCENE_CHAR_DRAW) && defined(FFXI_SCENE_CHAR_DRAW_END)
	/*
	 * The game's own character draws (meshes left to it) don't end the
	 * batch. It is drawn after them.
	 */
	d3d8_world_ranges(0, 0, FFXI_SCENE_CHAR_DRAW, FFXI_SCENE_CHAR_DRAW_END,
			  0);
#endif
	chars_frame();
	static uint32_t frames;
	if (g_log && ++frames >= 120) {
		rt_log("[recomp] scene: characters alone, %u frames: %.0f mesh draws taken a frame, %.0f left to the game (kind %u, "
		       "buffers %u, state %u, stream %u, vb %u, uv %u, ib %u, palette %u), %.0f draw items a frame, %u meshes built, "
		       "%.1f a frame with their environment layer\n",
		       frames,
		       (double)(g_ccount.meshes - g_ccount.left) / frames,
		       (double)g_ccount.left / frames, g_ccount.why[0],
		       g_ccount.why[1], g_ccount.why[2], g_ccount.why[3],
		       g_ccount.why[4], g_ccount.why[5], g_ccount.why[6],
		       g_ccount.why[7], (double)g_ccount.items / frames,
		       g_ccount.built, (double)g_ccount.env_meshes / frames);
		rt_log("[recomp] scene: characters left to the game, its draws in ms a frame by why: kind %.2f, buffers %.2f "
		       "(no buffer %u, not skinned %u, no index buffer %u), state %.2f (fading %u, shine %u, silhouettes %u), "
		       "stream %.2f, vb %.2f, uv %.2f, ib %.2f, palette %.2f\n",
		       g_ccount.left_ns[0] * 1e-6 / frames,
		       g_ccount.left_ns[1] * 1e-6 / frames, g_ccount.buf_why[0],
		       g_ccount.buf_why[1], g_ccount.buf_why[2],
		       g_ccount.left_ns[2] * 1e-6 / frames,
		       g_ccount.state_why[0], g_ccount.state_why[1],
		       g_ccount.state_why[2],
		       g_ccount.left_ns[3] * 1e-6 / frames,
		       g_ccount.left_ns[4] * 1e-6 / frames,
		       g_ccount.left_ns[5] * 1e-6 / frames,
		       g_ccount.left_ns[6] * 1e-6 / frames,
		       g_ccount.left_ns[7] * 1e-6 / frames);
		if (d3d8_world_front())
			rt_log("[recomp] scene: characters sent to the worker: %.1f batches a frame, %.0f items; it ran %.1f batches, %.0f "
			       "items, of them %.1f without their index buffer, %.1f without their texture; %u batches with no target\n",
			       (double)g_cs_sends / 120,
			       (double)g_cs_items / 120,
			       (double)g_cr_batches / 120,
			       (double)g_cr_items / 120,
			       (double)g_cr_no_ib / 120,
			       (double)g_cr_no_tex / 120, g_cr_no_begin);
		g_cs_sends = g_cs_items = 0, g_cr_batches = g_cr_items =
						     g_cr_no_ib = g_cr_no_tex =
							     g_cr_no_begin = 0;
		memset(&g_ccount, 0, sizeof g_ccount);
		frames = 0;
	}
}
#endif /* characters */
#ifdef HAVE_SCENE

#ifdef FFXI_HOOK_FX_DRAW
extern GuestFn rt_hook_fx_draw;
/*
 * 10046070 is the one draw entry of every effect element (ordering-table
 * flush). Counted for the log.
 */
static void fx_draw(Guest *g)
{
	(void)g;
	++g_count.fx_calls;
}
#endif
#else
/*
 * A build with host64's level-of-detail hook but not the rest of the scene
 * renderer's addresses (2025-12-26): the game draws its zone.
 */
uint32_t scene_zone_pick(uint32_t inst, uint32_t model, uint32_t lights,
			 int moving)
{
	(void)inst, (void)lights, (void)moving;
	return model;
}
#endif /* HAVE_SCENE */

#if defined(HAVE_SCENE) || defined(HAVE_CHARS)
/*
 * The world flush (d3d8_set_world_flush): draws the scene renderer's batch, or
 * the characters' alone.
 */
static void world_flush(void)
{
	gfx_cpu_enter(GFX_CPU_SCENE);
#ifdef HAVE_SCENE
#ifdef HAVE_CHARS
	if (g_on || !g_chars_only)
#endif
	{
		if (g_pending)
			flush();
		else if (g_pick_batch == g_batch_no)
			batch_advance();
		gfx_cpu_leave(GFX_CPU_SCENE);
		return;
	}
#endif
#ifdef HAVE_CHARS
	chars_flush();
#endif
	gfx_cpu_leave(GFX_CPU_SCENE);
}
#endif

void scene_setup(void)
{
	const char *log = getenv("FFXI_SCENELOG");

	g_log = log && log[0] && log[0] != '0';
#ifdef HAVE_SCENE
	const char *cull = getenv("FFXI_SCENE_CULL");

	g_cull = !(cull && cull[0] == '0');
#endif
#ifdef HAVE_CHARS
	const char *ch = getenv("FFXI_SCENE_CHARS");

	g_chars_off = ch && ch[0] == '0';
	g_chars_only = ch && ch[0] == '1';
#endif
#ifdef HAVE_SCENE
	g_have = 1;
#endif
#if defined(HAVE_CHARS) && !defined(HAVE_SCENE)
	if (g_chars_only)
#endif
#if defined(HAVE_SCENE) || defined(HAVE_CHARS)
	{
		g_scratch = gheap_alloc(0x200, 1);
		d3d8_set_world_flush(world_flush);
#ifdef HAVE_CHARS
		rt_wrap_mesh_draw = mesh_draw;
		if (g_chars_only) /* worker on: sent by chars_send */
			d3d8_set_world_front_flush(chars_send);
		if (g_chars_only)
			rt_log("[recomp] scene: the characters drawn by the scene renderer (FFXI_SCENE_CHARS=1), the zone by the game\n");
#endif
	}
#endif
#ifdef HAVE_SCENE
#ifdef FFXI_HOOK_FX_DRAW
	if (g_log)
		rt_hook_fx_draw = fx_draw;
#endif
#else
	if (gfx_fx_get("scene") != 0.0f)
		rt_log("[recomp] scene: build %s has no scene renderer addresses; the game draws its zone\n",
		       FFXI_BUILD);
#endif
#ifdef FFXI_WII
#ifdef HAVE_CHARS
	gxchars_setup(rt_wrap_mesh_draw == mesh_draw);
#else
	gxchars_setup(0);
#endif
#endif
}

#ifdef HAVE_SCENE
/*
 * The game's Bump Mapping (option 0017) draws the zone with shaders on a path
 * that turns off its second directional light (1017d12d). The scene renderer
 * draws the zone itself, so while it is on, the game's own draws keep the plain
 * path and both lights. The game's value comes back once it is off.
 */
static void bump_hold(uint32_t mgr)
{
	static int32_t saved = -1;

	if (!mgr)
		return;
	if (g_on) {
		int32_t cur = (int32_t)rd32(mgr + MGR_BUMP_PATH);

		if (saved < 0 || cur != 0)
			saved = cur;
		if (cur != 0)
			wr32(mgr + MGR_BUMP_PATH, 0);
	} else if (saved >= 0) {
		wr32(mgr + MGR_BUMP_PATH, (uint32_t)saved);
		saved = -1;
	}
}
#endif

void scene_frame(void)
{
#ifdef FFXI_WII
	gxchars_frame();
#endif
#ifdef HAVE_CHARS
#ifdef HAVE_SCENE
	if (g_chars_only && gfx_fx_get("scene") < 0.5f) {
		if (g_on) {
			if (g_pending)
				flush();
			rt_log("[recomp] scene: the zone drawn by the game\n");
			g_on = 0;
		}
		g_npicks = 0, g_opaque.n = g_blend.n = g_late.n = 0;
		chars_only_frame();
		return;
	}
#else
	if (g_chars_only) {
		chars_only_frame();
		return;
	}
#endif
#endif
#ifdef HAVE_SCENE
	if (g_pending)
		flush(); /* d3d8 flushes before Present; no draw after walk */
	if (g_veil.ticked != g_frame_no) /* no zone this frame */
		veil_frame(rd32(FFXI_SCENE_MGR), 0);
	g_npicks = 0, g_opaque.n = g_blend.n = g_late.n = 0, g_pending = 0;
	batch_advance();
	CHARS_RESET();
	CHARS_SHADOW_RESET();
	g_slot_list = 0;
	++g_frame_no;
	float s = gfx_fx_get("scene");
	int want = s >= 0.5f ? (s >= 1.5f ? 2 : 1) : 0;
#if defined(FFXI_SCENE_ZONE_DRAW) && defined(FFXI_SCENE_ZONE_DRAW_END) && \
	defined(FFXI_SCENE_CHAR_DRAW) && defined(FFXI_SCENE_CHAR_DRAW_END)
	/*
	 * The game's own zone and character draws (what's left to the game)
	 * leave the batch alone. With -1 the game draws its zone and
	 * characters, and each run of their draws is timed as its own pass, to
	 * compare.
	 */
	if (want || s <= -0.5f)
		d3d8_world_ranges(FFXI_SCENE_ZONE_DRAW,
				  FFXI_SCENE_ZONE_DRAW_END,
				  FFXI_SCENE_CHAR_DRAW,
				  FFXI_SCENE_CHAR_DRAW_END, s <= -0.5f);
	else
		d3d8_world_ranges(0, 0, 0, 0, 0);
#endif
	if (want && g_have && !gfx_world_supported())
		want = 0;
	if (want != g_on)
		rt_log("[recomp] scene: the zone drawn by %s\n",
		       want == 2 ? "the scene renderer, lit per pixel" :
		       want == 1 ? "the scene renderer, lit per vertex" :
				   "the game");
	g_on = want;
	bump_hold(rd32(FFXI_SCENE_MGR));
	if (!g_on && g_veil.shown < 1.0f) { /* the game's own draws: no veil */
		memset(&g_veil, 0, sizeof(g_veil));
		g_veil.shown = 1.0f;
		gfx_fx_set("scene_veil", 1.0f);
	}
#ifdef HAVE_CHARS
	if (g_on)
		chars_frame();
#endif
	++g_count.frames;
	if (g_log && g_count.frames >= 120) {
		rt_log("[recomp] scene: %u frames: %.0f instances taken, %.0f left to the game (kind %u, prim %u, tex %u, vb %u, size %u, cap %u, anim %u), %.0f submeshes (%.0f culled), %.1f batches, %.0f effect draws a frame\n",
		       g_count.frames,
		       (double)(g_count.picks - g_count.left) / g_count.frames,
		       (double)g_count.left / g_count.frames, g_count.left_kind,
		       g_count.left_prim, g_count.left_tex, g_count.left_vb,
		       g_count.left_size, g_count.left_cap, g_count.left_anim,
		       (double)g_count.items / g_count.frames,
		       (double)g_count.culled / g_count.frames,
		       (double)g_count.flushes / g_count.frames,
		       (double)g_count.fx_calls / g_count.frames);
		memset(&g_count, 0, sizeof(g_count));
		if (g_sh.was_on)
			rt_log("[recomp] scene: shadows: light %.1f degrees up, drawn from %.1f, %.2f of them through the turn, %u light steps, %u cascades drawn again (%.0f casters, %.0f submeshes each)\n",
			       asinf(g_sh.up) * 57.2958f,
			       asinf(-g_sh.L[1]) * 57.2958f, g_sh.turn,
			       g_sh.count.steps, g_sh.count.redraws,
			       g_sh.count.redraws ? (double)g_sh.count.casters /
							    g_sh.count.redraws :
						    0.0,
			       g_sh.count.redraws ? (double)g_sh.count.items /
							    g_sh.count.redraws :
						    0.0);
		memset(&g_sh.count, 0, sizeof g_sh.count);
#ifdef HAVE_CHARS
		rt_log("[recomp] scene: characters: %u mesh draws taken, %u left to the game (kind %u, buffers %u [%u/%u/%u], state %u, stream %u, "
		       "vb %u, uv %u, ib %u, palette %u), %u draw items, %u meshes built, %u drawn with their own palette where the "
		       "game's current one was another actor's\n",
		       g_ccount.meshes - g_ccount.left, g_ccount.left,
		       g_ccount.why[0], g_ccount.why[1], g_ccount.buf_why[0],
		       g_ccount.buf_why[1], g_ccount.buf_why[2],
		       g_ccount.why[2], g_ccount.why[3], g_ccount.why[4],
		       g_ccount.why[5], g_ccount.why[6], g_ccount.why[7],
		       g_ccount.items, g_ccount.built, g_ccount.stale);
		memset(&g_ccount, 0, sizeof g_ccount);
#endif
	}
#endif
}
