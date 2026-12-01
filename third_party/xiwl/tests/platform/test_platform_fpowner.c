// SPDX-License-Identifier: MIT
// The FP unit's owner (wl/platform/fpowner.h), on every target: the rule's decision, the end of a thread
// that owns the unit (the fix clears SPRG3, "fpownerold" counts and leaves it), a model of libogc's lazy
// FP that shows what the dangling owner does to freed memory and that the fix stops it, the probes'
// records (the first kept, each counted), the sentinel's patterns and compare, the log's lines (each record
// once, the status line only where something watches), and that nothing runs off the Wii.
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/fpowner.h"

static char g_lines[16][512];
static unsigned g_line_count;

static void sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    (void)level;
    (void)tag;
    if (strstr(line, "fp:") == NULL) {
        return;
    }
    if (g_line_count < 16u) {
        snprintf(g_lines[g_line_count], sizeof g_lines[0], "%s", line);
    }
    g_line_count++;
}

static void capture(void) {
    g_line_count = 0;
    wl_log_set_sink(sink, NULL);
}

static void release(void) {
    wl_log_set_sink(NULL, NULL);
}

TEST the_rule_is_fp_on_means_the_owner(void) {
    const uint32_t self = 0x80123400u, other = 0x80567800u;
    ASSERT(!wl_fpowner_rule_broken(0, other, self));               // (the unit off: anything goes)
    ASSERT(!wl_fpowner_rule_broken(WL_MSR_FP, self, self));        // (on, and its own)
    ASSERT(wl_fpowner_rule_broken(WL_MSR_FP, other, self));        // (on with another thread's registers)
    ASSERT(wl_fpowner_rule_broken(WL_MSR_FP | WL_MSR_EE, 0, self)); // (on with no owner: C1's signature)
    ASSERT(wl_fpowner_ends_owner(self, self));
    ASSERT(!wl_fpowner_ends_owner(other, self));
    ASSERT(!wl_fpowner_ends_owner(0, 0));
    PASS();
}

TEST an_owner_that_ends_is_cleared_and_counted(void) {
    WlFpownerStats s;
    wl_fpowner_reset();
    wl_fpowner_set_fix(true);
    ASSERT(!wl_fpowner_note_end(0x80000200u, 0x80000100u, 0x80004000u, false)); // (not the owner: nothing)
    ASSERT(wl_fpowner_note_end(0x80000100u, 0x80000100u, 0x80004000u, false));
    ASSERT(wl_fpowner_note_end(0x80000300u, 0x80000300u, 0, true)); // (seen at the join)
    wl_fpowner_stats(&s);
    ASSERT_EQ(1u, s.exited);
    ASSERT_EQ(1u, s.reaped);
    ASSERT_EQ(2u, s.cleared);
    ASSERT_EQ_FMT(0x80000300u, s.last_exit_thread, "%x");
    ASSERT(s.fix);
    // "fpownerold": counted, left
    wl_fpowner_set_fix(false);
    ASSERT(!wl_fpowner_note_end(0x80000400u, 0x80000400u, 0x80004100u, false));
    wl_fpowner_stats(&s);
    ASSERT_EQ(2u, s.exited);
    ASSERT_EQ(2u, s.cleared);
    ASSERT(!s.fix);
    wl_fpowner_set_fix(true);
    PASS();
}

// libogc's lazy FP in miniature (tuxedo exception_asm.S:110-163): the owner's registers saved into its
// block on another thread's first FP instruction, then that thread's loaded. A thread that ends owning
// the unit, its block freed and used again, takes the save into whatever lives there, unless its end
// cleared the owner (wl_fpowner_note_end's answer).
typedef struct {
    uint64_t fpr[4]; // (a block's FP save area, in place of the KThread's 0x210 bytes)
} Block;

static void trap(Block *blocks, uint32_t *owner, uint32_t self, const uint64_t regs[4]) {
    if (*owner != 0u && *owner != self) {
        memcpy(blocks[*owner - 1u].fpr, regs, sizeof blocks[0].fpr); // (the owner's save: into its block)
    }
    *owner = self;
}

TEST the_fix_keeps_a_freed_block_whole(void) {
    const uint64_t regs[4] = {0x3ff0000000000001ull, 2, 3, 4};
    for (int fix = 0; fix <= 1; fix++) {
        Block blocks[2];
        uint32_t owner = 0;
        wl_fpowner_reset();
        wl_fpowner_set_fix(fix != 0);
        trap(blocks, &owner, 1, regs); // (thread 1 computes: it owns the unit)
        if (wl_fpowner_note_end(owner, 1, 0, false)) {
            owner = 0; // (its end: SPRG3 cleared)
        }
        // (its block freed and given to something else: a vertex buffer's words)
        memset(blocks[0].fpr, 0xAB, sizeof blocks[0].fpr);
        trap(blocks, &owner, 2, regs); // (thread 2's first FP instruction)
        bool whole = blocks[0].fpr[0] == 0xABABABABABABABABull && blocks[0].fpr[3] == 0xABABABABABABABABull;
        ASSERT_EQ(fix != 0, whole);
    }
    wl_fpowner_set_fix(true);
    PASS();
}

TEST the_first_broken_rule_is_kept_and_each_counted(void) {
    WlFpownerStats s;
    WlFpownerRecord r = {.site = WL_FPOWNER_SITE_TICK, .pc = 0x80649754u, .self = 0x92be8a40u, .owner = 0};
    WlFpownerRecord r2 = {.site = WL_FPOWNER_SITE_DSI, .pc = 0x80001234u, .self = 0x92be8a40u, .owner = 0x81000000u};
    wl_fpowner_reset();
    wl_fpowner_note_tick(false);
    wl_fpowner_note_tick(true);
    wl_fpowner_note_broken(&r);
    wl_fpowner_note_broken(&r2);
    wl_fpowner_note_broken(&r);
    wl_fpowner_stats(&s);
    ASSERT_EQ(2u, s.ticks);
    ASSERT_EQ(1u, s.tick_skipped);
    ASSERT_EQ(2u, s.broken_tick);
    ASSERT_EQ(1u, s.broken_thread);
    capture();
    wl_fpowner_log("t", false);
    wl_fpowner_log("t", false); // (once: nothing new)
    release();
    ASSERT_EQ(1u, g_line_count);
    ASSERT(strstr(g_lines[0], "owner rule broken at the tick") != NULL);
    ASSERT(strstr(g_lines[0], "pc 80649754") != NULL);
    ASSERT(strstr(g_lines[0], "the owner is 00000000") != NULL);
    PASS();
}

TEST patterns_are_normal_distinct_and_name_their_run(void) {
    WlFpguardImage a, b;
    wl_fpguard_pattern(7, &a);
    wl_fpguard_pattern(8, &b);
    for (uint32_t i = 0; i < WL_FPGUARD_WORDS; i++) {
        uint32_t e = a.ps[i] >> 23 & 0xFFu;
        ASSERT_EQ_FMT(0x80u, e, "%x"); // (normal: psq_st keeps it, a denormal it would not, BM 2.2.3 p.80)
        ASSERT(a.ps[i] != b.ps[i]);
        for (uint32_t j = 0; j < i; j++) {
            ASSERT(a.ps[i] != a.ps[j]);
        }
        ASSERT_EQ(7u, wl_fpguard_run_of(a.ps[i], 14u + i / 2u, i % 2u));
        ASSERT_EQ(UINT32_MAX, wl_fpguard_run_of(a.ps[i], 14u + i / 2u, (i + 1u) % 2u)); // (not the other half's)
    }
    // (f24's and f31's ps0: doubles a single cannot hold, so a save that kept ps0 as a single shows)
    ASSERT((a.d24 & 0x1FFFFFFFull) != 0u);
    ASSERT((a.d31 & 0x1FFFFFFFull) != 0u);
    ASSERT(a.d24 != a.d31 && a.d24 != b.d24);
    PASS();
}

TEST compare_names_what_differed(void) {
    WlFpguardImage want, got, old;
    uint32_t first = 99;
    wl_fpguard_pattern(3, &want);
    got = want;
    got.fpscr_before = got.fpscr_after = 0x00000004u;
    ASSERT_EQ(0u, wl_fpguard_compare(&want, &got, &first));
    ASSERT_EQ(0u, first);
    // f24's and f31's single words are not looked at (unspecified after lfd), their doubles are
    got.ps[2u * (24u - 14u)] ^= 1u;
    got.ps[2u * (31u - 14u) + 1u] ^= 1u;
    ASSERT_EQ(0u, wl_fpguard_compare(&want, &got, &first));
    got.d31 ^= 1u;
    ASSERT_EQ(1u, wl_fpguard_compare(&want, &got, &first));
    ASSERT_EQ(31u, first);
    // a register gone back to an earlier run's patterns: both halves, the first named, the run found
    wl_fpguard_pattern(2, &old);
    got.ps[2u * (16u - 14u)] = old.ps[2u * (16u - 14u)];
    got.ps[2u * (16u - 14u) + 1u] = old.ps[2u * (16u - 14u) + 1u];
    got.fpscr_after = 0x00000005u;
    ASSERT_EQ(4u, wl_fpguard_compare(&want, &got, &first));
    ASSERT_EQ(16u, first);
    ASSERT_EQ(2u, wl_fpguard_run_of(got.ps[2u * (16u - 14u)], 16, 0));
    // the record and its lines, once
    WlFpguardRecord rec = {.run = 3, .site = WL_FPOWNER_SITE_DSI, .bad = 4, .first_reg = 16, .want = want, .got = got};
    wl_fpowner_reset();
    wl_fpguard_note(NULL);
    wl_fpguard_note(&rec);
    WlFpownerStats s;
    wl_fpowner_stats(&s);
    ASSERT_EQ(2u, s.guard_runs);
    ASSERT_EQ(1u, s.guard_bad);
    capture();
    wl_fpowner_log("t", false);
    wl_fpowner_log("t", false);
    release();
    ASSERT_EQ(3u, g_line_count); // (the mismatch, f16, f31)
    ASSERT(strstr(g_lines[0], "fpguard mismatch in run 3 at the dsi slow path") != NULL);
    ASSERT(strstr(g_lines[0], "the first f16") != NULL);
    ASSERT(strstr(g_lines[1], "f16") != NULL && strstr(g_lines[1], "found: run 2, run 2") != NULL);
    ASSERT(strstr(g_lines[2], "f31 ps0") != NULL);
    PASS();
}

TEST the_status_line_only_where_something_watches(void) {
    wl_fpowner_reset();
    capture();
    wl_fpowner_log("t", true);
    release();
    ASSERT_EQ(0u, g_line_count); // (the host: nothing watches, nothing counted)
    wl_fpowner_note_watching(true);
    wl_fpowner_set_msr_fix(false);
    wl_fpowner_stale_irq = 2;
    wl_fpowner_stale_dsi = 1;
    ASSERT(wl_fpowner_note_end(0x80000100u, 0x80000100u, 0x80004000u, false));
    capture();
    wl_fpowner_log("t", true);
    release();
    ASSERT_EQ(3u, g_line_count); // (the threads ended owning it, the stale MSR[FP], the status)
    ASSERT(strstr(g_lines[0], "1 threads ended owning the FP unit") != NULL);
    ASSERT(strstr(g_lines[1], "3 times (interrupts off 2, the DSI trampoline 1) (fpmsrold: left on)") != NULL);
    ASSERT(strstr(g_lines[2], "status: fp: stale MSR[FP] 3 (irq off 2, dsi 1, fpmsrold)") != NULL);
    ASSERT(strstr(g_lines[2], "owner exited 1 (cleared 1)") != NULL);
    wl_fpowner_reset();
    PASS();
}

TEST the_guard_runs_once_a_period_when_on(void) {
    wl_fpowner_reset();
    wl_fpguard_set(false);
    ASSERT(!wl_fpguard_due(1000u, 33333u));
    wl_fpguard_set(true);
    ASSERT(wl_fpguard_due(1000u, 33333u));
    ASSERT(!wl_fpguard_due(2000u, 33333u));
    ASSERT(wl_fpguard_due(1000u + 33333u, 33333u));
    wl_fpguard_set(false);
    PASS();
}

TEST nothing_runs_off_the_wii(void) {
#if !defined(__wii__)
    WlFpownerRegs r;
    memset(&r, 0xFF, sizeof r);
    wl_fpowner_regs(&r);
    ASSERT(!r.valid);
    ASSERT_EQ(0u, r.msr);
    ASSERT_EQ(WL_ERR_UNSUPPORTED, wl_fpowner_watch_start(1000u));
    wl_fpguard_set(true);
    ASSERT_EQ(WL_ERR_UNSUPPORTED, wl_fpguard_run(WL_FPOWNER_SITE_OTHER, 200u));
    wl_fpguard_set(false);
    wl_fpowner_check(WL_FPOWNER_SITE_DSI);
    wl_fpowner_thread_end(0);
    wl_fpowner_reap(0x80000100u);
    WlFpownerStats s;
    wl_fpowner_stats(&s);
    ASSERT_EQ(0u, s.checks + s.exited + s.reaped);
#endif
    PASS();
}

SUITE(fpowner_suite) {
    RUN_TEST(the_rule_is_fp_on_means_the_owner);
    RUN_TEST(an_owner_that_ends_is_cleared_and_counted);
    RUN_TEST(the_fix_keeps_a_freed_block_whole);
    RUN_TEST(the_first_broken_rule_is_kept_and_each_counted);
    RUN_TEST(patterns_are_normal_distinct_and_name_their_run);
    RUN_TEST(compare_names_what_differed);
    RUN_TEST(the_status_line_only_where_something_watches);
    RUN_TEST(the_guard_runs_once_a_period_when_on);
    RUN_TEST(nothing_runs_off_the_wii);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fpowner_suite);
    GREATEST_MAIN_END();
}
