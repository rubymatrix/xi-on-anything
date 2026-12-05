/*
 * Posing natively: the glue. The kz_pose wrap runs host/kzpose_core.c's
 * kzpose_run in place of KzObject::UpdateMotion. FFXI_KZPOSE and the kzpose
 * lever (host/levers.inc) set or clear the wrap between frames. Without them
 * the wrap is never set and the game runs its own function (on the Wii, level 2
 * is the default).
 *
 * FFXI_KZPOSE_DRY=1 (any host): every call runs the game's function, then, from
 * the same memory and registers, the native one, and compares what each wrote:
 * the work arrays, the pose globals, the KzObject's first 0xc0 bytes (its queue
 * lists' weights, LookAt's state), its matrices and its elements' flags; and al
 * and esp. The game keeps the game's result. The [kzpose] line counts the calls
 * compared and the different ones (also how many of those words are within 1
 * ulp: the console's translation may fuse a multiply and an add, the native
 * code never does), and names the first. FFXI_KZPOSE_DUMP=<file>[,n[,every]]
 * (with the dry check, not on the Wii): n calls (default 300, one in `every`,
 * default 7) recorded for tests/wii/kzpose_test.c: the bytes the native code
 * read before writing them, the arguments, the guest calls' results.
 *
 * Level 2: FFXI_KZPOSE=2, or the kzposefast lever, runs host/kzpose_fast.c's
 * single-precision core (kzpose_run_fast) instead: not bit-exact.
 * FFXI_KZPOSE_DRY=2 is its dry check: the game's function, then level 2 from
 * the same state, the integers compared exactly (the flags, the done array, the
 * pose globals, the KzObject's words but its lists' weights, al, esp, the
 * caller's words) and the floats (the work arrays, the lists' weights, the bone
 * matrices) by kzpose_tol_group: the line gives the largest error of a bone
 * matrix in ulps of its row's largest element, the plain ulps, the absolute
 * error. FFXI_KZPOSE_PS=0 (the Wii): the 4x4 products scalar, not paired
 * singles.
 */
#include "kzpose.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "kzpose_core.h"
#include "runtime.h"

#if defined(FFXI_WRAP_KZ_POSE) && defined(FFXI_KZ_BONES) &&         \
	defined(FFXI_KZ_STATIC_INIT) && defined(FFXI_KZ_D_ZERO) &&  \
	defined(FFXI_KZ_RES_MGR) && defined(FFXI_KZ_LOOKAT_REST) && \
	defined(FFXI_KZ_QUE_CALC)
#define HAVE_KZPOSE 1

static struct kzpose_env g_env;
static struct kzpose_stats g_st, g_st0;
/* the build's constants are the ones kzpose_core.c uses (-1 not checked yet) */
static int g_ok = -1;
static int g_on, g_dry, g_log;
static int g_fast; /* level 2 (FFXI_KZPOSE=2, the kzposefast lever) */
/*
 * the kzpose lever set to 0: the game's translation, whatever kzposefast says
 */
static int g_kz_off;
static struct kzpose_fast_work *g_fw; /* its work, made at its first use */
static int g_ps_note; /* the paired singles' self-test said (once) */
static uint64_t g_ns, g_since;
/* since the last line; calls left to the game for 24-bit precision */
static uint32_t g_frames, g_fcw_game;

/* the build's addresses and constants */
static int env_make(void)
{
	if (g_ok >= 0)
		return g_ok;
	struct kzpose_env *e = &g_env;
	uint32_t d = RD;

	e->static_init = FFXI_KZ_STATIC_INIT + d,
	e->static_quat = FFXI_KZ_STATIC_QUAT + d;
	e->static_zero = FFXI_KZ_STATIC_ZERO + d, e->ones3 = FFXI_KZ_ONES3 + d,
	e->count = FFXI_KZ_COUNT + d;
	e->flags = FFXI_KZ_FLAGS + d, e->work_a = FFXI_KZ_WORK_A + d,
	e->work_b = FFXI_KZ_WORK_B + d;
	e->mats = FFXI_KZ_MATS + d, e->skd = FFXI_KZ_SKD + d,
	e->done = FFXI_KZ_DONE + d, e->res_mgr = FFXI_KZ_RES_MGR + d;
	e->c_one = FFXI_KZ_C_ONE + d, e->c_zero = FFXI_KZ_C_ZERO + d,
	e->c_eps = FFXI_KZ_C_EPS + d;
	e->d_one = FFXI_KZ_D_ONE + d;
	e->d_zero = FFXI_KZ_D_ZERO + d;
	e->elem_find = FFXI_KZ_ELEM_FIND + d,
	e->game_status = FFXI_KZ_GAME_STATUS + d,
	e->lookat = FFXI_KZ_LOOKAT + d;
	e->lookat_rest = FFXI_KZ_LOOKAT_REST + d,
	e->prepare = FFXI_KZ_PREPARE + d,
	e->calc_motion = FFXI_KZ_CALC_MOTION + d;
	e->que_calc = FFXI_KZ_QUE_CALC + d, e->local = FFXI_KZ_LOCAL + d,
	e->bones = FFXI_KZ_BONES + d;
	e->ret_base = FFXI_WRAP_KZ_POSE + d;
	/*
	 * (.rdata: 1.0f, 0.0f, 1e-4f, 1.0, 0.0, and CalcMotion's scale of ones)
	 */
	g_ok = rd32(e->c_one) == 0x3f800000u && rd32(e->c_zero) == 0 &&
	       rd32(e->c_eps) == 0x38d1b717u && rd32(e->d_one) == 0 &&
	       rd32(e->d_one + 4u) == 0x3ff00000u && rd32(e->d_zero) == 0 &&
	       rd32(e->d_zero + 4u) == 0 && rd32(e->ones3) == 0x3f800000u &&
	       rd32(e->ones3 + 4u) == 0x3f800000u &&
	       rd32(e->ones3 + 8u) == 0x3f800000u;
	if (!g_ok)
		fprintf(stderr,
			"[kzpose] build %s: the constants at kz_c_*, kz_d_*, kz_ones3 are not 1.0f 0.0f 1e-4f 1.0 0.0 1.0f: posing stays the game's\n",
			FFXI_BUILD);
	return g_ok;
}

/*
 * level 2's work, and on the Wii its paired singles (FFXI_KZPOSE_PS=0: scalar),
 * at its first use: 0 no memory
 */
static int fast_ensure(void)
{
	if (g_fw)
		return 1;
	g_fw = kzpose_fast_new();
	if (!g_fw) {
		fprintf(stderr,
			"[kzpose] level 2: no memory for its work (%u KB): level 1's\n",
			64u);
		return 0;
	}
	const char *ps = getenv("FFXI_KZPOSE_PS");
	int want = !(ps && ps[0] == '0');
	int got = kzpose_fast_ps_set(want);
	char why[96] = "";

	if (want && !got)
		kzpose_fast_selftest(why, sizeof(why));
	if (!g_ps_note++)
		fprintf(stderr,
			"[kzpose] level 2: single precision, the 4x4 products %s%s%s\n",
			got  ? "by paired singles (their self-test passed)" :
			want ? "scalar" :
			       "scalar (FFXI_KZPOSE_PS=0)",
			why[0] ? ": the paired singles' self-test failed, " :
				 "",
			why);
	return 1;
}

/* the recording (desktop only) */
#if !defined(FFXI_WII)
#define TP_MAX 2048u /* pages a call may touch */
struct kzpose_tpage {
	uint32_t page; /* address >> 12, + 1 (0 empty) */
	uint8_t rd[512], wr[512];
	uint8_t data[4096];
};
static struct kzpose_tpage *g_tp;
static uint32_t g_tp_n, g_tp_full;
static int g_tracing;
static uint32_t g_tcalls[64][2], g_tcall_n;
static FILE *g_dump;
static uint32_t g_dump_left, g_dump_every = 7, g_dump_seen, g_dump_done;

static struct kzpose_tpage *tp_find(uint32_t a)
{
	uint32_t p = (a >> 12) + 1u, h = (p * 2654435761u) % TP_MAX;

	for (uint32_t i = 0; i < TP_MAX; ++i, h = (h + 1u) % TP_MAX) {
		struct kzpose_tpage *t = &g_tp[h];

		if (t->page == p)
			return t;
		if (!t->page) {
			if (g_tp_n >= TP_MAX * 3u / 4u)
				return g_tp_full = 1, NULL;
			memset(t, 0, sizeof(*t));
			t->page = p;
			g_tp_n++;
			return t;
		}
	}
	return g_tp_full = 1, NULL;
}

void kzpose_trace_read(uint32_t a, unsigned int n)
{
	if (!g_tracing)
		return;
	for (unsigned int i = 0; i < n; ++i) {
		uint32_t b = a + i;
		struct kzpose_tpage *t = tp_find(b);

		if (!t)
			return;
		uint32_t o = b & 0xfffu;

		if ((t->wr[o >> 3] | t->rd[o >> 3]) & (1u << (o & 7)))
			continue;
		t->rd[o >> 3] |= (uint8_t)(1u << (o & 7));
		t->data[o] = rd8(b);
	}
}

void kzpose_trace_write(uint32_t a, unsigned int n)
{
	if (!g_tracing)
		return;
	for (unsigned int i = 0; i < n; ++i) {
		struct kzpose_tpage *t = tp_find(a + i);

		if (!t)
			return;
		uint32_t o = (a + i) & 0xfffu;

		t->wr[o >> 3] |= (uint8_t)(1u << (o & 7));
	}
}

void kzpose_trace_call(uint32_t target, uint32_t eax)
{
	if (g_tracing && g_tcall_n < 64u)
		g_tcalls[g_tcall_n][0] = target - RD,
		g_tcalls[g_tcall_n][1] = eax, g_tcall_n++;
}

static void put32(uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
			 (uint8_t)(v >> 24) };
	fwrite(b, 1, 4, g_dump);
}

/*
 * one record: "KZR1", RD, ecx, esp, fcw, the return address and the five
 * arguments, the guest calls (target, eax), the bytes read before written
 * (runs: address, length, bytes), the pages touched; every word little-endian
 */
static void dump_record(const Guest *g0, const uint32_t *args)
{
	uint32_t runs = 0;

	for (uint32_t i = 0; i < TP_MAX; ++i)
		if (g_tp[i].page)
			for (uint32_t o = 0; o < 4096u; ++o)
				if ((g_tp[i].rd[o >> 3] >> (o & 7)) & 1u &&
				    (o == 0 || !((g_tp[i].rd[(o - 1) >> 3] >>
						  ((o - 1) & 7)) &
						 1u)))
					runs++;
	fwrite("KZR1", 1, 4, g_dump);
	put32(RD);
	put32(g0->ecx);
	put32(g0->esp);
	put32(g0->fcw);
	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		/*
		 * (the return address and the five arguments, as the caller
		 * gave them)
		 */
		put32(args[i]);
	put32(g_tcall_n);
	for (uint32_t i = 0; i < g_tcall_n; ++i) {
		put32(g_tcalls[i][0]);
		put32(g_tcalls[i][1]);
	}
	put32(runs);
	for (uint32_t i = 0; i < TP_MAX; ++i) {
		const struct kzpose_tpage *t = &g_tp[i];

		if (!t->page)
			continue;
		for (uint32_t o = 0; o < 4096u;) {
			if (!((t->rd[o >> 3] >> (o & 7)) & 1u)) {
				o++;
				continue;
			}
			uint32_t s = o;

			while (o < 4096u && ((t->rd[o >> 3] >> (o & 7)) & 1u))
				o++;
			put32(((t->page - 1u) << 12) + s);
			put32(o - s);
			fwrite(t->data + s, 1, o - s, g_dump);
		}
	}
	/* every page read or written (the test maps them) */
	put32(g_tp_n);
	for (uint32_t i = 0; i < TP_MAX; ++i)
		if (g_tp[i].page)
			put32((g_tp[i].page - 1u) << 12);
	fflush(g_dump);
}

static void dump_setup(void)
{
	const char *d = getenv("FFXI_KZPOSE_DUMP");

	if (!d || !*d)
		return;
	char path[512];

	snprintf(path, sizeof(path), "%s", d);
	char *c = strchr(path, ',');

	g_dump_left = 300;
	if (c) {
		*c++ = 0;
		g_dump_left = (uint32_t)atoi(c);
		char *c2 = strchr(c, ',');

		if (c2 && atoi(c2 + 1) > 0)
			g_dump_every = (uint32_t)atoi(c2 + 1);
	}
	g_dump = fopen(path, "wb");
	g_tp = g_dump ? (struct kzpose_tpage *)calloc(
				TP_MAX, sizeof(struct kzpose_tpage)) :
			NULL;
	if (!g_dump || !g_tp) {
		fprintf(stderr, "[kzpose] FFXI_KZPOSE_DUMP: cannot write %s\n",
			path);
		if (g_dump)
			fclose(g_dump);
		g_dump = NULL;
		g_dump_left = 0;
		return;
	}
	fprintf(stderr,
		"[kzpose] recording %u calls (one in %u, with the dry check) to %s\n",
		g_dump_left, g_dump_every, path);
}
#endif

/* the dry check */
#define DRY_REGIONS 7
static const char *const g_rg_name[DRY_REGIONS] = { "work A",	    "work B",
						    "pose globals", "count",
						    "KzObject",	    "matrices",
						    "element flags" };
static uint8_t *g_rg_save[DRY_REGIONS]; /* before the call */
static uint8_t *g_rg_game[DRY_REGIONS]; /* the game's result */
static uint32_t g_rg_cap[DRY_REGIONS];
static uint32_t g_dry_n, g_dry_diff, g_dry_ulp, g_dry_skip,
	g_dry_regs; /* since the last line */
static uint32_t g_dry_total, g_dry_total_diff;
/* the game's function's time in the calls compared (the native's is g_ns) */
static uint64_t g_dry_game_ns;
static char g_dry_first[200];
static uint32_t g_vt[3][8], g_vt_n[3];
/*
 * The matrices a pair can name outside the skeleton's: pass 1 copies the pair's
 * source matrix over its target's, mats + 64 x the target byte as an int8
 * (-128..127, 0xff none). The pairs are the bytes in the actor argument's
 * place: the game's when its block at 1002a1c7 ran, else the actor pointer's
 * own bytes, which passes 0 and 1 then use when the actor's +0x320 answered
 * nonzero (a getter answers the same twice, and then that block runs: only an
 * actor whose +0x328 changes its answer gets there). The game's run can then
 * write up to two matrices past the "matrices" region, which the native run
 * must not see: the words around the matrices are kept before the call, and the
 * targets the game's pairs name outside [0, n) are put back before the native
 * run and compared. (Pass 0's done[] and work A entries by an int8 fall within
 * work B, the pose globals and work A.)
 */
#define DRY_PAIR_SPAN 128u /* matrices each side of mats + 0 */
/* the words below mats, and from mats + 64 n */
static uint32_t g_pair_lo[DRY_PAIR_SPAN * 16u], g_pair_hi[DRY_PAIR_SPAN * 16u];
/* calls whose pairs named a matrix outside the skeleton */
static uint32_t g_dry_pairs_out, g_dry_total_pairs_out;
/*
 * FFXI_KZPOSE_DRY=2: level 2's floats against the game's (since the last line,
 * and in all)
 */
static struct kzpose_tol g_tol_m, g_tol_w, g_tol_m_all, g_tol_w_all;
/* calls whose integer words (or al, esp, the caller's words) differ */
static uint32_t g_tol_exact, g_tol_exact_all;

/*
 * the float words of the regions compared: the work arrays (0, 1), the matrices
 * (5), the KzObject's lists' weights (4: +0x24 + 0x14 l + 0xc)
 */
static int dry_float(int region, uint32_t off)
{
	if (region == 0 || region == 1 || region == 5)
		return 1;
	return region == 4 && off >= 0x30u && off < 0x30u + 7u * 0x14u &&
	       (off - 0x30u) % 0x14u == 0;
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
	       (uint32_t)b[3] << 24;
}

/*
 * level 2's floats against the game's kept bytes, by groups: a matrix's rows, a
 * work entry's q, t, s, gs
 */
static void dry_tolerance(int region, const uint8_t *game, uint32_t at,
			  uint32_t n)
{
	static const unsigned int ent[4][2] = {
		{ 0, 4 }, { 4, 3 }, { 7, 3 }, { 10, 3 }
	};
	uint32_t a[16], b[16];

	if (region == 5) {
		/*
		 * (the two matrices' copies, 32 KB, on the heap at the first
		 * use: not in every DOL's MEM1 .bss)
		 */
		static uint32_t *ga, *gb;

		if (!ga) {
			ga = (uint32_t *)malloc(KZPOSE_MAX_BONES * 16u * 4u),
			gb = (uint32_t *)malloc(KZPOSE_MAX_BONES * 16u * 4u);
			if (!ga || !gb) {
				free(ga);
				free(gb);
				ga = gb = NULL;
				g_tol_m.nonfinite_new++,
					/*
					 * (not measured: shown, and failing, as
					 * one)
					 */
					g_tol_m_all.nonfinite_new++;
				return;
			}
		}
		uint32_t nm = n / 64u;

		for (uint32_t k = 0; k < nm * 16u; ++k) {
			ga[k] = le32(game + 4u * k);
			gb[k] = rd32(at + 4u * k);
		}
		kzpose_tol_mats(&g_tol_m, ga, gb, nm),
			kzpose_tol_mats(&g_tol_m_all, ga, gb, nm);
	} else if (region == 0 || region == 1)
		for (uint32_t m = 0; m + 0x34u <= n; m += 0x34u)
			for (int gi = 0; gi < 4; ++gi) {
				for (unsigned int k = 0; k < ent[gi][1]; ++k) {
					uint32_t o = m + 4u * (ent[gi][0] + k);

					a[k] = le32(game + o);
					b[k] = rd32(at + o);
				}
				kzpose_tol_group(&g_tol_w, a, b, ent[gi][1]);
				kzpose_tol_group(&g_tol_w_all, a, b,
						 ent[gi][1]);
			}
	else if (region == 4)
		for (uint32_t l = 0; l < 7u; ++l) {
			uint32_t o = 0x30u + 0x14u * l;

			a[0] = le32(game + o);
			b[0] = rd32(at + o);
			kzpose_tol_group(&g_tol_w, a, b, 1);
			kzpose_tol_group(&g_tol_w_all, a, b, 1);
		}
}

static int rg_buf(int i, uint32_t n)
{
	if (n <= g_rg_cap[i])
		return 1;
	uint8_t *a = (uint8_t *)realloc(g_rg_save[i], n);

	if (!a)
		return 0;
	g_rg_save[i] = a;
	uint8_t *b = (uint8_t *)realloc(g_rg_game[i], n);

	if (!b)
		return 0;
	g_rg_game[i] = b;
	g_rg_cap[i] = n;
	return 1;
}

static void vt_note(int k, uint32_t t)
{
	for (uint32_t i = 0; i < g_vt_n[k]; ++i)
		if (g_vt[k][i] == t)
			return;
	if (g_vt_n[k] < 8u)
		g_vt[k][g_vt_n[k]++] = t;
}

static void dry(Guest *g)
{
	const struct kzpose_env *e = &g_env;
	uint32_t obj = g->ecx, E = obj + 8u;

	if (!(rd8(e->static_init) & 1u)) {
		/*
		 * (the statics made, and their destructor registered, once: by
		 * the game's, not twice)
		 */
		g_dry_skip++;
		rt_orig_kz_pose(g);
		return;
	}
	uint32_t actor = rd32(g->esp + 4u);

	if (actor && rd32(actor)) {
		uint32_t vt = rd32(actor);

		vt_note(0, rd32(vt + 0x320u) - RD),
			vt_note(1, rd32(vt + 0x328u) - RD),
			vt_note(2, rd32(vt + 0x3d8u) - RD);
	}
	uint32_t n = 0, mats = 0, fl = 0;

	if (rd32(E + 4u) && rd32(rd32(E + 4u)))
		n = rd16(rd32(rd32(E + 4u)) + 0x32u), mats = rd32(E + 0x0cu),
		fl = rd32(E + 0x14u);
	if (n > KZPOSE_MAX_BONES) {
		g_dry_skip++;
		rt_orig_kz_pose(g);
		return;
	}
	uint32_t ra[DRY_REGIONS] = { e->work_a, e->work_b, e->mats, e->count,
				     obj,	mats,	   fl };
	/*
	 * (the element flags to 256, not n: a motion's channel can name an
	 * element past the skeleton, whose flag the game reads and, where its
	 * blend ends, sets; the work arrays' 256 bound the elements)
	 */
	uint32_t rn[DRY_REGIONS] = { KZPOSE_MAX_BONES * 0x34u,
				     KZPOSE_MAX_BONES * 0x34u,
				     e->flags + 4u - e->mats,
				     4,
				     0xc0,
				     mats ? n * 64u : 0,
				     fl ? KZPOSE_MAX_BONES : 0 };
	for (int i = 0; i < DRY_REGIONS; ++i)
		if (!rg_buf(i, rn[i] ? rn[i] : 1)) {
			g_dry_skip++;
			rt_orig_kz_pose(g);
			return;
		}
	for (int i = 0; i < DRY_REGIONS; ++i)
		for (uint32_t j = 0; j < rn[i]; ++j)
			g_rg_save[i][j] = rd8(ra[i] + j);
	Guest g0 = *g;
	/*
	 * the return address and the five arguments: the game's function writes
	 * into them (the pairs' four bytes over the actor argument, the
	 * look-at's element over the flags), and the native run must start from
	 * the caller's
	 */
	uint32_t args0[KZPOSE_ARG_WORDS], args_game[KZPOSE_ARG_WORDS];

	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		args0[i] = rd32(g0.esp + 4u * i);
	/*
	 * (the matrices the pairs can name outside the skeleton's: 128 below,
	 * and from n to 127 above)
	 */
	uint32_t hi_n = n < DRY_PAIR_SPAN ? (DRY_PAIR_SPAN - n) * 16u : 0;

	if (mats) {
		for (uint32_t i = 0; i < DRY_PAIR_SPAN * 16u; ++i)
			g_pair_lo[i] =
				rd32(mats - DRY_PAIR_SPAN * 64u + 4u * i);
		for (uint32_t i = 0; i < hi_n; ++i)
			g_pair_hi[i] = rd32(mats + n * 64u + 4u * i);
	}
	uint64_t t0 = rt_monotonic_ns();

	rt_orig_kz_pose(g);
	uint64_t t1 = rt_monotonic_ns();

	g_dry_game_ns += t1 - t0;
	Guest gg = *g;

	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		args_game[i] = rd32(g0.esp + 4u * i);
	/*
	 * the targets the game's pairs name outside the skeleton's matrices and
	 * that its run changed (the game's 64 bytes kept before any region is
	 * put back: a target can lie over one, as over the element flags just
	 * past the matrices; without a pair, those bytes are the actor
	 * pointer's, and the block they name is left alone)
	 */
	uint32_t po_at[2], po_game[2][16], po_n = 0;
	const uint32_t *po_saved[2];

	for (uint32_t j = 0; mats && j < 2u; ++j) {
		uint8_t b = (uint8_t)(args_game[1] >> (8u * (2u + j)));
		int32_t d = (int8_t)b;
		uint32_t at = mats + (uint32_t)d * 64u;

		if (b == 0xffu || (d >= 0 && (uint32_t)d < n) ||
		    (po_n && po_at[0] == at))
			continue;
		po_saved[po_n] =
			d < 0 ? &g_pair_lo[(uint32_t)(d +
						      (int32_t)DRY_PAIR_SPAN) *
					   16u] :
				&g_pair_hi[((uint32_t)d - n) * 16u];
		int changed = 0;

		for (uint32_t i = 0; i < 16u; ++i)
			po_game[po_n][i] = rd32(at + 4u * i),
			changed |= po_game[po_n][i] != po_saved[po_n][i];
		if (changed)
			po_at[po_n++] = at;
	}
	/*
	 * the caller's state back for the native run (every region's result
	 * read before any is put back: the regions can overlap, the element
	 * flags' 256 bytes over the matrices)
	 */
	for (int i = 0; i < DRY_REGIONS; ++i)
		for (uint32_t j = 0; j < rn[i]; ++j)
			g_rg_game[i][j] = rd8(ra[i] + j);
	for (int i = 0; i < DRY_REGIONS; ++i)
		for (uint32_t j = 0; j < rn[i]; ++j)
			wr8(ra[i] + j, g_rg_save[i][j]);
	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		wr32(g0.esp + 4u * i, args0[i]);
	for (uint32_t p = 0; p < po_n; ++p)
		for (uint32_t i = 0; i < 16u; ++i)
			wr32(po_at[p] + 4u * i, po_saved[p][i]);
	if (po_n) {
		g_dry_pairs_out++;
		g_dry_total_pairs_out++;
	}
	*g = g0;
#if !defined(FFXI_WII)
	struct kzpose_stats st = g_st;
	int rec = g_dump && g_dump_left && (++g_dump_seen % g_dump_every) == 0;

	if (rec) {
		memset(g_tp, 0, TP_MAX * sizeof(struct kzpose_tpage));
		g_tp_n = 0;
		g_tp_full = 0;
		g_tcall_n = 0;
		g_tracing = 1;
		kzpose_run_trace(g, e, &g_st);
		g_tracing = 0;
		/*
		 * (calls that looked at a point, or ran a step of the game's,
		 * read what the trace did not see)
		 */
		if (!g_tp_full && g_st.lookat == st.lookat &&
		    g_st.steps_guest[0] == st.steps_guest[0] &&
		    g_st.steps_guest[1] == st.steps_guest[1] &&
		    g_st.steps_guest[2] == st.steps_guest[2] &&
		    g_st.steps_guest[3] == st.steps_guest[3]) {
			dump_record(&g0, args0);
			g_dump_left--;
			g_dump_done++;
		}
	} else
#endif
	{
		uint64_t t2 = rt_monotonic_ns();

		if (g_dry == 2)
			kzpose_run_fast(g, e, &g_st, g_fw);
		else
			kzpose_run(g, e, &g_st);
		g_ns += rt_monotonic_ns() - t2;
	}
	g_dry_n++;
	g_dry_total++;
	int diff = 0;
	int tol = g_dry == 2, inexact = 0;

	if ((g->eax & 0xffu) != (gg.eax & 0xffu) || g->esp != gg.esp) {
		diff = 1;
		g_dry_regs++;
		inexact = 1;
		if (!g_dry_first[0])
			snprintf(g_dry_first, sizeof(g_dry_first),
				 "al/esp: game %02x/%08x, native %02x/%08x",
				 gg.eax & 0xffu, gg.esp, g->eax & 0xffu,
				 g->esp);
	}
	for (int i = 0; i < DRY_REGIONS; ++i) {
		if (tol && (i == 0 || i == 1 || i == 4 || i == 5))
			dry_tolerance(i, g_rg_game[i], ra[i], rn[i]);
		for (uint32_t j = 0; j < rn[i]; j += 4u) {
			uint32_t w = rn[i] - j < 4u ? rn[i] - j : 4u, a = 0,
				 b = 0;
			for (uint32_t k = 0; k < w; ++k)
				a |= (uint32_t)g_rg_game[i][j + k] << (8 * k),
					b |= (uint32_t)rd8(ra[i] + j + k)
					     << (8 * k);
			if (a == b)
				continue;
			if (tol && w == 4u && dry_float(i, j))
				continue; /* (measured above) */
			/*
			 * (the element flags' 256 bytes can lie over the
			 * matrices, as the game's heap has them: those words
			 * are the matrices', measured above)
			 */
			if (tol && i == 6 && mats && ra[6] + j + w > mats &&
			    ra[6] + j < mats + n * 64u)
				continue;
			inexact = 1;
			int ulp = w == 4u && (a ^ b) < 0x80000000u &&
				  ((a & 0x7f800000u) != 0x7f800000u) &&
				  (a > b ? a - b : b - a) <= 1u;
			if (ulp)
				g_dry_ulp++;
			if (!diff && !g_dry_first[0])
				snprintf(g_dry_first, sizeof(g_dry_first),
					 "%s +0x%x: game %08x, native %08x%s",
					 g_rg_name[i], j, a, b,
					 ulp ? " (1 ulp)" : "");
			diff = 1;
		}
	}
	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i) {
		uint32_t a = args_game[i], b = rd32(g0.esp + 4u * i);

		if (a == b)
			continue;
		if (!diff && !g_dry_first[0])
			snprintf(g_dry_first, sizeof(g_dry_first),
				 "argument word %u: game %08x, native %08x", i,
				 a, b);
		diff = 1;
		inexact = 1;
	}
	for (uint32_t p = 0; p < po_n; ++p)
		for (uint32_t i = 0; i < 16u; ++i) {
			uint32_t a = po_game[p][i], b = rd32(po_at[p] + 4u * i);

			if (a == b)
				continue;
			if (!diff && !g_dry_first[0])
				snprintf(
					g_dry_first, sizeof(g_dry_first),
					"a pair's matrix outside the skeleton's (%08x) +0x%x: game %08x, native %08x",
					po_at[p], 4u * i, a, b);
			diff = 1;
			inexact = 1;
		}
	if (tol) {
		/*
		 * (level 2: "different" counts the calls whose integers or
		 * exact words differ; the floats are measured)
		 */
		diff = inexact;
		if (inexact) {
			g_tol_exact++;
			g_tol_exact_all++;
		}
	}
	if (diff) {
		g_dry_diff++;
		g_dry_total_diff++;
	}
	/* the game's result stays */
	for (int i = 0; i < DRY_REGIONS; ++i)
		for (uint32_t j = 0; j < rn[i]; ++j)
			wr8(ra[i] + j, g_rg_game[i][j]);
	for (uint32_t i = 0; i < KZPOSE_ARG_WORDS; ++i)
		wr32(g0.esp + 4u * i, args_game[i]);
	for (uint32_t p = 0; p < po_n; ++p)
		for (uint32_t i = 0; i < 16u; ++i)
			wr32(po_at[p] + 4u * i, po_game[p][i]);
	*g = gg;
}

/* the wrap */
static void kzp_wrap(Guest *g)
{
	int fast = g_dry ? (g_dry == 2) : g_fast;

	if (!fast && !kzpose_fcw_ok(g->fcw)) {
		g_fcw_game++;
		rt_orig_kz_pose(g);
		return;
	}
	if (g_dry) {
		dry(g);
		return;
	}
	uint64_t t0 = rt_monotonic_ns();

	if (g_fast)
		kzpose_run_fast(g, &g_env, &g_st, g_fw);
	else
		kzpose_run(g, &g_env, &g_st);
	g_ns += rt_monotonic_ns() - t0;
}

/*
 * The wrap: the dry check; else native when the kzpose lever (FFXI_KZPOSE) or
 * the kzposefast lever is on, but never once the kzpose lever was set to 0
 * (then the game's: FFXI_KZPOSE=2 with the kzpose lever's A/B compares level 2
 * with the game's, not with itself); level 2 when kzposefast is on, else level
 * 1
 */
static int kzp_native(void)
{
	return !g_kz_off && (g_on || g_fast);
}

static void kzp_apply(void)
{
	rt_wrap_kz_pose = (kzp_native() || g_dry) ? kzp_wrap : NULL;
}

void kzpose_setup(void)
{
	const char *on = getenv("FFXI_KZPOSE");
	const char *dr = getenv("FFXI_KZPOSE_DRY");
#if !defined(XI_WII_HOST_TEST)
	/*
	 * Level 2 (single precision) by default. FFXI_KZPOSE=0 uses the
	 * game's translation, 1 uses level 1 (double precision).
	 */
	if (!on || !*on)
		on = "2";
#endif
#if !defined(FFXI_WII)
	const char *pr = getenv("FFXI_PROFILE");
	const char *lg = getenv("FFXI_KZPOSE_LOG");

	g_log = (pr && pr[0] == '1') || (lg && lg[0] == '1');
#else
	g_log = 1;
#endif
	g_on = on && (on[0] == '1' || on[0] == '2'),
	g_dry = dr && dr[0] == '1' ? 1 :
		dr && dr[0] == '2' ? 2 :
				     0;
	g_fast = on && on[0] == '2';
	g_kz_off = 0;
	if (!g_on && !g_dry && !on && !dr)
		return;
	if (!env_make()) {
		g_on = g_dry = g_fast = 0;
		return;
	}
	if ((g_fast || g_dry == 2) && !fast_ensure()) {
		g_fast = 0;
		g_dry = g_dry == 2 ? 1 : g_dry;
	}
#if !defined(FFXI_WII)
	if (g_dry)
		dump_setup();
#endif
	kzp_apply();
	g_since = rt_monotonic_ns();
	fprintf(stderr,
		"[kzpose] KzObject::UpdateMotion (f_%08x) %s%s (FFXI_KZPOSE, FFXI_KZPOSE_DRY; the kzpose and kzposefast levers)\n",
		FFXI_WRAP_KZ_POSE,
		g_dry == 2 ?
			"the game's and level 2 (single precision), compared within a tolerance (dry check)" :
		g_dry  ? "the game's and native, compared (dry check)" :
		g_fast ? "native, level 2 (single precision)" :
		g_on   ? "native" :
			 "the game's",
		g_dry && (g_on || g_fast) ?
			"; the dry check stays on for the whole run: FFXI_KZPOSE and the kzpose levers do nothing" :
			"");
}

int kzpose_set(int on)
{
	if (!env_make())
		return -1;
	if (!g_since)
		g_since = rt_monotonic_ns();
	g_on = on != 0;
	g_kz_off = !on;
	kzp_apply();
	return 0;
}

int kzpose_get(void)
{
	return kzp_native();
}

int kzpose_fast_set(int on)
{
	if (!env_make() || (on && !fast_ensure()))
		return -1;
	if (!g_since)
		g_since = rt_monotonic_ns();
	g_fast = on != 0;
	kzp_apply();
	return 0;
}

int kzpose_fast_get(void)
{
	return g_fast;
}

void kzpose_dry_tol(struct kzpose_tol *mats, struct kzpose_tol *work,
		    uint32_t *exact)
{
	*mats = g_tol_m_all, *work = g_tol_w_all, *exact = g_tol_exact_all;
}

void kzpose_dry_counts(uint32_t *compared, uint32_t *different,
		       uint32_t *pairs_out, char *first, unsigned int first_n)
{
	*compared = g_dry_total, *different = g_dry_total_diff,
	*pairs_out = g_dry_total_pairs_out;
	if (first && first_n)
		snprintf(first, first_n, "%s", g_dry_first);
}

void kzpose_frame(void)
{
	if (!g_dry && !g_log)
		return;
	if (!rt_wrap_kz_pose && g_st.calls == g_st0.calls)
		return;
	g_frames++;
	uint64_t now = rt_monotonic_ns();

	if (now - g_since < 5000000000ull)
		return;
	double s = (double)(now - g_since) / 1e9;
	const struct kzpose_stats *a = &g_st, *b = &g_st0;
	/*
	 * (a dry 2 line with a first difference named runs past 1,000
	 * characters)
	 */
	char line[1536];
	int o = snprintf(
		line, sizeof(line),
		"[kzpose] %s: %u calls in %.1f s (%u frames), native %.2f ms a frame; the game's steps: prepare %u, motion %u (statics %u, other queues %u), local %u, bones %u; looked at %u, big %u, stack %u, 24-bit fcw %u",
		g_dry == 2    ? "dry 2" :
		g_dry	      ? "dry" :
		!kzp_native() ? "off" :
		g_fast	      ? "on 2" :
				"on",
		a->calls - b->calls, s, g_frames,
		g_frames ? (double)g_ns / 1e6 / g_frames : 0.0,
		a->steps_guest[0] - b->steps_guest[0],
		a->steps_guest[1] - b->steps_guest[1],
		a->motion_static - b->motion_static,
		a->motion_vtable - b->motion_vtable,
		a->steps_guest[2] - b->steps_guest[2],
		a->steps_guest[3] - b->steps_guest[3], a->lookat - b->lookat,
		a->big - b->big, a->stack_bad - b->stack_bad, g_fcw_game);
	if ((g_fast || g_dry == 2) && o < (int)sizeof(line)) {
		/*
		 * level 2: the calls it posed, those it gave level 1 (by why:
		 * look, prepare, big, motion, pairs, alias, channels, element,
		 * parent, flags), its double-precision fallbacks, the 4x4
		 * product's kind
		 */
		uint32_t left = 0;

		for (int k = 1; k < KZF_WHY_N; ++k)
			left += a->fast_left[k] - b->fast_left[k];
		o += snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; level 2: posed %u, level 1's %u (look %u prepare %u big %u motion %u pairs %u alias %u channels %u element %u parent %u flags %u), in double: normalise %u, lerp sign %u; %s",
			a->fast - b->fast, left,
			a->fast_left[1] - b->fast_left[1],
			a->fast_left[2] - b->fast_left[2],
			a->fast_left[3] - b->fast_left[3],
			a->fast_left[4] - b->fast_left[4],
			a->fast_left[5] - b->fast_left[5],
			a->fast_left[6] - b->fast_left[6],
			a->fast_left[7] - b->fast_left[7],
			a->fast_left[8] - b->fast_left[8],
			a->fast_left[9] - b->fast_left[9],
			a->fast_left[10] - b->fast_left[10],
			a->fast_norm_d - b->fast_norm_d,
			a->fast_dot_d - b->fast_dot_d,
			kzpose_fast_ps() ? "paired singles" : "scalar");
	}
	if (g_dry == 2 && o < (int)sizeof(line)) {
		/*
		 * the tolerance: the bone matrices' largest error in ulps of
		 * the row's largest element, plain ulps (words above 2^-10 of
		 * their row), absolute; the work arrays' and the lists'
		 * weights' alike (by entry part)
		 */
		o += snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; tolerance: matrices %u words, %u different, largest %.1f ulps of the actor's row (%.1f of its own row, %u ulps, abs %.3g), non-finite rows %u (level 2's own %u); work %u words, %u different, largest %.1f ulps of the part (%u ulps, abs %.3g), non-finite %u (level 2's own %u); calls with an exact word different %u",
			g_tol_m.words, g_tol_m.diff, g_tol_m.max_aulp,
			g_tol_m.max_gulp, g_tol_m.max_ulp, g_tol_m.max_abs,
			g_tol_m.nonfinite, g_tol_m.nonfinite_new, g_tol_w.words,
			g_tol_w.diff, g_tol_w.max_gulp, g_tol_w.max_ulp,
			g_tol_w.max_abs, g_tol_w.nonfinite,
			g_tol_w.nonfinite_new, g_tol_exact);
		memset(&g_tol_m, 0, sizeof(g_tol_m)),
			memset(&g_tol_w, 0, sizeof(g_tol_w)), g_tol_exact = 0;
	}
	if (g_dry && o < (int)sizeof(line)) {
		o += snprintf(
			line + o, sizeof(line) - (size_t)o,
			"; dry: compared %u, different %u (words within 1 ulp %u, al/esp %u), skipped %u, pairs outside the skeleton %u; in all %u of %u different%s%s; the game's %.2f ms a frame",
			g_dry_n, g_dry_diff, g_dry_ulp, g_dry_regs, g_dry_skip,
			g_dry_pairs_out, g_dry_total_diff, g_dry_total,
			g_dry_first[0] ? "; first: " : "", g_dry_first,
			g_frames ? (double)g_dry_game_ns / 1e6 / g_frames :
				   0.0);
		g_dry_game_ns = 0;
		if (o < (int)sizeof(line))
			o += snprintf(
				line + o, sizeof(line) - (size_t)o,
				"; actor methods +0x320 %u, +0x328 %u, +0x3d8 %u:",
				g_vt_n[0], g_vt_n[1], g_vt_n[2]);
		for (int k = 0; k < 3; ++k)
			for (uint32_t i = 0;
			     i < g_vt_n[k] && o < (int)sizeof(line); ++i)
				o += snprintf(line + o,
					      sizeof(line) - (size_t)o, " %08x",
					      g_vt[k][i]);
#if !defined(FFXI_WII)
		if (g_dump && o < (int)sizeof(line))
			o += snprintf(line + o, sizeof(line) - (size_t)o,
				      "; recorded %u", g_dump_done);
#endif
		g_dry_n = g_dry_diff = g_dry_ulp = g_dry_skip = g_dry_regs =
			g_dry_pairs_out = 0;
	}
	fprintf(stderr, "%s\n", line);
	g_st0 = g_st;
	g_ns = 0;
	g_frames = 0;
	g_fcw_game = 0;
	g_since = now;
}
#else
void kzpose_setup(void)
{
	fprintf(stderr,
		"[kzpose] build %s has no kz_pose wrap or kz_* addresses: posing stays the game's\n",
		FFXI_BUILD);
}
int kzpose_set(int on)
{
	(void)on;
	return -1;
}
int kzpose_get(void)
{
	return 0;
}
void kzpose_frame(void)
{
}
void kzpose_dry_counts(uint32_t *compared, uint32_t *different,
		       uint32_t *pairs_out, char *first, unsigned int first_n)
{
	*compared = *different = *pairs_out = 0;
	if (first && first_n)
		first[0] = 0;
}
int kzpose_fast_set(int on)
{
	(void)on;
	return -1;
}
int kzpose_fast_get(void)
{
	return 0;
}
void kzpose_dry_tol(struct kzpose_tol *mats, struct kzpose_tol *work,
		    uint32_t *exact)
{
	memset(mats, 0, sizeof(*mats)), memset(work, 0, sizeof(*work)),
		*exact = 0;
}
#endif
