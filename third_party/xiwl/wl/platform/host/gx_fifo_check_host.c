// SPDX-License-Identifier: MIT
// The host's FIFO checker (gx_fifo_check_host.h).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/base.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/gx_target.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/host/gx_renderer_host.h"
#include "wl/platform/host/gx_vcache_model_host.h"
#include "wl/platform/platform.h"

static void rec32(int pipe, uint32_t v);
static void rec16(int pipe, uint16_t v);
static void rec8(int pipe, uint8_t v);

// (the Wii's loops, storing into the primitive's bytes as GX's FIFO takes them: big-endian)
#define WL_PIPE_T int
#define WL_PIPE_W32(pipe, v) rec32((pipe), (uint32_t)(v))
#define WL_PIPE_W16(pipe, v) rec16((pipe), (uint16_t)(v))
#define WL_PIPE_W8(pipe, v) rec8((pipe), (uint8_t)(v))
#include "wl/platform/gx_pipe_words.h"

#define PIPE 0

static struct {
    int env; // -1 until the environment is read
    bool on;
    WlGxFifoCheck r;
    WlGxDirectLayout layout;
    WlGxDirectDescriptor desc;
    bool known;
    // GX's array registers, by slot
    struct {
        const uint8_t *data;
        uint32_t stride;
        bool words;
    } reg[12];
    // the primitive's bytes
    uint8_t *buf;
    size_t len, cap;
    bool active, structs, lost;
    uint32_t draw, count;
    bool last_indexed; // (the last primitive checked read indexed attributes)
    size_t expect; // the primitive's bytes as GX reads them (its vertices' size times count)
    // the memory told (wl_gx_fifo_check_memory)
    struct CheckMemory {
        uintptr_t start, end;
        const char *what;
    } *mem;
    size_t mem_count, mem_cap;
    // the TLUT slots' texture memory as the console's loads left it (wl_gx_fifo_check_tlut): each slot's last
    // load, where (its address and the bytes it wrote), and whether a later load into another slot overwrote it
    struct {
        bool loaded, stomped;
        uint32_t address, bytes;
    } tlut[WL_GX_TLUT_REGIONS];
    // (xi dyntrans) the ranges the processor wrote and has not committed (wl_gx_fifo_check_unready), and a ring of
    // the arrays' ranges GX read by index, each with its GX frame (wl_gx_frame_index)
    struct {
        uintptr_t start, end;
    } unready[256];
    uint32_t unready_n;
    struct {
        uintptr_t start, end;
        uint32_t gx_frame;
    } reads[8192];
    uint32_t reads_head, reads_n;
} c = {.env = -1};

static void command_watch(WlGxFifoKind kind, uint32_t bytes);
static void tex_cache_forget(void);
static void texel_check(const WlGxDirectVertex *vertices, uint32_t received);

static void rec_byte(uint8_t b) {
    if (c.len == c.cap) {
        size_t cap = c.cap != 0 ? c.cap * 2u : 1u << 16;
        uint8_t *grown = realloc(c.buf, cap);

        if (grown == NULL) {
            c.lost = true;
            return;
        }
        c.buf = grown;
        c.cap = cap;
    }
    c.buf[c.len++] = b;
}

static void rec32(int pipe, uint32_t v) {
    (void)pipe;
    if (c.active) {
        rec_byte((uint8_t)(v >> 24));
        rec_byte((uint8_t)(v >> 16));
        rec_byte((uint8_t)(v >> 8));
        rec_byte((uint8_t)v);
    }
}

static void rec16(int pipe, uint16_t v) {
    (void)pipe;
    if (c.active) {
        rec_byte((uint8_t)(v >> 8));
        rec_byte((uint8_t)v);
    }
}

static void rec8(int pipe, uint8_t v) {
    (void)pipe;
    if (c.active) {
        rec_byte(v);
    }
}

void wl_host_gx_fifo_check(bool on) {
    c.env = 1;
    c.on = on;
    wl_gx_shadow_fifo_watch(on ? command_watch : NULL);
}

static void targets_summary(void);

// (a title's run with WL_XB_FIFOCHECK: what was checked, logged as it exits, so that a clean run says so)
static void env_summary(void) {
    WL_LOG_I("GXFIFO",
             "checked %llu primitives (%llu vertices, %llu bytes) as GX reads them: %u desyncs (primitives of 0 "
             "vertices among them), %u read otherwise, %u unchecked; %u commands inside a primitive, %u arrays read "
             "outside their memory; GX's vertex cache invalidated %u times, %u right after an indexed primitive; GX's "
             "texture cache invalidated %u times, %u writes, %u draws sampling memory written since (%u of it sampled "
             "before the write: stale lines), %u ranges not kept; %u primitives sent colour 1 without colour 0",
             (unsigned long long)c.r.primitives, (unsigned long long)c.r.vertices, (unsigned long long)c.r.bytes,
             (unsigned)c.r.desyncs, (unsigned)c.r.mismatches, (unsigned)c.r.unchecked, (unsigned)c.r.commands_inside,
             (unsigned)c.r.arrays_outside, (unsigned)c.r.vc_invalidates, (unsigned)c.r.vc_invalidates_after_indexed,
             (unsigned)c.r.tex_invalidates, (unsigned)c.r.tex_writes, (unsigned)c.r.tex_unsynced,
             (unsigned)c.r.tex_stale, (unsigned)c.r.tex_ranges_lost, (unsigned)c.r.color1_alone);
    targets_summary();
    WL_LOG_I("GXFIFO", "GX's vertex cache (the model): %llu elements read by index, %llu lines missed, %u read stale",
             (unsigned long long)c.r.vc_reads, (unsigned long long)c.r.vc_misses, (unsigned)c.r.vc_stale);
    WL_LOG_I("GXFIFO", "arrays read from memory not committed %u, given back while GX may read them %u, ranges not kept %u",
             (unsigned)c.r.arrays_unready, (unsigned)c.r.arrays_given_back, (unsigned)c.r.unready_lost);
    if (c.r.color1_alone != 0) {
        WL_LOG_I("GXFIFO", "the first colour 1 alone: %s", c.r.color1_alone_first);
    }
    WL_LOG_I("GXFIFO",
             "texel coordinates (GX.pdf 8.3.4) of %llu primitives: %u span over 128K texels, %u outside +/-64K "
             "unbiased or not a number, %u right only through the range bias, %u projected (%u of them over), %u not "
             "measured (q not above 0); the largest span %.0f, the largest unbiased %.0f",
             (unsigned long long)c.r.texel_prims, (unsigned)c.r.texel_span_over, (unsigned)c.r.texel_absolute_over,
             (unsigned)c.r.texel_biased, (unsigned)c.r.texel_projected, (unsigned)c.r.texel_projected_over,
             (unsigned)c.r.texel_unmeasured, (double)c.r.texel_span_largest,
             (double)c.r.texel_absolute_largest);
    if (c.r.texel_span_over + c.r.texel_absolute_over != 0) {
        WL_LOG_I("GXFIFO", "the first texel coordinate out of range: %s; %u only on textures of one colour", c.r.texel_first,
                 (unsigned)c.r.texel_over_uniform);
    }
    if (c.r.texel_visible_first[0] != 0) {
        WL_LOG_I("GXFIFO", "the first texel coordinate out of range on a texture of more colours: %s", c.r.texel_visible_first);
    }
}

bool wl_host_gx_fifo_checking(void) {
    if (c.env < 0) {
        wl_host_gx_fifo_check(getenv("WL_XB_FIFOCHECK") != NULL);
        if (c.on) {
            atexit(env_summary);
        }
    }
    return c.on;
}

const WlGxFifoCheck *wl_host_gx_fifo_check_result(void) {
    return &c.r;
}

static void targets_forget(void);

void wl_host_gx_fifo_check_reset(void) {
    memset(&c.r, 0, sizeof c.r);
    c.unready_n = 0;
    c.reads_head = c.reads_n = 0;
    targets_forget();
    tex_cache_forget();
    wl_gx_vc_model_invalidate();
    memset(c.tlut, 0, sizeof c.tlut);
}

void wl_gx_fifo_check_layout(const WlGxDirectLayout *layout, bool gaps) {
    c.layout = *layout;
    wl_gx_direct_descriptor(layout, gaps, &c.desc);
    c.known = true;
}

void wl_gx_fifo_check_array(unsigned slot, const void *data, uint32_t stride, bool words) {
    if (slot < 12u) {
        c.reg[slot].data = data;
        c.reg[slot].stride = stride;
        c.reg[slot].words = words;
    }
}

void wl_gx_fifo_check_vc_invalidate(void) {
    if (!wl_host_gx_fifo_checking()) {
        return;
    }
    c.r.vc_invalidates++;
    c.r.vc_invalidates_after_indexed += c.last_indexed ? 1u : 0u;
    wl_gx_vc_model_invalidate();
}

// a vertex's bytes as GX reads them by the descriptor
static uint32_t vertex_bytes(const WlGxDirectDescriptor *d) {
    uint32_t size = d->matrix_index ? 1u : 0u; // (the matrix palette's index: one byte)
    size += d->texmatrix_index ? 1u : 0u;       // (approxskin: a sphere map's texture matrix's)
    unsigned slot;

    for (slot = 0; slot < 12u; slot++) {
        size += d->input[slot] == WL_GX_IN_INDEX16 ? 2u : d->input[slot] == WL_GX_IN_DIRECT ? 4u * d->words[slot] : 0u;
    }
    return size;
}

void wl_gx_fifo_check_begin(uint32_t draw, uint32_t count) {
    c.active = wl_host_gx_fifo_checking() && c.known;
    c.structs = c.lost = false;
    c.len = 0;
    c.draw = draw;
    c.count = count;
    c.expect = c.active ? (size_t)vertex_bytes(&c.desc) * count : 0u;
    if (c.active && c.layout.lit != 0 && (c.layout.indexed & (1u << WL_GX_DIRECT_ARRAY_NORMAL))) {
        // (dynlit: a lit channel's normal read by index; its array's register as gx_rules.c's lit-nrm-rows reads it)
        const unsigned slot = wl_gx_direct_array_slot(&c.desc, WL_GX_DIRECT_ARRAY_NORMAL);
        const uintptr_t base = slot < 12u ? (uintptr_t)c.reg[slot].data : 0u;
        const uint32_t stride = slot < 12u ? c.reg[slot].stride : 0u, bytes = 4u * c.desc.words[slot < 12u ? slot : 0];

        c.r.lit_indexed_normals++;
        if (slot < 12u && (stride != bytes || (base & 31u) != 0)) {
            if (c.r.lit_row_normals++ == 0) {
                c.r.lit_row_first_draw = draw;
                snprintf(c.r.lit_row_first, sizeof c.r.lit_row_first,
                         "draw %u: lit %x, the normal read by index from %p + %u bytes a vertex (its own: %u bytes, "
                         "32-byte aligned)",
                         (unsigned)draw, (unsigned)c.layout.lit, (const void *)base, (unsigned)stride, (unsigned)bytes);
            }
        }
    }
}

// a command counted while the primitive has some of its bytes and owes more: on the console the command
// processor would read it as the vertices' (a BP, CP or XF write inside a primitive)
static void command_watch(WlGxFifoKind kind, uint32_t bytes) {
    static const char *const k_kind[WL_GX_FIFO_KINDS] = {"state", "TEV", "texture", "TLUT", "array", "matrix",
                                                         "layout", "primitive"};

    if (!c.active || c.structs || bytes == 0 || c.len == 0 || c.len >= c.expect) {
        return;
    }
    if (c.r.commands_inside++ == 0) {
        c.r.command_first_draw = c.draw;
        snprintf(c.r.command_first, sizeof c.r.command_first,
                 "draw %u: a %s command (%u bytes) after %u of the primitive's %u bytes (%u vertices)",
                 (unsigned)c.draw, (unsigned)kind < WL_GX_FIFO_KINDS ? k_kind[kind] : "?", (unsigned)bytes,
                 (unsigned)c.len, (unsigned)c.expect, (unsigned)c.count);
        WL_LOG_E("GXFIFO", "%s", c.r.command_first);
    }
}

// ---- the memory told ------------------------------------------------------------------------------

void wl_gx_fifo_check_memory(const void *start, size_t bytes, const char *what) {
    if (start == NULL || bytes == 0) {
        return;
    }
    if (c.mem_count == c.mem_cap) {
        size_t cap = c.mem_cap != 0 ? c.mem_cap * 2u : 256u;
        struct CheckMemory *grown = realloc(c.mem, cap * sizeof *grown);

        if (grown == NULL) {
            return;
        }
        c.mem = grown;
        c.mem_cap = cap;
    }
    c.mem[c.mem_count].start = (uintptr_t)start;
    c.mem[c.mem_count].end = (uintptr_t)start + bytes;
    c.mem[c.mem_count].what = what;
    c.mem_count++;
}

void wl_gx_fifo_check_memory_gone(const void *start) {
    size_t i;

    for (i = c.mem_count; i-- > 0;) {
        if (c.mem[i].start == (uintptr_t)start) {
            c.mem[i] = c.mem[--c.mem_count];
            return;
        }
    }
}

// the innermost memory told holding `at`, or NULL
static const struct CheckMemory *memory_of(uintptr_t at) {
    const struct CheckMemory *best = NULL;
    size_t i;

    for (i = 0; i < c.mem_count; i++) {
        const struct CheckMemory *m = &c.mem[i];

        if (at >= m->start && at < m->end && (best == NULL || m->end - m->start < best->end - best->start)) {
            best = m;
        }
    }
    return best;
}

void wl_gx_fifo_check_words(const uint32_t *words, uint32_t count, bool pipe32) {
    if (c.layout.matrix_index && c.layout.texcoords_normal_sphere) {
        if (pipe32) {
            wl_gx_pipe_vertices_matrix2(PIPE, &words, 1, count);
        } else {
            wl_gx_pipe_vertices_matrix2_64(PIPE, &words, 1, count);
        }
    } else if (c.layout.matrix_index) {
        // (the matrix palette's index a byte first: gx_direct_wii.c's)
        if (pipe32) {
            wl_gx_pipe_vertices_matrix(PIPE, &words, 1, count);
        } else {
            wl_gx_pipe_vertices_matrix64(PIPE, &words, 1, count);
        }
    } else if (pipe32) {
        wl_gx_pipe_words(PIPE, words, count);
    } else {
        wl_gx_pipe_words64(PIPE, words, count);
    }
}

void wl_gx_fifo_check_vertices(const uint32_t *const *vertices, uint32_t n, uint32_t count, bool pipe32) {
    if (c.layout.matrix_index && c.layout.texcoords_normal_sphere) {
        if (pipe32) {
            wl_gx_pipe_vertices_matrix2(PIPE, vertices, n, count);
        } else {
            wl_gx_pipe_vertices_matrix2_64(PIPE, vertices, n, count);
        }
    } else if (c.layout.matrix_index) {
        if (pipe32) {
            wl_gx_pipe_vertices_matrix(PIPE, vertices, n, count);
        } else {
            wl_gx_pipe_vertices_matrix64(PIPE, vertices, n, count);
        }
    } else if (pipe32) {
        wl_gx_pipe_vertices(PIPE, vertices, n, count);
    } else {
        wl_gx_pipe_vertices64(PIPE, vertices, n, count);
    }
}

void wl_gx_fifo_check_vertex_index(uint16_t index, const uint32_t *words, uint32_t count) {
    unsigned i, n;

    // (gx_direct_wii.c's wl_gx_direct_vertex_index)
    for (i = 0; i < c.desc.order_count; i++) {
        if (c.desc.order[i] == 0) {
            rec16(PIPE, index);
            continue;
        }
        for (n = 0; n < c.desc.order[i] && count != 0; n++, count--) {
            rec32(PIPE, *words++);
        }
    }
}

void wl_gx_fifo_check_vertices_index(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *words,
                                     uint32_t count, bool pipe32) {
    if (pipe32) {
        wl_gx_pipe_vertices_index(PIPE, c.desc.order, c.desc.order_count, indices, base, n, words, count);
    } else {
        wl_gx_pipe_vertices_index64(PIPE, c.desc.order, c.desc.order_count, indices, base, n, words, count);
    }
}

void wl_gx_fifo_check_vertices_gather(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *const *src,
                                      const uint32_t *stride, const uint32_t *cnt, unsigned sources) {
    // (gx_direct_wii.c's wl_gx_direct_vertices_gather: the loop itself)
    wl_gx_pipe_vertices_gather(PIPE, c.desc.order, c.desc.order_count, indices, base, n, src, stride, cnt, sources);
}

void wl_gx_fifo_check_vertices_matrix_index(const uint8_t *matrix, const uint32_t *indices, uint32_t base, uint32_t n,
                                            const uint32_t *words, uint32_t count) {
    // (gx_direct_wii.c's: the bytes, then the items)
    if (c.desc.texmatrix_index) {
        wl_gx_pipe_vertices_matrix2_index(PIPE, matrix, c.desc.order, c.desc.order_count, indices, base, n, words, count);
    } else {
        wl_gx_pipe_vertices_matrix_index(PIPE, matrix, c.desc.order, c.desc.order_count, indices, base, n, words, count);
    }
}

void wl_gx_fifo_check_vertices_position_index(const uint32_t *indices, uint32_t base, uint32_t first, uint32_t n,
                                              const uint32_t *const *vertices, uint32_t skip, uint32_t count,
                                              bool pipe32) {
    uint32_t v;

    for (v = 0; v < n; v++) {
        rec16(PIPE, (uint16_t)(indices != NULL ? indices[first + v] - base : first + v));
        wl_gx_fifo_check_words(vertices[v] + skip, count, pipe32);
    }
}

void wl_gx_fifo_check_struct_vertex(void) {
    c.structs = true;
}

static uint32_t rd_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void fail(bool desync, const char *what) {
    if (c.r.desyncs + c.r.mismatches == 0) {
        c.r.first_draw = c.draw;
        c.r.first_layout = c.layout;
        snprintf(c.r.first, sizeof c.r.first, "%s", what);
        // (a title's run reports it in its log: the first alone)
        WL_LOG_E("GXFIFO", "%s: %s; layout indexed %04x colours %u texcoords %02x s %02x projected %02x lit %x",
                 desync ? "a desync" : "read otherwise", what, c.layout.indexed, c.layout.colors, c.layout.texcoords,
                 c.layout.texcoord_s, c.layout.texcoords_projected, c.layout.lit);
    }
    if (desync) {
        c.r.desyncs++;
    } else {
        c.r.mismatches++;
    }
}

// GX's read of the slots in its order: the position, the normal, the colours, the coordinates
static const uint8_t k_slot_order[12] = {WL_GX_DIRECT_ARRAY_POSITION, WL_GX_DIRECT_ARRAY_NORMAL, 1, 2, 3, 4, 5,
                                         6, 7, 8, 9, 10};

static bool same_bits(float a, uint32_t b) {
    uint32_t bits;

    memcpy(&bits, &a, sizeof bits);
    return bits == b;
}

// vertex v's values as GX reads them at `at` (each slot's words; the index of an indexed one in index[slot]);
// false (noted) for a slot read through an array never set
// (the matrix palette's index the last vertex_read read: a matrix_index layout's)
static uint8_t g_read_matrix, g_read_texmatrix;

static bool vertex_read(const uint8_t *at, uint32_t v, uint32_t val[12][9], uint16_t index[12]) {
    const WlGxDirectDescriptor *d = &c.desc;
    unsigned i, k;
    char what[160];

    memset(val, 0, sizeof(uint32_t[12][9]));
    g_read_matrix = 0;
    if (d->matrix_index) {
        g_read_matrix = *at++;
    }
    g_read_texmatrix = 0;
    if (d->texmatrix_index) {
        g_read_texmatrix = *at++;
    }
    for (i = 0; i < 12u; i++) {
        unsigned slot = k_slot_order[i];

        index[slot] = 0xFFFFu;
        if (d->input[slot] == WL_GX_IN_DIRECT) {
            for (k = 0; k < d->words[slot]; k++, at += 4) {
                val[slot][k] = rd_be32(at);
            }
        } else if (d->input[slot] == WL_GX_IN_INDEX16) {
            const uint8_t *e;

            index[slot] = (uint16_t)(at[0] << 8 | at[1]);
            at += 2;
            if (c.reg[slot].data == NULL) {
                snprintf(what, sizeof what, "draw %u vertex %u: slot %u read through an array never set",
                         (unsigned)c.draw, (unsigned)v, slot);
                fail(false, what);
                return false;
            }
            e = c.reg[slot].data + (size_t)index[slot] * c.reg[slot].stride;
            for (k = 0; k < d->words[slot]; k++) {
                if (c.reg[slot].words) {
                    memcpy(&val[slot][k], e + 4u * k, 4);
                } else {
                    val[slot][k] = rd_be32(e + 4u * k);
                }
            }
        }
    }
    return true;
}

// vertex v as GX reads it at `at`, against the host's; false (noted) at the first difference
static bool vertex_check(const uint8_t *at, uint32_t v, const WlGxDirectVertex *host) {
    const WlGxDirectLayout *l = &c.layout;
    const WlGxDirectDescriptor *d = &c.desc;
    uint32_t val[12][9];
    uint16_t index[12];
    unsigned k, n, group;
    char what[160];

    if (!vertex_read(at, v, val, index)) {
        return false;
    }
    if (host == NULL) {
        return true;
    }
#define WL_CHECK(cond, ...)                                                                      \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            int at_ = snprintf(what, sizeof what, "draw %u vertex %u: ", (unsigned)c.draw, (unsigned)v); \
            snprintf(what + at_, sizeof what - (size_t)at_, __VA_ARGS__);                        \
            fail(false, what);                                                                   \
            return false;                                                                        \
        }                                                                                        \
    } while (0)
    WL_CHECK(!l->matrix_index || host->matrix == g_read_matrix, "matrix index (%u read)", (unsigned)g_read_matrix);
    WL_CHECK(!d->texmatrix_index || host->texmatrix == g_read_texmatrix, "texture matrix index (%u read)",
             (unsigned)g_read_texmatrix);
    for (k = 0; k < 3u; k++) {
        WL_CHECK(same_bits(host->position[k], val[WL_GX_DIRECT_ARRAY_POSITION][k]), "position %u", k);
    }
    group = 0;
    if (l->lit) {
        for (k = 0; k < 3u; k++) {
            WL_CHECK(same_bits(host->normal[k], val[WL_GX_DIRECT_ARRAY_NORMAL][k]), "normal %u", k);
        }
        group = 1;
    }
    for (n = 0; n < 8u; n++) {
        if (l->texcoords_projected & (1u << n)) {
            const uint32_t *g = &val[WL_GX_DIRECT_ARRAY_NORMAL][3u * (group < 3u ? group : 2u)];

            WL_CHECK(same_bits(host->texcoord[n][0], g[0]) && same_bits(host->texcoord[n][1], g[1]) &&
                         same_bits(host->texcoord_q[n], g[2]),
                     "projected coordinate %u (its group %u)", n, group);
            group++;
        }
    }
    for (n = 0; n < 2u && n < l->colors; n++) {
        const uint32_t word = val[WL_GX_DIRECT_ARRAY_COLOR0 + n][0];
        const uint8_t bytes[4] = {(uint8_t)(word >> 24), (uint8_t)(word >> 16), (uint8_t)(word >> 8), (uint8_t)word};

        if ((l->colors_register & (1u << n)) || (l->lit & (3u << (2u * n))) ||
            (n == 1u && (l->colors_register & 1u))) {
            continue; // (the register's, or lit; or colour 1 sent alone, which no channel reads: color1_alone)
        }
        WL_CHECK(memcmp(host->color[n], bytes, 4) == 0, "colour %u", n);
    }
    for (n = 0; n < 8u; n++) {
        const uint32_t *t = val[WL_GX_DIRECT_ARRAY_TEXCOORD0 + d->tex_slot[n]];

        if (!(l->texcoords & (1u << n)) || (l->texcoords_projected & (1u << n))) {
            continue;
        }
        WL_CHECK(same_bits(host->texcoord[n][0], t[0]) &&
                     ((l->texcoord_s & (1u << n)) || same_bits(host->texcoord[n][1], t[1])),
                 "coordinate %u (slot %u, %s)", n, d->tex_slot[n],
                 d->input[WL_GX_DIRECT_ARRAY_TEXCOORD0 + d->tex_slot[n]] == WL_GX_IN_INDEX16 ? "indexed" : "sent");
    }
#undef WL_CHECK
    return true;
}

// ---- (xi dyntrans) memory the processor has not committed ----------------------------------------------

static void unready_fail(uint32_t *count, const char *what) {
    if ((*count)++ == 0 && c.r.arrays_unready + c.r.arrays_given_back == 1u) {
        c.r.unready_first_draw = c.draw;
        snprintf(c.r.unready_first, sizeof c.r.unready_first, "%s", what);
    }
    if (*count == 1u) {
        WL_LOG_E("GXFIFO", "%s", what);
    }
}

// an array's range [start, end) GX reads by index for slot `slot`: against the ranges not committed, and kept with
// its GX frame for the ranges given back later
static void unready_read(uintptr_t start, uintptr_t end, unsigned slot) {
    uint32_t i;

    for (i = 0; i < c.unready_n; i++) {
        if (start < c.unready[i].end && c.unready[i].start < end) {
            char what[200];

            snprintf(what, sizeof what,
                     "draw %u slot %u: an array read by index from %lu bytes the processor wrote and has not committed "
                     "(at byte %ld of them)",
                     (unsigned)c.draw, slot, (unsigned long)(c.unready[i].end - c.unready[i].start),
                     (long)(start - c.unready[i].start));
            unready_fail(&c.r.arrays_unready, what);
            break;
        }
    }
    i = (c.reads_head + c.reads_n) % (uint32_t)(sizeof c.reads / sizeof c.reads[0]);
    c.reads[i].start = start;
    c.reads[i].end = end;
    c.reads[i].gx_frame = wl_gx_frame_index();
    if (c.reads_n < (uint32_t)(sizeof c.reads / sizeof c.reads[0])) {
        c.reads_n++;
    } else {
        c.reads_head = (c.reads_head + 1u) % (uint32_t)(sizeof c.reads / sizeof c.reads[0]);
    }
}

// [start, end) no longer owed a commit: the ranges it covers dropped, those it cuts trimmed (one it splits: the
// later part kept where there is room)
static void unready_clear(uintptr_t start, uintptr_t end) {
    uint32_t i = 0;

    while (i < c.unready_n) {
        uintptr_t s = c.unready[i].start, e = c.unready[i].end;

        if (end <= s || e <= start) {
            i++;
            continue;
        }
        if (start <= s && e <= end) {
            c.unready[i] = c.unready[--c.unready_n];
            continue;
        }
        if (s < start && end < e) {
            c.unready[i].end = start;
            if (c.unready_n < (uint32_t)(sizeof c.unready / sizeof c.unready[0])) {
                c.unready[c.unready_n].start = end;
                c.unready[c.unready_n].end = e;
                c.unready_n++;
            } else {
                c.r.unready_lost++;
            }
        } else if (s < start) {
            c.unready[i].end = start;
        } else {
            c.unready[i].start = end;
        }
        i++;
    }
}

void wl_gx_fifo_check_unready(const void *start, size_t bytes, bool given_back) {
    const uintptr_t s = (uintptr_t)start, e = s + bytes;
    uint32_t i;

    if (!wl_host_gx_fifo_checking() || bytes == 0) {
        return;
    }
    if (given_back) {
        for (i = 0; i < c.reads_n; i++) {
            const uint32_t k = (c.reads_head + i) % (uint32_t)(sizeof c.reads / sizeof c.reads[0]);

            if (s < c.reads[k].end && c.reads[k].start < e && !wl_gx_frame_retired(c.reads[k].gx_frame)) {
                char what[200];

                snprintf(what, sizeof what,
                         "draw %u: %lu bytes given back unread that GX read by index in frame %u, not yet retired",
                         (unsigned)c.draw, (unsigned long)bytes, (unsigned)c.reads[k].gx_frame);
                unready_fail(&c.r.arrays_given_back, what);
                break;
            }
        }
    }
    unready_clear(s, e);
    if (c.unready_n == (uint32_t)(sizeof c.unready / sizeof c.unready[0])) {
        c.r.unready_lost++;
        return;
    }
    c.unready[c.unready_n].start = s;
    c.unready[c.unready_n].end = e;
    c.unready_n++;
}

void wl_gx_fifo_check_invalidated(const void *start, size_t bytes) {
    if (wl_host_gx_fifo_checking() && bytes != 0) {
        unready_clear((uintptr_t)start, (uintptr_t)start + bytes);
    }
}

static void array_fail(const char *what) {
    if (c.r.arrays_outside++ == 0) {
        c.r.array_first_draw = c.draw;
        snprintf(c.r.array_first, sizeof c.r.array_first, "%s", what);
        WL_LOG_E("GXFIFO", "an array read outside its memory: %s", what);
    }
}

// Each slot the primitive reads by index: the largest index it sends, the bytes GX reads from the array's
// base for it (index * stride + the element), within the memory the base lies in, and the stride within
// GX_SetArray's eight bits
static void arrays_check(uint32_t size) {
    const WlGxDirectDescriptor *d = &c.desc;
    uint32_t at = 0, v;
    unsigned i;

    for (i = 0; i < 12u; i++) {
        unsigned slot = k_slot_order[i];
        uint32_t most = 0, reach;
        const struct CheckMemory *m;
        char what[200];

        if (d->input[slot] == WL_GX_IN_DIRECT) {
            at += 4u * d->words[slot];
            continue;
        }
        if (d->input[slot] != WL_GX_IN_INDEX16) {
            continue;
        }
        for (v = 0; v < c.count; v++) {
            const uint8_t *p = c.buf + (size_t)v * size + at;
            uint32_t index = (uint32_t)p[0] << 8 | p[1];

            most = index > most ? index : most;
        }
        at += 2u;
        if (c.reg[slot].data == NULL) {
            continue; // (vertex_check's: an array never set)
        }
        c.r.arrays_checked++;
        reach = most * c.reg[slot].stride + 4u * d->words[slot];
        c.r.largest_reach = reach > c.r.largest_reach ? reach : c.r.largest_reach;
        unready_read((uintptr_t)c.reg[slot].data, (uintptr_t)c.reg[slot].data + reach, slot);
        if (c.reg[slot].stride > 255u) {
            snprintf(what, sizeof what, "draw %u slot %u: a stride of %u bytes (GX_SetArray's eight bits)",
                     (unsigned)c.draw, slot, (unsigned)c.reg[slot].stride);
            array_fail(what);
            continue;
        }
        m = memory_of((uintptr_t)c.reg[slot].data);
        if (m == NULL) {
            c.r.arrays_unknown++;
            continue;
        }
        if ((uintptr_t)c.reg[slot].data + reach > m->end) {
            snprintf(what, sizeof what,
                     "draw %u slot %u: index %u * %u bytes + %u reads %u bytes on from %s's byte %lu, %lu past its "
                     "end (%lu bytes)",
                     (unsigned)c.draw, slot, (unsigned)most, (unsigned)c.reg[slot].stride, 4u * d->words[slot],
                     (unsigned)reach, m->what != NULL ? m->what : "memory",
                     (unsigned long)((uintptr_t)c.reg[slot].data - m->start),
                     (unsigned long)((uintptr_t)c.reg[slot].data + reach - m->end),
                     (unsigned long)(m->end - m->start));
            array_fail(what);
        }
    }
}

// Each indexed element the primitive reads, vertex by vertex in the descriptor's order, through the model of GX's
// vertex cache (gx_vcache_model_host.h): an element served from a line the processor wrote after GX cached it
// (no GX_InvVtxCache between: GX.pdf 4.5.1, Appendix E.3.2) counted stale, the first noted
static void vc_reads(uint32_t size) {
    const WlGxDirectDescriptor *d = &c.desc;
    uint32_t v, misses = 0;
    unsigned i;

    for (v = 0; v < c.count; v++) {
        uint32_t at = 0;

        for (i = 0; i < 12u; i++) {
            unsigned slot = k_slot_order[i];
            const uint8_t *p = c.buf + (size_t)v * size + at;
            uint32_t index;
            uintptr_t element;

            if (d->input[slot] == WL_GX_IN_DIRECT) {
                at += 4u * d->words[slot];
                continue;
            }
            if (d->input[slot] != WL_GX_IN_INDEX16) {
                continue;
            }
            at += 2u;
            index = (uint32_t)p[0] << 8 | p[1];
            if (c.reg[slot].data == NULL) {
                continue;
            }
            element = (uintptr_t)c.reg[slot].data + (uintptr_t)index * c.reg[slot].stride;
            c.r.vc_reads++;
            if (wl_gx_vc_model_read(element, 4u * d->words[slot], &misses) && c.r.vc_stale++ == 0) {
                c.r.vc_stale_first_draw = c.draw;
                snprintf(c.r.vc_stale_first, sizeof c.r.vc_stale_first,
                         "draw %u vertex %u slot %u: index %u (stride %u) read from a cached line written since",
                         (unsigned)c.draw, (unsigned)v, slot, (unsigned)index, (unsigned)c.reg[slot].stride);
                WL_LOG_E("GXFIFO", "GX's vertex cache: %s", c.r.vc_stale_first);
            }
        }
    }
    c.r.vc_misses += misses;
}

// WL_XB_FIFODUMP=<vertices>: each primitive of that many vertices printed as GX reads it (its layout, arrays,
// every vertex's slots: indices, words as floats, a colour's as hex) on stderr, for an audit of one draw
static void dump_primitive(uint32_t size) {
    static int want = -1;
    const WlGxDirectDescriptor *d = &c.desc;
    const WlGxDirectLayout *l = &c.layout;
    uint32_t val[12][9], v;
    uint16_t index[12];
    unsigned slot, k;

    if (want < 0) {
        const char *e = getenv("WL_XB_FIFODUMP");

        want = e != NULL ? atoi(e) : 0;
    }
    if (want == 0 || c.count != (uint32_t)want) {
        return;
    }
    fprintf(stderr, "FIFODUMP draw %u: %u vertices of %u bytes, layout indexed %04x colours %u lit %x projected %02x "
                    "texcoords %02x generated %02x s %02x\n",
            (unsigned)c.draw, (unsigned)c.count, (unsigned)size, (unsigned)l->indexed, (unsigned)l->colors,
            (unsigned)l->lit, (unsigned)l->texcoords_projected, (unsigned)l->texcoords,
            (unsigned)l->texcoords_generated, (unsigned)l->texcoord_s);
    for (slot = 0; slot < 12u; slot++) {
        if (d->input[slot] != 0) {
            fprintf(stderr, "FIFODUMP  slot %u: %s, %u words, array %p stride %u\n", slot,
                    d->input[slot] == WL_GX_IN_INDEX16 ? "index16" : "direct", (unsigned)d->words[slot],
                    (const void *)c.reg[slot].data, (unsigned)c.reg[slot].stride);
        }
    }
    for (v = 0; v < c.count; v++) {
        if (!vertex_read(c.buf + (size_t)v * size, v, val, index)) {
            return;
        }
        fprintf(stderr, "FIFODUMP v %u", (unsigned)v);
        for (slot = 0; slot < 12u; slot++) {
            if (d->input[slot] == 0) {
                continue;
            }
            fprintf(stderr, " | s%u", slot);
            if (index[slot] != 0xFFFFu) {
                fprintf(stderr, " @%u", (unsigned)index[slot]);
            }
            for (k = 0; k < d->words[slot]; k++) {
                if (slot == WL_GX_DIRECT_ARRAY_COLOR0 || slot == WL_GX_DIRECT_ARRAY_COLOR0 + 1u) {
                    fprintf(stderr, " %08x", (unsigned)val[slot][k]);
                } else {
                    float f;

                    memcpy(&f, &val[slot][k], 4);
                    fprintf(stderr, " %.9g", (double)f);
                }
            }
        }
        fprintf(stderr, "\n");
    }
}

void wl_gx_fifo_check_end(const WlGxDirectVertex *vertices, uint32_t received) {
    const WlGxDirectDescriptor *d = &c.desc;
    uint32_t size = 0, v;

    if (!c.active) {
        return;
    }
    c.active = false;
    texel_check(vertices, received);
    if (c.structs || c.lost) {
        c.r.unchecked++;
        return;
    }
    size = vertex_bytes(d);
    c.last_indexed = c.layout.indexed != 0;
    c.r.primitives++;
    c.r.vertices += c.count;
    c.r.bytes += c.len;
    if ((c.layout.colors_register & 3u) == 1u && c.layout.colors >= 2u && (c.layout.lit & 0xCu) != 0xCu) {
        // (colour 1 sent without colour 0: the console's transform unit takes a vertex's colours by count, so
        // it is the vertex's colour 0, and channel 1 reads a colour no vertex sends; the verifier's warning 070)
        if (c.r.color1_alone++ == 0) {
            c.r.color1_alone_first_draw = c.draw;
            snprintf(c.r.color1_alone_first, sizeof c.r.color1_alone_first,
                     "draw %u: colours %u (register %x) lit %x indexed %04x texcoords %02x", (unsigned)c.draw,
                     c.layout.colors, c.layout.colors_register, c.layout.lit, c.layout.indexed, c.layout.texcoords);
        }
    }
    if (c.count == 0) {
        char what[120];

        // (GX's primitive command of no vertices: the SDK's checker refuses it, the console's command processor
        // is not known to survive it; the direct layers never send one)
        snprintf(what, sizeof what, "draw %u: a primitive of 0 vertices (%u bytes sent)", (unsigned)c.draw,
                 (unsigned)c.len);
        fail(true, what);
        return;
    }
    if (c.len != (size_t)size * c.count) {
        char what[160];

        snprintf(what, sizeof what, "draw %u: %u bytes sent for %u vertices, GX reads %u (%u a vertex)",
                 (unsigned)c.draw, (unsigned)c.len, (unsigned)c.count, (unsigned)(size * c.count), (unsigned)size);
        fail(true, what);
        return;
    }
    arrays_check(size);
    vc_reads(size);
    dump_primitive(size);
    for (v = 0; v < c.count; v++) {
        if (!vertex_check(c.buf + (size_t)v * size, v, vertices != NULL && v < received ? &vertices[v] : NULL)) {
            return; // (one a primitive)
        }
    }
}

// ---- the texture coordinates' range (GX.pdf 8.3.4 p64) ----------------------------------------------

#define TEXEL_SPAN_MAX 131072.0f    // 128K texels across a primitive
#define TEXEL_ABSOLUTE_MAX 65536.0f // the texel coordinate space: +/-64K texels

// texture coordinate n of vertex v as the transform unit makes it (s, t); a projected one's (divided by q per pixel)
// as s/q and t/q at the vertex, false where its q is not above 0 (not measured)
static bool texcoord_made(const WlHostGxDirect *g, const WlGxDirectVertex *v, unsigned n, float st[2]) {
    float in[4];
    unsigned r;

    if ((g->layout.texcoords_normal_sphere & (1u << n)) != 0) {
        st[0] = st[1] = 0.5f; // (approxskin: inside 0..1 by its making)
        return true;
    }
    if ((g->layout.texcoords_projected & (1u << n)) != 0) {
        if ((g->layout.texcoords_sphere & (1u << n)) != 0) {
            st[0] = st[1] = 0.5f; // (inside 0..1 by its making)
            return true;
        }
        if (!(v->texcoord_q[n] > 0.0f)) {
            return false;
        }
        st[0] = v->texcoord[n][0] / v->texcoord_q[n];
        st[1] = v->texcoord[n][1] / v->texcoord_q[n];
        return true;
    }
    if (!g->texgen[n].set) {
        st[0] = v->texcoord[n][0];
        st[1] = v->texcoord[n][1];
        return true;
    }
    if (g->texgen[n].source == WL_GX_DIRECT_TG_POSITION) {
        in[0] = v->position[0];
        in[1] = v->position[1];
        in[2] = v->position[2];
    } else {
        unsigned k = g->texgen[n].source >= WL_GX_DIRECT_TG_INPUT0 ? (g->texgen[n].source - WL_GX_DIRECT_TG_INPUT0) & 7u : n;

        in[0] = v->texcoord[k][0];
        in[1] = v->texcoord[k][1];
        in[2] = 1.0f;
    }
    in[3] = 1.0f;
    for (r = 0; r < 2u; r++) {
        st[r] = g->texgen[n].m[r][0] * in[0] + g->texgen[n].m[r][1] * in[1] + g->texgen[n].m[r][2] * in[2] +
                g->texgen[n].m[r][3] * in[3];
    }
    return true;
}

// the next triangle (line, point) the setup unit takes of a primitive of `count` vertices: its vertices' numbers
// in `out`, how many (0: none left); *at the walk's place
static unsigned setup_next(WlGxDirectPrim prim, uint32_t count, uint32_t *at, uint32_t out[3]) {
    uint32_t i = *at;

    switch (prim) {
    case WL_GX_DIRECT_POINTS:
        if (i >= count) return 0;
        out[0] = i;
        *at = i + 1u;
        return 1;
    case WL_GX_DIRECT_LINES:
        if (i + 1u >= count) return 0;
        out[0] = i, out[1] = i + 1u;
        *at = i + 2u;
        return 2;
    case WL_GX_DIRECT_LINE_STRIP:
        if (i + 1u >= count) return 0;
        out[0] = i, out[1] = i + 1u;
        *at = i + 1u;
        return 2;
    case WL_GX_DIRECT_TRIANGLES:
        if (i + 2u >= count) return 0;
        out[0] = i, out[1] = i + 1u, out[2] = i + 2u;
        *at = i + 3u;
        return 3;
    case WL_GX_DIRECT_TRIANGLE_STRIP:
        if (i + 2u >= count) return 0;
        out[0] = i, out[1] = i + 1u, out[2] = i + 2u;
        *at = i + 1u;
        return 3;
    case WL_GX_DIRECT_TRIANGLE_FAN:
        if (i < 1u) i = 1u;
        if (i + 1u >= count) return 0;
        out[0] = 0, out[1] = i, out[2] = i + 1u;
        *at = i + 1u;
        return 3;
    case WL_GX_DIRECT_QUADS: // (two triangles a quad: 0 1 2, 0 2 3)
        if ((i >> 1) * 4u + 3u >= count) return 0;
        out[0] = (i >> 1) * 4u;
        out[1] = out[0] + 1u + (i & 1u);
        out[2] = out[0] + 2u + (i & 1u);
        *at = i + 1u;
        return 3;
    }
    return 0;
}

// whether a texture's level 0 is of one colour (all its tiles alike, each tile one texel's bytes repeated): a
// coordinate wrapped there draws the same
static bool texture_uniform(const WlGxTexObj *t) {
    const uint8_t *p = wl_host_gx_tex_image(t);
    size_t bytes = wl_gx_tex_bytes_mips((WlGxTexFormat)t->format, t->width, t->height, 1), block, unit, i;

    if (p == NULL || bytes == 0) {
        return false;
    }
    block = t->format == WL_GX_TEX_RGBA8 ? 64u : t->format == WL_GX_TEX_CMPR ? 8u : 32u;
    unit = t->format == WL_GX_TEX_RGBA8 || t->format == WL_GX_TEX_IA8 || t->format == WL_GX_TEX_RGB565 ||
                   t->format == WL_GX_TEX_RGB5A3
               ? 2u
               : 1u;
    for (i = block; i + block <= bytes; i += block) {
        if (memcmp(p, p + i, block) != 0) {
            return false;
        }
    }
    if (t->format == WL_GX_TEX_CMPR) {
        // (one block: its four index bytes one index repeated)
        return p[4] == p[5] && p[4] == p[6] && p[4] == p[7] && (p[4] == 0x00 || p[4] == 0x55 || p[4] == 0xAA || p[4] == 0xFF);
    }
    for (i = unit; i < block; i += unit) {
        if (memcmp(p + (i & ~(size_t)31), p + i, unit) != 0) { // (RGBA8: each 32-byte half its own texel's)
            return false;
        }
    }
    if (t->format == WL_GX_TEX_I4 || t->format == WL_GX_TEX_C4) {
        return (p[0] >> 4) == (p[0] & 15u);
    }
    return true;
}

static void texel_describe(char *out, size_t size, const char *why, unsigned n, unsigned map, const WlGxTexObj *t,
                           const float tex[3][2], const uint32_t tri[3], unsigned k) {
    unsigned i;
    int at = snprintf(out, size, "draw %u: %s, coordinate %u map %u (%ux%u format %u wrap %u/%u), texels at vertices",
                      (unsigned)c.draw, why, n, map, (unsigned)t->width, (unsigned)t->height, (unsigned)t->format,
                      (unsigned)t->sampler.wrap_s, (unsigned)t->sampler.wrap_t);

    for (i = 0; i < k && at > 0 && (size_t)at < size; i++) {
        at += snprintf(out + at, size - (size_t)at, " %u (%.0f, %.0f)", (unsigned)tri[i], (double)tex[i][0],
                       (double)tex[i][1]);
    }
}

// a triangle out of range: counted once a primitive (*flag), the first described; whether its texture is of one
// colour looked at once a texture (*uniform, -1 until then)
static void texel_fail(bool *flag, uint32_t *counter, const char *why, unsigned n, unsigned map, const WlGxTexObj *t,
                       const float tex[3][2], const uint32_t tri[3], unsigned k, int *uniform, bool *visible) {
    if (*uniform < 0) {
        *uniform = texture_uniform(t) ? 1 : 0;
    }
    if (*uniform == 0) {
        *visible = true;
        if (c.r.texel_visible_first[0] == 0) {
            texel_describe(c.r.texel_visible_first, sizeof c.r.texel_visible_first, why, n, map, t, tex, tri, k);
        }
    }
    if (*flag) {
        return;
    }
    *flag = true;
    if (c.r.texel_span_over + c.r.texel_absolute_over == 0) {
        c.r.texel_first_draw = c.draw;
        texel_describe(c.r.texel_first, sizeof c.r.texel_first, why, n, map, t, tex, tri, k);
    }
    (*counter)++;
}

// The primitive's texture coordinates against the texel coordinate space (gx_fifo_check_host.h)
static void texel_check(const WlGxDirectVertex *vertices, uint32_t received) {
    const WlHostGxDirect *g = wl_host_gx_direct();
    const WlTevProgram *tev = wl_host_tev_last();
    uint64_t done = 0; // (bit coordinate n * 8 + map: each pair once)
    bool looked = false, projected = false, unmeasured = false, span_over = false, absolute_over = false,
         biased = false, visible = false;
    uint32_t over_before = c.r.texel_span_over + c.r.texel_absolute_over;
    unsigned st;

    if (vertices == NULL || received == 0 || tev == NULL) {
        return;
    }
    for (st = 0; st < tev->stage_count && st < WL_TEV_MAX_STAGES; st++) {
        unsigned n = tev->stages[st].texcoord, map = tev->stages[st].texmap, k, a, i;
        const WlGxTexObj *t;
        float size[2], tex[3][2];
        bool repeat[2], projective;
        int uniform = -1;
        uint32_t at = 0, tri[3];

        if (n >= 8u || map >= 8u || g->map_kind[map] != WL_HOST_GX_MAP_TEXTURE) {
            continue;
        }
        if ((done & (1ull << (n * 8u + map))) != 0) {
            continue;
        }
        done |= 1ull << (n * 8u + map);
        t = &g->map_objects[map];
        size[0] = (float)t->width;
        size[1] = (float)t->height;
        repeat[0] = t->sampler.wrap_s == WL_GX_WRAP_REPEAT;
        repeat[1] = t->sampler.wrap_t == WL_GX_WRAP_REPEAT;
        projective = (g->layout.texcoords_projected & ~g->layout.texcoords_sphere & (1u << n)) != 0;
        projected = projected || projective;
        looked = true;
        while ((k = setup_next(g->prim, received, &at, tri)) != 0) {
            bool measured = true;

            for (i = 0; i < k; i++) {
                float made[2] = {0.0f, 0.0f};

                measured = measured && texcoord_made(g, &vertices[tri[i]], n, made);
                tex[i][0] = made[0] * size[0];
                tex[i][1] = made[1] * size[1];
            }
            if (!measured) {
                unmeasured = true;
                continue;
            }
            for (a = 0; a < 2u; a++) {
                float lo = tex[0][a], hi = tex[0][a], span;
                bool nan = false;

                for (i = 0; i < k; i++) {
                    nan = nan || isnan(tex[i][a]);
                    lo = tex[i][a] < lo ? tex[i][a] : lo;
                    hi = tex[i][a] > hi ? tex[i][a] : hi;
                }
                span = hi - lo;
                if (span > c.r.texel_span_largest) {
                    c.r.texel_span_largest = span;
                }
                if (span > TEXEL_SPAN_MAX) {
                    texel_fail(&span_over, &c.r.texel_span_over,
                               a == 0u ? "s spans over 128K texels" : "t spans over 128K texels", n, map, t, tex, tri, k,
                               &uniform, &visible);
                }
                if (repeat[a]) {
                    biased = biased || hi >= TEXEL_ABSOLUTE_MAX || lo <= -TEXEL_ABSOLUTE_MAX;
                    if (nan) {
                        texel_fail(&absolute_over, &c.r.texel_absolute_over, "not a number", n, map, t, tex, tri, k,
                                   &uniform, &visible);
                    }
                    continue;
                }
                hi = fabsf(hi) > fabsf(lo) ? fabsf(hi) : fabsf(lo);
                if (hi > c.r.texel_absolute_largest) {
                    c.r.texel_absolute_largest = hi;
                }
                if (nan || hi >= TEXEL_ABSOLUTE_MAX) {
                    texel_fail(&absolute_over, &c.r.texel_absolute_over,
                               nan ? "not a number" : a == 0u ? "s outside +/-64K texels unbiased" : "t outside +/-64K texels unbiased",
                               n, map, t, tex, tri, k, &uniform, &visible);
                }
            }
        }
    }
    c.r.texel_prims += looked ? 1u : 0u;
    c.r.texel_projected += projected ? 1u : 0u;
    c.r.texel_projected_over += projected && c.r.texel_span_over + c.r.texel_absolute_over != over_before ? 1u : 0u;
    c.r.texel_unmeasured += unmeasured ? 1u : 0u;
    c.r.texel_over_uniform += (span_over || absolute_over) && !visible ? 1u : 0u;
    c.r.texel_biased += biased ? 1u : 0u;
}

// ---- the texture maps a draw reads ------------------------------------------------------------------

// why GX's rules refuse a texture, or NULL
static const char *texture_refused(const WlGxFifoCheckMap *m) {
    uint32_t largest = m->width > m->height ? m->width : m->height, levels = 1;

    if (m->format > WL_GX_TEX_C8) {
        return "a format GX does not have";
    }
    if (m->width == 0 || m->height == 0 || m->width > 1024u || m->height > 1024u) {
        return "a size outside 1..1024";
    }
    if ((m->address & 31u) != 0) {
        return "an image not 32-byte aligned";
    }
    if (m->mips > 1u) {
        if ((m->width & (m->width - 1u)) != 0 || (m->height & (m->height - 1u)) != 0) {
            return "mipmaps of a size not a power of two";
        }
        while ((largest >>= 1) != 0) {
            levels++;
        }
        if (m->mips > levels) {
            return "more mipmaps than levels down to 1x1";
        }
    }
    return NULL;
}

static bool spans_overlap(uint32_t a, uint32_t a_bytes, uint32_t b, uint32_t b_bytes) {
    return a < b + b_bytes && b < a + a_bytes;
}

// A map's texture memory as Dolphin reads the hardware (VideoCommon/TMEM.cpp): the even half always, the odd
// half for a mipmapped or 32-bit texture (a 32-bit texel is two 16-bit ones, its red and alpha in one bank,
// green and blue in the other), a mipmapped texture's even half twice its bytes (its smaller even levels
// after it) and a 32-bit mipmapped one's odd half too; out[1] or out[3] 0 for a half not used
static void tmem_footprint(const uint32_t tmem[4], const WlGxFifoCheckMap *m, uint32_t out[4]) {
    bool mipmapped = m->mips > 1u, wide = m->format == WL_GX_TEX_RGBA8;

    out[0] = tmem[0];
    out[1] = mipmapped ? 2u * tmem[1] : tmem[1];
    out[2] = tmem[2];
    out[3] = mipmapped || wide ? (mipmapped && wide ? 2u * tmem[3] : tmem[3]) : 0u;
}

// where libogc's regions (GX_Init's, gx.c: _gxtexregionaddrtable) never put a texture (WlGxFifoCheck's
// tmem_unlike_why; gx_shadow.h's wl_gx_shadow_tmem_unlike): a 32-bit texture's halves in one bank of the two
// (0..512K, 512K..1M), or of two sizes; a colour-indexed texture in the odd bank (the TLUTs': GX_InitTlutRegion
// takes 512K..1M only). -1 where it is like them. (A mipmapped colour-indexed texture's even levels run over
// its odd half in libogc's too.)
static int tmem_unlike_libogc(uint32_t why) {
    return (why & WL_GX_TMEM_ONE_BANK) ? 0 : (why & WL_GX_TMEM_TWO_SIZES) ? 1 : (why & WL_GX_TMEM_CI_TLUT_BANK) ? 2 : -1;
}
// ---- GX's texture cache --------------------------------------------------------------------------------
// The console's texture unit reads a map through its region of the texture memory as a cache, its lines tagged
// by main-memory address; only GX_InvalidateTexAll (or a region's invalidate) forgets them. Between two
// invalidates the checker keeps the memory written (EFB copies, images the processor made), the memory the draws
// sampled, and the memory written after it was sampled (its old lines may be in the cache).
#define TEX_RANGES 4096u

typedef struct TexRange {
    uintptr_t start, end;
} TexRange;

static struct {
    TexRange written[TEX_RANGES], sampled[TEX_RANGES], stale[TEX_RANGES];
    unsigned written_n, sampled_n, stale_n;
} tc;

static bool ranges_hit(const TexRange *r, unsigned n, uintptr_t start, uintptr_t end) {
    for (unsigned i = 0; i < n; i++) {
        if (start < r[i].end && r[i].start < end) {
            return true;
        }
    }
    return false;
}

static void range_add(TexRange *r, unsigned *n, uintptr_t start, uintptr_t end) {
    for (unsigned i = 0; i < *n; i++) {
        if (start >= r[i].start && end <= r[i].end) {
            return; // (held already)
        }
        if (start == r[i].end || end == r[i].start) {
            // (beside one held: the ring's and the arena's neighbours, joined)
            r[i].start = start < r[i].start ? start : r[i].start;
            r[i].end = end > r[i].end ? end : r[i].end;
            return;
        }
    }
    if (*n == TEX_RANGES) {
        c.r.tex_ranges_lost++;
        return;
    }
    r[*n].start = start;
    r[*n].end = end;
    (*n)++;
}

static void tex_written(uintptr_t start, uintptr_t end) {
    c.r.tex_writes++;
    if (ranges_hit(tc.sampled, tc.sampled_n, start, end)) {
        range_add(tc.stale, &tc.stale_n, start, end);
    }
    range_add(tc.written, &tc.written_n, start, end);
}

static void target_written(uintptr_t start, uintptr_t end);

void wl_gx_fifo_check_written(const void *start, size_t bytes) {
    if (bytes != 0) {
        target_written((uintptr_t)start, (uintptr_t)start + bytes);
    }
    if (!wl_host_gx_fifo_checking() || bytes == 0) {
        return;
    }
    tex_written((uintptr_t)start, (uintptr_t)start + bytes);
    wl_gx_vc_model_written((uintptr_t)start, (uintptr_t)start + bytes);
    unready_clear((uintptr_t)start, (uintptr_t)start + bytes); // (xi dyntrans: committed)
}

void wl_gx_fifo_check_tex_invalidate(void) {
    if (!wl_host_gx_fifo_checking()) {
        return;
    }
    c.r.tex_invalidates++;
    tex_cache_forget();
}

static void tex_cache_forget(void) {
    tc.written_n = tc.sampled_n = tc.stale_n = 0;
}

// a map's image with its mipmaps, in bytes
static uint32_t map_bytes(const WlGxFifoCheckMap *m) {
    uint32_t w = m->width, h = m->height, bytes = 0;

    for (uint32_t level = 0; level < (m->mips != 0 ? m->mips : 1u) && level < 11u; level++) {
        bytes += (uint32_t)wl_gx_tex_bytes((WlGxTexFormat)m->format, w, h);
        w = w > 1u ? w / 2u : 1u;
        h = h > 1u ? h / 2u : 1u;
    }
    return bytes;
}

// the draw's maps against what was written since the last invalidate; then sampled
static void tex_cache_check(uint32_t draw, const WlGxFifoCheckMap maps[8], uint32_t read) {
    bool unsynced = false, stale = false;

    for (unsigned n = 0; n < 8u; n++) {
        const WlGxFifoCheckMap *m = &maps[n];
        uintptr_t start, end;

        if (!(read & (1u << n)) || m->address == 0 || m->format >= WL_GX_TEX_FORMAT_COUNT) {
            continue;
        }
        start = m->address;
        end = start + map_bytes(m);
        if (ranges_hit(tc.written, tc.written_n, start, end)) {
            bool old = ranges_hit(tc.stale, tc.stale_n, start, end);

            if (!unsynced && c.r.tex_unsynced == 0) {
                c.r.tex_unsynced_first_draw = draw;
                snprintf(c.r.tex_unsynced_first, sizeof c.r.tex_unsynced_first,
                         "draw %u: map %u, %#lx (format %u, %ux%u, %u levels) written since GX's texture cache was "
                         "invalidated%s",
                         (unsigned)draw, n, (unsigned long)start, (unsigned)m->format, (unsigned)m->width,
                         (unsigned)m->height, (unsigned)m->mips, old ? ", and sampled before the write" : "");
                WL_LOG_E("GXFIFO", "a texture sampled with no invalidate after its memory was written: %s",
                         c.r.tex_unsynced_first);
            }
            unsynced = true;
            stale = stale || old;
        }
        range_add(tc.sampled, &tc.sampled_n, start, end);
    }
    c.r.tex_unsynced += unsynced ? 1u : 0u;
    c.r.tex_stale += stale ? 1u : 0u;
}


// ---- TLUT slots ---------------------------------------------------------------------------------------
// The bytes a load into slot `slot` writes on the console: its region's entries (not the table's: libogc's
// GX_LoadTlut sends the region's size), each copied 16 times (512 bytes for 16 entries): 8K for a 256-entry
// region, 32K for the packed layout's 1K-entry slots 16-19
static uint32_t tlut_load_bytes(uint32_t slot, bool packed) {
    return packed && slot >= 16u && slot < WL_GX_TLUT_REGIONS ? 0x8000u : 0x2000u;
}

void wl_gx_fifo_check_tlut(uint32_t slot, uint32_t layout, bool packed, bool libogc) {
    uint32_t region[2], bytes;
    unsigned k;

    if (!wl_host_gx_fifo_checking() || libogc) {
        return;
    }
    slot = slot < WL_GX_TLUT_REGIONS ? slot : 0u;
    wl_gx_shadow_tlut_tmem(slot, (WlGxTmemLayout)layout, packed, region);
    bytes = tlut_load_bytes(slot, packed);
    c.r.tlut_loads++;
    for (k = 0; k < WL_GX_TLUT_REGIONS; k++) {
        if (k != slot && c.tlut[k].loaded && spans_overlap(region[0], bytes, c.tlut[k].address, c.tlut[k].bytes)) {
            c.tlut[k].stomped = true;
        }
    }
    c.tlut[slot].loaded = true;
    c.tlut[slot].stomped = false;
    c.tlut[slot].address = region[0];
    c.tlut[slot].bytes = bytes;
}

// the TLUT rules for map `n` of a draw (colour-indexed): whether its slot holds what its last load wrote, where
// it lies now, at an address the index's OR keeps; and whether any map the draw reads shares its memory
static void tlut_read(uint32_t draw, unsigned n, const WlGxFifoCheckMap *m, uint32_t layout, bool packed,
                      const uint32_t foot[8][4], uint32_t read, bool *overlap) {
    uint32_t slot = m->tlut < WL_GX_TLUT_REGIONS ? m->tlut : 0u, region[2], bytes = tlut_load_bytes(slot, packed);
    uint32_t align = m->format == WL_GX_TEX_C8 ? 0x2000u : 0x200u; // (the index's bits times 32 bytes)
    const char *why = NULL;
    unsigned k, h;

    wl_gx_shadow_tlut_tmem(slot, (WlGxTmemLayout)layout, packed, region);
    c.r.tlut_reads++;
    if (!c.tlut[slot].loaded || c.tlut[slot].address != region[0]) {
        c.r.tlut_unloaded++;
        why = "its slot never loaded where it lies";
    } else if (c.tlut[slot].stomped) {
        c.r.tlut_stomped++;
        c.r.tlut_stomped_upper += slot >= 1u && slot <= 3u ? 1u : 0u;
        why = "its slot overwritten by a later load into another";
    }
    if ((region[0] & (align - 1u)) != 0) {
        c.r.tlut_misaligned++;
    }
    if (why != NULL && c.r.tlut_first[0] == 0) {
        c.r.tlut_first_draw = draw;
        snprintf(c.r.tlut_first, sizeof c.r.tlut_first, "map %u (format %u, %ux%u): %s (slot %u at %#x)", n,
                 (unsigned)m->format, (unsigned)m->width, (unsigned)m->height, why, (unsigned)slot,
                 (unsigned)region[0]);
    }
    for (k = 0; k < 8u; k++) {
        for (h = 0; (read & (1u << k)) != 0 && h < 2u; h++) {
            *overlap = *overlap || spans_overlap(region[0], bytes, foot[k][2u * h], foot[k][2u * h + 1u]);
        }
    }
}

void wl_gx_fifo_check_maps(uint32_t draw, const WlGxFifoCheckMap maps[8], uint32_t read, uint32_t layout, bool packed,
                           bool libogc) {
    uint32_t tmem[8][4], foot[8][4];
    static const char *const k_unlike[3] = {"a 32-bit texture's halves in one bank",
                                            "a 32-bit texture's halves of two sizes",
                                            "a colour-indexed texture in the TLUTs' bank"};
    bool overlap = false, used = false, refused = false, foot_overlap = false, unlike = false, ci_blend = false;
    bool tlut_overlap = false;
    unsigned n, k, unlike_why = 0;
    uint32_t tmem_why, strict_why = 0;
    int unlike_n;

    if (!wl_host_gx_fifo_checking() || read == 0) {
        return;
    }
    tex_cache_check(draw, maps, read);
    c.r.maps_checked++;
    for (n = 0; n < 8u; n++) {
        const char *why;

        if ((read & (1u << n)) == 0) {
            continue;
        }
        why = texture_refused(&maps[n]);
        if (why == NULL && maps[n].address != 0) {
            // (its image and levels inside the memory it lies in, when told)
            const struct CheckMemory *m = memory_of(maps[n].address);
            size_t bytes = wl_gx_tex_bytes_mips((WlGxTexFormat)maps[n].format, maps[n].width, maps[n].height,
                                                maps[n].mips);

            why = m != NULL && maps[n].address + bytes > m->end ? "an image past the end of its memory" : NULL;
        }
        if (why != NULL && !refused) {
            refused = true;
            if (c.r.textures_refused == 0) {
                c.r.texture_first_draw = draw;
                snprintf(c.r.texture_first, sizeof c.r.texture_first,
                         "map %u: %s (format %u, %ux%u, %u levels, image %#lx)", n, why, (unsigned)maps[n].format,
                         (unsigned)maps[n].width, (unsigned)maps[n].height, (unsigned)maps[n].mips,
                         (unsigned long)maps[n].address);
            }
        }
        // (the SDK verifier's warning 24: a colour-indexed texture's levels not blended)
        if ((maps[n].format == WL_GX_TEX_C4 || maps[n].format == WL_GX_TEX_C8) && maps[n].mips > 1u &&
            maps[n].min_filter >= WL_GX_FILTER_NEAREST_MIP_LINEAR && !ci_blend) {
            ci_blend = true;
            if (c.r.ci_mip_linear == 0) {
                c.r.ci_mip_linear_first_draw = draw;
                snprintf(c.r.ci_mip_linear_first, sizeof c.r.ci_mip_linear_first,
                         "map %u: format %u, %ux%u, %u levels, filter %u, image %#lx", n, (unsigned)maps[n].format,
                         (unsigned)maps[n].width, (unsigned)maps[n].height, (unsigned)maps[n].mips,
                         (unsigned)maps[n].min_filter, (unsigned long)maps[n].address);
            }
        }
        wl_gx_shadow_tmem(n, maps[n].set, (WlGxTmemLayout)layout, tmem[n]);
        tmem_footprint(tmem[n], &maps[n], foot[n]);
        tmem_why = wl_gx_shadow_tmem_unlike(maps[n].format, maps[n].width, maps[n].height, maps[n].mips, tmem[n]);
        unlike_n = libogc ? -1 : tmem_unlike_libogc(tmem_why);
        if (!libogc && (tmem_why & WL_GX_TMEM_STRICT) != 0) {
            if (c.r.tmem_strict == 0 && strict_why == 0) {
                c.r.tmem_strict_first_draw = draw;
                snprintf(c.r.tmem_strict_first, sizeof c.r.tmem_strict_first,
                         "map %u: %s (even %05x %uK, odd %05x %uK; format %u, %ux%u, %u levels)", n,
                         (tmem_why & WL_GX_TMEM_EVEN_SHORT) ? "its even half cannot hold level 0"
                                                            : "its odd half cannot hold its other half or level 1",
                         (unsigned)tmem[n][0], (unsigned)(tmem[n][1] >> 10), (unsigned)tmem[n][2],
                         (unsigned)(tmem[n][3] >> 10), (unsigned)maps[n].format, (unsigned)maps[n].width,
                         (unsigned)maps[n].height, (unsigned)maps[n].mips);
            }
            strict_why |= tmem_why & WL_GX_TMEM_STRICT;
        }
        why = unlike_n >= 0 ? k_unlike[unlike_n] : NULL;
        unlike_why |= unlike_n >= 0 ? 1u << unlike_n : 0u;
        if (why != NULL && !unlike) {
            unlike = true;
            if (c.r.tmem_unlike_libogc == 0) {
                c.r.tmem_unlike_first_draw = draw;
                snprintf(c.r.tmem_unlike_first, sizeof c.r.tmem_unlike_first,
                         "map %u: %s (even %05x %uK, odd %05x %uK; format %u, %ux%u, %u levels)", n, why,
                         (unsigned)tmem[n][0], (unsigned)(tmem[n][1] >> 10), (unsigned)tmem[n][2],
                         (unsigned)(tmem[n][3] >> 10), (unsigned)maps[n].format, (unsigned)maps[n].width,
                         (unsigned)maps[n].height, (unsigned)maps[n].mips);
            }
        }
    }
    for (n = 0; !libogc && n < 8u; n++) {
        for (k = n + 1u; (read & (1u << n)) != 0 && k < 8u; k++) {
            unsigned hn, hk;

            if ((read & (1u << k)) == 0) {
                continue;
            }
            for (hn = 0; hn < 2u; hn++) {
                for (hk = 0; hk < 2u; hk++) {
                    if (spans_overlap(tmem[n][2u * hn], tmem[n][2u * hn + 1u], tmem[k][2u * hk],
                                      tmem[k][2u * hk + 1u])) {
                        // (an odd half holds the odd levels: a texture without mipmaps may not touch it)
                        used = used || ((hn == 0 || maps[n].mips > 1u) && (hk == 0 || maps[k].mips > 1u));
                        c.r.tmem_pairs |= 1ull << (n * 8u + k);
                        if (c.r.tmem_overlaps == 0 && !overlap) {
                            c.r.tmem_first_draw = draw;
                            snprintf(c.r.tmem_first, sizeof c.r.tmem_first,
                                     "map %u's %s half (%05x, %uK, set %u, format %u, %u levels) on map %u's %s half "
                                     "(%05x, %uK, set %u, format %u, %u levels)",
                                     n, hn != 0 ? "odd" : "even", (unsigned)tmem[n][2u * hn],
                                     (unsigned)(tmem[n][2u * hn + 1u] >> 10), (unsigned)maps[n].set,
                                     (unsigned)maps[n].format, (unsigned)maps[n].mips, k, hk != 0 ? "odd" : "even",
                                     (unsigned)tmem[k][2u * hk], (unsigned)(tmem[k][2u * hk + 1u] >> 10),
                                     (unsigned)maps[k].set, (unsigned)maps[k].format, (unsigned)maps[k].mips);
                        }
                        overlap = true;
                    }
                    if (foot[n][2u * hn + 1u] != 0 && foot[k][2u * hk + 1u] != 0 &&
                        spans_overlap(foot[n][2u * hn], foot[n][2u * hn + 1u], foot[k][2u * hk],
                                      foot[k][2u * hk + 1u])) {
                        if (c.r.tmem_footprint_overlaps == 0 && !foot_overlap) {
                            c.r.tmem_footprint_first_draw = draw;
                            snprintf(c.r.tmem_footprint_first, sizeof c.r.tmem_footprint_first,
                                     "map %u's %s footprint (%05x, %uK; format %u, %u levels) on map %u's %s "
                                     "footprint (%05x, %uK; format %u, %u levels)",
                                     n, hn != 0 ? "odd" : "even", (unsigned)foot[n][2u * hn],
                                     (unsigned)(foot[n][2u * hn + 1u] >> 10), (unsigned)maps[n].format,
                                     (unsigned)maps[n].mips, k, hk != 0 ? "odd" : "even", (unsigned)foot[k][2u * hk],
                                     (unsigned)(foot[k][2u * hk + 1u] >> 10), (unsigned)maps[k].format,
                                     (unsigned)maps[k].mips);
                        }
                        foot_overlap = true;
                    }
                }
            }
        }
    }
    c.r.tmem_footprint_overlaps += foot_overlap ? 1u : 0u;
    c.r.tmem_unlike_libogc += unlike ? 1u : 0u;
    c.r.tmem_strict += strict_why != 0 ? 1u : 0u;
    c.r.tmem_strict_why[0] += (strict_why & WL_GX_TMEM_EVEN_SHORT) != 0 ? 1u : 0u;
    c.r.tmem_strict_why[1] += (strict_why & WL_GX_TMEM_ODD_SHORT) != 0 ? 1u : 0u;
    for (k = 0; k < 3u; k++) {
        c.r.tmem_unlike_why[k] += (unlike_why >> k) & 1u;
    }
    c.r.tmem_overlaps += overlap ? 1u : 0u;
    for (n = 0; !libogc && n < 8u; n++) {
        if ((read & (1u << n)) != 0 && (maps[n].format == WL_GX_TEX_C4 || maps[n].format == WL_GX_TEX_C8)) {
            tlut_read(draw, n, &maps[n], layout, packed, foot, read, &tlut_overlap);
        }
    }
    c.r.tlut_tmem_overlaps += tlut_overlap ? 1u : 0u;
    c.r.ci_mip_linear += ci_blend ? 1u : 0u;
    c.r.tmem_overlaps_used += used ? 1u : 0u;
    c.r.textures_refused += refused ? 1u : 0u;
}

// ---- EFB copies -------------------------------------------------------------------------------------

void wl_gx_fifo_check_copy(const void *dst, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t format) {
    const struct CheckMemory *m;
    const char *why = NULL;
    size_t bytes;
    uint32_t tile_width;

    if (!wl_host_gx_fifo_checking() || format >= WL_GX_TEX_FORMAT_COUNT) {
        return;
    }
    bytes = wl_gx_tex_bytes((WlGxTexFormat)format, w, h);
    // (a tile 8 texels wide for 4- and 8-bit texels, 4 for 16- and 32-bit ones)
    tile_width = format == WL_GX_TEX_IA8 || format == WL_GX_TEX_RGB565 || format == WL_GX_TEX_RGB5A3 ||
                         format == WL_GX_TEX_RGBA8
                     ? 4u
                     : 8u;
    c.r.copies_checked++;
    m = memory_of((uintptr_t)dst);
    // (GX_SetTexCopySrc's: left, top, width and height multiples of two; GX_SetTexCopyDst's width of whole
    // tiles; GX_CopyTex's destination 32-byte aligned)
    if (((uintptr_t)dst & 31u) != 0) {
        why = "a destination not 32-byte aligned";
    } else if (((x | y | w | h) & 1u) != 0) {
        why = "a source rectangle of odd numbers";
    } else if (w % tile_width != 0) {
        why = "a width not of whole tiles";
    } else if (m != NULL && (uintptr_t)dst + bytes > m->end) {
        why = "a destination past the end of its memory";
    }
    if (why != NULL && c.r.copies_refused++ == 0) {
        snprintf(c.r.copy_first, sizeof c.r.copy_first, "%s: %ux%u at (%u, %u) to %#lx (%lu bytes, tiles %u wide)",
                 why, (unsigned)w, (unsigned)h, (unsigned)x, (unsigned)y, (unsigned long)(uintptr_t)dst,
                 (unsigned long)bytes, (unsigned)tile_width);
        WL_LOG_E("GXFIFO", "an EFB copy GX refuses: %s", c.r.copy_first);
    }
    tex_written((uintptr_t)dst, (uintptr_t)dst + bytes);
}

// ---- EFB copies to a texture and the processor's cache (the switch targetverify's rule) ---------------------
// The console's copy not invalidated first (gx_target.h's resident target, wl_gx_copy_efb_texture_again) assumes
// the processor has not touched its range since the copy before: a write in between can leave a modified line
// that a cast-out writes over the GPU's picture (OS 5.3 p.36), and means the memory has another owner. Each
// range a copy wrote is kept with whether the processor wrote over it since (ranges a copy overlaps joined: a copy's
// memory stays out of the cache until the processor writes there); a copy that invalidates drops the writes inside
// its own range, one that does not is counted when its range was written.
#define TARGET_RANGES 256u

static struct {
    bool on; // (targetverify alone: the rule without the rest of the check)
    struct TargetRange {
        uintptr_t start, end;
        bool written;
        uintptr_t written_start, written_end; // the first write since its copy
    } r[TARGET_RANGES];
    unsigned n;
} tg;

static void targets_forget(void) {
    tg.n = 0;
}

static bool targets_on(void) {
    return tg.on || wl_host_gx_fifo_checking();
}

void wl_host_gx_fifo_check_targets(bool on) {
    tg.on = on;
}

static void targets_summary(void) {
    WL_LOG_I("GXFIFO",
             "EFB copies to a texture: %u, %u not invalidated first; %u processor writes over a copy's range, %u "
             "copies not invalidated over such a write (two owners, a line the cache may keep), %u not invalidated "
             "into memory no copy wrote, %u ranges not kept",
             (unsigned)c.r.target_copies, (unsigned)c.r.target_resident, (unsigned)c.r.target_written,
             (unsigned)c.r.target_overwritten, (unsigned)c.r.target_unknown, (unsigned)c.r.target_lost);
    if (c.r.target_overwritten != 0) {
        WL_LOG_I("GXFIFO", "the first: %s", c.r.target_first);
    }
    if (c.r.target_unknown != 0) {
        WL_LOG_I("GXFIFO", "the first into memory no copy wrote: %s", c.r.target_unknown_first);
    }
}

void wl_gx_target_verify(uint32_t every) {
    // (the host's one memory has no cache to compare: the checker's rule instead)
    wl_host_gx_fifo_check_targets(every != 0);
    if (every != 0) {
        WL_LOG_I("TARGETVERIFY", "on (the host): processor writes over an EFB copy's range before a copy into it that "
                                 "is not invalidated again counted (the FIFO checker's rule)");
        atexit(targets_summary);
    }
}

static void target_written(uintptr_t start, uintptr_t end) {
    unsigned i;

    if (!targets_on()) {
        return;
    }
    for (i = 0; i < tg.n; i++) {
        struct TargetRange *t = &tg.r[i];

        if (start < t->end && t->start < end) {
            c.r.target_written++;
            if (!t->written) {
                t->written = true;
                t->written_start = start;
                t->written_end = end;
            }
        }
    }
}

void wl_gx_fifo_check_target(const void *dst, size_t bytes, bool resident) {
    uintptr_t start = (uintptr_t)dst, end = start + bytes;
    bool overwritten = false, covered = false, still_written = false;
    uintptr_t near_start = 0, near_end = 0; // (a range the copy overlaps)
    uintptr_t merged_start = start, merged_end = end, w_start = 0, w_end = 0;
    unsigned i;

    if (!targets_on() || bytes == 0) {
        return;
    }
    c.r.target_copies++;
    c.r.target_resident += resident ? 1u : 0u;
    for (i = 0; i < tg.n;) {
        struct TargetRange *t = &tg.r[i];

        if (!(start < t->end && t->start < end)) {
            i++;
            continue;
        }
        if (resident && t->written && !overwritten) {
            overwritten = true;
            if (c.r.target_overwritten++ == 0) {
                snprintf(c.r.target_first, sizeof c.r.target_first,
                         "a copy of %lu bytes to %#lx not invalidated, over %#lx-%#lx the processor wrote since the "
                         "copy before (%#lx-%#lx)",
                         (unsigned long)bytes, (unsigned long)start, (unsigned long)t->written_start,
                         (unsigned long)t->written_end, (unsigned long)t->start, (unsigned long)t->end);
                WL_LOG_E("GXFIFO", "%s", c.r.target_first);
            }
        }
        covered = covered || (start >= t->start && end <= t->end);
        near_start = t->start;
        near_end = t->end;
        // (joined with the copy's: memory a copy wrote stays out of the processor's cache until it writes there;
        // an invalidate drops the lines of the copy's own range, a write outside it stays)
        merged_start = t->start < merged_start ? t->start : merged_start;
        merged_end = t->end > merged_end ? t->end : merged_end;
        if (!resident && t->written && !(t->written_start >= start && t->written_end <= end) && !still_written) {
            still_written = true;
            w_start = t->written_start;
            w_end = t->written_end;
        }
        tg.r[i] = tg.r[--tg.n];
    }
    if (resident && !covered && c.r.target_unknown++ == 0) {
        snprintf(c.r.target_unknown_first, sizeof c.r.target_unknown_first,
                 "a copy of %lu bytes to %#lx not invalidated, over %s %#lx-%#lx", (unsigned long)bytes,
                 (unsigned long)start, near_end != 0 ? "only part of a range a copy wrote," : "no range a copy wrote",
                 (unsigned long)near_start, (unsigned long)near_end);
    }
    if (tg.n == TARGET_RANGES) {
        c.r.target_lost++;
        tg.r[0] = tg.r[--tg.n];
    }
    tg.r[tg.n].start = merged_start;
    tg.r[tg.n].end = merged_end;
    tg.r[tg.n].written = still_written;
    tg.r[tg.n].written_start = w_start;
    tg.r[tg.n].written_end = w_end;
    tg.n++;
}
