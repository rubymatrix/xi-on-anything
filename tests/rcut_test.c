/*
 * The recompiler cuts against the translation without them. rcut_cases.h
 * (tests/rcut_test.py) holds each case twice: one small function as the Wii
 * cuts translate it without XI_RECOMP_FRCW, XI_RECOMP_RDATA and
 * XI_RECOMP_FTOL ("plain"), and with them ("cut"). Both run on the same
 * registers, x87 stack and guest memory:
 *   precision control: operands from the edge values and random bits, in
 *   every x87 top, under control words with PC 01, 10 or 11 and any RC. A
 *   control word loaded from memory (fldcw, fldenv, frstor) has any PC: 00
 *   must stop the cut translation (its guard calls rt_fatal);
 *   _ftol's calls: the converted value from the edges and random
 *   magnitudes, every x87 top, with _ftol's translated body and, half the
 *   time, with a native wrap like a host's.
 * Compared: every register, the flags, the x87 stack (top, control word,
 * all eight slots, bit for bit) and guest memory. Not compared: the dead
 * frames below the returned esp. A callee may push a callee-saved register
 * the caller did not store, and pop it again (regs_across_calls.py).
 *
 * Run it with tools/wii_cuts_test.py.
 */
#include <math.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guest.h"

GuestFn rt_wrap_ftol;

void rt_call_indirect(Guest *g, uint32_t t)
{
	(void)g;
	(void)t;
	abort();
}

static jmp_buf g_fatal_jb;
static int g_fatal_armed;
static long g_x87_off;

void rt_fatal(Guest *g, uint32_t a, const char *t)
{
	(void)g;
	if (g_fatal_armed)
		longjmp(g_fatal_jb, 1);
	fprintf(stderr, "fatal at %08x: %s\n", a, t);
	exit(2);
}

void rt_x87_off(Guest *g, uint32_t at)
{
	(void)g;
	if (g_x87_off++ < 5)
		printf("FAIL the top after the call at %08x\n", at);
}

/*
 * A host's _ftol: edx:eax the truncated value, st0 popped, esp past the
 * return address. ebp, the flags, the control word and the slots stay.
 */
static void ftol_wrap(Guest *g)
{
	int64_t v = fist64_cw(0x0C7Fu, g->st[g->top & 7u]);

	g->eax = (uint32_t)v;
	g->edx = (uint32_t)((uint64_t)v >> 32);
	g->esp += 4;
	g->top = (g->top + 1u) & 7u;
}

struct rcut_case {
	const char *name;
	void (*plain)(Guest *g);
	void (*cut)(Guest *g);
	int ftol; /* it calls _ftol */
	int kind; /* the control word: 1 fldcw, 2 fldenv, 3 frstor */
	int depth;
};

#include "rcut_cases.h"

#define MEM (1u << 16)
#define ESP0 0x8000u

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
				       -0.5, 1.5,  2.0, 3.0,  -2.5 };
	static const double lim[] = { 2147483648.0,
				      -2147483648.0,
				      2147483647.0,
				      2147483647.5,
				      -2147483648.5,
				      4294967296.0,
				      9223372036854775808.0,
				      -9223372036854775808.0,
				      1e-45,
				      1.17549435e-38,
				      3.4028234663852886e38,
				      3.4028235677973366e38,
				      1.7976931348623157e308,
				      0.49999999999999994,
				      1.0000000000000002 };
	static const uint64_t nans[] = { 0x7ff8000000000000ull,
					 0xfff8000000000000ull,
					 0x7ff0000000000001ull,
					 0x7ff8000000000123ull };
	unsigned int k;
	int e, i;

	for (k = 0; k < sizeof(some) / sizeof(*some); ++k)
		add(some[k]);
	for (e = -1074; e <= 1023; e += 23) {
		double p = ldexp(1.0, e);

		add(p);
		add(-p);
		add(nextafter(p, 0.0));
		add(nextafter(p, INFINITY));
	}
	for (k = 0; k < sizeof(lim) / sizeof(*lim); ++k) {
		add(lim[k]);
		add(-lim[k]);
		add(nextafter(lim[k], 0.0));
		add(nextafter(lim[k], INFINITY));
	}
	add(INFINITY);
	add(-INFINITY);
	for (k = 0; k < sizeof(nans) / sizeof(*nans); ++k)
		add(from_bits(nans[k]));
	for (i = 0; i < 60; ++i) {
		add(from_bits(rng()));
		add((double)(float)from_bits(rng()));
		add(ldexp((double)(int64_t)rng(), -(int)(rng() % 70)));
	}
}

static double val(void)
{
	return vals[rng() % (unsigned int)nvals];
}

/* A word with PC 01, 10 or 11 (a guest thread starts at 0x027F), any RC. */
static unsigned int cw_ok(void)
{
	static const unsigned int pc[] = { 1, 2, 3 };
	unsigned int w = 0x007Fu | (pc[rng() % 3] << 8) |
			 ((unsigned int)(rng() & 3) << 10);

	return (rng() & 3) == 0 ? (w & ~0x40u) : w;
}

static void put(Guest *g, const unsigned char *mem, unsigned int top,
		unsigned int cw, uint64_t r, const double *st)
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
	g->c0 = (r >> 7) & 1;
	g->c1 = (r >> 8) & 1;
	g->c2 = (r >> 9) & 1;
	g->c3 = (r >> 10) & 1;
	g->top = top & 7u;
	g->fcw = (uint16_t)cw;
	memcpy(g->st, st, sizeof(g->st));
	wr32(ESP0, 0x10000123u);
}

static long g_checks, g_fail, g_guarded, g_pc24, g_nan_only;

static int same_regs(const Guest *x, const Guest *y)
{
	return x->eax == y->eax && x->ecx == y->ecx && x->edx == y->edx &&
	       x->ebx == y->ebx && x->esi == y->esi && x->edi == y->edi &&
	       x->ebp == y->ebp && x->esp == y->esp && x->top == y->top &&
	       x->fcw == y->fcw;
}

/* Forgets the frames below the returned esp, as nothing reads them. */
static void drop_frames(const Guest *x, unsigned char *ref)
{
	if (x->esp > ESP0 - 0x400u && x->esp <= ESP0 + 0x10u) {
		memset(ref + ESP0 - 0x400u, 0, x->esp - (ESP0 - 0x400u));
		memset(rt_guest_base + ESP0 - 0x400u, 0,
		       x->esp - (ESP0 - 0x400u));
	}
}

/*
 * Against the translation without any Wii cut (STRICT 0), the flags and
 * C0-C3 are not compared: the cuts leave them in locals at a return. Nor
 * are the x87 slots a case pushed and popped: those registers are empty,
 * and the cache does not write a popped value back. Every case leaves its
 * caller's ST(0)-ST(2) live.
 */
static int same_x87(const Guest *x, const Guest *y)
{
	unsigned int i;

	if (STRICT)
		return memcmp(x->st, y->st, sizeof(x->st)) == 0;
	for (i = 0; i < 3; ++i)
		if (memcmp(&x->st[(x->top + i) & 7u], &y->st[(y->top + i) & 7u],
			   8))
			return 0;
	return 1;
}

static int same(const Guest *x, const Guest *y, const unsigned char *ref)
{
	int flags = x->cf == y->cf && x->pf == y->pf && x->af == y->af &&
		    x->zf == y->zf && x->sf == y->sf && x->of == y->of &&
		    x->c0 == y->c0 && x->c1 == y->c1 && x->c2 == y->c2 &&
		    x->c3 == y->c3;

	return same_regs(x, y) && (flags || !STRICT) && x->df == y->df &&
	       same_x87(x, y) && memcmp(ref, rt_guest_base, MEM) == 0;
}

static int is_nan64(const unsigned char *p)
{
	uint64_t v = 0;
	int q;

	for (q = 7; q >= 0; --q)
		v = v << 8 | p[q];
	return ((v >> 52) & 0x7ff) == 0x7ff && (v & 0xfffffffffffffull);
}

static int is_nan32(const unsigned char *p)
{
	uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
		     (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;

	return ((v >> 23) & 0xff) == 0xff && (v & 0x7fffff);
}

/*
 * Equal but where both are NaNs of another sign or payload. C does not fix
 * which NaN an operation on two passes on, and the compiler may commute an
 * add or a multiply either way.
 */
static int nan_only(const Guest *x, const Guest *y, const unsigned char *ref)
{
	unsigned int i;

	for (i = 0; i < 8; ++i)
		if (memcmp(&x->st[i], &y->st[i], 8) &&
		    !(x->st[i] != x->st[i] && y->st[i] != y->st[i]) && STRICT)
			return 0;
	for (i = 0; i < MEM; ++i) {
		unsigned int d = i & ~7u, f = i & ~3u;

		if (ref[i] == rt_guest_base[i])
			continue;
		if (!(is_nan64(ref + d) && is_nan64(rt_guest_base + d)) &&
		    !(is_nan32(ref + f) && is_nan32(rt_guest_base + f)))
			return 0;
	}
	return same_regs(x, y);
}

static void fail(const struct rcut_case *c, const char *what, const Guest *x,
		 const Guest *y, unsigned int cw)
{
	if (g_fail++ < 25)
		printf("FAIL %s (%s): cw %04x top %u/%u eax %08x/%08x edx %08x/%08x\n",
		       c->name, what, cw, x->top, y->top, x->eax, y->eax,
		       x->edx, y->edx);
}

/* A control word, environment or saved state at MEMC with the word w. */
static void put_cw(unsigned char *mem, int kind, unsigned int w)
{
	uint32_t words[7] = { 0xFFFF0000u | w, 0xFFFF0000u, 0xFFFFFFFFu };
	unsigned char *p = mem + MEMC;
	int k, b;

	memset(p, 0, 108);
	if (kind == 1) {
		p[0] = (unsigned char)w;
		p[1] = (unsigned char)(w >> 8);
		return;
	}
	for (k = 0; k < 7; ++k)
		for (b = 0; b < 4; ++b)
			p[k * 4 + b] = (unsigned char)(words[k] >> (8 * b));
	/* frstor's eight 80-bit registers: small numbers */
	for (k = 0; k < 8 && kind == 3; ++k) {
		p[28 + k * 10 + 7] = 0x80;
		p[28 + k * 10 + 8] = 0xff;
		p[28 + k * 10 + 9] = 0x3f;
	}
}

static void run_one(const struct rcut_case *c, unsigned char *mem,
		    unsigned int top, unsigned int cw, uint64_t r, int pc24)
{
	static unsigned char ref[MEM];
	int stopped = 0;
	Guest x, y;
	double st[8];
	unsigned int i;

	for (i = 0; i < 8; ++i)
		st[i] = (rng() & 1) ? val() : from_bits(rng());
	put(&x, mem, top, cw, r, st);
	c->plain(&x);
	memcpy(ref, rt_guest_base, MEM);
	put(&y, mem, top, cw, r, st);
	g_fatal_armed = 1;
	if (setjmp(g_fatal_jb) == 0)
		c->cut(&y);
	else
		stopped = 1;
	g_fatal_armed = 0;
	g_checks++;
	drop_frames(&x, ref);
	if (pc24) {
		g_pc24++;
		if (!stopped)
			fail(c, "a 24-bit word did not stop the cut", &x, &y,
			     cw);
		else
			g_guarded++;
		return;
	}
	if (stopped)
		fail(c, "the cut translation stopped", &x, &y, cw);
	else if (!same(&x, &y, ref) && nan_only(&x, &y, ref))
		g_nan_only++;
	else if (!same(&x, &y, ref))
		fail(c, "different", &x, &y, cw);
}

/*
 * Operands: doubles at MEMA, +8, +32; floats or bits at +16..+28; words at
 * +40, +44 and a float at +48.
 */
static void put_operands(unsigned char *mem, const struct rcut_case *c, int k)
{
	double a = val(), d = val();
	double b = (k & 7) == 1 ? nextafter(a, (k & 8) ? INFINITY : -INFINITY) :
				  val();
	uint64_t ab, bb, db;
	uint32_t v;
	int q, w;

	if (c->ftol && (k & 1))
		a = ldexp((double)(int64_t)rng(), -(int)(rng() % 40)) +
		    ((k & 2) ? 0.5 : 0.0);
	memcpy(&ab, &a, 8);
	memcpy(&bb, &b, 8);
	memcpy(&db, &d, 8);
	for (q = 0; q < 8; ++q) {
		mem[MEMA + q] = (unsigned char)(ab >> (8 * q));
		mem[MEMA + 8 + q] = (unsigned char)(bb >> (8 * q));
		mem[MEMA + 32 + q] = (unsigned char)(db >> (8 * q));
	}
	for (w = 16; w < 52; w += 4) {
		float f;

		if (w >= 32 && w < 40)
			continue;
		v = (uint32_t)rng();
		if ((w < 32 && !(k & 4)) || w == 48) {
			f = w == 48 ? (float)ldexp((double)(int32_t)v,
						   -(int)(rng() % 20)) :
				      (float)val();
			memcpy(&v, &f, 4);
		}
		for (q = 0; q < 4; ++q)
			mem[MEMA + w + q] = (unsigned char)(v >> (8 * q));
	}
}

int main(int argc, char **argv)
{
	static unsigned char mem[MEM];
	int quick = argc > 1 && strcmp(argv[1], "quick") == 0;
	long n_frcw = 0, n_ftol = 0;
	int i, k;

	rt_guest_base = calloc(1, MEM);
	make_values();
	for (i = 0; i < NCASES; ++i) {
		const struct rcut_case *c = &cases[i];
		int n = quick ? 200 : 3000;

		for (k = 0; k < n; ++k) {
			unsigned int top = (unsigned int)(rng() & 7);
			unsigned int cw = cw_ok();
			int pc24 = 0;

			memset(mem, 0, sizeof(mem));
			memcpy(mem + MEMK, kblob, sizeof(kblob));
			put_operands(mem, c, k);
			if (c->kind) {
				/* any PC, 00 a quarter of the time */
				unsigned int w =
					0x007Fu |
					((unsigned int)(rng() & 3) << 8) |
					((unsigned int)(rng() & 3) << 10);

				pc24 = ((w >> 8) & 3u) == 0;
				put_cw(mem, c->kind, w);
			}
			if (c->ftol) {
				rt_wrap_ftol = (k & 1) ? ftol_wrap : NULL;
				n_ftol++;
			} else {
				n_frcw++;
			}
			run_one(c, mem, top, cw, rng(), pc24);
		}
	}
	rt_wrap_ftol = NULL;
	printf("rcut-test: %d cases, %ld checks: %ld precision and constants, %ld _ftol calls (half by the wrap)\n",
	       NCASES, g_checks, n_frcw, n_ftol);
	printf("rcut-test: 24-bit words %ld, stopped %ld; NaN payloads apart %ld; %ld failed\n",
	       g_pc24, g_guarded, g_nan_only, g_fail + g_x87_off);
	if (g_fail || g_x87_off)
		return 1;
	printf("rcut-test: %ld checks passed\n", g_checks);
	return 0;
}
