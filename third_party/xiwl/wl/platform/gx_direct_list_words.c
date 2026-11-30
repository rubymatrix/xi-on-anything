// SPDX-License-Identifier: MIT
// gxmat (wave fps13): the display lists' recorders (gx_direct_list.c) with a store a store: each 16- or 32-bit store
// of the FIFO writer's loops (gx_pipe_words.h) one store of its bytes big-endian into the list, where gx_direct_list.c
// puts them a byte at a time (its ListOut). The same bytes in the same order: a list's items fall at any byte (the
// primitive's 3-byte header, 16-bit indices), and the processor stores a misaligned word in one access within a double
// word, in two across one (Broadway User's Manual 2.2.2, "Alignment and Misaligned Accesses": hardware support, no
// exception for a single-register integer store), where the bytes cost three shifts and four stores.
#include "wl/platform/gx_direct_list.h"

#include <stddef.h>
#include <string.h>

typedef struct ListOutW {
    uint8_t *at;
} ListOutW;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define LIST_BE32(v) (v)
#define LIST_BE16(v) (v)
#else
#define LIST_BE32(v) __builtin_bswap32(v)
#define LIST_BE16(v) __builtin_bswap16(v)
#endif

static inline __attribute__((always_inline)) void out8w(ListOutW *o, uint32_t v) {
    o->at[0] = (uint8_t)v;
    o->at += 1;
}

static inline __attribute__((always_inline)) void out16w(ListOutW *o, uint32_t v) {
    const uint16_t be = LIST_BE16((uint16_t)v);

    memcpy(o->at, &be, sizeof be); // (one sth)
    o->at += 2;
}

static inline __attribute__((always_inline)) void out32w(ListOutW *o, uint32_t v) {
    const uint32_t be = LIST_BE32(v);

    memcpy(o->at, &be, sizeof be); // (one stw)
    o->at += 4;
}

#define WL_PIPE_T ListOutW *
#define WL_PIPE_W32(pipe, v) out32w((pipe), (uint32_t)(v))
#define WL_PIPE_W16(pipe, v) out16w((pipe), (uint32_t)(v))
#define WL_PIPE_W8(pipe, v) out8w((pipe), (uint32_t)(v))
#include "wl/platform/gx_pipe_words.h"

void wl_gx_list_rec_index_words(WlGxListRec *r, const uint8_t *order, unsigned order_count, const uint32_t *indices,
                                uint32_t base, uint32_t n, const uint32_t *words, uint32_t count) {
    ListOutW o;

    if (!wl_gx_list_rec_take(r, 0, order, order_count, n, count)) {
        return;
    }
    o.at = r->at;
    // (the loops inlined here, the list's next byte in a register: the wrappers' out-of-line copy would keep it in memory)
    wl_pipe_vertices_index(&o, order, order_count, indices, base, n, words, count, false);
    r->at = o.at;
}

void wl_gx_list_rec_matrix_index_words(WlGxListRec *r, unsigned nb, const uint8_t *matrix, const uint8_t *order,
                                       unsigned order_count, const uint32_t *indices, uint32_t base, uint32_t n,
                                       const uint32_t *words, uint32_t count) {
    ListOutW o;

    if ((nb != 1u && nb != 2u) || !wl_gx_list_rec_take(r, nb, order, order_count, n, count)) {
        r->failed = true;
        return;
    }
    o.at = r->at;
    if (nb == 2u) {
        wl_pipe_vertices_matrix_index(&o, matrix, order, order_count, indices, base, n, words, count, true);
    } else {
        wl_pipe_vertices_matrix_index(&o, matrix, order, order_count, indices, base, n, words, count, false);
    }
    r->at = o.at;
}
