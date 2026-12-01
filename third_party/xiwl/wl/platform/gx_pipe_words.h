// SPDX-License-Identifier: MIT
// The loops that put a vertex's words into the write-gather pipe (wii/gx_direct_wii.c), kept apart
// from libogc so that a host test checks the words and their order and ppc-be counts the
// instructions. The includer defines, before this file, the pipe and how one store reaches it:
//     WL_PIPE_T              the pipe's type, held in a register for a whole call (the Wii: a pointer
//                            to libogc's WGPipe, read once; a test: a recorder)
//     WL_PIPE_W32(pipe, v)   a 32-bit store of v      WL_PIPE_W16(pipe, v)   a 16-bit store of v
// (and WL_PIPE_W8(pipe, v), an 8-bit store, for the matrix palette's loops: wl_gx_pipe_vertices_matrix)
// and, if it has them, how two words move at once (the pipe takes 8-byte stores too: on the Wii lfd
// and stfd, which move any 64 bits as they are, one load and one store for two words):
//     WL_PIPE_D              the type that holds them      WL_PIPE_LD64(p)   the words p[0] and p[1]
//     WL_PIPE_ST64(pipe, d)  an 8-byte store of d, p[0]'s bytes first
// (undefined: two 32-bit stores, the same bytes in the same order). WL_PIPE_PPC_FP64 defined before
// this file gives the PowerPC's: lfd and stfd.
// The pipe takes a store as it comes, so the loops only keep the order and spend as little else as
// they can: the pointer read once, a vertex of a size known at compile time written without a loop
// counter, four words read before they are written (a load's latency does not stall the stores
// behind it). The "64" forms (wl_gx_pipe_vertices64, wl_gx_pipe_vertices_index64) move two words with
// a load and a store, and put two vertices' lone indices in one 32-bit store: the same stream in fewer
// instructions.
#ifndef WL_PLATFORM_GX_PIPE_WORDS_H
#define WL_PLATFORM_GX_PIPE_WORDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef WL_PIPE_T
#error "define WL_PIPE_T, WL_PIPE_W32 and WL_PIPE_W16 before gx_pipe_words.h"
#endif

#ifdef WL_PIPE_PPC_FP64
// (the words' 64 bits through a floating-point register untouched: lfd and stfd convert nothing, and
// a word-aligned operand is all the 750 asks of them)
#define WL_PIPE_D double
static inline __attribute__((always_inline)) double wl_pipe_lfd(const uint32_t *p) {
    double d;

    __asm__("lfd%U1%X1 %0,%1" : "=f"(d) : "m"(*(const struct { uint32_t w[2]; } *)p));
    return d;
}
#define WL_PIPE_LD64(p) wl_pipe_lfd(p)
// (the store's operand a memory one: an address of the pipe register plus a displacement, as WL_PIPE_LOCAL's, is
// folded into the stfd and not added first; an includer's own WL_PIPE_ST64, a test's recorder, kept)
#ifndef WL_PIPE_ST64
#define WL_PIPE_ST64(pipe, d)                                                                                         \
    __asm__ volatile("stfd%U0%X0 %1,%0" : "=m"(*(volatile struct { uint32_t w[2]; } *)(void *)(pipe)) : "f"(d) : "memory")
#endif
#endif

#ifndef WL_PIPE_ST64
#define WL_PIPE_D uint64_t
#define WL_PIPE_LD64(p) ((uint64_t)(p)[0] << 32 | (p)[1])
#define WL_PIPE_ST64(pipe, d)                         \
    do {                                              \
        WL_PIPE_W32((pipe), (uint32_t)((d) >> 32));   \
        WL_PIPE_W32((pipe), (uint32_t)(d));           \
    } while (0)
#endif

// `count` words, a constant after inlining, two a move: four pairs read, four written, then the rest
static inline __attribute__((always_inline)) void wl_pipe_fixed64(WL_PIPE_T pipe, const uint32_t *w,
                                                                  const unsigned count) {
    unsigned i = 0;

#pragma GCC unroll 4
    for (; i + 8u <= count; i += 8u) {
        WL_PIPE_D a = WL_PIPE_LD64(w + i), b = WL_PIPE_LD64(w + i + 2u), c = WL_PIPE_LD64(w + i + 4u),
                  e = WL_PIPE_LD64(w + i + 6u);

        WL_PIPE_ST64(pipe, a);
        WL_PIPE_ST64(pipe, b);
        WL_PIPE_ST64(pipe, c);
        WL_PIPE_ST64(pipe, e);
    }
    if (count - i >= 6u) {
        WL_PIPE_D a = WL_PIPE_LD64(w + i), b = WL_PIPE_LD64(w + i + 2u), c = WL_PIPE_LD64(w + i + 4u);

        WL_PIPE_ST64(pipe, a);
        WL_PIPE_ST64(pipe, b);
        WL_PIPE_ST64(pipe, c);
        i += 6u;
    } else if (count - i >= 4u) {
        WL_PIPE_D a = WL_PIPE_LD64(w + i), b = WL_PIPE_LD64(w + i + 2u);

        WL_PIPE_ST64(pipe, a);
        WL_PIPE_ST64(pipe, b);
        i += 4u;
    } else if (count - i >= 2u) {
        WL_PIPE_D a = WL_PIPE_LD64(w + i);

        WL_PIPE_ST64(pipe, a);
        i += 2u;
    }
    if (count - i == 1u) {
        uint32_t a = w[i];

        WL_PIPE_W32(pipe, a);
    }
}

// `count` words, a constant after inlining: four read, four written, then the rest
static inline __attribute__((always_inline)) void wl_pipe_fixed(WL_PIPE_T pipe, const uint32_t *w,
                                                                const unsigned count) {
    unsigned i = 0;

#pragma GCC unroll 8
    for (; i + 4u <= count; i += 4u) {
        uint32_t a = w[i], b = w[i + 1u], c = w[i + 2u], e = w[i + 3u];

        WL_PIPE_W32(pipe, a);
        WL_PIPE_W32(pipe, b);
        WL_PIPE_W32(pipe, c);
        WL_PIPE_W32(pipe, e);
    }
    if (count - i == 3u) {
        uint32_t a = w[i], b = w[i + 1u], c = w[i + 2u];

        WL_PIPE_W32(pipe, a);
        WL_PIPE_W32(pipe, b);
        WL_PIPE_W32(pipe, c);
    } else if (count - i == 2u) {
        uint32_t a = w[i], b = w[i + 1u];

        WL_PIPE_W32(pipe, a);
        WL_PIPE_W32(pipe, b);
    } else if (count - i == 1u) {
        uint32_t a = w[i];

        WL_PIPE_W32(pipe, a);
    }
}

// `count` words of any number: the same, with the count read at run time
static inline void wl_gx_pipe_words(WL_PIPE_T pipe, const uint32_t *w, uint32_t count) {
    while (count >= 4u) {
        uint32_t a = w[0], b = w[1], c = w[2], e = w[3];

        WL_PIPE_W32(pipe, a);
        WL_PIPE_W32(pipe, b);
        WL_PIPE_W32(pipe, c);
        WL_PIPE_W32(pipe, e);
        w += 4;
        count -= 4u;
    }
    while (count != 0) {
        WL_PIPE_W32(pipe, *w);
        w++;
        count--;
    }
}

// the same, two a move
static inline void wl_gx_pipe_words64(WL_PIPE_T pipe, const uint32_t *w, uint32_t count) {
    while (count >= 4u) {
        WL_PIPE_D a = WL_PIPE_LD64(w), b = WL_PIPE_LD64(w + 2);

        WL_PIPE_ST64(pipe, a);
        WL_PIPE_ST64(pipe, b);
        w += 4;
        count -= 4u;
    }
    if (count >= 2u) {
        WL_PIPE_D a = WL_PIPE_LD64(w);

        WL_PIPE_ST64(pipe, a);
        w += 2;
        count -= 2u;
    }
    if (count != 0) {
        WL_PIPE_W32(pipe, *w);
    }
}

// the largest vertex written by the loops of a size known at compile time (the rest by the loop above)
#define WL_PIPE_FIXED_MAX 16u

// where vertex v's words are: vertices[v], or (`by_ref`: drawoh2, no list of pointers made first) at origin plus
// refs[v] vertices of `n` words, a constant after inlining (origin an address less the references' base: wrapping
// arithmetic on uintptr_t, the sum the vertex's address)
#define WL_PIPE_VERTEX(v, n)                                                                                         \
    (by_ref ? (const uint32_t *)(origin + (uintptr_t)refs[v] * (uintptr_t)((n) * 4u)) : vertices[v])

// `n` vertices of `count` words each (vertices[v] their words), in order; `wide`: two words a move
static inline __attribute__((always_inline)) void wl_pipe_vertices(WL_PIPE_T pipe, const uint32_t *const *vertices,
                                                                   uintptr_t origin, const uint32_t *refs,
                                                                   uint32_t n, uint32_t count, const bool wide,
                                                                   const bool by_ref) {
    uint32_t v;

    switch (count) {
#define WL_PIPE_CASE(N)                                                 \
    case N:                                                             \
        for (v = 0; v < n; v++) {                                       \
            if (wide) {                                                 \
                wl_pipe_fixed64(pipe, WL_PIPE_VERTEX(v, N), N);         \
            } else {                                                    \
                wl_pipe_fixed(pipe, WL_PIPE_VERTEX(v, N), N);           \
            }                                                           \
        }                                                               \
        return;
        WL_PIPE_CASE(1u)
        WL_PIPE_CASE(2u)
        WL_PIPE_CASE(3u)
        WL_PIPE_CASE(4u)
        WL_PIPE_CASE(5u)
        WL_PIPE_CASE(6u)
        WL_PIPE_CASE(7u)
        WL_PIPE_CASE(8u)
        WL_PIPE_CASE(9u)
        WL_PIPE_CASE(10u)
        WL_PIPE_CASE(11u)
        WL_PIPE_CASE(12u)
        WL_PIPE_CASE(13u)
        WL_PIPE_CASE(14u)
        WL_PIPE_CASE(15u)
        WL_PIPE_CASE(16u)
#undef WL_PIPE_CASE
    default:
        for (v = 0; v < n; v++) {
            if (wide) {
                wl_gx_pipe_words64(pipe, WL_PIPE_VERTEX(v, count), count);
            } else {
                wl_gx_pipe_words(pipe, WL_PIPE_VERTEX(v, count), count);
            }
        }
        return;
    }
}

static inline void wl_gx_pipe_vertices(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n, uint32_t count) {
    wl_pipe_vertices(pipe, vertices, 0, NULL, n, count, false, false);
}

static inline void wl_gx_pipe_vertices64(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n,
                                         uint32_t count) {
    wl_pipe_vertices(pipe, vertices, 0, NULL, n, count, true, false);
}

// drawoh2: the same vertices by reference, vertex v's words at words + (refs[v] - base) * count
static inline uintptr_t wl_pipe_origin(const uint32_t *words, uint32_t base, uint32_t count) {
    return (uintptr_t)(const void *)words - (uintptr_t)base * (uintptr_t)count * 4u;
}

static inline void wl_gx_pipe_refs(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                   uint32_t n, uint32_t count) {
    wl_pipe_vertices(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, false, true);
}

static inline void wl_gx_pipe_refs64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                     uint32_t n, uint32_t count) {
    wl_pipe_vertices(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, true, true);
}

// An indexed layout's vertex is a list of items, each a 16-bit index or a run of words (order[i]: 0 an
// index, else that many words, taken in turn from `words` while `count` of them last), as
// WlGxDirect describes them. `n` vertices: vertex v's index is indices[v] - base (indices NULL: v).
#define WL_PIPE_ITEMS_MAX 32u

// `count` (a constant) 16-bit copies of an index, pairs of them as one 32-bit store
static inline __attribute__((always_inline)) void wl_pipe_index_run(WL_PIPE_T pipe, uint16_t index,
                                                                    const unsigned count) {
    const uint32_t pair = (uint32_t)index * 0x10001u;
    unsigned i = 0;

    for (; i + 2u <= count; i += 2u) {
        WL_PIPE_W32(pipe, pair);
    }
    if (i < count) {
        WL_PIPE_W16(pipe, index);
    }
}

// (`wide`: a lone index or three of them paired with the next vertex's in 32-bit stores, two words in one move)
static inline __attribute__((always_inline)) void wl_pipe_vertices_index(WL_PIPE_T pipe, const uint8_t *order,
                                                                         unsigned order_count, const uint32_t *indices,
                                                                         uint32_t base, uint32_t n,
                                                                         const uint32_t *words, uint32_t count,
                                                                         const bool wide) {
    // (the vertex's stores flattened once: the same words follow every vertex's indices)
    uint32_t item[WL_PIPE_ITEMS_MAX];
    uint8_t is_index[WL_PIPE_ITEMS_MAX];
    unsigned i, k, items = 0, indexes = 0, remaining = count, sends_words = 0;
    uint32_t v;

    for (i = 0; i < order_count; i++) {
        if (order[i] == 0) {
            indexes++;
        } else if (count != 0) {
            sends_words = 1;
        }
    }
    if (!sends_words) {
        // (indices alone: nothing to flatten)
        items = indexes;
        order_count = 0;
    }
    for (i = 0; i < order_count; i++) {
        if (order[i] == 0) {
            if (items < WL_PIPE_ITEMS_MAX) {
                is_index[items] = 1;
                item[items] = 0;
            }
            items++;
            continue;
        }
        for (k = 0; k < order[i] && remaining != 0; k++, remaining--) {
            if (items < WL_PIPE_ITEMS_MAX) {
                is_index[items] = 0;
                item[items] = *words;
            }
            items++;
            words++;
        }
    }
    if (items == indexes) {
        // (every attribute indexed: the vertex's index for each)
        // (two indices side by side are the four bytes of one 32-bit store, the stream the same)
        if (wide && items == 1u && indices != NULL) {
            // (a lone index: two vertices' in one 32-bit store)
            const uint32_t *ix = indices, *end = indices + (n & ~1u);

            for (; ix != end; ix += 2) {
                uint32_t a = ix[0] - base, b = ix[1] - base;

                WL_PIPE_W32(pipe, a << 16 | (b & 0xFFFFu));
            }
            if (n & 1u) {
                WL_PIPE_W16(pipe, (uint16_t)(ix[0] - base));
            }
            return;
        }
        switch (items) {
#define WL_PIPE_CASE(N)                                                          \
    case N:                                                                      \
        if (indices == NULL) {                                                   \
            for (v = 0; v < n; v++) {                                            \
                wl_pipe_index_run(pipe, (uint16_t)v, N);                         \
            }                                                                    \
        } else {                                                                 \
            for (v = 0; v < n; v++) {                                            \
                wl_pipe_index_run(pipe, (uint16_t)(indices[v] - base), N);       \
            }                                                                    \
        }                                                                        \
        return;
            WL_PIPE_CASE(1u)
            WL_PIPE_CASE(2u)
            WL_PIPE_CASE(3u)
            WL_PIPE_CASE(4u)
            WL_PIPE_CASE(5u)
            WL_PIPE_CASE(6u)
            WL_PIPE_CASE(7u)
            WL_PIPE_CASE(8u)
#undef WL_PIPE_CASE
        default:
            // (more: the pairs in a loop of the vertex's own)
            for (v = 0; v < n; v++) {
                const uint16_t index = (uint16_t)(indices != NULL ? indices[v] - base : v);
                const uint32_t pair = (uint32_t)index * 0x10001u;

                for (i = 0; i + 2u <= items; i += 2u) {
                    WL_PIPE_W32(pipe, pair);
                }
                if (items & 1u) {
                    WL_PIPE_W16(pipe, index);
                }
            }
            return;
        }
    }
    if (items <= WL_PIPE_ITEMS_MAX) {
        // (the usual shape: A indices, one or two words, B indices, of constant sizes in a loop of their own)
        unsigned a = 0, w = 0, b = 0;

        while (a < items && is_index[a]) {
            a++;
        }
        while (a + w < items && !is_index[a + w]) {
            w++;
        }
        while (a + w + b < items && is_index[a + w + b]) {
            b++;
        }
        if (a + w + b == items && a >= 1u && a <= 2u && w >= 1u && w <= 2u && b <= 3u) {
            const uint32_t w0 = item[a], w1 = item[a + w - 1u];
            // (two words: one move of them from a register, when wide)
            const WL_PIPE_D pair = w == 2u ? WL_PIPE_LD64(&item[a]) : (WL_PIPE_D)0;

            switch (a << 8 | w << 4 | b) {
#define WL_PIPE_SHAPE(A, W, B)                                                       \
    case (A << 8 | W << 4 | B):                                                      \
        for (v = 0; v < n; v++) {                                                    \
            uint16_t index = (uint16_t)(indices != NULL ? indices[v] - base : v);    \
            wl_pipe_index_run(pipe, index, A);                                       \
            if (W == 2 && wide) {                                                    \
                WL_PIPE_ST64(pipe, pair);                                            \
            } else {                                                                 \
                WL_PIPE_W32(pipe, w0);                                               \
                if (W == 2) {                                                        \
                    WL_PIPE_W32(pipe, w1);                                           \
                }                                                                    \
            }                                                                        \
            wl_pipe_index_run(pipe, index, B);                                       \
        }                                                                            \
        return;
                WL_PIPE_SHAPE(1u, 1u, 0u)
                WL_PIPE_SHAPE(1u, 1u, 1u)
                WL_PIPE_SHAPE(1u, 1u, 2u)
                WL_PIPE_SHAPE(1u, 1u, 3u)
                WL_PIPE_SHAPE(1u, 2u, 0u)
                WL_PIPE_SHAPE(1u, 2u, 1u)
                WL_PIPE_SHAPE(1u, 2u, 2u)
                WL_PIPE_SHAPE(1u, 2u, 3u)
                WL_PIPE_SHAPE(2u, 1u, 0u)
                WL_PIPE_SHAPE(2u, 1u, 1u)
                WL_PIPE_SHAPE(2u, 1u, 2u)
                WL_PIPE_SHAPE(2u, 1u, 3u)
                WL_PIPE_SHAPE(2u, 2u, 0u)
                WL_PIPE_SHAPE(2u, 2u, 1u)
                WL_PIPE_SHAPE(2u, 2u, 2u)
                WL_PIPE_SHAPE(2u, 2u, 3u)
#undef WL_PIPE_SHAPE
            default:
                break;
            }
        }
        for (v = 0; v < n; v++) {
            uint16_t index = (uint16_t)(indices != NULL ? indices[v] - base : v);

            for (i = 0; i < items; i++) {
                if (is_index[i]) {
                    WL_PIPE_W16(pipe, index);
                } else {
                    WL_PIPE_W32(pipe, item[i]);
                }
            }
        }
        return;
    }
    // (a vertex of more items than the table holds: the layout's items walked for each)
    for (v = 0; v < n; v++) {
        uint16_t index = (uint16_t)(indices != NULL ? indices[v] - base : v);
        const uint32_t *w = words - (count - remaining);
        unsigned left = count;

        for (i = 0; i < order_count; i++) {
            if (order[i] == 0) {
                WL_PIPE_W16(pipe, index);
                continue;
            }
            for (k = 0; k < order[i] && left != 0; k++, left--) {
                WL_PIPE_W32(pipe, *w++);
            }
        }
    }
}

static inline void wl_gx_pipe_vertices_index(WL_PIPE_T pipe, const uint8_t *order, unsigned order_count,
                                             const uint32_t *indices, uint32_t base, uint32_t n,
                                             const uint32_t *words, uint32_t count) {
    wl_pipe_vertices_index(pipe, order, order_count, indices, base, n, words, count, false);
}

static inline void wl_gx_pipe_vertices_index64(WL_PIPE_T pipe, const uint8_t *order, unsigned order_count,
                                               const uint32_t *indices, uint32_t base, uint32_t n,
                                               const uint32_t *words, uint32_t count) {
    wl_pipe_vertices_index(pipe, order, order_count, indices, base, n, words, count, true);
}

// dynlit: `n` vertices of an indexed layout's items (order[i]: 0 an index, else that many words), vertex v's index i
// (indices[v] - base, indices NULL: v) for each index, its words its own: taken in turn from `sources` sources, source
// k's cnt[k] words at src[k] + i * stride[k] (stride in words), zeros once they are all taken (gx_direct.h's
// wl_gx_direct_vertices_gather). No items of words: the vertices' indices alone, as wl_gx_pipe_vertices_index's.
static inline void wl_gx_pipe_vertices_gather(WL_PIPE_T pipe, const uint8_t *order, unsigned order_count,
                                              const uint32_t *indices, uint32_t base, uint32_t n,
                                              const uint32_t *const *src, const uint32_t *stride, const uint32_t *cnt,
                                              unsigned sources) {
    uint32_t v;

    for (v = 0; v < n; v++) {
        const uint32_t at = indices != NULL ? indices[v] - base : v;
        const uint32_t *w = sources != 0 ? src[0] + (size_t)at * stride[0] : NULL;
        uint32_t left = sources != 0 ? cnt[0] : 0u;
        unsigned i, k = 0, m;

        for (i = 0; i < order_count; i++) {
            if (order[i] == 0) {
                WL_PIPE_W16(pipe, (uint16_t)at);
                continue;
            }
            for (m = 0; m < order[i]; m++) {
                while (left == 0 && k + 1u < sources) {
                    k++;
                    w = src[k] + (size_t)at * stride[k];
                    left = cnt[k];
                }
                if (left != 0) {
                    WL_PIPE_W32(pipe, *w++);
                    left--;
                } else {
                    WL_PIPE_W32(pipe, 0u);
                }
            }
        }
    }
}

#ifdef WL_PIPE_W8
// A matrix_index layout's vertices (gx_direct.h's matrix palette), for an includer whose pipe takes a byte too
// (WL_PIPE_W8(pipe, v): an 8-bit store of v): each vertex's first word's low byte one store (GX_VA_PNMTXIDX), then
// its other count - 1 words as wl_pipe_vertices writes them
// (approxskin, two: the first word's second byte too, after it: a texture matrix's index, GX_VA_TEXnMTXIDX)
static inline __attribute__((always_inline)) void wl_pipe_vertices_matrix(WL_PIPE_T pipe,
                                                                          const uint32_t *const *vertices,
                                                                          uintptr_t origin, const uint32_t *refs,
                                                                          uint32_t n, uint32_t count, const bool wide,
                                                                          const bool two, const bool by_ref) {
    uint32_t v;

    switch (count) {
#define WL_PIPE_CASE(N)                                                 \
    case N:                                                             \
        for (v = 0; v < n; v++) {                                       \
            const uint32_t *w = WL_PIPE_VERTEX(v, N);                   \
                                                                        \
            WL_PIPE_W8(pipe, (uint8_t)w[0]);                            \
            if (two) {                                                  \
                WL_PIPE_W8(pipe, (uint8_t)(w[0] >> 8));                 \
            }                                                           \
            if (wide) {                                                 \
                wl_pipe_fixed64(pipe, w + 1, N - 1u);                   \
            } else {                                                    \
                wl_pipe_fixed(pipe, w + 1, N - 1u);                     \
            }                                                           \
        }                                                               \
        return;
        WL_PIPE_CASE(4u)
        WL_PIPE_CASE(5u)
        WL_PIPE_CASE(6u)
        WL_PIPE_CASE(7u)
        WL_PIPE_CASE(8u)
        WL_PIPE_CASE(9u)
        WL_PIPE_CASE(10u)
        WL_PIPE_CASE(11u)
        WL_PIPE_CASE(12u)
        WL_PIPE_CASE(13u)
#undef WL_PIPE_CASE
    default:
        for (v = 0; v < n && count != 0; v++) {
            const uint32_t *w = WL_PIPE_VERTEX(v, count);

            WL_PIPE_W8(pipe, (uint8_t)w[0]);
            if (two) {
                WL_PIPE_W8(pipe, (uint8_t)(w[0] >> 8));
            }
            if (wide) {
                wl_gx_pipe_words64(pipe, w + 1, count - 1u);
            } else {
                wl_gx_pipe_words(pipe, w + 1, count - 1u);
            }
        }
        return;
    }
}

static inline void wl_gx_pipe_vertices_matrix(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n,
                                              uint32_t count) {
    wl_pipe_vertices_matrix(pipe, vertices, 0, NULL, n, count, false, false, false);
}

static inline void wl_gx_pipe_vertices_matrix64(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n,
                                                uint32_t count) {
    wl_pipe_vertices_matrix(pipe, vertices, 0, NULL, n, count, true, false, false);
}

// approxskin: a texcoords_normal_sphere layout's: two index bytes a vertex
static inline void wl_gx_pipe_vertices_matrix2(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n,
                                               uint32_t count) {
    wl_pipe_vertices_matrix(pipe, vertices, 0, NULL, n, count, false, true, false);
}

static inline void wl_gx_pipe_vertices_matrix2_64(WL_PIPE_T pipe, const uint32_t *const *vertices, uint32_t n,
                                                  uint32_t count) {
    wl_pipe_vertices_matrix(pipe, vertices, 0, NULL, n, count, true, true, false);
}

// drawoh2: the four by reference (wl_gx_pipe_refs's)
static inline void wl_gx_pipe_refs_matrix(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                          uint32_t n, uint32_t count) {
    wl_pipe_vertices_matrix(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, false, false, true);
}

static inline void wl_gx_pipe_refs_matrix64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                            uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_vertices_matrix(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, true, false, true);
}

static inline void wl_gx_pipe_refs_matrix2(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                           uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_vertices_matrix(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, false, true, true);
}

static inline void wl_gx_pipe_refs_matrix2_64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                              uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_vertices_matrix(pipe, NULL, wl_pipe_origin(words, base, count), refs, n, count, true, true, true);
}

// skinarrays: a matrix_index layout whose attributes are indexed (gx_direct.h's mixed layout). Vertex v's index i
// (indices[v] - base, indices NULL: v) chooses its matrix byte, matrix[i] (`two`: matrix[2 i] then the texture
// matrix's matrix[2 i + 1]), sent first (GX_VA_PNMTXIDX is direct alone), then its items as wl_pipe_vertices_index
// flattens them: a 16-bit index for each indexed attribute and the same words between
static inline __attribute__((always_inline)) void wl_pipe_vertices_matrix_index(
    WL_PIPE_T pipe, const uint8_t *matrix, const uint8_t *order, unsigned order_count, const uint32_t *indices,
    uint32_t base, uint32_t n, const uint32_t *words, uint32_t count, const bool two) {
    uint32_t item[WL_PIPE_ITEMS_MAX];
    uint8_t is_index[WL_PIPE_ITEMS_MAX];
    unsigned i, k, items = 0, remaining = count, a = 0, w = 0, b = 0;
    uint32_t v;

    for (i = 0; i < order_count; i++) {
        if (order[i] == 0) {
            if (items < WL_PIPE_ITEMS_MAX) {
                is_index[items] = 1;
                item[items] = 0;
            }
            items++;
            continue;
        }
        for (k = 0; k < order[i] && remaining != 0; k++, remaining--) {
            if (items < WL_PIPE_ITEMS_MAX) {
                is_index[items] = 0;
                item[items] = *words;
            }
            items++;
            words++;
        }
    }
    if (items > WL_PIPE_ITEMS_MAX) {
        // (a vertex of more items than the table holds: the layout's items walked for each)
        for (v = 0; v < n; v++) {
            const uint32_t at = indices != NULL ? indices[v] - base : v;
            const uint32_t *wv = words - (count - remaining);
            unsigned left = count;

            WL_PIPE_W8(pipe, matrix[two ? 2u * at : at]);
            if (two) {
                WL_PIPE_W8(pipe, matrix[2u * at + 1u]);
            }
            for (i = 0; i < order_count; i++) {
                if (order[i] == 0) {
                    WL_PIPE_W16(pipe, (uint16_t)at);
                    continue;
                }
                for (k = 0; k < order[i] && left != 0; k++, left--) {
                    WL_PIPE_W32(pipe, *wv++);
                }
            }
        }
        return;
    }
    // (the usual shapes: A indices, W words, B indices: the position and normal, a colour's word, the coordinates)
    while (a < items && is_index[a]) {
        a++;
    }
    while (a + w < items && !is_index[a + w]) {
        w++;
    }
    while (a + w + b < items && is_index[a + w + b]) {
        b++;
    }
    if (a + w + b == items && a >= 1u && a <= 3u && w <= 2u && b <= 3u && (w != 0u || b == 0u)) {
        const uint32_t w0 = w != 0u ? item[a] : 0u, w1 = w != 0u ? item[a + w - 1u] : 0u;

        switch (a << 8 | w << 4 | b) {
#define WL_PIPE_MSHAPE(A, W, B)                                                  \
    case (A << 8 | W << 4 | B):                                                  \
        for (v = 0; v < n; v++) {                                                \
            const uint32_t at = indices != NULL ? indices[v] - base : v;         \
            const uint16_t index = (uint16_t)at;                                 \
                                                                                 \
            WL_PIPE_W8(pipe, matrix[two ? 2u * at : at]);                        \
            if (two) {                                                           \
                WL_PIPE_W8(pipe, matrix[2u * at + 1u]);                          \
            }                                                                    \
            wl_pipe_index_run(pipe, index, A);                                   \
            if (W >= 1) {                                                        \
                WL_PIPE_W32(pipe, w0);                                           \
            }                                                                    \
            if (W == 2) {                                                        \
                WL_PIPE_W32(pipe, w1);                                           \
            }                                                                    \
            wl_pipe_index_run(pipe, index, B);                                   \
        }                                                                        \
        return;
            WL_PIPE_MSHAPE(1u, 0u, 0u)
            WL_PIPE_MSHAPE(2u, 0u, 0u)
            WL_PIPE_MSHAPE(3u, 0u, 0u)
            WL_PIPE_MSHAPE(1u, 1u, 0u)
            WL_PIPE_MSHAPE(1u, 1u, 1u)
            WL_PIPE_MSHAPE(1u, 1u, 2u)
            WL_PIPE_MSHAPE(1u, 2u, 1u)
            WL_PIPE_MSHAPE(2u, 1u, 0u)
            WL_PIPE_MSHAPE(2u, 1u, 1u)
            WL_PIPE_MSHAPE(2u, 1u, 2u)
            WL_PIPE_MSHAPE(2u, 1u, 3u)
            WL_PIPE_MSHAPE(2u, 2u, 0u)
            WL_PIPE_MSHAPE(2u, 2u, 1u)
            WL_PIPE_MSHAPE(2u, 2u, 2u)
            WL_PIPE_MSHAPE(3u, 1u, 1u)
            WL_PIPE_MSHAPE(3u, 1u, 2u)
#undef WL_PIPE_MSHAPE
        default:
            break;
        }
    }
    for (v = 0; v < n; v++) {
        const uint32_t at = indices != NULL ? indices[v] - base : v;

        WL_PIPE_W8(pipe, matrix[two ? 2u * at : at]);
        if (two) {
            WL_PIPE_W8(pipe, matrix[2u * at + 1u]);
        }
        for (i = 0; i < items; i++) {
            if (is_index[i]) {
                WL_PIPE_W16(pipe, (uint16_t)at);
            } else {
                WL_PIPE_W32(pipe, item[i]);
            }
        }
    }
}

static inline void wl_gx_pipe_vertices_matrix_index(WL_PIPE_T pipe, const uint8_t *matrix, const uint8_t *order,
                                                    unsigned order_count, const uint32_t *indices, uint32_t base,
                                                    uint32_t n, const uint32_t *words, uint32_t count) {
    wl_pipe_vertices_matrix_index(pipe, matrix, order, order_count, indices, base, n, words, count, false);
}

// approxskin's two bytes a vertex (a texcoords_normal_sphere layout's)
static inline void wl_gx_pipe_vertices_matrix2_index(WL_PIPE_T pipe, const uint8_t *matrix, const uint8_t *order,
                                                     unsigned order_count, const uint32_t *indices, uint32_t base,
                                                     uint32_t n, const uint32_t *words, uint32_t count) {
    wl_pipe_vertices_matrix_index(pipe, matrix, order, order_count, indices, base, n, words, count, true);
}

// refs (wave fps12): the by-reference loops again (wl_gx_pipe_refs's and wl_gx_pipe_refs_matrix's streams, byte for
// byte), two vertices an iteration and the pipe's address made afresh for each two by WL_PIPE_LOCAL(pipe), which the
// includer may define (undefined: the pipe as passed). The Wii's (gx_direct_wii.c) is a lis of the pipe's address in
// the loop's body itself: an emulator that compiles the body as one block then sees every store's address as a
// constant (Dolphin's JIT writes such a store straight into its gather pipe; through a register it takes its slow
// path: an address translation and a call a store), and the lis costs no more than the loop counter the pairs halve.
// The Broadway manual, 9.4.2: every non-cacheable store to the WPAR's address is gathered, whatever its size, so a
// pair of words still goes as one stfd (8 bytes is the widest store the 750 has: lmw/stmw walk their addresses).
#ifndef WL_PIPE_LOCAL
#define WL_PIPE_LOCAL(pipe) (pipe)
#endif

// one vertex at w of `count` words, a constant after inlining (`matrix`: its first word's low byte, `two` then its
// second byte, then the other words, as wl_pipe_vertices_matrix sends them)
static inline __attribute__((always_inline)) void wl_pipe_ref_vertex(WL_PIPE_T pipe, const uint32_t *w,
                                                                     const unsigned count, const bool wide,
                                                                     const bool matrix, const bool two) {
    if (matrix) {
        WL_PIPE_W8(pipe, (uint8_t)w[0]);
        if (two) {
            WL_PIPE_W8(pipe, (uint8_t)(w[0] >> 8));
        }
    }
    if (wide) {
        wl_pipe_fixed64(pipe, w + (matrix ? 1u : 0u), count - (matrix ? 1u : 0u));
    } else {
        wl_pipe_fixed(pipe, w + (matrix ? 1u : 0u), count - (matrix ? 1u : 0u));
    }
}

// ... of any number of words (the count read at run time)
static inline __attribute__((always_inline)) void wl_pipe_ref_vertex_any(WL_PIPE_T pipe, const uint32_t *w,
                                                                         uint32_t count, const bool wide,
                                                                         const bool matrix, const bool two) {
    if (matrix) {
        WL_PIPE_W8(pipe, (uint8_t)w[0]);
        if (two) {
            WL_PIPE_W8(pipe, (uint8_t)(w[0] >> 8));
        }
        w++;
        count--;
    }
    if (wide) {
        wl_gx_pipe_words64(pipe, w, count);
    } else {
        wl_gx_pipe_words(pipe, w, count);
    }
}

// the next reference, its address moved to first (*at 4 bytes before it, wrapping arithmetic): on the PowerPC one
// lwzu, as the compiler makes of wl_pipe_vertices' refs[v] (written as C here it makes a lwz each and an addi)
#ifdef WL_PIPE_PPC_FP64
static inline __attribute__((always_inline)) uint32_t wl_pipe_next_ref(uintptr_t *at) {
    uint32_t ref;

    __asm__("lwzu %0,4(%1)" : "=r"(ref), "+b"(*at) : "m"(*(const uint32_t *)(*at + 4u)));
    return ref;
}
#else
static inline __attribute__((always_inline)) uint32_t wl_pipe_next_ref(uintptr_t *at) {
    *at += 4u;
    return *(const uint32_t *)*at;
}
#endif

// a vertex's words: origin (wl_pipe_origin's) plus `ref` vertices of `n` words
#define WL_PIPE_REF(ref, n) ((const uint32_t *)(origin + (uintptr_t)(ref) * (uintptr_t)((n) * 4u)))

// `count` words (a constant after inlining, at least 2) whose first two are `first`, already read: wl_pipe_fixed64's
// moves and order (four pairs read, four written, then the rest)
static inline __attribute__((always_inline)) void wl_pipe_fixed64_first(WL_PIPE_T pipe, WL_PIPE_D first,
                                                                        const uint32_t *w, const unsigned count) {
    if (count >= 8u) {
        WL_PIPE_D b = WL_PIPE_LD64(w + 2u), c = WL_PIPE_LD64(w + 4u), e = WL_PIPE_LD64(w + 6u);

        WL_PIPE_ST64(pipe, first);
        WL_PIPE_ST64(pipe, b);
        WL_PIPE_ST64(pipe, c);
        WL_PIPE_ST64(pipe, e);
        wl_pipe_fixed64(pipe, w + 8u, count - 8u);
    } else if (count >= 6u) {
        WL_PIPE_D b = WL_PIPE_LD64(w + 2u), c = WL_PIPE_LD64(w + 4u);

        WL_PIPE_ST64(pipe, first);
        WL_PIPE_ST64(pipe, b);
        WL_PIPE_ST64(pipe, c);
        wl_pipe_fixed64(pipe, w + 6u, count - 6u);
    } else if (count >= 4u) {
        WL_PIPE_D b = WL_PIPE_LD64(w + 2u);

        WL_PIPE_ST64(pipe, first);
        WL_PIPE_ST64(pipe, b);
        wl_pipe_fixed64(pipe, w + 4u, count - 4u);
    } else {
        WL_PIPE_ST64(pipe, first);
        wl_pipe_fixed64(pipe, w + 2u, count - 2u);
    }
}

#ifdef WL_PIPE_PPC_FP64
// a vertex's first two words, the vertex's address (origin + *scaled) made by the load itself into *scaled: lfdux,
// one instruction for wl_pipe_lfd's and the add before it
static inline __attribute__((always_inline)) double wl_pipe_lfdux(uintptr_t *scaled, uintptr_t origin) {
    double d;

    __asm__("lfdux %0,%1,%2" : "=f"(d), "+b"(*scaled) : "r"(origin) : "memory");
    return d;
}

// ... its first word alone (a matrix palette's vertex: its index byte first): lwzux
static inline __attribute__((always_inline)) uint32_t wl_pipe_lwzux(uintptr_t *scaled, uintptr_t origin) {
    uint32_t word;

    __asm__("lwzux %0,%1,%2" : "=&r"(word), "+b"(*scaled) : "r"(origin) : "memory");
    return word;
}
#endif

// one vertex `ref` vertices of `count` words past origin, a constant after inlining (wl_pipe_ref_vertex's stream); on
// the PowerPC, wide, its address made by its first load (wl_pipe_lfdux, wl_pipe_lwzux)
static inline __attribute__((always_inline)) void wl_pipe_ref_vertex_at(WL_PIPE_T pipe, uintptr_t origin,
                                                                        uint32_t ref, const unsigned count,
                                                                        const bool wide, const bool matrix,
                                                                        const bool two) {
    uintptr_t scaled = (uintptr_t)ref * (uintptr_t)(count * 4u);

#ifdef WL_PIPE_PPC_FP64
    if (wide && matrix) {
        uint32_t w0 = wl_pipe_lwzux(&scaled, origin);

        WL_PIPE_W8(pipe, (uint8_t)w0);
        if (two) {
            WL_PIPE_W8(pipe, (uint8_t)(w0 >> 8));
        }
        wl_pipe_fixed64(pipe, (const uint32_t *)scaled + 1u, count - 1u);
        return;
    }
    if (wide && count >= 2u) {
        WL_PIPE_D first = wl_pipe_lfdux(&scaled, origin);

        wl_pipe_fixed64_first(pipe, first, (const uint32_t *)scaled, count);
        return;
    }
#endif
    wl_pipe_ref_vertex(pipe, (const uint32_t *)(origin + scaled), count, wide, matrix, two);
}

static inline __attribute__((always_inline)) void wl_pipe_refs_pairs(WL_PIPE_T pipe, uintptr_t origin,
                                                                     const uint32_t *refs, uint32_t n,
                                                                     uint32_t count, const bool wide,
                                                                     const bool matrix, const bool two) {
    uintptr_t at = (uintptr_t)(const void *)refs - 4u;
    uint32_t v;

    (void)pipe; // (a WL_PIPE_LOCAL may not read it)
    if (matrix && count == 0) {
        return; // (wl_pipe_vertices_matrix's: no first word to take a byte of)
    }
    switch (count) {
#define WL_PIPE_CASE(N)                                                          \
    case N:                                                                      \
        for (v = n >> 1; v != 0; v--) {                                          \
            uint32_t ra = wl_pipe_next_ref(&at), rb = wl_pipe_next_ref(&at);     \
            WL_PIPE_T p = WL_PIPE_LOCAL(pipe);                                   \
                                                                                 \
            wl_pipe_ref_vertex_at(p, origin, ra, N, wide, matrix, two);          \
            wl_pipe_ref_vertex_at(p, origin, rb, N, wide, matrix, two);          \
        }                                                                        \
        if (n & 1u) {                                                            \
            uint32_t ra = wl_pipe_next_ref(&at);                                 \
            WL_PIPE_T p = WL_PIPE_LOCAL(pipe);                                   \
                                                                                 \
            wl_pipe_ref_vertex_at(p, origin, ra, N, wide, matrix, two);          \
        }                                                                        \
        return;
        WL_PIPE_CASE(1u)
        WL_PIPE_CASE(2u)
        WL_PIPE_CASE(3u)
        WL_PIPE_CASE(4u)
        WL_PIPE_CASE(5u)
        WL_PIPE_CASE(6u)
        WL_PIPE_CASE(7u)
        WL_PIPE_CASE(8u)
        WL_PIPE_CASE(9u)
        WL_PIPE_CASE(10u)
        WL_PIPE_CASE(11u)
        WL_PIPE_CASE(12u)
        WL_PIPE_CASE(13u)
        WL_PIPE_CASE(14u)
        WL_PIPE_CASE(15u)
        WL_PIPE_CASE(16u)
#undef WL_PIPE_CASE
    default:
        for (v = n; v != 0; v--) {
            WL_PIPE_T p = WL_PIPE_LOCAL(pipe);

            wl_pipe_ref_vertex_any(p, WL_PIPE_REF(wl_pipe_next_ref(&at), count), count, wide, matrix, two);
        }
        return;
    }
}
#undef WL_PIPE_REF

static inline void wl_gx_pipe_refs2(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                    uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, false, false, false);
}

static inline void wl_gx_pipe_refs2_64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                       uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, true, false, false);
}

static inline void wl_gx_pipe_refs2_matrix(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                           uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, false, true, false);
}

static inline void wl_gx_pipe_refs2_matrix64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                             uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, true, true, false);
}

static inline void wl_gx_pipe_refs2_matrix2(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                            uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, false, true, true);
}

static inline void wl_gx_pipe_refs2_matrix2_64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                               uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs(pipe, wl_pipe_origin(words, base, count), refs, n, count, true, true, true);
}

// gxmat (wave fps13): the wide pairs' loops (wl_gx_pipe_refs2_64, _matrix64, _matrix2_64: their stream, byte for byte)
// with vertices of 17 to 24 words written by loops of a size known at compile time too, where wl_pipe_refs_pairs' default
// case takes a loop a vertex (ppc-be, a matrix palette's vertex: 16 words 22.5 instructions, 17 words 43.7); the other
// sizes as wl_pipe_refs_pairs writes them. (gx_direct_wii.c uses them unless the switch d3d8gxmatold.)
#define WL_PIPE_REFS_MORE_MAX 24u
static inline __attribute__((always_inline)) void wl_pipe_refs_pairs_more(WL_PIPE_T pipe, uintptr_t origin,
                                                                          const uint32_t *refs, uint32_t n,
                                                                          uint32_t count, const bool matrix,
                                                                          const bool two) {
    uintptr_t at = (uintptr_t)(const void *)refs - 4u;
    uint32_t v;

    (void)pipe; // (a WL_PIPE_LOCAL may not read it)
    switch (count) {
#define WL_PIPE_CASE(N)                                                          \
    case N:                                                                      \
        for (v = n >> 1; v != 0; v--) {                                          \
            uint32_t ra = wl_pipe_next_ref(&at), rb = wl_pipe_next_ref(&at);     \
            WL_PIPE_T p = WL_PIPE_LOCAL(pipe);                                   \
                                                                                 \
            wl_pipe_ref_vertex_at(p, origin, ra, N, true, matrix, two);          \
            wl_pipe_ref_vertex_at(p, origin, rb, N, true, matrix, two);          \
        }                                                                        \
        if (n & 1u) {                                                            \
            uint32_t ra = wl_pipe_next_ref(&at);                                 \
            WL_PIPE_T p = WL_PIPE_LOCAL(pipe);                                   \
                                                                                 \
            wl_pipe_ref_vertex_at(p, origin, ra, N, true, matrix, two);          \
        }                                                                        \
        return;
        WL_PIPE_CASE(17u)
        WL_PIPE_CASE(18u)
        WL_PIPE_CASE(19u)
        WL_PIPE_CASE(20u)
        WL_PIPE_CASE(21u)
        WL_PIPE_CASE(22u)
        WL_PIPE_CASE(23u)
        WL_PIPE_CASE(24u)
#undef WL_PIPE_CASE
    default:
        wl_pipe_refs_pairs(pipe, origin, refs, n, count, true, matrix, two);
        return;
    }
}

static inline void wl_gx_pipe_refs3_64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs, uint32_t base,
                                       uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs_more(pipe, wl_pipe_origin(words, base, count), refs, n, count, false, false);
}

static inline void wl_gx_pipe_refs3_matrix64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                             uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs_more(pipe, wl_pipe_origin(words, base, count), refs, n, count, true, false);
}

static inline void wl_gx_pipe_refs3_matrix2_64(WL_PIPE_T pipe, const uint32_t *words, const uint32_t *refs,
                                               uint32_t base, uint32_t n, uint32_t count) {
    wl_pipe_refs_pairs_more(pipe, wl_pipe_origin(words, base, count), refs, n, count, true, true);
}
#endif

#endif
