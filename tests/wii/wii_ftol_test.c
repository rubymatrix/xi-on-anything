/*
 * _ftol natively: tools/build_wii.py ftol-test, on the host and (--be) on
 * 32-bit big-endian PowerPC under qemu-ppc.
 *
 * The game's own _ftol (f_1031326c_body on 2026-11-02) as this build's
 * translation has it, copied into the test's folder by build_wii.py, against
 * the
 * wrap of host/ftol.c (the very function the DOL sets, taken from rt_wrap_ftol
 * after ftol_set(1)), on the same registers, x87 stack and guest memory: edge
 * values (zeros, +-1 and the neighbours of every power of two from 2^-1074 to
 * 2^1023 both ways, 2^31 and 2^63 and their neighbours, the 32-bit limits and
 * the half steps at them, infinities, NaNs of both signs and payloads,
 * denormals), random doubles by bit pattern and by magnitude, every control
 * word with its RC and PC fields (the translation forces RC to truncation),
 * every x87 top, arbitrary registers and flags. Compared: edx:eax, esp (past
 * the return address), ebp and every other register, the flags, the x87 stack
 * (top, control word, status bits, all eight slots) and every byte of guest
 * memory but the translation's own dead frame below the entry esp (16 bytes).
 * Also ftol_core over every float pattern (2^32, the host only) against the
 * definition in guest.h (fist64_cw with truncation), and the lever: off the
 * wrap is NULL and the translation runs. The last line: "ftol-test: <n> checks
 * passed" or the failures' count.
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ftol.h"
#include "funcs.h"
#include "ftol_core.h"
#include "guest.h"
#include "build.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/*
 * A translation made with the FRCW cut (wii_cuts.py; build it with
 * -DFFXI_FRCW) rounds no x87 result by a 24-bit control word: those rows run
 * at 53 bits, the rounding control kept.
 */
static unsigned int test_cw(unsigned int w)
{
#if defined(FFXI_FRCW)
	if ((w & 0x300u) == 0u)
		w |= 0x200u;
#endif
	return w;
}

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;
/* guest.h declares it volatile; __typeof__ keeps the type without the word */
__typeof__(rt_lock_contended) rt_lock_contended;
void rt_safepoint(void)
{
}
void rt_log(const char *fmt, ...)
{
	(void)fmt;
}
void rt_call_indirect(Guest *g, uint32_t t)
{
	(void)g;
	(void)t;
	abort();
}
void rt_fatal(Guest *g, uint32_t a, const char *t)
{
	(void)g;
	fprintf(stderr, "%s %08x %s\n", __func__, a, t);
	exit(2);
}
uint64_t rt_monotonic_ns(void)
{
	static uint64_t n;

	return n += 1000;
}

/* table.c's: the translated wrapper is not in this test. */
GuestFn rt_wrap_ftol;
enum { MEM = 1u << 16, ESP0 = 0x8000u };

static uint64_t rng_s = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void)
{
	rng_s ^= rng_s << 13;
	rng_s ^= rng_s >> 7;
	rng_s ^= rng_s << 17;
	return rng_s;
}

static long g_checks, g_fail;

static void put(Guest *g, const unsigned char *mem, double x, unsigned int top,
		unsigned int cw, uint64_t r)
{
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
	g->df = (r >> 6) & 1;
	g->c0 = (r >> 7) & 1;
	g->c1 = (r >> 8) & 1;
	g->c2 = (r >> 9) & 1;
	g->c3 = (r >> 10) & 1;
	g->top = top & 7u;
	g->fcw = (uint16_t)cw;
	for (unsigned int i = 0; i < 8; ++i)
		g->st[i] = (double)i + 0.5;
	g->st[g->top] = x;
	wr32(ESP0, 0x10000123u); /* the return address */
}

static void check(const unsigned char *mem, unsigned char *ref, double x,
		  unsigned int top, unsigned int cw, uint64_t r)
{
	Guest a, b;

	put(&a, mem, x, top, cw, r);
	f_1031326c_body(&a);
	memcpy(ref, rt_guest_base, MEM);
	put(&b, mem, x, top, cw, r);
	rt_wrap_ftol(&b);
	uint64_t xb;

	memcpy(&xb, &x, 8);
	g_checks++;
	int bad = 0;

	bad |= a.eax != b.eax || a.edx != b.edx || a.esp != b.esp ||
	       a.ebp != b.ebp || a.ecx != b.ecx || a.ebx != b.ebx ||
	       a.esi != b.esi || a.edi != b.edi;
	bad |= a.cf != b.cf || a.pf != b.pf || a.af != b.af || a.zf != b.zf ||
	       a.sf != b.sf || a.of != b.of || a.df != b.df;
	bad |= a.top != b.top || a.fcw != b.fcw || a.c0 != b.c0 ||
	       a.c1 != b.c1 || a.c2 != b.c2 || a.c3 != b.c3;
	bad |= memcmp(a.st, b.st, sizeof(a.st)) != 0;
	/* guest memory: all but the translation's dead frame (esp-16 .. esp) */
	bad |= memcmp(ref, rt_guest_base, ESP0 - 16) != 0 ||
	       memcmp(ref + ESP0, rt_guest_base + ESP0, MEM - ESP0) != 0;
	if (bad && g_fail++ < 10)
		printf("FAIL x=%016" PRIx64
		       " top=%u cw=%04x: translation edx:eax %08x:%08x esp %08x top %u; native %08x:%08x esp %08x top %u\n",
		       xb, top, cw, a.edx, a.eax, a.esp, a.top, b.edx, b.eax,
		       b.esp, b.top);
}

static void one(const unsigned char *mem, unsigned char *ref, double x)
{
	static const unsigned int cws[] = { 0x027f, 0x037f, 0x007f, 0x0c7f,
					    0x0e7f, 0x087f, 0x047f, 0x1fff,
					    0x0000, 0xffff };
	uint64_t r = rng();

	check(mem, ref, x, (unsigned int)(r >> 40),
	      test_cw(cws[(r >> 20) % ARRAY_SIZE(cws)]), r);
}

static double from_bits(uint64_t b)
{
	double d;

	memcpy(&d, &b, 8);
	return d;
}

/*
 * the definition: guest.h's fist64_cw with truncation, as the translation
 * computes it
 */
static uint64_t reference(double x)
{
	return (uint64_t)fist64_cw(0x0c00u, x);
}

int main(int argc, char **argv)
{
	int quick = argc > 1 && !strcmp(argv[1], "quick");

	rt_guest_base = (unsigned char *)calloc(1, MEM);
	unsigned char *mem = (unsigned char *)malloc(MEM);
	unsigned char *ref = (unsigned char *)malloc(MEM);

	if (!rt_guest_base || !mem || !ref)
		return 2;
	for (unsigned int i = 0; i < MEM; ++i)
		mem[i] = (unsigned char)(rng() >> 11);

	/* the lever */
	g_checks++;
	if (rt_wrap_ftol) {
		g_fail++;
		printf("FAIL the wrap is set before ftol_set\n");
	}
	if (ftol_set(1) < 0 || !rt_wrap_ftol || !ftol_get()) {
		g_fail++;
		printf("FAIL ftol_set(1)\n");
	}
	g_checks++;

	/* the edge values */
	double edges[] = { 0.0,
			   -0.0,
			   0.5,
			   -0.5,
			   0.9999999999999999,
			   -0.9999999999999999,
			   1.0,
			   -1.0,
			   1.5,
			   -1.5,
			   2147483647.0,
			   2147483647.5,
			   2147483647.9999998,
			   2147483648.0,
			   2147483648.5,
			   -2147483647.0,
			   -2147483647.5,
			   -2147483648.0,
			   -2147483648.5,
			   -2147483648.9999998,
			   -2147483649.0,
			   -2147483649.5,
			   4294967295.0,
			   4294967296.0,
			   4294967297.0,
			   9223372036854774784.0,
			   9223372036854775807.0,
			   9223372036854775808.0,
			   9223372036854777856.0,
			   -9223372036854774784.0,
			   -9223372036854775808.0,
			   -9223372036854777856.0,
			   1e300,
			   -1e300,
			   255.99999,
			   256.0 };
	for (unsigned int i = 0; i < ARRAY_SIZE(edges); ++i)
		one(mem, ref, edges[i]);
	for (int e = -1074; e <= 1023; ++e)
		for (int k = -2; k <= 2; ++k) {
			double p = ldexp(1.0, e);
			uint64_t b;

			memcpy(&b, &p, 8);
			b += (uint64_t)(int64_t)k;
			double v = from_bits(b);

			one(mem, ref, v);
			one(mem, ref, -v);
		}
	for (int e = 20; e <= 66; ++e) /* the integers' edges with fractions */
		for (int k = -3; k <= 3; ++k)
			for (int frac = 0; frac < 4; ++frac) {
				double v = ldexp(1.0, e) + (double)k +
					   (e < 52 ? 0.25 * frac : 0.0);
				one(mem, ref, v);
				one(mem, ref, -v);
			}
	one(mem, ref, from_bits(0x7ff0000000000000ull));
	one(mem, ref, from_bits(0xfff0000000000000ull));
	for (uint64_t pay = 0; pay < 64; ++pay) {
		one(mem, ref, from_bits(0x7ff8000000000000ull | pay));
		one(mem, ref, from_bits(0xfff8000000000000ull | pay));
		one(mem, ref, from_bits(0x7ff0000000000001ull + pay));
		one(mem, ref,
		    from_bits(0x8000000000000001ull + pay)); /* denormals */
		one(mem, ref, from_bits(0x0000000000000001ull + pay));
	}
	/*
	 * random: by bit pattern, by magnitude near the ranges, integers and
	 * halves
	 */
	long n = quick ? 20000 : 600000;

	for (long i = 0; i < n; ++i) {
		uint64_t r = rng();

		one(mem, ref, from_bits(r));
		one(mem, ref,
		    (double)(int64_t)r * ldexp(1.0, -(int)(rng() % 70)));
		one(mem, ref,
		    ((double)(int32_t)r + (double)(rng() % 3) * 0.5) * 1.0);
		one(mem, ref,
		    (double)(int64_t)(r >> (rng() % 40)) +
			    (double)(rng() & 1) * 0.5);
	}

	/*
	 * ftol_core against the definition: every float pattern (the host's,
	 * and the translation's own cases above)
	 */
	long fcount = 0;

	if (!quick && sizeof(void *) == 8) {
		for (uint64_t u = 0; u <= 0xffffffffull; ++u) {
			uint32_t w = (uint32_t)u;
			float f;

			memcpy(&f, &w, 4);
			uint32_t lo, hi;

			ftol_core((double)f, &lo, &hi);
			if (((uint64_t)hi << 32 | lo) != reference((double)f)) {
				if (g_fail++ < 10)
					printf("FAIL float %08x\n", w);
			}
			fcount++;
		}
	}
	g_checks += fcount;
	/* the lever off */
	ftol_set(0);
	g_checks++;
	if (rt_wrap_ftol || ftol_get()) {
		g_fail++;
		printf("FAIL ftol_set(0)\n");
	}
	if (g_fail) {
		printf("ftol-test: %ld failures in %ld checks\n", g_fail,
		       g_checks);
		return 1;
	}
	printf("ftol-test: %ld checks passed (%ld float patterns against the definition)\n",
	       g_checks, fcount);
	return 0;
}
