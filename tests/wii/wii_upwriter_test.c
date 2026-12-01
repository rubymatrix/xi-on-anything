/* SPDX-License-Identifier: MIT */
/*
 * The UP writer: a DrawPrimitiveUP of triangles in the interface's form
 * (XYZRHW, DIFFUSE, TEX1) or the ground shadow's (XYZ, DIFFUSE, TEX1, no
 * lighting) written as GX's words straight from the caller's bytes, against the
 * old path (fetch into floats, the processor's vertices, a sequence of
 * references), on the device with wl/gxsoft drawing. Every draw GX gets is
 * compared: its primitive, count and each vertex's bytes, with the direct
 * layer's state as it was then (the layout, the matrices, the projection, the
 * viewport and scissor, the blend, depth, alpha test, cull, the lights, the
 * generators and the maps); then the picture, byte for byte; and the counters
 * say which draws the writer took, which it refused (and why) and which it set
 * up and gave back (the late path, forced here by a test switch). The mapped
 * form (wl_d3d8_draw_vertices_up_mapped, runtime/portable/gfx_gx.c's copy's
 * arithmetic) is compared against the caller's own copy. Built and run by
 * tools/build_wii.py xiwl-test (tests/xiwl_tests.json), on the host and under
 * qemu-ppc (--be).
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

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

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
		HASH(h, vertices[i].texcoord);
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

/* the interface's quads */
struct Quad {
	float x0, y0, x1, y1, z;
	uint32_t argb;
	float u0, v0, u1, v1;
};

static const struct Quad g_quads[] = {
	{ 40, 40, 200, 160, 0.0f, 0xC0FFFFFFu, 0, 0, 64, 64 },
	{ 120, 80, 280, 200, 0.5f, 0xA0FF8040u, 0, 0, 64, 64 },
	{ 200, 120, 360, 240, 1.0f, 0xFF40C0FFu, 8, 8, 56, 56 },
	{ 280, 40, 440, 160, 0.25f, 0x80FFFFFFu, 64, 0, 0, 64 },
	{ 360, 80, 600, 260, 0.0f, 0xE0FFE020u, 0, 32, 64, 33 },
	{ 150, 150, 50, 300, 0.0f, 0xFFFFFFFFu, 0, 0, 64, 64 }, /* mirrored */
	{ 100, 260, 300, 420, 0.0f, 0x60FF0000u, 0, 0, 64, 64 },
	{ 10, 400, 40, 430, 0.0f, 0xFFFFFFFFu, 0, 0, 1, 1 },
	{ 600, 10, 630, 40, 0.0f, 0xFFFFFFFFu, 63, 63, 64, 64 },
	{ 250.37f, 300.61f, 399.9f, 441.13f, 0.0f, 0x93C07F11u, 3.25f, 5.5f,
	  60.75f, 58.125f }, /* off the pixel grid */
};
enum { NQUADS = ARRAY_SIZE(g_quads) };

/*
 * quad q's four vertices (a strip) at va, `stride` bytes apart (the bytes past
 * 28 filled with 0xA5)
 */
static void put_quad(uint32_t va, const struct Quad *q, uint32_t stride,
		     float rhw)
{
	const float x[4] = { q->x0, q->x1, q->x0, q->x1 },
		    y[4] = { q->y0, q->y0, q->y1, q->y1 };
	const float u[4] = { q->u0, q->u1, q->u0, q->u1 },
		    v[4] = { q->v0, q->v0, q->v1, q->v1 };
	for (uint32_t i = 0; i < 4; i++, va += stride) {
		putf(va, x[i]);
		putf(va + 4, y[i]);
		putf(va + 8, q->z);
		putf(va + 12, rhw);
		put32(va + 16, q->argb);
		putf(va + 20, u[i]);
		putf(va + 24, v[i]);
		for (uint32_t k = 28; k < stride; k++)
			g_arena[va + k - BASE] = 0xA5;
	}
}

/*
 * the caller's own copy (runtime/portable/gfx_gx.c's): the map's arithmetic
 * into the bytes
 */
static void copy_mapped(uint32_t va, uint32_t n, uint32_t stride,
			const WlD3d8UpMap *m)
{
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *p = g_arena + (va - BASE) + (size_t)i * stride;
		float x, y, z, v;
		uint32_t t = wl_rd_le32(p);

		memcpy(&x, &t, 4);
		t = wl_rd_le32(p + 4);
		memcpy(&y, &t, 4);
		t = wl_rd_le32(p + 8);
		memcpy(&z, &t, 4);
		t = wl_rd_le32(p + 24);
		memcpy(&v, &t, 4);
		x = m->ox + (x - m->ux) * m->sx;
		y = m->oy + (y - m->uy) * m->sy;
		if (z >= 1.0f)
			z = 0.9999f;
		z = z * 16777215.0f;
		if (m->half >= 0)
			v = v * 2.0f - (float)m->half;
		memcpy(&t, &x, 4);
		wl_wr_le32(p, t);
		memcpy(&t, &y, 4);
		wl_wr_le32(p + 4, t);
		memcpy(&t, &z, 4);
		wl_wr_le32(p + 8, t);
		memcpy(&t, &v, 4);
		wl_wr_le32(p + 24, t);
	}
}

struct UiRun {
	/*
	 * the draws through the mapped call, else the caller's copy and the
	 * plain one (a draw each quad)
	 */
	bool mapped;
	bool strip; /* the quads one strip with joins */
	/*
	 * (the strip: the quads this many times over, past one chunk of 768
	 * vertices)
	 */
	uint32_t reps;
	uint32_t stride;
	WlD3d8UpMap map;
	float rhw;
	bool differ_rhw; /* each quad's w different (not a flat draw) */
	bool tex;
	uint32_t cull;
};

/* the interface quads of one frame as struct UiRun says */
static void ui_frame(const struct UiRun *r, uint8_t *out)
{
	frame_state(r->tex, r->cull);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int i = 0; i < NQUADS; i++) {
		if (i == 6) {
			rs(WL_D3D8_RS_DESTBLEND, ONE); /* the rest added */
			rs(WL_D3D8_RS_ALPHATESTENABLE, 0);
		}
		put_quad(VB, &g_quads[i], r->stride,
			 r->differ_rhw ? 1.0f + 0.25f * (float)(i % 3) :
					 r->rhw);
		if (r->mapped) {
			wl_d3d8_draw_vertices_up_mapped(g_dev, PRIM_STRIP, 4,
							VB, r->stride, &r->map);
		} else {
			copy_mapped(VB, 4, r->stride, &r->map);
			wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, 4, VB,
						 r->stride);
		}
	}
	if (r->strip) {
		/*
		 * (one draw of all the quads' vertices: the strip with joins as
		 * the UI batch makes it)
		 */
		uint32_t va = VB, n = 0;

		for (uint32_t k = 0;
		     k < (r->reps ? r->reps : 1u) * (uint32_t)NQUADS; k++) {
			const int i = (int)(k % (uint32_t)NQUADS);

			if (k > 0) {
				memcpy(g_arena + (va - BASE),
				       g_arena + (va - BASE) - r->stride,
				       r->stride);
				va += r->stride;
				put_quad(va, &g_quads[i], r->stride, r->rhw);
				va += r->stride;
				n += 2;
			}
			put_quad(va, &g_quads[i], r->stride, r->rhw);
			va += 4u * r->stride;
			n += 4;
		}
		if (r->mapped) {
			wl_d3d8_draw_vertices_up_mapped(g_dev, PRIM_STRIP, n,
							VB, r->stride, &r->map);
		} else {
			copy_mapped(VB, n, r->stride, &r->map);
			wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, n, VB,
						 r->stride);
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

static unsigned int pic_diff(void)
{
	unsigned int n = 0;

	for (size_t i = 0; i < sizeof(g_pic_old); i += 4)
		n += memcmp(g_pic_old + i, g_pic_new + i, 3) != 0;
	return n;
}

/*
 * the same frame with the lever off then on: the draws GX got and the picture
 * the same; the counters of the second
 */
typedef void (*FrameFn)(const void *, uint8_t *);

static WlD3d8DrawStats g_stats_new;

static int compare(FrameFn fn, const void *arg, const char *name, bool late)
{
	unsigned int bad = 0, first = 0;

	begin();
	wl_d3d8_set_upwriter(false);
	fn(arg, g_pic_old);
	g_n_old = g_ndraws;
	memcpy(g_log_old, g_hash, sizeof(g_hash));
	memcpy(g_log_old_count, g_count, sizeof(g_count));
	end();
	begin();
	wl_d3d8_set_upwriter(true);
	wl_d3d8_set_upwriter_late_for_tests(late);
	fn(arg, g_pic_new);
	wl_d3d8_draw_stats(g_dev, &g_stats_new);
	wl_d3d8_set_upwriter_late_for_tests(false);
	wl_d3d8_set_upwriter(false);
	if (g_ndraws != g_n_old) {
		fprintf(stderr, "%s: %u draws to GX, the old path's %u\n", name,
			g_ndraws, g_n_old);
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
		"%s: %u draws to GX, %u differ%s; %u pixels differ; writer %u draws (%u vertices, %u pre-transformed), late %u, refused %u/%u/%u/%u/%u\n",
		name, g_ndraws, bad, bad ? " (first shown below)" : "", pics,
		(unsigned int)g_stats_new.upw_draws,
		(unsigned int)g_stats_new.upw_vertices,
		(unsigned int)g_stats_new.upw_rhw,
		(unsigned int)g_stats_new.upw_late,
		(unsigned int)g_stats_new.upw_refused[1],
		(unsigned int)g_stats_new.upw_refused[2],
		(unsigned int)g_stats_new.upw_refused[3],
		(unsigned int)g_stats_new.upw_refused[4],
		(unsigned int)g_stats_new.upw_refused[5]);
	if (bad) {
		fprintf(stderr, "  draw %u (%u vertices) differs\n", first,
			g_count[first]);
	}
	end();
	return (int)(bad + pics);
}

static void ui_fn(const void *arg, uint8_t *out)
{
	ui_frame(arg, out);
}

static struct UiRun ui_run(bool mapped, bool strip, bool tex, uint32_t cull)
{
	struct UiRun r;

	memset(&r, 0, sizeof(r));
	r.mapped = mapped;
	r.strip = strip;
	r.tex = tex;
	r.cull = cull;
	r.stride = 28;
	r.rhw = 1.0f;
	/*
	 * (the identity map: the caller's copy unchanged but for z, now in the
	 * depth buffer's scale)
	 */
	r.map = (WlD3d8UpMap){ 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, -1 };
	return r;
}

TEST ui_quads_the_same_in_every_cull(void)
{
	for (uint32_t cull = 1; cull <= 3; cull++) {
		struct UiRun r = ui_run(false, false, true, cull);

		ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, plain", false));
		ASSERT_EQ((unsigned int)NQUADS,
			  (unsigned int)g_stats_new.upw_draws);
		ASSERT_EQ((unsigned int)NQUADS,
			  (unsigned int)g_stats_new.upw_rhw);
	}
	PASS();
}

TEST ui_quads_untextured(void)
{
	struct UiRun r = ui_run(false, false, false, 1);

	ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, no texture", false));
	ASSERT_EQ((unsigned int)NQUADS, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

TEST ui_as_one_strip(void)
{
	struct UiRun r = ui_run(false, true, true, 1);

	ASSERT_EQ(0, compare(ui_fn, &r, "ui strip with joins", false));
	ASSERT_EQ((unsigned int)NQUADS + 1u,
		  (unsigned int)g_stats_new.upw_draws);
	PASS();
}

TEST ui_strip_past_a_chunk(void)
{
	/*
	 * (one strip of more than 768 vertices: the chunks overlap by the
	 * strip's two)
	 */
	struct UiRun r = ui_run(false, true, true, 1);

	r.reps = 40;
	ASSERT_EQ(0, compare(ui_fn, &r, "ui strip over several chunks", false));
	ASSERT_EQ((unsigned int)NQUADS + 1u,
		  (unsigned int)g_stats_new.upw_draws);
	ASSERT(g_stats_new.upw_vertices > 4u * NQUADS + 768u);
	PASS();
}

TEST ui_a_vertex_stride_past_28(void)
{
	struct UiRun r = ui_run(false, false, true, 1);

	r.stride = 36;
	ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, stride 36", false));
	ASSERT_EQ((unsigned int)NQUADS, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

TEST ui_mapped_against_the_callers_copy(void)
{
	static uint8_t ref[W * H * 4];

	/*
	 * the viewport moved and scaled (a 640x480 interface into another
	 * size), z at and past 1, no tall texture, then each half
	 */
	for (int half = -1; half <= 1; half++) {
		struct UiRun r = ui_run(true, false, true, 1);

		r.map = (WlD3d8UpMap){ 12.5f,	7.0f, 3.0f, 1.0f,
				       0.8125f, 1.3f, half };
		struct UiRun plain = r;

		plain.mapped = false;
		/*
		 * the caller's copy and the plain call, the writer off: the
		 * picture the mapped call must give with it on or off
		 */
		begin();
		wl_d3d8_set_upwriter(false);
		ui_frame(&plain, ref);
		end();
		ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, mapped", false));
		/*
		 * (mapped, writer off: the same as the caller's
		 * copy)
		 */
		ASSERT_EQ(0, memcmp(ref, g_pic_old, sizeof(ref)));
		ASSERT_EQ(0, memcmp(ref, g_pic_new,
				    sizeof(ref))); /* (mapped, writer on) */
		ASSERT_EQ((unsigned int)NQUADS,
			  (unsigned int)g_stats_new.upw_draws);
	}
	PASS();
}

TEST ui_flat_rhw_refused_only_where_it_differs(void)
{
	struct UiRun r = ui_run(false, false, true, 1);

	r.rhw = 0.5f; /* every w 2: flat */
	ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, rhw 0.5", false));
	ASSERT_EQ((unsigned int)NQUADS, (unsigned int)g_stats_new.upw_draws);
	r.differ_rhw =
		true; /* a quad's four vertices share it: each draw flat */
	ASSERT_EQ(0, compare(ui_fn, &r, "ui quads, rhw by quad", false));
	ASSERT_EQ((unsigned int)NQUADS, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

/*
 * a quad whose four vertices have different w: the processor's perspective fit,
 * not the writer's
 */
static void ui_notflat_fn(const void *arg, uint8_t *out)
{
	(void)arg;
	frame_state(true, 1);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int i = 0; i < 3; i++) {
		put_quad(VB, &g_quads[i], 28, 1.0f);
		putf(VB + 28 + 12, 0.5f);
		putf(VB + 56 + 12, 0.8f);
		wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, 4, VB, 28);
	}
	wl_d3d8_set_texture(g_dev, 0, NULL);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, out, W, H);
}

TEST ui_w_that_differs_goes_the_old_way(void)
{
	ASSERT_EQ(0,
		  compare(ui_notflat_fn, NULL, "ui quads, w differs", false));
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(3u, (unsigned int)g_stats_new.upw_refused[WL_D3D8_UPW_FLAT]);
	PASS();
}

TEST ui_late_path(void)
{
	struct UiRun r = ui_run(true, false, true, 1);

	r.map = (WlD3d8UpMap){ 12.5f, 7.0f, 3.0f, 1.0f, 0.8125f, 1.3f, 1 };
	ASSERT_EQ(0,
		  compare(ui_fn, &r, "ui quads, set up then given back", true));
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ((unsigned int)NQUADS, (unsigned int)g_stats_new.upw_late);
	PASS();
}

/*
 * every colour byte: 256 quads, each its own colour in the four channels,
 * untextured and textured
 */
static void colours_fn(const void *arg, uint8_t *out)
{
	const bool tex = arg != NULL;

	frame_state(tex, 1);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 0);
	rs(WL_D3D8_RS_ALPHABLENDENABLE, 1);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (uint32_t k = 0; k < 256; k++) {
		struct Quad q = { (float)(k % 32u) * 20.0f,
				  (float)(k / 32u) * 58.0f,
				  (float)(k % 32u) * 20.0f + 19.0f,
				  (float)(k / 32u) * 58.0f + 57.0f,
				  0.0f,
				  k << 24 | ((k * 7u) & 255u) << 16 |
					  ((255u - k) & 255u) << 8 |
					  ((k * 13u) & 255u),
				  0,
				  0,
				  64,
				  64 };
		put_quad(VB, &q, 28, 1.0f);
		wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, 4, VB, 28);
	}
	wl_d3d8_set_texture(g_dev, 0, NULL);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, out, W, H);
}

TEST every_colour_byte(void)
{
	ASSERT_EQ(0,
		  compare(colours_fn, NULL, "256 colours, untextured", false));
	ASSERT_EQ(256u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(0, compare(colours_fn, &g_quads, "256 colours, textured",
			     false));
	ASSERT_EQ(256u, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

/*
 * the ground shadow's form: triangles in world space, XYZ + DIFFUSE + TEX1,
 * transformed by GX
 */
struct ShadowRun {
	uint32_t tris;
	uint32_t lighting;
	uint32_t vs_stride;
	bool xform; /* a texture transform on stage 0 */
};

static void shadow_fn(const void *arg, uint8_t *out)
{
	const struct ShadowRun *r = arg;
	static const float view[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					0, 0, 1, 0, 0, 0, 0, 1 };
	/* a perspective projection (D3D's, row vectors: z in 0..1, w = z) */
	const float n = 1.0f, f = 100.0f, q = f / (f - n);
	const float proj[16] = { 1.2f, 0, 0, 0, 0, 1.6f, 0,	 0,
				 0,    0, q, 1, 0, 0,	 -n * q, 0 };
	float world[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t va = VB;

	frame_state(true, 3);
	rs(WL_D3D8_RS_ZENABLE, 1);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 0);
	rs(WL_D3D8_RS_SRCBLEND, ZERO);
	rs(WL_D3D8_RS_DESTBLEND, INVSRCCOLOR);
	rs(WL_D3D8_RS_LIGHTING, r->lighting);
	wl_d3d8_set_transform(g_dev, 0, view);
	wl_d3d8_set_transform(g_dev, 1, proj);
	world[12] = 0.25f;
	world[13] = -0.5f;
	world[14] = 6.0f;
	wl_d3d8_set_transform(g_dev, 6, world);
	if (r->xform) {
		const float t[16] = { 0.5f, 0, 0, 0, 0,	    0.5f,  0, 0,
				      0,    0, 1, 0, 0.25f, 0.25f, 0, 1 };
		wl_d3d8_set_transform(g_dev, 2, t);
		tss(0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 2);
	} else {
		tss(0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 0);
	}
	wl_d3d8_set_fvf(g_dev, FVF_XYZ);
	for (uint32_t t = 0; t < r->tris; t++) {
		const float a = (float)t * 0.37f;
		const float cx = 3.0f * sinf(a), cy = 2.0f * cosf(a * 1.3f),
			    sz = 0.4f + 0.3f * sinf(a * 2.1f);

		for (uint32_t k = 0; k < 3; k++, va += r->vs_stride) {
			putf(va, cx + sz * (k == 1 ? 1.0f : -0.5f));
			putf(va + 4, cy + sz * (k == 2 ? 1.0f : -0.5f));
			putf(va + 8, 0.2f * (float)(t % 5u) + 0.1f * (float)k);
			put32(va + 12,
			      0xFF000000u | ((t * 37u + k * 80u) & 255u) << 16 |
				      ((t * 11u) & 255u) << 8 |
				      ((t * 5u + k * 100u) & 255u));
			putf(va + 16, (float)(k == 1) * 60.0f + 2.0f);
			putf(va + 20, (float)(k == 2) * 60.0f + 2.0f);
			for (uint32_t b = 24; b < r->vs_stride; b++)
				g_arena[va + b - BASE] = 0x5A;
		}
	}
	wl_d3d8_draw_vertices_up(g_dev, PRIM_LIST, r->tris * 3u, VB,
				 r->vs_stride);
	wl_d3d8_set_texture(g_dev, 0, NULL);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, out, W, H);
}

TEST shadow_triangles(void)
{
	struct ShadowRun r = { 40, 0, 24, false };

	ASSERT_EQ(0, compare(shadow_fn, &r, "shadow, 40 triangles", false));
	ASSERT_EQ(1u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_rhw);
	PASS();
}

TEST shadow_more_than_a_chunk(void)
{
	/*
	 * 1501 triangles, a mesh's most: 4503 vertices, sent in chunks of 768
	 * as the old path sends them
	 */
	struct ShadowRun r = { 1501, 0, 24, false };

	ASSERT_EQ(0, compare(shadow_fn, &r, "shadow, 1501 triangles", false));
	ASSERT_EQ(1u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(4503u, (unsigned int)g_stats_new.upw_vertices);
	PASS();
}

TEST shadow_a_wider_vertex(void)
{
	struct ShadowRun r = { 40, 0, 32, false };

	ASSERT_EQ(0, compare(shadow_fn, &r, "shadow, stride 32", false));
	ASSERT_EQ(1u, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

TEST shadow_refused_lit_and_transformed_texture(void)
{
	struct ShadowRun lit = { 40, 1, 24, false }, xf = { 40, 0, 24, true };

	ASSERT_EQ(0, compare(shadow_fn, &lit, "shadow, lit", false));
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(1u,
		  (unsigned int)g_stats_new.upw_refused[WL_D3D8_UPW_FORMAT] +
			  (unsigned int)
				  g_stats_new.upw_refused[WL_D3D8_UPW_STATE]);
	ASSERT_EQ(0,
		  compare(shadow_fn, &xf, "shadow, texture transform", false));
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_draws);
	PASS();
}

TEST shadow_late_path(void)
{
	struct ShadowRun r = { 40, 0, 24, false };

	ASSERT_EQ(0, compare(shadow_fn, &r, "shadow, set up then given back",
			     true));
	ASSERT_EQ(0u, (unsigned int)g_stats_new.upw_draws);
	ASSERT_EQ(1u, (unsigned int)g_stats_new.upw_late);
	PASS();
}

SUITE(upwriter_suite)
{
	RUN_TEST(ui_quads_the_same_in_every_cull);
	RUN_TEST(ui_quads_untextured);
	RUN_TEST(ui_as_one_strip);
	RUN_TEST(ui_strip_past_a_chunk);
	RUN_TEST(ui_a_vertex_stride_past_28);
	RUN_TEST(ui_mapped_against_the_callers_copy);
	RUN_TEST(ui_flat_rhw_refused_only_where_it_differs);
	RUN_TEST(ui_w_that_differs_goes_the_old_way);
	RUN_TEST(ui_late_path);
	RUN_TEST(every_colour_byte);
	RUN_TEST(shadow_triangles);
	RUN_TEST(shadow_more_than_a_chunk);
	RUN_TEST(shadow_a_wider_vertex);
	RUN_TEST(shadow_refused_lit_and_transformed_texture);
	RUN_TEST(shadow_late_path);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	{
		/*
		 * (a throwaway pair of runs first: the process's first device
		 * finds the host stub's maps in a state no later one does
		 * (map_kind), the same whichever path draws; every comparison
		 * below is of a run against a run after it)
		 */
		struct UiRun w = ui_run(false, false, true, 1);
		(void)compare(ui_fn, &w, "warm-up", false);
	}
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(upwriter_suite);
	GREATEST_MAIN_END();
}
