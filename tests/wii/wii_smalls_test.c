/*
 * The census smalls: host/uifast.c (kmitem, name2) and host/envfast.c (envget)
 * against the game's own functions as this build's translation has them:
 * tools/build_wii.py smalls-test, on the host and (--be) on 32-bit big-endian
 * PowerPC under qemu-ppc.
 *
 * The translated functions are copied whole from generated/wii-all into the
 * test's folder (build_wii.py smalls_unit; never into the repository) with
 * every function they call, but those the test stands in for: the guest's own
 * steps around KmItem::Proc's tail (f_1021d770, f_1021d990, f_1021d7c0,
 * f_100fc2d0, f_1021ddd0: they log their calls and, the second and the last,
 * change items as the game's do), the glyph work of the nameplate (f_101219a0,
 * f_10121a20) and its draw (f_1000cd00). The device's methods the wrapper
 * reaches through its vtable are an indirect call the test answers, and logs.
 * Guest memory is a flat window with the image's addresses moved into it
 * (rt_reloc_delta), as ftol-test has it.
 *
 * Each case lays out guest memory, runs the translation (f_X_body) on it, puts
 * the memory and registers back, runs the wrap (the very function the DOL sets:
 * rt_wrap_X after the lever's own setter), and compares: the memory the
 * function can write (the item table, the objects, the nameplate's scratch
 * quad), esp, the callee-saved registers, the x87 top and control word, st0
 * where one is returned, al where kmitem returns one, and the calls both made
 * to what the test stands in for, in order, with their this and arguments (the
 * device's SetTransform with the matrix it was given).
 *
 *  - kmitem: random item tables (empty words, bit 0 set and not, sizes up to
 *    255), containers 0..17 and past, the object's byte flags, every stub
 *    answer; then the dry mode (FFXI_KMITEM_DRY=1) over the same: the same
 *    results and no difference reported.
 *  - name2: empty and non-empty strings, the game's gate word, positions with
 *    NaNs, infinities, behind and beside the camera; for an empty string the
 *    translation's own run must show no draw and one SetTransform(WORLD) with
 *    the matrix the wrap sets, the rest of its state unchanged; then the dry
 *    mode.
 *  - envget: (two NaNs are equal: the payload of a product of two is the
 *    compiler's order of the operands) the four getters on every kind (the
 *    refusal path too), 24- and 53-bit control words, x87 tops, settings that
 *    are NaN, infinite, zero, exactly 1, either side of 500 and of 0.8; the dry
 *    mode. The last lines: "smalls-test: <n> checks passed" or the failures'
 *    count.
 */
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "envfast.h"
#include "gthread.h"
#include "guest.h"
#include "runtime.h"
#include "uifast.h"
#include "uifast_core.h"
#include "wii_smalls_test.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

/*
 * A translation made with XI_RECOMP_FRCW=1 (build.h FFXI_FRCW) rounds no result
 * by a 24-bit control word, so its 24-bit rows run at 53 bits with the rounding
 * mode kept.
 */
static unsigned int TEST_CW(unsigned int w)
{
#if defined(FFXI_FRCW)
	if ((w & 0x300u) == 0u)
		w |= 0x200u;
#endif
	return w;
}

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;
__typeof__(rt_lock_contended) rt_lock_contended;
void rt_safepoint(void)
{
}
void rt_log(const char *fmt, ...)
{
	(void)fmt;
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

/* ---- the machine ---- */
enum {
	MEM = 1u << 24,
	HEAP = 0x00800000u,
	HEAP_N = 0x00040000u,
	ESP0 = 0x00c10000u,
	STACK_KEEP = 0x100u, /* the stack above the arguments, compared */
	HEAP2 = 0x00e00000u, /* gheap_alloc's */
};
static uint64_t rng_s = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void)
{
	rng_s ^= rng_s << 13;
	rng_s ^= rng_s >> 7;
	rng_s ^= rng_s << 17;
	return rng_s;
}
static unsigned int rn(unsigned int n)
{
	return (unsigned int)(rng() >> 33) % n;
}
static long g_checks, g_fail;
static Guest *g_cur;
static uint32_t g_heap2;

static void fail(const char *fmt, ...)
{
	if (g_fail++ >= 12)
		return;
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static GuestFn find_fn(uint32_t a)
{
	for (unsigned int i = 0; i < sm_fn_count; ++i)
		if (sm_fns[i].a == a)
			return sm_fns[i].f;
	return NULL;
}

/* the events the stubs and the device's fake methods log, in order */
struct Ev {
	uint32_t id, a, b, c, d;
	uint32_t m[16];
};
enum { EV_MAX = 64 };
static struct Ev g_ev[EV_MAX];
static int g_nev;
static void ev(uint32_t id, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	if (g_nev < EV_MAX) {
		struct Ev *e = &g_ev[g_nev];

		memset(e, 0, sizeof(*e));
		e->id = id;
		e->a = a;
		e->b = b;
		e->c = c;
		e->d = d;
	}
	g_nev++;
}
static uint64_t g_stub; /* the stubs' own randomness, reseeded for each run */
static unsigned int stub_rn(unsigned int n)
{
	g_stub ^= g_stub << 13;
	g_stub ^= g_stub >> 7;
	g_stub ^= g_stub << 17;
	return (unsigned int)(g_stub >> 33) % n;
}
static uint32_t g_zone_ret, g_serial_ret, g_list_ret, g_items_base, g_stub_mut;

/*
 *  a stub changes a byte of the item table when the case asks: as the serial
 *  loop and the resize callback do
 */
static void stub_mutate(void)
{
	if (!g_stub_mut || !g_items_base)
		return;
	for (int i = 0; i < 6; ++i) {
		uint32_t o =
			KM_TABLE + stub_rn(KM_CONTS * KM_SLOTS * KM_ITEM_BYTES);
		wr8(g_items_base + o, (uint8_t)stub_rn(256));
	}
}
void f_1021d770(Guest *g)
{
	ev(1, g->ecx, 0, 0, 0);
	g->eax = g_zone_ret;
	g->esp += 4;
}
void f_1021d990(Guest *g)
{
	ev(2, g->ecx, 0, 0, 0), stub_mutate(), g->eax = g_serial_ret,
					       g->esp += 4;
}
void f_1021d7c0(Guest *g)
{
	ev(3, rt_arg(g, 0), 0, 0, 0);
	g->eax = g_list_ret;
	g->esp += 4;
}
void f_100fc2d0(Guest *g)
{
	ev(4, rt_arg(g, 0), 0, 0, 0);
	g->esp += 4;
}
void f_1021ddd0(Guest *g)
{
	ev(5, g->ecx, rt_arg(g, 0), rt_arg(g, 1), rt_arg(g, 2)), stub_mutate(),
		g->esp += 16;
}
void f_1000cd00(Guest *g)
{
	ev(6, rt_arg(g, 0), rt_arg(g, 1), rt_arg(g, 2), rt_arg(g, 3));
	g->esp += 20;
}
void f_101219a0(Guest *g)
{
	ev(7, g->ecx, 0, 0, 0);
	g->esp += 24;
}
void f_10121a20(Guest *g)
{
	ev(8, g->ecx, 0, 0, 0);
	g->eax = 0;
	g->esp += 16;
}

enum {
	FAKE_VT = 0x7f000000u,
	FAKE_SETTRANSFORM = FAKE_VT + 0x94,
	FAKE_RS = FAKE_VT + 0xc8,
	FAKE_TSS = FAKE_VT + 0x130
};
void rt_call_indirect(Guest *g, uint32_t t)
{
	if (t == FAKE_SETTRANSFORM) {
		/*
		 *  (the matrix's address differs by run: its words are
		 *  logged)
		 */
		ev(10, rt_arg(g, 0), rt_arg(g, 1), 0, 0);
		if (g_nev <= EV_MAX)
			for (int i = 0; i < 16; ++i)
				g_ev[g_nev - 1].m[i] = rd32(
					rt_arg(g, 2) + 4u * (unsigned int)i);
		g->eax = 0;
		g->esp += 16;
		return;
	}
	if (t == FAKE_RS || t == FAKE_TSS) {
		ev(11, t, rt_arg(g, 0), rt_arg(g, 1), rt_arg(g, 2)),
			g->eax = 0, g->esp += t == FAKE_RS ? 16 : 12;
		return;
	}
	GuestFn f = find_fn(t - rt_reloc_delta);

	if (!f) {
		fprintf(stderr, "smalls-test: an indirect call to %08x\n", t);
		exit(2);
	}
	f(g);
}

uint32_t guest_call_full(uint32_t fn, int regs, uint32_t ecx, uint32_t edx,
			 unsigned int nargs, const uint32_t *args,
			 uint32_t *edx_out, double *st0_out)
{
	Guest *g = g_cur;
	Guest saved = *g;
	uint32_t sp = g->esp - 4u * nargs;

	for (unsigned int i = 0; i < nargs; ++i)
		wr32(sp + 4u * i, args[i]);
	sp -= 4;
	wr32(sp, 0xFEEDF00Du);
	g->esp = sp;
	if (regs >= 1)
		g->ecx = ecx;
	if (regs >= 2)
		g->edx = edx;
	GuestFn f = find_fn(fn - rt_reloc_delta);

	if (!f) {
		fprintf(stderr, "smalls-test: a guest call to %08x\n", fn);
		exit(2);
	}
	f(g);
	uint32_t eax = g->eax;

	if (edx_out)
		*edx_out = g->edx;
	if (st0_out)
		*st0_out = g->st[g->top & 7u];
	uint16_t fcw = g->fcw;
	*g = saved;
	g->fcw = fcw;
	return eax;
}
uint32_t guest_call(uint32_t fn, unsigned int nargs, const uint32_t *args)
{
	return guest_call_full(fn, 0, 0, 0, nargs, args, NULL, NULL);
}
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned int nargs,
			const uint32_t *args)
{
	return guest_call_full(fn, 1, self, 0, nargs, args, NULL, NULL);
}
uint32_t gheap_alloc(uint32_t size, int zero)
{
	uint32_t p = HEAP2 + g_heap2;

	g_heap2 += (size + 15u) & ~15u;
	if (zero)
		memset(rt_guest_base + p, 0, size);
	return p;
}

/* ---- the regions compared, and the case's random state ---- */
static const uint32_t g_rg[][2] = {
	/* (the arguments' own slots, below, the translation may use) */
	{ HEAP, HEAP_N },
	{ ESP0 + 0x20, STACK_KEEP },
};
#define RG_N (ARRAY_SIZE(g_rg))
/*  the image's words the case's function can write (the scratch quad) */
static uint32_t g_rg_extra_lo, g_rg_extra_n;
static unsigned char *g_init, *g_post;
static uint32_t g_snap_n;
static void snap_bytes(void)
{
	g_snap_n = 0;
	for (unsigned int i = 0; i < RG_N; ++i)
		g_snap_n += g_rg[i][1];
	g_snap_n += g_rg_extra_n;
}
static void rg_out(unsigned char *dst)
{
	for (unsigned int i = 0; i < RG_N; ++i) {
		memcpy(dst, rt_guest_base + g_rg[i][0], g_rg[i][1]);
		dst += g_rg[i][1];
	}
	if (g_rg_extra_n)
		memcpy(dst,
		       rt_guest_base +
			       (uint32_t)(g_rg_extra_lo + rt_reloc_delta),
		       g_rg_extra_n);
}
static void rg_in(const unsigned char *src)
{
	for (unsigned int i = 0; i < RG_N; ++i) {
		memcpy(rt_guest_base + g_rg[i][0], src, g_rg[i][1]);
		src += g_rg[i][1];
	}
	if (g_rg_extra_n)
		memcpy(rt_guest_base +
			       (uint32_t)(g_rg_extra_lo + rt_reloc_delta),
		       src, g_rg_extra_n);
}

static void put_regs(Guest *g, uint32_t ecx, unsigned int top, unsigned int cw,
		     uint64_t r)
{
	memset(g, 0, sizeof(*g));
	g->eax = (uint32_t)r, g->ecx = ecx, g->edx = (uint32_t)(r >> 16),
	g->ebx = (uint32_t)(r >> 24);
	g->esi = (uint32_t)(r >> 3), g->edi = (uint32_t)(r >> 5),
	g->ebp = 0x7000u + (uint32_t)(r & 0xff0u);
	g->esp = ESP0;
	g->top = top & 7u;
	g->fcw = (uint16_t)cw;
	for (unsigned int i = 0; i < 8; ++i)
		g->st[i] = (double)i + 0.5;
}

static void imgf(uint32_t a, uint32_t bits)
{
	wr32(a + rt_reloc_delta, bits);
} /* a word of the image */
static void fill_random(uint32_t a, uint32_t n)
{
	for (uint32_t i = 0; i < n; ++i)
		rt_guest_base[a + i] = (unsigned char)(rng() >> 11);
}

/*
 *  a float of the kinds the game's settings and a real scene have, and the ones
 *  that break comparisons
 */
static uint32_t pool_bits(void)
{
	static const float p[] = {
		0.f,	     1.f,    0.5f,   2.f,     0.8f,	  0.79999995f,
		0.80000013f, 0.1f,   0.3f,   0.99f,   1.0000001f, 0.9999999f,
		1.5f,	     100.f,  300.f,  400.f,   499.99997f, 500.f,
		500.00003f,  1000.f, 1e10f,  -1.f,    -0.5f,	  -500.f,
		0.25f,	     0.6f,   0.7f,   128.f,   255.f,	  1e-40f,
		-1e-40f,     3e38f,  -3e38f, 0.0039f, 2000.f,	  50.f,
		12.f,	     0.05f
	};
	unsigned int k = rn(8);
	uint32_t b;

	if (k == 0)
		return (uint32_t)
			rng(); /* any bits: NaNs, infinities, denormals */
	if (k == 1) {
		static const uint32_t sp[] = { 0x7fc00000u, 0xffc00000u,
					       0x7f800000u, 0xff800000u,
					       0x80000000u, 0x7fa00001u };
		return sp[rn(6)];
	}
	float f = p[rn(ARRAY_SIZE(p))];

	memcpy(&b, &f, 4);
	return b;
}
static uint32_t unit_bits(void) /* a colour channel: mostly [0, 1.2] */
{
	unsigned int k = rn(10);

	if (k < 7) {
		float f = (float)rn(1300) / 1000.0f;
		uint32_t b;

		memcpy(&b, &f, 4);
		return b;
	}
	return pool_bits();
}

static unsigned int pick_cw(void)
{
	static const unsigned int cws[] = { 0x027f, 0x007f, 0x037f,
					    0x027f, 0x007f, 0x0c7f };
	return TEST_CW(cws[rn(ARRAY_SIZE(cws))]);
}

static int same_events(const struct Ev *a, int na, const struct Ev *b, int nb)
{
	if (na != nb || na > EV_MAX)
		return 0;
	for (int i = 0; i < na; ++i)
		if (memcmp(&a[i], &b[i], sizeof(a[i])) != 0)
			return 0;
	return 1;
}

/*
 *  the common run: the translation, the memory put back, the wrap; what is
 *  compared is the caller's `cmp`'s
 */
struct Run {
	GuestFn orig, wrap;
	uint32_t ecx;
	unsigned int top, cw;
	uint64_t r;
	int ret_st0; /* the function returns st0 */
	int check_al; /* ... al */
	/*
	 *  the stubs' calls compared (not in the dry check of kmitem: its
	 *  prefix runs twice)
	 */
	int events;
	unsigned int argbytes;
	uint64_t seed; /* the stubs' */
	const char *name;
	uint32_t args[6];
	unsigned int nargs;
};
static struct Ev g_ev_a[EV_MAX];
static int g_nev_a;
/* The run is expected to differ (the gate's skipped work). */
static int g_expect_diff;
static long g_expect_n, g_expect_seen;

static void do_run(const struct Run *ru)
{
	Guest a, b;

	/*
	 * the translation (the stack below esp, the callee's own frame,
	 * restored for the wrap: a kind it leaves to the game reads it
	 * uninitialised)
	 */
	unsigned char stk[0x1000];

	memcpy(stk, rt_guest_base + ESP0 - sizeof(stk), sizeof(stk));
	rg_out(g_init);
	put_regs(&a, ru->ecx, ru->top, ru->cw, ru->r);
	wr32(ESP0, 0x10000123u);
	for (unsigned int i = 0; i < ru->nargs; ++i)
		wr32(ESP0 + 4 + 4 * i, ru->args[i]);
	g_cur = &a;
	g_stub = ru->seed;
	g_nev = 0;
	ru->orig(&a);
	rg_out(g_post);
	memcpy(g_ev_a, g_ev, sizeof(g_ev_a));
	g_nev_a = g_nev;
	/* the wrap, on the same memory */
	rg_in(g_init);
	memcpy(rt_guest_base + ESP0 - sizeof(stk), stk, sizeof(stk));
	put_regs(&b, ru->ecx, ru->top, ru->cw, ru->r);
	wr32(ESP0, 0x10000123u);
	for (unsigned int i = 0; i < ru->nargs; ++i)
		wr32(ESP0 + 4 + 4 * i, ru->args[i]);
	g_cur = &b;
	g_stub = ru->seed;
	g_nev = 0;
	ru->wrap(&b);
	g_checks++;
	int bad = 0;

	bad |= a.esp != b.esp || a.esp != ESP0 + 4 + ru->argbytes;
	bad |= a.ebx != b.ebx || a.esi != b.esi || a.edi != b.edi ||
	       a.ebp != b.ebp;
	bad |= a.top != b.top || a.fcw != b.fcw;
	if (ru->ret_st0)
		bad |= (memcmp(&a.st[a.top & 7u], &b.st[b.top & 7u],
			       sizeof(double)) != 0 &&
			!(a.st[a.top & 7u] != a.st[a.top & 7u] &&
			  b.st[b.top & 7u] != b.st[b.top & 7u])) ||
		       a.top != ((((unsigned int)ru->top) - 1u) & 7u);
	else
		bad |= a.top != (ru->top & 7u);
	if (ru->check_al)
		bad |= (a.eax & 0xffu) != (b.eax & 0xffu);
	unsigned char *now = (unsigned char *)malloc(g_snap_n);

	rg_out(now);
	long first = -1;

	for (uint32_t i = 0; i < g_snap_n && first < 0; ++i)
		if (now[i] != g_post[i]) {
			/*
			 * (envget's: two NaNs are equal, as in the doc above:
			 * which operand's payload a product of two passes on is
			 * the compiler's order of the operands, in either
			 * build; the regions are whole words)
			 */
			uint32_t w = i & ~3u, x, y;

			memcpy(&x, g_post + w, 4);
			memcpy(&y, now + w, 4);
			if (ru->name && !strncmp(ru->name, "env_", 4) &&
			    w + 4 <= g_snap_n &&
			    (x & 0x7f800000u) == 0x7f800000u &&
			    (x & 0x007fffffu) &&
			    (y & 0x7f800000u) == 0x7f800000u &&
			    (y & 0x007fffffu)) {
				i = w + 3;
				continue;
			}
			first = (long)i;
		}
	bad |= first >= 0;
	if (first >= 0 && g_fail < 12 && !g_expect_diff) {
		uint32_t off = (uint32_t)first;
		unsigned int k = 0;

		while (k < RG_N && off >= g_rg[k][1]) {
			off -= g_rg[k][1];
			++k;
		}
		printf("  first byte differing: %s +%x: translation %02x, wrap %02x\n",
		       k < RG_N ? "region" : "scratch",
		       k < RG_N ? g_rg[k][0] + off : off, g_post[first],
		       now[first]);
	}
	if (first >= 0 && g_fail < 4 && !strcmp(ru->name, "env_light")) {
		uint32_t rec =
			(HEAP + 0x2000u) + (ru->args[1] == 0 ? 0x104u : 0x84u);
		printf("  kind %u rgb %08x %08x %08x gate %08x out game %08x wrap %08x u16 %04x %04x %04x\n",
		       ru->args[1], rd32(rec), rd32(rec + 4), rd32(rec + 8),
		       rd32(FFXI_ENV_GATE + rt_reloc_delta),
		       *(uint32_t *)(g_post), *(uint32_t *)(now), 0, 0, 0);
	}
	free(now);
	if (ru->events)
		bad |= !same_events(g_ev_a, g_nev_a, g_ev, g_nev);
	if (g_expect_diff) {
		/*
		 *  (the gate's own check: a case the gate must skip although
		 *  the tail would change it; a difference expected)
		 */
		g_expect_n++;
		g_expect_seen += bad != 0;
		return;
	}
	if (bad)
		fail("FAIL %s: top %u cw %04x: esp %08x/%08x top %u/%u eax %08x/%08x st0 %.9g/%.9g events %d/%d",
		     ru->name, ru->top, ru->cw, a.esp, b.esp, a.top, b.top,
		     a.eax, b.eax, a.st[a.top & 7u], b.st[b.top & 7u], g_nev_a,
		     g_nev);
}

/* ---- kmitem ---- */
enum { KM_B = HEAP + 0x1000, KM_SELF = HEAP + 0x30000 };
/*
 *  The dry check's run: it runs the game's prefix twice, so the stubs' calls
 *  are not compared.
 */
static int g_km_dry_run;
/*
 *  The gate's run (FFXI_KMITEM_GATE): quiescent cases where the update count is
 *  unchanged.
 */
static int g_km_gate_run;
static long g_km_gate_same;
static void km_case(struct Run *ru)
{
	const uint32_t B = KM_B;

	memset(rt_guest_base + HEAP, 0, HEAP_N);
	fill_random(B, 0x1c000);
	const int conts = KM_CONTS * KM_SLOTS;

	for (int i = 0; i < conts; ++i) {
		uint32_t p = B + KM_TABLE + (uint32_t)i * KM_ITEM_BYTES;

		if (rn(3) == 0)
			wr16(p, 0);
		else if (rn(30) == 0)
			wr16(p, 0xffff);
		wr32(p + 0x28,
		     (uint32_t)rng() & (rn(3) ? 0xffffffffu : 0xfffffffeu));
	}
	for (int c = 0; c < 64; ++c)
		wr8(B + KM_SIZES + (uint32_t)c,
		    (uint8_t)(rn(10) == 0 ? rn(256) : rn(82)));
	uint32_t cont = rn(8) == 0 ? KM_CONTS + rn(20) : rn(KM_CONTS);

	wr32(FFXI_KM_ITEMS + rt_reloc_delta, rn(16) == 0 ? 0 : B);
	g_items_base = rd32(FFXI_KM_ITEMS + rt_reloc_delta);
	wr32(KM_SELF, cont);
	wr8(KM_SELF + 4, (uint8_t)(rn(8) == 0 ? rn(3) : 1));
	wr8(KM_SELF + 5, (uint8_t)(rn(5) != 0));
	wr8(KM_SELF + 6, (uint8_t)rn(2));
	wr32(KM_SELF + 8, rn(4) ? rn(90) : rn(2000));
	wr32(KM_SELF + 0x14, (uint32_t)rng());
	wr32(B + KM_SERIAL, (uint32_t)rng());
	g_zone_ret = rn(10) == 0 ? (rn(2) ? 0u : 0x100u | 1u) : 1u;
	g_serial_ret = rn(8) == 0 ? 0u : 1u;
	g_list_ret = rn(3) == 0;
	g_stub_mut = rn(2);
	/*
	 *  the count's callback: an old count above the new one most of the
	 *  time the flags allow
	 */
	if (rn(2)) {
		uint32_t n = rd8(B + KM_SIZES + cont), e = 0;

		for (uint32_t s = 1; s < n && s < KM_SLOTS; ++s)
			e += rd16(B + KM_TABLE +
				  (cont * KM_SLOTS + s) * KM_ITEM_BYTES) == 0;
		wr32(KM_SELF + 8, e + rn(3));
	}
	if (rn(3) == 0)
		wr32(KM_SELF + 0x14, rd32(B + KM_SERIAL));
	ru->ecx = KM_SELF, ru->nargs = 0, ru->argbytes = 0, ru->ret_st0 = 0,
	ru->check_al = 1, ru->events = !g_km_dry_run;
	if (g_km_dry_run)
		g_stub_mut = 0;
	ru->name = "kmitem";
	g_expect_diff = 0;
	if (g_km_gate_run && rd32(KM_SELF + 0x14) == rd32(B + KM_SERIAL) &&
	    g_items_base && rd8(KM_SELF + 4) == 1 &&
	    (g_zone_ret & 0xffu) == 1u && (g_serial_ret & 0xffu) == 1u) {
		/*
		 * the update count unchanged at entry: the PS2's gate returns.
		 * The case made quiescent as the PS2's rule assumes (no bit 0
		 * set, slot 0 not empty, the empty count the one kept, the
		 * serial loop not run), so the gate must give the translation's
		 * every byte; one case in five left as it is, where the gate
		 * must differ whenever the tail had work
		 */
		g_km_gate_same++;
		if (rn(5) == 0) {
			uint32_t n = 0;

			for (uint32_t s = 0; s < KM_SLOTS; ++s) {
				const uint32_t p = km_item_addr(B, cont, s);

				n += (rd32(p + 0x28) & 1u) ||
				     (s == 0 && rd16(p) == 0);
			}
			uint32_t e = 0, a = B + KM_TABLE1 + cont * 3564u;

			for (uint32_t bl = 1; bl < rd8(B + KM_SIZES + cont);
			     ++bl, a += KM_ITEM_BYTES)
				e += rd16(a) == 0;
			g_stub_mut = 0,
			g_expect_diff = n != 0 || e != rd32(KM_SELF + 8);
			return;
		}
		g_stub_mut = 0;
		for (uint32_t s = 0; s < KM_SLOTS; ++s) {
			const uint32_t p = km_item_addr(B, cont, s);

			wr32(p + 0x28, rd32(p + 0x28) & ~1u);
			if (s == 0 && rd16(p) == 0)
				wr16(p, 1);
		}
		uint32_t e = 0, a = B + KM_TABLE1 + cont * 3564u;

		for (uint32_t bl = 1; bl < rd8(B + KM_SIZES + cont);
		     ++bl, a += KM_ITEM_BYTES)
			e += rd16(a) == 0;
		wr32(KM_SELF + 8, e);
	}
}

static void km_cases(int n)
{
	g_rg_extra_n = 0;
	snap_bytes();
	for (int i = 0; i < n; ++i) {
		struct Run ru = { .orig = f_1021dad0_body,
				  .wrap = rt_wrap_km_proc,
				  .top = rn(8),
				  .cw = pick_cw(),
				  .r = rng(),
				  .seed = rng() };
		km_case(&ru);
		/*
		 *  the item table's cont >= 18 reaches past the 18 containers'
		 *  bytes: both runs read the same random bytes
		 */
		do_run(&ru);
	}
}

/* ---- name2 ---- */
enum {
	N2_D = HEAP + 0x4000,
	N2_IDEV = HEAP + 0x8000,
	N2_VT = HEAP + 0x8100,
	N2_CAM = HEAP + 0x9000,
	N2_POS = HEAP + 0xa000,
	N2_STR = HEAP + 0xa100,
	N2_SELF = HEAP + 0xa200
};
static int g_n2_empty, g_n2_empty_ok, g_n2_draws_in_empty, g_n2_st_in_empty;
static uint32_t f2bits(float f)
{
	uint32_t b;

	memcpy(&b, &f, 4);
	return b;
}
static uint32_t pos_bits(int k)
{
	unsigned int c = rn(24);

	if (c == 0)
		return 0x7fc00000u;
	if (c == 1)
		return 0x7f800000u;
	if (c == 2)
		return 0xff800000u;
	if (c == 3)
		return (uint32_t)rng();
	float v = ((float)rn(20000) - 10000.0f) / (k == 1 ? 1000.0f : 100.0f);

	return f2bits(v);
}
static void n2_case(struct Run *ru)
{
	memset(rt_guest_base + HEAP, 0, HEAP_N);
	fill_random(N2_D, 0x1000);
	wr32(FFXI_SCENE_DEV + rt_reloc_delta, N2_D);
	wr32(N2_D + 0xc, N2_IDEV);
	wr32(N2_IDEV, N2_VT);
	wr32(N2_VT + 0x94, FAKE_SETTRANSFORM), wr32(N2_VT + 0xc8, FAKE_RS),
		wr32(N2_VT + 0x130, FAKE_TSS);
	wr8(N2_D + 0x158, (uint8_t)rn(3));
	{
		uint32_t vp = N2_D + 0x98 + (uint32_t)rd8(N2_D + 0x158) * 24;

		wr32(vp + 8, 320 + rn(1600));
		wr32(vp + 0xc, 240 + rn(900));
	}
	for (int i = 0; i < 16; ++i) {
		wr32(N2_D + 0x97c + 4u * (unsigned int)i,
		     pos_bits(1)); /* the view */
		wr32(N2_D + 0x9bc + 4u * (unsigned int)i,
		     pos_bits(1)); /* the projection */
	}
	wr32(0x10457aacu + rt_reloc_delta, N2_CAM);
	wr16(N2_CAM + 0x18, (uint16_t)(320 + rn(1600)));
	wr16(N2_CAM + 0x1a, (uint16_t)(240 + rn(900)));
	wr32(N2_POS, pos_bits(0)), wr32(N2_POS + 4, pos_bits(0)),
		wr32(N2_POS + 8, pos_bits(0));
	const unsigned int kind = rn(10);
	uint32_t str = N2_STR;

	if (kind < 6) {
		wr8(N2_STR, 0);
		fill_random(N2_STR + 1, 16);
	} else if (kind < 9) {
		unsigned int len = 1 + rn(12);

		for (unsigned int i = 0; i < len; ++i)
			wr8(N2_STR + i, (uint8_t)(0x20 + rn(0x70)));
		wr8(N2_STR + len, 0);
	} else
		str = 0;
	/*
	 *  the scratch quad f_10086900 writes inside its glyph loop
	 *  (0x103592e0..): random, so a stray write shows
	 */
	fill_random(g_rg_extra_lo + rt_reloc_delta, g_rg_extra_n);
	for (uint32_t a = 0x1032b3c8u; a <= 0x1032e448u; a += 0x20)
		imgf(a, rn(3) ? f2bits((float)rn(2000) / 100.0f) :
				(uint32_t)rng());
	wr16(N2_SELF + 0xb2, (uint16_t)(rn(5) == 0 ? 1 + rn(5) : 0));
	wr32(0x104e2db0u + rt_reloc_delta,
	     rn(2)); /* (the glyph tables' object: stubs) */
	ru->ecx = N2_SELF, ru->nargs = 3, ru->argbytes = 12, ru->ret_st0 = 0,
	ru->events = 1;
	ru->args[0] = N2_POS, ru->args[1] = str,
	ru->args[2] = f2bits((float)rn(300) / 100.0f);
	ru->name = "name2";
}

static void n2_cases(int n)
{
	g_rg_extra_lo = 0x103592e0u;
	g_rg_extra_n = 0x40;
	snap_bytes();
	for (int i = 0; i < n; ++i) {
		struct Run ru = { .orig = f_100d08b0_body,
				  .wrap = rt_wrap_name2_line,
				  .top = rn(8),
				  .cw = pick_cw(),
				  .r = rng(),
				  .seed = rng() };
		n2_case(&ru);
		const int empty = rd16(N2_SELF + 0xb2) == 0 && ru.args[1] &&
				  rd8(ru.args[1]) == 0 &&
				  rd32(FFXI_SCENE_DEV + rt_reloc_delta);
		do_run(&ru);
		if (empty) {
			/*
			 *  the translation's own run: what an empty string does
			 *  (g_ev_a is its log)
			 */
			int st = 0, dr = 0, other = 0;

			for (int k = 0; k < g_nev_a; ++k)
				st += g_ev_a[k].id == 10,
					dr += g_ev_a[k].id == 6,
					other += g_ev_a[k].id != 10 &&
						 g_ev_a[k].id != 6;
			g_n2_empty++;
			g_n2_draws_in_empty += dr;
			g_n2_st_in_empty += st;
			if (st == 1 && dr == 0 && other == 0 &&
			    g_ev_a[0].b == 0x100u)
				g_n2_empty_ok++;
			/* the matrix it set is the wrap's */
			uint32_t m[16],
				p3[3] = { rd32(N2_POS), rd32(N2_POS + 4),
					  rd32(N2_POS + 8) };
			n2_matrix(m, p3);
			g_checks++;
			if (st == 1 && memcmp(m, g_ev_a[0].m, sizeof(m)) != 0)
				fail("FAIL name2: the translation's matrix is not identity and the position");
		}
	}
}

/* ---- envget ---- */
enum {
	E_T = HEAP + 0x2000,
	E_REC = HEAP + 0x3000,
	E_AREA = HEAP + 0x3400,
	E_ENV = HEAP + 0x3800,
	E_DEV = HEAP + 0x4000
};
static void env_case(uint32_t *kind_out)
{
	memset(rt_guest_base + HEAP, 0, HEAP_N);
	fill_random(E_T - 0x40, 0x600);
	wr32(E_T - 0x1c, rn(12) ? 1 : rn(4));
	wr32(E_T + 0x18, rn(8) ? E_REC : 0);
	wr32(E_T + 0x1c, rn(8) ? E_AREA : 0);
	wr32(E_AREA + 0xc, pool_bits());
	for (unsigned int o = 0x1c; o <= 0x20; o += 4)
		wr32(E_REC + o,
		     rn(3) ? f2bits((float)rn(40000) / 100.0f) : pool_bits());
	for (unsigned int o = 0x3c; o <= 0x40; o += 4)
		wr32(E_REC + o,
		     rn(3) ? f2bits((float)rn(40000) / 100.0f) : pool_bits());
	for (unsigned int o = 0; o < 12; o += 4) {
		wr32(E_T + 0x84 + o, unit_bits()),
			wr32(E_T + 0x104 + o, unit_bits()),
			wr32(E_T + 0x114 + o, unit_bits());
	}
	if (rn(3) == 0) /* a light all below 0.8, the scaled path */
		for (unsigned int o = 0; o < 12; o += 4) {
			wr32(E_T + 0x84 + o, f2bits((float)rn(800) / 1000.0f));
			wr32(E_T + 0x104 + o, f2bits((float)rn(800) / 1000.0f));
		}
	wr32(E_T + 0x1d0, pool_bits());
	wr32(FFXI_SCENE_ENV + rt_reloc_delta, rn(8) ? E_ENV : 0);
	wr32(E_ENV + 0x1d4, pool_bits());
	wr32(FFXI_SCENE_DEV + rt_reloc_delta, E_DEV);
	wr16(E_DEV + 0x1f4 + 0xf4,
	     (uint16_t)(rn(2) ? rn(65536) : 0x1000 + rn(0x400)));
	wr16(E_DEV + 0x1f4 + 0x2ec,
	     (uint16_t)(rn(2) ? rn(65536) : 0x1000 + rn(0x400)));
	wr16(E_DEV + 0x1f4 + 0x504,
	     (uint16_t)(rn(2) ? rn(65536) : 0x1000 + rn(0x400)));
	imgf(FFXI_ENV_K_A, pool_bits()), imgf(FFXI_ENV_K_B, pool_bits()),
		imgf(FFXI_ENV_K_C, pool_bits()),
		imgf(FFXI_ENV_K_D, pool_bits());
	if (rn(3) == 0)
		imgf(FFXI_ENV_K_A, f2bits(1.0f)),
			imgf(FFXI_ENV_K_B, f2bits(1.0f));
	imgf(FFXI_ENV_GATE, rn(4) ? 0x44f1002au : 0);
	static const uint32_t kinds[] = { 0, 1, 0, 1, 0, 1, 2, 5, 0xffffffffu };
	*kind_out = kinds[rn(ARRAY_SIZE(kinds))];
}

static void env_cases(int n)
{
	g_rg_extra_n = 0;
	snap_bytes();
	for (int i = 0; i < n; ++i) {
		uint32_t kind;

		env_case(&kind);
		const unsigned int top = rn(8), cw = pick_cw();
		const uint64_t r = rng(), seed = rng();
		struct Run ru = { .ecx = E_T,
				  .top = top,
				  .cw = cw,
				  .r = r,
				  .seed = seed,
				  .events = 1 };
		switch (i % 4) {
		case 0:
			ru.orig = f_1018a6f0_body, ru.wrap = rt_wrap_env_fog,
			ru.nargs = 4, ru.argbytes = 16, ru.name = "env_fog";
			ru.args[0] = HEAP + 0x6000, ru.args[1] = HEAP + 0x6010,
			ru.args[2] = HEAP + 0x6020, ru.args[3] = kind;
			break;
		case 1:
			ru.orig = f_1018a880_body, ru.wrap = rt_wrap_env_dist,
			ru.nargs = 1, ru.argbytes = 4, ru.ret_st0 = 1,
			ru.name = "env_dist";
			ru.args[0] = kind;
			break;
		case 2:
			ru.orig = f_1018a3d0_body, ru.wrap = rt_wrap_env_light,
			ru.nargs = 2, ru.argbytes = 8, ru.name = "env_light";
			ru.args[0] = HEAP + 0x6000;
			ru.args[1] = kind;
			break;
		default:
			ru.orig = f_1018cec0_body, ru.wrap = rt_wrap_env_clip,
			ru.nargs = 1, ru.argbytes = 4, ru.ret_st0 = 1,
			ru.name = "env_clip";
			ru.args[0] = kind;
			break;
		}
		do_run(&ru);
	}
}

int main(int argc, char **argv)
{
	int quick = argc > 1 && !strcmp(argv[1], "quick");

	rt_guest_base = (unsigned char *)calloc(1, MEM);
	if (!rt_guest_base)
		return 2;
	/* the image's 0x10xxxxxx at 0x00xxxxxx of the window */
	rt_reloc_delta = 0xF0000000u;
	/* the image's constants the functions read */
	imgf(0x1032a61cu, f2bits(1.0f)), imgf(0x1032a5d8u, 0),
		imgf(0x1032aa08u, f2bits(0.5f)),
		imgf(FFXI_ENV_K_255, f2bits(255.0f));
	imgf(FFXI_ENV_K_128, f2bits(128.0f)),
		imgf(FFXI_ENV_K_FAR, f2bits(500.0f)),
		imgf(FFXI_ENV_K_08, f2bits(0.8f));
	imgf(FFXI_ENV_K_U16, 0x381333c6u);
	imgf(FFXI_KM_F_TRUE, 0x00c301b0u); /* f_1021d2c0: mov al, 1; ret */
	g_init = (unsigned char *)malloc(HEAP_N + 0x4000 + STACK_KEEP + 0x100);
	g_post = (unsigned char *)malloc(HEAP_N + 0x4000 + STACK_KEEP + 0x100);

	/* The levers: off, the wraps are NULL and the game's functions run. */
	uifast_setup();
	envfast_setup();
	g_checks += 4;
	if (rt_wrap_km_proc || rt_wrap_name2_line || rt_wrap_env_fog ||
	    rt_wrap_env_dist || rt_wrap_env_light || rt_wrap_env_clip)
		fail("FAIL a wrap is set before its lever");
	if (kmitem_get() || name2_get() || envfast_get())
		fail("FAIL a lever reads on before it is set");
	if (kmitem_set(1) < 0 || name2_set(1) < 0 || envfast_set(1) < 0 ||
	    !rt_wrap_km_proc || !rt_wrap_name2_line || !rt_wrap_env_fog ||
	    !rt_wrap_env_dist || !rt_wrap_env_light || !rt_wrap_env_clip)
		fail("FAIL a lever does not set its wrap");
	if (!kmitem_get() || !name2_get() || !envfast_get())
		fail("FAIL a lever does not read on");

	/* ---- native against the translation */
	km_cases(quick ? 400 : 6000);
	printf("kmitem: %ld checks so far, %ld failures\n", g_checks, g_fail);
	n2_cases(quick ? 600 : 6000);
	printf("name2: %ld checks so far, %ld failures; empty strings %d: the translation's run set the world matrix once and drew nothing in %d of them (draws in all: %d)\n",
	       g_checks, g_fail, g_n2_empty, g_n2_empty_ok,
	       g_n2_draws_in_empty);
	if (g_n2_empty < 100 || g_n2_empty_ok != g_n2_empty)
		fail("FAIL name2: an empty string did more than one SetTransform(WORLD) or drew, or too few cases");
	env_cases(quick ? 4000 : 60000);
	printf("envget: %ld checks so far, %ld failures\n", g_checks, g_fail);

	/*
	 * The PS2's gate: with the update count unchanged the tail is left out;
	 * exact where nothing changed.
	 */
	kmitem_set(0);
	g_checks += 2;
	if (kmgate_get() || kmgate_set(1) < 0 || !rt_wrap_km_proc ||
	    !kmgate_get())
		fail("FAIL the kmgate lever does not set the wrap");
	{
		long f0 = g_fail, e0 = g_expect_n;

		g_km_gate_run = 1;
		km_cases(quick ? 800 : 12000);
		g_km_gate_run = 0;
		g_expect_diff = 0;
		printf("kmgate: %ld cases at an unchanged update count, %ld left with work for the tail of which the gate differed in %ld; %ld failures\n",
		       g_km_gate_same, g_expect_n - e0, g_expect_seen,
		       g_fail - f0);
		g_checks++;
		if (g_km_gate_same < 50 || g_expect_seen != g_expect_n - e0 ||
		    g_expect_n == e0)
			fail("FAIL kmgate: too few gated cases, or the gate did not skip a tail that had work");
	}
	kmgate_set(0);
	g_checks++;
	if (rt_wrap_km_proc)
		fail("FAIL the kmgate lever does not clear the wrap");

	/* ---- off again: the wraps are NULL */
	kmitem_set(0);
	name2_set(0);
	envfast_set(0);
	g_checks++;
	if (rt_wrap_km_proc || rt_wrap_name2_line || rt_wrap_env_fog ||
	    rt_wrap_env_dist || rt_wrap_env_light || rt_wrap_env_clip)
		fail("FAIL a wrap is still set after its lever is 0");

	/* The dry checks: the game's result, and no difference reported. */
	setenv("FFXI_KMITEM_DRY", "1", 1), setenv("FFXI_NAME2_DRY", "1", 1),
		setenv("FFXI_ENVGET_DRY", "1", 1);
	uifast_setup();
	envfast_setup();
	g_checks++;
	if (kmitem_set(0) != -2 || name2_set(0) != -2 || envfast_set(0) != -2)
		fail("FAIL the dry check does not hold its lever");
	{
		long f0 = g_fail;

		g_km_dry_run = 1;
		km_cases(quick ? 400 : 3000);
		g_km_dry_run = 0;
		n2_cases(quick ? 600 : 3000);
		env_cases(quick ? 4000 : 30000);
		printf("dry: %u calls compared, %u differences, %ld failures against the translation\n",
		       uifast_dry_calls() + envfast_dry_calls(),
		       uifast_dry_bad() + envfast_dry_bad(), g_fail - f0);
		g_checks++;
		if (uifast_dry_bad() || envfast_dry_bad() ||
		    !uifast_dry_calls() || !envfast_dry_calls())
			fail("FAIL the dry check reports a difference or ran nothing");
	}
	if (g_fail)
		return printf("smalls-test: %ld of %ld checks FAILED\n", g_fail,
			      g_checks),
		       1;
	printf("smalls-test: %ld checks passed\n", g_checks);
	return 0;
}
