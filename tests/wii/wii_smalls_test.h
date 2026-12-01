/* What tests/wii/wii_smalls_test.c links with from the translation. */
#pragma once

#include "guest.h"

struct SmFn {
	uint32_t a;
	GuestFn f;
};
extern const struct SmFn sm_fns[];
extern const unsigned int sm_fn_count;
void f_1021dad0_body(struct Guest *g);
void f_100d08b0_body(struct Guest *g);
void f_1018a6f0_body(struct Guest *g);
void f_1018a880_body(struct Guest *g);
void f_1018a3d0_body(struct Guest *g);
void f_1018cec0_body(struct Guest *g);
