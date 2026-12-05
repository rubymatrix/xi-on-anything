/*
 * CalcLightMatrix as native code (host/calclight.h). The calc_light wrap
 * (thiscall on the actor, no arguments) runs the body here, in order:
 *  - the blend factor: the frame's dt times a constant, at most 1. dt is the
 *    game's call, made with the game's return address because its answer
 *    depends on it;
 *  - the five light records: point lights ranked by distance into four places,
 *    then directional lights snapped or blended by the factor;
 *  - the four places into the device's light slots, the top light's target;
 *  - the area's ambient and fog through the actor's own getters;
 *  - the target flash: ambient and fog colour pushed toward white, clamped and
 *    truncated by _ftol's rule (host/ftol_core.h);
 *  - the three fog render states through d3d8_host_rs. The game's small vector
 *    helpers are inline. The getters, the area's calls and the lookup stay the
 *    game's, called with the game's stack, ecx and return address, so pointers
 *    passed to them point where the game's would.
 *
 * Exactness: each operation runs in the translation's order and precision
 * (guest.h fr_cw), reads back what it stored, and branches on NaN as the x87
 * does. The file is built without fused multiply-add. A DOL that fuses (the
 * default) is only bit-exact in the dry check with XI_WII_FP_EXACT=1.
 *
 * FFXI_CALCLIGHT_DRY=1: each call runs the game's function, keeps what it
 * wrote, restores the state, runs the native body without the render states and
 * compares words and registers. The game keeps its result.
 */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif
#include "calclight.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "../runtime/portable/winapi/d3d8.h"
#include "ftol_core.h"
#include "runtime.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#if defined(FFXI_WRAP_CALC_LIGHT) && defined(FFXI_CALCLIGHT_K_DT) &&          \
	defined(FFXI_CALCLIGHT_K_ONE) && defined(FFXI_CALCLIGHT_K_FLOOR) &&   \
	defined(FFXI_CALCLIGHT_K_DIRKEY) &&                                   \
	defined(FFXI_CALCLIGHT_K_FLASH_LIM) &&                                \
	defined(FFXI_CALCLIGHT_K_FLASH_TOP) &&                                \
	defined(FFXI_CALCLIGHT_K_FLASH_SCALE) &&                              \
	defined(FFXI_CALCLIGHT_K_FLASH_ADD) &&                                \
	defined(FFXI_CALCLIGHT_K_ZERO) && defined(FFXI_CALCLIGHT_K_255) &&    \
	defined(FFXI_CALCLIGHT_K_NORM0) && defined(FFXI_CALCLIGHT_SLOTS) &&   \
	defined(FFXI_CALCLIGHT_SLOTS_END) && defined(FFXI_CALCLIGHT_TOP) &&   \
	defined(FFXI_CALCLIGHT_AMBIENT) && defined(FFXI_CALCLIGHT_ENV) &&     \
	defined(FFXI_CALCLIGHT_AREA) && defined(FFXI_CALCLIGHT_TARGET) &&     \
	defined(FFXI_CALCLIGHT_FN_DT) && defined(FFXI_CALCLIGHT_FN_LOOKUP) && \
	defined(FFXI_CALCLIGHT_FN_AMBIENT) &&                                 \
	defined(FFXI_CALCLIGHT_FN_FOG) && defined(FFXI_CALCLIGHT_FN_AREA) &&  \
	defined(FFXI_CALCLIGHT_FN_TARGET)
#define HAVE_CALCLIGHT 1
#endif

#if defined(HAVE_CALCLIGHT)

#define A_(a) ((uint32_t)(a) + RD)

/*
 *  tests/wii/calclight_test.c's mutations (a build with CALCLIGHT_MUTATE: each
 *  must be caught by the test)
 */
#if defined(CALCLIGHT_MUTATE)
int calclight_mut;
#define MUT(n) (calclight_mut == (n))
#else
#define MUT(n) ((void)(n), 0)
#endif

enum { F_DT, F_LOOKUP, F_AMBIENT, F_FOG, F_AREA, F_TARGET, F_N };
static const uint32_t k_fa[F_N] = {
	FFXI_CALCLIGHT_FN_DT,	   FFXI_CALCLIGHT_FN_LOOKUP,
	FFXI_CALCLIGHT_FN_AMBIENT, FFXI_CALCLIGHT_FN_FOG,
	FFXI_CALCLIGHT_FN_AREA,	   FFXI_CALCLIGHT_FN_TARGET
};
static GuestFn k_f[F_N];

struct Stats {
	uint32_t calls, flash, point, dir, snap, res_off;
	uint32_t dry_n, dry_diff, dry_nan;
};
static struct Stats g_st, g_st0;
static int g_on, g_dry, g_log, g_checked, g_bad;
static uint32_t g_frames;
static uint64_t g_since;
static char g_first[200];

struct CL {
	Guest *g;
	/*
	 *  the actor; the frame (esp after the prologue's sub and four
	 *  pushes: the entry esp - 0x6c)
	 */
	uint32_t a, F;
	int plan; /* the dry check's run: no render state made */
};

static inline double ld(uint32_t a)
{
	return (double)rdf32(a);
} /* fld dword */
static inline void stf(uint32_t a, double v)
{
	wrf32(a, (float)v);
} /* fstp dword */
#define FR(x) fr_cw(g->fcw, (x))

/*
 *  a guest function at the game's esp sp (after its pushes) with its return
 *  address, ecx; esp back to sp after
 */
static void gcall(struct CL *c, int f, uint32_t sp, uint32_t ret, uint32_t ecx)
{
	Guest *g = c->g;

	wr32(sp - 4u, A_(ret));
	g->esp = sp - 4u;
	g->ecx = ecx;
	k_f[f](g);
	g->esp = sp;
}
/* a virtual getter of obj (thiscall, no arguments): its eax */
static uint32_t vcall(struct CL *c, uint32_t sp, uint32_t ret, uint32_t obj,
		      uint32_t off)
{
	Guest *g = c->g;

	wr32(sp - 4u, A_(ret));
	g->esp = sp - 4u;
	g->ecx = obj;
	rt_call_indirect(g, rd32(rd32(obj) + off));
	g->esp = sp;
	return g->eax;
}
/* f_10014cf0 (the frame's dt in st0), popped */
static double dt_call(struct CL *c, uint32_t ret, uint32_t ecx)
{
	Guest *g = c->g;

	gcall(c, F_DT, c->F, ret, ecx);
	const double v = g->st[g->top & 7u];

	g->top = (g->top + 1u) & 7u;
	return v;
}
static uint32_t ftol32(double x)
{
	uint32_t lo, hi;

	ftol_core(x, &lo, &hi);
	return lo;
}

/*
 * the helpers, in their order: f_10027120 out = a - b, f_10027340 out = a * b
 * (element by element), f_100272b0 v *= s, f_10027020 v += s (s: the float
 * argument at sa), f_100274b0 v normalised
 */
static void sub3(Guest *g, uint32_t out, uint32_t a, uint32_t b)
{
	for (uint32_t i = 0; i < 12; i += 4)
		stf(out + i, FR(ld(a + i) - ld(b + i)));
}
static void mul3(Guest *g, uint32_t out, uint32_t a, uint32_t b)
{
	for (uint32_t i = 0; i < 12; i += 4)
		stf(out + i, FR(ld(a + i) * ld(b + i)));
}
static void scale3(Guest *g, uint32_t v, uint32_t sa)
{
	for (uint32_t i = 0; i < 12; i += 4)
		stf(v + i, FR(ld(sa) * ld(v + i)));
}
static void add3(Guest *g, uint32_t v, uint32_t sa)
{
	for (uint32_t i = 0; i < 12; i += 4)
		stf(v + i, FR(ld(sa) + ld(v + i)));
}
static void norm3(Guest *g, uint32_t v)
{
	const double x = ld(v), y = ld(v + 4), z = ld(v + 8);
	double s = FR(x * x);

	s = FR(s + FR(y * y));
	s = FR(s + FR(z * z));
	s = FR(sqrt(s));
	double k = s == ld(A_(FFXI_CALCLIGHT_K_ZERO)) ?
			   ld(A_(FFXI_CALCLIGHT_K_NORM0)) :
			   FR(ld(A_(FFXI_CALCLIGHT_K_ONE)) / s);
	stf(v, FR(k * ld(v)));
	stf(v + 4, FR(k * ld(v + 4)));
	stf(v + 8, FR(k * ld(v + 8)));
}

/*
 *  the four places (F+0x2c pointers, F+0x3c keys): the place a key goes (4:
 *  none), then the entries from it moved down one
 */
static void place_shift(uint32_t F, uint32_t at)
{
	for (int j = 2; j >= (int)at; --j) {
		wr32(F + 0x30u + 4u * (uint32_t)j,
		     rd32(F + 0x2cu + 4u * (uint32_t)j));
		wr32(F + 0x40u + 4u * (uint32_t)j,
		     rd32(F + 0x3cu + 4u * (uint32_t)j));
	}
}

/*
 * the colour's three channels clamped in memory (F+0x2c..0x34) and packed by
 * _ftol, as the fog colour's are (both clamps in memory)
 */
static uint32_t pack3(uint32_t F)
{
	const double z = ld(A_(FFXI_CALCLIGHT_K_ZERO)),
		     m = ld(A_(FFXI_CALCLIGHT_K_255));
	for (uint32_t i = 0; i < 12; i += 4)
		if (ld(F + 0x2cu + i) < z)
			wr32(F + 0x2cu + i, 0);
	for (uint32_t i = 0; i < 12; i += 4)
		if (ld(F + 0x2cu + i) > m)
			wr32(F + 0x2cu + i, 0x437f0000u);
	uint32_t r = ftol32(ld(F + 0x34)) << 8;

	r |= ftol32(ld(F + 0x30));
	r <<= 8;
	return r | ftol32(ld(F + 0x2c));
}

static void body(struct CL *c)
{
	Guest *g = c->g;
	const uint32_t a = c->a, F = c->F;
	const uint32_t slots = A_(FFXI_CALCLIGHT_SLOTS),
		       slots_end = A_(FFXI_CALCLIGHT_SLOTS_END),
		       amb = A_(FFXI_CALCLIGHT_AMBIENT);
	/*
	 *  the prologue: sub esp, 0x5c; push ebx, ebp, esi, edi; [esp+0x14] =
	 *  the actor
	 */
	wr32(F + 0xc, g->ebx), wr32(F + 8, g->ebp), wr32(F + 4, g->esi),
		wr32(F, g->edi);
	wr32(F + 0x14, a);
	/* the factor: dt * 0x1032ef40, 1 at most */
	double t = FR(dt_call(c, (FFXI_WRAP_CALC_LIGHT + 0x12u), a) *
		      ld(A_(FFXI_CALCLIGHT_K_DT)));
	stf(F + 0x10, t);
	if (t >= ld(A_(FFXI_CALCLIGHT_K_ONE)))
		wr32(F + 0x10, 0x3f800000u);
	wr32(F + 0x3c, 0x461c4000u); /* (10000.0f) */
	wr32(F + 0x2c, 0), wr32(F + 0x30, 0), wr32(F + 0x34, 0),
		wr32(F + 0x38, 0);
	wr32(F + 0x40, 0x461c4000u), wr32(F + 0x44, 0x461c4000u),
		wr32(F + 0x48, 0x461c4000u);
	wr32(F + 0x1c, 0);
	/* the point lights, ranked by distance */
	uint32_t n = 0;

	for (uint32_t i = 0; i < 5; ++i) {
		if ((int32_t)n >= 4)
			break;
		const uint32_t R = a + 0x180u + i * 0x68u;

		wr32(R, rd32(R + 0x208));
		if (rd32(R + 0x208) == 1) {
			g_st.point++;
			static const uint16_t cp[] = { 4,    8,	   0xc,
						       0x10, 0x34, 0x38,
						       0x3c, 0x4c, 0x5c };
			for (unsigned int j = 0; j < ARRAY_SIZE(cp); ++j)
				wr32(R + cp[j], rd32(R + cp[j] + 0x208u));
			const uint32_t pos = vcall(
				c, F, (FFXI_WRAP_CALC_LIGHT + 0xf1u), a, 0x1bc);
			/*
			 *  the call frames' words below F, as the game pushes
			 *  them
			 */
			wr32(F - 4, pos), wr32(F - 8, R + 0x34),
				wr32(F - 0xc, F + 0x5c);
			sub3(g, F + 0x5c, R + 0x34, pos);
			wr32(F - 0x10, F + 0x5c), wr32(F - 0x14, F + 0x5c),
				wr32(F - 0x18, F + 0x4c);
			mul3(g, F + 0x4c, F + 0x5c, F + 0x5c);
			double d2 = FR(ld(F + 0x54) + ld(F + 0x50));

			d2 = FR(d2 + ld(F + 0x4c));
			const double s = FR(sqrt(d2));

			if (s > ld(R + 0x4c) && !MUT(1)) {
				n = rd32(F + 0x1c);
				continue;
			}
			double k = FR(d2 * ld(R + 0x5c));

			if (k <= ld(A_(FFXI_CALCLIGHT_K_FLOOR)))
				k = ld(A_(FFXI_CALCLIGHT_K_FLOOR));
			k = FR(ld(A_(FFXI_CALCLIGHT_K_ONE)) / k);
			uint32_t at = 0;

			for (; at < 4; ++at)
				if (!rd32(F + 0x2cu + 4u * at) ||
				    (MUT(2) ? k >= ld(F + 0x3cu + 4u * at) :
					      k > ld(F + 0x3cu + 4u * at)))
					break;
			if (at != 4) {
				place_shift(F, at);
				wr32(F + 0x2cu + 4u * at, R);
				stf(F + 0x3cu + 4u * at, k);
				wr32(F + 0x1c, rd32(F + 0x1c) + 1u);
			}
		}
		n = rd32(F + 0x1c);
	}
	/* one point light at most */
	if ((int32_t)n > 1) {
		wr32(F + 0x40, 0), wr32(F + 0x30, 0), wr32(F + 0x44, 0),
			wr32(F + 0x34, 0), wr32(F + 0x48, 0), wr32(F + 0x38, 0);
		n = 1; /* (edi only: the count at F+0x1c stays) */
	}
	/* the directional lights, snapped or lerped, behind the point light */
	for (uint32_t i = 0; i < 5; ++i) {
		if ((int32_t)n >= 4)
			break;
		const uint32_t R = a + 0x180u + i * 0x68u;

		wr32(R, rd32(R + 0x208));
		if (rd32(R + 0x208) != 3)
			continue;
		g_st.dir++;
		static const uint16_t lp[] = {
			4, 8, 0xc, 0x10, 0x40, 0x44, 0x48
		};
		if (rd8(a + 0xb0) != 0 && rd16(a + 0xb2) == 0) {
			g_st.snap++;
			for (unsigned int j = 0; j < ARRAY_SIZE(lp); ++j)
				wr32(R + lp[j], rd32(R + lp[j] + 0x208u));
		} else
			for (unsigned int j = 0; j < ARRAY_SIZE(lp); ++j) {
				const uint32_t d = R + lp[j];
				double v = FR(ld(d + 0x208) - ld(d));

				v = FR(v * (MUT(3) ? t : ld(F + 0x10)));
				stf(d, FR(v + ld(d)));
			}
		uint32_t at = 0;

		for (; at < 4; ++at)
			if (!rd32(F + 0x2cu + 4u * at) ||
			    ld(F + 0x3cu + 4u * at) <
				    ld(A_(FFXI_CALCLIGHT_K_DIRKEY)))
				break;
		if (at == 4)
			continue;
		place_shift(F, at);
		wr32(F + 0x2cu + 4u * at, R);
		wr32(F + 0x3cu + 4u * at, 0x3a83126fu); /* (0.001f) */
		n++;
	}
	/*
	 *  the four places into the device's slots; a point light there made
	 *  directional
	 */
	for (uint32_t s = 0; s < 4; ++s) {
		const uint32_t slot = slots + s * 0x68u,
			       src = rd32(F + 0x2cu + 4u * s);
		if (!src) {
			wr32(slot, 0);
			continue;
		}
		for (uint32_t w = 0; w < 26; ++w)
			wr32(slot + 4u * w, rd32(src + 4u * w));
		if (rd32(slot) != 1)
			continue;
		wr32(slot, 3);
		wr32(F - 4, slot + 0x34);
		const uint32_t pos = vcall(c, F - 4,
					   (FFXI_WRAP_CALC_LIGHT + 0x37cu),
					   rd32(F + 0x14), 0x1bc);
		wr32(F - 8, pos);
		wr32(F - 0xc, slot + 0x40);
		sub3(g, slot + 0x40, pos, slot + 0x34);
		wr32(F - 0x10, slot + 0x40);
		norm3(g, slot + 0x40);
		wr32(F - 0x14, rd32(F + 0x3cu + 4u * s));
		wr32(F - 0x18, slot + 4);
		scale3(g, slot + 4, F - 0x14);
	}
	/* the top light's target record */
	{
		const uint32_t top = rd32(F + 0x2c);
		uint32_t i = 0;

		for (; i < 4; ++i)
			if (a + 0x180u + i * 0x68u == top)
				break;
		if (i == 4)
			i = 0;
		wr32(A_(FFXI_CALCLIGHT_TOP), a + i * 0x68u + 0x388u);
	}
	const uint32_t es =
		vcall(c, F, (FFXI_WRAP_CALC_LIGHT + 0x3f1u), a, 0x230) == 0 ?
			1u :
			0u;
	const uint32_t res = a + 0x710;
	/* the ambient: the resource's, or the area's */
	{
		wr32(F - 4, F + 0x1c);
		gcall(c, F_LOOKUP, F - 4, (FFXI_WRAP_CALC_LIGHT + 0x40au), res);
		uint32_t p = rd32(g->eax);

		if (p)
			p = rd32(p);
		if (p) {
			g_st.res_off++;
			if (!(rd8(p + 0x30) & 2))
				for (uint32_t s = slots; s < slots_end;
				     s += 0x68)
					wr32(s, 0);
			wr32(amb, 0x80707070u);
		} else {
			const uint32_t q =
				vcall(c, F, (FFXI_WRAP_CALC_LIGHT + 0x447u), a,
				      0x188);
			wr32(F - 4, q);
			wr32(F - 8, es);
			wr32(F - 0xc, amb);
			gcall(c, F_AMBIENT, F - 0xc,
			      (FFXI_WRAP_CALC_LIGHT + 0x459u),
			      rd32(A_(FFXI_CALCLIGHT_ENV)));
		}
	}
	/* the fog: colour F+0x20, start F+0x24, end F+0x28 */
	{
		const uint32_t q =
			vcall(c, F, (FFXI_WRAP_CALC_LIGHT + 0x463u), a, 0x188);
		wr32(F - 4, q), wr32(F - 8, es), wr32(F - 0xc, F + 0x24),
			wr32(F - 0x10, F + 0x28), wr32(F - 0x14, F + 0x20);
		gcall(c, F_FOG, F - 0x14, (FFXI_WRAP_CALC_LIGHT + 0x47fu),
		      rd32(A_(FFXI_CALCLIGHT_ENV)));
	}
	/* the target flash */
	gcall(c, F_AREA, F, (FFXI_WRAP_CALC_LIGHT + 0x48au),
	      rd32(A_(FFXI_CALCLIGHT_AREA)));
	uint32_t tg = g->eax;

	if (!tg)
		gcall(c, F_TARGET, F, (FFXI_WRAP_CALC_LIGHT + 0x498u),
		      A_(FFXI_CALCLIGHT_TARGET)),
			tg = g->eax;
	uint32_t m840;

	if (tg != a && !(rd32(a + 0x88) & 0x200u))
		m840 = rd32(a + 0x840) & ~4u;
	else {
		uint32_t e = rd32(a + 0x840);

		if (!(e & 4u))
			e |= 0x6000000u, wr32(a + 0x844, 0x42200000u),
				wr32(a + 0x840, e);
		if ((rd32(a + 0x840) & 0x6000000u) ||
		    (rd32(a + 0x88) & 0x200u)) {
			g_st.flash++;
			double f =
				ld(a +
				   0x844) > ld(A_(FFXI_CALCLIGHT_K_FLASH_LIM)) ?
					FR(ld(A_(FFXI_CALCLIGHT_K_FLASH_TOP)) -
					   ld(a + 0x844)) :
					ld(a + 0x844);
			const uint32_t col = rd32(amb);

			wr32(F + 0x18, 0);
			f = FR(f * ld(A_(FFXI_CALCLIGHT_K_FLASH_SCALE)));
			wr32(F + 0x14, col & 0xffu);
			stf(F + 0x1c, f);
			double x = (double)(int64_t)rd64(F + 0x14);

			wr32(F + 0x14, (col >> 8) & 0xffu);
			wr32(F - 4, col & 0xffu);
			stf(F + 0x2c, x);
			x = (double)(int32_t)rd32(F + 0x14);
			wr32(F + 0x14, (col >> 16) & 0xffu);
			stf(F + 0x30, x);
			x = (double)(int32_t)rd32(F + 0x14);
			stf(F + 0x34, x);
			stf(F - 4,
			    FR(ld(A_(FFXI_CALCLIGHT_K_ONE)) - ld(F + 0x1c)));
			wr32(F - 8, F + 0x2c);
			scale3(g, F + 0x2c, F - 4);
			stf(F - 4, FR(ld(F + 0x1c) *
				      ld(A_(FFXI_CALCLIGHT_K_FLASH_ADD))));
			wr32(F - 8, F + 0x2c);
			add3(g, F + 0x2c, F - 4);
			/*
			 *  the ambient: the channels below 0 to 0 and above 255
			 *  to 255, the last one in st0
			 */
			const double z0 = ld(A_(FFXI_CALCLIGHT_K_ZERO)),
				     m255 = ld(A_(FFXI_CALCLIGHT_K_255));
			if (ld(F + 0x2c) < z0)
				wr32(F + 0x2c, 0);
			if (ld(F + 0x30) < z0)
				wr32(F + 0x30, 0);
			double v2 = ld(F + 0x34);

			if (v2 < z0)
				v2 = z0;
			if (ld(F + 0x2c) > m255)
				wr32(F + 0x2c, 0x437f0000u);
			if (ld(F + 0x30) > m255)
				wr32(F + 0x30, 0x437f0000u);
			if (v2 > m255)
				v2 = m255;
			uint32_t pk = ftol32(v2) << 8;

			pk |= ftol32(ld(F + 0x30));
			pk <<= 8;
			pk |= ftol32(ld(F + 0x2c));
			/* the fog colour likewise, scaled by the flash */
			const uint32_t fog = rd32(F + 0x20);

			wr32(amb, MUT(4) ? pk ^ 1u : pk);
			wr32(F + 0x14, fog & 0xffu);
			wr32(F + 0x18, 0);
			x = (double)(int64_t)rd64(F + 0x14);
			wr32(F + 0x18, 0);
			stf(F + 0x2c, x);
			wr32(F + 0x14, (fog >> 8) & 0xffu);
			x = (double)(int64_t)rd64(F + 0x14);
			wr32(F + 0x18, 0);
			stf(F + 0x30, x);
			wr32(F + 0x14, (fog >> 16) & 0xffu);
			x = (double)(int64_t)rd64(F + 0x14);
			wr32(F - 4, rd32(F + 0x1c));
			wr32(F - 8, F + 0x2c);
			stf(F + 0x34, x);
			scale3(g, F + 0x2c, F - 4);
			wr32(F + 0x20, pack3(F));
			/*
			 *  the timer down by dt; at 0 the next of the two
			 *  flashes, or none
			 */
			const double v =
				FR(ld(a + 0x844) -
				   dt_call(c, (FFXI_WRAP_CALC_LIGHT + 0x78du),
					   F + 0x2c));
			stf(a + 0x844, v);
			if (v < z0) {
				const uint32_t e0 = rd32(a + 0x840);

				wr32(a + 0x844, 0x42200000u);
				const uint32_t e1 =
					((((e0 & 0xfe000000u) - 1u) ^ e0) &
					 0x6000000u) ^
					e0;
				wr32(a + 0x840, e1);
				if (!(e1 & 0x6000000u))
					wr32(a + 0x88,
					     rd32(a + 0x88) & ~0x200u);
			}
		}
		m840 = rd32(a + 0x840) | 4u;
	}
	wr32(a + 0x840, m840);
	/*
	 *  the fog's render states (the game's COM SetRenderState through the
	 *  device: the same store, d3d8.c's own setter)
	 */
	if (!c->plan)
		d3d8_host_rs(0x22, rd32(F + 0x20)),
			d3d8_host_rs(0x24, rd32(F + 0x24)),
			d3d8_host_rs(0x25, rd32(F + 0x28));
	/*
	 *  the resource again: the slots' types cleared when it says so; eax as
	 *  the function leaves it
	 */
	wr32(F - 4, F + 0x1c);
	gcall(c, F_LOOKUP, F - 4, (FFXI_WRAP_CALC_LIGHT + 0x842u), res);
	uint32_t eax = rd32(g->eax);

	if (eax)
		eax = rd32(eax);
	if (eax && !(rd8(eax + 0x30) & 2)) {
		for (eax = slots; eax < slots_end; eax += 0x68)
			wr32(eax, 0);
	}
	/* the epilogue: pop edi, esi, ebp, ebx; add esp, 0x5c; ret */
	g->eax = eax;
	g->edi = rd32(F), g->esi = rd32(F + 4), g->ebp = rd32(F + 8),
	g->ebx = rd32(F + 0xc);
	g->esp = F + 0x6c + 4u;
}

/* ---- the wraps ---- */
static int check(void)
{
	for (int i = 0; i < F_N; ++i) {
		k_f[i] = rt_lookup(k_fa[i]);
		if (!k_f[i]) {
			fprintf(stderr,
				"[calclight] no translation at f_%08x: the game's own function\n",
				(unsigned int)k_fa[i]);
			return 0;
		}
	}
	return 1;
}

static void run_native(Guest *g, int plan)
{
	struct CL c = { g, g->ecx, g->esp - 0x6cu, plan };

	body(&c);
}

/*
 * the words the function writes: the five records, +0x88, +0x840/+0x844, the
 * four slots, the ambient, the top light, the frame's 0x6c bytes
 */
enum {
	WS_REC = 0x208 / 4,
	WS_SLOT = 0x1a0 / 4,
	WS_FRAME = 0x6c / 4,
	WS_N = WS_REC + 3 + WS_SLOT + 2 + WS_FRAME
};
static void ws_get(uint32_t a, uint32_t F, uint32_t *w)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < WS_REC; ++i)
		w[n++] = rd32(a + 0x180u + 4u * i);
	w[n++] = rd32(a + 0x88), w[n++] = rd32(a + 0x840),
	w[n++] = rd32(a + 0x844);
	for (uint32_t i = 0; i < WS_SLOT; ++i)
		w[n++] = rd32(A_(FFXI_CALCLIGHT_SLOTS) + 4u * i);
	w[n++] = rd32(A_(FFXI_CALCLIGHT_AMBIENT));
	w[n++] = rd32(A_(FFXI_CALCLIGHT_TOP));
	for (uint32_t i = 0; i < WS_FRAME; ++i)
		w[n++] = rd32(F + 4u * i);
}
static void ws_put(uint32_t a, uint32_t F, const uint32_t *w)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < WS_REC; ++i)
		wr32(a + 0x180u + 4u * i, w[n++]);
	wr32(a + 0x88, w[n++]), wr32(a + 0x840, w[n++]),
		wr32(a + 0x844, w[n++]);
	for (uint32_t i = 0; i < WS_SLOT; ++i)
		wr32(A_(FFXI_CALCLIGHT_SLOTS) + 4u * i, w[n++]);
	wr32(A_(FFXI_CALCLIGHT_AMBIENT), w[n++]);
	wr32(A_(FFXI_CALCLIGHT_TOP), w[n++]);
	for (uint32_t i = 0; i < WS_FRAME; ++i)
		wr32(F + 4u * i, w[n++]);
}
static const char *ws_name(uint32_t i, char *buf, size_t n)
{
	static const uint32_t rec[3] = { 0x88u, 0x840u, 0x844u };

	if (i < WS_REC) {
		snprintf(buf, n, "actor+0x%x", 0x180u + 4u * i);
		return buf;
	}
	i -= WS_REC;
	if (i < 3) {
		snprintf(buf, n, "actor+0x%x", rec[i]);
		return buf;
	}
	i -= 3;
	if (i < WS_SLOT) {
		snprintf(buf, n, "slot %u word %u", i / 26u, i % 26u);
		return buf;
	}
	i -= WS_SLOT;
	if (i < 2)
		snprintf(buf, n, "%s",
			 i == 0 ? "the ambient" : "the top light");
	else
		snprintf(buf, n, "frame +0x%x", 4u * (i - 2u));
	return buf;
}

static int is_nan(uint32_t w)
{
	return (w & 0x7f800000u) == 0x7f800000u && (w & 0x007fffffu);
}

static void dry(Guest *g)
{
	static uint32_t pre[WS_N], gm[WS_N], nat[WS_N];
	const uint32_t a = g->ecx, F = g->esp - 0x6cu;

	ws_get(a, F, pre);
	const Guest g0 = *g;

	rt_orig_calc_light(g);
	const Guest gg = *g;

	ws_get(a, F, gm);
	ws_put(a, F, pre);
	*g = g0;
	run_native(g, 1);
	ws_get(a, F, nat);
	char why[200] = "";
	int nan_only = 0;

	for (uint32_t i = 0; i < WS_N && !why[0]; ++i)
		if (gm[i] != nat[i]) {
			/*
			 * (two NaNs: which payload an operation on two keeps is
			 * the compiler's order of the operands, which it may
			 * swap in the translation as in the native code;
			 * counted apart)
			 */
			if (is_nan(gm[i]) && is_nan(nat[i])) {
				nan_only = 1;
				continue;
			}
			char nm[48];

			snprintf(why, sizeof(why),
				 "%s: game %08x, native %08x (actor %08x)",
				 ws_name(i, nm, sizeof(nm)), gm[i], nat[i], a);
		}
	if (!why[0] &&
	    (gg.eax != g->eax || gg.ecx != g->ecx || gg.edx != g->edx ||
	     gg.esp != g->esp || gg.ebx != g->ebx || gg.ebp != g->ebp ||
	     gg.esi != g->esi || gg.edi != g->edi || ((gg.top ^ g->top) & 7u)))
		snprintf(
			why, sizeof(why),
			"registers: game eax %08x ecx %08x edx %08x esp %08x top %u, native %08x %08x %08x %08x %u",
			gg.eax, gg.ecx, gg.edx, gg.esp, gg.top & 7u, g->eax,
			g->ecx, g->edx, g->esp, g->top & 7u);
	g_st.dry_n++;
	g_st.dry_nan += nan_only && !why[0];
	if (why[0]) {
		g_st.dry_diff++;
		if (!g_first[0])
			snprintf(g_first, sizeof(g_first), "%s", why);
	}
	/* the game keeps its own result */
	ws_put(a, F, gm);
	*g = gg;
}

static void wrap(Guest *g)
{
	if (!g_checked) {
		g_checked = 1;
		g_bad = !check();
	}
	if (g_bad) {
		rt_orig_calc_light(g);
		return;
	}
	g_st.calls++;
	if (g_dry)
		dry(g);
	else
		run_native(g, 0);
}

static void install(void)
{
	rt_wrap_calc_light = g_on || g_dry ? wrap : NULL;
}

void calclight_setup(void)
{
	const char *dry = getenv("FFXI_CALCLIGHT_DRY");
	const char *v = getenv("FFXI_CALCLIGHT");

	g_on = g_dry = 0;
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_CALCLIGHT_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	if (dry && dry[0] == '1')
		g_dry = 1;
	else if (v && v[0] == '1')
		g_on = 1;
#if !defined(XI_WII_HOST_TEST)
	/* On by default; FFXI_CALCLIGHT=0 turns it off. */
	else if (!v || !*v)
		g_on = 1;
#endif
	install();
	if (g_on || g_dry)
		fprintf(stderr, "[calclight] CalcLightMatrix (f_%08x) %s\n",
			(unsigned int)FFXI_WRAP_CALC_LIGHT,
			g_dry ? "the game's and the native one's, compared (dry check)" :
				"native");
	g_since = rt_monotonic_ns();
}

int calclight_set(int on)
{
	if (g_dry)
		return -2;
	g_on = on != 0;
	install();
	fprintf(stderr,
		"[calclight] %s (FFXI_CALCLIGHT, the calclight lever)\n",
		g_on ? "native" : "the game's");
	return 0;
}
int calclight_get(void)
{
	return g_on || g_dry;
}

void calclight_dry_counts(uint32_t *compared, uint32_t *different)
{
	*compared = g_st.dry_n, *different = g_st.dry_diff;
}

void calclight_frame(void)
{
	if (!g_dry && !g_log)
		return;
	if (!rt_wrap_calc_light)
		return;
	g_frames++;
	const uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	const uint32_t calls = g_st.calls - g_st0.calls;

	if (calls) {
		fprintf(stderr,
			"[calclight] %s: %u calls in %.1f s (%u frames, %.1f a frame): point lights %u, directional %u (snapped %u), flashes %u, the resource's ambient %u",
			g_dry ? "dry" : "on", calls,
			(double)(now - g_since) / 1e9, g_frames,
			g_frames ? (double)calls / g_frames : 0.0,
			g_st.point - g_st0.point, g_st.dir - g_st0.dir,
			g_st.snap - g_st0.snap, g_st.flash - g_st0.flash,
			g_st.res_off - g_st0.res_off);
		if (g_dry)
			fprintf(stderr,
				"; dry: compared %u, different %u (NaN payloads only %u)%s%s",
				g_st.dry_n - g_st0.dry_n,
				g_st.dry_diff - g_st0.dry_diff,
				g_st.dry_nan - g_st0.dry_nan,
				g_first[0] ? "; first: " : "", g_first);
		fprintf(stderr, "\n");
	}
	g_st0 = g_st;
	g_frames = 0;
	g_since = now;
}
#else
void calclight_setup(void)
{
	if (getenv("FFXI_CALCLIGHT") || getenv("FFXI_CALCLIGHT_DRY"))
		fprintf(stderr,
			"[calclight] off: build %s lacks its addresses\n",
			FFXI_BUILD);
}
void calclight_frame(void)
{
}
int calclight_set(int on)
{
	(void)on;
	return -1;
}
int calclight_get(void)
{
	return 0;
}
void calclight_dry_counts(uint32_t *compared, uint32_t *different)
{
	*compared = *different = 0;
}
#endif
