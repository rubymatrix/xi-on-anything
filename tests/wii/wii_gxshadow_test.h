/*
 * What wii_gxshadow_test.c and wii_gxshadow_glue.c share: the translated
 * functions the test runs as the game's own, and the glue's entry points.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* the game's own, copied from the translation by the test's build */
void f_101865b0_body(struct Guest *g);
void f_101789f0(struct Guest *g);
void f_1000cd00(struct Guest *g);
void f_1000ca00(struct Guest *g);

/* wii_gxshadow_glue.c: host/gxshadow.inc itself */
void gxshadow_glue_tests(void);
void gxt_seed(uint32_t s);
extern uint32_t gxt_proj[16];
extern char gxt_log[512];
extern int gxt_glue_fail, gxt_glue_pass;

/* wii_gxshadow_test.c: a random world and its map manager */
uint32_t gxt_world(uint32_t *pos, uint32_t *size);
extern uint32_t gxt_insts[4096], gxt_ninsts;
