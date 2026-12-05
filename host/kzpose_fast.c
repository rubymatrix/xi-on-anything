/*
 * KzObject::UpdateMotion's steps in single precision: level 2 of posing
 * natively. host/kzpose_core.c (level 1) does f_1002a140 bit for bit in double,
 * element by element through guest memory; this file does the same steps after
 * its head (the actor's calls, the look-at pairs' bytes, which stay level 1's
 * code) as the PS2 did them, in single precision, in host arrays:
 *
 * - The PS2 client (SCUS_972.66) has no double anywhere in posing (the EE's FPU
 *   and VU0 are single-precision units): KzFQuat::lerp 0x14e3c0 (the
 *   shorter-way test and the blend on VU0), normalize 0x14e340 (VU0's VRSQRT),
 *   GetMatrix 0x14e280 (VU0), __ml__ 0x14ddc0 (mul.s and sceVu0InnerProduct /
 *   OuterProduct), KzElem::GetMatrix 0x14dbc0 (VU0),
 *   KzObject::CalcLocalWorldMatrix 0x1528c0 and GetElemWorldMatrix 0x1529d0
 *   (sceVu0MulMatrix), the keys' blends in BlendElement 0x14f250 / CalcElement
 *   0x14f010 (mul.s, sceVu0InterVector). The PC client computes the same in the
 *   x87's double and rounds to float at each store; the difference is a few
 *   ulps an operation, compared by the dry check's tolerance mode
 *   (FFXI_KZPOSE_DRY=2) and bounded by kzpose-test --fast.
 * - Two places where single precision could change a decision, not a last bit,
 *   are taken in double: the lerp's shorter-way test when the single sum's sign
 *   is not certain (|d| within 2^-20 of the terms' sum), and the normalise of a
 *   quaternion whose squared length lies outside [2^-100, 2^100] (single would
 *   underflow or overflow). The frame's whole part and fraction are level 1's
 *   (ftol, then the fraction in double).
 * - Every guest word is read once into host arrays in the host's byte order
 *   (the work arrays, the done array and the element flags as they are first
 *   touched; the bone matrices only when one is read before this call makes it:
 *   a parent after its child), and the call's results are written back at the
 *   end, the same words level 1 writes. Until then nothing in the guest is
 *   written, so a call this file cannot take (KZF_WHY_*: a point to look at, a
 *   pair or a parent outside the skeleton, a channel's element past the arrays,
 *   ...) is handed to level 1 whole, from the state the head left, and counted.
 * - The Wii's 4x4 products are paired singles (Broadway's ps_muls0 / ps_madds0
 *   / ps_madds1: two columns at once), checked at start-up against the scalar
 *   product (kzpose_fast_selftest); elsewhere scalar single precision. The
 *   reciprocal square root is Newton's from an estimate: frsqrte on the Wii,
 *   the integer one elsewhere (no worse than frsqrte's 1/32), three steps
 *   either way, so the tests run the console's iteration.
 *
 * Pure like kzpose_core.c: guest memory only (no host state but the struct
 * kzpose_fast_work passed in), for tests/wii/kzpose_test.c.
 */
#include "kzpose_core.h"

#pragma STDC FP_CONTRACT OFF
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

#if defined(__SSE2__) || defined(_M_X64) || \
	(defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define KZF_HAVE_SSE2 1
#endif

#define NB KZPOSE_MAX_BONES

/*
 * powers of two, exact, without hexadecimal float literals (MSVC's C, the
 * Windows ports' compiler)
 */
#define KZF_2M10 (1.0f / 1024.0f)
#define KZF_2M20 (1.0f / 1048576.0f)
#define KZF_2P64 18446744073709551616.0f
#define KZF_2P100 1267650600228229401496703205376.0f
#define KZF_2M100 (1.0f / KZF_2P100)
#define KZF_2M126 ((float)(1.0 / 85070591730234615865843651857942052864.0))
#define KZF_2M149 (1.0 / 713623846352979940529142984724747568191373312.0)

/*
 * a work array's entry, as the guest's 0x34 bytes: rotation, translation,
 * scale, global scale (v: the same 13 words in the guest's order, for the
 * copies)
 */
union kzf_ent {
	struct {
		float q[4], t[3], s[3], gs[3];
	};
	float v[13];
};

/* an entry's state in this call */
enum {
	E_QTS = 1, /* q, t, s read or made */
	E_GS = 2, /* gs read or made */
	E_QTS_W = 4, /* q, t, s to write back */
	E_GS_W = 8, /* gs to write back */
};

struct kzpose_fast_work {
	/*
	 * the bone matrices, first: word-aligned rows for paired-single loads
	 */
	float m[NB][16];
	union kzf_ent a[NB], b[NB];
	uint32_t done[NB];
	float world[16];
	float lw[7];
	uint8_t fl[NB];
	uint8_t ast[NB], bst[NB]; /* E_* */
	uint8_t mst[NB]; /* 1 read or made, 2 to write back too */
	uint8_t dst[NB]; /* the done array's: 1 read, 2 to write back */
	uint8_t fst[NB]; /* the flags': 1 read, 2 to write back */
	uint8_t lw_w; /* the lists' weights to write back (bit l) */
};

struct kzpose_fast_work *kzpose_fast_new(void)
{
	return (struct kzpose_fast_work *)calloc(
		1, sizeof(struct kzpose_fast_work));
}

static inline float asf(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t asu(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
static inline float GF(uint32_t a)
{
	return asf(rd32(a));
}
/*
 * A guest float into host memory, and back, as words: the Broadway has no move
 * between its integer and floating-point registers (a float in a GPR is stored
 * and loaded back, and a load that meets a store still in the store queue waits
 * for it: BM 3.3.5.2), so the words go lwbrx -> stw into the host arrays and
 * lwz -> stwbrx out of them, and the arithmetic loads them with lfs later
 */
static inline void LDW(float *d, uint32_t a)
{
	uint32_t v = rd32(a);

	memcpy(d, &v, 4);
}
static inline void STW(uint32_t a, const float *s)
{
	uint32_t v;

	memcpy(&v, s, 4);
	wr32(a, v);
}

/* one call's state */
struct kzf_ctx {
	const struct kzpose_env *e;
	struct kzpose_stats *st;
	struct kzpose_fast_work *w;
	unsigned int cw;
	uint32_t n, skd, mats, flp, obj;
	/*
	 * the entries this call touched are below it (n, or a channel's element
	 * past it, + 1)
	 */
	uint32_t top;
	int why;
	/*
	 * CalcMotion's statics: the rotation and translation each entry starts
	 * from
	 */
	float sq[4], sz[3];
};

#define LEAVE(f, r) ((f)->why = (r))

/* the host arrays: an entry read from the guest the first time it is touched */
static union kzf_ent *ent_qts(struct kzf_ctx *f, union kzf_ent *arr,
			      uint8_t *stv, uint32_t base, uint32_t i)
{
	union kzf_ent *x = &arr[i];

	if (!(stv[i] & E_QTS)) {
		uint32_t a = base + i * 0x34u;

		for (uint32_t j = 0; j < 10u; ++j)
			LDW(&x->v[j], a + 4u * j);
		stv[i] |= E_QTS;
	}
	(void)f;
	return x;
}
static union kzf_ent *ent_gs(struct kzf_ctx *f, union kzf_ent *arr,
			     uint8_t *stv, uint32_t base, uint32_t i)
{
	union kzf_ent *x = &arr[i];

	if (!(stv[i] & E_GS)) {
		uint32_t a = base + i * 0x34u + 0x28u;

		for (uint32_t j = 0; j < 3u; ++j)
			LDW(&x->gs[j], a + 4u * j);
		stv[i] |= E_GS;
	}
	(void)f;
	return x;
}
#define A_QTS(f, i) ent_qts((f), (f)->w->a, (f)->w->ast, (f)->e->work_a, (i))
#define A_GS(f, i) ent_gs((f), (f)->w->a, (f)->w->ast, (f)->e->work_a, (i))

static inline uint8_t flag_get(struct kzf_ctx *f, uint32_t i)
{
	if (!f->w->fst[i]) {
		f->w->fl[i] = rd8(f->flp + i);
		f->w->fst[i] = 1;
	}
	return f->w->fl[i];
}
static inline void flag_set(struct kzf_ctx *f, uint32_t i, uint8_t v)
{
	f->w->fl[i] = v;
	f->w->fst[i] = 2;
}
static inline uint32_t done_get(struct kzf_ctx *f, uint32_t i)
{
	if (!f->w->dst[i]) {
		f->w->done[i] = rd32(f->e->done + 4u * i);
		f->w->dst[i] = 1;
	}
	return f->w->done[i];
}
static inline void done_set(struct kzf_ctx *f, uint32_t i, uint32_t v)
{
	f->w->done[i] = v;
	f->w->dst[i] = 2;
}
static float *mat_get(struct kzf_ctx *f, uint32_t i)
{
	float *m = f->w->m[i];

	if (!f->w->mst[i]) {
		uint32_t a = f->mats + (i << 6);

		for (uint32_t j = 0; j < 16u; ++j)
			LDW(&m[j], a + 4u * j);
		f->w->mst[i] = 1;
	}
	return m;
}
/* a matrix this call makes whole: nothing read */
static float *mat_made(struct kzf_ctx *f, uint32_t i)
{
	f->w->mst[i] = 2;
	return f->w->m[i];
}

/* arithmetic */
/*
 * The reciprocal square root's estimate: frsqrte on the Broadway (BM 12: within
 * 1/32), elsewhere the integer one (within 3.5%), then three Newton steps (1/32
 * -> 2^-10 -> 2^-20 -> under a single's rounding). Elsewhere the special cases
 * are frsqrte's (+-0 -> +-inf, +inf -> +0, below 0 or NaN -> NaN), so that an
 * input the console's estimate turns into a NaN (a zero quaternion let through)
 * does so in the tests too
 */
static inline float rsqrt_est(float x)
{
#if defined(FFXI_WII) && defined(__GNUC__)
	double y;

	__asm__("frsqrte %0, %1" : "=f"(y) : "f"((double)x));
	return (float)y;
#else
	if (x == 0.0f)
		return asf(asu(x) | 0x7f800000u); /* (+-inf, the zero's sign) */
	if (!(x > 0.0f))
		return asf(0x7fc00000u);
	if (x == asf(0x7f800000u))
		return 0.0f;
	uint32_t i = 0x5f3759dfu - (asu(x) >> 1);

	return asf(i);
#endif
}

float kzpose_fast_rsqrt_est(float x)
{
	return rsqrt_est(x);
}
static inline float rsqrt_nr(float x)
{
	float y = rsqrt_est(x), h = 0.5f * x;

	y = y * (1.5f - h * y * y);
	y = y * (1.5f - h * y * y);
	y = y * (1.5f - h * y * y);
	return y;
}

/*
 * KzFQuat::lerp (the PC's f_10033220; PS2 0x14e3c0 on VU0): a toward b by t,
 * the shorter way, not normalised. out may be a. The shorter-way test is the
 * sum's sign; when the single sum is too near 0 for its sign to be the
 * double's, level 1's sum in double decides
 */
static void lerp4(struct kzf_ctx *f, const float a[4], const float b[4],
		  float t, float out[4])
{
	if (t == 1.0f) {
		float c0 = b[0], c1 = b[1], c2 = b[2], c3 = b[3];

		out[0] = c0;
		out[1] = c1;
		out[2] = c2;
		out[3] = c3;
		return;
	}
	float p3 = a[3] * b[3], p2 = b[2] * a[2], p1 = b[1] * a[1],
	      p0 = b[0] * a[0];
	float d = ((p3 + p2) + p1) + p0;
	float mag = ((fabsf(p3) + fabsf(p2)) + fabsf(p1)) + fabsf(p0);
	int neg;

	if (fabsf(d) > mag * KZF_2M20)
		neg = d < 0.0f;
	else {
		/*
		 * (level 1's order: a.w b.w, + b.z a.z, + b.y a.y, + b.x a.x;
		 * NaN: not below 0)
		 */
		double dd = (double)a[3] * b[3];

		dd = dd + (double)b[2] * a[2];
		dd = dd + (double)b[1] * a[1];
		dd = dd + (double)b[0] * a[0];
		neg = dd < 0.0;
		f->st->fast_dot_d++;
	}
	float s = 1.0f - t;
	float b0 = neg ? -b[0] : b[0], b1 = neg ? -b[1] : b[1],
	      b2 = neg ? -b[2] : b[2], b3 = neg ? -b[3] : b[3];
	out[0] = s * a[0] + b0 * t;
	out[1] = s * a[1] + b1 * t;
	out[2] = s * a[2] + b2 * t;
	out[3] = s * a[3] + b3 * t;
}

/*
 * KzFQuat's product f_10032b50 (PS2 __ml__ 0x14ddc0): this a, b; out may be a
 */
static void quat_mul(const float a[4], const float b[4], float out[4])
{
	float ax = a[0], ay = a[1], az = a[2], aw = a[3], bx = b[0], by = b[1],
	      bz = b[2], bw = b[3];
	float c0 = ay * bz - by * az;
	float c1 = bx * az - ax * bz;
	float c2 = by * ax - ay * bx;
	float w = bw * aw - ((bx * ax + by * ay) + bz * az);

	out[0] = (bw * ax + bx * aw) + c0;
	out[1] = (by * aw + bw * ay) + c1;
	out[2] = (bw * az + bz * aw) + c2;
	out[3] = w;
}

/*
 * KzFQuat::normalize f_10032da0 (PS2 0x14e340: VU0's VRSQRT, no test of 0):
 * made unit length, or left when its length is 0 (or not a number). Outside
 * [2^-100, 2^100] level 1's double
 */
static void quat_normalize(struct kzf_ctx *f, float q[4])
{
	float l2 = ((q[0] * q[0] + q[1] * q[1]) + q[2] * q[2]) + q[3] * q[3];
	float s;

	if (l2 >= KZF_2M100 && l2 <= KZF_2P100)
		s = rsqrt_nr(l2);
	else {
		double x = q[0], y = q[1], z = q[2], w = q[3];
		double d = ((x * x + y * y) + z * z) + w * w;

		f->st->fast_norm_d++;
		if (d > 0.0) {
			double sd = 1.0 / sqrt(d);

			for (int i = 0; i < 4; ++i)
				q[i] = (float)(sd * q[i]);
			return;
		}
		s = 1.0f;
	}
	q[0] *= s;
	q[1] *= s;
	q[2] *= s;
	q[3] *= s;
}

/*
 * KzFQuat::GetMatrix f_10032fe0 (PS2 0x14e280, VU0): the rotation, translation
 * 0
 */
static void quat_matrix(const float q[4], float *m)
{
	float x = q[0], y = q[1], z = q[2], w = q[3];
	float xx = x * x, yy = y * y, zz = z * z, xy = y * x, yz = z * y,
	      zw = z * w, xz = z * x, yw = y * w, xw = w * x;
	float t;

	t = zz + yy;
	m[0] = 1.0f - (t + t);
	t = zw + xy;
	m[1] = t + t;
	t = xz - yw;
	m[2] = t + t;
	m[3] = 0.0f;
	t = xy - zw;
	m[4] = t + t;
	t = zz + xx;
	m[5] = 1.0f - (t + t);
	t = xw + yz;
	m[6] = t + t;
	m[7] = 0.0f;
	t = yw + xz;
	m[8] = t + t;
	t = yz - xw;
	m[9] = t + t;
	t = yy + xx;
	m[10] = 1.0f - (t + t);
	m[11] = 0.0f;
	m[12] = m[13] = m[14] = 0.0f;
	m[15] = 1.0f;
}

/*
 * f_10027d10 (PS2 sceVu0MulMatrix): T = A x B, rows of A; T may be A (each row
 * of T written after its row of A was read), not B (no caller's is)
 */
static void mat_mul_c(float *T, const float *A, const float *B)
{
	const float *b = B;

	for (int r = 0; r < 4; ++r) {
		float a0 = A[4 * r], a1 = A[4 * r + 1], a2 = A[4 * r + 2],
		      a3 = A[4 * r + 3];
		for (int c = 0; c < 4; ++c) {
			float v = b[c] * a0;

			v = b[4 + c] * a1 + v;
			v = b[8 + c] * a2 + v;
			v = b[12 + c] * a3 + v;
			T[4 * r + c] = v;
		}
	}
}

#if defined(FFXI_WII) && defined(__GNUC__)
/*
 * The same on the Broadway's paired singles (BM 2.3.4, 12): B's rows as eight
 * pairs in f0-f7, each row of A as two in f8-f9, its two halves of T in
 * f10-f11: lo = B0lo a0 + B1lo a1 + B2lo a2 + B3lo a3 (ps_muls0, ps_madds1,
 * ps_madds0, ps_madds1), the same for hi; each row of T stored after its row of
 * A was read, so T may be A (and B, read first). psq_l / psq_st with GQR0
 * (floats, no scale: platform.h's rule, psq_wii.h) and word-aligned addresses
 */
#define KZF_PS_ROW(o)                 \
	"psq_l 8," o "(%1),0,0\n\t"   \
	"psq_l 9," o "+8(%1),0,0\n\t" \
	"ps_muls0 10,0,8\n\t"         \
	"ps_muls0 11,1,8\n\t"         \
	"ps_madds1 10,2,8,10\n\t"     \
	"ps_madds1 11,3,8,11\n\t"     \
	"ps_madds0 10,4,9,10\n\t"     \
	"ps_madds0 11,5,9,11\n\t"     \
	"ps_madds1 10,6,9,10\n\t"     \
	"ps_madds1 11,7,9,11\n\t"     \
	"psq_st 10," o "(%0),0,0\n\t" \
	"psq_st 11," o "+8(%0),0,0\n\t"
static void mat_mul_ps(float *T, const float *A, const float *B)
{
	__asm__ volatile(
		"psq_l 0,0(%2),0,0\n\tpsq_l 1,8(%2),0,0\n\tpsq_l 2,16(%2),0,0\n\tpsq_l 3,24(%2),0,0\n\tpsq_l 4,32(%2),0,0\n\tpsq_l 5,40(%2),0,0\n\tpsq_l 6,48(%2),0,0\n\tpsq_l 7,56(%2),0,0\n\t" KZF_PS_ROW(
			"0") KZF_PS_ROW("16") KZF_PS_ROW("32") KZF_PS_ROW("48")
		:
		: "b"(T), "b"(A), "b"(B)
		: "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8",
		  "fr9", "fr10", "fr11", "memory");
}
#define KZF_HAVE_PS 1
static int g_ps; /* set by kzpose_fast_ps_set once the self-test passed */
#elif defined(KZF_HAVE_SSE2)
static inline __m128 kzf_mul_ps(__m128 a, __m128 b)
{
	__m128 p = _mm_mul_ps(a, b);
#if defined(__GNUC__) || defined(__clang__)
	__asm__("" : "+x"(p));
#endif
	return p;
}

static void mat_mul_sse2(float *T, const float *A, const float *B)
{
	__m128 b0 = _mm_loadu_ps(B);
	__m128 b1 = _mm_loadu_ps(B + 4);
	__m128 b2 = _mm_loadu_ps(B + 8);
	__m128 b3 = _mm_loadu_ps(B + 12);

	for (int r = 0; r < 4; ++r) {
		const float *ar = A + 4 * r;
		__m128 v = kzf_mul_ps(b0, _mm_set1_ps(ar[0]));

		v = _mm_add_ps(kzf_mul_ps(b1, _mm_set1_ps(ar[1])), v);
		v = _mm_add_ps(kzf_mul_ps(b2, _mm_set1_ps(ar[2])), v);
		v = _mm_add_ps(kzf_mul_ps(b3, _mm_set1_ps(ar[3])), v);
		_mm_storeu_ps(T + 4 * r, v);
	}
}
static const int g_ps;
#else
static const int g_ps;
#endif

static inline void mat_mul(float *T, const float *A, const float *B)
{
#if defined(KZF_HAVE_PS)
	if (g_ps) {
		mat_mul_ps(T, A, B);
		return;
	}
#elif defined(KZF_HAVE_SSE2)
	mat_mul_sse2(T, A, B);
	return;
#endif
	mat_mul_c(T, A, B);
}

int kzpose_fast_ps(void)
{
	return g_ps;
}

/* ulps between two floats of one sign (a large number otherwise) */
static uint32_t ulps(float a, float b)
{
	uint32_t x = asu(a), y = asu(b);

	if (x == y)
		return 0;
	if ((x ^ y) & 0x80000000u)
		return (x & 0x7fffffffu) + (y & 0x7fffffffu);
	return x > y ? x - y : y - x;
}

int kzpose_fast_selftest(char *why, unsigned int nwhy)
{
	if (why && nwhy)
		why[0] = 0;
#if defined(KZF_HAVE_PS) || defined(KZF_HAVE_SSE2)
	/*
	 * rotations and scales with translations, as the bones have them; T = A
	 * x B apart, and in A's place
	 */
	static float A[16], B[16], T1[16], T2[16];
	uint32_t r = 0x2545f491u;

	for (int k = 0; k < 64; ++k) {
		for (int i = 0; i < 16; ++i) {
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			A[i] = (float)(int32_t)(r & 0xffffu) / 16384.0f - 2.0f;
			r ^= r << 13;
			r ^= r >> 17;
			r ^= r << 5;
			B[i] = (float)(int32_t)(r & 0xffffu) / 8192.0f - 4.0f;
		}
		A[3] = A[7] = A[11] = 0.0f;
		A[15] = 1.0f;
		mat_mul_c(T1, A, B);
#if defined(KZF_HAVE_PS)
		mat_mul_ps(T2, A, B);
#else
		mat_mul_sse2(T2, A, B);
#endif
		if (k & 1) {
			/*
			 * (T as A, as no caller has it but the product allows)
			 */
			memcpy(T1, A, sizeof(A));
			memcpy(T2, A, sizeof(A));
			mat_mul_c(T1, T1, B);
#if defined(KZF_HAVE_PS)
			mat_mul_ps(T2, T2, B);
#else
			mat_mul_sse2(T2, T2, B);
#endif
		}
		for (int i = 0; i < 16; ++i) {
			float tol = fabsf(T1[i]) > 1e-3f ? 0.0f : 1e-6f;

			if (ulps(T1[i], T2[i]) > 2u &&
			    fabsf(T1[i] - T2[i]) > tol) {
				if (why && nwhy)
					snprintf(
						why, nwhy,
						"case %d, word %d: scalar %08x, simd %08x",
						k, i, (unsigned int)asu(T1[i]),
						(unsigned int)asu(T2[i]));
				return 0;
			}
		}
	}
#endif
	return 1;
}

int kzpose_fast_ps_set(int on)
{
#if defined(KZF_HAVE_PS)
	g_ps = on ? kzpose_fast_selftest(NULL, 0) : 0;
#else
	(void)on;
#endif
	return g_ps;
}

/* KzMOD (host/kzpose_core.c has the layout) */
#define KEY(mod, off, idx) ((mod) + ((off) + (idx)) * 4u + 0x3au)

/*
 * a motion's frame, as level 1 takes it: the whole part by ftol (truncation),
 * BlendElement's fraction against it as an unsigned int 64-bit integer (fild
 * qword), CalcElement's as a signed 32-bit one (fild dword)
 */
struct kzf_frame {
	uint32_t idx;
	float frac_b, frac_c;
};

/* BlendElement f_10019b30 (PS2 0x14f250) */
static int blend_element(struct kzf_ctx *f, uint32_t mod, int32_t layer,
			 uint32_t ch, uint32_t eno, const struct kzf_frame *fr,
			 union kzf_ent *buf, uint8_t *bst, uint32_t bbase)
{
	uint32_t c = mod + ch * 84u, idx = fr->idx;
	float frac = fr->frac_b;
	float q[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	union kzf_ent *B = ent_qts(f, buf, bst, bbase, eno);

	bst[eno] |= E_QTS_W;
	for (uint32_t i = 0; i < 4u; ++i) {
		uint32_t off = rd32(c + 0x3eu + 4u * i);

		if (off) {
			if ((int32_t)off < 0 && layer != 0)
				goto additive_rotation;
			off &= 0x7fffffffu;
		}
		if (!off) {
			LDW(&B->q[i], c + 0x4eu + 4u * i);
			q[i] = B->q[i];
		} else
			LDW(&B->q[i], KEY(mod, off, idx)),
				LDW(&q[i], KEY(mod, off, idx + 1u));
	}
	lerp4(f, B->q, q, frac, B->q);
	int result;

	if ((int32_t)rd32(c + 0x5eu) < 0 && layer != 0) {
		float ds[3];

		for (uint32_t i = 0; i < 3u; ++i) {
			B->t[i] = 0.0f;
			uint32_t off = rd32(c + 0x76u + 4u * i);

			if (!off) {
				ds[i] = 0.0f;
				LDW(&B->s[i], c + 0x82u + 4u * i);
			} else
				LDW(&B->s[i], KEY(mod, off, idx)),
					LDW(&ds[i], KEY(mod, off, idx + 1u)),
					ds[i] = ds[i] - B->s[i];
		}
		for (uint32_t i = 0; i < 3u; ++i)
			B->s[i] = frac * ds[i] + B->s[i];
		result = 0;
	} else {
		float dt[3], ds[3];

		for (uint32_t i = 0; i < 3u; ++i) {
			uint32_t off = rd32(c + 0x5eu + 4u * i) & 0x7fffffffu;

			if (!off) {
				dt[i] = 0.0f;
				LDW(&B->t[i], c + 0x6au + 4u * i);
			} else
				LDW(&B->t[i], KEY(mod, off, idx)),
					LDW(&dt[i], KEY(mod, off, idx + 1u)),
					dt[i] = dt[i] - B->t[i];
			off = rd32(c + 0x76u + 4u * i);
			if (!off) {
				ds[i] = 0.0f;
				LDW(&B->s[i], c + 0x82u + 4u * i);
			} else
				LDW(&B->s[i], KEY(mod, off, idx)),
					LDW(&ds[i], KEY(mod, off, idx + 1u)),
					ds[i] = ds[i] - B->s[i];
		}
		for (uint32_t i = 0; i < 3u; ++i)
			B->t[i] = frac * dt[i] + B->t[i],
			B->s[i] = frac * ds[i] + B->s[i];
		result = 1;
	}
	if (eno == 0)
		B->s[0] = B->s[1] = B->s[2] = 1.0f;
	return result;

additive_rotation:
	/*
	 * the identity on layers 1-4, nothing more on 5 and 6 (the components
	 * before the marked one written)
	 */
	if (layer >= 5)
		return 0;
	B->q[0] = B->q[1] = B->q[2] = 0.0f;
	B->q[3] = 1.0f;
	B->t[0] = B->t[1] = B->t[2] = 0.0f;
	B->s[0] = B->s[1] = B->s[2] = 1.0f;
	return 0;
}

/* CalcElement f_10019ee0 (PS2 0x14f010) */
static void calc_element(struct kzf_ctx *f, uint32_t mod, int32_t layer,
			 uint32_t ch, uint32_t eno, const struct kzf_frame *fr,
			 float w, union kzf_ent *buf, uint8_t *bst,
			 uint32_t bbase)
{
	uint32_t c = mod + ch * 84u, idx = fr->idx;
	float frac = fr->frac_c;
	float q1[4] = { 0.0f, 0.0f, 0.0f, 1.0f },
	      q2[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	union kzf_ent *B = ent_qts(f, buf, bst, bbase, eno);

	bst[eno] |= E_QTS_W;
	for (uint32_t i = 0; i < 4u; ++i) {
		uint32_t off = rd32(c + 0x3eu + 4u * i);

		if (off) {
			if ((int32_t)off < 0 && layer != 0)
				goto additive_rotation;
			off &= 0x7fffffffu;
		}
		if (!off) {
			LDW(&q2[i], c + 0x4eu + 4u * i);
			q1[i] = q2[i];
		} else
			LDW(&q2[i], KEY(mod, off, idx)),
				LDW(&q1[i], KEY(mod, off, idx + 1u));
	}
	{
		float r[4];

		lerp4(f, q2, q1, frac, r);
		lerp4(f, B->q, r, w, B->q);
	}
	float t0[3], s0[3], dt[3], ds[3];

	for (uint32_t i = 0; i < 3u; ++i) {
		uint32_t off = rd32(c + 0x5eu + 4u * i) & 0x7fffffffu;

		if (!off) {
			dt[i] = 0.0f;
			LDW(&t0[i], c + 0x6au + 4u * i);
		} else
			LDW(&t0[i], KEY(mod, off, idx)),
				LDW(&dt[i], KEY(mod, off, idx + 1u)),
				dt[i] = dt[i] - t0[i];
		off = rd32(c + 0x76u + 4u * i);
		if (!off) {
			ds[i] = 0.0f;
			LDW(&s0[i], c + 0x82u + 4u * i);
		} else
			LDW(&s0[i], KEY(mod, off, idx)),
				LDW(&ds[i], KEY(mod, off, idx + 1u)),
				ds[i] = ds[i] - s0[i];
	}
	for (int i = 0; i < 3; ++i) {
		t0[i] = frac * dt[i] + t0[i];
		s0[i] = frac * ds[i] + s0[i];
	}
	float om = 1.0f - w;

	for (int i = 0; i < 3; ++i)
		B->t[i] = om * B->t[i] + t0[i] * w;
	if (eno == 0)
		B->s[0] = B->s[1] = B->s[2] = 1.0f;
	else
		for (int i = 0; i < 3; ++i)
			B->s[i] = om * B->s[i] + s0[i] * w;
	return;

additive_rotation:
	if (layer >= 5)
		return;
	lerp4(f, B->q, q2, w, B->q);
	{
		float om2 = 1.0f - w, wz = w * 0.0f;

		for (int i = 0; i < 3; ++i)
			B->t[i] = om2 * B->t[i] + wz;
		if (eno == 0)
			B->s[0] = B->s[1] = B->s[2] = 1.0f;
		else
			for (int i = 0; i < 3; ++i)
				B->s[i] = om2 * B->s[i] + w;
	}
}

/* KzMOD::CalcMotionData f_10019a50 (PS2 0x14ead0) */
static void calc_motion_data(struct kzf_ctx *f, uint32_t mod, int32_t layer,
			     float frame, float w, union kzf_ent *buf,
			     uint8_t *bst, uint32_t bbase)
{
	if (w < 1e-4f) /* (the .rdata's 1e-4f: both floats) */
		return;
	int32_t n = (int16_t)rd16(mod + 0x32u);

	if (n < 0) {
		LEAVE(f, KZF_WHY_CHANNELS);
		return;
	}
	struct kzf_frame fr;

	fr.idx = (uint32_t)fist64_cw(f->cw | 0x0c00u, (double)frame);
	fr.frac_b = (float)((double)frame - (double)(uint64_t)fr.idx);
	fr.frac_c = (float)((double)frame - (double)(int32_t)fr.idx);
	uint32_t ch = mod + 0x3au;

	for (uint32_t i = 0; i < (uint32_t)n; ++i, ch += 0x54u) {
		uint32_t eno = rd32(ch);

		if (eno >= NB) {
			LEAVE(f, KZF_WHY_ELEMENT);
			return;
		}
		if (eno >= f->top)
			f->top = eno + 1u;
		uint8_t fl = flag_get(f, eno);

		if (!(fl & 0x80u) || (fl & 0x40u))
			continue;
		if ((fl & 0x3fu) == 0) {
			if (blend_element(f, mod, layer, i, eno, &fr, buf, bst,
					  bbase))
				flag_set(f, eno,
					 (uint8_t)(flag_get(f, eno) | 1u));
		} else if ((fl & 0x3fu) == 1)
			calc_element(f, mod, layer, i, eno, &fr, w, buf, bst,
				     bbase);
	}
}

/* KzMotionQue::CalcMotion f_1001ab60 (PS2 0x150690) */
static void que_calc(struct kzf_ctx *f, uint32_t q, int32_t layer,
		     union kzf_ent *buf, uint8_t *bst, uint32_t bbase,
		     uint32_t prev)
{
	float w = GF(q + 0x10u);

	if (!prev && layer >= 5)
		w = 1.0f;
	if (rd32(q + 0x34u) && kzpose_handle_ok(f->e, q + 0x34u)) {
		float frame = GF(q + 0x24u);
		uint32_t h = rd32(q + 0x34u);
		uint32_t mod = h ? rd32(h) : 0;

		calc_motion_data(f, mod, layer, frame, w, buf, bst, bbase);
	}
}

/* KzMotionQueList::CalcMotion f_1001b230 (PS2 0x151030) */
static void list_calc(struct kzf_ctx *f, uint32_t list, int32_t layer,
		      union kzf_ent *buf, uint8_t *bst, uint32_t bbase)
{
	float lw = 0.0f;
	uint32_t prev = 0;

	for (uint32_t q = rd32(list + 4u); q && !f->why; q = rd32(q + 4u)) {
		uint32_t next = rd32(q + 4u);

		if (!next || !(GF(next + 0x10u) == 1.0f))
			que_calc(f, q, layer, buf, bst, bbase, prev);
		if (layer != 0) {
			float w = GF(q + 0x10u);

			lw = (1.0f - w) * lw + GF(q + 0x1cu) * w;
		}
		prev = q;
	}
	f->w->lw[layer] = lw;
	f->w->lw_w |= (uint8_t)(1u << layer);
}

/*
 * KzMotionMan::CalcMotion f_1001a420 (PS2 0x2d3360): 0 when no list 0-4 has a
 * queue
 */
static int calc_motion(struct kzf_ctx *f, uint32_t mm)
{
	struct kzpose_fast_work *W = f->w;
	uint32_t n = f->n;

	for (uint32_t i = 0; i < n; ++i) {
		union kzf_ent *x = &W->a[i];

		x->q[0] = f->sq[0], x->q[1] = f->sq[1], x->q[2] = f->sq[2],
		x->q[3] = f->sq[3];
		x->t[0] = f->sz[0];
		x->t[1] = f->sz[1];
		x->t[2] = f->sz[2];
		/*
		 * (the .rdata's three 1.0f, checked at the start:
		 * host/kzpose.c)
		 */
		x->s[0] = x->s[1] = x->s[2] = 1.0f;
		W->ast[i] |= E_QTS | E_QTS_W;
	}
	uint32_t total = 0;

	for (int l = 4; l >= 0; --l)
		for (uint32_t q = rd32(mm + 0x14u * (uint32_t)l + 4u); q;
		     q = rd32(q + 4u))
			total++;
	if (!total)
		return 0;
	for (int l = 4; l >= 0; --l) {
		uint32_t list = mm + 0x14u * (uint32_t)l;

		if (!rd32(list + 4u))
			continue;
		list_calc(f, list, l, W->a, W->ast, f->e->work_a);
		if (f->why)
			return 0;
		for (uint32_t c = 0; c < n; ++c) {
			uint8_t v = flag_get(f, c);

			if (v & 0x3fu)
				flag_set(f, c, (uint8_t)(v | 0x40u));
		}
	}
	for (int l = 5; l < 7; ++l) {
		uint32_t list = mm + 0x14u * (uint32_t)l;

		if (!rd32(list + 4u))
			continue;
		for (uint32_t c = 0; c < n; ++c)
			flag_set(f, c, (uint8_t)(flag_get(f, c) & 0x80u));
		list_calc(f, list, l, W->b, W->bst, f->e->work_b);
		if (f->why)
			return 0;
		float wb = W->lw[l];

		for (uint32_t c = 0; c < n; ++c) {
			uint8_t v = flag_get(f, c);

			if (!(v & 0x80u) || !(v & 0x3fu))
				continue;
			union kzf_ent *a = A_QTS(f, c);
			union kzf_ent *b =
				ent_qts(f, W->b, W->bst, f->e->work_b, c);
			lerp4(f, a->q, b->q, wb, a->q);
			float s = 1.0f - wb;

			for (int j = 0; j < 3; ++j)
				a->t[j] = s * a->t[j] + wb * b->t[j];
			for (int j = 0; j < 3; ++j)
				a->s[j] = s * a->s[j] + wb * b->s[j];
			W->ast[c] |= E_QTS_W;
		}
	}
	return 1;
}

/*
 * the root's turn in f_10034620: about y by 3pi/2 (level 1's matrix, as floats)
 */
static const float *root_turn(void)
{
	static float M[16];
	static int made;

	if (!made) {
		double ang = (double)asf(0x4096cbe4u); /* 4.712389f */
		double s = sin(ang), c = cos(ang);
		float r[16] = { [0] = 1, [5] = 1, [10] = 1, [15] = 1 };

		r[0] = (float)c, r[2] = (float)-s, r[8] = (float)s,
		r[10] = (float)c;
		/*
		 * (identity x r: level 1's product in double of floats is r
		 * itself, each sum exact)
		 */
		memcpy(M, r, sizeof(M));
		made = 1;
	}
	return M;
}

/* f_10034620 (KzElem::GetMatrix's half, PS2 0x14dbc0 on VU0) */
static void local_transforms(struct kzf_ctx *f)
{
	uint32_t n = f->n, p = f->skd + 0x3au;

	for (uint32_t i = 0; i < n; ++i, p += 0x1eu) {
		float rest[7];

		for (uint32_t j = 0; j < 4u; ++j)
			LDW(&rest[j], p - 4u + 4u * j);
		for (uint32_t j = 0; j < 3u; ++j)
			LDW(&rest[4u + j], p + 0x0cu + 4u * j);
		union kzf_ent *A = &f->w->a[i]; /* (made by calc_motion) */

		quat_mul(A->q, rest, A->q);
		quat_normalize(f, A->q);
		A->t[0] = rest[4] + A->t[0];
		A->t[1] = rest[5] + A->t[1];
		A->t[2] = rest[6] + A->t[2];
		if (i == 0) {
			const float *M = root_turn();
			float v0 = A->t[0], v1 = A->t[1], v2 = A->t[2];

			for (int c = 0; c < 3; ++c) {
				float s = M[8 + c] * v2 + M[4 + c] * v1;

				s = s + v0 * M[c];
				A->t[c] = s + M[12 + c];
			}
		}
	}
}

/*
 * f_100347d0's passes (KzObject::CalcLocalWorldMatrix / GetElemWorldMatrix, PS2
 * 0x1528c0 / 0x1529d0)
 */
/*
 * an element's matrix from its parent's (passes 0 and 1): gs = parent's gs x
 * scale; the rotation's matrix; its translation x the parent's gs; x the
 * parent's matrix
 */
static void bone_make(struct kzf_ctx *f, uint32_t i, uint32_t par)
{
	union kzf_ent *P = A_GS(f, par);
	union kzf_ent *X = A_QTS(f, i); /* (its gs made here: not read) */

	X->gs[0] = P->gs[0] * X->s[0], X->gs[1] = P->gs[1] * X->s[1],
	X->gs[2] = P->gs[2] * X->s[2];
	f->w->ast[i] |= E_GS | E_GS_W;
	float L[16];

	quat_matrix(X->q, L);
	/*
	 * (P may be X: the gs just made, as level 1's second vec_mul reads it)
	 */
	L[12] = X->t[0] * P->gs[0], L[13] = X->t[1] * P->gs[1],
	L[14] = X->t[2] * P->gs[2];
	/*
	 * (an element its own parent: level 1 writes its local matrix over the
	 * parent's, then multiplies the two)
	 */
	const float *pm = par == i ? L : mat_get(f, par);

	mat_mul(mat_made(f, i), L, pm);
}

/* the parent byte of element i, inside the skeleton (else level 1's) */
static inline int parent(struct kzf_ctx *f, uint32_t i, uint32_t *par)
{
	uint32_t p = rd8(f->skd + 0x34u + i * 0x1eu);

	if (p >= f->n)
		return LEAVE(f, KZF_WHY_PARENT), 0;
	*par = p;
	return 1;
}

static void bones(struct kzf_ctx *f, const uint8_t *pb, int have_pairs)
{
	uint32_t n = f->n;
	int32_t lim = (int32_t)(n - 1u); /* (the limit 0: all; n 0 gives -1) */
	/* pass 0 */
	if (have_pairs)
		for (uint32_t j = 0; j < 2u; ++j) {
			uint8_t b = pb[2u + j];

			if (b == 0xffu)
				continue;
			done_set(f, b, 0);
			union kzf_ent *sb = A_QTS(f, b);
			union kzf_ent *sa = A_QTS(f, pb[j]);

			sa->s[0] = sa->s[0] * sb->s[0];
			sa->s[1] = sb->s[1] * sa->s[1];
			sa->s[2] = sb->s[2] * sa->s[2];
			f->w->ast[pb[j]] |= E_QTS_W;
		}
	int32_t i = 0;

	for (; i <= lim; ++i) {
		if (i == 0) {
			union kzf_ent *X = A_QTS(f, 0);

			X->gs[0] = X->s[0], X->gs[1] = X->s[1],
			X->gs[2] = X->s[2];
			f->w->ast[0] |= E_GS | E_GS_W;
			float L[16];

			quat_matrix(X->q, L);
			L[12] = X->t[0];
			L[13] = X->t[1];
			L[14] = X->t[2];
			mat_mul(mat_made(f, 0), L, f->w->world);
			continue;
		}
		uint32_t par;

		if (!parent(f, (uint32_t)i, &par))
			return;
		if (done_get(f, par))
			bone_make(f, (uint32_t)i, par);
		else
			done_set(f, (uint32_t)i, 0);
	}
	/*
	 * (i is n here: f_100347d0's clearing of done from i, when the limit
	 * stops short, does not happen)
	 */
	if (have_pairs) {
		/* pass 1 */
		for (uint32_t j = 0; j < 2u; ++j) {
			uint8_t b = pb[2u + j];

			if (b == 0xffu)
				continue;
			done_set(f, b, 1);
			const float *src = mat_get(f, pb[j]);

			if (pb[j] != b)
				memcpy(mat_made(f, b), src, 64);
			else
				f->w->mst[b] = 2;
		}
		for (i = 0; i <= lim; ++i) {
			if (i == 0 || done_get(f, (uint32_t)i))
				continue;
			uint32_t par;

			if (!parent(f, (uint32_t)i, &par))
				return;
			bone_make(f, (uint32_t)i, par);
			done_set(f, (uint32_t)i, 1);
		}
	}
	/*
	 * pass 2: the global scale, diag(gs) x the matrix (level 1's full
	 * product: the same for finite values)
	 */
	for (i = 0; i <= lim; ++i) {
		union kzf_ent *X;

		if (i == 0) {
			X = A_QTS(f, 0);
			X->gs[0] = X->s[0], X->gs[1] = X->s[1],
			X->gs[2] = X->s[2];
			f->w->ast[0] |= E_GS | E_GS_W;
		} else {
			uint32_t par;

			if (!parent(f, (uint32_t)i, &par))
				return;
			union kzf_ent *P = A_GS(f, par);

			X = A_QTS(f, (uint32_t)i);
			X->gs[0] = P->gs[0] * X->s[0],
			X->gs[1] = P->gs[1] * X->s[1],
			X->gs[2] = P->gs[2] * X->s[2];
			f->w->ast[i] |= E_GS | E_GS_W;
		}
		float *m = mat_get(f, (uint32_t)i);

		for (int c = 0; c < 4; ++c)
			m[c] *= X->gs[0], m[4 + c] *= X->gs[1],
				m[8 + c] *= X->gs[2];
		f->w->mst[i] = 2;
	}
}

/* the end: what level 1 would have written, written */
static int inside(uint32_t a, uint32_t lo, uint32_t n)
{
	return a - lo < n;
}

static int commit_ok(struct kzf_ctx *f)
{
	/*
	 * An element flag past the skeleton's (a channel's element there) is a
	 * byte of whatever follows the flags. Level 1 writes one (a blend's
	 * end, bit 0) during CalcMotion, before it reads the motions, the
	 * queues, the slots, the world matrix, the skeleton and the KzObject
	 * again; here it is written after: the call is level 1's (no recorded
	 * call has one). One only read is read here once, at its first use, and
	 * level 1 reads it each time: the same byte unless level 1 wrote it in
	 * between, which before and during CalcMotion it does only to the pose
	 * globals, the done array, the work arrays, the flags below the count
	 * and the KzObject's lists' weights: over one of those the call is
	 * level 1's too
	 */
	const struct kzpose_env *e = f->e;
	struct kzpose_fast_work *W = f->w;

	for (uint32_t i = f->n; i < NB; ++i) {
		if (!W->fst[i])
			continue;
		uint32_t a = f->flp + i;

		if (W->fst[i] == 2 || inside(a, f->obj, 0xc0u) ||
		    inside(a, e->work_a, NB * 0x34u) ||
		    inside(a, e->work_b, NB * 0x34u) ||
		    inside(a, e->done, NB * 4u) || inside(a, e->skd, 4u) ||
		    inside(a, e->count, 4u) || inside(a, e->mats, 4u) ||
		    inside(a, e->flags, 4u))
			return LEAVE(f, KZF_WHY_FLAGS), 0;
	}
	return 1;
}

/*
 * n words of host floats to the guest at a, in order (lwz, stwbrx: no
 * floating-point register), four at a time
 */
static inline void put_words(uint32_t a, const float *src, unsigned int n)
{
	unsigned int j = 0;

	for (; j + 4u <= n; j += 4u, a += 16u)
		STW(a, src + j), STW(a + 4u, src + j + 1u),
			STW(a + 8u, src + j + 2u), STW(a + 12u, src + j + 3u);
	for (; j < n; ++j, a += 4u)
		STW(a, src + j);
}

static void commit(struct kzf_ctx *f)
{
	const struct kzpose_env *e = f->e;
	struct kzpose_fast_work *W = f->w;

	wr32(e->skd, f->skd);
	wr32(e->count, f->n);
	wr32(e->mats, f->mats);
	wr32(e->flags, f->flp);
	uint32_t top = f->top;

	for (uint32_t i = 0; i < top; ++i) {
		if (W->fst[i] == 2)
			wr8(f->flp + i, W->fl[i]);
		if (W->dst[i] == 2)
			wr32(e->done + 4u * i, W->done[i]);
		uint8_t s = W->ast[i];
		uint32_t a = e->work_a + i * 0x34u;

		if (s & E_QTS_W)
			put_words(a, W->a[i].v, s & E_GS_W ? 13u : 10u);
		else if (s & E_GS_W)
			put_words(a + 0x28u, W->a[i].gs, 3u);
		if (W->bst[i] & E_QTS_W)
			put_words(e->work_b + i * 0x34u, W->b[i].v, 10u);
	}
	for (uint32_t l = 0; l < 7u; ++l)
		if (W->lw_w & (1u << l))
			STW(f->obj + 0x24u + 0x14u * l + 0x0cu, &W->lw[l]);
	for (uint32_t i = 0; i < f->n; ++i)
		if (W->mst[i] == 2)
			put_words(f->mats + (i << 6), W->m[i], 16u);
}

/* f_1002a140 after its head */
int kzpose_fast_steps(Guest *g, const struct kzpose_env *e,
		      struct kzpose_stats *st, struct kzpose_fast_work *W,
		      uint32_t obj, uint32_t world, uint32_t look,
		      uint32_t flags, uint32_t pairs, int have_pairs,
		      uint32_t esp0)
{
	struct kzf_ctx ff, *f = &ff;

	f->e = e, f->st = st, f->w = W, f->cw = g->fcw, f->why = 0,
	f->obj = obj, f->top = 0;
	uint32_t E = obj + 8u;
	int why = 0;
	uint32_t h = rd32(E + 4u);

	if (look)
		why = KZF_WHY_LOOK;
	else if (!h || !rd32(E + 8u) || !rd32(E + 0x14u))
		why = KZF_WHY_PREPARE;
	if (why)
		return st->fast_left[why]++, 0;
	f->skd = rd32(h);
	f->n = rd16(f->skd + 0x32u);
	f->mats = rd32(E + 0x0cu);
	f->flp = rd32(E + 0x14u);
	if (f->n > NB)
		return st->fast_left[KZF_WHY_BIG]++, 0;
	/* CalcMotion's preconditions (calc_motion_ok) */
	uint32_t mm = obj + 0x24u;

	if (!(rd8(e->static_init) & 1u))
		why = KZF_WHY_MOTION;
	for (uint32_t l = 0; l < 7u && !why; ++l)
		for (uint32_t q = rd32(mm + 0x14u * l + 4u); q;
		     q = rd32(q + 4u))
			if (rd32(rd32(q) + 0x38u) != e->que_calc) {
				why = KZF_WHY_MOTION;
				break;
			}
	/* the pairs: inside the skeleton (as int8s, level 1's indices) */
	uint8_t pb[4] = { 0xff, 0xff, 0xff, 0xff };

	if (!why && have_pairs) {
		for (uint32_t j = 0; j < 4u; ++j)
			pb[j] = rd8(pairs + j);
		for (uint32_t j = 0; j < 2u; ++j)
			if (pb[2u + j] != 0xffu &&
			    (pb[2u + j] >= f->n || pb[j] >= f->n ||
			     (pb[2u + j] & 0x80u) || (pb[j] & 0x80u)))
				why = KZF_WHY_PAIRS;
	}
	if (!why && f->n && world + 64u > f->mats &&
	    world < f->mats + f->n * 64u)
		why = KZF_WHY_ALIAS;
	if (why)
		return st->fast_left[why]++, 0;

	memset(W->ast, 0, sizeof(W->ast)), memset(W->bst, 0, sizeof(W->bst)),
		memset(W->mst, 0, sizeof(W->mst));
	memset(W->dst, 0, sizeof(W->dst)), memset(W->fst, 0, sizeof(W->fst)),
		W->lw_w = 0;
	f->top = f->n;
	for (uint32_t j = 0; j < 4u; ++j)
		LDW(&f->sq[j], e->static_quat + 4u * j);
	for (uint32_t j = 0; j < 3u; ++j)
		LDW(&f->sz[j], e->static_zero + 4u * j);
	for (uint32_t j = 0; j < 16u; ++j)
		LDW(&W->world[j], world + 4u * j);

	/* f_10034330 */
	for (uint32_t i = 0; i < f->n; ++i) {
		flag_set(f, i, (uint8_t)(rd8(f->flp + i) & 0x80u));
		done_set(f, i, 1);
	}
	/* KzMotionMan::CalcMotion */
	int r = calc_motion(f, mm);

	if (!f->why && !r && !(flags & 0x10u)) {
		if (!commit_ok(f))
			return st->fast_left[f->why]++, 0;
		commit(f);
		st->fast++;
		g->eax = 0;
		g->esp = esp0 + 0x18u;
		return 1;
	}
	if (!f->why)
		local_transforms(f);
	if (!f->why)
		bones(f, pb, have_pairs);
	if (f->why || !commit_ok(f))
		return st->fast_left[f->why]++, 0;
	commit(f);
	st->fast++;
	g->eax = ((f->n - 1u) & ~0xffu) | 1u; /* (pass 2's eax, the limit) */
	g->esp = esp0 + 0x18u;
	return 1;
}

/* (tests) the lerp and the normalise alone */
void kzpose_fast_unit(int what, const float *a, const float *b, float t,
		      float *out, struct kzpose_stats *st)
{
	struct kzf_ctx ff;

	memset(&ff, 0, sizeof(ff));
	ff.st = st;
	if (what == 0)
		lerp4(&ff, a, b, t, out);
	else {
		memcpy(out, a, 16);
		quat_normalize(&ff, out);
	}
}

/*
 * the tolerance measure (the dry check's FFXI_KZPOSE_DRY=2, kzpose-test --fast)
 */
/*
 * 2^(e - 24) for |x| in [2^(e-1), 2^e): the spacing of floats at x (below the
 * normal range, the subnormals')
 */
static double ulp_at(float x)
{
	float a = fabsf(x);

	if (!(a >= KZF_2M126))
		return KZF_2M149;
	int e;
	(void)frexpf(a, &e);
	return ldexp(1.0, e - 24);
}

void kzpose_tol_group(struct kzpose_tol *t, const uint32_t *game,
		      const uint32_t *mine, unsigned int n)
{
	float gmax = 0.0f;
	int nonfinite = 0, game_nf = 0, differ = 0;

	for (unsigned int i = 0; i < n; ++i) {
		float g = asf(game[i]), m = asf(mine[i]);

		if (!(fabsf(g) < KZF_2P64))
			game_nf = 1;
		if (!isfinite(g) || !isfinite(m))
			nonfinite = 1;
		else if (fabsf(g) > gmax)
			gmax = fabsf(g);
		if (game[i] != mine[i]) {
			differ = 1;
			t->diff++;
		}
	}
	t->words += n;
	t->groups++;
	if (!differ)
		return;
	if (nonfinite) {
		/*
		 * (a NaN or an infinity of level 2's own where the game's group
		 * is finite and under 2^64, far from the end of single
		 * precision's range, which the x87's wider exponent passes: no
		 * measure sees it, so counted)
		 */
		t->nonfinite++;
		if (!game_nf)
			t->nonfinite_new++;
		return;
	}
	double u = ulp_at(gmax);

	for (unsigned int i = 0; i < n; ++i) {
		float g = asf(game[i]), m = asf(mine[i]);
		double d = fabs((double)m - (double)g);

		if (d / u > t->max_gulp)
			t->max_gulp = d / u;
		if (d > t->max_abs)
			t->max_abs = d;
		if (fabsf(g) >= gmax * KZF_2M10 && game[i] != mine[i]) {
			uint32_t q = ulps(g, m);

			if (q > t->max_ulp)
				t->max_ulp = q;
		}
	}
}

void kzpose_tol_mats(struct kzpose_tol *t, const uint32_t *game,
		     const uint32_t *mine, unsigned int nmats)
{
	float rmax[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	for (unsigned int m = 0; m < nmats; ++m)
		for (unsigned int r = 0; r < 4u; ++r) {
			kzpose_tol_group(t, game + 16u * m + 4u * r,
					 mine + 16u * m + 4u * r, 4);
			for (unsigned int c = 0; c < 4u; ++c) {
				float g = asf(game[16u * m + 4u * r + c]);

				if (isfinite(g) && fabsf(g) > rmax[r])
					rmax[r] = fabsf(g);
			}
		}
	for (unsigned int m = 0; m < nmats; ++m)
		for (unsigned int r = 0; r < 4u; ++r) {
			double u = ulp_at(rmax[r]);

			for (unsigned int c = 0; c < 4u; ++c) {
				float g = asf(game[16u * m + 4u * r + c]),
				      x = asf(mine[16u * m + 4u * r + c]);
				if (!isfinite(g) || !isfinite(x))
					continue;
				double d = fabs((double)x - (double)g) / u;

				if (d > t->max_aulp)
					t->max_aulp = d;
			}
		}
}
