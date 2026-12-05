/*
 * FFXiMain's two-bone skinning loop in C. recomp/native_loops.py finds it by
 * its bytes, and the translation calls this just before the loop
 * (0x1002f277-0x1002f79b in the 2025-12-26 build, inside f_1002efe0).
 *
 * For each vertex i of a model (ecx: 14 floats, 0x38 bytes, pointing at its
 * sixth), two bone matrices from the game's matrix table give its position and
 * normal. The bones come by an index pair, remapped through the model's table
 * when its flag 0x80 is set. Position uses the 4-vectors at floats 0, 2, 4, 6
 * and 1, 3, 5, 7 through the first and second matrix. Normal uses 8, 10, 12 and
 * 9, 11, 13 through their 3x3 parts. Each goes to its own array. With the
 * model's flag 1, a second vertex list (also a 0x38-byte stride, beside the
 * first) goes through a second pair of bones.
 *
 * The x87 code multiplies float inputs and sums them in a fixed order. At 53-
 * or 64-bit precision each product is exact in double and only the stores round
 * to float. At 24-bit precision every product and sum rounds to float, so
 * single-precision SIMD without FMA matches the x87 bit for bit. The registers
 * and stack temporaries the code after the loop sees are the loop's last. The
 * flags are those of its last `cmp eax, edx` (equal), which nothing reads.
 *
 * FFXI_SKIN_CHECK=1: the results go to a buffer, the translated loop runs, and
 * rt_skin_two_bone_check (at the loop's exit) compares them with what it wrote,
 * logging the first differences.
 */
#ifndef RT_NATIVE_SKIN_H
#define RT_NATIVE_SKIN_H

#include <stdlib.h>
#if defined(__AVX__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) && !defined(__BIG_ENDIAN__)
#include <arm_neon.h>
#endif

typedef struct RtSkinOut {
	int ok;
	uint32_t eax, ecx, edx, ebx, ebp, esi;
} RtSkinOut;

extern int rt_native_check; /* runtime.c: FFXI_SKIN_CHECK, -1 until read */
void rt_log(const char *fmt, ...);

/* check mode: what the native loop computed, to compare at the loop's exit */
typedef struct RtSkinPending {
	int on;
	uint32_t out[4],
		n; /* the arrays (out3, out4 only with the second list) and the vertices */
	int second;
	float *v; /* n * 12 floats: out1, out2, out3, out4 (3 each) per vertex */
	size_t cap;
} RtSkinPending;
/* (a function's static: a header's static variable would be one more unused one in every file including it) */
RT_INLINE RtSkinPending *rt_skin_pend(void)
{
	static RtSkinPending p;
	return &p;
}

#if defined(__SSE2__)
/*
 * Prevent FMA contraction on 24-bit paths where each x87 multiply rounds to
 * float before the addition.
 */
RT_INLINE __m128 rt_skin_mul_ps(__m128 a, __m128 b)
{
	__m128 p = _mm_mul_ps(a, b);
#if defined(__GNUC__) || defined(__clang__)
	__asm__("" : "+x"(p));
#endif
	return p;
}

RT_INLINE void rt_skin_store3_ps(unsigned char *gb, uint32_t out, float *cv,
				 __m128 v)
{
	float tmp[4];

	_mm_storeu_ps(tmp, v);
	if (cv) {
		cv[0] = tmp[0];
		cv[1] = tmp[1];
		cv[2] = tmp[2];
	} else {
		memcpy(GUEST_PTR_B(gb, out), tmp, 12);
	}
}

RT_INLINE void rt_skin_first_f32(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];
	const float *ma = (const float *)GUEST_PTR_B(gb, mt + b1 * 4u);
	const float *mb = (const float *)GUEST_PTR_B(gb, mt + b2 * 4u);
	__m128 a0 = _mm_loadu_ps(ma), a1 = _mm_loadu_ps(ma + 4);
	__m128 a2 = _mm_loadu_ps(ma + 8), a3 = _mm_loadu_ps(ma + 12);
	__m128 b0 = _mm_loadu_ps(mb), b1v = _mm_loadu_ps(mb + 4);
	__m128 b2v = _mm_loadu_ps(mb + 8), b3 = _mm_loadu_ps(mb + 12);

	memcpy(v, GUEST_PTR_B(gb, ecx - 0x14u), sizeof(v));
	__m128 s = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(b3, _mm_set1_ps(v[7])),
				      rt_skin_mul_ps(b1v, _mm_set1_ps(v[3]))),
			   rt_skin_mul_ps(b0, _mm_set1_ps(v[1]))),
		rt_skin_mul_ps(b2v, _mm_set1_ps(v[5])));
	__m128 r = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(a3, _mm_set1_ps(v[6])),
				      rt_skin_mul_ps(a2, _mm_set1_ps(v[4]))),
			   rt_skin_mul_ps(a1, _mm_set1_ps(v[2]))),
		rt_skin_mul_ps(a0, _mm_set1_ps(v[0])));
	__m128 u =
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(b2v, _mm_set1_ps(v[13])),
				      rt_skin_mul_ps(b1v, _mm_set1_ps(v[11]))),
			   rt_skin_mul_ps(b0, _mm_set1_ps(v[9])));
	__m128 q =
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(a2, _mm_set1_ps(v[12])),
				      rt_skin_mul_ps(a1, _mm_set1_ps(v[10]))),
			   rt_skin_mul_ps(a0, _mm_set1_ps(v[8])));
	rt_skin_store3_ps(gb, out1, cv ? cv : NULL, _mm_add_ps(s, r));
	rt_skin_store3_ps(gb, out2, cv ? cv + 3 : NULL, _mm_add_ps(u, q));
	*t4c = rdf32_b(gb, mt + b2 * 4u + 0x08u);
	*t50 = rdf32_b(gb, mt + b2 * 4u + 0x18u);
	*t54 = rdf32_b(gb, mt + b2 * 4u + 0x28u);
}

RT_INLINE void rt_skin_second_f32(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];
	const float *mc = (const float *)GUEST_PTR_B(gb, mt + esi * 4u);
	const float *md = (const float *)GUEST_PTR_B(gb, mt + ebp * 4u);
	__m128 c0 = _mm_loadu_ps(mc), c1 = _mm_loadu_ps(mc + 4);
	__m128 c2 = _mm_loadu_ps(mc + 8), c3 = _mm_loadu_ps(mc + 12);
	__m128 d0 = _mm_loadu_ps(md), d1 = _mm_loadu_ps(md + 4);
	__m128 d2 = _mm_loadu_ps(md + 8), d3 = _mm_loadu_ps(md + 12);

	memcpy(p, GUEST_PTR_B(gb, pv), sizeof(p));
	__m128 x = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(c0, _mm_set1_ps(p[0])),
				      rt_skin_mul_ps(c1, _mm_set1_ps(p[2]))),
			   rt_skin_mul_ps(c3, _mm_set1_ps(p[6]))),
		rt_skin_mul_ps(c2, _mm_set1_ps(p[4])));
	__m128 y = _mm_add_ps(
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(d0, _mm_set1_ps(p[1])),
				      rt_skin_mul_ps(d1, _mm_set1_ps(p[3]))),
			   rt_skin_mul_ps(d3, _mm_set1_ps(p[7]))),
		rt_skin_mul_ps(d2, _mm_set1_ps(p[5])));
	__m128 z =
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(d0, _mm_set1_ps(p[9])),
				      rt_skin_mul_ps(d2, _mm_set1_ps(p[13]))),
			   rt_skin_mul_ps(d1, _mm_set1_ps(p[11])));
	__m128 ww =
		_mm_add_ps(_mm_add_ps(rt_skin_mul_ps(c0, _mm_set1_ps(p[8])),
				      rt_skin_mul_ps(c2, _mm_set1_ps(p[12]))),
			   rt_skin_mul_ps(c1, _mm_set1_ps(p[10])));
	rt_skin_store3_ps(gb, out3, cv ? cv + 6 : NULL, _mm_add_ps(x, y));
	rt_skin_store3_ps(gb, out4, cv ? cv + 9 : NULL, _mm_add_ps(z, ww));
	*t5c = rdf32_b(gb, mt + ebp * 4u + 0x08u);
	*t60 = rdf32_b(gb, mt + ebp * 4u + 0x18u);
	*t64 = rdf32_b(gb, mt + ebp * 4u + 0x28u);
}

#if defined(__AVX__)
RT_INLINE __m256d rt_skin_fma_pd(__m256d a, __m256d b, __m256d acc)
{
#if defined(__FMA__)
	return _mm256_fmadd_pd(a, b, acc);
#else
	return _mm256_add_pd(acc, _mm256_mul_pd(a, b));
#endif
}

RT_INLINE void rt_skin_first_f64(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];
	const float *ma = (const float *)GUEST_PTR_B(gb, mt + b1 * 4u);
	const float *mb = (const float *)GUEST_PTR_B(gb, mt + b2 * 4u);
	__m256d a0 = _mm256_cvtps_pd(_mm_loadu_ps(ma));
	__m256d a1 = _mm256_cvtps_pd(_mm_loadu_ps(ma + 4));
	__m256d a2 = _mm256_cvtps_pd(_mm_loadu_ps(ma + 8));
	__m256d a3 = _mm256_cvtps_pd(_mm_loadu_ps(ma + 12));
	__m256d b0 = _mm256_cvtps_pd(_mm_loadu_ps(mb));
	__m256d b1v = _mm256_cvtps_pd(_mm_loadu_ps(mb + 4));
	__m256d b2v = _mm256_cvtps_pd(_mm_loadu_ps(mb + 8));
	__m256d b3 = _mm256_cvtps_pd(_mm_loadu_ps(mb + 12));

	memcpy(v, GUEST_PTR_B(gb, ecx - 0x14u), sizeof(v));
	__m256d s = _mm256_mul_pd(b3, _mm256_set1_pd(v[7]));
	s = rt_skin_fma_pd(b1v, _mm256_set1_pd(v[3]), s);
	s = rt_skin_fma_pd(b0, _mm256_set1_pd(v[1]), s);
	s = rt_skin_fma_pd(b2v, _mm256_set1_pd(v[5]), s);
	__m256d r = _mm256_mul_pd(a3, _mm256_set1_pd(v[6]));
	r = rt_skin_fma_pd(a2, _mm256_set1_pd(v[4]), r);
	r = rt_skin_fma_pd(a1, _mm256_set1_pd(v[2]), r);
	r = rt_skin_fma_pd(a0, _mm256_set1_pd(v[0]), r);
	__m256d u = _mm256_mul_pd(b2v, _mm256_set1_pd(v[13]));
	u = rt_skin_fma_pd(b1v, _mm256_set1_pd(v[11]), u);
	u = rt_skin_fma_pd(b0, _mm256_set1_pd(v[9]), u);
	__m256d q = _mm256_mul_pd(a2, _mm256_set1_pd(v[12]));
	q = rt_skin_fma_pd(a1, _mm256_set1_pd(v[10]), q);
	q = rt_skin_fma_pd(a0, _mm256_set1_pd(v[8]), q);
	rt_skin_store3_ps(gb, out1, cv ? cv : NULL,
			  _mm256_cvtpd_ps(_mm256_add_pd(s, r)));
	rt_skin_store3_ps(gb, out2, cv ? cv + 3 : NULL,
			  _mm256_cvtpd_ps(_mm256_add_pd(u, q)));
	*t4c = rdf32_b(gb, mt + b2 * 4u + 0x08u);
	*t50 = rdf32_b(gb, mt + b2 * 4u + 0x18u);
	*t54 = rdf32_b(gb, mt + b2 * 4u + 0x28u);
}

RT_INLINE void rt_skin_second_f64(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];
	const float *mc = (const float *)GUEST_PTR_B(gb, mt + esi * 4u);
	const float *md = (const float *)GUEST_PTR_B(gb, mt + ebp * 4u);
	__m256d c0 = _mm256_cvtps_pd(_mm_loadu_ps(mc));
	__m256d c1 = _mm256_cvtps_pd(_mm_loadu_ps(mc + 4));
	__m256d c2 = _mm256_cvtps_pd(_mm_loadu_ps(mc + 8));
	__m256d c3 = _mm256_cvtps_pd(_mm_loadu_ps(mc + 12));
	__m256d d0 = _mm256_cvtps_pd(_mm_loadu_ps(md));
	__m256d d1 = _mm256_cvtps_pd(_mm_loadu_ps(md + 4));
	__m256d d2 = _mm256_cvtps_pd(_mm_loadu_ps(md + 8));
	__m256d d3 = _mm256_cvtps_pd(_mm_loadu_ps(md + 12));

	memcpy(p, GUEST_PTR_B(gb, pv), sizeof(p));
	__m256d x = _mm256_mul_pd(c0, _mm256_set1_pd(p[0]));
	x = rt_skin_fma_pd(c1, _mm256_set1_pd(p[2]), x);
	x = rt_skin_fma_pd(c3, _mm256_set1_pd(p[6]), x);
	x = rt_skin_fma_pd(c2, _mm256_set1_pd(p[4]), x);
	__m256d y = _mm256_mul_pd(d0, _mm256_set1_pd(p[1]));
	y = rt_skin_fma_pd(d1, _mm256_set1_pd(p[3]), y);
	y = rt_skin_fma_pd(d3, _mm256_set1_pd(p[7]), y);
	y = rt_skin_fma_pd(d2, _mm256_set1_pd(p[5]), y);
	__m256d z = _mm256_mul_pd(d0, _mm256_set1_pd(p[9]));
	z = rt_skin_fma_pd(d2, _mm256_set1_pd(p[13]), z);
	z = rt_skin_fma_pd(d1, _mm256_set1_pd(p[11]), z);
	__m256d ww = _mm256_mul_pd(c0, _mm256_set1_pd(p[8]));
	ww = rt_skin_fma_pd(c2, _mm256_set1_pd(p[12]), ww);
	ww = rt_skin_fma_pd(c1, _mm256_set1_pd(p[10]), ww);
	rt_skin_store3_ps(gb, out3, cv ? cv + 6 : NULL,
			  _mm256_cvtpd_ps(_mm256_add_pd(x, y)));
	rt_skin_store3_ps(gb, out4, cv ? cv + 9 : NULL,
			  _mm256_cvtpd_ps(_mm256_add_pd(z, ww)));
	*t5c = rdf32_b(gb, mt + ebp * 4u + 0x08u);
	*t60 = rdf32_b(gb, mt + ebp * 4u + 0x18u);
	*t64 = rdf32_b(gb, mt + ebp * 4u + 0x28u);
}
#else
RT_INLINE __m128d rt_skin_fma_pd2(__m128d a, __m128d b, __m128d acc)
{
#if defined(__FMA__)
	return _mm_fmadd_pd(a, b, acc);
#else
	return _mm_add_pd(acc, _mm_mul_pd(a, b));
#endif
}

RT_INLINE void rt_skin_load_mat_pd2(const float *m, __m128d lo[4],
				    __m128d hi[4])
{
	for (int r = 0; r < 4; ++r) {
		__m128 f = _mm_loadu_ps(m + 4 * r);

		lo[r] = _mm_cvtps_pd(f);
		hi[r] = _mm_cvtps_pd(_mm_movehl_ps(f, f));
	}
}

RT_INLINE __m128 rt_skin_pack_pd2(__m128d lo, __m128d hi)
{
	return _mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi));
}

RT_INLINE void rt_skin_first_f64(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];
	__m128d al[4], ah[4], bl[4], bh[4];

	rt_skin_load_mat_pd2((const float *)GUEST_PTR_B(gb, mt + b1 * 4u), al,
			     ah);
	rt_skin_load_mat_pd2((const float *)GUEST_PTR_B(gb, mt + b2 * 4u), bl,
			     bh);
	memcpy(v, GUEST_PTR_B(gb, ecx - 0x14u), sizeof(v));

	__m128d sl = _mm_mul_pd(bl[3], _mm_set1_pd(v[7]));
	__m128d sh = _mm_mul_pd(bh[3], _mm_set1_pd(v[7]));
	sl = rt_skin_fma_pd2(bl[1], _mm_set1_pd(v[3]), sl);
	sh = rt_skin_fma_pd2(bh[1], _mm_set1_pd(v[3]), sh);
	sl = rt_skin_fma_pd2(bl[0], _mm_set1_pd(v[1]), sl);
	sh = rt_skin_fma_pd2(bh[0], _mm_set1_pd(v[1]), sh);
	sl = rt_skin_fma_pd2(bl[2], _mm_set1_pd(v[5]), sl);
	sh = rt_skin_fma_pd2(bh[2], _mm_set1_pd(v[5]), sh);

	__m128d rl = _mm_mul_pd(al[3], _mm_set1_pd(v[6]));
	__m128d rh = _mm_mul_pd(ah[3], _mm_set1_pd(v[6]));
	rl = rt_skin_fma_pd2(al[2], _mm_set1_pd(v[4]), rl);
	rh = rt_skin_fma_pd2(ah[2], _mm_set1_pd(v[4]), rh);
	rl = rt_skin_fma_pd2(al[1], _mm_set1_pd(v[2]), rl);
	rh = rt_skin_fma_pd2(ah[1], _mm_set1_pd(v[2]), rh);
	rl = rt_skin_fma_pd2(al[0], _mm_set1_pd(v[0]), rl);
	rh = rt_skin_fma_pd2(ah[0], _mm_set1_pd(v[0]), rh);

	__m128d ul = _mm_mul_pd(bl[2], _mm_set1_pd(v[13]));
	__m128d uh = _mm_mul_pd(bh[2], _mm_set1_pd(v[13]));
	ul = rt_skin_fma_pd2(bl[1], _mm_set1_pd(v[11]), ul);
	uh = rt_skin_fma_pd2(bh[1], _mm_set1_pd(v[11]), uh);
	ul = rt_skin_fma_pd2(bl[0], _mm_set1_pd(v[9]), ul);
	uh = rt_skin_fma_pd2(bh[0], _mm_set1_pd(v[9]), uh);

	__m128d ql = _mm_mul_pd(al[2], _mm_set1_pd(v[12]));
	__m128d qh = _mm_mul_pd(ah[2], _mm_set1_pd(v[12]));
	ql = rt_skin_fma_pd2(al[1], _mm_set1_pd(v[10]), ql);
	qh = rt_skin_fma_pd2(ah[1], _mm_set1_pd(v[10]), qh);
	ql = rt_skin_fma_pd2(al[0], _mm_set1_pd(v[8]), ql);
	qh = rt_skin_fma_pd2(ah[0], _mm_set1_pd(v[8]), qh);

	rt_skin_store3_ps(gb, out1, cv ? cv : NULL,
			  rt_skin_pack_pd2(_mm_add_pd(sl, rl),
					   _mm_add_pd(sh, rh)));
	rt_skin_store3_ps(gb, out2, cv ? cv + 3 : NULL,
			  rt_skin_pack_pd2(_mm_add_pd(ul, ql),
					   _mm_add_pd(uh, qh)));
	*t4c = rdf32_b(gb, mt + b2 * 4u + 0x08u);
	*t50 = rdf32_b(gb, mt + b2 * 4u + 0x18u);
	*t54 = rdf32_b(gb, mt + b2 * 4u + 0x28u);
}

RT_INLINE void rt_skin_second_f64(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];
	__m128d cl[4], ch[4], dl[4], dh[4];

	rt_skin_load_mat_pd2((const float *)GUEST_PTR_B(gb, mt + esi * 4u), cl,
			     ch);
	rt_skin_load_mat_pd2((const float *)GUEST_PTR_B(gb, mt + ebp * 4u), dl,
			     dh);
	memcpy(p, GUEST_PTR_B(gb, pv), sizeof(p));

	__m128d xl = _mm_mul_pd(cl[0], _mm_set1_pd(p[0]));
	__m128d xh = _mm_mul_pd(ch[0], _mm_set1_pd(p[0]));
	xl = rt_skin_fma_pd2(cl[1], _mm_set1_pd(p[2]), xl);
	xh = rt_skin_fma_pd2(ch[1], _mm_set1_pd(p[2]), xh);
	xl = rt_skin_fma_pd2(cl[3], _mm_set1_pd(p[6]), xl);
	xh = rt_skin_fma_pd2(ch[3], _mm_set1_pd(p[6]), xh);
	xl = rt_skin_fma_pd2(cl[2], _mm_set1_pd(p[4]), xl);
	xh = rt_skin_fma_pd2(ch[2], _mm_set1_pd(p[4]), xh);

	__m128d yl = _mm_mul_pd(dl[0], _mm_set1_pd(p[1]));
	__m128d yh = _mm_mul_pd(dh[0], _mm_set1_pd(p[1]));
	yl = rt_skin_fma_pd2(dl[1], _mm_set1_pd(p[3]), yl);
	yh = rt_skin_fma_pd2(dh[1], _mm_set1_pd(p[3]), yh);
	yl = rt_skin_fma_pd2(dl[3], _mm_set1_pd(p[7]), yl);
	yh = rt_skin_fma_pd2(dh[3], _mm_set1_pd(p[7]), yh);
	yl = rt_skin_fma_pd2(dl[2], _mm_set1_pd(p[5]), yl);
	yh = rt_skin_fma_pd2(dh[2], _mm_set1_pd(p[5]), yh);

	__m128d zl = _mm_mul_pd(dl[0], _mm_set1_pd(p[9]));
	__m128d zh = _mm_mul_pd(dh[0], _mm_set1_pd(p[9]));
	zl = rt_skin_fma_pd2(dl[2], _mm_set1_pd(p[13]), zl);
	zh = rt_skin_fma_pd2(dh[2], _mm_set1_pd(p[13]), zh);
	zl = rt_skin_fma_pd2(dl[1], _mm_set1_pd(p[11]), zl);
	zh = rt_skin_fma_pd2(dh[1], _mm_set1_pd(p[11]), zh);

	__m128d wl = _mm_mul_pd(cl[0], _mm_set1_pd(p[8]));
	__m128d wh = _mm_mul_pd(ch[0], _mm_set1_pd(p[8]));
	wl = rt_skin_fma_pd2(cl[2], _mm_set1_pd(p[12]), wl);
	wh = rt_skin_fma_pd2(ch[2], _mm_set1_pd(p[12]), wh);
	wl = rt_skin_fma_pd2(cl[1], _mm_set1_pd(p[10]), wl);
	wh = rt_skin_fma_pd2(ch[1], _mm_set1_pd(p[10]), wh);

	rt_skin_store3_ps(gb, out3, cv ? cv + 6 : NULL,
			  rt_skin_pack_pd2(_mm_add_pd(xl, yl),
					   _mm_add_pd(xh, yh)));
	rt_skin_store3_ps(gb, out4, cv ? cv + 9 : NULL,
			  rt_skin_pack_pd2(_mm_add_pd(zl, wl),
					   _mm_add_pd(zh, wh)));
	*t5c = rdf32_b(gb, mt + ebp * 4u + 0x08u);
	*t60 = rdf32_b(gb, mt + ebp * 4u + 0x18u);
	*t64 = rdf32_b(gb, mt + ebp * 4u + 0x28u);
}
#endif
#elif defined(__aarch64__) && !defined(__BIG_ENDIAN__)
RT_INLINE float32x4_t rt_skin_mul_f32x4(float32x4_t a, float b)
{
	float32x4_t p = vmulq_n_f32(a, b);
#if defined(__GNUC__) || defined(__clang__)
	__asm__("" : "+w"(p));
#endif
	return p;
}

RT_INLINE void rt_skin_store3_f32x4(unsigned char *gb, uint32_t out, float *cv,
				    float32x4_t v)
{
	float tmp[4];

	vst1q_f32(tmp, v);
	if (cv) {
		cv[0] = tmp[0];
		cv[1] = tmp[1];
		cv[2] = tmp[2];
	} else {
		memcpy(GUEST_PTR_B(gb, out), tmp, 12);
	}
}

RT_INLINE void rt_skin_first_f32(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];
	const float *ma = (const float *)GUEST_PTR_B(gb, mt + b1 * 4u);
	const float *mb = (const float *)GUEST_PTR_B(gb, mt + b2 * 4u);
	float32x4_t a0 = vld1q_f32(ma), a1 = vld1q_f32(ma + 4);
	float32x4_t a2 = vld1q_f32(ma + 8), a3 = vld1q_f32(ma + 12);
	float32x4_t b0 = vld1q_f32(mb), b1v = vld1q_f32(mb + 4);
	float32x4_t b2v = vld1q_f32(mb + 8), b3 = vld1q_f32(mb + 12);

	memcpy(v, GUEST_PTR_B(gb, ecx - 0x14u), sizeof(v));
	float32x4_t s =
		vaddq_f32(vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(b3, v[7]),
					      rt_skin_mul_f32x4(b1v, v[3])),
				    rt_skin_mul_f32x4(b0, v[1])),
			  rt_skin_mul_f32x4(b2v, v[5]));
	float32x4_t r =
		vaddq_f32(vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(a3, v[6]),
					      rt_skin_mul_f32x4(a2, v[4])),
				    rt_skin_mul_f32x4(a1, v[2])),
			  rt_skin_mul_f32x4(a0, v[0]));
	float32x4_t u = vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(b2v, v[13]),
					    rt_skin_mul_f32x4(b1v, v[11])),
				  rt_skin_mul_f32x4(b0, v[9]));
	float32x4_t q = vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(a2, v[12]),
					    rt_skin_mul_f32x4(a1, v[10])),
				  rt_skin_mul_f32x4(a0, v[8]));
	rt_skin_store3_f32x4(gb, out1, cv ? cv : NULL, vaddq_f32(s, r));
	rt_skin_store3_f32x4(gb, out2, cv ? cv + 3 : NULL, vaddq_f32(u, q));
	*t4c = rdf32_b(gb, mt + b2 * 4u + 0x08u);
	*t50 = rdf32_b(gb, mt + b2 * 4u + 0x18u);
	*t54 = rdf32_b(gb, mt + b2 * 4u + 0x28u);
}

RT_INLINE void rt_skin_second_f32(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];
	const float *mc = (const float *)GUEST_PTR_B(gb, mt + esi * 4u);
	const float *md = (const float *)GUEST_PTR_B(gb, mt + ebp * 4u);
	float32x4_t c0 = vld1q_f32(mc), c1 = vld1q_f32(mc + 4);
	float32x4_t c2 = vld1q_f32(mc + 8), c3 = vld1q_f32(mc + 12);
	float32x4_t d0 = vld1q_f32(md), d1 = vld1q_f32(md + 4);
	float32x4_t d2 = vld1q_f32(md + 8), d3 = vld1q_f32(md + 12);

	memcpy(p, GUEST_PTR_B(gb, pv), sizeof(p));
	float32x4_t x =
		vaddq_f32(vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(c0, p[0]),
					      rt_skin_mul_f32x4(c1, p[2])),
				    rt_skin_mul_f32x4(c3, p[6])),
			  rt_skin_mul_f32x4(c2, p[4]));
	float32x4_t y =
		vaddq_f32(vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(d0, p[1]),
					      rt_skin_mul_f32x4(d1, p[3])),
				    rt_skin_mul_f32x4(d3, p[7])),
			  rt_skin_mul_f32x4(d2, p[5]));
	float32x4_t z = vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(d0, p[9]),
					    rt_skin_mul_f32x4(d2, p[13])),
				  rt_skin_mul_f32x4(d1, p[11]));
	float32x4_t ww = vaddq_f32(vaddq_f32(rt_skin_mul_f32x4(c0, p[8]),
					     rt_skin_mul_f32x4(c2, p[12])),
				   rt_skin_mul_f32x4(c1, p[10]));
	rt_skin_store3_f32x4(gb, out3, cv ? cv + 6 : NULL, vaddq_f32(x, y));
	rt_skin_store3_f32x4(gb, out4, cv ? cv + 9 : NULL, vaddq_f32(z, ww));
	*t5c = rdf32_b(gb, mt + ebp * 4u + 0x08u);
	*t60 = rdf32_b(gb, mt + ebp * 4u + 0x18u);
	*t64 = rdf32_b(gb, mt + ebp * 4u + 0x28u);
}

RT_INLINE void rt_skin_load_mat_f64x2(const float *m, float64x2_t lo[4],
				      float64x2_t hi[4])
{
	for (int r = 0; r < 4; ++r) {
		float32x4_t f = vld1q_f32(m + 4 * r);

		lo[r] = vcvt_f64_f32(vget_low_f32(f));
		hi[r] = vcvt_high_f64_f32(f);
	}
}

RT_INLINE float32x4_t rt_skin_pack_f64x2(float64x2_t lo, float64x2_t hi)
{
	return vcvt_high_f32_f64(vcvt_f32_f64(lo), hi);
}

RT_INLINE void rt_skin_first_f64(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];
	float64x2_t al[4], ah[4], bl[4], bh[4];

	rt_skin_load_mat_f64x2((const float *)GUEST_PTR_B(gb, mt + b1 * 4u), al,
			       ah);
	rt_skin_load_mat_f64x2((const float *)GUEST_PTR_B(gb, mt + b2 * 4u), bl,
			       bh);
	memcpy(v, GUEST_PTR_B(gb, ecx - 0x14u), sizeof(v));

	float64x2_t sl = vmulq_n_f64(bl[3], v[7]),
		    sh = vmulq_n_f64(bh[3], v[7]);
	sl = vfmaq_n_f64(sl, bl[1], v[3]), sh = vfmaq_n_f64(sh, bh[1], v[3]);
	sl = vfmaq_n_f64(sl, bl[0], v[1]), sh = vfmaq_n_f64(sh, bh[0], v[1]);
	sl = vfmaq_n_f64(sl, bl[2], v[5]), sh = vfmaq_n_f64(sh, bh[2], v[5]);

	float64x2_t rl = vmulq_n_f64(al[3], v[6]),
		    rh = vmulq_n_f64(ah[3], v[6]);
	rl = vfmaq_n_f64(rl, al[2], v[4]), rh = vfmaq_n_f64(rh, ah[2], v[4]);
	rl = vfmaq_n_f64(rl, al[1], v[2]), rh = vfmaq_n_f64(rh, ah[1], v[2]);
	rl = vfmaq_n_f64(rl, al[0], v[0]), rh = vfmaq_n_f64(rh, ah[0], v[0]);

	float64x2_t ul = vmulq_n_f64(bl[2], v[13]),
		    uh = vmulq_n_f64(bh[2], v[13]);
	ul = vfmaq_n_f64(ul, bl[1], v[11]), uh = vfmaq_n_f64(uh, bh[1], v[11]);
	ul = vfmaq_n_f64(ul, bl[0], v[9]), uh = vfmaq_n_f64(uh, bh[0], v[9]);

	float64x2_t ql = vmulq_n_f64(al[2], v[12]),
		    qh = vmulq_n_f64(ah[2], v[12]);
	ql = vfmaq_n_f64(ql, al[1], v[10]), qh = vfmaq_n_f64(qh, ah[1], v[10]);
	ql = vfmaq_n_f64(ql, al[0], v[8]), qh = vfmaq_n_f64(qh, ah[0], v[8]);

	rt_skin_store3_f32x4(gb, out1, cv ? cv : NULL,
			     rt_skin_pack_f64x2(vaddq_f64(sl, rl),
						vaddq_f64(sh, rh)));
	rt_skin_store3_f32x4(gb, out2, cv ? cv + 3 : NULL,
			     rt_skin_pack_f64x2(vaddq_f64(ul, ql),
						vaddq_f64(uh, qh)));
	*t4c = rdf32_b(gb, mt + b2 * 4u + 0x08u);
	*t50 = rdf32_b(gb, mt + b2 * 4u + 0x18u);
	*t54 = rdf32_b(gb, mt + b2 * 4u + 0x28u);
}

RT_INLINE void rt_skin_second_f64(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];
	float64x2_t cl[4], ch[4], dl[4], dh[4];

	rt_skin_load_mat_f64x2((const float *)GUEST_PTR_B(gb, mt + esi * 4u),
			       cl, ch);
	rt_skin_load_mat_f64x2((const float *)GUEST_PTR_B(gb, mt + ebp * 4u),
			       dl, dh);
	memcpy(p, GUEST_PTR_B(gb, pv), sizeof(p));

	float64x2_t xl = vmulq_n_f64(cl[0], p[0]),
		    xh = vmulq_n_f64(ch[0], p[0]);
	xl = vfmaq_n_f64(xl, cl[1], p[2]), xh = vfmaq_n_f64(xh, ch[1], p[2]);
	xl = vfmaq_n_f64(xl, cl[3], p[6]), xh = vfmaq_n_f64(xh, ch[3], p[6]);
	xl = vfmaq_n_f64(xl, cl[2], p[4]), xh = vfmaq_n_f64(xh, ch[2], p[4]);

	float64x2_t yl = vmulq_n_f64(dl[0], p[1]),
		    yh = vmulq_n_f64(dh[0], p[1]);
	yl = vfmaq_n_f64(yl, dl[1], p[3]), yh = vfmaq_n_f64(yh, dh[1], p[3]);
	yl = vfmaq_n_f64(yl, dl[3], p[7]), yh = vfmaq_n_f64(yh, dh[3], p[7]);
	yl = vfmaq_n_f64(yl, dl[2], p[5]), yh = vfmaq_n_f64(yh, dh[2], p[5]);

	float64x2_t zl = vmulq_n_f64(dl[0], p[9]),
		    zh = vmulq_n_f64(dh[0], p[9]);
	zl = vfmaq_n_f64(zl, dl[2], p[13]), zh = vfmaq_n_f64(zh, dh[2], p[13]);
	zl = vfmaq_n_f64(zl, dl[1], p[11]), zh = vfmaq_n_f64(zh, dh[1], p[11]);

	float64x2_t wl = vmulq_n_f64(cl[0], p[8]),
		    wh = vmulq_n_f64(ch[0], p[8]);
	wl = vfmaq_n_f64(wl, cl[2], p[12]), wh = vfmaq_n_f64(wh, ch[2], p[12]);
	wl = vfmaq_n_f64(wl, cl[1], p[10]), wh = vfmaq_n_f64(wh, ch[1], p[10]);

	rt_skin_store3_f32x4(gb, out3, cv ? cv + 6 : NULL,
			     rt_skin_pack_f64x2(vaddq_f64(xl, yl),
						vaddq_f64(xh, yh)));
	rt_skin_store3_f32x4(gb, out4, cv ? cv + 9 : NULL,
			     rt_skin_pack_f64x2(vaddq_f64(zl, wl),
						vaddq_f64(zh, wh)));
	*t5c = rdf32_b(gb, mt + ebp * 4u + 0x08u);
	*t60 = rdf32_b(gb, mt + ebp * 4u + 0x18u);
	*t64 = rdf32_b(gb, mt + ebp * 4u + 0x28u);
}
#else
RT_INLINE float rt_skin_mul_f32(float a, float b)
{
	float p = a * b;
#if defined(__GNUC__) && (defined(__powerpc__) || defined(__PPC__))
	__asm__("" : "+f"(p));
#elif defined(__GNUC__)
	__asm__("" : "+m"(p));
#endif
	return p;
}

RT_INLINE void rt_skin_first_f32(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	float v[14];

	for (int k = 0; k < 14; ++k)
		v[k] = rdf32_b(gb, ecx - 0x14u + 4u * (uint32_t)k);
	for (uint32_t k = 0; k < 3; ++k) {
		uint32_t pa = mt + b1 * 4u + 4u * k, pb = mt + b2 * 4u + 4u * k;
		float a0 = rdf32_b(gb, pa), a1 = rdf32_b(gb, pa + 0x10u),
		      a2 = rdf32_b(gb, pa + 0x20u),
		      a3 = rdf32_b(gb, pa + 0x30u);
		float b0 = rdf32_b(gb, pb), b1f = rdf32_b(gb, pb + 0x10u),
		      b2f = rdf32_b(gb, pb + 0x20u),
		      b3 = rdf32_b(gb, pb + 0x30u);
		float s = ((rt_skin_mul_f32(b3, v[7]) +
			    rt_skin_mul_f32(b1f, v[3])) +
			   rt_skin_mul_f32(b0, v[1])) +
			  rt_skin_mul_f32(b2f, v[5]);
		float r = ((rt_skin_mul_f32(a3, v[6]) +
			    rt_skin_mul_f32(a2, v[4])) +
			   rt_skin_mul_f32(a1, v[2])) +
			  rt_skin_mul_f32(a0, v[0]);
		float u = (rt_skin_mul_f32(b2f, v[13]) +
			   rt_skin_mul_f32(b1f, v[11])) +
			  rt_skin_mul_f32(b0, v[9]);
		float q = (rt_skin_mul_f32(a2, v[12]) +
			   rt_skin_mul_f32(a1, v[10])) +
			  rt_skin_mul_f32(a0, v[8]);
		float pos = s + r, nrm = u + q;

		if (cv) {
			cv[k] = pos;
			cv[3 + k] = nrm;
		} else {
			wrf32_b(gb, out1 + 4u * k, pos);
			wrf32_b(gb, out2 + 4u * k, nrm);
		}
		*t4c = b0, *t50 = b1f, *t54 = b2f;
	}
}

RT_INLINE void rt_skin_second_f32(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	float p[14];

	for (int k = 0; k < 14; ++k)
		p[k] = rdf32_b(gb, pv + 4u * (uint32_t)k);
	for (uint32_t k = 0; k < 3; ++k) {
		uint32_t pc = mt + esi * 4u + 4u * k,
			 pd = mt + ebp * 4u + 4u * k;
		float c0 = rdf32_b(gb, pc), c1 = rdf32_b(gb, pc + 0x10u),
		      c2 = rdf32_b(gb, pc + 0x20u),
		      c3 = rdf32_b(gb, pc + 0x30u);
		float d0 = rdf32_b(gb, pd), d1 = rdf32_b(gb, pd + 0x10u),
		      d2 = rdf32_b(gb, pd + 0x20u),
		      d3 = rdf32_b(gb, pd + 0x30u);
		float x = ((rt_skin_mul_f32(c0, p[0]) +
			    rt_skin_mul_f32(c1, p[2])) +
			   rt_skin_mul_f32(c3, p[6])) +
			  rt_skin_mul_f32(c2, p[4]);
		float y = ((rt_skin_mul_f32(d0, p[1]) +
			    rt_skin_mul_f32(d1, p[3])) +
			   rt_skin_mul_f32(d3, p[7])) +
			  rt_skin_mul_f32(d2, p[5]);
		float z = (rt_skin_mul_f32(d0, p[9]) +
			   rt_skin_mul_f32(d2, p[13])) +
			  rt_skin_mul_f32(d1, p[11]);
		float ww = (rt_skin_mul_f32(c0, p[8]) +
			    rt_skin_mul_f32(c2, p[12])) +
			   rt_skin_mul_f32(c1, p[10]);
		float pos = x + y, nrm = z + ww;

		if (cv) {
			cv[6 + k] = pos;
			cv[9 + k] = nrm;
		} else {
			wrf32_b(gb, out3 + 4u * k, pos);
			wrf32_b(gb, out4 + 4u * k, nrm);
		}
		*t5c = d0, *t60 = d1, *t64 = d2;
	}
}

RT_INLINE void rt_skin_first_f64(unsigned char *gb, uint32_t ecx, uint32_t mt,
				 uint32_t b1, uint32_t b2, uint32_t out1,
				 uint32_t out2, float *cv, float *t4c,
				 float *t50, float *t54)
{
	double v[14];

	for (int k = 0; k < 14; ++k)
		v[k] = rdf32_b(gb, ecx - 0x14u + 4u * (uint32_t)k);
	for (uint32_t k = 0; k < 3; ++k) {
		uint32_t pa = mt + b1 * 4u + 4u * k, pb = mt + b2 * 4u + 4u * k;
		double a0 = rdf32_b(gb, pa), a1 = rdf32_b(gb, pa + 0x10u),
		       a2 = rdf32_b(gb, pa + 0x20u),
		       a3 = rdf32_b(gb, pa + 0x30u);
		float fb0 = rdf32_b(gb, pb), fb1 = rdf32_b(gb, pb + 0x10u),
		      fb2 = rdf32_b(gb, pb + 0x20u);
		double b0 = fb0, b1d = fb1, b2d = fb2,
		       b3 = rdf32_b(gb, pb + 0x30u);
		double s = ((b3 * v[7] + b1d * v[3]) + b0 * v[1]) + b2d * v[5];
		double r = ((a3 * v[6] + a2 * v[4]) + a1 * v[2]) + a0 * v[0];
		double u = (b2d * v[13] + b1d * v[11]) + b0 * v[9];
		double q = (a2 * v[12] + a1 * v[10]) + a0 * v[8];
		float p = (float)(s + r), nrm = (float)(u + q);

		if (cv) {
			cv[k] = p;
			cv[3 + k] = nrm;
		} else {
			wrf32_b(gb, out1 + 4u * k, p);
			wrf32_b(gb, out2 + 4u * k, nrm);
		}
		*t4c = fb0, *t50 = fb1, *t54 = fb2;
	}
}

RT_INLINE void rt_skin_second_f64(unsigned char *gb, uint32_t pv, uint32_t mt,
				  uint32_t esi, uint32_t ebp, uint32_t out3,
				  uint32_t out4, float *cv, float *t5c,
				  float *t60, float *t64)
{
	double p[14];

	for (int k = 0; k < 14; ++k)
		p[k] = rdf32_b(gb, pv + 4u * (uint32_t)k);
	for (uint32_t k = 0; k < 3; ++k) {
		uint32_t pc = mt + esi * 4u + 4u * k,
			 pd = mt + ebp * 4u + 4u * k;
		double c0 = rdf32_b(gb, pc), c1 = rdf32_b(gb, pc + 0x10u),
		       c2 = rdf32_b(gb, pc + 0x20u),
		       c3 = rdf32_b(gb, pc + 0x30u);
		float fd0 = rdf32_b(gb, pd), fd1 = rdf32_b(gb, pd + 0x10u),
		      fd2 = rdf32_b(gb, pd + 0x20u);
		double d0 = fd0, d1 = fd1, d2 = fd2,
		       d3 = rdf32_b(gb, pd + 0x30u);
		double x = ((c0 * p[0] + c1 * p[2]) + c3 * p[6]) + c2 * p[4];
		double y = ((d0 * p[1] + d1 * p[3]) + d3 * p[7]) + d2 * p[5];
		double z = (d0 * p[9] + d2 * p[13]) + d1 * p[11];
		double ww = (c0 * p[8] + c2 * p[12]) + c1 * p[10];
		float pos = (float)(x + y), nrm = (float)(z + ww);

		if (cv) {
			cv[6 + k] = pos;
			cv[9 + k] = nrm;
		} else {
			wrf32_b(gb, out3 + 4u * k, pos);
			wrf32_b(gb, out4 + 4u * k, nrm);
		}
		*t5c = fd0, *t60 = fd1, *t64 = fd2;
	}
}
#endif

RT_INLINE RtSkinOut rt_skin_two_bone(unsigned char *gb, uint32_t eax,
				     uint32_t ecx, uint32_t edx, uint32_t ebx,
				     uint32_t esp, uint32_t ebp, uint32_t esi,
				     unsigned cw, uint32_t a_mtx,
				     uint32_t a_idx, uint32_t a_cnt)
{
	RtSkinOut o = { 0 };
	(void)eax, (void)edx, (void)ebx;
	const int pc24 = ((cw >> 8) & 3u) == 0;
	if (rt_native_check < 0) {
		const char *e = getenv("FFXI_SKIN_CHECK");
		rt_native_check = e && *e && *e != '0';
	}
	const int check = rt_native_check;
	uint32_t i = rd32_b(gb, esp + 0x34u);
	const uint32_t n = rd16_b(gb, a_cnt);
	uint32_t out1 = rd32_b(gb, esp + 0x18u), out2 = rd32_b(gb, esp + 0x1Cu);
	uint32_t out3 = rd32_b(gb, esp + 0x28u), out4 = rd32_b(gb, esp + 0x20u);
	const uint32_t obj = rd32_b(gb, esp + 0x14u),
		       pairs = rd32_b(gb, esp + 0x30u);
	float *cv = NULL;
	if (check) {
		if ((int32_t)i >= (int32_t)n)
			return o;
		size_t need = (size_t)(n - i) * 12u;
		if (rt_skin_pend()->cap < need) {
			float *p = (float *)realloc(rt_skin_pend()->v,
						    need * sizeof(float));
			if (!p)
				return o;
			rt_skin_pend()->v = p, rt_skin_pend()->cap = need;
		}
		cv = rt_skin_pend()->v;
		rt_skin_pend()->out[0] = out1, rt_skin_pend()->out[1] = out2;
		rt_skin_pend()->out[2] = out3, rt_skin_pend()->out[3] = out4;
		rt_skin_pend()->n = n - i, rt_skin_pend()->second = 0;
	}
	uint32_t mt = 0, b1 = 0, b2 = 0;
	float t4c = 0, t50 = 0, t54 = 0;
	for (;;) {
		/* the bones: [esp+0x24] the first's offset, eax the second's (in floats * 4: a matrix is 16 floats) */
		uint16_t w = (uint16_t)(rd16_b(gb, obj + 0x32u) & 0x80u);
		uint32_t e0 = rd16_b(gb, pairs + i * 4u),
			 e1 = rd16_b(gb, pairs + i * 4u + 2u);
		if (!check)
			wr16_b(gb, esp + 0x12u, w), wr32_b(gb, esp + 0x38u, e0);
		if (w) {
			uint32_t remap = rd32_b(gb, obj + 0x3Cu);
			b1 = (uint32_t)rd16_b(gb, remap + (e0 & 0x7Fu) * 2u)
			     << 4;
			b2 = rd16_b(gb, remap + (e1 & 0x7Fu) * 2u);
			if (!check)
				wr32_b(gb, esp + 0x48u, e1);
		} else
			b1 = (e0 & 0x7Fu) << 4, b2 = e1 & 0x7Fu;
		if (!check)
			wr32_b(gb, esp + 0x24u, b1);
		edx = e1;
		b2 <<= 4;
		int second = rd8_b(gb, obj + 0x34u) & 1u;
		if (second) {
			if (w) {
				uint32_t remap = rd32_b(gb, obj + 0x3Cu);
				esi = (uint32_t)rd16_b(
					      gb,
					      remap + ((e0 >> 7) & 0x7Fu) * 2u)
				      << 4;
				ebp = (uint32_t)rd16_b(
					      gb,
					      remap + ((e1 >> 7) & 0x7Fu) * 2u)
				      << 4;
				edx = (e1 >> 7) & 0x7Fu;
			} else
				esi = (e0 >> 3) & 0x7F0u,
				edx = (e1 >> 3) & 0x7F0u, ebp = edx;
		}
		mt = rd32_b(gb, a_mtx);
		/* the first list: position to out1, normal to out2 */
		if (pc24)
			rt_skin_first_f32(gb, ecx, mt, b1, b2, out1, out2, cv,
					  &t4c, &t50, &t54);
		else
			rt_skin_first_f64(gb, ecx, mt, b1, b2, out1, out2, cv,
					  &t4c, &t50, &t54);
		out1 += 0xCu, out2 += 0xCu;
		if (second) {
			/* the second list: through esi's and ebp's bones, to out3 and out4 */
			uint32_t list =
				rd32_b(gb, rd32_b(gb, esp + 0x2Cu) + 0x76u);
			uint32_t pv = list +
				      (rd32_b(gb, a_idx) & 0xFFFFu) * 24u +
				      rd32_b(gb, esp + 0x3Cu) + ecx;
			float t5c = 0, t60 = 0, t64 = 0;

			if (pc24)
				rt_skin_second_f32(gb, pv, mt, esi, ebp, out3,
						   out4, cv, &t5c, &t60, &t64);
			else
				rt_skin_second_f64(gb, pv, mt, esi, ebp, out3,
						   out4, cv, &t5c, &t60, &t64);
			out3 += 0xCu, out4 += 0xCu;
			ebx = out3, eax = out4, edx = mt;
			if (!check)
				wrf32_b(gb, esp + 0x5Cu, t5c),
					wrf32_b(gb, esp + 0x60u, t60),
					wrf32_b(gb, esp + 0x64u, t64);
			if (cv)
				rt_skin_pend()->second = 1;
		} else
			ebx = out3;
		if (cv)
			cv += 12;
		++i;
		ecx += 0x38u;
		if ((int32_t)i >= (int32_t)n)
			break;
	}
	if (check) {
		rt_skin_pend()->on = 1;
		return o; /* the translated loop runs, and writes */
	}
	wrf32_b(gb, esp + 0x4Cu, t4c), wrf32_b(gb, esp + 0x50u, t50),
		wrf32_b(gb, esp + 0x54u, t54);
	wr32_b(gb, esp + 0x18u, out1), wr32_b(gb, esp + 0x1Cu, out2);
	wr32_b(gb, esp + 0x28u, out3), wr32_b(gb, esp + 0x20u, out4);
	wr32_b(gb, esp + 0x34u, i);
	o.ok = 1;
	o.eax = i, o.edx = n, o.ecx = ecx, o.ebx = ebx, o.ebp = ebp,
	o.esi = esi;
	return o;
}

/* check mode, at the loop's exit: the translated loop's results against the native one's */
RT_INLINE void rt_skin_two_bone_check(unsigned char *gb)
{
	if (!rt_skin_pend()->on)
		return;
	rt_skin_pend()->on = 0;
	static unsigned calls, bad_calls, said;
	static uint64_t values, bad_values;
	const float *cv = rt_skin_pend()->v;
	unsigned bad = 0;
	for (uint32_t i = 0; i < rt_skin_pend()->n; ++i, cv += 12)
		for (int s = 0; s < (rt_skin_pend()->second ? 4 : 2); ++s)
			for (int k = 0; k < 3; ++k) {
				float t = rdf32_b(gb, rt_skin_pend()->out[s] +
							      12u * i +
							      4u * (uint32_t)k),
				      nv = cv[3 * s + k];
				values++;
				if (memcmp(&t, &nv, 4)) {
					bad_values++, bad++;
					if (said < 8)
						said++, rt_log("[recomp] skin check: vertex %u array %d [%d]: translated %.9g, native %.9g\n",
							       i, s, k,
							       (double)t,
							       (double)nv);
				}
			}
	calls++;
	bad_calls += bad != 0;
	if ((calls & (calls - 1)) == 0 || (calls % 4096) == 0)
		rt_log("[recomp] skin check: %u loops, %u with a difference; %llu values, %llu different\n",
		       calls, bad_calls, (unsigned long long)values,
		       (unsigned long long)bad_values);
}

/* FFXiMain's point and direction transforms (0x10028040 and 0x100280d0 in 2025-12-26: m's 3x3 part times the vector,
 * plus m's fourth row for a point), called at 53 places, the skinning's second loop among them: translated inline at
 * each call (recomp/x86c.py, by their bytes) instead of a call that stores and reloads every register. The x87's
 * order, its rounding at the control word's precision (fr_cw), and its reads: each component's inputs are read just
 * before its store, so an output over the vector gives what the x87 code gives. */
RT_INLINE void rt_xform3(unsigned char *gb, unsigned cw, uint32_t m, uint32_t v,
			 uint32_t out, int point)
{
#if defined(__SSE2__)
	/*
	 * Vectorize when out does not overlap v or m. Overlapping writes must
	 * run component by component because x87 reads each input just before
	 * storing its component.
	 */
	if ((uint32_t)(out - v) >= 12u && (uint32_t)(v - out) >= 12u &&
	    (uint32_t)(out - m) >= 64u && (uint32_t)(m - out) >= 12u) {
		const float *mp = (const float *)GUEST_PTR_B(gb, m);
		float vx = rdf32_b(gb, v);
		float vy = rdf32_b(gb, v + 4u);
		float vz = rdf32_b(gb, v + 8u);

		if (((cw >> 8) & 3u) == 0u) {
			__m128 a =
				_mm_add_ps(rt_skin_mul_ps(_mm_loadu_ps(mp + 8),
							  _mm_set1_ps(vz)),
					   rt_skin_mul_ps(_mm_loadu_ps(mp + 4),
							  _mm_set1_ps(vy)));

			a = _mm_add_ps(a, rt_skin_mul_ps(_mm_set1_ps(vx),
							 _mm_loadu_ps(mp)));
			if (point)
				a = _mm_add_ps(a, _mm_loadu_ps(mp + 12));
			rt_skin_store3_ps(gb, out, NULL, a);
			return;
		}
#if defined(__AVX__)
		{
			__m256d a = _mm256_mul_pd(
				_mm256_cvtps_pd(_mm_loadu_ps(mp + 8)),
				_mm256_set1_pd(vz));

			a = rt_skin_fma_pd(
				_mm256_cvtps_pd(_mm_loadu_ps(mp + 4)),
				_mm256_set1_pd(vy), a);
			a = rt_skin_fma_pd(_mm256_set1_pd(vx),
					   _mm256_cvtps_pd(_mm_loadu_ps(mp)),
					   a);
			if (point)
				a = _mm256_add_pd(
					a,
					_mm256_cvtps_pd(_mm_loadu_ps(mp + 12)));
			rt_skin_store3_ps(gb, out, NULL, _mm256_cvtpd_ps(a));
			return;
		}
#else
		{
			__m128 f2 = _mm_loadu_ps(mp + 8);
			__m128 f1 = _mm_loadu_ps(mp + 4);
			__m128 f0 = _mm_loadu_ps(mp);
			__m128d lo =
				_mm_mul_pd(_mm_cvtps_pd(f2), _mm_set1_pd(vz));
			__m128d hi =
				_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(f2, f2)),
					   _mm_set1_pd(vz));

			lo = rt_skin_fma_pd2(_mm_cvtps_pd(f1), _mm_set1_pd(vy),
					     lo);
			hi = rt_skin_fma_pd2(
				_mm_cvtps_pd(_mm_movehl_ps(f1, f1)),
				_mm_set1_pd(vy), hi);
			lo = rt_skin_fma_pd2(_mm_set1_pd(vx), _mm_cvtps_pd(f0),
					     lo);
			hi = rt_skin_fma_pd2(
				_mm_set1_pd(vx),
				_mm_cvtps_pd(_mm_movehl_ps(f0, f0)), hi);
			if (point) {
				__m128 f3 = _mm_loadu_ps(mp + 12);

				lo = _mm_add_pd(lo, _mm_cvtps_pd(f3));
				hi = _mm_add_pd(hi, _mm_cvtps_pd(_mm_movehl_ps(
							    f3, f3)));
			}
			rt_skin_store3_ps(gb, out, NULL,
					  rt_skin_pack_pd2(lo, hi));
			return;
		}
#endif
	}
#endif
	for (uint32_t k = 0; k < 3; ++k) {
		double a = fr_cw(cw, (double)rdf32_b(gb, m + 0x20u + 4u * k) *
					     rdf32_b(gb, v + 8u));
		a = fr_cw(cw, a + fr_cw(cw, (double)rdf32_b(
						    gb, m + 0x10u + 4u * k) *
						    rdf32_b(gb, v + 4u)));
		a = fr_cw(cw, a + fr_cw(cw, (double)rdf32_b(gb, v) *
						    rdf32_b(gb, m + 4u * k)));
		if (point)
			a = fr_cw(cw, a + rdf32_b(gb, m + 0x30u + 4u * k));
		wrf32_b(gb, out + 4u * k, (float)a);
	}
}

/*
 * FFXiMain's 4x4 matrix products (recomp/x86c.py MAT_FNS), called inline: out =
 * l * r (rows of l times r), written once both are read, so out may alias
 * either. Each kind keeps the order its x87 code adds an element's four
 * products, its rounding, and its stores to float. At the x87's 53-bit
 * precision a product of two floats is exact in a double, so a fused
 * multiply-add rounds as the multiply and add do. The NEON version gives the
 * same bits.
 */
enum { RT_MAT_THIS_ARG, RT_MAT_ARG_THIS, RT_MAT_STDCALL };
void rt_mat_mul(unsigned char *gb, unsigned cw, uint32_t out, uint32_t l,
		uint32_t r, int kind); /* runtime.c */
void rt_mat_mul_c(unsigned char *gb, unsigned cw, uint32_t out, uint32_t l,
		  uint32_t r, int kind); /* (without NEON) */
RT_INLINE void rt_mat_copy(unsigned char *gb, uint32_t out, uint32_t in)
{
	for (uint32_t k = 0; k < 16; ++k) /* (in order: the two may overlap) */
		wr32_b(gb, out + 4u * k, rd32_b(gb, in + 4u * k));
}

#endif
