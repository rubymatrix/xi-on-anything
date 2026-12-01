// SPDX-License-Identifier: MIT
// The console's memory map as numbers, with no hardware touched: the block address translation
// (BAT) words that make the processor's cached views cover exactly the RAM, the MEM2 arena's split
// between wl_mem's claim and the drivers' reserve, MEM2's top checked against what IOS publishes,
// and the memory interface's protected ranges. wii/mem_wii.c writes what these compute; the host
// and ppc-be tests (tests/platform/test_platform_mem_bats.c) prove the arithmetic.
//
// The rules (Revolution SDK OS guide RVL-06-0042-001-D, Broadway user manual):
//   - only MEM1 (physical 0x00000000..0x017FFFFF, cached EA 0x80000000) and MEM2 (physical
//     0x10000000..0x13FFFFFF, cached EA 0x90000000; 128 MB on development consoles) are memory;
//     "accessing any other addresses will cause a memory access fault" (OS guide 3.1, p.18-19).
//     The SDK's own start-up sizes the cached BATs to the RAM (OSMemory.c Config24MB: 16 MB at
//     0x80000000 and 8 MB at 0x81000000); libogc (tuxedo/early_init.S) maps 256 MB from
//     0x80000000 and 0x90000000, so the hole after MEM1, the device registers at 0x8C000000 and
//     0x8D000000 (cached, not guarded) and MEM2's missing half answer without a DSI;
//   - a BAT maps a block of 128 KB to 256 MB, a power of two, its effective and physical
//     addresses aligned to its length (Broadway manual 5.1, p.186); upper word BEPI | BL << 2 |
//     Vs << 1 | Vp, lower word BRPN | WIMG << 3 | PP;
//   - code may not run from MEM2 ("prohibited by default ... an ISI exception", OS guide 3.5,
//     p.26): the instruction BAT over MEM2 is left invalid;
//   - the device drivers' work area is deducted from MEM2's arena before the program sees it
//     (man OSGetMEM2ArenaHi); libogc instead carves it lazily from the arena's hi
//     (lwbt/physbusif.c __initUsbIOBuffer, usbstorage.c, network_wii.c), refused once the arena
//     is empty, and lwbt ignores the refusal (physbusif.c __usb_register): its buffers are then
//     at physical 0;
//   - the memory interface protects ranges of MEM1 in 1 KB units, start and end (OS guide 4.2,
//     p.28-29; OSMemory.c OSProtectRange), two rights bits a range in its control register.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/base/base.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- BATs ---------------------------------------------------------------------------------------

typedef struct {
    uint32_t upper, lower;
} WlBat;

#define WL_BAT_WIMG_CACHED 0u // write-back, cached, not coherent, not guarded (libogc's views)
#define WL_BAT_PP_RW 2u       // read/write
#define WL_BAT_MIN (128u * 1024u)
#define WL_BAT_MAX (256u * 1024u * 1024u)

// The words of a valid (supervisor and user) BAT mapping [ea, ea + bytes) to pa. False (and
// `out` zero) unless `bytes` is a power of two from 128 KB to 256 MB and both addresses are
// aligned to it.
bool wl_bat_make(uint32_t ea, uint32_t pa, uint32_t bytes, uint32_t wimg, uint32_t pp, WlBat *out);
// The block's length, 0 for an invalid BAT (neither Vs nor Vp) or a bad BL.
uint32_t wl_bat_bytes(WlBat bat);
// Whether `ea` falls in the block, and its physical address.
bool wl_bat_maps(WlBat bat, uint32_t ea, uint32_t *pa);

// The cached views made exact: DBAT/IBAT0 and DBAT/IBAT2 over MEM1 (the SDK's Config24MB pair on
// a 24 MB console), DBAT4 over MEM2, IBAT4 invalid (wl_bat_plan_mem2_code: MEM2's code). BATs 1, 3 and 5 (the uncached views and the
// locked cache) are not the plan's.
typedef struct {
    WlBat dbat0, ibat0, dbat2, ibat2, dbat4, ibat4;
} WlBatPlan;
// `mem1_bytes` and `mem2_bytes` must each be one or two (MEM1) / one (MEM2) aligned power-of-two
// blocks of at least 128 KB: 24 MB and 64 MB on a retail console, 128 MB of MEM2 on a development
// one. WL_ERR_ARG otherwise.
WlResult wl_bat_plan_exact(uint32_t mem1_bytes, uint32_t mem2_bytes, WlBatPlan *out);
// Code in MEM2: IBAT4 over MEM2's first 8 or 16 MB, the least that holds `code_end` bytes from
// MEM2's start (OS guide 3.5, p.18: OSEnableCodeExecOnMEM2Lo8MB / Lo16MB, and only those); 0 leaves
// IBAT4 invalid. WL_ERR_RANGE past 16 MB, WL_ERR_ARG when the plan has no MEM2 block that long.
WlResult wl_bat_plan_mem2_code(WlBatPlan *plan, uint32_t code_end);
// Whether the BATs found (as read back: d[n], i[n] = DBATn, IBATn) are the ones the plan may
// replace: the cached views at 0x80000000 and 0x90000000 (any length) or nothing in BATs 0, 2
// and 4, so a start-up other than libogc's (or a second call) is never overwritten blind. `why`
// names the first BAT that is not (NULL when they are).
bool wl_bat_plan_fits(const WlBat d[8], const WlBat i[8], const char **why);

// ---- MEM2's top, as IOS publishes it ------------------------------------------------------------
//
// IOS writes MEM2's bounds into low memory before the program starts (not an SDK document: the
// community's map, wiibrew "Memory map"; libogc reads 0x80003138 and 0x80003140 itself, system.c
// and ios.c). Read through the uncached view, as IOS writes them by DMA.
#define WL_IOS_LOWMEM_FIRST 0x80003118u
typedef struct {
    uint32_t mem2_size;     // 0x80003118: MEM2's physical size
    uint32_t mem2_sim_size; // 0x8000311C: its simulated size
    uint32_t mem2_end;      // 0x80003120: the end of MEM2 the processor may reach
    uint32_t usable_lo;     // 0x80003124: the program's MEM2, start
    uint32_t usable_hi;     // 0x80003128: and end
    uint32_t ipc_lo;        // 0x80003130: IOS's IPC buffer, start
    uint32_t ipc_hi;        // 0x80003134: and end
    uint32_t hollywood;     // 0x80003138: Hollywood's revision
    uint32_t ios;           // 0x80003140: IOS's version << 16 | its revision
} WlIosLowMem;

typedef enum {
    WL_MEM2_TOP_UNKNOWN = 0, // the words are not a plausible map (not published): nothing changed
    WL_MEM2_TOP_INSIDE,      // the arena ends at or below what IOS gives the program
    WL_MEM2_TOP_LOWERED,     // the arena reached past it: `top` is IOS's end
} WlMem2TopVerdict;

typedef struct {
    WlMem2TopVerdict verdict;
    uint32_t top;       // where the program's MEM2 must end (the arena's hi, or IOS's end)
    uint32_t mem2_size; // MEM2's size for the BATs: IOS's when it is 64 or 128 MB, else 64 MB
} WlMem2Top;

// Checks the arena's hi against IOS's words: the program's MEM2 ends at the lower of the usable
// end and the IPC buffer's start.
void wl_mem2_top_check(const WlIosLowMem *lm, uint32_t arena_hi, WlMem2Top *out);

// ---- MEM2's claim and the drivers' reserve ------------------------------------------------------
//
// What libogc's drivers carve from MEM2's arena hi when they start (each carve rounded down to 32
// bytes): lwbt's 45 control buffers of 660 bytes and 30 ACL buffers of 1800, each + 4 bytes
// (physbusif.c, btarch.h MEM_ALIGN_SIZE), USB storage's 18 KB heap (usbstorage.c HEAP_SIZE),
// the network's 64 KB (network_wii.c NET_HEAP_SIZE). Rounded up to 4 KB: 168 KB.
#define WL_MEM2_CARVE_LWBT ((660u + 4u) * 45u + 31u + (1800u + 4u) * 30u + 31u)
#define WL_MEM2_CARVE_USB (18u * 1024u + 31u)
#define WL_MEM2_CARVE_NET (64u * 1024u + 31u)
#define WL_MEM2_DRIVER_RESERVE                                                                     \
    ((WL_MEM2_CARVE_LWBT + WL_MEM2_CARVE_USB + WL_MEM2_CARVE_NET + 4095u) & ~4095u)

typedef struct {
    uint32_t claim_lo, claim_hi; // wl_mem's region
    uint32_t arena_lo, arena_hi; // libogc's MEM2 arena afterwards
    uint32_t held_lo, held_hi;   // the reserve, held until a driver starts (empty: none)
} WlMem2Claim;

// Splits MEM2's arena [lo, hi) (32-byte aligned) between wl_mem and the drivers. `limit` 0: the
// whole arena is wl_mem's but the reserve (WL_MEM_CLAIM_ALL); else at most `limit` bytes from the
// top (the rest below stays malloc's), the reserve under the claim, cut short (not the claim) when
// the arena cannot hold both. The reserve is held: the arena's hi is put at its bottom, so malloc
// (libogc's sbrk, which stops at the arena's hi) cannot take it; wl_mem2_reserve_open hands it to
// the drivers just before one starts. `reserve` 0 (switch "noreserve2"): the old split, nothing
// left for the drivers when the whole arena is claimed. WL_ERR_NOMEM when the claim would be empty.
WlResult wl_mem2_claim_plan(uint32_t lo, uint32_t hi, uint32_t limit, uint32_t reserve,
                            WlMem2Claim *out);

// The arena's hi that hands the held reserve to a driver about to carve, given the arena's hi now:
// the reserve's top when the hi still sits at its bottom (nothing carved below it since), with
// `opened` true; else the hi unchanged and `opened` false (no reserve held, or out of reach).
uint32_t wl_mem2_reserve_open(const WlMem2Claim *c, uint32_t arena_hi_now, bool *opened);

// ---- The memory interface's protected ranges ----------------------------------------------------

// The range [lo, hi) (cached or physical MEM1 addresses) shrunk to whole KB inside, as the MI's
// start and end registers (KB of physical address, end exclusive). False when nothing is left or
// the range is not inside MEM1.
bool wl_mi_range_kb(uint32_t lo, uint32_t hi, uint16_t *start_kb, uint16_t *end_kb);
// The control register with range `n`'s two rights bits replaced (1 reads allowed, 2 writes
// allowed, 3 no check).
uint16_t wl_mi_control(uint16_t control, unsigned n, unsigned rights);

#ifdef __cplusplus
}
#endif
