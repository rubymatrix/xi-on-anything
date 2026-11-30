// SPDX-License-Identifier: MIT
// (xi W5-1; docs/wii/zone-raw-design.md 6a and 17, docs/wii.md "Zone raw lists: libogc's lazy state after the list") A zone
// draw's raw display list called, with libogc's lazy state kept from rewriting what it wrote.
//
// libogc 3.1.0 (libogc.a's gx.o, disassembled) keeps copies of GX's packed registers and writes some of them lazily: the
// setter stores its copy and raises a bit of its dirty word (__gxregs + 0x30), and __GX_SetDirtyState writes the copies of
// the bits raised at the next GX_Begin, GX_CallDispList or GX_Flush, then clears the word:
//   0x0001      the texture coordinates' scales, BP 0x30-0x3F (__GX_SetSUTexRegs: for each stage up to its genMode copy's
//               count whose order has a map and a coordinate, that map's size and wrap as its last GX_LoadTexObj* gave
//               them): GX_SetTevOrder, GX_LoadTexObj(Preloaded), GX_SetIndTexOrder
//   0x0002      the indirect mask (__GX_UpdateBPMask: the GameCube's alone, empty on the Wii): GX_SetNumIndStages,
//               GX_SetIndTexOrder
//   0x0004      genMode, BP 0x00: GX_SetNumTevStages, _NumTexGens, _NumChans, _NumIndStages, _CullMode, _PixelFmt
//   0x0008      the vertex descriptor, CP 0x50/0x60 and XF 0x1008: GX_SetVtxDesc(v), GX_ClearVtxDesc, GX_SetMisc
//   0x0010      the vertex formats raised, CP 0x70-0x97: GX_SetVtxAttrFmt(v)
//   0x0F00      the channels' ambient and material colours, XF 0x100A-0x100D: GX_SetChanAmbColor, GX_SetChanMatColor
//   0xF000      the channels' controls, XF 0x100E-0x1011: GX_SetChanCtrl
//   0x00FF0000  the coordinates' generators, XF 0x1040-0x1057: GX_SetTexCoordGen(2)
//   0x01000000  the colour count, XF 0x1009 (from genMode's copy): GX_SetNumChans
//   0x02000000  the coordinate count, XF 0x103F (from genMode's copy): GX_SetNumTexGens
//   0x04000000  the matrix indices, CP 0x30/0x40 and XF 0x1018/0x1019: GX_SetCurrentMtx, GX_SetTexCoordGen(2)
// Written at once from a copy, no bit: the TEV orders BP 0x28-0x2F (GX_SetTevOrder, both stages of the pair), the PE
// control BP 0x43 (GX_PixModeSync, GX_SetZCompLoc, GX_SetPixelFmt), the blend BP 0x41 (GX_SetBlendMode and kin).
// A raw list writes those registers (but the channels', the draw's own loads) behind the copies. So after it nothing may
// raise a bit but the channels' or write a register from a copy: c214's dry check found BP 0x30 left at 512 where the
// record's texture is 256 wide (43,677 of 46,884 hits different), the shadows' forget after the list having followed the
// draw before's TEV orders (wl_tev_maps_follow: GX_SetTevOrder, bit 0x0001 raised, the scales then rewritten at the vertex
// list's call from libogc's copy of another texture's size).
#include <ogc/gx.h>
#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_shadow.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"
#include "wl/platform/wii/gx_wii_internal.h"

#ifdef WL_GX_STUB
// (the host's tests: tests/platform/gx_stub's model of libogc's dirty word and of the FIFO's BP writes)
static volatile uint32_t *lazy_locate(void) {
    return gx_stub_lazy_word();
}
static void bp_write(uint32_t word) {
    gx_stub_bp(word);
}
#else
// libogc's dirty word: its address read from two of libogc 3.1.0's own functions, which the link does not wrap, each
// loading it at its start (gx.o disassembled), and the two must agree:
//   GX_Flush:       lis r9,ha(__gxregs+0x30); stwu r1,-8(r1); lwz r9,lo(__gxregs+0x30)(r9); cmpwi r9,0
//   GX_PixModeSync: lis r9,0xCC00; li r10,0x61; ori r9,r9,0x8000; stb r10,0(r9); lis r10,ha(__gxregs+0x2B0);
//                   lwz r10,lo(__gxregs+0x2B0)(r10); stw r10,0(r9)   (the PE control's copy)
// then the word read as 0 right after a GX_Flush (which clears it). Any other code (another libogc): not found, the closes
// drop nothing (WlGxDirectRawStats.lazy_known 0)
static uint32_t lo16(uint32_t insn) {
    return ((insn & 0xFFFFu) ^ 0x8000u) - 0x8000u; // (an instruction's signed 16 bits, as the address it adds)
}
static volatile uint32_t *lazy_locate(void) {
    const uint32_t *f = (const uint32_t *)(uintptr_t)&GX_Flush, *p = (const uint32_t *)(uintptr_t)&GX_PixModeSync;
    uint32_t a, b;

    if ((f[0] & 0xFFFF0000u) != 0x3D200000u || f[1] != 0x9421FFF8u || (f[2] & 0xFFFF0000u) != 0x81290000u ||
        f[3] != 0x2C090000u) {
        return NULL;
    }
    if (p[0] != 0x3D20CC00u || p[1] != 0x39400061u || (p[4] & 0xFFFF0000u) != 0x3D400000u ||
        (p[5] & 0xFFFF0000u) != 0x814A0000u || p[6] != 0x91490000u) {
        return NULL;
    }
    a = (f[0] << 16) + lo16(f[2]) - 0x30u;
    b = (p[4] << 16) + lo16(p[5]) - 0x2B0u;
    if (a != b || (a & 3u) != 0u || a < 0x80000000u || a + 0x30u >= 0x81800000u) {
        return NULL;
    }
    GX_Flush();
    if (*(volatile uint32_t *)(uintptr_t)(a + 0x30u) != 0u) {
        return NULL;
    }
    return (volatile uint32_t *)(uintptr_t)(a + 0x30u);
}
static void bp_write(uint32_t word) {
    wgPipe->U8 = 0x61; // (a BP write: GX_LOAD_BP_REG's)
    wgPipe->U32 = word;
}
#endif

static int g_lazy_state; // 0 not looked for, 1 found, -1 not found
static volatile uint32_t *g_lazy;

bool wl_gx_wii_layout_behind; // (gx_wii_internal.h: set by a list's call, cleared by a layout's setters)
bool wl_gx_wii_raw_armed;     // (a close passed, its draw's check before the vertex list not yet made)

static volatile uint32_t *lazy_word(void) {
    if (g_lazy_state == 0) {
        g_lazy = lazy_locate();
        g_lazy_state = g_lazy != NULL ? 1 : -1;
    }
    return g_lazy;
}

bool wl_gx_wii_lazy_known(void) {
    return lazy_word() != NULL;
}

// (xi packet runtime, slice 2) the bits libogc owes now (0: none, or the word not found)
uint32_t wl_gx_wii_lazy_bits(void) {
    volatile uint32_t *w = lazy_word();

    return w != NULL ? *w : 0u;
}

void wl_gx_wii_raw_call(const void *list, uint32_t bytes) {
    (void)lazy_word(); // (found before the first list: its GX_Flush, if any, comes before the list)
    // libogc's GX_CallDispList: its lazy state flushed first (whatever the draw before owed: the copies of that state, the
    // list's own then written over them), then 0x40, the list's physical address and size
    GX_CallDispList((void *)(uintptr_t)list, bytes);
    wl_gx_shadow_fifo(WL_GX_FIFO_STATE, 9u);
    wl_gx_wii_note_commands();
    // The shadows the list wrote behind forgotten, the TEV's applied orders FIRST (tev.h's wl_tev_raw_forget: "so that the
    // maps' following sends none"): the maps' forget in wl_gx_invalidate_shadow then follows no order. Before (c214), it
    // followed the draw before's program (its stages unknown once forgotten, so each order sent): GX_SetTevOrder wrote
    // BP 0x28-0x2F over the list's and raised 0x0001, and the vertex list's call wrote the scales from libogc's copies.
    wl_tev_raw_forget();
    wl_gx_invalidate_shadow();
    wl_gx_shadow_epoch_move();
    // (c217) The layout's registers the list wrote are behind libogc's copies too, while the direct layer holds the list's
    // layout by its host side alone: the next wl_gx_direct_layout sends the layout whole, even the same one, so that the
    // copies are its own again. Before, it was left out: the next draw's TEV stage count or cull mode flushed genMode from
    // libogc's copy, the coordinate and colour counts the last layout sent's (c217's dry check: "the run left 004811,
    // begin 004810", 2,671 of 4,893), and a generator's set the matrix indices of the other coordinates likewise
    wl_gx_wii_layout_behind = true;
}

static GXColor unpack(uint32_t rgba) {
    GXColor c = {(u8)(rgba >> 24), (u8)(rgba >> 16), (u8)(rgba >> 8), (u8)rgba};
    return c;
}

bool wl_gx_wii_raw_preload(unsigned reg, uint32_t rgba, uint32_t pe) {
    if (wl_tev_regsync() == 1 && pe <= 0xFFFFFFu) {
        // (tevregsync's GX_PixModeSync is a write of BP 0x43 from libogc's copy, which after a list is the draw before's:
        // its z compare location may be another. The list's own value written instead: the same sync, the register the
        // list left)
        bp_write(0x43000000u | pe);
        wl_tev_regsync_note();
        GX_SetTevColor((u8)reg, unpack(rgba));
        return true;
    }
    wl_tev_preload_one(reg, rgba);
    return false;
}

uint32_t wl_gx_wii_raw_close(void) {
    volatile uint32_t *w = lazy_word();
    uint32_t bits;

    if (w == NULL) {
        return 0;
    }
    bits = *w & ~WL_GX_WII_LAZY_DRAW;
    if (bits != 0u) {
        // (the hardware holds the list's values of these registers, the draw's own; the copies are another draw's)
        *w &= WL_GX_WII_LAZY_DRAW;
    }
    wl_gx_wii_raw_armed = true;
    return bits;
}

// (c217) The close's check again right before the raw hit's vertex list: a bit raised since the close (a setter between the
// run's loads and the vertex list's call: the zone layer's, the draw's begin, primitive_state's own) would rewrite a
// register of the list from another draw's copy at that call; dropped as the close drops it, and returned to be counted.
// Expected none: the run's path from the close to the list sets no lazy register
uint32_t wl_gx_wii_raw_late(void) {
    volatile uint32_t *w = g_lazy; // (found by the close that armed it)
    uint32_t bits;

    if (!wl_gx_wii_raw_armed || w == NULL) {
        return 0;
    }
    wl_gx_wii_raw_armed = false;
    bits = *w & ~WL_GX_WII_LAZY_DRAW;
    if (bits != 0u) {
        *w &= WL_GX_WII_LAZY_DRAW;
    }
    return bits;
}

void wl_gx_wii_raw_disarm(void) {
    wl_gx_wii_raw_armed = false;
}
