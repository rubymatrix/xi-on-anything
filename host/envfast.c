/*
 * XiColorEnv's four getters as native code (host/envfast.h).
 *
 * Each follows the translation's x87 operations in order, with its rounding
 * (guest.h fr_cw; a dword store is a cast to float) and its compares. The
 * game's tiny field accessors are inline.
 *  - env_dist: the draw-distance factor, 1 unless the object is the active one;
 *    then the area test, two settings, a multiplier by kind and the clamp by
 *    the environment's +0x1d4. Returned in st0.
 *  - env_clip: that factor times the area's distance (100 when none), clamped
 *    by +0x1d0.
 *  - env_fog: the fog colour (times 255, truncated by _ftol) and the near and
 *    far distances, each times the factor.
 *  - env_light: the light colour, with the device's three gamma values scaling
 *    a colour under 0.8 in every channel. A kind other than 0 or 1 to env_light
 *    reads the game's uninitialised stack, so that call stays the game's.
 *
 * Each wrap leaves what the translation leaves, except eax, ecx, edx, the flags
 * and the status word, which callers reload. The NaN payload of a product of
 * two NaNs follows the compiler's operand order, as in the translation.
 */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif
#include "envfast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "ftol_core.h"
#include "runtime.h"

#if defined(FFXI_WRAP_ENV_FOG) && defined(FFXI_WRAP_ENV_DIST) &&       \
	defined(FFXI_WRAP_ENV_LIGHT) && defined(FFXI_WRAP_ENV_CLIP) && \
	defined(FFXI_ENV_K_255) && defined(FFXI_ENV_K_128) &&          \
	defined(FFXI_ENV_K_FAR) && defined(FFXI_ENV_K_08) &&           \
	defined(FFXI_ENV_K_U16) && defined(FFXI_ENV_K_A) &&            \
	defined(FFXI_ENV_K_B) && defined(FFXI_ENV_K_C) &&              \
	defined(FFXI_ENV_K_D) && defined(FFXI_ENV_GATE) &&             \
	defined(FFXI_SCENE_ENV) && defined(FFXI_SCENE_DEV) &&          \
	defined(FFXI_KZ_C_ONE) && defined(FFXI_KZ_C_ZERO) &&           \
	defined(FFXI_CHARS_B_HALF)
#define HAVE_ENV 1

/* A float of the image, as the x87 loads it. */
static inline double ef(uint32_t a)
{
	return (double)rdf32(a + RD);
}

/*
 * An x87 store and reload through single precision (fstp dword, fld dword). It
 * makes a signalling NaN quiet. The compiler would fold (float)(double)f to f,
 * so the asm hides the double from it.
 */
static inline float fq32(float f)
{
#if defined(_MSC_VER)
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	if ((u & 0x7f800000u) == 0x7f800000u && (u & 0x007fffffu))
		u |= 0x00400000u;
	memcpy(&f, &u, sizeof(f));
	return f;
#else
	double d = f;

	__asm__ __volatile__("" : "+m"(d));
	return (float)d;
#endif
}

/* f_1018a880's st0 */
static double env_dist_val(unsigned int cw, uint32_t self, uint32_t kind)
{
	if (rd32(self - 0x1c) != 1)
		return ef(FFXI_KZ_C_ONE);
	double f = ef(FFXI_KZ_C_ONE);
	const uint32_t area = rd32(self + 0x1c);

	if (area) {
		/*
		 * fcomp 500: it goes on when the area's +0xc is greater (jne on
		 * C3|C0); the setting's test: equal to 1 skips (test ah, 0x44;
		 * jnp), anything else, a NaN too, makes the factor one half
		 */
		if ((double)rdf32(area + 0xc) > ef(FFXI_ENV_K_FAR))
			if (!(ef(kind == 1 ? FFXI_ENV_K_B : FFXI_ENV_K_A) ==
			      ef(FFXI_KZ_C_ONE)))
				f = ef(FFXI_CHARS_B_HALF);
		f = fr_cw(cw, f * ef(kind == 1 ? FFXI_ENV_K_C : FFXI_ENV_K_D));
	}
	const uint32_t env = rd32(FFXI_SCENE_ENV + RD);

	if (env) {
		const double e = rdf32(env + 0x1d4);

		if (e > ef(FFXI_KZ_C_ZERO)) {
			if (f <
			    e) /* (fcompp; test ah, 5; jnp: st0 below st1) */
				f = e;
		} else if (e < ef(FFXI_KZ_C_ZERO)) {
			const double ne = (double)(float)-e;

			if (f > ne)
				f = ne;
		}
	}
	return f;
}

/* f_1018cec0's st0 */
static double env_clip_val(unsigned int cw, uint32_t self, uint32_t kind)
{
	const float fac = (float)env_dist_val(
		cw, self, kind); /* (fstp dword [esp+0xc]) */
	float dist = 100.0f;
	const uint32_t area = rd32(self + 0x1c);

	/* (f_101885f0's fld, then the fstp dword [esp+4]) */
	if (area)
		dist = fq32(rdf32(area + 0xc));
	const double p = fr_cw(cw, (double)fac * (double)dist);
	const double e = rdf32(self + 0x1d0);

	if (e > ef(FFXI_KZ_C_ZERO))
		return p < e ? e : p;
	return dist;
}

static uint32_t env_byte(double x)
{
	uint32_t lo, hi;

	ftol_core(x, &lo, &hi);
	return lo & 0xffu;
}

/*
 *  f_1018a6f0: the colour and the two distances into the caller's three words
 */
static void env_fog_run(unsigned int cw, uint32_t self, uint32_t col,
			uint32_t near_, uint32_t far_, uint32_t kind)
{
	if (rd32(self - 0x1c) != 1) {
		wr32(col, 0xffffffffu);
		wr32(near_, 0x43c80000u);
		wr32(far_, 0);
		return;
	}
	wr32(col, 0x808080u);
	wr32(near_, 0x43c80000u);
	wr32(far_, 0x43960000u);
	const uint32_t rec = rd32(self + 0x18);

	if (rec) {
		if (kind <= 1) {
			const uint32_t p = self + 0x114;
			const double k = ef(FFXI_ENV_K_255);
			const uint32_t c0 = env_byte(fr_cw(
					       cw, (double)rdf32(p + 8) * k)),
				       c1 = env_byte(fr_cw(
					       cw, (double)rdf32(p + 4) * k)),
				       c2 = env_byte(
					       fr_cw(cw, (double)rdf32(p) * k));
			wr32(col, c0 | c1 << 8 | c2 << 16);
			const uint32_t on = kind == 1 ? 0x1cu : 0x3cu,
				       of = kind == 1 ? 0x20u : 0x40u;
			wr32(near_, rd32(rec + on));
			wrf32(near_,
			      (float)fr_cw(cw, env_dist_val(cw, self, kind) *
						       (double)rdf32(near_)));
			wr32(far_, rd32(rec + of));
			wrf32(far_,
			      (float)fr_cw(cw, env_dist_val(cw, self, kind) *
						       (double)rdf32(far_)));
		}
		/*
		 *  fld near; fcomp far; test ah, 0x41; jp: not when far is
		 *  below near or either is a NaN
		 */
		const double n = rdf32(near_), f = rdf32(far_);

		if (n <= f)
			wrf32(near_, (float)fr_cw(cw, f + ef(FFXI_KZ_C_ONE)));
	}
}

/*
 * f_1018a3d0: the light colour into the caller's word; the last _ftol's low
 * word is what it leaves in eax. Returns 0 for a call it leaves to the game (a
 * kind past 1)
 */
static int env_light_run(unsigned int cw, uint32_t self, uint32_t out,
			 uint32_t kind, uint32_t *eax)
{
	if (rd32(self - 0x1c) != 1) {
		wr32(out, 0xffffffffu);
		return 1;
	}
	if (kind > 1)
		return 0;
	wr32(out, 0);
	const uint32_t rec = self + (kind == 0 ? 0x104u : 0x84u);
	float r = rdf32(rec), g = rdf32(rec + 4);
	double b = rdf32(rec + 8);

	if (rd32(FFXI_ENV_GATE + RD)) {
		/*
		 *  each of the three below 0.8 (fcomp; test ah, 5; jp: a NaN or
		 *  a larger one leaves it)
		 */
		const double lim = ef(FFXI_ENV_K_08);

		if ((double)r < lim && (double)g < lim && b < lim) {
			const uint32_t dev = rd32(FFXI_SCENE_DEV + RD) + 0x1f4u;
			const double k = ef(FFXI_ENV_K_U16);
			const double one = ef(FFXI_KZ_C_ONE);
			const float a0 =
				(float)fr_cw(cw, (double)rd16(dev + 0xf4) * k);
			const float a1 =
				(float)fr_cw(cw, (double)rd16(dev + 0x2ec) * k);
			const float a2 =
				(float)fr_cw(cw, (double)rd16(dev + 0x504) * k);
			float r2 = (float)fr_cw(cw, (double)a0 * (double)r);
			float g2 = (float)fr_cw(cw, (double)a1 * (double)g);
			double b2 = fr_cw(cw, (double)a2 * (double)(float)b);
			/*
			 *  fcomp 1; and eax, 0x100; jne: kept when below one or
			 *  a NaN, else one
			 */
			if ((double)r2 >= one)
				r2 = (float)one;
			if ((double)g2 >= one)
				g2 = (float)one;
			if (b2 >= one)
				b2 = one;
			r = r2;
			g = g2;
			b = b2;
		}
	}
	const double k = ef(FFXI_ENV_K_128);
	const uint32_t cr = env_byte(fr_cw(cw, (double)r * k)),
		       cg = env_byte(fr_cw(cw, (double)g * k));
	uint32_t lo, hi;

	ftol_core(fr_cw(cw, b * k), &lo, &hi);
	wr32(out, cr << 16 | cg << 8 | (lo & 0xffu));
	*eax = lo;
	return 1;
}

static void push_st0(Guest *g, double v)
{
	g->top = (g->top - 1u) & 7u;
	g->st[g->top] = v;
}

/* ---- the wraps ---- */
struct EnvStats {
	uint32_t calls[4], bad[4], refused;
};
static struct EnvStats g_env, g_env0;
static int g_env_on, g_env_dry, g_env_log;
static uint64_t g_env_since;
enum { E_FOG, E_DIST, E_LIGHT, E_CLIP };
static const char *const E_NAME[4] = { "fog", "dist", "light", "clip" };

static void env_bad(int which, const char *what, uint32_t self)
{
	if (g_env.bad[which]++ < 5)
		fprintf(stderr, "[envfast] dry: %s (this %08x): %s\n",
			E_NAME[which], self, what);
}

static uint64_t st0_bits(double d)
{
	uint64_t u;

	memcpy(&u, &d, sizeof(u));
	return u;
}

static void st0_check(int which, Guest *game, const Guest *before,
		      double native, uint32_t self)
{
	if (game->esp != before->esp + 8 ||
	    game->top != ((before->top - 1u) & 7u))
		env_bad(which,
			"the game's esp or x87 top is not what the wrap leaves",
			self);
	else if (memcmp(&game->st[game->top], &native, sizeof(native)) != 0 &&
		 !(game->st[game->top] != game->st[game->top] &&
		   native != native)) {
		char t[128];

		snprintf(t, sizeof(t),
			 "st0 game %.9g (%016llx), native %.9g (%016llx)",
			 game->st[game->top],
			 (unsigned long long)st0_bits(game->st[game->top]),
			 native, (unsigned long long)st0_bits(native));
		env_bad(which, t, self);
	}
}

static void dist_wrap(Guest *g)
{
	const uint32_t self = g->ecx, kind = rt_arg(g, 0);
	const unsigned int cw = g->fcw;

	g_env.calls[E_DIST]++;
	if (g_env_dry) {
		const Guest before = *g;

		rt_orig_env_dist(g);
		st0_check(E_DIST, g, &before, env_dist_val(cw, self, kind),
			  self);
		return;
	}
	push_st0(g, env_dist_val(cw, self, kind));
	g->esp += 8;
}

static void clip_wrap(Guest *g)
{
	const uint32_t self = g->ecx, kind = rt_arg(g, 0);
	const unsigned int cw = g->fcw;

	g_env.calls[E_CLIP]++;
	if (g_env_dry) {
		const Guest before = *g;

		rt_orig_env_clip(g);
		st0_check(E_CLIP, g, &before, env_clip_val(cw, self, kind),
			  self);
		return;
	}
	push_st0(g, env_clip_val(cw, self, kind));
	g->esp += 8;
}

/*
 * the same word, or both float NaNs: as st0_check, two NaNs are equal (which
 * operand's payload a product of two passes on is the compiler's order of the
 * operands, the game's translation's or this)
 */
static int fog_same(uint32_t a, uint32_t b)
{
	return a == b ||
	       ((a & 0x7f800000u) == 0x7f800000u && (a & 0x007fffffu) &&
		(b & 0x7f800000u) == 0x7f800000u && (b & 0x007fffffu));
}

static void fog_wrap(Guest *g)
{
	const uint32_t self = g->ecx, col = rt_arg(g, 0), nr = rt_arg(g, 1),
		       fr = rt_arg(g, 2), kind = rt_arg(g, 3);
	const unsigned int cw = g->fcw;

	g_env.calls[E_FOG]++;
	if (g_env_dry) {
		const Guest before = *g;

		rt_orig_env_fog(g);
		const uint32_t got[3] = { rd32(col), rd32(nr), rd32(fr) };

		wr32(col, 0xdeadbeefu), wr32(nr, 0xdeadbeefu),
			wr32(fr, 0xdeadbeefu);
		env_fog_run(cw, self, col, nr, fr, kind);
		const uint32_t mine[3] = { rd32(col), rd32(nr), rd32(fr) };

		if (g->esp != before.esp + 20 || g->top != before.top)
			env_bad(E_FOG,
				"the game's esp or x87 top is not what the wrap leaves",
				self);
		else if (!fog_same(got[0], mine[0]) ||
			 !fog_same(got[1], mine[1]) ||
			 !fog_same(got[2], mine[2])) {
			char t[96];

			snprintf(
				t, sizeof(t),
				"kind %u game %08x %08x %08x, native %08x %08x %08x",
				kind, got[0], got[1], got[2], mine[0], mine[1],
				mine[2]);
			env_bad(E_FOG, t, self);
		}
		wr32(col, got[0]);
		wr32(nr, got[1]);
		wr32(fr, got[2]);
		return;
	}
	env_fog_run(cw, self, col, nr, fr, kind);
	g->esp += 20;
}

static void light_wrap(Guest *g)
{
	const uint32_t self = g->ecx, out = rt_arg(g, 0), kind = rt_arg(g, 1);
	const unsigned int cw = g->fcw;
	uint32_t eax = g->eax;

	g_env.calls[E_LIGHT]++;
	if (g_env_dry) {
		const Guest before = *g;

		rt_orig_env_light(g);
		const uint32_t got = rd32(out);

		wr32(out, 0xdeadbeefu);
		uint32_t e2 = 0;

		if (!env_light_run(cw, self, out, kind, &e2))
			g_env.refused++;
		else if (g->esp != before.esp + 12 || g->top != before.top)
			env_bad(E_LIGHT,
				"the game's esp or x87 top is not what the wrap leaves",
				self);
		else if (rd32(out) != got) {
			char t[96];

			snprintf(t, sizeof(t), "kind %u game %08x, native %08x",
				 kind, got, rd32(out));
			env_bad(E_LIGHT, t, self);
		}
		wr32(out, got);
		return;
	}
	if (!env_light_run(cw, self, out, kind, &eax)) {
		g_env.refused++;
		rt_orig_env_light(g);
		return;
	}
	g->eax = eax;
	g->esp += 12;
}

static void env_install(void)
{
	const int on = g_env_on || g_env_dry;

	rt_wrap_env_fog = on ? fog_wrap : NULL;
	rt_wrap_env_dist = on ? dist_wrap : NULL;
	rt_wrap_env_light = on ? light_wrap : NULL;
	rt_wrap_env_clip = on ? clip_wrap : NULL;
}
#endif

void envfast_setup(void)
{
#if defined(HAVE_ENV)
	const char *dry = getenv("FFXI_ENVGET_DRY");
	const char *v = getenv("FFXI_ENVGET");

	if (!v || !*v)
		v = getenv("FFXI_ENVFAST");
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_ENVFAST_LOG");

	if (!lg || !*lg)
		lg = getenv("FFXI_ENVGET_LOG");
	g_env_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_env_log = 1;
#endif
	if (dry && dry[0] == '1')
		g_env_dry = 1;
	else if (v && v[0] == '1')
		g_env_on = 1;
#if !defined(XI_WII_HOST_TEST)
	/* On by default; FFXI_ENVFAST=0 or FFXI_ENVGET=0 turns it off. */
	else if (!v || !*v)
		g_env_on = 1;
#endif
	env_install();
	g_env_since = rt_monotonic_ns();
#endif
}

int envfast_set(int on)
{
#if defined(HAVE_ENV)
	if (g_env_dry)
		return -2;
	g_env_on = on != 0;
	env_install();
	fprintf(stderr,
		"[envfast] the environment getters %s (FFXI_ENVGET, the envget lever)\n",
		g_env_on ? "native" : "the game's");
	return 0;
#else
	(void)on;
	return -1;
#endif
}

int envfast_get(void)
{
#if defined(HAVE_ENV)
	return g_env_on || g_env_dry;
#else
	return 0;
#endif
}

unsigned int envfast_dry_bad(void)
{
#if defined(HAVE_ENV)
	return g_env.bad[0] + g_env.bad[1] + g_env.bad[2] + g_env.bad[3];
#else
	return 0;
#endif
}
unsigned int envfast_dry_calls(void)
{
#if defined(HAVE_ENV)
	return g_env.calls[0] + g_env.calls[1] + g_env.calls[2] +
	       g_env.calls[3];
#else
	return 0;
#endif
}

void envfast_frame(void)
{
#if defined(HAVE_ENV)
	if (!g_env_dry && !g_env_log)
		return;
	if (!g_env_on && !g_env_dry)
		return;
	const uint64_t now = rt_monotonic_ns();

	if (now - g_env_since < 5000000000ull)
		return;
	uint32_t n = 0;

	for (int i = 0; i < 4; ++i)
		n += g_env.calls[i] - g_env0.calls[i];
	if (n) {
		fprintf(stderr,
			"[envfast] %s: %u calls in %.1f s (fog %u, dist %u, light %u, clip %u; %u left to the game)",
			g_env_dry ? "dry" : "on", n,
			(double)(now - g_env_since) / 1e9,
			g_env.calls[E_FOG] - g_env0.calls[E_FOG],
			g_env.calls[E_DIST] - g_env0.calls[E_DIST],
			g_env.calls[E_LIGHT] - g_env0.calls[E_LIGHT],
			g_env.calls[E_CLIP] - g_env0.calls[E_CLIP],
			g_env.refused - g_env0.refused);
		if (g_env_dry)
			fprintf(stderr,
				"; differences fog %u, dist %u, light %u, clip %u",
				g_env.bad[E_FOG], g_env.bad[E_DIST],
				g_env.bad[E_LIGHT], g_env.bad[E_CLIP]);
		fputc('\n', stderr);
	}
	g_env0 = g_env;
	g_env_since = now;
#endif
}
