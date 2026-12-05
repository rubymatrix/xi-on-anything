/*
 * KzObject::Draw as native code (host/kzdraw.h).
 *
 * The kz_draw wrap (thiscall on the KzObject, seven arguments, ret 0x1c) runs
 * the body here: the prologue (cached device matrices, the texture matrices of
 * reflection, shine and projection, material and colour), the render and stage
 * states, the part loop and each part's lights and mesh calls, then the states
 * after them.
 *
 * COM setter calls become d3d8_host_* calls. The transform wrapper, the palette
 * slot and SetLight's checks are done inline, as are the matrix movers. The
 * arithmetic and everything else stays the game's, called with the stack and
 * return address the game's code gives it, because some callees (the pose wrap)
 * tell callers apart by return address. Return sites are offsets from the
 * wrapped functions' addresses in build.h.
 *
 * The result matches the game's: guest words, device calls in order, registers.
 * The arithmetic is exact in either precision control.
 *
 * Lights once (FFXI_KZDRAW_LIGHTS=1) sets an actor's lights before its first
 * part and clears them after its last, as the PS2's MakePacketParam does. The
 * device state at each mesh draw only matches the game's while a mesh draw sets
 * no light of its own, so judge it by the picture.
 *
 * FFXI_KZDRAW_DRY=1 traces the game's run (d3d8_set_call_trace), then runs the
 * native plan from the same entry state with device calls recorded and stateful
 * guest calls skipped, and compares calls, written words and registers. Skipped
 * callees write some of the same words (the mesh draws' primitive count, the
 * pose's flags, the world transform cache), so the game's run is watched at
 * those calls and the plan replays their changes.
 */
#include "kzdraw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "../runtime/portable/winapi/d3d8.h"
#include "runtime.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#if defined(FFXI_WRAP_KZ_DRAW) && defined(FFXI_KZDRAW_WORLD_COPY) &&         \
	defined(FFXI_WRAP_POSE) && defined(FFXI_WRAP_MAT_MUL) &&             \
	defined(FFXI_SCENE_DEV) && defined(FFXI_SCENE_ACTOR_LIGHTS) &&       \
	defined(FFXI_SCENE_ACTOR_AMBIENT) &&                                 \
	defined(FFXI_SCENE_ACTOR_MATERIAL) && defined(FFXI_SCENE_TINT) &&    \
	defined(FFXI_SCENE_SHINE) && defined(FFXI_SCENE_SKIN_FORCE) &&       \
	defined(FFXI_CHARS_B_PRIMS) && defined(FFXI_CHARS_B_ENV_XF) &&       \
	defined(FFXI_CHARS_B_REFLECT_XF) && defined(FFXI_CHARS_B_PROJECT) && \
	defined(FFXI_KZ_C_ZERO) && defined(FFXI_POSE_CAMERA) &&              \
	defined(FFXI_SCENE_TEX_MGR) && defined(FFXI_SCENE_RES_MGR) &&        \
	defined(FFXI_SCENE_TEX_FIND) && defined(FFXI_SCENE_LIGHT_FACTOR) &&  \
	defined(FFXI_WRAP_MESH_DRAW) && defined(FFXI_KZDRAW_PART) &&         \
	defined(FFXI_KZDRAW_PART_END) && defined(FFXI_KZDRAW_LIGHT_F) &&     \
	defined(FFXI_NAME2_SET_TRANSFORM)
#define HAVE_KZDRAW 1
#endif

#if defined(HAVE_KZDRAW)

#define A_(a) ((uint32_t)(a) + RD)

/*
 *  tests/wii/kzdraw_test.c's mutations (a build with KZDRAW_MUTATE: each must
 *  be caught by the test)
 */
#if defined(KZDRAW_MUTATE)
int kzdraw_mut;
#define MUT(n) (kzdraw_mut == (n))
#else
#define MUT(n) ((void)(n), 0)
#endif

/* the addresses, the game's static ones (A_ adds the image's delta) */
enum {
	K_DEV = FFXI_SCENE_DEV,
	/* two slots of 0x68 bytes */
	K_LIGHTS = FFXI_SCENE_ACTOR_LIGHTS,
	K_LIGHTS_END = FFXI_SCENE_ACTOR_LIGHTS + 0xd0,
	K_AMBIENT = FFXI_SCENE_ACTOR_AMBIENT,
	K_MATERIAL = FFXI_SCENE_ACTOR_MATERIAL,
	K_TINT = FFXI_SCENE_TINT,
	K_SHINE = FFXI_SCENE_SHINE,
	K_SKIN_FORCE = FFXI_SCENE_SKIN_FORCE,
	K_PRIMS = FFXI_CHARS_B_PRIMS,
	K_ENV_XF = FFXI_CHARS_B_ENV_XF,
	K_REFLECT_XF = FFXI_CHARS_B_REFLECT_XF,
	K_PROJECT = FFXI_CHARS_B_PROJECT,
	K_C_ZERO = FFXI_KZ_C_ZERO,
	K_CAMERA = FFXI_POSE_CAMERA,
	K_TEX_MGR = FFXI_SCENE_TEX_MGR,
	K_RES_MGR = FFXI_SCENE_RES_MGR,
	K_WORLD_COPY = FFXI_KZDRAW_WORLD_COPY,
	K_VIEW_COPY = FFXI_KZDRAW_VIEW_COPY,
	K_PROJ_COPY = FFXI_KZDRAW_PROJ_COPY,
	K_SHINE_XF = FFXI_KZDRAW_SHINE_XF,
	K_PROJECT_XF = FFXI_KZDRAW_PROJECT_XF,
	K_PROJECT_OFF = FFXI_KZDRAW_PROJECT_OFF,
	K_WORLD2 = FFXI_KZDRAW_WORLD2,
	K_SHADOW_CAM = FFXI_KZDRAW_SHADOW_CAM,
	K_SCRATCH_A = FFXI_KZDRAW_SCRATCH_A,
	K_SCRATCH_B = FFXI_KZDRAW_SCRATCH_B,
	K_BYTE_SCALE = FFXI_KZDRAW_BYTE_SCALE,
	K_MAT_TEMPLATE = FFXI_KZDRAW_MAT_TEMPLATE,
	K_DRAWS = FFXI_KZDRAW_DRAWS,
	K_FLAG_E8 = FFXI_KZDRAW_FLAG_E8,
	K_TEX_NAME = FFXI_KZDRAW_TEX_NAME,
	K_BUF_ARG = FFXI_KZDRAW_BUF_ARG,
	K_BUF_MGR = FFXI_KZDRAW_BUF_MGR,
	K_IN_A = FFXI_KZDRAW_IN_A,
	K_IN_B = FFXI_KZDRAW_IN_B,
	K_IN_C = FFXI_KZDRAW_IN_C,
	K_IN_D = FFXI_KZDRAW_IN_D,
	K_IN_E = FFXI_KZDRAW_IN_E,
	K_IN_F = FFXI_KZDRAW_IN_F,
	K_IN_G = FFXI_KZDRAW_IN_G,
	K_WINDOWED = FFXI_KZDRAW_WINDOWED,
};

/*
 *  the guest functions the native code calls (the game's own, through their
 *  translations)
 */
enum {
	F_ROT3,
	F_XFORM3,
	F_ADD2,
	F_LOOKUP,
	F_ATT_SET,
	F_ATT_A,
	F_ATT_END,
	F_ATT_C,
	F_STAGE_A,
	F_STAGE_B,
	F_SBLOCK,
	F_COL_A,
	F_COL_B,
	F_COL_C,
	F_SHADOW,
	F_BUFMAKE,
	F_BUFFREE,
	F_POSE,
	F_MUL,
	F_LIGHTF,
	F_TEXFIND,
	F_N
};
static const uint32_t k_fa[F_N] = {
	FFXI_KZDRAW_FN_10027D70, FFXI_KZDRAW_FN_10028010,
	FFXI_KZDRAW_FN_10026D60, FFXI_KZDRAW_FN_10039220,
	FFXI_KZDRAW_FN_1001D1A0, FFXI_KZDRAW_FN_1001D050,
	FFXI_KZDRAW_FN_1001D160, FFXI_KZDRAW_FN_1001D1C0,
	FFXI_KZDRAW_FN_10026020, FFXI_KZDRAW_FN_10025680,
	FFXI_KZDRAW_FN_10009800, FFXI_KZDRAW_FN_10038880,
	FFXI_KZDRAW_FN_10038890, FFXI_KZDRAW_FN_10038C20,
	FFXI_KZDRAW_FN_10033BB0, FFXI_KZDRAW_FN_1003B020,
	FFXI_KZDRAW_FN_1003B1D0, FFXI_WRAP_POSE,
	FFXI_WRAP_MAT_MUL,	 FFXI_SCENE_LIGHT_FACTOR,
	FFXI_SCENE_TEX_FIND
};
static GuestFn k_f[F_N];

/* ---- a record of device calls: the game's (the trace) and the plan's ---- */
enum { EV_RS = 1, EV_TSS, EV_MAT, EV_LIGHT, EV_LENABLE, EV_XF, EV_MARK };
struct Ev {
	uint8_t kind;
	/*
	 *  off: the words (a light's 26, a transform's 16, a material's
	 *  17) in the pool
	 */
	uint32_t a, b, c, off;
};
enum { TR_EV = 3072, TR_POOL = 24576 };
struct Tr {
	struct Ev *ev;
	uint32_t *pool;
	uint32_t n, np, own; /* own: the device calls (not the marks) */
	int over;
};
static struct Tr g_tr_game, g_tr_nat, g_tr_c9;

static void tr_add(struct Tr *t, int kind, uint32_t a, uint32_t b, uint32_t c,
		   const uint32_t *w, unsigned int nw)
{
	if (!t->ev)
		return;
	if (t->n >= TR_EV || t->np + nw > TR_POOL) {
		t->over = 1;
		return;
	}
	struct Ev *e = &t->ev[t->n++];

	e->kind = (uint8_t)kind;
	e->a = a;
	e->b = b;
	e->c = c;
	e->off = t->np;
	t->own += kind != EV_MARK;
	if (nw)
		memcpy(t->pool + t->np, w, nw * 4u);
	t->np += nw;
}

/* ---- the native body ---- */
struct Stats {
	uint32_t calls, early, hidden, parts, meshes, rs, tss, mat, xf, lights,
		le, guest, vcalls, skipped_light;
	uint32_t dry_n, dry_diff, dry_c9_n, dry_c9_diff, dry_over, dry_skip;
	uint32_t shadows; /* dry: the ground shadow's host walks watched */
};
static struct Stats g_st, g_st0;
static int g_on, g_dry, g_log, g_c9, g_off, g_bad, g_checked;
static uint64_t g_since;
static uint32_t g_frames;
static char g_first[240];

struct Orc;
struct KD {
	Guest *g;
	/*
	 *  NULL: the device calls are made; else recorded there and the
	 *  stateful guest calls skipped
	 */
	struct Tr *plan;
	int c9;
	uint32_t E, self;
	/*
	 *  the oracle (a plan): the pose's answers the game's run gave, by the
	 *  call's two sites
	 */
	int pose_seen[2];
	uint32_t pose_eax[2], pose_ecx[2], pose_edx[2];
	/*
	 *  (the dry check's plan) the watched callees of the game's
	 *  run, taken in order from or_i
	 */
	struct Orc *orc;
	uint32_t or_i;
	int or_bad;
	char or_why[200];
};
static void or_skip(struct KD *k, int f, uint32_t ret, uint32_t ecx,
		    unsigned int n, const uint32_t *args);
static void or_mesh(struct KD *k, uint32_t mesh, const uint32_t *args);

static inline float u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, 4);
	return f;
}
static inline uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static void copyw(uint32_t to, uint32_t from, unsigned int n)
{
	for (unsigned int i = 0; i < n; ++i)
		wr32(to + 4u * i, rd32(from + 4u * i));
}
/* f_100279b0: the identity (its zeros, then its ones) */
static void ident(uint32_t at)
{
	for (unsigned int i = 0; i < 16; ++i)
		wr32(at + 4u * i, (i & 3u) == (i >> 2) ? 0x3f800000u : 0u);
}
/*
 *  f_10027b30: a scale matrix of v's three floats (the other words zero, word
 *  15 one)
 */
static void scale_matrix(uint32_t at, uint32_t v)
{
	for (unsigned int i = 0; i < 16; ++i)
		wr32(at + 4u * i, 0);
	wr32(at, rd32(v)), wr32(at + 0x14, rd32(v + 4)),
		wr32(at + 0x28, rd32(v + 8)), wr32(at + 0x3c, 0x3f800000u);
}
/* f_10027cf0: the translation (words 12..14) from v's three floats */
static void set_trans(uint32_t at, uint32_t v)
{
	wr32(at + 0x30, rd32(v)), wr32(at + 0x34, rd32(v + 4)),
		wr32(at + 0x38, rd32(v + 8));
}

/*
 * a guest function from native code: the arguments pushed (args[0] the first),
 * the return address, ecx; what the game's code would have: esp back where it
 * was after the call. A plan skips what is not pure and answers 0
 */
static uint32_t gcall(struct KD *k, uint32_t sp, int f, uint32_t ret,
		      uint32_t ecx, unsigned int n, const uint32_t *args,
		      int pure)
{
	Guest *g = k->g;

	if (k->plan && !pure) {
		or_skip(k, f, ret, ecx, n, args);
		return 0;
	}
	uint32_t bx = g->ebx, bp = g->ebp, si = g->esi, di = g->edi, esp = sp;

	for (unsigned int i = n; i-- > 0;) {
		esp -= 4u;
		wr32(esp, args[i]);
	}
	esp -= 4u;
	wr32(esp, A_(ret));
	g->esp = esp;
	g->ecx = ecx;
	k_f[f](g);
	g->esp = sp;
	g->ebx = bx;
	g->ebp = bp;
	g->esi = si;
	g->edi = di;
	g_st.guest++;
	return g->eax;
}
/* a virtual call (the object's vtable slot off, thiscall) */
static uint32_t vcall(struct KD *k, uint32_t sp, uint32_t obj, uint32_t off,
		      uint32_t ret, unsigned int n, const uint32_t *args)
{
	Guest *g = k->g;

	if (k->plan)
		return 0;
	uint32_t target = rd32(rd32(obj) + off);
	uint32_t bx = g->ebx, bp = g->ebp, si = g->esi, di = g->edi, esp = sp;

	for (unsigned int i = n; i-- > 0;) {
		esp -= 4u;
		wr32(esp, args[i]);
	}
	esp -= 4u;
	wr32(esp, A_(ret));
	g->esp = esp;
	g->ecx = obj;
	rt_call_indirect(g, target);
	g->esp = sp;
	g->ebx = bx;
	g->ebp = bp;
	g->esi = si;
	g->edi = di;
	g_st.vcalls++;
	return g->eax;
}

/* ---- the device, as the COM calls it ---- */
static void d_rs(struct KD *k, uint32_t s, uint32_t v)
{
	if (k->plan)
		tr_add(k->plan, EV_RS, s, v, 0, NULL, 0);
	else {
		d3d8_host_rs(s, v);
		g_st.rs++;
	}
}
static void d_tss(struct KD *k, uint32_t stage, uint32_t type, uint32_t v)
{
	if (MUT(1) && stage == 1 && type == 3 && v == 3)
		v = 2;
	if (k->plan)
		tr_add(k->plan, EV_TSS, stage, type, v, NULL, 0);
	else {
		d3d8_host_tss(stage, type, v);
		g_st.tss++;
	}
}
static void d_le(struct KD *k, uint32_t i, uint32_t on)
{
	if (k->plan)
		tr_add(k->plan, EV_LENABLE, i, on, 0, NULL, 0);
	else {
		d3d8_host_light_enable(i, (int)on);
		g_st.le++;
	}
}
/*
 *  SetTransform(0x100, the matrix at guest address m) as f_1000bd50 does: its
 *  copy at device+0x93c, then the call
 */
static void d_world(struct KD *k, uint32_t gfx, uint32_t m)
{
	uint32_t w[16];

	for (unsigned int i = 0; i < 16; ++i)
		w[i] = rd32(m + 4u * i);
	copyw(gfx + 0x93c, m, 16);
	if (k->plan)
		tr_add(k->plan, EV_XF, 0x100, 0, 0, w, 16);
	else {
		d3d8_host_transform(0x100, w);
		g_st.xf++;
	}
}
static void d_material(struct KD *k)
{
	uint32_t w[17];

	for (unsigned int i = 0; i < 17; ++i)
		w[i] = rd32(A_(K_MATERIAL) + 4u * i);
	if (k->plan)
		tr_add(k->plan, EV_MAT, 0, 0, 0, w, 17);
	else {
		d3d8_host_material(w);
		g_st.mat++;
	}
}
/*
 * SetLight(index, the D3DLIGHT8 at lp) through f_1000bf30: a point light with a
 * negative range or quadratic attenuation, a directional one without a
 * direction and any other type refused; then the windowed factor (f_1000be50,
 * which answers 0 at once with the windowed flag clear) on a copy, set if it
 * says 1
 */
static void d_light(struct KD *k, uint32_t sp, uint32_t gfx, uint32_t idx,
		    uint32_t lp)
{
	uint32_t w[26];

	for (unsigned int i = 0; i < 26; ++i)
		w[i] = rd32(lp + 4u * i);
	float z = rdf32(A_(K_C_ZERO));

	if (w[0] == 1) {
		if ((double)u2f(w[19]) < (double)z ||
		    (double)u2f(w[23]) < (double)z)
			return;
	} else if (w[0] == 3) {
		if ((double)u2f(w[16]) == (double)z &&
		    (double)u2f(w[17]) == (double)z &&
		    (double)u2f(w[18]) == (double)z && !MUT(4))
			return;
	} else
		return;
	if (rd32(A_(K_WINDOWED)) != 0) {
		/* f_1000be50 on a copy of the light (this = the device) */
		uint32_t cp = sp - 0x68u;

		for (unsigned int i = 0; i < 26; ++i)
			wr32(cp + 4u * i, w[i]);
		uint32_t arg = cp;

		if ((gcall(k, cp, F_LIGHTF, (FFXI_KZDRAW_LIGHT_F + 0xb4u), gfx,
			   1, &arg, 1) &
		     0xffu) == 1)
			for (unsigned int i = 0; i < 26; ++i)
				w[i] = rd32(cp + 4u * i);
	}
	if (k->plan)
		tr_add(k->plan, EV_LIGHT, idx, 0, 0, w, 26);
	else {
		d3d8_host_light(idx, w);
		g_st.lights++;
	}
}

/* ---- the part (f_1002a3b0) and the part loop (f_1002c360) ---- */
/*
 *  the part's lights: the ambient, lights 0 and 1 from the actor's slots (set
 *  and enabled, or disabled), LIGHTING on
 */
static void part_lights(struct KD *k, uint32_t sp, uint32_t gfx)
{
	d_rs(k, 0x8b, rd32(A_(K_AMBIENT)));
	for (uint32_t i = 0, slot = A_(K_LIGHTS); slot < A_(K_LIGHTS_END);
	     ++i, slot += 0x68u) {
		if (rd32(slot) != 0) {
			d_light(k, sp, gfx, i, slot);
			d_le(k, i, 1);
		} else
			d_le(k, i, 0);
	}
	d_rs(k, 0x89, 1);
}
static void lights_off(struct KD *k)
{
	for (uint32_t i = 0; i < (MUT(2) ? 3u : 4u); ++i)
		d_le(k, i, 0);
}

/*
 *  one mesh's buffers (f_1003b210 for each of the four that are missing,
 *  f_1003b3c0 on all eight on a failure)
 */
static int make_buf(struct KD *k, uint32_t sp, uint32_t slot, uint32_t ebx,
		    uint32_t ret)
{
	if (rd32(slot) != 0)
		return 0;
	uint32_t a[6] = { 12u * ebx + 4u,      0x208u, 0,
			  rd32(A_(K_BUF_ARG)), slot,   0 };
	return (int32_t)gcall(k, sp, F_BUFMAKE, ret, rd32(A_(K_BUF_MGR)), 6, a,
			      0) < 0;
}

/*
 * A mesh's missing buffers: the first pair, then the second when the resource
 * asks for it. On a failure all eight slots are freed.
 */
static void mesh_bufs(struct KD *k, uint32_t P0, uint32_t mesh, uint32_t res,
		      uint32_t ebx)
{
	static const uint32_t made[4] = { 0x134u, 0x16cu, 0x1bbu, 0x1f3u };
	static const uint32_t freed[4] = { 0x21cu, 0x233u, 0x24fu, 0x26bu };
	uint32_t t;
	int bad;

	bad = make_buf(k, P0, mesh + 0x1c, ebx, FFXI_KZDRAW_PART + made[0]) ||
	      make_buf(k, P0, mesh + 0x24, ebx, FFXI_KZDRAW_PART + made[1]);
	t = bad ? 0 : rd32(res + 0x34);
	t = t ? rd32(t) : 0;
	if (!bad && (rd8(t + 0x34) & 1))
		bad = make_buf(k, P0, mesh + 0x2c, ebx,
			       FFXI_KZDRAW_PART + made[2]) ||
		      make_buf(k, P0, mesh + 0x34, ebx,
			       FFXI_KZDRAW_PART + made[3]);
	if (!bad)
		return;
	for (uint32_t i = 0, esi = mesh + 0x24; i < 2; ++i, esi += 4) {
		const uint32_t sl[4] = { esi - 8, esi, esi + 8, esi + 0x10 };

		for (int j = 0; j < 4; ++j) {
			uint32_t a = sl[j];

			if (!rd32(sl[j]))
				continue;
			gcall(k, P0, F_BUFFREE, FFXI_KZDRAW_PART + freed[j],
			      rd32(A_(K_BUF_MGR)), 1, &a, 0);
			wr32(sl[j], 0);
		}
	}
}

static void part_meshes(struct KD *k, uint32_t P0, uint32_t part,
			uint32_t actor, uint32_t scale)
{
	Guest *g = k->g;
	(void)g;
	uint32_t head = part + 0x20u; /* f_10029e70 */
	uint32_t mesh = rd32(head);

	if (!k->plan) {
		for (uint32_t cur = head; mesh;) {
			uint32_t res = vcall(k, P0, mesh, 0x2c,
					     (FFXI_KZDRAW_PART + 0xe4u), 0,
					     NULL);
			uint32_t ebx = res ? rd32(res + 0x58) : 0;

			if (res && ebx && rd32(mesh + 0x14) == 0) {
				mesh_bufs(k, P0, mesh, res, ebx);
				wr32(mesh + 0x14, ebx);
			}
			cur = rd32(cur) + 4u;
			mesh = rd32(cur);
		}
	}
	/*
	 *  the draws: each mesh with +0xc clear gets its buffers' handles in
	 *  its resource and its vt+0x1c call
	 */
	wr32(P0 + 0x14, 0);
	wr32(P0 + 0x18, 0);
	for (uint32_t slot = head; rd32(slot);) {
		uint32_t m = rd32(slot);

		if (rd32(m + 0xc) == 0) {
			if (k->plan) {
				const uint32_t a[6] = {
					actor,	    k->self,
					part,	    MUT(12) ? 0 : scale,
					P0 + 0x14u, P0 + 0x18u
				};
				tr_add(k->plan, EV_MARK, 0, 0, 0, NULL, 0);
				or_mesh(k, m, a);
			} else {
				uint32_t res = vcall(
					k, P0, m, 0x2c,
					(FFXI_KZDRAW_PART + 0x2cbu), 0, NULL);
				if (res) {
					uint32_t i = rd32(m + 0x18);

					wr32(res + 0x44,
					     rd32(m + i * 4u + 0x1c));
					i = rd32(m + 0x18);
					wr32(res + 0x48,
					     rd32(m + i * 4u + 0x24));
					i = rd32(m + 0x18);
					wr32(res + 0x50,
					     rd32(m + i * 4u + 0x2c));
					i = rd32(m + 0x18);
					wr32(res + 0x54,
					     rd32(m + i * 4u + 0x34));
				}
				uint32_t a[6] = {
					actor,	    k->self,
					part,	    MUT(12) ? 0 : scale,
					P0 + 0x14u, P0 + 0x18u
				};
				vcall(k, P0, m, 0x1c,
				      (FFXI_KZDRAW_PART + 0x314u), 6, a);
				g_st.meshes++;
			}
		}
		slot = rd32(slot) + 4u;
	}
}

/*
 *  f_1002c360 with f_1002a3b0 in it: this = the KzObject, the actor and the
 *  scale its arguments; sp: the draw's esp (S)
 */
static void part_loop(struct KD *k, uint32_t S, uint32_t gfx, uint32_t actor,
		      uint32_t scale)
{
	uint32_t self = k->self;

	if (rd32(self + 0x30) & 4u)
		return;
	uint32_t slot = self + 0x44u; /* f_1002b5a0 */
	uint32_t part = rd32(slot);

	if (!part)
		return;
	const uint32_t E2 = S - 12u, Sl = E2 - 16u, E3 = Sl - 16u,
		       P0 = E3 - 0x20u;
	int first = 1;

	do {
		g_st.parts++;
		if (k->c9) {
			if (first)
				part_lights(k, P0, gfx);
		}
		/*
		 *  the part's texture (f_1003af10 of the texture manager, once)
		 */
		if (rd32(part + 0xc4) == 0xffffffffu) {
			uint32_t r = rd32(A_(K_RES_MGR));

			r = rd32(r + 0x40008u);
			r = r ? rd32(r) : 0;
			uint32_t a[2] = { rd32(A_(K_TEX_NAME)), r };
			uint32_t e = gcall(k, P0, F_TEXFIND,
					   (FFXI_KZDRAW_PART + 0x40u),
					   rd32(A_(K_TEX_MGR)), 2, a, 0);
			if (!k->plan)
				wr32(part + 0xc4, e);
		}
		if (!k->c9)
			part_lights(k, P0, gfx);
		first = 0;
		part_meshes(k, P0, part, actor, scale);
		if (!k->c9)
			lights_off(k);
		slot = part + 4u;
		part = rd32(slot);
	} while (part);
	if (k->c9)
		lights_off(k);
	d_tss(k, 1, 0x18, 0);
	d_tss(k, 1, 0x0b, 0);
	wr32(self + 0x30, rd32(self + 0x30) | (MUT(6) ? 8u : 4u));
}

/* ---- the state tables (f_1002b6e0's, in its order) ---- */
struct St {
	/* 1 SetRenderState(a, b), 0 SetTextureStageState(a, b, c) */
	uint8_t rs;
	uint8_t a;
	uint8_t b;
	uint8_t c;
};
#define RS(s, v) { 1, s, v, 0 }
#define TS(st, t, v) { 0, st, t, v }
/* 1002bb73 .. 1002be2e */
static const struct St k_seg1[] = {
	RS(0x19, 5),	RS(7, 1),	RS(0xe, 1),	RS(9, 2),
	RS(0x8f, 1),	TS(0, 0x10, 2), TS(0, 0x11, 2), TS(0, 0xd, 3),
	TS(0, 0xe, 3),	TS(0, 1, 5),	TS(0, 2, 2),	TS(0, 3, 1),
	TS(0, 4, 5),	TS(0, 5, 2),	TS(0, 6, 3),	TS(1, 0x10, 2),
	TS(1, 0x11, 2), TS(1, 0x12, 0), TS(1, 0xd, 3),	TS(1, 0xe, 3),
	TS(1, 1, 5),	TS(1, 2, 1),	TS(1, 3, 3),	TS(1, 4, 6),
	TS(1, 5, 1),	TS(1, 6, 3),	TS(1, 0xb, 0),	TS(1, 0x18, 0),
	TS(2, 1, 1),	TS(2, 4, 1),	RS(0x1c, 1)
};
/* 1002bf8d .. 1002c17e (after the part loop and the draw counter) */
static const struct St k_seg4[] = {
	RS(0x16, 1),   RS(0x19, 8),    RS(0x18, 0x60), RS(9, 2),
	RS(0x8f, 0),   TS(0, 0x10, 2), TS(0, 0x11, 2), TS(0, 0xd, 3),
	TS(0, 0xe, 3), TS(0, 1, 5),    TS(0, 2, 2),    TS(0, 3, 1),
	TS(0, 4, 5),   TS(0, 5, 2),    TS(0, 6, 1),    TS(1, 1, 1),
	TS(1, 4, 1),   TS(1, 0xb, 0),  TS(1, 0x18, 0), RS(0x1b, 0),
	RS(0x1c, 0),   RS(0x30, 0),    RS(0x1d, 0)
};
static void run_tab(struct KD *k, const struct St *t, unsigned int n)
{
	for (unsigned int i = 0; i < n; ++i) {
		if (t[i].rs)
			d_rs(k, t[i].a, t[i].b);
		else
			d_tss(k, t[i].a, t[i].b, t[i].c);
	}
}

/*
 *  the x87's `fcomp` against the constant at K_C_ZERO and a jump on equal: an
 *  ordered equal
 */
static int eq_zero(uint32_t bits)
{
	return (double)u2f(bits) == (double)rdf32(A_(K_C_ZERO));
}

/*
 *  what the function leaves: ebx, ebp, esi, edi as they were, esp past the
 *  arguments (ret 0x1c)
 */
static void leave(struct KD *k, uint32_t bx, uint32_t bp, uint32_t si,
		  uint32_t di)
{
	Guest *g = k->g;

	g->ebx = bx;
	g->ebp = bp;
	g->esi = si ^ (MUT(5) ? 1u : 0u);
	g->edi = di;
	g->esp = k->E + 0x20u;
}

static void body(struct KD *k)
{
	Guest *g = k->g;
	const uint32_t E = g->esp, S = E - 0x8c;
	const uint32_t bx0 = g->ebx, bp0 = g->ebp, si0 = g->esi, di0 = g->edi;
	const uint32_t self = g->ecx;

	k->E = E;
	k->self = self;
	const uint32_t A1 = rd32(E + 4), A2 = rd32(E + 8), A4 = rd32(E + 0x10),
		       A6 = rd32(E + 0x18), A7 = rd32(E + 0x1c);
	const uint32_t gfx = rd32(A_(K_DEV));

	g_st.calls++;
	copyw(S + 0x3c, A4, 4); /* f_10026e90 */
	if (!MUT(11))
		wr32(A_(K_PRIMS), 0); /* [0x10458658] = 0 */
	wr32(gfx + 0x9fc, 0); /* f_1000be10(0) */
	wr32(self + 0x30, rd32(self + 0x30) | 1u);
	const uint32_t scale = rd32(A1 + 0xbc);

	wr32(S + 0x10, scale);
	copyw(A_(K_WORLD_COPY), gfx + 0x93c, 16); /* f_1000bdb0 (0x100, 2, 3) */
	copyw(A_(K_VIEW_COPY), gfx + 0x97c, 16);
	copyw(A_(K_PROJ_COPY), gfx + 0x9bc, 16);
	int pose_site = -1;

	if (rd8(A_(K_SKIN_FORCE)) != 0 || rd8(self + 0xb8) != 1) {
		uint32_t zw = rd32(A6 + 0xc);
		uint32_t pa[4];
		uint32_t al;

		if (zw == 0xbf800000u || eq_zero(zw)) {
			pa[0] = A1;
			pa[1] = A2;
			pa[2] = scale;
			pa[3] = 0;
			pose_site = 1;
			al = gcall(k, S, F_POSE, (FFXI_WRAP_KZ_DRAW + 0xfbu),
				   self, 4, pa, 0);
			if (k->plan)
				al = k->pose_seen[1] ? k->pose_eax[1] : 1;
			if ((al & 0xffu) == 0) {
				if (k->plan)
					g->ecx = k->pose_ecx[1],
					g->edx = k->pose_edx[1];
				/*
				 *  1002c259: ecx = [0x10458658]; [self + 0xb4]
				 *  = ecx
				 */
				g->eax = al;
				g->ecx = rd32(A_(K_PRIMS));
				wr32(self + 0xb4, g->ecx);
				leave(k, bx0, bp0, si0, di0);
				g_st.early++;
				return;
			}
		} else {
			pa[0] = A1, pa[1] = A2, pa[2] = MUT(9) ? 0 : scale,
			pa[3] = A6;
			pose_site = 0;
			al = gcall(k, S, F_POSE, (FFXI_WRAP_KZ_DRAW + 0xccu),
				   self, 4, pa, 0);
			if (k->plan)
				al = k->pose_seen[0] ? k->pose_eax[0] : 1;
			if ((al & 0xffu) == 0) {
				if (k->plan)
					g->ecx = k->pose_ecx[0],
					g->edx = k->pose_edx[0];
				g->eax = rd32(A_(K_PRIMS));
				wr32(self + 0xb4, g->eax);
				leave(k, bx0, bp0, si0, di0);
				g_st.early++;
				return;
			}
		}
	}
	(void)pose_site;
	/*
	 *  1002b7e3: the reflection's matrix: the identity with -1 at [1][1]
	 *  and [2][2], times the camera's turns
	 */
	const uint32_t cam = rd32(A_(K_CAMERA)) + 0x294u; /* f_10015240 */
	uint32_t a1;

	ident(A_(K_REFLECT_XF));
	wr32(A_(K_REFLECT_XF) + 0x14, 0xbf800000u);
	wr32(A_(K_REFLECT_XF) + 0x28, 0xbf800000u);
	a1 = cam;
	gcall(k, S, F_ROT3, (FFXI_WRAP_KZ_DRAW + 0x131u), A_(K_REFLECT_XF), 1,
	      &a1, 1);
	a1 = A_(K_SHADOW_CAM);
	gcall(k, S, F_ROT3, (FFXI_WRAP_KZ_DRAW + 0x140u), A_(K_REFLECT_XF), 1,
	      &a1, 1);
	ident(A_(K_ENV_XF));
	/*
	 *  the material: the template, the colour's four bytes as floats in the
	 *  ambient, SetMaterial
	 */
	copyw(A_(K_MATERIAL), A_(K_MAT_TEMPLATE), 17);
	wr32(A_(K_SCRATCH_A), 0);
	uint32_t col = A7;
	double ks = (double)rdf32(A_(K_BYTE_SCALE));

	if (MUT(3))
		col = (col & 0xff00ff00u) | ((col & 0xffu) << 16) |
		      ((col >> 16) & 0xffu);
	wrf32(A_(K_MATERIAL) + 0x10, (float)((double)(col & 0xffu) * ks));
	wrf32(A_(K_MATERIAL) + 0x14,
	      (float)((double)((col >> 8) & 0xffu) * ks));
	wr32(A_(K_SCRATCH_B), 0xbf800000u);
	wrf32(A_(K_MATERIAL) + 0x18,
	      (float)((double)((col >> 16) & 0xffu) * ks));
	wrf32(A_(K_MATERIAL) + 0x1c, (float)((double)(col >> 24) * ks));
	d_material(k);
	wr32(A_(K_TINT), col);
	if ((col & 0xff000000u) == 0)
		goto exit_c;
	col = (col & 0xff808080u) | 0x808080u;
	wr32(A_(K_TINT), col);
	{
		/*
		 *  f_10039410(the colour object, &local): the flag byte is set
		 *  when it finds a live entry
		 */
		wr8(S + 0x14, 0);
		uint32_t lp = S + 0x18;

		gcall(k, S, F_LOOKUP, (FFXI_WRAP_KZ_DRAW + 0x249u), self + 0x9c,
		      1, &lp, 1);
		uint32_t r = rd32(S + 0x18);

		if (r != 0 && rd32(r) != 0)
			wr8(S + 0x14, MUT(10) ? 0 : 1);
		uint32_t aa[2] = { rd32(A_(K_TINT)), rd32(S + 0x14) };

		gcall(k, S, F_ATT_SET, (FFXI_WRAP_KZ_DRAW + 0x26eu),
		      self + 0x74, 2, aa, 0);
		gcall(k, S, F_ATT_A, (FFXI_WRAP_KZ_DRAW + 0x275u), self + 0x74,
		      0, NULL, 0);
	}
	if (rd8(A_(K_SHINE)) != 0) {
		ident(A_(K_SHINE_XF));
		a1 = cam;
		gcall(k, S, F_ROT3, (FFXI_WRAP_KZ_DRAW + 0x29bu),
		      A_(K_SHINE_XF), 1, &a1, 1);
		for (uint32_t o = 0x18; o <= 0x2c; o += 4)
			wr32(S + o, 0x3f000000u);
		ident(S + 0x4c);
		scale_matrix(S + 0x4c, S + 0x18);
		set_trans(S + 0x4c, S + 0x24);
		a1 = MUT(8) ? A_(K_SHINE_XF) : S + 0x4c;
		gcall(k, S, F_MUL, (FFXI_WRAP_KZ_DRAW + 0x308u),
		      MUT(8) ? S + 0x4c : A_(K_SHINE_XF), 1, &a1, 1);
		uint32_t aa[4] = { rd32(A_(K_IN_D)), rd32(A_(K_IN_C)),
				   rd32(A_(K_IN_F)), rd32(A_(K_IN_G)) };
		gcall(k, S, F_STAGE_A, (FFXI_WRAP_KZ_DRAW + 0x32eu),
		      self + 0x8c, 4, aa, 0);
	}
	if (rd8(A_(K_PROJECT)) != 0) {
		copyw(A_(K_PROJECT_XF), A_(K_PROJ_COPY), 16);
		wr32(S + 0x1c, rd32(A_(K_IN_B)));
		wr32(S + 0x18, rd32(A_(K_IN_A)));
		wr32(S + 0x20, 0);
		a1 = S + 0x18;
		gcall(k, S, F_XFORM3, (FFXI_WRAP_KZ_DRAW + 0x37cu),
		      A_(K_PROJECT_XF), 1, &a1, 1);
		wr32(S + 0x24, 0x3f000000u), wr32(S + 0x28, 0xbf000000u),
			wr32(S + 0x2c, 0x3f000000u);
		wr32(S + 0x30, 0x3f000000u), wr32(S + 0x34, 0x3f000000u),
			wr32(S + 0x38, 0x3f000000u);
		ident(S + 0x4c);
		scale_matrix(S + 0x4c, S + 0x24);
		set_trans(S + 0x4c, S + 0x30);
		a1 = S + 0x4c;
		gcall(k, S, F_MUL, (FFXI_WRAP_KZ_DRAW + 0x3e9u),
		      A_(K_PROJECT_XF), 1, &a1, 1);
		{
			uint32_t aa[2] = { A_(K_PROJECT_OFF), S + 0x18 };

			gcall(k, S, F_ADD2, (FFXI_WRAP_KZ_DRAW + 0x3f8u), 0, 2,
			      aa, 1);
			/*
			 *  (cdecl: the caller's add esp, 8; gcall puts esp
			 *  back)
			 */
		}
		uint32_t d = rd32(gfx + 0x194);

		if (d != 0) {
			uint32_t aa[4] = { rd32(A_(K_IN_E)), d,
					   rd32(A_(K_IN_A)), rd32(A_(K_IN_B)) };
			gcall(k, S, F_STAGE_B, (FFXI_WRAP_KZ_DRAW + 0x42cu),
			      self + 0x90, 4, aa, 0);
		}
	}
	if (rd8(A_(K_SKIN_FORCE)) == 0 && rd8(self + 0xb8) == 1) {
		set_trans(A_(K_WORLD_COPY), self + 0x34);
		d_world(k, gfx, A_(K_WORLD_COPY));
		copyw(A_(K_WORLD2), A_(K_WORLD_COPY), 16);
	}
	gcall(k, S, F_SBLOCK, (FFXI_WRAP_KZ_DRAW + 0x483u), gfx, 0, NULL, 0);
	run_tab(k, k_seg1, ARRAY_SIZE(k_seg1));
	if (rd8(gfx + 0x92d) != 0) {
		d_rs(k, 0x8c, 0);
		d_rs(k, 0x23, 3);
		d_rs(k, 0x30, 0);
	} else if (rd8(gfx + 0x92e) != 0) {
		d_rs(k, 0x8c, 3);
		d_rs(k, 0x23, 0);
		d_rs(k, 0x30, rd8(gfx + 0x92f) != 0 ? 1u : 0u);
	}
	d_rs(k, 0x1b, 0);
	d_rs(k, 0x1d, 0);
	{
		uint32_t v = rd32(A_(K_FLAG_E8)) != 0 ? 2u : 0u;

		if (MUT(7))
			d_tss(k, 1, 0x12, v);
		d_tss(k, 0, 0x12, v);
		if (!MUT(7))
			d_tss(k, 1, 0x12, v);
	}
	d_rs(k, 0x18, 0x45);
	part_loop(k, S, gfx, A1, scale);
	wr32(A_(K_DRAWS), rd32(A_(K_DRAWS)) + 1u);
	run_tab(k, k_seg4, ARRAY_SIZE(k_seg4));
	gcall(k, S, F_ATT_END, (FFXI_WRAP_KZ_DRAW + 0xaabu), self + 0x74, 0,
	      NULL, 0);
	{
		uint32_t t = rd32(A_(K_TINT));

		gcall(k, S, F_COL_A, (FFXI_WRAP_KZ_DRAW + 0xab9u), self + 0x9c,
		      1, &t, 0);
		gcall(k, S, F_COL_B, (FFXI_WRAP_KZ_DRAW + 0xac0u), self + 0x9c,
		      0, NULL, 0);
		gcall(k, S, F_COL_C, (FFXI_WRAP_KZ_DRAW + 0xac7u), self + 0x9c,
		      0, NULL, 0);
	}
	d_tss(k, 0, 0x10, 1);
	d_tss(k, 0, 0x11, 1);
	gcall(k, S, F_ATT_C, (FFXI_WRAP_KZ_DRAW + 0xafbu), self + 0x74, 0, NULL,
	      0);
	d_tss(k, 0, 0x10, 2);
	d_tss(k, 0, 0x11, 2);
	{
		uint32_t p = S + 0x3c;

		gcall(k, S, F_SHADOW, (FFXI_WRAP_KZ_DRAW + 0xb36u), self + 0x48,
		      1, &p, 0);
	}
	d_tss(k, 0, 0x10, 2);
	d_tss(k, 0, 0x11, 2);
exit_c:
	/*
	 *  1002c243: edx = [0x10458658]; [self + 0xb4] = edx; the last device
	 *  call left eax 0 and ecx the device's vtable
	 */
	g->eax = 0;
	g->ecx = rd32(rd32(gfx + 0xc));
	g->edx = rd32(A_(K_PRIMS));
	wr32(self + 0xb4, g->edx);
	leave(k, bx0, bp0, si0, di0);
}

/* ---- the wraps ---- */
static int check(void)
{
	/*
	 *  the constants the native code assumes: the zero the lights are
	 *  tested against, the colour byte scale (1/128)
	 */
	if (rd32(A_(K_C_ZERO)) != 0 || rd32(A_(K_BYTE_SCALE)) != 0x3c000000u) {
		fprintf(stderr,
			"[kzdraw] the constants differ from this build's (0x%08x: %08x, 0x%08x: %08x): the game's own function\n",
			(unsigned int)K_C_ZERO, rd32(A_(K_C_ZERO)),
			(unsigned int)K_BYTE_SCALE, rd32(A_(K_BYTE_SCALE)));
		return 0;
	}
	for (int i = 0; i < F_N; ++i) {
		k_f[i] = rt_lookup(k_fa[i]);
		if (!k_f[i]) {
			fprintf(stderr,
				"[kzdraw] no translation at f_%08x: the game's own function\n",
				(unsigned int)k_fa[i]);
			return 0;
		}
	}
	return 1;
}

static void w_native(Guest *g)
{
	if (!g_checked) {
		g_checked = 1;
		g_bad = !check();
	}
	if (g_bad) {
		rt_orig_kz_draw(g);
		return;
	}
	struct KD k;

	memset(&k, 0, sizeof(k));
	k.g = g;
	k.c9 = g_c9;
	body(&k);
}

/* ---- the dry check ---- */
static int tr_alloc(struct Tr *t)
{
	if (!t->ev) {
		t->ev = (struct Ev *)calloc(TR_EV, sizeof(struct Ev));
		t->pool = (uint32_t *)calloc(TR_POOL, 4);
	}
	return t->ev && t->pool;
}

static int in_range(uint32_t a, uint32_t lo, uint32_t hi)
{
	return a >= A_(lo) && a < A_(hi);
}
/*
 *  a COM setter's call made by the game's f_1002b6e0, f_1002c360, f_1002a3b0 or
 *  their thunks (by the return addresses)
 */
static int ours(int kind, uint32_t esp)
{
	uint32_t r = rd32(esp);
	int direct =
		in_range(r, FFXI_WRAP_KZ_DRAW, (FFXI_WRAP_KZ_DRAW + 0xb8du)) ||
		in_range(r, FFXI_KZDRAW_PART_END,
			 (FFXI_KZDRAW_PART_END + 0x70u)) ||
		in_range(r, FFXI_KZDRAW_PART, (FFXI_KZDRAW_PART + 0x343u));
	if (kind == D3D8_TR_TRANSFORM)
		return in_range(r, FFXI_NAME2_SET_TRANSFORM,
				(FFXI_NAME2_SET_TRANSFORM + 0x50u)) &&
		       in_range(rd32(esp + 0x1c), FFXI_WRAP_KZ_DRAW,
				(FFXI_WRAP_KZ_DRAW + 0xb8du));
	if (kind == D3D8_TR_LIGHT)
		return in_range(r, FFXI_KZDRAW_LIGHT_F,
				(FFXI_KZDRAW_LIGHT_F + 0xf1u)) &&
		       in_range(rd32(esp + 0x80), FFXI_KZDRAW_PART,
				(FFXI_KZDRAW_PART + 0x343u));
	return direct;
}

/*
 *  the words the native body writes (its own outputs, which some of the
 *  stateful callees write too: the oracle below)
 */
struct Rg {
	/*
	 *  static address, words (0: relative to the device or the
	 *  object: see ws_collect)
	 */
	uint32_t at, n;
};
enum { WS_MAX = 20, WS_WORDS = 256 };
struct Ws {
	uint32_t at[WS_MAX], n[WS_MAX], cnt;

	const char *
		rel[WS_MAX]; /* NULL: a static address; else what at is relative to ("device", "this") */
	uint32_t base[WS_MAX];
};
static void ws_collect(struct Ws *w, uint32_t gfx, uint32_t self)
{
	static const struct Rg fixed[] = {
		{ K_REFLECT_XF, 16 }, { K_ENV_XF, 16 },	    { K_SHINE_XF, 16 },
		{ K_PROJECT_XF, 16 }, { K_PROJECT_OFF, 2 }, { K_MATERIAL, 17 },
		{ K_WORLD_COPY, 16 }, { K_VIEW_COPY, 16 },  { K_PROJ_COPY, 16 },
		{ K_WORLD2, 16 },     { K_SCRATCH_A, 1 },   { K_SCRATCH_B, 1 },
		{ K_PRIMS, 1 },	      { K_TINT, 1 },	    { K_DRAWS, 1 }
	};
	w->cnt = 0;
	for (unsigned int i = 0; i < ARRAY_SIZE(fixed); ++i)
		w->rel[w->cnt] = NULL, w->base[w->cnt] = 0,
		w->at[w->cnt] = A_(fixed[i].at), w->n[w->cnt++] = fixed[i].n;
	w->rel[w->cnt] = "device", w->base[w->cnt] = gfx,
	w->at[w->cnt] = gfx + 0x93c, w->n[w->cnt++] = 16;
	w->rel[w->cnt] = "device", w->base[w->cnt] = gfx,
	w->at[w->cnt] = gfx + 0x9fc, w->n[w->cnt++] = 1;
	w->rel[w->cnt] = "this", w->base[w->cnt] = self,
	w->at[w->cnt] = self + 0x30, w->n[w->cnt++] = 1;
	w->rel[w->cnt] = "this", w->base[w->cnt] = self,
	w->at[w->cnt] = self + 0xb4, w->n[w->cnt++] = 1;
}
static uint32_t ws_words(const struct Ws *w)
{
	uint32_t t = 0;

	for (uint32_t i = 0; i < w->cnt; ++i)
		t += w->n[i];
	return t;
}
static void ws_get(const struct Ws *w, uint32_t *out)
{
	for (uint32_t i = 0; i < w->cnt; ++i)
		for (uint32_t j = 0; j < w->n[i]; ++j)
			*out++ = rd32(w->at[i] + 4u * j);
}
static void ws_put(const struct Ws *w, const uint32_t *in)
{
	for (uint32_t i = 0; i < w->cnt; ++i)
		for (uint32_t j = 0; j < w->n[i]; ++j)
			wr32(w->at[i] + 4u * j, *in++);
}
/*
 *  word wi of the set: its guest address, and its name (the game's static
 *  address, or device+/this+ an offset)
 */
static uint32_t ws_addr(const struct Ws *w, uint32_t wi, char *name,
			size_t nname)
{
	for (uint32_t i = 0; i < w->cnt; wi -= w->n[i], ++i)
		if (wi < w->n[i]) {
			uint32_t a = w->at[i] + 4u * wi;

			if (name && w->rel[i])
				snprintf(name, nname, "%s+0x%x", w->rel[i],
					 (unsigned int)(a - w->base[i]));
			else if (name)
				snprintf(name, nname, "0x%08x",
					 (unsigned int)(a - RD));
			return a;
		}
	if (name)
		snprintf(name, nname, "?");
	return 0;
}

/* ---- the oracle ---- */

/*
 * What the callees a plan skips did, watched in the game's run. A wrap in front
 * of the pose and each mesh draw records this, the arguments, the return
 * address and each word the call changed in the write set. A callee's
 * SetTransform(WORLD) through the transform wrapper outside them (the projected
 * ground shadow's) is kept by the device trace with the count of device calls
 * before it. The plan takes the watched calls in order at its skipped ones
 * (or_take) and applies their changes, and a callee's world where it skips a
 * call after as many device calls (or_skip).
 */
enum { CW_POSE = 1, CW_MESH, CW_SHADOW };
enum { CW_MAX = 1024, CWD_MAX = 4096, CX_MAX = 32 };
struct Cw {
	uint32_t kind, ret, ecx, nargs, args[6], d0, dn;
};
struct Cwd {
	uint32_t w, delta;
};
struct Cx {
	uint32_t at, used, w[16];
};
struct Orc {
	struct Cw cw[CW_MAX];
	struct Cwd d[CWD_MAX];
	struct Cx cx[CX_MAX];
	uint32_t ncw, nd, ncx, over, depth, on;
	const struct Ws *ws;
	uint32_t before[WS_WORDS];
	/*
	 *  the dry check's three copies of the set: at entry, the
	 *  game's, the plan's
	 */
	uint32_t save[3 * WS_WORDS];
};
static struct Orc *g_orc;
static const char *const k_cwname[] = { "", "pose", "mesh draw",
					"ground shadow" };

/*
 *  a watched call begins (g at its entry: esp at the return address) and ends
 */
static int cw_begin(struct Orc *o, uint32_t kind, Guest *g, uint32_t nargs)
{
	if (!o || !o->on || o->depth)
		return 0;
	if (o->ncw >= CW_MAX) {
		o->over = 1;
		return 0;
	}
	struct Cw *c = &o->cw[o->ncw];

	c->kind = kind, c->ret = rd32(g->esp) - RD, c->ecx = g->ecx,
	c->nargs = nargs;
	for (uint32_t i = 0; i < nargs; ++i)
		c->args[i] = rd32(g->esp + 4u + 4u * i);
	ws_get(o->ws, o->before);
	o->depth = 1;
	return 1;
}
static void cw_end(struct Orc *o)
{
	o->depth = 0;
	struct Cw *c = &o->cw[o->ncw++];

	c->d0 = o->nd;
	uint32_t wi = 0;

	for (uint32_t i = 0; i < o->ws->cnt; ++i)
		for (uint32_t j = 0; j < o->ws->n[i]; ++j, ++wi) {
			uint32_t v = rd32(o->ws->at[i] + 4u * j);

			if (v == o->before[wi])
				continue;
			if (o->nd >= CWD_MAX) {
				o->over = 1;
				break;
			}
			o->d[o->nd].w = wi,
			o->d[o->nd++].delta = v - o->before[wi];
		}
	c->dn = o->nd - c->d0;
}

static void or_fail(struct KD *k, const char *why)
{
	if (!k->or_bad)
		snprintf(k->or_why, sizeof(k->or_why), "%s", why);
	k->or_bad = 1;
}
/*
 *  the plan's skipped call of a watched kind: the game's next watched call,
 *  compared and its changes applied
 */
static void or_take(struct KD *k, uint32_t kind, uint32_t ret, uint32_t ecx,
		    unsigned int n, const uint32_t *args)
{
	struct Orc *o = k->orc;
	char why[200];

	if (!o)
		return;
	if (k->or_i >= o->ncw || o->cw[k->or_i].kind != kind) {
		snprintf(
			why, sizeof(why),
			"the native plan's %s (watched call %u, this %08x) is not the game's %s",
			k_cwname[kind], k->or_i, ecx,
			k->or_i < o->ncw ? k_cwname[o->cw[k->or_i].kind] :
					   "end of its watched calls");
		or_fail(k, why);
		return;
	}
	const struct Cw *c = &o->cw[k->or_i++];
	uint32_t same = c->ret == ret && c->ecx == ecx && c->nargs == n, i = 0;

	for (; same && i < n; ++i)
		same = c->args[i] == args[i];
	if (!same) {
		if (i)
			--i;
		snprintf(
			why, sizeof(why),
			"%s (watched call %u): the game's this %08x, return %08x, argument %u %08x; native %08x, %08x, %08x",
			k_cwname[kind], k->or_i - 1, c->ecx, c->ret, i,
			i < c->nargs ? c->args[i] : 0, ecx, ret,
			i < n ? args[i] : 0);
		or_fail(k, why);
	}
	for (uint32_t d = c->d0; d < c->d0 + c->dn; ++d) {
		uint32_t a = ws_addr(o->ws, o->d[d].w, NULL, 0);

		wr32(a, rd32(a) + o->d[d].delta);
	}
}
static void or_skip(struct KD *k, int f, uint32_t ret, uint32_t ecx,
		    unsigned int n, const uint32_t *args)
{
	struct Orc *o = k->orc;

	if (!o)
		return;
	const uint32_t gfx = rd32(A_(K_DEV));

	for (uint32_t i = 0; i < o->ncx; ++i)
		if (!o->cx[i].used && o->cx[i].at == k->plan->own) {
			for (unsigned int j = 0; j < 16; ++j)
				wr32(gfx + 0x93c + 4u * j, o->cx[i].w[j]);
			o->cx[i].used = 1;
		}
	if (f == F_POSE)
		or_take(k, CW_POSE, ret, ecx, n, args);
	/*
	 * the ground shadow's host walk (shadowrx, shadowz1:
	 * host/gxshadow.inc's gs_world / gs_end), watched in the game's run: it
	 * writes the world into the cache at device+0x93c with a memmove and
	 * sets the device by d3d8_host_transform, which no trace sees. Its
	 * changes to the set applied here, where the plan skips f_10033da0
	 */
	if (f == F_SHADOW)
		while (k->or_i < o->ncw && o->cw[k->or_i].kind == CW_SHADOW) {
			const struct Cw *c = &o->cw[k->or_i++];

			for (uint32_t d = c->d0; d < c->d0 + c->dn; ++d) {
				uint32_t a = ws_addr(o->ws, o->d[d].w, NULL, 0);

				wr32(a, rd32(a) + o->d[d].delta);
			}
		}
}
static void or_mesh(struct KD *k, uint32_t mesh, const uint32_t *args)
{
	or_take(k, CW_MESH, (FFXI_KZDRAW_PART + 0x314u), mesh, 6, args);
}

static void dry_trace(int kind, uint32_t a, uint32_t b, uint32_t c,
		      uint32_t esp)
{
	if (!ours(kind, esp)) {
		/*
		 * a callee's SetTransform(WORLD) through f_1000bd50, which
		 * copied it into the cache at device+0x93c, outside the watched
		 * calls: the projected ground shadow's (f_10033da0 ->
		 * f_10186260)
		 */
		struct Orc *o = g_orc;

		if (kind == D3D8_TR_TRANSFORM && a == 0x100 && o && o->on &&
		    !o->depth &&
		    in_range(rd32(esp), FFXI_NAME2_SET_TRANSFORM,
			     (FFXI_NAME2_SET_TRANSFORM + 0x50u))) {
			if (o->ncx >= CX_MAX)
				o->over = 1;
			else {
				struct Cx *x = &o->cx[o->ncx++];

				x->at = g_tr_game.own;
				x->used = 0;
				for (unsigned int i = 0; i < 16; ++i)
					x->w[i] = rd32(b + 4u * i);
			}
		}
		return;
	}
	uint32_t w[26];

	switch (kind) {
	case D3D8_TR_RS:
		tr_add(&g_tr_game, EV_RS, a, b, 0, NULL, 0);
		break;
	case D3D8_TR_TSS:
		tr_add(&g_tr_game, EV_TSS, a, b, c, NULL, 0);
		break;
	case D3D8_TR_LIGHT_ENABLE:
		tr_add(&g_tr_game, EV_LENABLE, a, b, 0, NULL, 0);
		break;
	case D3D8_TR_MATERIAL:
		for (unsigned int i = 0; i < 17; ++i)
			w[i] = rd32(a + 4u * i);
		tr_add(&g_tr_game, EV_MAT, 0, 0, 0, w, 17);
		break;
	case D3D8_TR_LIGHT:
		for (unsigned int i = 0; i < 26; ++i)
			w[i] = rd32(b + 4u * i);
		tr_add(&g_tr_game, EV_LIGHT, a, 0, 0, w, 26);
		break;
	case D3D8_TR_TRANSFORM:
		for (unsigned int i = 0; i < 16; ++i)
			w[i] = rd32(b + 4u * i);
		tr_add(&g_tr_game, EV_XF, a, 0, 0, w, 16);
		break;
	}
}

/*
 *  the pose's answers by the game's run (the oracle of the plan): a wrap in
 *  front of whatever wraps it; watched too
 */
static GuestFn g_pose_prev;
static struct KD *g_pose_kd;
static void dry_pose(Guest *g)
{
	uint32_t r = rd32(g->esp) - RD;
	int site = r == (FFXI_WRAP_KZ_DRAW + 0xccu) ? 0 :
		   r == (FFXI_WRAP_KZ_DRAW + 0xfbu) ? 1 :
						      -1;
	int watch = site >= 0 && cw_begin(g_orc, CW_POSE, g, 4);
	(g_pose_prev ? g_pose_prev : rt_orig_pose)(g);
	if (watch)
		cw_end(g_orc);
	if (site >= 0 && g_pose_kd)
		g_pose_kd->pose_seen[site] = 1,
		g_pose_kd->pose_eax[site] = g->eax,
		g_pose_kd->pose_ecx[site] = g->ecx,
		g_pose_kd->pose_edx[site] = g->edx;
}
/*
 *  the mesh draws f_1002a3b0 makes (vt+0x1c -> f_1002a000, scene.c's and
 *  gxchars' wrap on the console), watched
 */
static GuestFn g_mesh_prev;
static void dry_mesh(Guest *g)
{
	int watch = rd32(g->esp) - RD == (FFXI_KZDRAW_PART + 0x314u) &&
		    cw_begin(g_orc, CW_MESH, g, 6);
	(g_mesh_prev ? g_mesh_prev : rt_orig_mesh_draw)(g);
	if (watch) {
		cw_end(g_orc);
		g_st.meshes++;
	}
}

/*
 * the ground shadow's host wrap (f_101865b0, shadow_ground: host/gxshadow.inc)
 * when one is set: watched, as the mesh draws (its device calls are
 * d3d8_host_*, not the COM setters the trace sees)
 */
#if defined(FFXI_WRAP_SHADOW_GROUND)
static GuestFn g_shadow_prev;
static void dry_shadow(Guest *g)
{
	int watch = cw_begin(g_orc, CW_SHADOW, g, 0);

	g_shadow_prev(g);
	if (watch) {
		cw_end(g_orc);
		g_st.shadows++;
	}
}
#endif

static const char *const k_evname[] = {
	"",	    "RS",	   "TSS",	   "SetMaterial",
	"SetLight", "LightEnable", "SetTransform", "draw"
};

/*
 *  a trace without its marks (the plan's mesh-draw markers; the game's trace
 *  has none)
 */
static uint32_t tr_strip(const struct Tr *t, uint32_t *idx)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < t->n; ++i)
		if (t->ev[i].kind != EV_MARK)
			idx[n++] = i;
	return n;
}
static int tr_diff(const struct Tr *a, const struct Tr *b, char *why,
		   size_t nwhy)
{
	static uint32_t ia[TR_EV], ib[TR_EV];
	uint32_t na = tr_strip(a, ia), nb = tr_strip(b, ib);
	uint32_t n = na < nb ? na : nb;

	for (uint32_t i = 0; i < n; ++i) {
		const struct Ev *x = &a->ev[ia[i]], *y = &b->ev[ib[i]];

		if (x->kind != y->kind || x->a != y->a || x->b != y->b ||
		    x->c != y->c) {
			snprintf(
				why, nwhy,
				"call %u: game %s(%x, %x, %x), native %s(%x, %x, %x)",
				i, k_evname[x->kind], x->a, x->b, x->c,
				k_evname[y->kind], y->a, y->b, y->c);
			return 1;
		}
		unsigned int nw = x->kind == EV_LIGHT ? 26 :
				  x->kind == EV_XF    ? 16 :
				  x->kind == EV_MAT   ? 17 :
							0;
		for (unsigned int j = 0; j < nw; ++j)
			if (a->pool[x->off + j] != b->pool[y->off + j]) {
				snprintf(
					why, nwhy,
					"call %u %s word %u: game %08x, native %08x",
					i, k_evname[x->kind], j,
					a->pool[x->off + j],
					b->pool[y->off + j]);
				return 1;
			}
	}
	if (na != nb) {
		snprintf(
			why, nwhy,
			"%u device calls by the game, %u by the native plan (the first extra: %s)",
			na, nb,
			k_evname[(na > nb ? a->ev[ia[n]] : b->ev[ib[n]]).kind]);
		return 1;
	}
	return 0;
}

/*
 * the state of the lights, the ambient and LIGHTING at each mesh draw (EV_MARK)
 * and at the end, for the plan with lights once against the plan without it
 */
struct Lm {
	uint32_t amb, lit, w[4][26], en[4], set[4];
};
static int model_cmp(const struct Tr *a, const struct Tr *b, char *why,
		     size_t nwhy)
{
	struct Lm m[2];
	const struct Tr *t[2] = { a, b };
	uint32_t pos[2] = { 0, 0 };

	memset(m, 0, sizeof(m));
	for (int round = 0;; ++round) {
		/*
		 *  advance each plan to its next mark (or its end), applying
		 *  its light calls
		 */
		int ended[2] = { 0, 0 };

		for (int s = 0; s < 2; ++s) {
			while (pos[s] < t[s]->n) {
				const struct Ev *e = &t[s]->ev[pos[s]++];

				if (e->kind == EV_MARK)
					goto marked;
				if (e->kind == EV_RS && e->a == 0x8b)
					m[s].amb = e->b;
				else if (e->kind == EV_RS && e->a == 0x89)
					m[s].lit = e->b;
				else if (e->kind == EV_LIGHT && e->a < 4)
					memcpy(m[s].w[e->a],
					       t[s]->pool + e->off, 104),
						m[s].set[e->a] = 1;
				else if (e->kind == EV_LENABLE && e->a < 4)
					m[s].en[e->a] = e->b != 0;
			}
			ended[s] = 1;
marked:;
		}
		if (ended[0] != ended[1]) {
			snprintf(why, nwhy,
				 "lights once: %s has more mesh draws after %d",
				 ended[0] ? "the plan with lights once" :
					    "the plan without",
				 round);
			return 1;
		}
		if (memcmp(&m[0], &m[1], sizeof(struct Lm))) {
			snprintf(
				why, nwhy,
				"lights once: the lights' state differs at %s %d",
				ended[0] ? "the end, draw" : "mesh draw",
				round);
			return 1;
		}
		if (ended[0])
			return 0;
	}
}

static void dry(Guest *g)
{
	if (!g_orc)
		g_orc = (struct Orc *)calloc(1, sizeof(struct Orc));
	if (!g_orc || !tr_alloc(&g_tr_game) || !tr_alloc(&g_tr_nat) ||
	    (g_c9 && !tr_alloc(&g_tr_c9))) {
		g_st.dry_skip++;
		rt_orig_kz_draw(g);
		return;
	}
	Guest g0 = *g;
	const uint32_t gfx = rd32(A_(K_DEV)), self = g->ecx;
	struct Ws ws;

	ws_collect(&ws, gfx, self);
	const uint32_t nw = ws_words(
		&ws); /* (171: within WS_WORDS by ws_collect's construction) */
	struct Orc *o = g_orc;
	uint32_t *pre = o->save, *gm = o->save + WS_WORDS,
		 *nat = o->save + 2 * WS_WORDS;
	ws_get(&ws, pre);
	g_tr_game.n = g_tr_game.np = g_tr_game.own = 0;
	g_tr_game.over = 0;
	g_tr_nat.n = g_tr_nat.np = g_tr_nat.own = 0;
	g_tr_nat.over = 0;
	o->ncw = o->nd = o->ncx = o->over = o->depth = 0, o->ws = &ws,
	o->on = 1;
	struct KD oracle;

	memset(&oracle, 0, sizeof(oracle));
	/* the game's run, traced; the pose and the mesh draws watched */
	g_pose_prev = rt_wrap_pose;
	g_pose_kd = &oracle;
	rt_wrap_pose = dry_pose;
	g_mesh_prev = rt_wrap_mesh_draw;
	rt_wrap_mesh_draw = dry_mesh;
#if defined(FFXI_WRAP_SHADOW_GROUND)
	g_shadow_prev = rt_wrap_shadow_ground;
	if (g_shadow_prev)
		rt_wrap_shadow_ground = dry_shadow;
#endif
	d3d8_set_call_trace(dry_trace);
	rt_orig_kz_draw(g);
	d3d8_set_call_trace(NULL);
#if defined(FFXI_WRAP_SHADOW_GROUND)
	if (g_shadow_prev)
		rt_wrap_shadow_ground = g_shadow_prev;
#endif
	rt_wrap_mesh_draw = g_mesh_prev;
	rt_wrap_pose = g_pose_prev;
	g_pose_kd = NULL;
	o->on = 0;
	Guest gg = *g;

	ws_get(&ws, gm);
	/*
	 *  the plan from the same entry state, the watched calls' changes
	 *  applied at its skipped ones
	 */
	ws_put(&ws, pre);
	*g = g0;
	struct KD k;

	memset(&k, 0, sizeof(k));
	k.g = g;
	k.plan = &g_tr_nat;
	k.c9 = 0;
	k.orc = o;
	memcpy(k.pose_seen, oracle.pose_seen, sizeof(k.pose_seen));
	memcpy(k.pose_eax, oracle.pose_eax, sizeof(k.pose_eax));
	memcpy(k.pose_ecx, oracle.pose_ecx, sizeof(k.pose_ecx));
	memcpy(k.pose_edx, oracle.pose_edx, sizeof(k.pose_edx));
	body(&k);
	ws_get(&ws, nat);
	char why[240] = "";
	int diff = 0;

	if (g_tr_game.over || g_tr_nat.over || o->over)
		g_st.dry_over++;
	else if (tr_diff(&g_tr_game, &g_tr_nat, why, sizeof(why)))
		diff = 1;
	else if (k.or_bad) {
		snprintf(why, sizeof(why), "%s", k.or_why);
		diff = 1;
	} else if (k.or_i != o->ncw) {
		snprintf(
			why, sizeof(why),
			"the game's run made %u watched calls (the pose, the mesh draws), the native plan %u",
			o->ncw, k.or_i);
		diff = 1;
	}
	for (uint32_t i = 0; !diff && !o->over && i < o->ncx; ++i) {
		if (o->cx[i].used)
			continue;
		snprintf(
			why, sizeof(why),
			"a callee's SetTransform(WORLD) after the game's device call %u, where the native plan skips no call",
			o->cx[i].at);
		diff = 1;
	}
	if (!diff && !g_tr_game.over && !o->over) {
		for (uint32_t i = 0; i < nw && !diff; ++i)
			if (gm[i] != nat[i]) {
				char name[40];

				ws_addr(&ws, i, name, sizeof(name));
				snprintf(
					why, sizeof(why),
					"guest word %u of the write set (%s): game %08x, native %08x",
					i, name, gm[i], nat[i]);
				diff = 1;
			}
		if (!diff &&
		    (gg.esp != g->esp || gg.ebx != g->ebx || gg.ebp != g->ebp ||
		     gg.esi != g->esi || gg.edi != g->edi))
			snprintf(
				why, sizeof(why),
				"registers: game esp %08x ebx %08x ebp %08x esi %08x edi %08x, native %08x %08x %08x %08x %08x",
				gg.esp, gg.ebx, gg.ebp, gg.esi, gg.edi, g->esp,
				g->ebx, g->ebp, g->esi, g->edi),
				diff = 1;
		if (!diff &&
		    (gg.eax != g->eax || gg.ecx != g->ecx || gg.edx != g->edx))
			snprintf(
				why, sizeof(why),
				"registers: game eax %08x ecx %08x edx %08x, native %08x %08x %08x",
				gg.eax, gg.ecx, gg.edx, g->eax, g->ecx, g->edx),
				diff = 1;
	}
	g_st.dry_n++;
	if (diff) {
		g_st.dry_diff++;
		if (!g_first[0])
			snprintf(g_first, sizeof(g_first), "%s", why);
	}
	if (g_c9 && !g_tr_game.over) {
		g_tr_c9.n = g_tr_c9.np = g_tr_c9.own = 0;
		g_tr_c9.over = 0;
		ws_put(&ws, pre);
		Guest g1 = g0;
		struct KD k9 = k;

		k9.g = &g1, k9.plan = &g_tr_c9, k9.c9 = 1, k9.orc = NULL,
		k9.or_i = 0, k9.or_bad = 0;
		body(&k9);
		g_st.dry_c9_n++;
		if (g_tr_c9.over ||
		    model_cmp(&g_tr_nat, &g_tr_c9, why, sizeof(why))) {
			g_st.dry_c9_diff++;
			if (!g_first[0])
				snprintf(
					g_first, sizeof(g_first), "%s",
					g_tr_c9.over ?
						"lights once: the plan overflowed" :
						why);
		}
	}
	/* the game keeps its own result */
	ws_put(&ws, gm);
	*g = gg;
	o->ws = NULL;
}

static void w_dry(Guest *g)
{
	if (!g_checked) {
		g_checked = 1;
		g_bad = !check();
	}
	if (g_bad) {
		rt_orig_kz_draw(g);
		return;
	}
	dry(g);
}

static int native(void)
{
	return !g_off && g_on;
}

static void apply(void)
{
	rt_wrap_kz_draw = g_dry ? w_dry : native() ? w_native : NULL;
}

void kzdraw_setup(void)
{
	const char *on = getenv("FFXI_KZDRAW");
	const char *dr = getenv("FFXI_KZDRAW_DRY");
	const char *li = getenv("FFXI_KZDRAW_LIGHTS");
#if !defined(FFXI_WII) && !defined(XI_WII_HOST_TEST)
	if (!on || !*on)
		on = "1";
#endif
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_KZDRAW_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	g_on = on && on[0] == '1', g_dry = dr && dr[0] == '1',
	g_c9 = li && li[0] == '1', g_off = 0;
	if (!g_on && !g_dry) {
		if (g_c9)
			fprintf(stderr,
				"[kzdraw] FFXI_KZDRAW_LIGHTS=1 does nothing without FFXI_KZDRAW=1\n");
		return;
	}
	apply();
	g_since = rt_monotonic_ns();
	fprintf(stderr,
		"[kzdraw] KzObject::Draw f_%08x %s%s (FFXI_KZDRAW, FFXI_KZDRAW_DRY, FFXI_KZDRAW_LIGHTS; the kzdraw lever)\n",
		FFXI_WRAP_KZ_DRAW,
		g_dry ? "the game's and native's plan, compared (dry check)" :
			"native",
		g_c9 ? "; lights once per actor" : "");
}

int kzdraw_set(int on)
{
	if (!g_since)
		g_since = rt_monotonic_ns();
	g_on = on != 0;
	g_off = !on;
	apply();
	return 0;
}

int kzdraw_get(void)
{
	return native();
}

int kzdraw_lights_set(int on)
{
	g_c9 = on != 0;
	return 0;
}

int kzdraw_lights_get(void)
{
	return g_c9;
}

void kzdraw_dry_counts(uint32_t *compared, uint32_t *different, char *first,
		       unsigned int first_n)
{
	*compared = g_st.dry_n, *different = g_st.dry_diff;
	if (first && first_n)
		snprintf(first, first_n, "%s", g_first);
}

void kzdraw_frame(void)
{
	if (!g_dry && !g_log)
		return;
	if (!rt_wrap_kz_draw && !g_st.calls)
		return;
	g_frames++;
	uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	double s = (double)(now - g_since) / 1e9;
	uint32_t calls = g_st.calls - g_st0.calls;
	char line[768];
	/*
	 *  (meshes: the native code's mesh draws; with the dry check the
	 *  game's, watched)
	 */
	int o = snprintf(
		line, sizeof(line),
		"[kzdraw] %s%s: %u draws in %.1f s (%u frames, %.1f a frame): early %u, parts %u, meshes %u; "
		"device calls made directly: states %u, stages %u, material %u, lights %u, light enables %u, transforms %u; guest calls %u, virtual %u",
		g_dry	 ? "dry" :
		native() ? "on" :
			   "off",
		g_c9 ? ", lights once" : "", calls, s, g_frames,
		g_frames ? (double)calls / g_frames : 0.0,
		g_st.early - g_st0.early, g_st.parts - g_st0.parts,
		g_st.meshes - g_st0.meshes, g_st.rs - g_st0.rs,
		g_st.tss - g_st0.tss, g_st.mat - g_st0.mat,
		g_st.lights - g_st0.lights, g_st.le - g_st0.le,
		g_st.xf - g_st0.xf, g_st.guest - g_st0.guest,
		g_st.vcalls - g_st0.vcalls);
	if (g_dry)
		o += snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; dry: compared %u, different %u (lights once plans %u, different %u, too long %u, not compared %u; host ground shadows watched %u)%s%s",
			g_st.dry_n - g_st0.dry_n,
			g_st.dry_diff - g_st0.dry_diff,
			g_st.dry_c9_n - g_st0.dry_c9_n,
			g_st.dry_c9_diff - g_st0.dry_c9_diff,
			g_st.dry_over - g_st0.dry_over,
			g_st.dry_skip - g_st0.dry_skip,
			g_st.shadows - g_st0.shadows,
			g_first[0] ? "; first: " : "", g_first);
	fprintf(stderr, "%s\n", line);
	g_st0 = g_st;
	g_frames = 0;
	g_since = now;
}
#else
void kzdraw_setup(void)
{
	if (getenv("FFXI_KZDRAW") || getenv("FFXI_KZDRAW_DRY"))
		fprintf(stderr, "[kzdraw] off: build %s lacks its addresses\n",
			FFXI_BUILD);
}
int kzdraw_set(int on)
{
	(void)on;
	return -1;
}
int kzdraw_get(void)
{
	return 0;
}
int kzdraw_lights_set(int on)
{
	(void)on;
	return -1;
}
int kzdraw_lights_get(void)
{
	return 0;
}
void kzdraw_frame(void)
{
}
void kzdraw_dry_counts(uint32_t *compared, uint32_t *different, char *first,
		       unsigned int first_n)
{
	*compared = *different = 0;
	if (first && first_n)
		first[0] = 0;
}
#endif
