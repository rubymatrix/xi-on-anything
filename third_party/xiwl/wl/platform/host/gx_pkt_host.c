// SPDX-License-Identifier: MIT
// The packet runtime's pipe on the host (gx_pkt.h): there is no FIFO here, so a list's call is kept (its bytes and size, in
// order) for a test to read and decode (WlGxParser over WlGxRegs: the host's model of GX's registers), and libogc's dirty word
// is a number a test sets. The host's device draws a runtime hit from the record's setters instead (the device's model of the
// lists, xbox/d3d8/device's wl_d3d8_pkt_model).
#include <stddef.h>
#include <stdint.h>

#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_shadow.h"

enum { HOST_CALLS = 4096 };
static WlPktHostCall g_calls[HOST_CALLS];
static uint32_t g_ncalls, g_lazy;

void wl_pkt_call(const void *data, uint32_t bytes) {
    if (g_ncalls < HOST_CALLS) {
        g_calls[g_ncalls].data = data;
        g_calls[g_ncalls].bytes = bytes;
        g_ncalls++;
    }
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, 9u);
}

uint32_t wl_pkt_lazy(void) {
    return g_lazy;
}

void wl_pkt_lazy_flush(void) {
    g_lazy = 0;
}

void wl_pkt_host_reset(void) {
    g_ncalls = 0;
    g_lazy = 0;
}

uint32_t wl_pkt_host_calls(const WlPktHostCall **out) {
    *out = g_calls;
    return g_ncalls;
}

void wl_pkt_host_set_lazy(uint32_t word) {
    g_lazy = word;
}
