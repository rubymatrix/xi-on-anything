/*
 * The matrix leaves natively: the arithmetic of the game's 4x4 product
 * f_10027d10, its three turns f_10027b80 / f_10027bd0 / f_10027c20 and the
 * vector transform f_10028170, as the translation does it: each operation in
 * the x87's order (the first operand is the register, the second the memory
 * operand: which NaN comes through when two meet), a float stored where the
 * game stores one. "double" is the x87 register, a float read from guest memory
 * (fld dword) exact in it.
 *
 * Every product here is of two floats, which is exact in a double. A fused
 * multiply-add rounds the same sum the separate add rounds, so the bits are
 * the same whether the compiler fuses or not. Included by host/mathfast.c and
 * tests/wii/mathfast_test.c. MATHFAST_MUTATE (the test only) compiles in
 * deliberate faults, chosen by mathfast_mut, to show that the test catches
 * them.
 */
#pragma once
#include <math.h>
#include <stdint.h>

#if defined(__SSE2__) || defined(_M_X64) || \
	(defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define MF_HAVE_SSE2 1
#endif

#if defined(_MSC_VER)
#define MF_INLINE __forceinline
#define MF_ALWAYS
#else
#define MF_INLINE inline
#define MF_ALWAYS __attribute__((always_inline))
#endif

#if defined(MATHFAST_MUTATE)
extern int mathfast_mut;
#endif

/* The test's deliberate fault n is on (never outside the test). */
static MF_INLINE MF_ALWAYS int mf_mut(int n)
{
#if defined(MATHFAST_MUTATE)
	return mathfast_mut == n;
#else
	(void)n;
	return 0;
#endif
}

/*
 * f_10027d10, column c of T = A x B (rows of A times B's column b0..b3), the
 * sum of each element in the game's order; the whole T is made before any is
 * stored, as the game makes it in its frame and copies it over A afterwards (so
 * A and B may overlap)
 */
static MF_INLINE MF_ALWAYS void mf_mul_col(const double *A, double b0,
					   double b1, double b2, double b3,
					   float *T, int c)
{
	if (mf_mut(1))
		T[c] = (float)(((A[0] * b0 + A[1] * b1) + b2 * A[2]) +
			       b3 * A[3]); /* (row 0's sum in another order) */
	else
		T[c] = (float)(((b2 * A[2] + A[1] * b1) + A[0] * b0) +
			       b3 * A[3]);
	if (mf_mut(5))
		T[4 + c] = (float)(((double)(float)(A[5] * b1 + b2 * A[6]) +
				    A[4] * b0) +
				   b3 * A[7]); /* (a float in the sum) */
	else
		T[4 + c] = (float)(((A[5] * b1 + b2 * A[6]) + A[4] * b0) +
				   b3 * A[7]);
	T[8 + c] = (float)(((b2 * A[10] + A[8] * b0) + A[11] * b3) + b1 * A[9]);
	T[12 + c] =
		(float)(((A[12] * b0 + A[15] * b3) + b2 * A[14]) + A[13] * b1);
}

/* T = A x B for B in host memory */
static MF_INLINE MF_ALWAYS void mf_mul(const double *A, const double *B,
				       float *T)
{
	mf_mul_col(A, B[0], B[4], B[8], B[12], T, 0);
	mf_mul_col(A, B[1], B[5], B[9], B[13], T, 1);
	mf_mul_col(A, B[2], B[6], B[10], B[14], T, 2);
	mf_mul_col(A, B[3], B[7], B[11], B[15], T, 3);
}

/*
 * the turn's matrix R (f_100279b0's identity with the cosine and sine at the
 * axis's places), as floats made of the double sin and cos of the angle (fsin,
 * fcos on the float angle widened); axis 0 x (f_10027b80), 1 y (f_10027bd0), 2
 * z (f_10027c20)
 */
static MF_INLINE MF_ALWAYS void mf_turn_matrix(int axis, float angle, double *R)
{
	double a = (double)angle;
	double s = sin(a), c = cos(a);
	float cf = (float)c, sf = (float)s, nsf = (float)(-s);

	if (mf_mut(2))
		nsf = sf; /* (-sin's sign lost) */
#pragma GCC unroll 16
	for (int i = 0; i < 16; ++i)
		R[i] = 0.0;
	if (mf_mut(4))
		R[3] = -0.0; /* (the identity's zero with a sign) */
	R[0] = R[5] = R[10] = R[15] = 1.0;
	switch (axis) {
	case 0:
		R[5] = cf, R[6] = sf, R[9] = nsf, R[10] = cf;
		break;
	case 1:
		R[0] = cf, R[2] = nsf, R[8] = sf, R[10] = cf;
		break;
	default:
		R[0] = cf, R[1] = sf, R[4] = nsf, R[5] = cf;
		break;
	}
}

/*
 * f_10028170, element j of out = v x M: M[12+j] v3, then M[4+j] v1, and the
 * other two in the x87's order (j = 0: M[8] v2 then v0 M[0]; the others M[j] v0
 * then M[8+j] v2); the float is stored by the caller
 */
static MF_INLINE MF_ALWAYS double mf_xform_elem(int j, const double *M,
						const double *v)
{
	switch (j) {
	case 0:
		return (((M[12] * v[3] + M[4] * v[1]) + M[8] * v[2]) +
			v[0] * M[0]);
	case 1:
		return (((M[13] * v[3] + M[5] * v[1]) + M[1] * v[0]) +
			M[9] * v[2]);
	case 2:
		return (((M[14] * v[3] + M[6] * v[1]) + M[2] * v[0]) +
			M[10] * v[2]);
	default:
		return (((M[15] * v[3] + M[7] * v[1]) + M[3] * v[0]) +
			M[11] * v[2]);
	}
}

/*
 * Single-precision counterparts for 24-bit x87 precision control (fcw PC = 00).
 * Every multiply and add rounds to float in the same order as the translation
 * (caller disables FP contraction so no FMA changes rounding).
 */
static MF_INLINE MF_ALWAYS void mf_mul_f32(const float *A, const float *B,
					   float *T)
{
#if defined(MF_HAVE_SSE2) && !defined(MATHFAST_MUTATE)
	__m128 b0 = _mm_loadu_ps(B);
	__m128 b1 = _mm_loadu_ps(B + 4);
	__m128 b2 = _mm_loadu_ps(B + 8);
	__m128 b3 = _mm_loadu_ps(B + 12);
	__m128 r0 = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(_mm_mul_ps(b2, _mm_set1_ps(A[2])),
				      _mm_mul_ps(_mm_set1_ps(A[1]), b1)),
			   _mm_mul_ps(_mm_set1_ps(A[0]), b0)),
		_mm_mul_ps(b3, _mm_set1_ps(A[3])));
	__m128 r1 = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(A[5]), b1),
				      _mm_mul_ps(b2, _mm_set1_ps(A[6]))),
			   _mm_mul_ps(_mm_set1_ps(A[4]), b0)),
		_mm_mul_ps(b3, _mm_set1_ps(A[7])));
	__m128 r2 = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(_mm_mul_ps(b2, _mm_set1_ps(A[10])),
				      _mm_mul_ps(_mm_set1_ps(A[8]), b0)),
			   _mm_mul_ps(_mm_set1_ps(A[11]), b3)),
		_mm_mul_ps(b1, _mm_set1_ps(A[9])));
	__m128 r3 = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(A[12]), b0),
				      _mm_mul_ps(_mm_set1_ps(A[15]), b3)),
			   _mm_mul_ps(b2, _mm_set1_ps(A[14]))),
		_mm_mul_ps(_mm_set1_ps(A[13]), b1));

	_mm_storeu_ps(T, r0);
	_mm_storeu_ps(T + 4, r1);
	_mm_storeu_ps(T + 8, r2);
	_mm_storeu_ps(T + 12, r3);
#else
	for (int c = 0; c < 4; ++c) {
		float b0 = B[c], b1 = B[4 + c], b2 = B[8 + c], b3 = B[12 + c];

		if (mf_mut(1))
			T[c] = (((A[0] * b0 + A[1] * b1) + b2 * A[2]) +
				b3 * A[3]);
		else
			T[c] = (((b2 * A[2] + A[1] * b1) + A[0] * b0) +
				b3 * A[3]);
		T[4 + c] = (((A[5] * b1 + b2 * A[6]) + A[4] * b0) + b3 * A[7]);
		T[8 + c] =
			(((b2 * A[10] + A[8] * b0) + A[11] * b3) + b1 * A[9]);
		T[12 + c] =
			(((A[12] * b0 + A[15] * b3) + b2 * A[14]) + A[13] * b1);
	}
#endif
}

static MF_INLINE MF_ALWAYS void mf_turn_matrix_f32(int axis, float angle,
						   float *R)
{
	double a = (double)angle;
	double s = sin(a), c = cos(a);
	float cf = (float)c, sf = (float)s, nsf = (float)(-s);

	if (mf_mut(2))
		nsf = sf;
	for (int i = 0; i < 16; ++i)
		R[i] = 0.0f;
	if (mf_mut(4))
		R[3] = -0.0f;
	R[0] = R[5] = R[10] = R[15] = 1.0f;
	switch (axis) {
	case 0:
		R[5] = cf, R[6] = sf, R[9] = nsf, R[10] = cf;
		break;
	case 1:
		R[0] = cf, R[2] = nsf, R[8] = sf, R[10] = cf;
		break;
	default:
		R[0] = cf, R[1] = sf, R[4] = nsf, R[5] = cf;
		break;
	}
}

static MF_INLINE MF_ALWAYS float mf_xform_elem_f32(int j, const float *M,
						   const float *v)
{
	switch (j) {
	case 0:
		return (((M[12] * v[3] + M[4] * v[1]) + M[8] * v[2]) +
			v[0] * M[0]);
	case 1:
		return (((M[13] * v[3] + M[5] * v[1]) + M[1] * v[0]) +
			M[9] * v[2]);
	case 2:
		return (((M[14] * v[3] + M[6] * v[1]) + M[2] * v[0]) +
			M[10] * v[2]);
	default:
		return (((M[15] * v[3] + M[7] * v[1]) + M[3] * v[0]) +
			M[11] * v[2]);
	}
}

static MF_INLINE MF_ALWAYS void mf_xform_f32(const float *M, const float *v,
					     float *out)
{
#if defined(MF_HAVE_SSE2) && !defined(MATHFAST_MUTATE)
	__m128 m0 = _mm_loadu_ps(M);
	__m128 m1 = _mm_loadu_ps(M + 4);
	__m128 m2 = _mm_loadu_ps(M + 8);
	__m128 m3 = _mm_loadu_ps(M + 12);
	__m128 p3 = _mm_mul_ps(m3, _mm_set1_ps(v[3]));
	__m128 p1 = _mm_mul_ps(m1, _mm_set1_ps(v[1]));
	__m128 p0 = _mm_mul_ps(m0, _mm_set1_ps(v[0]));
	__m128 p2 = _mm_mul_ps(m2, _mm_set1_ps(v[2]));
	__m128 s = _mm_add_ps(p3, p1);
	__m128 o = _mm_add_ps(_mm_add_ps(s, p0), p2);

	_mm_storeu_ps(out, o);
	out[0] = ((_mm_cvtss_f32(s) + _mm_cvtss_f32(p2)) + (v[0] * M[0]));
#else
	out[0] = mf_xform_elem_f32(0, M, v);
	out[1] = mf_xform_elem_f32(1, M, v);
	out[2] = mf_xform_elem_f32(2, M, v);
	out[3] = mf_xform_elem_f32(3, M, v);
#endif
}
