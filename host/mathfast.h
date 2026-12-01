/*
 * The matrix leaves natively: FFXI_MATHFAST=1 runs the game's 4x4 product, its
 * turns about x, y and z and its vector transform (the mat_mul, mat_rot_x,
 * mat_rot_y, mat_rot_z and vec_xform wraps) as native code
 * (host/mathfast_core.h), with the same bits as their translations. On by
 * default on the Wii, off elsewhere. FFXI_MATHFAST_DRY=1 runs both on every
 * call and compares them; the game keeps the translation's result.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* The translation's slots for the wraps (recomp.py --wraps). */
extern GuestFn rt_wrap_mat_mul, rt_wrap_mat_rot_x, rt_wrap_mat_rot_y,
	rt_wrap_mat_rot_z, rt_wrap_vec_xform;
extern const GuestFn rt_orig_mat_mul, rt_orig_mat_rot_x, rt_orig_mat_rot_y,
	rt_orig_mat_rot_z, rt_orig_vec_xform;

/* at the start (host64.c): the switches read, the wraps set when asked */
void mathfast_setup(void);
/*
 * host/levers.inc's mathfast lever: 1 native, 0 the game's; -1 when this build
 * has no wraps
 */
int mathfast_set(int on);
int mathfast_get(void);
/* at each present (host64.c): the [mathfast] line every 5 s while it is on */
void mathfast_frame(void);
/*
 * the dry check's totals: calls compared, the different ones (not counting
 * those that differ only in a NaN's payload), the first difference
 * (tests/wii/mathfast_test.c)
 */
void mathfast_dry_counts(uint32_t *compared, uint32_t *different,
			 uint32_t *nan_only, char *first, unsigned int first_n);
