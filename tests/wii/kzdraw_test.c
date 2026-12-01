/*
 * KzObject::Draw natively: tools/build_wii.py kzdraw-test [--be] [--cases n],
 * on the host and (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * The equivalence test: the game's own f_1002b6e0 (KzObject::Draw), f_1002c360
 * (its part loop), f_1002a3b0 (a part's lights and mesh calls), the device's
 * transform wrappers f_1000bd50 / f_1000bdb0 / f_1000be10, SetLight's wrapper
 * f_1000bf30 with f_1000be50 (the windowed factor), the matrix functions they
 * call and the small ones they are made of (this build's translation,
 * generated/wii-all, copied into the test's folder by build_wii.py and never
 * committed) against the wrap of host/kzdraw.c, on the same synthetic guest
 * memory: a device (a COM vtable of fake targets, as tests/wii_gxshadow_test.c
 * has it, which records each call), a KzObject with 0-12 parts of 0-8 meshes (a
 * mesh's vtable of fake targets: the resource query and the draw), random
 * render and stage flags, the shine and the projection on and off, the colour
 * (alpha 0 too), the point and directional lights with their refusals and the
 * windowed factor, the pose answering 0 or 1 at both its sites, the buffers'
 * creation failing. The guest functions the native code leaves to the game (the
 * pose, the colour and attachment calls, the state block, the stages, the
 * ground shadow, the buffers, the texture lookup) are recorded stand-ins: each
 * one logs its name, ecx, its arguments, the return address it was called with
 * and the esp it sees, so that the order of the game's own calls and the stack
 * the native code gives them are compared with the game's. Compared: every
 * device call in order with its values (a light's 26 words, a transform's 16,
 * the material's 17), every guest call as above, every byte of guest memory but
 * the dead frames below the entry esp, and eax, ecx, edx, ebx, esi, edi, ebp,
 * esp at the return. With lights once (the lights once an actor) the lights',
 * the ambient's and LIGHTING's state at every mesh draw and at the end must be
 * the game's, and the guest calls the same. The dry check (FFXI_KZDRAW_DRY=1's)
 * is run on the same cases, with and without lights once: no difference, and it
 * keeps the game's result. Mutations (a KZDRAW_MUTATE build of host/kzdraw.c: a
 * stage state's value, a light left on, a colour's channels, a refusal, a
 * register, a flag, the order of two stage calls, two operands, a pose
 * argument, an argument byte) must each be caught, by the comparison and by the
 * dry check. The last line: "kzdraw-test: ... passed" or the failures.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8.h"
#include "guest.h"
#include "kzdraw.h"
#include "runtime.h"
#include "kzdraw_test.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

/* ---- the runtime around the translated functions ---- */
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
uint64_t rt_monotonic_ns(void)
{
	static uint64_t n;

	return n += 1000000;
}
void rt_fatal(Guest *g, uint32_t a, const char *text)
{
	(void)g;
	fprintf(stderr, "%s %08x %s\n", __func__, a, text);
	exit(2);
}

enum {
	MEM = 8u << 20,
	IMG = 0x10000000u,
	IMG_AT = 0x00100000u,
	HEAP = 0x00600000u,
	HEAP_END = 0x006f0000u,
	E0 = 0x007f0000u,
	DEAD = 0x8000u, /* (the entry esp and the dead frames below it) */
	VTBL_FAKE = 0xE0000000u,
	MESH_FAKE = 0xE1000000u,
	RET_CALLER = 0x100ccdc6u,
};
#define A(va) ((uint32_t)(va) + rt_reloc_delta)

static int g_fail, g_pass, g_quiet;
#define CHECK(c, ...)                                               \
	do {                                                        \
		if (c)                                              \
			g_pass++;                                   \
		else if (g_fail++ < 20 && !g_quiet)                 \
			printf("FAIL %s:%d: ", __FILE__, __LINE__), \
				printf(__VA_ARGS__), printf("\n");  \
	} while (0)

static uint32_t g_rng = 2463534242u;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}
static uint32_t pick(uint32_t n)
{
	return rnd() % n;
}
static float frand(float lo, float hi)
{
	return lo + (hi - lo) * (float)(rnd() & 0xffffff) / 16777216.0f;
}
static uint32_t f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}
/*
 *  a word of a saved memory image (the guest's bytes, little endian on every
 *  host)
 */
static uint32_t rd32m(const unsigned char *m, uint32_t a)
{
	return (uint32_t)m[a] | (uint32_t)m[a + 1] << 8 |
	       (uint32_t)m[a + 2] << 16 | (uint32_t)m[a + 3] << 24;
}

/* ---- a record of the device's and the guest functions' calls ---- */
enum { OP_RS = 1, OP_TSS, OP_MAT, OP_LIGHT, OP_LE, OP_XF, OP_CALL };
struct Op {
	uint32_t kind, n, v[34];
};
struct Rec {
	struct Op *op;
	uint32_t n, cap;
};
static struct Rec g_ref, g_nat, g_n9, g_dry;
static struct Rec *g_to;
static void rec(uint32_t kind, uint32_t n, const uint32_t *v)
{
	struct Rec *r = g_to;

	if (!r)
		return;
	if (r->n == r->cap) {
		r->cap = r->cap ? 2 * r->cap : 512;
		r->op = (struct Op *)realloc(r->op, r->cap * sizeof(struct Op));
	}
	struct Op *o = &r->op[r->n++];

	memset(o, 0, sizeof(*o));
	o->kind = kind;
	o->n = n;
	memcpy(o->v, v, n * 4);
}
static void rec_words(uint32_t kind, uint32_t a, uint32_t at, uint32_t nw)
{
	uint32_t v[34];

	v[0] = a;
	for (uint32_t i = 0; i < nw; ++i)
		v[1 + i] = rd32(at + 4u * i);
	rec(kind, 1 + nw, v);
}
static void rec_host_words(uint32_t kind, uint32_t a, const uint32_t *w,
			   uint32_t nw)
{
	uint32_t v[34];

	v[0] = a;
	memcpy(v + 1, w, nw * 4);
	rec(kind, 1 + nw, v);
}

/* ---- the case ---- */
struct Case {
	uint32_t pose_al[2], lookup_r, ramp[3], build_fail;
	/*
	 *  the silhouette's transforms in a mesh draw (mesh & sil), the
	 *  shadow's world (a matrix or 0)
	 */
	uint32_t sil, shadow_xf;
	/*
	 *  the ground shadow's host walk (shadowrx's wrap of f_101865b0): the
	 *  receiver's world, or 0
	 */
	uint32_t shadow_host;
	uint32_t calls_made; /* (the stand-ins' counter, reset with a run) */
};
static struct Case g_case;

/*
 * The translation's indirect calls: the device's COM methods and the meshes'
 * virtual calls.
 */
static void (*g_trace)(int, uint32_t, uint32_t, uint32_t,
		       uint32_t); /* d3d8_set_call_trace */
void d3d8_set_call_trace(void (*fn)(int, uint32_t, uint32_t, uint32_t,
				    uint32_t))
{
	g_trace = fn;
}
static uint32_t arg(Guest *g, int i)
{
	return rd32(g->esp + 4 + 4 * (uint32_t)i);
}
static void standin_mesh(Guest *g, uint32_t m);
/*
 *  the mesh's draw, f_1002a000: its wrap (the dry check watches it, scene.c's
 *  mesh_draw is it on the console) or the stand-in
 */
GuestFn rt_wrap_mesh_draw;
static void f_1002a000_body(Guest *g)
{
	standin_mesh(g, 0x1c);
}
const GuestFn rt_orig_mesh_draw = f_1002a000_body;
void rt_call_indirect(Guest *g, uint32_t t)
{
	if (t >= MESH_FAKE) {
		if (t - MESH_FAKE == 0x1c)
			(rt_wrap_mesh_draw ? rt_wrap_mesh_draw :
					     f_1002a000_body)(g);
		else
			standin_mesh(g, t - MESH_FAKE);
		return;
	}
	uint32_t m = t - VTBL_FAKE, nargs;

	switch (m) {
	case 0xc8:
		if (g_trace)
			g_trace(D3D8_TR_RS, arg(g, 1), arg(g, 2), 0, g->esp);
		rec(OP_RS, 2, (uint32_t[]){ arg(g, 1), arg(g, 2) });
		nargs = 3;
		break;
	case 0xfc:
		if (g_trace)
			g_trace(D3D8_TR_TSS, arg(g, 1), arg(g, 2), arg(g, 3),
				g->esp);
		rec(OP_TSS, 3, (uint32_t[]){ arg(g, 1), arg(g, 2), arg(g, 3) });
		nargs = 4;
		break;
	case 0xa8:
		if (g_trace)
			g_trace(D3D8_TR_MATERIAL, arg(g, 1), 0, 0, g->esp);
		rec_words(OP_MAT, 0, arg(g, 1), 17);
		nargs = 2;
		break;
	case 0xb0:
		if (g_trace)
			g_trace(D3D8_TR_LIGHT, arg(g, 1), arg(g, 2), 0, g->esp);
		rec_words(OP_LIGHT, arg(g, 1), arg(g, 2), 26);
		nargs = 3;
		break;
	case 0xb8:
		if (g_trace)
			g_trace(D3D8_TR_LIGHT_ENABLE, arg(g, 1), arg(g, 2), 0,
				g->esp);
		rec(OP_LE, 2, (uint32_t[]){ arg(g, 1), arg(g, 2) });
		nargs = 3;
		break;
	case 0x94:
		if (g_trace)
			g_trace(D3D8_TR_TRANSFORM, arg(g, 1), arg(g, 2), 0,
				g->esp);
		rec_words(OP_XF, arg(g, 1), arg(g, 2), 16);
		nargs = 3;
		break;
	default:
		fprintf(stderr, "unexpected indirect call %08x\n", t), exit(2);
	}
	g->eax = 0;
	g->esp += 4 + 4 * nargs;
}

/* ---- the native code's device calls (d3d8_host_*) ---- */
void d3d8_host_rs(uint32_t s, uint32_t v)
{
	rec(OP_RS, 2, (uint32_t[]){ s, v });
}
void d3d8_host_tss(uint32_t st, uint32_t t, uint32_t v)
{
	rec(OP_TSS, 3, (uint32_t[]){ st, t, v });
}
void d3d8_host_light_enable(uint32_t i, int on)
{
	rec(OP_LE, 2, (uint32_t[]){ i, on ? 1u : 0u });
}
void d3d8_host_light(uint32_t i, const uint32_t w[26])
{
	rec_host_words(OP_LIGHT, i, w, 26);
}
void d3d8_host_transform(uint32_t ts, const uint32_t w[16])
{
	rec_host_words(OP_XF, ts, w, 16);
}
void d3d8_host_material(const uint32_t w[17])
{
	rec_host_words(OP_MAT, 0, w, 17);
}

/* ---- stand-ins for the guest functions left to the game ---- */
enum {
	S_POSE,
	S_LOOKUP,
	S_ATT_SET,
	S_ATT_A,
	S_ATT_END,
	S_ATT_C,
	S_STAGE_A,
	S_STAGE_B,
	S_SBLOCK,
	S_COL_A,
	S_COL_B,
	S_COL_C,
	S_SHADOW,
	S_TEXFIND,
	S_BUFMAKE,
	S_BUFFREE,
	S_RAMP,
	S_N,
	S_GETRES = 100,
	S_MESHDRAW = 101
};
static const struct {
	/*
	 *  arguments; whether the callee pops them (stdcall: all of
	 *  these)
	 */
	int nargs, pops;
} k_si[S_N] = { { 4, 1 }, { 1, 1 }, { 2, 1 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
		{ 4, 1 }, { 4, 1 }, { 0, 0 }, { 1, 1 }, { 0, 0 }, { 0, 0 },
		{ 1, 1 }, { 2, 1 }, { 6, 1 }, { 1, 1 }, { 3, 1 } };

/*
 * a callee's Gfx::SetTransform through the game's f_1000bd50 (the cache at
 * device+0x93c / 0x97c / 0x9bc, then the COM call), with the return address of
 * the game's call site
 */
static void call_bc30(Guest *g, uint32_t ret, uint32_t ts, uint32_t m)
{
	uint32_t sp = g->esp, cx = g->ecx, eax = g->eax, edx = g->edx;

	g->esp -= 4;
	wr32(g->esp, m);
	g->esp -= 4;
	wr32(g->esp, ts);
	g->esp -= 4;
	wr32(g->esp, A(ret));
	g->ecx = rd32(A(0x1045781cu));
	f_1000bd50(g);
	g->esp = sp;
	g->ecx = cx;
	g->eax = eax;
	g->edx = edx;
}

static void standin(Guest *g, int id)
{
	uint32_t v[16], n = 0;

	v[n++] = (uint32_t)id, v[n++] = g->ecx,
	v[n++] = rd32(g->esp) - rt_reloc_delta, v[n++] = E0 - g->esp;
	for (int i = 0; i < k_si[id].nargs; ++i)
		v[n++] = arg(g, i);
	/*
	 *  (f_1001d390 reads the flag's low byte only: the
	 *  dword's upper bytes are stack residue)
	 */
	if (id == S_ATT_SET)
		v[n - 1] &= 0xffu;
	/*
	 * f_10038a70 only stores a constant, so the translation does not pass
	 * it ecx: the game's call leaves the last callee's there.
	 */
	if (id == S_COL_A)
		v[1] = 0;
	if (id != S_RAMP)
		rec(OP_CALL, n, v);
	if (id != S_RAMP)
		/*
		 *  (the windowed factor's ramp is asked once a SetLight: lights
		 *  once
		 *  asks less)
		 */
		g_case.calls_made++;
	uint32_t pop = k_si[id].pops ? 4u * (uint32_t)k_si[id].nargs : 0;
	uint32_t ret = rd32(g->esp) - rt_reloc_delta;

	g->ecx = 0xC0DE0000u + (uint32_t)id,
	g->edx = 0xD0DE0000u + (uint32_t)id;
	switch (id) {
	case S_POSE:
		g->eax = 0xAB00u | g_case.pose_al[ret == 0x1002b7dbu];
		/*
		 *  (f_1002c2d0 at 0x1002c30e: every part posed,
		 *  this+0x30 |= 0x12)
		 */
		if (g_case.pose_al[ret == 0x1002b7dbu])
			wr32(v[1] + 0x30, rd32(v[1] + 0x30) | 0x12u);
		break;
	/*
	 *  (f_10033da0 -> f_10186260, the projected shadow: SetTransform(WORLD)
	 *  through f_1000bd50 at 0x101864ee)
	 */
	case S_SHADOW:
		if (g_case.shadow_xf)
			call_bc30(g, 0x101864f3u, 0x100, g_case.shadow_xf);
		/*
		 * The ground shadow's default branch when its host wrap is set:
		 * the receiver's world goes into the device+0x93c cache by
		 * memmove and d3d8_host_transform, with no COM call.
		 */
		if (rt_wrap_shadow_ground) {
			uint32_t sp = g->esp, cx = g->ecx;

			g->esp -= 4;
			wr32(g->esp, A(0x10033e30u));
			g->ecx = 0x5ad00000u;
			rt_wrap_shadow_ground(g);
			g->esp = sp;
			g->ecx = cx;
		}
		g->eax = 0x11110000u + (uint32_t)id;
		break;
	case S_LOOKUP:
		wr32(arg(g, 0), g_case.lookup_r), g->eax = arg(g, 0);
		break;
	case S_TEXFIND:
		g->eax = 0x7000u + g_case.calls_made;
		break;
	case S_BUFMAKE: {
		int fail = (g_case.build_fail >> (g_case.calls_made & 31)) & 1;

		if (!fail)
			wr32(arg(g, 4), 0x5000u + g_case.calls_made);
		g->eax = fail ? 0xffffffffu : 0;
		break;
	}
	case S_RAMP:
		for (int i = 0; i < 3; ++i)
			wr32(arg(g, i), g_case.ramp[i]);
		g->eax = 0;
		break;
	default:
		g->eax = 0x11110000u + (uint32_t)id;
		break;
	}
	g->esp += 4 + pop;
}
static void standin_mesh(Guest *g, uint32_t m)
{
	uint32_t v[16], n = 0;
	int id = m == 0x2c ? S_GETRES : S_MESHDRAW;

	v[n++] = (uint32_t)id, v[n++] = g->ecx,
	v[n++] = rd32(g->esp) - rt_reloc_delta, v[n++] = E0 - g->esp;
	uint32_t nargs = id == S_MESHDRAW ? 6u : 0u;

	for (uint32_t i = 0; i < nargs; ++i)
		v[n++] = arg(g, (int)i);
	rec(OP_CALL, n, v);
	g_case.calls_made++;
	if (id == S_MESHDRAW) {
		/*
		 * what f_1002dc10 writes outside its own objects: the
		 * primitives and draws it counts (0x1002e75a, 0x1002e764), and
		 * for the player's silhouette (f_10033a70) the device's
		 * projection, world and view set again from KzObject::Draw's
		 * copies through f_1000bd50 (0x10033c6f, 0x10033c84,
		 * 0x10033c96)
		 */
		uint32_t mesh = g->ecx;

		wr32(A(0x10458658u),
		     rd32(A(0x10458658u)) + 1u + ((mesh >> 4) & 0x3ffu));
		wr32(A(0x10457ab8u), rd32(A(0x10457ab8u)) + 1u);
		if (mesh & g_case.sil) {
			call_bc30(g, 0x10033c74u, 3, A(0x10458618u));
			call_bc30(g, 0x10033c89u, 0x100, A(0x10458420u));
			call_bc30(g, 0x10033c9bu, 2, A(0x104583d8u));
		}
	}
	g->eax = id == S_GETRES ? rd32(g->ecx + 0x40) : 0x2222u;
	g->ecx = 0xC0DE0000u + (uint32_t)id,
	g->edx = 0xD0DE0000u + (uint32_t)id;
	g->esp += 4 + 4 * nargs;
}
void f_10039410(Guest *g)
{
	standin(g, S_LOOKUP);
}

void f_1001d390(Guest *g)
{
	standin(g, S_ATT_SET);
}

void f_1001d240(Guest *g)
{
	standin(g, S_ATT_A);
}

void f_1001d350(Guest *g)
{
	standin(g, S_ATT_END);
}

void f_1001d3b0(Guest *g)
{
	standin(g, S_ATT_C);
}

void f_10026210(Guest *g)
{
	standin(g, S_STAGE_A);
}

void f_10025870(Guest *g)
{
	standin(g, S_STAGE_B);
}

void f_10009920(Guest *g)
{
	standin(g, S_SBLOCK);
}

void f_10038a70(Guest *g)
{
	standin(g, S_COL_A);
}

void f_10038a80(Guest *g)
{
	standin(g, S_COL_B);
}

void f_10038e10(Guest *g)
{
	standin(g, S_COL_C);
}

void f_10033da0(Guest *g)
{
	standin(g, S_SHADOW);
}

void f_1003af10(Guest *g)
{
	standin(g, S_TEXFIND);
}

void f_1003b210(Guest *g)
{
	standin(g, S_BUFMAKE);
}

void f_1003b3c0(Guest *g)
{
	standin(g, S_BUFFREE);
}

void f_10017100(Guest *g)
{
	standin(g, S_RAMP);
}
/*
 * The ground shadow's host wrap (host/gxshadow.inc's gs_wrap on the console):
 * set in the cases that have one.
 */
GuestFn rt_wrap_shadow_ground;
static void host_shadow(Guest *g)
{
	uint32_t w[16];
	const uint32_t gfx = rd32(A(0x1045781cu));

	for (unsigned int i = 0; i < 16; ++i) {
		w[i] = rd32(g_case.shadow_host + 4u * i);
		wr32(gfx + 0x93cu + 4u * i, w[i]);
	}
	d3d8_host_transform(256, w);
	g->eax = 0x33330000u;
	g->esp += 4;
}
/* the pose: its wrap (the dry check's oracle watches it) or the stand-in */
GuestFn rt_wrap_pose;
void f_1002c2d0_body(Guest *g)
{
	standin(g, S_POSE);
}
const GuestFn rt_orig_pose = f_1002c2d0_body;
void f_1002c2d0(Guest *g)
{
	if (rt_wrap_pose)
		rt_wrap_pose(g);
	else
		f_1002c2d0_body(g);
}

/* the translation's own, as the native code finds them */
GuestFn rt_lookup(uint32_t a)
{
	static const struct {
		uint32_t a;
		GuestFn f;
	} t[] = { { 0x10027f60u, f_10027f60 }, { 0x10028200u, f_10028200 },
		  { 0x10026f50u, f_10026f50 }, { 0x10039410u, f_10039410 },
		  { 0x1001d390u, f_1001d390 }, { 0x1001d240u, f_1001d240 },
		  { 0x1001d350u, f_1001d350 }, { 0x1001d3b0u, f_1001d3b0 },
		  { 0x10026210u, f_10026210 }, { 0x10025870u, f_10025870 },
		  { 0x10009920u, f_10009920 }, { 0x10038a70u, f_10038a70 },
		  { 0x10038a80u, f_10038a80 }, { 0x10038e10u, f_10038e10 },
		  { 0x10033da0u, f_10033da0 }, { 0x1003b210u, f_1003b210 },
		  { 0x1003b3c0u, f_1003b3c0 }, { 0x1002c2d0u, f_1002c2d0 },
		  { 0x10027d10u, f_10027d10 }, { 0x1000be50u, f_1000be50 },
		  { 0x1003af10u, f_1003af10 } };
	for (unsigned int i = 0; i < ARRAY_SIZE(t); ++i)
		if (t[i].a == a)
			return t[i].f;
	return NULL;
}

/* ---- synthetic guest memory ---- */
static uint32_t g_heap;
static uint32_t alloc(uint32_t n)
{
	uint32_t a = (g_heap + 15) & ~15u;

	g_heap = a + n;
	if (g_heap > HEAP_END) {
		fprintf(stderr, "heap full\n");
		exit(2);
	}
	return a;
}
static void wrf(uint32_t a, float f)
{
	wrf32(a, f);
}
static void rfloats(uint32_t at, uint32_t n, float lo, float hi)
{
	for (uint32_t i = 0; i < n; ++i)
		wrf(at + 4 * i, frand(lo, hi));
}
/*
 *  a float of the kinds the lights' tests turn on: usual, zero, -0, negative,
 *  NaN
 */
static uint32_t odd_float(void)
{
	static const uint32_t k[] = { 0,	   0x80000000u, 0x7fc00000u,
				      0xbf800000u, 0x3f800000u, 0x00000001u };
	return pick(3) ? f2u(frand(-2, 2)) : k[pick(6)];
}
static void make_light(uint32_t at)
{
	static const uint32_t types[] = { 0, 1, 1, 2, 3, 3, 3 };
	uint32_t t = types[pick(7)];

	for (uint32_t i = 0; i < 26; ++i)
		wr32(at + 4 * i, 0);
	wr32(at, t);
	/*
	 *  (the windowed factor applies below 0.8 in every
	 *  colour)
	 */
	float lim = pick(2) ? 0.7f : 1.5f;

	for (uint32_t i = 1; i <= 12; ++i)
		wrf(at + 4 * i, frand(0.0f, lim));
	for (uint32_t i = 13; i <= 15; ++i)
		wrf(at + 4 * i, frand(-50, 50));
	for (uint32_t i = 16; i <= 18; ++i)
		wr32(at + 4 * i, pick(3) == 0 ? 0u :
				 pick(8) == 0 ? 0x80000000u :
						f2u(frand(-1, 1)));
	wr32(at + 4 * 19, odd_float()), wr32(at + 4 * 20, odd_float()),
		wr32(at + 4 * 21, f2u(frand(0, 2)));
	wr32(at + 4 * 22, f2u(frand(0, 1))), wr32(at + 4 * 23, odd_float()),
		wr32(at + 4 * 24, f2u(frand(0, 1)));
	wr32(at + 4 * 25, f2u(frand(0, 3)));
	/* A point light's usual range and quadratic term. */
	if (pick(5) == 0) {
		wrf(at + 4 * 19, frand(1, 40));
		wrf(at + 4 * 23, frand(0, 1));
	}
}

static void make_case(struct Case *c, uint32_t *regs)
{
	memset(GUEST_PTR(0), 0, MEM);
	g_heap = HEAP;
	for (uint32_t a = E0 - 0x4000; a < E0 + 0x40; a += 4)
		wr32(a,
		     rnd()); /* (stack residue: the flag dword's upper bytes) */
	uint32_t gfx = alloc(0xa80), dev = alloc(16), vt = alloc(0x200),
		 scene = alloc(0x400);
	for (uint32_t i = 0; i < 0x80; ++i)
		wr32(vt + 4 * i, VTBL_FAKE + 4 * i);
	wr32(dev, vt);
	wr32(gfx + 0xc, dev);
	wr32(A(0x1045781cu), gfx);
	wr8(gfx + 0x92d, pick(3) == 0), wr8(gfx + 0x92e, pick(2)),
		wr8(gfx + 0x92f, pick(2));
	wr32(gfx + 0x194, pick(2) ? rnd() | 1u : 0);
	rfloats(gfx + 0x93c, 48, -5, 5);
	wr32(gfx + 0x9fc, rnd());
	wr32(A(0x10457aacu), scene);
	rfloats(scene + 0x294, 16, -1, 1);
	wr32(A(0x1032a5d8u), 0), wr32(A(0x1032b778u), 0x3c000000u),
		wr32(A(0x1032aa34u), f2u(0.8f)),
		wr32(A(0x1032a61cu), f2u(1.0f));
	rfloats(A(0x10352518u), 17, -2, 2);
	wr32(A(0x10352514u), rnd());
	uint32_t rm = alloc(0x40010);

	wr32(A(0x1047e2d8u), rm);
	if (pick(2)) {
		uint32_t o = alloc(16);

		wr32(rm + 0x40008, o);
		wr32(o, rnd());
	}
	wr32(A(0x1047cb20u), rnd()), wr32(A(0x1047cb24u), rnd()),
		wr32(A(0x104586f0u), rnd());
	wr32(A(0x10457c2cu), pick(3) == 0);
	wr32(A(0x10457c48u), pick(2));
	wr8(A(0x10458610u), pick(4) == 0), wr8(A(0x104582acu), pick(2)),
		wr8(A(0x10458460u), pick(2));
	static const uint32_t ins[] = { 0x10458608u, 0x1045841cu, 0x10458418u,
					0x10458660u, 0x10458664u, 0x104582b0u,
					0x104582a8u };
	for (unsigned int i = 0; i < ARRAY_SIZE(ins); ++i)
		wrf(A(ins[i]), frand(-3, 3));
	wr32(A(0x10458388u), rnd());
	make_light(A(0x10458468u));
	make_light(A(0x10458468u) + 0x68);
	wr32(A(0x10458658u), rnd()), wr32(A(0x1045865cu), rnd()),
		wr32(A(0x10457ab4u), rnd() & 0xffff);
	rfloats(A(0x1045c970u), 16, -1, 1);
	rfloats(A(0x10458348u), 16, -1, 1), rfloats(A(0x104582b8u), 16, -1, 1),
		rfloats(A(0x10458308u), 16, -1, 1);
	rfloats(A(0x104586a8u), 16, -1, 1);
	rfloats(A(0x104586d8u), 2, -1, 1);
	/* the KzObject, its parts and meshes */
	uint32_t self = alloc(0x400), mvt = alloc(0x80);

	wr32(mvt + 0x1c, MESH_FAKE + 0x1c);
	wr32(mvt + 0x2c, MESH_FAKE + 0x2c);
	wr32(self + 0x30,
	     pick(8) == 0 ? (4u | (rnd() & 0x30u)) : (rnd() & 0x30u));
	wr8(self + 0xb8, pick(3) ? 1 : pick(3));
	rfloats(self + 0x34, 3, -4, 4);
	wr32(self + 0xb4, rnd());
	uint32_t np = pick(4) == 0 ? 0 : pick(13), prev = self + 0x44;

	for (uint32_t p = 0; p < np; ++p) {
		uint32_t part = alloc(0x100);

		wr32(prev, part);
		prev = part + 4;
		wr32(part + 0xc4, pick(3) == 0 ? 0xffffffffu : rnd());
		uint32_t nm = pick(3) == 0 ? 0 : pick(9), mprev = part + 0x20;

		for (uint32_t m = 0; m < nm; ++m) {
			uint32_t mesh = alloc(0x80);

			wr32(mprev, mesh);
			mprev = mesh + 4;
			wr32(mesh, mvt), wr32(mesh + 0xc, pick(4) == 0),
				wr32(mesh + 0x14,
				     pick(3) == 0 ? (rnd() | 1u) : 0);
			wr32(mesh + 0x18, pick(2));
			for (uint32_t i = 0; i < 8; ++i)
				wr32(mesh + 0x1c + 4 * i,
				     pick(4) == 0 ? (rnd() | 1u) : 0);
			uint32_t res = alloc(0x100);

			wr32(mesh + 0x40, pick(6) == 0 ? 0 : res);
			wr32(res + 0x58, pick(5) == 0 ? 0 : 1 + pick(6));
			if (pick(5)) {
				uint32_t o = alloc(0x40), oo = alloc(0x40);

				wr32(res + 0x34, o), wr32(o, oo),
					wr8(oo + 0x34, pick(2));
			}
			for (uint32_t i = 0x44; i < 0x58; i += 4)
				wr32(res + i, rnd());
		}
	}
	/* the arguments */
	uint32_t actor = alloc(0x100), world = alloc(64), pos = alloc(16),
		 point = alloc(0x20);
	wrf(actor + 0xbc, frand(-2, 2)), rfloats(world, 16, -3, 3),
		rfloats(pos, 4, -9, 9);
	static const uint32_t pw[] = { 0xbf800000u, 0,		 0x80000000u,
				       0x3f800000u, 0x7fc00000u, 0x40490fdbu };
	wr32(point + 0xc, pick(4) == 0 ? pw[pick(6)] : f2u(frand(-2, 2)));
	uint32_t col = rnd();

	if (pick(6) == 0)
		col &= 0x00ffffffu;
	wr32(E0, A(RET_CALLER));
	wr32(E0 + 4, actor), wr32(E0 + 8, world), wr32(E0 + 0xc, rnd()),
		wr32(E0 + 0x10, pos), wr32(E0 + 0x14, rnd());
	wr32(E0 + 0x18, point);
	wr32(E0 + 0x1c, col);
	c->pose_al[0] = pick(4) != 0;
	c->pose_al[1] = pick(4) != 0;
	c->lookup_r = pick(3) == 0 ? 0 : alloc(8);
	if (c->lookup_r && pick(2))
		wr32(c->lookup_r, rnd() | 1u);
	for (int i = 0; i < 3; ++i)
		c->ramp[i] = f2u(frand(0.1f, 1.0f));
	c->build_fail = pick(4) == 0 ? rnd() : 0;
	c->sil = pick(3) == 0 ? 0x10u << pick(4) : 0;
	c->shadow_xf = 0;
	if (pick(3) == 0) {
		c->shadow_xf = alloc(64);
		rfloats(c->shadow_xf, 16, -4, 4);
	}
	c->shadow_host = 0;
	if (pick(3) == 0) {
		/* a zone receiver's near-identity instance with -0.0 at _13 */
		c->shadow_host = alloc(64);
		rfloats(c->shadow_host, 16, -4, 4);
		if (pick(2))
			for (unsigned int i = 0; i < 16; ++i)
				wr32(c->shadow_host + 4u * i,
				     i == 2		  ? 0x80000000u :
				     (i & 3u) == (i >> 2) ? 0x3f800000u :
							    0u);
	}
	rt_wrap_shadow_ground = c->shadow_host ? host_shadow : NULL;
	c->calls_made = 0;
	regs[0] = self, regs[1] = rnd(), regs[2] = rnd(), regs[3] = rnd(),
	regs[4] = rnd(), regs[5] = rnd(), regs[6] = rnd();
}

static void setup_regs(Guest *g, const uint32_t *r, uint32_t pc)
{
	memset(g, 0, sizeof(*g));
	g->ecx = r[0], g->ebx = r[1], g->ebp = r[2], g->esi = r[3],
	g->edi = r[4], g->eax = r[5], g->edx = r[6];
	g->esp = E0;
	g->top = r[1] & 7u;
	g->fcw = (uint16_t)(pc == 0 ? 0x7f : pc == 1 ? 0x27f : 0x37f);
	for (unsigned int i = 0; i < 8; ++i)
		g->st[i] = (double)i + 0.5;
}

/* ---- running and comparing ---- */
struct Run {
	unsigned char *mem;
	Guest g;
};
static unsigned char *g_init;
static struct Run g_r_ref, g_r_nat, g_r_n9, g_r_dry;
static void run_one(struct Run *r, struct Rec *to, const struct Case *c,
		    const uint32_t *regs, uint32_t pc, void (*fn)(Guest *))
{
	memcpy(GUEST_PTR(0), g_init, MEM);
	g_case = *c;
	g_case.calls_made = 0;
	g_to = to;
	if (to)
		to->n = 0;
	setup_regs(&r->g, regs, pc);
	fn(&r->g);
	g_to = NULL;
	memcpy(r->mem, GUEST_PTR(0), MEM);
}

static const char *const k_opname[] = {
	"",	    "RS",	   "TSS",	   "SetMaterial",
	"SetLight", "LightEnable", "SetTransform", "guest call"
};
/*
 *  (the dry check asks f_10039410 a second time: a pure lookup, run again by
 *  the plan).
 */
static int g_skip_lookup;
static int rec_diff(const struct Rec *a, const struct Rec *b, char *why,
		    size_t nwhy, int calls_only)
{
	uint32_t i = 0, j = 0;

	for (;;) {
		while (g_skip_lookup && i < a->n && a->op[i].kind == OP_CALL &&
		       a->op[i].v[0] == S_LOOKUP)
			++i;
		while (g_skip_lookup && j < b->n && b->op[j].kind == OP_CALL &&
		       b->op[j].v[0] == S_LOOKUP)
			++j;
		while (calls_only && i < a->n && a->op[i].kind != OP_CALL)
			++i;
		while (calls_only && j < b->n && b->op[j].kind != OP_CALL)
			++j;
		if (i >= a->n || j >= b->n)
			break;
		const struct Op *x = &a->op[i], *y = &b->op[j];

		if (x->kind != y->kind || x->n != y->n ||
		    memcmp(x->v, y->v, x->n * 4)) {
			uint32_t k = 0;

			while (k < x->n && k < y->n && x->v[k] == y->v[k])
				++k;
			snprintf(
				why, nwhy,
				"op %u: game %s word %u = %08x (of %u), native %s %08x (of %u)",
				i, k_opname[x->kind], k, k < x->n ? x->v[k] : 0,
				x->n, k_opname[y->kind], k < y->n ? y->v[k] : 0,
				y->n);
			return 1;
		}
		++i;
		++j;
	}
	if (i < a->n || j < b->n) {
		snprintf(why, nwhy,
			 "%u operations by the game, %u by the native code",
			 a->n, b->n);
		return 1;
	}
	return 0;
}
static int mem_diff(const struct Run *a, const struct Run *b, char *why,
		    size_t nwhy)
{
	for (uint32_t i = 0; i < MEM; i += 4) {
		if (i >= E0 - DEAD && i < E0)
			continue;
		if (memcmp(a->mem + i, b->mem + i, 4)) {
			snprintf(
				why, nwhy,
				"guest word %08x (static %08x): game %08x, native %08x",
				i, i - rt_reloc_delta, rd32m(a->mem, i),
				rd32m(b->mem, i));
			return 1;
		}
	}
	return 0;
}
static int reg_diff(const Guest *a, const Guest *b, char *why, size_t nwhy)
{
	const uint32_t va[10] = { a->eax, a->ecx, a->edx, a->ebx, a->esp,
				  a->ebp, a->esi, a->edi, a->top, a->fcw };
	const uint32_t vb[10] = { b->eax, b->ecx, b->edx, b->ebx, b->esp,
				  b->ebp, b->esi, b->edi, b->top, b->fcw };
	static const char *const name[10] = {
		"eax", "ecx", "edx", "ebx", "esp",
		"ebp", "esi", "edi", "top", "fcw"
	};

	for (int i = 0; i < 10; ++i) {
		if (va[i] != vb[i]) {
			snprintf(why, nwhy, "%s: game %08x, native %08x",
				 name[i], (unsigned int)va[i],
				 (unsigned int)vb[i]);
			return 1;
		}
	}
	return 0;
}

/*
 *  the lights', the ambient's and LIGHTING's state at each mesh draw and at the
 *  end
 */
struct Lm {
	uint32_t amb, lit, w[4][26], en[4], set[4];
};
static int model_diff(const struct Rec *a, const struct Rec *b, char *why,
		      size_t nwhy)
{
	const struct Rec *t[2] = { a, b };
	uint32_t pos[2] = { 0, 0 };
	struct Lm m[2];

	memset(m, 0, sizeof(m));
	for (int round = 0;; ++round) {
		int ended[2] = { 0, 0 };

		for (int s = 0; s < 2; ++s) {
			for (;;) {
				if (pos[s] >= t[s]->n) {
					ended[s] = 1;
					break;
				}
				const struct Op *o = &t[s]->op[pos[s]++];

				if (o->kind == OP_CALL && o->v[0] == S_MESHDRAW)
					break;
				if (o->kind == OP_RS && o->v[0] == 0x8b)
					m[s].amb = o->v[1];
				else if (o->kind == OP_RS && o->v[0] == 0x89)
					m[s].lit = o->v[1];
				else if (o->kind == OP_LIGHT && o->v[0] < 4)
					memcpy(m[s].w[o->v[0]], o->v + 1, 104),
						m[s].set[o->v[0]] = 1;
				else if (o->kind == OP_LE && o->v[0] < 4)
					m[s].en[o->v[0]] = o->v[1] != 0;
			}
		}
		if (ended[0] != ended[1]) {
			snprintf(why, nwhy,
				 "a different number of mesh draws (%d)",
				 round);
			return 1;
		}
		if (memcmp(&m[0], &m[1], sizeof(struct Lm))) {
			snprintf(why, nwhy,
				 "the lights' state differs at %s %d",
				 ended[0] ? "the end, after draw" : "mesh draw",
				 round);
			return 1;
		}
		if (ended[0])
			return 0;
	}
}

/*
 *  one case, all four runs; returns the failures this case found (the mutation
 *  sweep counts them)
 */
struct Tot {
	uint32_t cases, early, parts, mesh_draws, lights_set, transforms,
		c9_different_calls, dry_calls, dry_diff, dry_c9_diff;
};
static struct Tot g_tot;
static int one_case(int do_dry, int do_c9)
{
	struct Case c;
	uint32_t regs[7];

	make_case(&c, regs);
	memcpy(g_init, GUEST_PTR(0), MEM);
	uint32_t pc = pick(3);
	char why[240];
	int bad = 0;

	run_one(&g_r_ref, &g_ref, &c, regs, pc, f_1002b6e0_body);
	kzdraw_lights_set(0);
	run_one(&g_r_nat, &g_nat, &c, regs, pc, rt_wrap_kz_draw);
	g_tot.cases++;
	for (uint32_t i = 0; i < g_ref.n; ++i) {
		g_tot.lights_set += g_ref.op[i].kind == OP_LIGHT;
		g_tot.transforms += g_ref.op[i].kind == OP_XF;
		g_tot.mesh_draws += g_ref.op[i].kind == OP_CALL &&
				    g_ref.op[i].v[0] == S_MESHDRAW;
		g_tot.parts += g_ref.op[i].kind == OP_LE &&
			       g_ref.op[i].v[1] == 0 && g_ref.op[i].v[0] == 3;
	}
	g_tot.early += g_ref.n < 8;
	if (rec_diff(&g_ref, &g_nat, why, sizeof(why), 0) ||
	    mem_diff(&g_r_ref, &g_r_nat, why, sizeof(why)) ||
	    reg_diff(&g_r_ref.g, &g_r_nat.g, why, sizeof(why))) {
		CHECK(0, "native against the game: %s", why);
		bad++;
	} else
		g_pass++;
	if (do_c9) {
		kzdraw_lights_set(1);
		run_one(&g_r_n9, &g_n9, &c, regs, pc, rt_wrap_kz_draw);
		kzdraw_lights_set(0);
		if (rec_diff(&g_ref, &g_n9, why, sizeof(why), 1) ||
		    model_diff(&g_ref, &g_n9, why, sizeof(why)) ||
		    mem_diff(&g_r_ref, &g_r_n9, why, sizeof(why)) ||
		    reg_diff(&g_r_ref.g, &g_r_n9.g, why, sizeof(why))) {
			CHECK(0, "lights once against the game: %s", why);
			bad++;
		} else
			g_pass++;
		g_tot.c9_different_calls += g_n9.n != g_ref.n;
	}
	(void)do_dry;
	return bad;
}

/*
 *  the dry check on one case: it keeps the game's result and finds no
 *  difference
 */
static void dry_case(void)
{
	struct Case c;
	uint32_t regs[7];

	make_case(&c, regs);
	memcpy(g_init, GUEST_PTR(0), MEM);
	uint32_t pc = pick(3);
	char why[240];

	run_one(&g_r_ref, &g_ref, &c, regs, pc, f_1002b6e0_body);
	run_one(&g_r_dry, &g_dry, &c, regs, pc, rt_wrap_kz_draw);
	g_skip_lookup = 1;
	int d = rec_diff(&g_ref, &g_dry, why, sizeof(why), 0);

	g_skip_lookup = 0;
	if (d || mem_diff(&g_r_ref, &g_r_dry, why, sizeof(why)) ||
	    reg_diff(&g_r_ref.g, &g_r_dry.g, why, sizeof(why)))
		CHECK(0, "the dry check did not leave the game's result: %s",
		      why);
	else
		g_pass++;
}

static void dry_mode(int on, int c9)
{
	if (on)
		setenv("FFXI_KZDRAW_DRY", "1", 1);
	else
		unsetenv("FFXI_KZDRAW_DRY");
	if (c9)
		setenv("FFXI_KZDRAW_LIGHTS", "1", 1);
	else
		unsetenv("FFXI_KZDRAW_LIGHTS");
	unsetenv("FFXI_KZDRAW");
	kzdraw_setup();
}

int main(int argc, char **argv)
{
	uint32_t cases = 4000, mut_cases = 300;

	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--cases") && i + 1 < argc)
			cases = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--mut-cases") && i + 1 < argc)
			mut_cases = (uint32_t)atoi(argv[++i]);
	}
	rt_guest_base = (unsigned char *)calloc(1, (size_t)MEM + 4096);
	g_init = (unsigned char *)malloc(MEM);
	struct Run *runs[4] = { &g_r_ref, &g_r_nat, &g_r_n9, &g_r_dry };

	for (int i = 0; i < 4; ++i)
		runs[i]->mem = (unsigned char *)malloc(MEM);
	rt_reloc_delta = IMG_AT - IMG;
	setvbuf(stdout, NULL, _IOLBF, 0);

	/* 1. the native function against the game's */
	kzdraw_set(1);
	for (uint32_t i = 0; i < cases; ++i)
		one_case(0, 1);
	printf("kzdraw-test: %u cases: %u parts, %u mesh draws, %u lights set, %u transforms, %u cut short\n",
	       g_tot.cases, g_tot.parts, g_tot.mesh_draws, g_tot.lights_set,
	       g_tot.transforms, g_tot.early);
	CHECK(g_tot.mesh_draws > 20 * 1 && g_tot.lights_set > 50 &&
		      g_tot.transforms > 10 && g_tot.early > 3,
	      "the cases do not reach what they should");

	/*
	 *  2. the dry check keeps the game's result and finds no difference
	 *     (without and with lights once)
	 */
	for (int c9 = 0; c9 < 2; ++c9) {
		dry_mode(1, c9);
		kzdraw_set(1);
		uint32_t n0, d0;
		char first[200];

		kzdraw_dry_counts(&n0, &d0, first, sizeof(first));
		for (uint32_t i = 0; i < cases / 4; ++i)
			dry_case();
		uint32_t n1, d1;

		kzdraw_dry_counts(&n1, &d1, first, sizeof(first));
		printf("kzdraw-test: dry check%s: %u compared, %u different%s%s\n",
		       c9 ? " with lights once" : "", n1 - n0, d1 - d0,
		       d1 - d0 ? "; first: " : "", d1 - d0 ? first : "");
		CHECK(n1 - n0 == cases / 4 && d1 == d0,
		      "the dry check found %u of %u different: %s", d1 - d0,
		      n1 - n0, first);
	}
	dry_mode(0, 0);
	kzdraw_set(1);

	/*
	 *  3. the mutations: each must be caught by the comparison and by the
	 *     dry check
	 */
	static const char *const mname[] = { "",
					     "a stage state's value",
					     "a light left on",
					     "the colour's channels",
					     "a refusal",
					     "a register",
					     "a flag",
					     "the order of two stage calls",
					     "two operands",
					     "a pose argument",
					     "an argument byte",
					     "the primitive count's zero",
					     "a mesh draw's argument" };
	for (int m = 1; m <= 12; ++m) {
		kzdraw_mut = m;
		int caught = 0, dry_caught = 0;
		uint32_t f0 = (uint32_t)g_fail, p0 = (uint32_t)g_pass;

		g_quiet = 1;
		for (uint32_t i = 0; i < mut_cases && !caught; ++i)
			caught += one_case(0, 0) != 0;
		/*
		 *  (the mutated run's failures are the point, not
		 *  failures)
		 */
		g_fail = (int)f0, g_pass = (int)p0, g_quiet = 0;
		dry_mode(1, 0);
		kzdraw_set(1);
		uint32_t n0, d0;
		char first[200];

		kzdraw_dry_counts(&n0, &d0, first, sizeof(first));
		for (uint32_t i = 0; i < mut_cases && !dry_caught; ++i) {
			uint32_t n1, d1;
			struct Case c;
			uint32_t regs[7];

			make_case(&c, regs);
			memcpy(g_init, GUEST_PTR(0), MEM);
			run_one(&g_r_dry, &g_dry, &c, regs, 1, rt_wrap_kz_draw);
			kzdraw_dry_counts(&n1, &d1, first, sizeof(first));
			dry_caught = d1 > d0;
		}
		dry_mode(0, 0);
		kzdraw_set(1);
		kzdraw_mut = 0;
		printf("kzdraw-test: mutation %d (%s): %s by the comparison, %s by the dry check\n",
		       m, mname[m], caught ? "caught" : "NOT CAUGHT",
		       dry_caught ?
			       "caught" :
		       m == 10 ?
			       "not seen (an unwatched guest call's argument: the comparison's)" :
			       "NOT CAUGHT");
		CHECK(caught, "mutation %d (%s) not caught by the comparison",
		      m, mname[m]);
		/*
		 * (the dry check compares the device calls, the watched calls'
		 * this, arguments and return addresses (the pose and the mesh
		 * draws), the write set and the registers: a flag byte the
		 * other stand-ins see only through their arguments is the
		 * comparison's)
		 */
		CHECK(dry_caught || m == 10,
		      "mutation %d (%s) not caught by the dry check", m,
		      mname[m]);
	}
	if (g_fail) {
		printf("kzdraw-test: %d checks failed, %d passed\n", g_fail,
		       g_pass);
		return 1;
	}
	printf("kzdraw-test: %d checks passed\n", g_pass);
	return 0;
}
