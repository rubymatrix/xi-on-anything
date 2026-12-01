// SPDX-License-Identifier: MIT
// A zone draw's state as a raw GX display list (xi W5-1, docs/wii/zone-raw-design.md): the bytes libogc wrote into the
// FIFO for one real draw (its span between two marks), filtered by a register class table into the commands a later
// draw of the same record repeats. This file is the part free of libogc, tested on the host with synthetic spans
// (tests/wii_gxzone4raw_test.c); the console's side (wii/gx_direct_wii.c) reads the span and keeps the list.
//
// A span is GX's commands as the command processor reads them (gx_record.h): BP 0x61, CP 0x08, XF 0x10 and the indexed
// loads, NOPs, one CALL_DL (0x40) for the draw's vertex list, which ends it. Each register is of a class:
//   kept      in the list, in the span's order (the TEV, the maps, the raster, the layout's VCD/VAT/texgens)
//   per draw  not in the list; the draw loads it through the direct layer's shadowed setters before the call: the
//             viewport and the scissor (d3d8_view_apply; the capture's forgotten shadows write them inside the span), the
//             position and normal matrices (slot 0), the projection, the fog's registers, the texture factor (TEV REG2,
//             when the draw gives it: `tfp`), the lights and the channels' control and colours (the lighting's)
//   refused   a command that acts (draw done, a token, an EFB copy, a texture cache invalidate, a TLUT load, a primitive,
//             the scissor box offset, the metrics' select): the span is not a state a list may repeat
// A span that lacks a register every draw needs ("incomplete") is refused too: the list would rely on state set before it.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// what a refusal names (WlGxRawInfo.refused): the command kind in bits 16-19, the register or address below
enum { WL_GX_RAW_REF_BP = 1u << 16, WL_GX_RAW_REF_XF = 2u << 16, WL_GX_RAW_REF_XFIDX = 3u << 16, WL_GX_RAW_REF_OP = 4u << 16 };

enum {
    WL_GX_RAW_OK = 0,
    WL_GX_RAW_ACTION,     // a command that acts (a token, a copy, an invalidate, a draw done, a preload)
    WL_GX_RAW_PRIMITIVE,  // a primitive in the span (the transform unit's flush strip, a draw sent, not called)
    WL_GX_RAW_INCOMPLETE, // a register every draw needs is not in the span
    WL_GX_RAW_TLUT,       // a TLUT load (its palette is the device's pool's, recycled: not kept)
    WL_GX_RAW_PASS,       // pass state written inside the span (the scissor box offset, the metrics' select XF 0x1006)
    WL_GX_RAW_BAD,        // a command GX does not know, a load across two classes, a span cut short
    WL_GX_RAW_NOCALL,     // no vertex list called at the span's end, or more than one
    WL_GX_RAW_TOOBIG,     // the list would not fit its room
    WL_GX_RAW_WHY_COUNT
};

typedef struct WlGxRawInfo {
    uint32_t bytes;   // the list's bytes, padded to 32 with NOPs
    uint32_t kept, dropped, nops;
    uint32_t pe;      // the last BP 0x43 (the pipe's pixel and z format) value, 0xFFFFFFFF none
    uint32_t call_address, call_bytes; // the CALL_DL that ended the span
    uint32_t missing; // INCOMPLETE: the first register missing (bit 16: CP, bit 17: XF, else BP; low 16 its number)
    uint32_t bp_seen[8], cp_seen[8];
    uint32_t refused; // a refusal's command (WL_GX_RAW_REF_* | its register or address; 0 when not one register's)
    uint32_t xf_seen; // bit 0 the matrix slot, 1 the normal slot, 2 the projection (per draw, dropped), 3 texgens counted
} WlGxRawInfo;

// What of a span a draw whose record is `tfp` keeps. out: at least the span's bytes + 32 (the list is no longer than
// the span plus its padding). Returns WL_GX_RAW_OK (info->bytes the list's bytes, a multiple of 32, 0 if nothing is
// kept) or a refusal (info->bytes 0).
unsigned wl_gx_raw_filter(const uint8_t *span, uint32_t n, bool tfp, uint8_t *out, uint32_t cap, WlGxRawInfo *info);

const char *wl_gx_raw_why_name(unsigned why);

// The class of one register (for the tests and the dry check): 0 kept, 1 per draw, 2 refused, 3 pass
enum { WL_GX_RAW_KEPT = 0, WL_GX_RAW_DRAW, WL_GX_RAW_REFUSED, WL_GX_RAW_PASS_CLASS };
unsigned wl_gx_raw_bp_class(unsigned reg, bool tfp, uint32_t value);
// An XF load of `n` words at `address`: its class, or -1 across two classes
int wl_gx_raw_xf_class(unsigned address, unsigned n);
// The registers a list's effect on GX is read over (the dry check): is BP register `reg` / XF word `address` one a list
// of this class writes (kept), so that two register files are compared over them
bool wl_gx_raw_bp_compared(unsigned reg);
bool wl_gx_raw_xf_compared(unsigned address);

// ---- the indexed mode (xi W5-3, docs/wii/char-lists-design.md section 4.3) -----------------------------------------------
// A character group's capture span is a begin's state and the first half's geometry CALL_DL, whose primitives are indices
// into arrays the caller re-points every half. So the span also holds what a list must not: CP's array bases (0xA0-0xAF,
// written by each re-point), the vertex cache invalidate (0x48, an action that follows a re-point) and, for an env-mapped
// group, the load of the env stage's texgen matrix (the group's: sent at each hit). The pre-pass below drops those from a
// copy of the span, leaving the strides (0xB0+n), the VCD and the VAT in it (the geometry list's shape must equal them), and
// hands the copy to wl_gx_raw_filter, which then classes the rest as before.
typedef struct WlGxRawIndexed {
    uint16_t xf_drop_lo, xf_drop_hi; // an XF load wholly in [lo, hi) is dropped (the env stage's texture matrix); lo == hi: none
} WlGxRawIndexed;

typedef struct WlGxRawIndexedInfo {
    uint32_t arrays;  // bit n: CP 0xA0+n written in the span (dropped)
    uint32_t bases, invalidates, xf_dropped; // the commands dropped
} WlGxRawIndexedInfo;

// tmp: at least n bytes of scratch. Returns what wl_gx_raw_filter does, over the span less the dropped commands.
unsigned wl_gx_raw_filter_indexed(const uint8_t *span, uint32_t n, bool tfp, uint8_t *out, uint32_t cap, WlGxRawInfo *info,
                                  const WlGxRawIndexed *opt, uint8_t *tmp, WlGxRawIndexedInfo *ix);

// ---- (xi packet runtime, slice 2; docs/wii/packet-runtime-design.md 3.1) a list split into its program and map parts ------
// A filtered list (wl_gx_raw_filter's: BP, CP and XF loads, NOPs) routed into two kinds of list that write disjoint
// registers: P, the program (everything but a map's registers, in the list's order), and M[n] for each texture map n the
// list loads (BP 0x80-0x9B and 0xA0-0xBB of map n, each with the mask write before it), so that records with the same program
// share one P and records with the same texture copy, sampler and map share one M. The texture flush around the loads (BP
// 0x0F, the indirect mask's write before the first load, and 0x63, GXTexModeSync after the last) goes with every M list, before
// and after its loads as the list had them (written once more each: the mask's value is the same, the sync has no state); with
// no map loaded they stay in P. P is called first, then each M in the map's order: GX's registers after them are the list's
// (wl_gx_raw_split_verify reads both with WlGxParser). Refused (the list kept whole): a flush or sync between two loads, a mask
// write at the end, a command the filter does not make.
enum {
    WL_GX_RAW_SPLIT_OK = 0,
    WL_GX_RAW_SPLIT_ORDER, // a texture flush or sync between two map loads
    WL_GX_RAW_SPLIT_BAD,   // a command the filter does not keep (or cut short), a mask write with no write after it
    WL_GX_RAW_SPLIT_ROOM,  // an output would not fit its room
    WL_GX_RAW_SPLIT_WHYS
};
typedef struct WlGxRawSplit {
    uint32_t p_bytes;      // P's bytes, padded to 32 with NOPs
    uint32_t m_bytes[8];   // each map's (0: the map not loaded), padded to 32
    uint8_t maps;          // bit n: M[n] made
    uint32_t pe;           // P's last BP 0x43 (the pipe control), 0xFFFFFFFF none
    uint32_t p_cmds, m_cmds, flush_cmds; // the commands routed (the texture flush's counted once)
} WlGxRawSplit;
// out_p: at least n + 32 bytes; out_m[k]: each at least n + 32 bytes (or NULL for a map that may not be loaded: refused ROOM
// when it is)
unsigned wl_gx_raw_split(const uint8_t *list, uint32_t n, uint8_t *out_p, uint32_t cap_p, uint8_t *const out_m[8], uint32_t cap_m,
                         WlGxRawSplit *info);
const char *wl_gx_raw_split_why_name(unsigned why);
// The proof, for the tests and a dry check: the register file the whole list leaves (from `a`'s start) against what P and then
// each M leave (from `b`'s, the same start); true when every register either knows is the same in both (values and known bits,
// the TEV's colour and konst registers too). `a` and `b` are the caller's (two WlGxRegs: ~34 KB)
struct WlGxRegs;
bool wl_gx_raw_split_verify(const uint8_t *list, uint32_t n, const uint8_t *p, uint32_t pn, const uint8_t *const m[8],
                            const uint32_t mn[8], struct WlGxRegs *a, struct WlGxRegs *b);
