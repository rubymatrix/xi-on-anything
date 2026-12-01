/*
 * Square roots for the Broadway, correctly rounded. The Broadway has no
 * fsqrt, so newlib's sqrtf and sqrt are software bit loops: about 290 and
 * 1,100 instructions a call, 7.8 ms of a crowded frame. Here: frsqrte's
 * estimate of 1/sqrt(x), the coupled Newton-Raphson iteration in double
 * with fmadd (g goes to sqrt(x), h to 1/(2 sqrt(x))), one Markstein step,
 * then an exact check that the result is the correctly rounded one. A
 * result that fails the check, and every input outside the fast range, go
 * to newlib's own function. So the result is newlib's, bit for bit, for
 * every input.
 *
 * sqrtf, for x in [FLT_MIN, FLT_MAX]: sqrt(x) lies in [2^k, 2^(k+1)) with
 * k = floor(e/2), where a float's half ulp is hu = 2^(k-24). The candidate
 * rf is right iff (rf-hu)^2 < x < (rf+hu)^2. rf +- hu have 25 or 26 bits,
 * so both squares are exact in double, and x never equals one.
 *
 * sqrt, for x in [2^-900, DBL_MAX]: with u = 2^(k-52), the ulp there,
 * sqrt(x) is above the midpoint over r iff x - r(r+u) > 0, and below the
 * one under r iff x - r(r-u) <= 0. fnmsub gives the sign of x - r*r+-u
 * exactly, in one rounding; the bound keeps it clear of underflow. The
 * FPSCR rounds to nearest; the port never changes it.
 *
 * Everything else (+-0, negatives with errno EDOM, subnormals, inf, NaN
 * payloads) is passed to newlib. This header is the arithmetic alone, so a
 * host test can build it with a model of the estimate; fastsqrt.c has the
 * wraps, the switch and the counters.
 */
#pragma once
#include <stdint.h>
#include <string.h>

/* frsqrte: the architecture promises 1 part in 32. */
#if defined(__PPC__) || defined(__powerpc__)
static inline double xs_frsqrte(double x)
{
	double y;

	__asm__("frsqrte %0,%1" : "=f"(y) : "f"(x));
	return y;
}
#endif
/* A test may give XS_RSQRTE: a worse estimate, to check the margin. */
#if !defined(XS_RSQRTE)
#if defined(__PPC__) || defined(__powerpc__)
#define XS_RSQRTE(x) xs_frsqrte(x)
#else
double xs_rsqrte_model(double x);
#define XS_RSQRTE(x) xs_rsqrte_model(x)
#endif
#endif

/*
 * Coupled steps before the Markstein step; each squares the error. With a
 * 5-bit estimate sqrtf's two leave 2^-36 or better, and the check then
 * refuses about one call in 2^12; none with 12 bits. sqrt's three leave
 * 2^-53.
 */
#ifndef XS_SQRTF_STEPS
#define XS_SQRTF_STEPS 2
#endif
#ifndef XS_SQRT_STEPS
#define XS_SQRT_STEPS 3
#endif

#define XS_FMA(a, b, c) __builtin_fma((a), (b), (c))
/* c - a*b in one rounding: fnmsub on the PowerPC. A test may give XS_FNMS. */
#if !defined(XS_FNMS)
#if defined(__PPC__) || defined(__powerpc__)
static inline double xs_fnms(double a, double b, double c)
{
	double r;

	__asm__("fnmsub %0,%1,%2,%3" : "=f"(r) : "f"(a), "f"(b), "f"(c));
	return r;
}
#define XS_FNMS(a, b, c) xs_fnms((a), (b), (c))
#else
#define XS_FNMS(a, b, c) __builtin_fma(-(a), (b), (c))
#endif
#endif

/* One coupled step: r = 1/2 - g h; g += g r; h += h r. */
#define XS_STEP(g, h)                           \
	do {                                    \
		double r_ = XS_FNMS(g, h, 0.5); \
		g = XS_FMA(g, r_, g);           \
		h = XS_FMA(h, r_, h);           \
	} while (0)

/* The half ulp of sqrt(xf), a float in [2^k, 2^(k+1)), k = floor(e/2). */
static inline double xs_sqrtf_hu(float xf)
{
	uint32_t b, hb;
	int32_t k;
	float huf;

	memcpy(&b, &xf, 4);
	k = ((int32_t)(b >> 23) - 127) >> 1;
	hb = (uint32_t)(k - 24 + 127) << 23;
	memcpy(&huf, &hb, 4);
	return huf;
}

/* 1 iff rf is the correctly rounded sqrt(x); x in [FLT_MIN, FLT_MAX]. */
static inline int xs_sqrtf_ok(double x, double hu, float rf)
{
	double c = rf, up = c + hu, dn = c - hu;

	return x < up * up && x > dn * dn;
}

/* The ulp of sqrt(x) in [2^k, 2^(k+1)). */
static inline double xs_sqrt_ulp(double x)
{
	uint64_t b, ub;
	int32_t k;
	double u;

	memcpy(&b, &x, 8);
	k = ((int32_t)(uint32_t)(b >> 52) - 1023) >> 1;
	ub = (uint64_t)(uint32_t)(k - 52 + 1023) << 52;
	memcpy(&u, &ub, 8);
	return u;
}

/*
 * 1 iff r is the correctly rounded sqrt(x); x in [2^-900, DBL_MAX]. A
 * candidate under 2^k fails the first test (r + u rounds to 2^k or less,
 * so r(r+u) < 4^k <= x); one over 2^(k+1) fails the second.
 */
static inline int xs_sqrt_ok(double x, double u, double r)
{
	double tu = XS_FNMS(r, r + u, x), td = XS_FNMS(r, r - u, x);

	return tu <= 0 && td > 0;
}

/* x in [FLT_MIN, FLT_MAX]: 1 and the root, or 0 when the check refused. */
static inline int xs_sqrtf_fast(float xf, float *out)
{
	double x = xf, hu = xs_sqrtf_hu(xf);
	double y = XS_RSQRTE(x);
	double g = x * y, h = 0.5 * y, d;
	float rf;

#pragma GCC unroll 4
	for (int i = 0; i < XS_SQRTF_STEPS; ++i)
		XS_STEP(g, h);
	d = XS_FNMS(g, g, x);
	g = XS_FMA(d, h, g);
	rf = (float)g;
	if (!xs_sqrtf_ok(x, hu, rf))
		return 0;
	*out = rf;
	return 1;
}

/* x in [2^-900, DBL_MAX]: 1 and the root, or 0 when the check refused. */
static inline int xs_sqrt_fast(double x, double *out)
{
	double u = xs_sqrt_ulp(x);
	double y = XS_RSQRTE(x);
	double g = x * y, h = 0.5 * y, d, r;

#pragma GCC unroll 4
	for (int i = 0; i < XS_SQRT_STEPS; ++i)
		XS_STEP(g, h);
	d = XS_FNMS(g, g, x);
	r = XS_FMA(d, h, g);
	if (!xs_sqrt_ok(x, u, r))
		return 0;
	*out = r;
	return 1;
}

/* --- the program's side (fastsqrt.c) --- */

/*
 * The switch: off is newlib's, on the fast path, dry runs both, compares
 * them and keeps newlib's.
 */
enum {
	XS_OFF = 0,
	XS_ON = 1,
	XS_DRY = 2,
};

/*
 * At the start: FFXI_WII_FASTSQRT (default 1), FFXI_WII_FASTSQRT_DRY=1;
 * FFXI_WII_FASTSQRT_CAL=0 skips the timing; FFXI_WII_FASTSQRT_SELFTEST=n
 * runs the self-test on n thousand hard doubles, and floats 1 in 1024.
 */
void fastsqrt_setup(void);
/* The fastsqrt lever: XS_OFF or XS_ON between two frames. */
int fastsqrt_set(int on);
int fastsqrt_get(void);
/* At each present: a [fastsqrt] line every 5 s once the switch is named. */
void fastsqrt_frame(void);

/* Cumulative counters, kept once the switch or the lever is named. */
struct XsStats {
	/*
	 * sqrtf, sqrt, __ieee754_sqrtf, __ieee754_sqrt. libm's own callers
	 * (acosf, hypotf, powf, pow) use the last two, and so do newlib's
	 * sqrtf and sqrt for a negative input.
	 */
	uint32_t calls[4];
	/* Answered by the fast path. */
	uint32_t fast[4];
	/* In its range, but the check refused. */
	uint32_t refused[4];
	/* sqrtf, sqrt: a negative input passed to newlib's, for errno. */
	uint32_t neg[2];
	/* The dry check: compared, different. */
	uint32_t dry[2];
	/* Timings run (fastsqrt_calibrate). */
	uint32_t calibrations;
	/* The dry check's time base ticks: newlib's, the fast path's. */
	uint64_t dry_ticks[2];
};
void fastsqrt_stats(struct XsStats *s);
/* For tests: XS_OFF, XS_ON or XS_DRY, counted; -1 nothing named. */
void fastsqrt_mode(int mode);
/*
 * Each path's ns a call (newlib's __ieee754_sqrtf, the fast sqrtf, newlib's
 * __ieee754_sqrt, the fast sqrt), logged. It calls the functions, never
 * the wraps, so the switch does not change what it times.
 */
void fastsqrt_calibrate(void);
void fastsqrt_calibration(double ns[4]);

/*
 * The self-test: the fast path and the checks against newlib on n_doubles
 * hard doubles (roots near a midpoint, near exact squares, binade edges)
 * and on the floats in [FLT_MIN, FLT_MAX] 1 in float_stride. Each check is
 * also given the right result's neighbours, which it must refuse. It runs
 * on the console's own fnmsub and frsqrte.
 */
struct XsSelf {
	uint32_t checked, wrong, refused;
	char first[96];
};
/* The link's --wrap: newlib's own, and the wraps. */
float __real_sqrtf(float x);
double __real_sqrt(double x);
float __real___ieee754_sqrtf(float x);
double __real___ieee754_sqrt(double x);
float __wrap_sqrtf(float x);
double __wrap_sqrt(double x);
float __wrap___ieee754_sqrtf(float x);
double __wrap___ieee754_sqrt(double x);

void fastsqrt_selftest(uint32_t n_doubles, uint32_t float_stride,
		       struct XsSelf *r);
