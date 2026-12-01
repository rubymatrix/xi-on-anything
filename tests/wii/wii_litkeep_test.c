/* SPDX-License-Identifier: MIT */
/*
 * The processor's lit colours kept. The key's completeness fuzzed: random lit
 * scenes the processor lights (a spot light among the lights), each drawn, then
 * every input light_vertex reads changed alone in turn (the world, a light, the
 * material, the lighting states, the vertex format, the vertices' positions,
 * normals and colours) and drawn, then put back and drawn again. With the dry
 * check at every hit (the vertices lit again and compared to the bit) none
 * differs, every change is a miss, and every put-back a hit; the pictures with
 * the colours kept are the pictures without them, byte for byte. Each input
 * group left out of the key (wl_d3d8_litkeep_mutation, a bit each) is found by
 * the dry check. And the name is the named draw's alone: a named draw GX
 * lights, or one the caller gives up, keeps nothing for the processor-lit draw
 * after it. Built and run by tools/build_wii.py xiwl-test
 * (tests/xiwl_tests.json), on the host and under qemu-ppc (--be).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum {
	BASE = 0x10000u,
	ARENA = 0x10000u,
	W = 160,
	H = 120,
	NTRI = 8,
	NV = 3 * NTRI
};
enum {
	VA0 = BASE,
	VA1 = BASE + 0x2000u,
	S0 = 36,
	S1 = 32
}; /* (0x152: position, normal, colour 0, set 0; 0x112: no colour) */
enum { GROUPS = 8, SEEDS = 24 };

static uint8_t *g_arena;
static WlD3d8Device *g_dev;
static uint32_t g_rng = 0x9E3779B9u;

static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}
static float rf(float lo, float hi)
{
	return lo + (hi - lo) * (float)(rnd() & 0xFFFFu) / 65535.0f;
}

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE))
		return NULL;
	return g_arena + (va - BASE);
}

static void put32(uint32_t va, uint32_t v)
{ /* (a guest's little-endian word) */
	uint8_t *p = g_arena + (va - BASE);

	p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16),
	p[3] = (uint8_t)(v >> 24);
}
static void putf(uint32_t va, float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	put32(va, u);
}

static const float k_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};

/* a scene: every input light_vertex reads */
struct St {
	unsigned int
		/*
		 * lights, 0 a spot (the processor's: GX's angle term has no top
		 * clamp)
		 */
		n;
	WlD3d8Light l[4];
	WlD3d8Material mat;
	uint32_t ambient, colorvertex, src[4], normalize, specular, localviewer;
	float world[16], view[16];

	unsigned int
		/*
		 * 0: 0x152 (colour 0 the vertices'), 1: 0x112 (none: the
		 * fetch's white)
		 */
		fmt;
	/*
	 * the vertices' positions, normals and colours (cseed 0: white,
	 * as the fetch's default)
	 */
	uint32_t pseed, nseed, cseed;
};

static void rot(float w[16], float a, float b, float s, float tx, float ty,
		float tz)
{
	const float ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b);
	const float m[16] = { s * ca, s * sa * sb,  -s * sa * cb, 0,
			      0,      s * cb,	    s * sb,	  0,
			      s * sa, -s * ca * sb, s * ca * cb,  0,
			      tx,     ty,	    tz,		  1 };

	memcpy(w, m, sizeof(m));
}

static void light_random(WlD3d8Light *l, unsigned int type)
{
	memset(l, 0, sizeof(*l));
	l->type = type;
	for (unsigned int c = 0; c < 3; c++) {
		l->diffuse[c] = rf(0.1f, 1.2f), l->specular[c] = rf(0.0f, 0.8f),
		l->ambient[c] = rf(0.0f, 0.3f);
	}
	l->diffuse[3] = l->specular[3] = l->ambient[3] = 1.0f;
	l->position[0] = rf(-2.0f, 2.0f), l->position[1] = rf(-2.0f, 2.0f),
	l->position[2] = rf(1.0f, 5.0f);
	l->direction[0] = rf(-0.4f, 0.4f), l->direction[1] = rf(-0.4f, 0.4f),
	l->direction[2] = rf(0.6f, 1.0f);
	l->range = rf(6.0f, 30.0f), l->attenuation0 = rf(0.5f, 1.0f),
	l->attenuation1 = rf(0.0f, 0.2f), l->attenuation2 = rf(0.0f, 0.05f);
	l->theta = rf(0.4f, 1.0f), l->phi = l->theta + rf(0.3f, 1.4f),
	l->falloff = rnd() & 1u ? 1.0f : rf(0.5f, 2.0f);
}

static void material_random(WlD3d8Material *m)
{
	for (unsigned int c = 0; c < 4; c++) {
		m->diffuse[c] = rf(0.2f, 1.0f), m->ambient[c] = rf(0.2f, 0.8f),
		m->specular[c] = rf(0.0f, 1.0f),
		m->emissive[c] = rf(0.0f, 0.2f);
	}
	m->power = rf(2.0f, 30.0f);
}

static void state_random(struct St *s)
{
	memset(s, 0, sizeof(*s));
	s->n = 1u + rnd() % 4u;
	light_random(&s->l[0], 2u);
	for (unsigned int i = 1; i < s->n; i++)
		light_random(&s->l[i], 1u + rnd() % 3u);
	material_random(&s->mat);
	s->ambient = 0xFF000000u | (rnd() & 0x3F3F3Fu);
	s->colorvertex = 1u;
	s->src[0] = 1u, s->src[1] = rnd() % 3u, s->src[2] = rnd() & 1u,
	s->src[3] = 0u; /* (diffuse colour 1: the vertices' colours read) */
	s->normalize = rnd() & 1u, s->specular = rnd() & 1u,
	s->localviewer = rnd() & 1u;
	rot(s->world, rf(-0.6f, 0.6f), rf(-0.4f, 0.4f), rf(0.8f, 1.3f),
	    rf(-0.5f, 0.5f), rf(-0.5f, 0.5f), rf(3.0f, 5.0f));
	rot(s->view, rf(-0.2f, 0.2f), rf(-0.2f, 0.2f), 1.0f, rf(-0.3f, 0.3f),
	    rf(-0.3f, 0.3f), rf(-0.5f, 0.5f));
	s->fmt = 0u;
	s->pseed = 1u + rnd() % 1000u, s->nseed = 1u + rnd() % 1000u,
	s->cseed = 1u + rnd() % 1000u;
}

/* the vertices of both formats from the seeds */
static void vertices(const struct St *s)
{
	uint32_t i, k, h;

	for (i = 0; i < (uint32_t)NV; i++) {
		const uint32_t t = i / 3u, c = i % 3u;
		float p[3] = {
			-1.6f + 0.45f * (float)t + (c == 1 ? 0.5f : 0.0f),
			-0.8f + (c == 2 ? 1.2f : 0.0f) + 0.1f * (float)(t & 1u),
			0.2f * (float)c
		};
		float n[3] = { 0.25f * (float)c - 0.25f,
			       0.3f - 0.08f * (float)t, -0.9f };
		uint32_t col;

		h = s->pseed * 0x9E3779B1u + i * 0x85EBCA6Bu;
		for (k = 0; k < 3u; k++) {
			p[k] += 0.05f * (float)((h >> (8u * k)) & 0xFFu) /
				255.0f;
		}
		h = s->nseed * 0x27D4EB2Fu + i * 0x165667B1u;
		for (k = 0; k < 3u; k++) {
			n[k] += 0.2f * (float)((h >> (8u * k)) & 0xFFu) /
					255.0f -
				0.1f;
		}
		h = s->cseed * 0x61C88647u + i * 0x9E3779B1u;
		col = s->cseed == 0u ? 0xFFFFFFFFu :
				       0xFF000000u | (h & 0x00FFFFFFu);
		putf(VA0 + S0 * i, p[0]), putf(VA0 + S0 * i + 4, p[1]),
			putf(VA0 + S0 * i + 8, p[2]);
		putf(VA0 + S0 * i + 12, n[0]), putf(VA0 + S0 * i + 16, n[1]),
			putf(VA0 + S0 * i + 20, n[2]);
		put32(VA0 + S0 * i + 24, col), putf(VA0 + S0 * i + 28, 0.0f),
			putf(VA0 + S0 * i + 32, 0.0f);
		putf(VA1 + S1 * i, p[0]), putf(VA1 + S1 * i + 4, p[1]),
			putf(VA1 + S1 * i + 8, p[2]);
		putf(VA1 + S1 * i + 12, n[0]), putf(VA1 + S1 * i + 16, n[1]),
			putf(VA1 + S1 * i + 20, n[2]);
		putf(VA1 + S1 * i + 24, 0.0f);
		putf(VA1 + S1 * i + 28, 0.0f);
	}
}

static void apply(const struct St *s)
{
	unsigned int i;

	for (i = 0; i < 4u; i++) {
		if (i < s->n)
			wl_d3d8_set_light(g_dev, i, &s->l[i]);
		wl_d3d8_light_enable(g_dev, i, i < s->n);
	}
	wl_d3d8_set_material(g_dev, &s->mat);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, s->ambient);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, s->colorvertex);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE,
				 s->src[0]);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SPECULARMATERIALSOURCE,
				 s->src[1]);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE,
				 s->src[2]);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_EMISSIVEMATERIALSOURCE,
				 s->src[3]);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_NORMALIZENORMALS,
				 s->normalize);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SPECULARENABLE, s->specular);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LOCALVIEWER, s->localviewer);
	wl_d3d8_set_transform(g_dev, 6, s->world);
	wl_d3d8_set_transform(g_dev, 0, s->view);
	wl_d3d8_set_fvf(g_dev, s->fmt ? 0x112u : 0x152u);
	vertices(s);
}

/*
 * one input group changed (0 the world, 1 a light, 2 the material, 3 the
 * lighting states, 4 the format, 5 the positions, 6 the normals, 7 the
 * colours), so that the processor's colours move
 */
static void change(struct St *s, unsigned int g)
{
	switch (g) {
	case 0:
		s->world[12] += rf(0.05f, 0.3f), s->world[0] *= rf(0.9f, 1.1f);
		break;
	case 1: {
		WlD3d8Light *l = &s->l[rnd() % s->n];

		l->diffuse[0] = rf(0.1f, 1.2f), l->ambient[1] = rf(0.05f, 0.3f),
		l->position[0] += rf(0.1f, 0.5f);
		l->direction[1] += rf(0.05f, 0.2f);
		break;
	}
	case 2:
		s->mat.ambient[0] = rf(0.2f, 0.8f),
		s->mat.emissive[1] = rf(0.05f, 0.2f),
		s->mat.diffuse[2] = rf(0.2f, 1.0f);
		break;
	case 3:
		s->ambient = 0xFF000000u |
			     ((s->ambient + 0x00102030u) & 0x7F7F7Fu);
		s->localviewer ^= rnd() & 1u;
		break;
	/*
	 * (the colours the fetch's white, the format without them: only the
	 * format's registers tell the two apart)
	 */
	case 4:
		s->cseed = 0u;
		s->fmt ^= 1u;
		break;
	case 5:
		s->pseed += 1u + rnd() % 7u;
		break;
	case 6:
		s->nseed += 1u + rnd() % 7u;
		break;
	default:
		s->cseed = s->cseed == 0u ? 1u + rnd() % 1000u :
					    s->cseed + 1u + rnd() % 7u;
		break;
	}
}

static void begin(void)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };

	g_arena = calloc(1, ARENA);
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&cfg, 0, sizeof(cfg));
	cfg.width = W;
	cfg.height = H;
	cfg.mem.ptr = arena_ptr;
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_viewport(g_dev, &vp);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1u);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 1u);
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP,
					2u); /* SELECTARG1 */
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1,
					0u); /* DIFFUSE */
	wl_d3d8_set_transform(g_dev, 1, k_proj);
}

static void end(void)
{
	wl_d3d8_set_litkeep(false, 0, 0);
	wl_d3d8_litkeep_mutation = 0;
	wl_d3d8_destroy(g_dev);
	g_dev = NULL;
	wl_gxsoft_detach();
	wl_gx_shutdown();
	free(g_arena);
	g_arena = NULL;
}

/*
 * (the device's counts are the run's whole: a test reads them since its own
 * mark)
 */
static void stats_since(const WlD3d8LitKeepStats *mark, WlD3d8LitKeepStats *out)
{
	wl_d3d8_litkeep_stats(out);
	out->hits -= mark->hits, out->hit_vertices -= mark->hit_vertices,
		out->made -= mark->made;
	out->made_vertices -= mark->made_vertices,
		out->evicted -= mark->evicted, out->refused -= mark->refused;
	out->dry -= mark->dry;
	out->dry_different -= mark->dry_different;
}

static uint64_t frame_hash(void)
{
	static uint8_t px[W * H * 4];
	uint64_t h = 1469598103934665603ull;

	(void)wl_d3d8_read_frame(g_dev, px, W, H);
	for (size_t i = 0; i < sizeof(px); i++)
		h = (h ^ px[i]) * 1099511628211ull;
	return h;
}

/*
 * a draw of the scene as the zone's old path makes it (named when `named`), its
 * picture's hash
 */
static uint64_t draw(const struct St *s, bool named)
{
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF101010u, 1.0f, 0);
	if (named)
		wl_d3d8_litkeep_next();
	wl_d3d8_draw_vertices_up(g_dev, 4 /* TRIANGLELIST */, NTRI,
				 s->fmt ? VA1 : VA0, s->fmt ? S1 : S0);
	wl_d3d8_present(g_dev);
	return frame_hash();
}

enum { STEPS = SEEDS * (2 + 3 * GROUPS) };

/*
 * the fuzz's sequence: per seed a scene drawn twice, then each group changed
 * (drawn twice) and put back (drawn); with the colours kept (dry_every: the dry
 * check one hit in that many) or not (keep false); each draw's picture hash,
 * the misses where a change was drawn
 */
static void sequence(bool keep, uint32_t dry_every, uint64_t *hashes,
		     unsigned int *change_misses, unsigned int *changes,
		     unsigned int *putback_hits, WlD3d8LitKeepStats *st)
{
	unsigned int k = 0, seed, g;
	WlD3d8LitKeepStats mark;

	g_rng = 0x2545F491u;
	begin();
	wl_d3d8_set_litkeep(keep, 512u << 10, dry_every);
	wl_d3d8_litkeep_stats(&mark);
	*change_misses = *changes = *putback_hits = 0;
	for (seed = 0; seed < (unsigned int)SEEDS; seed++) {
		struct St s, c;
		WlD3d8LitKeepStats a, b;

		state_random(&s);
		apply(&s);
		hashes[k++] = draw(&s, true);
		hashes[k++] = draw(&s, true);
		for (g = 0; g < (unsigned int)GROUPS; g++) {
			c = s;
			change(&c, g);
			apply(&c);
			wl_d3d8_litkeep_stats(&a);
			hashes[k++] = draw(&c, true);
			wl_d3d8_litkeep_stats(&b);
			*changes += 1u;
			*change_misses += b.made == a.made + 1u ? 1u : 0u;
			hashes[k++] = draw(&c, true);
			apply(&s);
			wl_d3d8_litkeep_stats(&a);
			hashes[k++] = draw(&s, true);
			wl_d3d8_litkeep_stats(&b);
			*putback_hits += b.made == a.made ? 1u : 0u;
		}
	}
	stats_since(&mark, st);
	end();
}

TEST litkeep_off_by_default(void)
{
	WlD3d8LitKeepStats a, b;
	struct St s;

	g_rng = 7u;
	begin();
	wl_d3d8_set_litkeep(false, 0u, 0u);
	state_random(&s);
	apply(&s);
	wl_d3d8_litkeep_stats(&a);
	(void)draw(&s, true); /* (named, the switch off: nothing kept) */
	(void)draw(&s, true);
	wl_d3d8_litkeep_stats(&b);
	ASSERT(b.made == a.made && b.hits == a.hits && b.bytes == 0u);
	end();
	PASS();
}

/*
 * the key complete: the dry check at every hit none different, every change a
 * miss, every put-back a hit, and the pictures with the colours kept (copied in
 * at the hits) the pictures without, byte for byte
 */
TEST litkeep_fuzz_exact(void)
{
	static uint64_t ref[STEPS], dry[STEPS], kept[STEPS];
	unsigned int m0, c0, p0, m1, c1, p1, m2, c2, p2, i, moved = 0;
	WlD3d8LitKeepStats s0, s1, s2;

	sequence(false, 0u, ref, &m0, &c0, &p0, &s0);
	sequence(true, 1u, dry, &m1, &c1, &p1, &s1);
	sequence(true, 0u, kept, &m2, &c2, &p2, &s2);
	printf("litkeep fuzz: %u scenes, %u changes (%u of them misses), %u put back (%u hits); the dry check %llu lit again, %llu different; kept: hits %llu, made %llu\n",
	       (unsigned int)SEEDS, c1, m1, c1, p1, (unsigned long long)s1.dry,
	       (unsigned long long)s1.dry_different,
	       (unsigned long long)s2.hits, (unsigned long long)s2.made);
	ASSERT(s0.made == 0u && s0.hits == 0u);
	ASSERT_EQm("the dry check: a kept colour not the processor's", 0u,
		   (unsigned int)s1.dry_different);
	ASSERT(s1.dry > (uint64_t)SEEDS * GROUPS);
	ASSERT_EQm("every change of an input a miss", c1, m1);
	ASSERT_EQm("every put-back a hit", c1, p1);
	ASSERT(s2.hits > (uint64_t)SEEDS * GROUPS && s2.hits == s1.dry);
	for (i = 0; i < (unsigned int)STEPS; i++) {
		ASSERT_EQm(
			"a picture with the colours kept the picture without them",
			ref[i], kept[i]);
		ASSERT_EQm("a picture with the dry check the picture without",
			   ref[i], dry[i]);
		moved += i && ref[i] != ref[i - 1] ? 1u : 0u;
	}
	ASSERT(moved >
	       (unsigned int)STEPS / 2u); /* (the changes move the pictures) */
	PASS();
}

/*
 * each input group left out of the key found by the dry check: a scene, then
 * that group changed alone; the stale colours found
 */
TEST litkeep_mutations_found(void)
{
	static const char *const names[GROUPS] = {
		"the world-view",      "the lights", "the material",
		"the lighting states", "the format", "the positions",
		"the normals",	       "the colours"
	};
	unsigned int g;

	for (g = 0; g < (unsigned int)GROUPS; g++) {
		WlD3d8LitKeepStats st, mark;
		unsigned int t;

		g_rng = 0x1234567u + g;
		begin();
		wl_d3d8_set_litkeep(true, 512u << 10, 1u);
		wl_d3d8_litkeep_stats(&mark);
		wl_d3d8_litkeep_mutation = 1u << g;
		for (t = 0; t < 16u; t++) {
			struct St s;

			state_random(&s);
			if (g == 4u) {
				/*
				 * (the colours the fetch's white
				 * already: the change is the format's
				 * alone)
				 */
				s.cseed = 0u;
			}
			apply(&s);
			(void)draw(&s, true);
			change(&s, g);
			apply(&s);
			(void)draw(&s, true);
			stats_since(&mark, &st);
			if (st.dry_different != 0u)
				break;
		}
		printf("litkeep mutation, %s left out of the key: %llu of %llu hits different (%u scenes)\n",
		       names[g], (unsigned long long)st.dry_different,
		       (unsigned long long)st.dry, t + 1u);
		ASSERTm(names[g], st.dry_different > 0u);
		end();
	}
	PASS();
}

/*
 * the name the named draw's alone: a named draw that GX lights (its vertices
 * never lit by the processor), or one the caller gives up, keeps nothing for
 * the processor-lit draw after it; the named processor-lit draw keeps its
 * colours
 */
TEST litkeep_named_only(void)
{
	WlD3d8LitKeepStats a, b;
	struct St s, gx;

	g_rng = 99u;
	begin();
	wl_d3d8_set_litkeep(true, 512u << 10, 0u);
	state_random(&s);
	gx = s;
	gx.n = 1u, gx.specular = 0u, gx.colorvertex = 0u,
	gx.mat.emissive[0] = gx.mat.emissive[1] = gx.mat.emissive[2] = 0.0f;
	/*
	 * (a directional light alone, the material's colours, within 1:
	 * GX's lights)
	 */
	light_random(&gx.l[0], 3u);
	gx.l[0].diffuse[0] = gx.l[0].diffuse[1] = gx.l[0].diffuse[2] = 0.4f;
	gx.l[0].ambient[0] = gx.l[0].ambient[1] = gx.l[0].ambient[2] = 0.0f;
	gx.ambient = 0xFF101010u;
	apply(&gx);
	wl_d3d8_litkeep_stats(&a);
	(void)draw(&gx, true);
	wl_d3d8_litkeep_stats(&b);
	/* (GX's: nothing lit by the processor, nothing kept) */
	ASSERT(b.made == a.made && wl_d3d8_ff_last_why(g_dev) == 0u);
	apply(&s);
	(void)draw(&s, false); /* (the processor's, not named) */
	wl_d3d8_litkeep_stats(&a);
	ASSERTm("a draw not named kept nothing after a named draw GX lit",
		a.made == b.made && a.hits == b.hits);
	wl_d3d8_litkeep_next();
	wl_d3d8_litkeep_cancel();
	(void)draw(&s, false);
	wl_d3d8_litkeep_stats(&b);
	ASSERTm("a name given up keeps nothing",
		b.made == a.made && b.hits == a.hits);
	(void)draw(&s, true);
	wl_d3d8_litkeep_stats(&a);
	ASSERTm("the named processor-lit draw keeps its colours",
		a.made == b.made + 1u);
	(void)draw(&s, false);
	wl_d3d8_litkeep_stats(&b);
	ASSERTm("the same draw not named: the processor's, nothing kept nor hit",
		b.made == a.made && b.hits == a.hits);
	(void)draw(&s, true);
	wl_d3d8_litkeep_stats(&a);
	ASSERTm("named again: a hit", a.hits == b.hits + 1u);
	end();
	PASS();
}

SUITE(litkeep_suite)
{
	RUN_TEST(litkeep_off_by_default);
	RUN_TEST(litkeep_fuzz_exact);
	RUN_TEST(litkeep_mutations_found);
	RUN_TEST(litkeep_named_only);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(litkeep_suite);
	GREATEST_MAIN_END();
}
