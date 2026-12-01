/*
 * CalcLightMatrix natively against the game's own function as this build's
 * translation has it: tools/build_wii.py calclight-test, on the host and (--be)
 * on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * The translated f_100cb4e0 is copied whole from generated/wii-all into the
 * test's folder (build_wii.py calclight_unit; never into the repository) with
 * every function it calls (the five vector helpers, _ftol), but those the test
 * stands in for: the frame's dt f_10014cf0 (its answer by its return address,
 * as the frame_dt wrap's), the resource lookup f_10039410, the area's ambient
 * f_1018cfb0 and fog f_1018cff0, f_101592c0 and f_10081600 (the flash's
 * target). The actor's virtual getters (vt+0x1bc, vt+0x230, vt+0x188) and the
 * device's SetRenderState are indirect calls the test answers. Each stand-in
 * logs its call (this, return address, esp and arguments) and answers from the
 * case alone, so the dry check's second run gets the same answers;
 * SetRenderState through the COM vtable (the game's) and d3d8_host_rs (the
 * native's) log the same event. Guest memory is a flat window with the image's
 * addresses moved into it (rt_reloc_delta).
 *
 * Each case: an actor with five light records of every type (1 point, 3
 * directional, others) and random fields (NaNs, infinities, zeros, signed
 * zeros, ranges that do and do not reach), the snap flags, the flash's bits and
 * timer either side of its limits, the resource's three answers, the target the
 * actor or not; precision control 24, 53 and 64 bits; x87 tops. The translation
 * runs, the memory and registers are put back, the wrap runs
 * (rt_wrap_calc_light, set by the switch), and the two are compared: the
 * actor's bytes, the four slots and the words around them, the top light, the
 * ambient, the frame the function writes and the stack above it, eax, ecx, edx,
 * esp, ebx, ebp, esi, edi, the x87 top and control word, and the logged calls
 * in order. Then the dry mode over more cases (no difference reported, the
 * game's result kept); then mutations of host/calclight.c (a CALCLIGHT_MUTATE
 * build), each of which must be caught.
 */
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "calclight.h"
#include "guest.h"
#include "runtime.h"
#include "calclight_test.h"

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
	/*
	 *  the frame the function writes, and the stack above it (the
	 *  caller's)
	 */
	MEM = 1u << 24,
	HEAP = 0x00800000u,
	HEAP_N = 0x00010000u,
	ESP0 = 0x00c10000u,
	STACK_LO = ESP0 - 0x6cu,
	STACK_N = 0x6cu + 0x40u,
	ACT = HEAP + 0x1000u, /* the actor (0x1000 bytes) */
	ACT_VT = HEAP + 0x3000u, /* its vtable */
	POS = HEAP + 0x4000u, /* the position its getter answers */
	RES_W = HEAP + 0x4100u, /* the resource's word and object */
	RES_O = HEAP + 0x4200u,
	TGT = HEAP + 0x4400u, /* another actor */
	DEV = HEAP + 0x5000u,
	IDEV = HEAP + 0x5100u,
	DVT = HEAP + 0x5200u,
};
enum {
	FAKE = 0x7f000000u,
	FAKE_POS = FAKE + 0x1bc,
	FAKE_230 = FAKE + 0x230,
	FAKE_188 = FAKE + 0x188,
	FAKE_RS = FAKE + 0x10c8
};
#define IMG(a) ((uint32_t)(a) + rt_reloc_delta)

static uint64_t rng_s = 0x2545f4914f6cdd1dull;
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
static uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
/* a float of the case: mostly moderate, sometimes an edge */
static uint32_t rfloat(float lo, float hi)
{
	switch (rn(40)) {
	case 0:
		return 0x7fc00000u |
		       (uint32_t)rn(0x3fffff); /* a quiet NaN with a payload */
	case 1:
		return 0xffc00000u;
	case 2:
		return 0x7f800000u;
	case 3:
		return 0xff800000u;
	case 4:
		return 0;
	case 5:
		return 0x80000000u;
	case 6:
		return (uint32_t)rng();
	default:
		return f2u(lo +
			   (hi - lo) * (float)rn(1u << 20) / (float)(1u << 20));
	}
}

/* ---- the case ---- */
struct Case {
	/*
	 *  the dt stand-in's answers (bits of a double's float), by
	 *  return address
	 */
	uint32_t dt1, dt2;
	uint32_t r230, r188, area, target;

	uint32_t lookup
		/*
		 *  the resource word's address the lookup writes, per call (0:
		 *  none)
		 */
		[2];
	uint32_t amb, fog[3]; /* the area's answers */
};
static struct Case g_case;

/* the events, in order */
struct Ev {
	uint32_t id, a, b, c, d, e, f;
};
enum { EV_MAX = 96 };
static struct Ev g_ev[EV_MAX];
static int g_nev;
static void ev(uint32_t id, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
	       uint32_t e, uint32_t f)
{
	if (g_nev < EV_MAX)
		g_ev[g_nev] = (struct Ev){ id, a, b, c, d, e, f };
	g_nev++;
}
static uint32_t ret_of(Guest *g)
{
	return rd32(g->esp) - rt_reloc_delta;
}

/* ---- the stand-ins ---- */
void f_10014cf0(Guest *g)
{
	const uint32_t r = ret_of(g);

	ev(1, r, g->esp, 0, 0, 0, 0);
	union {
		uint32_t u;
		float f;
	} v = { r == 0x100cbc6du ? g_case.dt2 : g_case.dt1 };
	fpush(g, (double)v.f);
	g->eax = 0x3000u;
	g->esp += 4;
}
void f_10039410(Guest *g)
{
	const uint32_t out = rt_arg(g, 0), r = ret_of(g);

	ev(2, g->ecx, r, g->esp, out, 0, 0);
	wr32(out, g_case.lookup[r == 0x100cbd22u]);
	g->eax = out;
	g->ecx = 0xC0DE0002u;
	g->edx = 0xD0DE0000u + r;
	g->esp += 8;
}
void f_1018cfb0(Guest *g)
{
	ev(3, g->ecx, ret_of(g), g->esp, rt_arg(g, 0), rt_arg(g, 1),
	   rt_arg(g, 2));
	wr32(rt_arg(g, 0), g_case.amb);
	g->eax = 0x11u;
	g->ecx = 0xC0DE0003u;
	g->edx = 0xD0DE0003u;
	g->esp += 16;
}
void f_1018cff0(Guest *g)
{
	ev(4, g->ecx, ret_of(g), g->esp, rt_arg(g, 0), rt_arg(g, 3),
	   rt_arg(g, 4));
	ev(5, rt_arg(g, 1), rt_arg(g, 2), 0, 0, 0, 0);
	wr32(rt_arg(g, 0), g_case.fog[0]), wr32(rt_arg(g, 2), g_case.fog[1]),
		wr32(rt_arg(g, 1), g_case.fog[2]);
	g->eax = 0x12u;
	g->ecx = 0xC0DE0004u;
	g->edx = 0xD0DE0004u;
	g->esp += 24;
}
void f_101592c0(Guest *g)
{
	ev(6, g->ecx, ret_of(g), g->esp, 0, 0, 0);
	g->eax = g_case.area;
	g->edx = 0xD0DE0006u;
	g->esp += 4;
}
void f_10081600(Guest *g)
{
	ev(7, g->ecx, ret_of(g), g->esp, 0, 0, 0);
	g->eax = g_case.target;
	g->ecx = 0xC0DE0007u;
	g->edx = 0xD0DE0007u;
	g->esp += 4;
}
void d3d8_host_rs(uint32_t state, uint32_t value)
{
	ev(9, state, value, 0, 0, 0, 0);
}

static GuestFn find_fn(uint32_t a)
{
	for (unsigned int i = 0; i < cl_fn_count; ++i)
		if (cl_fns[i].a == a)
			return cl_fns[i].f;
	return NULL;
}
GuestFn rt_lookup(uint32_t a)
{
	return find_fn(a);
}
void rt_call_indirect(Guest *g, uint32_t t)
{
	switch (t) {
	case FAKE_POS:
		ev(8, g->ecx, ret_of(g), g->esp, 0x1bc, 0, 0),
			g->eax = POS, g->edx = 0xD0DE0008u, g->esp += 4;
		return;
	case FAKE_230:
		ev(8, g->ecx, ret_of(g), g->esp, 0x230, 0, 0),
			g->eax = g_case.r230, g->esp += 4;
		return;
	case FAKE_188:
		ev(8, g->ecx, ret_of(g), g->esp, 0x188, 0, 0),
			g->eax = g_case.r188, g->ecx = 0xC0DE0188u, g->esp += 4;
		return;
	case FAKE_RS:
		ev(9, rt_arg(g, 1), rt_arg(g, 2), 0, 0, 0, 0);
		g->eax = 0, g->ecx = 0xC0DE0009u, g->edx = 0xD0DE0009u,
		g->esp += 16;
		return;
	}
	fprintf(stderr, "calclight-test: an indirect call to %08x\n", t);
	exit(2);
}

/* ---- the regions compared ---- */
static const uint32_t k_rg[][2] = {
	{ HEAP, HEAP_N }, /* the actor, the other objects */
	/*
	 *  the slots 0x10458468..0x10458608, the ambient 0x10458388, around
	 *  them
	 */
	{ 0x00458000u, 0x700u },
	{ 0x0048b480u, 0x40u }, /* the top light 0x1048b4b8 */
	{ STACK_LO, STACK_N },
};
enum { RG_N = ARRAY_SIZE(k_rg) };
static uint32_t rg_bytes(void)
{
	uint32_t n = 0;

	for (unsigned int i = 0; i < RG_N; ++i)
		n += k_rg[i][1];
	return n;
}
static void rg_out(unsigned char *p)
{
	for (unsigned int i = 0; i < RG_N; ++i) {
		memcpy(p, rt_guest_base + k_rg[i][0], k_rg[i][1]);
		p += k_rg[i][1];
	}
}
static void rg_in(const unsigned char *p)
{
	for (unsigned int i = 0; i < RG_N; ++i) {
		memcpy(rt_guest_base + k_rg[i][0], p, k_rg[i][1]);
		p += k_rg[i][1];
	}
}
/*
 * a float's word that is a NaN (two NaNs are the same here: which payload a
 * product or sum of two NaNs keeps is the compiler's order of the operands,
 * which it may swap, in the translation as in the native code)
 */
static int is_nan(uint32_t w)
{
	return (w & 0x7f800000u) == 0x7f800000u && (w & 0x007fffffu);
}
static long g_nan_only;
static long rg_first(const unsigned char *a, const unsigned char *b,
		     uint32_t *where)
{
	uint32_t o = 0;

	for (unsigned int i = 0; i < RG_N; ++i)
		for (uint32_t j = 0; j < k_rg[i][1]; j += 4, o += 4)
			if (memcmp(a + o, b + o, 4)) {
				uint32_t x, y;

				memcpy(&x, a + o, 4);
				memcpy(&y, b + o, 4);
				if (is_nan(x) && is_nan(y)) {
					g_nan_only++;
					continue;
				}
				return *where = k_rg[i][0] + j, (long)o;
			}
	return -1;
}

static void make_case(Guest *g)
{
	memset(rt_guest_base + HEAP, 0, HEAP_N);
	memset(rt_guest_base + 0x00455000u, 0, 0x400);
	for (uint32_t o = 0; o < 0x400; o += 4)
		wr32(0x00455000u + o, (uint32_t)rng());
	wr32(0x00488098u, (uint32_t)rng());
	/*
	 *  the actor: its vtable, its five records (0x180 + i*0x68) and their
	 *  targets (+0x208), fields random
	 */
	wr32(ACT, ACT_VT);
	wr32(ACT_VT + 0x1bc, FAKE_POS), wr32(ACT_VT + 0x230, FAKE_230),
		wr32(ACT_VT + 0x188, FAKE_188);
	for (uint32_t o = 0x100; o < 0xa00; o += 4)
		wr32(ACT + o, rfloat(-50.0f, 50.0f));
	for (uint32_t i = 0; i < 5; ++i) {
		const uint32_t R = ACT + 0x180u + i * 0x68u;
		static const uint32_t types[] = { 1, 1, 1, 3, 3, 3, 0, 2, 4 };

		wr32(R + 0x208, rn(12) == 0 ? (uint32_t)rng() : types[rn(9)]);
		wr32(R + 0x254, rfloat(0.0f, 80.0f)); /* the range */
		wr32(R + 0x264, rfloat(0.0f, 0.2f)); /* the attenuation */
		if (rn(4) == 0)
			wr32(R + 0x264, f2u(1e-7f)); /* (the key's floor) */
		for (uint32_t k = 0x23c; k < 0x248; k += 4)
			wr32(R + k, rfloat(-30.0f, 30.0f)); /* the position */
	}
	wr8(ACT + 0xb0, (uint8_t)rn(2));
	wr16(ACT + 0xb2, (uint16_t)(rn(3) == 0 ? rng() : 0));
	wr32(ACT + 0x88, (uint32_t)rng() & (rn(2) ? 0xffffffffu : ~0x200u));
	wr32(ACT + 0x840,
	     (uint32_t)rng() & (rn(3) ? 0xffffffffu : ~0x6000004u));
	wr32(ACT + 0x844, rn(3) ? rfloat(0.0f, 45.0f) : rfloat(19.0f, 21.0f));
	for (uint32_t k = 0; k < 12; k += 4)
		wr32(POS + k, rfloat(-30.0f, 30.0f));
	/*
	 *  the resource: none, an empty word, an object with +0x30 bit 1 set or
	 *  clear
	 */
	wr32(RES_W, rn(3) ? RES_O : 0);
	wr8(RES_O + 0x30, (uint8_t)rng());
	for (int i = 0; i < 2; ++i)
		g_case.lookup[i] = rn(3) == 0 ? 0 : RES_W;
	g_case.dt1 = rn(3) ? f2u(0.5f + (float)rn(8)) : rfloat(0.0f, 4.0f);
	g_case.dt2 = rn(2) ? g_case.dt1 : rfloat(0.0f, 4.0f);
	g_case.r230 = rn(2) ? 0 : (uint32_t)rng();
	g_case.r188 = (uint32_t)rng();
	g_case.area = rn(2) ? 0 : (rn(2) ? ACT : TGT);
	g_case.target = rn(2) ? ACT : TGT;
	g_case.amb = rn(4) ? (uint32_t)rng() : 0x80707070u;
	g_case.fog[0] = (uint32_t)rng(), g_case.fog[1] = rfloat(0.0f, 500.0f),
	g_case.fog[2] = rfloat(0.0f, 900.0f);
	/* the device */
	wr32(IMG(FFXI_SCENE_DEV), DEV), wr32(DEV + 0xc, IDEV), wr32(IDEV, DVT),
		wr32(DVT + 0xc8, FAKE_RS);
	wr32(IMG(FFXI_CALCLIGHT_ENV), HEAP + 0x6000u);
	wr32(IMG(FFXI_CALCLIGHT_AREA), HEAP + 0x6100u);
	/* the stack: the frame's old words, the caller's */
	for (uint32_t o = 0; o < STACK_N + 0x100u; o += 4)
		wr32(ESP0 - 0x100u + o, (uint32_t)rng());
	wr32(ESP0, 0x100cbef6u + rt_reloc_delta);
	/* the registers */
	memset(g, 0, sizeof(*g));
	g->ecx = ACT;
	g->esp = ESP0;
	g->eax = (uint32_t)rng(), g->edx = (uint32_t)rng(),
	g->ebx = (uint32_t)rng(), g->ebp = (uint32_t)rng();
	g->esi = (uint32_t)rng();
	g->edi = (uint32_t)rng();
	static const uint16_t cws[] = { 0x027f, 0x027f, 0x037f, 0x007f,
					0x0e7f };
	g->fcw = (uint16_t)TEST_CW(cws[rn(5)]);
	g->top = rn(8);
	for (int i = 0; i < 8; ++i)
		g->st[i] = (double)(int)rn(100) - 50.0;
}

static unsigned char *g_init, *g_game, *g_now;
static struct Ev g_ev_game[EV_MAX];
static int g_nev_game;
static long g_cases;
/*
 *  The dry check's runs: the wrap makes the game's calls and the native's (no
 *  render state).
 */
static int g_dry_run;

/*
 *  one case: the translation, then the wrap from the same state; 1 when they
 *  differ
 */
static int one(int quiet)
{
	Guest a, b, g0;

	make_case(&g0);
	rg_out(g_init);
	a = g0;
	g_nev = 0;
	f_100cb4e0_body(&a);
	rg_out(g_game);
	memcpy(g_ev_game, g_ev, sizeof(g_ev));
	g_nev_game = g_nev;
	rg_in(g_init);
	b = g0;
	g_nev = 0;
	rt_wrap_calc_light(&b);
	rg_out(g_now);
	g_cases++;
	uint32_t where = 0;
	long first = rg_first(g_game, g_now, &where);
	int bad = first >= 0;

	bad |= a.eax != b.eax || a.ecx != b.ecx || a.edx != b.edx ||
	       a.esp != b.esp || a.ebx != b.ebx || a.ebp != b.ebp ||
	       a.esi != b.esi || a.edi != b.edi || ((a.top ^ b.top) & 7u) ||
	       a.fcw != b.fcw || a.esp != ESP0 + 4u;
	int evbad = !g_dry_run &&
		    (g_nev != g_nev_game ||
		     memcmp(g_ev, g_ev_game,
			    sizeof(struct Ev) *
				    (size_t)(g_nev < EV_MAX ? g_nev : EV_MAX)));
	bad |= evbad;
	if (bad && !quiet) {
		fail("FAIL case %ld (fcw %04x): first byte %ld at %08x game %02x native %02x; eax %08x/%08x ecx %08x/%08x edx %08x/%08x esp %08x/%08x top %u/%u; events %d/%d%s",
		     g_cases, g0.fcw, first, where,
		     first >= 0 ? g_game[first] : 0,
		     first >= 0 ? g_now[first] : 0, a.eax, b.eax, a.ecx, b.ecx,
		     a.edx, b.edx, a.esp, b.esp, a.top & 7u, b.top & 7u,
		     g_nev_game, g_nev, evbad ? " (the calls differ)" : "");
		if (getenv("CL_DEBUG") && first >= 0) {
			const uint32_t o = (uint32_t)first & ~3u;

			for (int w = -6; w < 6; ++w) {
				uint32_t x, y;

				memcpy(&x, g_game + o + 4 * w, 4);
				memcpy(&y, g_now + o + 4 * w, 4);
				union {
					uint32_t u;
					float f;
				} fx = { x }, fy = { y };
				printf("   %+d: game %08x %g native %08x %g\n",
				       w, x, fx.f, y, fy.f);
			}
			printf("   POS %08x %08x %08x\n", rd32(POS),
			       rd32(POS + 4), rd32(POS + 8));
		}
		for (int i = 0; evbad && i < g_nev && i < g_nev_game; ++i)
			if (memcmp(&g_ev[i], &g_ev_game[i],
				   sizeof(struct Ev))) {
				printf("  call %d: game %u %08x %08x %08x %08x %08x %08x, native %u %08x %08x %08x %08x %08x %08x\n",
				       i, g_ev_game[i].id, g_ev_game[i].a,
				       g_ev_game[i].b, g_ev_game[i].c,
				       g_ev_game[i].d, g_ev_game[i].e,
				       g_ev_game[i].f, g_ev[i].id, g_ev[i].a,
				       g_ev[i].b, g_ev[i].c, g_ev[i].d,
				       g_ev[i].e, g_ev[i].f);
				break;
			}
	}
	return bad;
}

int main(int argc, char **argv)
{
	long cases = 20000, mut_cases = 2000;

	for (int i = 1; i + 1 < argc; ++i)
		if (!strcmp(argv[i], "--cases"))
			cases = atol(argv[++i]);
		else if (!strcmp(argv[i], "--mut-cases"))
			mut_cases = atol(argv[++i]);
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	if (!rt_guest_base)
		return 2;
	/* the image's 0x10xxxxxx at 0x00xxxxxx of the window */
	rt_reloc_delta = 0xF0000000u;
	/* the image's constants (this build's values) */
	static const uint32_t k[][2] = {
		{ FFXI_CALCLIGHT_K_DT, 0x3ecccccdu },
		{ FFXI_CALCLIGHT_K_ONE, 0x3f800000u },
		{ FFXI_CALCLIGHT_K_FLOOR, 0x38d1b717u },
		{ FFXI_CALCLIGHT_K_DIRKEY, 0x3a83126fu },
		{ FFXI_CALCLIGHT_K_FLASH_LIM, 0x41a00000u },
		{ FFXI_CALCLIGHT_K_FLASH_TOP, 0x42200000u },
		{ FFXI_CALCLIGHT_K_FLASH_SCALE, 0x3d4ccccdu },
		{ FFXI_CALCLIGHT_K_FLASH_ADD, 0x435c0000u },
		{ FFXI_CALCLIGHT_K_ZERO, 0 },
		{ FFXI_CALCLIGHT_K_255, 0x437f0000u },
		{ FFXI_CALCLIGHT_K_NORM0, 0x4b18967fu }
	};
	for (unsigned int i = 0; i < ARRAY_SIZE(k); ++i)
		wr32(IMG(k[i][0]), k[i][1]);
	const uint32_t nb = rg_bytes();

	g_init = (unsigned char *)malloc(nb),
	g_game = (unsigned char *)malloc(nb),
	g_now = (unsigned char *)malloc(nb);

	/* off: no wrap */
	calclight_setup();
	g_checks++;
	if (rt_wrap_calc_light || calclight_get())
		fail("FAIL the wrap is set before its switch");
	if (calclight_set(1) < 0 || !rt_wrap_calc_light || !calclight_get())
		fail("FAIL the lever does not set the wrap");

	/* native against the translation */
	long f0 = g_fail;

	for (long i = 0; i < cases; ++i) {
		g_checks++;
		one(0);
	}
	printf("calclight-test: %ld cases against the translation, %ld failures (words where both are NaNs of another payload: %ld)\n",
	       cases, g_fail - f0, g_nan_only);

	/* the dry check: the game's result kept, no difference */
	calclight_set(0);
	g_checks++;
	if (rt_wrap_calc_light)
		fail("FAIL the lever does not clear the wrap");
	setenv("FFXI_CALCLIGHT_DRY", "1", 1);
	calclight_setup();
	g_checks++;
	if (calclight_set(1) != -2 || !rt_wrap_calc_light)
		fail("FAIL the dry check does not hold its lever");
	f0 = g_fail;
	g_dry_run = 1;
	for (long i = 0; i < cases / 4; ++i) {
		g_checks++;
		one(0);
	}
	g_dry_run = 0;
	uint32_t cmp = 0, diff = 0;

	calclight_dry_counts(&cmp, &diff);
	printf("calclight-test: dry check: %u compared, %u different, %ld failures against the translation\n",
	       cmp, diff, g_fail - f0);
	g_checks++;
	if (diff || !cmp)
		fail("FAIL the dry check reports a difference or compared nothing");

	/*
	 *  the mutations: each caught by the comparison (native) and by the dry
	 *  check
	 */
	unsetenv("FFXI_CALCLIGHT_DRY");
	static const char *const mname[] = {
		"", "the range test", "the rank's comparison",
		"the lerp's factor unrounded and unclamped",
		"the ambient's bits"
	};
	for (int m = 1; m <= 4; ++m) {
		calclight_mut = m;
		/* native */
		calclight_setup();
		calclight_set(1);
		long caught = 0;

		for (long i = 0; i < mut_cases && !caught; ++i)
			caught += one(1);
		/* dry */
		setenv("FFXI_CALCLIGHT_DRY", "1", 1);
		calclight_setup();
		g_dry_run = 1;
		uint32_t c0, d0, c1, d1;

		calclight_dry_counts(&c0, &d0);
		for (long i = 0; i < mut_cases; ++i) {
			one(1);
			calclight_dry_counts(&c1, &d1);
			if (d1 != d0)
				break;
		}
		calclight_dry_counts(&c1, &d1);
		g_dry_run = 0;
		unsetenv("FFXI_CALCLIGHT_DRY");
		printf("calclight-test: mutation %d (%s): %s by the comparison, %s by the dry check\n",
		       m, mname[m], caught ? "caught" : "NOT caught",
		       d1 != d0 ? "caught" : "NOT caught");
		g_checks++;
		if (!caught || d1 == d0)
			fail("FAIL mutation %d was not caught", m);
	}
	calclight_mut = 0;
	if (g_fail)
		return printf("calclight-test: %ld of %ld checks FAILED\n",
			      g_fail, g_checks),
		       1;
	printf("calclight-test: %ld checks passed\n", g_checks);
	return 0;
}
