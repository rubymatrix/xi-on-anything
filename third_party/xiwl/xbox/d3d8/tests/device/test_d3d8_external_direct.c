// SPDX-License-Identifier: MIT
// (xi gxzone, 2026-11-23; written for the port: docs/wii.md "The zone on GX, PS2-style") The direct external draw
// (device.h WlD3d8External.direct, wl_d3d8_external_record_direct, _send_direct): a zone-like model, FFXI's FVF 0x152
// (the position, the normal, a D3DCOLOR with alpha, one coordinate set: 36 bytes a vertex), drawn by the device from a
// vertex buffer (the reference: DrawPrimitive, no indices; its arrays from the second frame) and from the caller's
// words (nine a vertex: x y z nx ny nz rgba u v, as host/gxzone_core.c makes them), its vertices recorded once inline
// into a display list and called, or sent at once: drawn by wl/gxsoft and compared byte by byte, as a list and as
// strips, unlit (the vertex's colour), lit with the vertex's colour as the material (vcolit), its lights at half (a sun
// past 1: colour 0's range given), the material's own colour (colour 0 not sent), a lamp (GX's, the box given), table
// fog, alpha test and blend. Also: a list recorded under one layout is not called under another (its shape), and the
// refusals (the processor's lights, no colour given, a colour 1 the register's at each vertex). (xi brightvtx, 2026-11-25)
// A sun past 1 over colours past its bound (bright-inexact: the processor's), decided by the vertices' own values: at
// half where none passes 1 (the arrays given to begin, or the vertices fetched), the processor's where one does, and the
// dry check.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x80000u, W = 320, H = 240, COLS = 16, ROWS = 12, FRAMES = 4 };
enum { TRIS = (COLS - 1) * (ROWS - 1) * 2, LIST_VERTS = TRIS * 3, STRIP_VERTS = 2 * COLS, STRIPS = ROWS - 1 };
enum { VB = BASE + 0x1000u, SVB = BASE + 0x30000u, TEX = BASE + 0x40000u, STRIDE = 36u };
enum { FVF_ZONE = 0x152 }; // XYZ | NORMAL | DIFFUSE | TEX1

typedef enum { HOW_REF, HOW_SEND, HOW_LIST } How;
// (brightvtx) ST_BRIGHT: a sun of 1.35 across the model (no vertex's colour lit past 1, the bound 1.375); ST_BRIGHTPAST:
// the same sun as ST_HALF's, onto it (vertices lit past 1); both over the colours to 0.96 (colour 0's most times B past 1)
typedef enum { ST_UNLIT, ST_VCOLIT, ST_HALF, ST_MATERIAL, ST_LAMP, ST_FOG, ST_COLOR1, ST_TWOSTAGE, ST_BRIGHT, ST_BRIGHTPAST, ST_BRIGHTEDGE } Look;

static uint8_t *g_arena;
static WlD3d8Device *g_dev;
static uint8_t g_frame[W * H * 4];
// the caller's words: nine a vertex (x y z nx ny nz rgba u v), the list's vertices and then each strip's
static uint32_t g_words[(LIST_VERTS + STRIPS * STRIP_VERTS) * 9] __attribute__((aligned(32)));
static float g_clo[3], g_chi[3]; // colour 0's range over every vertex (0..1, as fetched)
static bool g_dim;                // the colours at most about 0.4 (a sun past 1 lighting none of them past 1: half exact)
// (brightvtx) each vertex's normal and colour 0 as begin is given them (WlD3d8External.vtx), in g_words' order
static WlD3d8VtxNc g_nc[LIST_VERTS + STRIPS * STRIP_VERTS];

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return 1u;
}

static bool arena_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != 1u;
}

static uint32_t word_of(float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    return u;
}

// grid vertex (c, r): its nine words, and the guest's 36 bytes at va
static void vertex(uint32_t c, uint32_t r, uint32_t va, uint32_t *w) {
    const float x = -2.0f + 4.0f * (float)c / (COLS - 1), y = -1.5f + 3.0f * (float)r / (ROWS - 1);
    const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
    const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y), zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
    const float l = sqrtf(zx * zx + zy * zy + 1.0f);
    const float f[6] = {x, y, z, zx / l, zy / l, -1.0f / l};
    // (a D3DCOLOR 0xAARRGGBB: alpha 0x40..0xFF, the colours across the grid; the guest's bytes B, G, R, A)
    const uint32_t a = 0x40u + (c * 13u + r * 7u) % 0xC0u, k = g_dim ? 2u : 5u;
    const uint32_t rr = (0x30u + c * 12u) * k / 5u, gg = (0x40u + r * 15u) * k / 5u, bb = (0xE0u - c * 9u) * k / 5u;
    const uint32_t d3dcolor = a << 24 | rr << 16 | gg << 8 | bb;
    const float u = 3.0f * (float)c / (COLS - 1), v = 2.0f * (float)r / (ROWS - 1);
    unsigned j;

    for (j = 0; j < 6u; j++) {
        w[j] = word_of(f[j]);
        wl_wr_le32(g_arena + (va - BASE) + 4u * j, w[j]);
    }
    wl_wr_le32(g_arena + (va - BASE) + 24u, d3dcolor);
    w[6] = d3dcolor << 8 | d3dcolor >> 24; // (0xRRGGBBAA)
    {
        WlD3d8VtxNc *nc = &g_nc[(w - g_words) / 9];

        memcpy(nc->n, f + 3, sizeof nc->n);
        nc->rgba = w[6];
    }
    w[7] = word_of(u);
    w[8] = word_of(v);
    wl_wr_le32(g_arena + (va - BASE) + 28u, w[7]);
    wl_wr_le32(g_arena + (va - BASE) + 32u, w[8]);
    {
        const uint32_t comp[3] = {rr, gg, bb};

        for (j = 0; j < 3u; j++) {
            const float q = (float)comp[j] * (1.0f / 255.0f);

            g_clo[j] = q < g_clo[j] ? q : g_clo[j];
            g_chi[j] = q > g_chi[j] ? q : g_chi[j];
        }
    }
}

// the model: the list's vertices (each triangle's three) at VB, each strip's at SVB + its row's
static void model(void) {
    uint32_t r, c, k = 0;

    g_clo[0] = g_clo[1] = g_clo[2] = 1.0f;
    g_chi[0] = g_chi[1] = g_chi[2] = 0.0f;
    for (r = 0; r + 1 < ROWS; r++) {
        for (c = 0; c + 1 < COLS; c++) {
            const uint32_t tri[6][2] = {{c, r}, {c + 1, r}, {c, r + 1}, {c + 1, r}, {c + 1, r + 1}, {c, r + 1}};

            for (unsigned j = 0; j < 6; j++, k++) {
                vertex(tri[j][0], tri[j][1], VB + STRIDE * k, g_words + 9u * k);
            }
        }
    }
    for (r = 0; r < (uint32_t)STRIPS; r++) {
        for (c = 0; c < (uint32_t)COLS; c++) {
            const uint32_t i = r * STRIP_VERTS + 2u * c;

            vertex(c, r + 1u, SVB + STRIDE * i, g_words + 9u * (LIST_VERTS + i));
            vertex(c, r, SVB + STRIDE * (i + 1u), g_words + 9u * (LIST_VERTS + i + 1u));
        }
    }
    for (k = 0; k < 16; k++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * k, 0xFF000000u | (k * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
        wl_wr_le32(g_arena + (TEX - BASE) + 0x100u + 4u * k, 0xFF000000u | (k * 0x331F07u & 0xFFFFFFu) | 0x404040u);
    }
}

static void look(Look s) {
    WlD3d8Material mat;
    WlD3d8Light l;
    WlD3d8Image im;
    const bool lit = s != ST_UNLIT && s != ST_FOG && s != ST_COLOR1;
    const float sun = s == ST_BRIGHTEDGE ? 1.7f : s == ST_HALF || s == ST_BRIGHT || s == ST_BRIGHTPAST ? 1.35f : s == ST_LAMP ? 0.35f : 0.8f;
    unsigned i;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, lit ? 1u : 0u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
    // (the zone's: the vertex's colour the diffuse and ambient material, D3DMCS_COLOR1; the material's own for ST_MATERIAL)
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, s == ST_MATERIAL ? 0u : 1u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1u);
    memset(&l, 0, sizeof l);
    l.type = 3;
    l.diffuse[0] = sun, l.diffuse[1] = sun * 0.9f, l.diffuse[2] = sun * 0.7f;
    l.direction[0] = 0.3f, l.direction[1] = -0.2f, l.direction[2] = 0.93f;
    if (s == ST_BRIGHT || s == ST_BRIGHTEDGE) {
        l.direction[0] = 0.953f, l.direction[1] = 0.286f, l.direction[2] = -0.095f; // (across: N.L at most about 0.6)
    }
    wl_d3d8_set_light(g_dev, 0, &l);
    wl_d3d8_light_enable(g_dev, 0, 1);
    for (i = 1; i < 3u; i++) {
        wl_d3d8_light_enable(g_dev, i, 0);
    }
    if (s == ST_LAMP) {
        memset(&l, 0, sizeof l);
        l.type = 1;
        l.diffuse[0] = 0.3f, l.diffuse[1] = 0.25f, l.diffuse[2] = 0.2f;
        l.position[0] = 1.0f, l.position[1] = 0.5f, l.position[2] = 3.0f;
        l.range = 100.0f, l.attenuation0 = 1.0f, l.attenuation2 = 0.1f;
        wl_d3d8_set_light(g_dev, 2, &l);
        wl_d3d8_light_enable(g_dev, 2, 1);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 5u);   // MODULATE2X
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2u); // TEXTURE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, 0u); // DIFFUSE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, 4u);   // MODULATE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 2u);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG2, 0u);
    if (s == ST_COLOR1) {
        // (a second stage adding the specular colour: colour 1, which FVF 0x152 does not give, the register's word)
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 7u); // ADD
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 4u); // SPECULAR
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 1u); // CURRENT
    } else if (s == ST_TWOSTAGE) {
        // (a second texture modulating the first, from the same coordinate set: two stages' coordinates sent)
        im.key = 0x5100u;
        im.data_va = TEX + 0x100u;
        wl_d3d8_set_texture(g_dev, 1, &im);
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 4u);   // MODULATE
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 2u); // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 1u); // CURRENT
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAOP, 2u);   // SELECTARG1
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_ALPHAARG1, 1u); // CURRENT
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_TEXCOORDINDEX, 0u);
    } else {
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 1u); // DISABLE
    }
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x60);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204u); // GREATER
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, s == ST_UNLIT ? 1u : 0u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302u);  // SRCALPHA
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303u); // INVSRCALPHA
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, s == ST_FOG ? 1u : 0u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGTABLEMODE, 3u); // LINEAR
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGSTART, word_of(3.0f));
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGEND, word_of(6.5f));
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, 0xFF406080u);
}

typedef struct Run {
    uint32_t lit;             // the last frame's pixels not black
    WlD3d8DrawStats st;
    unsigned why;             // the last external draw's refusal
    unsigned ffwhy;           // the device's last reason the processor lit a draw
    uint32_t begun, refused_calls;
    uint8_t frame[W * H * 4]; // the last frame
} Run;

typedef struct Opt {
    bool strips, pointlit_old, no_color, bad_range, relayout;
    unsigned brightvtx; // (brightvtx) the switch (0, 1, 2 dry)
    bool vtx;           // ... the vertices' normals and colours given to begin
} Opt;

static void arrays_of(uint32_t first, WlD3d8External *a) {
    const uint32_t *w = g_words + 9u * first;

    a->position = w, a->normal = w + 3, a->color = w + 6, a->texcoord = w + 7;
    a->position_stride = a->normal_stride = a->color_stride = a->texcoord_stride = 4u * 9u;
}

static void ext_draws(How how, const Opt *o, WlGxDirectList *lists, void *const *mem, Run *out) {
    WlD3d8External x;
    unsigned why = 0;
    const uint32_t n = o->strips ? (uint32_t)STRIPS : 1u;
    uint32_t r;

    memset(&x, 0, sizeof x);
    x.direct = true;
    x.has_color = !o->no_color;
    x.box_known = true;
    x.box_lo[0] = -2.0f, x.box_lo[1] = -1.5f, x.box_lo[2] = -0.4f;
    x.box_hi[0] = 2.0f, x.box_hi[1] = 1.5f, x.box_hi[2] = 0.4f;
    for (r = 0; r < 3u; r++) {
        x.color_lo[r] = o->bad_range ? 0.0f : g_clo[r];
        x.color_hi[r] = o->bad_range ? 1.0f : g_chi[r];
    }
    for (r = 0; r < n; r++) {
        const uint32_t prim = o->strips ? 6u : 5u, count = o->strips ? (uint32_t)STRIP_VERTS : (uint32_t)LIST_VERTS;
        const uint32_t first = o->strips ? LIST_VERTS + r * STRIP_VERTS : 0u;
        WlD3d8External a = x;

        arrays_of(first, &a);
        x.vtx = o->vtx ? &g_nc[first] : NULL;
        x.vtx_n = o->vtx ? count : 0u;
        if (!wl_d3d8_external_begin(g_dev, &x, &why)) {
            out->why = why;
            return;
        }
        out->begun++;
        if (how == HOW_LIST) {
            if (lists[r].bytes == 0) {
                const uint32_t room = wl_d3d8_external_room_direct(g_dev, prim, count);

                if (room == 0 || room > 0x10000u || !wl_d3d8_external_record_direct(g_dev, &a, prim, count, mem[r], room, &lists[r])) {
                    out->why = 99u;
                    wl_d3d8_external_end(g_dev);
                    return;
                }
            }
            if (!wl_d3d8_external_call(g_dev, &lists[r])) {
                out->refused_calls++;
                wl_d3d8_external_send_direct(g_dev, &a, prim, count); // (another layout's shape: sent instead)
            }
        } else {
            wl_d3d8_external_send_direct(g_dev, &a, prim, count);
        }
        wl_d3d8_external_end(g_dev);
    }
}

// FRAMES frames of the model, its world turned a little at each, the last kept; relayout: the look's lists recorded
// unlit at the first frame, the look from the second
static void frames(How how, Look s, const Opt *o, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static WlGxDirectList lists[STRIPS];
    static void *mem[STRIPS];
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    uint32_t f, i;

    memset(out, 0, sizeof *out);
    g_arena = calloc(1, ARENA);
    for (i = 0; i < (uint32_t)STRIPS; i++) {
        mem[i] = aligned_alloc(32, 0x10000u);
        memset(&lists[i], 0, sizeof lists[i]);
    }
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&dc, 0, sizeof dc);
    dc.width = W;
    dc.height = H;
    dc.mem.ptr = arena_ptr;
    dc.mem.watch = arena_watch;
    dc.mem.written = arena_written;
    wl_d3d8_set_pointlit_old(o->pointlit_old);
    wl_d3d8_set_brightvtx(o->brightvtx);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    g_dim = s == ST_HALF;
    model();
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj0);
    wl_d3d8_set_fvf(g_dev, FVF_ZONE);
    for (f = 0; f < FRAMES; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};

        look(o->relayout && f == 0 ? ST_UNLIT : s);
        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (how == HOW_REF && !o->strips) {
            wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
            wl_d3d8_draw_vertices(g_dev, 5, 0, LIST_VERTS);
        } else if (how == HOW_REF) {
            wl_d3d8_set_stream_source(g_dev, 0, SVB, STRIDE);
            for (i = 0; i < (uint32_t)STRIPS; i++) {
                wl_d3d8_draw_vertices(g_dev, 6, i * STRIP_VERTS, STRIP_VERTS);
            }
        } else {
            ext_draws(how, o, lists, mem, out);
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
    }
    memcpy(out->frame, g_frame, sizeof g_frame);
    for (i = 0; i < (uint32_t)W * H; i++) {
        out->lit += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
    }
    wl_d3d8_draw_stats(g_dev, &out->st);
    out->ffwhy = wl_d3d8_ff_last_why(g_dev);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_pointlit_old(false);
    wl_d3d8_set_brightvtx(0u);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    for (i = 0; i < (uint32_t)STRIPS; i++) {
        free(mem[i]);
    }
    free(g_arena);
    g_arena = NULL;
}

static Run g_ref, g_new;

static void differ(const Run *a, const Run *b, uint32_t *n, uint32_t *worst) {
    uint32_t i;

    *n = 0;
    *worst = 0;
    for (i = 0; i < (uint32_t)W * H * 4u; i++) {
        const uint32_t d = a->frame[i] > b->frame[i] ? (uint32_t)(a->frame[i] - b->frame[i])
                                                     : (uint32_t)(b->frame[i] - a->frame[i]);

        *worst = d > *worst ? d : *worst;
        *n += d != 0 ? 1u : 0u;
    }
}

static enum greatest_test_res same_as_ref(How how, Look s, const Opt *o, const char *what) {
    uint32_t n, worst;
    Opt ro = *o;

    ro.relayout = false;
    frames(HOW_REF, s, &ro, &g_ref);
    frames(how, s, o, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("external direct %s: %u of %u bytes differ from the vertex buffer's draw, at most by %u; lit %u; begun %u, "
           "lists made %u (direct %u), called %u, sent %u (direct %u), calls refused %u; the processor lit %u draws (the "
           "reference %u, why %s), GX lights at half again %u\n",
           what, (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.lit, (unsigned)g_new.begun,
           (unsigned)g_new.st.ext_lists_made, (unsigned)g_new.st.ext_direct_lists, (unsigned)g_new.st.ext_list_calls,
           (unsigned)g_new.st.ext_sent, (unsigned)g_new.st.ext_direct_sent, (unsigned)g_new.refused_calls,
           (unsigned)g_new.st.ff_cpu_draws, (unsigned)g_ref.st.ff_cpu_draws, wl_d3d8_ff_why_name(g_ref.ffwhy),
           (unsigned)g_new.st.lh_again);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ(0u, g_new.why);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_ref.st.ff_cpu_draws);
    ASSERT_EQ(g_new.begun, g_new.st.ext_draws);
    ASSERT_EQ(g_new.begun, g_new.st.ext_direct);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    PASS();
}

static const Opt LIST = {false, false, false, false, false, 0u, false}, STRIP = {true, false, false, false, false, 0u, false};

TEST direct_unlit_list_and_sent(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_UNLIT, &LIST, "unlit, blended, its display list"));
    ASSERT_EQ(1u, g_new.st.ext_direct_lists);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_list_calls);
    ASSERT_EQ(0u, g_new.st.ext_sent);
    CHECK_CALL(same_as_ref(HOW_SEND, ST_UNLIT, &LIST, "unlit, sent"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_direct_sent);
    PASS();
}

TEST direct_strips(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_VCOLIT, &STRIP, "strips, vcolit, their display lists"));
    ASSERT_EQ((uint32_t)STRIPS, g_new.st.ext_direct_lists);
    ASSERT_EQ((uint32_t)(STRIPS * FRAMES), g_new.st.ext_list_calls);
    CHECK_CALL(same_as_ref(HOW_SEND, ST_UNLIT, &STRIP, "strips, unlit, sent"));
    PASS();
}

TEST direct_vcolit(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_VCOLIT, &LIST, "lit by the vertex's colour (vcolit)"));
    PASS();
}

// a sun past 1: GX's lights at half where colour 0's range says that is exact (lightheadroom)
TEST direct_half(void) {
    Opt bad = LIST;
    uint32_t n, worst;

    CHECK_CALL(same_as_ref(HOW_LIST, ST_HALF, &LIST, "a sun past 1 (half), colour 0's range given"));
    ASSERT(g_new.st.lh_draws > 0u);
    // (the mutation: a wrong range (0..1) is not exact at half: the processor's lights, refused; or another picture)
    bad.bad_range = true;
    frames(HOW_LIST, ST_HALF, &bad, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("external direct, a sun past 1 with a wrong colour range: refused %s, %u bytes differ, at most by %u\n",
           wl_d3d8_ext_why_name(g_new.why), (unsigned)n, (unsigned)worst);
    ASSERT(g_new.why != 0u || n > 0u);
    PASS();
}

TEST direct_material(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_MATERIAL, &LIST, "lit by the material (colour 0 not sent)"));
    PASS();
}

TEST direct_lamp(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_LAMP, &LIST, "a lamp, GX's"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    PASS();
}

// two stages sampling (set 0 for both): the coordinates sent twice
TEST direct_two_stages(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_TWOSTAGE, &LIST, "two stages' textures, vcolit"));
    CHECK_CALL(same_as_ref(HOW_LIST, ST_TWOSTAGE, &STRIP, "two stages' textures, strips"));
    PASS();
}

TEST direct_fog(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, ST_FOG, &LIST, "table fog"));
    PASS();
}

// a list recorded unlit (no normal) is not called lit (the normal sent): the shape differs, the vertices sent
TEST direct_list_of_another_layout(void) {
    Opt o = LIST;

    o.relayout = true;
    CHECK_CALL(same_as_ref(HOW_LIST, ST_VCOLIT, &o, "recorded unlit, drawn lit"));
    ASSERT_EQ(1u, g_new.st.ext_direct_lists);
    ASSERT_EQ((uint32_t)(FRAMES - 1), g_new.refused_calls);
    PASS();
}

TEST direct_refusals(void) {
    Opt o = LIST;

    // (the processor's lights: a point light with pointlitold)
    o.pointlit_old = true;
    frames(HOW_LIST, ST_LAMP, &o, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    ASSERT_EQ(0u, g_new.begun);
    // (the vertex's colour the draw's, none given)
    o = LIST;
    o.no_color = true;
    frames(HOW_LIST, ST_UNLIT, &o, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_COLORS, g_new.why);
    frames(HOW_LIST, ST_VCOLIT, &o, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_COLORS, g_new.why);
    // (colour 1 the register's at each vertex)
    frames(HOW_LIST, ST_COLOR1, &LIST, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_COLORS, g_new.why);
    ASSERT_EQ(0, strcmp("colors", wl_d3d8_ext_why_name(WL_D3D8_EXT_COLORS)));
    PASS();
}


// (brightvtx) the sun past 1 across the model: the bound refuses the half (bright-inexact, the processor's); the vertices,
// none lit past 1, take it: a list draw with the arrays given (or the vertices fetched), GX's within the half's rounding
// of the processor's, the list's and the fetched draw's frames the same to the bit; without the arrays begin refuses as
// before (the old path's draw then takes it by the vertices fetched)
TEST direct_brightvtx_by_the_vertices(void) {
    static Run fetched;
    Opt on = LIST, bare = LIST, ref_on = LIST;
    uint32_t n, worst;

    on.brightvtx = 1u, on.vtx = true;
    bare.brightvtx = 1u;
    ref_on.brightvtx = 1u;
    frames(HOW_REF, ST_BRIGHT, &LIST, &g_ref);
    printf("external direct brightvtx: the reference the processor's (%s), %u draws, %u vertices\n",
           wl_d3d8_ff_why_name(g_ref.ffwhy), (unsigned)g_ref.st.ff_cpu_draws, (unsigned)g_ref.st.ff_cpu_vertices);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ((uint32_t)FRAMES, g_ref.st.ff_cpu_draws);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_BRIGHT_INEXACT, g_ref.ffwhy);
    frames(HOW_LIST, ST_BRIGHT, &on, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("external direct brightvtx: by the vertices, %u of %u bytes differ from the processor's, at most by %u; begun "
           "%u, at half by the vertices %u (%u vertices), the processor lit %u\n",
           (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.begun, (unsigned)g_new.st.bv_draws,
           (unsigned)g_new.st.bv_vertices, (unsigned)g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES, g_new.begun);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_draws);
    ASSERT_EQ((uint32_t)FRAMES * LIST_VERTS, g_new.st.bv_vertices);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_EQ(g_ref.lit, g_new.lit);
    {
        // (the half's own rounding against the processor's, measured on the bound's half (ST_HALF, the dim colours): the
        // processor's reference with vcolitold, as any vertex-coloured draw was lit before vcolit)
        static Run half_cpu, half_gx;
        uint32_t hn, hworst;

        wl_d3d8_set_vcolit_old(true);
        frames(HOW_REF, ST_HALF, &LIST, &half_cpu);
        wl_d3d8_set_vcolit_old(false);
        frames(HOW_LIST, ST_HALF, &LIST, &half_gx);
        differ(&half_cpu, &half_gx, &hn, &hworst);
        printf("external direct brightvtx: the bound's half (ST_HALF) against the processor's: %u bytes differ, at most "
               "by %u\n", (unsigned)hn, (unsigned)hworst);
        ASSERT_EQ((uint32_t)FRAMES, half_cpu.st.ff_cpu_draws);
        ASSERT_EQ(0u, half_gx.st.ff_cpu_draws);
        // (the same formulation's rounding: its colour at half to 1/510 toward 0, doubled, then MODULATE2X's double)
        ASSERT(worst <= (hworst > 10u ? hworst : 10u));
    }
    // (the vertex buffer's draw: the vertices fetched decide the same, the same frame to the bit as the list's)
    frames(HOW_REF, ST_BRIGHT, &ref_on, &fetched);
    differ(&fetched, &g_new, &n, &worst);
    printf("external direct brightvtx: the vertex buffer's draw by the vertices fetched against the list's: %u bytes "
           "differ, at most by %u; at half again %u, lh draws %u, dyn refused %u\n", (unsigned)n, (unsigned)worst,
           (unsigned)fetched.st.lh_again, (unsigned)fetched.st.lh_draws, (unsigned)fetched.st.dyn_refused);
    ASSERT_EQ(0u, fetched.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, fetched.st.bv_draws);
    ASSERT_MEM_EQ(fetched.frame, g_new.frame, sizeof g_new.frame);
    // (strips: each its own arrays; against the vertex buffer's strips by the vertices fetched)
    on.strips = true, ref_on.strips = true;
    frames(HOW_REF, ST_BRIGHT, &ref_on, &fetched);
    frames(HOW_LIST, ST_BRIGHT, &on, &g_new);
    ASSERT_EQ((uint32_t)FRAMES * STRIPS, g_new.st.bv_draws);
    ASSERT_EQ((uint32_t)FRAMES * STRIPS, g_new.st.bv_walks); // (each frame's world another: each strip's walked)
    ASSERT_EQ((uint32_t)FRAMES * STRIPS, fetched.st.bv_draws);
    ASSERT_EQ(0u, fetched.st.ff_cpu_draws);
    ASSERT_MEM_EQ(fetched.frame, g_new.frame, sizeof g_new.frame);
    // (no arrays given: refused for the lights, bright-inexact, as before)
    frames(HOW_LIST, ST_BRIGHT, &bare, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_BRIGHT_INEXACT, g_new.ffwhy);
    ASSERT_EQ(0u, g_new.st.bv_draws);
    // (switched off: the arrays given change nothing)
    on.strips = false, on.brightvtx = 0u;
    frames(HOW_LIST, ST_BRIGHT, &on, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    PASS();
}

// (brightvtx) the verdict kept: the same world, lights and arrays at every frame walk the vertices once; another hash of
// the arrays (the caller's vtx_key: other vertices at the same address), or a light changed, walks them again
TEST direct_brightvtx_kept(void) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static const float world[16] = {0.955f, 0, -0.296f, 0, 0, 1, 0, 0, 0.296f, 0, 0.955f, 0, 0.1f, 0, 4.5f, 1};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8External x;
    WlD3d8DrawStats st;
    unsigned why = 0, k;
    uint32_t f, begun = 0;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&dc, 0, sizeof dc);
    dc.width = W, dc.height = H;
    dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch, dc.mem.written = arena_written;
    wl_d3d8_set_brightvtx(1u);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    g_dim = false;
    model();
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj0);
    wl_d3d8_set_fvf(g_dev, FVF_ZONE);
    memset(&x, 0, sizeof x);
    x.direct = true, x.has_color = true, x.box_known = true;
    x.box_lo[0] = -2.0f, x.box_lo[1] = -1.5f, x.box_lo[2] = -0.4f;
    x.box_hi[0] = 2.0f, x.box_hi[1] = 1.5f, x.box_hi[2] = 0.4f;
    for (k = 0; k < 3u; k++) {
        x.color_lo[k] = g_clo[k], x.color_hi[k] = g_chi[k];
    }
    x.vtx = g_nc, x.vtx_n = LIST_VERTS, x.vtx_key = 0x1234u;
    for (f = 0; f < 6u; f++) {
        look(ST_BRIGHT);
        if (f == 3u) {
            x.vtx_key = 0x5678u; // (other vertices at the same address: walked again)
        }
        if (f == 5u) {
            WlD3d8Light l;

            memset(&l, 0, sizeof l);
            l.type = 3;
            l.diffuse[0] = 1.3f, l.diffuse[1] = 1.2f, l.diffuse[2] = 0.9f;
            l.direction[0] = 0.953f, l.direction[1] = 0.286f, l.direction[2] = -0.095f;
            wl_d3d8_set_light(g_dev, 0, &l); // (a light changed: walked again)
        }
        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (wl_d3d8_external_begin(g_dev, &x, &why)) {
            WlD3d8External a = x;

            arrays_of(0, &a);
            wl_d3d8_external_send_direct(g_dev, &a, 5u, LIST_VERTS);
            wl_d3d8_external_end(g_dev);
            begun++;
        }
        wl_d3d8_present(g_dev);
    }
    wl_d3d8_draw_stats(g_dev, &st);
    printf("external direct brightvtx kept: begun %u of 6, at half by the vertices %u, walked %u\n", (unsigned)begun,
           (unsigned)st.bv_draws, (unsigned)st.bv_walks);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_brightvtx(0u);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
    ASSERT_EQ(6u, begun);
    ASSERT_EQ(6u, st.bv_draws);
    ASSERT_EQ(3u, st.bv_walks); // (frames 0, 3 and 5)
    PASS();
}

// (brightvtx) a begin the vertices took at half is not kept by Z4 (its capture unarmed: a record's run checks colour 0's
// range alone, and the verdict is the instance's world-view's) nor run again by Z3; the same draw at the bound's half
// (ST_HALF, the dim colours) is captured
TEST direct_brightvtx_not_kept_by_z4(void) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static const float world[16] = {0.955f, 0, -0.296f, 0, 0, 1, 0, 0, 0.296f, 0, 0.955f, 0, 0.1f, 0, 4.5f, 1};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8External x;
    unsigned why = 0, nocap[2] = {99u, 99u}, k, pass;
    WlD3d8Z4Rec *rec[2] = {NULL, NULL};
    bool again[2] = {false, false}, begun[2] = {false, false};

    for (pass = 0; pass < 2u; pass++) {
        const Look s = pass == 0u ? ST_BRIGHT : ST_HALF;

        g_arena = calloc(1, ARENA);
        memset(&soft, 0, sizeof soft);
        wl_gx_init();
        wl_host_gx_direct_reset();
        wl_gxsoft_attach(&soft);
        memset(&dc, 0, sizeof dc);
        dc.width = W, dc.height = H;
        dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch, dc.mem.written = arena_written;
        wl_d3d8_set_brightvtx(1u);
        wl_d3d8_z4_enable(true);
        wl_d3d8_external_again_enable(true);
        (void)wl_d3d8_create(&dc, &g_dev);
        wl_d3d8_set_viewport(g_dev, &vp);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
        g_dim = s == ST_HALF;
        model();
        wl_d3d8_set_transform(g_dev, 0, ident);
        wl_d3d8_set_transform(g_dev, 1, proj0);
        wl_d3d8_set_fvf(g_dev, FVF_ZONE);
        memset(&x, 0, sizeof x);
        x.direct = true, x.has_color = true, x.box_known = true;
        x.box_lo[0] = -2.0f, x.box_lo[1] = -1.5f, x.box_lo[2] = -0.4f;
        x.box_hi[0] = 2.0f, x.box_hi[1] = 1.5f, x.box_hi[2] = 0.4f;
        for (k = 0; k < 3u; k++) {
            x.color_lo[k] = g_clo[k], x.color_hi[k] = g_chi[k];
        }
        x.vtx = g_nc, x.vtx_n = LIST_VERTS, x.vtx_key = 0x1234u;
        look(s);
        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_z4_capture(g_dev, 0x77u);
        begun[pass] = wl_d3d8_external_begin(g_dev, &x, &why);
        if (begun[pass]) {
            WlD3d8External a = x;

            arrays_of(0, &a);
            wl_d3d8_external_send_direct(g_dev, &a, 5u, LIST_VERTS);
            wl_d3d8_external_end(g_dev);
            rec[pass] = wl_d3d8_z4_take(&nocap[pass]);
            // (Z3: the next draw of the same state run again from begin's record, where begin kept one)
            again[pass] = wl_d3d8_external_again(g_dev, &x, world, &why);
            if (again[pass]) {
                wl_d3d8_external_end(g_dev);
            }
        } else {
            wl_d3d8_z4_abort();
        }
        wl_d3d8_present(g_dev);
        wl_d3d8_destroy(g_dev);
        g_dev = NULL;
        if (rec[pass] != NULL) {
            wl_d3d8_z4_free(rec[pass]);
        }
        wl_d3d8_z4_reset();
        wl_d3d8_z4_enable(false);
        wl_d3d8_external_again_enable(false);
        wl_d3d8_set_brightvtx(0u);
        wl_gxsoft_detach();
        wl_gx_shutdown();
        free(g_arena);
        g_arena = NULL;
    }
    printf("external direct brightvtx and Z4: by the vertices begun %d, recorded %d (%s), run again %d; the bound's half "
           "begun %d, recorded %d, run again %d\n", begun[0], rec[0] != NULL, wl_d3d8_z4_nocap_name(nocap[0]), again[0],
           begun[1], rec[1] != NULL, again[1]);
    ASSERT(begun[0] && begun[1]);
    ASSERT(rec[0] == NULL);
    ASSERT_EQ((unsigned)WL_D3D8_Z4_NOCAP_UNARMED, nocap[0]);
    ASSERT(!again[0]);
    ASSERT(rec[1] != NULL);
    PASS();
}

// (brightvtx) the sun onto the model: vertices lit past 1, the processor's as before (begin refuses with the arrays given;
// the vertex buffer's draw the processor's to the bit), each counted kept
TEST direct_brightvtx_a_vertex_past_one(void) {
    Opt on = LIST, ref_on = LIST;

    on.brightvtx = 1u, on.vtx = true;
    ref_on.brightvtx = 1u;
    frames(HOW_REF, ST_BRIGHTPAST, &LIST, &g_ref);
    ASSERT_EQ((uint32_t)FRAMES, g_ref.st.ff_cpu_draws);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_BRIGHT_INEXACT, g_ref.ffwhy);
    frames(HOW_LIST, ST_BRIGHTPAST, &on, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    ASSERT_EQ(0u, g_new.st.bv_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_kept); // (each frame's begin refused, a vertex past 1)
    frames(HOW_REF, ST_BRIGHTPAST, &ref_on, &g_new);
    printf("external direct brightvtx: vertices past 1: the processor's %u draws, kept by a vertex %u\n",
           (unsigned)g_new.st.ff_cpu_draws, (unsigned)g_new.st.bv_kept);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_kept);
    ASSERT_EQ(0u, g_new.st.bv_draws);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    PASS();
}

// (brightvtx) the edge: the sun across the model, as ST_BRIGHT's, a little stronger, so the brightest vertex is lit just past 1
// (within a few percent): the processor's, kept by the vertex. A threshold looser than 1 would take it at half.
TEST direct_brightvtx_just_past_one(void) {
    Opt on = LIST;

    on.brightvtx = 1u, on.vtx = true;
    frames(HOW_LIST, ST_BRIGHTEDGE, &on, &g_new);
    printf("external direct brightvtx: just past 1: kept by a vertex %u, taken %u\n", (unsigned)g_new.st.bv_kept,
           (unsigned)g_new.st.bv_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_kept);
    ASSERT_EQ(0u, g_new.st.bv_draws);
    PASS();
}

// (brightvtx 2, the dry check) the decision as before, the same frames to the bit; the would-be draws counted and their
// lit vertices checked (none past); none counted where a vertex passes 1. Then begin given the arrays and refused,
// followed by the vertex buffer's draw of the same vertices (the zone's old path): the two verdicts the same
static enum greatest_test_res dry_begin_then_fetch(Look s, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8External x;
    unsigned why = 0;
    uint32_t f, k;

    memset(out, 0, sizeof *out);
    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&dc, 0, sizeof dc);
    dc.width = W, dc.height = H;
    dc.mem.ptr = arena_ptr, dc.mem.watch = arena_watch, dc.mem.written = arena_written;
    wl_d3d8_set_brightvtx(2u);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    g_dim = false;
    model();
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj0);
    wl_d3d8_set_fvf(g_dev, FVF_ZONE);
    memset(&x, 0, sizeof x);
    x.direct = true, x.has_color = true, x.box_known = true;
    x.box_lo[0] = -2.0f, x.box_lo[1] = -1.5f, x.box_lo[2] = -0.4f;
    x.box_hi[0] = 2.0f, x.box_hi[1] = 1.5f, x.box_hi[2] = 0.4f;
    for (k = 0; k < 3u; k++) {
        x.color_lo[k] = g_clo[k], x.color_hi[k] = g_chi[k];
    }
    x.vtx = g_nc, x.vtx_n = LIST_VERTS;
    for (f = 0; f < FRAMES; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};

        look(s);
        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (wl_d3d8_external_begin(g_dev, &x, &why)) {
            out->begun++; // (the dry check never takes it)
            wl_d3d8_external_end(g_dev);
        }
        out->why = why;
        wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
        wl_d3d8_draw_vertices(g_dev, 5, 0, LIST_VERTS);
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
    }
    memcpy(out->frame, g_frame, sizeof g_frame);
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_brightvtx(0u);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
    PASS();
}

TEST direct_brightvtx_dry(void) {
    Opt dry = LIST;

    dry.brightvtx = 2u;
    frames(HOW_REF, ST_BRIGHT, &LIST, &g_ref);
    frames(HOW_REF, ST_BRIGHT, &dry, &g_new);
    printf("external direct brightvtx dry: %u would-be draws (%u vertices), %u vertices past, the processor lit %u\n",
           (unsigned)g_new.st.bv_dry_draws, (unsigned)g_new.st.bv_dry_vertices, (unsigned)g_new.st.bv_dry_bad,
           (unsigned)g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_dry_draws);
    ASSERT_EQ((uint32_t)FRAMES * LIST_VERTS, g_new.st.bv_dry_vertices);
    ASSERT_EQ(0u, g_new.st.bv_dry_bad);
    ASSERT_EQ(0u, g_new.st.bv_draws);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    frames(HOW_REF, ST_BRIGHTPAST, &dry, &g_new);
    ASSERT_EQ(0u, g_new.st.bv_dry_draws);
    // (begin given the arrays, refused; the old path's draw of the same vertices: the verdicts alike, none past)
    CHECK_CALL(dry_begin_then_fetch(ST_BRIGHT, &g_new));
    printf("external direct brightvtx dry, begin then the old path: begun %u, refused %s; would-be draws %u, verdicts "
           "differing %u, vertices past %u\n",
           (unsigned)g_new.begun, wl_d3d8_ext_why_name(g_new.why), (unsigned)g_new.st.bv_dry_draws,
           (unsigned)g_new.st.bv_dry_differ, (unsigned)g_new.st.bv_dry_bad);
    ASSERT_EQ(0u, g_new.begun);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.bv_dry_draws);
    ASSERT_EQ(0u, g_new.st.bv_dry_differ);
    ASSERT_EQ(0u, g_new.st.bv_dry_bad);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    CHECK_CALL(dry_begin_then_fetch(ST_BRIGHTPAST, &g_new));
    ASSERT_EQ(0u, g_new.st.bv_dry_draws);
    ASSERT_EQ(0u, g_new.st.bv_dry_differ);
    PASS();
}

SUITE(d3d8_external_direct) {
    RUN_TEST(direct_unlit_list_and_sent);
    RUN_TEST(direct_strips);
    RUN_TEST(direct_vcolit);
    RUN_TEST(direct_half);
    RUN_TEST(direct_material);
    RUN_TEST(direct_lamp);
    RUN_TEST(direct_two_stages);
    RUN_TEST(direct_fog);
    RUN_TEST(direct_list_of_another_layout);
    RUN_TEST(direct_refusals);
    RUN_TEST(direct_brightvtx_by_the_vertices);
    RUN_TEST(direct_brightvtx_kept);
    RUN_TEST(direct_brightvtx_not_kept_by_z4);
    RUN_TEST(direct_brightvtx_a_vertex_past_one);
    RUN_TEST(direct_brightvtx_just_past_one);
    RUN_TEST(direct_brightvtx_dry);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_external_direct);
    GREATEST_MAIN_END();
}
