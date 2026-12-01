/*
 * Code for the self-test's paged code region check (wii_plat_test.c): 32
 * functions in the section `xicode`, one to a page, linked at 0x20000000
 * (tools/build_wii.py --section-start) and kept in plat_test_code.bin, not in
 * the DOL. The test also reads their instructions as data, which is a data
 * fault on a code page. Built with -mlongcall: the region is too far from the
 * rest of the program for a relative branch. Called only through
 * xi_code_test_fns.
 */
#include <stdint.h>

#include "wii_code_test.h"

#define XICODE __attribute__((section("xicode"), aligned(4096), noinline))

static const uint32_t xi_code_test_table[8] = {
	0x9E3779B9u, 0x7F4A7C15u, 0x85EBCA6Bu, 0xC2B2AE35u,
	0x27D4EB2Fu, 0x165667B1u, 0xD3A2646Cu, 0xFD7046C5u,
};

#define FN(n)                                                       \
	XICODE uint32_t xi_code_test_##n(uint32_t x)                \
	{                                                           \
		uint32_t h = x ^ (uint32_t)(n) * 0x01000193u;       \
		for (int i = 0; i < 4; ++i)                         \
			h = (h ^ xi_code_test_table[(i + n) & 7]) * \
			    0x01000193u;                            \
		return h + (uint32_t)(n);                           \
	}

/* clang-format off */
FN(0) FN(1) FN(2) FN(3) FN(4) FN(5) FN(6) FN(7)
FN(8) FN(9) FN(10) FN(11) FN(12) FN(13) FN(14) FN(15)
FN(16) FN(17) FN(18) FN(19) FN(20) FN(21) FN(22) FN(23)
FN(24) FN(25) FN(26) FN(27) FN(28) FN(29) FN(30) FN(31)

#define P(n) xi_code_test_##n,
uint32_t (*const xi_code_test_fns[32])(uint32_t) = {
	P(0) P(1) P(2) P(3) P(4) P(5) P(6) P(7)
	P(8) P(9) P(10) P(11) P(12) P(13) P(14) P(15)
	P(16) P(17) P(18) P(19) P(20) P(21) P(22) P(23)
	P(24) P(25) P(26) P(27) P(28) P(29) P(30) P(31)
};
/* clang-format on */

/* What each function returns, computed the same way by resident code. */
uint32_t xi_code_test_expect(int n, uint32_t x)
{
	static const uint32_t t[8] = {
		0x9E3779B9u, 0x7F4A7C15u, 0x85EBCA6Bu, 0xC2B2AE35u,
		0x27D4EB2Fu, 0x165667B1u, 0xD3A2646Cu, 0xFD7046C5u,
	};
	uint32_t h = x ^ (uint32_t)n * 0x01000193u;

	for (int i = 0; i < 4; ++i)
		h = (h ^ t[(i + n) & 7]) * 0x01000193u;
	return h + (uint32_t)n;
}
