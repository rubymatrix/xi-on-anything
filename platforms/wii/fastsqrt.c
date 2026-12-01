/*
 * Square roots for the Broadway (fastsqrt.h): the program's side. The
 * game's link wraps sqrtf, sqrt, __ieee754_sqrtf and __ieee754_sqrt, so
 * every call reaches these: the translation's (x87 fsqrt is sqrt in the
 * generated C), the port's and xiwl's, and libm's own (acosf, hypotf, powf
 * and pow, and newlib's sqrtf and sqrt).
 *
 * On by default: the fast path for inputs in its range, newlib's for the
 * rest. FFXI_WII_FASTSQRT=0, or the fastsqrt lever, gives newlib's
 * (__real_*) with nothing counted. FFXI_WII_FASTSQRT_DRY=1 runs both on
 * every call in range, compares their bits and keeps newlib's, timing each.
 */
#include "fastsqrt.h"

#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#if defined(GEKKO)
#include <ogc/lwp_watchdog.h>
static inline uint64_t xs_ticks(void)
{
	return gettime();
}

static double xs_ticks_ns(uint64_t t)
{
	return (double)t * 1e6 / (double)TB_TIMER_CLOCK;
}
#else
/* The host test's clock, in ns. */
uint64_t fastsqrt_ticks(void);
static inline uint64_t xs_ticks(void)
{
	return fastsqrt_ticks();
}

static double xs_ticks_ns(uint64_t t)
{
	return (double)t;
}
#endif

/* stderr, the port's log; a test built without newlib's stdio gives its own. */
#if defined(XS_TEST_LOG)
void fastsqrt_log(const char *line);
#else
static void fastsqrt_log(const char *line)
{
	fputs(line, stderr);
}
#endif

static void __attribute__((format(printf, 1, 2))) xs_log(const char *fmt, ...)
{
	char line[640];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = (int)sizeof(line) - 2;
	line[n] = '\n';
	line[n + 1] = 0;
	fastsqrt_log(line);
}

/* 0: nothing named, newlib's with nothing counted. Else XS_COUNTED | mode. */
enum { XS_COUNTED = 4 };
static int g_run;
static struct XsStats g_st;
/* The dry check's first difference. */
static char g_first[96];

#define XS_F_IN(x) ((x) >= FLT_MIN && (x) <= FLT_MAX)
#define XS_D_IN(x) ((x) >= 0x1p-900 && (x) <= DBL_MAX)

static inline int xs_run_mode(void)
{
	return __atomic_load_n(&g_run, __ATOMIC_RELAXED);
}

/*
 * Newlib's sqrtf(x) is __ieee754_sqrtf(x) unless x < 0 (then errno EDOM and
 * 0/0), and sqrt the same. So a call that is not negative goes straight to
 * the core: newlib's result, without its wrapper and without entering the
 * __ieee754 wrap again.
 */

/* --- the dry check: newlib's result kept, the fast path's compared --- */
static void xs_note(const char *fn, uint64_t in, uint64_t want, uint64_t got)
{
	if (!g_first[0])
		snprintf(g_first, sizeof(g_first),
			 "%s(%llx): newlib %llx, fast %llx", fn,
			 (unsigned long long)in, (unsigned long long)want,
			 (unsigned long long)got);
}

static __attribute__((noinline)) float xs_dry_f(float x, int ieee)
{
	uint64_t t0 = xs_ticks(), t1, t2;
	float want = __real___ieee754_sqrtf(x), got;
	int ok;

	t1 = xs_ticks();
	ok = xs_sqrtf_fast(x, &got);
	t2 = xs_ticks();
	g_st.dry_ticks[0] += t1 - t0;
	g_st.dry_ticks[1] += t2 - t1;
	g_st.dry[0]++;
	if (!ok) {
		g_st.refused[ieee ? 2 : 0]++;
	} else {
		uint32_t a, b, i;

		memcpy(&a, &want, 4);
		memcpy(&b, &got, 4);
		memcpy(&i, &x, 4);
		if (a != b) {
			g_st.dry[1]++;
			xs_note(ieee ? "__ieee754_sqrtf" : "sqrtf", i, a, b);
		}
	}
	return want;
}

static __attribute__((noinline)) double xs_dry_d(double x, int ieee)
{
	uint64_t t0 = xs_ticks(), t1, t2;
	double want = __real___ieee754_sqrt(x), got;
	int ok;

	t1 = xs_ticks();
	ok = xs_sqrt_fast(x, &got);
	t2 = xs_ticks();
	g_st.dry_ticks[0] += t1 - t0;
	g_st.dry_ticks[1] += t2 - t1;
	g_st.dry[0]++;
	if (!ok) {
		g_st.refused[ieee ? 3 : 1]++;
	} else {
		uint64_t a, b, i;

		memcpy(&a, &want, 8);
		memcpy(&b, &got, 8);
		memcpy(&i, &x, 8);
		if (a != b) {
			g_st.dry[1]++;
			xs_note(ieee ? "__ieee754_sqrt" : "sqrt", i, a, b);
		}
	}
	return want;
}

/* --- named and counted: off, the dry check, or outside the fast range --- */
static __attribute__((noinline)) float xs_run_f(float x, int m, int ieee)
{
	g_st.calls[ieee ? 2 : 0]++;
	if (XS_F_IN(x))
		return m == (XS_COUNTED | XS_DRY) ? xs_dry_f(x, ieee) :
						    __real___ieee754_sqrtf(x);
	if (!ieee && x < 0) {
		g_st.neg[0]++;
		return __real_sqrtf(x);
	}
	return __real___ieee754_sqrtf(x);
}

static __attribute__((noinline)) double xs_run_d(double x, int m, int ieee)
{
	g_st.calls[ieee ? 3 : 1]++;
	if (XS_D_IN(x))
		return m == (XS_COUNTED | XS_DRY) ? xs_dry_d(x, ieee) :
						    __real___ieee754_sqrt(x);
	if (!ieee && x < 0) {
		g_st.neg[1]++;
		return __real_sqrt(x);
	}
	return __real___ieee754_sqrt(x);
}

/* The switch on: the fast path in its range. */
static __attribute__((noinline)) float xs_on_f(float x, int ieee)
{
	int w = ieee ? 2 : 0;
	float r;

	if (!XS_F_IN(x))
		return xs_run_f(x, XS_COUNTED | XS_ON, ieee);
	g_st.calls[w]++;
	if (xs_sqrtf_fast(x, &r)) {
		g_st.fast[w]++;
		return r;
	}
	/* Newlib's core answers it here, not through the wrap again. */
	g_st.refused[w]++;
	return __real___ieee754_sqrtf(x);
}

static __attribute__((noinline)) double xs_on_d(double x, int ieee)
{
	int w = ieee ? 3 : 1;
	double r;

	if (!XS_D_IN(x))
		return xs_run_d(x, XS_COUNTED | XS_ON, ieee);
	g_st.calls[w]++;
	if (xs_sqrt_fast(x, &r)) {
		g_st.fast[w]++;
		return r;
	}
	g_st.refused[w]++;
	return __real___ieee754_sqrt(x);
}

/* --- the wraps: nothing named in a few instructions, the rest beside --- */
float __wrap_sqrtf(float x)
{
	int m = xs_run_mode();

	if (__builtin_expect(m == 0, 1)) {
		/* errno EDOM and newlib's NaN. */
		if (x < 0)
			return __real_sqrtf(x);
		return __real___ieee754_sqrtf(x);
	}
	return m == (XS_COUNTED | XS_ON) ? xs_on_f(x, 0) : xs_run_f(x, m, 0);
}

double __wrap_sqrt(double x)
{
	int m = xs_run_mode();

	if (__builtin_expect(m == 0, 1)) {
		if (x < 0)
			return __real_sqrt(x);
		return __real___ieee754_sqrt(x);
	}
	return m == (XS_COUNTED | XS_ON) ? xs_on_d(x, 0) : xs_run_d(x, m, 0);
}

float __wrap___ieee754_sqrtf(float x)
{
	int m = xs_run_mode();

	if (__builtin_expect(m == 0, 1))
		return __real___ieee754_sqrtf(x);
	return m == (XS_COUNTED | XS_ON) ? xs_on_f(x, 1) : xs_run_f(x, m, 1);
}

double __wrap___ieee754_sqrt(double x)
{
	int m = xs_run_mode();

	if (__builtin_expect(m == 0, 1))
		return __real___ieee754_sqrt(x);
	return m == (XS_COUNTED | XS_ON) ? xs_on_d(x, 1) : xs_run_d(x, m, 1);
}

/* --- the calibration: each path's time a call, for the line's estimate --- */

/* sqrtf newlib, sqrtf fast, sqrt newlib, sqrt fast: ns a call. */
static double g_cal_ns[4] = { -1, -1, -1, -1 };

static __attribute__((noinline)) float xs_fast_f(float x)
{
	float r;

	return xs_sqrtf_fast(x, &r) ? r : __real___ieee754_sqrtf(x);
}

static __attribute__((noinline)) double xs_fast_d(double x)
{
	double r;

	return xs_sqrt_fast(x, &r) ? r : __real___ieee754_sqrt(x);
}

static double xs_time(int p, const float *xf, const double *xd, int count,
		      int rounds, double *sink)
{
	float (*const ff[2])(float) = { __real___ieee754_sqrtf, xs_fast_f };
	double (*const fd[2])(double) = { __real___ieee754_sqrt, xs_fast_d };
	uint64_t best = ~0ull;

	for (int r = 0; r < rounds; ++r) {
		uint64_t t0 = xs_ticks(), t;
		double acc = 0;

		if (p < 2)
			for (int i = 0; i < count; ++i)
				acc += ff[p](xf[i]);
		else
			for (int i = 0; i < count; ++i)
				acc += fd[p - 2](xd[i]);
		t = xs_ticks() - t0;
		*sink += acc;
		if (t < best)
			best = t;
	}
	return xs_ticks_ns(best) / count;
}

/*
 * Newlib's side is its __ieee754_* core, what a call in range runs beyond
 * the wrap with the switch off. Never newlib's sqrtf or sqrt here: they
 * call __ieee754_* through the wrap, which would time the switch's path.
 */
void fastsqrt_calibrate(void)
{
	enum { N = 512, ROUNDS = 4 };
	/* From the heap for the moment it takes: MEM1's .bss is short. */
	double *xd = malloc(N * (sizeof(double) + sizeof(float)));
	double sink = 0;
	uint32_t s = 0x2545f491u;
	float *xf;

	if (!xd)
		return;
	xf = (float *)(xd + N);
	for (int i = 0; i < N; ++i) {
		int e;
		double m;

		/* Log-uniform over 2^-16 to 2^16: lengths and dot products. */
		s = s * 1664525u + 1013904223u;
		e = (int)(s >> 27) - 16;
		s = s * 1664525u + 1013904223u;
		m = 1.0 + (double)(s >> 8) / 16777216.0;
		xd[i] = m *
			(double)(e >= 0 ? (1u << e) : 1.0 / (double)(1u << -e));
		xf[i] = (float)xd[i];
	}
	for (int p = 0; p < 4; ++p)
		g_cal_ns[p] = xs_time(p, xf, xd, N, ROUNDS, &sink);
	__asm__ __volatile__("" : : "r"(&sink) : "memory");
	free(xd);
	g_st.calibrations++;
	xs_log("[fastsqrt] calibration (%d calls, the best of %d): sqrtf newlib %.0f ns, fast %.0f ns (%.1fx); sqrt newlib %.0f ns, fast %.0f ns (%.1fx)",
	       N, ROUNDS, g_cal_ns[0], g_cal_ns[1],
	       g_cal_ns[1] > 0 ? g_cal_ns[0] / g_cal_ns[1] : 0.0, g_cal_ns[2],
	       g_cal_ns[3], g_cal_ns[3] > 0 ? g_cal_ns[2] / g_cal_ns[3] : 0.0);
}

void fastsqrt_calibration(double ns[4])
{
	memcpy(ns, g_cal_ns, sizeof(g_cal_ns));
}

/* --- the self-test, on the console's own fnmsub and frsqrte --- */
static uint64_t xs_rng(uint64_t *s)
{
	uint64_t z = (*s += 0x9e3779b97f4a7c15ull);

	z ^= z >> 33;
	z *= 0xff51afd7ed558ccdull;
	z ^= z >> 33;
	z *= 0xc4ceb9fe1a85ec53ull;
	z ^= z >> 33;
	return z;
}

static double xs_bd(uint64_t u)
{
	double d;

	memcpy(&d, &u, 8);
	return d;
}

static uint64_t xs_db(double d)
{
	uint64_t u;

	memcpy(&u, &d, 8);
	return u;
}

static void xs_self_d(struct XsSelf *r, double x)
{
	/* The right result accepted, its neighbours refused. */
	static const int k_off[] = { -2, -1, 0, 1, 2 };
	double want, got, u;
	uint64_t wb;

	if (!XS_D_IN(x))
		return;
	want = __real___ieee754_sqrt(x);
	u = xs_sqrt_ulp(x);
	wb = xs_db(want);
	r->checked++;
	for (unsigned int o = 0; o < ARRAY_SIZE(k_off); ++o) {
		double c = xs_bd(wb + (uint64_t)(int64_t)k_off[o]);

		if (xs_sqrt_ok(x, u, c) != (k_off[o] == 0) && !r->wrong++)
			snprintf(r->first, sizeof(r->first),
				 "sqrt's check (%llx, %+d ulp)",
				 (unsigned long long)xs_db(x), k_off[o]);
	}
	if (!xs_sqrt_fast(x, &got))
		r->refused++;
	else if (xs_db(got) != wb && !r->wrong++)
		snprintf(r->first, sizeof(r->first),
			 "sqrt(%llx): newlib %llx, fast %llx",
			 (unsigned long long)xs_db(x), (unsigned long long)wb,
			 (unsigned long long)xs_db(got));
}

/* A hard double: its root near a midpoint, an exact square, or an edge. */
static double xs_hard(uint32_t kind, uint64_t a, uint64_t b)
{
	double q, n, e;

	if (kind < 2) {
		/* x next to r*r+ or r*r-. */
		q = xs_bd(((uint64_t)((int)(a % 941u) - 440 + 1023) << 52) |
			  (b & 0xfffffffffffffull));
		n = xs_bd(xs_db(q) + (kind ? (uint64_t)1 : ~(uint64_t)0));
		return xs_bd(xs_db(q * n) +
			     (uint64_t)(int64_t)((int)((a >> 32) % 9u) - 4));
	}
	if (kind == 2) {
		/* Next to an exact square: q of 27 bits. */
		q = (double)((b & 0x3ffffffull) | 0x4000000ull) *
		    xs_bd((uint64_t)((int)(a % 900u) - 450 + 1023) << 52);
		return xs_bd(xs_db(q * q) +
			     (uint64_t)(int64_t)((int)((a >> 32) % 5u) - 2));
	}
	/* The binades' edges: 4^k and 2*4^k, a few ulps either side. */
	e = xs_bd((uint64_t)((int)(a % 1900u) - 899 + 1023) << 52);
	return xs_bd(xs_db(e) +
		     (uint64_t)(int64_t)((int)((b >> 32) % 17u) - 8));
}

static void xs_self_f(struct XsSelf *r, uint32_t xb)
{
	float x, got, want;
	uint32_t wb, gb;
	double hu;

	memcpy(&x, &xb, 4);
	want = __real___ieee754_sqrtf(x);
	memcpy(&wb, &want, 4);
	hu = xs_sqrtf_hu(x);
	r->checked++;
	for (int o = -1; o <= 1; ++o) {
		uint32_t cb = wb + (uint32_t)o;
		float c;

		memcpy(&c, &cb, 4);
		if (xs_sqrtf_ok(x, hu, c) != (o == 0) && !r->wrong++)
			snprintf(r->first, sizeof(r->first),
				 "sqrtf's check (%08x, %+d ulp)",
				 (unsigned int)xb, o);
	}
	if (!xs_sqrtf_fast(x, &got)) {
		r->refused++;
		return;
	}
	memcpy(&gb, &got, 4);
	if (gb != wb && !r->wrong++)
		snprintf(r->first, sizeof(r->first),
			 "sqrtf(%08x): newlib %08x, fast %08x",
			 (unsigned int)xb, (unsigned int)wb, (unsigned int)gb);
}

void fastsqrt_selftest(uint32_t n_doubles, uint32_t float_stride,
		       struct XsSelf *r)
{
	uint64_t s = 0x5eed5eedull;
	float fmin = FLT_MIN, fmax = FLT_MAX;
	uint32_t lo, hi;

	memset(r, 0, sizeof(*r));
	for (uint32_t i = 0; i < n_doubles; ++i) {
		uint64_t a = xs_rng(&s), b = xs_rng(&s);

		xs_self_d(r, xs_hard(i & 3, a, b));
	}
	if (!float_stride)
		return;
	memcpy(&lo, &fmin, 4);
	memcpy(&hi, &fmax, 4);
	for (uint64_t bits = lo; bits <= hi; bits += float_stride)
		xs_self_f(r, (uint32_t)bits);
}

/* --- the switch, the lever, the line --- */
static const char *xs_mode_name(int m)
{
	return m == XS_DRY ? "dry" : m == XS_ON ? "on" : "off";
}

void fastsqrt_mode(int mode)
{
	__atomic_store_n(&g_run, mode < 0 ? 0 : XS_COUNTED | mode,
			 __ATOMIC_RELAXED);
}

static int xs_env_is(const char *name, char c)
{
	const char *v = getenv(name);

	return v && *v == c;
}

static void xs_selftest_log(const char *self)
{
	long n = strtol(self, NULL, 10);
	struct XsSelf r;
	uint64_t t0 = xs_ticks();

	n = n > 0 ? (n > 100000 ? 100000 : n) : 1000;
	fastsqrt_selftest((uint32_t)n * 1000u, 1024, &r);
	xs_log("[fastsqrt] self-test: %u checked (hard doubles, floats 1 in 1024), wrong %u, refused %u, %.1f s%s%s",
	       r.checked, r.wrong, r.refused,
	       xs_ticks_ns(xs_ticks() - t0) / 1e9,
	       r.first[0] ? "; first: " : "", r.first);
}

void fastsqrt_setup(void)
{
	const char *on = getenv("FFXI_WII_FASTSQRT");
	const char *self = getenv("FFXI_WII_FASTSQRT_SELFTEST");
	int m;

	/* On by default: the same bits as newlib's, a crowd frame faster. */
	if (!on || !*on)
		on = "1";
	if (self && *self)
		xs_selftest_log(self);
	m = xs_env_is("FFXI_WII_FASTSQRT_DRY", '1') ? XS_DRY :
	    *on == '1'				    ? XS_ON :
						      XS_OFF;
	xs_log("[fastsqrt] sqrtf, sqrt and libm's __ieee754_sqrtf/__ieee754_sqrt: %s (FFXI_WII_FASTSQRT, FFXI_WII_FASTSQRT_DRY; the fastsqrt lever)",
	       m == XS_DRY ? "the dry check (both run, newlib's kept)" :
	       m == XS_ON  ? "the fast path" :
			     "newlib's");
	/* The lever's A/B names FFXI_WII_FASTSQRT=0: time it here. */
	if (!xs_env_is("FFXI_WII_FASTSQRT_CAL", '0'))
		fastsqrt_calibrate();
	__atomic_store_n(&g_run, XS_COUNTED | m, __ATOMIC_RELAXED);
}

int fastsqrt_set(int on)
{
	int m = xs_run_mode();

	if (m == (XS_COUNTED | XS_DRY))
		return -1;
	if (!m && g_cal_ns[0] < 0 && !xs_env_is("FFXI_WII_FASTSQRT_CAL", '0'))
		fastsqrt_calibrate();
	__atomic_store_n(&g_run, XS_COUNTED | (on ? XS_ON : XS_OFF),
			 __ATOMIC_RELAXED);
	return 0;
}

int fastsqrt_get(void)
{
	return xs_run_mode() == (XS_COUNTED | XS_ON);
}

void fastsqrt_stats(struct XsStats *s)
{
	*s = g_st;
}

/*
 * The window's estimate: each call at its path's calibrated cost, then the
 * same calls all newlib's and all fast, which is what the lever is worth.
 * A negative input to sqrtf or sqrt enters __ieee754_* again through
 * newlib's (counted there too); the entries beyond those are libm's own
 * callers', never negative.
 */
static void xs_line(int m, double secs, uint32_t frames,
		    const struct XsStats *a, const struct XsStats *s0)
{
	uint32_t c[4], f[4], r[4], ng, nd, lf, ld;
	double fr = frames ? (double)frames : 1.0;
	double est = 0, all_nl = 0, all_fs = 0;
	const double *k = g_cal_ns;
	char line[640];
	int o;

	for (int i = 0; i < 4; ++i) {
		c[i] = a->calls[i] - s0->calls[i];
		f[i] = a->fast[i] - s0->fast[i];
		r[i] = a->refused[i] - s0->refused[i];
	}
	ng = a->neg[0] - s0->neg[0];
	nd = a->neg[1] - s0->neg[1];
	lf = c[2] > ng ? c[2] - ng : 0;
	ld = c[3] > nd ? c[3] - nd : 0;
	if (k[0] >= 0) {
		est = ((double)(c[0] - f[0] + lf - f[2]) * k[0] +
		       (double)(f[0] + f[2]) * k[1] +
		       (double)(c[1] - f[1] + ld - f[3]) * k[2] +
		       (double)(f[1] + f[3]) * k[3]) /
		      1e6 / fr;
		all_nl = ((double)(c[0] + lf) * k[0] +
			  (double)(c[1] + ld) * k[2]) /
			 1e6 / fr;
		all_fs = ((double)(c[0] + lf) * k[1] +
			  (double)(c[1] + ld) * k[3]) /
			 1e6 / fr;
	}
	o = snprintf(
		line, sizeof(line),
		"[fastsqrt] %s: %.1f s, %u frames; a frame: sqrtf %.0f (fast %.0f), sqrt %.0f (fast %.0f), libm's own __ieee754_sqrtf %.0f (fast %.0f), __ieee754_sqrt %.0f (fast %.0f); refused %u; est. %.2f ms a frame (all newlib's %.2f, all fast %.2f)",
		xs_mode_name(m), secs, frames, c[0] / fr, f[0] / fr, c[1] / fr,
		f[1] / fr, lf / fr, f[2] / fr, ld / fr, f[3] / fr,
		r[0] + r[1] + r[2] + r[3], est, all_nl, all_fs);
	if (m == XS_DRY && o > 0 && o < (int)sizeof(line))
		snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; dry: compared %u, different %u (in all %u of %u)%s%s; measured newlib's %.2f ms a frame, the fast path's %.2f",
			a->dry[0] - s0->dry[0], a->dry[1] - s0->dry[1],
			a->dry[1], a->dry[0], g_first[0] ? "; first: " : "",
			g_first,
			xs_ticks_ns(a->dry_ticks[0] - s0->dry_ticks[0]) / 1e6 /
				fr,
			xs_ticks_ns(a->dry_ticks[1] - s0->dry_ticks[1]) / 1e6 /
				fr);
	xs_log("%s", line);
}

void fastsqrt_frame(void)
{
	static struct XsStats s0;
	static uint64_t since;
	static uint32_t frames;
	int m = xs_run_mode();
	uint64_t now;
	double secs;
	struct XsStats a;

	if (!m)
		return;
	now = xs_ticks();
	if (!since) {
		since = now;
		s0 = g_st;
		frames = 0;
		return;
	}
	frames++;
	secs = xs_ticks_ns(now - since) / 1e9;
	if (secs < 5.0)
		return;
	a = g_st;
	xs_line(m & 3, secs, frames, &a, &s0);
	s0 = a;
	since = now;
	frames = 0;
}
