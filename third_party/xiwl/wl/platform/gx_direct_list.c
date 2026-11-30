// SPDX-License-Identifier: MIT
// The direct layer's display lists, the part both backends share (gx_direct_list.h): a recording written by the FIFO
// writer's loops (gx_pipe_words.h) with each store's bytes put into memory one after another in GX's order, so that
// a list holds the bytes the vertices' calls send the FIFO (the same loops: the same items, the same order); a
// layout's vertex stores packed as a shape, and the bytes a vertex and a list take.
#include "wl/platform/gx_direct_list.h"
#include "wl/platform/gx_shadow.h"

#include <stddef.h>
#include <string.h>

// (a store into the list: its bytes big-endian, as the Wii's processor writes them into the write-gather pipe, the
// next store after them; one byte at a time, as a list's items fall at any byte)
typedef struct ListOut {
    uint8_t *at;
} ListOut;

static inline __attribute__((always_inline)) void out8(ListOut *o, uint32_t v) {
    o->at[0] = (uint8_t)v;
    o->at += 1;
}

static inline __attribute__((always_inline)) void out16(ListOut *o, uint32_t v) {
    o->at[0] = (uint8_t)(v >> 8);
    o->at[1] = (uint8_t)v;
    o->at += 2;
}

static inline __attribute__((always_inline)) void out32(ListOut *o, uint32_t v) {
    o->at[0] = (uint8_t)(v >> 24);
    o->at[1] = (uint8_t)(v >> 16);
    o->at[2] = (uint8_t)(v >> 8);
    o->at[3] = (uint8_t)v;
    o->at += 4;
}

#define WL_PIPE_T ListOut *
#define WL_PIPE_W32(pipe, v) out32((pipe), (uint32_t)(v))
#define WL_PIPE_W16(pipe, v) out16((pipe), (uint32_t)(v))
#define WL_PIPE_W8(pipe, v) out8((pipe), (uint32_t)(v))
#include "wl/platform/gx_pipe_words.h"

const uint8_t wl_gx_list_opcode[7] = {0xB8u, 0xA8u, 0xB0u, 0x90u, 0x98u, 0xA0u, 0x80u};

uint64_t wl_gx_list_shape_of(unsigned nb, const uint8_t *order, unsigned order_count) {
    uint64_t shape = nb;
    unsigned i;

    if (nb > 2u || order == NULL || order_count == 0 || order_count > 12u) {
        return 0;
    }
    for (i = 0; i < order_count; i++) {
        const uint64_t code = order[i] == 0 ? 1u : (uint64_t)order[i] + 1u;

        if (code > 31u) {
            return 0;
        }
        shape |= code << (2u + 5u * i);
    }
    return shape;
}

unsigned wl_gx_list_shape_nb(uint64_t shape) {
    return (unsigned)(shape & 3u);
}

uint32_t wl_gx_direct_list_vertex_bytes(uint64_t shape, uint32_t count) {
    uint32_t bytes = (uint32_t)(shape & 3u), left = count;
    unsigned i;

    for (i = 0; i < 12u; i++) {
        const uint32_t code = (uint32_t)(shape >> (2u + 5u * i)) & 31u;
        uint32_t w;

        if (code == 0) {
            break;
        }
        if (code == 1u) {
            bytes += 2u;
            continue;
        }
        w = code - 1u < left ? code - 1u : left;
        bytes += 4u * w;
        left -= w;
    }
    return bytes;
}

uint32_t wl_gx_direct_list_room(uint64_t shape, uint32_t count, uint32_t primitives, uint32_t vertices) {
    uint64_t b = 3ull * primitives + (uint64_t)vertices * wl_gx_direct_list_vertex_bytes(shape, count);

    b = (b + 31u) & ~(uint64_t)31u;
    return b > 0xFFFFFFE0ull ? 0u : (uint32_t)b;
}

bool wl_gx_list_rec_begin(WlGxListRec *r, void *memory, uint32_t capacity) {
    memset(r, 0, sizeof *r);
    if (memory == NULL || ((uintptr_t)memory & 31u) != 0 || capacity == 0 || (capacity & 31u) != 0) {
        return false;
    }
    r->start = (uint8_t *)memory;
    r->at = r->start;
    r->end = r->start + capacity;
    r->on = true;
    return true;
}

void wl_gx_list_rec_primitive(WlGxListRec *r, WlGxDirectPrim prim, uint32_t count) {
    wl_gx_list_rec_close(r);
    if (r->failed) {
        return;
    }
    if ((unsigned)prim >= sizeof wl_gx_list_opcode || count == 0 || count > 65535u || r->end - r->at < 3) {
        r->failed = true;
        return;
    }
    // (GX_Begin's: the opcode with the format, the count big-endian)
    r->at[0] = (uint8_t)(wl_gx_list_opcode[prim] | WL_GX_LIST_FORMAT);
    r->at[1] = (uint8_t)(count >> 8);
    r->at[2] = (uint8_t)count;
    r->at += 3;
    r->open = true;
    r->left = count;
    r->primitives++;
    r->vertices += count;
}

// room for n vertices of nb matrix bytes and the items (count words) in the open primitive and the memory: false
// (failed) when there is none
bool wl_gx_list_rec_take(WlGxListRec *r, unsigned nb, const uint8_t *order, unsigned order_count, uint32_t n,
                         uint32_t count) {
    uint32_t vb = nb, left = count;
    unsigned i;

    if (r->failed || !r->open || n > r->left) {
        r->failed = true;
        return false;
    }
    for (i = 0; i < order_count; i++) {
        uint32_t w;

        if (order[i] == 0) {
            vb += 2u;
            continue;
        }
        w = order[i] < left ? order[i] : left;
        vb += 4u * w;
        left -= w;
    }
    if ((uint64_t)vb * n > (uint64_t)(r->end - r->at)) {
        r->failed = true;
        return false;
    }
    r->left -= n;
    return true;
}

void wl_gx_list_rec_index(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                          uint32_t base, uint32_t n, const uint32_t *words, uint32_t count) {
    ListOut o;

    if (!wl_gx_shadow_gxmat_old) {
        wl_gx_list_rec_index_words(r, order, order_count, indices, base, n, words, count); // (gxmat)
        return;
    }
    if (!wl_gx_list_rec_take(r, 0, order, order_count, n, count)) {
        return;
    }
    o.at = r->at;
    wl_gx_pipe_vertices_index(&o, order, order_count, indices, base, n, words, count);
    r->at = o.at;
}

void wl_gx_list_rec_matrix_index(WlGxListRec *r, unsigned nb, const uint8_t *matrix, const uint8_t *order,
                                 unsigned order_count, const uint32_t *indices, uint32_t base, uint32_t n,
                                 const uint32_t *words, uint32_t count) {
    ListOut o;

    if (!wl_gx_shadow_gxmat_old) {
        wl_gx_list_rec_matrix_index_words(r, nb, matrix, order, order_count, indices, base, n, words, count); // (gxmat)
        return;
    }
    if ((nb != 1u && nb != 2u) || !wl_gx_list_rec_take(r, nb, order, order_count, n, count)) {
        r->failed = true;
        return;
    }
    o.at = r->at;
    if (nb == 2u) {
        wl_gx_pipe_vertices_matrix2_index(&o, matrix, order, order_count, indices, base, n, words, count);
    } else {
        wl_gx_pipe_vertices_matrix_index(&o, matrix, order, order_count, indices, base, n, words, count);
    }
    r->at = o.at;
}

void wl_gx_list_rec_gather(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                           uint32_t base, uint32_t n, const WlGxDirectGather *from, uint32_t from_count) {
    const uint32_t *src[WL_GX_DIRECT_GATHER_MAX];
    uint32_t stride[WL_GX_DIRECT_GATHER_MAX], cnt[WL_GX_DIRECT_GATHER_MAX], words = 0;
    unsigned i;
    ListOut o;

    // (every item a run of words: the vertex's words its own; the room the runs' words, written whole, zeros past the
    // sources as the loop writes them)
    for (i = 0; i < order_count; i++) {
        if (order[i] == 0) {
            r->failed = true;
            return;
        }
        words += order[i];
    }
    from_count = from_count < WL_GX_DIRECT_GATHER_MAX ? from_count : WL_GX_DIRECT_GATHER_MAX;
    for (i = 0; i < from_count; i++) {
        src[i] = from[i].words;
        stride[i] = from[i].stride;
        cnt[i] = from[i].count;
    }
    if (!wl_gx_list_rec_take(r, 0, order, order_count, n, words)) {
        return;
    }
    o.at = r->at;
    wl_gx_pipe_vertices_gather(&o, order, order_count, indices, base, n, src, stride, cnt, from_count);
    r->at = o.at;
}

void wl_gx_list_rec_close(WlGxListRec *r) {
    if (r->open && r->left != 0) {
        r->failed = true; // (GX would read the next command as this primitive's vertices)
    }
    r->open = false;
}

uint32_t wl_gx_list_rec_end(WlGxListRec *r) {
    uint32_t bytes, pad;

    wl_gx_list_rec_close(r);
    r->on = false;
    if (r->failed || r->primitives == 0) {
        return 0;
    }
    bytes = (uint32_t)(r->at - r->start);
    pad = (32u - (bytes & 31u)) & 31u;
    if ((ptrdiff_t)pad > r->end - r->at) {
        return 0;
    }
    memset(r->at, 0, pad); // (GX_NOP: GX reads every byte up to the size called)
    r->at += pad;
    return bytes + pad;
}
