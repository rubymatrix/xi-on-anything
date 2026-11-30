// SPDX-License-Identifier: MIT
// The Broadway's data address breakpoint (DABR, SPR 1013) as a diagnostic: one doubleword watched, the
// first load or store to it caught by the DSI handler, its PC recorded, the watch dropped, the access
// run again. It costs nothing until armed: no polling, no thread; the DSI handler looks at one bit of
// DSISR it already has.
//
// The register (Broadway user's manual 2.1.2's register list, "the optional data address breakpoint
// register"; the PowerPC Programming Environments manual 2.3.15): bits 0-28 the doubleword's address
// (DAB), bit 29 BT (match only when MSR[DR] is the same: 1 here, so the handlers' real-mode accesses never
// match), bit 30 DW (stores), bit 31 DR (loads). A match is a DSI before the access is done (BM 4.5.3
// p.172, Table 4-3 p.160: "DSI, DABR address match", priority 10), DSISR[9] set, DSISR[6] for a store, DAR
// the access's effective address. It compares effective addresses: a store to the same memory through
// another mapping (the uncached mirror, a guest page's PTE) is not seen.
//
// Armed only when the program's DSI handler passes a DSISR[9] fault to wl_dabr_dsi
// (wl_dabr_set_handler); otherwise libogc's handler would take the match as a crash. On the host and
// the big-endian test build the register is a variable (wl_dabr_register) and a test plays the DSI.
#pragma once

#include "wl/base/base.h"

#define WL_DABR_BT 0x4u
#define WL_DABR_DW 0x2u
#define WL_DABR_DR 0x1u
#define WL_DABR_DSISR_MATCH 0x00400000u // DSISR[9]
#define WL_DABR_DSISR_STORE 0x02000000u // DSISR[6]

typedef struct {
    uint32_t watched; // the address armed (the doubleword's: low 3 bits clear)
    uint32_t tag;     // the arming caller's word (a copy's count, an owner's)
    uint32_t pc;      // the access's instruction (SRR0)
    uint32_t dar;     // its effective address
    uint32_t dsisr;
    bool store;
} WlDabrHit;

// The DABR's value for a watch of the doubleword holding `ea` (BT set): stores, loads or both.
uint32_t wl_dabr_value(uintptr_t ea, bool stores, bool loads);

// The program's DSI handler passes breakpoint matches to wl_dabr_dsi (the Xbox runtime's: mem_wii.c).
void wl_dabr_set_handler(bool present);
bool wl_dabr_available(void);

// Arms the watch (any earlier one replaced); false, nothing armed, without a handler or with neither
// stores nor loads asked.
bool wl_dabr_arm(const void *ea, bool stores, bool loads, uint32_t tag);
void wl_dabr_disarm(void);
bool wl_dabr_armed(void);
// The watch off while the caller touches the doubleword itself, and back (nothing when it was not armed,
// or it was hit meanwhile).
void wl_dabr_pause(void);
void wl_dabr_resume(void);

// Exception context (the DSI handler, no FP, no small-data access): true when this DSI is the watch's
// match (DSISR[9] with a watch armed): recorded, the register cleared, the access to be run again. False
// for any other DSI, nothing changed.
bool wl_dabr_dsi(uint32_t dar, uint32_t dsisr, uint32_t pc);

// A hit since the last call (thread context): true and *out filled once per hit.
bool wl_dabr_take_hit(WlDabrHit *out);

// The register as last written (the console's mfspr; the host's variable).
uint32_t wl_dabr_register(void);
