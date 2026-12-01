/*
 * The native GX state owner: subsystems that replace Direct3D 8 on the Wii
 * draw through this, never through d3d8.c's State or the device.
 * - A recipe (struct GxnRecipe): a prebuilt TEV program, pixel engine and
 *   vertex layout. gxn_apply sends only what differs from the shadow, through
 *   the platform's shadowed setters, so other writers stay correct.
 * - A view (struct GxnView): projection, position matrix, viewport and
 *   scissor, sent when its identity changes.
 * - The maps: which texture each holds, bound only when it changes.
 * - The handoff: gxn_unknown forgets the shadow after another writer drew.
 * - A recipe cache (struct GxnCache) by fixed-size key, emptied whole when
 *   full.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("wl/platform/gx_direct.h")
#define GXN_BUILT 1
#endif
#endif

#if defined(GXN_BUILT)
#include "wl/platform/gx_direct.h"
#include "wl/platform/tev.h"
#include "xbox/d3d8/device/device.h"

/*
 * the pixel engine's state a recipe sets (wl_gx_direct_zmode.. _dither's
 * arguments)
 */
struct GxnPixel {
	/* zmode (test, WlGxCompare, write), zcompare_early */
	uint8_t ztest, zfunc, zwrite, zearly;
	uint8_t acomp, aref; /* alpha_compare (WlGxCompare, reference) */
	/* blend_ex (WlGxBlendMode, WlGxBlendFactor x2, WlGxLogicOp) */
	uint8_t bmode, bsrc, bdst, blogic;
	/* color_update (colour, alpha), cull (WlGxCull), dither */
	uint8_t cupd, aupd, cull, dither;
};

struct GxnRecipe {
	WlTevProgram tev;
	struct GxnPixel px;
	WlGxDirectLayout layout;
	/* gxn_recipe_seal's: the same program, the same id (0: not sealed) */
	uint32_t tev_id;
};

struct GxnView {
	float proj[4][4];
	float pos[3][4]; /* (pos_identity: unread) */
	float vp[4]; /* viewport x, y, width, height */
	uint32_t sc[4]; /* scissor x, y, width, height */
	uint8_t ortho, pos_identity;
	/*
	 * coordinates whose texgen to put back to the identity (their own
	 * coordinate) at the view's send
	 */
	uint8_t tg_reset;
	/* the caller's: a new one for each view made (gxn_view_id) */
	uint32_t id;
};

struct GxnStats {
	uint64_t applies, held, tev_sends, px_sends, layout_sends, views,
		unknowns, map_binds, map_held, sealed, programs;
};

/*
 * the recipe's program interned (its tev_id), after its maker filled it: two
 * recipes with the same program share the id, and an apply between them sends
 * no TEV
 */
void gxn_recipe_seal(struct GxnRecipe *r);
/*
 * GX's state not known: the next apply, view and bind send whole (the crossing
 * in; a cache emptied)
 */
void gxn_unknown(void);
/*
 * what of the recipe differs from what the shadow holds, sent; the shadow the
 * recipe's
 */
void gxn_apply(const struct GxnRecipe *r);
/* a new view's identity (never 0) */
uint32_t gxn_view_id(void);
/* the view, sent when its identity is not the shadow's */
void gxn_view(const struct GxnView *v);
/*
 * the map holds the texture the caller tags `tag` (0: never), bound by the
 * caller's cache since the shadow was last known
 */
static inline int gxn_map_held(unsigned int map, uint64_t tag);
void gxn_map_note(unsigned int map, uint64_t tag);
void gxn_stats(struct GxnStats *out);

/*
 * the recipe cache: keys of key_bytes (a multiple of 4, at most 64), values of
 * value_bytes (the caller's), `slots` (a power of 2)
 */
struct GxnCache;
struct GxnCache *gxn_cache_new(uint32_t key_bytes, uint32_t value_bytes,
			       uint32_t slots);
void *gxn_cache_find(struct GxnCache *c, const void *key);
/*
 * room for the key's value (zeroed), the caller to make it once; the cache
 * emptied first when it is full (a forget of every value: *emptied set; the
 * caller forgets what it held of them, gxn_unknown at least)
 */
void *gxn_cache_add(struct GxnCache *c, const void *key, int *emptied);
uint32_t gxn_cache_count(const struct GxnCache *c);
/*
 * a cache whose values are held densely in chunks of `chunk` values, each
 * allocated at the add that first needs it (memory as the values made, not the
 * slots): the slots' keys and indices made at once (slots x (key_bytes + 3)).
 * room (or NULL) is asked before a chunk is allocated: 0 refuses it, and the
 * add then returns NULL with nothing changed (the caller's draw the old way).
 * An emptied cache keeps its chunks for the values made after it
 */
struct GxnCache *gxn_cache_new_lazy(uint32_t key_bytes, uint32_t value_bytes,
				    uint32_t slots, uint32_t chunk,
				    int (*room)(uint32_t bytes));
/*
 * the bytes the next add would allocate (0: it fits what the cache holds;
 * always 0 for gxn_cache_new's)
 */
uint32_t gxn_cache_need(const struct GxnCache *c);
/*
 * the bytes the cache holds of the heap (its tables and chunks), the chunks
 * held, the adds a chunk refused or failed
 */
uint32_t gxn_cache_bytes(const struct GxnCache *c, uint32_t *chunks,
			 uint64_t *refused);
/*
 * a lazy cache's chunks given back: every value forgotten (the caller's
 * gxn_unknown and what it held of them, as at an empty)
 */
void gxn_cache_trim(struct GxnCache *c);

/* the shadow (gxn_map_held's inline read) */
struct GxnShadow {
	/* the recipe last applied whole, NULL: unknown */
	const struct GxnRecipe *recipe;
	uint32_t tev_id, view_id; /* 0: unknown */
	int px_known, layout_known;
	struct GxnPixel px;
	WlGxDirectLayout layout;
	uint64_t map_tag[8];
};
extern struct GxnShadow g_gxn;
static inline int gxn_map_held(unsigned int map, uint64_t tag)
{
	return map < 8 && tag && g_gxn.map_tag[map] == tag;
}
#endif

/* gfx_gx.c's side of the native interface */
struct WlD3d8Device *gfx_gx_nui_device(void);
int gfx_gx_nui_view(const uint32_t vp[6], int32_t zbias,
		    struct WlD3d8NuiView *out);
void *gfx_gx_nui_texture(void *gpu, int half, const uint32_t sampler[5],
			 uint8_t *kind, int *refused);
int gfx_gx_nui_half(const void *gpu);
