// SPDX-License-Identifier: MIT
// The diagnostic switch gxstatefull (off by default): at each frame's start GX is sent every BP, CP
// and XF register the draw path's state lives in, from the GX recording's shadow (gx_record.h: the
// register file as the FIFO's own bytes set it, decoded from GX_Init's first command on), with no
// "already set" skipping anywhere; a register the shadow never saw written goes to its documented
// default when GX.pdf gives one, and is otherwise left as the boot left it (and named in the boot's
// log line). The A/B of a colour fault seen live on the console but not in its replay (card 39
// gxfifo_06's olive floor, which card 42's gxdrawsync kept): gone with it, GX held other values
// than the ones sent (state left over from the boot, or a write the hardware did not take); kept,
// not the registers.
//
// This file is the part free of libogc (host-tested): which registers are sent, their defaults, and
// the bytes. The console's side (wii/gx_record_wii.c) arms the shadow before wl_gx_init, flushes
// the write-gather pipe at the frame's start (GX_Flush: the last commands into the ring, so the
// shadow has them before the copy goes after them), reads the ring, and stores these bytes into the
// pipe. The host has no FIFO: nothing is sent (gx_record_host.c).
//
// What is sent, in this order (the order gx_replay.c's send_state uses for a recording's snapshot,
// which the console replays drew right, card 40):
//   CP: the matrix indices (0x30, 0x40), the vertex descriptor (0x50, 0x60), the eight formats'
//   three VAT words
//       (0x70-0x77, 0x80-0x87, 0x90-0x97), the sixteen arrays' bases and strides (0xA0-0xBF), each
//       when known.
//   XF: memory (the matrices 0x000-0x0FF, normal 0x400-0x45F, post 0x500-0x5FF, lights 0x600-0x67F)
//   and the state
//       registers (0x1005, 0x1008-0x1012, 0x1018-0x1026, 0x103F-0x1047, 0x1050-0x1057), each known
//       word, a load a run of up to 16; the error, diagnostic, clock and counter registers
//       (0x1000-0x1004, 0x1006, 0x1007) and the unused ones never.
//   BP: the texture state flushed (BP 0x0F, the SDK's __GXFlushTextureState; man GXState "texture
//   flush issue"), then
//       every register that only sets, known or with a default (see wl_gx_statefull_bp_default),
//       never one that acts when written (0x23/0x24 and 0x57/0x67 the counters, 0x45 draw done,
//       0x46/0x69, 0x47/0x48 tokens, 0x52 the EFB copy, 0x55/0x56 the bounding box, 0x63 the
//       preload, 0x64/0x65 the TLUT load, 0x66 the invalidate, 0xFE the mask) nor one GX.pdf names
//       no state for; the TEV's colour registers and konsts (0xE0-0xE7, two sets told apart by bit
//       23) as GX_SetTevColor/GX_SetTevKColor write them (BG three times); then BP 0x0F again and
//       GXTexModeSync's BP 0x63 (man GXTexModeSync: the texture pipeline finished before the maps'
//       registers change).
#ifndef WL_PLATFORM_GX_STATEFULL_H
#define WL_PLATFORM_GX_STATEFULL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/platform/gx_record.h"

typedef struct WlGxStatefullSink {
    void *user;
    // a whole command's bytes (at most 5 + 4 * 16), in the FIFO's order
    void (*bytes)(void *user, const uint8_t *b, uint32_t n);
} WlGxStatefullSink;

typedef struct WlGxStatefullStats {
    uint32_t bytes;      // the FIFO's bytes sent
    uint32_t bp, cp, xf; // registers (XF: words) sent from the shadow
    uint32_t bp_default; // BP registers sent at their documented default (never written)
    uint32_t bp_left, cp_left,
        xf_left; // state registers never written and left alone (no documented default)
} WlGxStatefullStats;

// Whether BP register `reg` is one this switch sends (state that only sets: not a trigger, not
// unused)
bool wl_gx_statefull_bp_state(unsigned reg);
// Whether CP register `reg` / XF address `address` is one this switch sends
bool wl_gx_statefull_cp_state(unsigned reg);
bool wl_gx_statefull_xf_state(unsigned address);
// BP register `reg`'s documented default (GX.pdf, cited in gx_statefull.c) into *value: false when
// GX.pdf gives none (the register is then left alone while never written). The TEV's colour
// registers (0xE0-0xE7) are not covered here.
bool wl_gx_statefull_bp_default(unsigned reg, uint32_t *value);

// The commands that set every state register to the shadow's value (or its default) into `sink`;
// counts to *stats (may be NULL)
void wl_gx_statefull_build(const WlGxRegs *r, const WlGxStatefullSink *sink,
                           WlGxStatefullStats *stats);

// The state registers `r` never saw written, as text ("BP 05-0e(default) 27(default) ...; CP ...;
// XF ..."): a run of registers one entry, "(default)" on those sent at their default, the rest left
// to the boot. The text's length (truncated to `size`).
size_t wl_gx_statefull_unwritten_text(const WlGxRegs *r, char *buf, size_t size);

// ---- the platform's switch (wii/gx_record_wii.c; the host: logged, nothing sent)
// ---------------------------------- Set before wl_gx_init (the shadow must see GX_Init's first
// command: xbox/runtime/gxfifo.c reads the title folder's "gxstatefull" and the host's
// WL_XB_GXSTATEFULL). Logs under "GXREC": the switch at the boot, the never-written list at the
// first frame, and every WL_GX_STATEFULL_REPORT frames what a frame sends.
#define WL_GX_STATEFULL_REPORT 1800u
void wl_gx_statefull_set(bool on);
bool wl_gx_statefull_on(void);
// frames sent so far (0 on the host)
uint32_t wl_gx_statefull_frames(void);

#endif
