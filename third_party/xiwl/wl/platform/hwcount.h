// SPDX-License-Identifier: MIT
// The console measures itself: the Broadway's performance monitor and the GX pipeline's counters,
// read once a frame, rotated through groups of events, reduced to medians once a second and
// turned into a verdict on what bounds the frame (the processor or the GPU, and which part of
// either). Where the sampling profiler (profile.h) says which functions take the time, this says
// which hardware resource the time is spent waiting for.
//
//   - CPU: the 750CL's four performance counters (PMC1 to PMC4, set by MMCR0 and MMCR1; IBM's
//     "PowerPC 750CL RISC Microprocessor User's Manual", the performance monitor chapter). PMC1
//     always counts processor cycles; the other three take one group's events per frame
//     (instructions completed and L1 data misses, miss stall cycles, L2, branches, the mix of
//     instructions, the instruction cache, TLB). Counted over the whole of the frame's period
//     (the CPU's frame-to-frame time: game, drawing, sound), in supervisor and user mode, with the
//     waits the application brackets (wl_hwcount_wait_begin/end: the GPU, the display) left out.
//     Other threads and interrupt handlers count too.
//   - GPU: the GP's four shared counters, one pair of metrics per frame (perf0 on counter 0, perf1
//     on counter 3, as the Dolphin SDK's GXReadGPMetric reads them) or the XF/RAS set (RAS busy,
//     clocks, XF wait-in, XF wait-out on counters 0 to 3), plus the vertex cache's three. The units
//     are told their events by register writes through the FIFO with the Dolphin SDK's values
//     (wl_hwcount_gp_regs): libogc's GX_SetGPMetric gives the XF and the texture unit the
//     neighbouring metric's value (its GX_PERF0_XF_WAIT_IN programs the XF's wait-out event, its
//     GX_PERF1_TEXELS the texture unit's idle clocks), never switches off what GX_InitXfRasMetric
//     set, and its GX_SetVCacheMetric is empty. The counters are read from the command
//     processor's registers, 0xCC000040 and up, 32 bits each in two 16-bit halves (libogc's
//     GX_ReadGPMetric never stores through its second pointer).
//   - Timeline: wl_hwcount_mark(id) sends a draw-sync token into the FIFO and stamps the time the
//     CPU gave it and the time the GPU passed it (the token interrupt), so the gap shows how far
//     the GPU lags the CPU at that point of the frame. The FIFO's fill (the GP's read/write
//     distance) is sampled at a few hundred Hz from a tick task, and at each mark.
//
// It is off unless a control file `hwcount.txt` is in the program's folder (the pattern of
// profile_arm.h): "name value" lines, '#' comments:
//
//   seconds   1     log a block every this many seconds
//   cpu       1     the CPU counters
//   gp        1     the GPU counters
//   vcache    1     the vertex cache's counters, with each GPU group
//   timeline  1     marks (draw-sync tokens) and the FIFO fill sampler
//   fifo_hz   480   the FIFO fill sampler's rate (0: only at the frame's begin, end and marks)
//   selftest  1     check that the counters count (below); 0 trusts them
//   threshold 0     MMCR0's THRESHOLD for a group that takes it from here (none of the defaults)
//   cpu_groups 127  which CPU groups rotate: a sum of 1 << group number (below); 127 the first seven,
//                   8191 all thirteen
//   l2enhance 0     1: before anything is counted, the L2 in 64-byte fetch mode with miss-under-miss
//                   (wl_platform_cpu_tune's sequence, below; HID4, Broadway manual 2.1.2.5 and
//                   9.1.1.2). Off by default: the SDK and libogc leave 32-byte fetch.
//   first     60    frames to let go by before the first window
//   raw       0     also log each group's raw counters (to check a mapping against the console):
//                   the last window's ("raw cpu"), and the block's sums with their window count
//                   ("sum cpu <group> <windows>: ..."), what a card's ratios are best taken from
//
// Where the application calls it:
//   wl_hwcount_arm(folder);                // at start-up, once the file system is up
//   wl_hwcount_frame_begin();              // each frame, before its GX commands (wl_gx_begin_frame does)
//   wl_hwcount_wait_begin(WL_HWWAIT_GPU);  // around a wait for the GPU (wl_gx_sync) or the display
//   wl_hwcount_wait_end(WL_HWWAIT_GPU);    //   (xiwl's own waits are already bracketed)
//   wl_hwcount_mark(3);                    // anywhere in the frame; ids 0 to 15
//   wl_hwcount_frame_end();                // when the GPU has finished the frame (wl_gx_end_frame does)
//
// Self-test: Dolphin does not model the counters (they read zero, or whatever was last written; a
// build that counts cycles still reads zero instructions). At the first windows the CPU counters
// are checked against the time base (cycles must be near 12 times the time base's ticks, and the
// instructions must be counted: no CPU metric is kept until a window has counted them), and the
// GP counters against
// vertices the application draws between wl_hwcount_selftest_begin and _end (or, without that, a
// frame that shows vertices counted in the groups that count them). A counter that fails is
// marked invalid, logged once as "no counters", and left out of the verdict and the log.
//
// The engine (groups, windows, medians, verdict, formatting) is portable and tested on every host
// against a fake machine (WlHwcountHw); the Wii's backend is wii/hwcount_wii.c.
#pragma once

#include "wl/base/base.h"

#define WL_HWCOUNT_FILE "hwcount.txt"

#define WL_HWCOUNT_CPU_GROUPS 13u
#define WL_HWCOUNT_CPU_GROUPS_DEFAULT 0x7Fu // the first seven, the rotation of cards 19-27
#define WL_HWCOUNT_GP_GROUPS 7u
#define WL_HWCOUNT_MARKS 16u
#define WL_HWCOUNT_HISTORY 16u // samples kept for a metric between two log blocks

// --- the metrics --------------------------------------------------------------------------------
// Everything the verdict and the log use is one of these. The unit is in the name: _PM is parts per
// thousand (of the processor's cycles, or of the GP's clocks), _PKI per thousand instructions,
// _PKC per thousand cycles, _PKT per thousand texels; the rest are counts per window.
typedef enum WlHwMetric {
    // CPU (from the group that carries it)
    WL_HWM_IPC_M = 0,       // instructions completed per cycle, times 1000
    WL_HWM_L1D_MISS_PKI,    // L1 data cache misses per 1000 instructions
    WL_HWM_L1I_MISS_PKI,    // L1 instruction cache misses per 1000 instructions
    WL_HWM_BR_MISP_PKI,     // mispredicted branches per 1000 instructions
    WL_HWM_IC_STALL_PM,     // cycles of L1 instruction fetch miss
    WL_HWM_DC_LOAD_PM,      // cycles of L1 data load miss
    WL_HWM_DTLB_SEARCH_PM,  // cycles searching the page table for the data TLB
    WL_HWM_ITLB_MISS_PKC,   // instruction TLB misses per 1000 cycles
    WL_HWM_DTLB_MISS_PKC,
    WL_HWM_L2_IMISS_PKC,    // instruction fetches that missed the L2 too, per 1000 cycles
    WL_HWM_L2_MISS_PKC,     // data L2 misses (to memory) per 1000 cycles
    WL_HWM_L2_CASTOUT_PKC,
    WL_HWM_BR_STALL_PM,     // cycles the branch unit held two unresolved branches and took no new one
    WL_HWM_BR_LRCTR_PM,     // cycles the branch unit waited for LR or CR
    WL_HWM_FP_PM,           // floating point instructions per 1000 completed (PMC3 11 over PMC2 2)
    WL_HWM_INT_PM,          // integer instructions per 1000 completed (PMC4 13 over PMC2 2)
    WL_HWM_SNOOP_PKC,       // snoop retries per 1000 cycles
    WL_HWM_LAT0_PM,         // loads over THRESHOLD 0 (PMC1 10) per 1000 L1 data misses (PMC3 5): the share the
    WL_HWM_LAT16_PM,        //   threshold event sees at all (queue position 0 only), over 16 cycles (past the L2),
    WL_HWM_LAT63_PM,        //   over 63 (from memory, MEM2 and a busy bus)
    WL_HWM_L2_HIT_PKC,      // accesses that hit the L2 (instruction and data, dcbz too) per 1000 cycles
    WL_HWM_L1_CASTOUT_PKC,  // L1 data castouts to the L2 per 1000 cycles
    WL_HWM_BR_OK1_PM,       // of 1000 branches unresolved when processed (PMC1 11): resolved right in the first
    WL_HWM_BR_OK2_PM,       //   speculative stream (PMC2 16), in the second (PMC3 16), and PMC4 8, the event the
    WL_HWM_BR_MISP4_PM,     //   manual lists as mispredicted branches but marks reserved (table 11-8)
    WL_HWM_DISPATCH_M,      // instructions dispatched per cycle, times 1000 (against ipc: work thrown away)
    WL_HWM_BR_PKC,          // branches predicted (fall-through PMC2 8 + taken PMC3 8) per 1000 cycles
    WL_HWM_CPU_KCYC,        // processor cycles in the window (thousands), waits excluded
    // GPU
    WL_HWM_RAS_BUSY_PM,     // the rasterizer busy, of the GP's clocks (RAS event 2 of GX_InitXfRasMetric)
    WL_HWM_XF_WAIT_IN_PM,   // the transform unit with no vertex to work on: the GP is starved (CP, vertex fetch)
    WL_HWM_XF_WAIT_OUT_PM,  // the transform unit with vertices setup/raster cannot take: the pixel side is behind
    WL_HWM_XF_XFRM_PM,      // the transform engine busy
    WL_HWM_XF_LIT_PM,       // the lighting engine busy
    WL_HWM_XF_BOT_PM,       // the bottom of the XF pipe busy
    WL_HWM_TX_MEMSTALL_PM,  // texture unit stalled on main memory
    WL_HWM_TX_IDLE_PM,
    WL_HWM_VC_STALL_PM,     // vertex cache stalls (all kinds), perf group
    WL_HWM_VCM_MISS_PM,     // the vertex cache's own counters: misses per 1000 checks
    WL_HWM_VCM_STALL_PM,    //   and stall clocks
    WL_HWM_VERTS,           // vertices the GP processed in the window
    WL_HWM_TRIS,
    WL_HWM_QUADS,           // 2x2 pixel quads with coverage
    WL_HWM_TEXELS,          // texels the texture unit fetched (its counter counts fours: read times 4)
    WL_HWM_TC_MISS,         // texture cache misses (lines fetched from memory)
    WL_HWM_TC_MISS_PKT,     // texture cache misses per 1000 texels
    WL_HWM_GP_MHZ_X10,      // the GP's clock as measured (XF/RAS clks over the window), MHz times 10
    WL_HWM_COUNT
} WlHwMetric;

const char *wl_hwcount_metric_name(WlHwMetric metric);

// --- the groups ---------------------------------------------------------------------------------
// CPU group: the event selected on each of PMC1 to PMC4 (the Broadway manual's encodings, tables
// 11-5 to 11-8), and MMCR0's THRESHOLD for it. The processor's cycles are counted on whichever
// counter selects event 1 (the first seven: PMC1); a group with none ("bpred") is not checked
// against the time base.
#define WL_HWCOUNT_THRESHOLD_SETTING 0xFFu // the group takes "threshold" from the settings
typedef struct WlHwcpuGroup {
    const char *name;
    uint8_t sel[4];
    uint8_t threshold;
} WlHwcpuGroup;

typedef enum WlHwgpKind {
    WL_HWGP_PAIR = 0, // GX_SetGPMetric(perf0, perf1)
    WL_HWGP_XFRAS     // GX_InitXfRasMetric: RAS busy, clocks, XF wait in, XF wait out
} WlHwgpKind;

// GX's performance metrics by libogc's numbering (gx.h GX_PERF0_*, GX_PERF1_*), which is the
// Dolphin SDK's; the registers that select them are wl_hwcount_gp_regs's, not libogc's.
typedef struct WlHwgpGroup {
    const char *name;
    uint8_t kind;
    uint8_t perf0;
    uint8_t perf1;
} WlHwgpGroup;

const WlHwcpuGroup *wl_hwcount_cpu_group(uint32_t index); // NULL past the end
const WlHwgpGroup *wl_hwcount_gp_group(uint32_t index);

// What each GP unit is told for a group: the Dolphin SDK's GXSetGPMetric and GXInitXfRasMetric
// values. Every field is written (0 or the unit's "off" value where the group does not use it), so
// a group switches off whatever the previous one had selected.
//   XF register 0x1006: four 5-bit event fields, field n drives counter n (19 vertices, 10 clipped
//     vertices, 11 clip clocks, 4 wait-in, 6 wait-out, 16 transform, 18 lighting, 17 bottom clocks)
//   BP 0x23: the setup unit's triangle filter (counter 0); BP 0x24: the rasterizer (counters 0, 1)
//   BP 0x67: the texture unit (counters 2, 3); CP 0x20 bits 4 to 7: the vertex cache's event
//     (counter 3); CP register 3 (0xCC000006): memory requests (counter 2)
#define WL_HWGP_BP_SU_OFF 0x23000000u
#define WL_HWGP_BP_RAS_OFF 0x24000000u
#define WL_HWGP_BP_TX_OFF 0x67000000u
typedef struct WlHwgpRegs {
    uint32_t xf;     // XF 0x1006 (0 off)
    uint32_t bp_su;  // a whole BP word, register 0x23
    uint32_t bp_ras; // register 0x24
    uint32_t bp_tx;  // register 0x67
    uint32_t cp_vc;  // CP 0x20 bits 4 to 7 (0 off)
    uint32_t cp_req; // CP register 3 (0 off)
} WlHwgpRegs;

void wl_hwcount_gp_regs(const WlHwgpGroup *group, WlHwgpRegs *out);
// The counter (0 to 3) a GX_PERF1 metric is read from, and what its count is multiplied by (the SDK's
// GXReadGPMetric: the texture unit counts texels in fours). A GX_PERF0 metric is on counter 0.
uint32_t wl_hwcount_gp_perf1_slot(uint32_t perf1);
uint32_t wl_hwcount_gp_perf1_scale(uint32_t perf1);

// The registers' values for a CPU group (MMCR0 counting in supervisor and user mode, no interrupt;
// MMCR1 for PMC3 and PMC4). Bit numbers are IBM's (bit 0 the most significant).
//   MMCR0: DIS 0, THRESHOLD 10 to 15, PMC1SELECT 19 to 25, PMC2SELECT 26 to 31
//   MMCR1: PMC3SELECT 0 to 4, PMC4SELECT 5 to 9
#define WL_HWCOUNT_MMCR0_DIS 0x80000000u // freezes all the counters
uint32_t wl_hwcount_mmcr0(const uint8_t sel[4], uint32_t threshold);
uint32_t wl_hwcount_mmcr1(const uint8_t sel[4]);

// The counters count modulo 2^32: the difference of two reads, whichever wrapped.
static inline uint32_t wl_hwcount_delta(uint32_t before, uint32_t after) {
    return after - before;
}

// --- settings -----------------------------------------------------------------------------------
typedef struct WlHwcountSettings {
    uint32_t seconds;
    uint32_t cpu;
    uint32_t gp;
    uint32_t vcache;
    uint32_t timeline;
    uint32_t fifo_hz;
    uint32_t selftest;
    uint32_t threshold;
    uint32_t first;
    uint32_t raw;
    uint32_t cpu_groups; // mask of the groups that rotate
    uint32_t l2enhance;
} WlHwcountSettings;

typedef void (*WlHwcountIssueFn)(void *user, int issue, const char *key, uint32_t line); // 1 unknown name, 2 bad value

void wl_hwcount_settings_default(WlHwcountSettings *settings);
void wl_hwcount_settings_clamp(WlHwcountSettings *settings);
// Reads "name value" lines over `settings` (defaults first), then clamps. Returns the lines reported.
uint32_t wl_hwcount_settings_parse(WlHwcountSettings *settings, const char *text, size_t length,
                                   WlHwcountIssueFn issue, void *user);
// The same on a file: WL_ERR_NOT_FOUND when it is not there (the usual case: not armed).
WlResult wl_hwcount_settings_load(WlHwcountSettings *settings, const char *path, WlHwcountIssueFn issue, void *user);

// --- the verdict --------------------------------------------------------------------------------
typedef enum WlHwVerdictKind {
    WL_HWV_UNKNOWN = 0,   // too little measured
    WL_HWV_FITS,          // the frame is done early and waits for the display
    WL_HWV_CPU,           // the GP is starved: the processor is the bottleneck
    WL_HWV_GPU_XFORM,     // vertex transform / lighting
    WL_HWV_GPU_FILL,      // fill and TEV (the rasterizer; the XF backs up behind it)
    WL_HWV_GPU_TEXTURE,   // texture fetch (cache misses, main memory)
    WL_HWV_GPU_VERTEX,    // vertex fetch (vertex cache stalls)
    WL_HWV_GPU_MIXED      // the GPU is busy but no one part stands out
} WlHwVerdictKind;

typedef enum WlHwCpuKind {
    WL_HWC_NONE = 0,
    WL_HWC_MEMORY,        // stalls on data memory (L1 and L2 misses)
    WL_HWC_BRANCH,        // the branch unit stalled (two unresolved branches, LR/CR), or many mispredicts
    WL_HWC_STALLED,       // a low IPC without a memory or branch cause: the pipeline's latencies (FPU, load-use)
    WL_HWC_COMPUTE,       // instructions flow: the code simply has too many
    WL_HWC_IFETCH         // the L1 instruction cache misses: the hot code does not fit
} WlHwCpuKind;

// What the verdict reads: the medians of a rotation (one value per metric where it was measured),
// and the frame's own figures.
typedef struct WlHwcountView {
    uint32_t m[WL_HWM_COUNT];
    bool have[WL_HWM_COUNT];
    uint32_t frame_us;        // the frame's period (mean)
    uint32_t gpu_wait_us;     // the processor waiting for the GPU (mean per frame)
    uint32_t display_wait_us; // the processor waiting for the display (a retrace, a free XFB)
    uint32_t fifo_mean_pm;    // the FIFO's mean fill, parts per thousand of its size (UINT32_MAX: not measured)
    uint32_t fifo_max_pm;
} WlHwcountView;

// Starting values, from reading the counters' definitions and not from a console: the first
// hardware run is what tunes them. _pm thresholds are shares of the processor's cycles (or of the
// GP's clocks), _pki per 1000 completed instructions, _pkt per 1000 texels.
//
// The processor's cause (only when the GP is starved, or for the record): the cycle shares compete,
// each scored as its share over its threshold, and the largest at or over its threshold wins:
//   memory            L1 data load miss cycles (PMC3 15)                         >= cpu_memory_pm
//   instruction fetch L1 instruction fetch miss cycles (PMC2 15)                 >= cpu_ifetch_pm
//   branch            two-unresolved stall (PMC4 14) + LR/CR stall (PMC3 17)     >= cpu_branch_pm
// With none over: instruction fetch when ipc < cpu_low_ipc_m and L1I misses >= cpu_icache_pki;
// branch when mispredicts >= cpu_mispredict_pki (PMC4 8, listed but marked reserved in the Broadway
// manual's table 11-8; the "bpred" group checks it against events 11 and 16); pipeline stalls when
// ipc < cpu_low_ipc_m; else compute.
typedef struct WlHwcountThresholds {
    uint32_t starved_wait_in_pm;   // XF waiting for input at least this share of the clocks: starved
    uint32_t fifo_low_pm;          // FIFO mean fill at most this: starved
    uint32_t cpu_wait_gpu_pm;      // processor waiting for the GPU at most this share of the frame: not GPU-bound
    uint32_t fits_display_wait_pm; // processor waiting for the display at least this much, at the target time: fits
    uint32_t target_frame_us;      // 33333
    uint32_t xform_pm;             // transform + lighting busy
    uint32_t fill_ras_pm;          // rasterizer busy
    uint32_t fill_wait_out_pm;     // XF waiting on the pixel side
    uint32_t texture_stall_pm;     // texture unit stalled on memory
    uint32_t texture_miss_pkt;     // misses per 1000 texels (with the rasterizer busy at least 300)
    uint32_t vertex_stall_pm;      // vertex cache stalls
    uint32_t cpu_memory_pm;        // L1 data load miss cycles
    uint32_t cpu_branch_pm;        // branch unit stall cycles (two unresolved + LR/CR)
    uint32_t cpu_mispredict_pki;
    uint32_t cpu_low_ipc_m;        // below this IPC (times 1000) with no named cause: stalled
    uint32_t cpu_ifetch_pm;        // L1 instruction fetch miss cycles: instruction fetch
    uint32_t cpu_icache_pki;       // L1 instruction misses per 1000 instructions, with a low IPC: the same
} WlHwcountThresholds;

void wl_hwcount_thresholds_default(WlHwcountThresholds *t);

typedef struct WlHwcountVerdict {
    WlHwVerdictKind kind;
    WlHwCpuKind cpu;      // for WL_HWV_CPU (and WL_HWV_FITS, when the processor is measured)
    char text[256];       // one line: "CPU-bound (gp starved: xf wait-in 71%, fifo 3%); cpu: memory stalls (dcache 31%)"
} WlHwcountVerdict;

// A pure function of the view. `t` NULL: the defaults.
void wl_hwcount_verdict(const WlHwcountView *view, const WlHwcountThresholds *t, WlHwcountVerdict *out);
const char *wl_hwcount_verdict_name(WlHwVerdictKind kind);
const char *wl_hwcount_cpu_kind_name(WlHwCpuKind kind);

// The median of `count` values (the lower middle of an even count); 0 for none. Does not change `values`.
uint32_t wl_hwcount_median(const uint32_t *values, uint32_t count);

// --- the machine --------------------------------------------------------------------------------
// What the engine needs of the hardware; the Wii's is wl_hwcount_platform_hw(), tests give a fake.
typedef void (*WlHwcountTokenFn)(void *arg, uint32_t token);
typedef void (*WlHwcountTickFn)(void *arg);

typedef struct WlHwcountHw {
    uint64_t tb_hz;                                   // ticks a second of `ticks`
    uint32_t cpu_clock_per_tick;                      // processor cycles a tick (12 on the Wii)
    uint32_t gp_clock_per_tick;                       // GP clocks a tick (4 on the Wii: the bus clock is 4 times the time base)
    uint64_t (*ticks)(void *user);
    // Processor counters; NULL members: not available.
    void (*cpu_start)(void *user, const uint8_t sel[4], uint32_t threshold); // stops, zeroes, selects, starts
    void (*cpu_read)(void *user, uint32_t pmc[4]);
    void (*cpu_stop)(void *user);
    // GPU counters. gp_start selects a group and clears the counters (the first frame of a rotation
    // is a window's start); gp_read returns the four counter slots at 0xCC000040/44/48/4C and the
    // vertex cache's three.
    void (*gp_start)(void *user, const WlHwgpGroup *group, bool vcache);
    void (*gp_read)(void *user, uint32_t slot[4], uint32_t vcache[3]);
    void (*gp_stop)(void *user);
    uint32_t (*fifo_fill)(void *user);                // bytes the GP has yet to read; UINT32_MAX: unknown
    // Timeline. mark_token sends a draw-sync token and returns it; set_token_hook has the token
    // interrupt call `fn` (NULL removes it). fifo_sampler runs `fn` hz times a second (hz 0 stops).
    uint32_t (*mark_token)(void *user);
    void (*set_token_hook)(void *user, WlHwcountTokenFn fn, void *arg);
    void (*fifo_sampler)(void *user, uint32_t hz, WlHwcountTickFn fn, void *arg);
    // Periods the sampler skipped since it started: its interrupt came when the next period was due
    // already (a burst after the interrupts were off; profile.c's `late`); NULL: none skipped.
    uint32_t (*fifo_late)(void *user);
    void (*log)(void *user, const char *line);
    // The processor's configuration (WL_HWCOUNT_CFG_*), logged once when armed; NULL: not known.
    void (*cpu_config)(void *user, uint32_t regs[]);
    // The L2's 64-byte fetch mode and miss-under-miss ("l2enhance"): true when it was switched on.
    bool (*l2_enhance)(void *user);
    void *user;
} WlHwcountHw;

// The processor's configuration registers as cpu_config gives them, and their reading (the
// Broadway manual's bit tables: HID0 2-4, HID2 2-7, HID4 2-8, L2CR 9-2; FPSCR NI bit 29, RN 30-31).
enum {
    WL_HWCOUNT_CFG_HID0 = 0,
    WL_HWCOUNT_CFG_HID2,
    WL_HWCOUNT_CFG_HID4,
    WL_HWCOUNT_CFG_L2CR,
    WL_HWCOUNT_CFG_MSR,
    WL_HWCOUNT_CFG_FPSCR,
    WL_HWCOUNT_CFG_GQR0, // to GQR7
    WL_HWCOUNT_CFG_ICTC = WL_HWCOUNT_CFG_GQR0 + 8, // SPR 1019, the instruction fetch throttle
    // The FP self-test (the Wii's backend; 0: not run): frsp. of 2^-130, a single denormal result,
    // under NI 1 and NI 0. FP_TEST: bit 31 run, bits 0-3 CR1 under NI 1, bits 4-7 CR1 under NI 0;
    // the results' single bits and the FPSCR after each.
    WL_HWCOUNT_CFG_FP_TEST,
    WL_HWCOUNT_CFG_FP_NI1,
    WL_HWCOUNT_CFG_FP_NI1_FPSCR,
    WL_HWCOUNT_CFG_FP_NI0,
    WL_HWCOUNT_CFG_FP_NI0_FPSCR,
    WL_HWCOUNT_CFG_WORDS
};
// Five or six lines ("cpu config: ...", '\n' between them) with the registers and what they set: the L2's fetch mode, bus
// depth and miss-under-miss, speculation, the branch history and target caches, store gathering,
// dcbt as a no-op, paired singles, the write-gather pipe, the locked cache, FP non-IEEE mode and
// rounding, the GQRs that are not 0, the instruction fetch throttle (ICTC) and the FP self-test,
// with the FPSCR policy in force (wl_fpscr_policy).
void wl_hwcount_cpu_config_text(const uint32_t regs[WL_HWCOUNT_CFG_WORDS], char *out, size_t size);

// --- the processor's configuration at boot (wl_platform_cpu_tune) -----------------------------------
// What a program sets in HID0 and HID4 once, before its threads get going (xbox/runtime/boot.c's
// switches; bench_pipeline's arguments). Bits in IBM numbering: bit n is 1 << (31 - n).
//
// The L2's fast mode (Broadway manual 2.1.2.5 table 2-8 p64-65; 9.1.1.2 p316): HID4[L2FM] 01 (64-byte
// fetch: a miss fetches the line's other sector too) and HID4[L2MUM] 1 (two misses in flight). Our own
// sequence, not libogc's L2Enhance (docs/broadway-counters.md, "The L2's fast mode"):
//   1. the L2 in write-through (L2CR[L2WT], table 9-2 p318), with the interrupts and the L1 I-cache
//      off around the L2CR write (9.1.3 p319: "the L2 cache can be reconfigured by a similar
//      sequence");
//   2. dcbst over all of MEM1 and MEM2 with the interrupts on: every modified L2 sector pushed
//      (9.1.1.1 p316), and in write-through no sector becomes modified again;
//   3. interrupts off: HID0[DPM] 0 (9.1.4: never invalidate in power-management mode), the L2
//      disabled between syncs, globally invalidated (L2I, L2IP polled: ~32K cycles), HID4 written
//      while it is off (table 2-8's note: before the L2 is enabled), the I-cache off while L2CR
//      takes L2E back in copy-back (9.1.3 steps 3-6), HID0 put back; the time is measured;
//   4. the Homebrew Channel's reload stub (0x80001800, "STUBHAXX") rid of its mtspr HID4: at the return
//      to the loader it would put the 32-byte mode back, which table 2-8's note forbids without a hard
//      reset. A cached store, then dcbst; sync; icbi; sync; isync over the stub (manual 3.x p128):
//      libogc's cache-inhibited store bypasses the L2 (9.1.1.1 p316), whose copy of the line, read by
//      its own signature check, stayed the old one for the I-fetch to find.
// HID4 bit 5 is "Reserved" in the manual (table 2-8); libogc sets it as "BCO" (both castout buffers):
// only with l2_bco. libogc's own sequence (the 88 MB flush with the interrupts off, the stub's
// cache-inhibited store) with l2_libogc.
// HID0 (table 2-4 p58-62): DCFA (bit 25, the flush assist: refills ignore invalid ways) "should be
// cleared when the series of instructions is complete", but libogc's early init leaves it set: cleared
// unless dcfa_keep. SPD (bit 22) 1 keeps misses on a predicted path off the bus: cleared only with spd0.
typedef struct WlCpuTune {
    bool l2_fast;   // the L2's fast mode, our sequence
    bool l2_bco;    // and HID4 bit 5 (switch `l2bco`)
    bool l2_libogc; // libogc's L2Enhance instead of our sequence (switch `l2libogc`)
    bool dcfa_keep; // HID0[DCFA] left as libogc set it (switch `dcfaold`)
    bool spd0;      // HID0[SPD] cleared: speculative bus access on (opt-in switch `spd0`)
} WlCpuTune;

typedef struct WlCpuTuneReport {
    bool done;               // the processor has HID4 (a Broadway): false on the hosts, nothing touched
    bool l2_was_fast;        // HID4 read a fast fetch mode already: the L2 left alone
    bool l2_fast;            // HID4 reads the 64-byte fetch mode after
    bool l2_off;             // L2CR[L2E] read 0: the L2 left alone
    bool invalidate_timeout; // L2IP never cleared within the poll bound (the L2 enabled anyway)
    uint32_t hid0_before, hid0_after;
    uint32_t hid4_before, hid4_after;
    uint32_t l2cr_after;
    uint32_t sweep_us;   // step 2 (interrupts on)
    uint32_t irq_off_ns; // the longest span with the interrupts off (step 3, or libogc's whole L2Enhance)
    uint32_t polls;      // L2IP reads until it cleared
    int32_t stub_patched; // HID4 writes taken out of the stub; -1: no stub found
    uint32_t stub_first;  // the first one's address
    // HID4 writes still in the stub after the patch, read through the caches (what an I-fetch from the
    // L2 would find) and from memory (cache-inhibited, 0xC0001800): 0 and 0 after our sequence; libogc's
    // leaves the memory patched and, while the L2 holds the line, the cached view not (9.1.1.1 p316).
    int32_t stub_left_cached, stub_left_memory;
} WlCpuTuneReport;
// The stub's HID4 writes in `words` (as wl_cpu_stub_patch would patch, without patching): -1 no stub.
int32_t wl_cpu_stub_count(const uint32_t *words, uint32_t count);

#define WL_CPU_STUB_ADDR 0x80001800u
#define WL_CPU_STUB_END 0x80003000u // libogc's scan bound (the exception vectors' end)
#define WL_CPU_STUB_WORDS ((WL_CPU_STUB_END - WL_CPU_STUB_ADDR) / 4u)
// The stub patch on its words (as the processor reads them): when words[1..2] read "STUBHAXX", every
// mtspr HID4,rS (0x7C13FBA6 with any rS) from words[3] on becomes a nop (0x60000000). Returns how many
// (-1: no stub), the first one's index in *first (when any).
int32_t wl_cpu_stub_patch(uint32_t *words, uint32_t count, uint32_t *first);
// Does what `tune` asks on the Wii (the hosts: nothing, report->done false). Call it once, on the
// main thread, before the program's threads run. Returns whether the L2 is in the fast mode after.
bool wl_platform_cpu_tune(const WlCpuTune *tune, WlCpuTuneReport *report);
// One line "cpu config: boot tune ..." of what was done, the times and the registers before and after.
void wl_cpu_tune_text(const WlCpuTune *tune, const WlCpuTuneReport *report, char *out, size_t size);

// --- the FPSCR every thread starts with ---------------------------------------------------------
// libogc gives a new LWP thread FPSCR 0 (its KThread is zeroed, and the first FP instruction loads
// that context: NI 0, round to nearest, no exception enabled), but the main thread keeps
// PPCEarlyInit's NI 1; the SDK's threads inherit OSInit's NI 1 instead (broadway-cpu notes F13).
// NI 1 flushes a denormal operand or result to 0 and makes an invalid fctiw 0x80000000 (Broadway
// manual 2.2.3 p80, tables 2-24 p82-83 and 2-25 p84), so the same function gave other results on the
// main thread than on the others. One policy for every thread instead, written at the start of each
// platform thread (wl_platform_thread_create) and on the main thread before main():
//   WL_FPSCR_IEEE  FPSCR 0 (the default): IEEE, as the Xbox's SSE and x87 compute and as the host does
//   WL_FPSCR_NI    FPSCR 4: NI 1 on every thread, the SDK's (the switch "fpni", for an A/B)
//   WL_FPSCR_OLD   nothing written: libogc's mix (the switch "fpscrold")
// Threads made before the policy is set (and LWP threads made outside wl_platform_thread_create)
// keep FPSCR 0. On the hosts nothing is written but the policy is kept (ppc-be writes and reads it).
typedef enum WlFpscrPolicy { WL_FPSCR_IEEE = 0, WL_FPSCR_NI = 1, WL_FPSCR_OLD = 2 } WlFpscrPolicy;
#define WL_FPSCR_NI_BIT 0x4u // FPSCR bit 29 (IBM numbering)
// The FPSCR a policy writes; false for WL_FPSCR_OLD (none).
bool wl_fpscr_policy_value(WlFpscrPolicy policy, uint32_t *out);
const char *wl_fpscr_policy_name(WlFpscrPolicy policy);
WlFpscrPolicy wl_fpscr_policy(void);
// Sets the policy for the threads made from now on, and writes the caller's FPSCR by it (call it on
// the main thread: WL_FPSCR_OLD puts back what libogc left there).
void wl_fpscr_set_policy(WlFpscrPolicy policy);
// The caller's FPSCR (false where the processor has none: x86).
bool wl_fpscr_read(uint32_t *out);
// The start of a platform thread (the Wii's thread trampoline): its FPSCR written by the policy;
// with the counters armed (wl_hwcount_armed) a line "cpu config: thread <id> fpscr <hex>" is logged.
// Returns the FPSCR it then reads (0 where none).
uint32_t wl_fpscr_thread_start(void);
// Whether a new thread needs wl_fpscr_thread_start (its FPSCR 0 is not the policy's, or the lines
// are wanted): false lets a thread start without touching the FP unit.
bool wl_fpscr_thread_start_needed(void);
// The main thread before main() (a constructor): libogc's FPSCR there kept for WL_FPSCR_OLD, then the
// policy's written.
void wl_fpscr_main_start(void);
// The thread starts seen (wl_fpscr_thread_start): how many, and how many of them read an FPSCR other
// than the first one's (`first`).
uint32_t wl_fpscr_thread_starts(uint32_t *differ, uint32_t *first);

typedef enum WlHwWait {
    WL_HWWAIT_GPU = 0,
    WL_HWWAIT_DISPLAY,
    WL_HWWAIT_COUNT
} WlHwWait;

typedef struct WlHwWindow { // one frame's period
    uint32_t cpu_group;
    uint32_t gp_group;
    uint64_t ticks;            // begin to the next begin
    uint64_t wait_ticks[WL_HWWAIT_COUNT];
    uint64_t gpu_done_ticks;   // begin to wl_hwcount_frame_end (0: not seen)
    uint32_t pmc[4];           // the counters, waits excluded
    uint32_t slot[4];          // GP counters, raw
    uint32_t vcache[3];
    uint32_t fifo_n;           // FIFO samples in the window
    uint64_t fifo_sum;
    uint32_t fifo_max;
    uint32_t fifo_min;
} WlHwWindow;

typedef struct WlHwMark {
    volatile uint32_t pending; // set after the other fields; cleared by the token interrupt
    uint32_t token;
    uint64_t cpu_tick;
    uint64_t gpu_tick;
    uint32_t id;
    uint32_t fifo;
} WlHwMark;

typedef struct WlHwSamples {
    uint32_t v[WL_HWCOUNT_HISTORY];
    uint32_t n;
} WlHwSamples;

typedef struct WlHwcount {
    WlHwcountSettings s;
    WlHwcountHw hw;
    bool armed;
    bool cpu_ok;               // the processor counters work (probe and self-test)
    bool gp_ok;                // the GPU counters work
    bool gp_checked;           // the GPU self-test has decided
    bool running;
    bool selftest_open;
    uint32_t selftest_vertices;
    uint32_t gp_slot0;         // which of the four slots holds perf0's and perf1's counter (0 and 3,
    uint32_t gp_slot1;         //   the SDK's; the self-test may find others)
    // the window in progress
    bool open;
    uint64_t t_begin;
    uint32_t frames;           // windows begun
    uint32_t cpu_group;
    uint32_t gp_group;
    uint32_t pmc_acc[4];
    uint32_t pmc_mark[4];
    uint32_t wait_depth;
    uint64_t wait_t0;
    uint64_t wait_ticks[WL_HWWAIT_COUNT];
    uint64_t gpu_done_ticks;
    uint32_t fifo_n_seen;
    uint32_t fifo_n_prev;
    uint64_t fifo_sum_seen;
    uint64_t fifo_sum_prev;
    uint32_t fifo_cap;
    volatile uint32_t fifo_n;
    volatile uint64_t fifo_sum;
    volatile uint32_t fifo_max;
    volatile uint32_t fifo_min;
    uint32_t gp_mult_x100;     // GP clocks per tick, times 100: measured, else the backend's
    WlHwMark marks[WL_HWCOUNT_MARKS];
    uint32_t mark_count;
    WlHwMark last_marks[WL_HWCOUNT_MARKS]; // the previous window's
    uint32_t last_mark_count;
    const char *mark_names[WL_HWCOUNT_MARKS];
    // the log period's accumulation
    WlHwSamples samples[WL_HWM_COUNT];
    uint32_t log_frames;
    uint64_t log_ticks;
    uint64_t log_worst_ticks;
    uint64_t log_wait_ticks[WL_HWWAIT_COUNT];
    uint64_t log_gpu_done_ticks;
    uint32_t log_gpu_done_n;
    uint64_t log_fifo_sum;
    uint32_t log_fifo_n;
    uint32_t log_fifo_max;
    uint32_t log_fifo_late_seen; // the sampler's late count (hw.fifo_late) at the last log block
    uint64_t mark_cpu_sum[WL_HWCOUNT_MARKS];
    uint64_t mark_gpu_sum[WL_HWCOUNT_MARKS];
    uint32_t mark_n[WL_HWCOUNT_MARKS];
    uint32_t mark_gpu_n[WL_HWCOUNT_MARKS];
    uint32_t log_blocks;
    uint64_t next_log;
    uint32_t raw_slot[WL_HWCOUNT_GP_GROUPS][4];
    uint32_t raw_pmc[WL_HWCOUNT_CPU_GROUPS][4];
    uint64_t sum_pmc[WL_HWCOUNT_CPU_GROUPS][4]; // the block's sums, a group's windows that counted
    uint32_t sum_n[WL_HWCOUNT_CPU_GROUPS];
    uint8_t cpu_order[WL_HWCOUNT_CPU_GROUPS];  // the groups that rotate (settings' cpu_groups)
    uint32_t cpu_n;
    uint32_t raw_vc[3];
    uint32_t cpu_sane_n;       // windows that passed the cycles check
    uint32_t cpu_insane_n;
    uint32_t cpu_instr_n;      // windows whose instruction counter counted
    uint32_t cpu_noinstr_n;    //   and read zero (an emulator that counts cycles only)
    uint32_t gp_windows;       // GPU windows closed, and how many read any non-zero counter
    uint32_t gp_nonzero;
    bool selftest_skip;        // the window in progress was disturbed by the self-test
    WlHwcountThresholds thresholds;
} WlHwcount;

// --- the engine, on a machine of the caller's -----------------------------------------------------
// `hw` is copied. Probes what the machine has (a member NULL or a counter that does not count
// leaves it out) and starts the fifo sampler and token hook if settings ask.
WlResult wl_hwcount_start(WlHwcount *hc, const WlHwcountSettings *settings, const WlHwcountHw *hw);
void wl_hwcount_end(WlHwcount *hc); // stops everything

void wl_hwcount_begin_frame(WlHwcount *hc);   // closes the window in progress (if any), opens the next
void wl_hwcount_end_frame(WlHwcount *hc);     // the GPU has finished the frame
void wl_hwcount_wait_start(WlHwcount *hc, WlHwWait kind);
void wl_hwcount_wait_stop(WlHwcount *hc, WlHwWait kind);
void wl_hwcount_mark_at(WlHwcount *hc, uint32_t id);
void wl_hwcount_token_passed(WlHwcount *hc, uint32_t token); // the token interrupt's, also callable by a test
void wl_hwcount_fifo_sample(WlHwcount *hc);                   // the sampler's tick
void wl_hwcount_selftest_start(WlHwcount *hc);
void wl_hwcount_selftest_stop(WlHwcount *hc, uint32_t vertices); // the GPU must be idle (the caller synced)

// The medians of what the log period has gathered, as the verdict's view; resets nothing.
void wl_hwcount_view(const WlHwcount *hc, WlHwcountView *view);
// The log block of the period gathered so far, line by line through `hw.log` (and reset the
// period). Called from frame_begin once `seconds` have passed; also callable at any time.
uint32_t wl_hwcount_report(WlHwcount *hc);

// --- the application's face (one instance, the platform's machine) -----------------------------------
// Reads `<folder>/hwcount.txt`; WL_ERR_NOT_FOUND when it is not there (nothing is started, and the
// functions below are a test of one flag).
WlResult wl_hwcount_arm(const char *folder);
bool wl_hwcount_armed(void);
void wl_hwcount_frame_begin(void);
void wl_hwcount_frame_end(void);
void wl_hwcount_wait_begin(WlHwWait kind);
void wl_hwcount_wait_end(WlHwWait kind);
void wl_hwcount_mark(uint32_t id);
void wl_hwcount_mark_name(uint32_t id, const char *name); // a static string
void wl_hwcount_selftest_begin(void);
// The GPU is synced (wl_gx_sync) and idle: the vertices drawn since _begin were `vertices`.
void wl_hwcount_selftest_end(uint32_t vertices);
void wl_hwcount_set_fifo_size(uint32_t bytes); // the FIFO's capacity, for the fill's share (wl_gx_init does)
void wl_hwcount_stop(void);

// The platform's machine: the Wii's performance monitor and GX; on the hosts one with the clock
// and nothing else.
const WlHwcountHw *wl_hwcount_platform_hw(void);
