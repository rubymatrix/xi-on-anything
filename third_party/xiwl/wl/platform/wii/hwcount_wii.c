// SPDX-License-Identifier: MIT
// The Wii's machine for hwcount.h: the Broadway's performance monitor and GX's counters.
//
// The performance monitor (IBM Broadway RISC Microprocessor User's Manual 1.0, chapter 11; table
// 11-1, page 334): MMCR0 (SPR 952) and MMCR1 (956) select the events, PMC1 to PMC4 (953, 954, 957,
// 958) count them. Libogc runs in supervisor mode, so the supervisor SPRs are used (the U* copies,
// 936 to 942, are read-only). Writing MMCR0 with DIS (bit 0) freezes the counters (section 11.3:
// counting off whatever MSR[PR] and MSR[PM] are); they are zeroed and MMCR1 set while frozen,
// then MMCR0 with the events starts them with DP, DU, DMS and DMR 0 (counting in every state) and
// no interrupt (ENINT 0, so a counter that reaches bit 0, 2^31, only sets it and counts on:
// section 11.2.1.5; the engine's deltas are modulo 2^32, a window under 5.8 s of busy cycles). The
// RVL SDK's OSInit zeroes MMCR0, MMCR1 and the four counters the same way. Dolphin keeps the SPRs
// as plain registers, so there they read back what was written and count nothing; the engine's
// self-test sees that.
//
// The processor's configuration (cpu_config) is read once when armed: HID0, HID2, HID4, L2CR, MSR,
// FPSCR, the GQRs and ICTC, with the FP self-test (frsp_test). HID4 (SPR 1011, Broadway manual 2.1.2.5, table 2-8) holds the L2's fetch
// mode, the bus pipeline depth and miss-under-miss: the SDK's OSInit and libogc's PPCEarlyInit
// both write 0x83900000 (32-byte fetch, depth 2, hit-under-miss only). "l2enhance 1" in
// hwcount.txt, and the runtime's boot by default, put the L2 in the 64-byte fetch mode with
// miss-under-miss by our own sequence (wl_platform_cpu_tune below; hwcount.h lists its steps and
// the manual's rules), not libogc's L2Enhance: that one keeps the interrupts off through an 88 MB
// flush, invalidates with power management on, and patches the loader's stub with a cache-inhibited
// store the L2's copy never sees. The 128-byte mode is not offered: it cannot run with the locked
// cache's DMA (table 2-8).
//
// The GPU's counters: each unit's event selection is written through the FIFO here, with the
// values wl_hwcount_gp_regs gives (the Dolphin SDK's), and not by libogc's GX_SetGPMetric: libogc
// gives the XF's and the texture unit's metrics their neighbour's value (its XF_WAIT_IN selects
// the wait-out event, its TEXELS the texture unit's idle clocks: see hwcount.c), and it switches
// off only the unit of the metric it last set, so GX_InitXfRasMetric's rasterizer and XF events
// stayed on through the groups after it. Here every unit is written for every group. The counters
// are cleared by a register write (GX_ClearGPMetric) and read from the command processor's
// registers (libogc's GX_ReadGPMetric never stores through its second pointer). The addresses are
// the Dolphin SDK's (GXReadGPMetric, GXReadXfRasMetric, GXReadVCacheMetric):
//   0xCC000040/42  counter 0 (low half, high half)   perf0; RAS busy in the XF/RAS set
//   0xCC000044/46  counter 1                         clocks in the XF/RAS set
//   0xCC000048/4A  counter 2                         XF wait-in; memory request metrics
//   0xCC00004C/4E  counter 3                         perf1 (texture unit, vertex cache); XF wait-out
//   0xCC000050/52  vertex cache checks, 54/56 misses, 58/5A stalls (GXSetVCacheMetric selects;
//                  libogc's GX_SetVCacheMetric is empty, so it is written here too)
//   0xCC000030/32  FIFO read/write distance (bytes the GP has yet to read)
#include <string.h>

#include <ogc/cache.h>
#include <ogc/gx.h>
#include <ogc/irq.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/system.h>
#include <tuxedo/ppc/clock.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/ppc/spr.h>
#include <tuxedo/tick.h>

#include "gx_wii_internal.h"
#include "wl/platform/hwcount.h"
#include "wl/platform/platform.h" // (wl_platform_l2_enhance)

// The metric numbers hwcount.c uses are libogc's.
_Static_assert(GX_PERF0_XF_WAIT_IN == 3 && GX_PERF0_XF_XFRM_CLKS == 5 && GX_PERF0_XF_LIT_CLKS == 6 &&
                   GX_PERF0_XF_BOT_CLKS == 7 && GX_PERF0_TRIANGLES_PASSED == 13 && GX_PERF0_QUAD_NON0CVG == 28 &&
                   GX_PERF0_NONE == 35,
               "hwcount.c's GX_PERF0 numbers");
_Static_assert(GX_PERF1_TEXELS == 0 && GX_PERF1_TX_IDLE == 1 && GX_PERF1_TX_MEMSTALL == 3 && GX_PERF1_TC_MISS == 8 &&
                   GX_PERF1_VC_ALL_STALLS == 15 && GX_PERF1_VERTICES == 16 && GX_PERF1_NONE == 22,
               "hwcount.c's GX_PERF1 numbers");

#define CP_BASE 0xCC000000u
#define CP_SLOT0 0x40u
#define CP_VCACHE 0x50u
#define CP_FIFO_DISTANCE 0x30u

static inline uint16_t cp16(uint32_t offset) {
    return *(volatile uint16_t *)(CP_BASE + offset);
}

// A counter of two 16-bit halves, read again if the high half moved between the reads.
static uint32_t cp32(uint32_t lo_offset) {
    uint16_t hi = cp16(lo_offset + 2u);
    uint16_t lo = cp16(lo_offset);
    uint16_t hi2 = cp16(lo_offset + 2u);

    if (hi != hi2) {
        lo = cp16(lo_offset);
        hi = cp16(lo_offset + 2u);
    }
    return ((uint32_t)hi << 16) | lo;
}

static uint64_t wii_ticks(void *user) {
    (void)user;
    return gettime();
}

static void wii_cpu_start(void *user, const uint8_t sel[4], uint32_t threshold) {
    (void)user;
    PPCMtspr(MMCR0, WL_HWCOUNT_MMCR0_DIS); // frozen
    PPCMtspr(PMC1, 0);
    PPCMtspr(PMC2, 0);
    PPCMtspr(PMC3, 0);
    PPCMtspr(PMC4, 0);
    PPCMtspr(MMCR1, wl_hwcount_mmcr1(sel));
    PPCMtspr(MMCR0, wl_hwcount_mmcr0(sel, threshold)); // counting
    __asm__ __volatile__("isync" ::: "memory");
}

static void wii_cpu_read(void *user, uint32_t pmc[4]) {
    (void)user;
    pmc[0] = PPCMfspr(PMC1);
    pmc[1] = PPCMfspr(PMC2);
    pmc[2] = PPCMfspr(PMC3);
    pmc[3] = PPCMfspr(PMC4);
}

static void wii_cpu_stop(void *user) {
    (void)user;
    PPCMtspr(MMCR0, WL_HWCOUNT_MMCR0_DIS);
    PPCMtspr(MMCR1, 0);
}

// frsp. of 2^-130 (a single denormal result) with FPSCR NI as `ni`, the caller's FPSCR put back: the
// result's single bits, CR1 (FX FEX VX OX) and the FPSCR after. NI 1 returns such a result as 0,
// detected before rounding (Broadway manual table 2-25 note 1, p84); the table does not say whether
// UX, XX or FX are set then, which recomp_types.h's PC=24 fast path counts on (FX for an inexact
// underflow): this settles it on the console.
static void frsp_test(uint32_t ni, uint32_t *result, uint32_t *cr1, uint32_t *fpscr_after) {
    union {
        double d;
        uint64_t u;
    } saved, set, after;
    volatile double x = 0x1p-130;
    double in = x;
    float r;
    uint32_t cr;

    __asm__ __volatile__("mffs %0" : "=f"(saved.d));
    set.u = ni != 0u ? WL_FPSCR_NI_BIT : 0u;
    __asm__ __volatile__("mtfsf 0xff,%0" : : "f"(set.d));
    __asm__ __volatile__("frsp. %0,%3\n\t"
                         "mfcr %1\n\t"
                         "mffs %2"
                         : "=&f"(r), "=r"(cr), "=&f"(after.d)
                         : "f"(in)
                         : "cr1");
    __asm__ __volatile__("mtfsf 0xff,%0" : : "f"(saved.d));
    memcpy(result, &r, sizeof *result);
    *cr1 = (cr >> 24) & 15u;
    *fpscr_after = (uint32_t)after.u;
}

static void wii_cpu_config(void *user, uint32_t regs[]) {
    union {
        double d;
        uint32_t w[2];
    } fpscr;

    (void)user;
    regs[WL_HWCOUNT_CFG_HID0] = PPCMfspr(HID0);
    regs[WL_HWCOUNT_CFG_HID2] = PPCMfspr(HID2);
    regs[WL_HWCOUNT_CFG_HID4] = PPCMfspr(HID4);
    regs[WL_HWCOUNT_CFG_L2CR] = PPCMfspr(L2CR);
    regs[WL_HWCOUNT_CFG_MSR] = PPCMfmsr();
    __asm__ __volatile__("mffs %0" : "=f"(fpscr.d));
    regs[WL_HWCOUNT_CFG_FPSCR] = fpscr.w[1];
    regs[WL_HWCOUNT_CFG_GQR0 + 0] = PPCMfspr(GQR0);
    regs[WL_HWCOUNT_CFG_GQR0 + 1] = PPCMfspr(GQR1);
    regs[WL_HWCOUNT_CFG_GQR0 + 2] = PPCMfspr(GQR2);
    regs[WL_HWCOUNT_CFG_GQR0 + 3] = PPCMfspr(GQR3);
    regs[WL_HWCOUNT_CFG_GQR0 + 4] = PPCMfspr(GQR4);
    regs[WL_HWCOUNT_CFG_GQR0 + 5] = PPCMfspr(GQR5);
    regs[WL_HWCOUNT_CFG_GQR0 + 6] = PPCMfspr(GQR6);
    regs[WL_HWCOUNT_CFG_GQR0 + 7] = PPCMfspr(GQR7);
    uint32_t ictc;
    __asm__ __volatile__("mfspr %0,1019" : "=r"(ictc)); // ICTC (Broadway manual 2.1.2.7 p71)
    regs[WL_HWCOUNT_CFG_ICTC] = ictc;
    uint32_t cr_ni1, cr_ni0;
    frsp_test(1u, &regs[WL_HWCOUNT_CFG_FP_NI1], &cr_ni1, &regs[WL_HWCOUNT_CFG_FP_NI1_FPSCR]);
    frsp_test(0u, &regs[WL_HWCOUNT_CFG_FP_NI0], &cr_ni0, &regs[WL_HWCOUNT_CFG_FP_NI0_FPSCR]);
    regs[WL_HWCOUNT_CFG_FP_TEST] = 0x80000000u | cr_ni1 | (cr_ni0 << 4);
}

// ---- The processor's configuration at boot (hwcount.h, WlCpuTune) -----------------------------------
// IBM bit n of a register (bit 0 the most significant).
#define IBM(n) (1u << (31u - (n)))
// HID0 (Broadway manual table 2-4 p58-62), HID4 (table 2-8 p64-65), L2CR (table 9-2 p318).
#define WL_HID0_DPM IBM(11)
#define WL_HID0_ICE IBM(16)
#define WL_HID0_SPD IBM(22)
#define WL_HID0_DCFA IBM(25)
#define WL_HID4_H4A IBM(0)          // reads 1, written 1
#define WL_HID4_L2FM (3u << 29)     // bits 1-2
#define WL_HID4_L2FM_64 (1u << 29)  // 01: 64-byte fetch
#define WL_HID4_BIT5 IBM(5)         // reserved (libogc's "BCO")
#define WL_HID4_L2MUM IBM(10)
#define WL_L2CR_L2E IBM(0)
#define WL_L2CR_L2I IBM(10)
#define WL_L2CR_L2WT IBM(12)
#define WL_L2CR_L2IP IBM(31)
// L2IP is polled at most this often (~32K cycles expected, 9.1.4; a poll is a few cycles): a bound so an
// emulator that never clears it cannot hang the boot.
#define L2IP_POLLS 1000000u
#define MEM1_BYTES 0x01800000u
#define MEM2_BYTES 0x04000000u

static uint32_t ticks_ns(uint64_t ticks) {
    uint64_t ns = ticks * 1000000000ull / PPC_TIMER_CLOCK;
    return ns > UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}

// HID0 written between a sync and an isync (as libogc's ICEnable/ICFlashInvalidate, cache_asm.S).
static void hid0_write(uint32_t v) {
    __asm__ __volatile__("sync\n\tmtspr 1008,%0\n\tisync" : : "r"(v) : "memory");
}

// Step 1: L2CR[L2WT] set with the interrupts and the L1 I-cache off around the write (9.1.3: "the L2
// cache can be reconfigured by a similar sequence").
static uint64_t l2_write_through(uint32_t hid0, uint32_t l2cr) {
    uint32_t level = IRQ_Disable();
    uint64_t t0 = gettime();
    __asm__ __volatile__("sync\n\t"
                         "mtspr 1008,%[noice]\n\t"
                         "isync\n\t"
                         "mtspr 1017,%[wt]\n\t"
                         "sync\n\t"
                         "mtspr 1008,%[hid0]\n\t"
                         "isync"
                         :
                         : [noice] "r"(hid0 & ~WL_HID0_ICE), [wt] "r"(l2cr | WL_L2CR_L2WT), [hid0] "r"(hid0)
                         : "memory");
    uint64_t t1 = gettime();
    IRQ_Restore(level);
    return t1 - t0;
}

// Step 3, with the interrupts off (the caller's): one asm block, no load or store between the L2's
// disable and its enable (9.1.4: "a tight uninterruptable software loop ... so that an L1 data cache miss
// cannot occur"). Returns the L2IP polls (L2IP_POLLS: it never cleared).
static uint32_t l2_switch(uint32_t hid0, uint32_t l2cr, uint32_t hid4) {
    uint32_t polls, t;
    uint32_t l2_off = l2cr & ~(WL_L2CR_L2E | WL_L2CR_L2I);  // still write-through
    uint32_t l2_on = (l2_off & ~WL_L2CR_L2WT) | WL_L2CR_L2E; // copy-back again

    __asm__ __volatile__(
        // 9.1.3 step 1 / 9.1.4: dynamic power management off for the invalidate
        "sync\n\t"
        "mtspr 1008,%[nodpm]\n\t"
        "isync\n\t"
        // 9.1.4 step 1: sync, L2E 0, sync
        "sync\n\t"
        "mtspr 1017,%[off]\n\t"
        "sync\n\t"
        // step 2: L2I; step 3: poll L2IP
        "mtspr 1017,%[inv]\n\t"
        "li %[n],0\n"
        "1:\n\t"
        "mfspr %[t],1017\n\t"
        "addi %[n],%[n],1\n\t"
        "andi. %[t],%[t],1\n\t"
        "beq 2f\n\t"
        "cmplw %[n],%[lim]\n\t"
        "blt 1b\n"
        "2:\n\t"
        "mtspr 1017,%[off]\n\t"
        "sync\n\t"
        // table 2-8's note: L2FM and L2MUM set before the L2 is enabled
        "mtspr 1011,%[hid4]\n\t"
        "isync\n\t"
        // 9.1.3 steps 3-6: the L1 I-cache off while L2CR takes L2E, then HID0 as it was
        "mtspr 1008,%[noice]\n\t"
        "isync\n\t"
        "mtspr 1017,%[on]\n\t"
        "sync\n\t"
        "mtspr 1008,%[hid0]\n\t"
        "isync"
        : [n] "=&b"(polls), [t] "=&r"(t)
        : [nodpm] "r"(hid0 & ~WL_HID0_DPM), [noice] "r"(hid0 & ~(WL_HID0_DPM | WL_HID0_ICE)), [hid0] "r"(hid0),
          [off] "r"(l2_off), [inv] "r"(l2_off | WL_L2CR_L2I), [on] "r"(l2_on), [hid4] "r"(hid4),
          [lim] "r"(L2IP_POLLS)
        : "cr0", "memory");
    (void)t;
    return polls;
}

// Step 4: the stub patched through the caches, then the manual's sequence for written code (3.x p128)
// over the whole stub: dcbst pushes each line to memory and drops the L2's copy (9.1.1.1 p316), icbi the
// L1 I-cache's.
static void stub_patch(WlCpuTuneReport *r) {
    uint32_t *stub = (uint32_t *)WL_CPU_STUB_ADDR;
    uint32_t first = 0;

    r->stub_patched = wl_cpu_stub_patch(stub, WL_CPU_STUB_WORDS, &first);
    if (r->stub_patched > 0) {
        r->stub_first = WL_CPU_STUB_ADDR + 4u * first;
        for (uint32_t a = WL_CPU_STUB_ADDR; a < WL_CPU_STUB_END; a += 32u) {
            __asm__ __volatile__("dcbst 0,%0" : : "r"(a) : "memory");
        }
        __asm__ __volatile__("sync" : : : "memory");
        for (uint32_t a = WL_CPU_STUB_ADDR; a < WL_CPU_STUB_END; a += 32u) {
            __asm__ __volatile__("icbi 0,%0" : : "r"(a) : "memory");
        }
        __asm__ __volatile__("sync\n\tisync" : : : "memory");
    }
}

// What is left of the stub's HID4 writes, through the caches and from memory.
static void stub_check(WlCpuTuneReport *r) {
    r->stub_left_cached = wl_cpu_stub_count((const uint32_t *)WL_CPU_STUB_ADDR, WL_CPU_STUB_WORDS);
    r->stub_left_memory = wl_cpu_stub_count((const uint32_t *)(WL_CPU_STUB_ADDR | 0x40000000u), WL_CPU_STUB_WORDS);
}

static bool l2_fast_ours(const WlCpuTune *tune, WlCpuTuneReport *r) {
    uint32_t hid0 = PPCMfspr(HID0);
    uint32_t l2cr = PPCMfspr(L2CR);
    uint32_t hid4 = (r->hid4_before | WL_HID4_H4A | WL_HID4_L2FM_64 | WL_HID4_L2MUM) & ~WL_HID4_BIT5;

    if ((l2cr & WL_L2CR_L2E) == 0) {
        r->l2_off = true;
        return false;
    }
    if (tune->l2_bco) {
        hid4 |= WL_HID4_BIT5;
    }
    // (the interrupts are off three times, each short: the longest is reported; AI's next DMA must be
    // set before the current one ends, and OS guide 7 p41 allows 100 us)
    uint64_t wt_ticks = l2_write_through(hid0, l2cr);
    uint64_t t0 = gettime();
    DCStoreRangeNoSync((void *)0x80000000u, MEM1_BYTES);
    DCStoreRangeNoSync((void *)0x90000000u, MEM2_BYTES);
    __asm__ __volatile__("sync" : : : "memory");
    uint64_t t1 = gettime();
    r->sweep_us = ticks_ns(t1 - t0) / 1000u;
    uint32_t level = IRQ_Disable();
    hid0 = PPCMfspr(HID0); // (as an interrupt handler may have left it: none writes it)
    l2cr = PPCMfspr(L2CR);
    uint64_t t2 = gettime();
    r->polls = l2_switch(hid0, l2cr, hid4);
    uint64_t t3 = gettime();
    IRQ_Restore(level);
    uint32_t longest = ticks_ns(t3 - t2 > wt_ticks ? t3 - t2 : wt_ticks);
    r->irq_off_ns = longest > r->irq_off_ns ? longest : r->irq_off_ns;
    r->invalidate_timeout = r->polls >= L2IP_POLLS;
    stub_patch(r);
    return true;
}

// libogc's L2Enhance as card 29 ran it (switch l2libogc): it nops the stub's first HID4 write.
static void l2_fast_libogc(WlCpuTuneReport *r) {
    int32_t before = wl_cpu_stub_count((const uint32_t *)WL_CPU_STUB_ADDR, WL_CPU_STUB_WORDS);

    r->stub_patched = before > 0 ? 1 : before;
    if (r->stub_patched == 1) {
        uint32_t *stub = (uint32_t *)WL_CPU_STUB_ADDR;
        for (uint32_t i = 3; i < WL_CPU_STUB_WORDS; i++) {
            if ((stub[i] & 0xFC1FFFFFu) == 0x7C13FBA6u) {
                r->stub_first = WL_CPU_STUB_ADDR + 4u * i;
                break;
            }
        }
    }
    uint32_t level = IRQ_Disable(); // (L2Enhance's own critical section nests in it: the time is the whole)
    uint64_t t0 = gettime();
    L2Enhance();
    uint64_t t1 = gettime();
    IRQ_Restore(level);
    uint32_t span = ticks_ns(t1 - t0);
    r->irq_off_ns = span > r->irq_off_ns ? span : r->irq_off_ns;
}

bool wl_platform_cpu_tune(const WlCpuTune *tune, WlCpuTuneReport *report) {
    WlCpuTuneReport r;

    memset(&r, 0, sizeof r);
    r.stub_patched = -1;
    r.hid0_before = PPCMfspr(HID0);
    r.hid4_before = PPCMfspr(HID4);
    if (tune == NULL || (r.hid4_before & WL_HID4_H4A) == 0) {
        r.hid0_after = r.hid0_before;
        r.hid4_after = r.hid4_before;
        if (report != NULL) {
            *report = r;
        }
        return false;
    }
    r.done = true;
    // HID0 first (table 2-4): DCFA cleared unless kept, SPD cleared only on request
    uint32_t hid0 = r.hid0_before;
    if (!tune->dcfa_keep) {
        hid0 &= ~WL_HID0_DCFA;
    }
    if (tune->spd0) {
        hid0 &= ~WL_HID0_SPD;
    }
    if (hid0 != r.hid0_before) {
        uint32_t level = IRQ_Disable();
        uint64_t t0 = gettime();
        hid0_write(hid0);
        uint64_t t1 = gettime();
        IRQ_Restore(level);
        r.irq_off_ns = ticks_ns(t1 - t0);
    }
    if (tune->l2_fast) {
        if ((r.hid4_before & WL_HID4_L2FM) != 0) {
            r.l2_was_fast = true;
        } else if (tune->l2_libogc) {
            l2_fast_libogc(&r);
        } else {
            (void)l2_fast_ours(tune, &r);
        }
        if (r.stub_patched >= 0) {
            stub_check(&r);
        }
    }
    r.hid0_after = PPCMfspr(HID0);
    r.hid4_after = PPCMfspr(HID4);
    r.l2cr_after = PPCMfspr(L2CR);
    r.l2_fast = (r.hid4_after & WL_HID4_L2FM) == WL_HID4_L2FM_64;
    if (report != NULL) {
        *report = r;
    }
    return r.l2_fast;
}

// hwcount.txt's "l2enhance 1": the L2's fast mode by our sequence, HID0 left as it is.
static bool wii_l2_enhance(void *user) {
    WlCpuTune tune = {.l2_fast = true, .dcfa_keep = true};

    (void)user;
    if ((PPCMfspr(HID4) & WL_HID4_L2FM) != 0) {
        return false;
    }
    return wl_platform_cpu_tune(&tune, NULL);
}

bool wl_platform_l2_enhance(void) {
    WlCpuTune tune = {.l2_fast = true, .dcfa_keep = true};

    return wl_platform_cpu_tune(&tune, NULL);
}

// FIFO writes of the three register kinds (libogc's GX_LOAD_BP_REG, GX_LOAD_XF_REG, GX_LOAD_CP_REG).
static void put_bp(uint32_t word) {
    wgPipe->U8 = 0x61;
    wgPipe->U32 = word;
}

static void put_xf(uint32_t reg, uint32_t value) {
    wgPipe->U8 = 0x10;
    wgPipe->U32 = reg; // one word
    wgPipe->U32 = value;
}

static void put_cp(uint8_t reg, uint32_t value) {
    wgPipe->U8 = 0x08;
    wgPipe->U8 = reg;
    wgPipe->U32 = value;
}

#define XF_PERF_REG 0x1006u
#define CP_PERF_SEL 0x20u   // bits 0 to 3 the vertex cache's attribute, 4 to 7 its perf1 event
#define CP_VC_ENABLE 0x10u
#define CP_REQ_SEL 0x06u    // CP register 3: the memory request counter's selection

static void gp_select(const WlHwgpRegs *r, bool vcache) {
    put_xf(XF_PERF_REG, r->xf);
    put_bp(r->bp_su);
    put_bp(r->bp_ras);
    put_bp(r->bp_tx);
    put_cp(CP_PERF_SEL, (r->cp_vc << 4) | (vcache ? (uint32_t)GX_VC_ALL : 0u));
    if (vcache) {
        put_cp(CP_VC_ENABLE, 1u); // (GXSetVCacheMetric's)
    }
    *(volatile uint16_t *)(CP_BASE + CP_REQ_SEL) = (uint16_t)r->cp_req;
}

static const char *g_gp_group = "none"; // (the hang report's: wl_gx_wii_gp_group)

const char *wl_gx_wii_gp_group(void) {
    return g_gp_group;
}

static void wii_gp_start(void *user, const WlHwgpGroup *group, bool vcache) {
    WlHwgpRegs regs;

    (void)user;
    g_gp_group = group->name;
    wl_hwcount_gp_regs(group, &regs);
    gp_select(&regs, vcache);
    GX_ClearGPMetric();
    if (vcache) {
        GX_ClearVCacheMetric();
    }
    GX_Flush();
}

static void wii_gp_read(void *user, uint32_t slot[4], uint32_t vcache[3]) {
    uint32_t i;

    (void)user;
    for (i = 0; i < 4; i++) {
        slot[i] = cp32(CP_SLOT0 + 4u * i);
    }
    for (i = 0; i < 3; i++) {
        vcache[i] = cp32(CP_VCACHE + 4u * i);
    }
}

static void wii_gp_stop(void *user) {
    static const WlHwgpGroup none = {"none", WL_HWGP_PAIR, GX_PERF0_NONE, GX_PERF1_NONE};
    WlHwgpRegs regs;

    (void)user;
    g_gp_group = "none";
    wl_hwcount_gp_regs(&none, &regs);
    gp_select(&regs, false);
    GX_ClearGPMetric();
    GX_Flush();
}

static uint32_t wii_fifo_fill(void *user) {
    (void)user;
    return cp32(CP_FIFO_DISTANCE);
}

static uint32_t wii_mark_token(void *user) {
    (void)user;
    return wl_gx_wii_mark_token();
}

static WlHwcountTokenFn g_token_fn;
static void *g_token_arg;
static GXDrawSyncCallback g_token_prev;

static void token_callback(u16 token) {
    if (g_token_fn != NULL) {
        g_token_fn(g_token_arg, token);
    }
    if (g_token_prev != NULL) {
        g_token_prev(token);
    }
}

static void wii_set_token_hook(void *user, WlHwcountTokenFn fn, void *arg) {
    (void)user;
    if (fn != NULL) {
        g_token_fn = fn;
        g_token_arg = arg;
        g_token_prev = GX_SetDrawSyncCallback(token_callback);
        if (g_token_prev == token_callback) {
            g_token_prev = NULL;
        }
    } else if (g_token_fn != NULL) {
        (void)GX_SetDrawSyncCallback(g_token_prev);
        g_token_fn = NULL;
        g_token_prev = NULL;
    }
}

static KTickTask g_fifo_task;
static WlHwcountTickFn g_fifo_fn;
static void *g_fifo_arg;
static bool g_fifo_running;
static volatile uint32_t g_fifo_late;

// libogc's tick runner calls a periodic task once for each period it missed, back to back in one
// decrementer exception (tuxedo/tick.c KTickTaskRun: target += period while due), so after the
// interrupts were off for a while every missed period would sample the same moment. A call whose next
// period is due already takes no sample and counts as late (the profiler's rule: profile_wii.c).
static void fifo_task(KTickTask *task) {
    // (the runner moved task->target on before the call: the next period's)
    if ((int64_t)(PPCGetTickCount() - task->target) >= 0) {
        g_fifo_late++;
        return;
    }
    g_fifo_fn(g_fifo_arg);
}

static uint32_t wii_fifo_late(void *user) {
    (void)user;
    return g_fifo_late;
}

static void wii_fifo_sampler(void *user, uint32_t hz, WlHwcountTickFn fn, void *arg) {
    (void)user;
    if (hz != 0 && fn != NULL) {
        if (g_fifo_running) {
            return;
        }
        g_fifo_fn = fn;
        g_fifo_arg = arg;
        g_fifo_running = true;
        KTickTaskStart(&g_fifo_task, fifo_task, PPC_TIMER_CLOCK / hz, PPC_TIMER_CLOCK / hz);
    } else if (g_fifo_running) {
        KTickTaskStop(&g_fifo_task);
        g_fifo_running = false;
    }
}

static void wii_log(void *user, const char *line) {
    (void)user;
    WL_LOG_I("hw", "%s", line);
}

static const WlHwcountHw g_hw = {
    .tb_hz = PPC_TIMER_CLOCK,
    .cpu_clock_per_tick = 12, // Broadway 729 MHz over the 60.75 MHz time base
    .gp_clock_per_tick = 4,   // Hollywood's 243 MHz bus over the time base (a quarter of the bus clock)
    .ticks = wii_ticks,
    .cpu_start = wii_cpu_start,
    .cpu_read = wii_cpu_read,
    .cpu_stop = wii_cpu_stop,
    .gp_start = wii_gp_start,
    .gp_read = wii_gp_read,
    .gp_stop = wii_gp_stop,
    .fifo_fill = wii_fifo_fill,
    .mark_token = wii_mark_token,
    .set_token_hook = wii_set_token_hook,
    .fifo_sampler = wii_fifo_sampler,
    .fifo_late = wii_fifo_late,
    .log = wii_log,
    .cpu_config = wii_cpu_config,
    .l2_enhance = wii_l2_enhance,
};

const WlHwcountHw *wl_hwcount_platform_hw(void) {
    return &g_hw;
}
