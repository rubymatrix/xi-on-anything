/* The characters' own cache and skin. */
#include "gxchars_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"

/*
 * 32-byte aligned memory GX reads (any host: malloc and the pointer kept before
 * it)
 */
/* a test's: a request above this many bytes is refused (0: none) */
size_t gxc_alloc32_fail_above;
/*
 * On the Wii, MEM2's characters' arena first (arenas_wii.h), the heap when it
 * has no room
 */
void *xi_arena_alloc(int role, size_t bytes) __attribute__((weak));
int xi_arena_free(void *p) __attribute__((weak));
#define GXC_ARENA_CHARS 0 /* arenas_wii.h XI_ARENA_CHARS */

void *gxc_alloc32(size_t bytes)
{
	if (gxc_alloc32_fail_above && bytes > gxc_alloc32_fail_above)
		return NULL;
	uint8_t *raw =
		xi_arena_alloc ?
			(uint8_t *)xi_arena_alloc(GXC_ARENA_CHARS,
						  bytes + 32 + sizeof(void *)) :
			NULL;

	if (!raw)
		raw = (uint8_t *)malloc(bytes + 32 + sizeof(void *));
	if (!raw)
		return NULL;
	uintptr_t a = ((uintptr_t)(raw + sizeof(void *)) + 31u) &
		      ~(uintptr_t)31u;
	((void **)a)[-1] = raw;
	return (void *)a;
}

void gxc_free32(void *p)
{
	void *raw = p ? ((void **)p)[-1] : NULL;

	if (raw && !(xi_arena_free && xi_arena_free(raw)))
		free(raw);
}

/*
 * a descriptor's bone after the resource's remap (res+0x3c, when res+0x32 &
 * 0x80), as scene.c cv_bones
 */
static uint32_t bone(uint32_t b, uint32_t remap)
{
	return (remap ? rd16(remap + 2 * b) : b) & 0xffu;
}

int gxc_build(struct GxcMesh *m, uint32_t res, uint32_t uvmem, uint32_t uvsize)
{
	memset(m, 0, sizeof(*m));
	if (!res || rd8(res + 0x30) > 1 || (rd8(res + 0x32) & 0x7f))
		return 0;
	uint32_t vbuf = rd32(res + 0x5e), counts = rd32(res + 0x42),
		 desc = rd32(res + 0x48), src = rd32(res + 0x4e);
	if (!vbuf || !counts || !desc || !src)
		return 0;
	uint32_t nr = rd16(counts), nw = rd16(counts + 2),
		 nd = rd32(vbuf + 0x60), dup = rd32(vbuf + 0x5c);
	uint32_t total = nr + nw + nd;
	uint8_t flags = rd8(res + 0x32);
	uint32_t remap = (flags & 0x80) ? rd32(res + 0x3c) : 0;

	if (!total || total > 65535 || nd > 65535 || (nd && !dup) || !uvmem ||
	    uvsize < total * 8)
		return 0;
	m->res = res, m->vbuf = vbuf, m->src = src, m->desc = desc,
	m->counts = counts, m->dup = dup;
	m->remap = remap;
	m->flags = flags;
	m->ib = rd32(vbuf + 0x40);
	m->uv = rd32(vbuf + 0x4c);
	m->nr = nr;
	m->nw = nw;
	m->nd = nd;
	m->total = total;
	m->rig = (float *)malloc((size_t)nr * 6 * sizeof(float) + 4);
	m->wgt = (float *)malloc((size_t)nw * 14 * sizeof(float) + 4);
	m->bones = (uint8_t *)malloc((size_t)(nr + nw) * 4 + 4);
	m->axes = (uint8_t *)malloc((size_t)(nr + nw) + 4);
	m->dupof = (uint16_t *)malloc((size_t)nd * 2 + 4);
	m->dstart = (uint16_t *)calloc((size_t)(nr + nw) + 2, 2);
	m->dto = (uint16_t *)malloc((size_t)nd * 2 + 4);
	m->tex = (uint32_t *)gxc_alloc32((size_t)total * 8);
	if (!m->rig || !m->wgt || !m->bones || !m->axes || !m->dupof ||
	    !m->dstart || !m->dto || !m->tex) {
		gxc_free(m, NULL);
		return 0;
	}
	/*
	 * (the largest bone before the remap: the remap table's entries read)
	 */
	uint32_t maxb = 0, maxraw = 0;

	for (uint32_t i = 0; i < nr; ++i) {
		uint32_t r = src + 24 * i;

		for (int c = 0; c < 6; ++c)
			m->rig[6 * i + c] = rdf32(r + 4u * c);
		/* a rigid vertex's descriptor: its first word (scene.c) */
		uint32_t d = rd16(desc + 4 * i);
		uint32_t b = bone(d & 0x7f, remap),
			 mb = bone((d >> 7) & 0x7f, remap);
		maxraw = (d & 0x7f) > maxraw ? (d & 0x7f) : maxraw,
		maxraw = ((d >> 7) & 0x7f) > maxraw ? ((d >> 7) & 0x7f) :
						      maxraw;
		uint8_t *o = m->bones + 4 * i;

		o[0] = o[1] = (uint8_t)b;
		o[2] = o[3] = (uint8_t)mb;
		m->axes[i] = (uint8_t)((d >> 14) | (d >> 14) << 2);
		maxb = b > maxb ? b : maxb;
		maxb = mb > maxb ? mb : maxb;
	}
	for (uint32_t i = 0; i < nw; ++i) {
		uint32_t r = src + 24 * nr + 56 * i;
		float *o = m->wgt + 14 * i;
		/*
		 * the pairs (a, b) of x, y, z, w, then of the normal's x, y, z
		 */
		for (int c = 0; c < 4; ++c) {
			o[c] = rdf32(r + 8u * c);
			o[7 + c] = rdf32(r + 8u * c + 4);
		}
		for (int c = 0; c < 3; ++c) {
			o[4 + c] = rdf32(r + 32 + 8u * c);
			o[11 + c] = rdf32(r + 32 + 8u * c + 4);
		}
		uint32_t da = rd16(desc + 4 * (nr + i)),
			 db = rd16(desc + 4 * (nr + i) + 2);
		uint8_t *bo = m->bones + 4 * (nr + i);
		uint32_t b[4] = { bone(da & 0x7f, remap),
				  bone(db & 0x7f, remap),
				  bone((da >> 7) & 0x7f, remap),
				  bone((db >> 7) & 0x7f, remap) };
		uint32_t raw[4] = { da & 0x7f, db & 0x7f, (da >> 7) & 0x7f,
				    (db >> 7) & 0x7f };
		for (int k = 0; k < 4; ++k)
			bo[k] = (uint8_t)b[k], maxb = b[k] > maxb ? b[k] : maxb,
			maxraw = raw[k] > maxraw ? raw[k] : maxraw;
		m->axes[nr + i] = (uint8_t)((da >> 14) | (db >> 14) << 2);
	}
	for (uint32_t i = 0; i < nd; ++i) {
		uint32_t s = rd16(dup + 2 * i);

		m->dupof[i] = (uint16_t)(s < nr + nw ? s : 0);
	}
	/*
	 * the duplicates by the vertex they copy (a counting sort: dstart the
	 * running starts, dto filled in i's order)
	 */
	for (uint32_t i = 0; i < nd; ++i)
		m->dstart[m->dupof[i] + 1]++;
	for (uint32_t v = 0; v < nr + nw; ++v)
		m->dstart[v + 1] = (uint16_t)(m->dstart[v + 1] + m->dstart[v]);
	{
		uint16_t *at = (uint16_t *)malloc((size_t)(nr + nw) * 2 + 4);

		if (!at) {
			gxc_free(m, NULL);
			return 0;
		}
		memcpy(at, m->dstart, (size_t)(nr + nw) * 2);
		for (uint32_t i = 0; i < nd; ++i)
			m->dto[at[m->dupof[i]]++] = (uint16_t)(nr + nw + i);
		free(at);
	}
	for (uint32_t i = 0; i < 2 * total; ++i)
		/* (a float's bits, the host's order) */
		m->tex[i] = rd32(uvmem + 4 * i);
	m->maxbone = maxb;
	m->bytes = (uint32_t)(sizeof(*m) + (size_t)nr * 24 + (size_t)nw * 56 +
			      (size_t)(nr + nw) * 5 + (size_t)nd * 4 +
			      (size_t)(nr + nw) * 2 +
			      (((size_t)total * 8 + 31) & ~(size_t)31));
	/*
	 * the guest memory read: the resource's header, the source, the
	 * descriptors, the duplicates
	 */
	m->lo[0] = res;
	m->hi[0] = res + 0x62;
	m->lo[1] = src;
	m->hi[1] = src + 24 * nr + 56 * nw;
	m->lo[2] = desc;
	m->hi[2] = desc + 4 * (nr + nw);
	m->lo[3] = nd ? dup : counts;
	m->hi[3] = nd ? dup + 2 * nd : counts + 4;
	m->lo[4] = remap;
	m->hi[4] = remap ? remap + 2 * (maxraw + 1) : 0;
	return 1;
}

void (*gxc_palx_free)(void *palx);

void gxc_free(struct GxcMesh *m, void (*release)(void *list))
{
	if (m->palx && gxc_palx_free)
		gxc_palx_free(m->palx);
	m->palx = NULL;
	if (m->prog) {
		gxc_prog_free(m->prog, release);
		m->prog = NULL;
	}
	for (uint32_t i = 0; i < m->ngroups; ++i)
		if (m->groups[i].list && release)
			release(m->groups[i].list);
	free(m->groups), free(m->rig), free(m->wgt), free(m->bones),
		free(m->axes), free(m->dupof), free(m->dstart), free(m->dto),
		gxc_free32(m->tex);
	m->groups = NULL, m->rig = m->wgt = NULL, m->bones = m->axes = NULL,
	m->dupof = m->dstart = m->dto = NULL, m->tex = NULL;
	m->ngroups = m->capgroups = 0;
}

int gxc_same(const struct GxcMesh *m, uint32_t res)
{
	uint32_t vbuf = rd32(res + 0x5e);

	if (m->res != res || vbuf != m->vbuf || rd32(res + 0x4e) != m->src ||
	    rd32(res + 0x48) != m->desc || rd32(res + 0x42) != m->counts ||
	    !vbuf || rd32(vbuf + 0x40) != m->ib || rd32(vbuf + 0x4c) != m->uv ||
	    rd8(res + 0x32) != m->flags ||
	    ((m->flags & 0x80) ? rd32(res + 0x3c) : 0) != m->remap ||
	    rd32(vbuf + 0x5c) != m->dup)
		return 0;
	return rd16(m->counts) == m->nr && rd16(m->counts + 2) == m->nw &&
	       rd32(vbuf + 0x60) == m->nd;
}

void gxc_palette(uint32_t pal, uint32_t nb, float *out)
{
	for (uint32_t i = 0; i < 16 * nb; ++i)
		out[i] = rdf32(pal + 4 * i);
}

/*
 * a mirror's sign of x, y, z for an axis (0 none, 1 x, 2 y, 3 z: scene.c's
 * SIGN)
 */
static const float SIGN[4][3] = { { 1, 1, 1 },
				  { -1, 1, 1 },
				  { 1, -1, 1 },
				  { 1, 1, -1 } };

/*
 * the box's min and max. a < b ? a : b and a > b ? a : b to the bit, but for a
 * NaN; the Broadway's fsel (no branch) when built for it
 */
#if defined(FFXI_WII) && defined(__GNUC__) && \
	(defined(__powerpc__) || defined(__PPC__))
static inline float gxc_fmin(float a, float b)
{
	float t = a - b, r; /* (t >= 0 ? b : a) */

	__asm__("fsel %0,%1,%2,%3" : "=f"(r) : "f"(t), "f"(b), "f"(a));
	return r;
}
static inline float gxc_fmax(float a, float b)
{
	float t = b - a, r; /* (t >= 0 ? b : a) */

	__asm__("fsel %0,%1,%2,%3" : "=f"(r) : "f"(t), "f"(b), "f"(a));
	return r;
}
#else
static inline float gxc_fmin(float a, float b)
{
	return a < b ? a : b;
}
static inline float gxc_fmax(float a, float b)
{
	return a > b ? a : b;
}
#endif
struct GxcBox {
	float x0, y0, z0, x1, y1, z1;
};
static inline void gxc_box_init(struct GxcBox *b)
{
	b->x0 = b->y0 = b->z0 = 1e30f;
	b->x1 = b->y1 = b->z1 = -1e30f;
}
static inline void gxc_box_add(struct GxcBox *b, float x, float y, float z)
{
	b->x0 = gxc_fmin(x, b->x0), b->y0 = gxc_fmin(y, b->y0),
	b->z0 = gxc_fmin(z, b->z0);
	b->x1 = gxc_fmax(x, b->x1), b->y1 = gxc_fmax(y, b->y1),
	b->z1 = gxc_fmax(z, b->z1);
}
static inline void gxc_box_store(const struct GxcBox *b, float box[6])
{
	box[0] = b->x0, box[1] = b->y0, box[2] = b->z0, box[3] = b->x1,
	box[4] = b->y1, box[5] = b->z1;
}

/* vertex v's duplicates written from the values just computed */
static inline void gxc_dups(const struct GxcMesh *m, uint32_t v, float *pos,
			    float *nrm, float px, float py, float pz, float nx,
			    float ny, float nz)
{
	for (uint32_t k = m->dstart[v], e = m->dstart[v + 1]; k < e; ++k) {
		const uint32_t o = 3u * m->dto[k];

		pos[o] = px;
		pos[o + 1] = py;
		pos[o + 2] = pz;
		nrm[o] = nx;
		nrm[o + 1] = ny;
		nrm[o + 2] = nz;
	}
}

void gxc_skin_scalar(const struct GxcMesh *m, const float *pal, uint32_t nb,
		     int pass, float *pos, float *nrm, float box[6])
{
	const uint32_t nr = m->nr, nw = m->nw, sel = pass ? 2 : 0;
	struct GxcBox bx;

	gxc_box_init(&bx);
	for (uint32_t i = 0; i < nr; ++i) {
		const float *s = m->rig + 6 * i;
		uint32_t b = m->bones[4 * i + sel];
		const float *M = pal + 16 * (b < nb ? b : 0);
		float x = s[0], y = s[1], z = s[2], nx = s[3], ny = s[4],
		      nz = s[5];
		if (pass) {
			const float *sg = SIGN[m->axes[i] & 3];

			x *= sg[0], y *= sg[1], z *= sg[2], nx *= sg[0],
				ny *= sg[1], nz *= sg[2];
		}
		float *po = pos + 3 * i;
		float *no = nrm + 3 * i;
		float p[3], n[3];

		for (int c = 0; c < 3; ++c) {
			p[c] = x * M[c] + y * M[4 + c] + z * M[8 + c] +
			       M[12 + c];
			n[c] = nx * M[c] + ny * M[4 + c] + nz * M[8 + c];
		}
		po[0] = p[0], po[1] = p[1], po[2] = p[2], no[0] = n[0],
		no[1] = n[1], no[2] = n[2];
		gxc_box_add(&bx, p[0], p[1], p[2]);
		gxc_dups(m, i, pos, nrm, p[0], p[1], p[2], n[0], n[1], n[2]);
	}
	for (uint32_t i = 0; i < nw; ++i) {
		const float *s = m->wgt + 14 * i;
		const uint8_t *bo = m->bones + 4 * (nr + i);
		uint32_t ba = bo[sel], bb = bo[sel + 1];
		const float *A = pal + 16 * (ba < nb ? ba : 0);
		const float *B = pal + 16 * (bb < nb ? bb : 0);
		float xa = s[0], ya = s[1], za = s[2], wa = s[3], nxa = s[4],
		      nya = s[5], nza = s[6];
		float xb = s[7], yb = s[8], zb = s[9], wb = s[10], nxb = s[11],
		      nyb = s[12], nzb = s[13];
		if (pass) {
			const float *sa = SIGN[m->axes[nr + i] & 3];
			const float *sb = SIGN[(m->axes[nr + i] >> 2) & 3];

			xa *= sa[0], ya *= sa[1], za *= sa[2], nxa *= sa[0],
				nya *= sa[1], nza *= sa[2];
			xb *= sb[0], yb *= sb[1], zb *= sb[2], nxb *= sb[0],
				nyb *= sb[1], nzb *= sb[2];
		}
		float *po = pos + 3 * (nr + i);
		float *no = nrm + 3 * (nr + i);
		float p[3], n[3];

		for (int c = 0; c < 3; ++c) {
			p[c] = (xa * A[c] + ya * A[4 + c] + za * A[8 + c] +
				wa * A[12 + c]) +
			       (xb * B[c] + yb * B[4 + c] + zb * B[8 + c] +
				wb * B[12 + c]);
			n[c] = (nxa * A[c] + nya * A[4 + c] + nza * A[8 + c]) +
			       (nxb * B[c] + nyb * B[4 + c] + nzb * B[8 + c]);
		}
		po[0] = p[0], po[1] = p[1], po[2] = p[2], no[0] = n[0],
		no[1] = n[1], no[2] = n[2];
		gxc_box_add(&bx, p[0], p[1], p[2]);
		gxc_dups(m, nr + i, pos, nrm, p[0], p[1], p[2], n[0], n[1],
			 n[2]);
	}
	gxc_box_store(&bx, box);
}

/*
 * skinps: gxc_skin on the Broadway's paired singles, dcbz on the output.
 * The same sums as gxc_skin in the same order, but each product-and-add one
 * fused operation (ps_muls, ps_madds: one rounding, as fmaf), the translation
 * row of a rigid vertex added last: within a few ulps of the scalar's (a sum's
 * terms rounded once less), never farther. Off the Wii, GNU C for PowerPC
 * aside, the same operations as fmaf in C (the model the asm is tested against,
 * and what a host's lever runs). The output's lines are zeroed in the data
 * cache (dcbz) ahead of their first word: only those the pass writes whole, and
 * only where the arrays are 32-byte aligned (the ring's are); the input is
 * asked for a few lines ahead (dcbt).
 */
#if defined(FFXI_WII) && defined(__GNUC__) && \
	(defined(__powerpc__) || defined(__PPC__))
#define GXC_HAVE_PS 1
/* a rigid vertex: s = x y z nx ny nz; M the matrix; po, no three floats each */
static inline void gxc_rig_asm(const float *s, const float *M, float *po,
			       float *no)
{
	__asm__ __volatile__(
		"psq_l 0,0(%[s]),0,0\n\t" /* (x, y) */
		"psq_l 1,8(%[s]),0,0\n\t" /* (z, nx) */
		"psq_l 3,16(%[s]),0,0\n\t" /* (ny, nz) */
		/* position, columns 0 and 1 */
		"psq_l 2,0(%[M]),0,0\n\t"
		"ps_muls0 4,2,0\n\t"
		"psq_l 2,16(%[M]),0,0\n\t"
		"ps_madds1 4,2,0,4\n\t"
		"psq_l 2,32(%[M]),0,0\n\t"
		"ps_madds0 4,2,1,4\n\t"
		"psq_l 2,48(%[M]),0,0\n\t"
		"ps_add 4,4,2\n\t"
		"psq_st 4,0(%[po]),0,0\n\t"
		/* column 2 (a single: the second slot is whatever it is) */
		"psq_l 2,8(%[M]),1,0\n\t"
		"ps_muls0 5,2,0\n\t"
		"psq_l 2,24(%[M]),1,0\n\t"
		"ps_madds1 5,2,0,5\n\t"
		"psq_l 2,40(%[M]),1,0\n\t"
		"ps_madds0 5,2,1,5\n\t"
		"psq_l 2,56(%[M]),1,0\n\t"
		"ps_add 5,5,2\n\t"
		"psq_st 5,8(%[po]),1,0\n\t"
		/* normal: nx = f1 slot 1, ny = f3 slot 0, nz = f3 slot 1 */
		"psq_l 2,0(%[M]),0,0\n\t"
		"ps_muls1 6,2,1\n\t"
		"psq_l 2,16(%[M]),0,0\n\t"
		"ps_madds0 6,2,3,6\n\t"
		"psq_l 2,32(%[M]),0,0\n\t"
		"ps_madds1 6,2,3,6\n\t"
		"psq_st 6,0(%[no]),0,0\n\t"
		"psq_l 2,8(%[M]),1,0\n\t"
		"ps_muls1 7,2,1\n\t"
		"psq_l 2,24(%[M]),1,0\n\t"
		"ps_madds0 7,2,3,7\n\t"
		"psq_l 2,40(%[M]),1,0\n\t"
		"ps_madds1 7,2,3,7\n\t"
		"psq_st 7,8(%[no]),1,0\n\t"
		:
		: [s] "b"(s), [M] "b"(M), [po] "b"(po), [no] "b"(no)
		: "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7",
		  "memory");
}

/*
 * a weighted vertex: s = xa ya za wa nxa nya nza xb yb zb wb nxb nyb nzb; A and
 * B the two matrices
 */
static inline void gxc_wgt_asm(const float *s, const float *A, const float *B,
			       float *po, float *no)
{
	__asm__ __volatile__(
		"psq_l 0,0(%[s]),0,0\n\t" /* (xa, ya) */
		"psq_l 1,8(%[s]),0,0\n\t" /* (za, wa) */
		"psq_l 3,28(%[s]),0,0\n\t" /* (xb, yb) */
		"psq_l 4,36(%[s]),0,0\n\t" /* (zb, wb) */
		"psq_l 5,16(%[s]),0,0\n\t" /* (nxa, nya) */
		"psq_l 6,24(%[s]),1,0\n\t" /* (nza) */
		"psq_l 7,44(%[s]),0,0\n\t" /* (nxb, nyb) */
		"psq_l 8,52(%[s]),1,0\n\t" /* (nzb) */
		/* position, columns 0 and 1: A's terms f10, B's f11 */
		"psq_l 2,0(%[A]),0,0\n\t"
		"ps_muls0 10,2,0\n\t"
		"psq_l 2,16(%[A]),0,0\n\t"
		"ps_madds1 10,2,0,10\n\t"
		"psq_l 2,32(%[A]),0,0\n\t"
		"ps_madds0 10,2,1,10\n\t"
		"psq_l 2,48(%[A]),0,0\n\t"
		"ps_madds1 10,2,1,10\n\t"
		"psq_l 2,0(%[B]),0,0\n\t"
		"ps_muls0 11,2,3\n\t"
		"psq_l 2,16(%[B]),0,0\n\t"
		"ps_madds1 11,2,3,11\n\t"
		"psq_l 2,32(%[B]),0,0\n\t"
		"ps_madds0 11,2,4,11\n\t"
		"psq_l 2,48(%[B]),0,0\n\t"
		"ps_madds1 11,2,4,11\n\t"
		"ps_add 10,10,11\n\t"
		"psq_st 10,0(%[po]),0,0\n\t"
		/* column 2 */
		"psq_l 2,8(%[A]),1,0\n\t"
		"ps_muls0 12,2,0\n\t"
		"psq_l 2,24(%[A]),1,0\n\t"
		"ps_madds1 12,2,0,12\n\t"
		"psq_l 2,40(%[A]),1,0\n\t"
		"ps_madds0 12,2,1,12\n\t"
		"psq_l 2,56(%[A]),1,0\n\t"
		"ps_madds1 12,2,1,12\n\t"
		"psq_l 2,8(%[B]),1,0\n\t"
		"ps_muls0 13,2,3\n\t"
		"psq_l 2,24(%[B]),1,0\n\t"
		"ps_madds1 13,2,3,13\n\t"
		"psq_l 2,40(%[B]),1,0\n\t"
		"ps_madds0 13,2,4,13\n\t"
		"psq_l 2,56(%[B]),1,0\n\t"
		"ps_madds1 13,2,4,13\n\t"
		"ps_add 12,12,13\n\t"
		"psq_st 12,8(%[po]),1,0\n\t"
		/* normal, columns 0 and 1 */
		"psq_l 2,0(%[A]),0,0\n\t"
		"ps_muls0 10,2,5\n\t"
		"psq_l 2,16(%[A]),0,0\n\t"
		"ps_madds1 10,2,5,10\n\t"
		"psq_l 2,32(%[A]),0,0\n\t"
		"ps_madds0 10,2,6,10\n\t"
		"psq_l 2,0(%[B]),0,0\n\t"
		"ps_muls0 11,2,7\n\t"
		"psq_l 2,16(%[B]),0,0\n\t"
		"ps_madds1 11,2,7,11\n\t"
		"psq_l 2,32(%[B]),0,0\n\t"
		"ps_madds0 11,2,8,11\n\t"
		"ps_add 10,10,11\n\t"
		"psq_st 10,0(%[no]),0,0\n\t"
		/* normal, column 2 */
		"psq_l 2,8(%[A]),1,0\n\t"
		"ps_muls0 12,2,5\n\t"
		"psq_l 2,24(%[A]),1,0\n\t"
		"ps_madds1 12,2,5,12\n\t"
		"psq_l 2,40(%[A]),1,0\n\t"
		"ps_madds0 12,2,6,12\n\t"
		"psq_l 2,8(%[B]),1,0\n\t"
		"ps_muls0 13,2,7\n\t"
		"psq_l 2,24(%[B]),1,0\n\t"
		"ps_madds1 13,2,7,13\n\t"
		"psq_l 2,40(%[B]),1,0\n\t"
		"ps_madds0 13,2,8,13\n\t"
		"ps_add 12,12,13\n\t"
		"psq_st 12,8(%[no]),1,0\n\t"
		:
		: [s] "b"(s), [A] "b"(A), [B] "b"(B), [po] "b"(po), [no] "b"(no)
		: "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8",
		  "fr10", "fr11", "fr12", "fr13", "memory");
}
static inline void gxc_zero_line(void *p)
{
	__asm__ __volatile__("dcbz 0,%0" : : "r"(p) : "memory");
}
static inline void gxc_touch(const void *p)
{
	__asm__ __volatile__("dcbt 0,%0" : : "r"(p));
}
#else
/* (what dcbz does: the line is the pass's to overwrite) */
static inline void gxc_zero_line(void *p)
{
	memset(p, 0, 32);
}
static inline void gxc_touch(const void *p)
{
	(void)p;
}
#endif

/* the model: the asm's operations as fmaf */
static inline void gxc_rig_model(const float *s, const float *M, float *po,
				 float *no)
{
	for (int c = 0; c < 3; ++c) {
		float a = s[0] * M[c];

		a = fmaf(s[1], M[4 + c], a);
		a = fmaf(s[2], M[8 + c], a);
		po[c] = a + M[12 + c];
		float n = s[3] * M[c];

		n = fmaf(s[4], M[4 + c], n);
		n = fmaf(s[5], M[8 + c], n);
		no[c] = n;
	}
}

static inline void gxc_wgt_model(const float *s, const float *A, const float *B,
				 float *po, float *no)
{
	for (int c = 0; c < 3; ++c) {
		float a = s[0] * A[c];

		a = fmaf(s[1], A[4 + c], a), a = fmaf(s[2], A[8 + c], a),
		a = fmaf(s[3], A[12 + c], a);
		float b = s[7] * B[c];

		b = fmaf(s[8], B[4 + c], b), b = fmaf(s[9], B[8 + c], b),
		b = fmaf(s[10], B[12 + c], b);
		po[c] = a + b;
		float na = s[4] * A[c];

		na = fmaf(s[5], A[4 + c], na);
		na = fmaf(s[6], A[8 + c], na);
		float nb = s[11] * B[c];

		nb = fmaf(s[12], B[4 + c], nb);
		nb = fmaf(s[13], B[8 + c], nb);
		no[c] = na + nb;
	}
}

/* the lever: the paired-single skin (the model off the Wii) */
static int g_skinps;
static int g_skinps_dry; /* FFXI_GX_CHARS_SKINPS_DRY=1: both ways, compared */
static struct GxcSkinPsStats g_psn;

/*
 * the output's lines zeroed up to the vertex `upto`'s end (only whole lines
 * inside the `total` vertices; `at` the next line's byte, 0 start)
 */
static inline uint32_t zero_upto(float *base, uint32_t at, uint32_t upto_v,
				 uint32_t total, uint32_t lim)
{
	const uint32_t end = 12u * (upto_v + 1 < total ? upto_v + 1 : total);

	while (at < end && at + 32u <= lim) {
		gxc_zero_line((uint8_t *)base + at);
		at += 32u;
	}
	return at;
}

static void skin_ps(const struct GxcMesh *m, const float *pal, uint32_t nb,
		    int pass, float *pos, float *nrm, float box[6], int use_asm,
		    int zero)
{
	const uint32_t nr = m->nr, nw = m->nw, sel = pass ? 2 : 0,
		       total = m->total;
	float t[14];
	uint32_t zp = 0, zn = 0;
	struct GxcBox bx;

	gxc_box_init(&bx);
	/*
	 * a vertex's duplicates are written when it is, so the lines of the
	 * duplicates' region, and the one it starts in, are zeroed first and
	 * the vertices' own lines below it as the pass goes: `zlim` is the byte
	 * where the first of them ends
	 */
	uint32_t zlim = 12u * total;

	if (zero && m->nd) {
		const uint32_t from = (12u * (nr + nw)) & ~31u;

		for (uint32_t at = from; at + 32u <= 12u * total; at += 32u) {
			gxc_zero_line((uint8_t *)pos + at);
			gxc_zero_line((uint8_t *)nrm + at);
		}
		zlim = from;
	}
	/*
	 * (a vertex's own lines and the next vertex's: the first lines before
	 * the first vertex)
	 */
	for (uint32_t i = 0; i < nr; ++i) {
		const float *s = m->rig + 6 * i;

		if (!(i & 3))
			gxc_touch(s + 24);
		const float *M = pal + 16 * (m->bones[4 * i + sel] < nb ?
						     m->bones[4 * i + sel] :
						     0);
		if (pass) {
			const float *sg = SIGN[m->axes[i] & 3];

			for (int c = 0; c < 3; ++c)
				t[c] = s[c] * sg[c],
				t[3 + c] = s[3 + c] * sg[c];
			s = t;
		}
		if (zero)
			zp = zero_upto(pos, zp, i + 1, total, zlim),
			zn = zero_upto(nrm, zn, i + 1, total, zlim);
		float *po = pos + 3 * i;
		float *no = nrm + 3 * i;
#if defined(GXC_HAVE_PS)
		if (use_asm)
			gxc_rig_asm(s, M, po, no);
		else
#endif
			gxc_rig_model(s, M, po, no);
		gxc_box_add(&bx, po[0], po[1], po[2]);
		gxc_dups(m, i, pos, nrm, po[0], po[1], po[2], no[0], no[1],
			 no[2]);
	}
	for (uint32_t i = 0; i < nw; ++i) {
		const float *s = m->wgt + 14 * i;

		if (!(i & 1))
			gxc_touch(s + 28);
		const uint8_t *bo = m->bones + 4 * (nr + i);
		const float *A = pal + 16 * (bo[sel] < nb ? bo[sel] : 0);
		const float *B =
			pal + 16 * (bo[sel + 1] < nb ? bo[sel + 1] : 0);
		if (pass) {
			const float *sa = SIGN[m->axes[nr + i] & 3];
			const float *sb = SIGN[(m->axes[nr + i] >> 2) & 3];

			for (int c = 0; c < 3; ++c) {
				t[c] = s[c] * sa[c], t[3] = s[3],
				t[4 + c] = s[4 + c] * sa[c];
				t[7 + c] = s[7 + c] * sb[c], t[10] = s[10],
				      t[11 + c] = s[11 + c] * sb[c];
			}
			s = t;
		}
		if (zero)
			zp = zero_upto(pos, zp, nr + i + 1, total, zlim),
			zn = zero_upto(nrm, zn, nr + i + 1, total, zlim);
		float *po = pos + 3 * (nr + i);
		float *no = nrm + 3 * (nr + i);
#if defined(GXC_HAVE_PS)
		if (use_asm)
			gxc_wgt_asm(s, A, B, po, no);
		else
#endif
			gxc_wgt_model(s, A, B, po, no);
		gxc_box_add(&bx, po[0], po[1], po[2]);
		gxc_dups(m, nr + i, pos, nrm, po[0], po[1], po[2], no[0], no[1],
			 no[2]);
	}
	gxc_box_store(&bx, box);
	(void)use_asm;
}

/*
 * the largest difference of two skins as a share of the sum of the terms'
 * magnitudes is what the test bounds; here (the dry check) a plain bound: 1e-5
 * of the larger magnitude, 1e-6 absolute
 */
static int skin_close(float a, float b)
{
	float d = fabsf(a - b), m = fabsf(a) > fabsf(b) ? fabsf(a) : fabsf(b);

	return d <= 1e-6f || d <= 1e-5f * m;
}

static void skin_ps_entry(const struct GxcMesh *m, const float *pal,
			  uint32_t nb, int pass, float *pos, float *nrm,
			  float box[6])
{
#if defined(GXC_HAVE_PS)
	const int use_asm = 1;
#else
	const int use_asm = 0;
#endif
	/*
	 * dcbz only where both arrays start a line (the zeroed lines are inside
	 * the arrays and written whole)
	 */
	const int zero = !(((uintptr_t)pos | (uintptr_t)nrm) & 31u);

	skin_ps(m, pal, nb, pass, pos, nrm, box, use_asm, zero);
	if (!g_skinps_dry)
		return;
	const uint32_t n = 6 * m->total;
	static float *scratch;
	static uint32_t cap;

	if (cap < n) {
		free(scratch);
		scratch = (float *)malloc((cap = n + 1024) * sizeof(float));
		if (!scratch)
			return (void)(cap = 0);
	}
	float b2[6];

	gxc_skin_scalar(m, pal, nb, pass, scratch, scratch + 3 * m->total, b2);
	++g_psn.dry_passes;
	for (uint32_t i = 0; i < 3 * m->total; ++i) {
		if (!skin_close(pos[i], scratch[i]) ||
		    !skin_close(nrm[i], scratch[3 * m->total + i]))
			++g_psn.dry_mismatch;
		float dp = fabsf(pos[i] - scratch[i]),
		      dn = fabsf(nrm[i] - scratch[3 * m->total + i]);
		g_psn.dry_pos = dp > g_psn.dry_pos ? dp : g_psn.dry_pos,
		g_psn.dry_nrm = dn > g_psn.dry_nrm ? dn : g_psn.dry_nrm;
	}
	for (int c = 0; c < 6; ++c)
		if (!skin_close(box[c], b2[c]))
			++g_psn.dry_mismatch;
}

/*
 * the paired singles against the model on random vertices (the lever refuses on
 * the console if they differ), and the model's dcbz plan against a
 * sentinel-filled output: 1 ok
 */
int gxc_skinps_selftest(char *why, unsigned int nwhy)
{
	if (why && nwhy)
		why[0] = 0;
#if defined(GXC_HAVE_PS)
	static float Mx[2][16], s[14], pa[3], na[3], pb[3], nb2[3];
	uint32_t r = 0x2545f491u;

	for (int k = 0; k < 256; ++k) {
		for (int i = 0; i < 32; ++i) {
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			Mx[i >> 4][i & 15] =
				(float)(int32_t)(r & 0xffffu) / 8192.0f - 4.0f;
		}
		for (int i = 0; i < 14; ++i) {
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			s[i] = (float)(int32_t)(r & 0xffffu) / 16384.0f - 2.0f;
		}
		gxc_wgt_asm(s, Mx[0], Mx[1], pa, na),
			gxc_wgt_model(s, Mx[0], Mx[1], pb, nb2);
		for (int c = 0; c < 3; ++c)
			if (!skin_close(pa[c], pb[c]) ||
			    !skin_close(na[c], nb2[c])) {
				if (why && nwhy)
					snprintf(
						why, nwhy,
						"weighted case %d, column %d: paired %g %g, model %g %g",
						k, c, (double)pa[c],
						(double)na[c], (double)pb[c],
						(double)nb2[c]);
				return 0;
			}
		gxc_rig_asm(s, Mx[0], pa, na);
		gxc_rig_model(s, Mx[0], pb, nb2);
		for (int c = 0; c < 3; ++c)
			if (!skin_close(pa[c], pb[c]) ||
			    !skin_close(na[c], nb2[c])) {
				if (why && nwhy)
					snprintf(
						why, nwhy,
						"rigid case %d, column %d: paired %g %g, model %g %g",
						k, c, (double)pa[c],
						(double)na[c], (double)pb[c],
						(double)nb2[c]);
				return 0;
			}
	}
#endif
	return 1;
}

int gxc_skinps_set(int on, char *why, unsigned int nwhy)
{
	if (on && !gxc_skinps_selftest(why, nwhy))
		return g_skinps = 0, -1;
	g_skinps = on ? 1 : 0;
	return 0;
}

int gxc_skinps_get(void)
{
	return g_skinps;
}

void gxc_skinps_dry(int on)
{
	g_skinps_dry = on;
}

void gxc_skinps_stats(struct GxcSkinPsStats *out)
{
	*out = g_psn;
}

void gxc_skinps_skin(const struct GxcMesh *m, const float *pal, uint32_t nb,
		     int pass, float *pos, float *nrm, float box[6], int asm_on,
		     int zero)
{
#if !defined(GXC_HAVE_PS)
	asm_on = 0;
#endif
	skin_ps(m, pal, nb, pass, pos, nrm, box, asm_on, zero);
}

void gxc_skin(const struct GxcMesh *m, const float *pal, uint32_t nb, int pass,
	      float *pos, float *nrm, float box[6])
{
	if (g_skinps)
		skin_ps_entry(m, pal, nb, pass, pos, nrm, box);
	else
		gxc_skin_scalar(m, pal, nb, pass, pos, nrm, box);
}

void **gxc_group(struct GxcMesh *m, uint32_t first, uint32_t count,
		 uint32_t prim)
{
	for (uint32_t i = 0; i < m->ngroups; ++i)
		if (m->groups[i].first == first &&
		    m->groups[i].count == count && m->groups[i].prim == prim)
			return &m->groups[i].list;
	if (m->ngroups == m->capgroups) {
		uint32_t cap = m->capgroups ? m->capgroups * 2 : 8;

		if (cap > 4096)
			return NULL;
		struct GxcGroup *g =
			(struct GxcGroup *)realloc(m->groups, cap * sizeof(*g));
		if (!g)
			return NULL;
		m->groups = g;
		m->capgroups = cap;
	}
	struct GxcGroup *g = &m->groups[m->ngroups++];

	g->first = first;
	g->count = count;
	g->prim = prim;
	g->list = NULL;
	return &g->list;
}

/*
 * the cache
 */
static uint32_t slot_of(uint32_t res)
{
	return ((res >> 4) * 2654435761u) >> 22;
}

static uint32_t iface_bit(uint32_t iface)
{
	return ((iface >> 2) * 2654435761u) >> 19;
}

static void pages_mark(struct GxcCache *c, const struct GxcMesh *m)
{
	uint32_t a = iface_bit(m->ib), b = iface_bit(m->uv);

	c->ifaces[a >> 3] |= (uint8_t)(1u << (a & 7)),
		c->ifaces[b >> 3] |= (uint8_t)(1u << (b & 7));
	for (int k = 0; k < GXC_RANGES; ++k)
		for (uint32_t p = m->lo[k] >> 16;
		     p <= ((m->hi[k] ? m->hi[k] - 1 : 0) >> 16) && p < 65536;
		     ++p)
			c->pages[p >> 3] |= (uint8_t)(1u << (p & 7));
}

void gxc_cache_init(struct GxcCache *c, uint32_t cap_bytes,
		    void (*release)(void *list))
{
	memset(c, 0, sizeof(*c));
	c->cap_bytes = cap_bytes;
	c->release = release;
}

static void bury(struct GxcCache *c, struct GxcMesh *m)
{
	c->n--;
	c->bytes -= m->bytes;
	if (m->prog)
		/* (counted in m->bytes too: gxc_cache_compile) */
		c->prog_bytes -= m->prog->bytes;
	m->last_frame = c->frame; /* (now the frame it was dropped in) */
	m->next = c->grave;
	c->grave = m;
}

/*
 * the bitmaps made again from the meshes kept (a dropped mesh's bits otherwise
 * stay: frees and buffer writes there would go through every bucket for good)
 */
static void remark(struct GxcCache *c)
{
	memset(c->pages, 0, sizeof(c->pages));
	memset(c->ifaces, 0, sizeof(c->ifaces));
	for (uint32_t b = 0; b < 1024; ++b)
		for (struct GxcMesh *m = c->bucket[b]; m; m = m->next)
			pages_mark(c, m);
}

void gxc_cache_frame(struct GxcCache *c, uint32_t frame)
{
	c->frame = frame;
	if (frame % GXC_REMARK_FRAMES == 0)
		remark(c);
	for (struct GxcMesh **pp = &c->grave; *pp;) {
		struct GxcMesh *m = *pp;

		if (frame - m->last_frame >= GXC_GRAVE_FRAMES) {
			*pp = m->next;
			gxc_free(m, c->release);
			free(m);
		} else
			pp = &m->next;
	}
}

/*
 * the least recently drawn meshes given up until `need` more bytes fit (not
 * those drawn this frame)
 */
static void evict(struct GxcCache *c, uint32_t need)
{
	while (c->bytes + need > c->cap_bytes && c->n) {
		struct GxcMesh **best = NULL;

		for (uint32_t b = 0; b < 1024; ++b)
			for (struct GxcMesh **pp = &c->bucket[b]; *pp;
			     pp = &(*pp)->next)
				if ((*pp)->last_frame != c->frame &&
				    (!best ||
				     (*pp)->last_frame < (*best)->last_frame))
					best = pp;
		if (!best)
			return;
		struct GxcMesh *m = *best;
		*best = m->next;
		bury(c, m);
		c->evicted++;
	}
}

struct GxcMesh *gxc_cache_get(struct GxcCache *c, uint32_t res, uint32_t uvmem,
			      uint32_t uvsize, uint32_t frame, int *built)
{
	*built = 0;
	c->frame = frame;
	struct GxcMesh **head = &c->bucket[slot_of(res)];

	for (struct GxcMesh **pp = head; *pp; pp = &(*pp)->next) {
		struct GxcMesh *m = *pp;

		if (m->res != res)
			continue;
		if (gxc_same(m, res)) {
			m->last_frame = frame;
			return m;
		}
		*pp = m->next; /* (another mesh where it was: made again) */
		bury(c, m);
		c->stale++;
		break;
	}
	struct GxcMesh *m = (struct GxcMesh *)malloc(sizeof(*m));

	if (!m)
		return NULL;
	if (!gxc_build(m, res, uvmem, uvsize)) {
		free(m);
		return NULL;
	}
	if (m->bytes > c->cap_bytes / 2) {
		gxc_free(m, NULL);
		free(m);
		return NULL;
	}
	evict(c, m->bytes);
	if (c->bytes + m->bytes > c->cap_bytes) {
		gxc_free(m, NULL);
		free(m);
		return NULL;
	}
	m->last_frame = frame;
	m->next = *head;
	*head = m;
	c->n++;
	c->bytes += m->bytes;
	c->built++;
	pages_mark(c, m);
	*built = 1;
	return m;
}

uint32_t gxc_cache_freed(struct GxcCache *c, uint32_t lo, uint32_t hi)
{
	if (hi <= lo || !c->n)
		return 0;
	int any = 0;

	for (uint32_t p = lo >> 16; p <= ((hi - 1) >> 16) && !any; ++p)
		any = (c->pages[p >> 3] >> (p & 7)) & 1;
	if (!any)
		return 0;
	uint32_t n = 0;

	c->scans++;
	for (uint32_t b = 0; b < 1024; ++b)
		for (struct GxcMesh **pp = &c->bucket[b]; *pp;) {
			struct GxcMesh *m = *pp;
			int hit = 0;

			for (int k = 0; k < GXC_RANGES && !hit; ++k)
				hit = m->lo[k] < hi && lo < m->hi[k];
			if (hit)
				*pp = m->next, bury(c, m), ++n;
			else
				pp = &m->next;
		}
	c->dropped_free += n;
	return n;
}

uint32_t gxc_cache_buffer(struct GxcCache *c, uint32_t iface)
{
	uint32_t n = 0;
	uint32_t bit = iface_bit(iface);

	if (!iface || !c->n || !((c->ifaces[bit >> 3] >> (bit & 7)) & 1))
		return 0;
	c->scans++;
	for (uint32_t b = 0; b < 1024; ++b)
		for (struct GxcMesh **pp = &c->bucket[b]; *pp;) {
			struct GxcMesh *m = *pp;

			if (m->ib == iface || m->uv == iface)
				*pp = m->next, bury(c, m), ++n;
			else
				pp = &m->next;
		}
	c->dropped_buffer += n;
	return n;
}

int gxc_cache_drop(struct GxcCache *c, uint32_t res)
{
	for (struct GxcMesh **pp = &c->bucket[slot_of(res)]; *pp;
	     pp = &(*pp)->next)
		if ((*pp)->res == res) {
			struct GxcMesh *m = *pp;
			*pp = m->next;
			bury(c, m);
			return 1;
		}
	return 0;
}

void gxc_cache_clear(struct GxcCache *c)
{
	for (uint32_t b = 0; b < 1024; ++b)
		while (c->bucket[b]) {
			struct GxcMesh *m = c->bucket[b];

			c->bucket[b] = m->next;
			bury(c, m);
		}
	memset(c->pages, 0, sizeof(c->pages)),
		memset(c->ifaces, 0, sizeof(c->ifaces));
}

/*
 * stage B: the command stream compiled (gxchars_core.h struct GxcProg)
 */
/*
 * the segments' ways come from the characters' runtime's pool
 * (runtime/portable/d3d8.c), given back to it; a build without d3d8.c makes
 * none
 */
extern void d3d8_cpkt_ways_free(void *ways) __attribute__((weak));
void gxc_prog_free(struct GxcProg *p, void (*release)(void *list))
{
	if (!p)
		return;
	for (uint32_t i = 0; i < p->nsegs; ++i) {
		if (p->segs[i].list && release)
			release(p->segs[i].list);
		if (p->segs[i].cpkt) {
			/*
			 * (the segment's ways: their handles name the
			 * records, which outlive them)
			 */
			if (d3d8_cpkt_ways_free)
				d3d8_cpkt_ways_free(p->segs[i].cpkt);
			else
				free(p->segs[i].cpkt);
		}
	}
	free(p->steps);
	free(p->idx);
	free(p->segs);
	free(p);
}

/*
 * the step at p: its kind, op and n, and the next op's address; 0: an op the
 * game does not know
 */
static int step_at(uint32_t p, struct GxcStep *s, uint32_t *next)
{
	uint16_t op = rd16(p);

	memset(s, 0, sizeof(*s));
	s->at = p;
	if (op & 0x8000) {
		uint32_t k = (op >> 4) & 15;

		if (k == 1) {
			s->kind = GXC_STEP_MAT;
			s->op = op;
			*next = p + 0x2e;
		} else if (k == 0)
			s->kind = GXC_STEP_TEX, s->op = (uint16_t)(op & ~1u),
			*next = p + 0x12;
		else
			return 0;
		return 1;
	}
	uint32_t n = rd16(p + 2);

	s->op = op;
	s->n = (uint16_t)n;
	if (op == 0x54)
		s->kind = GXC_STEP_DRAW, s->prim = 4, s->count = 3 * n,
		*next = p + 4 + 30 * n;
	else if (op == 0x5453)
		s->kind = GXC_STEP_DRAW, s->prim = 5, s->count = n + 2,
		*next = p + 0x18 + 10 * n;
	else if (op == 0x43) {
		s->kind = GXC_STEP_SKIP;
		*next = p + 4 + 10 * n;
	} else if (op == 0x4353) {
		s->kind = GXC_STEP_SKIP;
		*next = p + 0xc + 2 * n;
	} else
		return 0;
	return 1;
}

int gxc_compile(struct GxcMesh *m, uint32_t res, uint32_t ibmem,
		uint32_t ibsize)
{
	enum { MAXSTEPS = 4096 };
	if (m->prog) {
		/* (the caller released its lists) */
		gxc_prog_free(m->prog, NULL);
		m->prog = NULL;
	}
	uint32_t cmd = rd32(res + 0x36);

	if (!cmd)
		return GXC_COMPILE_OP;
	/*
	 * (counted first: the steps' array the stream's size, not MAXSTEPS' 128
	 * KB asked of the heap at every compile)
	 */
	uint32_t n = 0, p = cmd;
	int ended = 0;

	while (n < MAXSTEPS) {
		if (rd16(p) == 0xffff) {
			ended = 1;
			break;
		}
		struct GxcStep s;
		uint32_t next = 0;

		if (!step_at(p, &s, &next))
			return GXC_COMPILE_OP;
		++n;
		p = next;
	}
	if (!ended)
		return GXC_COMPILE_OP;
	struct GxcStep *steps =
		(struct GxcStep *)malloc((size_t)(n ? n : 1) * sizeof(*steps));
	if (!steps)
		return GXC_COMPILE_MEMORY;
	uint32_t e = 0, nseg = 0, run = 0, maxops = 0;
	int in_seg = 0;
	const uint32_t ib_count = ibsize / 2;

	p = cmd;
	for (uint32_t i = 0; i < n; ++i) {
		struct GxcStep *s = &steps[i];
		uint32_t next = 0;

		if (!step_at(p, s, &next))
			/*
			 * (the stream changed between the passes: not on the
			 * game's thread)
			 */
			return free(steps), GXC_COMPILE_OP;
		if (s->kind == GXC_STEP_DRAW) {
			if (e + s->count > ib_count || e + s->count < e)
				return free(steps), GXC_COMPILE_RANGE;
			if (!in_seg) {
				in_seg = 1;
				++nseg;
				run = 0;
			}
			s->seg = nseg - 1;
			s->first = e;
			++run;
			maxops = run > maxops ? run : maxops;
			e += s->count;
		} else if (s->kind != GXC_STEP_SKIP)
			in_seg =
				/* (a record: the next draw starts a segment) */
				0;
		p = next;
	}
	struct GxcProg *g = (struct GxcProg *)calloc(1, sizeof(*g));
	uint32_t *idx = (uint32_t *)malloc((size_t)(e ? e : 1) * 4);
	struct GxcSeg *segs =
		(struct GxcSeg *)calloc(nseg ? nseg : 1, sizeof(*segs));
	if (!g || !idx || !segs)
		return free(g), free(idx), free(segs), free(steps),
		       GXC_COMPILE_MEMORY;
	for (uint32_t k = 0; k < e; ++k)
		/* (the guest's little-endian words as the host's) */
		idx[k] = rd16(ibmem + 2 * k);
	for (uint32_t i = 0; i < n; ++i) {
		struct GxcStep *s = &steps[i];

		if (s->kind != GXC_STEP_DRAW)
			continue;
		uint32_t lo = 0xffffffffu, hi = 0;

		for (uint32_t k = s->first; k < s->first + s->count; ++k)
			lo = idx[k] < lo ? idx[k] : lo,
			hi = idx[k] > hi ? idx[k] : hi;
		if (!s->count)
			lo = hi = 0;
		if (hi >= m->total)
			return free(g), free(idx), free(segs), free(steps),
			       GXC_COMPILE_INDEX;
		s->lo = lo;
		s->hi = hi;
	}
	static uint32_t serial;

	if (++serial == 0)
		serial = 1;
	g->serial = serial;
	g->cmd = cmd, g->end = p, g->steps = steps, g->nsteps = n, g->idx = idx,
	g->nidx = e, g->segs = segs, g->nsegs = nseg;
	g->maxops = maxops;
	g->bytes = (uint32_t)(sizeof(*g) + (size_t)n * sizeof(*steps) +
			      (size_t)e * 4 + (size_t)nseg * sizeof(*segs));
	m->prog = g;
	return GXC_COMPILE_OK;
}

int gxc_cache_compile(struct GxcCache *c, struct GxcMesh *m, uint32_t res,
		      uint32_t ibmem, uint32_t ibsize)
{
	if (m->prog) {
		m->bytes -= m->prog->bytes, c->bytes -= m->prog->bytes,
			c->prog_bytes -= m->prog->bytes;
		/* (the caller released its lists) */
		gxc_prog_free(m->prog, NULL);
		m->prog = NULL;
	}
	int r = gxc_compile(m, res, ibmem, ibsize);

	if (r != GXC_COMPILE_OK)
		return r;
	const uint32_t b = m->prog->bytes;

	evict(c, b); /* (never m: drawn this frame) */
	if (c->bytes + b > c->cap_bytes) {
		gxc_prog_free(m->prog, NULL);
		m->prog = NULL;
		++c->prog_capped;
		return GXC_COMPILE_MEMORY;
	}
	m->bytes += b;
	c->bytes += b;
	c->prog_bytes += b;
	return GXC_COMPILE_OK;
}

int gxc_prog_same(const struct GxcMesh *m, uint32_t res)
{
	const struct GxcProg *g = m->prog;

	if (!g || rd32(res + 0x36) != g->cmd)
		return 0;
	for (uint32_t i = 0; i < g->nsteps; ++i) {
		const struct GxcStep *s = &g->steps[i];
		uint16_t op = rd16(s->at);

		if (s->kind == GXC_STEP_TEX)
			op = (uint16_t)(op & ~1u);
		if (op != s->op ||
		    ((s->kind == GXC_STEP_DRAW || s->kind == GXC_STEP_SKIP) &&
		     rd16(s->at + 2) != s->n))
			return 0;
	}
	return rd16(g->end) == 0xffff; /* (and its end where it was) */
}

/*
 * G1 count: what character skinning on GX's matrix palette (envelope
 * matrices) would find in a mesh, counted from the mesh and its compiled
 * stream; nothing is changed.
 */

/*
 * the rest pose of a skeleton (Sk2 at guest address sk2: n bones at +0x32, each
 * 0x1e bytes from +0x34: the parent byte, one more, the rest quaternion x y z
 * w, the rest translation), as the pose's f_10034620 and f_100347d0 build it
 * with every motion channel at its default: each bone's matrix its local
 * rotation and translation times its parent's (D3D row vectors, 16 floats a
 * bone, the root's own translation and turn left in: a pose-wide shift and
 * rotation that no difference of two points sees). Returns the bones (0: none
 * or over `cap`).
 */
uint32_t gxc_g1_rest(uint32_t sk2, float *out, uint32_t cap)
{
	if (!sk2)
		return 0;
	uint32_t n = rd16(sk2 + 0x32);

	if (!n || n > cap)
		return 0;
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t rec = sk2 + 0x34u + 0x1eu * i;
		uint32_t par = rd8(rec);
		float x = rdf32(rec + 2), y = rdf32(rec + 6),
		      z = rdf32(rec + 10), w = rdf32(rec + 14);
		float l2 = x * x + y * y + z * z + w * w,
		      s = l2 > 1e-12f ? 1.0f / sqrtf(l2) : 1.0f;
		x *= s;
		y *= s;
		z *= s;
		w *= s;
		float L[16] = { 0 };

		L[0] = 1.0f - 2.0f * (z * z + y * y),
		L[1] = 2.0f * (z * w + y * x), L[2] = 2.0f * (z * x - y * w);
		L[4] = 2.0f * (y * x - z * w),
		L[5] = 1.0f - 2.0f * (z * z + x * x),
		L[6] = 2.0f * (w * x + z * y);
		L[8] = 2.0f * (y * w + z * x), L[9] = 2.0f * (z * y - w * x),
		L[10] = 1.0f - 2.0f * (y * y + x * x);
		L[12] = rdf32(rec + 0x12), L[13] = rdf32(rec + 0x16),
		L[14] = rdf32(rec + 0x1a), L[15] = 1.0f;
		float *o = out + 16 * i;

		if (i == 0 || par >= i)
			memcpy(o, L, sizeof(L));
		else {
			const float *P = out + 16 * par;

			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
					o[4 * r + c] = L[4 * r] * P[c] +
						       L[4 * r + 1] * P[4 + c] +
						       L[4 * r + 2] * P[8 + c] +
						       L[4 * r + 3] * P[12 + c];
		}
	}
	return n;
}

/*
 * a set of 64-bit keys (open addressing, keys never 0 here: bit 63 or a
 * weight's bits are set)
 */
struct G1Set {
	uint64_t *k;
	uint32_t cap, n;
};
static int g1_set_init(struct G1Set *s, uint32_t want)
{
	uint32_t c = 64;

	while (c < 2 * want + 16)
		c <<= 1;
	s->k = (uint64_t *)calloc(c, 8);
	s->cap = c;
	s->n = 0;
	return s->k != NULL;
}
static void g1_set_clear(struct G1Set *s)
{
	memset(s->k, 0, (size_t)s->cap * 8);
	s->n = 0;
}
static int g1_set_add(struct G1Set *s, uint64_t key) /* 1: new */
{
	uint64_t h = key * 0x9e3779b97f4a7c15ull;

	for (uint32_t i = (uint32_t)(h >> 40) & (s->cap - 1); 1;
	     i = (i + 1) & (s->cap - 1)) {
		if (!s->k[i])
			return s->k[i] = key, ++s->n, 1;
		if (s->k[i] == key)
			return 0;
	}
}

static uint32_t f2u(float f)
{
	union {
		float f;
		uint32_t u;
	} c = { f };
	return c.u;
}

/*
 * the slot a vertex needs in a palette: a rigid bone's matrix, or an envelope
 * (a, b, w); a weighted vertex of weight 0 on one side is that bone's rigid
 * vertex (the same sum, but for a term of zeros)
 */
static uint64_t g1_key(const struct GxcMesh *m, uint32_t v, int quant, int *env)
{
	*env = 0;
	if (v < m->nr)
		return (1ull << 63) | m->bones[4 * v];
	const float *s = m->wgt + 14 * (v - m->nr);
	const uint8_t *bo = m->bones + 4 * v;

	if (s[3] == 0.0f)
		return (1ull << 63) | bo[1];
	if (s[10] == 0.0f)
		return (1ull << 63) | bo[0];
	*env = 1;
	uint32_t w = quant ? 0x40000000u | (uint32_t)(s[3] * 64.0f + 0.5f) :
			     f2u(s[3]);
	return (uint64_t)bo[0] | (uint64_t)bo[1] << 8 | (uint64_t)w << 16;
}

int gxc_g1_count(const struct GxcMesh *m, const struct GxcProg *g,
		 const float *rest, uint32_t nrest, struct GxcG1 *out)
{
	static const float EPS[GXC_G1_EPS] = { 1e-4f, 1e-3f, 1e-2f, 1e-1f };

	memset(out, 0, sizeof(*out));
	out->nr = m->nr;
	out->nw = m->nw;
	out->total = m->total;
	const uint32_t nv = m->nr + m->nw;

	if (!nv)
		return 1;
	/* the weighted vertices against the rest pose */
	for (uint32_t i = 0; i < m->nw; ++i) {
		const float *s = m->wgt + 14 * i;
		const uint8_t *bo = m->bones + 4 * (m->nr + i);
		const float wa = s[3], wb = s[10];

		if (fabsf(wa + wb - 1.0f) > 1e-3f)
			++out->wsum_off;
		if (wa == 0.0f || wb == 0.0f) {
			++out->wdeg;
			continue;
		}
		if (!rest || bo[0] >= nrest || bo[1] >= nrest) {
			++out->wnorest;
			continue;
		}
		const float *A = rest + 16 * bo[0];
		const float *B = rest + 16 * bo[1];
		float ax = s[0] / wa, ay = s[1] / wa, az = s[2] / wa,
		      bx = s[7] / wb, by = s[8] / wb, bz = s[9] / wb;
		float pa[3], pb[3], na[3], nb[3];

		for (int c = 0; c < 3; ++c) {
			pa[c] = ax * A[c] + ay * A[4 + c] + az * A[8 + c] +
				A[12 + c];
			pb[c] = bx * B[c] + by * B[4 + c] + bz * B[8 + c] +
				B[12 + c];
			na[c] = s[4] * A[c] + s[5] * A[4 + c] + s[6] * A[8 + c];
			nb[c] = s[11] * B[c] + s[12] * B[4 + c] +
				s[13] * B[8 + c];
		}
		float d = sqrtf((pa[0] - pb[0]) * (pa[0] - pb[0]) +
				(pa[1] - pb[1]) * (pa[1] - pb[1]) +
				(pa[2] - pb[2]) * (pa[2] - pb[2]));
		float la = sqrtf(na[0] * na[0] + na[1] * na[1] + na[2] * na[2]),
		      lb = sqrtf(nb[0] * nb[0] + nb[1] * nb[1] + nb[2] * nb[2]);
		float dn = 9.0f;

		if (la > 1e-9f && lb > 1e-9f)
			dn = sqrtf((na[0] / la - nb[0] / lb) *
					   (na[0] / la - nb[0] / lb) +
				   (na[1] / la - nb[1] / lb) *
					   (na[1] / la - nb[1] / lb) +
				   (na[2] / la - nb[2] / lb) *
					   (na[2] / la - nb[2] / lb));
		++out->wcmp;
		for (int e = 0; e < GXC_G1_EPS; ++e) {
			out->wok[e] += d < EPS[e];
			out->nok[e] += dn < EPS[e];
		}
		out->dmax = d > out->dmax ? d : out->dmax;
	}
	if (!g)
		return 1;
	/*
	 * the stream's segments: slots (rigid bones, envelopes), packets of
	 * GXC_G1_SLOTS
	 */
	struct G1Set mesh_s, mesh_q, mesh_p, seg_s, pk;
	uint64_t *vkey = (uint64_t *)malloc((size_t)nv * 8 + 8);
	uint8_t *venv = (uint8_t *)malloc(nv + 1);
	uint8_t *touched = (uint8_t *)calloc(nv + 1, 1);

	if (!vkey || !venv || !touched || !g1_set_init(&mesh_s, nv) ||
	    !g1_set_init(&mesh_q, nv) || !g1_set_init(&mesh_p, nv) ||
	    !g1_set_init(&seg_s, nv) || !g1_set_init(&pk, GXC_G1_SLOTS + 4))
		return free(vkey), free(venv), free(touched), 0;
	for (uint32_t v = 0; v < nv; ++v) {
		int env;

		vkey[v] = g1_key(m, v, 0, &env);
		venv[v] = (uint8_t)env;
	}
	uint32_t mesh_env = 0;
	uint64_t pkkeys[GXC_G1_SLOTS + 4];
	uint32_t npk_cur = 0, pk_env_cur = 0, seg = ~0u, seg_env = 0,
		 seg_rig = 0;
	uint32_t run_tri = 0, run_step = ~0u, run_prim = 0;
	/*
	 * closing a packet: its slots' loads (a position and a normal matrix
	 * each: 5 bytes each)
	 */
#define PK_CLOSE()                                                         \
	do {                                                               \
		if (npk_cur) {                                             \
			++out->npk, out->pk_slots += npk_cur,              \
				out->pk_env += pk_env_cur;                 \
			out->pk_max = npk_cur > out->pk_max ? npk_cur :    \
							      out->pk_max; \
			out->dl_bytes += 10u * npk_cur;                    \
		}                                                          \
		npk_cur = pk_env_cur = 0, g1_set_clear(&pk);               \
	} while (0)
#define RUN_CLOSE()                                                        \
	do {                                                               \
		if (run_tri)                                               \
			out->dl_bytes += 3u + 7u * (run_prim == 5 ?        \
							    run_tri + 2u : \
							    3u * run_tri); \
		run_tri = 0;                                               \
	} while (0)
#define SEG_CLOSE()                                                           \
	do {                                                                  \
		if (seg != ~0u) {                                             \
			RUN_CLOSE();                                          \
			PK_CLOSE();                                           \
			++out->nseg, out->seg_env += seg_env,                 \
				out->seg_rig += seg_rig,                      \
				out->seg_slots += seg_s.n;                    \
			out->seg_max = seg_s.n > out->seg_max ? seg_s.n :     \
								out->seg_max; \
			out->pk_lb +=                                         \
				(seg_s.n + GXC_G1_SLOTS - 1) / GXC_G1_SLOTS;  \
		}                                                             \
		g1_set_clear(&seg_s), seg_env = seg_rig = 0;                  \
	} while (0)
	for (uint32_t si = 0; si < g->nsteps; ++si) {
		const struct GxcStep *st = &g->steps[si];

		if (st->kind != GXC_STEP_DRAW)
			continue;
		if (st->seg != seg) {
			SEG_CLOSE();
			seg = st->seg;
			run_step = ~0u;
		}
		const uint32_t ntri =
			st->prim == 5 ? (st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
		for (uint32_t t = 0; t < ntri; ++t) {
			uint32_t vi[3];

			for (int c = 0; c < 3; ++c) {
				uint32_t k = st->prim == 5 ?
						     t + (uint32_t)c :
						     3 * t + (uint32_t)c;
				uint32_t ix = g->idx[st->first + k];

				vi[c] = ix < nv ? ix : m->dupof[ix - nv];
			}
			uint64_t key[3];

			for (int c = 0; c < 3; ++c) {
				const uint32_t v = vi[c];
				/*
				 * an envelope's bones (its first weight below)
				 */
				const uint64_t pair =
					(uint64_t)m->bones[4 * v] |
					(uint64_t)m->bones[4 * v + 1] << 8;

				key[c] = vkey[v];
				if (!touched[v]) {
					touched[v] = 1;
					if (v < m->nr)
						++out->rtouch;
					else
						++out->wtouch;
				}
				if (g1_set_add(&seg_s, key[c]))
					venv[v] ? ++seg_env : ++seg_rig;
				if (g1_set_add(&mesh_s, key[c]))
					mesh_env += venv[v];
				if (!venv[v]) {
					if (g1_set_add(&mesh_q, key[c]))
						out->nenv_q += venv[v];
					continue;
				}
				const float w = m->wgt[14 * (v - m->nr) + 3];
				const uint32_t q = 0x40000000u |
						   (uint32_t)(w * 64.0f + 0.5f);

				if (g1_set_add(&mesh_q,
					       pair | (uint64_t)q << 16))
					out->nenv_q += venv[v];
				if (g1_set_add(&mesh_p, pair | 1ull << 63))
					++out->npair;
			}
			/*
			 * the triangle's slots against the packet: new ones,
			 * and a packet's end when they would not fit
			 */
			uint64_t nk[3];
			uint32_t nn = 0, nne = 0;

			for (int c = 0; c < 3; ++c) {
				int in = 0;

				for (uint32_t j = 0; j < npk_cur; ++j)
					in |= pkkeys[j] == key[c];
				for (uint32_t j = 0; j < nn; ++j)
					in |= nk[j] == key[c];
				if (!in) {
					nk[nn++] = key[c];
					nne += venv[vi[c]];
				}
			}
			if (npk_cur + nn > GXC_G1_SLOTS) {
				RUN_CLOSE();
				PK_CLOSE();
				run_step = ~0u;
				nn = 0;
				nne = 0;
				for (int c = 0; c < 3; ++c) {
					int in = 0;

					for (uint32_t j = 0; j < nn; ++j)
						in |= nk[j] == key[c];
					if (!in)
						nk[nn++] = key[c],
						nne += venv[vi[c]];
				}
			}
			for (uint32_t j = 0; j < nn; ++j)
				pkkeys[npk_cur++] = nk[j];
			pk_env_cur += nne;
			if (run_step != si) {
				RUN_CLOSE();
				run_step = si;
				run_prim = st->prim;
			}
			++run_tri;
			++out->ntri;
		}
		RUN_CLOSE();
		run_step = ~0u;
	}
	SEG_CLOSE();
	out->nenv = mesh_env, out->nslot = mesh_s.n,
	out->nrig = mesh_s.n - mesh_env;
	out->nkeys = mesh_s.n;
	out->keys = (uint64_t *)malloc((size_t)mesh_s.n * 8 + 8);
	if (out->keys) {
		uint32_t j = 0;

		for (uint32_t i = 0; i < mesh_s.cap; ++i)
			if (mesh_s.k[i])
				out->keys[j++] = mesh_s.k[i];
	} else
		out->nkeys = 0;
	free(mesh_s.k), free(mesh_q.k), free(mesh_p.k), free(seg_s.k),
		free(pk.k), free(vkey), free(venv), free(touched);
	(void)pk_env_cur;
	return 1;
}

/*
 * the G1 count, level 2 What the design's
 * lists would hold, counted from a mesh and its compiled stream: the normal
 * premise as vectors, the gap's distribution, the slots keyed over both halves
 * (with the mirror-invariant mark), the lists as 5.1-5.3 build them (the
 * allocator's loads, primitives cut, strips restarted, bytes lit and unlit) and
 * the bind columns. Nothing is changed.
 */

/*
 * a map from a 192-bit key to a number (first seen: n); keys are never all zero
 * in word 0
 */
struct G1Map {
	uint64_t (*k)[3];
	uint32_t *id;
	uint32_t cap, n;
};
static int g1_map_init(struct G1Map *s, uint32_t want)
{
	uint32_t c = 64;

	while (c < 2 * want + 16)
		c <<= 1;
	s->k = (uint64_t (*)[3])calloc(c, sizeof(*s->k)),
	s->id = (uint32_t *)calloc(c, 4), s->cap = c, s->n = 0;
	return s->k && s->id;
}
static void g1_map_free(struct G1Map *s)
{
	free(s->k);
	free(s->id);
	s->k = NULL;
	s->id = NULL;
}
/* the key's number; *fresh 1 when it was added */
static uint32_t g1_map_get(struct G1Map *s, uint64_t a, uint64_t b, uint64_t c,
			   int *fresh)
{
	uint64_t h = a * 0x9e3779b97f4a7c15ull ^
		     (b + 0x632be59bd9b4e019ull) * 0xc2b2ae3d27d4eb4full ^
		     (c + 0x1234567ull) * 0xff51afd7ed558ccdull;
	h ^= h >> 29;
	for (uint32_t i = (uint32_t)h & (s->cap - 1); 1;
	     i = (i + 1) & (s->cap - 1)) {
		if (!s->k[i][0]) {
			s->k[i][0] = a, s->k[i][1] = b, s->k[i][2] = c,
			s->id[i] = s->n++, *fresh = 1;
			return s->id[i];
		}
		if (s->k[i][0] == a && s->k[i][1] == b && s->k[i][2] == c)
			return *fresh = 0, s->id[i];
	}
}

struct G1Tri {
	uint32_t s[3]; /* the vertices' slots (both-halves keys) */
	uint32_t seg, op; /* the segment and the draw op's number */
	uint32_t t; /* the triangle's number within its op */
	uint8_t strip;
};

static uint32_t g1_pad32(uint32_t b)
{
	return (b + 31u) & ~31u;
}

struct G1Unit {
	uint32_t t0;
	uint8_t nt;
};

static int g1_in(const uint32_t *a, uint32_t n, uint32_t v)
{
	for (uint32_t j = 0; j < n; ++j)
		if (a[j] == v)
			return 1;
	return 0;
}

/* a unit's slots, each once, in the order its triangles name them */
static uint32_t g1_unit_slots(const struct G1Tri *tri, const struct G1Unit *u,
			      uint32_t req[6])
{
	uint32_t nr = 0;

	for (uint32_t k = 0; k < u->nt; ++k)
		for (int c = 0; c < 3; ++c)
			if (!g1_in(req, nr, tri[u->t0 + k].s[c]))
				req[nr++] = tri[u->t0 + k].s[c];
	return nr;
}

/*
 * A segment's slots, and greedy packets of ten in stream order. stamp marks
 * the slots seen in segment segn.
 */
static void g1_seg_packets(const struct G1Tri *tri, uint32_t i0, uint32_t i1,
			   uint32_t segn, uint32_t *stamp, struct GxcG1b *out)
{
	uint32_t pk[GXC_G1B_REGS + 4], npk_cur = 0, sslots = 0;

	for (uint32_t i = i0; i < i1; ++i) {
		uint32_t nn = 0, nk[3];

		for (int c = 0; c < 3; ++c) {
			uint32_t sl = tri[i].s[c];

			if (stamp[sl] != segn) {
				stamp[sl] = segn;
				++sslots;
			}
			if (!g1_in(pk, npk_cur, sl) && !g1_in(nk, nn, sl))
				nk[nn++] = sl;
		}
		if (npk_cur + nn > GXC_G1B_REGS) {
			if (npk_cur) {
				++out->npk2;
				out->pk_slots2 += npk_cur;
			}
			npk_cur = 0;
			nn = 0;
			for (int c = 0; c < 3; ++c)
				if (!g1_in(nk, nn, tri[i].s[c]))
					nk[nn++] = tri[i].s[c];
		}
		for (uint32_t j = 0; j < nn; ++j)
			pk[npk_cur++] = nk[j];
	}
	if (npk_cur) {
		++out->npk2;
		out->pk_slots2 += npk_cur;
	}
	out->seg_slots2 += sslots;
	if (sslots > out->seg_max2)
		out->seg_max2 = sslots;
}

/*
 * Belady: the register for a missing slot is a free one, else the one whose
 * slot (not wanted by this unit) is next needed furthest ahead.
 */
static uint32_t g1_belady_pick(const uint32_t *reg, const uint32_t *req,
			       uint32_t nr, const uint32_t *cur,
			       const uint32_t *cnt, const uint32_t *occ,
			       const uint32_t *off)
{
	uint32_t pick = ~0u, far = 0;

	for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
		if (reg[r] == ~0u)
			return r;
	for (uint32_t r = 0; r < GXC_G1B_REGS; ++r) {
		uint32_t sl = reg[r];

		if (g1_in(req, nr, sl))
			continue;
		uint32_t next = cur[sl] < cnt[sl] ? occ[off[sl] + cur[sl]] :
						    ~0u - 1u;
		if (pick == ~0u || next > far) {
			pick = r;
			far = next;
		}
	}
	return pick;
}

/* step 2's counts for one segment: tri[i0, i1) */
static void g1_segment(const struct G1Tri *tri, uint32_t i0, uint32_t i1,
		       uint32_t segn, uint32_t ns, uint32_t *stamp,
		       uint32_t *cnt, uint32_t *off, uint32_t *cur,
		       uint32_t *occ, struct G1Unit *unit, struct GxcG1b *out)
{
	++out->nseg;
	g1_seg_packets(tri, i0, i1, segn, stamp, out);
	/*
	 * the units: a strip's pair of triangles starting at an even one is
	 * one (its loads go before the even one)
	 */
	uint32_t nu = 0;

	for (uint32_t i = i0; i < i1;) {
		int pair = tri[i].strip && !(tri[i].t & 1) && i + 1 < i1 &&
			   tri[i + 1].op == tri[i].op;

		unit[nu].t0 = i;
		unit[nu].nt = (uint8_t)(pair ? 2 : 1);
		i += unit[nu++].nt;
	}
	/* each slot's units, in order (the allocator's next use) */
	uint32_t req[6], nr, acc = 0;

	memset(cnt, 0, (size_t)(ns + 2) * 4);
	for (uint32_t u = 0; u < nu; ++u) {
		nr = g1_unit_slots(tri, &unit[u], req);
		for (uint32_t j = 0; j < nr; ++j)
			++cnt[req[j]];
	}
	for (uint32_t s = 0; s < ns; ++s) {
		off[s] = acc;
		acc += cnt[s];
		cur[s] = 0;
	}
	memset(cnt, 0, (size_t)(ns + 2) * 4);
	for (uint32_t u = 0; u < nu; ++u) {
		nr = g1_unit_slots(tri, &unit[u], req);
		for (uint32_t j = 0; j < nr; ++j)
			occ[off[req[j]] + cnt[req[j]]++] = u;
	}
	uint32_t reg[GXC_G1B_REGS];

	for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
		reg[r] = ~0u;
	uint32_t loads = 0, nprim = 0, nref = 0, cutl = 0, cuts = 0;
	uint32_t resend = 0, op_cur = ~0u, op_tris = 0, op_cuts = 0;
	uint32_t op_strip = 0;

	for (uint32_t u = 0; u < nu; ++u) {
		const struct G1Tri *T0 = &tri[unit[u].t0];
		const int first_in_op = T0->op != op_cur;

		if (first_in_op) {
			if (op_cur != ~0u) {
				nprim += 1 + op_cuts;
				nref += op_strip ? op_tris + 2 * (1 + op_cuts) :
						   3 * op_tris;
			}
			op_cur = T0->op;
			op_tris = 0;
			op_cuts = 0;
			op_strip = T0->strip;
		}
		nr = g1_unit_slots(tri, &unit[u], req);
		uint32_t missing = 0;

		for (uint32_t j = 0; j < nr; ++j) {
			if (g1_in(reg, GXC_G1B_REGS, req[j]))
				continue;
			++missing;
			++loads;
			reg[g1_belady_pick(reg, req, nr, cur, cnt, occ, off)] =
				req[j];
		}
		for (uint32_t j = 0; j < nr; ++j)
			++cur[req[j]];
		if (missing && !first_in_op) {
			++op_cuts;
			if (op_strip) {
				++cuts;
				resend += 2;
			} else {
				++cutl;
			}
		}
		op_tris += unit[u].nt;
	}
	if (op_cur != ~0u) {
		nprim += 1 + op_cuts;
		nref += op_strip ? op_tris + 2 * (1 + op_cuts) : 3 * op_tris;
	}
	out->loads += loads;
	out->nprim += nprim;
	out->nref += nref;
	out->cut_list += cutl;
	out->cut_strip += cuts;
	out->resend += resend;
	out->list_lit += g1_pad32(10u * loads + 3u * nprim + 7u * nref);
	out->list_unlit += g1_pad32(5u * loads + 3u * nprim + 5u * nref);
}

/*
 * A vertex's key in step 2: lo the bones, mirror bones and axes (bit 63 a
 * rigid slot, bit 62 an envelope), hi an envelope's weights, wide its normal
 * lengths too. inv: the same under the mirror; seam: inv on a mirror axis.
 */
static void g1_vertex_key(const struct GxcMesh *m, uint32_t v, int mirror,
			  uint64_t *lo, uint64_t *hi, uint64_t *wide, int *inv,
			  int *seam, int *isenv)
{
	*hi = 0;
	*wide = 0;
	*inv = 0;
	*seam = 0;
	*isenv = 0;
	if (v < m->nr) {
		const float *r = m->rig + 6 * v;
		const uint32_t a = m->bones[4 * v], am = m->bones[4 * v + 2];
		const uint32_t ax = mirror ? m->axes[v] & 3 : 0;

		if (mirror) {
			*inv = am == a && (ax == 0 || r[ax - 1] == 0.0f);
			*seam = *inv && ax != 0;
			*lo = 1ull << 63 | a | (uint64_t)am << 8 |
			      (uint64_t)ax << 16;
		} else {
			*lo = 1ull << 63 | a;
		}
		return;
	}
	const float *s = m->wgt + 14 * (v - m->nr);
	const uint8_t *bo = m->bones + 4 * v;
	const uint32_t axa = mirror ? m->axes[v] & 3 : 0;
	const uint32_t axb = mirror ? (m->axes[v] >> 2) & 3 : 0;

	if (s[3] == 0.0f || s[10] == 0.0f) {
		/* a weight of 0 on one side: the other bone's rigid vertex */
		const int side = s[3] == 0.0f;
		const uint32_t a = bo[side], am = bo[2 + side];
		const uint32_t ax = side ? axb : axa;
		const float *p = s + 7 * side;

		if (mirror) {
			*inv = am == a && (ax == 0 || p[ax - 1] == 0.0f);
			*seam = *inv && ax != 0;
			*lo = 1ull << 63 | a | (uint64_t)am << 8 |
			      (uint64_t)ax << 16;
		} else {
			*lo = 1ull << 63 | a;
		}
		return;
	}
	*isenv = 1;
	if (mirror) {
		*inv = bo[2] == bo[0] && bo[3] == bo[1] &&
		       (axa == 0 || s[axa - 1] == 0.0f) &&
		       (axb == 0 || s[7 + axb - 1] == 0.0f);
		*seam = *inv && (axa || axb);
		*lo = 1ull << 62 | bo[0] | (uint64_t)bo[1] << 8 |
		      (uint64_t)bo[2] << 16 | (uint64_t)bo[3] << 24 |
		      (uint64_t)axa << 32 | (uint64_t)axb << 34;
	} else {
		*lo = 1ull << 62 | bo[0] | (uint64_t)bo[1] << 8;
	}
	*hi = (uint64_t)f2u(s[3]) | (uint64_t)f2u(s[10]) << 32;
	float la = sqrtf(s[4] * s[4] + s[5] * s[5] + s[6] * s[6]);
	float lb = sqrtf(s[11] * s[11] + s[12] * s[12] + s[13] * s[13]);

	*wide = (uint64_t)f2u(la) | (uint64_t)f2u(lb) << 32 | 1ull << 63;
}

int gxc_g1_count2(const struct GxcMesh *m, const struct GxcProg *g,
		  const float *rest, uint32_t nrest, int mirror,
		  struct GxcG1b *out)
{
	memset(out, 0, sizeof(*out));
	const uint32_t nv = m->nr + m->nw;

	if (!nv)
		return 1;
	out->cols = 2u * g1_pad32(12u * nv);
	/*
	 * the weighted vertices against the rest pose: the normal premise as
	 * vectors, and the gap
	 */
	for (uint32_t i = 0; rest && i < m->nw; ++i) {
		const float *s = m->wgt + 14 * i;
		const uint8_t *bo = m->bones + 4 * (m->nr + i);
		const double wa = s[3], wb = s[10];

		if (wa == 0.0 || wb == 0.0 || bo[0] >= nrest || bo[1] >= nrest)
			continue;
		const float *A = rest + 16 * bo[0];
		const float *B = rest + 16 * bo[1];
		double pa[3], pb[3], na[3], nb[3];

		for (int c = 0; c < 3; ++c) {
			pa[c] = ((double)s[0] * A[c] + (double)s[1] * A[4 + c] +
				 (double)s[2] * A[8 + c]) /
					wa +
				A[12 + c];
			pb[c] = ((double)s[7] * B[c] + (double)s[8] * B[4 + c] +
				 (double)s[9] * B[8 + c]) /
					wb +
				B[12 + c];
			na[c] = (double)s[4] * A[c] + (double)s[5] * A[4 + c] +
				(double)s[6] * A[8 + c];
			nb[c] = (double)s[11] * B[c] +
				(double)s[12] * B[4 + c] +
				(double)s[13] * B[8 + c];
		}
		++out->ncmp;
		double d = sqrt((pa[0] - pb[0]) * (pa[0] - pb[0]) +
				(pa[1] - pb[1]) * (pa[1] - pb[1]) +
				(pa[2] - pb[2]) * (pa[2] - pb[2]));
		out->gap_ok[0] += d < 1e-6, out->gap_ok[1] += d < 1e-5,
			out->gap_ok[2] += d < 1e-4;
		out->gmax = (float)d > out->gmax ? (float)d : out->gmax;
		double u[3], v[3];

		for (int c = 0; c < 3; ++c) {
			u[c] = na[c] / wa;
			v[c] = nb[c] / wb;
		}
		double dv = sqrt((u[0] - v[0]) * (u[0] - v[0]) +
				 (u[1] - v[1]) * (u[1] - v[1]) +
				 (u[2] - v[2]) * (u[2] - v[2]));
		out->vok[0] += dv < 1e-4;
		out->vok[1] += dv < 1e-3;
		out->vmax = (float)dv > out->vmax ? (float)dv : out->vmax;
		double la = sqrt((double)s[4] * s[4] + (double)s[5] * s[5] +
				 (double)s[6] * s[6]) /
			    wa;
		double lb = sqrt((double)s[11] * s[11] + (double)s[12] * s[12] +
				 (double)s[13] * s[13]) /
			    wb;
		out->lena_ok += fabs(la - 1.0) < 1e-3,
			out->lenb_ok += fabs(lb - 1.0) < 1e-3;
		out->lenr_ok += lb > 0.0 && fabs(la / lb - 1.0) < 1e-3;
	}
	if (!g)
		return 1;
	/*
	 * the triangles in stream order, their vertices' slots under the
	 * both-halves keys
	 */
	uint32_t ntri_all = 0;

	for (uint32_t si = 0; si < g->nsteps; ++si) {
		const struct GxcStep *st = &g->steps[si];

		if (st->kind == GXC_STEP_DRAW)
			ntri_all +=
				st->prim == 5 ?
					(st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
	}
	struct G1Tri *tri =
		(struct G1Tri *)malloc((size_t)(ntri_all + 1) * sizeof(*tri));
	uint32_t *id2 = (uint32_t *)malloc((size_t)nv * 4 + 4);
	uint8_t *touched = (uint8_t *)calloc(nv + 1, 1);
	struct G1Set s0;
	struct G1Map m2, m2nm, mw;

	memset(&m2, 0, sizeof(m2)), memset(&m2nm, 0, sizeof(m2nm)),
		memset(&mw, 0, sizeof(mw));
	if (!tri || !id2 || !touched || !g1_set_init(&s0, nv) ||
	    !g1_map_init(&m2, nv) || !g1_map_init(&m2nm, nv) ||
	    !g1_map_init(&mw, nv)) {
		free(tri);
		free(id2);
		free(touched);
		return 0;
	}
	memset(id2, 0xff, (size_t)nv * 4);
	uint32_t nt = 0, op = 0;

	for (uint32_t si = 0; si < g->nsteps; ++si) {
		const struct GxcStep *st = &g->steps[si];

		if (st->kind != GXC_STEP_DRAW)
			continue;
		const uint32_t ntri =
			st->prim == 5 ? (st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
		if (!ntri)
			continue;
		for (uint32_t t = 0; t < ntri; ++t) {
			struct G1Tri *T = &tri[nt++];

			T->seg = st->seg, T->op = op, T->t = t,
			T->strip = st->prim == 5;
			for (int c = 0; c < 3; ++c) {
				uint32_t k = st->prim == 5 ?
						     t + (uint32_t)c :
						     3 * t + (uint32_t)c;
				uint32_t ix = g->idx[st->first + k];
				uint32_t v = ix < nv ? ix : m->dupof[ix - nv];

				if (v >= nv)
					v = 0;
				if (id2[v] == ~0u) {
					/*
					 * the vertex's keys: pass 0's, both
					 * halves' (with and without the
					 * mirror-invariant mark), and widened
					 */
					int env0;
					uint64_t k0 = g1_key(m, v, 0, &env0);

					g1_set_add(&s0, k0);
					uint64_t lo, hi, wide;
					int inv, seam, isenv;

					g1_vertex_key(m, v, mirror, &lo, &hi,
						      &wide, &inv, &seam,
						      &isenv);
					int fresh;

					g1_map_get(&m2nm, lo, hi, 0, &fresh);
					if (mirror && inv)
						lo |= 1ull << 40, ++out->ninv,
							out->ninv_axis += seam;
					uint32_t id = g1_map_get(&m2, lo, hi, 0,
								 &fresh);
					out->nenv2 += fresh && isenv;
					g1_map_get(&mw, lo, hi, wide, &fresh);
					id2[v] = id;
				}
				T->s[c] = id2[v];
				touched[v] = 1;
			}
		}
		++op;
		out->nops = op;
	}
	out->ntri = nt;
	out->nslot0 = s0.n, out->nslot2 = m2.n, out->nslot_wide = mw.n,
	out->nslot2_nm = m2nm.n;
	out->tab = 32u * m2.n;
	{
		const uint32_t ns = m2.n;
		uint32_t *stamp = (uint32_t *)calloc(ns + 1, 4);
		uint32_t *cnt = (uint32_t *)calloc(ns + 2, 4);
		uint32_t *off = (uint32_t *)calloc(ns + 2, 4);
		uint32_t *cur = (uint32_t *)calloc(ns + 2, 4);
		uint32_t *occ =
			(uint32_t *)malloc((size_t)(3 * ntri_all + 8) * 4);
		struct G1Unit *unit = (struct G1Unit *)malloc(
			(size_t)(ntri_all + 1) * sizeof(*unit));
		if (!stamp || !cnt || !off || !cur || !occ || !unit) {
			free(stamp), free(cnt), free(off), free(cur), free(occ),
				free(unit);
			g1_set_clear(&s0), free(s0.k), g1_map_free(&m2),
				g1_map_free(&m2nm), g1_map_free(&mw), free(tri),
				free(id2), free(touched);
			return 0;
		}
		uint32_t segn = 0;

		for (uint32_t i0 = 0; i0 < nt;) {
			uint32_t i1 = i0;

			while (i1 < nt && tri[i1].seg == tri[i0].seg)
				++i1;
			++segn;
			g1_segment(tri, i0, i1, segn, ns, stamp, cnt, off, cur,
				   occ, unit, out);
			i0 = i1;
		}
		out->loads_ref = out->pk_slots2;
		free(stamp), free(cnt), free(off), free(cur), free(occ),
			free(unit);
	}
	/*
	 * the first-key counts are of the vertices the stream draws; the sets
	 * are done
	 */
	free(s0.k), g1_map_free(&m2), g1_map_free(&m2nm), g1_map_free(&mw),
		free(tri), free(id2), free(touched);
	return 1;
}

/* the palette skin's core */

struct GxcPalRest *gxc_pal_rest_make(const float *rest, uint32_t n)
{
	if (!rest || !n)
		return NULL;
	struct GxcPalRest *r = (struct GxcPalRest *)calloc(1, sizeof(*r));

	if (!r)
		return NULL;
	r->n = n;
	r->m = (float *)malloc((size_t)n * 64);
	r->inv = (float *)calloc(n, 64);
	r->ok = (uint8_t *)calloc(n, 1);
	if (!r->m || !r->inv || !r->ok)
		return gxc_pal_rest_free(r), NULL;
	memcpy(r->m, rest, (size_t)n * 64);
	for (uint32_t i = 0; i < n; ++i) {
		const float *R = rest + 16 * i;
		float *o = r->inv + 16 * i;

		o[0] = o[5] = o[10] = o[15] = 1.0f;
		const double a = R[0], b = R[1], c = R[2], d = R[4], e = R[5],
			     f = R[6], g = R[8], h = R[9], k = R[10];
		const double det = a * (e * k - f * h) - b * (d * k - f * g) +
				   c * (d * h - e * g);
		if (!(fabs(det) > 1e-12))
			continue;
		const double id = 1.0 / det;
		const double I[9] = {
			(e * k - f * h) * id, (c * h - b * k) * id,
			(b * f - c * e) * id, (f * g - d * k) * id,
			(a * k - c * g) * id, (c * d - a * f) * id,
			(d * h - e * g) * id, (b * g - a * h) * id,
			(a * e - b * d) * id
		};
		for (int row = 0; row < 3; ++row)
			for (int col = 0; col < 3; ++col)
				o[4 * row + col] = (float)I[3 * row + col];
		for (int col = 0; col < 3; ++col)
			o[12 + col] = (float)-((double)R[12] * I[col] +
					       (double)R[13] * I[3 + col] +
					       (double)R[14] * I[6 + col]);
		r->ok[i] = 1;
	}
	return r;
}

void gxc_pal_rest_free(struct GxcPalRest *r)
{
	if (r) {
		free(r->m);
		free(r->inv);
		free(r->ok);
		free(r);
	}
}

/*
 * a vertex's slot recipe: the rigid bone, or the envelope; lo, hi
 * the key; *rigid_side the weighted vertex whose other weight is 0 and this one
 * 1 (its stored position and normal are the rigid ones: the side's index, else
 * -1)
 */
static void pal_recipe(const struct GxcMesh *m, uint32_t v, int mirror,
		       struct GxcPalSlot *s, uint64_t *lo, uint64_t *hi,
		       int *rigid_side)
{
	memset(s, 0, sizeof(*s));
	*hi = 0, *rigid_side = -1;
	if (v < m->nr) {
		const float *r = m->rig + 6 * v;
		const uint32_t a = m->bones[4 * v], am = m->bones[4 * v + 2],
			       ax = mirror ? m->axes[v] & 3u : 0u;
		s->a = s->b = (uint8_t)a,
		s->am = s->bm = (uint8_t)(mirror ? am : a),
		s->axa = s->axb = (uint8_t)ax;
		s->inv = (uint8_t)(mirror && am == a &&
				   (ax == 0 || r[ax - 1] == 0.0f));
		*lo = mirror ? 1ull << 63 | a | (uint64_t)am << 8 |
				       (uint64_t)ax << 16 :
			       1ull << 63 | a;
	} else {
		const float *w = m->wgt + 14 * (v - m->nr);
		const uint8_t *bo = m->bones + 4 * v;
		const uint32_t axa = mirror ? m->axes[v] & 3u : 0u,
			       axb = mirror ? (m->axes[v] >> 2) & 3u : 0u;
		const int one = (w[3] == 1.0f && w[10] == 0.0f) ? 0 :
				(w[10] == 1.0f && w[3] == 0.0f) ? 1 :
								  -1;
		if (one >= 0) {
			/*
			 * (a weight of 1 on one side and 0 on the other: that
			 * bone's rigid vertex, the CPU path's sum to the bit)
			 */
			const uint32_t a = bo[one], am = bo[2 + one],
				       ax = one ? axb : axa;
			const float *p = w + 7 * one;

			s->a = s->b = (uint8_t)a,
			s->am = s->bm = (uint8_t)(mirror ? am : a),
			s->axa = s->axb = (uint8_t)ax;
			s->inv = (uint8_t)(mirror && am == a &&
					   (ax == 0 || p[ax - 1] == 0.0f));
			*lo = mirror ? 1ull << 63 | a | (uint64_t)am << 8 |
					       (uint64_t)ax << 16 :
				       1ull << 63 | a;
			*rigid_side = one;
		} else {
			s->env = 1, s->a = bo[0], s->b = bo[1], s->wa = w[3],
			s->wb = w[10];
			s->am = mirror ? bo[2] : bo[0],
			s->bm = mirror ? bo[3] : bo[1], s->axa = (uint8_t)axa,
			s->axb = (uint8_t)axb;
			s->inv =
				(uint8_t)(mirror && bo[2] == bo[0] &&
					  bo[3] == bo[1] &&
					  (axa == 0 || w[axa - 1] == 0.0f) &&
					  (axb == 0 || w[7 + axb - 1] == 0.0f));
			*lo = mirror ?
				      1ull << 62 | bo[0] |
					      (uint64_t)bo[1] << 8 |
					      (uint64_t)bo[2] << 16 |
					      (uint64_t)bo[3] << 24 |
					      (uint64_t)axa << 32 |
					      (uint64_t)axb << 34 :
				      1ull << 62 | bo[0] | (uint64_t)bo[1] << 8;
			*hi = (uint64_t)f2u(w[3]) | (uint64_t)f2u(w[10]) << 32;
		}
	}
	if (s->inv)
		*lo |= 1ull << 40;
}

struct PalTri {
	/* the corners' vertex indices (the coordinate indices) */
	uint32_t ix[3];
	/*
	 * their source vertices (a duplicate's is the vertex it copies: the
	 * position and normal index)
	 */
	uint32_t src[3];
	uint32_t sl[3]; /* their slots */
	uint32_t seg, op, t;
	uint8_t strip;
};

struct PalBuf {
	uint8_t *b;
	size_t n, cap;
	int fail;
};
static void pb_put(struct PalBuf *o, const void *d, size_t k)
{
	if (o->fail)
		return;
	if (o->n + k > o->cap) {
		size_t c = o->cap ? 2 * o->cap : 256;

		while (c < o->n + k)
			c *= 2;
		uint8_t *nb = (uint8_t *)realloc(o->b, c);

		if (!nb) {
			o->fail = 1;
			return;
		}
		o->b = nb;
		o->cap = c;
	}
	memcpy(o->b + o->n, d, k);
	o->n += k;
}
static void pb_u8(struct PalBuf *o, uint32_t v)
{
	uint8_t b = (uint8_t)v;

	pb_put(o, &b, 1);
}
static void pb_u16(struct PalBuf *o, uint32_t v)
{
	uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };

	pb_put(o, b, 2);
}
static void pb_u32(struct PalBuf *o, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
			 (uint8_t)(v >> 8), (uint8_t)v };
	pb_put(o, b, 4);
}

/*
 * One segment's list (tri[i0..i1)): the loads of the slots a unit needs that no
 * register holds, Belady's choice of the register (the slot next needed
 * furthest ahead), a primitive an op, cut only where a load comes (a strip only
 * before an even triangle, its two shared vertices sent again). The decisions
 * are gxc_g1_count2's: that counter's loads, primitives and references are this
 * build's (a test holds them equal).
 */
struct PalUnit {
	uint32_t t0;
	uint8_t nt;
};
struct PalScratch {
	uint32_t *cnt, *off, *cur, *occ;
	struct PalUnit *unit;
};

static void pal_emit_seg(struct PalBuf *ob, struct GxcPalSeg *st,
			 const struct PalTri *tri, uint32_t i0, uint32_t i1,
			 uint32_t ns, int shape, uint32_t vat,
			 struct PalScratch *sc)
{
	/*
	 * (GXC_PAL_SHAPE_*: lit, unlit with coordinate 0, the position alone)
	 */
	const int lit = shape == 0, tex = shape != 2;
	uint32_t nu = 0;

	for (uint32_t i = i0; i < i1;) {
		sc->unit[nu].t0 = i;
		sc->unit[nu].nt =
			(uint8_t)(tri[i].strip && !(tri[i].t & 1) &&
						  i + 1 < i1 &&
						  tri[i + 1].op == tri[i].op ?
					  2 :
					  1);
		i += sc->unit[nu++].nt;
	}
	memset(sc->cnt, 0, (size_t)(ns + 2) * 4);
	for (uint32_t u = 0; u < nu; ++u) {
		uint32_t req[6], nr = 0;

		for (uint32_t k = 0; k < sc->unit[u].nt; ++k)
			for (int c = 0; c < 3; ++c) {
				uint32_t sl = tri[sc->unit[u].t0 + k].sl[c];
				int in = 0;

				for (uint32_t j = 0; j < nr; ++j)
					in |= req[j] == sl;
				if (!in) {
					req[nr++] = sl;
					++sc->cnt[sl];
				}
			}
	}
	{
		uint32_t acc = 0;

		for (uint32_t s = 0; s < ns; ++s) {
			sc->off[s] = acc;
			acc += sc->cnt[s];
			sc->cur[s] = 0;
		}
		memset(sc->cnt, 0, (size_t)(ns + 2) * 4);
		for (uint32_t u = 0; u < nu; ++u) {
			uint32_t req[6], nr = 0;

			for (uint32_t k = 0; k < sc->unit[u].nt; ++k)
				for (int c = 0; c < 3; ++c) {
					uint32_t sl =
						tri[sc->unit[u].t0 + k].sl[c];
					int in = 0;

					for (uint32_t j = 0; j < nr; ++j)
						in |= req[j] == sl;
					if (!in)
						req[nr++] = sl,
						sc->occ[sc->off[sl] +
							sc->cnt[sl]++] = u;
				}
		}
	}
	uint32_t reg[GXC_G1B_REGS];

	for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
		reg[r] = ~0u;
	uint32_t op_cur = ~0u, nv_in_prim = 0, nprim = 0, nref = 0, loads = 0,
		 nops = 0;
	size_t cnt_at = 0;
	int open = 0;
#define PAL_CLOSE()                                                 \
	do {                                                        \
		if (open && !ob->fail)                              \
			ob->b[cnt_at] = (uint8_t)(nv_in_prim >> 8), \
			ob->b[cnt_at + 1] = (uint8_t)nv_in_prim;    \
		open = 0;                                           \
	} while (0)
	for (uint32_t u = 0; u < nu; ++u) {
		const struct PalTri *T0 = &tri[sc->unit[u].t0];
		const int new_op = T0->op != op_cur;
		uint32_t req[6], nr = 0;

		for (uint32_t k = 0; k < sc->unit[u].nt; ++k)
			for (int c = 0; c < 3; ++c) {
				uint32_t sl = tri[sc->unit[u].t0 + k].sl[c];
				int in = 0;

				for (uint32_t j = 0; j < nr; ++j)
					in |= req[j] == sl;
				if (!in)
					req[nr++] = sl;
			}
		uint32_t miss[6], nm = 0;

		for (uint32_t j = 0; j < nr; ++j) {
			int in = 0;

			for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
				in |= reg[r] == req[j];
			if (!in)
				miss[nm++] = req[j];
		}
		if (new_op || nm)
			PAL_CLOSE();
		for (uint32_t j = 0; j < nm; ++j) {
			uint32_t pick = ~0u, far = 0;

			for (uint32_t r = 0; r < GXC_G1B_REGS && pick == ~0u;
			     ++r)
				if (reg[r] == ~0u)
					pick = r;
			if (pick == ~0u)
				for (uint32_t r = 0; r < GXC_G1B_REGS; ++r) {
					uint32_t sl = reg[r];
					int needed = 0;

					for (uint32_t q = 0; q < nr; ++q)
						needed |= req[q] == sl;
					if (needed)
						continue;
					uint32_t next =
						sc->cur[sl] < sc->cnt[sl] ?
							sc->occ[sc->off[sl] +
								sc->cur[sl]] :
							~0u - 1u;
					if (pick == ~0u || next > far) {
						pick = r;
						far = next;
					}
				}
			reg[pick] = miss[j];
			/*
			 * LOAD_INDX_A (0x20): 12 words from array 12 at the
			 * slot's index to position matrix `pick` (XF 12 k);
			 * lit: LOAD_INDX_B (0x28): 9 words from array 13 to its
			 * normal matrix (XF 0x400 + 9 k): index << 16 | (words
			 * - 1) << 12 | address
			 */
			pb_u8(ob, 0x20);
			pb_u32(ob, miss[j] << 16 | 11u << 12 | 12u * pick);
			if (lit)
				pb_u8(ob, 0x28),
					pb_u32(ob,
					       miss[j] << 16 | 8u << 12 |
						       (0x400u + 9u * pick));
			++loads;
		}
		for (uint32_t j = 0; j < nr; ++j)
			++sc->cur[req[j]];
		if (new_op) {
			op_cur = T0->op;
			++nops;
		}
		if (!open) {
			pb_u8(ob, (T0->strip ? 0x98u : 0x90u) | vat),
				cnt_at = ob->n, pb_u16(ob, 0);
			open = 1;
			nv_in_prim = 0;
			++nprim;
		}
		for (uint32_t k = 0; k < sc->unit[u].nt; ++k) {
			const struct PalTri *T = &tri[sc->unit[u].t0 + k];

			for (int c = (T->strip && nv_in_prim) ? 2 : 0; c < 3;
			     ++c) {
				uint32_t rg = 0;

				for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
					if (reg[r] == T->sl[c])
						rg = r;
				pb_u8(ob, 3u * rg);
				pb_u16(ob, T->src[c]);
				if (lit)
					pb_u16(ob, T->src[c]);
				if (tex)
					pb_u16(ob, T->ix[c]);
				++nv_in_prim;
				++nref;
			}
		}
	}
	PAL_CLOSE();
#undef PAL_CLOSE
	st->loads = loads;
	st->nprim = nprim;
	st->nref = nref;
	st->nops = nops;
}

/*
 * the stream's triangles in order, corners resolved to source vertices; slots
 * from p->vslot when given (else 0)
 */
static struct PalTri *pal_tris(const struct GxcMesh *m, const struct GxcProg *g,
			       const uint16_t *vslot, uint32_t *nout)
{
	const uint32_t nv = m->nr + m->nw;
	uint32_t all = 0;

	for (uint32_t si = 0; si < g->nsteps; ++si)
		if (g->steps[si].kind == GXC_STEP_DRAW)
			all += g->steps[si].prim == 5 ?
				       (g->steps[si].count >= 3 ?
						g->steps[si].count - 2 :
						0) :
				       g->steps[si].count / 3;
	struct PalTri *tri =
		(struct PalTri *)malloc((size_t)(all + 1) * sizeof(*tri));
	if (!tri)
		return NULL;
	uint32_t nt = 0, op = 0;

	for (uint32_t si = 0; si < g->nsteps; ++si) {
		const struct GxcStep *st = &g->steps[si];

		if (st->kind != GXC_STEP_DRAW)
			continue;
		const uint32_t ntri =
			st->prim == 5 ? (st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
		if (!ntri)
			continue;
		for (uint32_t t = 0; t < ntri; ++t) {
			struct PalTri *T = &tri[nt++];

			T->seg = st->seg, T->op = op, T->t = t,
			T->strip = st->prim == 5;
			for (int c = 0; c < 3; ++c) {
				const uint32_t k = st->prim == 5 ?
							   t + (uint32_t)c :
							   3 * t + (uint32_t)c;
				const uint32_t ix = g->idx[st->first + k];
				uint32_t v = ix < nv ? ix : m->dupof[ix - nv];

				if (v >= nv)
					v = 0;
				T->ix[c] = ix, T->src[c] = v,
				T->sl[c] = vslot ? vslot[v] : 0;
			}
		}
		++op;
	}
	*nout = nt;
	return tri;
}

static uint32_t pal_pad32(uint32_t b)
{
	return (b + 31u) & ~31u;
}

/* every segment's list in one shape (GXC_PAL_SHAPE_*), kept on the palette */
static int pal_make_lists(struct GxcPal *p, const struct GxcMesh *m,
			  const struct GxcProg *g, int shape)
{
	const int lit = shape == GXC_PAL_SHAPE_LIT;
	uint32_t nt = 0;
	struct PalTri *tri = pal_tris(m, g, p->vslot, &nt);

	if (!tri)
		return 0;
	struct PalScratch sc;

	memset(&sc, 0, sizeof(sc));
	sc.cnt = (uint32_t *)calloc(p->nslots + 2, 4),
	sc.off = (uint32_t *)calloc(p->nslots + 2, 4),
	sc.cur = (uint32_t *)calloc(p->nslots + 2, 4);
	sc.occ = (uint32_t *)malloc((size_t)(3 * nt + 8) * 4),
	sc.unit = (struct PalUnit *)malloc((size_t)(nt + 1) *
					   sizeof(struct PalUnit));
	struct PalBuf ob;

	memset(&ob, 0, sizeof(ob));
	int ok = sc.cnt && sc.off && sc.cur && sc.occ && sc.unit;

	for (uint32_t i0 = 0; ok && i0 < nt;) {
		uint32_t i1 = i0;

		while (i1 < nt && tri[i1].seg == tri[i0].seg)
			++i1;
		const uint32_t sid = tri[i0].seg;

		if (sid >= p->nsegs) {
			i0 = i1;
			continue;
		}
		struct GxcPalSeg *sg = &p->seg[sid];

		ob.n = 0;
		struct GxcPalSeg st0 = *sg;

		pal_emit_seg(&ob, sg, tri, i0, i1, p->nslots, shape, p->vat,
			     &sc);
		if (!lit)
			/* (the counts are the lit list's) */
			sg->loads = st0.loads, sg->nprim = st0.nprim,
			sg->nref = st0.nref, sg->nops = st0.nops;
		sg->ntri = i1 - i0;
		while (ob.n & 31u)
			pb_u8(&ob, 0);
		if (ob.fail)
			ok = 0;
		else {
			sg->list[shape] = (uint8_t *)gxc_alloc32(ob.n + 32);
			if (!sg->list[shape])
				ok = 0;
			else
				memcpy(sg->list[shape], ob.b, ob.n),
					sg->bytes[shape] = (uint32_t)ob.n,
					p->bytes += (uint32_t)ob.n;
		}
		i0 = i1;
	}
	if (ok && lit)
		for (uint32_t s = 0; s < p->nsegs; ++s)
			p->ntri += p->seg[s].ntri, p->loads += p->seg[s].loads,
				p->nprim += p->seg[s].nprim,
				p->nref += p->seg[s].nref;
	free(ob.b), free(tri), free(sc.cnt), free(sc.off), free(sc.cur),
		free(sc.occ), free(sc.unit);
	return ok;
}

void gxc_pal_free(struct GxcPal *p)
{
	if (!p)
		return;
	for (uint32_t s = 0; s < p->nsegs && p->seg; ++s)
		gxc_free32(p->seg[s].list[0]), gxc_free32(p->seg[s].list[1]),
			gxc_free32(p->seg[s].list[2]);
	gxc_free32(p->pos);
	gxc_free32(p->nrm);
	free(p->slot);
	free(p->vslot);
	free(p->seg);
	free(p);
}

int gxc_pal_add_unlit(struct GxcPal *p, const struct GxcMesh *m,
		      const struct GxcProg *g)
{
	return gxc_pal_add_shape(p, m, g, GXC_PAL_SHAPE_UNLIT);
}

int gxc_pal_add_shape(struct GxcPal *p, const struct GxcMesh *m,
		      const struct GxcProg *g, int shape)
{
	if (shape < 0 || shape >= GXC_PAL_SHAPES)
		return 0;
	for (uint32_t s = 0; s < p->nsegs; ++s)
		if (p->seg[s].list[shape])
			return 1; /* (made) */
	return pal_make_lists(p, m, g, shape);
}

int gxc_pal_build(const struct GxcMesh *m, const struct GxcProg *g,
		  const struct GxcPalRest *rest, int mirror, float gap_limit,
		  uint32_t vat, int want_unlit, struct GxcPal **out)
{
	*out = NULL;
	const uint32_t nv = m->nr + m->nw;

	if (!nv || !g || !g->nsteps || !g->idx)
		return GXC_PAL_NOPROG;
	mirror = mirror != 0;
	struct GxcPal *p = (struct GxcPal *)calloc(1, sizeof(*p));

	if (!p)
		return GXC_PAL_MEMORY;
	p->rest = rest, p->nv = nv, p->mirror = mirror, p->vat = vat & 7u,
	p->nsegs = g->nsegs;
	p->pos = (float *)gxc_alloc32(pal_pad32(12u * nv)),
	p->nrm = (float *)gxc_alloc32(pal_pad32(12u * nv));
	p->vslot = (uint16_t *)malloc((size_t)nv * 2 + 2);
	p->slot = (struct GxcPalSlot *)calloc((size_t)nv + 1,
					      sizeof(struct GxcPalSlot));
	p->seg = (struct GxcPalSeg *)calloc((size_t)g->nsegs + 1,
					    sizeof(struct GxcPalSeg));
	if (!p->pos || !p->nrm || !p->vslot || !p->slot || !p->seg)
		return gxc_pal_free(p), GXC_PAL_MEMORY;
	memset(p->vslot, 0xff, (size_t)nv * 2);
	memset(p->pos, 0, pal_pad32(12u * nv));
	memset(p->nrm, 0, pal_pad32(12u * nv));
	/*
	 * the bind columns: a rigid vertex's own, a weighted vertex's p0 and n0
	 * from the rest pose
	 */
	for (uint32_t v = 0; v < m->nr; ++v) {
		memcpy(p->pos + 3 * v, m->rig + 6 * v, 12);
		memcpy(p->nrm + 3 * v, m->rig + 6 * v + 3, 12);
	}
	for (uint32_t i = 0; i < m->nw; ++i) {
		const uint32_t v = m->nr + i;
		const float *w = m->wgt + 14 * i;
		const uint8_t *bo = m->bones + 4 * v;
		struct GxcPalSlot sl;
		uint64_t lo, hi;
		int side;

		pal_recipe(m, v, 0, &sl, &lo, &hi, &side);
		if (side >= 0) {
			memcpy(p->pos + 3 * v, w + 7 * side, 12);
			memcpy(p->nrm + 3 * v, w + 7 * side + 4, 12);
			continue;
		}
		double acc[3] = { 0, 0, 0 }, nac[3] = { 0, 0, 0 }, wsum = 0,
		       pe[2][3] = { { 0, 0, 0 }, { 0, 0, 0 } };
		int live = 0;

		for (int sd = 0; sd < 2; ++sd) {
			const double wt = w[3 + 7 * sd];

			if (wt == 0.0)
				continue;
			if (!rest || bo[sd] >= rest->n || !rest->ok[bo[sd]])
				return gxc_pal_free(p), GXC_PAL_NOREST;
			const float *R = rest->m + 16 * bo[sd];
			const float *s = w + 7 * sd;

			wsum += wt;
			for (int c = 0; c < 3; ++c) {
				const double q = (double)s[0] * R[c] +
						 (double)s[1] * R[4 + c] +
						 (double)s[2] * R[8 + c];
				acc[c] += q + wt * R[12 + c],
					pe[sd][c] = q / wt + R[12 + c];
				nac[c] += (double)s[4] * R[c] +
					  (double)s[5] * R[4 + c] +
					  (double)s[6] * R[8 + c];
			}
			++live;
		}
		if (live == 2) {
			const double d = sqrt(
				(pe[0][0] - pe[1][0]) * (pe[0][0] - pe[1][0]) +
				(pe[0][1] - pe[1][1]) * (pe[0][1] - pe[1][1]) +
				(pe[0][2] - pe[1][2]) * (pe[0][2] - pe[1][2]));
			if ((float)d > p->gmax)
				p->gmax = (float)d;
			if (d > (double)gap_limit)
				return gxc_pal_free(p), GXC_PAL_GAP;
		}
		for (int c = 0; c < 3; ++c)
			p->pos[3 * v + c] =
				wsum != 0.0 ? (float)(acc[c] / wsum) : 0.0f,
				       p->nrm[3 * v + c] =
					       wsum != 0.0 ?
						       (float)(nac[c] / wsum) :
						       0.0f;
	}
	/*
	 * the slots, numbered in the order the stream's triangles first meet
	 * them
	 */
	{
		struct G1Map keys;

		memset(&keys, 0, sizeof(keys));
		if (!g1_map_init(&keys, nv))
			return g1_map_free(&keys), gxc_pal_free(p),
			       GXC_PAL_MEMORY;
		for (uint32_t si = 0; si < g->nsteps; ++si) {
			const struct GxcStep *st = &g->steps[si];

			if (st->kind != GXC_STEP_DRAW)
				continue;
			const uint32_t ntri =
				st->prim == 5 ?
					(st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
			for (uint32_t t = 0; t < ntri; ++t)
				for (int c = 0; c < 3; ++c) {
					const uint32_t k =
						st->prim == 5 ?
							t + (uint32_t)c :
							3 * t + (uint32_t)c;
					const uint32_t ix =
						g->idx[st->first + k];
					uint32_t v = ix < nv ?
							     ix :
							     m->dupof[ix - nv];
					if (v >= nv)
						v = 0;
					if (p->vslot[v] != 0xffffu)
						continue;
					struct GxcPalSlot sl;
					uint64_t lo, hi;
					int side, fresh;

					pal_recipe(m, v, mirror, &sl, &lo, &hi,
						   &side);
					const uint32_t id = g1_map_get(
						&keys, lo, hi, 0, &fresh);
					if (id >= GXC_PAL_MAXSLOTS)
						return g1_map_free(&keys),
						       gxc_pal_free(p),
						       GXC_PAL_MEMORY;
					if (fresh)
						p->slot[id] = sl,
						p->nslots = id + 1;
					p->vslot[v] = (uint16_t)id;
				}
		}
		g1_map_free(&keys);
	}
	p->bytes = (uint32_t)(sizeof(*p)) + 2u * pal_pad32(12u * nv) +
		   p->nslots * (uint32_t)sizeof(struct GxcPalSlot) + nv * 2u;
	if (!pal_make_lists(p, m, g, GXC_PAL_SHAPE_LIT) ||
	    (want_unlit && !pal_make_lists(p, m, g, GXC_PAL_SHAPE_UNLIT)))
		return gxc_pal_free(p), GXC_PAL_MEMORY;
	*out = p;
	return GXC_PAL_OK;
}

/*
 * the composition
 *
 * A term is one bone's matrix as the draw's P and N make it for the slots that
 * use it: Q = P G (and N G3) with G the bone's matrix times the rest inverse
 * (an envelope's) or the bone's own (a rigid slot's), the mirror axis's sign
 * flipping one row of the bone's matrix: done in double (the translations
 * cancel the actor's place in the world) and rounded once. An envelope entry is
 * wa Qa + wb Qb in single precision: ps_muls0 then ps_madds0 on the Wii, fmaf
 * here.
 */
#if defined(GXC_HAVE_PS)
#define GXC_HAVE_PALPS 1
static inline void gxc_pal_blend_asm(float *o, const float *qa, const float *qb,
				     float wa, float wb)
{
	__asm__ __volatile__(
		"psq_l 0,0(%[a]),0,0\n\t"
		"psq_l 1,0(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,0(%[o]),0,0\n\t"
		"psq_l 0,8(%[a]),0,0\n\t"
		"psq_l 1,8(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,8(%[o]),0,0\n\t"
		"psq_l 0,16(%[a]),0,0\n\t"
		"psq_l 1,16(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,16(%[o]),0,0\n\t"
		"psq_l 0,24(%[a]),0,0\n\t"
		"psq_l 1,24(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,24(%[o]),0,0\n\t"
		"psq_l 0,32(%[a]),0,0\n\t"
		"psq_l 1,32(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,32(%[o]),0,0\n\t"
		"psq_l 0,40(%[a]),0,0\n\t"
		"psq_l 1,40(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,40(%[o]),0,0\n\t"
		"psq_l 0,48(%[a]),0,0\n\t"
		"psq_l 1,48(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,48(%[o]),0,0\n\t"
		"psq_l 0,56(%[a]),0,0\n\t"
		"psq_l 1,56(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,56(%[o]),0,0\n\t"
		"psq_l 0,64(%[a]),0,0\n\t"
		"psq_l 1,64(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,64(%[o]),0,0\n\t"
		"psq_l 0,72(%[a]),0,0\n\t"
		"psq_l 1,72(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,72(%[o]),0,0\n\t"
		"psq_l 0,80(%[a]),0,0\n\t"
		"psq_l 1,80(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,80(%[o]),0,0\n\t"
		"psq_l 0,88(%[a]),0,0\n\t"
		"psq_l 1,88(%[b]),0,0\n\t"
		"ps_muls0 2,0,%[wa]\n\t"
		"ps_madds0 2,1,%[wb],2\n\t"
		"psq_st 2,88(%[o]),0,0\n\t"
		:
		: [o] "b"(o), [a] "b"(qa), [b] "b"(qb), [wa] "f"(wa), [wb] "f"(wb)
		: "fr0", "fr1", "fr2", "memory");
}
#endif

static void gxc_pal_blend_model(float *o, const float *qa, const float *qb,
				float wa, float wb)
{
	for (int i = 0; i < 24; ++i)
		o[i] = fmaf(wb, qb[i], wa * qa[i]);
}

void gxc_pal_blend(float *o, const float *qa, const float *qb, float wa,
		   float wb, int asm_on)
{
#if defined(GXC_HAVE_PALPS)
	if (asm_on)
		return gxc_pal_blend_asm(o, qa, qb, wa, wb);
#else
	(void)asm_on;
#endif
	gxc_pal_blend_model(o, qa, qb, wa, wb);
}

int gxc_pal_selftest(char *why, unsigned int nwhy)
{
	if (why && nwhy)
		why[0] = 0;
#if defined(GXC_HAVE_PALPS)
	static float qa[24], qb[24], o1[24], o2[24];
	uint32_t r = 0x2545f491u;

	for (int k = 0; k < 512; ++k) {
		for (int i = 0; i < 24; ++i) {
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			qa[i] = (float)(int32_t)(r & 0xffffu) / 4096.0f - 8.0f;
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			qb[i] = (float)(int32_t)(r & 0xffffu) / 4096.0f - 8.0f;
		}
		r ^= r << 13;
		r ^= r >> 17;
		r ^= r << 5;
		const float wa = (float)(r & 0xffffu) / 65536.0f,
			    wb = 1.0f - wa;
		gxc_pal_blend_asm(o1, qa, qb, wa, wb);
		gxc_pal_blend_model(o2, qa, qb, wa, wb);
		for (int i = 0; i < 24; ++i)
			if (f2u(o1[i]) != f2u(o2[i])) {
				if (why && nwhy)
					snprintf(
						why, nwhy,
						"blend case %d, float %d: paired %g (%08x), model %g (%08x)",
						k, i, (double)o1[i], f2u(o1[i]),
						(double)o2[i], f2u(o2[i]));
				return 0;
			}
	}
#endif
	return 1;
}

struct PalTerm {
	uint32_t stamp, key;
	float q[24];
};
enum { PAL_TERMS = 1024 };
static struct PalTerm g_pal_terms[PAL_TERMS];
static float g_pal_spill[4][24];
static uint32_t g_pal_stamp, g_pal_spill_at;
static uint64_t g_pal_compose_n, g_pal_compose_kept, g_pal_terms_made,
	g_pal_entries;

void gxc_pal_compose_counts(uint64_t *composes, uint64_t *kept, uint64_t *terms,
			    uint64_t *entries)
{
	*composes = g_pal_compose_n, *kept = g_pal_compose_kept,
	*terms = g_pal_terms_made, *entries = g_pal_entries;
}

static const float *pal_term(const struct GxcPalRest *rest, const float *pm,
			     uint32_t nb, uint32_t pbone, uint32_t rbone,
			     uint32_t axis, int env, const float P[12],
			     const float N[9])
{
	const uint32_t key =
		(pbone | rbone << 8 | axis << 16 | (uint32_t)env << 18) + 1u;
	struct PalTerm *t = NULL;

	for (uint32_t k = 0, h = (key * 2654435761u) >> 22; k < 8; ++k) {
		struct PalTerm *c = &g_pal_terms[(h + k) & (PAL_TERMS - 1)];

		if (c->stamp == g_pal_stamp && c->key == key)
			return c->q;
		if (c->stamp != g_pal_stamp) {
			t = c;
			break;
		}
	}
	float *q;

	if (t) {
		t->stamp = g_pal_stamp;
		t->key = key;
		q = t->q;
	} else
		q = g_pal_spill[g_pal_spill_at++ & 3u];
	++g_pal_terms_made;
	static const float ID[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				      0, 0, 1, 0, 0, 0, 0, 1 };
	const float *M = pm + 16 * (pbone < nb ? pbone : 0);
	const float *sg = SIGN[axis & 3u];
	double G[16];

	if (!env) {
		for (int k = 0; k < 3; ++k)
			for (int c = 0; c < 4; ++c)
				G[4 * k + c] = (double)sg[k] * M[4 * k + c];
		for (int c = 0; c < 4; ++c)
			G[12 + c] = M[12 + c];
	} else {
		const float *Ri = rest && rbone < rest->n && rest->ok[rbone] ?
					  rest->inv + 16 * rbone :
					  ID;
		double T[16];

		for (int i = 0; i < 4; ++i) {
			for (int k = 0; k < 3; ++k)
				T[4 * i + k] = (double)Ri[4 * i + k] * sg[k];
			T[4 * i + 3] = Ri[4 * i + 3];
		}
		for (int i = 0; i < 4; ++i)
			for (int c = 0; c < 4; ++c)
				G[4 * i + c] = T[4 * i] * M[c] +
					       T[4 * i + 1] * M[4 + c] +
					       T[4 * i + 2] * M[8 + c] +
					       T[4 * i + 3] * M[12 + c];
	}
	for (int r = 0; r < 3; ++r) {
		for (int k = 0; k < 4; ++k) {
			double a = (double)P[4 * r] * G[4 * k] +
				   (double)P[4 * r + 1] * G[4 * k + 1] +
				   (double)P[4 * r + 2] * G[4 * k + 2];
			q[4 * r + k] =
				(float)(k == 3 ? a + (double)P[4 * r + 3] : a);
		}
		for (int k = 0; k < 3; ++k)
			q[12 + 3 * r + k] =
				(float)((double)N[3 * r] * G[4 * k] +
					(double)N[3 * r + 1] * G[4 * k + 1] +
					(double)N[3 * r + 2] * G[4 * k + 2]);
	}
	q[21] = q[22] = q[23] = 0.0f;
	return q;
}

/*
 * a slot's entry for one recipe: h 0 the first half's (the bones, no sign), 1
 * the second's (the mirror bones, the axes' signs)
 */
static void pal_entry(const struct GxcPal *p, const struct GxcPalSlot *sl,
		      int h, const float *pm, uint32_t nb, const float P[12],
		      const float N[9], float *dst, int asm_on)
{
	if (!sl->env) {
		const float *q =
			h ? pal_term(p->rest, pm, nb, sl->am, sl->am, sl->axa,
				     0, P, N) :
			    pal_term(p->rest, pm, nb, sl->a, sl->a, 0, 0, P, N);
		memcpy(dst, q, 96);
	} else {
		const float *qa =
			h ? pal_term(p->rest, pm, nb, sl->am, sl->a, sl->axa, 1,
				     P, N) :
			    pal_term(p->rest, pm, nb, sl->a, sl->a, 0, 1, P, N);
		const float *qb =
			h ? pal_term(p->rest, pm, nb, sl->bm, sl->b, sl->axb, 1,
				     P, N) :
			    pal_term(p->rest, pm, nb, sl->b, sl->b, 0, 1, P, N);
		gxc_pal_blend(dst, qa, qb, sl->wa, sl->wb, asm_on);
		/*
		 * (each term holds P's translation once, so the blend holds it
		 * wa + wb times: weights that do not add to 1 leave the
		 * difference, taken off in double and rounded once. The count's
		 * wsum_off is 0 in the crowd: this is a branch not taken.)
		 */
		const double c = (double)sl->wa + (double)sl->wb - 1.0;

		if (c != 0.0)
			for (int r = 0; r < 3; ++r)
				dst[4 * r + 3] =
					(float)((double)dst[4 * r + 3] -
						c * (double)P[4 * r + 3]);
	}
}

void gxc_pal_compose(const struct GxcPal *p, const float *pm, uint32_t nb,
		     const float P[12], const float N[9], int half, float *out)
{
	gxc_pal_compose_ctx(p, pm, nb, P, N, half, out, 0);
}

/*
 * the terms (a bone's Q = P G and N G3) kept across calls while the bones (gen:
 * the caller's number for the palette's contents, 0 none), their count, the
 * rest table and the draw's P and N stay: an actor's meshes share them
 */
static struct {
	uint32_t gen, nb;
	const struct GxcPalRest *rest;
	float P[12], N[9];
} g_pal_ctx;

void gxc_pal_compose_ctx(const struct GxcPal *p, const float *pm, uint32_t nb,
			 const float P[12], const float N[9], int half,
			 float *out, uint32_t gen)
{
	const int same = gen && gen == g_pal_ctx.gen && nb == g_pal_ctx.nb &&
			 p->rest == g_pal_ctx.rest &&
			 !memcmp(P, g_pal_ctx.P, sizeof(g_pal_ctx.P)) &&
			 !memcmp(N, g_pal_ctx.N, sizeof(g_pal_ctx.N));
	if (!same) {
		if (++g_pal_stamp == 0)
			memset(g_pal_terms, 0, sizeof(g_pal_terms)),
				g_pal_stamp = 1;
		g_pal_ctx.gen = gen, g_pal_ctx.nb = nb,
		g_pal_ctx.rest = p->rest;
		memcpy(g_pal_ctx.P, P, sizeof(g_pal_ctx.P));
		memcpy(g_pal_ctx.N, N, sizeof(g_pal_ctx.N));
	}
	++g_pal_compose_n;
	g_pal_compose_kept += same;
	half = half && p->mirror;
#if defined(GXC_HAVE_PALPS)
	const int asm_on = 1, zero = !((uintptr_t)out & 31u);
#else
	const int asm_on = 0, zero = 0;
#endif
	g_pal_entries += p->nslots;
	for (uint32_t s = 0; s < p->nslots; ++s) {
		float *o = out + 24 * (size_t)s;
		const struct GxcPalSlot *sl = &p->slot[s];

		if (zero)
			gxc_zero_line(o), gxc_zero_line(o + 8),
				gxc_zero_line(o + 16);
		if (half && sl->inv) {
			/*
			 * (a mirror-invariant slot: its position matrix is the
			 * first half's, bit for bit; its normal matrix its own)
			 */
			float e0[24];

			pal_entry(p, sl, 0, pm, nb, P, N, e0, asm_on);
			pal_entry(p, sl, 1, pm, nb, P, N, o, asm_on);
			memcpy(o, e0, 48);
		} else
			pal_entry(p, sl, half, pm, nb, P, N, o, asm_on);
	}
}

/*
 * the dry check's GX model
 */
static uint32_t be16at(const uint8_t *b)
{
	return (uint32_t)b[0] << 8 | b[1];
}
static uint32_t be32at(const uint8_t *b)
{
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 |
	       (uint32_t)b[2] << 8 | b[3];
}

int gxc_pal_eval(const struct GxcPal *p, uint32_t seg, int lit,
		 const float *block, GxcPalVertexFn fn, void *user,
		 struct GxcPalTri *tris, uint32_t tri_cap, uint32_t *ntri,
		 uint32_t *nloads)
{
	return gxc_pal_eval_shape(p, seg,
				  lit ? GXC_PAL_SHAPE_LIT : GXC_PAL_SHAPE_UNLIT,
				  block, fn, user, tris, tri_cap, ntri, nloads);
}

int gxc_pal_eval_shape(const struct GxcPal *p, uint32_t seg, int shape,
		       const float *block, GxcPalVertexFn fn, void *user,
		       struct GxcPalTri *tris, uint32_t tri_cap, uint32_t *ntri,
		       uint32_t *nloads)
{
	uint32_t nt = 0, nl = 0;

	if (ntri)
		*ntri = 0;
	if (nloads)
		*nloads = 0;
	if (shape < 0 || shape >= GXC_PAL_SHAPES || seg >= p->nsegs ||
	    !p->seg[seg].list[shape])
		return 1;
	const int lit = shape == GXC_PAL_SHAPE_LIT,
		  tex = shape != GXC_PAL_SHAPE_POS;
	const uint8_t *b = p->seg[seg].list[shape];
	const uint32_t n = p->seg[seg].bytes[shape];
	float rpos[GXC_G1B_REGS][12], rnrm[GXC_G1B_REGS][9];
	uint32_t rsp[GXC_G1B_REGS], rsn[GXC_G1B_REGS];

	for (uint32_t r = 0; r < GXC_G1B_REGS; ++r)
		rsp[r] = rsn[r] = ~0u;
	const uint32_t vsz = lit ? 7u : tex ? 5u : 3u;

	for (uint32_t at = 0; at < n;) {
		const uint32_t op = b[at];

		if (op == 0) {
			++at;
			continue;
		}
		if (op == 0x20 || op == 0x28) {
			if (at + 5 > n)
				return 0;
			const uint32_t w = be32at(b + at + 1), idx = w >> 16,
				       len = ((w >> 12) & 15u) + 1u,
				       addr = w & 0xfffu;
			if (idx >= p->nslots)
				return 0;
			if (op == 0x20) {
				if (len != 12 || addr % 12u ||
				    addr / 12u >= GXC_G1B_REGS)
					return 0;
				memcpy(rpos[addr / 12u],
				       block + 24 * (size_t)idx, 48);
				rsp[addr / 12u] = idx;
			} else {
				if (len != 9 || addr < 0x400u ||
				    (addr - 0x400u) % 9u ||
				    (addr - 0x400u) / 9u >= GXC_G1B_REGS)
					return 0;
				memcpy(rnrm[(addr - 0x400u) / 9u],
				       block + 24 * (size_t)idx + 12, 36);
				rsn[(addr - 0x400u) / 9u] = idx;
			}
			nl += op == 0x20;
			at += 5;
			continue;
		}
		if ((op & 0xf8u) != 0x90u && (op & 0xf8u) != 0x98u)
			return 0;
		if (at + 3 > n)
			return 0;
		const int strip = (op & 0xf8u) == 0x98u;
		const uint32_t cnt = be16at(b + at + 1);

		at += 3;
		if (at + cnt * vsz > n)
			return 0;
		uint16_t v[3];

		for (uint32_t k = 0; k < cnt; ++k, at += vsz) {
			/*
			 * (the position-only shape has no coordinate index: its
			 * triangles are told by their source vertices)
			 */
			const uint32_t pn = b[at], pi = be16at(b + at + 1),
				       ti = tex ? be16at(b + at +
							 (lit ? 5 : 3)) :
						  pi;
			if (pn % 3u || pn / 3u >= GXC_G1B_REGS || pi >= p->nv)
				return 0;
			const uint32_t rg = pn / 3u;

			if (rsp[rg] == ~0u)
				return 0;
			float X[3], Nn[3];
			const float *M = rpos[rg];
			const float x = p->pos[3 * pi], y = p->pos[3 * pi + 1],
				    z = p->pos[3 * pi + 2];
			for (int r = 0; r < 3; ++r)
				X[r] = ((M[4 * r] * x + M[4 * r + 1] * y) +
					M[4 * r + 2] * z) +
				       M[4 * r + 3];
			if (lit) {
				const uint32_t ni = be16at(b + at + 3);

				if (rsn[rg] != rsp[rg] || ni >= p->nv)
					return 0;
				const float *Mn = rnrm[rg];
				const float nx = p->nrm[3 * ni],
					    ny = p->nrm[3 * ni + 1],
					    nz = p->nrm[3 * ni + 2];
				for (int r = 0; r < 3; ++r)
					Nn[r] = (Mn[3 * r] * nx +
						 Mn[3 * r + 1] * ny) +
						Mn[3 * r + 2] * nz;
			}
			if (fn)
				fn(user, ti, pi, rsp[rg], X, lit ? Nn : NULL);
			/*
			 * the triangle this vertex completes, as GX decomposes
			 * it
			 */
			if (strip) {
				if (k >= 2) {
					struct GxcPalTri t;

					if (!(k & 1u)) {
						t.v[0] = v[0];
						t.v[1] = v[1];
					} else {
						t.v[0] = v[1];
						t.v[1] = v[0];
					}
					t.v[2] = (uint16_t)ti;
					if (tris && nt < tri_cap)
						tris[nt] = t;
					++nt;
					v[0] = v[1];
					v[1] = (uint16_t)ti;
					/*
					 * (v[0], v[1] are the strip's previous
					 * two, in order: the parity above is of
					 * k, as the primitive's own)
					 */
				} else
					v[k] = (uint16_t)ti;
			} else {
				v[k % 3u] = (uint16_t)ti;
				if (k % 3u == 2) {
					struct GxcPalTri t = { { v[0], v[1],
								 v[2] } };
					if (tris && nt < tri_cap)
						tris[nt] = t;
					++nt;
				}
			}
		}
	}
	if (ntri)
		*ntri = nt;
	if (nloads)
		*nloads = nl;
	return 1;
}

uint32_t gxc_prog_seg_tris(const struct GxcMesh *m, const struct GxcProg *g,
			   uint32_t seg, struct GxcPalTri *out, uint32_t cap)
{
	const uint32_t nv = m->nr + m->nw;
	(void)nv;
	uint32_t n = 0;

	for (uint32_t si = 0; si < g->nsteps; ++si) {
		const struct GxcStep *st = &g->steps[si];

		if (st->kind != GXC_STEP_DRAW || st->seg != seg)
			continue;
		const uint32_t ntri =
			st->prim == 5 ? (st->count >= 3 ? st->count - 2 : 0) :
					st->count / 3;
		for (uint32_t t = 0; t < ntri; ++t) {
			uint32_t c[3];

			for (int k = 0; k < 3; ++k)
				c[k] = g->idx[st->first +
					      (st->prim == 5 ?
						       t + (uint32_t)k :
						       3 * t + (uint32_t)k)];
			struct GxcPalTri tt;

			if (st->prim == 5 && (t & 1u))
				tt.v[0] = (uint16_t)c[1],
				tt.v[1] = (uint16_t)c[0];
			else
				tt.v[0] = (uint16_t)c[0],
				tt.v[1] = (uint16_t)c[1];
			tt.v[2] = (uint16_t)c[2];
			if (out && n < cap)
				out[n] = tt;
			++n;
		}
	}
	return n;
}

/*
 * a slot's recipe against the vertex's own bones and weights, written out apart
 * from pal_recipe: 1 right
 */
static int pal_recipe_ok(const struct GxcMesh *m, const struct GxcPal *p,
			 uint32_t v)
{
	const struct GxcPalSlot *s = &p->slot[p->vslot[v]];
	const int mir = p->mirror;
	const uint8_t *bo = m->bones + 4 * v;

	if (v < m->nr) {
		const uint32_t ax = mir ? m->axes[v] & 3u : 0u;
		const int inv = mir && bo[2] == bo[0] &&
				(ax == 0 || m->rig[6 * v + ax - 1] == 0.0f);
		return !s->env && s->a == bo[0] &&
		       s->am == (mir ? bo[2] : bo[0]) && s->axa == ax &&
		       s->inv == inv;
	}
	const float *w = m->wgt + 14 * (v - m->nr);
	const uint32_t axa = mir ? m->axes[v] & 3u : 0u,
		       axb = mir ? (m->axes[v] >> 2) & 3u : 0u;
	if (w[3] == 1.0f && w[10] == 0.0f) {
		const int inv = mir && bo[2] == bo[0] &&
				(axa == 0 || w[axa - 1] == 0.0f);
		return !s->env && s->a == bo[0] &&
		       s->am == (mir ? bo[2] : bo[0]) && s->axa == axa &&
		       s->inv == inv;
	}
	if (w[10] == 1.0f && w[3] == 0.0f) {
		const int inv = mir && bo[3] == bo[1] &&
				(axb == 0 || w[7 + axb - 1] == 0.0f);
		return !s->env && s->a == bo[1] &&
		       s->am == (mir ? bo[3] : bo[1]) && s->axa == axb &&
		       s->inv == inv;
	}
	const int inv = mir && bo[2] == bo[0] && bo[3] == bo[1] &&
			(axa == 0 || w[axa - 1] == 0.0f) &&
			(axb == 0 || w[7 + axb - 1] == 0.0f);
	return s->env && s->a == bo[0] && s->b == bo[1] &&
	       s->am == (mir ? bo[2] : bo[0]) &&
	       s->bm == (mir ? bo[3] : bo[1]) && s->axa == axa &&
	       s->axb == axb && f2u(s->wa) == f2u(w[3]) &&
	       f2u(s->wb) == f2u(w[10]) && s->inv == inv;
}

/*
 * whether a vertex is mirror-invariant by its own data (the dry check's seams
 * are the mesh's, not the slot table's)
 */
static int pal_vertex_inv(const struct GxcMesh *m, uint32_t v)
{
	struct GxcPalSlot s;
	uint64_t lo, hi;
	int side;

	pal_recipe(m, v, 1, &s, &lo, &hi, &side);
	return s.inv;
}

uint32_t gxc_pal_check_recipes(const struct GxcMesh *m, const struct GxcPal *p)
{
	uint32_t bad = 0;

	for (uint32_t v = 0; v < p->nv; ++v)
		if (p->vslot[v] != 0xffffu)
			bad += !pal_recipe_ok(m, p, v);
	return bad;
}

/*
 * the dry check
 */
struct PalDry {
	const struct GxcPal *pal;
	const float *sp, *sn, *P, *N;
	double p3, tp, scale, gmax, focal;
	struct GxcPalDry *acc;
	uint8_t *seen;
	/* this half's X2 of each source vertex (the seam check's) */
	float *xh;
	uint8_t *xset;
	int half, lit;
	uint32_t seg;
};

static void pal_dry_vertex(void *user, uint32_t tex, uint32_t src,
			   uint32_t slot, const float x[3], const float n[3])
{
	struct PalDry *d = (struct PalDry *)user;
	struct GxcPalDry *a = d->acc;
	++a->refs;
	if (!d->seen[tex]) {
		d->seen[tex] = 1;
		++a->verts;
	}
	if (slot != d->pal->vslot[src]) {
		++a->bad_lists;
		if (!a->first[0])
			snprintf(
				a->first, sizeof(a->first),
				"segment %u vertex %u: its matrix is slot %u, the vertex's is %u",
				d->seg, tex, slot, d->pal->vslot[src]);
		return;
	}
	const float *p = d->sp + 3 * (size_t)tex, *P = d->P;
	float X1[3];

	for (int r = 0; r < 3; ++r)
		X1[r] = ((P[4 * r] * p[0] + P[4 * r + 1] * p[1]) +
			 P[4 * r + 2] * p[2]) +
			P[4 * r + 3];
	const double pn = sqrt((double)p[0] * p[0] + (double)p[1] * p[1] +
			       (double)p[2] * p[2]);
	const double bound = (1.0 / 262144.0) * (d->p3 * pn + d->tp) +
			     0.5 * d->p3 * d->scale * d->gmax;
	const double dx = (double)X1[0] - x[0], dy = (double)X1[1] - x[1],
		     dz = (double)X1[2] - x[2];
	const double diff = sqrt(dx * dx + dy * dy + dz * dz);
	const double ratio = diff / bound;

	if (!(diff <= bound)) {
		++a->beyond_pos;
		if (!a->first[0])
			snprintf(
				a->first, sizeof(a->first),
				"segment %u vertex %u slot %u: today %g %g %g, palette %g %g %g",
				d->seg, tex, slot, (double)X1[0], (double)X1[1],
				(double)X1[2], (double)x[0], (double)x[1],
				(double)x[2]);
	}
	a->max_pos = diff > a->max_pos ? diff : a->max_pos,
	a->max_ratio = ratio > a->max_ratio ? ratio : a->max_ratio;
	if (d->focal > 0.0 && X1[2] > 1e-3f && X1[2] > a->znear) {
		const double px = sqrt(dx * dx + dy * dy) / X1[2] * d->focal;

		a->max_px = px > a->max_px ? px : a->max_px,
		a->beyond_px += px > 1.0 / 64.0;
		if (X1[2] >= 3.0f)
			a->max_px3 = px > a->max_px3 ? px : a->max_px3,
			a->beyond_px3 += px > 1.0 / 64.0;
	}
	if (d->xh && !d->xset[src]) {
		d->xset[src] = 1;
		memcpy(d->xh + 3 * (size_t)src, x, 12);
	}
	if (n) {
		const float *s = d->sn + 3 * (size_t)tex;
		const float *N = d->N;
		double n1[3];

		for (int r = 0; r < 3; ++r)
			n1[r] = (double)((N[3 * r] * s[0] +
					  N[3 * r + 1] * s[1]) +
					 N[3 * r + 2] * s[2]);
		const double l1 =
			sqrt(n1[0] * n1[0] + n1[1] * n1[1] + n1[2] * n1[2]);
		const double l2 =
			sqrt((double)n[0] * n[0] + (double)n[1] * n[1] +
			     (double)n[2] * n[2]);
		if (l1 > 1e-12 && l2 > 1e-12) {
			const double dt =
				(n1[0] * n[0] + n1[1] * n[1] + n1[2] * n[2]) /
				(l1 * l2);
			const double cx = n1[1] * n[2] - n1[2] * n[1],
				     cy = n1[2] * n[0] - n1[0] * n[2],
				     cz = n1[0] * n[1] - n1[1] * n[0];
			const double ang = atan2(
				sqrt(cx * cx + cy * cy + cz * cz) / (l1 * l2),
				dt);
			if (ang > 1.0 / 4096.0) {
				++a->beyond_nrm;
				if (!a->first[0])
					snprintf(
						a->first, sizeof(a->first),
						"segment %u vertex %u slot %u: normals %g rad apart",
						d->seg, tex, slot, ang);
			}
			a->max_ang = ang > a->max_ang ? ang : a->max_ang;
		}
	}
}

int gxc_pal_dry(const struct GxcMesh *m, const struct GxcProg *g,
		const struct GxcPal *p, const float *pm, uint32_t nb,
		const float P[12], const float N[9], float focal_px,
		struct GxcPalDry *acc)
{
	return gxc_pal_dry_blocks(m, g, p, pm, nb, P, N, NULL,
				  1u << GXC_PAL_SHAPE_LIT |
					  1u << GXC_PAL_SHAPE_UNLIT,
				  focal_px, acc);
}

/*
 * the position-only shape names a duplicated vertex by its source: the CPU
 * path's triangles mapped the same way (0 for a duplicate of none)
 */
static void pal_dry_source_ids(const struct GxcMesh *m, uint32_t nv,
			       struct GxcPalTri *td, uint32_t n)
{
	for (uint32_t t = 0; t < n; ++t)
		for (int c = 0; c < 3; ++c) {
			if (td[t].v[c] < nv)
				continue;
			const uint32_t dv = td[t].v[c] - nv;

			td[t].v[c] =
				(uint16_t)(dv < m->nd && m->dupof[dv] < nv ?
						   m->dupof[dv] :
						   0);
		}
}

/*
 * a segment's list against the CPU path's triangle stream (the position-only
 * shape's by source vertex)
 */
static void pal_dry_tris(const struct GxcMesh *m, const struct GxcProg *g,
			 uint32_t s, uint32_t nv, int shape, const char *name,
			 const struct GxcPalTri *tb, uint32_t nt,
			 struct GxcPalDry *acc)
{
	struct GxcPalTri *td =
		(struct GxcPalTri *)malloc(((size_t)nt + 1) * sizeof(*td));

	if (!td)
		return;
	const uint32_t nd = gxc_prog_seg_tris(m, g, s, td, nt);

	if (shape == GXC_PAL_SHAPE_POS)
		pal_dry_source_ids(m, nv, td, nd < nt ? nd : nt);
	if (nd != nt || memcmp(td, tb, (size_t)nt * sizeof(*td))) {
		++acc->tris_diff;
		if (!acc->first[0])
			snprintf(
				acc->first, sizeof(acc->first),
				"segment %u: %u triangles in the %s list, %u today's, or in another order",
				s, nt, name, nd);
	}
	free(td);
}

int gxc_pal_dry_blocks(const struct GxcMesh *m, const struct GxcProg *g,
		       const struct GxcPal *p, const float *pm, uint32_t nb,
		       const float P[12], const float N[9],
		       const float *const blocks[2], uint32_t shapes,
		       float focal_px, struct GxcPalDry *acc)
{
	const uint32_t total = m->total, nv = p->nv;
	static float *sk;
	static float *blk;
	static uint32_t sk_cap, blk_cap;
	static struct GxcPalTri *tb;
	static uint32_t tb_cap;
	const uint32_t blk_need = 24u * p->nslots + 24u;

	if (sk_cap < 6 * total + 8) {
		free(sk);
		sk = (float *)malloc(((sk_cap = 6 * total + 4096)) *
				     sizeof(float));
		if (!sk)
			return sk_cap = 0, 0;
	}
	if (blk_cap < blk_need) {
		gxc_free32(blk);
		blk = (float *)gxc_alloc32(((blk_cap = blk_need + 2048)) *
					   sizeof(float));
		if (!blk)
			return blk_cap = 0, 0;
	}
	uint32_t maxt = 0;

	for (uint32_t s = 0; s < p->nsegs; ++s)
		maxt = p->seg[s].ntri > maxt ? p->seg[s].ntri : maxt;
	if (tb_cap < 2 * maxt + 8) {
		free(tb);
		tb = (struct GxcPalTri *)malloc((tb_cap = 2 * maxt + 64) *
						sizeof(*tb));
		if (!tb)
			return tb_cap = 0, 0;
	}
	uint8_t *seen = (uint8_t *)malloc((size_t)total + 1);
	float *xh[2] = { (float *)malloc((size_t)nv * 12 + 12),
			 (float *)malloc((size_t)nv * 12 + 12) };
	uint8_t *xs[2] = { (uint8_t *)malloc((size_t)nv + 1),
			   (uint8_t *)malloc((size_t)nv + 1) };
	if (!seen || !xh[0] || !xh[1] || !xs[0] || !xs[1]) {
		free(seen);
		free(xh[0]);
		free(xh[1]);
		free(xs[0]);
		free(xs[1]);
		return 0;
	}
	double p3 = 0,
	       tp = sqrt((double)P[3] * P[3] + (double)P[7] * P[7] +
			 (double)P[11] * P[11]),
	       scale = 0;
	for (int r = 0; r < 3; ++r)
		for (int c = 0; c < 3; ++c)
			p3 += (double)P[4 * r + c] * P[4 * r + c];
	p3 = sqrt(p3);
	for (uint32_t b = 0; b < nb; ++b)
		for (int r = 0; r < 3; ++r) {
			const float *M = pm + 16 * b + 4 * r;
			const double l =
				sqrt((double)M[0] * M[0] + (double)M[1] * M[1] +
				     (double)M[2] * M[2]);
			scale = l > scale ? l : scale;
		}
	if (scale < 1.0)
		scale = 1.0;
	uint32_t bad_recipes = gxc_pal_check_recipes(m, p);

	acc->recipes_wrong += bad_recipes;
	if (bad_recipes && !acc->first[0])
		snprintf(
			acc->first, sizeof(acc->first),
			"%u vertices' slot recipes do not match their bones and weights",
			bad_recipes);
	const int halves = 1 + p->mirror;
	static const char *const SHAPE_NAME[GXC_PAL_SHAPES] = {
		"lit", "unlit", "position-only"
	};
	for (int h = 0; h < halves; ++h) {
		float box[6];

		gxc_skin(m, pm, nb, h, sk, sk + 3 * (size_t)total, box);
		/*
		 * (the blocks GX reads, when given: the draw's own; else
		 * composed here)
		 */
		const float *bh = blocks && blocks[h] ? blocks[h] : blk;

		if (bh == blk)
			gxc_pal_compose(p, pm, nb, P, N, h, blk);
		memset(xs[h], 0, (size_t)nv + 1);
		++acc->halves;
		for (int shape = 0; shape < GXC_PAL_SHAPES; ++shape) {
			if (!(shapes >> shape & 1u))
				continue;
			const int lit = shape == GXC_PAL_SHAPE_LIT;

			memset(seen, 0, (size_t)total + 1);
			for (uint32_t s = 0; s < p->nsegs; ++s) {
				if (!p->seg[s].list[shape])
					continue;
				struct PalDry d;

				memset(&d, 0, sizeof(d));
				d.pal = p, d.sp = sk,
				d.sn = sk + 3 * (size_t)total, d.P = P, d.N = N,
				d.p3 = p3, d.tp = tp, d.scale = scale,
				d.gmax = p->gmax;
				d.focal = focal_px, d.acc = acc, d.seen = seen,
				d.xh = lit || !(shapes & 1u) ? xh[h] : NULL,
				d.xset = xs[h], d.half = h, d.lit = lit,
				d.seg = s;
				uint32_t nt = 0;

				if (!gxc_pal_eval_shape(p, s, shape, bh,
							pal_dry_vertex, &d, tb,
							tb_cap, &nt, NULL) ||
				    nt > tb_cap) {
					++acc->bad_lists;
					if (!acc->first[0])
						snprintf(
							acc->first,
							sizeof(acc->first),
							"segment %u: the %s list is malformed",
							s, SHAPE_NAME[shape]);
					continue;
				}
				/* once: the halves share the triangle stream */
				if (h == 0 && g)
					pal_dry_tris(m, g, s, nv, shape,
						     SHAPE_NAME[shape], tb, nt,
						     acc);
			}
		}
	}
	if (p->mirror)
		for (uint32_t v = 0; v < nv; ++v)
			if (p->vslot[v] != 0xffffu && pal_vertex_inv(m, v) &&
			    xs[0][v] && xs[1][v] &&
			    memcmp(xh[0] + 3 * (size_t)v, xh[1] + 3 * (size_t)v,
				   12)) {
				++acc->seams_diff;
				if (!acc->first[0])
					snprintf(
						acc->first, sizeof(acc->first),
						"vertex %u (a mirror-invariant slot): the two halves' positions differ",
						v);
			}
	free(seen);
	free(xh[0]);
	free(xh[1]);
	free(xs[0]);
	free(xs[1]);
	return 1;
}
