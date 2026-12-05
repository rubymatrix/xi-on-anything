/*
 * The interface's sprites and glyphs as native writers (host/uipkt.h).
 *
 * The game draws its interface one quad at a time: each sprite or glyph sets 2
 * to 12 states through the device's COM vtable, draws one strip of four
 * vertices and sets the states back, a guest call into d3d8.c per state. The
 * PS2 appends a sprite to the frame's packet with no state set per sprite.
 *
 * Each wrap runs its function natively in the game's order: the same guest
 * words, the same device calls and values, made through d3d8_ui_*, the quad
 * joining the pending batch on an incremental key. The x87 arithmetic is the
 * translation's, in double, rounded where the x87 rounds at 53 bits, nothing
 * fused. Registers end as the translation leaves them.
 *
 * The game's function runs instead (counted by reason) under 24-bit precision,
 * when the device is not d3d8.c's or something watches its calls
 * (d3d8_ui_pkt_ok), in the wrapper's two-pass mode, when a build has no texture
 * yet, and inside a dry check's game run.
 *
 * FFXI_UI_PKT_DRY=1 traces the game's run (d3d8_set_ui_trace), runs the native
 * plan from the same state and compares device calls, each quad's bytes, the
 * state at each draw, the object's bytes and the registers. The game keeps its
 * result. Batch joins are not compared there: FFXI_UI_PKT=2 checks the
 * incremental key at every native quad instead.
 */
#include "uipkt.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "../runtime/portable/winapi/d3d8.h"
#if defined(FFXI_WII) || defined(NUI_GX_TEST)
/*
 *  (FFXI_GX_NATIVE_UI=1: the writers' GX instance, runtime/portable/gx_nui.c)
 */
#include "gx_nui.h"
#endif
#include "runtime.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

#if defined(FFXI_WRAP_UI_SPRITE) && defined(FFXI_WRAP_UI_BUILD) &&     \
	defined(FFXI_WRAP_UI_BUILD2) && defined(FFXI_WRAP_UI_GLYPH) && \
	defined(FFXI_WRAP_UI_SCALED) && defined(FFXI_SCENE_DEV) &&     \
	defined(FFXI_UIPKT_CLIP) && defined(FFXI_UIPKT_ERR) &&         \
	defined(FFXI_UIPKT_K_ZERO) && defined(FFXI_UIPKT_K_ONE) &&     \
	defined(FFXI_UIPKT_K_HALF) && defined(FFXI_UIPKT_K_MHALF) &&   \
	defined(FFXI_UIPKT_K_16) && defined(FFXI_UIPKT_K_64TH) &&      \
	defined(FFXI_UIPKT_K_128TH)
#define HAVE_UIPKT 1
#endif

/*
 *  tests/wii/wii_uipkt_test.c's mutations (a build with UIPKT_MUTATE: each must
 *  be caught)
 */
#if defined(UIPKT_MUTATE)
int uipkt_mut;
#define MUT(n) (uipkt_mut == (n))
#else
#define MUT(n) ((void)(n), 0)
#endif

#if defined(HAVE_UIPKT)
#define A_(a) ((uint32_t)(a) + RD)

enum { W_SPRITE, W_BUILD, W_BUILD2, W_GLYPH, W_SCALED, W_N };
static const char *const k_wname[W_N] = { "sprites", "builds", "builds2",
					  "glyphs", "scaled" };
enum { FB_FCW, FB_DEVICE, FB_TWOPASS, FB_LOOKUP, FB_N };
static const char *const k_fbname[FB_N] = { "24-bit fcw", "device", "two-pass",
					    "lookup" };
enum { D_CALLS, D_DRAWS, D_STATE, D_WORDS, D_REGS, D_N };
/*
 * (a DOL whose translation fuses a product into the next add, the default one:
 * the clip's u and v are the x87's here and may be a float's last bit apart
 * from the translation's; those quads are counted apart, not as different. The
 * exact check is on XI_WII_FP_EXACT=1's DOL, which counts them as different)
 */
#if defined(FFXI_WII) && !defined(XI_WII_FP_EXACT)
#define UV_ULP_OK 1
#else
#define UV_ULP_OK 0
#endif
static const char *const k_dname[D_N] = { "calls", "quads", "state", "words",
					  "registers" };

struct Stats {
	uint32_t calls[W_N], native[W_N], fb[FB_N];
	uint32_t dry[W_N], diff[D_N],
		bad; /* dry: compared, differences by kind, calls with any */
	/*
	 *  dry: a call with more device calls than the record holds (not
	 *  compared)
	 */
	uint32_t over;
	/*
	 *  dry: quads whose u or v alone are a float's last bit apart
	 *  (UV_ULP_OK)
	 */
	uint32_t uv_ulp;
};
static struct Stats g_st, g_st0;
static int g_on, g_dry, g_log, g_ok, g_depth, g_key;
static uint64_t g_since;

struct Out {
	uint32_t eax, ecx, edx;
	/*
	 *  (the scaled sprite) its last compare's C0-C3 to set: 1, with c3 c2
	 *  c0 below
	 */
	int c;
	uint8_t c3, c2, c0;
};

/*
 * The device calls: made, or (the dry check's plan) recorded and applied to a
 * copy of the state.
 */
enum { OP_RS = 1, OP_TSS, OP_TEX, OP_VS, OP_DRAW };
enum { OPS_MAX = 48, DRAWS_MAX = 4 };
struct Op {
	uint32_t k, a, b, c, d;
};
struct Rec {
	struct Op op[OPS_MAX];
	int n, draws, touch, other, over;
	uint8_t quad[DRAWS_MAX][112];
	struct D3d8UiSnap at[DRAWS_MAX];
};
static struct Rec *g_game,
	*g_plan; /* (dry) the game's calls as the trace saw them; the plan's */
static int g_planning;
static struct D3d8UiSnap g_emu; /* (dry) the plan's state */

static void rec_op(struct Rec *r, uint32_t k, uint32_t a, uint32_t b,
		   uint32_t c, uint32_t d)
{
	if (r->n >= OPS_MAX) {
		r->over = 1;
		return;
	}
	r->op[r->n++] = (struct Op){ k, a, b, c, d };
}
static void rec_draw(struct Rec *r, uint32_t prim, uint32_t count,
		     uint32_t data, uint32_t stride, const struct D3d8UiSnap *s)
{
	rec_op(r, OP_DRAW, prim, count, data, stride);
	if (r->draws >= DRAWS_MAX) {
		r->over = 1;
		return;
	}
	memcpy(r->quad[r->draws], GUEST_PTR(data), 112);
	if (s)
		r->at[r->draws] = *s;
	else
		d3d8_ui_snap(&r->at[r->draws]);
	r->draws++;
}

static void o_rs(uint32_t i, uint32_t v)
{
	if (g_planning) {
		rec_op(g_plan, OP_RS, i, v, 0, 0);
		g_emu.rs[i & 255u] = v;
	} else
		d3d8_ui_rs(i, v);
}
static void o_tss(uint32_t s, uint32_t t, uint32_t v)
{
	if (g_planning)
		rec_op(g_plan, OP_TSS, s, t, v, 0),
			g_emu.tss[s & 7u][t & 31u] = v;
	else
		d3d8_ui_tss(s, t, v);
}
static void o_tex(uint32_t s, uint32_t iface)
{
	if (g_planning)
		rec_op(g_plan, OP_TEX, s, iface, 0, 0),
			g_emu.tex[s & 7u] = iface;
	else
		d3d8_ui_tex(s, iface);
}
static void o_vs(uint32_t h)
{
	if (g_planning) {
		rec_op(g_plan, OP_VS, h, 0, 0, 0);
		g_emu.vs = h;
	} else
		d3d8_ui_vs(h);
}
static void o_draw(uint32_t data)
{
	if (g_planning)
		rec_draw(g_plan, 5, 2, data, 28, &g_emu);
	else
		d3d8_ui_draw(data);
}

/* ---- the game's pieces ---- */
static float u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static double ld(uint32_t a)
{
	return (double)rdf32(a);
} /* fld dword (and a dword operand) */
static void st(uint32_t a, double x)
{
	wrf32(a, (float)x);
} /* fst / fstp dword */

/* f_10121540(a, b): each channel a * b >> 7, at most 255 */
static uint32_t modulate(uint32_t a, uint32_t b)
{
	uint32_t A = (a >> 24) * (b >> 24) >> 7,
		 R = ((a >> 16) & 255u) * ((b >> 16) & 255u) >> 7;
	uint32_t G = ((a >> 8) & 255u) * ((b >> 8) & 255u) >> 7,
		 B = (a & 255u) * (b & 255u) >> 7;
	A = A > 255u ? 255u : A, R = R > 255u ? 255u : R,
	G = G > 255u ? 255u : G, B = B > 255u ? 255u : B;
	return A << 24 | R << 16 | G << 8 | B;
}
/* a texture record's texture: +0x40, else +0x44 */
static uint32_t tex_of(uint32_t rec)
{
	uint32_t t = rd32(rec + 0x40);

	return t ? t : rd32(rec + 0x44);
}

/* ---- the writers through d3d8.c's setters (or the dry plan) ---- */
#define W_(name) name
#define O_RS o_rs
#define O_TSS o_tss
#define O_TEX o_tex
#define O_VS o_vs
#define O_DRAW o_draw
#include "uipkt_writers.inc"
#undef W_
#undef O_RS
#undef O_TSS
#undef O_TEX
#undef O_VS
#undef O_DRAW

#if defined(NUI_BUILT)
/*
 * The GX instance: the same writers, their fields into gx_nui.c's shadow and
 * their quads into GX.
 */
static inline void gx_rs(uint32_t i, uint32_t v)
{
	nui_set(i == 19 ? NUI_RS19 :
		i == 20 ? NUI_RS20 :
		i == 24 ? NUI_RS24 :
		i == 27 ? NUI_RS27 :
			  NUI_RS171,
		v);
}
static inline void gx_tss(uint32_t s, uint32_t t, uint32_t v)
{
	(void)s; /* (stage 0's: the writers set no other) */
	nui_set(t == 1	? NUI_COP0 :
		t == 13 ? NUI_ADDRU :
		t == 14 ? NUI_ADDRV :
		t == 16 ? NUI_MAG :
			  NUI_MIN,
		v);
}
static inline void gx_tex(uint32_t s, uint32_t iface)
{
	(void)s;
	nui_tex(iface);
}
static inline void gx_vs(uint32_t h)
{
	nui_set(NUI_VS, h);
}
static inline void gx_draw(uint32_t data)
{
	nui_draw(data);
}
#define W_(name) name##_gx
#define O_RS gx_rs
#define O_TSS gx_tss
#define O_TEX gx_tex
#define O_VS gx_vs
#define O_DRAW gx_draw
#include "uipkt_writers.inc"
#undef W_
#undef O_RS
#undef O_TSS
#undef O_TEX
#undef O_VS
#undef O_DRAW
#endif

/* ---- the wraps ---- */
struct Wrap {
	int id;
	unsigned int nargs;
	const GuestFn *orig;
	/*
	 *  (the dry check) the object's bytes compared: what the native
	 *  code reads of it and writes
	 */
	uint32_t lo, n;
};
static const struct Wrap k_wrap[W_N] = {
	{ W_SPRITE, 5, &rt_orig_ui_sprite, 0x2c, 0xa4 },
	{ W_BUILD, 6, &rt_orig_ui_build, 0x2c, 0xa4 },
	{ W_BUILD2, 11, &rt_orig_ui_build2, 0x08, 0xc8 },
	{ W_GLYPH, 5, &rt_orig_ui_glyph, 0, 0x70 },
	{ W_SCALED, 5, &rt_orig_ui_scaled, 0x08, 0x74 },
};

/*
 *  the native function from g (its arguments read from the stack); the result
 *  in o
 */
static void native_body(Guest *g, int w, uint32_t W, struct Out *o)
{
	uint32_t a[11];

	for (unsigned int i = 0; i < k_wrap[w].nargs; ++i)
		a[i] = rt_arg(g, i);
	const uint32_t self = g->ecx;

	o->c = 0;
	switch (w) {
	case W_SPRITE:
		n_sprite(self, a[0], a[1], a[2], a[3], a[4], W, o);
		break;
	case W_BUILD:
		n_build(self, a, W, g->fcw, o);
		break;
	case W_BUILD2:
		n_build2(self, a, W, g->fcw, o);
		break;
	case W_GLYPH:
		n_glyph(self, a, g->fcw, o);
		break;
	default:
		n_scaled(g, self, a, W, o);
		break;
	}
}
#if defined(NUI_BUILT)
/* (nui) the GX instance's: native_body's text, the _gx writers */
static void native_body_gx(Guest *g, int w, uint32_t W, struct Out *o)
{
	uint32_t a[11];

	for (unsigned int i = 0; i < k_wrap[w].nargs; ++i)
		a[i] = rt_arg(g, i);
	const uint32_t self = g->ecx;

	o->c = 0;
	switch (w) {
	case W_SPRITE:
		n_sprite_gx(self, a[0], a[1], a[2], a[3], a[4], W, o);
		break;
	case W_BUILD:
		n_build_gx(self, a, W, g->fcw, o);
		break;
	case W_BUILD2:
		n_build2_gx(self, a, W, g->fcw, o);
		break;
	case W_GLYPH:
		n_glyph_gx(self, a, g->fcw, o);
		break;
	default:
		n_scaled_gx(g, self, a, W, o);
		break;
	}
}
#endif
static void finish(Guest *g, int w, const struct Out *o)
{
	g->ecx = o->ecx;
	g->edx = o->edx;
	if (o->c) {
		g->c3 = o->c3;
		g->c2 = o->c2;
		g->c1 = 0;
		g->c0 = o->c0;
	}
	rt_return(g, o->eax, 4u * k_wrap[w].nargs);
}

#if defined(NUI_BUILT)
/*
 *  (nui) the GX instance's call, not inlined into wrap (port/wii's wrap keeps
 *  its code but the instance's test)
 */
static __attribute__((noinline)) void wrap_gx(Guest *g, int w, uint32_t W)
{
	struct Out o;

	native_body_gx(g, w, W, &o);
	finish(g, w, &o);
}
#endif

/* -1: native; else why the game's (FB_*) */
static int handoff(Guest *g, int w, uint32_t *W)
{
	const uint32_t wr = rd32(A_(FFXI_SCENE_DEV));

	if (!wr || !d3d8_ui_pkt_ok(rd32(wr + 0xc)))
		return FB_DEVICE;
	if (w != W_GLYPH && w != W_SCALED && w != W_SPRITE &&
	    !rd32(g->ecx + 0x4c))
		return FB_LOOKUP;
	if (rd8(wr + 0x828))
		return FB_TWOPASS;
	*W = wr;
	return -1;
}

/* ---- the dry check ---- */
enum { SPAN = 0xd0 };
static void trace(int kind, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	struct Rec *r = g_game;

	switch (kind) {
	case D3D8_UIT_TOUCH:
		r->touch++;
		break;
	case D3D8_UIT_RS:
		rec_op(r, OP_RS, a, b, 0, 0);
		break;
	case D3D8_UIT_TSS:
		rec_op(r, OP_TSS, a, b, c, 0);
		break;
	case D3D8_UIT_TEX:
		rec_op(r, OP_TEX, a, b, 0, 0);
		break;
	case D3D8_UIT_VS:
		rec_op(r, OP_VS, a, 0, 0, 0);
		break;
	case D3D8_UIT_DRAW_UP:
		rec_draw(r, a, b, c, d, NULL);
		break;
	default:
		r->other++;
		break;
	}
}

#if defined(__GNUC__) || defined(__clang__)
static void note(int w, int kind, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));
#endif
static void note(int w, int kind, const char *fmt, ...)
{
	g_st.diff[kind]++;
	if (g_st.diff[0] + g_st.diff[1] + g_st.diff[2] + g_st.diff[3] +
		    g_st.diff[4] >
	    8)
		return;
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fprintf(stderr, "[uifast] uipkt dry: %s: %s: %s\n", k_wname[w],
		k_dname[kind], line);
}

/* the two quads differ only in u or v words, each a float's last bit apart */
static int uv_ulp_only(const uint8_t *a, const uint8_t *b)
{
	for (int i = 0; i < 112; i += 4) {
		uint32_t x, y;

		memcpy(&x, a + i, 4);
		memcpy(&y, b + i, 4);
		if (x == y)
			continue;
		const int f = i % 28;

		if (f != 20 && f != 24)
			return 0;
		x = (uint32_t)(a[i] | a[i + 1] << 8 | a[i + 2] << 16 |
			       (uint32_t)a[i + 3] << 24);
		y = (uint32_t)(b[i] | b[i + 1] << 8 | b[i + 2] << 16 |
			       (uint32_t)b[i + 3] << 24);
		if ((x ^ y) >> 31 || (x > y ? x - y : y - x) > 1)
			return 0;
	}
	return 1;
}

static void dry(Guest *g, int w, uint32_t W)
{
	static struct Rec game, plan;
	static uint8_t before[SPAN], after[SPAN], args0[48], args1[48];
	const uint32_t self = g->ecx + k_wrap[w].lo, span = k_wrap[w].n,
		       argn = 4u + 4u * k_wrap[w].nargs;
	const Guest g0 = *g;

	memcpy(before, GUEST_PTR(self), span);
	memcpy(args0, GUEST_PTR(g->esp), argn);
	struct D3d8UiSnap s0;

	d3d8_ui_snap(&s0);
	memset(&game, 0, offsetof(struct Rec, quad));
	g_game = &game;
	g_depth++;
	d3d8_set_ui_trace(trace);
	(*k_wrap[w].orig)(g);
	d3d8_set_ui_trace(NULL);
	g_depth--;
	const Guest ga = *g;

	memcpy(after, GUEST_PTR(self), span);
	memcpy(args1, GUEST_PTR(g0.esp), argn);
	static struct D3d8UiSnap sa;

	d3d8_ui_snap(&sa);
	/* the plan, from the same words, arguments and registers */
	memcpy(GUEST_PTR(self), before, span);
	memcpy(GUEST_PTR(g0.esp), args0, argn);
	*g = g0;
	memset(&plan, 0, offsetof(struct Rec, quad));
	g_plan = &plan;
	g_emu = s0;
	g_planning = 1;
	struct Out o;

	native_body(g, w, W, &o);
	g_planning = 0;
	finish(g, w, &o);
	g_st.dry[w]++;
	const uint32_t bad0 = g_st.diff[0] + g_st.diff[1] + g_st.diff[2] +
			      g_st.diff[3] + g_st.diff[4];
	if (game.over || plan.over)
		g_st.over++;
	else {
		int calls_same = game.n == plan.n && !game.other &&
				 game.touch == game.n - game.draws;
		for (int i = 0; calls_same && i < game.n; ++i)
			calls_same = !memcmp(&game.op[i], &plan.op[i],
					     sizeof(game.op[i]));
		if (!calls_same) {
			int i = 0;

			while (i < game.n && i < plan.n &&
			       !memcmp(&game.op[i], &plan.op[i],
				       sizeof(game.op[i])))
				++i;
			note(w, D_CALLS,
			     "game %d calls (%d stores seen, %d other), native %d; first apart at %d: game %u(%u,%u,%u) native %u(%u,%u,%u)",
			     game.n, game.touch, game.other, plan.n, i,
			     i < game.n ? game.op[i].k : 0,
			     i < game.n ? game.op[i].a : 0,
			     i < game.n ? game.op[i].b : 0,
			     i < game.n ? game.op[i].c : 0,
			     i < plan.n ? plan.op[i].k : 0,
			     i < plan.n ? plan.op[i].a : 0,
			     i < plan.n ? plan.op[i].b : 0,
			     i < plan.n ? plan.op[i].c : 0);
		}
		for (int k = 0; k < game.draws && k < plan.draws; ++k) {
			if (memcmp(game.quad[k], plan.quad[k], 112) &&
			    UV_ULP_OK &&
			    uv_ulp_only(game.quad[k], plan.quad[k]))
				g_st.uv_ulp++;
			else if (memcmp(game.quad[k], plan.quad[k], 112)) {
				int b = 0;

				while (game.quad[k][b] == plan.quad[k][b])
					++b;
				note(w, D_DRAWS,
				     "quad %d byte %d: game %02x native %02x",
				     k, b, game.quad[k][b], plan.quad[k][b]);
			}
			if (memcmp(&game.at[k], &plan.at[k],
				   sizeof(game.at[k])))
				note(w, D_STATE, "the state at quad %d", k);
		}
		if (memcmp(&sa, &g_emu, sizeof(sa)))
			note(w, D_STATE, "the state after");
		if (memcmp(after, GUEST_PTR(self), span)) {
			int b = 0;

			while (after[b] == GUEST_PTR(self)[b])
				++b;
			note(w, D_WORDS, "this+0x%x: game %02x native %02x",
			     b + k_wrap[w].lo, after[b], GUEST_PTR(self)[b]);
		}
		if (ga.eax != g->eax || ga.esp != g->esp || ga.ebx != g->ebx ||
		    ga.esi != g->esi || ga.edi != g->edi || ga.ebp != g->ebp ||
		    ga.top != g->top || ga.fcw != g->fcw)
			note(w, D_REGS,
			     "game eax %08x esp %08x top %u fcw %04x, native eax %08x esp %08x top %u fcw %04x",
			     ga.eax, ga.esp, ga.top, ga.fcw, g->eax, g->esp,
			     g->top, g->fcw);
	}
	g_st.bad += bad0 != g_st.diff[0] + g_st.diff[1] + g_st.diff[2] +
				    g_st.diff[3] + g_st.diff[4];
	/* the game's result kept */
	memcpy(GUEST_PTR(self), after, span);
	memcpy(GUEST_PTR(g0.esp), args1, argn);
	*g = ga;
}

static void wrap(Guest *g, int w)
{
	if (g_depth) {
		/*
		 *  (inside the dry check's game run: the game's,
		 *  uncounted)
		 */
		(*k_wrap[w].orig)(g);
		return;
	}
	g_st.calls[w]++;
	uint32_t W = 0;
	const int why = handoff(g, w, &W);

	if (why >= 0) {
		g_st.fb[why]++;
		(*k_wrap[w].orig)(g);
		return;
	}
	if (g_dry) {
		dry(g, w, W);
		return;
	}
	g_st.native[w]++;
	struct Out o;
#if defined(NUI_BUILT)
	/* (FFXI_GX_NATIVE_UI: decided once here, at the writer's top) */
	if (g_nui_on) {
		wrap_gx(g, w, W);
		return;
	}
#endif
	native_body(g, w, W, &o);
	finish(g, w, &o);
}
static void w_sprite(Guest *g)
{
	wrap(g, W_SPRITE);
}
static void w_build(Guest *g)
{
	wrap(g, W_BUILD);
}
static void w_build2(Guest *g)
{
	wrap(g, W_BUILD2);
}
static void w_glyph(Guest *g)
{
	wrap(g, W_GLYPH);
}
static void w_scaled(Guest *g)
{
	wrap(g, W_SCALED);
}

static void install(void)
{
	const int on = g_ok && (g_on || g_dry);

	rt_wrap_ui_sprite = on ? w_sprite : NULL;
	rt_wrap_ui_build = on ? w_build : NULL;
	rt_wrap_ui_build2 = on ? w_build2 : NULL;
	rt_wrap_ui_glyph = on ? w_glyph : NULL;
	rt_wrap_ui_scaled = on ? w_scaled : NULL;
	d3d8_ui_pkt_key(g_on && !g_dry ? g_key : 0);
}

/*
 *  the image is the one the native code was written for: ErrPrintf empty, the
 *  constants the code reads
 */
static int check_image(void)
{
	static const struct {
		uint32_t a, bits;
	} k[] = { { FFXI_UIPKT_K_ZERO, 0x00000000u },
		  { FFXI_UIPKT_K_ONE, 0x3f800000u },
		  { FFXI_UIPKT_K_HALF, 0x3f000000u },
		  { FFXI_UIPKT_K_MHALF, 0xbf000000u },
		  { FFXI_UIPKT_K_16, 0x41800000u },
		  { FFXI_UIPKT_K_64TH, 0x3c800000u },
		  { FFXI_UIPKT_K_128TH, 0x3c000000u } };
	if (rd8(A_(FFXI_UIPKT_ERR)) != 0xc3)
		return 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(k); ++i)
		if (rd32(A_(k[i].a)) != k[i].bits)
			return 0;
	return 1;
}

static void log_line(uint64_t now)
{
	char line[1024];
	int n = snprintf(line, sizeof(line),
			 "[uifast] uipkt %s:", g_dry ? "dry" : "on");
	for (int w = 0; w < W_N; ++w)
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%s",
			      k_wname[w], g_st.calls[w] - g_st0.calls[w],
			      w < W_N - 1 ? "," : "");
	n += snprintf(line + n, sizeof(line) - (size_t)n, "; to the game:");
	for (int f = 0; f < FB_N; ++f)
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %s %u%s",
			      k_fbname[f], g_st.fb[f] - g_st0.fb[f],
			      f < FB_N - 1 ? "," : "");
	if (g_dry) {
		uint32_t c = 0;

		for (int w = 0; w < W_N; ++w)
			c += g_st.dry[w] - g_st0.dry[w];
		n += snprintf(line + n, sizeof(line) - (size_t)n,
			      "; compared %u, different %u (", c, g_st.bad);
		for (int d = 0; d < D_N; ++d)
			n += snprintf(line + n, sizeof(line) - (size_t)n,
				      "%s %u%s", k_dname[d], g_st.diff[d],
				      d < D_N - 1 ? ", " : ")");
		n += snprintf(line + n, sizeof(line) - (size_t)n,
			      ", not compared %u", g_st.over - g_st0.over);
		if (UV_ULP_OK)
			n += snprintf(
				line + n, sizeof(line) - (size_t)n,
				", quads with u or v a last bit apart %u (this DOL fuses multiply-adds; the exact check is XI_WII_FP_EXACT=1's DOL)",
				g_st.uv_ulp);
	} else {
		struct D3d8UiPktStats k;

		d3d8_ui_pkt_stats(&k);
		n += snprintf(line + n, sizeof(line) - (size_t)n,
			      "; key: fast %u, compared %u, wrong %u (mode %d)",
			      k.fast, k.full, k.key_wrong, g_key);
	}
	snprintf(line + n, sizeof(line) - (size_t)n, " in %.1f s\n",
		 (double)(now - g_since) / 1e9);
	fputs(line, stderr);
	g_st0 = g_st;
}
#endif

void uipkt_setup(void)
{
#if defined(HAVE_UIPKT)
	const char *dry = getenv("FFXI_UI_PKT_DRY");
	const char *v = getenv("FFXI_UI_PKT");

	g_ok = check_image();
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_UI_PKT_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	if (dry && dry[0] == '1') {
		g_dry = 1;
	} else if (v && (v[0] == '1' || v[0] == '2')) {
		g_on = 1;
		g_key = v[0] - '0';
	}
#if !defined(XI_WII_HOST_TEST)
	/* On by default (key 1); FFXI_UI_PKT=0 uses the game's own. */
	else if (!v || !*v) {
		g_on = 1;
		g_key = 1;
	}
#endif
	if ((g_dry || g_on) && !g_ok)
		fprintf(stderr,
			"[uifast] uipkt: this image is not the one the native code was written for: off\n");
	install();
	g_since = rt_monotonic_ns();
#if defined(NUI_BUILT)
	nui_init(); /* (FFXI_GX_NATIVE_UI: the writers' GX instance) */
#endif
#endif
}

int uipkt_set(int mode)
{
#if defined(HAVE_UIPKT)
	if (g_dry)
		return -2;
	if (!g_ok)
		return -1;
	g_on = mode != 0;
	g_key = mode == 2 ? 2 : 1;
	install();
	fprintf(stderr, "[uifast] uipkt %s (FFXI_UI_PKT, the uipkt lever)\n",
		g_on ? (g_key == 2 ? "native, the key checked" : "native") :
		       "the game's");
	return 0;
#else
	(void)mode;
	return -1;
#endif
}
int uipkt_get(void)
{
#if defined(HAVE_UIPKT)
	return g_dry ? 1 : g_on ? g_key : 0;
#else
	return 0;
#endif
}

unsigned int uipkt_dry_bad(void)
{
#if defined(HAVE_UIPKT)
	return g_st.bad;
#else
	return 0;
#endif
}
unsigned int uipkt_dry_calls(void)
{
	unsigned int n = 0;
#if defined(HAVE_UIPKT)
	for (int w = 0; w < W_N; ++w)
		n += g_st.dry[w];
#endif
	return n;
}
unsigned int uipkt_native_calls(void)
{
	unsigned int n = 0;
#if defined(HAVE_UIPKT)
	for (int w = 0; w < W_N; ++w)
		n += g_st.native[w];
#endif
	return n;
}
unsigned int uipkt_game_calls(void)
{
	unsigned int n = 0;
#if defined(HAVE_UIPKT)
	for (int f = 0; f < FB_N; ++f)
		n += g_st.fb[f];
#endif
	return n;
}

void uipkt_frame(void)
{
#if defined(HAVE_UIPKT)
#if defined(NUI_BUILT)
	nui_frame(); /* (the [nui] line, every 600 frames while it is on) */
#endif
	if (!(g_on || g_dry) || (!g_dry && !g_log))
		return;
	const uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	uint32_t c = 0;

	for (int w = 0; w < W_N; ++w)
		c += g_st.calls[w] - g_st0.calls[w];
	if (c)
		log_line(now);
	g_since = now;
#endif
}
