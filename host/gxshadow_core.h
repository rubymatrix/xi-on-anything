/*
 * The character ground shadow walked natively: the core.
 *
 * f_101865b0 is the PC's KO_ShadowMapping (the PS2's 0x13efd0), the default
 * branch of the shadow pass f_10033da0. It multiplies the shadow texture of
 * [mgr+0x343e4] onto the ground under the actor:
 * - the device set for it: no lighting or fog, blend ZERO / INVSRCCOLOR,
 *   point filtering, no depth writes, a z bias (or the near projection), FVF
 *   0x142;
 * - the shadow matrix M from the position and size: u = (x - p.x) / size +
 *   0.5, v likewise from z;
 * - the 3 x 3 grid cells around the actor (4-unit cells of the map's parts,
 *   f_10168f10), each a chain of blocks of (instance, mesh) entries;
 * - for each instance not the actor's and each visible mesh: the cull mode by
 *   its mirror flag, the world matrix (f_1000bd50), R = inst x M, and each
 *   triangle facing up projected (a grey of 0x60 - 48 |y| per vertex) into
 *   the vertex buffer, at most 1501 a mesh, one DrawPrimitiveUP a mesh
 *   (f_1000cd00);
 * - the device put back.
 * Here the same, in the x86's order: each x87 result rounded as the guest's
 * control word says (gs_fr), kept from fusing into the next add
 * (GS_FP_KEEP), the same summation orders, ftol's truncation and the same
 * guest writes. The device calls go through the caller's struct GsOps.
 */
#pragma once
#include <stdint.h>
#include <math.h>
#include <string.h>

#include "guest.h"

/*
 * fr_cw, and the result kept apart from what uses it: no fused multiply-add can
 * take a rounded product into the next add. GNU C contracts by default
 * (-ffp-contract=fast; the DOL's flags have no -ffp-contract=off), and under
 * 24-bit precision GCC narrows (double)(float)(a * b) + c to single precision
 * and fuses it into one fmadds on the Broadway (an fmadd under 53-bit): the
 * result rounded once where the x87 rounds twice, a u, v or grey apart in the
 * last bits. The empty asm makes the value a register the compiler cannot see
 * through; it costs no instruction. MSVC does not contract
 */
#if defined(__GNUC__) && (defined(__powerpc__) || defined(__PPC__))
#define GS_FP_KEEP(x) __asm__("" : "+f"(x))
#elif defined(__GNUC__) && \
	(defined(__x86_64__) || (defined(__i386__) && defined(__SSE2_MATH__)))
#define GS_FP_KEEP(x) __asm__("" : "+x"(x))
#elif defined(__GNUC__) && defined(__aarch64__)
#define GS_FP_KEEP(x) __asm__("" : "+w"(x))
#elif defined(__GNUC__)
#define GS_FP_KEEP(x) __asm__("" : "+m"(x))
#else
#define GS_FP_KEEP(x) ((void)(x))
#endif
static inline double gs_fr(unsigned int cw, double x)
{
	x = fr_cw(cw, x);
	GS_FP_KEEP(x);
	return x;
}

/* the guest's addresses, RD added */
struct GsAddr {
	/*
	 * the z bias set at the start, and at the end (without the near
	 * projection)
	 */
	uint32_t zbias, zbias_end;
	/*
	 * where the triangles go (the game's 0x1063a240; the dry check's side
	 * buffer)
	 */
	uint32_t verts;
	/*
	 * the lever shadowbox: 0 every mesh walked; 1 a mesh whose box lies
	 * wholly where the fade is 0 skipped (the y test: exact); 2 also one
	 * wholly outside the footprint in u or v (the PS2's CheckShadowAreaBBX)
	 * where the device's state makes that exact (struct GsOps.foot; with
	 * none, as 3); 3 the footprint whatever the state
	 */
	int box;
};

enum {
	/*
	 * (the x86's cmp 0x5dc: a mesh's 1502nd triangle stops it, 1501 drawn)
	 */
	GS_TRIS_CAP = 1500,
	GS_VERT_BYTES = 24,
	GS_TRI_BYTES = 3 * GS_VERT_BYTES,
	GS_FVF = 0x142,
};

/*
 * the device's calls, in the game's order (each what the x86 calls through the
 * device or its wrapper)
 */
struct GsOps {
	void *u;
	/* SetRenderState */
	void (*rs)(void *u, uint32_t state, uint32_t value);
	/* SetTextureStageState */
	void (*tss)(void *u, uint32_t stage, uint32_t type, uint32_t value);
	/* SetTexture */
	void (*tex)(void *u, uint32_t stage, uint32_t iface);
	/* SetVertexShader */
	void (*vs)(void *u, uint32_t fvf);
	/* GetTransform(D3DTS_PROJECTION) */
	void (*proj_get)(void *u, uint32_t words[16]);
	/* SetTransform(D3DTS_PROJECTION) */
	void (*proj_set)(void *u, const uint32_t words[16]);
	/* f_101789f0 (thiscall on mgr) */
	void (*near_proj)(void *u, uint32_t mgr);
	/* f_1000bd50(D3DTS_WORLD, inst): the wrapper's copy, SetTransform */
	void (*world)(void *u, uint32_t inst);
	/* f_1000cd00(TRIANGLELIST, count, verts, 24) */
	void (*draw)(void *u, uint32_t count, uint32_t inst, int cw);
	/* after the walk, before the device is put back */
	void (*end)(void *u);
	/*
	 * shadowbox 2: whether the footprint cull changes no pixel under the
	 * state the walk has set (d3d8_shadow_cull_exact); 0 the y test alone
	 * (level 1). NULL: the level taken as asked
	 */
	int (*foot)(void *u);
};

struct GsStats {
	uint32_t calls, models, tested, tris, draws, capped;
	/*
	 * shadowbox: meshes tested by box, skipped, their triangles not walked
	 */
	uint32_t boxed, rejected, rej_tris;
	/*
	 * shadowbox 2: the walks the footprint was exact for (struct
	 * GsOps.foot), and not
	 */
	uint32_t foot_yes, foot_no;
	/*
	 * the bytes of the buffer written this call (the dry check compares
	 * that much)
	 */
	uint32_t hi;
};

static inline float gs_u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}

/*
 * a value of R x (p, 1): a column c of R (12 floats from r: R[i][c] at r[4 i +
 * c]) dotted with p, in the order the x86 sums it: xzy ((R0c px + R2c pz) + R1c
 * py) + R3c, or zyx ((R2c pz + R1c py) + R0c px) + R3c, every step rounded
 */
static inline double gs_dot(unsigned int cw, const float *r, int c,
			    const float *p, int zyx)
{
	double a, b;

	if (zyx) {
		a = gs_fr(cw, (double)r[8 + c] * (double)p[2]);
		b = gs_fr(cw, (double)r[4 + c] * (double)p[1]);
		a = gs_fr(cw, a + b);
		b = gs_fr(cw, (double)r[c] * (double)p[0]);
	} else {
		a = gs_fr(cw, (double)r[c] * (double)p[0]);
		b = gs_fr(cw, (double)r[8 + c] * (double)p[2]);
		a = gs_fr(cw, a + b);
		b = gs_fr(cw, (double)r[4 + c] * (double)p[1]);
	}
	a = gs_fr(cw, a + b);
	return gs_fr(cw, a + (double)r[12 + c]);
}

/*
 * f_1031326c, the CRT's _ftol: truncated whatever the control word's rounding,
 * its low 32 bits
 */
static inline int32_t gs_ftol(unsigned int cw, double x)
{
	/*
	 * (in the 32-bit range the truncation is the plain conversion: fctiwz
	 * on the Broadway, cvttsd2si; a NaN, an infinity and the rest through
	 * the x87's fist64)
	 */
	if (x > -2147483649.0 && x < 2147483648.0)
		return (int32_t)x;
	return (int32_t)(uint32_t)(uint64_t)fist64_cw(cw | 0xC00u, x);
}

static inline void gs_point(uint32_t a, float p[3])
{
	p[0] = rdf32(a);
	p[1] = rdf32(a + 4);
	p[2] = rdf32(a + 8);
}

/*
 * the grey a vertex: 0x80 alpha, 0x60 - 48 |y| (the x86's or/shl chain, a
 * clamped at 0 before it)
 */
static inline uint32_t gs_grey(uint32_t a)
{
	return ((((a | 0xffff8000u) << 8) | a) << 8) | a;
}

/*
 * shadowbox: the PS2's CheckShadowAreaBBX (0x13e540, called at
 * 0x13e990/0x13ece0 for each mesh of a cell) The PS2 skips a mesh whose
 * box (the mesh's bounds through the model matrix) misses the actor's +-1.5
 * box. Here each mesh's box (of the vertices its triangles use) is had once (a
 * cache of the host: the mesh's address, its vertex and triangle pointers and
 * count, and a fingerprint of a few of its vertices; gs_box_flush at a zone
 * change) and tested as an affine range through R = inst x M:
 *  - level 1, y: every vertex's |y| of R's column 1 at least 2.1 (the walk's
 *    grey 0x60 - ftol(48 |y|) is below 0 from |y| = 97/48 = 2.021 on, all three
 *    vertices of every triangle: none drawn) and at most 4e7 (past ftol's 2^31
 *    the grey wraps and comes back): the mesh draws 0 triangles, the walk's
 *    drawn output is the same without it. Exact;
 *  - level 2, also u or v (R's columns 0 and 2) wholly below 0 or above 1: the
 *    triangles lie outside the shadow texture, which the PS2 does not draw
 *    either; the pixels differ only if the device's address mode there is wrap.
 *    Not exact.
 * Every bound has a margin for the float rounding the walk does and this does
 * not; a NaN or infinite vertex, or a bound that is not a number, keeps the
 * mesh.
 */
enum {
	GS_BOX_CACHE = 512,
	GS_BOX_Y_MIN = 21, /* (x 0.1) */
};
struct GsBoxEnt {
	uint32_t mesh, vtx, tri, ntris, fp;
	int ok; /* the box is had and finite */
	float lo[3], hi[3];
};
static struct GsBoxEnt gs_box_cache[GS_BOX_CACHE];
static void gs_box_flush(void)
{
	memset(gs_box_cache, 0, sizeof(gs_box_cache));
}

static inline uint32_t gs_box_fp(uint32_t vtx, uint32_t tri, int32_t n)
{
	uint32_t h = 2166136261u;

	for (int k = 0; k < 6; ++k) {
		/*
		 * (the first, the middle and the last triangle's vertex
		 * indices, and their vertices' bits)
		 */
		const int32_t t = k < 2 ? 0 : k < 4 ? n / 2 : n - 1;
		const uint32_t ix =
			rd16(tri + 8u * (uint32_t)t + 2u * (uint32_t)(k & 1)) &
			0x3fffu;
		const uint32_t va = vtx + 12u * ix;

		h = (h ^ ix) * 16777619u;
		h = (h ^ rd32(va)) * 16777619u;
		h = (h ^ rd32(va + 4u)) * 16777619u;
		h = (h ^ rd32(va + 8u)) * 16777619u;
	}
	return h;
}

static const struct GsBoxEnt *gs_box_get(uint32_t mesh, uint32_t vtx,
					 uint32_t tri, int32_t ntris)
{
	struct GsBoxEnt *e = &gs_box_cache[(mesh >> 4) % GS_BOX_CACHE];
	const uint32_t fp = gs_box_fp(vtx, tri, ntris);

	if (e->mesh == mesh && e->vtx == vtx && e->tri == tri &&
	    e->ntris == (uint32_t)ntris && e->fp == fp)
		return e;
	e->mesh = mesh, e->vtx = vtx, e->tri = tri, e->ntris = (uint32_t)ntris,
	e->fp = fp, e->ok = 1;
	float lo[3] = { 0 }, hi[3] = { 0 };
	int first = 1;
	uint32_t a = tri;

	for (int32_t t = 0; t < ntris && e->ok; ++t, a += 8u)
		for (int k = 0; k < 3; ++k) {
			const uint32_t ix = rd16(a + 2u * (uint32_t)k) &
					    (k ? 0x3fffu : 0x7fffu);
			float p[3];

			gs_point(vtx + 12u * ix, p);
			for (int c = 0; c < 3; ++c) {
				if (!(p[c] - p[c] == 0.0f)) {
					e->ok = 0; /* (NaN or infinite) */
					break;
				}
				if (first || p[c] < lo[c])
					lo[c] = p[c];
				if (first || p[c] > hi[c])
					hi[c] = p[c];
			}
			first = 0;
		}
	if (first)
		e->ok = 0;
	for (int c = 0; c < 3; ++c) {
		e->lo[c] = lo[c];
		e->hi[c] = hi[c];
	}
	return e;
}

/*
 * the range of column c of (inst x M) applied to the box: lo and hi, and the
 * sum of the terms' magnitudes (for the margin)
 */
static inline void gs_box_range(const float *inst, const float *m, int c,
				const struct GsBoxEnt *e, double *lo,
				double *hi, double *mag)
{
	double col[4];

	for (int i = 0; i < 4; ++i) {
		double a = 0.0;

		for (int k = 0; k < 4; ++k)
			a += (double)inst[4 * i + k] * (double)m[4 * k + c];
		col[i] = a;
	}
	double l = col[3], h = col[3], g = fabs(col[3]);

	for (int j = 0; j < 3; ++j) {
		const double p = col[j] * (double)e->lo[j],
			     q = col[j] * (double)e->hi[j];
		l += p < q ? p : q, h += p < q ? q : p,
			g += fabs(p) > fabs(q) ? fabs(p) : fabs(q);
	}
	*lo = l, *hi = h, *mag = g;
}

/*
 * 1: the mesh draws nothing (level 1) or nothing the shadow texture shows
 * (level 2): skip it
 */
static int gs_box_reject(int level, uint32_t inst, uint32_t mesh,
			 const float m[16])
{
	const uint32_t vtx = rd32(mesh), tri = rd32(mesh + 8u);
	const int32_t ntris = (int16_t)rd16(mesh + 0xcu);

	if (ntris <= 0)
		/*
		 * (nothing to walk: the game's walk only sets the world and the
		 * culling)
		 */
		return 1;
	const struct GsBoxEnt *e = gs_box_get(mesh, vtx, tri, ntris);

	if (!e->ok)
		return 0;
	float in[16];

	for (int k = 0; k < 16; ++k)
		in[k] = rdf32(inst + 4u * (uint32_t)k);
	double lo, hi, mag;

	gs_box_range(in, m, 1, e, &lo, &hi, &mag);
	const double eps = 1e-4 * mag + 0.01, ymin = GS_BOX_Y_MIN / 10.0 + eps;

	if ((lo >= ymin && hi <= 4e7 - eps) ||
	    (hi <= -ymin && lo >= -4e7 + eps))
		return 1;
	if (level < 2)
		return 0;
	for (int c = 0; c < 3; c += 2) {
		gs_box_range(in, m, c, e, &lo, &hi, &mag);
		const double ue = 1e-4 * mag + 1e-3;

		if (hi < -ue || lo > 1.0 + ue)
			return 1;
	}
	return 0;
}

/* what gs_ground's walk over the map's cells carries */
struct GsWalk {
	const struct GsAddr *ad;
	const struct GsOps *o;
	struct GsStats *st;
	unsigned int cw;
	const float *m;
	uint32_t self;
	int box;
	uint32_t cull; /* the x86's: 0 CCW set, 1 CW */
	uint32_t seen, set; /* the last world the game would set, and set */
};

/* R = inst x M, each product and sum rounded as the x86 does */
static void gs_inst_matrix(unsigned int cw, uint32_t inst, const float *m,
			   float r[16])
{
	for (int i = 0; i < 4; ++i) {
		float row[4];

		for (int k = 0; k < 4; ++k)
			row[k] = rdf32(inst + 16u * (uint32_t)i +
				       4u * (uint32_t)k);
		for (int j = 0; j < 4; ++j) {
			double acc = 0.0;

			for (int k = 0; k < 4; ++k)
				acc = gs_fr(
					cw,
					acc + gs_fr(cw,
						    (double)row[k] *
							    (double)m[4 * k +
								      j]));
			r[4 * i + j] = (float)acc;
		}
	}
}

/*
 * One triangle into the vertices at out. 0: facing down or wholly below
 * the shadow, not written.
 */
static int gs_tri(const struct GsWalk *w, const float r[16], uint32_t vtx,
		  uint32_t nrm, uint32_t tri, uint32_t out)
{
	const unsigned int cw = w->cw;
	float nv[3];

	w->st->tested++;
	gs_point(nrm + 12u * (rd16(tri + 6u) & 0x7fffu), nv);
	double d = gs_fr(cw, (double)r[9] * (double)nv[2]);

	d = gs_fr(cw, d + gs_fr(cw, (double)r[5] * (double)nv[1]));
	d = gs_fr(cw, d + gs_fr(cw, (double)r[1] * (double)nv[0]));
	/* facing down; a NaN kept, as the x86's fcomp/je */
	if (d > 0.0)
		return 0;
	const uint32_t idx[3] = { rd16(tri) & 0x7fffu, rd16(tri + 2u) & 0x3fffu,
				  rd16(tri + 4u) & 0x3fffu };
	double y[3];

	for (int k = 0; k < 3; ++k) {
		float p[3];

		gs_point(vtx + 12u * idx[k], p);
		/*
		 * The first pass's order (vertex 1's zyx, the others' xzy)
		 * decides the sign. The second (vertex 1: xzy; the others: zyx
		 * when negative, else xzy) gives the values kept.
		 */
		const double y1 = gs_dot(cw, r, 1, p, k == 1);
		const int neg = y1 < 0.0;
		const int zyx = k == 1 ? 0 : neg;
		const double uu = gs_dot(cw, r, 0, p, zyx);
		const double yy = gs_dot(cw, r, 1, p, zyx);
		const double vv = gs_dot(cw, r, 2, p, zyx);

		wrf32(out + GS_VERT_BYTES * (uint32_t)k + 16u, (float)uu);
		wrf32(out + GS_VERT_BYTES * (uint32_t)k + 20u, (float)vv);
		y[k] = neg ? -yy : yy;
	}
	uint32_t a[3];
	int under = 0;

	for (int k = 0; k < 3; ++k) {
		/*
		 * Wraps as the x86's sub: ftol's 0x80000040 for a y of
		 * 44,739,244 gives 0x80000020, clamped.
		 */
		int32_t v =
			(int32_t)(0x60u - (uint32_t)gs_ftol(
						  cw, gs_fr(cw, y[k] * 48.0)));
		if (v < 0) {
			v = 0;
			under++;
		}
		a[k] = (uint32_t)v;
	}
	const uint32_t end = out - w->ad->verts + GS_TRI_BYTES;

	if (end > w->st->hi)
		w->st->hi = end;
	if (under > 2)
		return 0;
	for (int k = 0; k < 3; ++k) {
		const uint32_t va = out + GS_VERT_BYTES * (uint32_t)k;
		const uint32_t pa = vtx + 12u * idx[k];

		wr32(va, rd32(pa));
		wr32(va + 4u, rd32(pa + 4u));
		wr32(va + 8u, rd32(pa + 8u));
		wr32(va + 12u, gs_grey(a[k]));
	}
	return 1;
}

/* one mesh of an instance: its triangles projected and drawn */
static void gs_mesh(const struct GsWalk *w, uint32_t inst, uint32_t mesh)
{
	const struct GsOps *o = w->o;
	struct GsStats *st = w->st;
	const uint32_t vtx = rd32(mesh), nrm = rd32(mesh + 4u);
	uint32_t tri = rd32(mesh + 8u);
	float r[16];

	o->world(o->u, inst);
	gs_inst_matrix(w->cw, inst, w->m, r);
	const int32_t ntris = (int16_t)rd16(mesh + 0xcu);
	uint32_t count = 0, out = w->ad->verts;

	for (int32_t t = 0; t < ntris; ++t, tri += 8u) {
		if (!gs_tri(w, r, vtx, nrm, tri, out))
			continue;
		out += GS_TRI_BYTES;
		st->tris++;
		if (count > GS_TRIS_CAP) {
			/* written, not drawn */
			st->tris--;
			st->capped++;
			break;
		}
		count++;
	}
	if (count) {
		st->draws++;
		o->draw(o->u, count, inst, (int)w->cull);
	}
}

/* a map cell's blocks of instances and meshes */
static void gs_cell(struct GsWalk *w, uint32_t blk)
{
	struct GsStats *st = w->st;

	while (blk) {
		const uint32_t hdr = rd32(blk);
		uint32_t e = blk + 4u, n = hdr & 0x7ffu;

		if (hdr & 0x2000u) {
			e += 8u * n;
			n = 0;
		}
		for (; n; --n, e += 8u) {
			const uint32_t inst = rd32(e), mesh = rd32(e + 4u);

			if (w->self == rd32(inst + 0xbcu) || rd16(mesh + 0xeu))
				continue;
			st->models++;
			if (w->box) {
				w->seen = inst;
				st->boxed++;
				if (gs_box_reject(w->box, inst, mesh, w->m)) {
					int16_t nt = (int16_t)rd16(mesh + 0xcu);

					st->rejected++;
					st->rej_tris +=
						(uint32_t)(nt > 0 ? nt : 0);
					continue;
				}
				w->set = inst;
			}
			const uint32_t cw_ = rd32(inst + 0xa4u) & 1u;

			if (w->cull != cw_) {
				w->cull = cw_;
				w->o->rs(w->o->u, 22, cw_ ? 2 : 3);
			}
			gs_mesh(w, inst, mesh);
		}
		blk = rd32(e);
	}
}

/*
 * f_101865b0(mgr; pos, size): 1 walked (the device's calls made), 0 nothing
 * done (no shadow texture object)
 */
static int gs_ground(const struct GsAddr *ad, uint32_t mgr, uint32_t pos,
		     uint32_t size_bits, unsigned int cw, const struct GsOps *o,
		     struct GsStats *st)
{
	const double size = (double)gs_u2f(size_bits);
	float s;

	if (size == 0.0)
		s = 1.0f;
	else
		s = (float)gs_fr(cw, 1.0 / size);
	const float np0 = -rdf32(pos), np1 = -rdf32(pos + 4),
		    np2 = -rdf32(pos + 8);
	const uint32_t shadow = rd32(mgr + 0x343e4u);

	if (!shadow)
		return 0;
	st->calls++;
	uint32_t tex = rd32(shadow + 0x40u);

	if (!tex)
		tex = rd32(shadow + 0x44u);
	void *u = o->u;

	o->tex(u, 0, tex);
	o->rs(u, 137, 0); /* D3DRS_LIGHTING */
	o->rs(u, 27, 1); /* ALPHABLENDENABLE */
	o->rs(u, 19, 1); /* SRCBLEND ZERO */
	o->rs(u, 20, 4); /* DESTBLEND INVSRCCOLOR */
	o->rs(u, 28, 0); /* FOGENABLE */
	o->tss(u, 0, 17, 1); /* MINFILTER POINT */
	o->tss(u, 0, 16, 1); /* MAGFILTER POINT */
	o->rs(u, 22, 3); /* CULLMODE CCW */
	uint32_t cull = 0; /* (the x86's: 0 CCW set, 1 CW) */

	o->rs(u, 14, 0); /* ZWRITEENABLE */
	const int near_ = rd8(mgr + 0x39598u) != 0;
	uint32_t proj[16];

	if (near_) {
		o->proj_get(u, proj);
		o->near_proj(u, mgr);
	} else
		o->rs(u, 47, rd32(ad->zbias)); /* (f_101789d0: D3DRS_ZBIAS) */
	o->vs(u, GS_FVF);
	int box = ad->box;

	if (box == 3)
		box = 2;
	else if (box == 2 && o->foot) {
		const int exact = o->foot(u);

		box = exact ? 2 : 1;
		exact ? st->foot_yes++ : st->foot_no++;
	}
	/* M (row-major, D3D's row vectors) */
	float m[16] = { 0 };

	m[0] = s;
	m[5] = 1.0f;
	m[10] = s;
	m[15] = 1.0f;
	m[12] = (float)gs_fr(cw, gs_fr(cw, (double)np0 * (double)s) + 0.5);
	m[13] = (float)gs_fr(cw, 0.0 + (double)np1);
	m[14] = (float)gs_fr(cw, gs_fr(cw, (double)np2 * (double)s) + 0.5);
	/* the parts (f_10168f10) */
	const uint32_t parts = rd32(mgr + 0x178u + 0x60u) ? mgr + 0x178u + 8u :
							    0;
	if (parts) {
		const uint32_t self = rd32(mgr + 0x17cu);
		/*
		 * the last mesh's world the game would set, and the last set
		 * (the box skips some)
		 */
		uint32_t seen = 0, set = 0;
		const int32_t gx = gs_ftol(
			cw, gs_fr(cw, gs_fr(cw, (double)rdf32(parts + 0x38u) +
							(double)rdf32(pos)) *
					      0.25));
		const int32_t gz = gs_ftol(
			cw,
			gs_fr(cw, gs_fr(cw, (double)rdf32(parts + 0x3cu) +
						    (double)rdf32(pos + 8)) *
					  0.25));
		const int32_t w = (int32_t)rd32(parts + 0x40u),
			      h = (int32_t)rd32(parts + 0x44u);
		/*
		 * (each end clamped as the x86 does: below 0 to 0, else to at
		 * most the last cell)
		 */
#define GS_CLAMP(v, n) ((v) < 0 ? 0 : (v) > (n) - 1 ? (n) - 1 : (v))
		/*
		 * (the x86's add and sub wrap: at ftol's 0x80000000 the cell -1
		 * is 0x7fffffff; in uint32_t, not int32_t's overflow, which GCC
		 * may assume away)
		 */
#define GS_ADD(v, d) ((int32_t)((uint32_t)(v) + (uint32_t)(d)))
		const int32_t x0 = GS_CLAMP(GS_ADD(gx, -1), w),
			      x1 = GS_CLAMP(GS_ADD(gx, 1), w),
			      z0 = GS_CLAMP(GS_ADD(gz, -1), h),
			      z1 = GS_CLAMP(GS_ADD(gz, 1), h);
#undef GS_ADD
#undef GS_CLAMP
		const uint32_t cells = rd32(parts + 0x58u);
		const uint32_t cols = rd32(parts + 0x40u);
		struct GsWalk wk = { ad, o, st, cw, m, self, box, cull, 0, 0 };

		for (int32_t z = z0; z <= z1; ++z)
			for (int32_t x = x0; x <= x1; ++x)
				gs_cell(&wk,
					rd32(cells + 4u * (cols * (uint32_t)z +
							   (uint32_t)x)));
		cull = wk.cull;
		seen = wk.seen;
		set = wk.set;
		if (seen != set)
			/* (the game's last world set, as the device is left) */
			o->world(u, seen);
	}
	if (o->end)
		o->end(u);
	o->rs(u, 137, 1);
	o->rs(u, 27, 0);
	o->rs(u, 28, 0);
	o->rs(u, 22, 1);
	o->rs(u, 14, 1);
	if (near_)
		o->proj_set(u, proj);
	else
		o->rs(u, 47, rd32(ad->zbias_end));
	return 1;
}

/*
 * An actor's meshes one draw (host/gxshadow.inc, FFXI_GX_SHADOWRX_MERGE=1): a
 * mesh's count triangles at verts (as gs_ground wrote them: model space, drawn
 * under the instance's world and its culling) into out in world space, row
 * vectors (x y z 1) inst in float as the device's transform would, the grey and
 * u v as they are; a mirrored instance's (CW culling) vertices 1 and 2 swapped,
 * so that one CCW culling of the batch keeps and drops what each mesh's own did
 */
/*
 * the instance affine, its column 3 (0 0 0 1): what gs_merge's (x y z 1) times
 * it keeps exactly (a w not 1 would be lost; such a mesh is drawn alone under
 * its own world, host/gxshadow.inc's gs_draw)
 */
static inline int gs_affine(uint32_t inst)
{
	return rdf32(inst + 12u) == 0.0f && rdf32(inst + 28u) == 0.0f &&
	       rdf32(inst + 44u) == 0.0f && rdf32(inst + 60u) == 1.0f;
}
static void gs_merge(uint32_t out, uint32_t verts, uint32_t count,
		     uint32_t inst, int cw)
{
	float w[16];

	for (uint32_t k = 0; k < 16; ++k)
		w[k] = rdf32(inst + 4 * k);
	static const uint8_t order[2][3] = { { 0, 1, 2 }, { 0, 2, 1 } };

	for (uint32_t t = 0; t < count; ++t)
		for (int k = 0; k < 3; ++k, out += GS_VERT_BYTES) {
			const uint32_t in =
				verts +
				(3 * t + order[cw != 0][k]) * GS_VERT_BYTES;
			const float x = rdf32(in), y = rdf32(in + 4),
				    z = rdf32(in + 8);
			wrf32(out, x * w[0] + y * w[4] + z * w[8] + w[12]);
			wrf32(out + 4, x * w[1] + y * w[5] + z * w[9] + w[13]);
			wrf32(out + 8, x * w[2] + y * w[6] + z * w[10] + w[14]);
			/* (the grey, u, v: the guest's bytes) */
			memcpy(GUEST_PTR(out + 12), GUEST_PTR(in + 12), 12);
		}
}

/*
 * the box's dry check: the walk both ways, compared gs_box_dry runs
 * gs_ground at the box levels 0 and `level` over the same world, each into the
 * buffer ad->verts (a side buffer: the game's must not be touched), the
 * device's calls recorded. What must hold: the draws of the box walk are the
 * unboxed walk's, in order, with the same count, instance, culling, world,
 * vertices' bytes (level 1: all of them, a skipped mesh draws nothing; level 2:
 * a subsequence), and the world the device is left with the same. Returns 0
 * same, else 1 draws differ, 2 a draw's content differs, 3 the end's world
 * differs, 4 the record was full (not compared)
 */
enum { GS_REC_DRAWS = 256 };
struct GsBoxRec {
	uint32_t n, cull, world, endworld;
	int lost;
	uint32_t verts;
	struct {
		uint32_t count, inst, cull, world;
		uint64_t hash;
	} d[GS_REC_DRAWS];
};
static void gsr_rs(void *u, uint32_t s, uint32_t v)
{
	if (s == 22)
		((struct GsBoxRec *)u)->cull = v;
}
static void gsr_tss(void *u, uint32_t a, uint32_t b, uint32_t c)
{
	(void)u;
	(void)a;
	(void)b;
	(void)c;
}
static void gsr_tex(void *u, uint32_t a, uint32_t b)
{
	(void)u;
	(void)a;
	(void)b;
}
static void gsr_vs(void *u, uint32_t a)
{
	(void)u;
	(void)a;
}
static void gsr_pget(void *u, uint32_t w[16])
{
	(void)u;
	memset(w, 0, 64);
}
static void gsr_pset(void *u, const uint32_t w[16])
{
	(void)u;
	(void)w;
}
static void gsr_near(void *u, uint32_t m)
{
	(void)u;
	(void)m;
}
static void gsr_world(void *u, uint32_t inst)
{
	((struct GsBoxRec *)u)->world = inst;
}
static void gsr_draw(void *u, uint32_t count, uint32_t inst, int cw)
{
	struct GsBoxRec *r = (struct GsBoxRec *)u;

	if (r->n >= GS_REC_DRAWS) {
		r->lost = 1;
		return;
	}
	uint64_t h = 1469598103934665603ull;
	const uint8_t *b = (const uint8_t *)GUEST_PTR(r->verts);

	for (uint32_t k = 0; k < count * GS_TRI_BYTES; ++k)
		h = (h ^ b[k]) * 1099511628211ull;
	r->d[r->n].count = count, r->d[r->n].inst = inst,
	r->d[r->n].cull = (uint32_t)cw, r->d[r->n].world = r->world;
	r->d[r->n].hash = h;
	r->n++;
}
static void gsr_end(void *u)
{
	((struct GsBoxRec *)u)->endworld = ((struct GsBoxRec *)u)->world;
}

/* the two records compared (see gs_box_dry) */
static int gs_box_cmp(const struct GsBoxRec *a, const struct GsBoxRec *b,
		      int level)
{
	if (a->lost || b->lost)
		return 4;
	uint32_t j = 0;

	for (uint32_t i = 0; i < a->n && j < b->n; ++i)
		if (a->d[i].count == b->d[j].count &&
		    a->d[i].inst == b->d[j].inst &&
		    a->d[i].hash == b->d[j].hash) {
			if (a->d[i].cull != b->d[j].cull ||
			    a->d[i].world != b->d[j].world)
				return 2;
			j++;
		}
	if (j != b->n)
		return 1;
	if (level < 2 && a->n != b->n)
		return 1;
	if (a->endworld != b->endworld || a->cull != b->cull)
		return 3;
	return 0;
}

static int gs_box_dry(const struct GsAddr *ad, uint32_t mgr, uint32_t pos,
		      uint32_t size_bits, unsigned int cw, int level,
		      struct GsBoxRec *a, struct GsBoxRec *b,
		      struct GsStats *boxst)
{
	struct GsAddr ad0 = *ad, ad1 = *ad;

	ad0.box = 0;
	ad1.box = level;
	struct GsStats s0, s1;

	memset(&s0, 0, sizeof(s0));
	memset(&s1, 0, sizeof(s1));
	a->n = b->n = 0, a->lost = b->lost = 0, a->cull = b->cull = 0,
	a->world = b->world = 0;
	a->verts = b->verts = ad->verts;
	const struct GsOps o0 = { a,	     gsr_rs,   gsr_tss,	 gsr_tex,
				  gsr_vs,    gsr_pget, gsr_pset, gsr_near,
				  gsr_world, gsr_draw, gsr_end,	 NULL };
	const struct GsOps o1 = { b,	     gsr_rs,   gsr_tss,	 gsr_tex,
				  gsr_vs,    gsr_pget, gsr_pset, gsr_near,
				  gsr_world, gsr_draw, gsr_end,	 NULL };
	gs_ground(&ad0, mgr, pos, size_bits, cw, &o0, &s0);
	gs_ground(&ad1, mgr, pos, size_bits, cw, &o1, &s1);
	if (boxst)
		*boxst = s1;
	return gs_box_cmp(a, b, level);
}
