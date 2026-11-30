// SPDX-License-Identifier: MIT
// The floating-point unit's owner: libogc's lazy FP rule kept when a thread ends, and the probes that
// watch the rule on the console (card 41's query walk that never ended; the trace is a working note outside the repository).
//
// libogc (tuxedo) switches the FP registers lazily. SPRG2 holds the running thread's KThread and SPRG3
// the thread whose values the FP registers hold (SPRG0-SPRG3 are the operating system's: Broadway
// manual 1.4 p.37). Every exception clears MSR[FP] (BM Table 4-6 p.166), rfi puts SRR1 back into
// the MSR (BM 4.3.4 p.165), and with MSR[FP] = 0 any FP instruction, a load, store or move included,
// takes the FP-unavailable exception (BM Table 4-4 p.162, 4.5.8 p.174). That trap saves the owner's
// 32 FPRs, their paired-single halves and the FPSCR into the owner's KThread, loads the running
// thread's and makes it the owner (tuxedo exception_asm.S:110-163); the interrupt return sets MSR[FP]
// exactly when the owner is the running thread (interrupt_asm.S:80-87). Everything rests on one rule:
// MSR[FP] = 1 in a thread means SPRG3 == SPRG2.
//
// - The fix (C2): KThreadExit never touches SPRG3 (tuxedo thread.c:217-235), and the join frees the
//   KThread (lwpc_thread.c:103-108), so a thread that ends while it owns the unit leaves SPRG3 at freed
//   memory: the next thread's FP trap writes 0x210 bytes (FPRs, halves, FPSCR) into whatever the block
//   is by then. wl_fpowner_thread_end (the platform's thread exit: its entry wrapper and
//   wl_platform_thread_exit) and wl_fpowner_reap (before the join frees the block) clear SPRG3 when it
//   names the ending thread, with interrupts off; an owner of NULL skips the save, as the nested trap's
//   path does (exception_asm.S:120-136). "fpownerold" (wl_fpowner_set_fix(false)) leaves SPRG3 as
//   libogc does; the count is kept either way.
// - P1, the rule's watch: a decrementer tick task (wl_fpowner_watch_start, 1 kHz; decrementer
//   exceptions are taken only with MSR[EE] = 1: BM 4.5.9 p.174) looks at the interrupted thread's saved
//   MSR, and wl_fpowner_check (the end of the DSI slow path, in the thread) at its own. A few loads and a
//   compare until it fires; then the first record is kept and logged once by wl_fpowner_log, and each
//   is counted. A tick whose exception already took an FP trap (an interrupt handler's FP: MSR[FP] on in
//   the handler, the owner cleared by the nested path) is skipped and counted.
// - P2, the FPR sentinel ("fpguard", off by default): wl_fpguard_run loads f14-f31's two halves with
//   patterns that name the run (psq_l, GQR0 = 0: BM 2.2.3 p.80) and f24 and f31's ps0 with doubles
//   no single holds (lfd), spins about 200 us with interrupts as the caller had them, and reads them all
//   back with the FPSCR. A mismatch is counted and its first kept: which register held what (a stale
//   pattern names the run it came from).
// - P3: the threads that ended while they owned the unit, counted (with the entry of the last).
// - P4's state: wl_fpowner_regs, the FPSCR, MSR, SPRG2 and SPRG3 as they are (the query walk's dump).
//
// Off the Wii there is no lazy FP: the probes count nothing, wl_fpowner_watch_start and wl_fpguard_run
// return WL_ERR_UNSUPPORTED, and wl_fpowner_regs reads zeros. The records, the decisions and the lines
// are this file's C on every target (fpowner.c; the tests).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/base/base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WL_MSR_FP 0x2000u // MSR[FP], bit 18 (BM Table 4-4 p.162)
#define WL_MSR_EE 0x8000u // MSR[EE], bit 16

// Where a broken rule was seen (WlFpownerRecord.site)
typedef enum WlFpownerSite {
    WL_FPOWNER_SITE_TICK = 1, // the decrementer's tick task: the interrupted thread's saved MSR
    WL_FPOWNER_SITE_DSI,      // the DSI slow path's end, in the faulting thread
    WL_FPOWNER_SITE_GUARD,    // wl_fpguard_run's end
    WL_FPOWNER_SITE_OTHER
} WlFpownerSite;

// The rule seen broken: the thread, the owner and the registers
typedef struct WlFpownerRecord {
    uint32_t site;                 // WlFpownerSite
    uint32_t tb;                   // the time base's low word when seen
    uint32_t pc, lr, r1, msr;      // the interrupted thread's saved ones (TICK) or the checker's caller's
    uint32_t self, owner;          // SPRG2 (the running KThread) and SPRG3 (the FP unit's owner)
    uint32_t self_state;           // the running KThread's state (tuxedo KThrState)
    uint32_t owner_state;          // the owner's KThread state, its saved pc, lr and r1 (0 for no owner)
    uint32_t owner_pc, owner_lr, owner_r1;
} WlFpownerRecord;

// f14-f31's halves (psq_st words, ps0 then ps1) and f24 and f31's ps0 as doubles
#define WL_FPGUARD_REGS 18u
#define WL_FPGUARD_WORDS (2u * WL_FPGUARD_REGS)
typedef struct WlFpguardImage {
    uint32_t ps[WL_FPGUARD_WORDS]; // f14 ps0, f14 ps1, f15 ps0, ... f31 ps1 (single-precision words)
    uint64_t d24, d31;             // f24's and f31's ps0 as doubles (stfd)
    uint64_t fpscr_before, fpscr_after; // mffs images (the low word the FPSCR)
} WlFpguardImage;

// A sentinel's mismatch: what it loaded, what it found, and the rule's registers after
typedef struct WlFpguardRecord {
    uint32_t run;       // the run (wl_fpguard_run's count) whose patterns these are
    uint32_t site;      // WlFpownerSite of the caller
    uint32_t bad;       // the halves that differed (f24's and f31's doubles count as one each), FPSCR as one
    uint32_t first_reg; // the first register that differed (14..31), 0 when only the FPSCR
    uint32_t msr, self, owner, tb;
    WlFpguardImage want, got;
} WlFpguardRecord;

typedef struct WlFpownerStats {
    uint32_t ticks;          // P1's tick task runs
    uint32_t tick_skipped;   // ticks whose exception had taken an FP trap already (not looked at)
    uint32_t broken_tick;    // the rule broken, seen by the tick task
    uint32_t broken_thread;  // the rule broken, seen in a thread (wl_fpowner_check)
    uint32_t checks;         // wl_fpowner_check calls that found MSR[FP] on and looked further
    uint32_t exited;         // threads that ended owning the unit (P3)
    uint32_t reaped;         // finished threads still the owner when joined (an exit the wrapper missed)
    uint32_t cleared;        // SPRG3 cleared for them (the fix; 0 with "fpownerold")
    uint32_t last_exit_entry; // the entry function of the last that ended owning it (0: unknown)
    uint32_t last_exit_thread;
    uint32_t guard_runs, guard_bad;
    uint32_t stale_irq, stale_dsi; // MSR[FP] written back stale (wl_fpowner_stale_irq, _dsi)
    bool watching, fix, msr_fix, guard;
} WlFpownerStats;

typedef struct WlFpownerRegs {
    bool valid; // false off the Wii (all zero)
    uint32_t fpscr, msr, sprg2, sprg3;
} WlFpownerRegs;

// ---- The decisions (pure: every target) ---------------------------------------------------------
// The rule broken: MSR[FP] on in a thread whose KThread `self` is not the owner `owner`
static inline bool wl_fpowner_rule_broken(uint32_t msr, uint32_t owner, uint32_t self) {
    return (msr & WL_MSR_FP) != 0u && owner != self;
}
// Whether a thread `self` that ends, with owner `owner`, leaves SPRG3 to be cleared (with the fix on)
static inline bool wl_fpowner_ends_owner(uint32_t owner, uint32_t self) {
    return self != 0u && owner == self;
}

// ---- The stale MSR[FP] (C1's trigger) ----------------------------------------------------------
// An mfmsr ... mtmsr pair that clears MSR[EE] with interrupts on between the two writes back the FP bit
// it read: an interrupt in between that moved the owner away (a thread switch and back, a handler's FP)
// leaves the thread with MSR[FP] = 1 and another thread's registers. wii/sdk_wii.h's wl_sdk_os_irq_off
// (the SDK's OSDisableInterrupts: the atomics, the MMU lock) and the DSI trampoline's way out
// (xbox/runtime/dsi_wii.c) look at the owner once interrupts are off and clear MSR[FP] when this thread
// is not it, counting each (read in place by the inlines and the trampoline). "fpmsrold"
// (wl_fpowner_set_msr_fix(false)): counted, MSR[FP] left as written.
extern uint32_t wl_fpowner_msr_old;
extern volatile uint32_t wl_fpowner_stale_irq, wl_fpowner_stale_dsi;
void wl_fpowner_set_msr_fix(bool on);

// ---- The fix and P3 ----------------------------------------------------------------------------
void wl_fpowner_set_fix(bool on); // on by default; "fpownerold" off
bool wl_fpowner_fix(void);
// The calling thread ends (the Wii's thread exit; `entry` its entry function, 0 unknown): counted when it
// owns the unit, and SPRG3 cleared with the fix on. Interrupts off inside; MSR[FP] off after.
void wl_fpowner_thread_end(uint32_t entry);
// KThread `kthread`, finished and not yet freed, about to be joined: SPRG3 cleared when it names it
void wl_fpowner_reap(uint32_t kthread);
// What wl_fpowner_thread_end and wl_fpowner_reap record (the common part: every target, the tests);
// returns whether SPRG3 is to be cleared
bool wl_fpowner_note_end(uint32_t owner, uint32_t self, uint32_t entry, bool reaped);

// ---- P1 ----------------------------------------------------------------------------------------
// The tick task at `hz` (1000: once a millisecond); off the Wii WL_ERR_UNSUPPORTED
WlResult wl_fpowner_watch_start(uint32_t hz);
void wl_fpowner_watch_stop(void);
// The rule checked in the calling thread (MSR[FP] read, then SPRG3 against SPRG2; on a mismatch again
// with interrupts off), `site` WlFpownerSite. Off the Wii nothing.
void wl_fpowner_check(uint32_t site);
// A broken rule seen (every target: the first record kept, each counted)
void wl_fpowner_note_broken(const WlFpownerRecord *r);
void wl_fpowner_note_tick(bool skipped);
// (the console's half: a check that found MSR[FP] on; the tick task started or stopped)
void wl_fpowner_note_checked(void);
void wl_fpowner_note_watching(bool on);

// ---- P2 ----------------------------------------------------------------------------------------
void wl_fpguard_set(bool on); // off by default; "fpguard" on
bool wl_fpguard_on(void);
// One sentinel run (the caller's f14-f31 kept): WL_OK clean, WL_ERR_STATE a mismatch (recorded),
// WL_ERR_UNSUPPORTED off the Wii, WL_ERR_STATE too when off (nothing run). `spin_us` the wait.
WlResult wl_fpguard_run(uint32_t site, uint32_t spin_us);
// wl_fpguard_run at most once every `period_us` (the DSI slow path's: once a frame), when on
bool wl_fpguard_due(uint32_t now_us, uint32_t period_us);
// The patterns of run `run` (every target)
void wl_fpguard_pattern(uint32_t run, WlFpguardImage *out);
// The halves and doubles that differ between `want` and `got`, and the FPSCR when got's after is not its
// before; *first_reg the first register (or 0)
uint32_t wl_fpguard_compare(const WlFpguardImage *want, const WlFpguardImage *got, uint32_t *first_reg);
// The run a single-precision pattern word came from (wl_fpguard_pattern's), or UINT32_MAX for none
uint32_t wl_fpguard_run_of(uint32_t word, uint32_t reg, uint32_t half);
void wl_fpguard_note(const WlFpguardRecord *r);

// ---- P4 and the log ----------------------------------------------------------------------------
void wl_fpowner_regs(WlFpownerRegs *out);
void wl_fpowner_stats(WlFpownerStats *out);
// A broken rule's line (what wl_fpowner_log writes after "fp: "): the length written
size_t wl_fpowner_record_line(const WlFpownerRecord *r, char *out, size_t size);
// The first record of each kind once (warnings), and with `status` the counts' status line
// ("status: fp: owner rule broken N (tick N, thread N), ...")
void wl_fpowner_log(const char *tag, bool status);
// Forgets every count and record (the tests)
void wl_fpowner_reset(void);

#ifdef __cplusplus
}
#endif
