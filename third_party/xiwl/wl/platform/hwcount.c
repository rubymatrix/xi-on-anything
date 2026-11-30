// SPDX-License-Identifier: MIT
// The hardware counters' engine (hwcount.h): the groups, a window per frame, the medians, the
// verdict and the log block. Portable; the machine is a WlHwcountHw.
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/hwcount.h"
#include "wl/platform/platform.h"

#define SETTINGS_FILE_LIMIT (4u * 1024u)
#define LINE_MAX_CHARS 200u
#define GP_SLOT_NONE 0xFFu

// --- the groups ---------------------------------------------------------------------------------
// The Broadway's PMC events (IBM Broadway RISC Microprocessor User's Manual 1.0, 2006-07-10,
// section 11.2.1.5, tables 11-5 to 11-8, pages 338-340; the 750CL manual's tables are the same:
// each counter has its own list; checked number by number on 2026-10-24 and again on 2026-10-26).
// Events 1 to 4 are common to all four counters (section 11.4): 1 cycles, 2 instructions completed
// (folded branches not counted), 3 time base bit transitions, 4 instructions dispatched.
//   PMC1: 7 accesses that hit the L2 (dcbz included), 10 loads that miss the L1 with a latency over
//         MMCR0's THRESHOLD (only the load in queue position 0 is watched; section 11.5), 11
//         branches unresolved when processed
//   PMC2: 2 instructions completed, 5 L1 instruction cache misses, 6 ITLB misses, 7 L2 misses from
//         instruction fetch, 8 branches predicted not taken, 13 L1 castouts to the L2, 15 L1
//         instruction fetch miss cycles, 16 branches of the first speculative stream resolved right
//   PMC3: 5 L1 data misses (cache operations not counted), 6 DTLB misses, 7 data L2 misses, 8
//         predicted branches taken, 11 FP instructions, 15 L1 data load miss cycles, 16 branches of
//         the second speculative stream resolved right, 17 branch unit stall cycles on an
//         unresolved LR or CR
//   PMC4: 2 instructions completed, 5 L2 castouts, 6 DTLB search cycles, 8 mispredicted branches
//         (listed, but marked reserved: table 11-8), 12 snoop retries, 13 integer
//         instructions, 14 branch unit cycles held by two unresolved branches
// (Until 2026-10-24 PMC2 took PMC1's list: its 10 read reserved loads and not data miss cycles, 12
// snoops and not branch stalls, 7 L2 instruction misses and not L2 hits, 6 ITLB misses and not
// ITLB search cycles.)
#define TS WL_HWCOUNT_THRESHOLD_SETTING
static const WlHwcpuGroup g_cpu_groups[WL_HWCOUNT_CPU_GROUPS] = {
    {"ipc", {1, 2, 5, 8}, TS},      // instructions, L1 data misses, mispredicted branches
    {"dcache", {1, 15, 15, 6}, TS}, // instruction fetch miss cycles, data load miss cycles, DTLB search cycles
    {"l2", {1, 7, 7, 5}, TS},       // instruction L2 misses, data L2 misses, L2 castouts
    {"branch", {1, 2, 17, 14}, TS}, // instructions, LR/CR stall cycles, two-unresolved stall cycles
    {"mix", {1, 2, 11, 13}, TS},    // instructions, FP instructions, integer instructions
    {"icache", {1, 5, 5, 2}, TS},   // L1 instruction misses, L1 data misses, instructions
    {"tlb", {1, 6, 6, 12}, TS},     // ITLB misses, DTLB misses, snoop retries
    // (opt-in: cpu_groups) the latency of the L1 data misses, by the threshold event at three
    // thresholds against the L1 data misses of the same window; cycles on PMC4. The microbench's
    // chains put an L2 hit at 11.5 cycles, a MEM1 line at 49 and a MEM2 line at 153 (card 20).
    {"lat0", {10, 2, 5, 1}, 0},     // loads over 0 cycles (every watched miss), instructions, L1 data misses
    {"lat16", {10, 2, 5, 1}, 16},   // over 16: past the L2
    {"lat63", {10, 2, 5, 1}, 63},   // over 63: MEM2, or MEM1 behind other traffic
    {"l2hit", {7, 13, 7, 1}, TS},   // L2 hits, L1 castouts to the L2, data L2 misses
    {"bpred", {11, 16, 16, 8}, TS}, // unresolved branches, right in stream 1, right in stream 2, "mispredicted"
    {"disp", {4, 8, 8, 1}, TS},     // dispatched, predicted not taken, predicted taken
};
#undef TS

// GX's metric numbers (libogc gx.h, the same as the Dolphin SDK's; wii/hwcount_wii.c checks them
// against the header).
enum {
    P0_XF_WAIT_IN = 3,
    P0_XF_XFRM_CLKS = 5,
    P0_XF_LIT_CLKS = 6,
    P0_XF_BOT_CLKS = 7,
    P0_TRIANGLES_PASSED = 13,
    P0_QUAD_NON0CVG = 28,
    P0_NONE = 35,
    P1_TEXELS = 0,
    P1_TX_IDLE = 1,
    P1_TX_MEMSTALL = 3,
    P1_TC_MISS = 8,
    P1_VC_ALL_STALLS = 15,
    P1_VERTICES = 16,
    P1_NONE = 22
};

static const WlHwgpGroup g_gp_groups[WL_HWCOUNT_GP_GROUPS] = {
    {"xfras", WL_HWGP_XFRAS, P0_NONE, P1_NONE},
    {"xfrm+verts", WL_HWGP_PAIR, P0_XF_XFRM_CLKS, P1_VERTICES},
    {"light+texels", WL_HWGP_PAIR, P0_XF_LIT_CLKS, P1_TEXELS},
    {"tris+txstall", WL_HWGP_PAIR, P0_TRIANGLES_PASSED, P1_TX_MEMSTALL},
    {"quads+tcmiss", WL_HWGP_PAIR, P0_QUAD_NON0CVG, P1_TC_MISS},
    {"waitin+txidle", WL_HWGP_PAIR, P0_XF_WAIT_IN, P1_TX_IDLE},
    {"bot+vcstall", WL_HWGP_PAIR, P0_XF_BOT_CLKS, P1_VC_ALL_STALLS},
};

// The registers behind each metric: the Dolphin SDK's GXSetGPMetric (its decompilation, which
// matches the SDK's binary). libogc's GX_SetGPMetric has the same values, but for the XF metrics
// 0 to 9 and 34 and the texture unit's 0 to 8 and 21 each sits one case off: its XF_WAIT_IN is
// 0xC6 (the wait-out event; GX_InitXfRasMetric's 0x31000 puts wait-in, event 4, on counter 2 and
// wait-out, event 6, on counter 3, which its GX_ReadXfRasMetric reads in that order), its
// VERTICES 0x14A (clipped vertices: CLIP_RATIO's 0x153 divides event 10 by event 19), its TEXELS
// 0x84 (the texture unit idle).
static const uint16_t g_xf_sel[11] = {0x273, 0x14A, 0x16B, 0x84, 0xC6, 0x210, 0x252, 0x231, 0x1AD, 0x1CE, 0x153};
#define XF_SEL_CLOCKS 0x21u
static const uint16_t g_su_sel[16] = {0xAE7F, 0x8E7F, 0x9E7F, 0x1E7F, 0xAC3F, 0xAC7F, 0xACBF, 0xACFF,
                                      0xAD3F, 0xAD7F, 0xADBF, 0xADFF, 0xAE3F, 0xA27F, 0xA67F, 0xAA7F}; // 11 to 26
static const uint32_t g_ras_sel[7] = {0x2C0C6, 0x2C16B, 0x2C0E7, 0x2C108, 0x2C129, 0x2C14A, 0x2C1AD}; // 27 to 33
static const uint16_t g_tx_sel[9] = {0x042, 0x084, 0x063, 0x129, 0x14B, 0x18D, 0x1CF, 0x211, 0x252}; // 0 to 8
#define TX_SEL_CLOCKS 0x21u
static const uint8_t g_vc_sel[8] = {2, 3, 4, 5, 6, 7, 9, 8}; // 9 to 16 (VC_ALL_STALLS 9, VERTICES 8)

void wl_hwcount_gp_regs(const WlHwgpGroup *g, WlHwgpRegs *r) {
    r->xf = 0;
    r->bp_su = WL_HWGP_BP_SU_OFF;
    r->bp_ras = WL_HWGP_BP_RAS_OFF;
    r->bp_tx = WL_HWGP_BP_TX_OFF;
    r->cp_vc = 0;
    r->cp_req = 0;
    if (g->kind == WL_HWGP_XFRAS) { // (GXInitXfRasMetric: RAS busy, clocks on 0, 1; XF wait-in, wait-out on 2, 3)
        r->bp_ras = WL_HWGP_BP_RAS_OFF | 0x2C022u;
        r->xf = 0x31000u;
        return;
    }
    if (g->perf0 <= 10u) {
        r->xf = g_xf_sel[g->perf0];
    } else if (g->perf0 <= 26u) {
        r->bp_su = WL_HWGP_BP_SU_OFF | g_su_sel[g->perf0 - 11u];
    } else if (g->perf0 <= 33u) {
        r->bp_ras = WL_HWGP_BP_RAS_OFF | g_ras_sel[g->perf0 - 27u];
    } else if (g->perf0 == 34u) {
        r->xf = XF_SEL_CLOCKS;
    }
    if (g->perf1 <= 8u) {
        r->bp_tx = WL_HWGP_BP_TX_OFF | g_tx_sel[g->perf1];
    } else if (g->perf1 <= 16u) {
        r->cp_vc = g_vc_sel[g->perf1 - 9u];
    } else if (g->perf1 <= 20u) {
        r->cp_req = g->perf1 - 15u; // FIFO_REQ 2, CALL_REQ 3, VC_MISS_REQ 4, CP_ALL_REQ 5
    } else if (g->perf1 == 21u) {
        r->bp_tx = WL_HWGP_BP_TX_OFF | TX_SEL_CLOCKS;
    }
}

uint32_t wl_hwcount_gp_perf1_slot(uint32_t perf1) {
    return perf1 >= 17u && perf1 <= 20u ? 2u : 3u;
}

uint32_t wl_hwcount_gp_perf1_scale(uint32_t perf1) {
    return perf1 == 0u ? 4u : 1u; // GX_PERF1_TEXELS
}

const WlHwcpuGroup *wl_hwcount_cpu_group(uint32_t index) {
    return index < WL_HWCOUNT_CPU_GROUPS ? &g_cpu_groups[index] : NULL;
}

const WlHwgpGroup *wl_hwcount_gp_group(uint32_t index) {
    return index < WL_HWCOUNT_GP_GROUPS ? &g_gp_groups[index] : NULL;
}

// MMCR0 (IBM bit n is the value 1 << (31 - n)): DIS bit 0, DP 1, DU 2 (both left 0: count in
// supervisor and user mode), THRESHOLD 10 to 15, PMC1SELECT 19 to 25, PMC2SELECT 26 to 31.
// MMCR1: PMC3SELECT 0 to 4, PMC4SELECT 5 to 9.
uint32_t wl_hwcount_mmcr0(const uint8_t sel[4], uint32_t threshold) {
    return ((threshold & 0x3Fu) << 16) | ((uint32_t)(sel[0] & 0x7Fu) << 6) | (uint32_t)(sel[1] & 0x3Fu);
}

uint32_t wl_hwcount_mmcr1(const uint8_t sel[4]) {
    return ((uint32_t)(sel[2] & 0x1Fu) << 27) | ((uint32_t)(sel[3] & 0x1Fu) << 22);
}

// IBM bit n of a register (bit 0 the most significant).
#define IBM_BIT(n) (1u << (31u - (n)))

static void cfg_put(char *out, size_t size, const char *fmt, ...) WL_PRINTF_FMT(3, 4);
static void cfg_put(char *out, size_t size, const char *fmt, ...) {
    size_t used = strlen(out);
    va_list args;

    if (used + 1u >= size) {
        return;
    }
    va_start(args, fmt);
    vsnprintf(out + used, size - used, fmt, args);
    va_end(args);
}

// The bits by the Broadway manual: HID0 table 2-4 (ICE 16, DCE 17, DLOCK 19, SPD 22, SGE 24, BTIC
// 26, BHT 29, NOOPTI 31), HID2 table 2-7 (LSQE 0, WPE 1, PSE 2, LCE 3, DMAQL 4-7), HID4 table 2-8
// (L2FM 1-2, BPD 3-4, SBE 6, ST0 7, LPE 8, L2MUM 10), L2CR table 9-2 (L2E 0, L2DO 9, L2WT 12),
// FPSCR NI 29 and RN 30-31.
void wl_hwcount_cpu_config_text(const uint32_t regs[WL_HWCOUNT_CFG_WORDS], char *out, size_t size) {
    static const char *const fetch[4] = {"32", "64", "128", "reserved"};
    uint32_t hid0 = regs[WL_HWCOUNT_CFG_HID0];
    uint32_t hid2 = regs[WL_HWCOUNT_CFG_HID2];
    uint32_t hid4 = regs[WL_HWCOUNT_CFG_HID4];
    uint32_t l2cr = regs[WL_HWCOUNT_CFG_L2CR];
    uint32_t fpscr = regs[WL_HWCOUNT_CFG_FPSCR];
    uint32_t i;
    bool any_gqr = false;

    if (out == NULL || size == 0) {
        return;
    }
    out[0] = 0;
    cfg_put(out, size, "cpu config: hid0 %08x hid2 %08x hid4 %08x l2cr %08x msr %08x fpscr %08x\ncpu config:", (unsigned)hid0,
            (unsigned)hid2, (unsigned)hid4, (unsigned)l2cr, (unsigned)regs[WL_HWCOUNT_CFG_MSR], (unsigned)fpscr);
    cfg_put(out, size, " L2 %s", (l2cr & IBM_BIT(0)) ? "on" : "off");
    if (l2cr & IBM_BIT(9)) {
        cfg_put(out, size, " data-only");
    }
    if (l2cr & IBM_BIT(12)) {
        cfg_put(out, size, " write-through");
    }
    if (hid4 & IBM_BIT(0)) {
        cfg_put(out, size, ", fetch %s B, bus depth %u, miss-under-miss %s", fetch[(hid4 >> 29) & 3u],
                ((hid4 >> 27) & 3u) + 2u, (hid4 & IBM_BIT(10)) ? "on" : "off");
        cfg_put(out, size, ", 8 BATs %s, psq_st denorms 0 %s, PS in LE traps %s\ncpu config:", (hid4 & IBM_BIT(6)) ? "on" : "off",
                (hid4 & IBM_BIT(7)) ? "on" : "off", (hid4 & IBM_BIT(8)) ? "on" : "off");
    } else {
        cfg_put(out, size, ", HID4 not read\ncpu config:");
    }
    cfg_put(out, size, " I$ %s D$ %s%s, speculation %s, BHT %s, BTIC %s, store gathering %s, dcbt %s\ncpu config:",
            (hid0 & IBM_BIT(16)) ? "on" : "off", (hid0 & IBM_BIT(17)) ? "on" : "off",
            (hid0 & IBM_BIT(19)) ? " locked" : "", (hid0 & IBM_BIT(22)) ? "off" : "on",
            (hid0 & IBM_BIT(29)) ? "on" : "off", (hid0 & IBM_BIT(26)) ? "on" : "off",
            (hid0 & IBM_BIT(24)) ? "on" : "off", (hid0 & IBM_BIT(31)) ? "a no-op" : "on");
    cfg_put(out, size, " quantized ld/st %s, PS %s, WG pipe %s, locked cache %s, DMA queue %u |",
            (hid2 & IBM_BIT(0)) ? "on" : "off", (hid2 & IBM_BIT(2)) ? "on" : "off", (hid2 & IBM_BIT(1)) ? "on" : "off",
            (hid2 & IBM_BIT(3)) ? "on" : "off", (unsigned)((hid2 >> 24) & 15u));
    cfg_put(out, size, " FP NI %u RN %u", (fpscr >> 2) & 1u, fpscr & 3u);
    for (i = 0; i < 8; i++) {
        if (regs[WL_HWCOUNT_CFG_GQR0 + i] != 0) {
            cfg_put(out, size, "%s gqr%u %08x", any_gqr ? "" : " |", (unsigned)i,
                    (unsigned)regs[WL_HWCOUNT_CFG_GQR0 + i]);
            any_gqr = true;
        }
    }
    if (!any_gqr) {
        cfg_put(out, size, " | GQRs 0");
    }
    // ICTC (Broadway manual 2.1.2.7 p71, reset value 0): E bit 31 throttles instruction fetch to one
    // forwarding every FI (bits 23-30) cycles
    uint32_t ictc = regs[WL_HWCOUNT_CFG_ICTC];
    cfg_put(out, size, "\ncpu config: ictc %08x, fetch throttle %s", (unsigned)ictc, (ictc & 1u) ? "on" : "off");
    if (ictc & 1u) {
        cfg_put(out, size, " (interval %u)", (unsigned)((ictc >> 1) & 0xFFu));
    }
    uint32_t policy_fpscr = 0;
    WlFpscrPolicy policy = wl_fpscr_policy();
    if (wl_fpscr_policy_value(policy, &policy_fpscr)) {
        cfg_put(out, size, " | fpscr policy %s (%08x at each thread's start)", wl_fpscr_policy_name(policy),
                (unsigned)policy_fpscr);
    } else {
        cfg_put(out, size, " | fpscr policy %s (libogc's: 0 on new threads, the main thread's own)",
                wl_fpscr_policy_name(policy));
    }
    uint32_t test = regs[WL_HWCOUNT_CFG_FP_TEST];
    if (test & 0x80000000u) {
        // (broadway-cpu G2: whether NI 1's flush to 0 sets FX, which the PC=24 fast path counts on)
        cfg_put(out, size, "\ncpu config: frsp. of 2^-130: NI 1 %08x cr1 %x fpscr %08x, NI 0 %08x cr1 %x fpscr %08x",
                (unsigned)regs[WL_HWCOUNT_CFG_FP_NI1], (unsigned)(test & 15u), (unsigned)regs[WL_HWCOUNT_CFG_FP_NI1_FPSCR],
                (unsigned)regs[WL_HWCOUNT_CFG_FP_NI0], (unsigned)((test >> 4) & 15u),
                (unsigned)regs[WL_HWCOUNT_CFG_FP_NI0_FPSCR]);
    }
}

// ---- The processor's configuration at boot (hwcount.h, wl_platform_cpu_tune) ---------------------

// mtspr HID4,rS: primary 31, rS any, SPR 1011 with its halves swapped (19 << 5 | 31), extended 467.
#define MTSPR_HID4_MASK 0xFC1FFFFFu
#define MTSPR_HID4 0x7C13FBA6u
#define PPC_NOP 0x60000000u

static bool stub_signed(const uint32_t *words, uint32_t count) {
    return words != NULL && count >= 3u && words[1] == 0x53545542u && words[2] == 0x48415858u; // "STUB" "HAXX"
}

int32_t wl_cpu_stub_count(const uint32_t *words, uint32_t count) {
    int32_t n = 0;

    if (!stub_signed(words, count)) {
        return -1;
    }
    for (uint32_t i = 3; i < count; i++) {
        n += (words[i] & MTSPR_HID4_MASK) == MTSPR_HID4;
    }
    return n;
}

int32_t wl_cpu_stub_patch(uint32_t *words, uint32_t count, uint32_t *first) {
    int32_t patched = 0;

    if (!stub_signed(words, count)) {
        return -1;
    }
    for (uint32_t i = 3; i < count; i++) {
        if ((words[i] & MTSPR_HID4_MASK) == MTSPR_HID4) {
            if (patched == 0 && first != NULL) {
                *first = i;
            }
            words[i] = PPC_NOP;
            patched++;
        }
    }
    return patched;
}

void wl_cpu_tune_text(const WlCpuTune *tune, const WlCpuTuneReport *r, char *out, size_t size) {
    static const char *const fetch[4] = {"32", "64", "128", "reserved"};

    if (out == NULL || size == 0) {
        return;
    }
    out[0] = 0;
    if (tune == NULL || r == NULL || !r->done) {
        cfg_put(out, size, "cpu config: boot tune: nothing done (no HID4: not a Broadway)");
        return;
    }
    cfg_put(out, size, "cpu config: boot tune:");
    if (!tune->l2_fast) {
        cfg_put(out, size, " L2 left (l2old)");
    } else if (r->l2_was_fast) {
        cfg_put(out, size, " L2 already in %s-byte fetch, left", fetch[(r->hid4_before >> 29) & 3u]);
    } else if (r->l2_off) {
        cfg_put(out, size, " L2 disabled (L2CR[L2E] 0), left");
    } else {
        cfg_put(out, size, " L2 %s-byte fetch%s%s by %s, sweep %u.%03u ms (interrupts on), longest interrupts-off span %u.%u us",
                fetch[(r->hid4_after >> 29) & 3u], (r->hid4_after & IBM_BIT(10)) ? " + miss-under-miss" : "",
                (r->hid4_after & IBM_BIT(5)) ? " + bit 5" : "", tune->l2_libogc ? "libogc's L2Enhance" : "our sequence",
                (unsigned)(r->sweep_us / 1000u), (unsigned)(r->sweep_us % 1000u), (unsigned)(r->irq_off_ns / 1000u),
                (unsigned)(r->irq_off_ns % 1000u / 100u));
        if (!tune->l2_libogc) {
            cfg_put(out, size, " (L2IP %u polls%s)", (unsigned)r->polls, r->invalidate_timeout ? ", TIMED OUT" : "");
        }
        if (r->stub_patched < 0) {
            cfg_put(out, size, ", no loader stub");
        } else {
            cfg_put(out, size, ", stub: %d HID4 write%s nopped (first %08x), left %d cached %d in memory",
                    (int)r->stub_patched, r->stub_patched == 1 ? "" : "s", (unsigned)r->stub_first,
                    (int)r->stub_left_cached, (int)r->stub_left_memory);
        }
    }
    cfg_put(out, size, "; hid4 %08x -> %08x l2cr %08x; hid0 %08x -> %08x (DCFA %s, SPD %s)", (unsigned)r->hid4_before,
            (unsigned)r->hid4_after, (unsigned)r->l2cr_after, (unsigned)r->hid0_before, (unsigned)r->hid0_after,
            (r->hid0_after & IBM_BIT(25)) ? "1" : "0", (r->hid0_after & IBM_BIT(22)) ? "1: speculation off" : "0: speculation on");
}

// ---- The FPSCR policy (hwcount.h) ----------------------------------------------------------------

static uint32_t g_fpscr_policy;      // WlFpscrPolicy
static uint32_t g_fpscr_starts, g_fpscr_differ, g_fpscr_first;

#if defined(__powerpc__) || defined(__PPC__)
static uint32_t g_fpscr_main_old;    // the main thread's FPSCR as libogc left it
static bool g_fpscr_main_known;

static uint32_t fpscr_get(void) {
    union {
        double d;
        uint64_t u;
    } v;
    __asm__ __volatile__("mffs %0" : "=f"(v.d));
    return (uint32_t)v.u;
}

// mtfsf with all eight fields: FPSCR bits 0-31 from the low word (FEX and VX are not set this way:
// they follow the bits they summarize)
static void fpscr_put(uint32_t value) {
    union {
        double d;
        uint64_t u;
    } v;
    v.u = value;
    __asm__ __volatile__("mtfsf 0xff,%0" : : "f"(v.d));
}
#define WL_HAS_FPSCR 1
#else
#define WL_HAS_FPSCR 0
#endif

bool wl_fpscr_policy_value(WlFpscrPolicy policy, uint32_t *out) {
    uint32_t v = policy == WL_FPSCR_NI ? WL_FPSCR_NI_BIT : 0u;
    if (out != NULL) {
        *out = v;
    }
    return policy != WL_FPSCR_OLD;
}

const char *wl_fpscr_policy_name(WlFpscrPolicy policy) {
    return policy == WL_FPSCR_NI ? "ni (fpni)" : policy == WL_FPSCR_OLD ? "old (fpscrold)" : "ieee";
}

WlFpscrPolicy wl_fpscr_policy(void) {
    return (WlFpscrPolicy)__atomic_load_n(&g_fpscr_policy, __ATOMIC_ACQUIRE);
}

bool wl_fpscr_read(uint32_t *out) {
#if WL_HAS_FPSCR
    if (out != NULL) {
        *out = fpscr_get();
    }
    return true;
#else
    if (out != NULL) {
        *out = 0;
    }
    return false;
#endif
}

void wl_fpscr_set_policy(WlFpscrPolicy policy) {
    uint32_t v = 0;
    if ((unsigned)policy > (unsigned)WL_FPSCR_OLD) {
        policy = WL_FPSCR_IEEE;
    }
    __atomic_store_n(&g_fpscr_policy, (uint32_t)policy, __ATOMIC_RELEASE);
#if WL_HAS_FPSCR
    if (wl_fpscr_policy_value(policy, &v)) {
        fpscr_put(v);
    } else if (g_fpscr_main_known) {
        fpscr_put(g_fpscr_main_old);
    }
#else
    (void)v;
#endif
}

void wl_fpscr_main_start(void) {
#if WL_HAS_FPSCR
    g_fpscr_main_old = fpscr_get();
    g_fpscr_main_known = true;
#endif
    wl_fpscr_set_policy(wl_fpscr_policy());
}

bool wl_fpscr_thread_start_needed(void) {
    uint32_t v = 0;
    return (wl_fpscr_policy_value(wl_fpscr_policy(), &v) && v != 0u) || wl_hwcount_armed();
}

uint32_t wl_fpscr_thread_start(void) {
    uint32_t v = 0, now = 0;
    if (wl_fpscr_policy_value(wl_fpscr_policy(), &v)) {
#if WL_HAS_FPSCR
        fpscr_put(v);
#endif
    }
    (void)wl_fpscr_read(&now);
    if (__atomic_fetch_add(&g_fpscr_starts, 1u, __ATOMIC_ACQ_REL) == 0u) {
        __atomic_store_n(&g_fpscr_first, now, __ATOMIC_RELEASE);
    } else if (now != __atomic_load_n(&g_fpscr_first, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&g_fpscr_differ, 1u, __ATOMIC_ACQ_REL);
    }
    if (wl_hwcount_armed()) {
        WL_LOG_I("hw", "cpu config: thread %u fpscr %08x (NI %u RN %u)", (unsigned)wl_platform_thread_self_id(),
                 (unsigned)now, (unsigned)((now >> 2) & 1u), (unsigned)(now & 3u));
    }
    return now;
}

uint32_t wl_fpscr_thread_starts(uint32_t *differ, uint32_t *first) {
    if (differ != NULL) {
        *differ = __atomic_load_n(&g_fpscr_differ, __ATOMIC_ACQUIRE);
    }
    if (first != NULL) {
        *first = __atomic_load_n(&g_fpscr_first, __ATOMIC_ACQUIRE);
    }
    return __atomic_load_n(&g_fpscr_starts, __ATOMIC_ACQUIRE);
}

static const char *const g_metric_names[WL_HWM_COUNT] = {
    "ipc", "l1d_miss_pki", "l1i_miss_pki", "br_misp_pki", "ic_stall_pm", "dc_load_pm", "dtlb_search_pm",
    "itlb_miss_pkc", "dtlb_miss_pkc", "l2_imiss_pkc", "l2_miss_pkc", "l2_castout_pkc", "br_stall_pm", "br_lrctr_pm", "fp_pm",
    "int_pm", "snoop_pkc", "lat0_pm", "lat16_pm", "lat63_pm", "l2_hit_pkc", "l1_castout_pkc", "br_ok1_pm",
    "br_ok2_pm", "br_misp4_pm", "dispatch_m", "br_pkc", "cpu_kcyc", "ras_busy_pm", "xf_wait_in_pm", "xf_wait_out_pm", "xf_xfrm_pm",
    "xf_lit_pm", "xf_bot_pm", "tx_memstall_pm", "tx_idle_pm", "vc_stall_pm", "vcm_miss_pm", "vcm_stall_pm",
    "verts", "tris", "quads", "texels", "tc_miss", "tc_miss_pkt", "gp_mhz_x10"};

const char *wl_hwcount_metric_name(WlHwMetric metric) {
    return (unsigned)metric < WL_HWM_COUNT ? g_metric_names[metric] : "?";
}

// --- settings -----------------------------------------------------------------------------------
void wl_hwcount_settings_default(WlHwcountSettings *s) {
    memset(s, 0, sizeof *s);
    s->seconds = 1;
    s->cpu = 1;
    s->gp = 1;
    s->vcache = 1;
    s->timeline = 1;
    s->fifo_hz = 480;
    s->selftest = 1;
    s->threshold = 0;
    s->first = 60;
    s->raw = 0;
    s->cpu_groups = WL_HWCOUNT_CPU_GROUPS_DEFAULT;
    s->l2enhance = 0;
}

void wl_hwcount_settings_clamp(WlHwcountSettings *s) {
    if (s->seconds < 1) {
        s->seconds = 1;
    }
    if (s->seconds > 3600) {
        s->seconds = 3600;
    }
    if (s->fifo_hz > 10000) {
        s->fifo_hz = 10000;
    }
    if (s->threshold > 63) {
        s->threshold = 63;
    }
    s->cpu_groups &= (1u << WL_HWCOUNT_CPU_GROUPS) - 1u;
    if (s->cpu_groups == 0) {
        s->cpu_groups = WL_HWCOUNT_CPU_GROUPS_DEFAULT;
    }
}

static bool is_blank(char c) {
    return c == ' ' || c == '\t';
}

uint32_t wl_hwcount_settings_parse(WlHwcountSettings *s, const char *text, size_t length, WlHwcountIssueFn issue,
                                   void *user) {
    struct {
        const char *name;
        uint32_t *field;
    } const keys[] = {{"seconds", &s->seconds}, {"cpu", &s->cpu},           {"gp", &s->gp},
                      {"vcache", &s->vcache},   {"timeline", &s->timeline}, {"fifo_hz", &s->fifo_hz},
                      {"selftest", &s->selftest}, {"threshold", &s->threshold}, {"first", &s->first},
                      {"raw", &s->raw}, {"cpu_groups", &s->cpu_groups}, {"l2enhance", &s->l2enhance}};
    const char *p = text;
    const char *end = text + length;
    uint32_t line_no = 0;
    uint32_t reported = 0;

    while (p < end) {
        const char *eol = p;
        const char *q;
        const char *name;
        size_t name_len;
        char key[32];
        size_t i;

        line_no++;
        while (eol < end && *eol != '\n') {
            eol++;
        }
        q = p;
        while (q < eol && is_blank(*q)) {
            q++;
        }
        if (q < eol && *q != '#' && *q != '\r') {
            name = q;
            while (q < eol && !is_blank(*q) && *q != '=' && *q != '\r') {
                q++;
            }
            name_len = (size_t)(q - name);
            while (q < eol && (is_blank(*q) || *q == '=')) {
                q++;
            }
            if (q < eol && *q != '#' && *q != '\r') { // (a name alone is skipped)
                size_t found = sizeof keys / sizeof keys[0];

                for (i = 0; i < sizeof keys / sizeof keys[0]; i++) {
                    if (strlen(keys[i].name) == name_len && memcmp(keys[i].name, name, name_len) == 0) {
                        found = i;
                        break;
                    }
                }
                if (found == sizeof keys / sizeof keys[0]) {
                    size_t n = name_len < sizeof key - 1 ? name_len : sizeof key - 1;

                    memcpy(key, name, n);
                    key[n] = 0;
                    reported++;
                    if (issue != NULL) {
                        issue(user, 1, key, line_no);
                    }
                } else {
                    uint64_t value = 0;
                    const char *digits = q;

                    while (q < eol && *q >= '0' && *q <= '9') {
                        value = value * 10u + (uint64_t)(*q - '0');
                        if (value > UINT32_MAX) {
                            value = UINT32_MAX;
                        }
                        q++;
                    }
                    if (q == digits || (q < eol && !is_blank(*q) && *q != '#' && *q != '\r')) {
                        reported++;
                        if (issue != NULL) {
                            issue(user, 2, keys[found].name, line_no);
                        }
                    } else {
                        *keys[found].field = (uint32_t)value;
                    }
                }
            }
        }
        p = eol < end ? eol + 1 : end;
    }
    wl_hwcount_settings_clamp(s);
    return reported;
}

WlResult wl_hwcount_settings_load(WlHwcountSettings *s, const char *path, WlHwcountIssueFn issue, void *user) {
    const void *virt = NULL;
    uint32_t virt_size = 0;
    FILE *f = wl_platform_fs_virtual_get(path, &virt, &virt_size) ? NULL : fopen(path, "rb");
    char *text;
    size_t got;

    wl_hwcount_settings_default(s);
    if (f == NULL && virt == NULL) {
        return WL_ERR_NOT_FOUND;
    }
    text = malloc(SETTINGS_FILE_LIMIT + 1u);
    if (text == NULL) {
        fclose(f);
        return WL_ERR_NOMEM;
    }
    if (f == NULL) { // (given in the command line)
        got = virt_size <= SETTINGS_FILE_LIMIT + 1u ? virt_size : SETTINGS_FILE_LIMIT + 1u;
        memcpy(text, virt, got);
    } else {
        got = fread(text, 1, SETTINGS_FILE_LIMIT + 1u, f);
        fclose(f);
    }
    if (got > SETTINGS_FILE_LIMIT) {
        free(text);
        return WL_ERR_LIMIT;
    }
    (void)wl_hwcount_settings_parse(s, text, got, issue, user);
    free(text);
    return WL_OK;
}

// --- medians ------------------------------------------------------------------------------------
uint32_t wl_hwcount_median(const uint32_t *values, uint32_t count) {
    uint32_t tmp[WL_HWCOUNT_HISTORY];
    uint32_t i;
    uint32_t j;

    if (count == 0 || values == NULL) {
        return 0;
    }
    if (count > WL_HWCOUNT_HISTORY) {
        count = WL_HWCOUNT_HISTORY;
    }
    for (i = 0; i < count; i++) { // (insertion sort of a copy)
        uint32_t v = values[i];

        for (j = i; j > 0 && tmp[j - 1] > v; j--) {
            tmp[j] = tmp[j - 1];
        }
        tmp[j] = v;
    }
    return tmp[(count - 1u) / 2u];
}

static uint32_t ratio(uint64_t num, uint64_t den, uint32_t scale) {
    uint64_t v;

    if (den == 0) {
        return 0;
    }
    v = num * scale / den;
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

// --- the verdict --------------------------------------------------------------------------------
void wl_hwcount_thresholds_default(WlHwcountThresholds *t) {
    t->starved_wait_in_pm = 600;
    t->fifo_low_pm = 100;
    t->cpu_wait_gpu_pm = 100;
    t->fits_display_wait_pm = 100;
    t->target_frame_us = 33333;
    t->xform_pm = 300;
    t->fill_ras_pm = 500;
    t->fill_wait_out_pm = 300;
    t->texture_stall_pm = 150;
    t->texture_miss_pkt = 100;
    t->vertex_stall_pm = 150;
    t->cpu_memory_pm = 300;
    t->cpu_branch_pm = 150;
    t->cpu_mispredict_pki = 15;
    t->cpu_low_ipc_m = 600;
    t->cpu_ifetch_pm = 200;
    t->cpu_icache_pki = 20;
}

const char *wl_hwcount_verdict_name(WlHwVerdictKind kind) {
    switch (kind) {
    case WL_HWV_FITS:
        return "fits";
    case WL_HWV_CPU:
        return "CPU-bound";
    case WL_HWV_GPU_XFORM:
        return "transform-bound";
    case WL_HWV_GPU_FILL:
        return "fill/TEV-bound";
    case WL_HWV_GPU_TEXTURE:
        return "texture-bound";
    case WL_HWV_GPU_VERTEX:
        return "vertex-fetch-bound";
    case WL_HWV_GPU_MIXED:
        return "GPU-bound (mixed)";
    default:
        return "unknown";
    }
}

const char *wl_hwcount_cpu_kind_name(WlHwCpuKind kind) {
    switch (kind) {
    case WL_HWC_MEMORY:
        return "memory stalls";
    case WL_HWC_BRANCH:
        return "branches";
    case WL_HWC_STALLED:
        return "pipeline stalls";
    case WL_HWC_COMPUTE:
        return "compute";
    case WL_HWC_IFETCH:
        return "instruction fetch";
    default:
        return "unknown";
    }
}

// Appends printf-formatted text to a buffer of `size` bytes, which stays terminated.
static void append(char *buf, size_t size, const char *fmt, ...) WL_PRINTF_FMT(3, 4);
static void append(char *buf, size_t size, const char *fmt, ...) {
    size_t used = strlen(buf);
    va_list ap;

    if (used + 1 >= size) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(buf + used, size - used, fmt, ap);
    va_end(ap);
}

static uint32_t pm_whole(uint32_t pm) {
    return pm / 10u;
}

static uint32_t pm_tenth(uint32_t pm) {
    return pm % 10u;
}

// The processor: why is it slow? Reads the CPU metrics that were measured (the rules are in
// hwcount.h, above WlHwcountThresholds).
static void append_ipc(char *why, size_t why_size, const WlHwcountView *v, const char **sep) {
    if (v->have[WL_HWM_IPC_M]) {
        append(why, why_size, "%sipc %u.%02u", *sep, v->m[WL_HWM_IPC_M] / 1000u, (v->m[WL_HWM_IPC_M] % 1000u) / 10u);
        *sep = ", ";
    }
}

static WlHwCpuKind classify_cpu(const WlHwcountView *v, const WlHwcountThresholds *t, char *why, size_t why_size) {
    bool low_ipc = v->have[WL_HWM_IPC_M] && v->m[WL_HWM_IPC_M] < t->cpu_low_ipc_m;
    bool have_branch = v->have[WL_HWM_BR_STALL_PM] || v->have[WL_HWM_BR_LRCTR_PM];
    uint32_t mem = v->have[WL_HWM_DC_LOAD_PM] ? v->m[WL_HWM_DC_LOAD_PM] : 0;
    uint32_t fetch = v->have[WL_HWM_IC_STALL_PM] ? v->m[WL_HWM_IC_STALL_PM] : 0;
    uint32_t branch = (v->have[WL_HWM_BR_STALL_PM] ? v->m[WL_HWM_BR_STALL_PM] : 0) +
                      (v->have[WL_HWM_BR_LRCTR_PM] ? v->m[WL_HWM_BR_LRCTR_PM] : 0);
    uint32_t mem_score = v->have[WL_HWM_DC_LOAD_PM] ? ratio(mem, t->cpu_memory_pm, 100) : 0;
    uint32_t fetch_score = v->have[WL_HWM_IC_STALL_PM] ? ratio(fetch, t->cpu_ifetch_pm, 100) : 0;
    uint32_t branch_score = have_branch ? ratio(branch, t->cpu_branch_pm, 100) : 0;
    WlHwCpuKind kind = WL_HWC_NONE;
    const char *sep = "";

    if (!v->have[WL_HWM_DC_LOAD_PM] && !v->have[WL_HWM_IPC_M] && !have_branch && !v->have[WL_HWM_BR_MISP_PKI] &&
        !v->have[WL_HWM_IC_STALL_PM] && !v->have[WL_HWM_L1I_MISS_PKI]) {
        return WL_HWC_NONE;
    }
    // the cycle shares: the largest at or over its threshold (a score of 100 is the threshold)
    if (mem_score >= 100u && mem_score >= fetch_score && mem_score >= branch_score) {
        kind = WL_HWC_MEMORY;
    } else if (fetch_score >= 100u && fetch_score >= branch_score) {
        kind = WL_HWC_IFETCH;
    } else if (branch_score >= 100u) {
        kind = WL_HWC_BRANCH;
    } else if (low_ipc && v->have[WL_HWM_L1I_MISS_PKI] && v->m[WL_HWM_L1I_MISS_PKI] >= t->cpu_icache_pki) {
        kind = WL_HWC_IFETCH;
    } else if (v->have[WL_HWM_BR_MISP_PKI] && v->m[WL_HWM_BR_MISP_PKI] >= t->cpu_mispredict_pki) {
        kind = WL_HWC_BRANCH;
    } else if (low_ipc) {
        append(why, why_size, "ipc %u.%02u with no memory, fetch or branch cause", v->m[WL_HWM_IPC_M] / 1000u,
               (v->m[WL_HWM_IPC_M] % 1000u) / 10u);
        return WL_HWC_STALLED;
    } else {
        append_ipc(why, why_size, v, &sep);
        return WL_HWC_COMPUTE;
    }
    switch (kind) {
    case WL_HWC_MEMORY:
        append(why, why_size, "dcache stall %u.%u%%", pm_whole(mem), pm_tenth(mem));
        if (v->have[WL_HWM_L1D_MISS_PKI]) {
            append(why, why_size, ", %u L1D miss/ki", v->m[WL_HWM_L1D_MISS_PKI]);
        }
        break;
    case WL_HWC_IFETCH:
        append_ipc(why, why_size, v, &sep);
        if (v->have[WL_HWM_L1I_MISS_PKI]) {
            append(why, why_size, "%s%u L1I miss/ki", sep, v->m[WL_HWM_L1I_MISS_PKI]);
            sep = ", ";
        }
        if (v->have[WL_HWM_IC_STALL_PM]) {
            append(why, why_size, "%sfetch miss %u.%u%%", sep, pm_whole(fetch), pm_tenth(fetch));
        }
        break;
    default: // WL_HWC_BRANCH
        if (have_branch) {
            append(why, why_size, "branch stall %u.%u%%", pm_whole(branch), pm_tenth(branch));
            sep = ", ";
        }
        if (v->have[WL_HWM_BR_MISP_PKI]) {
            append(why, why_size, "%s%u mispredicted/ki", sep, v->m[WL_HWM_BR_MISP_PKI]);
        }
        break;
    }
    return kind;
}

void wl_hwcount_verdict(const WlHwcountView *v, const WlHwcountThresholds *tp, WlHwcountVerdict *out) {
    WlHwcountThresholds defaults;
    const WlHwcountThresholds *t = tp;
    char why[120] = "";
    char cpu_why[80] = "";
    uint32_t gpu_wait_pm;
    uint32_t display_wait_pm;
    uint32_t known = 0;
    uint32_t votes = 0;
    bool wait_in_known;
    bool fifo_known;

    if (t == NULL) {
        wl_hwcount_thresholds_default(&defaults);
        t = &defaults;
    }
    memset(out, 0, sizeof *out);
    out->kind = WL_HWV_UNKNOWN;
    if (v->frame_us == 0) {
        snprintf(out->text, sizeof out->text, "unknown (no frames measured)");
        return;
    }
    gpu_wait_pm = ratio(v->gpu_wait_us, v->frame_us, 1000);
    display_wait_pm = ratio(v->display_wait_us, v->frame_us, 1000);
    wait_in_known = v->have[WL_HWM_XF_WAIT_IN_PM];
    fifo_known = v->fifo_mean_pm != UINT32_MAX;
    out->cpu = classify_cpu(v, t, cpu_why, sizeof cpu_why);

    // Done early, waiting for the display: nothing is the bottleneck at this frame time.
    if (v->frame_us <= t->target_frame_us + t->target_frame_us / 20u && display_wait_pm >= t->fits_display_wait_pm) {
        out->kind = WL_HWV_FITS;
        snprintf(out->text, sizeof out->text, "fits (frame %u.%u ms, waits %u.%u%% for the display)", v->frame_us / 1000u,
                 (v->frame_us % 1000u) / 100u, pm_whole(display_wait_pm), pm_tenth(display_wait_pm));
        return;
    }

    // Is the GP starved? Three witnesses, the majority of those measured decides: the XF waiting
    // for input, the FIFO nearly empty, the processor hardly waiting for the GPU.
    if (wait_in_known) {
        known++;
        if (v->m[WL_HWM_XF_WAIT_IN_PM] >= t->starved_wait_in_pm) {
            votes++;
        }
    }
    if (fifo_known) {
        known++;
        if (v->fifo_mean_pm <= t->fifo_low_pm) {
            votes++;
        }
    }
    known++; // the processor's wait on the GPU is always measured
    if (gpu_wait_pm < t->cpu_wait_gpu_pm) {
        votes++;
    }
    if (votes * 2u > known) {
        out->kind = WL_HWV_CPU;
        if (wait_in_known) {
            append(why, sizeof why, "xf wait-in %u.%u%%, ", pm_whole(v->m[WL_HWM_XF_WAIT_IN_PM]),
                   pm_tenth(v->m[WL_HWM_XF_WAIT_IN_PM]));
        }
        if (fifo_known) {
            append(why, sizeof why, "fifo %u.%u%% full, ", pm_whole(v->fifo_mean_pm), pm_tenth(v->fifo_mean_pm));
        }
        append(why, sizeof why, "gpu wait %u.%u%%", pm_whole(gpu_wait_pm), pm_tenth(gpu_wait_pm));
        if (out->cpu != WL_HWC_NONE) {
            snprintf(out->text, sizeof out->text, "CPU-bound (gp starved: %s); cpu: %s (%s)", why,
                     wl_hwcount_cpu_kind_name(out->cpu), cpu_why);
        } else {
            snprintf(out->text, sizeof out->text, "CPU-bound (gp starved: %s)", why);
        }
        return;
    }

    // The GPU is the one working: which part? Each candidate's score is its metric over its threshold.
    {
        uint32_t xform = 0;
        uint32_t fill = 0;
        uint32_t texture = 0;
        uint32_t vertex = 0;
        uint32_t best = 0;
        WlHwVerdictKind kind = WL_HWV_GPU_MIXED;

        if (v->have[WL_HWM_XF_XFRM_PM]) {
            xform = v->m[WL_HWM_XF_XFRM_PM];
            if (v->have[WL_HWM_XF_LIT_PM]) {
                xform += v->m[WL_HWM_XF_LIT_PM];
            }
        }
        xform = ratio(xform, t->xform_pm, 100);
        {
            uint32_t ras = v->have[WL_HWM_RAS_BUSY_PM] ? ratio(v->m[WL_HWM_RAS_BUSY_PM], t->fill_ras_pm, 100) : 0;
            uint32_t out_wait = v->have[WL_HWM_XF_WAIT_OUT_PM]
                                    ? ratio(v->m[WL_HWM_XF_WAIT_OUT_PM], t->fill_wait_out_pm, 100)
                                    : 0;

            fill = ras > out_wait ? ras : out_wait;
        }
        if (v->have[WL_HWM_TX_MEMSTALL_PM]) {
            texture = ratio(v->m[WL_HWM_TX_MEMSTALL_PM], t->texture_stall_pm, 100);
        }
        if (v->have[WL_HWM_TC_MISS_PKT] && v->m[WL_HWM_TC_MISS_PKT] >= t->texture_miss_pkt &&
            v->have[WL_HWM_RAS_BUSY_PM] && v->m[WL_HWM_RAS_BUSY_PM] >= 300) {
            uint32_t score = ratio(v->m[WL_HWM_TC_MISS_PKT], t->texture_miss_pkt, 100);

            if (score > texture) {
                texture = score;
            }
        }
        if (v->have[WL_HWM_VC_STALL_PM]) {
            vertex = ratio(v->m[WL_HWM_VC_STALL_PM], t->vertex_stall_pm, 100);
        }
        if (v->have[WL_HWM_VCM_STALL_PM]) {
            uint32_t score = ratio(v->m[WL_HWM_VCM_STALL_PM], t->vertex_stall_pm, 100);

            if (score > vertex) {
                vertex = score;
            }
        }
        // (a score of 100 is the threshold itself; below it nothing stands out)
        if (xform >= 100 && xform > best) {
            best = xform;
            kind = WL_HWV_GPU_XFORM;
        }
        if (fill >= 100 && fill > best) {
            best = fill;
            kind = WL_HWV_GPU_FILL;
        }
        if (texture >= 100 && texture > best) {
            best = texture;
            kind = WL_HWV_GPU_TEXTURE;
        }
        if (vertex >= 100 && vertex > best) {
            best = vertex;
            kind = WL_HWV_GPU_VERTEX;
        }
        out->kind = kind;
        switch (kind) {
        case WL_HWV_GPU_XFORM:
            snprintf(why, sizeof why, "xfrm %u.%u%% lit %u.%u%%", pm_whole(v->m[WL_HWM_XF_XFRM_PM]),
                     pm_tenth(v->m[WL_HWM_XF_XFRM_PM]), pm_whole(v->m[WL_HWM_XF_LIT_PM]),
                     pm_tenth(v->m[WL_HWM_XF_LIT_PM]));
            break;
        case WL_HWV_GPU_FILL:
            snprintf(why, sizeof why, "ras busy %u.%u%%, xf wait-out %u.%u%%", pm_whole(v->m[WL_HWM_RAS_BUSY_PM]),
                     pm_tenth(v->m[WL_HWM_RAS_BUSY_PM]), pm_whole(v->m[WL_HWM_XF_WAIT_OUT_PM]),
                     pm_tenth(v->m[WL_HWM_XF_WAIT_OUT_PM]));
            break;
        case WL_HWV_GPU_TEXTURE:
            snprintf(why, sizeof why, "tx mem stall %u.%u%%, tc miss %u/ktexel", pm_whole(v->m[WL_HWM_TX_MEMSTALL_PM]),
                     pm_tenth(v->m[WL_HWM_TX_MEMSTALL_PM]), v->m[WL_HWM_TC_MISS_PKT]);
            break;
        case WL_HWV_GPU_VERTEX: {
            uint32_t vc = v->have[WL_HWM_VC_STALL_PM] ? v->m[WL_HWM_VC_STALL_PM] : 0;
            uint32_t vcm = v->have[WL_HWM_VCM_STALL_PM] ? v->m[WL_HWM_VCM_STALL_PM] : 0;
            WlHwMetric m = vc >= vcm ? WL_HWM_VC_STALL_PM : WL_HWM_VCM_STALL_PM;

            snprintf(why, sizeof why, "vertex cache stalls %u.%u%%", pm_whole(v->m[m]), pm_tenth(v->m[m]));
            break;
        }
        default:
            snprintf(why, sizeof why, "gpu wait %u.%u%%", pm_whole(gpu_wait_pm), pm_tenth(gpu_wait_pm));
            if (wait_in_known) {
                append(why, sizeof why, ", xf wait-in %u.%u%%", pm_whole(v->m[WL_HWM_XF_WAIT_IN_PM]),
                       pm_tenth(v->m[WL_HWM_XF_WAIT_IN_PM]));
            }
            append(why, sizeof why, "; no part over its threshold");
            break;
        }
        snprintf(out->text, sizeof out->text, "%s (%s)", wl_hwcount_verdict_name(kind), why);
    }
}

// --- the engine ---------------------------------------------------------------------------------
static void log_line(const WlHwcount *hc, const char *line) {
    if (hc->hw.log != NULL) {
        hc->hw.log(hc->hw.user, line);
    }
}

// Each '\n'-separated line of `text` as a line of its own.
static void log_lines(const WlHwcount *hc, const char *text) {
    char line[LINE_MAX_CHARS + 1];

    while (*text != 0) {
        size_t n = strcspn(text, "\n");
        size_t k = n < LINE_MAX_CHARS ? n : LINE_MAX_CHARS;

        memcpy(line, text, k);
        line[k] = 0;
        log_line(hc, line);
        text += n;
        if (*text == '\n') {
            text++;
        }
    }
}

static void logf_line(const WlHwcount *hc, const char *fmt, ...) WL_PRINTF_FMT(2, 3);
static void logf_line(const WlHwcount *hc, const char *fmt, ...) {
    char line[LINE_MAX_CHARS + 1];
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    log_line(hc, line);
}

static uint64_t now_ticks(const WlHwcount *hc) {
    return hc->hw.ticks != NULL ? hc->hw.ticks(hc->hw.user) : 0;
}

static void push(WlHwcount *hc, WlHwMetric metric, uint32_t value) {
    WlHwSamples *s = &hc->samples[metric];

    s->v[s->n % WL_HWCOUNT_HISTORY] = value;
    s->n++;
}

static bool token_le(uint32_t a, uint32_t b) {
    return (uint16_t)(b - a) < 0x8000u;
}

static void barrier(void) {
    __asm__ __volatile__("" ::: "memory");
}

void wl_hwcount_fifo_sample(WlHwcount *hc) {
    uint32_t fill;

    if (!hc->running || hc->hw.fifo_fill == NULL) {
        return;
    }
    fill = hc->hw.fifo_fill(hc->hw.user);
    if (fill == UINT32_MAX) {
        return;
    }
    hc->fifo_n++;
    hc->fifo_sum += fill;
    if (fill > hc->fifo_max) {
        hc->fifo_max = fill;
    }
    if (fill < hc->fifo_min) {
        hc->fifo_min = fill;
    }
}

static void fifo_tick(void *arg) {
    wl_hwcount_fifo_sample(arg);
}

static void token_hook(void *arg, uint32_t token) {
    wl_hwcount_token_passed(arg, token);
}

WlResult wl_hwcount_start(WlHwcount *hc, const WlHwcountSettings *settings, const WlHwcountHw *hw) {
    uint32_t probe[4];
    uint32_t i;

    if (hc == NULL || settings == NULL || hw == NULL || hw->ticks == NULL || hw->tb_hz == 0) {
        return WL_ERR_ARG;
    }
    memset(hc, 0, sizeof *hc);
    hc->s = *settings;
    wl_hwcount_settings_clamp(&hc->s);
    hc->hw = *hw;
    wl_hwcount_thresholds_default(&hc->thresholds);
    hc->gp_slot0 = 0;
    hc->gp_slot1 = 3;
    hc->gp_mult_x100 = hw->gp_clock_per_tick * 100u;
    hc->fifo_min = UINT32_MAX;
    hc->fifo_cap = 0;
    hc->cpu_ok = hc->s.cpu != 0 && hw->cpu_start != NULL && hw->cpu_read != NULL && hw->cpu_clock_per_tick != 0;
    hc->gp_ok = hc->s.gp != 0 && hw->gp_start != NULL && hw->gp_read != NULL && hw->gp_clock_per_tick != 0;
    if (!hc->s.selftest) {
        hc->gp_checked = true;
    }
    for (i = 0; i < WL_HWCOUNT_CPU_GROUPS; i++) {
        if (hc->s.cpu_groups & (1u << i)) {
            hc->cpu_order[hc->cpu_n++] = (uint8_t)i;
        }
    }
    if (hw->cpu_config != NULL) {
        uint32_t regs[WL_HWCOUNT_CFG_WORDS];
        char text[6u * LINE_MAX_CHARS];

        if (hc->s.l2enhance && hw->l2_enhance != NULL) {
            memset(regs, 0, sizeof regs);
            hw->cpu_config(hw->user, regs);
            wl_hwcount_cpu_config_text(regs, text, sizeof text);
            log_lines(hc, text);
            log_line(hc, hw->l2_enhance(hw->user) ? "l2enhance: 64-byte fetch, miss-under-miss on (our sequence)"
                                                  : "l2enhance: not done (no HID4, or already on)");
        }
        memset(regs, 0, sizeof regs);
        hw->cpu_config(hw->user, regs);
        wl_hwcount_cpu_config_text(regs, text, sizeof text);
        log_lines(hc, text);
        uint32_t differ = 0, first = 0, starts = wl_fpscr_thread_starts(&differ, &first);
        if (starts != 0u) {
            snprintf(text, sizeof text, "cpu config: %u thread starts so far, fpscr %08x%s", (unsigned)starts,
                     (unsigned)first, differ != 0u ? " and others" : " at each");
            log_line(hc, text);
        }
    } else if (hc->s.l2enhance && hw->l2_enhance != NULL) {
        (void)hw->l2_enhance(hw->user);
    }
    if (hc->cpu_ok) { // (a probe: the counters must move)
        hw->cpu_start(hw->user, g_cpu_groups[0].sel, hc->s.threshold);
        hw->cpu_read(hw->user, probe);
        if (hw->cpu_stop != NULL) {
            hw->cpu_stop(hw->user);
        }
    }
    for (i = 0; i < WL_HWCOUNT_MARKS; i++) {
        hc->mark_names[i] = NULL;
    }
    hc->running = true;
    hc->armed = true;
    if (hc->s.timeline && hw->set_token_hook != NULL) {
        hw->set_token_hook(hw->user, token_hook, hc);
    }
    if (hc->s.fifo_hz != 0 && hc->s.timeline && hw->fifo_sampler != NULL) {
        hw->fifo_sampler(hw->user, hc->s.fifo_hz, fifo_tick, hc);
    }
    logf_line(hc, "armed: cpu %s, gp %s, timeline %s, first window after %u frames, a block every %u s",
              hc->cpu_ok ? "on" : "off", hc->gp_ok ? "on" : "off", hc->s.timeline ? "on" : "off", hc->s.first,
              hc->s.seconds);
    return WL_OK;
}

void wl_hwcount_end(WlHwcount *hc) {
    if (!hc->running) {
        return;
    }
    hc->running = false;
    if (hc->hw.fifo_sampler != NULL) {
        hc->hw.fifo_sampler(hc->hw.user, 0, NULL, NULL);
    }
    if (hc->hw.set_token_hook != NULL) {
        hc->hw.set_token_hook(hc->hw.user, NULL, NULL);
    }
    if (hc->hw.cpu_stop != NULL) {
        hc->hw.cpu_stop(hc->hw.user);
    }
    if (hc->hw.gp_stop != NULL) {
        hc->hw.gp_stop(hc->hw.user);
    }
}

static void cpu_pause(WlHwcount *hc) {
    uint32_t p[4];
    uint32_t i;

    if (!hc->cpu_ok) {
        return;
    }
    hc->hw.cpu_read(hc->hw.user, p);
    for (i = 0; i < 4; i++) {
        hc->pmc_acc[i] += wl_hwcount_delta(hc->pmc_mark[i], p[i]);
    }
}

static void cpu_resume(WlHwcount *hc) {
    if (hc->cpu_ok) {
        hc->hw.cpu_read(hc->hw.user, hc->pmc_mark);
    }
}

void wl_hwcount_wait_start(WlHwcount *hc, WlHwWait kind) {
    if (!hc->running || !hc->open || (unsigned)kind >= WL_HWWAIT_COUNT) {
        return;
    }
    if (hc->wait_depth++ == 0) {
        cpu_pause(hc);
        hc->wait_t0 = now_ticks(hc);
    }
}

void wl_hwcount_wait_stop(WlHwcount *hc, WlHwWait kind) {
    if (!hc->running || !hc->open || (unsigned)kind >= WL_HWWAIT_COUNT || hc->wait_depth == 0) {
        return;
    }
    if (--hc->wait_depth == 0) {
        uint64_t now = now_ticks(hc);

        hc->wait_ticks[kind] += now - hc->wait_t0;
        cpu_resume(hc);
    }
}

void wl_hwcount_token_passed(WlHwcount *hc, uint32_t token) {
    uint64_t now;
    uint32_t i;
    uint32_t n = hc->mark_count;

    if (n == 0) {
        return;
    }
    now = now_ticks(hc);
    for (i = 0; i < n && i < WL_HWCOUNT_MARKS; i++) {
        WlHwMark *m = &hc->marks[i];

        if (m->pending && token_le(m->token, token)) {
            m->gpu_tick = now;
            barrier();
            m->pending = 0;
        }
    }
}

void wl_hwcount_mark_at(WlHwcount *hc, uint32_t id) {
    WlHwMark *m;
    uint32_t token;

    if (!hc->running || !hc->open || !hc->s.timeline || hc->hw.mark_token == NULL || hc->mark_count >= WL_HWCOUNT_MARKS) {
        return;
    }
    m = &hc->marks[hc->mark_count];
    m->pending = 0;
    m->id = id < WL_HWCOUNT_MARKS ? id : WL_HWCOUNT_MARKS - 1u;
    m->cpu_tick = now_ticks(hc);
    m->gpu_tick = 0;
    wl_hwcount_fifo_sample(hc);
    token = hc->hw.mark_token(hc->hw.user);
    m->token = token;
    m->fifo = hc->hw.fifo_fill != NULL ? hc->hw.fifo_fill(hc->hw.user) : UINT32_MAX;
    barrier();
    hc->mark_count++;
    barrier();
    m->pending = token != 0 ? 1u : 0u;
}

static void open_window(WlHwcount *hc, uint64_t now) {
    uint32_t window_no = hc->frames - hc->s.first - 1u;
    uint32_t cpu_index = hc->cpu_order[window_no % (hc->cpu_n != 0 ? hc->cpu_n : 1u)];
    const WlHwcpuGroup *cg = &g_cpu_groups[cpu_index];
    const WlHwgpGroup *gg = &g_gp_groups[window_no % WL_HWCOUNT_GP_GROUPS];

    hc->cpu_group = cpu_index;
    hc->gp_group = window_no % WL_HWCOUNT_GP_GROUPS;
    memset(hc->pmc_acc, 0, sizeof hc->pmc_acc);
    memset(hc->pmc_mark, 0, sizeof hc->pmc_mark);
    memset(hc->wait_ticks, 0, sizeof hc->wait_ticks);
    hc->wait_depth = 0;
    hc->gpu_done_ticks = 0;
    if (hc->cpu_ok) {
        hc->hw.cpu_start(hc->hw.user, cg->sel,
                         cg->threshold == WL_HWCOUNT_THRESHOLD_SETTING ? hc->s.threshold : cg->threshold);
    }
    if (hc->gp_ok) {
        hc->hw.gp_start(hc->hw.user, gg, hc->s.vcache != 0);
    }
    hc->fifo_n_prev = hc->fifo_n;
    hc->fifo_sum_prev = hc->fifo_sum;
    hc->fifo_max = 0;
    hc->fifo_min = UINT32_MAX;
    hc->mark_count = 0;
    hc->t_begin = now;
    hc->open = true;
}

static void gp_metrics(WlHwcount *hc, const WlHwWindow *w) {
    const WlHwgpGroup *g = &g_gp_groups[w->gp_group];
    uint64_t gclk = w->ticks * hc->gp_mult_x100 / 100u;
    uint32_t v0 = w->slot[hc->gp_slot0 & 3u];
    uint32_t slot1 = wl_hwcount_gp_perf1_slot(g->perf1) == 3u ? hc->gp_slot1 : wl_hwcount_gp_perf1_slot(g->perf1);
    bool have1 = slot1 != GP_SLOT_NONE;
    uint32_t v1 = have1 ? w->slot[slot1 & 3u] * wl_hwcount_gp_perf1_scale(g->perf1) : 0;

    if (g->kind == WL_HWGP_XFRAS) {
        uint32_t clks = w->slot[1];

        if (clks != 0) {
            uint64_t per_tick_x100 = (uint64_t)clks * 100u / (w->ticks != 0 ? w->ticks : 1u);
            uint64_t dflt = hc->hw.gp_clock_per_tick * 100u;

            push(hc, WL_HWM_RAS_BUSY_PM, ratio(w->slot[0], clks, 1000));
            push(hc, WL_HWM_XF_WAIT_IN_PM, ratio(w->slot[2], clks, 1000));
            push(hc, WL_HWM_XF_WAIT_OUT_PM, ratio(w->slot[3], clks, 1000));
            push(hc, WL_HWM_GP_MHZ_X10, (uint32_t)(((uint64_t)clks * 10u * hc->hw.tb_hz) / (w->ticks != 0 ? w->ticks : 1u) /
                                                  1000000u));
            if (per_tick_x100 * 2u >= dflt && per_tick_x100 <= dflt * 2u) {
                hc->gp_mult_x100 = (uint32_t)per_tick_x100; // (the clock as measured replaces the nominal one)
            }
        }
    } else {
        switch (g->perf0) {
        case P0_XF_WAIT_IN:
            push(hc, WL_HWM_XF_WAIT_IN_PM, (uint32_t)ratio(v0, gclk, 1000));
            break;
        case P0_XF_XFRM_CLKS:
            push(hc, WL_HWM_XF_XFRM_PM, (uint32_t)ratio(v0, gclk, 1000));
            break;
        case P0_XF_LIT_CLKS:
            push(hc, WL_HWM_XF_LIT_PM, (uint32_t)ratio(v0, gclk, 1000));
            break;
        case P0_XF_BOT_CLKS:
            push(hc, WL_HWM_XF_BOT_PM, (uint32_t)ratio(v0, gclk, 1000));
            break;
        case P0_TRIANGLES_PASSED:
            push(hc, WL_HWM_TRIS, v0);
            break;
        case P0_QUAD_NON0CVG:
            push(hc, WL_HWM_QUADS, v0);
            break;
        default:
            break;
        }
        if (have1) {
            switch (g->perf1) {
            case P1_VERTICES:
                push(hc, WL_HWM_VERTS, v1);
                break;
            case P1_TEXELS:
                push(hc, WL_HWM_TEXELS, v1);
                break;
            case P1_TX_MEMSTALL:
                push(hc, WL_HWM_TX_MEMSTALL_PM, (uint32_t)ratio(v1, gclk, 1000));
                break;
            case P1_TX_IDLE:
                push(hc, WL_HWM_TX_IDLE_PM, (uint32_t)ratio(v1, gclk, 1000));
                break;
            case P1_TC_MISS:
                push(hc, WL_HWM_TC_MISS, v1);
                break;
            case P1_VC_ALL_STALLS:
                push(hc, WL_HWM_VC_STALL_PM, (uint32_t)ratio(v1, gclk, 1000));
                break;
            default:
                break;
            }
        }
    }
    if (hc->s.vcache && w->vcache[0] != 0) {
        push(hc, WL_HWM_VCM_MISS_PM, ratio(w->vcache[1], w->vcache[0], 1000));
        push(hc, WL_HWM_VCM_STALL_PM, (uint32_t)ratio(w->vcache[2], gclk, 1000));
    }
}

// The counter (1 to 3) that counts completed instructions in a group, 0 for none.
static uint32_t instr_pmc(const WlHwcpuGroup *g) {
    uint32_t i;

    for (i = 1; i < 4; i++) {
        if (g->sel[i] == 2u) {
            return i;
        }
    }
    return 0;
}

// The counter (0 to 3) that counts the processor's cycles in a group, 4 for none.
static uint32_t cycles_pmc(const WlHwcpuGroup *g) {
    uint32_t i;

    for (i = 0; i < 4; i++) {
        if (g->sel[i] == 1u) {
            return i;
        }
    }
    return 4;
}

static void cpu_metrics(WlHwcount *hc, const WlHwWindow *w) {
    uint32_t cp = cycles_pmc(&g_cpu_groups[w->cpu_group]);
    uint32_t c = cp < 4u ? w->pmc[cp] : 0u;

    if (cp < 4u) {
        push(hc, WL_HWM_CPU_KCYC, c / 1000u);
    }
    switch (w->cpu_group) {
    case 0:
        push(hc, WL_HWM_IPC_M, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_L1D_MISS_PKI, ratio(w->pmc[2], w->pmc[1], 1000));
        push(hc, WL_HWM_BR_MISP_PKI, ratio(w->pmc[3], w->pmc[1], 1000));
        break;
    case 1:
        push(hc, WL_HWM_IC_STALL_PM, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_DC_LOAD_PM, ratio(w->pmc[2], c, 1000));
        push(hc, WL_HWM_DTLB_SEARCH_PM, ratio(w->pmc[3], c, 1000));
        break;
    case 2:
        push(hc, WL_HWM_L2_IMISS_PKC, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_L2_MISS_PKC, ratio(w->pmc[2], c, 1000));
        push(hc, WL_HWM_L2_CASTOUT_PKC, ratio(w->pmc[3], c, 1000));
        break;
    case 3:
        push(hc, WL_HWM_IPC_M, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_BR_LRCTR_PM, ratio(w->pmc[2], c, 1000));
        push(hc, WL_HWM_BR_STALL_PM, ratio(w->pmc[3], c, 1000));
        break;
    case 4:
        push(hc, WL_HWM_IPC_M, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_FP_PM, ratio(w->pmc[2], w->pmc[1], 1000));
        push(hc, WL_HWM_INT_PM, ratio(w->pmc[3], w->pmc[1], 1000));
        break;
    case 5:
        push(hc, WL_HWM_L1I_MISS_PKI, ratio(w->pmc[1], w->pmc[3], 1000));
        push(hc, WL_HWM_L1D_MISS_PKI, ratio(w->pmc[2], w->pmc[3], 1000));
        push(hc, WL_HWM_IPC_M, ratio(w->pmc[3], c, 1000));
        break;
    case 6:
        push(hc, WL_HWM_ITLB_MISS_PKC, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_DTLB_MISS_PKC, ratio(w->pmc[2], c, 1000));
        push(hc, WL_HWM_SNOOP_PKC, ratio(w->pmc[3], c, 1000));
        break;
    case 7:
    case 8:
    case 9: // the threshold event against the L1 data misses of the same window
        push(hc, WL_HWM_IPC_M, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_L1D_MISS_PKI, ratio(w->pmc[2], w->pmc[1], 1000));
        if (w->pmc[2] != 0) {
            push(hc, w->cpu_group == 7 ? WL_HWM_LAT0_PM : w->cpu_group == 8 ? WL_HWM_LAT16_PM : WL_HWM_LAT63_PM,
                 ratio(w->pmc[0], w->pmc[2], 1000));
        }
        break;
    case 10:
        push(hc, WL_HWM_L2_HIT_PKC, ratio(w->pmc[0], c, 1000));
        push(hc, WL_HWM_L1_CASTOUT_PKC, ratio(w->pmc[1], c, 1000));
        push(hc, WL_HWM_L2_MISS_PKC, ratio(w->pmc[2], c, 1000));
        break;
    case 11: // no cycles: shares of the branches the branch unit could not resolve when it met them
        if (w->pmc[0] != 0) {
            push(hc, WL_HWM_BR_OK1_PM, ratio(w->pmc[1], w->pmc[0], 1000));
            push(hc, WL_HWM_BR_OK2_PM, ratio(w->pmc[2], w->pmc[0], 1000));
            push(hc, WL_HWM_BR_MISP4_PM, ratio(w->pmc[3], w->pmc[0], 1000));
        }
        break;
    default:
        push(hc, WL_HWM_DISPATCH_M, ratio(w->pmc[0], c, 1000));
        push(hc, WL_HWM_BR_PKC, ratio((uint64_t)w->pmc[1] + w->pmc[2], c, 1000));
        break;
    }
}

static void close_window(WlHwcount *hc, uint64_t now) {
    WlHwWindow w;
    uint32_t i;
    uint64_t busy;

    memset(&w, 0, sizeof w);
    w.cpu_group = hc->cpu_group;
    w.gp_group = hc->gp_group;
    w.ticks = now - hc->t_begin;
    for (i = 0; i < WL_HWWAIT_COUNT; i++) {
        w.wait_ticks[i] = hc->wait_ticks[i];
    }
    w.gpu_done_ticks = hc->gpu_done_ticks;
    if (hc->cpu_ok) {
        cpu_pause(hc);
        for (i = 0; i < 4; i++) {
            w.pmc[i] = hc->pmc_acc[i];
            hc->raw_pmc[w.cpu_group][i] = w.pmc[i];
            hc->sum_pmc[w.cpu_group][i] += w.pmc[i];
        }
        hc->sum_n[w.cpu_group]++;
    }
    if (hc->gp_ok) {
        hc->hw.gp_read(hc->hw.user, w.slot, w.vcache);
        for (i = 0; i < 4; i++) {
            hc->raw_slot[w.gp_group][i] = w.slot[i];
        }
        for (i = 0; i < 3; i++) {
            hc->raw_vc[i] = w.vcache[i];
        }
    }
    w.fifo_n = hc->fifo_n - hc->fifo_n_prev;
    w.fifo_sum = hc->fifo_sum - hc->fifo_sum_prev;
    w.fifo_max = hc->fifo_max;
    w.fifo_min = hc->fifo_min;

    // The frame
    hc->log_frames++;
    hc->log_ticks += w.ticks;
    if (w.ticks > hc->log_worst_ticks) {
        hc->log_worst_ticks = w.ticks;
    }
    for (i = 0; i < WL_HWWAIT_COUNT; i++) {
        hc->log_wait_ticks[i] += w.wait_ticks[i];
    }
    if (w.gpu_done_ticks != 0) {
        hc->log_gpu_done_ticks += w.gpu_done_ticks;
        hc->log_gpu_done_n++;
    }
    if (w.fifo_n != 0) {
        hc->log_fifo_sum += w.fifo_sum;
        hc->log_fifo_n += w.fifo_n;
        if (w.fifo_max > hc->log_fifo_max) {
            hc->log_fifo_max = w.fifo_max;
        }
    }
    for (i = 0; i < hc->mark_count && i < WL_HWCOUNT_MARKS; i++) {
        const WlHwMark *m = &hc->marks[i];

        if (m->cpu_tick >= hc->t_begin) {
            hc->mark_cpu_sum[m->id] += m->cpu_tick - hc->t_begin;
            hc->mark_n[m->id]++;
            if (!m->pending && m->gpu_tick >= hc->t_begin) {
                hc->mark_gpu_sum[m->id] += m->gpu_tick - hc->t_begin;
                hc->mark_gpu_n[m->id]++;
            }
        }
    }

    // The processor: the cycles must follow the time base (12 a tick) or the counters are not counting.
    if (hc->cpu_ok) {
        uint64_t expect;

        uint32_t cp = cycles_pmc(&g_cpu_groups[w.cpu_group]);
        uint32_t cycles = cp < 4u ? w.pmc[cp] : 0u;

        busy = w.ticks - w.wait_ticks[WL_HWWAIT_GPU] - w.wait_ticks[WL_HWWAIT_DISPLAY];
        expect = busy * hc->hw.cpu_clock_per_tick;
        if (cp == 4u) {
            // (no cycles in the group: kept once another group's windows have shown the counters count)
            if (hc->cpu_instr_n != 0) {
                cpu_metrics(hc, &w);
            }
        } else if (cycles != 0 && (uint64_t)cycles * 10u >= expect * 7u && (uint64_t)cycles * 10u <= expect * 13u) {
            // and the instructions must count: an emulator may count cycles and nothing else, and
            // its zeros would read as an IPC of 0 and no misses. No metric is kept until they have.
            uint32_t ip = instr_pmc(&g_cpu_groups[w.cpu_group]);

            hc->cpu_sane_n++;
            if (ip != 0 && w.pmc[ip] != 0) {
                hc->cpu_instr_n++;
            } else if (ip != 0) {
                hc->cpu_noinstr_n++;
                if (hc->cpu_instr_n == 0 && hc->cpu_noinstr_n >= 2u) {
                    hc->cpu_ok = false;
                    logf_line(hc, "cpu: no counters (cycles count, but instructions read 0 in %u windows)",
                              hc->cpu_noinstr_n);
                }
            }
            if (hc->cpu_ok && hc->cpu_instr_n != 0 && (ip == 0 || w.pmc[ip] != 0)) {
                cpu_metrics(hc, &w);
            }
        } else {
            hc->cpu_insane_n++;
            if (hc->cpu_sane_n == 0 && hc->cpu_insane_n >= 3) {
                hc->cpu_ok = false;
                logf_line(hc, "cpu: no counters (cycles read %u for %u expected)", cycles, (uint32_t)expect);
            }
        }
    }

    // The GPU: a clock that never ticks in the XF/RAS group means the counters are not there.
    if (hc->gp_ok) {
        uint32_t any = w.slot[0] | w.slot[1] | w.slot[2] | w.slot[3] | w.vcache[0] | w.vcache[1] | w.vcache[2];

        hc->gp_windows++;
        if (any != 0) {
            hc->gp_nonzero++;
        }
        if (!hc->gp_checked && hc->gp_windows >= 2u * WL_HWCOUNT_GP_GROUPS && hc->gp_nonzero == 0) {
            hc->gp_ok = false;
            hc->gp_checked = true;
            logf_line(hc, "gp: no counters (every group read zero over %u frames)", hc->gp_windows);
        } else if (any != 0 && !hc->selftest_skip) {
            gp_metrics(hc, &w);
        }
        hc->selftest_skip = false;
    }
}

void wl_hwcount_begin_frame(WlHwcount *hc) {
    uint64_t now;

    if (!hc->running) {
        return;
    }
    now = now_ticks(hc);
    if (hc->open) {
        close_window(hc, now);
        hc->open = false;
        if (hc->next_log == 0) {
            hc->next_log = now + hc->hw.tb_hz * hc->s.seconds;
        } else if (now >= hc->next_log) {
            (void)wl_hwcount_report(hc);
            hc->next_log = now + hc->hw.tb_hz * hc->s.seconds;
        }
    }
    hc->frames++;
    if (hc->frames > hc->s.first) {
        open_window(hc, now);
    }
}

void wl_hwcount_end_frame(WlHwcount *hc) {
    if (!hc->running || !hc->open) {
        return;
    }
    hc->gpu_done_ticks = now_ticks(hc) - hc->t_begin;
    wl_hwcount_fifo_sample(hc);
}

// --- the GPU self-test ----------------------------------------------------------------------------
void wl_hwcount_selftest_start(WlHwcount *hc) {
    static const WlHwgpGroup test = {"selftest", WL_HWGP_PAIR, P0_NONE, P1_VERTICES};
    WlHwgpGroup both = test;

    if (!hc->running || !hc->gp_ok || hc->hw.gp_start == NULL) {
        return;
    }
    both.perf0 = 0; // GX_PERF0_VERTICES
    hc->hw.gp_start(hc->hw.user, &both, false);
    hc->selftest_open = true;
}

void wl_hwcount_selftest_stop(WlHwcount *hc, uint32_t vertices) {
    uint32_t slot[4];
    uint32_t vc[3];
    uint32_t mask = 0;
    uint32_t i;

    if (!hc->running || !hc->selftest_open) {
        return;
    }
    hc->selftest_open = false;
    hc->selftest_skip = true; // (the window in progress now holds this test's configuration)
    hc->hw.gp_read(hc->hw.user, slot, vc);
    for (i = 0; i < 4; i++) {
        if (slot[i] == vertices && vertices != 0) {
            mask |= 1u << i;
        }
    }
    hc->gp_checked = true;
    if (mask == 0) {
        hc->gp_ok = false;
        logf_line(hc, "gp: no counters (drew %u vertices; slots read %u %u %u %u)", vertices, slot[0], slot[1], slot[2],
                  slot[3]);
        return;
    }
    // perf0 (the XF's vertices, which it puts on counters 0 and 1) is the lowest slot that counted;
    // perf1 (the vertex cache's, counter 3 in the SDK) the highest of 2 and 3, or none.
    hc->gp_slot0 = 0;
    hc->gp_slot1 = GP_SLOT_NONE;
    for (i = 0; i < 4; i++) {
        if (mask & (1u << i)) {
            hc->gp_slot0 = i;
            break;
        }
    }
    for (i = 3; i >= 2; i--) {
        if ((mask & (1u << i)) && i != hc->gp_slot0) {
            hc->gp_slot1 = i;
            break;
        }
    }
    logf_line(hc, "gp: counters count (drew %u vertices; slots read %u %u %u %u; perf0 on slot %u, perf1 on slot %d)",
              vertices, slot[0], slot[1], slot[2], slot[3], hc->gp_slot0,
              hc->gp_slot1 == GP_SLOT_NONE ? -1 : (int)hc->gp_slot1);
}

// --- the view and the log ---------------------------------------------------------------------------
void wl_hwcount_view(const WlHwcount *hc, WlHwcountView *v) {
    uint32_t i;

    memset(v, 0, sizeof *v);
    for (i = 0; i < WL_HWM_COUNT; i++) {
        uint32_t n = hc->samples[i].n < WL_HWCOUNT_HISTORY ? hc->samples[i].n : WL_HWCOUNT_HISTORY;

        if (n != 0) {
            v->have[i] = true;
            v->m[i] = wl_hwcount_median(hc->samples[i].v, n);
        }
    }
    if (v->have[WL_HWM_TC_MISS] && v->have[WL_HWM_TEXELS] && v->m[WL_HWM_TEXELS] != 0) {
        v->have[WL_HWM_TC_MISS_PKT] = true;
        v->m[WL_HWM_TC_MISS_PKT] = ratio(v->m[WL_HWM_TC_MISS], v->m[WL_HWM_TEXELS], 1000);
    }
    if (hc->log_frames != 0) {
        v->frame_us = (uint32_t)(hc->log_ticks * 1000000u / hc->hw.tb_hz / hc->log_frames);
        v->gpu_wait_us = (uint32_t)(hc->log_wait_ticks[WL_HWWAIT_GPU] * 1000000u / hc->hw.tb_hz / hc->log_frames);
        v->display_wait_us = (uint32_t)(hc->log_wait_ticks[WL_HWWAIT_DISPLAY] * 1000000u / hc->hw.tb_hz / hc->log_frames);
    }
    v->fifo_mean_pm = UINT32_MAX;
    v->fifo_max_pm = UINT32_MAX;
    if (hc->fifo_cap != 0 && hc->log_fifo_n != 0) {
        v->fifo_mean_pm = ratio(hc->log_fifo_sum / hc->log_fifo_n, hc->fifo_cap, 1000);
        v->fifo_max_pm = ratio(hc->log_fifo_max, hc->fifo_cap, 1000);
    }
}

static void put_pm(char *line, size_t size, const char *label, const WlHwcountView *v, WlHwMetric m) {
    if (v->have[m]) {
        append(line, size, " %s %u.%u%%", label, pm_whole(v->m[m]), pm_tenth(v->m[m]));
    } else {
        append(line, size, " %s -", label);
    }
}

static void put_count(char *line, size_t size, const char *label, const WlHwcountView *v, WlHwMetric m) {
    if (v->have[m]) {
        append(line, size, " %s %u", label, v->m[m]);
    } else {
        append(line, size, " %s -", label);
    }
}

static void put_ms(char *line, size_t size, const char *label, uint64_t ticks, uint64_t tb_hz) {
    uint64_t us = ticks * 1000000u / tb_hz;

    append(line, size, " %s %u.%02u ms", label, (unsigned)(us / 1000u), (unsigned)((us % 1000u) / 10u));
}

uint32_t wl_hwcount_report(WlHwcount *hc) {
    WlHwcountView v;
    WlHwcountVerdict verdict;
    char line[LINE_MAX_CHARS + 1];
    uint32_t lines = 0;
    uint32_t i;

    if (hc->log_frames == 0) {
        return 0;
    }
    wl_hwcount_view(hc, &v);
    hc->log_blocks++;

    line[0] = 0;
    append(line, sizeof line, "block %u: %u frames,", hc->log_blocks, hc->log_frames);
    put_ms(line, sizeof line, "frame", hc->log_ticks / hc->log_frames, hc->hw.tb_hz);
    put_ms(line, sizeof line, "(worst", hc->log_worst_ticks, hc->hw.tb_hz);
    append(line, sizeof line, "), cpu waits:");
    put_ms(line, sizeof line, "gpu", hc->log_wait_ticks[WL_HWWAIT_GPU] / hc->log_frames, hc->hw.tb_hz);
    put_ms(line, sizeof line, "display", hc->log_wait_ticks[WL_HWWAIT_DISPLAY] / hc->log_frames, hc->hw.tb_hz);
    if (hc->log_gpu_done_n != 0) {
        put_ms(line, sizeof line, "| gpu done at", hc->log_gpu_done_ticks / hc->log_gpu_done_n, hc->hw.tb_hz);
    }
    log_line(hc, line);
    lines++;

    if (hc->s.cpu) {
        if (!hc->cpu_ok) {
            log_line(hc, "cpu: no counters");
        } else {
            line[0] = 0;
            append(line, sizeof line, "cpu:");
            if (v.have[WL_HWM_IPC_M]) {
                append(line, sizeof line, " ipc %u.%02u", v.m[WL_HWM_IPC_M] / 1000u, (v.m[WL_HWM_IPC_M] % 1000u) / 10u);
            } else {
                append(line, sizeof line, " ipc -");
            }
            put_count(line, sizeof line, "| L1D miss/ki", &v, WL_HWM_L1D_MISS_PKI);
            put_pm(line, sizeof line, "load", &v, WL_HWM_DC_LOAD_PM);
            put_count(line, sizeof line, "| L1I miss/ki", &v, WL_HWM_L1I_MISS_PKI);
            put_pm(line, sizeof line, "fetch", &v, WL_HWM_IC_STALL_PM);
            put_count(line, sizeof line, "| L2 miss/kc", &v, WL_HWM_L2_MISS_PKC);
            put_count(line, sizeof line, "I-miss/kc", &v, WL_HWM_L2_IMISS_PKC);
            put_count(line, sizeof line, "castout/kc", &v, WL_HWM_L2_CASTOUT_PKC);
            log_line(hc, line);
            lines++;
            line[0] = 0;
            append(line, sizeof line, "cpu:");
            put_count(line, sizeof line, "br mispredict/ki", &v, WL_HWM_BR_MISP_PKI);
            put_pm(line, sizeof line, "stall", &v, WL_HWM_BR_STALL_PM);
            put_pm(line, sizeof line, "lr/cr", &v, WL_HWM_BR_LRCTR_PM);
            put_pm(line, sizeof line, "| fp", &v, WL_HWM_FP_PM);
            put_pm(line, sizeof line, "int", &v, WL_HWM_INT_PM);
            put_pm(line, sizeof line, "| dtlb search", &v, WL_HWM_DTLB_SEARCH_PM);
            put_count(line, sizeof line, "itlb miss/kc", &v, WL_HWM_ITLB_MISS_PKC);
            put_count(line, sizeof line, "| kcycles", &v, WL_HWM_CPU_KCYC);
            log_line(hc, line);
            lines++;
            if (hc->s.cpu_groups & ~WL_HWCOUNT_CPU_GROUPS_DEFAULT) { // (the opt-in groups')
                line[0] = 0;
                append(line, sizeof line, "cpu: L1D misses over 0/16/63 cyc");
                put_pm(line, sizeof line, "", &v, WL_HWM_LAT0_PM);
                put_pm(line, sizeof line, "", &v, WL_HWM_LAT16_PM);
                put_pm(line, sizeof line, "", &v, WL_HWM_LAT63_PM);
                put_count(line, sizeof line, "| L2 hit/kc", &v, WL_HWM_L2_HIT_PKC);
                put_count(line, sizeof line, "L1 castout/kc", &v, WL_HWM_L1_CASTOUT_PKC);
                put_pm(line, sizeof line, "| unresolved br ok1", &v, WL_HWM_BR_OK1_PM);
                put_pm(line, sizeof line, "ok2", &v, WL_HWM_BR_OK2_PM);
                put_pm(line, sizeof line, "pmc4-8", &v, WL_HWM_BR_MISP4_PM);
                if (v.have[WL_HWM_DISPATCH_M]) {
                    append(line, sizeof line, " | dispatch %u.%02u", v.m[WL_HWM_DISPATCH_M] / 1000u,
                           (v.m[WL_HWM_DISPATCH_M] % 1000u) / 10u);
                }
                put_count(line, sizeof line, "br/kc", &v, WL_HWM_BR_PKC);
                log_line(hc, line);
                lines++;
            }
        }
    }
    if (hc->s.gp) {
        if (!hc->gp_ok) {
            log_line(hc, "gp: no counters");
        } else {
            line[0] = 0;
            append(line, sizeof line, "gp:");
            put_pm(line, sizeof line, "xf wait-in", &v, WL_HWM_XF_WAIT_IN_PM);
            put_pm(line, sizeof line, "wait-out", &v, WL_HWM_XF_WAIT_OUT_PM);
            put_pm(line, sizeof line, "| ras busy", &v, WL_HWM_RAS_BUSY_PM);
            put_pm(line, sizeof line, "| xfrm", &v, WL_HWM_XF_XFRM_PM);
            put_pm(line, sizeof line, "lit", &v, WL_HWM_XF_LIT_PM);
            put_pm(line, sizeof line, "bot", &v, WL_HWM_XF_BOT_PM);
            if (v.have[WL_HWM_GP_MHZ_X10]) {
                append(line, sizeof line, " | clk %u.%u MHz", v.m[WL_HWM_GP_MHZ_X10] / 10u, v.m[WL_HWM_GP_MHZ_X10] % 10u);
            }
            log_line(hc, line);
            lines++;
            line[0] = 0;
            append(line, sizeof line, "gp:");
            put_count(line, sizeof line, "verts", &v, WL_HWM_VERTS);
            put_count(line, sizeof line, "tris", &v, WL_HWM_TRIS);
            put_count(line, sizeof line, "quads", &v, WL_HWM_QUADS);
            put_count(line, sizeof line, "texels", &v, WL_HWM_TEXELS);
            put_count(line, sizeof line, "| tc miss/ktexel", &v, WL_HWM_TC_MISS_PKT);
            put_pm(line, sizeof line, "tx stall", &v, WL_HWM_TX_MEMSTALL_PM);
            put_pm(line, sizeof line, "idle", &v, WL_HWM_TX_IDLE_PM);
            put_pm(line, sizeof line, "| vc stall", &v, WL_HWM_VC_STALL_PM);
            put_pm(line, sizeof line, "vcache miss", &v, WL_HWM_VCM_MISS_PM);
            log_line(hc, line);
            lines++;
        }
    }
    // (the sampler's periods skipped in the block: its interrupt late, the next period due already)
    uint32_t late_now = hc->hw.fifo_late != NULL ? hc->hw.fifo_late(hc->hw.user) : 0u;
    uint32_t late = late_now - hc->log_fifo_late_seen;
    hc->log_fifo_late_seen = late_now;
    if (v.fifo_mean_pm != UINT32_MAX) {
        logf_line(hc, "fifo: mean %u.%u%% max %u.%u%% of %u bytes (%u samples, %u late)", pm_whole(v.fifo_mean_pm),
                  pm_tenth(v.fifo_mean_pm), pm_whole(v.fifo_max_pm), pm_tenth(v.fifo_max_pm), hc->fifo_cap,
                  hc->log_fifo_n, (unsigned)late);
        lines++;
    } else if (hc->log_fifo_n != 0) {
        logf_line(hc, "fifo: %u samples, %u late, size unknown", hc->log_fifo_n, (unsigned)late);
        lines++;
    }
    line[0] = 0;
    for (i = 0; i < WL_HWCOUNT_MARKS; i++) {
        if (hc->mark_n[i] == 0) {
            continue;
        }
        if (line[0] == 0) {
            append(line, sizeof line, "marks (ms into the frame, cpu/gpu):");
        }
        if (hc->mark_names[i] != NULL) {
            append(line, sizeof line, " %s", hc->mark_names[i]);
        } else {
            append(line, sizeof line, " #%u", i);
        }
        {
            uint64_t cpu_us = hc->mark_cpu_sum[i] / hc->mark_n[i] * 1000000u / hc->hw.tb_hz;

            append(line, sizeof line, " %u.%u", (unsigned)(cpu_us / 1000u), (unsigned)((cpu_us % 1000u) / 100u));
        }
        if (hc->mark_gpu_n[i] != 0) {
            uint64_t gpu_us = hc->mark_gpu_sum[i] / hc->mark_gpu_n[i] * 1000000u / hc->hw.tb_hz;

            append(line, sizeof line, "/%u.%u", (unsigned)(gpu_us / 1000u), (unsigned)((gpu_us % 1000u) / 100u));
        } else {
            append(line, sizeof line, "/-");
        }
        if (strlen(line) > LINE_MAX_CHARS - 24u) {
            log_line(hc, line);
            lines++;
            line[0] = 0;
        }
    }
    if (line[0] != 0) {
        log_line(hc, line);
        lines++;
    }
    if (hc->s.raw) {
        for (i = 0; i < WL_HWCOUNT_CPU_GROUPS; i++) {
            logf_line(hc, "raw cpu %s: %u %u %u %u", g_cpu_groups[i].name, hc->raw_pmc[i][0], hc->raw_pmc[i][1],
                      hc->raw_pmc[i][2], hc->raw_pmc[i][3]);
            lines++;
        }
        for (i = 0; i < WL_HWCOUNT_GP_GROUPS; i++) {
            logf_line(hc, "raw gp %s: %u %u %u %u", g_gp_groups[i].name, hc->raw_slot[i][0], hc->raw_slot[i][1],
                      hc->raw_slot[i][2], hc->raw_slot[i][3]);
            lines++;
        }
        logf_line(hc, "raw vcache: check %u miss %u stall %u", hc->raw_vc[0], hc->raw_vc[1], hc->raw_vc[2]);
        lines++;
        for (i = 0; i < WL_HWCOUNT_CPU_GROUPS; i++) {
            if (hc->sum_n[i] != 0) {
                logf_line(hc, "sum cpu %s %u: %llu %llu %llu %llu", g_cpu_groups[i].name, hc->sum_n[i],
                          (unsigned long long)hc->sum_pmc[i][0], (unsigned long long)hc->sum_pmc[i][1],
                          (unsigned long long)hc->sum_pmc[i][2], (unsigned long long)hc->sum_pmc[i][3]);
                lines++;
            }
        }
    }
    wl_hwcount_verdict(&v, &hc->thresholds, &verdict);
    logf_line(hc, "verdict: %s", verdict.text);
    lines++;

    // a new period
    memset(hc->samples, 0, sizeof hc->samples);
    memset(hc->sum_pmc, 0, sizeof hc->sum_pmc);
    memset(hc->sum_n, 0, sizeof hc->sum_n);
    hc->log_frames = 0;
    hc->log_ticks = 0;
    hc->log_worst_ticks = 0;
    memset(hc->log_wait_ticks, 0, sizeof hc->log_wait_ticks);
    hc->log_gpu_done_ticks = 0;
    hc->log_gpu_done_n = 0;
    hc->log_fifo_sum = 0;
    hc->log_fifo_n = 0;
    hc->log_fifo_max = 0;
    memset(hc->mark_cpu_sum, 0, sizeof hc->mark_cpu_sum);
    memset(hc->mark_gpu_sum, 0, sizeof hc->mark_gpu_sum);
    memset(hc->mark_n, 0, sizeof hc->mark_n);
    memset(hc->mark_gpu_n, 0, sizeof hc->mark_gpu_n);
    return lines;
}
