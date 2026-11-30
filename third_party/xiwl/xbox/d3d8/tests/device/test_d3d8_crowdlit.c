// SPDX-License-Identifier: MIT
// (xi crowdlit, 2026-11-23; written for the port: docs/wii.md "Lighting on GX for the crowd") FFXI-like lit draws, GX's
// lights against the processor's (Direct3D's equation, light.c light_vertex), drawn by wl/gxsoft and compared pixel by
// pixel: a zone's vertex-colour material (COLORVERTEX, diffuse and ambient colour 1, the emissive the material's 0) and
// a character's material colours (an emissive), a texture modulated or the diffuse colour alone, the sun past 1 and a
// second directional light, point lights (pointlit: Direct3D's range and attenuation, a light's ambient), a spot. Each
// scene drawn twice: with the switches back (the processor's lights: pointlitold, vcolitold, lhboundold) and as now;
// GX's within a few 255ths of the processor's where the formulation holds, and the processor's to the bit where it does
// not, the device's counts (WlD3d8DrawStats.ff_cpu_*, pl_*, lh_bound_draws) saying which. Also matwords (a GX-lit draw of
// the material's colours sent as words, not structures: the same frames to the bit) and the reasons the processor
// lights a draw (S0).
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
enum { INDICES = (COLS - 1) * (ROWS - 1) * 6, FRAMES = 5 };
enum { VB = BASE + 0x1000u, IB = BASE + 0x10000u, TEX = BASE + 0x14000u };
enum { LAMP_FOLD_TOL = 16 + 4 }; // (pointlit_a_lamps_ambient_folded: FFXI_GX_POINTTOL 16 and the half's rounding)
enum { FVF_XYZ = 0x002, FVF_NORMAL = 0x010, FVF_DIFFUSE = 0x040, FVF_TEX1 = 0x100 };

static uint8_t *g_arena;
static uint32_t g_stores;
static WlD3d8Device *g_dev;
static uint8_t g_frame[W * H * 4];

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_stores + 1u;
}

static bool arena_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != g_stores + 1u;
}

static void putf(uint32_t va, float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    wl_wr_le32(g_arena + (va - BASE), u);
}

// a light of a scene (Direct3D's D3DLIGHT8: type 1 point, 2 spot, 3 directional; camera space, the view the identity)
typedef struct Lt {
    unsigned type;
    float dir[3], pos[3];
    float d[3], a[3]; // diffuse, ambient
    float range, a0, a1, a2;
    float theta, phi;
} Lt;

typedef struct Scene {
    bool material;     // the material's colours (COLORVERTEX 0, an emissive): a character's; else vcolit's (a zone's)
    bool texture;      // stage 0 MODULATE of the texture and the diffuse colour; else SELECTARG1 of the diffuse colour
    unsigned colours;  // the vertices' colours: 0 within 1/2 (FFXI's, MODULATE2X), 1 within 1, 2 0.69..1 in red
    uint32_t ambient;  // D3DRS_AMBIENT
    unsigned n;
    Lt l[8];
    bool alpha_blend;  // the vertices' alpha varying, blended (ALPHA0: the vertex's or the material's alpha)
    bool unnormal;     // a world scaled by 1.5 (NORMALIZENORMALS off: Direct3D's normals not unit)
    bool view;         // a camera turned and moved (D3DTS_VIEW not the identity; the world and the lights given in the
                       // world's space so that the camera's space, and the picture, are the same as without it)
    bool off_centre;   // the projection's w twice the camera's z (s 2) and its centre moved (p8, p9 not 0)
    bool offset;       // the projection's clip-space x, y offset (p12, p13 not 0: lampsgx's)
    bool rh;           // a right-handed projection (p11 -1, the camera looking down -z: the console's lamps'), the view
                       // the camera's mirrored in z; the same picture as the left-handed one (needs view)
} Scene;

// the switches a run sets (the reference: the processor's lights where the scene asks for them)
typedef struct Sw {
    bool pointlit_old, vcolit_old, lhbound_old, matwords_old, ffarrays_old;
    uint32_t point_tol, lh_tol;
    unsigned eye;
    bool litbudget_old;
    bool lampsgx;
    unsigned pointvtx; // (W7-1) a point light by the vertices' distance: 1, 2 the dry check
} Sw;

typedef struct Run {
    uint32_t lit;               // the last frame's pixels not black
    WlD3d8DrawStats st;
    unsigned why;               // the last draw's reason
    uint8_t frame[W * H * 4];   // the last frame
} Run;

static void grid(const Scene *sc) {
    uint32_t r, c, k = 0;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++) {
            const uint32_t i = r * COLS + c, v = VB + 36u * i;
            const float x = -2.0f + 4.0f * (float)c / (COLS - 1), y = -1.5f + 3.0f * (float)r / (ROWS - 1);
            const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
            const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y), zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
            const float l = sqrtf(zx * zx + zy * zy + 1.0f);
            const uint32_t h = i * 0x9E3779u;
            const uint32_t alpha = sc->alpha_blend ? 0x60u + (i * 37u & 0x9Fu) : 0xFFu;
            const uint32_t color = sc->colours == 2   ? alpha << 24 | 0xB02020u | (h & 0x004F5F5Fu)
                                   : sc->colours == 1 ? alpha << 24 | 0x404040u | (h & 0x00BFBFBFu)
                                                      : alpha << 24 | 0x202020u | (h & 0x005F5F5Fu);

            putf(v, x), putf(v + 4, y), putf(v + 8, z);
            putf(v + 12, zx / l), putf(v + 16, zy / l), putf(v + 20, -1.0f / l);
            wl_wr_le32(g_arena + (v + 24 - BASE), color);
            putf(v + 28, 3.0f * (float)c / (COLS - 1)), putf(v + 32, 2.0f * (float)r / (ROWS - 1));
        }
    }
    for (r = 0; r + 1 < ROWS; r++) {
        for (c = 0; c + 1 < COLS; c++) {
            const uint16_t a = (uint16_t)(r * COLS + c), b = (uint16_t)(a + 1), d = (uint16_t)(a + COLS);
            const uint16_t e = (uint16_t)(d + 1), tri[6] = {a, b, d, b, e, d};

            for (unsigned j = 0; j < 6; j++, k++) {
                wl_wr_le16(g_arena + (IB - BASE) + 2u * k, tri[j]);
            }
        }
    }
    for (k = 0; k < 16; k++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * k, 0xFF000000u | (k * 0x0F3355u & 0xFFFFFFu) | 0x808080u);
    }
}

// view: the camera turned about y by 0.5 and about x by 0.2 and moved (V = R T, row vectors), and its inverse; a world
// point p given as p V^-1 is at p in the camera's space
static void view_of(float v[16], float vi[16]) {
    const float cy = cosf(0.5f), sy = sinf(0.5f), cx = cosf(0.2f), sx = sinf(0.2f);
    // (R = Ry Rx; the rows of R its images of x, y, z)
    const float r[3][3] = {{cy, sy * sx, -sy * cx}, {0.0f, cx, sx}, {sy, -cy * sx, cy * cx}};
    const float t[3] = {0.7f, -0.4f, 1.3f};
    unsigned i, j;

    memset(v, 0, 16 * sizeof *v);
    memset(vi, 0, 16 * sizeof *vi);
    for (i = 0; i < 3u; i++) {
        for (j = 0; j < 3u; j++) {
            v[4 * i + j] = r[i][j];
            vi[4 * i + j] = r[j][i]; // (R's inverse its transpose)
        }
        v[12 + i] = t[i];
    }
    v[15] = vi[15] = 1.0f;
    for (j = 0; j < 3u; j++) {
        // (V^-1 = T^-1 R^T: its translation -t R^T)
        vi[12 + j] = -(t[0] * r[j][0] + t[1] * r[j][1] + t[2] * r[j][2]);
    }
}

static void mul44(const float a[16], const float b[16], float o[16]) {
    unsigned i, j, k;

    for (i = 0; i < 4u; i++) {
        for (j = 0; j < 4u; j++) {
            float x = 0.0f;

            for (k = 0; k < 4u; k++) {
                x += a[4 * i + k] * b[4 * k + j];
            }
            o[4 * i + j] = x;
        }
    }
}

static void lights(const Scene *sc) {
    WlD3d8Material mat;
    unsigned i;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
    if (sc->material) {
        mat.emissive[0] = 0.05f, mat.emissive[1] = 0.04f, mat.emissive[2] = 0.03f;
    }
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, sc->ambient);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, sc->material ? 0u : 1u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 0);
    for (i = 0; i < sc->n; i++) {
        const Lt *s = &sc->l[i];
        WlD3d8Light l;

        memset(&l, 0, sizeof l);
        l.type = s->type;
        memcpy(l.diffuse, s->d, sizeof s->d);
        memcpy(l.ambient, s->a, sizeof s->a);
        memcpy(l.direction, s->dir, sizeof s->dir);
        memcpy(l.position, s->pos, sizeof s->pos);
        if (sc->view) {
            float v[16], vi[16];
            unsigned j;

            view_of(v, vi);
            for (j = 0; j < 3u; j++) {
                l.position[j] = s->pos[0] * vi[j] + s->pos[1] * vi[4 + j] + s->pos[2] * vi[8 + j] + vi[12 + j];
                l.direction[j] = s->dir[0] * vi[j] + s->dir[1] * vi[4 + j] + s->dir[2] * vi[8 + j];
            }
        }
        l.range = s->range;
        l.attenuation0 = s->a0, l.attenuation1 = s->a1, l.attenuation2 = s->a2;
        l.theta = s->theta, l.phi = s->phi, l.falloff = 1.0f;
        wl_d3d8_set_light(g_dev, i, &l);
        wl_d3d8_light_enable(g_dev, i, 1);
    }
}

// FRAMES frames of the grid (a static vertex buffer: the first fetched, the rest from its arrays; ffarrays_old: every
// one fetched), its world turned a little at each, the last kept
static void frames(const Scene *sc, const Sw *sw, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj0[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    // (off_centre: the same frustum's w 2 z, its x and y moved by 0.1 and -0.08 of the screen at every depth)
    static const float proj2[16] = {2.598f, 0, 0, 0,    0, 3.464f, 0, 0, 0.2f, -0.16f, 100.0f / 49.0f, 2,
                                    0,      0, -100.0f / 49.0f, 0};
    // (offset: the first frustum with its clip x moved by 0.3 and y by -0.25, a half pixel's kind of shift)
    static const float proj3[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0.3f, -0.25f, -50.0f / 49.0f, 0};
    // (rh: the first frustum for a camera looking down -z: w = -z, the depth the same function of w)
    static const float projr[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, -50.0f / 49.0f, -1, 0, 0, -50.0f / 49.0f, 0};
    const float *proj = sc->rh ? projr : sc->offset ? proj3 : sc->off_centre ? proj2 : proj0;
    float view[16], view_inv[16];
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8Image im;
    uint32_t f, i;

    memset(out, 0, sizeof *out);
    g_arena = calloc(1, ARENA);
    g_stores = 0;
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
    wl_d3d8_set_pointlit_old(sw->pointlit_old);
    wl_d3d8_set_vcolit_old(sw->vcolit_old);
    wl_d3d8_set_lhbound_old(sw->lhbound_old);
    wl_d3d8_set_matwords_old(sw->matwords_old);
    wl_d3d8_set_ffarrays_old(sw->ffarrays_old);
    wl_d3d8_set_point_tol(sw->point_tol);
    wl_d3d8_set_lh_tol(sw->lh_tol);
    wl_d3d8_set_eye_mode(sw->eye);
    wl_d3d8_set_litbudget_old(sw->litbudget_old);
    wl_d3d8_set_lampsgx(sw->lampsgx);
    wl_d3d8_set_pointvtx(sw->pointvtx);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1);
    lights(sc);
    if (sc->alpha_blend) {
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302u);  // SRCALPHA
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303u); // INVSRCALPHA
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, 2);   // SELECTARG1
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 0); // DIFFUSE
    }
    grid(sc);
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, sc->texture ? 4u : 2u); // MODULATE, SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, sc->texture ? 2u : 0u); // TEXTURE, DIFFUSE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, 0);                      // DIFFUSE
    view_of(view, view_inv);
    if (sc->rh) {
        // (rh: the camera space's z negated, after the view: V M; the world and the lights as they are, so that the
        // camera space is the left-handed one's mirrored, the picture the same)
        for (i = 0; i < 4u; i++) {
            view[4 * i + 2] = -view[4 * i + 2];
        }
    }
    wl_d3d8_set_transform(g_dev, 0, sc->view ? view : ident);
    wl_d3d8_set_transform(g_dev, 1, proj);
    wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_DIFFUSE | FVF_TEX1);
    wl_d3d8_set_stream_source(g_dev, 0, VB, 36);
    for (f = 0; f < FRAMES; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a), s = sc->unnormal ? 1.5f : 1.0f;
        const float world[16] = {s * ca, 0, -s * sa, 0, 0, s, 0, 0, s * sa, 0, s * ca, 0, 0.1f, 0, 4.5f, 1};
        float wvi[16];

        mul44(world, view_inv, wvi); // (view: the world given in the world's space, the camera's space as without it)
        wl_d3d8_set_transform(g_dev, 6, sc->view ? wvi : world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
    }
    memcpy(out->frame, g_frame, sizeof g_frame);
    for (i = 0; i < (uint32_t)W * H; i++) {
        out->lit += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
    }
    out->why = wl_d3d8_ff_last_why(g_dev);
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_pointlit_old(false);
    wl_d3d8_set_vcolit_old(false);
    wl_d3d8_set_lhbound_old(false);
    wl_d3d8_set_matwords_old(false);
    wl_d3d8_set_ffarrays_old(false);
    wl_d3d8_set_point_tol(1u);
    wl_d3d8_set_lh_tol(0u);
    wl_d3d8_set_eye_mode(0u);
    wl_d3d8_set_litbudget_old(false);
    wl_d3d8_set_lampsgx(false);
    wl_d3d8_set_pointvtx(0u);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static Run g_ref, g_new;
// (the switches back: the processor's)
static const Sw g_processor = {true, true, true, false, false, 1u, 0u, 0u, false, false, 0u};
static const Sw g_now = {false, false, false, false, false, 1u, 0u, 0u, false, false, 0u};

// the bytes of two frames apart: how many differ, by at most, the lit pixels each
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

// the scene by the processor (the reference) and by GX: GX lit every draw (none the processor's), the frames within
// `tol` of each other (GX's lighting rounds its sum and product toward 0, colour bytes: 2 at full; at half the doubled
// colour's step 2/255, 4, as lightheadroom's own tests; pointlit's tolerance on top where a range or ambient uses it)
static enum greatest_test_res gx_within(const Scene *sc, const Sw *now, uint32_t tol, const char *what) {
    uint32_t n, worst;

    frames(sc, &g_processor, &g_ref);
    frames(sc, now, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit %s: GX's against the processor's: %u of %u bytes differ, at most by %u; the processor lit %u of "
           "%u draws (reference %u, %s; now %s); points given %u, left out %u, straddled %u, eye %u; at half %u (by the bound %u)\n",
           what, (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.st.ff_cpu_draws,
           (unsigned)FRAMES, (unsigned)g_ref.st.ff_cpu_draws, wl_d3d8_ff_why_name(g_ref.why), wl_d3d8_ff_why_name(g_new.why),
           (unsigned)g_new.st.pl_lights, (unsigned)g_new.st.pl_dropped, (unsigned)g_new.st.pl_straddle,
           (unsigned)g_new.st.pl_eye, (unsigned)g_new.st.lh_draws, (unsigned)g_new.st.lh_bound_draws);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ(g_ref.lit, g_new.lit);
    ASSERT_EQ((uint32_t)FRAMES, g_ref.st.ff_cpu_draws); // (the reference: every draw the processor's)
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);                // (GX's)
    ASSERT_EQ(0u, g_new.st.ff_cpu_vertices);
    ASSERT_EQ(0u, (unsigned)g_new.why);
    ASSERT(worst <= tol);
    PASS();
}

// the scene the processor's in both runs, to the bit, for `why`
static enum greatest_test_res processor_still(const Scene *sc, unsigned why, const char *what) {
    frames(sc, &g_processor, &g_ref);
    frames(sc, &g_now, &g_new);
    printf("crowdlit %s: the processor's (%s): %u of %u draws, %u vertices\n", what, wl_d3d8_ff_why_name(g_new.why),
           (unsigned)g_new.st.ff_cpu_draws, (unsigned)FRAMES, (unsigned)g_new.st.ff_cpu_vertices);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES * VERTS, g_new.st.ff_cpu_vertices);
    ASSERT_EQ(why, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES * VERTS, g_new.st.ff_cpu_why[why]);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    PASS();
}

#define SUN {1.2f, 0.835f, 0.424f}
static Lt dir_light(float x, float y, float z, float r, float g, float b) {
    Lt l;
    const float n = sqrtf(x * x + y * y + z * z);

    memset(&l, 0, sizeof l);
    l.type = 3;
    l.dir[0] = x / n, l.dir[1] = y / n, l.dir[2] = z / n;
    l.d[0] = r, l.d[1] = g, l.d[2] = b;
    return l;
}

static Lt lamp(float x, float y, float z, float r, float g, float b, float range, float a0, float a1, float a2) {
    Lt l;

    memset(&l, 0, sizeof l);
    l.type = 1;
    l.pos[0] = x, l.pos[1] = y, l.pos[2] = z;
    l.d[0] = r, l.d[1] = g, l.d[2] = b;
    l.range = range;
    l.a0 = a0, l.a1 = a1, l.a2 = a2;
    return l;
}

// a zone: vcolit, its colours within 1/2, the ambient 0x30
static Scene zone(void) {
    Scene sc;

    memset(&sc, 0, sizeof sc);
    sc.ambient = 0xFF303030u;
    sc.l[0] = dir_light(0.3f, -0.2f, 0.93f, 0.6f, 0.5f, 0.4f);
    sc.n = 1;
    return sc;
}

TEST vcolit_the_sun_alone_gx_lit(void) {
    Scene sc = zone();

    CHECK_CALL(gx_within(&sc, &g_now, 2u, "a zone's sun within 1"));
    PASS();
}

// pointlit: the sun and a lamp (Direct3D's 1 / (a0 + a1 d + a2 d^2) within its range): GX's, within a rounding
TEST pointlit_a_lamp_within_its_range(void) {
    Scene sc = zone();

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.1f, 0.15f);
    sc.n = 2;
    CHECK_CALL(gx_within(&sc, &g_now, 4u, "the sun and a lamp, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_lights);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    ASSERT_EQ((uint32_t)FRAMES * VERTS, g_ref.st.ff_cpu_why[WL_D3D8_FFWHY_SRC_OLD]); // (the reference: vcolitold first)
    // (the arrays served it after the first frame: its box the arrays' entry's)
    ASSERT_EQ(FRAMES - 1u, g_new.st.ffa_draws);
    // (the material's colours too: a character's lamp)
    sc.material = true;
    sc.texture = true;
    CHECK_CALL(gx_within(&sc, &g_now, 2u, "a character's lamp, the material's colours"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    PASS();
}

TEST pointlit_two_lamps_and_the_vertex_alpha(void) {
    Scene sc = zone();

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.5f, 0.4f, 0.3f, 100.0f, 1.0f, 0.0f, 0.1f);
    sc.l[2] = lamp(-1.5f, -0.5f, 3.5f, 0.2f, 0.3f, 0.6f, 100.0f, 1.0f, 0.2f, 0.0f);
    sc.n = 3;
    sc.alpha_blend = true;
    sc.texture = true;
    CHECK_CALL(gx_within(&sc, &g_now, 4u, "two lamps, the vertex's alpha, at half"));
    ASSERT_EQ(2u * FRAMES, g_new.st.pl_lights);
    PASS();
}

// a lamp the draw lies wholly beyond the range of: left out (Direct3D's nothing), exact
TEST pointlit_a_lamp_out_of_range_left_out(void) {
    Scene sc = zone();

    sc.l[1] = lamp(0.0f, 0.0f, -20.0f, 1.0f, 1.0f, 1.0f, 5.0f, 1.0f, 0.0f, 0.0f);
    sc.n = 2;
    CHECK_CALL(gx_within(&sc, &g_now, 2u, "a lamp out of range"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_dropped);
    ASSERT_EQ(0u, g_new.st.pl_draws);
    ASSERT_EQ(0u, g_new.st.pl_eye); // (no point light given: the composite's transform, as before)
    PASS();
}

// a lamp whose range the draw straddles: where what it lights past the range is within the tolerance, GX's; else
// the processor's, to the bit
TEST pointlit_a_straddled_range(void) {
    Scene sc = zone();

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 1.0f, 1.0f, 1.0f, 2.5f, 1.0f, 0.0f, 0.0f); // (att 1 at its range)
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_RANGE, "a lamp straddled, 1 at its range"));
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 1.0f, 1.0f, 1.0f, 2.5f, 1.0f, 0.0f, 100.0f); // (1/626 at its range)
    CHECK_CALL(gx_within(&sc, &g_now, 2u, "a lamp straddled, 1/626 at its range"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_straddle);
    PASS();
}

// a lamp's ambient (La att(d), which GX's channel cannot attenuate): folded into the ambient register where its spread
// over the draw is within the tolerance, else the processor's
TEST pointlit_a_lamps_ambient(void) {
    Scene sc = zone();

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.4f, 0.4f, 0.4f, 100.0f, 1.0f, 0.0f, 0.5f);
    sc.l[1].a[0] = sc.l[1].a[1] = sc.l[1].a[2] = 0.5f;
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_AMBIENT, "a lamp's ambient 0.5"));
    sc.l[1].a[0] = sc.l[1].a[1] = sc.l[1].a[2] = 0.01f;
    CHECK_CALL(gx_within(&sc, &g_now, 4u + 1u, "a lamp's ambient 0.01, at half"));
    PASS();
}

// a spot (GX's angle term has no top clamp): the processor's
TEST pointlit_a_spot_stays_the_processors(void) {
    Scene sc = zone();

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.0f, 0.0f);
    sc.l[1].type = 2;
    sc.l[1].dir[2] = 1.0f;
    sc.l[1].theta = 0.5f, sc.l[1].phi = 1.2f;
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_SPOT, "a spot"));
    PASS();
}

// FFXI's Markets: the sun past 1, a second light, two lamps, a texture modulated, the vertices' colours within 1/2:
// GX's at half (colour 0 doubled by the TEV) with the lamps
TEST pointlit_the_markets_at_half(void) {
    Scene sc = zone();

    sc.l[0] = dir_light(0.3f, -0.2f, 0.93f, 1.2f, 0.835f, 0.424f);
    sc.l[1] = dir_light(-0.5f, 0.1f, 0.86f, 0.3f, 0.3f, 0.4f);
    sc.l[2] = lamp(1.0f, 0.5f, 3.0f, 0.15f, 0.12f, 0.08f, 30.0f, 1.0f, 0.0f, 0.1f);
    sc.l[3] = lamp(-1.5f, -0.5f, 3.5f, 0.1f, 0.08f, 0.05f, 30.0f, 1.0f, 0.0f, 0.1f);
    sc.n = 4;
    sc.texture = true;
    CHECK_CALL(gx_within(&sc, &g_now, 4u, "the Markets: the sun, a second light, two lamps, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.lh_draws);
    ASSERT_EQ(2u * FRAMES, g_new.st.pl_lights);
    PASS();
}

// lightbound: two lights 90 degrees apart, 1.2 and 0.8 (every N.L 1 at once would be 2.2 with the ambient: past 2, the
// processor's; their subsets' longest sum 1.44 with it, 1.64), the vertices' colours within 1/2: at half, exact
TEST lightbound_two_lights_apart_at_half(void) {
    Scene sc = zone();
    Sw old = g_now;

    sc.ambient = 0xFF333333u;
    sc.l[0] = dir_light(0.7071f, 0.0f, 0.7071f, 1.2f, 1.2f, 1.2f);
    sc.l[1] = dir_light(-0.7071f, 0.0f, 0.7071f, 0.8f, 0.8f, 0.8f);
    sc.n = 2;
    old.lhbound_old = true;
    frames(&sc, &old, &g_new);
    printf("crowdlit lightbound old: the processor lit %u draws (%s)\n", (unsigned)g_new.st.ff_cpu_draws,
           wl_d3d8_ff_why_name(g_new.why));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_BRIGHT_B2, g_new.why);
    CHECK_CALL(gx_within(&sc, &g_now, 4u, "two lights 90 degrees apart, by the bound, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.lh_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.lh_bound_draws);
    PASS();
}

// lhtol: colour 0 times B a little past 1 (the vertices' colours to 1, the sun alone): the processor's, or with the
// tolerance GX's at half, brighter by at most it
TEST lhtol_a_little_past_one(void) {
    Scene sc = zone();
    Sw tol = g_now;
    uint32_t n, worst;

    sc.ambient = 0xFF080808u;
    sc.l[0] = dir_light(0.0f, 0.0f, 1.0f, 1.02f, 1.02f, 1.02f); // (B 1.051: colours to 1 past 1 by 0.051)
    sc.colours = 1;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_BRIGHT_INEXACT, "the sun 1.02 over colours to 1"));
    tol.lh_tol = 16u;
    frames(&sc, &g_processor, &g_ref);
    frames(&sc, &tol, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit lhtol 16: %u of %u bytes differ, at most by %u; at half %u (within the tolerance %u)\n",
           (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.st.lh_draws,
           (unsigned)g_new.st.lh_tol_draws);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.lh_tol_draws);
    ASSERT(worst <= 13u + 2u); // (colour 0 times B past 1 by 13 255ths at most, and a rounding)
    // (a tolerance under that 13: not within it, the processor's)
    tol.lh_tol = 8u;
    frames(&sc, &tol, &g_new);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_new.st.lh_tol_draws);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_BRIGHT_INEXACT, g_new.why);
    PASS();
}

// matwords: a GX-lit draw of the material's colours, fetched at every frame (ffarraysold), sent as words: the same
// frames to the bit as structures (matwordsold), no structure sent
TEST matwords_the_material_lit_draw_as_words(void) {
    Scene sc = zone();
    Sw a = g_now, b = g_now;

    sc.material = true;
    sc.texture = true;
    sc.l[1] = dir_light(-0.5f, 0.1f, 0.86f, 0.3f, 0.3f, 0.4f);
    sc.n = 2;
    a.ffarrays_old = b.ffarrays_old = true;
    a.matwords_old = true;
    frames(&sc, &a, &g_ref);
    frames(&sc, &b, &g_new);
    printf("crowdlit matwords: structures %u, words %u (of them the material's %u); old structures %u, words %u\n",
           (unsigned)g_new.st.emit_structs, (unsigned)g_new.st.emit_words, (unsigned)g_new.st.mat_words,
           (unsigned)g_ref.st.emit_structs, (unsigned)g_ref.st.emit_words);
    ASSERT_EQ((uint32_t)FRAMES, g_ref.st.emit_structs);
    ASSERT_EQ(0u, g_new.st.emit_structs);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.emit_words);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.mat_words);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    // (with a lamp too: GX's eye space, the same words)
    sc.l[2] = lamp(1.0f, 0.5f, 3.0f, 0.5f, 0.4f, 0.3f, 100.0f, 1.0f, 0.0f, 0.1f);
    sc.n = 3;
    frames(&sc, &a, &g_ref);
    frames(&sc, &b, &g_new);
    ASSERT_EQ(0u, g_new.st.emit_structs);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    PASS();
}

// eye 1: every GX-lit draw in GX's eye space (the camera's): the same picture as the composite's, within a rounding
TEST eye_every_lit_draw_within_a_rounding(void) {
    Scene sc = zone();
    Sw eye = g_now;
    uint32_t n, worst;

    sc.texture = true;
    eye.eye = 1u;
    frames(&sc, &g_now, &g_ref);
    frames(&sc, &eye, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit eye 1: %u of %u bytes differ, at most by %u; drawn in the eye space %u\n", (unsigned)n,
           (unsigned)(W * H * 4u), (unsigned)worst, (unsigned)g_new.st.pl_eye);
    ASSERT_EQ(0u, g_ref.st.pl_eye);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ(0u, n); // (the same picture: the camera's z negated, w and depth the composite's)
    PASS();
}

// litbudget (the maths review's finding 1): a lamp whose attenuation passes 1 near the draw (a0 0: 1 / (a2 d^2), about
// 25 at a unit's distance) multiplies GX's 8-bit rounding of its colour, which a colour under half a 255th makes 0: the
// processor's (point-round); with the switch litbudgetold GX's, off by several 255ths
TEST litbudget_a_lamps_rounding_times_its_attenuation(void) {
    Scene sc = zone();
    Sw old = g_now;
    uint32_t n, worst;

    sc.material = true;
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.02f, 0.02f, 0.0025f, 100.0f, 0.0f, 0.0f, 0.04f);
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_ROUND, "a lamp's colour rounded, times its attenuation"));
    old.litbudget_old = true;
    frames(&sc, &old, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit litbudgetold: a lamp's rounding times its attenuation GX's: %u of %u bytes differ, at most by "
           "%u\n", (unsigned)n, (unsigned)(W * H * 4u), (unsigned)worst);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    ASSERT(worst >= 4u); // (what the budget refuses)
    PASS();
}

// litbudget (finding 3): an ambient below 0 (a light's negative ambient), which GX's register makes 0: the processor's
// (negative); litbudgetold GX's, brighter
TEST litbudget_a_negative_ambient(void) {
    Scene sc = zone();
    Sw old = g_now;
    uint32_t n, worst;

    sc.l[0].a[0] = sc.l[0].a[1] = sc.l[0].a[2] = -0.3f;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_NEGATIVE, "an ambient below 0"));
    old.litbudget_old = true;
    frames(&sc, &old, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit litbudgetold: an ambient below 0 GX's: %u bytes differ, at most by %u\n", (unsigned)n,
           (unsigned)worst);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT(worst >= 8u);
    PASS();
}

// point-sum (the claims review's finding 1): vcolit at full (the vertices' colours to 1), the sun 0.7 and a lamp 0.9:
// the sum past 1 where both face a vertex, which GX clamps before the vertex's colour multiplies it (Direct3D after):
// the processor's, with litbudgetold too; with the tolerance 255 GX's, darker by colour 0 times the sum past 1 (gxsoft
// clamps as the console does: before the product)
TEST pointlit_the_sum_past_one_at_full(void) {
    Scene sc = zone();
    Sw old = g_now, t = g_now;
    uint32_t n, worst, brighter = 0, i;

    sc.colours = 1;
    sc.l[0] = dir_light(0.3f, -0.2f, 0.93f, 0.7f, 0.7f, 0.7f);
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.9f, 0.9f, 0.9f, 100.0f, 1.0f, 0.0f, 0.1f);
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_SUM, "vcolit at full, the sun and a lamp past 1"));
    old.litbudget_old = true;
    frames(&sc, &old, &g_new);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT_SUM, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    t.point_tol = 255u;
    frames(&sc, &t, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    for (i = 0; i < (uint32_t)W * H * 4u; i++) {
        brighter += g_new.frame[i] > g_ref.frame[i] + 2u ? 1u : 0u;
    }
    printf("crowdlit pointtol 255: vcolit's sum past 1 clamped before the product: %u bytes differ, at most by %u, "
           "brighter %u\n", (unsigned)n, (unsigned)worst, (unsigned)brighter);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    ASSERT(worst >= 32u);
    ASSERT_EQ(0u, brighter);
    PASS();
}

// a lamp's ambient folded (the claims review's finding 2): the sun's ambient 0.1 and a lamp's 0.5 whose attenuation
// spans about 0.5..0.93 over the draw, within FFXI_GX_POINTTOL 16: the register's Ga + La_sun + La_lamp at the middle
// of the lamp's least and most; GX's within that spread of the processor's (half of it times colour 0), not past it
TEST pointlit_a_lamps_ambient_folded(void) {
    Scene sc = zone();
    Sw t = g_now;

    sc.l[0].a[0] = sc.l[0].a[1] = sc.l[0].a[2] = 0.1f;
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.3f, 0.3f, 0.3f, 100.0f, 1.0f, 0.0f, 0.05f);
    sc.l[1].a[0] = sc.l[1].a[1] = sc.l[1].a[2] = 0.5f;
    sc.n = 2;
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_AMBIENT, "a lamp's ambient 0.5 over a spread, tolerance 1"));
    t.point_tol = 16u;
    CHECK_CALL(gx_within(&sc, &t, LAMP_FOLD_TOL, "a lamp's ambient 0.5 folded, tolerance 16, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    PASS();
}

// a camera turned and moved, the projection's w twice the camera's z and its centre moved (the claims review's
// finding 3): a lamp GX's within a rounding; the same picture as without the view (the lamp's position through it);
// eye 1's picture the composite's to the bit
TEST pointlit_a_general_camera(void) {
    Scene sc = zone();
    Sw eye = g_now;
    uint32_t n, worst;

    sc.texture = true;
    sc.view = true;
    sc.off_centre = true;
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.1f, 0.15f);
    sc.n = 2;
    CHECK_CALL(gx_within(&sc, &g_now, 4u, "a lamp, a camera turned and moved, s 2, off centre, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    sc.view = false;
    frames(&sc, &g_now, &g_ref);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit camera: with the view and without: %u of %u bytes differ, at most by %u\n", (unsigned)n,
           (unsigned)(W * H * 4u), (unsigned)worst);
    ASSERT_EQ(g_ref.lit, g_new.lit);
    ASSERT(n < (uint32_t)W * H / 100u); // (edge pixels at most: the world's roundings through the view)
    sc = zone();
    sc.texture = true;
    sc.view = true;
    sc.off_centre = true;
    eye.eye = 1u;
    frames(&sc, &g_now, &g_ref);
    frames(&sc, &eye, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit camera eye 1: %u of %u bytes differ, at most by %u\n", (unsigned)n, (unsigned)(W * H * 4u),
           (unsigned)worst);
    ASSERT(g_ref.lit > 20000u);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    ASSERT_EQ(0u, n);
    PASS();
}

// lampsgx (W4-4): a projection with a constant clip x, y offset: a lamp's draw refused (point-eye) without the lever, the
// processor's per vertex; with it GX's, the eye space and the lamp shifted by the offset, within the rounding the plain
// camera has; and the picture the same as the offset-free projection's drawn through the same view moved by it
TEST lampsgx_a_projection_with_an_offset(void) {
    Scene sc = zone();
    Sw on = g_now;
    uint32_t n, worst;

    sc.texture = true;
    sc.offset = true;
    sc.l[1] = lamp(1.0f, 0.5f, 4.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.6f, 0.3f); // (a close, steep lamp)
    sc.n = 2;
    // (off: refused as before, the processor's: the reason point-eye, no GX light)
    frames(&sc, &g_now, &g_new);
    printf("crowdlit lampsgx off: the processor's (%s): %u of %u draws\n", wl_d3d8_ff_why_name(g_new.why),
           (unsigned)g_new.st.ff_cpu_draws, (unsigned)FRAMES);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT_EYE, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_new.st.pl_eye);
    // (on: GX's, within the camera's rounding of the processor's, in the eye space)
    on.lampsgx = true;
    CHECK_CALL(gx_within(&sc, &on, 4u, "a lamp, a projection with a clip offset, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    // (the draws with no lamp: not in the eye space, the composite's as before; the lever changes nothing)
    sc.n = 1;
    frames(&sc, &g_now, &g_ref);
    frames(&sc, &on, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    ASSERT_EQ(0u, n);
    ASSERT_EQ(0u, g_new.st.pl_eye);
    // (an offset with the lever on and eye 1: every draw in the eye space, the same picture as the composite's)
    {
        Sw eye = on;

        sc.n = 2;
        sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.1f, 0.15f);
        eye.eye = 1u;
        frames(&sc, &on, &g_ref);
        frames(&sc, &eye, &g_new);
        differ(&g_ref, &g_new, &n, &worst);
        ASSERT_EQ(0u, n);
    }
    PASS();
}

// lampsgx: a right-handed projection (p11 -1, p10 -1: the console's lamp draws, light.c's once-logged refusal): refused
// (point-eye) without the lever, the processor's per vertex; with it GX's, its eye space the camera's as it is (not
// negated), the lamp, the normals and the projection with it, within the rounding the left-handed camera has, and the
// picture the left-handed camera's of the same scene
TEST lampsgx_a_right_handed_projection(void) {
    Scene sc = zone();
    Sw on = g_now;
    uint32_t n, worst;

    sc.texture = true;
    sc.view = true;
    sc.rh = true;
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.1f, 0.15f);
    sc.n = 2;
    frames(&sc, &g_now, &g_new);
    printf("crowdlit lampsgx rh off: the processor's (%s): %u of %u draws\n", wl_d3d8_ff_why_name(g_new.why),
           (unsigned)g_new.st.ff_cpu_draws, (unsigned)FRAMES);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT_EYE, g_new.why);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    on.lampsgx = true;
    CHECK_CALL(gx_within(&sc, &on, 4u, "a lamp, a right-handed projection, at half"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_draws);
    // (the same picture as the left-handed camera's, the lever on)
    sc.rh = false;
    frames(&sc, &on, &g_ref);
    sc.rh = true;
    frames(&sc, &on, &g_new);
    differ(&g_ref, &g_new, &n, &worst);
    printf("crowdlit lampsgx rh against lh: %u of %u bytes differ, at most by %u\n", (unsigned)n, (unsigned)(W * H * 4u),
           (unsigned)worst);
    ASSERT_EQ(g_ref.lit, g_new.lit);
    ASSERT(worst <= 4u);
    // (no lamp, eye 1: every draw in the eye space, the composite's picture)
    {
        Sw eye = on;

        sc.n = 1;
        eye.eye = 1u;
        frames(&sc, &on, &g_ref);
        frames(&sc, &eye, &g_new);
        differ(&g_ref, &g_new, &n, &worst);
        ASSERT_EQ(0u, n);
        ASSERT_EQ((uint32_t)FRAMES, g_new.st.pl_eye);
    }
    PASS();
}

// S0: the reasons the processor lights a draw, counted
TEST s0_the_processors_reasons(void) {
    Scene sc = zone();

    // (a lamp with the switch pointlitold: POINT)
    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.0f, 0.1f);
    sc.n = 2;
    {
        Sw p = g_now;

        p.pointlit_old = true;
        frames(&sc, &p, &g_new);
        ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT, g_new.why);
        ASSERT_EQ((uint32_t)FRAMES * VERTS, g_new.st.ff_cpu_why[WL_D3D8_FFWHY_POINT]);
        ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_why_draws[WL_D3D8_FFWHY_POINT]);
    }
    sc.n = 1;
    sc.l[0] = dir_light(0.3f, -0.2f, 0.93f, 2.4f, 1.0f, 1.0f); // (a light over 2)
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_BRIGHT_OVER2, "a light over 2"));
    // (a world scaled with NORMALIZENORMALS off: counted, GX's normals unit, Direct3D's not)
    sc = zone();
    sc.unnormal = true;
    frames(&sc, &g_now, &g_new);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_unnormal);
    PASS();
}


// W7-1 pointvtx: a lamp inside the draw's box (the model's own glass and frame hold its light) with a0 0: the box's nearest
// distance is 0 and the sum 0, refused (point-atten); at the vertices' nearest distance it is above 0 at every vertex,
// and GX's light is Direct3D's
static Scene lamp_in_the_box(float a0, float a1, float a2) {
    Scene sc = zone();

    sc.l[1] = lamp(0.37f, 0.13f, 4.5f, 0.4f, 0.4f, 0.4f, 100.0f, a0, a1, a2);
    sc.n = 2;
    return sc;
}

TEST pointvtx_a_lamp_in_its_box(void) {
    Scene sc = lamp_in_the_box(0.0f, 10.0f, 0.0f);
    Sw on = g_now, dry = g_now;

    // (off: refused for point-atten, as before)
    CHECK_CALL(processor_still(&sc, WL_D3D8_FFWHY_POINT_ATTEN, "a lamp in its box"));
    // (on: GX's, within the pointlit rounding of the processor's)
    on.pointvtx = 1u;
    CHECK_CALL(gx_within(&sc, &on, 8u, "a lamp in its box by the vertices"));
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pv_draws);
    ASSERT_EQ(0u, g_new.st.ff_cpu_why[WL_D3D8_FFWHY_POINT_ATTEN]);
    // (the arrays' own positions served the frames after the first: the walk's source, not the fetch's fallback)
    ASSERT_EQ(FRAMES - 1u, g_new.st.ffa_draws);
    // (the dry check: decided as before, the frames the same to the bit; the rule's draws counted, no vertex at a sum of 0)
    frames(&sc, &g_now, &g_ref);
    dry.pointvtx = 2u;
    frames(&sc, &dry, &g_new);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ(0u, g_new.st.pv_draws);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pv_dry_draws);
    ASSERT_EQ((uint32_t)FRAMES * VERTS, g_new.st.pv_dry_verts);
    ASSERT_EQ(0u, g_new.st.pv_dry_bad);
    PASS();
}

// ... every term 0: the sum is 0 at every vertex, Direct3D's 1 and GX's infinity: refused whatever the rule
TEST pointvtx_a_sum_of_zero_stays_refused(void) {
    Scene sc = lamp_in_the_box(0.0f, 0.0f, 0.0f);
    Sw on = g_now;

    on.pointvtx = 1u;
    frames(&sc, &on, &g_new);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_draws);
    ASSERT_EQ((unsigned)WL_D3D8_FFWHY_POINT_ATTEN, g_new.why);
    ASSERT_EQ(0u, g_new.st.pv_draws);
    PASS();
}

// ... a light well outside the box: the box's distance already above 0, the draw GX's with the rule on or off, the same
TEST pointvtx_leaves_a_draw_the_box_takes(void) {
    Scene sc = zone();
    Sw on = g_now;

    sc.l[1] = lamp(1.0f, 0.5f, 3.0f, 0.7f, 0.5f, 0.3f, 100.0f, 1.0f, 0.1f, 0.15f);
    sc.n = 2;
    frames(&sc, &g_now, &g_ref);
    on.pointvtx = 1u;
    frames(&sc, &on, &g_new);
    ASSERT_MEM_EQ(g_ref.frame, g_new.frame, sizeof g_ref.frame);
    ASSERT_EQ(0u, g_new.st.pv_draws);
    ASSERT_EQ(0u, g_new.st.ff_cpu_draws);
    PASS();
}

// W7-1 prolitlog: the counter sees the refused lamp: the light's box holds it (sum 0), the nearest vertex is clear of it, and
// from one frame to the next only the world (the view) moves
TEST prolitlog_counts_the_lamp_in_its_box(void) {
    Scene sc = lamp_in_the_box(0.0f, 10.0f, 0.0f);

    wl_d3d8_set_prolitlog(true);
    frames(&sc, &g_now, &g_new);
    wl_d3d8_set_prolitlog(false);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.ff_cpu_why_draws[WL_D3D8_FFWHY_POINT_ATTEN]);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pa_lights);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pa_box0);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.pa_vtx_clear);
    ASSERT_EQ(0u, g_new.st.pa_vtx_bad);
    ASSERT(g_new.st.pa_vmin > 0.0f && g_new.st.pa_vmin < 0.2f);
    ASSERT_EQ((uint32_t)FRAMES, g_new.st.rp_draws);
    ASSERT_EQ(1u, g_new.st.rp_new);
    ASSERT_EQ((uint32_t)FRAMES - 1u, g_new.st.rp_view);
    PASS();
}

// ... and it is log only: the frames, the draws and the processor's reasons are the same with it on as off, to the bit
TEST prolitlog_changes_nothing(void) {
    Scene sc = lamp_in_the_box(0.0f, 10.0f, 0.0f);
    Run off;

    frames(&sc, &g_now, &g_ref);
    off = g_ref;
    wl_d3d8_set_prolitlog(true);
    frames(&sc, &g_now, &g_new);
    wl_d3d8_set_prolitlog(false);
    ASSERT_MEM_EQ(off.frame, g_new.frame, sizeof off.frame);
    ASSERT_EQ(off.why, g_new.why);
    ASSERT_EQ(off.st.ff_cpu_draws, g_new.st.ff_cpu_draws);
    ASSERT_EQ(off.st.ff_cpu_vertices, g_new.st.ff_cpu_vertices);
    ASSERT_EQ(off.st.pv_draws, g_new.st.pv_draws);
    ASSERT_EQ(0u, off.st.rp_draws);
    ASSERT_EQ(0u, off.st.pa_lights);
    PASS();
}

SUITE(d3d8_crowdlit) {
    RUN_TEST(vcolit_the_sun_alone_gx_lit);
    RUN_TEST(pointlit_a_lamp_within_its_range);
    RUN_TEST(pointlit_two_lamps_and_the_vertex_alpha);
    RUN_TEST(pointlit_a_lamp_out_of_range_left_out);
    RUN_TEST(pointlit_a_straddled_range);
    RUN_TEST(pointlit_a_lamps_ambient);
    RUN_TEST(pointlit_a_spot_stays_the_processors);
    RUN_TEST(pointlit_the_markets_at_half);
    RUN_TEST(lightbound_two_lights_apart_at_half);
    RUN_TEST(lhtol_a_little_past_one);
    RUN_TEST(matwords_the_material_lit_draw_as_words);
    RUN_TEST(eye_every_lit_draw_within_a_rounding);
    RUN_TEST(s0_the_processors_reasons);
    RUN_TEST(litbudget_a_lamps_rounding_times_its_attenuation);
    RUN_TEST(litbudget_a_negative_ambient);
    RUN_TEST(pointlit_the_sum_past_one_at_full);
    RUN_TEST(pointlit_a_lamps_ambient_folded);
    RUN_TEST(pointlit_a_general_camera);
    RUN_TEST(lampsgx_a_projection_with_an_offset);
    RUN_TEST(lampsgx_a_right_handed_projection);
    RUN_TEST(pointvtx_a_lamp_in_its_box);
    RUN_TEST(pointvtx_a_sum_of_zero_stays_refused);
    RUN_TEST(pointvtx_leaves_a_draw_the_box_takes);
    RUN_TEST(prolitlog_counts_the_lamp_in_its_box);
    RUN_TEST(prolitlog_changes_nothing);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_crowdlit);
    GREATEST_MAIN_END();
}
