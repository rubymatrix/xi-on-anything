// SPDX-License-Identifier: MIT
// The GX state ledger's host feed (gx_ledger.h): each group of slots read from the host stubs' state, told as set
// (`force`: a call set it) or only where it moved (host/gx_ledger_host.c); the wrapped calls' (gx_ledger_wrap_host.c).
#pragma once

#include <stdbool.h>

void wl_gx_ledger_host_tev_read(bool force);
void wl_gx_ledger_host_projection_read(bool force);
void wl_gx_ledger_host_viewport_read(bool force);
void wl_gx_ledger_host_scissor_read(bool force);
// which: 1 blend, 2 depth mode, 4 depth compare place, 8 alpha compare, 16 colour and alpha updates, 32 cull
void wl_gx_ledger_host_raster_read(bool force, unsigned which);
void wl_gx_ledger_host_matrix_read(bool force);
void wl_gx_ledger_host_layout_read(bool force);
void wl_gx_ledger_host_arrays_read(bool force);
void wl_gx_ledger_host_lighting_read(bool force);
// only: one generator or map, 8 all
void wl_gx_ledger_host_texgens_read(bool force, unsigned only);
void wl_gx_ledger_host_maps_read(bool force, unsigned only);
