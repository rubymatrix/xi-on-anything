/* The native GX state owner. */
#include "gx_native.h"

#if defined(GXN_BUILT)
#include <stdlib.h>
#include <string.h>

struct GxnShadow g_gxn;
static struct GxnStats g_st;

/*
 * the programs sealed so far, by identity (a small table: tens a run; full, a
 * new id each, the TEV then sent at each change)
 */
enum { PROGRAMS = 64 };
static struct {
	WlTevProgram p[PROGRAMS];
	uint32_t n, next;
} g_prog;

void gxn_recipe_seal(struct GxnRecipe *r)
{
	for (uint32_t i = 0; i < g_prog.n; ++i)
		if (!memcmp(&g_prog.p[i], &r->tev, sizeof(r->tev))) {
			r->tev_id = i + 1;
			g_st.sealed++;
			return;
		}
	if (g_prog.n < PROGRAMS) {
		g_prog.p[g_prog.n] = r->tev;
		r->tev_id = ++g_prog.n;
	} else
		/* (never equal to another's: sent at every change) */
		r->tev_id = PROGRAMS + 1 + (g_prog.next++ & 0x0FFFFFFFu);
	g_st.sealed++;
	g_st.programs = g_prog.n;
}

void gxn_unknown(void)
{
	g_gxn.recipe = NULL;
	g_gxn.tev_id = 0;
	g_gxn.view_id = 0;
	g_gxn.px_known = 0;
	g_gxn.layout_known = 0;
	memset(g_gxn.map_tag, 0, sizeof(g_gxn.map_tag));
	g_st.unknowns++;
}

void gxn_apply(const struct GxnRecipe *r)
{
	g_st.applies++;
	if (r == g_gxn.recipe) {
		g_st.held++; /* (the PS2's CONT: the same state as the last) */
		return;
	}
	if (!r->tev_id || r->tev_id != g_gxn.tev_id) {
		wl_tev_apply_unchecked_ex(&r->tev, WL_TEV_APPLY_CHANGES);
		g_gxn.tev_id = r->tev_id;
		g_st.tev_sends++;
	}
	const struct GxnPixel *p = &r->px;
	struct GxnPixel *h = &g_gxn.px;
	const int k = g_gxn.px_known;

	if (!k || memcmp(p, h, sizeof(*p))) {
		if (!k || p->ztest != h->ztest || p->zfunc != h->zfunc ||
		    p->zwrite != h->zwrite)
			wl_gx_direct_zmode(p->ztest != 0, (WlGxCompare)p->zfunc,
					   p->zwrite != 0);
		if (!k || p->zearly != h->zearly)
			wl_gx_direct_zcompare_early(p->zearly != 0);
		if (!k || p->acomp != h->acomp || p->aref != h->aref)
			wl_gx_direct_alpha_compare((WlGxCompare)p->acomp,
						   p->aref);
		if (!k || p->bmode != h->bmode || p->bsrc != h->bsrc ||
		    p->bdst != h->bdst || p->blogic != h->blogic)
			wl_gx_direct_blend_ex((WlGxBlendMode)p->bmode,
					      (WlGxBlendFactor)p->bsrc,
					      (WlGxBlendFactor)p->bdst,
					      (WlGxLogicOp)p->blogic);
		if (!k || p->cupd != h->cupd || p->aupd != h->aupd)
			wl_gx_direct_color_update(p->cupd != 0, p->aupd != 0);
		if (!k || p->cull != h->cull)
			wl_gx_direct_cull((WlGxCull)p->cull);
		if (!k || p->dither != h->dither)
			wl_gx_direct_dither(p->dither != 0);
		*h = *p, g_gxn.px_known = 1;
		g_st.px_sends++;
	}
	if (!g_gxn.layout_known ||
	    memcmp(&r->layout, &g_gxn.layout, sizeof(r->layout))) {
		wl_gx_direct_layout(&r->layout);
		g_gxn.layout = r->layout;
		g_gxn.layout_known = 1;
		g_st.layout_sends++;
	}
	g_gxn.recipe = r;
}

uint32_t gxn_view_id(void)
{
	static uint32_t n;

	return ++n ? n : ++n;
}

void gxn_view(const struct GxnView *v)
{
	if (v->id && v->id == g_gxn.view_id)
		return;
	wl_gx_direct_position_matrix(
		v->pos_identity ? NULL : (const float (*)[4])v->pos);
	wl_gx_direct_projection((const float (*)[4])v->proj, v->ortho != 0);
	wl_gx_direct_viewport(v->vp[0], v->vp[1], v->vp[2], v->vp[3]);
	wl_gx_direct_scissor(v->sc[0], v->sc[1], v->sc[2], v->sc[3]);
	for (unsigned int n = 0; v->tg_reset && n < 8; ++n)
		if (v->tg_reset & (1u << n))
			wl_gx_direct_texgen(n, WL_GX_DIRECT_TG_TEXCOORD, NULL);
	g_gxn.view_id = v->id;
	g_st.views++;
}

void gxn_map_note(unsigned int map, uint64_t tag)
{
	if (map < 8)
		g_gxn.map_tag[map] = tag;
	g_st.map_binds++;
}

void gxn_stats(struct GxnStats *out)
{
	*out = g_st;
}

/* --- the recipe cache */
struct GxnCache {
	uint32_t key_bytes, value_bytes, slots, count;
	uint8_t *used;
	uint8_t *keys;
	uint8_t *values; /* (gxn_cache_new's: a value a slot) */
	/*
	 * (gxn_cache_new_lazy's) each slot's value index, the chunks of `chunk`
	 * values (allocated as the values made need them)
	 */
	uint16_t *vix;
	uint8_t **chunks;
	uint32_t chunk, nchunks, held;
	uint64_t refused;
	int (*room)(uint32_t bytes);
};

struct GxnCache *gxn_cache_new(uint32_t key_bytes, uint32_t value_bytes,
			       uint32_t slots)
{
	if (!key_bytes || key_bytes > 64 || (key_bytes & 3u) || !slots ||
	    (slots & (slots - 1u)))
		return NULL;
	struct GxnCache *c = (struct GxnCache *)calloc(1, sizeof(*c));

	if (!c)
		return NULL;
	c->key_bytes = key_bytes, c->value_bytes = (value_bytes + 31u) & ~31u,
	c->slots = slots;
	c->used = (uint8_t *)calloc(slots, 1);
	c->keys = (uint8_t *)calloc(slots, key_bytes);
	c->values = (uint8_t *)calloc(slots, c->value_bytes);
	if (!c->used || !c->keys || !c->values) {
		free(c->used);
		free(c->keys);
		free(c->values);
		free(c);
		return NULL;
	}
	c->held = (uint32_t)sizeof(*c) +
		  slots * (1u + key_bytes + c->value_bytes);
	return c;
}

struct GxnCache *gxn_cache_new_lazy(uint32_t key_bytes, uint32_t value_bytes,
				    uint32_t slots, uint32_t chunk,
				    int (*room)(uint32_t bytes))
{
	if (!key_bytes || key_bytes > 64 || (key_bytes & 3u) || !slots ||
	    (slots & (slots - 1u)) || slots > 65536u || !chunk)
		return NULL;
	struct GxnCache *c = (struct GxnCache *)calloc(1, sizeof(*c));

	if (!c)
		return NULL;
	c->key_bytes = key_bytes, c->value_bytes = (value_bytes + 31u) & ~31u,
	c->slots = slots;
	c->chunk = chunk;
	c->room = room;
	/*
	 * (an add empties the cache at 3/4 of its slots: never more values than
	 * that)
	 */
	c->nchunks = (slots * 3u / 4u + chunk) / chunk;
	c->used = (uint8_t *)calloc(slots, 1);
	c->keys = (uint8_t *)calloc(slots, key_bytes);
	c->vix = (uint16_t *)calloc(slots, sizeof(*c->vix));
	c->chunks = (uint8_t **)calloc(c->nchunks, sizeof(*c->chunks));
	if (!c->used || !c->keys || !c->vix || !c->chunks) {
		free(c->used), free(c->keys), free(c->vix), free(c->chunks),
			free(c);
		return NULL;
	}
	c->held = (uint32_t)sizeof(*c) +
		  slots * (1u + key_bytes + (uint32_t)sizeof(*c->vix)) +
		  c->nchunks * (uint32_t)sizeof(*c->chunks);
	return c;
}

static inline uint8_t *value_at(const struct GxnCache *c, uint32_t i)
{
	if (c->values)
		return c->values + (size_t)i * c->value_bytes;
	const uint32_t v = c->vix[i];

	return c->chunks[v / c->chunk] +
	       (size_t)(v % c->chunk) * c->value_bytes;
}

static uint32_t key_hash(const struct GxnCache *c, const void *key)
{
	const uint32_t *w = (const uint32_t *)key;
	uint32_t h = 2166136261u;

	for (uint32_t i = 0; i < c->key_bytes / 4u; ++i)
		h = (h ^ w[i]) * 16777619u;
	return h ^ (h >> 15);
}

void *gxn_cache_find(struct GxnCache *c, const void *key)
{
	for (uint32_t i = key_hash(c, key) & (c->slots - 1u), n = 0;
	     n < c->slots && c->used[i]; i = (i + 1u) & (c->slots - 1u), ++n)
		if (!memcmp(c->keys + (size_t)i * c->key_bytes, key,
			    c->key_bytes))
			return value_at(c, i);
	return NULL;
}

uint32_t gxn_cache_need(const struct GxnCache *c)
{
	if (!c || c->values)
		return 0;
	/* (the value index the next add takes) */
	const uint32_t v = c->count * 4u >= c->slots * 3u ? 0u : c->count;

	return c->chunks[v / c->chunk] ? 0u : c->chunk * c->value_bytes;
}

void *gxn_cache_add(struct GxnCache *c, const void *key, int *emptied)
{
	*emptied = 0;
	const int full = c->count * 4u >= c->slots * 3u;

	if (!c->values) {
		/*
		 * (the value's chunk first: refused or not had, nothing
		 * changed)
		 */
		const uint32_t v = full ? 0u : c->count, ci = v / c->chunk;

		if (!c->chunks[ci]) {
			const uint32_t bytes = c->chunk * c->value_bytes;

			if (!c->room || c->room(bytes))
				c->chunks[ci] = (uint8_t *)malloc(bytes);
			if (!c->chunks[ci]) {
				c->refused++;
				return NULL;
			}
			c->held += bytes;
		}
	}
	if (full) {
		memset(c->used, 0, c->slots);
		c->count = 0;
		*emptied = 1;
	}
	uint32_t i = key_hash(c, key) & (c->slots - 1u);

	while (c->used[i])
		i = (i + 1u) & (c->slots - 1u);
	c->used[i] = 1;
	if (c->vix)
		c->vix[i] = (uint16_t)c->count;
	c->count++;
	memcpy(c->keys + (size_t)i * c->key_bytes, key, c->key_bytes);
	void *v = value_at(c, i);

	memset(v, 0, c->value_bytes);
	return v;
}

uint32_t gxn_cache_bytes(const struct GxnCache *c, uint32_t *chunks,
			 uint64_t *refused)
{
	uint32_t n = 0;

	for (uint32_t i = 0; c && c->chunks && i < c->nchunks; ++i)
		n += c->chunks[i] != NULL;
	if (chunks)
		*chunks = n;
	if (refused)
		*refused = c ? c->refused : 0;
	return c ? c->held : 0;
}

void gxn_cache_trim(struct GxnCache *c)
{
	if (!c || c->values)
		return;
	memset(c->used, 0, c->slots);
	c->count = 0;
	for (uint32_t i = 0; i < c->nchunks; ++i)
		if (c->chunks[i])
			free(c->chunks[i]),
				c->chunks[i] = NULL,
				c->held -= c->chunk * c->value_bytes;
}

uint32_t gxn_cache_count(const struct GxnCache *c)
{
	return c ? c->count : 0;
}
#endif
