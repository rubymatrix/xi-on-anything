/* The paged code test's functions, in wii_code_test.c. */
#pragma once

#include <stdint.h>

extern uint32_t (*const xi_code_test_fns[32])(uint32_t);
uint32_t xi_code_test_expect(int n, uint32_t x);

/* The linker's bounds of the section `xicode`. */
extern const char __start_xicode[], __stop_xicode[];
