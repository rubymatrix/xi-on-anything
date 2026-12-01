/*
 * The matrix leaves natively: tools/build_wii.py mathfast-test [--be] [--fused]
 * [--cases n] [--bench], on the host and (--be) on 32-bit big-endian PowerPC
 * under qemu-ppc.
 *
 * The game's own f_10027d10 (A = A x B), f_10027b80 / f_10027bd0 / f_10027c20
 * (A = A x a turn) and f_10028170 (out = v x M) as this build's translation has
 * them (generated/all, copied into the test's folder by build_wii.py, never
 * committed; the wrappers and their bodies) against the wraps of
 * host/mathfast.c (the very functions the DOL sets, called through the
 * translation's own wrappers after mathfast_set(1)), on the same registers, x87
 * stack and guest memory. Inputs: random floats over the whole range of bit
 * patterns and over a wide exponent range, both zeros, denormals, infinities,
 * NaNs with payloads, small integers with both zeros (where a zero's sign
 * shows), identities and orthonormal turns; angles 0, -0, multiples of pi/2, up
 * to 1e8 (libm's reduction), tiny, NaN, infinities; the vector transform with
 * out over v, over M, and at every word offset of both; precision control 53
 * and 64 bits (the wraps run) and 24 bits (the wraps hand the call to the
 * game); random registers, flags, x87 tops and stack contents. Compared: every
 * word of guest memory but the translation's own dead frame below the entry esp
 * (0x100 bytes); eax, ecx, edx, ebx, esi, edi, ebp, esp; the x87 top, control
 * word, C0-C3 and the live slots (the game uses two above the top, dead). A NaN
 * whose payload differs from the game's is counted apart (the compiler may swap
 * a product's operands; the x87's order is the game's, the payload is not part
 * of the contract), every other difference is a failure. The wrap's own dry
 * path (FFXI_MATHFAST_DRY=1's) is run on 600 cases a function: it must leave
 * memory and registers as the game's alone. Mutations (MATHFAST_MUTATE builds
 * of the core: a row's sum order, a float in a sum, -sin's sign, the in-place
 * store order, a zero's sign in the identity) must each be caught. The last
 * line: "mathfast-test: ... passed" or the failures.
 */
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "funcs.h"
#include "guest.h"
#include "mathfast.h"
#include "mathfast_core.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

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

	return n += 1000000;
}

static void (*const k_fn[5])(Guest *) = { f_10027d10, f_10027b80, f_10027bd0,
					  f_10027c20, f_10028170 };
static const char *const k_name[5] = { "mat_mul", "mat_rot_x", "mat_rot_y",
				       "mat_rot_z", "vec_xform" };

enum { MEM = 1u << 16, ESP0 = 0x8000u, DEAD = 0x100u, AT = 0x2000u };

static uint64_t rng_s = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void)
{
	rng_s ^= rng_s << 13;
	rng_s ^= rng_s >> 7;
	rng_s ^= rng_s << 17;
	return rng_s;
}
static uint32_t pick(uint32_t n)
{
	return (uint32_t)(rng() >> 33) % n;
}

static float asf(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static uint32_t asu(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
static int nanw(uint32_t w)
{
	return (w & 0x7f800000u) == 0x7f800000u && (w & 0x007fffffu);
}

/* a float's bits of the kind the case wants */
static uint32_t gen_word(int kind)
{
	static const uint32_t special[] = {
		0,	     0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u,
		0xff800000u, 0x7fc00000u, 0xffc00000u, 0x7fa00001u, 0xffbfffffu,
		0x00000001u, 0x80000001u, 0x007fffffu, 0x00800000u, 0x7f7fffffu,
		0xff7fffffu, 0x40000000u, 0xc0000000u, 0x3f000000u, 0x34000000u
	};
	switch (kind) {
	case 0:
		return (uint32_t)rng(); /* any bit pattern */
	case 1:
		return asu((float)(((double)(int64_t)(rng() >> 11) /
					    9007199254740992.0 -
				    0.5) *
				   ldexp(1.0, (int)pick(40) - 20)));
	case 2:
		return special[pick(ARRAY_SIZE(special))];
	case 3: {
		static const uint32_t s[] = { 0,	   0x80000000u,
					      0x3f800000u, 0xbf800000u,
					      0x40000000u, 0xc0000000u };
		return s[pick(6)];
	} /* small integers, both zeros */
	case 5:
		return asu((float)ldexp(
			pick(2) ? 1.0 : -1.0,
			(int)pick(70) -
				64)); /* signed powers of two: cancellations */
	default:
		return asu((float)((double)(int32_t)(uint32_t)rng() /
				   2147483648.0)); /* (-1, 1) */
	}
}

static uint32_t gen_angle(void)
{
	static const double pi = 3.14159265358979323846;

	switch (pick(8)) {
	case 0:
		return pick(2) ? 0u : 0x80000000u;
	case 1:
		return asu((float)((double)((int)pick(33) - 16) * pi / 2));
	case 2:
		return asu((
			float)(((double)(rng() >> 11) / 9007199254740992.0 * 2 -
				1) *
			       1e8));
	case 3:
		return asu((
			float)(((double)(rng() >> 11) / 9007199254740992.0 * 2 -
				1) *
			       7));
	case 4:
		return asu((float)((double)(int32_t)(uint32_t)rng() * 1e-30));
	case 5: {
		static const uint32_t s[] = { 0x7fc00000u, 0xffc00000u,
					      0x7f800000u, 0xff800000u,
					      0x7fa00001u };
		return s[pick(5)];
	}
	case 6:
		return (uint32_t)rng();
	default:
		return asu((
			float)(((double)(rng() >> 11) / 9007199254740992.0 * 2 -
				1) *
			       100));
	}
}

static void put_matrix(uint32_t at, int kind)
{
	for (int i = 0; i < 16; ++i)
		wr32(at + 4u * (uint32_t)i, gen_word(kind));
	/* an identity, or a turn */
	if (kind == 4 && pick(3) == 0) {
		float a = asf(gen_angle());
		double c = cos((double)a), s = sin((double)a);

		for (int i = 0; i < 16; ++i)
			wr32(at + 4u * (uint32_t)i,
			     (i % 5) == 0 ? 0x3f800000u : 0);
		if (pick(2))
			wr32(at + 0, asu((float)c)),
				wr32(at + 4, asu((float)s)),
				wr32(at + 16, asu((float)-s)),
				wr32(at + 20, asu((float)c));
	}
}

struct mf_case {
	uint32_t a, b, v, out, ang; /* guest addresses and the angle's bits */
	unsigned int cw;
	unsigned int top;
	uint64_t r;
	int kind;
};

static unsigned char g_init[MEM], g_ref[MEM];

static void setup(Guest *g, const struct mf_case *c, int fn)
{
	memcpy(rt_guest_base, g_init, MEM);
	memset(g, 0, sizeof(*g));
	uint64_t r = c->r;

	g->eax = (uint32_t)r, g->ebx = (uint32_t)(r >> 24),
	g->esi = (uint32_t)(r >> 3), g->edi = (uint32_t)(r >> 5);
	g->ebp = 0x7000u + (uint32_t)(r & 0xff0u);
	g->esp = ESP0;
	g->cf = r & 1, g->pf = (r >> 1) & 1, g->af = (r >> 2) & 1,
	g->zf = (r >> 3) & 1, g->sf = (r >> 4) & 1, g->of = (r >> 5) & 1;
	g->df = (r >> 6) & 1;
	g->c0 = (r >> 7) & 1, g->c1 = (r >> 8) & 1, g->c2 = (r >> 9) & 1,
	g->c3 = (r >> 10) & 1;
	g->top = c->top & 7u;
	g->fcw = (uint16_t)c->cw;
	for (unsigned int i = 0; i < 8; ++i)
		g->st[i] = (double)i + 0.5;
	wr32(ESP0, 0x10000123u); /* the return address */
	if (fn == 4)
		g->ecx = c->a, g->edx = (uint32_t)(r >> 16),
		wr32(ESP0 + 4, c->out), wr32(ESP0 + 8, c->v);
	else if (fn == 0)
		g->ecx = c->a, g->edx = (uint32_t)(r >> 16),
		wr32(ESP0 + 4, c->b);
	else
		g->ecx = c->a, g->edx = (uint32_t)(r >> 16),
		wr32(ESP0 + 4, c->ang);
}

static int g_quiet;
static long g_checks, g_fail, g_nan_only, g_equal, g_by_fn[5];

static uint32_t le32(const unsigned char *p)
{
	/* guest bytes: little-endian on every host */
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
	       (uint32_t)p[3] << 24;
}
static int dead_ok(const Guest *b)
{
	return ((b->fcw >> 8) & 3u) == 0;
}

/* A difference: level 1 a NaN's payload only, 2 anything else. */
static void note(int *worst, char *why, size_t nwhy, const char *what,
		 uint32_t x, uint32_t y, int isnan)
{
	int lv = isnan ? 1 : 2;

	if (x == y || lv <= *worst)
		return;
	*worst = lv;
	snprintf(why, nwhy, "%s: game %08x native %08x", what, x, y);
}

/*
 * 0 equal, 1 NaN payload only, 2 different; the game's run from the same state
 * as the native one
 */
static int compare(const Guest *a, const unsigned char *ref, const Guest *b,
		   int fn, char *why, size_t nwhy)
{
	int worst = 0;
	(void)fn;
	why[0] = 0;
	note(&worst, why, nwhy, "eax", a->eax, b->eax,
	     nanw(a->eax) && nanw(b->eax));
	note(&worst, why, nwhy, "ecx", a->ecx, b->ecx, 0);
	note(&worst, why, nwhy, "edx", a->edx, b->edx,
	     nanw(a->edx) && nanw(b->edx));
	note(&worst, why, nwhy, "ebx", a->ebx, b->ebx, 0);
	note(&worst, why, nwhy, "esi", a->esi, b->esi, 0);
	note(&worst, why, nwhy, "edi", a->edi, b->edi, 0);
	note(&worst, why, nwhy, "ebp", a->ebp, b->ebp, 0);
	note(&worst, why, nwhy, "esp", a->esp, b->esp, 0);
	note(&worst, why, nwhy, "top", a->top, b->top, 0);
	note(&worst, why, nwhy, "fcw", a->fcw, b->fcw, 0);
	note(&worst, why, nwhy, "c0", a->c0, b->c0, 0);
	note(&worst, why, nwhy, "c1", a->c1, b->c1, 0);
	note(&worst, why, nwhy, "c2", a->c2, b->c2, 0);
	note(&worst, why, nwhy, "c3", a->c3, b->c3, 0);
	/*
	 * the x87 stack: the native code leaves every slot; the game used two
	 * above the top (dead)
	 */
	for (unsigned int i = 0; i < 8; ++i) {
		unsigned int dead = ((i + 1u) & 7u) == (b->top & 7u) ||
				    ((i + 2u) & 7u) == (b->top & 7u);
		double init = (double)i + 0.5;

		/* 24-bit precision control: the wrap ran the game's function */
		if (!(dead_ok(b) && dead))
			if (memcmp(&b->st[i], &init, 8))
				note(&worst, why, nwhy, "x87 slot (native)", 0u,
				     1u, 0);
		if (!dead && memcmp(&a->st[i], &init, 8))
			note(&worst, why, nwhy, "x87 slot (game)", 0u, 1u, 0);
	}
	/*
	 * guest memory, but the dead frame under the entry esp; words, a NaN's
	 * payload apart
	 */
	for (uint32_t w = 0; w < MEM; w += 4) {
		if (w >= ESP0 - DEAD && w < ESP0)
			continue;
		uint32_t x, y;

		x = le32(ref + w);
		y = le32(rt_guest_base + w);
		if (x != y) {
			char t[24];

			snprintf(t, sizeof(t), "word at %04x", (unsigned int)w);
			note(&worst, why, nwhy, t, x, y, nanw(x) && nanw(y));
		}
	}
	return worst;
}

static void report(int fn, const struct mf_case *c, int res, const char *why)
{
	g_checks++;
	g_by_fn[fn]++;
	if (res == 0)
		g_equal++;
	else if (res == 1)
		g_nan_only++;
	else if (g_fail++ < 12 && !g_quiet)
		printf("FAIL %s cw %04x top %u kind %d a %04x b %04x v %04x out %04x ang %08x: %s\n",
		       k_name[fn], c->cw, c->top, c->kind, c->a, c->b, c->v,
		       c->out, c->ang, why);
}

/*
 * one case: the game's functions (the wraps off), then the wraps (on), from the
 * same bytes
 */
static void one(int fn, const struct mf_case *c)
{
	Guest a, b;
	char why[96];

	mathfast_set(0);
	setup(&a, c, fn);
	k_fn[fn](&a);
	memcpy(g_ref, rt_guest_base, MEM);
	mathfast_set(1);
	setup(&b, c, fn);
	k_fn[fn](&b);
	report(fn, c, compare(&a, g_ref, &b, fn, why, sizeof(why)), why);
}

static void make_case(int fn, struct mf_case *c, int kind)
{
	static const unsigned int cws[] = { 0x027f, 0x037f, 0x027f, 0x037f,
					    0x007f, 0x0c7f, 0x0e7f, 0x1fff };
	memset(c, 0, sizeof(*c));
	c->kind = kind;
	c->r = rng();
	c->cw = cws[pick(ARRAY_SIZE(cws))];
	c->top = pick(8);
	c->a = AT + 4u * pick(8), c->b = AT + 0x200u + 4u * pick(8),
	c->v = AT + 0x400u + 4u * pick(8);
	c->out = AT + 0x600u + 4u * pick(8);
	c->ang = gen_angle();
	/*
	 * overlaps: the second operand over the first, the transform's out over
	 * v or M, at every word offset
	 */
	switch (pick(6)) {
	case 0:
		c->b = c->a;
		break;
	case 1:
		c->b = c->a + 4u * (1 + pick(15));
		break;
	case 2:
		c->out = c->v;
		break;
	case 3:
		c->out = c->v + 4u * (1 + pick(3));
		break;
	case 4:
		c->out = c->a + 4u * pick(16);
		break;
	default:
		break;
	}
	if (fn == 4 && pick(5) == 0)
		c->out = c->v - 4u * (1 + pick(3));
	for (int i = 0; i < 0x1000; i += 4)
		wr32(AT + (uint32_t)i,
		     0xa5a5a5a5u ^ (uint32_t)i); /* (guard words) */
	put_matrix(c->a, kind);
	put_matrix(c->b, kind);
	for (int i = 0; i < 4; ++i)
		wr32(c->v + 4u * (uint32_t)i, gen_word(kind));
	if (c->b != c->a && c->b - c->a >= 64u && c->a - c->b >= 64u)
		put_matrix(c->b, kind); /* (apart: its own matrix) */
}

/*
 * the cases, the inputs of each kind; init memory random below and above, the
 * operands written over it
 */
static void battery(long n)
{
	struct mf_case c;

	for (uint32_t w = 0; w < MEM; w += 4)
		wr32(w, (uint32_t)rng());
	for (long i = 0; i < n; ++i)
		for (int fn = 0; fn < 5; ++fn) {
			/* the stack's neighbourhood: new bytes each case */
			for (uint32_t w = ESP0 - 0x40; w < ESP0 + 0x40; w += 4)
				wr32(w, (uint32_t)rng());
			make_case(fn, &c, (int)(i % 6));
			memcpy(g_init, rt_guest_base, MEM);
			one(fn, &c);
		}
}

/*
 * the wrap's own dry path: the game's result kept, memory and registers (the
 * x87 slots too) as the game's alone. The cases are made twice from the same
 * seed: first with the wraps off (a hash of the memory and the registers kept),
 * then with FFXI_MATHFAST_DRY=1's wraps on
 */
struct mf_res {
	Guest g;
	uint64_t h;
};
static uint64_t hash_mem(void)
{
	uint64_t h = 1469598103934665603ull;

	for (uint32_t w = 0; w < MEM; ++w)
		if (w < ESP0 - DEAD || w >= ESP0)
			h = (h ^ rt_guest_base[w]) * 1099511628211ull;
	return h;
}
/*
 * Calls the dry check must compare: those not under 24-bit precision control.
 * A translation whose leaves call the product through its wrap compares more.
 */
static long g_dry_due;

static void dry_pass(long n, struct mf_res *out)
{
	struct mf_case c;
	long k = 0;

	for (uint32_t w = 0; w < MEM; w += 4)
		wr32(w, (uint32_t)rng());
	for (long i = 0; i < n; ++i)
		for (int fn = 0; fn < 5; ++fn, ++k) {
			/* the stack's neighbourhood: new bytes each case */
			for (uint32_t w = ESP0 - 0x40; w < ESP0 + 0x40; w += 4)
				wr32(w, (uint32_t)rng());
			make_case(fn, &c, (int)(i % 6));
			g_dry_due += ((c.cw >> 8) & 3u) != 0;
			memcpy(g_init, rt_guest_base, MEM);
			setup(&out[k].g, &c, fn);
			k_fn[fn](&out[k].g);
			out[k].h = hash_mem();
		}
}
static void dry_battery(long n)
{
	struct mf_res *a =
		(struct mf_res *)malloc(sizeof(struct mf_res) * (size_t)n * 5);
	struct mf_res *b =
		(struct mf_res *)malloc(sizeof(struct mf_res) * (size_t)n * 5);
	if (!a || !b)
		exit(2);
	uint64_t seed = rng_s;

	mathfast_set(0);
	dry_pass(n, a);
	rng_s = seed;
	g_dry_due = 0;
	setenv("FFXI_MATHFAST_DRY", "1", 1);
	setenv("FFXI_MATHFAST", "0", 1);
	mathfast_setup();
	dry_pass(n, b);
	long bad = 0;

	for (long k = 0; k < n * 5; ++k)
		bad += memcmp(&a[k].g, &b[k].g, sizeof(Guest)) != 0 ||
		       a[k].h != b[k].h;
	uint32_t cmp, diff, nano;
	char first[160];

	mathfast_dry_counts(&cmp, &diff, &nano, first, sizeof(first));
	printf("  dry path: %ld cases, %ld left different from the game's alone; %u calls compared inside, %u different, %u NaN payload only%s%s\n",
	       n * 5, bad, cmp, diff, nano, first[0] ? ": " : "", first);
	g_checks += n * 5;
	if (bad || diff || cmp < (uint32_t)g_dry_due) {
		g_fail++;
		printf("FAIL the dry path\n");
	}
	setenv("FFXI_MATHFAST_DRY", "0", 1);
	mathfast_setup(); /* (the dry check off again) */
	mathfast_set(0);
	free(a);
	free(b);
}

static int run_mutations(long n)
{
	int caught_all = 1;
	static const char *const what[] = { "",
					    "a row's sum order",
					    "-sin's sign",
					    "the in-place store order",
					    "a zero's sign in the identity",
					    "a float in a sum" };
	for (int m = 1; m <= 5; ++m) {
		long f0 = g_fail, c0 = g_checks, e0 = g_equal, n0 = g_nan_only;

		mathfast_mut = m;
		g_quiet = 1;
		battery(n);
		mathfast_mut = 0;
		g_quiet = 0;
		long caught = g_fail - f0;

		printf("  mutation %d (%s): %ld of %ld checks differ%s\n", m,
		       what[m], caught, g_checks - c0,
		       caught ? "" : ": NOT CAUGHT");
		g_fail = f0 + (caught ? 0 : 1), g_checks = c0, g_equal = e0,
		g_nan_only = n0; /* (the mutation's failures are the point) */
		if (!caught)
			caught_all = 0;
	}
	return caught_all;
}

/*
 * --bench-run way fn n: n calls of one function (the game's translation, or
 * native), the time of them in ns on stdout; tools/build_wii.py mathfast-test
 * --bench differences two runs (under qemu it counts their instructions
 * instead)
 */
static int bench_run(const char *way, int fn, long n)
{
	struct mf_case c;
	Guest g;

	for (uint32_t w = 0; w < MEM; w += 4)
		wr32(w, (uint32_t)rng());
	make_case(fn, &c, 4);
	c.cw = 0x027f;
	c.b = c.a + 128;
	c.out = c.v + 64;
	put_matrix(c.a, 4);
	put_matrix(c.b, 4);
	{
		/* B a turn: the repeated product stays finite and normal */
		double s = sin(0.3), co = cos(0.3);

		for (int i = 0; i < 16; ++i)
			wr32(c.b + 4u * (uint32_t)i,
			     (i % 5) == 0 ? 0x3f800000u : 0);
		wr32(c.b, asu((float)co));
		wr32(c.b + 4, asu((float)s));
		wr32(c.b + 16, asu((float)-s));
		wr32(c.b + 20, asu((float)co));
		c.ang = asu(0.3f);
	}
	memcpy(g_init, rt_guest_base, MEM);
	mathfast_set(strcmp(way, "game") != 0);
	setup(&g, &c, fn);
	struct timespec t0, t1;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (long i = 0; i < n; ++i) {
		g.esp = ESP0;
		g.ecx = c.a;
		k_fn[fn](&g);
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("%.0f\n", (double)(t1.tv_sec - t0.tv_sec) * 1e9 +
				 (double)(t1.tv_nsec - t0.tv_nsec));
	return 0;
}

int main(int argc, char **argv)
{
	long n = 100000;
	int bench = 0;

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--cases") && i + 1 < argc)
			n = atol(argv[++i]);
		else if (!strcmp(argv[i], "--bench"))
			bench = 1;
	}
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	if (!rt_guest_base)
		return 2;
	(void)bench;
	if (argc > 4 && !strcmp(argv[1], "--bench-run"))
		return bench_run(argv[2], atoi(argv[3]), atol(argv[4]));
	g_checks++;
	if (mathfast_get()) {
		g_fail++;
		printf("FAIL the lever is on before mathfast_set\n");
	}
	printf("mathfast-test: %ld cases a function\n", n);
	battery(n);
	for (int fn = 0; fn < 5; ++fn)
		printf("  %s: %ld checks\n", k_name[fn], g_by_fn[fn]);
	printf("  equal %ld, differing only in a NaN's payload %ld, different %ld\n",
	       g_equal, g_nan_only, g_fail);
	dry_battery(600);
	long mn = n / 2 < 20000 ? 20000 : n / 2;

	if (!run_mutations(mn)) {
		g_fail++;
		printf("FAIL a mutation was not caught\n");
	}
	printf("mathfast-test: %ld checks, %ld failed\n", g_checks, g_fail);
	return g_fail != 0;
}
