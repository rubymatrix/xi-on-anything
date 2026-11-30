// SPDX-License-Identifier: MIT
// The packet runtime's pipe on the console (gx_pkt.h; xi, slice 2: docs/wii/packet-runtime-design.md 3.5 and 3.6). A list's
// CALL is GX's command 0x40 with the list's physical address and size, written to the gather pipe as libogc's GX_CallDispList
// writes it but without its lazy flush first: the runtime calls a record's program and map lists with no libogc call inside a
// segment, and libogc's dirty word is read at the segment's entry (bits owed then are written first, wl_pkt_lazy_flush) and
// before the vertex list (the close, gx_direct.h's wl_gx_direct_raw_close). The host's tests compile this file against
// tests/platform/gx_stub, whose model applies the list's register writes.
#include <ogc/gx.h>
#include <stdint.h>

#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/wii/gx_wii_internal.h"

void wl_pkt_call(const void *data, uint32_t bytes) {
#ifdef WL_GX_STUB
    gx_stub_call_raw(data, bytes);
#else
    wgPipe->U8 = 0x40; // (GX_CallDispList's: the opcode, the list's physical address, its bytes)
    wgPipe->U32 = (uint32_t)(uintptr_t)data & 0x3FFFFFFFu;
    wgPipe->U32 = bytes;
#endif
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, 9u); // (the FIFO's model: the call's nine bytes; GX reads the list's by DMA)
}

uint32_t wl_pkt_lazy(void) {
    return wl_gx_wii_lazy_bits();
}

void wl_pkt_lazy_flush(void) {
    GX_Flush(); // (libogc's __GX_SetDirtyState for the bits owed, then the pipe's burst)
}

// (the host's model's; nothing here)
void wl_pkt_host_reset(void) {
}
uint32_t wl_pkt_host_calls(const WlPktHostCall **out) {
    *out = 0;
    return 0;
}
void wl_pkt_host_set_lazy(uint32_t word) {
    (void)word;
}
