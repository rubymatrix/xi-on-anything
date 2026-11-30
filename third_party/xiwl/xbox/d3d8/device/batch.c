// SPDX-License-Identifier: MIT
// xbox/d3d8/device: immediate mode (Begin, SetVertexData*, End), its draws gathered. the test title draws its text, HUD and
// effects so: half its draws, each a fan of 4 vertices through a vertex program, w 1, its states set again between two
// of them to the values they had. Each draw was a whole d3d8_draw (the pixel shader's program, the stencil, the
// raster states, the view, the layout, a GX primitive) for 4 vertices.
//
// Now a vertex takes only the registers the draw's state reads (the program's inputs, or the fixed function's) from
// the current values, into dev->inputs, where d3d8_draw reads them. A draw whose vertices the processor makes
// (pre-transformed; a vertex program's too before the xi trim) waits at its End; the next one joins it when its primitive merges with it
// (lists, strips and fans as triangles, quads, lines, points) and nothing it draws with changed in between. The
// pending draws are drawn as one before a setter changes a state (device.c compares each value), before any other
// draw, a clear, a present, a target switch, a Lock or Register (the guest's bridge: guest.c), a read of what they draw
// into, and when 256 vertices are gathered: as one primitive of their references, a strip or fan as the list
// draw.c's orthographic path makes it (the same triangles in the same order). One alone is drawn as it was.
//
// The merged draw is the draws' own when every one of them is orthographic (draw.c's fit: no w in front, or every w
// the same) and no volume texture takes the draw's mean slice: d3d8_batch_whole checks this once the vertices are
// made, and else the draws are drawn one at a time as before (WlD3d8DrawStats.batch_split).
//
// The switch d3d8batchold (wl_d3d8_set_batch_old): every register of every vertex kept (dev->imm) and each draw drawn
// at its End, as before.
#include <string.h>

#include "wl/base/base.h"
#include "xbox/d3d8/device/d3d8_internal.h"

static bool g_batch_old;

void wl_d3d8_set_batch_old(bool on) {
    if (on && !g_batch_old) {
        WL_LOG_I(D3D8_TAG, "immediate mode's draws drawn at each End, as before (d3d8batchold)");
    }
    g_batch_old = on;
}

bool d3d8_batch_old(void) {
    return g_batch_old;
}

// the merged primitive a draw's joins (0: none: drawn alone), and the references it adds (whole primitives only)
static uint32_t kind_of(uint32_t prim) {
    switch (prim) {
    case 1: return 1u;
    case 2: return 2u;
    case 5: case 6: case 7: case 10: return 5u;
    case 8: return 8u;
    default: return 0u;
    }
}

static uint32_t refs_of(uint32_t prim, uint32_t count) {
    switch (prim) {
    case 1: return count;
    case 2: return count - count % 2u;
    case 5: return count - count % 3u;
    case 6: case 7: case 10: return count >= 3u ? 3u * (count - 2u) : 0u;
    case 8: return count - count % 4u;
    default: return 0u;
    }
}

// a draw's references into the merged primitive (its vertices from `first`): a strip's alternate windings and a
// fan's triangles as draw.c's prims_to_list makes them
static void refs_put(uint32_t *r, uint32_t prim, uint32_t first, uint32_t count) {
    uint32_t i, n = refs_of(prim, count), k = 0;

    if (prim == 6 || prim == 7 || prim == 10) {
        for (i = 0; i + 2u < count; i++) {
            if (prim != 6) {
                r[k++] = first;
                r[k++] = first + i + 1u;
                r[k++] = first + i + 2u;
            } else if ((i & 1u) == 0) {
                r[k++] = first + i;
                r[k++] = first + i + 1u;
                r[k++] = first + i + 2u;
            } else {
                r[k++] = first + i + 1u;
                r[k++] = first + i;
                r[k++] = first + i + 2u;
            }
        }
        return;
    }
    for (i = 0; i < n; i++) {
        r[i] = first + i;
    }
}

// one draw from dev->inputs[0..count) as it was drawn alone
static void draw_alone(WlD3d8Device *dev, uint32_t prim, uint32_t count) {
    D3d8DrawSource src;

    memset(&src, 0, sizeof src);
    src.imm = (const float (*)[D3D8_REGS][4])dev->inputs;
    d3d8_draw(dev, prim, count, NULL, 0, &src);
}

// the vertices from `from` on moved to dev->inputs[0..)
static void inputs_down(WlD3d8Device *dev, uint32_t from, uint32_t n) {
    if (from != 0 && n != 0) {
        memmove(dev->inputs[0], dev->inputs[from], (size_t)n * sizeof dev->inputs[0]);
    }
}

void d3d8_batch_flush(WlD3d8Device *dev) {
    D3d8Batch *b = &dev->batch;
    uint32_t draws = b->draws, verts = b->verts, i;

    if (draws == 0) {
        return;
    }
    b->draws = 0; // (taken out first: a flush d3d8_draw's own calls make finds none)
    b->verts = 0;
    if (draws == 1) {
        draw_alone(dev, b->sub[0].prim, b->sub[0].count);
    } else {
        D3d8DrawSource src;
        uint32_t before = dev->stats.draws, count = 0;

        memset(&src, 0, sizeof src);
        src.imm = (const float (*)[D3D8_REGS][4])dev->inputs;
        src.imm_n = verts;
        src.merged = true;
        b->split = false;
        b->merging = draws;
        d3d8_draw(dev, b->kind, b->refs_n, b->refs, 0, &src);
        b->merging = 0;
        if (b->split) {
            // (each from the start of the gathered vertices, in order: a later one is never under an earlier's)
            dev->dstats.batch_split++;
            for (i = 0; i < draws; i++) {
                inputs_down(dev, b->sub[i].first, b->sub[i].count);
                draw_alone(dev, b->sub[i].prim, b->sub[i].count);
            }
        } else {
            dev->dstats.batch_draws++;
            dev->dstats.batch_merged += draws;
            if ((dev->dstats.batch_draws & 0xFFFu) == 1u) {
                WL_LOG_I(D3D8_TAG, "immediate mode: %u merged draws drew %u of the title's (%u drawn one at a time "
                         "after all)", (unsigned)dev->dstats.batch_draws, (unsigned)dev->dstats.batch_merged,
                         (unsigned)dev->dstats.batch_split);
            }
            if (dev->stats.draws != before) {
                // (the title's draws and vertices counted, not the merged one's)
                for (i = 0; i < draws; i++) {
                    count += b->sub[i].count;
                }
                dev->stats.draws += draws - 1u;
                dev->stats.vertices += count - b->refs_n;
            }
        }
    }
    b->refs_n = 0;
    // (an open draw's vertices, when a flush comes between its Begin and End, moved to the start)
    inputs_down(dev, verts, b->n - verts);
    b->open = b->open >= verts ? b->open - verts : 0u;
    b->n -= verts;
}

void wl_d3d8_batch_flush(WlD3d8Device *dev) {
    if (dev != NULL) {
        d3d8_batch_flush(dev);
    }
}

bool d3d8_batch_whole(WlD3d8Device *dev, uint32_t m, bool perspective, const D3d8Combine *c) {
    D3d8Batch *b = &dev->batch;
    uint32_t s, i;

    if (perspective || c->x.volume != 0) {
        b->split = true;
        return false;
    }
    // each draw alone orthographic too: draw.c's fit finds no w in front of the eye, or every w the same (its tests);
    // at once when every vertex has the same w (the test title's: 1)
    i = 1;
    while (i < m && dev->verts[i].w == dev->verts[0].w) {
        i++;
    }
    if (i >= m) {
        return true;
    }
    for (s = 0; s < b->merging; s++) {
        const D3d8BatchDraw *d = &b->sub[s];
        uint32_t lo = m, hi = m;

        for (i = d->first; i < d->first + d->count && i < m; i++) {
            const D3d8Vertex *v = &dev->verts[i];

            if (!(v->w > 1e-6f)) {
                continue;
            }
            if (lo == m || 1.0f / v->w < 1.0f / dev->verts[lo].w) {
                lo = i;
            }
            if (hi == m || 1.0f / v->w > 1.0f / dev->verts[hi].w) {
                hi = i;
            }
        }
        if (lo != m && 1.0 / (double)dev->verts[hi].w - 1.0 / (double)dev->verts[lo].w >
                           1e-6 * (1.0 / (double)dev->verts[hi].w)) {
            b->split = true;
            return false;
        }
    }
    return true;
}

void d3d8_batch_stats(const WlD3d8Device *dev, WlD3d8Stats *out) {
    out->draws += dev->batch.draws;
    out->vertices += dev->batch.verts;
}

void d3d8_batch_vs_gone(WlD3d8Device *dev, const WlD3d8VertexShader *vs) {
    (void)vs; // (a program's inputs were kept by it: no programs now, xi trim)
    if (dev != NULL) {
        d3d8_batch_flush(dev);
    }
}

// ---- Begin, SetVertexData*, End ---------------------------------------------------------------------------------

void wl_d3d8_begin(WlD3d8Device *dev, uint32_t prim) {
    D3d8Batch *b;
    bool rhw, ok;

    if (dev == NULL) {
        return;
    }
    if (g_batch_old) {
        dev->in_begin = true;
        dev->begin_prim = prim;
        dev->imm_count = 0;
        return;
    }
    b = &dev->batch;
    b->n = b->verts; // (a Begin with no End before it: that draw's vertices dropped, as before)
    rhw = dev->vs != NULL ? dev->vs->rhw : (dev->fvf & D3D8_FVF_POSITION_MASK) == D3D8_FVF_XYZRHW;
    ok = rhw && kind_of(prim) != 0 && dev->trace_draws == 0 && dev->skip_last == 0;
    if (b->draws != 0 && (!ok || kind_of(prim) != b->kind)) {
        d3d8_batch_flush(dev);
    }
    dev->in_begin = true;
    dev->begin_prim = prim;
    b->open = b->n;
    b->open_ok = ok;
    // (fetchlive: the registers the fixed function's state reads, light.c d3d8_ff_live; the state cannot change before
    // the End)
    b->live = d3d8_ff_live(dev, NULL, rhw, d3d8_drawself_old() || dev->trace_draws != 0);
}

void wl_d3d8_set_vertex_data(WlD3d8Device *dev, uint32_t reg, const float v[4]) {
    D3d8Batch *b;
    float (*dst)[4];
    uint32_t live;

    if (dev == NULL || v == NULL || reg >= D3D8_REGS) {
        return;
    }
    memcpy(dev->current[reg], v, sizeof dev->current[reg]);
    if (reg != D3D8_VSDE_POSITION || !dev->in_begin) {
        return;
    }
    // a write of the position ends a vertex: it takes the current values of the registers its state reads
    if (g_batch_old) {
        dev->imm = d3d8_grow(dev, dev->imm, &dev->imm_cap, dev->imm_count + 1u, sizeof *dev->imm, true);
        if (dev->imm == NULL) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, dev->imm_count + 1u);
            dev->imm_count = 0;
            return;
        }
        memcpy(dev->imm[dev->imm_count++], dev->current, sizeof dev->current);
        return;
    }
    b = &dev->batch;
    if (b->n >= dev->inputs_cap) {
        dev->inputs = d3d8_grow(dev, dev->inputs, &dev->inputs_cap, b->n + 1u, sizeof *dev->inputs, true);
        if (dev->inputs == NULL) {
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, b->n + 1u);
            b->draws = b->verts = b->n = b->open = b->refs_n = 0; // (nothing gathered is left to draw)
            return;
        }
    }
    dst = dev->inputs[b->n++];
    for (live = b->live; live != 0; live &= live - 1u) {
        uint32_t r = (uint32_t)__builtin_ctz(live);

        memcpy(dst[r], dev->current[r], sizeof dst[r]);
    }
}

void wl_d3d8_end(WlD3d8Device *dev) {
    D3d8Batch *b;
    uint32_t count, refs, prim;

    if (dev == NULL || !dev->in_begin) {
        return;
    }
    dev->in_begin = false;
    prim = dev->begin_prim;
    if (g_batch_old) {
        D3d8DrawSource src;

        memset(&src, 0, sizeof src);
        src.imm = (const float (*)[D3D8_REGS][4])dev->imm;
        if (dev->imm_count != 0) {
            d3d8_draw(dev, prim, dev->imm_count, NULL, 0, &src);
        }
        dev->imm_count = 0;
        return;
    }
    b = &dev->batch;
    count = b->n - b->open;
    if (count == 0) {
        return;
    }
    refs = refs_of(prim, count);
    if (b->open_ok && b->draws != 0 && (b->refs_n + refs > D3D8_BATCH_REFS || b->draws >= D3D8_BATCH_DRAWS)) {
        d3d8_batch_flush(dev); // (full: this one, its vertices moved to the start, begins the next)
    }
    if (b->open_ok && refs <= D3D8_BATCH_REFS) {
        if (b->draws == 0) {
            b->kind = kind_of(prim);
        }
        refs_put(&b->refs[b->refs_n], prim, b->open, count);
        b->refs_n += refs;
        b->sub[b->draws].prim = prim;
        b->sub[b->draws].first = b->open;
        b->sub[b->draws].count = count;
        b->draws++;
        b->verts = b->n;
        if (b->n >= D3D8_BATCH_VERTICES) {
            d3d8_batch_flush(dev);
        }
        return;
    }
    // drawn alone, now: the pending ones first (this one's vertices then moved to the start)
    d3d8_batch_flush(dev);
    b->n = 0;
    draw_alone(dev, prim, count);
}
