// SPDX-License-Identifier: MIT
// Between the Wii backend's files (not part of the platform API): MEM2's drivers' reserve
// (mem_wii.c, mem_bats.h).
#pragma once

#include <stdint.h>

// Hands the drivers' reserve held under wl_mem's MEM2 claim back to libogc's arena, just before a
// driver that carves from the arena's hi starts (WPAD_Init: lwbt's buffers). Returns the arena's hi
// then, for wl_platform_mem_drivers_check. Once; afterwards (or with "noreserve2") only the hi.
uint32_t wl_platform_mem_drivers_open(void);
// Logs what the driver `who` carved since wl_platform_mem_drivers_open returned `hi_before`: an
// error when it carved nothing (its buffers are then not in memory). `hi_before` 0: nothing.
void wl_platform_mem_drivers_check(const char *who, uint32_t hi_before);
