// SPDX-License-Identifier: MIT
// The hardware counters' engine (wl/platform/hwcount.h) on every host, against a fake machine whose
// clock, performance monitor and GPU counters the test sets: the register encodings, the modulo
// arithmetic, medians, the control file, the verdict on each kind of frame, the rotation of
// groups through the frames, waits left out of the processor's counts, the marks' timeline, the
// self-test that finds counters that do not count (Dolphin's) and the log block.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "greatest.h"
#include "wl/platform/hwcount.h"

#define TB 60750000ull
#define FRAME_TICKS (TB / 30u) // 33.3 ms

// --- the fake machine ---------------------------------------------------------------------------
typedef struct Scenario {
    uint32_t ipc_m;          // instructions completed per 1000 cycles
    uint32_t l1d_miss_pki;
    uint32_t mispredict_pki;
    uint32_t l1i_miss_pki;
    uint32_t ic_stall_pm;    // per mille of cycles
    uint32_t dc_load_pm;
    uint32_t br_stall_pm;
    uint32_t xf_in_pm, xf_out_pm, ras_pm, xfrm_pm, lit_pm, bot_pm, txstall_pm, txidle_pm, vcstall_pm;
    uint32_t verts, tris, quads, texels, tc_miss;
    uint32_t vc_check, vc_miss, vc_stall_pm;
    uint32_t fifo;           // bytes
} Scenario;

typedef struct Fake {
    uint64_t now;
    Scenario sc;
    bool cpu_counts;         // false: the counters read zero (Dolphin)
    bool cycles_only;        // only event 1 counts (an emulator that models the cycles alone)
    bool gp_counts;
    bool have_cpu, have_gp;
    // the performance monitor
    uint8_t sel[4];
    uint32_t threshold;
    uint64_t cpu_start_at;
    uint32_t cfg[WL_HWCOUNT_CFG_WORDS]; // what cpu_config gives
    uint32_t l2_enhanced;               // l2_enhance's calls
    // the GPU
    WlHwgpGroup group;
    uint64_t gp_start_at;
    bool gp_started;
    uint32_t vertex_slot0, vertex_slot1; // where a vertex count shows up in the self-test
    uint32_t tokens;
    WlHwcountTokenFn hook;
    void *hook_arg;
    uint32_t fifo_hz;
    uint32_t fifo_late; // what fifo_late reports
    char lines[64][256];
    uint32_t line_count;
} Fake;

static uint64_t f_ticks(void *u) {
    return ((Fake *)u)->now;
}

static void f_cpu_start(void *u, const uint8_t sel[4], uint32_t threshold) {
    Fake *f = u;

    f->threshold = threshold;
    memcpy(f->sel, sel, 4);
    f->cpu_start_at = f->now;
}

static uint32_t event_count(const Fake *f, uint32_t pmc, uint8_t event, uint64_t cycles) {
    const Scenario *s = &f->sc;
    uint64_t instr = cycles * s->ipc_m / 1000u;

    switch (event) {
    case 1:
        return (uint32_t)cycles;
    case 2:
        return (uint32_t)instr;
    case 4:
        return (uint32_t)(instr * 11u / 10u);
    case 10: // PMC1: loads over the threshold: 60% of the L1 data misses over 0, 30% over 16, 10% over 63
        return (uint32_t)(instr * s->l1d_miss_pki / 1000u * (f->threshold >= 63u ? 100u : f->threshold >= 16u ? 300u : 600u) /
                          1000u);
    case 16: // PMC2: right in the first speculative stream (900 of 1000 unresolved), PMC3: in the second (40)
        return (uint32_t)(instr / 10u * (pmc == 2 ? 900u : 40u) / 1000u);
    case 5: // PMC2: L1 instruction misses, PMC3: L1 data misses, PMC4: L2 castouts
        if (pmc == 2) {
            return (uint32_t)(instr * s->l1i_miss_pki / 1000u);
        }
        return pmc == 3 ? (uint32_t)(instr * s->l1d_miss_pki / 1000u) : (uint32_t)(cycles / 50u);
    case 6:
        return (uint32_t)(cycles / 100u);
    case 7: // PMC1: L2 hits; PMC2, PMC3: L2 misses
        return (uint32_t)(cycles / (pmc == 1 ? 40u : 200u));
    case 8: // PMC2: predicted not taken, PMC3: predicted taken, PMC4: mispredicted
        return pmc == 4 ? (uint32_t)(instr * s->mispredict_pki / 1000u) : (uint32_t)(instr / 20u);
    case 11:
        return (uint32_t)(instr / 10u);
    case 12:
        return 7u;
    case 13: // PMC2: L1 castouts, PMC4: integer instructions
        return pmc == 2 ? (uint32_t)(cycles / 300u) : (uint32_t)(instr / 2u);
    case 14: // PMC4: the branch unit held by two unresolved branches
        return (uint32_t)(cycles * s->br_stall_pm / 1000u);
    case 15: // PMC2: instruction fetch miss cycles, PMC3: data load miss cycles
        return (uint32_t)(cycles * (pmc == 2 ? s->ic_stall_pm : s->dc_load_pm) / 1000u);
    case 17:
        return (uint32_t)(cycles / 100u);
    default:
        return 0;
    }
}

static void f_cpu_read(void *u, uint32_t pmc[4]) {
    Fake *f = u;
    uint64_t cycles = (f->now - f->cpu_start_at) * 12u;
    uint32_t i;

    for (i = 0; i < 4; i++) {
        bool counts = f->cpu_counts && (!f->cycles_only || f->sel[i] == 1u);

        pmc[i] = counts ? event_count(f, i + 1u, f->sel[i], cycles) : 0u;
    }
}

static void f_cpu_stop(void *u) {
    (void)u;
}

static void f_gp_start(void *u, const WlHwgpGroup *g, bool vcache) {
    Fake *f = u;

    (void)vcache;
    f->group = *g;
    f->gp_start_at = f->now;
    f->gp_started = true;
}

static uint32_t gp_value(const Fake *f, uint8_t perf, bool second, uint64_t clocks) {
    const Scenario *s = &f->sc;

    if (!second) {
        switch (perf) {
        case 3:
            return (uint32_t)(clocks * s->xf_in_pm / 1000u);
        case 5:
            return (uint32_t)(clocks * s->xfrm_pm / 1000u);
        case 6:
            return (uint32_t)(clocks * s->lit_pm / 1000u);
        case 7:
            return (uint32_t)(clocks * s->bot_pm / 1000u);
        case 13:
            return s->tris;
        case 28:
            return s->quads;
        case 0:
            return s->verts; // GX_PERF0_VERTICES (the self-test's)
        default:
            return 0;
        }
    }
    switch (perf) {
    case 16:
        return s->verts;
    case 0:
        return s->texels / 4u; // (the texture unit counts fours)
    case 3:
        return (uint32_t)(clocks * s->txstall_pm / 1000u);
    case 1:
        return (uint32_t)(clocks * s->txidle_pm / 1000u);
    case 8:
        return s->tc_miss;
    case 15:
        return (uint32_t)(clocks * s->vcstall_pm / 1000u);
    default:
        return 0;
    }
}

static void f_gp_read(void *u, uint32_t slot[4], uint32_t vc[3]) {
    Fake *f = u;
    uint64_t clocks = (f->now - f->gp_start_at) * 4u;

    memset(slot, 0, 4 * sizeof slot[0]);
    memset(vc, 0, 3 * sizeof vc[0]);
    if (!f->gp_counts || !f->gp_started) {
        return;
    }
    if (f->group.kind == WL_HWGP_XFRAS) {
        slot[0] = (uint32_t)(clocks * f->sc.ras_pm / 1000u);
        slot[1] = (uint32_t)clocks;
        slot[2] = (uint32_t)(clocks * f->sc.xf_in_pm / 1000u);
        slot[3] = (uint32_t)(clocks * f->sc.xf_out_pm / 1000u);
    } else if (strcmp(f->group.name, "selftest") == 0) {
        slot[f->vertex_slot0] = f->sc.verts;
        slot[f->vertex_slot1] = f->sc.verts;
    } else {
        slot[0] = gp_value(f, f->group.perf0, false, clocks);
        slot[3] = gp_value(f, f->group.perf1, true, clocks); // (the SDK's GXReadGPMetric reads perf1 there)
    }
    vc[0] = f->sc.vc_check;
    vc[1] = f->sc.vc_miss;
    vc[2] = (uint32_t)(clocks * f->sc.vc_stall_pm / 1000u);
}

static void f_gp_stop(void *u) {
    ((Fake *)u)->gp_started = false;
}

static uint32_t f_fifo_fill(void *u) {
    return ((Fake *)u)->sc.fifo;
}

static uint32_t f_mark_token(void *u) {
    Fake *f = u;

    f->tokens++;
    return f->tokens;
}

static void f_set_token_hook(void *u, WlHwcountTokenFn fn, void *arg) {
    Fake *f = u;

    f->hook = fn;
    f->hook_arg = arg;
}

static void f_fifo_sampler(void *u, uint32_t hz, WlHwcountTickFn fn, void *arg) {
    (void)fn;
    (void)arg;
    ((Fake *)u)->fifo_hz = hz;
}

static uint32_t f_fifo_late(void *u) {
    return ((Fake *)u)->fifo_late;
}

static void f_log(void *u, const char *line) {
    Fake *f = u;

    if (getenv("WL_HWCOUNT_TEST_LOG") != NULL) {
        printf("[hw] %s\n", line); // (to see the blocks: WL_HWCOUNT_TEST_LOG=1 test_platform_hwcount)
    }
    if (f->line_count < 64) {
        snprintf(f->lines[f->line_count], sizeof f->lines[0], "%s", line);
    }
    f->line_count++;
}

static void f_cpu_config(void *u, uint32_t regs[]) {
    memcpy(regs, ((Fake *)u)->cfg, sizeof ((Fake *)u)->cfg);
}

static bool f_l2_enhance(void *u) {
    Fake *f = u;

    f->l2_enhanced++;
    f->cfg[WL_HWCOUNT_CFG_HID4] |= 0x24200000u; // L2FM 01, BCO, L2MUM (libogc's L2Enhance)
    return true;
}

static WlHwcountHw hw_of(Fake *f) {
    WlHwcountHw hw;

    memset(&hw, 0, sizeof hw);
    hw.tb_hz = TB;
    hw.cpu_clock_per_tick = 12;
    hw.gp_clock_per_tick = 4;
    hw.ticks = f_ticks;
    if (f->have_cpu) {
        hw.cpu_start = f_cpu_start;
        hw.cpu_read = f_cpu_read;
        hw.cpu_stop = f_cpu_stop;
    }
    if (f->have_gp) {
        hw.gp_start = f_gp_start;
        hw.gp_read = f_gp_read;
        hw.gp_stop = f_gp_stop;
    }
    hw.fifo_fill = f_fifo_fill;
    hw.mark_token = f_mark_token;
    hw.set_token_hook = f_set_token_hook;
    hw.fifo_sampler = f_fifo_sampler;
    hw.fifo_late = f_fifo_late;
    hw.log = f_log;
    hw.user = f;
    return hw;
}

static Scenario cpu_bound_scenario(void) {
    Scenario s;

    memset(&s, 0, sizeof s);
    s.ipc_m = 520;
    s.l1d_miss_pki = 18;
    s.mispredict_pki = 6;
    s.l1i_miss_pki = 9;
    s.ic_stall_pm = 120;
    s.dc_load_pm = 310;
    s.br_stall_pm = 40;
    s.xf_in_pm = 720;
    s.xf_out_pm = 10;
    s.ras_pm = 150;
    s.xfrm_pm = 80;
    s.lit_pm = 20;
    s.bot_pm = 30;
    s.txstall_pm = 20;
    s.txidle_pm = 400;
    s.vcstall_pm = 10;
    s.verts = 30000;
    s.tris = 10000;
    s.quads = 50000;
    s.texels = 400000;
    s.tc_miss = 8000;
    s.vc_check = 30000;
    s.vc_miss = 3000;
    s.vc_stall_pm = 10;
    s.fifo = 4096;
    return s;
}

static void fake_init(Fake *f) {
    memset(f, 0, sizeof *f);
    f->now = 1000;
    f->cpu_counts = true;
    f->gp_counts = true;
    f->have_cpu = true;
    f->have_gp = true;
    f->vertex_slot0 = 0;
    f->vertex_slot1 = 3;
    f->sc = cpu_bound_scenario();
}

// Runs `frames` frames of `frame_ticks` each, with `gpu_wait` ticks of them spent waiting for the
// GPU and `display_wait` for the display, the GPU finishing `gpu_done` ticks in.
static void run_frames(WlHwcount *hc, Fake *f, uint32_t frames, uint64_t frame_ticks, uint64_t gpu_wait,
                       uint64_t display_wait, uint64_t gpu_done) {
    uint32_t i;

    for (i = 0; i < frames; i++) {
        uint64_t t0;

        wl_hwcount_begin_frame(hc);
        t0 = f->now;
        f->now += frame_ticks / 2u;
        wl_hwcount_wait_start(hc, WL_HWWAIT_GPU);
        f->now += gpu_wait;
        wl_hwcount_wait_stop(hc, WL_HWWAIT_GPU);
        f->now = t0 + gpu_done;
        wl_hwcount_end_frame(hc);
        f->now = t0 + frame_ticks - display_wait;
        wl_hwcount_wait_start(hc, WL_HWWAIT_DISPLAY);
        f->now = t0 + frame_ticks;
        wl_hwcount_wait_stop(hc, WL_HWWAIT_DISPLAY);
    }
}

static WlHwcountSettings quick_settings(void) {
    WlHwcountSettings s;

    wl_hwcount_settings_default(&s);
    s.first = 0;
    s.seconds = 1;
    return s;
}

static bool has_line(const Fake *f, const char *needle) {
    uint32_t i;

    for (i = 0; i < f->line_count && i < 64; i++) {
        if (strstr(f->lines[i], needle) != NULL) {
            return true;
        }
    }
    return false;
}

// --- registers and arithmetic -------------------------------------------------------------------
TEST registers_hold_the_events_at_the_manuals_bit_positions(void) {
    const uint8_t sel[4] = {1, 2, 5, 8};

    // MMCR0: PMC1SELECT bits 19-25 (value shift 6), PMC2SELECT 26-31 (shift 0), THRESHOLD 10-15 (shift 16)
    ASSERT_EQ_FMT(0x00000042u, wl_hwcount_mmcr0(sel, 0), "%08x");
    ASSERT_EQ_FMT(0x00030042u, wl_hwcount_mmcr0(sel, 3), "%08x");
    ASSERT_EQ_FMT(0x003F0042u, wl_hwcount_mmcr0(sel, 127), "%08x"); // (six bits)
    // MMCR1: PMC3SELECT bits 0-4 (shift 27), PMC4SELECT 5-9 (shift 22)
    ASSERT_EQ_FMT(0x28000000u | 0x02000000u, wl_hwcount_mmcr1(sel), "%08x");
    ASSERT_EQ_FMT(0x80000000u, WL_HWCOUNT_MMCR0_DIS, "%08x");
    PASS();
}

TEST every_group_selects_cycles_on_pmc1_and_fits_the_fields(void) {
    uint32_t i;

    for (i = 0; i < WL_HWCOUNT_CPU_GROUPS; i++) {
        const WlHwcpuGroup *g = wl_hwcount_cpu_group(i);

        ASSERT(g != NULL);
        if (i < 7) {
            ASSERT_EQ(1, g->sel[0]); // (the default rotation: cycles on PMC1)
            ASSERT_EQ(WL_HWCOUNT_THRESHOLD_SETTING, g->threshold);
        } else if (strcmp(g->name, "bpred") != 0) {
            ASSERT_EQ(1, g->sel[3]); // (the opt-in groups count cycles on PMC4, but bpred)
        }
        ASSERT(g->threshold == WL_HWCOUNT_THRESHOLD_SETTING || g->threshold <= 63);
        ASSERT(g->sel[1] < 64);
        ASSERT(g->sel[2] < 32 && g->sel[3] < 32);
        ASSERT_EQ(0u, wl_hwcount_mmcr0(g->sel, 0) & WL_HWCOUNT_MMCR0_DIS);
    }
    ASSERT(wl_hwcount_cpu_group(WL_HWCOUNT_CPU_GROUPS) == NULL);
    ASSERT(wl_hwcount_gp_group(WL_HWCOUNT_GP_GROUPS) == NULL);
    ASSERT_EQ(WL_HWGP_XFRAS, wl_hwcount_gp_group(0)->kind);
    PASS();
}

// The 750CL manual's defined encodings, counter by counter (tables 11-5 to 11-8; 0 is "hold").
static bool defined_event(uint32_t pmc, uint8_t event) {
    static const char *const lists[4] = {
        "1 2 3 4 5 6 7 8 9 10 11 12",          // PMC1
        "1 2 3 4 5 6 7 8 10 11 12 13 14 15 16", // PMC2 (9 reserved)
        "1 2 3 4 5 6 7 8 10 11 12 13 15 16 17", // PMC3 (9, 14 reserved)
        "1 2 3 4 5 6 8 10 11 12 13 14"};        // PMC4 (7, 9 reserved; 8 listed but marked reserved)
    const char *p = lists[pmc - 1u];

    while (*p != 0) {
        char *end;
        unsigned long v = strtoul(p, &end, 10);

        if (v == event) {
            return true;
        }
        p = end;
    }
    return false;
}

TEST every_cpu_event_is_one_the_manual_defines_for_its_counter(void) {
    static const struct {
        const char *name;
        uint8_t sel[4];
    } want[WL_HWCOUNT_CPU_GROUPS] = {
        {"ipc", {1, 2, 5, 8}},      // cycles; instructions completed; L1 data misses; mispredicted branches
        {"dcache", {1, 15, 15, 6}}, // instruction fetch miss cycles; L1 load miss cycles; DTLB search cycles
        {"l2", {1, 7, 7, 5}},       // L2 I-misses; L2 data misses; L2 castouts
        {"branch", {1, 2, 17, 14}}, // instructions; BPU stalls on LR/CR; BPU held by two unresolved branches
        {"mix", {1, 2, 11, 13}},    // instructions; FPU instructions; integer operations
        {"icache", {1, 5, 5, 2}},   // L1 instruction misses; L1 data misses; instructions
        {"tlb", {1, 6, 6, 12}},     // ITLB misses; DTLB misses; snoop retries
        {"lat0", {10, 2, 5, 1}},    // loads over the threshold; instructions; L1 data misses; cycles
        {"lat16", {10, 2, 5, 1}},
        {"lat63", {10, 2, 5, 1}},
        {"l2hit", {7, 13, 7, 1}},   // L2 hits; L1 castouts to the L2; L2 data misses; cycles
        {"bpred", {11, 16, 16, 8}}, // unresolved branches; right in stream 1; right in stream 2; "mispredicted"
        {"disp", {4, 8, 8, 1}},     // dispatched; predicted not taken; predicted taken; cycles
    };
    uint32_t i;
    uint32_t c;

    for (i = 0; i < WL_HWCOUNT_CPU_GROUPS; i++) {
        const WlHwcpuGroup *g = wl_hwcount_cpu_group(i);

        ASSERT_STR_EQ(want[i].name, g->name);
        ASSERT_MEM_EQ(want[i].sel, g->sel, 4);
        for (c = 0; c < 4; c++) {
            ASSERTm("an event the manual does not define on that counter", defined_event(c + 1u, g->sel[c]));
        }
    }
    ASSERT(!defined_event(4, 7) && !defined_event(4, 9));
    PASS();
}

TEST the_gp_units_get_the_sdks_selections_and_the_others_are_switched_off(void) {
    WlHwgpGroup g = {"t", WL_HWGP_PAIR, 3, 22}; // GX_PERF0_XF_WAIT_IN, GX_PERF1_NONE
    WlHwgpRegs r;
    uint32_t i;

    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x84u, r.xf, "%x"); // event 4 on counters 0 and 1 (libogc writes 0xC6: wait-out)
    ASSERT_EQ_FMT(WL_HWGP_BP_SU_OFF, r.bp_su, "%08x");
    ASSERT_EQ_FMT(WL_HWGP_BP_RAS_OFF, r.bp_ras, "%08x");
    ASSERT_EQ_FMT(WL_HWGP_BP_TX_OFF, r.bp_tx, "%08x");
    ASSERT_EQ(0u, r.cp_vc);
    ASSERT_EQ(0u, r.cp_req);
    g.perf0 = 5; // XF_XFRM_CLKS
    g.perf1 = 0; // TEXELS
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x210u, r.xf, "%x");
    ASSERT_EQ_FMT(0x67000042u, r.bp_tx, "%08x"); // (libogc: 0x84, the texture unit idle)
    g.perf0 = 6; // XF_LIT_CLKS
    g.perf1 = 3; // TX_MEMSTALL
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x252u, r.xf, "%x");
    ASSERT_EQ_FMT(0x67000129u, r.bp_tx, "%08x");
    g.perf0 = 7; // XF_BOT_CLKS
    g.perf1 = 8; // TC_MISS
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x231u, r.xf, "%x");
    ASSERT_EQ_FMT(0x67000252u, r.bp_tx, "%08x");
    g.perf0 = 10; // CLIP_RATIO: clipped vertices (10) on counter 1 over vertices (19) on counter 0
    g.perf1 = 1;  // TX_IDLE
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT((10u << 5) | 19u, r.xf, "%x");
    ASSERT_EQ_FMT(0x67000084u, r.bp_tx, "%08x");
    g.perf0 = 0;  // VERTICES: event 19
    g.perf1 = 16; // VERTICES: the vertex cache's event 8
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT((19u << 5) | 19u, r.xf, "%x");
    ASSERT_EQ(8u, r.cp_vc);
    ASSERT_EQ_FMT(WL_HWGP_BP_TX_OFF, r.bp_tx, "%08x");
    g.perf0 = 13; // TRIANGLES_PASSED
    g.perf1 = 15; // VC_ALL_STALLS
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ(0u, r.xf);
    ASSERT_EQ_FMT(0x23009E7Fu, r.bp_su, "%08x");
    ASSERT_EQ(9u, r.cp_vc);
    g.perf0 = 28; // QUAD_NON0CVG
    g.perf1 = 17; // FIFO_REQ
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x2402C16Bu, r.bp_ras, "%08x");
    ASSERT_EQ_FMT(WL_HWGP_BP_SU_OFF, r.bp_su, "%08x");
    ASSERT_EQ(2u, r.cp_req);
    // the XF/RAS set: RAS busy (2) and clocks (1) on counters 0 and 1, XF wait-in (4) and wait-out (6) on 2 and 3
    g.kind = WL_HWGP_XFRAS;
    wl_hwcount_gp_regs(&g, &r);
    ASSERT_EQ_FMT(0x2402C022u, r.bp_ras, "%08x");
    ASSERT_EQ_FMT((6u << 15) | (4u << 10), r.xf, "%x");
    ASSERT_EQ_FMT(WL_HWGP_BP_TX_OFF, r.bp_tx, "%08x");
    // where perf1 is read: counter 3, the texels in fours; the memory requests on counter 2
    ASSERT_EQ(3u, wl_hwcount_gp_perf1_slot(0));
    ASSERT_EQ(3u, wl_hwcount_gp_perf1_slot(8));
    ASSERT_EQ(3u, wl_hwcount_gp_perf1_slot(16));
    ASSERT_EQ(2u, wl_hwcount_gp_perf1_slot(17));
    ASSERT_EQ(4u, wl_hwcount_gp_perf1_scale(0));
    ASSERT_EQ(1u, wl_hwcount_gp_perf1_scale(8));
    // every group of the rotation selects something on the unit of each of its metrics
    for (i = 1; i < WL_HWCOUNT_GP_GROUPS; i++) {
        const WlHwgpGroup *gg = wl_hwcount_gp_group(i);

        wl_hwcount_gp_regs(gg, &r);
        ASSERT(r.xf != 0 || r.bp_su != WL_HWGP_BP_SU_OFF || r.bp_ras != WL_HWGP_BP_RAS_OFF);
        ASSERT(r.bp_tx != WL_HWGP_BP_TX_OFF || r.cp_vc != 0);
    }
    PASS();
}

TEST counter_differences_wrap_modulo_2_to_the_32(void) {
    ASSERT_EQ(5u, wl_hwcount_delta(10, 15));
    ASSERT_EQ(5u, wl_hwcount_delta(0xFFFFFFFEu, 3));
    ASSERT_EQ(0u, wl_hwcount_delta(7, 7));
    ASSERT_EQ(0xFFFFFFFFu, wl_hwcount_delta(1, 0));
    PASS();
}

TEST the_median_takes_the_lower_middle_and_leaves_the_input_alone(void) {
    uint32_t odd[5] = {9, 1, 5, 3, 7};
    uint32_t even[4] = {40, 10, 30, 20};

    ASSERT_EQ(5u, wl_hwcount_median(odd, 5));
    ASSERT_EQ(20u, wl_hwcount_median(even, 4));
    ASSERT_EQ(9u, odd[0]);
    ASSERT_EQ(40u, even[0]);
    ASSERT_EQ(7u, wl_hwcount_median(odd + 4, 1));
    ASSERT_EQ(0u, wl_hwcount_median(odd, 0));
    PASS();
}

// --- the control file -----------------------------------------------------------------------------
typedef struct {
    int count;
    int issue[4];
    char key[4][32];
    uint32_t line[4];
} Issues;

static void note_issue(void *user, int issue, const char *key, uint32_t line) {
    Issues *i = user;

    if (i->count < 4) {
        i->issue[i->count] = issue;
        snprintf(i->key[i->count], sizeof i->key[0], "%s", key);
        i->line[i->count] = line;
    }
    i->count++;
}

TEST the_control_file_overrides_the_defaults_and_reports_what_it_cannot_use(void) {
    WlHwcountSettings s;
    Issues issues;
    const char *text = "# a comment\n  seconds 5\ngp=0\nfifo_hz 99999 # too fast\nbogus 3\nraw x\nthreshold\r\nfirst 10\n";

    memset(&issues, 0, sizeof issues);
    wl_hwcount_settings_default(&s);
    ASSERT_EQ(1u, s.seconds);
    ASSERT_EQ(480u, s.fifo_hz);
    ASSERT_EQ(2u, wl_hwcount_settings_parse(&s, text, strlen(text), note_issue, &issues));
    ASSERT_EQ(5u, s.seconds);
    ASSERT_EQ(0u, s.gp);
    ASSERT_EQ(1u, s.cpu);
    ASSERT_EQ(10000u, s.fifo_hz); // (clamped)
    ASSERT_EQ(10u, s.first);
    ASSERT_EQ(0u, s.raw);
    ASSERT_EQ(2, issues.count);
    ASSERT_EQ(1, issues.issue[0]);
    ASSERT_STR_EQ("bogus", issues.key[0]);
    ASSERT_EQ(5u, issues.line[0]);
    ASSERT_EQ(2, issues.issue[1]);
    ASSERT_STR_EQ("raw", issues.key[1]);
    PASS();
}

TEST a_missing_control_file_is_not_found_and_a_present_one_loads(void) {
    WlHwcountSettings s;
    FILE *f;

    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_hwcount_settings_load(&s, "wl_hwcount_no_such_file.txt", NULL, NULL));
    ASSERT_EQ(1u, s.cpu); // (the defaults are there anyway)
    f = fopen("wl_hwcount_test.txt", "wb");
    ASSERT(f != NULL);
    fputs("seconds 3\ntimeline 0\n", f);
    fclose(f);
    ASSERT_EQ(WL_OK, wl_hwcount_settings_load(&s, "wl_hwcount_test.txt", NULL, NULL));
    ASSERT_EQ(3u, s.seconds);
    ASSERT_EQ(0u, s.timeline);
    remove("wl_hwcount_test.txt");
    PASS();
}

// --- the verdict ----------------------------------------------------------------------------------
static WlHwcountView view_of_cpu_bound(void) {
    WlHwcountView v;
    const Scenario s = cpu_bound_scenario();

    memset(&v, 0, sizeof v);
    v.frame_us = 36000;
    v.gpu_wait_us = 500;
    v.display_wait_us = 0;
    v.fifo_mean_pm = 30;
    v.fifo_max_pm = 200;
#define SET(metric, value) (v.have[metric] = true, v.m[metric] = (value))
    SET(WL_HWM_XF_WAIT_IN_PM, s.xf_in_pm);
    SET(WL_HWM_RAS_BUSY_PM, s.ras_pm);
    SET(WL_HWM_XF_WAIT_OUT_PM, 10);
    SET(WL_HWM_IPC_M, s.ipc_m);
    SET(WL_HWM_IC_STALL_PM, s.ic_stall_pm);
    SET(WL_HWM_L1I_MISS_PKI, s.l1i_miss_pki);
    SET(WL_HWM_DC_LOAD_PM, s.dc_load_pm);
    SET(WL_HWM_BR_STALL_PM, 40);
    SET(WL_HWM_BR_MISP_PKI, 6);
    SET(WL_HWM_L1D_MISS_PKI, 18);
    return v;
}

TEST a_starved_gp_is_cpu_bound_and_the_memory_stalls_name_why(void) {
    WlHwcountView v = view_of_cpu_bound();
    WlHwcountVerdict r;

    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_CPU, r.kind);
    ASSERT_EQ(WL_HWC_MEMORY, r.cpu);
    ASSERT(strstr(r.text, "CPU-bound") != NULL);
    ASSERT(strstr(r.text, "xf wait-in 72.0%") != NULL);
    ASSERT(strstr(r.text, "memory stalls") != NULL);
    ASSERT(strstr(r.text, "dcache stall 31.0%") != NULL);
    PASS();
}

TEST the_processors_cause_is_branches_then_pipeline_stalls_then_compute(void) {
    WlHwcountView v = view_of_cpu_bound();
    WlHwcountVerdict r;

    v.m[WL_HWM_DC_LOAD_PM] = 40;
    v.m[WL_HWM_BR_MISP_PKI] = 25;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_BRANCH, r.cpu);
    v.m[WL_HWM_BR_MISP_PKI] = 4;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_STALLED, r.cpu); // ipc 0.52
    v.m[WL_HWM_IPC_M] = 900;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_COMPUTE, r.cpu);
    ASSERT_EQ(WL_HWV_CPU, r.kind);
    PASS();
}

TEST the_largest_stall_share_over_its_threshold_names_the_processors_cause(void) {
    WlHwcountView v = view_of_cpu_bound();
    WlHwcountVerdict r;

    // data load misses 31% (score 103) against instruction fetch misses 45% (score 225): fetch
    v.m[WL_HWM_IC_STALL_PM] = 450;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_IFETCH, r.cpu);
    ASSERT(strstr(r.text, "fetch miss 45.0%") != NULL);
    // many mispredicts do not outrank a fetch share over its threshold (a 750 mispredict costs a few cycles)
    v.m[WL_HWM_BR_MISP_PKI] = 40;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_IFETCH, r.cpu);
    // the branch unit's two stall counts add up: 10% + 8% over 15%
    v.m[WL_HWM_IC_STALL_PM] = 100;
    v.m[WL_HWM_DC_LOAD_PM] = 100;
    v.m[WL_HWM_BR_STALL_PM] = 100;
    v.have[WL_HWM_BR_LRCTR_PM] = true;
    v.m[WL_HWM_BR_LRCTR_PM] = 80;
    v.m[WL_HWM_BR_MISP_PKI] = 4;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_BRANCH, r.cpu);
    ASSERT(strstr(r.text, "branch stall 18.0%, 4 mispredicted/ki") != NULL);
    // memory, when its share is the largest over its threshold
    v.m[WL_HWM_DC_LOAD_PM] = 600;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_MEMORY, r.cpu);
    PASS();
}

TEST a_low_ipc_with_l1_instruction_misses_is_instruction_fetch(void) {
    WlHwcountView v = view_of_cpu_bound();
    WlHwcountVerdict r;

    v.m[WL_HWM_DC_LOAD_PM] = 40; // no data cause, no branch cause, ipc 0.52
    v.m[WL_HWM_L1I_MISS_PKI] = 9;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_STALLED, r.cpu);
    ASSERT(strstr(r.text, "pipeline stalls (ipc 0.52 with no memory, fetch or branch cause)") != NULL);
    v.m[WL_HWM_L1I_MISS_PKI] = 35;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_IFETCH, r.cpu);
    ASSERT(strstr(r.text, "cpu: instruction fetch (ipc 0.52, 35 L1I miss/ki, fetch miss 12.0%)") != NULL);
    v.m[WL_HWM_IPC_M] = 900; // the IPC is fine: many misses alone are not the cause
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_COMPUTE, r.cpu);
    v.m[WL_HWM_IC_STALL_PM] = 250; // but a quarter of the cycles fetching is
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_IFETCH, r.cpu);
    // only the icache group measured (no fetch cycles yet): the misses and the IPC decide
    memset(v.have, 0, sizeof v.have);
    v.have[WL_HWM_IPC_M] = v.have[WL_HWM_L1I_MISS_PKI] = v.have[WL_HWM_L1D_MISS_PKI] = true;
    v.have[WL_HWM_XF_WAIT_IN_PM] = true;
    v.m[WL_HWM_IPC_M] = 450;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWC_IFETCH, r.cpu);
    ASSERT(strstr(r.text, "(ipc 0.45, 35 L1I miss/ki)") != NULL);
    PASS();
}

static WlHwcountView view_of_busy_gpu(void) {
    WlHwcountView v;

    memset(&v, 0, sizeof v);
    v.frame_us = 41000;
    v.gpu_wait_us = 12000; // the processor waits for the GPU a third of the frame
    v.fifo_mean_pm = 600;
    v.fifo_max_pm = 950;
    SET(WL_HWM_XF_WAIT_IN_PM, 80);
    SET(WL_HWM_XF_WAIT_OUT_PM, 40);
    SET(WL_HWM_RAS_BUSY_PM, 200);
    SET(WL_HWM_XF_XFRM_PM, 100);
    SET(WL_HWM_XF_LIT_PM, 50);
    SET(WL_HWM_TX_MEMSTALL_PM, 30);
    SET(WL_HWM_VC_STALL_PM, 20);
    SET(WL_HWM_IPC_M, 800);
    return v;
}

TEST a_busy_gpu_is_told_apart_by_the_part_that_stands_out(void) {
    WlHwcountView v = view_of_busy_gpu();
    WlHwcountVerdict r;

    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_MIXED, r.kind); // nothing over its threshold
    ASSERT(strstr(r.text, "mixed") != NULL);

    v = view_of_busy_gpu();
    v.m[WL_HWM_XF_XFRM_PM] = 380;
    v.m[WL_HWM_XF_LIT_PM] = 150;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_XFORM, r.kind);

    v = view_of_busy_gpu();
    v.m[WL_HWM_RAS_BUSY_PM] = 780;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_FILL, r.kind);
    ASSERT(strstr(r.text, "ras busy 78.0%") != NULL);

    v = view_of_busy_gpu();
    v.m[WL_HWM_XF_WAIT_OUT_PM] = 520; // the XF backed up behind the pixel side
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_FILL, r.kind);

    v = view_of_busy_gpu();
    v.m[WL_HWM_TX_MEMSTALL_PM] = 420;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_TEXTURE, r.kind);

    v = view_of_busy_gpu();
    v.m[WL_HWM_VC_STALL_PM] = 360;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_VERTEX, r.kind);

    // the largest score wins when two are over
    v = view_of_busy_gpu();
    v.m[WL_HWM_TX_MEMSTALL_PM] = 300; // 2.0 times its threshold
    v.m[WL_HWM_VC_STALL_PM] = 600;    // 4.0 times
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_VERTEX, r.kind);
    PASS();
}

TEST a_texture_cache_that_misses_under_a_busy_rasterizer_is_texture_bound(void) {
    WlHwcountView v = view_of_busy_gpu();
    WlHwcountVerdict r;

    v.m[WL_HWM_RAS_BUSY_PM] = 400; // below the fill threshold, over the texture rule's 300
    SET(WL_HWM_TC_MISS_PKT, 180);
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_TEXTURE, r.kind);
    v.m[WL_HWM_RAS_BUSY_PM] = 200; // (an idle rasterizer: the misses do not matter)
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_MIXED, r.kind);
    PASS();
}

TEST a_frame_that_waits_for_the_display_fits_and_none_measured_is_unknown(void) {
    WlHwcountView v = view_of_cpu_bound();
    WlHwcountVerdict r;

    v.frame_us = 33300;
    v.display_wait_us = 9000;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_FITS, r.kind);
    ASSERT(strstr(r.text, "waits 27.0% for the display") != NULL);
    v.frame_us = 45000; // (too long to fit, whatever it waits for)
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_CPU, r.kind);
    memset(&v, 0, sizeof v);
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_UNKNOWN, r.kind);
    PASS();
}

TEST without_gpu_counters_the_fifo_and_the_waits_still_decide(void) {
    WlHwcountView v;
    WlHwcountVerdict r;

    memset(&v, 0, sizeof v);
    v.frame_us = 40000;
    v.gpu_wait_us = 200;
    v.fifo_mean_pm = 20;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_CPU, r.kind);
    v.gpu_wait_us = 15000;
    v.fifo_mean_pm = 700;
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_MIXED, r.kind);
    v.fifo_mean_pm = UINT32_MAX; // not measured
    wl_hwcount_verdict(&v, NULL, &r);
    ASSERT_EQ(WL_HWV_GPU_MIXED, r.kind);
    PASS();
}

TEST thresholds_can_be_replaced(void) {
    WlHwcountView v = view_of_busy_gpu();
    WlHwcountThresholds t;
    WlHwcountVerdict r;

    wl_hwcount_thresholds_default(&t);
    v.m[WL_HWM_RAS_BUSY_PM] = 400;
    wl_hwcount_verdict(&v, &t, &r);
    ASSERT_EQ(WL_HWV_GPU_MIXED, r.kind);
    t.fill_ras_pm = 350;
    wl_hwcount_verdict(&v, &t, &r);
    ASSERT_EQ(WL_HWV_GPU_FILL, r.kind);
    PASS();
}

// --- the engine on the fake machine ------------------------------------------------------------------
TEST a_cpu_bound_run_logs_its_blocks_and_says_cpu_bound(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    hc.fifo_cap = 65536;
    ASSERT_EQ(480u, f.fifo_hz);
    // 4 seconds at 30 fps, the processor waiting 1 ms a frame for the GPU, the GPU done 8 ms in
    run_frames(&hc, &f, 126, FRAME_TICKS, TB / 1000u, 0, TB * 8u / 1000u);
    ASSERT(f.line_count > 0);
    ASSERT(has_line(&f, "block 1:"));
    ASSERT(has_line(&f, "ipc 0.52"));
    ASSERT(has_line(&f, "| L1I miss/ki 9 fetch 12.0%"));
    ASSERT(has_line(&f, "xf wait-in 72.0%"));
    ASSERT(has_line(&f, "clk 243.0 MHz"));
    ASSERT(has_line(&f, "verdict: CPU-bound"));
    ASSERT(has_line(&f, "memory stalls"));
    ASSERT(has_line(&f, "frame 33.33 ms"));
    ASSERT(has_line(&f, "gpu done at 8.00 ms"));
    ASSERT(hc.cpu_ok && hc.gp_ok);
    ASSERT(hc.log_blocks >= 3);
    PASS();
}

TEST the_groups_rotate_one_a_frame_so_all_are_seen_within_a_rotation(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;
    uint32_t i;

    s.seconds = 3600; // (no block: the samples stay for the view)
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    run_frames(&hc, &f, 43, FRAME_TICKS, 0, 0, TB / 100u); // 42 windows closed: six rotations of 7
    wl_hwcount_view(&hc, &v);
    for (i = 0; i < WL_HWM_COUNT; i++) {
        WlHwMetric m = (WlHwMetric)i;

        // everything but the derived and the vertex-cache-only ones came from some group
        if (m == WL_HWM_TC_MISS_PKT || m == WL_HWM_VCM_MISS_PM || m == WL_HWM_VCM_STALL_PM) {
            continue;
        }
        if (m >= WL_HWM_LAT0_PM && m <= WL_HWM_BR_PKC) {
            ASSERTm("an opt-in group's metric in the default rotation", !v.have[i]);
            continue;
        }
        if (!v.have[i]) { printf("never measured: %s\n", wl_hwcount_metric_name(m)); }
        ASSERTm("a metric was never measured", v.have[i]);
    }
    ASSERT(v.have[WL_HWM_TC_MISS_PKT]);
    ASSERT(v.have[WL_HWM_VCM_MISS_PM]);
    ASSERT_EQ(520u, v.m[WL_HWM_IPC_M]);
    ASSERT_EQ(18u, v.m[WL_HWM_L1D_MISS_PKI]);
    ASSERT_EQ(310u, v.m[WL_HWM_DC_LOAD_PM]);
    ASSERT_EQ(120u, v.m[WL_HWM_IC_STALL_PM]);
    ASSERT_EQ(9u, v.m[WL_HWM_L1I_MISS_PKI]);
    ASSERT_EQ(40u, v.m[WL_HWM_BR_STALL_PM]);
    ASSERT_EQ(720u, v.m[WL_HWM_XF_WAIT_IN_PM]);
    ASSERT_EQ(150u, v.m[WL_HWM_RAS_BUSY_PM]);
    ASSERT_EQ(80u, v.m[WL_HWM_XF_XFRM_PM]);
    ASSERT_EQ(400u, v.m[WL_HWM_TX_IDLE_PM]);
    ASSERT_EQ(30000u, v.m[WL_HWM_VERTS]);
    ASSERT_EQ(400000u, v.m[WL_HWM_TEXELS]);  // (read as 100000 and multiplied by 4)
    ASSERT_EQ(20u, v.m[WL_HWM_TC_MISS_PKT]); // 8000 misses over 400000 texels
    ASSERT_EQ(20u, v.m[WL_HWM_TX_MEMSTALL_PM]);
    ASSERT_EQ(100u, v.m[WL_HWM_FP_PM]);      // per 1000 completed instructions
    ASSERT_EQ(500u, v.m[WL_HWM_INT_PM]);
    ASSERT_EQ(100u, v.m[WL_HWM_VCM_MISS_PM]);
    ASSERT_EQ(2430u, v.m[WL_HWM_GP_MHZ_X10]);
    PASS();
}

TEST waits_are_left_out_of_the_processors_cycles(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;

    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    // half of every frame spent in waits: the cycles counted are those of the other half, so the
    // sanity check (cycles near 12 a tick of the time not waited) still passes
    run_frames(&hc, &f, 20, FRAME_TICKS, FRAME_TICKS / 4u, FRAME_TICKS / 4u, FRAME_TICKS / 2u);
    wl_hwcount_view(&hc, &v);
    ASSERT(hc.cpu_ok);
    ASSERT_EQ(0u, hc.cpu_insane_n);
    ASSERT(v.have[WL_HWM_CPU_KCYC]);
    // 16.67 ms of 729 MHz is 12.15 million cycles
    ASSERT(v.m[WL_HWM_CPU_KCYC] > 12000 && v.m[WL_HWM_CPU_KCYC] < 12300);
    ASSERT_EQ(33333u, v.frame_us / 10u * 10u + 3u); // (rounded to the tick)
    ASSERT(v.gpu_wait_us > 8300 && v.gpu_wait_us < 8400);
    ASSERT(v.display_wait_us > 8300 && v.display_wait_us < 8400);
    PASS();
}

TEST a_machine_whose_counters_read_zero_is_marked_invalid_and_logged_once(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;

    fake_init(&f);
    f.cpu_counts = false;
    f.gp_counts = false;
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    run_frames(&hc, &f, 60, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT(!hc.cpu_ok);
    ASSERT(!hc.gp_ok);
    ASSERT(has_line(&f, "cpu: no counters (cycles read 0"));
    ASSERT(has_line(&f, "gp: no counters (every group read zero"));
    wl_hwcount_view(&hc, &v);
    ASSERT(!v.have[WL_HWM_IPC_M]);
    ASSERT(!v.have[WL_HWM_XF_WAIT_IN_PM]);
    ASSERT(has_line(&f, "verdict:"));
    PASS();
}

TEST an_emulator_that_counts_only_cycles_has_no_counters(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;

    s.seconds = 3600;
    fake_init(&f);
    f.cycles_only = true; // the cycles follow the time base; instructions, misses and stalls read 0
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    run_frames(&hc, &f, 15, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT(!hc.cpu_ok);
    ASSERT(has_line(&f, "cpu: no counters (cycles count, but instructions read 0 in 2 windows)"));
    wl_hwcount_view(&hc, &v);
    ASSERT(!v.have[WL_HWM_IPC_M]);
    ASSERT(!v.have[WL_HWM_DC_LOAD_PM]); // (the dcache window before the decision was not kept either)
    ASSERT(!v.have[WL_HWM_L2_MISS_PKC]);
    ASSERT(hc.gp_ok); // the GPU's counters are judged on their own
    PASS();
}

TEST a_counter_far_off_the_time_base_is_not_believed(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    // the clock that the monitor counts at is nothing like 12 cycles a tick: wait time claimed that
    // the engine did not see (a wait the application forgot to bracket would look the same)
    hw.cpu_clock_per_tick = 40;
    hc.hw.cpu_clock_per_tick = 40;
    run_frames(&hc, &f, 10, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT(!hc.cpu_ok);
    ASSERT_EQ(0u, hc.cpu_sane_n);
    PASS();
}

TEST the_gpu_selftest_finds_the_slots_a_vertex_count_lands_in(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    f.sc.verts = 6;
    f.vertex_slot0 = 0;
    f.vertex_slot1 = 2;
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    wl_hwcount_selftest_start(&hc);
    wl_hwcount_selftest_stop(&hc, 6);
    ASSERT(hc.gp_ok && hc.gp_checked);
    ASSERT_EQ(0u, hc.gp_slot0);
    ASSERT_EQ(2u, hc.gp_slot1);
    ASSERT(has_line(&f, "gp: counters count (drew 6 vertices"));

    // a console that puts counter 1 somewhere else is followed, and one with a single slot loses perf1
    fake_init(&f);
    f.sc.verts = 6;
    f.vertex_slot0 = 1;
    f.vertex_slot1 = 3;
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    wl_hwcount_selftest_start(&hc);
    wl_hwcount_selftest_stop(&hc, 6);
    ASSERT_EQ(1u, hc.gp_slot0);
    ASSERT_EQ(3u, hc.gp_slot1);
    PASS();
}

TEST the_gpu_selftest_on_counters_that_stay_zero_says_no_counters(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    f.gp_counts = false;
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    wl_hwcount_selftest_start(&hc);
    wl_hwcount_selftest_stop(&hc, 6);
    ASSERT(!hc.gp_ok);
    ASSERT(has_line(&f, "gp: no counters (drew 6 vertices; slots read 0 0 0 0)"));
    // and the windows that follow measure the processor only
    run_frames(&hc, &f, 10, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT(hc.cpu_ok);
    ASSERT_EQ(0u, hc.samples[WL_HWM_XF_WAIT_IN_PM].n);
    PASS();
}

TEST the_first_frames_are_let_go_by(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    s.first = 30;
    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    run_frames(&hc, &f, 30, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT_EQ(0u, hc.samples[WL_HWM_CPU_KCYC].n);
    ASSERT(!hc.open);
    run_frames(&hc, &f, 4, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT_EQ(3u, hc.samples[WL_HWM_CPU_KCYC].n); // (the first window opened at frame 31 closes at 32, ...)
    PASS();
}

TEST marks_record_when_the_processor_gave_a_token_and_when_the_gpu_passed_it(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    uint32_t i;

    s.seconds = 1;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT(f.hook != NULL);
    hc.mark_names[2] = "world";
    for (i = 0; i < 40; i++) {
        uint64_t t0;

        wl_hwcount_begin_frame(&hc);
        t0 = f.now;
        f.now = t0 + TB / 1000u * 5u; // 5 ms in: the processor marks 2
        wl_hwcount_mark_at(&hc, 2);
        f.now = t0 + TB / 1000u * 9u; // the GPU passes it at 9 ms
        f.hook(f.hook_arg, f.tokens);
        f.now = t0 + FRAME_TICKS;
    }
    ASSERT(has_line(&f, "marks (ms into the frame, cpu/gpu): world 5.0/9.0"));
    PASS();
}

TEST a_token_is_stamped_once_and_older_ones_with_it(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    wl_hwcount_begin_frame(&hc);
    wl_hwcount_mark_at(&hc, 0);
    f.now += 100;
    wl_hwcount_mark_at(&hc, 1);
    f.now += 100;
    wl_hwcount_mark_at(&hc, 2);
    ASSERT_EQ(3u, hc.mark_count);
    f.now += 100;
    wl_hwcount_token_passed(&hc, 2); // the second token passed: the first two are stamped
    ASSERT(!hc.marks[0].pending && !hc.marks[1].pending && hc.marks[2].pending);
    ASSERT_EQ(hc.marks[0].gpu_tick, hc.marks[1].gpu_tick);
    f.now += 100;
    wl_hwcount_token_passed(&hc, 3);
    ASSERT(!hc.marks[2].pending);
    ASSERT(hc.marks[2].gpu_tick > hc.marks[1].gpu_tick);
    // a token number that wrapped past 16 bits still compares as later
    f.tokens = 0xFFFF;
    wl_hwcount_mark_at(&hc, 3);
    f.tokens = 0; // (the next token is 1 in the wrap)
    wl_hwcount_token_passed(&hc, 1);
    ASSERT(!hc.marks[3].pending);
    PASS();
}

TEST marks_past_the_table_and_outside_a_window_are_ignored(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    uint32_t i;

    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    wl_hwcount_mark_at(&hc, 1); // (no window open yet)
    ASSERT_EQ(0u, hc.mark_count);
    wl_hwcount_begin_frame(&hc);
    for (i = 0; i < WL_HWCOUNT_MARKS + 8u; i++) {
        wl_hwcount_mark_at(&hc, i);
    }
    ASSERT_EQ(WL_HWCOUNT_MARKS, hc.mark_count);
    PASS();
}

TEST the_fifo_samples_become_a_share_of_its_size(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;

    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    hc.fifo_cap = 100000;
    f.sc.fifo = 25000;
    wl_hwcount_begin_frame(&hc);
    wl_hwcount_fifo_sample(&hc);
    f.sc.fifo = 75000;
    wl_hwcount_fifo_sample(&hc);
    f.now += FRAME_TICKS;
    wl_hwcount_begin_frame(&hc);
    wl_hwcount_view(&hc, &v);
    ASSERT_EQ(500u, v.fifo_mean_pm);
    ASSERT_EQ(750u, v.fifo_max_pm);
    hc.fifo_cap = 0;
    wl_hwcount_view(&hc, &v);
    ASSERT_EQ(UINT32_MAX, v.fifo_mean_pm);
    PASS();
}

TEST a_machine_with_nothing_but_a_clock_still_logs_frame_times(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    f.have_cpu = false;
    f.have_gp = false;
    hw = hw_of(&f);
    hw.fifo_fill = NULL;
    hw.mark_token = NULL;
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT(!hc.cpu_ok && !hc.gp_ok);
    run_frames(&hc, &f, 40, FRAME_TICKS, 0, 0, FRAME_TICKS / 2u);
    ASSERT(has_line(&f, "frame 33.33 ms"));
    ASSERT(has_line(&f, "cpu: no counters"));
    ASSERT(has_line(&f, "gp: no counters"));
    PASS();
}

TEST the_engine_refuses_a_machine_without_a_clock(void) {
    static WlHwcount hc;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    memset(&hw, 0, sizeof hw);
    ASSERT_EQ(WL_ERR_ARG, wl_hwcount_start(&hc, &s, &hw));
    hw.tb_hz = TB;
    ASSERT_EQ(WL_ERR_ARG, wl_hwcount_start(&hc, &s, &hw));
    PASS();
}

TEST the_application_face_is_inert_until_armed_and_not_found_without_a_file(void) {
    ASSERT(!wl_hwcount_armed());
    wl_hwcount_frame_begin(); // (all of these are tests of one flag)
    wl_hwcount_mark(1);
    wl_hwcount_wait_begin(WL_HWWAIT_GPU);
    wl_hwcount_wait_end(WL_HWWAIT_GPU);
    wl_hwcount_frame_end();
    wl_hwcount_selftest_begin();
    wl_hwcount_selftest_end(6);
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_hwcount_arm("wl_hwcount_no_such_folder"));
    ASSERT(!wl_hwcount_armed());
    PASS();
}

TEST the_platform_machine_has_a_clock(void) {
    const WlHwcountHw *hw = wl_hwcount_platform_hw();

    ASSERT(hw != NULL && hw->ticks != NULL && hw->tb_hz != 0);
    PASS();
}

TEST the_opt_in_groups_rotate_with_their_thresholds_and_sum_their_blocks(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    WlHwcountView v;

    s.seconds = 3600;
    s.cpu_groups = 0x1F80u; // the six opt-in groups alone
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT_EQ(6u, hc.cpu_n);
    run_frames(&hc, &f, 2, FRAME_TICKS, 0, 0, TB / 100u); // lat0 then lat16 open
    ASSERT_EQ(16u, f.threshold);
    run_frames(&hc, &f, 1, FRAME_TICKS, 0, 0, TB / 100u);
    ASSERT_EQ(63u, f.threshold);
    // (bpred has no cycles: it waits for a group that showed the counters count, then keeps its windows)
    run_frames(&hc, &f, 34, FRAME_TICKS, 0, 0, TB / 100u);
    wl_hwcount_view(&hc, &v);
    ASSERT(v.m[WL_HWM_LAT0_PM] >= 598u && v.m[WL_HWM_LAT0_PM] <= 600u); // (the fake's integer steps)
    ASSERT(v.m[WL_HWM_LAT16_PM] >= 298u && v.m[WL_HWM_LAT16_PM] <= 300u);
    ASSERT(v.m[WL_HWM_LAT63_PM] >= 98u && v.m[WL_HWM_LAT63_PM] <= 100u);
    ASSERT_EQ(25u, v.m[WL_HWM_L2_HIT_PKC]);
    ASSERT_EQ(3u, v.m[WL_HWM_L1_CASTOUT_PKC]);
    ASSERT_EQ(900u, v.m[WL_HWM_BR_OK1_PM]);
    ASSERT_EQ(40u, v.m[WL_HWM_BR_OK2_PM]);
    ASSERT(v.have[WL_HWM_BR_MISP4_PM]);
    ASSERT_EQ(572u, v.m[WL_HWM_DISPATCH_M]); // 1.1 x ipc 0.52
    ASSERT_EQ(52u, v.m[WL_HWM_BR_PKC]);
    ASSERT_EQ(520u, v.m[WL_HWM_IPC_M]);      // (the lat groups count instructions too)
    ASSERT(hc.cpu_ok);
    ASSERT(hc.sum_n[7] >= 5u && hc.sum_n[11] >= 5u && hc.sum_n[0] == 0u);
    ASSERT(hc.sum_pmc[7][2] > hc.sum_pmc[7][0]); // (summed: misses over the watched ones)
    PASS();
}

TEST the_raw_log_carries_the_blocks_sums_and_a_group_mask_of_zero_is_the_default(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;
    Issues issues;
    const char *text = "cpu_groups 8191\nl2enhance 1\n";

    memset(&issues, 0, sizeof issues);
    wl_hwcount_settings_default(&s);
    ASSERT_EQ(WL_HWCOUNT_CPU_GROUPS_DEFAULT, s.cpu_groups);
    ASSERT_EQ(0u, wl_hwcount_settings_parse(&s, text, strlen(text), note_issue, &issues));
    ASSERT_EQ(8191u, s.cpu_groups);
    ASSERT_EQ(1u, s.l2enhance);
    s.cpu_groups = 0;
    wl_hwcount_settings_clamp(&s);
    ASSERT_EQ(WL_HWCOUNT_CPU_GROUPS_DEFAULT, s.cpu_groups);
    s = quick_settings();
    s.raw = 1;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    run_frames(&hc, &f, 40, FRAME_TICKS, 0, 0, TB / 100u);
    ASSERT(has_line(&f, "raw cpu ipc:"));
    ASSERT(has_line(&f, "sum cpu ipc "));
    ASSERT(!has_line(&f, "sum cpu lat0"));
    ASSERT(!has_line(&f, "L1D misses over"));
    PASS();
}

TEST the_processors_configuration_is_read_and_logged_once_and_l2enhance_runs_on_request(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    fake_init(&f);
    // libogc's PPCEarlyInit values (HID0 0x00110E64 with the caches then on, HID2 0xA0000000, HID4
    // 0x83900000, the L2 on), FPSCR NI set, GQR6 u8 and GQR7 s16 left behind
    f.cfg[WL_HWCOUNT_CFG_HID0] = 0x0011C664u;
    f.cfg[WL_HWCOUNT_CFG_HID2] = 0xE0000000u;
    f.cfg[WL_HWCOUNT_CFG_HID4] = 0x83900000u;
    f.cfg[WL_HWCOUNT_CFG_L2CR] = 0x80000000u;
    f.cfg[WL_HWCOUNT_CFG_FPSCR] = 0x00000004u;
    f.cfg[WL_HWCOUNT_CFG_GQR0 + 6] = 0x00040004u;
    f.cfg[WL_HWCOUNT_CFG_GQR0 + 7] = 0x00070007u;
    // the FP self-test as the console might answer it: NI 1 flushed to 0 with UX and XX set, NI 0 the
    // single denormal 2^-130 (0x00200000) with the same
    f.cfg[WL_HWCOUNT_CFG_FP_TEST] = 0x80000000u | 0x8u | (0x8u << 4);
    f.cfg[WL_HWCOUNT_CFG_FP_NI1] = 0u;
    f.cfg[WL_HWCOUNT_CFG_FP_NI1_FPSCR] = 0x8A000004u;
    f.cfg[WL_HWCOUNT_CFG_FP_NI0] = 0x00200000u;
    f.cfg[WL_HWCOUNT_CFG_FP_NI0_FPSCR] = 0x8A000000u;
    hw = hw_of(&f);
    hw.cpu_config = f_cpu_config;
    hw.l2_enhance = f_l2_enhance;
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT_EQ(0u, f.l2_enhanced);
    ASSERT(has_line(&f, "cpu config: ictc 00000000, fetch throttle off | fpscr policy ieee (00000000 at each thread's start)"));
    ASSERT(has_line(&f, "cpu config: frsp. of 2^-130: NI 1 00000000 cr1 8 fpscr 8a000004, NI 0 00200000 cr1 8 fpscr 8a000000"));
    ASSERT(has_line(&f, "cpu config: hid0 0011c664 hid2 e0000000 hid4 83900000 l2cr 80000000"));
    ASSERT(has_line(&f, "cpu config: L2 on, fetch 32 B, bus depth 2, miss-under-miss off, 8 BATs on"));
    ASSERT(has_line(&f, "I$ on D$ on, speculation off, BHT on, BTIC on, store gathering off, dcbt on"));
    ASSERT(has_line(&f, "quantized ld/st on, PS on, WG pipe on, locked cache off, DMA queue 0 | FP NI 1 RN 0 | gqr6 00040004 gqr7 00070007"));
    wl_hwcount_end(&hc);

    fake_init(&f);
    f.cfg[WL_HWCOUNT_CFG_HID4] = 0x83900000u;
    f.cfg[WL_HWCOUNT_CFG_L2CR] = 0x80000000u;
    s.l2enhance = 1;
    hw = hw_of(&f);
    hw.cpu_config = f_cpu_config;
    hw.l2_enhance = f_l2_enhance;
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT_EQ(1u, f.l2_enhanced);
    ASSERT(has_line(&f, "l2enhance: 64-byte fetch"));
    ASSERT(has_line(&f, "fetch 64 B, bus depth 2, miss-under-miss on"));
    ASSERT(has_line(&f, "GQRs 0"));
    ASSERT_FALSE(has_line(&f, "frsp.")); // (no self-test: not logged)
    wl_hwcount_end(&hc);

    // ICTC's throttle on, interval 5 (FI bits 23-30, E bit 31), and the policy "fpni"
    fake_init(&f);
    f.cfg[WL_HWCOUNT_CFG_ICTC] = (5u << 1) | 1u;
    wl_fpscr_set_policy(WL_FPSCR_NI);
    hw = hw_of(&f);
    hw.cpu_config = f_cpu_config;
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    ASSERT(has_line(&f, "cpu config: ictc 0000000b, fetch throttle on (interval 5) | fpscr policy ni (fpni) (00000004 at"));
    wl_fpscr_set_policy(WL_FPSCR_IEEE);
    wl_hwcount_end(&hc);
    PASS();
}

// One FPSCR for every thread: the value each policy writes, and (where the processor has one: ppc-be)
// the caller's FPSCR and a thread start's by it.
TEST each_fpscr_policy_writes_one_value_on_every_thread(void) {
    uint32_t v = 0xFFu;
    ASSERT(wl_fpscr_policy_value(WL_FPSCR_IEEE, &v));
    ASSERT_EQ_FMT(0u, v, "%08x");
    ASSERT(wl_fpscr_policy_value(WL_FPSCR_NI, &v));
    ASSERT_EQ_FMT(WL_FPSCR_NI_BIT, v, "%08x");
    ASSERT_FALSE(wl_fpscr_policy_value(WL_FPSCR_OLD, &v)); // (nothing written)
    ASSERT_EQ(WL_FPSCR_IEEE, wl_fpscr_policy());

    uint32_t starts0 = wl_fpscr_thread_starts(NULL, NULL);
    wl_fpscr_set_policy(WL_FPSCR_NI);
    ASSERT_EQ(WL_FPSCR_NI, wl_fpscr_policy());
    ASSERT(wl_fpscr_thread_start_needed()); // (NI 1 is not a new thread's 0)
    uint32_t now = 0;
    bool has = wl_fpscr_read(&now);
    uint32_t started = wl_fpscr_thread_start();
    if (has) {
        ASSERT_EQ_FMT(WL_FPSCR_NI_BIT, now & 0xFFu, "%08x"); // (set_policy wrote the caller's)
        ASSERT_EQ_FMT(WL_FPSCR_NI_BIT, started & 0xFFu, "%08x");
    } else {
        ASSERT_EQ_FMT(0u, started, "%08x");
    }
    wl_fpscr_set_policy(WL_FPSCR_IEEE);
    ASSERT_FALSE(wl_fpscr_thread_start_needed()); // (a new thread's 0 is the policy's: no start needed)
    started = wl_fpscr_thread_start();
    ASSERT_EQ_FMT(0u, started & 0xFFu, "%08x");
    uint32_t differ = 0, first = 0;
    ASSERT_EQ_FMT(starts0 + 2u, wl_fpscr_thread_starts(&differ, &first), "%u");
    if (has && starts0 == 0u) {
        ASSERT_EQ_FMT(WL_FPSCR_NI_BIT, first & 0xFFu, "%08x");
        ASSERT_EQ_FMT(1u, differ, "%u"); // (the IEEE start read another value)
    }
    PASS();
}

TEST the_fifo_lines_count_the_samplers_late_periods_per_block(void) {
    static WlHwcount hc;
    static Fake f;
    WlHwcountSettings s = quick_settings();
    WlHwcountHw hw;

    s.seconds = 3600;
    fake_init(&f);
    hw = hw_of(&f);
    ASSERT_EQ(WL_OK, wl_hwcount_start(&hc, &s, &hw));
    hc.fifo_cap = 100000;
    f.fifo_late = 5; // (before the first block: counted in it)
    f.sc.fifo = 25000;
    wl_hwcount_begin_frame(&hc);
    wl_hwcount_fifo_sample(&hc);
    wl_hwcount_fifo_sample(&hc);
    f.now += FRAME_TICKS;
    wl_hwcount_begin_frame(&hc);
    f.line_count = 0;
    (void)wl_hwcount_report(&hc);
    ASSERT(has_line(&f, "(2 samples, 5 late)"));
    f.fifo_late = 7; // two more in the next block
    wl_hwcount_fifo_sample(&hc);
    f.now += FRAME_TICKS;
    wl_hwcount_begin_frame(&hc);
    f.line_count = 0;
    (void)wl_hwcount_report(&hc);
    ASSERT(has_line(&f, "(1 samples, 2 late)"));
    PASS();
}

// mtspr HID4,r3 / r4 (SPR 1011), mtspr HID0,r3 (1008), mfspr r3,HID4
#define MTSPR_HID4_R3 0x7C73FBA6u
#define MTSPR_HID4_R4 0x7C93FBA6u
#define MTSPR_HID0_R3 0x7C70FBA6u
#define MFSPR_R3_HID4 0x7C73FAA6u

TEST the_loader_stub_loses_every_hid4_write_and_nothing_else(void) {
    static uint32_t stub[WL_CPU_STUB_WORDS];
    uint32_t first = 0;

    ASSERT_EQ(0x600u, WL_CPU_STUB_WORDS);
    memset(stub, 0, sizeof stub);
    stub[0] = MTSPR_HID4_R3; // (before the signature: not the stub's code)
    stub[1] = 0x53545542u;   // "STUB"
    stub[2] = 0x48415858u;   // "HAXX"
    stub[10] = MTSPR_HID4_R3;
    stub[20] = MTSPR_HID0_R3;
    stub[30] = MFSPR_R3_HID4;
    stub[WL_CPU_STUB_WORDS - 1u] = MTSPR_HID4_R4;
    ASSERT_EQ(2, wl_cpu_stub_count(stub, WL_CPU_STUB_WORDS));
    ASSERT_EQ(2, wl_cpu_stub_patch(stub, WL_CPU_STUB_WORDS, &first));
    ASSERT_EQ(10u, first);
    ASSERT_EQ_FMT(0x60000000u, stub[10], "%08x");
    ASSERT_EQ_FMT(0x60000000u, stub[WL_CPU_STUB_WORDS - 1u], "%08x");
    ASSERT_EQ_FMT(MTSPR_HID4_R3, stub[0], "%08x");
    ASSERT_EQ_FMT(MTSPR_HID0_R3, stub[20], "%08x");
    ASSERT_EQ_FMT(MFSPR_R3_HID4, stub[30], "%08x");
    ASSERT_EQ(0, wl_cpu_stub_count(stub, WL_CPU_STUB_WORDS));
    ASSERT_EQ(0, wl_cpu_stub_patch(stub, WL_CPU_STUB_WORDS, &first));
    stub[2] = 0;
    stub[11] = MTSPR_HID4_R3;
    ASSERT_EQ(-1, wl_cpu_stub_count(stub, WL_CPU_STUB_WORDS));
    ASSERT_EQ(-1, wl_cpu_stub_patch(stub, WL_CPU_STUB_WORDS, &first));
    ASSERT_EQ_FMT(MTSPR_HID4_R3, stub[11], "%08x");
    ASSERT_EQ(-1, wl_cpu_stub_patch(NULL, 0, NULL));
    PASS();
}

TEST the_boot_tune_line_says_what_was_done_and_how_long_interrupts_were_off(void) {
    WlCpuTune tune = {.l2_fast = true};
    WlCpuTuneReport r;
    char text[480];

    memset(&r, 0, sizeof r);
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "nothing done") != NULL);
    // the platform's: nothing on the hosts (no HID4), the L2's fast mode on the console
    ASSERT_EQ(false, wl_platform_cpu_tune(&tune, &r));
    ASSERT_EQ(false, r.done);
    r.done = true;
    r.hid4_before = 0x83900000u;
    r.hid4_after = 0xA3B00000u; // L2FM 01, L2MUM, no bit 5
    r.l2cr_after = 0x80000000u;
    r.hid0_before = 0x0011C264u;
    r.hid0_after = 0x0011C224u; // DCFA cleared
    r.sweep_us = 12345u;
    r.irq_off_ns = 47160u;
    r.polls = 9000u;
    r.stub_patched = 1;
    r.stub_first = 0x80001834u;
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "cpu config: boot tune: L2 64-byte fetch + miss-under-miss by our sequence") != NULL);
    ASSERT(strstr(text, "sweep 12.345 ms (interrupts on), longest interrupts-off span 47.1 us (L2IP 9000 polls)") != NULL);
    ASSERT(strstr(text, "stub: 1 HID4 write nopped (first 80001834), left 0 cached 0 in memory") != NULL);
    ASSERT(strstr(text, "hid4 83900000 -> a3b00000") != NULL);
    ASSERT(strstr(text, "(DCFA 0, SPD 1: speculation off)") != NULL);
    ASSERT(strstr(text, "bit 5") == NULL);
    tune.l2_libogc = true;
    r.hid4_after = 0xA7B00000u; // libogc's: bit 5 too
    r.stub_left_cached = 1;      // (the L2's old copy of the line)
    r.stub_patched = -1;
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "+ miss-under-miss + bit 5 by libogc's L2Enhance") != NULL);
    ASSERT(strstr(text, "L2IP") == NULL);
    ASSERT(strstr(text, "no loader stub") != NULL);
    r.invalidate_timeout = true;
    tune.l2_libogc = false;
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "TIMED OUT") != NULL);
    tune.l2_fast = false;
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "L2 left (l2old)") != NULL);
    r.hid0_after = 0x0011C064u; // SPD 0 too (spd0)
    wl_cpu_tune_text(&tune, &r, text, sizeof text);
    ASSERT(strstr(text, "SPD 0: speculation on") != NULL);
    PASS();
}

SUITE(hwcount_suite) {
    RUN_TEST(registers_hold_the_events_at_the_manuals_bit_positions);
    RUN_TEST(every_group_selects_cycles_on_pmc1_and_fits_the_fields);
    RUN_TEST(every_cpu_event_is_one_the_manual_defines_for_its_counter);
    RUN_TEST(the_gp_units_get_the_sdks_selections_and_the_others_are_switched_off);
    RUN_TEST(counter_differences_wrap_modulo_2_to_the_32);
    RUN_TEST(the_median_takes_the_lower_middle_and_leaves_the_input_alone);
    RUN_TEST(the_control_file_overrides_the_defaults_and_reports_what_it_cannot_use);
    RUN_TEST(a_missing_control_file_is_not_found_and_a_present_one_loads);
    RUN_TEST(a_starved_gp_is_cpu_bound_and_the_memory_stalls_name_why);
    RUN_TEST(the_processors_cause_is_branches_then_pipeline_stalls_then_compute);
    RUN_TEST(a_busy_gpu_is_told_apart_by_the_part_that_stands_out);
    RUN_TEST(a_texture_cache_that_misses_under_a_busy_rasterizer_is_texture_bound);
    RUN_TEST(a_frame_that_waits_for_the_display_fits_and_none_measured_is_unknown);
    RUN_TEST(without_gpu_counters_the_fifo_and_the_waits_still_decide);
    RUN_TEST(thresholds_can_be_replaced);
    RUN_TEST(a_cpu_bound_run_logs_its_blocks_and_says_cpu_bound);
    RUN_TEST(the_groups_rotate_one_a_frame_so_all_are_seen_within_a_rotation);
    RUN_TEST(the_largest_stall_share_over_its_threshold_names_the_processors_cause);
    RUN_TEST(a_low_ipc_with_l1_instruction_misses_is_instruction_fetch);
    RUN_TEST(waits_are_left_out_of_the_processors_cycles);
    RUN_TEST(a_machine_whose_counters_read_zero_is_marked_invalid_and_logged_once);
    RUN_TEST(an_emulator_that_counts_only_cycles_has_no_counters);
    RUN_TEST(a_counter_far_off_the_time_base_is_not_believed);
    RUN_TEST(the_gpu_selftest_finds_the_slots_a_vertex_count_lands_in);
    RUN_TEST(the_gpu_selftest_on_counters_that_stay_zero_says_no_counters);
    RUN_TEST(the_first_frames_are_let_go_by);
    RUN_TEST(marks_record_when_the_processor_gave_a_token_and_when_the_gpu_passed_it);
    RUN_TEST(a_token_is_stamped_once_and_older_ones_with_it);
    RUN_TEST(marks_past_the_table_and_outside_a_window_are_ignored);
    RUN_TEST(the_fifo_samples_become_a_share_of_its_size);
    RUN_TEST(a_machine_with_nothing_but_a_clock_still_logs_frame_times);
    RUN_TEST(the_engine_refuses_a_machine_without_a_clock);
    RUN_TEST(the_application_face_is_inert_until_armed_and_not_found_without_a_file);
    RUN_TEST(the_platform_machine_has_a_clock);
    RUN_TEST(the_opt_in_groups_rotate_with_their_thresholds_and_sum_their_blocks);
    RUN_TEST(the_raw_log_carries_the_blocks_sums_and_a_group_mask_of_zero_is_the_default);
    RUN_TEST(the_processors_configuration_is_read_and_logged_once_and_l2enhance_runs_on_request);
    RUN_TEST(each_fpscr_policy_writes_one_value_on_every_thread);
    RUN_TEST(the_fifo_lines_count_the_samplers_late_periods_per_block);
    RUN_TEST(the_loader_stub_loses_every_hid4_write_and_nothing_else);
    RUN_TEST(the_boot_tune_line_says_what_was_done_and_how_long_interrupts_were_off);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(hwcount_suite);
    GREATEST_MAIN_END();
}
