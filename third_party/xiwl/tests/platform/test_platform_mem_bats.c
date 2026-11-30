// SPDX-License-Identifier: MIT
// The console's memory map as numbers (mem_bats.h): the exact BATs against the SDK's own words,
// MEM2's claim and the drivers' reserve against a model of libogc's arena and its drivers' carves,
// MEM2's top against IOS's words, the memory interface's ranges.
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/mem_bats.h"

#define KB 1024u
#define MB (1024u * 1024u)

// ---- BATs ---------------------------------------------------------------------------------------

TEST bat_words_are_the_sdks(void) {
    WlBatPlan p;
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(24u * MB, 64u * MB, &p));
    // OSMemory.c Config24MB: DBAT/IBAT0 0x800001ff / 0x00000002, DBAT/IBAT2 0x810000ff / 0x01000002
    ASSERT_EQ(0x800001FFu, p.dbat0.upper);
    ASSERT_EQ(0x00000002u, p.dbat0.lower);
    ASSERT_EQ(0x810000FFu, p.dbat2.upper);
    ASSERT_EQ(0x01000002u, p.dbat2.lower);
    ASSERT_EQ(p.dbat0.upper, p.ibat0.upper);
    ASSERT_EQ(p.dbat2.lower, p.ibat2.lower);
    // MEM2: 64 MB at 0x90000000 -> 0x10000000; no instruction BAT over it
    ASSERT_EQ(0x900007FFu, p.dbat4.upper);
    ASSERT_EQ(0x10000002u, p.dbat4.lower);
    ASSERT_EQ(0u, p.ibat4.upper);
    ASSERT_EQ(0u, p.ibat4.lower);
    // a development console's 128 MB of MEM2
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(24u * MB, 128u * MB, &p));
    ASSERT_EQ(128u * MB, wl_bat_bytes(p.dbat4));
    // what cannot be two blocks, or is no BAT at all
    ASSERT_EQ(WL_ERR_ARG, wl_bat_plan_exact(20u * MB + 64u * KB, 64u * MB, &p));
    ASSERT_EQ(WL_ERR_ARG, wl_bat_plan_exact(28u * MB, 64u * MB, &p)); // 16 + 12: not two blocks
    ASSERT_EQ(WL_ERR_ARG, wl_bat_plan_exact(24u * MB, 48u * MB, &p));
    ASSERT_EQ(WL_ERR_ARG, wl_bat_plan_exact(64u * KB, 64u * MB, &p));
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(16u * MB, 64u * MB, &p));
    ASSERT_EQ(0u, wl_bat_bytes(p.dbat2)); // one block: BAT2 left invalid
    PASS();
}

TEST bat_mem2_code_gets_the_sdks_8_or_16_mb(void) {
    WlBatPlan p;
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(24u * MB, 64u * MB, &p));
    // OSEnableCodeExecOnMEM2Lo8MB / Lo16MB: an instruction BAT over MEM2's first 8 or 16 MB alone
    ASSERT_EQ(WL_OK, wl_bat_plan_mem2_code(&p, 5u * MB));
    ASSERT_EQ(8u * MB, wl_bat_bytes(p.ibat4));
    ASSERT_EQ(0x900000FFu, p.ibat4.upper);
    ASSERT_EQ(0x10000002u, p.ibat4.lower);
    uint32_t pa = 0;
    ASSERT(wl_bat_maps(p.ibat4, 0x907FFFFCu, &pa));
    ASSERT_EQ(0x107FFFFCu, pa);
    ASSERT_FALSE(wl_bat_maps(p.ibat4, 0x90800000u, NULL));
    ASSERT_EQ(WL_OK, wl_bat_plan_mem2_code(&p, 8u * MB + 32u));
    ASSERT_EQ(16u * MB, wl_bat_bytes(p.ibat4));
    ASSERT_EQ(WL_OK, wl_bat_plan_mem2_code(&p, 16u * MB));
    ASSERT_EQ(WL_ERR_RANGE, wl_bat_plan_mem2_code(&p, 16u * MB + 4u));
    // none: invalid again; the data BATs never change
    ASSERT_EQ(WL_OK, wl_bat_plan_mem2_code(&p, 0u));
    ASSERT_EQ(0u, p.ibat4.upper);
    ASSERT_EQ(0x900007FFu, p.dbat4.upper);
    PASS();
}

TEST bat_views_cover_exactly_the_ram(void) {
    WlBatPlan p;
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(24u * MB, 64u * MB, &p));
    const WlBat d[3] = {p.dbat0, p.dbat2, p.dbat4};
    // every 128 KB of the cached EA space 0x80000000..0x9FFFFFFF: mapped exactly when it is RAM,
    // to its own physical address, by one BAT
    for (uint32_t ea = 0x80000000u; ea < 0xA0000000u; ea += 128u * KB) {
        bool ram = (ea - 0x80000000u < 24u * MB) || (ea - 0x90000000u < 64u * MB);
        unsigned hits = 0;
        for (unsigned k = 0; k < 3u; k++) {
            uint32_t pa = 0;
            if (wl_bat_maps(d[k], ea + 0x1F0u, &pa)) {
                hits++;
                ASSERT_EQ((ea + 0x1F0u) & 0x1FFFFFFFu, pa);
            }
        }
        ASSERT_EQ_FMT(ram ? 1u : 0u, hits, "%u");
    }
    // the edges: MEM1's last byte, the first past it, the registers, MEM2's last byte, past it
    uint32_t pa;
    ASSERT(wl_bat_maps(p.dbat2, 0x817FFFFFu, &pa) && pa == 0x017FFFFFu);
    ASSERT(!wl_bat_maps(p.dbat2, 0x81800000u, NULL) && !wl_bat_maps(p.dbat0, 0x81800000u, NULL));
    ASSERT(!wl_bat_maps(p.dbat0, 0x8C000000u, NULL) && !wl_bat_maps(p.dbat0, 0x8D000000u, NULL));
    ASSERT(wl_bat_maps(p.dbat4, 0x93FFFFFFu, &pa) && pa == 0x13FFFFFFu);
    ASSERT(!wl_bat_maps(p.dbat4, 0x94000000u, NULL));
    // libogc's (tuxedo/early_init.S): 256 MB from 0x80000000 reaches all of these
    WlBat wide = {0x80001FFFu, 0x00000002u};
    ASSERT_EQ(256u * MB, wl_bat_bytes(wide));
    ASSERT(wl_bat_maps(wide, 0x8C000000u, &pa) && pa == 0x0C000000u);
    ASSERT(wl_bat_maps(wide, 0x81800000u, NULL));
    PASS();
}

TEST bat_make_refuses_bad_blocks(void) {
    WlBat b;
    ASSERT(!wl_bat_make(0x80000000u, 0, 3u * MB, 0, 2, &b));
    ASSERT_EQ(0u, b.upper);
    ASSERT(!wl_bat_make(0x80000000u, 0, 64u * KB, 0, 2, &b));
    ASSERT(!wl_bat_make(0x81000000u, 0x01000000u, 32u * MB, 0, 2, &b)); // not aligned to its length
    ASSERT(!wl_bat_make(0x80000000u, 0x00100000u, 16u * MB, 0, 2, &b));
    ASSERT(wl_bat_make(0xC0000000u, 0, 256u * MB, 5u, 2, &b)); // libogc's uncached, guarded DBAT1
    ASSERT_EQ(0xC0001FFFu, b.upper);
    ASSERT_EQ(0x0000002Au, b.lower);
    WlBat bad_bl = {0x80000013u, 0}; // BL 0b100: not a run of ones
    ASSERT_EQ(0u, wl_bat_bytes(bad_bl));
    PASS();
}

TEST bat_plan_fits_only_libogcs_or_its_own(void) {
    WlBat d[8], i[8];
    memset(d, 0, sizeof d);
    memset(i, 0, sizeof i);
    // libogc's start-up
    d[0] = i[0] = (WlBat){0x80001FFFu, 0x00000002u};
    d[1] = (WlBat){0xC0001FFFu, 0x0000002Au};
    d[4] = i[4] = (WlBat){0x90001FFFu, 0x10000002u};
    d[5] = (WlBat){0xD0001FFFu, 0x1000002Au};
    const char *why = "x";
    ASSERT(wl_bat_plan_fits(d, i, &why));
    ASSERT_EQ(NULL, why);
    // the plan's own words (a second call)
    WlBatPlan p;
    ASSERT_EQ(WL_OK, wl_bat_plan_exact(24u * MB, 64u * MB, &p));
    d[0] = p.dbat0, i[0] = p.ibat0, d[2] = p.dbat2, i[2] = p.ibat2, d[4] = p.dbat4, i[4] = p.ibat4;
    ASSERT(wl_bat_plan_fits(d, i, &why));
    // BAT2 holding something else (an uncached view, another mapping): left alone
    i[2] = (WlBat){0xE0000003u, 0x00000002u};
    ASSERT(!wl_bat_plan_fits(d, i, &why));
    ASSERT_STR_EQ("IBAT2", why);
    i[2] = p.ibat2;
    d[0] =
        (WlBat){0x80001FFFu, 0x0000002Au}; // fine: the view, uncached (the plan's caller decides)
    ASSERT(wl_bat_plan_fits(d, i, &why));
    d[4] = (WlBat){0x90001FFFu, 0x00000002u}; // MEM2's EA onto MEM1: not libogc's
    ASSERT(!wl_bat_plan_fits(d, i, &why));
    ASSERT_STR_EQ("DBAT4", why);
    PASS();
}

// ---- MEM2's top ---------------------------------------------------------------------------------

static WlIosLowMem ios58(void) {
    WlIosLowMem lm = {64u * MB,    64u * MB,    0x93400000u, 0x90000800u, 0x933E0000u,
                      0x933E0000u, 0x93400000u, 0x00000011u, 0x003A1F00u};
    return lm;
}

TEST mem2_top_against_ios(void) {
    WlIosLowMem lm = ios58();
    WlMem2Top t;
    wl_mem2_top_check(&lm, 0x933E0000u, &t); // rvl.ld's __Arena2Hi under IOS58
    ASSERT_EQ(WL_MEM2_TOP_INSIDE, t.verdict);
    ASSERT_EQ(0x933E0000u, t.top);
    ASSERT_EQ(64u * MB, t.mem2_size);
    // an IOS that keeps more for itself: the program's MEM2 ends where it says
    lm.usable_hi = 0x93200000u;
    lm.ipc_lo = 0x93200000u;
    wl_mem2_top_check(&lm, 0x933E0000u, &t);
    ASSERT_EQ(WL_MEM2_TOP_LOWERED, t.verdict);
    ASSERT_EQ(0x93200000u, t.top);
    // the IPC buffer below the usable end: the lower of the two
    lm = ios58();
    lm.ipc_lo = 0x933C0000u;
    wl_mem2_top_check(&lm, 0x933E0000u, &t);
    ASSERT_EQ(WL_MEM2_TOP_LOWERED, t.verdict);
    ASSERT_EQ(0x933C0000u, t.top);
    // words that are no map (cleared memory, a loader that wrote nothing): unchanged
    memset(&lm, 0, sizeof lm);
    wl_mem2_top_check(&lm, 0x933E0000u, &t);
    ASSERT_EQ(WL_MEM2_TOP_UNKNOWN, t.verdict);
    ASSERT_EQ(0x933E0000u, t.top);
    ASSERT_EQ(64u * MB, t.mem2_size);
    lm = ios58();
    lm.usable_hi = 0x95000000u; // past MEM2's end
    wl_mem2_top_check(&lm, 0x933E0000u, &t);
    ASSERT_EQ(WL_MEM2_TOP_UNKNOWN, t.verdict);
    // a development console
    lm = ios58();
    lm.mem2_size = lm.mem2_sim_size = 128u * MB;
    wl_mem2_top_check(&lm, 0x933E0000u, &t);
    ASSERT_EQ(128u * MB, t.mem2_size);
    PASS();
}

// ---- MEM2's claim and the drivers' carves -------------------------------------------------------
//
// libogc's arena and its drivers, as they are written: a carve is ROUNDDOWN32(hi - len), refused
// below lo, else the arena's hi comes down to it (lwbt/physbusif.c __initUsbIOBuffer, usbstorage.c,
// network_wii.c); malloc's sbrk grows the arena's lo up to its hi (sbrk.c).
typedef struct {
    uint32_t lo, hi;
} Arena;

static uint32_t carve(Arena *a, uint32_t len) {
    uint32_t ptr = (a->hi - len) & ~31u;
    if (a->hi < len || ptr < a->lo) {
        return 0; // (physbusif.c: -4, which __usb_register ignores: lwbt's buffers stay at 0)
    }
    a->hi = ptr;
    return ptr;
}

static uint32_t lwbt_start(Arena *a, uint32_t *lowest) {
    uint32_t ctrl = carve(a, (660u + 4u) * 45u);
    uint32_t acl = carve(a, (1800u + 4u) * 30u);
    *lowest = acl;
    return ctrl != 0u && acl != 0u ? ctrl : 0u;
}

static void malloc_fill(Arena *a) {
    a->lo = a->hi; // (sbrk stops at the arena's hi)
}

static void apply(Arena *a, const WlMem2Claim *c) {
    a->lo = c->arena_lo;
    a->hi = c->arena_hi;
}

static bool disjoint(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    return a1 <= b0 || b1 <= a0;
}

TEST claim_all_starves_bluetooth_without_the_reserve(void) {
    // wl/'s default (WL_MEM_CLAIM_ALL) on the console, WPAD started at the first input poll after
    // wl_mem_init: the old split leaves an empty arena, and lwbt's carve is refused
    const uint32_t lo = 0x90002000u, hi = 0x933E0000u;
    WlMem2Claim c;
    Arena a;
    uint32_t lowest;
    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(lo, hi, 0, 0, &c)); // "noreserve2"
    ASSERT_EQ(lo, c.claim_lo);
    ASSERT_EQ(hi, c.claim_hi);
    apply(&a, &c);
    ASSERT_EQ(0u, lwbt_start(&a, &lowest)); // the bug: Remotes on buffers at physical 0

    // with the reserve: the claim stops under it, the drivers find it when WPAD starts
    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(lo, hi, 0, WL_MEM2_DRIVER_RESERVE, &c));
    ASSERT_EQ(hi - WL_MEM2_DRIVER_RESERVE, c.claim_hi);
    apply(&a, &c);
    malloc_fill(&a); // (malloc spilling into MEM2 before WPAD starts takes nothing of it)
    bool opened = false;
    a.hi = wl_mem2_reserve_open(&c, a.hi, &opened);
    ASSERT(opened);
    ASSERT(lwbt_start(&a, &lowest) != 0u);
    ASSERT(lowest >= c.held_lo && disjoint(lowest, hi, c.claim_lo, c.claim_hi));
    // USB storage and the network after it: all of libogc's carves fit
    ASSERT(carve(&a, 18u * KB) != 0u);
    ASSERT(carve(&a, 64u * KB) >= c.held_lo);
    ASSERT_EQ(168u * KB, (unsigned)WL_MEM2_DRIVER_RESERVE);
    PASS();
}

TEST claim_needed_keeps_the_reserve_from_malloc(void) {
    // the Xbox runtime's claim (WL_MEM_CLAIM_NEEDED: the top 6 MB), malloc below it growing to the
    // arena's end before the first input poll
    const uint32_t lo = 0x90003000u, hi = 0x933E0000u, need = 6u * MB;
    WlMem2Claim c;
    Arena a;
    uint32_t lowest;
    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(lo, hi, need, 0, &c));
    ASSERT_EQ(hi - need, c.claim_lo);
    ASSERT_EQ(hi - need, c.arena_hi); // (the old split: SYS_SetArena2Hi(hi - limit))
    apply(&a, &c);
    malloc_fill(&a);
    ASSERT_EQ(0u, lwbt_start(&a, &lowest));

    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(lo, hi, need, WL_MEM2_DRIVER_RESERVE, &c));
    ASSERT_EQ(hi - need, c.claim_lo); // the claim is where it was
    ASSERT_EQ(c.claim_lo, c.held_hi);
    ASSERT_EQ(c.claim_lo - WL_MEM2_DRIVER_RESERVE, c.arena_hi);
    apply(&a, &c);
    malloc_fill(&a);
    bool opened;
    a.hi = wl_mem2_reserve_open(&c, a.hi, &opened);
    ASSERT(opened);
    ASSERT(lwbt_start(&a, &lowest) != 0u);
    ASSERT(lowest >= c.held_lo && lowest < c.held_hi);
    PASS();
}

TEST reserve_edges(void) {
    WlMem2Claim c;
    // an arena too small for both: the claim first, the reserve what is left
    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(0x90000000u, 0x90100000u, 1u * MB - 64u * KB,
                                        WL_MEM2_DRIVER_RESERVE, &c));
    ASSERT_EQ(64u * KB, c.held_hi - c.held_lo);
    ASSERT_EQ(0x90000000u, c.arena_hi);
    // a limit past the arena: all of it, nothing held
    ASSERT_EQ(WL_OK,
              wl_mem2_claim_plan(0x90000000u, 0x90100000u, 8u * MB, WL_MEM2_DRIVER_RESERVE, &c));
    ASSERT_EQ(0x90000000u, c.claim_lo);
    ASSERT_EQ(c.held_lo, c.held_hi);
    // claim-all with an arena smaller than the reserve, or empty: no claim
    ASSERT_EQ(WL_ERR_NOMEM,
              wl_mem2_claim_plan(0x90000000u, 0x90020000u, 0, WL_MEM2_DRIVER_RESERVE, &c));
    ASSERT_EQ(WL_ERR_NOMEM, wl_mem2_claim_plan(0x90000000u, 0x90000000u, 0, 0, &c));
    // the reserve cannot be opened once something carved below it since (the hi moved), nor twice
    ASSERT_EQ(WL_OK, wl_mem2_claim_plan(0x90002000u, 0x933E0000u, 0, WL_MEM2_DRIVER_RESERVE, &c));
    Arena a;
    apply(&a, &c);
    bool opened = true;
    ASSERT_EQ(a.hi - 64u * KB, wl_mem2_reserve_open(&c, a.hi - 64u * KB, &opened));
    ASSERT(!opened);
    a.hi = wl_mem2_reserve_open(&c, a.hi, &opened);
    ASSERT(opened && a.hi == c.held_hi);
    ASSERT_EQ(a.hi, wl_mem2_reserve_open(&c, a.hi, &opened));
    ASSERT(!opened);
    PASS();
}

// ---- The memory interface -----------------------------------------------------------------------

TEST mi_ranges(void) {
    uint16_t s = 0, e = 0;
    // the exception vectors after the OS globals' first KB (0x800000d0 is libogc's save area)
    ASSERT(wl_mi_range_kb(0x80000400u, 0x80001800u, &s, &e));
    ASSERT_EQ(1u, s);
    ASSERT_EQ(6u, e);
    // shrunk to whole KB inside
    ASSERT(wl_mi_range_kb(0x80004001u, 0x80728C00u, &s, &e));
    ASSERT_EQ(17u, s);
    ASSERT_EQ(0x728C00u >> 10, e);
    ASSERT(!wl_mi_range_kb(0x80000100u, 0x80000300u, &s, &e)); // less than a whole KB
    ASSERT(!wl_mi_range_kb(0x90000000u, 0x90100000u, &s, &e)); // MEM2: not the MI's
    ASSERT(!wl_mi_range_kb(0x81700000u, 0x81900000u, &s, &e));
    ASSERT(wl_mi_range_kb(0xC0000400u, 0xC0000800u, &s, &e)); // (the uncached view is MEM1 too)
    // two rights bits a range
    ASSERT_EQ(0xFFu, wl_mi_control(0xFFu, 0, 3));
    ASSERT_EQ(0xFDu, wl_mi_control(0xFFu, 0, 1));
    ASSERT_EQ(0xF7u, wl_mi_control(0xFFu, 1, 1));
    ASSERT_EQ(0xDFu, wl_mi_control(0xFFu, 2, 1));
    ASSERT_EQ(0x15u, wl_mi_control(wl_mi_control(wl_mi_control(0x3Fu, 0, 1), 1, 1), 2, 1));
    PASS();
}

SUITE(mem_bats) {
    RUN_TEST(bat_words_are_the_sdks);
    RUN_TEST(bat_mem2_code_gets_the_sdks_8_or_16_mb);
    RUN_TEST(bat_views_cover_exactly_the_ram);
    RUN_TEST(bat_make_refuses_bad_blocks);
    RUN_TEST(bat_plan_fits_only_libogcs_or_its_own);
    RUN_TEST(mem2_top_against_ios);
    RUN_TEST(claim_all_starves_bluetooth_without_the_reserve);
    RUN_TEST(claim_needed_keeps_the_reserve_from_malloc);
    RUN_TEST(reserve_edges);
    RUN_TEST(mi_ranges);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(mem_bats);
    GREATEST_MAIN_END();
}
