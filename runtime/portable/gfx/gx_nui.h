/*
 * The interface drawn natively into GX. host/uipkt.c's sprite and glyph
 * writers send their quads straight to GX through gx_native.h, one stream a
 * frame like the PS2's packet. FFXI_GX_NATIVE_UI=1 turns it on (off by
 * default); =2 also compares one quad in FFXI_GX_NATIVE_UI_DRY_N with the
 * device's own recipe.
 * - The writers' states are stored here and settled into d3d8.c's State at
 *   its next entry from elsewhere.
 * - A segment runs from the first native quad to that entry; d3d8.c opens
 *   and closes it.
 * - A recipe per material key is made once through gfx_gx.c and the device,
 *   and cached.
 * Quads the native way does not take (NUI_FB_*) are drawn the usual way.
 */
#pragma once

#include <stdint.h>

/* the writers' fields, in this order */
enum {
	NUI_RS19, /* SRCBLEND */
	NUI_RS20, /* DESTBLEND */
	NUI_RS24, /* ALPHAREF */
	NUI_RS27, /* ALPHABLENDENABLE */
	NUI_RS171, /* BLENDOP */
	NUI_COP0, /* stage 0's COLOROP (1) */
	NUI_ADDRU, /* ADDRESSU (13) */
	NUI_ADDRV, /* ADDRESSV (14) */
	NUI_MAG, /* MAGFILTER (16) */
	NUI_MIN, /* MINFILTER (17) */
	NUI_TEX0, /* stage 0's texture */
	NUI_VS, /* the vertex shader */
	NUI_FIELDS
};
struct NuiShadow {
	uint32_t v[NUI_FIELDS];
	/*
	 * bit f: field f stored by a native writer since the last settle
	 * (State's value is not the writers')
	 */
	uint32_t owed;
	/* the fields hold State's as of the period's start (loaded) */
	uint32_t live;
};

/* why a quad went today's way (the ledger) */
enum {
	/*
	 * the segment could not open (d3d8.c's refusals: a capture, a trace, a
	 * stencil, the scene, a fade...)
	 */
	NUI_FB_SEGMENT,
	NUI_FB_SHADER, /* not FVF 0x144 */
	NUI_FB_RHW, /* its four rhw not one (drawn in perspective) */
	NUI_FB_DEPTH, /* a z the depth guard watches (not 0) */
	/*
	 * a texture the native way does not take (a render target's, wider than
	 * 1024, a pack's, linear, a cube)
	 */
	NUI_FB_TEXTURE,
	NUI_FB_HALF, /* a tall texture's v across both halves */
	/*
	 * the device's derivation refused the material (a fog table, a program
	 * the words are not made for...)
	 */
	NUI_FB_RECIPE,
	/* a guard's first trips (their log lines: the old path writes them) */
	NUI_FB_GUARD,
	NUI_FB_PROBE, /* the sky's depth (draw_up's probe mark) */
	NUI_FB_N
};

struct NuiStats {
	uint64_t quads, segments, recipes, recipe_hits, recipe_last,
		recipes_refused, textures, tex_held, settles, settled_fields;
	uint64_t fb[NUI_FB_N];
	uint64_t base_new, cache_emptied, inset, trips_alpha0, trips_destalpha;
	uint64_t dry_compared, dry_different; /* FFXI_GX_NATIVE_UI=2's */
};

#if defined(FFXI_WII) && defined(__has_include)
#if __has_include("wl/platform/gx_direct.h")
#define NUI_BUILT 1
#endif
#endif

#if defined(NUI_BUILT)
extern struct NuiShadow g_nui_sh;
/*
 * FFXI_GX_NATIVE_UI (the lever nui): read at boot (uipkt_setup) and set by the
 * lever, at a frame's edge
 */
extern int g_nui_on;

/* --- uipkt.c's native instance */
/*
 * a period's first store: the fields loaded from d3d8.c's State (0: not now,
 * the stores d3d8.c's own)
 */
int nui_begin(void);
/* (a store made as ever: d3d8_ui_rs, _tss, _vs) */
void nui_set_old(unsigned int f, uint32_t v);
static inline void nui_set(unsigned int f, uint32_t v)
{
	if (__builtin_expect(!g_nui_sh.live, 0) && !nui_begin()) {
		nui_set_old(f, v);
		return;
	}
	g_nui_sh.v[f] = v;
	g_nui_sh.owed |= 1u << f;
}
/*
 * stage 0's texture (a last reference's release settled at once, as d3d8.c's
 * zone deferral does)
 */
void nui_tex(uint32_t iface);
/* DrawPrimitiveUP(TRIANGLESTRIP, 2, data, 28) natively, or today's way */
void nui_draw(uint32_t data);
void nui_stats(struct NuiStats *out);
int nui_set_switch(int on); /* the lever's: 0 or 1 from the next frame */
int nui_get_switch(void);
/*
 * uipkt_setup's: FFXI_GX_NATIVE_UI read, the cache made, d3d8.c's pre-hook
 * armed when on
 */
void nui_init(void);
/* uipkt_frame's, once a frame: the [nui] line every 600 frames */
void nui_frame(void);

/*
 * --- gfx_gx.c's side (the back end and its device): untyped here, d3d8.c
 * includes no device header
 */
struct GfxDraw;
/*
 * the back end's beliefs (L) and the device's above the platform's shadows
 * forgotten
 */
void gfx_gx_nui_leave(void);
/*
 * the material of the draw d3d8.c built from State (its stage 0 texture's half:
 * 0, 1, -1 the whole) made by the device: out a WlD3d8NuiRecipe; 0 made, else
 * why not (the device's, or 200+ the back end's)
 */
unsigned int gfx_gx_nui_recipe(const struct GfxDraw *d, int half, void *out);
/* (gx_nui.c's: d3d8.c's close, the segment's books given first) */
void nui_closed(void);
#endif
