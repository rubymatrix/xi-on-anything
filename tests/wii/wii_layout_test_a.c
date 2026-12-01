/*
 * The test program of tools/wii_layout.py, with wii_layout_test_b.c.
 *
 * Its functions call each other directly, through a table of pointers in
 * data and through a switch's jump table. Each file has a static function of
 * the same name, and there are floating-point constants and a recursion.
 * wii_layout_test.py links it in the default order and in the order it
 * writes from a made-up profile. Both links must be the same program
 * (wii_layout.py compare) and, on big-endian PowerPC Linux, print the same
 * lines.
 */
#include <stdio.h>

#include "wii_layout_test.h"

/* wii_layout_test_b.c has its own step() */
__attribute__((noinline)) static unsigned int step(unsigned int x)
{
	return x * 2654435761u + 0x9e3779b9u;
}

/* pointers in .data: they move with the code */
unsigned int (*lt_table[])(unsigned int) = { lt_hot_mix, lt_cold_tail, step,
					     lt_b_step };

__attribute__((noinline)) unsigned int lt_fib(unsigned int n)
{
	return n < 2 ? n : lt_fib(n - 1) + lt_fib(n - 2);
}

__attribute__((noinline)) unsigned int lt_driver(unsigned int seed)
{
	unsigned int v[64];

	for (int i = 0; i < 64; ++i) {
		seed = step(seed);
		v[i] = seed;
	}
	unsigned int acc = lt_warm_walk(v, 64);

	for (int i = 0; i < 256; ++i)
		acc ^= lt_table[i & 3](acc + (unsigned int)i);
	for (int op = 0; op < 9; ++op)
		acc += lt_dispatch(op, acc);
	acc += (unsigned int)(lt_scale((double)(acc & 0xffff)) * 16.0);
	return acc + lt_fib(18);
}

int main(void)
{
	unsigned int r = 1;

	for (int i = 0; i < 8; ++i) {
		r = lt_driver(r);
		printf("layout-test %d %08x\n", i, r);
	}
	/* compared, not printed: the two links put the functions elsewhere */
	printf("layout-test table %s\n",
	       lt_table[0] == lt_hot_mix && lt_table[2] == step ? "ok" :
								  "WRONG");
	return 0;
}
