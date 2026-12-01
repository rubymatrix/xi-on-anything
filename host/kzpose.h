/*
 * Posing natively: FFXI_KZPOSE=1 runs KzObject::UpdateMotion (the kz_pose wrap)
 * as native code (host/kzpose_core.c) instead of its translation. FFXI_KZPOSE=2
 * runs the single-precision level 2 (host/kzpose_fast.c). Level 2 is the
 * default on the Wii; elsewhere it is off. FFXI_KZPOSE_DRY=1 runs both on every
 * call and compares them; the game keeps the translation's result.
 */
#pragma once
#include <stdint.h>

/* at the start (host64.c): the switches read, the wrap set when asked */
void kzpose_setup(void);
/*
 * host/levers.inc's kzpose lever: 1 native, 0 the game's; -1 when this build
 * has no wrap (or its constants differ)
 */
int kzpose_set(int on);
int kzpose_get(void);
/*
 * host/levers.inc's kzposefast lever: 1 level 2 (host/kzpose_fast.c, single
 * precision; the wrap set even with the kzpose lever at 0), 0 level 1 or the
 * game's as the kzpose lever says; -1 when this build has no wrap (or no
 * memory)
 */
int kzpose_fast_set(int on);
int kzpose_fast_get(void);
/* at each present (host64.c): the [kzpose] line every 5 s while it is on */
void kzpose_frame(void);
/*
 * the dry check's totals: calls compared, the different ones, those whose pairs
 * named a matrix outside the skeleton, the first difference
 * (tests/wii/kzpose_test.c)
 */
void kzpose_dry_counts(uint32_t *compared, uint32_t *different,
		       uint32_t *pairs_out, char *first, unsigned int first_n);
