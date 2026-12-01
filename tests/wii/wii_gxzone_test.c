/*
 * The zone on GX, PS2-style: tools/build_wii.py gxzone-test, on the host and
 * (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * A synthetic zone in guest memory as the game keeps its static vertex buffers
 * (FVF 0x152: x y z, nx ny nz, a D3DCOLOR with alpha, u v; the guest's
 * little-endian bytes on every host): a model's submeshes as triangle lists and
 * strips, one strip of 40,000 vertices (more than the device sends in one
 * primitive), colours with alpha. Checked:
 *  - the cache (gxzone_core.c): an entry's vertices, box and colour 0's range
 *    to the bit; its words (the colour swizzled to 0xRRGGBBAA) against the
 *    values the zone was made of (not read back from guest memory); found
 *    again; refused past its buffer, for a fan, for none; a write lock drops a
 *    buffer's entries (their lists given back) and marks it dynamic (never
 *    cached again), a release forgets it (its address may be another buffer's);
 *    a write before any entry marks nothing; the least recently drawn given up
 *    past the cap, never one drawn this frame or the last; the frame's build
 *    budget (the old path until the next frame); the hash of the bytes;
 *  - host/gxzone.c's glue (d3d8.c and the back end stood in for): the tag's
 *    struct GfxNative (zone 1, the entry's box, range, slot, words), the buffer
 *    watch, the pause (a lever), the log line, FFXI_GX_ZONE=2 taken as 1, the
 *    dry check (a change without a lock found);
 *  - the picture: the zone drawn by xiwl's Direct3D 8 device on wl/gxsoft the
 *    old way (DrawPrimitive from the vertex buffer: its arrays, or fetched) and
 *    the new (the glue's tag, then runtime/portable/gfx_gx_zone.h's zone_ready
 *    and zone_device_draw, the code gfx_gx.c's zone_draw runs after it sets the
 *    draw's state, which the test sets on the device directly: the direct
 *    external draw, each draw's list recorded once from the cache's words and
 *    called) for each look: unlit and blended, the sun, the sun past 1 (GX's
 *    lights at half), a lamp over the whole model, a lamp straddling it, table
 *    fog, the alpha test, two-sided, mirrored (culled clockwise), clamped
 *    coordinates, and a lamp the device lights on the processor (the new way
 *    refused: the old path, the same picture, no vertex read for a recording):
 *    the frames compared byte by byte (the stated tolerance: none); the
 *    mutation of the colour's swizzle shows in the picture; a strip of wide
 *    triangles whose 768-vertex chunks' seams land on the screen (a seam's
 *    triangles lost, or their winding turned, show); at the default build
 *    budget, the draws the device refuses spend none of it (every draw it takes
 *    has its list within a few frames);
 *  - the device's mark of a direct list (WlGxDirectList.tag): a list recorded
 *    under one set of items is not called under another whose words total the
 *    same. Not covered here (the console's): gfx_gx.c's own state setting
 *    before zone_device_draw (the viewport, scissor, set_stages, set_raster,
 *    set_lighting, the transforms: every draw's), its bring-up switches, and
 *    its log line. The last line: "gxzone-test: <n> checks passed" or the
 *    failures' count.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8.h"
#include "gfx.h"
#include "guest.h"
#include "gxzone.h"
#include "gxzone_core.h"
#include "runtime.h"

#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

enum {
	/* the long strip's vertices */
	/*
	 * the wide strip: a grid of 40 x 20 quads, its rows joined by two
	 * repeated vertices (the winding kept)
	 */
	/* (the buffers' interfaces) */
	MEM = 4u << 20,
	COLS = 14,
	ROWS = 10,
	TRIS = (COLS - 1) * (ROWS - 1) * 2,
	LIST_VERTS = TRIS * 3,
	STRIP_VERTS = 2 * COLS,
	STRIPS = ROWS - 1,
	BIG = 40000,
	WCOLS = 41,
	WROWS = 21,
	WROW = 2 * WCOLS + 2,
	WIDE = (WROWS - 1) * WROW - 2,
	VB_A = 0x7000,
	VB_B = 0x7100,
	VB_BIG = 0x7200,
	VB_WIDE = 0x7300,
	MEM_A = 0x10000,
	MEM_B = 0x30000,
	MEM_BIG = 0x100000,
	MEM_WIDE = 0x280000,
	TEX = 0x40000,
	W = 256,
	H = 192,
};

static int g_checks, g_fails;
static void check(int ok, const char *what)
{
	++g_checks;
	if (!ok) {
		++g_fails;
		printf("FAIL %s\n", what);
	}
}

static uint32_t fword(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/* the synthetic zone */
/*
 * each vertex's words as the back end takes them (x y z nx ny nz rgba u v),
 * made here from the values
 */
static uint32_t g_ref_a[LIST_VERTS][9], g_ref_b[STRIPS * STRIP_VERTS][9];
static uint32_t (*g_ref_big)[9];
/*
 * the colours dim (a sun past 1 lighting none of them past 1: GX's lights at
 * half exact)
 */
static int g_dim;

static void put_vertex(uint32_t va, float x, float y, float z, float nx,
		       float ny, float nz, uint32_t d3dcolor, float u, float v,
		       uint32_t *ref)
{
	const float f[6] = { x, y, z, nx, ny, nz };

	for (int k = 0; k < 6; ++k) {
		wr32(va + 4 * k, fword(f[k]));
		ref[k] = fword(f[k]);
	}
	wr32(va + 24, d3dcolor);
	wr32(va + 28, fword(u));
	wr32(va + 32, fword(v));
	ref[6] = (d3dcolor >> 16 & 0xff) << 24 | (d3dcolor >> 8 & 0xff) << 16 |
		 (d3dcolor & 0xff) << 8 | d3dcolor >> 24;
	ref[7] = fword(u);
	ref[8] = fword(v);
}

static void grid_vertex(uint32_t c, uint32_t r, uint32_t va, uint32_t *ref)
{
	const float x = -2.0f + 4.0f * (float)c / (COLS - 1),
		    y = -1.5f + 3.0f * (float)r / (ROWS - 1);
	const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
	const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y),
		    zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
	const float l = sqrtf(zx * zx + zy * zy + 1.0f);
	const uint32_t k = g_dim ? 2u : 5u,
		       a = 0x40u + (c * 13u + r * 7u) % 0xC0u;
	const uint32_t rr = (0x30u + c * 13u) * k / 5u,
		       gg = (0x40u + r * 16u) * k / 5u,
		       bb = (0xE0u - c * 9u) * k / 5u;
	put_vertex(va, x, y, z, zx / l, zy / l, -1.0f / l,
		   a << 24 | rr << 16 | gg << 8 | bb,
		   1.6f * (float)c / (COLS - 1) - 0.3f,
		   1.4f * (float)r / (ROWS - 1) - 0.2f, ref);
}

static void write_zone(void)
{
	uint32_t k = 0;

	for (uint32_t r = 0; r + 1 < ROWS; ++r)
		for (uint32_t c = 0; c + 1 < COLS; ++c) {
			const uint32_t tri[6][2] = {
				{ c, r },     { c + 1, r },	{ c, r + 1 },
				{ c + 1, r }, { c + 1, r + 1 }, { c, r + 1 }
			};
			for (int j = 0; j < 6; ++j, ++k)
				grid_vertex(tri[j][0], tri[j][1],
					    MEM_A + GXZ_STRIDE * k, g_ref_a[k]);
		}
	for (uint32_t r = 0; r < STRIPS; ++r)
		for (uint32_t c = 0; c < COLS; ++c) {
			uint32_t i = r * STRIP_VERTS + 2 * c;

			grid_vertex(c, r + 1, MEM_B + GXZ_STRIDE * i,
				    g_ref_b[i]);
			grid_vertex(c, r, MEM_B + GXZ_STRIDE * (i + 1),
				    g_ref_b[i + 1]);
		}
	/*
	 * the long strip: a ribbon below the grid, back and forth (a strip of
	 * 40,000 vertices)
	 */
	for (uint32_t i = 0; i < BIG; ++i) {
		float t = (float)(i / 2) / (BIG / 2 - 1), x = -2.0f + 4.0f * t,
		      y = -2.2f + (i & 1 ? 0.25f : 0.0f);
		uint32_t c = 0xC0000000u |
			     (uint32_t)(t * (g_dim ? 100.0f : 255.0f)) << 16 |
			     0x5000u | (i & 1 ? 0x30u : 0x60u);
		put_vertex(MEM_BIG + GXZ_STRIDE * i, x, y,
			   0.1f * sinf(9.0f * t), 0, 0, -1, c, 4.0f * t,
			   i & 1 ? 1.0f : 0.0f, g_ref_big[i]);
	}
	/*
	 * the wide strip: quads of about 6 x 9 pixels over the screen, each
	 * vertex its own colour, so that a seam's two triangles (at vertices
	 * 766 and 1532, inside rows 9 and 18) lost or turned show
	 */
	for (uint32_t i = 0; i < WIDE; ++i) {
		uint32_t row = i / WROW, k = i % WROW, c, r;

		if (k < 2 * WCOLS) {
			c = k / 2;
			r = row + (k & 1 ? 0u : 1u);
		} else if (k == 2 * WCOLS)
			c = WCOLS - 1, r = row; /* (the row's last again) */
		else
			/*
			 * (the next row's first, twice: its own first vertex
			 * follows)
			 */
			c = 0, r = row + 2;
		float x = -3.4f + 6.8f * (float)c / (WCOLS - 1),
		      y = -2.5f + 5.0f * (float)r / (WROWS - 1);
		uint32_t col = 0xC0000000u |
			       ((c * 29u + r * 53u) & 0xFFu) << 16 |
			       ((c * 71u + r * 13u) & 0xFFu) << 8 |
			       ((c * 5u + r * 97u + 40u) & 0xFFu);
		if (g_dim)
			col = (col & 0xFF000000u) | (col >> 1 & 0x007F7F7Fu);
		uint32_t ref[9];

		put_vertex(MEM_WIDE + GXZ_STRIDE * i, x, y,
			   0.2f * sinf(0.7f * x + 0.4f * y), 0, 0, -1, col,
			   0.5f * (float)c / 4.0f, 0.5f * (float)r / 4.0f, ref);
	}
	for (uint32_t t = 0; t < 16; ++t)
		wr32(TEX + 4 * t,
		     0xFF000000u | (t * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
}

/* the core */
static uint32_t g_released;
static void release_count(void *list)
{
	++g_released;
	(void)list;
}

static int words_same(const struct GxzEntry *e, uint32_t (*ref)[9],
		      uint32_t from)
{
	uint32_t *w = (uint32_t *)malloc((size_t)e->n * 36);

	gxz_words(e, w);
	int same = 1;

	for (uint32_t v = 0; v < e->n && same; ++v)
		same = !memcmp(w + 9 * v, ref[from + v], 36);
	free(w);
	return same;
}

static void ref_box(uint32_t (*ref)[9], uint32_t from, uint32_t n, float box[6],
		    float cr[6])
{
	for (int k = 0; k < 3; ++k) {
		box[k] = cr[k] = 1e30f;
		box[3 + k] = cr[3 + k] = -1e30f;
	}
	for (uint32_t v = from; v < from + n; ++v)
		for (int k = 0; k < 3; ++k) {
			float p;

			memcpy(&p, &ref[v][k], 4);
			float c = (float)(ref[v][6] >> (24 - 8 * k) & 0xff) *
				  (1.0f / 255.0f);
			box[k] = p < box[k] ? p : box[k];
			box[3 + k] = p > box[3 + k] ? p : box[3 + k];
			cr[k] = c < cr[k] ? c : cr[k];
			cr[3 + k] = c > cr[3 + k] ? c : cr[3 + k];
		}
}

static void test_core(void)
{
	struct GxzCache c;
	int why = 0;

	gxz_init(&c, 1u << 20, 1u << 20, release_count);
	gxz_frame(&c, 1);
	/* a list (all of it) and a strip (row 3), each found again */
	struct GxzEntry *a =
		gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why);
	check(a && why == GXZ_OK && a->n == LIST_VERTS && c.n == 1,
	      "a list's entry built");
	check(a && words_same(a, g_ref_a, 0),
	      "a list's words: the values written, the colour 0xRRGGBBAA, to the bit");
	float box[6], cr[6];

	ref_box(g_ref_a, 0, LIST_VERTS, box, cr);
	check(a && !memcmp(a->box, box, sizeof(box)) &&
		      !memcmp(a->crange, cr, sizeof(cr)),
	      "a list's box and colour range to the bit");
	check(gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why) ==
			      a &&
		      c.n == 1,
	      "found again");
	struct GxzEntry *b = gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
				     3 * STRIP_VERTS, 5, STRIP_VERTS - 2, 1,
				     &why);
	check(b && b->n == STRIP_VERTS &&
		      words_same(b, g_ref_b, 3 * STRIP_VERTS),
	      "a strip's entry from its first vertex");
	ref_box(g_ref_b, 3 * STRIP_VERTS, STRIP_VERTS, box, cr);
	check(b && !memcmp(b->box, box, sizeof(box)) &&
		      !memcmp(b->crange, cr, sizeof(cr)),
	      "a strip's box and colour range");
	check(a && gxz_hash_now(a) == a->hash,
	      "the hash of the bytes now the build's");
	/* refused: past the buffer, a fan, none */
	check(!gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
		       STRIPS * STRIP_VERTS - 4, 5, 4, 1, &why) &&
		      why == GXZ_RANGE,
	      "past its buffer: refused");
	check(!gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 6, 4, 1,
		       &why) &&
		      why == GXZ_RANGE,
	      "a fan: refused");
	check(!gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 4, 0, 1,
		       &why) &&
		      why == GXZ_RANGE,
	      "no primitive: refused");
	/*
	 * a write lock: its entries dropped, their lists given back, the buffer
	 * dynamic
	 */
	a->list = (void *)&c;
	gxz_held(&c, a, 5000);
	uint32_t bytes = c.bytes;

	check(gxz_buffer(&c, VB_A, 0) == 1 && g_released == 1 && c.n == 1 &&
		      c.bytes < bytes - 5000 && gxz_dynamic(&c, VB_A),
	      "a write lock: its entry dropped, its list given back, its held bytes gone, the buffer dynamic");
	check(!gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why) &&
		      why == GXZ_DYNAMIC,
	      "a dynamic buffer: never cached again");
	check(gxz_buffer(&c, VB_A, 1) == 0 && !gxz_dynamic(&c, VB_A),
	      "released: forgotten");
	check(gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why) !=
		      NULL,
	      "a buffer at a released one's address: cached");
	check(gxz_buffer(&c, 0x7777, 0) == 0 && !gxz_dynamic(&c, 0x7777),
	      "a write of a buffer never cached: nothing marked");
	gxz_buffer(&c, VB_B, 1);
	gxz_buffer(&c, VB_A, 1);
	check(c.n == 0 && c.vbytes == 0, "every entry dropped");
	gxz_clear(&c);

	/*
	 * the budget: one build a frame past it, the old path until the next
	 * frame
	 */
	gxz_init(&c, 4u << 20, 8u << 10, release_count);
	gxz_frame(&c, 1);
	/* (more than the budget: a frame's first build is made) */
	a = gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why);
	b = gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5,
		    STRIP_VERTS - 2, 1, &why);
	check(a && !b && why == GXZ_WAIT,
	      "the budget spent: the next build waits");
	gxz_frame(&c, 2);
	b = gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5,
		    STRIP_VERTS - 2, 2, &why);
	check(b != NULL, "the next frame: built");
	check(!gxz_can_take(&c, 100u << 10) &&
		      gxz_take(&c, 100u << 10, 100u << 10) == 0 &&
		      gxz_take(&c, 100u << 10, 0) == 1,
	      "a recording past the budget waits; not charged (an entry's first at its build's frame), taken");
	gxz_clear(&c);

	/*
	 * the cap: the least recently drawn given up, never one drawn this
	 * frame or the last
	 */
	gxz_init(&c, 3000, 1u << 30, release_count);
	g_released = 0;
	struct GxzEntry *e[STRIPS];

	for (uint32_t r = 0; r < 4; ++r) {
		gxz_frame(&c, 10 + r);
		e[r] = gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
			       r * STRIP_VERTS, 5, STRIP_VERTS - 2, 10 + r,
			       &why);
		if (e[r] && gxz_take(&c, 600, 0)) {
			e[r]->list = (void *)&c;
			gxz_held(&c, e[r], 600);
		}
	}
	/*
	 * (four of about 700 bytes in 3000: the first given up for the fourth;
	 * the second drawn again at 13)
	 */
	check(e[0] && e[1] && e[2], "entries built under the cap");
	gxz_frame(&c, 14);
	(void)gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
		      1 * STRIP_VERTS, 5, STRIP_VERTS - 2, 14, &why);
	gxz_frame(&c, 15);
	struct GxzEntry *f = gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
				     5 * STRIP_VERTS, 5, STRIP_VERTS - 2, 15,
				     &why);
	if (f && gxz_take(&c, 600, 0)) {
		f->list = (void *)&c;
		gxz_held(&c, f, 600);
	}
	int has1 = 0;

	for (struct GxzEntry *k = c.newest; k; k = k->older)
		has1 |= k->first == STRIP_VERTS;
	check(f && has1 && c.evicted >= 1 && g_released == c.evicted &&
		      c.bytes <= 3000,
	      "past the cap the least recently drawn given up (their lists too), the one drawn at the last frame kept");
	/* nothing to give up (all drawn this frame or the last): refused */
	gxz_frame(&c, 16);
	for (struct GxzEntry *k = c.newest; k; k = k->older)
		k->last_frame = 16;
	/*
	 * (the cap filled to the byte: an entry asks it for its own bytes
	 * alone, its list's room only at a recording)
	 */
	if (c.newest && c.bytes < c.cap_bytes)
		gxz_held(&c, c.newest, (int32_t)(c.cap_bytes - c.bytes));
	check(!gxz_may_room(&c, 600) && !gxz_take(&c, 600, 0),
	      "the cap full of this frame's: no room for a list");
	check(!gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
		       7 * STRIP_VERTS, 5, STRIP_VERTS - 2, 16, &why) &&
		      why == GXZ_FULL,
	      "the cap full of this frame's: refused");
	gxz_clear(&c);
	/*
	 * never one drawn the last frame: the cap full of entries drawn at
	 * frame 20, the room asked at 21 gives none up
	 */
	gxz_init(&c, 3000, 1u << 30, release_count);
	gxz_frame(&c, 20);
	uint32_t kept = 0;

	for (uint32_t r = 0; r < 4; ++r) {
		struct GxzEntry *k =
			gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36,
				r * STRIP_VERTS, 5, STRIP_VERTS - 2, 20, &why);
		if (k && gxz_take(&c, 600, 0)) {
			k->list = (void *)&c;
			gxz_held(&c, k, 600);
			++kept;
		}
	}
	gxz_frame(&c, 21);
	uint32_t ev = c.evicted;

	check(kept >= 3 && !gxz_may_room(&c, 1500) && !gxz_take(&c, 1500, 0) &&
		      c.evicted == ev && c.n >= 3,
	      "the room asked for a frame after: none drawn the last frame given up (refused, and said so before)");
	gxz_frame(&c, 22);
	check(gxz_may_room(&c, 1500) && c.evicted == ev &&
		      gxz_take(&c, 1500, 0) && c.evicted > ev,
	      "two frames after: may be found (nothing given up by asking), the least recently drawn given up");
	gxz_clear(&c);
	/*
	 * a first sight's entry pays for its first recording at that frame (the
	 * budget charged once)
	 */
	gxz_init(&c, 4u << 20, 30u << 10, release_count);
	gxz_frame(&c, 1);
	(void)gxz_get(&c, VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5,
		      STRIP_VERTS - 2, 1, &why);
	uint32_t spent = c.built_bytes;

	a = gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why);
	check(a && a->built_frame == 1 &&
		      c.built_bytes ==
			      spent + LIST_VERTS * 36 +
				      (uint32_t)sizeof(struct GxzEntry),
	      "a build charges the scan's bytes");
	gxz_clear(&c);
	/* the long strip: one entry */
	gxz_init(&c, 4u << 20, 4u << 20, release_count);
	gxz_frame(&c, 1);
	a = gxz_get(&c, VB_BIG, MEM_BIG, BIG * 36, 0, 5, BIG - 2, 1, &why);
	check(a && a->n == BIG && words_same(a, g_ref_big, 0),
	      "the long strip's entry and words");
	/*
	 * (brightvtx) its normals and colours past GXZ_NC_CAP (16 bytes a
	 * vertex): not made
	 */
	check(a && !gxz_nc(&c, a, 1) && !a->nc && c.nc_refused == 1 &&
		      c.nc_bytes == 0,
	      "brightvtx: past the cap, not made");
	gxz_clear(&c);
	/*
	 * (brightvtx) an entry's normals and colours: none until asked, made
	 * from the guest's bytes (the words' normal and colour 0xRRGGBBAA, to
	 * the bit), counted in the cache's bytes, freed with the entry
	 */
	gxz_init(&c, 4u << 20, 4u << 20, release_count);
	gxz_frame(&c, 1);
	a = gxz_get(&c, VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS, 1, &why);
	check(a && !gxz_nc(&c, a, 0) && !a->nc,
	      "brightvtx: no normals and colours until asked");
	uint32_t before = c.bytes;
	const uint32_t *nc = a ? gxz_nc(&c, a, 1) : NULL;
	int same = nc != NULL;

	for (uint32_t v = 0; same && v < LIST_VERTS; ++v)
		same = !memcmp(nc + 4 * v, &g_ref_a[v][3], 16);
	check(same && a->nc_bytes == LIST_VERTS * 16u &&
		      c.bytes == before + LIST_VERTS * 16u &&
		      c.nc_bytes == LIST_VERTS * 16u && c.nc_made == 1 &&
		      gxz_nc(&c, a, 1) == nc && gxz_nc(&c, a, 0) == nc,
	      "brightvtx: made once from the guest's bytes (nx ny nz, 0xRRGGBBAA), kept, its bytes the cache's");
	check(gxz_buffer(&c, VB_A, 0) == 1 && c.nc_bytes == 0 && c.n == 0 &&
		      c.bytes == 0,
	      "brightvtx: a write lock drops the entry, its normals and colours with it");
	gxz_clear(&c);
}

/* the glue: d3d8.c and the back end stood in for */
static char g_log[16384];
static uint64_t g_now;
void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	size_t at = strlen(g_log);

	if (at < sizeof(g_log) - 1)
		vsnprintf(g_log + at, sizeof(g_log) - at, fmt, ap);
	va_end(ap);
}
uint64_t rt_monotonic_ns(void)
{
	return g_now;
}

/*
 * the back end's lists: gfx_gx.c's struct NativeList (the device's list, its
 * memory, the slot's other layout's), as gfx_gx_zone.h takes it; released at
 * once (wl/gxsoft draws as it is sent: nothing reads a list after its frame)
 */
struct NativeList {
	WlGxDirectList gl;
	void *mem;
	uint32_t bytes, gx_frame;
	struct NativeList *next;
	struct NativeList *alt;
	uint8_t zone;
};
static uint32_t g_be_released;
static void native_release(void *list)
{
	for (struct NativeList *l = (struct NativeList *)list; l;) {
		struct NativeList *alt = l->alt;

		free(l->mem);
		free(l);
		++g_be_released;
		l = alt;
	}
}
/*
 * the arena's room as a test sets it (host/gxroom.h: under
 * FFXI_GX_MEM_FLOOR_KB, 1024, no new list)
 */
static uint32_t g_room_kb = 0xFFFFFFFFu;
static uint32_t room_probe(void)
{
	return g_room_kb;
}
uint32_t (*gxroom_probe)(void) = room_probe;

#include "gfx_gx_zone.h"
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static const struct D3d8NativeBackend g_be = { native_release, NULL, NULL, NULL,
					       NULL };
static int g_no_backend;
const struct D3d8NativeBackend *d3d8_native_backend_get(void)
{
	return g_no_backend ? NULL : &g_be;
}
static void (*g_watch)(uint32_t, int);
int d3d8_add_buffer_watch(void (*fn)(uint32_t iface, int released))
{
	return g_watch = fn, 1;
}
static const struct GfxNative *(*g_zone)(uint32_t vb, uint32_t mem,
					 uint32_t size, uint32_t first,
					 uint32_t prim, uint32_t count);
static int g_zone_any;
void d3d8_zone_hook(const struct GfxNative *(*fn)(uint32_t vb, uint32_t mem,
						  uint32_t size, uint32_t first,
						  uint32_t prim,
						  uint32_t count),
		    int any)
{
	g_zone = fn;
	g_zone_any = any;
}
void d3d8_zone_native_hook(const struct GfxNative *(*fn)(const void *owner))
{
	(void)fn;
}
void d3d8_zone_native_lean_hook(const struct GfxNative *(*fn)(const void *))
{
	(void)fn;
}

static void test_glue(void)
{
	unsetenv("FFXI_GX_ZONE_DRY");
	setenv("FFXI_GX_ZONE", "2", 1);
	setenv("FFXI_GX_ZONE_LOG", "1", 1);
	g_log[0] = 0;
	gxzone_setup();
	check(gxzone_on() && g_zone && !g_zone_any && g_watch,
	      "armed: the hook and the watch set");
	check(strstr(g_log, "gxworld is FFXI_GX_WORLD=1") != NULL,
	      "FFXI_GX_ZONE=2: gxzone instead, said");
	gxzone_frame();
	const struct GfxNative *x =
		g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS);
	check(x && x->zone == 1 && x->nverts == LIST_VERTS && x->list &&
		      !*x->list && x->words && x->held && x->owner &&
		      x->can_record && x->never,
	      "the tag: zone 1, the draw's vertices, an empty slot, its words");
	check(x && x->can_record(x->owner),
	      "a recording at the frame of its build: taken (paid by the build)");
	g_room_kb = 600;
	check(x && !x->can_record(x->owner),
	      "MEM2 under the floor: no new list is recorded");
	g_room_kb = 1024;
	check(x && x->can_record(x->owner), "MEM2 at the floor: recorded");
	g_room_kb = 0xFFFFFFFFu;
	float box[6], cr[6];

	ref_box(g_ref_a, 0, LIST_VERTS, box, cr);
	check(x && !memcmp(x->box, box, sizeof(box)) &&
		      !memcmp(x->crange, cr, sizeof(cr)),
	      "the tag's box and colour range");
	const uint32_t *w = x ? x->words(x->owner, LIST_VERTS * 40) : NULL;
	int same = w != NULL;

	for (uint32_t v = 0; same && v < LIST_VERTS; ++v)
		same = !memcmp(w + 9 * v, g_ref_a[v], 36);
	check(same, "the tag's words the zone's");
	/* a list kept in its slot: given back when its buffer is written */
	struct NativeList *l = (struct NativeList *)calloc(1, sizeof(*l));

	l->mem = malloc(64);
	*x->list = l;
	x->held(x->owner, 64);
	const struct GfxNative *y =
		g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS);
	check(y && *y->list == l, "found again: its list in its slot");
	/*
	 * the lever: paused, every entry and its list given up (the memory
	 * shown both ways in an A/B), the old path; back, built again
	 */
	g_be_released = 0;
	check(gxzone_pause(1) == 0 && gxzone_paused() && g_be_released == 1 &&
		      !g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS),
	      "paused: its lists given up, the old path");
	check(strstr(g_log, "entries and their lists given up") != NULL,
	      "paused: said");
	check(gxzone_pause(0) == 0 && !gxzone_paused(), "back");
	gxzone_frame();
	y = g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS);
	check(y && !*y->list, "back: built again, no list yet");
	l = (struct NativeList *)calloc(1, sizeof(*l));
	l->mem = malloc(64);
	*y->list = l;
	y->held(y->owner, 64);
	g_be_released = 0;
	g_watch(VB_A, 0);
	check(g_be_released == 1,
	      "a write lock: its list given back to the back end");
	check(!g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS),
	      "then dynamic: the old path");
	g_watch(VB_A, 1);
	check(g_zone(VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS) != NULL,
	      "released, then another buffer there: cached");
	/*
	 * no list possible for it (the device's room none): the old path from
	 * now on
	 */
	y = g_zone(VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, STRIP_VERTS, 5,
		   STRIP_VERTS - 2);
	if (y)
		y->never(y->owner);
	check(y && !g_zone(VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, STRIP_VERTS,
			   5, STRIP_VERTS - 2),
	      "no list possible: the old path");

	g_now += 2100000000ull;
	g_log[0] = 0;
	gxzone_frame();
	check(strstr(g_log, "[gxzone]") && strstr(g_log, "given the back end"),
	      "the log line");
	/* no back end that draws them: off */
	g_no_backend = 1;
	g_log[0] = 0;
	check(!g_zone(VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5, 2) &&
		      strstr(g_log, "off") && !g_zone,
	      "no back end: off");
	g_no_backend = 0;
	/* the dry check: the game draws; a change without a lock found */
	setenv("FFXI_GX_ZONE", "0", 1);
	setenv("FFXI_GX_ZONE_DRY", "1", 1);
	g_log[0] = 0;
	gxzone_setup();
	check(gxzone_on() && g_zone && g_zone_any && gxzone_pause(1) < 0,
	      "the dry check: armed for any back end, no lever");
	gxzone_frame();
	check(!g_zone(VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5,
		      STRIP_VERTS - 2),
	      "dry: the game draws");
	uint32_t keep = rd32(MEM_B + 4);

	wr32(MEM_B + 4, keep ^ 0x100u);
	(void)g_zone(VB_B, MEM_B, STRIPS * STRIP_VERTS * 36, 0, 5,
		     STRIP_VERTS - 2);
	wr32(MEM_B + 4, keep);
	check(strstr(g_log, "changed since its entry was built") != NULL,
	      "dry: a change without a lock found");
	g_now += 2100000000ull;
	gxzone_frame();
	check(strstr(g_log, "1 changed without a lock") != NULL,
	      "dry: counted in the log line");
	unsetenv("FFXI_GX_ZONE_DRY");
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_LOG");
	g_zone = NULL;
}

/* the picture: the old way and the new */
static uint8_t g_frame[W * H * 4];

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	return va < MEM && bytes <= MEM - va ? rt_guest_base + va : NULL;
}
static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	return (void)ctx, (void)va, (void)bytes, 1u;
}
static bool arena_written(void *ctx, uint32_t va, uint32_t bytes,
			  uint32_t stamp)
{
	(void)ctx;
	(void)va;
	(void)bytes;
	return stamp != 1u;
}

enum Look {
	L_UNLIT,
	L_SUN,
	L_HALF,
	L_LAMP,
	L_STRADDLE,
	L_FOG,
	L_ATEST,
	L_TWOSIDED,
	L_MIRRORED,
	L_CLAMP,
	L_CPU,
	L_COUNT
};
/*
 * (brightvtx) a sun of 1.35 across the model over its bright colours: past the
 * bound of colour 0's range (the processor's), no vertex lit past 1 (GX's at
 * half by the vertices with the switch on); not among the looks every test
 * draws
 */
#define L_BRIGHT ((enum Look)L_COUNT)
static const char *const LOOKS[L_COUNT] = { "unlit, blended",
					    "the sun",
					    "the sun past 1 (half)",
					    "a lamp",
					    "a lamp straddling it",
					    "table fog",
					    "the alpha test",
					    "two-sided",
					    "mirrored",
					    "clamped coordinates",
					    "a lamp the processor's" };

static void look(WlD3d8Device *dev, enum Look s)
{
	WlD3d8Material mat;
	WlD3d8Light l;
	WlD3d8Image im;
	const int lit = s != L_UNLIT && s != L_FOG && s != L_ATEST &&
			s != L_CLAMP;
	const float sun = s == L_HALF || s == L_BRIGHT		       ? 1.35f :
			  s == L_LAMP || s == L_STRADDLE || s == L_CPU ? 0.35f :
									 0.8f;
	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = 0.9f;
	mat.diffuse[1] = 0.8f;
	mat.diffuse[2] = 0.6f;
	mat.diffuse[3] = 1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
	wl_d3d8_set_material(dev, &mat);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, lit ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_COLORVERTEX, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_NORMALIZENORMALS, 1u);
	memset(&l, 0, sizeof(l));
	l.type = 3;
	l.diffuse[0] = sun;
	l.diffuse[1] = sun * 0.9f;
	l.diffuse[2] = sun * 0.7f;
	l.direction[0] = 0.3f;
	l.direction[1] = -0.2f;
	l.direction[2] = 0.93f;
	if (s == L_BRIGHT)
		l.direction[0] = 0.953f, l.direction[1] = 0.286f,
		l.direction[2] = -0.095f;
	wl_d3d8_set_light(dev, 0, &l);
	wl_d3d8_light_enable(dev, 0, 1);
	wl_d3d8_light_enable(dev, 2, 0);
	if (s == L_LAMP || s == L_STRADDLE || s == L_CPU) {
		memset(&l, 0, sizeof(l));
		l.type = 1;
		l.diffuse[0] = 0.3f;
		l.diffuse[1] = 0.25f;
		l.diffuse[2] = 0.2f;
		/*
		 * (straddling: its range reaches part of the model, the
		 * device's choice from the box)
		 */
		l.position[0] = s == L_STRADDLE ? 1.8f : 1.0f;
		l.position[1] = 0.5f;
		l.position[2] = s == L_STRADDLE ? 4.0f : 3.0f;
		l.range = s == L_STRADDLE ? 1.6f : 100.0f;
		l.attenuation0 = 1.0f;
		l.attenuation2 = 0.1f;
		wl_d3d8_set_light(dev, 2, &l);
		wl_d3d8_light_enable(dev, 2, 1);
	}
	memset(&im, 0, sizeof(im));
	im.key = 0x5000u;
	im.data_va = TEX;
	im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
	wl_d3d8_set_texture(dev, 0, &im);
	/* MODULATE2X */
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 5u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP, 4u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSU,
					s == L_CLAMP ? 3u : 1u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSV,
					s == L_CLAMP ? 3u : 1u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE,
				 s == L_ATEST || s == L_SUN ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAREF, 0x60);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAFUNC, 0x204u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE,
				 s == L_UNLIT ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_SRCBLEND, 0x302u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DESTBLEND, 0x303u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZWRITEENABLE,
				 s == L_UNLIT ? 0u : 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGENABLE,
				 s == L_FOG ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGTABLEMODE, 3u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGSTART, fword(3.0f));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGEND, fword(6.5f));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGCOLOR, 0xFF406080u);
	/*
	 * (the model's front faces clockwise on the screen: CCW culled away;
	 * mirrored, the other way)
	 */
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE,
				 s == L_TWOSIDED ? 0u :
				 s == L_MIRRORED ? 0x901u :
						   0x900u);
}

/*
 * the game's draws of the zone: (buffer, its memory, size, first vertex, D3DPT,
 * primitives)
 */
struct ZDraw {
	uint32_t vb, mem, size, first, prim, count;
};
static struct ZDraw g_draws[1 + STRIPS + 1];
static uint32_t g_ndraws;

/*
 * set 0: the model (a list, the strips, the long ribbon); set 1: the wide strip
 * alone
 */
static void draws_of(int set)
{
	g_ndraws = 0;
	if (set == 1) {
		g_draws[g_ndraws++] = (struct ZDraw){ VB_WIDE,	 MEM_WIDE,
						      WIDE * 36, 0,
						      5,	 WIDE - 2 };
		return;
	}
	g_draws[g_ndraws++] =
		(struct ZDraw){ VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS };
	for (uint32_t r = 0; r < STRIPS; ++r)
		g_draws[g_ndraws++] = (struct ZDraw){ VB_B,
						      MEM_B,
						      STRIPS * STRIP_VERTS * 36,
						      r * STRIP_VERTS,
						      5,
						      STRIP_VERTS - 2 };
	g_draws[g_ndraws++] =
		(struct ZDraw){ VB_BIG, MEM_BIG, BIG * 36, 0, 5, BIG - 2 };
}

struct Run {
	uint32_t lit, old_path, last_old, last_waiting, words_calls;
	struct GxZoneStats st;
};
/* (the mutation: the colour's bytes as the guest's, not swizzled) */
static int g_noswizzle;

/*
 * the glue's words, counted (a recording's read of the guest's vertices), and
 * the mutation
 */
static const uint32_t *(*g_glue_words)(void *owner, uint32_t list_bytes);
static uint32_t g_words_calls;
static const uint32_t *counted_words(void *owner, uint32_t list_bytes)
{
	const uint32_t *w = g_glue_words(owner, list_bytes);

	if (!w)
		return NULL;
	++g_words_calls;
	if (g_noswizzle) {
		static uint32_t *mut;
		uint32_t n = ((const struct GxzEntry *)owner)->n;

		mut = (uint32_t *)realloc(mut, (size_t)n * 36);
		memcpy(mut, w, (size_t)n * 36);
		for (uint32_t v = 0; v < n; ++v)
			mut[9 * v + 6] = mut[9 * v + 6] >> 8 | mut[9 * v + 6]
								       << 24;
		w = mut;
	}
	return w;
}

static const float g_ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				   0, 0, 1, 0, 0, 0, 0, 1 };
static const float g_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};

static WlD3d8Device *dev_open(int cpu_lamp)
{
	static WlGxSoftConfig soft;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };

	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&dc, 0, sizeof(dc));
	dc.width = W;
	dc.height = H;
	dc.mem.ptr = arena_ptr;
	dc.mem.watch = arena_watch;
	dc.mem.written = arena_written;
	wl_d3d8_set_pointlit_old(cpu_lamp);
	(void)wl_d3d8_create(&dc, &dev);
	wl_d3d8_set_vbcache(dev, 2048u);
	wl_d3d8_set_viewport(dev, &vp);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	return dev;
}

static void dev_close(WlD3d8Device *dev)
{
	wl_d3d8_destroy(dev);
	wl_d3d8_set_pointlit_old(false);
	wl_gxsoft_detach();
	wl_gx_shutdown();
}

/*
 * frames of the draws (draws_of) in look s, the old way or the new;
 * default_budget: FFXI_GX_ZONE_BUILD_KB and FFXI_GX_ZONE_KB as shipped (else a
 * budget and cap that take the whole zone at its first frame)
 */
static uint32_t draw_frames(enum Look s, int new_way, struct Run *run,
			    int frames, int default_budget)
{
	memset(run, 0, sizeof(*run));
	g_dim = s == L_HALF;
	write_zone();
	if (new_way) {
		setenv("FFXI_GX_ZONE", "1", 1);
		if (!default_budget)
			setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1),
				setenv("FFXI_GX_ZONE_KB", "8192", 1);
		gxzone_setup();
	}
	g_words_calls = 0;
	WlD3d8Device *dev = dev_open(s == L_CPU);

	for (int f = 0; f < frames; ++f) {
		float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a),
		      m = s == L_MIRRORED ? -1.0f : 1.0f;
		const float world[16] = { m * ca, 0,	-m * sa, 0, 0,	1,
					  0,	  0,	sa,	 0, ca, 0,
					  0.1f,	  0.2f, 5.0f,	 1 };
		wl_d3d8_set_transform(dev, 6, world);
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		if (new_way)
			gxzone_frame();
		uint32_t old0 = run->old_path,
			 wait0 = (uint32_t)run->st.waiting;
		for (uint32_t d = 0; d < g_ndraws; ++d) {
			const struct ZDraw *z = &g_draws[d];
			uint32_t n = gxz_vertices(z->prim, z->count),
				 xprim = z->prim + 1;
			look(dev, s);
			wl_d3d8_set_fvf(dev, 0x152u);
			const struct GfxNative *x =
				new_way && g_zone ?
					g_zone(z->vb, z->mem, z->size, z->first,
					       z->prim, z->count) :
					NULL;
			if (x) {
				/*
				 * (gfx_gx.c's zone_draw: zone_ready, the state
				 * (set above, on the device), zone_device_draw)
				 */
				struct GfxNative y = *x;

				g_glue_words = x->words;
				y.words = counted_words;
				if (zone_ready(&y, n, 0x152u, &run->st) &&
				    zone_device_draw(dev, &y, xprim, n,
						     wl_gx_frame_index(),
						     &run->st))
					continue;
			}
			run->old_path += new_way;
			wl_d3d8_set_stream_source(dev, 0, z->mem, 36);
			wl_d3d8_draw_vertices(dev, xprim, z->first, n);
		}
		run->last_old = run->old_path - old0;
		run->last_waiting = (uint32_t)run->st.waiting - wait0;
		wl_d3d8_present(dev);
		(void)wl_d3d8_read_frame(dev, g_frame, W, H);
	}
	run->words_calls = g_words_calls;
	for (uint32_t i = 0; i < (uint32_t)W * H; ++i)
		run->lit += (g_frame[4 * i] | g_frame[4 * i + 1] |
			     g_frame[4 * i + 2]) != 0;
	dev_close(dev);
	if (new_way) {
		/*
		 * (every list given back: the pause drops the cache's entries,
		 * their lists through native_release)
		 */
		(void)gxzone_pause(1);
		unsetenv("FFXI_GX_ZONE");
		unsetenv("FFXI_GX_ZONE_BUILD_KB");
		unsetenv("FFXI_GX_ZONE_KB");
	}
	return run->lit;
}

/*
 * the old way's picture and the new's, compared byte by byte: the bytes that
 * differ
 */
static uint32_t compare(enum Look s, struct Run *nw, int frames,
			int default_budget, uint32_t *lit_old,
			uint32_t *lit_new, uint32_t *worst)
{
	static uint8_t ref[W * H * 4];
	struct Run old;
	*lit_old = draw_frames(s, 0, &old, frames, 0);
	memcpy(ref, g_frame, sizeof(ref));
	*lit_new = draw_frames(s, 1, nw, frames, default_budget);
	uint32_t n = 0;
	*worst = 0;
	for (uint32_t i = 0; i < sizeof(ref); ++i) {
		uint32_t d = ref[i] > g_frame[i] ?
				     (uint32_t)(ref[i] - g_frame[i]) :
				     (uint32_t)(g_frame[i] - ref[i]);
		n += d != 0;
		*worst = d > *worst ? d : *worst;
	}
	return n;
}

static void test_picture(void)
{
	char what[200];

	draws_of(0);
	for (int s = 0; s < L_COUNT; ++s) {
		struct Run nw;
		uint32_t lit_old, lit, worst,
			n = compare((enum Look)s, &nw, 3, 0, &lit_old, &lit,
				    &worst);
		printf("picture, %s: %u pixels lit (the old way %u), %u of %u bytes differ, at most by %u; lists made %u, called %u, sent %u; the old path %u (the device refused %u); vertices read for recordings %u times\n",
		       LOOKS[s], lit, lit_old, n, W * H * 4, worst,
		       (unsigned int)nw.st.lists_made,
		       (unsigned int)nw.st.list_calls, (unsigned int)nw.st.sent,
		       nw.old_path, (unsigned int)nw.st.refused,
		       nw.words_calls);
		snprintf(
			what, sizeof(what),
			"%s: the new way's picture the old way's, byte for byte",
			LOOKS[s]);
		check(lit_old > 4000 && lit == lit_old && n == 0, what);
		snprintf(
			what, sizeof(what), "%s: %s", LOOKS[s],
			s == L_CPU ?
				"the processor's lamp: every draw the old path, no vertex read for a recording" :
				"a list a draw, made once and called at every frame, its vertices read once");
		const uint32_t made = (uint32_t)nw.st.lists_made,
			       called = (uint32_t)nw.st.list_calls;
		if (s == L_CPU)
			check(made == 0 && nw.old_path == 3 * g_ndraws &&
				      nw.st.refused == 3 * g_ndraws &&
				      nw.words_calls == 0,
			      what);
		else if (s == L_STRADDLE)
			/*
			 * (the device's choice for each draw from its box: GX's
			 * lamp where it can, the processor's elsewhere, as the
			 * old path's)
			 */
			check(made >= 1 && made + nw.old_path / 3 == g_ndraws &&
				      called == 3 * made && nw.st.sent == 0 &&
				      nw.words_calls == made,
			      what);
		else
			check(made == g_ndraws && called == 3 * g_ndraws &&
				      nw.old_path == 0 && nw.st.sent == 0 &&
				      nw.words_calls == made,
			      what);
	}
	/*
	 * at the default budget (256 KB a frame) with the lamp straddling the
	 * model: the draws the device refuses spend none of it, so that by the
	 * fourth frame every draw it takes is drawn from its list, nothing
	 * waits
	 */
	{
		struct Run nw;
		uint32_t lit_old, lit, worst,
			n = compare(L_STRADDLE, &nw, 6, 1, &lit_old, &lit,
				    &worst);
		printf("picture, %s at the default budget: %u bytes differ; lists made %u, the last frame's old path %u (waiting %u); refused %u; vertices read for recordings %u times\n",
		       LOOKS[L_STRADDLE], n, (unsigned int)nw.st.lists_made,
		       nw.last_old, nw.last_waiting,
		       (unsigned int)nw.st.refused, nw.words_calls);
		check(n == 0 && nw.st.lists_made >= 1 && nw.last_waiting == 0 &&
			      nw.words_calls == nw.st.lists_made &&
			      nw.st.lists_made + nw.last_old == g_ndraws,
		      "the default budget, a lamp straddling: refused draws read nothing, every draw taken has its list");
		n = compare(L_CPU, &nw, 4, 1, &lit_old, &lit, &worst);
		check(n == 0 && nw.words_calls == 0 && nw.st.waiting == 0,
		      "the default budget, the processor's lamp: nothing read, nothing waits");
	}
	/*
	 * (brightvtx) the bright look: off, every draw refused for its lights
	 * (the processor's, the old path); on, the first frame's begins refused
	 * and the entries' normals and colours made, from the second every draw
	 * its list, at half by the vertices given; the old way's draws (the
	 * vertices fetched) decided alike: the pictures byte for byte
	 */
	{
		struct Run nw;
		uint32_t lit_old, lit, worst,
			n = compare(L_BRIGHT, &nw, 3, 0, &lit_old, &lit,
				    &worst);
		printf("picture, brightvtx off: %u bytes differ; lists made %u, the old path %u (refused %u)\n",
		       n, (unsigned int)nw.st.lists_made, nw.old_path,
		       (unsigned int)nw.st.refused);
		check(lit_old > 4000 && n == 0 && nw.st.lists_made == 0 &&
			      nw.old_path == 3 * g_ndraws &&
			      nw.st.refused == 3 * g_ndraws,
		      "brightvtx off: the bright look every draw the processor's, the old path");
		wl_d3d8_set_brightvtx(1u);
		n = compare(L_BRIGHT, &nw, 3, 0, &lit_old, &lit, &worst);
		wl_d3d8_set_brightvtx(0u);
		printf("picture, brightvtx on: %u pixels lit (the old way %u), %u bytes differ; lists made %u, called %u, the old path %u (refused %u)\n",
		       lit, lit_old, n, (unsigned int)nw.st.lists_made,
		       (unsigned int)nw.st.list_calls, nw.old_path,
		       (unsigned int)nw.st.refused);
		/*
		 * (a draw with a vertex lit past 1 stays the processor's at
		 * every frame: the rest lists from the second frame)
		 */
		const uint32_t made = (uint32_t)nw.st.lists_made,
			       kept = g_ndraws - made;
		check(lit_old > 4000 && lit == lit_old && n == 0 &&
			      made >= g_ndraws / 2 &&
			      nw.st.list_calls == 2 * made &&
			      nw.old_path == g_ndraws + 2 * kept &&
			      nw.st.refused == nw.old_path,
		      "brightvtx on: refused once (the normals and colours made), then every draw whose vertices allow it its list; byte for byte");
	}
	/* the mutation: the colour not swizzled shows */
	{
		static uint8_t ref[W * H * 4];
		struct Run old, nw;
		(void)draw_frames(L_UNLIT, 0, &old, 3, 0);
		memcpy(ref, g_frame, sizeof(ref));
		g_noswizzle = 1;
		(void)draw_frames(L_UNLIT, 1, &nw, 3, 0);
		g_noswizzle = 0;
		check(memcmp(ref, g_frame, sizeof(ref)) != 0,
		      "the mutation: the colour's bytes not swizzled, another picture");
	}
	/*
	 * the wide strip: its chunks' seams (vertices 766-769, 1532-1535) on
	 * the screen
	 */
	draws_of(1);
	static const enum Look wl[] = { L_UNLIT, L_SUN, L_MIRRORED };

	for (unsigned int i = 0; i < ARRAY_SIZE(wl); ++i) {
		struct Run nw;
		uint32_t lit_old, lit, worst,
			n = compare(wl[i], &nw, 2, 0, &lit_old, &lit, &worst);
		printf("picture, the wide strip, %s: %u pixels lit (the old way %u), %u bytes differ; lists made %u, called %u\n",
		       LOOKS[wl[i]], lit, lit_old, n,
		       (unsigned int)nw.st.lists_made,
		       (unsigned int)nw.st.list_calls);
		snprintf(
			what, sizeof(what),
			"the wide strip, %s: its seams drawn, the old way's picture byte for byte",
			LOOKS[wl[i]]);
		check(lit_old > 20000 && n == 0 && nw.st.lists_made == 1 &&
			      nw.st.list_calls == 2,
		      what);
	}
}

/*
 * the device's mark of a direct list: recorded lit with the material's colour
 * and one stage ([position normal texcoord]: 8 words), not called unlit with
 * the vertex's colour and two stages ([position colour texcoord texcoord]: 8
 * words too, the same shape where a run of direct words is packed by its total)
 */
static void look_tag(WlD3d8Device *dev, int b)
{
	look(dev, L_SUN);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 0u);
	if (!b) {
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE,
					 0u);
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE,
					 0u);
		return;
	}
	WlD3d8Image im;

	memset(&im, 0, sizeof(im));
	im.key = 0x5000u;
	im.data_va = TEX;
	im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 0u);
	wl_d3d8_set_texture(dev, 1, &im);
	/* MODULATE */
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP, 4u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG2, 1u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_TEXCOORDINDEX, 0u);
	wl_d3d8_set_texture_stage_state(dev, 2, WL_D3D8_TSS_COLOROP, 1u);
}

static void test_tag(void)
{
	g_dim = 0;
	write_zone();
	WlD3d8Device *dev = dev_open(0);
	const float world[16] = { 1, 0, 0, 0, 0,    1,	  0,	0,
				  0, 0, 1, 0, 0.1f, 0.2f, 5.0f, 1 };
	wl_d3d8_set_transform(dev, 6, world);
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	const uint32_t n = STRIP_VERTS;
	uint32_t *w = (uint32_t *)malloc((size_t)n * 36);

	memcpy(w, g_ref_b, (size_t)n * 36);
	WlD3d8External e;

	memset(&e, 0, sizeof(e));
	e.direct = true;
	e.has_color = true;
	e.box_known = true;
	e.box_lo[0] = e.box_lo[1] = e.box_lo[2] = -3.0f;
	e.box_hi[0] = e.box_hi[1] = e.box_hi[2] = 3.0f;
	e.color_hi[0] = e.color_hi[1] = e.color_hi[2] = 1.0f;
	WlD3d8External a = e;

	a.position = w;
	a.normal = w + 3;
	a.color = w + 6;
	a.texcoord = w + 7;
	a.position_stride = a.normal_stride = a.color_stride =
		a.texcoord_stride = 36;
	unsigned int why = 0;
	WlGxDirectList la;
	void *mem = NULL;

	memset(&la, 0, sizeof(la));
	look_tag(dev, 0);
	wl_d3d8_set_fvf(dev, 0x152u);
	int rec = 0;

	if (wl_d3d8_external_begin(dev, &e, &why)) {
		uint32_t room = wl_d3d8_external_room_direct(dev, 6, n);

		rec = room && posix_memalign(&mem, 32, room) == 0 &&
		      wl_d3d8_external_record_direct(dev, &a, 6, n, mem, room,
						     &la) &&
		      wl_d3d8_external_call(dev, &la);
		wl_d3d8_external_end(dev);
	}
	check(rec && la.tag != 0,
	      "the tag: a direct list recorded lit, one stage, marked");
	look_tag(dev, 1);
	wl_d3d8_set_fvf(dev, 0x152u);
	int other = wl_d3d8_external_begin(dev, &e, &why), same_shape = 0,
	    called = 0;
	if (other) {
		same_shape = wl_gx_direct_list_shape() == la.shape;
		called = wl_d3d8_external_call(dev, &la);
		wl_d3d8_external_end(dev);
	}
	printf("the tag: unlit, two stages, the vertex's colour: begun %d, the same shape as the list's %d, called %d\n",
	       other, same_shape, called);
	check(other && same_shape && !called,
	      "the tag: under other items of the same shape (the same words in all), not called");
	look_tag(dev, 0);
	wl_d3d8_set_fvf(dev, 0x152u);
	called = 0;
	if (wl_d3d8_external_begin(dev, &e, &why))
		called = wl_d3d8_external_call(dev, &la),
		wl_d3d8_external_end(dev);
	check(called, "the tag: under its own items, called");
	wl_d3d8_present(dev);
	dev_close(dev);
	free(mem);
	free(w);
}

int main(void)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	g_ref_big = (uint32_t (*)[9])calloc(BIG, 36);
	write_zone();
	test_core();
	write_zone();
	test_glue();
	test_picture();
	test_tag();
	printf("gxzone-test: %d checks, %d failed\n", g_checks, g_fails);
	if (g_fails)
		return 1;
	printf("gxzone-test: %d checks passed\n", g_checks);
	return 0;
}
