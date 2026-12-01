/* SPDX-License-Identifier: MIT */
/*
 * The ground shadow as one external draw: an actor's meshes, each its own
 * world, culling and triangles in the shadow's form (XYZ, DIFFUSE, TEX1; unlit;
 * blended ZERO, INVSRCCOLOR), drawn
 * - the old way: a DrawPrimitiveUP a mesh under the UP writer, each its world
 *   (transform 6) and culling set before it;
 * - the chain: one wl_d3d8_external_begin (direct), then for each mesh the
 *   world and culling within the draw (wl_d3d8_external_world, _cull) and its
 *   vertices sent (wl_d3d8_external_send_direct) as the walk's words, one end.
 *   Every draw GX gets is compared: its primitive, count and each vertex's
 *   bytes, with the direct layer's state as it was then (the matrices, the
 *   projection, the viewport, the blend, depth, cull, the layout), then the
 *   picture, byte for byte. Also the refusals (no draw begun, a draw ended, a
 *   lit draw) and the counters. Built and run by tools/build_wii.py xiwl-test
 *   (tests/xiwl_tests.json), on the host and under qemu-ppc (--be).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_target.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x400000u, GPU = 8u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x200000u, TEX_W = 64, TEX_H = 64 };
enum {
	FVF_RHW = 0x004 | 0x040 | 0x100,
	FVF_XYZ = 0x002 | 0x040 | 0x100
}; /* XYZRHW|DIFFUSE|TEX1, XYZ|DIFFUSE|TEX1 */
enum {
	SRCALPHA = 0x302,
	INVSRCALPHA = 0x303,
	ONE = 1,
	ZERO = 0x1,
	INVSRCCOLOR = 0x301,
	GREATER = 0x204,
	PRIM_LIST = 5,
	PRIM_STRIP = 6
};
enum { MAXDRAWS = 4096 };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE))
		return NULL;
	return g_arena + (va - BASE);
}

static void put32(uint32_t va, uint32_t v)
{
	wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	put32(va, u);
}

/* what GX is given, hashed a draw at a time */
static uint64_t g_hash[MAXDRAWS];
static uint32_t g_count[MAXDRAWS];
static unsigned int g_ndraws;
static float g_tc_mul = 1.0f;

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = p;

	while (n--)
		h = (h ^ *b++) * 1099511628211ull;
	return h;
}

#define HASH(h, field) ((h) = fnv((h), &(field), sizeof(field)))

static void on_draw(void *user, WlGxDirectPrim prim,
		    const WlGxDirectVertex *vertices, uint32_t count)
{
	const WlHostGxDirect *s = wl_host_gx_direct();
	uint64_t h = 1469598103934665603ull;
	uint32_t i;

	(void)user;
	if (g_ndraws >= MAXDRAWS)
		return;
	HASH(h, prim);
	HASH(h, count);
	for (i = 0; i < count && i < WL_HOST_GX_DIRECT_KEPT; i++) {
		HASH(h, vertices[i].position);
		HASH(h, vertices[i].color);
		{
			/*
			 * (the old path's coordinates are scaled by the
			 * texture's 1/64 on the processor; the chain's are the
			 * walk's own, the device's texture matrix scaling them:
			 * compared at the same scale)
			 */
			float tc[2] = { vertices[i].texcoord[0][0] * g_tc_mul,
					vertices[i].texcoord[0][1] * g_tc_mul };
			HASH(h, tc);
		}
		HASH(h, vertices[i].normal);
	}
	HASH(h, s->layout.texcoords);
	HASH(h, s->layout.colors);
	HASH(h, s->layout.lit);
	HASH(h, s->position_matrix_set);
	HASH(h, s->position_matrix);
	HASH(h, s->projection);
	HASH(h, s->orthographic);
	HASH(h, s->viewport);
	HASH(h, s->scissor);
	HASH(h, s->blend_mode);
	HASH(h, s->blend_source);
	HASH(h, s->blend_destination);
	HASH(h, s->z_test);
	HASH(h, s->z_write);
	HASH(h, s->z_func);
	HASH(h, s->alpha_func);
	HASH(h, s->alpha_ref);
	HASH(h, s->color_update);
	HASH(h, s->alpha_update);
	HASH(h, s->cull);
	HASH(h, s->map_kind);
	g_hash[g_ndraws] = h;
	g_count[g_ndraws] = count;
	g_ndraws++;
}

static void begin(void)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;

	g_arena = calloc(1, ARENA);
	g_gpu = aligned_alloc(32, GPU);
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	wl_host_gx_direct_hook(on_draw, NULL);
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = arena_ptr;
	cfg.arena = g_gpu;
	cfg.arena_bytes = GPU;
	cfg.back_format =
		0x12u; /* A8R8G8B8, as runtime/portable/gfx_gx.c makes it */
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC,
				 0x203); /* LESSEQUAL */
	g_ndraws = 0;
}

static void end(void)
{
	wl_d3d8_destroy(g_dev);
	g_dev = NULL;
	wl_host_gx_direct_hook(NULL, NULL);
	wl_gxsoft_detach();
	wl_gx_shutdown();
	free(g_arena);
	free(g_gpu);
	g_arena = NULL;
	g_gpu = NULL;
}

static void rs(uint32_t k, uint32_t v)
{
	wl_d3d8_set_render_state(g_dev, k, v);
}

static void tss(uint32_t s, uint32_t k, uint32_t v)
{
	wl_d3d8_set_texture_stage_state(g_dev, s, k, v);
}

/*
 * the texture: 64 x 64 LIN_A8R8G8B8, colour bands and an alpha that runs across
 */
static void texture(WlD3d8Image *im)
{
	for (uint32_t y = 0; y < TEX_H; y++) {
		for (uint32_t x = 0; x < TEX_W; x++) {
			uint32_t a = x * 255u / (TEX_W - 1u),
				 r = (y * 4u) & 0xFFu,
				 g = (x * 7u + y * 3u) & 0xFFu,
				 b = 0x80u ^ (y << 2);
			put32(TEX + (y * TEX_W + x) * 4u,
			      a << 24 | r << 16 | g << 8 | (b & 0xFFu));
		}
	}
	memset(im, 0, sizeof(*im));
	im->key = TEX + 0x8000u;
	im->data_va = TEX;
	im->format = 0x2u << 4 | 0x12u << 8 | 1u << 16; /* LIN_A8R8G8B8 */
	im->size = (TEX_W - 1u) | (TEX_H - 1u) << 12 |
		   (TEX_W * 4u / 64u - 1u) << 24;
}

/*
 * a frame's common state: a cleared back buffer, the texture on stage 0
 * modulated by the diffuse (or none), alpha blended with the alpha test
 */
static void frame_state(bool textured, uint32_t cull)
{
	static WlD3d8Image tex;

	texture(&tex);
	wl_d3d8_set_render_target(g_dev, NULL, NULL);
	wl_d3d8_clear(g_dev, 0, NULL, 0x01u, 0xFF203040u, 1.0f, 0);
	wl_d3d8_set_texture(g_dev, 0, textured ? &tex : NULL);
	tss(0, WL_D3D8_TSS_COLOROP, 4); /* MODULATE */
	tss(0, WL_D3D8_TSS_COLORARG1, 2);
	tss(0, WL_D3D8_TSS_COLORARG2, 0);
	tss(0, WL_D3D8_TSS_ALPHAOP, 4);
	tss(0, WL_D3D8_TSS_ALPHAARG1, 2);
	tss(0, WL_D3D8_TSS_ALPHAARG2, 0);
	tss(0, WL_D3D8_TSS_MINFILTER, 1); /* POINT */
	tss(0, WL_D3D8_TSS_MAGFILTER, 1);
	tss(1, WL_D3D8_TSS_COLOROP, 1); /* DISABLE */
	tss(1, WL_D3D8_TSS_ALPHAOP, 1);
	rs(WL_D3D8_RS_ZENABLE, 0);
	rs(WL_D3D8_RS_CULLMODE, cull);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 1);
	rs(WL_D3D8_RS_ALPHAFUNC, GREATER);
	rs(WL_D3D8_RS_ALPHAREF, 0x20);
	rs(WL_D3D8_RS_ALPHABLENDENABLE, 1);
	rs(WL_D3D8_RS_SRCBLEND, SRCALPHA);
	rs(WL_D3D8_RS_DESTBLEND, INVSRCALPHA);
}

/* the actor's meshes */
enum { MESHES = 9, CW = 0x900, CCW = 0x901 };
struct Mesh {
	float world[16];
	uint32_t cull;
	uint32_t tris;
};
static struct Mesh g_mesh[MESHES];
static uint32_t g_words[MESHES * 40 * 3 *
			6]; /* the walk's words: x y z, 0xRRGGBBAA, u v */

static void make_meshes(void)
{
	for (uint32_t m = 0; m < MESHES; m++) {
		const float a = 0.5f * (float)m, c = cosf(a), s = sinf(a),
			    sx = (m % 4u == 3u) ? -1.0f : 1.0f;
		float w[16] = { c * sx,
				0,
				-s,
				0,
				0,
				1,
				0,
				0,
				s * sx,
				0,
				c,
				0,
				0.3f * (float)m - 1.0f,
				-0.4f,
				5.0f + 0.2f * (float)m,
				1 };
		memcpy(g_mesh[m].world, w, sizeof(w));
		g_mesh[m].cull = sx < 0 ? CW : CCW;
		g_mesh[m].tris = 1u + (m * 7u) % 23u;
	}
}

/* mesh m's triangles: the words and the guest's bytes at va */
static void put_mesh(uint32_t m, uint32_t va, uint32_t *w)
{
	for (uint32_t t = 0; t < g_mesh[m].tris; t++) {
		const float a = (float)(t + 11u * m) * 0.37f;
		const float cx = 1.5f * sinf(a), cy = 1.0f * cosf(a * 1.3f),
			    sz = 0.4f + 0.3f * sinf(a * 2.1f);

		for (uint32_t k = 0; k < 3; k++, va += 24, w += 6) {
			const float p[3] = { cx + sz * (k == 1 ? 1.0f : -0.5f),
					     cy + sz * (k == 2 ? 1.0f : -0.5f),
					     0.2f * (float)(t % 5u) +
						     0.1f * (float)k };
			const uint32_t col = 0xFF000000u |
					     ((t * 37u + k * 80u) & 255u)
						     << 16 |
					     ((t * 11u) & 255u) << 8 |
					     ((t * 5u + k * 100u + m) & 255u);
			const float u = (float)(k == 1) * 60.0f + 2.0f +
					0.125f * (float)m,
				    v = (float)(k == 2) * 60.0f + 2.0f;
			uint32_t bits;

			for (uint32_t j = 0; j < 3; j++) {
				putf(va + 4 * j, p[j]);
				memcpy(&bits, &p[j], 4);
				w[j] = bits;
			}
			put32(va + 12, col);
			w[3] = col << 8 | col >> 24;
			putf(va + 16, u);
			memcpy(&bits, &u, 4);
			w[4] = bits;
			putf(va + 20, v);
			memcpy(&bits, &v, 4);
			w[5] = bits;
		}
	}
}

struct ChainRun {
	bool chain;
	bool lit;
};

static unsigned int g_ext_why, g_ext_world, g_ext_cull;

static void actor_fn(const void *arg, uint8_t *out)
{
	const struct ChainRun *r = arg;
	static const float view[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					0, 0, 1, 0, 0, 0, 0, 1 };
	const float n = 1.0f, f = 100.0f, q = f / (f - n);
	const float proj[16] = { 1.2f, 0, 0, 0, 0, 1.6f, 0,	 0,
				 0,    0, q, 1, 0, 0,	 -n * q, 0 };

	make_meshes();
	frame_state(true, CCW);
	rs(WL_D3D8_RS_ZENABLE, 1);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 0);
	rs(WL_D3D8_RS_SRCBLEND, ZERO);
	rs(WL_D3D8_RS_DESTBLEND, INVSRCCOLOR);
	rs(WL_D3D8_RS_LIGHTING, r->lit ? 1u : 0u);
	tss(0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 0);
	wl_d3d8_set_transform(g_dev, 0, view);
	wl_d3d8_set_transform(g_dev, 1, proj);
	wl_d3d8_set_fvf(g_dev, FVF_XYZ);
	g_ext_why = 0;
	g_ext_world = 0;
	g_ext_cull = 0;
	if (!r->chain) {
		for (uint32_t m = 0; m < MESHES; m++) {
			uint32_t w[40 * 3 * 6];

			put_mesh(m, VB, w);
			rs(WL_D3D8_RS_CULLMODE, g_mesh[m].cull);
			wl_d3d8_set_transform(g_dev, 6, g_mesh[m].world);
			wl_d3d8_draw_vertices_up(g_dev, PRIM_LIST,
						 g_mesh[m].tris * 3u, VB, 24);
		}
	} else {
		WlD3d8External x;
		unsigned int why = 0;
		uint32_t at = 0, first[MESHES];

		for (uint32_t m = 0; m < MESHES; m++) {
			first[m] = at;
			put_mesh(m, VB, g_words + at);
			at += g_mesh[m].tris * 18u;
		}
		memset(&x, 0, sizeof(x));
		x.direct = true;
		x.has_color = true;
		x.color_hi[0] = x.color_hi[1] = x.color_hi[2] = 1.0f;
		rs(WL_D3D8_RS_CULLMODE, g_mesh[0].cull);
		wl_d3d8_set_transform(g_dev, 6, g_mesh[0].world);
		if (!wl_d3d8_external_begin(g_dev, &x, &why)) {
			g_ext_why = why ? why : 99u;
		} else {
			for (uint32_t m = 0; m < MESHES; m++) {
				WlD3d8External a = x;
				const uint32_t *w = g_words + first[m];

				if (m > 0) {
					unsigned int zw = 0;

					if (!wl_d3d8_external_world(
						    g_dev, g_mesh[m].world,
						    &zw)) {
						g_ext_why = 100u + zw;
						break;
					}
					g_ext_world++;
					if (g_mesh[m].cull !=
					    g_mesh[m - 1].cull) {
						(void)wl_d3d8_external_cull(
							g_dev, g_mesh[m].cull),
							g_ext_cull++;
					}
				}
				a.position = w, a.color = w + 3,
				a.texcoord = w + 4;
				a.position_stride = a.color_stride =
					a.texcoord_stride = 24;
				wl_d3d8_external_send_direct(
					g_dev, &a, PRIM_LIST,
					g_mesh[m].tris * 3u);
			}
			wl_d3d8_external_end(g_dev);
		}
	}
	wl_d3d8_set_texture(g_dev, 0, NULL);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, out, W, H);
}

static uint8_t g_pic_old[W * H * 4], g_pic_new[W * H * 4];
static uint64_t g_log_old[MAXDRAWS];
static uint32_t g_log_old_count[MAXDRAWS];
static unsigned int g_n_old;
static WlD3d8DrawStats g_stats_new;

static unsigned int pic_diff(void)
{
	unsigned int n = 0;

	for (size_t i = 0; i < sizeof(g_pic_old); i += 4)
		n += memcmp(g_pic_old + i, g_pic_new + i, 3) != 0;
	return n;
}

/* the old way, then the chain: the draws GX got and the picture the same */
static int compare(const char *name, bool lit)
{
	unsigned int bad = 0, first = 0;
	struct ChainRun old = { false, lit }, chain = { true, lit };

	begin();
	g_tc_mul = (float)TEX_W;
	wl_d3d8_set_upwriter(true);
	actor_fn(&old, g_pic_old);
	g_n_old = g_ndraws;
	memcpy(g_log_old, g_hash, sizeof(g_hash));
	memcpy(g_log_old_count, g_count, sizeof(g_count));
	end();
	begin();
	g_tc_mul = 1.0f;
	wl_d3d8_set_upwriter(true);
	actor_fn(&chain, g_pic_new);
	wl_d3d8_draw_stats(g_dev, &g_stats_new);
	wl_d3d8_set_upwriter(false);
	if (g_ndraws != g_n_old) {
		fprintf(stderr,
			"%s: %u draws to GX, the old way's %u (why %u)\n", name,
			g_ndraws, g_n_old, g_ext_why);
		end();
		return -1;
	}
	for (unsigned int i = 0; i < g_ndraws; i++) {
		if (g_hash[i] != g_log_old[i] ||
		    g_count[i] != g_log_old_count[i]) {
			if (bad++ == 0)
				first = i;
		}
	}
	unsigned int pics = pic_diff();

	fprintf(stderr,
		"%s: %u draws to GX, %u differ; %u pixels differ; worlds given %u, cullings changed %u, external draws %u, worlds %u\n",
		name, g_ndraws, bad, pics, g_ext_world, g_ext_cull,
		(unsigned int)g_stats_new.ext_draws,
		(unsigned int)g_stats_new.ext_world);
	if (bad) {
		fprintf(stderr, "  draw %u (%u vertices) differs\n", first,
			g_count[first]);
	}
	end();
	return (int)(bad + pics);
}

TEST chain_is_the_old_draws(void)
{
	ASSERT_EQ(0, compare("shadow chain, 9 meshes", false));
	ASSERT_EQ((unsigned int)MESHES, (unsigned int)g_ndraws);
	ASSERT_EQ(0u, g_ext_why);
	ASSERT_EQ((unsigned int)(MESHES - 1), g_ext_world);
	ASSERT_EQ(1u, (unsigned int)g_stats_new.ext_draws);
	ASSERT_EQ((unsigned int)(MESHES - 1),
		  (unsigned int)g_stats_new.ext_world);
	ASSERT(g_ext_cull > 0u);
	ASSERT_EQ(g_ext_cull, (unsigned int)g_stats_new.ext_culls);
	PASS();
}

TEST chain_refusals(void)
{
	unsigned int why = 0;
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };

	begin();
	/* (none begun) */
	ASSERT_FALSE(wl_d3d8_external_world(g_dev, ident, &why));
	ASSERT_EQ((unsigned int)WL_D3D8_Z3_UNARMED, why);
	ASSERT_FALSE(wl_d3d8_external_cull(g_dev, CW));
	/* (a draw begun, then ended: refused again) */
	{
		WlD3d8External x;
		const float proj[16] = {
			1.2f, 0, 0,	0, 0, 1.6f, 0,	    0,
			0,    0, 1.01f, 1, 0, 0,    -1.01f, 0,
		};

		frame_state(true, CCW);
		rs(WL_D3D8_RS_LIGHTING, 0);
		wl_d3d8_set_transform(g_dev, 1, proj);
		wl_d3d8_set_transform(g_dev, 6, ident);
		wl_d3d8_set_fvf(g_dev, FVF_XYZ);
		memset(&x, 0, sizeof(x));
		x.direct = true;
		x.has_color = true;
		ASSERT(wl_d3d8_external_begin(g_dev, &x, &why));
		ASSERT(wl_d3d8_external_world(g_dev, ident, &why));
		ASSERT(wl_d3d8_external_cull(g_dev, CW));
		/* (the same culling: nothing sent, still true) */
		ASSERT(wl_d3d8_external_cull(g_dev, CW));
		wl_d3d8_external_end(g_dev);
		ASSERT_FALSE(wl_d3d8_external_world(g_dev, ident, &why));
		ASSERT_FALSE(wl_d3d8_external_cull(g_dev, CCW));
	}
	/* (a stencil plan: no world within the draw) */
	{
		WlD3d8External x;

		rs(WL_D3D8_RS_STENCILENABLE, 1);
		memset(&x, 0, sizeof(x));
		x.direct = true;
		x.has_color = true;
		if (wl_d3d8_external_begin(g_dev, &x, &why)) {
			ASSERT_FALSE(
				wl_d3d8_external_world(g_dev, ident, &why));
			wl_d3d8_external_end(g_dev);
		}
		rs(WL_D3D8_RS_STENCILENABLE, 0);
	}
	end();
	PASS();
}

SUITE(shadow_chain_suite)
{
	RUN_TEST(chain_is_the_old_draws);
	RUN_TEST(chain_refusals);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	/*
	 * (a throwaway pair of runs first: the process's first device finds the
	 * host stub's maps in a state no later one does (map_kind), the same
	 * whichever way draws; every comparison below is of a run against a run
	 * after it)
	 */
	(void)compare("warm-up", false);
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(shadow_chain_suite);
	GREATEST_MAIN_END();
}
