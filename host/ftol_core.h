/*
 * _ftol natively: the x87 truncation to a 64-bit integer, as the translation
 * computes it (guest.h's fist64_cw with the rounding forced to truncation).
 * A value below 2^31 in magnitude takes one fctiwz on the Broadway (cvttsd2si
 * on a desktop). The rest takes the exact path: out of range and NaN give the
 * integer indefinite, 0x8000000000000000. Header only, so that
 * tests/wii/wii_ftol_test.c compiles the same code.
 */
#pragma once
#include <math.h>
#include <stdint.h>

/* Returns 1 for the fast path, 0 for the exact one. */
static inline int ftol_core(double x, uint32_t *lo, uint32_t *hi)
{
	double r;
	uint64_t v;

	/* NaN fails both tests and takes the exact path. */
	if (x > -2147483649.0 && x < 2147483648.0) {
		int32_t i = (int32_t)x;

		*lo = (uint32_t)i;
		*hi = i < 0 ? 0xffffffffu : 0u;
		return 1;
	}
	r = trunc(x);
	if (r != r || r < -9223372036854775808.0 || r >= 9223372036854775808.0)
		v = 0x8000000000000000ull;
	else
		v = (uint64_t)(int64_t)r;
	*lo = (uint32_t)v;
	*hi = (uint32_t)(v >> 32);
	return 0;
}
