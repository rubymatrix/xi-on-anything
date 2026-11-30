// SPDX-License-Identifier: MIT
// (xi gxchars, 2026-11-23; written for the port: docs/wii.md "Characters on GX, PS2-style") The external draw
// (device.h wl_d3d8_external_begin): a character-like lit draw (the material's colours, two directional lights, a
// texture modulated twice as FFXI's characters are, no culling) drawn by the device from a vertex buffer (the
// reference: the ffarrays path) and from the caller's own arrays (the position, normal and coordinates as the
// processor's words), sent, recorded as a display list and called, and gathered (dynlit's way); drawn by wl/gxsoft and
// compared byte by byte, as lists and as strips. Also the refusals: a projection GX's transform unit cannot hold, the
// processor's lights (a point light with pointlitold), pretransformed vertices.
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

enum { BASE = 0x10000u, ARENA = 0x40000u, W = 320, H = 240, COLS = 24, ROWS = 18, VERTS = COLS * ROWS };
enum { LIST_INDICES = (COLS - 1) * (ROWS - 1) * 6, STRIP_INDICES = 2 * COLS, FRAMES = 4 };
enum { VB = BASE + 0x1000u, IB = BASE + 0x10000u, TEX = BASE + 0x14000u };
enum { FVF_XYZ = 0x002, FVF_XYZRHW = 0x004, FVF_NORMAL = 0x010, FVF_TEX1 = 0x100 };

typedef enum { HOW_REF, HOW_SEND, HOW_LIST, HOW_GATHER } How;

static uint8_t *g_arena;
static WlD3d8Device *g_dev;
static uint8_t g_frame[W * H * 4];
// the caller's arrays: the processor's words (32-byte aligned)
static uint32_t g_pos[VERTS * 3] __attribute__((aligned(32)));
static uint32_t g_nrm[VERTS * 3] __attribute__((aligned(32)));
static uint32_t g_tex[VERTS * 2] __attribute__((aligned(32)));
static uint32_t g_list_idx[LIST_INDICES], g_strip_idx[ROWS - 1][STRIP_INDICES];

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

static void putf(uint32_t va, float f) { wl_wr_le32(g_arena + (va - BASE), word_of(f)); }

// a bumpy grid: the vertex buffer (x, y, z, normal, u, v: the guest's little-endian floats) and the same as words
static void grid(void) {
    uint32_t r, c, k = 0;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++) {
            const uint32_t i = r * COLS + c, v = VB + 32u * i;
            const float x = -2.0f + 4.0f * (float)c / (COLS - 1), y = -1.5f + 3.0f * (float)r / (ROWS - 1);
            const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
            const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y), zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
            const float l = sqrtf(zx * zx + zy * zy + 1.0f);
            const float f[8] = {x, y, z, zx / l, zy / l, -1.0f / l, 3.0f * (float)c / (COLS - 1), 2.0f * (float)r / (ROWS - 1)};
            unsigned j;

            for (j = 0; j < 8u; j++) {
                putf(v + 4u * j, f[j]);
            }
            for (j = 0; j < 3u; j++) {
                g_pos[3 * i + j] = word_of(f[j]);
                g_nrm[3 * i + j] = word_of(f[3 + j]);
            }
            g_tex[2 * i] = word_of(f[6]);
            g_tex[2 * i + 1] = word_of(f[7]);
        }
    }
    for (r = 0; r + 1 < ROWS; r++) {
        for (c = 0; c + 1 < COLS; c++) {
            const uint32_t a = r * COLS + c, b = a + 1u, d = a + COLS, e = d + 1u, tri[6] = {a, b, d, b, e, d};

            for (unsigned j = 0; j < 6; j++, k++) {
                g_list_idx[k] = tri[j];
            }
        }
        for (c = 0; c < COLS; c++) {
            g_strip_idx[r][2 * c] = (r + 1u) * COLS + c;
            g_strip_idx[r][2 * c + 1] = r * COLS + c;
        }
    }
    for (k = 0; k < 16; k++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * k, 0xFF000000u | (k * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
    }
}

// a character's state: the material's colours (an emissive), the sun past 1 and a second light, FFXI's two stages
// (2 x texture x light, then 2 x that x the factor), alpha tested
static void character(bool lamp) {
    WlD3d8Material mat;
    WlD3d8Light l;
    WlD3d8Image im;
    static const float dirs[2][3] = {{0.3f, -0.2f, 0.93f}, {-0.5f, 0.1f, 0.86f}};
    static const float cols[2][3] = {{1.2f, 0.835f, 0.424f}, {0.3f, 0.3f, 0.4f}};
    unsigned i;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
    mat.emissive[0] = 0.05f, mat.emissive[1] = 0.04f, mat.emissive[2] = 0.03f;
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, 0);
    for (i = 0; i < 2u; i++) {
        memset(&l, 0, sizeof l);
        l.type = 3;
        memcpy(l.diffuse, cols[i], sizeof cols[i]);
        memcpy(l.direction, dirs[i], sizeof dirs[i]);
        wl_d3d8_set_light(g_dev, i, &l);
        wl_d3d8_light_enable(g_dev, i, 1);
    }
    if (lamp) {
        memset(&l, 0, sizeof l);
        l.type = 1;
        l.diffuse[0] = 0.7f, l.diffuse[1] = 0.5f, l.diffuse[2] = 0.3f;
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
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 5u);   // MODULATE2X
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 3u); // TFACTOR
    wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 1u); // CURRENT
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0x80706050u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x45);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204u); // GREATER
}

typedef struct Run {
    uint32_t lit;             // the last frame's pixels not black
    WlD3d8DrawStats st;
    unsigned why;             // the last external draw's refusal
    unsigned ffwhy;           // the device's last reason the processor lit a draw
    uint32_t begun;           // external draws begun
    uint8_t frame[W * H * 4]; // the last frame
} Run;

static void ext_draw(How how, bool strips, bool *made, WlGxDirectList (*lists)[ROWS], void *const *mem, Run *out) {
    WlD3d8External x;
    unsigned why = 0;
    uint32_t r, n = strips ? ROWS - 1u : 1u;

    memset(&x, 0, sizeof x);
    x.position = g_pos, x.normal = g_nrm, x.texcoord = g_tex;
    x.position_stride = 12u, x.normal_stride = 12u, x.texcoord_stride = 8u;
    x.box_known = true;
    x.box_lo[0] = -2.0f, x.box_lo[1] = -1.5f, x.box_lo[2] = -0.4f;
    x.box_hi[0] = 2.0f, x.box_hi[1] = 1.5f, x.box_hi[2] = 0.4f;
    x.gather = how == HOW_GATHER;
    for (r = 0; r < n; r++) {
        const uint32_t prim = strips ? 6u : 5u, count = strips ? (uint32_t)STRIP_INDICES : (uint32_t)LIST_INDICES;
        const uint32_t *idx = strips ? g_strip_idx[r] : g_list_idx;

        if (!wl_d3d8_external_begin(g_dev, &x, &why)) {
            out->why = why;
            return;
        }
        out->begun++;
        if (how == HOW_LIST) {
            if (!*made) {
                const uint32_t room = wl_d3d8_external_room(g_dev, prim, count);

                if (room == 0 || room > 0x10000u || !wl_d3d8_external_record(g_dev, prim, idx, count, mem[r], room, &(*lists)[r])) {
                    out->why = 99u;
                    wl_d3d8_external_end(g_dev);
                    return;
                }
            }
            if (!wl_d3d8_external_call(g_dev, &(*lists)[r])) {
                out->why = 98u;
            }
        } else {
            wl_d3d8_external_send(g_dev, prim, idx, count);
        }
        wl_d3d8_external_end(g_dev);
    }
    *made = true;
}

// FRAMES frames of the grid, its world turned a little at each, the last kept
static void frames(How how, bool strips, bool lamp, bool pointlit_old, bool project_odd, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    // (a projection whose depth is no function of w alone: not GX's transform unit's)
    static const float proj_odd[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0.3f, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static WlGxDirectList lists[ROWS];
    static void *mem[ROWS];
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    uint32_t f, i;
    bool made = false;

    memset(out, 0, sizeof *out);
    g_arena = calloc(1, ARENA);
    for (i = 0; i < (uint32_t)ROWS; i++) {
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
    wl_d3d8_set_pointlit_old(pointlit_old);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1);
    grid();
    character(lamp);
    for (i = 0; i < (uint32_t)LIST_INDICES; i++) {
        wl_wr_le16(g_arena + (IB - BASE) + 2u * i, (uint16_t)g_list_idx[i]);
    }
    // (each strip's indices their own: the watch here never says written)
    for (i = 0; i + 1u < (uint32_t)ROWS; i++) {
        for (uint32_t k = 0; k < (uint32_t)STRIP_INDICES; k++) {
            wl_wr_le16(g_arena + (IB - BASE) + 0x2000u + 0x100u * i + 2u * k, (uint16_t)g_strip_idx[i][k]);
        }
    }
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, project_odd ? proj_odd : proj0);
    wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_TEX1);
    wl_d3d8_set_stream_source(g_dev, 0, VB, 32);
    for (f = 0; f < FRAMES; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};

        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (how == HOW_REF && !strips) {
            wl_d3d8_draw_indexed_vertices(g_dev, 5, LIST_INDICES, IB);
        } else if (how == HOW_REF) {
            for (i = 0; i + 1u < (uint32_t)ROWS; i++) {
                wl_d3d8_draw_indexed_vertices(g_dev, 6, STRIP_INDICES, IB + 0x2000u + 0x100u * i);
            }
        } else {
            ext_draw(how, strips, &made, &lists, mem, out);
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
    wl_gxsoft_detach();
    wl_gx_shutdown();
    for (i = 0; i < (uint32_t)ROWS; i++) {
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

static enum greatest_test_res same_as_ref(How how, bool strips, bool lamp, const char *what) {
    uint32_t n, worst;

    frames(HOW_REF, strips, lamp, false, false, &g_ref);
    frames(how, strips, lamp, false, false, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("external %s: %u of %u bytes differ from the vertex buffer's draw, at most by %u; lit %u; begun %u, lists made "
           "%u, called %u, sent %u, gathered %u; the processor lit %u draws\n",
           what, (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.lit, (unsigned)g_new.begun,
           (unsigned)g_new.st.ext_lists_made, (unsigned)g_new.st.ext_list_calls, (unsigned)g_new.st.ext_sent,
           (unsigned)g_new.st.ext_gathered, (unsigned)g_new.st.ff_cpu_draws);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ(0u, g_new.why);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_ref.st.ff_cpu_draws);
    ASSERT_EQ(g_new.begun, g_new.st.ext_draws);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    PASS();
}

TEST external_sent_as_the_buffers_draw(void) {
    CHECK_CALL(same_as_ref(HOW_SEND, false, false, "a list, sent"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_sent);
    PASS();
}

TEST external_display_list_as_the_buffers_draw(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, false, false, "a list, its display list"));
    ASSERT_EQ(1u, g_new.st.ext_lists_made);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_list_calls);
    ASSERT_EQ(0u, g_new.st.ext_sent);
    PASS();
}

TEST external_gathered_as_the_buffers_draw(void) {
    CHECK_CALL(same_as_ref(HOW_GATHER, false, false, "a list, gathered"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_gathered);
    PASS();
}

TEST external_strips_as_the_buffers_draws(void) {
    CHECK_CALL(same_as_ref(HOW_SEND, true, false, "strips, sent"));
    CHECK_CALL(same_as_ref(HOW_LIST, true, false, "strips, their display lists"));
    ASSERT_EQ((uint32_t)(ROWS - 1), g_new.st.ext_lists_made);
    CHECK_CALL(same_as_ref(HOW_GATHER, true, false, "strips, gathered"));
    PASS();
}

// a point light (pointlit: GX's, the arrays' box given)
TEST external_a_lamp_gx_lit(void) {
    CHECK_CALL(same_as_ref(HOW_LIST, false, true, "a lamp, its display list"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    PASS();
}

TEST external_refusals(void) {
    // (the processor's lights: a point light with pointlitold)
    frames(HOW_SEND, false, true, true, false, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_LIGHT, g_new.why);
    ASSERT_EQ(0u, g_new.begun);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ext_refused[WL_D3D8_EXT_LIGHT]);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT, g_new.ffwhy);
    // (a projection GX's transform unit cannot hold)
    frames(HOW_SEND, false, false, false, true, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_EXT_NOTXF, g_new.why);
    ASSERT_EQ(0u, g_new.begun);
    ASSERT_EQ(0, strcmp("notxf", wl_d3d8_ext_why_name(WL_D3D8_EXT_NOTXF)));
    PASS();
}

TEST external_refuses_pretransformed(void) {
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8External x;
    WlD3d8DrawStats st;
    unsigned why = 0;

    g_arena = calloc(1, ARENA);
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
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_fvf(g_dev, FVF_XYZRHW | FVF_TEX1);
    memset(&x, 0, sizeof x);
    x.position = g_pos, x.texcoord = g_tex, x.position_stride = 12u, x.texcoord_stride = 8u;
    ASSERT_FALSE(wl_d3d8_external_begin(g_dev, &x, &why));
    ASSERT_EQ((unsigned)WL_D3D8_EXT_SHAPE, why);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.ext_refused[WL_D3D8_EXT_SHAPE]);
    ASSERT_EQ(0u, st.ext_draws);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
    PASS();
}

// (stage B, 2026-11-23) A character's segment: several primitives (the strips) of two copies of the vertices (a
// "mirrored half": the same grid smaller, nearer and aside, its own arrays), drawn op by op (each its own begin, as stage A) and as
// one begin with the arrays re-pointed between the halves: every op of half 0, then of half 1, from one display list
// of all the ops called twice (by index), or each op sent (by index, gathered). The halves never tie in depth, so the
// order is free: the frames byte for byte the same.
static uint32_t g_pos1[VERTS * 3] __attribute__((aligned(32)));
typedef enum { SEG_PER_OP, SEG_LIST, SEG_SEND, SEG_GATHER } SegHow;

static void seg_arrays(WlD3d8External *x, int half, bool gather) {
    memset(x, 0, sizeof *x);
    x->position = half ? g_pos1 : g_pos, x->normal = g_nrm, x->texcoord = g_tex;
    x->position_stride = 12u, x->normal_stride = 12u, x->texcoord_stride = 8u;
    x->box_known = true;
    x->box_lo[0] = -2.0f, x->box_lo[1] = -1.5f, x->box_lo[2] = -1.2f;
    x->box_hi[0] = 2.0f, x->box_hi[1] = 1.5f, x->box_hi[2] = 0.4f;
    x->gather = gather;
}

static void seg_frames(SegHow how, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    enum { OPS = ROWS - 1 };
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlGxDirectList list;
    uint32_t prims[OPS], counts[OPS], f, i;
    const uint32_t *idx[OPS];
    void *mem = aligned_alloc(32, 0x20000u);
    bool made = false;

    memset(out, 0, sizeof *out);
    memset(&list, 0, sizeof list);
    g_arena = calloc(1, ARENA);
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
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1);
    grid();
    for (i = 0; i < (uint32_t)VERTS * 3u; i++) {
        float v;

        memcpy(&v, &g_pos[i], 4);
        v = i % 3u == 2u ? v - 0.8f : i % 3u == 0u ? v * 0.55f + 0.9f : v * 0.55f - 0.3f; // (smaller, nearer, aside)
        g_pos1[i] = word_of(v);
    }
    character(false);
    for (i = 0; i < (uint32_t)OPS; i++) {
        prims[i] = 6u, counts[i] = STRIP_INDICES, idx[i] = g_strip_idx[i];
    }
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj0);
    wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_TEX1);
    for (f = 0; f < FRAMES; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};
        WlD3d8External x;
        unsigned why = 0;

        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (how == SEG_PER_OP) {
            for (i = 0; i < (uint32_t)OPS; i++) {
                for (int h = 0; h < 2; h++) {
                    seg_arrays(&x, h, false);
                    if (!wl_d3d8_external_begin(g_dev, &x, &why)) {
                        out->why = why;
                        break;
                    }
                    out->begun++;
                    wl_d3d8_external_send(g_dev, 6u, idx[i], counts[i]);
                    wl_d3d8_external_end(g_dev);
                }
            }
        } else {
            seg_arrays(&x, 0, how == SEG_GATHER);
            if (!wl_d3d8_external_begin(g_dev, &x, &why)) {
                out->why = why;
            } else {
                out->begun++;
                for (int h = 0; h < 2; h++) {
                    if (h) {
                        seg_arrays(&x, 1, how == SEG_GATHER);
                        if (!wl_d3d8_external_arrays(g_dev, &x)) {
                            out->why = 97u;
                        }
                    }
                    if (how == SEG_LIST) {
                        if (!made) {
                            const uint32_t room = wl_d3d8_external_room_n(g_dev, OPS, prims, counts);

                            made = room != 0 && room <= 0x20000u &&
                                   wl_d3d8_external_record_n(g_dev, OPS, prims, idx, counts, mem, room, &list);
                            if (!made) {
                                out->why = 99u;
                            }
                        }
                        if (made && !wl_d3d8_external_call(g_dev, &list)) {
                            out->why = 98u;
                        }
                    } else {
                        for (i = 0; i < (uint32_t)OPS; i++) {
                            wl_d3d8_external_send(g_dev, 6u, idx[i], counts[i]);
                        }
                    }
                }
                wl_d3d8_external_end(g_dev);
            }
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
    }
    memcpy(out->frame, g_frame, sizeof g_frame);
    for (i = 0; i < (uint32_t)W * H; i++) {
        out->lit += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
    }
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(mem);
    free(g_arena);
    g_arena = NULL;
}

TEST external_segment_one_begin_both_halves(void) {
    static const char *names[] = {"op by op", "one list of the ops, called for each half", "each op sent",
                                  "each op gathered"};
    uint32_t n, worst;
    SegHow how;

    seg_frames(SEG_PER_OP, &g_ref);
    ASSERT_EQ(0u, g_ref.why);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ((uint32_t)FRAMES * 2u * (ROWS - 1u), g_ref.begun);
    for (how = SEG_LIST; how <= SEG_GATHER; how++) {
        seg_frames(how, &g_new);
        differ(&g_ref, &g_new, &n, &worst);
        printf("external segment, %s: %u of %u bytes differ from op by op, at most by %u; begun %u, lists made %u, called "
               "%u, sent %u, gathered %u\n",
               names[how], (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.begun,
               (unsigned)g_new.st.ext_lists_made, (unsigned)g_new.st.ext_list_calls, (unsigned)g_new.st.ext_sent,
               (unsigned)g_new.st.ext_gathered);
        ASSERT_EQ(0u, g_new.why);
        ASSERT_EQ((uint32_t)FRAMES, g_new.begun);
        ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
        if (how == SEG_LIST) {
            ASSERT_EQ(1u, g_new.st.ext_lists_made);
            ASSERT_EQ((uint32_t)FRAMES * 2u, g_new.st.ext_list_calls);
            ASSERT_EQ(0u, g_new.st.ext_sent);
        } else {
            ASSERT_EQ((uint32_t)FRAMES * 2u * (ROWS - 1u), g_new.st.ext_sent);
        }
        ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    }
    PASS();
}

SUITE(d3d8_external) {
    RUN_TEST(external_sent_as_the_buffers_draw);
    RUN_TEST(external_display_list_as_the_buffers_draw);
    RUN_TEST(external_gathered_as_the_buffers_draw);
    RUN_TEST(external_strips_as_the_buffers_draws);
    RUN_TEST(external_a_lamp_gx_lit);
    RUN_TEST(external_refusals);
    RUN_TEST(external_refuses_pretransformed);
    RUN_TEST(external_segment_one_begin_both_halves);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_external);
    GREATEST_MAIN_END();
}
