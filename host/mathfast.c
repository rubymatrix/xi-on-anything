/*
 * The matrix leaves natively: the glue. The wraps of f_10027d10 (A = A x B),
 * f_10027b80 / f_10027bd0 / f_10027c20 (A = A x the turn) and f_10028170 (out =
 * v x M) (recomp/meta/wii.json mat_mul, mat_rot_x, mat_rot_y, mat_rot_z,
 * vec_xform) run host/mathfast_core.h's arithmetic in their place and leave
 * what the translation leaves: the result words, eax, ecx and edx as the game's
 * code ends (the product's tail is f_100279f0's copy: eax word 15 of A, edx
 * word 14, ecx A; the transform: eax v, edx out, ecx M), esp past the
 * arguments, the turns' C2 cleared, the x87 stack as it was (the translation's
 * pushes and pops are balanced; the slots it used above the top are dead), ebx,
 * esi, edi and ebp as they were. The flags are not set: no caller reads a
 * leaf's. The switch FFXI_MATHFAST=1 and the mathfast lever (host/levers.inc)
 * set or clear the wraps between frames. On by default on the Wii, off
 * elsewhere.
 *
 * Under 24-bit precision control (fcw PC = 00, where the translation rounds
 * each x87 result to a float) every call is the game's own function, counted.
 * vec_xform with out over its inputs (the game stores element by element, so a
 * later element reads what an earlier one wrote) loads the inputs again for
 * each element, as the game's loads see them.
 *
 * FFXI_MATHFAST_DRY=1 (any host): every call runs the game's function, then,
 * from the same memory and registers, the native one, and compares what each
 * wrote (the result words, eax, ecx, edx, ebx, esi, edi, ebp, esp, the x87 top,
 * the control word and C0-C3); the game keeps the game's result. The [mathfast]
 * line counts the calls compared, the different ones (those that differ only in
 * a NaN's payload apart), and names the first.
 */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

#include "mathfast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "mathfast_core.h"
#include "runtime.h"

#if defined(MATHFAST_MUTATE)
int mathfast_mut;
#endif

#if defined(FFXI_WRAP_MAT_MUL) && defined(FFXI_WRAP_MAT_ROT_X) &&       \
	defined(FFXI_WRAP_MAT_ROT_Y) && defined(FFXI_WRAP_MAT_ROT_Z) && \
	defined(FFXI_WRAP_VEC_XFORM)

enum { MF_MUL, MF_ROTX, MF_ROTY, MF_ROTZ, MF_XFORM, MF_N };
static const char *const k_name[MF_N] = { "mul", "rotx", "roty", "rotz",
					  "xform" };
static const GuestFn *const k_orig[MF_N] = {
	&rt_orig_mat_mul, &rt_orig_mat_rot_x, &rt_orig_mat_rot_y,
	&rt_orig_mat_rot_z, &rt_orig_vec_xform
};

struct mf_stats {
	uint32_t calls[MF_N], in_place[MF_N], zero_angle, nan_in, fcw_game;
	uint32_t dry_n[MF_N], dry_diff[MF_N], dry_nan[MF_N];
};
static struct mf_stats g_st, g_st0;
static int g_on, g_dry, g_log;
static uint64_t g_since;
static uint32_t g_frames;
static uint32_t g_dry_total, g_dry_total_diff, g_dry_total_nan;
static char g_dry_first[160];
/*
 * the mathfast lever set to 0 (the dry check holds the wraps whatever it says)
 */
static int g_mf_off;

static inline float asf(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t asu(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/* one float of guest memory as a double (fld dword) */
static MF_INLINE MF_ALWAYS double LD(uint32_t a)
{
	return (double)asf(rd32(a));
}

static MF_INLINE MF_ALWAYS float LDF(uint32_t a)
{
	return asf(rd32(a));
}

static inline int ranges(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{
	return a < b + bn && b < a + an;
}

/*
 * the words of guest memory that are NaNs among n from a (the dry check's
 * count: the hot path does not look)
 */
static uint32_t nans_in(uint32_t a, unsigned int n)
{
	uint32_t c = 0;

	for (unsigned int i = 0; i < n; ++i) {
		uint32_t w = rd32(a + 4u * i);

		c += (w & 0x7f800000u) == 0x7f800000u && (w & 0x007fffffu);
	}
	return c;
}

/*
 * T = A x B (guest addresses) stored over A; eax, edx as the game's copy leaves
 * them. bd is B as host doubles, or NULL.
 */
static MF_INLINE MF_ALWAYS void mul_at(struct Guest *g, uint32_t A, uint32_t B,
				       double *bd)
{
	double a[16];
	float T[16];

	for (int i = 0; i < 16; ++i)
		a[i] = LD(A + 4u * (uint32_t)i);
	if (bd)
		mf_mul(a, bd, T);
	else {
		mf_mul_col(a, LD(B), LD(B + 16), LD(B + 32), LD(B + 48), T, 0);
		mf_mul_col(a, LD(B + 4), LD(B + 20), LD(B + 36), LD(B + 52), T,
			   1);
		mf_mul_col(a, LD(B + 8), LD(B + 24), LD(B + 40), LD(B + 56), T,
			   2);
		mf_mul_col(a, LD(B + 12), LD(B + 28), LD(B + 44), LD(B + 60), T,
			   3);
	}
	for (int i = 0; i < 16; ++i)
		wr32(A + 4u * (uint32_t)i, asu(T[i]));
	g->eax = asu(T[15]);
	g->edx = asu(T[14]);
}

static MF_INLINE MF_ALWAYS void mul_at_f32(struct Guest *g, uint32_t A,
					   uint32_t B, const float *bf)
{
	float a[16], b[16], T[16];

	for (int i = 0; i < 16; ++i)
		a[i] = LDF(A + 4u * (uint32_t)i);
	if (bf) {
		mf_mul_f32(a, bf, T);
	} else {
		for (int i = 0; i < 16; ++i)
			b[i] = LDF(B + 4u * (uint32_t)i);
		mf_mul_f32(a, b, T);
	}
	for (int i = 0; i < 16; ++i)
		wr32(A + 4u * (uint32_t)i, asu(T[i]));
	g->eax = asu(T[15]);
	g->edx = asu(T[14]);
}

static void nat_mul(Guest *g)
{
	uint32_t esp = g->esp, A = g->ecx, B = rd32(esp + 4u);

	if (ranges(A, 64, B, 64))
		g_st.in_place[MF_MUL]++;
	if (((g->fcw >> 8) & 3u) == 0)
		mul_at_f32(g, A, B, NULL);
	else
		mul_at(g, A, B, NULL);
	g->esp = esp + 8u;
}

static void nat_rot(int k, Guest *g)
{
	uint32_t esp = g->esp, A = g->ecx;
	float ang = asf(rd32(esp + 4u));

	if (ang == 0.0f)
		g_st.zero_angle++;
	g->c2 = 0;
	if (((g->fcw >> 8) & 3u) == 0) {
		float R[16];

		mf_turn_matrix_f32(k - MF_ROTX, ang, R);
		mul_at_f32(g, A, 0, R);
	} else {
		double R[16];

		mf_turn_matrix(k - MF_ROTX, ang, R);
		mul_at(g, A, 0, R);
	}
	g->esp = esp + 8u;
}

static void nat_xform(Guest *g)
{
	uint32_t esp = g->esp, M = g->ecx, out = rd32(esp + 4u),
		 v = rd32(esp + 8u);
	int overlap = ranges(out, 16, v, 16) || ranges(out, 16, M, 64);

	if (overlap)
		g_st.in_place[MF_XFORM]++;
	if (((g->fcw >> 8) & 3u) == 0) {
		float mf[16], vf[4], tf[4];

		if (overlap && !mf_mut(3)) {
			for (int j = 0; j < 4; ++j) {
				for (int i = 0; i < 16; ++i)
					mf[i] = LDF(M + 4u * (uint32_t)i);
				for (int i = 0; i < 4; ++i)
					vf[i] = LDF(v + 4u * (uint32_t)i);
				wr32(out + 4u * (uint32_t)j,
				     asu(mf_xform_elem_f32(j, mf, vf)));
			}
		} else {
			for (int i = 0; i < 16; ++i)
				mf[i] = LDF(M + 4u * (uint32_t)i);
			for (int i = 0; i < 4; ++i)
				vf[i] = LDF(v + 4u * (uint32_t)i);
			mf_xform_f32(mf, vf, tf);
			wr32(out, asu(tf[0]));
			wr32(out + 4u, asu(tf[1]));
			wr32(out + 8u, asu(tf[2]));
			wr32(out + 12u, asu(tf[3]));
		}
	} else {
		double m[16], vd[4];

		if (overlap && !mf_mut(3)) {
			/*
			 * (out over an input: the game stores element by
			 * element and a later element loads what an earlier
			 * one stored: the inputs are loaded again for each)
			 */
			for (int j = 0; j < 4; ++j) {
				for (int i = 0; i < 16; ++i)
					m[i] = LD(M + 4u * (uint32_t)i);
				for (int i = 0; i < 4; ++i)
					vd[i] = LD(v + 4u * (uint32_t)i);
				wr32(out + 4u * (uint32_t)j,
				     asu((float)mf_xform_elem(j, m, vd)));
			}
		} else {
			for (int i = 0; i < 16; ++i)
				m[i] = LD(M + 4u * (uint32_t)i);
			for (int i = 0; i < 4; ++i)
				vd[i] = LD(v + 4u * (uint32_t)i);
			float t0 = (float)mf_xform_elem(0, m, vd),
			      t1 = (float)mf_xform_elem(1, m, vd);
			float t2 = (float)mf_xform_elem(2, m, vd),
			      t3 = (float)mf_xform_elem(3, m, vd);
			wr32(out, asu(t0));
			wr32(out + 4u, asu(t1));
			wr32(out + 8u, asu(t2));
			wr32(out + 12u, asu(t3));
		}
	}
	g->eax = v;
	g->edx = out;
	g->esp = esp + 12u;
}

/*
 * one call, native: g at the function's entry (esp at the return address);
 * leaves g as the game's function does
 */
static void run_native(int k, Guest *g)
{
	switch (k) {
	case MF_MUL:
		nat_mul(g);
		break;
	case MF_XFORM:
		nat_xform(g);
		break;
	default:
		nat_rot(k, g);
		break;
	}
}

/* the dry check */
static int is_nan_word(uint32_t w)
{
	return (w & 0x7f800000u) == 0x7f800000u && (w & 0x007fffffu) != 0;
}

static void dry(int k, Guest *g)
{
	uint32_t esp = g->esp;
	/* the write set: A's 16 words, or out's 4 */
	uint32_t at = k == MF_XFORM ? rd32(esp + 4u) : g->ecx;
	unsigned int n = k == MF_XFORM ? 4u : 16u;
	uint32_t pre[16], game[16], nat[16];
	Guest g0 = *g;

	for (unsigned int i = 0; i < n; ++i)
		pre[i] = rd32(at + 4u * i);
	g_st.nan_in +=
		k == MF_XFORM ?
			nans_in(g->ecx, 16) + nans_in(rd32(esp + 8u), 4) :
			nans_in(g->ecx, 16) +
				(k == MF_MUL ? nans_in(rd32(esp + 4u), 16) :
					       nans_in(esp + 4u, 1));
	(*k_orig[k])(g);
	Guest gg = *g;

	for (unsigned int i = 0; i < n; ++i)
		game[i] = rd32(at + 4u * i);
	for (unsigned int i = 0; i < n; ++i)
		wr32(at + 4u * i, pre[i]);
	*g = g0;
	run_native(k, g);
	for (unsigned int i = 0; i < n; ++i)
		nat[i] = rd32(at + 4u * i);
	int diff = 0, nan_only = 1;
	char why[96] = "";
#define NOTE(what, a, b, isnan)                                                \
	do {                                                                   \
		if ((a) != (b)) {                                              \
			diff = 1;                                              \
			if (!(isnan)) {                                        \
				nan_only = 0;                                  \
				if (!why[0])                                   \
					snprintf(why, sizeof(why),             \
						 "%s: game %08x, native %08x", \
						 what, (unsigned int)(a),      \
						 (unsigned int)(b));           \
			}                                                      \
		}                                                              \
	} while (0)
	for (unsigned int i = 0; i < n; ++i) {
		char w[24];

		snprintf(w, sizeof(w), "word %u", i);
		NOTE(w, game[i], nat[i],
		     is_nan_word(game[i]) && is_nan_word(nat[i]));
	}
	NOTE("eax", gg.eax, g->eax, is_nan_word(gg.eax) && is_nan_word(g->eax));
	NOTE("edx", gg.edx, g->edx, is_nan_word(gg.edx) && is_nan_word(g->edx));
	NOTE("ecx", gg.ecx, g->ecx, 0);
	NOTE("ebx", gg.ebx, g->ebx, 0);
	NOTE("esi", gg.esi, g->esi, 0);
	NOTE("edi", gg.edi, g->edi, 0);
	NOTE("ebp", gg.ebp, g->ebp, 0);
	NOTE("esp", gg.esp, g->esp, 0);
	NOTE("x87 top", gg.top, g->top, 0);
	NOTE("fcw", gg.fcw, g->fcw, 0);
	NOTE("C0", gg.c0, g->c0, 0);
	NOTE("C1", gg.c1, g->c1, 0);
	NOTE("C2", gg.c2, g->c2, 0);
	NOTE("C3", gg.c3, g->c3, 0);
#undef NOTE
	g_st.dry_n[k]++;
	g_dry_total++;
	if (diff) {
		if (nan_only) {
			g_st.dry_nan[k]++;
			g_dry_total_nan++;
		} else {
			g_st.dry_diff[k]++;
			g_dry_total_diff++;
			if (!g_dry_first[0])
				snprintf(g_dry_first, sizeof(g_dry_first),
					 "%s: %s", k_name[k], why);
		}
	}
	/* the game keeps its own result */
	for (unsigned int i = 0; i < n; ++i)
		wr32(at + 4u * i, game[i]);
	*g = gg;
}

/* the wraps */
static inline void wrap(int k, Guest *g)
{
	if (((g->fcw >> 8) & 3u) == 0)
		g_st.fcw_game++;
	g_st.calls[k]++;
	if (g_dry)
		dry(k, g);
	else
		run_native(k, g);
}
static void w_mul(Guest *g)
{
	wrap(MF_MUL, g);
}
static void w_rotx(Guest *g)
{
	wrap(MF_ROTX, g);
}
static void w_roty(Guest *g)
{
	wrap(MF_ROTY, g);
}
static void w_rotz(Guest *g)
{
	wrap(MF_ROTZ, g);
}
static void w_xform(Guest *g)
{
	wrap(MF_XFORM, g);
}

static int native(void)
{
	return !g_mf_off && g_on;
}

static void apply(void)
{
	int set = native() || g_dry;

	rt_wrap_mat_mul = set ? w_mul : NULL;
	rt_wrap_mat_rot_x = set ? w_rotx : NULL;
	rt_wrap_mat_rot_y = set ? w_roty : NULL;
	rt_wrap_mat_rot_z = set ? w_rotz : NULL;
	rt_wrap_vec_xform = set ? w_xform : NULL;
}

void mathfast_setup(void)
{
	const char *on = getenv("FFXI_MATHFAST");
	const char *dr = getenv("FFXI_MATHFAST_DRY");
#if !defined(XI_WII_HOST_TEST)
	/* On by default. FFXI_MATHFAST=0 turns it off. */
	if (!on || !*on)
		on = "1";
#endif
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_MATHFAST_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	g_on = on && on[0] == '1';
	g_dry = dr && dr[0] == '1';
	g_mf_off = 0;
	if (!g_on && !g_dry)
		return;
	apply();
	g_since = rt_monotonic_ns();
	fprintf(stderr,
		"[mathfast] the matrix leaves f_%08x f_%08x f_%08x f_%08x f_%08x %s%s (FFXI_MATHFAST, FFXI_MATHFAST_DRY; the mathfast lever)\n",
		FFXI_WRAP_MAT_MUL, FFXI_WRAP_MAT_ROT_X, FFXI_WRAP_MAT_ROT_Y,
		FFXI_WRAP_MAT_ROT_Z, FFXI_WRAP_VEC_XFORM,
		g_dry ? "the game's and native, compared (dry check)" :
			"native",
		g_dry && g_on ?
			"; the dry check stays on for the whole run: FFXI_MATHFAST and the mathfast lever do nothing" :
			"");
}

int mathfast_set(int on)
{
	if (!g_since)
		g_since = rt_monotonic_ns();
	g_on = on != 0;
	g_mf_off = !on;
	apply();
	return 0;
}

int mathfast_get(void)
{
	return native();
}

void mathfast_dry_counts(uint32_t *compared, uint32_t *different,
			 uint32_t *nan_only, char *first, unsigned int first_n)
{
	*compared = g_dry_total, *different = g_dry_total_diff,
	*nan_only = g_dry_total_nan;
	if (first && first_n)
		snprintf(first, first_n, "%s", g_dry_first);
}

void mathfast_frame(void)
{
	if (!g_dry && !g_log)
		return;
	uint32_t calls = 0;

	for (int k = 0; k < MF_N; ++k)
		calls += g_st.calls[k] - g_st0.calls[k];
	if (!rt_wrap_mat_mul && !calls)
		return;
	g_frames++;
	uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	double s = (double)(now - g_since) / 1e9;
	char line[768];
	int o = snprintf(
		line, sizeof(line),
		"[mathfast] %s: %u calls in %.1f s (%u frames, %.0f a frame):",
		g_dry	 ? "dry" :
		native() ? "on" :
			   "off",
		calls, s, g_frames, g_frames ? (double)calls / g_frames : 0.0);
	uint32_t inp = 0, dn = 0, dd = 0, dnan = 0;

	for (int k = 0; k < MF_N; ++k) {
		o += snprintf(line + o, sizeof(line) - (size_t)o, " %s %u",
			      k_name[k], g_st.calls[k] - g_st0.calls[k]);
		inp += g_st.in_place[k] - g_st0.in_place[k];
		dn += g_st.dry_n[k] - g_st0.dry_n[k],
			dd += g_st.dry_diff[k] - g_st0.dry_diff[k];
		dnan += g_st.dry_nan[k] - g_st0.dry_nan[k];
	}
	o += snprintf(
		line + o, sizeof(line) - (size_t)o,
		"; overlapping %u, zero angles %u, NaN inputs (dry check only) %u, 24-bit fcw %u",
		inp, g_st.zero_angle - g_st0.zero_angle,
		g_st.nan_in - g_st0.nan_in, g_st.fcw_game - g_st0.fcw_game);
	if (g_dry)
		o += snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; dry: compared %u, different %u (NaN payload only %u); in all %u of %u different%s%s",
			dn, dd, dnan, g_dry_total_diff, g_dry_total,
			g_dry_first[0] ? "; first: " : "", g_dry_first);
	fprintf(stderr, "%s\n", line);
	g_st0 = g_st;
	g_frames = 0;
	g_since = now;
}
#else
void mathfast_setup(void)
{
	fprintf(stderr,
		"[mathfast] build %s has no matrix wraps: the matrix leaves stay the game's\n",
		FFXI_BUILD);
}
int mathfast_set(int on)
{
	(void)on;
	return -1;
}
int mathfast_get(void)
{
	return 0;
}
void mathfast_frame(void)
{
}
void mathfast_dry_counts(uint32_t *compared, uint32_t *different,
			 uint32_t *nan_only, char *first, unsigned int first_n)
{
	*compared = *different = *nan_only = 0;
	if (first && first_n)
		first[0] = 0;
}
#endif
