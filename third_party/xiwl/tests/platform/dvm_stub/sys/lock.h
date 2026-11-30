// SPDX-License-Identifier: MIT
// Stand-in for newlib's <sys/lock.h> on the host (tests/platform/test_platform_dvm_cache.c): libdvm's cache lock,
// which one thread does not need.
#pragma once
#include <stdint.h>

typedef uint32_t _LOCK_T;
#define __lock_init(NAME) ((NAME) = 0u)
#define __lock_acquire(NAME) ((void)(NAME))
#define __lock_release(NAME) ((void)(NAME))
#define __lock_close(NAME) ((void)(NAME))
