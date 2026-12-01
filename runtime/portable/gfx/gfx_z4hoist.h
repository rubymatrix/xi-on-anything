/*
 * bit 1, the hoist: what d3d8.c (the device's state, the hoisted key) and the
 * back end (gfx_gx.c, gfx_gx_zone4.h: the records) both read, with no device
 * library in it, so that d3d8.c and a host test can include it. Z4's key's
 * hash, the light set's key (zone4_lskey: the lights' values in the camera's
 * space, the ambient, the material, and how the vertex key reads them), the
 * part of a packet that a Z4 record's key decides (struct Z4Head: the vertex,
 * fragment, blend and depth keys), and the S-index, the hoisted key's table to
 * the packet key of the record it names.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "gfx.h"

/*
 * the key's hash: two 32-bit lanes over the words given (a tail of bytes
 * zero-padded to a word)
 */
struct Z4Hash {
	uint32_t a, b;
};

static inline void z4h_put(struct Z4Hash *h, const void *p, size_t n)
{
	const uint8_t *q = (const uint8_t *)p;
	uint32_t a = h->a, b = h->b;

	for (; n >= 4; n -= 4, q += 4) {
		uint32_t w;

		memcpy(&w, q, 4);
		a = (a ^ w) * 0x9E3779B1u;
		a ^= a >> 15;
		b = (b + w) * 0x85EBCA6Bu;
		b = (b << 13) | (b >> 19);
	}
	if (n) {
		uint32_t w = 0;

		memcpy(&w, q, n);
		a = (a ^ w) * 0x9E3779B1u;
		a ^= a >> 15;
		b = (b + w) * 0x85EBCA6Bu;
		b = (b << 13) | (b >> 19);
	}
	h->a = a;
	h->b = b;
}
static inline void z4h_u32(struct Z4Hash *h, uint32_t v)
{
	z4h_put(h, &v, 4);
}
static inline void z4h_ptr(struct Z4Hash *h, const void *p)
{
	uintptr_t v = (uintptr_t)p;

	z4h_put(h, &v, sizeof(v));
}
static inline uint64_t z4h_done(const struct Z4Hash *h)
{
	return (uint64_t)h->a << 32 | h->b;
}

/*
 * the light set: the lights' values in the camera's space, the ambient, the
 * material (and what of the vertex key says how they are read); 0 for a draw
 * not lit. From a GfxDraw's vs flags, light types and lights, u.ambient, the
 * material and its power (u.params[0]): the packet's or the hoist's (d3d8.c
 * fills the same fields from the device's state)
 */
static inline uint64_t zone4_lskey(const GfxDraw *d)
{
	const GfxVsKey *k = &d->vs;

	if (!(k->lighting && !k->rhw))
		return 0;
	struct Z4Hash h = { 0x2545F491u, 0x9E3779B9u };
	const uint8_t flags[8] = { k->normalize,    k->localviewer,
				   k->specular,	    k->src_diffuse,
				   k->src_specular, k->src_ambient,
				   k->src_emissive, k->nlights };
	z4h_put(&h, flags, 8);
	z4h_put(&h, d->u.ambient, 16);
	z4h_put(&h, d->u.mat_d, 16), z4h_put(&h, d->u.mat_a, 16),
		z4h_put(&h, d->u.mat_s, 16), z4h_put(&h, d->u.mat_e, 16);
	z4h_put(&h, &d->u.params[0], 4);
	const uint32_t nl = k->nlights > GFX_NLIGHTS ? GFX_NLIGHTS : k->nlights;

	z4h_put(&h, k->light_type, nl);
	for (uint32_t i = 0; i < nl; ++i)
		z4h_put(&h, &d->u.light[i], sizeof(d->u.light[i]));
	const uint64_t v = z4h_done(&h);

	return v ? v : 1;
}

/*
 * the part of a packet that a Z4 record's key decides, and that the hoist does
 * not build: the vertex key, the fragment key, the blend and the depth state.
 * Kept with the record (struct Z4Entry), copied into the hoist's partial packet
 * at a hit
 */
struct Z4Head {
	GfxVsKey vs;
	GfxFsKey fs;
	GfxPipeKey pipe;
	GfxDepthKey depth;
};

static inline void z4_head_of(struct Z4Head *h, const GfxDraw *d)
{
	h->vs = d->vs;
	h->fs = d->fs;
	h->pipe = d->pipe;
	h->depth = d->depth;
}
static inline void z4_head_to(GfxDraw *d, const struct Z4Head *h)
{
	d->vs = h->vs;
	d->fs = h->fs;
	d->pipe = h->pipe;
	d->depth = h->depth;
}

/*
 * the records' heads by their number: each head met is kept once in a table
 * (the heap's, made at the first use; its bytes the record's), a record holding
 * its head's number; a hit gives the partial packet its head from the table
 * (lines the frame keeps warm, not the record's cold copy) and not at all where
 * the packet holds that number's head already. What the front writes into the
 * packet's head after it, the lights' count and their kinds (fill_lights,
 * zq_lights), is given again from the table at every hit, so that the packet's
 * head is the record's in every field, as z4_head_to leaves it. A table out of
 * room gives Z4_HEAD_NONE: that record's head is copied from the record as
 * before
 */
enum {
	Z4_HEADS_CAP = 128,
	/*
	 * (open addressing a quarter full at most: a probe always ends at an
	 * empty slot)
	 */
	Z4_HEADS_IDX = 512,
	Z4_HEAD_NONE = 0xFFFFu
};
struct Z4Heads {
	struct Z4Head h[Z4_HEADS_CAP + 1]; /* h[1..n] (0: no number) */
	uint32_t hv[Z4_HEADS_CAP + 1];
	uint16_t idx[Z4_HEADS_IDX];
	uint32_t n;
};
static inline uint32_t z4_head_hash(const struct Z4Head *h)
{
	struct Z4Hash x = { 0x3C6EF372u, 0xA54FF53Au };

	z4h_put(&x, h, sizeof(*h));
	return x.a ^ (x.b * 0x9E3779B1u);
}
/*
 * the head's number: the table's head of the same bytes, else a new one;
 * Z4_HEAD_NONE when the table is full
 */
static inline uint32_t z4_heads_id(struct Z4Heads *t, const struct Z4Head *h)
{
	const uint32_t v = z4_head_hash(h);
	uint32_t i = v & (Z4_HEADS_IDX - 1);

	for (; t->idx[i]; i = (i + 1) & (Z4_HEADS_IDX - 1)) {
		const uint32_t id = t->idx[i];

		if (t->hv[id] == v && !memcmp(&t->h[id], h, sizeof(*h)))
			return id;
	}
	if (t->n >= Z4_HEADS_CAP)
		return Z4_HEAD_NONE;
	const uint32_t id = ++t->n;

	memcpy(&t->h[id], h, sizeof(*h));
	t->hv[id] = v;
	t->idx[i] = (uint16_t)id;
	return id;
}
/*
 * (zpktfast) the lever's value to its items: any odd value every item (2..64,
 * 126), else the bits it names
 */
static inline uint32_t z4_zpktfast_items(uint32_t v)
{
	return (v & 1u) ? 126u : v & 126u;
}
/*
 * the packet whose head is the table's head `id` but for the lights' count and
 * kinds (pkt NULL: none)
 */
struct Z4HeadHeld {
	const GfxDraw *pkt;
	uint32_t id;
};
/*
 * the table emptied where every record holding a number was given up (struct
 * Zone4.flushes moved since `seen`: zone4_flush dropped every record, a switch,
 * a zone's change, the device's programs made new): the numbers start again,
 * the packet holds none of them. A record made after the flush is numbered at
 * its first hit, after this step: no live record keeps a number of before. 1
 * where emptied
 */
static inline int z4_heads_sync(struct Z4Heads *t, struct Z4HeadHeld *held,
				uint32_t *seen, uint32_t flushes)
{
	if (*seen == flushes)
		return 0;
	*seen = flushes;
	held->pkt = NULL;
	if (!t || !t->n)
		return 0;
	t->n = 0;
	memset(t->idx, 0, sizeof(t->idx));
	return 1;
}
/*
 * the head `id` given to the packet d: 1 the packet held it (its lights' count
 * and kinds given again), 0 copied. mut (tests): 1 the lights' count and kinds
 * not given again
 */
static inline int z4_head_give(GfxDraw *d, const struct Z4Heads *t, uint32_t id,
			       struct Z4HeadHeld *held, unsigned int mut)
{
	const struct Z4Head *h = &t->h[id];

	if (held->pkt == d && held->id == id) {
		if (!(mut & 1u))
			d->vs.nlights = h->vs.nlights,
			memcpy(d->vs.light_type, h->vs.light_type,
			       sizeof(d->vs.light_type));
		return 1;
	}
	z4_head_to(d, h);
	held->pkt = d;
	held->id = id;
	return 0;
}
/* whether the packet's head is the head h in every field (the dry check's) */
static inline int z4_head_same(const GfxDraw *d, const struct Z4Head *h)
{
	return !memcmp(&d->vs, &h->vs, sizeof(h->vs)) &&
	       !memcmp(&d->fs, &h->fs, sizeof(h->fs)) &&
	       !memcmp(&d->pipe, &h->pipe, sizeof(h->pipe)) &&
	       !memcmp(&d->depth, &h->depth, sizeof(h->depth));
}

/*
 * the S-index: the hoisted key (d3d8.c's, of the device's state without a
 * packet) to the packet key of the record it names, and the signature of the
 * textures' contents at the binding (the record's key holds their identity; the
 * S-key cannot, it is made before the textures are read). Direct mapped: a
 * colliding binding replaces, a lookup that finds another key finds nothing. 0
 * in skey: empty.
 */
struct Z4SSlot {
	uint64_t skey, pkey, tsig;
};

enum {
	Z4_SSLOTS = 2048 /* (two ways each: a key's slot and its neighbour) */
};

struct Z4SIndex {
	struct Z4SSlot slot[Z4_SSLOTS];
	uint32_t flip;
};

/* the slot of skey, or NULL */
static inline const struct Z4SSlot *z4s_find(const struct Z4SIndex *s,
					     uint64_t skey)
{
	const uint32_t i = (uint32_t)skey & (Z4_SSLOTS - 1);

	if (!skey)
		return NULL;
	if (s->slot[i].skey == skey)
		return &s->slot[i];
	if (s->slot[i ^ 1u].skey == skey)
		return &s->slot[i ^ 1u];
	return NULL;
}

/*
 * the slot a binding of skey is made in: its own, an empty one, else one of the
 * two (alternately) given up
 */
static inline struct Z4SSlot *z4s_place(struct Z4SIndex *s, uint64_t skey)
{
	const uint32_t i = (uint32_t)skey & (Z4_SSLOTS - 1);

	if (s->slot[i].skey == skey)
		return &s->slot[i];
	if (s->slot[i ^ 1u].skey == skey)
		return &s->slot[i ^ 1u];
	if (!s->slot[i].skey)
		return &s->slot[i];
	if (!s->slot[i ^ 1u].skey)
		return &s->slot[i ^ 1u];
	return &s->slot[(i ^ (s->flip++ & 1u))];
}
