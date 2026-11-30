// SPDX-License-Identifier: MIT
// The direct layer's display lists (gx_direct.h, dlist), the part both backends share (gx_direct_list.c): a
// recording's bytes, written by the FIFO writer's own loops (gx_pipe_words.h) into memory a byte at a time in GX's
// order (big-endian), and a layout's vertex stores packed as a shape. Internal to wii/gx_direct_wii.c and
// host/gx_direct_host.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_direct.h"

// The vertex format the direct layer draws in (the Wii's DIRECT_FORMAT, GX_VTXFMT7): a list's opcodes carry it
enum { WL_GX_LIST_FORMAT = 7 };

// GX's primitive opcodes by WlGxDirectPrim, the format bits clear (GX.pdf Appendix C, Table C-1: GX_DRAW_POINTS
// 10111, GX_DRAW_LINES 10101, GX_DRAW_LINE_STRIP 10110, GX_DRAW_TRIANGLES 10010, GX_DRAW_TRIANGLE_STRIP 10011,
// GX_DRAW_TRIANGLE_FAN 10100, GX_DRAW_QUADS 10000, then VatIdx[2:0])
extern const uint8_t wl_gx_list_opcode[7];

// The shape of a vertex of `nb` matrix bytes (0, 1 or 2) and the items order[0..order_count) (0 a 16-bit index, else
// that many words): 2 bits of nb, then 5 bits an item (1 an index, w + 1 a run of w words, 0 the end). 0: more than
// twelve items, or a run of more than 30 words
uint64_t wl_gx_list_shape_of(unsigned nb, const uint8_t *order, unsigned order_count);
unsigned wl_gx_list_shape_nb(uint64_t shape);

// A recording (wl_gx_direct_list_begin to _end): its memory [start, end), the next byte, the primitives and vertices
// written, the vertices the open primitive still takes, whether it failed (did not fit, a short or long primitive, a
// vertex call a list does not take)
typedef struct WlGxListRec {
    uint8_t *start, *at, *end;
    uint32_t primitives, vertices, left;
    bool on, open, failed;
} WlGxListRec;
// begun into `memory` (32-byte aligned, `capacity` a multiple of 32): false when either is not
bool wl_gx_list_rec_begin(WlGxListRec *r, void *memory, uint32_t capacity);
// a primitive's opcode and 16-bit count (the vertices that follow must number `count`)
void wl_gx_list_rec_primitive(WlGxListRec *r, WlGxDirectPrim prim, uint32_t count);
// `n` vertices as wl_gx_pipe_vertices_index writes them (gx_direct.h wl_gx_direct_vertices_index)
void wl_gx_list_rec_index(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                          uint32_t base, uint32_t n, const uint32_t *words, uint32_t count);
// `n` vertices as wl_gx_pipe_vertices_matrix_index (nb 1) or _matrix2_index (nb 2) writes them
void wl_gx_list_rec_matrix_index(WlGxListRec *r, unsigned nb, const uint8_t *matrix, const uint8_t *order,
                                 unsigned order_count, const uint32_t *indices, uint32_t base, uint32_t n,
                                 const uint32_t *words, uint32_t count);
// (xi gxzone, 2026-11-23) `n` vertices of a layout with no indexed item, each vertex's own words gathered from `from`
// as wl_gx_pipe_vertices_gather writes them (gx_direct.h wl_gx_direct_vertices_gather): a list of vertices inline (the
// zone's: docs/wii.md "The zone on GX, PS2-style"). Failed for a layout with an indexed item (a list takes the same
// words at every vertex there)
void wl_gx_list_rec_gather(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                           uint32_t base, uint32_t n, const WlGxDirectGather *from, uint32_t from_count);
// the open primitive's end (failed when its vertices fell short)
void wl_gx_list_rec_close(WlGxListRec *r);
// the recording's end: its bytes padded with GX_NOP to a multiple of 32 (0: failed, or nothing recorded); r is off
uint32_t wl_gx_list_rec_end(WlGxListRec *r);

// gxmat (wave fps13): the recorders' stores a 16- or 32-bit store each where the loops make one (gx_direct_list_words.c:
// the bytes big-endian, at any byte, as the processor's misaligned store puts them; Broadway User's Manual 2.2.2: within
// a double word in one cycle) and not a byte at a time: the same bytes. wl_gx_list_rec_index and _matrix_index use
// them unless the switch d3d8gxmatold (gx_shadow.h wl_gx_shadow_gxmat_old) keeps the byte stores.
// (room for n vertices in the open primitive and the memory, taken; false: failed)
bool wl_gx_list_rec_take(WlGxListRec *r, unsigned nb, const uint8_t *order, unsigned order_count, uint32_t n,
                         uint32_t count);
void wl_gx_list_rec_index_words(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                                uint32_t base, uint32_t n, const uint32_t *words, uint32_t count);
void wl_gx_list_rec_matrix_index_words(WlGxListRec *r, unsigned nb, const uint8_t *matrix, const uint8_t *order,
                                       unsigned order_count, const uint32_t *indices, uint32_t base, uint32_t n,
                                       const uint32_t *words, uint32_t count);
