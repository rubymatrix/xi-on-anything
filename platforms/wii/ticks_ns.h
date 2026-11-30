/*
 * The Wii's time base in nanoseconds without a 64-bit division. The time base
 * ticks at 60,750,000 Hz (the bus clock / 4), so ns = ticks * 4000 / 243.
 * A 64-bit divide calls __udivdi3, which costs too much per frame. Here the
 * divide by 243 is a long division in 16-bit limbs: each step is a 32-bit
 * divide by a constant, which the compiler turns into a multiply. The result
 * is floor(ticks * 4000 / 243) mod 2^64. tests/ticks_ns_test.c checks it.
 */
#ifndef XI_TICKS_NS_H
#define XI_TICKS_NS_H

#include <stdint.h>

/* 1e9 / 60,750,000 in lowest terms. */
#define XI_TICKS_NS_NUM 4000u
#define XI_TICKS_NS_DEN 243u

static inline uint64_t xi_ticks_to_ns(uint64_t ticks)
{
	uint32_t r = 0, cur;
	uint64_t q = 0;

	for (int sh = 48; sh >= 0; sh -= 16) {
		/* cur < 243 * 65536, so it fits in 32 bits. */
		cur = (r << 16) | (uint32_t)((ticks >> sh) & 0xffffu);
		q = (q << 16) | (cur / XI_TICKS_NS_DEN);
		r = cur % XI_TICKS_NS_DEN;
	}
	return q * XI_TICKS_NS_NUM +
	       (uint64_t)(r * XI_TICKS_NS_NUM) / XI_TICKS_NS_DEN;
}

#endif
