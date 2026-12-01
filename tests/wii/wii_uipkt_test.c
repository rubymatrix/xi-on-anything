/*
 * The interface's sprites and glyphs as native writers against the game's own
 * functions as this build's translation has them: tools/build_wii.py
 * uipkt-test, on the host and (--be) on 32-bit big-endian PowerPC under
 * qemu-ppc.
 *
 * The translated f_10120790 (the blend switch), f_10120760, f_1011fe10 and
 * f_101203f0 (the builds), f_1011d060 and f_1011d030 (the glyph), f_10026ad0
 * (the scaled sprite) and what they call (f_1000cd00, f_1000ca00, f_10121540,
 * f_10017d20) are copied from generated/wii-all into the test's folder
 * (build_wii.py uipkt_unit; never into the repository), the name lookups
 * (f_103170e8, f_10039810, f_1003ac80) and the two-pass helpers stood in for
 * here. They run on the real d3d8.c (its COM thunks, its UI batch,
 * FFXI_UI_DIRECT) over gfx_null.c's back end, wrapped to record what it is
 * given.
 *
 * One script, the same in every process (a fixed seed): frames into the back
 * buffer and into the menus' target (pushed with its depth, its first quad the
 * world's stretch, popped and composited), each with a run of interface calls:
 * every case of the blend switch (a, b, c in 0..3, the enable, the device's
 * BLENDOP flag), builds whose quads cross the window's rectangle on each side,
 * lie on its edges, outside it, are under a pixel wide, with -0 and NaN,
 * rectangles of no width; tall textures with v in either half and across;
 * textures of the menus' render target; 24-, 53- and 64-bit precision control;
 * the wrapper's two-pass flag; builds whose texture is not found yet (the
 * lookups); the scaled sprite with and without its texture, at scale 1, other
 * and NaN; glyph codes of every sign; runs of quads in one state (they join),
 * and the game's own state calls between (render and stage states, textures of
 * other stages, the viewport, a texture matrix, a state block applied). After
 * each call the process prints one line: a hash of the object's words, eax,
 * esp, ebx, esi, edi, ebp, the x87 top and control word, the device's state
 * build_draw reads, the stand-ins' calls, the UI batch's counts and everything
 * the back end was given since the call before. build_wii.py compares the lines
 * of the game's run (wraps off) with the native's (FFXI_UI_PKT=1), the
 * key-checked one's (=2) and the dry check's (FFXI_UI_PKT_DRY=1), in every
 * FFXI_UI_DIRECT x FFXI_UI_DEPTH x FFXI_UI_BATCH, and runs the mutations
 * (UIPKT_MUT, UIPKT_D3DMUT).
 *
 * usage: wii_uipkt_test [quick]   (the T line: the counts; exit status 0 unless
 * the run itself broke)
 */
#include <math.h>

#include "wii_frame_log.h"
/*
 *  (nui-test with FFXI_WII_WIDESCREEN=1: the game's 850 x 480 drawn anamorphic
 *  into the EFB's 640)
 */
#include "wii_wide.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "d3d8.h"
#include "gfx.h"
#include "gthread.h"
#include "gwin.h"
#include "plat.h"
#include "runtime.h"
#include "thunk.h"
#include "uipkt.h"
#include "wii_uipkt_test.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

const unsigned char rt_table_patch[1];
const uint32_t rt_image_base = 0x10000000u, rt_image_timestamp,
	       rt_image_size = 0x00700000u, rt_image_text_rva,
	       rt_image_text_size, rt_image_packed_rva, rt_image_packed_len,
	       rt_image_oep, rt_image_reloc_rva;
int rt_rdata_check(void)
{
	return 1;
} /* (pe.c's, under build.h FFXI_RDATA: no image is mapped here) */

/* ---- the hash ---- */
static uint64_t g_h = 1469598103934665603ull;
static void hb(const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;

	for (size_t i = 0; i < n; ++i)
		g_h = (g_h ^ b[i]) * 1099511628211ull;
}
static void hw(uint32_t v)
{
	hb(&v, 4);
}

#if defined(NUI_GX_TEST)
/*
 * The real back end for the GX interface test: gfx_gx.c on xiwl's device,
 * drawing with wl/gxsoft. Each frame's picture and GX's state at every
 * primitive go into the lines; the draws' own GfxDraw do not (the native way
 * makes none).
 */
#include "gx_nui.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/mem.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"
struct WlD3d8Device *gfx_gx_nui_device(void);
static uint32_t g_draws;
/* GX's state and vertices at every primitive since the last present */
static uint64_t g_gh = 1469598103934665603ull;
static uint64_t g_prims;
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;

	for (size_t i = 0; i < n; ++i)
		h = (h ^ b[i]) * 1099511628211ull;
	return h;
}
/*
 *  (gxzone4-test's state_now: every field of the host's model a primitive is
 *  drawn with, the maps as the TEV's logical maps read them)
 */
static void prim_hook(void *user, WlGxDirectPrim prim,
		      const WlGxDirectVertex *v, uint32_t count)
{
	(void)user;
	const WlHostGxDirect *s = wl_host_gx_direct();
	uint64_t h = fnv(g_gh, &prim, sizeof(prim));

	h = fnv(h, &count, sizeof(count));
	h = fnv(h, v, sizeof(*v) * count);
	h = fnv(h, &s->layout, sizeof(s->layout));
	h = fnv(fnv(h, &s->position_matrix_set, sizeof(s->position_matrix_set)),
		s->position_matrix, sizeof(s->position_matrix));
	h = fnv(h, s->texgen, sizeof(s->texgen));
	h = fnv(fnv(h, s->projection, sizeof(s->projection)), &s->orthographic,
		sizeof(s->orthographic));
	h = fnv(fnv(h, s->viewport, sizeof(s->viewport)), s->scissor,
		sizeof(s->scissor));
	const uint32_t raster[] = { (uint32_t)s->blend_mode,
				    (uint32_t)s->blend_source,
				    (uint32_t)s->blend_destination,
				    s->z_test,
				    s->z_write,
				    s->z_early,
				    (uint32_t)s->z_func,
				    (uint32_t)s->alpha_func,
				    s->alpha_ref,
				    s->color_update,
				    s->alpha_update,
				    (uint32_t)s->cull,
				    (uint32_t)s->logic_op,
				    s->alpha_two,
				    (uint32_t)s->alpha_op,
				    (uint32_t)s->alpha_func1,
				    s->alpha_ref1,
				    s->dither_off,
				    s->dst_alpha_on,
				    s->dst_alpha };
	h = fnv(h, raster, sizeof(raster));
	h = fnv(h, &s->fog, sizeof(s->fog));
	const WlTevProgram *t = wl_host_tev_last();

	if (t) {
		WlTevProgram q = *t;

		for (unsigned int i = 0;
		     i < q.stage_count && i < WL_TEV_MAX_STAGES; ++i) {
			const uint32_t m = q.stages[i].texmap;

			if (m < 8) {
				const WlGxTexObj *o = &s->map_objects[m];
				const uint32_t desc[5] = { o->width, o->height,
							   o->format, o->mips,
							   o->tlut };
				h = fnv(fnv(fnv(h, &s->map_kind[m],
						sizeof(s->map_kind[m])),
					    desc, sizeof(desc)),
					&s->samplers[m],
					sizeof(s->samplers[m]));
				/*
				 * (not the object's words: they hold the copy's
				 * address, another process's another; the
				 * texture's own bytes are the picture's)
				 */
			}
			q.stages[i].texmap = m < 8 ? 0 : (uint8_t)m;
		}
		h = fnv(h, &q, sizeof(q));
	}
	g_gh = h;
	g_prims++;
}
static void present_lines(void)
{
	static uint8_t rgba[XI_WIDE_W * 480 * 4];
	const uint32_t w = (uint32_t)xi_wii_view_w();
	WlD3d8Device *dev = gfx_gx_nui_device();

	memset(rgba, 0, sizeof(rgba));
	const WlResult r = dev ? wl_d3d8_read_frame(dev, rgba, w, 480) :
				 WL_ERR_STATE;
	frame_log(w > 640u ? "nui_wide" : "nui", rgba, w, 480);
	uint64_t ph = fnv(1469598103934665603ull, rgba, (size_t)w * 480u * 4u);
	uint32_t lit = 0;

	for (uint32_t i = 0; i < w * 480u; ++i)
		lit += (rgba[4 * i] | rgba[4 * i + 1] | rgba[4 * i + 2]) != 0;
	printf("P %016llx %d lit %u\n", (unsigned long long)ph, (int)r, lit);
	printf("G %016llx prims %llu\n", (unsigned long long)g_gh,
	       (unsigned long long)g_prims);
	hw((uint32_t)ph);
	hw((uint32_t)(ph >> 32));
	g_gh = 1469598103934665603ull;
	g_prims = 0;
}
#else
/* ---- the back end that records ---- */
struct GfxTex {
	int id;
};
static int g_texes;
static GfxTex *g_color;
static GfxTex *g_depth;
static int tex_id(const GfxTex *t)
{
	return t ? t->id : 0;
}
GfxTex *__real_gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
			      uint32_t levels, int use);
GfxTex *__wrap_gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
			      uint32_t levels, int use)
{
	(void)__real_gfx_tex_create(type, d3dfmt, w, h, levels, use);
	GfxTex *t = (GfxTex *)calloc(1, sizeof(*t));

	t->id = ++g_texes;
	return t;
}
void __real_gfx_tex_destroy(GfxTex *t);
void __wrap_gfx_tex_destroy(GfxTex *t)
{
	__real_gfx_tex_destroy(NULL);
	(void)t;
}
void __real_gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
			    GfxTex *depth);
void __wrap_gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
			    GfxTex *depth)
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
	hw(0xc1ea4u), hw((uint32_t)tex_id(g_color)),
		hw((uint32_t)tex_id(g_depth)), hw(flags), hw(color), hw(nrects);
}
static uint32_t g_draws;
void __wrap_gfx_draw(const GfxDraw *d)
{
	__real_gfx_draw(d);
	g_draws++;
	hw(0xd2a3u), hw((uint32_t)tex_id(g_color)),
		hw((uint32_t)tex_id(g_depth));
	hb(&d->vs, sizeof(d->vs)), hb(&d->fs, sizeof(d->fs)),
		hb(&d->pipe, sizeof(d->pipe)), hb(&d->depth, sizeof(d->depth));
	hb(d->samp, sizeof(d->samp));
	for (int i = 0; i < 8; ++i)
		hw((uint32_t)tex_id(d->tex[i]));
	hw(d->cull), hw(d->fill), hw((uint32_t)d->zbias),
		hb(d->vp, sizeof(d->vp)), hb(d->scissor, sizeof(d->scissor));
	hw(d->prim);
	hw(d->count);
	hw((uint32_t)d->u.stride[0]);
	hw(d->size[0]);
	if (d->data[0] && d->size[0])
		hb(d->data[0], d->size[0]);
}
#endif

/* ---- the stand-ins ---- */
static uint32_t g_rec_found; /* what f_1003ac80 answers */
void f_103170e8(Guest *g) /* _strlwr(s): cdecl */
{
	uint32_t s = rt_arg(g, 0);

	for (uint32_t i = 0; i < 64 && rd8(s + i); ++i)
		if (rd8(s + i) >= 'A' && rd8(s + i) <= 'Z')
			wr8(s + i, (uint8_t)(rd8(s + i) + 32));
	hw(0x5101u);
	hw(s);
	g->eax = s;
	g->esp += 4;
}
void f_10039810(Guest *g) /* the key of a name: thiscall (ecx the key), ret 4 */
{
	uint32_t s = rt_arg(g, 0), h = 2166136261u;

	for (uint32_t i = 0; i < 64 && rd8(s + i); ++i)
		h = (h ^ rd8(s + i)) * 16777619u;
	wr32(g->ecx, h);
	hw(0x5102u);
	hw(h);
	g->eax = g->ecx;
	g->esp += 8;
}
/* the texture by its key: thiscall (ecx the manager), ret 4 */
void f_1003ac80(Guest *g)
{
	hw(0x5103u);
	hw(rd32(rt_arg(g, 0)));
	g->eax = g_rec_found;
	g->esp += 8;
}
/* (f_1000ca00's two-pass test: the second condition, not met here) */
void f_1000d660(Guest *g)
{
	hw(0x5104u);
	g->eax &= 0xffffff00u;
	g->esp += 4;
}
static void never(const char *f)
{
	printf("uipkt-test: %s reached\n", f);
	exit(3);
}
void f_1000cf20(Guest *g)
{
	(void)g;
	never("f_1000cf20");
}
void f_1000cf90(Guest *g)
{
	(void)g;
	never("f_1000cf90");
}
void f_10009e20(Guest *g)
{
	(void)g;
	never("f_10009e20");
}
void f_1000a290(Guest *g)
{
	(void)g;
	never("f_1000a290");
}

/* ---- the device, as d3d8ui-test makes it ---- */
enum {
	D_Present = 15,
	D_CreateTexture = 20,
	D_CreateDepthStencilSurface = 26,
	D_SetRenderTarget = 31,
	D_GetRenderTarget = 32,
	D_GetDepthStencilSurface = 33,
	D_Clear = 36,
	D_SetTransform = 37,
	D_SetViewport = 40,
	D_CreateStateBlock = 57,
	D_ApplyStateBlock = 54,
	D_SetRenderState = 50,
	D_SetTexture = 61,
	D_SetTextureStageState = 63,
	D_DrawPrimitiveUP = 72,
	D_SetVertexShader = 76,
	T_GetSurfaceLevel = 15,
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
static uint32_t fb(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static uint32_t g_dev, g_out, g_vb, g_bb, g_bbz, g_world, g_world_s, g_world_z,
	g_menus, g_menus_s, g_menus_z;
static uint32_t g_tex[4], g_tall, g_rtt, g_block;

static void rs(uint32_t k, uint32_t v)
{
	call(g_dev, D_SetRenderState, 2, k, v);
}
static void tss(uint32_t s, uint32_t k, uint32_t v)
{
	call(g_dev, D_SetTextureStageState, 3, s, k, v);
}
/* a quad of the game's own (DrawPrimitiveUP from g_vb) */
static void quad(float x0, float y0, float x1, float y1, float z, uint32_t c)
{
	const float q[4][7] = { { x0, y0, z, 1, 0, 0, 0 },
				{ x1, y0, z, 1, 0, 1, 0 },
				{ x0, y1, z, 1, 0, 0, 1 },
				{ x1, y1, z, 1, 0, 1, 1 } };
	for (int i = 0; i < 4; ++i)
		for (int k = 0; k < 7; ++k)
			wr32(g_vb + 28u * (uint32_t)i + 4u * (uint32_t)k,
			     k == 4 ? c : fb(q[i][k]));
	call(g_dev, D_SetVertexShader, 1, 0x144);
	call(g_dev, D_DrawPrimitiveUP, 4, 5, 2, g_vb, 28);
}

/* ---- the game's objects ---- */
static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rng(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng >> 17);
}
static uint32_t rn(uint32_t n)
{
	return rng() % n;
}

enum { N_OBJ = 6, N_REC = 6, N_GLYPH = 3, N_SCALED = 3 };
static uint32_t g_W, g_obj[N_OBJ], g_rec[N_REC], g_glyph[N_GLYPH], g_gpos,
	g_scaled[N_SCALED], g_stack, g_name;
static const uint32_t K_DEV = FFXI_SCENE_DEV, K_CLIP = FFXI_UIPKT_CLIP;

static uint32_t pick_tex(void)
{
	switch (rn(8)) {
	case 0:
		return g_tall;
	case 1:
		return g_rtt;
	case 2:
		return 0;
	default:
		return g_tex[rn(3)];
	}
}
static void rec_set(uint32_t r, uint32_t t)
{
	wr16(r + 0x24, (uint16_t)(t == g_tall ? 256 : 64));
	wr16(r + 0x26, (uint16_t)(t == g_tall ? 2048 : 64));
	wr32(r + 0x40, rn(4) ? t : 0);
	wr32(r + 0x44, t);
}

/* a float of the kinds the interface has, and the edges */
static float pick_f(float lo, float hi)
{
	switch (rn(16)) {
	case 0:
		return 0.0f;
	case 1:
		return -0.0f;
	case 2:
		return nanf("");
	case 3:
		return lo;
	case 4:
		return hi;
	case 5:
		return -1.0f;
	case 6:
		return 0.5f;
	default:
		return lo + (hi - lo) * (float)rn(1000) / 1000.0f;
	}
}
static float
pick_v(void) /* a v: either half of a tall texture, across, or the edges */
{
	static const float v[] = { 0.0f,  0.25f, 0.4999f, 0.5f, 0.5001f,
				   0.75f, 1.0f,	 0.1f,	  0.9f };
	return v[rn(ARRAY_SIZE(v))];
}
static void obj_vertices(uint32_t o, int joinable)
{
	const float rhw = joinable || rn(4) ? 1.0f : 0.5f;
	const float vlo = pick_v(), vhi = rn(2) ? vlo : pick_v();

	for (uint32_t k = 0; k < 4; ++k) {
		const uint32_t v = o + 0x50 + 0x1c * k;

		wr32(v + 8, fb(0.0f));
		wr32(v + 0xc, fb(k == 3 && !joinable && !rn(6) ? 2.0f : rhw));
		wr32(v + 0x10, rng() | (rn(2) ? 0xff000000u : 0));
		wr32(v + 0x14, fb((k & 1) ? 1.0f : 0.0f));
		wr32(v + 0x18, fb((k & 2) ? vhi : vlo));
	}
}
static void obj_shape(uint32_t o)
{
	for (uint32_t k = 0; k < 4; ++k) {
		const int16_t w = (int16_t)(rn(3) ? 16 + rn(48) : rn(3)),
			      h = (int16_t)(rn(3) ? 8 + rn(40) : rn(3));
		wr16(o + 0xc0 + 2 * k, (uint16_t)((k & 1) ? w : 0));
		wr16(o + 0xc8 + 2 * k, (uint16_t)((k & 2) ? h : 0));
	}
	wr16(o + 8, (uint16_t)rn(80)), wr16(o + 0xa, (uint16_t)rn(80)),
		wr8(o + 0x1c, (uint8_t)rn(4));
	wr8(o + 0x2d, (uint8_t)rn(2)), wr8(o + 0x2e, (uint8_t)rn(4)),
		wr8(o + 0x2f, (uint8_t)rn(4)), wr8(o + 0x30, (uint8_t)rn(4));
}

/* ---- a call: the registers set, the function run, its line printed ---- */
static Guest G;
static int g_line;
static uint32_t g_fcw = 0x027f;
static unsigned int g_scratch_apart; /* (not compared: ecx and edx) */
static int g_quick;

static void line(const char *what)
{
#if defined(NUI_GX_TEST)
	/*
	 * (the device's state at the game's own calls and the frames' ends: a
	 * snap is an entry of d3d8.c's, which settles the native writers'
	 * fields and ends their segment; the batch's counts are the old path's
	 * alone)
	 */
	if (!strcmp(what, "between") || !strcmp(what, "frame") ||
	    !strcmp(what, "present") || !strcmp(what, "after") ||
	    !strcmp(what, "start")) {
		struct D3d8UiSnap s;

		d3d8_ui_snap(&s);
		hb(&s, sizeof(s));
	}
	if (!strcmp(what, "present"))
		present_lines();
#else
	struct D3d8UiSnap s;

	d3d8_ui_snap(&s);
	hb(&s, sizeof(s));
	struct D3d8UiBatchCounts c;

	d3d8_ui_batch_counts(&c);
	hw(c.quads), hw(c.joined), hw(c.draws), hw(c.longest),
		hb(c.flushes, sizeof(c.flushes));
#endif
	printf("R %d %016llx %s\n", g_line++, (unsigned long long)g_h, what);
}

static void gcall(GuestFn f, uint32_t self, unsigned int n,
		  const uint32_t *args, uint32_t span, const char *what)
{
	memset(&G, 0, sizeof(G));
	G.eax = rng(), G.ecx = self, G.edx = rng(), G.ebx = rng(),
	G.esi = rng(), G.edi = rng(), G.ebp = rng();
	G.top = rn(8);
	G.fcw = (uint16_t)g_fcw;
	for (int i = 0; i < 8; ++i)
		G.st[i] = (double)i + 0.25;
	uint32_t sp = g_stack - 4u * n;

	for (unsigned int i = 0; i < n; ++i)
		wr32(sp + 4u * i, args[i]);
	sp -= 4;
	wr32(sp, 0xFEEDF00Du);
	G.esp = sp;
	const Guest g0 = G;

	if (getenv("UIPKT_TRACE"))
		fprintf(stderr,
			"call %d %s self %08x fcw %04x 828 %u args %08x %08x %08x %08x\n",
			g_line, what, self, g_fcw, rd8(g_W + 0x828), args[0],
			n > 1 ? args[1] : 0, n > 2 ? args[2] : 0,
			n > 5 ? args[5] : 0);
	gt_lock();
	f(&G);
	gt_unlock();
	hb(GUEST_PTR(self), span);
	hw(G.eax), hw(G.esp - g0.esp), hw(G.ebx ^ g0.ebx), hw(G.esi ^ g0.esi),
		hw(G.edi ^ g0.edi), hw(G.ebp ^ g0.ebp);
	hw(G.top);
	hw(G.fcw);
	printf("X %d %08x %08x\n", g_line, G.ecx, G.edx);
	line(what);
}

static void sprite(uint32_t o, uint32_t en, uint32_t a, uint32_t b, uint32_t c,
		   const char *what)
{
	const uint32_t args[5] = { o + 0x50, en, a, b, c };

	gcall(f_10120790, o, 5, args, 0xd0, what);
}
static void build(uint32_t o, const char *what)
{
	uint32_t args[6] = { (uint32_t)(int32_t)(rn(700) - 60),
			     (uint32_t)(int32_t)(rn(540) - 60),
			     fb(pick_f(0.5f, 2.0f)),
			     fb(pick_f(0.5f, 2.0f)),
			     rng(),
			     rn(3) ? 0 : rng() & 0xff };
	if (!rn(8))
		args[0] = (uint32_t)-30,
		args[2] = fb(1.0f); /* (across the left edge) */
	if (!rn(5)) {
		/*
		 * on the edges: the right side at x = w - 1 and the bottom at y
		 * = h - 1 exactly (offsets 33 at scale 0.5), the left at x = 0
		 * (offset 1), the top at y = 0 or -0.5
		 */
		const int16_t cw = (int16_t)(rd16(K_CLIP + RD + 4) -
					     rd16(K_CLIP + RD)),
			      ch = (int16_t)(rd16(K_CLIP + RD + 6) -
					     rd16(K_CLIP + RD + 2));
		for (uint32_t k = 0; k < 4; ++k) {
			wr16(o + 0xc0 + 2 * k, (uint16_t)((k & 1) ? 33 : 1));
			wr16(o + 0xc8 + 2 * k,
			     (uint16_t)((k & 2) ? 33 : rn(2)));
		}
		args[2] = args[3] = fb(0.5f);
		args[0] = (uint32_t)(int32_t)(rn(2) ? cw - 1 - 16 : 0),
		args[1] = (uint32_t)(int32_t)(rn(2) ? ch - 1 - 16 : 0);
	}
	gcall(f_1011fe10, o, 6, args, 0xd0, what);
}
static void build2(uint32_t o, const char *what)
{
	const uint32_t args[11] = { (uint32_t)(int32_t)(rn(640) - 20),
				    (uint32_t)(int32_t)(rn(480) - 20),
				    rn(64),
				    rn(64),
				    rn(64),
				    rn(64),
				    fb(pick_f(0.5f, 2.0f)),
				    fb(pick_f(0.5f, 2.0f)),
				    rng(),
				    rn(3) ? 0 : rng() & 0xff,
				    rn(2) };
	gcall(f_101203f0, o, 11, args, 0xd0, what);
}
static void glyph(int via_b790, const char *what)
{
	const uint32_t v = g_glyph[rn(N_GLYPH)];

	for (uint32_t k = 0; k < 4; ++k)
		wr32(v + 0x1c * k + 8, fb(0.0f)),
			wr32(v + 0x1c * k + 0xc, fb(1.0f)),
			wr32(v + 0x1c * k + 0x10, rng());
	wr32(g_gpos, (uint32_t)(int32_t)(rn(700) - 30));
	wr32(g_gpos + 4, (uint32_t)(int32_t)(rn(500) - 10));
	const uint32_t code = rn(4) ? rn(8192) : rng();
	const float w = pick_f(0.5f, 1.5f), h = pick_f(0.5f, 1.5f);

	if (via_b790) {
		const uint32_t args[4] = { code, g_gpos, fb(w), fb(h) };

		gcall(f_1011d030, v, 4, args, 0x70, what);
	} else {
		const uint32_t args[5] = { code, g_gpos, rng(), fb(w), fb(h) };

		gcall(f_1011d060, v, 5, args, 0x70, what);
	}
}
static void scaled(const char *what)
{
	const uint32_t o = g_scaled[rn(N_SCALED)];
	const uint32_t r = rn(6) ? g_rec[rn(N_REC)] : 0;

	wr32(o + 8, r);
	for (uint32_t k = 0; k < 4; ++k)
		wr32(o + 0xc + 0x1c * k + 8, fb(0.0f)),
			wr32(o + 0xc + 0x1c * k + 0xc, fb(1.0f)),
			wr32(o + 0xc + 0x1c * k + 0x14,
			     fb((k & 1) ? 1.0f : 0.0f)),
			wr32(o + 0xc + 0x1c * k + 0x18,
			     fb((k & 2) ? 1.0f : 0.0f));
	const float sc = rn(3) ? 1.0f : pick_f(0.5f, 2.0f);
	const uint32_t args[5] = { (uint32_t)(int32_t)(rn(640) - 20),
				   (uint32_t)(int32_t)(rn(480) - 20), fb(sc),
				   rng(), rng() };
	gcall(f_10026ad0, o, 5, args, 0x80, what);
}

/*
 *  the game's own state calls between the interface's (moving everything but
 *  the native setters' fields), and one quad
 */
#if defined(NUI_GX_TEST)
static void touch_dummy(void)
{
	/*
	 *  (a state's touch held by another: gxworld's dry check's
	 *  d3d8_set_state_touch)
	 */
}
#endif
static void game_between(void)
{
#if defined(NUI_GX_TEST)
	/*
	 * (nui-test: the host's own setters too, which close the native
	 * writers' period by the state's touch, not the thunks' pre-hook; the
	 * states a recipe's key leaves out moved (fog colour, ambient, a third
	 * stage's, ZBIAS: the view's); the touch held)
	 */
	switch (rn(15)) {
	case 9:
		d3d8_host_rs(rn(2) ? 19 : 27, rn(2) ? 5 : 1);
		break; /* a writer's field, by a host setter */
	case 10:
		d3d8_host_rs(rn(2) ? 34 : 139, rng());
		break; /* FOGCOLOR, AMBIENT: no recipe's */
	case 11:
		d3d8_host_tss(rn(2) ? 0 : 2, rn(2) ? 2 : 1, rn(2) ? 2 : 4);
		break; /* stage 0's argument (a recipe's), a third stage's */
	case 12:
		d3d8_host_texture(rn(2) ? 0 : 2, rn(2) ? g_tex[rn(3)] : 0);
		break; /* stage 0's texture, a third stage's */
	case 13:
		rs(47, rn(3));
		break; /* ZBIAS (the view's bias) */
	case 14:
		d3d8_set_state_touch(rn(2) ? touch_dummy : NULL);
		break; /* the touch another's, or given back */
#else
	switch (rn(9)) {
#endif
	case 0:
		rs(7, rn(2));
		break; /* ZENABLE */
	case 1:
		tss(0, 2, rn(2) ? 2 : 0);
		break; /* COLORARG1 (in the key, not a native setter's) */
	case 2:
		call(g_dev, D_SetTexture, 2, 1, rn(2) ? g_tex[0] : 0);
		break;
	case 3:
		tss(1, 1, rn(2) ? 1 : 4);
		break; /* stage 1 on or off */
	case 4: {
		uint32_t vp = galloc(24);
		const uint32_t w[6] = { 0, 0,	    640, rn(2) ? 480 : 400,
					0, fb(1.0f) };
		for (int i = 0; i < 6; ++i)
			wr32(vp + 4u * (uint32_t)i, w[i]);
		call(g_dev, D_SetViewport, 1, vp);
		break;
	}
	case 5: {
		uint32_t m = galloc(64);

		for (int i = 0; i < 16; ++i)
			wr32(m + 4u * (uint32_t)i,
			     fb(i % 5 == 0 ? 1.0f : (float)rn(2) * 0.25f));
		call(g_dev, D_SetTransform, 2, 16 /* TEXTURE0 */, m);
		break;
	}
	case 6:
		call(g_dev, D_ApplyStateBlock, 1, g_block);
		break;
	case 7:
		rs(19, 5), rs(20, 6), rs(27, rn(2));
		break; /* a native setter's fields, by the game */
	default:
		call(g_dev, D_SetTexture, 2, 0, g_tex[rn(3)]);
		quad(10, 10, 40, 30, 0.0f, 0xff808080u);
		break;
	}
	line("between");
}

static void ui_run(int n)
{
	char what[64];
	uint32_t keep = g_obj[rn(N_OBJ)];

	for (int i = 0; i < n; ++i) {
		g_fcw = rn(12) == 0 ? 0x007f : rn(12) == 0 ? 0x037f : 0x027f;
		if (!rn(10)) {
			game_between();
			continue;
		}
		const int k = (int)rn(16);
		/* (runs of one object: their quads join) */
		const uint32_t o = rn(3) ? keep : g_obj[rn(N_OBJ)];

		if (k < 5) {
			if (!rn(5))
				obj_vertices(o, 1);
			/*
			 *  (the white pass reads the texture's
			 *  record: the game never has none there)
			 */
			if (!rd32(o + 0x4c))
				wr32(o + 0x4c, g_rec[rn(N_REC)]);
			snprintf(what, sizeof(what), "sprite");
			sprite(o, rn(4) != 0, rn(4), rn(4), rn(4), what);
		} else if (k < 10) {
			if (!rn(4)) {
				obj_vertices(o, rn(3) != 0);
				obj_shape(o);
			}
			if (!rn(16)) {
				wr32(o + 0x4c, 0); /* (the lookups) */
				g_rec_found = rn(3) ? g_rec[rn(N_REC)] : 0;
			} else if (!rd32(o + 0x4c) || !rn(6))
				wr32(o + 0x4c, g_rec[rn(N_REC)]);
			build(o, "build");
		} else if (k < 12) {
			if (!rn(4)) {
				obj_vertices(o, 1);
				obj_shape(o);
			}
			if (!rd32(o + 0x4c) || !rn(6))
				wr32(o + 0x4c, g_rec[rn(N_REC)]);
			build2(o, "build2");
		} else if (k < 15)
			glyph(rn(2) != 0, "glyph");
		else
			scaled("scaled");
	}
	g_fcw = 0x027f;
}

static void clip_set(void)
{
	static const int16_t r[][4] = {
		{ 0, 0, 640, 480 },  { 0, 0, 512, 384 }, { 100, 50, 300, 250 },
		{ 10, 10, 10, 200 }, { 0, 0, 1, 1 },	 { -20, -10, 600, 400 },
		{ 0, 0, 0, 0 },	     { 5, 5, 6, 480 }
	};
	const int16_t *c = r[rn(ARRAY_SIZE(r))];

	for (int i = 0; i < 4; ++i)
		wr16(K_CLIP + RD + 2u * (uint32_t)i, (uint16_t)c[i]);
}

/*
 *  the back buffer's and the menus' widths: 640 and 512, or at 16:9 (nui-test,
 *  FFXI_WII_WIDESCREEN=1) 850 and 680
 */
static float g_vw = 640.0f, g_mw = 512.0f;

/*
 *  a frame: into the back buffer, or (menus) the menus' target as FFXI makes it
 *  (d3d8ui-test's frame)
 */
static void frame(int menus, int n)
{
	clip_set();
	wr8(g_W + 0x913, (uint8_t)(rn(2) ? 1 : 0));
	wr8(g_W + 0x828, (uint8_t)(rn(10) == 0));
	call(g_dev, D_SetRenderTarget, 2, g_world_s, g_world_z);
	call(g_dev, D_Clear, 6, 0, 0, 3, 0xFF203040u, fb(1.0f), 0);
	call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
	call(g_dev, D_SetTexture, 2, 0, g_world);
	tss(0, 1, 5), tss(0, 2, 2), tss(0, 3, 0), tss(0, 4, 5), tss(0, 5, 2),
		tss(0, 6, 0);
	rs(7, 0);
	rs(15, 1);
	rs(25, 8);
	rs(24, 0x60);
	quad(-0.5f, -0.5f, g_vw - 0.5f, 479.5f, 0.0f, 0x80808080u);
	if (menus) {
		call(g_dev, D_SetRenderTarget, 2, g_menus_s, g_menus_z);
		quad(-0.5f, -0.5f, g_mw - 0.5f, 383.5f, 0.0f, 0x00808080u);
	}
	call(g_dev, D_SetTexture, 2, 0, 0);
	tss(0, 1, 4);
	tss(0, 2, 2);
	tss(0, 4, 4);
	tss(0, 5, 2);
	rs(7, menus ? 1u : 0u), rs(25, 5), rs(24, 0), rs(27, 1), rs(19, 5),
		rs(20, 6);
	line("frame");
	ui_run(n);
	if (menus) {
		call(g_dev, D_SetRenderTarget, 2, g_bb, g_bbz);
		call(g_dev, D_SetTexture, 2, 0, g_menus);
		tss(0, 1, 2);
		tss(0, 2, 2);
		tss(0, 4, 2);
		tss(0, 5, 2);
		rs(27, 0);
		rs(7, 0);
		rs(15, 1);
		rs(25, 5);
		rs(24, 0);
		quad(0, 0, g_vw, 480, 1.0f, 0x80808080u);
	}
#if defined(NUI_GX_TEST)
	d3d8_set_state_touch(NULL);
#endif
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
	line("present");
}

/*
 *  every case of the blend switch, both enables, both BLENDOP flags, and a draw
 *  of the game's after each (the restores)
 */
static void every_blend(void)
{
	char what[64];
	const uint32_t o = g_obj[0];

	wr32(o + 0x4c, g_rec[0]);
	obj_vertices(o, 1);
	for (uint32_t i = 0; i < 2 * 2 * 4 * 4 * 4; ++i) {
		const uint32_t f = i >> 7, en = (i >> 6) & 1, a = (i >> 4) & 3;
		const uint32_t b = (i >> 2) & 3, c = i & 3;

		wr8(g_W + 0x913, (uint8_t)f);
		snprintf(what, sizeof(what), "blend %u %u %u %u %u", f, en, a,
			 b, c);
		sprite(o, en, a, b, c, what);
		if (c == 3) {
			quad(5, 5, 9, 9, 0.0f, 0xffffffffu);
			line("after");
		}
	}
	wr8(g_W + 0x913, 0);
	call(g_dev, D_Present, 4, 0, 0, 0, 0);
	line("present");
}

int main(int argc, char **argv)
{
	g_quick = argc > 1 && !strcmp(argv[1], "quick");
	if (!gwin_init()) {
		printf("cannot reserve the guest window\n");
		return 1;
	}
	/* the image's pages: the globals and constants the functions read */
	if (!gwin_reserve(0x10000000u, 0x00700000u) ||
	    !gwin_commit(0x10000000u, 0x00700000u)) {
		printf("cannot commit the image's pages\n");
		return 1;
	}
	gt_init();
	rt_set_native_handler(thunk_dispatch);
#if defined(NUI_GX_TEST)
	if (wl_mem_init(NULL) != WL_OK) {
		printf("wl_mem_init failed\n");
		return 1;
	}
#endif
	d3d8_init();
	d3d8_setup();
	static const struct {
		uint32_t a, bits;
	} k[] = { { FFXI_UIPKT_K_ZERO, 0x00000000u },
		  { FFXI_UIPKT_K_ONE, 0x3f800000u },
		  { FFXI_UIPKT_K_HALF, 0x3f000000u },
		  { FFXI_UIPKT_K_MHALF, 0xbf000000u },
		  { FFXI_UIPKT_K_16, 0x41800000u },
		  { FFXI_UIPKT_K_64TH, 0x3c800000u },
		  { FFXI_UIPKT_K_128TH, 0x3c000000u } };
	for (unsigned int i = 0; i < ARRAY_SIZE(k); ++i)
		wr32(k[i].a + RD, k[i].bits);
	wr8(FFXI_UIPKT_ERR + RD, 0xc3);
	g_out = galloc(16);
	uint32_t arg = 220;
	uint32_t d3d =
		guest_call(thunk_for("d3d8.dll", "Direct3DCreate8"), 1, &arg);
	uint32_t pp = galloc(52);
#if defined(NUI_GX_TEST)
	const uint32_t v[13] = { (uint32_t)xi_wii_view_w(),
				 480,
				 22,
				 1,
				 0,
				 1,
				 0,
				 1,
				 1,
				 75,
				 0,
				 0,
				 0 };
#else
	const uint32_t v[13] = { 640, 480, 22, 1, 0, 1, 0, 1, 1, 75, 0, 0, 0 };
#endif
	for (int i = 0; i < 13; ++i)
		wr32(pp + 4u * (uint32_t)i, v[i]);
	if (!call(d3d, 15 /* CreateDevice */, 6, 0, 1, 0, 0x40, pp, g_out))
		g_dev = rd32(g_out);
	if (!g_dev) {
		printf("CreateDevice failed\n");
		return 1;
	}
#if defined(NUI_GX_TEST)
	{
		static WlGxSoftConfig soft;

		if (!gfx_gx_nui_device()) {
			printf("the GX back end did not start\n");
			return 1;
		}
		wl_host_gx_direct_reset();
		wl_gxsoft_attach(&soft);
		wl_host_gx_direct_hook(prim_hook, NULL);
	}
#endif
	call(g_dev, D_GetRenderTarget, 1, g_out);
	g_bb = rd32(g_out);
	call(g_dev, D_GetDepthStencilSurface, 1, g_out);
	g_bbz = rd32(g_out);
	call(g_dev, D_CreateTexture, 7, 512, 512, 1, 1, 21, 0, g_out);
	g_world = rd32(g_out);
	call(g_world, T_GetSurfaceLevel, 2, 0, g_out);
	g_world_s = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, 512, 512, 75, 0, g_out);
	g_world_z = rd32(g_out);
#if defined(NUI_GX_TEST)
	/*
	 *  (16:9: the menus 680 x 384, the window's shape as on the console:
	 *  host64.c wide_registry)
	 */
	const uint32_t menus_w = xi_wii_wide() ? XI_WIDE_MENU_W : 512;
#else
	const uint32_t menus_w = 512;
#endif
	g_mw = (float)menus_w;
	g_vw = (float)v[0];
	call(g_dev, D_CreateTexture, 7, menus_w, 384, 1, 1, 21, 0, g_out);
	g_menus = rd32(g_out);
	call(g_menus, T_GetSurfaceLevel, 2, 0, g_out);
	g_menus_s = rd32(g_out);
	call(g_dev, D_CreateDepthStencilSurface, 5, menus_w, 384, 75, 0, g_out);
	g_menus_z = rd32(g_out);
#if defined(NUI_GX_TEST)
	/*
	 * (DXT1, DXT3, DXT5 and a tall DXT3, as the interface's own: a linear
	 * format's coordinates are texels, which the native way leaves to
	 * today's; their blocks filled, so that a texture bound wrong shows in
	 * the picture)
	 */
	static const uint32_t fmts[3] = { 0x31545844u, 0x33545844u,
					  0x35545844u };
	for (int i = 0; i < 3; ++i) {
		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, fmts[i],
		     1 /* MANAGED */, g_out);
		g_tex[i] = rd32(g_out);
	}
	call(g_dev, D_CreateTexture, 7, 256, 2048, 1, 0, 0x33545844u, 1, g_out);
	g_tall = rd32(g_out);
	for (int i = 0; i < 4; ++i) {
		const uint32_t t = i < 3 ? g_tex[i] : g_tall, lr = galloc(8);
		const uint32_t bytes =
			i < 3 ? (i == 0 ? 64u * 64u / 2u : 64u * 64u) :
				256u * 2048u;
		call(t, 16 /* LockRect */, 4, 0, lr, 0, 0);
		const uint32_t bits = rd32(lr + 4);

		for (uint32_t k = 0; bits && k < bytes; k += 4)
			wr32(bits + k, rng());
		call(t, 17 /* UnlockRect */, 1, 0);
	}
#else
	for (int i = 0; i < 3; ++i) {
		call(g_dev, D_CreateTexture, 7, 64, 64, 1, 0, 21,
		     1 /* MANAGED */, g_out);
		g_tex[i] = rd32(g_out);
	}
	call(g_dev, D_CreateTexture, 7, 256, 2048, 1, 0, 21, 1, g_out);
	g_tall = rd32(g_out);
#endif
	call(g_dev, D_CreateTexture, 7, 64, 64, 1, 1, 21, 0, g_out),
		g_rtt = rd32(g_out);
	call(g_dev, D_CreateStateBlock, 2, 1 /* ALL */, g_out);
	g_block = rd32(g_out);
	g_vb = galloc(4 * 28);
	/*
	 *  the wrapper the functions reach through 0x1045781c: +0xc the device,
	 *  +0x828 the two-pass flag, +0x913 BLENDOP's
	 */
	g_W = galloc(0xa00);
	wr32(g_W + 0xc, g_dev);
	wr32(K_DEV + RD, g_W);
	wr32(0x1047cb20u + RD, galloc(16)); /* (the lookups' manager) */
	wr32(0x10457898u + RD, galloc(16)); /* (f_1000ca00's second object) */
	for (int i = 0; i < N_REC; ++i) {
		g_rec[i] = galloc(0x50);
		rec_set(g_rec[i], i < 3 ? g_tex[i] : pick_tex());
	}
	for (int i = 0; i < N_OBJ; ++i) {
		g_obj[i] = galloc(0xd0);
		static const char name[] = "MenuFrame";

		for (uint32_t c = 0; c < sizeof(name); ++c)
			wr8(g_obj[i] + 0x32 + c, (uint8_t)name[c]);
		wr32(g_obj[i] + 0x4c, g_rec[i % N_REC]);
		obj_vertices(g_obj[i], 1);
		obj_shape(g_obj[i]);
	}
	for (int i = 0; i < N_GLYPH; ++i)
		g_glyph[i] = galloc(0x70);
	g_gpos = galloc(8);
	for (int i = 0; i < N_SCALED; ++i)
		g_scaled[i] = galloc(0x80);
	g_stack = galloc(0x10000) + 0xff00u;
	g_name = galloc(64);
	(void)g_name;
	const char *e;
#if defined(UIPKT_MUTATE)
	e = getenv("UIPKT_MUT");
	if (e)
		uipkt_mut = atoi(e);
#endif
	e = getenv("UIPKT_D3DMUT");
	if (e)
		d3d8_ui_test_mutation((uint32_t)atoi(e));
	uipkt_setup();
	line("start");

	every_blend();
	const int frames = g_quick ? 24 : 80;

	for (int f = 0; f < frames; ++f) {
		/*
		 *  (some frames re-randomize the records: tall textures, render
		 *  targets' textures, missing ones)
		 */
		if (f % 7 == 3)
			for (int i = 3; i < N_REC; ++i)
				rec_set(g_rec[i], pick_tex());
		frame(f % 3 == 1, 40 + (int)rn(40));
	}
	struct D3d8UiPktStats ks;

	d3d8_ui_pkt_stats(&ks);
	printf("T dry compared %u different %u key fast %u compared %u wrong %u native %u game %u draws %u lines %d\n",
	       uipkt_dry_calls(), uipkt_dry_bad(), ks.fast, ks.full,
	       ks.key_wrong, uipkt_native_calls(), uipkt_game_calls(), g_draws,
	       g_line);
#if defined(NUI_GX_TEST)
	struct NuiStats ns;

	nui_stats(&ns);
	printf("N native %llu fb segment %llu shader %llu rhw %llu depth %llu texture %llu half %llu recipe %llu guard %llu probe %llu segments %llu recipes %llu refused %llu last %llu hits %llu textures %llu held %llu inset %llu dry %llu different %llu\n",
	       (unsigned long long)ns.quads,
	       (unsigned long long)ns.fb[NUI_FB_SEGMENT],
	       (unsigned long long)ns.fb[NUI_FB_SHADER],
	       (unsigned long long)ns.fb[NUI_FB_RHW],
	       (unsigned long long)ns.fb[NUI_FB_DEPTH],
	       (unsigned long long)ns.fb[NUI_FB_TEXTURE],
	       (unsigned long long)ns.fb[NUI_FB_HALF],
	       (unsigned long long)ns.fb[NUI_FB_RECIPE],
	       (unsigned long long)ns.fb[NUI_FB_GUARD],
	       (unsigned long long)ns.fb[NUI_FB_PROBE],
	       (unsigned long long)ns.segments, (unsigned long long)ns.recipes,
	       (unsigned long long)ns.recipes_refused,
	       (unsigned long long)ns.recipe_last,
	       (unsigned long long)ns.recipe_hits,
	       (unsigned long long)ns.textures, (unsigned long long)ns.tex_held,
	       (unsigned long long)ns.inset,
	       (unsigned long long)ns.dry_compared,
	       (unsigned long long)ns.dry_different);
#endif
	(void)g_scratch_apart;
	return 0;
}
