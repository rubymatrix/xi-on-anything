/*
 * KzObject::UpdateMotion (actor posing) as native code.
 *
 * kzpose_run does what the translation does, in the same order: the actor's
 * six virtual calls, the element lookups, KzObject's set-up of the pose
 * globals, KzMotionMan::CalcMotion and its subtree (the queue lists,
 * KzMotionQue::CalcMotion, KzMOD::CalcMotionData, BlendElement, CalcElement,
 * KzModCh::GetTransAtTime), the local transforms (the rest quaternion times
 * the motion's, normalised; the rest translation added; the root turned by
 * 3pi/2) and the bone matrices (three passes: parent x local, the look-at
 * pairs, the global scale). The actor's virtual methods,
 * XiActor::GetGameStatus, KzObject::LookAt and the look-at rest stay the
 * game's. They are called through the guest (rt_call_indirect) with the
 * arguments and stack the game's code gives them.
 *
 * Arithmetic: the translation keeps the x87 stack as C double
 * (runtime/guest.h). This file does the same operations in double in the
 * x86's order, converting to float at each fstp and to double at each fld of
 * a float. Built without contraction (-ffp-contract=off) the results are the
 * same bits. Under 24-bit precision control (fcw PC=00) the translation rounds
 * every result to float, so the caller runs the game's function instead.
 *
 * A step whose input this file does not take runs the game's function through
 * the guest: a skeleton over 256 bones (the work arrays' size), a queue whose
 * CalcMotion is not KzMotionQue's, CalcMotion's statics not made yet. Each is
 * counted in struct kzpose_stats.
 *
 * Pure: guest memory and rt_call_indirect only, so tests/wii/kzpose_test.c
 * runs it against the translation's own functions. KZPOSE_TRACE
 * (host/kzpose_trace.c) builds a second copy whose guest reads and writes go
 * through kzpose_trace_* hooks, to record inputs for that test.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* The translation's slots for the wrap (recomp.py --wraps). */
extern GuestFn rt_wrap_kz_pose;
extern const GuestFn rt_orig_kz_pose;

/* The work arrays' entries. The count's own address follows the last. */
#define KZPOSE_MAX_BONES 256u
/*
 * UpdateMotion's return address and five arguments. It writes into them (the
 * pairs, the look-at's element), and kzpose_run leaves them as the game does.
 */
#define KZPOSE_ARG_WORDS 6u

/* The build's addresses (wii.json kz_*), as the running image has them. */
struct kzpose_env {
	/* CalcMotion's statics: guard byte, quaternion, zero, scale of ones */
	uint32_t static_init, static_quat, static_zero, ones3;
	/* the pose globals */
	uint32_t count, flags, work_a, work_b, mats, skd, done, res_mgr;
	/* .rdata constants: 1.0f, 0.0f, 1e-4f, 1.0, 0.0 */
	uint32_t c_one, c_zero, c_eps, d_one, d_zero;
	/* called through the guest */
	uint32_t elem_find, game_status, lookat, lookat_rest;
	/* the steps, run through the guest when not done here */
	uint32_t prepare, calc_motion, que_calc, local, bones;
	/* UpdateMotion itself: its return addresses are offsets from it */
	uint32_t ret_base;
};

/* What the calls did (added to, never cleared here) */
struct kzpose_stats {
	uint32_t calls; /* kzpose_run's */

	/*
	 * a step run by the game's function: prepare, motion, local, bones (any
	 * pass), more
	 */
	uint32_t steps_guest[5];
	/* of steps_guest[1]: CalcMotion's statics not made yet */
	uint32_t motion_static;
	/* of steps_guest[1]: a queue's CalcMotion not KzMotionQue's */
	uint32_t motion_vtable;
	uint32_t big; /* a skeleton over KZPOSE_MAX_BONES */
	/* calls that looked at a point (KzObject::LookAt through the guest) */
	uint32_t lookat;
	uint32_t stack_bad; /* a guest call left esp elsewhere (put back) */
	/*
	 * level 2 (kzpose_run_fast, host/kzpose_fast.c): the calls its
	 * single-precision core posed, and those it gave to the exact core
	 * (level 1) instead, by why (KZF_WHY_*)
	 */
	uint32_t fast;
	uint32_t fast_left[16];
	/*
	 * quaternions normalised in double (a length out of single's
	 * comfortable range)
	 */
	uint32_t fast_norm_d;
	/*
	 * lerps whose shorter-way test was taken in double (the single sum's
	 * sign not certain)
	 */
	uint32_t fast_dot_d;
};

/*
 * why level 2 gave a call to level 1 (it had written nothing: its work stays in
 * host arrays until the end)
 */
enum {
	/*
	 * a point to look at: KzObject::LookAt runs between the passes, through
	 * the guest
	 */
	KZF_WHY_LOOK = 1,
	/*
	 * KzObject's set-up would fail (no skeleton, matrices or flags):
	 * level 1 returns at once
	 */
	KZF_WHY_PREPARE,
	KZF_WHY_BIG, /* a skeleton over KZPOSE_MAX_BONES */
	/*
	 * CalcMotion's statics not made, or a queue whose CalcMotion is not
	 * KzMotionQue's
	 */
	KZF_WHY_MOTION,
	/* a look-at pair naming an element outside the skeleton */
	KZF_WHY_PAIRS,
	KZF_WHY_ALIAS, /* the world matrix lying over the bone matrices */
	KZF_WHY_CHANNELS, /* a motion with a negative channel count */
	KZF_WHY_ELEMENT, /* a motion channel's element past the work arrays */
	/* an element whose parent byte names one outside the skeleton */
	KZF_WHY_PARENT,
	/*
	 * an element flag past the skeleton's that level 1 would write
	 * (blended), or that it reads where level 1 wrote before: the order of
	 * the guest's writes and reads would matter
	 */
	KZF_WHY_FLAGS,
	KZF_WHY_N
};

/*
 * Level 2 (FFXI_KZPOSE=2, the kzposefast lever; host/kzpose_fast.c): f_1002a140
 * as kzpose_run, its steps done in single precision in host arrays and written
 * to the guest once at the end; a call it does not take is level 1's. Its own
 * state (about 60 KB), made once
 */
struct kzpose_fast_work *kzpose_fast_new(void);
void kzpose_run_fast(Guest *g, const struct kzpose_env *e,
		     struct kzpose_stats *st, struct kzpose_fast_work *w);
/*
 * The Wii's paired-single 4x4 product against the scalar one on fixed matrices:
 * 1 when they agree within 2 ulps (elsewhere there is no paired-single code:
 * 1). Run by kzpose_fast_ps_set(1)
 */
int kzpose_fast_selftest(char *why, unsigned int nwhy);
/*
 * 1: the 4x4 products by paired singles (the Wii, its self-test passed); 0
 *    scalar. Set returns what is now in use
 */
int kzpose_fast_ps(void);
int kzpose_fast_ps_set(int on);

/*
 * Level 2's error against the game's, a group of float words at a time (a
 * matrix's row, a work entry's rotation, translation or scale): each word's
 * difference in units of the float spacing at the group's largest magnitude (a
 * row's error as skinning sees it: v x M sums the row's products), the plain
 * ulps of the words not tiny against the group (above 2^-10 of its largest),
 * the absolute difference; groups holding a NaN or an infinity counted apart
 * (nonfinite), and of those the groups whose game words are all finite and
 * under 2^64 and level 2's are not (nonfinite_new: a NaN or an infinity level 2
 * made, far from the end of single precision's range, which the x87's wider
 * exponent passes; the measures skip non-finite words, so this is what catches
 * one: the tests and the dry check's acceptance require it 0)
 */
struct kzpose_tol {
	uint32_t words, groups, diff, nonfinite, nonfinite_new;
	uint32_t max_ulp;
	double max_gulp, max_abs;
	/*
	 * kzpose_tol_mats: in ulps of the largest magnitude of that row over
	 * the actor's matrices
	 */
	double max_aulp;
};
void kzpose_tol_group(struct kzpose_tol *t, const uint32_t *game,
		      const uint32_t *mine, unsigned int n);
/*
 * an actor's nmats bone matrices (16 words each) by rows (kzpose_tol_group),
 * and each word's difference in units of the float spacing at the largest
 * magnitude of its row (0-2 a scaled rotation's, 3 the translation) over all of
 * them: the error as skinning sees it, against the actor's own size and place,
 * where a row's own result can be far smaller than its terms (a parent's
 * translation and a child's offset cancelling)
 */
void kzpose_tol_mats(struct kzpose_tol *t, const uint32_t *game,
		     const uint32_t *mine, unsigned int nmats);
/*
 * host/kzpose.c's FFXI_KZPOSE_DRY=2 totals: the matrices' and the work arrays'
 * measures, the calls whose integers (or al, esp, the caller's words) differed
 * (tests/wii/kzpose_test.c)
 */
void kzpose_dry_tol(struct kzpose_tol *mats, struct kzpose_tol *work,
		    uint32_t *exact);
/*
 * (tests) level 2's KzFQuat::lerp (what 0: a toward b by t, into out) and
 * normalise (what 1: in normalised into out), as kzpose_fast_steps runs them;
 * st counts their double-precision decisions
 */
void kzpose_fast_unit(int what, const float *a, const float *b, float t,
		      float *out, struct kzpose_stats *st);
/*
 * (tests) the reciprocal square root's estimate kzpose_fast.c starts Newton
 * from: frsqrte on the Wii; elsewhere the integer estimate, with frsqrte's
 * special cases (+-0 -> +-inf, +inf -> +0, below 0 or NaN -> NaN)
 */
float kzpose_fast_rsqrt_est(float x);

/* (internal: host/kzpose_core.c's pieces that host/kzpose_fast.c uses) */
int kzpose_handle_ok(const struct kzpose_env *e, uint32_t p);
/*
 * the steps after f_1002a140's head (the actor's calls, the pairs' bytes): 1
 * done (eax, esp set), 0 left to level 1
 */
int kzpose_fast_steps(Guest *g, const struct kzpose_env *e,
		      struct kzpose_stats *st, struct kzpose_fast_work *w,
		      uint32_t obj, uint32_t world, uint32_t look,
		      uint32_t flags, uint32_t pairs, int have_pairs,
		      uint32_t esp0);

/*
 * The checks kzpose_run's callers make: 0 when the call must be the game's
 * function (24-bit precision control)
 */
static inline int kzpose_fcw_ok(uint16_t fcw)
{
	return ((fcw >> 8) & 3u) != 0;
}

/*
 * f_1002a140 at its entry (ecx the KzObject, esp at the return address, 5
 * arguments): runs it and returns as it does (ret 0x14, al its result)
 */
void kzpose_run(Guest *g, const struct kzpose_env *e, struct kzpose_stats *st);

/*
 * f_100347d0 (the bone matrices) at its entry (ecx the element holder, esp at
 * the return address; the matrix, the limit, the pass, the pairs; ret 0x10), as
 * kzpose_run's passes run it: for tests/wii/kzpose_test.c, which compares every
 * pass's eax with the game's (f_1002a140 throws most of them away). The pose
 * globals as f_10034330 left them.
 */
void kzpose_bones_run(Guest *g, const struct kzpose_env *e,
		      struct kzpose_stats *st);

/*
 * the same in the trace build (host/kzpose_trace.c): every guest read and write
 * through the hooks below
 */
void kzpose_run_trace(Guest *g, const struct kzpose_env *e,
		      struct kzpose_stats *st);
void kzpose_trace_read(uint32_t a, unsigned int n);
void kzpose_trace_write(uint32_t a, unsigned int n);
void kzpose_trace_call(
	uint32_t target,
	uint32_t eax); /* a guest call's target and what it returned */
