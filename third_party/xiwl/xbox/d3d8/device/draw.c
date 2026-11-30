// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the draws. The vertices are fetched from the streams (or the caller's, or immediate
// mode's) and drawn one of two ways:
//  - the transform unit's (fixed-function XYZ): the world, view and projection matrices made one, which GX
//    takes as its position matrix and its projection when the projection's depth is a function of w (as
//    every perspective and orthographic projection's is), the viewport and its depth range folded in;
//  - the processor's (XYZRHW, a projection GX cannot take): each vertex in the back
//    buffer's pixels with its depth (0..1) and w, sent to GX as (x w, y w, -w) with a perspective whose depth
//    a + b / w is fitted to the draw's vertices, so that GX interpolates colours and coordinates for the
//    perspective as the NV2A does; or orthographic, (x, y, depth - 1), when every w is the same or no fit
//    holds (xbox/gpu/nv2a_gx.c's projection_fit is the model: read, not called).
// Xbox primitives GX lacks are converted: a line loop to a strip closed, a polygon to a fan, a quad strip
// to quads. (xi trim, 2026-11-23: the Xbox vertex programs' paths are gone, program.c and the rest: FFXI's draws are
// the fixed function's; wii/xiwl README, "Trimmed".)
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "wl/platform/gx_direct_list.h"
#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_raw.h"
#include "wl/platform/gx_record.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/hitclock.h" // (xi: FFXI_WII_HITCLOCK=1, the light set steps of the runtime hits)
#include "xbox/d3d8/device/d3d8_internal.h"


// ---- matrices ---------------------------------------------------------------------------------------

static void mat_mul(const float *a, const float *b, float *out) {
    float t[16];
    unsigned r, c;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            t[4 * r + c] = a[4 * r] * b[c] + a[4 * r + 1] * b[4 + c] + a[4 * r + 2] * b[8 + c] + a[4 * r + 3] * b[12 + c];
        }
    }
    memcpy(out, t, sizeof t);
}

// world (D3DTS_WORLD 6) x view (0) x projection (1): clip = (x, y, z, 1) M, row vectors as D3D's
// (xi zone Z3: one compiled body for begin, d3d8_draw and wl_d3d8_external_again, so a run's numbers are begin's bit for
// bit whatever the compiler fuses)
static __attribute__((noinline)) void composite_world(const WlD3d8Device *dev, const float world[16], float m[16]) {
    mat_mul(world, dev->transform[0], m);
    mat_mul(m, dev->transform[1], m);
}

static void composite(const WlD3d8Device *dev, float m[16]) {
    composite_world(dev, dev->transform[6], m);
}

// Whether clip-space z is alpha w + beta for every vertex (columns 2 and 3 of M), as a perspective or an
// orthographic projection's is; *ortho when w is a constant (column 3 (0, 0, 0, c), c > 0).
static __attribute__((noinline)) bool depth_of_w(const float *m, float *alpha, float *beta, bool *ortho) {
    float big = 0.0f, a;
    unsigned i, k = 0;

    for (i = 0; i < 3; i++) {
        if (fabsf(m[4 * i + 3]) > big) {
            big = fabsf(m[4 * i + 3]);
            k = i;
        }
    }
    if (big == 0.0f) {
        *ortho = true;
        return m[15] > 0.0f;
    }
    *ortho = false;
    a = m[4 * k + 2] / m[4 * k + 3];
    for (i = 0; i < 3; i++) {
        float want = a * m[4 * i + 3];

        if (fabsf(m[4 * i + 2] - want) > 1e-5f * (fabsf(m[4 * i + 2]) + fabsf(want)) + 1e-12f) {
            return false;
        }
    }
    *alpha = a;
    *beta = m[14] - a * m[15];
    return true;
}

// a perspective's near and far planes from its depth a + b / w (the eye's distance from the depth, for GX's fog)
static void planes(float a, float b, float *n, float *f) {
    if (b < 0.0f && a > 0.0f) {
        *n = -b / a;
        *f = a > 1.0f + 1e-7f ? -b / (a - 1.0f) : *n * 1e7f;
    } else {
        *n = 0.0f;
        *f = 1.0f;
    }
}

// (the fixed function's texture coordinates, generated or the vertex's, and their transform: light.c's
// d3d8_ff_texcoord; a cube map's direction and a volume's r: texture_cube.c's d3d8_tex_coord)

static uint8_t byte01(float v) {
    if (!(v > 0.0f)) {
        return 0;
    }
    if (v >= 1.0f) {
        return 255;
    }
    return (uint8_t)(v * 255.0f + 0.5f);
}

static void color_bytes(const float *v, uint8_t *out) {
    out[0] = byte01(v[0]);
    out[1] = byte01(v[1]);
    out[2] = byte01(v[2]);
    out[3] = byte01(v[3]);
}

// ---- primitives -------------------------------------------------------------------------------------

typedef struct Prims {
    WlGxDirectPrim gx;
    uint32_t n;      // vertices of `seq`
    uint32_t *seq;   // references into the processed vertices
    bool list;       // each primitive its own vertices (points, lines, triangles, quads)
    uint32_t size;   // a list's vertices a primitive
    uint32_t base;   // (drawoh2) each reference less this the vertex's number: 0 once prims_relative ran
} Prims;

static uint32_t *seq_room(WlD3d8Device *dev, uint32_t n) {
    dev->seq = d3d8_grow(dev, dev->seq, &dev->seq_cap, n, sizeof *dev->seq, false);
    if (dev->seq == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, n);
    }
    return dev->seq;
}

// The Xbox's primitive of `count` references as GX's: lists and strips as they are, a line loop closed, a
// polygon a fan, a quad strip quads; whole primitives only.
static bool prims_make(WlD3d8Device *dev, uint32_t prim, const uint32_t *refs, uint32_t count, Prims *p) {
    uint32_t i, n = 0, *s;

    memset(p, 0, sizeof *p);
    switch (prim) {
    case 1: p->gx = WL_GX_DIRECT_POINTS; p->list = true; p->size = 1; n = count; break;
    case 2: p->gx = WL_GX_DIRECT_LINES; p->list = true; p->size = 2; n = count - count % 2u; break;
    case 3: p->gx = WL_GX_DIRECT_LINE_STRIP; n = count >= 2u ? count + 1u : 0u; break;
    case 4: p->gx = WL_GX_DIRECT_LINE_STRIP; n = count >= 2u ? count : 0u; break;
    case 5: p->gx = WL_GX_DIRECT_TRIANGLES; p->list = true; p->size = 3; n = count - count % 3u; break;
    case 6: p->gx = WL_GX_DIRECT_TRIANGLE_STRIP; n = count >= 3u ? count : 0u; break;
    case 7: case 10: p->gx = WL_GX_DIRECT_TRIANGLE_FAN; n = count >= 3u ? count : 0u; break;
    case 8: p->gx = WL_GX_DIRECT_QUADS; p->list = true; p->size = 4; n = count - count % 4u; break;
    case 9: p->gx = WL_GX_DIRECT_QUADS; p->list = true; p->size = 4; n = count >= 4u ? (count / 2u - 1u) * 4u : 0u; break;
    default:
        d3d8_unsupported(dev, D3D8_UNS_PRIMITIVE, prim);
        return false;
    }
    if (n == 0) {
        return false;
    }
    s = seq_room(dev, n);
    if (s == NULL) {
        return false;
    }
    if (prim == 9) {
        // quad i of the strip: v2i, v2i+1, v2i+3, v2i+2
        for (i = 0; 4u * i < n; i++) {
            s[4 * i] = refs[2 * i];
            s[4 * i + 1] = refs[2 * i + 1];
            s[4 * i + 2] = refs[2 * i + 3];
            s[4 * i + 3] = refs[2 * i + 2];
        }
    } else {
        memcpy(s, refs, (prim == 3 ? count : n) * sizeof *s);
        if (prim == 3) {
            s[count] = refs[0];
        }
    }
    p->seq = s;
    p->n = n;
    return true;
}

// ---- the references, the way of now -------------------------------------------------------------------------

// The switch d3d8drawold (wl_d3d8_set_draw_old): the indices read into 32-bit ones (device.c), scanned for their
// range, made references and copied into the primitives' sequence; the elements' conversions as before (vertex.c)
static bool g_draw_old;

void wl_d3d8_set_draw_old(bool on) {
    if (on && !g_draw_old) {
        WL_LOG_I(D3D8_TAG, "indices and vertex elements read as before (d3d8drawold)");
    }
    g_draw_old = on;
}

bool d3d8_draw_old(void) {
    return g_draw_old;
}

// The switch d3d8drawselfold (wl_d3d8_set_drawself_old): the processor's orthographic draws made lists and looked at
// for vertices behind the eye whatever their w (fit's divisions at every vertex), their depths less a bias of 0
static bool g_drawself_old;

void wl_d3d8_set_drawself_old(bool on) {
    if (on && !g_drawself_old) {
        WL_LOG_I(D3D8_TAG, "draws' fetch and orthographic primitives as before (d3d8drawselfold)");
    }
    g_drawself_old = on;
}

bool d3d8_drawself_old(void) {
    return g_drawself_old;
}

// The switch d3d8drawoh2old (wl_d3d8_set_drawoh2_old): the references made relative to the smallest index in a pass of
// their own, a chunk's vertices' addresses written out before GX's writer reads them (emit_refs), and program.c's
// per-vertex loops (words_from_outputs) and skin_eval as before. The same words to GX either way.
static bool g_drawoh2_old;

void wl_d3d8_set_drawoh2_old(bool on) {
    if (on && !g_drawoh2_old) {
        WL_LOG_I(D3D8_TAG, "draws' references, words and per-vertex loops as before (d3d8drawoh2old)");
    }
    g_drawoh2_old = on;
}

// The switch d3d8drawoh3old (wl_d3d8_set_drawoh3_old): every draw's scratch cleared whether it reads it or not (the
// fixed function's lighting, the display list's hit, the projection), the indices read one pair's three comparisons at
// a time (those dlist.c kept unchanged with their range found again), and vbcache.c's key made by a look through the
// declaration for each register. The same words to GX either way.
static bool g_drawoh3_old;

void wl_d3d8_set_drawoh3_old(bool on) {
    if (on && !g_drawoh3_old) {
        WL_LOG_I(D3D8_TAG, "draws' scratch, indices and vertex buffers' keys as before (d3d8drawoh3old)");
    }
    g_drawoh3_old = on;
}

bool d3d8_drawoh3_old(void) {
    return g_drawoh3_old;
}

// The switch d3d8draw4old (wl_d3d8_set_draw4_old): the primitives behind the eye looked for a vertex at a time with a
// branch at each, the switches' getters asked at each use, program.c's per-draw counts and fetchcache.c's plans and
// lists as before. The same words to GX either way.
bool d3d8_draw4_off;

void wl_d3d8_set_draw4_old(bool on) {
    if (on && !d3d8_draw4_off) {
        WL_LOG_I(D3D8_TAG, "draws' culling, counts and kept inputs' plans as before (d3d8draw4old)");
    }
    d3d8_draw4_off = on;
}

// prims_make's primitive for `count` references without the references: false (reported as prims_make does) when
// the Xbox's primitive is not one or has no whole primitive
static bool prims_shape(WlD3d8Device *dev, uint32_t prim, uint32_t count, Prims *p) {
    uint32_t n = 0;

    memset(p, 0, sizeof *p);
    switch (prim) {
    case 1: p->gx = WL_GX_DIRECT_POINTS; p->list = true; p->size = 1; n = count; break;
    case 2: p->gx = WL_GX_DIRECT_LINES; p->list = true; p->size = 2; n = count - count % 2u; break;
    case 3: p->gx = WL_GX_DIRECT_LINE_STRIP; n = count >= 2u ? count + 1u : 0u; break;
    case 4: p->gx = WL_GX_DIRECT_LINE_STRIP; n = count >= 2u ? count : 0u; break;
    case 5: p->gx = WL_GX_DIRECT_TRIANGLES; p->list = true; p->size = 3; n = count - count % 3u; break;
    case 6: p->gx = WL_GX_DIRECT_TRIANGLE_STRIP; n = count >= 3u ? count : 0u; break;
    case 7: case 10: p->gx = WL_GX_DIRECT_TRIANGLE_FAN; n = count >= 3u ? count : 0u; break;
    case 8: p->gx = WL_GX_DIRECT_QUADS; p->list = true; p->size = 4; n = count - count % 4u; break;
    case 9: p->gx = WL_GX_DIRECT_QUADS; p->list = true; p->size = 4; n = count >= 4u ? (count / 2u - 1u) * 4u : 0u; break;
    default:
        d3d8_unsupported(dev, D3D8_UNS_PRIMITIVE, prim);
        return false;
    }
    p->n = n;
    return n != 0;
}

// the room of a sequence whose `count` references are written in the draw's order and then put in the primitive's
// (prims_order): a line loop's closing one, a quad strip's quads (4 for each 2 references)
static uint32_t prims_room(uint32_t prim, uint32_t count) {
    return prim == 9 ? 2u * count + 1u : count + 1u;
}

// the draw's `count` references in s (the sequence's room, prims_room) put in the primitive's order: a line loop
// closed, a quad strip's quads (v2i, v2i+1, v2i+3, v2i+2), made from the last one back so that none is overwritten
// before it is read (quad i writes 4i..4i+3, quads before it read up to 2i+1)
static void prims_order(Prims *p, uint32_t prim, uint32_t count, uint32_t *s) {
    if (prim == 3) {
        s[count] = s[0];
    } else if (prim == 9) {
        uint32_t i = p->n / 4u;

        while (i-- > 0) {
            uint32_t a = s[2 * i], b = s[2 * i + 1], c = s[2 * i + 2], d = s[2 * i + 3];

            s[4 * i] = a;
            s[4 * i + 1] = b;
            s[4 * i + 2] = d;
            s[4 * i + 3] = c;
        }
    }
    p->seq = s;
}

// A draw's 16-bit indices (little-endian, the guest's) read once into s as they are, their smallest and largest
// found as they are read; index_relative makes them the references (each less the smallest) when the smallest is not 0
// (two at a time: the smaller of the two against the smallest, the larger against the largest, three comparisons for
// two indices)
// (drawoh3: a pair put in order without a branch, b - a's sign a mask, the order of two indices of a list a coin's
// toss; then the smaller against the smallest and the larger against the largest, branches that seldom go the other
// way. The same smallest and largest)
static void index_read_sorted(const uint8_t *in, uint32_t count, uint32_t *s, uint32_t *lo, uint32_t *hi) {
    uint32_t l = 0xFFFFu, h = 0, i = 0;

    for (; i + 3u < count; i += 4u, in += 8, s += 4) {
        // (two pairs a time: the loop's own steps once for four)
        uint32_t a = wl_rd_le16(in), b = wl_rd_le16(in + 2), c = wl_rd_le16(in + 4), e = wl_rd_le16(in + 6);
        uint32_t d = b - a, f = e - c;

        s[0] = a;
        s[1] = b;
        s[2] = c;
        s[3] = e;
        d &= (uint32_t)((int32_t)d >> 31); // (b - a where b < a, else 0: both are under 65536)
        f &= (uint32_t)((int32_t)f >> 31);
        a += d;
        b -= d;
        c += f;
        e -= f;
        if (a < l) {
            l = a;
        }
        if (c < l) {
            l = c;
        }
        if (b > h) {
            h = b;
        }
        if (e > h) {
            h = e;
        }
    }
    count -= i;
    i = 0;
    if (count >= 2u) {
        uint32_t a = wl_rd_le16(in), b = wl_rd_le16(in + 2);

        s[0] = a;
        s[1] = b;
        l = a < l ? a : l;
        l = b < l ? b : l;
        h = a > h ? a : h;
        h = b > h ? b : h;
        i = 2;
    }
    if (i < count) {
        uint32_t a = wl_rd_le16(in + 2u * i);

        s[i] = a;
        l = a < l ? a : l;
        h = a > h ? a : h;
    }
    *lo = l;
    *hi = h;
}

static void index_read(const uint8_t *in, uint32_t count, uint32_t *s, uint32_t *lo, uint32_t *hi) {
    uint32_t l = 0xFFFFu, h = 0, i;

    if (!g_drawoh3_old) {
        index_read_sorted(in, count, s, lo, hi);
        return;
    }
    for (i = 0; i + 1u < count; i += 2u) {
        uint32_t a = wl_rd_le16(in + 2u * i), b = wl_rd_le16(in + 2u * i + 2u);

        s[i] = a;
        s[i + 1u] = b;
        if (a < b) {
            l = a < l ? a : l;
            h = b > h ? b : h;
        } else {
            l = b < l ? b : l;
            h = a > h ? a : h;
        }
    }
    if (i < count) {
        uint32_t a = wl_rd_le16(in + 2u * i);

        s[i] = a;
        l = a < l ? a : l;
        h = a > h ? a : h;
    }
    *lo = l;
    *hi = h;
}

static void index_relative(uint32_t *s, uint32_t count, uint32_t lo) {
    uint32_t i;

    for (i = 0; i < count; i++) {
        s[i] -= lo;
    }
}

// (drawoh2: a draw sent by reference takes the smallest index as the references' base, emit_refs and emit_index; the
// processor's primitives, emit's structures and a skinned draw's pieces take the vertices' numbers, made here first)
static void prims_relative(Prims *p) {
    if (p->base != 0) {
        index_relative(p->seq, p->n, p->base);
        p->base = 0;
    }
}

// a strip or fan made a list (each primitive its own vertices, the strip's alternate windings kept)
static bool prims_to_list(WlD3d8Device *dev, Prims *p) {
    uint32_t i, k = 0, n, *buf;

    prims_relative(p);
    if (p->list) {
        return true;
    }
    n = p->gx == WL_GX_DIRECT_LINE_STRIP ? (p->n - 1u) * 2u : (p->n - 2u) * 3u;
    dev->list = d3d8_grow(dev, dev->list, &dev->list_cap, n, sizeof *dev->list, false);
    if (dev->list == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, n);
        return false;
    }
    buf = dev->list;
    for (i = 0; i + 1u < p->n; i++) {
        if (p->gx == WL_GX_DIRECT_LINE_STRIP) {
            buf[k++] = p->seq[i];
            buf[k++] = p->seq[i + 1];
        } else if (i + 2u < p->n) {
            if (p->gx == WL_GX_DIRECT_TRIANGLE_FAN) {
                buf[k++] = p->seq[0];
                buf[k++] = p->seq[i + 1];
                buf[k++] = p->seq[i + 2];
            } else if ((i & 1u) == 0) {
                buf[k++] = p->seq[i];
                buf[k++] = p->seq[i + 1];
                buf[k++] = p->seq[i + 2];
            } else {
                buf[k++] = p->seq[i + 1];
                buf[k++] = p->seq[i];
                buf[k++] = p->seq[i + 2];
            }
        }
    }
    p->gx = p->gx == WL_GX_DIRECT_LINE_STRIP ? WL_GX_DIRECT_LINES : WL_GX_DIRECT_TRIANGLES;
    p->size = p->gx == WL_GX_DIRECT_LINES ? 2u : 3u;
    p->list = true;
    p->seq = buf;
    p->n = k;
    return true;
}

// ---- emitting -------------------------------------------------------------------------------------

typedef struct Emit {
    bool cpu;            // vertices from dev->verts (else the transform unit's, from dev->inputs)
    bool perspective;    // (cpu) sent as (x w, y w, -w)
    uint8_t texcoords;   // GX coordinates sent
    const D3d8Decl *decl;
    const D3d8Combine *comb;
    // fetchlive: (the transform unit's) colour 1 made from the inputs (else zero: not sent), the normal (else zero:
    // not lit); both under the switch d3d8fetchliveold, as before
    bool two, normal;
} Emit;

// (no memset of the whole vertex, nor memcpy of its colours and normal: on the console those calls a vertex took a
// sixth of a game's zone, 2026-11-21's profile of xi-on-anything; the fields not set below are zeroed one by one,
// what GX may read of them as before)
static inline void gx_vertex_clear(WlGxDirectVertex *g, uint32_t texcoords) {
    uint32_t n;

    for (n = 0; n < 8u; n++) {
        if ((texcoords & (1u << n)) == 0) {
            g->texcoord[n][0] = 0.0f;
            g->texcoord[n][1] = 0.0f;
        }
        g->texcoord_q[n] = 0.0f;
    }
    g->normal[0] = g->normal[1] = g->normal[2] = 0.0f;
    g->matrix = 0;
    g->texmatrix = 0;
}

static void gx_vertex(WlD3d8Device *dev, const Emit *e, uint32_t ref, WlGxDirectVertex *g) {
    uint32_t n;

    gx_vertex_clear(g, e->texcoords & ((1u << D3D8_STAGES) - 1u));
    if (e->cpu) {
        const D3d8Vertex *v = &dev->verts[ref];

        if (e->perspective) {
            g->position[0] = v->x * v->w;
            g->position[1] = v->y * v->w;
            g->position[2] = -v->w;
        } else {
            g->position[0] = v->x;
            g->position[1] = v->y;
            g->position[2] = v->depth - 1.0f;
        }
        for (n = 0; n < 4u; n++) {
            g->color[0][n] = v->color[0][n];
            g->color[1][n] = v->color[1][n];
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (e->texcoords & (1u << n)) {
                g->texcoord[n][0] = v->tex[n][0];
                g->texcoord[n][1] = v->tex[n][1];
            }
        }
    } else {
        const float (*in)[4] = dev->inputs[ref];

        g->position[0] = in[D3D8_VSDE_POSITION][0];
        g->position[1] = in[D3D8_VSDE_POSITION][1];
        g->position[2] = in[D3D8_VSDE_POSITION][2];
        color_bytes(in[D3D8_VSDE_DIFFUSE], g->color[0]);
        // (fetchlive: colour 1 and the normal only where they are sent, the registers fetched only then: light.c
        // d3d8_ff_live)
        if (e->two) {
            color_bytes(in[D3D8_VSDE_SPECULAR], g->color[1]);
        } else {
            memset(g->color[1], 0, sizeof g->color[1]);
        }
        if (e->normal) {
            g->normal[0] = in[D3D8_VSDE_NORMAL][0]; // (sent when GX lights: light.c)
            g->normal[1] = in[D3D8_VSDE_NORMAL][1];
            g->normal[2] = in[D3D8_VSDE_NORMAL][2];
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (e->texcoords & (1u << n)) {
                d3d8_ff_texcoord(dev, n, e->decl, in, e->comb, g->texcoord[n]);
            }
        }
    }
}

// GX's vertices are made and sent EMIT_CHUNK at a time (a multiple of 2, 3 and 4: whole primitives of a list), so
// their scratch is bounded (128 bytes a vertex); a strip goes on from its last two vertices (an even count before:
// the windings kept), a line strip from its last one, a fan from its first and last ones
enum { EMIT_CHUNK = 768 };

static void emit(WlD3d8Device *dev, const Emit *e, const Prims *p) {
    bool fan = p->gx == WL_GX_DIRECT_TRIANGLE_FAN;
    uint32_t back = p->list ? 0u : p->gx == WL_GX_DIRECT_TRIANGLE_STRIP ? 2u : 1u, s = 0, cap;

    cap = p->n < EMIT_CHUNK ? p->n : EMIT_CHUNK;
    dev->gx = d3d8_grow(dev, dev->gx, &dev->gx_cap, cap, sizeof *dev->gx, false);
    if (dev->gx == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, cap);
        return;
    }
    for (;;) {
        uint32_t k = 0, take, i;

        if (fan && s > 0) {
            gx_vertex(dev, e, p->seq[0], &dev->gx[k++]);
        }
        take = cap - k;
        take = take > p->n - s ? p->n - s : take;
        for (i = 0; i < take; i++) {
            gx_vertex(dev, e, p->seq[s + i], &dev->gx[k++]);
        }
        wl_gx_direct_draw(p->gx, dev->gx, k);
        if (s + take >= p->n) {
            break;
        }
        s += take - back;
    }
}

// The distinct indices of a draw whose indices are spread far apart, in the order of their first use (*uniq: the
// scratch of GX's vertices, dev->gx, until emit; each plus `base`), and each reference's slot among them (refs, which
// may be the indices themselves: each read before its slot is written): an open-addressed hash of the indices. 0: no
// room (or too many references for a hash a draw), the draw fetched vertex by vertex.
static uint32_t distinct(WlD3d8Device *dev, const uint32_t *indices, uint32_t count, uint32_t *refs, uint32_t base,
                         const uint32_t **uniq) {
    uint32_t h = 64u, shift = 26u, n = 0, i, need, *key, *slot, *out;

    if (count > (1u << 20)) {
        return 0;
    }
    while (h < 2u * count) {
        h <<= 1;
        shift--;
    }
    need = (2u * h + count) * (uint32_t)sizeof(uint32_t) / (uint32_t)sizeof *dev->gx + 1u;
    dev->gx = d3d8_grow(dev, dev->gx, &dev->gx_cap, need, sizeof *dev->gx, false);
    if (dev->gx == NULL) {
        return 0;
    }
    key = (uint32_t *)(void *)dev->gx;
    slot = key + h; // (a slot + 1; 0 empty)
    out = slot + h;
    memset(slot, 0, h * sizeof *slot);
    for (i = 0; i < count; i++) {
        uint32_t x = indices[i], j = (x * 0x9E3779B1u) >> shift;

        while (slot[j] != 0 && key[j] != x) {
            j = (j + 1u) & (h - 1u);
        }
        if (slot[j] == 0) {
            key[j] = x;
            out[n++] = x + base;
            slot[j] = n;
        }
        refs[i] = slot[j] - 1u;
    }
    *uniq = out;
    return n;
}

// GX's vertices as the FIFO's words (wl_gx_direct_vertices_words) when the layout is the position, its colours and
// two-number texture coordinates: no lit normal (but vcolit's: COLOR0 lit with the vertex's colour as its material, the
// normal after the position, as a program's lit words), no colour from the register, nothing indexed, projected or
// generated
// (xi crowdlit, matwords: or COLOR0 lit by the material's colours, colour 0 the register's and not sent, the only
// colour: the position, the normal, the coordinates; wl_d3d8_set_matwords_old: not, as before)
static bool g_matwords_old;

void wl_d3d8_set_matwords_old(bool on) {
    if (on && !g_matwords_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws: GX-lit draws of the material's colours sent as structures (matwordsold)");
    }
    g_matwords_old = on;
}

static bool mat_words(const WlGxDirectLayout *l) {
    return !g_matwords_old && l->lit == 1u && l->lit_vertex == 0 && l->colors_register == 1u && l->colors == 1u;
}

static bool words_layout(const WlGxDirectLayout *l) {
    return (l->lit == 0 || (l->lit == 1u && l->lit_vertex == 1u) || mat_words(l)) &&
           (l->colors_register == 0 || mat_words(l)) && l->indexed == 0 &&
           l->texcoords_projected == 0 &&
           l->texcoord_s == 0 && l->texcoords_generated == 0 && l->colors <= 2u &&
           (l->texcoords & ~((1u << D3D8_STAGES) - 1u)) == 0;
}

static uint32_t f_word(float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    return u;
}

static uint32_t rgba_word(const uint8_t *c) {
    return (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
}

// vertex `ref` as gx_vertex makes it, in the layout's words: the position, the normal of a lit layout (vcolit: the
// transform unit's vertices alone), `colors` colours (0xRRGGBBAA), the texture coordinates sent (s, t)
// (inlined into each of emit_words' loops: `lit` a constant there, the unlit words' loop as before)
static inline __attribute__((always_inline)) void vertex_words(WlD3d8Device *dev, const Emit *e, uint32_t ref,
                                                               uint32_t colors, bool lit, uint32_t *w) {
    uint32_t k = 3, n;

    if (e->cpu) {
        const D3d8Vertex *v = &dev->verts[ref];

        if (e->perspective) {
            w[0] = f_word(v->x * v->w);
            w[1] = f_word(v->y * v->w);
            w[2] = f_word(-v->w);
        } else {
            w[0] = f_word(v->x);
            w[1] = f_word(v->y);
            w[2] = f_word(v->depth - 1.0f);
        }
        for (n = 0; n < colors; n++) {
            w[k++] = rgba_word(v->color[n]);
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (e->texcoords & (1u << n)) {
                w[k++] = f_word(v->tex[n][0]);
                w[k++] = f_word(v->tex[n][1]);
            }
        }
    } else {
        const float (*in)[4] = dev->inputs[ref];
        uint8_t c[4];

        w[0] = f_word(in[D3D8_VSDE_POSITION][0]);
        w[1] = f_word(in[D3D8_VSDE_POSITION][1]);
        w[2] = f_word(in[D3D8_VSDE_POSITION][2]);
        if (lit) {
            w[3] = f_word(in[D3D8_VSDE_NORMAL][0]); // (gx_vertex's normal: GX lights by it)
            w[4] = f_word(in[D3D8_VSDE_NORMAL][1]);
            w[5] = f_word(in[D3D8_VSDE_NORMAL][2]);
            k = 6;
        }
        for (n = 0; n < colors; n++) {
            color_bytes(in[n == 0 ? D3D8_VSDE_DIFFUSE : D3D8_VSDE_SPECULAR], c);
            w[k++] = rgba_word(c);
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (e->texcoords & (1u << n)) {
                float t[2] = {0.0f, 0.0f};

                d3d8_ff_texcoord(dev, n, e->decl, in, e->comb, t);
                w[k++] = f_word(t[0]);
                w[k++] = f_word(t[1]);
            }
        }
    }
}

static uint32_t words_need(uint32_t m, uint32_t count) {
    // (the scratch of the structures: a chunk's references, then the m vertices' words)
    uint64_t bytes = (uint64_t)EMIT_CHUNK * sizeof(const uint32_t *) + (uint64_t)m * count * sizeof(uint32_t);
    uint64_t need = bytes / sizeof(WlGxDirectVertex) + 1u;
    return need > UINT32_MAX ? UINT32_MAX : (uint32_t)need;
}

uint32_t *d3d8_words_room(WlD3d8Device *dev, uint32_t m, uint32_t count) {
    dev->gx = d3d8_grow(dev, dev->gx, &dev->gx_cap, words_need(m, count), sizeof *dev->gx, false);
    return dev->gx != NULL ? (uint32_t *)(void *)((const uint32_t **)(void *)dev->gx + EMIT_CHUNK) : NULL;
}

// The draw's m vertices made once each as words, then sent by reference in the primitives' order, in the chunks emit
// sends (the same primitives). false: the layout is not one of words (emit's structures then).
static void emit_refs(WlD3d8Device *dev, const Prims *p, const uint32_t *words, uint32_t count);
static bool emit_words(WlD3d8Device *dev, const Emit *e, Prims *p, const WlGxDirectLayout *layout, uint32_t m) {
    uint32_t count, i, n;
    uint32_t colors = layout->colors;
    uint32_t *words;

    if (!words_layout(layout)) {
        return false;
    }
    if (layout->colors_register & 1u) {
        colors = 0; // (matwords: colour 0 the material register's, not sent)
    }
    count = 3u + colors + (layout->lit != 0 ? 3u : 0u); // (vcolit, matwords: the normal)
    for (n = 0; n < D3D8_STAGES; n++) {
        count += (e->texcoords >> n & 1u) * 2u;
    }
    words = d3d8_words_room(dev, m, count);
    if (words == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, m);
        return true;
    }
    if (layout->lit != 0) {
        for (i = 0; i < m; i++) {
            vertex_words(dev, e, i, colors, true, words + (size_t)i * count); // (vcolit: the normal too)
        }
    } else {
        for (i = 0; i < m; i++) {
            vertex_words(dev, e, i, colors, false, words + (size_t)i * count);
        }
    }
    dev->dstats.emit_words++;
    dev->dstats.mat_words += layout->colors_register & 1u; // (matwords: counted once sent)
    dev->dstats.emit_vertices += m;
    emit_refs(dev, p, words, count);
    return true;
}

// the primitives p (references into the vertices' words, `count` words a vertex) sent in the chunks emit sends
static void emit_refs(WlD3d8Device *dev, const Prims *p, const uint32_t *words, uint32_t count) {
    bool fan = p->gx == WL_GX_DIRECT_TRIANGLE_FAN;
    uint32_t back = p->list ? 0u : p->gx == WL_GX_DIRECT_TRIANGLE_STRIP ? 2u : 1u, s = 0, i;
    uint32_t cap = p->n < EMIT_CHUNK ? p->n : EMIT_CHUNK;
    const uint32_t **at = (const uint32_t **)(void *)dev->gx;

    if (!g_drawoh2_old) {
        // (drawoh2: GX's writer reads each vertex's words at its reference, wl_gx_direct_vertices_refs: no list of
        // addresses written and read again; the same chunks)
        for (;;) {
            const uint32_t first = fan && s > 0 ? 1u : 0u;
            uint32_t take = cap - first;

            take = take > p->n - s ? p->n - s : take;
            wl_gx_direct_primitive_begin(p->gx, first + take);
            if (first != 0) {
                wl_gx_direct_vertices_refs(words, p->seq, p->base, 1, count);
            }
            wl_gx_direct_vertices_refs(words, p->seq + s, p->base, take, count);
            wl_gx_direct_primitive_end();
            if (s + take >= p->n) {
                return;
            }
            s += take - back;
        }
    }
    for (;;) {
        uint32_t k = 0, take;

        if (fan && s > 0) {
            at[k++] = words + (size_t)p->seq[0] * count;
        }
        take = cap - k;
        take = take > p->n - s ? p->n - s : take;
        {
            // (each reference times the vertex's bytes: one multiplication, no shift; two a turn)
            const uint8_t *base = (const uint8_t *)words;
            const uint32_t *seq = p->seq + s, bytes = count * (uint32_t)sizeof *words;
            const uint32_t **to = at + k;

            for (i = 0; i + 1u < take; i += 2u) {
                const uint32_t a = seq[i] * bytes, b = seq[i + 1u] * bytes;

                to[i] = (const uint32_t *)(const void *)(base + a);
                to[i + 1u] = (const uint32_t *)(const void *)(base + b);
            }
            if (i < take) {
                to[i] = (const uint32_t *)(const void *)(base + seq[i] * bytes);
            }
            k += take;
        }
        wl_gx_direct_primitive_begin(p->gx, k);
        wl_gx_direct_vertices_words(at, k, count);
        wl_gx_direct_primitive_end();
        if (s + take >= p->n) {
            break;
        }
        s += take - back;
    }
}

// ---- upwriter (xi W5-2): an UP draw's vertices written as GX's words straight from the caller's bytes -----------------
// A DrawPrimitiveUP of triangles in one of the two forms FFXI's interface, names and ground shadow draw (XYZRHW + DIFFUSE +
// TEX1, 28 bytes or more a vertex; XYZ + DIFFUSE + TEX1, 24, with no lighting) is not fetched into floats, made into the
// processor's vertices and ordered by a sequence of references: its words (the position, colour 0 as 0xRRGGBBAA, the
// stage's coordinates) are made from the guest's bytes in the arithmetic the old path takes, and sent by wl_gx_direct_*
// as emit_words sends them (the same chunks). d3d8_draw sets the state as ever: the program, the matrices, the raster
// state; the writer replaces the vertex stages alone, and only where the state's program is one it takes (up_state_ok);
// else d3d8_draw goes the old way at once (retry), the state sent again as it was.
static bool g_upw, g_upw_late_test;

void wl_d3d8_set_upwriter(bool on) {
    if (on && !g_upw) {
        WL_LOG_I(D3D8_TAG, "UP draws of the interface and the shadow written straight into GX's words (upwriter)");
    }
    g_upw = on;
}

bool wl_d3d8_get_upwriter(void) {
    return g_upw;
}

void wl_d3d8_set_upwriter_late_for_tests(bool on) {
    g_upw_late_test = on;
}

static float up_f(const uint8_t *p) {
    uint32_t u = wl_rd_le32(p);
    float f;

    memcpy(&f, &u, sizeof f);
    return f;
}

// 0: the writer takes the draw (*mem the vertices); a WL_D3D8_UPW_* reason it does not. Nothing of the device is changed.
// `rhw` is what d3d8_draw made of the vertex format.
static unsigned up_check(WlD3d8Device *dev, uint32_t prim, uint32_t count, const D3d8DrawSource *src, bool rhw,
                         uint32_t *n_out, const uint8_t **mem) {
    const uint32_t vsize = rhw ? 28u : 24u;
    uint32_t n, i;
    const uint8_t *q;

    n = prim == 5 ? count - count % 3u : prim == 6 && count >= 3u ? count : 0u;
    if (n == 0) {
        return WL_D3D8_UPW_PRIM;
    }
    if (dev->vs != NULL || dev->fvf != (rhw ? 0x144u : 0x142u) || src->up_stride < vsize ||
        dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0) {
        return WL_D3D8_UPW_FORMAT;
    }
    if (d3d8_fetch_old() || d3d8_draw_old() || d3d8_drawself_old() || dev->trace_draws != 0 || d3d8_fog_vertex(dev) ||
        (!rhw && dev->rs[WL_D3D8_RS_LIGHTING] != 0) || dev->tss[0][WL_D3D8_TSS_TEXCOORDINDEX] != 0 ||
        dev->tss[0][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS] != 0) {
        return WL_D3D8_UPW_STATE;
    }
    q = d3d8_guest(dev, src->up_va, (n - 1u) * src->up_stride + vsize);
    if (q == NULL) {
        return WL_D3D8_UPW_MEMORY;
    }
    if (rhw) {
        // (every w the same and in front of the eye: the screen-space draw d3d8_draw's fit calls flat, orthographic, nothing
        // behind to cull; any other the old path)
        float w0 = 0.0f;

        for (i = 0; i < n; i++) {
            const float r = up_f(q + (size_t)i * src->up_stride + 12);
            const float w = r != 0.0f && r == r ? 1.0f / r : 1.0f;

            if (!(w > 1e-6f) || (i != 0 && w != w0)) {
                return WL_D3D8_UPW_FLAT;
            }
            w0 = w;
        }
    }
    *n_out = n;
    *mem = q;
    return 0;
}

// whether the program the state made is one the writer's words are made for: one colour, stage 0's coordinates alone (or
// none), no sphere or volume, no depth remap
static bool up_state_ok(const D3d8Combine *c, const D3d8StencilDraw *sten) {
    return !g_upw_late_test && (c->texcoords & ~1u) == 0 && c->colors == 1u && c->x.sphere == 0 && c->x.volume == 0 &&
           !sten->remap;
}

// the vertices' words, in the chunks emit_words sends: s the first vertex of each chunk
static void up_emit(WlD3d8Device *dev, const Prims *p, const D3d8Combine *c, const uint8_t *mem, uint32_t stride,
                    bool rhw, float bias, const WlD3d8UpMap *map) {
    static uint32_t ident[EMIT_CHUNK]; // (the references of a chunk's vertices: its words in order)
    const uint32_t tex = c->texcoords & 1u, count = 4u + 2u * tex;
    const uint32_t cap = p->n < EMIT_CHUNK ? p->n : EMIT_CHUNK, back = p->list ? 0u : 2u;
    const float su = c->scale[0][0], sv = c->scale[0][1];
    uint32_t *words, s = 0, i;

    if (ident[1] == 0) {
        for (i = 0; i < EMIT_CHUNK; i++) {
            ident[i] = i;
        }
    }
    words = d3d8_words_room(dev, cap, count);
    if (words == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, p->n);
        return;
    }
    for (;;) {
        uint32_t take = cap > p->n - s ? p->n - s : cap, *w = words;

        for (i = 0; i < take; i++, w += count) {
            const uint8_t *q = mem + (size_t)(s + i) * stride;
            const uint32_t col = wl_rd_le32(q + 12 + (rhw ? 4u : 0u));
            float u = up_f(q + (rhw ? 20 : 16)), v = up_f(q + (rhw ? 24 : 20));

            if (rhw) {
                float x = up_f(q), y = up_f(q + 4), z = up_f(q + 8), depth;

                if (map != NULL) {
                    // (gfx_gx.c's copy: the game's viewport into the target's, z in the depth buffer's scale, a tall
                    // texture's half)
                    x = map->ox + (x - map->ux) * map->sx;
                    y = map->oy + (y - map->uy) * map->sy;
                    if (z >= 1.0f) {
                        z = 0.9999f;
                    }
                    z = z * 16777215.0f;
                    if (map->half >= 0) {
                        v = v * 2.0f - (float)map->half;
                    }
                }
                depth = z / dev->zscale;
                if (bias != 0.0f) {
                    depth -= bias;
                }
                w[0] = f_word(x + 0.53125f);
                w[1] = f_word(y + 0.53125f);
                w[2] = f_word(depth - 1.0f);
            } else {
                w[0] = wl_rd_le32(q);
                w[1] = wl_rd_le32(q + 4);
                w[2] = wl_rd_le32(q + 8);
            }
            w[3] = col << 8 | col >> 24; // (D3DCOLOR 0xAARRGGBB as 0xRRGGBBAA)
            if (tex != 0) {
                w[4] = f_word(u * su);
                w[5] = f_word(v * sv);
            }
        }
        wl_gx_direct_primitive_begin(p->gx, take);
        wl_gx_direct_vertices_refs(words, ident, 0, take, count);
        wl_gx_direct_primitive_end();
        if (s + take >= p->n) {
            break;
        }
        s += take - back;
    }
    dev->dstats.emit_words++;
    dev->dstats.emit_vertices += p->n;
    dev->dstats.upw_draws++;
    dev->dstats.upw_vertices += p->n;
    dev->dstats.upw_rhw += rhw ? 1u : 0u;
}

// ---- (xi nui, 2026-11-26) the interface drawn natively into GX (device.h WlD3d8NuiView ..; runtime/portable/gx_nui.c) -------
// d3d8_draw's steps for a screen-space strip the upwriter takes, in pieces the native way asks once each: the view a segment, the
// recipe a material, the texture a change of it, the words a quad. Nothing here is per draw but wl_d3d8_nui_quad, up_emit's
// arithmetic on one quad.
bool wl_d3d8_nui_view(WlD3d8Device *dev, WlD3d8NuiView *out) {
    D3d8StencilDraw sten;

    if (dev == NULL || !g_upw || g_upw_late_test || g_drawoh3_old || dev->in_begin || dev->skip_last != 0 ||
        dev->trace_draws != 0 || d3d8_fetch_old() || d3d8_draw_old() || d3d8_drawself_old()) {
        return false;
    }
    if (d3d8_pkt_is_open) {
        return false; // (the packet runtime's segment open: d3d8.c's entry closes it first, so not here; D3D8_PKT_GUARD's call is
                      // not made here, its inlining into the draws kept as it was)
    }
    d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first, as any draw does)
    d3d8_frame_open(dev);
    (void)d3d8_target_draw(dev); // (the surface drawn into takes the EFB: target.c)
    if (dev->gx_dirty) {
        wl_gx_direct_begin();
        dev->gx_dirty = false;
    }
    if (!d3d8_stencil_begin(dev, &sten)) {
        return false;
    }
    d3d8_stencil_raster(dev, &sten); // (the viewport put back where a remap moved it; the depth's own zmode below refused)
    if (sten.remap || sten.zset) {
        return false;
    }
    memset(out->proj, 0, sizeof out->proj);
    out->proj[0][0] = 2.0f / (float)dev->cfg.width;
    out->proj[0][3] = -1.0f;
    out->proj[1][1] = -2.0f / (float)dev->cfg.height;
    out->proj[1][3] = 1.0f;
    out->proj[2][2] = 1.0f;
    out->proj[3][3] = 1.0f;
    d3d8_view_of(dev, true, out->vp, out->sc);
    out->zscale = dev->zscale;
    out->bias = d3d8_depth_bias(dev);
    out->tg_reset = dev->tg_loaded;
    dev->tg_loaded = 0; // (the caller's layout puts them back to their coordinates, as d3d8_ff_words_layout would)
    d3d8_raster_fog_set(NULL); // (no fog for these: d3d8_raster_apply's fog_apply, the fog GX holds kept)
    dev->lit_half = false;
    return true;
}

unsigned wl_d3d8_nui_recipe(WlD3d8Device *dev, WlD3d8NuiRecipe *out) {
    D3d8Combine comb;

    if (dev->vs != NULL || dev->fvf != 0x144u || dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0) {
        return 1;
    }
    if (d3d8_fog_vertex(dev) || dev->tss[0][WL_D3D8_TSS_TEXCOORDINDEX] != 0 || dev->tss[0][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS] != 0) {
        return 2;
    }
    dev->lit_half = false;
    d3d8_combine_nui(dev, &comb, &out->bind, &out->bind_alpha);
    dev->tev_last = NULL; // (the program GX holds is no longer the device's last)
    if (comb.x.sphere != 0 || comb.x.volume != 0) {
        return 7;
    }
    if ((comb.texcoords & ~1u) != 0 || comb.colors != 1u) {
        return 4;
    }
    if (!d3d8_raster_of(dev, &out->r)) {
        return 5;
    }
    out->tev = comb.tev;
    out->colors = comb.colors, out->texcoords = comb.texcoords;
    out->scale[0] = comb.scale[0][0], out->scale[1] = comb.scale[0][1];
    {
        const D3d8Texture *t = comb.textures[0];

        out->tex_kind = t != NULL ? (uint8_t)(1u | (uint32_t)t->contents << 1 | (uint32_t)t->has_alpha_map << 3) : 0u;
    }
    return 0;
}

void *wl_d3d8_nui_texture(WlD3d8Device *dev, const WlD3d8Image *im, const uint32_t sampler[5], uint8_t *kind) {
    static const WlD3d8Tss tss[5] = {WL_D3D8_TSS_ADDRESSU, WL_D3D8_TSS_ADDRESSV, WL_D3D8_TSS_MAGFILTER, WL_D3D8_TSS_MINFILTER,
                                     WL_D3D8_TSS_MIPFILTER};
    D3d8Texture *t;
    unsigned i;

    *kind = 0;
    wl_d3d8_set_texture(dev, 0, im);
    for (i = 0; i < 5u; i++) {
        wl_d3d8_set_texture_stage_state(dev, 0, tss[i], sampler[i]);
    }
    if (im == NULL || im->data_va == 0) {
        return NULL;
    }
    t = d3d8_texture(dev, 0);
    if (t == NULL || t->linear || t->x.kind != D3D8_KIND_2D) {
        return NULL;
    }
    *kind = (uint8_t)(1u | (uint32_t)t->contents << 1 | (uint32_t)t->has_alpha_map << 3);
    return t;
}

void wl_d3d8_nui_bind(WlD3d8Device *dev, void *texture, uint8_t bind, uint8_t bind_alpha) {
    const D3d8Texture *t = (const D3d8Texture *)texture;

    // (combine's order: a stage's alpha map, then its colour map: ff_combine's state_bind calls)
    if (bind_alpha & 1u) {
        d3d8_texture_bind_alpha(dev, 0, 4, t);
    }
    if (bind & 1u) {
        d3d8_texture_bind(dev, 0, 0, t);
    }
}

void wl_d3d8_nui_quad(const uint8_t *mem, const WlD3d8UpMap *map, float zscale, float bias, uint32_t tex, float su, float sv) {
    static const uint32_t ident[4] = {0, 1, 2, 3};
    const uint32_t count = 4u + 2u * tex;
    uint32_t words[4 * 6], *w = words, i;

    for (i = 0; i < 4u; i++, w += count) {
        const uint8_t *q = mem + (size_t)i * 28u;
        const uint32_t col = wl_rd_le32(q + 16);
        float u = up_f(q + 20), v = up_f(q + 24);
        float x = up_f(q), y = up_f(q + 4), z = up_f(q + 8), depth;

        // (up_emit's arithmetic for a mapped pre-transformed vertex, its expressions as written there)
        x = map->ox + (x - map->ux) * map->sx;
        y = map->oy + (y - map->uy) * map->sy;
        if (z >= 1.0f) {
            z = 0.9999f;
        }
        z = z * 16777215.0f;
        if (map->half >= 0) {
            v = v * 2.0f - (float)map->half;
        }
        depth = z / zscale;
        if (bias != 0.0f) {
            depth -= bias;
        }
        w[0] = f_word(x + 0.53125f);
        w[1] = f_word(y + 0.53125f);
        w[2] = f_word(depth - 1.0f);
        w[3] = col << 8 | col >> 24;
        if (tex != 0) {
            w[4] = f_word(u * su);
            w[5] = f_word(v * sv);
        }
    }
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_TRIANGLE_STRIP, 4);
    wl_gx_direct_vertices_refs(words, ident, 0, 4, count);
    wl_gx_direct_primitive_end();
}

void wl_d3d8_nui_leave(WlD3d8Device *dev) {
    if (dev != NULL) {
        dev->tev_last = NULL; // (the program GX holds is the native way's)
    }
}

// the vertices a mapped draw's caller would have copied (wl_d3d8_draw_vertices_up_mapped) as the old path has them
// fetched: the same arithmetic on the floats
static void up_map_inputs(WlD3d8Device *dev, uint32_t m, const WlD3d8UpMap *map) {
    uint32_t i;

    for (i = 0; i < m; i++) {
        float *pos = dev->inputs[i][D3D8_VSDE_POSITION], *t = dev->inputs[i][D3D8_VSDE_TEXCOORD0];

        pos[0] = map->ox + (pos[0] - map->ux) * map->sx;
        pos[1] = map->oy + (pos[1] - map->uy) * map->sy;
        pos[2] = (pos[2] >= 1.0f ? 0.9999f : pos[2]) * 16777215.0f;
        if (map->half >= 0) {
            t[1] = t[1] * 2.0f - (float)map->half;
        }
    }
}

// The draw's vertices read by GX from a vertex buffer's arrays (vbcache.c) at the references' 16-bit indices, each
// sending the colours' `count` words (the same at every vertex): the primitives in the chunks emit_words sends.
// dynlit (device.h wl_d3d8_set_dynlit_old): with `from`, a GX-lit draw from the frame's arrays, its vertices' words
// gathered from the arrays at each vertex's index (wl_gx_direct_vertices_gather) in the same chunks.
static void emit_index(WlD3d8Device *dev, const Prims *p, const uint32_t *colors, uint32_t count,
                       const WlGxDirectGather *from, uint32_t from_count) {
    bool fan = p->gx == WL_GX_DIRECT_TRIANGLE_FAN;
    uint32_t back = p->list ? 0u : p->gx == WL_GX_DIRECT_TRIANGLE_STRIP ? 2u : 1u, s = 0;

    for (;;) {
        uint32_t first = fan && s > 0 ? 1u : 0u, take = EMIT_CHUNK - first;

        take = take > p->n - s ? p->n - s : take;
        wl_gx_direct_primitive_begin(p->gx, first + take);
        if (from != NULL) {
            if (first != 0) {
                wl_gx_direct_vertices_gather(p->seq, p->base, 1, from, from_count);
            }
            wl_gx_direct_vertices_gather(p->seq + s, p->base, take, from, from_count);
        } else {
            if (first != 0) {
                wl_gx_direct_vertices_index(p->seq, p->base, 1, colors, count);
            }
            wl_gx_direct_vertices_index(p->seq + s, p->base, take, colors, count);
        }
        wl_gx_direct_primitive_end();
        if (s + take >= p->n) {
            break;
        }
        s += take - back;
    }
    dev->dstats.vbc_refs += p->n;
}

// dynlit: the sources of a GX-lit draw's words from the frame's arrays `a` in the layout's order (the position, the
// normal, the colours the vertex sends, each coordinate: d3d8_vbcache_arrays' places), as `layout` will send them
// (its coordinates d3d8_program_layout's, dev->words.sent); `normal` the normal's alone. 0: not so made (a program's
// draw, a coordinate set or colour the arrays do not hold, projected coordinates, words the same at every vertex).
static bool g_dynlit_refuse; // (tests: d3d8_dynlit_refuse_for_tests)

void d3d8_dynlit_refuse_for_tests(bool on) {
    g_dynlit_refuse = on;
}

static uint32_t dynlit_sources(const WlD3d8Device *dev, const D3d8VbcArrays *a, const WlGxDirectLayout *layout,
                               uint32_t words_count, bool normal, WlGxDirectGather *g) {
    const D3d8ProgramWords *pw = &dev->words;
    const uint32_t stride = a->count;
    uint32_t k = 0, n;

    if (g_dynlit_refuse || words_count != 0 || pw->draw != dev->draw ||
        pw->sphere != 0 || pw->generated != 0 || layout->texcoords_projected != 0 || layout->matrix_index ||
        layout->lit == 0 || stride == 0) {
        return 0;
    }
    if (!normal) {
        if (a->cols[0] != NULL) {
            if (a->col_stride[0] % 4u != 0) {
                return 0;
            }
            g[k++] = (WlGxDirectGather){a->cols[0], a->col_stride[0] / 4u, 3u};
        } else {
            g[k++] = (WlGxDirectGather){a->words, stride, 3u};
        }
    }
    if (a->col_normal != NULL) {
        g[k++] = (WlGxDirectGather){a->col_normal, 3u, 3u};
    } else if (a->has & D3D8_VBC_HAS_NORMAL) {
        g[k++] = (WlGxDirectGather){a->words + a->at_normal, stride, 3u};
    } else {
        return 0;
    }
    if (normal) {
        return k;
    }
    for (n = 0; n < 2u; n++) {
        if (layout->colors <= n || (layout->colors_register & (1u << n))) {
            continue; // (none sent, or the register's)
        }
        if (!(a->has & (D3D8_VBC_HAS_COLOR0 << n))) {
            return 0;
        }
        g[k++] = a->col_color[n] != NULL ? (WlGxDirectGather){a->col_color[n], 1u, 1u}
                                         : (WlGxDirectGather){a->words + a->at_color[n], stride, 1u};
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        const unsigned r = D3D8_VSDE_TEXCOORD0 + (dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX] & 3u);

        if (!(pw->sent & (1u << n))) {
            continue;
        }
        if (k >= WL_GX_DIRECT_GATHER_MAX || (layout->texcoord_s & (1u << n))) {
            return 0;
        }
        if (!(a->has & (D3D8_VBC_HAS_TEX0 << n)) && r < D3D8_REGS && a->cols[r] != NULL) {
            if (a->col_stride[r] % 4u != 0) {
                return 0;
            }
            g[k++] = (WlGxDirectGather){a->cols[r], a->col_stride[r] / 4u, 2u};
        } else {
            g[k++] = (WlGxDirectGather){a->words + ((a->has & (D3D8_VBC_HAS_TEX0 << n)) ? a->at_tex[n] : a->at[r]),
                                        stride, 2u};
        }
    }
    return k;
}

// dlist: a draw whose indices were not read (dlist.c: unchanged since an array draw read them) has them read where its
// references are needed after all
// (drawoh3: their range known already, the indices alone read, four a turn)
static void index_copy(const uint8_t *in, uint32_t count, uint32_t *s) {
    uint32_t i;

    for (i = 0; i + 3u < count; i += 4u) {
        const uint32_t a = wl_rd_le16(in + 2u * i), b = wl_rd_le16(in + 2u * i + 2u);
        const uint32_t c = wl_rd_le16(in + 2u * i + 4u), e = wl_rd_le16(in + 2u * i + 6u);

        s[i] = a;
        s[i + 1u] = b;
        s[i + 2u] = c;
        s[i + 3u] = e;
    }
    for (; i < count; i++) {
        s[i] = wl_rd_le16(in + 2u * i);
    }
}

static void indices_now(D3d8DlHit *hit, const D3d8DrawSource *src, uint32_t count, uint32_t *s) {
    uint32_t l = 0, h = 0;

    if (hit->unread) {
        if (g_drawoh3_old) {
            index_read(src->idx16, count, s, &l, &h);
        } else {
            index_copy(src->idx16, count, s);
        }
        hit->unread = false;
    }
}

// the primitives and their vertices in all that emit_index sends for p (their chunks)
static void chunks_of(const Prims *p, uint32_t *primitives, uint32_t *vertices) {
    const bool fan = p->gx == WL_GX_DIRECT_TRIANGLE_FAN;
    const uint32_t back = p->list ? 0u : p->gx == WL_GX_DIRECT_TRIANGLE_STRIP ? 2u : 1u;
    uint32_t s = 0;

    *primitives = 0;
    *vertices = 0;
    for (;;) {
        const uint32_t first = fan && s > 0 ? 1u : 0u;
        uint32_t take = EMIT_CHUNK - first;

        take = take > p->n - s ? p->n - s : take;
        (*primitives)++;
        *vertices += first + take;
        if (s + take >= p->n) {
            return;
        }
        s += take - back;
    }
}

// dlist: a draw from the arrays (emit_index's) as a display list
// (dlist.c): its list of the same bytes called, else (its indices found unchanged) one recorded from the same chunks
// (gx_direct.h: into memory, nothing sent) and called. false: neither (the caller sends its primitives); a draw whose
// indices were read has them noted (its entry made, or its range noted again). dynclass's log: how it went in
// g_list_how (device.h wl_d3d8_set_dyn_dlog's letters)
static char g_list_how;
static bool emit_list(WlD3d8Device *dev, D3d8DlHit *hit, const D3d8DrawSource *src, uint32_t count, const Prims *p,
                      const uint32_t *words, uint32_t n) {
    const uint32_t version = 0u; // (a skinned program's arrays' version: none now, xi trim)
    const uint32_t refs = dev->dstats.vbc_refs;
    uint64_t shape;
    uint32_t primitives, vertices, bytes;
    WlGxDirectList list;
    void *room;
    bool made;

    if (!hit->keyed) {
        g_list_how = 'k';
        return false;
    }
    if (!hit->unread) {
        g_list_how = 'u';
        d3d8_dlist_noted(dev, hit);
        return false;
    }
    if (n > D3D8_DL_WORDS || (shape = wl_gx_direct_list_shape()) == 0) {
        g_list_how = 's';
        return false;
    }
    if (d3d8_dlist_call(dev, hit, shape, p->base, words, n, version)) {
        g_list_how = 'h';
        dev->dstats.vbc_refs += p->n;
        return true;
    }
    chunks_of(p, &primitives, &vertices);
    bytes = wl_gx_direct_list_room(shape, n, primitives, vertices);
    if ((room = d3d8_dlist_room(dev, hit, bytes)) == NULL) {
        g_list_how = 'm';
        return false;
    }
    indices_now(hit, src, count, p->seq); // (recorded from them)
    if (!wl_gx_direct_list_begin(room, bytes)) {
        (void)d3d8_dlist_made(dev, hit, room, NULL, 0, NULL, 0, 0);
        g_list_how = 'f';
        return false;
    }
    emit_index(dev, p, words, n, NULL, 0);
    made = wl_gx_direct_list_end(&list);
    if (!d3d8_dlist_made(dev, hit, room, made ? &list : NULL, p->base, words, n, version)) {
        // (not recorded, or not called: the draw's primitives sent as before, counted once)
        dev->dstats.vbc_refs = refs;
        g_list_how = 'f';
        return false;
    }
    g_list_how = 'r';
    return true;
}

// A draw's m vertices from lo (not spread) as one range into dev->inputs: a vertex buffer's converted inputs kept
// (fetchcache.c), else fetched (vertex.c); false when a range is not guest memory
static bool fetch_range(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, const D3d8DrawSource *src,
                        uint32_t live) {
    return (src->up_va == 0 && d3d8_fetchcache_draw(dev, decl, lo, m, live, dev->inputs)) ||
           d3d8_fetch_draw(dev, decl, lo, m, NULL, m, src->up_va, src->up_stride, live, dev->inputs);
}

// the registers a fixed-function draw reads (fetchlive: light.c d3d8_ff_live; c the combine once made, else NULL)
static uint32_t ff_live(const WlD3d8Device *dev, const D3d8Combine *c, bool rhw) {
    return d3d8_ff_live(dev, c, rhw, g_drawself_old || dev->trace_draws != 0); // (ff_stages' every stage and colour)
}

// A draw's m vertices from lo (not spread, not immediate mode) fetched for the fixed function (ffarrays; c its
// combine), as d3d8_draw's fetch: false (and reported) when one is not guest memory
static bool fetch_span(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, const D3d8DrawSource *src,
                       const D3d8Combine *c) {
    uint32_t live = ff_live(dev, c, false), i;

    if (!d3d8_draw_scratch(dev, m)) { // (scratch2: a draw the arrays did not give: its scratch had here; else had already)
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, m);
        return false;
    }
    if (fetch_range(dev, decl, lo, m, src, live)) {
        dev->dstats.fetch_ranged++;
        return true;
    }
    dev->dstats.fetch_each++;
    for (i = 0; i < m; i++) {
        if (!d3d8_fetch(dev, decl, lo + i, src->up_va, src->up_stride, dev->inputs[i])) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, lo + i);
            return false;
        }
    }
    return true;
}

// ---- the processor's vertices -----------------------------------------------------------------------

// the stages whose coordinates the processor's vertices are made with (bit n), and whether colour 1 is: those GX is
// sent (D3d8Combine's), every one under the switch d3d8drawselfold or a trace (d3d8_trace_draw shows them all)
static uint32_t ff_stages(const WlD3d8Device *dev, const D3d8Combine *c, bool *two) {
    bool all = g_drawself_old || dev->trace_draws != 0;

    *two = all || c->colors >= 2u;
    return all ? (1u << D3D8_STAGES) - 1u : c->texcoords & ((1u << D3D8_STAGES) - 1u);
}

// pre-transformed vertices (XYZRHW): x, y in pixels (the NV2A's border of 0.53125 added, as D3D's viewport
// offset does), z in the depth buffer's scale (0..D3DZ_MAX), RHW 1 / w
static void pretransformed(WlD3d8Device *dev, uint32_t m, const D3d8Decl *decl, const D3d8Combine *c) {
    uint32_t i, n;
    bool two;
    const uint32_t stages = ff_stages(dev, c, &two);

    for (i = 0; i < m; i++) {
        const float (*in)[4] = dev->inputs[i];
        D3d8Vertex *v = &dev->verts[i];
        float rhw = in[D3D8_VSDE_POSITION][3];

        v->x = in[D3D8_VSDE_POSITION][0] + 0.53125f;
        v->y = in[D3D8_VSDE_POSITION][1] + 0.53125f;
        v->depth = in[D3D8_VSDE_POSITION][2] / dev->zscale;
        v->w = rhw != 0.0f && rhw == rhw ? 1.0f / rhw : 1.0f;
        color_bytes(in[D3D8_VSDE_DIFFUSE], v->color[0]);
        if (two) {
            color_bytes(in[D3D8_VSDE_SPECULAR], v->color[1]);
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (stages >> n & 1u) {
                d3d8_ff_texcoord(dev, n, decl, in, c, v->tex[n]);
            }
        }
    }
}

// fixed-function XYZ vertices the processor transforms (a projection GX cannot take)
static void transformed(WlD3d8Device *dev, uint32_t m, const D3d8Decl *decl, const D3d8Combine *c, const float *mat) {
    float hw = (float)dev->vp.width * 0.5f, hh = (float)dev->vp.height * 0.5f;
    float ox = (float)dev->vp.x + hw + 0.53125f, oy = (float)dev->vp.y + hh + 0.53125f;
    uint32_t i, n;
    bool two;
    const uint32_t stages = ff_stages(dev, c, &two);

    for (i = 0; i < m; i++) {
        const float (*in)[4] = dev->inputs[i];
        const float *p = in[D3D8_VSDE_POSITION];
        D3d8Vertex *v = &dev->verts[i];
        float clip[4], iw;

        for (n = 0; n < 4; n++) {
            clip[n] = p[0] * mat[n] + p[1] * mat[4 + n] + p[2] * mat[8 + n] + mat[12 + n];
        }
        iw = clip[3] != 0.0f ? 1.0f / clip[3] : 0.0f;
        v->x = ox + clip[0] * iw * hw;
        v->y = oy - clip[1] * iw * hh;
        v->depth = dev->vp.min_z + (dev->vp.max_z - dev->vp.min_z) * clip[2] * iw;
        v->w = clip[3];
        color_bytes(in[D3D8_VSDE_DIFFUSE], v->color[0]);
        if (two) {
            color_bytes(in[D3D8_VSDE_SPECULAR], v->color[1]);
        }
        for (n = 0; n < D3D8_STAGES; n++) {
            if (stages >> n & 1u) {
                d3d8_ff_texcoord(dev, n, decl, in, c, v->tex[n]);
            }
        }
    }
}

// The depth a + b / w over the vertices in front of the eye: exact from the nearest and farthest (in 1 / w),
// held when every other vertex is within 2^-17 of it. false: every w the same (then the depth is affine on
// the screen: orthographic is exact) or no fit holds. *behind (when false is returned): whether a vertex has w <= 0
// (or not a number), which cull_behind drops (true always under the switch d3d8drawselfold).
static bool fit_of(const WlD3d8Device *dev, uint32_t m, float *a, float *b);

static bool fit(WlD3d8Device *dev, uint32_t m, float *a, float *b, bool *behind) {
    uint32_t i, first = m;
    float w0 = 0.0f;
    bool back = false;

    *behind = true;
    if (g_drawself_old) {
        return fit_of(dev, m, a, b);
    }
    // (every w in front the same, a screen-space draw's: no fit, seen without a division at each vertex; the first
    // that differs ends the look, the fit's then)
    for (i = 0; i < m; i++) {
        float w = dev->verts[i].w;

        back = back || !(w > 0.0f);
        if (w > 1e-6f) {
            if (first == m) {
                first = i;
                w0 = w;
            } else if (w != w0) {
                break;
            }
        }
    }
    if (i == m) {
        *behind = back;
        dev->dstats.self_ortho_flat++;
        return false;
    }
    if (fit_of(dev, m, a, b)) {
        return true;
    }
    for (; i < m && !back; i++) {
        back = !(dev->verts[i].w > 0.0f);
    }
    *behind = back;
    return false;
}

static bool fit_of(const WlD3d8Device *dev, uint32_t m, float *a, float *b) {
    uint32_t i, lo = m, hi = m;
    float ulo = 0.0f, uhi = 0.0f;
    double u0, u1, d0, d1, fb, fa;

    // (each vertex's 1 / w made once, the nearest's and the farthest's kept: the same choice to the bit as comparing
    // the two made again at each vertex)
    for (i = 0; i < m; i++) {
        float w = dev->verts[i].w, u;

        if (!(w > 1e-6f)) {
            continue;
        }
        u = 1.0f / w;
        if (lo == m || u < ulo) {
            lo = i;
            ulo = u;
        }
        if (hi == m || u > uhi) {
            hi = i;
            uhi = u;
        }
    }
    if (lo == m) {
        return false;
    }
    u0 = 1.0 / (double)dev->verts[lo].w;
    u1 = 1.0 / (double)dev->verts[hi].w;
    if (!(u1 - u0 > 1e-6 * u1)) {
        return false;
    }
    d0 = dev->verts[lo].depth;
    d1 = dev->verts[hi].depth;
    fb = (d1 - d0) / (u1 - u0);
    fa = d0 - fb * u0;
    for (i = 0; i < m; i++) {
        const D3d8Vertex *v = &dev->verts[i];

        if (v->w > 1e-6f && fabs(fa + fb / (double)v->w - (double)v->depth) > 1.0 / 131072.0) {
            return false;
        }
    }
    *a = (float)fa;
    *b = (float)fb;
    return true;
}

// (draw4) whether a vertex is in front of the eye: the comparison cull_behind makes, as 0 or 1 without a branch
static inline uint32_t in_front(const D3d8Vertex *verts, uint32_t ref) {
    return verts[ref].w > 0.0f ? 1u : 0u;
}

// drops the primitives with a vertex behind the eye (w <= 0: no perspective to clip it with)
static void cull_behind(WlD3d8Device *dev, Prims *p) {
    uint32_t i, k = 0, j;

    prims_relative(p);
    if (!d3d8_draw4_off && (p->size == 3u || p->size == 2u)) {
        // (draw4: a list's primitive of three or two looked at whole, its vertices' comparisons and'ed, not one
        // branch a vertex; each kept one written where it goes, the same sequence)
        const D3d8Vertex *v = dev->verts;
        uint32_t *s = p->seq, culled = 0;
        const uint32_t n = p->n;

        if (p->size == 3u) {
            for (i = 0; i + 3u <= n; i += 3u) {
                const uint32_t a = s[i], b = s[i + 1u], c = s[i + 2u];

                if ((in_front(v, a) & in_front(v, b) & in_front(v, c)) != 0) {
                    s[k] = a;
                    s[k + 1u] = b;
                    s[k + 2u] = c;
                    k += 3u;
                } else {
                    culled++;
                }
            }
        } else {
            for (i = 0; i + 2u <= n; i += 2u) {
                const uint32_t a = s[i], b = s[i + 1u];

                if ((in_front(v, a) & in_front(v, b)) != 0) {
                    s[k] = a;
                    s[k + 1u] = b;
                    k += 2u;
                } else {
                    culled++;
                }
            }
        }
        dev->dstats.culled += culled;
        p->n = k;
        return;
    }
    for (i = 0; i + p->size <= p->n; i += p->size) {
        bool ok = true;

        for (j = 0; j < p->size; j++) {
            ok = ok && dev->verts[p->seq[i + j]].w > 0.0f;
        }
        if (ok) {
            // (moved down once a primitive before was dropped)
            for (j = 0; k != i && j < p->size; j++) {
                p->seq[k + j] = p->seq[i + j];
            }
            k += p->size;
        } else {
            dev->dstats.culled++;
        }
    }
    p->n = k;
}

// ---- dynarms: the log of the draws from the frame's arrays (device.h wl_d3d8_set_dyn_log) ---------------------------
// A record a draw, three to a line (the console's log stream takes about 2 lines a frame on average so: 30 to 60 such
// draws a frame once in 30 frames, d3d8_dyn_log_frame), at most DYN_LOG_MAX a frame; the line begun with the device's
// frame, the GX frame, the arm and the first record's number in the frame. The frame's lines are held (g_dl_held) and
// written at its present (d3d8_dyn_log_end), so that no write to the log's card or stream lands among the logged frame's
// draws (one that would not fit, never with DYN_LOG_MAX's lines, writes those held first). Nothing is looked at while the
// log is off but the switch.
enum { DYN_LOG_MAX = 96, DYN_LOG_LINE = 3 };
static char g_dl_line[480];
static char g_dl_held[16384]; // (the frame's finished lines, each ended by its NUL)
static size_t g_dl_held_len;
static int g_dl_len;
static uint32_t g_dl_records, g_dl_in_line, g_dl_frame, g_prev_m;
static bool g_prev_dyn;

// the held lines written to the log
static void dyn_log_write_held(void) {
    size_t at = 0;

    while (at < g_dl_held_len) {
        WL_LOG_I(D3D8_TAG, "%s", g_dl_held + at);
        at += strlen(g_dl_held + at) + 1u;
    }
    g_dl_held_len = 0;
}

// the line finished: held for the present
static void dyn_log_emit(void) {
    if (g_dl_len > 0) {
        const size_t n = (size_t)g_dl_len + 1u;

        if (g_dl_held_len + n > sizeof g_dl_held) {
            dyn_log_write_held();
        }
        memcpy(g_dl_held + g_dl_held_len, g_dl_line, n);
        g_dl_held_len += n;
    }
    g_dl_len = 0;
    g_dl_in_line = 0;
}

void d3d8_dyn_log_end(WlD3d8Device *dev) {
    (void)dev;
    dyn_log_emit();
    dyn_log_write_held();
    if (g_dl_records > DYN_LOG_MAX) {
        WL_LOG_I(D3D8_TAG, "dynlog f%u: %u draws from the frame's arrays, %u not logged", (unsigned)g_dl_frame,
                 (unsigned)g_dl_records, (unsigned)(g_dl_records - DYN_LOG_MAX));
    }
    g_dl_records = 0;
}

// text added to the line at *n, cut short at its end rather than overrun (*n then the line's length)
static void dl_add(int *n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void dl_add(int *n, const char *fmt, ...) {
    const int room = (int)sizeof g_dl_line - 1;
    va_list ap;
    int k;

    if (*n < 0 || *n >= room) {
        *n = room;
        return;
    }
    va_start(ap, fmt);
    k = vsnprintf(g_dl_line + *n, (size_t)(room - *n) + 1u, fmt, ap);
    va_end(ap);
    *n = k < 0 ? *n : *n + k > room ? room : *n + k;
}

// the record of a draw from the frame's arrays: `loads` the layouts and lightings GX had loaded before its layout
static void dyn_log_draw(WlD3d8Device *dev, uint32_t m, const D3d8FfDraw *ff, const uint32_t loads[2], unsigned arm) {
    const WlGxDirectLighting *l = &ff->lighting;
    uint32_t now[2], h = 2166136261u;
    unsigned mask, k;
    const uint8_t *b = (const uint8_t *)l->normal_matrix;
    int n = g_dl_len;

    if (g_dl_records > 0 && g_dl_frame != dev->frame) {
        d3d8_dyn_log_end(dev); // (a frame whose present did not end it: a device's draws with no present between)
        n = 0;
    }
    g_dl_frame = dev->frame;
    if (g_dl_records++ >= DYN_LOG_MAX) {
        return;
    }
    wl_gx_direct_load_counts(&now[0], &now[1]);
    if (n == 0) {
        dl_add(&n, "dynlog f%u g%u arm%u #%u:", (unsigned)dev->frame, (unsigned)wl_gx_frame_index(), arm,
               (unsigned)(g_dl_records - 1u));
    }
    dl_add(&n, " m%u p%u%s l%u y%u", (unsigned)m, (unsigned)g_prev_m, g_prev_dyn ? "d" : "",
           now[1] != loads[1] ? 1u : 0u, now[0] != loads[0] ? 1u : 0u);
    if (!ff->gx_lit) {
        dl_add(&n, " u;");
    } else {
        for (k = 0; k < sizeof l->normal_matrix; k++) {
            h = (h ^ b[k]) * 16777619u;
        }
        mask = 1u | (l->shared[0] & 0xFu) | (unsigned)(l->extra[0] & 0xFu) << 4;
        if (ff->vtx_material) {
            dl_add(&n, " v");
        } else {
            dl_add(&n, " m%08x", (unsigned)ff->material);
        }
        dl_add(&n, " k%02x a%02x%02x%02x c", mask, l->ambient[0][0], l->ambient[0][1], l->ambient[0][2]);
        for (k = 0; k < 8u; k++) {
            const uint8_t *c = k < 4u ? l->color[k] : l->extra_color[k - 4u];

            if (mask & (1u << k)) {
                dl_add(&n, "%s%02x%02x%02x", (mask & ((1u << k) - 1u)) ? "," : "", c[0], c[1], c[2]);
            }
        }
        dl_add(&n, " n%08x%s;", (unsigned)h, l->clamped & 1u ? "" : "s");
    }
    g_dl_len = n;
    if (++g_dl_in_line >= DYN_LOG_LINE || g_dl_len > (int)sizeof g_dl_line - 161) {
        dyn_log_emit();
    }
}

// dynarms' PRESYNC (device.h): GX waited for before a draw from the frame's arrays writes any of its transform unit's
// state (its position matrix, projection and viewport, then its raster state, layout and lighting); whether it waited
static bool dyn_presync(bool dyn) {
    if (!dyn || !d3d8_dyn_arms_on() || wl_d3d8_dyn_arm() != WL_D3D8_DYN_ARM_PRESYNC) {
        return false;
    }
    wl_gx_direct_sync_now();
    return true;
}

// ---- dynclass: the focused log of the draws the frame's arrays may take (device.h wl_d3d8_set_dyn_dlog) ------------
// Each such draw of a logged frame (every one: no cap), up to DD_LINE records a line and the line never past DD_MAX
// characters (wl_log_write's message is 512 bytes: a record that would take it past starts the next line), the line
// begun with the device's frame, the GX frame, the frame's class (wl_d3d8_dyn_class) and its first record's number; the
// frame's lines held (g_dd_held) and written at its present (d3d8_dyn_dlog_end) with a count of the frame's records by
// how they went, so that no write to the log lands among the logged frame's draws (one that would not fit writes those
// held first). The held lines' DD_HELD bytes malloc'd while the log is on (d3d8_dyn_dlog_hold), none else: nothing is
// looked at while the log is off but the switch.
enum { DD_LINE = 2, DD_MAX = 480, DD_REC = 400, DD_HELD = 49152 }; // (held: ~25 KB a frame for 148 draws)
static char g_dd_line[DD_MAX + 1];
static char g_dd_rec[DD_REC + 1]; // (the record being made: a record of 4 bound stages ~340)
static char *g_dd_held;            // (the frame's finished lines, each ended by its NUL)
static size_t g_dd_held_len;
static int g_dd_len;
static uint32_t g_dd_records, g_dd_in_line, g_dd_frame, g_dd_vb, g_dd_ib, g_dd_pass, g_dd_how[3];

// what a record holds beyond the device's state
typedef struct DdDraw {
    uint32_t m, vb, ib, ib_base, word;
    char how, list, src; // (device.h's letters)
    bool lit, lit_now;   // (GX-lit as the class was decided; GX-lit as drawn: false after the processor's lights)
    const D3d8FfDraw *ff;
    const WlTevProgram *tev;
} DdDraw;

static void dd_write_held(void) {
    size_t at = 0;

    while (g_dd_held != NULL && at < g_dd_held_len) {
        WL_LOG_I(D3D8_TAG, "%s", g_dd_held + at);
        at += strlen(g_dd_held + at) + 1u;
    }
    g_dd_held_len = 0;
}

static void dd_emit(void) {
    if (g_dd_len > 0) {
        const size_t n = (size_t)g_dd_len + 1u;

        if (g_dd_held == NULL) {
            WL_LOG_I(D3D8_TAG, "%s", g_dd_line); // (not held: never while the log is on)
        } else {
            if (g_dd_held_len + n > DD_HELD) {
                dd_write_held();
            }
            memcpy(g_dd_held + g_dd_held_len, g_dd_line, n);
            g_dd_held_len += n;
        }
    }
    g_dd_len = 0;
    g_dd_in_line = 0;
}

bool d3d8_dyn_dlog_hold(bool on) {
    if (on && g_dd_held == NULL) {
        g_dd_held = malloc(DD_HELD);
        g_dd_held_len = 0;
    } else if (!on && g_dd_held != NULL) {
        d3d8_dyn_dlog_end(NULL);
        free(g_dd_held);
        g_dd_held = NULL;
        g_dd_held_len = 0;
    }
    return g_dd_held != NULL;
}

void d3d8_dyn_dlog_end(WlD3d8Device *dev) {
    (void)dev;
    dd_emit();
    dd_write_held();
    if (g_dd_records > 0) {
        WL_LOG_I(D3D8_TAG, "dyndlog f%u: %u draws (a %u, o %u, x %u)", (unsigned)g_dd_frame, (unsigned)g_dd_records,
                 (unsigned)g_dd_how[0], (unsigned)g_dd_how[1], (unsigned)g_dd_how[2]);
    }
    g_dd_records = 0;
}

// fmt's text added at buf[*n] (buf of room + 1 bytes), *n moved on; cut at room
static void dd_add(char *buf, int room, int *n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void dd_add(char *buf, int room, int *n, const char *fmt, ...) {
    va_list ap;
    int k;

    if (*n < 0 || *n >= room) {
        *n = room;
        return;
    }
    va_start(ap, fmt);
    k = vsnprintf(buf + *n, (size_t)(room - *n) + 1u, fmt, ap);
    va_end(ap);
    *n = k < 0 ? *n : *n + k > room ? room : *n + k;
}

static uint32_t dd_fnv(uint32_t h, const void *p, size_t bytes) {
    const uint8_t *b = (const uint8_t *)p;
    size_t i;

    for (i = 0; i < bytes; i++) {
        h = (h ^ b[i]) * 16777619u;
    }
    return h;
}

static void dyn_dlog_draw(WlD3d8Device *dev, const DdDraw *d) {
    const uint32_t *rs = dev->rs;
    uint32_t s, h = 2166136261u, stages = 0;
    int n = 0;

    if (g_dd_records > 0 && g_dd_frame != dev->frame) {
        d3d8_dyn_dlog_end(dev); // (a frame whose present did not end it)
    }
    if (g_dd_records == 0) {
        g_dd_vb = g_dd_ib = UINT32_MAX;
        g_dd_pass = 0;
        memset(g_dd_how, 0, sizeof g_dd_how);
    }
    g_dd_frame = dev->frame;
    g_dd_pass = g_dd_records > 0 && d->vb == g_dd_vb && d->ib == g_dd_ib ? g_dd_pass + 1u : 0u;
    g_dd_vb = d->vb;
    g_dd_ib = d->ib;
    dd_add(g_dd_rec, DD_REC, &n, " d%u %c%c m%u p%u vb%x ib%x+%u l%c c%c%08x", (unsigned)dev->stats.draws, d->lit ? 'L' : 'U', d->how,
           (unsigned)d->m, (unsigned)g_dd_pass, (unsigned)d->vb, (unsigned)d->ib, (unsigned)d->ib_base, d->list, d->src,
           (unsigned)d->word);
    if (d->lit && !d->lit_now) {
        dd_add(g_dd_rec, DD_REC, &n, " P"); // (GX-lit as decided, drawn with the processor's lights)
    }
    if (d->lit_now) {
        const uint8_t *a = d->ff->lighting.ambient[0];

        dd_add(g_dd_rec, DD_REC, &n, " a%02x%02x%02x%s", a[0], a[1], a[2], d->ff->half ? "h" : "");
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        if (dev->tex_bound[s]) {
            const WlD3d8Image *im = &dev->tex[s];

            dd_add(g_dd_rec, DD_REC, &n, " t%u:%x/%x", (unsigned)s, (unsigned)im->format, (unsigned)im->data_va);
            if (im->palette_va != 0) {
                dd_add(g_dd_rec, DD_REC, &n, "/p%x", (unsigned)im->palette_va);
            }
            if (s < 8u && dev->bind_memo[s].valid) {
                const D3d8BindMemo *bm = &dev->bind_memo[s];

                dd_add(g_dd_rec, DD_REC, &n, " g%u", (unsigned)bm->obj.format);
                if (bm->obj.format == WL_GX_TEX_C4 || bm->obj.format == WL_GX_TEX_C8) {
                    dd_add(g_dd_rec, DD_REC, &n, "@%u:%x%c", (unsigned)bm->tlut_slot, (unsigned)bm->tlut_key,
                           wl_gx_shadow_tlut_holds(bm->tlut_slot, bm->tlut_key) ? '+' : '-');
                }
            }
        }
    }
    if (d->tev != NULL) {
        stages = d->tev->stage_count <= WL_TEV_MAX_STAGES ? d->tev->stage_count : WL_TEV_MAX_STAGES;
        h = dd_fnv(h, &d->tev->stage_count, sizeof d->tev->stage_count);
        h = dd_fnv(h, d->tev->stages, stages * sizeof d->tev->stages[0]);
        h = dd_fnv(h, d->tev->swap, sizeof d->tev->swap);
        h = dd_fnv(h, d->tev->konst, sizeof d->tev->konst);
        h = dd_fnv(h, &d->tev->konst_mask, sizeof d->tev->konst_mask);
        h = dd_fnv(h, d->tev->preload, sizeof d->tev->preload);
        h = dd_fnv(h, &d->tev->preload_mask, sizeof d->tev->preload_mask);
    }
    dd_add(g_dd_rec, DD_REC, &n, " B%u:%x/%x/%x F%u A%u:%x/%x Z%u:%x/%u x%x/%x T%u:%08x;", (unsigned)rs[WL_D3D8_RS_ALPHABLENDENABLE],
           (unsigned)rs[WL_D3D8_RS_SRCBLEND], (unsigned)rs[WL_D3D8_RS_DESTBLEND], (unsigned)rs[WL_D3D8_RS_BLENDOP],
           (unsigned)rs[WL_D3D8_RS_FOGENABLE], (unsigned)rs[WL_D3D8_RS_ALPHATESTENABLE],
           (unsigned)rs[WL_D3D8_RS_ALPHAFUNC], (unsigned)rs[WL_D3D8_RS_ALPHAREF], (unsigned)rs[WL_D3D8_RS_ZENABLE],
           (unsigned)rs[WL_D3D8_RS_ZFUNC], (unsigned)rs[WL_D3D8_RS_ZWRITEENABLE],
           (unsigned)dev->tss[0][WL_D3D8_TSS_TEXCOORDINDEX], (unsigned)dev->tss[0][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS],
           (unsigned)stages, (unsigned)h);
    if (n >= DD_REC) {
        g_dd_rec[DD_REC - 1] = ';'; // (cut: still a record to the reader)
    }
    if (g_dd_len > 0 && g_dd_len + n > DD_MAX) {
        dd_emit(); // (the line full: this record the next's first)
    }
    if (g_dd_len == 0) {
        dd_add(g_dd_line, DD_MAX, &g_dd_len, "dyndlog f%u g%u k%u #%u:", (unsigned)dev->frame,
               (unsigned)wl_gx_frame_index(), wl_d3d8_dyn_class(), (unsigned)g_dd_records);
    }
    dd_add(g_dd_line, DD_MAX, &g_dd_len, "%s", g_dd_rec);
    g_dd_records++;
    g_dd_how[d->how == 'a' ? 0 : d->how == 'o' ? 1 : 2]++;
    if (++g_dd_in_line >= DD_LINE) {
        dd_emit();
    }
}

// a colour's floats (0..1) as the word 0xRRGGBBAA
static uint32_t dd_word(const float c[4]) {
    uint32_t w = 0, k;

    for (k = 0; k < 4u; k++) {
        const float v = c[k] * 255.0f + 0.5f;

        w = w << 8 | (v <= 0.0f ? 0u : v >= 255.0f ? 255u : (uint32_t)v);
    }
    return w;
}

// (xi crowdlit) GX's lights chosen for the arrays' entry's colours and positions' box (light.c d3d8_ff_known)
static bool ff_known_arrays(WlD3d8Device *dev, const D3d8Decl *decl, const D3d8VbcArrays *a, uint32_t m,
                            D3d8FfDraw *ff) {
    D3d8FfRange r;

    memcpy(r.c_lo, a->c0_lo, sizeof r.c_lo);
    memcpy(r.c_hi, a->c0_hi, sizeof r.c_hi);
    memcpy(r.p_lo, a->p_lo, sizeof r.p_lo);
    memcpy(r.p_hi, a->p_hi, sizeof r.p_hi);
    r.p_known = a->p_known;
    // (xi W7-1, pointvtx) the arrays' positions: three floats a vertex, the register's own column or the words' place
    {
        const uint32_t *col = a->cols[D3D8_VSDE_POSITION];

        r.vpos = NULL;
        r.vstep = 0;
        r.vcount = 0;
        if (a->p_known && m != 0 && (col != NULL ? a->col_stride[D3D8_VSDE_POSITION] >= 12u : a->count != 0)) {
            r.vpos = (const float *)(col != NULL ? col : a->words);
            r.vstep = col != NULL ? a->col_stride[D3D8_VSDE_POSITION] / (uint32_t)sizeof(float) : a->count;
            r.vcount = m;
        }
    }
    return d3d8_ff_known(dev, decl, &r, ff);
}

// ---- the draw ---------------------------------------------------------------------------------------

#include "draw_prelit.inc"

void d3d8_draw(WlD3d8Device *dev, uint32_t prim, uint32_t count, const uint32_t *indices, uint32_t start,
               const D3d8DrawSource *src) {
    D3D8_PKT_GUARD(dev);
    const D3d8Decl *decl = d3d8_decl_current(dev);
    bool rhw = dev->vs != NULL ? dev->vs->rhw : (dev->fvf & D3D8_FVF_POSITION_MASK) == D3D8_FVF_XYZRHW;
    const bool fetch_old = d3d8_fetch_old(); // (draw4: asked once)
    bool vfog = d3d8_fog_vertex(dev) && rhw;
    uint32_t lo = 0, hi = 0, m, i, *refs, l16 = 0, *s = NULL;
    float mat[16], alpha = 0.0f, beta = 0.0f, bias, fn = 0.0f, ff = 1.0f;
    bool xf = false, ortho = false, persp_fog = false, sparse = false, ranged = false, direct = false;
    bool sparse16 = false, slotted = false, cached = false, behind = true, ffv = false;
    bool dyn_log = false, presynced = false;
    bool transient = false; // (dyntrans: the frame's arrays' block given back after the draw)
    bool dd_seen = false, dd_out = false; // (dynclass: a draw the frame's arrays may take; fetched and sent instead)
    bool dd_lit = false;                  // (... GX-lit as its class was decided)
    unsigned arm = 0; // (dynarms: the GX frame's arm, for a draw from the frame's arrays)
    uint8_t xf_why = 0; // (xi crowdlit S0: why GX's lights cannot take the draw, d3d8_ff_begin)
    WlGxDirectGather gather[WL_GX_DIRECT_GATHER_MAX];
    uint32_t gathered = 0; // (dynlit: the GX-lit draw's sources, its words sent at each vertex; 0 none)
    uint32_t loads[2] = {0, 0};
    D3d8CachedDraw cd;
    D3d8VbcArrays vba;
    D3d8Combine comb;
    Prims p;
    Emit e;
    WlGxDirectLayout layout;
    float proj[4][4];
    D3d8StencilDraw sten;
    D3d8FfDraw ffd;
    D3d8DlHit dlh; // (dlist: the draw's indices kept, dlist.c)
    bool upw = false; // (upwriter: the vertices written as words from the guest's bytes, up_emit)
    uint32_t upw_n = 0;
    const uint8_t *upw_mem = NULL;
    uint32_t *prelit = NULL;

    if (g_drawoh3_old) {
        memset(&ffd, 0, sizeof ffd);
        memset(&dlh, 0, sizeof dlh);
    } else {
        // (drawoh3: what the draw reads of them when nothing sets them: d3d8_ff_begin and d3d8_dlist_indices clear
        // their own, the rest of a hit read only once it is keyed)
        ffd.gx_lit = false;
        dlh.entry = NULL;
        dlh.unread = false;
        dlh.keyed = false;
    }
    d3d8_batch_change(dev, src->imm == NULL); // (immediate mode's pending draws drawn first: batch.c)
    if (count == 0 || (dev->in_begin && src->imm == NULL)) {
        return;
    }
    if (dev->skip_last != 0 && (dev->frame == dev->trace_frame || (dev->skip_first & 0x80000000u) != 0) &&
        dev->stats.draws + 1u >= (dev->skip_first & 0x7FFFFFFFu) && dev->stats.draws + 1u <= dev->skip_last) {
        dev->stats.draws++; // (a diagnostic: wl_d3d8_trace_skip, the trace's numbering kept)
        return;
    }
    if (g_upw && src->up_va != 0 && indices == NULL && src->imm == NULL && src->idx16 == NULL && !src->merged) {
        const unsigned why = up_check(dev, prim, count, src, rhw, &upw_n, &upw_mem);

        upw = why == 0;
        if (!upw) {
            dev->dstats.upw_refused[why] += 1u;
        }
    }
    dev->draw++; // (the textures this draw takes are not given back for room until the next: memory.c)
upw_retry:
    // ---- the vertices the draw references, fetched once
    if (src->imm != NULL) {
        m = src->imm_n != 0 ? src->imm_n : count;
    } else if (src->idx16 != NULL) {
        // (16-bit indices, device.c: read once into the sequence the primitives take, their range found as they are
        // read; the base vertex added to the range only, the references being relative to its smallest)
        uint32_t h16 = 0;

        s = seq_room(dev, prims_room(prim, count));
        if (s == NULL) {
            return;
        }
        // (dlist: indices an array draw read and kept unchanged since are read only where their references are
        // needed: indices_now; dlist.c)
        if (g_drawoh2_old || !d3d8_dlist_indices(dev, src, prim, count, &l16, &h16, &dlh) ) {
            index_read(src->idx16, count, s, &l16, &h16);
            dlh.l16 = l16;
            dlh.h16 = h16;
        }
        lo = l16 + src->idx_base;
        hi = h16 + src->idx_base;
        m = h16 - l16 + 1u;
        direct = true;
        if (m > 2u * count + 256u) {
            // (spread far apart: each distinct one fetched once, the references their slots in place; as 32-bit
            // indices with the base vertex, as device.c made them before, only when fetched one at a time)
            direct = false;
            sparse16 = true;
            sparse = true;
            m = count;
        }
    } else if (indices != NULL) {
        lo = 0xFFFFFFFFu;
        for (i = 0; i < count; i++) {
            lo = indices[i] < lo ? indices[i] : lo;
            hi = indices[i] > hi ? indices[i] : hi;
        }
        m = hi - lo + 1u;
        if (m > 2u * count + 256u) {
            // (indices spread far apart: each reference fetched, a vertex used twice twice; the fetch of now takes
            // each distinct index once)
            sparse = true;
            m = count;
        }
    } else {
        m = count;
        lo = start;
    }
    // (ffarrays: a fixed-function draw whose vertices the arrays may give, GX's transform unit's, light.c: fetched once
    // that is known; a vertex program's draw was the other such, xi trim)
    ffv = !sparse && src->imm == NULL && src->up_va == 0 && !rhw && (direct || indices == NULL) &&
          m <= 65536u && dev->rs[WL_D3D8_RS_VERTEXBLEND] == 0 && !fetch_old && !d3d8_ffarrays_old() &&
          d3d8_vbcache_on(dev);
    // the draw's scratch: the references', and the inputs' and vertices' (256 + 56 bytes a vertex, from the arena's top);
    // (xi scratch2: a draw the arrays may give takes the inputs' and vertices' only where it is fetched after all,
    // fetch_span and vbcache.c's makes; d3d8scratchold: every draw here, as before)
    if (upw) {
        // (upwriter: no inputs, vertices or references; up_emit)
    } else if (!ffv || d3d8_scratch_old()) {
        if (!d3d8_draw_scratch(dev, m)) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, m);
            return;
        }
    } else {
        dev->dstats.scratch_deferred++;
    }
    if (!upw) {
        dev->refs = d3d8_grow(dev, dev->refs, &dev->refs_cap, count + 1u, sizeof *dev->refs, false);
        if (dev->refs == NULL) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, m);
            return;
        }
    }
    refs = dev->refs;
    if (!ffv) {
        indices_now(&dlh, src, count, s); // (dlist: not a draw from the arrays after all)
    }
    if (src->imm == NULL && !fetch_old && !ffv && !upw) {
        // each element's bytes a range, converted by a loop of its type; of the registers no element gives, those the
        // fixed function reads; spread indices each distinct one once (refs the slots)
        uint32_t live = ff_live(dev, NULL, rhw); // (fetchlive)

        if (!sparse) {
            ranged = fetch_range(dev, decl, lo, m, src, live);
        } else {
            const uint32_t *uniq = NULL;
            uint32_t n = sparse16 ? distinct(dev, s, count, s, src->idx_base, &uniq)
                                  : distinct(dev, indices, count, refs, 0, &uniq);

            ranged = n != 0 && d3d8_fetch_draw(dev, decl, lo, hi - lo + 1u, uniq, n, src->up_va, src->up_stride, live,
                                               dev->inputs);
            m = ranged ? n : m;
            if (sparse16 && n != 0 && !ranged) {
                // (each reference fetched after all: its index again from its slot)
                for (i = 0; i < count; i++) {
                    s[i] = uniq[s[i]] - src->idx_base;
                }
            }
        }
    }
    if (sparse16 && !ranged) {
        // (fetched one at a time: the 32-bit indices with the base vertex)
        dev->order = d3d8_grow(dev, dev->order, &dev->order_cap, count, sizeof *dev->order, false);
        if (dev->order == NULL) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, count);
            return;
        }
        for (i = 0; i < count; i++) {
            dev->order[i] = s[i] + src->idx_base;
        }
        indices = dev->order;
    }
    slotted = sparse16 && ranged;
    if (ffv || upw) {
        // (fetch_span's, when the draw's vertices are made after all; upwriter: up_emit's)
    } else if (ranged) {
        dev->dstats.fetch_ranged++;
    } else {
        dev->dstats.fetch_each++;
        for (i = 0; i < m && (const void *)src->imm != (const void *)dev->inputs; i++) { // (batch.c's: there already)
            if (src->imm != NULL) {
                memcpy(dev->inputs[i], src->imm[i], sizeof dev->inputs[i]);
            } else if (!d3d8_fetch(dev, decl, sparse ? indices[i] : lo + i, src->up_va, src->up_stride, dev->inputs[i])) {
                d3d8_unsupported(dev, D3D8_UNS_MEMORY, sparse ? indices[i] : lo + i);
                return;
            }
        }
    }
    if (!upw && src->map != NULL) {
        up_map_inputs(dev, m, src->map); // (the caller's copy's arithmetic, as wl_d3d8_draw_vertices_up_mapped asks)
    }
    // the references of the draw's vertices, in its order
    if (g_draw_old) {
        if (!(ranged && sparse)) {
            for (i = 0; i < count; i++) {
                refs[i] = indices != NULL && !sparse ? indices[i] - lo : i;
            }
        }
        if (!prims_make(dev, prim, refs, count, &p)) {
            return;
        }
    } else {
        // (written straight into the primitives' sequence: 16-bit indices there already)
        if (!prims_shape(dev, prim, count, &p)) {
            return;
        }
        if (upw) {
            // (upwriter: its vertices in their order, no references)
        } else if (direct) {
            dev->dstats.index_draws++;
            if (l16 != 0 && g_drawoh2_old) {
                index_relative(s, count, l16);
                dev->dstats.index_based++;
            } else if (l16 != 0) {
                p.base = l16; // (made relative only where the vertices' numbers are needed: prims_relative)
                dev->dstats.index_based++;
            }
        } else if (slotted) {
            dev->dstats.index_draws++; // (each reference its distinct index's slot, written in place)
        } else {
            s = seq_room(dev, prims_room(prim, count));
            if (s == NULL) {
                return;
            }
            if (ranged && sparse) {
                memcpy(s, refs, count * sizeof *s);
            } else if (indices != NULL && !sparse) {
                for (i = 0; i < count; i++) {
                    s[i] = indices[i] - lo;
                }
            } else {
                for (i = 0; i < count; i++) {
                    s[i] = i;
                }
            }
        }
        if (!upw) {
            prims_order(&p, prim, count, s);
        }
    }

    d3d8_frame_open(dev);
    (void)d3d8_target_draw(dev); // (the surface drawn into takes the EFB: target.c)
    if (dev->gx_dirty) {
        wl_gx_direct_begin();
        dev->gx_dirty = false;
    }
    if (!rhw && d3d8_fog_vertex(dev)) {
        d3d8_unsupported(dev, D3D8_UNS_TEXGEN, 0x10000u); // (fixed-function vertex fog: not drawn)
    }
    // (lightheadroom: the program made for GX's lights at half, its colour 0 doubled, where the last lit fixed-function
    // draw's were; light.c's choice below, the program made or found again when it is the other)
    dev->lit_half = !rhw && dev->rs[WL_D3D8_RS_LIGHTING] != 0 && dev->lit_half_last;
    if (!d3d8_combine(dev, vfog, &comb)) {
        return;
    }
    if (!d3d8_stencil_begin(dev, &sten)) {
        return; // (stencil.c: a test that fails everywhere)
    }
    if (upw && !up_state_ok(&comb, &sten)) {
        // (upwriter: a program the writer's words are not made for: the old way, the state set again as it will be)
        dev->dstats.upw_late++;
        upw = false;
        goto upw_retry;
    }
    bias = d3d8_depth_bias(dev);
    memset(&e, 0, sizeof e);
    e.decl = decl;
    e.comb = &comb;
    e.texcoords = comb.texcoords;
    if (g_drawoh3_old) {
        memset(proj, 0, sizeof proj);
    }

    if (!rhw) {
        composite(dev, mat);
        xf = depth_of_w(mat, &alpha, &beta, &ortho);
        if (upw && !xf) {
            dev->dstats.upw_late++; // (upwriter: the processor's transform: the old way)
            upw = false;
            goto upw_retry;
        }
        // (blending, lighting and the camera space of generated coordinates: light.c; ffarrays: first without the
        // vertices, which are not fetched yet, GX's lights or the processor's chosen)
        // (xi crowdlit S0: the reason GX's lights cannot take it, else 0)
        xf_why = !xf ? (uint8_t)WL_D3D8_FFWHY_NOTXF : comb.colors != 1u ? (uint8_t)WL_D3D8_FFWHY_COLORS : 0u;
        d3d8_ff_begin(dev, ffv || upw ? 0u : m, decl, xf_why, &ffd);
        if (ffv) {
            // ffarrays: nothing of the vertices the processor's (unlit, or GX's lights), read by GX from the vertex
            // buffer's arrays (vbcache.c), else fetched and lit by the processor as before
            bool cpu_lit = dev->rs[WL_D3D8_RS_LIGHTING] != 0 && !ffd.gx_lit, dyn = false;

            if (xf && !cpu_lit && d3d8_ff_cached(dev, &comb, decl, &ffd, &cd)) {
                dev->dstats.ffa_asked++;
                cached = d3d8_vbcache_find(dev, decl, lo, m, cd.regs, &cd.derived, &vba);
                if (cached && ffd.half_pending && !ff_known_arrays(dev, decl, &vba, m, &ffd)) {
                    // (lightheadroom: GX's lights at half not exact for the arrays' colours, a light past 1: the
                    // processor's, the arrays given up a while; xi crowdlit: or a point light GX cannot give for the
                    // arrays' box)
                    d3d8_vbcache_give_up(dev, &vba, m);
                    cached = false;
                    cpu_lit = true;
                }
                // (dynarrays: a buffer the watch found written, its vertices fetched and made into arrays for the
                // frame, vbcache.c d3d8_vbcache_dynamic; GX's lights at half chosen there for colour 0's range)
                dd_seen = !cached && !cpu_lit && vba.changing;
                dd_lit = ffd.gx_lit;
                dyn = dd_seen && !d3d8_dynarrays_old();
                if (dyn && !d3d8_dyn_class_takes(dd_lit)) {
                    dyn = false; // (dynclass: its class not taken: fetched and sent at each vertex, as dynarraysold)
                }
                dd_out = dd_seen && !dyn;
                dev->words.draw = cached || dyn ? dev->words.draw : 0u; // (not this draw's words after all)
            } else {
                dev->dstats.ffa_refused += xf ? 1u : 0u;
                dev->dstats.ffa_refused_lit += xf && cpu_lit ? 1u : 0u; // (the processor's lights: not asked of light.c)
            }
            if (dyn) {
                // (dynarrays: drawn as an array draw below, its indices read only where its references are needed; made
                // from the guest's bytes, or from the fetch)
                // (lightheadroom: not GX's lights for the colours, D3D8_DYN_CPU: the processor's, fetched and lit)
                const int made = d3d8_vbcache_dynamic(dev, decl, lo, m, cd.regs, &cd.derived, false, &ffd, &vba);

                cached = made == D3D8_DYN_MADE;
                dyn = made == D3D8_DYN_FETCH;
                cpu_lit = made == D3D8_DYN_CPU;
                dev->words.draw = cached || dyn ? dev->words.draw : 0u;
            }
            if (src->prelit_mode && cpu_lit && ffd.why == WL_D3D8_FFWHY_SRC_EMISSIVE && (prim == 5u || prim == 6u)) {
                prelit = prelit_words(dev, &e, m);
            }
            if (!cached && !(prelit && src->prelit_mode == 1u)) {
                if (!dyn) {
                    indices_now(&dlh, src, count, s);
                }
                if (!fetch_span(dev, decl, lo, m, src, &comb)) {
                    return;
                }
                if (dyn) {
                    const int made = d3d8_vbcache_dynamic(dev, decl, lo, m, cd.regs, &cd.derived, true, &ffd, &vba);

                    cached = made == D3D8_DYN_MADE;
                    cpu_lit = made == D3D8_DYN_CPU;
                    if (!cached) {
                        dev->words.draw = 0u;
                        indices_now(&dlh, src, count, s);
                    }
                }
                if (!cached && (cpu_lit || ffd.half_pending)) {
                    // (each vertex lit, as before; lightheadroom: at half or not for the colours fetched)
                    d3d8_ff_begin(dev, m, decl, xf_why, &ffd);
                }
            } else if (cached && !vba.changing) {
                dev->dstats.ffa_draws++; // (dynarrays: its own counts, vbcache.c)
                dev->dstats.ffa_vertices += m;
            }
        }
        if (dev->rs[WL_D3D8_RS_LIGHTING] != 0) {
            dev->lit_half_last = ffd.half;
        }
        if (ffd.half != dev->lit_half) {
            // (lightheadroom: the program for this draw's lights, its texture coordinates and colours the same: what
            // d3d8_ff_cached and the fetch read of it; made once the lights are chosen)
            dev->lit_half = ffd.half;
            dev->dstats.lh_again++;
            if (!d3d8_combine(dev, vfog, &comb)) {
                return;
            }
        }
    }
    if (xf) {
        // ---- GX's transform unit
        float pos[3][4], range = dev->vp.max_z - dev->vp.min_z;
        unsigned r, k;

        if (!g_drawoh3_old) {
            memset(proj, 0, sizeof proj); // (drawoh3: only where the projection is made here)
        }
        if (ortho) {
            float c = 1.0f / mat[15];

            for (r = 0; r < 3; r++) {
                for (k = 0; k < 4; k++) {
                    pos[r][k] = mat[4 * k + r] * c;
                }
            }
            proj[0][0] = 1.0f;
            proj[1][1] = 1.0f;
            proj[2][2] = range;
            proj[2][3] = dev->vp.min_z - 1.0f - bias;
            proj[3][3] = 1.0f;
        } else {
            for (k = 0; k < 4; k++) {
                pos[0][k] = mat[4 * k];
                pos[1][k] = mat[4 * k + 1];
                pos[2][k] = -mat[4 * k + 3];
            }
            proj[0][0] = 1.0f;
            proj[1][1] = 1.0f;
            proj[2][2] = 1.0f - dev->vp.min_z - range * alpha + bias;
            proj[2][3] = range * beta;
            proj[3][2] = -1.0f;
            planes(dev->vp.min_z + range * alpha, range * beta, &fn, &ff);
            persp_fog = true;
        }
        if (ffd.gx_lit && ffd.eye && !ortho) {
            // (xi crowdlit, pointlit: GX's eye space the camera's, z negated, for a point light's distance; the
            // projection GX's own, the same picture: light.c d3d8_ff_eye)
            d3d8_ff_eye(dev, pos, proj);
        }
        presynced = dyn_presync(cached && vba.changing);
        wl_gx_direct_position_matrix((const float (*)[4])pos);
        wl_gx_direct_projection((const float (*)[4])proj, ortho);
        d3d8_view_apply(dev, false);
        dev->dstats.xf_draws++;
    } else {
        // ---- the processor's
        float a = 0.0f, b = 0.0f, w = (float)dev->cfg.width, h = (float)dev->cfg.height;

        if (!g_drawoh3_old) {
            memset(proj, 0, sizeof proj); // (drawoh3: only where the projection is made here)
        }
        indices_now(&dlh, src, count, s); // (dlist: its own primitives, culled here)
        if (upw) {
            // (upwriter: a screen-space draw, every w the same and in front: up_check; its words from the bytes)
        } else if (rhw) {
            pretransformed(dev, m, decl, &comb);
            d3d8_stencil_depths(dev, &sten, m); // (the others' depths from the viewport stencil.c set)
        } else {
            transformed(dev, m, decl, &comb, mat);
        }
        e.cpu = true;
        if (upw) {
            e.perspective = false;
            behind = false;
            dev->dstats.self_ortho_flat++;
        } else {
            e.perspective = fit(dev, m, &a, &b, &behind);
        }
        if (src->merged && !d3d8_batch_whole(dev, m, e.perspective, &comb)) {
            return; // (batch.c draws the merged draws one at a time)
        }
        if (e.perspective) {
            proj[0][0] = 2.0f / w;
            proj[0][2] = 1.0f;
            proj[1][1] = -2.0f / h;
            proj[1][2] = -1.0f;
            proj[2][2] = 1.0f - (a - bias);
            proj[2][3] = b;
            proj[3][2] = -1.0f;
            planes(a, b, &fn, &ff);
            persp_fog = true;
            dev->dstats.perspective++;
        } else {
            for (i = 0; !upw && i < m && (bias != 0.0f || g_drawself_old); i++) {
                dev->verts[i].depth -= bias; // (less 0: the same depth)
            }
            proj[0][0] = 2.0f / w;
            proj[0][3] = -1.0f;
            proj[1][1] = -2.0f / h;
            proj[1][3] = 1.0f;
            proj[2][2] = 1.0f;
            proj[3][3] = 1.0f;
            dev->dstats.orthographic++;
            if (behind || g_drawself_old) {
                if (!prims_to_list(dev, &p)) {
                    return;
                }
                cull_behind(dev, &p);
            } else {
                dev->dstats.self_ortho_kept++; // (no vertex behind the eye: the strip or fan as it is, none culled)
            }
        }
        wl_gx_direct_position_matrix(NULL);
        wl_gx_direct_projection((const float (*)[4])proj, !e.perspective);
        d3d8_view_apply(dev, true);
        dev->dstats.cpu_draws++;
    }
    d3d8_raster_apply(dev, persp_fog, fn, ff);
    d3d8_stencil_raster(dev, &sten);
    memset(&layout, 0, sizeof layout);
    layout.colors = comb.colors;
    layout.texcoords = comb.texcoords;
    d3d8_ff_layout(&ffd, &layout);
    // (fetchlive: gx_vertex makes colour 1 and the normal of the fixed function's vertices where GX takes them)
    e.two = d3d8_fetchlive_old() || layout.colors >= 2u;
    e.normal = d3d8_fetchlive_old() || layout.lit != 0;
    if (cached) {
        // (v0 and the coordinates sent read from the arrays at each vertex's index)
        layout.indexed = (uint16_t)(1u << WL_GX_DIRECT_ARRAY_POSITION);
        for (i = 0; i < D3D8_STAGES; i++) {
            layout.indexed |= (dev->words.sent >> i & 1u) ? (uint16_t)(1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + i)) : 0u;
        }
        // (approxenv: the normal GX lights colour 0 from, and the colours made once, from the arrays too)
        // (spheremap: the normal GX's texgen makes a reflection's coordinate from)
        layout.indexed |= cd.derived.lit || cd.derived.spheremap ? (uint16_t)(1u << WL_GX_DIRECT_ARRAY_NORMAL) : 0u;
        for (i = 0; i < 2u; i++) {
            layout.indexed |= (cd.derived.colors >> i & 1u) ? (uint16_t)(1u << (WL_GX_DIRECT_ARRAY_COLOR0 + i)) : 0u;
        }
        if (vba.changing && cd.derived.lit && d3d8_dynlit() != D3D8_DYNLIT_OLD) {
            // (dynlit: a GX-lit draw from the frame's arrays sent as direct vertices, its words gathered from them;
            // dynlitnrm its normal alone. Console c36: read by index, wrong colours on the console alone)
            const bool nrm = d3d8_dynlit() == D3D8_DYNLIT_NORMAL;
            WlGxDirectLayout will = layout;

            will.texcoords = dev->words.sent; // (d3d8_program_layout's for a draw of the arrays)
            gathered = dynlit_sources(dev, &vba, &will, cd.count, nrm, gather);
            if (gathered != 0) {
                layout.indexed = nrm ? (uint16_t)(layout.indexed & ~(1u << WL_GX_DIRECT_ARRAY_NORMAL)) : (uint16_t)0u;
            }
        }
        if (vba.changing && vba.dyn_defer) {
            // (dyntrans: a block GX reads no word of given back after the draw; one it reads written back now, kept)
            transient = gathered != 0 && layout.indexed == 0;
            if (!transient) {
                d3d8_vbcache_dyn_commit(dev, &vba);
            }
        }
    }
    if (cached && vba.changing && (d3d8_dyn_arms_on() || d3d8_dyn_log_on())) {
        // (dynarms, device.h: RESEND the shadows forgotten before the draw's layout and lighting; PRESYNC GX waited for
        // before its matrices above (dyn_presync), here only if it was not; the log's loads counted from here)
        arm = d3d8_dyn_arms_on() ? wl_d3d8_dyn_arm() : 0u;
        dyn_log = d3d8_dyn_log_frame(dev->frame);
        if (arm == WL_D3D8_DYN_ARM_RESEND) {
            wl_gx_direct_forget_lighting(true);
        } else if (arm == WL_D3D8_DYN_ARM_PRESYNC && !presynced) {
            wl_gx_direct_sync_now();
        }
        if (dyn_log) {
            wl_gx_direct_load_counts(&loads[0], &loads[1]);
        }
    }
    d3d8_ff_words_layout(dev, &layout); // (wl_gx_direct_layout, the arrays' coordinates and texgen: light.c)
    if (upw && !words_layout(&layout)) {
        dev->dstats.upw_late++; // (upwriter: a layout that is not words': the old way)
        upw = false;
        goto upw_retry;
    }
    if (arm == WL_D3D8_DYN_ARM_LIGHTS0 && ffd.gx_lit) {
        // (dynarms' LIGHTS0: the lights' colours zeroed, the ambient and the material kept; the log shows what GX got)
        D3d8FfDraw dark = ffd;

        memset(dark.lighting.color, 0, sizeof dark.lighting.color);
        memset(dark.lighting.extra_color, 0, sizeof dark.lighting.extra_color);
        for (i = 0; i < 4u; i++) {
            dark.lighting.color[i][3] = ffd.lighting.color[i][3];
            dark.lighting.extra_color[i][3] = ffd.lighting.extra_color[i][3];
        }
        d3d8_ff_lighting(&dark);
        if (dyn_log) {
            dyn_log_draw(dev, m, &dark, loads, arm);
        }
    } else {
        d3d8_ff_lighting(&ffd);
        if (dyn_log) {
            dyn_log_draw(dev, m, &ffd, loads, arm);
        }
    }
    if (cached && vba.changing && !(cd.derived.colors & 1u)) {
        dev->dstats.dyn_reg_c0++; // (dyncolour: a draw from the frame's arrays whose colour 0 is not in them)
    }
    if (d3d8_dyn_probe()) {
        // (dyncolour's dyn_probe: GX's lights at half chosen before, from the real colours)
        const uint32_t keep = (wl_gx_frame_index() & 1u) ? 0x0000FFFFu : 0x00FF00FFu;

        if (ffd.gx_lit && ffd.vtx_material) {
            // (colour 0's material register, which GX ignores for the vertex's colour as the material: red, which the
            // marked words never hold, for a draw from the frame's arrays, white for the others; d3d8_ff_lighting sets
            // it again for a draw that reads it)
            wl_gx_direct_material(0, cached && vba.changing ? 0xFF0000FFu : 0xFFFFFFFFu);
        } else if (cached && vba.changing && !(cd.derived.colors & 1u)) {
            // (a draw from the frame's arrays whose colour 0 is not in them, marked as vbcache.c marks the words: GX-lit
            // by the material's colours, the register, its alpha kept (d3d8_ff_lighting sets it again at the next
            // draw that reads it); unlit, the word sent at each vertex, only the display list's key changed)
            if (ffd.gx_lit) {
                wl_gx_direct_material(0, ffd.material & keep);
            } else if (cd.count > 0) {
                cd.colors[0] &= keep;
            }
        }
    }
    d3d8_volume_bind(dev, &comb, e.cpu, m, decl);
    if (!cached) {
        indices_now(&dlh, src, count, s); // (dlist: the draw's primitives made from its references)
    }
    if (arm == WL_D3D8_DYN_ARM_XFFLUSH) {
        wl_gx_direct_flush_after(); // (dynarms' XFFLUSH: the strip after the draw's state, before its primitive)
    }
    if (cached) {
        // (dyncolour: dyn_nolist, a draw from the frame's arrays its indices sent, no list; dynclass: its NOLIST too)
        const bool nolist =
            vba.changing && (d3d8_dyn_nolist() || (wl_d3d8_dyn_class() & WL_D3D8_DYN_CLASS_NOLIST) != 0);

        if (gathered != 0) {
            // (dynlit: no display list; GX reads no array but dynlitnrm's position and coordinates)
            if (layout.indexed != 0) {
                d3d8_vbcache_arrays(dev, &vba);
            }
            g_list_how = 'g';
            indices_now(&dlh, src, count, s);
            emit_index(dev, &p, NULL, 0, gather, gathered);
            dev->dstats.dyn_lit_gathered++;
        } else {
            d3d8_vbcache_arrays(dev, &vba);
            g_list_how = 'n';
            if (nolist || !emit_list(dev, &dlh, src, count, &p, cd.colors, cd.count)) {
                indices_now(&dlh, src, count, s);
                emit_index(dev, &p, cd.colors, cd.count, NULL, 0);
            }
        }
    } else if (prelit) {
        prelit_emit(dev, &e, &p, m, prelit, src->prelit_mode == 2u);
    } else if (upw) {
        up_emit(dev, &p, &comb, upw_mem, src->up_stride, rhw, bias, src->map);
    } else if (fetch_old || !emit_words(dev, &e, &p, &layout, m)) {
        dev->dstats.emit_structs++;
        prims_relative(&p);
        emit(dev, &e, &p);
    }
    if (__builtin_expect(dd_seen, 0) && d3d8_dyn_dlog_on() && d3d8_dyn_dlog_frame(dev->frame)) {
        // (dynclass's log: this draw of the frame's arrays, or fetched and sent instead)
        const bool arrays = cached && vba.changing;
        DdDraw d;

        d.m = m;
        d.vb = dev->stream[0].va;
        d.ib = src->idx_va;
        d.ib_base = src->idx_base;
        d.how = arrays ? 'a' : dd_out ? 'o' : 'x';
        d.list = arrays ? g_list_how : '-';
        d.lit = dd_lit;
        d.lit_now = ffd.gx_lit;
        d.ff = &ffd;
        d.tev = comb.program;
        d.word = 0;
        if (arrays && (cd.derived.colors & 1u)) {
            d.src = 'a';
            d.word = vba.col_color[0] != NULL               ? vba.col_color[0][0]
                     : (vba.has & D3D8_VBC_HAS_COLOR0) != 0 ? vba.words[vba.at_color[0]]
                                                            : 0u;
        } else if (arrays && cd.count > 0) {
            d.src = 'w';
            d.word = cd.colors[0];
        } else if (!arrays && !(ffd.gx_lit && !ffd.vtx_material) && (decl->regs >> D3D8_VSDE_DIFFUSE & 1u) &&
                   dev->inputs != NULL) {
            d.src = 'v';
            d.word = dd_word(dev->inputs[0][D3D8_VSDE_DIFFUSE]);
        } else {
            d.src = 'r';
            d.word = ffd.gx_lit ? ffd.material : 0u;
        }
        dyn_dlog_draw(dev, &d);
    }
    if (transient) {
        d3d8_vbcache_dyn_back(dev, &vba); // (dyntrans: its words in the FIFO, the block the ring's again)
    }
    dev->stats.draws++;
    dev->stats.vertices += count;
    g_prev_m = m; // (dynarms' log: the draw before's)
    g_prev_dyn = cached && vba.changing;
    if (dev->trace_draws != 0 && dev->frame >= dev->trace_frame) {
        d3d8_trace_draw(dev, prim, count, m, rhw, !e.cpu);
    }
}

void d3d8_trace_draw(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t m, bool rhw, bool xf) {
    char line[900];
    int n;
    uint32_t s;

    dev->trace_draws--;
    // (the line's "ps" field: a pixel shader on, never since the trim; kept for the readers of these lines)
    n = snprintf(line, sizeof line, "draw %u.%u: prim %u count %u verts %u %s ps %d into %08x", (unsigned)dev->frame,
                 (unsigned)dev->stats.draws, (unsigned)prim, (unsigned)count, (unsigned)m,
                 rhw ? "rhw" : xf ? "xf" : "ff-cpu", 0,
                 dev->x.current > 0 ? (unsigned)dev->x.targets[dev->x.current - 1].data_va : 0u);
    n += snprintf(line + n, sizeof line - (size_t)n, " fog %u/%u blend %u:%u/%u", (unsigned)dev->rs[WL_D3D8_RS_FOGENABLE],
                  (unsigned)dev->rs[WL_D3D8_RS_FOGTABLEMODE], (unsigned)dev->rs[WL_D3D8_RS_ALPHABLENDENABLE],
                  (unsigned)dev->rs[WL_D3D8_RS_SRCBLEND], (unsigned)dev->rs[WL_D3D8_RS_DESTBLEND]);
    // (game-doa3c: the vertex format, blending and the states that can hide a draw)
    n += snprintf(line + n, sizeof line - (size_t)n, " fvf %x vb %u lit %u cull %u cw %x sf %x/%x/%x/%x/%x w %.1f %.1f %.1f",
                  (unsigned)(dev->vs != NULL ? 0xFFFFFFFFu : dev->fvf), (unsigned)dev->rs[WL_D3D8_RS_VERTEXBLEND],
                  (unsigned)dev->rs[WL_D3D8_RS_LIGHTING], (unsigned)dev->rs[WL_D3D8_RS_CULLMODE],
                  (unsigned)dev->rs[WL_D3D8_RS_COLORWRITEENABLE], (unsigned)dev->rs[WL_D3D8_RS_STENCILFUNC],
                  (unsigned)dev->rs[WL_D3D8_RS_STENCILREF], (unsigned)dev->rs[WL_D3D8_RS_STENCILMASK],
                  (unsigned)dev->rs[WL_D3D8_RS_STENCILWRITEMASK], (unsigned)dev->rs[WL_D3D8_RS_STENCILPASS],
                  (double)dev->transform[6][12], (double)dev->transform[6][13], (double)dev->transform[6][14]);
    n += snprintf(line + n, sizeof line - (size_t)n, " z %u:%x/%u at %u:%x/%x st %u",
                  (unsigned)dev->rs[WL_D3D8_RS_ZENABLE], (unsigned)dev->rs[WL_D3D8_RS_ZFUNC],
                  (unsigned)dev->rs[WL_D3D8_RS_ZWRITEENABLE], (unsigned)dev->rs[WL_D3D8_RS_ALPHATESTENABLE],
                  (unsigned)dev->rs[WL_D3D8_RS_ALPHAFUNC], (unsigned)dev->rs[WL_D3D8_RS_ALPHAREF],
                  (unsigned)dev->rs[WL_D3D8_RS_STENCILENABLE]);
    for (s = 0; s < D3D8_STAGES && n > 0 && (size_t)n < sizeof line; s++) {
        if (dev->tex_bound[s]) {
            n += snprintf(line + n, sizeof line - (size_t)n, " t%u %08x/%08x", (unsigned)s,
                          (unsigned)dev->tex[s].format, (unsigned)dev->tex[s].data_va);
        }
    }
    if (n > 0 && (size_t)n < sizeof line) {
        // (the fixed-function stages: colour op/arg1/arg2, alpha op/arg1/arg2, coordinate index; lighting, factor)
        n += snprintf(line + n, sizeof line - (size_t)n, " lit %u tf %08x fvf %x/%u", (unsigned)dev->rs[WL_D3D8_RS_LIGHTING],
                      (unsigned)dev->rs[WL_D3D8_RS_TEXTUREFACTOR], (unsigned)dev->fvf, (unsigned)dev->stream[0].stride);
        if (dev->rs[WL_D3D8_RS_LIGHTING] != 0 && n > 0 && (size_t)n < sizeof line) {
            // (the lighting's inputs: lights on, the ambient, colour vertex and the diffuse's source, the material)
            const WlD3d8Material *mt = &dev->material;

            n += snprintf(line + n, sizeof line - (size_t)n,
                          " [lights %02x amb %08x cv %u dms %u ams %u; md %.2f %.2f %.2f ma %.2f %.2f %.2f me %.2f %.2f %.2f]",
                          (unsigned)dev->lights_on, (unsigned)dev->rs[WL_D3D8_RS_AMBIENT],
                          (unsigned)dev->rs[WL_D3D8_RS_COLORVERTEX], (unsigned)dev->rs[WL_D3D8_RS_DIFFUSEMATERIALSOURCE],
                          (unsigned)dev->rs[WL_D3D8_RS_AMBIENTMATERIALSOURCE], (double)mt->diffuse[0],
                          (double)mt->diffuse[1], (double)mt->diffuse[2], (double)mt->ambient[0], (double)mt->ambient[1],
                          (double)mt->ambient[2], (double)mt->emissive[0], (double)mt->emissive[1],
                          (double)mt->emissive[2]);
        }
        for (s = 0; s < D3D8_STAGES && n > 0 && (size_t)n < sizeof line; s++) {
            const uint32_t *t = dev->tss[s];
            if (t[WL_D3D8_TSS_COLOROP] <= 1u) {
                break;
            }
            n += snprintf(line + n, sizeof line - (size_t)n, " s%u %u:%x,%x/%u:%x,%x c%x", (unsigned)s,
                          (unsigned)t[WL_D3D8_TSS_COLOROP], (unsigned)t[WL_D3D8_TSS_COLORARG1],
                          (unsigned)t[WL_D3D8_TSS_COLORARG2], (unsigned)t[WL_D3D8_TSS_ALPHAOP],
                          (unsigned)t[WL_D3D8_TSS_ALPHAARG1], (unsigned)t[WL_D3D8_TSS_ALPHAARG2],
                          (unsigned)t[WL_D3D8_TSS_TEXCOORDINDEX]);
        }
    }
    // (not of the arrays' words: dev->verts has no colours then)
    if (n > 0 && (size_t)n < sizeof line && !xf && m > 0 && dev->words.draw != dev->draw) {
        const D3d8Vertex *v = &dev->verts[0];

        snprintf(line + n, sizeof line - (size_t)n,
                 " | v0 %.1f %.1f d %.4f w %.3f c %02x%02x%02x%02x %02x%02x%02x%02x t %.3f %.3f, %.3f %.3f, %.3f %.3f, %.3f %.3f",
                 (double)v->x, (double)v->y, (double)v->depth, (double)v->w, v->color[0][0], v->color[0][1],
                 v->color[0][2], v->color[0][3], v->color[1][0], v->color[1][1], v->color[1][2], v->color[1][3],
                 (double)v->tex[0][0], (double)v->tex[0][1], (double)v->tex[1][0], (double)v->tex[1][1],
                 (double)v->tex[2][0], (double)v->tex[2][1], (double)v->tex[3][0], (double)v->tex[3][1]);
    }
    WL_LOG_I(D3D8_TAG, "%s", line);
}

// ---- (xi crowdtex, 2026-11-24) a draw's whole state sent again (device.h wl_d3d8_forget_draw_state) -------------------
// The PS2 wrote a character group's texture, test and blend registers and its lights into every group packet
// (MakeGroupPacket); here the shadows that let a draw skip what GX is thought to hold are forgotten instead: the
// lighting's, the materials' and the layout's (gx_direct.h, the coordinates' generators with the layout), the matrices'
// (gx_direct.h), the TEV's, the raster setters' and the texture maps' (wl_gx_invalidate_shadow: gx_shadow.h's generation
// moved on, no kept program held; the maps' generations moved on, the device's binds memo not held), the TLUT slots',
// and the device's last applied program. With `caches`, GX's texture and vertex caches emptied besides.
void wl_d3d8_forget_draw_state(WlD3d8Device *dev, bool caches) {
    if (dev == NULL) {
        return;
    }
    d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first, with the state they were given)
    wl_gx_direct_forget_lighting(true);
    wl_gx_direct_forget_matrices();
    wl_gx_invalidate_shadow();
    wl_gx_shadow_tlut_forget(WL_GX_SHADOW_TLUT_SLOTS);
    if (caches) {
        wl_gx_direct_texture_invalidate();
        wl_gx_direct_arrays_changed();
    }
    dev->tev_last = NULL;
    dev->dstats.state_forgets++;
}

// ---- (xi gxchars, 2026-11-23) the external draw (device.h wl_d3d8_external_begin) --------------------------------------
// d3d8_draw's state half for a draw whose vertices are the caller's arrays (an ffarrays draw whose arrays are given):
// its steps in its order, the vertices neither fetched nor lit by the processor, nor their indices read. Written for the
// port (docs/wii.md "Characters on GX, PS2-style"): FFXI's characters skinned natively from a cache of their own.

static struct {
    bool open;
    bool drew;                     // (something sent or called since begin: end counts a draw only then)
    bool gather;                   // (lit and asked to: dynlit's gathered vertices, no display list)
    uint32_t colors[D3D8_DL_WORDS]; // the words every vertex sends (an unlit draw's colours: d3d8_ff_cached's)
    uint32_t ncolors;
    WlGxDirectGather from[WL_GX_DIRECT_GATHER_MAX];
    uint32_t nfrom;
    // (xi gxzone) direct: the layout's every item sent at each vertex, from the caller's arrays at the record or send:
    // the words a vertex sends, whether the normal (lit) and colour 0 (the vertex's) are among them, the stages whose
    // coordinates (set 0's two) follow
    bool direct, d_normal, d_color;
    uint8_t d_stages;
    uint32_t d_words;
    bool lit;      // (stage B: wl_d3d8_external_arrays) the draw begun lit: its normal read
    uint32_t sent; // the stages whose coordinates it reads (dev->words.sent at its begin)
    bool raw;      // (xi W5-1, c217) a Z4 run that called a raw list: its close's check owed until the end
    // (xi palskin) a palette draw begun (WlD3d8External.palette): its vertex's shape (wl_d3d8_external_palette_shape),
    // the position and normal matrices it loaded (wl_d3d8_external_matrices); its end forgets the matrices' beliefs
    bool palette;
    int8_t pal_shape;
    uint8_t pal_mats; // (xi P3 step 3) the channels whose colour words begin made their registers (an unlit palette draw's)
    float pos[3][4], nrm[3][3];
} g_ext;

const char *wl_d3d8_ext_why_name(unsigned why) {
    static const char *const names[WL_D3D8_EXT_WHY_COUNT] = {"ok",    "nothing", "shape",  "combine", "notxf",
                                                             "light", "coords",  "colors", "palette"};

    return why < (unsigned)WL_D3D8_EXT_WHY_COUNT ? names[why] : "?";
}

static bool ext_refuse(WlD3d8Device *dev, unsigned w, unsigned *why) {
    d3d8_z4_cap = false; // (xi zone Z4: a capture of a draw begin did not take)
    if (why != NULL) {
        *why = w;
    }
    if (w < WL_D3D8_EXT_WHY_COUNT) {
        dev->dstats.ext_refused[w]++;
    }
    return false;
}

// ---- (xi zone Z3, 2026-11-24) the run of draws that differ in their world alone (device.h wl_d3d8_external_again) ----
// Written for the port (docs/wii.md "The zone's run: Z3"): the PS2 built a model group's VU1 packet once and had the DMA
// CALL it for each instance with only its matrix changed (SCUS_972.66 ohno/ko_bg.cpp DrawBGModel's KO_AllocInfo). Here
// the begin below is that packet's state half: a direct draw begun, the next one whose device state is the same but its
// world (transform 6) and, perhaps, its textures sends only what the world moves (GX's position matrix, its projection
// and the fog's depth planes when a rounding moved them, the lit channels' normal matrix) and the textures' binds.

// GX's transform unit for the composite `mat` (d3d8_draw's): the position matrix, GX's projection, the fog's depth planes
static __attribute__((noinline)) void ext_xf(const WlD3d8Device *dev, const float mat[16], bool ortho, float alpha,
                                              float beta, float bias,
                   float pos[3][4], float proj[4][4], float *fn, float *ffar) {
    const float range = dev->vp.max_z - dev->vp.min_z;
    unsigned r, k;

    memset(proj, 0, 16u * sizeof(float));
    if (ortho) {
        const float c = 1.0f / mat[15];

        for (r = 0; r < 3; r++) {
            for (k = 0; k < 4; k++) {
                pos[r][k] = mat[4 * k + r] * c;
            }
        }
        proj[0][0] = 1.0f;
        proj[1][1] = 1.0f;
        proj[2][2] = range;
        proj[2][3] = dev->vp.min_z - 1.0f - bias;
        proj[3][3] = 1.0f;
    } else {
        for (k = 0; k < 4; k++) {
            pos[0][k] = mat[4 * k];
            pos[1][k] = mat[4 * k + 1];
            pos[2][k] = -mat[4 * k + 3];
        }
        proj[0][0] = 1.0f;
        proj[1][1] = 1.0f;
        proj[2][2] = 1.0f - dev->vp.min_z - range * alpha + bias;
        proj[2][3] = range * beta;
        proj[3][2] = -1.0f;
        planes(dev->vp.min_z + range * alpha, range * beta, fn, ffar);
    }
}

// The last direct draw begun (or run again), what it was begun from and what it sent: armed when another may follow it
// with its world alone changed (no point light, no stencil), and what the dry check compares (WlD3d8ExtSent)
static struct {
    bool armed;
    uint32_t gen, tex, draw, frame, epoch; // (the device's z3_gen, z3_tex, draw and frame, GX's epoch: at its end)
    bool has_color, used_range;            // (begin's x: colour 0 given; its range read, lightheadroom's half)
    float c_lo[3], c_hi[3];
    bool half_fast;                        // (d3d8_ff_known's first test held: the half from no range, its a and b)
    float lh_a[3], lh_b[3];
    const WlTevProgram *program;           // (the combine's: the program, its colours and coordinates, the scales)
    uint8_t colors, texcoords, looked;
    float scale[D3D8_STAGES][2];
    D3d8Texture *textures[D3D8_STAGES];    // (each stage looked up, and its copies: made again, another)
    const void *images[D3D8_STAGES][3];
    WlD3d8ExtSent sent;
} g_z3;

// (xi shadowz1, 2026-11-25) what wl_d3d8_external_world needs of the direct draw begun: its projection's kind, and that it
// is an unlit draw with no fog table, no stencil plan and no vertex shader (the matrices alone move with the world)
static struct {
    bool ok, ortho;
} g_xw;

uint32_t wl_d3d8_z3_mutation; // (the tests': device.h, a bit each)
uint32_t wl_d3d8_pal_mutation; // (xi palskin, the tests': device.h)
#define Z3_MUT(n) ((wl_d3d8_z3_mutation >> (n)) & 1u)
static bool g_z3_enabled; // (wl_d3d8_external_again_enable: off, begin keeps no record and nothing runs)

void wl_d3d8_external_again_enable(bool on) {
    g_z3_enabled = on;
    g_z3.armed = g_z3.armed && on;
}

static uint32_t ext_direct_tag(void);
// (xi P3, below: the characters' light set noted at begin's end while a key is pending)
static bool g_cpkt_pending;
static void cpkt_note(WlD3d8Device *dev, const WlD3d8External *x, const D3d8FfDraw *ffd, bool lit);
// (xi zone Z4, below)
static void z4_log_reset(void);
static void z4_note(WlD3d8Device *dev, const WlD3d8External *x, const D3d8Combine *comb, const D3d8FfDraw *ffd, bool lit,
                    bool used_range, bool ortho, float fn, float ffar, float pos[3][4], float proj[4][4]);

static void z3_textures(const D3d8Combine *comb) {
    unsigned s;

    g_z3.looked = comb->looked;
    for (s = 0; s < D3D8_STAGES; s++) {
        const D3d8Texture *t = (comb->looked & (1u << s)) != 0 ? comb->textures[s] : NULL;

        g_z3.textures[s] = (D3d8Texture *)t;
        g_z3.images[s][0] = t != NULL ? t->image : NULL;
        g_z3.images[s][1] = t != NULL ? t->alpha_image : NULL;
        g_z3.images[s][2] = t != NULL ? t->tlut_entries : NULL;
        g_z3.sent.textures[s] = t;
    }
}

// begin's end: what a run needs (and the dry check's record of what it sent)
static void z3_note(WlD3d8Device *dev, const WlD3d8External *x, const D3d8Combine *comb, const D3d8FfDraw *ffd, bool lit,
                    bool used_range, bool ortho, float fn, float ffar, float pos[3][4], float proj[4][4]) {
    WlD3d8ExtSent *o = &g_z3.sent;

    // (Z3 off, or a draw that can never run (not direct: gxchars' and the others'): no record, begin's cost as before;
    // xi brightvtx: nor a half the vertices took, the instance's own, which a run of the same range would not ask)
    if (!g_z3_enabled || !x->direct || (lit && ffd->by_vtx)) {
        return;
    }
    dev->dstats.ext_again_noted++;
    memcpy(o->pos, pos, sizeof o->pos);
    memcpy(o->proj, proj, sizeof o->proj);
    o->ortho = ortho;
    o->lit = lit && ffd->gx_lit;
    o->fog = d3d8_fog_table(dev);
    o->fog_near = fn;
    o->fog_far = ffar;
    memset(&o->lighting, 0, sizeof o->lighting);
    if (o->lit) {
        o->lighting = ffd->lighting;
    }
    o->vtx_material = ffd->vtx_material;
    o->material = ffd->material;
    o->eye = ffd->eye;
    // (a program not kept, the combine's own `&comb->tev` (statecache's step off, or an entry made too often to keep),
    // is begin's local: no address recorded, so a run that binds another texture is refused (the combine's program
    // never the same); one of the same textures needs none, GX holding the program begin applied)
    o->program = comb->program != &comb->tev ? comb->program : NULL;
    o->tag = ext_direct_tag();
    o->again = false;
    g_z3.program = o->program;
    g_z3.colors = comb->colors;
    g_z3.texcoords = comb->texcoords;
    memcpy(g_z3.scale, comb->scale, sizeof g_z3.scale);
    z3_textures(comb);
    g_z3.has_color = x->has_color;
    g_z3.used_range = used_range;
    memcpy(g_z3.c_lo, x->color_lo, sizeof g_z3.c_lo);
    memcpy(g_z3.c_hi, x->color_hi, sizeof g_z3.c_hi);
    g_z3.gen = dev->z3_gen;
    g_z3.tex = dev->z3_tex;
    g_z3.draw = dev->draw;
    g_z3.frame = dev->frame;
    g_z3.epoch = wl_gx_shadow_epoch();
    // (a point light's choice is the draw's box's in the world's space, a stencil's plan its own: neither runs)
    g_z3.armed = x->direct && dev->rs[WL_D3D8_RS_STENCILENABLE] == 0 && dev->vs == NULL &&
                 (!lit || (ffd->gx_lit && ffd->pl_kept == 0 && ffd->pl_dropped == 0 && !ffd->pt_pending && !ffd->point));
}

static bool z3_refuse(WlD3d8Device *dev, unsigned w, unsigned *why) {
    if (why != NULL) {
        *why = w;
    }
    if (dev != NULL && w < (unsigned)WL_D3D8_Z3_WHY_COUNT) {
        dev->dstats.ext_again_refused[w]++;
    }
    return false;
}

const char *wl_d3d8_z3_why_name(unsigned why) {
    static const char *const names[WL_D3D8_Z3_WHY_COUNT] = {"ok",    "unarmed", "state",  "range",
                                                            "depth", "eye",     "target", "texture"};

    return why < (unsigned)WL_D3D8_Z3_WHY_COUNT ? names[why] : "?";
}

bool wl_d3d8_external_again(WlD3d8Device *dev, const WlD3d8External *x, const float world[16], unsigned *why) {
    D3D8_PKT_GUARD(dev);
    float mat[16], wv[16], nwv[9], alpha = 0.0f, beta = 0.0f, fn = 0.0f, ffar = 1.0f, pos[3][4], proj[4][4], bias;
    bool ortho = false, eye = false, fog_moved, retextured = false, missing = false;
    WlD3d8ExtSent *o = &g_z3.sent;
    unsigned s;

    if (why != NULL) {
        *why = WL_D3D8_Z3_OK;
    }
    if (dev == NULL || x == NULL || world == NULL || !g_z3.armed || !g_z3_enabled || g_ext.open || !x->direct) {
        return z3_refuse(dev, WL_D3D8_Z3_UNARMED, why);
    }
    // (no device state set to another value since, no other draw, the same frame, GX's state as that draw left it:
    // nothing sent since but primitives, nothing forgotten)
    // (the draw's number: every path that counts a draw also moves z3_gen (d3d8_draw but immediate mode's, begin) or
    // sends GX state (the epoch); kept as its own guard, gxzone3-test's "another draw" scene)
    if ((dev->z3_gen != g_z3.gen && !Z3_MUT(4)) || (dev->draw != g_z3.draw && !Z3_MUT(7)) || dev->frame != g_z3.frame ||
        !dev->frame_open || dev->gx_dirty || dev->batch.draws != 0 || dev->in_begin ||
        (wl_gx_shadow_epoch() != g_z3.epoch && !Z3_MUT(8))) {
        return z3_refuse(dev, WL_D3D8_Z3_STATE, why);
    }
    if (x->has_color != g_z3.has_color ||
        (g_z3.used_range && !Z3_MUT(5) &&
         (memcmp(x->color_lo, g_z3.c_lo, sizeof g_z3.c_lo) != 0 || memcmp(x->color_hi, g_z3.c_hi, sizeof g_z3.c_hi) != 0) &&
         !((g_z3.half_fast || Z3_MUT(11)) && d3d8_ff_half_holds(x->color_lo, x->color_hi, g_z3.lh_b, g_z3.lh_a)))) {
        // (lightheadroom's half chosen from colour 0's range: another range runs where d3d8_ff_known's first test
        // holds for it as it held for begin's, the lights then gx_lights' from no range)
        return z3_refuse(dev, WL_D3D8_Z3_RANGE, why);
    }
    // ---- the world's: begin's composite, depth and eye, worked out before anything is changed
    composite_world(dev, world, mat);
    if (!depth_of_w(mat, &alpha, &beta, &ortho) || ortho != o->ortho) {
        return z3_refuse(dev, WL_D3D8_Z3_DEPTH, why);
    }
    d3d8_ff_world_view(dev, world, wv, nwv);
    if (o->lit) {
        eye = d3d8_ff_eye_of(dev, wv);
        if (eye != o->eye && !Z3_MUT(9)) {
            return z3_refuse(dev, WL_D3D8_Z3_EYE, why);
        }
    }
    bias = d3d8_depth_bias(dev);
    ext_xf(dev, mat, ortho, alpha, beta, bias, pos, proj, &fn, &ffar);
    fog_moved = o->fog && (memcmp(&fn, &o->fog_near, sizeof fn) != 0 || memcmp(&ffar, &o->fog_far, sizeof ffar) != 0) &&
                !Z3_MUT(6);
    // ---- the device's from here (begin's steps for it: its world, the draw's number, the target's draw)
    memcpy(dev->transform[6], world, sizeof dev->transform[6]);
    memcpy(dev->x.wv, wv, sizeof dev->x.wv);
    memcpy(dev->x.nwv, nwv, sizeof dev->x.nwv);
    dev->x.wv_ok = true;
    dev->draw++;
    (void)d3d8_target_draw(dev);
    if (dev->gx_dirty || (wl_gx_shadow_epoch() != g_z3.epoch && !Z3_MUT(13))) {
        return z3_refuse(dev, WL_D3D8_Z3_TARGET, why); // (an EFB copy sent, GX touched: begin sets GX's state again)
    }
    if (dev->z3_tex != g_z3.tex) {
        // a texture set to another: the program found again (combine's own, its binds); the same kept program, colours,
        // coordinates and scales, else begin's (the rest of the state is the program's and the lights')
        D3d8Combine comb;

        dev->lit_half = o->lit && dev->lit_half_last;
        if (!d3d8_combine(dev, false, &comb) || comb.x.volume != 0 ||
            (!Z3_MUT(10) && (comb.program != g_z3.program || comb.colors != g_z3.colors ||
                             comb.texcoords != g_z3.texcoords || memcmp(comb.scale, g_z3.scale, sizeof comb.scale) != 0))) {
            return z3_refuse(dev, WL_D3D8_Z3_TEXTURE, why);
        }
        z3_textures(&comb);
        g_z3.tex = dev->z3_tex;
        dev->dstats.ext_again_tex++;
        retextured = true;
    } else if (!Z3_MUT(1)) {
        // the same textures: each stage the program reads looked up as the combine does (its watch asked, its use
        // stamped), the same copy (not made again since)
        for (s = 0; s < D3D8_STAGES; s++) {
            D3d8Texture *t;

            if ((g_z3.looked & (1u << s)) == 0) {
                continue;
            }
            t = d3d8_texture(dev, s);
            if (t != g_z3.textures[s] ||
                (t != NULL && (t->image != g_z3.images[s][0] || t->alpha_image != g_z3.images[s][1] ||
                               t->tlut_entries != g_z3.images[s][2]))) {
                return z3_refuse(dev, WL_D3D8_Z3_TEXTURE, why);
            }
            missing = missing || (t == NULL && dev->tex_null_room);
        }
        // (a lookup that forgot or wrote GX (a copy's memory given back and its cache invalidated, a TLUT's slot): begin's
        // binds then, not this run's none; the combine's path above binds after its own lookups, as begin)
        if (wl_gx_shadow_epoch() != g_z3.epoch && !Z3_MUT(13)) {
            return z3_refuse(dev, WL_D3D8_Z3_TEXTURE, why);
        }
        if (missing && dev->tex_missing_draw != dev->draw + 1u) {
            // (xi crowdtex's count, as combine_textures counts it: a stage read with no copy for want of room, drawn
            // without it; counted once the run is sure, a refused run's begin counting it itself)
            dev->tex_missing_draw = dev->draw + 1u;
            dev->dstats.tex_missing++;
        }
    }
    // ---- GX: begin's sends that the world moves, in begin's order (the others GX holds already)
    if (o->lit && eye && !ortho) {
        d3d8_ff_eye(dev, pos, proj);
    }
    if (Z3_MUT(2)) {
        pos[0][3] += 1.0f; // (the tests' mutation: a matrix GX is not given)
    }
    wl_gx_direct_position_matrix((const float (*)[4])pos);
    wl_gx_direct_projection((const float (*)[4])proj, ortho);
    dev->dstats.xf_draws++;
    if (fog_moved) {
        d3d8_raster_fog(dev, !ortho, fn, ffar);
        dev->dstats.ext_again_fog++;
    }
    memcpy(o->pos, pos, sizeof o->pos);
    memcpy(o->proj, proj, sizeof o->proj);
    if (!Z3_MUT(12)) {
        o->fog_near = fn;
        o->fog_far = ffar;
    }
    if (o->lit) {
        // (the same lights, their normal matrix the world's: GX given the normal matrix alone where it holds the rest,
        // else the light whole as d3d8_ff_lighting gives it; the material after it, as there)
        if (!Z3_MUT(3)) {
            d3d8_ff_normal_rows(nwv, eye && d3d8_ff_eye_flip(dev), o->lighting.normal_matrix);
        }
        if (!wl_gx_direct_lighting_normal(&o->lighting)) {
            wl_gx_direct_lighting(&o->lighting);
        }
        if (!o->vtx_material) {
            wl_gx_direct_material(0, o->material);
        }
    }
    o->program = g_z3.program;
    o->again = true;
    g_ext.open = true;
    g_ext.direct = true;
    g_ext.drew = false;
    g_z3.gen = dev->z3_gen;
    g_z3.draw = dev->draw;
    g_z3.epoch = wl_gx_shadow_epoch();
    dev->dstats.ext_draws++;
    dev->dstats.ext_direct++;
    dev->dstats.ext_again++;
    if (why != NULL && retextured) {
        *why = WL_D3D8_Z3_TEXTURE; // (run, its textures bound: the caller's count)
    }
    return true;
}

bool wl_d3d8_external_sent(const WlD3d8Device *dev, WlD3d8ExtSent *out) {
    (void)dev;
    if (out == NULL) {
        return false;
    }
    *out = g_z3.sent;
    d3d8_fog_held(&out->fog_type_held, out->fog_held);
    return g_z3.armed;
}

void wl_d3d8_external_disarm(WlD3d8Device *dev) {
    (void)dev;
    g_z3.armed = false;
}

bool wl_d3d8_external_begin(WlD3d8Device *dev, const WlD3d8External *x, unsigned *why) {
    D3D8_PKT_GUARD(dev);
    const D3d8Decl *decl = d3d8_decl_current(dev);
    const bool rhw = dev->vs != NULL ? dev->vs->rhw : (dev->fvf & D3D8_FVF_POSITION_MASK) == D3D8_FVF_XYZRHW;
    const bool lit = dev->rs[WL_D3D8_RS_LIGHTING] != 0;
    float mat[16], alpha = 0.0f, beta = 0.0f, bias, fn = 0.0f, ffar = 1.0f, pos[3][4], proj[4][4];
    bool ortho = false, used_range = false;
    uint8_t xf_why;
    unsigned n, k;
    D3d8Combine comb;
    D3d8StencilDraw sten;
    D3d8FfDraw ffd;
    D3d8CachedDraw cd;
    WlGxDirectLayout layout;
    uint32_t pal_mat[2] = {0, 0}, pal_mats = 0; // (xi palskin: colour words given as the channels' registers)

    g_ext.open = false;
    g_ext.direct = false;
    g_ext.drew = false;
    g_ext.palette = false; // (xi palskin: set again at the end, a palette draw begun)
    g_ext.pal_shape = -1;
    g_ext.pal_mats = 0;
    g_xw.ok = false;    // (xi shadowz1: set again at the end, a direct draw begun)
    g_z3.armed = false; // (xi zone Z3: armed again at the end, a direct draw begun)
    dev->x.bv_pend = 0; // (xi brightvtx's dry check: a verdict is for the processor's lighting of this draw alone)
    if (why != NULL) {
        *why = WL_D3D8_EXT_OK;
    }
    d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first: batch.c)
    // (xi gxzone: a direct draw's arrays are given at its record or send, not here)
    if (x == NULL || (!x->direct && (x->position == NULL || (lit && x->normal == NULL))) || dev->in_begin || rhw ||
        decl == NULL || dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0 || (x->palette && x->direct)) {
        return ext_refuse(dev, WL_D3D8_EXT_SHAPE, why);
    }
    dev->draw++; // (the textures this draw takes are not given back for room until the next: memory.c)
    d3d8_frame_open(dev);
    (void)d3d8_target_draw(dev);
    if (dev->gx_dirty) {
        wl_gx_direct_begin();
        dev->gx_dirty = false;
    }
    if (d3d8_fog_vertex(dev)) {
        d3d8_unsupported(dev, D3D8_UNS_TEXGEN, 0x10000u); // (fixed-function vertex fog: not drawn, as d3d8_draw)
    }
    dev->lit_half = lit && dev->lit_half_last;
    if (d3d8_z4_cap) {
        z4_log_reset(); // (xi zone Z4: what the batch's draw and the target's draw set is not this draw's)
    }
    if (!d3d8_combine(dev, false, &comb) || comb.x.volume != 0) {
        return ext_refuse(dev, WL_D3D8_EXT_COMBINE, why);
    }
    if (!d3d8_stencil_begin(dev, &sten)) {
        return ext_refuse(dev, WL_D3D8_EXT_NOTHING, why);
    }
    bias = d3d8_depth_bias(dev);
    composite(dev, mat);
    if (!depth_of_w(mat, &alpha, &beta, &ortho)) {
        return ext_refuse(dev, WL_D3D8_EXT_NOTXF, why);
    }
    xf_why = comb.colors != 1u ? (uint8_t)WL_D3D8_FFWHY_COLORS : 0u;
    d3d8_ff_begin(dev, 0u, decl, xf_why, &ffd);
    if (lit && ffd.gx_lit && ffd.half_pending) {
        // (lightheadroom: the colours' range 0..1, colour 0 the material's; pointlit: the arrays' box)
        D3d8FfRange rg;

        // (xi gxzone: a direct draw's colour 0 the vertex's material, vcolit: its range, as the arrays' c0_lo, c0_hi)
        const bool vrange = x->direct && x->has_color && ffd.vtx_material;
        // (xi zone Z3: colour 0's range read; d3d8_ff_known's first test, kept for a run of another range)
        const bool pt_pending = ffd.pt_pending;

        used_range = vrange;
        memcpy(g_z3.lh_a, ffd.lh_a, sizeof g_z3.lh_a);
        memcpy(g_z3.lh_b, ffd.lh_b, sizeof g_z3.lh_b);

        for (k = 0; k < 3u; k++) {
            rg.c_lo[k] = vrange ? x->color_lo[k] : 0.0f;
            rg.c_hi[k] = vrange ? x->color_hi[k] : 1.0f;
            rg.p_lo[k] = x->box_lo[k];
            rg.p_hi[k] = x->box_hi[k];
        }
        rg.p_known = x->box_known;
        rg.vpos = NULL, rg.vstep = rg.vcount = 0; // (pointvtx: the vertices not in hand)
        g_z3.half_fast = !pt_pending && d3d8_ff_half_holds(rg.c_lo, rg.c_hi, g_z3.lh_b, g_z3.lh_a);
        // (xi brightvtx) the caller's vertices, for light.c should the bound refuse the half (theirs while it decides)
        dev->x.bv_vtx = vrange && x->vtx != NULL && x->vtx_n != 0u ? x->vtx : NULL;
        dev->x.bv_n = dev->x.bv_vtx != NULL ? x->vtx_n : 0u;
        dev->x.bv_key = x->vtx_key;
        if (!d3d8_ff_known(dev, decl, &rg, &ffd)) {
            ffd.gx_lit = false;
        }
        dev->x.bv_vtx = NULL;
        dev->x.bv_n = 0u;
    }
    if (lit && (!ffd.gx_lit || (ffd.vtx_material && !x->direct))) {
        return ext_refuse(dev, WL_D3D8_EXT_LIGHT, why); // (the processor's lights, or the vertex's colour: none here)
    }
    if (lit && ffd.vtx_material && !x->has_color) {
        return ext_refuse(dev, WL_D3D8_EXT_COLORS, why); // (xi gxzone: a direct draw's vertices without colour 0)
    }
    if (lit) {
        dev->lit_half_last = ffd.half;
    }
    if (ffd.half != dev->lit_half) {
        dev->lit_half = ffd.half;
        dev->dstats.lh_again++;
        if (!d3d8_combine(dev, false, &comb)) {
            return ext_refuse(dev, WL_D3D8_EXT_COMBINE, why);
        }
    }
    if (!d3d8_ff_cached(dev, &comb, decl, &ffd, &cd) || (cd.derived.colors != 0 && !x->direct) ||
        cd.count > D3D8_DL_WORDS) {
        return ext_refuse(dev, WL_D3D8_EXT_COORDS, why);
    }
    if (x->direct && (cd.count != 0 || (cd.derived.colors & ~1u) != 0 || ((cd.derived.colors & 1u) && !x->has_color))) {
        // (xi gxzone: colour 1 the vertex's, a register's word at each vertex a list would hold, colour 0 not given)
        return ext_refuse(dev, WL_D3D8_EXT_COLORS, why);
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        if ((dev->words.sent & (1u << n)) && (dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX] & 3u) != 0) {
            return ext_refuse(dev, WL_D3D8_EXT_COORDS, why); // (set 0 alone is the caller's)
        }
    }
    if (dev->words.sent != 0 && x->texcoord == NULL && !x->direct) {
        return ext_refuse(dev, WL_D3D8_EXT_SHAPE, why);
    }
    // ---- GX's transform unit (d3d8_draw's)
    ext_xf(dev, mat, ortho, alpha, beta, bias, pos, proj, &fn, &ffar);
    if (ffd.gx_lit && ffd.eye && !ortho) {
        d3d8_ff_eye(dev, pos, proj);
    }
    wl_gx_direct_position_matrix((const float (*)[4])pos);
    wl_gx_direct_projection((const float (*)[4])proj, ortho);
    d3d8_view_apply(dev, false);
    dev->dstats.xf_draws++;
    d3d8_raster_apply(dev, !ortho, fn, ffar);
    d3d8_stencil_raster(dev, &sten);
    // ---- the layout: the arrays (ffarrays' with the caller's), or gathered (dynlit's)
    memset(&layout, 0, sizeof layout);
    layout.colors = comb.colors;
    layout.texcoords = comb.texcoords;
    d3d8_ff_layout(&ffd, &layout);
    // (dynlit_sources' rule: words every vertex sends from the register are not gathered; read by index instead)
    g_ext.gather = lit && x->gather && cd.count == 0u && !x->direct && !x->palette;
    g_ext.nfrom = 0;
    if (x->palette) {
        // (xi palskin: the lists' vertices send their matrix byte and indices alone: no words at each vertex, no colour
        // of the vertex's, set 0's coordinates of stage 0 at most, none made from the position or a sphere map's
        // direction, which would read the bind-space position or normal as sent)
        const D3d8ProgramWords *pw = &dev->words;
        bool from_position = false;

        if (pw->draw == dev->draw) {
            for (n = 0; n < D3D8_STAGES; n++) {
                from_position |= ((pw->texgen | pw->generated) >> n & 1u) != 0 && pw->first[n] == D3D8_TG_FROM_POSITION;
            }
        }
        // (and a lit draw reads coordinate 0: the lists' one lit shape sends its index at every vertex, so a lit draw of no
        // coordinate - a stage B group before its stream's first texture record, or of a texture not found: stage 0 the
        // diffuse - would have its lit list misread from the first vertex on; refused before its layout and lighting are sent)
        if (layout.lit_vertex != 0u || (pw->sent & ~1u) != 0u || (pw->draw == dev->draw && (pw->sphere != 0u || from_position)) ||
            layout.texcoords_projected != 0u || layout.texcoords_normal_sphere != 0u || (lit && (pw->sent & 1u) == 0u)) {
            return ext_refuse(dev, WL_D3D8_EXT_PALETTE, why);
        }
        // (the words every vertex would send, the colours an unlit draw takes from the register at each vertex: the
        // channels' material registers instead, GX_SRC_REG, which GX gives as it would interpolate those equal colours)
        pal_mats = 0;
        for (n = 0, k = 0; n < 2u && k < cd.count; n++) {
            if (layout.colors <= n || (layout.colors_register & (1u << n))) {
                continue;
            }
            layout.colors_register |= (uint8_t)(1u << n);
            pal_mat[n] = cd.colors[k++];
            pal_mats |= 1u << n;
        }
        if (k != cd.count) {
            return ext_refuse(dev, WL_D3D8_EXT_PALETTE, why);
        }
        layout.matrix_index = 1u;
    }
    if (x->direct) {
        // (xi gxzone) every item direct (layout.indexed 0): the position, the normal when lit, colour 0 when the vertex
        // gives it (not the register's), each sent stage's coordinates (set 0's two), in the layout's order (dynlit's
        // sources' rules: no projected, generated or one-component coordinate, no matrix index)
        const D3d8ProgramWords *pw = &dev->words;
        unsigned c;

        if (pw->draw != dev->draw || pw->sphere != 0 || pw->generated != 0 || layout.matrix_index ||
            (layout.texcoord_s & pw->sent) != 0) {
            return ext_refuse(dev, WL_D3D8_EXT_COORDS, why);
        }
        g_ext.d_normal = layout.lit != 0;
        g_ext.d_color = false;
        for (c = 0; c < 2u; c++) {
            if (layout.colors <= c || (layout.colors_register & (1u << c))) {
                continue;
            }
            if (c != 0 || !x->has_color) {
                return ext_refuse(dev, WL_D3D8_EXT_COLORS, why);
            }
            g_ext.d_color = true;
        }
        g_ext.d_stages = pw->sent;
        g_ext.d_words = 3u + (g_ext.d_normal ? 3u : 0u) + (g_ext.d_color ? 1u : 0u);
        for (n = 0; n < D3D8_STAGES; n++) {
            g_ext.d_words += (pw->sent >> n & 1u) * 2u;
        }
    } else if (g_ext.gather) {
        g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->position, x->position_stride / 4u, 3u};
        g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->normal, x->normal_stride / 4u, 3u};
        for (n = 0; n < D3D8_STAGES; n++) {
            if (dev->words.sent & (1u << n)) {
                g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->texcoord, x->texcoord_stride / 4u, 2u};
            }
        }
    } else {
        layout.indexed = (uint16_t)(1u << WL_GX_DIRECT_ARRAY_POSITION);
        for (n = 0; n < D3D8_STAGES; n++) {
            layout.indexed |= (dev->words.sent >> n & 1u) ? (uint16_t)(1u << (WL_GX_DIRECT_ARRAY_TEXCOORD0 + n)) : 0u;
        }
        layout.indexed |= lit ? (uint16_t)(1u << WL_GX_DIRECT_ARRAY_NORMAL) : 0u;
    }
    dev->x.pal_layout = x->palette; // (xi palskin: the matrix palette's index kept by light.c's layout)
    d3d8_ff_words_layout(dev, &layout); // (wl_gx_direct_layout, the coordinates' texgen: light.c)
    dev->x.pal_layout = false;
    d3d8_ff_lighting(&ffd);
    for (n = 0; x->palette && n < 2u; n++) {
        if (pal_mats & (1u << n)) {
            wl_gx_direct_material(n, pal_mat[n]); // (xi palskin: the colour words above, as the registers)
        }
    }
    if (x->palette) {
        // (xi palskin: the shape the lists were written in, the vertex descriptor's as GX will parse them: PNMTXIDX, then
        // the position's index, the normal's when lit, coordinate 0's when stage 0 reads it)
        // (a vertex of the shape one matrix byte and `items` indices, no word: its bytes the same with and without words,
        // 1 + 2 items, and odd: one matrix byte; the indexed attributes the position, the normal lit, coordinate 0 sent)
        const uint64_t shape = wl_gx_direct_list_shape();
        const unsigned items = 1u + (lit ? 1u : 0u) + (dev->words.sent & 1u);
        const uint16_t want = (uint16_t)(1u << WL_GX_DIRECT_ARRAY_POSITION | (lit ? 1u << WL_GX_DIRECT_ARRAY_NORMAL : 0u) |
                                         ((dev->words.sent & 1u) ? 1u << WL_GX_DIRECT_ARRAY_TEXCOORD0 : 0u));

        if (shape == 0 || wl_gx_direct_list_vertex_bytes(shape, 0) != 1u + 2u * items ||
            wl_gx_direct_list_vertex_bytes(shape, 0xFFFFu) != 1u + 2u * items || (dev->words.sent & ~1u) != 0u ||
            layout.indexed != want) {
            return ext_refuse(dev, WL_D3D8_EXT_PALETTE, why);
        }
        g_ext.pal_shape = (int8_t)(lit ? 0 : (dev->words.sent & 1u) ? 1 : 2);
        g_ext.pal_mats = (uint8_t)pal_mats;
        memcpy(g_ext.pos, pos, sizeof g_ext.pos);
        if (lit) {
            memcpy(g_ext.nrm, ffd.lighting.normal_matrix, sizeof g_ext.nrm);
        } else {
            memset(g_ext.nrm, 0, sizeof g_ext.nrm);
            g_ext.nrm[0][0] = g_ext.nrm[1][1] = g_ext.nrm[2][2] = 1.0f;
        }
    }
    if (x->direct) {
        // (the layout's vertex the words planned: else not one this draw's arrays can give)
        const uint64_t shape = wl_gx_direct_list_shape();

        if (shape == 0 || wl_gx_direct_list_vertex_bytes(shape, 0xFFFFu) != 4u * g_ext.d_words) {
            return ext_refuse(dev, WL_D3D8_EXT_SHAPE, why);
        }
        g_ext.direct = true;
        dev->dstats.ext_direct++;
    } else if (!g_ext.gather) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, x->position, x->position_stride);
        for (n = 0; n < D3D8_STAGES; n++) {
            if (dev->words.sent & (1u << n)) {
                wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, x->texcoord, x->texcoord_stride);
            }
        }
        if (lit) {
            wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, x->normal, x->normal_stride);
        }
    }
    memcpy(g_ext.colors, cd.colors, cd.count * sizeof *cd.colors);
    g_ext.ncolors = x->palette ? 0u : cd.count; // (xi palskin: a palette draw's colours the registers' above)
    g_ext.lit = lit;
    g_ext.sent = dev->words.sent;
    g_ext.open = true;
    g_ext.palette = x->palette;
    dev->dstats.ext_draws++;
    z4_note(dev, x, &comb, &ffd, lit, used_range, ortho, fn, ffar, pos, proj);
    if (__builtin_expect(g_cpkt_pending, 0)) {
        cpkt_note(dev, x, &ffd, lit); // (xi P3: the characters' light set kept under the caller's key, or compared)
    }
    z3_note(dev, x, &comb, &ffd, lit, used_range, ortho, fn, ffar, pos, proj);
    g_xw.ok = x->direct && !lit && !d3d8_fog_table(dev) && dev->rs[WL_D3D8_RS_STENCILENABLE] == 0 && dev->vs == NULL;
    g_xw.ortho = ortho;
    return true;
}

// (xi shadowz1, 2026-11-25; written for the port: docs/wii.md "The ground shadow on the receivers' own lists") Within a
// direct draw begun (unlit, no fog table, no stencil plan, no vertex shader), the world (transform 6: the caller's world
// times its view, as the draws of the game's own are given) becomes another: the device's, its composite's position matrix
// and projection (the depth's kind the same as begin's) sent to GX as begin sends them for it. Nothing else of the draw
// moves: the texture, the program, the raster, the layout. false (nothing sent, the device's world as it was): no such
// draw begun, or a world whose depth is not of begin's kind (the caller ends the draw and begins it again).
bool wl_d3d8_external_world(WlD3d8Device *dev, const float world[16], unsigned *why) {
    float mat[16], wv[16], nwv[9], alpha = 0.0f, beta = 0.0f, fn = 0.0f, ffar = 1.0f, pos[3][4], proj[4][4], bias;
    bool ortho = false;

    if (why != NULL) {
        *why = WL_D3D8_Z3_OK;
    }
    if (dev == NULL || world == NULL || !g_ext.open || !g_ext.direct || !g_xw.ok) {
        return z3_refuse(dev, WL_D3D8_Z3_UNARMED, why);
    }
    composite_world(dev, world, mat);
    if (!depth_of_w(mat, &alpha, &beta, &ortho) || ortho != g_xw.ortho) {
        return z3_refuse(dev, WL_D3D8_Z3_DEPTH, why);
    }
    d3d8_ff_world_view(dev, world, wv, nwv);
    bias = d3d8_depth_bias(dev);
    ext_xf(dev, mat, ortho, alpha, beta, bias, pos, proj, &fn, &ffar);
    memcpy(dev->transform[6], world, sizeof dev->transform[6]);
    memcpy(dev->x.wv, wv, sizeof dev->x.wv);
    memcpy(dev->x.nwv, nwv, sizeof dev->x.nwv);
    dev->x.wv_ok = true;
    wl_gx_direct_position_matrix((const float (*)[4])pos);
    wl_gx_direct_projection((const float (*)[4])proj, ortho);
    dev->dstats.xf_draws++;
    dev->dstats.ext_world++;
    return true;
}

// (xi shadowz1) Within a direct draw begun, the culling (the device's CULLMODE: D3D8_CULL_NONE, _CW, _CCW) another: the
// state and GX's, as raster.c sends it. false: no direct draw begun.
bool wl_d3d8_external_cull(WlD3d8Device *dev, uint32_t cull) {
    if (dev == NULL || !g_ext.open || !g_ext.direct) {
        return false;
    }
    if (dev->rs[WL_D3D8_RS_CULLMODE] == cull) {
        return true;
    }
    dev->rs[WL_D3D8_RS_CULLMODE] = cull;
    switch (cull) {
    case D3D8_CULL_CW: wl_gx_direct_cull(WL_GX_CULL_FRONT); break;
    case D3D8_CULL_CCW: wl_gx_direct_cull(WL_GX_CULL_BACK); break;
    default: wl_gx_direct_cull(WL_GX_CULL_NONE); break;
    }
    dev->dstats.ext_culls++;
    return true;
}

// the primitives of `count` indices as d3d8_draw's (Prims over the caller's indices, no base)
static bool ext_prims(WlD3d8Device *dev, uint32_t prim, const uint32_t *indices, uint32_t count, Prims *p) {
    if ((prim != 5u && prim != 6u) || !prims_shape(dev, prim, count, p)) {
        return false;
    }
    p->seq = (uint32_t *)(uintptr_t)indices; // (emit_index reads it only)
    p->base = 0;
    return true;
}

void wl_d3d8_external_send(WlD3d8Device *dev, uint32_t prim, const uint32_t *indices, uint32_t count) {
    Prims p;

    if (!g_ext.open || g_ext.direct || g_ext.palette || !ext_prims(dev, prim, indices, count, &p)) {
        return; // (xi gxzone: a direct draw's vertices are its arrays', no indices: wl_d3d8_external_send_direct; xi
                // palskin: a palette draw's are its lists')
    }
    if (g_ext.gather) {
        emit_index(dev, &p, NULL, 0, g_ext.from, g_ext.nfrom);
        dev->dstats.ext_gathered++;
    } else {
        emit_index(dev, &p, g_ext.colors, g_ext.ncolors, NULL, 0);
    }
    g_ext.drew = true;
    dev->dstats.ext_sent++;
    dev->dstats.ext_indices += count;
    dev->stats.vertices += count;
}

uint32_t wl_d3d8_external_room(WlD3d8Device *dev, uint32_t prim, uint32_t count) {
    uint32_t primitives, vertices;
    uint64_t shape;
    Prims p;

    if (!g_ext.open || g_ext.gather || g_ext.direct || g_ext.palette || g_ext.ncolors != 0 ||
        (shape = wl_gx_direct_list_shape()) == 0 || (prim != 5u && prim != 6u) || !prims_shape(dev, prim, count, &p)) {
        return 0;
    }
    chunks_of(&p, &primitives, &vertices);
    return wl_gx_direct_list_room(shape, 0, primitives, vertices);
}

bool wl_d3d8_external_record(WlD3d8Device *dev, uint32_t prim, const uint32_t *indices, uint32_t count, void *memory,
                             uint32_t bytes, struct WlGxDirectList *out) {
    const uint32_t refs = dev->dstats.vbc_refs;
    Prims p;

    memset(out, 0, sizeof *out);
    if (!g_ext.open || g_ext.gather || g_ext.direct || g_ext.palette || g_ext.ncolors != 0 ||
        !ext_prims(dev, prim, indices, count, &p) || !wl_gx_direct_list_begin(memory, bytes)) {
        return false;
    }
    emit_index(dev, &p, NULL, 0, NULL, 0);
    dev->dstats.vbc_refs = refs; // (counted where it is called)
    if (!wl_gx_direct_list_end(out)) {
        memset(out, 0, sizeof *out);
        return false;
    }
    dev->dstats.ext_lists_made++;
    return true;
}

// (xi gxzone) a direct list's mark (WlGxDirectList.tag): its vertices' items, which the shape does not tell apart (a
// run of direct words is packed by its total: [position normal texcoord] and [position colour texcoord texcoord] are
// both 8); 0 for the lists of a draw not direct
static uint32_t ext_direct_tag(void) {
    if (!g_ext.direct) {
        return 0;
    }
    return 0x80000000u | (g_ext.d_normal ? 1u : 0u) | (g_ext.d_color ? 2u : 0u) | (uint32_t)g_ext.d_stages << 2 |
           (g_ext.d_words & 0xFFFFu) << 12;
}

// (xi palskin, device.h) the palette draw begun: its vertex's shape and the matrices it loaded
int wl_d3d8_external_palette_shape(const WlD3d8Device *dev) {
    (void)dev;
    return g_ext.open && g_ext.palette ? (int)g_ext.pal_shape : -1;
}

bool wl_d3d8_external_matrices(const WlD3d8Device *dev, float pos[3][4], float nrm[3][3]) {
    (void)dev;
    if (!g_ext.open || !g_ext.palette) {
        return false;
    }
    memcpy(pos, g_ext.pos, sizeof g_ext.pos);
    memcpy(nrm, g_ext.nrm, sizeof g_ext.nrm);
    return true;
}

bool wl_d3d8_external_call(WlD3d8Device *dev, const struct WlGxDirectList *list) {
    if (!g_ext.open || g_ext.gather || list == NULL || list->bytes == 0 || list->tag != ext_direct_tag() ||
        !wl_gx_direct_list_call(list)) {
        return false;
    }
    g_ext.drew = true;
    dev->dstats.ext_list_calls++;
    dev->dstats.ext_indices += list->vertices;
    dev->dstats.vbc_refs += list->vertices;
    dev->stats.vertices += list->vertices;
    return true;
}

// (xi gxchars stage B, 2026-11-23) the arrays of the draw begun pointed elsewhere between its primitives (a character's
// mirrored half: the same layout, other memory): gathered, the sources; read by index, GX's arrays, its vertex cache
// emptied
bool wl_d3d8_external_arrays(WlD3d8Device *dev, const WlD3d8External *x) {
    unsigned n;

    (void)dev;
    if (!g_ext.open || g_ext.direct || g_ext.palette || x == NULL || x->position == NULL || (g_ext.lit && x->normal == NULL) ||
        (g_ext.sent != 0 && x->texcoord == NULL)) {
        return false;
    }
    if (g_ext.gather) {
        g_ext.nfrom = 0;
        g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->position, x->position_stride / 4u, 3u};
        g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->normal, x->normal_stride / 4u, 3u};
        for (n = 0; n < D3D8_STAGES; n++) {
            if (g_ext.sent & (1u << n)) {
                g_ext.from[g_ext.nfrom++] = (WlGxDirectGather){(const uint32_t *)x->texcoord, x->texcoord_stride / 4u, 2u};
            }
        }
        return true;
    }
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, x->position, x->position_stride);
    for (n = 0; n < D3D8_STAGES; n++) {
        if (g_ext.sent & (1u << n)) {
            wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, x->texcoord, x->texcoord_stride);
        }
    }
    if (g_ext.lit) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, x->normal, x->normal_stride);
    }
    wl_gx_direct_arrays_changed();
    return true;
}

// (xi gxchars stage B) several primitives in one display list: the room, and the recording (as
// wl_d3d8_external_room and _record, each primitive's chunks one after another)
uint32_t wl_d3d8_external_room_n(WlD3d8Device *dev, uint32_t n, const uint32_t *prims, const uint32_t *counts) {
    uint32_t primitives = 0, vertices = 0, i;
    uint64_t shape;

    if (!g_ext.open || g_ext.gather || g_ext.direct || g_ext.ncolors != 0 || n == 0 ||
        (shape = wl_gx_direct_list_shape()) == 0) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        uint32_t pr, v;
        Prims p;

        if ((prims[i] != 5u && prims[i] != 6u) || !prims_shape(dev, prims[i], counts[i], &p)) {
            return 0;
        }
        chunks_of(&p, &pr, &v);
        primitives += pr;
        vertices += v;
    }
    return wl_gx_direct_list_room(shape, 0, primitives, vertices);
}

bool wl_d3d8_external_record_n(WlD3d8Device *dev, uint32_t n, const uint32_t *prims, const uint32_t *const *indices,
                               const uint32_t *counts, void *memory, uint32_t bytes, struct WlGxDirectList *out) {
    const uint32_t refs = dev->dstats.vbc_refs;
    uint32_t i;
    Prims p;

    memset(out, 0, sizeof *out);
    if (!g_ext.open || g_ext.gather || g_ext.direct || g_ext.ncolors != 0 || n == 0) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (!ext_prims(dev, prims[i], indices[i], counts[i], &p)) {
            return false;
        }
    }
    if (!wl_gx_direct_list_begin(memory, bytes)) {
        return false;
    }
    for (i = 0; i < n; i++) {
        (void)ext_prims(dev, prims[i], indices[i], counts[i], &p);
        emit_index(dev, &p, NULL, 0, NULL, 0);
    }
    dev->dstats.vbc_refs = refs; // (counted where it is called)
    if (!wl_gx_direct_list_end(out)) {
        memset(out, 0, sizeof *out);
        return false;
    }
    dev->dstats.ext_lists_made++;
    return true;
}

bool wl_d3d8_external_gathered(const WlD3d8Device *dev) {
    (void)dev;
    return g_ext.open && g_ext.gather;
}

// ---- (xi gxzone, 2026-11-23) a direct draw's vertices inline (device.h wl_d3d8_external_record_direct): written for
// the port, docs/wii.md "The zone on GX, PS2-style". The vertices in their order (a list's or a strip's), each the
// layout's words gathered from the caller's arrays, in the chunks emit_index sends (a strip's next two vertices again)

// the arrays' sources in the layout's order (0: an array the layout sends missing, or a stride not of whole words)
static uint32_t ext_direct_from(const WlD3d8External *a, WlGxDirectGather *g) {
    uint32_t k = 0, n;

    if (a == NULL || a->position == NULL || (a->position_stride & 3u) != 0 ||
        (g_ext.d_normal && (a->normal == NULL || (a->normal_stride & 3u) != 0)) ||
        (g_ext.d_color && (a->color == NULL || (a->color_stride & 3u) != 0)) ||
        (g_ext.d_stages != 0 && (a->texcoord == NULL || (a->texcoord_stride & 3u) != 0))) {
        return 0;
    }
    g[k++] = (WlGxDirectGather){(const uint32_t *)a->position, a->position_stride / 4u, 3u};
    if (g_ext.d_normal) {
        g[k++] = (WlGxDirectGather){(const uint32_t *)a->normal, a->normal_stride / 4u, 3u};
    }
    if (g_ext.d_color) {
        g[k++] = (WlGxDirectGather){(const uint32_t *)a->color, a->color_stride / 4u, 1u};
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        if (g_ext.d_stages & (1u << n)) {
            if (k >= WL_GX_DIRECT_GATHER_MAX) {
                return 0;
            }
            g[k++] = (WlGxDirectGather){(const uint32_t *)a->texcoord, a->texcoord_stride / 4u, 2u};
        }
    }
    return k;
}

static bool ext_direct_prims(WlD3d8Device *dev, uint32_t prim, uint32_t count, Prims *p) {
    return g_ext.open && g_ext.direct && (prim == 5u || prim == 6u) && prims_shape(dev, prim, count, p);
}

static void ext_direct_emit(const Prims *p, const WlGxDirectGather *from, uint32_t nfrom) {
    const uint32_t back = p->list ? 0u : 2u; // (a list or a strip: ext_direct_prims')
    WlGxDirectGather f[WL_GX_DIRECT_GATHER_MAX];
    uint32_t s = 0, k;

    for (;;) {
        uint32_t take = EMIT_CHUNK;

        take = take > p->n - s ? p->n - s : take;
        for (k = 0; k < nfrom; k++) {
            f[k] = from[k];
            f[k].words = from[k].words + (size_t)s * from[k].stride;
        }
        wl_gx_direct_primitive_begin(p->gx, take);
        wl_gx_direct_vertices_gather(NULL, 0, take, f, nfrom);
        wl_gx_direct_primitive_end();
        if (s + take >= p->n) {
            return;
        }
        s += take - back;
    }
}

uint32_t wl_d3d8_external_room_direct(WlD3d8Device *dev, uint32_t prim, uint32_t count) {
    uint32_t primitives, vertices;
    uint64_t shape;
    Prims p;

    if (!ext_direct_prims(dev, prim, count, &p) || (shape = wl_gx_direct_list_shape()) == 0) {
        return 0;
    }
    chunks_of(&p, &primitives, &vertices);
    return wl_gx_direct_list_room(shape, g_ext.d_words, primitives, vertices);
}

bool wl_d3d8_external_record_direct(WlD3d8Device *dev, const WlD3d8External *arrays, uint32_t prim, uint32_t count,
                                    void *memory, uint32_t bytes, struct WlGxDirectList *out) {
    WlGxDirectGather from[WL_GX_DIRECT_GATHER_MAX];
    uint32_t nfrom;
    Prims p;

    memset(out, 0, sizeof *out);
    if (!ext_direct_prims(dev, prim, count, &p) || (nfrom = ext_direct_from(arrays, from)) == 0 ||
        !wl_gx_direct_list_begin(memory, bytes)) {
        return false;
    }
    ext_direct_emit(&p, from, nfrom);
    if (!wl_gx_direct_list_end(out)) {
        memset(out, 0, sizeof *out);
        return false;
    }
    out->tag = ext_direct_tag(); // (called only under a draw begun with the same items: wl_d3d8_external_call)
    dev->dstats.ext_lists_made++;
    dev->dstats.ext_direct_lists++;
    return true;
}

void wl_d3d8_external_send_direct(WlD3d8Device *dev, const WlD3d8External *arrays, uint32_t prim, uint32_t count) {
    WlGxDirectGather from[WL_GX_DIRECT_GATHER_MAX];
    uint32_t nfrom;
    Prims p;

    if (!ext_direct_prims(dev, prim, count, &p) || (nfrom = ext_direct_from(arrays, from)) == 0) {
        return;
    }
    ext_direct_emit(&p, from, nfrom);
    g_ext.drew = true;
    dev->dstats.ext_sent++;
    dev->dstats.ext_direct_sent++;
    dev->dstats.ext_indices += p.n;
    dev->stats.vertices += p.n;
}

void wl_d3d8_external_end(WlD3d8Device *dev) {
    if (!g_ext.open) {
        return;
    }
    if (g_z3.armed) {
        // (xi zone Z3: the draw's own primitives' sends counted as its own, a texture's map followed by the TEV's
        // orders at the primitive: GX's state is what the shadow holds; the epoch from here guards the next run)
        g_z3.epoch = wl_gx_shadow_epoch();
    }
    g_ext.open = false;
    g_ext.direct = false;
    if (g_ext.palette) {
        // (xi palskin: the lists' indexed loads wrote GX's position and normal matrices behind the direct layer's
        // beliefs: the next draw loads every matrix it reads)
        g_ext.palette = false;
        g_ext.pal_shape = -1;
        if (wl_d3d8_pal_mutation & 2u) {
            wl_gx_direct_forget_matrices(); // (the tests' mutation: the lighting's normal matrix believed still)
        } else if (!(wl_d3d8_pal_mutation & 1u)) {
            wl_gx_direct_matrices_forget();
        }
    }
    if (__builtin_expect(g_ext.raw, 0)) {
        // (xi W5-1, c217: the raw hit's draw over, its vertex list called or not: the check its close armed is owed no
        // more, so that no later draw's own lazy bits are taken for the run's; gx_direct.h)
        g_ext.raw = false;
        wl_gx_direct_raw_end();
    }
    if (!g_ext.drew) {
        return; // (xi gxzone: begun, then nothing sent or called: no draw counted, the draws' numbering kept)
    }
    g_ext.drew = false;
    dev->stats.draws++;
    if (dev->trace_draws != 0 && dev->frame >= dev->trace_frame) {
        d3d8_trace_draw(dev, 5u, 0u, 0u, false, true);
    }
}

// ======================================================================================================================
// (xi zone Z4, 2026-11-24; written for the port: docs/wii.md "The zone draw as a list call (Z4)") The PS2's DMA CALL of a
// model's prebuilt packet: a zone draw whose whole device state is a record kept from an earlier draw of the same key
// (the caller's: runtime/portable/gfx_gx_zone4.h) is run as that record's setters replayed (the TEV program, the maps'
// textures, the raster, the layout and its generators: everything begin sent but what the world, the view and the lights
// move), then the draw's own position matrix, projection, fog planes and normal matrix, then its list. Begun, a draw is
// captured when asked (wl_d3d8_z4_capture): every setter of the direct layer begin makes is logged above the shadows
// (d3d8_internal.h's z4_* forms) with the device's own beliefs above them forgotten, so the log is complete; the shadows
// below stay in use at the replay, so GX's state they keep stays exact and nothing has to be forgotten afterwards.
// ======================================================================================================================
bool d3d8_z4_cap;
static bool g_z4_enabled, g_z4_dry;
uint32_t wl_d3d8_z4_mutation; // (the tests': device.h, a bit each)
#define Z4_MUT(n) ((wl_d3d8_z4_mutation >> (n)) & 1u)

enum { Z4_LOG_OPS = 64, Z4_LOG_DATA = 3072, Z4_LS = 24, Z4_PROGS = 40 };
typedef struct {
    uint8_t kind, key, a, b, c, d;
    uint16_t off, len;
} Z4LogOp;
typedef struct {
    uint8_t kind, a, b, c, d, pad;
    uint16_t len;
} Z4Op; // (a kept op's header; its payload follows)

typedef struct {
    uint64_t key;
    uint32_t stamp;
    bool valid, used_range, half_fast, eye, half, vtx_material, has_color;
    float lh_a[3], lh_b[3], c_lo[3], c_hi[3];
    WlGxDirectLighting lighting;
    uint32_t material;
    uint32_t ver; // (xi packet runtime: another number at each fill, so that the runtime's held set is the slot's contents)
} Z4Light;

struct WlD3d8Z4Rec {
    uint32_t bytes, ops_bytes;
    bool lit, eye, ortho, vtx_material, has_color, used_range, half, fogged;
    // (xi packet runtime) the record's fog op, found once: fog_at its payload's offset in ops (0: not looked for), fog_len its length
    // (0: a fog op with no fog given, the fog off), fog_op 1 when there is one at all
    uint16_t fog_at, fog_len;
    uint8_t fog_op, fog_looked;
    uint8_t d_normal, d_color, d_stages, tg, sent, looked, tfp, pad1;
    // (xi packet runtime, slice 3) ilit: its light set the instance's (a point light given or left out, brightvtx's half by the
    // vertices): kept without a set, made at the runtime's run (zpktx 1); nonebound: the stages it reads with none bound (zpktx 2)
    uint8_t ilit, nonebound, pad2[2];
    // (xi P3) indexed: a character group's record (an indexed external draw's: its arrays the run's, its programs the characters'
    // table's); shape its vertex list's (wl_gx_direct_list_shape at the capture)
    // (xi P3 step 3) pal: a palette draw's record (W5-5's group: the mesh's bind columns by index, each vertex its matrix byte), 1 +
    // its vertex shape (wl_d3d8_external_palette_shape); 0 today's arrays'
    uint8_t indexed, pal, pad3[2];
    uint64_t shape;
    struct Z4Raw *raw; // (xi W5-1: its state as a raw display list, when one was made)
    uint32_t d_words, tag, prog;
    float c_lo[3], c_hi[3];
    struct {
        D3d8Texture *t;
        uint32_t key;
        const void *img[3];
    } tex[D3D8_STAGES];
    // (the draw's own: what the dry check compares of begin's call)
    uint8_t ops[];
};

static struct {
    Z4LogOp op[Z4_LOG_OPS];
    unsigned nops, dlen;
    uint8_t data[Z4_LOG_DATA];
    bool overflow, has_light, has_material, no_light_fields;
    WlGxDirectLighting lighting;
    uint32_t material;
    const WlTevProgram *tev;
    uint32_t tev_flags;
    uint64_t lskey;
    WlTevProgram prog[Z4_PROGS];
    unsigned nprogs;
    Z4Light ls[Z4_LS];
    uint32_t clock;
    WlD3d8Z4Rec *taken;
    unsigned why_not, texwhy_last;
    struct WlD3d8Z4SentS {
        float pos[3][4], proj[4][4];
        bool ortho, lit, fog, eye;
        float fog_near, fog_far;
        WlGxDirectLighting lighting;
        uint32_t material, tag;
        uint8_t fog_type_held;
        float fog_held[2];
        float fog_levels[2];     // (the fog's start and end as sent, and its colour, and the texture factor: the draw's own values)
        uint32_t fog_rgba, tfactor;
        uint32_t texkeys[D3D8_STAGES];
    } sent, bsent;
    uint32_t run_tf; // (the texture factor the last replay put in its program)
    WlD3d8Z4Stats st;
} g_z4;

// (xi P3, the characters on the packet runtime; device.h wl_d3d8_cpkt_*) their TEV programs (the records name one by its index, as the
// zone's name g_z4.prog's) and their light sets, kept by the caller's key: the heap's, made at the arming, nothing of it in MEM1's
// statics but the pointer
// (xi P3 round 2) 24 programs (c276: 3 in the crowd; 64 held 29 KB of MEM2 to no use), the caller's table made new at 20
enum { CPKT_PROGS = 24, CPKT_SETS_MAX = 1024 };
typedef struct CpktSet {
    uint64_t key;
    uint32_t stamp, ver;
    bool valid, eye, half;
    WlGxDirectLighting lighting; // (begin's: its normal matrix the capture's instance's, made again for each instance at a run)
    uint32_t material;
} CpktSet;
typedef struct Cpkt {
    WlTevProgram prog[CPKT_PROGS];
    unsigned nprogs;
    CpktSet *set;
    uint32_t nsets, clock;
    bool cap;             // the next begin's capture is a character record's
    uint64_t pend_key;    // the light set's key for the next begin (wl_d3d8_cpkt_set_next, or the capture's)
    unsigned pend_mode;   // 1 kept, 2 compared
    CpktSet *last;        // the set found last (its key last_key)
    uint64_t last_key;
    uint32_t table_bytes; // (xi P3 round 2) this and the sets' table
    WlD3d8CpktStats st;
} Cpkt;
static Cpkt *g_cpk;
uint32_t wl_d3d8_cpkt_mutation;
#define CPKT_MUT(n) ((wl_d3d8_cpkt_mutation >> (n)) & 1u)

static void z4_log_reset(void) {
    g_z4.nops = g_z4.dlen = 0;
    g_z4.overflow = g_z4.has_light = g_z4.has_material = false;
    g_z4.tev = NULL;
}

static void z4_log_put(unsigned kind, unsigned key, unsigned a, unsigned b, unsigned c, unsigned d, const void *data,
                       unsigned bytes) {
    Z4LogOp *o;

    if (g_z4.nops >= Z4_LOG_OPS || g_z4.dlen + bytes > Z4_LOG_DATA) {
        g_z4.overflow = true;
        return;
    }
    o = &g_z4.op[g_z4.nops++];
    o->kind = (uint8_t)kind, o->key = (uint8_t)key, o->a = (uint8_t)a, o->b = (uint8_t)b, o->c = (uint8_t)c, o->d = (uint8_t)d;
    o->off = (uint16_t)g_z4.dlen, o->len = (uint16_t)bytes;
    if (bytes != 0) {
        memcpy(g_z4.data + g_z4.dlen, data, bytes);
        g_z4.dlen += (bytes + 3u) & ~3u;
    }
}

void d3d8_z4_log_raw(unsigned kind, unsigned a, unsigned b, unsigned c, unsigned d) {
    z4_log_put(kind, 0, a, b, c, d, NULL, 0);
}
void d3d8_z4_log_ptr(unsigned kind, unsigned n, const void *data, unsigned bytes) {
    // (texgen: n = stage | source << 8 | has-matrix << 16; fog: n = 1 when a fog is given)
    z4_log_put(kind, kind == D3D8_Z4_TEXGEN ? (n & 0xFFu) : 0u, n & 0xFFu, (n >> 8) & 0xFFu, (n >> 16) & 0xFFu, 0, data, bytes);
}
void d3d8_z4_log_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler, const WlGxTlut *tlut) {
    uint8_t buf[sizeof(WlGxTexObj) + sizeof(WlGxSampler) + sizeof(WlGxTlut)];
    unsigned n = 0;

    memcpy(buf + n, tex, sizeof *tex), n += (unsigned)sizeof *tex;
    if (sampler != NULL) {
        memcpy(buf + n, sampler, sizeof *sampler), n += (unsigned)sizeof *sampler;
    }
    if (tlut != NULL) {
        memcpy(buf + n, tlut, sizeof *tlut), n += (unsigned)sizeof *tlut;
    }
    z4_log_put(D3D8_Z4_TEX, map, map, sampler != NULL, tlut != NULL, 0, buf, n);
}
void d3d8_z4_log_tev(const WlTevProgram *p, uint32_t flags) {
    g_z4.tev = p, g_z4.tev_flags = flags; // (the last: its content copied into the program table at the draw's end)
    z4_log_put(D3D8_Z4_TEV, 0, 0, 0, 0, 0, NULL, 0);
}
void d3d8_z4_log_lighting(const WlGxDirectLighting *l) {
    g_z4.lighting = *l;
    g_z4.has_light = true;
}
void d3d8_z4_log_material(unsigned c, uint32_t rgba) {
    if (c == 0) {
        g_z4.material = rgba, g_z4.has_material = true;
    } else {
        g_z4.overflow = true; // (another colour's register: not a zone's)
    }
}

void wl_d3d8_z4_enable(bool on) {
    g_z4_enabled = on;
    if (!on) {
        d3d8_z4_cap = false;
    }
}
void wl_d3d8_z4_dry(bool on) {
    g_z4_dry = on;
}
// (xi packet runtime, slice 3: device.h, the lever zpktx's bits 1, 2 and 8)
static uint32_t g_z4_ext;
void wl_d3d8_z4_ext(uint32_t bits) {
    g_z4_ext = bits & (1u | 2u | 8u);
}
uint32_t wl_d3d8_z4_ext_get(void) {
    return g_z4_ext;
}
bool wl_d3d8_z4_rec_ilit(const WlD3d8Z4Rec *r) {
    return r != NULL && r->ilit != 0u;
}
uint32_t wl_d3d8_z4_rec_nonebound(const WlD3d8Z4Rec *r) {
    return r != NULL ? r->nonebound : 0u;
}
void wl_d3d8_z4_stats(WlD3d8Z4Stats *out) {
    *out = g_z4.st;
}
const char *wl_d3d8_z4_why_name(unsigned why) {
    static const char *const names[WL_D3D8_Z4_WHY_COUNT] = {"ok",    "unarmed", "state", "light", "range", "depth",
                                                           "eye",   "target",  "texture", "slice 3's kind"};

    return why < (unsigned)WL_D3D8_Z4_WHY_COUNT ? names[why] : "?";
}
const char *wl_d3d8_z4_nocap_name(unsigned why) {
    static const char *const names[WL_D3D8_Z4_NOCAP_COUNT] = {"made",    "refused",   "unarmed",  "overflow",
                                                              "texture", "programs",  "memory",   "no begin"};

    return why < (unsigned)WL_D3D8_Z4_NOCAP_COUNT ? names[why] : "?";
}
const char *wl_d3d8_z4_texwhy_name(unsigned kind) {
    static const char *const names[WL_D3D8_Z4_TEX_COUNT] = {"none bound", "no copy",   "back buffer", "target",
                                                           "not valid",  "no guest data", "no key"};

    return kind < (unsigned)WL_D3D8_Z4_TEX_COUNT ? names[kind] : "?";
}
unsigned wl_d3d8_z4_texwhy_last(void) {
    return g_z4.texwhy_last;
}
unsigned wl_d3d8_z4_programs(void) {
    return g_z4.nprogs;
}
static uint32_t z4raw_bytes(const WlD3d8Z4Rec *r);
static void z4raw_release(WlD3d8Z4Rec *r);
uint32_t wl_d3d8_z4_rec_bytes(const WlD3d8Z4Rec *r) {
    return r != NULL ? r->bytes + z4raw_bytes(r) : 0u;
}
static void pkt_forget_rec(const WlD3d8Z4Rec *r);
void wl_d3d8_z4_free(WlD3d8Z4Rec *r) {
    if (r != NULL && r->raw != NULL) {
        z4raw_release(r);
    }
    pkt_forget_rec(r); // (xi packet runtime: the record GX holds forgotten, so that another made at its address is not taken for it)
    free(r);
}
// every record given up by the caller: the table's programs and the lights forgotten
static void pkt_isets_clear(void);
void wl_d3d8_z4_reset(void) {
    g_z4.nprogs = 0;
    memset(g_z4.ls, 0, sizeof g_z4.ls);
    pkt_isets_clear(); // (xi packet runtime, slice 3: the instances' sets with the table's)
}

// the device's beliefs above the shadows, forgotten, so that begin calls every setter it relies on
static void z4_forget_beliefs(WlD3d8Device *dev) {
    unsigned s;

    dev->tev_last = NULL;
    for (s = 0; s < 8u; s++) {
        dev->bind_memo[s].valid = false;
    }
    dev->tg_loaded = (uint8_t)((1u << D3D8_STAGES) - 1u);
}

void wl_d3d8_z4_capture(WlD3d8Device *dev, uint64_t lskey) {
    if (!g_z4_enabled || dev == NULL) {
        return;
    }
    z4_forget_beliefs(dev);
    z4_log_reset();
    g_z4.lskey = lskey;
    g_z4.taken = NULL;
    g_z4.why_not = WL_D3D8_Z4_NOCAP_NOBEGIN;
    d3d8_z4_cap = true;
}
// begin refused (or the caller's own steps ended): no capture
void wl_d3d8_z4_abort(void) {
    d3d8_z4_cap = false;
    if (g_cpk != NULL) {
        g_cpk->cap = false;
    }
}
// the record the last begin made (the caller's from here), or NULL: *why the reason
WlD3d8Z4Rec *wl_d3d8_z4_take(unsigned *why) {
    WlD3d8Z4Rec *r = g_z4.taken;

    g_z4.taken = NULL;
    if (why != NULL) {
        *why = r != NULL ? 0u : g_z4.why_not;
    }
    d3d8_z4_cap = false;
    if (g_cpk != NULL) {
        g_cpk->cap = false;
    }
    if (r != NULL) {
        g_z4.st.made++;
    } else {
        g_z4.st.nocap[g_z4.why_not < WL_D3D8_Z4_NOCAP_COUNT ? g_z4.why_not : 0]++;
    }
    return r;
}

static int z4_program_in(WlTevProgram *tab, unsigned *n, unsigned cap, const WlTevProgram *p) {
    unsigned i;

    for (i = 0; i < *n; i++) {
        if (memcmp(&tab[i], p, sizeof *p) == 0) {
            return (int)i;
        }
    }
    if (*n >= cap) {
        return -1;
    }
    tab[*n] = *p;
    return (int)(*n)++;
}
static int z4_program(const WlTevProgram *p) {
    return z4_program_in(g_z4.prog, &g_z4.nprogs, Z4_PROGS, p);
}
// (xi P3) a record's program: the characters' table for an indexed record's
static inline const WlTevProgram *z4_prog_of(const WlD3d8Z4Rec *r) {
    return r->indexed ? &g_cpk->prog[r->prog] : &g_z4.prog[r->prog];
}

static Z4Light *z4_light_find(uint64_t key, bool used_range, bool vtx_material, bool has_color) {
    unsigned i;

    for (i = 0; i < Z4_LS; i++) {
        Z4Light *l = &g_z4.ls[i];

        if (l->valid && l->key == key && l->used_range == used_range && l->vtx_material == vtx_material &&
            l->has_color == has_color) {
            return l;
        }
    }
    return NULL;
}

static Z4Light *z4_light_slot(uint64_t key, bool used_range, bool vtx_material, bool has_color) {
    Z4Light *l = z4_light_find(key, used_range, vtx_material, has_color);
    unsigned i;

    if (l != NULL) {
        return l;
    }
    l = &g_z4.ls[0];
    for (i = 0; i < Z4_LS; i++) {
        if (!g_z4.ls[i].valid) {
            return &g_z4.ls[i];
        }
        l = g_z4.ls[i].stamp < l->stamp ? &g_z4.ls[i] : l;
    }
    return l;
}

// begin's end, for a capture and for the dry check's account of begin's own sends
static void z4_note(WlD3d8Device *dev, const WlD3d8External *x, const D3d8Combine *comb, const D3d8FfDraw *ffd, bool lit,
                    bool used_range, bool ortho, float fn, float ffar, float pos[3][4], float proj[4][4]) {
    bool capture = d3d8_z4_cap;
    // (xi P3) the capture a character group's: an indexed external draw (wl_d3d8_cpkt_capture)
    const bool ix = capture && g_cpk != NULL && g_cpk->cap;
    unsigned s, i, bytes = 0, kept[Z4_LOG_OPS], nk = 0;
    WlD3d8Z4Rec *r;
    uint8_t *w;
    int prog;
    bool armed, tfp = false, inst_lit;
    uint8_t nonebound = 0;

    if (!capture && !g_z4_dry) {
        return;
    }
    d3d8_z4_cap = false;
    if (g_z4_dry) {
        struct WlD3d8Z4SentS *o = &g_z4.bsent;

        memcpy(o->pos, pos, sizeof o->pos), memcpy(o->proj, proj, sizeof o->proj);
        o->ortho = ortho, o->lit = lit && ffd->gx_lit, o->fog = d3d8_fog_table(dev), o->fog_near = fn, o->fog_far = ffar;
        memset(&o->lighting, 0, sizeof o->lighting);
        if (o->lit) {
            o->lighting = ffd->lighting;
        }
        o->material = ffd->material, o->eye = ffd->eye, o->tag = ext_direct_tag();
        for (s = 0; s < D3D8_STAGES; s++) {
            o->texkeys[s] = (comb->looked & (1u << s)) != 0 && comb->textures[s] != NULL ? comb->textures[s]->key : 0u;
        }
        d3d8_fog_held(&o->fog_type_held, o->fog_held);
        d3d8_fog_sent(o->fog_levels, &o->fog_rgba);
        o->tfactor = g_z4.tev != NULL ? g_z4.tev->preload[WL_TEV_REG2] : 0u; // (the program begin applied: comb's may be the statecache's)
    }
    if (!capture) {
        return;
    }
    if (g_cpk != NULL) {
        g_cpk->cap = false;
    }
    // (a point light's choice is the draw's box's in the world's space, a stencil's plan its own: neither is kept)
    // (xi brightvtx: nor a half the vertices took, theirs under this world-view: a run checks the range alone)
    // (xi packet runtime, slice 3, zpktx 1: such a light set is the instance's; the record is kept without it, its set made at the
    // runtime's run, wl_d3d8_pkt_draw)
    inst_lit = lit && ffd->gx_lit && (ffd->pl_kept != 0 || ffd->pl_dropped != 0 || ffd->point || ffd->by_vtx);
    armed = x->direct && dev->rs[WL_D3D8_RS_STENCILENABLE] == 0 && dev->vs == NULL &&
            (!lit || (ffd->gx_lit && !ffd->pt_pending && (!inst_lit || (g_z4_ext & 1u) != 0u)));
    if (ix) {
        // (xi P3: a character group's, read by index from the caller's arrays: not gathered, no colour words a vertex, no stencil
        // plan; lit by GX with a set of its own (no point light's choice, no vertex's material). Its vertex shader is the whole
        // path's declaration of the characters' streams (gfx_gx.c decl_of), the fixed function's as every shader of this device
        // is: begin's state under it is the declaration's registers and types, which the caller's key holds (cpkt_key's GfxVsKey).
        // c265: the zone's "no vertex shader" asked here left every character capture unarmed)
        const unsigned u = x->direct                                                ? WL_D3D8_CPKT_UNARM_DIRECT
                           : g_ext.gather                                           ? WL_D3D8_CPKT_UNARM_GATHER
                           : g_ext.ncolors != 0u                                    ? WL_D3D8_CPKT_UNARM_COLORS
                           : dev->rs[WL_D3D8_RS_STENCILENABLE] != 0                 ? WL_D3D8_CPKT_UNARM_STENCIL
                           : !lit                                                   ? WL_D3D8_CPKT_UNARM_COUNT
                           : !ffd->gx_lit                                           ? WL_D3D8_CPKT_UNARM_PROCESSOR
                           : ffd->pt_pending                                        ? WL_D3D8_CPKT_UNARM_PENDING
                           : ffd->pl_kept != 0 || ffd->pl_dropped != 0 || ffd->point ? WL_D3D8_CPKT_UNARM_POINT
                           : ffd->by_vtx                                            ? WL_D3D8_CPKT_UNARM_BYVTX
                           : ffd->vtx_material                                      ? WL_D3D8_CPKT_UNARM_MATERIAL
                           : g_ext.palette && g_ext.pal_mats != 0u                  ? WL_D3D8_CPKT_UNARM_PALCOLOR
                                                                                    : WL_D3D8_CPKT_UNARM_COUNT;

        armed = u == WL_D3D8_CPKT_UNARM_COUNT;
        if (!armed) {
            g_cpk->st.unarmed[u]++;
        }
    }
    if (!armed) {
        g_z4.why_not = WL_D3D8_Z4_NOCAP_UNARMED;
        return;
    }
    if (g_z4.overflow || g_z4.tev == NULL || (lit && ffd->gx_lit && (!g_z4.has_light || (!ffd->vtx_material && !g_z4.has_material)))) {
        g_z4.why_not = WL_D3D8_Z4_NOCAP_OVERFLOW;
        return;
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        const D3d8Texture *t = comb->textures[s];

        if ((comb->looked & (1u << s)) != 0 && (t == NULL || !t->valid || t->data_va == 0 || t->key == 0)) {
            unsigned k = t == NULL ? (dev->tex_bound[s] ? WL_D3D8_Z4_TEX_MISSING : WL_D3D8_Z4_TEX_NONE)
                         : t == dev->x.back_tex ? WL_D3D8_Z4_TEX_BACK
                         : t->x.target          ? WL_D3D8_Z4_TEX_TARGET
                         : !t->valid            ? WL_D3D8_Z4_TEX_INVALID
                         : t->data_va == 0      ? WL_D3D8_Z4_TEX_NODATA
                                                : WL_D3D8_Z4_TEX_NOKEY;

            if (k == WL_D3D8_Z4_TEX_NONE && ((g_z4_ext & 2u) != 0u || ix)) {
                // (xi P3: a character group's too, its tag holding the stage's texture, none: the walk's groups before a texture,
                // stage 0 enabled with no texture bound)
                // (xi packet runtime, slice 3, zpktx 2: no texture bound to a stage the program reads; begin's GX state for it is
                // its own, no map loaded and combine passing CURRENT on: kept, the stage's touch left out at a run)
                nonebound = (uint8_t)(nonebound | (1u << s));
                continue;
            }
            g_z4.why_not = WL_D3D8_Z4_NOCAP_TEXTURE;
            g_z4.texwhy_last = k, g_z4.st.texwhy[k]++;
            return;
        }
    }
    {
        // (the texture factor is the draw's: the program kept has REG2's preload zero, and the run puts the draw's in)
        WlTevProgram pk = *g_z4.tev;

        tfp = (pk.preload_mask & (1u << WL_TEV_REG2)) != 0 && pk.preload[WL_TEV_REG2] == d3d8_gx_rgba(dev->rs[WL_D3D8_RS_TEXTUREFACTOR]);
        if (tfp) {
            pk.preload[WL_TEV_REG2] = 0u;
        }
        prog = ix ? z4_program_in(g_cpk->prog, &g_cpk->nprogs, CPKT_PROGS, &pk) : z4_program(&pk);
    }
    if (prog < 0) {
        g_z4.why_not = WL_D3D8_Z4_NOCAP_PROGRAMS;
        return;
    }
    // the log compacted: of ops of one kind and key (a texture's map, a generator's stage) the last, in the order of
    // the lasts (a second combine, begin's after its half changed, made the first's void); the lighting, material,
    // viewport, scissor and matrices are not in it
    for (i = 0; i < g_z4.nops; i++) {
        unsigned j;
        bool later = false;

        for (j = i + 1u; j < g_z4.nops && !later; j++) {
            later = g_z4.op[j].kind == g_z4.op[i].kind && g_z4.op[j].key == g_z4.op[i].key;
        }
        if (!later) {
            kept[nk++] = i;
            bytes += (unsigned)sizeof(Z4Op) + ((g_z4.op[i].len + 3u) & ~3u);
        }
    }
    r = (WlD3d8Z4Rec *)calloc(1, sizeof *r + bytes);
    if (r == NULL) {
        g_z4.why_not = WL_D3D8_Z4_NOCAP_MEMORY;
        return;
    }
    r->bytes = (uint32_t)(sizeof *r + bytes), r->ops_bytes = bytes;
    w = r->ops;
    for (i = 0; i < nk; i++) {
        const Z4LogOp *o = &g_z4.op[kept[i]];
        Z4Op h;

        memset(&h, 0, sizeof h);
        h.kind = o->kind, h.a = o->a, h.b = o->b, h.c = o->c, h.d = o->d, h.len = o->len;
        if (o->kind == D3D8_Z4_TEV) {
            h.a = (uint8_t)prog, h.b = tfp; // (b: REG2 is the draw's texture factor, which a run puts in)
        }
        memcpy(w, &h, sizeof h), w += sizeof h;
        if (o->len != 0) {
            memcpy(w, g_z4.data + o->off, o->len);
            if (o->kind == D3D8_Z4_FOG && o->len >= sizeof(WlGxDirectFog)) {
                WlGxDirectFog f;

                memcpy(&f, w, sizeof f);
                f.near = f.far = 0.0f; // (this draw's planes are the run's own)
                f.start = f.end = 0.0f, f.rgba = 0u; // (its levels and colour too: the draw's values, wave 6 C2)
                memcpy(w, &f, sizeof f);
            }
        }
        w += (o->len + 3u) & ~3u;
    }
    r->fogged = false;
    for (i = 0; i < nk; i++) {
        r->fogged = r->fogged || (g_z4.op[kept[i]].kind == D3D8_Z4_FOG && g_z4.op[kept[i]].len != 0);
    }
    r->lit = lit && ffd->gx_lit, r->eye = ffd->eye, r->ortho = ortho, r->vtx_material = ffd->vtx_material;
    r->has_color = x->has_color, r->used_range = used_range, r->half = ffd->half;
    r->d_normal = g_ext.d_normal, r->d_color = g_ext.d_color, r->d_stages = g_ext.d_stages, r->d_words = g_ext.d_words;
    r->tg = dev->tg_loaded, r->sent = (uint8_t)g_ext.sent, r->looked = comb->looked, r->tag = ext_direct_tag(), r->prog = (uint32_t)prog;
    if (ix) {
        // (xi P3: its arrays the run's; its vertex list the segment's, called under this layout's shape)
        r->indexed = 1u;
        r->shape = wl_gx_direct_list_shape();
        r->d_normal = r->d_color = r->d_stages = 0u, r->d_words = 0u, r->tag = 0u;
        g_cpk->st.captured++;
        if (g_ext.palette && g_ext.pal_shape >= 0) {
            // (xi P3 step 3: a palette draw's: its layout the matrix byte's, its arrays the bind columns, its lists the caller's)
            r->pal = (uint8_t)(1 + g_ext.pal_shape);
            g_cpk->st.pal_captured++;
        }
    }
    r->tfp = tfp;
    r->ilit = inst_lit ? 1u : 0u, r->nonebound = nonebound;
    memcpy(r->c_lo, x->color_lo, sizeof r->c_lo), memcpy(r->c_hi, x->color_hi, sizeof r->c_hi);
    for (s = 0; s < D3D8_STAGES; s++) {
        const D3d8Texture *t = (comb->looked & (1u << s)) != 0 ? comb->textures[s] : NULL;

        r->tex[s].t = (D3d8Texture *)t;
        if (t != NULL) {
            r->tex[s].key = t->key;
            r->tex[s].img[0] = t->image, r->tex[s].img[1] = t->alpha_image, r->tex[s].img[2] = t->tlut_entries;
        }
    }
    if (r->lit && !r->ilit && !ix) { // (xi P3: an indexed record's set the characters' table's: cpkt_note)
        Z4Light *l = z4_light_slot(g_z4.lskey, used_range, ffd->vtx_material, x->has_color);

        memset(l, 0, sizeof *l);
        l->valid = true, l->key = g_z4.lskey, l->stamp = ++g_z4.clock, l->ver = g_z4.clock;
        l->used_range = used_range, l->half_fast = g_z3.half_fast, l->eye = ffd->eye, l->half = ffd->half;
        l->vtx_material = ffd->vtx_material, l->has_color = x->has_color;
        memcpy(l->lh_a, g_z3.lh_a, sizeof l->lh_a), memcpy(l->lh_b, g_z3.lh_b, sizeof l->lh_b);
        memcpy(l->c_lo, x->color_lo, sizeof l->c_lo), memcpy(l->c_hi, x->color_hi, sizeof l->c_hi);
        l->lighting = g_z4.lighting, l->material = g_z4.has_material ? g_z4.material : ffd->material;
    }
    g_z4.taken = r;
    g_z4.why_not = 0;
}

// the dry check: the ops of two records (one kept, one begin's own log of the same draw just made) the same, to the byte
bool wl_d3d8_z4_same_ops(const WlD3d8Z4Rec *a, const WlD3d8Z4Rec *b) {
    return a != NULL && b != NULL && a->ops_bytes == b->ops_bytes &&
           memcmp(a->ops, b->ops, a->ops_bytes) == 0 && a->lit == b->lit && a->tag == b->tag && a->prog == b->prog &&
           a->tg == b->tg && a->looked == b->looked && a->d_words == b->d_words;
}

enum { RAW_SPLIT_MAX = 2048u }; // (xi packet runtime: the most bytes of a list split; c216's lists were 200-500 bytes)
// ----------------------------------------------------------------------------------------------------------------------
// (xi W5-1, 2026-11-25; docs/wii/zone-raw-design.md, the spike) A record's state as a raw GX display list. Made from the
// FIFO bytes of the capture draw (wl_gx_direct_raw_*, gx_raw.h's filter), called in place of the record's setters at a run:
// the list holds every register the capture's begin wrote but the draw's own (the matrices, the lights and channels, the
// fog, the texture factor), which a run loads through the shadowed setters as before. The direct layer forgets the shadows
// of what a list wrote behind them (wl_gx_direct_raw_state), so that the next draw that is not a raw one writes all it sets.
// ----------------------------------------------------------------------------------------------------------------------
typedef struct Z4Raw {
    WlGxDirectRaw list;
    WlGxDirectLayout layout;
    uint32_t frame;      // the GX frame that last called it (0: none yet)
    struct Z4Raw *next;  // the retire list's link: a released list waits there in its own memory, so that nothing can fail to queue it
    // (xi packet runtime, slice 2) the list split: its program list and each map's (the store's, shared by their bytes); the whole
    // list then not kept (list.data NULL). mmask: bit n, m[n] held
    WlPktList *p, *m[8];
    uint8_t mmask;
    // (xi P3 step 3) the list writes the matrix indices (CP 0x30 and XF 0x1018: GX_PNMTX0 current again after a palette's draw, as
    // the whole path's layout would set it)
    uint8_t matidx;
} Z4Raw;
static struct {
    bool armed, use, last, pending;
    uint32_t from;
    Z4Raw *retire;
    WlD3d8Z4RawStats st;
} g_z4r;

// (xi packet runtime, slice 2) the program and map lists' store (gx_pkt.h): on, a compiled list is split and kept there. The store, the
// split's buffers and the proof's register files are the heap's (made when the split is armed: nothing of it in MEM1's statics)
typedef struct Z4Split {
    WlPktStore store;
    uint8_t pbuf[RAW_SPLIT_MAX + 32u], mbuf[8][RAW_SPLIT_MAX + 32u];
    struct WlGxRegs *v; // (the proof's two register files, made when it is asked: wl_gx_raw_split_verify)
} Z4Split;
static struct {
    bool on, verify;
    Z4Split *x;
    WlD3d8Z4SplitStats st;
} g_z4s;

void wl_d3d8_z4raw_arm(bool on) {
    g_z4r.armed = on;
}
void wl_d3d8_z4raw_use(bool on) {
    g_z4r.use = on;
}
bool wl_d3d8_z4raw_used(void) {
    return g_z4r.last;
}
bool wl_d3d8_z4raw_has(const WlD3d8Z4Rec *r) {
    return r != NULL && r->raw != NULL;
}
void wl_d3d8_z4raw_stats(WlD3d8Z4RawStats *out) {
    *out = g_z4r.st;
}
const char *wl_d3d8_z4raw_why_name(unsigned why) {
    return wl_gx_raw_why_name(why);
}

// (xi P3 step 3) whether a filtered list (wl_gx_raw_filter's: NOPs, BP, CP and XF loads) writes the matrix indices: CP 0x30 and an XF
// load over 0x1018
static bool z4raw_matidx(const WlGxDirectRaw *l) {
    const uint8_t *p = (const uint8_t *)l->data;
    uint32_t at = 0;
    bool cp = false, xf = false;

    while (p != NULL && at < l->bytes) {
        const uint8_t op = p[at];

        if (op == 0x00u) {
            at++;
        } else if (op == 0x61u) {
            at += 5u;
        } else if (op == 0x08u && l->bytes - at >= 6u) {
            cp = cp || p[at + 1u] == 0x30u;
            at += 6u;
        } else if (op == 0x10u && l->bytes - at >= 5u) {
            const uint32_t head = (uint32_t)p[at + 1u] << 24 | (uint32_t)p[at + 2u] << 16 | (uint32_t)p[at + 3u] << 8 | p[at + 4u];
            const uint32_t address = head & 0xFFFFu, count = ((head >> 16) & 15u) + 1u;

            xf = xf || (address <= 0x1018u && address + count > 0x1018u);
            at += 5u + 4u * count;
        } else {
            break; // (not a filtered list's: read as writing none)
        }
    }
    return cp && xf;
}

static uint32_t z4raw_bytes(const WlD3d8Z4Rec *r) {
    return r->raw != NULL ? (uint32_t)sizeof *r->raw + r->raw->list.bytes : 0u; // (a split one's lists: the store's, counted there)
}

// lists GX may still read are given back once its frame is retired
static void z4raw_drain(void) {
    Z4Raw **pp = &g_z4r.retire;

    while (*pp != NULL) {
        Z4Raw *n = *pp;

        if (wl_gx_frame_retired(n->frame)) {
            *pp = n->next;
            wl_gx_direct_raw_free(&n->list);
            free(n);
        } else {
            pp = &n->next;
        }
    }
}

// (xi packet runtime, C1) a released list is freed once GX has retired the frame that last called it, and at the latest the frame
// current when it is released: a call that stamped nothing (a runtime that CALLs the list without this file's run) cannot leave GX
// reading freed memory. It waits in its own memory (no allocation to fail, as the old retire node's calloc could, near the MEM2 floor)
static void z4raw_release(WlD3d8Z4Rec *r) {
    Z4Raw *w = r->raw;
    const uint32_t now = wl_gx_frame_index();
    unsigned k;

    r->raw = NULL;
    z4raw_drain();
    if (w->p != NULL) {
        // (xi packet runtime: a split record's lists given back to the store, which frees each, its last record gone, once GX has
        // retired the later of the frame that last called it and this one: C1; the node itself GX never reads)
        wl_pkt_list_unref(&g_z4s.x->store, w->p, now);
        for (k = 0; k < 8u; k++) {
            if (w->mmask & (1u << k)) {
                wl_pkt_list_unref(&g_z4s.x->store, w->m[k], now);
            }
        }
        wl_pkt_store_drain(&g_z4s.x->store, false);
        free(w);
        g_z4r.st.freed_late++;
        return;
    }
    if (w->frame < now) {
        w->frame = now;
    }
    w->next = g_z4r.retire;
    g_z4r.retire = w;
    g_z4r.st.freed_late++;
}

// (xi packet runtime, slice 2; docs/wii/packet-runtime-design.md 3.1) the store of program and map lists
void wl_d3d8_z4raw_split(bool on, uint32_t cap_bytes, bool verify) {
    if (g_z4s.x == NULL && on) {
        g_z4s.x = (Z4Split *)calloc(1, sizeof *g_z4s.x);
        if (g_z4s.x == NULL) {
            return; // (no room: the records keep their whole lists)
        }
        wl_pkt_store_init(&g_z4s.x->store, cap_bytes);
    }
    if (g_z4s.x != NULL) {
        g_z4s.x->store.cap = cap_bytes;
    }
    g_z4s.on = on && g_z4s.x != NULL, g_z4s.verify = verify;
}

void wl_d3d8_z4raw_split_stats(WlD3d8Z4SplitStats *out) {
    WlPktStoreStats ps;
    unsigned k;

    *out = g_z4s.st;
    if (g_z4s.x == NULL) {
        return;
    }
    wl_pkt_store_stats(&g_z4s.x->store, &ps);
    for (k = 0; k < 2u; k++) {
        out->made[k] = ps.made[k], out->shared[k] = ps.shared[k], out->lists[k] = ps.lists[k], out->bytes[k] = ps.bytes[k];
    }
    out->given_up = ps.given_up, out->freed = ps.freed, out->refused_cap = ps.refused_cap, out->refused_memory = ps.refused_memory;
    out->peak_bytes = ps.peak_bytes, out->retiring = ps.retiring, out->cap = g_z4s.x->store.cap;
}

// a compiled list split into its program and map lists, each kept in the store (one held of the same bytes taken); the whole list
// then given back (no GX frame has called it yet). Refused (the split's own reason, or the store's cap or memory): the record keeps
// its whole list, as before
static void z4raw_split(Z4Raw *w) {
    Z4Split *x = g_z4s.x;
    uint8_t *const mo[8] = {x->mbuf[0], x->mbuf[1], x->mbuf[2], x->mbuf[3], x->mbuf[4], x->mbuf[5], x->mbuf[6], x->mbuf[7]};
    WlGxRawSplit info;
    WlPktList *p, *m[8] = {NULL};
    unsigned why, k;

    if (w->list.bytes > RAW_SPLIT_MAX) {
        g_z4s.st.whole_kept[WL_GX_RAW_SPLIT_ROOM]++;
        return;
    }
    why = wl_gx_raw_split((const uint8_t *)w->list.data, w->list.bytes, x->pbuf, sizeof x->pbuf, mo, RAW_SPLIT_MAX + 32u, &info);
    if (why != WL_GX_RAW_SPLIT_OK) {
        g_z4s.st.whole_kept[why < 4u ? why : WL_GX_RAW_SPLIT_BAD]++;
        return;
    }
    if (g_z4s.verify && (x->v != NULL || (x->v = (struct WlGxRegs *)calloc(2, sizeof *x->v)) != NULL)) {
        const uint8_t *mc[8];
        for (k = 0; k < 8u; k++) {
            mc[k] = mo[k];
        }
        g_z4s.st.verified++;
        if (!wl_gx_raw_split_verify((const uint8_t *)w->list.data, w->list.bytes, x->pbuf, info.p_bytes, mc, info.m_bytes, &x->v[0],
                                    &x->v[1])) {
            g_z4s.st.verify_failed++;
            g_z4s.st.whole_kept[WL_GX_RAW_SPLIT_BAD]++;
            return;
        }
    }
    p = wl_pkt_list_intern(&x->store, x->pbuf, info.p_bytes, 0u);
    for (k = 0; p != NULL && k < 8u; k++) {
        if (info.maps & (1u << k)) {
            m[k] = wl_pkt_list_intern(&x->store, x->mbuf[k], info.m_bytes[k], 1u);
            if (m[k] == NULL) {
                break;
            }
        }
    }
    if (p == NULL || k < 8u) {
        const uint32_t now = wl_gx_frame_index();
        wl_pkt_list_unref(&x->store, p, now);
        for (k = 0; k < 8u; k++) {
            wl_pkt_list_unref(&x->store, m[k], now);
        }
        g_z4s.st.whole_kept[0]++; // (the store's cap, or memory)
        return;
    }
    w->p = p;
    for (k = 0; k < 8u; k++) {
        w->m[k] = m[k];
    }
    w->mmask = info.maps;
    g_z4r.st.list_bytes -= w->list.bytes;
    wl_gx_direct_raw_free(&w->list); // (data NULL: the split's lists are the record's state now)
    w->list.pe = info.pe;
    g_z4s.st.split++;
}

// after wl_d3d8_z4_capture: the direct layer's shadows forgotten (every setter of the capture's begin then writes), the ring
// marked
void wl_d3d8_z4raw_begin(void) {
    g_z4r.pending = false;
    if (!g_z4r.armed || !g_z4_enabled || !d3d8_z4_cap || !wl_gx_direct_raw_available()) {
        return;
    }
    g_z4r.st.begun++;
    wl_gx_direct_raw_forget_all();
    g_z4r.from = wl_gx_direct_raw_mark();
    g_z4r.pending = g_z4r.from != 0u;
    g_z4r.st.no_mark += g_z4r.from == 0u;
}

// after the capture draw's list call: the span read, filtered and kept in the record
void wl_d3d8_z4raw_compile(WlD3d8Z4Rec *r) {
    const uint8_t *p, *end;
    WlGxDirectLayout layout;
    WlGxDirectRaw list;
    uint32_t to, missing = 0, span = 0;
    bool have_layout = false;
    unsigned why;
    Z4Raw *w;

    if (!g_z4r.pending) {
        return;
    }
    g_z4r.pending = false;
    if (r == NULL || r->raw != NULL) {
        return;
    }
    to = wl_gx_direct_raw_mark();
    if (to == 0u) {
        g_z4r.st.no_mark++;
        return;
    }
    for (p = r->ops, end = r->ops + r->ops_bytes; p < end;) {
        Z4Op h;

        memcpy(&h, p, sizeof h);
        if (h.kind == D3D8_Z4_LAYOUT && h.len >= sizeof layout) {
            memcpy(&layout, p + sizeof h, sizeof layout);
            have_layout = true;
        }
        p += sizeof h + ((h.len + 3u) & ~3u);
    }
    if (!have_layout || !(r->indexed ? wl_gx_direct_raw_layout_ok_indexed(&layout) : wl_gx_direct_raw_layout_ok(&layout))) {
        g_z4r.st.layout_refused++;
        return;
    }
    z4raw_drain();
    if (g_z4s.x != NULL) {
        wl_pkt_store_drain(&g_z4s.x->store, false); // (the split's lists given up, freed once GX retired their frames)
    }
    // (xi P3: an indexed record's span with the arrays' bases and the vertex cache's invalidates left out: gx_raw.h's indexed filter)
    why = r->indexed ? wl_gx_direct_raw_compile_indexed(g_z4r.from, to, r->tfp != 0, &list, &missing, &span)
                     : wl_gx_direct_raw_compile(g_z4r.from, to, r->tfp != 0, &list, &missing, &span);
    g_z4r.st.span_max = span > g_z4r.st.span_max ? span : g_z4r.st.span_max;
    if (why != WL_GX_RAW_OK) {
        g_z4r.st.why[why < WL_D3D8_Z4RAW_WHYS ? why : 0]++;
        if (why != WL_GX_RAW_INCOMPLETE && missing != 0u) {
            unsigned k;

            for (k = 0; k < 8u && g_z4r.st.refs[k].n != 0u && (g_z4r.st.refs[k].ref != missing || g_z4r.st.refs[k].why != why); k++) {
            }
            if (k < 8u) {
                g_z4r.st.refs[k].ref = missing, g_z4r.st.refs[k].why = why, g_z4r.st.refs[k].n++;
            } else {
                g_z4r.st.refs_other++;
            }
        }
        if (why == WL_GX_RAW_INCOMPLETE && g_z4r.st.first_missing == 0u) {
            g_z4r.st.first_missing = missing | 0x80000000u;
        }
        return;
    }
    w = (Z4Raw *)calloc(1, sizeof *w);
    if (w == NULL) {
        wl_gx_direct_raw_free(&list);
        return;
    }
    w->list = list;
    w->layout = layout;
    w->matidx = z4raw_matidx(&list) ? 1u : 0u;
    r->raw = w;
    g_z4r.st.compiled++;
    g_z4r.st.list_bytes += list.bytes;
    if (g_z4s.on) {
        z4raw_split(w);
    }
}

// a run's state as the record's list: the list called (the layout's host side set, the shadows it wrote behind forgotten),
// then the draw's own fog and texture factor. false: nothing sent (the record's setters follow)
static bool z4raw_run(WlD3d8Z4Rec *r, float fn, float ffar, const WlD3d8Z4Per *per);

static uint32_t g_pkt_model_reg2; // (the packet runtime's model: the REG2 GX holds, for z4_replay's mode 2)
// mode: 0 every setter; 1 the fog alone (a raw list holds the rest); 2 every setter but the fog, the program's REG2 as kept (0
// with `tfp`: the packet runtime's model of a record's lists, the runtime loading the fog and the texture factor itself)
static void z4_replay(WlD3d8Z4Rec *r, float fn, float ffar, const WlD3d8Z4Per *per, unsigned mode) {
    const uint8_t *p = r->ops, *end = r->ops + r->ops_bytes;
    const bool fog_only = mode == 1u;

    while (p < end) {
        Z4Op h;
        const uint8_t *d;

        memcpy(&h, p, sizeof h);
        d = p + sizeof h;
        p = d + ((h.len + 3u) & ~3u);
        if ((fog_only && h.kind != D3D8_Z4_FOG) || (mode == 2u && h.kind == D3D8_Z4_FOG)) {
            continue; // (xi W5-1: a raw list holds the rest; the fog is the draw's)
        }
        if ((Z4_MUT(5) && h.kind == D3D8_Z4_TEX) || (Z4_MUT(6) && (h.kind == D3D8_Z4_BLEND || h.kind == D3D8_Z4_BLEND_EX ||
                                                                h.kind == D3D8_Z4_FOG || h.kind == D3D8_Z4_ZMODE))) {
            continue; // (the tests' mutations: a record's binds, its raster not replayed)
        }
        switch (h.kind) {
        case D3D8_Z4_TEX: {
            WlGxTexObj obj;
            WlGxSampler smp;
            WlGxTlut tl;
            unsigned n = (unsigned)sizeof obj;

            memcpy(&obj, d, sizeof obj);
            if (h.b != 0) {
                memcpy(&smp, d + n, sizeof smp), n += (unsigned)sizeof smp;
            }
            if (h.c != 0) {
                memcpy(&tl, d + n, sizeof tl);
            }
            (wl_gx_direct_texture)(h.a, &obj, h.b != 0 ? &smp : NULL, h.c != 0 ? &tl : NULL);
            break;
        }
        case D3D8_Z4_TEV: {
            WlTevProgram pk = r->indexed ? g_cpk->prog[h.a] : g_z4.prog[h.a]; // (xi P3: an indexed record's, the characters' table)

            // (the program as begin makes it: REG2 the draw's texture factor)
            if (h.b != 0 && !Z4_MUT(7) && mode != 2u) {
                pk.preload[WL_TEV_REG2] = d3d8_gx_rgba(per->tfactor);
            } else if (h.b != 0 && mode == 2u) {
                pk.preload[WL_TEV_REG2] = g_pkt_model_reg2; // (xi packet runtime's model: REG2 as GX holds it)
            }
            g_z4.run_tf = pk.preload[WL_TEV_REG2];
            (wl_tev_apply_unchecked_ex)(&pk, WL_TEV_APPLY_CHANGES);
            break;
        }
        case D3D8_Z4_ZMODE: (wl_gx_direct_zmode)(h.a != 0, (WlGxCompare)h.b, h.c != 0); break;
        case D3D8_Z4_ZEARLY: (wl_gx_direct_zcompare_early)(h.a != 0); break;
        case D3D8_Z4_ALPHA: (wl_gx_direct_alpha_compare)((WlGxCompare)h.a, h.b); break;
        case D3D8_Z4_BLEND: (wl_gx_direct_blend)((WlGxBlendMode)h.a, (WlGxBlendFactor)h.b, (WlGxBlendFactor)h.c); break;
        case D3D8_Z4_BLEND_EX:
            (wl_gx_direct_blend_ex)((WlGxBlendMode)h.a, (WlGxBlendFactor)h.b, (WlGxBlendFactor)h.c, (WlGxLogicOp)h.d);
            break;
        case D3D8_Z4_CUPD: (wl_gx_direct_color_update)(h.a != 0, h.b != 0); break;
        case D3D8_Z4_CULL: (wl_gx_direct_cull)((WlGxCull)h.a); break;
        case D3D8_Z4_DITHER: (wl_gx_direct_dither)(h.a != 0); break;
        case D3D8_Z4_FOG:
            if (h.len >= sizeof(WlGxDirectFog)) {
                WlGxDirectFog f;

                memcpy(&f, d, sizeof f);
                if (!Z4_MUT(3)) {
                    f.near = fn, f.far = ffar;
                }
                if (!Z4_MUT(7)) {
                    d3d8_raster_fog_shape(&f, per->fog_start, per->fog_end, per->fog_density);
                    f.rgba = d3d8_gx_rgba(per->fog_color);
                }
                d3d8_raster_fog_set(&f);
            } else {
                d3d8_raster_fog_set(NULL);
            }
            break;
        case D3D8_Z4_LAYOUT: {
            WlGxDirectLayout l;

            memcpy(&l, d, sizeof l);
            (wl_gx_direct_layout)(&l);
            break;
        }
        case D3D8_Z4_TEXGEN: {
            float m[2][4];

            memcpy(m, d, sizeof m);
            (wl_gx_direct_texgen)(h.a, (WlGxDirectTexSource)h.b, h.c != 0 ? (const float (*)[4])m : NULL);
            break;
        }
        default: break;
        }
    }
}

static bool z4raw_run(WlD3d8Z4Rec *r, float fn, float ffar, const WlD3d8Z4Per *per) {
    Z4Raw *w = r->raw;
    const uint32_t tf = d3d8_gx_rgba(per->tfactor);

    if (!g_z4r.use || w == NULL || Z4_MUT(5) || Z4_MUT(6)) {
        return false;
    }
    if (w->p != NULL) {
        // (xi packet runtime: a split record's state, its program list as the raw list (the shadows it wrote behind forgotten, its
        // pipe control the REG2 sync's), then its map lists: the shadows they write behind are forgotten already)
        const WlGxDirectRaw pr = {w->p->data, w->p->bytes, w->list.pe};
        unsigned k;

        if (!wl_gx_direct_raw_state(&pr, &w->layout)) {
            g_z4r.st.fell_back++;
            return false;
        }
        for (k = 0; k < 8u; k++) {
            if (w->mmask & (1u << k)) {
                wl_pkt_call(w->m[k]->data, w->m[k]->bytes);
            }
        }
    } else if (!wl_gx_direct_raw_state(&w->list, &w->layout)) {
        g_z4r.st.fell_back++;
        return false;
    }
    w->frame = wl_gx_frame_index();
    z4_replay(r, fn, ffar, per, 1u); // (the fog: its type, planes, levels and colour, the draw's)
    if (r->tfp != 0u && !Z4_MUT(7)) {
        // (tevregsync's sync written as the list's own pipe control, not libogc's copy of the draw before's: its z compare
        // location may be another; wl_gx_direct_raw_preload. A split record's: its program list's, kept in list.pe)
        (void)wl_gx_direct_raw_preload(&w->list, WL_TEV_REG2, tf);
    }
    g_z4.run_tf = r->tfp != 0u ? tf : z4_prog_of(r)->preload[WL_TEV_REG2];
    g_z4r.last = true;
    g_z4r.st.runs++;
    return true;
}

static bool z4_refuse(unsigned w, unsigned *why) {
    if (why != NULL) {
        *why = w;
    }
    g_z4.st.refused[w < WL_D3D8_Z4_WHY_COUNT ? w : 0]++;
    return false;
}

// The record run for a draw: `world` its world, `lskey` its light set (0: unlit, or none known), `x` its entry's box and
// colour range. true: begun as begin would have (a direct draw open: its list is called, then wl_d3d8_external_end);
// false (*why): nothing of the record sent, and the caller begins the draw as ever (a refusal after the device's steps
// leaves the world set and a draw counted, as the run again's: begin takes it from there)
bool wl_d3d8_z4_run(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8External *x, const float world[16], uint64_t lskey,
                    const WlD3d8Z4Per *per, unsigned *why) {
    D3D8_PKT_GUARD(dev);
    WlD3d8Z4Per own;
    float mat[16], wv[16], nwv[9], alpha = 0.0f, beta = 0.0f, fn = 0.0f, ffar = 1.0f, pos[3][4], proj[4][4], bias;
    bool ortho = false, eye = false;
    Z4Light *ls = NULL;
    unsigned s;

    if (why != NULL) {
        *why = WL_D3D8_Z4_OK;
    }
    if (dev == NULL || r == NULL || x == NULL || world == NULL || !g_z4_enabled || g_ext.open || !x->direct) {
        return z4_refuse(WL_D3D8_Z4_UNARMED, why);
    }
    if (per == NULL) {
        own.fog_start = d3d8_f(dev->rs[WL_D3D8_RS_FOGSTART]), own.fog_end = d3d8_f(dev->rs[WL_D3D8_RS_FOGEND]);
        own.fog_density = d3d8_f(dev->rs[WL_D3D8_RS_FOGDENSITY]);
        own.fog_color = dev->rs[WL_D3D8_RS_FOGCOLOR], own.tfactor = dev->rs[WL_D3D8_RS_TEXTUREFACTOR];
        per = &own;
    }
    if (!dev->frame_open || dev->gx_dirty || dev->batch.draws != 0 || dev->in_begin || x->has_color != r->has_color) {
        return z4_refuse(WL_D3D8_Z4_STATE, why);
    }
    if (r->ilit || (r->nonebound != 0u && (g_z4_ext & 2u) == 0u)) {
        // (xi packet runtime, slice 3: a record whose light set is its instance's, made at the runtime's run alone; or one with a stage
        // read with none bound, its lever off: the old path draws it, no capture asked)
        return z4_refuse(WL_D3D8_Z4_EXT, why);
    }
    if (r->lit) {
        ls = lskey != 0 ? z4_light_find(lskey, r->used_range, r->vtx_material, r->has_color) : NULL;
        if (Z4_MUT(4) && ls == NULL) {
            // (the tests' mutation: any set taken)
            for (s = 0; ls == NULL && s < Z4_LS; s++) {
                ls = g_z4.ls[s].valid ? &g_z4.ls[s] : NULL;
            }
        }
        if (ls == NULL || ls->half != r->half) {
            return z4_refuse(WL_D3D8_Z4_LIGHT, why);
        }
        if (ls->used_range && (memcmp(x->color_lo, ls->c_lo, sizeof ls->c_lo) != 0 || memcmp(x->color_hi, ls->c_hi, sizeof ls->c_hi) != 0) &&
            !(ls->half_fast && d3d8_ff_half_holds(x->color_lo, x->color_hi, ls->lh_b, ls->lh_a))) {
            return z4_refuse(WL_D3D8_Z4_RANGE, why);
        }
    }
    composite_world(dev, world, mat);
    if (!depth_of_w(mat, &alpha, &beta, &ortho) || ortho != r->ortho) {
        return z4_refuse(WL_D3D8_Z4_DEPTH, why);
    }
    d3d8_ff_world_view(dev, world, wv, nwv);
    if (r->lit) {
        eye = d3d8_ff_eye_of(dev, wv);
        if (eye != ls->eye || eye != r->eye) {
            return z4_refuse(WL_D3D8_Z4_EYE, why);
        }
    }
    bias = d3d8_depth_bias(dev);
    ext_xf(dev, mat, ortho, alpha, beta, bias, pos, proj, &fn, &ffar);
    // ---- the device's from here (begin's steps for it: its world, the draw's number, the target's draw, the textures)
    memcpy(dev->transform[6], world, sizeof dev->transform[6]);
    memcpy(dev->x.wv, wv, sizeof dev->x.wv);
    memcpy(dev->x.nwv, nwv, sizeof dev->x.nwv);
    dev->x.wv_ok = true;
    dev->draw++;
    (void)d3d8_target_draw(dev);
    if (dev->gx_dirty) {
        return z4_refuse(WL_D3D8_Z4_TARGET, why); // (an EFB copy sent, GX touched: begin sets GX's state again)
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        if ((r->looked & (1u << s)) != 0 && (r->nonebound & (1u << s)) == 0u && !Z4_MUT(0) &&
            !d3d8_texture_touch(dev, r->tex[s].t, r->tex[s].key, r->tex[s].img)) {
            return z4_refuse(WL_D3D8_Z4_TEXTURE, why);
        }
    }
    // ---- GX: the record's setters through the shadows, then the draw's own
    g_z4r.last = false;
    if (!z4raw_run(r, fn, ffar, per)) {
        z4_replay(r, fn, ffar, per, 0u);
    }
    dev->tev_last = NULL; // (the program GX holds is the record's: the next combine applies its own through the shadow)
    dev->tg_loaded = r->tg;
    if (r->lit && eye && !ortho) {
        d3d8_ff_eye(dev, pos, proj);
    }
    if (Z4_MUT(1)) {
        pos[0][3] += 1.0f; // (the tests' mutation: a matrix GX is not given)
    }
    wl_gx_direct_position_matrix((const float (*)[4])pos);
    wl_gx_direct_projection((const float (*)[4])proj, ortho);
    d3d8_view_apply(dev, false);
    dev->dstats.xf_draws++;
    if (r->lit) {
        WlGxDirectLighting l = ls->lighting;

        if (!Z4_MUT(2)) {
            d3d8_ff_normal_rows(nwv, eye && d3d8_ff_eye_flip(dev), l.normal_matrix);
        }
        if (!wl_gx_direct_lighting_normal(&l)) {
            (wl_gx_direct_lighting)(&l);
        }
        if (!r->vtx_material) {
            (wl_gx_direct_material)(0, ls->material);
        }
        dev->lit_half_last = r->half;
        ls->stamp = ++g_z4.clock;
        dev->lit_half = r->half;
    }
    if (g_z4r.last) {
        // (xi W5-1: the run's own loads done; libogc's lazy bits that would rewrite a register of the list from a copy of
        // another draw at the vertex list's call dropped, counted: docs/wii.md "Zone raw lists: libogc's lazy state")
        (void)wl_gx_direct_raw_close();
    }
    if (g_z4_dry) {
        struct WlD3d8Z4SentS *o = &g_z4.sent;

        memcpy(o->pos, pos, sizeof o->pos), memcpy(o->proj, proj, sizeof o->proj);
        o->ortho = ortho, o->lit = r->lit, o->fog = r->fogged, o->fog_near = fn, o->fog_far = ffar;
        memset(&o->lighting, 0, sizeof o->lighting);
        if (r->lit) {
            o->lighting = ls->lighting;
            d3d8_ff_normal_rows(nwv, eye && d3d8_ff_eye_flip(dev), o->lighting.normal_matrix);
        }
        o->material = r->vtx_material ? 0u : (r->lit ? ls->material : 0u), o->eye = r->lit ? eye : false, o->tag = r->tag;
        for (s = 0; s < D3D8_STAGES; s++) {
            o->texkeys[s] = (r->looked & (1u << s)) != 0 ? r->tex[s].key : 0u;
        }
        d3d8_fog_held(&o->fog_type_held, o->fog_held);
        d3d8_fog_sent(o->fog_levels, &o->fog_rgba);
        o->tfactor = g_z4.run_tf;
    }
    g_z3.armed = false;
    g_ext.open = true, g_ext.direct = true, g_ext.drew = false, g_ext.gather = false, g_ext.nfrom = 0, g_ext.ncolors = 0;
    g_ext.d_normal = r->d_normal != 0, g_ext.d_color = r->d_color != 0, g_ext.d_stages = r->d_stages, g_ext.d_words = r->d_words;
    g_ext.lit = r->lit, g_ext.sent = r->sent;
    g_ext.raw = g_z4r.last;
    dev->dstats.ext_draws++;
    dev->dstats.ext_direct++;
    g_z4.st.runs++;
    return true;
}

// the dry check: what a run sent (after wl_d3d8_z4_run) and what begin's call after it did (when begin ran with the dry
// check on), compared field by field; NULL when the same, else the first field's name
const char *wl_d3d8_z4_compare_sent(void) {
    const struct WlD3d8Z4SentS *a = &g_z4.sent, *b = &g_z4.bsent;

    if (memcmp(a->pos, b->pos, sizeof a->pos) != 0) {
        return "the position matrix";
    }
    if (memcmp(a->proj, b->proj, sizeof a->proj) != 0 || a->ortho != b->ortho) {
        return "the projection";
    }
    if (a->fog != b->fog || (a->fog && (memcmp(&a->fog_near, &b->fog_near, 4) != 0 || memcmp(&a->fog_far, &b->fog_far, 4) != 0))) {
        return "the fog's planes";
    }
    if (a->lit != b->lit || a->eye != b->eye || (a->lit && memcmp(&a->lighting, &b->lighting, sizeof a->lighting) != 0)) {
        return "the lights";
    }
    if (a->lit && a->material != b->material && a->material != 0u) {
        return "the material";
    }
    if (a->tag != b->tag) {
        return "the layout";
    }
    if (memcmp(a->texkeys, b->texkeys, sizeof a->texkeys) != 0) {
        return "the textures";
    }
    if (a->fog_type_held != b->fog_type_held || memcmp(a->fog_held, b->fog_held, sizeof a->fog_held) != 0) {
        return "the fog GX holds";
    }
    if (memcmp(a->fog_levels, b->fog_levels, sizeof a->fog_levels) != 0 || a->fog_rgba != b->fog_rgba) {
        return "the fog's levels and colour";
    }
    if (a->tfactor != b->tfactor) {
        return "the texture factor";
    }
    return NULL;
}

// ======================================================================================================================
// (xi packet runtime, slice 2, 2026-11-25; written for the port: docs/wii/packet-runtime-design.md 3.3-3.6 and 5, docs/wii.md
// "The packet runtime, slice 2") The PS2's DrawBGModel, which CALLs a model group's packet when its state id is not the last
// group's and sends the instance's matrices with it: a zone record's draw inside a segment of such draws (device.h,
// wl_d3d8_pkt_draw). What wl_d3d8_z4_run does for one draw is done here once where it can be: the record's lists when it is not
// the record GX holds; the instance's matrices (begin's own bodies: composite_world, depth_of_w, d3d8_ff_world_view,
// d3d8_ff_eye_of, ext_xf, d3d8_ff_eye) once an instance and z bias class, kept with its fog planes (C2); the light set, its
// normal matrix and material when the set or the instance moved; the fog and REG2 when their values moved. Each load goes through
// the direct layer's setter begin uses (exact by construction); none of the TEV, the maps, the raster or the layout is set inside
// a segment, and their shadows are forgotten once, at the exit, instead of after every list (the raw run's forget made every
// load after it a full one). The shadows of the loads themselves stay true: no list writes their registers.
// ======================================================================================================================
uint32_t wl_d3d8_pkt_mutation;
#define PKT_MUT(n) ((wl_d3d8_pkt_mutation >> (n)) & 1u)
bool d3d8_pkt_is_open;
// (zpktfast: device.h wl_d3d8_pkt_fast) 1: an instance's set found by the sets' index and made in one light step
static uint32_t g_pkt_fast;
void wl_d3d8_pkt_fast(uint32_t bits) {
    g_pkt_fast = bits & 1u;
}
uint32_t wl_d3d8_pkt_fast_get(void) {
    return g_pkt_fast;
}

typedef struct PktClass { // the instance slot's matrices for one z bias (C2: the projection and the fog planes per instance)
    bool ok, ortho, eye, eye_done;
    uint32_t zbias, serial;
    float pos[3][4], proj[4][4], fn, ffar;
    float pos_e[3][4], proj_e[4][4]; // (the eye's: a lit record's in eye mode, d3d8_ff_eye)
} PktClass;

typedef struct PktState {
    bool open, model;
    uint8_t kind;        // (xi P3) the segment's draws: 0 the zone's, 1 the characters' (never one segment)
    unsigned dry;        // the next draw a dry check's: 1 reset first, 2 as the segment left it
    bool dry_now;        // (zpktfast) the draw being made is a dry check's
    uint32_t epoch;      // the shadows' epoch after the last draw (another layer's write moves it)
    uint32_t pass;       // the caller's pass at the entry
    const WlD3d8Z4Rec *last; // the record whose lists GX holds (the PS2's CONT)
    // the instance slot: the world's number, its world-view and normals' matrix, its classes
    bool inst_ok;
    uint32_t inst, inst_pass;
    float wv[16], nwv[9];
    PktClass cls[2];
    unsigned ncls_next;
    uint32_t serial;
    // what GX holds, by identity
    uint32_t held_pos;   // the class serial whose position matrix and projection GX holds (0 none)
    bool held_pos_eye;
    const Z4Light *held_ls; // the light set (and the normal matrix of held_nrm) GX holds
    const CpktSet *held_cs; // (xi P3) a character segment's: the set GX holds
    uint32_t held_cs_ver;
    uint32_t held_ls_ver, held_nrm;
    bool held_nrm_eye;
    bool fog_ok;
    WlGxDirectFog fog;
    bool fog_none;
    bool reg2_ok;
    uint32_t reg2;
    // the light set last found (its key and its kind)
    uint64_t ls_key;
    Z4Light *ls_found;
    uint32_t ls_found_ver;
    // (slice 3, zpktx 1) the instances' light sets made at the run (the heap's, made at the first such record's draw)
    struct PktISet *iset;
    struct PktITag { uint32_t tag, used; } *iset_tag; // (zpktfast) the sets' index (pkt_iset_tag, the set's use), made with the table
    uint32_t iset_clock;
    WlD3d8PktStats st;
} PktState;
// (slice 3, zpktx 1) a light set of an instance's draw (a point light's choice, brightvtx's half by the vertices: begin's light step
// on the draw's lights, the instance's world, the entry's box, range and vertices), kept under all of them: the entry (its box, range
// and vertices its own while it lives: wl_d3d8_pkt_forget_owner at its release), the lights' key (their numbers, the material, the
// ambient, the lighting states), the pass (the projection: the eye's form and shift), the world's bytes, colour 0's presence
enum { PKT_ISETS = 96 };
typedef struct PktISet {
    const void *owner;
    uint64_t lskey;
    uint32_t pass, used;
    bool has_color, gx; // gx: GX lights it (false: begin's step refused it, the processor's: kept as such, not made again)
    float world[16];
    Z4Light ls;
} PktISet;
// (zpktfast) the sets' index: each set's tag (pkt_iset_tag of its key, 0 a set not live) and use, kept beside the table in one
// array (768 bytes) so that a lookup or a place for a new set reads it and not every set (some 54 KB, a cache line or two a set, at every lamp's draw); a set a
// tag names is still compared with the key in every field. Kept with the table whatever the lever (a set made, given up or
// forgotten writes its tag), so that the lever's switch finds it true
static inline uint32_t pkt_iset_tag(const void *owner, uint64_t lskey, uint32_t pass, bool has_color, const float *world) {
    uint32_t t[3] = {0u, 0u, 0u}, h = (uint32_t)(uintptr_t)owner * 0x9E3779B1u;

    if (world != NULL) {
        memcpy(t, world + 12, sizeof t); // (NULL: a test's mutation, the set found without its world)
    }
    h ^= (uint32_t)lskey * 0x85EBCA6Bu;
    h = (h << 13 | h >> 19) ^ (uint32_t)(lskey >> 32) * 0xC2B2AE35u;
    h = (h << 13 | h >> 19) ^ pass * 0x27D4EB2Fu ^ (has_color ? 0x165667B1u : 0u);
    h = (h << 13 | h >> 19) ^ t[0] * 0x9E3779B1u;
    h = (h << 13 | h >> 19) ^ t[1] * 0x85EBCA6Bu;
    h = (h << 13 | h >> 19) ^ t[2] * 0xC2B2AE35u;
    h ^= h >> 16;
    return h | 1u;
}
// (the heap's, made at the runtime's first use: nothing of it in MEM1's statics)
static PktState *g_pkt_p;
#define g_pkt (*g_pkt_p)
static bool pkt_state(void) {
    if (g_pkt_p == NULL) {
        g_pkt_p = (PktState *)calloc(1, sizeof *g_pkt_p);
    }
    return g_pkt_p != NULL;
}

static void pkt_forget_rec(const WlD3d8Z4Rec *r) {
    if (r != NULL && g_pkt_p != NULL && g_pkt.last == r) {
        g_pkt.last = NULL;
    }
}

static void pkt_isets_clear(void) {
    if (g_pkt_p != NULL && g_pkt.iset != NULL) {
        unsigned k;

        for (k = 0; k < PKT_ISETS; k++) {
            if (g_pkt.held_ls == &g_pkt.iset[k].ls) {
                g_pkt.held_ls = NULL; // (what GX holds is loaded again: a slot made again has another number anyway)
            }
        }
        memset(g_pkt.iset, 0, PKT_ISETS * sizeof *g_pkt.iset);
        memset(g_pkt.iset_tag, 0, PKT_ISETS * sizeof *g_pkt.iset_tag);
    }
}
void wl_d3d8_pkt_forget_owner(const void *owner) {
    unsigned k;

    if (g_pkt_p == NULL || g_pkt.iset == NULL || owner == NULL) {
        return;
    }
    for (k = 0; k < PKT_ISETS; k++) {
        if (g_pkt.iset[k].ls.valid && g_pkt.iset[k].owner == owner) {
            g_pkt.iset[k].ls.valid = false, g_pkt.iset[k].owner = NULL;
            g_pkt.iset_tag[k].tag = 0u;
        }
    }
}

const char *wl_d3d8_pkt_why_name(unsigned why) {
    static const char *const names[WL_D3D8_PKT_WHY_COUNT] = {"ok", "no lists", "no vertex list", "state", "light", "range",
                                                            "depth", "eye", "target", "texture", "call", "slice 3's kind off",
                                                            "set made, not the record's", "palette blocks"};
    return why < (unsigned)WL_D3D8_PKT_WHY_COUNT ? names[why] : "?";
}
const char *wl_d3d8_pkt_exit_name(unsigned cause) {
    static const char *const names[WL_D3D8_PKT_EXIT_COUNT] = {"miss", "entry", "present", "moved", "pass", "dry", "refused", "kind"};
    return cause < (unsigned)WL_D3D8_PKT_EXIT_COUNT ? names[cause] : "?";
}
bool wl_d3d8_pkt_open(void) {
    return g_pkt_p != NULL && g_pkt.open;
}
void wl_d3d8_pkt_stats(WlD3d8PktStats *out) {
    if (g_pkt_p != NULL) {
        *out = g_pkt.st;
    } else {
        memset(out, 0, sizeof *out);
    }
}
void wl_d3d8_pkt_model(bool on) {
    if (pkt_state()) {
        g_pkt.model = on;
    }
}
void wl_d3d8_pkt_dry_next(bool reset) {
    if (pkt_state()) {
        g_pkt.dry = reset ? 1u : 2u;
    }
}
bool wl_d3d8_z4_has_lists(const WlD3d8Z4Rec *r) {
    return r != NULL && ((r->raw != NULL && r->raw->p != NULL) || (g_pkt_p != NULL && g_pkt.model));
}
uint32_t wl_d3d8_z4_rec_tag(const WlD3d8Z4Rec *r) {
    return r != NULL ? r->tag : 0u;
}

static bool pkt_refuse(unsigned w, unsigned *why) {
    if (why != NULL) {
        *why = w;
    }
    if (g_pkt_p != NULL) {
        g_pkt.st.refused[w < WL_D3D8_PKT_WHY_COUNT ? w : 0]++;
    }
    return false;
}

// what GX holds forgotten (the segment's entry, a dry check's full reload): the next draw loads all it needs
static void pkt_held_forget(void) {
    g_pkt.last = NULL;
    g_pkt.held_pos = 0, g_pkt.held_pos_eye = false;
    g_pkt.held_ls = NULL, g_pkt.held_ls_ver = 0, g_pkt.held_nrm = 0, g_pkt.held_nrm_eye = false;
    g_pkt.held_cs = NULL, g_pkt.held_cs_ver = 0;
    g_pkt.fog_ok = false, g_pkt.reg2_ok = false;
}

void wl_d3d8_pkt_exit(WlD3d8Device *dev, unsigned cause) {
    uint32_t bits;

    if (g_pkt_p == NULL || !g_pkt.open) {
        return;
    }
    g_pkt.open = false, d3d8_pkt_is_open = false;
    g_pkt.st.exits[cause < WL_D3D8_PKT_EXIT_COUNT ? cause : 0]++;
    // (libogc's lazy bits: none but the channels' expected, the last draw's vertex list having flushed them; counted by bit)
    bits = wl_pkt_lazy() & ~(uint32_t)0xFF00u;
    g_pkt.st.lazy_exit += bits != 0u;
    g_pkt.st.lazy_exit_bits |= bits;
    if (!PKT_MUT(6)) {
        wl_gx_direct_pkt_exit(); // (the shadows the lists wrote behind: the TEV first, then the maps and the rest; the layout behind)
    }
    if (cause == WL_D3D8_PKT_EXIT_DRY && g_pkt.kind == 1u) {
        // (xi P3 step 3: a characters' dry draw over, the matrices' beliefs forgotten: the whole path that draws the group next loads
        // every matrix it reads, so that its register file is what GX should hold and not what the run left believed (a palette
        // run's list writes them behind every belief; the values sent are the same))
        wl_gx_direct_matrices_forget();
    }
    // (the device's beliefs above the shadows: the program GX holds is a list's, the maps' memos follow the maps' generations)
    if (dev != NULL) {
        dev->tev_last = NULL;
    }
    // (the instance slot made again at the next segment: what the device holds of the world (transform 6, x.wv) is set by the
    // whole path's draws between)
    g_pkt.inst_ok = false;
    pkt_held_forget();
}

static bool pkt_enter(WlD3d8Device *dev, uint32_t pass, uint8_t kind) {
    uint32_t bits;

    if (!wl_gx_direct_pkt_ok()) {
        return false;
    }
    // (the lists' write-back from the data cache, owed since their making: paid once here)
    wl_gpu_buffer_sync();
    bits = wl_pkt_lazy();
    if (bits != 0u) {
        // (bits owed by the draw before the segment: written now, before the lists, so that they cannot land after them)
        g_pkt.st.lazy_entry++;
        g_pkt.st.lazy_entry_bits |= bits;
        wl_pkt_lazy_flush();
    }
    g_z3.armed = false; // (Z3's next run again sees another state)
    d3d8_view_apply(dev, false);
    pkt_held_forget();
    g_pkt.open = true, d3d8_pkt_is_open = true;
    g_pkt.pass = pass;
    g_pkt.kind = kind;
    g_pkt.st.enters++;
    return true;
}

// the instance slot's class for the draw's world and z bias: made at its first use in the instance (begin's bodies, in its order)
static PktClass *pkt_class(WlD3d8Device *dev, const WlD3d8PktIn *in, unsigned *why) {
    PktClass *c;
    float mat[16], alpha = 0.0f, beta = 0.0f, bias;
    unsigned k;

    if (!g_pkt.inst_ok || g_pkt.inst != in->inst || g_pkt.inst_pass != in->pass) {
        // (another instance: its world-view and normals' matrix, the device's own as the run's are made, its classes forgotten)
        d3d8_ff_world_view(dev, in->world, g_pkt.wv, g_pkt.nwv);
        g_pkt.inst = in->inst, g_pkt.inst_pass = in->pass, g_pkt.inst_ok = true;
        g_pkt.cls[0].ok = g_pkt.cls[1].ok = false;
        g_pkt.ncls_next = 0;
        g_pkt.st.inst_made++;
        memcpy(dev->transform[6], in->world, sizeof dev->transform[6]);
        memcpy(dev->x.wv, g_pkt.wv, sizeof dev->x.wv);
        memcpy(dev->x.nwv, g_pkt.nwv, sizeof dev->x.nwv);
        dev->x.wv_ok = true;
    }
    for (k = 0; k < 2u; k++) {
        if (g_pkt.cls[k].ok && g_pkt.cls[k].zbias == in->zbias) {
            return &g_pkt.cls[k];
        }
    }
    c = &g_pkt.cls[g_pkt.ncls_next];
    g_pkt.ncls_next ^= 1u;
    memset(c, 0, sizeof *c);
    composite_world(dev, in->world, mat);
    if (!depth_of_w(mat, &alpha, &beta, &c->ortho)) {
        return pkt_refuse(WL_D3D8_PKT_DEPTH, why), (PktClass *)NULL;
    }
    c->eye = d3d8_ff_eye_of(dev, g_pkt.wv);
    bias = d3d8_depth_bias_of(dev, in->zbias);
    ext_xf(dev, mat, c->ortho, alpha, beta, bias, c->pos, c->proj, &c->fn, &c->ffar);
    c->zbias = in->zbias, c->serial = ++g_pkt.serial, c->ok = true;
    g_pkt.serial += g_pkt.serial == 0u; // (0 is no serial)
    g_pkt.st.class_made++;
    return c;
}

// the class's eye form (a lit record in eye mode: d3d8_ff_eye over the class's own, the device's world-view the instance's)
static void pkt_class_eye(const WlD3d8Device *dev, PktClass *c) {
    if (!c->eye_done) {
        memcpy(c->pos_e, c->pos, sizeof c->pos_e), memcpy(c->proj_e, c->proj, sizeof c->proj_e);
        d3d8_ff_eye(dev, c->pos_e, c->proj_e);
        c->eye_done = true;
    }
}

static bool fog_same(const WlGxDirectFog *a, const WlGxDirectFog *b) {
    return a->type == b->type && memcmp(&a->start, &b->start, 4) == 0 && memcmp(&a->end, &b->end, 4) == 0 &&
           memcmp(&a->near, &b->near, 4) == 0 && memcmp(&a->far, &b->far, 4) == 0 && a->rgba == b->rgba &&
           a->range_adjust == b->range_adjust && (!a->range_adjust || (a->range_center == b->range_center &&
           a->range_width == b->range_width && memcmp(a->range_projection, b->range_projection, sizeof a->range_projection) == 0));
}

// the record's fog op, found once (z4_replay's FOG: the record's type and range table, the draw's planes and values)
static void pkt_fog_find(WlD3d8Z4Rec *r) {
    const uint8_t *p = r->ops, *end = r->ops + r->ops_bytes;

    r->fog_looked = 1, r->fog_op = 0, r->fog_at = 0, r->fog_len = 0;
    while (p < end) {
        Z4Op h;

        memcpy(&h, p, sizeof h);
        if (h.kind == D3D8_Z4_FOG) {
            r->fog_op = 1, r->fog_at = (uint16_t)(p + sizeof h - r->ops), r->fog_len = h.len;
        }
        p += sizeof h + ((h.len + 3u) & ~3u);
    }
}

// (slice 3, zpktx 1 and 8) A light set made at the run: begin's own light step for the draw (wl_d3d8_external_begin's, in its order:
// d3d8_ff_begin with no vertices, then, the half or a point light's choice pending, d3d8_ff_known with the entry's colour range, box and
// vertices), on the device's lighting state as the caller gives it for this draw (in->give: the lights, the material, the ambient, the
// lighting states, the format) and its world the instance's (pkt_class gave it: transform 6 and the world-view). Its set is what a
// capture of this draw would keep (z4_note's fields: the lights GX loads, the material, the half and its fast test, the eye, colour
// 0's range). *inst: its choice is the instance's (a point light given or left out, brightvtx's half by the vertices). false: GX does
// not light it as begin would (begin would refuse the direct draw: the processor's), or the caller gave nothing (*given false). The
// device's light counters are begin's alone (a set made here counts no draw)
// (zpktfast) fast: an instance's set (pkt_iset's) made by light.c's d3d8_ff_lamp, begin's step and d3d8_ff_known's in one, where
// d3d8_ff_lamp_ok takes the draw: the world-view the instance's (pkt_class made it of in->world by begin's own body), the lamps made
// once, gx_lights asked once with the range. Every field of the set is begin's then d3d8_ff_known's (light.c's proof): the lights,
// material, half, eye and the vertex's material from the one call; the range's use, A and B and their own test where begin would
// have left the choice pending (d3d8_ff_lamp's *pend), as begin's pending step gives them
static bool pkt_light_made_as(WlD3d8Device *dev, const WlD3d8PktIn *in, uint64_t lskey, Z4Light *l, bool *inst, bool *given,
                              bool fast);
static bool pkt_light_made(WlD3d8Device *dev, const WlD3d8PktIn *in, uint64_t lskey, Z4Light *l, bool *inst, bool *given) {
    return pkt_light_made_as(dev, in, lskey, l, inst, given, false);
}
static bool pkt_light_made_as(WlD3d8Device *dev, const WlD3d8PktIn *in, uint64_t lskey, Z4Light *l, bool *inst, bool *given,
                              bool fast) {
    const D3d8Decl *decl;
    D3d8FfDraw ffd;
    WlD3d8External x;
    bool used_range = false, half_fast = false;
    float lh_a[3] = {0.0f, 0.0f, 0.0f}, lh_b[3] = {0.0f, 0.0f, 0.0f};
    const __typeof__(dev->x.bv_pend) bv_pend = dev->x.bv_pend;
    const __typeof__(dev->x.bv_pend_n) bv_pend_n = dev->x.bv_pend_n;
    WlD3d8DrawStats *ds = &dev->dstats;
    const uint32_t keep[] = {ds->lh_draws, ds->lh_split, ds->lh_bright, ds->lh_bound_draws, ds->lh_tol_draws, ds->pl_draws,
                             ds->pl_lights, ds->pl_dropped, ds->pl_straddle, ds->pl_eye, ds->pv_draws, ds->ff_unnormal,
                             ds->bv_draws, ds->bv_vertices, ds->bv_kept};
    const __typeof__(dev->x.ff_last_why) last_why = dev->x.ff_last_why;
    unsigned k;

    *given = in->give != NULL && in->give(in->ctx, &x);
    if (!*given) {
        g_pkt.st.not_given++;
        return false;
    }
    decl = d3d8_decl_current(dev);
    if (decl == NULL || dev->vs != NULL || dev->rs[WL_D3D8_RS_LIGHTING] == 0 || !x.direct) {
        return false;
    }
    dev->x.bv_pend = 0;
    if (fast && d3d8_ff_lamp_ok(dev)) {
        // (the device's world and world-view the instance's: pkt_class made them of in->world by begin's own body,
        // d3d8_ff_world_view, and gave the device the world; the view is the device's since, a pass's)
        bool vrange = false, pend = false, pt = false;

        memcpy(dev->x.wv, g_pkt.wv, sizeof dev->x.wv);
        memcpy(dev->x.nwv, g_pkt.nwv, sizeof dev->x.nwv);
        dev->x.wv_ok = true;
        if (d3d8_ff_lamp(dev, decl, &x, PKT_MUT(8) != 0u, &vrange, &pend, &pt, &ffd) && pend) {
            // (what begin's pending step leaves the set: the range's use; for the half alone its A and B, and the range's
            // own test of them)
            used_range = vrange;
            if (!pt) {
                D3d8FfRange rg;

                memcpy(lh_a, ffd.ch_a, sizeof lh_a);
                memcpy(lh_b, ffd.ch_b, sizeof lh_b);
                for (k = 0; k < 3u; k++) {
                    rg.c_lo[k] = vrange ? x.color_lo[k] : 0.0f;
                    rg.c_hi[k] = vrange ? x.color_hi[k] : 1.0f;
                }
                half_fast = d3d8_ff_half_holds(rg.c_lo, rg.c_hi, lh_b, lh_a);
            }
        }
        g_pkt.st.fast_made++;
    } else if ((d3d8_ff_begin(dev, 0u, decl, 0u, &ffd), ffd.gx_lit && ffd.half_pending)) {
        D3d8FfRange rg;
        const bool vrange = x.direct && x.has_color && ffd.vtx_material;
        const bool pt_pending = ffd.pt_pending;

        used_range = vrange;
        memcpy(lh_a, ffd.lh_a, sizeof lh_a);
        memcpy(lh_b, ffd.lh_b, sizeof lh_b);
        for (k = 0; k < 3u; k++) {
            rg.c_lo[k] = vrange ? x.color_lo[k] : 0.0f;
            rg.c_hi[k] = vrange ? x.color_hi[k] : 1.0f;
            rg.p_lo[k] = x.box_lo[k];
            rg.p_hi[k] = x.box_hi[k];
        }
        rg.p_known = x.box_known;
        rg.vpos = NULL, rg.vstep = rg.vcount = 0;
        half_fast = !pt_pending && d3d8_ff_half_holds(rg.c_lo, rg.c_hi, lh_b, lh_a);
        dev->x.bv_vtx = vrange && x.vtx != NULL && x.vtx_n != 0u ? x.vtx : NULL;
        dev->x.bv_n = dev->x.bv_vtx != NULL ? x.vtx_n : 0u;
        dev->x.bv_key = x.vtx_key;
        if (!d3d8_ff_known(dev, decl, &rg, &ffd)) {
            ffd.gx_lit = false;
        }
        dev->x.bv_vtx = NULL;
        dev->x.bv_n = 0u;
    }
    dev->x.bv_pend = bv_pend, dev->x.bv_pend_n = bv_pend_n, dev->x.ff_last_why = last_why;
    ds->lh_draws = keep[0], ds->lh_split = keep[1], ds->lh_bright = keep[2], ds->lh_bound_draws = keep[3];
    ds->lh_tol_draws = keep[4], ds->pl_draws = keep[5], ds->pl_lights = keep[6], ds->pl_dropped = keep[7];
    ds->pl_straddle = keep[8], ds->pl_eye = keep[9], ds->pv_draws = keep[10], ds->ff_unnormal = keep[11];
    ds->bv_draws = keep[12], ds->bv_vertices = keep[13], ds->bv_kept = keep[14];
    if (!ffd.gx_lit || (ffd.vtx_material && !x.has_color)) {
        return false; // (begin's refusals: the processor's lights, the vertex's colour not given)
    }
    memset(l, 0, sizeof *l);
    l->valid = true, l->key = lskey, l->stamp = ++g_z4.clock, l->ver = g_z4.clock;
    l->used_range = used_range, l->half_fast = used_range && half_fast, l->eye = ffd.eye, l->half = ffd.half;
    l->vtx_material = ffd.vtx_material, l->has_color = x.has_color;
    memcpy(l->lh_a, lh_a, sizeof l->lh_a), memcpy(l->lh_b, lh_b, sizeof l->lh_b);
    memcpy(l->c_lo, x.color_lo, sizeof l->c_lo), memcpy(l->c_hi, x.color_hi, sizeof l->c_hi);
    l->lighting = ffd.lighting, l->material = ffd.material;
    *inst = ffd.pl_kept != 0 || ffd.pl_dropped != 0 || ffd.point || ffd.by_vtx;
    return true;
}

// (slice 3, zpktx 1) the instance's light set for a record whose set is its instance's: kept (the entry, the lights' key, the pass, the
// world's bytes the same), else made (pkt_light_made) in the place of the least recently used. NULL: not made (*w why)
// (zpktfast, C8: FFXI_GX_ZPKT_DRY's draws) an instance's set the fast way found or made, against the one begin's step then
// d3d8_ff_known make now on the same state (pkt_light_made as without the lever): GX's or not, and every field a set is made
// of but its numbers (key, stamp, version), to the bit
static void pkt_iset_dry(WlD3d8Device *dev, const PktISet *e, const WlD3d8PktIn *in) {
    Z4Light ref;
    bool inst = false, given = false, gx;

    gx = pkt_light_made(dev, in, in->lskey, &ref, &inst, &given);
    if (!given) {
        return; // (not counted: the caller gave nothing this time)
    }
    g_pkt.st.fast_dry++;
    if (gx != e->gx ||
        (gx && (memcmp(&ref.lighting, &e->ls.lighting, sizeof ref.lighting) != 0 || ref.material != e->ls.material ||
                ref.half != e->ls.half || ref.eye != e->ls.eye || ref.vtx_material != e->ls.vtx_material ||
                ref.used_range != e->ls.used_range || ref.half_fast != e->ls.half_fast || ref.has_color != e->ls.has_color ||
                memcmp(ref.lh_a, e->ls.lh_a, sizeof ref.lh_a) != 0 || memcmp(ref.lh_b, e->ls.lh_b, sizeof ref.lh_b) != 0 ||
                memcmp(ref.c_lo, e->ls.c_lo, sizeof ref.c_lo) != 0 || memcmp(ref.c_hi, e->ls.c_hi, sizeof ref.c_hi) != 0))) {
        g_pkt.st.fast_dry_different++;
    }
}

static Z4Light *pkt_iset(WlD3d8Device *dev, const WlD3d8Z4Rec *r, const WlD3d8External *x, const WlD3d8PktIn *in, unsigned *w) {
    PktISet *hit = NULL, *old;
    Z4Light l;
    bool inst = false, given = false, gx;
    const bool fast = (g_pkt_fast & 1u) != 0u;
    uint32_t tag;
    unsigned k, ko = 0;

    if (g_pkt.iset == NULL) {
        g_pkt.iset = (PktISet *)calloc(PKT_ISETS, sizeof *g_pkt.iset);
        g_pkt.iset_tag = (struct PktITag *)calloc(PKT_ISETS, sizeof *g_pkt.iset_tag);
        if (g_pkt.iset == NULL || g_pkt.iset_tag == NULL) {
            free(g_pkt.iset), free(g_pkt.iset_tag);
            g_pkt.iset = NULL, g_pkt.iset_tag = NULL;
            *w = WL_D3D8_PKT_LIGHT;
            return NULL;
        }
    }
    tag = pkt_iset_tag(in->owner, in->lskey, in->pass, x->has_color, PKT_MUT(7) ? NULL : in->world);
    if (fast) {
        // (zpktfast: the index read, a set read where its tag is the key's; the place of a new one the first not live, else the
        // least recently used, as the scan's)
        const struct PktITag *t = g_pkt.iset_tag;

        for (k = 0; k < PKT_ISETS; k++) {
            if (t[k].tag == tag) {
                PktISet *e = &g_pkt.iset[k];

                if (in->owner != NULL && e->ls.valid && e->owner == in->owner && e->lskey == in->lskey && e->pass == in->pass &&
                    e->has_color == x->has_color && (PKT_MUT(7) || memcmp(e->world, in->world, sizeof e->world) == 0)) {
                    hit = e;
                    break;
                }
            }
        }
        if (hit == NULL) {
            for (k = 0; k < PKT_ISETS && t[k].tag != 0u; k++) {
            }
            if (k < PKT_ISETS) {
                ko = k;
            } else {
                for (k = 1; k < PKT_ISETS; k++) {
                    ko = t[k].used - t[ko].used > 0x80000000u ? k : ko; // (the least recently used, as the scan's)
                }
            }
        }
        old = &g_pkt.iset[ko];
    } else {
        old = &g_pkt.iset[0];
        for (k = 0; k < PKT_ISETS; k++) {
            PktISet *e = &g_pkt.iset[k];

            if (!e->ls.valid) {
                old = old->ls.valid ? e : old;
                continue;
            }
            if (in->owner != NULL && e->owner == in->owner && e->lskey == in->lskey && e->pass == in->pass &&
                e->has_color == x->has_color && (PKT_MUT(7) || memcmp(e->world, in->world, sizeof e->world) == 0)) {
                hit = e;
                break;
            }
            old = old->ls.valid && e->used - old->used > 0x80000000u ? e : old; // (the least recently used: the clock's wrap as distances)
        }
    }
    if (hit != NULL) {
        hit->used = g_pkt.iset_tag[hit - g_pkt.iset].used = ++g_pkt.iset_clock;
        g_pkt.st.iset_kept++;
    } else {
        gx = pkt_light_made_as(dev, in, in->lskey, &l, &inst, &given, fast);
        if (!given) {
            *w = WL_D3D8_PKT_LIGHT;
            return NULL;
        }
        hit = old;
        g_pkt.st.iset_evicted += hit->ls.valid ? 1u : 0u;
        hit->owner = in->owner, hit->lskey = in->lskey, hit->pass = in->pass, hit->has_color = x->has_color, hit->gx = gx;
        memcpy(hit->world, in->world, sizeof hit->world);
        if (gx) {
            hit->ls = l;
        } else {
            // (begin's step refused it, the processor's: its inputs the key's, so it is refused again while they are; kept so, a slot
            // whose set is none)
            memset(&hit->ls, 0, sizeof hit->ls);
            hit->ls.valid = true;
        }
        hit->used = ++g_pkt.iset_clock;
        g_pkt.iset_tag[hit - g_pkt.iset].tag = tag, g_pkt.iset_tag[hit - g_pkt.iset].used = hit->used; // (a set given up leaves the index with it)
        g_pkt.st.iset_made++;
    }
    if (fast && g_pkt.dry_now) {
        pkt_iset_dry(dev, hit, in);
    }
    if (!hit->gx || hit->ls.half != r->half || hit->ls.vtx_material != r->vtx_material) {
        // (another half or material than the record's: begin's draw would be another record's, its program or layout another. The eye is
        // the set's: a record's state holds nothing of it, begin's position matrix, projection and lights are made from it, as here)
        *w = WL_D3D8_PKT_MADE;
        return NULL;
    }
    return &hit->ls;
}

// (slice 3, zpktx 8) a set the table lacks (the camera turned: the lights' numbers in the camera's space another every frame), made at the
// run as a capture of this draw would make it and entered in the table under the draw's key. NULL: not made (*w why)
static Z4Light *pkt_set_made(WlD3d8Device *dev, const WlD3d8Z4Rec *r, const WlD3d8PktIn *in, unsigned *w) {
    Z4Light l, *t;
    bool inst = false, given = false;

    if (!pkt_light_made(dev, in, in->lskey, &l, &inst, &given)) {
        *w = WL_D3D8_PKT_MADE;
        return NULL;
    }
    if (inst || l.half != r->half || l.vtx_material != r->vtx_material || l.used_range != r->used_range ||
        l.has_color != r->has_color) {
        *w = WL_D3D8_PKT_MADE; // (an instance's set, or not the record's shape: not the table's)
        return NULL;
    }
    t = z4_light_slot(in->lskey, l.used_range, l.vtx_material, l.has_color);
    *t = l;
    g_pkt.ls_found = t, g_pkt.ls_key = in->lskey, g_pkt.ls_found_ver = t->ver;
    g_pkt.st.set_made++;
    return t;
}

bool wl_d3d8_pkt_draw(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8External *x, const WlD3d8PktIn *in,
                      const struct WlGxDirectList *g, unsigned *why) {
    Z4Raw *w = r != NULL ? r->raw : NULL;
    const bool lists = w != NULL && w->p != NULL;
    if (!pkt_state()) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    const unsigned dry = g_pkt.dry;
    Z4Light *ls = NULL;
    PktClass *c;
    bool eye = false, use_eye, made = false;
    unsigned s, mw = WL_D3D8_PKT_LIGHT;

    g_pkt.dry = 0;
    g_pkt.dry_now = dry != 0u;
    if (why != NULL) {
        *why = WL_D3D8_PKT_OK;
    }
    if (r == NULL || (!lists && !g_pkt.model)) {
        return pkt_refuse(WL_D3D8_PKT_NOLISTS, why);
    }
    // ---- nothing sent until every refusal that needs none is passed (wl_d3d8_z4_run's, in its order)
    if (dev == NULL || x == NULL || in == NULL || in->world == NULL || !g_z4_enabled || g_ext.open || !x->direct) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (!dev->frame_open || dev->gx_dirty || dev->batch.draws != 0 || dev->in_begin || x->has_color != r->has_color) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (g == NULL || g->bytes == 0u || g->tag != r->tag) {
        return pkt_refuse(WL_D3D8_PKT_NOLIST, why);
    }
    if ((r->ilit && (g_z4_ext & 1u) == 0u) || (r->nonebound != 0u && (g_z4_ext & 2u) == 0u)) {
        return pkt_refuse(WL_D3D8_PKT_EXT, why); // (slice 3: a record of a kind whose zpktx bit is off: the whole path's, as today)
    }
    wl_hitclock_begin(WL_HC_ZDLIGHT); // (xi: the set found; ended after it, a refusal's sample is not kept)
    if (r->lit && !r->ilit) {
        if (g_pkt.ls_found != NULL && g_pkt.ls_key == in->lskey && g_pkt.ls_found->valid && g_pkt.ls_found->key == in->lskey &&
            g_pkt.ls_found->ver == g_pkt.ls_found_ver && g_pkt.ls_found->used_range == r->used_range &&
            g_pkt.ls_found->vtx_material == r->vtx_material && g_pkt.ls_found->has_color == r->has_color) {
            ls = g_pkt.ls_found;
        } else {
            ls = in->lskey != 0 ? z4_light_find(in->lskey, r->used_range, r->vtx_material, r->has_color) : NULL;
            g_pkt.ls_found = ls, g_pkt.ls_key = in->lskey, g_pkt.ls_found_ver = ls != NULL ? ls->ver : 0u;
        }
        if (ls == NULL && (g_z4_ext & 8u) != 0u && in->lskey != 0 && in->give != NULL) {
            made = true; // (slice 3, zpktx 8: made after the class, the instance's world the device's)
        } else {
            if (ls == NULL || ls->half != r->half) {
                return pkt_refuse(WL_D3D8_PKT_LIGHT, why);
            }
            if (ls->used_range && (memcmp(x->color_lo, ls->c_lo, sizeof ls->c_lo) != 0 || memcmp(x->color_hi, ls->c_hi, sizeof ls->c_hi) != 0) &&
                !(ls->half_fast && d3d8_ff_half_holds(x->color_lo, x->color_hi, ls->lh_b, ls->lh_a))) {
                return pkt_refuse(WL_D3D8_PKT_RANGE, why);
            }
        }
    }
    wl_hitclock_end(WL_HC_ZDLIGHT);
    // ---- the instance slot's class (its depth and eye kinds the record's)
    c = pkt_class(dev, in, why);
    if (c == NULL) {
        return false;
    }
    if (c->ortho != r->ortho) {
        return pkt_refuse(WL_D3D8_PKT_DEPTH, why);
    }
    if (r->lit && (r->ilit || made)) {
        // (slice 3: the set made at the run, begin's light step on the instance's world: zpktx 1 the instance's, kept by the entry and
        // the world; 8 the table's)
        ls = r->ilit ? pkt_iset(dev, r, x, in, &mw) : pkt_set_made(dev, r, in, &mw);
        if (ls == NULL) {
            return pkt_refuse(mw, why);
        }
    }
    if (r->lit) {
        // (an instance's set: its eye the set's, a point light given making GX's eye space the camera's whatever the eye mode, gx_lights;
        // the record's own eye was its capture's instance's)
        eye = r->ilit ? ls->eye : c->eye;
        if (eye != ls->eye || (!r->ilit && eye != r->eye)) {
            return pkt_refuse(WL_D3D8_PKT_EYE, why);
        }
    }
    use_eye = r->lit && eye && !c->ortho;
    if (use_eye) {
        pkt_class_eye(dev, c);
    }
    // ---- the device's books for the draw (the run's): its number, the target's draw, the textures' copies (the write watch asked)
    dev->draw++;
    (void)d3d8_target_draw(dev);
    if (dev->gx_dirty) {
        // (an EFB copy sent: GX's state set again by it; the segment ends here, begin draws this one)
        wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_REFUSED);
        return pkt_refuse(WL_D3D8_PKT_TARGET, why);
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        if ((r->looked & (1u << s)) != 0 && (r->nonebound & (1u << s)) == 0u &&
            !d3d8_texture_touch(dev, r->tex[s].t, r->tex[s].key, r->tex[s].img)) {
            return pkt_refuse(WL_D3D8_PKT_TEXTURE, why); // (nothing of the draw sent; the caller closes the segment)
        }
    }
    // ---- the segment: opened, or opened again where GX moved behind it (another layer's write, even from within a texture's
    // lookup just made) or the pass is another
    if (g_pkt.open && (wl_gx_shadow_epoch() != g_pkt.epoch || g_pkt.pass != in->pass || g_pkt.kind != 0u)) {
        wl_d3d8_pkt_exit(dev, g_pkt.kind != 0u ? WL_D3D8_PKT_EXIT_KIND
                              : g_pkt.pass != in->pass ? WL_D3D8_PKT_EXIT_PASS : WL_D3D8_PKT_EXIT_MOVED);
    }
    if (!g_pkt.open && !pkt_enter(dev, in->pass, 0u)) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (dry == 1u) {
        pkt_held_forget(); // (C8: a full reload, against which the skipping draws are proven by the next dry draw's register file)
        g_pkt.st.dry_reset++;
    }
    g_pkt.st.dry += dry != 0u;
    // ---- GX: the record's lists, when it is not the record GX holds (the PS2's CONT)
    if ((r != g_pkt.last && !PKT_MUT(0)) || g_pkt.last == NULL) {
        if (lists) {
            unsigned k;
            wl_gx_direct_pkt_layout(&w->layout);
            wl_pkt_call(w->p->data, w->p->bytes);
            for (k = 0; k < 8u; k++) {
                if (w->mmask & (1u << k)) {
                    wl_pkt_call(w->m[k]->data, w->m[k]->bytes);
                }
            }
        } else {
            // (the host's model of the lists: the record's setters but the fog; a record that takes the texture factor leaves REG2 as
            // GX holds it, which is what the runtime last loaded: z4_replay's mode 2 with that value)
            g_pkt_model_reg2 = g_pkt.reg2_ok ? g_pkt.reg2 : 0u;
            z4_replay(r, 0.0f, 1.0f, in->per, 2u);
            g_pkt.st.model_runs++;
        }
        g_pkt.last = r;
        // (a record that does not take the texture factor may keep its own REG2 in its program list; one that takes it has none
        // there: the filter left the register out, and GX holds what the runtime loaded last)
        g_pkt.reg2_ok = g_pkt.reg2_ok && r->tfp != 0u;
        g_pkt.st.lists_called++;
    } else {
        g_pkt.st.cont++;
    }
    // ---- the instance's position matrix and projection, when GX holds another class (or the eye's form of another)
    {
        const float (*pos)[4] = use_eye ? (const float (*)[4])c->pos_e : (const float (*)[4])c->pos;
        const float (*proj)[4] = use_eye ? (const float (*)[4])c->proj_e : (const float (*)[4])c->proj;

        if (g_pkt.held_pos != c->serial || g_pkt.held_pos_eye != use_eye) {
            if (!PKT_MUT(1) || g_pkt.held_pos == 0u) {
                wl_gx_direct_position_matrix(pos);
                if (!PKT_MUT(5) || g_pkt.held_pos == 0u) {
                    wl_gx_direct_projection(proj, c->ortho); // (C2: the instance's; MUT 5 keeps the segment's first, a pass's)
                }
            }
            g_pkt.held_pos = c->serial, g_pkt.held_pos_eye = use_eye;
            g_pkt.st.pos_loads++, g_pkt.st.proj_loads++;
        }
    }
    dev->dstats.xf_draws++;
    // ---- the lights: the set and the instance's normal matrix, when either is not what GX holds
    wl_hitclock_begin(WL_HC_ZDLIGHT); // (xi: the set loaded, added to the find's)
    if (r->lit) {
        if (g_pkt.held_ls != ls || g_pkt.held_ls_ver != ls->ver || g_pkt.held_nrm != c->serial || g_pkt.held_nrm_eye != eye) {
            if (!PKT_MUT(2) || g_pkt.held_ls == NULL) {
                WlGxDirectLighting l = ls->lighting;

                d3d8_ff_normal_rows(g_pkt.nwv, eye && d3d8_ff_eye_flip(dev), l.normal_matrix);
                if (!wl_gx_direct_lighting_normal(&l)) {
                    (wl_gx_direct_lighting)(&l);
                    g_pkt.st.set_loads++;
                } else {
                    g_pkt.st.nrm_loads++;
                }
            }
            g_pkt.held_ls = ls, g_pkt.held_ls_ver = ls->ver, g_pkt.held_nrm = c->serial, g_pkt.held_nrm_eye = eye;
        }
        if (!r->vtx_material) {
            (wl_gx_direct_material)(0, ls->material); // (its own shadow: no send when GX holds it)
        }
        dev->lit_half_last = r->half;
        ls->stamp = ++g_z4.clock; // (C5: the set made the most recent, as a run makes it)
        g_pkt.ls_found_ver = ls->ver;
        dev->lit_half = r->half;
    }
    wl_hitclock_end(WL_HC_ZDLIGHT);
    // ---- the fog: the record's type and range table, the instance's planes (C2), the draw's levels and colour
    if (!r->fog_looked) {
        pkt_fog_find(r);
    }
    if (r->fog_op) {
        if (r->fog_len >= sizeof(WlGxDirectFog)) {
            WlGxDirectFog f;

            memcpy(&f, r->ops + r->fog_at, sizeof f);
            f.near = c->fn, f.far = c->ffar;
            d3d8_raster_fog_shape(&f, in->per->fog_start, in->per->fog_end, in->per->fog_density);
            f.rgba = d3d8_gx_rgba(in->per->fog_color);
            if (!g_pkt.fog_ok || g_pkt.fog_none || !fog_same(&f, &g_pkt.fog)) {
                if (!PKT_MUT(3) || !g_pkt.fog_ok) {
                    d3d8_raster_fog_set(&f);
                }
                g_pkt.fog = f, g_pkt.fog_ok = true, g_pkt.fog_none = false;
                g_pkt.st.fog_loads++;
            }
        } else if (!g_pkt.fog_ok || !g_pkt.fog_none) {
            d3d8_raster_fog_set(NULL);
            g_pkt.fog_ok = true, g_pkt.fog_none = true;
            g_pkt.st.fog_loads++;
        }
    }
    // ---- REG2, the texture factor, for a record that takes it (its program list leaves the register as it was)
    if (r->tfp != 0u) {
        const uint32_t tf = d3d8_gx_rgba(in->per->tfactor);

        if (!g_pkt.reg2_ok || g_pkt.reg2 != tf) {
            if (!PKT_MUT(4) || !g_pkt.reg2_ok) {
                if (lists) {
                    (void)wl_gx_direct_raw_preload(&w->list, WL_TEV_REG2, tf); // (the sync with the program list's pipe control)
                } else {
                    wl_tev_preload_one(WL_TEV_REG2, tf);
                }
            }
            g_pkt.reg2 = tf, g_pkt.reg2_ok = true;
            g_pkt.st.reg2_loads++;
        }
        g_z4.run_tf = tf;
    } else {
        g_z4.run_tf = z4_prog_of(r)->preload[WL_TEV_REG2];
    }
    dev->tev_last = NULL; // (the program GX holds is the record's: the next combine applies its own through the shadow)
    dev->tg_loaded = r->tg;
    g_z3.armed = false;
    // (libogc's lazy bits but the channels' dropped before the vertex list, as a raw run's close drops them: none expected)
    g_pkt.st.close_bits |= wl_gx_direct_raw_close();
    if (dry != 0u) {
        // (C8: the draw's state as a hit leaves it, its vertex list not called: the caller reads GX's registers, then closes)
        wl_gx_direct_raw_end();
        g_pkt.epoch = wl_gx_shadow_epoch();
        return true;
    }
    // ---- the draw's vertex list (Z1's), and the books its call makes (wl_d3d8_external_call's and _end's)
    if (!wl_gx_direct_list_call(g)) {
        wl_gx_direct_raw_end();
        wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_REFUSED);
        return pkt_refuse(WL_D3D8_PKT_CALL, why);
    }
    wl_gx_direct_raw_end();
    dev->dstats.ext_draws++;
    dev->dstats.ext_direct++;
    dev->dstats.ext_list_calls++;
    dev->dstats.ext_indices += g->vertices;
    dev->dstats.vbc_refs += g->vertices;
    dev->stats.vertices += g->vertices;
    dev->stats.draws++;
    if (dev->trace_draws != 0 && dev->frame >= dev->trace_frame) {
        d3d8_trace_draw(dev, 5u, 0u, 0u, false, true);
    }
    g_z4.st.runs++;
    g_pkt.st.draws++;
    g_pkt.st.ilit_draws += r->ilit != 0u;
    g_pkt.st.nonebound_draws += r->nonebound != 0u;
    g_pkt.epoch = wl_gx_shadow_epoch();
    return true;
}

// (d3d8_internal.h) a device entry that sends GX anything else while a segment is open: the segment closed first (the caller's
// exit should have run; counted as an entry's)
void d3d8_pkt_guard(WlD3d8Device *dev) {
    if (g_pkt_p == NULL) {
        d3d8_pkt_is_open = false;
        return;
    }
    g_pkt.st.guarded++;
    wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_ENTRY);
}

// ======================================================================================================================
// (xi packet runtime for the characters, P3 step 1, 2026-11-25; written for the port: docs/wii/p3-design.md sections 3-6,
// docs/wii.md "Characters on the packet runtime, P3 step 1") The PS2's LinkDisplayList, which CALLs a character group's packet
// with the group's light colours and the actor's matrices sent beside it: a character group (host/gxchars.c's stage B walk: a
// segment of a mesh, both halves read by index) drawn from its Z4 record (captured from an indexed external draw: device.h
// wl_d3d8_cpkt_capture) inside a segment of the zone's protocol, its lists called where GX holds another record's, its instance's
// matrices and the light set where GX holds another, the fog and the texture factor where they moved, then for each half its
// arrays (the direct layer's own setters, as begin and wl_d3d8_external_arrays set them) and the segment's vertex list. The light
// set is the characters' table's, kept under the caller's key by begin's own light step at a whole-path draw (cpkt_note).
// ======================================================================================================================
static void *(*g_cpk_alloc)(size_t bytes); // (xi P3 round 2: the caller's allocator of the tables, NULL the heap's)
void wl_d3d8_cpkt_mem(void *(*alloc)(size_t bytes)) {
    g_cpk_alloc = alloc;
}
// a table's bytes, zeroed: the caller's allocator's (never given back), else the heap's
static void *cpkt_table(size_t bytes, bool *heap) {
    void *p = g_cpk_alloc != NULL ? g_cpk_alloc(bytes) : NULL;

    *heap = p == NULL;
    return p != NULL ? p : calloc(1, bytes);
}
void wl_d3d8_cpkt_arm(bool on, uint32_t sets) {
    bool heap_c, heap_s;
    Cpkt *c;

    if (!on || g_cpk != NULL) {
        return; // (off: the tables stay, the records' programs with them: a lever's window off keeps them, as it keeps the records)
    }
    sets = sets < 16u ? 16u : sets > CPKT_SETS_MAX ? CPKT_SETS_MAX : sets;
    sets = (sets + 3u) & ~3u; // (four ways a bucket)
    c = (Cpkt *)cpkt_table(sizeof *c, &heap_c);
    if (c == NULL) {
        return;
    }
    c->set = (CpktSet *)cpkt_table(sets * sizeof *c->set, &heap_s);
    if (c->set == NULL) {
        if (heap_c) {
            free(c);
        }
        return;
    }
    c->nsets = sets;
    c->table_bytes = (uint32_t)(sizeof *c + sets * sizeof *c->set);
    g_cpk = c;
}
unsigned wl_d3d8_cpkt_programs_cap(void) {
    return CPKT_PROGS;
}

void wl_d3d8_cpkt_capture(WlD3d8Device *dev, uint64_t lkey) {
    if (g_cpk == NULL) {
        return;
    }
    wl_d3d8_z4_capture(dev, 0u);
    if (d3d8_z4_cap) {
        g_cpk->cap = true;
        g_cpk->pend_key = lkey, g_cpk->pend_mode = lkey != 0u ? 1u : 0u; // (its set kept with it)
        g_cpkt_pending = g_cpk->pend_mode != 0u;
    }
}

void wl_d3d8_cpkt_set_next(uint64_t lkey, unsigned mode) {
    if (g_cpk != NULL) {
        g_cpk->pend_key = lkey, g_cpk->pend_mode = lkey != 0u ? mode : 0u;
        g_cpkt_pending = g_cpk->pend_mode != 0u;
    }
}

// the set's bucket: four ways, the key's bits
static inline CpktSet *cpkt_bucket(uint64_t key) {
    const uint32_t nb = g_cpk->nsets >> 2;
    const uint32_t b = (uint32_t)((key ^ (key >> 29) ^ (key >> 47)) % nb);

    return &g_cpk->set[4u * b];
}

static CpktSet *cpkt_set_find(uint64_t key) {
    CpktSet *b;
    unsigned k;

    if (g_cpk == NULL || key == 0u) {
        return NULL;
    }
    if (g_cpk->last != NULL && g_cpk->last_key == key && g_cpk->last->valid && g_cpk->last->key == key) {
        return g_cpk->last;
    }
    b = cpkt_bucket(key);
    for (k = 0; k < 4u; k++) {
        if (b[k].valid && b[k].key == key) {
            g_cpk->last = &b[k], g_cpk->last_key = key;
            return &b[k];
        }
    }
    return NULL;
}

int wl_d3d8_cpkt_set_half(uint64_t lkey) {
    const CpktSet *l = cpkt_set_find(lkey);

    if (g_cpk != NULL) {
        g_cpk->st.sets_found += l != NULL;
        g_cpk->st.sets_missing += l == NULL;
    }
    return l != NULL ? (l->half ? 1 : 0) : -1;
}

void wl_d3d8_cpkt_reset(void) {
    if (g_cpk == NULL) {
        return;
    }
    g_cpk->nprogs = 0;
    memset(g_cpk->set, 0, g_cpk->nsets * sizeof *g_cpk->set);
    g_cpk->last = NULL;
    if (g_pkt_p != NULL) {
        g_pkt.held_cs = NULL, g_pkt.held_cs_ver = 0; // (what GX holds is loaded again: a slot filled again has another number anyway)
    }
}

unsigned wl_d3d8_cpkt_programs(void) {
    return g_cpk != NULL ? g_cpk->nprogs : 0u;
}

bool wl_d3d8_z4_rec_indexed(const WlD3d8Z4Rec *r) {
    return r != NULL && r->indexed != 0u;
}
uint64_t wl_d3d8_z4_rec_shape(const WlD3d8Z4Rec *r) {
    return r != NULL ? r->shape : 0u;
}
bool wl_d3d8_z4_rec_half(const WlD3d8Z4Rec *r) {
    return r != NULL && r->half;
}
int wl_d3d8_z4_rec_palette(const WlD3d8Z4Rec *r) {
    return r != NULL && r->pal != 0u ? (int)r->pal - 1 : -1;
}

const char *wl_d3d8_cpkt_unarmed_name(unsigned why) {
    static const char *const names[WL_D3D8_CPKT_UNARM_COUNT] = {"direct",       "gathered",    "colour words",     "stencil",
                                                                "processor-lit", "point pending", "point light", "half by vertices",
                                                                "vertex material", "palette colour words"};

    return why < (unsigned)WL_D3D8_CPKT_UNARM_COUNT ? names[why] : "?";
}

void wl_d3d8_cpkt_stats(WlD3d8CpktStats *out) {
    unsigned k, live = 0;

    if (g_cpk == NULL) {
        memset(out, 0, sizeof *out);
        return;
    }
    *out = g_cpk->st;
    for (k = 0; k < g_cpk->nsets; k++) {
        live += g_cpk->set[k].valid;
    }
    out->programs = g_cpk->nprogs, out->sets_live = live, out->table_bytes = g_cpk->table_bytes;
}

// two sets' words but their normal matrices (a run's, made for its instance), field by field (no padding read)
static bool cpkt_lighting_same(const WlGxDirectLighting *a, const WlGxDirectLighting *b) {
    return memcmp(a->direction, b->direction, sizeof a->direction) == 0 && memcmp(a->color, b->color, sizeof a->color) == 0 &&
           memcmp(a->ambient, b->ambient, sizeof a->ambient) == 0 &&
           memcmp(a->extra_direction, b->extra_direction, sizeof a->extra_direction) == 0 &&
           memcmp(a->extra_color, b->extra_color, sizeof a->extra_color) == 0 && memcmp(a->extra, b->extra, sizeof a->extra) == 0 &&
           memcmp(a->shared, b->shared, sizeof a->shared) == 0 && a->clamped == b->clamped && a->point == b->point &&
           memcmp(a->position, b->position, sizeof a->position) == 0 &&
           memcmp(a->attenuation, b->attenuation, sizeof a->attenuation) == 0;
}

// (begin's end, a key pending) the light set begin's own step made for the draw (d3d8_ff_begin, d3d8_ff_known: what
// d3d8_ff_lighting sends), kept under the caller's key (mode 1), or compared with the set kept under it (mode 2: the dry check's
// item 4, every field but the normal matrix, which a run makes for its instance). Only a set GX lights with lights of its own: no
// point light's choice, no half by the vertices, no vertex's material (a character's has none), not a direct draw's
static void cpkt_note(WlD3d8Device *dev, const WlD3d8External *x, const D3d8FfDraw *ffd, bool lit) {
    const uint64_t key = g_cpk->pend_key;
    const unsigned mode = g_cpk->pend_mode;
    CpktSet *l, *b;
    unsigned k;

    (void)dev;
    g_cpk->pend_mode = 0, g_cpkt_pending = false;
    if (key == 0u || x->direct) {
        return;
    }
    if (!lit) {
        g_cpk->st.not_lit++;
        return;
    }
    if (!ffd->gx_lit || ffd->pt_pending || ffd->half_pending || ffd->point || ffd->pl_kept != 0 || ffd->pl_dropped != 0 ||
        ffd->by_vtx || ffd->vtx_material) {
        g_cpk->st.set_refused++;
        return;
    }
    if (mode == 2u) {
        g_cpk->st.sets_compared++;
        l = cpkt_set_find(key);
        if (l == NULL || l->half != ffd->half || l->eye != ffd->eye || l->material != ffd->material ||
            !cpkt_lighting_same(&l->lighting, &ffd->lighting)) {
            g_cpk->st.sets_different++;
        }
        return;
    }
    l = cpkt_set_find(key);
    if (l == NULL) {
        // (the bucket's empty way, else its least recently used)
        b = cpkt_bucket(key);
        l = &b[0];
        for (k = 0; k < 4u; k++) {
            if (!b[k].valid) {
                l = &b[k];
                break;
            }
            l = b[k].stamp < l->stamp ? &b[k] : l;
        }
    }
    l->valid = true, l->key = key;
    l->lighting = ffd->lighting, l->material = ffd->material, l->half = ffd->half, l->eye = ffd->eye;
    l->stamp = ++g_cpk->clock, l->ver = ++g_cpk->clock; // (another number at each fill: GX's held set is compared by it)
    g_cpk->last = l, g_cpk->last_key = key;
    g_cpk->st.sets_kept++;
}

static void cpkt_arrays(const WlD3d8Z4Rec *r, const WlD3d8CpktIn *in, unsigned h);
// the second half's re-point, as wl_d3d8_external_arrays makes it: its arrays, GX's vertex cache emptied
static void cpkt_repoint(const WlD3d8Z4Rec *r, const WlD3d8CpktIn *in, unsigned h) {
    if (!CPKT_MUT(0)) {
        cpkt_arrays(r, in, h);
    }
    wl_gx_direct_arrays_changed();
}
// a half's arrays, as begin sets them (the position, each coordinate set the program sends, the normal when lit) and
// wl_d3d8_external_arrays sets them again for the mirrored half
static void cpkt_arrays(const WlD3d8Z4Rec *r, const WlD3d8CpktIn *in, unsigned h) {
    unsigned n;

    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, in->position[h], 12u);
    for (n = 0; n < D3D8_STAGES; n++) {
        if (r->sent & (1u << n)) {
            wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, in->texcoord, 8u);
        }
    }
    if (r->lit) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, in->normal[h], 12u);
    }
}

static const WlD3d8Z4Rec *g_cpkt_dry_rec; // (the dry draw's record: its second half's arrays, wl_d3d8_cpkt_dry_half)
// (xi P3 step 3) a palette record's dry draw: its second half's block, and the matrices its blocks were composed for
static const float *g_cpkt_dry_blk;
static bool g_cpkt_dry_pal;
static float g_cpkt_dry_pos[3][4], g_cpkt_dry_nrm[3][3];

bool wl_d3d8_cpkt_dry_matrices(float pos[3][4], float nrm[3][3]) {
    if (!g_cpkt_dry_pal) {
        return false;
    }
    memcpy(pos, g_cpkt_dry_pos, sizeof g_cpkt_dry_pos), memcpy(nrm, g_cpkt_dry_nrm, sizeof g_cpkt_dry_nrm);
    return true;
}

// (xi P3 step 3) a palette half's matrix arrays: its block's position matrices and (at +48) normal matrices, as gfx_gx_palskin.h
// points them before each half's list call (the vertex cache emptied with them)
static inline void cpkt_pal_arrays(const float *b) {
    wl_gx_direct_matrix_arrays(b, 96u, b + 12, 96u);
}
// (the half's block: the tests' mutation 4 gives the first's for both, the run's and the dry draw's alike)
static inline const float *cpkt_pal_block(const float *const blk[2], unsigned h) {
    return CPKT_MUT(4) ? blk[0] : blk[h];
}

bool wl_d3d8_cpkt_draw(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8CpktIn *in, unsigned *why) {
    Z4Raw *w = r != NULL ? r->raw : NULL;
    const bool lists = w != NULL && w->p != NULL;
    if (!pkt_state()) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    const unsigned dry = g_pkt.dry;
    CpktSet *ls = NULL;
    PktClass *c;
    WlD3d8PktIn pin;
    bool eye = false, use_eye;
    unsigned s, h;
    const int pal = wl_d3d8_z4_rec_palette(r);
    const float *blk[2] = {NULL, NULL};

    g_pkt.dry = 0;
    if (why != NULL) {
        *why = WL_D3D8_PKT_OK;
    }
    if (r == NULL || !r->indexed || g_cpk == NULL || (!lists && !g_pkt.model)) {
        return pkt_refuse(WL_D3D8_PKT_NOLISTS, why);
    }
    // ---- nothing sent until every refusal that needs none is passed (wl_d3d8_pkt_draw's, in its order)
    if (dev == NULL || in == NULL || in->world == NULL || in->per == NULL || in->position[0] == NULL || in->texcoord == NULL ||
        in->halves < 1u || in->halves > 2u || (in->halves == 2u && in->position[1] == NULL) ||
        (r->lit && (in->normal[0] == NULL || (in->halves == 2u && in->normal[1] == NULL))) || !g_z4_enabled || g_ext.open) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (!dev->frame_open || dev->gx_dirty || dev->batch.draws != 0 || dev->in_begin) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (in->list == NULL || in->list->bytes == 0u || in->list->shape != r->shape) {
        return pkt_refuse(WL_D3D8_PKT_NOLIST, why);
    }
    wl_hitclock_begin(WL_HC_CDLIGHT); // (xi: the set found)
    if (r->lit) {
        ls = cpkt_set_find(in->lkey);
        if (ls == NULL || (ls->half != r->half && !CPKT_MUT(1))) {
            return pkt_refuse(WL_D3D8_PKT_LIGHT, why);
        }
    }
    wl_hitclock_end(WL_HC_CDLIGHT);
    // ---- the instance slot's class (the zone's: begin's own bodies)
    pin.world = in->world, pin.inst = in->inst, pin.pass = in->pass, pin.zbias = in->zbias, pin.lskey = in->lkey;
    pin.per = in->per, pin.owner = NULL, pin.give = NULL, pin.ctx = NULL;
    c = pkt_class(dev, &pin, why);
    if (c == NULL) {
        return false;
    }
    if (c->ortho != r->ortho) {
        return pkt_refuse(WL_D3D8_PKT_DEPTH, why);
    }
    if (r->lit) {
        eye = c->eye;
        if (eye != ls->eye || eye != r->eye) {
            return pkt_refuse(WL_D3D8_PKT_EYE, why);
        }
    }
    use_eye = r->lit && eye && !c->ortho;
    if (use_eye) {
        pkt_class_eye(dev, c);
    }
    if (pal >= 0) {
        // ---- (xi P3 step 3) a palette record: its halves' blocks composed by the caller for the position and normal matrices this
        // run loads (the class's: begin's numbers, which a palette draw's begin gives its caller; the identity normal matrix unlit),
        // had before anything is sent
        float P[3][4], N[3][3];

        memcpy(P, use_eye ? c->pos_e : c->pos, sizeof P);
        if (r->lit) {
            d3d8_ff_normal_rows(g_pkt.nwv, eye && d3d8_ff_eye_flip(dev), N);
        } else {
            memset(N, 0, sizeof N);
            N[0][0] = N[1][1] = N[2][2] = 1.0f;
        }
        if (in->blocks == NULL || !in->blocks(in->owner, &P[0][0], &N[0][0], r->lit ? 1 : 0, blk) || blk[0] == NULL ||
            (in->halves > 1u && blk[1] == NULL)) {
            return pkt_refuse(WL_D3D8_PKT_PALETTE, why);
        }
        g_cpkt_dry_pal = dry != 0u;
        if (dry != 0u) {
            memcpy(g_cpkt_dry_pos, P, sizeof P), memcpy(g_cpkt_dry_nrm, N, sizeof N);
        }
    } else if (dry != 0u) {
        g_cpkt_dry_pal = false;
    }
    // ---- (xi P3 step 3) GX's current matrix a palette draw's (its vertices' bytes: wl_gx_direct_current_lost_get): a record of today's
    // arrays sets GX_PNMTX0 current again by its lists' matrix indices, as its whole path's layout would; a record whose lists write
    // none is refused before anything is sent (the whole path draws it, its layout setting the matrix back)
    const bool cur_lost = pal < 0 && wl_gx_direct_current_lost_get();
    const bool sets_current = lists ? w->matidx != 0u : true; // (the host's model: its layout's setter, replayed, sets it)
    if (cur_lost && (!sets_current || CPKT_MUT(5))) {
        g_cpk->st.current_refused++;
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    // ---- the device's books for the draw: its number, the target's draw, the textures' copies (the write watch asked)
    dev->draw++;
    (void)d3d8_target_draw(dev);
    if (dev->gx_dirty) {
        wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_REFUSED);
        return pkt_refuse(WL_D3D8_PKT_TARGET, why);
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        if ((r->looked & (1u << s)) != 0 && (r->nonebound & (1u << s)) == 0u &&
            !d3d8_texture_touch(dev, r->tex[s].t, r->tex[s].key, r->tex[s].img)) {
            return pkt_refuse(WL_D3D8_PKT_TEXTURE, why);
        }
    }
    // ---- the segment: a character one, opened again where GX moved behind it, the pass is another, or it held zone draws
    if (g_pkt.open && (wl_gx_shadow_epoch() != g_pkt.epoch || g_pkt.pass != in->pass || g_pkt.kind != 1u)) {
        wl_d3d8_pkt_exit(dev, g_pkt.kind != 1u ? WL_D3D8_PKT_EXIT_KIND
                              : g_pkt.pass != in->pass ? WL_D3D8_PKT_EXIT_PASS : WL_D3D8_PKT_EXIT_MOVED);
    }
    if (!g_pkt.open && !pkt_enter(dev, in->pass, 1u)) {
        return pkt_refuse(WL_D3D8_PKT_STATE, why);
    }
    if (dry == 1u) {
        pkt_held_forget(); // (C8: a full reload)
        g_pkt.st.dry_reset++;
    }
    g_pkt.st.dry += dry != 0u;
    // ---- GX: the record's lists, when it is not the record GX holds (the PS2's CONT)
    if ((r != g_pkt.last && !PKT_MUT(0)) || g_pkt.last == NULL || cur_lost) {
        if (lists) {
            unsigned k;
            wl_gx_direct_pkt_layout(&w->layout);
            wl_pkt_call(w->p->data, w->p->bytes);
            for (k = 0; k < 8u; k++) {
                if (w->mmask & (1u << k)) {
                    wl_pkt_call(w->m[k]->data, w->m[k]->bytes);
                }
            }
        } else {
            g_pkt_model_reg2 = g_pkt.reg2_ok ? g_pkt.reg2 : 0u;
            z4_replay(r, 0.0f, 1.0f, in->per, 2u);
            g_pkt.st.model_runs++;
        }
        g_pkt.last = r;
        g_pkt.reg2_ok = g_pkt.reg2_ok && r->tfp != 0u;
        g_pkt.st.lists_called++;
        if (cur_lost) {
            wl_gx_direct_current_lost_set(false); // (xi P3 step 3: the lists' matrix indices set GX_PNMTX0 current; the model's layout too)
        }
    } else {
        g_pkt.st.cont++;
    }
    // ---- the instance's position matrix and projection, when GX holds another class (or the eye's form of another)
    {
        const float (*pos)[4] = use_eye ? (const float (*)[4])c->pos_e : (const float (*)[4])c->pos;
        const float (*proj)[4] = use_eye ? (const float (*)[4])c->proj_e : (const float (*)[4])c->proj;

        if (g_pkt.held_pos != c->serial || g_pkt.held_pos_eye != use_eye) {
            if (!PKT_MUT(1) || g_pkt.held_pos == 0u) {
                wl_gx_direct_position_matrix(pos);
                if (!PKT_MUT(5) || g_pkt.held_pos == 0u) {
                    wl_gx_direct_projection(proj, c->ortho);
                }
            }
            g_pkt.held_pos = c->serial, g_pkt.held_pos_eye = use_eye;
            g_pkt.st.pos_loads++, g_pkt.st.proj_loads++;
        }
    }
    dev->dstats.xf_draws++;
    // ---- the lights: the set and the instance's normal matrix, when either is not what GX holds; the material
    wl_hitclock_begin(WL_HC_CDLIGHT); // (xi: the set loaded, added to the find's)
    if (r->lit) {
        if (g_pkt.held_cs != ls || g_pkt.held_cs_ver != ls->ver || g_pkt.held_nrm != c->serial || g_pkt.held_nrm_eye != eye) {
            if ((!PKT_MUT(2) && !CPKT_MUT(2)) || g_pkt.held_cs == NULL) {
                WlGxDirectLighting l = ls->lighting;

                d3d8_ff_normal_rows(g_pkt.nwv, eye && d3d8_ff_eye_flip(dev), l.normal_matrix);
                if (!wl_gx_direct_lighting_normal(&l)) {
                    (wl_gx_direct_lighting)(&l);
                    g_pkt.st.set_loads++;
                } else {
                    g_pkt.st.nrm_loads++;
                }
            }
            g_pkt.held_cs = ls, g_pkt.held_cs_ver = ls->ver, g_pkt.held_nrm = c->serial, g_pkt.held_nrm_eye = eye;
        }
        (wl_gx_direct_material)(0, ls->material); // (its own shadow: no send when GX holds it)
        dev->lit_half_last = r->half;
        ls->stamp = ++g_cpk->clock;
        dev->lit_half = r->half;
    }
    wl_hitclock_end(WL_HC_CDLIGHT);
    // ---- the fog: the record's type and range table, the instance's planes (C2), the group's levels and colour
    if (!r->fog_looked) {
        pkt_fog_find(r);
    }
    if (r->fog_op) {
        if (r->fog_len >= sizeof(WlGxDirectFog)) {
            WlGxDirectFog f;

            memcpy(&f, r->ops + r->fog_at, sizeof f);
            f.near = c->fn, f.far = c->ffar;
            d3d8_raster_fog_shape(&f, in->per->fog_start, in->per->fog_end, in->per->fog_density);
            f.rgba = d3d8_gx_rgba(in->per->fog_color);
            if (!g_pkt.fog_ok || g_pkt.fog_none || !fog_same(&f, &g_pkt.fog)) {
                if (!PKT_MUT(3) || !g_pkt.fog_ok) {
                    d3d8_raster_fog_set(&f);
                }
                g_pkt.fog = f, g_pkt.fog_ok = true, g_pkt.fog_none = false;
                g_pkt.st.fog_loads++;
            }
        } else if (!g_pkt.fog_ok || !g_pkt.fog_none) {
            d3d8_raster_fog_set(NULL);
            g_pkt.fog_ok = true, g_pkt.fog_none = true;
            g_pkt.st.fog_loads++;
        }
    }
    // ---- REG2, the texture factor, for a record that takes it
    if (r->tfp != 0u) {
        const uint32_t tf = d3d8_gx_rgba(in->per->tfactor);

        if (!g_pkt.reg2_ok || g_pkt.reg2 != tf) {
            if (!PKT_MUT(4) || !g_pkt.reg2_ok) {
                if (lists) {
                    (void)wl_gx_direct_raw_preload(&w->list, WL_TEV_REG2, tf);
                } else {
                    wl_tev_preload_one(WL_TEV_REG2, tf);
                }
            }
            g_pkt.reg2 = tf, g_pkt.reg2_ok = true;
            g_pkt.st.reg2_loads++;
        }
        g_z4.run_tf = tf;
    } else {
        g_z4.run_tf = z4_prog_of(r)->preload[WL_TEV_REG2];
    }
    dev->tev_last = NULL;
    dev->tg_loaded = r->tg;
    g_z3.armed = false;
    // ---- the first half's arrays (begin's), GX's vertex cache emptied where the whole path's rule empties it
    cpkt_arrays(r, in, 0u);
    if (in->inval0) {
        wl_gx_direct_arrays_changed();
    }
    if (pal >= 0) {
        cpkt_pal_arrays(blk[0]); // (xi P3 step 3: the first half's block, as the palette's whole path points it before its call)
    }
    g_pkt.st.close_bits |= wl_gx_direct_raw_close();
    if (dry != 0u) {
        // (C8: the group's state and first half's arrays as a hit leaves them, its vertex lists not called: the caller reads GX's
        // registers, may set the second half's (wl_d3d8_cpkt_dry_half) and read again, then closes)
        wl_gx_direct_arrays_send();
        wl_gx_direct_raw_end();
        g_cpkt_dry_rec = r;
        g_cpkt_dry_blk = cpkt_pal_block(blk, 1u);
        g_pkt.epoch = wl_gx_shadow_epoch();
        return true;
    }
    // ---- each half's vertex list (the segment's), the second's arrays set first as the whole path's re-point sets them (a palette
    // record's: the bind columns both halves', the second half's block pointed at instead)
    for (h = 0; h < in->halves; h++) {
        if (h != 0u && pal >= 0) {
            cpkt_pal_arrays(cpkt_pal_block(blk, h));
        } else if (h != 0u) {
            cpkt_repoint(r, in, h);
        }
        if (!wl_gx_direct_list_call(in->list)) {
            wl_gx_direct_raw_end();
            wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_REFUSED);
            if (h == 0u) {
                return pkt_refuse(WL_D3D8_PKT_CALL, why);
            }
            g_pkt.st.refused[WL_D3D8_PKT_CALL]++; // (the second refused after the first: the shape is the first's; never seen)
            break;
        }
        dev->dstats.ext_list_calls++;
        dev->dstats.ext_indices += in->list->vertices;
        dev->dstats.vbc_refs += in->list->vertices;
        dev->stats.vertices += in->list->vertices;
        g_cpk->st.halves++;
        g_cpk->st.pal_halves += pal >= 0 ? 1u : 0u;
    }
    if (pal >= 0) {
        // (xi P3 step 3: the lists' indexed loads wrote GX's position and normal matrices behind every belief, as a palette draw's
        // end forgets them (wl_d3d8_external_end): the direct layer's, and the segment's held class and normal matrix)
        if (!CPKT_MUT(3)) {
            wl_gx_direct_matrices_forget();
            g_pkt.held_pos = 0u, g_pkt.held_nrm = 0u;
        }
        wl_gx_direct_current_lost_set(true); // (each vertex's matrix byte made GX's current matrix another: wl_gx_direct_layout's rule)
        g_cpk->st.pal_draws++;
    }
    wl_gx_direct_raw_end();
    dev->dstats.ext_draws++;
    dev->stats.draws++;
    if (dev->trace_draws != 0 && dev->frame >= dev->trace_frame) {
        d3d8_trace_draw(dev, 5u, 0u, 0u, false, true);
    }
    g_z4.st.runs++;
    g_pkt.st.draws++;
    g_cpk->st.draws++;
    g_pkt.epoch = wl_gx_shadow_epoch();
    return true;
}

void wl_d3d8_cpkt_dry_half(WlD3d8Device *dev, const WlD3d8CpktIn *in) {
    (void)dev;
    if (g_cpkt_dry_rec == NULL || in == NULL || in->halves != 2u) {
        return;
    }
    if (g_cpkt_dry_rec->pal != 0u && g_cpkt_dry_blk != NULL) {
        cpkt_pal_arrays(g_cpkt_dry_blk); // (xi P3 step 3: a palette record's second half: its block, the bind columns kept)
    } else {
        cpkt_repoint(g_cpkt_dry_rec, in, 1u);
    }
    g_cpkt_dry_blk = NULL;
    wl_gx_direct_arrays_send();
    if (g_cpk != NULL) {
        g_cpk->st.dry_halves++;
    }
    g_cpkt_dry_rec = NULL;
}

#include "draw_zgx.inc" // (xi zonegx: the zone natively into GX, the device's cold makers)
