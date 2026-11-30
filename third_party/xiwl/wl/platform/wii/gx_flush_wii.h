// SPDX-License-Identifier: MIT
// What gx_flush_wii.c gives gx_direct_wii.c: the transform unit's flush state, shared by the direct
// layer's own draws and a renderer's own vertex formats (gx_direct.h). Not for applications.
#pragma once

#include <stdbool.h>

// whether the flush is turned off (wl_gx_direct_set_xf_flush)
bool wl_gx_flush_wii_off(void);
// whether it is due after any raster state too (wl_gx_direct_set_xf_flush_safe)
bool wl_gx_flush_wii_safe(void);
// whether a flush is to be sent now (due and on); none is due after it. Before every primitive: it
// also pays the sync owed by wl_gpu_buffer_commit_nosync (platform.h)
bool wl_gx_flush_wii_take(void);
// a flush was sent
void wl_gx_flush_wii_count(void);
// whether a flush is due and on, without taking it (xi W5-1: a raw state list is not called then)
bool wl_gx_flush_wii_pending(void);
