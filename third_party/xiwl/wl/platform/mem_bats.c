// SPDX-License-Identifier: MIT
// The console's memory map as numbers (mem_bats.h): pure, the same on every target.
#include "wl/platform/mem_bats.h"

#include <string.h>

#define MEM1_EA 0x80000000u
#define MEM2_EA 0x90000000u
#define MEM2_PA 0x10000000u
#define MB (1024u * 1024u)
#define BEPI_MASK 0xFFFE0000u

static bool pow2(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

bool wl_bat_make(uint32_t ea, uint32_t pa, uint32_t bytes, uint32_t wimg, uint32_t pp, WlBat *out) {
    memset(out, 0, sizeof *out);
    if (!pow2(bytes) || bytes < WL_BAT_MIN || bytes > WL_BAT_MAX || (ea & (bytes - 1u)) != 0u ||
        (pa & (bytes - 1u)) != 0u || wimg > 15u || pp > 3u) {
        return false;
    }
    uint32_t bl = bytes / WL_BAT_MIN - 1u; // (BM 5.1 Table 5-2: 0x000 128 KB .. 0x7FF 256 MB)
    out->upper = (ea & BEPI_MASK) | (bl << 2) | 2u | 1u; // Vs, Vp
    out->lower = (pa & BEPI_MASK) | (wimg << 3) | pp;
    return true;
}

uint32_t wl_bat_bytes(WlBat bat) {
    if ((bat.upper & 3u) == 0u) {
        return 0;
    }
    uint32_t bl = (bat.upper >> 2) & 0x7FFu;
    if ((bl & (bl + 1u)) != 0u) { // (BL is a run of low ones)
        return 0;
    }
    return (bl + 1u) * WL_BAT_MIN;
}

bool wl_bat_maps(WlBat bat, uint32_t ea, uint32_t *pa) {
    uint32_t n = wl_bat_bytes(bat);
    if (n == 0u) {
        return false;
    }
    uint32_t block = ~(n - 1u);
    if ((ea & block) != (bat.upper & BEPI_MASK & block)) {
        return false;
    }
    if (pa != NULL) {
        *pa = (bat.lower & BEPI_MASK & block) | (ea & (n - 1u));
    }
    return true;
}

static uint32_t largest_pow2_at_most(uint32_t v) {
    uint32_t p = 1u;
    while (p <= v / 2u) {
        p *= 2u;
    }
    return p;
}

WlResult wl_bat_plan_exact(uint32_t mem1_bytes, uint32_t mem2_bytes, WlBatPlan *out) {
    memset(out, 0, sizeof *out);
    if (mem1_bytes < WL_BAT_MIN || mem1_bytes > WL_BAT_MAX || !pow2(mem2_bytes) ||
        mem2_bytes < WL_BAT_MIN || mem2_bytes > WL_BAT_MAX) {
        return WL_ERR_ARG;
    }
    // MEM1 as the SDK's Config24MB: the largest block first, the rest (a power of two below it, so
    // aligned to itself at the first block's end) in BAT2
    uint32_t first = largest_pow2_at_most(mem1_bytes);
    uint32_t rest = mem1_bytes - first;
    if (rest != 0u && (!pow2(rest) || rest < WL_BAT_MIN)) {
        return WL_ERR_ARG;
    }
    WlBatPlan p;
    memset(&p, 0, sizeof p);
    if (!wl_bat_make(MEM1_EA, 0u, first, WL_BAT_WIMG_CACHED, WL_BAT_PP_RW, &p.dbat0) ||
        (rest != 0u &&
         !wl_bat_make(MEM1_EA + first, first, rest, WL_BAT_WIMG_CACHED, WL_BAT_PP_RW, &p.dbat2)) ||
        !wl_bat_make(MEM2_EA, MEM2_PA, mem2_bytes, WL_BAT_WIMG_CACHED, WL_BAT_PP_RW, &p.dbat4)) {
        return WL_ERR_ARG;
    }
    p.ibat0 = p.dbat0;
    p.ibat2 = p.dbat2;
    // (IBAT4 stays invalid: no code from MEM2, OS guide 3.5 p.26)
    *out = p;
    return WL_OK;
}

WlResult wl_bat_plan_mem2_code(WlBatPlan *plan, uint32_t code_end) {
    if (code_end == 0u) {
        memset(&plan->ibat4, 0, sizeof plan->ibat4);
        return WL_OK;
    }
    if (code_end > 16u * MB) {
        return WL_ERR_RANGE;
    }
    uint32_t block = code_end > 8u * MB ? 16u * MB : 8u * MB;
    if (wl_bat_bytes(plan->dbat4) < block) {
        return WL_ERR_ARG;
    }
    WlBat b;
    if (!wl_bat_make(MEM2_EA, MEM2_PA, block, WL_BAT_WIMG_CACHED, WL_BAT_PP_RW, &b)) {
        return WL_ERR_ARG;
    }
    plan->ibat4 = b;
    return WL_OK;
}

// A slot the plan may write: empty, or the cached view the plan itself or libogc puts there.
static bool slot_fits(WlBat bat, uint32_t ea, uint32_t pa) {
    uint32_t got;
    return (bat.upper & 3u) == 0u ||
           (wl_bat_maps(bat, ea, &got) && got == pa && (bat.upper & BEPI_MASK) == ea);
}

bool wl_bat_plan_fits(const WlBat d[8], const WlBat i[8], const char **why) {
    static const struct {
        unsigned n;
        uint32_t ea, pa;
        const char *name[2];
    } k_slots[] = {
        {0, MEM1_EA, 0u, {"DBAT0", "IBAT0"}},
        {2, MEM1_EA + 16u * MB, 16u * MB, {"DBAT2", "IBAT2"}},
        {4, MEM2_EA, MEM2_PA, {"DBAT4", "IBAT4"}},
    };
    for (unsigned k = 0; k < sizeof k_slots / sizeof k_slots[0]; k++) {
        const WlBat *bats[2] = {d, i};
        for (unsigned s = 0; s < 2u; s++) {
            WlBat bat = bats[s][k_slots[k].n];
            // (BAT2 may also hold the second half of a plan for another MEM1 size: any block
            // that continues MEM1's cached view at its own physical offset)
            bool ok = slot_fits(bat, k_slots[k].ea, k_slots[k].pa) ||
                      (k_slots[k].n == 2u && (bat.upper & BEPI_MASK) - MEM1_EA < WL_BAT_MAX &&
                       slot_fits(bat, bat.upper & BEPI_MASK, (bat.upper & BEPI_MASK) - MEM1_EA));
            if (!ok) {
                if (why != NULL) {
                    *why = k_slots[k].name[s];
                }
                return false;
            }
        }
    }
    if (why != NULL) {
        *why = NULL;
    }
    return true;
}

void wl_mem2_top_check(const WlIosLowMem *lm, uint32_t arena_hi, WlMem2Top *out) {
    memset(out, 0, sizeof *out);
    out->top = arena_hi;
    out->mem2_size =
        lm->mem2_size == 64u * MB || lm->mem2_size == 128u * MB ? lm->mem2_size : 64u * MB;
    uint32_t end = MEM2_EA + out->mem2_size;
    bool plausible = (lm->mem2_size == 64u * MB || lm->mem2_size == 128u * MB) &&
                     lm->usable_hi > MEM2_EA && lm->usable_hi <= end && lm->usable_lo >= MEM2_EA &&
                     lm->usable_lo < lm->usable_hi && lm->ipc_lo > MEM2_EA &&
                     lm->ipc_lo < lm->ipc_hi && lm->ipc_hi <= end;
    if (!plausible) {
        out->verdict = WL_MEM2_TOP_UNKNOWN;
        return;
    }
    uint32_t safe = (lm->usable_hi < lm->ipc_lo ? lm->usable_hi : lm->ipc_lo) & ~31u;
    if (arena_hi <= safe) {
        out->verdict = WL_MEM2_TOP_INSIDE;
    } else {
        out->verdict = WL_MEM2_TOP_LOWERED;
        out->top = safe;
    }
}

WlResult wl_mem2_claim_plan(uint32_t lo, uint32_t hi, uint32_t limit, uint32_t reserve,
                            WlMem2Claim *out) {
    memset(out, 0, sizeof *out);
    reserve = (uint32_t)(((uint64_t)reserve + 31u) & ~(uint64_t)31u);
    if (hi <= lo) {
        return WL_ERR_NOMEM;
    }
    uint32_t avail = hi - lo;
    if (limit == 0u) {
        // all of it but the reserve: the arena left is the reserve, held empty
        if (avail <= reserve) {
            return WL_ERR_NOMEM;
        }
        out->claim_lo = lo;
        out->claim_hi = hi - reserve;
        out->held_lo = hi - reserve;
        out->held_hi = hi;
        out->arena_lo = reserve != 0u ? hi - reserve : hi;
        out->arena_hi = hi - reserve;
        return WL_OK;
    }
    // the top `limit` bytes, the reserve under them, malloc's part below
    uint32_t claim = limit < avail ? limit & ~31u : avail;
    if (claim == 0u) {
        return WL_ERR_NOMEM;
    }
    uint32_t r = reserve < avail - claim ? reserve : avail - claim;
    out->claim_lo = hi - claim;
    out->claim_hi = hi;
    out->held_lo = hi - claim - r;
    out->held_hi = hi - claim;
    out->arena_lo = lo;
    out->arena_hi = hi - claim - r;
    return WL_OK;
}

uint32_t wl_mem2_reserve_open(const WlMem2Claim *c, uint32_t arena_hi_now, bool *opened) {
    bool ok = c->held_hi > c->held_lo && arena_hi_now == c->held_lo;
    if (opened != NULL) {
        *opened = ok;
    }
    return ok ? c->held_hi : arena_hi_now;
}

bool wl_mi_range_kb(uint32_t lo, uint32_t hi, uint16_t *start_kb, uint16_t *end_kb) {
    // (cached 0x8..., uncached 0xC... or physical: MEM1 is physical 0..24 MB)
    uint32_t plo = lo & 0x3FFFFFFFu, phi = hi & 0x3FFFFFFFu;
    if (hi <= lo || phi <= plo || phi > 24u * MB) {
        return false;
    }
    uint32_t s = (plo + 1023u) >> 10, e = phi >> 10;
    if (s >= e) {
        return false;
    }
    *start_kb = (uint16_t)s;
    *end_kb = (uint16_t)e;
    return true;
}

uint16_t wl_mi_control(uint16_t control, unsigned n, unsigned rights) {
    unsigned shift = 2u * (n & 3u);
    return (uint16_t)((control & ~(3u << shift)) | ((rights & 3u) << shift));
}
