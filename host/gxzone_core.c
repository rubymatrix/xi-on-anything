/* The zone's own cache. */
#include "gxzone_core.h"

#include <stdlib.h>
#include <string.h>

#include "guest.h"

static uint32_t key_hash(uint32_t vb, uint32_t first, uint32_t count,
			 uint32_t prim)
{
	uint32_t h = vb * 2654435761u ^ first * 2246822519u ^
		     count * 3266489917u ^ prim * 668265263u;
	return (h ^ h >> 15) & (GXZ_BUCKETS - 1);
}

static uint32_t buf_hash(uint32_t vb)
{
	return (vb >> 3) * 2654435761u >> 22 & (GXZ_BUFS - 1);
}

void gxz_init(struct GxzCache *c, uint32_t cap_bytes, uint32_t build_bytes,
	      void (*release)(void *list))
{
	memset(c, 0, sizeof(*c));
	c->cap_bytes = cap_bytes;
	c->build_bytes = build_bytes;
	c->release = release;
}

uint32_t gxz_vertices(uint32_t prim, uint32_t count)
{
	return !count ? 0 : prim == 4 ? 3 * count : prim == 5 ? count + 2 : 0;
}

static struct GxzBuf *buf_find(const struct GxzCache *c, uint32_t vb)
{
	struct GxzBuf *b = c->bufs[buf_hash(vb)];

	while (b && b->vb != vb)
		b = b->next;
	return b;
}

int gxz_dynamic(const struct GxzCache *c, uint32_t vb)
{
	const struct GxzBuf *b = buf_find(c, vb);

	return b && b->dynamic;
}

static void lru_unlink(struct GxzCache *c, struct GxzEntry *e)
{
	if (e->older)
		e->older->newer = e->newer;
	else
		c->oldest = e->newer;
	if (e->newer)
		e->newer->older = e->older;
	else
		c->newest = e->older;
	e->older = e->newer = NULL;
}

static void lru_newest(struct GxzCache *c, struct GxzEntry *e)
{
	e->older = c->newest;
	e->newer = NULL;
	if (c->newest)
		c->newest->newer = e;
	else
		c->oldest = e;
	c->newest = e;
}

/*
 * told of each entry dropped, before its memory is freed: the records kept of
 * it end (gfx_gx.c)
 */
void (*gxz_drop_hook)(const void *entry);

static uint32_t entry_bytes(const struct GxzEntry *e)
{
	return (uint32_t)sizeof(*e) + e->held + e->nc_bytes;
}

/*
 * e out of the cache: its bucket, its buffer's chain, the order; its list
 * released (the back end frees it once the GPU is past it), its memory freed
 * (nothing the GPU reads)
 */
static void drop(struct GxzCache *c, struct GxzEntry *e, int unlink_buf)
{
	struct GxzEntry **pp =
		&c->bucket[key_hash(e->vb, e->first, e->count, e->prim)];
	while (*pp && *pp != e)
		pp = &(*pp)->next;
	if (*pp)
		*pp = e->next;
	if (unlink_buf) {
		struct GxzBuf *b = buf_find(c, e->vb);

		if (b) {
			struct GxzEntry **vp = &b->entries;

			while (*vp && *vp != e)
				vp = &(*vp)->vnext;
			if (*vp)
				*vp = e->vnext;
		}
	}
	lru_unlink(c, e);
	if (e->list) {
		if (c->release)
			c->release(e->list);
		c->released_lists++;
	}
	c->bytes -= entry_bytes(e);
	c->vbytes -= e->n * GXZ_STRIDE;
	c->nc_bytes -= e->nc_bytes;
	c->n--;
	c->gen++;
	if (gxz_drop_hook)
		gxz_drop_hook(e);
	/*
	 * (brightvtx: read by the device only within a begin, never by the GPU)
	 */
	free(e->nc);
	free(e);
}

/*
 * room for `bytes` more under the cap, giving up the least recently drawn
 * (never one drawn this frame or the last)
 */
static int room(struct GxzCache *c, uint32_t bytes)
{
	while (c->bytes + bytes > c->cap_bytes && c->oldest &&
	       c->oldest->last_frame + 1 < c->frame) {
		drop(c, c->oldest, 1);
		c->evicted++;
	}
	return c->bytes + bytes <= c->cap_bytes;
}

int gxz_can_take(const struct GxzCache *c, uint32_t budget)
{
	/*
	 * (a first build of the frame is taken whatever its size: one larger
	 * than the budget is made at all)
	 */
	return !c->built_bytes || c->built_bytes + budget <= c->build_bytes;
}

int gxz_may_room(const struct GxzCache *c, uint32_t bytes)
{
	/*
	 * (the order is the least recently drawn first: none older may be given
	 * up when the oldest may not)
	 */
	return c->bytes + bytes <= c->cap_bytes ||
	       (c->oldest && c->oldest->last_frame + 1 < c->frame);
}

int gxz_take(struct GxzCache *c, uint32_t room_bytes, uint32_t budget)
{
	if (budget && !gxz_can_take(c, budget))
		return 0;
	if (!room(c, room_bytes))
		return 0;
	c->built_bytes += budget;
	return 1;
}

static uint32_t fnv(uint32_t h, uint32_t w)
{
	for (int k = 0; k < 4; ++k)
		h = (h ^ (w >> (8 * k) & 0xffu)) * 16777619u;
	return h;
}

uint32_t gxz_hash_now(const struct GxzEntry *e)
{
	uint32_t h = 2166136261u, a = e->mem + e->first * GXZ_STRIDE;

	for (uint32_t i = 0; i < e->n * (GXZ_STRIDE / 4); ++i)
		h = fnv(h, rd32(a + 4 * i));
	return h;
}

/* the box, colour 0's range and the hash, from the guest's bytes */
static void scan(struct GxzEntry *e)
{
	uint32_t a = e->mem + e->first * GXZ_STRIDE, h = 2166136261u;
	float lo[3] = { 1e30f, 1e30f, 1e30f },
	      hi[3] = { -1e30f, -1e30f, -1e30f };
	uint32_t clo[3] = { 255, 255, 255 }, chi[3] = { 0, 0, 0 };

	for (uint32_t v = 0; v < e->n; ++v, a += GXZ_STRIDE) {
		for (int k = 0; k < 3; ++k) {
			float p = rdf32(a + 4 * k);

			lo[k] = p < lo[k] ? p : lo[k];
			hi[k] = p > hi[k] ? p : hi[k];
		}
		uint32_t col = rd32(a + 24); /* (a D3DCOLOR: 0xAARRGGBB) */

		for (int k = 0; k < 3; ++k) {
			uint32_t b = col >> (16 - 8 * k) & 0xffu;

			clo[k] = b < clo[k] ? b : clo[k];
			chi[k] = b > chi[k] ? b : chi[k];
		}
		for (int k = 0; k < GXZ_STRIDE / 4; ++k)
			h = fnv(h, rd32(a + 4 * k));
	}
	memcpy(e->box, lo, sizeof(lo));
	memcpy(e->box + 3, hi, sizeof(hi));
	for (int k = 0; k < 3; ++k)
		e->crange[k] = (float)clo[k] * (1.0f / 255.0f),
		e->crange[3 + k] = (float)chi[k] * (1.0f / 255.0f);
	e->hash = h;
}

struct GxzEntry *gxz_get(struct GxzCache *c, uint32_t vb, uint32_t mem,
			 uint32_t size, uint32_t first, uint32_t prim,
			 uint32_t count, uint32_t frame, int *why)
{
	*why = GXZ_OK;
	c->frame = frame;
	uint32_t h = key_hash(vb, first, count, prim);

	for (struct GxzEntry *e = c->bucket[h]; e; e = e->next)
		if (e->vb == vb && e->first == first && e->count == count &&
		    e->prim == prim && e->mem == mem) {
			if (e->last_frame != frame)
				c->frame_vbytes += e->n * GXZ_STRIDE;
			e->last_frame = frame;
			if (c->newest != e) {
				lru_unlink(c, e);
				lru_newest(c, e);
			}
			return e;
		}
	struct GxzBuf *b = buf_find(c, vb);
	/*
	 * (the budget: the guest's bytes the scan reads, which pays for the
	 * first recording at this frame too; the room: the entry alone, its
	 * list's sought when the back end records one, so that a draw the
	 * device refuses gives up nothing)
	 */
	uint32_t n = gxz_vertices(prim, count),
		 need = n * GXZ_STRIDE + (uint32_t)sizeof(struct GxzEntry);
	if (b && b->dynamic)
		*why = GXZ_DYNAMIC;
	else if (!n || n > GXZ_MAX_VERTS || !mem ||
		 ((uint64_t)first + n) * GXZ_STRIDE > size)
		*why = GXZ_RANGE;
	/* the frame's budget spent: built later, the old path meanwhile */
	else if (!gxz_can_take(c, need))
		*why = GXZ_WAIT;
	else if (!gxz_take(c, (uint32_t)sizeof(struct GxzEntry), need))
		*why = GXZ_FULL;
	if (*why)
		return c->why[*why]++, (struct GxzEntry *)NULL;
	struct GxzEntry *e = (struct GxzEntry *)calloc(1, sizeof(*e));

	if (!b && e) {
		b = (struct GxzBuf *)calloc(1, sizeof(*b));
		if (b) {
			b->vb = vb;
			b->next = c->bufs[buf_hash(vb)];
			c->bufs[buf_hash(vb)] = b;
			c->bufs_n++;
		}
	}
	if (!e || !b) {
		free(e);
		c->why[GXZ_MEMORY]++;
		return *why = GXZ_MEMORY, (struct GxzEntry *)NULL;
	}
	e->vb = vb, e->mem = mem, e->first = first, e->count = count,
	e->prim = (uint8_t)prim, e->n = n;
	scan(e);
	e->last_frame = e->built_frame = frame;
	e->next = c->bucket[h];
	c->bucket[h] = e;
	e->vnext = b->entries;
	b->entries = e;
	lru_newest(c, e);
	c->n++;
	c->bytes += entry_bytes(e);
	c->peak_bytes = c->bytes > c->peak_bytes ? c->bytes : c->peak_bytes;
	c->vbytes += n * GXZ_STRIDE;
	c->frame_vbytes += n * GXZ_STRIDE;
	c->peak_vbytes = c->vbytes > c->peak_vbytes ? c->vbytes :
						      c->peak_vbytes;
	c->built++;
	c->built_kb += (n * GXZ_STRIDE + 1023) >> 10;
	c->gen++;
	return e;
}

/*
 * a hit by the record that names the entry, not by the cache's key: the entry
 * made the most recent and its frame's bytes counted once a frame, as gxz_get
 * does at every ask (the entry would otherwise reach the oldest end while it is
 * drawn every frame)
 */
void gxz_touch(struct GxzCache *c, struct GxzEntry *e, uint32_t frame)
{
	c->frame = frame;
	if (e->last_frame == frame)
		return;
	c->frame_vbytes += e->n * GXZ_STRIDE;
	e->last_frame = frame;
	if (c->newest != e) {
		lru_unlink(c, e);
		lru_newest(c, e);
	}
}

const struct GxzEntry *gxz_peek(const struct GxzCache *c, uint32_t vb,
				uint32_t mem, uint32_t first, uint32_t prim,
				uint32_t count)
{
	for (const struct GxzEntry *e =
		     c->bucket[key_hash(vb, first, count, prim)];
	     e; e = e->next)
		if (e->vb == vb && e->first == first && e->count == count &&
		    e->prim == prim && e->mem == mem)
			return e;
	return NULL;
}

void gxz_words(const struct GxzEntry *e, uint32_t *out)
{
	uint32_t a = e->mem + e->first * GXZ_STRIDE;

	for (uint32_t v = 0; v < e->n; ++v, a += GXZ_STRIDE, out += GXZ_WORDS) {
		for (int k = 0; k < 6; ++k)
			out[k] = rd32(a + 4 * k);
		uint32_t col = rd32(a + 24);

		/* (0xAARRGGBB to GX's 0xRRGGBBAA) */
		out[6] = col << 8 | col >> 24;
		out[7] = rd32(a + 28);
		out[8] = rd32(a + 32);
	}
}

const uint32_t *gxz_nc(struct GxzCache *c, struct GxzEntry *e, int make)
{
	if (e->nc || !make)
		return e->nc;
	const uint32_t bytes = e->n * 16u;

	if (!e->n || c->nc_bytes + bytes > GXZ_NC_CAP || !room(c, bytes))
		return ++c->nc_refused, (const uint32_t *)NULL;
	uint32_t *w = (uint32_t *)malloc(bytes);

	if (!w)
		return ++c->nc_refused, (const uint32_t *)NULL;
	uint32_t a = e->mem + e->first * GXZ_STRIDE;

	for (uint32_t v = 0; v < e->n; ++v, a += GXZ_STRIDE) {
		w[4 * v] = rd32(a + 12), w[4 * v + 1] = rd32(a + 16),
		      w[4 * v + 2] = rd32(a + 20);
		const uint32_t col = rd32(a + 24);

		/* (0xAARRGGBB to GX's 0xRRGGBBAA, as gxz_words) */
		w[4 * v + 3] = col << 8 | col >> 24;
	}
	e->nc = w;
	e->nc_bytes = bytes;
	c->bytes += bytes;
	c->nc_bytes += bytes;
	c->nc_made++;
	c->peak_bytes = c->bytes > c->peak_bytes ? c->bytes : c->peak_bytes;
	return w;
}

void gxz_held(struct GxzCache *c, struct GxzEntry *e, int32_t bytes)
{
	e->held = (uint32_t)((int32_t)e->held + bytes);
	c->bytes = (uint32_t)((int32_t)c->bytes + bytes);
	c->peak_bytes = c->bytes > c->peak_bytes ? c->bytes : c->peak_bytes;
}

uint32_t gxz_buffer(struct GxzCache *c, uint32_t vb, int released)
{
	struct GxzBuf **bp = &c->bufs[buf_hash(vb)];

	while (*bp && (*bp)->vb != vb)
		bp = &(*bp)->next;
	struct GxzBuf *b = *bp;

	if (!b)
		return 0;
	uint32_t dropped = 0;

	for (struct GxzEntry *e = b->entries; e;) {
		struct GxzEntry *nx = e->vnext;

		drop(c, e, 0);
		e = nx;
		++dropped;
	}
	b->entries = NULL;
	if (released) {
		/*
		 * (the interface's address may come back as another buffer:
		 * forgotten)
		 */
		*bp = b->next;
		free(b);
		c->bufs_n--;
		c->dropped_released += dropped;
	} else {
		c->dropped_written += dropped;
		if (dropped && !b->dynamic) {
			b->dynamic = 1;
			c->marked_dynamic++;
		}
	}
	return dropped;
}

void gxz_frame(struct GxzCache *c, uint32_t frame)
{
	c->frame = frame;
	c->built_bytes = 0;
	c->peak_frame_vbytes = c->frame_vbytes > c->peak_frame_vbytes ?
				       c->frame_vbytes :
				       c->peak_frame_vbytes;
	c->frame_vbytes = 0;
	(void)room(c, 0);
}

void gxz_drop_entries(struct GxzCache *c)
{
	while (c->oldest)
		drop(c, c->oldest, 1);
}

void gxz_clear(struct GxzCache *c)
{
	gxz_drop_entries(c);
	for (uint32_t i = 0; i < GXZ_BUFS; ++i)
		while (c->bufs[i]) {
			struct GxzBuf *b = c->bufs[i];

			c->bufs[i] = b->next;
			free(b);
		}
	c->bufs_n = 0;
}

void gxz_counts_clear(struct GxzCache *c)
{
	c->built = c->built_kb = c->dropped_written = c->dropped_released =
		c->evicted = c->marked_dynamic = 0;
	c->released_lists = 0;
	c->nc_made = c->nc_refused = 0;
	memset(c->why, 0, sizeof(c->why));
	c->peak_bytes = c->bytes, c->peak_vbytes = c->vbytes,
	c->peak_frame_vbytes = 0;
}
