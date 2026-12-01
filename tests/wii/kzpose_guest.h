/*
 * The translation's functions tests/wii/kzpose_test.c runs: kz_guest.c, which
 * tools/build_wii.py kzpose-test writes from the translation (never
 * committed), defines this table, sorted by guest address.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

struct kz_fn {
	uint32_t a;
	GuestFn f;
};

extern const struct kz_fn kz_guest_fns[];
extern const unsigned int kz_guest_fn_count;
