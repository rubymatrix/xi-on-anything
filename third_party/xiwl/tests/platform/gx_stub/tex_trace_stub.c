// SPDX-License-Identifier: MIT
// The texture event trace (wl/platform/tex_trace.h) off, for the tests that build GX's files without wl_platform.
#include "wl/platform/tex_trace.h"

bool wl_tex_trace_active;

void wl_tex_trace_event(WlTexTraceKind kind, uint8_t a, const uint32_t *w, unsigned count) {
    (void)kind, (void)a, (void)w, (void)count;
}
void wl_tex_trace_event1(WlTexTraceKind kind, uint8_t a, uint32_t w0) {
    (void)kind, (void)a, (void)w0;
}
void wl_tex_trace_gx_map(uint32_t logical, uint32_t map, bool held) {
    (void)logical, (void)map, (void)held;
}
void wl_tex_trace_gx_load(uint32_t map, const uint32_t *regs, unsigned count) {
    (void)map, (void)regs, (void)count;
}
void wl_tex_trace_forget(uint32_t maps) {
    (void)maps;
}
void wl_tex_trace_tlut(uint32_t slot, const void *entries, uint32_t bytes, uint32_t format) {
    (void)slot, (void)entries, (void)bytes, (void)format;
}
void wl_tex_trace_copy(WlTexTraceCopy what, const void *dst, uint32_t x, uint32_t w, uint32_t h, uint32_t format,
                       size_t bytes) {
    (void)what, (void)dst, (void)x, (void)w, (void)h, (void)format, (void)bytes;
}
