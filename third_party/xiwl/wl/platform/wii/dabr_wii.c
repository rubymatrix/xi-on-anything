// SPDX-License-Identifier: MIT
// The data address breakpoint (dabr.h). The same C on every target (as memfast_wii.c): the console writes
// SPR 1013, the host a variable. wl_dabr_dsi runs in the DSI handler's exception context
// (xbox/tools/check_exception_path.py: this object is one it allows): no FP, no call through a register, and
// its state one block over 8 bytes, so that GCC keeps it out of the small-data section (no r13 access).
#include "wl/platform/dabr.h"

static struct {
    volatile uint32_t value;   // what the register holds (0: off)
    volatile uint32_t paused;  // the value a pause took off
    volatile uint32_t watched;
    volatile uint32_t tag;
    volatile uint32_t pc, dar, dsisr;
    volatile uint32_t hits, taken;
    volatile uint32_t handler;
} g_dabr;

static inline void spr_write(uint32_t v) {
#if defined(__wii__)
    __asm__ volatile("mtspr 1013,%0\n\tisync" : : "r"(v) : "memory");
#endif
    g_dabr.value = v;
}

uint32_t wl_dabr_value(uintptr_t ea, bool stores, bool loads) {
    return ((uint32_t)ea & ~7u) | WL_DABR_BT | (stores ? WL_DABR_DW : 0u) | (loads ? WL_DABR_DR : 0u);
}

void wl_dabr_set_handler(bool present) {
    g_dabr.handler = present ? 1u : 0u;
    if (!present && g_dabr.value != 0u) {
        spr_write(0);
    }
}

bool wl_dabr_available(void) {
    return g_dabr.handler != 0u;
}

bool wl_dabr_arm(const void *ea, bool stores, bool loads, uint32_t tag) {
    if (g_dabr.handler == 0u || (!stores && !loads)) {
        return false;
    }
    g_dabr.watched = (uint32_t)(uintptr_t)ea & ~7u;
    g_dabr.tag = tag;
    g_dabr.paused = 0;
    spr_write(wl_dabr_value((uintptr_t)ea, stores, loads));
    return true;
}

void wl_dabr_disarm(void) {
    g_dabr.paused = 0;
    spr_write(0);
}

bool wl_dabr_armed(void) {
    return g_dabr.value != 0u || g_dabr.paused != 0u;
}

void wl_dabr_pause(void) {
    uint32_t v = g_dabr.value;
    if (v != 0u) {
        spr_write(0);
        g_dabr.paused = v;
    }
}

void wl_dabr_resume(void) {
    uint32_t v = g_dabr.paused;
    if (v != 0u) {
        g_dabr.paused = 0;
        spr_write(v);
    }
}

bool wl_dabr_dsi(uint32_t dar, uint32_t dsisr, uint32_t pc) {
    if ((dsisr & WL_DABR_DSISR_MATCH) == 0u || g_dabr.value == 0u) {
        return false;
    }
    spr_write(0); // (the access runs again, unwatched)
    g_dabr.pc = pc;
    g_dabr.dar = dar;
    g_dabr.dsisr = dsisr;
    g_dabr.hits++;
    return true;
}

bool wl_dabr_take_hit(WlDabrHit *out) {
    if (g_dabr.hits == g_dabr.taken) {
        return false;
    }
    g_dabr.taken = g_dabr.hits;
    out->watched = g_dabr.watched;
    out->tag = g_dabr.tag;
    out->pc = g_dabr.pc;
    out->dar = g_dabr.dar;
    out->dsisr = g_dabr.dsisr;
    out->store = (g_dabr.dsisr & WL_DABR_DSISR_STORE) != 0u;
    return true;
}

uint32_t wl_dabr_register(void) {
#if defined(__wii__)
    uint32_t v;
    __asm__ volatile("mfspr %0,1013" : "=r"(v));
    return v;
#else
    return g_dabr.value;
#endif
}
