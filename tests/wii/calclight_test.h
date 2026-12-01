/* The translated functions and tables tests/wii/calclight_test.c links with. */
#pragma once

#include "guest.h"

struct ClFn {
	uint32_t a;
	GuestFn f;
};
extern const struct ClFn cl_fns[];
extern const unsigned int cl_fn_count;
void f_100cb4e0_body(struct Guest *g);
extern int calclight_mut;
