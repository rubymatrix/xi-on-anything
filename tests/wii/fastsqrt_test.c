/*
 * platforms/wii/fastsqrt.h's square roots against a correctly rounded
 * reference, and fastsqrt.c's wraps against newlib's own functions.
 *
 * On the host: the reference is the processor's (IEEE, correctly rounded), and
 * frsqrte is a model (XS_RSQRTE): exact, 12 bits (1 part in 4096, the 750's
 * documented fres), and the architecture's 5 bits (1 part in 32) at both ends
 * and in between. For each model: every float in [FLT_MIN, FLT_MAX]
 * (2,130,706,432) through xs_sqrtf_fast, every one it answers equal to the
 * reference's, the refused counted (they go to newlib); sqrt the same over
 * random and hard cases (inputs whose square root lies within 2^-60 of a
 * midpoint between two doubles, near exact squares, binade edges, the range's
 * ends). Then every one of the 2^32 float patterns and the double edge cases
 * through the wraps (the switch on) against the reference function, which the
 * wraps call outside the fast range.
 *
 * On 32-bit big-endian PowerPC Linux under qemu-ppc: fastsqrt.c built by
 * devkitPPC with the DOL's options, linked with devkitPPC's own newlib objects
 * (sqrtf, sqrt, __ieee754_sqrtf, __ieee754_sqrt from its libm.a) and the DOL's
 * --wrap's; frsqrte is the instruction (qemu's, exact). Every one of the 2^32
 * floats through __wrap_sqrtf and __wrap___ieee754_sqrtf (the switch on)
 * against newlib's __real_* function, bits and errno; sqrt's random, hard and
 * edge cases the same; then the dry check's own count. --count n: n calls of
 * each path for qemu's instruction count.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fastsqrt_test.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static inline uint64_t xs_mix(uint64_t z)
{
	z ^= z >> 33;
	z *= 0xff51afd7ed558ccdull;
	z ^= z >> 33;
	z *= 0xc4ceb9fe1a85ec53ull;
	z ^= z >> 33;
	return z;
}
#if defined(__PPC__) || defined(__powerpc__)
#define XS_BE 1
#else
/* the frsqrte models */
static int g_model;
static const char *const k_models[] = { "exact", "12-bit", "5-bit high",
					"5-bit low", "5-bit mixed" };
enum { MODELS = 5 };
double xs_rsqrte_model(double x)
{
	double e = 1.0 / __builtin_sqrt(x);
	uint64_t b;

	memcpy(&b, &x, 8);
	switch (g_model) {
	case 0:
		return e;
	case 1:
		return e * (1.0 + ((double)(int64_t)(xs_mix(b) >> 11) /
					   9007199254740992.0 -
				   0.5) * 0x1p-11);
	case 2:
		return e * (1.0 + 0x1p-5);
	case 3:
		return e * (1.0 - 0x1p-5);
	default:
		return e * (1.0 + ((double)(xs_mix(b) >> 11) /
					   9007199254740992.0 * 2.0 -
				   1.0) * 0x1p-5);
	}
}
#endif
#include "fastsqrt.h"

#if defined(XS_BE)
/*
 * newlib's wrappers set errno through __errno() (newlib's reentrancy); here
 * glibc's thread's errno
 */
int *__errno(void)
{
	return &errno;
}
/* newlib's sqrtf and sqrt call __ieee754_* through the wrap, as in the DOL */
#define g_dol_link 1
/*
 * fastsqrt.c's log (built with XS_TEST_LOG: its stderr would be newlib's)
 */
void fastsqrt_log(const char *line)
{
	fputs(line, stderr);
}
#else
/*
 * the reference: the processor's own, correctly rounded; errno as glibc's (the
 * wraps leave it to the reference). g_dol_link 1: sqrtf and sqrt call
 * __ieee754_* through its wrap, as newlib's do in the DOL's link (and here
 * under --be): the calibration's test; 0 (the rest): independent of the wraps
 */
static int g_dol_link;
float __real_sqrtf(float x)
{
	float z = g_dol_link ? __wrap___ieee754_sqrtf(x) : __builtin_sqrtf(x);

	return x < 0 ? (errno = EDOM, __builtin_sqrtf(x)) : z;
}
double __real_sqrt(double x)
{
	double z = g_dol_link ? __wrap___ieee754_sqrt(x) : __builtin_sqrt(x);

	return x < 0 ? (errno = EDOM, __builtin_sqrt(x)) : z;
}
float __real___ieee754_sqrtf(float x)
{
	return __builtin_sqrtf(x);
}
double __real___ieee754_sqrt(double x)
{
	return __builtin_sqrt(x);
}
/*
 * the wraps' own symbols: the DOL's link makes sqrtf's callers call
 * __wrap_sqrtf; the test calls them by name
 */
#endif

/*
 * the reference for __wrap_sqrtf and __wrap_sqrt. On the host the test's own
 * sqrtf/sqrt. Under --be newlib's sqrtf and sqrt call __ieee754_* through its
 * wrap, so with the switch on they would answer with the fast path: there the
 * reference is newlib's sqrtf for a negative input, its __ieee754_sqrtf core
 * otherwise, which the pass with nothing named (the wraps transparent,
 * __real_sqrtf newlib's own) checks equal to newlib's sqrtf on every float
 * pattern
 */
static float ref_sqrtf(float x)
{
#if defined(XS_BE)
	if (!(x < 0))
		return __real___ieee754_sqrtf(x);
#endif
	return __real_sqrtf(x);
}
static double ref_sqrt(double x)
{
#if defined(XS_BE)
	if (!(x < 0))
		return __real___ieee754_sqrt(x);
#endif
	return __real_sqrt(x);
}

/* fastsqrt.c's clock away from the Wii */
uint64_t fastsqrt_ticks(void)
{
#if defined(__APPLE__)
	/* macOS's CLOCK_MONOTONIC counts whole microseconds */
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static int g_fail, g_checks;
#define CHECK(c, ...)                                                       \
	do {                                                                \
		g_checks++;                                                 \
		if (!(c)) {                                                 \
			if (g_fail++ < 20)                                  \
				printf("FAIL %s:%d: ", __FILE__, __LINE__), \
					printf(__VA_ARGS__), printf("\n");  \
		}                                                           \
	} while (0)

static uint32_t fbits(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
static float bitsf(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static uint64_t dbits(double d)
{
	uint64_t u;

	memcpy(&u, &d, 8);
	return u;
}
static double bitsd(uint64_t u)
{
	double d;

	memcpy(&d, &u, 8);
	return d;
}

static int g_threads = 8;

/* every float */
struct Job {
	uint64_t lo, hi; /* bit patterns [lo, hi), each times stride */
	uint64_t stride;
	/*
	 * 0: xs_sqrtf_fast over [FLT_MIN, FLT_MAX]; 1: __wrap_sqrtf
	 * (ref_sqrtf); 2: __wrap___ieee754_sqrtf; 3: the check alone
	 * (xs_sqrtf_ok) on the right result, its neighbours 2 ulps either side,
	 * 1000 ulps and a binade away; 4: __wrap_sqrtf against __real_sqrtf
	 * itself (nothing named)
	 */
	int what;
	uint64_t answered, refused, wrong, errno_wrong;
	uint32_t first_wrong;
};

static void *run_floats(void *p)
{
	struct Job *j = p;

	for (uint64_t i = j->lo; i < j->hi; ++i) {
		uint32_t b = (uint32_t)(i * j->stride);
		float x = bitsf(b);

		if (j->what == 3) {
			/*
			 * accepted iff right: the right one, then the two
			 * either side of it (a wrong one accepted, or the right
			 * one refused, is a difference)
			 */
			uint32_t want = fbits(__real___ieee754_sqrtf(x));
			double hu = xs_sqrtf_hu(x);
			static const int32_t k_off[] = {
				-2,    -1,   0,		 1,	 2,
				-1000, 1000, -(1 << 23), 1 << 23
			};
			for (size_t o = 0; o < ARRAY_SIZE(k_off); ++o) {
				float c = bitsf(want + (uint32_t)k_off[o]);

				if (xs_sqrtf_ok(x, hu, c) != (k_off[o] == 0))
					if (!j->wrong++)
						j->first_wrong = b;
			}
			j->answered++;
			continue;
		}
		if (j->what == 0) {
			float r;

			if (!xs_sqrtf_fast(x, &r)) {
				j->refused++;
				continue;
			}
			j->answered++;
			if (fbits(r) != fbits(__real___ieee754_sqrtf(x)))
				if (!j->wrong++)
					j->first_wrong = b;
			continue;
		}
		errno = 0;
		float want = j->what == 1 ? ref_sqrtf(x) :
			     j->what == 4 ? __real_sqrtf(x) :
					    __real___ieee754_sqrtf(x);
		int ew = errno;

		errno = 0;
		float got = j->what == 2 ? __wrap___ieee754_sqrtf(x) :
					   __wrap_sqrtf(x);
		int eg = errno;

		j->answered++;
		if (fbits(want) != fbits(got)) {
			if (!j->wrong++)
				j->first_wrong = b;
		} else if (ew != eg) {
			if (!j->errno_wrong++)
				j->first_wrong = b;
		}
	}
	return NULL;
}

static struct Job floats(uint64_t lo, uint64_t hi, uint64_t stride, int what)
{
	pthread_t t[64];
	struct Job jobs[64], sum = { lo, hi, stride, what, 0, 0, 0, 0, 0 };
	int n = g_threads;

	for (int i = 0; i < n; ++i) {
		jobs[i] = (struct Job){
			lo + (hi - lo) * (uint64_t)i / (uint64_t)n,
			lo + (hi - lo) * (uint64_t)(i + 1) / (uint64_t)n,
			stride,
			what,
			0,
			0,
			0,
			0,
			0
		};
		pthread_create(&t[i], NULL, run_floats, &jobs[i]);
	}
	for (int i = 0; i < n; ++i) {
		pthread_join(t[i], NULL);
		sum.answered += jobs[i].answered,
			sum.refused += jobs[i].refused,
			sum.errno_wrong += jobs[i].errno_wrong;
		if (jobs[i].wrong && !sum.wrong)
			sum.first_wrong = jobs[i].first_wrong;
		sum.wrong += jobs[i].wrong;
	}
	return sum;
}

/* doubles: random, hard and edge cases */
struct DJob {
	uint64_t seed, n;
	/*
	 * 0: xs_sqrt_fast (in its range); 1: __wrap_sqrt (ref_sqrt); 2:
	 * __wrap___ieee754_sqrt; 3: the check alone (xs_sqrt_ok) on the right
	 * result, 3 either side, 1000 ulps and a binade away; 4: __wrap_sqrt
	 * against __real_sqrt itself (nothing named)
	 */
	int what;
	uint64_t answered, refused, wrong, errno_wrong, hard;
	uint64_t first_wrong;
};

static uint64_t rng(uint64_t *s)
{
	*s += 0x9e3779b97f4a7c15ull;
	return xs_mix(*s);
}

static void d_one(struct DJob *j, double x)
{
	if (j->what == 3) {
		if (!(x >= 0x1p-900 && x <= DBL_MAX))
			return;
		uint64_t want = dbits(__real___ieee754_sqrt(x));
		double u = xs_sqrt_ulp(x);
		static const int64_t k_off[] = {
			-3,    -2,   -1,	   0,	     1, 2, 3,
			-1000, 1000, -(1ll << 52), 1ll << 52
		};
		for (size_t o = 0; o < ARRAY_SIZE(k_off); ++o)
			if (xs_sqrt_ok(x, u,
				       bitsd(want + (uint64_t)k_off[o])) !=
			    (k_off[o] == 0))
				if (!j->wrong++)
					j->first_wrong = dbits(x);
		j->answered++;
		return;
	}
	if (j->what == 0) {
		if (!(x >= 0x1p-900 && x <= DBL_MAX))
			return;
		double r;

		if (!xs_sqrt_fast(x, &r)) {
			j->refused++;
			return;
		}
		j->answered++;
		if (dbits(r) != dbits(__real___ieee754_sqrt(x)))
			if (!j->wrong++)
				j->first_wrong = dbits(x);
		return;
	}
	errno = 0;
	double want = j->what == 1 ? ref_sqrt(x) :
		      j->what == 4 ? __real_sqrt(x) :
				     __real___ieee754_sqrt(x);
	int ew = errno;

	errno = 0;
	double got = j->what == 2 ? __wrap___ieee754_sqrt(x) : __wrap_sqrt(x);
	int eg = errno;

	j->answered++;
	if (dbits(want) != dbits(got)) {
		if (!j->wrong++)
			j->first_wrong = dbits(x);
	} else if (ew != eg) {
		if (!j->errno_wrong++)
			j->first_wrong = dbits(x);
	}
}

/* a double with a random exponent in [lo, hi] (unbiased) and random mantissa */
static double rnd_exp(uint64_t *s, int lo, int hi)
{
	uint64_t r = rng(s);
	int e = lo + (int)((r >> 52) % (uint64_t)(hi - lo + 1));

	return bitsd(((uint64_t)(e + 1023) << 52) |
		     (rng(s) & 0xfffffffffffffull));
}

static void *run_doubles(void *p)
{
	struct DJob *j = p;
	uint64_t s = j->seed;

	for (uint64_t i = 0; i < j->n; ++i) {
		uint64_t kind = i & 7;

		if (kind < 3)
			d_one(j, rnd_exp(&s, -900,
					 1023)); /* the whole fast range */
		else if (kind == 3)
			d_one(j, rnd_exp(&s, -20, 20)); /* the game's */
		else if (kind < 6) {
			/*
			 * hard: x near r*r+ (r a random double, r+ the next):
			 * sqrt(x) within about 2^-106 relative of the midpoint
			 * between r and r+, the case a rounding decides
			 */
			double r = rnd_exp(&s, -440, 500);
			double rp = bitsd(dbits(r) + 1), m = r * rp;
			int64_t off = (int64_t)(rng(&s) % 9) - 4;
			double x = bitsd(dbits(m) + (uint64_t)off);

			j->hard += 2;
			d_one(j, x);
			/* and r*r- */
			double rm = bitsd(dbits(r) - 1), m2 = r * rm;

			d_one(j, bitsd(dbits(m2) + (uint64_t)off));
		} else if (kind == 6) {
			/*
			 * near exact squares: r of 26 bits, x = r^2 and its
			 * neighbours
			 */
			uint64_t rb = (rng(&s) & 0x3ffffffull) | 0x4000000ull;
			int e = (int)(rng(&s) % 900) - 450;
			double r =
				(double)rb * bitsd((uint64_t)(e + 1023) << 52);
			double x = r * r;
			int64_t off = (int64_t)(rng(&s) % 5) - 2;

			d_one(j, bitsd(dbits(x) + (uint64_t)off));
		} else {
			/*
			 * binade edges: 4^k and 2*4^k, a few ulps either side
			 */
			int e = (int)(rng(&s) % 1900) - 899;
			double x = bitsd((uint64_t)(e + 1023) << 52);
			int64_t off = (int64_t)(rng(&s) % 17) - 8;

			if (e > -900 || off >= 0)
				d_one(j, bitsd(dbits(x) + (uint64_t)off));
		}
	}
	return NULL;
}

static struct DJob doubles(uint64_t n, int what, uint64_t seed)
{
	pthread_t t[64];
	struct DJob jobs[64], sum;

	memset(&sum, 0, sizeof(sum));
	for (int i = 0; i < g_threads; ++i) {
		memset(&jobs[i], 0, sizeof(jobs[i]));
		jobs[i].seed = seed * 1000003u + (uint64_t)i,
		jobs[i].n = n / (uint64_t)g_threads, jobs[i].what = what;
		pthread_create(&t[i], NULL, run_doubles, &jobs[i]);
	}
	for (int i = 0; i < g_threads; ++i) {
		pthread_join(t[i], NULL);
		sum.answered += jobs[i].answered,
			sum.refused += jobs[i].refused,
			sum.errno_wrong += jobs[i].errno_wrong;
		sum.hard += jobs[i].hard;
		if (jobs[i].wrong && !sum.wrong)
			sum.first_wrong = jobs[i].first_wrong;
		sum.wrong += jobs[i].wrong;
	}
	return sum;
}

/* the edge cases every wrap is checked on, one by one */
static const uint64_t k_dedges[] = {
	0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull,
	0x000fffffffffffffull, 0x0010000000000000ull, 0x0010000000000001ull,
	0x8000000000000001ull, 0xbff0000000000000ull, 0xfff0000000000000ull,
	0x7ff0000000000000ull, 0x7ff8000000000000ull, 0xfff8000000000000ull,
	0x7ff0000000000001ull, 0xfff0000000000001ull, 0x7ff4000000000000ull,
	0x7ff8deadbeef0001ull, 0xfff7ffffffffffffull, 0x7fefffffffffffffull,
	0x7fe0000000000000ull, 0x7fdfffffffffffffull, 0x07b0000000000000ull,
	0x07afffffffffffffull, 0x07b0000000000001ull, 0x3ff0000000000000ull,
	0x3ff0000000000001ull, 0x3fefffffffffffffull, 0x4000000000000000ull,
	0x400fffffffffffffull, 0x4010000000000000ull, 0x3fe0000000000000ull,
	0x0000000000080000ull, 0x8010000000000000ull, 0xffefffffffffffffull,
};

static void report_f(const char *what, struct Job j)
{
	printf("  %-44s %" PRIu64 " checked, %" PRIu64
	       " refused (newlib's), %" PRIu64 " different, %" PRIu64
	       " errno different%s",
	       what, j.answered, j.refused, j.wrong, j.errno_wrong,
	       j.wrong || j.errno_wrong ? "" : "\n");
	if (j.wrong || j.errno_wrong)
		printf(" (first %08x)\n", j.first_wrong);
	g_checks++;
	if (j.wrong || j.errno_wrong)
		g_fail++;
}

static void report_d(const char *what, struct DJob j)
{
	printf("  %-44s %" PRIu64 " checked (%" PRIu64 " hard), %" PRIu64
	       " refused (newlib's), %" PRIu64 " different, %" PRIu64
	       " errno different%s",
	       what, j.answered, j.hard, j.refused, j.wrong, j.errno_wrong,
	       j.wrong || j.errno_wrong ? "" : "\n");
	if (j.wrong || j.errno_wrong)
		printf(" (first %016" PRIx64 ")\n", j.first_wrong);
	g_checks++;
	if (j.wrong || j.errno_wrong)
		g_fail++;
}

/* the wraps on each edge case, newlib's (the reference's) result and errno */
static void edges(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(k_dedges); ++i) {
		double x = bitsd(k_dedges[i]);

		for (int w = 0; w < 2; ++w) {
			errno = 0;
			double want = w ? __real___ieee754_sqrt(x) :
					  ref_sqrt(x);
			int ew = errno;

			errno = 0;
			double got = w ? __wrap___ieee754_sqrt(x) :
					 __wrap_sqrt(x);
			int eg = errno;

			CHECK(dbits(want) == dbits(got) && ew == eg,
			      "%s(%016" PRIx64 "): want %016" PRIx64
			      " errno %d, got %016" PRIx64 " errno %d",
			      w ? "__ieee754_sqrt" : "sqrt", k_dedges[i],
			      dbits(want), ew, dbits(got), eg);
		}
	}
}

/* the dry check's own count: both run, newlib's kept, none different */
static void test_dry(void)
{
	struct XsStats a, b;

	fastsqrt_stats(&a);
	fastsqrt_mode(XS_DRY);
	uint64_t s = 77;
	double acc = 0;

	for (int i = 0; i < 20000; ++i) {
		float xf = bitsf((uint32_t)rng(&s));
		double xd = rnd_exp(&s, -1074, 1023);
		float wf = ref_sqrtf(xf);
		double wd = ref_sqrt(xd);
		float gf = __wrap_sqrtf(xf);
		double gd = __wrap_sqrt(xd);

		CHECK(fbits(wf) == fbits(gf) && dbits(wd) == dbits(gd),
		      "dry: the wraps changed a result (%08x %016" PRIx64 ")",
		      fbits(xf), dbits(xd));
		acc += gf + gd + __wrap___ieee754_sqrtf(xf) +
		       __wrap___ieee754_sqrt(xd);
	}
	fastsqrt_stats(&b);
	fastsqrt_mode(-1);
	uint32_t n = b.dry[0] - a.dry[0], d = b.dry[1] - a.dry[1];

	printf("  the dry check: %u compared, %u different, %u refused (acc %g)\n",
	       n, d,
	       (b.refused[0] + b.refused[1] + b.refused[2] + b.refused[3]) -
		       (a.refused[0] + a.refused[1] + a.refused[2] +
			a.refused[3]),
	       acc);
	CHECK(n > 20000 && d == 0, "dry: %u compared, %u different", n, d);
}

/*
 * the calibration times newlib's and the fast path's own functions whatever the
 * switch says: with newlib's sqrtf and sqrt calling __ieee754_* through the
 * wrap (the DOL's link), not one wrap is entered while it runs, in every mode
 */
static void test_calibration(void)
{
	static const int k_modes[] = { -1, XS_OFF, XS_ON, XS_DRY };
#if !defined(XS_BE)
	g_dol_link = 1;
#endif
	for (size_t i = 0; i < ARRAY_SIZE(k_modes); ++i) {
		struct XsStats a, b;
		double ns[4];

		fastsqrt_mode(k_modes[i]);
		fastsqrt_stats(&a);
		fastsqrt_calibrate();
		fastsqrt_stats(&b);
		fastsqrt_calibration(ns);
		uint32_t entered = 0;

		for (int w = 0; w < 4; ++w)
			entered += b.calls[w] - a.calls[w];
		CHECK(entered == 0 && b.dry[0] == a.dry[0] &&
			      b.calibrations == a.calibrations + 1,
		      "the calibration with the switch %d entered the wraps %u times (dry-compared %u)",
		      k_modes[i], entered, b.dry[0] - a.dry[0]);
		CHECK(ns[0] > 0 && ns[1] > 0 && ns[2] > 0 && ns[3] > 0,
		      "the calibration's ns: %g %g %g %g", ns[0], ns[1], ns[2],
		      ns[3]);
	}
#if !defined(XS_BE)
	g_dol_link = 0;
#endif
	fastsqrt_mode(-1);
	printf("  the calibration with nothing named, off, on and dry: no wrap entered\n");
}

/*
 * the boot: FFXI_WII_FASTSQRT=0 (what the lever's A/B names at the start,
 * host/levers.inc) times both paths at the setup, and the lever's first set
 * does not time them again (no hitch in the A/B's first window)
 */
static void test_boot(void)
{
	struct XsStats a, b, c;

	fastsqrt_mode(-1);
	setenv("FFXI_WII_FASTSQRT", "0", 1);
	unsetenv("FFXI_WII_FASTSQRT_CAL");
	fastsqrt_stats(&a);
	fastsqrt_setup();
	fastsqrt_stats(&b);
	CHECK(fastsqrt_set(1) == 0 && fastsqrt_get() == 1, "the lever not set");
	CHECK(fastsqrt_set(0) == 0 && fastsqrt_get() == 0,
	      "the lever not cleared");
	fastsqrt_stats(&c);
	CHECK(b.calibrations == a.calibrations + 1 &&
		      c.calibrations == b.calibrations,
	      "the boot timed %u times, the lever %u",
	      b.calibrations - a.calibrations, c.calibrations - b.calibrations);
	unsetenv("FFXI_WII_FASTSQRT");
	fastsqrt_mode(-1);
}

/*
 * the self-test the console runs (FFXI_WII_FASTSQRT_SELFTEST): 0 wrong here;
 * --selftest-only returns 1 when it finds something (fastsqrt-test's mutant,
 * its fnmsub rounded twice, must be found)
 */
static int selftest(uint32_t n, uint32_t stride)
{
	struct XsSelf r;

	fastsqrt_selftest(n, stride, &r);
	printf("  the self-test: %u checked (%u hard doubles, floats 1 in %u), %u wrong, %u refused%s%s\n",
	       r.checked, n, stride, r.wrong, r.refused,
	       r.first[0] ? "; first: " : "", r.first);
	return (int)r.wrong;
}

/*
 * the wraps with the switch at mode (-1: nothing named) against their
 * references: the float patterns i * stride for i in [f_lo, f_hi), random, hard
 * and edge doubles. need_refused: the check must have refused some (the wraps'
 * fallback to newlib run) in the float passes (1), the double passes (2)
 */
static void test_wraps(const char *label, int mode, uint64_t f_lo,
		       uint64_t f_hi, uint64_t stride, uint64_t nd,
		       int need_refused)
{
	struct XsStats a, b;
	char what[96];

	printf("the wraps (%s):\n", label);
	fastsqrt_mode(mode);
	for (int w = 0; w < 4; ++w) {
		int fw = w == 0 ? (mode < 0 ? 4 : 1) : w == 1 ? 2 : 0;
		int dw = w == 2 ? (mode < 0 ? 4 : 1) : w == 3 ? 2 : 0;
		static const char *const k_names[] = {
			"__wrap_sqrtf", "__wrap___ieee754_sqrtf", "__wrap_sqrt",
			"__wrap___ieee754_sqrt"
		};
		fastsqrt_stats(&a);
		if (w < 2) {
			snprintf(what, sizeof(what),
				 "%s, %" PRIu64 " patterns%s", k_names[w],
				 (f_hi - f_lo),
				 stride > 1 ? " (a sample)" : "");
			report_f(what, floats(f_lo, f_hi, stride, fw));
		} else {
			snprintf(what, sizeof(what),
				 "%s, random and hard cases", k_names[w]);
			report_d(what, doubles(nd, dw, 21 + (uint64_t)w * 10));
		}
		fastsqrt_stats(&b);
		uint32_t ref = 0, fast = 0;

		for (int i = 0; i < 4; ++i)
			ref += b.refused[i] - a.refused[i],
				fast += b.fast[i] - a.fast[i];
		printf("    (the counters: %u fast, %u refused%s)\n", fast, ref,
		       g_threads > 1 ? ", unsynchronised: at least" : "");
		if (need_refused & (w < 2 ? 1 : 2))
			CHECK(ref > 0,
			      "%s (%s): the check refused none, the fallback to newlib not run",
			      k_names[w], label);
		if (mode == XS_ON)
			CHECK(fast > 0, "%s (%s): the fast path answered none",
			      k_names[w], label);
		else
			CHECK(fast == 0 && ref == 0,
			      "%s (%s): the fast path ran", k_names[w], label);
	}
	edges();
	printf("  the wraps on %zu edge cases (+-0, subnormals, negatives, inf, NaN payloads, the range's ends): %s\n",
	       ARRAY_SIZE(k_dedges), g_fail ? "see above" : "the same");
	fastsqrt_mode(-1);
}

/*
 * --count: n calls of one path, between two markers qemu's trace finds
 */
__attribute__((noinline)) void xs_mark_begin(int what);
__attribute__((noinline)) void xs_mark_end(int what);
__attribute__((noinline)) void xs_mark_begin(int what)
{
	__asm__ volatile("" ::"r"(what) : "memory");
}
__attribute__((noinline)) void xs_mark_end(int what)
{
	__asm__ volatile("" ::"r"(what) : "memory");
}

static __attribute__((noinline)) float xs_ident_f(float x)
{
	return x;
}

/* the paths, in the order the instruction count reads them */
enum { COUNT_PATHS = 13 };
static void test_count(int n)
{
	static float xf[4096];
	static double xd[4096];
	uint64_t s = 5;

	if (n > 4096)
		n = 4096;
	for (int i = 0; i < n; ++i) {
		xd[i] = rnd_exp(&s, -16, 16);
		xf[i] = (float)xd[i];
	}
	double sink = 0;

	for (int what = 0; what < COUNT_PATHS; ++what) {
		fastsqrt_mode(what == 8 || what == 9   ? XS_ON :
			      what == 10 || what == 11 ? XS_OFF :
							 -1);
		xs_mark_begin(what);
		for (int i = 0; i < n; ++i) {
			switch (what) {
			case 0:
				sink += __real___ieee754_sqrtf(xf[i]);
				break; /* newlib's core, directly */
			case 1:
				sink += __real___ieee754_sqrt(xd[i]);
				break;
			case 2:
				sink += __real_sqrtf(xf[i]);
				/*
				 * newlib's sqrtf (its core through the wrap,
				 * nothing named)
				 */
				break;
			case 3:
				sink += __real_sqrt(xd[i]);
				break;
			case 4:
				sink += __wrap___ieee754_sqrtf(xf[i]);
				break; /* the core's wrap, nothing named */
			case 5:
				sink += __wrap___ieee754_sqrt(xd[i]);
				break;
			case 6:
				sink += __wrap_sqrtf(xf[i]);
				/*
				 * the wrap, nothing named: what the game runs
				 * by default
				 */
				break;
			case 7:
				sink += __wrap_sqrt(xd[i]);
				break;
			case 8:
				sink += __wrap_sqrtf(xf[i]);
				break; /* the wrap on */
			case 9:
				sink += __wrap_sqrt(xd[i]);
				break;
			case 10:
				sink += __wrap_sqrtf(xf[i]);
				/*
				 * the wrap off, named (the lever's off windows)
				 */
				break;
			case 11:
				sink += __wrap_sqrt(xd[i]);
				break;
			default:
				sink += xs_ident_f(xf[i]);
				break; /* the loop and a call: subtracted */
			}
		}
		xs_mark_end(what);
	}
	fastsqrt_mode(-1);
	printf("count: %d calls each, sink %g\n", n, sink);
}

int main(int argc, char **argv)
{
	uint64_t nd = 0;
	int quick = 0, cnt = 0, self_only = 0, degraded = 0;
	long t = 8;

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--threads") && i + 1 < argc)
			t = strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--doubles") && i + 1 < argc)
			nd = strtoull(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--quick"))
			quick = 1;
		else if (!strcmp(argv[i], "--count") && i + 1 < argc)
			cnt = (int)strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--selftest-only"))
			self_only = 1;
		else if (!strcmp(argv[i], "--degraded"))
			degraded = 1;
	}
	g_threads = t < 1 ? 1 : t > 64 ? 64 : (int)t;
	if (cnt) {
		test_count(cnt);
		return 0;
	}
	if (self_only)
		return selftest(quick ? 100000 : 1000000, 4096) ? 1 : 0;
	if (!nd)
		nd = quick ? 2000000 : 200000000;
	uint64_t f_lo = fbits(FLT_MIN), f_hi = (uint64_t)fbits(FLT_MAX) + 1,
		 all = quick ? 1ull << 26 : 1ull << 32;
	uint64_t stride = quick ? 64 : 1;

	if (quick) {
		f_lo = fbits(1.0f);
		f_hi = f_lo + (1u << 24);
	}
	printf("fastsqrt-test (%s, %d threads%s): sqrtf %d coupled steps, sqrt %d\n",
#if defined(XS_BE)
	       degraded ?
		       "big-endian PowerPC: a worse estimate (XS_RSQRTE given), devkitPPC's newlib" :
		       "big-endian PowerPC: frsqrte, devkitPPC's newlib",
#else
	       "host: frsqrte models, the processor's sqrt",
#endif
	       g_threads, quick ? ", quick" : "", XS_SQRTF_STEPS,
	       XS_SQRT_STEPS);
	if (degraded) {
		/*
		 * a build whose estimate is worse than frsqrte's: the check
		 * refuses, and every refused call must come back as newlib's
		 */
		test_wraps("on, the worse estimate: in-range floats", XS_ON,
			   f_lo, f_hi, 1, nd / 8, 3);
		CHECK(!selftest(quick ? 20000 : 200000, 1024),
		      "the self-test (the worse estimate)");
		printf("fastsqrt-test: %d checks, %d failed\n", g_checks,
		       g_fail);
		return g_fail ? 1 : 0;
	}
	printf("the exactness checks alone, on the right result and its neighbours (accepted iff right):\n");
	report_f("xs_sqrtf_ok, every float in range, 8 wrong ones",
		 floats(f_lo, f_hi, 1, 3));
	report_d("xs_sqrt_ok, random and hard, 10 wrong ones",
		 doubles(quick ? nd : nd / 4, 3, 7));
#if !defined(XS_BE)
	for (g_model = 0; g_model < MODELS; ++g_model) {
		printf("estimate %s:\n", k_models[g_model]);
		report_f("xs_sqrtf_fast, every float in [FLT_MIN, FLT_MAX]",
			 floats(f_lo, f_hi, 1, 0));
		report_d("xs_sqrt_fast, random and hard cases",
			 doubles(quick ? nd : nd / 4, 0,
				 11 + (uint64_t)g_model));
		CHECK(!selftest(quick ? 20000 : 1000000, quick ? 4096 : 256),
		      "the self-test (estimate %s)", k_models[g_model]);
	}
	g_model = 0;
#else
	printf("the fast cores (frsqrte) against newlib's __ieee754_*:\n");
	report_f("xs_sqrtf_fast, every float in [FLT_MIN, FLT_MAX]",
		 floats(f_lo, f_hi, 1, 0));
	report_d("xs_sqrt_fast, random and hard cases", doubles(nd, 0, 11));
	CHECK(!selftest(quick ? 20000 : 1000000, quick ? 4096 : 256),
	      "the self-test");
#endif
	/*
	 * nothing named (the default: the game's path), the switch off and on
	 */
	test_wraps(quick ? "nothing named, 2^26 patterns (1 in 64)" :
			   "nothing named, every pattern",
		   -1, 0, all, stride, nd / 2, 0);
	test_wraps("off, named (the lever's off windows): patterns 1 in 16",
		   XS_OFF, 0, all / 16, stride * 16, nd / 8, 0);
#if !defined(XS_BE)
	for (g_model = 0; g_model < MODELS; ++g_model) {
		char label[96];

		snprintf(label, sizeof(label), "on, estimate %s%s",
			 k_models[g_model],
			 quick ? ", 2^26 patterns" : ", every pattern");
		/*
		 * (the 5-bit estimates: the check refuses some, the fallback to
		 * newlib runs)
		 */
		test_wraps(label, XS_ON, 0, all, stride,
			   g_model ? nd / 8 : nd / 2,
			   g_model < 2 ? 0 :
			   quick       ? 1 :
					 3);
	}
	g_model = 0;
#else
	test_wraps(quick ? "on, 2^26 patterns (1 in 64)" : "on, every pattern",
		   XS_ON, 0, all, stride, nd / 2, 0);
#endif
	test_dry();
	test_calibration();
	test_boot();
	printf("fastsqrt-test: %d checks, %d failed\n", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
