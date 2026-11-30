// SPDX-License-Identifier: MIT
// The FIFO read back (the switch "fifoverify", WL_XB_FIFOVERIFY; wii/gx_direct_wii.c): what a sampled indexed
// primitive's writer meant, as GX is to read it (its command's three bytes, then each vertex's 16-bit indices and
// words, big-endian), built apart from the pipe's loops (gx_pipe_words.h) by the plain walk of the layout's items,
// and found in the bytes read back from the FIFO's ring. Kept free of libogc so that a host test checks it against
// the loops and against windows of synthetic bytes.
#ifndef WL_PLATFORM_GX_FIFO_VERIFY_H
#define WL_PLATFORM_GX_FIFO_VERIFY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    WL_GX_FIFO_VERIFY_BYTES = 2048, // a primitive's first bytes compared (the rest counted, not kept)
    WL_GX_FIFO_VERIFY_INDICES = 32  // its first indices (each not the one before it) kept
};

typedef struct {
    uint8_t byte[WL_GX_FIFO_VERIFY_BYTES];
    uint32_t count; // the bytes meant (more than kept: the first WL_GX_FIFO_VERIFY_BYTES compared)
    uint16_t index[WL_GX_FIFO_VERIFY_INDICES];
    unsigned indices;
    bool unknown; // a vertex the record cannot follow (wl_gx_direct_vertex's): nothing to compare
} WlGxFifoRecord;

static inline void wl_gx_fifo_record_byte(WlGxFifoRecord *r, uint8_t b) {
    if (r->count < WL_GX_FIFO_VERIFY_BYTES) {
        r->byte[r->count] = b;
    }
    r->count++;
}

static inline void wl_gx_fifo_record_u16(WlGxFifoRecord *r, uint16_t v) {
    wl_gx_fifo_record_byte(r, (uint8_t)(v >> 8));
    wl_gx_fifo_record_byte(r, (uint8_t)v);
}

static inline void wl_gx_fifo_record_u32(WlGxFifoRecord *r, uint32_t v) {
    wl_gx_fifo_record_u16(r, (uint16_t)(v >> 16));
    wl_gx_fifo_record_u16(r, (uint16_t)v);
}

// a primitive's command: GX's primitive | the vertex format, then the vertices' count
static inline void wl_gx_fifo_record_begin(WlGxFifoRecord *r, uint8_t command, uint16_t vertices) {
    r->count = 0;
    r->indices = 0;
    r->unknown = false;
    wl_gx_fifo_record_byte(r, command);
    wl_gx_fifo_record_u16(r, vertices);
}

// a vertex's index, its first copy (the others: wl_gx_fifo_record_u16)
static inline void wl_gx_fifo_record_index(WlGxFifoRecord *r, uint16_t index) {
    wl_gx_fifo_record_u16(r, index);
    if (r->indices < WL_GX_FIFO_VERIFY_INDICES && (r->indices == 0 || r->index[r->indices - 1u] != index)) {
        r->index[r->indices++] = index;
    }
}

// `n` vertices of an indexed layout (order[i]: 0 an index, else that many words, taken in turn from `words`
// while `count` of them last; vertex v's index indices[v] - base, indices NULL: v): what
// wl_gx_direct_vertices_index means
static inline void wl_gx_fifo_record_vertices_index(WlGxFifoRecord *r, const uint8_t *order, unsigned order_count,
                                                    const uint32_t *indices, uint32_t base, uint32_t n,
                                                    const uint32_t *words, uint32_t count) {
    uint32_t v;
    unsigned i, k;

    for (v = 0; v < n; v++) {
        uint16_t index = (uint16_t)(indices != NULL ? indices[v] - base : v);
        const uint32_t *w = words;
        uint32_t left = count;
        bool noted = false;

        for (i = 0; i < order_count; i++) {
            if (order[i] == 0) {
                if (!noted) {
                    wl_gx_fifo_record_index(r, index);
                    noted = true;
                } else {
                    wl_gx_fifo_record_u16(r, index);
                }
                continue;
            }
            for (k = 0; k < order[i] && left != 0; k++, left--) {
                wl_gx_fifo_record_u32(r, *w++);
            }
        }
    }
}

// `n` vertices whose position alone is indexed: what wl_gx_direct_vertices_position_index means
static inline void wl_gx_fifo_record_position_index(WlGxFifoRecord *r, const uint32_t *indices, uint32_t base,
                                                    uint32_t first, uint32_t n, const uint32_t *const *vertices,
                                                    uint32_t skip, uint32_t count) {
    uint32_t v, i;

    for (v = 0; v < n; v++) {
        wl_gx_fifo_record_index(r, (uint16_t)(indices != NULL ? indices[first + v] - base : first + v));
        for (i = 0; i < count; i++) {
            wl_gx_fifo_record_u32(r, vertices[v][skip + i]);
        }
    }
}

// words as they are (wl_gx_direct_vertex_words's; each vertex's of wl_gx_direct_vertices_words)
static inline void wl_gx_fifo_record_words(WlGxFifoRecord *r, const uint32_t *words, uint32_t count) {
    uint32_t i;

    for (i = 0; i < count; i++) {
        wl_gx_fifo_record_u32(r, words[i]);
    }
}

typedef enum {
    WL_GX_FIFO_MATCH = 0, // the bytes meant found whole, at `at`
    WL_GX_FIFO_DIFFER,    // the command and its count found at `at`, the bytes differ from `first_difference` on
    WL_GX_FIFO_NOT_FOUND, // no place in the window starts with the command and its count
    WL_GX_FIFO_SHORT      // the window ends first (at `at`, matching while it lasts)
} WlGxFifoVerdict;

typedef struct {
    WlGxFifoVerdict verdict;
    uint32_t at;               // (an offset in the window)
    uint32_t first_difference; // (from `at`)
} WlGxFifoMatch;

// The record's first bytes (at most WL_GX_FIFO_VERIFY_BYTES) looked for in `window`, the FIFO's bytes from where
// the pipe was before the primitive's command to past its end: each place that starts with the command and its
// count compared (an earlier strip of the same command, the transform unit's flush, is passed over); a whole match
// wins, else the place that matched longest is told.
static inline WlGxFifoMatch wl_gx_fifo_find(const WlGxFifoRecord *r, const uint8_t *window, uint32_t bytes) {
    uint32_t want = r->count < WL_GX_FIFO_VERIFY_BYTES ? r->count : WL_GX_FIFO_VERIFY_BYTES, p, i;
    WlGxFifoMatch best = {WL_GX_FIFO_NOT_FOUND, 0, 0};

    if (want < 3u) {
        return best;
    }
    for (p = 0; p + 3u <= bytes; p++) {
        uint32_t room;

        if (window[p] != r->byte[0] || window[p + 1u] != r->byte[1] || window[p + 2u] != r->byte[2]) {
            continue;
        }
        room = bytes - p < want ? bytes - p : want;
        for (i = 3; i < room && window[p + i] == r->byte[i]; i++) {
        }
        if (i == want) {
            best.verdict = WL_GX_FIFO_MATCH;
            best.at = p;
            best.first_difference = want;
            return best;
        }
        if (best.verdict == WL_GX_FIFO_NOT_FOUND || i > best.first_difference) {
            best.verdict = i == room ? WL_GX_FIFO_SHORT : WL_GX_FIFO_DIFFER;
            best.at = p;
            best.first_difference = i;
        }
    }
    return best;
}

#endif
