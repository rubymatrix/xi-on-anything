/*
 * The zone instance natively: tools/build_wii.py gxworld-test, on the host and
 * (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * A model of f_1017df90 from its model pick on, written here on its own from
 * its instructions (the addresses in its comments), drives a simulated device
 * as the game's COM calls would; host/gxworld.c drives the same device through
 * d3d8_host_*. A synthetic map in guest memory (the guest's little-endian bytes
 * on every host): instances with and without an environment, a second light, a
 * moving sub-map's product on the walk's stack, mirrored, two-sided and blended
 * submeshes, every alpha mode (and one the game sets nothing for), point lights
 * of every kind (off, lit, a 'c' light, an empty entry, a type-0 light, a
 * refused negative range, a taken range of 0, a directional one without a
 * direction), a submesh without a buffer, one without a texture, a texture at
 * +0x44, a strip of no primitives, a model of no groups, a group of no
 * submeshes, the vertex shader's path left before (+0x39134), the pixel
 * shader's switch (+0x3949c), windowed (the SetLight wrapper's factor) and not.
 * Checked:
 *  - the body against the model, from the same start: every draw (its arguments
 *    and the device's state at it), the end's state, the device calls' count,
 *    and the whole of guest memory (the map's caches and counters, the getters'
 *    outputs, the sun's copy, the device's world copy) byte for byte;
 *  - the gates: a morphing or bump-mapped model, an animated one, the second
 *    target's double draw (asked of f_1000ca00 only when +0x828 is set; walked
 *    when it says one), paused: left, the model's;
 *  - the dry check (FFXI_GX_WORLD_DRY=1) with the model as the game: "different
 *    0" for every instance, ends compared at the next pick; a mutation of the
 *    model (each of several) found and named;
 *  - the lever: paused, every instance the game's; back, the body's, the two
 *    ways' guest memory still the same. The last line: "gxworld-test: <n>
 *    checks passed" or the failures' count.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h" /* (tests/wii/gxworld_stub: the addresses gxworld.c reads) */
#include "d3d8.h"
#include "guest.h"
#include "gxworld.h"
#include "gxzone.h"
#include "runtime.h"

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

/*
 * the translation's safepoints (guest.h RT_SAFEPOINT): counted, contended when
 * a test says so
 */
__typeof__(rt_lock_contended) rt_lock_contended;
static uint32_t g_safepoints;
void rt_safepoint(void)
{
	++g_safepoints;
}

/*
 * the allocations made (tools/build_wii.py links this test with
 * --wrap=malloc,--wrap=realloc): the dry check's per frame
 */
static uint32_t g_allocs;
void *__real_malloc(size_t n);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n)
{
	return ++g_allocs, __real_malloc(n);
}
void *__wrap_realloc(void *p, size_t n)
{
	return ++g_allocs, __real_realloc(p, n);
}

enum {
	/* the map (its fields up to +0x394c0) */
	/* the device wrapper */
	/* the light list: entry h at +4 + 0x4c (h - 1) */
	/* light entries: a tag byte, the D3DLIGHT8 at +8; 0x80 each */
	/* environments (their getters' answers: the test's guest_thiscall) */
	/* texture objects: +0x40 the interface, else +0x44 */
	/* 0x100 each */
	/* 0x24 each */
	/* 0xc0 each */
	/* 0x200 each */
	/* the walk's esp at the hook */
	/* gheap_alloc's (left out of the memory compare: the body's scratch) */
	/* vertex buffer interfaces */
	/* texture interfaces */
	MEM = 1u << 20,
	MGR = 0x40000,
	DEV = 0x81000,
	LIST = 0x82000,
	POOL = 0x83000,
	ENV_A = 0x84000,
	ENV_B = 0x84100,
	TEXO = 0x84800,
	MODELS = 0x85000,
	GROUPS = 0x86000,
	SUBS = 0x87000,
	INSTS = 0x8a000,
	STACK = 0x8f000,
	HEAP = 0xF0000,
	VB0 = 0x7100,
	TEX0 = 0x7500,
};

static int g_checks, g_fails;
static void check(int ok, const char *what)
{
	++g_checks;
	if (!ok) {
		++g_fails;
		printf("FAIL: %s\n", what);
	}
}

static char g_log[16384];
static uint64_t g_now;
void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	size_t at = strlen(g_log);

	if (at < sizeof(g_log) - 1)
		vsnprintf(g_log + at, sizeof(g_log) - at, fmt, ap);
	va_end(ap);
}
uint64_t rt_monotonic_ns(void)
{
	return g_now;
}

/* the simulated device */
struct Sim {
	uint32_t rs[256], tss[8][32], tex[8], light[8][26], lighten[8],
		world[16], stream, stride, vs, ps;
};
static struct Sim g_sim;
static uint32_t g_calls; /* device calls (state sets and draws), both ways */
static void (*g_touch)(void);
static void (*g_dp)(uint32_t, uint32_t, uint32_t, int);
static uint32_t g_dp_lo, g_dp_hi;
static void touch(void)
{
	++g_calls;
	if (g_touch)
		g_touch();
}

struct RecDraw {
	uint32_t prim, start, count;
	struct Sim st;
};
enum { MAXREC = 256 };
static struct RecDraw g_rec[2][MAXREC];
static int g_nrec[2];
static int g_way; /* 0 the body's, 1 the model's */
static void record(uint32_t prim, uint32_t start, uint32_t count)
{
	if (g_nrec[g_way] < MAXREC) {
		struct RecDraw *r = &g_rec[g_way][g_nrec[g_way]++];

		r->prim = prim;
		r->start = start;
		r->count = count;
		r->st = g_sim;
	}
}

void d3d8_host_rs(uint32_t i, uint32_t v)
{
	touch();
	g_sim.rs[i & 255] = v;
}
void d3d8_host_tss(uint32_t s, uint32_t t, uint32_t v)
{
	touch();
	g_sim.tss[s & 7][t & 31] = v;
}
void d3d8_host_texture(uint32_t s, uint32_t i)
{
	touch();
	g_sim.tex[s & 7] = i;
}
void d3d8_host_light(uint32_t k, const uint32_t w[26])
{
	touch();
	memcpy(g_sim.light[k & 7], w, 104);
}
void d3d8_host_light_enable(uint32_t k, int on)
{
	touch();
	if (!g_sim.light[k & 7][0])
		/* (D3D's default light: a directional one) */
		memset(g_sim.light[k & 7], 0, 104), g_sim.light[k & 7][0] = 3;
	g_sim.lighten[k & 7] = on != 0;
}
void d3d8_host_transform(uint32_t ts, const uint32_t w[16])
{
	touch();
	if (ts == 0x100)
		memcpy(g_sim.world, w, 64);
}
void d3d8_host_stream(uint32_t s, uint32_t vb, uint32_t stride)
{
	touch();
	if (!s) {
		g_sim.stream = vb;
		g_sim.stride = stride;
	}
}
void d3d8_host_vs(uint32_t h)
{
	touch();
	g_sim.vs = h;
}
void d3d8_host_ps(uint32_t h)
{
	touch();
	g_sim.ps = h;
}
static uint32_t g_host_draws;
/*
 * the hoist's hook (d3d8.c's d3d8_host_zone4_draw): called by the body before
 * each submesh's draw; mode 1 draws it (records it as a draw, with the device's
 * state at the call) and says so, mode 0 leaves it to d3d8_host_draw
 */
static int g_z4_mode;
static uint32_t g_z4_calls;
int d3d8_host_zone4_draw(uint32_t prim, uint32_t count)
{
	++g_z4_calls;
	if (!g_z4_mode)
		return 0;
	touch();
	record(prim, 0, count);
	return 1;
}
/*
 * the way's hook (d3d8.c's d3d8_host_zone4_way) and the model table behind it:
 * the real table (gfx_zpkt.h), a stand-in for what d3d8.c does with it. The
 * body asks for the model's record once an instance and gives the way's hook
 * the submesh's running index
 */
static int g_ways_on, g_way_mode, g_low;
static uint32_t g_probe_kb;
static uint32_t probe_kb(void)
{
	return g_probe_kb;
}
/* (gxroom.h's stand-in for MEM2's room: set only where a test lowers it) */
uint32_t (*gxroom_probe)(void);

#if defined(FFXI_WII)
/*
 * d3d8.h declares gxworld.c's device calls for the Wii alone, so the test
 * builds with FFXI_WII and stands in for the console's pieces it reaches: the
 * zonegx counters, MEM2's room (no probe: unlimited) and replay timing.
 */
#include "heap_watch.h"
int xi_zone_time_on;
void d3d8_zgx_stats(struct D3d8ZgxStats *out)
{
	memset(out, 0, sizeof(*out));
}

void xi_heap_room(struct XiHeapRoom *r)
{
	memset(r, 0, sizeof(*r));
	r->unclaimed2 = 0xffffffffu;
}
#endif
static struct ZpModels g_zm;
static uint32_t g_way_calls, g_way_nomodel, g_model_made, g_model_finds,
	g_model_makes_asked;
static uint32_t g_way_k[4096], g_way_model[4096], g_way_nsub[4096];
int d3d8_zone4_ways_on(void)
{
	return g_ways_on;
}
/*
 * the runtime's lever (2: the body's trims: the sun once a body, zonecull's box
 * once a submesh) and the device's held light
 */
static int g_pkt_mode;
static uint32_t g_light_held;
int d3d8_zone4_pkt_get(void)
{
	return g_pkt_mode;
}
int d3d8_host_light_held(uint32_t i, const uint32_t words[26])
{
	const int held = i < 8 && !memcmp(g_sim.light[i], words, 104);

	if (held)
		/*
		 * (counted as the call the model makes: a store that changes
		 * nothing)
		 */
		++g_light_held, touch();
	return held;
}
struct ZpModel *d3d8_zone4_model_find(uint32_t model, uint32_t groups,
				      uint32_t ngroups)
{
	if (!g_zm.cap)
		zp_models_init(&g_zm, 1u << 20);
	++g_model_finds;
	return zp_model_find(&g_zm, model, groups, ngroups);
}
struct ZpModel *d3d8_zone4_model_make(uint32_t model, uint32_t groups,
				      uint32_t ngroups, uint32_t nsub, int low)
{
	if (!g_zm.cap)
		zp_models_init(&g_zm, 1u << 20);
	++g_model_makes_asked;
	g_low = low;
	struct ZpModel *m =
		zp_model_make(&g_zm, model, groups, ngroups, nsub, low);
	g_model_made += m != NULL;
	return m;
}
int d3d8_host_zone4_way(uint32_t prim, uint32_t count, struct ZpModel *m,
			uint32_t k)
{
	if (g_way_calls < 4096)
		g_way_k[g_way_calls] = k,
		g_way_model[g_way_calls] = m ? m->model : 0,
		g_way_nsub[g_way_calls] = m ? m->nsub : 0;
	++g_way_calls;
	g_way_nomodel += m == NULL;
	if (!g_way_mode || !m)
		return 0;
	touch();
	record(prim, 0, count);
	return 1;
}
/*
 * (the LOD's count, FFXI_LODLOG) the back end's processor-lit counts:
 * g_cpu_every draws of the model g_cpu_model lit so
 */
static uint32_t g_cpu_draws, g_cpu_verts, g_cpu_model, g_cur_model;
static void be_cpu_lit(uint32_t *d, uint32_t *v)
{
	*d = g_cpu_draws, *v = g_cpu_verts;
}
static const struct D3d8NativeBackend g_be = { NULL, NULL, NULL, NULL,
					       be_cpu_lit };
static const struct D3d8NativeBackend *g_be_now;
const struct D3d8NativeBackend *d3d8_native_backend_get(void)
{
	return g_be_now;
}
void d3d8_host_draw(uint32_t prim, uint32_t start, uint32_t count)
{
	touch();
	++g_host_draws;
	record(prim, start, count);
	if (g_cpu_model && g_cur_model == g_cpu_model)
		++g_cpu_draws, g_cpu_verts += !count	? 0 :
					      prim == 4 ? 3 * count :
					      prim == 5 ? count + 2 :
							  0;
}
/* the view, the zone's boxes and vertices (zonecull) */
static uint32_t g_view[16], g_proj[16];
static int g_have_boxes;
/* (a mutation: boxes smaller than their vertices) */
static float g_box_scale = 1.0f;
/*
 * 8 buffers of 9 points: positions in the model's space (the box's corners and
 * its centre)
 */
static float g_vtx[8][9][3];
static float g_box[8][6];
void d3d8_host_get_transform(uint32_t ts, uint32_t w[16])
{
	memcpy(w, ts == 2 ? g_view : g_proj, 64);
}
static uint32_t g_zone_vb_asked, g_zone_gen = 1;
uint32_t d3d8_host_zone_vb(uint32_t iface)
{
	++g_zone_vb_asked;
	return iface >= VB0 && iface < VB0 + 8 ?
		       0x1000 + 0x100 * (iface - VB0) :
		       0;
}
uint32_t gxzone_gen(void)
{
	return g_zone_gen;
}
int gxzone_box(uint32_t vb, uint32_t mem, uint32_t first, uint32_t prim,
	       uint32_t count, float out[6])
{
	(void)prim;
	(void)count;
	if (!g_have_boxes || vb < VB0 || vb >= VB0 + 8 ||
	    mem != 0x1000 + 0x100 * (vb - VB0) || first)
		return 0;
	const float *b = g_box[vb - VB0];

	for (int k = 0; k < 3; ++k) {
		float c = 0.5f * (b[k] + b[3 + k]),
		      h = 0.5f * (b[3 + k] - b[k]) * g_box_scale;
		out[k] = c - h;
		out[3 + k] = c + h;
	}
	return 1;
}
uint32_t d3d8_state_bytes(void)
{
	return (uint32_t)sizeof(struct Sim);
}
void d3d8_state_save(void *out)
{
	memcpy(out, &g_sim, sizeof(g_sim));
}
void d3d8_state_load(const void *in)
{
	memcpy(&g_sim, in, sizeof(g_sim));
}
void d3d8_state_hold(const void *in, int hold)
{
	(void)in;
	(void)hold;
}
int d3d8_state_diff(const void *a, const void *b, char *what, size_t n)
{
	const struct Sim *x = (const struct Sim *)a, *y = (const struct Sim *)b;

	for (int i = 0; i < 256; ++i)
		if (x->rs[i] != y->rs[i])
			return snprintf(what, n, "rs[%d] %08x/%08x", i,
					x->rs[i], y->rs[i]),
			       1;
	for (int s = 0; s < 8; ++s)
		for (int t = 0; t < 32; ++t)
			if (x->tss[s][t] != y->tss[s][t])
				return snprintf(what, n,
						"tss[%d][%d] %08x/%08x", s, t,
						x->tss[s][t], y->tss[s][t]),
				       1;
	for (int s = 0; s < 8; ++s)
		if (x->tex[s] != y->tex[s])
			return snprintf(what, n, "tex[%d] %08x/%08x", s,
					x->tex[s], y->tex[s]),
			       1;
	for (int k = 0; k < 8; ++k) {
		for (int w = 0; w < 26; ++w)
			if (x->light[k][w] != y->light[k][w])
				return snprintf(what, n,
						"light[%d] word %d %08x/%08x",
						k, w, x->light[k][w],
						y->light[k][w]),
				       1;
		if (x->lighten[k] != y->lighten[k])
			return snprintf(what, n, "light[%d] enabled %u/%u", k,
					x->lighten[k], y->lighten[k]),
			       1;
	}
	if (memcmp(x->world, y->world, 64))
		return snprintf(what, n, "world"), 1;
	if (x->stream != y->stream || x->stride != y->stride)
		return snprintf(what, n, "stream %08x/%08x stride %u/%u",
				x->stream, y->stream, x->stride, y->stride),
		       1;
	if (x->vs != y->vs || x->ps != y->ps)
		return snprintf(what, n, "shaders"), 1;
	return n ? (void)(what[0] = 0) : (void)0, 0;
}
void d3d8_set_dp_trace(void (*fn)(uint32_t, uint32_t, uint32_t, int),
		       uint32_t lo, uint32_t hi)
{
	g_dp = fn;
	g_dp_lo = lo;
	g_dp_hi = hi;
}
void d3d8_set_state_touch(void (*fn)(void))
{
	g_touch = fn;
}
static uint64_t g_host_site;
void d3d8_set_host_site(uint64_t site)
{
	g_host_site = site;
}

static uint32_t g_heap_at = HEAP;
uint32_t gheap_alloc(uint32_t size, int zero)
{
	uint32_t a = g_heap_at;

	g_heap_at += (size + 15) & ~15u;
	if (zero)
		memset(rt_guest_base + a, 0, size);
	return a;
}

/*
 * the game's functions the body calls the environment's getters (f_1018a6f0
 * fog, f_1018a270 sun, f_1018a140 sun and second, f_1018a3d0 ambient: their
 * answers per environment, the outputs written where asked), the windowed
 * factor (f_1000be50: each channel's below 0.8 scaled, at most 1), the double
 * draw's question (f_1000ca00)
 */
static uint32_t g_windowed, g_double, g_double_asked;
static float WF[3] = {
	/* (a test sets a channel's 0: the gamma ramp's word 0) */
	1.25f, 1.5f, 3.0f
};
static void put_light(uint32_t at, uint32_t type, float r, float gg, float b,
		      float x, float y, float z, float range, float a2)
{
	for (uint32_t k = 0; k < 0x68; k += 4)
		wr32(at + k, 0);
	wr32(at, type);
	wrf32(at + 4, r);
	wrf32(at + 8, gg);
	wrf32(at + 12, b);
	wrf32(at + 16, 1.0f);
	wrf32(at + 0x24, 0.1f);
	wrf32(at + 0x28, 0.2f);
	wrf32(at + 0x2c, 0.3f);
	if (type == 1) {
		wrf32(at + 0x34, x);
		wrf32(at + 0x38, y);
		wrf32(at + 0x3c, z);
	} else {
		wrf32(at + 0x40, x);
		wrf32(at + 0x44, y);
		wrf32(at + 0x48, z);
	}
	wrf32(at + 0x4c, range);
	wrf32(at + 0x54, 1.0f);
	wrf32(at + 0x58, 0.5f);
	wrf32(at + 0x5c, a2);
}
static uint32_t g_getters;
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned int nargs,
			const uint32_t *args)
{
	(void)nargs;
	float k = self == ENV_A ? 1.0f : 0.5f;

	switch (fn) {
	case FFXI_SCENE_FOG:
		++g_getters;
		wr32(args[0], self == ENV_A ? 0xff806040u : 0xff102030u);
		wrf32(args[1], 200.0f * k);
		wrf32(args[2], 20.0f * k);
		return 0;
	case FFXI_SCENE_SUN:
		++g_getters;
		put_light(args[0], 3, 0.7f * k, 0.6f * k, 0.5f * k, 0.3f, -0.8f,
			  0.2f, 0.0f, 0.0f);
		return 0;
	case FFXI_SCENE_SUN_PAIR:
		++g_getters;
		put_light(args[0], 3, 0.75f * k, 0.65f, 0.55f, 0.1f, -0.9f,
			  0.3f, 0.0f, 0.0f);
		put_light(args[1], 3, 0.2f, 0.25f * k, 0.3f, -0.2f, 0.7f, 0.1f,
			  0.0f, 0.0f);
		return 0;
	case FFXI_SCENE_AMBIENT:
		++g_getters;
		wr32(args[0], self == ENV_A ? 0xff404850u : 0xff202428u);
		return 0;
	case FFXI_CHARS_B_DOUBLE:
		return ++g_double_asked, g_double;
	case FFXI_SCENE_LIGHT_FACTOR: {
		uint32_t l = args[0];

		if (!g_windowed)
			return 0;
		for (int c = 0; c < 3; ++c)
			if (!(rdf32(l + 4 + 4 * (uint32_t)c) < 0.8f))
				return 0;
		for (int c = 0; c < 3; ++c) {
			float p = WF[c] * rdf32(l + 4 + 4 * (uint32_t)c);

			wrf32(l + 4 + 4 * (uint32_t)c, p < 1.0f ? p : 1.0f);
		}
		return 1;
	}
	}
	return 0;
}

/* the model of f_1017df90 after its pick */
/* (mutations: the dry check and the comparison must find each) */
static int g_bug;
enum {
	/* the blended submesh's ZBIAS the opaque one's */
	/* a point light's handle cache not written */
	/* the SetLight wrapper's clamp at 1 dropped */
	/* the mirror's change not resetting the two-sided cache */
	/* the primitives' counter not added to */
	/* a point light of range 0 refused */
	BUG_NONE,
	BUG_ZBIAS,
	BUG_HANDLE,
	BUG_FACTOR,
	BUG_TWOSIDED,
	BUG_COUNTER,
	BUG_RANGE0,
	BUG_COUNT
};
static const char *const BUG_NAME[BUG_COUNT] = {
	"none",		  "zbias",	     "handle cache",
	"factor clamp",	  "two-sided reset", "counter",
	"range 0 refused"
};

static void m_rs(uint32_t i, uint32_t v)
{
	touch();
	g_sim.rs[i] = v;
} /* vtable +0xc8 */
static void m_tss(uint32_t s, uint32_t t, uint32_t v)
{
	touch();
	g_sim.tss[s][t] = v;
} /* +0xfc */
static void m_light_enable(uint32_t k, uint32_t on)
{
	d3d8_host_light_enable(k, (int)on);
} /* +0xb8 (the same store) */
/* f_1000cb20 -> +0x118 */
static void m_dp(uint32_t prim, uint32_t start, uint32_t count)
{
	if (g_dp)
		g_dp(prim, start, count, 1);
	touch();
	record(prim, start, count);
}
/*
 * f_1000bf30(index, light): refuses a point light whose range or third
 * attenuation is below 0 (fcomp 0; test ah,5; jp at 1000bf8f, 1000bfac), a
 * directional one of no direction (1000bf52: test ah,0x44 three times), any
 * other type; then f_1000be50 on a copy (rep movsd at 1000bfd3) and SetLight
 * (+0xb0) with the copy when it said so, else the light
 */
static void m_setlight(uint32_t k, uint32_t lp)
{
	uint32_t type = rd32(lp);

	if (type == 1) {
		if (rdf32(lp + 0x4c) < 0.0f || rdf32(lp + 0x5c) < 0.0f ||
		    (g_bug == BUG_RANGE0 && rdf32(lp + 0x4c) == 0.0f))
			return;
	} else if (type == 3) {
		if (rdf32(lp + 0x40) == 0.0f && rdf32(lp + 0x44) == 0.0f &&
		    rdf32(lp + 0x48) == 0.0f)
			return;
	} else
		return;
	uint32_t c[26];

	for (int i = 0; i < 26; ++i)
		c[i] = rd32(lp + 4 * (uint32_t)i);
	if (g_windowed) {
		float d[3];
		int all = 1;

		for (int i = 0; i < 3; ++i) {
			memcpy(&d[i], &c[1 + i], 4);
			all &= d[i] < 0.8f;
		}
		if (all)
			for (int i = 0; i < 3; ++i) {
				float p = d[i] * WF[i];

				if (g_bug != BUG_FACTOR && !(p < 1.0f))
					p = 1.0f;
				memcpy(&c[1 + i], &p, 4);
			}
	}
	touch();
	memcpy(g_sim.light[k & 7], c, 104);
}

static void model_b0f0(uint32_t mgr, uint32_t inst, uint32_t ebx, uint32_t list,
		       uint32_t esp)
{
	uint32_t dev = rd32(FFXI_SCENE_DEV);
	/* 1017e178: inc [ebp+0x39448] */
	wr32(mgr + 0x39448, rd32(mgr + 0x39448) + 1);
	/* 1017e192, 1017e228, 1017e2c4, 1017e360: the four slots */
	for (uint32_t k = 0; k < 4; ++k) {
		uint32_t eax = rd32(inst + 0xe4 + 4 * k);

		if (rd32(mgr + 0x39100 + 4 * k) == eax)
			continue;
		if (g_bug != BUG_HANDLE || k != 1)
			wr32(mgr + 0x39100 + 4 * k, eax);
		if (eax) {
			/* lea edx,[eax+eax*8]; lea eax,[eax+edx*2] */
			uint32_t e = rd32(
				list + (eax + (eax + eax * 8) * 2) * 4 - 0x48);
			if (!e || !rd32(e + 8) || rd8(e) == 0x63)
				continue;
			wr32(mgr + 0x3945c + 4 * k, e + 8);
			m_light_enable(rd32(mgr + 0x394b0 + 4 * k), 1);
			m_setlight(rd32(mgr + 0x394b0 + 4 * k), e + 8);
		} else {
			m_light_enable(rd32(mgr + 0x394b0 + 4 * k), 0);
			wr32(mgr + 0x3945c + 4 * k, 0);
		}
	}
	/* 1017e3f5: jmp [kind*4 + 0x1017f3dc]: kinds 0 and 1 to 1017e44d */
	touch();
	g_sim.vs = 0x152;
	if (rd32(mgr + 0x3949c) == 1) {
		touch();
		g_sim.ps = 0;
	}
	uint32_t edi = 0;
	/* 1017e9ae */
	if (rd32(mgr + 0x39134) != edi) {
		wr32(mgr + 0x39134, edi);
		wr32(mgr + 0x39138, 0xffffffffu);
	}
	uint32_t ecx = rd32(inst + 0xe0);

	if (rd32(mgr + 0x39138) != ecx) {
		wr32(mgr + 0x39138, ecx);
		if (ecx) {
			guest_thiscall(FFXI_SCENE_FOG, ecx, 4,
				       (uint32_t[]){ mgr + 0x39334,
						     mgr + 0x39338,
						     mgr + 0x3933c, 0 });
			m_rs(0x22, rd32(mgr + 0x39334));
			uint32_t esi = mgr + 0x39260;

			if (rd32(mgr + 0x394a4)) {
				guest_thiscall(FFXI_SCENE_SUN_PAIR, ecx, 2,
					       (uint32_t[]){ esi,
							     mgr + 0x392c8 });
				m_setlight(rd32(mgr + 0x394a8), esi);
				m_setlight(rd32(mgr + 0x394ac), mgr + 0x392c8);
			} else {
				guest_thiscall(FFXI_SCENE_SUN, ecx, 2,
					       (uint32_t[]){ esi, 0 });
				m_setlight(rd32(mgr + 0x394a8), esi);
			}
			for (uint32_t k = 0; k < 0x68;
			     /* rep movsd to 0x10622dc0 */
			     k += 4)
				wr32(FFXI_ZONE_SUN_COPY + k, rd32(esi + k));
			guest_thiscall(FFXI_SCENE_AMBIENT, ecx, 2,
				       (uint32_t[]){ mgr + 0x39330, 0 });
			m_rs(0x8b, rd32(mgr + 0x39330));
			m_rs(0x24, rd32(mgr + 0x3933c));
			m_rs(0x25, rd32(mgr + 0x39338));
		} else {
			/* 1017ed1a */
			m_setlight(rd32(mgr + 0x394a8), mgr + 0x39180);
			for (uint32_t k = 0; k < 0x68; k += 4)
				wr32(FFXI_ZONE_SUN_COPY + k,
				     rd32(mgr + 0x39180 + k));
			if (rd32(mgr + 0x394a4))
				m_setlight(rd32(mgr + 0x394ac), mgr + 0x391e8);
			m_rs(0x8b, rd32(mgr + 0x39250));
			m_rs(0x24, rd32(mgr + 0x3925c));
			m_rs(0x25, rd32(mgr + 0x39258));
			m_rs(0x22, rd32(mgr + 0x39254));
		}
	}
	/* 1017ec20: f_1000bd50(0x100, moving ? esp + 0x114 : inst + 0x40) */
	uint32_t m = rd32(esp + 0x1e0) ? esp + 0x114 : inst + 0x40;

	for (uint32_t k = 0; k < 64; k += 4)
		wr32(dev + 0x93c + k, rd32(m + k));
	touch();
	for (uint32_t k = 0; k < 16; ++k)
		g_sim.world[k] = rd32(m + 4 * k);
	/* 1017ef31 */
	uint32_t eax = rd8(inst + 0xe);

	if (rd32(mgr + 0x39118) != eax) {
		wr32(mgr + 0x39118, eax);
		m_rs(0x8f, eax ? 1 : 0);
	}
	eax = (uint32_t)(int32_t)(int16_t)rd16(inst + 0xd4);
	if (rd32(mgr + 0x390fc) != eax) {
		wr32(mgr + 0x390fc, eax);
		m_rs(0x16, eax ? 2 : 3);
		if (g_bug != BUG_TWOSIDED)
			wr32(mgr + 0x39120, 0);
	}
	eax = (uint32_t)(int32_t)(int16_t)rd16(inst + 0xd6);
	if (rd32(mgr + 0x39110) != eax) {
		wr32(mgr + 0x39110, eax);
		if (eax == 2) {
			m_rs(0xf, 0);
			m_tss(0, 0xd, 3);
			m_tss(0, 0xe, 3);
		} else if (eax == 1) {
			m_rs(0xf, 1);
			m_tss(0, 0xd, 1);
			m_tss(0, 0xe, 1);
		} else if (eax == 0) {
			m_rs(0xf, 0);
			m_tss(0, 0xd, 1);
			m_tss(0, 0xe, 1);
		}
	}
	/* 1017f053 */
	int32_t n = (int32_t)rd32(ebx + 0x44);
	uint32_t g = rd32(ebx + 0x60);

	for (int32_t gi = 0; gi < n; ++gi, g += 0x24) {
		uint32_t esi = rd32(g + 4);

		for (int32_t i = 0; i < (int32_t)rd32(g); ++i, esi += 0xc0) {
			m_setlight(rd32(mgr + 0x394a8), FFXI_ZONE_SUN_COPY);
			int32_t b = (int16_t)rd16(esi + 0x20);

			if ((uint32_t)b != rd32(mgr + 0x39114)) {
				wr32(mgr + 0x39114, (uint32_t)b);
				const uint32_t zb =
					g_bug == BUG_ZBIAS ?
						FFXI_SCENE_ZBIAS_OPAQUE :
						FFXI_SCENE_ZBIAS_BLEND;

				if (rd16(esi + 0x20)) {
					m_rs(0x1b, 1);
					m_rs(0xe, 0);
					m_rs(0x2f, rd32(zb));
				} else {
					m_rs(0x1b, 0);
					m_rs(0xe, 1);
					m_rs(0x2f,
					     rd32(FFXI_SCENE_ZBIAS_OPAQUE));
				}
			}
			int32_t t = (int16_t)rd16(esi + 0x24);

			if ((uint32_t)t != rd32(mgr + 0x39120)) {
				wr32(mgr + 0x39120, (uint32_t)t);
				m_rs(0x16, t ? 1 : rd32(mgr + 0x390fc) ? 2 : 3);
			}
			uint32_t to = rd32(esi + 4);

			touch();
			g_sim.tex[0] = to ? (rd32(to + 0x40) ?
						     rd32(to + 0x40) :
						     rd32(to + 0x44)) :
					    0;
			uint32_t vb = rd32(esi + 0x28);

			if (!vb)
				continue;
			touch();
			g_sim.stream = vb;
			g_sim.stride = rd32(ebx + 0x24);
			m_dp(rd32(ebx + 0x2c), 0, rd32(esi + 0x18));
			wr32(mgr + 0x39430, rd32(mgr + 0x39430) + 1);
			if (g_bug != BUG_COUNTER)
				wr32(mgr + 0x3942c,
				     rd32(mgr + 0x3942c) + rd32(esi + 0x18));
		}
	}
}

/* the synthetic map */
enum { NINST = 20 };
static uint32_t g_inst_model[NINST];
static uint8_t g_inst_moving[NINST];

static uint32_t model_at(int i)
{
	return MODELS + 0x100 * (uint32_t)i;
}
static uint32_t inst_at(int i)
{
	return INSTS + 0x200 * (uint32_t)i;
}

static void world_of(uint32_t at, float k)
{
	for (int r = 0; r < 4; ++r)
		for (int c = 0; c < 4; ++c)
			wrf32(at + 4 * (uint32_t)(4 * r + c),
			      r == c ? 1.0f + 0.01f * k :
				       0.1f * k * (float)(r + 2 * c) - 0.3f);
}

/*
 * a model: kind, primitive, stride, groups of submeshes; sub(blend, two-sided,
 * texture object, vb, primitives)
 */
static uint32_t g_sub_at = SUBS, g_group_at = GROUPS;
static void make_model(int i, uint32_t kind, uint32_t prim, uint32_t ngroups,
		       const uint32_t *nsubs, const uint32_t (*subs)[5])
{
	uint32_t m = model_at(i);

	wr32(m + 0x1c, kind);
	wr32(m + 0x24, 36);
	wr32(m + 0x2c, prim);
	wr32(m + 0x44, ngroups);
	wr32(m + 0x60, g_group_at);
	wr32(m + 0x68, 0);
	for (uint32_t gi = 0, si = 0; gi < ngroups; ++gi) {
		wr32(g_group_at, nsubs[gi]);
		wr32(g_group_at + 4, g_sub_at);
		g_group_at += 0x24;
		for (uint32_t k = 0; k < nsubs[gi];
		     ++k, ++si, g_sub_at += 0xc0) {
			wr16(g_sub_at + 0x20, (uint16_t)subs[si][0]);
			wr16(g_sub_at + 0x24, (uint16_t)subs[si][1]);
			wr32(g_sub_at + 4, subs[si][2]);
			wr32(g_sub_at + 0x28, subs[si][3]);
			wr32(g_sub_at + 0x18, subs[si][4]);
		}
	}
}

/*
 * an instance: model, environment, normalize, mirrored, mode, four handles,
 * moving
 */
static void make_inst(int i, int model, uint32_t env, uint8_t nz, int16_t mir,
		      int16_t mode, const uint32_t h[4], int moving)
{
	uint32_t a = inst_at(i);

	world_of(a + 0x40, (float)(i + 1));
	wr8(a + 0xe, nz);
	wr16(a + 0xd4, (uint16_t)mir);
	wr16(a + 0xd6, (uint16_t)mode);
	wr32(a + 0xe0, env);
	for (int k = 0; k < 4; ++k)
		wr32(a + 0xe4 + 4 * (uint32_t)k, h[k]);
	g_inst_model[i] = model_at(model);
	g_inst_moving[i] = (uint8_t)moving;
}

static void make_world(void)
{
	memset(rt_guest_base, 0, MEM);
	g_sub_at = SUBS;
	g_group_at = GROUPS;
	wr32(FFXI_SCENE_DEV, DEV);
	wr32(FFXI_SCENE_ZBIAS_BLEND, 2);
	wr32(FFXI_SCENE_ZBIAS_OPAQUE, 1);
	/*
	 * the map: its caches as the walk's start leaves them (KO_BgDraw
	 * f_1017cae0 at 1017d6d0: counters 0, env -1)
	 */
	wr32(MGR + 0x39138, 0xffffffffu);
	wr32(MGR + 0x39110, 0xffffffffu);
	wr32(MGR + 0x39114, 0xffffffffu);
	wr32(MGR + 0x39118, 0xffffffffu);
	wr32(MGR + 0x390fc, 0xffffffffu);
	wr32(MGR + 0x39120, 0xffffffffu);
	/* (the vertex shader's path last: the environment set again) */
	wr32(MGR + 0x39134, 1);
	wr32(MGR + 0x3949c, 1); /* (SetPixelShader(0) before each) */
	wr32(MGR + 0x394a8, 0);
	wr32(MGR + 0x394ac, 1);
	for (uint32_t k = 0; k < 4; ++k)
		wr32(MGR + 0x394b0 + 4 * k, 2 + k);
	/* the default sun and second */
	put_light(MGR + 0x39180, 3, 0.6f, 0.6f, 0.6f, 0.0f, -1.0f, 0.0f, 0.0f,
		  0.0f);
	put_light(MGR + 0x391e8, 3, 0.1f, 0.1f, 0.2f, 0.0f, 1.0f, 0.0f, 0.0f,
		  0.0f);
	wr32(MGR + 0x39250, 0xff303030u);
	wr32(MGR + 0x39254, 0xff112233u);
	wrf32(MGR + 0x39258, 300.0f);
	wrf32(MGR + 0x3925c, 30.0f);
	wr32(MGR + 0x38e1c, 0);
	/*
	 * light entries: 1 a lamp, 2 a lamp bright (no factor), 3 a 'c' light,
	 * 4 empty, 5 type 0, 6 a refused range, 7 range 0, 8 a directional one
	 * without a direction
	 */
	static const char tags[9] = { 0, 'p', 'p', 'c', 0, 'p', 'p', 'p', 'p' };

	for (uint32_t h = 1; h <= 8; ++h) {
		uint32_t e = POOL + 0x80 * h, l = e + 8;

		wr32(LIST + 4 + 0x4c * (h - 1), h == 4 ? 0 : e);
		wr8(e, (uint8_t)tags[h]);
		switch (h) {
		case 1:
			put_light(l, 1, 0.5f, 0.4f, 0.3f, 10.0f, -2.0f, 5.0f,
				  12.0f, 0.02f);
			break;
		case 2:
			put_light(l, 1, 0.9f, 0.85f, 0.7f, -4.0f, -1.0f, 2.0f,
				  8.0f, 0.05f);
			break;
		case 3:
			put_light(l, 1, 0.3f, 0.3f, 0.3f, 1.0f, 1.0f, 1.0f,
				  5.0f, 0.1f);
			break;
		case 5:
			put_light(l, 0, 0.3f, 0.3f, 0.3f, 1.0f, 1.0f, 1.0f,
				  5.0f, 0.1f);
			break;
		case 6:
			put_light(l, 1, 0.3f, 0.2f, 0.1f, 1.0f, 2.0f, 3.0f,
				  -1.0f, 0.1f);
			break;
		case 7:
			put_light(l, 1, 0.2f, 0.3f, 0.4f, 3.0f, 2.0f, 1.0f,
				  0.0f, 0.0f);
			break;
		case 8:
			put_light(l, 3, 0.2f, 0.3f, 0.4f, 0.0f, 0.0f, 0.0f,
				  0.0f, 0.0f);
			break;
		}
	}
	wr32(TEXO + 0x40, TEX0);
	wr32(TEXO + 0x100 + 0x40, 0);
	wr32(TEXO + 0x100 + 0x44, TEX0 + 1);
	wr32(TEXO + 0x200 + 0x40, TEX0 + 2);
	/* the moving sub-map's product on the walk's stack */
	world_of(STACK + 0x114, 7.5f);
	wr32(STACK + 0x1d8, LIST);
	const uint32_t A = TEXO, B = TEXO + 0x100, C = TEXO + 0x200;
	/*
	 * models: 0 a list of two groups (opaque, blended, two-sided, no
	 * buffer, no texture), 1 a strip (one of no primitives, one +0x44
	 * textured), 2 no groups, 3 a group of no submeshes, 4 morphing, 5
	 * bump, 6 animated
	 */
	{
		const uint32_t n[2] = { 3, 3 };
		const uint32_t s[6][5] = {
			{ 0, 0, A, VB0, 10 },	 { 1, 0, B, VB0 + 1, 4 },
			{ 1, 1, A, VB0 + 2, 6 }, { 0, 1, C, 0, 9 },
			{ 0, 0, 0, VB0 + 3, 2 }, { 0, 0, A, VB0, 3 }
		};
		make_model(0, 0, 4, 2, n, s);
	}
	{
		const uint32_t n[1] = { 3 };
		const uint32_t s[3][5] = { { 0, 1, B, VB0 + 4, 0 },
					   { 1, 1, B, VB0 + 5, 7 },
					   { 0, 1, C, VB0 + 6, 5 } };
		make_model(1, 1, 5, 1, n, s);
	}
	make_model(2, 0, 4, 0, NULL, NULL);
	{
		const uint32_t n[2] = { 0, 1 };
		const uint32_t s[1][5] = { { 0, 0, A, VB0 + 7, 1 } };

		make_model(3, 0, 4, 2, n, s);
	}
	{
		const uint32_t n[1] = { 1 };
		const uint32_t s[1][5] = { { 0, 0, A, VB0, 1 } };

		make_model(4, 2, 4, 1, n, s);
		make_model(5, 3, 4, 1, n, s);
		make_model(6, 0, 4, 1, n, s);
		wr32(model_at(6) + 0x68, 1);
	}
	/* the instances, in the walk's order */
	static const uint32_t H[][4] = { { 1, 0, 0, 0 }, { 1, 2, 0, 0 },
					 { 1, 2, 3, 4 }, { 0, 2, 5, 6 },
					 { 7, 8, 7, 0 }, { 0, 0, 0, 0 },
					 { 2, 1, 0, 0 } };
	make_inst(0, 0, ENV_A, 0, 0, 0, H[0], 0);
	/* same environment, mirrored, alpha test */
	make_inst(1, 1, ENV_A, 1, 1, 1, H[1], 0);
	/* a new one, clamped, moving */
	make_inst(2, 0, ENV_B, 1, 0, 2, H[2], 1);
	make_inst(3, 4, ENV_B, 0, 0, 0, H[0], 0); /* morphing: the game's */
	/* no environment, a mode the game sets nothing for */
	make_inst(4, 0, 0, 0, 1, 3, H[3], 0);
	/* range 0, a directional light of no direction */
	make_inst(5, 1, 0, 0, -1, 1, H[4], 0);
	make_inst(6, 2, ENV_A, 0, 0, 0, H[5], 0); /* no groups */
	make_inst(7, 3, ENV_A, 1, 0, 0, H[6], 0); /* a group of no submeshes */
	make_inst(8, 6, ENV_A, 0, 0, 0, H[6], 0); /* animated: the game's */
	make_inst(9, 0, ENV_B, 0, 1, 0, H[1], 0);
	make_inst(10, 5, ENV_A, 0, 0, 0, H[1], 0); /* bump: the game's */
	make_inst(11, 1, ENV_A, 0, 0, 2, H[5], 1);
	for (int i = 12; i < NINST; ++i)
		make_inst(i, i & 1, (i % 3) ? ENV_A : ENV_B, (uint8_t)(i & 1),
			  (int16_t)((i >> 1) & 1), (int16_t)(i % 3), H[i % 7],
			  i % 5 == 0);
	/*
	 * (two strips in a row, the second mirrored: its first submesh
	 * two-sided as the cache was left, after the mirror's change has reset
	 * it)
	 */
	make_inst(14, 1, ENV_A, 0, 0, 0, H[0], 0);
	make_inst(15, 1, ENV_A, 0, 1, 0, H[0], 0);
}

/* the two ways */
static Guest g_g;
static int pick(int i, uint32_t *got)
{
	uint32_t inst = inst_at(i);

	g_cur_model = g_inst_model[i];
	memset(&g_g, 0, sizeof(g_g));
	g_g.ecx = inst;
	g_g.ebp = MGR;
	g_g.esp = STACK;
	wr32(STACK + 0x1dc, inst);
	wr32(STACK + 0x1e0, g_inst_moving[i]);
	*got = gxworld_pick(&g_g, g_inst_model[i]);
	return *got == 0;
}

/*
 * each instance: the body's (or the model's where it is left), every frame's
 * instances in order
 */
static uint32_t g_taken, g_left;
static void run_body(int from, int to)
{
	g_way = 0;
	for (int i = from; i < to; ++i) {
		uint32_t got;

		if (pick(i, &got))
			++g_taken;
		else {
			++g_left;
			check(got == g_inst_model[i],
			      "a left instance's model given back");
			uint32_t kind = rd32(got + 0x1c);

			if (kind <= 1 && !rd32(got + 0x68))
				/* (paused, or the double draw: the game's) */
				model_b0f0(MGR, inst_at(i), got, LIST, STACK);
		}
	}
}
static void run_model(int from, int to)
{
	g_way = 1;
	for (int i = from; i < to; ++i) {
		uint32_t m = g_inst_model[i];

		wr32(STACK + 0x1dc, inst_at(i));
		wr32(STACK + 0x1e0, g_inst_moving[i]);
		if (rd32(m + 0x1c) <= 1 && !rd32(m + 0x68))
			model_b0f0(MGR, inst_at(i), m, LIST, STACK);
	}
}

static uint8_t *g_mem[2];
static struct Sim g_end[2];
static uint32_t g_end_calls[2];

/*
 * both ways from the same start; 1 when every draw, the end's state and guest
 * memory (but the heap) are the same
 */
static int both_ways(const char *label, int windowed, int bug, char *first,
		     size_t nfirst)
{
	first[0] = 0;
	/* (a frame of its own: the windowed factor asked again) */
	gxworld_frame();
	g_windowed = (uint32_t)windowed;
	make_world();
	struct Sim s0;

	memset(&s0, 0, sizeof(s0));
	/* (a start the game leaves) */
	s0.rs[22] = 3;
	s0.tex[0] = 0x9999;
	s0.light[0][0] = 3;
	s0.lighten[0] = 1;
	g_sim = s0;
	g_nrec[0] = g_nrec[1] = 0;
	uint8_t *start = (uint8_t *)malloc(MEM);

	memcpy(start, rt_guest_base, MEM);
	g_bug = BUG_NONE;
	g_calls = 0;
	run_body(0, NINST);
	g_end[0] = g_sim;
	g_end_calls[0] = g_calls;
	memcpy(g_mem[0], rt_guest_base, MEM);
	memcpy(rt_guest_base, start, MEM);
	g_sim = s0;
	g_bug = bug;
	g_calls = 0;
	run_model(0, NINST);
	g_end[1] = g_sim;
	g_end_calls[1] = g_calls;
	memcpy(g_mem[1], rt_guest_base, MEM);
	g_bug = BUG_NONE;
	free(start);
	char d[200];

	if (g_nrec[0] != g_nrec[1])
		snprintf(first, nfirst, "%s: draws %d, the model's %d", label,
			 g_nrec[0], g_nrec[1]);
	for (int i = 0; !first[0] && i < g_nrec[0]; ++i) {
		const struct RecDraw *a = &g_rec[0][i], *b = &g_rec[1][i];

		if (a->prim != b->prim || a->start != b->start ||
		    a->count != b->count)
			snprintf(first, nfirst, "%s: draw %d's arguments",
				 label, i);
		else if (d3d8_state_diff(&a->st, &b->st, d, sizeof(d)))
			snprintf(first, nfirst, "%s: draw %d's state: %s",
				 label, i, d);
	}
	if (!first[0] && d3d8_state_diff(&g_end[0], &g_end[1], d, sizeof(d)))
		snprintf(first, nfirst, "%s: the end's state: %s", label, d);
	if (!first[0] && g_end_calls[0] != g_end_calls[1])
		snprintf(first, nfirst, "%s: device calls %u, the model's %u",
			 label, g_end_calls[0], g_end_calls[1]);
	for (uint32_t a = 0; !first[0] && a < HEAP; ++a)
		if (g_mem[0][a] != g_mem[1][a])
			snprintf(first, nfirst,
				 "%s: guest memory at %05x: %02x/%02x", label,
				 a, g_mem[0][a], g_mem[1][a]);
	return !first[0];
}

static void setup(const char *world, const char *dry)
{
	setenv("FFXI_GX_WORLD", world, 1);
	setenv("FFXI_GX_WORLD_DRY", dry, 1);
	setenv("FFXI_GX_WORLD_LOG", "1", 1);
	gxworld_setup();
}

static long log_num(const char *key)
{
	const char *p = strstr(g_log, key);

	return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

static void test_body(void)
{
	char first[400];

	setup("1", "0");
	check(gxworld_on(), "armed by FFXI_GX_WORLD=1");
	for (int w = 0; w < 2; ++w) {
		g_double = 0;
		g_double_asked = 0;
		wr32(DEV + 0x828, 0);
		g_taken = g_left = 0;
		int ok = both_ways(w ? "windowed" : "not windowed", w, BUG_NONE,
				   first, sizeof(first));
		if (!ok)
			printf("  %s\n", first);
		check(ok, w ? "the body as the model, windowed" :
			      "the body as the model, not windowed");
		check(g_taken == NINST - 3 && g_left == 3,
		      "every instance but the morphing, bump-mapped and animated one taken");
		check(g_nrec[0] > 40, "draws made");
		check(g_double_asked == 0,
		      "f_1000ca00 not asked without +0x828");
	}
	/*
	 * windowed with a channel's factor 0 (the game's gamma ramp word 0):
	 * f_1000be50 still scales (the flag is its gate, not the factor), that
	 * channel 0
	 */
	{
		float wf0 = WF[0];

		WF[0] = 0.0f;
		int ok = both_ways("windowed, red's factor 0", 1, BUG_NONE,
				   first, sizeof(first));
		if (!ok)
			printf("  %s\n", first);
		check(ok,
		      "the body as the model, windowed with a channel's factor 0 (that channel 0)");
		WF[0] = wf0;
	}
	/*
	 * the game's loops are safepoints: the body's too (live), as many back
	 * edges' worth
	 */
	{
		rt_lock_contended = 1;
		g_safepoints = 0;
		int ok = 1;

		for (int k = 0; k < 4; ++k)
			ok &= both_ways("contended", k & 1, BUG_NONE, first,
					sizeof(first));
		uint32_t body_sp = g_safepoints;

		rt_lock_contended = 0;
		if (!ok)
			printf("  %s\n", first);
		check(ok && body_sp > 0,
		      "the body's loops yield while another thread waits (safepoints), the same as the model");
		printf("  safepoints while contended: %u\n", body_sp);
	}
	check(g_host_site == ((uint64_t)FFXI_SCENE_ZONE_DRAW << 32 |
			      FFXI_HOOK_LOD_PICK),
	      "the host draws' site (FFXI_GPU_TIMES) set: the hook in DrawBGModel, DrawBGModel up");
	/*
	 * the double draw: +0x828 set, f_1000ca00 asked; one draw: walked; two:
	 * the game's
	 */
	gxworld_frame();
	g_double = 0;
	g_double_asked = 0;
	make_world();
	wr8(DEV + 0x828, 1);
	g_taken = g_left = 0;
	g_sim = (struct Sim){ 0 };
	g_nrec[0] = 0;
	run_body(0, 3);
	check(g_taken == 3 && g_double_asked == 3,
	      "+0x828 with one draw: asked, walked");
	g_double = 1;
	g_taken = g_left = 0;
	run_body(3, 6);
	check(g_taken == 0 && g_left == 3, "+0x828 with two draws: the game's");
	g_double = 0;
	/* the mutations: each found by the comparison */
	for (int b = 1; b < BUG_COUNT; ++b) {
		int found = !both_ways(BUG_NAME[b], b == BUG_FACTOR, b, first,
				       sizeof(first));
		char what[96];

		snprintf(what, sizeof(what),
			 "a mutation of the model found by the comparison: %s",
			 BUG_NAME[b]);
		check(found, what);
	}
}

/*
 * bit 1: the body asks the hoist before each submesh's draw (placement: after
 * the submesh's state sets, in the draw's place); a hit it takes is a draw made
 * (the device's state at it as the model's draw's, the guest's counters written
 * as ever, no d3d8_host_draw), a refusal the draw as before; the dry check's
 * body does not ask
 */
static void test_hoist_hook(void)
{
	char first[400];

	setup("1", "0");
	for (int mode = 0; mode < 2; ++mode) {
		g_z4_mode = mode;
		g_z4_calls = 0;
		const uint32_t hd0 = g_host_draws;

		g_double = 0;
		g_double_asked = 0;
		wr32(DEV + 0x828, 0);
		g_taken = g_left = 0;
		int ok = both_ways(mode ? "hoist drawing" : "hoist refusing", 1,
				   BUG_NONE, first, sizeof(first));
		if (!ok)
			printf("  %s\n", first);
		check(ok,
		      mode ? "the hoist drawing every submesh: the body's draws, end and guest memory as the model's" :
			     "the hoist refusing every submesh: as without it");
		check(g_z4_calls == (uint32_t)g_nrec[0],
		      mode ? "the hook asked once a draw, each drawn (no d3d8_host_draw)" :
			     "the hook asked once a draw, each then drawn by d3d8_host_draw");
		check(mode ? g_host_draws == hd0 :
			     g_host_draws - hd0 == (uint32_t)g_nrec[0],
		      "d3d8_host_draw called only for a refused draw");
	}
	g_z4_mode = 0;
}

/*
 * the body finds the model's record once an instance (made at the first sight:
 * the groups' submeshes counted, MEM2's floor passed on), asks the way's hook
 * for each submesh with the running index of the loop (every submesh counted, a
 * culled or bufferless one too), and the hook's answer is the hoist's: a hit is
 * a draw made, a refusal the whole path's draw; with the ways off, the S-key's
 * hook
 */
static void test_ways_hook(void)
{
	char first[400];

	setup("1", "0");
	g_ways_on = 1;
	for (int mode = 0; mode < 2; ++mode) {
		g_way_mode = mode;
		g_way_calls = 0;
		g_z4_calls = 0;
		g_way_nomodel = 0;
		g_model_finds = 0;
		g_model_made = 0;
		g_model_makes_asked = 0;
		zp_models_init(&g_zm, 1u << 20);
		const uint32_t hd0 = g_host_draws;

		g_double = 0;
		g_double_asked = 0;
		wr32(DEV + 0x828, 0);
		g_taken = g_left = 0;
		int ok = both_ways(mode ? "ways hitting" : "ways missing", 1,
				   BUG_NONE, first, sizeof(first));
		if (!ok)
			printf("  %s\n", first);
		check(ok,
		      mode ? "the ways' hook drawing every submesh: the body's draws, end and guest memory as the model's" :
			     "the ways' hook refusing every submesh: as without it");
		printf("  ways: %u asked, %u S-key, %u of %d without a model, %u models made\n",
		       g_way_calls, g_z4_calls, g_way_nomodel, g_nrec[0],
		       g_model_made);
		check(g_way_calls == (uint32_t)g_nrec[0] && g_z4_calls == 0,
		      "the way's hook is asked once a draw, the S-key's never");
		check(g_way_nomodel == 0 && g_model_made >= 1,
		      "every submesh had a model record");
		check(mode ? g_host_draws == hd0 :
			     g_host_draws - hd0 == (uint32_t)g_nrec[0],
		      "d3d8_host_draw called only for a refused draw");
		/*
		 * the running index: from 0 and by one for each submesh of an
		 * instance, the model's count its bound
		 */
		uint32_t bad = 0;

		for (uint32_t i = 0; i < g_way_calls && i < 4096; ++i) {
			bad += g_way_k[i] >= g_way_nsub[i];
			/*
			 * (an instance's index only rises; a new instance
			 * starts at 0)
			 */
			if (i && g_way_k[i] != 0 &&
			    g_way_k[i] <= g_way_k[i - 1])
				++bad;
		}
		check(bad == 0,
		      "the running index rises within an instance and stays under the model's count");
	}
	/*
	 * MEM2 under its floor: no model record is made, and the draws are the
	 * whole path's (the hook is asked with none)
	 */
	{
		g_way_mode = 1;
		g_way_calls = 0;
		g_way_nomodel = 0;
		g_model_made = 0;
		zp_models_init(&g_zm, 1u << 20);
		g_probe_kb = 100;
		gxroom_probe = probe_kb;
		const uint32_t hd0 = g_host_draws;

		g_taken = g_left = 0;
		int ok = both_ways("ways under the floor", 1, BUG_NONE, first,
				   sizeof(first));
		gxroom_probe = NULL;
		check(ok,
		      "under MEM2's floor the body is as the model's (the whole path draws)");
		check(g_model_made == 0 && g_low &&
			      g_way_nomodel == g_way_calls &&
			      g_host_draws - hd0 == g_way_calls,
		      "under the floor no model record is made, every submesh asked with none and drawn by d3d8_host_draw");
	}
	/*
	 * (the review) a model at the same address with the same groups array
	 * and count, a group's submesh count moved (another model there: a zone
	 * change): the instance after the one that counted it makes the record
	 * again with the new count, so no submesh is asked past the record's
	 * count (d3d8.c refuses those: for as long as the record lived, before)
	 */
	{
		g_way_mode = 1;
		zp_models_init(&g_zm, 1u << 20);
		gxworld_frame();
		make_world();
		g_sim.rs[22] = 3;
		g_sim.tex[0] = 0x9999;
		g_sim.light[0][0] = 3;
		g_sim.lighten[0] = 1;
		g_taken = g_left = 0;
		run_body(0, 1); /* (model 0: two groups of three submeshes) */
		const struct ZpModel *m0 =
			zp_model_find(&g_zm, model_at(0), GROUPS, 2);
		const uint32_t n0 = m0 ? m0->nsub : 0;
		/*
		 * (its first group's count 3 -> 4, the array and the groups'
		 * count the same)
		 */
		wr32(GROUPS, 4);
		run_body(0, 1); /* (counted: 7) */
		g_way_calls = 0;
		run_body(0, 1);
		uint32_t past = 0, top = 0;

		for (uint32_t i = 0; i < g_way_calls && i < 4096; ++i) {
			past += g_way_k[i] >= g_way_nsub[i];
			top = g_way_k[i] > top ? g_way_k[i] : top;
		}
		const struct ZpModel *m1 =
			zp_model_find(&g_zm, model_at(0), GROUPS, 2);
		check(n0 == 6 && m1 && m1->nsub == 7 && past == 0 && top == 6 &&
			      g_taken == 3,
		      "a group's count moved under the same groups: the record made again with the new count (6 -> 7), no submesh asked past it");
		printf("  ways: a group's count moved: the record's count %u -> %u, %u asked past it, the last index %u\n",
		       n0, m1 ? m1->nsub : 0, past, top);
	}
	g_ways_on = 0;
	g_way_mode = 0;
}

/*
 * the body's trims with the runtime on (the zpkt lever at 2): the sun of each
 * submesh held where the device holds it (the store, which would change
 * nothing, left out: the same draws, states, end and guest memory as the
 * model's, the stores held counted as the model's calls), and zonecull's box
 * kept by the submesh
 */
static void test_trims(void)
{
	char first[400];

	setup("1", "0");
	g_ways_on = 1;
	g_way_mode = 1;
	g_pkt_mode = 2;
	g_light_held = 0;
	zp_models_init(&g_zm, 1u << 20);
	g_double = 0;
	g_double_asked = 0;
	wr32(DEV + 0x828, 0);
	g_taken = g_left = 0;
	int ok = both_ways("the runtime's trims", 1, BUG_NONE, first,
			   sizeof(first));
	if (!ok)
		printf("  %s\n", first);
	check(ok,
	      "the runtime's trims: the body's draws, states, end and guest memory as the model's");
	check(g_light_held > 0,
	      "the runtime's trims: the sun's store held where the device holds it");
	printf("  trims: the sun held %u times\n", g_light_held);
	g_pkt_mode = 0;
	g_ways_on = 0;
	g_way_mode = 0;
}

static void test_dry(void)
{
	char first[400];

	g_log[0] = 0;
	setup("0", "1");
	check(gxworld_on(), "armed by FFXI_GX_WORLD_DRY=1");
	uint32_t frame_allocs = 0;
	/* (the dry check's body never yields: its writes are put back) */
	rt_lock_contended = 1;
	g_safepoints = 0;
	for (int b = 0; b < BUG_COUNT; ++b) {
		g_windowed = b == BUG_FACTOR || b == 0;
		gxworld_frame();
		make_world();
		g_sim = (struct Sim){ 0 };
		g_nrec[0] = g_nrec[1] = 0;
		g_sim.rs[22] = 3;
		g_log[0] = 0;
		g_bug = b;
		g_taken = g_left = 0;
		uint32_t draws0 = g_host_draws, allocs0 = g_allocs;

		g_way = 1;
		for (int i = 0; i < NINST; ++i) {
			uint32_t got;
			int taken = pick(i, &got);

			check(!taken && got == g_inst_model[i],
			      "the dry check leaves every instance to the game");
			if (rd32(got + 0x1c) <= 1 && !rd32(got + 0x68))
				/* (the game's body after the hook) */
				model_b0f0(MGR, inst_at(i), got, LIST, STACK);
		}
		g_now += 3000000000ull;
		gxworld_frame();
		if (b > 0)
			/* (after the first frame: the buffers made, kept) */
			frame_allocs += g_allocs - allocs0;
		g_bug = BUG_NONE;
		check(g_host_draws == draws0,
		      "the dry check draws nothing of its own");
		long bodies = log_num("bodies compared "),
		     bad = log_num("different "),
		     ends = log_num("ends compared ");
		if (b == BUG_NONE) {
			if (bad != 0)
				printf("  %s\n", g_log);
			check(bodies == NINST - 3 && bad == 0,
			      "the dry check against the model: different 0");
			check(ends == NINST - 4,
			      "each end compared at the next pick (the last at the frame's end: not)");
		} else {
			snprintf(
				first, sizeof(first),
				"the dry check finds a mutation of the model: %s",
				BUG_NAME[b]);
			check(bad > 0, first);
		}
	}
	rt_lock_contended = 0;
	check(g_safepoints == 0, "the dry check's body does not yield");
	printf("  the dry check's allocations after its first frame: %u\n",
	       frame_allocs);
	check(frame_allocs == 0,
	      "the dry check allocates nothing an instance once its buffers are made");
	/* (FFXI_GX_WORLD_DRY still 1: armed again for nothing more) */
	gxworld_setup();
}

static void test_lever(void)
{
	char first[400];

	setenv("FFXI_GX_WORLD_DRY", "0", 1);
	setup("1", "0");
	check(gxworld_pause(1) == 0 && gxworld_paused(), "the lever pauses it");
	make_world();
	g_sim = (struct Sim){ 0 };
	g_taken = g_left = 0;
	run_body(0, 6);
	check(g_taken == 0 && g_left == 6, "paused: every instance the game's");
	check(gxworld_pause(0) == 0 && !gxworld_paused(), "and back");
	/*
	 * paused halfway through the walk, then back: the same as the model all
	 * the way (the caches are the game's)
	 */
	g_windowed = 1;
	gxworld_frame();
	make_world();
	struct Sim s0 = { 0 };

	g_sim = s0;
	g_nrec[0] = g_nrec[1] = 0;
	g_calls = 0;
	uint8_t *start = (uint8_t *)malloc(MEM);

	memcpy(start, rt_guest_base, MEM);
	run_body(0, 7);
	gxworld_pause(1);
	run_body(7, 13);
	gxworld_pause(0);
	run_body(13, NINST);
	struct Sim e0 = g_sim;

	memcpy(g_mem[0], rt_guest_base, MEM);
	memcpy(rt_guest_base, start, MEM);
	free(start);
	g_sim = s0;
	run_model(0, NINST);
	int same = !d3d8_state_diff(&e0, &g_sim, first, sizeof(first)) &&
		   !memcmp(g_mem[0], rt_guest_base, HEAP) &&
		   g_nrec[0] == g_nrec[1];
	for (int i = 0; same && i < g_nrec[0]; ++i)
		same = !d3d8_state_diff(&g_rec[0][i].st, &g_rec[1][i].st, first,
					sizeof(first));
	check(same,
	      "paused for part of the walk: the same draws, end and guest memory as the model's");
	gxworld_setup();
	setenv("FFXI_GX_WORLD", "0", 1);
	gxworld_setup();
	check(!gxworld_on() && gxworld_pause(1) < 0,
	      "off by default: not armed, no lever");
}

/* zonecull */
static uint32_t g_rng = 12345;
static float frand(void)
{
	return (float)((g_rng = g_rng * 1664525u + 1013904223u) >> 8) *
	       (1.0f / 16777216.0f);
}

static void xf4(const float *p, const float *m, float *q)
{
	for (int k = 0; k < 4; ++k)
		q[k] = p[0] * m[k] + p[1] * m[4 + k] + p[2] * m[8 + k] +
		       p[3] * m[12 + k];
}
/*
 * a picture of the recorded draws: the triangles between each buffer's points
 * (the box's corners and centre) sampled, projected by the draw's world, the
 * view and the projection; a sample inside the clip volume paints its pixel (96
 * x 96) with the draw's identity (its buffer, primitives and world), in draw
 * order
 */
enum { PICW = 96 };
static uint32_t g_pic_draws;
static void picture(const struct RecDraw *rec, int n, uint32_t *pic)
{
	memset(pic, 0, sizeof(uint32_t) * PICW * PICW);
	g_pic_draws = 0;
	float vm[16], pm[16];

	memcpy(vm, g_view, 64);
	memcpy(pm, g_proj, 64);
	for (int d = 0; d < n; ++d) {
		const struct RecDraw *r = &rec[d];

		if (r->st.stream < VB0 || r->st.stream >= VB0 + 8)
			continue;
		++g_pic_draws;
		const float (*v)[3] = g_vtx[r->st.stream - VB0];
		float wm[16];

		memcpy(wm, r->st.world, 64);
		uint32_t id = 2166136261u ^ r->st.stream ^ r->count << 16;

		for (int k = 0; k < 16; ++k)
			id = (id ^ r->st.world[k]) * 16777619u;
		for (int t = 0; t < 12; ++t) {
			static const int T[12][3] = {
				{ 0, 1, 2 }, { 1, 2, 3 }, { 4, 5, 6 },
				{ 5, 6, 7 }, { 0, 1, 4 }, { 1, 4, 5 },
				{ 2, 3, 6 }, { 3, 6, 7 }, { 0, 2, 4 },
				{ 2, 4, 6 }, { 1, 3, 5 }, { 3, 5, 7 }
			};
			for (int i = 0; i <= 20; ++i)
				for (int j = 0; i + j <= 20; ++j) {
					float a = (float)i / 20,
					      b = (float)j / 20;
					float c = 1 - a - b;
					float p[4] = { 0, 0, 0, 1 }, q[4];
					float w1[4], w2[4];

					for (int k = 0; k < 3; ++k)
						p[k] = a * v[T[t][0]][k] +
						       b * v[T[t][1]][k] +
						       c * v[T[t][2]][k];
					xf4(p, wm, w1);
					xf4(w1, vm, w2);
					xf4(w2, pm, q);
					if (q[3] > 0 && q[0] >= -q[3] &&
					    q[0] <= q[3] && q[1] >= -q[3] &&
					    q[1] <= q[3] && q[2] >= 0 &&
					    q[2] <= q[3]) {
						int px = (int)((q[0] / q[3] *
									0.5f +
								0.5f) * (PICW -
									 1) +
							       0.5f);
						int py = (int)((q[1] / q[3] *
									0.5f +
								0.5f) * (PICW -
									 1) +
							       0.5f);
						pic[py * PICW + px] = id | 1u;
					}
				}
		}
	}
}

static long log_after(const char *key)
{
	const char *p = strstr(g_log, key);

	return p ? strtol(p + strlen(key), NULL, 10) : -1;
}

/* a moving instance's world: the identity, x and y moved by i */
static float cell(int i, int r, int c)
{
	if (r == c)
		return 1.0f;
	if (r == 3 && c < 2)
		return 2.0f * (float)((i * (c + 3)) % 5 - 2);
	return 0.0f;
}

static void test_cull(void)
{
	static uint32_t pa[PICW * PICW], pb[PICW * PICW], pc[PICW * PICW],
		pd[PICW * PICW];
	long trims_same = 0, trims_kept = 0;

	memset(g_view, 0, sizeof(g_view));
	memset(g_proj, 0, sizeof(g_proj));
	const float vw[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	const float pr[16] = { 1.2f, 0, 0,     0, 0, 1.6f, 0,	   0,
			       0,    0, 1.01f, 1, 0, 0,	   -1.01f, 0 };
	memcpy(g_view, vw, 64);
	memcpy(g_proj, pr, 64);
	long outside = 0, culled_draws = 0, drawn = 0, lie_differs = 0,
	     same_pics = 0, boxed_all = 0;
	const int TRIALS = 24;

	for (int trial = 0; trial < TRIALS; ++trial) {
		float cx = (frand() - 0.5f) * 10, cy = (frand() - 0.5f) * 10,
		      cz = 20 + frand() * 20;
		if (trial & 1)
			/*
			 * (odd trials: boxes about the near plane, behind the
			 * eye, and past the far one at 101)
			 */
			cz = 50 + (frand() - 0.5f) * 120;
		for (int b = 0; b < 8; ++b) {
			float c[3] = { cx + (frand() - 0.5f) * 60,
				       cy + (frand() - 0.5f) * 60,
				       cz + (frand() - 0.5f) * 30 },
			      h[3];
			for (int k = 0; k < 3; ++k)
				h[k] = 0.5f + frand() * 3;
			for (int k = 0; k < 3; ++k)
				g_box[b][k] = c[k] - h[k],
				g_box[b][3 + k] = c[k] + h[k];
			for (int t = 0; t < 8; ++t)
				for (int k = 0; k < 3; ++k)
					g_vtx[b][t][k] =
						((t >> k) & 1) ?
							g_box[b][3 + k] :
							g_box[b][k];
		}
		int ndraw[4] = { 0, 0, 0, 0 };
		long out_log = 0, cul_log = 0;

		g_zone_gen++;
		for (int mode = 0; mode < 4; ++mode) {
			/*
			 * 0 off (counting only), 1 on, 2 on with boxes that lie
			 * (a fifth of their size), 3 on with the runtime's
			 * trims
			 */
			setenv("FFXI_GX_ZONECULL", mode ? "1" : "0", 1);
			g_log[0] = 0;
			setup("1", "0");
			g_have_boxes = 1;
			g_box_scale = mode == 2 ? 0.2f : 1.0f;
			g_ways_on = g_way_mode = mode == 3;
			g_pkt_mode = mode == 3 ? 2 : 0;
			if (mode == 3)
				zp_models_init(&g_zm, 1u << 20);
			make_world();
			for (int i = 0; i <= NINST; ++i) {
				/*
				 * (worlds near the identity, each moved a
				 * little: the pictures have something in them)
				 */
				uint32_t at = i < NINST ? inst_at(i) + 0x40 :
							  STACK + 0x114;
				for (uint32_t k = 0; k < 16; ++k)
					wrf32(at + 4 * k,
					      cell(i, (int)k / 4, (int)k % 4));
			}
			g_windowed = 0;
			g_sim = (struct Sim){ 0 };
			g_nrec[0] = g_nrec[1] = 0;
			run_body(0, NINST);
			g_now += 3000000000ull;
			gxworld_frame();
			if (mode == 3) {
				/*
				 * (a second frame: the boxes kept from the
				 * first, the buffers' lookups not made again)
				 */
				const uint32_t asked = g_zone_vb_asked;

				g_sim = (struct Sim){ 0 };
				g_nrec[0] = g_nrec[1] = 0;
				run_body(0, NINST);
				trims_kept += asked == g_zone_vb_asked;
				g_ways_on = g_way_mode = 0;
				g_pkt_mode = 0;
			}
			picture(g_rec[0], g_nrec[0],
				mode == 0 ? pa :
				mode == 1 ? pb :
				mode == 2 ? pc :
					    pd);
			ndraw[mode] = g_nrec[0];
			if (mode == 0) {
				out_log = log_after("with a box, ");
				boxed_all += log_after("zonecull off: ");
				drawn += g_pic_draws;
				check(log_after("), ") == 0 ||
					      strstr(g_log, "0 culled"),
				      "zonecull off: nothing culled");
			}
			if (mode == 1)
				cul_log = log_after("primitives), ");
		}
		outside += out_log;
		culled_draws += ndraw[0] - ndraw[1];
		check((long)(ndraw[0] - ndraw[1]) == cul_log,
		      "the culled count is the draws that were left out");
		if (!memcmp(pa, pb, sizeof(pa)))
			++same_pics;
		else
			printf("  trial %d: the pictures differ with the cull\n",
			       trial);
		if (memcmp(pa, pc, sizeof(pa)))
			++lie_differs;
		trims_same += !memcmp(pb, pd, sizeof(pb)) &&
			      ndraw[3] == ndraw[1];
	}
	check(trims_same == TRIALS && trims_kept == TRIALS,
	      "zonecull with the runtime's trims: the same draws and pictures, the boxes kept at the second frame");
	printf("  zonecull with the runtime's trims: the same pictures in %ld of %d trials, the boxes kept in %ld\n",
	       trims_same, TRIALS, trims_kept);
	check(same_pics == TRIALS,
	      "zonecull: byte-identical pictures with and without, every trial");
	check(boxed_all > 0 && outside > 0,
	      "boxes known and some outside the frustum");
	check(culled_draws == outside,
	      "every submesh outside is culled and no other");
	check(drawn > culled_draws && culled_draws * 10 > drawn,
	      "and some draws remain, a tenth of them or more culled");
	check(lie_differs > 0,
	      "a mutation (boxes smaller than their vertices) changes a picture: the comparison finds it");
	printf("  zonecull: %ld draws with a box outside of %ld, pictures identical in %ld of %d trials; lying boxes differ in %ld\n",
	       culled_draws, drawn, same_pics, TRIALS, lie_differs);
	/* the lever at run time: off, on, off; off is not armed -> refused */
	setenv("FFXI_GX_ZONECULL", "0", 1);
	setup("1", "0");
	check(gxworld_cull_get() == 0 && gxworld_cull_set(1) == 0 &&
		      gxworld_cull_get() == 1 && gxworld_cull_set(0) == 0 &&
		      gxworld_cull_get() == 0,
	      "the lever zonecull sets and clears");
	setup("1", "1");
	check(gxworld_cull_set(1) < 0, "no cull under the dry check");
	setenv("FFXI_GX_ZONECULL", "0", 1);
	g_have_boxes = 0;
}

/*
 * (FFXI_LODLOG=1) the body's draws by the level of the model drawn: an instance
 * whose near (+0x18), middle (+0x14) or far (+0x10) model it is, or one model
 * in every slot; the back end's processor-lit draws of each counted around its
 * draws
 */
static void test_lod(void)
{
	setenv("FFXI_LODLOG", "1", 1);
	setup("1", "0");
	gxworld_frame();
	make_world();
	g_now += 3000000000ull;
	gxworld_frame(); /* (the count's clock starts) */
	/*
	 * instances 0 and 9: model 0 their near; 1: model 1 its middle, 13 its
	 * far; 2: model 0 in every slot (one model)
	 */
	const uint32_t m0 = model_at(0), m1 = model_at(1), other = model_at(2);

	wr32(inst_at(0) + 0x18, m0);
	wr32(inst_at(0) + 0x14, other);
	wr32(inst_at(0) + 0x10, other);
	wr32(inst_at(9) + 0x18, m0);
	wr32(inst_at(9) + 0x14, other);
	wr32(inst_at(9) + 0x10, other);
	wr32(inst_at(1) + 0x18, other);
	wr32(inst_at(1) + 0x14, m1);
	wr32(inst_at(1) + 0x10, other);
	wr32(inst_at(13) + 0x18, other);
	wr32(inst_at(13) + 0x14, other);
	wr32(inst_at(13) + 0x10, m1);
	wr32(inst_at(2) + 0x18, m0);
	wr32(inst_at(2) + 0x14, m0);
	wr32(inst_at(2) + 0x10, m0);
	g_be_now = &g_be;
	g_cpu_model = m1;
	g_cpu_draws = g_cpu_verts = 0;
	g_log[0] = 0;
	for (int f = 0; f < 2; ++f) {
		run_body(0, 3);
		run_body(9, 10);
		run_body(13, 14);
		g_now += 1500000000ull;
		gxworld_frame();
	}
	g_be_now = NULL;
	g_cpu_model = 0;
	unsetenv("FFXI_LODLOG");
	/*
	 * model 0: 5 draws with a buffer (10 + 4 + 6 + 2 + 3 primitives, a
	 * list: 75 vertices), model 1: 3 (0 + 7 + 5, a strip: 16 vertices), its
	 * draws the processor's
	 */
	const char *p = strstr(g_log, "[gxworld] lod:");

	printf("  %s", p ? p : "(no lod line)\n");
	check(p && strstr(p, "near 10.0 (150 vertices; the processor's 0.0 draws, 0 vertices)") &&
		      strstr(p,
			     "mid 3.0 (16 vertices; the processor's 3.0 draws, 16 vertices)") &&
		      strstr(p,
			     "far 3.0 (16 vertices; the processor's 3.0 draws, 16 vertices)") &&
		      strstr(p,
			     "one model 5.0 (75 vertices; the processor's 0.0 draws, 0 vertices)"),
	      "FFXI_LODLOG: the body's draws a frame by the level drawn, and the processor's of them");
}

/*
 * host/zgx_mem.h: the room rule and the plans by model as host/zonegx.inc uses
 * them (zonegx itself is the Wii's alone). MEM2's room forced into the band
 * between gxroom's floor and zonegx's: zonegx refuses a new plan with no
 * allocation (its instance the old way: body's, exact by construction), takes
 * the block of a plan idle long enough instead, and gives back the idle ones;
 * the cap gives up the least recently drawn, never this frame's
 */
#include "zgx_mem.h"
struct TestPlan {
	struct ZgxPlanHead h;
	uint32_t mine[3];
};
static void test_zgx_mem(void)
{
	char what[200];
	struct ZgxPlans p;

	zgx_plans_init(&p, (uint32_t)sizeof(struct TestPlan), 128u);
	check(p.cap == 80u << 10, "zgx plans: the cap 80 KB by default");
	/* (the steps below their own cap; the cap's own test at the end) */
	p.cap = 1u << 20;
	gxroom_probe = NULL;
	check(zgx_room_ok(64u << 20) && !zgx_room_low(),
	      "zgx room: no arena off the Wii, no limit");
	/*
	 * plans for 40 models (their buckets apart), each found again, the
	 * bytes counted
	 */
	uint32_t want = 0, frame = 1000;

	for (uint32_t i = 0; i < 40; ++i) {
		int why = -1;
		struct ZgxPlanHead *h =
			zgx_plans_make(&p, 0x10000000u + (i << 4), 0x2000u + i,
				       2, 1 + i % 5, frame, &why);
		check(h != NULL && why == ZGXR_N, "zgx plans: made with room");
		want += (uint32_t)sizeof(struct TestPlan) + (1 + i % 5) * 128u;
	}
	check(p.live == 40 &&
		      p.held == want + ZGX_PLAN_BUCKETS *
						(uint32_t)sizeof(void *),
	      "zgx plans: 40 live, their bytes and the table's");
	uint32_t found = 0;

	for (uint32_t i = 0; i < 40; ++i)
		found += zgx_plans_find(&p, 0x10000000u + (i << 4), 0x2000u + i,
					2, frame) != NULL;
	check(found == 40 &&
		      !zgx_plans_find(&p, 0x10000000u, 0x2001u, 2, frame),
	      "zgx plans: each found under its groups, not others");
	/*
	 * the band: gxroom's floor (1024 KB) not reached, zonegx's (1024 + 256)
	 * under
	 */
	g_probe_kb = gxroom_floor_kb() + ZGX_ROOM_KB - 1;
	gxroom_probe = probe_kb;
	check(zgx_floor_kb() == gxroom_floor_kb() + ZGX_ROOM_KB,
	      "zgx room: zonegx's floor gxroom's and 256 KB");
	check(!gxroom_low() && zgx_room_low() && !zgx_room_ok(1),
	      "zgx room: in the band gxroom has room, zonegx none");
	uint32_t a0 = g_allocs;
	int why = -1;
	struct ZgxPlanHead *h =
		zgx_plans_make(&p, 0x30000000u, 0x4000u, 1, 3, frame + 1, &why);
	check(!h && why == ZGXR_ROOM && g_allocs == a0 && p.live == 40,
	      "zgx room: a new plan refused (its instance the old way), nothing allocated, nothing given up");
	/*
	 * 300 frames later the first 20 not drawn since: a new plan takes an
	 * idle block of its size, no allocation
	 */
	frame += 300;
	for (uint32_t i = 20; i < 40; ++i)
		(void)zgx_plans_find(&p, 0x10000000u + (i << 4), 0x2000u + i, 2,
				     frame);
	a0 = g_allocs;
	h = zgx_plans_make(&p, 0x30000000u, 0x4000u, 1, 3, frame, &why);
	check(h != NULL && g_allocs == a0 && p.recycled == 1 && p.live == 40 &&
		      h->nsub == 3 && h->model == 0x30000000u,
	      "zgx room: an idle plan's block taken for the new one, no allocation");
	/* a plan too big for any idle block: refused */
	h = zgx_plans_make(&p, 0x30000100u, 0x4100u, 1, 150, frame, &why);
	check(!h && why == ZGXR_ROOM && g_allocs == a0,
	      "zgx room: none idle of its size, refused with no allocation");
	/* the give back: the idle ones freed, those drawn lately kept */
	const uint32_t live0 = p.live, given = zgx_plans_give(&p, frame);

	found = 0;
	for (uint32_t i = 20; i < 40; ++i)
		found += zgx_plans_find(&p, 0x10000000u + (i << 4), 0x2000u + i,
					2, frame) != NULL;
	snprintf(
		what, sizeof(what),
		"zgx room: the idle plans given back (%u of %u), the 20 drawn lately and the new one kept",
		given, live0);
	check(given == live0 - 21 && found == 20 && p.live == 21 &&
		      zgx_plans_find(&p, 0x30000000u, 0x4000u, 1, frame),
	      what);
	/* room again: made by the heap */
	gxroom_probe = NULL;
	a0 = g_allocs;
	h = zgx_plans_make(&p, 0x30000100u, 0x4100u, 1, 150, frame, &why);
	check(h != NULL && g_allocs == a0 + 1,
	      "zgx room: with room a new plan allocated");
	/*
	 * the cap: the least recently drawn given up first, never this frame's
	 */
	p.cap = p.held + 1024u;
	++frame;
	for (uint32_t i = 30; i < 40; ++i)
		(void)zgx_plans_find(&p, 0x10000000u + (i << 4), 0x2000u + i, 2,
				     frame);
	const uint64_t ev0 = p.evicted;

	h = zgx_plans_make(&p, 0x50000000u, 0x6000u, 1, 20, frame, &why);
	found = 0;
	for (uint32_t i = 30; i < 40; ++i)
		found += zgx_plans_find(&p, 0x10000000u + (i << 4), 0x2000u + i,
					2, frame) != NULL;
	check(h != NULL && p.evicted > ev0 && found == 10 && p.held <= p.cap,
	      "zgx plans: the cap gives up the least recently drawn first");
	/* every plan drawn this frame and the cap reached: refused */
	for (uint32_t b = 0; b < ZGX_PLAN_BUCKETS; ++b)
		if (p.at[b])
			p.at[b]->last = frame;
	h = zgx_plans_make(&p, 0x60000000u, 0x7000u, 1, 100, frame, &why);
	check(!h && why == ZGXR_CAP,
	      "zgx plans: the cap reached by this frame's plans refuses (the old way)");
	/* a plan dropped (its count moved) */
	struct ZgxPlanHead *d = zgx_plans_find(&p, 0x10000000u + (35u << 4),
					       0x2000u + 35, 2, frame);
	const uint32_t l0 = p.live;

	zgx_plans_drop(&p, d);
	check(p.live == l0 - 1 && !zgx_plans_find(&p, 0x10000000u + (35u << 4),
						  0x2000u + 35, 2, frame),
	      "zgx plans: a plan dropped");
	/*
	 * a zone-in: every plan given back, the table kept; the next made by
	 * reusing the heap
	 */
	const uint32_t l1 = p.live, cl = zgx_plans_clear(&p);

	check(cl == l1 && p.live == 0 && p.subs == 0 &&
		      p.held == ZGX_PLAN_BUCKETS * (uint32_t)sizeof(void *) &&
		      p.cleared == cl,
	      "zgx plans: a zone-in gives back every plan, the table's bytes alone held");
	check(zgx_plans_make(&p, 0x70000000u, 0x8000u, 1, 2, frame, &why) !=
			      NULL &&
		      p.live == 1,
	      "zgx plans: made again after a zone-in");
	printf("zgx memory: made %llu, recycled %llu, evicted %llu, given back %llu (%llu KB), refused room %llu cap %llu; most %u KB\n",
	       (unsigned long long)p.made, (unsigned long long)p.recycled,
	       (unsigned long long)p.evicted, (unsigned long long)p.given,
	       (unsigned long long)(p.given_bytes >> 10),
	       (unsigned long long)p.refused[ZGXR_ROOM],
	       (unsigned long long)p.refused[ZGXR_CAP], p.most >> 10);
	gxroom_probe = NULL;
}

int main(void)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	g_mem[0] = (uint8_t *)malloc(MEM);
	g_mem[1] = (uint8_t *)malloc(MEM);
	test_body();
	test_hoist_hook();
	test_ways_hook();
	test_trims();
	test_dry();
	test_lever();
	test_cull();
	test_lod();
	test_zgx_mem();
	if (g_fails)
		printf("gxworld-test: %d of %d checks failed\n", g_fails,
		       g_checks);
	else
		printf("gxworld-test: %d checks passed\n", g_checks);
	return g_fails ? 1 : 0;
}
