// SPDX-License-Identifier: MIT
// The FP unit's owner (fpowner.h): the counts, the first records, the sentinel's patterns and compare,
// and the log, the same C on every target; the console's registers, tick task and sentinel are
// wii/fpowner_wii.c. The notes are called with interrupts off on the Wii (the tick task in the
// decrementer's exception, the rest inside an interrupts-off section), so a count and its record move
// together; the log reads them from the service thread.
#include "wl/platform/fpowner.h"

#include <stdio.h>
#include <string.h>

static struct {
    volatile uint32_t ticks, tick_skipped, broken_tick, broken_thread, checks;
    volatile uint32_t exited, reaped, cleared, last_exit_entry, last_exit_thread;
    volatile uint32_t guard_runs, guard_bad;
    bool fix_off, guard;
    volatile bool watching;
    WlFpownerRecord broken; // the first broken rule's record
    WlFpguardRecord bad;    // the first sentinel mismatch's
} g_fpo;

// what wl_fpowner_log has written already
static struct {
    bool broken, bad;
    uint32_t exited, stale;
} g_fpo_log;

uint32_t wl_fpowner_msr_old;
volatile uint32_t wl_fpowner_stale_irq, wl_fpowner_stale_dsi;

void wl_fpowner_set_msr_fix(bool on) {
    wl_fpowner_msr_old = on ? 0u : 1u;
}

void wl_fpowner_set_fix(bool on) {
    g_fpo.fix_off = !on;
}

bool wl_fpowner_fix(void) {
    return !g_fpo.fix_off;
}

bool wl_fpowner_note_end(uint32_t owner, uint32_t self, uint32_t entry, bool reaped) {
    if (!wl_fpowner_ends_owner(owner, self)) {
        return false;
    }
    if (reaped) {
        g_fpo.reaped++;
    } else {
        g_fpo.exited++;
    }
    g_fpo.last_exit_entry = entry;
    g_fpo.last_exit_thread = self;
    if (g_fpo.fix_off) {
        return false;
    }
    g_fpo.cleared++;
    return true;
}

void wl_fpowner_note_broken(const WlFpownerRecord *r) {
    uint32_t seen = g_fpo.broken_tick + g_fpo.broken_thread;
    if (r->site == WL_FPOWNER_SITE_TICK) {
        g_fpo.broken_tick++;
    } else {
        g_fpo.broken_thread++;
    }
    if (seen == 0u) {
        g_fpo.broken = *r;
    }
}

void wl_fpowner_note_tick(bool skipped) {
    g_fpo.ticks++;
    if (skipped) {
        g_fpo.tick_skipped++;
    }
}

void wl_fpowner_note_checked(void) {
    g_fpo.checks++;
}

void wl_fpowner_note_watching(bool on) {
    g_fpo.watching = on;
}

void wl_fpguard_set(bool on) {
    g_fpo.guard = on;
}

bool wl_fpguard_on(void) {
    return g_fpo.guard;
}

bool wl_fpguard_due(uint32_t now_us, uint32_t period_us) {
    static uint32_t last_us;
    static bool ran;
    if (!g_fpo.guard || (ran && now_us - last_us < period_us)) {
        return false;
    }
    ran = true;
    last_us = now_us;
    return true;
}

// The single-precision pattern of run `run`, register `reg` (14..31), half `half` (0 ps0, 1 ps1): a
// normal number between 2 and 4 (exponent 0x80), its mantissa the run (10 bits), the register and the
// half, so no two are alike and a stale one names its run
static uint32_t pattern_word(uint32_t run, uint32_t reg, uint32_t half) {
    return 0x40000000u | (run & 0x3FFu) << 13 | (reg - 14u) << 1 | (half & 1u);
}

// f24's and f31's ps0: 1 + a fraction below 2^-23 (the low 29 bits of the mantissa not 0: no single holds it)
static uint64_t pattern_double(uint32_t run, uint32_t reg) {
    return 0x3FF0000000000000ull | (uint64_t)(run & 0xFFFFu) << 8 | (uint64_t)(reg - 14u) << 1 | 1u;
}

void wl_fpguard_pattern(uint32_t run, WlFpguardImage *out) {
    memset(out, 0, sizeof *out);
    for (uint32_t r = 14; r <= 31u; r++) {
        out->ps[2u * (r - 14u)] = pattern_word(run, r, 0);
        out->ps[2u * (r - 14u) + 1u] = pattern_word(run, r, 1);
    }
    out->d24 = pattern_double(run, 24);
    out->d31 = pattern_double(run, 31);
}

uint32_t wl_fpguard_run_of(uint32_t word, uint32_t reg, uint32_t half) {
    if ((word & 0xFFC0003Fu) != (0x40000000u | (reg - 14u) << 1 | (half & 1u))) {
        return UINT32_MAX;
    }
    return word >> 13 & 0x3FFu;
}

uint32_t wl_fpguard_compare(const WlFpguardImage *want, const WlFpguardImage *got, uint32_t *first_reg) {
    uint32_t bad = 0, first = 0;
    for (uint32_t r = 14; r <= 31u; r++) {
        bool differs;
        if (r == 24u || r == 31u) {
            // (their ps0 a double, loaded with lfd: the halves' single words after it are unspecified, BM
            // 2.2.3 p.80, so the double alone is compared)
            differs = (r == 24u ? want->d24 != got->d24 : want->d31 != got->d31);
            bad += differs ? 1u : 0u;
        } else {
            uint32_t i = 2u * (r - 14u);
            bool d0 = want->ps[i] != got->ps[i], d1 = want->ps[i + 1u] != got->ps[i + 1u];
            differs = d0 || d1;
            bad += (d0 ? 1u : 0u) + (d1 ? 1u : 0u);
        }
        if (differs && first == 0u) {
            first = r;
        }
    }
    if ((uint32_t)got->fpscr_before != (uint32_t)got->fpscr_after) {
        bad++;
    }
    if (first_reg != NULL) {
        *first_reg = first;
    }
    return bad;
}

void wl_fpguard_note(const WlFpguardRecord *r) {
    g_fpo.guard_runs++;
    if (r == NULL || r->bad == 0u) {
        return;
    }
    if (g_fpo.guard_bad++ == 0u) {
        g_fpo.bad = *r;
    }
}

void wl_fpowner_stats(WlFpownerStats *out) {
    memset(out, 0, sizeof *out);
    out->ticks = g_fpo.ticks;
    out->tick_skipped = g_fpo.tick_skipped;
    out->broken_tick = g_fpo.broken_tick;
    out->broken_thread = g_fpo.broken_thread;
    out->checks = g_fpo.checks;
    out->exited = g_fpo.exited;
    out->reaped = g_fpo.reaped;
    out->cleared = g_fpo.cleared;
    out->last_exit_entry = g_fpo.last_exit_entry;
    out->last_exit_thread = g_fpo.last_exit_thread;
    out->guard_runs = g_fpo.guard_runs;
    out->guard_bad = g_fpo.guard_bad;
    out->watching = g_fpo.watching;
    out->fix = !g_fpo.fix_off;
    out->guard = g_fpo.guard;
    out->msr_fix = wl_fpowner_msr_old == 0u;
    out->stale_irq = wl_fpowner_stale_irq;
    out->stale_dsi = wl_fpowner_stale_dsi;
}

static const char *site_name(uint32_t site) {
    switch (site) {
    case WL_FPOWNER_SITE_TICK: return "tick";
    case WL_FPOWNER_SITE_DSI: return "dsi slow path";
    case WL_FPOWNER_SITE_GUARD: return "fpguard";
    default: return "other";
    }
}

size_t wl_fpowner_record_line(const WlFpownerRecord *r, char *out, size_t size) {
    int w = snprintf(out, size,
                     "owner rule broken at the %s (tb %08x): thread %08x (state %u) pc %08x lr %08x r1 %08x msr %08x "
                     "runs with FP on, the owner is %08x (state %u, pc %08x lr %08x r1 %08x)",
                     site_name(r->site), (unsigned)r->tb, (unsigned)r->self, (unsigned)r->self_state, (unsigned)r->pc,
                     (unsigned)r->lr, (unsigned)r->r1, (unsigned)r->msr, (unsigned)r->owner, (unsigned)r->owner_state,
                     (unsigned)r->owner_pc, (unsigned)r->owner_lr, (unsigned)r->owner_r1);
    return w < 0 ? 0u : (size_t)w >= size ? size - 1u : (size_t)w;
}

// The sentinel's mismatch: one line for the record, then one for each register that differed
static void log_guard(const char *tag, const WlFpguardRecord *b) {
    WL_LOG_W(tag, "fp: fpguard mismatch in run %u at the %s (tb %08x): %u differed, the first f%u; FPSCR %08x -> %08x; "
             "msr %08x, thread %08x, owner %08x",
             (unsigned)b->run, site_name(b->site), (unsigned)b->tb, (unsigned)b->bad, (unsigned)b->first_reg,
             (unsigned)(uint32_t)b->got.fpscr_before, (unsigned)(uint32_t)b->got.fpscr_after, (unsigned)b->msr,
             (unsigned)b->self, (unsigned)b->owner);
    for (uint32_t r = 14; r <= 31u; r++) {
        if (r == 24u || r == 31u) {
            uint64_t w = r == 24u ? b->want.d24 : b->want.d31, g = r == 24u ? b->got.d24 : b->got.d31;
            if (w != g) {
                WL_LOG_W(tag, "fp: fpguard f%u ps0 %08x%08x, loaded %08x%08x", (unsigned)r, (unsigned)(g >> 32),
                         (unsigned)(uint32_t)g, (unsigned)(w >> 32), (unsigned)(uint32_t)w);
            }
            continue;
        }
        uint32_t i = 2u * (r - 14u);
        if (b->want.ps[i] != b->got.ps[i] || b->want.ps[i + 1u] != b->got.ps[i + 1u]) {
            uint32_t r0 = wl_fpguard_run_of(b->got.ps[i], r, 0), r1 = wl_fpguard_run_of(b->got.ps[i + 1u], r, 1);
            WL_LOG_W(tag, "fp: fpguard f%u %08x %08x, loaded %08x %08x (found: %s%u, %s%u)", (unsigned)r,
                     (unsigned)b->got.ps[i], (unsigned)b->got.ps[i + 1u], (unsigned)b->want.ps[i],
                     (unsigned)b->want.ps[i + 1u], r0 == UINT32_MAX ? "not a pattern " : "run ",
                     (unsigned)(r0 == UINT32_MAX ? 0u : r0), r1 == UINT32_MAX ? "not a pattern " : "run ",
                     (unsigned)(r1 == UINT32_MAX ? 0u : r1));
        }
    }
}

void wl_fpowner_log(const char *tag, bool status) {
    WlFpownerStats s;
    wl_fpowner_stats(&s);
    if (s.broken_tick + s.broken_thread != 0u && !g_fpo_log.broken) {
        char line[320];
        WlFpownerRecord r = g_fpo.broken;
        g_fpo_log.broken = true;
        (void)wl_fpowner_record_line(&r, line, sizeof line);
        WL_LOG_W(tag, "fp: %s", line);
    }
    if (s.guard_bad != 0u && !g_fpo_log.bad) {
        WlFpguardRecord b = g_fpo.bad;
        g_fpo_log.bad = true;
        log_guard(tag, &b);
    }
    if (s.exited + s.reaped != g_fpo_log.exited) {
        g_fpo_log.exited = s.exited + s.reaped;
        WL_LOG_W(tag, "fp: %u threads ended owning the FP unit (%u seen at the join), the last thread %08x entry %08x; "
                 "SPRG3 cleared %u times%s",
                 (unsigned)(s.exited + s.reaped), (unsigned)s.reaped, (unsigned)s.last_exit_thread,
                 (unsigned)s.last_exit_entry, (unsigned)s.cleared, s.fix ? "" : " (fpownerold: left as libogc does)");
    }
    if (s.stale_irq + s.stale_dsi != g_fpo_log.stale) {
        g_fpo_log.stale = s.stale_irq + s.stale_dsi;
        WL_LOG_W(tag, "fp: MSR[FP] written back on in a thread that does not own the unit %u times (interrupts off %u, "
                 "the DSI trampoline %u)%s",
                 (unsigned)(s.stale_irq + s.stale_dsi), (unsigned)s.stale_irq, (unsigned)s.stale_dsi,
                 s.msr_fix ? ": cleared each time" : " (fpmsrold: left on)");
    }
    // (the counts' line where something watches or something was counted: not on the host, which has none)
    if (status && (s.watching || s.guard || s.stale_irq + s.stale_dsi + s.broken_tick + s.broken_thread + s.exited +
                                                 s.reaped != 0u)) {
        WL_LOG_I(tag, "status: fp: stale MSR[FP] %u (irq off %u, dsi %u%s); owner rule broken %u (tick %u, thread %u); "
                 "%u ticks (%u after an FP trap), %u checks with FP on; owner exited %u (cleared %u%s); fpguard %s %u "
                 "runs, %u mismatches",
                 (unsigned)(s.stale_irq + s.stale_dsi), (unsigned)s.stale_irq, (unsigned)s.stale_dsi,
                 s.msr_fix ? "" : ", fpmsrold", (unsigned)(s.broken_tick + s.broken_thread), (unsigned)s.broken_tick,
                 (unsigned)s.broken_thread, (unsigned)s.ticks, (unsigned)s.tick_skipped, (unsigned)s.checks, (unsigned)(s.exited + s.reaped),
                 (unsigned)s.cleared, s.fix ? "" : ", fpownerold", s.guard ? "on" : "off", (unsigned)s.guard_runs,
                 (unsigned)s.guard_bad);
    }
}

void wl_fpowner_reset(void) {
    memset((void *)&g_fpo, 0, sizeof g_fpo);
    memset(&g_fpo_log, 0, sizeof g_fpo_log);
    wl_fpowner_msr_old = 0;
    wl_fpowner_stale_irq = 0;
    wl_fpowner_stale_dsi = 0;
}

#if !defined(__wii__)
// Off the Wii: no lazy FP, nothing to watch or clear
void wl_fpowner_thread_end(uint32_t entry) {
    (void)entry;
}

void wl_fpowner_reap(uint32_t kthread) {
    (void)kthread;
}

WlResult wl_fpowner_watch_start(uint32_t hz) {
    (void)hz;
    return WL_ERR_UNSUPPORTED;
}

void wl_fpowner_watch_stop(void) {
}

void wl_fpowner_check(uint32_t site) {
    (void)site;
}

WlResult wl_fpguard_run(uint32_t site, uint32_t spin_us) {
    (void)site;
    (void)spin_us;
    return WL_ERR_UNSUPPORTED;
}

void wl_fpowner_regs(WlFpownerRegs *out) {
    memset(out, 0, sizeof *out);
}
#endif
