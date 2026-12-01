/*
 * The runtime's byte-order check: guest.h's accessors and x87 helpers, built
 * for x86-64 and for 32-bit big-endian PowerPC (run under qemu-ppc), must print
 * the same lines. Guest memory holds the x86's little-endian bytes on every
 * host, so every line is about what is in memory or what is read from it,
 * never about the host's own layout. A line starting "FAIL" is a check of the
 * expected value on this host; comparing the two hosts' output is the rest of
 * the test.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

static int g_fail;

static void dump(const char *what, uint32_t a, uint32_t n)
{
	printf("%-28s", what);
	for (uint32_t i = 0; i < n; ++i)
		printf(" %02x", rd8(a + i));
	printf("\n");
}

static void expect(int ok, const char *what)
{
	if (!ok)
		++g_fail;
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

int main(void)
{
	static unsigned char mem[1 << 16];

	rt_guest_base = mem;
	const uint32_t A = 0x100;

	/* integers: what the x86 would have in memory */
	wr32(A, 0x11223344u);
	dump("wr32 11223344", A, 4);
	expect(mem[A] == 0x44 && mem[A + 3] == 0x11,
	       "wr32 stores little-endian");
	wr16(A + 8, 0xBEEFu);
	dump("wr16 beef", A + 8, 2);
	wr64(A + 16, 0x0102030405060708ull);
	dump("wr64 0102030405060708", A + 16, 8);
	expect(rd64(A + 16) == 0x0102030405060708ull, "rd64 reads it back");
	for (uint32_t i = 0; i < 8; ++i)
		mem[A + 32 + i] = (unsigned char)(0xA0 + i);
	printf("rd16 %04x rd32 %08x rd32+1 %08x rd32+3 %08x\n", rd16(A + 32),
	       rd32(A + 32), rd32(A + 33), rd32(A + 35));
	expect(rd32(A + 32) == 0xA3A2A1A0u && rd32(A + 33) == 0xA4A3A2A1u,
	       "rd32 aligned and unaligned");

	/* floats: IEEE bits in little-endian order */
	wrf32(A + 48, 1.5f);
	dump("wrf32 1.5", A + 48, 4);
	wrf32(A + 52, -0.1f);
	dump("wrf32 -0.1", A + 52, 4);
	wrf64(A + 56, 3.0e-310); /* a denormal */
	dump("wrf64 3e-310", A + 56, 8);
	wrf64(A + 64, -2.25);
	dump("wrf64 -2.25", A + 64, 8);
	printf("rdf32 %.9g rdf64 %.17g\n", (double)rdf32(A + 52),
	       rdf64(A + 64));
	expect(rdf32(A + 48) == 1.5f && rdf64(A + 64) == -2.25,
	       "rdf32/rdf64 read them back");

	/* the x87's 80-bit form, through rdf80/wrf80 */
	const double vals[] = {
		0.0,   -0.0,	1.0,	 -1.0,	  3.141592653589793,
		1e300, -1e-300, 65504.0, INFINITY
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(vals); ++i) {
		char what[40];

		snprintf(what, sizeof(what), "wrf80 %g", vals[i]);
		wrf80(A + 80, vals[i]);
		dump(what, A + 80, 10);
		double back = rdf80(A + 80);

		expect(back == vals[i] && signbit(back) == signbit(vals[i]),
		       "  and rdf80 reads it back");
	}

	/*
	 * the x87 helpers that do not touch memory: rounding, integer stores,
	 * compares
	 */
	Guest g;

	memset(&g, 0, sizeof(g));
	g.fcw = 0x037F; /* nearest, 64-bit precision */
	printf("fist32 2.5 %d 3.5 %d -2.5 %d\n", fist32(&g, 2.5),
	       fist32(&g, 3.5), fist32(&g, -2.5));
	g.fcw = 0x0F7F; /* truncate */
	printf("fist32 trunc 2.7 %d -2.7 %d\n", fist32(&g, 2.7),
	       fist32(&g, -2.7));
	g.fcw = 0x007F; /* 24-bit precision */
	printf("fr 24-bit 0.1 %.17g\n", fr(&g, 0.1));
	printf("fist16 overflow %d fist64 nan %lld\n", fist16(&g, 1e9),
	       (long long)fist64(&g, NAN));
	fcom(&g, 1.0, 2.0);
	printf("fcom 1,2 c3 %d c2 %d c0 %d\n", g.c3, g.c2, g.c0);
	fcom(&g, NAN, 2.0);
	printf("fcom nan,2 c3 %d c2 %d c0 %d\n", g.c3, g.c2, g.c0);

	/* the FPU environment, as FNSTENV stores it */
	g.fcw = 0x027F;
	g.top = 5;
	g.c0 = 1;
	g.c3 = 1;
	fenv_store(&g, A + 112);
	dump("fnstenv", A + 112, 12);

	/* parity of the low byte */
	printf("parity 0x00 %u 0x01 %u 0x03 %u 0xFF %u 0x100 %u\n", PARITY(0),
	       PARITY(1), PARITY(3), PARITY(0xFF), PARITY(0x100));

	printf("be-test: %s\n", g_fail ? "FAILED" : "passed");
	return g_fail ? 1 : 0;
}
