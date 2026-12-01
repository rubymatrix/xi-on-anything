/*
 * The Wii's Direct3D 8 front end (d3d8.c) without the game, on the host.
 *
 * FFXI's calls are replayed through d3d8.c's COM thunks onto gfx_null.c, whose
 * gfx_tex_create, gfx_tex_destroy, gfx_set_targets, gfx_clear and gfx_draw are
 * wrapped to record what the back end is given. Covered: the menus' target
 * (FFXI_UI_DEPTH, FFXI_UI_DIRECT and their guards), the interface as batches
 * (FFXI_UI_BATCH), the characters' and the zone's native tags, the hoist and
 * its ways, the packet runtime's front, the lightcache and the shadow's smaller
 * target.
 *
 * Each environment gives one mode:
 *   FFXI_UI_DIRECT=0 FFXI_UI_DEPTH=1  the menus' target bound with its depth;
 *   FFXI_UI_DIRECT=0 FFXI_UI_DEPTH=0  bound without its depth; FFXI_UI_DIRECT=1
 *   FFXI_UI_DEPTH=0  the menus drawn into the back buffer,
 *                                     each guard tripped in turn;
 *   FFXI_UI_DIRECT=1 FFXI_UI_DEPTH=1  so, the depth guard watching all the
 *   same; FFXI_UI_DIRECT=2 FFXI_UI_DEPTH=0  so, with the first quad always
 *   given.
 * Each with FFXI_UI_BATCH=0 and 1. Unset, each switch is the Wii's default.
 * Guest vertices are written little-endian, as the game's are, so the test also
 * runs on a big-endian host. No translated code is linked.
 *
 * Built on Linux (GNU ld's --wrap) with -DXI_WII_HOST_TEST, linked with the
 * portable runtime, user32.c, input.c, d3d8.c, dsound.c, memsites.c, gfx_null.c
 * and platforms/wii/sdl_wii.c. Exit status 0 when every check passes.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "d3d8.h"
#include "gfx.h"
#include "gfx_z4hoist.h"
#include "gthread.h"
#include "gwin.h"
#include "plat.h"
#include "runtime.h"
#include "thunk.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

/* no translation in this test */
const struct RtEntry rt_table[1];
const unsigned int rt_table_count;
const unsigned char rt_table_patch[1];
const uint32_t rt_image_base = 0x10000000u, rt_image_timestamp, rt_image_size,
	       rt_image_text_rva, rt_image_text_size, rt_image_packed_rva,
	       rt_image_packed_len, rt_image_oep, rt_image_reloc_rva;

static int g_fails;
#define CHECK(cond, ...)                                            \
	do {                                                        \
		if (!(cond)) {                                      \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
			g_fails++;                                  \
		}                                                   \
	} while (0)

/* --- the back end that records --- */
struct GfxTex {
	/*
	 * Dead: destroyed (kept, so that a draw given it afterwards is seen).
	 */
	int id, use, dead;
	uint32_t w, h;
};
static int g_texes;
static struct GfxTex *g_made[64]; /* in the order made */
static struct GfxTex *g_color; /* what gfx_set_targets was last given */
static struct GfxTex *g_depth;

struct Rec {
	struct GfxTex *color, *depth, *tex0;
	int clear; /* a clear (its flags), else a draw */
	uint8_t zenable;
	uint32_t prim, count, stride;
	/* a draw's: its vertices copied to g_vpool + at (bytes of them) */
	uint32_t bytes, at;
	uint32_t vp[4]; /* the viewport it was given (the target's pixels) */
	uint32_t nrects, rect[4]; /* a clear's rectangles, the first */
	int32_t scissor[4]; /* a draw's scissor (x, y, w, h; w 0: none) */
	const void *native; /* (a draw's GfxDraw.native) */
};
static struct Rec g_rec[256];
static int g_nrec;
static uint8_t g_vpool[1u << 18];
static uint32_t g_vused;

struct GfxTex *__real_gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w,
				     uint32_t h, uint32_t levels, int use);
struct GfxTex *__wrap_gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w,
				     uint32_t h, uint32_t levels, int use)
{
	(void)__real_gfx_tex_create(type, d3dfmt, w, h, levels, use);
	struct GfxTex *t = (struct GfxTex *)calloc(1, sizeof(*t));

	t->id = ++g_texes;
	t->use = use;
	t->w = w;
	t->h = h;
	if (g_texes <= 64)
		g_made[g_texes - 1] = t;
	return t;
}
void __real_gfx_tex_destroy(struct GfxTex *t);
static int g_dead_draws; /* draws given a destroyed texture */
void __wrap_gfx_tex_destroy(struct GfxTex *t)
{
	__real_gfx_tex_destroy(NULL);
	if (t)
		t->dead = 1;
}
void __real_gfx_set_targets(struct GfxTex *color, uint32_t face, uint32_t level,
			    struct GfxTex *depth);
void __wrap_gfx_set_targets(struct GfxTex *color, uint32_t face, uint32_t level,
			    struct GfxTex *depth)
{
	__real_gfx_set_targets(color, face, level, depth);
	g_color = color;
	g_depth = depth;
}
void __real_gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
		      uint32_t color, float z, uint32_t stencil,
		      const uint32_t vp[6]);
void __wrap_gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
		      uint32_t color, float z, uint32_t stencil,
		      const uint32_t vp[6])
{
	__real_gfx_clear(nrects, rects, flags, color, z, stencil, vp);
	if (g_nrec < 256) {
		g_rec[g_nrec] =
			(struct Rec){ .color = g_color,
				      .depth = g_depth,
				      .clear = (int)flags,
				      .vp = { vp[0], vp[1], vp[2], vp[3] },
				      .nrects = nrects };
		if (nrects)
			memcpy(g_rec[g_nrec].rect, rects,
			       sizeof(g_rec[g_nrec].rect));
		g_nrec++;
	}
}
void __real_gfx_draw(const struct GfxDraw *d);
static struct GfxDraw g_last_draw; /* (z2_checks) the last packet, whole */
static int g_last_draws;
/* (hoist_checks) the back end's part of a whole draw: the binding */
static void (*g_hook_scene_draw)(const struct GfxDraw *d);
static int
	/* (chars_checks) packets tagged a character mesh's (GfxDraw.chars) */
	g_chars_draws;
void __wrap_gfx_draw(const struct GfxDraw *d)
{
	__real_gfx_draw(d);
	memcpy(&g_last_draw, d, sizeof(g_last_draw));
	g_last_draws++;
	if (g_hook_scene_draw)
		g_hook_scene_draw(d);
	g_chars_draws += d->chars != 0;
	for (int i = 0; i < 8; ++i)
		g_dead_draws += d->tex[i] && d->tex[i]->dead;
	if (g_nrec < 256) {
		struct Rec r = { .color = g_color,
				 .depth = g_depth,
				 .tex0 = d->tex[0],
				 .zenable = d->depth.zenable,
				 .prim = d->prim,
				 .count = d->count,
				 .stride = (uint32_t)d->u.stride[0],
				 .vp = { d->vp[0], d->vp[1], d->vp[2],
					 d->vp[3] },
				 .scissor = { d->scissor[0], d->scissor[1],
					      d->scissor[2], d->scissor[3] },
				 .native = d->native };
		if (d->data[0] && d->size[0] &&
		    d->size[0] <= sizeof(g_vpool) - g_vused) {
			memcpy(g_vpool + g_vused, d->data[0], d->size[0]);
			r.bytes = d->size[0];
			r.at = g_vused;
			g_vused += d->size[0];
		}
		g_rec[g_nrec++] = r;
	}
}

/* --- the game's side --- */
enum {
	D_Present = 15,
	D_GetBackBuffer = 16,
	D_CreateTexture = 20,
	D_CreateDepthStencilSurface = 26,
	D_CopyRects = 28,
	D_SetRenderTarget = 31,
	D_GetRenderTarget = 32,
	D_GetDepthStencilSurface = 33,
	D_Clear = 36,
	D_SetTransform = 37,
	D_SetViewport = 40,
	D_SetRenderState = 50,
	D_SetTexture = 61,
	D_SetTextureStageState = 63,
	D_DrawPrimitiveUP = 72,
	D_SetVertexShader = 76,
	T_SetLOD = 11,
	T_GetSurfaceLevel = 15,
	T_LockRect = 16,
	T_UnlockRect = 17,
	U_Release = 2,
	S_LockRect = 9,
	S_UnlockRect = 10,
};

static uint32_t call(uint32_t obj, int slot, int n, ...)
{
	uint32_t args[12] = { obj };
	va_list ap;

	va_start(ap, n);
	for (int i = 0; i < n; ++i)
		args[1 + i] = va_arg(ap, uint32_t);
	va_end(ap);
	return guest_call(rd32(rd32(obj) + 4u * (uint32_t)slot),
			  (unsigned int)n + 1, args);
}

static uint32_t galloc(uint32_t n)
{
	gt_lock();
	uint32_t p = gheap_alloc(n, 1);

	gt_unlock();
	return p;
}

static uint32_t fbits(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static uint32_t g_dev, g_out, g_vb;
static uint32_t g_bb, g_bbz, g_world, g_world_s, g_world_z, g_menus, g_menus_s,
	g_menus_z;
static struct GfxTex *g_bb_gpu, *g_world_gpu, *g_menus_gpu;

struct UiVert {
	float x, y, z, rhw;
	uint32_t c;
	float u, v;
};

static void rs(uint32_t k, uint32_t v)
{
	call(g_dev, D_SetRenderState, 2, k, v);
}
static void tss(uint32_t s, uint32_t k, uint32_t v)
{
	call(g_dev, D_SetTextureStageState, 3, s, k, v);
}

/*
 * what was drawn with DrawPrimitiveUP since the frame began, each draw's
 * vertices (g_vb, the one buffer every draw reuses, as FFXI rewrites its
 * element's vertices after each draw); and, for FFXI_UI_BATCH's checks, where
 * each draw the front end should give the back end begins (brk: the next
 * submission starts one; alone: one of its own)
 */
static uint8_t g_sub[256][112];
static uint32_t g_subn[256];
static int g_nsub, g_run[256], g_nrun;

static void submit(const void *v, uint32_t bytes)
{
	if (g_nsub < 256) {
		memcpy(g_sub[g_nsub], v, bytes);
		g_subn[g_nsub++] = bytes;
	}
}
/*
 * vertices into g_vb as the game's are, little-endian word by word (every field
 * is 4 bytes; so on a big-endian host too), and logged as the guest has them
 */
static void put_verts(const void *v, uint32_t bytes)
{
	uint32_t w[28];

	memcpy(w, v, bytes);
	for (uint32_t i = 0; i < bytes / 4; ++i)
		wr32(g_vb + 4 * i, w[i]);
	submit(GUEST_PTR(g_vb), bytes);
}
static void brk(void)
{
	if (!g_nrun || g_run[g_nrun - 1] != g_nsub)
		g_run[g_nrun++] = g_nsub;
}

static void quad(float x0, float y0, float x1, float y1, float z, uint32_t c)
{
	struct UiVert q[4] = { { x0, y0, z, 1, c, 0, 0 },
			       { x1, y0, z, 1, c, 1, 0 },
			       { x0, y1, z, 1, c, 0, 1 },
			       { x1, y1, z, 1, c, 1, 1 } };
	put_verts(q, sizeof(q));
	call(g_dev, D_SetVertexShader, 1, 0x144);
	call(g_dev, D_DrawPrimitiveUP, 4, 5 /* TRIANGLESTRIP */, 2, g_vb,
	     (uint32_t)sizeof(struct UiVert));
}

/* what a frame may do otherwise than f_10011a00 does */
enum {
	F_PLAIN,
	F_CLEAR, /* the menus' target cleared (colour) after its push */
	F_DESTALPHA, /* a menus' draw blended with DESTALPHA */
	F_LOCK, /* the menus' surface locked after the frame */
	F_ALPHA0, /* a menus' draw with no blend and no alpha test */
	/*
	 * something drawn into the back buffer between the stretch and the push
	 */
	F_NOSTRETCH,
	F_DEPTH, /* a menus' draw at z 0.5 */
	/*
	 * FFXI's fade after the composite: the menus' texture still bound at
	 * stage 0, read by no stage
	 */
	/*
	 * A menus' draw blended ZERO, INVSRCALPHA: their target's alpha stays 0
	 * under it.
	 */
	/*
	 * The menus' texture sampled (into the world's target) before their
	 * push.
	 */
	F_FADE,
	F_ERASE,
	F_SAMPLE,
	F_COMPOSITE, /* the composite blended */
	/*
	 * a second menus' draw in the state of the one before it, at z 0.5
	 * (FFXI_UI_BATCH: it joins it)
	 */
	F_DEPTH2,
};

/*
 * f_1000a820's fade: FVF 0x44 (XYZRHW, DIFFUSE), stage 0 SELECTARG1 DIFFUSE,
 * blended SRCALPHA, ONE; no SetTexture
 */
static void fade(uint32_t c)
{
	struct {
		float x, y, z, rhw;
		uint32_t c;
	} q[4] = { { 0, 0, 0, 1, c },
		   { 640, 0, 0, 1, c },
		   { 0, 480, 0, 1, c },
		   { 640, 480, 0, 1, c } };
	put_verts(q, sizeof(q));
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	rs(27, 1);
	rs(19, 5);
	rs(20, 2);
	rs(15, 0);
	call(g_dev, D_SetVertexShader, 1, 0x44);
	call(g_dev, D_DrawPrimitiveUP, 4, 5, 2, g_vb, (uint32_t)sizeof(q[0]));
}

static int
	/* (frame_x) the submission of the menus' first quad of their own */
	g_menus_first;

/*
 * extra: that many more menus' quads in the state of their first
 * (FFXI_UI_BATCH: they join it)
 */
static void frame_x(int what, int extra)
{
	g_nrec = 0;
	g_vused = 0;
	g_nsub = 0;
	g_nrun = 0;
	g_vb = galloc(4 * sizeof(struct UiVert));
	/* the world, into its target with its depth */
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	call(g_dev, D_Clear, 6, 0, 0, 3, 0xFF203040u, fbits(1.0f), 0);
	call(g_dev, D_SetTexture, 2, 0, 0);
	tss(0, 1, 2), tss(0, 2, 0), tss(0, 4, 2),
		tss(0, 5, 0); /* SELECTARG1 DIFFUSE */
	rs(7, 1), rs(14, 1),
		rs(23, 4); /* ZENABLE, ZWRITEENABLE, ZFUNC LESSEQUAL */
	rs(27, 0);
	rs(15, 0);
	quad(0, 0, 300, 512, 0.5f, 0xFFC02020u);
	if (what == F_SAMPLE) {
		call(g_dev, D_SetTexture, 2, 0, g_menus);
		tss(0, 1, 2), tss(0, 2, 2), tss(0, 4, 2),
			tss(0, 5, 2); /* SELECTARG1 TEXTURE */
		quad(10, 10, 20, 20, 0.5f, 0xFFFFFFFFu);
		call(g_dev, D_SetTexture, 2, 0, 0);
	}
	/*
	 * the back buffer: the world stretched, Z off, MODULATE2X with 0x808080
	 */
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	call(g_dev, D_SetTexture, 2, 0, g_world);
	tss(0, 1, 5), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 5), tss(0, 5, 2),
		tss(0, 6, 0);
	rs(7, 0), rs(15, 1), rs(25, 8), rs(24, 0x60); /* alpha test ALWAYS */
	quad(-0.5f, -0.5f, 639.5f, 479.5f, 0.0f, 0x80808080u);
	if (what == F_NOSTRETCH) {
		call(g_dev, D_SetTexture, 2, 0, 0);
		quad(10, 10, 20, 20, 0.0f, 0xFFFFFFFFu);
		call(g_dev, D_SetTexture, 2, 0, g_world);
	}
	/*
	 * the menus: pushed with their depth; the world's quad at alpha 0, Z
	 * off; then Z on and the menus at z = 0
	 */
	call(g_dev, D_SetRenderTarget, 2, g_menus_s, g_menus_z);
	if (what == F_CLEAR)
		call(g_dev, D_Clear, 6, 0, 0, 1, 0x00000000u, fbits(1.0f), 0);
	quad(-0.5f, -0.5f, 511.5f, 383.5f, 0.0f, 0x00808080u);
	call(g_dev, D_SetTexture, 2, 0, 0);
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	rs(7, 1);
	rs(14, 1);
	rs(23, 4);
	rs(25, 5);
	rs(24, 0); /* alpha test GREATER 0 */
	rs(27, 1);
	rs(19, 5);
	rs(20, 6);
	g_menus_first = g_nsub;
	quad(100, 100, 200, 150, what == F_DEPTH ? 0.5f : 0.0f, 0xC0808080u);
	for (int k = 0; k < extra; ++k)
		quad(110.0f + 10.0f * (float)k, 105, 210.0f + 10.0f * (float)k,
		     155, 0.0f, 0xC0808080u);
	if (what == F_DEPTH2)
		quad(100, 160, 200, 170, 0.5f, 0xC0808080u);
	rs(20, 2);
	quad(120, 160, 220, 200, 0.0f, 0x60808080u);
	if (what == F_DESTALPHA) {
		rs(19, 7);
		quad(10, 10, 50, 50, 0.0f, 0x60808080u);
		rs(19, 5);
	}
	if (what == F_ERASE) {
		rs(19, 1);
		rs(20, 6);
		quad(10, 10, 50, 50, 0.0f, 0xC0808080u);
		rs(19, 5);
		rs(20, 2);
	}
	if (what == F_ALPHA0) {
		rs(27, 0);
		rs(15, 0);
		quad(10, 10, 50, 50, 0.0f, 0x00808080u);
		rs(15, 1);
	}
	/*
	 * popped: the composite, SELECTARG1 TEXTURE, alpha test GREATER 0, no
	 * blend, Z off
	 */
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	call(g_dev, D_SetTexture, 2, 0, g_menus);
	tss(0, 1, 2);
	tss(0, 2, 2);
	tss(0, 4, 2);
	tss(0, 5, 2);
	rs(27, what == F_COMPOSITE), rs(19, 5), rs(20, 6), rs(7, 0), rs(15, 1),
		rs(25, 5), rs(24, 0);
	quad(0, 0, 640, 480, 1.0f, 0x80808080u);
	/* (as f_1000a3b0: the menus' texture left bound) */
	if (what == F_FADE)
		fade(0x40000000u);
	if (what == F_LOCK) {
		uint32_t lr = galloc(8);

		call(g_menus_s, S_LockRect, 3, lr, 0, 0x10 /* READONLY */);
		call(g_menus_s, S_UnlockRect, 0);
	}
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
}

static void frame(int what)
{
	frame_x(what, 0);
}

/*
 * the frame's record: draws into each GfxTex, the depth the menus' draws were
 * given, whether the menus' target was ever bound or sampled
 */
struct Seen {
	int bb_draws, menus_draws, world_draws, menus_bound, menus_sampled,
		ui_depth_null, ui_depth_set, clears;
};

static struct Seen seen(void)
{
	struct Seen s;

	memset(&s, 0, sizeof(s));
	for (int i = 0; i < g_nrec; ++i) {
		const struct Rec *r = &g_rec[i];

		if (r->clear) {
			s.clears++;
			continue;
		}
		s.bb_draws += r->color == g_bb_gpu;
		s.menus_draws += r->color == g_menus_gpu;
		s.world_draws += r->color == g_world_gpu;
		s.menus_bound |= r->color == g_menus_gpu;
		s.menus_sampled += r->tex0 == g_menus_gpu;
		if (r->color == g_menus_gpu ||
		    (r->color == g_bb_gpu && r->zenable))
			r->depth ? s.ui_depth_set++ : s.ui_depth_null++;
	}
	return s;
}

/* --- FFXI_UI_BATCH: the interface's quads as batches --- */
static uint32_t g_ta, g_tb, g_ttall, g_tc, g_rt1_s, g_rt2_s;
static struct GfxTex *g_ta_gpu, *g_tc_gpu;
static float g_rhw[4] = { 1, 1, 1, 1 }; /* sprite()'s vertices' rhw */
static int
	/* (ub_frame) quads that cannot join a batch, beyond its first four */
	g_alone;

static uint32_t new_texture(uint32_t w, uint32_t h, struct GfxTex **gpu)
{
	call(g_dev, D_CreateTexture, 7, w, h, 1, 0, 21 /* A8R8G8B8 */,
	     1 /* MANAGED */, g_out);
	if (gpu)
		*gpu = g_made[g_texes - 1];
	return rd32(g_out);
}

static void viewport(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	uint32_t vp = galloc(24);
	uint32_t v[6] = { x, y, w, h, fbits(0.0f), fbits(1.0f) };

	for (int i = 0; i < 6; ++i)
		wr32(vp + 4u * (uint32_t)i, v[i]);
	call(g_dev, D_SetViewport, 1, vp);
}

/*
 * FFXI's sprite quad (f_1011fe10 and f_10120790): its texture, ADDRESSU/V WRAP,
 * blend on with BLENDOP ADD and the shape's SRCBLEND/DESTBLEND, the strip of
 * four XYZRHW DIFFUSE TEX1 vertices; then blend off, BLENDOP ADD and ADDRESSU/V
 * CLAMP again, as the game leaves them between quads
 */
static void sprite(uint32_t tex, float x, float y, uint32_t c, float v0,
		   float v1, uint32_t src, uint32_t dst)
{
	call(g_dev, D_SetTexture, 2, 0, tex);
	tss(0, 13, 1);
	tss(0, 14, 1);
	rs(27, 1);
	rs(171, 1);
	rs(19, src);
	rs(20, dst);
	struct UiVert q[4] = { { x, y, 0, g_rhw[0], c, 0, v0 },
			       { x + 16, y, 0, g_rhw[1], c, 1, v0 },
			       { x, y + 12, 0, g_rhw[2], c, 0, v1 },
			       { x + 16, y + 12, 0, g_rhw[3], c, 1, v1 } };
	put_verts(q, sizeof(q));
	call(g_dev, D_SetVertexShader, 1, 0x144);
	call(g_dev, D_DrawPrimitiveUP, 4, 5, 2, g_vb,
	     (uint32_t)sizeof(struct UiVert));
	rs(27, 0);
	rs(171, 1);
	tss(0, 13, 3);
	tss(0, 14, 3);
}

/*
 * a nameplate's glyph (f_10086210): ALPHAREF 0x60 and blend on for it, ALPHAREF
 * 0 after
 */
static void glyph(uint32_t tex, float x, uint32_t c)
{
	call(g_dev, D_SetTexture, 2, 0, tex);
	rs(24, 0x60);
	rs(27, 1);
	struct UiVert q[4] = { { x, 300, 0, 1, c, 0, 0 },
			       { x + 8, 300, 0, 1, c, 0.1f, 0 },
			       { x, 316, 0, 1, c, 0, 0.1f },
			       { x + 8, 316, 0, 1, c, 0.1f, 0.1f } };
	put_verts(q, sizeof(q));
	call(g_dev, D_SetVertexShader, 1, 0x144);
	call(g_dev, D_DrawPrimitiveUP, 4, 5, 2, g_vb,
	     (uint32_t)sizeof(struct UiVert));
	rs(24, 0);
}

static void two(float *x, float y) /* two quads of g_ta, SRCALPHA/INVSRCALPHA */
{
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, *x += 20, y, 0xFFFFFFFFu, 0, 0.5f, 5, 6);
}

/*
 * ub_frame's boundaries one by one: each state the key holds alone, the calls
 * that send a batch out, and what keeps a quad out of every batch
 */
static void ub_frame_more(float *x)
{
	brk(); /* a stage state alone (ALPHAARG2) */
	two(x, 180);
	tss(0, 6, 1);
	brk();
	two(x, 180);
	tss(0, 6, 0);
	{
		/* the texture matrix alone (D3DTS_TEXTURE0) */
		uint32_t m = galloc(64);

		for (int i = 0; i < 16; ++i)
			wr32(m + 4u * (uint32_t)i, fbits(i % 5 ? 0.0f : 0.5f));
		call(g_dev, D_SetTransform, 2, 16, m);
		brk();
		two(x, 190);
		for (int i = 0; i < 16; ++i)
			wr32(m + 4u * (uint32_t)i, fbits(i % 5 ? 0.0f : 1.0f));
		call(g_dev, D_SetTransform, 2, 16, m);
		brk();
		two(x, 190);
	}
	rs(24, 0x40); /* ALPHAREF alone */
	brk();
	two(x, 200);
	rs(24, 0x60);
	brk();
	two(x, 200);
	rs(24, 0);
	brk(); /* SRCBLEND alone (ONE, then SRCALPHA) */
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, *x += 20, 210, 0xFFFFFFFFu, 0, 0.5f, 2, 6);
	brk();
	two(x, 210);
	/*
	 * a disabled stage's texture and state: not read, so the quads still
	 * join
	 */
	call(g_dev, D_SetTexture, 2, 1, g_tb);
	tss(1, 2, 3);
	two(x, 210);
	/*
	 * ... and that stage enabled (MODULATE): read, so a batch of their own.
	 */
	tss(1, 1, 4);
	brk();
	two(x, 210);
	tss(1, 1, 1);
	call(g_dev, D_SetTexture, 2, 1, 0);
	tss(1, 2, 2);
	/*
	 * another rhw (one for each quad's four vertices): a batch of its own
	 */
	brk();
	g_rhw[0] = g_rhw[1] = g_rhw[2] = g_rhw[3] = 0.5f;
	two(x, 220);
	brk(); /* rhw that differ in one quad: alone */
	g_rhw[2] = g_rhw[3] = 1.0f;
	sprite(g_ta, *x += 20, 220, 0xFFFFFFFFu, 0, 0.5f, 5, 6);
	g_alone++;
	g_rhw[0] = g_rhw[1] = 1.0f;
	brk();
	two(x, 220);
	rs(8, 2); /* FILLMODE WIREFRAME: alone */
	brk();
	sprite(g_ta, *x += 20, 230, 0xFFFFFFFFu, 0, 0.5f, 5, 6);
	g_alone++;
	brk();
	sprite(g_ta, *x += 20, 230, 0xFFFFFFFFu, 0, 0.5f, 5, 6);
	g_alone++;
	rs(8, 3);
	brk(); /* a Clear (the back buffer's depth) */
	two(x, 240);
	call(g_dev, D_Clear, 6, 0, 0, 2, 0, fbits(1.0f), 0);
	brk();
	two(x, 240);
	call(g_dev, D_CopyRects, 5, g_rt1_s, 0, 0, g_rt2_s,
	     0); /* a copy between two render targets (no upload) */
	brk();
	two(x, 250);
	call(g_dev, D_SetRenderTarget, 2, g_world_s,
	     g_world_z); /* another target and back */
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
	brk();
	two(x, 250);
	call(g_ta, T_SetLOD, 1, 0); /* the texture's LOD */
	brk();
	two(x, 260);
	{
		uint32_t vp[6], gvp[6]; /* the scene renderer's batch */

		d3d8_world_begin(vp, gvp);
	}
	brk();
	two(x, 260);
}

/*
 * A frame of the interface on the back buffer, FFXI's state flipped between
 * each pair of quads; brk() before each quad that must start a draw of its own
 * when they are batched
 */
static void ub_frame(void)
{
	g_nrec = 0;
	g_vused = 0;
	g_nsub = 0;
	g_nrun = 0;
	g_alone = 0;
	g_vb = galloc(4 * sizeof(struct UiVert));
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
	tss(0, 1, 4), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 4), tss(0, 5, 2),
		tss(0, 6, 0); /* MODULATE TEXTURE DIFFUSE */
	rs(7, 0), rs(15, 1), rs(25, 5),
		rs(24, 0); /* Z off, alpha test GREATER 0 */
	float x = 0;

	brk(); /* a window's pieces from one sheet, SRCALPHA/INVSRCALPHA */
	for (int k = 0; k < 5; ++k)
		sprite(g_ta, x += 20, 20, 0xFFFFFFFFu - (uint32_t)k, 0, 0.5f, 5,
		       6);
	brk(); /* the blend: SRCALPHA/ONE */
	for (int k = 0; k < 3; ++k)
		sprite(g_ta, x += 20, 40, 0xFF808080u + (uint32_t)k, 0, 0.5f, 5,
		       2);
	brk(); /* the texture */
	for (int k = 0; k < 2; ++k)
		sprite(g_tb, x += 20, 60, 0xFF808080u, 0, 1, 5, 2);
	viewport(20, 356, 458, 99); /* the chat log's window: its clip */
	brk();
	for (int k = 0; k < 2; ++k)
		sprite(g_tb, 30.0f + 20.0f * (float)k, 360, 0xFF808080u, 0, 1,
		       5, 2);
	viewport(0, 0, 640, 480);
	brk(); /* the tall font sheet (1024 x 2048): its top half */
	for (int k = 0; k < 2; ++k)
		sprite(g_ttall, x += 20, 80, 0xFFFFFFFFu, 0.0f, 0.25f, 2, 2);
	brk(); /* its bottom half: a draw of its own */
	for (int k = 0; k < 2; ++k)
		sprite(g_ttall, x += 20, 80, 0xFFFFFFFFu, 0.6f, 0.9f, 2, 2);
	/* both halves: no batch (a draw the back end leaves out, as one) */
	brk();
	sprite(g_ttall, x += 20, 80, 0xFFFFFFFFu, 0.4f, 0.6f, 2, 2);
	brk(); /* the top again */
	sprite(g_ttall, x += 20, 80, 0xFFFFFFFFu, 0.1f, 0.2f, 2, 2);
	brk();
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, x += 20, 100, 0xFF808080u, 0, 0.5f, 5, 2);
	{
		/*
		 * a lock of another texture between two quads of the same
		 * state: they must not join
		 */
		uint32_t lr = galloc(8);

		call(g_tb, T_LockRect, 4, 0, lr, 0, 0);
		call(g_tb, T_UnlockRect, 1, 0);
	}
	brk();
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, x += 20, 100, 0xFF808080u, 0, 0.5f, 5, 2);
	brk(); /* a nameplate: ALPHAREF 0x60 and 0 between glyphs */
	for (int k = 0; k < 4; ++k)
		glyph(g_tb, 300.0f + 8.0f * (float)k, 0xFFE0E0FFu);
	brk(); /* untextured */
	for (int k = 0; k < 3; ++k)
		sprite(0, x += 20, 120, 0x80000000u, 0, 1, 5, 6);
	brk(); /* a render target's texture (the world's): never batched */
	sprite(g_world, 100, 200, 0xFFFFFFFFu, 0, 1, 5, 6);
	brk();
	sprite(g_world, 120, 200, 0xFFFFFFFFu, 0, 1, 5, 6);
	brk(); /* a texture freed while its quads wait: they go out first */
	for (int k = 0; k < 2; ++k)
		sprite(g_tc, x += 20, 140, 0xFFFFFFFFu, 0, 1, 5, 6);
	call(g_dev, D_SetTexture, 2, 0, 0);
	call(g_tc, U_Release, 0);
	brk();
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, x += 20, 140, 0xFFFFFFFFu, 0, 1, 5, 6);
	brk(); /* FFXI's fade (FVF 0x44): its own draw */
	fade(0x20000000u);
	brk();
	tss(0, 1, 4), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 4), tss(0, 5, 2),
		tss(0, 6, 0);
	for (int k = 0; k < 2; ++k)
		sprite(g_ta, x += 20, 160, 0xFFFFFFFFu, 0, 0.5f, 5, 2);
	ub_frame_more(&x);
	/*
	 * more quads in one state than a batch holds (d3d8.c's UB_QUADS, 128)
	 */
	brk();
	for (int k = 0; k < 130; ++k) {
		if (k == 128)
			brk();
		sprite(g_tb, (float)(k % 40) * 16.0f,
		       200.0f + (float)(k / 40) * 12.0f, 0xFFFFFFFFu, 0, 1, 5,
		       6);
	}
	brk();
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
}

/*
 * the strip one draw of submissions a .. b-1 should be: each's vertices, the
 * ones after the first joined by the last vertex before them and their own
 * first again (one submission: its vertices)
 */
static uint32_t strip_of(int a, int b, uint8_t *out)
{
	uint32_t n = 0;

	for (int i = a; i < b; ++i) {
		if (i > a) {
			memcpy(out + n, out + n - 28, 28);
			n += 28;
			memcpy(out + n, g_sub[i], 28);
			n += 28;
		}
		memcpy(out + n, g_sub[i], g_subn[i]);
		n += g_subn[i];
	}
	return n;
}

/*
 * the frame's draws against what the submissions should give: batched, a draw
 * per brk() run; else a draw each
 */
static void ub_check_draws(const char *what, int batched)
{
	int expect = batched ? g_nrun - 1 : g_nsub, draws = 0, at = 0;

	for (int i = 0; i < g_nrec; ++i)
		draws += !g_rec[i].clear;
	CHECK(draws == expect, "%s: %d draws given, %d expected", what, draws,
	      expect);
	for (int r = 0; r < expect && at < g_nrec; ++r, ++at) {
		while (at < g_nrec && g_rec[at].clear)
			++at;
		int a = batched ? g_run[r] : r,
		    b = batched ? g_run[r + 1] : r + 1;
		static uint8_t want[256 * 168];
		uint32_t n = strip_of(a, b, want), stride = g_subn[a] / 4;
		const struct Rec *d = &g_rec[at];

		CHECK(d->prim == 5 && d->stride == stride &&
			      d->count == n / stride - 2,
		      "%s: draw %d (submissions %d-%d): prim %u stride %u count %u, expected 5, %u, %u",
		      what, r, a, b - 1, d->prim, d->stride, d->count, stride,
		      n / stride - 2);
		CHECK(d->bytes == n && !memcmp(g_vpool + d->at, want, n),
		      "%s: draw %d (submissions %d-%d): its vertices (%u bytes, %u expected)%s",
		      what, r, a, b - 1, d->bytes, n,
		      d->bytes == n ? " differ" : "");
	}
}

static struct D3d8UiBatchCounts ub_counts(void)
{
	struct D3d8UiBatchCounts c;

	d3d8_ui_batch_counts(&c);
	return c;
}

static void hook_quad(void)
{
	sprite(g_ta, 600, 460, 0xFFFFFFFFu, 0, 0.5f, 5, 6);
}

/*
 * FFXI_UI_BATCH=1: one strip a run of quads in one state, in their order; =0:
 * one draw a quad, as before
 */
static void ub_checks(int batched)
{
	g_ta = new_texture(256, 256, &g_ta_gpu);
	g_tb = new_texture(64, 64, NULL);
	g_ttall = new_texture(1024, 2048, NULL);
	g_tc = new_texture(32, 32, &g_tc_gpu);
	/* two render targets to copy between */
	for (int i = 0; i < 2; ++i) {
		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 1 /* RENDERTARGET */,
		     21, 0, g_out);
		call(rd32(g_out), T_GetSurfaceLevel, 2, 0, g_out);
		*(i ? &g_rt2_s : &g_rt1_s) = rd32(g_out);
	}
	struct D3d8UiBatchCounts was = ub_counts();

	CHECK(was.on == batched, "FFXI_UI_BATCH: on %d, expected %d", was.on,
	      batched);
	ub_frame();
	struct D3d8UiBatchCounts c = ub_counts();

	ub_check_draws("the interface's frame", batched);
	CHECK(g_dead_draws == 0, "%d draws given a texture after it was freed",
	      g_dead_draws);
	int tc_draws = 0;

	for (int i = 0; i < g_nrec; ++i)
		tc_draws += g_rec[i].tex0 == g_tc_gpu;
	CHECK(tc_draws == (batched ? 1 : 2),
	      "the freed texture's quads: %d draws", tc_draws);
	if (batched) {
		/*
		 * the quads that could join: all but the two halves', the
		 * world's two, the fade and g_alone
		 */
		uint32_t quads = (uint32_t)(g_nsub - 4 - g_alone),
			 runs = (uint32_t)(g_nrun - 1 - 4 - g_alone), f = 0;
		for (int k = 0; k < D3D8_UB_REASONS; ++k)
			f += c.flushes[k] - was.flushes[k];
		CHECK(c.quads - was.quads == quads &&
			      c.joined - was.joined == quads - runs &&
			      c.draws - was.draws == runs && f == runs,
		      "counts: quads %u (%u), joined %u (%u), draws %u (%u), flushes %u",
		      c.quads - was.quads, quads, c.joined - was.joined,
		      quads - runs, c.draws - was.draws, runs, f);
		CHECK(c.flushes[D3D8_UB_LOCK] - was.flushes[D3D8_UB_LOCK] ==
				      1 &&
			      c.flushes[D3D8_UB_FREE] -
					      was.flushes[D3D8_UB_FREE] ==
				      1 &&
			      c.flushes[D3D8_UB_VIEWPORT] -
					      was.flushes[D3D8_UB_VIEWPORT] ==
				      1 &&
			      c.flushes[D3D8_UB_PRESENT] -
					      was.flushes[D3D8_UB_PRESENT] ==
				      1 &&
			      c.flushes[D3D8_UB_FULL] -
					      was.flushes[D3D8_UB_FULL] ==
				      1 &&
			      c.longest == 128,
		      "flushes: lock %u, free %u, viewport %u, present %u, full %u; longest %u",
		      c.flushes[D3D8_UB_LOCK] - was.flushes[D3D8_UB_LOCK],
		      c.flushes[D3D8_UB_FREE] - was.flushes[D3D8_UB_FREE],
		      c.flushes[D3D8_UB_VIEWPORT] -
			      was.flushes[D3D8_UB_VIEWPORT],
		      c.flushes[D3D8_UB_PRESENT] - was.flushes[D3D8_UB_PRESENT],
		      c.flushes[D3D8_UB_FULL] - was.flushes[D3D8_UB_FULL],
		      c.longest);
	} else
		CHECK(c.quads == was.quads && c.draws == was.draws,
		      "FFXI_UI_BATCH=0: nothing batched");
	/*
	 * a quad the present hook draws: given before the frame is presented,
	 * not left for the next
	 */
	g_nrec = 0;
	d3d8_set_present_hook(hook_quad);
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
	d3d8_set_present_hook(NULL);
	CHECK(g_nrec == 1 && !g_rec[0].clear && g_rec[0].tex0 == g_ta_gpu,
	      "the present hook's quad: %d draws given by Present", g_nrec);
	printf("wii_d3d8ui_test: FFXI_UI_BATCH=%d: the interface's frame, %d quads in %d draws\n",
	       batched, g_nsub, batched ? g_nrun - 1 : g_nsub);
}

/*
 * FFXI's frame with four more menus' quads in the state of their first: under
 * FFXI_UI_BATCH they join it, into the menus' target or (FFXI_UI_DIRECT) the
 * back buffer; the first quad and the composite (render targets' textures)
 * never do
 */
static void ub_menus(int batched, int direct)
{
	frame_x(F_PLAIN, 4);
	struct Seen s = seen();
	int menus =
		direct ? s.bb_draws - 1 - (direct == 2) :
			 s.menus_draws -
				 1; /* (less the stretch, or the first quad) */
	CHECK(menus == (batched ? 2 : 6),
	      "the menus' quads with four more in one state: %d draws", menus);
	static uint8_t want[6 * 168];
	uint32_t n = strip_of(g_menus_first, g_menus_first + (batched ? 5 : 1),
			      want);
	int found = 0;

	for (int i = 0; i < g_nrec; ++i)
		found += !g_rec[i].clear && g_rec[i].bytes == n &&
			 !memcmp(g_vpool + g_rec[i].at, want, n);
	CHECK(found == 1, "the menus' first quad %s: found %d",
	      batched ? "and the four after it, one strip" : "alone", found);
}

/*
 * --- the characters' native tag (host/gxchars.c) ------------------------- A
 * draw of a tagged mesh's index buffer from its pass's vertex buffer is given
 * to the back end with the tag's arrays (GfxDraw.native), the buffer hook hears
 * its buffers' writes and releases, and a fading character drawn so into its
 * scratch target has the composite scissored to its arrays' box, not to what
 * its vertex buffer holds (a pose from before, or another mesh's: FFXI's
 * skinned buffers come from a pool)
 */
static uint32_t g_hooked, g_hook_iface;
static void native_hook(uint32_t iface)
{
	g_hooked++;
	g_hook_iface = iface;
}
static void native_release(void *l)
{
	(void)l;
}
static void native_written(const void *p, uint32_t b)
{
	(void)p;
	(void)b;
}
static const struct D3d8NativeBackend g_native_be = { native_release,
						      native_written, NULL,
						      NULL, NULL };

/*
 * --- the characters' runtime's front (d3d8_chars_group): a stage B group's way
 * on its segment holding the group's tag and its record's handle, a hit handed
 * to the back end's run with the instance, the pass, the ZBIAS, the light set's
 * key and the group's own values as build_draw makes them, its counts noted as
 * the whole path's; a miss the whole path's, a capture armed, the way bound;
 * the segment open across the walk's own setters, closed by a game's call; the
 * read set's id against every field (the fuzz); the dry check of every hit (the
 * whole path's packet and books against the hit's); the mutations. The back end
 * stood in for: its records (the whole path's packet's head and key, kept at a
 * capture), its light sets (by the key the front gave at the whole path's
 * group), its run (recorded) ---
 */
struct HcRec {
	struct Z4Head head;
	uint64_t key;
	uint16_t zslot;
};
static struct ZpTab g_hc_tab;
static struct HcRec g_hc_rec[32];
static int g_hc_nrec;
static uint32_t g_hc_epoch;
static uint64_t g_hc_set_key[32], g_hc_set_val[32], g_hc_set_diff, g_hc_set_cmp;
static int g_hc_nsets;
/*
 * the light inputs of the whole path's packet (the lights as fill_lights gave
 * them, the material, the ambient): what a set is made of
 */
static uint64_t hc_set_val(const struct GfxDraw *d)
{
	struct Z4Hash h = { 3u, 4u };

	z4h_put(&h, d->u.light,
		sizeof(d->u.light[0]) * (d->vs.nlights < GFX_NLIGHTS ?
						 d->vs.nlights :
						 GFX_NLIGHTS));
	z4h_put(&h, d->u.mat_d, 16), z4h_put(&h, d->u.mat_a, 16),
		z4h_put(&h, d->u.ambient, 16);
	return z4h_done(&h);
}
static int g_hc_pend, g_hc_pend_cap, g_hc_pend_cmp, g_hc_runs, g_hc_exits,
	g_hc_dry, g_hc_open, g_hc_refuse, g_hc_tag_bad;
static uint64_t g_hc_pend_lkey;
static const struct HcRec *g_hc_old;
static uint32_t g_hc_took_slot, g_hc_took_gen;
static struct D3d8CpktIn g_hc_last;
static uint64_t hc_key_of(const struct GfxDraw *d)
{
	struct Z4Hash h = { 1u, 2u };

	z4h_put(&h, &d->vs, sizeof(d->vs)), z4h_put(&h, &d->fs, sizeof(d->fs)),
		z4h_put(&h, &d->pipe, sizeof(d->pipe));
	z4h_put(&h, &d->depth, sizeof(d->depth));
	for (int i = 0; i < 4; ++i)
		z4h_ptr(&h, d->tex[i]);
	z4h_u32(&h, d->cull);
	z4h_u32(&h, (uint32_t)d->zbias);
	return z4h_done(&h);
}
static int hc_set_half(uint64_t k)
{
	for (int i = 0; i < g_hc_nsets; ++i)
		if (g_hc_set_key[i] == k)
			return 0;
	return -1;
}
static int hc_head(void *rec, struct GfxDraw *hd)
{
	z4_head_to(hd, &((struct HcRec *)rec)->head);
	return 1;
}
static int hc_run(const struct GfxNative *g, void *rec,
		  const struct D3d8CpktIn *in)
{
	(void)g;
	(void)rec;
	g_hc_last = *in;
	if (in->dry) {
		g_hc_dry++;
		g_hc_open = 0;
		return 0;
	}
	if (g_hc_refuse) {
		g_hc_open = 0;
		return 0;
	}
	g_hc_runs++;
	g_hc_open = 1;
	return 1;
}
static void hc_arm(uint64_t lkey, int cap, int cmp, void *old)
{
	g_hc_pend = 1, g_hc_pend_cap = cap, g_hc_pend_cmp = cmp,
	g_hc_pend_lkey = lkey, g_hc_old = (const struct HcRec *)old;
	g_hc_took_slot = g_hc_took_gen = 0;
}
static unsigned int
	/*
	 * (the back end's refusal given to the front: D3D8_CPKT_TOOK_OWN or
	 * _ROOM, no record)
	 */
	g_hc_took_force;
static uint32_t hc_taken(uint32_t *gen, unsigned int *why)
{
	if (g_hc_took_force) {
		g_hc_pend = 0, g_hc_took_slot = 0, *gen = 0,
		*why = g_hc_took_force;
		return 0;
	}
	g_hc_pend = 0;
	*gen = g_hc_took_gen, *why = D3D8_CPKT_TOOK_NONE;
	const uint32_t s = g_hc_took_slot;

	g_hc_took_slot = 0;
	return s;
}
static void hc_exit(unsigned int cause)
{
	(void)cause;
	g_hc_exits++;
	g_hc_open = 0;
}
/*
 * the whole path's group reaching the back end (gfx_draw, wrapped): the set
 * kept under the front's key, a capture's record made (its key the packet's: a
 * record of that key shared), the tag's test of a way's old record against the
 * whole path's key
 */
static void hc_scene_draw(const struct GfxDraw *d)
{
	if (!g_hc_pend || !d->native || !d->native->nops)
		return;
	if (g_hc_pend_lkey && hc_set_half(g_hc_pend_lkey) < 0 &&
	    g_hc_nsets < 32) {
		g_hc_set_key[g_hc_nsets] = g_hc_pend_lkey;
		g_hc_set_val[g_hc_nsets++] = hc_set_val(d);
	} else if (g_hc_pend_lkey && g_hc_pend_cmp) {
		/* The device's mode 2: begin's set against the kept. */
		for (int i = 0; i < g_hc_nsets; ++i) {
			if (g_hc_set_key[i] == g_hc_pend_lkey) {
				g_hc_set_cmp++;
				g_hc_set_diff += g_hc_set_val[i] !=
						 hc_set_val(d);
			}
		}
	}
	const uint64_t key = hc_key_of(d);

	if (g_hc_old && g_hc_old->key != key)
		g_hc_tag_bad++;
	if (!g_hc_pend_cap)
		return;
	struct HcRec *r = NULL;

	for (int i = 0; i < g_hc_nrec && !r; ++i)
		if (g_hc_rec[i].key == key)
			r = &g_hc_rec[i];
	if (!r && g_hc_nrec < 32)
		r = &g_hc_rec[g_hc_nrec++], z4_head_of(&r->head, d),
		r->key = key;
	if (!r)
		return;
	g_hc_took_slot = zp_ref(&g_hc_tab, &r->zslot, r),
	g_hc_took_gen = zp_handle(&g_hc_tab, g_hc_took_slot).gen;
}
static struct D3d8CpktFns g_hc_fns = { &g_hc_tab, &g_hc_epoch, hc_set_half,
				       hc_head,	  hc_run,      hc_arm,
				       hc_taken,  hc_exit,     NULL };

/*
 * a game's call that moves no state (LASTPIXEL set to its own value through the
 * thunk): the exit hook's
 */
static void game_call(void)
{
	uint32_t v = 0;

	d3d8_get_render_state(16, &v);
	rs(16, v);
}
/*
 * the front's: a hit after the scene's end (its notes scene_note's late counts,
 * the dry check's books the whole path's; the late counts left out found by
 * it); a first sight that finds every way used this frame takes none (nothing
 * armed), the next frame the least recently used; the negative marks' backoff
 * (the group's own state 32 frames, then 64; room 8)
 */
static void present_n(int n)
{
	for (int k = 0; k < n; ++k)
		call(g_dev, D_Present, 4, 0, 0, 0, 0);
}
static void cpkt_round2_checks(struct GfxNative *grp, void **ways)
{
	struct D3d8CpktFront f0, f1;
	static const uint32_t view[16] = {
		0x3F800000u, 0,		  0,	       0,
		0,	     0x3F800000u, 0,	       0,
		0,	     0,		  0x3F800000u, 0,
		0x3F800000u, 0x40000000u, 0x40400000u, 0x3F800000u
	};
	uint32_t keep[16];

	d3d8_host_get_transform(2, keep);
	/*
	 * A view with a translation: the effects' end of the scene needs one.
	 */
	d3d8_host_transform(2, view);
	d3d8_cpkt_hook(&g_hc_fns, 1, 0, 0);
	game_call();
	(void)d3d8_chars_group(grp, 2, 12, ways);
	(void)d3d8_chars_group(
		grp, 2, 12,
		/* (the set of the new view kept, the way bound) */ ways);
	present_n(1);
	d3d8_cpkt_stats(&f0);
	(void)d3d8_chars_group(
		grp, 2, 12,
		/* (the frame's first: a hit, the scene's draws counted) */
		ways);
	/*
	 * the effects: blended, writing no depth, unfogged, under a view with a
	 * translation: scene_note ends the scene ("effects")
	 */
	uint32_t sb = 0, db = 0;

	d3d8_get_render_state(19, &sb);
	d3d8_get_render_state(20, &db);
	d3d8_host_rs(27, 1), d3d8_host_rs(19, 5), d3d8_host_rs(20, 6),
		d3d8_host_rs(14, 0), d3d8_host_rs(28, 0);
	(void)d3d8_native_group(grp, 2, 12);
	d3d8_host_rs(27, 0), d3d8_host_rs(19, sb), d3d8_host_rs(20, db),
		d3d8_host_rs(14, 1), d3d8_host_rs(28, 1);
	game_call();
	struct D3d8CpktFront f2;

	d3d8_cpkt_stats(&f2);
	(void)d3d8_chars_group(
		grp, 2, 12,
		ways); /* (after the scene's end: a hit, its notes late) */
	d3d8_cpkt_stats(&f1);
	printf("cpkt: after the scene's end: hits %llu, late %llu, misses %llu (scene %llu), dry compared %llu, different %llu%s%s\n",
	       (unsigned long long)(f1.hits - f2.hits),
	       (unsigned long long)(f1.late_hits - f2.late_hits),
	       (unsigned long long)(f1.misses - f2.misses),
	       (unsigned long long)(f1.miss[7] - f2.miss[7]),
	       (unsigned long long)(f1.dry_compared - f2.dry_compared),
	       (unsigned long long)(f1.dry_different - f2.dry_different),
	       f1.dry_first[0] ? ": " : "", f1.dry_first);
	CHECK(f1.dry_compared == f2.dry_compared + 1 &&
		      f1.dry_different == f0.dry_different &&
		      f1.late_hits == f2.late_hits + 1 &&
		      f1.miss[7] == f2.miss[7],
	      "cpkt: a group after the scene's end a hit, its notes late as scene_note's (the dry check's books the whole path's)");
	/* its mutation: the late counts left out, found by the dry check */
	d3d8_cpkt_test_mutation(256u);
	present_n(1);
	(void)d3d8_chars_group(grp, 2, 12, ways);
	d3d8_host_rs(27, 1), d3d8_host_rs(19, 5), d3d8_host_rs(20, 6),
		d3d8_host_rs(14, 0), d3d8_host_rs(28, 0);
	(void)d3d8_native_group(grp, 2, 12);
	d3d8_host_rs(27, 0), d3d8_host_rs(19, sb), d3d8_host_rs(20, db),
		d3d8_host_rs(14, 1), d3d8_host_rs(28, 1);
	game_call();
	d3d8_cpkt_stats(&f0);
	(void)d3d8_chars_group(grp, 2, 12, ways);
	d3d8_cpkt_stats(&f1);
	d3d8_cpkt_test_mutation(0);
	CHECK(f1.dry_different > f0.dry_different,
	      "cpkt: the mutation (a late hit's counts left out) found by the dry check (%llu)",
	      (unsigned long long)(f1.dry_different - f0.dry_different));
	for (unsigned int k = 0; d3d8_cpkt_scene_name(k); ++k)
		if (f1.scene_why[k])
			printf("  (the scene's misses so far: %s %llu)\n",
			       d3d8_cpkt_scene_name(k),
			       (unsigned long long)f1.scene_why[k]);
	/*
	 * the frame's first counted draw an effects' group of two draws
	 * (blended, writing no depth, unfogged, the view translated): the whole
	 * path's first scene_note counts it, its second ends the scene
	 * ("effects"); the hit's check, asked with the scene not moving, must
	 * ask the moving scene's ends too (a scene miss), else its second apply
	 * does nothing and the scene stays open (the dry check's books differ)
	 */
	{
		d3d8_host_rs(27, 1), d3d8_host_rs(19, 5), d3d8_host_rs(20, 6),
			d3d8_host_rs(14, 0), d3d8_host_rs(28, 0);
		present_n(1);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		(void)d3d8_chars_group(
			grp, 2, 12,
			/* (its way bound under the effects' state) */ ways);
		present_n(1);
		struct D3d8CpktFront e0, e1;

		d3d8_cpkt_stats(&e0);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&e1);
		printf("cpkt: the frame's first an effects' group: hits %llu, scene misses %llu (effects %llu), dry different %llu%s%s\n",
		       (unsigned long long)(e1.hits - e0.hits),
		       (unsigned long long)(e1.miss[7] - e0.miss[7]),
		       (unsigned long long)(e1.scene_why[2] - e0.scene_why[2]),
		       (unsigned long long)(e1.dry_different -
					    e0.dry_different),
		       e1.dry_first[0] ? ": " : "", e1.dry_first);
		CHECK(e1.dry_different == e0.dry_different &&
			      e1.scene_why[2] == e0.scene_why[2] + 1 &&
			      e1.hits == e0.hits &&
			      !strcmp(d3d8_cpkt_scene_name(2), "effects"),
		      "cpkt: the frame's first counted draw an effects' group of two: a scene miss (effects), the whole path's (no difference)");
		d3d8_host_rs(27, 0), d3d8_host_rs(19, sb), d3d8_host_rs(20, db),
			d3d8_host_rs(14, 1), d3d8_host_rs(28, 1);
		game_call();
	}
	d3d8_cpkt_hook(&g_hc_fns, 0, 0, 0);
	present_n(1);
	/*
	 * the ways: four tags of the segment used this frame, a fifth takes
	 * none and arms nothing; the next frame the least recently used
	 */
	{
		uint32_t op1 = d3d8_test_tss(1, 1);

		for (uint32_t k = 0; k < 4; ++k) {
			d3d8_host_tss(
				1, 1,
				/* (stage 1's operation: V, another tag) */
				7 + k);
			(void)d3d8_chars_group(grp, 2, 12, ways);
			(void)d3d8_chars_group(grp, 2, 12, ways);
		}
		present_n(1);
		for (uint32_t k = 0; k < 4; ++k) {
			d3d8_host_tss(1, 1, 7 + k);
			(void)d3d8_chars_group(grp, 2, 12, ways);
		}
		d3d8_cpkt_stats(&f0);
		d3d8_host_tss(1, 1, 12);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.way_kept == f0.way_kept + 1 &&
			      f1.cap_armed == f0.cap_armed &&
			      f1.misses == f0.misses + 1 && f0.hits >= 4,
		      "cpkt: a fifth tag with every way used this frame: no way taken, nothing armed (kept %llu, armed %llu)",
		      (unsigned long long)(f1.way_kept - f0.way_kept),
		      (unsigned long long)(f1.cap_armed - f0.cap_armed));
		present_n(1);
		d3d8_host_tss(1, 1, 8);
		(void)d3d8_chars_group(
			grp, 2, 12,
			ways); /* (three of the four used this frame) */
		d3d8_host_tss(1, 1, 9);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_host_tss(1, 1, 10);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f0);
		d3d8_host_tss(1, 1, 12),
			(void)d3d8_chars_group(grp, 2, 12, ways),
			(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.way_full == f0.way_full + 1 &&
			      f1.bound == f0.bound + 1 &&
			      f1.hits == f0.hits + 1,
		      "cpkt: the next frame the fifth takes the way least recently used (the one not used this frame), then a hit");
		d3d8_host_tss(1, 1, 8), d3d8_cpkt_stats(&f0),
			(void)d3d8_chars_group(grp, 2, 12, ways),
			d3d8_cpkt_stats(&f1);
		CHECK(f1.hits == f0.hits + 1,
		      "cpkt: the ways used this frame kept (a hit)");
		d3d8_host_tss(1, 1, op1);
	}
	/*
	 * the negative marks' backoff: a refusal for the group's own state not
	 * armed again for 32 frames, then (refused again) 64; for room 8
	 */
	{
		uint32_t op1 = d3d8_test_tss(1, 1);

		present_n(1);
		g_hc_took_force = D3D8_CPKT_TOOK_OWN;
		d3d8_host_tss(1, 1, 20);
		d3d8_cpkt_stats(&f0);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		present_n(31);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.neg_made == f0.neg_made + 1 &&
			      f1.neg_skipped == f0.neg_skipped + 1 &&
			      f1.cap_armed == f0.cap_armed + 1,
		      "cpkt: a refusal for the group's own state: not armed again for 32 frames (skipped at 31)");
		present_n(1);
		(void)d3d8_chars_group(
			grp, 2, 12,
			/* (frame 32: armed again, refused again: 64 frames) */
			ways);
		present_n(63);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f0);
		CHECK(f0.neg_made == f1.neg_made + 1 &&
			      f0.neg_skipped == f1.neg_skipped + 1 &&
			      f0.cap_armed == f1.cap_armed + 1,
		      "cpkt: refused again in a row: not armed again for 64 frames (skipped at 63)");
		present_n(1);
		g_hc_took_force = 0;
		(void)d3d8_chars_group(grp, 2, 12, ways);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.cap_armed == f0.cap_armed + 1 &&
			      f1.bound == f0.bound + 1 &&
			      f1.hits == f0.hits + 1,
		      "cpkt: frame 64 armed again, bound, a hit (the marks in a row forgotten)");
		g_hc_took_force = D3D8_CPKT_TOOK_ROOM;
		d3d8_host_tss(1, 1, 21);
		d3d8_cpkt_stats(&f0);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		present_n(7);
		(void)d3d8_chars_group(grp, 2, 12, ways);
		present_n(1);
		g_hc_took_force = 0;
		(void)d3d8_chars_group(grp, 2, 12, ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.neg_room == f0.neg_room + 1 &&
			      f1.neg_skipped == f0.neg_skipped + 1 &&
			      f1.cap_armed == f0.cap_armed + 2 &&
			      f1.bound == f0.bound + 1,
		      "cpkt: a refusal for room: not armed again for 8 frames (skipped at 7, armed at 8)");
		d3d8_host_tss(1, 1, op1);
	}
	d3d8_host_transform(2, keep);
}

static void cpkt_checks(struct GfxNative *grp, uint32_t vb, uint32_t ib)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	zp_tab_init(&g_hc_tab);
	g_hc_nrec = g_hc_nsets = 0,
	g_hc_runs = g_hc_exits = g_hc_dry = g_hc_tag_bad = 0;
	/*
	 * (into the back buffer: no fading actor's rectangle followed there,
	 * the gate the tests above left on for the scratch)
	 */
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
	g_hook_scene_draw = hc_scene_draw;
	d3d8_cpkt_hook(&g_hc_fns, 0, 0, 0);
	/* the group's state: lit by one directional light, the walk's stores */
	{
		uint32_t lw[26];

		memset(lw, 0, sizeof(lw));
		lw[0] = 3, lw[1] = fbits(0.7f), lw[2] = fbits(0.6f),
		lw[3] = fbits(0.5f), lw[16] = fbits(0.3f),
		lw[17] = fbits(-0.4f), lw[18] = fbits(0.86f);
		d3d8_host_light(0, lw);
		d3d8_host_light_enable(0, 1);
		uint32_t mat[17];

		memset(mat, 0, sizeof(mat));
		mat[0] = mat[1] = mat[2] = mat[3] = fbits(1.0f),
		mat[4] = mat[5] = mat[6] = fbits(1.0f);
		d3d8_host_material(mat);
	}
	d3d8_host_rs(137, 1), d3d8_host_rs(139, 0xFF303030u),
		d3d8_host_rs(60, 0x80706050u), d3d8_host_rs(7, 1),
		d3d8_host_rs(14, 1);
	d3d8_host_rs(28, 1), d3d8_host_rs(35, 3), d3d8_host_rs(36, fbits(2.0f)),
		d3d8_host_rs(37, fbits(9.0f)), d3d8_host_rs(34, 0xFF405060u);
	d3d8_host_texture(0, 0), d3d8_host_tss(0, 2, 0), d3d8_host_tss(0, 5, 0),
		d3d8_host_tss(1, 1, 5);
	d3d8_host_vs(0x112), d3d8_host_stream(0, vb, 32),
		d3d8_host_indices(ib, 0);
	void *ways = NULL;
	uint64_t d0, v0, d1, v1;
	struct D3d8CpktFront f0, f1;

	d3d8_cpkt_stats(&f0);
	int at = g_nrec;
	const int r0 = d3d8_chars_group(grp, 2, 12, &ways);

	d3d8_cpkt_stats(&f1);

	CHECK(r0 == 1 && ways && g_nrec == at + 1 && g_rec[at].native == grp &&
		      f1.bound == f0.bound + 1 && g_hc_nrec == 1 &&
		      g_hc_nsets == 1,
	      "cpkt: the first group the whole path's, its record captured, its set kept, the way bound (%d, %d records, bound %llu, %d records, %d sets)",
	      r0, g_nrec - at, (unsigned long long)(f1.bound - f0.bound),
	      g_hc_nrec, g_hc_nsets);
	static struct GfxDraw
		/* (static: a packet is large for a guest thread's stack) */
		whole;
	whole = g_last_draw;
	/*
	 * the same group again: a hit, the back end's run given build_draw's
	 * values; no packet to the back end's gfx_draw; the game's two draws
	 * counted
	 */
	d3d8_draw_counts(&d0, &v0);
	at = g_nrec;
	const int r1 = d3d8_chars_group(grp, 2, 12, &ways);

	d3d8_draw_counts(&d1, &v1);
	CHECK(r1 == 1 && g_hc_runs == 1 && g_nrec == at && d1 - d0 == 2 &&
		      v1 - v0 == 12,
	      "cpkt: the same group again a hit (%d, runs %d, %d packets, draws %llu, indices %llu)",
	      r1, g_hc_runs, g_nrec - at, (unsigned long long)(d1 - d0),
	      (unsigned long long)(v1 - v0));
	CHECK(g_hc_last.wv && g_hc_last.proj && g_hc_last.vp &&
		      !memcmp(g_hc_last.wv, whole.u.wv, 64) &&
		      !memcmp(g_hc_last.proj, whole.proj, 64) &&
		      !memcmp(g_hc_last.vp, whole.vp, sizeof(whole.vp)) &&
		      !memcmp(g_hc_last.fog, &whole.u.params[2], 8) &&
		      !memcmp(&g_hc_last.fog[2], whole.u.params2, 4) &&
		      !memcmp(g_hc_last.fogcolor, whole.u.fogcolor, 16) &&
		      !memcmp(g_hc_last.tfactor, whole.u.tfactor, 16) &&
		      g_hc_last.zbias == (uint32_t)whole.zbias &&
		      g_hc_last.lkey != 0 && g_hc_last.hd,
	      "cpkt: the hit's values build_draw's (the world-view, projection, viewport, fog, its colour, the texture factor, the z bias)");
	CHECK(g_hc_open && g_hc_exits == 0,
	      "cpkt: the segment open after the hit");
	/*
	 * the walk's own stores keep the segment; a G value (the texture
	 * factor) another: a hit with its value; a game's call closes it
	 */
	d3d8_host_rs(60, 0x80102030u);
	d3d8_host_tss(0, 2, 0);
	const int r2 = d3d8_chars_group(grp, 2, 12, &ways);

	CHECK(r2 == 1 && g_hc_runs == 2 && g_hc_exits == 0 &&
		      g_hc_last.tfactor[1] ==
			      ((0x80102030u >> 8) & 255) / 255.0f,
	      "cpkt: the walk's stores keep the segment, a texture factor another a hit with its own (runs %d, exits %d)",
	      g_hc_runs, g_hc_exits);
	game_call(); /* (a game's call) */
	CHECK(g_hc_exits == 1 && !g_hc_open,
	      "cpkt: a game's call closes the segment (exits %d)", g_hc_exits);
	/*
	 * a read-set field (ZFUNC) another: a miss, another way bound; back:
	 * the first way's hit again
	 */
	d3d8_host_rs(23, 7);
	d3d8_cpkt_stats(&f0);
	const int runs0 = g_hc_runs;
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	d3d8_cpkt_stats(&f1);
	CHECK(g_hc_runs == runs0 && f1.bound == f0.bound + 1 && g_hc_nrec == 2,
	      "cpkt: a read-set field another, a miss bound to another way and record (runs %d, bound %llu, records %d)",
	      g_hc_runs - runs0, (unsigned long long)(f1.bound - f0.bound),
	      g_hc_nrec);
	d3d8_host_rs(23, 4);
	d3d8_cpkt_stats(&f0);
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	d3d8_cpkt_stats(&f1);
	{
		char why[200] = "";
		int n = 0;

		for (unsigned int k = 0; d3d8_cpkt_miss_name(k); ++k)
			if (f1.miss[k] != f0.miss[k])
				n += snprintf(why + n, sizeof(why) - (size_t)n,
					      "%s ", d3d8_cpkt_miss_name(k));
		for (unsigned int k = 1; d3d8_cpkt_gate_name(k); ++k)
			if (f1.gate[k] != f0.gate[k])
				n += snprintf(why + n, sizeof(why) - (size_t)n,
					      "gate %s ",
					      d3d8_cpkt_gate_name(k));
		CHECK(g_hc_runs == runs0 + 1,
		      "cpkt: the field back, the first way's hit (misses: %s; refused %llu)",
		      why, (unsigned long long)(f1.refused[0] - f0.refused[0]));
	}
	/*
	 * V another (stage 1's operation): a miss; the light's colour another:
	 * a new key, the set unknown, a miss whose whole path keeps it, then a
	 * hit
	 */
	d3d8_host_tss(1, 1, 4);
	d3d8_cpkt_stats(&f0);
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	d3d8_cpkt_stats(&f1);
	CHECK(f1.miss[0] == f0.miss[0] + 1 && g_hc_runs == runs0 + 1,
	      "cpkt: V another (stage 1's operation), a miss (%llu)",
	      (unsigned long long)(f1.miss[0] - f0.miss[0]));
	d3d8_host_tss(1, 1, 5);
	{
		uint32_t lw[26];

		memset(lw, 0, sizeof(lw));
		lw[0] = 3, lw[1] = fbits(0.4f), lw[2] = fbits(0.6f),
		lw[3] = fbits(0.5f), lw[16] = fbits(0.3f),
		lw[17] = fbits(-0.4f), lw[18] = fbits(0.86f);
		d3d8_host_light(0, lw);
	}
	const uint64_t k0 = g_hc_last.lkey;

	d3d8_cpkt_stats(&f0);
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	d3d8_cpkt_stats(&f1);
	const int sets = g_hc_nsets;
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	CHECK(f1.sets_unknown == f0.sets_unknown + 1 && sets == 2 &&
		      g_hc_runs == runs0 + 2 && g_hc_last.lkey != k0,
	      "cpkt: a light's colour another, its set unknown (a miss, kept by the whole path), then a hit under the new key (sets %d)",
	      sets);
	/*
	 * a declaration's vertex shader (an odd handle: the characters'
	 * streams, as the game's), lit as an FVF's: its group's light set keyed
	 */
	{
		static const uint32_t decl[] = { 0x20000000u, 0x40020000u,
						 0x40020003u, 0x40010007u,
						 0xFFFFFFFFu };
		const uint32_t dm = galloc(sizeof(decl));

		for (uint32_t k = 0; k < sizeof(decl) / 4; ++k)
			wr32(dm + 4 * k, decl[k]);
		call(g_dev, 75 /* CreateVertexShader */, 4, dm, 0, g_out, 0);
		const uint32_t vsh = rd32(g_out);

		d3d8_host_vs(vsh);
		const int runs1 = g_hc_runs;
		/*
		 * (a first sight takes no way used this frame; the tests above
		 * used four)
		 */
		d3d8_cpkt_test_next_frame();
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		CHECK((vsh & 1) && d3d8_native_shape_ok(vsh) &&
			      g_hc_runs == runs1 + 1 && g_hc_last.lkey != 0,
		      "cpkt: a declaration's shader (handle %08x): another way, then a hit, its light set keyed (runs %d, key %016llx)",
		      vsh, g_hc_runs - runs1,
		      (unsigned long long)g_hc_last.lkey);
		/*
		 * the shader deleted and one made in its slot (the same handle;
		 * its declaration could be any other): its first group a miss,
		 * not the old shader's way's hit
		 */
		d3d8_host_vs(0x112);
		call(g_dev, 78 /* DeleteVertexShader */, 1, vsh);
		call(g_dev, 75 /* CreateVertexShader */, 4, dm, 0, g_out, 0);
		const uint32_t vsh2 = rd32(g_out);

		d3d8_host_vs(vsh2);
		const int runs2 = g_hc_runs;

		d3d8_cpkt_test_next_frame();
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		const int runs3 = g_hc_runs;
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		CHECK(vsh2 == vsh && runs3 == runs2 && g_hc_runs == runs2 + 1,
		      "cpkt: a declaration made again under a deleted one's handle (%08x, %08x): a miss, not the old declaration's way, then a hit (runs %d, %d)",
		      vsh, vsh2, runs3 - runs2, g_hc_runs - runs2);
		d3d8_host_vs(0x112);
	}
	/*
	 * the walk's indices at each group (d3d8_host_indices) leave the read
	 * set's id cached: the index buffer is not in it
	 */
	{
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		struct D3d8CpktFront q0, q1;

		d3d8_cpkt_stats(&q0);
		const int runs1 = g_hc_runs;

		d3d8_host_indices(ib, 0);
		d3d8_host_indices(ib, 0);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&q1);
		CHECK(q1.rset_made == q0.rset_made && g_hc_runs == runs1 + 1,
		      "cpkt: the walk's indices set again, the read set's id not made again (made %llu), a hit (runs %d)",
		      (unsigned long long)(q1.rset_made - q0.rset_made),
		      g_hc_runs - runs1);
	}
	/*
	 * a palette group (GfxNative.pal) of the same segment and state: its
	 * own way (a palette draw's record), then a hit; with the palette's
	 * part off (d3d8_cpkt_palette 0) the whole path's by the gate "palette
	 * off", today's group still a hit
	 */
	{
		static struct GfxPalStats pst;
		static struct GfxPalSkin ps;

		ps.st = &pst;
		struct GfxNative pg = *grp;

		pg.pal = &ps;
		struct D3d8CpktFront q0, q1, q2;

		d3d8_cpkt_test_next_frame();
		d3d8_cpkt_stats(&q0);
		const int runs1 = g_hc_runs;
		(void)d3d8_chars_group(&pg, 2, 12, &ways);
		const int runs2 = g_hc_runs;
		(void)d3d8_chars_group(&pg, 2, 12, &ways);
		d3d8_cpkt_stats(&q1);
		CHECK(runs2 == runs1 && g_hc_runs == runs1 + 1 &&
			      q1.bound == q0.bound + 1 &&
			      q1.pal_groups == q0.pal_groups + 2 &&
			      q1.pal_hits == q0.pal_hits + 1 &&
			      q1.pal_misses == q0.pal_misses + 1,
		      "cpkt: a palette group of the segment's state its own way (a miss, bound %llu), then a hit (runs %d; palette groups %llu, hits %llu, misses %llu)",
		      (unsigned long long)(q1.bound - q0.bound),
		      g_hc_runs - runs1,
		      (unsigned long long)(q1.pal_groups - q0.pal_groups),
		      (unsigned long long)(q1.pal_hits - q0.pal_hits),
		      (unsigned long long)(q1.pal_misses - q0.pal_misses));
		d3d8_cpkt_palette(0);
		const int runs3 = g_hc_runs;
		(void)d3d8_chars_group(&pg, 2, 12, &ways);
		const int runs4 = g_hc_runs;
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&q2);
		d3d8_cpkt_palette(1);
		CHECK(runs4 == runs3 && g_hc_runs == runs3 + 1 &&
			      q2.gate[D3D8_CPKT_GATE_PALETTE] ==
				      q1.gate[D3D8_CPKT_GATE_PALETTE] + 1 &&
			      !strcmp(d3d8_cpkt_gate_name(
					      D3D8_CPKT_GATE_PALETTE),
				      "palette off"),
		      "cpkt: the palette's part off, a palette group the whole path's (the gate \"palette off\"), today's still a hit (runs %d, %d)",
		      runs4 - runs3, g_hc_runs - runs4);
	}
	/*
	 * the back end's refusal: the whole path, a capture armed with the
	 * way's record (its key the whole path's: no conflict)
	 */
	d3d8_cpkt_test_next_frame();
	g_hc_refuse = 1;
	at = g_nrec;
	(void)d3d8_chars_group(grp, 2, 12, &ways);
	g_hc_refuse = 0;
	CHECK(g_nrec == at + 1 && g_hc_tag_bad == 0,
	      "cpkt: a run refused, the whole path's draw, the tag complete (%d packets)",
	      g_nrec - at);
	/*
	 * the dry check of every hit: the hit's values and notes against the
	 * whole path's packet and books (d3d8.c's own compare)
	 */
	d3d8_cpkt_hook(&g_hc_fns, 1, 0, 0);
	d3d8_cpkt_stats(&f0);
	at = g_nrec;
	for (int k = 0; k < 3; ++k) {
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_host_rs(60, 0x80102030u + 0x00010101u * (uint32_t)k);
	}
	d3d8_cpkt_stats(&f1);
	printf("cpkt: dry: %llu compared, %llu different%s%s\n",
	       (unsigned long long)(f1.dry_compared - f0.dry_compared),
	       (unsigned long long)(f1.dry_different - f0.dry_different),
	       f1.dry_first[0] ? "; the first: " : "", f1.dry_first);
	CHECK(f1.dry - f0.dry == 3 && f1.dry_compared - f0.dry_compared == 3 &&
		      f1.dry_different == f0.dry_different && g_hc_dry >= 3 &&
		      g_nrec == at + 3,
	      "cpkt: the dry check of every hit: the whole path drew each, its packet and books the hit's (compared %llu, different %llu)",
	      (unsigned long long)(f1.dry_compared - f0.dry_compared),
	      (unsigned long long)(f1.dry_different - f0.dry_different));
	/*
	 * mutations the dry check finds (each with its own setup):
	 *  - SRCBLEND out of the read set: under a blend, a store of it moves
	 *    no id, the hit's record the old blend's (the whole path's blend
	 *    key another than the record's head);
	 *  - the scene's replay left out of a hit's notes (the books another);
	 *  - the material left out of the light set's key (a material another:
	 *    the set kept under the key another than the whole path's, the back
	 *    end's compare: the stand-in's)
	 */
	{
		uint64_t sd0;

		d3d8_host_rs(27, 1);
		d3d8_host_rs(19, 2);
		d3d8_host_rs(20, 6);
		d3d8_cpkt_test_next_frame();
		d3d8_cpkt_test_mutation(2u);
		d3d8_host_rs(19, 3);
		d3d8_host_rs(19,
			     2); /* (the id made again under the mutation) */
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f0);
		d3d8_host_rs(19, 5);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f1);
		d3d8_cpkt_test_mutation(0);
		d3d8_host_rs(19, 2);
		d3d8_host_rs(27, 0);
		CHECK(f1.dry_different > f0.dry_different,
		      "cpkt: the mutation (SRCBLEND out of the read set) found by the dry check (%llu: %s; dry %llu, hits %llu, misses %llu, gates %llu %llu %llu)",
		      (unsigned long long)(f1.dry_different - f0.dry_different),
		      f1.dry_first, (unsigned long long)(f1.dry - f0.dry),
		      (unsigned long long)(f1.hits - f0.hits),
		      (unsigned long long)(f1.misses - f0.misses),
		      (unsigned long long)(f1.groups - f0.groups),
		      (unsigned long long)f1.gate[1],
		      (unsigned long long)f1.gate[4]);
		for (unsigned int k = 0; d3d8_cpkt_miss_name(k); ++k)
			if (f1.miss[k] != f0.miss[k])
				printf("  (miss: %s)\n",
				       d3d8_cpkt_miss_name(k));
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_test_next_frame();
		d3d8_cpkt_test_mutation(32u);
		d3d8_cpkt_stats(&f0);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f1);
		d3d8_cpkt_test_mutation(0);
		CHECK(f1.dry_different > f0.dry_different,
		      "cpkt: the mutation (the scene's replay out of the notes) found by the dry check (%llu)",
		      (unsigned long long)(f1.dry_different -
					   f0.dry_different));
		d3d8_cpkt_test_next_frame();
		d3d8_cpkt_test_mutation(64u);
		uint32_t mat[17];

		memset(mat, 0, sizeof(mat));
		mat[0] = mat[1] = mat[2] = mat[3] = fbits(1.0f),
		mat[4] = mat[5] = mat[6] = fbits(1.0f);
		d3d8_host_material(mat);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		sd0 = g_hc_set_diff;
		mat[0] = mat[1] = mat[2] = fbits(0.5f);
		d3d8_host_material(mat);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_test_mutation(0);
		mat[0] = mat[1] = mat[2] = fbits(1.0f);
		d3d8_host_material(mat);
		CHECK(g_hc_set_diff > sd0,
		      "cpkt: the mutation (the material out of the light set's key) found by the dry check's set compare (%llu)",
		      (unsigned long long)(g_hc_set_diff - sd0));
		CHECK(g_hc_set_cmp > 0,
		      "cpkt: the dry check's whole path asked to compare its set (%llu)",
		      (unsigned long long)g_hc_set_cmp);
	}
	d3d8_cpkt_hook(&g_hc_fns, 0, 0, 0);
	/*
	 * the host's micro-cost of a hit (this host, not the console's: the
	 * [cpkt] clock is the measure): the front's hit (the back end's run
	 * stood in for: a call) against d3d8_native_group's (build_draw, the
	 * notes and the null back end's draw) for the same group
	 */
	{
		struct timespec a, b, c;
		/*
		 * CPKT_BENCH=<n>[w]: n hits (w: whole-path groups) and the
		 * program's end, for qemu_icount.
		 */
		const char *bench = getenv("CPKT_BENCH");

		if (bench && *bench) {
			const int nb = atoi(bench),
				  whole_path = strchr(bench, 'w') != NULL;
			game_call();
			(void)d3d8_chars_group(grp, 2, 12, &ways);
			if (whole_path)
				d3d8_cpkt_set(0);
			for (int k = 0; k < nb; ++k)
				(void)(whole_path ?
					       d3d8_native_group(grp, 2, 12) :
					       d3d8_chars_group(grp, 2, 12,
								&ways));
			fflush(stdout);
			_Exit(0);
		}
		/*
		 * The recorder's records put back after: the tests below read
		 * theirs from it.
		 */
		const int n = 4000, keep = g_nrec;
		const uint32_t vkeep = g_vused;

		game_call();
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		clock_gettime(CLOCK_MONOTONIC, &a);
		for (int k = 0; k < n; ++k)
			(void)d3d8_chars_group(grp, 2, 12, &ways);
		clock_gettime(CLOCK_MONOTONIC, &b);
		game_call();
		d3d8_cpkt_set(0);
		for (int k = 0; k < n; ++k)
			(void)d3d8_native_group(grp, 2, 12);
		clock_gettime(CLOCK_MONOTONIC, &c);
		d3d8_cpkt_set(1);
		g_nrec = keep;
		g_vused = vkeep;
		const double hit = ((double)(b.tv_sec - a.tv_sec) * 1e9 +
				    (double)(b.tv_nsec - a.tv_nsec)) /
				   n;
		const double whole = ((double)(c.tv_sec - b.tv_sec) * 1e9 +
				      (double)(c.tv_nsec - b.tv_nsec)) /
				     n;
		printf("cpkt: the host's cost of the front a group: a hit %.0f ns, d3d8_native_group %.0f ns (the null back end's draw)\n",
		       hit, whole);
		CHECK(hit < whole,
		      "cpkt: a hit's front cheaper than the whole path's d3d8.c part (%.0f against %.0f ns)",
		      hit, whole);
	}
	/*
	 * the read set's fuzz: every render state but the per-run values and
	 * every stage state of the stages read but V's changes the id when its
	 * value does, and its old value gives the old id back; V's and the
	 * per-run values' leave it; the cached id is the fresh hash after every
	 * store
	 */
	{
		uint32_t gen, id0, id1, id2;
		uint64_t fresh, cached;
		int moved_bad = 0, kept_bad = 0, back_bad = 0, stale = 0, n = 0;

		d3d8_cpkt_test_rset(&gen, &id0, &fresh, &cached);
		for (uint32_t i = 0; i < 256; ++i) {
			uint32_t v = 0;

			d3d8_get_render_state(i, &v);
			const int g = i == 34 || i == 36 || i == 37 ||
				      i == 38 || i == 60 || i == 139;
			d3d8_host_rs(i, v ^ 0x5A5A0001u);
			d3d8_cpkt_test_rset(&gen, &id1, &fresh, &cached);
			stale += fresh != cached;
			moved_bad += !g && id1 == id0;
			kept_bad += g && id1 != id0;
			d3d8_host_rs(i, v);
			d3d8_cpkt_test_rset(&gen, &id2, &fresh, &cached);
			back_bad += id2 != id0;
			stale += fresh != cached;
			n++;
		}
		for (uint32_t st = 0; st < 2; ++st)
			for (uint32_t t = 0; t < 32; ++t) {
				if ((st == 0 && t == 1) || (st == 1 && t == 1))
					/*
					 * (a stage's colour operation: the
					 * stage count)
					 */
					continue;
				uint32_t v = d3d8_test_tss(st, t);
				const int vfield =
					(st == 0 && (t == 2 || t == 5)) ||
					(st == 1 &&
					 (t == 3 || t == 4 || t == 6 ||
					  t == 24 || t == 11));
				d3d8_host_tss(st, t, v ^ 0x40u);
				d3d8_cpkt_test_rset(&gen, &id1, &fresh,
						    &cached);
				stale += fresh != cached;
				moved_bad += !vfield && id1 == id0;
				kept_bad += vfield && id1 != id0;
				d3d8_host_tss(st, t, v);
				d3d8_cpkt_test_rset(&gen, &id2, &fresh,
						    &cached);
				back_bad += id2 != id0,
					stale += fresh != cached, n++;
			}
		printf("cpkt: the read set's fuzz: %d fields; moved where they should not %d, kept where they should not %d, not back %d, stale %d\n",
		       n, kept_bad, moved_bad, back_bad, stale);
		CHECK(!moved_bad && !kept_bad && !back_bad && !stale,
		      "cpkt: the read set's fuzz (%d fields): every field of it moves the id, none else does, the old value gives the old id back, the cached id the fresh hash",
		      n);
		/* its mutation: SRCBLEND out, the fuzz finds it */
		d3d8_cpkt_test_mutation(2u);
		uint32_t v = 0;

		d3d8_get_render_state(19, &v);
		d3d8_host_rs(19, v ^ 2u);
		d3d8_host_rs(19,
			     v); /* (the id made again under the mutation) */
		d3d8_cpkt_test_rset(&gen, &id0, &fresh, &cached);
		d3d8_host_rs(19, v ^ 1u);
		d3d8_cpkt_test_rset(&gen, &id1, &fresh, &cached);
		d3d8_host_rs(19, v);
		d3d8_cpkt_test_mutation(0);
		CHECK(id1 == id0,
		      "cpkt: the read set's mutation (SRCBLEND out) found by the fuzz");
	}
	cpkt_round2_checks(grp, &ways);
	/*
	 * a light on past slot 14: fill_lights reads every slot below the top,
	 * V's structure word holds slots 0..14 and two bits of the top; with
	 * the top unmoved, a light enabled at slot 20 leaves the tag as it was
	 * but for the light set (a new key, its half the old one's once kept):
	 * the group the whole path's (the gate "light past 14"), never the old
	 * record's hit; that light off, a hit again
	 */
	{
		d3d8_cpkt_test_next_frame();
		/*
		 * The top 24, slot 23 off: the structure fill_lights reads as
		 * before.
		 */
		d3d8_host_light_enable(23, 0);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f0);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.hits == f0.hits + 1,
		      "cpkt: the lights' top past 14 with those slots off: a hit");
		uint32_t lw[26];

		memset(lw, 0, sizeof(lw));
		lw[0] = 3, lw[1] = fbits(0.2f), lw[2] = fbits(0.3f),
		lw[3] = fbits(0.4f), lw[16] = fbits(-0.3f),
		lw[17] = fbits(0.4f), lw[18] = fbits(0.86f);
		d3d8_host_light(20, lw);
		d3d8_host_light_enable(20, 1);
		d3d8_cpkt_stats(&f0);
		const int runs0 = g_hc_runs;
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f1);
		printf("cpkt: a light on at slot 20: hits %llu, runs %d, gate \"%s\" %llu\n",
		       (unsigned long long)(f1.hits - f0.hits),
		       g_hc_runs - runs0,
		       d3d8_cpkt_gate_name(D3D8_CPKT_GATE_LIGHTS),
		       (unsigned long long)(f1.gate[D3D8_CPKT_GATE_LIGHTS] -
					    f0.gate[D3D8_CPKT_GATE_LIGHTS]));
		const char *gate = d3d8_cpkt_gate_name(D3D8_CPKT_GATE_LIGHTS);

		CHECK(f1.hits == f0.hits && g_hc_runs == runs0 &&
			      f1.gate[D3D8_CPKT_GATE_LIGHTS] ==
				      f0.gate[D3D8_CPKT_GATE_LIGHTS] + 2 &&
			      !strcmp(gate, "light past 14"),
		      "cpkt: a light on at slot 20 (the tag's structure word unmoved): the whole path's (the gate), never the old record's hit");
		d3d8_host_light_enable(20, 0);
		d3d8_cpkt_stats(&f0);
		(void)d3d8_chars_group(grp, 2, 12, &ways);
		d3d8_cpkt_stats(&f1);
		CHECK(f1.hits == f0.hits + 1, "cpkt: slot 20 off again: a hit");
	}
	game_call();
	d3d8_cpkt_hook(NULL, 0, 0, 0);
	g_hook_scene_draw = NULL;
	d3d8_cpkt_ways_free(ways);
	d3d8_host_rs(137, 0);
	d3d8_host_rs(28, 0);
	d3d8_host_light_enable(0, 0);
}

/*
 * the composite of a 256x256 scratch texture over a target of its size, as
 * FFXI's fade (fade_scissor's shape)
 */
static void native_composite(uint32_t tex, uint32_t buf)
{
	static const float c[4][4] = { { 0, 0, 0, 0 },
				       { 256, 0, 1, 0 },
				       { 0, 256, 0, 1 },
				       { 256, 256, 1, 1 } };
	for (uint32_t i = 0; i < 4; ++i) {
		uint32_t v = buf + 28 * i;

		wr32(v, fbits(c[i][0])), wr32(v + 4, fbits(c[i][1])),
			wr32(v + 8, 0), wr32(v + 12, fbits(1.0f));
		wr32(v + 16, 0xFFFFFFFFu), wr32(v + 20, fbits(c[i][2])),
			wr32(v + 24, fbits(c[i][3]));
	}
	call(g_dev, D_SetTexture, 2, 0, tex);
	tss(0, 4, 2), tss(0, 5, 2), tss(0, 16, 1), tss(0, 17, 1), tss(1, 1, 1),
		tss(1, 4, 1);
	rs(15, 1);
	rs(24, 0);
	rs(25, 5);
	rs(27, 0);
	call(g_dev, D_SetVertexShader, 1, 0x144);
	call(g_dev, D_DrawPrimitiveUP, 4, 5, 2, buf, 28);
}

/*
 * host/scene.c's mesh_draw wrap enters d3d8_chars_scope around a character
 * mesh's draw: its packets tagged GfxDraw.chars (the GX back end's charsresend
 * sends their whole state), no other packet; scopes nest, and a leave without
 * an enter takes nothing below 0
 */
static void chars_checks(void)
{
	int draws = g_last_draws, tagged = g_chars_draws;

	frame(F_PLAIN);
	CHECK(g_last_draws > draws && g_chars_draws == tagged,
	      "chars: a frame's draws out of a mesh untagged (%d of %d)",
	      g_chars_draws - tagged, g_last_draws - draws);
	draws = g_last_draws;
	tagged = g_chars_draws;
	d3d8_chars_scope(1);
	d3d8_chars_scope(1);
	frame(F_PLAIN);
	d3d8_chars_scope(0);
	frame(F_PLAIN);
	const int inner = g_last_draws - draws;

	CHECK(inner > 0 && g_chars_draws - tagged == inner,
	      "chars: every draw within the (nested) scope tagged: %d of %d",
	      g_chars_draws - tagged, inner);
	d3d8_chars_scope(0);
	d3d8_chars_scope(0); /* (one leave too many) */
	draws = g_last_draws;
	tagged = g_chars_draws;
	frame(F_PLAIN);
	CHECK(g_last_draws > draws && g_chars_draws == tagged,
	      "chars: none tagged after the scope (and a leave too many): %d",
	      g_chars_draws - tagged);
	d3d8_chars_scope(1);
	draws = g_last_draws;
	tagged = g_chars_draws;
	frame(F_PLAIN);
	d3d8_chars_scope(0);
	CHECK(g_chars_draws - tagged == g_last_draws - draws &&
		      g_last_draws > draws,
	      "chars: tagged again after the extra leave (the scope not below 0): %d of %d",
	      g_chars_draws - tagged, g_last_draws - draws);
}

static void native_checks(void)
{
	enum {
		D_CreateVertexBuffer = 23,
		D_CreateIndexBuffer = 24,
		D_DrawIndexedPrimitive = 71,
		D_SetStreamSource = 83,
		D_SetIndices = 85,
		B_Lock = 11,
		B_Unlock = 12,
	};
	uint32_t s, ss, sz, t, ts, tz, vb, ib, buf = galloc(4 * 28);

	g_nrec = 0;
	g_vused = 0;
	call(g_dev, D_CreateTexture, 7, 256, 256, 1, 1, 21, 0, g_out);
	s = rd32(g_out);
	call(s, T_GetSurfaceLevel, 2, 0, g_out);
	ss = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, 256, 256, 75, 0, g_out);
	sz = rd32(g_out);
	call(g_dev, D_CreateTexture, 7, 256, 256, 1, 1, 21, 0, g_out);
	t = rd32(g_out);
	call(t, T_GetSurfaceLevel, 2, 0, g_out);
	ts = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, 256, 256, 75, 0, g_out);
	tz = rd32(g_out);
	d3d8_set_buffer_hook(native_hook);
	/*
	 * the game's skinned buffer: a quad at the target's right (x 0.6 ..
	 * 0.9); its index buffer
	 */
	call(g_dev, D_CreateVertexBuffer, 5, 4 * 32, 0x208, 0x112, 0, g_out);
	vb = rd32(g_out);
	call(vb, B_Lock, 4, 0, 4 * 32, g_out, 0);
	uint32_t vm = rd32(g_out);
	static const float right[4][2] = {
		{ 0.6f, -0.5f }, { 0.9f, -0.5f }, { 0.6f, 0.5f }, { 0.9f, 0.5f }
	};
	for (uint32_t i = 0; i < 4; ++i) {
		for (uint32_t k = 0; k < 8; ++k)
			wr32(vm + 32 * i + 4 * k, 0);
		wr32(vm + 32 * i, fbits(right[i][0])),
			wr32(vm + 32 * i + 4, fbits(right[i][1])),
			wr32(vm + 32 * i + 8, fbits(0.5f));
	}
	call(vb, B_Unlock, 0);
	call(g_dev, D_CreateIndexBuffer, 5, 12, 8, 0x65, 0, g_out);
	ib = rd32(g_out);
	uint32_t hooked = g_hooked;

	call(ib, B_Lock, 4, 0, 12, g_out, 0);
	CHECK(g_hooked == hooked + 1 && g_hook_iface == ib,
	      "native: a write lock of a buffer heard (%u, %08x)",
	      g_hooked - hooked, g_hook_iface);
	uint32_t im = rd32(g_out);
	static const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };

	for (uint32_t i = 0; i < 6; ++i)
		wr16(im + 2 * i, idx[i]);
	call(ib, B_Unlock, 0);
	hooked = g_hooked;
	call(ib, B_Lock, 4, 0, 12, g_out, 0x10 /* READONLY */);
	call(ib, B_Unlock, 0);
	CHECK(g_hooked == hooked, "native: a read-only lock not heard");
	/* ours: the same quad at the left (x -0.9 .. -0.6) */
	static uint32_t pos[12], nrm[12], tex[8];
	static const float left[4][2] = { { -0.9f, -0.5f },
					  { -0.6f, -0.5f },
					  { -0.9f, 0.5f },
					  { -0.6f, 0.5f } };
	for (uint32_t i = 0; i < 4; ++i)
		pos[3 * i] = fbits(left[i][0]),
			pos[3 * i + 1] = fbits(left[i][1]),
			pos[3 * i + 2] = fbits(0.5f),
			nrm[3 * i + 2] = fbits(-1.0f);
	static const float box[6] = { -0.9f, -0.5f, 0.5f, -0.6f, 0.5f, 0.5f };
	struct GfxNative nat;

	memset(&nat, 0, sizeof(nat));
	nat.pos = pos, nat.nrm = nrm, nat.tex = tex, nat.nverts = 4,
	nat.box = box;
	struct D3d8NativeTag tag;

	memset(&tag, 0, sizeof(tag));
	tag.ib = ib;
	tag.vb[0] = vb;
	tag.pass[0] = &nat;
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t mx = galloc(64);

	for (uint32_t k = 0; k < 16; ++k)
		wr32(mx + 4 * k, fbits(ident[k]));
	call(g_dev, D_SetTransform, 2, 256, mx),
		call(g_dev, D_SetTransform, 2, 2, mx),
		call(g_dev, D_SetTransform, 2, 3, mx);
	/*
	 * a frame: the composite once (the scratch's pixels followed from then
	 * on), the scratch cleared to alpha 0, the character drawn into it, the
	 * composite
	 */
	call(g_dev, D_SetRenderTarget, 2, ts, tz);
	viewport(0, 0, 256, 256);
	native_composite(s, buf);
	call(g_dev, D_SetRenderTarget, 2, ss, sz);
	viewport(0, 0, 256, 256);
	call(g_dev, D_Clear, 6, 0, 0, 3, 0x00000000u, fbits(1.0f), 0);
	call(g_dev, D_SetTexture, 2, 0, 0);
	rs(15, 0);
	call(g_dev, D_SetVertexShader, 1, 0x112);
	call(g_dev, D_SetStreamSource, 3, 0, vb, 32);
	call(g_dev, D_SetIndices, 2, ib, 0);
	int at = g_nrec;

	d3d8_native_backend(&g_native_be);
	d3d8_native_tag(&tag);
	call(g_dev, D_DrawIndexedPrimitive, 5, 4, 0, 4, 0, 2);
	d3d8_native_tag(NULL);
	CHECK(g_nrec == at + 1 && g_rec[at].native &&
		      ((const struct GfxNative *)g_rec[at].native)->pos ==
			      pos &&
		      g_rec[at].count == 2 && tag.draws == 1,
	      "native: the tagged draw given with the tag's arrays (%d draws, native %p, draws %u)",
	      g_nrec - at, g_nrec > at ? g_rec[at].native : NULL, tag.draws);
	call(g_dev, D_SetRenderTarget, 2, ts, tz);
	viewport(0, 0, 256, 256);
	at = g_nrec;
	native_composite(s, buf);
	const int32_t *sc = g_nrec == at + 1 ? g_rec[at].scissor : NULL;
	/*
	 * (the box's x -0.9 .. -0.6 in 256 pixels: 12.8 .. 51.2, 2 more each
	 * side)
	 */
	CHECK(sc && sc[0] == 10 && sc[2] == 54 - 10 && sc[1] == 62 &&
		      sc[3] == 194 - 62,
	      "native: the composite scissored to the arrays' box (%d %d %d %d), not the vertex buffer's",
	      sc ? sc[0] : -1, sc ? sc[1] : -1, sc ? sc[2] : -1,
	      sc ? sc[3] : -1);
	/*
	 * the tagged index buffer drawn from another stream 0: counted, its
	 * streams'; no back end that asked: none
	 */
	call(g_dev, D_SetRenderTarget, 2, ss, sz);
	call(g_dev, D_SetTexture, 2, 0,
	     0); /* (the scratch not sampled while drawn into) */
	rs(15, 0);
	call(g_dev, D_SetVertexShader, 1, 0x112);
	call(g_dev, D_SetStreamSource, 3, 0, vb,
	     32); /* (a ...UP draw leaves stream 0 unset, as D3D8 does) */
	call(g_dev, D_SetIndices, 2, ib, 0);
	tag.vb[0] = vb + 4;
	at = g_nrec;
	d3d8_native_tag(&tag);
	call(g_dev, D_DrawIndexedPrimitive, 5, 4, 0, 4, 0, 2);
	d3d8_native_tag(NULL);
	CHECK(tag.missed == 1 && g_nrec == at + 1 && !g_rec[at].native,
	      "native: another stream 0 left to its streams, counted (%u)",
	      tag.missed);
	tag.vb[0] = vb;
	d3d8_native_backend(NULL);
	at = g_nrec;
	d3d8_native_tag(&tag);
	call(g_dev, D_DrawIndexedPrimitive, 5, 4, 0, 4, 0, 2);
	d3d8_native_tag(NULL);
	CHECK(tag.draws == 1 && g_nrec == at + 1 && !g_rec[at].native,
	      "native: no back end that asked, no tag (draws %u)", tag.draws);

	/*
	 * stage B (FFXI_GX_CHARS=2, host/gxchars.c's walk): the state set from
	 * the host as the COM setters set it; a group of both halves given as
	 * one packet with the group (d3d8_native_group), the game's draws it
	 * stands for counted; a fading character's composite scissored to both
	 * halves' boxes; the shadow's target's inset; the state saved,
	 * compared, put back
	 */
	d3d8_native_backend(&g_native_be);
	call(g_dev, D_SetRenderTarget, 2, ts, tz);
	viewport(0, 0, 256, 256);
	native_composite(s, buf);
	call(g_dev, D_SetRenderTarget, 2, ss, sz);
	viewport(0, 0, 256, 256);
	call(g_dev, D_Clear, 6, 0, 0, 3, 0x00000000u, fbits(1.0f), 0);
	d3d8_host_texture(0, 0);
	d3d8_host_rs(15, 0);
	d3d8_host_rs(60, 0x80706050u);
	d3d8_host_tss(1, 1, 5);
	d3d8_host_vs(0x112);
	d3d8_host_stream(0, vb, 32);
	d3d8_host_indices(ib, 0);
	uint32_t v15 = 1, v60 = 0;

	d3d8_get_render_state(15, &v15);
	d3d8_get_render_state(60, &v60);
	CHECK(v15 == 0 && v60 == 0x80706050u,
	      "stage B: the host's render states set (%u %08x)", v15, v60);
	CHECK(d3d8_native_shape_ok(0x112) && !d3d8_native_shape_ok(0x144) &&
		      d3d8_world_index_size(ib) == 2,
	      "stage B: a native draw's shape (an FVF of positions, not pretransformed) and the indices' size");
	static uint32_t pos1[12];
	static const float mid[4][2] = { { -0.3f, -0.2f },
					 { 0.0f, -0.2f },
					 { -0.3f, 0.2f },
					 { 0.0f, 0.2f } };
	for (uint32_t i = 0; i < 4; ++i)
		pos1[3 * i] = fbits(mid[i][0]),
			 pos1[3 * i + 1] = fbits(mid[i][1]),
			 pos1[3 * i + 2] = fbits(0.5f);
	static const float box1[6] = { -0.3f, -0.2f, 0.5f, 0.0f, 0.2f, 0.5f };
	struct GfxNative half = nat;

	half.pos = pos1;
	half.box = box1;
	static const uint32_t hidx[6] = { 0, 1, 2, 2, 1, 3 };
	struct GfxNativeOp gop = { 4, 0, 6, 0, 3 };
	void *slot = NULL;
	struct GfxNative grp = nat;

	grp.nops = 1, grp.ops = &gop, grp.idx = hidx, grp.half = &half,
	grp.list = &slot;
	uint64_t d0, v0, d1, v1;

	d3d8_draw_counts(&d0, &v0);
	at = g_nrec;
	int given = d3d8_native_group(&grp, 2, 12);

	d3d8_draw_counts(&d1, &v1);
	CHECK(given == 1 && g_nrec == at + 1 && g_rec[at].native == &grp &&
		      d1 - d0 == 2 && v1 - v0 == 12,
	      "stage B: the group one packet with the group, its two draws counted (%d, %d records, draws %llu, indices %llu)",
	      given, g_nrec - at, (unsigned long long)(d1 - d0),
	      (unsigned long long)(v1 - v0));
	{
		/*
		 * a group marked to be sent whole that gives no
		 * packet (here no stream 0) carries its mark to the next
		 * group's packet (GfxDraw.chars 2), whose own is none; the one
		 * after it is a character's draw as any (1)
		 */
		d3d8_chars_scope(1);
		grp.resend = 1;
		d3d8_host_stream(0, 0, 32);
		at = g_nrec;
		int none = d3d8_native_group(&grp, 2, 12);

		d3d8_host_stream(0, vb, 32);
		grp.resend = 0;
		int carried = d3d8_native_group(&grp, 2, 12),
		    c1 = g_last_draw.chars;
		int plain = d3d8_native_group(&grp, 2, 12),
		    c2 = g_last_draw.chars;
		grp.resend = 1;
		int own = d3d8_native_group(&grp, 2, 12),
		    c3 = g_last_draw.chars;
		grp.resend = 0;
		d3d8_chars_scope(0);
		CHECK(!none && carried && plain && own && g_nrec == at + 3 &&
			      c1 == 2 && c2 == 1 && c3 == 2,
		      "stage B: a marked group that drew nothing carries its mark to the next packet (%d %d %d %d, chars %d %d %d)",
		      none, carried, plain, own, c1, c2, c3);
	}
	call(g_dev, D_SetRenderTarget, 2, ts, tz);
	viewport(0, 0, 256, 256);
	at = g_nrec;
	native_composite(s, buf);
	sc = g_nrec == at + 1 ? g_rec[at].scissor : NULL;
	/*
	 * (both boxes: x -0.9 .. 0.0, y -0.5 .. 0.5 in 256 pixels, 2 more each
	 * side: 10 .. 130, 62 .. 194)
	 */
	CHECK(sc && sc[0] == 10 && sc[2] == 130 - 10 && sc[1] == 62 &&
		      sc[3] == 194 - 62,
	      "stage B: the composite scissored to both halves' boxes (%d %d %d %d)",
	      sc ? sc[0] : -1, sc ? sc[1] : -1, sc ? sc[2] : -1,
	      sc ? sc[3] : -1);
	/* the shadow's target (made smaller): the group's draw one texel in */
	{
		const uint64_t site = (uint64_t)0x10033741u << 32 | 0x1000a73au;

		d3d8_set_shadow_size(128);
		d3d8_test_next_site(site);
		call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
		uint32_t sh = rd32(g_out);

		call(sh, T_GetSurfaceLevel, 2, 0, g_out);
		uint32_t shs = rd32(g_out);

		d3d8_set_shadow_size(0);
		call(g_dev, D_CreateDepthStencilSurface, 5, 512, 512, 75, 0,
		     g_out);
		uint32_t shz = rd32(g_out);

		call(g_dev, D_SetRenderTarget, 2, shs, shz);
		viewport(0, 0, 512, 512);
		d3d8_host_vs(0x112), d3d8_host_stream(0, vb, 32),
			d3d8_host_indices(ib, 0);
		at = g_nrec;
		given = d3d8_native_group(&grp, 2, 12);
		const int32_t *q = g_nrec == at + 1 ? g_rec[at].scissor : NULL;

		CHECK(given && q && q[0] == 1 && q[1] == 1 && q[2] == 126 &&
			      q[3] == 126,
		      "stage B: the group in the shadow's target one texel in (%d %d %d %d)",
		      q ? q[0] : -1, q ? q[1] : -1, q ? q[2] : -1,
		      q ? q[3] : -1);
		call(g_dev, D_SetRenderTarget, 2, ss, sz);
		call(sh, U_Release, 0);
		call(shz, U_Release, 0);
	}
	/* the state saved, a difference named, put back */
	{
		uint32_t n = d3d8_state_bytes();
		uint8_t *a = (uint8_t *)malloc(n);
		uint8_t *b = (uint8_t *)malloc(n);
		char what[120];

		d3d8_state_save(a);
		d3d8_host_rs(139, 0x00102030u);
		d3d8_state_save(b);
		int d = d3d8_state_diff(a, b, what, sizeof(what));

		CHECK(d && !strncmp(what, "rs[139]", 7),
		      "stage B: the state's first difference named (%s)", what);
		d3d8_state_load(a);
		d3d8_state_save(b);
		CHECK(!d3d8_state_diff(a, b, what, sizeof(what)),
		      "stage B: the state put back (%s)", what);
		free(a);
		free(b);
	}
	cpkt_checks(&grp, vb, ib); /* (the characters' runtime's front) */
	d3d8_native_backend(NULL);
	CHECK(d3d8_native_group(&grp, 2, 12) == 0,
	      "stage B: no back end that asked, no group");
	/* the buffers released: heard */
	hooked = g_hooked;
	call(g_dev, D_SetStreamSource, 3, 0, 0, 0);
	call(g_dev, D_SetIndices, 2, 0, 0);
	call(vb, U_Release, 0);
	call(ib, U_Release, 0);
	CHECK(g_hooked == hooked + 2 && g_hook_iface == ib,
	      "native: the buffers' release heard (%u)", g_hooked - hooked);
	d3d8_set_buffer_hook(NULL);
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
}

/*
 * --- the zone's tag (host/gxzone.c) ---------------------------------------- A
 * DrawPrimitive of a static vertex buffer of FVF 0x152 (stride 36, stream 0) is
 * asked of the zone hook and given to the back end with what it returns
 * (GfxDraw.native, zone 1), its streams set as ever; a dynamic buffer's, a
 * water model's, another FVF's, an indexed draw, a pretransformed one and one
 * whose world-view is zeros are not asked; the buffer watches hear a write lock
 * (0) and the release (1)
 */
static uint32_t g_zone_asked, g_zone_vb, g_zone_mem, g_zone_size, g_zone_first,
	g_zone_prim, g_zone_count;
static struct GfxNative g_zone_nat;
static const struct GfxNative *zone_fn(uint32_t vb, uint32_t mem, uint32_t size,
				       uint32_t first, uint32_t prim,
				       uint32_t count)
{
	g_zone_asked++, g_zone_vb = vb, g_zone_mem = mem, g_zone_size = size,
			g_zone_first = first, g_zone_prim = prim;
	g_zone_count = count;
	return &g_zone_nat;
}
static uint32_t g_watched, g_watch_iface;
static int g_watch_released;
static void zone_watch(uint32_t iface, int released)
{
	g_watched++;
	g_watch_iface = iface;
	g_watch_released = released;
}

static void zone_checks(void)
{
	enum {
		D_CreateVertexBuffer = 23,
		D_CreateIndexBuffer = 24,
		D_DrawPrimitive = 70,
		D_DrawIndexedPrimitive = 71,
		D_SetStreamSource = 83,
		D_SetIndices = 85,
		B_Lock = 11,
		B_Unlock = 12,
	};
	memset(&g_zone_nat, 0, sizeof(g_zone_nat));
	g_zone_nat.zone = 1;
	g_zone_nat.nverts = 6;
	CHECK(d3d8_add_buffer_watch(zone_watch) == 1,
	      "zone: the buffer watch set");
	/*
	 * the zone's vertex buffers: static (WRITEONLY), dynamic, a water
	 * model's; another FVF's
	 */
	uint32_t vb, dyn, wat, oth, ib;

	call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x8, 0x152, 0, g_out);
	vb = rd32(g_out);
	call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x208, 0x152, 0, g_out);
	dyn = rd32(g_out);
	d3d8_water_loading(1);
	call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x8, 0x152, 0, g_out);
	wat = rd32(g_out);
	d3d8_water_loading(0);
	call(g_dev, D_CreateVertexBuffer, 5, 6 * 32, 0x8, 0x112, 0, g_out);
	oth = rd32(g_out);
	uint32_t mem = 0;
	const uint32_t bufs[4] = { vb, dyn, wat, oth };

	for (int b = 0; b < 4; ++b) {
		uint32_t w0 = g_watched;

		call(bufs[b], B_Lock, 4, 0, 0, g_out, 0);
		uint32_t m = rd32(g_out);

		mem = b == 0 ? m : mem;
		for (uint32_t i = 0; i < 6; ++i) {
			uint32_t v = m + (b == 3 ? 32u : 36u) * i;

			wr32(v, fbits(-0.5f + 0.2f * (float)i)),
				wr32(v + 4, fbits(i & 1 ? 0.5f : -0.5f)),
				wr32(v + 8, fbits(0.5f));
		}
		call(bufs[b], B_Unlock, 0);
		CHECK(g_watched == w0 + 1 && g_watch_iface == bufs[b] &&
			      !g_watch_released,
		      "zone: a write lock watched (%u)", g_watched - w0);
	}
	call(g_dev, D_CreateIndexBuffer, 5, 12, 8, 0x65, 0, g_out),
		ib = rd32(g_out);
	call(ib, B_Lock, 4, 0, 12, g_out, 0);
	for (uint32_t i = 0; i < 6; ++i)
		wr16(rd32(g_out) + 2 * i, (uint16_t)i);
	call(ib, B_Unlock, 0);
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t mx = galloc(64);

	for (uint32_t k = 0; k < 16; ++k)
		wr32(mx + 4 * k, fbits(ident[k]));
	call(g_dev, D_SetTransform, 2, 256, mx),
		call(g_dev, D_SetTransform, 2, 2, mx),
		call(g_dev, D_SetTransform, 2, 3, mx);
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	call(g_dev, D_SetTexture, 2, 0, 0);
	rs(137 /* LIGHTING */, 0);
	d3d8_native_backend(&g_native_be);
	d3d8_zone_hook(zone_fn, 0);
	/*
	 * the zone's draw: asked, given with what the hook returned; a strip of
	 * its last four vertices from the third
	 */
	call(g_dev, D_SetVertexShader, 1, 0x152);
	call(g_dev, D_SetStreamSource, 3, 0, vb, 36);
	int at = g_nrec;

	call(g_dev, D_DrawPrimitive, 3, 4 /* TRIANGLELIST */, 0, 2);
	CHECK(g_zone_asked == 1 && g_zone_vb == vb && g_zone_mem == mem &&
		      g_zone_size == 6 * 36 && g_zone_first == 0 &&
		      g_zone_prim == 4 && g_zone_count == 2,
	      "zone: a static FVF 0x152 draw asked (%u: %08x %08x %u %u %u %u)",
	      g_zone_asked, g_zone_vb, g_zone_mem, g_zone_size, g_zone_first,
	      g_zone_prim, g_zone_count);
	CHECK(g_nrec == at + 1 && g_rec[at].native == &g_zone_nat &&
		      g_rec[at].stride == 36 && g_rec[at].count == 2,
	      "zone: given the back end with the hook's (%d draws, native %p, stride %u)",
	      g_nrec - at, g_nrec > at ? g_rec[at].native : NULL,
	      g_nrec > at ? g_rec[at].stride : 0);
	call(g_dev, D_DrawPrimitive, 3, 5 /* TRIANGLESTRIP */, 2, 2);
	CHECK(g_zone_asked == 2 && g_zone_first == 2 && g_zone_prim == 5 &&
		      g_zone_count == 2,
	      "zone: a strip from a first vertex asked (%u %u %u)",
	      g_zone_first, g_zone_prim, g_zone_count);
	/*
	 * not asked: a fan, a dynamic buffer's, a water model's, another FVF's,
	 * an indexed draw
	 */
	uint32_t asked = g_zone_asked;

	at = g_nrec;
	call(g_dev, D_DrawPrimitive, 3, 6 /* TRIANGLEFAN */, 0, 2);
	call(g_dev, D_SetStreamSource, 3, 0, dyn, 36);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	call(g_dev, D_SetStreamSource, 3, 0, wat, 36);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	call(g_dev, D_SetVertexShader, 1, 0x112);
	call(g_dev, D_SetStreamSource, 3, 0, oth, 32);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	call(g_dev, D_SetVertexShader, 1, 0x152);
	call(g_dev, D_SetStreamSource, 3, 0, vb, 36);
	call(g_dev, D_SetIndices, 2, ib, 0);
	call(g_dev, D_DrawIndexedPrimitive, 5, 4, 0, 6, 0, 2);
	int untagged = 1;

	for (int i = at; i < g_nrec; ++i)
		untagged &= !g_rec[i].native;
	CHECK(g_zone_asked == asked && g_nrec == at + 5 && untagged,
	      "zone: a fan, a dynamic buffer's, a water model's, another FVF's and an indexed draw not asked (%u asked, %d draws)",
	      g_zone_asked - asked, g_nrec - at);
	/*
	 * asked whatever the back end (host/gxzone.c turns itself off where it
	 * keeps no lists); not for a world-view of zeros (the game's hidden
	 * models: nothing drawn of them); no hook, nothing asked
	 */
	d3d8_native_backend(NULL);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	CHECK(g_zone_asked == asked + 1, "zone: asked with any back end");
	d3d8_native_backend(&g_native_be);
	uint32_t zx = galloc(64);

	for (uint32_t k = 0; k < 16; ++k)
		wr32(zx + 4 * k, 0);
	call(g_dev, D_SetTransform, 2, 256, zx);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	CHECK(g_zone_asked == asked + 1,
	      "zone: a world-view of zeros not asked");
	call(g_dev, D_SetTransform, 2, 256, mx);
	d3d8_zone_hook(NULL, 0);
	call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
	CHECK(g_zone_asked == asked + 1, "zone: no hook, nothing asked");
	/* a read-only lock not watched; the release watched (1) */
	uint32_t w0 = g_watched;

	call(vb, B_Lock, 4, 0, 0, g_out, 0x10);
	call(vb, B_Unlock, 0);
	CHECK(g_watched == w0, "zone: a read-only lock not watched");
	call(g_dev, D_SetStreamSource, 3, 0, 0, 0);
	call(g_dev, D_SetIndices, 2, 0, 0);
	for (int b = 0; b < 4; ++b) {
		w0 = g_watched;
		call(bufs[b], U_Release, 0);
		CHECK(g_watched == w0 + 1 && g_watch_iface == bufs[b] &&
			      g_watch_released == 1,
		      "zone: a release watched");
	}
	call(ib, U_Release, 0);
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
	printf("zone: the tag asked %u times, the watches heard %u\n",
	       g_zone_asked, g_watched);
}

/*
 * (host/gxworld.c) DrawBGModel's calls made from the host (d3d8_host_*,
 * d3d8_host_light_enable, d3d8_host_ps, d3d8_host_draw) against the same calls
 * through the COM thunks, from the same start: the packet the back end is given
 * byte for byte (so GX's state and FIFO, which gfx_gx.c makes from the packet
 * alone, the same), the device's state after (d3d8_state_diff), the zone tag
 * asked the same; the dry check's hooks: the state touch at every set and draw
 * both ways, the DrawPrimitive trace at the COM draw alone, with its site's
 * range
 */
static uint32_t g_z2_touch, g_z2_traced, g_z2_site;
static void z2_touch(void)
{
	g_z2_touch++;
}
static void z2_trace(uint32_t prim, uint32_t start, uint32_t count, int site)
{
	(void)prim;
	(void)start;
	(void)count;
	g_z2_traced++;
	g_z2_site = (uint32_t)site;
}
static void z2_checks(void)
{
	enum {
		D_CreateVertexBuffer = 23,
		D_SetMaterial = 42,
		D_SetLight = 44,
		D_LightEnable = 46,
		D_DrawPrimitive = 70,
		D_SetStreamSource = 83,
		D_SetPixelShader = 88,
		B_Lock = 11,
		B_Unlock = 12,
	};
	uint32_t vb, tex;

	call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x8, 0x152, 0, g_out);
	vb = rd32(g_out);
	call(vb, B_Lock, 4, 0, 0, g_out, 0);
	for (uint32_t i = 0, m = rd32(g_out); i < 6; ++i) {
		uint32_t v = m + 36 * i;

		wr32(v, fbits(-0.5f + 0.2f * (float)i)),
			wr32(v + 4, fbits(i & 1 ? 0.5f : -0.5f)),
			wr32(v + 8, fbits(0.5f));
		wr32(v + 12, fbits(0.0f)), wr32(v + 16, fbits(0.0f)),
			wr32(v + 20, fbits(-1.0f)), wr32(v + 24, 0xff808080u);
	}
	call(vb, B_Unlock, 0);
	call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21, 1, g_out);
	tex = rd32(g_out);
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	uint32_t mx = galloc(64), w = galloc(64), lp = galloc(104),
		 ld = galloc(104), mat = galloc(68);
	for (uint32_t k = 0; k < 16; ++k) {
		wr32(mx + 4 * k, fbits(ident[k]));
		wr32(w + 4 * k, fbits(k % 5 == 0 ? 2.0f :
				      k == 13	 ? 3.0f :
						   ident[k]));
	}
	/*
	 * a point light and a directional one (D3DLIGHT8's 26 words), a
	 * material
	 */
	static const float P[26] = { 0,	   0.5f, 0.4f,	0.3f, 1,    0,	   0,
				     0,	   0,	 0.1f,	0.2f, 0.3f, 1,	   1.0f,
				     2.0f, 3.0f, 0,	0,    0,    12.0f, 1,
				     1.0f, 0.5f, 0.02f, 0,    0 };
	static const float D[26] = { 0, 0.7f, 0.6f, 0.5f,  1,	 0, 0,
				     0, 0,    0.1f, 0.1f,  0.1f, 1, 0,
				     0, 0,    0.3f, -0.8f, 0.2f, 0, 0,
				     0, 0,    0,    0,	   0 };
	for (uint32_t k = 0; k < 26; ++k) {
		wr32(lp + 4 * k, k ? fbits(P[k]) : 1u);
		wr32(ld + 4 * k, k ? fbits(D[k]) : 3u);
	}
	for (uint32_t k = 0; k < 17; ++k)
		wr32(mat + 4 * k, fbits(k < 16 ? 1.0f : 0.0f));
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	call(g_dev, D_SetTransform, 2, 2, mx);
	call(g_dev, D_SetTransform, 2, 3, mx);
	call(g_dev, D_SetMaterial, 1, mat);
	rs(137 /* LIGHTING */, 1), rs(28 /* FOGENABLE */, 1),
		rs(35 /* FOGTABLEMODE */, 3), rs(7 /* ZENABLE */, 1);
	d3d8_native_backend(&g_native_be);
	d3d8_zone_hook(zone_fn, 0);
	uint32_t sb = d3d8_state_bytes();
	uint8_t *s0 = (uint8_t *)malloc(sb), *sa = (uint8_t *)malloc(sb),
		*sbb = (uint8_t *)malloc(sb);
	static struct GfxDraw pa;
	char what[200];
	int same_all = 1;

	for (int pass = 0; pass < 3; ++pass) {
		/*
		 * the start: light 5 never set, light 2 off; a texture and a
		 * stream that are not the draw's
		 */
		call(g_dev, D_LightEnable, 2, 2, 0),
			call(g_dev, D_SetTexture, 2, 0, 0),
			call(g_dev, D_SetStreamSource, 3, 0, 0, 0);
		call(g_dev, D_SetVertexShader, 1, 0x112);
		call(g_dev, D_SetPixelShader, 1, 0);
		d3d8_state_save(s0);
		d3d8_state_hold(s0, 1);
		uint32_t asked0 = g_zone_asked;
		/*
		 * the calls as the game makes them (COM), then the same from
		 * the host
		 */
		uint32_t wv[26];

		for (uint32_t k = 0; k < 26; ++k)
			wv[k] = rd32(lp + 4 * k);
		uint32_t ww[16], dw[26];

		for (uint32_t k = 0; k < 16; ++k)
			ww[k] = rd32(w + 4 * k);
		for (uint32_t k = 0; k < 26; ++k)
			dw[k] = rd32(ld + 4 * k);
		for (int way = 0; way < 2; ++way) {
			d3d8_state_load(s0);
			g_z2_touch = 0;
			g_z2_traced = 0;
			d3d8_set_state_touch(z2_touch);
			d3d8_set_dp_trace(z2_trace, 0x1017df90u, 0x1017f3f0u);
			int n0 = g_last_draws;

			if (!way) {
				call(g_dev, D_LightEnable, 2, 2, 1);
				call(g_dev, D_SetLight, 2, 2, lp);
				call(g_dev, D_LightEnable, 2, 5, 1);
				call(g_dev, D_SetLight, 2, 0, ld);
				call(g_dev, D_SetVertexShader, 1, 0x152);
				call(g_dev, D_SetPixelShader, 1, 0);
				rs(34, 0xff102030u), rs(36, fbits(10.0f)),
					rs(37, fbits(100.0f)),
					rs(139, 0xff404040u);
				call(g_dev, D_SetTransform, 2, 256, w);
				rs(143, 1), rs(22, pass == 1 ? 2 : 3),
					rs(15, pass == 2),
					tss(0, 13, pass == 2 ? 3 : 1),
					tss(0, 14, 1);
				rs(27, pass == 1), rs(14, pass != 1),
					rs(47, (uint32_t)pass);
				call(g_dev, D_SetTexture, 2, 0, tex);
				call(g_dev, D_SetStreamSource, 3, 0, vb, 36);
				call(g_dev, D_DrawPrimitive, 3,
				     pass == 1 ? 5 : 4, 0, 2);
			} else {
				d3d8_host_light_enable(2, 1);
				d3d8_host_light(2, wv);
				d3d8_host_light_enable(5, 1);
				d3d8_host_light(0, dw);
				d3d8_host_vs(0x152);
				d3d8_host_ps(0);
				d3d8_host_rs(34, 0xff102030u),
					d3d8_host_rs(36, fbits(10.0f)),
					d3d8_host_rs(37, fbits(100.0f));
				d3d8_host_rs(139, 0xff404040u);
				d3d8_host_transform(256, ww);
				d3d8_host_rs(143, 1),
					d3d8_host_rs(22, pass == 1 ? 2 : 3),
					d3d8_host_rs(15, pass == 2);
				d3d8_host_tss(0, 13, pass == 2 ? 3 : 1);
				d3d8_host_tss(0, 14, 1);
				d3d8_host_rs(27, pass == 1),
					d3d8_host_rs(14, pass != 1),
					d3d8_host_rs(47, (uint32_t)pass);
				d3d8_host_texture(0, tex);
				d3d8_host_stream(0, vb, 36);
				d3d8_host_draw(pass == 1 ? 5 : 4, 0, 2);
			}
			d3d8_set_state_touch(NULL);
			d3d8_set_dp_trace(NULL, 0, 0);
			CHECK(g_last_draws == n0 + 1, "z2: one draw given (%s)",
			      way ? "host" : "COM");
			CHECK(g_z2_touch == 22,
			      "z2: the state touch at each set and draw (%s: %u)",
			      way ? "host" : "COM", g_z2_touch);
			CHECK(g_z2_traced == (way ? 0u : 1u) &&
				      (way || g_z2_site == 0),
			      "z2: the DrawPrimitive trace at the game's draw alone, its site out of the range (%s: %u, site %u)",
			      way ? "host" : "COM", g_z2_traced, g_z2_site);
			if (!way)
				memcpy(&pa, &g_last_draw, sizeof(pa)),
					d3d8_state_save(sa);
			else
				d3d8_state_save(sbb);
		}
		/*
		 * The uniforms' versions are counters: each run's sets take new
		 * ones. What they stand for is compared.
		 */
		memcpy(pa.u_ver, g_last_draw.u_ver, sizeof(pa.u_ver));
		int same = !memcmp(&pa, &g_last_draw, sizeof(pa));

		same_all &= same;
		CHECK(same,
		      "z2 pass %d: the host's packet byte for byte the COM calls' (lights %u, prim %u)",
		      pass, (unsigned int)g_last_draw.vs.nlights,
		      g_last_draw.prim);
		CHECK(!d3d8_state_diff(sa, sbb, what, sizeof(what)),
		      "z2 pass %d: the device's state after: %s", pass, what);
		CHECK(g_zone_asked == asked0 + 2 &&
			      g_last_draw.native == &g_zone_nat,
		      "z2 pass %d: the zone tag asked both ways (%u)", pass,
		      g_zone_asked - asked0);
		CHECK(g_last_draw.vs.nlights == 2 && g_last_draw.vs.lighting,
		      "z2 pass %d: two lights lit (%u)", pass,
		      (unsigned int)g_last_draw.vs.nlights);
		d3d8_state_load(s0);
		d3d8_state_hold(s0, 0);
	}
	/*
	 * FFXI_GPU_TIMES's sites: the host's draw (no guest stack) reports
	 * d3d8_set_host_site's, the COM's its guest stack's
	 */
	{
		const uint64_t site = 0x1017df901017e16cull;

		d3d8_test_gpu_sites(1);
		d3d8_set_host_site(site);
		call(g_dev, D_SetVertexShader, 1, 0x152);
		call(g_dev, D_SetTexture, 2, 0, tex);
		call(g_dev, D_SetStreamSource, 3, 0, vb, 36);
		int n0 = g_last_draws;

		d3d8_host_draw(4, 0, 2);
		CHECK(g_last_draws == n0 + 1 && g_last_draw.site == site,
		      "z2: the host's draw's site the host's (%08x %08x)",
		      (unsigned int)(g_last_draw.site >> 32),
		      (unsigned int)g_last_draw.site);
		call(g_dev, D_DrawPrimitive, 3, 4, 0, 2);
		CHECK(g_last_draws == n0 + 2 && g_last_draw.site != site,
		      "z2: the COM draw's site its guest stack's (%08x %08x)",
		      (unsigned int)(g_last_draw.site >> 32),
		      (unsigned int)g_last_draw.site);
		d3d8_test_gpu_sites(0);
		d3d8_set_host_site(0);
	}
	/*
	 * a light the device never had, enabled from the host: D3D's default
	 * (as LightEnable)
	 */
	{
		d3d8_host_light_enable(6, 1);
		d3d8_state_save(sa);
		call(g_dev, D_LightEnable, 2, 6, 0);
		call(g_dev, D_LightEnable, 2, 7, 1);
		d3d8_state_save(sbb);
		const uint32_t *a = (const uint32_t *)sa;
		(void)a;
		CHECK(d3d8_state_diff(sa, sbb, what, sizeof(what)) &&
			      strstr(what, "light[6]"),
		      "z2: the host's LightEnable of a light never set: the default light, as the COM's (%s)",
		      what);
		call(g_dev, D_LightEnable, 2, 7, 0);
	}
	free(s0);
	free(sa);
	free(sbb);
	d3d8_zone_hook(NULL, 0);
	call(g_dev, D_SetStreamSource, 3, 0, 0, 0);
	call(g_dev, D_SetTexture, 2, 0, 0);
	call(g_dev, D_SetVertexShader, 1, 0x152);
	rs(137, 0);
	rs(28, 0);
	call(vb, U_Release, 0);
	call(tex, U_Release, 0);
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
	printf("z2: the host's DrawBGModel calls against the COM thunks: %s\n",
	       same_all ? "the same packets" : "different");
}

/* LIGHTCACHE_BENCH's pass: nb lit draws, the second of two runs timed */
static void lc_bench(int nb, int colours, int on, uint32_t w[3][26])
{
	struct timespec t0, t1;

	d3d8_lightcache_set(on);
	for (int rep = 0; rep < 2; ++rep) {
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (int n = 0; n < nb; ++n) {
			for (int i = 0; colours && i < 3; ++i) {
				w[i][1] =
					fbits(0.2f + 0.001f * (float)(n & 255));
				d3d8_host_light((uint32_t)i, w[i]);
			}
			d3d8_host_draw(4, 0, 2);
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
	}
	printf("lightcache bench: %s, lever %s: %.1f ns a draw (%d draws)\n",
	       colours ? "a colour set a light a draw" : "static lights",
	       on ? "on" : "off",
	       ((double)(t1.tv_sec - t0.tv_sec) * 1e9 +
		(double)(t1.tv_nsec - t0.tv_nsec)) /
		       nb,
	       nb);
}

/*
 * build_draw's lights with the lightcache lever off and on: the same lit draw
 * both ways after every kind of store (a colour alone, the geometry, the VIEW
 * by SetTransform, MultiplyTransform, a state block's apply, the host's
 * setters, a default light, d3d8_state_load), each light's numbers the same
 * bits, the kept ones used when only a colour moved, and the dry check's count
 * of differences 0
 */
static int lc_same(const struct GfxDraw *a, const struct GfxDraw *b)
{
	if (a->vs.nlights != b->vs.nlights)
		return 0;
	for (int i = 0; i < a->vs.nlights; ++i) {
		const struct GfxLight *x = &a->u.light[i], *y = &b->u.light[i];

		if (a->vs.light_type[i] != b->vs.light_type[i] ||
		    memcmp(x->diffuse, y->diffuse, 48) ||
		    memcmp(x->pos, y->pos, 16) || memcmp(x->dir, y->dir, 16) ||
		    memcmp(x->att, y->att, 12) || memcmp(x->spot, y->spot, 8))
			return 0;
	}
	return 1;
}

static void light_checks(void)
{
	enum {
		D_MultiplyTransform = 39,
		D_SetStreamSource = 83,
		D_SetMaterial = 42,
		D_SetLight = 44,
		D_LightEnable = 46,
		D_BeginStateBlock = 52,
		D_EndStateBlock = 53,
		D_ApplyStateBlock = 54,
		D_DeleteStateBlock = 56,
		D_CreateVertexBuffer = 23,
		B_Lock = 11,
		B_Unlock = 12,
	};
	uint32_t vb;

	call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x8, 0x152, 0, g_out);
	vb = rd32(g_out);
	call(vb, B_Lock, 4, 0, 0, g_out, 0);
	for (uint32_t i = 0, m = rd32(g_out); i < 6; ++i) {
		uint32_t v = m + 36 * i;

		wr32(v, fbits(-0.5f + 0.2f * (float)i)),
			wr32(v + 4, fbits(i & 1 ? 0.5f : -0.5f)),
			wr32(v + 8, fbits(0.5f));
		wr32(v + 12, fbits(0.0f)), wr32(v + 16, fbits(0.0f)),
			wr32(v + 20, fbits(-1.0f)), wr32(v + 24, 0xff808080u);
	}
	call(vb, B_Unlock, 0);
	uint32_t xf = galloc(64), lt = galloc(104), mat = galloc(68);

	for (uint32_t k = 0; k < 17; ++k)
		wr32(mat + 4 * k, fbits(k < 16 ? 1.0f : 0.0f));
	/*
	 * light words: Type, Diffuse(4), Specular(4), Ambient(4), Position(3),
	 * Direction(3), Range, Falloff, Att0..2, Theta, Phi
	 */
	struct LightSpec {
		uint32_t type;
		float diff, pos[3], dir[3], range, theta, phi;
	} spec[3] = {
		{ 3, 0.7f, { 0, 0, 0 }, { 0.3f, -0.8f, 0.2f }, 0, 0, 0 },
		{ 1, 0.5f, { 1, 2, 3 }, { 0, 0, 0 }, 12, 0, 0 },
		{ 2, 0.9f, { -1, 4, 0.5f }, { 0.1f, -1, 0.3f }, 20, 0.4f, 1.1f }
	};
	void (*setl)(int, const struct LightSpec *, uint32_t) = NULL;
	(void)setl;
	float view[16] = { 0.8f, 0.6f, 0, 0, -0.6f, 0.8f, 0, 0,
			   0,	 0,    1, 0, 3,	    -2,	  5, 1 };
#define PUT_VIEW()                                        \
	do {                                              \
		for (uint32_t k = 0; k < 16; ++k)         \
			wr32(xf + 4 * k, fbits(view[k])); \
	} while (0)
#define PUT_LIGHT(i)                                                       \
	do {                                                               \
		const struct LightSpec *L = &spec[i];                      \
		for (uint32_t k = 0; k < 26; ++k)                          \
			wr32(lt + 4 * k, 0);                               \
		wr32(lt, L->type);                                         \
		for (uint32_t k = 1; k < 4; ++k)                           \
			wr32(lt + 4 * k, fbits(L->diff));                  \
		wr32(lt + 16, fbits(1.0f));                                \
		for (uint32_t k = 0; k < 3; ++k)                           \
			wr32(lt + 4 * (13 + k), fbits(L->pos[k])),         \
				wr32(lt + 4 * (16 + k), fbits(L->dir[k])); \
		wr32(lt + 4 * 19, fbits(L->range)),                        \
			wr32(lt + 4 * 21, fbits(1.0f)),                    \
			wr32(lt + 4 * 22, fbits(0.5f));                    \
		wr32(lt + 4 * 24, fbits(L->theta)),                        \
			wr32(lt + 4 * 25, fbits(L->phi));                  \
	} while (0)
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	PUT_VIEW();
	call(g_dev, D_SetTransform, 2, 2, xf);
	call(g_dev, D_SetTransform, 2, 3, xf);
	call(g_dev, D_SetMaterial, 1, mat);
	rs(137 /* LIGHTING */, 1);
	rs(7 /* ZENABLE */, 1);
	for (int i = 0; i < 3; ++i) {
		PUT_LIGHT(i);
		call(g_dev, D_SetLight, 2, (uint32_t)i, lt);
		call(g_dev, D_LightEnable, 2, (uint32_t)i, 1);
	}
	call(g_dev, D_SetVertexShader, 1, 0x152);
	call(g_dev, D_SetStreamSource, 3, 0, vb, 36);

	static struct GfxDraw off, on;
	uint64_t st0[3], st1[3];
	int same_all = 1, steps = 0, hits_colour = -1, mism = 0;

	d3d8_lightcache_set(0);
	CHECK(!d3d8_lightcache_get(),
	      "lightcache: off by default and when set 0");
	/*
	 * each step: change something, draw with the lever off (the reference),
	 * then on; and once more on (all kept)
	 */
	for (int step = 0; step < 14; ++step) {
		switch (step) {
		case 0: /* nothing changed since the setup */
			break;
		case 1: /* a colour alone: light 0's diffuse */
			spec[0].diff = 0.25f;
			PUT_LIGHT(0);
			call(g_dev, D_SetLight, 2, 0, lt);
			break;
		case 2: /* light 1 moved */
			spec[1].pos[0] = -3.0f;
			PUT_LIGHT(1);
			call(g_dev, D_SetLight, 2, 1, lt);
			break;
		case 3: /* light 0's direction */
			spec[0].dir[2] = -0.7f;
			PUT_LIGHT(0);
			call(g_dev, D_SetLight, 2, 0, lt);
			break;
		case 4: /* the spot's cone */
			spec[2].theta = 0.6f;
			spec[2].phi = 1.4f;
			PUT_LIGHT(2);
			call(g_dev, D_SetLight, 2, 2, lt);
			break;
		case 5: /* the VIEW by SetTransform */
			view[12] = 7.0f, view[0] = 0.6f, view[1] = 0.8f,
			view[4] = -0.8f, view[5] = 0.6f;
			PUT_VIEW();
			call(g_dev, D_SetTransform, 2, 2, xf);
			break;
		/*
		 * the same VIEW again, and the projection: nothing moved for
		 * the lights
		 */
		case 6:
			call(g_dev, D_SetTransform, 2, 2, xf),
				call(g_dev, D_SetTransform, 2, 3, xf);
			break;
		case 7: /* the VIEW by MultiplyTransform */
		{
			float t[16] = { 0, 1, 0, 0, -1,	  0, 0, 0,
					0, 0, 1, 0, 0.5f, 0, 0, 1 };
			for (uint32_t k = 0; k < 16; ++k)
				wr32(xf + 4 * k, fbits(t[k]));
			call(g_dev, D_MultiplyTransform, 2, 2, xf);
			break;
		}
		/*
		 * a state block applied: light 1 moved back and the VIEW set,
		 * both through the block
		 */
		case 8: {
			spec[1].pos[0] = 4.0f;
			PUT_LIGHT(1);
			call(g_dev, D_BeginStateBlock, 0);
			call(g_dev, D_SetLight, 2, 1, lt);
			float t[16] = { 1, 0, 0, 0, 0,	0, 1, 0,
					0, 1, 0, 0, -2, 1, 3, 1 };
			for (uint32_t k = 0; k < 16; ++k)
				wr32(xf + 4 * k, fbits(t[k]));
			call(g_dev, D_SetTransform, 2, 2, xf);
			call(g_dev, D_EndStateBlock, 1, g_out);
			uint32_t blk = rd32(g_out);

			call(g_dev, D_ApplyStateBlock, 1, blk);
			call(g_dev, D_DeleteStateBlock, 1, blk);
			break;
		}
		case 9: /* the host's setters */
		{
			uint32_t w[26];

			spec[0].dir[0] = -0.4f;
			PUT_LIGHT(0);
			for (uint32_t k = 0; k < 26; ++k)
				w[k] = rd32(lt + 4 * k);
			d3d8_host_light(0, w);
			uint32_t m[16] = { fbits(0), fbits(0), fbits(1),
					   0,	     fbits(1), 0,
					   0,	     0,	       0,
					   fbits(1), 0,	       0,
					   fbits(1), fbits(2), fbits(3),
					   fbits(1) };
			d3d8_host_transform(2, m);
			break;
		}
		case 10: /* a light never set, enabled: D3D's default one */
			call(g_dev, D_LightEnable, 2, 4, 1);
			break;
		case 11: /* a light off, another on */
			call(g_dev, D_LightEnable, 2, 1, 0),
				call(g_dev, D_LightEnable, 2, 3, 1);
			break;
		case 12: /* a type changed in place */
			spec[1].type = 2, spec[1].theta = 0.3f,
			spec[1].phi = 0.9f;
			PUT_LIGHT(1);
			call(g_dev, D_SetLight, 2, 1, lt);
			call(g_dev, D_LightEnable, 2, 1, 1);
			break;
		/*
		 * the whole state put back: d3d8_state_save / d3d8_state_load
		 */
		case 13: {
			uint32_t sb = d3d8_state_bytes();
			uint8_t *s = (uint8_t *)malloc(sb);

			d3d8_state_save(s);
			uint32_t m[16] = { fbits(1), 0, 0,	  0, 0,
					   fbits(1), 0, 0,	  0, 0,
					   fbits(1), 0, fbits(9), 0, 0,
					   fbits(1) };
			d3d8_host_transform(2, m);
			d3d8_host_draw(
				4, 0, 2); /* (a draw at the other VIEW, kept) */
			d3d8_state_load(s);
			free(s);
			break;
		}
		}
		d3d8_lightcache_set(0);
		int n0 = g_last_draws;

		d3d8_host_draw(4, 0, 2);
		CHECK(g_last_draws == n0 + 1,
		      "lightcache step %d: one draw off", step);
		memcpy(&off, &g_last_draw, sizeof(off));
		d3d8_lightcache_set(1);
		d3d8_lightcache_stats(st0);
		d3d8_host_draw(4, 0, 2);
		memcpy(&on, &g_last_draw, sizeof(on));
		d3d8_lightcache_stats(st1);
		int same = lc_same(&off, &on);

		same_all &= same;
		CHECK(same,
		      "lightcache step %d: the lights' numbers the same bits on and off (%u lights)",
		      step, (unsigned int)on.vs.nlights);
		if (step == 1)
			hits_colour = (int)(st1[1] - st0[1]);
		d3d8_host_draw(4, 0, 2);
		memcpy(&on, &g_last_draw, sizeof(on));
		d3d8_lightcache_stats(st0);
		CHECK(lc_same(&off, &on),
		      "lightcache step %d: and kept the draw after", step);
		CHECK(st0[1] - st1[1] == st0[0] - st1[0],
		      "lightcache step %d: every light kept the draw after (%llu of %llu)",
		      step, (unsigned long long)(st0[1] - st1[1]),
		      (unsigned long long)(st0[0] - st1[0]));
		CHECK(off.vs.nlights >= 2,
		      "lightcache step %d: lights lit (%u)", step,
		      (unsigned int)off.vs.nlights);
		steps++;
	}
	CHECK(hits_colour == 3,
	      "lightcache: a colour moved, all three lights kept (%d of 3)",
	      hits_colour);
	d3d8_lightcache_set(0);
	/*
	 * the dry check over the same steps' end state: both ways, the bytes
	 * compared
	 */
	setenv("FFXI_LIGHTCACHE_DRY", "1", 1);
	d3d8_lightcache_reset();
	d3d8_lightcache_set(0); /* (the dry check holds it on) */
	CHECK(d3d8_lightcache_get() && d3d8_lightcache_dry_get(),
	      "lightcache: the dry check turns it on");
	for (int k = 0; k < 4; ++k) {
		spec[0].diff = 0.1f * (float)k;
		PUT_LIGHT(0);
		call(g_dev, D_SetLight, 2, 0, lt);
		view[12] = (float)k;
		PUT_VIEW();
		call(g_dev, D_SetTransform, 2, 2, xf);
		d3d8_host_draw(4, 0, 2);
		d3d8_host_draw(4, 0, 2);
	}
	d3d8_lightcache_stats(st1);
	mism = (int)st1[2];
	CHECK(mism == 0 && st1[0] > 0 && st1[1] > 0,
	      "lightcache dry: %llu lights, %llu kept, %d differences (0 expected)",
	      (unsigned long long)st1[0], (unsigned long long)st1[1], mism);
	unsetenv("FFXI_LIGHTCACHE_DRY");
	d3d8_lightcache_set(0);
	/*
	 * the cost of a lit draw's lights (LIGHTCACHE_BENCH=n draws a pass,
	 * printed; d3d8.c's build_draw with the null back end): static lights,
	 * and the colour of each light set every draw as the game's material
	 * records do
	 */
	if (getenv("LIGHTCACHE_BENCH")) {
		int nb = atoi(getenv("LIGHTCACHE_BENCH"));
		uint32_t w[3][26];

		for (int i = 0; i < 3; ++i) {
			PUT_LIGHT(i);
			for (uint32_t k = 0; k < 26; ++k)
				w[i][k] = rd32(lt + 4 * k);
		}
		for (int colours = 0; colours < 2; ++colours)
			for (int on = 0; on < 2; ++on)
				lc_bench(nb, colours, on, w);
		d3d8_lightcache_set(0);
	}
	CHECK(!d3d8_lightcache_get() && same_all,
	      "lightcache: off again, %d steps the same", steps);
}

/*
 * --- the hoist (d3d8.c's R generation and hash, the S-key, the partial packet,
 * the note sections 5-9)
 * A back end of the test's stands in for gfx_gx.c's half (the S-index of
 * gfx_z4hoist.h, a record per packet key, find and run, the binding the whole
 * path makes): the packet key is the test's own copy of gfx_gx.c's zone4_key's
 * recipe over the packet the whole path built. Checked:
 *  - the generation g_rgen through every kind of store: V (read by value), the
 *    per-draw values and W do not move it; R's stores that change a value do
 *    (COM, host, state block, state load), one that does not change it does
 *    not; and r_hash is equal for equal R reached by different routes;
 *  - a draw the hoist takes is a draw made: no packet reaches the back end, the
 *    draw and vertex counts and the scene's books as the whole path's, and the
 *    lights' structure and the S-key as bound;
 *  - the dry check (one hit in 1: each hit goes the whole path and its packet,
 *    light set, per-draw values, scene and counts are compared with the
 *    hoist's): a fuzz of the device's state, each step a store of the game's or
 *    the body's kind, the S-key's completeness (no packet key differs where the
 *    S-key does not) and the partial packet's: 0 different, 0 incomplete;
 *  - the mutations (d3d8_zone4_test_mutation), each found by the dry check or
 *    the S-key's binding.
 */
static struct GfxNative g_hz_nat;
static int g_hz_owner, g_hz_list;
static void *g_hz_listp = &g_hz_list;
static const struct GfxNative *hz_zone(uint32_t vb, uint32_t mem, uint32_t size,
				       uint32_t first, uint32_t prim,
				       uint32_t count)
{
	(void)vb;
	(void)mem;
	(void)size;
	(void)first;
	(void)prim;
	(void)count;
	return &g_hz_nat;
}

struct HzRec {
	uint64_t pkey;
	struct Z4Head head;
	/* (the ways' mode: the record's slot in d3d8.c's handle table) */
	uint16_t zslot;
	/*
	 * (zpktfast 8, as gfx_gx.c's Z4Entry: the head's number, 0 not asked)
	 */
	uint16_t head_id;
};
/*
 * (zpktfast 8: gfx_gx.c's z4h_way_find under the lever, on the stand-in's
 * records) the heads' table, the packet held, the counts
 */
static int g_hz_heads;
static struct Z4Heads *g_hz_ht;
static struct Z4HeadHeld g_hz_held;
static uint64_t g_hz_heads_kept, g_hz_heads_given, g_hz_heads_bad;
static int
	/*
	 * the hoist found by the ways and not by the S-key: the whole hoist
	 * test is run in each
	 */
	g_hz_ways;
static uint64_t
	/* the packet key of the last draw the whole path made */
	g_hz_last_pkey;
static uint32_t g_hz_k;
static struct HzRec g_hz_rec[512];
static int g_hz_nrec;
static struct Z4SIndex g_hz_s;
static uint32_t g_hz_epoch = 1;
static uint64_t g_hz_runs, g_hz_bound, g_hz_rebind_tex, g_hz_incomplete,
	g_hz_whole;
static int g_hz_refuse;

/*
 * the test's own zone4_key over a packet (gfx_gx.c's recipe: the keys, the
 * textures as the key sees them, the samplers, the texture transforms of a
 * stage that reads them, the cull and z bias, the alpha reference, the entry,
 * the epoch)
 */
static uint64_t hz_pkey(const struct GfxDraw *d)
{
	struct Z4Hash h = { 0x811C9DC5u, 0x1B873593u };
	const struct GfxFsKey *k = &d->fs;
	const int n = k->nstages > 4 ? 4 : k->nstages;

	z4h_put(&h, &d->vs, sizeof(d->vs)), z4h_put(&h, k, sizeof(*k)),
		z4h_put(&h, &d->pipe, sizeof(d->pipe)),
		z4h_put(&h, &d->depth, sizeof(d->depth));
	for (int i = 0; i < n; ++i) {
		struct GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		z4h_ptr(&h, t);
		if (t) {
			z4h_u32(&h, t->w);
			z4h_u32(&h, t->h);
		}
		z4h_put(&h, &d->samp[i], sizeof(d->samp[i]));
		if (d->vs.ttf[i] & 0x7F)
			z4h_put(&h, d->u.texm[i], 64);
	}
	z4h_u32(&h, d->cull);
	z4h_u32(&h, (uint32_t)d->zbias);
	z4h_put(&h, &d->u.params[1], 4); /* (the alpha reference) */
	z4h_ptr(&h, d->native->owner), z4h_ptr(&h, d->native->list),
		z4h_u32(&h, d->native->nverts), z4h_u32(&h, g_hz_epoch);
	return z4h_done(&h);
}
static uint64_t hz_texsig(const struct GfxDraw *d, uint64_t tsig)
{
	struct Z4Hash h = { 0x1F83D9ABu, 0x5BE0CD19u };
	const int n = d->fs.nstages > 4 ? 4 : d->fs.nstages;

	z4h_put(&h, &tsig, 8);
	for (int i = 0; i < n; ++i) {
		struct GfxTex *t = d->fs.st[i].tex == 1 ? d->tex[i] : NULL;

		z4h_ptr(&h, t);
		if (t)
			z4h_u32(&h, t->w), z4h_u32(&h, t->h),
				z4h_u32(&h, (uint32_t)t->id);
	}
	return z4h_done(&h);
}
static struct HzRec *hz_find_rec(uint64_t pkey)
{
	for (int i = 0; i < g_hz_nrec; ++i)
		if (g_hz_rec[i].pkey == pkey)
			return &g_hz_rec[i];
	return NULL;
}
static int hz_find(uint64_t skey, uint64_t tsig, struct GfxDraw *hd,
		   uint64_t *pkey)
{
	const struct Z4SSlot *sl = z4s_find(&g_hz_s, skey);

	if (!sl)
		return 0;
	struct HzRec *r = hz_find_rec(sl->pkey);

	if (!r)
		return 0;
	z4_head_to(hd, &r->head);
	g_hz_held.pkt = NULL;
	if (hz_texsig(hd, tsig) != sl->tsig)
		return -1;
	*pkey = sl->pkey;
	return 1;
}
static int hz_run(struct GfxDraw *hd, const struct GfxNative *zone,
		  uint64_t pkey, uint32_t prim, uint32_t n)
{
	(void)hd;
	(void)zone;
	(void)prim;
	(void)n;
	if (g_hz_refuse || !hz_find_rec(pkey))
		return 0;
	g_hz_runs++;
	return 1;
}
/*
 * the ways' side of the stand-in back end: the record `rec` (a HzRec) as the
 * partial packet's keys, its packet key and its Z1 entry; the run; the Z1
 * entry's GfxNative from the entry
 */
static int hz_way_find(void *rec, struct GfxDraw *hd, uint64_t *pkey,
		       const void **owner)
{
	struct HzRec *r = (struct HzRec *)rec;

	if (g_hz_heads) {
		if (!g_hz_ht)
			g_hz_ht = (struct Z4Heads *)calloc(1, sizeof(*g_hz_ht));
		if (!r->head_id)
			r->head_id = (uint16_t)z4_heads_id(g_hz_ht, &r->head);
		if (r->head_id != Z4_HEAD_NONE) {
			g_hz_heads_kept += (uint64_t)z4_head_give(
				hd, g_hz_ht, r->head_id, &g_hz_held, 0);
			g_hz_heads_given++;
			g_hz_heads_bad += !z4_head_same(hd, &r->head);
			*pkey = r->pkey, *owner = &g_hz_owner;
			return 1;
		}
	}
	z4_head_to(hd, &r->head);
	g_hz_held.pkt = NULL;
	*pkey = r->pkey, *owner = &g_hz_owner;
	return 1;
}
static uint64_t
	/*
	 * the packet key of the record the last hit by a
	 * way ran
	 */
	g_hz_last_run_pkey;
static int hz_way_run(struct GfxDraw *hd, const struct GfxNative *zone,
		      void *rec, uint32_t prim, uint32_t n)
{
	(void)hd;
	(void)zone;
	(void)prim;
	(void)n;
	if (g_hz_refuse)
		return 0;
	g_hz_runs++;
	g_hz_last_run_pkey = ((const struct HzRec *)rec)->pkey;
	return 1;
}
static const struct GfxNative *hz_native(const void *owner)
{
	return owner == &g_hz_owner ? &g_hz_nat : NULL;
}
static struct D3d8Z4Fns g_hz_fns = { &g_hz_epoch, hz_find, hz_run, NULL,
				     NULL,	  NULL,	   NULL };
/*
 * the books emptied: every record given up (its slot given back, as zone4_drop
 * does: a way that named one is stale), the S-index empty
 */
static void hz_books_reset(void)
{
	for (int i = 0; i < g_hz_nrec; ++i)
		if (g_hz_rec[i].zslot)
			zp_unref(d3d8_zone4_handles(), g_hz_rec[i].zslot),
				g_hz_rec[i].zslot = 0;
	memset(&g_hz_s, 0, sizeof(g_hz_s));
	g_hz_nrec = 0;
	g_hz_epoch++;
}
/*
 * gfx_gx.c's z4h_after: the whole path's draw binds the S-key it was left to
 * the packet key
 */
static void hz_after(const struct GfxDraw *d)
{
	if (d->native)
		g_hz_last_pkey = hz_pkey(d);
	const struct D3d8Z4Pend *p = d3d8_zone4_pending();

	if (!p)
		return;
	g_hz_whole++;
	const uint64_t pk = hz_pkey(d), ts = p->way ? 0 : hz_texsig(d, p->tsig);

	if (p->dry)
		d3d8_zone4_dry_pkey(pk, 0);
	if (p->way) {
		/*
		 * (gfx_gx.c's z4h_after_way) the record the whole path found,
		 * bound to the way by a handle; the way's own record under the
		 * very tag and another found now: the tag is incomplete (or the
		 * textures moved)
		 */
		struct HzRec *r = hz_find_rec(pk);
		int same = 0;
		const struct HzRec *oe =
			(const struct HzRec *)d3d8_zone4_way_old(p, &same);
		if (oe && oe != r)
			same ? g_hz_incomplete++ : g_hz_rebind_tex++;
		if (!r && g_hz_nrec < 512) {
			r = &g_hz_rec[g_hz_nrec++];
			memset(r, 0, sizeof(*r));
			r->pkey = pk;
		}
		if (!r)
			return;
		z4_head_of(&r->head, d);
		r->head_id = 0;
		const uint32_t slot =
			zp_ref(d3d8_zone4_handles(), &r->zslot, r);
		if (!slot)
			return;
		d3d8_zone4_way_bind(p, slot);
		g_hz_bound++;
		return;
	}
	const struct Z4SSlot *old = z4s_find(&g_hz_s, p->skey);

	if (old && old->pkey != pk)
		old->tsig != ts ? g_hz_rebind_tex++ : g_hz_incomplete++;
	struct HzRec *r = hz_find_rec(pk);

	if (!r && g_hz_nrec < 512) {
		r = &g_hz_rec[g_hz_nrec++];
		memset(r, 0, sizeof(*r));
		r->pkey = pk;
	}
	if (!r)
		return;
	z4_head_of(&r->head, d);
	r->head_id = 0;
	struct Z4SSlot *sl = z4s_place(&g_hz_s, p->skey);

	sl->skey = p->skey;
	sl->pkey = pk;
	sl->tsig = ts;
	g_hz_bound++;
}

static uint32_t g_hz_rng = 0x2545F491u;
static uint32_t hz_rand(uint32_t n)
{
	g_hz_rng ^= g_hz_rng << 13, g_hz_rng ^= g_hz_rng >> 17,
		g_hz_rng ^= g_hz_rng << 5;
	return n ? g_hz_rng % n : g_hz_rng;
}

static uint32_t g_hz_vb[3], g_hz_tex[3], g_hz_lw, g_hz_ww[3], g_hz_mat;
static int g_hz_hits, g_hz_tries;
/*
 * the body's draw: the hoist's hook, else the whole path (as host/gxworld.c's
 * submesh loop)
 */
static int hz_draw(void)
{
	g_hz_tries++;
	struct ZpModel *m = NULL;

	if (g_hz_ways) {
		m = d3d8_zone4_model_find(0x4000, 0x5000, 1);
		if (!m)
			m = d3d8_zone4_model_make(0x4000, 0x5000, 1, 8, 0);
	}
	int r = g_hz_ways ? d3d8_host_zone4_way(4, 2, m, g_hz_k) :
			    d3d8_host_zone4_draw(4, 2);
	if (!r)
		d3d8_host_draw(4, 0, 2);
	g_hz_hits += r;
	return r;
}

static void hz_words(uint32_t *w, uint32_t gp, uint32_t n)
{
	for (uint32_t k = 0; k < n; ++k)
		w[k] = rd32(gp + 4 * k);
}

/* one random store of the game's or the body's kind, by COM or from the host */
static int
	/*
	 * the mutation runs: values of two kinds only, so that a state comes
	 * round again and a binding is found
	 */
	g_hz_small;
static void hz_step(void)
{
	enum {
		D_SetMaterial = 42,
		D_SetLight = 44,
		D_LightEnable = 46,
		D_BeginStateBlock = 52,
		D_EndStateBlock = 53,
		D_ApplyStateBlock = 54,
		D_CaptureStateBlock = 55,
		D_DeleteStateBlock = 56,
		D_CreateStateBlock = 57,
		D_SetStreamSource = 83,
		D_SetIndices = 85,
	};
	static const uint16_t rsidx[] = {
		7,   8,	  9,   14,  15,	 19,  20,  22, 23, 24,	25,  27,  28,
		29,  35,  47,  48,  52,	 53,  57,  58, 59, 137, 140, 141, 142,
		143, 145, 146, 147, 148, 168, 171, 34, 36, 37,	38,  60,  139
	};
	static const uint8_t tssidx[] = { 1,  2,  3,  4,  5,  6,  11,
					  13, 14, 15, 16, 17, 18, 20,
					  21, 24, 25, 26, 27, 28 };
	const int com = (int)hz_rand(2);
	uint32_t w[26];

	switch (hz_rand(16)) {
	case 0:
	case 1: {
		uint32_t i = rsidx[hz_rand(ARRAY_SIZE(rsidx))],
			 v = g_hz_small ? 1 + hz_rand(2) : hz_rand(5);
		if (i == 34 || i == 60 || i == 139)
			v = hz_rand(0xFFFFFFFFu);
		if (i == 36 || i == 37 || i == 38)
			v = fbits((float)hz_rand(100));
		com ? (void)call(g_dev, 50, 2, i, v) : d3d8_host_rs(i, v);
		break;
	}
	case 2:
	case 3: {
		uint32_t st = hz_rand(4), t = tssidx[hz_rand(sizeof(tssidx))],
			 v = g_hz_small ? 2 + hz_rand(2) : hz_rand(5);
		com ? (void)call(g_dev, 63, 3, st, t, v) :
		      d3d8_host_tss(st, t, v);
		break;
	}
	case 4: {
		uint32_t st = hz_rand(3),
			 h = hz_rand(4) ? g_hz_tex[hz_rand(3)] : 0;
		com ? (void)call(g_dev, 61, 2, st, h) :
		      d3d8_host_texture(st, h);
		break;
	}
	case 5: {
		uint32_t st = hz_rand(3), vb = g_hz_vb[hz_rand(3)];

		com ? (void)call(g_dev, D_SetStreamSource, 3, st, vb, 36u) :
		      d3d8_host_stream(st, vb, 36);
		d3d8_host_stream(0, g_hz_vb[hz_rand(3)],
				 36); /* (stream 0 stays a zone buffer's) */
		break;
	}
	case 6: {
		/*
		 * a light: the sun's slot set again (as the body does each
		 * submesh), its type, colour or direction changed, enabled or
		 * off
		 */
		uint32_t slot = hz_rand(5);

		hz_words(w, g_hz_lw, 26);
		w[0] = hz_rand(3) ? 3u : 1u;
		w[1] = fbits(0.1f * (float)hz_rand(9));
		w[17] = fbits(0.5f - 0.1f * (float)hz_rand(5));
		for (uint32_t k = 0; k < 26; ++k)
			wr32(g_hz_lw + 4 * k, w[k]);
		com ? (void)call(g_dev, D_SetLight, 2, slot, g_hz_lw) :
		      d3d8_host_light(slot, w);
		if (hz_rand(3))
			com ? (void)call(g_dev, D_LightEnable, 2, slot, 1u) :
			      d3d8_host_light_enable(slot, 1);
		break;
	}
	case 7: {
		uint32_t slot = hz_rand(5), on = hz_rand(2);

		com ? (void)call(g_dev, D_LightEnable, 2, slot, on) :
		      d3d8_host_light_enable(slot, (int)on);
		break;
	}
	case 8: {
		/* the world (the instance's), the view, the projection */
		uint32_t m[16];

		for (uint32_t k = 0; k < 16; ++k)
			m[k] = fbits(
				k % 5 == 0 ? 1.0f + 0.25f * (float)hz_rand(3) :
				k >= 12 && k < 15 ? 0.5f * (float)hz_rand(5) :
						    0.0f);
		uint32_t ts = hz_rand(3) == 0 ? 3u : hz_rand(2) ? 0x100u : 2u;

		if (ts == 3)
			m[11] = fbits(hz_rand(2) ? 1.0f : 0.0f);
		if (ts == 0x100 && hz_rand(2))
			d3d8_host_transform(ts, m);
		else {
			for (uint32_t k = 0; k < 16; ++k)
				wr32(g_hz_ww[0] + 4 * k, m[k]);
			call(g_dev, 37, 2, ts, g_hz_ww[0]);
		}
		break;
	}
	case 9: {
		uint32_t m[16];

		for (uint32_t k = 0; k < 16; ++k)
			m[k] = fbits(k % 5 == 0		  ? 1.0f :
				     k == 12 + hz_rand(3) ? 0.5f :
							    0.0f);
		d3d8_host_transform(16 + hz_rand(8),
				    m); /* (a texture transform) */
		break;
	}
	case 10: {
		for (uint32_t k = 0; k < 17; ++k)
			wr32(g_hz_mat + 4 * k,
			     fbits(k < 16 ? 0.25f * (float)hz_rand(5) : 0.0f));
		com ? (void)call(g_dev, D_SetMaterial, 1, g_hz_mat) : (void)0;
		if (!com) {
			uint32_t mm[17];

			hz_words(mm, g_hz_mat, 17);
			d3d8_host_material(mm);
		}
		break;
	}
	case 11: {
		/*
		 * a state block: created from the device now, a store, applied
		 * after another
		 */
		call(g_dev, D_CreateStateBlock, 2, 1u, g_out);
		uint32_t sb = rd32(g_out);

		d3d8_host_rs(22, 1 + hz_rand(3)),
			d3d8_host_tss(1, 1, hz_rand(5)),
			d3d8_host_light_enable(1, (int)hz_rand(2));
		call(g_dev, D_ApplyStateBlock, 1, sb);
		call(g_dev, D_DeleteStateBlock, 1, sb);
		break;
	}
	case 12: {
		/*
		 * a state block recorded: the stores go to it; not the device;
		 * applied
		 */
		call(g_dev, D_BeginStateBlock, 0);
		d3d8_host_rs(7, hz_rand(2)), d3d8_host_tss(0, 4, hz_rand(5)),
			d3d8_host_texture(1, g_hz_tex[hz_rand(3)]);
		call(g_dev, D_EndStateBlock, 1, g_out);
		uint32_t sb = rd32(g_out);

		if (hz_rand(2))
			call(g_dev, D_ApplyStateBlock, 1, sb);
		call(g_dev, D_DeleteStateBlock, 1, sb);
		break;
	}
	case 13: {
		uint32_t vp[6] = { 0,	0,	     256u + 128u * hz_rand(2),
				   256, fbits(0.0f), fbits(1.0f) };
		for (int k = 0; k < 6; ++k)
			wr32(g_hz_ww[1] + 4u * (uint32_t)k, vp[k]);
		call(g_dev, D_SetViewport, 1, g_hz_ww[1]);
		break;
	}
	case 14:
		call(g_dev, D_SetIndices, 2, 0u, hz_rand(2));
		break;
	default:
		/*
		 * (a frame ends now and then: a draw the fuzz made an effect or
		 * an interface ends the scene, and a hit is steady-state only)
		 */
		if (!hz_rand(6)) {
			call(g_dev, D_Present, 4, 0, 0, 0, 0);
			call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
			viewport(0, 0, 512, 512);
		}
		g_hz_k = hz_rand(2);
		hz_draw();
		if (hz_rand(4))
			/*
			 * (again: the second finds the binding the first made)
			 */
			hz_draw();
		break;
	}
}

/*
 * A stage state set by COM and from the host: R's generation and hash move,
 * but for stage 0's ADDRESSU and ADDRESSV, which are V. The count wrong.
 */
static unsigned int hz_tss_check(uint32_t st, uint32_t ty)
{
	const int vv = st == 0 && (ty == 13 || ty == 14);
	unsigned int bad = 0;

	for (int com = 0; com < 2; ++com) {
		const uint32_t val =
			0x00765432u + st * 64 + ty + (uint32_t)com * 5003u;
		uint32_t g0x, g1x;
		uint64_t h0x, h1x, lx;

		d3d8_zone4_test_state(&g0x, &h0x, &lx);
		if (com)
			call(g_dev, 63, 3, st, ty, val);
		else
			d3d8_host_tss(st, ty, val);
		d3d8_zone4_test_state(&g1x, &h1x, &lx);
		if (vv ? (g1x != g0x || h1x != h0x) :
			 (g1x != g0x + 1 || h1x == h0x)) {
			bad++;
			printf("  stage state %u/%u (%s): generation %u -> %u\n",
			       st, ty, com ? "COM" : "host", g0x, g1x);
		}
	}
	return bad;
}

/*
 * the hoist's test set up: the zone buffers and textures (made once), the
 * hooks, the world's target, an identity world, view and projection, FVF 0x152
 * from stream 0 and the sun's light (hz_teardown takes the hooks away)
 */
static void hz_setup(void)
{
	enum {
		D_CreateVertexBuffer = 23,
		B_Lock = 11,
		B_Unlock = 12,
	};
	for (int b = 0; b < 3 && !g_hz_vb[2]; ++b) {
		call(g_dev, D_CreateVertexBuffer, 5, 6 * 36, 0x8, 0x152, 0,
		     g_out);
		g_hz_vb[b] = rd32(g_out);
		call(g_hz_vb[b], B_Lock, 4, 0, 0, g_out, 0);
		for (uint32_t i = 0, m = rd32(g_out); i < 6; ++i) {
			uint32_t v = m + 36 * i;

			wr32(v, fbits(-0.5f + 0.2f * (float)i)),
				wr32(v + 4, fbits(i & 1 ? 0.5f : -0.5f)),
				wr32(v + 8, fbits(0.5f));
			wr32(v + 12, fbits(0.0f)), wr32(v + 16, fbits(0.0f)),
				wr32(v + 20, fbits(-1.0f)),
				wr32(v + 24, 0xff808080u);
		}
		call(g_hz_vb[b], B_Unlock, 0);
		call(g_dev, D_CreateTexture, 7, 64, 64, 4, 0, 21, 1, g_out);
		g_hz_tex[b] = rd32(g_out);
	}
	if (!g_hz_lw)
		g_hz_lw = galloc(104), g_hz_mat = galloc(68),
		g_hz_ww[0] = galloc(64), g_hz_ww[1] = galloc(24),
		g_hz_ww[2] = galloc(64);
	static const float D[26] = { 0, 0.7f, 0.6f, 0.5f,  1,	 0, 0,
				     0, 0,    0.1f, 0.1f,  0.1f, 1, 0,
				     0, 0,    0.3f, -0.8f, 0.2f, 0, 0,
				     0, 0,    0,    0,	   0 };
	for (uint32_t k = 0; k < 26; ++k)
		wr32(g_hz_lw + 4 * k, k ? fbits(D[k]) : 3u);
	memset(&g_hz_nat, 0, sizeof(g_hz_nat));
	g_hz_nat.zone = 1, g_hz_nat.nverts = 6, g_hz_nat.owner = &g_hz_owner,
	g_hz_nat.list = &g_hz_listp;
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	for (uint32_t k = 0; k < 16; ++k)
		wr32(g_hz_ww[0] + 4 * k, fbits(ident[k]));
	call(g_dev, D_SetTransform, 2, 256, g_hz_ww[0]),
		call(g_dev, D_SetTransform, 2, 2, g_hz_ww[0]),
		call(g_dev, D_SetTransform, 2, 3, g_hz_ww[0]);
	d3d8_native_backend(&g_native_be);
	d3d8_zone_hook(hz_zone, 0);
	d3d8_host_vs(0x152), d3d8_host_ps(0),
		d3d8_host_stream(0, g_hz_vb[0], 36);
	call(g_dev, 83, 3, 0u, g_hz_vb[0], 36u);
	call(g_dev, 50, 2, 137u, 1u);
	call(g_dev, 50, 2, 7u, 1u);
	call(g_dev, 50, 2, 143u, 1u);
	{
		const uint32_t v[26] = { 3,	      fbits(0.7f),
					 fbits(0.6f), fbits(0.5f),
					 fbits(1),    0,
					 0,	      0,
					 0,	      fbits(0.1f),
					 fbits(0.1f), fbits(0.1f),
					 fbits(1),    0,
					 0,	      0,
					 fbits(0.3f), fbits(-0.8f),
					 fbits(0.2f), 0,
					 0,	      0,
					 0,	      0,
					 0,	      0 };

		d3d8_host_light(0, v);
	}
	d3d8_host_light_enable(0, 1);
	g_hook_scene_draw = hz_after;
	g_hz_fns.way_find = g_hz_ways ? hz_way_find : NULL,
	g_hz_fns.way_run = g_hz_ways ? hz_way_run : NULL;
	d3d8_zone_native_hook(g_hz_ways ? hz_native : NULL);
	d3d8_zone4_ways_set(g_hz_ways);
	d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
}

static void hz_teardown(void)
{
	d3d8_zone4_hoist_hook(NULL, 0, 0);
	g_hook_scene_draw = NULL;
	d3d8_zone_hook(NULL, 0);
	d3d8_zone_native_hook(NULL);
	d3d8_native_backend(NULL);
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	viewport(0, 0, 640, 480);
}

static void hoist_checks(void)
{
	hz_setup();

	/*
	 * --- the generation and the hash through every kind of store (the
	 * S-key's: the ways' read set is ways_checks'; this block starts from
	 * the state the test found, which the first pass left) ---
	 */
	g_hz_runs = 0;
	if (!g_hz_ways) {
		uint32_t g0, g1;
		uint64_t h0, h1, l0, l1;

		d3d8_zone4_test_state(&g0, &h0, &l0);
		/* V and the per-draw values: no move */
		d3d8_host_rs(22, 1), d3d8_host_rs(14, 0), d3d8_host_rs(15, 1),
			d3d8_host_rs(27, 1), d3d8_host_rs(47, 3),
			d3d8_host_rs(143, 0);
		d3d8_host_tss(0, 13, 3);
		d3d8_host_tss(0, 14, 3);
		d3d8_host_texture(0, g_hz_tex[1]);
		d3d8_host_stream(0, g_hz_vb[1], 36);
		d3d8_host_rs(34, 0x123456u), d3d8_host_rs(36, fbits(2.0f)),
			d3d8_host_rs(37, fbits(9.0f)),
			d3d8_host_rs(38, fbits(0.5f));
		d3d8_host_rs(60, 0x80402010u);
		d3d8_host_rs(139, 0x10203040u);
		{
			const uint32_t v[16] = { fbits(2), 0, 0,	0, 0,
						 fbits(2), 0, 0,	0, 0,
						 fbits(2), 0, fbits(1), 0, 0,
						 fbits(1) };

			d3d8_host_transform(0x100, v);
		}
		{
			const uint32_t v[16] = { fbits(1), 0, 0,	0, 0,
						 fbits(1), 0, 0,	0, 0,
						 fbits(1), 0, fbits(3), 0, 0,
						 fbits(1) };

			d3d8_host_transform(2, v);
		}
		{
			const uint32_t v[16] = { fbits(1), 0,	     0, 0, 0,
						 fbits(1), 0,	     0, 0, 0,
						 fbits(1), fbits(1), 0, 0, 0,
						 0 };

			d3d8_host_transform(3, v);
		}
		{
			uint32_t mm[17];

			for (int k = 0; k < 17; ++k)
				mm[k] = fbits(k < 16 ? 0.5f : 0.0f);
			d3d8_host_material(mm);
		}
		viewport(0, 0, 256, 256);
		d3d8_zone4_test_state(&g1, &h1, &l1);
		CHECK(g1 == g0 && h1 == h0,
		      "hoist: V, the per-draw values and W do not move R's generation (%u -> %u) or hash",
		      g0, g1);
		viewport(0, 0, 512, 512);
		/* the lights' values (not their structure) */
		{
			uint32_t lw[26] = { 3,		 fbits(0.2f),
					    fbits(0.2f), fbits(0.2f),
					    fbits(1),	 0,
					    0,		 0,
					    0,		 fbits(0.1f),
					    fbits(0.1f), fbits(0.1f),
					    fbits(1),	 0,
					    0,		 0,
					    fbits(0.3f), fbits(-0.8f),
					    fbits(0.2f), 0,
					    0,		 0,
					    0,		 0,
					    0,		 0 };
			d3d8_host_light(0, lw);
			d3d8_zone4_test_state(&g1, &h1, &l1);
			CHECK(g1 == g0 && l1 == l0,
			      "hoist: a light's colour is not R's nor the lights' structure");
			lw[0] = 1;
			d3d8_host_light(0, lw);
			d3d8_zone4_test_state(&g1, &h1, &l1);
			CHECK(l1 != l0,
			      "hoist: a light's type is the lights' structure");
			lw[0] = 3;
			d3d8_host_light(0, lw);
			d3d8_host_light_enable(0, 0);
			d3d8_zone4_test_state(&g1, &h1, &l1);
			CHECK(l1 != l0,
			      "hoist: a light's enable is the lights' structure");
			d3d8_host_light_enable(0, 1);
			d3d8_zone4_test_state(&g1, &h1, &l1);
			CHECK(l1 == l0, "hoist: the structure back");
		}
		/*
		 * R: each store that changes a value moves the generation,
		 * once; the same value again does not
		 */
		static const struct {
			const char *what;
		} kinds[] = { { "a render state (COM)" },
			      { "a render state (host)" },
			      { "a stage state (COM)" },
			      { "a stage state (host)" },
			      { "a stage 1 texture (COM)" },
			      { "a stage 1 texture (host)" },
			      { "stream 1 (host)" },
			      { "a texture transform (host)" } };
		for (int way = 0; way < 8; ++way) {
			d3d8_zone4_test_state(&g0, &h0, &l0);
			for (int rep = 0; rep < 2; ++rep) {
				switch (way) {
				case 0:
					call(g_dev, 50, 2, 8u, rep ? 2u : 2u);
					break;
				case 1:
					d3d8_host_rs(9, 1);
					break;
				case 2:
					call(g_dev, 63, 3, 0u, 4u, 5u);
					break;
				case 3:
					d3d8_host_tss(1, 1, 4);
					break;
				case 4:
					call(g_dev, 61, 2, 1u, g_hz_tex[2]);
					break;
				case 5:
					d3d8_host_texture(2, g_hz_tex[0]);
					break;
				case 6:
					d3d8_host_stream(1, g_hz_vb[2], 36);
					break;
				default: {
					const uint32_t v[16] = {
						fbits(1), 0, 0,	       0, 0,
						fbits(1), 0, 0,	       0, 0,
						fbits(1), 0, fbits(1), 0, 0,
						fbits(1)
					};

					d3d8_host_transform(17, v);
				} break;
				}
				d3d8_zone4_test_state(&g1, &h1, &l1);
				if (!rep)
					CHECK(g1 == g0 + 1 && h1 != h0,
					      "hoist: %s moves R's generation and hash (%u -> %u)",
					      kinds[way].what, g0, g1);
				else
					CHECK(g1 == g0 + 1,
					      "hoist: %s again with the same value does not move it again (%u)",
					      kinds[way].what, g1);
			}
		}
		/*
		 * every render state and every stage state by index: R's (the
		 * generation and the hash move, COM and host stores alike) or
		 * V's or a per-draw value's (neither moves), and the same value
		 * again moves nothing; the device put back after
		 */
		{
			const uint32_t nb = d3d8_state_bytes();
			uint8_t *keep = (uint8_t *)malloc(nb);

			d3d8_state_save(keep);
			static const uint8_t not_r[] = { 14, 15, 22,  27,
							 34, 36, 37,  38,
							 47, 60, 139, 143 };
			unsigned int bad = 0, seen = 0;

			for (uint32_t i = 0; i < 256; ++i) {
				int vv = 0;

				for (unsigned int k = 0; k < sizeof(not_r); ++k)
					vv |= not_r[k] == i;
				for (int com = 0; com < 2; ++com) {
					uint32_t g0x, g1x, g2x;
					uint64_t h0x, h1x, h2x, lx;

					d3d8_zone4_test_state(&g0x, &h0x, &lx);
					const uint32_t val =
						0x01234567u + i +
						(uint32_t)com * 977u;
					com ? (void)call(g_dev, 50, 2, i, val) :
					      d3d8_host_rs(i, val);
					d3d8_zone4_test_state(&g1x, &h1x, &lx);
					com ? (void)call(g_dev, 50, 2, i, val) :
					      d3d8_host_rs(i, val);
					d3d8_zone4_test_state(&g2x, &h2x, &lx);
					seen++;
					if (vv ? (g1x != g0x || h1x != h0x) :
						 (g1x != g0x + 1 || h1x == h0x))
						bad++, printf("  render state %u (%s): generation %u -> %u, hash %s\n",
							      i,
							      com ? "COM" :
								    "host",
							      g0x, g1x,
							      h1x == h0x ?
								      "same" :
								      "moved");
					if (g2x != g1x || h2x != h1x)
						bad++, printf("  render state %u again with the same value moved R\n",
							      i);
				}
			}
			CHECK(bad == 0 && seen == 512,
			      "hoist: each of the 256 render states by index is R's or not as the key says (%u wrong)",
			      bad);
			bad = seen = 0;
			for (uint32_t st = 0; st < 8; ++st)
				for (uint32_t ty = 0; ty < 32; ++ty) {
					bad += hz_tss_check(st, ty);
					seen += 2;
				}
			CHECK(bad == 0 && seen == 512,
			      "hoist: each of the 8 x 32 stage states by index is R's or not as the key says (%u wrong)",
			      bad);
			d3d8_state_load(keep);
			free(keep);
		}
		/* equal R by different routes: the same hash */
		{
			uint32_t ga, gb;
			uint64_t ha, hb, la, lb;

			d3d8_host_rs(8, 3), d3d8_host_tss(1, 1, 1),
				d3d8_host_texture(1, 0),
				d3d8_host_texture(2, 0),
				d3d8_host_stream(1, 0, 0);
			{
				const uint32_t v[16] = { fbits(1), 0, 0, 0, 0,
							 fbits(1), 0, 0, 0, 0,
							 fbits(1), 0, 0, 0, 0,
							 fbits(1) };

				d3d8_host_transform(17, v);
			}
			d3d8_zone4_test_state(&ga, &ha, &la);
			call(g_dev, 50, 2, 8u, 2u),
				call(g_dev, 63, 3, 1u, 1u, 4u),
				call(g_dev, 61, 2, 1u, g_hz_tex[1]);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb != ha, "hoist: R changed: the hash changed");
			call(g_dev, 50, 2, 8u, 3u), d3d8_host_tss(1, 1, 1),
				d3d8_host_texture(1, 0);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb == ha && gb != ga,
			      "hoist: the same R by another route: the same hash, a later generation");
			/*
			 * a state block: created, R changed, applied: back to
			 * the hash; a state load (saved state put back)
			 * likewise
			 */
			call(g_dev, 57, 2, 1u, g_out);
			uint32_t sb = rd32(g_out);

			d3d8_host_rs(9, 3);
			d3d8_host_tss(2, 4, 3);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb != ha, "hoist: R changed again");
			const uint32_t gbefore = gb;

			call(g_dev, 54, 1, sb);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb == ha && gb > gbefore,
			      "hoist: a state block's apply: R's generation moved, the hash as before");
			call(g_dev, 56, 1, sb);
			uint32_t n = d3d8_state_bytes();
			uint8_t *st = (uint8_t *)malloc(n);

			d3d8_state_save(st);
			d3d8_host_rs(8, 1);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			const uint32_t gc = gb;

			CHECK(hb != ha, "hoist: R changed for the state load");
			d3d8_state_load(st);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb == ha && gb > gc,
			      "hoist: d3d8_state_load: the generation moved, the hash as before");
			free(st);
			/* a render target change */
			d3d8_zone4_test_state(&ga, &ha, &la);
			call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(gb > ga && hb != ha,
			      "hoist: SetRenderTarget moves R (%u -> %u)", ga,
			      gb);
			call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
			viewport(0, 0, 512, 512);
			d3d8_zone4_test_state(&gb, &hb, &lb);
			CHECK(hb == ha,
			      "hoist: the target back, the hash as before");
		}
	}

	/* --- a hit is a draw made --- */
	/* The scene's books start over, as a frame's first draw finds them. */
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	d3d8_host_rs(14, 1);
	/*
	 * * (a world draw: depth written, not blended; as it was, the draw was
	 *   an effect, which ends the scene).
	 */
	d3d8_host_rs(27, 0);
	{
		struct D3d8Z4HStats a, b;
		uint64_t d0, v0, d1, v1;

		d3d8_zone4_hoist_set(1);
		int first =
			/* (no binding yet: the whole path, which binds it) */
			hz_draw();
		d3d8_zone4_hoist_stats(&a);
		const int n0 = g_last_draws;

		d3d8_draw_counts(&d0, &v0);
		int second = hz_draw();

		d3d8_draw_counts(&d1, &v1);
		d3d8_zone4_hoist_stats(&b);
		for (unsigned int r = 0; d3d8_zone4_hoist_why(r); ++r)
			if (b.refused[r])
				printf("  hoist refused for %s: %llu\n",
				       d3d8_zone4_hoist_why(r),
				       (unsigned long long)b.refused[r]);
		CHECK(first == 0 && second == 1,
		      "hoist: the first draw the whole path, the second a hit (%d %d)",
		      first, second);
		CHECK(g_last_draws == n0 && g_hz_runs == 1,
		      "hoist: a hit gives the back end no packet (%d draws, %llu runs)",
		      g_last_draws - n0, (unsigned long long)g_hz_runs);
		CHECK(d1 == d0 + 1 && v1 == v0 + 6,
		      "hoist: a hit counted as a draw (%llu, %llu vertices)",
		      (unsigned long long)(d1 - d0),
		      (unsigned long long)(v1 - v0));
		CHECK(b.hits == a.hits + 1 && b.find_miss == a.find_miss,
		      "hoist: the stats: a hit, no miss");
		CHECK(!d3d8_zone4_pending(),
		      "hoist: nothing pending after a hit");
		g_hz_refuse = 1;
		const int n1 = g_last_draws;
		int third = hz_draw();

		g_hz_refuse = 0;
		CHECK(third == 0 && g_last_draws == n1 + 1,
		      "hoist: the back end's refusal: the whole path draws it");
		/* off: the whole path alone */
		d3d8_zone4_hoist_set(0);
		const int n2 = g_last_draws;

		CHECK(hz_draw() == 0 && g_last_draws == n2 + 1,
		      "hoist: off, the whole path");
		d3d8_zone4_hoist_set(1);
	}

	/*
	 * --- the dry check's fuzz: the S-key complete, the partial packet the
	 * packet ---
	 */
	for (int round = 0; round < 3; ++round) {
		const uint32_t every = round == 0 ? 1u : round == 1 ? 3u : 1u;

		d3d8_zone4_hoist_hook(&g_hz_fns, every, 0);
		struct D3d8Z4HStats a, b;

		d3d8_zone4_hoist_stats(&a);
		const uint64_t inc0 = g_hz_incomplete,
			       hit0 = (uint64_t)g_hz_hits;
		for (int i = 0; i < (round == 2 ? 6000 : 3000); ++i)
			hz_step();
		d3d8_zone4_hoist_stats(&b);
		CHECK(b.dry_different == a.dry_different &&
			      g_hz_incomplete == inc0,
		      "hoist: dry check %d: %llu compared, %llu different (%s), S-key incomplete %llu",
		      round,
		      (unsigned long long)(b.dry_compared - a.dry_compared),
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first,
		      (unsigned long long)(g_hz_incomplete - inc0));
		CHECK(b.dry_compared - a.dry_compared >= 20 || round == 1,
		      "hoist: dry check %d compared draws (%llu)", round,
		      (unsigned long long)(b.dry_compared - a.dry_compared));
		if (round == 1)
			CHECK((uint64_t)g_hz_hits > hit0,
			      "hoist: with one dry draw in three, hits are drawn (%llu)",
			      (unsigned long long)((uint64_t)g_hz_hits - hit0));
	}

	/* --- the mutations: each found --- */
	{
		static const struct {
			uint32_t bit;
			const char *what;
		} muts[] = { { 1, "CULLMODE out of the S-key" },
			     { 2, "a state block's apply not counted" },
			     { 4, "the textures' LOD out of their signature" },
			     { 8, "the lights' structure out of the S-key" },
			     { 16, "the hit's note left out" },
			     { 32, "a stage state not counted" },
			     { 64, "a light's enable not counted" } };
		for (unsigned int m = 0; m < ARRAY_SIZE(muts); ++m) {
			/* (the books empty: the fuzz before filled them) */
			hz_books_reset();
			d3d8_zone4_hoist_hook(&g_hz_fns, 1, 0);
			/* the ways' signature has the LOD's generation */
			const uint32_t eff = g_hz_ways && muts[m].bit == 4 ?
						     32768u :
						     muts[m].bit;
			d3d8_zone4_test_mutation(eff);
			g_hz_small = 1;
			struct D3d8Z4HStats a, b;

			d3d8_zone4_hoist_stats(&a);
			const uint64_t inc0 = g_hz_incomplete;
			/*
			 * the state the mutation leaves out, changed between
			 * two draws of one binding (each drawn twice: the first
			 * binds, the second is found and compared)
			 */
			for (int round = 0; round < 4; ++round) {
				call(g_dev, D_Present, 4, 0, 0, 0, 0);
				call(g_dev, D_SetRenderTarget, 2, g_world_s,
				     g_world_z);
				viewport(0, 0, 512, 512);
				d3d8_host_rs(14, 1), d3d8_host_rs(27, 0),
					d3d8_host_tss(0, 1, 4),
					d3d8_host_texture(0, g_hz_tex[0]);
				d3d8_host_light_enable(0, 1);
				call(g_dev, 50, 2, 22u, 1u);
				hz_draw();
				hz_draw();
				switch (muts[m].bit) {
				case 1:
					call(g_dev, 50, 2, 22u,
					     2u + (uint32_t)round % 2u);
					break;
				case 2: {
					d3d8_host_tss(0, 2, 3);
					call(g_dev, 57, 2, 1u, g_out);
					uint32_t sb = rd32(g_out);

					d3d8_host_tss(0, 2, 2);
					hz_draw();
					hz_draw();
					call(g_dev, 54, 1, sb);
					call(g_dev, 56, 1, sb);
					break;
				}
				case 4:
					call(g_hz_tex[0], T_SetLOD, 1,
					     1u + (uint32_t)round);
					break;
				case 64:
					call(g_dev, 46, 2, 0u, 0u);
					break;
				default:
					break;
				}
				hz_draw();
				hz_draw();
			}
			d3d8_zone4_hoist_stats(&b);
			for (int i = 0; i < 6000 && g_hz_incomplete == inc0;
			     ++i) {
				hz_step();
				d3d8_zone4_hoist_stats(&b);
				if (b.dry_different != a.dry_different)
					break;
				/*
				 * The texture's LOD: the sampler's, not the
				 * key's.
				 */
				if (muts[m].bit == 4 && !(i % 40))
					call(g_hz_tex[hz_rand(3)], T_SetLOD, 1,
					     hz_rand(3));
			}
			d3d8_zone4_hoist_stats(&b);
			CHECK(b.dry_different != a.dry_different ||
				      g_hz_incomplete != inc0,
			      "hoist: the mutation \"%s\" found (%llu different, %llu incomplete)",
			      muts[m].what,
			      (unsigned long long)(b.dry_different -
						   a.dry_different),
			      (unsigned long long)(g_hz_incomplete - inc0));
			d3d8_zone4_test_mutation(0);
			g_hz_small = 0;
			/* the books back in order: every binding made again */
			hz_books_reset();
		}
	}
	hz_teardown();
	printf("hoist: %d tries, %d hits, %llu whole-path bindings, %llu rebound for a texture\n",
	       g_hz_tries, g_hz_hits, (unsigned long long)g_hz_bound,
	       (unsigned long long)g_hz_rebind_tex);
}

/*
 * --- slice 1: the ways -------- The whole hoist test above is run in each mode
 * (g_hz_ways: the S-key's, then the ways'), under whichever menus' modes the
 * harness is in. These are the ways' own:
 *  - the residue scene: between two draws of one binding the "characters" leave
 *    values in fields no zone draw reads (a texture transform whose stage's
 *    flags are 0, the index buffer and base vertex, textures and streams past
 *    the draw's, the stage states past its stages, render states build_draw
 *    never reads, clip planes, a disabled light's type): every one a hit by the
 *    ways, and, run as the reference, most of them a miss by the S-key;
 *  - the read fields: each field build_draw reads moves the id, the draw is a
 *    miss, and the next is a hit;
 *  - the completeness fuzz: a store into any field of the state (every render
 *    state, every stage state of four stages, the textures, transforms, lights,
 *    the target) that changes the packet the whole path builds changes V or the
 *    read set's id; one outside the set changes neither (counted: the property
 *    the design's 4.2 states);
 *  - the generations: a texture written, its LOD set, the texture made again,
 *    the target changed: each a refusal; the record given up (and its slot
 *    taken by another record: the ABA the handle table is for) a refusal, not a
 *    call into freed memory;
 *  - the ids' wrap: every way void;
 *  - the mutations: each of the slice's found by one of the above.
 */
/*
 * A render-target texture and its surface: made here or by the menus' modes'
 * test.
 */
static uint32_t g_hz_rt, g_hz_rt_s;

static void wz_frame(void)
{
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	viewport(0, 0, 512, 512);
	d3d8_host_rs(14, 1);
	d3d8_host_rs(27, 0);
}

/*
 * the zone draw's state, as the body leaves it: one stage, the first texture,
 * the first buffer, the sun
 */
static void wz_state(void)
{
	d3d8_host_vs(0x152), d3d8_host_ps(0),
		d3d8_host_stream(0, g_hz_vb[0], 36),
		d3d8_host_texture(0, g_hz_tex[0]);
	d3d8_host_tss(0, 1, 4), d3d8_host_tss(0, 2, 2), d3d8_host_tss(0, 3, 0),
		d3d8_host_tss(0, 4, 2), d3d8_host_tss(0, 5, 2);
	d3d8_host_tss(1, 1, 1);
	d3d8_host_rs(7, 1), d3d8_host_rs(14, 1), d3d8_host_rs(23, 4),
		d3d8_host_rs(27, 0), d3d8_host_rs(15, 0);
	/*
	 * No stage's texture transform on: the fuzz before may have left one.
	 */
	for (uint32_t st = 0; st < 4; ++st)
		d3d8_host_tss(st, 24, 0);
}

/*
 * a binding made (the whole path, then a hit), as a scene's second draw finds
 * it
 */
static int wz_bind(void)
{
	struct D3d8Z4HStats a, b;

	d3d8_zone4_hoist_stats(&a);
	wz_frame();
	wz_state();
	hz_draw(); /* (the scene's first draw: ranked) */
	hz_draw(); /* (binds if it is not a hit) */
	const int r = hz_draw() == 1; /* (the hit) */

	if (!r && getenv("WZ_DEBUG")) {
		d3d8_zone4_hoist_stats(&b);
		for (unsigned int k = 0; d3d8_zone4_hoist_why(k); ++k)
			if (b.refused[k] != a.refused[k])
				printf("   %s refused for %s: %llu\n", __func__,
				       d3d8_zone4_hoist_why(k),
				       (unsigned long long)(b.refused[k] -
							    a.refused[k]));
	}
	return r;
}

static void wz_mut(uint32_t bits)
{
	d3d8_zone4_test_mutation(bits);
}

/*
 * a store, a draw: 1 if it was a hit; then the whole path binds it if it was
 * not (the next draw is a hit again when the store is read)
 */
static void wz_sset_rs(uint32_t a, uint32_t b)
{
	call(g_dev, D_SetRenderState, 2, a, b);
}
static void wz_sset_tss(uint32_t a, uint32_t b)
{
	call(g_dev, D_SetTextureStageState, 3, a >> 8, a & 255, b);
}
static void wz_sset_xf(uint32_t a, uint32_t b)
{
	uint32_t m[16];

	for (uint32_t k = 0; k < 16; ++k)
		m[k] = fbits(k % 5 == 0 ? 1.0f :
			     k == 12	? 0.5f * (float)b :
					  0.0f);
	d3d8_host_transform(a, m);
}

/* the residue scene's stores: values left in fields no zone draw reads */
static const struct {
	const char *what;
	int kind;
	uint32_t a, b;
} wz_resid[] = {
	{ "a texture transform, its stage's flags 0 (stage 0)", 3, 16, 1 },
	{ "a texture transform, a stage past the draw's", 3, 18, 2 },
	{ "the index buffer and the base vertex", 4, 0, 0 },
	{ "texture 5", 5, 5, 0 },
	{ "texture 7", 5, 7, 1 },
	{ "stream 1", 6, 1, 0 },
	{ "stream 6", 6, 6, 1 },
	{ "a stage state past the draw's stages (stage 2)", 1, 2u << 8 | 2, 3 },
	{ "a stage state past the draw's stages (stage 3, type 20)", 1,
	  3u << 8 | 20, 2 },
	{ "a state of a disabled stage 1 (not COLOROP)", 1, 1u << 8 | 4, 3 },
	{ "a render state build_draw never reads (16)", 0, 16, 1 },
	{ "a render state build_draw never reads (41)", 0, 41, 3 },
	{ "the fog's values, the texture factor, the ambient (per-draw)", 0, 60,
	  0x12345678u },
	{ "a clip plane", 7, 0, 0 },
	{ "a disabled light's type", 8, 6, 0 },
};
enum { WZ_NRESID = ARRAY_SIZE(wz_resid) };

/*
 * each store three times, each followed by a draw: the hits (of 3 x WZ_NRESID)
 * in the current mode; `bind_fail` counts bindings not made
 */
static int wz_residue(int *bind_fail)
{
	int hits = 0;

	for (int i = 0; i < (int)WZ_NRESID; ++i) {
		if (!wz_bind()) {
			++*bind_fail;
			continue;
		}
		for (int rep = 0; rep < 3; ++rep) {
			switch (wz_resid[i].kind) {
			case 0:
				wz_sset_rs(wz_resid[i].a,
					   wz_resid[i].b + (uint32_t)rep);
				break;
			case 1:
				wz_sset_tss(wz_resid[i].a,
					    wz_resid[i].b + (uint32_t)rep);
				break;
			case 3:
				wz_sset_xf(wz_resid[i].a,
					   wz_resid[i].b + (uint32_t)rep);
				break;
			case 4:
				call(g_dev, 85, 2, 0u, (uint32_t)rep + 1u);
				break;
			case 5:
				d3d8_host_texture(
					wz_resid[i].a,
					g_hz_tex[(rep + wz_resid[i].b) % 3]);
				break;
			case 6:
				d3d8_host_stream(
					wz_resid[i].a,
					g_hz_vb[(rep + wz_resid[i].b) % 3], 36);
				break;
			case 7: {
				uint32_t pl = galloc(16);

				for (uint32_t k = 0; k < 4; ++k)
					wr32(pl + 4 * k,
					     fbits(k == 3 ? (float)rep :
							    0.25f));
				call(g_dev, 48, 2, (uint32_t)rep, pl);
				break;
			}
			case 8: {
				uint32_t w[26];

				hz_words(w, g_hz_lw, 26);
				w[0] = 1u + (uint32_t)rep % 3u;
				d3d8_host_light(
					wz_resid[i].a,
					w); /* (set, never enabled: slot 6) */
				break;
			}
			}
			const int h = hz_draw();

			hits += h;
			if (!h && g_hz_ways && getenv("WZ_DEBUG"))
				printf("   residue miss: %s (rep %d)\n",
				       wz_resid[i].what, rep);
			if (!h)
				hz_draw(); /* (the whole path binds it again) */
			hz_draw();
		}
	}
	return hits;
}

/* the lights' structure and LIGHTING's gate: the wrong answers (0 expected) */
static int wz_lights(void)
{
	int bad = 0;

	wz_bind();
	{
		const uint32_t v[26] = { 2,	   fbits(1), fbits(1), fbits(1),
					 fbits(1), 0,	     0,	       0,
					 0,	   0,	     0,	       0,
					 0,	   fbits(1), fbits(1), fbits(1),
					 0,	   0,	     0,	       0,
					 0,	   0,	     0,	       0,
					 0,	   0 };

		d3d8_host_light(2, v);
	}
	d3d8_host_light_enable(2, 0);
	wz_sset_rs(137, 0);
	hz_draw();
	bad += hz_draw() != 1;
	d3d8_host_light_enable(2, 1);
	bad += hz_draw() !=
	       1; /* (lighting off: an enabled light is not read) */
	wz_sset_rs(137, 1);
	hz_draw();
	bad += hz_draw() != 1;
	d3d8_host_light_enable(2, 0);
	bad += hz_draw() !=
	       0; /* (lighting on, the light off: another structure) */
	hz_draw();
	return bad;
}

/* the completeness fuzz's kinds of store */
enum {
	K_RS,
	K_TSS,
	K_TEX,
	K_XF,
	K_STREAM,
	K_IB,
	K_LIGHT_ENABLE,
	K_LIGHT_TYPE,
	K_NKINDS
};

/* the completeness fuzz's counts, and the first store that was missed */
struct WzFuzz {
	unsigned int total, changed, bad, over;
	char *first;
	size_t nfirst;
};

/*
 * The baseline: `base` stages enabled (1 to 3), the sun and one more light
 * on. With base 3, blended and alpha tested, so the blend's factors and the
 * alpha function are read.
 */
static void wz_base(int base)
{
	wz_frame();
	wz_state();
	d3d8_host_tss(1, 1, base >= 1 ? 4 : 1);
	d3d8_host_tss(1, 2, 2);
	d3d8_host_tss(1, 3, 0);
	d3d8_host_tss(2, 1, base >= 2 ? 4 : 1);
	d3d8_host_tss(2, 2, 2);
	d3d8_host_tss(2, 3, 0);
	d3d8_host_tss(3, 1, 1);
	if (base == 3) {
		d3d8_host_rs(27, 1);
		d3d8_host_rs(15, 1);
		d3d8_host_rs(14, 0);
	}
	d3d8_host_texture(1, g_hz_tex[1]);
	d3d8_host_texture(2, g_hz_tex[2]);
	d3d8_host_rs(137, 1);
	d3d8_host_rs(141, 0);
	d3d8_host_rs(28, 0);
	d3d8_host_rs(35, 0);
	d3d8_host_light_enable(1, 1);
	for (uint32_t st = 0; st < 3; ++st)
		d3d8_host_tss(st, 24, 0);
	/* each stage's texture coordinate index its own */
	for (uint32_t st = 0; st < 3; ++st)
		d3d8_host_tss(st, 11, st);
}

/* one store of `kind` into `item`; 1 when it is the draw's own value */
static int wz_store(int kind, uint32_t item, uint32_t v)
{
	/* the draw's own values: not in the packet key */
	static const uint8_t perdraw[] = { 34, 36, 37, 38, 60, 139 };
	int perd = 0;
	uint32_t w[26];

	switch (kind) {
	case K_RS:
		for (unsigned int k = 0; k < sizeof(perdraw); ++k)
			perd |= perdraw[k] == item;
		wz_sset_rs(item, v);
		break;
	case K_TSS:
		wz_sset_tss((item >> 5) << 8 | (item & 31), v);
		break;
	case K_TEX:
		d3d8_host_texture(item,
				  item == 0 ? g_hz_tex[0] : g_hz_tex[v % 3]);
		break;
	case K_XF:
		wz_sset_xf(16 + item, 1 + v % 4);
		break;
	case K_STREAM:
		d3d8_host_stream(item, g_hz_vb[v % 3], 36);
		break;
	case K_IB:
		call(g_dev, 85, 2, 0u, v % 3u);
		break;
	case K_LIGHT_ENABLE:
		d3d8_host_light_enable(item, (int)(v & 1));
		break;
	case K_LIGHT_TYPE:
		hz_words(w, g_hz_lw, 26);
		w[0] = 1 + v % 3;
		d3d8_host_light(item, w);
		break;
	}
	return perd;
}

/*
 * One store from the baseline, the whole-path packet key made before and
 * after: a packet that moved must move V or the id.
 */
static void wz_fuzz_one(struct WzFuzz *f, int base, int kind, uint32_t item,
			uint32_t v)
{
	uint32_t id0, id1, z, v00, v10, v01, v11;
	uint64_t h, pk0, pk1;
	int perd, pkt, moved;

	wz_base(base);
	hz_draw();
	d3d8_zone4_test_rset(&z, &id0, &h);
	d3d8_zone4_test_vword(4, &v00, &v10);
	pk0 = g_hz_last_pkey;
	/* stream 0 is a tag, not the id */
	if (kind == K_STREAM && item == 0)
		return;
	perd = wz_store(kind, item, v);
	hz_draw();
	d3d8_zone4_test_rset(&z, &id1, &h);
	d3d8_zone4_test_vword(4, &v01, &v11);
	pk1 = g_hz_last_pkey;
	++f->total;
	pkt = pk0 != pk1;
	moved = id0 != id1 || v00 != v01 || v10 != v11;
	f->changed += pkt && !perd;
	if (pkt && !moved && !f->bad++)
		snprintf(
			f->first, f->nfirst,
			"kind %d item %u value %08x (base %d): the packet moved, V and the id did not",
			kind, item, v, base);
	if (!pkt && moved)
		++f->over;
}

/*
 * The completeness fuzz: a store into a field of the state, from a baseline
 * of one to three stages (or the blended, alpha-tested one). `bad`: a packet
 * moved with neither V nor the id. `over`: V or the id moved with the packet
 * not (the set's slack). Run on the whole path alone, whose packet key is the
 * draw's.
 */
static void wz_fuzz(int only_rs, unsigned int *total_out,
		    unsigned int *changed_out, unsigned int *bad_out,
		    unsigned int *over_out, char *first, size_t nfirst)
{
	static const uint32_t vals[] = {
		0, 1, 2, 3, 5, 0x40000000u, 0xFFFFFFFFu
	};
	static const uint32_t nitems[K_NKINDS] = {
		256, 4 * 32, 8, 8, 8, 3, 4, 4
	};
	struct WzFuzz f = { 0, 0, 0, 0, first, nfirst };

	d3d8_zone4_hoist_set(0);
	for (int base = 0; base < 4; ++base)
		for (int kind = 0; kind < K_NKINDS; ++kind) {
			if (only_rs && kind != K_RS)
				continue;
			for (uint32_t item = 0; item < nitems[kind]; ++item)
				for (unsigned int vi = 0; vi < ARRAY_SIZE(vals);
				     ++vi)
					wz_fuzz_one(&f, base, kind, item,
						    vals[vi]);
		}
	d3d8_zone4_hoist_set(1);
	*total_out = f.total;
	*changed_out = f.changed;
	*bad_out = f.bad;
	*over_out = f.over;
}

/*
 * the ids' wrap inside an instance. A way bound under value X
 * (number a); the model held as the body holds it across its submeshes; new
 * values until the numbers wrap and the next new one is given a; then value Y
 * (another depth function: another packet), given a; the hook asked with the
 * model held. The way must not be taken (a hit of X's record for Y's
 * draw). 0: right
 */
static int wz_wrap_mid(void)
{
	int bad = 0;

	hz_books_reset();
	if (!wz_bind())
		return 1;
	uint32_t z, a, id = 0;
	uint64_t h;

	d3d8_zone4_test_rset(&z, &a, &h);
	struct ZpModel *m = d3d8_zone4_model_find(
		0x4000, 0x5000,
		1); /* (as the body: once an instance, before its submeshes) */
	if (!m)
		return 1;
	int wrapped = 0;
	uint32_t prev = a;

	for (uint32_t i = 0; i < 200000u; ++i) {
		d3d8_host_rs(24, 0x5000u +
					 /*
					  * (ALPHAREF: in the read set; a value
					  * no other test stores)
					  */
					 i);
		d3d8_zone4_test_rset(&z, &id, &h);
		wrapped |= id < prev;
		prev = id;
		if (a == 1 ? id == 0xFFFEu : wrapped && id == a - 1)
			break;
	}
	d3d8_host_rs(24, 0);
	d3d8_host_rs(23, 7); /* (Y: ZFUNC another: the depth key moves) */
	d3d8_zone4_test_rset(&z, &id, &h);
	if (id != a) {
		printf("   %s: the number given Y is %u, not the way's %u (the test's set-up)\n",
		       __func__, id, a);
		bad++;
	}
	int r = d3d8_host_zone4_way(4, 2, m, g_hz_k);

	if (r) {
		printf("   %s: a value after the wrap given the way's number took the way bound under another value\n",
		       __func__);
		bad++;
	} else
		d3d8_host_draw(4, 0, 2);
	if (hz_draw() != 1) {
		bad++;
		printf("   %s: its binding made again is not a hit\n",
		       __func__);
	}
	d3d8_host_rs(23, 4);
	return bad;
}

/*
 * --- the ways' walk
 * Random stores into every field a game or the body stores (all 256 render
 * states with values of every kind, all 32 states of all eight stages, the
 * eight stages' textures, the eight texture transforms, eight lights' types and
 * enables, the streams, the index buffer, state blocks captured and applied and
 * recorded, a texture's LOD and bytes, the target and the depth surface, the
 * per-draw values), each followed by draws of submeshes of the model. Every
 * draw the whole path makes is keyed by the way's tag as the hook makes it
 * (d3d8_zone4_test_tag): one tag must never name two packet keys; a hit must
 * run the record the whole path made under its tag; the read set's cached id
 * must hash as a fresh one at every draw (a store that does not move g_zgen);
 * with `dry`, every hit goes the whole path and is compared (0 different).
 */
struct WzWalk {
	unsigned int draws, whole, tags, hits, conflicts, hit_wrong,
		hit_unknown, stale;
	char first[240];
};
struct WzSeen {
	struct ZpWay tag;
	uint64_t pkey;
	int used;
};
enum { WZ_SEEN = 1 << 14 };
static struct WzSeen *g_wz_seen;
static uint32_t g_wz_lr;

static struct WzSeen *wz_seen(const struct ZpWay *t, int make)
{
	struct Z4Hash hh = { 0x243F6A88u, 0x85A308D3u };

	z4h_put(&hh, t, sizeof(*t));
	const uint64_t k = z4h_done(&hh);

	for (uint32_t i = 0; i < WZ_SEEN; ++i) {
		struct WzSeen *s = &g_wz_seen[(k + i) & (WZ_SEEN - 1)];

		if (!s->used) {
			if (!make)
				return NULL;
			s->used = 1;
			s->tag = *t;
			return s;
		}
		if (!memcmp(&s->tag, t, sizeof(*t)))
			return s;
	}
	return NULL;
}

/*
 * a value of every kind: small (the states' own), past a byte, a float's bits,
 * the top bit, all ones, anything
 */
static uint32_t wz_val(void)
{
	switch (hz_rand(8)) {
	case 0:
	case 1:
	case 2:
		return hz_rand(4);
	case 3:
		return hz_rand(10);
	case 4:
		return 0x100u + hz_rand(4);
	case 5:
		return fbits(0.25f * (float)hz_rand(8));
	case 6:
		return hz_rand(2) ? 0x80000000u : 0xFFFFFFFFu;
	default:
		return hz_rand(0);
	}
}

static void wz_walk_store(void)
{
	/*
	 * the render states build_draw reads, V's and the per-draw values
	 * (stored with small values, so that a state comes round again)
	 */
	static const uint8_t rsr[] = { 7,   8,	 9,   14,  15,	19,  20,
				       22,  23,	 24,  25,  27,	28,  29,
				       34,  35,	 36,  37,  38,	47,  48,
				       52,  53,	 54,  55,  56,	57,  58,
				       59,  60,	 137, 139, 140, 141, 142,
				       143, 145, 146, 147, 148, 168, 171 };
	const int com = (int)hz_rand(2);
	uint32_t w[26];

	switch (hz_rand(26)) {
	case 0:
	case 1:
	case 2: {
		const uint32_t i = rsr[hz_rand(sizeof(rsr))], v = hz_rand(4);

		com ? (void)call(g_dev, D_SetRenderState, 2, i, v) :
		      d3d8_host_rs(i, v);
		break;
	}
	case 3:
	case 4: {
		const uint32_t i = hz_rand(256), v = wz_val();

		com ? (void)call(g_dev, D_SetRenderState, 2, i, v) :
		      d3d8_host_rs(i, v);
		break;
	}
	case 5:
	case 6: {
		/*
		 * the first stages' states, small values; COLOROP of stage 0 to
		 * 3 now and then DISABLE (the stage count moves)
		 */
		const uint32_t st = hz_rand(4), t = hz_rand(32),
			       v = t == 1 ? (hz_rand(3) ? 4u : 1u) : hz_rand(4);
		com ? (void)call(g_dev, D_SetTextureStageState, 3, st, t, v) :
		      d3d8_host_tss(st, t, v);
		break;
	}
	case 7: {
		const uint32_t st = hz_rand(8), t = hz_rand(32), v = wz_val();

		com ? (void)call(g_dev, D_SetTextureStageState, 3, st, t, v) :
		      d3d8_host_tss(st, t, v);
		break;
	}
	case 8:
	case 9: {
		static const int pick[5] = { 0, 1, 2, -1, -2 };
		const int p = pick[hz_rand(5)];
		const uint32_t st = hz_rand(8), tex = p >= 0  ? g_hz_tex[p] :
						      p == -1 ? 0u :
								g_hz_rt;
		com ? (void)call(g_dev, D_SetTexture, 2, st, tex) :
		      d3d8_host_texture(st, tex);
		break;
	}
	case 10: {
		uint32_t m[16];

		for (uint32_t k = 0; k < 16; ++k)
			m[k] = fbits(k % 5 == 0 ? 1.0f :
				     k == 8 + hz_rand(8) ?
						  0.25f * (float)hz_rand(4) :
						  0.0f);
		d3d8_host_transform(16 + hz_rand(8), m);
		break;
	}
	case 11: {
		/*
		 * a light: the type of every kind (1-3, and 0 and 4 no light),
		 * enabled or not
		 */
		const uint32_t slot = hz_rand(8);

		hz_words(w, g_hz_lw, 26);
		w[0] = hz_rand(5);
		w[1] = fbits(0.1f * (float)hz_rand(9));
		w[17] = fbits(0.5f - 0.1f * (float)hz_rand(5));
		for (uint32_t k = 0; k < 26; ++k)
			wr32(g_hz_lw + 4 * k, w[k]);
		com ? (void)call(g_dev, 44, 2, slot, g_hz_lw) :
		      d3d8_host_light(slot, w);
		if (hz_rand(2))
			com ? (void)call(g_dev, 46, 2, slot, hz_rand(2)) :
			      d3d8_host_light_enable(slot, (int)hz_rand(2));
		break;
	}
	case 12: {
		const uint32_t slot = hz_rand(8), on = hz_rand(2);

		com ? (void)call(g_dev, 46, 2, slot, on) :
		      d3d8_host_light_enable(slot, (int)on);
		break;
	}
	case 13: {
		const uint32_t st = 1 + hz_rand(15),
			       vb = hz_rand(4) ? g_hz_vb[hz_rand(3)] : 0u;
		if (com && st < 4)
			call(g_dev, 83, 3, st, vb, 36u);
		else
			d3d8_host_stream(st, vb, 36);
		d3d8_host_stream(0, g_hz_vb[hz_rand(3)],
				 36); /* (stream 0 a zone buffer's: the tag) */
		break;
	}
	case 14:
		call(g_dev, 85, 2, 0u, hz_rand(3));
		break; /* (the index buffer and the base vertex) */
	case 15: {
		/*
		 * a state block of the device's whole state captured now,
		 * stores, applied (the device's state back), deleted
		 */
		call(g_dev, 57, 2, 1u, g_out);
		const uint32_t sb = rd32(g_out);

		d3d8_host_rs(rsr[hz_rand(sizeof(rsr))], hz_rand(4));
		d3d8_host_tss(hz_rand(3), hz_rand(32), hz_rand(4));
		d3d8_host_texture(1 + hz_rand(3), g_hz_tex[hz_rand(3)]);
		d3d8_host_light_enable(hz_rand(4), (int)hz_rand(2));
		call(g_dev, 54, 1, sb);
		call(g_dev, 56, 1, sb);
		break;
	}
	case 16: {
		/*
		 * a state block recorded (the stores go to it, not the device),
		 * applied or not
		 */
		call(g_dev, 52, 0);
		d3d8_host_rs(rsr[hz_rand(sizeof(rsr))], hz_rand(4));
		d3d8_host_tss(hz_rand(3), hz_rand(32), hz_rand(4));
		d3d8_host_texture(hz_rand(3), g_hz_tex[hz_rand(3)]);
		d3d8_host_light_enable(hz_rand(4), (int)hz_rand(2));
		call(g_dev, 53, 1, g_out);
		const uint32_t sb = rd32(g_out);

		if (hz_rand(2))
			call(g_dev, 54, 1, sb);
		call(g_dev, 56, 1, sb);
		break;
	}
	case 17:
		call(g_hz_tex[hz_rand(3)], T_SetLOD, 1, hz_rand(4));
		break;
	case 18: {
		const uint32_t t = g_hz_tex[hz_rand(3)];

		call(t, T_LockRect, 4, 0u, g_wz_lr, 0u, 0u);
		call(t, T_UnlockRect, 1, 0u);
		break;
	}
	case 19:
		/*
		 * the target (the world's or another's texture) and the depth
		 * surface (the world's or none)
		 */
		call(g_dev, D_SetRenderTarget, 2,
		     hz_rand(3) ? g_world_s : g_hz_rt_s,
		     hz_rand(4) ? g_world_z : 0u);
		viewport(0, 0, 512, 512);
		break;
	case 20: {
		/*
		 * the per-draw values: the world, the view, the projection, the
		 * material
		 */
		uint32_t m[16];

		for (uint32_t k = 0; k < 16; ++k)
			m[k] = fbits(
				k % 5 == 0 ? 1.0f + 0.25f * (float)hz_rand(3) :
				k >= 12 && k < 15 ? 0.5f * (float)hz_rand(5) :
						    0.0f);
		static const uint32_t ts[3] = { 256, 2, 3 };

		d3d8_host_transform(ts[hz_rand(3)], m);
		uint32_t mm[17];

		for (uint32_t k = 0; k < 17; ++k)
			mm[k] = fbits(k < 16 ? 0.25f * (float)hz_rand(5) :
					       0.0f);
		d3d8_host_material(mm);
		break;
	}
	case 21:
	case 22:
		/* (the body's baseline: the states come round again) */
		wz_state();
		d3d8_host_rs(137, hz_rand(2)), d3d8_host_rs(28, hz_rand(2)),
			d3d8_host_rs(52, 0);
		break;
	case 23:
		/* the sun again, as the body each submesh */
		hz_words(w, g_hz_lw, 26);
		w[0] = 3;
		d3d8_host_light(0, w);
		d3d8_host_light_enable(0, 1);
		break;
	case 24: {
		/*
		 * the stage-0 texture and the first stages' textures, as the
		 * body's submeshes change them
		 */
		d3d8_host_texture(0, g_hz_tex[hz_rand(3)]);
		if (hz_rand(2))
			d3d8_host_texture(1, g_hz_tex[hz_rand(3)]);
		break;
	}
	default:
		call(g_dev, D_Present, 4, 0, 0, 0, 0);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		viewport(0, 0, 512, 512);
		break;
	}
}

/*
 * what the walk leaves outside d3d8_state_save's (streams past 3, lights past 7
 * untouched, the textures' LOD), and the books
 */
static void wz_walk_restore(void)
{
	for (uint32_t st = 1; st < 16; ++st)
		d3d8_host_stream(st, 0, 0);
	for (int t = 0; t < 3; ++t)
		call(g_hz_tex[t], T_SetLOD, 1, 0u);
	call(g_dev, 85, 2, 0u, 0u);
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
}

static void wz_walk(int dry, unsigned int steps, uint32_t seed,
		    struct WzWalk *o)
{
	memset(o, 0, sizeof(*o));
	if (!g_wz_seen)
		g_wz_seen =
			(struct WzSeen *)calloc(WZ_SEEN, sizeof(*g_wz_seen));
	else
		memset(g_wz_seen, 0, WZ_SEEN * sizeof(*g_wz_seen));
	if (!g_wz_lr)
		g_wz_lr = galloc(8);
	hz_books_reset();
	d3d8_zone4_hoist_hook(&g_hz_fns, dry ? 1u : 0u, 0);
	d3d8_zone4_hoist_set(1);
	g_hz_rng = seed;
	wz_frame();
	wz_state();
	for (unsigned int i = 0; i < steps; ++i) {
		wz_walk_store();
		for (uint32_t d = 1 + hz_rand(3); d; --d) {
			g_hz_k = hz_rand(4);
			struct ZpWay tag;
			const int nst = d3d8_zone4_test_tag(4, 2, &tag);
			uint32_t z, id;
			uint64_t hc;

			d3d8_zone4_test_rset(&z, &id, &hc);
			if (nst >= 0 && hc != d3d8_zone4_test_rset_fresh() &&
			    !o->stale++)
				snprintf(
					o->first, sizeof(o->first),
					"step %u: the cached id's hash is not the state's",
					i);
			g_hz_last_pkey = 0;
			g_hz_last_run_pkey = 0;
			const int r = hz_draw();

			o->draws++;
			if (nst < 0)
				continue;
			if (r) {
				o->hits++;
				const struct WzSeen *s = wz_seen(&tag, 0);

				if (!s && !o->hit_unknown++ && !o->first[0])
					snprintf(
						o->first, sizeof(o->first),
						"step %u: a hit under a tag no whole-path draw had",
						i);
				if (s && s->pkey != g_hz_last_run_pkey &&
				    !o->hit_wrong++ && !o->first[0])
					snprintf(
						o->first, sizeof(o->first),
						"step %u: a hit ran packet %016llx, the tag's is %016llx (V %08x %08x, read set %u)",
						i,
						(unsigned long long)
							g_hz_last_run_pkey,
						(unsigned long long)s->pkey,
						tag.v0, tag.v1, tag.rset);
			} else if (g_hz_last_pkey) {
				o->whole++;
				struct WzSeen *s = wz_seen(&tag, 0);

				if (!s) {
					s = wz_seen(&tag, 1);
					if (s)
						s->pkey = g_hz_last_pkey,
						o->tags++;
				} else if (s->pkey != g_hz_last_pkey &&
					   !o->conflicts++ && !o->first[0])
					snprintf(
						o->first, sizeof(o->first),
						"step %u: the tag (V %08x %08x, read set %u, %d stages) named packet %016llx, now %016llx",
						i, tag.v0, tag.v1, tag.rset,
						nst,
						(unsigned long long)s->pkey,
						(unsigned long long)
							g_hz_last_pkey);
			}
		}
	}
}

/*
 * --- the runtime's front: the way's hit handed to the back end's pkt_run with
 * the instance, the pass, the draw's ZBIAS and the lights' generation numbered;
 * the segment closed by the exit hook at every entry of d3d8.c's from elsewhere
 * (the game's calls through the thunks, the whole path's d3d8_host_draw) and
 * not by the body's own setters; a record without lists run by slice 1's way;
 * the runtime's dry check (one hit in N: pkt_run's dry draw, then the hoist's
 * dry draw: the whole path, its books compared); the lever; the hook's mutation
 * found ---
 */
static int g_hp_mode = 1, g_hp_open, g_hp_runs, g_hp_exits, g_hp_dry[3];
static struct D3d8PktIds g_hp_last;
static struct GfxLight g_hp_light
	/*
	 * (zpktfast) the lights the partial packet held at the last run, its
	 * count and kinds
	 */
	[GFX_NLIGHTS];
static uint8_t g_hp_nl, g_hp_lt[GFX_NLIGHTS];
/*
 * (zpktfast) a running hash of every packet a hit hands the runtime
 * (not a dry check's): its head, its values, its lights, its viewport, its
 * textures, its Z1 entry and shape, so that a walk drawn with and without the
 * lever compares packet for packet
 */
static uint64_t g_hp_sig;
static unsigned int g_hp_sig_n;
static void hp_sig_add(const struct GfxDraw *hd, const struct GfxNative *zone,
		       uint32_t prim, uint32_t n)
{
	struct Z4Hash h = { (uint32_t)g_hp_sig,
			    (uint32_t)(g_hp_sig >> 32) ^ 0x9E3779B9u };
	z4h_put(&h, &hd->vs, sizeof(hd->vs)),
		z4h_put(&h, &hd->fs, sizeof(hd->fs)),
		z4h_put(&h, &hd->pipe, sizeof(hd->pipe));
	z4h_put(&h, &hd->depth, sizeof(hd->depth));
	z4h_put(&h, hd->u.wv, 64);
	z4h_put(&h, hd->proj, 64);
	z4h_put(&h, hd->u.mat_d, 16), z4h_put(&h, hd->u.mat_a, 16),
		z4h_put(&h, hd->u.mat_s, 16), z4h_put(&h, hd->u.mat_e, 16);
	z4h_put(&h, hd->u.params, 16);
	z4h_put(&h, hd->u.params2, 4);
	z4h_put(&h, hd->u.ambient, 16), z4h_put(&h, hd->u.tfactor, 16),
		z4h_put(&h, hd->u.fogcolor, 16);
	for (uint32_t i = 0; i < hd->vs.nlights && i < GFX_NLIGHTS; ++i)
		z4h_put(&h, &hd->u.light[i], sizeof(hd->u.light[i]));
	z4h_put(&h, hd->vp, sizeof(hd->vp));
	for (int i = 0; i < 8; ++i)
		z4h_ptr(&h, hd->tex[i]);
	z4h_ptr(&h, zone ? zone->owner : NULL),
		z4h_ptr(&h, zone ? zone->list : NULL),
		z4h_u32(&h, zone ? zone->nverts : 0);
	z4h_u32(&h, prim), z4h_u32(&h, n), z4h_u32(&h, hd->prim),
		z4h_u32(&h, hd->count);
	g_hp_sig = z4h_done(&h);
	g_hp_sig_n++;
}
static int hz_pkt_run(struct GfxDraw *hd, const struct GfxNative *zone,
		      void *rec, uint32_t prim, uint32_t n,
		      const struct D3d8PktIds *ids)
{
	(void)rec;
	if (!ids->dry)
		hp_sig_add(hd, zone, prim, n);
	g_hp_last = *ids;
	memcpy(g_hp_light, hd->u.light, sizeof(g_hp_light)),
		g_hp_nl = hd->vs.nlights,
		memcpy(g_hp_lt, hd->vs.light_type, sizeof(g_hp_lt));
	if (ids->dry) {
		g_hp_dry[ids->dry < 3 ? ids->dry : 0]++;
		g_hp_open = 0;
		return 0;
	}
	if (g_hp_mode > 0) {
		g_hp_runs++;
		g_hp_open = 1;
	}
	return g_hp_mode;
}
static void hz_pkt_exit(unsigned int cause)
{
	(void)cause;
	g_hp_exits++;
	g_hp_open = 0;
}

/*
 * a reference count as the game reads it (AddRef, then Release: each a game's
 * call, which closes the segment and settles what is owed)
 */
static uint32_t refs_of(uint32_t x)
{
	const uint32_t n = call(x, 1 /* AddRef */, 0);

	call(x, U_Release, 0);
	return n - 1;
}
/*
 * inside a segment, the body's stage 0 texture and stream 0 stores of a submesh
 * sequence, the hit between them reading the values, the game's call closing
 * it; the counts and State after it
 */
static void defer_run(uint32_t ext, uint32_t mut, uint32_t refs[6],
		      uint32_t st[3], int *hit_between, int *open_between)
{
	d3d8_zone4_pktx_set(ext);
	d3d8_zone4_test_mutation(mut);
	d3d8_host_texture(0, g_hz_tex[0]);
	d3d8_host_stream(0, g_hz_vb[0], 36);
	hz_draw();
	hz_draw();
	*hit_between = hz_draw();
	d3d8_host_texture(0, g_hz_tex[1]);
	d3d8_host_stream(0, g_hz_vb[2], 36);
	d3d8_host_texture(0, g_hz_tex[2]), d3d8_host_texture(0, g_hz_tex[1]),
		d3d8_host_stream(0, g_hz_vb[1], 36);
	d3d8_host_texture(0, g_hz_tex[0]);
	d3d8_host_stream(0, g_hz_vb[0], 36);
	*open_between = g_hp_open;
	*hit_between &=
		/*
		 * (the way's tag read from State: the values the sequence left,
		 * the hit's again)
		 */
		hz_draw();
	d3d8_host_texture(0, g_hz_tex[2]), d3d8_host_stream(0, g_hz_vb[1], 36),
		d3d8_host_texture(0, g_hz_tex[1]);
	*open_between &= g_hp_open;
	rs(16,
	   0); /* (a game's call: the segment closed, the references settled) */
	d3d8_zone4_test_mutation(0);
	d3d8_zone4_pktx_set(0);
	struct ZpWay w;
	(void)d3d8_zone4_test_tag(4, 2, &w);
	st[0] = w.tex0;
	st[1] = w.vb;
	st[2] = 0;
	for (int k = 0; k < 3; ++k) {
		refs[k] = refs_of(g_hz_tex[k]);
		refs[3 + k] = refs_of(g_hz_vb[k]);
	}
	d3d8_host_texture(0, g_hz_tex[0]);
	d3d8_host_stream(0, g_hz_vb[0], 36);
}

static void defer_checks(void)
{
	uint32_t r0[6], s0[3], r1[6], s1[3], r2[6], s2[3];
	int h0, o0, h1, o1, h2, o2;
	uint64_t d0[3], d1[3], d2[3];

	d3d8_zone4_deferred_stats(d0);
	defer_run(0u, 0u, r0, s0, &h0, &o0);
	d3d8_zone4_deferred_stats(d1);
	defer_run(16u, 0u, r1, s1, &h1, &o1);
	d3d8_zone4_deferred_stats(d2);
	printf("runtime, the body's setters deferred: references (textures %u %u %u, buffers %u %u %u) against at once (%u %u %u, %u %u %u); deferred %llu, settled %llu\n",
	       r1[0], r1[1], r1[2], r1[3], r1[4], r1[5], r0[0], r0[1], r0[2],
	       r0[3], r0[4], r0[5], (unsigned long long)(d2[0] - d1[0]),
	       (unsigned long long)(d2[1] - d1[1]));
	CHECK(d1[0] == d0[0], "runtime, zpktx 16 off: nothing deferred");
	CHECK(h0 && h1 && o0 && o1,
	      "runtime, zpktx 16: the segment open across the body's setters, the hit between them reading their values");
	CHECK(d2[0] - d1[0] >= 6 && d2[1] - d1[1] >= 1,
	      "runtime, zpktx 16: the setters deferred, settled at the close");
	CHECK(!memcmp(r0, r1, sizeof(r0)) && !memcmp(s0, s1, sizeof(s0)),
	      "runtime, zpktx 16: every reference and State after the close as the setters made at once leave them");
	/* again, the same: the settlement repeated (nothing owed twice) */
	defer_run(16u, 0u, r2, s2, &h2, &o2);
	CHECK(!memcmp(r0, r2, sizeof(r0)) && !memcmp(s0, s2, sizeof(s0)) &&
		      h2 && o2,
	      "runtime, zpktx 16: a second sequence the same");
	/*
	 * the deferral's dry check (FFXI_GX_ZPKT_DRY: the
	 * runtime's N, here one past the sequence's hits so that no dry draw
	 * closes it): every settlement compared with the setters made at once
	 * replayed on the counts, none different; the settlement's mutation
	 * (the last value not referenced) found by it and by the counts
	 */
	{
		uint64_t q0[4], q1[4], q2[4];
		uint32_t r3[6], s3[3];
		int h3, o3;

		d3d8_zone4_pkt_arm(1, 1000000u);
		d3d8_zone4_deferred_dry(q0);
		defer_run(16u, 0u, r3, s3, &h3, &o3);
		d3d8_zone4_deferred_dry(q1);
		printf("runtime, the body's setters deferred: the dry check compared %llu settlements, %llu different\n",
		       (unsigned long long)(q1[0] - q0[0]),
		       (unsigned long long)(q1[1] - q0[1]));
		CHECK(q1[0] - q0[0] >= 2 && q1[1] == q0[1] && q1[2] == q0[2] &&
			      !memcmp(r0, r3, sizeof(r0)) && h3 && o3,
		      "runtime, zpktx 16: the deferral's dry check compared every settlement (%llu), none different",
		      (unsigned long long)(q1[0] - q0[0]));
		/*
		 * (the mutation on two textures of its own, held by the game: a
		 * bound at once, b stored deferred, the close; b's count one
		 * short after it, put back by the game's AddRef before b is
		 * released)
		 */
		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21, 1, g_out);
		const uint32_t a = rd32(g_out);

		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21, 1, g_out);
		const uint32_t b = rd32(g_out);

		d3d8_host_texture(0, a);
		d3d8_zone4_pktx_set(16u);
		hz_draw();
		hz_draw();
		const int hm = hz_draw();

		d3d8_zone4_test_mutation(4194304u /* ZPM_DEFER_SETTLE */);
		d3d8_host_texture(0, b);
		rs(16, 0); /* (the close: the settlement, mutated) */
		d3d8_zone4_test_mutation(0);
		d3d8_zone4_deferred_dry(q2);
		const uint32_t rb = refs_of(b);

		CHECK(hm && q2[1] > q1[1] && rb == 1,
		      "runtime, zpktx 16: the settlement's mutation (the last value not referenced) found by the dry check (%llu different) and the count (%u, at once 2)",
		      (unsigned long long)(q2[1] - q1[1]), rb);
		call(b, 1 /* AddRef */, 0);
		d3d8_zone4_pktx_set(0);
		d3d8_zone4_pkt_arm(1, 0);
		d3d8_host_texture(0, g_hz_tex[0]);
		call(a, U_Release, 0);
		call(b, U_Release, 0);
		CHECK(!d3d8_zone4_test_texgen(a) && !d3d8_zone4_test_texgen(b),
		      "runtime, zpktx 16: the mutation's textures given up");
	}
	/*
	 * a release from elsewhere inside a segment (another
	 * stage's bind, as the host's walks make: no exit hook) of a value the
	 * deferred store holds and the game does not: the setters at once keep
	 * it alive (stage 0's reference); the deferral settles what it owes
	 * first, so it stays alive too; the mutation (no settlement first)
	 * found: the texture destroyed while State names it, and the dry check
	 * finds it
	 */
	{
		int alive[3] = { 0, 0, 0 };
		uint32_t refs[3] = { 0, 0, 0 };
		uint64_t q0[4], q1[4], q2[4];

		for (int run = 0; run < 3; ++run) {
			call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21, 1,
			     g_out);
			const uint32_t t = rd32(g_out);

			d3d8_host_texture(1, t);
			/* The game's reference given up: stage 1's alone. */
			call(t, U_Release, 0);
			d3d8_zone4_pktx_set(run ? 16u : 0u);
			if (run == 2)
				d3d8_zone4_pkt_arm(1, 1000000u);
			hz_draw();
			hz_draw();
			const int hit = hz_draw();

			d3d8_zone4_deferred_dry(q0);
			d3d8_zone4_test_mutation(
				run == 2 ? 2097152u /* ZPM_DEFER_RELEASE */ :
					   0u);
			d3d8_host_texture(0, t);
			d3d8_host_texture(1, 0);
			alive[run] = d3d8_zone4_test_texgen(t) != 0;
			d3d8_zone4_test_mutation(0);
			d3d8_zone4_deferred_dry(q1);
			rs(16, 0); /* (a game's call: the segment closed) */
			d3d8_zone4_deferred_dry(q2);
			refs[run] = alive[run] && d3d8_zone4_test_texgen(t) ?
					    refs_of(t) :
					    0;
			/*
			 * T's last reference released: destroyed, as the
			 * setters make it.
			 */
			d3d8_host_texture(0, g_hz_tex[0]);
			d3d8_zone4_pkt_arm(1, 0);
			d3d8_zone4_pktx_set(0);
			if (run == 1)
				CHECK(hit && alive[1] && refs[1] == refs[0] &&
					      q1[3] == q0[3] + 1,
				      "runtime, zpktx 16: a release from another stage inside the segment settles first: the texture alive as at once (%d, %u references; at once %d, %u)",
				      alive[1], refs[1], alive[0], refs[0]);
			else if (run == 2)
				CHECK(hit && !alive[2] && q2[1] > q0[1],
				      "runtime, zpktx 16: the mutation (no settlement before a release from elsewhere) found: the texture destroyed while State names it, the dry check different (%llu)",
				      (unsigned long long)(q2[1] - q0[1]));
			else
				CHECK(alive[0] && refs[0] == 1,
				      "runtime, zpktx 16 off: the texture alive, stage 0's reference (%u)",
				      refs[0]);
		}
		printf("runtime, the body's setters deferred, a release from another stage inside the segment: at once alive %d (%u references), deferred alive %d (%u), the mutation (no settlement first) alive %d\n",
		       alive[0], refs[0], alive[1], refs[1], alive[2]);
	}
	/*
	 * a first store whose release would be the old value's last: made at
	 * once (its destruction where the sequence makes it); the mutation
	 * (deferred whatever the count) found: the texture outlives the store,
	 * and the dry check finds it
	 */
	for (int mut = 0; mut < 2; ++mut) {
		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21, 1, g_out);
		const uint32_t x = rd32(g_out);

		d3d8_host_texture(0, x);
		/* The game's reference given up: the device's the last. */
		call(x, U_Release, 0);
		d3d8_zone4_pktx_set(16u);
		d3d8_zone4_pkt_arm(1, 1000000u);
		hz_draw();
		hz_draw();
		const int hx = hz_draw();
		uint64_t e0[3], e1[3], y0[4], y1[4];

		d3d8_zone4_deferred_dry(y0);
		d3d8_zone4_deferred_stats(e0);
		const uint32_t gx0 = d3d8_zone4_test_texgen(x);

		d3d8_zone4_test_mutation(
			mut ? 1048576u /* ZPM_DEFER_LASTREF */ : 0u);
		d3d8_host_texture(0, g_hz_tex[0]);
		d3d8_zone4_test_mutation(0);
		const uint32_t gx1 = d3d8_zone4_test_texgen(x);

		d3d8_zone4_deferred_stats(e1);
		rs(16, 0);
		const uint32_t gx2 = d3d8_zone4_test_texgen(x);

		d3d8_zone4_deferred_dry(y1);
		d3d8_zone4_pkt_arm(1, 0);
		d3d8_zone4_pktx_set(0);
		if (!mut)
			CHECK(hx && gx0 != 0 && gx1 == 0 &&
				      e1[2] == e0[2] + 1 && y1[1] == y0[1],
			      "runtime, zpktx 16: a store releasing the old value's last reference made at once (the texture destroyed there; hit %d)",
			      hx);
		else
			CHECK(hx && gx0 != 0 && gx1 != 0 && gx2 == 0 &&
				      y1[1] > y0[1],
			      "runtime, zpktx 16: the mutation (deferred whatever the count) found: the texture outlived the store, destroyed at the close, the dry check different (%llu)",
			      (unsigned long long)(y1[1] - y0[1]));
	}
	d3d8_host_stream(0, g_hz_vb[0], 36);
}

/*
 * --- (zpktfast) the front's new items under the runtime: a random walk
 * (the stores: the game's calls and the body's, the target, state
 * blocks, lights, textures, streams, the per-draw values) drawn once without
 * the lever and once with each item, from the same state and the same seed:
 * every packet a hit hands the runtime the same, field for field (a running
 * hash), the hits the same, the scene's books and the sun's votes the same;
 * then with the dry checks (the hoist's whole path one hit in 3, the runtime's
 * one in 5): none different, the items' own dry checks none different; the
 * mutations found ---
 */
struct F2Run {
	uint64_t sig, scene;
	unsigned int nsig, hits;
	struct D3d8PktFront f;
	struct D3d8Z4HStats h;
};
static uint32_t g_f2_lw
	/*
	 * (the light's words the walk's light store starts from: the same at
	 * every run's start)
	 */
	[26];
static void f2_walk(const uint8_t *pre, uint32_t bits, int heads, uint32_t seed,
		    unsigned int steps, struct F2Run *o)
{
	wz_walk_restore();
	for (uint32_t k = 0; k < 26; ++k)
		wr32(g_hz_lw + 4 * k, g_f2_lw[k]);
	d3d8_state_load(pre);
	hz_books_reset();
	wz_frame();
	wz_state();
	d3d8_zone4_test_scene_reset();
	g_hz_heads = heads;
	g_hz_held.pkt = NULL;
	d3d8_zone4_pkt_fast(bits);
	g_hp_sig = 0;
	g_hp_sig_n = 0;
	g_hz_rng = seed;
	unsigned int hits = 0;
	struct D3d8PktFront f0;
	struct D3d8Z4HStats h0;

	d3d8_zone4_pkt_stats(&f0);
	d3d8_zone4_hoist_stats(&h0);
	for (unsigned int i = 0; i < steps; ++i) {
		wz_walk_store();
		for (uint32_t d = 1 + hz_rand(4); d; --d) {
			g_hz_k = hz_rand(4);
			hits += (unsigned int)hz_draw();
		}
	}
	o->sig = g_hp_sig, o->nsig = g_hp_sig_n, o->hits = hits,
	o->scene = d3d8_zone4_test_scene_sig();
	d3d8_zone4_pkt_stats(&o->f);
	d3d8_zone4_hoist_stats(&o->h);
	/* (the counts this run's: the stats' deltas) */
	uint64_t *a = (uint64_t *)&o->f;
	const uint64_t *b = (const uint64_t *)&f0;

	for (size_t k = 0; k < sizeof(o->f) / 8; ++k)
		a[k] -= b[k];
	o->h.dry_compared -= h0.dry_compared,
		o->h.dry_different -= h0.dry_different, o->h.hits -= h0.hits;
	d3d8_zone4_pkt_fast(0u);
	g_hz_heads = 0;
}
static void fast2_checks(void)
{
	const uint32_t nb = d3d8_state_bytes();
	uint8_t *pre = (uint8_t *)malloc(nb);

	d3d8_state_save(pre);
	hz_words(g_f2_lw, g_hz_lw, 26);
	const uint32_t base =
		/*
		 * (round 1's items on in every run: the passes by their
		 * content, the lights' copy)
		 */
		3u;
	const unsigned int steps = 1500;
	const uint32_t seeds[2] = { 0x2545F491u, 0x6A09E667u };

	for (int k = 0; k < 2; ++k) {
		struct F2Run off, on[5];

		f2_walk(pre, base, 0, seeds[k], steps, &off);
		static const uint32_t bits[5] = { 4u, 8u, 16u, 0u, 28u };
		static const int heads[5] = { 0, 0, 0, 1, 1 };
		static const char *const name[5] = {
			"4 (the values held)", "8 (the scene's step once)",
			"16 (the gates held)", "the heads by their number",
			"every item"
		};
		for (int b = 0; b < 5; ++b) {
			f2_walk(pre, base | bits[b], heads[b], seeds[k], steps,
				&on[b]);
			CHECK(on[b].nsig == off.nsig && on[b].sig == off.sig &&
				      on[b].hits == off.hits,
			      "zpktfast, %s, walk %d: every packet handed to the runtime the same as without it (%u of %u packets, %u of %u hits)",
			      name[b], k, on[b].nsig, off.nsig, on[b].hits,
			      off.hits);
			CHECK(on[b].scene == off.scene,
			      "zpktfast, %s, walk %d: the scene's books and the sun's votes the same",
			      name[b], k);
		}
		printf("zpktfast, walk %d: %u packets, %u hits; values held %llu, the Z1 packet in its own fields %llu, the notes from their plan %llu, the sun's directions held %llu (made %llu), gates held %llu, heads held in the packet %llu of %llu\n",
		       k, off.nsig, off.hits,
		       (unsigned long long)on[4].f.vals_held,
		       (unsigned long long)on[4].f.native_lean,
		       (unsigned long long)on[4].f.scene_planned,
		       (unsigned long long)on[4].f.sun_kept,
		       (unsigned long long)on[4].f.sun_made,
		       (unsigned long long)on[4].f.gates_held,
		       (unsigned long long)g_hz_heads_kept,
		       (unsigned long long)g_hz_heads_given);
		CHECK(on[0].f.vals_held > 50 && on[1].f.scene_planned > 50 &&
			      on[2].f.gates_held > 50 &&
			      on[4].f.gates_held > 50,
		      "zpktfast, walk %d: each item at work (values held %llu, notes planned %llu, gates held %llu)",
		      k, (unsigned long long)on[0].f.vals_held,
		      (unsigned long long)on[1].f.scene_planned,
		      (unsigned long long)on[2].f.gates_held);
	}
	CHECK(g_hz_heads_kept > 50 && g_hz_heads_bad == 0,
	      "zpktfast 8: heads held in the packet (%llu of %llu), every head given the record's (%llu not)",
	      (unsigned long long)g_hz_heads_kept,
	      (unsigned long long)g_hz_heads_given,
	      (unsigned long long)g_hz_heads_bad);
	/*
	 * the dry checks: the hoist's whole path one hit in 3, the runtime's
	 * one in 5, with every item
	 */
	{
		struct F2Run d;

		d3d8_zone4_hoist_hook(&g_hz_fns, 3, 0);
		d3d8_zone4_pkt_arm(1, 5);
		f2_walk(pre, base | 28u, 1, 0x3C6EF372u, steps, &d);
		d3d8_zone4_pkt_arm(1, 0);
		d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
		printf("zpktfast, the dry checks: the hoist's %llu compared, %llu different; values %llu compared, %llu different; the hold %llu compared, %llu different\n",
		       (unsigned long long)d.h.dry_compared,
		       (unsigned long long)d.h.dry_different,
		       (unsigned long long)d.f.vals_dry,
		       (unsigned long long)d.f.vals_dry_different,
		       (unsigned long long)d.f.hold_dry,
		       (unsigned long long)d.f.hold_dry_different);
		CHECK(d.h.dry_compared > 200 && d.h.dry_different == 0,
		      "zpktfast: the hoist's dry draws none different (%llu of %llu: %s)",
		      (unsigned long long)d.h.dry_different,
		      (unsigned long long)d.h.dry_compared, d.h.dry_first);
		CHECK(d.f.vals_dry > 10 && d.f.vals_dry_different == 0,
		      "zpktfast 4: the held values' dry check none different (%llu of %llu)",
		      (unsigned long long)d.f.vals_dry_different,
		      (unsigned long long)d.f.vals_dry);
		CHECK(d.f.hold_dry > 10 && d.f.hold_dry_different == 0,
		      "zpktfast 16: the hold's dry check none different (%llu of %llu)",
		      (unsigned long long)d.f.hold_dry_different,
		      (unsigned long long)d.f.hold_dry);
	}
	/*
	 * the mutations: 2 the held colours' words not compared (the packets
	 * differ from the walk's without the lever: found); 4 the characters'
	 * scope not forgetting the hold (a hit inside a character's mesh, which
	 * the gate refuses: found)
	 */
	{
		struct F2Run off, mu;

		f2_walk(pre, base, 0, seeds[0], steps, &off);
		d3d8_zone4_pkt_fast_mutation(2u);
		f2_walk(pre, base | 4u, 0, seeds[0], steps, &mu);
		d3d8_zone4_pkt_fast_mutation(0u);
		CHECK(mu.sig != off.sig,
		      "zpktfast 4's mutation (the held colours' words not compared): found, the packets differ");
	}
	for (int mut = 0; mut < 2; ++mut) {
		wz_walk_restore();
		d3d8_state_load(pre);
		hz_books_reset();
		wz_frame();
		wz_state();
		d3d8_zone4_pkt_fast_mutation(mut ? 4u : 0u);
		d3d8_zone4_pkt_fast(base | 16u);
		hz_draw();
		hz_draw();
		hz_draw();
		const int open = g_hp_open, a = hz_draw();
		struct D3d8Z4HStats x0, x1;

		d3d8_zone4_hoist_stats(&x0);
		d3d8_chars_scope(1);
		const int b = hz_draw();

		d3d8_chars_scope(0);
		d3d8_zone4_hoist_stats(&x1);
		d3d8_zone4_pkt_fast(0u);
		d3d8_zone4_pkt_fast_mutation(0u);
		if (!mut)
			CHECK(open && a == 1 && b == 0 &&
				      x1.gates[6] == x0.gates[6] + 1,
			      "zpktfast 16: a hit inside a character's mesh refused by its gate with the gates held (the scope forgot them)");
		else
			CHECK(open && a == 1 && b == 1 &&
				      x1.gates[6] == x0.gates[6],
			      "zpktfast 16's mutation (the characters' scope not forgetting the hold): found, a hit drawn inside a character's mesh");
	}
	wz_walk_restore();
	d3d8_state_load(pre);
	free(pre);
	hz_books_reset();
}

static void pkt_checks(void)
{
	hz_setup();
	hz_books_reset();
	g_hz_refuse = 0;
	g_hz_k = 0;
	d3d8_zone4_hoist_set(1);
	g_hz_fns.pkt_run = hz_pkt_run;
	g_hz_fns.pkt_exit = hz_pkt_exit;
	d3d8_zone4_pkt_arm(1, 0);
	CHECK(d3d8_zone4_pkt_set(2) == 0 && d3d8_zone4_pkt_get() == 2,
	      "runtime: armed, the lever at 2");
	g_hp_mode = 1;
	CHECK(wz_bind(), "runtime: a way bound, its next draw a hit");
	const int r0 = g_hp_runs;

	CHECK(hz_draw() == 1 && g_hp_runs == r0 + 1 && g_hp_open,
	      "runtime: a hit handed to the runtime (pkt_run), a segment open");
	/* the body's own setters between two hits: no exit */
	int e0 = g_hp_exits;

	d3d8_host_rs(27, 0), d3d8_host_rs(14, 1), d3d8_host_tss(0, 13, 1),
		d3d8_host_texture(0, g_hz_tex[0]),
		d3d8_host_stream(0, g_hz_vb[0], 36);
	CHECK(g_hp_exits == e0 && g_hp_open,
	      "runtime: the body's setters leave the segment open");
	/*
	 * the game's call (a COM method through its thunk): the hook closes it,
	 * once
	 */
	rs(16, 0);
	CHECK(g_hp_exits == e0 + 1 && !g_hp_open,
	      "runtime: the game's call closes the segment (the exit hook)");
	rs(16, 0);
	CHECK(g_hp_exits == e0 + 1,
	      "runtime: a call with no segment open closes nothing");
	hz_draw(),
		/* (the setters above moved V: a miss that binds, then hits) */
		hz_draw();
	/* the whole path's d3d8_host_draw (a miss's): closes it */
	{
		struct D3d8Z4HStats x0, x1;

		d3d8_zone4_hoist_stats(&x0);
		const int hh = hz_draw();

		d3d8_zone4_hoist_stats(&x1);
		if (!hh)
			for (unsigned int k = 0; d3d8_zone4_hoist_why(k); ++k)
				if (x1.refused[k] != x0.refused[k])
					printf("  runtime: refused for %s\n",
					       d3d8_zone4_hoist_why(k));
		CHECK(hh == 1 && g_hp_open, "runtime: a hit again");
	}
	e0 = g_hp_exits;
	d3d8_host_draw(4, 0, 2);
	CHECK(g_hp_exits == e0 + 1,
	      "runtime: the whole path's draw closes the segment first");
	/*
	 * the numbers: the instance the same while the world is; another world
	 * another; the pass another at the viewport or projection; the lights'
	 * generation the same at the sun's same words again, another at its
	 * words, an enable, the material, AMBIENT
	 */
	hz_draw();
	const struct D3d8PktIds a = g_hp_last;

	hz_draw();
	CHECK(g_hp_last.inst == a.inst && g_hp_last.pass == a.pass &&
		      g_hp_last.lgen == a.lgen && g_hp_last.zbias == a.zbias,
	      "runtime: two hits of one instance: the same numbers");
	{
		static const float w2[16] = { 1, 0, 0, 0, 0,	 1, 0, 0,
					      0, 0, 1, 0, 0.25f, 0, 0, 1 };
		uint32_t ww[16];

		for (int k = 0; k < 16; ++k)
			ww[k] = fbits(w2[k]);
		d3d8_host_transform(0x100, ww);
	}
	hz_draw();
	CHECK(g_hp_last.inst != a.inst && g_hp_last.pass == a.pass,
	      "runtime: another world, another instance (the same pass)");
	const struct D3d8PktIds b = g_hp_last;

	viewport(0, 0, 500, 500);
	hz_draw();
	hz_draw();
	CHECK(g_hp_last.pass != b.pass,
	      "runtime: another viewport, another pass");
	const struct D3d8PktIds c = g_hp_last;

	viewport(0, 0, 500, 500);
	hz_draw();
	CHECK(g_hp_last.pass == c.pass,
	      "runtime: the same viewport set again, the same pass");
	{
		static const float pr[16] = { 1.5f, 0, 0,     0, 0,	1.5f,
					      0,    0, 0,     0, 1.01f, 1,
					      0,    0, -0.1f, 0 };
		for (uint32_t k = 0; k < 16; ++k)
			wr32(g_hz_ww[2] + 4 * k, fbits(pr[k]));
		call(g_dev, D_SetTransform, 2, 3, g_hz_ww[2]);
		hz_draw();
		hz_draw();
		CHECK(g_hp_last.pass != c.pass,
		      "runtime: another projection, another pass");
	}
	{
		const uint32_t sun[26] = { 3,		fbits(0.7f),
					   fbits(0.6f), fbits(0.5f),
					   fbits(1),	0,
					   0,		0,
					   0,		fbits(0.1f),
					   fbits(0.1f), fbits(0.1f),
					   fbits(1),	0,
					   0,		0,
					   fbits(0.3f), fbits(-0.8f),
					   fbits(0.2f), 0,
					   0,		0,
					   0,		0,
					   0,		0 };
		d3d8_host_light(0, sun);
		hz_draw();
		hz_draw();
		const uint32_t l0 = g_hp_last.lgen;

		d3d8_host_light(0, sun);
		hz_draw();
		int ok = g_hp_last.lgen == l0, okb = ok;
		uint32_t sun2[26];

		memcpy(sun2, sun, sizeof(sun2));
		sun2[1] = fbits(0.75f);
		d3d8_host_light(0, sun2);
		hz_draw();
		ok &= g_hp_last.lgen != l0;
		okb |= (g_hp_last.lgen != l0) << 1;
		/*
		 * Slot 1 off first, whatever the tests before left: its enable
		 * below then a change.
		 */
		d3d8_host_light_enable(1, 0);
		hz_draw();
		hz_draw();
		hz_draw();
		uint32_t l1 = g_hp_last.lgen;

		d3d8_host_light_enable(1, 1);
		{
			struct D3d8Z4HStats x0, x1;

			d3d8_zone4_hoist_stats(&x0);
			/*
			 * A light enabled moves the read set: a miss that
			 * binds, then hits.
			 */
			const int h1 = hz_draw(), h2 = hz_draw(),
				  h3 = hz_draw();
			d3d8_zone4_hoist_stats(&x1);
			if (!(h2 || h3))
				for (unsigned int k = 0;
				     d3d8_zone4_hoist_why(k); ++k)
					if (x1.refused[k] != x0.refused[k])
						printf("  runtime: after the enable, refused for %s (%d %d %d)\n",
						       d3d8_zone4_hoist_why(k),
						       h1, h2, h3);
		}
		ok &= g_hp_last.lgen != l1;
		okb |= (g_hp_last.lgen != l1) << 2;
		l1 = g_hp_last.lgen;
		d3d8_host_light_enable(1, 0);
		d3d8_host_light(0, sun);
		hz_draw();
		hz_draw();
		l1 = g_hp_last.lgen;
		uint32_t mw[17] = { 0 };

		mw[0] = fbits(0.5f);
		d3d8_host_material(mw);
		hz_draw();
		hz_draw();
		ok &= g_hp_last.lgen != l1;
		okb |= (g_hp_last.lgen != l1) << 3;
		l1 = g_hp_last.lgen;
		d3d8_host_rs(139, 0xFF101010u);
		hz_draw();
		hz_draw();
		ok &= g_hp_last.lgen != l1;
		okb |= (g_hp_last.lgen != l1) << 4;
		if (!ok)
			printf("  runtime: the lights' generation: %u %u %u (steps %x)\n",
			       l0, l1, g_hp_last.lgen, (unsigned int)okb);
		CHECK(ok,
		      "runtime: the lights' generation: the same at the sun's same words, another at its words, an enable, the material, AMBIENT");
	}
	/*
	 * the note's accumulator: the hits' counts reach the readers
	 * (d3d8_draw_counts) whether the segment closed or not
	 */
	{
		hz_draw();
		hz_draw();
		uint64_t d0, v0, d1, v1;

		d3d8_draw_counts(&d0, &v0);
		int hits = 0;

		for (int k = 0; k < 5; ++k)
			hits += hz_draw();
		d3d8_draw_counts(&d1, &v1);
		CHECK(hits == 5 && d1 - d0 == 5 && v1 - v0 == 5 * 6,
		      "runtime: the hits' counts accumulated and read whole (%llu draws, %llu vertices)",
		      (unsigned long long)(d1 - d0),
		      (unsigned long long)(v1 - v0));
	}
	/*
	 * a record without lists: slice 1's run (way_run) on the same way. The
	 * back end closed the segment before it: the front's books
	 * say so, the hit neither timed as the runtime's nor its note
	 * accumulated (the clock on: the hook's timed)
	 */
	hz_draw();
	hz_draw();
	d3d8_zone4_hoist_hook(&g_hz_fns, 0, 1);
	struct D3d8PktFront fa, fb, fc;

	d3d8_zone4_pkt_stats(&fa);
	g_hp_mode = -1;
	const uint64_t w0 = g_hz_runs;
	{
		uint64_t d0, v0, d1, v1;

		d3d8_draw_counts(&d0, &v0);
		CHECK(hz_draw() == 1 && g_hz_runs == w0 + 1,
		      "runtime: a record without lists drawn by slice 1's run");
		/*
		 * A game's call: the front's exit hook, a segment it thinks
		 * open closed.
		 */
		rs(16, 0);
		d3d8_zone4_pkt_stats(&fb);
		d3d8_draw_counts(&d1, &v1);
		CHECK(fb.timed == fa.timed && fb.drawn == fa.drawn &&
			      fb.nolists == fa.nolists + 1 &&
			      fb.hook_exits == fa.hook_exits && d1 - d0 == 1,
		      "runtime: slice 1's run of a record without lists not timed or noted as the runtime's, no segment left open in the front's books (timed %llu, hook exits %llu)",
		      (unsigned long long)(fb.timed - fa.timed),
		      (unsigned long long)(fb.hook_exits - fa.hook_exits));
	}
	g_hp_mode = 1;
	hz_draw();
	hz_draw();
	d3d8_zone4_pkt_stats(&fb);
	CHECK(hz_draw() == 1, "runtime: a hit again after slice 1's run");
	d3d8_zone4_pkt_stats(&fc);
	CHECK(fc.timed == fb.timed + 1 && fc.drawn == fb.drawn + 1,
	      "runtime: the runtime's hit timed as its own");
	d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
	/* the runtime refused: the whole path draws it */
	g_hp_mode = 0;
	CHECK(hz_draw() == 0,
	      "runtime: refused by the runtime, the whole path draws it");
	g_hp_mode = 1;
	hz_draw();
	/* the lever at 1: slice 1's run, pkt_run not asked */
	CHECK(d3d8_zone4_pkt_set(1) == 0, "runtime: the lever to 1");
	const int r1 = g_hp_runs;
	const uint64_t w1 = g_hz_runs;

	hz_draw();
	CHECK(g_hp_runs == r1 && g_hz_runs == w1 + 1,
	      "runtime: the lever at 1, slice 1's run");
	d3d8_zone4_pkt_set(2);
	/*
	 * the runtime's dry check, one hit in two: its draw (from a full
	 * reload, then as the segment left GX, in turn) handed to the back end,
	 * then the hoist's dry draw: the whole path, its books compared with
	 * the note
	 */
	{
		struct D3d8Z4HStats h0, h1;

		d3d8_zone4_hoist_stats(&h0);
		d3d8_zone4_pkt_arm(1, 2);
		memset(g_hp_dry, 0, sizeof(g_hp_dry));
		int drawn = 0;

		for (int k = 0; k < 12; ++k)
			drawn += hz_draw();
		d3d8_zone4_pkt_arm(1, 0);
		d3d8_zone4_hoist_stats(&h1);
		CHECK(g_hp_dry[1] >= 2 && g_hp_dry[2] >= 2 && drawn >= 5,
		      "runtime: the dry draws, from a full reload and not, in turn (%d, %d; %d hits)",
		      g_hp_dry[1], g_hp_dry[2], drawn);
		CHECK(h1.dry_compared > h0.dry_compared &&
			      h1.dry_different == h0.dry_different,
		      "runtime: the dry draws' whole path compared with the note, none different (%llu compared)",
		      (unsigned long long)(h1.dry_compared - h0.dry_compared));
	}
	/*
	 * (zpktfast) 1: the passes numbered by their content (a content met
	 * again among the last ones takes its number again; without the lever,
	 * a new one); the mutation (a content's projection not compared) found.
	 * 2: the lights' copy left in the packet where it holds it: the
	 * packet's lights, count and kinds those the copy gives, at the same
	 * lights, at another light's words, after the lever's 1 (fill_lights
	 * into the packet) and with the hoist's dry check (its whole path's
	 * lights compared with the packet's)
	 */
	{
		struct D3d8PktFront f0, f1;
		const uint32_t sun_a[26] = { 3,		  fbits(0.7f),
					     fbits(0.6f), fbits(0.5f),
					     fbits(1),	  0,
					     0,		  0,
					     0,		  fbits(0.1f),
					     fbits(0.1f), fbits(0.1f),
					     fbits(1),	  0,
					     0,		  0,
					     fbits(0.3f), fbits(-0.8f),
					     fbits(0.2f), 0,
					     0,		  0,
					     0,		  0,
					     0,		  0 };
		uint32_t sun_b[26];

		memcpy(sun_b, sun_a, sizeof(sun_b));
		sun_b[2] = fbits(0.25f);
		hz_draw();
		d3d8_zone4_pkt_stats(&f0);
		d3d8_zone4_pkt_fast(1u);
		viewport(0, 0, 500, 500);
		hz_draw();
		const uint32_t p1 = g_hp_last.pass;

		viewport(0, 0, 400, 400);
		hz_draw();
		const uint32_t p2 = g_hp_last.pass;

		viewport(0, 0, 500, 500);
		hz_draw();
		const uint32_t p3 = g_hp_last.pass;

		d3d8_zone4_pkt_stats(&f1);
		CHECK(p2 != p1 && p3 == p1 && f1.pass_kept > f0.pass_kept,
		      "zpktfast 1: a pass's content met again takes its number again (%u, %u, %u; kept %llu)",
		      p1, p2, p3,
		      (unsigned long long)(f1.pass_kept - f0.pass_kept));
		d3d8_zone4_pkt_fast(0u);
		viewport(0, 0, 400, 400);
		hz_draw();
		const uint32_t p4 = g_hp_last.pass;

		viewport(0, 0, 500, 500);
		hz_draw();
		CHECK(p4 != p2 && g_hp_last.pass != p1 && g_hp_last.pass != p4,
		      "zpktfast 0: a content met again takes a new number");
		{
			/*
			 * (the mutation: another projection at the same
			 * viewport takes the first's number; the lever without
			 * it, another)
			 */
			static const float pa[16] = { 1.5f, 0,	  0,	 0,
						      0,    1.5f, 0,	 0,
						      0,    0,	  1.01f, 1,
						      0,    0,	  -0.1f, 0 };
			static const float pb[16] = { 1.25f, 0,	    0,	   0,
						      0,     1.25f, 0,	   0,
						      0,     0,	    1.01f, 1,
						      0,     0,	    -0.1f, 0 };
			uint32_t got[2][2];

			for (int mu = 0; mu < 2; ++mu) {
				d3d8_zone4_pkt_fast(1u);
				d3d8_zone4_pkt_fast_mutation((uint32_t)mu);
				for (int j = 0; j < 2; ++j) {
					for (uint32_t k = 0; k < 16; ++k)
						wr32(g_hz_ww[2] + 4 * k,
						     fbits(j ? pb[k] : pa[k]));
					call(g_dev, D_SetTransform, 2, 3,
					     g_hz_ww[2]);
					hz_draw();
					hz_draw();
					got[mu][j] = g_hp_last.pass;
				}
			}
			d3d8_zone4_pkt_fast(0u),
				d3d8_zone4_pkt_fast_mutation(0u);
			CHECK(got[0][1] != got[0][0],
			      "zpktfast 1: another projection, another pass");
			CHECK(got[1][1] == got[1][0],
			      "zpktfast's mutation (a content's projection not compared): found, another projection the first's number");
		}
		/* 2: the lights' copy */
		struct GfxLight ref_a[GFX_NLIGHTS], ref_b[GFX_NLIGHTS];
		uint8_t nl_a, lt_a[GFX_NLIGHTS];

		d3d8_host_light(0, sun_a);
		hz_draw();
		hz_draw();
		memcpy(ref_a, g_hp_light, sizeof(ref_a)),
			nl_a = g_hp_nl, memcpy(lt_a, g_hp_lt, sizeof(lt_a));
		d3d8_host_light(0, sun_b);
		hz_draw();
		hz_draw();
		memcpy(ref_b, g_hp_light, sizeof(ref_b));
		CHECK(nl_a > 0 && memcmp(ref_a, ref_b, sizeof(ref_a)) != 0,
		      "zpktfast 2: the test's two suns lit, apart (%u lights)",
		      nl_a);
		d3d8_host_light(0, sun_a);
		d3d8_zone4_pkt_fast(2u);
		int same = 1, hits = 0;

		d3d8_zone4_pkt_stats(&f0);
		for (int k = 0; k < 4; ++k) {
			hits += hz_draw();
			same &= !memcmp(g_hp_light, ref_a, sizeof(ref_a)) &&
				g_hp_nl == nl_a &&
				!memcmp(g_hp_lt, lt_a, sizeof(lt_a));
		}
		d3d8_zone4_pkt_stats(&f1);
		CHECK(hits == 4 && same && f1.lights_kept - f0.lights_kept >= 3,
		      "zpktfast 2: the packet's lights the copy's, left in the packet (%llu of 4)",
		      (unsigned long long)(f1.lights_kept - f0.lights_kept));
		d3d8_host_light(0, sun_b);
		hz_draw();
		CHECK(!memcmp(g_hp_light, ref_b, sizeof(ref_b)),
		      "zpktfast 2: another sun's words: the copy made again, given to the packet");
		/*
		 * (the lever's 1: fill_lights into the packet, the sun a's;
		 * then 2 again with the sun b, whose copy is as it was: copied
		 * in)
		 */
		CHECK(d3d8_zone4_pkt_set(1) == 0,
		      "zpktfast 2: the lever zpkt to 1");
		d3d8_host_light(0, sun_a);
		hz_draw();
		d3d8_zone4_pkt_set(2);
		d3d8_host_light(0, sun_b);
		hz_draw();
		hz_draw();
		CHECK(!memcmp(g_hp_light, ref_b, sizeof(ref_b)),
		      "zpktfast 2: after a packet filled by fill_lights, the copy's lights again");
		{
			struct D3d8Z4HStats h0, h1;

			d3d8_zone4_hoist_stats(&h0);
			d3d8_zone4_pkt_arm(1, 2);
			int drawn = 0;

			for (int k = 0; k < 12; ++k) {
				if (k == 6)
					d3d8_host_light(0, sun_a);
				drawn += hz_draw();
			}
			d3d8_zone4_pkt_arm(1, 0);
			d3d8_zone4_hoist_stats(&h1);
			CHECK(drawn >= 5 && h1.dry_compared > h0.dry_compared &&
				      h1.dry_different == h0.dry_different,
			      "zpktfast 2: the hoist's dry draws (the whole path's lights against the packet's) none different (%llu compared)",
			      (unsigned long long)(h1.dry_compared -
						   h0.dry_compared));
		}
		d3d8_zone4_pkt_fast(0u);
		d3d8_host_light(0, sun_a);
	}
	fast2_checks(); /* (zpktfast) */
	defer_checks(); /* */
	/*
	 * the hook's mutation: left out of the game's calls, a call no longer
	 * closes the segment (found)
	 */
	hz_draw();
	hz_draw();
	CHECK(g_hp_open, "runtime: a segment open before the mutation's call");
	e0 = g_hp_exits;
	d3d8_zone4_pkt_test_hook_out(1);
	rs(16, 1);
	d3d8_zone4_pkt_test_hook_out(0);
	CHECK(g_hp_exits == e0,
	      "runtime: the mutation (the hook left out of the game's calls) found: the call did not close the segment");
	rs(16, 0);
	CHECK(g_hp_exits == e0 + 1,
	      "runtime: the hook back: the next call closes it");
	/*
	 * the front's own cost on this host: a hit handed to the runtime
	 * against slice 1's (the stand-in back end's runs are counters)
	 */
	{
		double ns[2] = { 0, 0 };

		for (int mode = 2; mode >= 1; --mode) {
			d3d8_zone4_pkt_set(mode);
			hz_draw();
			hz_draw();
			const int reps = 20000;
			int hit = 0;
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			for (int i = 0; i < reps; ++i)
				hit += hz_draw();
			clock_gettime(CLOCK_MONOTONIC, &t1);
			ns[mode - 1] = ((double)(t1.tv_sec - t0.tv_sec) * 1e9 +
					(double)(t1.tv_nsec - t0.tv_nsec)) /
				       reps;
			CHECK(hit == reps,
			      "runtime: the cost loop is all hits (%d of %d, lever %d)",
			      hit, reps, mode);
		}
		d3d8_zone4_pkt_set(2);
		printf("runtime: the front's cost on this host: a hit for the runtime %.0f ns, for slice 1's run %.0f ns\n",
		       ns[1], ns[0]);
	}
	struct D3d8PktFront f;

	d3d8_zone4_pkt_stats(&f);
	printf("runtime's front: tried %llu, drawn %llu, refused %llu, no lists %llu, the hook's exits %llu, dry %llu, lights' copies made %llu\n",
	       (unsigned long long)f.tried, (unsigned long long)f.drawn,
	       (unsigned long long)f.refused, (unsigned long long)f.nolists,
	       (unsigned long long)f.hook_exits, (unsigned long long)f.dry,
	       (unsigned long long)f.lights_made);
	d3d8_zone4_pkt_arm(0, 0);
	g_hz_fns.pkt_run = NULL;
	g_hz_fns.pkt_exit = NULL;
	hz_teardown();
	viewport(0, 0, 640, 480);
}

static void ways_checks(void)
{
	hz_setup();
	hz_books_reset();
	g_hz_refuse = 0;
	g_hz_k = 0;
	d3d8_zone4_hoist_set(1);
	uint32_t lr = galloc(8);

	if (!g_hz_rt) {
		call(g_dev, D_CreateTexture, 7, 512, 512, 1,
		     1 /* RENDERTARGET */, 21, 0, g_out);
		g_hz_rt = rd32(g_out);
		call(g_hz_rt, T_GetSurfaceLevel, 2, 0, g_out);
		g_hz_rt_s = rd32(g_out);
	}

	/*
	 * --- the residue scene: the ways hit through it, the S-key's reference
	 * (the same sequence) does not ---
	 */
	{
		const int n = (int)WZ_NRESID;
		int hits[2] = { 0, 0 }, bf = 0;

		for (int mode = 1; mode >= 0; --mode) {
			hz_teardown();
			g_hz_ways = mode;
			hz_setup();
			d3d8_zone4_hoist_set(1);
			hz_books_reset();
			hits[mode] = wz_residue(&bf);
		}
		CHECK(bf == 0, "ways residue: the bindings made (%d not)", bf);
		CHECK(hits[1] == 3 * n,
		      "ways: every store into a field no zone draw reads is a hit (%d of %d)",
		      hits[1], 3 * n);
		CHECK(hits[0] <= hits[1] / 2,
		      "the S-key's reference misses where the ways hit (S-key %d hits, ways %d, of %d)",
		      hits[0], hits[1], 3 * n);
		printf("ways: the residue scene: %d stores no zone draw reads, a hit by the ways %d times, by the S-key's reference %d\n",
		       n, hits[1], hits[0]);
		hz_teardown();
		g_hz_ways = 1;
		hz_setup();
		d3d8_zone4_hoist_set(1);
		hz_books_reset();
		/*
		 * the slice's over-hashing mutations (a transform hashed
		 * whatever its flags, the stage states past the draw's stages
		 * hashed), each found as hits lost in this scene
		 */
		static const struct {
			uint32_t bit;
			const char *what;
		} over[] = {
			{ 1024, "a texture transform hashed ungated" },
			{ 2048,
			  "the stage states past the draw's stages hashed" }
		};
		for (unsigned int m = 0; m < 2; ++m) {
			int bf2 = 0;

			hz_books_reset();
			wz_mut(over[m].bit);
			const int h = wz_residue(&bf2);

			wz_mut(0);
			CHECK(h < hits[1],
			      "ways: the mutation \"%s\" found: hits lost in the residue scene (%d of %d)",
			      over[m].what, h, hits[1]);
		}
		hz_books_reset();
	}

	/*
	 * --- the front's cost on this host: a hit of the ways against a hit of
	 * the S-key's mode (the stand-in back end's run is a counter, so this
	 * is d3d8.c's own work: the gates, the key or the way, the partial
	 * packet, the scene step, the note) ---
	 */
	{
		double ns[2] = { 0, 0 };

		for (int mode = 1; mode >= 0; --mode) {
			hz_teardown();
			g_hz_ways = mode;
			hz_setup();
			d3d8_zone4_hoist_set(1);
			hz_books_reset();
			wz_bind();
			const int reps = 20000;
			int hit = 0;
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			for (int i = 0; i < reps; ++i)
				hit += hz_draw();
			clock_gettime(CLOCK_MONOTONIC, &t1);
			ns[mode] = ((double)(t1.tv_sec - t0.tv_sec) * 1e9 +
				    (double)(t1.tv_nsec - t0.tv_nsec)) /
				   reps;
			CHECK(hit == reps,
			      "ways: the cost loop is all hits (%d of %d)", hit,
			      reps);
		}
		printf("ways: the front's cost on this host: a hit by the ways %.0f ns, by the S-key's mode %.0f ns (%.2fx)\n",
		       ns[1], ns[0], ns[1] > 0 ? ns[0] / ns[1] : 0.0);
		hz_teardown();
		g_hz_ways = 1;
		hz_setup();
		d3d8_zone4_hoist_set(1);
		hz_books_reset();
	}

	/*
	 * --- the read fields: each moves the id, the draw is a miss (the whole
	 * path), and the next a hit ---
	 */
	{
		static const uint8_t rsr[] = { 7,   8,	 9,   19,  20,	23,
					       24,  25,	 28,  29,  35,	48,
					       52,  53,	 54,  55,  56,	57,
					       58,  59,	 137, 140, 141, 142,
					       145, 146, 147, 148, 168, 171 };
		int bad = 0;

		for (unsigned int i = 0; i < sizeof(rsr); ++i) {
			if (!wz_bind())
				++bad;
			const uint32_t v =
				7 + (uint32_t)
				/* (a value the state does not hold) */
				i;
			wz_sset_rs(rsr[i], v);
			struct D3d8Z4HStats a, b;

			d3d8_zone4_hoist_stats(&a);
			const int h = hz_draw();

			d3d8_zone4_hoist_stats(&b);
			if (h || b.hits != a.hits)
				++bad, printf("  ways: render state %u changed and the draw was a hit\n",
					      rsr[i]);
			if (hz_draw() != 1)
				++bad, printf("  ways: render state %u: no hit after the whole path bound it\n",
					      rsr[i]);
		}
		CHECK(bad == 0,
		      "ways: each render state build_draw reads moves the id (a miss), and its binding is a hit (%d wrong)",
		      bad);
		bad = 0;
		/*
		 * stage 1 enabled: a second stage (the id holds the stage
		 * count); the stage's own states, then textures 1 and 2, a
		 * transform with flags
		 */
		if (!wz_bind())
			++bad;
		d3d8_host_tss(1, 1, 4), d3d8_host_tss(1, 2, 2),
			d3d8_host_tss(1, 3, 1),
			d3d8_host_texture(1, g_hz_tex[1]);
		if (hz_draw())
			(++bad, printf("   second-stage step %d wrong\n", 1));
		if (hz_draw() != 1)
			(++bad, printf("   second-stage step %d wrong\n", 2));
		for (uint32_t t = 0; t < 2; ++t) {
			d3d8_host_texture(1, g_hz_tex[2 - t]);
			/*
			 * (the first is a texture the pair has no way for; the
			 * second goes back to the first's: the pair's other way
			 * holds it, a hit)
			 */
			if (hz_draw() != (int)t)
				(++bad,
				 printf("   second-stage step %d wrong\n", 3));
			if (hz_draw() != 1)
				(++bad,
				 printf("   second-stage step %d wrong\n", 4));
		}
		d3d8_host_tss(
			1, 24,
			2); /* (its transform's flags on: the matrix is read) */
		if (hz_draw())
			(++bad, printf("   second-stage step %d wrong\n", 5));
		if (hz_draw() != 1)
			(++bad, printf("   second-stage step %d wrong\n", 6));
		wz_sset_xf(17, 3);
		if (hz_draw())
			(++bad, printf("   second-stage step %d wrong\n", 7));
		if (hz_draw() != 1)
			(++bad, printf("   second-stage step %d wrong\n", 8));
		d3d8_host_tss(1, 1, 1);
		d3d8_host_tss(1, 24, 0);
		CHECK(bad == 0,
		      "ways: a second stage, its texture, its transform's flags and matrix move the id (%d wrong)",
		      bad);
		/*
		 * LIGHTING off: the lights' structure is not read, a light
		 * switched then is a hit; on, a light enabled is a miss
		 */
		bad = wz_lights();
		CHECK(bad == 0,
		      "ways: the lights' structure is read only with LIGHTING on (%d wrong)",
		      bad);
		wz_mut(4096);
		bad = wz_lights();
		wz_mut(0);
		CHECK(bad > 0,
		      "ways: the mutation \"the lights' structure hashed with LIGHTING off\" found (%d wrong)",
		      bad);
	}

	/*
	 * --- the completeness fuzz: a store that changes the packet changes V
	 * or the id; one that does not is outside the set ---
	 */
	{
		unsigned int total, changed, bad, over;
		char first[200] = "";

		wz_fuzz(0, &total, &changed, &bad, &over, first, sizeof(first));
		printf("ways: completeness fuzz: %u stores, %u changed the packet (the whole path's key), %u changed V or the id without changing it (the set's slack)\n",
		       total, changed, over);
		CHECK(bad == 0,
		      "ways: no store changed the packet without moving V or the read set's id (%u: %s)",
		      bad, first);
		CHECK(changed > 300,
		      "ways: the fuzz changed the packet enough to mean something (%u)",
		      changed);
		/*
		 * the slice's under-hashing mutation (SRCBLEND left out of the
		 * read set): found by the fuzz's blended baseline
		 */
		wz_mut(8192);
		wz_fuzz(1, &total, &changed, &bad, &over, first, sizeof(first));
		wz_mut(0);
		CHECK(bad > 0,
		      "ways: the mutation \"SRCBLEND left out of the read set\" found by the fuzz (%u stores moved the packet and not the id: %s)",
		      bad, first);
	}

	/*
	 * --- the outside of the set: values no zone draw reads change neither
	 * V nor the id ---
	 */
	{
		unsigned int bad = 0, n = 0;
		uint32_t id0, id1, z, v00, v10, v01, v11;
		uint64_t h;

		wz_frame();
		wz_state();
		d3d8_zone4_test_rset(&z, &id0, &h);
		d3d8_zone4_test_vword(4, &v00, &v10);
		for (uint32_t i = 0; i < 256; ++i) {
			int in_set = 0;
			static const uint8_t inz[] = {
				7,   8,	  9,   14,  15,	 19,  20,  22,	23,
				24,  25,  27,  28,  29,	 35,  47,  48,	52,
				53,  54,  55,  56,  57,	 58,  59,  137, 140,
				141, 142, 143, 145, 146, 147, 148, 168, 171
			};
			for (unsigned int k = 0; k < sizeof(inz); ++k)
				in_set |= inz[k] == i;
			if (in_set)
				continue;
			for (uint32_t v = 1; v < 4; ++v) {
				wz_sset_rs(i, v * 7 + i);
				d3d8_zone4_test_rset(&z, &id1, &h);
				d3d8_zone4_test_vword(4, &v01, &v11);
				++n;
				bad += id0 != id1 || v00 != v01 || v10 != v11;
			}
		}
		CHECK(bad == 0,
		      "ways: %u stores into render states outside the set (and not V) moved neither V nor the id (%u moved)",
		      n, bad);
	}

	/*
	 * --- the generations (C3): a refusal for each, and the mutation that
	 * leaves its source out lets the hit through ---
	 */
	{
		struct {
			const char *what;
			uint32_t mut;
			int kind;
		} gens[] = {
			{ "a texture's bytes written (a lock and unlock)",
			  262144, 0 },
			{ "a texture's LOD set (Texture_SetLOD)", 32768, 1 },
			{ "the render target changed and back (the id is the value's: a hit again)",
			  0, 2 },
			{ "the render target another surface", 131072, 3 },
			{ "a render state stored (st_rs's generation)", 65536,
			  4 },
			{ "a texture released and made again at the address", 0,
			  5 },
			{ "the record given up (its slot taken by another record: ABA)",
			  0, 6 },
		};
		for (unsigned int g = 0; g < ARRAY_SIZE(gens); ++g) {
			for (int mutated = 0; mutated < (gens[g].mut ? 2 : 1);
			     ++mutated) {
				hz_books_reset();
				d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
				wz_mut(mutated ? gens[g].mut : 0);
				if (!wz_bind())
					CHECK(0,
					      "ways generations: the binding made (%s)",
					      gens[g].what);
				struct D3d8Z4HStats a, b;

				d3d8_zone4_hoist_stats(&a);
				int hit = 0;
				unsigned int stale_why = 0;

				for (unsigned int r = 0;
				     d3d8_zone4_hoist_why(r); ++r)
					if (!strcmp(d3d8_zone4_hoist_why(r),
						    "record given up"))
						stale_why = r;
				switch (gens[g].kind) {
				case 0:
					call(g_hz_tex[0], T_LockRect, 4, 0, lr,
					     0, 0);
					call(g_hz_tex[0], T_UnlockRect, 1, 0);
					/*
					 * (another draw of the texture, the
					 * interface's say, uploads it: nothing
					 * dirty is left for the zone's draw to
					 * meet, only the generation says it was
					 * written; the mutation leaves that
					 * out)
					 */
					d3d8_host_draw(4, 0, 2);
					hit = hz_draw();
					break;
				case 1:
					call(g_hz_tex[0], T_SetLOD, 1,
					     2u + (uint32_t)mutated);
					hit = hz_draw();
					break;
				case 2:
					call(g_dev, D_SetRenderTarget, 2, g_bb,
					     g_bbz);
					call(g_dev, D_SetRenderTarget, 2,
					     g_world_s, g_world_z);
					hit = hz_draw();
					CHECK(hit == 1, "ways generations: %s",
					      gens[g].what);
					continue;
				case 3:
					call(g_dev, D_SetRenderTarget, 2,
					     g_hz_rt_s, g_world_z);
					hit = hz_draw();
					break;
				case 4:
					wz_sset_rs(19, 3 + (uint32_t)mutated);
					hit = hz_draw();
					break;
				case 5: {
					call(g_dev, 61, 2, 0u, 0u);
					call(g_hz_tex[0], U_Release, 0);
					call(g_dev, D_CreateTexture, 7, 64, 64,
					     4, 0, 21, 1, g_out);
					g_hz_tex[0] = rd32(g_out);
					d3d8_host_texture(0, g_hz_tex[0]);
					hit = hz_draw();
					break;
				}
				case 6: {
					/*
					 * (zone4_drop: the slot given back; a
					 * record made now takes it)
					 */
					struct HzRec *r0 = &g_hz_rec[0];
					const uint32_t slot = r0->zslot;

					CHECK(slot != 0,
					      "ways generations: the record has a slot");
					zp_unref(d3d8_zone4_handles(), slot);
					r0->zslot = 0;
					static struct HzRec other;

					other.zslot = 0;
					const uint32_t s2 =
						zp_ref(d3d8_zone4_handles(),
						       &other.zslot, &other);
					CHECK(s2 == slot,
					      "ways generations: the freed slot is the next given out (the case that is ABA without a generation)");
					hit = hz_draw();
					zp_unref(d3d8_zone4_handles(), s2);
					other.zslot = 0;
					break;
				}
				}
				d3d8_zone4_hoist_stats(&b);
				if (gens[g].mut && mutated)
					CHECK(hit == 1,
					      "ways generations: the mutation \"%s\" lets the hit through (found)",
					      gens[g].what);
				else {
					CHECK(hit == 0,
					      "ways generations: %s: a refusal",
					      gens[g].what);
					const uint64_t stale =
						b.refused[stale_why] -
						a.refused[stale_why];

					if (gens[g].kind == 6)
						CHECK(stale == 1,
						      "ways generations: the refusal is \"record given up\"");
				}
				wz_mut(0);
				d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
				call(g_dev, D_SetRenderTarget, 2, g_world_s,
				     g_world_z);
			}
		}
	}

	/*
	 * --- the read set's dry check: the cached id against a fresh one ---
	 */
	{
		hz_books_reset();
		d3d8_zone4_hoist_hook(&g_hz_fns, 1, 0);
		struct D3d8Z4HStats a, b;

		d3d8_zone4_hoist_stats(&a);
		for (int i = 0; i < 4; ++i) {
			wz_bind();
			wz_sset_rs(19, 2 + (uint32_t)(i & 1));
			hz_draw();
			hz_draw();
		}
		d3d8_zone4_hoist_stats(&b);
		CHECK(b.dry_compared - a.dry_compared >= 4 &&
			      b.dry_different == a.dry_different,
		      "ways: the dry check over bindings, stores and hits: %llu compared, %llu different (%s)",
		      (unsigned long long)(b.dry_compared - a.dry_compared),
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		/*
		 * the cached id gone stale (a store of a read field that does
		 * not move g_zgen): the draw is let through by the stale id,
		 * and the dry check's fresh hash differs from it (C8: the check
		 * sees what the skip logic skips)
		 */
		hz_books_reset();
		wz_mut(65536u);
		d3d8_zone4_hoist_stats(&a);
		for (int i = 0; i < 6; ++i) {
			wz_bind();
			wz_sset_rs(19, 3 + (uint32_t)(i & 1));
			hz_draw();
		}
		wz_mut(0);
		d3d8_zone4_hoist_stats(&b);
		CHECK(b.dry_rset_stale > a.dry_rset_stale,
		      "ways: the dry check finds the read set's cached id stale under the mutation (%llu stale of %llu different)",
		      (unsigned long long)(b.dry_rset_stale - a.dry_rset_stale),
		      (unsigned long long)(b.dry_different - a.dry_different));
		d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
	}

	/* --- the ids' wrap: every way void --- */
	{
		hz_books_reset();
		CHECK(wz_bind(), "ways: a binding before the wrap");
		uint32_t id_before, z;
		uint64_t h;

		d3d8_zone4_test_rset(&z, &id_before, &h);
		struct D3d8ZpStats s0, s1;

		d3d8_zone4_zp_stats(&s0);
		/*
		 * (a new value for the read set 66,000 times: 65,535 ids made,
		 * the numbers start again)
		 */
		for (uint32_t i = 0; i < 66000u; ++i) {
			d3d8_host_rs(24, 1000u + i);
			uint32_t id;

			d3d8_zone4_test_rset(&z, &id, &h);
		}
		d3d8_host_rs(
			24,
			0); /* (back to the value the binding was made under) */
		d3d8_zone4_zp_stats(&s1);
		CHECK(s1.ids - s0.ids >= 65535u,
		      "ways: the ids' counter wrapped (%llu made)",
		      (unsigned long long)(s1.ids - s0.ids));
		int h1 = hz_draw();

		CHECK(h1 == 0,
		      "ways: after the wrap the way bound before is void, whatever the number the read set has now (a miss: %d)",
		      h1);
		CHECK(hz_draw() == 1,
		      "ways: and its binding made again is a hit");
	}

	/*
	 * --- the ids' wrap inside an instance: the body finds its
	 * model once an instance, and the refresh that wraps the ids comes at
	 * one of the submeshes' draws after it; a new value given the number a
	 * way of that model was bound under must not take the way ---
	 */
	{
		int bad = wz_wrap_mid();

		CHECK(bad == 0,
		      "ways: the ids' wrap inside an instance: a new value with an old number is a miss, not a hit of the way bound under another value (%d wrong)",
		      bad);
		/*
		 * (the mutation: the hook does not look at the epoch; the way
		 * is taken, the test finds it)
		 */
		wz_mut(524288);
		bad = wz_wrap_mid();
		wz_mut(0);
		CHECK(bad > 0,
		      "ways: the mutation \"the epoch not looked at by the hook\" found by the wrap inside an instance (%d wrong)",
		      bad);
		hz_books_reset();
	}

	/*
	 * --- the ids' table keeps the values in use: a value
	 * found at every refresh keeps its number while new values come and go
	 * (a table that gave up its slots in turn gave the zone's own value a
	 * new number every 16 new values: every way of it a miss) ---
	 */
	{
		uint32_t z, a0, a, n;
		uint64_t h;

		wz_frame();
		wz_state();
		d3d8_host_rs(24, 0);
		d3d8_zone4_test_rset(&z, &a0, &h);
		int moved = 0;

		for (uint32_t i = 0; i < 64; ++i) {
			d3d8_host_rs(
				24,
				0x9000u +
					/* (a new value: a character's, say) */
					i);
			d3d8_zone4_test_rset(&z, &n, &h);
			d3d8_host_rs(24, 0); /* (the zone's own again) */
			d3d8_zone4_test_rset(&z, &a, &h);
			moved += a != a0;
		}
		CHECK(moved == 0,
		      "ways: the ids' table keeps a value in use: the zone's value kept its number through 64 new ones (%d refreshes gave it another)",
		      moved);
	}

	/*
	 * --- the ways' walk: random stores into every field, every draw's
	 * tag against the packet key the whole path made under it ---
	 */
	{
		const uint32_t nb = d3d8_state_bytes();
		uint8_t *pre = (uint8_t *)malloc(nb);

		d3d8_state_save(pre);
		for (int dry = 1; dry >= 0; --dry) {
			struct WzWalk w;
			struct D3d8Z4HStats a, b;

			d3d8_zone4_hoist_stats(&a);
			wz_walk(dry, 3000, dry ? 0x9E3779B9u : 0x7F4A7C15u, &w);
			d3d8_zone4_hoist_stats(&b);
			printf("ways: the walk (%s): %u draws, %u by the whole path (%u tags), %u hits; the dry check %llu compared, %llu different; tags naming two packets %u, hits of another packet %u, hits of a tag never drawn %u, the cached id stale %u\n",
			       dry ? "the dry check at every hit" : "hits",
			       w.draws, w.whole, w.tags, w.hits,
			       (unsigned long long)(b.dry_compared -
						    a.dry_compared),
			       (unsigned long long)(b.dry_different -
						    a.dry_different),
			       w.conflicts, w.hit_wrong, w.hit_unknown,
			       w.stale);
			CHECK(w.conflicts == 0,
			      "ways, the walk: no tag names two packet keys (%u: %s)",
			      w.conflicts, w.first);
			CHECK(w.stale == 0,
			      "ways, the walk: the read set's cached id is never stale (%u: %s)",
			      w.stale, w.first);
			CHECK(w.hit_wrong == 0 && w.hit_unknown == 0,
			      "ways, the walk: every hit ran the record the whole path made under its tag (%u another, %u never drawn: %s)",
			      w.hit_wrong, w.hit_unknown, w.first);
			CHECK(b.dry_different == a.dry_different,
			      "ways, the walk: the dry check 0 different (%llu: %s)",
			      (unsigned long long)(b.dry_different -
						   a.dry_different),
			      b.dry_first);
			if (dry)
				CHECK(b.dry_compared - a.dry_compared >= 200,
				      "ways, the walk: the dry check compared enough (%llu)",
				      (unsigned long long)(b.dry_compared -
							   a.dry_compared));
			else
				CHECK(w.hits >= 200,
				      "ways, the walk: hits enough to mean something (%u)",
				      w.hits);
		}
		wz_walk_restore();
		d3d8_state_load(pre);
		free(pre);
		d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
		hz_books_reset();
	}

	hz_teardown();
	{
		struct D3d8ZpStats s;

		d3d8_zone4_zp_stats(&s);
		printf("ways: %llu read-set ids made, %llu refreshes, %llu ways bound, %llu rebound, %llu live ways given up; %u models, %u KB, handles %u (peak %u)\n",
		       (unsigned long long)s.ids,
		       (unsigned long long)s.refreshes,
		       (unsigned long long)s.bound,
		       (unsigned long long)s.rebound,
		       (unsigned long long)s.evicted, s.models,
		       s.model_bytes >> 10, s.handles, s.handles_peak);
	}
}

static int env_int(const char *k, int dflt)
{
	const char *e = getenv(k);

	return e && *e ? atoi(e) : dflt;
}

static struct D3d8UiCounts counts(void)
{
	struct D3d8UiCounts c;

	d3d8_ui_counts(&c);
	return c;
}

/*
 * --- the hoist under the menus' modes (FFXI_UI_DIRECT 1 or 2, and
 * FFXI_UI_DEPTH 0: the Wii's defaults, ui_direct() and ui_depth_off() on for
 * every draw)
 * The whole path calls ui_draw for every draw then. For a zone draw (3D
 * triangles: never the composite, the menus' first quad or the back buffer's
 * stretch) its one effect is the stretch forgotten, when the draw goes into the
 * back buffer or into the stretch's texture; the hoist does the same, and
 * leaves to the whole path every draw ui_draw could do more for: into the
 * menus' target or its alias, with the menus' texture at a stage, into the back
 * buffer after the menus with a DESTALPHA blend, a frame a guard holds. FFXI's
 * frame with zone draws (the world's two, and one where each case puts it),
 * each frame from the same device state with no guard holding (hz_settle).
 * Checked: hits drawn (none before: the gate refused every draw in these
 * modes); each case's frame hoisted gives the menus' first quad, the composite
 * and the guards what the whole path's gives (the stretch's cases trip the
 * first quad's guard, as the whole path); the dry check, which compares the
 * stretch, the guards' counters and the hold too, 0 different over every case;
 * the cases left to the whole path refused as "menus"; the mutation "the menus'
 * step left out" found.
 */
enum {
	HZ_NONE, /* the world's zone draws only */
	/*
	 * one into the back buffer between the stretch and the menus' push: the
	 * stretch forgotten
	 */
	/*
	 * One into the world's target (the stretch's texture) there: likewise.
	 */
	HZ_BB,
	HZ_WORLD,
	HZ_OTHER, /* one into another target there: the stretch kept */
	/*
	 * that other target stretched instead, then one into it: the stretch
	 * forgotten
	 */
	/*
	 * One into another target, then one into the back buffer reading it at
	 * stage 1.
	 */
	HZ_RTSTRETCH,
	HZ_RTREAD,
	HZ_AFTER, /* one into the back buffer after the menus */
	/*
	 * one into the menus' target (its alias), no depth test, no colour
	 * written: no guard; left to the whole path
	 */
	/*
	 * The world's with the menus' texture read at stage 1: the sample
	 * guard; left to the whole path.
	 */
	/*
	 * One into the back buffer after the menus, blended DESTALPHA: its
	 * guard; left to the whole path.
	 */
	HZ_MENUS,
	HZ_SAMPLE,
	HZ_DESTALPHA,
	HZ_CASES
};
static const char *const HZ_CASE[HZ_CASES] = {
	"the world's alone",
	"into the back buffer",
	"into the stretch's target",
	"into another target",
	"into the stretched other target",
	"into another target and the back buffer reading it",
	"into the back buffer after the menus",
	"into the menus' target",
	"the menus' texture read",
	"DESTALPHA after the menus"
};
static uint8_t *g_hz_base; /* the device's state at each frame's start */
static uint32_t g_hz_rt, g_hz_rt_s;

static void hz_zone_state(void)
{
	d3d8_host_vs(0x152), d3d8_host_ps(0),
		d3d8_host_stream(0, g_hz_vb[0], 36),
		d3d8_host_texture(0, g_hz_tex[0]);
	d3d8_host_tss(0, 1, 4), d3d8_host_tss(0, 2, 2), d3d8_host_tss(0, 3, 0),
		d3d8_host_tss(0, 4, 2), d3d8_host_tss(0, 5, 2);
	d3d8_host_tss(1, 1, 1);
	d3d8_host_rs(7, 1), d3d8_host_rs(14, 1), d3d8_host_rs(23, 4),
		d3d8_host_rs(27, 0), d3d8_host_rs(15, 0);
}

/*
 * frame_x's stretch state: the texture at stage 0, MODULATE2X with the colour,
 * Z off, alpha test ALWAYS
 */
static void hz_stretch_state(uint32_t tex)
{
	call(g_dev, D_SetTexture, 2, 0, tex);
	tss(0, 1, 5), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 5), tss(0, 5, 2),
		tss(0, 6, 0), tss(1, 1, 1);
	rs(7, 0);
	rs(15, 1);
	rs(25, 8);
	rs(24, 0x60);
	rs(27, 0);
}

static void hz_ui_frame(int where)
{
	g_nrec = 0;
	g_vused = 0;
	g_nsub = 0;
	g_nrun = 0;
	g_vb = galloc(4 * sizeof(struct UiVert));
	d3d8_state_load(g_hz_base);
	/*
	 * the world: cleared, its two zone draws (the first a scene's start,
	 * the second steady)
	 */
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	call(g_dev, D_Clear, 6, 0, 0, 3, 0xFF203040u, fbits(1.0f), 0);
	g_hz_k =
		/*
		 * (the world's submeshes; each of the case's draws is a submesh
		 * of its own: its own slot)
		 */
		0;
	hz_zone_state();
	if (where == HZ_SAMPLE)
		d3d8_host_texture(1, g_menus), d3d8_host_tss(1, 1, 4),
			d3d8_host_tss(1, 2, 2), d3d8_host_tss(1, 3, 1);
	hz_draw();
	hz_draw();
	d3d8_host_texture(1, 0);
	d3d8_host_tss(1, 1, 1);
	/* the back buffer: the world (or the other target) stretched */
	const uint32_t st = where == HZ_RTSTRETCH ? g_hz_rt : g_world;

	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	hz_stretch_state(st);
	quad(-0.5f, -0.5f, 639.5f, 479.5f, 0.0f, 0x80808080u);
	if (where == HZ_BB) {
		g_hz_k = 1;
		hz_zone_state();
		hz_draw();
	}
	if (where == HZ_WORLD || where == HZ_OTHER || where == HZ_RTSTRETCH ||
	    where == HZ_RTREAD) {
		call(g_dev, D_SetRenderTarget, 2,
		     where == HZ_WORLD ? g_world_s : g_hz_rt_s, g_world_z);
		g_hz_k = 2;
		hz_zone_state();
		hz_draw();
		call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	}
	if (where == HZ_RTREAD) {
		g_hz_k = 3, hz_zone_state(), d3d8_host_texture(1, g_hz_rt),
		d3d8_host_tss(1, 1, 4), d3d8_host_tss(1, 2, 2),
		d3d8_host_tss(1, 3, 1);
		hz_draw();
		d3d8_host_texture(1, 0);
		d3d8_host_tss(1, 1, 1);
	}
	/*
	 * the menus: pushed; their first quad, the stretch's picture at alpha
	 * 0; one of theirs
	 */
	call(g_dev, D_SetRenderTarget, 2, g_menus_s, g_menus_z);
	hz_stretch_state(st);
	quad(-0.5f, -0.5f, 511.5f, 383.5f, 0.0f, 0x00808080u);
	call(g_dev, D_SetTexture, 2, 0, 0);
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	rs(7, 1), rs(14, 1), rs(23, 4), rs(25, 5), rs(24, 0), rs(27, 1),
		rs(19, 5), rs(20, 6);
	quad(100, 100, 200, 150, 0.0f, 0xC0808080u);
	if (where == HZ_MENUS) {
		g_hz_k = 4, hz_zone_state(), d3d8_host_rs(7, 0),
		d3d8_host_rs(168, 0);
		hz_draw();
		d3d8_host_rs(168, 0xF);
	}
	/* popped; a zone draw after them; the composite */
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	if (where == HZ_AFTER || where == HZ_DESTALPHA) {
		g_hz_k = 5;
		hz_zone_state();
		if (where == HZ_DESTALPHA)
			d3d8_host_rs(27, 1), d3d8_host_rs(19, 7),
				d3d8_host_rs(20, 6);
		hz_draw();
	}
	call(g_dev, D_SetTexture, 2, 0, g_menus);
	tss(0, 1, 2);
	tss(0, 2, 2);
	tss(0, 4, 2);
	tss(0, 5, 2);
	rs(27, 0), rs(19, 5), rs(20, 6), rs(7, 0), rs(15, 1), rs(25, 5),
		rs(24, 0);
	quad(0, 0, 640, 480, 1.0f, 0x80808080u);
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
}

/*
 * frames of the world's draws alone until no guard holds (a trip holds 120
 * frames)
 */
static void hz_settle(void)
{
	for (int f = 0; f < 121; ++f)
		hz_ui_frame(HZ_NONE);
}

struct HzFrame {
	struct D3d8UiCounts c; /* the frame's counts (after less before) */
	int draws, hits; /* the back end's packets and the hoist's hits */
	int menus_bound, menus_sampled;
	uint64_t menus_refused;
};

static unsigned int hz_menus_why(void)
{
	for (unsigned int r = 0; d3d8_zone4_hoist_why(r); ++r)
		if (!strcmp(d3d8_zone4_hoist_why(r), "menus"))
			return r;
	return 15; /* (none such: a count that stays 0) */
}

static struct HzFrame hz_case(int where, int hoist)
{
	struct HzFrame f;

	memset(&f, 0, sizeof(f));
	hz_settle();
	d3d8_zone4_hoist_set(hoist);
	struct D3d8UiCounts a = counts();
	struct D3d8Z4HStats sa, sb;

	d3d8_zone4_hoist_stats(&sa);
	const int n0 = g_last_draws, h0 = g_hz_hits;

	hz_ui_frame(where);
	struct D3d8UiCounts b = counts();

	d3d8_zone4_hoist_stats(&sb);
	struct Seen s = seen();

	f.c.frames = b.frames - a.frames,
	f.c.direct_frames = b.direct_frames - a.direct_frames;
	f.c.guarded_frames = b.guarded_frames - a.guarded_frames,
	f.c.quads_skipped = b.quads_skipped - a.quads_skipped;
	f.c.quads_drawn = b.quads_drawn - a.quads_drawn,
	f.c.composites_skipped = b.composites_skipped - a.composites_skipped;
	for (int k = 0; k < D3D8_UI_GUARDS; ++k)
		f.c.guards[k] = b.guards[k] - a.guards[k];
	f.c.direct = b.direct;
	f.c.depth_off = b.depth_off;
	f.draws = g_last_draws - n0;
	f.hits = g_hz_hits - h0;
	f.menus_bound = s.menus_bound;
	f.menus_sampled = s.menus_sampled;
	f.menus_refused =
		sb.refused[hz_menus_why()] - sa.refused[hz_menus_why()];
	d3d8_zone4_hoist_set(1);
	return f;
}

static void hoist_ui_checks(int direct, int depth)
{
	const uint32_t nb = d3d8_state_bytes();
	uint8_t *pre = (uint8_t *)malloc(nb);

	d3d8_state_save(pre);
	hz_setup();
	hz_books_reset();
	g_hz_refuse = 0;
	if (!g_hz_rt) {
		call(g_dev, D_CreateTexture, 7, 512, 512, 1,
		     1 /* RENDERTARGET */, 21, 0, g_out);
		g_hz_rt = rd32(g_out);
		call(g_hz_rt, T_GetSurfaceLevel, 2, 0, g_out);
		g_hz_rt_s = rd32(g_out);
	}
	if (!g_hz_base)
		g_hz_base = (uint8_t *)malloc(nb);
	d3d8_state_save(g_hz_base);
	struct D3d8UiCounts c = counts();

	CHECK(c.direct == direct && c.depth_off == !depth,
	      "hoist, menus' modes: FFXI_UI_DIRECT %d (%d), the menus' depth off %d (%d)",
	      direct, c.direct, !depth, c.depth_off);
	d3d8_zone4_hoist_set(1);

	/*
	 * --- hits: the world's draws, bound by a frame, drawn by the next ---
	 */
	{
		hz_settle();
		struct D3d8Z4HStats a, b;

		d3d8_zone4_hoist_stats(&a);
		const int h0 = g_hz_hits, t0 = g_hz_tries;

		hz_ui_frame(HZ_NONE);
		d3d8_zone4_hoist_stats(&b);
		for (unsigned int r = 0; d3d8_zone4_hoist_why(r); ++r)
			if (b.refused[r] != a.refused[r])
				printf("  hoist, menus' modes: refused for %s: %llu\n",
				       d3d8_zone4_hoist_why(r),
				       (unsigned long long)(b.refused[r] -
							    a.refused[r]));
		CHECK(g_hz_hits - h0 >= 1,
		      "hoist, menus' modes (FFXI_UI_DIRECT=%d, depth off %d): the world's draws hoisted (%d hits of %d tries)",
		      c.direct, c.depth_off, g_hz_hits - h0, g_hz_tries - t0);
	}

	/*
	 * --- each case: bound by a frame of its own, then drawn hoisted and
	 * drawn by the whole path, compared ---
	 */
	{
		static const struct {
			int quad_guard, refused, hit;
		} want[HZ_CASES] = {
			[HZ_NONE] = { 0, 0, 0 },
			[HZ_BB] = { 1, 0, 1 },
			[HZ_WORLD] = { 1, 0, 0 },
			[HZ_OTHER] = { 0, 0, 1 },
			[HZ_RTSTRETCH] = { 1, 0, 1 },
			[HZ_RTREAD] = { 1, 0, 2 },
			[HZ_AFTER] = { 0, 0, 1 },
			[HZ_MENUS] = { 0, 1, 0 },
			[HZ_SAMPLE] = { 0, 2, 0 },
			[HZ_DESTALPHA] = { 0, 1, 0 },
		};
		struct HzFrame none = { 0 };

		for (int w = 0; w < HZ_CASES; ++w) {
			hz_case(w, 1); /* (its draws bound) */
			struct HzFrame whole = hz_case(w, 0),
				       hoisted = hz_case(w, 1);
			if (w == HZ_NONE)
				none = hoisted;
			int same =
				whole.c.frames == hoisted.c.frames &&
				whole.c.direct_frames ==
					hoisted.c.direct_frames &&
				whole.c.guarded_frames ==
					hoisted.c.guarded_frames &&
				whole.c.quads_skipped ==
					hoisted.c.quads_skipped &&
				whole.c.quads_drawn == hoisted.c.quads_drawn &&
				whole.c.composites_skipped ==
					hoisted.c.composites_skipped &&
				whole.menus_bound == hoisted.menus_bound &&
				whole.menus_sampled == hoisted.menus_sampled &&
				whole.draws == hoisted.draws + hoisted.hits &&
				whole.hits == 0;
			for (int k = 0; k < D3D8_UI_GUARDS; ++k)
				same &= whole.c.guards[k] ==
					hoisted.c.guards[k];
			CHECK(same,
			      "hoist, menus' modes, %s: hoisted as the whole path (guards: quad %u/%u, sample %u/%u, destalpha %u/%u, alpha 0 %u/%u, depth %u/%u; first quads skipped %u/%u, drawn %u/%u; composites skipped %u/%u; packets %d/%d with %d hits)",
			      HZ_CASE[w], hoisted.c.guards[D3D8_UI_GUARD_QUAD],
			      whole.c.guards[D3D8_UI_GUARD_QUAD],
			      hoisted.c.guards[D3D8_UI_GUARD_SAMPLE],
			      whole.c.guards[D3D8_UI_GUARD_SAMPLE],
			      hoisted.c.guards[D3D8_UI_GUARD_DESTALPHA],
			      whole.c.guards[D3D8_UI_GUARD_DESTALPHA],
			      hoisted.c.guards[D3D8_UI_GUARD_ALPHA0],
			      whole.c.guards[D3D8_UI_GUARD_ALPHA0],
			      hoisted.c.guards[D3D8_UI_GUARD_DEPTH],
			      whole.c.guards[D3D8_UI_GUARD_DEPTH],
			      hoisted.c.quads_skipped, whole.c.quads_skipped,
			      hoisted.c.quads_drawn, whole.c.quads_drawn,
			      hoisted.c.composites_skipped,
			      whole.c.composites_skipped, hoisted.draws,
			      whole.draws, hoisted.hits);
			CHECK((int)whole.c.guards[D3D8_UI_GUARD_QUAD] ==
				      want[w].quad_guard,
			      "hoist, menus' modes, %s: the first quad's guard %s (%u)",
			      HZ_CASE[w],
			      want[w].quad_guard ?
				      "tripped: the stretch forgotten" :
				      "not tripped: the stretch kept",
			      whole.c.guards[D3D8_UI_GUARD_QUAD]);
			CHECK(hoisted.menus_refused ==
				      (uint64_t)want[w].refused,
			      "hoist, menus' modes, %s: %d left to the whole path as \"menus\" (%llu)",
			      HZ_CASE[w], want[w].refused,
			      (unsigned long long)hoisted.menus_refused);
			if (w == HZ_SAMPLE)
				CHECK(whole.c.guards[D3D8_UI_GUARD_SAMPLE] >=
						      1 &&
					      hoisted.hits == 0,
				      "hoist, menus' modes, %s: the sample guard (%u), no hit (%d)",
				      HZ_CASE[w],
				      whole.c.guards[D3D8_UI_GUARD_SAMPLE],
				      hoisted.hits);
			if (w == HZ_DESTALPHA)
				CHECK(whole.c.guards[D3D8_UI_GUARD_DESTALPHA] ==
					      1,
				      "hoist, menus' modes, %s: its guard (%u)",
				      HZ_CASE[w],
				      whole.c.guards[D3D8_UI_GUARD_DESTALPHA]);
			if (w != HZ_NONE && w != HZ_SAMPLE)
				CHECK(hoisted.hits == none.hits + want[w].hit,
				      "hoist, menus' modes, %s: %d hits (the world's %d%s)",
				      HZ_CASE[w], hoisted.hits, none.hits,
				      want[w].hit ? " and the case's" : "");
		}
		CHECK(none.hits >= 1,
		      "hoist, menus' modes: the world's draws hit (%d)",
		      none.hits);
	}

	/*
	 * --- the dry check over every case: the stretch, the guards' counters
	 * and the hold compared with the whole path's ---
	 */
	{
		d3d8_zone4_hoist_hook(&g_hz_fns, 1, 0);
		struct D3d8Z4HStats a, b;

		d3d8_zone4_hoist_stats(&a);
		for (int w = 0; w < HZ_CASES; ++w)
			hz_case(w, 1);
		d3d8_zone4_hoist_stats(&b);
		CHECK(b.dry_compared - a.dry_compared >= 2 * HZ_CASES &&
			      b.dry_different == a.dry_different,
		      "hoist, menus' modes: dry check over every case: %llu compared, %llu different (%s)",
		      (unsigned long long)(b.dry_compared - a.dry_compared),
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		printf("hoist, menus' modes: dry check over every case: %llu compared, %llu different\n",
		       (unsigned long long)(b.dry_compared - a.dry_compared),
		       (unsigned long long)(b.dry_different - a.dry_different));
		/*
		 * the mutation: the menus' step left out (the stretch kept
		 * where the whole path forgets it)
		 */
		d3d8_zone4_test_mutation(128);
		d3d8_zone4_hoist_stats(&a);
		hz_case(HZ_BB, 1);
		hz_case(HZ_RTSTRETCH, 1);
		d3d8_zone4_hoist_stats(&b);
		d3d8_zone4_test_mutation(0);
		CHECK(b.dry_different - a.dry_different >= 2,
		      "hoist, menus' modes: the mutation \"the menus' step left out\" found (%llu different: %s)",
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		printf("hoist, menus' modes: the mutation \"the menus' step left out\": %llu different of %llu compared (the first: %s)\n",
		       (unsigned long long)(b.dry_different - a.dry_different),
		       (unsigned long long)(b.dry_compared - a.dry_compared),
		       b.dry_first);
		/*
		 * the mutation: the menus' refusal left out (each case it
		 * refuses drawn hoisted: the whole path's guard or count is
		 * what the hoist did not do); twice each, the first binding the
		 * draw
		 */
		d3d8_zone4_test_mutation(256);
		d3d8_zone4_hoist_stats(&a);
		for (int k = 0; k < 2; ++k)
			hz_case(HZ_MENUS, 1), hz_case(HZ_SAMPLE, 1),
				hz_case(HZ_DESTALPHA, 1);
		d3d8_zone4_hoist_stats(&b);
		d3d8_zone4_test_mutation(0);
		CHECK(b.dry_different - a.dry_different >= 3,
		      "hoist, menus' modes: the mutation \"the menus' refusal left out\" found (%llu different: %s)",
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		printf("hoist, menus' modes: the mutation \"the menus' refusal left out\": %llu different of %llu compared\n",
		       (unsigned long long)(b.dry_different - a.dry_different),
		       (unsigned long long)(b.dry_compared - a.dry_compared));
		d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
	}

	/*
	 * --- the occlusion probes' wrap installed (host64.c's
	 * d3d8_probe_wrapped at boot on the Wii): each draw then marks the
	 * render-target textures its stages read as read and its target's as
	 * not, what a probe's draws ask of their scratch target
	 * (d3d8_probe_test). The hoist's hit marks them as the whole path's
	 * draw: hits drawn (none before: the gate refused every draw with the
	 * wrap installed), the dry check (the marks of the draw's target and
	 * stages compared) 0 different over every case, the mutation "the
	 * probes' marks left out" found (a target drawn into after the stretch
	 * read it, a target read after a draw into it) ---
	 */
	d3d8_probe_wrapped();
	{
		hz_case(HZ_NONE, 1);
		const struct HzFrame f = hz_case(HZ_NONE, 1),
				     g = hz_case(HZ_RTREAD, 1);
		CHECK(f.hits >= 1 && g.hits == f.hits + 2,
		      "hoist, the probes' wrap installed: hits drawn (the world's %d; with a target drawn into and read, %d)",
		      f.hits, g.hits);
		d3d8_zone4_hoist_hook(&g_hz_fns, 1, 0);
		struct D3d8Z4HStats a, b;

		d3d8_zone4_hoist_stats(&a);
		for (int w = 0; w < HZ_CASES; ++w)
			hz_case(w, 1);
		d3d8_zone4_hoist_stats(&b);
		CHECK(b.dry_compared - a.dry_compared >= 2 * HZ_CASES &&
			      b.dry_different == a.dry_different,
		      "hoist, the probes' wrap installed: dry check over every case: %llu compared, %llu different (%s)",
		      (unsigned long long)(b.dry_compared - a.dry_compared),
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		printf("hoist, the probes' wrap installed: dry check over every case: %llu compared, %llu different\n",
		       (unsigned long long)(b.dry_compared - a.dry_compared),
		       (unsigned long long)(b.dry_different - a.dry_different));
		d3d8_zone4_test_mutation(512);
		d3d8_zone4_hoist_stats(&a);
		hz_case(HZ_RTSTRETCH, 1);
		hz_case(HZ_RTREAD, 1);
		d3d8_zone4_hoist_stats(&b);
		d3d8_zone4_test_mutation(0);
		CHECK(b.dry_different - a.dry_different >= 2,
		      "hoist, the probes' wrap installed: the mutation \"the probes' marks left out\" found (%llu different: %s)",
		      (unsigned long long)(b.dry_different - a.dry_different),
		      b.dry_first);
		printf("hoist, the probes' wrap installed: the mutation \"the probes' marks left out\": %llu different of %llu compared\n",
		       (unsigned long long)(b.dry_different - a.dry_different),
		       (unsigned long long)(b.dry_compared - a.dry_compared));
		d3d8_zone4_hoist_hook(&g_hz_fns, 0, 0);
	}

	hz_settle();
	hz_teardown();
	d3d8_state_load(pre);
	free(pre);
	printf("hoist, menus' modes: %d tries, %d hits\n", g_hz_tries,
	       g_hz_hits);
}

/*
 * The character shadow's target (FFXI_GX_SHADOWSIZE): made from f_10033710 (the
 * call up the stack returning to 0x10033741) it is drawn at 128x128, the game's
 * 512x512 kept for its viewport and clears, which are scaled by a quarter; made
 * from anywhere else, or with the size 0, the game's size. Then FFXI's order
 * (f_1002dc10): a world chunk, Begin (the shadow pushed with the world's depth,
 * its colour cleared, the silhouette in the game's 512 pixels), End (the world
 * again), the receiver sampling the shadow (no present: the menus' frame counts
 * below are the next frames').
 */
static void shadow_checks(void)
{
	const uint64_t site = (uint64_t)0x10033741u << 32 | 0x1000a73au,
		       other = (uint64_t)0x10011572u << 32 | 0x1000a73au;
	uint32_t shadow, shadow_s, plain;
	struct GfxTex *shadow_gpu, *plain_gpu;

	d3d8_set_shadow_size(128);
	d3d8_test_next_site(site);
	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
	shadow = rd32(g_out);
	shadow_gpu = g_made[g_texes - 1];
	CHECK(shadow_gpu->use == GFX_USE_RT && shadow_gpu->w == 128 &&
		      shadow_gpu->h == 128,
	      "the shadow's target made at 128x128: %ux%u", shadow_gpu->w,
	      shadow_gpu->h);
	d3d8_test_next_site(other);
	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
	plain = rd32(g_out);
	plain_gpu = g_made[g_texes - 1];
	CHECK(plain_gpu->w == 512 && plain_gpu->h == 512,
	      "a target made elsewhere at the game's size: %ux%u", plain_gpu->w,
	      plain_gpu->h);
	d3d8_set_shadow_size(0);
	d3d8_test_next_site(site);
	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
	CHECK(g_made[g_texes - 1]->w == 512,
	      "with FFXI_GX_SHADOWSIZE 0 the game's size: %u",
	      g_made[g_texes - 1]->w);
	call(rd32(g_out), 2 /* Release */, 0);
	d3d8_set_shadow_size(512);
	d3d8_test_next_site(site);
	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
	CHECK(g_made[g_texes - 1]->w == 512,
	      "with FFXI_GX_SHADOWSIZE 512 the game's size: %u",
	      g_made[g_texes - 1]->w);
	call(rd32(g_out), 2, 0);
	d3d8_set_shadow_size(0);
	CHECK(d3d8_shadow_size() == 0, "the size set: %u", d3d8_shadow_size());

	call(shadow, T_GetSurfaceLevel, 2, 0, g_out);
	shadow_s = rd32(g_out);
	g_nrec = 0;
	g_vb = galloc(4 * sizeof(struct UiVert));
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	call(g_dev, D_SetTexture, 2, 0, 0);
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	rs(7, 1);
	rs(14, 1);
	rs(27, 0);
	rs(15, 0);
	quad(0, 0, 300, 512, 0.5f, 0xFFC02020u);
	/*
	 * Begin: pushed with the world's depth, its colour cleared to 0,
	 * TFACTOR as SELECTARG2, Z off
	 */
	call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
	call(g_dev, D_Clear, 6, 0, 0, 1, 0x00000000u, fbits(1.0f), 0);
	rs(60, 0x80FFFFFFu), tss(0, 1, 3), tss(0, 3, 3), tss(0, 4, 3),
		tss(0, 6, 3);
	rs(7, 0);
	rs(14, 0);
	quad(64, 32, 448, 480, 0.0f, 0xFFFFFFFFu);
	/* End: the world, Z on */
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	rs(7, 1);
	rs(14, 1);
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	quad(300, 0, 512, 512, 0.5f, 0xFF20C020u);
	/* the receiver */
	call(g_dev, D_SetTexture, 2, 0, shadow);
	tss(0, 1, 4), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 4), tss(0, 5, 2),
		tss(0, 6, 0);
	rs(7, 0);
	rs(27, 1);
	rs(19, 1);
	rs(20, 4);
	quad(0, 0, 512, 512, 0.0f, 0x80404040u);
	/*
	 * the footprint gate (d3d8_shadow_cull_exact, shadowbox 2): the
	 * receiver's state as f_101865b0 sets it, the texture the target
	 * cleared whole to 0 and drawn into inside its edges: exact when stage
	 * 0 clamps; each state that makes the cull show a pixel says no, one at
	 * a time
	 */
	{
		const char *why = "";

		call(g_dev, D_SetVertexShader, 1, 0x142);
		rs(137, 0);
		rs(28, 0);
		rs(29, 0);
		rs(14, 0);
		tss(0, 13, 3), tss(0, 14, 3), tss(0, 15, 0), tss(0, 18, 0),
			tss(0, 24, 0), tss(0, 11, 0), tss(1, 1, 1);
		rs(168, 7);
		rs(52, 0);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: clamp, edges 0, no alpha written: exact (%s)",
		      why);
		rs(168, 15);
		tss(0, 4, 4);
		tss(0, 5, 2);
		tss(0, 6, 0);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: alpha written but the edge texels' alpha 0 (the target cleared to 0), MODULATE of the texture: exact (%s)",
		      why);
		tss(0, 4, 2);
		tss(0, 5, 0);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: alpha written from the diffuse: not exact (%s)",
		      why);
		tss(0, 4, 4);
		tss(0, 5, 2);
		tss(0, 13, 1);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: ADDRESSU wrap: not exact (%s)", why);
		tss(0, 13, 4);
		tss(0, 15, 0xFF000000u);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: a border that is not 0: not exact (%s)", why);
		tss(0, 15, 0);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: border 0 on U, clamp on V: exact (%s)", why);
		tss(0, 13, 3);
		rs(52, 1);
		rs(55, 3);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: a stencil pass that writes: not exact (%s)",
		      why);
		rs(55, 1);
		rs(53, 1);
		rs(54, 1);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: stencil on, every operation KEEP: exact (%s)",
		      why);
		rs(52, 0);
		rs(14, 1);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: depth writes on: not exact (%s)", why);
		rs(14, 0);
		tss(1, 1, 4);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: stage 1 on: not exact (%s)", why);
		tss(1, 1, 1);
		tss(0, 4, 4);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: exact again with its states put back (%s)",
		      why);
		tss(0, 18, 2);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: one level, a mip filter does not matter (%s)",
		      why);
		/*
		 * stage 0's colour at the refusal, by operation and arguments
		 */
		{
			uint32_t c[4], other = 0, last[3], n = 0, mod2x = 0,
				       seen = 0;
			for (uint32_t i = 0; i < D3D8_SHADOW_COP_SLOTS; ++i)
				(void)d3d8_shadow_cull_cop(
					i, c, i ? NULL : &other, 1);
			/* MODULATE2X of the texture and the diffuse. */
			tss(0, 1, 5), tss(0, 2, 2), tss(0, 3, 0);
			CHECK(d3d8_shadow_cull_exact(&why) == 0 &&
				      strstr(why, "stage 0's colour") != NULL,
			      "the gate: MODULATE2X: not exact (%s)", why);
			CHECK(d3d8_shadow_cull_exact(&why) == 0,
			      "the gate: MODULATE2X again: not exact (%s)",
			      why);
			tss(0, 1, 3), tss(0, 2, 0),
				tss(0, 3, 1); /* SELECTARG2 of CURRENT */
			CHECK(d3d8_shadow_cull_exact(&why) == 0,
			      "the gate: SELECTARG2 of CURRENT: not exact (%s)",
			      why);
			d3d8_shadow_cull_cop_last(last);
			CHECK(last[0] == 3 && last[1] == 0 && last[2] == 1,
			      "the count: the last refusal's colour op %u args %u %u",
			      last[0], last[1], last[2]);
			for (uint32_t i = 0; i < D3D8_SHADOW_COP_SLOTS; ++i)
				if (d3d8_shadow_cull_cop(i, c, NULL, 1)) {
					n++;
					seen += c[3];
					mod2x += c[0] == 5 && c[1] == 2 &&
								 c[2] == 0 ?
							 c[3] :
							 0;
				}
			CHECK(n == 2 && seen == 3 && mod2x == 2,
			      "the count: two tuples, 3 calls, MODULATE2X x2 (%u tuples, %u calls, %u)",
			      n, seen, mod2x);
			CHECK(d3d8_shadow_cull_cop(0, c, NULL, 0) == 0 &&
				      other == 0,
			      "the count: taken, nothing left");
			tss(0, 1, 4);
			tss(0, 2, 2);
			tss(0, 3, 0);
			CHECK(d3d8_shadow_cull_exact(&why) == 1,
			      "the gate: put back, exact (%s)", why);
		}
		call(g_dev, D_SetVertexShader, 1, 0x144);
	}
	call(g_dev, D_SetTexture, 2, 0, 0);
	rs(27, 0);
	int clears = 0, draws = 0, world = 0, sampled = 0;

	for (int i = 0; i < g_nrec; ++i) {
		const struct Rec *r = &g_rec[i];

		if (r->color == shadow_gpu) {
			if (r->clear)
				clears++;
			else
				draws++;
			CHECK(r->vp[0] == 0 && r->vp[1] == 0 &&
				      r->vp[2] == 128 && r->vp[3] == 128,
			      "the shadow's %s given the viewport scaled to 128x128: %u,%u %ux%u",
			      r->clear ? "clear" : "draw", r->vp[0], r->vp[1],
			      r->vp[2], r->vp[3]);
			/*
			 * (its draws one texel in from its edges, as the PS2's
			 * SCISSOR_2 1..126: d3d8_shadow_inset; its clear whole)
			 */
			CHECK(r->clear || (r->scissor[0] == 1 &&
					   r->scissor[1] == 1 &&
					   r->scissor[2] == 126 &&
					   r->scissor[3] == 126),
			      "the shadow's draw scissored one texel in: %d,%d %dx%d",
			      r->scissor[0], r->scissor[1], r->scissor[2],
			      r->scissor[3]);
		} else if (r->color == g_world_gpu && !r->clear) {
			world++;
			sampled += r->tex0 == shadow_gpu;
			CHECK(r->vp[2] == 512 && r->vp[3] == 512,
			      "the world's draws at its own 512: %ux%u",
			      r->vp[2], r->vp[3]);
			CHECK(r->scissor[2] == 0,
			      "the world's draws not scissored: %dx%d",
			      r->scissor[2], r->scissor[3]);
		}
	}
	CHECK(clears == 1 && draws == 1 && world == 3 && sampled == 1,
	      "the pass given: shadow clears %d draws %d, world draws %d (%d sampling the shadow)",
	      clears, draws, world, sampled);
	/*
	 * FFXI_GX_SHADOWINSET=0 (FFXI_GX_STEP shadowinset=0): the whole target,
	 * as before
	 */
	CHECK(d3d8_shadow_inset() == 1, "the inset on by default");
	d3d8_set_shadow_inset(0);
	g_nrec = 0;
	call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
	rs(60, 0x80FFFFFFu), tss(0, 1, 3), tss(0, 3, 3), tss(0, 4, 3),
		tss(0, 6, 3);
	rs(7, 0);
	rs(14, 0);
	quad(64, 32, 448, 480, 0.0f, 0xFFFFFFFFu);
	call(g_dev, D_SetRenderTarget, 2, g_world_s,
	     /* (FFXI_UI_BATCH: the quad may wait in a batch until here) */
	     g_world_z);
	CHECK(g_nrec == 1 && g_rec[0].color == shadow_gpu &&
		      g_rec[0].scissor[2] == 0,
	      "with the inset off the shadow's draw not scissored: %d records, %dx%d",
	      g_nrec, g_rec[0].scissor[2], g_rec[0].scissor[3]);
	d3d8_set_shadow_inset(1);
	rs(7, 1);
	rs(14, 1);
	tss(0, 1, 2);
	tss(0, 2, 0);
	tss(0, 4, 2);
	tss(0, 5, 0);
	/* the footprint gate, continued: the target's edge texels */
	{
		const char *why = "";

		rs(137, 0), rs(28, 0), rs(29, 0), rs(14, 0), rs(27, 1),
			rs(19, 1), rs(20, 4), rs(52, 0), rs(168, 7);
		tss(0, 13, 3), tss(0, 14, 3), tss(0, 15, 0), tss(0, 18, 0),
			tss(0, 24, 0), tss(0, 11, 0), tss(1, 1, 1);
		tss(0, 1, 4), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 4),
			tss(0, 5, 2), tss(0, 6, 0);
		call(g_dev, D_SetTexture, 2, 0, shadow);
		/* (the clear whole to 0 first: the target's edges known) */
		call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
		call(g_dev, D_Clear, 6, 0, 0, 1, 0x00000000u, fbits(1.0f), 0);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		call(g_dev, D_SetVertexShader, 1, 0x142);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: the target cleared whole to 0, nothing since: exact (%s)",
		      why);
		/*
		 * a draw into the target not scissored in from its edges: the
		 * edge texels are not known
		 */
		g_nrec = 0;
		d3d8_set_shadow_inset(0);
		call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
		quad(64, 32, 448, 480, 0.0f, 0xFFFFFFFFu);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		call(g_dev, D_SetTexture, 2, 0, shadow);
		call(g_dev, D_SetVertexShader, 1, 0x142);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: drawn into over the edges: not exact (%s)",
		      why);
		d3d8_set_shadow_inset(1);
		call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
		call(g_dev, D_Clear, 6, 0, 0, 1, 0xFF000000u, fbits(1.0f), 0);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		call(g_dev, D_SetTexture, 2, 0, shadow);
		rs(168, 7);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: cleared again whole to RGB 0 (alpha 255), alpha not written: exact (%s)",
		      why);
		rs(168, 15);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: edge alpha 255 and alpha written: not exact (%s)",
		      why);
		rs(168, 7);
		call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
		call(g_dev, D_Clear, 6, 0, 0, 1, 0x00808080u, fbits(1.0f), 0);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: cleared to a grey: not exact (%s)", why);
		call(g_dev, D_SetRenderTarget, 2, shadow_s, g_world_z);
		call(g_dev, D_Clear, 6, 0, 0, 1, 0x00000000u, fbits(1.0f), 0);
		call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
		CHECK(d3d8_shadow_cull_exact(&why) == 1,
		      "the gate: cleared to 0 again: exact (%s)", why);
		call(g_dev, D_SetTexture, 2, 0, 0);
		CHECK(d3d8_shadow_cull_exact(&why) == 0,
		      "the gate: no texture: not exact (%s)", why);
		rs(168, 15), tss(0, 4, 4), tss(0, 5, 2), tss(0, 18, 0),
			tss(0, 13, 1), tss(0, 14, 1);
		call(g_dev, D_SetVertexShader, 1, 0x144);
	}
	(void)plain;
}

int main(void)
{
	int direct = env_int("FFXI_UI_DIRECT", 1),
	    depth = env_int("FFXI_UI_DEPTH", 0),
	    batched = env_int("FFXI_UI_BATCH", 1);
	if (!gwin_init()) {
		printf("cannot reserve the guest window\n");
		return 1;
	}
	gt_init();
	rt_set_native_handler(thunk_dispatch);
	d3d8_init();
	d3d8_setup();
	g_out = galloc(16);

	uint32_t arg = 220;
	uint32_t d3d =
		guest_call(thunk_for("d3d8.dll", "Direct3DCreate8"), 1, &arg);
	/*
	 * D3DPRESENT_PARAMETERS: 640x480 X8R8G8B8, windowed, auto depth D24S8
	 */
	uint32_t pp = galloc(52);
	uint32_t v[13] = { 640, 480, 22, 1, 0, 1, 0, 1, 1, 75, 0, 0, 0 };

	for (int i = 0; i < 13; ++i)
		wr32(pp + 4u * (uint32_t)i, v[i]);
	uint32_t hr =
		call(d3d, 15 /* CreateDevice */, 6, 0, 1, 0, 0x40, pp, g_out);
	g_dev = rd32(g_out);
	CHECK(hr == 0 && g_dev, "CreateDevice: %08x", hr);
	if (!g_dev)
		return 1;
	for (int i = 0; i < g_texes && !g_bb_gpu; ++i)
		if (g_made[i]->use == GFX_USE_RT)
			g_bb_gpu = g_made
				/*
				 * (CreateDevice makes the back buffer, then its
				 * depth)
				 */
				[i];
	call(g_dev, D_GetRenderTarget, 1, g_out);
	g_bb = rd32(g_out);
	call(g_dev, D_GetDepthStencilSurface, 1, g_out);
	g_bbz = rd32(g_out);
	/*
	 * f_10010d20's targets: the world 512x512 with its depth, the menus
	 * 512x384 with theirs
	 */
	int before = g_texes;

	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1 /* RENDERTARGET */, 21,
	     0, g_out);
	g_world = rd32(g_out);
	g_world_gpu = g_made[g_texes - 1];
	call(g_world, T_GetSurfaceLevel, 2, 0, g_out);
	g_world_s = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, 512, 512, 75, 0, g_out);
	g_world_z = rd32(g_out);
	call(g_dev, D_CreateTexture, 7, 512, 384, 1, 1, 21, 0, g_out);
	g_menus = rd32(g_out);
	g_menus_gpu = g_made[g_texes - 1];
	call(g_menus, T_GetSurfaceLevel, 2, 0, g_out);
	g_menus_s = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, 512, 384, 75, 0, g_out);
	g_menus_z = rd32(g_out);
	CHECK(g_texes == before + 4, "four GPU objects made: %d",
	      g_texes - before);
	CHECK(g_bb_gpu && g_bb_gpu->w == 640 && g_bb_gpu->h == 480,
	      "the back buffer made");
	CHECK(g_world_gpu && g_world_gpu->w == 512 && g_world_gpu->h == 512,
	      "the world's target made");
	CHECK(g_menus_gpu && g_menus_gpu->w == 640 && g_menus_gpu->h == 480,
	      "the menus' target made at 640x480");
	printf("wii_d3d8ui_test: FFXI_UI_DIRECT=%d FFXI_UI_DEPTH=%d FFXI_UI_BATCH=%d\n",
	       direct, depth, batched);
	ub_checks(batched);
	ub_menus(batched, direct);
	shadow_checks();
	struct D3d8UiCounts base = counts(); /* (the counts below from here) */

	frame(F_PLAIN);

	struct Seen s = seen();
	struct D3d8UiCounts c = counts();

	if (!direct) {
		CHECK(s.world_draws == 1 && s.menus_draws == 3 &&
			      s.bb_draws == 2,
		      "every draw given: world %d menus %d back %d",
		      s.world_draws, s.menus_draws, s.bb_draws);
		CHECK(s.menus_sampled == 1,
		      "the composite samples the menus' target: %d",
		      s.menus_sampled);
		if (depth)
			CHECK(s.ui_depth_set == 3 && s.ui_depth_null == 0,
			      "the menus' target with its depth: %d with, %d without",
			      s.ui_depth_set, s.ui_depth_null);
		else
			CHECK(s.ui_depth_null == 3 && s.ui_depth_set == 0,
			      "the menus' target without depth: %d with, %d without",
			      s.ui_depth_set, s.ui_depth_null);
		/*
		 * FFXI_UI_DEPTH's guard: a draw at z 0.5 keeps the depth from
		 * then on
		 */
		if (!depth) {
			/*
			 * (a quad that joins a batch and trips it: the targets
			 * change from it on, a batch of its own)
			 */
			struct D3d8UiBatchCounts ub = ub_counts();

			frame(F_DEPTH2);
			s = seen();
			CHECK(s.ui_depth_null == 2 && s.ui_depth_set == 2,
			      "the depth guard tripped by a second quad in one state: %d without depth, %d with (2 and 2)",
			      s.ui_depth_null, s.ui_depth_set);
			if (batched)
				CHECK(ub_counts().flushes[D3D8_UB_GUARD] ==
					      ub.flushes[D3D8_UB_GUARD] + 1,
				      "a batch split at the guard");
			frame(F_PLAIN);
			s = seen();
			c = counts();
			CHECK(c.guards[D3D8_UI_GUARD_DEPTH] == 1 &&
				      !c.depth_off,
			      "the depth guard: %u, depth off %d",
			      c.guards[D3D8_UI_GUARD_DEPTH], c.depth_off);
			CHECK(s.ui_depth_set == 3,
			      "the menus' depth kept after its guard: %d",
			      s.ui_depth_set);
		}
		frame(F_FADE);
		s = seen();
		CHECK(s.bb_draws == 3 && s.menus_sampled == 2,
		      "the fade given after the composite (the menus' texture bound for both): back %d, bound %d",
		      s.bb_draws, s.menus_sampled);
		c = counts();
		CHECK(c.composites_skipped == 0 && c.quads_skipped == 0 &&
			      c.direct_frames == 0,
		      "nothing skipped");
		chars_checks();
		native_checks();
		zone_checks();
		z2_checks();
		light_checks();
		hoist_checks();
		g_hz_ways = 1;
		hoist_checks();
		ways_checks();
		pkt_checks();
		g_hz_ways = 0;
		printf(g_fails ? "wii_d3d8ui_test: %d failed\n" :
				 "wii_d3d8ui_test: ok\n",
		       g_fails);
		return g_fails != 0;
	}

	/*
	 * FFXI_UI_DIRECT: the menus' target never bound or sampled; the menus
	 * drawn into the back buffer with no depth; the first quad (unless
	 * FFXI_UI_DIRECT=2) and the composite not given
	 */
	CHECK(!s.menus_bound && s.menus_sampled == 0,
	      "the menus' target not bound (%d) nor sampled (%d)",
	      s.menus_bound, s.menus_sampled);
	CHECK(s.world_draws == 1, "the world drawn: %d", s.world_draws);
	CHECK(s.bb_draws == (direct == 2 ? 4 : 3),
	      "the back buffer's draws: the stretch, %sthe two menus: %d",
	      direct == 2 ? "the first quad, " : "", s.bb_draws);
	CHECK(s.ui_depth_null == 2 && s.ui_depth_set == 0,
	      "the menus' draws with no depth: %d with, %d without",
	      s.ui_depth_set, s.ui_depth_null);
	CHECK(c.frames - base.frames == 1 &&
		      c.direct_frames - base.direct_frames == 1 &&
		      c.composites_skipped - base.composites_skipped == 1,
	      "frames %u, direct %u, composites skipped %u",
	      c.frames - base.frames, c.direct_frames - base.direct_frames,
	      c.composites_skipped - base.composites_skipped);
	CHECK(direct == 2 ? c.quads_drawn - base.quads_drawn == 1 &&
				    c.quads_skipped == base.quads_skipped :
			    c.quads_skipped - base.quads_skipped == 1 &&
				    c.quads_drawn == base.quads_drawn,
	      "first quads skipped %u, drawn %u",
	      c.quads_skipped - base.quads_skipped,
	      c.quads_drawn - base.quads_drawn);
	for (int k = 0; k < D3D8_UI_GUARDS; ++k)
		CHECK(c.guards[k] == 0, "guard %d tripped %u times", k,
		      c.guards[k]);

	/*
	 * FFXI's fade straight after the composite, the menus' texture still
	 * bound at stage 0 but read by no stage: given, no guard, and the next
	 * frame straight too
	 */
	{
		struct D3d8UiCounts was = counts();

		frame(F_FADE);
		s = seen();
		c = counts();
		CHECK(s.bb_draws == (direct == 2 ? 5 : 4) && !s.menus_bound,
		      "the fade: given after the menus (back buffer's draws %d, menus' target bound %d)",
		      s.bb_draws, s.menus_bound);
		CHECK(c.composites_skipped == was.composites_skipped + 1,
		      "the fade: one composite skipped (%u)",
		      c.composites_skipped - was.composites_skipped);
		for (int k = 0; k < D3D8_UI_GUARDS; ++k)
			CHECK(c.guards[k] == was.guards[k],
			      "the fade: guard %d tripped %u times", k,
			      c.guards[k] - was.guards[k]);
		frame(F_PLAIN);
		s = seen();
		c = counts();
		CHECK(!s.menus_bound && c.guarded_frames == was.guarded_frames,
		      "the fade: the next frame straight (bound %d, guarded %u)",
		      s.menus_bound, c.guarded_frames - was.guarded_frames);
	}

	/*
	 * the guards: each trip has the next frame's menus through their
	 * target, and 120 frames later straight again
	 */
	static const struct {
		int what, guard,
			/* early: tripped before the push, which it holds too */
			early;
		const char *name;
	} trips[] = {
		{ F_CLEAR, D3D8_UI_GUARD_CLEAR, 0, "a clear" },
		{ F_DESTALPHA, D3D8_UI_GUARD_DESTALPHA, 0, "DESTALPHA" },
		{ F_LOCK, D3D8_UI_GUARD_READ, 0, "a lock" },
		{ F_ALPHA0, D3D8_UI_GUARD_ALPHA0, 0, "alpha 0 shown" },
		{ F_ERASE, D3D8_UI_GUARD_ALPHA0, 0,
		  "alpha kept 0 by the blend" },
		{ F_NOSTRETCH, D3D8_UI_GUARD_QUAD, 0,
		  "a first quad not the back buffer's" },
		{ F_SAMPLE, D3D8_UI_GUARD_SAMPLE, 1,
		  "their texture sampled before the push" },
		{ F_COMPOSITE, D3D8_UI_GUARD_COMPOSITE, 0,
		  "a blended composite" },
	};
	for (unsigned int t = 0; t < ARRAY_SIZE(trips); ++t) {
		struct D3d8UiCounts was = counts();

		frame(trips[t].what);
		s = seen();
		c = counts();
		CHECK(c.guards[trips[t].guard] ==
			      was.guards[trips[t].guard] + 1,
		      "%s: its guard tripped once (%u)", trips[t].name,
		      c.guards[trips[t].guard] - was.guards[trips[t].guard]);
		if (trips[t].what == F_CLEAR)
			CHECK(s.clears == 1,
			      "a clear of the menus' target while drawn into the back buffer is dropped: %d clears",
			      s.clears);
		if (trips[t].what == F_NOSTRETCH)
			CHECK(direct == 2 ?
				      c.quads_drawn == was.quads_drawn + 1 :
				      c.quads_skipped == was.quads_skipped + 1,
			      "%s: not given (FFXI_UI_DIRECT=1) or given (2): skipped %u, drawn %u",
			      trips[t].name,
			      c.quads_skipped - was.quads_skipped,
			      c.quads_drawn - was.quads_drawn);
		if (trips[t].what == F_COMPOSITE)
			CHECK(c.composites_skipped ==
					      was.composites_skipped + 1 &&
				      !s.menus_sampled,
			      "%s: not given (%u)", trips[t].name,
			      c.composites_skipped - was.composites_skipped);
		frame(F_PLAIN);
		s = seen();
		c = counts();
		CHECK(s.menus_bound && s.menus_draws == 3 &&
			      s.menus_sampled == 1 &&
			      (depth ? s.ui_depth_set : s.ui_depth_null) == 3,
		      "%s: the next frame through the menus' target, %s depth (bound %d, draws %d, sampled %d, with depth %d, without %d)",
		      trips[t].name, depth ? "with its" : "without",
		      s.menus_bound, s.menus_draws, s.menus_sampled,
		      s.ui_depth_set, s.ui_depth_null);
		CHECK(c.guarded_frames == was.guarded_frames + 1u +
						  (unsigned int)trips[t].early,
		      "%s: guarded frames %u", trips[t].name,
		      c.guarded_frames - was.guarded_frames);
		/* held until frame 119 after the trip, straight at 120 */
		for (int f = 2; f < 120;
		     ++f) /* (frames 2 .. 119 after the trip) */
			frame(F_PLAIN);
		s = seen();
		CHECK(s.menus_bound,
		      "%s: still through the target 119 frames on",
		      trips[t].name);
		frame(F_PLAIN);
		s = seen();
		CHECK(!s.menus_bound && s.menus_sampled == 0,
		      "%s: straight again 120 frames on", trips[t].name);
	}
	/*
	 * a guard that keeps tripping keeps the menus in their target (its
	 * draws there watched): DESTALPHA every frame
	 */
	{
		struct D3d8UiCounts was = counts();
		int through = 0;

		frame(F_DESTALPHA);
		for (int f = 0; f < 130; ++f) {
			frame(F_DESTALPHA);
			s = seen();
			through += s.menus_bound;
		}
		c = counts();
		CHECK(through == 130,
		      "DESTALPHA every frame: %d of 130 frames through the target",
		      through);
		CHECK(c.guards[D3D8_UI_GUARD_DESTALPHA] -
				      was.guards[D3D8_UI_GUARD_DESTALPHA] ==
			      131,
		      "DESTALPHA every frame: each frame's trip counted (%u)",
		      c.guards[D3D8_UI_GUARD_DESTALPHA] -
			      was.guards[D3D8_UI_GUARD_DESTALPHA]);
		for (int f = 1; f < 120; ++f)
			frame(F_PLAIN);
		s = seen();
		CHECK(s.menus_bound,
		      "still through the target 119 frames after the last DESTALPHA");
		frame(F_PLAIN);
		s = seen();
		CHECK(!s.menus_bound && s.menus_sampled == 0,
		      "straight again 120 frames after the last DESTALPHA");
	}
	/*
	 * the hoist in these modes (before the depth guard, which ends them for
	 * the run)
	 */
	hoist_ui_checks(direct, depth);
	g_hz_ways = 1;
	hoist_ui_checks(direct, depth);
	/*
	 * the ways' own checks, the walk among them, in the Wii's
	 * modes too, with the probes' wrap installed (hoist_ui_checks installed
	 * it, for the rest of the run): the hoist, the menus' step and the
	 * probes' marks, ui_draw on for every draw
	 */
	{
		const uint32_t nb = d3d8_state_bytes();
		uint8_t *pre = (uint8_t *)malloc(nb);

		d3d8_state_save(pre);
		/*
		 * (the menus' texture the last frame's composite left at stage
		 * 0 unbound, as the world's draws find it: bound, every draw of
		 * the hoist test is the menus' sample guard's, left to the
		 * whole path)
		 */
		for (uint32_t st = 0; st < 8; ++st)
			call(g_dev, D_SetTexture, 2, st, 0u);
		/*
		 * (the whole hoist test, its fuzz with the dry check and its
		 * mutations, in the ways' mode)
		 */
		hoist_checks();
		ways_checks();
		pkt_checks(); /* */
		d3d8_state_load(pre);
		free(pre);
	}
	g_hz_ways = 0;
	/*
	 * the depth guard: through the target, with its depth, for the rest of
	 * the run
	 */
	frame(F_DEPTH);
	c = counts();
	CHECK(c.guards[D3D8_UI_GUARD_DEPTH] == 1 && !c.direct && !c.depth_off,
	      "the depth guard: %u, direct %d, depth off %d",
	      c.guards[D3D8_UI_GUARD_DEPTH], c.direct, c.depth_off);
	for (int f = 0; f < 130; ++f)
		frame(F_PLAIN);
	s = seen();
	CHECK(s.menus_bound && s.ui_depth_set == 3 && s.menus_sampled == 1,
	      "after the depth guard: through the target with its depth (bound %d, with depth %d, sampled %d)",
	      s.menus_bound, s.ui_depth_set, s.menus_sampled);
	native_checks();
	zone_checks();
	z2_checks();
	light_checks();
	printf(g_fails ? "wii_d3d8ui_test: %d failed\n" :
			 "wii_d3d8ui_test: ok\n",
	       g_fails);
	return g_fails != 0;
}
