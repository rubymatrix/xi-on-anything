/*
 * The ground shadow walked natively: tools/build_wii.py gxshadow-test, on the
 * host and (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * The equivalence test: the game's own f_101865b0 as this build's translation
 * has it (copied from the translation into the test's build folder by
 * build_wii.py with the translated callees it reaches: f_1031326c the CRT's
 * _ftol, f_10168f10 the parts' query, f_1000bd50 the world's wrapper,
 * f_1000cd00 the DrawPrimitiveUP wrapper and f_1000ca00 its question,
 * f_101789d0 the z bias's) against gs_ground, on the same synthetic guest
 * memory: a map manager, its parts on a grid of cells, chains of blocks of
 * (instance, mesh) entries (the skip flag, empty blocks, chained blocks, other
 * header bits), instances with random world matrices (mirrored ones with the CW
 * flag, the actor's own), meshes hidden or not, with index words whose masked
 * bits are set, triangles up and down, above and below the actor (both
 * summation orders), greys clamped and triangles rejected, a mesh past the
 * 1501-triangle cap, actors at and past the grid's edges, sizes 0, -0, negative
 * and NaN, the near projection's branch and the z bias's, no shadow object, no
 * parts, the texture from +0x40 or +0x44; each under the x87's 24-bit precision
 * (Direct3D's) and its 53-bit. The translation's device calls are caught at its
 * indirect calls (a COM vtable of fake targets) and f_101789f0 (the near
 * projection, which calls D3DX) is a recorded stub; the native's go through a
 * recording struct GsOps that does what the wrappers do (the world's copy).
 * Compared: every device call in order with its arguments (SetTransform's 16
 * words, DrawPrimitiveUP's primitive, count, stride and every byte of its
 * vertices), every byte of guest memory but the stack below the caller's frame
 * (the x86's dead locals), the registers the caller keeps (ebx esi edi ebp, esp
 * past the 8 bytes of arguments, the x87's top and control word). Also gs_merge
 * (an actor's meshes one draw): each vertex in world space against a double
 * computation, the grey and u v, a mirrored instance's triangles turned. The
 * last line: "gxshadow-test: <n> checks passed" or the failures' count.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"
#include "gxshadow_core.h"
#include "build.h"
#include "wii_gxshadow_test.h"

/*
 * A translation made with XI_RECOMP_FRCW=1 (build.h FFXI_FRCW) rounds no result
 * by a 24-bit control word, so its 24-bit rows run at 53 bits with the rounding
 * mode kept.
 */
static unsigned int TEST_CW(unsigned int w)
{
#if defined(FFXI_FRCW)
	if ((w & 0x300u) == 0u)
		w |= 0x200u;
#endif
	return w;
}

/* the runtime around the translated functions */
unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;
__typeof__(rt_lock_contended) rt_lock_contended;
void rt_safepoint(void)
{
}
char gxt_log[512]; /* (the last line logged: the glue's tests read it) */
void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(gxt_log, sizeof(gxt_log), fmt, ap);
	va_end(ap);
}
void rt_fatal(Guest *g, uint32_t a, const char *text)
{
	(void)g;
	fprintf(stderr, "%s %08x %s\n", __func__, a, text);
	exit(2);
}

enum {
	MEM = 16u << 20,
	IMG = 0x10000000u, /* the image's addresses ... */
	/* ... at this guest address: RD = IMG_AT - IMG */
	IMG_AT = 0x00100000u,
	HEAP = 0x00900000u,
	HEAP_END = 0x00E00000u,
	STACK_LO = 0x00F00000u,
	STACK_TOP = 0x00FF0000u,
	/* the device's methods: fake targets, caught by rt_call_indirect */
	VTBL_FAKE = 0xE0000000u,
	PROJ_SEED = 0x51,
};
#define A(va) ((uint32_t)(va) + rt_reloc_delta)
#define GS_BUF_BYTES_T ((GS_TRIS_CAP + 2) * GS_TRI_BYTES)

/* (the failures under 24-bit and 53-bit precision) */
static int g_fail, g_pass, g_prec_fail[2];
#define CHECK(c, ...)                                               \
	do {                                                        \
		if (c)                                              \
			g_pass++;                                   \
		else if (g_fail++ < 20)                             \
			printf("FAIL %s:%d: ", __FILE__, __LINE__), \
				printf(__VA_ARGS__), printf("\n");  \
	} while (0)

/* a record of device calls */
enum { OP_RS = 1, OP_TSS, OP_TEX, OP_VS, OP_GETXF, OP_SETXF, OP_NEAR, OP_DRAW };
struct Op {
	/*
	 * (off, n: bytes in the pool: a transform's words, a draw's vertices)
	 */
	uint32_t kind, a, b, c, d, off, n;
};
struct Rec {
	struct Op *op;
	uint32_t n, cap;
	uint8_t *pool;
	uint32_t used, pool_cap;
};
static struct Rec g_ref, g_nat;
static struct Rec *g_to;

static struct Op *rec_op(uint32_t kind, uint32_t a, uint32_t b, uint32_t c,
			 uint32_t d)
{
	static struct Op none;
	struct Rec *r = g_to;

	if (!r)
		return &none; /* (the glue's tests: not recorded here) */
	if (r->n == r->cap) {
		r->cap = r->cap ? 2 * r->cap : 256;
		r->op = (struct Op *)realloc(r->op, r->cap * sizeof(struct Op));
	}
	struct Op *o = &r->op[r->n++];

	memset(o, 0, sizeof(*o));
	o->kind = kind;
	o->a = a;
	o->b = b;
	o->c = c;
	o->d = d;
	return o;
}
static void rec_bytes(struct Op *o, uint32_t guest, uint32_t n)
{
	struct Rec *r = g_to;

	if (!r)
		return;
	if (r->used + n > r->pool_cap) {
		while (r->used + n > r->pool_cap)
			r->pool_cap = r->pool_cap ? 2 * r->pool_cap : 1u << 20;
		r->pool = (uint8_t *)realloc(r->pool, r->pool_cap);
	}
	memcpy(r->pool + r->used, GUEST_PTR(guest), n);
	o->off = r->used;
	o->n = n;
	r->used += n;
}

/* the projection the device has (GetTransform's answer) */
static uint32_t g_proj[16];

/* the translation's indirect calls: the device's COM methods */
static uint32_t arg(Guest *g, int i)
{
	return rd32(g->esp + 4 + 4 * (uint32_t)i);
}
/* (the glue's tests: the device the translation calls) */
void (*gxt_dev_hook)(uint32_t method, Guest *g);
void rt_call_indirect(Guest *g, uint32_t t)
{
	uint32_t m = t - VTBL_FAKE, nargs;

	if (gxt_dev_hook)
		gxt_dev_hook(m, g);
	switch (m) {
	case 0xc8:
		rec_op(OP_RS, arg(g, 1), arg(g, 2), 0, 0), nargs = 3;
		break;
	case 0xfc:
		rec_op(OP_TSS, arg(g, 1), arg(g, 2), arg(g, 3), 0), nargs = 4;
		break;
	case 0xf4:
		rec_op(OP_TEX, arg(g, 1), arg(g, 2), 0, 0), nargs = 3;
		break;
	case 0x130:
		rec_op(OP_VS, arg(g, 1), 0, 0, 0), nargs = 2;
		break;
	case 0x94:
		rec_bytes(rec_op(OP_SETXF, arg(g, 1), 0, 0, 0), arg(g, 2), 64),
			nargs = 3;
		break;
	case 0x98:
		rec_op(OP_GETXF, arg(g, 1), 0, 0, 0);
		for (uint32_t k = 0; k < 16; ++k)
			wr32(arg(g, 2) + 4 * k, g_proj[k]);
		nargs = 3;
		break;
	case 0x120:
		rec_bytes(rec_op(OP_DRAW, arg(g, 1), arg(g, 2), arg(g, 4), 0),
			  arg(g, 3), arg(g, 2) * 3 * arg(g, 4)),
			nargs = 5;
		break;
	default:
		fprintf(stderr, "unexpected indirect call %08x\n", t), exit(2);
	}
	g->eax = 0;
	/* (stdcall: the return address and the arguments) */
	g->esp += 4 + 4 * nargs;
}

/* the near projection (D3DX inside): recorded, returned from */
void f_101789f0(Guest *g)
{
	rec_op(OP_NEAR, g->ecx, 0, 0, 0);
	g->esp += 4;
}
/*
 * f_1000ca00's callee and f_1000cd00's double draw's: not reached with the
 * wrapper's +0x828 clear
 */
#define UNREACHED(f)                              \
	void f(Guest *g)                          \
	{                                         \
		(void)g;                          \
		fprintf(stderr, #f " reached\n"); \
		exit(2);                          \
	}
UNREACHED(f_1000d660)
UNREACHED(f_1000cf20)
UNREACHED(f_1000cf90)
UNREACHED(f_10009e20)
UNREACHED(f_1000a290)

int gxt_glue_fail, gxt_glue_pass; /* (its checks) */

/* the native's device calls */
static uint32_t g_wrapper;
static void n_rs(void *u, uint32_t s, uint32_t v)
{
	(void)u;
	rec_op(OP_RS, s, v, 0, 0);
}
static void n_tss(void *u, uint32_t st, uint32_t t, uint32_t v)
{
	(void)u;
	rec_op(OP_TSS, st, t, v, 0);
}
static void n_tex(void *u, uint32_t st, uint32_t i)
{
	(void)u;
	rec_op(OP_TEX, st, i, 0, 0);
}
static void n_vs(void *u, uint32_t h)
{
	(void)u;
	rec_op(OP_VS, h, 0, 0, 0);
}
static void n_proj_get(void *u, uint32_t w[16])
{
	(void)u;
	rec_op(OP_GETXF, 3, 0, 0, 0);
	memcpy(w, g_proj, 64);
}
/*
 * (a guest place for a transform's words, to record them as the guest's bytes)
 */
static uint32_t g_scratch;
static void n_proj_set(void *u, const uint32_t w[16])
{
	(void)u;
	for (uint32_t k = 0; k < 16; ++k)
		wr32(g_scratch + 4 * k, w[k]);
	rec_bytes(rec_op(OP_SETXF, 3, 0, 0, 0), g_scratch, 64);
}
static void n_near(void *u, uint32_t mgr)
{
	(void)u;
	rec_op(OP_NEAR, mgr, 0, 0, 0);
}
static void n_world(void *u, uint32_t inst)
{
	(void)u;
	/* (f_1000bd50's copy) */
	memmove(GUEST_PTR(g_wrapper + 0x93cu), GUEST_PTR(inst), 64);
	rec_bytes(rec_op(OP_SETXF, 256, 0, 0, 0), inst, 64);
}
static int g_ended;
static uint32_t g_merge_out;
static uint32_t g_merge_checked, g_merge_turned;
static void check_merge(uint32_t count, uint32_t inst, int cw);
static void n_draw(void *u, uint32_t count, uint32_t inst, int cw)
{
	(void)u;
	rec_bytes(rec_op(OP_DRAW, 4, count, GS_VERT_BYTES, 0),
		  A(FFXI_SHADOW_GROUND_VERTS), count * GS_TRI_BYTES);
	check_merge(count, inst, cw);
}
static void n_end(void *u)
{
	(void)u;
	g_ended++;
}

/* gs_merge against a double computation of (x y z 1) inst */
static void check_merge(uint32_t count, uint32_t inst, int cw)
{
	const uint32_t verts = A(FFXI_SHADOW_GROUND_VERTS);

	gs_merge(g_merge_out, verts, count, inst, cw);
	int ok = 1;

	for (uint32_t t = 0; t < count && ok; ++t)
		for (uint32_t k = 0; k < 3 && ok; ++k) {
			const uint32_t src =
				verts +
				(3 * t + (cw ? (k == 0 ? 0 : 3 - k) : k)) *
					GS_VERT_BYTES;
			const uint32_t dst =
				g_merge_out + (3 * t + k) * GS_VERT_BYTES;
			for (int c = 0; c < 3 && ok; ++c) {
				const double t0 = (double)rdf32(src) *
						  rdf32(inst + 4 * (uint32_t)c),
					     t1 = (double)rdf32(src + 4) *
						  rdf32(inst + 16 +
							4 * (uint32_t)c),
					     t2 = (double)rdf32(src + 8) *
						  rdf32(inst + 32 +
							4 * (uint32_t)c),
					     t3 = rdf32(inst + 48 +
							4 * (uint32_t)c);
				const double v = t0 + t1 + t2 + t3,
					     got = rdf32(dst + 4 * (uint32_t)c);
				/*
				 * (float's error is relative to the terms, not
				 * to their sum: the crafted cases cancel 2^24s)
				 */
				ok = fabs(got - v) <=
				     1e-4 * (1.0 + fabs(t0) + fabs(t1) +
					     fabs(t2) + fabs(t3));
			}
			ok = ok && !memcmp(GUEST_PTR(dst + 12),
					   GUEST_PTR(src + 12), 12);
		}
	CHECK(ok,
	      "gs_merge: a vertex not the mesh's in world space (cw %d, %u triangles)",
	      cw, count);
	g_merge_checked += count;
	g_merge_turned += cw ? count : 0;
}

/* synthetic guest memory */
static uint32_t g_heap;
static uint32_t g_rng = 12345;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}
static float frand(float lo, float hi)
{
	return lo + (hi - lo) * (float)(rnd() & 0xffffff) / 16777216.0f;
}
static uint32_t alloc(uint32_t n)
{
	uint32_t a = (g_heap + 15) & ~15u;

	g_heap = a + n;
	if (g_heap > HEAP_END) {
		fprintf(stderr, "heap full\n");
		exit(2);
	}
	return a;
}
static void wrf(uint32_t a, float f)
{
	wrf32(a, f);
}

struct Case {
	int no_shadow, no_tex40, no_parts, near_, cap_mesh, size_kind, edge;
	int w, h;
};

/*
 * a world matrix: a rotation about y (and a little about x), a scale (a
 * mirror's negative), a place
 */
static void make_inst(uint32_t inst, uint32_t self, uint32_t mgr_self, float cx,
		      float cy, float cz)
{
	float a = frand(0, 6.2831853f), b = frand(-0.4f, 0.4f),
	      sc = frand(0.5f, 2.0f);
	int mirror = (rnd() & 3) == 0;
	float sx = mirror ? -sc : sc;
	float m[16] = { cosf(a) * sx,
			0,
			-sinf(a) * sx,
			0,
			sinf(a) * sinf(b) * sc,
			cosf(b) * sc,
			cosf(a) * sinf(b) * sc,
			0,
			sinf(a) * cosf(b) * sc,
			-sinf(b) * sc,
			cosf(a) * cosf(b) * sc,
			0,
			cx,
			cy,
			cz,
			1 };
	for (int k = 0; k < 16; ++k)
		wrf(inst + 4 * (uint32_t)k, m[k]);
	wr32(inst + 0xa4, (rnd() & 0xfe) | (uint32_t)mirror);
	wr32(inst + 0xbc, self ? mgr_self : rnd() | 1u);
}

static uint32_t make_mesh(int ntris_want, int all_up, float yspread)
{
	const int nv = ntris_want < 8 ? 12 : ntris_want + 2, nn = 16;
	uint32_t mesh = alloc(0x10), vtx = alloc(12 * (uint32_t)nv),
		 nrm = alloc(12 * (uint32_t)nn),
		 tri = alloc(8 * (uint32_t)ntris_want + 8);
	for (int i = 0; i < nv; ++i) {
		wrf(vtx + 12 * (uint32_t)i, frand(-3, 3));
		float y = frand(-yspread, yspread);

		if ((rnd() & 31) == 0)
			y = 0.0f; /* (the sign's edge) */
		wrf(vtx + 12 * (uint32_t)i + 4, y);
		wrf(vtx + 12 * (uint32_t)i + 8, frand(-3, 3));
	}
	for (int i = 0; i < nn; ++i) {
		float nx = frand(-1, 1),
		      ny = all_up ? frand(-1.0f, -0.6f) : frand(-1, 1),
		      nz = frand(-1, 1);
		if (!all_up && i == 0)
			ny = 0.0f, nx = 0.0f,
			nz = 0.0f; /* (a zero normal: d == 0, kept) */
		wrf(nrm + 12 * (uint32_t)i, nx),
			wrf(nrm + 12 * (uint32_t)i + 4, ny),
			wrf(nrm + 12 * (uint32_t)i + 8, nz);
	}
	for (int t = 0; t < ntris_want; ++t) {
		uint32_t i0 = rnd() % (uint32_t)nv, i1 = rnd() % (uint32_t)nv,
			 i2 = rnd() % (uint32_t)nv, ni = rnd() % (uint32_t)nn;
		if (ntris_want > 64)
			i0 = (uint32_t)t, i1 = (uint32_t)t + 1,
			i2 = (uint32_t)t + 2;
		/*
		 * (the bits the masks drop: 15 of the first and the normal's,
		 * 14 and 15 of the others)
		 */
		wr16(tri + 8 * (uint32_t)t, (uint16_t)(i0 | (rnd() & 0x8000u)));
		wr16(tri + 8 * (uint32_t)t + 2,
		     (uint16_t)(i1 | (rnd() & 0xc000u)));
		wr16(tri + 8 * (uint32_t)t + 4,
		     (uint16_t)(i2 | (rnd() & 0xc000u)));
		wr16(tri + 8 * (uint32_t)t + 6,
		     (uint16_t)(ni | (rnd() & 0x8000u)));
	}
	wr32(mesh, vtx);
	wr32(mesh + 4, nrm);
	wr32(mesh + 8, tri);
	wr16(mesh + 0xc, (uint16_t)ntris_want);
	wr16(mesh + 0xe, (rnd() % 7) == 0 ? (uint16_t)(1 + (rnd() & 3)) : 0);
	return mesh;
}

/* a mesh's triangle count: up to 39, now and then none or negative */
static int random_ntris(void)
{
	int nt = (int)(rnd() % 40);

	if ((rnd() % 13) == 0)
		nt = -(int)(rnd() % 3);
	return nt;
}

/* an instance at (x, y, z), unturned and counter-clockwise */
static void place_inst(uint32_t inst, float x, float y, float z)
{
	const float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1 };

	for (int k = 0; k < 16; ++k)
		wrf(inst + 4 * (uint32_t)k, m[k]);
	wr32(inst + 0xa4, 0);
}

/* one call's world: returns the map manager; *pos and *size set */
/* (the last world's instances: the glue's test of a world not affine) */
uint32_t gxt_insts[4096], gxt_ninsts;
static uint32_t make_case(const struct Case *c, uint32_t *pos, uint32_t *size)
{
	g_heap = HEAP;
	gxt_ninsts = 0;
	memset(GUEST_PTR(HEAP), 0, HEAP_END - HEAP);
	const uint32_t mgr = alloc(0x3a000);
	const uint32_t self = 0x5e1f0000u | (rnd() & 0xffff);

	wr32(mgr + 0x17c, self);
	if (!c->no_shadow) {
		uint32_t sh = alloc(0x50);

		wr32(mgr + 0x343e4, sh);
		wr32(sh + 0x40,
		     c->no_tex40 ? 0 : 0x7e400000u | (rnd() & 0xfff));
		wr32(sh + 0x44, 0x7e440000u | (rnd() & 0xfff));
	}
	wr8(mgr + 0x39598, (uint8_t)(c->near_ ? 1 + (rnd() & 0x7f) : 0));
	const uint32_t parts = mgr + 0x180;
	const float ox = frand(-20, 20), oz = frand(-20, 20);

	wr32(mgr + 0x1d8, c->no_parts ? 0 : 1 + (rnd() & 0xff));
	wrf(parts + 0x38, ox);
	wrf(parts + 0x3c, oz);
	wr32(parts + 0x40, (uint32_t)c->w);
	wr32(parts + 0x44, (uint32_t)c->h);
	const uint32_t cells = alloc(4 * (uint32_t)(c->w * c->h));

	wr32(parts + 0x58, cells);
	/* the actor: inside the grid, or at or past its edges (the clamps) */
	float cx = frand(0.5f, (float)c->w - 0.5f),
	      cz = frand(0.5f, (float)c->h - 0.5f);
	if (c->edge == 1)
		cx = frand(-3, 0.6f),
		cz = frand((float)c->h - 0.6f, (float)c->h + 3);
	else if (c->edge == 2)
		cx = frand((float)c->w - 0.6f, (float)c->w + 3),
		cz = frand(-3, 0.6f);
	const float px = cx * 4.0f - ox, pz = cz * 4.0f - oz, py = frand(-5, 5);
	*pos = alloc(12);
	wrf(*pos, px);
	wrf(*pos + 4, py);
	wrf(*pos + 8, pz);
	switch (c->size_kind) {
	case 0:
		*size = 0x00000000u;
		break;
	case 1:
		*size = 0x80000000u;
		break;
	case 2: {
		float f = -frand(0.5f, 3);

		memcpy(size, &f, 4);
	} break;
	case 3:
		*size = 0x7fc00000u;
		break;
	default: {
		float f = frand(0.5f, 4);

		memcpy(size, &f, 4);
	} break;
	}
	int capped = 0;

	for (int z = 0; z < c->h; ++z)
		for (int x = 0; x < c->w; ++x) {
			if ((rnd() % 5) == 0)
				continue; /* (an empty cell) */
			uint32_t blocks = 1 + rnd() % 3, prev = 0;

			for (uint32_t b = 0; b < blocks; ++b) {
				uint32_t n = rnd() % 4,
					 skip = (rnd() % 6) == 0 ? 0x2000u : 0;
				uint32_t blk = alloc(4 + 8 * n + 4);
				/*
				 * (bits the walk ignores; 0x800 is the count's)
				 */
				wr32(blk,
				     n | skip | (rnd() & 0xc000u) |
					     (rnd() & 0x1000u) |
					     (rnd() & 0x800u ? 0x800u : 0));
				n = rd32(blk) & 0x7ffu;
				if (n > 3) {
					/*
					 * (0x800 made the count larger than the
					 * block: keep it the block's)
					 */
					wr32(blk, (rd32(blk) & ~0x7ffu) | 3u);
					n = 3;
				}
				for (uint32_t i = 0; i < n; ++i) {
					uint32_t inst = alloc(0xc0), mesh;

					if (gxt_ninsts < 4096)
						gxt_insts[gxt_ninsts++] = inst;
					make_inst(inst, (rnd() % 9) == 0, self,
						  (float)(x * 4) - ox +
							  frand(0, 4),
						  py + frand(-2, 2),
						  (float)(z * 4) - oz +
							  frand(0, 4));
					if (c->cap_mesh && !capped && !skip) {
						/*
						 * (a mesh past the cap: every
						 * triangle up, near the actor's
						 * height)
						 */
						mesh = make_mesh(1700, 1, 0.5f);
						capped = 1;
						wr16(mesh + 0xe, 0);
						wr32(inst + 0xbc, self + 1);
						place_inst(inst, px, py, pz);
					} else {
						int nt = random_ntris();

						mesh = make_mesh(nt > 0 ? nt :
									  1,
								 0, 4.0f);
						wr16(mesh + 0xc,
						     (uint16_t)(int16_t)nt);
						/*
						 * (some instances far above or
						 * below the actor: the
						 * shadowbox's y test rejects
						 * them; no random draw, the
						 * worlds otherwise the same)
						 */
						static const float lift[4] = {
							14.0f, -14.0f, 5.5f,
							0.0f
						};
						wrf(inst + 52,
						    rdf32(inst + 52) +
							    lift[(x + z +
								  (int)i) &
								 3]);
					}
					wr32(blk + 4 + 8 * i, inst),
						wr32(blk + 8 + 8 * i, mesh);
				}
				wr32(blk + 4 + 8 * n, 0);
				if (prev)
					wr32(prev, blk);
				else
					wr32(cells + 4 * (uint32_t)(z * c->w +
								    x),
					     blk);
				prev = blk + 4 + 8 * n;
			}
		}
	return mgr;
}

/*
 * The boundaries the random worlds seldom hit: one cell, one instance, one
 * triangle whose three vertices are p, under an instance made for each:
 *  - CR_YZERO: the y of vertices 0 and 2 exactly 0 (at the actor's height; flat
 *    ground under a tilted instance), the u of the two orders apart: y < 0
 *    decides the order u and v are summed in, so y <= 0 would show;
 *  - CR_ORDER02: vertices 0 and 2's y negative summed xzy, 0 summed zyx
 *    (24-bit), u apart in the two orders: their first pass's order (xzy) shows;
 *  - CR_ORDER1: vertex 1's y negative summed xzy, 0 zyx, and -2 summed xzy
 *    (24-bit): its first pass's order (zyx) decides the sign of a y of
 *    magnitude 2, so the grey (0x60 - 96 clamped, or 0x60 + 96) shows it;
 *  - CR_FADEWRAP: y 44,739,244 (48 y is 2^31 + 64; 2^31 under 24-bit): ftol's
 *    low 32 bits 0x80000040 or 0x80000000, 0x60 minus that wraps on the x86
 *    (the clamp to 0 taken) and is signed overflow in C;
 *  - CR_GRIDWRAP: the actor at x 2^33 on a grid 2 cells wide: the cell 2^31,
 *    ftol's 0x80000000, the cell -1 and +1 wrapped as the x86's (0x7fffffff
 *    clamped to 1, 0x80000001 to 0: no cell walked; GCC folds C's signed gx - 1
 *    < 0 to gx < 1 and walks the cell 0, which UBSan does not see);
 *  - CR_GRIDROUND (on a random world): the grid's origin 4 and the actor at x
 *    -2^-25: their sum is 4 under 24-bit (the cell 1) and 3.99999997 unrounded
 *    (the cell 0): the rounding decides the cells walked. (Rounding the sum, or
 *    only its quarter, is the same: a float's quarter is exact and rounding
 *    commutes with it, so the review's mutation that drops the sum's own
 *    rounding is an equivalent one; dropping both is caught)
 */
enum {
	CR_NONE,
	CR_YZERO,
	CR_ORDER02,
	CR_ORDER1,
	CR_FADEWRAP,
	CR_GRIDWRAP,
	CR_KINDS,
	CR_GRIDROUND = CR_KINDS
};
static const char *const g_cr_name[] = { "",
					 "y zero",
					 "vertices 0 and 2's order",
					 "vertex 1's order",
					 "the grey's wrap",
					 "the cell's wrap",
					 "the cell's rounding" };

static uint32_t make_crafted(int kind, uint32_t *pos, uint32_t *size)
{
	g_heap = HEAP;
	memset(GUEST_PTR(HEAP), 0, HEAP_END - HEAP);
	const uint32_t mgr = alloc(0x3a000),
		       self = 0x5e1f0000u | (rnd() & 0xffff);
	wr32(mgr + 0x17c, self);
	const uint32_t sh = alloc(0x50);

	wr32(mgr + 0x343e4, sh);
	wr32(sh + 0x40, 0x7e400001u);
	const uint32_t parts = mgr + 0x180, cells = alloc(8);

	wr32(mgr + 0x1d8, 1);
	wrf(parts + 0x38, 0.0f);
	wrf(parts + 0x3c, 0.0f);
	/*
	 * (CR_GRIDWRAP's grid 2 cells wide: the wrapped -1 clamps to the last
	 * cell, 1, and the +1 to 0, so nothing is walked; C's signed gx - 1 <
	 * 0, which GCC folds to gx < 1, would walk the cell 0)
	 */
	wr32(parts + 0x40, kind == CR_GRIDWRAP ? 2 : 1), wr32(parts + 0x44, 1),
		wr32(parts + 0x58, cells);
	*pos = alloc(12);
	/*
	 * (size 1 and the actor at (0.5, 0, 0.5): M is the identity but for its
	 * row 3, (0, 0, 0, 1); R = the instance)
	 */
	wrf(*pos, kind == CR_GRIDWRAP ? 8589934592.0f : 0.5f),
		wrf(*pos + 4, 0.0f), wrf(*pos + 8, 0.5f);
	const float one = 1.0f;

	memcpy(size, &one, 4);
	const float e24 = 1.0f / 16777216.0f; /* 2^-24 */
	float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	float p = 1.0f;

	switch (kind) {
	/*
	 * u: x 1, y 2^-24, z 2^-24 (xzy 1, zyx 1 + 2^-23); y: 1 + 0.5 + 0.5 - 2
	 */
	case CR_YZERO:
		m[0] = 1, m[4] = e24, m[8] = e24, m[1] = 1, m[5] = 0.5f,
		m[9] = 0.5f, m[13] = -2;
		break;
	/* y: xzy 1 - (1 + 2^-23) < 0, zyx (1 + 2^-23) - (1 + 2^-23) = 0 */
	case CR_ORDER02:
		m[0] = 1, m[4] = e24, m[8] = e24, m[1] = 1, m[5] = e24,
		m[9] = e24, m[13] = -(1.0f + 2 * e24);
		break;
	/* y: x 2^24, y 1, z 1, row 3 -(2^24 + 2): xzy -2, zyx 0 */
	case CR_ORDER1:
		m[1] = 16777216.0f, m[5] = 1, m[9] = 1, m[13] = -16777218.0f;
		break;
	case CR_FADEWRAP:
		m[13] = 44739244.0f, p = 0.0f;
		break;
	default:
		break;
	}
	const uint32_t inst = alloc(0xc0);

	for (int k = 0; k < 16; ++k)
		wrf(inst + 4 * (uint32_t)k, m[k]);
	wr32(inst + 0xa4, 0);
	wr32(inst + 0xbc, self + 1);
	const uint32_t mesh = alloc(0x10), vtx = alloc(36), nrm = alloc(12),
		       tri = alloc(8);
	for (uint32_t k = 0; k < 9; ++k)
		wrf(vtx + 4 * k, p);
	/* (R's column 1 . n <= 0: kept) */
	wrf(nrm, -1.0f);
	wrf(nrm + 4, 0.0f);
	wrf(nrm + 8, 0.0f);
	wr16(tri, 0);
	wr16(tri + 2, 1);
	wr16(tri + 4, 2);
	wr16(tri + 6, 0);
	wr32(mesh, vtx), wr32(mesh + 4, nrm), wr32(mesh + 8, tri),
		wr16(mesh + 0xc, 1), wr16(mesh + 0xe, 0);
	const uint32_t blk = alloc(16);

	wr32(blk, 1), wr32(blk + 4, inst), wr32(blk + 8, mesh),
		wr32(blk + 12, 0);
	wr32(cells, blk);
	return mgr;
}

void gxt_seed(uint32_t s)
{
	g_rng = s;
}
uint32_t gxt_world(uint32_t *pos, uint32_t *size)
{
	struct Case c;

	memset(&c, 0, sizeof(c));
	c.w = 2 + (int)(rnd() % 6);
	c.h = 2 + (int)(rnd() % 6);
	c.no_tex40 = (rnd() % 4) == 0, c.near_ = (rnd() % 3) == 0,
	c.cap_mesh = (rnd() % 8) == 0, c.edge = (int)(rnd() % 3);
	c.size_kind = 4 + (int)(rnd() % 8);
	const uint32_t mgr = make_case(&c, pos, size);

	wr32(A(FFXI_SHADOW_GROUND_ZBIAS), rnd() & 0xff);
	wr32(A(FFXI_SHADOW_GROUND_ZBIAS_END), rnd() & 0xff);
	return mgr;
}
uint32_t gxt_proj[16];

static int ops_same(char *what, size_t n)
{
	const uint32_t m = g_ref.n < g_nat.n ? g_ref.n : g_nat.n;

	for (uint32_t i = 0; i < m; ++i) {
		const struct Op *a = &g_ref.op[i], *b = &g_nat.op[i];

		if (a->kind != b->kind || a->a != b->a || a->b != b->b ||
		    a->c != b->c || a->d != b->d || a->n != b->n ||
		    memcmp(g_ref.pool + a->off, g_nat.pool + b->off, a->n)) {
			uint32_t k = 0;

			while (k < a->n && k < b->n &&
			       g_ref.pool[a->off + k] == g_nat.pool[b->off + k])
				k++;
			snprintf(
				what, n,
				"call %u: the game's kind %u (%x, %x, %x) %u bytes, the native's kind %u (%x, %x, %x) %u bytes, first byte apart %u",
				i, a->kind, a->a, a->b, a->c, a->n, b->kind,
				b->a, b->b, b->c, b->n, k);
			return 0;
		}
	}
	if (g_ref.n != g_nat.n)
		return snprintf(what, n, "calls %u, the native's %u", g_ref.n,
				g_nat.n),
		       0;
	return 1;
}

/* shadowbox: the walk with the box against the walk without it */
struct BoxDraw {
	uint32_t count, cull, off;
	uint64_t world, bytes;
};
static uint64_t fnv(const uint8_t *p, uint32_t n)
{
	uint64_t h = 1469598103934665603ull;

	while (n--)
		h = (h ^ *p++) * 1099511628211ull;
	return h;
}
/*
 * the draws of a record, each with the culling and the world the device had at
 * it (the last SetTransform(WORLD) and SetRenderState(CULLMODE) before it), and
 * the world and culling at the end
 */
static uint32_t box_draws(const struct Rec *r, struct BoxDraw *out,
			  uint32_t cap, uint64_t *endworld, uint32_t *endcull)
{
	uint32_t n = 0, cull = 0;
	uint64_t world = 0;

	for (uint32_t i = 0; i < r->n; ++i) {
		const struct Op *o = &r->op[i];

		if (o->kind == OP_RS && o->a == 22)
			cull = o->b;
		else if (o->kind == OP_SETXF && o->a == 256)
			world = fnv(r->pool + o->off, o->n);
		else if (o->kind == OP_DRAW && n < cap) {
			out[n].count = o->b, out[n].cull = cull,
			out[n].world = world, out[n].off = o->off;
			out[n].bytes = fnv(r->pool + o->off, o->n);
			n++;
		}
	}
	*endworld = world, *endcull = cull;
	return n;
}
static uint32_t g_box_tested, g_box_rejected, g_box_rej_tris, g_box_calls,
	g_box_dry_bad[3], g_box_dry_n;
static uint32_t g_box_off_capped, g_box_off_tested, g_box_on_tested[3];
static struct BoxDraw g_bd0[4096], g_bd1[4096];
/*
 * the box walk of one case (guest memory the case's, the game's buffer: the
 * walk writes the same addresses as the unboxed), against the unboxed record
 * g_nat: the draws, their state, the end's state; memory but the vertex buffer
 */
static void check_box(int i, int prec, const struct GsAddr *ad0, uint32_t mgr,
		      uint32_t pos, uint32_t size, unsigned int fcw,
		      const uint8_t *snap, const uint8_t *ref, int expect_walk)
{
	(void)expect_walk;
	uint64_t w0, w1;
	uint32_t c0, c1;
	const uint32_t n0 = box_draws(&g_nat, g_bd0, 4096, &w0, &c0);
	const uint32_t off_tested = g_box_off_tested;
	(void)off_tested;
	/*
	 * the unboxed walk's counters were taken by the caller: its tested
	 * count is in g_box_off_tested
	 */
	for (int level = 1; level <= 2; ++level) {
		memcpy(rt_guest_base, snap, MEM);
		struct GsAddr ad = *ad0;

		ad.box = level;
		gs_box_flush();
		const struct GsOps ops = { NULL,       n_rs,   n_tss,
					   n_tex,      n_vs,   n_proj_get,
					   n_proj_set, n_near, n_world,
					   n_draw,     n_end,  NULL };
		/*
		 * (the unboxed record: the box walk records into g_ref's place,
		 * which is spent)
		 */
		struct Rec save = g_nat;
		struct GsStats st;

		memset(&st, 0, sizeof(st));
		g_ref.n = g_ref.used = 0;
		g_to = &g_ref;
		g_ended = 0;
		const int w = gs_ground(&ad, mgr, pos, size, fcw, &ops, &st);

		g_to = NULL;
		g_nat = save;
		const uint32_t n1 = box_draws(&g_ref, g_bd1, 4096, &w1, &c1);
		/*
		 * the draws: level 1 the same list; level 2 a subsequence, a
		 * draw the same in count, cull, world and bytes
		 */
		uint32_t j = 0;

		for (uint32_t a = 0; a < n0 && j < n1; ++a)
			if (g_bd0[a].count == g_bd1[j].count &&
			    g_bd0[a].bytes == g_bd1[j].bytes) {
				CHECK(g_bd0[a].cull == g_bd1[j].cull &&
					      g_bd0[a].world == g_bd1[j].world,
				      "case %d (precision %s) level %d: draw %u's culling or world differs",
				      i, prec ? "53" : "24", level, j);
				j++;
			}
		CHECK(j == n1 && (level == 2 || n0 == n1),
		      "case %d (precision %s) level %d: the box walk's draws %u (matched %u) against the unboxed %u",
		      i, prec ? "53" : "24", level, n1, j, n0);
		CHECK(w1 == w0 && c1 == c0 && g_ended == w,
		      "case %d (precision %s) level %d: the end's world or culling differs",
		      i, prec ? "53" : "24", level);
		/*
		 * the counters: tested + the rejected meshes' triangles = the
		 * unboxed walk's tested (level 1: every triangle of a rejected
		 * mesh is not walked); boxed = models
		 */
		CHECK(st.boxed == st.models && st.rejected <= st.boxed &&
			      (g_box_off_capped ? st.tested + st.rej_tris >=
							  g_box_off_tested :
						  st.tested + st.rej_tris ==
							  g_box_off_tested),
		      "case %d level %d: boxed %u models %u rejected %u tested %u + not walked %u against %u",
		      i, level, st.boxed, st.models, st.rejected, st.tested,
		      st.rej_tris, g_box_off_tested);
		/*
		 * guest memory but the stack, the glue's scratch and the vertex
		 * buffer (a rejected mesh writes none)
		 */
		const uint32_t vb = A(FFXI_SHADOW_GROUND_VERTS),
			       vn = GS_BUF_BYTES_T;

		memcpy(rt_guest_base + vb, ref + vb, vn);
		memcpy(rt_guest_base + g_merge_out, ref + g_merge_out, 0xd0000);
		memcpy(rt_guest_base + g_scratch, ref + g_scratch, 64);
		const int same = !memcmp(rt_guest_base, ref, STACK_LO) &&
				 !memcmp(rt_guest_base + STACK_TOP,
					 ref + STACK_TOP, MEM - STACK_TOP);
		CHECK(same,
		      "case %d (precision %s) level %d: guest memory (but the vertex buffer) differs",
		      i, prec ? "53" : "24", level);
		g_box_tested += st.boxed, g_box_rejected += st.rejected,
			g_box_rej_tris += st.rej_tris;
		g_box_on_tested[level] += st.tested;
		g_box_calls++;
	}
	/*
	 * gs_box_dry (the glue's dry check) on the same world into a side
	 * buffer: 0 at both levels
	 */
	static struct GsBoxRec ra, rb;

	memcpy(rt_guest_base, snap, MEM);
	struct GsAddr side = *ad0;

	side.verts = g_merge_out;
	for (int level = 1; level <= 2; ++level) {
		const int r = gs_box_dry(&side, mgr, pos, size, fcw, level, &ra,
					 &rb, NULL);
		CHECK(r == 0 || r == 4,
		      "case %d (precision %s): gs_box_dry level %d: %d", i,
		      prec ? "53" : "24", level, r);
		g_box_dry_n++;
		g_box_dry_bad[level] += r != 0;
	}
}

/*
 * the walk's cost with the box off and on: the same worlds, device calls
 * discarded, the box cache warm after the first call (a zone's meshes stay)
 */
static void nb_rs(void *u, uint32_t s, uint32_t v)
{
	(void)u;
	(void)s;
	(void)v;
}
static void nb_tss(void *u, uint32_t a, uint32_t b, uint32_t c)
{
	(void)u;
	(void)a;
	(void)b;
	(void)c;
}
static void nb_tex(void *u, uint32_t a, uint32_t b)
{
	(void)u;
	(void)a;
	(void)b;
}
static void nb_vs(void *u, uint32_t a)
{
	(void)u;
	(void)a;
}
static void nb_pg(void *u, uint32_t w[16])
{
	(void)u;
	memset(w, 0, 64);
}
static void nb_ps(void *u, const uint32_t w[16])
{
	(void)u;
	(void)w;
}
static void nb_near(void *u, uint32_t a)
{
	(void)u;
	(void)a;
}
static void nb_world(void *u, uint32_t a)
{
	(void)u;
	(void)a;
}
static void nb_draw(void *u, uint32_t a, uint32_t b, int c)
{
	(void)u;
	(void)a;
	(void)b;
	(void)c;
}
static void bench_box(const struct GsAddr *ad0, unsigned int fcw)
{
	enum { WORLDS = 24, REPS = 40 };
	double ns[3] = { 0, 0, 0 };
	uint32_t calls = 0, tested[3] = { 0, 0, 0 }, rej = 0;
	const struct GsOps ops = { NULL,     nb_rs,   nb_tss, nb_tex,
				   nb_vs,    nb_pg,   nb_ps,  nb_near,
				   nb_world, nb_draw, NULL,   NULL };
	for (int wi = 0; wi < WORLDS; ++wi) {
		struct Case c;

		memset(&c, 0, sizeof(c));
		c.w = 6;
		c.h = 6;
		c.size_kind = 4 + (wi & 3);
		c.edge = 0;
		uint32_t pos, size;
		const uint32_t mgr = make_case(&c, &pos, &size);

		for (int level = 0; level < 3; ++level) {
			struct GsAddr ad = *ad0;

			ad.box = level;
			gs_box_flush();
			struct GsStats st;

			memset(&st, 0, sizeof(st));
			/* (warms the cache) */
			gs_ground(&ad, mgr, pos, size, fcw, &ops, &st);
			memset(&st, 0, sizeof(st));
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			for (int r = 0; r < REPS; ++r)
				gs_ground(&ad, mgr, pos, size, fcw, &ops, &st);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			ns[level] += (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
				     (double)(t1.tv_nsec - t0.tv_nsec);
			tested[level] += st.tested / REPS;
			if (level == 1)
				rej += st.rejected / REPS;
		}
		calls += REPS;
	}
	printf("gxshadow-test: cost a call (host, %u calls over %d worlds, the synthetic worlds' meshes): box off %.2f us, level 1 %.2f us, level 2 %.2f us; triangles walked a world %u, %u, %u; %u meshes rejected at level 1\n",
	       calls, WORLDS, ns[0] / calls / 1e3, ns[1] / calls / 1e3,
	       ns[2] / calls / 1e3, tested[0] / WORLDS, tested[1] / WORLDS,
	       tested[2] / WORLDS, rej);
}

int main(int argc, char **argv)
{
	int cases = 600;

	if (argc > 1)
		cases = atoi(argv[1]);

	rt_guest_base = (unsigned char *)calloc(1, MEM);
	uint8_t *snap = (uint8_t *)malloc(MEM);
	uint8_t *ref = (uint8_t *)malloc(MEM);

	if (!rt_guest_base || !snap || !ref)
		return 2;
	rt_reloc_delta = IMG_AT - IMG;
	/* the image's constants and globals the walk reads */
	wr32(A(FFXI_SHADOW_GROUND_K_ZERO), 0x00000000u);
	wr32(A(FFXI_SHADOW_GROUND_K_ONE), 0x3f800000u);
	wr32(A(FFXI_SHADOW_GROUND_K_OFF), 0x3f000000u),
		wr32(A(FFXI_SHADOW_GROUND_K_OFF + 4), 0x00000000u),
		wr32(A(FFXI_SHADOW_GROUND_K_OFF + 8), 0x3f000000u);
	wr32(A(FFXI_SHADOW_GROUND_K_GRID), 0x3e800000u);
	wr32(A(FFXI_SHADOW_GROUND_K_FADE), 0x42400000u);
	const struct GsAddr ad = { A(FFXI_SHADOW_GROUND_ZBIAS),
				   A(FFXI_SHADOW_GROUND_ZBIAS_END),
				   A(FFXI_SHADOW_GROUND_VERTS), 0 };
	/*
	 * the device wrapper ([0x1045781c]), its device (+0xc) and the device's
	 * vtable of fake targets
	 */
	const uint32_t wrapper = 0x00800000u, dev = 0x00801000u,
		       vtbl = 0x00802000u;
	/* (a batch: up to 0xd0000 bytes) */
	g_wrapper = wrapper;
	g_scratch = 0x00803000u;
	g_merge_out = 0x00810000u;
	wr32(A(FFXI_SCENE_DEV), wrapper), wr32(wrapper + 0xc, dev),
		wr32(dev, vtbl);
	for (uint32_t k = 0; k < 0x200; k += 4)
		wr32(vtbl + k, VTBL_FAKE + k);
	uint32_t walked = 0, nothing = 0, draws = 0, tris = 0, capped = 0,
		 nears = 0, models = 0, tested = 0;
	uint32_t cover_zero_size = 0, cover_edge = 0, crafted = 0;
	const int ncrafted = CR_KINDS - 1;

	for (int i = 0; i < cases + ncrafted; ++i) {
		struct Case c;

		memset(&c, 0, sizeof(c));
		uint32_t pos, size, mgr;
		int kind = CR_NONE;

		if (i >= cases)
			kind = 1 + (i - cases);
		else if (i % 8 == 5)
			kind = CR_GRIDROUND;
		if (kind != CR_NONE && kind != CR_GRIDROUND) {
			mgr = make_crafted(kind, &pos, &size);
			crafted++;
		} else {
			c.w = 2 + (int)(rnd() % 6);
			c.h = 2 + (int)(rnd() % 6);
			c.no_shadow = (rnd() % 25) == 0,
			c.no_tex40 = (rnd() % 4) == 0,
			c.no_parts = (rnd() % 25) == 0;
			c.near_ = (rnd() % 3) == 0, c.cap_mesh = (i % 10) == 3,
			c.edge = (int)(rnd() % 4);
			c.edge = c.edge > 2 ? 0 : c.edge;
			c.size_kind = (int)(rnd() % 12);
			if (kind == CR_GRIDROUND)
				c.w = c.w < 4 ? 4 : c.w,
				c.no_shadow = c.no_parts = 0, c.edge = 0;
			mgr = make_case(&c, &pos, &size);
			if (kind == CR_GRIDROUND)
				wrf(mgr + 0x180 + 0x38, 4.0f),
					wrf(pos, -1.0f / 33554432.0f),
					crafted++;
		}
		for (uint32_t k = 0; k < 16; ++k)
			g_proj[k] = rnd();
		memcpy(gxt_proj, g_proj, 64);
		wr32(A(FFXI_SHADOW_GROUND_ZBIAS), rnd() & 0xff);
		wr32(A(FFXI_SHADOW_GROUND_ZBIAS_END), rnd() & 0xff);
		for (int prec = 0; prec < 2; ++prec) {
			/* (53-bit; Direct3D's 24-bit) */
			const uint16_t fcw =
				(uint16_t)TEST_CW(prec ? 0x027fu : 0x007fu);
			const int fails0 = g_fail;

			memcpy(snap, rt_guest_base, MEM);
			/* the game's own */
			Guest g;

			memset(&g, 0, sizeof(g));
			g.esp = STACK_TOP - 12;
			wr32(g.esp, A((FFXI_KZDRAW_FN_10033BB0 + 0xdbu))),
				wr32(g.esp + 4, pos), wr32(g.esp + 8, size);
			g.ecx = mgr, g.ebx = 0xb0b0b0b0u, g.esi = 0x51515151u,
			g.edi = 0xd1d1d1d1u, g.ebp = 0xb9b9b9b9u;
			g.fcw = fcw;
			g.top = 0;
			g_ref.n = g_ref.used = 0;
			g_to = &g_ref;
			f_101865b0_body(&g);
			g_to = NULL;
			CHECK(g.esp == STACK_TOP && g.ebx == 0xb0b0b0b0u &&
				      g.esi == 0x51515151u &&
				      g.edi == 0xd1d1d1d1u &&
				      g.ebp == 0xb9b9b9b9u &&
				      (g.top & 7) == 0 && g.fcw == fcw,
			      "case %d: the translation's registers at its return (esp %x top %u fcw %x)",
			      i, g.esp, g.top, g.fcw);
			memcpy(ref, rt_guest_base, MEM);
			/* the native */
			memcpy(rt_guest_base, snap, MEM);
			const struct GsOps ops = {
				NULL,	 n_rs,	     n_tss,	 n_tex,
				n_vs,	 n_proj_get, n_proj_set, n_near,
				n_world, n_draw,     n_end,	 NULL
			};
			struct GsStats st;

			memset(&st, 0, sizeof(st));
			g_nat.n = g_nat.used = 0;
			g_to = &g_nat;
			g_ended = 0;
			const int w =
				gs_ground(&ad, mgr, pos, size, fcw, &ops, &st);
			g_to = NULL;
			char what[300];

			CHECK(ops_same(what, sizeof(what)),
			      "case %d (precision %s%s%s): %s", i,
			      prec ? "53" : "24", kind ? ", " : "",
			      g_cr_name[kind], what);
			/*
			 * (the batch's scratch is the test's own: put back
			 * before the memory is compared)
			 */
			memcpy(rt_guest_base + g_merge_out, ref + g_merge_out,
			       0xd0000);
			memcpy(rt_guest_base + g_scratch, ref + g_scratch, 64);
			int same = !memcmp(rt_guest_base, ref, STACK_LO) &&
				   !memcmp(rt_guest_base + STACK_TOP,
					   ref + STACK_TOP, MEM - STACK_TOP);
			if (!same) {
				uint32_t k = 0;

				while (k < MEM &&
				       (k >= STACK_LO && k < STACK_TOP ?
						1 :
						rt_guest_base[k] == ref[k]))
					k++;
				CHECK(0,
				      "case %d (precision %s%s%s): guest memory differs first at %08x (the game's %02x, the native's %02x)",
				      i, prec ? "53" : "24", kind ? ", " : "",
				      g_cr_name[kind], k, ref[k],
				      rt_guest_base[k]);
			} else
				g_pass++;
			CHECK(w == (c.no_shadow ? 0 : 1) && g_ended == w,
			      "case %d: walked %d, end called %d", i, w,
			      g_ended);
			g_box_off_tested = st.tested;
			g_box_off_capped = st.capped;
			if (w)
				check_box(i, prec, &ad, mgr, pos, size, fcw,
					  snap, ref, w);
			const uint32_t want_tested = kind == CR_GRIDWRAP ? 0u :
									   1u;
			const uint32_t want_tris =
				kind == CR_FADEWRAP ? 0u : want_tested;

			if (kind && kind != CR_GRIDROUND)
				CHECK(st.tris == want_tris &&
					      st.tested == want_tested,
				      "case %d (%s): its triangle tested %u, drawn %u",
				      i, g_cr_name[kind], st.tested, st.tris);
			g_prec_fail[prec] += g_fail - fails0;
			walked += (uint32_t)w, nothing += !w, draws += st.draws,
				tris += st.tris, capped += st.capped,
				models += st.models;
			tested += st.tested;
			nears += w && c.near_;
			cover_zero_size += c.size_kind < 2,
				cover_edge += c.edge != 0;
		}
	}
	printf("gxshadow-test: %d cases x 2 precisions: %u walked, %u with no shadow object, %u models, %u triangles tested, %u drawn in %u draws, %u meshes capped, %u near projections, %u zero sizes, %u at the grid's edges; merged %u triangles (%u turned)\n",
	       cases, walked, nothing, models, tested, tris, draws, capped,
	       nears, cover_zero_size, cover_edge, g_merge_checked,
	       g_merge_turned);
	CHECK(capped > 0 && draws > 100 && nears > 0 && nothing > 0 &&
		      g_merge_turned > 0,
	      "coverage: capped %u draws %u nears %u", capped, draws, nears);
	printf("gxshadow-test: %u crafted cases (the boundaries)\n", crafted);
	printf("gxshadow-test: box dry (gs_box_dry): %u runs, %u different at level 1, %u at 2\n",
	       g_box_dry_n, g_box_dry_bad[1], g_box_dry_bad[2]);
	printf("gxshadow-test: box: %u walks at levels 1 and 2, %u meshes tested, %u rejected (%u triangles not walked); triangles walked %u (off), %u (level 1), %u (level 2)\n",
	       g_box_calls, g_box_tested, g_box_rejected, g_box_rej_tris,
	       tested, g_box_on_tested[1], g_box_on_tested[2]);
	CHECK(g_box_rejected > 100 && g_box_rej_tris > 1000 &&
		      g_box_on_tested[1] < tested &&
		      g_box_on_tested[2] < g_box_on_tested[1],
	      "coverage: box rejected %u, %u triangles", g_box_rejected,
	      g_box_rej_tris);
	bench_box(&ad, 0x027f);
	gxshadow_glue_tests();
	g_fail += gxt_glue_fail;
	g_pass += gxt_glue_pass;
	if (g_fail)
		printf("gxshadow-test: %d of %d checks failed (%d under 24-bit precision, %d under 53-bit, %d the glue's)\n",
		       g_fail, g_fail + g_pass, g_prec_fail[0], g_prec_fail[1],
		       g_fail - g_prec_fail[0] - g_prec_fail[1]);
	else
		printf("gxshadow-test: %d checks passed\n", g_pass);
	return g_fail ? 1 : 0;
}
