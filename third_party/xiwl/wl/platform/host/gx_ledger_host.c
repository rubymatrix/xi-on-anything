// SPDX-License-Identifier: MIT
// The GX state ledger's feed on the host (gx_ledger.h): the state the host's stubs keep (the direct layer's,
// gx_direct_host.h; the last TEV program, tev_host.h) read into the slots. Each of the direct layer's setters and
// the TEV's apply is wrapped (gx_ledger_wrap_host.c, the linker's --wrap): after the call its slots are told
// as set by whoever runs then, whatever their value (a renderer's call that sets what a helper left is the
// renderer's). At each boundary (a helper's start and end, a primitive) every slot is read again and told where its
// value moved (a path no wrapper sees). The host keeps what the direct layer and the TEV set (the projection,
// viewport, scissor, blend, depth and alpha tests, colour updates, cull, the layout and its arrays, the position
// matrix, the generators, the lighting, the TEV and the texture maps): what the console's libogc calls set besides
// (a quad's descriptor, its format, its matrix, its TEV) is the console's ledger's alone.
#include <stddef.h>
#include <string.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_ledger.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_ledger_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/tev.h"

static uint32_t fbits(float f) {
    uint32_t w;

    memcpy(&w, &f, sizeof w);
    return w;
}

static void floats(uint32_t *w, const float *f, unsigned n) {
    unsigned i;

    for (i = 0; i < n; i++) {
        w[i] = fbits(f[i]);
    }
}

// (`force`: a call set it, told whatever its value; else told only where it moved)
static void put(bool force, unsigned slot, const uint32_t *w, unsigned n, uint32_t aux, bool raw) {
    uint32_t h = wl_gx_ledger_hash(w, n);

    if (force) {
        wl_gx_ledger_set(slot, h, aux, raw ? w : NULL, raw ? (n < 4u ? n : 4u) : 0u);
    } else {
        wl_gx_ledger_set_changed(slot, h, aux, raw ? w : NULL, raw ? (n < 4u ? n : 4u) : 0u);
    }
}

static uint32_t g_unowned; // (the last program's registers read and not owned)

void wl_gx_ledger_host_tev_read(bool force) {
    const WlTevProgram *p = wl_host_tev_last();
    unsigned i, k, written_c = 0, written_a = 0, reads = 0;
    uint32_t w[8];

    if (p == NULL) {
        return;
    }
    w[0] = p->stage_count;
    put(force, WL_GX_LEDGER_NUM_TEV_STAGES, w, 1, p->stage_count, true);
    for (i = 0; i < p->stage_count && i < WL_TEV_MAX_STAGES; i++) {
        const WlTevStage *st = &p->stages[i];
        const WlTevHalf *h[2] = {&st->color, &st->alpha};
        unsigned rc = 0, ra = 0;

        w[0] = st->texcoord;
        w[1] = st->texmap;
        w[2] = st->channel;
        put(force, WL_GX_LEDGER_TEV_ORDER + i, w, 3,
            st->texcoord | (uint32_t)st->texmap << 8 | (uint32_t)st->channel << 20, false);
        w[0] = st->ras_swap;
        w[1] = st->tex_swap;
        put(force, WL_GX_LEDGER_TEV_SWAP + i, w, 2, st->ras_swap | (uint32_t)st->tex_swap << 8, false);
        w[0] = st->kcsel;
        put(force, WL_GX_LEDGER_TEV_KCSEL + i, w, 1, st->kcsel, false);
        w[0] = st->kasel;
        put(force, WL_GX_LEDGER_TEV_KASEL + i, w, 1, st->kasel, false);
        for (k = 0; k < 2; k++) {
            w[0] = h[k]->in[0];
            w[1] = h[k]->in[1];
            w[2] = h[k]->in[2];
            w[3] = h[k]->in[3];
            put(force, (k == 0 ? WL_GX_LEDGER_TEV_COLOR_IN : WL_GX_LEDGER_TEV_ALPHA_IN) + i, w, 4,
                w[0] | w[1] << 8 | w[2] << 16 | w[3] << 24, false);
            w[0] = h[k]->op;
            w[1] = h[k]->bias;
            w[2] = h[k]->scale;
            w[3] = h[k]->clamp;
            w[4] = h[k]->dest;
            put(force, (k == 0 ? WL_GX_LEDGER_TEV_COLOR_OP : WL_GX_LEDGER_TEV_ALPHA_OP) + i, w, 5, h[k]->dest, false);
        }
        // (the registers it reads before a stage writes them)
        for (k = 0; k < 4; k++) {
            unsigned c = st->color.in[k], a = st->alpha.in[k];

            if (c < 8u) {
                if (c & 1u) {
                    ra |= 1u << (c / 2u);
                } else {
                    rc |= 1u << (c / 2u);
                }
            }
            if (a < 4u) {
                ra |= 1u << a;
            }
        }
        reads |= (rc & ~written_c) | (ra & ~written_a);
        written_c |= 1u << (st->color.dest & 3u);
        written_a |= 1u << (st->alpha.dest & 3u);
    }
    g_unowned = reads & ~(uint32_t)p->preload_mask;
    for (i = 0; i < WL_TEV_SWAP_TABLES; i++) {
        w[0] = p->swap[i][0];
        w[1] = p->swap[i][1];
        w[2] = p->swap[i][2];
        w[3] = p->swap[i][3];
        put(force, WL_GX_LEDGER_SWAP_TABLE + i, w, 4, 0, false);
    }
    for (i = 0; i < WL_TEV_KONST_SLOTS; i++) {
        if (p->konst_mask & (1u << i)) {
            put(force, WL_GX_LEDGER_KCOLOR + i, &p->konst[i], 1, 0, false);
        }
    }
    for (i = 0; i < WL_TEV_REG_COUNT; i++) {
        if (p->preload_mask & (1u << i)) {
            put(force, WL_GX_LEDGER_TEV_REG + i, &p->preload[i], 1, 0, false);
        }
    }
}

void wl_gx_ledger_host_projection_read(bool force) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[17];

    floats(w, &s->projection[0][0], 16);
    w[16] = s->orthographic;
    put(force, WL_GX_LEDGER_PROJECTION, w, 17, s->orthographic, false);
}

void wl_gx_ledger_host_viewport_read(bool force) {
    uint32_t w[4];

    floats(w, wl_host_gx_direct()->viewport, 4);
    put(force, WL_GX_LEDGER_VIEWPORT, w, 4, 0, true);
}

void wl_gx_ledger_host_scissor_read(bool force) {
    put(force, WL_GX_LEDGER_SCISSOR, wl_host_gx_direct()->scissor, 4, 0, true);
}

void wl_gx_ledger_host_raster_read(bool force, unsigned which) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[3];

    if (which & 1u) {
        w[0] = (uint32_t)s->blend_mode;
        w[1] = (uint32_t)s->blend_source;
        w[2] = (uint32_t)s->blend_destination;
        put(force, WL_GX_LEDGER_BLEND, w, 3, w[0], true);
    }
    if (which & 2u) {
        w[0] = s->z_test;
        w[1] = (uint32_t)s->z_func;
        w[2] = s->z_write;
        put(force, WL_GX_LEDGER_ZMODE, w, 3, w[0], true);
    }
    if (which & 4u) {
        w[0] = s->z_early;
        put(force, WL_GX_LEDGER_ZCOMPLOC, w, 1, w[0], true);
    }
    if (which & 8u) {
        w[0] = (uint32_t)s->alpha_func;
        w[1] = s->alpha_ref;
        put(force, WL_GX_LEDGER_ALPHA_COMPARE, w, 2, w[0], true);
    }
    if (which & 16u) {
        w[0] = s->color_update;
        put(force, WL_GX_LEDGER_COLOR_UPDATE, w, 1, w[0], true);
        w[0] = s->alpha_update;
        put(force, WL_GX_LEDGER_ALPHA_UPDATE, w, 1, w[0], true);
    }
    if (which & 32u) {
        w[0] = (uint32_t)s->cull;
        put(force, WL_GX_LEDGER_CULL, w, 1, w[0], true);
    }
}

void wl_gx_ledger_host_matrix_read(bool force) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[13];

    w[0] = 0;
    put(force, WL_GX_LEDGER_CURRENT_MTX, w, 1, 0, true); // (the host's one position matrix: PNMTX0)
    if (s->position_matrix_set) {
        floats(w, &s->position_matrix[0][0], 12);
        w[12] = 1;
    } else {
        memset(w, 0, sizeof w); // (the identity)
    }
    put(force, WL_GX_LEDGER_XF_MTX, w, 13, 0, false);
}

// the layout: in the descriptor's first slot; whether attribute n is indexed in slot 1 + n (the direct layer's
// attributes, not GX_VA_*); the channels and the generators' count from it
void wl_gx_ledger_host_layout_read(bool force) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    const WlGxDirectLayout *l = &s->layout;
    uint32_t w[9];
    unsigned i, gens;

    w[0] = l->colors;
    w[1] = l->texcoords;
    w[2] = l->texcoord_s;
    w[3] = l->texcoords_generated;
    w[4] = l->indexed;
    w[5] = l->texcoords_projected;
    w[6] = l->lit;
    w[7] = l->colors_register;
    w[8] = l->texcoords_sphere;
    put(force, WL_GX_LEDGER_VTXDESC, w, 9, 1, false);
    for (i = 0; i < 12; i++) {
        w[0] = (l->indexed >> i) & 1u ? 3u : 0u;
        put(force, WL_GX_LEDGER_VTXDESC + 1u + i, w, 1, w[0], false);
    }
    w[0] = l->colors;
    put(force, WL_GX_LEDGER_NUM_CHANS, w, 1, l->colors, true);
    w[0] = l->lit;
    w[1] = l->colors_register;
    put(force, WL_GX_LEDGER_CHAN_CTRL, w, 2, (l->lit != 0 ? 1u : 0u) | 1u << 8, false);
    for (gens = 8; gens > 0 && !(((unsigned)l->texcoords | l->texcoords_generated | l->texcoords_projected |
                                  l->texcoords_normal_sphere) &
                                 (1u << (gens - 1u)));
         gens--) {
    }
    w[0] = gens;
    put(force, WL_GX_LEDGER_NUM_TEXGENS, w, 1, gens, true);
}

void wl_gx_ledger_host_arrays_read(bool force) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[2];
    unsigned i;

    for (i = 0; i < 12; i++) {
        w[0] = (uint32_t)(uintptr_t)s->arrays[i];
        w[1] = s->array_strides[i];
        put(force, WL_GX_LEDGER_ARRAY + 1u + i, w, 2, 0, false);
    }
}

void wl_gx_ledger_host_lighting_read(bool force) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    const uint32_t *lw = (const uint32_t *)(const void *)&s->lighting;

    put(force, WL_GX_LEDGER_LIGHT, lw, (unsigned)(offsetof(WlGxDirectLighting, extra) / sizeof(uint32_t)), 0, false);
}

void wl_gx_ledger_host_texgens_read(bool force, unsigned only) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[10];
    unsigned i;

    for (i = 0; i < 8; i++) {
        if (only < 8u && i != only) {
            continue;
        }
        memset(w, 0, sizeof w); // (one not set: the layout's own generator, whatever the stub keeps)
        w[0] = s->texgen[i].set;
        if (s->texgen[i].set) {
            w[1] = s->texgen[i].source;
            floats(&w[2], &s->texgen[i].m[0][0], 8);
        }
        put(force, WL_GX_LEDGER_TEXGEN + i, w, 10, 0xFFu | 0xFFu << 8, false); // (its matrix in its value)
    }
}

void wl_gx_ledger_host_maps_read(bool force, unsigned only) {
    const WlHostGxDirect *s = wl_host_gx_direct();
    uint32_t w[13];
    unsigned i;

    for (i = 0; i < 8; i++) {
        const WlGxSampler *sm = &s->samplers[i];

        if (only < 8u && i != only) {
            continue;
        }
        memcpy(w, s->map_objects[i].opaque, sizeof s->map_objects[i].opaque);
        w[8] = s->map_kind[i];
        w[9] = (uint32_t)(uintptr_t)s->textures[i];
        w[10] = (uint32_t)sm->wrap_s | (uint32_t)sm->wrap_t << 8 | (uint32_t)sm->min_filter << 16 |
                (uint32_t)sm->mag_filter << 24;
        w[11] = fbits(sm->lod_bias) ^ (sm->pinned ? 1u : 0u);
        w[12] = (uint32_t)(uintptr_t)s->tluts[i].entries ^ s->tluts[i].count ^ (uint32_t)s->tlut_loaded[i] << 31;
        put(force, WL_GX_LEDGER_TEXMAP + i, w, 13, 0, false);
    }
}

void wl_gx_ledger_host_sync(void) {
    wl_gx_ledger_host_projection_read(false);
    wl_gx_ledger_host_viewport_read(false);
    wl_gx_ledger_host_scissor_read(false);
    wl_gx_ledger_host_raster_read(false, 0x3Fu);
    wl_gx_ledger_host_matrix_read(false);
    wl_gx_ledger_host_layout_read(false);
    wl_gx_ledger_host_arrays_read(false);
    wl_gx_ledger_host_lighting_read(false);
    wl_gx_ledger_host_texgens_read(false, 8);
    wl_gx_ledger_host_maps_read(false, 8);
    wl_gx_ledger_host_tev_read(false);
}

void wl_gx_ledger_host_primitive(void) {
    wl_gx_ledger_primitive(7); // (the direct layer's format)
    wl_gx_ledger_note_unowned(g_unowned);
}
