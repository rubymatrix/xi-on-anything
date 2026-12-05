/* Runtime for generated code: indirect-call dispatch, traps, CPU identification. */
#define RT_RUNTIME_IMPL
#include "runtime.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#elif defined(__AVX__)
#include <immintrin.h>
#elif defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

/* rt_table (table.c, generated): every translated function, sorted by guest address. */
int rt_index(uint32_t addr)
{
	unsigned lo = 0, hi = rt_table_count;
	while (lo < hi) {
		unsigned mid = (lo + hi) / 2;
		if (rt_table[mid].addr < addr)
			lo = mid + 1;
		else
			hi = mid;
	}
	return (lo < rt_table_count && rt_table[lo].addr == addr) ? (int)lo :
								    -1;
}

GuestFn rt_lookup(uint32_t addr)
{
	int i = rt_index(addr);
	return i >= 0 ? rt_table[i].fn : NULL;
}

RT_HOT_GLOBAL RtNativeHandler rt_native_fn;

void rt_set_native_handler(RtNativeHandler h)
{
	rt_native_fn = h;
}

uint32_t rt_reloc_delta;
int rt_native_check =
	-1; /* native_skin.h: FFXI_SKIN_CHECK, read at the first native loop */
uint32_t rt_image_lo, rt_image_hi;

/* native_skin.h: the order each row's four products are added in, by kind */
static const uint8_t mat_order[3][4][4] = {
	{ { 2, 1, 0, 3 },
	  { 1, 2, 0, 3 },
	  { 2, 0, 3, 1 },
	  { 0, 3, 2, 1 } }, /* this_arg */
	{ { 2, 1, 3, 0 },
	  { 0, 2, 3, 1 },
	  { 3, 2, 1, 0 },
	  { 3, 1, 2, 0 } }, /* arg_this */
	{ { 0, 1, 2, 3 },
	  { 0, 1, 2, 3 },
	  { 0, 1, 2, 3 },
	  { 0, 1, 2, 3 } }, /* stdcall: from 0.0 */
};

void rt_mat_mul_c(unsigned char *gb, unsigned cw, uint32_t out, uint32_t l,
		  uint32_t r, int kind)
{
	float m[16];
	for (uint32_t i = 0; i < 4; ++i)
		for (uint32_t j = 0; j < 4; ++j) {
			double s = 0.0;
			for (int k = 0; k < 4; ++k) {
				uint32_t e = mat_order[kind][i][k];
				double p = fr_cw(
					cw,
					(double)rdf32_b(gb,
							l + 16u * i + 4u * e) *
						rdf32_b(gb,
							r + 16u * e + 4u * j));
				s = k || kind == RT_MAT_STDCALL ?
					    fr_cw(cw, s + p) :
					    p;
			}
			m[4 * i + j] = (float)s;
		}
	for (uint32_t k = 0; k < 16; ++k)
		wrf32_b(gb, out + 4u * k, m[k]);
}

#if defined(__aarch64__)
/* (both halves of a row of r, times an element of l) */
#define MAT_FIRST(e) \
	lo = vmulq_n_f64(rl[e], m[e]), hi = vmulq_n_f64(rh[e], m[e])
#define MAT_ADD(e) \
	lo = vfmaq_n_f64(lo, rl[e], m[e]), hi = vfmaq_n_f64(hi, rh[e], m[e])
#define MAT_ZERO(e) lo = hi = vdupq_n_f64(0.0), MAT_ADD(e)
#define MAT_ROW(i, first, a, b, c, d)                               \
	do {                                                        \
		double m[4];                                        \
		for (uint32_t k = 0; k < 4; ++k)                    \
			m[k] = rdf32_b(gb, l + 16u * (i) + 4u * k); \
		first(a), MAT_ADD(b), MAT_ADD(c), MAT_ADD(d);       \
		res[i] = vcvt_high_f32_f64(vcvt_f32_f64(lo), hi);   \
	} while (0)
#elif defined(__SSE2__) || defined(_M_X64)
#if defined(__AVX__)
static inline __m256d avx_fma_pd(__m256d a, __m256d b, __m256d acc)
{
#if defined(__FMA__)
	return _mm256_fmadd_pd(a, b, acc);
#else
	return _mm256_add_pd(acc, _mm256_mul_pd(a, b));
#endif
}

static inline __m128 avx_mat_row(const unsigned char *gb, uint32_t row_addr,
				 const __m256d rv[4], int zero, int a, int b,
				 int c, int d)
{
	float lv[4];
	__m256d acc;

	memcpy(lv, gb + row_addr, sizeof(lv));
	if (zero)
		acc = avx_fma_pd(rv[a], _mm256_set1_pd((double)lv[a]),
				 _mm256_setzero_pd());
	else
		acc = _mm256_mul_pd(rv[a], _mm256_set1_pd((double)lv[a]));
	acc = avx_fma_pd(rv[b], _mm256_set1_pd((double)lv[b]), acc);
	acc = avx_fma_pd(rv[c], _mm256_set1_pd((double)lv[c]), acc);
	acc = avx_fma_pd(rv[d], _mm256_set1_pd((double)lv[d]), acc);
	return _mm256_cvtpd_ps(acc);
}
#else
#define SSE_FIRST(e)                           \
	do {                                   \
		lo = _mm_mul_pd(rl[e], sv[e]); \
		hi = _mm_mul_pd(rh[e], sv[e]); \
	} while (0)
#define SSE_ADD(e)                                             \
	do {                                                   \
		lo = _mm_add_pd(lo, _mm_mul_pd(rl[e], sv[e])); \
		hi = _mm_add_pd(hi, _mm_mul_pd(rh[e], sv[e])); \
	} while (0)
#define SSE_ZERO(e)                         \
	do {                                \
		lo = hi = _mm_setzero_pd(); \
		SSE_ADD(e);                 \
	} while (0)
#define SSE_ROW(i, first, a, b, c, d)                                       \
	do {                                                                \
		__m128 lv = _mm_loadu_ps(                                   \
			(const float *)(gb + (uint32_t)(l + 16u * (i))));   \
		__m128d ml = _mm_cvtps_pd(lv);                              \
		__m128d mh = _mm_cvtps_pd(_mm_movehl_ps(lv, lv));           \
		__m128d sv[4] = { _mm_unpacklo_pd(ml, ml),                  \
				  _mm_unpackhi_pd(ml, ml),                  \
				  _mm_unpacklo_pd(mh, mh),                  \
				  _mm_unpackhi_pd(mh, mh) };                \
		first(a);                                                   \
		SSE_ADD(b);                                                 \
		SSE_ADD(c);                                                 \
		SSE_ADD(d);                                                 \
		res[i] = _mm_movelh_ps(_mm_cvtpd_ps(lo), _mm_cvtpd_ps(hi)); \
	} while (0)
#endif
#if !defined(__FMA__) || defined(__GNUC__) || defined(__clang__)
/*
 * Prevent FMA contraction on the 24-bit path so each multiply rounds to float
 * before the add, matching x87 24-bit precision.
 */
static inline __m128 ssef_mul_ps(__m128 a, __m128 b)
{
	__m128 p = _mm_mul_ps(a, b);
#if defined(__GNUC__) || defined(__clang__)
	__asm__("" : "+x"(p));
#endif
	return p;
}

static inline __m128 ssef_splat(__m128 v, int e)
{
	switch (e) {
	case 0:
		return _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0));
	case 1:
		return _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1));
	case 2:
		return _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2));
	default:
		return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3));
	}
}

static inline __m128 ssef_mat_row(const unsigned char *gb, uint32_t row_addr,
				  const __m128 rf[4], int zero, int a, int b,
				  int c, int d)
{
	__m128 lv = _mm_loadu_ps((const float *)(gb + row_addr));
	__m128 acc = ssef_mul_ps(rf[a], ssef_splat(lv, a));

	if (zero)
		acc = _mm_add_ps(_mm_setzero_ps(), acc);
	acc = _mm_add_ps(acc, ssef_mul_ps(rf[b], ssef_splat(lv, b)));
	acc = _mm_add_ps(acc, ssef_mul_ps(rf[c], ssef_splat(lv, c)));
	acc = _mm_add_ps(acc, ssef_mul_ps(rf[d], ssef_splat(lv, d)));
	return acc;
}
#endif
#endif

void rt_mat_mul(unsigned char *gb, unsigned cw, uint32_t out, uint32_t l,
		uint32_t r, int kind)
{
#if defined(__aarch64__)
	if ((cw >> 8) & 3u) {
		float64x2_t rl[4], rh[4], lo, hi;
		float32x4_t res[4];
		for (uint32_t k = 0; k < 4; ++k) {
			float32x4_t v = vld1q_f32(
				(const float *)(gb + (uint32_t)(r + 16u * k)));
			rl[k] = vcvt_f64_f32(vget_low_f32(v)),
			rh[k] = vcvt_high_f64_f32(v);
		}
		if (kind == RT_MAT_THIS_ARG) {
			MAT_ROW(0, MAT_FIRST, 2, 1, 0, 3);
			MAT_ROW(1, MAT_FIRST, 1, 2, 0, 3);
			MAT_ROW(2, MAT_FIRST, 2, 0, 3, 1);
			MAT_ROW(3, MAT_FIRST, 0, 3, 2, 1);
		} else if (kind == RT_MAT_ARG_THIS) {
			MAT_ROW(0, MAT_FIRST, 2, 1, 3, 0);
			MAT_ROW(1, MAT_FIRST, 0, 2, 3, 1);
			MAT_ROW(2, MAT_FIRST, 3, 2, 1, 0);
			MAT_ROW(3, MAT_FIRST, 3, 1, 2, 0);
		} else {
			MAT_ROW(0, MAT_ZERO, 0, 1, 2, 3);
			MAT_ROW(1, MAT_ZERO, 0, 1, 2, 3);
			MAT_ROW(2, MAT_ZERO, 0, 1, 2, 3);
			MAT_ROW(3, MAT_ZERO, 0, 1, 2, 3);
		}
		for (uint32_t k = 0; k < 4; ++k)
			vst1q_f32((float *)(gb + (uint32_t)(out + 16u * k)),
				  res[k]);
		return;
	}
#elif defined(__SSE2__) || defined(_M_X64)
	if ((cw >> 8) & 3u) {
#if defined(__AVX__)
		__m256d rv[4];
		__m128 res[4];

		for (uint32_t k = 0; k < 4; ++k)
			rv[k] = _mm256_cvtps_pd(_mm_loadu_ps(
				(const float *)(gb + (uint32_t)(r + 16u * k))));
		if (kind == RT_MAT_THIS_ARG) {
			res[0] = avx_mat_row(gb, l + 0u, rv, 0, 2, 1, 0, 3);
			res[1] = avx_mat_row(gb, l + 16u, rv, 0, 1, 2, 0, 3);
			res[2] = avx_mat_row(gb, l + 32u, rv, 0, 2, 0, 3, 1);
			res[3] = avx_mat_row(gb, l + 48u, rv, 0, 0, 3, 2, 1);
		} else if (kind == RT_MAT_ARG_THIS) {
			res[0] = avx_mat_row(gb, l + 0u, rv, 0, 2, 1, 3, 0);
			res[1] = avx_mat_row(gb, l + 16u, rv, 0, 0, 2, 3, 1);
			res[2] = avx_mat_row(gb, l + 32u, rv, 0, 3, 2, 1, 0);
			res[3] = avx_mat_row(gb, l + 48u, rv, 0, 3, 1, 2, 0);
		} else {
			res[0] = avx_mat_row(gb, l + 0u, rv, 1, 0, 1, 2, 3);
			res[1] = avx_mat_row(gb, l + 16u, rv, 1, 0, 1, 2, 3);
			res[2] = avx_mat_row(gb, l + 32u, rv, 1, 0, 1, 2, 3);
			res[3] = avx_mat_row(gb, l + 48u, rv, 1, 0, 1, 2, 3);
		}
		for (uint32_t k = 0; k < 4; ++k)
			_mm_storeu_ps((float *)(gb + (uint32_t)(out + 16u * k)),
				      res[k]);
		return;
#else
		__m128d rl[4], rh[4], lo, hi;
		__m128 res[4];

		for (uint32_t k = 0; k < 4; ++k) {
			__m128 v = _mm_loadu_ps(
				(const float *)(gb + (uint32_t)(r + 16u * k)));

			rl[k] = _mm_cvtps_pd(v);
			rh[k] = _mm_cvtps_pd(_mm_movehl_ps(v, v));
		}
		if (kind == RT_MAT_THIS_ARG) {
			SSE_ROW(0, SSE_FIRST, 2, 1, 0, 3);
			SSE_ROW(1, SSE_FIRST, 1, 2, 0, 3);
			SSE_ROW(2, SSE_FIRST, 2, 0, 3, 1);
			SSE_ROW(3, SSE_FIRST, 0, 3, 2, 1);
		} else if (kind == RT_MAT_ARG_THIS) {
			SSE_ROW(0, SSE_FIRST, 2, 1, 3, 0);
			SSE_ROW(1, SSE_FIRST, 0, 2, 3, 1);
			SSE_ROW(2, SSE_FIRST, 3, 2, 1, 0);
			SSE_ROW(3, SSE_FIRST, 3, 1, 2, 0);
		} else {
			SSE_ROW(0, SSE_ZERO, 0, 1, 2, 3);
			SSE_ROW(1, SSE_ZERO, 0, 1, 2, 3);
			SSE_ROW(2, SSE_ZERO, 0, 1, 2, 3);
			SSE_ROW(3, SSE_ZERO, 0, 1, 2, 3);
		}
		for (uint32_t k = 0; k < 4; ++k)
			_mm_storeu_ps((float *)(gb + (uint32_t)(out + 16u * k)),
				      res[k]);
		return;
#endif
	}
#if !defined(__FMA__) || defined(__GNUC__) || defined(__clang__)
	{
		__m128 rf[4], res[4];

		for (uint32_t k = 0; k < 4; ++k)
			rf[k] = _mm_loadu_ps(
				(const float *)(gb + (uint32_t)(r + 16u * k)));
		if (kind == RT_MAT_THIS_ARG) {
			res[0] = ssef_mat_row(gb, l + 0u, rf, 0, 2, 1, 0, 3);
			res[1] = ssef_mat_row(gb, l + 16u, rf, 0, 1, 2, 0, 3);
			res[2] = ssef_mat_row(gb, l + 32u, rf, 0, 2, 0, 3, 1);
			res[3] = ssef_mat_row(gb, l + 48u, rf, 0, 0, 3, 2, 1);
		} else if (kind == RT_MAT_ARG_THIS) {
			res[0] = ssef_mat_row(gb, l + 0u, rf, 0, 2, 1, 3, 0);
			res[1] = ssef_mat_row(gb, l + 16u, rf, 0, 0, 2, 3, 1);
			res[2] = ssef_mat_row(gb, l + 32u, rf, 0, 3, 2, 1, 0);
			res[3] = ssef_mat_row(gb, l + 48u, rf, 0, 3, 1, 2, 0);
		} else {
			res[0] = ssef_mat_row(gb, l + 0u, rf, 1, 0, 1, 2, 3);
			res[1] = ssef_mat_row(gb, l + 16u, rf, 1, 0, 1, 2, 3);
			res[2] = ssef_mat_row(gb, l + 32u, rf, 1, 0, 1, 2, 3);
			res[3] = ssef_mat_row(gb, l + 48u, rf, 1, 0, 1, 2, 3);
		}
		for (uint32_t k = 0; k < 4; ++k)
			_mm_storeu_ps((float *)(gb + (uint32_t)(out + 16u * k)),
				      res[k]);
		return;
	}
#endif
#endif
	rt_mat_mul_c(gb, cw, out, l, r, kind);
}

#if !defined(RT_GUEST_WINDOW) || defined(FFXI_WII)
static volatile uint32_t g_lookup_gen =
	1; /* rt_lookup_any's cache: bumped when code is placed */

static void lookup_cache_clear(void)
{
	g_lookup_gen++;
}
#else
#if defined(_MSC_VER)
__declspec(align(64)) RT_HOT_GLOBAL struct rt_ic_set rt_ic_cache[RT_IC_SETS];
#else
RT_HOT_GLOBAL struct rt_ic_set rt_ic_cache[RT_IC_SETS]
	__attribute__((aligned(64)));
#endif

static void lookup_cache_clear(void)
{
	memset(rt_ic_cache, 0, sizeof(rt_ic_cache));
}
#endif

void rt_set_image(uint32_t runtime_base)
{
#ifdef FFXI_WII
	/*
	 * The Wii's translation has RD compiled as 0, so every address in it
	 * assumes the image sits at its own base.
	 */
	if (runtime_base != rt_image_base) {
		rt_log("[recomp] image at %08x, not its base %08x\n",
		       runtime_base, rt_image_base);
		exit(1);
	}
#endif
	lookup_cache_clear();
	rt_reloc_delta = runtime_base - rt_image_base;
	rt_image_lo = runtime_base;
	rt_image_hi = runtime_base + rt_image_size;
}

typedef struct AddedModule {
	const RtModule *m;
	uint32_t lo, hi;
} AddedModule;

static AddedModule g_modules[8];
static unsigned g_nmodules;

void rt_add_module(const RtModule *m, uint32_t runtime_base)
{
	if (g_nmodules < sizeof g_modules / sizeof g_modules[0]) {
		lookup_cache_clear();
		*m->delta = runtime_base - m->base;
		g_modules[g_nmodules].m = m;
		g_modules[g_nmodules].lo = runtime_base;
		g_modules[g_nmodules].hi = runtime_base + m->size;
		g_nmodules++;
	}
}

static GuestFn module_lookup(const RtModule *m, uint32_t addr)
{
	unsigned lo = 0, hi = m->count;
	while (lo < hi) {
		unsigned mid = (lo + hi) / 2;
		if (m->table[mid].addr < addr)
			lo = mid + 1;
		else
			hi = mid;
	}
	return (lo < m->count && m->table[lo].addr == addr) ? m->table[lo].fn :
							      NULL;
}

static GuestFn lookup_uncached(uint32_t target)
{
	/* Only addresses inside an image can be translated functions; anything else is native, and
     * must not be mistaken for one after subtracting a relocation delta. */
	if (target >= rt_image_lo && target < rt_image_hi)
		return rt_lookup(target - rt_reloc_delta);
	for (unsigned i = 0; i < g_nmodules; ++i)
		if (target >= g_modules[i].lo && target < g_modules[i].hi)
			return module_lookup(g_modules[i].m,
					     target - *g_modules[i].m->delta);
	return NULL;
}

/*
 * The binary searches above cost 5.7% of the game thread on an Xbox One X
 * (every indirect call and virtual method comes through here), so found
 * translations are cached: per thread (no locking), direct-mapped, and dropped
 * whenever the image or a module is placed (g_lookup_gen). A target with no
 * translation (an import, a thunk) is not cached and keeps taking the cheap
 * range checks.
 */
#if defined(_MSC_VER)
#define LOOKUP_TLS __declspec(thread)
#elif defined(__SWITCH__)
/* one cache for all: translated code runs only under the guest lock, one thread at a time, and a thread-local's
 * every access is a call here (-mtp=soft: __aarch64_read_tp, 1.2% of the game thread with the shims' own) */
#define LOOKUP_TLS
#else
#define LOOKUP_TLS _Thread_local
#endif

#if !defined(RT_GUEST_WINDOW) || defined(FFXI_WII)
#define LOOKUP_CACHE 4096u /* entries; a power of two */
typedef struct {
	uint32_t target, gen;
	GuestFn fn;
} LookupEnt;
#ifdef FFXI_WII
/*
 * Each thread's cache comes from the heap at its first lookup. libogc copies
 * the whole thread-local block for every thread, so a 48 KB array there
 * costs that much per thread. The host thread keeps LOOKUP_CACHE entries;
 * plat_thread_start asks for fewer (rt_lookup_thread_entries). A smaller
 * cache only misses more. With no memory a thread keeps one entry.
 */
/* The cache: an array of LookupEnt. */
static LOOKUP_TLS void *t_lk;
static LOOKUP_TLS uint32_t t_lk_mask, t_lk_want;
static LOOKUP_TLS LookupEnt t_lk_one;

void rt_lookup_thread_entries(uint32_t n)
{
	t_lk_want = n;
}

static __attribute__((noinline)) LookupEnt *lookup_make(void)
{
	uint32_t n = t_lk_want ? t_lk_want : LOOKUP_CACHE;
	LookupEnt *b;

	while (n & (n - 1))
		n &= n - 1;
	/* gen 0 never matches: g_lookup_gen starts at 1. */
	b = (LookupEnt *)calloc(n, sizeof(*b));
	if (!b) {
		b = &t_lk_one;
		n = 1;
	}
	t_lk_mask = n - 1;
	t_lk = b;
	return b;
}

void rt_lookup_thread_exit(void)
{
	LookupEnt *b = (LookupEnt *)t_lk;

	t_lk = NULL;
	t_lk_mask = 0;
	if (b && b != &t_lk_one)
		free(b);
}

static inline LookupEnt *lookup_ent(uint32_t target)
{
	LookupEnt *b = (LookupEnt *)t_lk;

	if (__builtin_expect(!b, 0))
		b = lookup_make();
	return &b[(target ^ (target >> 12)) & t_lk_mask];
}

/*
 * With rt_lookup_neg set, a target outside every image and module (an
 * import's thunk) is cached too, as an entry with no function and the top
 * bit of its generation set. Only rt_call_indirect reads that. An address
 * inside an image with no translation is never kept: it may be a setjmp's
 * resume point, which rt_longjmp_check must see.
 */
int rt_lookup_neg;
#define LOOKUP_NATIVE 0x80000000u
#else
static LOOKUP_TLS LookupEnt t_lookup[LOOKUP_CACHE];
#endif

GuestFn rt_lookup_any(uint32_t target)
{
#ifdef FFXI_WII
	LookupEnt *e = lookup_ent(target);
#else
	LookupEnt *e =
		&t_lookup[(target ^ (target >> 12)) & (LOOKUP_CACHE - 1)];
#endif
	if (e->target == target && e->gen == g_lookup_gen && e->fn)
		return e->fn;
#ifdef FFXI_WII
	if (e->target == target && e->gen == (g_lookup_gen | LOOKUP_NATIVE))
		return NULL;
#endif
	GuestFn fn = lookup_uncached(target);
	if (fn)
		e->target = target, e->gen = g_lookup_gen, e->fn = fn;
	return fn;
}

#ifdef FFXI_WII
static inline int lookup_is_native(uint32_t target)
{
	const LookupEnt *e = lookup_ent(target);

	return e->target == target &&
	       e->gen == (g_lookup_gen | LOOKUP_NATIVE) && !e->fn;
}

static void lookup_keep_native(uint32_t target)
{
	LookupEnt *e;

	if (target >= rt_image_lo && target < rt_image_hi)
		return;
	for (unsigned int i = 0; i < g_nmodules; ++i)
		if (target >= g_modules[i].lo && target < g_modules[i].hi)
			return;
	e = lookup_ent(target);
	e->target = target;
	e->gen = g_lookup_gen | LOOKUP_NATIVE;
	e->fn = NULL;
}

#endif
#else
static void ic_insert(uint32_t target, GuestFn fn)
{
	struct rt_ic_set *s = &rt_ic_cache[rt_ic_index(target)];
	uint32_t slot = s->next & 3u;

	s->next = slot + 1u;
	s->target[slot] = target;
	s->fn[slot] = fn;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static GuestFn lookup_miss(uint32_t target)
{
	GuestFn fn = lookup_uncached(target);

	if (fn && (uint32_t)(target - 1u) < 0xFFEFFFFFu)
		ic_insert(target, fn);
	return fn;
}

GuestFn rt_lookup_any(uint32_t target)
{
	if (RT_LIKELY((uint32_t)(target - 1u) < 0xFFEFFFFFu)) {
		GuestFn fn = rt_ic_probe(target);

		if (RT_LIKELY(fn != NULL))
			return fn;
	}
	return lookup_miss(target);
}
#endif
#if defined(RT_WATERMARK)
void watermark_probe(Guest *g,
		     uint32_t target); /* runtime/portable/watermark.c */
#endif

/*
 * The guest's setjmp/longjmp. The CRT's longjmp restores the registers _setjmp3
 * saved and ends in `jmp [buf+0x14]`, an indirect jump to the instruction after
 * the call to _setjmp3. That is the middle of a translated function, which no
 * table holds. D3DX's JPEG and PNG readers bail out of a bad file this way, and
 * the image loader tries the JPEG reader on every format it has not matched
 * yet.
 *
 * So the translation follows each call to _setjmp3 with a host setjmp (guest.h
 * RT_SETJMP), recorded here under that resume address and the guest esp there.
 * The longjmp's jump finds the record (same address, and the esp longjmp
 * restored) and host-longjmps back into that frame, which reloads the registers
 * from g and continues as the guest would. Translated frames are plain C, so
 * the host longjmp unwinds them as kobj.c's ExitThread does.
 *
 * Records are per thread and never removed, since a setjmp's frame may return
 * at any time without telling anyone. A longjmp into a returned frame is
 * undefined in the guest too. A record is only reused for the same (address,
 * esp) or, when all are taken, the oldest.
 */
#define SJ_SLOTS 16u
typedef struct {
	uint32_t resume, esp, stamp;
	jmp_buf jb;
} SjSlot;
static LOOKUP_TLS SjSlot t_sj[SJ_SLOTS];
static LOOKUP_TLS uint32_t t_sj_clock, t_sj_count;

jmp_buf *rt_setjmp_slot(Guest *g, uint32_t resume)
{
	SjSlot *s = NULL;

	for (unsigned int i = 0; i < t_sj_count; ++i)
		if (t_sj[i].resume == resume && t_sj[i].esp == g->esp) {
			s = &t_sj[i];
			break;
		}
	if (!s) {
		if (t_sj_count < SJ_SLOTS) {
			s = &t_sj[t_sj_count++];
		} else {
			s = &t_sj[0];
			for (unsigned int i = 1; i < SJ_SLOTS; ++i)
				if (t_sj[i].stamp < s->stamp)
					s = &t_sj[i];
		}
	}
	s->resume = resume;
	s->esp = g->esp;
	s->stamp = ++t_sj_clock;
	return &s->jb;
}

void rt_longjmp_check(Guest *g, uint32_t target)
{
	unsigned int n = t_sj_count;

	if (!n)
		return;
	for (unsigned int i = 0; i < n; ++i)
		if (t_sj[i].resume == target && t_sj[i].esp == g->esp)
			longjmp(t_sj[i].jb, 1);
}

#if defined(RT_GUEST_WINDOW) && !defined(FFXI_WII)
RT_HOT_GLOBAL
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void rt_call_indirect_slow(Guest *g, uint32_t target)
{
	if (RT_LIKELY(target >= 0xFFF00000u)) {
		if (RT_LIKELY(rt_native_fn != NULL) && rt_native_fn(g, target))
			return;
		rt_longjmp_check(g, target);
		rt_fatal(
			g, target,
			"indirect call/jump to an address with no translation");
	}
	{
		GuestFn fn = lookup_miss(target);

		if (fn) {
			fn(g);
			return;
		}
	}
	rt_longjmp_check(g, target);
	if (rt_native_fn && rt_native_fn(g, target))
		return;
	rt_fatal(g, target,
		 "indirect call/jump to an address with no translation");
}

void rt_call_indirect(Guest *g, uint32_t target)
{
#if defined(RT_WATERMARK)
	watermark_probe(g, target);
#endif
	if (RT_LIKELY((uint32_t)(target - 1u) < 0xFFEFFFFFu)) {
		const struct rt_ic_set *s = &rt_ic_cache[rt_ic_index(target)];
#if defined(__SSE2__) || defined(_M_X64)
		__m128i keys = _mm_load_si128((const __m128i *)s->target);
		__m128i cmp =
			_mm_cmpeq_epi32(keys, _mm_set1_epi32((int)target));
		uint32_t mask =
			(uint32_t)_mm_movemask_ps(_mm_castsi128_ps(cmp));

		if (RT_LIKELY(mask != 0u)) {
			s->fn[rt_bsf32(mask)](g);
			return;
		}
#else
		GuestFn fn = rt_ic_probe(target);

		if (RT_LIKELY(fn != NULL)) {
			fn(g);
			return;
		}
#endif
	}
	rt_call_indirect_slow(g, target);
}
#else
void rt_call_indirect(Guest *g, uint32_t target)
{
#if defined(RT_WATERMARK)
	watermark_probe(g, target);
#endif
	/*
	 * Imports and COM thunks live at THUNK_BASE (0xFFF00000) and above,
	 * outside every guest image and module, so they bypass the lookup
	 * cache and setjmp scan.
	 */
	if (target >= 0xFFF00000u && rt_native_fn && rt_native_fn(g, target))
		return;
	GuestFn fn = rt_lookup_any(target);
	if (fn) {
		fn(g);
		return;
	}
#ifdef FFXI_WII
	if (__atomic_load_n(&rt_lookup_neg, __ATOMIC_RELAXED) &&
	    lookup_is_native(target)) {
		if (rt_native_fn && rt_native_fn(g, target))
			return;
	} else {
		rt_longjmp_check(g, target);
		/* Not reached when the guest's longjmp took it. */
		if (__atomic_load_n(&rt_lookup_neg, __ATOMIC_RELAXED))
			lookup_keep_native(target);
	}
#else
	rt_longjmp_check(g, target);
#endif
	/* Not a translated function: an import (IAT slot holding a host API address) or a bug.
     * The platform layer decides; without one this is fatal. */
	if (rt_native_fn && rt_native_fn(g, target))
		return;
	rt_fatal(g, target,
		 "indirect call/jump to an address with no translation");
}
#endif

/* Nonzero while a guest thread waits for the guest lock; the platform bridge maintains it and
 * installs the yield. Without a bridge (tests/runtime/difftest.c) there is one thread and no lock. */
#if defined(_MSC_VER)
__declspec(align(64)) volatile uint32_t rt_lock_contended;
static __declspec(align(64)) void (*g_yield)(void);
#else
volatile uint32_t rt_lock_contended __attribute__((aligned(64)));
static void (*g_yield)(void) __attribute__((aligned(64)));
#endif

void rt_set_yield(void (*yield)(void))
{
	g_yield = yield;
}

void rt_safepoint(void)
{
	if (g_yield)
		g_yield();
}

static FILE *g_log;
static RtFatalHook g_fatal_hook;

void rt_set_log(FILE *f)
{
	g_log = f;
}
void rt_set_fatal_hook(RtFatalHook h)
{
	g_fatal_hook = h;
}

/* rt_log from more than one thread (the d3d8 worker's): their lock, which the platform gives (rt_set_log_lock) */
static void (*g_log_lock)(void), (*g_log_unlock)(void);
void rt_set_log_lock(void (*lock)(void), void (*unlock)(void))
{
	g_log_lock = lock, g_log_unlock = unlock;
}

void rt_log(const char *fmt, ...)
{
	va_list ap;
	void (*unlock)(void) = g_log_unlock;
	if (g_log_lock && unlock)
		g_log_lock();
	else
		unlock = NULL;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (g_log) {
		va_start(ap, fmt);
		vfprintf(g_log, fmt, ap);
		va_end(ap);
		fflush(g_log);
	}
	if (unlock)
		unlock();
}

/*
 * A call in a function with its x87 stack in fixed locals (recomp/x87_slots.py)
 * came back with the top where the translation did not expect it. It took the
 * callee for one returning a float when it does not, or the other way. Logged
 * for the first 16 addresses. The function goes on, and its x87 values may be
 * wrong from here.
 */
void rt_x87_off(Guest *g, uint32_t at)
{
	static uint32_t said[16];
	static unsigned n;
	for (unsigned i = 0; i < n; ++i)
		if (said[i] == at)
			return;
	if (n < 16) {
		said[n++] = at;
		rt_log("[recomp] x87: the call at %08x left the stack's top at %u, not where its translation expects\n",
		       at, (unsigned)g->top);
	}
}

/* A test build's check (RT_REGS_CHECK, guest.h): the call at `at` left a register the translation keeps in its local
 * (recomp/regs_across_calls.py says the callee gives it back) changed. Logged for the first 32 calls and registers. */
void rt_regs_off(uint32_t at, unsigned reg, uint32_t mine, uint32_t left)
{
	static const char *const names[8] = { "eax", "ecx", "edx", "ebx",
					      "esp", "ebp", "esi", "edi" };
	static uint32_t said[32];
	static unsigned n;
	uint32_t key = at ^ (reg << 28);
	for (unsigned i = 0; i < n; ++i)
		if (said[i] == key)
			return;
	if (n < 32) {
		said[n++] = key;
		rt_log("[recomp] regs: the call at %08x changed %s (%08x, kept %08x), which its translation doesn't reload\n",
		       at, names[reg & 7u], left, mine);
	}
}

void rt_fatal(Guest *g, uint32_t addr, const char *what)
{
	rt_log("\n[recomp] FATAL at %08x: %s\n", addr, what);
	rt_log("  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
	       g->eax, g->ecx, g->edx, g->ebx, g->esp, g->ebp, g->esi, g->edi);
	/* The guest stack, as return addresses give it: which guest functions led here. */
	rt_log("  guest stack:");
	for (int i = 0; i < 24; ++i)
		rt_log(" %08x", rd32(g->esp + 4u * i));
	rt_log("\n");
	if (g_fatal_hook)
		g_fatal_hook(addr, what);
	fflush(NULL); /* abort flushes nothing, and stderr may be buffered (host64.c) */
	abort();
}

/* The CPU the game is told it runs on: the host's CPUID with every SIMD extension removed
 * (MMX, SSE*, 3DNow!), so the game and D3DX take their x87 paths. The 203 functions that use
 * SIMD are not translated; if one is ever reached it traps (RT_UNIMPL), which is the test of
 * this choice. */
void rt_cpuid(Guest *g)
{
#if defined(_M_IX86)
	int r[4];
	uint32_t leaf = g->eax;
	__cpuidex(r, (int)leaf, (int)g->ecx);
	if (leaf == 1) {
		r[3] &= ~((1 << 23) | (1 << 25) |
			  (1 << 26)); /* EDX: MMX, SSE, SSE2 */
		r[2] = 0; /* ECX: SSE3 and later */
	} else if (leaf == 7) {
		r[1] = r[2] = r[3] = 0; /* AVX2, AVX-512 ... */
	} else if (leaf == 0x80000001u) {
		r[3] &= ~((1u << 31) | (1 << 30) | (1 << 23) |
			  (1 << 22)); /* 3DNow!, 3DNow!+, MMX, MMX+ */
		r[2] = 0;
	}
	g->eax = (uint32_t)r[0];
	g->ebx = (uint32_t)r[1];
	g->ecx = (uint32_t)r[2];
	g->edx = (uint32_t)r[3];
#else
	/*
	 * Every other host (R3: x64 and arm64) reports one fixed CPU: a Pentium
	 * III-class GenuineIntel (family 6, model 8) with FPU, TSC, CX8 and
	 * CMOV, and no MMX, SSE, FXSR or extended leaves.
	 */
	uint32_t leaf = g->eax;
	g->eax = g->ebx = g->ecx = g->edx = 0;
	if (leaf == 0) {
		g->eax = 1;
		g->ebx = 0x756E6547u; /* "Genu" */
		g->edx = 0x49656E69u; /* "ineI" */
		g->ecx = 0x6C65746Eu; /* "ntel" */
	} else if (leaf == 1) {
		g->eax = 0x00000683u;
		g->edx = (1u << 0) | (1u << 4) | (1u << 8) |
			 (1u << 15); /* FPU, TSC, CX8, CMOV */
	} else if (leaf == 0x80000000u)
		g->eax = 0x80000000u; /* no extended leaves */
#endif
}

void rt_rdtsc(Guest *g)
{
#if defined(_M_IX86)
	unsigned long long t = __rdtsc();
#else
	unsigned long long t = rt_monotonic_ns() * 2; /* a 2 GHz TSC */
#endif
	g->eax = (uint32_t)t;
	g->edx = (uint32_t)(t >> 32);
}
