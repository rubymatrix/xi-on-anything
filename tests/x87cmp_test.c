/*
 * The x87 compare fusion against the unfused translation. x87cmp_cases.h
 * (tests/x87cmp_test.py) holds each case twice: one small function as the
 * Wii cuts translate it without the fusion, and with it. Both run on the
 * same registers, x87 stack and memory:
 *   operands: zeros of both signs, +-1, halves, the neighbours of powers of
 *   two from the denormals up, the float and double limits, infinities,
 *   NaNs of both signs and payloads, and random bits; every pair of the
 *   edge values, then random pairs, in random x87 tops;
 *   registers: random, so eax's upper half is checked too.
 * Compared: every register, the x87 stack (top, control word, all eight
 * slots, bit for bit) and guest memory. Not compared: the flags and C0-C3,
 * which a fused chain leaves where nothing reads them. Against the
 * translation without any Wii cut (STRICT 0), the slots a compare popped
 * are left out too: those registers are empty, and the cuts' x87 cache does
 * not write a popped value back.
 *
 * Run it with tools/wii_cuts_test.py.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"

void rt_call_indirect(Guest *g, uint32_t t)
{
	(void)g;
	(void)t;
	abort();
}

void rt_fatal(Guest *g, uint32_t a, const char *t)
{
	(void)g;
	fprintf(stderr, "fatal at %08x: %s\n", a, t);
	exit(2);
}

static long g_x87_off;

void rt_x87_off(Guest *g, uint32_t at)
{
	(void)g;
	if (g_x87_off++ < 5)
		printf("FAIL the top after the call at %08x\n", at);
}

struct x87cmp_case {
	const char *name;
	void (*plain)(Guest *g);
	void (*fused)(Guest *g);
	int kind; /* the operand: 0 float, 1 double, 2 int32, 3 int16 */
	int fused_text;
};

#include "x87cmp_cases.h"

#define MEM (1u << 16)
#define ESP0 0x8000u
#define MEMA 0x2000u
#define FLAGA 0x3000u

static uint64_t rng_s = 0x9e3779b97f4a7c15ull;

static uint64_t rng(void)
{
	rng_s ^= rng_s << 13;
	rng_s ^= rng_s >> 7;
	rng_s ^= rng_s << 17;
	return rng_s;
}

static double from_bits(uint64_t b)
{
	double d;

	memcpy(&d, &b, 8);
	return d;
}

#define MAXV 4096
static double vals[MAXV];
static int nvals;

static void add(double d)
{
	if (nvals < MAXV)
		vals[nvals++] = d;
}

static void make_values(void)
{
	static const double some[] = { 0.0,  -0.0, 1.0, -1.0, 0.5,
				       -0.5, 1.5,  2.0, 3.0 };
	static const double lim[] = { 1e-45,
				      -1e-45,
				      1.17549435e-38,
				      3.4028234663852886e38,
				      -3.4028234663852886e38,
				      3.4028235677973366e38,
				      1.7976931348623157e308,
				      -1.7976931348623157e308 };
	static const uint64_t bits[] = { 1,
					 0x800ull << 52 | 1,
					 0x000fffffffffffffull,
					 0x7ff8000000000000ull,
					 0xfff8000000000000ull,
					 0x7ff0000000000001ull,
					 0xfff0000000000001ull,
					 0x7ff8000000000123ull,
					 0x7fffffffffffffffull };
	unsigned int k;
	int e, i;

	for (k = 0; k < sizeof(some) / sizeof(*some); ++k)
		add(some[k]);
	/* powers of two and their neighbours, from the denormals up */
	for (e = -1074; e <= 1023; e += 37) {
		double p = ldexp(1.0, e);

		add(p);
		add(-p);
		add(nextafter(p, 0.0));
		add(nextafter(p, INFINITY));
	}
	for (k = 0; k < sizeof(lim) / sizeof(*lim); ++k)
		add(lim[k]);
	for (k = 0; k < sizeof(bits) / sizeof(*bits); ++k)
		add(from_bits(bits[k]));
	add(INFINITY);
	add(-INFINITY);
	for (i = 0; i < 40; ++i) {
		add(from_bits(rng()));
		add((double)(float)from_bits(rng()));
		add((double)(int32_t)rng());
	}
}

static void put(Guest *g, const unsigned char *mem, int kind, double a,
		double b, unsigned int top, uint64_t r)
{
	unsigned int i;

	memcpy(rt_guest_base, mem, MEM);
	memset(g, 0, sizeof(*g));
	g->eax = (uint32_t)r;
	g->ecx = (uint32_t)(r >> 8);
	g->edx = (uint32_t)(r >> 16);
	g->ebx = (uint32_t)(r >> 24);
	g->esi = (uint32_t)(r >> 3);
	g->edi = (uint32_t)(r >> 5);
	g->ebp = 0x7000u + (uint32_t)(r & 0xff0u);
	g->esp = ESP0;
	g->cf = r & 1;
	g->pf = (r >> 1) & 1;
	g->af = (r >> 2) & 1;
	g->zf = (r >> 3) & 1;
	g->sf = (r >> 4) & 1;
	g->of = (r >> 5) & 1;
	g->c0 = (r >> 7) & 1;
	g->c1 = (r >> 8) & 1;
	g->c2 = (r >> 9) & 1;
	g->c3 = (r >> 10) & 1;
	g->top = top & 7u;
	g->fcw = 0x027Fu;
	for (i = 0; i < 8; ++i)
		g->st[i] = (double)i + 0.25;
	g->st[g->top] = a;
	g->st[(g->top + 1) & 7u] = b;
	switch (kind) {
	case 0:
		wrf32(MEMA, (float)b);
		break;
	case 1:
		wrf64(MEMA, b);
		break;
	case 2:
		wr32(MEMA, (uint32_t)(int32_t)b);
		break;
	case 3:
		wr16(MEMA, (uint16_t)(int16_t)b);
		break;
	default:
		break;
	}
	wr32(ESP0, 0x10000123u);
}

static long g_checks, g_fail, g_taken[2];

static int differ_x87(const Guest *x, const Guest *y, unsigned int top)
{
	unsigned int popped = (x->top - top) & 7u, i;

	if (STRICT)
		return memcmp(x->st, y->st, sizeof(x->st)) != 0;
	for (i = popped; i < 8; ++i)
		if (memcmp(&x->st[(top + i) & 7u], &y->st[(top + i) & 7u], 8))
			return 1;
	return 0;
}

static int differ(const Guest *x, const Guest *y, const unsigned char *ref,
		  unsigned int top)
{
	return x->eax != y->eax || x->ecx != y->ecx || x->edx != y->edx ||
	       x->ebx != y->ebx || x->esi != y->esi || x->edi != y->edi ||
	       x->ebp != y->ebp || x->esp != y->esp || x->top != y->top ||
	       x->fcw != y->fcw || differ_x87(x, y, top) ||
	       memcmp(ref, rt_guest_base, MEM) != 0;
}

static void check(const struct x87cmp_case *c, const unsigned char *mem,
		  double a, double b, unsigned int top, uint64_t r)
{
	static const int edges[] = { 0,	    1,	    -1,	   2,	  5,
				     32767, -32768, 30000, -30000 };
	static unsigned char ref[MEM];
	Guest x, y;

	/* an integer operand: st(0) itself when that is small and whole */
	if (c->kind == 2 || c->kind == 3) {
		if (fabs(a) < 30000.0 && a == floor(a) && (rng() & 1))
			b = a;
		else
			b = edges[rng() % (sizeof(edges) / sizeof(*edges))];
	}
	put(&x, mem, c->kind, a, b, top, r);
	c->plain(&x);
	memcpy(ref, rt_guest_base, MEM);
	put(&y, mem, c->kind, a, b, top, r);
	c->fused(&y);
	g_checks++;
	g_taken[rt_guest_base[FLAGA] == 1]++;
	if (differ(&x, &y, ref, top & 7u) && g_fail++ < 20)
		printf("FAIL %s: a=%a b=%a top=%u: eax %08x/%08x path %u/%u\n",
		       c->name, a, b, top, x.eax, y.eax, ref[FLAGA],
		       rt_guest_base[FLAGA]);
}

int main(int argc, char **argv)
{
	static const double special[] = {
		0.0,	  -0.0,	     1.0,    -1.0,    2.0,
		1e-45,	  -1e-45,    5e-324, -5e-324, 1.7976931348623157e308,
		INFINITY, -INFINITY, NAN,    -NAN
	};
	const int ns = (int)(sizeof(special) / sizeof(*special));
	static unsigned char mem[MEM];
	int quick = argc > 1 && strcmp(argv[1], "quick") == 0;
	long fused = 0;
	int i, p, q, k;

	rt_guest_base = calloc(1, MEM);
	make_values();
	for (i = 0; i < NCASES; ++i)
		fused += cases[i].fused_text;
	for (i = 0; i < NCASES; ++i) {
		const struct x87cmp_case *c = &cases[i];
		int n = quick ? 16 : 120;

		for (p = 0; p < ns; ++p)
			for (q = 0; q < ns; ++q)
				check(c, mem, special[p], special[q],
				      (unsigned int)(rng() & 7), rng());
		/* a signalling NaN with a payload */
		for (p = 0; p < ns; ++p)
			check(c, mem,
			      from_bits(0x7ff0000000000001ull + rng() % 5),
			      special[p], (unsigned int)(rng() & 7), rng());
		for (k = 0; k < n; ++k) {
			double a = vals[rng() % nvals];
			double b = (k & 3) == 0 ? a : vals[rng() % nvals];

			if ((k & 7) == 1) /* one step apart */
				b = nextafter(a,
					      (k & 8) ? INFINITY : -INFINITY);
			check(c, mem, a, b, (unsigned int)(rng() & 7), rng());
		}
	}
	printf("x87cmp-test: %d cases (%ld fused), %ld checks, taken %ld, not taken %ld, %ld failed\n",
	       NCASES, fused, g_checks, g_taken[1], g_taken[0],
	       g_fail + g_x87_off);
	if (g_fail || g_x87_off)
		return 1;
	printf("x87cmp-test: %ld checks passed\n", g_checks);
	return 0;
}
