/* SPDX-License-Identifier: MIT */
/*
 * FFXI_UI_BATCH on the device, with wl/gxsoft drawing: what the front end gives
 * the device for a run of the interface's quads in one state - one
 * pre-transformed triangle strip, each quad after the first joined to the one
 * before by the last vertex before it and its own first again (two triangles of
 * no area, keeping the strip's parity even) - against the quads one draw each,
 * as before. Textured (point-sampled, an alpha that varies), translucent quads
 * that overlap (SRCALPHA/INVSRCALPHA, so their order shows) with an alpha test,
 * then added ones (SRCALPHA/ONE); one of them mirrored, so that under culling
 * it is the one culled. The pictures must be the same byte for byte, with
 * culling off, CW and CCW. Built and run by tools/build_wii.py xiwl-test
 * (tests/xiwl_tests.json), on the host and under qemu-ppc (--be).
 */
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

enum { BASE = 0x10000u, ARENA = 0x200000u, GPU = 8u << 20, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x40000u, TEX_W = 64, TEX_H = 64 };
enum {
	STRIDE = 28,
	QUADS = 12,
	FVF_RHW = 0x004 | 0x040 | 0x100
}; /* XYZRHW, DIFFUSE, TEX1 */
enum {
	SRCALPHA = 0x302,
	INVSRCALPHA = 0x303,
	ONE = 1,
	GREATER = 0x204,
	ALWAYS = 0x207,
	PRIM_STRIP = 6
};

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
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = arena_ptr;
	cfg.arena = g_gpu;
	cfg.arena_bytes = GPU;
	cfg.back_format =
		0x12u; /* A8R8G8B8, as runtime/portable/gfx_gx.c makes it */
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC,
				 0x203); /* LESSEQUAL */
}

static void end(void)
{
	wl_d3d8_destroy(g_dev);
	g_dev = NULL;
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
 * a quad's four vertices (a strip: top left, top right, bottom left, bottom
 * right) into dst, as FFXI's sprite quad has them, z as gfx_gx.c gives it (in
 * the depth buffer's scale); u, v in texels of the linear texture
 */
struct Quad {
	float x0, y0, x1, y1;
	uint32_t argb;
	float u0, v0, u1, v1;
};

static void put_quad(uint32_t va, const struct Quad *q)
{
	const float x[4] = { q->x0, q->x1, q->x0, q->x1 },
		    y[4] = { q->y0, q->y0, q->y1, q->y1 };
	const float u[4] = { q->u0, q->u1, q->u0, q->u1 },
		    v[4] = { q->v0, q->v0, q->v1, q->v1 };
	for (uint32_t i = 0; i < 4; i++, va += STRIDE) {
		putf(va, x[i]);
		putf(va + 4, y[i]);
		putf(va + 8, 0.0f);
		putf(va + 12, 1.0f);
		put32(va + 16, q->argb);
		putf(va + 20, u[i]);
		putf(va + 24, v[i]);
	}
}

/*
 * quads a .. b-1: one draw each (batched false), or one strip with the joins
 * (true)
 */
static void draw_run(const struct Quad *qs, int a, int b, bool batched)
{
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	if (!batched) {
		for (int i = a; i < b; i++) {
			put_quad(VB, &qs[i]);
			wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, 4, VB,
						 STRIDE);
		}
		return;
	}
	uint32_t va = VB, n = 0;

	for (int i = a; i < b; i++) {
		if (i > a) {
			memcpy(g_arena + (va - BASE),
			       g_arena + (va - BASE) - STRIDE,
			       STRIDE); /* the last vertex again */
			va += STRIDE;
			/*
			 * (its first vertex: written once more below,
			 * the quad's own)
			 */
			put_quad(va, &qs[i]);
			va += STRIDE;
			n += 2;
		}
		put_quad(va, &qs[i]);
		va += 4u * STRIDE;
		n += 4;
	}
	wl_d3d8_draw_vertices_up(g_dev, PRIM_STRIP, n, VB, STRIDE);
}

/*
 * the texture: 64 x 64 LIN_A8R8G8B8, colour bands and an alpha that runs from 0
 * to 255 across, so the alpha test drops the left of each quad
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

static const struct Quad g_quads[QUADS] = {
	/* translucent, overlapping in a row (each over the one before) */
	{ 40, 40, 200, 160, 0xC0FFFFFFu, 0, 0, 64, 64 },
	{ 120, 80, 280, 200, 0xA0FF8040u, 0, 0, 64, 64 },
	{ 200, 120, 360, 240, 0xFF40C0FFu, 8, 8, 56, 56 },
	{ 280, 40, 440, 160, 0x80FFFFFFu, 64, 0, 0,
	  64 }, /* (the texture mirrored across) */
	{ 360, 80, 600, 260, 0xE0FFE020u, 0, 32, 64, 33 },
	{ 150, 150, 50, 300, 0xFFFFFFFFu, 0, 0, 64,
	  64 }, /* (drawn mirrored: x1 < x0, the other winding) */
	/* added */
	{ 100, 260, 300, 420, 0x60FF0000u, 0, 0, 64, 64 },
	{ 200, 300, 400, 460, 0x6000FF00u, 0, 0, 32, 32 },
	{ 300, 280, 500, 440, 0x600000FFu, 16, 16, 48, 48 },
	{ 460, 300, 620, 470, 0xFFFFFFFFu, 0, 0, 64, 64 },
	{ 10, 400, 40, 430, 0xFFFFFFFFu, 0, 0, 1, 1 }, /* (small, apart) */
	{ 600, 10, 630, 40, 0xFFFFFFFFu, 63, 63, 64, 64 },
};

/*
 * a frame of the interface over a cleared back buffer: the translucent run,
 * then the added run
 */
static void frame(bool batched, uint32_t cull, uint8_t *out,
		  WlD3d8DrawStats *st)
{
	WlD3d8Image tex;

	texture(&tex);
	wl_d3d8_set_render_target(g_dev, NULL, NULL);
	wl_d3d8_clear(g_dev, 0, NULL, 0x01u, 0xFF203040u, 1.0f, 0);
	wl_d3d8_set_texture(g_dev, 0, &tex);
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
	draw_run(g_quads, 0, 6, batched);
	rs(WL_D3D8_RS_DESTBLEND, ONE);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 0);
	draw_run(g_quads, 6, QUADS, batched);
	wl_d3d8_set_texture(g_dev, 0, NULL);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, out, W, H);
	wl_d3d8_draw_stats(g_dev, st);
}

static uint8_t g_one[W * H * 4], g_strip[W * H * 4], g_nocull[W * H * 4];

static uint32_t px(const uint8_t *frame, int x, int y)
{
	const uint8_t *p = frame + ((size_t)y * W + (size_t)x) * 4u;

	return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static unsigned int differences(const uint8_t *a, const uint8_t *b, int *fx,
				int *fy)
{
	unsigned int n = 0;

	for (int y = 0; y < H; y++) {
		for (int x = 0; x < W; x++) {
			if (px(a, x, y) != px(b, x, y) && n++ == 0) {
				*fx = x;
				*fy = y;
			}
		}
	}
	return n;
}

static int parity(uint32_t cull, const char *name)
{
	WlD3d8DrawStats one, strip;
	int fx = -1, fy = -1;

	begin();
	frame(false, cull, g_one, &one);
	end();
	begin();
	frame(true, cull, g_strip, &strip);
	end();
	unsigned int n = differences(g_one, g_strip, &fx, &fy);

	fprintf(stderr,
		"%s: a draw a quad %u draws, as strips %u; %u pixels differ%s",
		name, (unsigned int)one.cpu_draws,
		(unsigned int)strip.cpu_draws, n, n ? "" : "\n");
	if (n) {
		fprintf(stderr,
			", the first at %d,%d: %06x a draw a quad, %06x as strips\n",
			fx, fy, (unsigned int)px(g_one, fx, fy),
			(unsigned int)px(g_strip, fx, fy));
	}
	if (one.cpu_draws != QUADS || strip.cpu_draws != 2)
		return -1;
	return (int)n;
}

TEST quads_as_one_strip_give_the_same_picture(void)
{
	ASSERT_EQ(0, parity(D3D8_CULL_NONE, "cull none"));
	memcpy(g_nocull, g_strip, sizeof(g_nocull));
	/*
	 * drawn: the translucent quads over each other (the second's colour
	 * over the first where they meet), the added ones
	 */
	ASSERT(px(g_strip, 160, 120) != px(g_strip, 100, 60));
	ASSERT(px(g_strip, 250, 350) != 0x203040u);
	PASS();
}

TEST and_under_culling(void)
{
	int fx = -1, fy = -1;

	ASSERT_EQ(0, parity(D3D8_CULL_CW, "cull CW"));
	/* (something was culled: the picture is not the one without culling) */
	ASSERT(differences(g_strip, g_nocull, &fx, &fy) > 0u);
	ASSERT_EQ(0, parity(D3D8_CULL_CCW, "cull CCW"));
	ASSERT(differences(g_strip, g_nocull, &fx, &fy) > 0u);
	PASS();
}

SUITE(uibatch_gx_suite)
{
	RUN_TEST(quads_as_one_strip_give_the_same_picture);
	RUN_TEST(and_under_culling);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(uibatch_gx_suite);
	GREATEST_MAIN_END();
}
