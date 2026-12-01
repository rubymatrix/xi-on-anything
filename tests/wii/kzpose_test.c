/*
 * KzObject::UpdateMotion as native code (host/kzpose_core.c) against the
 * translation's own (f_1002a140 on 2026-11-02). Built and run by
 * tools/build_wii.py kzpose-test [--be], which copies the translated function
 * and every function it calls into build/ (kz_guest.c) and links them here.
 *
 * Each case lays out guest memory (flat: guest addresses are the process's own,
 * mapped at them), runs the translation on it, puts the memory and registers
 * back, runs the native code, and compares: every byte of the image's work
 * areas and of the case's heap (not the stack), eax, esp, the callee-saved
 * registers, the x87 top, and the calls both made to the functions the test
 * stands in for (the actor's virtual methods, XiActor::GetGameStatus,
 * KzObject::LookAt, f_10034b80, another queue class's CalcMotion: in order,
 * with their this, return address and arguments; LookAt and f_10034b80 leave
 * marks in the work arrays and matrices that the passes after them read).
 *
 * Synthetic cases: random skeletons (parents before, self, after; zero
 * rotations), motions (keys, defaults, additive channels on every layer, frames
 * at and between keys), queues (weights 0, under 1e-4, 1, between; a queue the
 * next covers whole; a foreign CalcMotion; invalid handles), element flags,
 * look-at elements and pairs, world matrices, 53- and 64-bit precision control,
 * the statics not made yet, a skeleton over 256 bones, the early returns.
 * Recorded cases (--records): the calls a desktop build of the same game build
 * recorded in the Markets replay (FFXI_KZPOSE_DUMP): the bytes the native code
 * read before writing them, every other byte of the pages touched 0xa5, the
 * actor's calls answered as they were.
 *
 * --fast (tools/build_wii.py kzposefast-test): level 2 (host/kzpose_fast.c,
 * single precision) in level 1's place. The integers and every word that is not
 * a float the game computes are compared exactly as above; the floats (the work
 * arrays, the KzObject's lists' weights, the bone matrices) by kzpose_tol_group
 * / kzpose_tol_mats: a bone matrix's word within KZF_BOUND_ACTOR_ULPS ulps of
 * the largest magnitude of its row over the actor's matrices, a work entry's
 * within KZF_BOUND_WORK_ULPS of its part's largest, on the recorded calls and
 * on a second synthetic set of moderate values (the first's awkward words
 * cancel: its floats are reported, its integers compared). --bench n: each
 * recorded call run n times by the translation, level 1 and level 2, timed.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <unistd.h>

#include <time.h>

#include "build.h"
#include "funcs.h"
#include "kzpose.h"
#include "kzpose_core.h"
#include "kzpose_guest.h"
#include "runtime.h"

/*
 * the runtime's part the translated functions (and host/kzpose.c's dry check)
 * use
 */
uint32_t rt_reloc_delta;
/* guest.h declares it volatile; __typeof__ keeps the type without the word */
__typeof__(rt_lock_contended) rt_lock_contended;
void rt_safepoint(void)
{
}
const GuestFn rt_orig_kz_pose = f_1002a140_body;
uint64_t rt_monotonic_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int g_fail;
/* --fast: level 2 against the translation, within the tolerance */
static int g_fast;
static int g_bench; /* --bench n: the recorded calls timed n times each way */
/*
 * --bench-only k: only the translation (0), level 1 (1), level 2 (2), nothing
 * (3): counts
 */
static int g_bench_only = -1;
/*
 * --fast's bounds: a bone matrix's word within this many ulps of the largest
 * magnitude of its row over the actor's matrices (2^-18 of the actor's scale
 * and place: under 4 mm at 1000 units from the zone's origin, microns on a
 * limb)
 */
#define KZF_BOUND_ACTOR_ULPS 64.0
/*
 * and the work arrays' (a rotation, translation or scale within this many ulps
 * of its largest component)
 */
#define KZF_BOUND_WORK_ULPS 64.0
/*
 * --fused: the game's code built with contraction, as the Wii's DOL: ulps
 * counted, not failed
 */
static int g_fused;
static uint32_t g_fused_words, g_fused_nan, g_fused_ulp1, g_fused_ulp16,
	g_fused_max;
/* where a case is, for the crash handler (atomic: a signal reads it) */
static const char *g_where = "start";
static void fail(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stdout, fmt, ap);
	va_end(ap);
	fputc('\n', stdout);
	g_fail++;
}

/* memory */
static int map_at(uint32_t a, uint32_t n)
{
#if defined(MAP_FIXED_NOREPLACE)
	void *p = mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
		       0);
	if (p == (void *)(uintptr_t)a)
		return 1;
	if (p != MAP_FAILED)
		munmap(p, n);
#endif
	void *q = mmap((void *)(uintptr_t)a, n, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (q == (void *)(uintptr_t)a)
		return 1;
	if (q != MAP_FAILED)
		munmap(q, n);
	return 0;
}

/*
 * The image's pages posing touches on 2026-11-02: .rdata's constants, .data's
 * scale of ones, and .bss from CalcMotion's statics to the resource manager.
 */
#define IMG_N 3
static const uint32_t g_img[IMG_N][2] = { { 0x1032a000u, 0x2000u },
					  { 0x10352000u, 0x1000u },
					  { 0x10457000u, 0x2d000u } };
#define HEAP 0x20000000u
#define HEAP_N 0x00800000u
#define STACK_N 0x10000u
static uint32_t g_stack = 0x28000000u;
static uint32_t g_heap_top;

static inline void *P(uint32_t a)
{
	return (void *)(uintptr_t)a;
}

/*
 * the regions compared: the image's areas and the heap used (synthetic) or the
 * pages touched (recorded)
 */
#define RG_MAX 4096
static uint32_t g_rg[RG_MAX][2];
static int g_rg_n;
static uint8_t *g_save, *g_after;
static uint32_t g_save_cap;

static uint32_t rg_bytes(void)
{
	uint32_t n = 0;

	for (int i = 0; i < g_rg_n; ++i)
		n += g_rg[i][1];
	return n;
}
static void rg_copy_out(uint8_t *dst)
{
	for (int i = 0; i < g_rg_n; ++i) {
		memcpy(dst, P(g_rg[i][0]), g_rg[i][1]);
		dst += g_rg[i][1];
	}
}
static void rg_copy_in(const uint8_t *src)
{
	for (int i = 0; i < g_rg_n; ++i) {
		memcpy(P(g_rg[i][0]), src, g_rg[i][1]);
		src += g_rg[i][1];
	}
}

/* the stand-ins: calls logged, answers by the case */
struct kz_call {
	uint32_t what, ecx, ret, a0, a1, a2, eax;
};
#define CALLS_MAX 256
struct kz_log {
	struct kz_call c[CALLS_MAX];
	int n;
};
static struct kz_log *g_log;

static void log_call(uint32_t what, const Guest *g, unsigned int nargs,
		     uint32_t eax)
{
	if (getenv("KZT_DEBUG"))
		fprintf(stderr, "call %u ecx %08x esp %08x ret %08x\n", what,
			g->ecx, g->esp, rd32(g->esp));
	if (!g_log || g_log->n >= CALLS_MAX)
		return;
	struct kz_call *c = &g_log->c[g_log->n++];

	c->what = what;
	c->ecx = g->ecx;
	c->ret = rd32(g->esp);
	c->a0 = nargs > 0 ? rd32(g->esp + 4u) : 0,
	c->a1 = nargs > 1 ? rd32(g->esp + 8u) : 0;
	c->a2 = nargs > 2 ? rd32(g->esp + 12u) : 0;
	c->eax = eax;
}
static void ret_n(Guest *g, uint32_t eax, unsigned int argbytes)
{
	g->eax = eax;
	g->esp += 4u + argbytes;
}

/* the answers of a synthetic case's actor */
#define VT 0x30000000u
#define FOREIGN_QUE_CALC 0x30000038u
static struct {
	uint32_t v320, v328[4], sp;
	/* +0x328's by its call site: the same for the dry check's second run */
	uint32_t status_xor;
} g_actor;

/* the recorded case's guest calls */
static uint32_t g_rec_calls[64][2], g_rec_call_n, g_rec_call_k;
static int g_replay;

/*
 * f_1002a140's call sites whose callee takes an argument (the actor's +0x328):
 * 1 + which, 0 another
 */
static int site_328(uint32_t ret)
{
	uint32_t f = FFXI_WRAP_KZ_POSE;

	return ret == f + 0x43u ? 1 :
	       ret == f + 0x51u ? 2 :
	       ret == f + 0x61u ? 3 :
	       ret == f + 0x74u ? 4 :
				  0;
}
static int one_arg_site(uint32_t ret)
{
	return site_328(ret) != 0;
}

/*
 * KzObject::LookAt (thiscall: the point, the status, the place; ret 0xc): marks
 * LookAt's state and an element's rotation from the root's matrix (which pass 0
 * made)
 */
void f_1002ac60(Guest *g)
{
	log_call(1, g, 3, 0);
	uint32_t obj = g->ecx, m0 = rd32(FFXI_KZ_MATS);

	wr32(obj + 0xb0u, rd32(g->esp + 4u) ^ rd32(g->esp + 8u));
	wr32(obj + 0xb4u, m0 ? rd32(m0 + 0x30u) : 0);
	uint32_t a = FFXI_KZ_WORK_A + 0x34u;

	wrf32(a, rdf32(a) + (m0 ? rdf32(m0 + 0x34u) : 0.25f));
	ret_n(g, 0x1234u, 12);
}
/* XiActor::GetGameStatus (thiscall, no arguments) */
void f_10084390(Guest *g)
{
	uint32_t v = rd32(g->ecx + 0x70u) ^ g_actor.status_xor;

	log_call(2, g, 1, v); /* (a0: what was pushed for LookAt before it) */
	ret_n(g, v, 0);
}
/*
 * f_10034b80 (thiscall: the element; ret 4): marks the elements from it done
 * and a matrix word
 */
void f_10034b80(Guest *g)
{
	log_call(3, g, 1, 0);
	uint32_t from = rd32(g->esp + 4u), skd = rd32(FFXI_KZ_SKD),
		 n = skd ? rd16(skd + 0x32u) : 0;
	for (uint32_t i = from; i < n && i < KZPOSE_MAX_BONES; ++i) {
		wr32(FFXI_KZ_DONE + 4u * i, 1);
		uint32_t m = rd32(FFXI_KZ_MATS) + (i << 6);

		wrf32(m + 4u, rdf32(m + 4u) * 0.5f + 1.0f);
	}
	ret_n(g, from, 4);
}
/* the CRT's atexit (cdecl) */
void f_10314ac6(Guest *g)
{
	log_call(4, g, 1, 0);
	ret_n(g, 0, 0);
}

static GuestFn find_fn(uint32_t a)
{
	unsigned int lo = 0, hi = kz_guest_fn_count;

	while (lo < hi) {
		unsigned int m = (lo + hi) / 2;

		if (kz_guest_fns[m].a == a)
			return kz_guest_fns[m].f;
		if (kz_guest_fns[m].a < a)
			lo = m + 1;
		else
			hi = m;
	}
	if (a == FFXI_KZ_LOOKAT)
		return f_1002ac60;
	if (a == FFXI_KZ_GAME_STATUS)
		return f_10084390;
	if (a == FFXI_KZ_LOOKAT_REST)
		return f_10034b80;
	return NULL;
}

void rt_call_indirect(Guest *g, uint32_t t)
{
	GuestFn f = find_fn(t);

	if (f) {
		f(g);
		return;
	}
	uint32_t ret = rd32(g->esp);

	if (g_replay) {
		if (g_rec_call_k >= g_rec_call_n ||
		    g_rec_calls[g_rec_call_k][0] != t) {
			fail("  a call to %08x (from %08x) the record does not have there",
			     t, ret);
			ret_n(g, 0, one_arg_site(ret) ? 4 : 0);
			return;
		}
		uint32_t eax = g_rec_calls[g_rec_call_k++][1];

		log_call(10, g, one_arg_site(ret), eax);
		ret_n(g, eax, one_arg_site(ret) ? 4 : 0);
		return;
	}
	switch (t) {
	case VT + 0x320u:
		log_call(11, g, 0, g_actor.v320);
		ret_n(g, g_actor.v320, 0);
		return;
	case VT + 0x328u: {
		uint32_t v = g_actor.v328[(site_328(ret) + 3) & 3];

		log_call(12, g, 1, v);
		ret_n(g, v, 4);
		return;
	}
	case VT + 0x3d8u:
		log_call(13, g, 0, g_actor.sp);
		ret_n(g, g_actor.sp, 0);
		return;
	case FOREIGN_QUE_CALC: {
		/*
		 * another queue class's CalcMotion (ret 0x10): a mark in the
		 * buffer's second entry
		 */
		log_call(14, g, 4, 0);
		uint32_t buf = rd32(g->esp + 12u);

		wr32(buf + 0x34u, 0x3f000000u ^ g->ecx);
		ret_n(g, 0, 0x10);
		return;
	}
	}
	fprintf(stdout, "%s: no function at %08x (from %08x)\n", __func__, t,
		ret);
	exit(2);
}

void rt_fatal(Guest *g, uint32_t addr, const char *what)
{
	(void)g;
	fprintf(stdout, "%s at %08x: %s\n", __func__, addr, what);
	exit(2);
}

/* the native side */
static struct kzpose_env g_env;
static struct kzpose_stats g_st;

static void native_wrap(Guest *g)
{
	kzpose_run(g, &g_env, &g_st);
}
static void native_bones(Guest *g)
{
	kzpose_bones_run(g, &g_env, &g_st);
}
static struct kzpose_fast_work *g_fw;
static void native_fast(Guest *g)
{
	kzpose_run_fast(g, &g_env, &g_st, g_fw);
}

/*
 * --fast: the case's float words (its KzObject, matrices and bones), measured
 * apart; the rest exact
 */
static uint32_t g_tc_obj, g_tc_mats, g_tc_n;
static struct kzpose_tol g_tol_m,
	g_tol_w; /* the current set's (synthetic, recorded) */
static uint32_t g_tol_exact; /* cases with an exact word different */
static uint32_t g_fast_cases; /* cases level 2 posed itself */

static int tc_float(uint32_t a)
{
	if (a - FFXI_KZ_WORK_A < KZPOSE_MAX_BONES * 0x34u ||
	    a - FFXI_KZ_WORK_B < KZPOSE_MAX_BONES * 0x34u)
		return 1;
	if (g_tc_mats && a - g_tc_mats < g_tc_n * 64u)
		return 1;
	uint32_t o = a - g_tc_obj;

	return g_tc_obj && o >= 0x30u && o < 0x30u + 7u * 0x14u &&
	       (o - 0x30u) % 0x14u == 0;
}

/*
 * the game's word at guest address a, from g_after (the regions' bytes in
 * order)
 */
static int g_rg_last;
static uint32_t after_word(uint32_t a, int *ok)
{
	for (int k = 0; k < g_rg_n; ++k) {
		int i = (g_rg_last + k) % g_rg_n;

		if (a - g_rg[i][0] < g_rg[i][1] &&
		    a + 4u - g_rg[i][0] <= g_rg[i][1]) {
			uint32_t o = 0;

			for (int j = 0; j < i; ++j)
				o += g_rg[j][1];
			o += a - g_rg[i][0];
			g_rg_last = i;
			const uint8_t *b = g_after + o;
			*ok = 1;
			return (uint32_t)b[0] | (uint32_t)b[1] << 8 |
			       (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
		}
	}
	*ok = 0;
	return 0;
}

/*
 * the floats by groups: the work entries' parts, the matrices' rows, the lists'
 * weights
 */
static void tc_measure(void)
{
	static const unsigned int part[4][2] = {
		{ 0, 4 }, { 4, 3 }, { 7, 3 }, { 10, 3 }
	};
	uint32_t a[4], b[4];
	int ok = 1;

	for (int arr = 0; arr < 2; ++arr) {
		uint32_t base = arr ? FFXI_KZ_WORK_B : FFXI_KZ_WORK_A;

		for (uint32_t e = 0; e < KZPOSE_MAX_BONES; ++e)
			for (int p = 0; p < 4; ++p) {
				for (unsigned int k = 0; k < part[p][1]; ++k) {
					uint32_t at = base + e * 0x34u +
						      4u * (part[p][0] + k);
					a[k] = after_word(at, &ok);
					b[k] = rd32(at);
				}
				kzpose_tol_group(&g_tol_w, a, b, part[p][1]);
			}
	}
	{
		static uint32_t ga[KZPOSE_MAX_BONES * 16u],
			gb[KZPOSE_MAX_BONES * 16u];
		int all = 1;

		for (uint32_t k = 0; g_tc_mats && k < g_tc_n * 16u; ++k) {
			uint32_t at = g_tc_mats + 4u * k;

			ga[k] = after_word(at, &ok), gb[k] = rd32(at),
			all &= ok;
		}
		if (g_tc_mats && all)
			kzpose_tol_mats(&g_tol_m, ga, gb, g_tc_n);
	}
	for (uint32_t l = 0; g_tc_obj && l < 7u; ++l) {
		uint32_t at = g_tc_obj + 0x30u + 0x14u * l;

		a[0] = after_word(at, &ok);
		b[0] = rd32(at);
		if (ok)
			kzpose_tol_group(&g_tol_w, a, b, 1);
	}
}

static void env_make(void)
{
	struct kzpose_env *e = &g_env;

	e->static_init = FFXI_KZ_STATIC_INIT,
	e->static_quat = FFXI_KZ_STATIC_QUAT,
	e->static_zero = FFXI_KZ_STATIC_ZERO;
	e->ones3 = FFXI_KZ_ONES3, e->count = FFXI_KZ_COUNT,
	e->flags = FFXI_KZ_FLAGS, e->work_a = FFXI_KZ_WORK_A;
	e->work_b = FFXI_KZ_WORK_B, e->mats = FFXI_KZ_MATS,
	e->skd = FFXI_KZ_SKD, e->done = FFXI_KZ_DONE;
	e->res_mgr = FFXI_KZ_RES_MGR, e->c_one = FFXI_KZ_C_ONE,
	e->c_zero = FFXI_KZ_C_ZERO, e->c_eps = FFXI_KZ_C_EPS;
	e->d_one = FFXI_KZ_D_ONE, e->d_zero = FFXI_KZ_D_ZERO,
	e->elem_find = FFXI_KZ_ELEM_FIND;
	e->game_status = FFXI_KZ_GAME_STATUS, e->lookat = FFXI_KZ_LOOKAT,
	e->lookat_rest = FFXI_KZ_LOOKAT_REST;
	e->prepare = FFXI_KZ_PREPARE, e->calc_motion = FFXI_KZ_CALC_MOTION,
	e->que_calc = FFXI_KZ_QUE_CALC;
	e->local = FFXI_KZ_LOCAL, e->bones = FFXI_KZ_BONES,
	e->ret_base = FFXI_WRAP_KZ_POSE;
}

/* the constants, as the image has them */
static void constants(void)
{
	wr32(FFXI_KZ_C_ONE, 0x3f800000u), wr32(FFXI_KZ_C_ZERO, 0),
		wr32(FFXI_KZ_C_EPS, 0x38d1b717u);
	wr64(FFXI_KZ_D_ONE, 0x3ff0000000000000ull);
	wr64(FFXI_KZ_D_ZERO, 0);
	for (uint32_t i = 0; i < 12u; i += 4u)
		wr32(FFXI_KZ_ONES3 + i, 0x3f800000u);
}

/*
 * one case: the translation, then the native code, from the same state;
 * compared
 */
static struct kz_log g_log_game, g_log_native;
static uint64_t g_bytes_compared, g_cases, g_cases_diff;
/*
 * what run_case runs: the game's function, and in its place the native code
 * (f_1002a140 through its wrap)
 */
static GuestFn g_game_fn = f_1002a140_body, g_native_fn = native_wrap;
/*
 * g_native_fn is host/kzpose.c's dry check: the game's run, then the native one
 * (its calls twice)
 */
static int g_dry_pass;
/* the caller's words compared (f_100347d0's own arguments are its locals) */
static uint32_t g_args_cmp = KZPOSE_ARG_WORDS;

static int run_case(const Guest *g0, const char *what)
{
	uint32_t n = rg_bytes();

	if (n > g_save_cap) {
		g_save = (uint8_t *)realloc(g_save, n),
		g_after = (uint8_t *)realloc(g_after, n), g_save_cap = n;
		if (!g_save || !g_after) {
			fprintf(stdout, "out of memory\n");
			exit(2);
		}
	}
	rg_copy_out(g_save);
	/*
	 * (the stack too, which the game's run changes: its arguments' place
	 * holds the pairs' bytes after; not compared)
	 */
	static uint8_t stack[STACK_N];

	memcpy(stack, P(g_stack), STACK_N);
	static char where[2][96];

	snprintf(where[0], sizeof(where[0]), "the game's run of %s", what);
	snprintf(where[1], sizeof(where[1]), "the native run of %s", what);
	__atomic_store_n(&g_where, where[0], __ATOMIC_RELAXED);
	/* the translation */
	Guest gg = *g0;

	memset(&g_log_game, 0, sizeof(g_log_game));
	g_log = &g_log_game;
	g_rec_call_k = 0;
	rt_wrap_kz_pose = NULL;
	g_game_fn(&gg);
	rg_copy_out(g_after);
	/*
	 * (the caller's words, the return address and the arguments, which the
	 * function writes into, are compared)
	 */
	uint32_t args_game[KZPOSE_ARG_WORDS];

	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		args_game[i] = rd32(g0->esp + 4u * i);
	rg_copy_in(g_save);
	memcpy(P(g_stack), stack, STACK_N);
	/* the native code */
	Guest gn = *g0;

	memset(&g_log_native, 0, sizeof(g_log_native));
	g_log = &g_log_native;
	g_rec_call_k = 0;
	__atomic_store_n(&g_where, where[1], __ATOMIC_RELAXED);
	g_native_fn(&gn);
	__atomic_store_n(&g_where, "between", __ATOMIC_RELAXED);
	rt_wrap_kz_pose = NULL;
	g_log = NULL;
	g_cases++;
	int bad = 0;

	for (uint32_t i = 0; i < g_args_cmp; ++i)
		if (rd32(g0->esp + 4u * i) != args_game[i]) {
			fail("%s: the caller's word %u (esp+%u): game %08x native %08x",
			     what, i, 4u * i, args_game[i],
			     rd32(g0->esp + 4u * i));
			bad = 1;
		}
	if (gg.eax != gn.eax || gg.esp != gn.esp || gg.ebx != gn.ebx ||
	    gg.esi != gn.esi || gg.edi != gn.edi || gg.ebp != gn.ebp ||
	    gg.top != gn.top || gg.fcw != gn.fcw) {
		fail("%s: registers: game eax %08x esp %08x ebx %08x esi %08x edi %08x ebp %08x top %u, native eax %08x esp %08x ebx %08x esi %08x edi %08x ebp %08x top %u",
		     what, gg.eax, gg.esp, gg.ebx, gg.esi, gg.edi, gg.ebp,
		     gg.top, gn.eax, gn.esp, gn.ebx, gn.esi, gn.edi, gn.ebp,
		     gn.top);
		bad = 1;
	}
	/*
	 * (the dry check makes the game's calls, then the native code's: twice
	 * the game's, or once when it skipped)
	 */
	int twice = g_dry_pass && g_log_native.n == 2 * g_log_game.n &&
		    !memcmp(g_log_game.c, g_log_native.c,
			    sizeof(struct kz_call) * (size_t)g_log_game.n) &&
		    !memcmp(g_log_game.c, g_log_native.c + g_log_game.n,
			    sizeof(struct kz_call) * (size_t)g_log_game.n);
	if (!twice && (g_log_game.n != g_log_native.n ||
		       memcmp(g_log_game.c, g_log_native.c,
			      sizeof(struct kz_call) * (size_t)g_log_game.n))) {
		int k = 0;

		while (k < g_log_game.n && k < g_log_native.n &&
		       !memcmp(&g_log_game.c[k], &g_log_native.c[k],
			       sizeof(struct kz_call)))
			k++;
		const struct kz_call *a = &g_log_game.c[k],
				     *b = &g_log_native.c[k];
		fail("%s: the calls differ at %d of %d/%d: game %u ecx %08x ret %08x %08x %08x %08x, native %u ecx %08x ret %08x %08x %08x %08x",
		     what, k, g_log_game.n, g_log_native.n, a->what, a->ecx,
		     a->ret, a->a0, a->a1, a->a2, b->what, b->ecx, b->ret,
		     b->a0, b->a1, b->a2);
		bad = 1;
	}
	/*
	 * the memory, region by region (--fused: word by word, a float's
	 * distance in ulps counted, nothing failed)
	 */
	const uint8_t *s = g_after;
	int shown = 0;

	if (g_fused) {
		for (int i = 0; i < g_rg_n; ++i, s += g_rg[i - 1][1])
			for (uint32_t j = 0; j + 4u <= g_rg[i][1]; j += 4u) {
				uint32_t a = (uint32_t)s[j] | s[j + 1] << 8 |
					     s[j + 2] << 16 |
					     (uint32_t)s[j + 3] << 24;
				uint32_t b = rd32(g_rg[i][0] + j);

				if (a == b)
					continue;
				bad = 1;
				g_fused_words++;
				/*
				 * (two NaNs: which one's payload comes through
				 * where two meet, as the operands' order; no
				 * ulps)
				 */
				if ((a & 0x7fffffffu) > 0x7f800000u &&
				    (b & 0x7fffffffu) > 0x7f800000u) {
					g_fused_nan++;
					continue;
				}
				uint32_t d = ~0u;

				if ((a ^ b) < 0x80000000u)
					d = a > b ? a - b : b - a;
				if (d <= 1u)
					g_fused_ulp1++;
				else if (d <= 16u)
					g_fused_ulp16++;
				if (d != ~0u && d > g_fused_max)
					g_fused_max = d;
			}
		g_cases++;
		if (bad)
			g_cases_diff++;
		return !bad;
	}
	int tol = g_fast && !g_dry_pass;

	if (tol)
		tc_measure();
	for (int i = 0; i < g_rg_n; ++i) {
		const uint8_t *m = (const uint8_t *)P(g_rg[i][0]);

		for (uint32_t j = 0; j < g_rg[i][1]; ++j)
			if (s[j] != m[j]) {
				if (tol && tc_float((g_rg[i][0] + j) & ~3u))
					continue; /* (measured by tc_measure) */
				if (shown++ < 4) {
					uint32_t a = (g_rg[i][0] + j) & ~3u,
						 o = a - g_rg[i][0];
					fail("%s: byte %08x: game %02x native %02x (word game %08x native %08x)",
					     what, g_rg[i][0] + j, s[j], m[j],
					     o + 4 <= g_rg[i][1] ?
						     (uint32_t)s[o] |
							     s[o + 1] << 8 |
							     s[o + 2] << 16 |
							     (uint32_t)s[o + 3]
								     << 24 :
						     0,
					     rd32(a));
				}
				bad = 1;
			}
		g_bytes_compared += g_rg[i][1];
		s += g_rg[i][1];
	}
	if (bad)
		g_cases_diff++;
	if (tol && bad)
		g_tol_exact++;
	return !bad;
}

/* synthetic cases */
static uint64_t g_rng;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 7;
	g_rng ^= g_rng << 17;
	return (uint32_t)(g_rng >> 16);
}
static uint32_t rn(uint32_t n)
{
	return n ? rnd() % n : 0;
}
static float rf(float lo, float hi)
{
	return lo + (hi - lo) * (float)(rnd() & 0xffffff) / 16777216.0f;
}
/*
 * --fast's second synthetic set: moderate values only (no 1e-30, -3.5e7 or
 * random words), where a float's error against the game's is a rounding's, not
 * a cancellation of huge random terms
 */
static int g_tame;
/*
 * --fast's flags-over-the-KzObject set: a skeleton of 1-4 elements whose flags
 * end just below the KzObject's list 4 weight, so that a channel's element at
 * the count (every motion's first) has its flag byte in that weight's low byte,
 * which level 1 writes (list 4's CalcMotion) before lists 3-0 read it: level 2
 * must leave such a call to level 1
 */
static int g_flags_over;
/* a float, now and then one of the awkward ones */
static float rfx(float lo, float hi)
{
	if (g_tame)
		return rn(32) == 0 ? (rn(2) ? 0.0f : -0.0f) : rf(lo, hi);
	switch (rn(64)) {
	case 0:
		return -0.0f;
	case 1:
		return 0.0f;
	case 2:
		return 1e-30f;
	case 3:
		return -3.5e7f;
	default:
		return rf(lo, hi);
	}
}
static void wf(uint32_t a, float v)
{
	wrf32(a, v);
}

/*
 * a random word that is not a NaN or an infinity as a float
 */
static uint32_t rword(void)
{
	if (g_tame) {
		float f = rf(-2.0f, 2.0f);
		uint32_t u;

		memcpy(&u, &f, 4);
		return u;
	}
	uint32_t v = rnd();

	return (v & 0x7f800000u) == 0x7f800000u ? v ^ 0x40000000u : v;
}

static uint32_t halloc(uint32_t n)
{
	uint32_t a = g_heap_top;

	g_heap_top += (n + 15u) & ~15u;
	if (g_heap_top > HEAP + HEAP_N) {
		fprintf(stdout, "the test's heap is full\n");
		exit(2);
	}
	for (uint32_t i = 0; i < n; i += 4u)
		wr32(a + i, rword());
	return a;
}

/*
 * a resource: a slot in the manager's table naming obj, whose root it is
 * (f_10071060 valid unless broken)
 */
static uint32_t g_mgr, g_slots;
static uint32_t resource(uint32_t obj, int broken)
{
	uint32_t slot = g_mgr + 8u + 4u * g_slots++;

	wr32(slot, obj);
	wr32(obj + 0x28u, slot);
	wr32(obj + 0x1cu, broken ? 1u : 0u);
	return slot;
}

struct kz_mod {
	uint32_t slot, obj;
	int frames;
};

/*
 * the resource manager's table's last address (f_100741e0: a slot whose object
 * is within the table is a free one)
 */
#define MGR_HI 0x40004u
/* past the table: room for a motion at the table's last address, MGR_HI */
#define MGR_RESERVE 0x40000u
static uint32_t g_mod_at; /* the next motion's address, when not 0 (once) */

static struct kz_mod make_mod(uint32_t nb, int allow_add)
{
	struct kz_mod m;
	uint32_t nch = 1u + rn(nb + 3u);
	int frames = 2 + (int)rn(14);
	uint32_t keys0 = nch * 21u, ncomp = nch * 10u;
	uint32_t size = 0x3au + (keys0 + ncomp * (uint32_t)frames) * 4u + 16u;

	if (g_mod_at && size > 0x40010u + MGR_RESERVE - MGR_HI)
		g_mod_at = 0;
	m.obj = g_mod_at ? g_mod_at : halloc(size);
	m.frames = frames;
	g_mod_at = 0;
	wr16(m.obj + 0x32u, (uint16_t)nch);
	uint32_t next = keys0;

	for (uint32_t c = 0; c < nch; ++c) {
		uint32_t ch = m.obj + 0x3au + c * 0x54u;
		/*
		 * the element (now and then one or two past the skeleton, whose
		 * flags the game reads and sets past the skeleton's; never past
		 * the work arrays, whose next word is the count)
		 */
		uint32_t eno = rn(8) ? rn(nb ? nb : 1) :
			       rn(2) ? nb + rn(2) :
				       rn(nb + 2u);
		if (g_flags_over && c == 0)
			eno = nb;
		wr32(ch, eno < KZPOSE_MAX_BONES ? eno : KZPOSE_MAX_BONES - 1u);
		for (int k = 0; k < 10; ++k) {
			uint32_t offa = ch + 4u +
					4u * (uint32_t)(k < 4 ? k :
							k < 7 ? k + 4 :
								k + 7);
			uint32_t defa = offa + (k < 4 ? 16u : 12u);

			if (rn(4) == 0)
				wr32(offa, 0);
			else {
				uint32_t off = next;

				for (int f = 0; f < frames; ++f)
					wf(m.obj + 0x3au +
						   (off + (uint32_t)f) * 4u,
					   k < 4  ? rfx(-1, 1) :
					   k < 7  ? rfx(-50, 50) :
					   g_tame ? rfx(0.5f, 2) :
						    rfx(0.2f, 3));
				next += (uint32_t)frames;
				/*
				 * the additive mark: rotation's and
				 * translation's components
				 */
				wr32(offa, off | ((allow_add && k < 7 &&
						   rn(10) == 0) ?
							  0x80000000u :
							  0));
			}
			wf(defa, k < 4 ? rfx(-1, 1) :
				 k < 7 ? rfx(-5, 5) :
					 rfx(0.5f, 2));
		}
	}
	m.slot = resource(m.obj, rn(16) == 0);
	return m;
}

static uint32_t g_que_vt;
static uint32_t g_case_w, g_case_E, g_case_nb,
	g_case_pairs; /* for the bone passes' own cases (bones_cases) */
static uint32_t g_bones_cases;
static int bones_cases(int idx);

static int synthetic(int idx)
{
	g_heap_top = HEAP;
	g_slots = 0;
	g_mgr = halloc(0x40010u + MGR_RESERVE);
	/*
	 * now and then the first motion at the table's last address: a handle
	 * to it is not valid (f_100741e0's v > hi)
	 */
	g_mod_at = idx % 7 == 4 ? g_mgr + MGR_HI : 0;
	wr32(FFXI_KZ_RES_MGR, g_mgr);
	constants();
	g_que_vt = halloc(0x40);
	wr32(g_que_vt + 0x38u, FFXI_KZ_QUE_CALC);
	uint32_t foreign_vt = halloc(0x40);

	wr32(foreign_vt + 0x38u, FOREIGN_QUE_CALC);
	/* the image's areas: garbage, the statics made (mostly) */
	for (int r = 0; r < IMG_N; ++r)
		for (uint32_t a = g_img[r][0]; a < g_img[r][0] + g_img[r][1];
		     a += 4u)
			if (a < FFXI_KZ_C_ZERO - 0x40u ||
			    a > FFXI_KZ_D_ZERO + 0x40u)
				wr32(a, rn(3) ? 0 : rword());
	constants();
	wr32(FFXI_KZ_RES_MGR, g_mgr);
	for (uint32_t i = 0; i < KZPOSE_MAX_BONES * 0x34u; i += 4u) {
		wf(FFXI_KZ_WORK_A + i, rfx(-2, 2));
		wf(FFXI_KZ_WORK_B + i, rfx(-2, 2));
	}
	for (uint32_t i = 0; i < KZPOSE_MAX_BONES; ++i)
		wr32(FFXI_KZ_DONE + 4u * i, rn(2));
	wr8(FFXI_KZ_STATIC_INIT, rn(40) ? 1 : 0);
	for (uint32_t i = 0; i < 16u; i += 4u)
		wf(FFXI_KZ_STATIC_QUAT + i, i == 12 ? 1.0f :
					    rn(3)   ? 0.0f :
						      rf(-0.1f, 0.1f));
	for (uint32_t i = 0; i < 12u; i += 4u)
		wf(FFXI_KZ_STATIC_ZERO + i, rn(3) ? 0.0f : rf(-1, 1));

	/* the skeleton */
	uint32_t nb = idx % 97 == 50 ? 300u :
		      idx % 13 == 7  ? 1u + rn(255) :
				       1u + rn(48);
	if (idx % 101 == 3)
		nb = 0;
	if (g_flags_over)
		nb = 1u + rn(4);
	if (nb > KZPOSE_MAX_BONES)
		wr32(FFXI_KZ_STATIC_QUAT,
		     /*
		      * (CalcMotion's reset of entry 256 writes it over the
		      * count: 0 ends its loop)
		      */
		     0);
	uint32_t skd = halloc(0x34u + nb * 30u + 0x80u * 26u + 8u);

	wr16(skd + 0x32u, (uint16_t)nb);
	for (uint32_t i = 0; i < nb; ++i) {
		uint32_t b = skd + 0x34u + i * 30u;
		uint32_t par = i ? (rn(12)     ? rn(i) :
				    rn(5) == 0 ? i :
						 rn(nb)) :
				   rn(nb ? nb : 1);
		wr8(b, (uint8_t)par);
		int zero = rn(30) == 0;

		for (uint32_t c = 0; c < 4u; ++c)
			wf(b + 2u + 4u * c, zero ? 0.0f : rfx(-1, 1));
		for (uint32_t c = 0; c < 3u; ++c)
			wf(b + 0x12u + 4u * c, rfx(-3, 3));
	}
	uint32_t et = skd + 0x34u + nb * 30u;

	for (uint32_t id = 0; id < 0x80u; ++id) {
		int32_t v = rn(3) == 0	? 0 :
			    rn(10) == 0 ? -1 :
					  (int32_t)rn(nb ? nb : 1);
		/*
		 * (not element 254: a pair's target byte 0xfe is done[-2] as an
		 * int8, the pose globals' matrices pointer, which the game's
		 * pass 0 then clears and its own next matrix writes at 0)
		 */
		wr16(et + id * 26u + 4u,
		     (uint16_t)(int16_t)(v == 254 ? 253 : v));
	}
	uint32_t skd_slot = resource(skd, rn(20) == 0);

	/*
	 * (8 KB below the KzObject and its matrices: pass 1 copies a pair's
	 * matrix to mats + 64 x its target as an int8, down to -128, which
	 * elements 128 and over give; landing on the skeleton's count, it would
	 * send the game's own pass 2 past the image. Zeros, not the generator's
	 * words, so that the cases stay the same)
	 */
	for (uint32_t i = 0; i < 0x2000u; i += 4u)
		wr32(g_heap_top + i, 0);
	g_heap_top += 0x2000u;

	/*
	 * the KzObject: the element holder at +8, the motion manager at +0x24
	 */
	uint32_t obj = halloc(0x100);
	uint32_t E = obj + 8u;

	wr32(E + 4u, rn(50) ? skd_slot : 0);
	wr32(E + 8u, rn(50) ? 1u : 0);
	/*
	 * (in odd cases the elements' flags before the matrices, as the game's
	 * heap has them: the dry check's 256 bytes of flags then lie over the
	 * matrices)
	 */
	uint32_t fl = idx & 1 ? halloc(nb + 4u) : 0;
	uint32_t mats = halloc((nb ? nb : 1) * 64u);

	wr32(E + 0x0cu, mats);
	if (!fl)
		fl = halloc(nb + 4u);
	for (uint32_t i = 0; i < nb; ++i)
		wr8(fl + i,
		    (uint8_t)((rn(6) ? 0x80u : 0) | (rn(8) == 0 ? 0x40u : 0) |
			      (rn(5)	  ? 0 :
			       rn(4) == 0 ? 0x3fu :
					    1u + rn(2))));
	if (g_flags_over) {
		/*
		 * (the flags below the count over list 4's +8, which nothing
		 * reads; the count's over its weight, +0xc)
		 */
		fl = obj + 0x24u + 0x14u * 4u + 0x0cu - nb;
		for (uint32_t i = 0; i < nb; ++i)
			wr8(fl + i, (uint8_t)(0x80u | (rn(5) ? 0 : 1u)));
	}
	wr32(E + 0x14u, rn(50) || g_flags_over ? fl : 0);
	int nmods = 1 + (int)rn(4);
	struct kz_mod mods[4];

	for (int i = 0; i < nmods; ++i)
		mods[i] = make_mod(nb, 1);
	/*
	 * (no queue at all; or none on layers 0-4, only on 5 and 6, which
	 * CalcMotion's "any queue" does not count)
	 */
	int empty = rn(12) == 0 && !g_flags_over,
	    low_empty = rn(10) == 0 && !g_flags_over;
	for (uint32_t l = 0; l < 7u; ++l) {
		uint32_t list = obj + 0x24u + 0x14u * l;

		wr32(list + 4u, 0);
		uint32_t nq =
			empty || (low_empty && l < 5) ? 0 :
			l < 5 ? rn(3) + (l == 0 || (g_flags_over && l == 4) ?
						 1u :
						 0) :
				rn(4);
		uint32_t prev = 0;

		for (uint32_t q = 0; q < nq; ++q) {
			uint32_t que = halloc(0x50);

			wr32(que, rn(60) ? g_que_vt : foreign_vt);
			wr32(que + 4u, 0);
			const struct kz_mod *m = &mods[rn((uint32_t)nmods)];
			float w;

			switch (rn(7)) {
			case 0:
				w = 1.0f;
				break;
			case 1:
				w = 0.0f;
				break;
			case 2:
				w = 5e-5f;
				break;
			case 3:
				w = rn(2) ? 1e-4f : nextafterf(1e-4f, 0.0f);
				/* (CalcMotionData's eps, and just under) */
				break;
			default:
				w = rf(0, 1);
				break;
			}
			wf(que + 0x10u, w);
			wf(que + 0x1cu, rfx(0, 1));
			/*
			 * (at a key, between two, and now and then before the
			 * first: the whole part negative, the keys read before
			 * the component's own, in the channel table)
			 */
			float fr =
				rn(40) == 0 ?
					rf(-3, 0) :
				rn(4) == 0 ?
					(float)rn((uint32_t)m->frames - 1u) :
					rf(0, (float)(m->frames - 1) - 0.001f);
			wf(que + 0x24u, fr);
			wr32(que + 0x34u, rn(20) ? m->slot : 0);
			if (prev)
				wr32(prev + 4u, que);
			else
				wr32(list + 4u, que);
			prev = que;
		}
	}

	/* the actor and its answers */
	uint32_t actor = halloc(0x200);
	uint32_t avt = halloc(0x400);

	wr32(actor, avt);
	wr32(avt + 0x320u, VT + 0x320u), wr32(avt + 0x328u, VT + 0x328u),
		wr32(avt + 0x3d8u, VT + 0x3d8u);
	g_actor.v320 = rn(3) == 0 ? rnd() : rn(2) ? 0x12340000u : 0;
	for (int i = 0; i < 4; ++i)
		g_actor.v328[i] = rn(2) ? rnd() & 0xffffff00u : rnd();
	g_actor.sp = halloc(0x20);
	wr8(g_actor.sp + 0x10u, rn(4) == 0 ? 0xff : (uint8_t)rn(0x80));
	wr8(g_actor.sp + 6u, rn(4) == 0 ? 0xff : (uint8_t)rn(0x80));
	g_actor.status_xor = rnd();

	uint32_t w = halloc(64);

	for (uint32_t i = 0; i < 64u; i += 4u)
		wf(w + i, rfx(-4, 4));
	uint32_t look = rn(3) == 0 && !g_flags_over ? halloc(16) : 0;

	g_case_pairs = halloc(16);
	g_case_w = w;
	g_case_E = E;
	g_case_nb = nb;

	/*
	 * the guest's registers and stack: the return address, the five
	 * arguments
	 */
	Guest g0;

	memset(&g0, 0, sizeof(g0));
	g0.esp = g_stack + STACK_N - 0x200u;
	wr32(g0.esp, FFXI_WRAP_POSE + 0x2fu);
	wr32(g0.esp + 4u, actor), wr32(g0.esp + 8u, w),
		wr32(g0.esp + 12u, rnd()), wr32(g0.esp + 16u, look);
	wr32(g0.esp + 20u, rnd() & (rn(2) ? 0xffffffefu : 0xffffffffu));
	g0.ecx = obj, g0.eax = rnd(), g0.edx = rnd(), g0.ebx = rnd(),
	g0.esi = rnd(), g0.edi = rnd(), g0.ebp = rnd();
	g0.fcw = rn(4) ? 0x027f : 0x037f;
	g0.top = 0;

	g_rg_n = 0;
	for (int r = 0; r < IMG_N; ++r)
		g_rg[g_rg_n][0] = g_img[r][0], g_rg[g_rg_n][1] = g_img[r][1],
		g_rg_n++;
	g_rg[g_rg_n][0] = HEAP;
	g_rg[g_rg_n][1] = g_heap_top - HEAP;
	g_rg_n++;
	char what[64];

	snprintf(what, sizeof(what), "%s %d (%u bones)", "synthetic", idx, nb);
	g_tc_obj = obj;
	g_tc_mats = mats;
	g_tc_n = nb <= KZPOSE_MAX_BONES ? nb : 0;
	uint32_t fast0 = g_st.fast;
	int ok = run_case(&g0, what);

	g_fast_cases += g_st.fast - fast0;
	if (g_fast)
		return ok;
	/*
	 * the bone passes on their own (f_100347d0), from the state the call
	 * left: every pass's eax compared
	 */
	if (!g_dry_pass && !g_fused && rd32(E + 4u) && rd32(E + 8u) &&
	    rd32(E + 0x14u))
		ok &= bones_cases(idx);
	return ok;
}

/*
 * f_100347d0 against kzpose_bones_run: each pass, the limit 0 (all), one
 * within, the last, negative; the pairs
 */
static int bones_cases(int idx)
{
	GuestFn game = find_fn(FFXI_KZ_BONES), native = g_native_fn;

	if (!game)
		return fail("f_100347d0 is not among the translation's functions"),
		       0;
	g_game_fn = game;
	g_native_fn = native_bones;
	g_args_cmp = 1;
	int ok = 1;
	uint32_t nb = g_case_nb, np = nb < 128u ? nb : 128u;

	for (int c = 0; c < 4; ++c) {
		uint32_t limit;

		switch (rn(5)) {
		case 0:
			limit = 0;
			break;
		case 1:
			limit = nb ? nb - 1u : 0;
			break;
		case 2:
			limit = 0x80000000u | rnd();
			break;
		default:
			limit = rn(nb ? nb : 1);
			break;
		}
		uint32_t mode = rn(4), pairs = 0;

		if (np && rn(2)) {
			pairs = g_case_pairs;
			for (uint32_t j = 0; j < 2u; ++j) {
				wr8(pairs + j, (uint8_t)rn(np));
				wr8(pairs + 2u + j,
				    rn(3) ? (uint8_t)rn(np) : 0xffu);
			}
		}
		Guest g0;

		memset(&g0, 0, sizeof(g0));
		g0.esp = g_stack + STACK_N - 0x200u;
		wr32(g0.esp, FFXI_WRAP_KZ_POSE + 0x226u);
		wr32(g0.esp + 4u, g_case_w), wr32(g0.esp + 8u, limit),
			wr32(g0.esp + 12u, mode), wr32(g0.esp + 16u, pairs);
		wr32(g0.esp + 20u, rnd());
		g0.ecx = g_case_E, g0.eax = rnd(), g0.ebx = rnd(),
		g0.esi = rnd(), g0.edi = rnd(), g0.ebp = rnd();
		g0.fcw = rn(4) ? 0x027f : 0x037f;
		char what[96];

		snprintf(
			what, sizeof(what),
			"bones of synthetic %d (%u bones; pass %u, limit %08x, pairs %s)",
			idx, nb, mode, limit, pairs ? "yes" : "no");
		ok &= run_case(&g0, what);
		g_bones_cases++;
	}
	g_game_fn = f_1002a140_body, g_native_fn = native,
	g_args_cmp = KZPOSE_ARG_WORDS;
	return ok;
}

/* recorded cases */
static uint32_t get32(FILE *f, int *ok)
{
	uint8_t b[4];

	if (fread(b, 1, 4, f) != 4)
		return *ok = 0, 0;
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
	       (uint32_t)b[3] << 24;
}

/*
 * --bench: one recorded call run g_bench times by the translation, level 1 and
 * level 2, each from the same state
 */
static uint64_t g_bench_ns[3], g_bench_calls, g_bench_bones;
static void bench_case(const Guest *g0)
{
	uint32_t n = rg_bytes();

	if (n > g_save_cap) {
		g_save = (uint8_t *)realloc(g_save, n),
		g_after = (uint8_t *)realloc(g_after, n), g_save_cap = n;
		if (!g_save || !g_after) {
			fprintf(stdout, "out of memory\n");
			exit(2);
		}
	}
	rg_copy_out(g_save);
	static uint8_t stack[STACK_N];

	memcpy(stack, P(g_stack), STACK_N);
	GuestFn fns[3] = { f_1002a140_body, native_wrap, native_fast };
	struct kzpose_stats st0 = g_st;
	/*
	 * (--bench-only 3: the state put back alone, each run: what the others'
	 * counts include)
	 */
	for (int k = 0; k < 4; ++k)
		for (int r = 0; r < g_bench &&
				(g_bench_only < 0 ? k < 3 : g_bench_only == k);
		     ++r) {
			rg_copy_in(g_save);
			memcpy(P(g_stack), stack, STACK_N);
			Guest gg = *g0;

			g_log = NULL;
			g_rec_call_k = 0;
			rt_wrap_kz_pose = NULL;
			if (k == 3)
				continue;
			uint64_t t0 = rt_monotonic_ns();

			fns[k](&gg);
			g_bench_ns[k] += rt_monotonic_ns() - t0;
		}
	g_st = st0;
	g_bench_calls++;
	g_bench_bones += g_tc_n;
	rg_copy_in(g_save);
	memcpy(P(g_stack), stack, STACK_N);
}

static uint32_t g_pages[8192], g_npages;

static void unmap_pages(void)
{
	for (uint32_t i = 0; i < g_npages; ++i)
		munmap(P(g_pages[i]), 4096);
	g_npages = 0;
}

static int in_img(uint32_t page)
{
	for (int r = 0; r < IMG_N; ++r)
		if (page >= g_img[r][0] && page < g_img[r][0] + g_img[r][1])
			return 1;
	return 0;
}

static void records(const char *path, int *n_ok, int *n_run, int *n_skip)
{
	FILE *f = fopen(path, "rb");

	if (!f) {
		fail("cannot read %s", path);
		return;
	}
	static uint8_t data[1 << 20];

	for (int rec = 0;; ++rec) {
		char tag[4];

		if (fread(tag, 1, 4, f) != 4)
			break;
		if (memcmp(tag, "KZR1", 4)) {
			fail("%s: record %d: not a KZR1 record", path, rec);
			break;
		}
		int ok = 1;
		uint32_t rd = get32(f, &ok), ecx = get32(f, &ok),
			 esp = get32(f, &ok), fcw = get32(f, &ok);
		uint32_t stack[6];

		for (int i = 0; i < 6; ++i)
			stack[i] = get32(f, &ok);
		(void)esp;
		g_rec_call_n = get32(f, &ok);
		if (g_rec_call_n > 64u)
			ok = 0;
		for (uint32_t i = 0; ok && i < g_rec_call_n; ++i) {
			g_rec_calls[i][0] = get32(f, &ok);
			g_rec_calls[i][1] = get32(f, &ok);
		}
		uint32_t runs = get32(f, &ok);
		/*
		 * the runs are read twice: once to know the pages, once to fill
		 * them
		 */
		long at = ftell(f);

		for (uint32_t i = 0; ok && i < runs; ++i) {
			get32(f, &ok);
			uint32_t n = get32(f, &ok);

			if (fseek(f, (long)n, SEEK_CUR))
				ok = 0;
		}
		uint32_t np = get32(f, &ok);
		uint32_t pages[8192];

		if (np > 8192u)
			ok = 0;
		for (uint32_t i = 0; ok && i < np; ++i)
			pages[i] = get32(f, &ok);
		long end = ftell(f);

		if (!ok) {
			fail("%s: record %d: cut short", path, rec);
			break;
		}
		++*n_run;
		/*
		 * map the pages (0xa5 in every byte not recorded); the image's
		 * areas are mapped already
		 */
		int clash = rd != 0;

		for (uint32_t i = 0; i < np && !clash; ++i) {
			uint32_t pg = pages[i];

			if (in_img(pg)) {
				memset(P(pg), 0xa5, 4096);
				continue;
			}
			if ((pg >= g_stack && pg < g_stack + STACK_N) ||
			    !map_at(pg, 4096))
				clash = 1;
			else
				memset(P(pg), 0xa5, 4096),
					g_pages[g_npages++] = pg;
		}
		if (clash) {
			++*n_skip;
			unmap_pages();
			fseek(f, end, SEEK_SET);
			continue;
		}
		for (int r = 0; r < IMG_N; ++r)
			memset(P(g_img[r][0]), 0xa5, g_img[r][1]);
		fseek(f, at, SEEK_SET);
		for (uint32_t i = 0; ok && i < runs; ++i) {
			uint32_t a = get32(f, &ok), n = get32(f, &ok);

			while (n && ok) {
				uint32_t k = n < sizeof(data) ?
						     n :
						     (uint32_t)sizeof(data);
				if (fread(data, 1, k, f) != k)
					ok = 0;
				else {
					memcpy(P(a), data, k);
					a += k;
					n -= k;
				}
			}
		}
		fseek(f, end, SEEK_SET);
		/*
		 * the stack as the call had it: the return address and the five
		 * arguments
		 */
		Guest g0;

		memset(&g0, 0, sizeof(g0));
		g0.esp = g_stack + STACK_N - 0x200u;
		for (int i = 0; i < 6; ++i)
			wr32(g0.esp + 4u * (uint32_t)i, stack[i]);
		g0.ecx = ecx, g0.fcw = (uint16_t)fcw, g0.ebx = 0x11111111u,
		g0.esi = 0x22222222u, g0.edi = 0x33333333u;
		g0.ebp = 0x44444444u;
		g_rg_n = 0;
		for (int r = 0; r < IMG_N; ++r)
			g_rg[g_rg_n][0] = g_img[r][0],
			g_rg[g_rg_n][1] = g_img[r][1], g_rg_n++;
		for (uint32_t i = 0; i < g_npages && g_rg_n < RG_MAX; ++i)
			g_rg[g_rg_n][0] = g_pages[i], g_rg[g_rg_n][1] = 4096,
			g_rg_n++;
		char what[64];

		snprintf(what, sizeof(what), "record %d", rec);
		g_replay = 1;
		{
			uint32_t E = ecx + 8u, h = rd32(E + 4u),
				 skd = h ? rd32(h) : 0;
			g_tc_obj = ecx, g_tc_mats = rd32(E + 0x0cu),
			g_tc_n = skd ? rd16(skd + 0x32u) : 0;
			if (g_tc_n > KZPOSE_MAX_BONES)
				g_tc_n = 0;
		}
		if (g_bench)
			bench_case(&g0);
		uint32_t fast0 = g_st.fast;

		if (run_case(&g0, what))
			++*n_ok;
		g_fast_cases += g_st.fast - fast0;
		g_replay = 0;
		unmap_pages();
	}
	fclose(f);
}

/*
 * a fault names the address and the case (an address the test did not lay out:
 * a read the native code or the game's made that the case did not expect)
 */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
	char b[200];
	void *pc = NULL;
#if defined(__x86_64__) && defined(REG_RIP)
	pc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#else
	(void)uc;
#endif
	int n = snprintf(b, sizeof(b),
			 "kzpose-test: signal %d at address %p (pc %p) in %s\n",
			 sig, si->si_addr, pc,
			 __atomic_load_n(&g_where, __ATOMIC_RELAXED));
	if (write(1, b, (size_t)n) < 0)
		_exit(3);
	_exit(3);
}

/*
 * --fast: a set's measures, checked against the bounds (and reset). A group the
 * game left finite and level 2 did not (a NaN or an infinity of its own) fails
 * in every set: the measures skip non-finite words, so only this sees one
 */
static void fast_summary(const char *set, int cases,
			 const struct kzpose_stats *d)
{
	printf("kzpose-test: %s (level 2): %u of %d cases posed by level 2 (the rest given to level 1: look %u, prepare %u, big %u, motion %u, pairs %u, alias %u, channels %u, element %u, parent %u, flags %u); in double: normalise %u, lerp sign %u; cases with an exact word different %u; matrices %u words, %u different, largest %.2f ulps of the actor's row (%.2f of its own row, %u ulps, abs %.3g), non-finite rows %u (%u where the game's is finite, under 2^64); work %u words, %u different, largest %.2f ulps of the part (%u ulps, abs %.3g), non-finite %u (%u where the game's is finite)\n",
	       set, g_fast_cases, cases, d->fast_left[1], d->fast_left[2],
	       d->fast_left[3], d->fast_left[4], d->fast_left[5],
	       d->fast_left[6], d->fast_left[7], d->fast_left[8],
	       d->fast_left[9], d->fast_left[10], d->fast_norm_d, d->fast_dot_d,
	       g_tol_exact, g_tol_m.words, g_tol_m.diff, g_tol_m.max_aulp,
	       g_tol_m.max_gulp, g_tol_m.max_ulp, g_tol_m.max_abs,
	       g_tol_m.nonfinite, g_tol_m.nonfinite_new, g_tol_w.words,
	       g_tol_w.diff, g_tol_w.max_gulp, g_tol_w.max_ulp, g_tol_w.max_abs,
	       g_tol_w.nonfinite, g_tol_w.nonfinite_new);
	if (g_tol_m.nonfinite_new || g_tol_w.nonfinite_new)
		fail("%s: level 2 made a NaN or an infinity where the game's words are finite: %u matrix rows, %u work parts",
		     set, g_tol_m.nonfinite_new, g_tol_w.nonfinite_new);
	if (g_tol_exact)
		fail("%s: %u cases with an exact word different", set,
		     g_tol_exact);
	if (!g_fast_cases)
		fail("%s: level 2 posed no case", set);
	if (g_tol_m.max_aulp > KZF_BOUND_ACTOR_ULPS)
		fail("%s: a bone matrix's word %.2f ulps of its row's largest over the actor from the game's (bound %.0f)",
		     set, g_tol_m.max_aulp, KZF_BOUND_ACTOR_ULPS);
	if (g_tol_w.max_gulp > KZF_BOUND_WORK_ULPS)
		fail("%s: a work entry %.2f ulps of its part from the game's (bound %.0f)",
		     set, g_tol_w.max_gulp, KZF_BOUND_WORK_ULPS);
	memset(&g_tol_m, 0, sizeof(g_tol_m)),
		memset(&g_tol_w, 0, sizeof(g_tol_w)), g_tol_exact = 0,
						      g_fast_cases = 0;
}

int main(int argc, char **argv)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	const char *recs = NULL;
	int cases = 600;

	for (int i = 1; i < argc; ++i)
		if (!strcmp(argv[i], "--records") && i + 1 < argc)
			recs = argv[++i];
		else if (!strcmp(argv[i], "--cases") && i + 1 < argc)
			cases = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fused"))
			g_fused = 1;
		else if (!strcmp(argv[i], "--fast"))
			g_fast = 1;
		else if (!strcmp(argv[i], "--bench") && i + 1 < argc)
			g_bench = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--bench-only") && i + 1 < argc)
			g_bench_only = atoi(argv[++i]);
	for (int r = 0; r < IMG_N; ++r)
		if (!map_at(g_img[r][0], g_img[r][1]))
			return fprintf(stdout, "cannot map %08x\n",
				       g_img[r][0]),
			       2;
	if (!map_at(HEAP, HEAP_N) || !map_at(g_stack, STACK_N))
		return fprintf(stdout, "cannot map the heap or the stack\n"), 2;
	env_make();
	g_fw = kzpose_fast_new();
	if (!g_fw)
		return fprintf(stdout, "no memory\n"), 2;
	if (g_fast)
		g_native_fn = native_fast;

	/*
	 * level 2's lerp and normalise alone, where their exact decisions and
	 * shortcuts matter (kzpose_fast_unit)
	 */
	{
		struct kzpose_stats su;

		memset(&su, 0, sizeof(su));
		float o[4];
		/*
		 * the shorter-way test's double: a.w b.w + b.z a.z = 2^-23
		 * exactly, b.y a.y = -(2^-23 (1 + 2^-24 - 2^-47)), rounded in
		 * single to -2^-23: the single sum is 0 (not below 0), level
		 * 1's double sum -2^-47 + 2^-70 (below 0: b taken negated, so
		 * out.w is about 0, not about 1)
		 */
		const float a1[4] = { 0.0f, 1.0f - 1.0f / 16777216.0f, 1.0f,
				      1.0f };
		const float b1[4] = { 0.0f,
				      -(1.0f + 1.0f / 8388608.0f) / 8388608.0f,
				      -1.0f, 1.0f + 1.0f / 8388608.0f };
		kzpose_fast_unit(0, a1, b1, 0.5f, o, &su);
		if (!(fabsf(o[3]) < 0.25f) || su.fast_dot_d != 1u)
			fail("level 2's lerp: the shorter-way test not level 1's double where the single sum's sign is not certain (w %g, in double %u)",
			     o[3], su.fast_dot_d);
		/*
		 * t 1: b itself, even where the shorter way is b negated; just
		 * under 1: the blend, not b
		 */
		const float a2[4] = { 1.0f, 0.0f, 0.0f, 0.0f },
			    b2[4] = { -0.5f, 0.25f, 0.5f, -0.75f };
		kzpose_fast_unit(0, a2, b2, 1.0f, o, &su);
		if (memcmp(o, b2, 16))
			fail("level 2's lerp: t 1 is not b itself");
		kzpose_fast_unit(0, a2, b2, nextafterf(1.0f, 0.0f), o, &su);
		if (!memcmp(o, b2, 16) || !(o[0] > 0.0f))
			fail("level 2's lerp: t just under 1 is b (the blend, b negated, expected)");
		kzpose_fast_unit(0, a2, b2, 0.9995f, o, &su);
		if (!(fabsf(o[0] - (0.0005f * 1.0f + 0.5f * 0.9995f)) < 1e-6f))
			fail("level 2's lerp: t 0.9995 gives %g (expected %g)",
			     o[0], 0.0005f + 0.5f * 0.9995f);
		/*
		 * the normalise: squared lengths below 2^-100 (one that is 0 in
		 * single) and over 2^100 (an infinity in single) in double,
		 * unit length; a zero quaternion left as it is (no NaN, as
		 * level 1)
		 */
		const float q[4][4] = { { 1e-25f, 0.0f, 0.0f, 0.0f },
					{ 3e-16f, -4e-16f, 0.0f, 0.0f },
					{ 1e20f, 1e20f, 0.0f, 0.0f },
					{ 0.0f, -0.0f, 0.0f, 0.0f } };
		const float want[4][4] = { { 1.0f, 0.0f, 0.0f, 0.0f },
					   { 0.6f, -0.8f, 0.0f, 0.0f },
					   { 0.70710678f, 0.70710678f, 0.0f,
					     0.0f },
					   { 0.0f, -0.0f, 0.0f, 0.0f } };
		uint32_t nd0 = su.fast_norm_d;

		for (int k = 0; k < 4; ++k) {
			kzpose_fast_unit(1, q[k], NULL, 0.0f, o, &su);
			for (int i = 0; i < 4; ++i)
				if (!(fabsf(o[i] - want[k][i]) <= 1e-6f))
					fail("level 2's normalise, case %d: component %d %g (expected %g)",
					     k, i, o[i], want[k][i]);
		}
		if (su.fast_norm_d - nd0 != 4u)
			fail("level 2's normalise: %u of 4 cases outside [2^-100, 2^100] taken in double",
			     su.fast_norm_d - nd0);
#if !defined(FFXI_WII)
		/*
		 * the estimate off the Wii: frsqrte's special cases, within
		 * 3.5% elsewhere
		 */
		float inf = 1.0f / 0.0f;

		if (!(kzpose_fast_rsqrt_est(0.0f) == inf) ||
		    !(kzpose_fast_rsqrt_est(-0.0f) == -inf) ||
		    kzpose_fast_rsqrt_est(inf) != 0.0f ||
		    !isnan(kzpose_fast_rsqrt_est(-1.0f)) ||
		    !isnan(kzpose_fast_rsqrt_est(nanf(""))))
			fail("level 2's rsqrt estimate: not frsqrte's special cases (+-0 -> +-inf, inf -> 0, below 0 / NaN -> NaN)");
		for (float x = 1e-30f; x < 1e30f; x *= 3.7f)
			if (!(fabsf(kzpose_fast_rsqrt_est(x) * sqrtf(x) -
				    1.0f) < 0.035f))
				fail("level 2's rsqrt estimate at %g: %g", x,
				     kzpose_fast_rsqrt_est(x));
#endif
		printf("kzpose-test: level 2's lerp and normalise alone: the shorter way in double, t 1 and just under, the normalise's double outside [2^-100, 2^100] and a zero quaternion left, the estimate's special cases\n");
	}

	/* the switch's precision rule */
	if (kzpose_fcw_ok(0x007f) || !kzpose_fcw_ok(0x027f) ||
	    !kzpose_fcw_ok(0x037f))
		fail("kzpose_fcw_ok: 24-bit precision is the game's, 53 and 64 native");

	/* synthetic */
	int ok = 0;

	g_rng = 0x9e3779b97f4a7c15ull;
	for (int i = 0; i < cases; ++i)
		ok += synthetic(i);
	printf("kzpose-test: synthetic: %d of %d cases the same, with %u of the bone passes on their own (%llu bytes compared); native calls %u: the game's steps prepare %u, motion %u (statics %u, foreign queues %u), local %u, bones %u; looked at %u; big %u; stack %u\n",
	       ok, cases, g_bones_cases, (unsigned long long)g_bytes_compared,
	       g_st.calls, g_st.steps_guest[0], g_st.steps_guest[1],
	       g_st.motion_static, g_st.motion_vtable, g_st.steps_guest[2],
	       g_st.steps_guest[3], g_st.lookat, g_st.big, g_st.stack_bad);
	if (g_fused) {
		printf("kzpose-test: fused (the translation contracted, as in the DOL; the native code not): %llu of %d cases differ; words different %u: NaN payloads %u, within 1 ulp %u, 2-16 ulps %u, more %u; largest %u ulps\n",
		       (unsigned long long)g_cases_diff, cases, g_fused_words,
		       g_fused_nan, g_fused_ulp1, g_fused_ulp16,
		       g_fused_words - g_fused_nan - g_fused_ulp1 -
			       g_fused_ulp16,
		       g_fused_max);
		return 0;
	}
	if (g_fast) {
		/*
		 * the first set's floats are not bounded: its awkward words
		 * (1e-30, -3.5e7, random words as stale matrices) cancel, and a
		 * row's result is then far smaller than its terms; the integers
		 * are exact there too
		 */
		double bm = g_tol_m.max_aulp, bw = g_tol_w.max_gulp;

		g_tol_m.max_aulp = g_tol_w.max_gulp = 0;
		printf("kzpose-test: (the synthetic set's floats, not bounded: matrices up to %.3g ulps of the actor's row, work %.3g of the part)\n",
		       bm, bw);
		struct kzpose_stats st0 = g_st;

		fast_summary("synthetic", cases, &g_st);
		g_tame = 1;
		g_rng = 0x6a09e667f3bcc909ull;
		for (int i = 0; i < cases; ++i)
			synthetic(i);
		g_tame = 0;
		struct kzpose_stats d = g_st;

		for (int k = 0; k < KZF_WHY_N; ++k)
			d.fast_left[k] -= st0.fast_left[k];
		d.fast_norm_d -= st0.fast_norm_d;
		d.fast_dot_d -= st0.fast_dot_d;
		fast_summary("synthetic, moderate values", cases, &d);
		/*
		 * flags past the skeleton's over the KzObject's list 4 weight
		 * (300 cases, fewer with --cases under 300)
		 */
		int nfl = 300;

		if (cases < nfl)
			nfl = cases;

		st0 = g_st;
		g_tame = 1;
		g_flags_over = 1;
		g_rng = 0xbb67ae8584caa73bull;
		for (int i = 0; i < nfl; ++i)
			synthetic(i);
		g_tame = 0;
		g_flags_over = 0;
		d = g_st;
		for (int k = 0; k < KZF_WHY_N; ++k)
			d.fast_left[k] -= st0.fast_left[k];
		d.fast_norm_d -= st0.fast_norm_d;
		d.fast_dot_d -= st0.fast_dot_d;
		uint32_t over = d.fast_left[KZF_WHY_FLAGS];

		fast_summary(
			"synthetic, a flag past the skeleton over the KzObject's list weight",
			nfl, &d);
		if (over < (uint32_t)nfl / 10u)
			fail("the flags-over-the-KzObject set: only %u calls left to level 1 for their flags (the set misses its point)",
			     over);
	}
	if (g_st.stack_bad)
		fail("a guest call left esp elsewhere");
	if (!g_st.lookat || !g_st.motion_static || !g_st.motion_vtable ||
	    !g_st.big)
		fail("the synthetic cases missed a path (looked at %u, statics %u, foreign queues %u, big %u)",
		     g_st.lookat, g_st.motion_static, g_st.motion_vtable,
		     g_st.big);

	/*
	 * the levers (host/kzpose.c): kzposefast alone sets the wrap; kzpose at
	 * 0 is the game's whatever kzposefast says (FFXI_KZPOSE=2 with the
	 * kzpose lever's A/B compares level 2 with the game's, not with
	 * itself); back at 1, level 2 again; kzposefast at 0 under kzpose,
	 * level 1
	 */
	{
		rt_wrap_kz_pose = NULL;
		int lv[6];

		lv[0] = kzpose_fast_set(1) == 0 && rt_wrap_kz_pose &&
			kzpose_get() == 1 && kzpose_fast_get() == 1;
		lv[1] = kzpose_set(0) == 0 && !rt_wrap_kz_pose &&
			kzpose_get() == 0;
		lv[2] = kzpose_set(1) == 0 && rt_wrap_kz_pose &&
			kzpose_get() == 1 && kzpose_fast_get() == 1;
		lv[3] = kzpose_fast_set(0) == 0 && rt_wrap_kz_pose &&
			kzpose_get() == 1 && kzpose_fast_get() == 0;
		lv[4] = kzpose_set(0) == 0 && !rt_wrap_kz_pose &&
			kzpose_get() == 0;
		lv[5] = kzpose_fast_set(1) == 0 && !rt_wrap_kz_pose &&
			kzpose_get() == 0;
		kzpose_fast_set(0);
		rt_wrap_kz_pose = NULL;
		for (int i = 0; i < 6; ++i)
			if (!lv[i])
				fail("the levers: step %d (kzposefast 1; kzpose 0; kzpose 1; kzposefast 0; kzpose 0; kzposefast 1): the wrap or a lever's value wrong",
				     i);
		printf("kzpose-test: the levers: kzpose 0 the game's whatever kzposefast says; kzposefast alone native: %s\n",
		       lv[0] && lv[1] && lv[2] && lv[3] && lv[4] && lv[5] ?
			       "right" :
			       "WRONG");
	}

	/*
	 * the comparison itself: one bit flipped after the native run is seen
	 */
	if (!g_fast) {
		int before = g_fail;
		uint64_t cases_before = g_cases, diff_before = g_cases_diff;

		g_rng = 77;
		synthetic(1);
		wr32(FFXI_KZ_WORK_A + 0x10u, rd32(FFXI_KZ_WORK_A + 0x10u) ^ 1u);
		const uint8_t *s = g_after;
		int seen = 0;

		for (int i = 0; i < g_rg_n; ++i) {
			if (memcmp(s, P(g_rg[i][0]), g_rg[i][1]))
				seen = 1;
			s += g_rg[i][1];
		}
		g_fail = before, g_cases = cases_before,
		g_cases_diff = diff_before;
		if (!seen)
			fail("a flipped bit was not seen");
	}

	/*
	 * host/kzpose.c's dry check (FFXI_KZPOSE_DRY=1) as the game runs it:
	 * the game's function, then the native code from the caller's state
	 * (its arguments too, which the game's run wrote into), the game's
	 * result kept. Each case's memory, registers and caller's words must be
	 * the game's alone, and the dry check must find no difference.
	 */
	{
		setenv("FFXI_KZPOSE_DRY", g_fast ? "2" : "1", 1);
		kzpose_setup();
		GuestFn dry = rt_wrap_kz_pose;

		rt_wrap_kz_pose = NULL;
		if (!dry)
			fail("kzpose_setup with FFXI_KZPOSE_DRY=1 set no wrap");
		else {
			g_native_fn = dry;
			g_dry_pass = 1;
			g_rng = 0x2545f4914f6cdd1dull;
			int dok = 0;

			for (int i = 0; i < cases; ++i)
				dok += synthetic(i);
			g_native_fn = g_fast ? native_fast : native_wrap,
			g_dry_pass = 0;
			uint32_t n = 0, d = 0, po = 0;
			char first[200] = "";

			kzpose_dry_counts(&n, &d, &po, first, sizeof(first));
			const char *sep = first[0] ? "; first: " : "";

			printf("kzpose-test: the dry check: %d of %d cases left as the game's run alone; it compared %u calls (%u with a pair's matrix outside the skeleton), %u different%s%s\n",
			       dok, cases, n, po, d, sep, first);
			if (g_fast) {
				struct kzpose_tol tm, tw;
				uint32_t ex = 0;

				kzpose_dry_tol(&tm, &tw, &ex);
				printf("kzpose-test: the dry check (level 2): calls with an exact word different %u; matrices %u words, %u different, largest %.3g ulps of the actor's row, non-finite rows %u (%u where the game's is finite, under 2^64); work %u words, %u different, non-finite %u (%u where the game's is finite) (the first synthetic set's awkward words: floats not bounded)\n",
				       ex, tm.words, tm.diff, tm.max_aulp,
				       tm.nonfinite, tm.nonfinite_new, tw.words,
				       tw.diff, tw.nonfinite, tw.nonfinite_new);
				if (!n || ex || !tm.diff)
					fail("the dry check (level 2) compared %u calls, %u with an exact word different, %u matrix words different (some must: single precision)",
					     n, ex, tm.diff);
				if (tm.nonfinite_new || tw.nonfinite_new)
					fail("the dry check (level 2): level 2 made a NaN or an infinity where the game's words are finite: %u matrix rows, %u work parts",
					     tm.nonfinite_new,
					     tw.nonfinite_new);
			} else if (!n || d)
				fail("the dry check compared %u calls and found %u different",
				     n, d);
			if (!po)
				fail("the dry check's cases had no pair naming a matrix outside the skeleton");
		}
	}

	int r_ok = 0, r_run = 0, r_skip = 0;

	if (recs) {
		memset(&g_tol_m, 0, sizeof(g_tol_m)),
			memset(&g_tol_w, 0, sizeof(g_tol_w)), g_tol_exact = 0,
							      g_fast_cases = 0;
		struct kzpose_stats st0 = g_st;

		records(recs, &r_ok, &r_run, &r_skip);
		printf("kzpose-test: recorded: %d of %d calls the same%s, %d skipped (their pages clash with the test's)\n",
		       r_ok, r_run - r_skip,
		       g_fast ? " (within the tolerance)" : "", r_skip);
		if (g_fast) {
			struct kzpose_stats d = g_st;

			for (int k = 0; k < KZF_WHY_N; ++k)
				d.fast_left[k] -= st0.fast_left[k];
			d.fast_norm_d -= st0.fast_norm_d;
			d.fast_dot_d -= st0.fast_dot_d;
			uint32_t left = 0;

			for (int k = 1; k < KZF_WHY_N; ++k)
				left += d.fast_left[k];
			/*
			 * (the Markets' calls: every one level 2's own, none in
			 * double, none non-finite; checked before fast_summary
			 * resets the measures)
			 */
			if (left || g_tol_m.nonfinite || g_tol_w.nonfinite)
				fail("recorded: level 2 left %u calls to level 1, non-finite rows %u, parts %u (none expected)",
				     left, g_tol_m.nonfinite,
				     g_tol_w.nonfinite);
			fast_summary("recorded", r_run - r_skip, &d);
		}
		if (g_bench && g_bench_calls) {
			double c = (double)g_bench_calls * g_bench;

			printf("kzpose-test: bench: %llu recorded calls (%.1f bones each) x %d: the translation %.1f us a call, level 1 %.1f, level 2 %.1f; level 1 / level 2 %.2fx, the translation / level 2 %.2fx, the translation / level 1 %.2fx (%s)\n",
			       (unsigned long long)g_bench_calls,
			       (double)g_bench_bones / g_bench_calls, g_bench,
			       g_bench_ns[0] / c / 1e3, g_bench_ns[1] / c / 1e3,
			       g_bench_ns[2] / c / 1e3,
			       (double)g_bench_ns[1] / g_bench_ns[2],
			       (double)g_bench_ns[0] / g_bench_ns[2],
			       (double)g_bench_ns[0] / g_bench_ns[1],
			       kzpose_fast_ps() ? "paired singles" : "scalar");
		}
	}
	printf("kzpose-test: %s (%d failures)\n", g_fail ? "FAIL" : "PASS",
	       g_fail);
	return g_fail ? 1 : 0;
}
