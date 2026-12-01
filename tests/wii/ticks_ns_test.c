/*
 * The Wii's time base in ns without 64-bit divisions
 * (platforms/wii/ticks_ns.h). xi_ticks_to_ns against the old split (ticks /
 * clk) * 1e9 + (ticks % clk) * 1e9 / clk (clk = 60,750,000) and, where that
 * does not wrap, against an exact 128-bit floor(ticks * 1e9 / clk): every tick
 * of the first 2^22, every limb boundary and its neighbours, a stride over the
 * whole 64 bits, 4 million random values at every magnitude, and the range a
 * console can reach (0 to 200 years of ticks) swept densely. The last line:
 * "ticks-test: <n> checks passed" or the failures.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "ticks_ns.h"

#define CLK 60750000ull

static uint64_t old_split(uint64_t ticks)
{
	uint64_t clk = CLK;

	/* a real divide, as the old code had */
	__asm__("" : "+r"(clk));

	return (ticks / clk) * 1000000000ull +
	       (ticks % clk) * 1000000000ull / clk;
}

static long g_checks, g_fail;

static void check(uint64_t t)
{
	uint64_t a = xi_ticks_to_ns(t), b = old_split(t);
	++g_checks;
	if (a != b) {
		if (g_fail++ < 10)
			printf("DIFF ticks=%" PRIu64 " new=%" PRIu64
			       " old=%" PRIu64 "\n",
			       t, a, b);
	}
#ifdef __SIZEOF_INT128__
	__uint128_t exact = (__uint128_t)t * 1000000000ull / CLK;

	if ((uint64_t)exact != a) {
		if (g_fail++ < 10)
			printf("EXACT ticks=%" PRIu64 " new=%" PRIu64
			       " exact=%" PRIu64 "\n",
			       t, a, (uint64_t)exact);
	}
#endif
}

static uint64_t rng_s = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void)
{
	rng_s ^= rng_s << 13;
	rng_s ^= rng_s >> 7;
	rng_s ^= rng_s << 17;
	return rng_s;
}

int main(void)
{
	for (uint64_t t = 0; t < (1u << 22); ++t)
		check(t);
	for (int b = 0; b < 64; ++b)
		for (int d = -300; d <= 300; ++d)
			check((1ull << b) + (uint64_t)(int64_t)d);
	for (uint64_t k = 0; k < 4000; ++k)
		for (int d = -2; d <= 2; ++d) {
			check(k * CLK +
			      (uint64_t)(int64_t)d); /* the second boundaries */
			check(k * 243ull +
			      (uint64_t)(int64_t)
				      d); /* the divisor's multiples */
			check(k * 65536ull * 243ull + (uint64_t)(int64_t)d);
		}
	/*
	 * what a console can reach: 0 to 200 years of ticks, dense (a stride of
	 * a prime) and random
	 */
	uint64_t max = 200ull * 365 * 86400 * CLK;

	for (uint64_t t = 0; t < max; t += 1000003ull * 977ull)
		check(t);
	for (long i = 0; i < 4000000; ++i) {
		uint64_t v = rng();

		check(v >> (rng() & 63));
		check(rng() % max);
	}
	check(~0ull);
	check(~0ull - 1);
	check(0x8000000000000000ull);
	/*
	 * the time base's range itself: monotone, and the step is 16 or 17 ns
	 */
	uint64_t prev = xi_ticks_to_ns(0);

	for (uint64_t t = 1; t < 100000; ++t) {
		uint64_t n = xi_ticks_to_ns(t);
		++g_checks;
		if (n - prev < 16 || n - prev > 17)
			++g_fail;
		prev = n;
	}
	if (g_fail)
		printf("ticks-test: %ld FAILED of %ld\n", g_fail, g_checks);
	else
		printf("ticks-test: %ld checks passed\n", g_checks);
	return g_fail != 0;
}
