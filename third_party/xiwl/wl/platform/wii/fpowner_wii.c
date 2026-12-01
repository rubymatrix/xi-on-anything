// SPDX-License-Identifier: MIT
// The FP unit's owner on the console (fpowner.h): SPRG2 (the running KThread) and SPRG3 (the owner)
// read and, at a thread's end, SPRG3 cleared; the rule's tick task; the FPR sentinel.
//
// The tick task runs in the decrementer's exception, which libogc gives to its tick tasks alone
// (tuxedo interrupt.c:96-101): the interrupted thread's MSR is its KThread's saved one (interrupt_asm.S
// stores SRR1 there before the dispatch), and the handler itself starts with MSR[FP] = 0 (BM Table 4-6
// p.166). A tick task before this one in the same exception that ran FP took the nested trap, which
// cleared the owner and came back with MSR[FP] on (exception_asm.S:55-60, 132-136): such a tick is not
// looked at. (One that ran FP and then turned the unit off again, with PPCIrqLockByMsr, would read as an
// owner of NULL: none of this program's tick tasks does.)
#include <stddef.h>
#include <string.h>
#include <tuxedo/ppc/clock.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/ppc/spr.h>
#include <tuxedo/thread.h>
#include <tuxedo/tick.h>

#include "wl/platform/fpowner.h"

_Static_assert(offsetof(KThread, ctx) == 0, "SPRG2 and SPRG3 point at a KThread's context, its first member");
_Static_assert(MSR_FP == WL_MSR_FP && MSR_EE == WL_MSR_EE, "fpowner.h's MSR bits are tuxedo's");

// ---- The fix and P3 ----------------------------------------------------------------------------

void wl_fpowner_thread_end(uint32_t entry) {
    // (interrupts off and the unit off: the owner cannot change under the look, and no FP instruction
    // between here and KThreadExit makes this thread the owner again without a trap)
    PPCIrqState st = PPCIrqLockByMsr();
    uint32_t self = PPCMfspr(SPRG2), owner = PPCMfspr(SPRG3);
    if (wl_fpowner_note_end(owner, self, entry, false)) {
        PPCMtspr(SPRG3, 0);
    }
    PPCIrqUnlockByMsr(st);
}

void wl_fpowner_reap(uint32_t kthread) {
    PPCIrqState st = PPCIrqLockByMsr();
    if (wl_fpowner_note_end(PPCMfspr(SPRG3), kthread, 0, true)) {
        PPCMtspr(SPRG3, 0); // (finished: it never runs again, so nothing of it is lost)
    }
    PPCIrqUnlockByMsr(st);
}

// ---- P1 ----------------------------------------------------------------------------------------

static KTickTask g_watch;

static void record_of(WlFpownerRecord *r, uint32_t site, const KThread *self, uint32_t owner, uint32_t pc,
                      uint32_t lr, uint32_t r1, uint32_t msr) {
    memset(r, 0, sizeof *r);
    r->site = site;
    r->tb = (uint32_t)PPCMftb();
    r->pc = pc;
    r->lr = lr;
    r->r1 = r1;
    r->msr = msr;
    r->self = (uint32_t)(uintptr_t)self;
    r->self_state = self != NULL ? self->state : 0u;
    r->owner = owner;
    if (owner != 0u) {
        // (the owner's block as it is: it may be a finished thread's, freed)
        const KThread *o = (const KThread *)(uintptr_t)owner;
        r->owner_state = o->state;
        r->owner_pc = o->ctx.pc;
        r->owner_lr = o->ctx.lr;
        r->owner_r1 = o->ctx.gpr[1];
    }
}

// (the decrementer's exception, interrupts off)
static void watch_tick(KTickTask *task) {
    (void)task;
    if ((PPCMfmsr() & MSR_FP) != 0u) {
        wl_fpowner_note_tick(true); // (an earlier tick task's FP trap in this exception: the owner moved)
        return;
    }
    wl_fpowner_note_tick(false);
    const KThread *self = KThreadGetSelf();
    uint32_t owner = PPCMfspr(SPRG3);
    if (!wl_fpowner_rule_broken(self->ctx.msr, owner, (uint32_t)(uintptr_t)self)) {
        return;
    }
    WlFpownerRecord r;
    record_of(&r, WL_FPOWNER_SITE_TICK, self, owner, self->ctx.pc, self->ctx.lr, self->ctx.gpr[1], self->ctx.msr);
    wl_fpowner_note_broken(&r);
}

WlResult wl_fpowner_watch_start(uint32_t hz) {
    if (hz == 0u || hz > 10000u) {
        return WL_ERR_ARG;
    }
    if (g_watch.fn != NULL) {
        return WL_ERR_STATE;
    }
    KTickTaskStart(&g_watch, watch_tick, PPC_TIMER_CLOCK / hz, PPC_TIMER_CLOCK / hz);
    wl_fpowner_note_watching(true);
    return WL_OK;
}

void wl_fpowner_watch_stop(void) {
    if (g_watch.fn == NULL) {
        return;
    }
    KTickTaskStop(&g_watch);
    wl_fpowner_note_watching(false);
}

// (the window of wl_fpowner_check's look: the instructions an interrupt could come back to between its
// mfmsr and its mtmsr)
extern const uint32_t wl_fpowner_check_window[];

__attribute__((noinline, noclone)) void wl_fpowner_check(uint32_t site) {
    if ((PPCMfmsr() & MSR_FP) == 0u || PPCMfspr(SPRG3) == PPCMfspr(SPRG2)) {
        return; // (the unit off, or this thread's: the rule holds; an interrupt between the reads may move
                // the owner, so a mismatch is looked at again below)
    }
    // Interrupts off with MSR[FP] cleared in the same mtmsr, as PPCIrqLockByMsr does: an MSR[FP] read with
    // interrupts on is never written back (wl_sdk_os_irq_off's race, fpowner.h). The look is MSR[FP] as the
    // mfmsr read it and the owner after: an interrupt between the two (the thread's saved pc in the window)
    // may have moved the owner legally and is not counted. The unit stays off after; the next FP
    // instruction traps and makes this thread the owner.
    uint32_t msr, t;
    __asm__ volatile("    .globl wl_fpowner_check_window\n"
                     "    mfmsr   %0\n"
                     "wl_fpowner_check_window:\n"
                     "    rlwinm  %1, %0, 0, 19, 15\n" // (EE, PR and FP off: bits 16-18; PR is 0 here)
                     "    mtmsr   %1\n"
                     : "=&r"(msr), "=&r"(t)::"memory");
    uint32_t owner = PPCMfspr(SPRG3);
    const KThread *self = KThreadGetSelf();
    uint32_t pc = self->ctx.pc, window = (uint32_t)(uintptr_t)wl_fpowner_check_window;
    wl_fpowner_note_checked();
    if (wl_fpowner_rule_broken(msr, owner, (uint32_t)(uintptr_t)self) && (pc < window || pc > window + 4u)) {
        uint32_t r1;
        __asm__ volatile("mr %0, 1" : "=r"(r1));
        WlFpownerRecord r;
        record_of(&r, site, self, owner, (uint32_t)(uintptr_t)__builtin_return_address(0),
                  (uint32_t)(uintptr_t)__builtin_return_address(0), r1, msr);
        wl_fpowner_note_broken(&r);
    }
    PPCMtmsr(PPCMfmsr() | (msr & MSR_EE));
}

// ---- P2 ----------------------------------------------------------------------------------------

// wl_fpguard_wii(want ps r3, want doubles r4 (f24's, f31's), got r5, spin ticks r6, save r7 (288 bytes)):
// the caller's f14-f31 saved (psq_st then stfd) and put back at the end (psq_l then lfd), the sequence
// that restores a register whatever its format (BM 2.2.3 p.80; GQR0 is 0, platform.h); between, the
// patterns loaded (psq_l: both halves; lfd: f24's and f31's ps0), the time base spun on for r6 ticks with
// MSR as the caller has it, and every half, the two doubles and the FPSCR (before and after) stored.
// Registers by number (the assembler is not given -mregnames); f0, r8, r9 and CR0 are used.
void wl_fpguard_wii(const uint32_t *want_ps, const uint64_t *want_d, WlFpguardImage *got, uint32_t ticks,
                    uint64_t *save);
_Static_assert(offsetof(WlFpguardImage, d24) == 144 && offsetof(WlFpguardImage, d31) == 152 &&
                   offsetof(WlFpguardImage, fpscr_before) == 160 && offsetof(WlFpguardImage, fpscr_after) == 168,
               "wl_fpguard_wii's offsets");
__asm__("    .section .text.wl_fpguard_wii,\"ax\",@progbits\n"
        "    .globl wl_fpguard_wii\n"
        "wl_fpguard_wii:\n"
        "    .irp n,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "    psq_st  \\n, (\\n-14)*8(7), 0, 0\n"
        "    stfd    \\n, 144+(\\n-14)*8(7)\n"
        "    .endr\n"
        "    mffs    0\n"
        "    stfd    0, 160(5)\n"
        "    .irp n,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "    psq_l   \\n, (\\n-14)*8(3), 0, 0\n"
        "    .endr\n"
        "    lfd     24, 0(4)\n"
        "    lfd     31, 8(4)\n"
        "    mftb    8\n"
        "1:\n"
        "    mftb    9\n"
        "    subf    9, 8, 9\n"
        "    cmplw   9, 6\n"
        "    blt     1b\n"
        "    .irp n,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "    psq_st  \\n, (\\n-14)*8(5), 0, 0\n"
        "    .endr\n"
        "    stfd    24, 144(5)\n"
        "    stfd    31, 152(5)\n"
        "    mffs    0\n"
        "    stfd    0, 168(5)\n"
        "    .irp n,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "    psq_l   \\n, (\\n-14)*8(7), 0, 0\n"
        "    lfd     \\n, 144+(\\n-14)*8(7)\n"
        "    .endr\n"
        "    blr\n"
        "    .previous\n");

WlResult wl_fpguard_run(uint32_t site, uint32_t spin_us) {
    static uint32_t runs;
    if (!wl_fpguard_on()) {
        return WL_ERR_STATE;
    }
    uint32_t run = __atomic_add_fetch(&runs, 1u, __ATOMIC_ACQ_REL);
    WlFpguardImage want, got;
    uint64_t save[36];
    wl_fpguard_pattern(run, &want);
    memset(&got, 0, sizeof got);
    wl_fpguard_wii(want.ps, &want.d24, &got, (uint32_t)((uint64_t)PPC_TIMER_CLOCK * spin_us / 1000000u), save);
    uint32_t msr = PPCMfmsr(), first = 0, bad = wl_fpguard_compare(&want, &got, &first);
    PPCIrqState st = PPCIrqLockByMsr();
    if (bad == 0u) {
        wl_fpguard_note(NULL);
    } else {
        static WlFpguardRecord rec; // (interrupts off: one at a time)
        rec.run = run;
        rec.site = site;
        rec.bad = bad;
        rec.first_reg = first;
        rec.msr = msr;
        rec.self = PPCMfspr(SPRG2);
        rec.owner = PPCMfspr(SPRG3);
        rec.tb = (uint32_t)PPCMftb();
        rec.want = want;
        rec.got = got;
        wl_fpguard_note(&rec);
    }
    PPCIrqUnlockByMsr(st);
    return bad == 0u ? WL_OK : WL_ERR_STATE;
}

// ---- P4 ----------------------------------------------------------------------------------------

void wl_fpowner_regs(WlFpownerRegs *out) {
    union {
        double d;
        uint64_t u;
    } f;
    memset(out, 0, sizeof *out);
    out->valid = true;
    out->msr = PPCMfmsr();
    out->sprg2 = PPCMfspr(SPRG2);
    out->sprg3 = PPCMfspr(SPRG3);
    __asm__ volatile("mffs %0" : "=f"(f.d));
    out->fpscr = (uint32_t)f.u;
}
