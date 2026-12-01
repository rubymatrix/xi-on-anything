/*
 * The interface drawn natively into GX. A native quad, from host/uipkt.c's GX
 * instance of the writers: its fields' key to a recipe (made once by the
 * device), the recipe and the view through the native state owner
 * (gx_native.h), stage 0's texture through the device's cache, its four
 * vertices' words into the FIFO as the upwriter writes them. d3d8.c's State is
 * read once a period (the fields' load) and written once (the settle at its
 * next entry), never per quad.
 */
#include "gx_nui.h"

#if defined(NUI_BUILT)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8.h"
#include "gx_native.h"
#include "hitclock_probe.h"
#include "runtime.h"
#include "xbox/d3d8/device/device.h"

struct NuiShadow g_nui_sh;
int g_nui_on;

/*
 * tools/build_wii.py nui-test's mutations (NUI_MUTATE, NUI_MUT=n): each must be
 * caught
 */
#if defined(NUI_MUTATE)
int nui_mut_get(void);
int nui_mut_get(void)
{
	static int m = -1;

	if (m < 0)
		m = getenv("NUI_MUT") ? atoi(getenv("NUI_MUT")) : 0;
	return m;
}
#define MUT(n) (nui_mut_get() == (n))
#else
#define MUT(n) ((void)(n), 0)
#endif

/*
 * a recipe's key: the inherited state's identity, the writers' fields a recipe
 * reads, stage 0's texture's kind
 */
struct NuiKey {
	uint32_t base;
	uint32_t v[NUI_MIN + 1]; /* NUI_RS19.. NUI_MIN */
	uint32_t kind;
};

struct NuiRec {
	struct GxnRecipe gx;
	uint8_t ok; /* 0: the device refused it (today's way for this key) */
	/* stage 0's texture bound to map 0, its alpha map to map 4 */
	uint8_t bind, bind_alpha;
	uint8_t tex; /* the words carry stage 0's coordinates */
	uint8_t destalpha, alpha0, alpha0_guard;
	uint32_t alpha0_key;
	float su, sv;
};

static struct {
	int want; /* the switch for the next frame (-1: not read yet) */
	/*
	 * FFXI_GX_NATIVE_UI=2: every dry_every-th native quad's recipe made
	 * again by the device and compared with the kept one
	 */
	int dry;
	uint32_t dry_every, dry_tick;
	uint64_t dry_compared, dry_different;
	int open; /* the segment (d3d8.c's books and targets, the view sent) */
	struct GxnCache *cache;
	struct NuiKey last_key;
	struct NuiRec *last;
	struct D3d8NuiSeg seg;
	WlD3d8NuiView view;
	struct GxnView gv;
	/*
	 * the game's viewport into the target's (gfx_gx.c's copy's), made at
	 * the open; its half the quad's
	 */
	WlD3d8UpMap map;
	/*
	 * stage 0's texture: d3d8.c's object resolved (tex_known), the device's
	 * entry for it, its half and sampler (entry_tag)
	 */
	uint32_t tex_iface;
	int tex_known;
	struct D3d8NuiTex tex;
	void *entry;
	uint8_t kind;
	int entry_ok;
	uint64_t entry_tag;
	/* the segment's books (d3d8.c's at its close: nui_closed) */
	uint32_t quads, alpha0, destalpha;
	uint32_t frames;
	struct NuiStats st, st0;
} g_nu = { .want = -1 };

void nui_init(void)
{
	if (g_nu.want >= 0)
		return;
	const char *e = getenv("FFXI_GX_NATIVE_UI");

	g_nu.want = !e || !*e || e[0] == '1' || e[0] == '2';
	g_nu.dry = e && e[0] == '2';
	const char *n = getenv("FFXI_GX_NATIVE_UI_DRY_N");

	g_nu.dry_every = n && atoi(n) > 0 ? (uint32_t)atoi(n) : 1u;
	g_nu.cache = gxn_cache_new(sizeof(struct NuiKey), sizeof(struct NuiRec),
				   512);
	if (!g_nu.cache)
		g_nu.want = 0;
	d3d8_nui_link(&g_nui_sh);
	g_nui_on = g_nu.want;
	if (g_nui_on)
		d3d8_nui_arm();
	if (g_nu.want)
		rt_log("[nui] the interface natively into GX (FFXI_GX_NATIVE_UI=%c)%s\n",
		       g_nu.dry ? '2' : '1',
		       g_nu.dry ?
			       "; the dry check: a kept recipe against the device's made again, one native quad in FFXI_GX_NATIVE_UI_DRY_N" :
			       "");
}

int nui_set_switch(int on)
{
	nui_init();
	if (!g_nu.cache)
		return -1;
	g_nu.want = on != 0;
	if (g_nu.want)
		d3d8_nui_arm();
	else
		/*
		 * (today's writers from now: what the GX instance owes settled
		 * first)
		 */
		d3d8_nui_close();
	g_nui_on = g_nu.want;
	return 0;
}
int nui_get_switch(void)
{
	return g_nu.want > 0;
}

int nui_begin(void)
{
	nui_init();
	return d3d8_nui_load(&g_nui_sh);
}

void nui_set_old(unsigned int f, uint32_t v)
{
	static const uint8_t rsi[5] = { 19, 20, 24, 27, 171 },
			     tssi[5] = { 1, 13, 14, 16, 17 };
	if (f <= NUI_RS171)
		d3d8_ui_rs(rsi[f], v);
	else if (f <= NUI_MIN)
		d3d8_ui_tss(0, tssi[f - NUI_COP0], v);
	else if (f == NUI_TEX0)
		d3d8_ui_tex(0, v);
	else
		d3d8_ui_vs(v);
}

void nui_tex(uint32_t iface)
{
	if (!g_nui_sh.live && !nui_begin()) {
		d3d8_ui_tex(0, iface);
		return;
	}
	if (!(g_nui_sh.owed & (1u << NUI_TEX0)) &&
	    iface != g_nui_sh.v[NUI_TEX0] && d3d8_nui_tex_last_ref()) {
		/*
		 * (State's texture's release would be its last: made now, where
		 * the setters' sequence destroys it; the period closed)
		 */
		d3d8_ui_tex(0, iface);
		return;
	}
	g_nui_sh.v[NUI_TEX0] = iface;
	g_nui_sh.owed |= 1u << NUI_TEX0;
}

/* d3d8.c's nui_close: the segment's books given to it, the segment over */
void nui_closed(void)
{
	if (!g_nu.open)
		return;
	d3d8_nui_books(g_nu.quads, g_nu.alpha0, g_nu.destalpha);
	g_nu.st.quads += g_nu.quads, g_nu.st.trips_alpha0 += g_nu.alpha0,
		g_nu.st.trips_destalpha += g_nu.destalpha;
	g_nu.quads = g_nu.alpha0 = g_nu.destalpha = 0;
	g_nu.open = 0;
}

static int nui_open(void)
{
	if (!d3d8_nui_open(&g_nu.seg))
		return 0;
	/*
	 * (d3d8.c's segment: its close, nui_closed, even where the view below
	 * refuses)
	 */
	g_nu.open = 1;
	if (!gfx_gx_nui_view(g_nu.seg.vp, g_nu.seg.zbias, &g_nu.view))
		return 0;
	gxn_unknown(); /* (the crossing in: what GX holds is the old path's) */
	struct GxnView *v = &g_nu.gv;

	memcpy(v->proj, g_nu.view.proj, sizeof(v->proj));
	memcpy(v->vp, g_nu.view.vp, sizeof(v->vp));
	memcpy(v->sc, g_nu.view.sc, sizeof(v->sc));
	v->ortho = 1, v->pos_identity = 1, v->tg_reset = g_nu.view.tg_reset,
	v->id = gxn_view_id();
	const float uw = g_nu.seg.u_vp[2], uh = g_nu.seg.u_vp[3];

	g_nu.map.ox = (float)g_nu.seg.vp[0] + (MUT(4) ? 0.5f : 0.0f),
	g_nu.map.oy = (float)g_nu.seg.vp[1];
	g_nu.map.ux = g_nu.seg.u_vp[0];
	g_nu.map.uy = g_nu.seg.u_vp[1];
	g_nu.map.sx = uw > 0 ? (float)g_nu.seg.vp[2] / uw : 1,
	g_nu.map.sy = uh > 0 ? (float)g_nu.seg.vp[3] / uh : 1;
	g_nu.tex_known = 0;
	g_nu.entry_ok = 0;
	g_nu.st.segments++;
	return 1;
}

/*
 * the recipe of a key not seen: the device's derivation from State settled
 * (d3d8.c d3d8_nui_recipe), kept (a refusal too)
 */
static struct NuiRec *nui_make(const struct NuiKey *k, int half)
{
	int emptied = 0;
	struct NuiRec *r =
		(struct NuiRec *)gxn_cache_add(g_nu.cache, k, &emptied);
	if (emptied) {
		gxn_unknown();
		g_nu.st.cache_emptied++;
	}
	WlD3d8NuiRecipe dr;
	struct D3d8NuiFlags f;

	memset(&f, 0, sizeof(f));
	const unsigned int why = d3d8_nui_recipe(half, &f, &dr);
	/*
	 * (the making bound stage 0's texture as combine binds it, and gave the
	 * device its stage states: looked up and bound again)
	 */
	gxn_map_note(0, 0);
	gxn_map_note(4, 0);
	g_nu.entry_ok = 0;
	if (why || (dr.tex_kind && dr.tex_kind != k->kind)) {
		r->ok = 0;
		g_nu.st.recipes_refused++;
		return r;
	}
	struct GxnRecipe *g = &r->gx;

	g->tev = dr.tev;
	g->px.ztest = dr.r.ztest, g->px.zfunc = dr.r.zfunc,
	g->px.zwrite = dr.r.zwrite, g->px.zearly = dr.r.zearly;
	g->px.acomp = dr.r.acomp;
	g->px.aref = dr.r.aref;
	g->px.bmode = dr.r.bmode, g->px.bsrc = dr.r.bsrc,
	g->px.bdst = dr.r.bdst, g->px.blogic = dr.r.blogic;
	if (MUT(2)) {
		g->px.bsrc = dr.r.bdst;
		g->px.bdst = dr.r.bsrc;
	}
	g->px.cupd = dr.r.cupd, g->px.aupd = dr.r.aupd, g->px.cull = dr.r.cull,
	g->px.dither = dr.r.dither;
	memset(&g->layout, 0, sizeof(g->layout));
	g->layout.colors = dr.colors;
	g->layout.texcoords = dr.texcoords;
	gxn_recipe_seal(g);
	r->ok = 1;
	r->bind = dr.bind & 1u, r->bind_alpha = dr.bind_alpha & 1u,
	r->tex = dr.texcoords & 1u;
	r->su = dr.scale[0];
	r->sv = dr.scale[1];
	r->destalpha = f.destalpha, r->alpha0 = f.alpha0,
	r->alpha0_guard = f.alpha0_guard, r->alpha0_key = f.alpha0_key;
	g_nu.st.recipes++;
	return r;
}

static float f32(uint32_t a)
{
	const uint32_t u = rd32(a);
	float f;

	memcpy(&f, &u, 4);
	return f;
}

/*
 * (FFXI_GX_NATIVE_UI=2) the kept recipe against the device's made again from
 * State settled now: the key's whole (a state a recipe reads and the key leaves
 * out shows here); the texture looked up and bound again after it, as after a
 * recipe's making
 */
static void nui_dry(const struct NuiRec *r, const struct NuiKey *k, int half)
{
	WlD3d8NuiRecipe dr;
	struct D3d8NuiFlags f;

	memset(&f, 0, sizeof(f));
	const unsigned int why = d3d8_nui_recipe(half, &f, &dr);

	gxn_map_note(0, 0);
	gxn_map_note(4, 0);
	g_nu.entry_ok = 0;
	g_nu.dry_compared++;
	const char *what =
		why ? "refused now" :
		memcmp(&dr.tev, &r->gx.tev, sizeof(dr.tev)) ?
		      "the TEV program" :
		dr.r.ztest != r->gx.px.ztest || dr.r.zfunc != r->gx.px.zfunc ||
				dr.r.zwrite != r->gx.px.zwrite ||
				dr.r.zearly != r->gx.px.zearly ?
		      "the depth" :
		dr.r.acomp != r->gx.px.acomp || dr.r.aref != r->gx.px.aref ?
		      "the alpha test" :
		dr.r.bmode != r->gx.px.bmode || dr.r.bsrc != r->gx.px.bsrc ||
				dr.r.bdst != r->gx.px.bdst ||
				dr.r.blogic != r->gx.px.blogic ?
		      "the blend" :
		dr.r.cupd != r->gx.px.cupd || dr.r.aupd != r->gx.px.aupd ||
				dr.r.cull != r->gx.px.cull ||
				dr.r.dither != r->gx.px.dither ?
		      "the raster" :
		dr.colors != r->gx.layout.colors ||
				dr.texcoords != r->gx.layout.texcoords ?
		      "the layout" :
		(dr.bind & 1u) != r->bind ||
				(dr.bind_alpha & 1u) != r->bind_alpha ?
		      "the binds" :
		dr.scale[0] != r->su || dr.scale[1] != r->sv ?
		      "the coordinates' scale" :
		(dr.tex_kind && dr.tex_kind != k->kind) ? "the texture's kind" :
		f.destalpha != r->destalpha || f.alpha0 != r->alpha0 ||
				f.alpha0_guard != r->alpha0_guard ||
				(f.alpha0 && f.alpha0_key != r->alpha0_key) ?
							  "the guards" :
							  NULL;
	if (what && g_nu.dry_different++ < 8)
		rt_log("[nui] dry: a kept recipe is not the device's made again (%s): base %u, fields %x %x %x %x %x / %x %x %x %x %x, kind %u\n",
		       what, k->base, k->v[0], k->v[1], k->v[2], k->v[3],
		       k->v[4], k->v[5], k->v[6], k->v[7], k->v[8], k->v[9],
		       k->kind);
}

/* -1: drawn natively; else why today's way (NUI_FB_*) */
static int nui_quad(uint32_t data)
{
	struct NuiShadow *sh = &g_nui_sh;

	if (!sh->live && !nui_begin())
		return NUI_FB_SEGMENT;
	const uint32_t *v = sh->v;

	if (v[NUI_VS] != 0x144u)
		return NUI_FB_SHADER;
	const uint32_t rhw = rd32(data + 12);

	if (rd32(data + 28 + 12) != rhw || rd32(data + 56 + 12) != rhw ||
	    rd32(data + 84 + 12) != rhw)
		return NUI_FB_RHW;
	if (rd32(data + 8) == 0x3f7ffffeu)
		return NUI_FB_PROBE; /* (draw_up's mark of the sky's depth) */
	if (!g_nu.open) {
		HC_BEGIN(WL_HC_UIIN);
		const int ok = nui_open();

		HC_END(WL_HC_UIIN);
		if (!ok)
			return NUI_FB_SEGMENT;
	}
	if (g_nu.seg.zwatch)
		for (uint32_t k = 0; k < 4; ++k)
			if (f32(data + 28 * k + 8) != 0.0f)
				return NUI_FB_DEPTH;
	/*
	 * stage 0's texture: d3d8.c's object (once a segment and a change), its
	 * tall half, the device's entry for it and the sampler
	 */
	const uint32_t iface = v[NUI_TEX0];

	if (!g_nu.tex_known || iface != g_nu.tex_iface) {
		g_nu.tex_known = 0;
		g_nu.entry_ok = 0;
		if (!d3d8_nui_texture(iface, &g_nu.tex))
			return NUI_FB_TEXTURE;
		g_nu.tex_iface = iface;
		g_nu.tex_known = 1;
		/* (drawn in halves: v into the half's, the map's) */
		g_nu.tex.halves = (uint8_t)gfx_gx_nui_half(g_nu.tex.gpu);
		g_nu.st.textures++;
	}
	int half = -1;

	if (g_nu.tex.tall && v[NUI_COP0] != 1) {
		float lo = 1e30f, hi = -1e30f;

		for (uint32_t k = 0; k < 4; ++k) {
			const float t = f32(data + 28 * k + 24);

			lo = t < lo ? t : lo;
			hi = t > hi ? t : hi;
		}
		half = hi <= 0.5f + 1e-4f ? 0 : lo >= 0.5f - 1e-4f ? 1 : -1;
		if (half < 0)
			return NUI_FB_HALF;
	}
	const uint32_t au = v[NUI_ADDRU], av = v[NUI_ADDRV], mg = v[NUI_MAG],
		       mn = v[NUI_MIN];
	const uint32_t samp[5] = {
		g_nu.tex.gpu ? (au & 255u ? au & 255u : 1u) : 1u,
		g_nu.tex.gpu ? (av & 255u ? av & 255u : 1u) : 1u,
		g_nu.tex.gpu ? ((mg & 255u) > 2 ? 2u :
				mg & 255u	? mg & 255u :
						  1u) :
			       1u,
		g_nu.tex.gpu ? ((mn & 255u) > 2 ? 2u :
				mn & 255u	? mn & 255u :
						  1u) :
			       1u,
		0u
	};
	const uint64_t tag = ((uint64_t)(uintptr_t)g_nu.tex.gpu << 16) ^
			     (uint64_t)(half + 1) ^ (uint64_t)samp[0] << 2 ^
			     (uint64_t)samp[1] << 5 ^ (uint64_t)samp[2] << 8 ^
			     (uint64_t)samp[3] << 11;
	if (!g_nu.entry_ok || tag != g_nu.entry_tag) {
		int refused = 0;

		g_nu.entry = gfx_gx_nui_texture(g_nu.tex.gpu, half, samp,
						&g_nu.kind, &refused);
		if (refused)
			return NUI_FB_TEXTURE;
		g_nu.entry_tag = tag;
		g_nu.entry_ok = 1;
	} else
		g_nu.st.tex_held++;
	/* the recipe */
	struct NuiKey key;

	key.base = MUT(5) ? 0u : g_nu.seg.base_id;
	memcpy(key.v, v, sizeof(key.v));
	key.kind = g_nu.kind;
	struct NuiRec *r = g_nu.last;

	if (r && !memcmp(&key, &g_nu.last_key, sizeof(key)))
		g_nu.st.recipe_last++;
	else
		r = (struct NuiRec *)gxn_cache_find(g_nu.cache, &key);
	if (r && r != g_nu.last) {
		g_nu.st.recipe_hits++;
		g_nu.last = r;
		g_nu.last_key = key;
	} else if (!r) {
		HC_BEGIN(WL_HC_UIREC);
		r = nui_make(&key, half);
		HC_END(WL_HC_UIREC);
		g_nu.last = r;
		g_nu.last_key = key;
		if (r->ok && !g_nu.entry_ok) {
			int refused = 0;

			g_nu.entry = gfx_gx_nui_texture(
				g_nu.tex.gpu, half, samp, &g_nu.kind, &refused);
			if (refused || g_nu.kind != key.kind)
				return NUI_FB_TEXTURE;
			g_nu.entry_tag = tag;
			g_nu.entry_ok = 1;
		}
	}
	if (!r->ok)
		return NUI_FB_RECIPE;
	if (__builtin_expect(g_nu.dry, 0) &&
	    ++g_nu.dry_tick >= g_nu.dry_every) {
		g_nu.dry_tick = 0;
		nui_dry(r, &key, half);
		if (!g_nu.entry_ok) {
			int refused = 0;

			g_nu.entry = gfx_gx_nui_texture(
				g_nu.tex.gpu, half, samp, &g_nu.kind, &refused);
			if (refused || g_nu.kind != key.kind)
				return NUI_FB_TEXTURE;
			g_nu.entry_tag = tag;
			g_nu.entry_ok = 1;
		}
	}
	/*
	 * the menus' guards (ui_draw's): an alpha-0 trip is today's (its
	 * diagnostics and its hold, ui_draw's own: about 6 a frame in the
	 * crowd), a DESTALPHA one counted and given to d3d8.c at the segment's
	 * close
	 */
	if (r->alpha0 && r->alpha0_guard && g_nu.seg.alpha0_guard)
		return NUI_FB_GUARD;
	g_nu.destalpha += r->destalpha && g_nu.seg.dest_guard;
	/* GX: the view, the recipe, the texture, the words */
	gxn_view(&g_nu.gv);
	gxn_apply(&r->gx);
	WlD3d8Device *dev = gfx_gx_nui_device();

	if (g_nu.entry && (r->bind | r->bind_alpha)) {
		const uint64_t btag = g_nu.entry_tag ^
				      (uint64_t)(r->bind | r->bind_alpha << 1)
					      << 60;
		if (!gxn_map_held(0, btag) && !(MUT(3) && g_gxn.map_tag[0])) {
			wl_d3d8_nui_bind(dev, g_nu.entry, r->bind,
					 r->bind_alpha);
			gxn_map_note(0, btag);
		} else
			g_nu.st.tex_held++;
	}
	uint32_t src = data;

	if (g_nu.seg.inset && iface && (mg == 1u))
		src = d3d8_nui_inset(data, g_nu.tex.width, g_nu.tex.height);
	g_nu.map.half = g_nu.tex.halves ? half : -1;
	wl_d3d8_nui_quad(GUEST_PTR(src), &g_nu.map, g_nu.view.zscale,
			 g_nu.view.bias, r->tex, r->su, r->sv);
	g_nu.quads++;
	HC_DRAWN();
	return -1;
}

void nui_draw(uint32_t data)
{
	HC_HIT_BEGIN(WL_HC_KIND_UI);
	const int fb = nui_quad(data);

	if (fb >= 0) {
		g_nu.st.fb[fb]++;
		d3d8_nui_fallback(data);
	}
	HC_HIT_END(WL_HC_KIND_UI);
}

void nui_stats(struct NuiStats *out)
{
	*out = g_nu.st;
	out->dry_compared = g_nu.dry_compared;
	out->dry_different = g_nu.dry_different;
	out->quads += g_nu.quads;
	struct D3d8NuiStatsDc dc;

	d3d8_nui_stats(&dc);
	out->inset = dc.inset, out->settles = dc.settles,
	out->settled_fields = dc.settled_fields, out->base_new = dc.base_new;
}

void nui_frame(void)
{
	if (!g_nui_on || ++g_nu.frames % 600u)
		return;
	struct NuiStats s = g_nu.st, p = g_nu.st0;
	struct D3d8NuiStatsDc dc;

	d3d8_nui_stats(&dc);
	struct GxnStats gx;

	gxn_stats(&gx);
	uint64_t fb = 0;

	for (int i = 0; i < NUI_FB_N; ++i)
		fb += s.fb[i] - p.fb[i];
	rt_log("[nui] 600 frames: quads %.1f a frame natively, %.1f today's way (segment %llu, shader %llu, rhw %llu, depth %llu, texture %llu, half %llu, recipe %llu, guard %llu, probe %llu); segments %.1f a frame (d3d8.c refused %llu); recipes %u kept (made %llu, refused %llu; the last again %llu, found %llu); textures %llu, held %llu; settles %llu (%llu fields); inset %llu; guards' trips alpha-0 %llu, destalpha %llu; GX: applies %llu (held %llu), TEV %llu, pixel %llu, layout %llu, views %llu, binds %llu, programs %llu; dry compared %llu, different %llu\n",
	       (double)(s.quads - p.quads) / 600.0, (double)fb / 600.0,
	       (unsigned long long)(s.fb[NUI_FB_SEGMENT] -
				    p.fb[NUI_FB_SEGMENT]),
	       (unsigned long long)(s.fb[NUI_FB_SHADER] - p.fb[NUI_FB_SHADER]),
	       (unsigned long long)(s.fb[NUI_FB_RHW] - p.fb[NUI_FB_RHW]),
	       (unsigned long long)(s.fb[NUI_FB_DEPTH] - p.fb[NUI_FB_DEPTH]),
	       (unsigned long long)(s.fb[NUI_FB_TEXTURE] -
				    p.fb[NUI_FB_TEXTURE]),
	       (unsigned long long)(s.fb[NUI_FB_HALF] - p.fb[NUI_FB_HALF]),
	       (unsigned long long)(s.fb[NUI_FB_RECIPE] - p.fb[NUI_FB_RECIPE]),
	       (unsigned long long)(s.fb[NUI_FB_GUARD] - p.fb[NUI_FB_GUARD]),
	       (unsigned long long)(s.fb[NUI_FB_PROBE] - p.fb[NUI_FB_PROBE]),
	       (double)(s.segments - p.segments) / 600.0,
	       (unsigned long long)dc.refused, gxn_cache_count(g_nu.cache),
	       (unsigned long long)s.recipes,
	       (unsigned long long)s.recipes_refused,
	       (unsigned long long)s.recipe_last,
	       (unsigned long long)s.recipe_hits,
	       (unsigned long long)s.textures, (unsigned long long)s.tex_held,
	       (unsigned long long)dc.settles,
	       (unsigned long long)dc.settled_fields,
	       (unsigned long long)dc.inset, (unsigned long long)s.trips_alpha0,
	       (unsigned long long)s.trips_destalpha,
	       (unsigned long long)gx.applies, (unsigned long long)gx.held,
	       (unsigned long long)gx.tev_sends,
	       (unsigned long long)gx.px_sends,
	       (unsigned long long)gx.layout_sends,
	       (unsigned long long)gx.views, (unsigned long long)gx.map_binds,
	       (unsigned long long)gx.programs,
	       (unsigned long long)g_nu.dry_compared,
	       (unsigned long long)g_nu.dry_different);
	g_nu.st0 = s;
}
#endif
