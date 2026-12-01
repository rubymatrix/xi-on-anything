/*
 * The packet runtime for the characters: tools/build_wii.py
 * gxcpkt-test, on the host and (--be) on 32-bit big-endian PowerPC under
 * qemu-ppc.
 *
 * A synthetic character mesh (a grid of vertices with normals and coordinates,
 * its mirrored half, three segments: a triangle list, strips, a list) drawn as
 * stage B's groups by actors (each its own world, lights, tint and per-group
 * material factor) through xiwl's Direct3D 8 device on wl/gxsoft, from the same
 * start, three ways:
 *  - A, today's stage B (gfx_gx.c's native_group_body: the state set as
 *    set_stages, set_raster and set_lighting set it, the external draw begun by
 *    index, each half's arrays and the segment's list called);
 *  - B, the runtime: the test's front (a way per segment holding the group's
 *    tag, the light set's half, the record's handle) finds the record; a hit
 *    drawn by gfx_gx_cpkt.h's cpkt_draw (xiwl's wl_d3d8_cpkt_draw, the host's
 *    model of the lists), the state not set at all; a miss the whole path with
 *    a capture (cpkt_begin, cpkt_first, cpkt_end), the way bound to the record
 *    it made or found;
 *  - C, B with the dry check of every hit, from a full reload and as the
 *    segment left GX in turn: the hit's state and first half's arrays sent (no
 *    list called), GX's state kept, the second half's arrays set and kept, the
 *    segment closed; the whole path then draws the group, its light set
 *    compared with the kept one by the device, its key with the record's, and
 *    GX's state at its first primitive and its second half's arrays compared
 *    with the hit's.
 * For each scene the pictures A, B and C byte for byte, GX's state at every
 * primitive (its fields, the arrays) A's and B's in order, every dry draw
 * compared and none different. The mutations, each found by the picture or the
 * state and by the dry check. The last line: "gxcpkt-test: <n> checks passed"
 * or the failures' count.
 */
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8.h"
#include "gfx.h"
#include "guest.h"
#include "runtime.h"

#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_direct_list.h"
#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

#pragma GCC diagnostic ignored "-Wunused-function"

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

enum {
	/*
	 * (P3 round 2: 4, a group's first frame the whole path's with
	 * nothing captured until its light set is known)
	 */
	MEM = 1u << 20,
	COLS = 12,
	ROWS = 10,
	NV = COLS * ROWS,
	TEX_A = 0x40000,
	TEX_B = 0x41000,
	W = 256,
	H = 192,
	FRAMES = 4,
	ACTORS = 3,
	GROUPS = 3,
	PRIMS = 8192,
	MAXIDX = 2048
};

static int g_checks, g_fails;
static void check(int ok, const char *what)
{
	++g_checks;
	if (!ok) {
		++g_fails;
		printf("FAIL: %s\n", what);
	}
}

static char g_log[8192];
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
	return 0;
}

/* gfx_gx.c's list node (the slot's chain of lists by shape) */
struct NativeList {
	WlGxDirectList gl;
	void *mem;
	uint32_t bytes, gx_frame;
	struct NativeList *next;
	struct NativeList *alt;
	uint8_t zone;
};
static uint32_t g_room_kb = 0xFFFFFFFFu;
static uint32_t room_probe(void)
{
	return g_room_kb;
}

#include "gfx_gx_zone.h"
#include "gfx_gx_zone4.h"
#include "gfx_gx_cpkt.h"
#include "gfx_gx_palskin.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

uint32_t (*gxroom_probe)(void) = room_probe;

static void native_release(void *list)
{
	for (struct NativeList *l = (struct NativeList *)list; l;) {
		struct NativeList *alt = l->alt;

		free(l->mem);
		free(l);
		l = alt;
	}
}
static const struct D3d8NativeBackend g_be = { native_release, NULL, NULL, NULL,
					       NULL };
const struct D3d8NativeBackend *d3d8_native_backend_get(void)
{
	return &g_be;
}

static uint32_t fword(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/* the mesh */
static float g_pos[2][NV * 3] __attribute__((aligned(32))),
	g_nrm[2][NV * 3] __attribute__((aligned(32)));
static float g_tex[NV * 2] __attribute__((aligned(32)));
static uint32_t g_idx[MAXIDX];
static struct GfxNativeOp g_ops[GROUPS][4];
static uint32_t g_nops[GROUPS];
static void *g_slot[GROUPS]; /* (each segment's list chain) */
static uint8_t g_committed[2];
static float g_box[2][6];
static struct GfxNative g_x[GROUPS], g_hx[GROUPS];

static void mesh_make(void)
{
	for (int r = 0; r < ROWS; ++r)
		for (int c = 0; c < COLS; ++c) {
			const int v = r * COLS + c;
			const float x = -1.0f + 2.0f * (float)c / (COLS - 1),
				    y = -1.2f + 2.4f * (float)r / (ROWS - 1);
			const float z = 0.3f * sinf(1.7f * x) * cosf(1.3f * y);
			const float nx = -0.51f * cosf(1.7f * x) *
					 cosf(1.3f * y),
				    ny = 0.39f * sinf(1.7f * x) *
					 sinf(1.3f * y);
			const float l = sqrtf(nx * nx + ny * ny + 1.0f);

			for (int h = 0; h < 2; ++h) {
				/* (the mirrored half: x negated) */
				const float m = h ? -1.0f : 1.0f;

				g_pos[h][3 * v] = m * x + (h ? -0.15f : 0.15f);
				g_pos[h][3 * v + 1] = y;
				g_pos[h][3 * v + 2] = z;
				g_nrm[h][3 * v] = m * nx / l,
					     g_nrm[h][3 * v + 1] = ny / l,
					     g_nrm[h][3 * v + 2] = -1.0f / l;
			}
			g_tex[2 * v] = 1.3f * (float)c / (COLS - 1) - 0.1f,
				  g_tex[2 * v + 1] =
					  1.1f * (float)r / (ROWS - 1);
		}
	for (int h = 0; h < 2; ++h) {
		float *b = g_box[h];

		b[0] = b[1] = b[2] = 1e9f;
		b[3] = b[4] = b[5] = -1e9f;
		for (int v = 0; v < NV; ++v)
			for (int k = 0; k < 3; ++k)
				b[k] = g_pos[h][3 * v + k] < b[k] ?
					       g_pos[h][3 * v + k] :
					       b[k],
				b[3 + k] = g_pos[h][3 * v + k] > b[3 + k] ?
						   g_pos[h][3 * v + k] :
						   b[3 + k];
	}
	/*
	 * group 0: rows 0-2 a triangle list (two ops); group 1: rows 3-6 strips
	 * (an op a row); group 2: rows 7-9 a list
	 */
	uint32_t n = 0;

	for (int g = 0; g < GROUPS; ++g)
		g_nops[g] = 0;
	for (int r = 0; r < ROWS - 1; ++r) {
		const int g = r < 3 ? 0 : r < 6 ? 1 : 2;
		struct GfxNativeOp *op = NULL;

		if (g == 1 || g_nops[g] == 0 || (g == 0 && r == 1)) {
			op = &g_ops[g][g_nops[g]++];
			op->prim = g == 1 ? 5u : 4u, op->first = n,
			op->count = 0, op->lo = 0xFFFFFFFFu, op->hi = 0;
		} else
			op = &g_ops[g][g_nops[g] - 1];
		for (int c = 0; c + 1 < COLS; ++c) {
			const uint32_t a = (uint32_t)(r * COLS + c), b = a + 1,
				       d = a + COLS, e = d + 1;
			if (g == 1) {
				if (c == 0)
					g_idx[n++] = a, g_idx[n++] = d,
					op->count += 2;
				g_idx[n++] = b;
				g_idx[n++] = e;
				op->count += 2;
			} else
				g_idx[n++] = a, g_idx[n++] = b, g_idx[n++] = d,
				g_idx[n++] = b, g_idx[n++] = e, g_idx[n++] = d,
				op->count += 6;
		}
		for (uint32_t k = op->first; k < op->first + op->count; ++k)
			op->lo = g_idx[k] < op->lo ? g_idx[k] : op->lo,
			op->hi = g_idx[k] > op->hi ? g_idx[k] : op->hi;
	}
	for (int g = 0; g < GROUPS; ++g) {
		struct GfxNative *x = &g_x[g];

		memset(x, 0, sizeof(*x));
		struct GfxNative *hx = &g_hx[g];

		memset(hx, 0, sizeof(*hx));
		hx->pos = (const uint32_t *)(const void *)g_pos[1],
		hx->nrm = (const uint32_t *)(const void *)g_nrm[1],
		hx->tex = (const uint32_t *)(const void *)g_tex;
		hx->nverts = NV, hx->box = g_box[1],
		hx->committed = &g_committed[1];
		x->pos = (const uint32_t *)(const void *)g_pos[0],
		x->nrm = (const uint32_t *)(const void *)g_nrm[0],
		x->tex = (const uint32_t *)(const void *)g_tex;
		x->nverts = NV, x->box = g_box[0],
		x->committed = &g_committed[0];
		x->list = &g_slot[g], x->nops = g_nops[g], x->ops = g_ops[g],
		x->idx = g_idx, x->half = hx;
	}
}

/*
 * the palette: the palette skin's groups (gfx_gx_palskin.h), the mesh's first
 * half's arrays as its bind columns, two slots (a vertex's row's parity), each
 * half's block composed for the matrices the draw loads, a list a segment and
 * shape (the loads, then the segment's primitives: each vertex its matrix byte,
 * then its indices)
 */
enum { PSLOTS = 2, PSETS = 4 };
static float g_bone[2][PSLOTS][3]
		   /*
		    * (half h, slot k: the half's mirror times the slot's bone)
		    */
		   [4];
static uint8_t *g_plist[GROUPS][3];
static uint32_t g_plist_bytes[GROUPS][3], g_plist_prims[GROUPS],
	g_plist_refs[GROUPS];
static struct {
	float P[12], N[9];
	int lit;
} g_pset[PSETS];
static float g_pblk[PSETS][2][PSLOTS * 24] __attribute__((aligned(32)));
static int g_npset, g_pact = -1;
static uint32_t g_pblocks_asked, g_pskins;
static struct GfxPalStats g_pst;
static struct GfxPalSkin g_pskin;
static struct GfxNative g_px[GROUPS], g_phx[GROUPS];
static uint8_t pal_slot(uint32_t v)
{
	return (uint8_t)((v / COLS) & 1u);
}
static void pal_put(uint8_t *b, uint32_t *n, uint32_t v)
{
	b[(*n)++] = (uint8_t)v;
}
static void pal_lists_make(void)
{
	for (int g = 0; g < GROUPS; ++g) {
		uint32_t refs = 0;

		for (uint32_t i = 0; i < g_nops[g]; ++i)
			refs += g_ops[g][i].count;
		g_plist_prims[g] = g_nops[g];
		g_plist_refs[g] = refs;
		for (int sh = 0; sh < 3; ++sh) {
			const uint32_t vb = 1u + 2u * (sh == 0 ? 3u :
						       sh == 1 ? 2u :
								 1u);
			const uint32_t room = (PSLOTS * 10u + g_nops[g] * 3u +
					       refs * vb + 31u) &
					      ~31u;
			uint8_t *b = (uint8_t *)aligned_alloc(32, room);
			uint32_t n = 0;

			memset(b, 0, room);
			for (uint32_t k = 0; k < PSLOTS; ++k) {
				const uint32_t pa = 12u * k,
					       na = 0x400u + 9u * k;
				pal_put(b, &n, 0x20), pal_put(b, &n, 0),
					pal_put(b, &n, k),
					pal_put(b, &n, 0xB0u | pa >> 8),
					pal_put(b, &n, pa & 0xFFu);
				if (sh == 0)
					pal_put(b, &n, 0x28), pal_put(b, &n, 0),
						pal_put(b, &n, k),
						pal_put(b, &n, 0x80u | na >> 8),
						pal_put(b, &n, na & 0xFFu);
			}
			for (uint32_t i = 0; i < g_nops[g]; ++i) {
				const struct GfxNativeOp *o = &g_ops[g][i];

				pal_put(b, &n,
					(o->prim == 4 ? 0x90u : 0x98u) |
						WL_GX_LIST_FORMAT),
					pal_put(b, &n, o->count >> 8),
					pal_put(b, &n, o->count & 0xFFu);
				for (uint32_t k = o->first;
				     k < o->first + o->count; ++k) {
					const uint32_t v = g_idx[k];

					pal_put(b, &n, 3u * pal_slot(v));
					for (uint32_t r = 0; r < (sh == 0 ? 3u :
								  sh == 1 ? 2u :
									    1u);
					     ++r)
						pal_put(b, &n, v >> 8),
							pal_put(b, &n,
								v & 0xFFu);
				}
			}
			g_plist[g][sh] = b;
			g_plist_bytes[g][sh] = room;
		}
	}
}
static const void *t_pal_list(void *owner, uint32_t seg, uint32_t shape,
			      uint32_t *bytes, uint32_t *prims, uint32_t *refs)
{
	(void)owner;
	if (seg >= GROUPS || shape > 2)
		return NULL;
	*bytes = g_plist_bytes[seg][shape], *prims = g_plist_prims[seg],
	*refs = g_plist_refs[seg];
	return g_plist[seg][shape];
}
/*
 * the halves' blocks for (P, N, lit), composed at its first ask in the actor's
 * draws (the mesh draw's: gxchars.c pk_blocks's rule)
 */
static int t_pal_blocks(void *owner, const float P[12], const float N[9],
			int lit, const float *out[2])
{
	static const float IDN[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	(void)owner;
	const float *Nn = lit ? N : IDN;
	++g_pblocks_asked;
	for (int k = 0; k < g_npset; ++k)
		if (g_pset[k].lit == lit &&
		    !memcmp(g_pset[k].P, P, sizeof(g_pset[k].P)) &&
		    !memcmp(g_pset[k].N, Nn, sizeof(g_pset[k].N)))
			return out[0] = g_pblk[k][0], out[1] = g_pblk[k][1], 1;
	const int k = g_npset < PSETS ? g_npset++ : PSETS - 1;

	memcpy(g_pset[k].P, P, sizeof(g_pset[k].P)),
		memcpy(g_pset[k].N, Nn, sizeof(g_pset[k].N)),
		g_pset[k].lit = lit;
	for (int h = 0; h < 2; ++h)
		for (int sl = 0; sl < PSLOTS; ++sl) {
			float *e = &g_pblk[k][h][24 * sl];
			const float (*B)[4] = g_bone[h][sl];

			memset(e, 0, 24 * sizeof(*e));
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 4; ++c)
					e[4 * r + c] =
						P[4 * r] * B[0][c] +
						P[4 * r + 1] * B[1][c] +
						P[4 * r + 2] * B[2][c] +
						(c == 3 ? P[4 * r + 3] : 0.0f);
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					e[12 + 3 * r + c] =
						Nn[3 * r] * B[0][c] +
						Nn[3 * r + 1] * B[1][c] +
						Nn[3 * r + 2] * B[2][c];
		}
	out[0] = g_pblk[k][0];
	out[1] = g_pblk[k][1];
	return 1;
}
/*
 * the old way's arrays for a group the palette leaves (gxchars.c pk_skin's):
 * today's, the mesh's halves
 */
static int t_pal_skin(void *owner, struct GfxNative *h0, struct GfxNative *h1);
static void pal_make(void)
{
	for (int h = 0; h < 2; ++h)
		for (int sl = 0; sl < PSLOTS; ++sl) {
			/*
			 * (slot 0 a small turn about y, slot 1 a turn the other
			 * way and a lift; the mirrored half x negated, as the
			 * mesh's)
			 */
			const float a = sl ? -0.12f : 0.09f, ca = cosf(a),
				    sa = sinf(a), m = h ? -1.0f : 1.0f;
			const float B[3][4] = { { m * ca, 0, m * sa,
						  m * 0.15f },
						{ 0, 1, 0, sl ? 0.04f : 0.0f },
						{ -sa, 0, ca, 0 } };
			memcpy(g_bone[h][sl], B, sizeof(B));
		}
	pal_lists_make();
	memset(&g_pskin, 0, sizeof(g_pskin));
	g_pskin.pos = (const uint32_t *)(const void *)g_pos[0],
	g_pskin.nrm = (const uint32_t *)(const void *)g_nrm[0];
	g_pskin.list = t_pal_list, g_pskin.blocks = t_pal_blocks,
	g_pskin.skin = t_pal_skin, g_pskin.st = &g_pst;
	for (int g = 0; g < GROUPS; ++g) {
		g_px[g] = g_x[g];
		g_phx[g] = g_hx[g];
		g_px[g].pos = g_phx[g].pos = g_pskin.pos,
		g_px[g].nrm = g_phx[g].nrm = g_pskin.nrm;
		g_px[g].box = g_phx[g].box = NULL,
		g_px[g].committed = g_phx[g].committed = NULL;
		g_px[g].pal = g_phx[g].pal = &g_pskin,
		g_px[g].pal_seg = (uint32_t)g;
		g_px[g].half = &g_phx[g];
	}
}
static int t_pal_skin(void *owner, struct GfxNative *h0, struct GfxNative *h1)
{
	(void)owner;
	++g_pskins;
	h0->pos = (const uint32_t *)(const void *)g_pos[0],
	h0->nrm = (const uint32_t *)(const void *)g_nrm[0], h0->box = g_box[0];
	h0->committed = &g_committed[0];
	if (h1) {
		h1->pos = (const uint32_t *)(const void *)g_pos[1],
		h1->nrm = (const uint32_t *)(const void *)g_nrm[1],
		h1->box = g_box[1];
		h1->committed = &g_committed[1];
	}
	return 1;
}

static void write_texture(uint32_t va, uint32_t salt)
{
	for (uint32_t t = 0; t < 16; ++t)
		wr32(va + 4 * t, 0xFF000000u |
					 ((t + salt) * 0x0F3355u & 0xFFFFFFu) |
					 0x404040u);
}

/* the device */
static uint8_t g_frame[W * H * 4];
static uint32_t g_wgen = 1;
static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	return va < MEM && bytes <= MEM - va ? rt_guest_base + va : NULL;
}
static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	return (void)ctx, (void)va, (void)bytes, g_wgen;
}
static bool arena_written(void *ctx, uint32_t va, uint32_t bytes,
			  uint32_t stamp)
{
	return (void)ctx, (void)va, (void)bytes, stamp != g_wgen;
}

static const float g_ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				   0, 0, 1, 0, 0, 0, 0, 1 };
static const float g_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};

static int g_soft =
	1; /* (the bench's: 0, no picture drawn, the processor's work alone) */
/*
 * the device's vertex shader at a group: gfx_draw's for stage B, the
 * declaration decl_of makes of the characters' streams (positions in stream 0,
 * the normal and the coordinates in stream 1: no FVF's), set before
 * native_group; g_fvf_vs 1: an FVF's (no vertex shader).
 */
static int g_fvf_vs;
static const uint32_t g_chars_decl[] = {
	0x20000000u, 0x40320000u, 0x20000001u,
	0x40320002u, 0x40220009u, 0xFFFFFFFFu,
};
static WlD3d8VertexShader *g_vs;
static WlD3d8Device *dev_open(void)
{
	static WlGxSoftConfig sc;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };

	memset(&sc, 0, sizeof(sc));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_host_tev_reset();
	if (g_soft)
		wl_gxsoft_attach(&sc);
	memset(&dc, 0, sizeof(dc));
	dc.width = W;
	dc.height = H;
	dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch,
	dc.mem.written = arena_written;
	(void)wl_d3d8_create(&dc, &dev);
	wl_d3d8_set_vbcache(dev, 2048u);
	wl_d3d8_set_viewport(dev, &vp);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	wl_d3d8_set_fvf(dev, 0x112u); /* XYZ | NORMAL | TEX1 */
	g_vs = NULL;
	if (!g_fvf_vs) {
		if (wl_d3d8_create_vertex_shader(dev, g_chars_decl,
						 sizeof(g_chars_decl) / 4, NULL,
						 0, &g_vs) != WL_OK ||
		    !g_vs)
			printf("FAIL: the characters' declaration not made\n"),
				++g_fails;
		wl_d3d8_set_vertex_shader(dev, g_vs);
	}
	return dev;
}

/* the scenes */
enum Scene {
	/*
	 * three actors, two directional lights, textured and untextured groups,
	 * stage 1 the second texture in group 2
	 */
	/*
	 * table fog, each actor's fog values and colour; stage 1 reading the
	 * texture factor, each actor's
	 */
	S_LIT,
	S_FOG,
	S_SHARE, /* two actors of one light set (one tint), the third another */
	S_HALF, /* lights past 1 (lightheadroom's half) for one actor */
	/* the camera turning: the lights' directions another every frame */
	/*
	 * a texture written in frame 2 (its copy made again: the record
	 * refused, captured again)
	 */
	/*
	 * another layer's GX write between two groups (the segment opened
	 * again: the epoch)
	 */
	/*
	 * each group's state chosen at random: lit or not, the textures, the
	 * alpha test, the cull, the z bias, the fog
	 */
	S_TURN,
	S_TEXW,
	S_TOUCH,
	S_MIX,
	S_EYE, /* S_LIT in the eye mode (GX's eye space the camera's) */
	/*
	 * the actors' groups alike but stage 1's texture, the second actor's
	 * alone (one segment's ways, two records)
	 */
	/*
	 * S_LIT's groups by the palette; group 1 (lit, no coordinate) refused
	 * by the palette's begin, left to the old way
	 */
	/*
	 * S_LIT's, the palette's and today's arrays' groups in turn within an
	 * actor (the palette's matrices forgotten between)
	 */
	S_TEX1,
	S_PAL,
	S_PALMIX,
	S_COUNT
};
static const char *const SCENES[S_COUNT] = { "lit",
					     "fog and the texture factor",
					     "a shared light set",
					     "the half",
					     "the camera turning",
					     "a texture written",
					     "GX written between",
					     "mixed",
					     "the eye mode",
					     "stage 1's texture by the actor",
					     "the palette",
					     "the palette and today's in turn" };
/*
 * whether the group is a palette group (its mesh drawn by the palette: struct
 * GfxNative.pal)
 */
static int pal_of(enum Scene s, int a, int g)
{
	return s == S_PAL || (s == S_PALMIX && ((a + g) & 1) == 0);
}

static int g_frame_no;
static int
	/*
	 * (bench <a|b> <groups>: that many groups drawn after the first frame)
	 */
	g_bench;
static uint32_t g_seed = 1;
struct Mix {
	uint8_t lit, tex0, tex1, atest, cull, zbias, fog, tfp;
};
static uint32_t hash3(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t h = a * 0x9E3779B1u ^ b * 0x85EBCA6Bu ^ c * 0xC2B2AE35u ^
		     g_seed * 0x27D4EB2Fu;
	h ^= h >> 15;
	h *= 0x2C1B3C6Du;
	h ^= h >> 12;
	return h;
}
static struct Mix mix_of(enum Scene s, int actor, int g)
{
	struct Mix m = {
		1, 1, g == 2, 0, 0, 0, s == S_FOG, s == S_FOG && g != 1
	};
	if (s != S_MIX) {
		/*
		 * (group 1 before a texture: stage 0's argument the
		 * diffuse)
		 */
		m.tex0 = g != 1;
		if (s == S_TEX1) {
			m.tex1 = actor == 1;
			m.tex0 = 1;
		}
		/*
		 * (the palette's lists take coordinate 0 alone:
		 * no stage 1's; one group lit with no
		 * coordinate, the palette's begin refuses)
		 */
		if (s == S_PAL || s == S_PALMIX)
			m.tex1 = 0,
			m.tex0 = !(s == S_PAL && actor == 2 && g == 1);
		return m;
	}
	const uint32_t h =
		hash3(0, (uint32_t)actor,
		      (uint32_t)g); /* (the frames alike: a still crowd's) */
	m.lit = (h & 7u) != 0, m.tex0 = (h >> 3 & 3u) != 0,
	m.tex1 = (h >> 5 & 1u), m.atest = (h >> 6 & 3u) == 0,
	m.cull = (h >> 8 & 1u);
	m.zbias = (h >> 9 & 3u) == 0 ? 2u : 0u, m.fog = (h >> 11 & 1u),
	m.tfp = (h >> 12 & 1u);
	return m;
}
/* the actor's world at frame f */
static void world_of(enum Scene s, int f, int a, float w[16])
{
	const float ang = 0.4f + (s == S_TURN ? 0.0f : 0.03f * (float)f) +
			  0.5f * (float)a,
		    ca = cosf(ang), sa = sinf(ang);
	const float k = 0.55f + 0.05f * (float)a;
	const float v[16] = { k * ca,
			      0,
			      -k * sa,
			      0,
			      0,
			      k,
			      0,
			      0,
			      k * sa,
			      0,
			      k * ca,
			      0,
			      -1.6f + 1.6f * (float)a,
			      0.1f * (float)(a - 1),
			      4.5f + 0.4f * (float)a,
			      1 };
	memcpy(w, v, sizeof(v));
}
/* the actor's light colour (the tint), the group's material factor */
static float sun_of(enum Scene s, int a)
{
	return s == S_HALF && a == 1 ? 1.4f :
	       s == S_SHARE	     ? (a < 2 ? 0.75f : 0.55f) :
				       0.5f + 0.15f * (float)a;
}
static float factor_of(int g)
{
	return g == 0 ? 1.0f : g == 1 ? 0.8f : 0.9f;
}
static void light_dir(enum Scene s, int which, float d[3])
{
	const float t = s == S_TURN ? 0.23f * (float)g_frame_no : 0.0f,
		    ct = cosf(t), st = sinf(t);
	const float a[3] = { 0.3f, -0.2f, 0.93f },
		    b[3] = { -0.6f, -0.5f, 0.62f };
	const float *v = which ? b : a;

	d[0] = v[0] * ct + v[2] * st, d[1] = v[1],
	d[2] = -v[0] * st + v[2] * ct;
}
static void per_of(enum Scene s, int a, int g, WlD3d8Z4Per *per)
{
	(void)g;
	per->fog_start = 2.0f + 0.5f * (float)a, per->fog_end = 9.0f + (float)a,
	per->fog_density = 1.0f;
	per->fog_color = s == S_FOG ? 0xFF406080u + 0x101010u * (uint32_t)a :
				      0xFF000000u;
	per->tfactor = 0xFF8090A0u - 0x00102030u * (uint32_t)a +
		       (uint32_t)g * 0x00050505u;
}

/*
 * the group's state, as gfx_gx.c's set_stages, set_raster and set_lighting give
 * the device (every draw of the whole path)
 */
static int
	/*
	 * (the test's mutations: the light set's key without the material
	 * factor)
	 */
	g_lkey_omit;
static int g_tag_omit; /* (the tag without stage 1's texture) */
static void state_of(WlD3d8Device *dev, enum Scene s, int a, int g)
{
	const struct Mix m = mix_of(s, a, g);
	WlD3d8Material mat;

	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = mat.diffuse[1] = mat.diffuse[2] = mat.diffuse[3] =
		1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 1.0f;
	wl_d3d8_set_material(dev, &mat);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, m.lit);
	const float f = factor_of(g), sun = sun_of(s, a);
	const uint32_t amb = (uint32_t)(0x30 + 0x10 * a) * 0x010101u;
	uint32_t ar = (uint32_t)((float)(amb & 255) * f);

	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT,
				 0xFF000000u | ar * 0x010101u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_COLORVERTEX, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_NORMALIZENORMALS, 1u);
	for (int k = 0; k < 2; ++k) {
		WlD3d8Light l;

		memset(&l, 0, sizeof(l));
		l.type = 3;
		const float c = (k ? 0.45f : 1.0f) * sun * f;

		l.diffuse[0] = c, l.diffuse[1] = c * 0.9f,
		l.diffuse[2] = c * 0.75f;
		light_dir(s, k, l.direction);
		wl_d3d8_set_light(dev, (uint32_t)k, &l);
		wl_d3d8_light_enable(dev, (uint32_t)k, 1);
	}
	WlD3d8Image im;

	memset(&im, 0, sizeof(im));
	im.key = 0x5000u;
	im.data_va = TEX_A;
	im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
	wl_d3d8_set_texture(dev, 0, m.tex0 ? &im : NULL);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP,
					4u); /* MODULATE */
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1,
					m.tex0 ? 2u : 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1,
					m.tex0 ? 2u : 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSU, 1u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSV, 1u);
	if (m.tex1 || m.tfp) {
		WlD3d8Image im1 = im;

		im1.key = 0x5100u;
		im1.data_va = TEX_B;
		wl_d3d8_set_texture(dev, 1, m.tex1 ? &im1 : NULL);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						4u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG1,
						1u);
		wl_d3d8_set_texture_stage_state(
			dev, 1, WL_D3D8_TSS_COLORARG2,
			m.tfp ? 3u : 2u); /* (TFACTOR, else the texture) */
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_ALPHAOP,
						3u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_ALPHAARG2,
						1u);
		/* (the walk's: set 0, as the game's tss(1, 0xb, 0)) */
		wl_d3d8_set_texture_stage_state(dev, 1,
						WL_D3D8_TSS_TEXCOORDINDEX, 0u);
		wl_d3d8_set_texture_stage_state(dev, 2, WL_D3D8_TSS_COLOROP,
						1u);
		wl_d3d8_set_texture_stage_state(dev, 2, WL_D3D8_TSS_ALPHAOP,
						1u);
	} else {
		wl_d3d8_set_texture(dev, 1, NULL);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						1u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_ALPHAOP,
						1u);
	}
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, m.atest);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAREF, 0x60u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAFUNC, 0x204u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZWRITEENABLE, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZBIAS, m.zbias);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE,
				 m.cull ? 0x901u : 0x900u);
	WlD3d8Z4Per per;

	per_of(s, a, g, &per);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGENABLE, m.fog);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGTABLEMODE, 3u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGSTART,
				 fword(per.fog_start));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGEND, fword(per.fog_end));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGDENSITY,
				 fword(per.fog_density));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGCOLOR, per.fog_color);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_TEXTUREFACTOR, per.tfactor);
}

/*
 * the group's tag (what the front's way holds: every value of the state but the
 * lights', the ambient, the fog's values and colour, the texture factor, the
 * world) and the light set's key (the lights' colours and directions, the
 * ambient, the material; the lighting)
 */
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;

	for (size_t i = 0; i < n; ++i)
		h = (h ^ b[i]) * 1099511628211ull;
	return h;
}
static uint64_t key_tag(enum Scene s, int a, int g, int omit)
{
	struct Mix m = mix_of(s, a, g);

	if (omit)
		m.tex1 = 0;
	uint32_t w[4] = { (uint32_t)g, (uint32_t)s == S_EYE,
			  (uint32_t)pal_of(s, a, g), 0 };
	return fnv(fnv(1469598103934665603ull, &m, sizeof(m)), w, sizeof(w));
}
/*
 * the tag (the mutation leaves stage 1's texture out of it) and the whole
 * path's key (gfx_gx.c's cpkt_key: every field, the tag's mutation not in it)
 */
static uint64_t tag_of(enum Scene s, int a, int g)
{
	return key_tag(s, a, g, g_tag_omit);
}
static uint64_t key_of(enum Scene s, int a, int g)
{
	return key_tag(s, a, g, 0);
}
static uint64_t lkey_of(enum Scene s, int a, int g)
{
	const struct Mix m = mix_of(s, a, g);

	if (!m.lit)
		return 0;
	float d[2][3];

	light_dir(s, 0, d[0]);
	light_dir(s, 1, d[1]);
	const float v[3] = { sun_of(s, a), g_lkey_omit ? 1.0f : factor_of(g),
			     (float)a };
	uint64_t h = fnv(1469598103934665603ull, v, sizeof(v));

	h = fnv(h, d, sizeof(d));
	return h ? h : 1;
}

/* GX's state at every primitive (gxzone4-test's fields, the arrays too) */
enum {
	F_LAYOUT,
	F_POSITION,
	F_TEXGEN,
	F_LIGHTS,
	F_PROJECTION,
	F_VIEW,
	F_RASTER,
	F_FOG,
	F_TEV,
	F_ARRAYS,
	F_PALETTE,
	F_COUNT
};
static const char *const FIELDS[F_COUNT] = {
	"layout",
	"position matrix",
	"generators",
	"lights",
	"projection",
	"viewport and scissor",
	"raster",
	"fog",
	"TEV program (its maps the logical ones)",
	"arrays",
	"the matrix palette"
};
struct Trace {
	uint64_t prims;
	uint64_t state[PRIMS][F_COUNT];
};
static struct Trace *g_trace;
static uint64_t arrays_now(void)
{
	const WlHostGxDirect *s = wl_host_gx_direct();
	const void *p[3] = { s->arrays[WL_GX_DIRECT_ARRAY_POSITION],
			     s->arrays[WL_GX_DIRECT_ARRAY_NORMAL],
			     s->arrays[WL_GX_DIRECT_ARRAY_TEXCOORD0] };
	const uint32_t st[3] = {
		s->array_strides[WL_GX_DIRECT_ARRAY_POSITION],
		s->array_strides[WL_GX_DIRECT_ARRAY_NORMAL],
		s->array_strides[WL_GX_DIRECT_ARRAY_TEXCOORD0]
	};
	const void *m[2];

	wl_host_gx_direct_matrix_arrays_now(&m[0], &m[1]); /* */
	return fnv(fnv(fnv(1469598103934665603ull, p, sizeof(p)), st,
		       sizeof(st)),
		   m, sizeof(m));
}
/*
 * pal: a palette group's dry compare (its whole path's state read after its
 * list's indexed loads, the dry draw's before any): the matrix palette's own
 * left out, the position matrix and the lights' normal matrix (slot 0's) and
 * slots 1-9
 */
static void state_now_m(uint64_t f[F_COUNT], int pal)
{
	const WlHostGxDirect *s = wl_host_gx_direct();
	const uint64_t h0 = 1469598103934665603ull;

	f[F_LAYOUT] = fnv(h0, &s->layout, sizeof(s->layout));
	f[F_POSITION] = pal ? 0 :
			      fnv(fnv(h0, &s->position_matrix_set,
				      sizeof(s->position_matrix_set)),
				  s->position_matrix,
				  sizeof(s->position_matrix));
	f[F_TEXGEN] = fnv(h0, s->texgen, sizeof(s->texgen));
	WlGxDirectLighting lg = s->lighting;

	if (pal)
		memset(lg.normal_matrix, 0, sizeof(lg.normal_matrix));
	f[F_LIGHTS] = s->layout.lit ? fnv(h0, &lg, sizeof(lg)) : 0;
	f[F_PALETTE] = pal ? 0 :
			     fnv(fnv(fnv(fnv(h0, &s->palette_set,
					     sizeof(s->palette_set)),
					 s->palette, sizeof(s->palette)),
				     &s->normals_set, sizeof(s->normals_set)),
				 s->normals, sizeof(s->normals));
	f[F_PROJECTION] = fnv(fnv(h0, s->projection, sizeof(s->projection)),
			      &s->orthographic, sizeof(s->orthographic));
	f[F_VIEW] = fnv(fnv(h0, s->viewport, sizeof(s->viewport)), s->scissor,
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
	f[F_RASTER] = fnv(h0, raster, sizeof(raster));
	f[F_FOG] = fnv(h0, &s->fog, sizeof(s->fog));
	/*
	 * (the TEV program with each stage's map as what it reads there: the
	 * maps' cache history differs after a segment's exit)
	 */
	const WlTevProgram *t = wl_host_tev_last();

	f[F_TEV] = 0;
	if (t) {
		WlTevProgram q = *t;
		uint64_t h = h0;

		for (unsigned int i = 0;
		     i < q.stage_count && i < WL_TEV_MAX_STAGES; ++i) {
			const uint32_t mp = q.stages[i].texmap;

			if (mp < 8) {
				const WlGxTexObj *o = &s->map_objects[mp];
				const uint32_t desc[5] = { o->width, o->height,
							   o->format, o->mips,
							   o->tlut };
				h = fnv(fnv(fnv(h, &s->map_kind[mp],
						sizeof(s->map_kind[mp])),
					    desc, sizeof(desc)),
					&s->samplers[mp],
					sizeof(s->samplers[mp]));
			}
			q.stages[i].texmap = mp < 8 ? 0 : (uint8_t)mp;
		}
		f[F_TEV] = fnv(fnv(h0, &q, sizeof(q)), &h, sizeof(h));
	}
	f[F_ARRAYS] = arrays_now();
}
static void state_now(uint64_t f[F_COUNT])
{
	state_now_m(f, 0);
}

/*
 * the dry check: the state the hit's dry draw left (its first half's arrays),
 * its second half's arrays; compared at the whole path's first primitive and at
 * its second half's first
 */
struct DryCounts {
	uint32_t compared, different, half_compared, half_different,
		first_field;
};
static int g_dry_armed,
	g_dry_pal; /* (g_dry_pal: a palette group's dry draw, state_now_m) */
static uint32_t
	/*
	 * (the whole path's first half's primitives: the next is its second
	 * half's first)
	 */
	g_dry_left;
static uint64_t g_dry_state[F_COUNT], g_dry_half;
static struct DryCounts *g_dry_run;
static void prim_hook(void *user, WlGxDirectPrim prim,
		      const WlGxDirectVertex *v, uint32_t count)
{
	(void)user;
	(void)prim;
	(void)v;
	(void)count;
	uint64_t f[F_COUNT];

	if (g_dry_armed && g_dry_run) {
		if (g_dry_armed == 1) {
			state_now_m(f, g_dry_pal);
			if (getenv("CPKT_DEBUG"))
				printf("  dry compare at frame %d: position %016llx/%016llx fog %016llx/%016llx\n",
				       g_frame_no,
				       (unsigned long long)f[F_POSITION],
				       (unsigned long long)
					       g_dry_state[F_POSITION],
				       (unsigned long long)f[F_FOG],
				       (unsigned long long)g_dry_state[F_FOG]);
			g_dry_run->compared++;
			for (unsigned int k = 0; k < F_COUNT; ++k)
				if (f[k] != g_dry_state[k]) {
					if (!g_dry_run->different++)
						g_dry_run->first_field = k + 1;
					break;
				}
			g_dry_armed = g_dry_half ? 2 : 0;
		} else if (g_dry_left == 0) {
			g_dry_run->half_compared++;
			g_dry_run->half_different += arrays_now() != g_dry_half;
			g_dry_armed = 0;
		}
		if (g_dry_left)
			g_dry_left--;
	}
	if (!g_trace)
		return;
	state_now(f);
	if (g_trace->prims < PRIMS)
		memcpy(g_trace->state[g_trace->prims], f, sizeof(f));
	g_trace->prims++;
}

/* the ways */
enum DrawWay {
	WAY_A, /* today's stage B */
	WAY_B, /* the runtime */
	WAY_C /* the runtime with the dry check of every hit */
};
struct TWay {
	uint64_t tag;
	uint32_t gen;
	uint16_t slot;
	uint8_t half, used;
};
struct TWays {
	struct TWay w[4];
	uint8_t mru;
};
struct Run {
	struct Trace trace;
	uint32_t groups, hits, misses, bound, refused, dry, pal_hits, pal_dry;
	struct DryCounts dc;
	WlD3d8PktStats pkt;
	WlD3d8CpktStats cs;
	struct GxCpktStats bs;
	uint32_t records;
};

static const uint32_t *g_last_pos;
/* the slot's list of the layout begun (gfx_gx.c's native_group_list) */
static const WlGxDirectList *group_list(WlD3d8Device *dev,
					const struct GfxNative *x)
{
	struct NativeList *l = (struct NativeList *)*x->list;

	for (struct NativeList *k = l; k; k = k->alt)
		if (k->gl.shape == wl_gx_direct_list_shape() && k->gl.bytes)
			return &k->gl;
	uint32_t prims[8], counts[8];
	const uint32_t *idx[8];

	for (uint32_t i = 0; i < x->nops; ++i)
		prims[i] = x->ops[i].prim == 4 ? 5u : 6u,
		counts[i] = x->ops[i].count, idx[i] = x->idx + x->ops[i].first;
	const uint32_t room =
		wl_d3d8_external_room_n(dev, x->nops, prims, counts);
	struct NativeList *nl =
		room ? (struct NativeList *)calloc(1, sizeof(*nl)) : NULL;
	if (nl && posix_memalign(&nl->mem, 32, room) == 0 &&
	    wl_d3d8_external_record_n(dev, x->nops, prims, idx, counts, nl->mem,
				      room, &nl->gl)) {
		nl->bytes = room;
		nl->alt = l;
		*x->list = nl;
		return &nl->gl;
	}
	if (nl) {
		free(nl->mem);
		free(nl);
	}
	return NULL;
}
static void ext_of(const struct GfxNative *x, WlD3d8External *e)
{
	memset(e, 0, sizeof(*e));
	e->position = x->pos;
	e->normal = x->nrm;
	e->texcoord = x->tex;
	e->position_stride = 12;
	e->normal_stride = 12;
	e->texcoord_stride = 8;
	e->box_known = true;
	memcpy(e->box_lo, x->box, 12);
	memcpy(e->box_hi, x->box + 3, 12);
}
/*
 * the whole path (native_group_body's), the capture's steps where the front
 * armed one (c non-NULL)
 */
static struct GfxDraw
	/*
	 * (the packet's head the capture keeps: zeroed, the test's own front
	 * reads none)
	 */
	g_gd;
static WlD3d8Device *g_tdev;
static int whole_body(WlD3d8Device *dev, struct GxCpkt *c,
		      const struct GfxNative *x, uint64_t key);
/*
 * the palette's steps around its list calls (gfx_gx.c's cpkt_pal_hook: the dry
 * check's matrices, the capture taken)
 */
static void t_pal_hook(void *ctx, unsigned int h, unsigned int halves,
		       int after)
{
	struct GxCpkt *c = (struct GxCpkt *)ctx;
	(void)halves;
	if (!after && h == 0)
		cpkt_dry_pal(c, g_tdev);
	if (after && h == 0)
		cpkt_first(c, &g_gd);
}
static int whole_path(WlD3d8Device *dev, struct GxCpkt *c, enum Scene s, int a,
		      int g, uint64_t key)
{
	float w[16];

	state_of(dev, s, a, g);
	world_of(s, g_frame_no, a, w);
	wl_d3d8_set_transform(dev, 6, w);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	if (pal_of(s, a, g)) {
		/* */
		const struct GfxNative *x = &g_px[g];
		const int cp = c && (c->pend || c->dry_want);

		if (c && c->pend)
			cpkt_begin(c, dev, key);
		g_tdev = dev;
		const struct PalskinHook hk = { t_pal_hook, c };
		struct GfxNative skx[2];
		int skinned = 0;
		const unsigned int left = palskin_group(
			dev, x, 0, 1, skx, &skinned, cp ? &hk : NULL);
		if (left && c && c->pend)
			cpkt_fell(c);
		if (!left)
			return 1;
		if (!skinned)
			return 0;
		return whole_body(dev, c, &skx[0], key);
	}
	return whole_body(dev, c, &g_x[g], key);
}
static int whole_body(WlD3d8Device *dev, struct GxCpkt *c,
		      const struct GfxNative *x, uint64_t key)
{
	if (c && c->pend)
		cpkt_begin(c, dev, key);
	WlD3d8External e;

	ext_of(x, &e);
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(dev, &e, &why)) {
		printf("  (begin refused: %s)\n", wl_d3d8_ext_why_name(why));
		return 0;
	}
	if (x->pos != g_last_pos) {
		wl_gx_direct_arrays_changed();
		g_last_pos = x->pos;
	}
	const WlGxDirectList *l = group_list(dev, x);

	for (uint32_t h = 0; h < 2 && l; ++h) {
		if (h) {
			WlD3d8External eh;

			ext_of(x->half, &eh);
			eh.texcoord = x->tex;
			(void)wl_d3d8_external_arrays(dev, &eh);
			g_last_pos = x->half->pos;
		}
		(void)wl_d3d8_external_call(dev, l);
		if (h == 0 && c)
			cpkt_first(c, &g_gd);
	}
	wl_d3d8_external_end(dev);
	return l != NULL;
}

static struct GxCpkt *g_c;
static uint32_t g_dry_n, g_dry_tick, g_dry_every = 4;
static void draw_group(WlD3d8Device *dev, enum DrawWay way, enum Scene s, int a,
		       int g, struct TWays *ws, struct Run *run)
{
	run->groups++;
	if (a != g_pact)
		g_npset = 0, g_pact = a; /* */
	if (way == WAY_A) {
		(void)whole_path(dev, NULL, s, a, g, 0);
		return;
	}
	const uint64_t tag = tag_of(s, a, g), lkey = lkey_of(s, a, g);
	const int sh = lkey ? wl_d3d8_cpkt_set_half(lkey) : 0;
	int sel = -1;

	for (int j = 0; j < 4 && sh >= 0; ++j)
		if (ws->w[j].used && ws->w[j].tag == tag &&
		    ws->w[j].half == (uint8_t)sh)
			sel = j;
	struct Z4Entry *rec =
		sel >= 0 ? (struct Z4Entry *)zp_get(g_c->tab, ws->w[sel].slot,
						    ws->w[sel].gen) :
			   NULL;
	const int pal = pal_of(s, a, g);

	if (rec && pal != (wl_d3d8_z4_rec_palette(rec->rec) >= 0)) {
		printf("FAIL: a way's record of the other kind (palette %d)\n",
		       pal),
			++g_fails;
		rec = NULL;
	}
	if (rec) {
		float wv[16];

		world_of(s, g_frame_no, a, wv);
		const struct Mix m = mix_of(s, a, g);
		WlD3d8Z4Per per;

		per_of(s, a, g, &per);
		const struct GfxNative *x = pal ? &g_px[g] : &g_x[g];
		WlD3d8CpktIn in;

		memset(&in, 0, sizeof(in));
		in.world = wv,
		in.inst = 0x80000000u | (uint32_t)(g_frame_no * 16 + a + 1),
		in.pass = 1, in.zbias = m.zbias, in.lkey = lkey;
		in.per = &per, in.texcoord = x->tex, in.halves = 2,
		in.inval0 = x->pos != g_last_pos;
		in.position[0] = x->pos, in.position[1] = x->half->pos,
		in.normal[0] = x->nrm, in.normal[1] = x->half->nrm;
		WlGxDirectList pl;

		if (pal) {
			/* */
			uint32_t bytes = 0, prims = 0, refs = 0;
			const void *data = t_pal_list(
				NULL, (uint32_t)g,
				(uint32_t)wl_d3d8_z4_rec_palette(rec->rec),
				&bytes, &prims, &refs);
			memset(&pl, 0, sizeof(pl));
			pl.data = data, pl.bytes = bytes, pl.primitives = prims,
			pl.vertices = refs,
			pl.shape = wl_d3d8_z4_rec_shape(rec->rec);
			in.list = &pl, in.blocks = t_pal_blocks,
			in.owner = NULL, in.inval0 = 0;
		}
		unsigned int why = 0;

		if (way == WAY_C && ++g_dry_tick >= g_dry_every) {
			/*
			 * (one hit in four: the hits between run as
			 * B's, so that the dry draw sees what the
			 * segment held)
			 */
			g_dry_tick = 0;
			/*
			 * (C8: gfx_gx_cpkt.h's cpkt_draw's dry draw, the host's
			 * GX state read in place of the register files)
			 */
			const WlGxDirectList *gl =
				pal ? &pl :
				      cpkt_glist(x, wl_d3d8_z4_rec_shape(
							    rec->rec));
			in.list = gl;
			wl_d3d8_pkt_dry_next((++g_dry_n & 1u) != 0);
			if (getenv("CPKT_DEBUG"))
				printf("  dry draw: frame %d actor %d group %d dry %u open %d\n",
				       g_frame_no, a, g,
				       (g_dry_n + 1) & 1u ? 1u : 2u,
				       wl_d3d8_pkt_open());
			if (gl && wl_d3d8_cpkt_draw(dev, rec->rec, &in, &why)) {
				state_now_m(g_dry_state, pal);
				wl_d3d8_cpkt_dry_half(dev, &in);
				g_dry_half = arrays_now();
				wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_DRY);
				if (!pal)
					g_last_pos = x->half->pos;
				g_dry_armed = 1, g_dry_pal = pal,
				g_dry_left = gl->primitives,
				g_dry_run = &run->dc;
				run->dry++;
				run->pal_dry += (uint32_t)pal;
				cpkt_arm_next(g_c, lkey, 0, 1, rec);
				g_c->dry_want = pal;
				g_c->dry_pal = pal; /* */
				(void)whole_path(dev, g_c, s, a, g,
						 key_of(s, a, g));
				g_c->dry_want = 0;
				cpkt_end(g_c,
					 wl_d3d8_z4_rec_half(rec->rec) ? 1 : 0);
				return;
			}
			wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		} else if (cpkt_draw(g_c, dev, x, rec, &in, 0, &why)) {
			/*
			 * (a palette group's leaves the arrays
			 * last drawn: its whole path's rule)
			 */
			if (!pal)
				g_last_pos = x->half->pos;
			run->hits++;
			run->pal_hits += (uint32_t)pal;
			if (getenv("CPKT_DEBUG"))
				printf("  hit: frame %d actor %d group %d palette %d\n",
				       g_frame_no, a, g, pal);
			ws->mru = (uint8_t)sel;
			return;
		}
		if (getenv("CPKT_DEBUG"))
			printf("  refused: %s\n", wl_d3d8_pkt_why_name(why));
		run->refused++;
	}
	/* a miss: the whole path with a capture, the way bound */
	run->misses++;
	if (getenv("CPKT_DEBUG"))
		printf("  miss: frame %d actor %d group %d: set half %d, way %d, record %p, refused why %u\n",
		       g_frame_no, a, g, sh, sel, (void *)rec,
		       (unsigned int)g_c->st.refused);
	int at = sel >= 0 ? sel : -1;

	for (int j = 0; j < 4 && at < 0; ++j)
		if (!ws->w[j].used)
			at = j;
	if (at < 0)
		at = (ws->mru + 1) % 4;
	cpkt_arm_next(g_c, lkey, 1, 0, rec);
	(void)whole_path(dev, g_c, s, a, g, key_of(s, a, g));
	const int half = lkey ? wl_d3d8_cpkt_set_half(lkey) : 0;

	cpkt_end(g_c, half);
	uint32_t gen = 0;
	unsigned int why = 0;
	const uint32_t slot = cpkt_taken(g_c, &gen, &why);

	if (getenv("CPKT_DEBUG"))
		printf("  bound: slot %u half %d why %u (took_why; the last texture refusal %s), store %u, cap made %llu, nocap %llu %llu %llu %llu, nolists %llu\n",
		       slot, half, why,
		       wl_d3d8_z4_texwhy_name(wl_d3d8_z4_texwhy_last()),
		       g_c->store.count, (unsigned long long)g_c->st.made,
		       (unsigned long long)g_c->st.nocap[2],
		       (unsigned long long)g_c->st.nocap[3],
		       (unsigned long long)g_c->st.nocap[4],
		       (unsigned long long)g_c->st.nocap[7],
		       (unsigned long long)g_c->st.nolists);
	if (slot && half >= 0) {
		ws->w[at].tag = tag, ws->w[at].half = (uint8_t)half,
		ws->w[at].slot = (uint16_t)slot, ws->w[at].gen = gen,
		ws->w[at].used = 1;
		ws->mru = (uint8_t)at;
		run->bound++;
	}
}

static void gx_touch(void)
{
	wl_gx_direct_blend(WL_GX_BM_BLEND, WL_GX_BL_SRCALPHA,
			   WL_GX_BL_INVSRCALPHA);
}

static void draw_scene(enum Scene s, enum DrawWay way, struct Run *run)
{
	memset(run, 0, sizeof(*run));
	g_wgen = 1;
	write_texture(TEX_A, 3);
	write_texture(TEX_B, 11);
	WlD3d8Device *dev = dev_open();

	for (int g = 0; g < GROUPS; ++g) {
		native_release(g_slot[g]);
		g_slot[g] = NULL;
	}
	g_c = (struct GxCpkt *)calloc(1, sizeof(*g_c));
	cpkt_init_a(g_c, 256u << 10, 64, 128, NULL);
	wl_d3d8_cpkt_reset();
	wl_d3d8_z4_reset();
	wl_d3d8_z4_enable(way != WAY_A);
	wl_d3d8_external_again_enable(false);
	/*
	 * (the host has no FIFO: the records' setters are the lists'
	 * model)
	 */
	wl_d3d8_pkt_model(way != WAY_A);
	wl_d3d8_set_eye_mode(s == S_EYE ? 1u : 0u);
	WlD3d8PktStats p0;
	WlD3d8CpktStats c0;

	wl_d3d8_pkt_stats(&p0);
	wl_d3d8_cpkt_stats(&c0);
	struct TWays ways[GROUPS];

	memset(ways, 0, sizeof(ways));
	g_last_pos = NULL;
	g_dry_n = 0;
	g_dry_tick = 0;
	g_pact = -1;
	g_npset = 0;
	g_trace = g_bench ? NULL : &run->trace;
	wl_host_gx_direct_hook(g_bench ? NULL : prim_hook, NULL);
	for (int f = 0; f < FRAMES; ++f) {
		g_frame_no = f;
		/*
		 * (round 2: frame 2, the records captured in frame 1, their
		 * light sets known from frame 0's)
		 */
		/*
		 * (the texture's bytes written: its copy made
		 * again, the records' refused)
		 */
		if (s == S_TEXW && f == 2)
			write_texture(TEX_A, 7), g_wgen++;
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		cpkt_frame(g_c);
		g_committed[0] = g_committed[1] = 0;
		for (int k = 0; k < ACTORS * GROUPS; ++k) {
			/*
			 * (S_SHARE: a group's actors in turn, the same record
			 * twice in a row: CONT)
			 */
			const int a = s == S_SHARE ? k % ACTORS : k / GROUPS,
				  g = s == S_SHARE ? k / ACTORS : k % GROUPS;
			draw_group(dev, way, s, a, g, &ways[g], run);
			if (s == S_TOUCH && g == 1)
				/*
				 * (another layer's write between two groups:
				 * the segment opened again)
				 */
				gx_touch();
		}
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
		wl_d3d8_present(dev);
		if (g_soft)
			(void)wl_d3d8_read_frame(dev, g_frame, W, H);
		if (g_bench && f == 0) {
			/*
			 * (the bench: past the first frame's captures, g_bench
			 * groups of the scene's in turn, every one a hit in B)
			 */
			wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f,
				      0);
			for (int k = 0; k < g_bench; ++k)
				draw_group(dev, way, s, (k / GROUPS) % ACTORS,
					   k % GROUPS, &ways[k % GROUPS], run);
			wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
			wl_d3d8_present(dev);
			break;
		}
	}
	wl_host_gx_direct_hook(NULL, NULL);
	g_trace = NULL;
	g_dry_run = NULL;
	g_dry_armed = 0;
	wl_d3d8_pkt_stats(&run->pkt);
	wl_d3d8_cpkt_stats(&run->cs);
	{
		uint64_t *q = (uint64_t *)&run->pkt;
		const uint64_t *q0 = (const uint64_t *)&p0;

		for (size_t k = 0; k < sizeof(run->pkt) / sizeof(uint64_t); ++k)
			q[k] -= q0[k];
		run->cs.draws -= c0.draws, run->cs.halves -= c0.halves,
			run->cs.sets_compared -= c0.sets_compared;
		run->cs.sets_different -= c0.sets_different;
		run->cs.captured -= c0.captured;
		for (unsigned int k = 0; k < WL_D3D8_CPKT_UNARM_COUNT; ++k)
			run->cs.unarmed[k] -= c0.unarmed[k];
		run->cs.pal_captured -= c0.pal_captured,
			run->cs.pal_draws -= c0.pal_draws,
			run->cs.pal_halves -= c0.pal_halves;
		run->cs.current_refused -= c0.current_refused;
	}
	run->bs = g_c->st;
	run->records = g_c->store.count;
	wl_d3d8_pkt_model(false);
	cpkt_flush(g_c);
	free(g_c->tab);
	free(g_c);
	g_c = NULL;
	if (g_vs)
		wl_d3d8_set_vertex_shader(dev, NULL),
			wl_d3d8_delete_vertex_shader(dev, g_vs), g_vs = NULL;
	wl_d3d8_destroy(dev);
	if (g_soft)
		wl_gxsoft_detach();
	wl_gx_shutdown();
}

static long trace_diff(const struct Trace *a, const struct Trace *b)
{
	const uint64_t n = a->prims < b->prims ? a->prims : b->prims;

	for (uint64_t i = 0; i < n && i < PRIMS; ++i)
		if (memcmp(a->state[i], b->state[i], sizeof(a->state[i])) !=
		    0) {
			char line[300];
			int at = snprintf(line, sizeof(line),
					  "  (primitive %llu: differs in",
					  (unsigned long long)i);
			for (unsigned int k = 0;
			     k < F_COUNT && at > 0 && at < (int)sizeof(line);
			     ++k)
				if (a->state[i][k] != b->state[i][k])
					at += snprintf(line + at,
						       sizeof(line) -
							       (size_t)at,
						       " %s;", FIELDS[k]);
			printf("%s)\n", line);
			return (long)i;
		}
	return a->prims == b->prims ? -1 : (long)n;
}
static uint32_t frame_diff(const uint8_t *ref)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < (uint32_t)W * H * 4; ++i)
		n += ref[i] != g_frame[i];
	return n;
}

static uint8_t g_ref[W * H * 4];

static struct Run g_ra, g_rb, g_rc;

static uint64_t unarmed_sum(const WlD3d8CpktStats *cs)
{
	uint64_t n = 0;

	for (unsigned int k = 0; k < WL_D3D8_CPKT_UNARM_COUNT; ++k)
		n += cs->unarmed[k];
	return n;
}

/*
 * every scene under the whole path's declaration (the console's), and two again
 * under an FVF (the device's vertex shader none)
 */
static void test_scenes(void)
{
	for (int i = 0; i < S_COUNT + 2; ++i) {
		const int s = i < S_COUNT ? i : i == S_COUNT ? S_LIT : S_MIX;

		g_fvf_vs = i >= S_COUNT;
		if (g_fvf_vs)
			printf("(under an FVF, no vertex shader:)\n");
		draw_scene((enum Scene)s, WAY_A, &g_ra);
		memcpy(g_ref, g_frame, sizeof(g_ref));
		draw_scene((enum Scene)s, WAY_B, &g_rb);
		const uint32_t pxb = frame_diff(g_ref);
		const long tb = trace_diff(&g_ra.trace, &g_rb.trace);

		draw_scene((enum Scene)s, WAY_C, &g_rc);
		const uint32_t pxc = frame_diff(g_ref);
		const long tc = trace_diff(&g_ra.trace, &g_rc.trace);
		const uint64_t *ex = g_rb.pkt.exits;
		char what[200];

		printf("%s: groups %u, B: hits %u, misses %u (bound %u, refused %u), records %u, segments %llu (exits: %llu moved, %llu kind), CONT %llu, lists called %llu, light sets %llu; C: dry %u, compared %u (different %u, the first field %u), second halves %u (different %u), sets compared %llu (different %llu), tag %llu; pixels B %u C %u; trace B %ld C %ld (primitives %llu)\n",
		       SCENES[s], g_rb.groups, g_rb.hits, g_rb.misses,
		       g_rb.bound, g_rb.refused, g_rb.records,
		       (unsigned long long)g_rb.pkt.enters,
		       (unsigned long long)ex[WL_D3D8_PKT_EXIT_MOVED],
		       (unsigned long long)ex[WL_D3D8_PKT_EXIT_KIND],
		       (unsigned long long)g_rb.pkt.cont,
		       (unsigned long long)g_rb.pkt.lists_called,
		       (unsigned long long)g_rb.pkt.set_loads, g_rc.dry,
		       g_rc.dc.compared, g_rc.dc.different, g_rc.dc.first_field,
		       g_rc.dc.half_compared, g_rc.dc.half_different,
		       (unsigned long long)g_rc.cs.sets_compared,
		       (unsigned long long)g_rc.cs.sets_different,
		       (unsigned long long)g_rc.bs.dry_tag, pxb, pxc, tb, tc,
		       (unsigned long long)g_ra.trace.prims);
		snprintf(what, sizeof(what),
			 "%s: B's picture A's, byte for byte", SCENES[s]);
		check(pxb == 0, what);
		snprintf(what, sizeof(what), "%s: C's picture A's", SCENES[s]);
		check(pxc == 0, what);
		snprintf(what, sizeof(what),
			 "%s: GX's state at every primitive, B's A's",
			 SCENES[s]);
		check(tb < 0, what);
		snprintf(what, sizeof(what),
			 "%s: GX's state at every primitive, C's A's",
			 SCENES[s]);
		check(tc < 0, what);
		snprintf(
			what, sizeof(what),
			"%s: B drew most groups by the runtime (hits past the first frame's)",
			SCENES[s]);
		/*
		 * (the camera turning: every set new every frame; mixed: its
		 * unlit groups never hits, its lit ones each actor's own
		 * record, made once the first frame has kept their sets)
		 */
		check(s == S_TURN ?
			      g_rb.hits == 0 :
			      g_rb.hits >= (s == S_MIX ? (g_rb.groups -
							  ACTORS * GROUPS) /
								 2 :
							 g_rb.groups / 2),
		      what);
		snprintf(
			what, sizeof(what),
			"%s: C's dry check compared every hit's state and second half, none different",
			SCENES[s]);
		check((g_rc.dry > 0 || s == S_TURN) &&
			      g_rc.dc.compared == g_rc.dry &&
			      g_rc.dc.different == 0 &&
			      g_rc.dc.half_compared == g_rc.dry &&
			      g_rc.dc.half_different == 0,
		      what);
		snprintf(
			what, sizeof(what),
			"%s: C's light sets compared (the lit dry draws'), none different; the tags complete",
			SCENES[s]);
		check(g_rc.cs.sets_different == 0 && g_rc.bs.dry_tag == 0 &&
			      g_rb.bs.incomplete == 0,
		      what);
		snprintf(what, sizeof(what),
			 "%s: every segment closed, the lazy word clear",
			 SCENES[s]);
		check(!wl_d3d8_pkt_open() && g_rb.pkt.lazy_exit == 0, what);
		if (s == S_TOUCH)
			check(g_rb.pkt.exits[WL_D3D8_PKT_EXIT_MOVED] > 0,
			      "GX written between: the segment opened again (the epoch)");
		if (s == S_TEXW)
			check(g_rb.bs.why[WL_D3D8_PKT_TEXTURE] > 0 &&
				      g_rb.refused > 0,
			      "a texture written: its records refused at the run, captured again");
		if (s == S_SHARE)
			check(g_rb.pkt.cont > 0,
			      "a shared light set: CONT of the records between actors");
		/* */
		printf("  captures: made %llu, not made: unarmed %llu (the device's by why: %llu), no begin %llu; not begun %llu\n",
		       (unsigned long long)g_rb.bs.made,
		       (unsigned long long)
			       g_rb.bs.nocap[WL_D3D8_Z4_NOCAP_UNARMED],
		       (unsigned long long)unarmed_sum(&g_rb.cs),
		       (unsigned long long)
			       g_rb.bs.nocap[WL_D3D8_Z4_NOCAP_NOBEGIN],
		       (unsigned long long)g_rb.bs.unbegun);
		/*
		 * (mixed's unlit groups: an unlit draw's colour words at each
		 * vertex, unarmed by them and drawn op by op, no list: "no
		 * begin")
		 */
		const uint64_t unarmed_ok =
			s == S_MIX ?
				g_rb.cs.unarmed[WL_D3D8_CPKT_UNARM_COLORS] :
				0;
		if (s == S_PAL || s == S_PALMIX) {
			/*
			 * the palette's groups: hits by palette records, the
			 * device's palette draws; the dry check's matrices
			 */
			printf("  palette: B hits %u (the device's palette draws %llu, halves %llu, palette records made %llu), captures given up %llu; C: palette dry draws %u, matrices compared %llu (different %llu)\n",
			       g_rb.pal_hits,
			       (unsigned long long)g_rb.cs.pal_draws,
			       (unsigned long long)g_rb.cs.pal_halves,
			       (unsigned long long)g_rb.cs.pal_captured,
			       (unsigned long long)g_rb.bs.pal_fell,
			       g_rc.pal_dry,
			       (unsigned long long)g_rc.bs.dry_pal_compared,
			       (unsigned long long)g_rc.bs.dry_pal_different);
			snprintf(
				what, sizeof(what),
				"%s: palette groups drawn by the runtime from palette records (a list call a half)",
				SCENES[s]);
			check(g_rb.pal_hits > 0 &&
				      g_rb.cs.pal_draws == g_rb.pal_hits &&
				      g_rb.cs.pal_halves ==
					      2u * g_rb.pal_hits &&
				      g_rb.cs.pal_captured > 0,
			      what);
			snprintf(
				what, sizeof(what),
				"%s: C's palette dry draws, the blocks' matrices the whole path's begin's (compared, none different)",
				SCENES[s]);
			check(g_rc.pal_dry > 0 &&
				      g_rc.bs.dry_pal_compared ==
					      g_rc.pal_dry &&
				      g_rc.bs.dry_pal_different == 0,
			      what);
			if (s == S_PAL)
				check(g_rb.bs.pal_fell > 0,
				      "the palette: group 1 (lit, no coordinate) left by the palette to the old way, its capture given up");
			check(g_rb.cs.current_refused == 0,
			      "the palette: today's records' lists set GX's current matrix back after a palette draw (none refused)");
			if (s == S_PALMIX && !g_fvf_vs) {
				/*
				 * (a record's lists that write no matrix
				 * indices, the device's mutation 5: its run
				 * after a palette draw refused before anything
				 * is sent, the whole path drawing it, its
				 * layout setting GX_PNMTX0 current: the picture
				 * and state A's)
				 */
				wl_d3d8_cpkt_mutation = 32u;
				draw_scene((enum Scene)s, WAY_B, &g_rb);
				wl_d3d8_cpkt_mutation = 0;
				const uint32_t pxm = frame_diff(g_ref);
				const long tm =
					trace_diff(&g_ra.trace, &g_rb.trace);
				printf("  lists writing no matrix indices: refused %llu (runs refused %u), hits %u; pixels %u, trace %ld\n",
				       (unsigned long long)
					       g_rb.cs.current_refused,
				       g_rb.refused, g_rb.hits, pxm, tm);
				check(g_rb.cs.current_refused > 0 &&
					      g_rb.hits > 0 && pxm == 0 &&
					      tm < 0,
				      "the palette and today's in turn: a record's lists writing no matrix indices, its run after a palette draw refused, the whole path's picture and state");
			}
		}
		if (s == S_TURN) {
			/* */
			printf("  deferred %llu, captures made %llu, records %u\n",
			       (unsigned long long)g_rb.bs.deferred,
			       (unsigned long long)g_rb.bs.made, g_rb.records);
			check(g_rb.bs.made == 0 && g_rb.records == 0 &&
				      g_rb.bs.deferred == g_rb.misses &&
				      g_rb.bs.armed == 0,
			      "the camera turning: no set known at any group's begin, nothing captured (every capture deferred, none compiled)");
			continue;
		}
		snprintf(
			what, sizeof(what),
			"%s%s: B's captures made, none unarmed (none under the whole path's declaration)%s",
			SCENES[s], g_fvf_vs ? " (an FVF)" : "",
			s == S_MIX ?
				" but the unlit groups' by their colour words" :
				"");
		check(g_rb.bs.made > 0 && g_rb.records > 0 &&
			      g_rb.bs.nocap[WL_D3D8_Z4_NOCAP_UNARMED] == 0 &&
			      unarmed_sum(&g_rb.cs) == unarmed_ok &&
			      (s != S_MIX ||
			       (unarmed_ok > 0 &&
				g_rb.bs.nocap[WL_D3D8_Z4_NOCAP_NOBEGIN] ==
					unarmed_ok)),
		      what);
		/*
		 * (P3 round 2: a record captured once for its key; the other
		 * ways of the key bound to it before any capture)
		 */
		snprintf(
			what, sizeof(what),
			"%s%s: each record captured once (captures made %llu, records %u, kept %llu, shared after compiling %llu)",
			SCENES[s], g_fvf_vs ? " (an FVF)" : "",
			(unsigned long long)g_rb.bs.made, g_rb.records,
			(unsigned long long)g_rb.bs.kept,
			(unsigned long long)g_rb.bs.shared);
		check(g_rb.bs.shared == 0 &&
			      (s == S_TEXW || g_rb.bs.kept == g_rb.records),
		      what);
	}
	g_fvf_vs = 0;
}

/*
 * a capture's "unarmed" by why (the [cpkt] line's): a stencil plan's group not
 * armed, counted by it, its way the front's negative one (D3D8_CPKT_TOOK_OWN);
 * the same group without it made, under the whole path's declaration
 */
static void test_unarmed(void)
{
	g_wgen = 1;
	write_texture(TEX_A, 3);
	write_texture(TEX_B, 11);
	WlD3d8Device *dev = dev_open();

	for (int g = 0; g < GROUPS; ++g) {
		native_release(g_slot[g]);
		g_slot[g] = NULL;
	}
	struct GxCpkt *c = (struct GxCpkt *)calloc(1, sizeof(*c));

	cpkt_init_a(c, 256u << 10, 64, 128, NULL);
	wl_d3d8_cpkt_reset();
	wl_d3d8_z4_reset();
	wl_d3d8_z4_enable(true);
	wl_d3d8_external_again_enable(false);
	wl_d3d8_pkt_model(true);
	wl_d3d8_set_eye_mode(0u);
	g_last_pos = NULL;
	g_frame_no = 0;
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	cpkt_frame(c);
	g_committed[0] = g_committed[1] = 0;
	WlD3d8CpktStats d0, d1, d2;
	uint32_t gen = 0;
	unsigned int took[2] = { 0, 0 };
	uint32_t slot[2];

	wl_d3d8_cpkt_stats(&d0);
	{
		/*
		 * (P3 round 2: the group's light set known first, a whole path
		 * with nothing armed: a capture waits for it)
		 */
		cpkt_arm_next(c, lkey_of(S_LIT, 0, 0), 0, 0, NULL);
		(void)whole_path(dev, c, S_LIT, 0, 0, 0);
		cpkt_end(c, 0);
		(void)cpkt_taken(c, &gen, &took[0]);
	}
	for (int k = 0; k < 2; ++k) {
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_STENCILENABLE, k == 0);
		cpkt_arm_next(c, lkey_of(S_LIT, 0, 0), 1, 0, NULL);
		(void)whole_path(dev, c, S_LIT, 0, 0, key_of(S_LIT, 0, 0));
		cpkt_end(c, 0);
		slot[k] = cpkt_taken(c, &gen, &took[k]);
		wl_d3d8_cpkt_stats(k == 0 ? &d1 : &d2);
	}
	wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
	wl_d3d8_present(dev);
	printf("unarmed: a stencil plan's capture: slot %u, took %u, unarmed %llu (stencil %llu); without: slot %u, made %llu, unarmed since %llu\n",
	       slot[0], took[0],
	       (unsigned long long)c->st.nocap[WL_D3D8_Z4_NOCAP_UNARMED],
	       (unsigned long long)(d1.unarmed[WL_D3D8_CPKT_UNARM_STENCIL] -
				    d0.unarmed[WL_D3D8_CPKT_UNARM_STENCIL]),
	       slot[1], (unsigned long long)c->st.made,
	       (unsigned long long)(unarmed_sum(&d2) - unarmed_sum(&d1)));
	check(!slot[0] && took[0] == D3D8_CPKT_TOOK_OWN &&
		      c->st.nocap[WL_D3D8_Z4_NOCAP_UNARMED] == 1 &&
		      d1.unarmed[WL_D3D8_CPKT_UNARM_STENCIL] ==
			      d0.unarmed[WL_D3D8_CPKT_UNARM_STENCIL] + 1 &&
		      unarmed_sum(&d1) == unarmed_sum(&d0) + 1 &&
		      !strcmp(wl_d3d8_cpkt_unarmed_name(
				      WL_D3D8_CPKT_UNARM_STENCIL),
			      "stencil"),
	      "unarmed: a stencil plan's group not armed, counted by its why (stencil), the front's way its negative one");
	check(slot[1] != 0 && c->st.made == 1 &&
		      unarmed_sum(&d2) == unarmed_sum(&d1),
	      "unarmed: the same group without it captured under the whole path's declaration");
	wl_d3d8_pkt_model(false);
	cpkt_flush(c);
	free(c->tab);
	free(c);
	if (g_vs)
		wl_d3d8_set_vertex_shader(dev, NULL),
			wl_d3d8_delete_vertex_shader(dev, g_vs), g_vs = NULL;
	wl_d3d8_destroy(dev);
	if (g_soft)
		wl_gxsoft_detach();
	wl_gx_shutdown();
}

/*
 * (P3 round 2) the store's rules, every one asked before anything is captured
 * or compiled: the light set unknown at begin, nothing captured, the record of
 * its key bound after the whole path (or none, deferred); another way's first
 * sight of a kept key bound at begin with nothing captured; the budget (taken's
 * LATER); the cap with every record drawn this frame (ROOM, nothing compiled),
 * the next frame the least recently drawn given up; MEM2's floor (ROOM, nothing
 * compiled; records not drawn for 32 frames given back first, then the capture
 * made); a frame's start giving back the records not drawn for `age` frames
 */
static uint32_t store_group(struct GxCpkt *c, WlD3d8Device *dev, int a, int g,
			    int cap, unsigned int *why)
{
	uint32_t gen = 0;
	const uint64_t lk = lkey_of(S_LIT, a, g);

	cpkt_arm_next(c, lk, cap, 0, NULL);
	(void)whole_path(dev, c, S_LIT, a, g, key_of(S_LIT, a, g));
	const int h = lk ? wl_d3d8_cpkt_set_half(lk) : 0;

	cpkt_end(c, h);
	return cpkt_taken(c, &gen, why);
}
static void test_store(void)
{
	g_wgen = 1;
	write_texture(TEX_A, 3);
	write_texture(TEX_B, 11);
	WlD3d8Device *dev = dev_open();

	for (int g = 0; g < GROUPS; ++g) {
		native_release(g_slot[g]);
		g_slot[g] = NULL;
	}
	struct GxCpkt *c = (struct GxCpkt *)calloc(1, sizeof(*c));

	cpkt_init_a(c, 256u << 10, 64, 128, NULL);
	wl_d3d8_cpkt_reset();
	wl_d3d8_z4_reset();
	wl_d3d8_z4_enable(true);
	wl_d3d8_external_again_enable(false);
	wl_d3d8_pkt_model(true);
	wl_d3d8_set_eye_mode(0u);
	g_last_pos = NULL;
	g_frame_no = 0;
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	cpkt_frame(c);
	g_committed[0] = g_committed[1] = 0;
	unsigned int why = 0;
	const struct GxCpktStats *st = &c->st;
	/* the light set unknown: nothing captured */
	uint32_t s0 = store_group(c, dev, 0, 0, 1, &why);

	printf("store: the set unknown: slot %u, why %u, deferred %llu, armed %llu, made %llu\n",
	       s0, why, (unsigned long long)st->deferred,
	       (unsigned long long)st->armed, (unsigned long long)st->made);
	check(!s0 && why == D3D8_CPKT_TOOK_LATER && st->deferred == 1 &&
		      st->armed == 0 && st->made == 0,
	      "store: a capture whose light set is unknown at begin: nothing captured (deferred, taken's LATER)");
	const uint32_t sa = store_group(c, dev, 0, 0, 1, &why);

	check(sa && st->made == 1 && st->armed == 1,
	      "store: the set known (kept by the whole path), the capture made");
	/*
	 * another actor, its set unknown: the record of the key its whole
	 * path's set takes bound after it, nothing captured
	 */
	const uint32_t s1 = store_group(c, dev, 1, 0, 1, &why);

	check(s1 == sa && st->post_shared == 1 && st->armed == 1 &&
		      st->made == 1,
	      "store: another actor's first sight, its set unknown: bound after the whole path to the key's record (nothing captured)");
	/* another, its set known: bound at begin, nothing captured */
	(void)store_group(c, dev, 2, 0, 0, &why);
	const uint32_t s2 = store_group(c, dev, 2, 0, 1, &why);

	check(s2 == sa && st->pre_shared == 1 && st->armed == 1 &&
		      st->made == 1 && st->shared == 0,
	      "store: another way's first sight of a kept key, its set known: bound at begin to the record (nothing captured or compiled)");
	/* the budget: one a frame */
	c->store.build = 1;
	(void)store_group(c, dev, 0, 1, 0, &why);
	uint32_t sb = store_group(c, dev, 0, 1, 1, &why);

	check(!sb && why == D3D8_CPKT_TOOK_LATER && st->over_build == 1 &&
		      st->armed == 1,
	      "store: past the frame's budget: nothing captured (LATER)");
	/*
	 * the cap with every record drawn this frame: nothing compiled (ROOM);
	 * the next frame the least recently drawn given up
	 */
	cpkt_frame(c);
	(void)store_group(
		c, dev, 1, 0, 1,
		&why); /* (the record drawn this frame: bound again at begin) */
	const uint32_t cap0 = c->store.cap;

	c->store.cap = c->store.bytes;
	sb = store_group(c, dev, 0, 1, 1, &why);
	check(!sb && why == D3D8_CPKT_TOOK_ROOM && st->over_cap_pre == 1 &&
		      st->armed == 1 && st->made == 1,
	      "store: the cap reached by records drawn this frame: nothing captured or compiled (ROOM)");
	cpkt_frame(c);
	const uint64_t ev0 = st->evicted;

	sb = store_group(c, dev, 0, 1, 1, &why);
	check(sb && st->made == 2 && st->evicted == ev0 + 1 &&
		      c->store.count == 1,
	      "store: the next frame the record not drawn in it given up for room, the capture made");
	c->store.cap = cap0;
	c->store.build = 64;
	/*
	 * MEM2 under the floor: nothing compiled while every record was drawn
	 * lately; 32 frames later the stale one given back, the capture made
	 */
	g_room_kb = 0;
	(void)store_group(c, dev, 0, 2, 0, &why);
	uint32_t sf = store_group(c, dev, 0, 2, 1, &why);

	check(!sf && why == D3D8_CPKT_TOOK_ROOM && st->over_floor == 1 &&
		      st->made == 2 && st->recycled == 0,
	      "store: MEM2 under the floor, every record drawn lately: nothing captured or compiled (ROOM)");
	for (int k = 0; k < CPKT_STALE; ++k)
		cpkt_frame(c);
	(void)store_group(c, dev, 0, 2, 0, &why);
	sf = store_group(c, dev, 0, 2, 1, &why);
	printf("store: under the floor 32 frames on: slot %u, recycled %llu, made %llu, records %u\n",
	       sf, (unsigned long long)st->recycled,
	       (unsigned long long)st->made, c->store.count);
	check(sf && st->recycled == 1 && st->made == 3 && c->store.count == 1,
	      "store: under the floor, a record not drawn for 32 frames given back, the capture made in its room");
	g_room_kb = 0xFFFFFFFFu;
	/*
	 * the age: records not drawn for `age` frames given back at a frame's
	 * start
	 */
	c->age = 4;
	for (int k = 0; k < 4; ++k)
		cpkt_frame(c);
	const unsigned int n4 = c->store.count;

	cpkt_frame(c);
	check(n4 == 1 && c->store.count == 0 && st->aged == 1,
	      "store: a record not drawn for its age given back at a frame's start");
	wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
	wl_d3d8_present(dev);
	wl_d3d8_pkt_model(false);
	cpkt_flush(c);
	free(c->tab);
	free(c);
	if (g_vs)
		wl_d3d8_set_vertex_shader(dev, NULL),
			wl_d3d8_delete_vertex_shader(dev, g_vs), g_vs = NULL;
	wl_d3d8_destroy(dev);
	if (g_soft)
		wl_gxsoft_detach();
	wl_gx_shutdown();
}

/*
 * the mutations: each found by the picture or GX's state (B) and by the dry
 * check (C)
 */
static void test_mutations(void)
{
	static const struct {
		const char *what;
		uint32_t cpkt, pkt;
		int lkey_omit, tag_omit;
		enum Scene s;
		/*
		 * 0 the state's compare, 1 the second half's arrays, 2 the
		 * light sets' compare, 3 the tag (4: or the bind's conflict)
		 */
		int dry_by;
		/* (C's dry draw one hit in this many; 0 the scenes' 4) */
		uint32_t dry_every;
	} M[] = {
		/* */
		/*
		 * (the first: a dry draw "as the segment left GX" of today's
		 * group after a palette one of its instance, one hit in 3)
		 */
		{ "the second half drawn from the first's arrays", 1u, 0, 0, 0,
		  S_LIT, 1, 0 },
		{ "the light set not loaded at another set", 4u, 0, 0, 0, S_LIT,
		  0, 0 },
		{ "a record's lists not called at another record (CONT kept)",
		  0, 1u, 0, 0, S_TEX1, 0, 0 },
		{ "the position matrix not loaded at another instance", 0, 2u,
		  0, 0, S_LIT, 0, 0 },
		{ "the fog not loaded when it moved", 0, 8u, 0, 0, S_FOG, 0,
		  0 },
		{ "the texture factor not loaded when it moved", 0, 16u, 0, 0,
		  S_FOG, 0, 0 },
		{ "the light set's key without the material factor", 0, 0, 1, 0,
		  S_LIT, 2, 0 },
		{ "the tag without stage 1's texture", 0, 0, 0, 1, S_TEX1, 4,
		  0 },
		{ "a palette run's matrices not forgotten after its lists", 8u,
		  0, 0, 0, S_PALMIX, 0, 3 },
		{ "a palette record's second half called with the first half's block",
		  16u, 0, 0, 0, S_PAL, 1, 0 },
	};
	for (size_t i = 0; i < ARRAY_SIZE(M); ++i) {
		draw_scene(M[i].s, WAY_A, &g_ra);
		memcpy(g_ref, g_frame, sizeof(g_ref));
		wl_d3d8_cpkt_mutation = M[i].cpkt,
		wl_d3d8_pkt_mutation = M[i].pkt, g_lkey_omit = M[i].lkey_omit,
		g_tag_omit = M[i].tag_omit;
		draw_scene(M[i].s, WAY_B, &g_rb);
		const uint32_t px = frame_diff(g_ref);
		const long tb = trace_diff(&g_ra.trace, &g_rb.trace);

		g_dry_every = M[i].dry_every ? M[i].dry_every : 4;
		draw_scene(M[i].s, WAY_C, &g_rc);
		g_dry_every = 4;
		wl_d3d8_cpkt_mutation = 0, wl_d3d8_pkt_mutation = 0,
		g_lkey_omit = 0, g_tag_omit = 0;
		const uint32_t found =
			M[i].dry_by == 0 ? g_rc.dc.different :
			M[i].dry_by == 1 ? g_rc.dc.half_different :
			M[i].dry_by == 2 ? (uint32_t)g_rc.cs.sets_different :
			M[i].dry_by == 3 ? (uint32_t)g_rc.bs.dry_tag :
					   (uint32_t)(g_rc.bs.dry_tag +
						      g_rb.bs.incomplete);
		printf("mutation: %s: pixels %u, trace %ld; the dry check: %u (state %u, halves %u, sets %llu, tag %llu)\n",
		       M[i].what, px, tb, found, g_rc.dc.different,
		       g_rc.dc.half_different,
		       (unsigned long long)g_rc.cs.sets_different,
		       (unsigned long long)g_rc.bs.dry_tag);
		char what[240];
		/*
		 * (CONT kept across records of other layouts: the vertex list's
		 * call refused, the whole path's draw then: the refusals show
		 * it)
		 */
		snprintf(
			what, sizeof(what),
			"mutation (%s): found by the picture, GX's state or the runtime's refusals",
			M[i].what);
		check(px != 0 || tb >= 0 || g_rb.bs.why[WL_D3D8_PKT_CALL] != 0,
		      what);
		snprintf(what, sizeof(what),
			 "mutation (%s): found by the dry check", M[i].what);
		check(found != 0, what);
	}
}

int main(int argc, char **argv)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	g_trace = NULL;
	mesh_make();
	pal_make();
	if (argc > 3 && !strcmp(argv[1], "bench")) {
		/*
		 * (for third_party/xiwl/tools/qemu_icount.py: the instructions
		 * a group, `bench b 1100` against `bench b 100`; no picture
		 * drawn)
		 */
		g_soft = 0;
		g_bench = atoi(argv[3]);
		draw_scene(argc > 4 ? (enum Scene)atoi(argv[4]) : S_LIT,
			   argv[2][0] == 'a' ? WAY_A : WAY_B, &g_rb);
		printf("bench: %d groups, hits %u, misses %u\n", g_bench,
		       g_rb.hits, g_rb.misses);
		return 0;
	}
	if (argc > 3 && !strcmp(argv[1], "cpkt")) {
		/*
		 * (a characters' mutation's C alone: cpkt <bits> <scene> [dry
		 * every])
		 */
		wl_d3d8_cpkt_mutation = (uint32_t)strtoul(argv[2], NULL, 0);
		g_dry_every = argc > 4 ? (uint32_t)atoi(argv[4]) : 4u;
		draw_scene((enum Scene)atoi(argv[3]), WAY_C, &g_rc);
		printf("dry %u compared %u different %u (half %u); hits %u misses %u\n",
		       g_rc.dry, g_rc.dc.compared, g_rc.dc.different,
		       g_rc.dc.half_different, g_rc.hits, g_rc.misses);
		return 0;
	}
	if (argc > 2 && !strcmp(argv[1], "pkt")) {
		/* (a mutation's runs alone: pkt <bits> [scene]) */
		wl_d3d8_pkt_mutation = (uint32_t)strtoul(argv[2], NULL, 0);
		draw_scene(argc > 3 ? (enum Scene)atoi(argv[3]) : S_LIT,
			   argc > 4 ? WAY_B : WAY_C, &g_rc);
		printf("dry %u compared %u different %u; hits %u misses %u refused %u, lists called %llu, CONT %llu, model runs %llu\n",
		       g_rc.dry, g_rc.dc.compared, g_rc.dc.different, g_rc.hits,
		       g_rc.misses, g_rc.refused,
		       (unsigned long long)g_rc.pkt.lists_called,
		       (unsigned long long)g_rc.pkt.cont,
		       (unsigned long long)g_rc.pkt.model_runs);
		return 0;
	}
	test_scenes();
	test_unarmed();
	test_store();
	test_mutations();
	if (g_fails)
		printf("gxcpkt-test: %d of %d checks failed\n", g_fails,
		       g_checks);
	else
		printf("gxcpkt-test: %d checks passed\n", g_checks);
	return g_fails != 0;
}
