/*
 * The ground shadow's glue (host/gxshadow.inc) itself, part of
 * tools/build_wii.py gxshadow-test (tests/wii/wii_gxshadow_test.c has the
 * worlds, the device's vtable of fake targets and the translated f_101865b0).
 *
 * gxshadow.inc is included here as host64.c includes it, the runtime and d3d8.c
 * it calls stood in for by a device that keeps its state (render states,
 * texture stages, textures, FVF, transforms, stream 0) and records each draw
 * with that state; the translation's COM calls reach the same device. On random
 * worlds, each run once by the game's own f_101865b0 and once by the wrap from
 * the same memory and device:
 *  - a draw a mesh (FFXI_GX_SHADOWRX=1): every draw (primitive, count, stride,
 *    vertices, the device's whole state), the device's state at the end, guest
 *    memory (but the stack and the glue's heap) the game's;
 *  - the merge (the lever shadowrxmerge, set at run time after a boot without
 *    FFXI_GX_SHADOWRX_MERGE): fewer draws, the same triangles, each draw under
 *    the identity world and CCW culling and otherwise the game's state, the
 *    state at the end, the device wrapper's world copy and guest memory the
 *    game's;
 *  - the constants: a wrong one, the first call is the game's and the wrap
 *    taken out;
 *  - the dry check (FFXI_GX_SHADOWRX_DRY=1): different 0 on the worlds; a
 *    game's draw changed under it, different; a record out of memory,
 *    unrecorded and not different.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "gfx.h"
#include "guest.h"
#include "gwin.h"
#include "runtime.h"
#include "wii_gxshadow_test.h"

/* what host64.c has around gxshadow.inc */
void rt_log(const char *fmt, ...);
GuestFn rt_wrap_shadow_ground;
const GuestFn rt_orig_shadow_ground = f_101865b0_body;

enum {
	/* (gheap_alloc's: the batch, the dry check's buffer) */
	GHEAP = 0x00E00000u,
	GHEAP_END = 0x00F00000u,
	STACK_TOP = 0x00FF0000u,
	THISCALL_SP = 0x00FE0000u,
};
static uint32_t g_gheap = GHEAP;
uint32_t gheap_alloc(uint32_t size, int zero)
{
	uint32_t a = (g_gheap + 31) & ~31u;

	if (a + size > GHEAP_END)
		return 0;
	g_gheap = a + size;
	if (zero)
		memset(GUEST_PTR(a), 0, size);
	return a;
}
static uint64_t g_ns;
uint64_t rt_monotonic_ns(void)
{
	return g_ns += 1000;
}

/* guest_thiscall: the functions the glue calls by address */
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned int nargs,
			const uint32_t *args);
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned int nargs,
			const uint32_t *args)
{
	Guest g;

	memset(&g, 0, sizeof(g));
	g.esp = THISCALL_SP - 4 * nargs - 4;
	for (unsigned int i = 0; i < nargs; ++i)
		wr32(g.esp + 4 + 4 * i, args[i]);
	wr32(g.esp, 0xdead0000u);
	g.ecx = self;
	g.fcw = 0x027f;
	const uint32_t va = fn - RD;

	if (va == FFXI_SHADOW_GROUND_NEAR)
		f_101789f0(&g);
	else if (va == FFXI_SHADOW_GROUND_DPUP)
		f_1000cd00(&g);
	else if (va == FFXI_CHARS_B_DOUBLE)
		f_1000ca00(&g);
	else {
		fprintf(stderr, "%s %08x\n", __func__, va);
		exit(2);
	}
	return g.eax;
}

/* the device */
struct Dev {
	/* (xf: the world, the view, the projection) */
	uint32_t rs[256], tss[4][32], tex[4], vs, xf[3][16], vb, stride;
};
static struct Dev g_dev;
struct Draw {
	uint32_t prim, count, stride, off;
	struct Dev st;
};
struct DrawLog {
	uint32_t n, used;
	/* (the device's calls from the host, from the translation) */
	uint32_t host_calls, guest_calls;
	struct Draw d[4096];
	uint8_t bytes[8u << 20];
};
static struct DrawLog *g_log;
static int xf_slot(uint32_t ts)
{
	return ts == 256 ? 0 : ts == 2 ? 1 : ts == 3 ? 2 : -1;
}
static void dev_draw(uint32_t prim, uint32_t count, uint32_t data,
		     uint32_t stride)
{
	struct DrawLog *l = g_log;
	const uint32_t nb = count * 3 * stride;

	if (l && l->n < 4096 && l->used + nb <= sizeof(l->bytes)) {
		struct Draw *d = &l->d[l->n++];

		d->prim = prim, d->count = count, d->stride = stride,
		d->off = l->used, d->st = g_dev;
		memcpy(l->bytes + l->used, GUEST_PTR(data), nb);
		l->used += nb;
	}
	g_dev.vb = 0,
	g_dev.stride = 0; /* (as DrawPrimitiveUP leaves stream 0) */
}
static void host_call(void)
{
	if (g_log)
		g_log->host_calls++;
}

#include "d3d8.h"

void d3d8_host_rs(uint32_t s, uint32_t v)
{
	host_call();
	if (s < 256)
		g_dev.rs[s] = v;
}
void d3d8_host_tss(uint32_t st, uint32_t t, uint32_t v)
{
	host_call();
	if (st < 4 && t < 32)
		g_dev.tss[st][t] = v;
}
void d3d8_host_texture(uint32_t st, uint32_t iface)
{
	host_call();
	if (st < 4)
		g_dev.tex[st] = iface;
}
void d3d8_host_vs(uint32_t h)
{
	host_call();
	g_dev.vs = h;
}
void d3d8_host_transform(uint32_t ts, const uint32_t w[16])
{
	host_call();
	if (xf_slot(ts) >= 0)
		memcpy(g_dev.xf[xf_slot(ts)], w, 64);
}
void d3d8_host_get_transform(uint32_t ts, uint32_t w[16])
{
	if (xf_slot(ts) >= 0)
		memcpy(w, g_dev.xf[xf_slot(ts)], 64);
}
void d3d8_host_stream(uint32_t stream, uint32_t vb, uint32_t stride)
{
	if (!stream) {
		g_dev.vb = vb;
		g_dev.stride = stride;
	}
}
void d3d8_host_draw_up(uint32_t prim, uint32_t count, uint32_t data,
		       uint32_t stride, uint32_t esp)
{
	(void)esp;
	host_call();
	dev_draw(prim, count, data, stride);
}
static void (*g_trace)(uint32_t, uint32_t, uint32_t, uint32_t);
void d3d8_set_up_trace(void (*fn)(uint32_t, uint32_t, uint32_t, uint32_t))
{
	g_trace = fn;
}
uint32_t d3d8_state_bytes(void)
{
	return sizeof(struct Dev);
}
/*
 * the footprint gate's answer (d3d8.c d3d8_shadow_cull_exact), set by the test
 */
static int g_foot_answer = 1;
int d3d8_shadow_cull_exact(const char **why)
{
	if (why)
		*why = g_foot_answer ? "test: exact" : "test: not exact";
	return g_foot_answer;
}
int d3d8_shadow_cull_cop(uint32_t i, uint32_t out[4], uint32_t *other, int take)
{
	return (void)i, (void)out, (void)take, other ? *other = 0 : 0, 0;
}
void d3d8_shadow_cull_cop_last(uint32_t out[3])
{
	out[0] = out[1] = out[2] = 0;
}
void d3d8_state_save(void *out)
{
	memcpy(out, &g_dev, sizeof(g_dev));
}
void d3d8_state_load(const void *in)
{
	memcpy(&g_dev, in, sizeof(g_dev));
}
void d3d8_state_hold(const void *in, int hold)
{
	(void)in;
	(void)hold;
}
int d3d8_state_diff(const void *a, const void *b, char *what, size_t n)
{
	const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;

	for (size_t i = 0; i < sizeof(struct Dev) / 4; ++i)
		if (x[i] != y[i])
			return snprintf(what, n, "word %u: %x/%x",
					(unsigned int)i, x[i], y[i]),
			       1;
	return 0;
}

/*
 * the chain (d3d8.c's native_shadow, the back end behind it): each record drawn
 * as the game's DrawPrimitiveUP would be, the device's world and culling the
 * record's, its vertices the guest's bytes made from the words; or refused
 * (g_z1_refuse)
 */
static int g_z1_refuse, g_z1_calls;
static uint32_t g_z1_scratch;
int d3d8_native_shadow(struct GfxNative *x)
{
	host_call();
	g_z1_calls++;
	if (!x->result || !x->shadow || !x->nsrec)
		return 0;
	memset(x->result, 0, 4 * sizeof(*x->result));
	if (g_z1_refuse)
		return 0;
	if (!g_z1_scratch)
		g_z1_scratch = gheap_alloc(24 * 3 * 1510, 1);
	for (uint32_t k = 0; k < x->nsrec; ++k) {
		const struct GfxShadowRec *c = &x->srec[k];
		const uint32_t *s = x->sverts + 6u * c->first;

		for (uint32_t i = 0; i < c->tris * 3u; ++i, s += 6) {
			const uint32_t a = g_z1_scratch + 24u * i,
				       col = s[3] >> 8 | s[3] << 24;
			wr32(a, s[0]), wr32(a + 4u, s[1]), wr32(a + 8u, s[2]),
				wr32(a + 12u, col), wr32(a + 16u, s[4]),
				wr32(a + 20u, s[5]);
		}
		struct Dev save = g_dev;

		memcpy(g_dev.xf[0], c->world, 64);
		g_dev.rs[22] = c->cull;
		dev_draw(4, c->tris, g_z1_scratch, 24);
		g_dev = save;
	}
	x->result[0] = 1;
	return 1;
}

/*
 * the translation's COM calls (tests/wii/wii_gxshadow_test.c's rt_call_indirect
 * calls this first)
 */
/*
 * (the dry check's negative control: a game's draw's byte changed as it is
 * traced)
 */
static int g_corrupt;
static uint32_t garg(Guest *g, int i)
{
	return rd32(g->esp + 4 + 4 * (uint32_t)i);
}
extern void (*gxt_dev_hook)(uint32_t method, Guest *g);
static void dev_hook(uint32_t m, Guest *g)
{
	if (g_log)
		g_log->guest_calls++;
	switch (m) {
	case 0xc8:
		if (garg(g, 1) < 256)
			g_dev.rs[garg(g, 1)] = garg(g, 2);
		break;
	case 0xfc:
		if (garg(g, 1) < 4 && garg(g, 2) < 32)
			g_dev.tss[garg(g, 1)][garg(g, 2)] = garg(g, 3);
		break;
	case 0xf4:
		if (garg(g, 1) < 4)
			g_dev.tex[garg(g, 1)] = garg(g, 2);
		break;
	case 0x130:
		g_dev.vs = garg(g, 1);
		break;
	case 0x94:
		if (xf_slot(garg(g, 1)) >= 0)
			/* (the words' values, as the host's calls give them) */
			for (uint32_t k = 0; k < 16; ++k)
				g_dev.xf[xf_slot(garg(g, 1))][k] =
					rd32(garg(g, 2) + 4 * k);
		break;
	case 0x120: {
		const uint32_t prim = garg(g, 1), count = garg(g, 2),
			       data = garg(g, 3), stride = garg(g, 4);
		if (g_trace) {
			if (g_corrupt)
				wr8(data, (uint8_t)(rd8(data) ^ 1));
			g_trace(prim, count, data, stride);
			if (g_corrupt)
				wr8(data, (uint8_t)(rd8(data) ^ 1)),
					g_corrupt = 0;
		}
		dev_draw(prim, count, data, stride);
		break;
	}
	/*
	 * (GetTransform: the test's rt_call_indirect answers with the
	 * projection the device starts with)
	 */
	default:
		break;
	}
}

/* host/gxshadow.inc */
static int g_realloc_fail; /* (the dry check's records out of memory) */
static void *gxt_realloc(void *p, size_t n)
{
	return g_realloc_fail ? NULL : realloc(p, n);
}
#define realloc gxt_realloc
#include "gxshadow.inc"
#undef realloc
#if !defined(HAVE_GXSHADOW)
#error "gxshadow-test's glue: this translation's build.h has no shadow_ground wrap"
#endif

/* the tests */
static int g_gfail, g_gpass;
#define GCHECK(c, ...)                                              \
	do {                                                        \
		if (c)                                              \
			g_gpass++;                                  \
		else if (g_gfail++ < 20)                            \
			printf("FAIL %s:%d: ", __FILE__, __LINE__), \
				printf(__VA_ARGS__), printf("\n");  \
	} while (0)

enum { MEM = 16u << 20 };
static uint8_t *g_snap, *g_after;
static struct Dev g_dev0, g_dev_game;
static struct DrawLog *g_game, *g_nat;

static void log_reset(struct DrawLog *l)
{
	l->n = l->used = l->host_calls = l->guest_calls = 0;
}
static void call_at(Guest *g, uint32_t mgr, uint32_t pos, uint32_t size)
{
	memset(g, 0, sizeof(*g));
	g->esp = STACK_TOP - 12;
	wr32(g->esp, (FFXI_KZDRAW_FN_10033BB0 + 0xdbu) + RD),
		wr32(g->esp + 4, pos), wr32(g->esp + 8, size);
	g->ecx = mgr;
	g->fcw = 0x027f;
}
/*
 * the game's own from the world's state, then the same state again (memory and
 * device) for the wrap
 */
static void run_game(uint32_t mgr, uint32_t pos, uint32_t size)
{
	memcpy(g_snap, GUEST_PTR(0), MEM);
	g_dev0 = g_dev;
	log_reset(g_game);
	g_log = g_game;
	Guest g;

	call_at(&g, mgr, pos, size);
	f_101865b0_body(&g);
	g_log = NULL;
	g_dev_game = g_dev;
	memcpy(g_after, GUEST_PTR(0), MEM);
	memcpy(GUEST_PTR(0), g_snap, MEM);
	g_dev = g_dev0;
}
static int run_wrap(uint32_t mgr, uint32_t pos, uint32_t size)
{
	log_reset(g_nat);
	g_log = g_nat;
	Guest g;

	call_at(&g, mgr, pos, size);
	if (rt_wrap_shadow_ground) /* (as the translated f_101865b0 does) */
		rt_wrap_shadow_ground(&g);
	else
		f_101865b0_body(&g);
	g_log = NULL;
	return g.esp == STACK_TOP && g.eax == 0;
}
/* guest memory the game's, but the glue's heap and the stack */
static int mem_same(void)
{
	return !memcmp(GUEST_PTR(0), g_after, GHEAP) &&
	       !memcmp(GUEST_PTR(STACK_TOP), g_after + STACK_TOP,
		       MEM - STACK_TOP);
}
static int dev_same(void)
{
	return !memcmp(&g_dev, &g_dev_game, sizeof(g_dev));
}
static uint32_t new_world(uint32_t *pos, uint32_t *size)
{
	const uint32_t mgr = gxt_world(pos, size);

	memset(&g_dev, 0, sizeof(g_dev));
	memcpy(g_dev.xf[2], gxt_proj, 64);
	g_dev.rs[22] = 1;
	g_dev.rs[137] = 1;
	g_dev.rs[14] = 1;
	return mgr;
}
/* the same but for the world and the culling */
static int dev_same_but(const struct Dev *a, const struct Dev *b)
{
	struct Dev x = *a, y = *b;

	memset(x.xf[0], 0, 64);
	memset(y.xf[0], 0, 64);
	x.rs[22] = y.rs[22] = 0;
	return !memcmp(&x, &y, sizeof(x));
}

void gxshadow_glue_tests(void)
{
	g_snap = (uint8_t *)malloc(MEM);
	g_after = (uint8_t *)malloc(MEM);
	g_game = (struct DrawLog *)malloc(sizeof(struct DrawLog)),
	g_nat = (struct DrawLog *)malloc(sizeof(struct DrawLog));
	if (!g_snap || !g_after || !g_game || !g_nat)
		exit(2);
	gxt_dev_hook = dev_hook;
	const uint32_t wrapper = rd32(FFXI_SCENE_DEV + RD);
	const int worlds = 40;
	uint32_t pos, size, mgr;

	/* a draw a mesh: a boot with FFXI_GX_SHADOWRX=1 alone */
	setenv("FFXI_GX_SHADOWRX", "1", 1), unsetenv("FFXI_GX_SHADOWRX_MERGE"),
		unsetenv("FFXI_GX_SHADOWRX_DRY");
	unsetenv("FFXI_GX_SHADOWRX_LOG");
	gxshadow_setup();
	GCHECK(rt_wrap_shadow_ground == gs_wrap && gxshadow_on() &&
		       !gxshadow_merge_on() && !g_gs_mbuf,
	       "FFXI_GX_SHADOWRX=1: the wrap in, a draw a mesh, no batch (merge %d)",
	       gxshadow_merge_on());
	uint32_t per_mesh_draws = 0;

	for (int i = 0; i < worlds; ++i) {
		mgr = new_world(&pos, &size);
		run_game(mgr, pos, size);
		const int ret = run_wrap(mgr, pos, size);
		int same = g_game->n == g_nat->n;

		for (uint32_t k = 0; same && k < g_game->n; ++k) {
			const struct Draw *a = &g_game->d[k], *b = &g_nat->d[k];

			same = a->prim == b->prim && a->count == b->count &&
			       a->stride == b->stride &&
			       !memcmp(&a->st, &b->st, sizeof(a->st)) &&
			       !memcmp(g_game->bytes + a->off,
				       g_nat->bytes + b->off,
				       (size_t)a->count * 3 * a->stride);
		}
		GCHECK(ret && same && g_nat->guest_calls == 0 && dev_same() &&
			       mem_same(),
		       "a draw a mesh, world %d: the return %d, draws %u (the game's %u) same %d, the translation called %u times, the end's state same %d, memory same %d",
		       i, ret, g_nat->n, g_game->n, same, g_nat->guest_calls,
		       dev_same(), mem_same());
		per_mesh_draws += g_nat->n;
	}

	/*
	 * shadowz1 (the lever, FFXI_GX_SHADOWZ1): an actor's meshes kept as
	 * records and drawn as one chain; every draw the game's (the primitive,
	 * count, stride, the device's whole state at it, the vertices' bytes),
	 * the end's state and guest memory the game's; refused by the device,
	 * each record drawn a mesh at a time, the same draws; a staging too
	 * small for a mesh (flushed full, and with no memory to grow it the
	 * mesh the CPU path) the same again
	 */
	{
		const uint32_t vb = FFXI_SHADOW_GROUND_VERTS + RD;

		GCHECK(gxshadow_z1_set(1) == 0 && gxshadow_z1_on() &&
			       g_gs_recs && g_gs_stage,
		       "the lever shadowz1: set 1, the chain's room had");
		uint32_t chains = 0, recs = 0, calls_with_draws = 0;

		for (int mode = 0; mode < 4; ++mode) {
			/*
			 * 0 the chain, 1 the device refuses it, 2 a staging of
			 * 40 vertices (flushed full, grown), 3 the same with no
			 * memory
			 */
			g_z1_refuse = mode == 1;
			const uint32_t cap0 = g_gs_stage_cap;

			if (mode >= 2)
				g_gs_stage_cap = 40;
			g_realloc_fail = mode == 3;
			gxt_seed(4242);
			memset(&g_gs, 0, sizeof(g_gs));
			for (int i = 0; i < worlds; ++i) {
				if (mode >= 2)
					/*
					 * (never above what is had: the growth
					 * only takes it up)
					 */
					g_gs_stage_cap = 40;
				mgr = new_world(&pos, &size);
				run_game(mgr, pos, size);
				g_z1_calls = 0;
				const int ret = run_wrap(mgr, pos, size);
				int same = g_game->n == g_nat->n;

				for (uint32_t k = 0; same && k < g_game->n;
				     ++k) {
					const struct Draw *a = &g_game->d[k],
							  *b = &g_nat->d[k];
					same = a->prim == b->prim &&
					       a->count == b->count &&
					       a->stride == b->stride &&
					       !memcmp(&a->st, &b->st,
						       sizeof(a->st)) &&
					       !memcmp(g_game->bytes + a->off,
						       g_nat->bytes + b->off,
						       (size_t)a->count * 3 *
							       a->stride);
				}
				if (mode)
					/*
					 * (the scratch buffer, written again
					 * from the words)
					 */
					memcpy(GUEST_PTR(vb), g_after + vb,
					       GS_BUF_BYTES);
				GCHECK(ret && same && g_nat->guest_calls == 0 &&
					       dev_same() && mem_same(),
				       "shadowz1 mode %d, world %d: the return %d, draws %u (the game's %u) same %d, the end's state same %d, memory same %d",
				       mode, i, ret, g_nat->n, g_game->n, same,
				       dev_same(), mem_same());
				calls_with_draws += g_nat->n > 0;
				GCHECK(mode != 0 || g_nat->n == 0 ||
					       g_z1_calls == 1,
				       "shadowz1: the chain given to the device %d times in a call",
				       g_z1_calls);
			}
			if (mode == 0) {
				chains = g_gs.z1_chains;
				recs = g_gs.z1_recs;
			}
			GCHECK(mode != 0 || (g_gs.z1_refused == 0 &&
					     g_gs.z1_flush_full == 0 &&
					     g_gs.z1_nomem == 0),
			       "shadowz1 chain: refused %u, flushed full %u, no room %u",
			       g_gs.z1_refused, g_gs.z1_flush_full,
			       g_gs.z1_nomem);
			GCHECK(mode != 1 || (g_gs.z1_refused > 0 &&
					     g_gs.z1_chains == 0),
			       "shadowz1 refused: %u refused, %u chains",
			       g_gs.z1_refused, g_gs.z1_chains);
			GCHECK(mode != 2 || (g_gs.z1_flush_full > 0 &&
					     g_gs.z1_chains > 0 &&
					     g_gs.z1_nomem == 0),
			       "shadowz1 small staging: flushed full %u, chains %u, no room %u",
			       g_gs.z1_flush_full, g_gs.z1_chains,
			       g_gs.z1_nomem);
			GCHECK(mode != 3 || g_gs.z1_nomem > 0,
			       "shadowz1 no memory: %u meshes the old way",
			       g_gs.z1_nomem);
			g_realloc_fail = 0;
			if (mode >= 2) {
				/*
				 * (the staging as it was: the room had, the cap
				 * of it)
				 */
				g_gs_stage = (uint32_t *)realloc(
					g_gs_stage, (size_t)cap0 * 24);
				g_gs_stage_cap = cap0;
			}
			g_z1_refuse = 0;
		}
		GCHECK(chains > 0 && recs > chains && calls_with_draws > 0,
		       "shadowz1: %u chains, %u records", chains, recs);
		printf("gxshadow-test: shadowz1 glue: %u chains of %u meshes (%.1f each) in %d worlds\n",
		       chains, recs, chains ? (double)recs / chains : 0.0,
		       worlds);
		/*
		 * with shadowrx off the wrap stays for shadowz1 alone, and goes
		 * with it
		 */
		g_gs_mode = 0;
		gs_install(0);
		GCHECK(rt_wrap_shadow_ground == gs_wrap && !gxshadow_on() &&
			       gxshadow_z1_on(),
		       "shadowz1 alone: the wrap in");
		GCHECK(gxshadow_z1_set(0) == 0 &&
			       rt_wrap_shadow_ground == NULL &&
			       !gxshadow_z1_on(),
		       "shadowz1 0, shadowrx 0: the game's");
		g_gs_mode = 1;
		gxshadow_z1_set(0);
		gs_install(1);
		memset(&g_gs, 0, sizeof(g_gs));
	}

	/*
	 * the lever shadowbox (host/gxshadow.inc, gs_ground's box): level 1 the
	 * game's draws exactly, the device's end state, guest memory but the
	 * vertex buffer's; level 2 a subsequence of them; set back to 0 the
	 * game's again
	 */
	{
		const uint32_t vb = FFXI_SHADOW_GROUND_VERTS + RD;
		uint32_t rej1 = 0, rej2 = 0, rej3 = 0, rejn = 0, drawn0 = 0,
			 drawn1 = 0, drawn2 = 0, drawn3 = 0, drawn_n = 0;
		GCHECK(gxshadow_box_set(1) == 0 && gxshadow_box_get() == 1 &&
			       gxshadow_box_set(7) == 0 &&
			       gxshadow_box_get() == 3 &&
			       gxshadow_box_set(0) == 0 &&
			       gxshadow_box_get() == 0,
		       "the lever shadowbox: set 1, 7 (clamped to 3), 0");
		/*
		 * the cases: level 0, 1, 2 with the gate saying yes, 2 with it
		 * saying no (= level 1), 3 (the gate not asked)
		 */
		static const int lv[5] = { 0, 1, 2, 2, 3 },
				 gate[5] = { 1, 1, 1, 0, 0 };
		for (int c = 0; c < 5; ++c) {
			const int level = lv[c];
			const int leff = level == 2 && !gate[c] ? 1 : level;
			/*
			 * (the same worlds in every case: the tallies compare)
			 */
			gxt_seed(777);
			gxshadow_box_set(level);
			g_foot_answer = gate[c];
			for (int i = 0; i < worlds; ++i) {
				mgr = new_world(&pos, &size);
				run_game(mgr, pos, size);
				memset(&g_gs.st, 0, sizeof(g_gs.st));
				const int ret = run_wrap(mgr, pos, size);
				int same = leff >= 2 ? 1 :
						       g_game->n == g_nat->n;
				uint32_t j = 0;

				for (uint32_t k = 0;
				     k < g_game->n && j < g_nat->n; ++k) {
					const struct Draw *a = &g_game->d[k],
							  *b = &g_nat->d[j];
					if (a->count == b->count &&
					    !memcmp(g_game->bytes + a->off,
						    g_nat->bytes + b->off,
						    (size_t)a->count * 3 *
							    a->stride)) {
						same = same &&
						       a->prim == b->prim &&
						       a->stride == b->stride &&
						       !memcmp(&a->st, &b->st,
							       sizeof(a->st));
						j++;
					}
				}
				same = same && j == g_nat->n;
				/*
				 * (a rejected mesh writes none: the scratch not
				 * compared)
				 */
				memcpy(GUEST_PTR(vb), g_after + vb,
				       GS_BUF_BYTES);
				GCHECK(ret && same && g_nat->guest_calls == 0 &&
					       dev_same() && mem_same(),
				       "shadowbox %d (gate %d), world %d: the return %d, draws %u (the game's %u) same %d, the end's state same %d, memory same %d",
				       level, gate[c], i, ret, g_nat->n,
				       g_game->n, same, dev_same(), mem_same());
				if (level == 0)
					GCHECK(g_gs.st.boxed == 0 &&
						       g_gs.st.rejected == 0,
					       "shadowbox 0: %u meshes boxed, %u rejected",
					       g_gs.st.boxed, g_gs.st.rejected);
				else
					GCHECK(g_gs.st.boxed == g_gs.st.models,
					       "shadowbox %d: %u boxed of %u meshes",
					       level, g_gs.st.boxed,
					       g_gs.st.models);
				/*
				 * (the gate asked once a call at level 2 with a
				 * shadow object, never at the others)
				 */
				const uint32_t asked =
					g_gs.st.foot_yes + g_gs.st.foot_no;
				const int yes = g_gs.st.foot_yes != 0;

				GCHECK(level == 2 ?
					       asked == g_gs.st.calls &&
						       yes == (gate[c] != 0) :
					       asked == 0,
				       "shadowbox %d (gate %d): the gate asked %u + %u times in %u calls",
				       level, gate[c], g_gs.st.foot_yes,
				       g_gs.st.foot_no, g_gs.st.calls);
				if (c == 0)
					drawn0 += g_nat->n;
				else if (c == 1)
					drawn1 += g_nat->n,
						rej1 += g_gs.st.rejected;
				else if (c == 2)
					drawn2 += g_nat->n,
						rej2 += g_gs.st.rejected;
				else if (c == 3)
					drawn_n += g_nat->n,
						rejn += g_gs.st.rejected;
				else
					drawn3 += g_nat->n,
						rej3 += g_gs.st.rejected;
			}
		}
		g_foot_answer = 1;
		gxshadow_box_set(0);
		GCHECK(rej1 > 0 && rej2 > rej1 && drawn0 > 0 && rej3 == rej2 &&
			       drawn3 == drawn2 && rejn == rej1 &&
			       drawn_n == drawn1,
		       "shadowbox: rejected %u (level 1), %u (level 2), %u (level 2, gate no), %u (level 3); draws %u (off), %u (1), %u (2), %u (2, no), %u (3)",
		       rej1, rej2, rejn, rej3, drawn0, drawn1, drawn2, drawn_n,
		       drawn3);
		printf("gxshadow-test: shadowbox glue: %u meshes rejected at level 1, %u at level 2 (%u with the gate saying no); draws %u off, %u level 1, %u level 2\n",
		       rej1, rej2, rejn, drawn0, drawn1, drawn2);

		/*
		 * the box's dry check (FFXI_GX_SHADOWBOX_DRY=1): different 0 on
		 * the worlds; the comparison itself caught on records altered
		 * (a draw's bytes, a draw's world, the end's world, a draw
		 * missing at level 1)
		 */
		setenv("FFXI_GX_SHADOWBOX_DRY", "1", 1);
		gxshadow_setup();
		GCHECK(g_gs_boxdry && g_gs_side,
		       "FFXI_GX_SHADOWBOX_DRY=1: armed, the side buffer %x",
		       g_gs_side);
		memset(&g_gs.bdry_calls, 0, sizeof(g_gs.bdry_calls));
		gxshadow_box_set(1);
		for (int i = 0; i < worlds; ++i) {
			mgr = new_world(&pos, &size);
			run_game(mgr, pos, size);
			run_wrap(mgr, pos, size);
		}
		GCHECK(g_gs.bdry_calls > 0 && g_gs.bdry_bad[0] == 0 &&
			       g_gs.bdry_bad[1] == 0 && g_gs.bdry_lost == 0,
		       "the box's dry check: %u calls, different %u (1), %u (2), unrecorded %u",
		       g_gs.bdry_calls, g_gs.bdry_bad[0], g_gs.bdry_bad[1],
		       g_gs.bdry_lost);
		printf("gxshadow-test: box dry check: %u calls, different %u / %u\n",
		       g_gs.bdry_calls, g_gs.bdry_bad[0], g_gs.bdry_bad[1]);
		{
			struct GsBoxRec *a = &g_gs_rec[0], *b = &g_gs_rec[1];

			mgr = new_world(&pos, &size);
			const struct GsAddr ad = {
				FFXI_SHADOW_GROUND_ZBIAS + RD,
				FFXI_SHADOW_GROUND_ZBIAS_END + RD, g_gs_side, 0
			};
			int found = 0;

			for (int t = 0; t < 40 && !found; ++t) {
				mgr = new_world(&pos, &size);
				if (gs_box_dry(&ad, mgr, pos, size, 0x027f, 1,
					       a, b, NULL) == 0 &&
				    b->n >= 2)
					found = 1;
			}
			GCHECK(found,
			       "the box dry check's mutation: no world with two draws");
			if (found) {
				struct GsBoxRec c = *b;

				GCHECK(gs_box_cmp(a, &c, 1) == 0,
				       "the records the same: not 0");
				c.d[0].hash ^= 1;
				GCHECK(gs_box_cmp(a, &c, 1) != 0,
				       "a draw's bytes changed: not caught");
				c = *b;
				c.d[1].world ^= 1;
				GCHECK(gs_box_cmp(a, &c, 1) == 2,
				       "a draw's world changed: not caught");
				c = *b;
				c.endworld ^= 1;
				GCHECK(gs_box_cmp(a, &c, 1) == 3,
				       "the end's world changed: not caught");
				c = *b;
				c.n--;
				GCHECK(gs_box_cmp(a, &c, 1) == 1 &&
					       gs_box_cmp(a, &c, 2) == 0,
				       "a draw missing: level 1 not caught");
			}
		}
		unsetenv("FFXI_GX_SHADOWBOX_DRY");
		g_gs_boxdry = 0;
		gxshadow_box_set(0);
	}

	/*
	 * the merge set by its lever, after a boot without
	 * FFXI_GX_SHADOWRX_MERGE
	 */
	GCHECK(gxshadow_merge_set(1) == 0 && gxshadow_merge_on() && g_gs_mbuf,
	       "the lever shadowrxmerge after a boot without FFXI_GX_SHADOWRX_MERGE: on %d, the batch %x",
	       gxshadow_merge_on(), g_gs_mbuf);
	uint32_t game_draws = 0, merged_draws = 0;
	static const uint32_t ident[16] = { 0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u };
	for (int i = 0; i < worlds; ++i) {
		mgr = new_world(&pos, &size);
		run_game(mgr, pos, size);
		const int ret = run_wrap(mgr, pos, size);
		uint32_t tg = 0, tn = 0;
		int state = 1;

		for (uint32_t k = 0; k < g_game->n; ++k)
			tg += g_game->d[k].count;
		for (uint32_t k = 0; k < g_nat->n; ++k) {
			const struct Draw *b = &g_nat->d[k];

			tn += b->count;
			state = state && b->prim == 4 && b->stride == 24 &&
				!memcmp(b->st.xf[0], ident, 64) &&
				b->st.rs[22] == 3 && g_game->n &&
				dev_same_but(&b->st, &g_game->d[0].st);
		}
		const int copy = !memcmp(GUEST_PTR(wrapper + 0x93c),
					 g_after + wrapper + 0x93c, 64);
		GCHECK(ret && tg == tn && state &&
			       (g_game->n < 2 || g_nat->n < g_game->n) &&
			       dev_same() && mem_same() && copy,
		       "merged, world %d: the return %d, triangles %u (the game's %u), draws %u (the game's %u), each draw's state %d, the end's state same %d, memory same %d, the wrapper's world copy %d",
		       i, ret, tn, tg, g_nat->n, g_game->n, state, dev_same(),
		       mem_same(), copy);
		game_draws += g_game->n;
		merged_draws += g_nat->n;
	}
	/*
	 * merged, worlds with instances not affine (column 3 not (0 0 0 1),
	 * which gs_merge's (x y z 1) times it would lose): each such mesh's
	 * draw the game's (its world, its culling, its bytes), in order; the
	 * others merged
	 */
	uint32_t alone = 0, alone_worlds = 0;

	for (int i = 0; i < worlds; ++i) {
		mgr = new_world(&pos, &size);
		for (uint32_t k = 0; k < gxt_ninsts; ++k)
			if (k % 3 == (uint32_t)i % 3)
				/* (column 3's x, y or z) */
				wrf32(gxt_insts[k] + 12u + 16u * (k % 3),
				      0.125f * (float)(1 + k % 4));
		run_game(mgr, pos, size);
		const int ret = run_wrap(mgr, pos, size);
		uint32_t tg = 0, tn = 0, ga = 0, na = 0;
		int same = 1;

		for (uint32_t k = 0; k < g_game->n; ++k)
			tg += g_game->d[k].count;
		for (uint32_t k = 0, j = 0; k < g_nat->n; ++k) {
			const struct Draw *b = &g_nat->d[k];

			tn += b->count;
			if (!memcmp(b->st.xf[0], ident, 64)) {
				same = same && b->prim == 4 &&
				       b->stride == 24 && b->st.rs[22] == 3;
				continue;
			}
			/*
			 * (drawn alone: the game's next draw under a world not
			 * affine)
			 */
			na++;
			while (j < g_game->n && !(g_game->d[j].st.xf[0][3] |
						  g_game->d[j].st.xf[0][7] |
						  g_game->d[j].st.xf[0][11]))
				j++;
			const struct Draw *a = j < g_game->n ? &g_game->d[j++] :
							       NULL;
			same = same && a && a->prim == b->prim &&
			       a->count == b->count && a->stride == b->stride &&
			       !memcmp(&a->st, &b->st, sizeof(a->st)) &&
			       !memcmp(g_game->bytes + a->off,
				       g_nat->bytes + b->off,
				       (size_t)a->count * 3 * a->stride);
		}
		for (uint32_t k = 0; k < g_game->n; ++k)
			ga += (g_game->d[k].st.xf[0][3] |
			       g_game->d[k].st.xf[0][7] |
			       g_game->d[k].st.xf[0][11]) != 0;
		GCHECK(ret && tg == tn && same && na == ga && dev_same() &&
			       mem_same(),
		       "merged, world %d not affine: the return %d, triangles %u (the game's %u), drawn alone %u (the game's draws not affine %u), each draw %d, the end's state same %d, memory same %d",
		       i, ret, tn, tg, na, ga, same, dev_same(), mem_same());
		alone += na;
		alone_worlds += na != 0;
	}
	GCHECK(alone_worlds > 5 && g_gs.alone == alone,
	       "worlds not affine: %u with a mesh drawn alone (%u meshes, counted %u)",
	       alone_worlds, alone, g_gs.alone);
	GCHECK(gxshadow_merge_set(0) == 0 && !gxshadow_merge_on() &&
		       gxshadow_on(),
	       "the merge's lever back to 0");

	/*
	 * the constants: a wrong one, the first call is the game's and the wrap
	 * is taken out
	 */
	const uint32_t k_fade = FFXI_SHADOW_GROUND_K_FADE + RD,
		       fade = rd32(k_fade);
	wr32(k_fade, 0x42480000u);
	g_gs_checked = 0;
	mgr = new_world(&pos, &size);
	run_game(mgr, pos, size);
	run_wrap(mgr, pos, size);
	const int bad_first = g_nat->host_calls == 0 &&
			      g_nat->guest_calls > 0 && dev_same() &&
			      mem_same();
	GCHECK(bad_first && g_gs_bad && !rt_wrap_shadow_ground &&
		       gxshadow_set(1) == 0 && !rt_wrap_shadow_ground,
	       "a constant not this build's: the device called from the host %u times, the translation %u; the game's %d; bad %d, the wrap %s",
	       g_nat->host_calls, g_nat->guest_calls, bad_first, g_gs_bad,
	       rt_wrap_shadow_ground ? "in" : "out");
	wr32(k_fade, fade);
	g_gs_bad = 0;
	g_gs_checked = 0;

	/* the dry check */
	setenv("FFXI_GX_SHADOWRX_DRY", "1", 1);
	unsetenv("FFXI_GX_SHADOWRX");
	gxshadow_setup();
	GCHECK(rt_wrap_shadow_ground == gs_wrap && g_gs_dry && g_gs_side &&
		       !gxshadow_on(),
	       "the dry check set up");
	memset(&g_gs, 0, sizeof(g_gs));
	for (int i = 0; i < worlds; ++i) {
		mgr = new_world(&pos, &size);
		run_game(mgr, pos, size);
		run_wrap(mgr, pos, size);
		GCHECK(g_nat->n == g_game->n && dev_same() && mem_same(),
		       "dry, world %d: the game's draws %u (alone %u), its end state %d and memory %d as alone",
		       i, g_nat->n, g_game->n, dev_same(), mem_same());
	}
	GCHECK(g_gs.dry_calls == (uint32_t)worlds && g_gs.dry_bad == 0 &&
		       g_gs.dry_draws > 0 && g_gs.dry_lost == 0,
	       "dry: calls %u, draws %u, different %u (first: %s), unrecorded %u",
	       g_gs.dry_calls, g_gs.dry_draws, g_gs.dry_bad, g_gs.dry_first,
	       g_gs.dry_lost);
	const uint32_t dry_draws = g_gs.dry_draws;
	/* a game's draw changed under it: different */
	do {
		mgr = new_world(&pos, &size);
		run_game(mgr, pos, size);
	} while (!g_game->n);
	g_corrupt = 1;
	run_wrap(mgr, pos, size);
	GCHECK(g_gs.dry_bad == 1, "dry, a game's vertex changed: different %u",
	       g_gs.dry_bad);
	/* the records out of memory: unrecorded, not different */
	free(g_gs_walk.st);
	free(g_gs_walk.draw);
	free(g_gs_walk.bytes);
	memset(&g_gs_walk, 0, sizeof(g_gs_walk));
	g_realloc_fail = 1;
	run_wrap(mgr, pos, size);
	g_realloc_fail = 0;
	GCHECK(g_gs.dry_bad == 1 && g_gs.dry_lost == 1,
	       "dry, its record out of memory: different %u, unrecorded %u",
	       g_gs.dry_bad, g_gs.dry_lost);
	/* its line */
	gxshadow_frame();
	g_ns += 3000000000ull;
	gxshadow_frame();
	GCHECK(strstr(gxt_log, "[gxshadow] dry: calls ") &&
		       strstr(gxt_log, "different 1 (first: ") &&
		       strstr(gxt_log, "unrecorded 1;") &&
		       strstr(gxt_log, "fcw 027f"),
	       "the dry check's line: %s", gxt_log);
	unsetenv("FFXI_GX_SHADOWRX_DRY");
	gxt_dev_hook = NULL;

	printf("gxshadow-test: the glue: %d worlds a draw a mesh (%u draws), %d merged (%u draws as %u), %d merged with instances not affine (%u meshes alone), the constants, the dry check (%u draws, a change seen, a record out of memory): %d checks, %d failed\n",
	       worlds, per_mesh_draws, worlds, game_draws, merged_draws, worlds,
	       alone, dry_draws, g_gpass + g_gfail, g_gfail);
	gxt_glue_fail = g_gfail;
	gxt_glue_pass = g_gpass;
	free(g_snap);
	free(g_after);
	free(g_game);
	free(g_nat);
}
