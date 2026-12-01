/* SPDX-License-Identifier: MIT */
/*
 * xiwl's device under the crowd's two failures, each reproduced the way
 * before and gone with its switch:
 * - a texture not made (no room in the arena) is drawn without it:
 *   WlD3d8DrawStats.tex_missing counts the draw, the picture shows the vertex
 *   colour; with texevict the copy is made in the overflow and drawn;
 * - textures a frame draws that do not all fit with what else the arena holds
 *   are given back while the frame still draws them and made again every frame;
 *   with texevict each is made once and kept, the rest in the overflow;
 * - the overflow's bound (an ask past it refused, counted, tried again at the
 *   next frame) and its give-back (textures not drawn for two frames freed at a
 *   present);
 * - charsresend's device half (wl_d3d8_forget_draw_state): two GX-lit draws of
 *   the same state load GX's lights once and hold the TEV program; with the
 *   state forgotten between them, the second loads its lights again and applies
 *   its program again, its TEV words, raster setters and position matrix in the
 *   FIFO; two textured draws bind once, and twice with the state forgotten
 *   (TMEM invalidated with `caches`); the picture the same.
 * - the overflow kept from the heap's last memory (a floor), the
 *   keep for a texture's copy alone (other asks give back the frame's textures
 *   as before), a texture that never fits tried again after 1, 2, 4 ... frames,
 *   texevict turned off or its bound lowered giving the overflow back at the
 *   next present, the last frame's textures kept (not only this frame's) and an
 *   overflow texture kept one undrawn frame, a refused texture not counted
 *   missing, an overflow piece kept for good after a failed wait taken off the
 *   bound.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x20000u };
enum { FVF_RHW = 0x004 | 0x040 | 0x100, FVF_XYZ = 0x002, FVF_NORMAL = 0x010 };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static uint8_t g_frame[W * H * 4];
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

static void begin(uint32_t gpu_bytes)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;

	g_arena = calloc(1, ARENA);
	g_gpu = gpu_bytes != 0 ? aligned_alloc(32, gpu_bytes) : NULL;
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = arena_ptr;
	cfg.arena = g_gpu;
	cfg.arena_bytes = gpu_bytes;
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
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
	wl_d3d8_set_texevict(false, 1024);
}

static void present(void)
{
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

static uint32_t px(int x, int y)
{
	const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;

	return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static bool near_rgb(uint32_t got, uint32_t want)
{
	for (int k = 0; k < 3; k++) {
		int a = (int)((got >> (8 * k)) & 0xFFu),
		    b = (int)((want >> (8 * k)) & 0xFFu);

		if (abs(a - b) > 2)
			return false;
	}
	return true;
}

static uint32_t rhw_vertex(uint32_t va, float x, float y, uint32_t argb,
			   float u, float v)
{
	putf(va, x);
	putf(va + 4, y);
	putf(va + 8, 0.5f * 16777215.0f);
	putf(va + 12, 1.0f);
	put32(va + 16, argb);
	putf(va + 20, u);
	putf(va + 24, v);
	return va + 28u;
}

/* a 100 x 100 quad at (x, y) of texture `im`, white */
static void quad(const WlD3d8Image *im, float x, float y)
{
	uint32_t va;

	wl_d3d8_set_texture(g_dev, 0, im);
	va = rhw_vertex(VB, x, y, 0xFFFFFFFFu, 0, 0);
	va = rhw_vertex(va, x + 100, y, 0xFFFFFFFFu, 1, 0);
	va = rhw_vertex(va, x, y + 100, 0xFFFFFFFFu, 0, 1);
	(void)rhw_vertex(va, x + 100, y + 100, 0xFFFFFFFFu, 1, 1);
	wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
}

/* texture i: side x side A8R8G8B8 of one colour at TEX + i * side * side * 4 */
static uint32_t colour_of(int i)
{
	return (uint32_t)(i * 12 + 20) << 16 | (uint32_t)(235 - i * 11) << 8 |
	       (uint32_t)((i * 37 + 9) & 0xFF);
}

static void solid(int i, unsigned int log2_side, WlD3d8Image *im)
{
	const uint32_t side = 1u << log2_side, bytes = side * side * 4u,
		       va = TEX + (uint32_t)i * bytes;

	for (uint32_t k = 0; k < side * side; k++)
		put32(va + 4u * k, 0xFF000000u | colour_of(i));
	memset(im, 0, sizeof(*im));
	im->key = 0x9000u + (uint32_t)i;
	im->data_va = va;
	im->format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | log2_side << 20 |
		     log2_side << 24;
}

/* a texture not made: drawn without it */

/*
 * a 128 x 128 texture (64 KB as GX's RGBA8) in a 48 KB arena, drawn twice in
 * two frames; whether its colour is drawn
 */
static bool big_texture(bool texevict, uint32_t over_kb, WlD3d8DrawStats *d,
			WlD3d8MemoryStats *ms)
{
	WlD3d8Image im;
	bool drawn = true;

	begin(48u << 10);
	wl_d3d8_set_texevict(texevict, over_kb);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 0; f < 2; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		solid(0, 7, &im);
		quad(&im, 10, 10);
		present();
		drawn = drawn && near_rgb(px(60, 60), colour_of(0));
	}
	wl_d3d8_draw_stats(g_dev, d);
	wl_d3d8_memory_stats(g_dev, ms);
	return drawn;
}

TEST a_texture_without_room_is_drawn_without_it_the_way_before(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	bool drawn = big_texture(false, 1024, &d, &ms);

	fprintf(stderr,
		"no room, the way before: drawn without their texture %u, asks failed %u, the pixel %06X\n",
		(unsigned int)d.tex_missing, (unsigned int)ms.failed,
		(unsigned int)px(60, 60));
	ASSERT_FALSE(drawn);
	/*
	 * (once a draw: the failed entry not tried again, still
	 * counted)
	 */
	ASSERT_EQ(2u, d.tex_missing);
	ASSERT(ms.failed > 0u);
	ASSERT_EQ(0u, d.tex_overflow_made);
	ASSERT_EQ(0u, ms.overflow_cap);
	end();
	PASS();
}

TEST a_texture_without_room_made_in_the_overflow(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	bool drawn = big_texture(true, 128, &d, &ms);

	fprintf(stderr,
		"no room, texevict: drawn without their texture %u, overflow made %u, %u KB (peak %u of %u)\n",
		(unsigned int)d.tex_missing, (unsigned int)d.tex_overflow_made,
		(unsigned int)(ms.overflow_bytes >> 10),
		(unsigned int)(ms.overflow_peak >> 10),
		(unsigned int)(ms.overflow_cap >> 10));
	ASSERT(drawn);
	ASSERT_EQ(0u, d.tex_missing);
	ASSERT_EQ(1u, d.tex_overflow_made);
	ASSERT_EQ(1u, d.textures_made);
	ASSERT_EQ(64u << 10, ms.overflow_bytes);
	ASSERT_EQ(128u << 10, ms.overflow_cap);
	end();
	PASS();
}

TEST the_overflows_bound_is_kept_and_a_refused_texture_tried_again(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	WlD3d8Image im;
	bool drawn = big_texture(true, 32, &d, &ms);

	ASSERT_FALSE(drawn);
	ASSERT(d.tex_missing >= 1u);
	ASSERT(ms.overflow_refused > 0u);
	ASSERT_EQ(0u, ms.overflow_bytes);
	ASSERT_EQ(0u, d.tex_overflow_made);
	/*
	 * the bound raised: the texture that found no room tried again within
	 * the next frames (not left without its texture until it changes, as a
	 * failed entry was; after 1, 2, 4 ... frames while it finds none:
	 * frames 0 and 1 tried, the next at frame 3)
	 */
	wl_d3d8_set_texevict(true, 128);
	for (int f = 2; f < 4; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		solid(0, 7, &im);
		quad(&im, 10, 10);
		present();
	}
	ASSERT(near_rgb(px(60, 60), colour_of(0)));
	wl_d3d8_draw_stats(g_dev, &d);
	ASSERT_EQ(1u, d.tex_overflow_made);
	end();
	PASS();
}

/* the frame's textures given back while it draws them */

enum {
	QUADS = 20,
	Q_LOG2 = 6
}; /* twenty 64 x 64 (16 KB each) a frame in an arena that holds about six */

struct Ui {
	uint32_t made[4]; /* textures made by the end of each frame */
	uint32_t evicted_live; /* given back that the frame had drawn */
	uint32_t missing, over_peak_kb, over_made;
	bool right;
};

static void ui_frames(bool texevict, struct Ui *u)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;

	memset(u, 0, sizeof(*u));
	u->right = true;
	begin(100u << 10);
	wl_d3d8_set_texevict(texevict, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 0; f < 4; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int i = 0; i < QUADS; i++) {
			WlD3d8Image im;

			solid(i, Q_LOG2, &im);
			quad(&im, (float)(10 + (i % 5) * 120),
			     (float)(10 + (i / 5) * 110));
		}
		present();
		for (int i = 0; i < QUADS; i++) {
			u->right = u->right &&
				   near_rgb(px(10 + (i % 5) * 120 + 50,
					       10 + (i / 5) * 110 + 50),
					    colour_of(i));
		}
		wl_d3d8_draw_stats(g_dev, &d);
		u->made[f] = d.textures_made;
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	u->evicted_live = ms.evicted_live;
	u->missing = d.tex_missing;
	u->over_peak_kb = ms.overflow_peak >> 10;
	u->over_made = d.tex_overflow_made;
	end();
}

TEST frames_textures_remade_the_way_before_and_once_with_texevict(void)
{
	struct Ui old, now;

	ui_frames(false, &old);
	ui_frames(true, &now);
	fprintf(stderr,
		"twenty 16 KB textures a frame in 100 KB: the way before made %u/%u/%u/%u by each frame's end (%u the frame had drawn given back); texevict %u/%u/%u/%u, overflow peak %u KB (%u made into it); not drawn %u/%u\n",
		(unsigned int)old.made[0], (unsigned int)old.made[1],
		(unsigned int)old.made[2], (unsigned int)old.made[3],
		(unsigned int)old.evicted_live, (unsigned int)now.made[0],
		(unsigned int)now.made[1], (unsigned int)now.made[2],
		(unsigned int)now.made[3], (unsigned int)now.over_peak_kb,
		(unsigned int)now.over_made, (unsigned int)old.missing,
		(unsigned int)now.missing);
	/* the way before: every frame makes some of its textures again */
	ASSERT(old.right);
	ASSERT(old.made[1] > old.made[0] && old.made[2] > old.made[1] &&
	       old.made[3] > old.made[2]);
	ASSERT(old.evicted_live > 0u);
	/*
	 * texevict: each made once, none of a frame's given back, the rest of
	 * them in the overflow
	 */
	ASSERT(now.right);
	ASSERT_EQ((uint32_t)QUADS, now.made[0]);
	ASSERT_EQ((uint32_t)QUADS, now.made[3]);
	ASSERT_EQ(0u, now.evicted_live);
	ASSERT(now.over_made > 0u && now.over_peak_kb > 0u &&
	       now.over_peak_kb <= 1024u);
	ASSERT_EQ(0u, old.missing);
	ASSERT_EQ(0u, now.missing);
	PASS();
}

TEST the_overflows_textures_given_back_once_not_drawn(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	int f;

	begin(100u << 10);
	wl_d3d8_set_texevict(true, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	for (int i = 0; i < QUADS; i++) {
		WlD3d8Image im;

		solid(i, Q_LOG2, &im);
		quad(&im, (float)(10 + (i % 5) * 120),
		     (float)(10 + (i / 5) * 110));
	}
	present();
	wl_d3d8_memory_stats(g_dev, &ms);
	ASSERT(ms.overflow_bytes > 0u);
	for (f = 0; f < 4; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		present();
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	wl_d3d8_draw_stats(g_dev, &d);
	fprintf(stderr,
		"the overflow after four frames that drew nothing: %u KB, %u textures given back of %u made into it\n",
		(unsigned int)(ms.overflow_bytes >> 10),
		(unsigned int)d.tex_overflow_freed,
		(unsigned int)d.tex_overflow_made);
	ASSERT_EQ(d.tex_overflow_made, d.tex_overflow_freed);
	ASSERT_EQ(0u, ms.overflow_bytes);
	end();
	PASS();
}

/* charsresend: the device's state forgotten between two draws */

/* the FIFO's bytes by kind (gx_shadow.h) since `was` */
static uint64_t g_fifo_was[WL_GX_FIFO_KINDS], g_fifo_got[WL_GX_FIFO_KINDS];

static void fifo_mark(void)
{
	wl_gx_shadow_fifo_counts(g_fifo_was);
}

static void fifo_take(void)
{
	uint64_t now[WL_GX_FIFO_KINDS];

	wl_gx_shadow_fifo_counts(now);
	for (int k = 0; k < WL_GX_FIFO_KINDS; k++)
		g_fifo_got[k] = now[k] - g_fifo_was[k];
}

/*
 * two GX-lit quads of the same state (one directional light, the material's
 * colours), `forget` between them: the lighting loads (gx_direct.h's count),
 * the programs' applies held, the state forgotten, the picture; the second's
 * FIFO bytes by kind in g_fifo_got (`forget` 2: the lighting's and the layout's
 * shadows alone, wl_gx_direct_forget_lighting: the matrices' part told apart)
 */
static void lit_pair(int forget, uint32_t *loads, uint32_t *held,
		     uint32_t *forgets, uint32_t *lit_px)
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	static const float proj[16] = { 1.299f,
					0,
					0,
					0,
					0,
					1.732f,
					0,
					0,
					0,
					0,
					50.0f / 49.0f,
					1,
					0,
					0,
					-50.0f / 49.0f,
					0 };
	WlD3d8Material mat;
	WlD3d8Light l;
	WlD3d8DrawStats d0, d1;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };
	uint32_t va, before, after;

	begin(1u << 20);
	wl_d3d8_set_viewport(g_dev, &vp);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, 0);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF202020u);
	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.5f, mat.diffuse[2] = 0.3f,
	mat.diffuse[3] = 1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 1.0f;
	wl_d3d8_set_material(g_dev, &mat);
	memset(&l, 0, sizeof(l));
	l.type = 3;
	l.diffuse[0] = 0.8f;
	l.diffuse[1] = 0.9f;
	l.diffuse[2] = 1.0f;
	l.direction[2] = 1.0f;
	wl_d3d8_set_light(g_dev, 0, &l);
	wl_d3d8_light_enable(g_dev, 0, 1);
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP,
					2u); /* SELECTARG1 */
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1,
					0u); /* DIFFUSE */
	wl_d3d8_set_transform(g_dev, 0, ident);
	wl_d3d8_set_transform(g_dev, 6, ident);
	wl_d3d8_set_transform(g_dev, 1, proj);
	wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	for (int q = 0; q < 2; q++) {
		const float x0 = q == 0 ? -1.2f : 0.2f;

		va = VB;
		for (int c = 0; c < 4; c++) {
			putf(va, x0 + (c & 1 ? 1.0f : 0.0f)),
				putf(va + 4, c & 2 ? -0.5f : 0.5f),
				putf(va + 8, 3.0f);
			putf(va + 12, 0.0f), putf(va + 16, 0.0f),
				putf(va + 20, -1.0f);
			va += 24u;
		}
		if (q == 1) {
			wl_d3d8_draw_stats(g_dev, &d0);
			wl_gx_direct_load_counts(NULL, &before);
			if (forget == 1)
				wl_d3d8_forget_draw_state(g_dev, false);
			else if (forget == 2)
				wl_gx_direct_forget_lighting(true);
			fifo_mark();
		}
		wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 24);
		if (q == 1) {
			fifo_take();
			wl_gx_direct_load_counts(NULL, &after);
			wl_d3d8_draw_stats(g_dev, &d1);
		}
	}
	present();
	*loads = after - before;
	*held = d1.applies_held - d0.applies_held;
	*forgets = d1.state_forgets;
	*lit_px = 0;
	for (uint32_t i = 0; i < (uint32_t)W * H; i++) {
		*lit_px += (g_frame[4 * i] | g_frame[4 * i + 1] |
			    g_frame[4 * i + 2]) != 0 ?
				   1u :
				   0u;
	}
	end();
}

TEST forgetting_the_state_sends_the_lights_and_the_program_again(void)
{
	uint32_t loads_kept, held_kept, forgets_kept, px_kept, loads_sent,
		held_sent, forgets_sent, px_sent;
	uint64_t kept_fifo[WL_GX_FIFO_KINDS];
	static uint8_t kept[W * H * 4];

	uint64_t lighting_matrix;

	lit_pair(2, &loads_sent, &held_sent, &forgets_sent, &px_sent);
	lighting_matrix = g_fifo_got[WL_GX_FIFO_MATRIX];
	lit_pair(0, &loads_kept, &held_kept, &forgets_kept, &px_kept);
	memcpy(kept, g_frame, sizeof(kept));
	memcpy(kept_fifo, g_fifo_got, sizeof(kept_fifo));
	lit_pair(1, &loads_sent, &held_sent, &forgets_sent, &px_sent);
	fprintf(stderr,
		"the second quad's FIFO bytes (kept / forgotten): TEV %u / %u, the setters %u / %u, matrices %u / %u, the layout %u / %u\n",
		(unsigned int)kept_fifo[WL_GX_FIFO_TEV],
		(unsigned int)g_fifo_got[WL_GX_FIFO_TEV],
		(unsigned int)kept_fifo[WL_GX_FIFO_STATE],
		(unsigned int)g_fifo_got[WL_GX_FIFO_STATE],
		(unsigned int)kept_fifo[WL_GX_FIFO_MATRIX],
		(unsigned int)g_fifo_got[WL_GX_FIFO_MATRIX],
		(unsigned int)kept_fifo[WL_GX_FIFO_LAYOUT],
		(unsigned int)g_fifo_got[WL_GX_FIFO_LAYOUT]);
	/*
	 * (the TEV's words with its preloads, the raster setters, the position
	 * matrix and the layout: none sent for the second draw while the
	 * shadows hold them, each sent once they are forgotten)
	 */
	ASSERT_EQ(0u, (unsigned int)kept_fifo[WL_GX_FIFO_TEV]);
	ASSERT_EQ(0u, (unsigned int)kept_fifo[WL_GX_FIFO_MATRIX]);
	ASSERT(g_fifo_got[WL_GX_FIFO_TEV] > 0u);
	ASSERT(g_fifo_got[WL_GX_FIFO_STATE] > kept_fifo[WL_GX_FIFO_STATE]);
	ASSERT(g_fifo_got[WL_GX_FIFO_MATRIX] > 0u);
	/*
	 * (the position matrix too, not only what the lighting's and layout's
	 * forget sends: wl_gx_direct_forget_matrices)
	 */
	ASSERT(g_fifo_got[WL_GX_FIFO_MATRIX] >=
	       lighting_matrix + WL_GX_FIFO_POSITION_BYTES);
	ASSERT(g_fifo_got[WL_GX_FIFO_LAYOUT] > kept_fifo[WL_GX_FIFO_LAYOUT]);
	fprintf(stderr,
		"the second of two lit quads: lighting loads %u, applies held %u (kept); %u, %u (forgotten, %u); lit pixels %u and %u\n",
		(unsigned int)loads_kept, (unsigned int)held_kept,
		(unsigned int)loads_sent, (unsigned int)held_sent,
		(unsigned int)forgets_sent, (unsigned int)px_kept,
		(unsigned int)px_sent);
	ASSERT(px_kept > 1000u);
	ASSERT_EQ(0u, loads_kept); /* (GX thought to hold them: nothing sent) */
	ASSERT_EQ(1u, held_kept);
	ASSERT_EQ(0u, forgets_kept);
	ASSERT_EQ(1u, loads_sent); /* (sent again whatever GX holds) */
	ASSERT_EQ(0u, held_sent);
	ASSERT_EQ(1u, forgets_sent);
	ASSERT_EQ(0,
		  memcmp(kept, g_frame, sizeof(kept))); /* (the same picture) */
	PASS();
}

/*
 * two quads of one texture, `forget` between them (with GX's caches when
 * `caches`): the second's binds (gx_shadow.h's texture counts: those that
 * wrote, the whole loads) and GX's texture cache invalidates
 */
static void textured_pair(bool forget, bool caches, uint32_t *changed,
			  uint32_t *loads, uint32_t *invalidates)
{
	WlD3d8Image im;
	WlGxDirectStats g0, g1;
	uint32_t b0, c0, l0, w0, b1, c1, l1, w1;

	begin(1u << 20);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP,
					4u); /* MODULATE */
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1,
					2u); /* TEXTURE */
	wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2,
					0u); /* DIFFUSE */
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	solid(3, 5, &im);
	quad(&im, 10, 10);
	wl_gx_shadow_texture_counts(&b0, &c0, &l0, &w0);
	wl_gx_direct_stats(&g0);
	if (forget)
		wl_d3d8_forget_draw_state(g_dev, caches);
	quad(&im, 200, 10);
	wl_gx_shadow_texture_counts(&b1, &c1, &l1, &w1);
	wl_gx_direct_stats(&g1);
	present();
	*changed = c1 - c0;
	*loads = l1 - l0;
	*invalidates = g1.tex_invalidates - g0.tex_invalidates;
	end();
}

TEST forgetting_the_state_binds_the_texture_again(void)
{
	uint32_t ck, lk, ik, cs, ls, is, cc, lc, ic;
	static uint8_t kept[W * H * 4];

	textured_pair(false, false, &ck, &lk, &ik);
	memcpy(kept, g_frame, sizeof(kept));
	textured_pair(true, false, &cs, &ls, &is);
	ASSERT_EQ(0, memcmp(kept, g_frame, sizeof(kept)));
	textured_pair(true, true, &cc, &lc, &ic);
	fprintf(stderr,
		"the second quad of one texture: binds that wrote %u, whole loads %u, TMEM invalidated %u (kept); %u, %u, %u (forgotten); %u, %u, %u (forgotten with GX's caches)\n",
		(unsigned int)ck, (unsigned int)lk, (unsigned int)ik,
		(unsigned int)cs, (unsigned int)ls, (unsigned int)is,
		(unsigned int)cc, (unsigned int)lc, (unsigned int)ic);
	ASSERT_EQ(0, memcmp(kept, g_frame, sizeof(kept)));
	ASSERT_EQ(0u, ck); /* (the map holds it: nothing written) */
	ASSERT(ls >= 1u); /* (forgotten: bound whole again) */
	ASSERT_EQ(0u, ik);
	ASSERT_EQ(0u, is);
	ASSERT(ic >= 1u); /* (with the caches: GX's texture cache emptied) */
	PASS();
}

/* the overflow and the heap's room */

static uint32_t g_room;
static uint32_t room_now(void)
{
	return g_room;
}

TEST the_overflow_keeps_the_heaps_floor(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	WlD3d8Image im;
	bool drawn;

	/*
	 * 64 KB wanted, 2 MB the floor: 2 MB and 32 KB left in the heap refuses
	 * it (the host's last memory kept)
	 */
	wl_d3d8_set_texevict_room(room_now, 2048);
	g_room = (2048u + 32u) << 10;
	drawn = big_texture(true, 1024, &d, &ms);
	fprintf(stderr,
		"the heap short: drawn %d, refused for the heap's room %u (floor %u KB), overflow %u KB, missing %u\n",
		(int)drawn, (unsigned int)ms.overflow_refused_room,
		(unsigned int)(ms.overflow_floor >> 10),
		(unsigned int)(ms.overflow_bytes >> 10),
		(unsigned int)d.tex_missing);
	ASSERT_FALSE(drawn);
	ASSERT(ms.overflow_refused_room >= 1u);
	ASSERT_EQ(2048u << 10, ms.overflow_floor);
	ASSERT_EQ(0u, ms.overflow_bytes);
	ASSERT(d.tex_missing >= 1u);
	/* the heap with room again: made into the overflow at a later try */
	g_room = 4u << 20;
	for (int f = 2; f < 4; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		solid(0, 7, &im);
		quad(&im, 10, 10);
		present();
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	ASSERT(near_rgb(px(60, 60), colour_of(0)));
	ASSERT_EQ(64u << 10, ms.overflow_bytes);
	end();
	wl_d3d8_set_texevict_room(NULL, 0);
	PASS();
}

/*
 * the arena filled with this frame's textures (five of 16 KB in 100 KB), then
 * an ask that is not a texture's copy
 */
static void *other_ask(bool texevict)
{
	void *p;

	begin(100u << 10);
	wl_d3d8_set_texevict(texevict, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	for (int i = 0; i < 6; i++) {
		WlD3d8Image im;

		solid(i, Q_LOG2, &im);
		quad(&im, (float)(10 + i * 100), 10);
	}
	p = d3d8_mem_get(g_dev, 40u << 10, true);
	return p;
}

TEST other_asks_give_back_the_frames_textures_as_before(void)
{
	void *old_p = other_ask(false), *now_p;

	if (old_p != NULL)
		d3d8_mem_put(g_dev, old_p);
	end();
	now_p = other_ask(true);
	fprintf(stderr,
		"a 40 KB scratch ask with the frame's textures filling the arena: %s the way before, %s with texevict\n",
		old_p != NULL ? "given" : "refused",
		now_p != NULL ? "given" : "refused");
	if (now_p != NULL)
		d3d8_mem_put(g_dev, now_p);
	end();
	ASSERT(old_p != NULL);
	/*
	 * (the keep is a texture copy's alone: targets, the park,
	 * scratch ask as before)
	 */
	ASSERT(now_p != NULL);
	PASS();
}

TEST a_texture_that_never_fits_is_not_asked_for_every_frame(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	WlD3d8Image im;
	const int frames = 40;

	begin(48u << 10);
	/* (a 64 KB texture: the arena and the overflow too small) */
	wl_d3d8_set_texevict(true, 32);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 0; f < frames; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		solid(0, 7, &im);
		quad(&im, 10, 10);
		present();
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	wl_d3d8_draw_stats(g_dev, &d);
	fprintf(stderr,
		"a texture that never fits, %d frames: asks failed %u, drawn without it %u\n",
		frames, (unsigned int)ms.failed, (unsigned int)d.tex_missing);
	ASSERT((int)d.tex_missing ==
	       frames); /* (every draw counted: it is missing) */
	/* (frames 0, 1, 3, 7, 15, 31 tried: not one a frame) */
	ASSERT(ms.failed >= 5u && ms.failed <= 8u);
	end();
	PASS();
}

TEST texevict_turned_off_gives_the_overflow_back(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	uint32_t held = 0, lowered = 0;

	begin(100u << 10);
	wl_d3d8_set_texevict(true, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 0; f < 6; f++) {
		if (f == 2) {
			wl_d3d8_memory_stats(g_dev, &ms);
			held = ms.overflow_bytes;
			/*
			 * (the bound lowered: the least recently drawn
			 * given back to it)
			 */
			wl_d3d8_set_texevict(true, 64);
		}
		if (f == 4) {
			wl_d3d8_memory_stats(g_dev, &ms);
			lowered = ms.overflow_bytes;
			wl_d3d8_set_texevict(
				false,
				64); /* (turned off: all of it given back) */
		}
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int i = 0; i < QUADS; i++) {
			WlD3d8Image im;

			solid(i, Q_LOG2, &im);
			quad(&im, (float)(10 + (i % 5) * 120),
			     (float)(10 + (i / 5) * 110));
		}
		present();
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	wl_d3d8_draw_stats(g_dev, &d);
	fprintf(stderr,
		"the overflow: %u KB held, %u KB after its bound lowered to 64, %u KB after texevict turned off (made into it %u, given back %u)\n",
		(unsigned int)(held >> 10), (unsigned int)(lowered >> 10),
		(unsigned int)(ms.overflow_bytes >> 10),
		(unsigned int)d.tex_overflow_made,
		(unsigned int)d.tex_overflow_freed);
	ASSERT(held > (64u << 10));
	ASSERT(lowered <= (64u << 10));
	ASSERT_EQ(0u, ms.overflow_bytes);
	ASSERT_EQ(d.tex_overflow_made, d.tex_overflow_freed);
	end();
	PASS();
}

/*
 * the bound lowered while GX is behind (the pieces given back stay retired,
 * their bytes still counted): only as many of the overflow's textures are given
 * back as bring the rest within the bound, not all of them
 */
TEST a_lowered_bound_gives_back_only_its_excess_while_gx_is_behind(void)
{
	WlD3d8DrawStats d0, d1;
	WlD3d8MemoryStats ms;

	begin(100u << 10);
	wl_d3d8_set_texevict(true, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 0; f < 3; f++) {
		if (f == 2) {
			wl_d3d8_draw_stats(g_dev, &d0);
			wl_host_gx_set_stalled(true);
			wl_d3d8_set_texevict(true, 64);
		}
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int i = 0; i < QUADS; i++) {
			WlD3d8Image im;

			solid(i, Q_LOG2, &im);
			quad(&im, (float)(10 + (i % 5) * 120),
			     (float)(10 + (i / 5) * 110));
		}
		present();
	}
	wl_d3d8_draw_stats(g_dev, &d1);
	wl_d3d8_memory_stats(g_dev, &ms);
	wl_host_gx_set_stalled(false);
	fprintf(stderr,
		"the bound lowered to 64 KB with GX behind: %u of the overflow's %u textures given back (%u KB still counted)\n",
		(unsigned int)(d1.tex_overflow_freed - d0.tex_overflow_freed),
		(unsigned int)d0.tex_overflow_made,
		(unsigned int)(ms.overflow_bytes >> 10));
	ASSERT_EQ(16u, d0.tex_overflow_made);
	/* (256 KB to 64: twelve of 16 KB) */
	ASSERT_EQ(12u, d1.tex_overflow_freed - d0.tex_overflow_freed);
	end();
	PASS();
}

/*
 * frame 1 draws five textures (80 KB of 100), frame 2 two others: with
 * texevict, the first frame's are kept (the second's other one goes to the
 * overflow), and frame 3 draws the first five again without a make; at frame
 * 3's present the overflow's texture (drawn at frame 2, not 3) is kept, and
 * frame 4 draws it without a make
 */
TEST the_last_frames_textures_are_kept_too(void)
{
	WlD3d8DrawStats d;
	WlD3d8MemoryStats ms;
	uint32_t made2 = 0, made3 = 0, made4 = 0, freed3 = 0, over3 = 0;

	begin(100u << 10);
	wl_d3d8_set_texevict(true, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 1; f <= 4; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int i = 0; i < 7; i++) {
			WlD3d8Image im;
			const bool first = i < 5;

			if ((f == 2 || f == 4) == first)
				continue;
			solid(i, Q_LOG2, &im);
			quad(&im, (float)(10 + i * 90), 10);
		}
		present();
		wl_d3d8_draw_stats(g_dev, &d);
		wl_d3d8_memory_stats(g_dev, &ms);
		if (f == 2) {
			made2 = d.textures_made;
		} else if (f == 3) {
			made3 = d.textures_made;
			freed3 = d.tex_overflow_freed;
			over3 = ms.overflow_bytes;
		} else if (f == 4) {
			made4 = d.textures_made;
		}
	}
	fprintf(stderr,
		"made by frames 2, 3, 4: %u, %u, %u; overflow at frame 3's end %u KB, given back %u\n",
		(unsigned int)made2, (unsigned int)made3, (unsigned int)made4,
		(unsigned int)(over3 >> 10), (unsigned int)freed3);
	ASSERT_EQ(7u, made2);
	ASSERT_EQ(made2, made3); /* (the last frame's five kept) */
	/* (the overflow's one, drawn the frame before, kept) */
	ASSERT_EQ(0u, freed3);
	ASSERT(over3 > 0u);
	ASSERT_EQ(made3, made4);
	end();
	PASS();
}

/*
 * the reserve at a present (wl_d3d8_set_texreserve_kb): with texevict, the last
 * frame's textures are not given back for it either. Frame 1 draws five
 * textures (80 KB of 100), frame 2 one other (the arena full, 32 KB wanted
 * free): the reserve would give back the first five; frame 3 draws them again
 */
static uint32_t reserve_remade(bool texevict)
{
	WlD3d8DrawStats d;
	uint32_t made2 = 0;

	begin(100u << 10);
	wl_d3d8_set_texreserve_kb(32);
	wl_d3d8_set_texevict(texevict, 1024);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	for (int f = 1; f <= 3; f++) {
		wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		for (int i = 0; i < 6; i++) {
			WlD3d8Image im;

			if ((f == 2) == (i < 5))
				continue;
			solid(i, Q_LOG2, &im);
			quad(&im, (float)(10 + i * 90), 10);
		}
		present();
		wl_d3d8_draw_stats(g_dev, &d);
		made2 = f == 2 ? d.textures_made : made2;
	}
	wl_d3d8_set_texreserve_kb(256);
	end();
	return d.textures_made - made2;
}

TEST the_reserve_keeps_the_last_frames_textures(void)
{
	uint32_t old = reserve_remade(false), now = reserve_remade(true);

	fprintf(stderr,
		"the reserve (32 KB): frame 3 made %u of the five frame 1 drew the way before, %u with texevict\n",
		(unsigned int)old, (unsigned int)now);
	ASSERT(old > 0u);
	ASSERT_EQ(0u, now);
	PASS();
}

TEST a_refused_texture_is_not_counted_missing(void)
{
	WlD3d8DrawStats d;
	WlD3d8Stats st;
	WlD3d8Image im;

	begin(1u << 20);
	wl_d3d8_set_fvf(g_dev, FVF_RHW);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	solid(0, 5, &im);
	/* (no such format: refused on purpose, counted unsupported) */
	im.format = (im.format & ~0xFF00u) | 0xFFu << 8;
	quad(&im, 10, 10);
	wl_d3d8_stats(g_dev, &st);
	present();
	wl_d3d8_draw_stats(g_dev, &d);
	fprintf(stderr,
		"a texture refused (its format): drawn without it counted %u, unsupported %u\n",
		(unsigned int)d.tex_missing, (unsigned int)st.unsupported);
	ASSERT_EQ(0u, d.tex_missing);
	ASSERT(st.unsupported >= 1u);
	end();
	PASS();
}

TEST an_overflow_piece_kept_for_good_leaves_the_bound(void)
{
	WlD3d8MemoryStats ms;
	void *p;

	begin(1u << 20);
	wl_d3d8_set_texevict(true, 1024);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	present();
	wl_host_gx_set_stalled(true);
	p = d3d8_mem_overflow_get(g_dev, 4096);
	ASSERT(p != NULL);
	d3d8_mem_retire(g_dev, p, D3D8_USED_NOW); /* (the ring's oldest) */
	for (int i = 0; i < D3D8_RETIRE_CAP; i++) {
		void *q = d3d8_mem_get(g_dev, 32, false);

		ASSERT(q != NULL);
		/*
		 * (the last finds the ring full, its wait fails: the
		 * oldest kept)
		 */
		d3d8_mem_retire(g_dev, q, D3D8_USED_NOW);
	}
	wl_d3d8_memory_stats(g_dev, &ms);
	fprintf(stderr,
		"an overflow piece kept for good: overflow %u bytes, lost %u, kept for good %u\n",
		(unsigned int)ms.overflow_bytes, (unsigned int)ms.overflow_lost,
		(unsigned int)ms.retire_kept);
	wl_host_gx_set_stalled(false);
	ASSERT(ms.retire_kept >= 1u);
	ASSERT_EQ(0u, ms.overflow_bytes);
	ASSERT_EQ(4096u, ms.overflow_lost);
	end();
	PASS();
}

SUITE(crowdtex_suite)
{
	RUN_TEST(a_texture_without_room_is_drawn_without_it_the_way_before);
	RUN_TEST(a_texture_without_room_made_in_the_overflow);
	RUN_TEST(the_overflows_bound_is_kept_and_a_refused_texture_tried_again);
	RUN_TEST(frames_textures_remade_the_way_before_and_once_with_texevict);
	RUN_TEST(the_overflows_textures_given_back_once_not_drawn);
	RUN_TEST(forgetting_the_state_sends_the_lights_and_the_program_again);
	RUN_TEST(forgetting_the_state_binds_the_texture_again);
	RUN_TEST(the_overflow_keeps_the_heaps_floor);
	RUN_TEST(other_asks_give_back_the_frames_textures_as_before);
	RUN_TEST(a_texture_that_never_fits_is_not_asked_for_every_frame);
	RUN_TEST(texevict_turned_off_gives_the_overflow_back);
	RUN_TEST(a_lowered_bound_gives_back_only_its_excess_while_gx_is_behind);
	RUN_TEST(the_last_frames_textures_are_kept_too);
	RUN_TEST(the_reserve_keeps_the_last_frames_textures);
	RUN_TEST(a_refused_texture_is_not_counted_missing);
	RUN_TEST(an_overflow_piece_kept_for_good_leaves_the_bound);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(crowdtex_suite);
	GREATEST_MAIN_END();
}
