/* The other half of tools/wii_layout.py's test program. */
#include "wii_layout_test.h"

/* wii_layout_test_a.c has its own step() */
__attribute__((noinline)) static unsigned int step(unsigned int x)
{
	return (x ^ (x >> 13)) * 0x5bd1e995u;
}

__attribute__((noinline)) unsigned int lt_b_step(unsigned int x)
{
	return step(x) + 1;
}

__attribute__((noinline)) unsigned int lt_hot_mix(unsigned int x)
{
	for (int i = 0; i < 8; ++i)
		x = (x << 5 | x >> 27) ^ step(x + (unsigned int)i);
	return x;
}

__attribute__((noinline)) unsigned int lt_warm_walk(const unsigned int *v,
						    int n)
{
	unsigned int acc = 0;

	for (int i = 0; i < n; ++i)
		acc = acc * 31 + lt_hot_mix(v[i]);
	return acc;
}

__attribute__((noinline)) unsigned int lt_cold_tail(unsigned int x)
{
	return x / 7 + x % 13;
}

/* enough cases for a jump table */
__attribute__((noinline)) unsigned int lt_dispatch(int op, unsigned int x)
{
	switch (op) {
	case 0:
		return x + 1;
	case 1:
		return lt_hot_mix(x);
	case 2:
		return x * 3;
	case 3:
		return lt_cold_tail(x);
	case 4:
		return x ^ 0xa5a5a5a5u;
	case 5:
		return lt_b_step(x);
	case 6:
		return x >> 3;
	case 7:
		return x - 17;
	default:
		return 0;
	}
}

__attribute__((noinline)) double lt_scale(double x)
{
	return x * 0.3183098861837907 + 1.5;
}
