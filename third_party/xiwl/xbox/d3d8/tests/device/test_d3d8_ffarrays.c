// SPDX-License-Identifier: MIT
// ffarrays: a fixed-function draw GX's transform unit takes, of a vertex buffer drawn before, drawn from the buffer's
// arrays (vbcache.c) and its indices' display list (dlist.c), as a vertex program's draw is (light.c d3d8_ff_cached),
// gives the frames of every vertex fetched, made and sent (the switch d3d8ffarraysold: wl_d3d8_set_ffarrays_old): to the
// bit where GX's texgen adds no rounding (no texture transform nor linear texture, or one of the two alone), within a
// rounding where a linear texture's scale is folded into a texture transform's matrix. A synthetic bumped grid in an
// FVF of XYZ | NORMAL | DIFFUSE | TEX1 and in a fixed-function declaration of two streams (the position in one, the
// normal, colour and coordinates in the other), unlit and lit by a directional light GX lights, with and without a
// texture transform, a linear texture, a second stage reading the same set; the draws the arrays cannot give drawn as
// before (the processor's lights, a generated or projected coordinate, pre-transformed vertices, the UP forms); bytes
// the write watch saw stored drawn at the next frame. Drawn by wl/gxsoft.
// vcolit: a lit draw whose material's diffuse and ambient are the vertex's colour (COLORVERTEX, D3DMCS_COLOR1, the
// emissive the material's and zero) lit by GX's lights (COLOR0 of the vertex's material, its alpha the vertex's) and
// drawn from the arrays, its frames within a rounding of the processor's lights (the switch d3d8vcolitold) while the
// light's sum stays within 1; above it GX's darker (approximate: GX clamps the sum before the product; lightheadroom
// leaves it, every value GX holds within 1); six directional lights GX's too; an emissive of the vertex's or a
// mismatched ambient still the processor's.
// fetchlive: every configuration's frames to the bit with the switch d3d8fetchliveold (every register the fixed function
// may read fetched) and without it.
// lightheadroom: a light or the ambient past 1 (xi-on-anything's sun, (1.2, 0.835, 0.424), and a second light) GX's
// where that is exact at every pixel, within a rounding of the processor's (the switch d3d8lightheadroomold refuses it):
// with the vertex's colour as the material at half (colour 0 doubled by the TEV) where in each component no vertex's lit
// colour passes 1 (the sum between 1 and 2, the vertices' colours within 1/2) or every one's does (red's ambient past 1,
// the vertices' red past 0.69: the doubling's clamp acting, its stages reading 1); the vertices' colours to 1 (a
// triangle's on both sides of 1) and a sum past 2 the processor's, to the bit, or GX's at full with lightclamp
// (approximate, darker); with the material's colours (an emissive) split into GX's lights of the same direction, within
// a rounding, and the processor's where they do not fit; stage 0's MODULATE, a SELECTARG of the diffuse colour (its own
// scale 2, no stage more), stage 1's MODULATE of it; from the arrays.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x40000u, W = 320, H = 240, COLS = 24, ROWS = 18, VERTS = COLS * ROWS };
enum { INDICES = (COLS - 1) * (ROWS - 1) * 6, FRAMES = 6 };
enum {
    VB_FVF = BASE + 0x1000u,  // 36 bytes a vertex: position, normal, colour, (u, v)
    VB_POS = BASE + 0x6000u,  // 12: the declaration's stream 0, the position
    VB_REST = BASE + 0x8000u, // 24: its stream 1, the normal, colour and (u, v)
    VB_RHW = BASE + 0xC000u,  // 28: pre-transformed (x, y, z, rhw), colour, (u, v)
    IB = BASE + 0x10000u,
    TEX = BASE + 0x14000u,    // a 4 x 4 swizzled A8R8G8B8 checker
    LTEX = BASE + 0x15000u,   // a 48 x 16 linear A8R8G8B8 one (its coordinates texels)
    LTEX_W = 48,
    LTEX_H = 16
};
enum { FVF_XYZ = 0x002, FVF_XYZRHW = 0x004, FVF_NORMAL = 0x010, FVF_DIFFUSE = 0x040, FVF_TEX1 = 0x100 };

static uint8_t *g_arena;
static bool g_alpha; // (vcolit) the grid's colours of varying alpha
static bool g_dark;  // (lightheadroom) the grid's colours within 1/2
static bool g_hot;   // (lightheadroom) the grid's red 0.69..1, its green and blue within 1/2
static uint8_t g_frame[W * H * 4];
static uint32_t g_stores; // the test's stores the watch has seen
static WlD3d8Device *g_dev;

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

static uint64_t hash(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull;
    size_t i;

    for (i = 0; i < n; i++) {
        h = (h ^ b[i]) * 1099511628211ull;
    }
    return h;
}

// a scene's variation
typedef struct Cfg {
    bool decl;      // the declaration of two streams (else the FVF)
    unsigned light; // 0 unlit, 1 a directional light (GX's), 2 a point light (the processor's)
    bool linear;    // stage 0 the linear texture (its coordinates in texels), else the swizzled one
    bool xform;     // stage 0's texture transform (TEXTURETRANSFORMFLAGS ttf)
    uint32_t ttf;
    uint32_t tci;   // stage 0's TEXCOORDINDEX
    bool two;       // a second stage (the checker again) reading set 0 through a texture transform of its own
    bool rhw;       // pre-transformed vertices (XYZRHW | DIFFUSE | TEX1)
    bool up;        // the UP form (the FVF's vertices and the indices the caller's)
    // vcolit (light 1): 0 the material's colours; 1 the diffuse and ambient the vertex's (COLOR1), the emissive the
    // material's zero; 2 ... and the emissive the vertex's too; 3 the diffuse alone the vertex's (the ambient the
    // material's); 4 the diffuse and ambient the vertex's, the material's emissive not zero
    unsigned vcol;
    unsigned lights; // directional lights (0: one)
    bool bright;     // the ambient and the lights' sum above 1 (vcolit's approximate case)
    bool alpha;      // the vertices' alpha varying, blended over the black (the vertex's alpha: ALPHA0)
    // lightheadroom: 0 none; else room `room` of g_rooms (the ambient and directional lights, the sun first)
    unsigned room;
    bool emissive; // ... the material's emissive 0.1 (its colours: vcol 0)
    bool dark;     // ... the vertices' colours within 1/2 (vcolit at half: no vertex's colour past 1)
    // ... the stages: 0 stage 0 MODULATE of the texture and the diffuse colour; 1 SELECTARG1 of the diffuse colour (no
    // texture read); 2 stage 0 SELECTARG1 of the texture, stage 1 MODULATE of CURRENT and the diffuse colour
    unsigned ops;
    bool hot; // ... the vertices' red 0.69..1, their green and blue within 1/2 (room 5: every vertex's red lit past 1)
} Cfg;

// lightheadroom's rooms: the ambient (D3DRS_AMBIENT), the lights' count and colours (the directions lights()'s)
typedef struct Room {
    uint32_t ambient;
    unsigned n;
    float color[8][3];
    float sun_ambient[3]; // the first light's ambient
} Room;

#define SUN {1.2f, 0.835f, 0.424f}
static const Room g_rooms[] = {
    // 1: the sun at half its colour and a second light, the sum within 1 (B 0.988: at full, as before)
    {0xFF303030u, 2, {{0.6f, 0.4175f, 0.212f}, {0.2f, 0.2f, 0.25f}}, {0, 0, 0}},
    // 2: the sun and a second light, the sum between 1 and 2 (B 1.69: at half)
    {0xFF303030u, 2, {SUN, {0.3f, 0.3f, 0.4f}}, {0, 0, 0}},
    // 3: the sun and a brighter second light, the sum past 2 (B 2.35: the processor's)
    {0xFF404040u, 2, {SUN, {0.9f, 0.9f, 0.9f}}, {0, 0, 0}},
    // 4: the sun and seven dim lights: with the material's colours the sun's split does not fit COLOR0's eight
    {0xFF202020u, 8, {SUN, {0.05f, 0.05f, 0.05f}, {0.05f, 0.05f, 0.05f}, {0.05f, 0.05f, 0.05f}, {0.05f, 0.05f, 0.05f},
                      {0.05f, 0.05f, 0.05f}, {0.05f, 0.05f, 0.05f}, {0.05f, 0.05f, 0.05f}}, {0, 0, 0}},
    // 5: room 2 with the sun's ambient red 1.3: red's A 1.49 (past 1, its B 2.99), green's B 1.32, blue's 1.01
    {0xFF303030u, 2, {SUN, {0.3f, 0.3f, 0.4f}}, {1.3f, 0.0f, 0.0f}},
};

// which switch a run's `old` turns on
enum { SW_FFARRAYS, SW_VCOLIT, SW_FETCHLIVE, SW_LIGHTHEADROOM };
static unsigned g_switch;
static bool g_headroom_off; // (lightheadroom) the switch d3d8lightheadroomold in both runs
static bool g_clamp;        // (lightheadroom) lightclamp in the run without the switch
static bool g_alternate;    // (lightheadroom) each frame drawn again with the room's lights at half their colour

// a run's frames as hashes, the pixels lit in each, the last frame, the vertices GX took, the statistics
typedef struct Run {
    uint64_t frame[FRAMES], took;
    uint32_t lit[FRAMES], prims;
    uint32_t stages; // (lightheadroom) the TEV stages of the last program applied, its validator's errors and warnings
    uint32_t tev_errors, tev_warnings;
    uint32_t alt[FRAMES + 1][2]; // (lightheadroom, g_alternate) each frame's two draws' TEV stages (restore NULL)
    WlD3d8DrawStats st;
} Run;

static Run *g_into;

static void take(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    const uint32_t p = (uint32_t)prim;

    (void)user;
    if (g_into != NULL) {
        g_into->took = (g_into->took ^ hash(&p, sizeof p) ^ hash(&count, sizeof count)) * 1099511628211ull;
        g_into->took = (g_into->took ^ hash(vertices, (size_t)count * sizeof *vertices)) * 1099511628211ull;
        g_into->prims++;
    }
}

// the grid in every buffer: a bump z = 0.4 sin(1.3 x) cos(1.1 y) over x -2..2, y -1.5..1.5, its normal toward the eye
// (-z), each vertex's colour its own (`tint` added), (u, v) 0..us and 0..vs across it; its triangle list
static void grid(uint32_t tint, float us, float vs) {
    uint32_t r, c, k = 0;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++) {
            const uint32_t i = r * COLS + c, fvf = VB_FVF + 36u * i, pos = VB_POS + 12u * i, rest = VB_REST + 24u * i;
            const uint32_t rhw = VB_RHW + 28u * i;
            const float x = -2.0f + 4.0f * (float)c / (COLS - 1), y = -1.5f + 3.0f * (float)r / (ROWS - 1);
            const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
            const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y), zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
            const float l = sqrtf(zx * zx + zy * zy + 1.0f);
            const float n[3] = {zx / l, zy / l, -1.0f / l};
            const float u = us * (float)c / (COLS - 1), v = vs * (float)r / (ROWS - 1);
            const uint32_t alpha = g_alpha ? 0x60u + (i * 37u & 0x9Fu) : 0xFFu;
            const uint32_t h = i * 0x9E3779u + tint;
            const uint32_t color = g_hot    ? alpha << 24 | 0xB02020u | (h & 0x004F5F5Fu)
                                   : g_dark ? alpha << 24 | 0x202020u | (h & 0x005F5F5Fu)
                                            : alpha << 24 | 0x404040u | (h & 0x00BFBFBFu);

            putf(fvf, x), putf(fvf + 4, y), putf(fvf + 8, z);
            putf(fvf + 12, n[0]), putf(fvf + 16, n[1]), putf(fvf + 20, n[2]);
            wl_wr_le32(g_arena + (fvf + 24 - BASE), color);
            putf(fvf + 28, u), putf(fvf + 32, v);
            putf(pos, x), putf(pos + 4, y), putf(pos + 8, z);
            putf(rest, n[0]), putf(rest + 4, n[1]), putf(rest + 8, n[2]);
            wl_wr_le32(g_arena + (rest + 12 - BASE), color);
            putf(rest + 16, u), putf(rest + 20, v);
            putf(rhw, 20.0f + 280.0f * (float)c / (COLS - 1)), putf(rhw + 4, 20.0f + 200.0f * (float)r / (ROWS - 1));
            putf(rhw + 8, 0.5f), putf(rhw + 12, 1.0f);
            wl_wr_le32(g_arena + (rhw + 16 - BASE), color);
            putf(rhw + 20, u), putf(rhw + 24, v);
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
}

static void textures(void) {
    uint32_t i;

    for (i = 0; i < 16; i++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * i, 0xFF000000u | (i * 0x0F3355u & 0xFFFFFFu) | 0x303030u);
    }
    for (i = 0; i < (uint32_t)LTEX_W * LTEX_H; i++) {
        wl_wr_le32(g_arena + (LTEX - BASE) + 4u * i, 0xFF000000u | (i * 0x2F1B57u & 0xFFFFFFu) | 0x202020u);
    }
}

static void bind(uint32_t stage, bool linear) {
    WlD3d8Image im;

    memset(&im, 0, sizeof im);
    if (linear) {
        im.key = 0x5100u;
        im.data_va = LTEX;
        im.format = 0x2u << 4 | 0x12u << 8 | 1u << 16;
        im.size = (LTEX_W - 1u) | (LTEX_H - 1u) << 12 | (LTEX_W * 4u / 64u - 1u) << 24;
    } else {
        im.key = 0x5000u;
        im.data_va = TEX;
        im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    }
    wl_d3d8_set_texture(g_dev, stage, &im);
}

static void lights(const Cfg *cfg, float scale) {
    // (vcolit's six: each from its own side, all toward the eye's half)
    static const float dirs[8][3] = {{0.3f, -0.2f, 0.93f}, {-0.5f, 0.1f, 0.86f}, {0.1f, 0.6f, 0.79f},
                                     {-0.2f, -0.6f, 0.77f}, {0.7f, 0.3f, 0.65f}, {-0.6f, -0.4f, 0.69f},
                                     {0.4f, 0.5f, 0.77f},   {-0.3f, 0.7f, 0.65f}};
    const Room *room = cfg->room != 0 ? &g_rooms[cfg->room - 1u] : NULL;
    const unsigned kind = cfg->light, n = room != NULL ? room->n : cfg->lights != 0 ? cfg->lights : 1u;
    WlD3d8Material mat;
    WlD3d8Light l;
    unsigned i;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.3f;
    if (cfg->vcol == 4 || cfg->emissive) {
        mat.emissive[0] = mat.emissive[1] = mat.emissive[2] = 0.1f;
    }
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT,
                             room != NULL ? room->ambient : cfg->bright ? 0xFF606060u : 0xFF303030u);
    // (the material's colours: GX's lights can; vcolit: the vertex's colour the diffuse and ambient, or more)
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, cfg->vcol != 0 ? 1u : 0u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);                    // COLOR1
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, cfg->vcol == 3 ? 0u : 1u); // MATERIAL, COLOR1
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, cfg->vcol == 2 ? 1u : 0u);
    for (i = 0; i < n; i++) {
        // (one light's colour 1 (0.75 of the vertex's material: the sum within 1), six lights' each 0.12)
        const float c = n > 1 ? 0.12f : cfg->vcol != 0 && !cfg->bright ? 0.75f : 1.0f;

        memset(&l, 0, sizeof l);
        l.type = kind == 1 ? 3u : 1u; // (directional; a point light: the processor's)
        l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = c;
        if (room != NULL) {
            l.diffuse[0] = room->color[i][0] * scale;
            l.diffuse[1] = room->color[i][1] * scale;
            l.diffuse[2] = room->color[i][2] * scale;
            if (i == 0) {
                l.ambient[0] = room->sun_ambient[0], l.ambient[1] = room->sun_ambient[1];
                l.ambient[2] = room->sun_ambient[2];
            }
        }
        l.direction[0] = dirs[i][0], l.direction[1] = dirs[i][1], l.direction[2] = dirs[i][2];
        l.position[0] = 1.0f, l.position[1] = 1.0f, l.position[2] = -2.0f;
        l.range = 100.0f;
        l.attenuation0 = 1.0f;
        wl_d3d8_set_light(g_dev, i, &l);
        wl_d3d8_light_enable(g_dev, i, 1);
    }
}

// FRAMES frames of the grid drawn as `cfg` says (the switch d3d8ffarraysold `old`) into *out, its world turned a little
// at each; `restore` (not NULL): after the frames, the grid's colours stored again (the watch sees them) and one more
// frame drawn, its picture there
static void frames(const Cfg *cfg, bool old, Run *out, uint8_t *restore) {
    static const uint32_t decl[] = {0x20000000u,     0x40320000u | 0, 0x20000001u, 0x40320000u | 2,
                                    0x40400000u | 3, 0x40220000u | 9, 0xFFFFFFFFu};
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // (Direct3D's left-handed perspective: 60 degrees, 4:3, z 1..50)
    static const float proj[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static const float tt0[16] = {0.8f, 0.3f, 0, 0, -0.3f, 0.8f, 0, 0, 0.15f, -0.2f, 1, 0, 0, 0, 0, 1};
    static const float tt0l[16] = {LTEX_W, 0, 0, 0, 0, LTEX_H, 0, 0, 0.5f, 0.25f, 1, 0, 0, 0, 0, 1};
    static const float tt1[16] = {2.0f, 0, 0, 0, 0, 2.0f, 0, 0, 0.25f, 0.5f, 1, 0, 0, 0, 0, 1};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8VertexShader *vs = NULL;
    uint32_t f, i, n = restore != NULL ? FRAMES + 1u : FRAMES;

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
    wl_d3d8_set_ffarrays_old(old && g_switch == SW_FFARRAYS);
    wl_d3d8_set_vcolit_old(old && g_switch == SW_VCOLIT);
    wl_d3d8_set_fetchlive_old(old && g_switch == SW_FETCHLIVE);
    wl_d3d8_set_lightheadroom_old((old && g_switch == SW_LIGHTHEADROOM) || g_headroom_off);
    wl_d3d8_set_light_clamp(g_clamp && !old);
    g_alpha = cfg->alpha;
    g_dark = cfg->dark;
    g_hot = cfg->hot;
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, cfg->light != 0 && !cfg->rhw ? 1u : 0u);
    if (cfg->light != 0 && !cfg->rhw) {
        lights(cfg, 1.0f);
    }
    if (cfg->alpha) {
        // (the vertex's alpha times the texture's, blended over the black: Direct3D's from the diffuse source)
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0x302u);  // SRCALPHA
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x303u); // INVSRCALPHA
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, 4);   // MODULATE
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, 2); // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG2, 0); // DIFFUSE
    }
    textures();
    grid(0, cfg->linear ? (cfg->xform ? 1.0f : (float)LTEX_W) : 3.0f, cfg->linear ? (cfg->xform ? 1.0f : (float)LTEX_H) : 2.0f);
    bind(0, cfg->linear);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, cfg->ops == 0 ? 4u : 2u); // MODULATE, SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, cfg->ops == 1 ? 0u : 2u); // DIFFUSE, TEXTURE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, 0);                     // DIFFUSE
    if (cfg->ops == 2) {
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 1); // CURRENT
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 0); // DIFFUSE
    }
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXCOORDINDEX, cfg->tci);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, cfg->xform ? cfg->ttf : 0u);
    wl_d3d8_set_transform(g_dev, 2, cfg->linear ? tt0l : tt0);
    if (cfg->two) {
        bind(1, false);
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLORARG2, 1); // CURRENT
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_TEXCOORDINDEX, 0);
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 2); // COUNT2
        wl_d3d8_set_transform(g_dev, 3, tt1);
    }
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj);
    if (cfg->decl) {
        (void)wl_d3d8_create_vertex_shader(g_dev, decl, sizeof decl / sizeof decl[0], NULL, 0, &vs);
        wl_d3d8_set_vertex_shader(g_dev, vs);
        wl_d3d8_set_stream_source(g_dev, 0, VB_POS, 12);
        wl_d3d8_set_stream_source(g_dev, 1, VB_REST, 24);
    } else if (cfg->rhw) {
        wl_d3d8_set_fvf(g_dev, FVF_XYZRHW | FVF_DIFFUSE | FVF_TEX1);
        wl_d3d8_set_stream_source(g_dev, 0, VB_RHW, 28);
    } else {
        wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_DIFFUSE | FVF_TEX1);
        wl_d3d8_set_stream_source(g_dev, 0, VB_FVF, 36);
    }
    g_into = out;
    wl_host_gx_direct_hook(take, NULL);
    for (f = 0; f < n; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};

        if (f == FRAMES) {
            grid(0x123456u, cfg->linear ? (cfg->xform ? 1.0f : (float)LTEX_W) : 3.0f,
                 cfg->linear ? (cfg->xform ? 1.0f : (float)LTEX_H) : 2.0f);
            g_stores++;
        }
        wl_d3d8_set_transform(g_dev, 6, world);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (cfg->up) {
            wl_d3d8_draw_indexed_vertices_up(g_dev, 5, INDICES, IB, VB_FVF, 36);
        } else {
            wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
        }
        if (g_alternate) {
            // (the same draw again, its state the same but for the lights at half their colour, over the first)
            out->alt[f][0] = wl_host_tev_last() != NULL ? wl_host_tev_last()->stage_count : 0u;
            lights(cfg, 0.5f);
            wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
            out->alt[f][1] = wl_host_tev_last() != NULL ? wl_host_tev_last()->stage_count : 0u;
            lights(cfg, 1.0f);
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
        if (f < FRAMES) {
            out->frame[f] = hash(g_frame, sizeof g_frame);
            for (i = 0; i < (uint32_t)W * H; i++) {
                out->lit[f] += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
            }
        }
    }
    if (restore != NULL) {
        memcpy(restore, g_frame, sizeof g_frame);
    }
    g_into = NULL;
    wl_host_gx_direct_hook(NULL, NULL);
    out->stages = wl_host_tev_last() != NULL ? wl_host_tev_last()->stage_count : 0u;
    if (wl_host_tev_last() != NULL) {
        WlTevReport rep;

        (void)wl_tev_validate(wl_host_tev_last(), &rep);
        out->tev_errors = rep.errors;
        out->tev_warnings = rep.warnings;
    }
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    if (vs != NULL) {
        wl_d3d8_delete_vertex_shader(g_dev, vs);
    }
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_ffarrays_old(false);
    wl_d3d8_set_vcolit_old(false);
    wl_d3d8_set_fetchlive_old(false);
    wl_d3d8_set_lightheadroom_old(false);
    wl_d3d8_set_light_clamp(false);
    g_alpha = false;
    g_dark = false;
    g_hot = false;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static Run g_off, g_on;

// the switch's run and the default's give the same frames (exact: to the bit, and the vertices GX took too where no
// texgen matrix of the default's makes their coordinates: a texture transform's or a linear texture's; else each frame's
// lit pixels the same and its bytes within a rounding of the switch's, compared at the last frame)
static enum greatest_test_res same_frames(const Cfg *cfg, bool exact) {
    const bool texgen = cfg->xform || cfg->linear || cfg->two;
    static uint8_t a[W * H * 4], b[W * H * 4];
    uint32_t f, i, worst = 0, differ = 0;

    frames(cfg, true, &g_off, a);
    frames(cfg, false, &g_on, b);
    for (f = 0; f < FRAMES; f++) {
        ASSERT(g_off.lit[f] > 5000u);
        if (exact) {
            ASSERT_EQ_FMT((unsigned long long)g_off.frame[f], (unsigned long long)g_on.frame[f], "%llx");
        } else {
            ASSERT_EQ(g_off.lit[f], g_on.lit[f]);
        }
    }
    if (exact) {
        ASSERT_MEM_EQ(a, b, sizeof a); // (the bytes stored after the frames: the next frame's)
        ASSERT_EQ(g_off.prims, g_on.prims);
        if (!texgen) {
            ASSERT_EQ_FMT((unsigned long long)g_off.took, (unsigned long long)g_on.took, "%llx");
        }
    } else {
        for (i = 0; i < (uint32_t)W * H * 4u; i++) {
            const uint32_t d = a[i] > b[i] ? (uint32_t)(a[i] - b[i]) : (uint32_t)(b[i] - a[i]);

            worst = d > worst ? d : worst;
            differ += d != 0 ? 1u : 0u;
        }
        printf("ffarrays: the texgen's rounding: %u of %u bytes differ, at most by %u\n", (unsigned)differ,
               (unsigned)(W * H * 4u), (unsigned)worst);
        ASSERT(worst <= 16u);
        ASSERT(differ < (uint32_t)W * H / 50u);
    }
    if (g_switch == SW_FFARRAYS) {
        // (the switch: every vertex made and sent)
        ASSERT_EQ(0u, g_off.st.ffa_draws);
        ASSERT_EQ(0u, g_off.st.vbc_draws);
    }
    PASS();
}

// the default's run drew from the arrays from its second frame (the first only seen), from a display list from its
// fourth (recorded at the third), and the stored bytes from arrays made again a frame after
static enum greatest_test_res from_the_arrays(void) {
    ASSERT_EQ(FRAMES - 1u + 0u, g_on.st.ffa_draws); // (the frame after the store: seen changed, as before)
    ASSERT_EQ(FRAMES - 1u, g_on.st.vbc_draws);
    ASSERT_EQ((FRAMES - 1u) * VERTS, g_on.st.ffa_vertices);
    ASSERT_EQ(FRAMES + 1u, g_on.st.ffa_asked);
    ASSERT_EQ(0u, g_on.st.ffa_refused);
    ASSERT_EQ(1u, g_on.st.vbc_changed);
    ASSERT(g_on.st.dl_calls >= FRAMES - 3u);
    PASS();
}

// ... and the way before for a draw whose vertices the arrays cannot give (refused: asked, but not such a draw)
static enum greatest_test_res as_before(bool refused) {
    ASSERT_EQ(0u, g_on.st.ffa_draws);
    ASSERT_EQ(0u, g_on.st.vbc_draws);
    ASSERT_EQ(0u, g_on.st.dl_calls);
    ASSERT_EQ(0u, g_on.st.ffa_asked);
    ASSERT_EQ(refused ? FRAMES + 1u : 0u, g_on.st.ffa_refused);
    PASS();
}

TEST unlit_fvf_and_declaration_from_the_arrays_to_the_bit(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 2; d++) {
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        CHECK_CALL(same_frames(&c, true));
        CHECK_CALL(from_the_arrays());
    }
    PASS();
}

TEST gx_lit_fvf_and_declaration_from_the_arrays_to_the_bit(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 2; d++) {
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.light = 1;
        CHECK_CALL(same_frames(&c, true));
        CHECK_CALL(from_the_arrays());
    }
    PASS();
}

TEST a_texture_transform_or_a_linear_texture_from_the_arrays(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 2; d++) {
        // (a transform alone: GX's texgen matrix from the set, the same products and sums as the processor's)
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.light = d != 0 ? 1u : 0u;
        c.xform = true;
        c.ttf = 2; // COUNT2
        CHECK_CALL(same_frames(&c, true));
        CHECK_CALL(from_the_arrays());
        // (a linear texture alone: its scale the matrix's)
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.linear = true;
        CHECK_CALL(same_frames(&c, true));
        CHECK_CALL(from_the_arrays());
        // (a second stage reading set 0 through its own transform, the first the set as sent)
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.two = true;
        CHECK_CALL(same_frames(&c, true));
        CHECK_CALL(from_the_arrays());
    }
    PASS();
}

TEST a_linear_texture_through_a_transform_within_a_rounding(void) {
    Cfg c;

    memset(&c, 0, sizeof c);
    c.linear = true;
    c.xform = true;
    c.ttf = 2;
    CHECK_CALL(same_frames(&c, false));
    CHECK_CALL(from_the_arrays());
    PASS();
}

TEST what_the_arrays_cannot_give_is_drawn_as_before(void) {
    Cfg c;

    // the processor's lights (a point light; xi crowdlit: GX's now, so with the switch pointlitold, as before)
    memset(&c, 0, sizeof c);
    c.light = 2;
    {
        enum greatest_test_res res;

        wl_d3d8_set_pointlit_old(true);
        res = same_frames(&c, true);
        wl_d3d8_set_pointlit_old(false); // (back before a failure returns: the later cases at the default)
        CHECK_CALL(res);
    }
    CHECK_CALL(as_before(true));
    // a generated coordinate (CAMERASPACEPOSITION through the transform)
    memset(&c, 0, sizeof c);
    c.decl = true;
    c.tci = 0x20000u;
    c.xform = true;
    c.ttf = 2;
    CHECK_CALL(same_frames(&c, true));
    CHECK_CALL(as_before(true));
    // a projected coordinate (COUNT3 | PROJECTED)
    memset(&c, 0, sizeof c);
    c.xform = true;
    c.ttf = 0x103u;
    CHECK_CALL(same_frames(&c, true));
    CHECK_CALL(as_before(true));
    // pre-transformed vertices, and the UP form: not asked
    memset(&c, 0, sizeof c);
    c.rhw = true;
    CHECK_CALL(same_frames(&c, true));
    CHECK_CALL(as_before(false));
    memset(&c, 0, sizeof c);
    c.up = true;
    c.light = 1;
    CHECK_CALL(same_frames(&c, true));
    CHECK_CALL(as_before(false));
    PASS();
}

// vcolit: the processor's lights (the switch d3d8vcolitold) against GX's: every frame drawn alike (lit pixels), the last's
// bytes within `tol` of the processor's and fewer than `most` of them different (printed: the largest difference, how
// many, the mean signed one, GX's minus the processor's); GX lit the draw and it came from the arrays from its second
// frame, the switch's lit by the processor at every frame
static enum greatest_test_res gx_lit_within(const Cfg *cfg, uint32_t tol, uint32_t most, const char *what) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    uint32_t f, i, worst = 0, differ = 0;
    int64_t signed_sum = 0;

    g_switch = SW_VCOLIT;
    frames(cfg, true, &g_off, a);
    frames(cfg, false, &g_on, b);
    g_switch = SW_FFARRAYS;
    for (f = 0; f < FRAMES; f++) {
        ASSERT(g_off.lit[f] > 5000u);
        ASSERT(g_on.lit[f] + 50u >= g_off.lit[f] && g_off.lit[f] + 50u >= g_on.lit[f]);
    }
    for (i = 0; i < (uint32_t)W * H * 4u; i++) {
        const uint32_t d = a[i] > b[i] ? (uint32_t)(a[i] - b[i]) : (uint32_t)(b[i] - a[i]);

        worst = d > worst ? d : worst;
        differ += d != 0 ? 1u : 0u;
        signed_sum += (int64_t)b[i] - (int64_t)a[i];
    }
    printf("vcolit %s: GX's lights against the processor's: %u of %u bytes differ, at most by %u, by %.3f on average\n",
           what, (unsigned)differ, (unsigned)(W * H * 4u), (unsigned)worst, (double)signed_sum / (double)(W * H * 4u));
    ASSERT(worst <= tol);
    ASSERT(differ <= most);
    // (the switch's: lit by the processor, refused at every frame; the default's: GX's, from the arrays)
    ASSERT_EQ(0u, g_off.st.ffa_draws);
    ASSERT_EQ(FRAMES + 1u, g_off.st.ffa_refused_lit);
    CHECK_CALL(from_the_arrays());
    PASS();
}

TEST vcolit_a_vertex_colour_material_gx_lit_within_a_rounding(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 2; d++) {
        // (one directional light, the sum within 1: within GX's rounding of the processor's)
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.light = 1;
        c.vcol = 1;
        CHECK_CALL(gx_lit_within(&c, 6u, (uint32_t)W * H * 4u, d != 0 ? "declaration" : "fvf"));
        // (its alpha the vertex's, blended over the black: ALPHA0 unlit, the vertex's)
        c.alpha = true;
        CHECK_CALL(gx_lit_within(&c, 6u, (uint32_t)W * H * 4u, "the vertex's alpha"));
    }
    // (six directional lights: COLOR0's own, its four extras and one of GX's lights 1..3 shared)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = 1;
    c.lights = 6;
    CHECK_CALL(gx_lit_within(&c, 6u, (uint32_t)W * H * 4u, "six lights"));
    // (six lights of the material's colours: the processor's before, five being GX's most)
    c.vcol = 0;
    CHECK_CALL(gx_lit_within(&c, 6u, (uint32_t)W * H * 4u, "six lights, the material's colours"));
    PASS();
}

// lightheadroom: the processor's lights (the run with the switch `ref`: d3d8lightheadroomold refuses a light past 1,
// d3d8vcolitold a vertex's colour as the material) against GX's: every frame drawn alike (lit pixels), the last's bytes
// compared (printed: how many differ, by at most, GX's brighter and darker most, the mean signed and absolute
// difference, GX's minus the processor's); the reference lit by the processor at every frame; GX lit every draw, at half
// (`half`) or with a light split (`split`), its program made again once at most (the first draw's guess at full), and drew
// from the arrays from its second frame
typedef struct Diff {
    uint32_t worst, brighter, darker, differ;
    double mean, apart;
} Diff;

static Diff g_diff;

static enum greatest_test_res room_lit(const Cfg *cfg, unsigned ref, bool half, bool split, const char *what) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    int64_t signed_sum = 0, abs_sum = 0;
    uint32_t f, i;
    Diff *d = &g_diff;

    memset(d, 0, sizeof *d);
    g_switch = ref;
    frames(cfg, true, &g_off, a);
    frames(cfg, false, &g_on, b);
    g_switch = SW_FFARRAYS;
    for (f = 0; f < FRAMES; f++) {
        ASSERT(g_off.lit[f] > 5000u);
        ASSERT(g_on.lit[f] + 50u >= g_off.lit[f] && g_off.lit[f] + 50u >= g_on.lit[f]);
    }
    for (i = 0; i < (uint32_t)W * H * 4u; i++) {
        const int32_t e = (int32_t)b[i] - (int32_t)a[i];

        d->brighter = e > (int32_t)d->brighter ? (uint32_t)e : d->brighter;
        d->darker = -e > (int32_t)d->darker ? (uint32_t)-e : d->darker;
        d->differ += e != 0 ? 1u : 0u;
        signed_sum += e;
        abs_sum += e < 0 ? -e : e;
    }
    d->worst = d->brighter > d->darker ? d->brighter : d->darker;
    d->mean = (double)signed_sum / (double)(W * H * 4u);
    d->apart = (double)abs_sum / (double)(W * H * 4u);
    printf("lightheadroom %s: GX's lights against the processor's: %u of %u bytes differ, at most by %u (brighter %u, "
           "darker %u), by %.3f on average (%.3f apart); TEV stages %u (%u the processor's)\n",
           what, (unsigned)d->differ, (unsigned)(W * H * 4u), (unsigned)d->worst, (unsigned)d->brighter,
           (unsigned)d->darker, d->mean, d->apart, (unsigned)g_on.stages, (unsigned)g_off.stages);
    ASSERT_EQ(0u, g_off.st.ffa_draws);
    ASSERT_EQ(FRAMES + 1u, g_off.st.ffa_refused_lit);
    ASSERT_EQ(0u, g_off.st.lh_draws);
    ASSERT_EQ(0u, g_on.tev_errors); // (the program with the doubling stage GX's to take, as the reference's)
    ASSERT_EQ(g_off.tev_warnings, g_on.tev_warnings);
    ASSERT_EQ(0u, g_on.st.ffa_refused_lit);
    ASSERT_EQ(half ? FRAMES + 1u : 0u, g_on.st.lh_draws);
    ASSERT_EQ(half ? 1u : 0u, g_on.st.lh_again);
    ASSERT_EQ(split ? FRAMES + 1u : 0u, g_on.st.lh_split);
    CHECK_CALL(from_the_arrays());
    PASS();
}

// lightheadroom: the processor's lights to the bit, with the switch d3d8lightheadroomold and without it (a light past 1
// GX cannot give exactly: refused as before), never at half; `bright`: refused for the vertices' colours alone (asked of
// the arrays, then given up)
static enum greatest_test_res room_refused(const Cfg *cfg, bool bright) {
    g_switch = SW_LIGHTHEADROOM;
    CHECK_CALL(same_frames(cfg, true));
    g_switch = SW_FFARRAYS;
    ASSERT_EQ(0u, g_on.st.ffa_draws);
    ASSERT_EQ(0u, g_on.st.lh_draws);
    ASSERT_EQ(0u, g_on.st.lh_split);
    ASSERT_EQ(0u, g_on.st.lh_again);
    ASSERT_EQ(bright ? FRAMES + 1u : 0u, g_on.st.lh_bright);
    ASSERT_EQ(bright ? 0u : FRAMES + 1u, g_on.st.ffa_refused_lit);
    PASS();
}

TEST vcolit_a_sum_above_one_is_darker_on_gx(void) {
    Cfg c;

    // (approximate: the ambient 0.38 and a light of 1, the sum up to 1.38: GX clamps it to 1 before the vertex's
    // colour multiplies it, Direct3D after the product; where the sum passes 1 GX's is darker, by up to the vertex's
    // colour times the excess. Drawn, GX-lit, from the arrays; the difference printed. lightheadroom: every value GX
    // holds within 1 (B alone past 1), so at full as before, the same frames as with d3d8lightheadroomold to the bit)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = 1;
    c.bright = true;
    CHECK_CALL(room_lit(&c, SW_VCOLIT, false, false, "the sum to 1.38 (approximate, as before)"));
    ASSERT(g_diff.brighter <= 1u);
    ASSERT(g_diff.darker >= 40u && g_diff.darker <= 64u);
    ASSERT(g_diff.mean < -3.5 && g_diff.mean > -5.0);
    ASSERT_EQ(0u, g_on.st.lh_bright);
    g_switch = SW_LIGHTHEADROOM;
    CHECK_CALL(same_frames(&c, true));
    g_switch = SW_FFARRAYS;
    ASSERT_EQ(0u, g_on.st.lh_draws);
    ASSERT_EQ(FRAMES - 1u, g_on.st.ffa_draws);
    PASS();
}

TEST lightheadroom_the_sun_with_the_vertex_colour(void) {
    static const unsigned want[3] = {2, 1, 3}; // (GX's stages at half: the doubling's, SELECTARG's own scale, two and it)
    Cfg c;
    unsigned d, o, r;

    for (d = 0; d < 2; d++) {
        // (the sun at half its colour and a second light, the sum within 1: at full, as before)
        memset(&c, 0, sizeof c);
        c.decl = d != 0;
        c.light = 1;
        c.vcol = 1;
        c.room = 1;
        CHECK_CALL(room_lit(&c, SW_VCOLIT, false, false, d != 0 ? "the sum within 1, declaration" : "the sum within 1"));
        ASSERT(g_diff.worst <= 3u);
        ASSERT_EQ(1u, g_on.stages);
        // (the sun and a second light, the sum between 1 and 2 (B 1.69, 1.32, 1.01), the vertices' colours within 1/2:
        // no vertex's colour past 1, at half; and red's ambient past 1 (A 1.49), the vertices' red at least 0.69: every
        // vertex's red past 1, Direct3D's 1 and GX's doubled colour clamped there, green and blue as before)
        for (r = 0; r < 2; r++) {
            c.room = r == 0 ? 2u : 5u;
            c.dark = r == 0;
            c.hot = r != 0;
            for (o = 0; o < 3; o++) {
                char what[96];

                c.ops = o;
                snprintf(what, sizeof what, "the sun, %s%s, stages %u",
                         r == 0 ? "the sum to 1.69" : "red's ambient 1.49, every vertex's red past 1",
                         d != 0 ? ", declaration" : "", o);
                CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, true, false, what));
                ASSERT(g_diff.worst <= 4u);
                ASSERT(g_diff.apart < 0.35);
                ASSERT(g_diff.mean > -0.35 && g_diff.mean < 0.1);
                ASSERT_EQ(want[o], g_on.stages);
                ASSERT_EQ(want[o] - (o != 1 ? 1u : 0u), g_off.stages);
                ASSERT_EQ(0u, g_on.st.lh_bright);
            }
        }
        c.hot = false;
    }
    // (the vertices' colours to 1: a triangle's on both sides of 1, the half not exact: the processor's, to the bit)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = 1;
    c.room = 2;
    CHECK_CALL(room_refused(&c, true));
    ASSERT_EQ(FRAMES + 1u, g_on.st.ffa_asked);
    ASSERT_EQ(1u, g_on.st.vbc_made); // (made once, given up: not made again within VBC_RETRY_FRAMES)
    ASSERT_EQ(1u, g_on.st.vbc_dropped);
    ASSERT_EQ(0u, g_on.st.vbc_draws);
    // (... with lightclamp: GX's at full, the sun's red clamped to 1 (approximate, darker), from the arrays)
    g_clamp = true;
    CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, false, false, "the sun, the vertices' colours to 1, lightclamp"));
    g_clamp = false;
    ASSERT_EQ(FRAMES + 1u, g_on.st.lh_bright);
    ASSERT(g_diff.brighter <= 1u);
    ASSERT(g_diff.darker >= 20u && g_diff.darker <= 80u);
    ASSERT(g_diff.mean < -1.0);
    // (the vertex's alpha, blended: unlit, the vertex's)
    c.dark = true;
    c.alpha = true;
    CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, true, false, "the sun, the vertex's alpha"));
    ASSERT(g_diff.worst <= 4u);
    ASSERT(g_diff.apart < 0.35);
    PASS();
}

TEST lightheadroom_the_sun_with_the_material_split_or_the_processors(void) {
    Cfg c;

    // (the material's colours and an emissive: the sun's Md Ld (1.08, 0.67, 0.25) as two lights within 1 and the second
    // light, three of COLOR0's eight: GX's sum Direct3D's, to a rounding at every pixel, no stage more)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.emissive = true;
    c.room = 2;
    CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, false, true, "the material's, the sun split"));
    ASSERT(g_diff.worst <= 3u);
    ASSERT(g_diff.apart < 0.15);
    ASSERT_EQ(1u, g_on.stages);
    c.decl = true;
    c.ops = 2;
    CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, false, true, "the material's, the sun split, declaration, stages 2"));
    ASSERT(g_diff.worst <= 3u);
    ASSERT(g_diff.apart < 0.15);
    // (the sun and seven lights: its split does not fit, the processor's as before, to the bit (at half the material's
    // sum passes 1 where the sun's light does: not exact between vertices); with lightclamp GX's at full, the sun's Md Ld
    // red 1.08 clamped to 1 (approximate; here near: where that light passes 1 the sum mostly does, both 1))
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.emissive = true;
    c.room = 4;
    CHECK_CALL(room_refused(&c, false));
    g_clamp = true;
    CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, false, false, "the material's, eight lights, lightclamp"));
    g_clamp = false;
    ASSERT(g_diff.worst <= 4u);
    ASSERT(g_diff.apart < 0.15);
    PASS();
}

TEST lightheadroom_kept_programs_at_half_and_at_full_apart(void) {
    Cfg c;
    uint32_t f;

    // (each frame the sun's draw (at half) and the same draw, every state the same but the lights at half their colour
    // (the sum within 1: at full), over it: the program kept for each found for it, not the other's (its key's
    // D3D8_KEY_HALF, the last draw's not taken again), each flip one lookup more; the picture the second's)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = 1;
    c.room = 2;
    c.dark = true;
    g_alternate = true;
    g_switch = SW_LIGHTHEADROOM;
    frames(&c, false, &g_on, NULL);
    g_switch = SW_FFARRAYS;
    g_alternate = false;
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ(2u, g_on.alt[f][0]);
        ASSERT_EQ(1u, g_on.alt[f][1]);
    }
    ASSERT_EQ(FRAMES, g_on.st.lh_draws);
    ASSERT_EQ(2u * FRAMES, g_on.st.lh_again);
    ASSERT_EQ(2u, g_on.st.state_made); // (one program at half, one at full, each found again after)
    ASSERT_EQ(4u * FRAMES - 2u, g_on.st.state_found);
    PASS();
}

TEST lightheadroom_a_sum_past_two_is_the_processors(void) {
    Cfg c;
    unsigned v;

    // (the sun and a second light of 0.9, the ambient 0.25: the sum to 2.35 with the vertex's colour, the processor's as
    // with the switch, to the bit; with the material's colours split (four lights), GX's)
    for (v = 0; v < 2; v++) {
        memset(&c, 0, sizeof c);
        c.light = 1;
        c.vcol = v != 0 ? 0u : 1u;
        c.room = 3;
        if (v == 0) {
            g_switch = SW_LIGHTHEADROOM;
            CHECK_CALL(same_frames(&c, true));
            g_switch = SW_FFARRAYS;
            CHECK_CALL(as_before(true));
            ASSERT_EQ(FRAMES + 1u, g_on.st.ffa_refused_lit);
            ASSERT_EQ(0u, g_on.st.lh_draws);
        } else {
            CHECK_CALL(room_lit(&c, SW_LIGHTHEADROOM, false, true, "the material's, the sum to 2.35 split"));
            ASSERT(g_diff.worst <= 3u);
        }
    }
    PASS();
}

TEST vcolit_the_processor_lights_what_gx_cannot(void) {
    static const unsigned kinds[3] = {2, 3, 4};
    Cfg c;
    unsigned k;

    // (an emissive of the vertex's colour, the ambient the material's while the diffuse is the vertex's, the material's
    // emissive not zero: lit by the processor with the switch and without, to the bit)
    for (k = 0; k < 3; k++) {
        memset(&c, 0, sizeof c);
        c.light = 1;
        c.vcol = kinds[k];
        g_switch = SW_VCOLIT;
        CHECK_CALL(same_frames(&c, true));
        g_switch = SW_FFARRAYS;
        CHECK_CALL(as_before(true));
        ASSERT_EQ(FRAMES + 1u, g_on.st.ffa_refused_lit);
    }
    PASS();
}

// fetchlive: each configuration's frames with every register the fixed function may read fetched (the switch
// d3d8fetchliveold) and with those its state reads alone, to the bit, the vertices GX took too where the switch's and
// the default's made the same (no structures' normal or colour 1 left as fetched: every configuration's but the lit)
TEST fetchlive_every_configuration_to_the_bit(void) {
    static const Cfg cfgs[] = {
        {false, 0, false, false, 0, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {true, 0, false, false, 0, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 1, false, false, 0, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {true, 1, false, true, 2, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 2, false, false, 0, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 0, true, true, 2, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {true, 0, false, false, 0, 0, true, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {true, 0, false, true, 2, 0x20000u, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 0, false, true, 0x103u, 0, false, false, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 0, false, false, 0, 0, false, true, false, 0, 0, false, false, 0, false, false, 0, false},
        {false, 1, false, false, 0, 0, false, false, true, 0, 0, false, false, 0, false, false, 0, false},
        {false, 1, false, false, 0, 0, false, false, false, 1, 0, false, true, 0, false, false, 0, false},
        {true, 1, false, false, 0, 0, false, false, false, 1, 6, false, false, 0, false, false, 0, false},
        {false, 1, false, false, 0, 0, false, false, false, 2, 0, false, false, 0, false, false, 0, false},
    };
    unsigned k;

    g_switch = SW_FETCHLIVE;
    for (k = 0; k < sizeof cfgs / sizeof cfgs[0]; k++) {
        static uint8_t a[W * H * 4], b[W * H * 4];
        uint32_t f;

        frames(&cfgs[k], true, &g_off, a);
        frames(&cfgs[k], false, &g_on, b);
        for (f = 0; f < FRAMES; f++) {
            ASSERT(g_off.lit[f] > 5000u);
            ASSERT_EQ_FMT((unsigned long long)g_off.frame[f], (unsigned long long)g_on.frame[f], "%llx");
        }
        ASSERT_MEM_EQ(a, b, sizeof a);
        ASSERT_EQ(g_off.prims, g_on.prims);
        ASSERT_EQ(g_off.st.ffa_draws, g_on.st.ffa_draws);
    }
    g_switch = SW_FFARRAYS;
    PASS();
}

// ---- xi (2026-11-23, wii/xiwl README "Local changes"): scratch2 and arrayskeep, the arena's view ------------------
// A static buffer of XG_N vertices (XYZ | DIFFUSE | TEX1, unlit) drawn once a frame, its fixed-function draw from the arrays
// from its third frame, through a device with an arena of its own (the textures', the arrays' region from its top).
// scratch2: once the arrays serve it (and the scratch of its first frames was given back at a present), the draw takes
// no scratch: the arena as it was before the draw (d3d8scratchold: 2046 vertices' inputs and vertices taken again).
// arrayskeep: a flood of textures (two of 512 KB a frame, of four, the arena short of the room for both) does not give
// the serving arrays' region back (the ask for room fails instead), and every frame stays drawn from the arrays;
// d3d8arrayskeepold (wl_d3d8_set_arrays_keep(0)): the region given back, the arrays no longer serve.
enum { XG_BASE = 0x100000u, XG_BYTES = 0x240000u, XG_VB = XG_BASE, XG_N = 2046u, XG_TEX = XG_BASE + 0x40000u };
enum { XG_TW = 512, XG_TH = 256, XG_TEXB = XG_TW * XG_TH * 4, XG_WARM = 130 };
enum { XG_KEEP_REFUSALS = 16, XG_KEEP_RUN = 2 }; // (device/d3d8_internal.h's D3D8_KEEP_REFUSALS, D3D8_KEEP_REFUSE_RUN)

static uint8_t *g_xg;
static uint32_t g_xg_n = XG_N; // (the draw's vertices)

static void *xg_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < XG_BASE || va - XG_BASE > XG_BYTES || bytes > XG_BYTES - (va - XG_BASE)) {
        return NULL;
    }
    return g_xg + (va - XG_BASE);
}

static uint32_t xg_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return 1u;
}

static bool xg_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != 1u;
}

static void xg_putf(uint32_t va, float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    wl_wr_le32(g_xg + (va - XG_BASE), u);
}

// a device with an arena of `arena_bytes`, the buffer, its state
static WlD3d8Device *xg_device(uint8_t **arena, uint32_t arena_bytes) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float proj[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    static const float world[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 4.5f, 1};
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8Device *dev = NULL;
    uint32_t i;

    g_xg = calloc(1, XG_BYTES);
    *arena = aligned_alloc(32, arena_bytes);
    for (i = 0; i < XG_N; i++) {
        const uint32_t va = XG_VB + 24u * i, t = i / 3u, k = i % 3u;
        const float x = -2.0f + 4.0f * (float)(t % 31u) / 31.0f, y = -1.5f + 3.0f * (float)(t / 31u) / 22.0f;

        xg_putf(va, x + (k == 1u ? 0.1f : 0.0f));
        xg_putf(va + 4, y + (k == 2u ? 0.1f : 0.0f));
        xg_putf(va + 8, 0.25f * (float)k);
        wl_wr_le32(g_xg + (va + 12 - XG_BASE), 0xFF000000u | (i * 0x9E3779u & 0xFFFFFFu));
        xg_putf(va + 16, k == 1u ? 1.0f : 0.0f);
        xg_putf(va + 20, k == 2u ? 1.0f : 0.0f);
    }
    for (i = 0; i < 4u * (uint32_t)XG_TEXB; i += 4u) {
        wl_wr_le32(g_xg + (XG_TEX - XG_BASE) + i, 0xFF000000u | (i * 0x2F1B57u & 0xFFFFFFu));
    }
    wl_gx_init();
    wl_host_gx_direct_reset();
    memset(&dc, 0, sizeof dc);
    dc.width = W;
    dc.height = H;
    dc.mem.ptr = xg_ptr;
    dc.mem.watch = xg_watch;
    dc.mem.written = xg_written;
    dc.arena = *arena;
    dc.arena_bytes = arena_bytes;
    if (wl_d3d8_create(&dc, &dev) != WL_OK) {
        return NULL;
    }
    wl_d3d8_set_vbcache(dev, 256u);
    wl_d3d8_set_viewport(dev, &vp);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 2);   // SELECTARG1
    wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1, 0); // DIFFUSE
    wl_d3d8_set_transform(dev, 0, ident);
    wl_d3d8_set_transform(dev, 1, proj);
    wl_d3d8_set_transform(dev, 6, world);
    wl_d3d8_set_fvf(dev, FVF_XYZ | FVF_DIFFUSE | FVF_TEX1);
    wl_d3d8_set_stream_source(dev, 0, XG_VB, 24);
    return dev;
}

static void xg_done(WlD3d8Device *dev, uint8_t *arena) {
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(arena);
    free(g_xg);
    g_xg = NULL;
}

// stage s bound to the flood's texture k (of four; 4 + k: a 4 x 4 one, the same stages), or none
static void xg_bind(WlD3d8Device *dev, uint32_t s, int k) {
    WlD3d8Image im;

    if (k < 0) {
        wl_d3d8_set_texture(dev, s, NULL);
        return;
    }
    memset(&im, 0, sizeof im);
    im.key = 0x7000u + (uint32_t)k;
    im.data_va = XG_TEX + (uint32_t)(k & 3) * (uint32_t)XG_TEXB;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | (k >= 4 ? 2u << 20 | 2u << 24 : 9u << 20 | 8u << 24); // (swizzled
                                                                                                          // A8R8G8B8)
    wl_d3d8_set_texture(dev, s, &im);
    wl_d3d8_set_texture_stage_state(dev, s, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
    wl_d3d8_set_texture_stage_state(dev, s, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
    wl_d3d8_set_texture_stage_state(dev, s, WL_D3D8_TSS_COLORARG2, s == 0 ? 0u : 1u);
    wl_d3d8_set_texture_stage_state(dev, s, WL_D3D8_TSS_TEXCOORDINDEX, 0); // (the one set both)
}

static void xg_draw(WlD3d8Device *dev) {
    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_draw_vertices(dev, 5, 0, g_xg_n);
}

// the arena's bytes given out after XG_WARM frames of the buffer alone (the arrays serving, the first frames' scratch
// given back), with the switches as they are
static uint32_t xg_warm(WlD3d8Device *dev) {
    WlD3d8MemoryStats ms;
    uint32_t f;

    for (f = 0; f < XG_WARM; f++) {
        xg_draw(dev);
        wl_d3d8_present(dev);
    }
    wl_d3d8_memory_stats(dev, &ms);
    return ms.used;
}

TEST scratch2_an_array_served_draw_takes_no_scratch(void) {
    for (int old = 0; old < 2; old++) {
        uint8_t *arena = NULL;
        WlD3d8Device *dev;
        WlD3d8MemoryStats m0, m1;
        WlD3d8DrawStats d0, d1;

        wl_d3d8_set_scratch_old(old != 0);
        dev = xg_device(&arena, 8u << 20);
        ASSERT(dev != NULL);
        (void)xg_warm(dev);
        for (int f = 0; f < 5; f++) {
            wl_d3d8_memory_stats(dev, &m0);
            wl_d3d8_draw_stats(dev, &d0);
            xg_draw(dev);
            wl_d3d8_memory_stats(dev, &m1); // (before the present: what the draw took)
            wl_d3d8_draw_stats(dev, &d1);
            wl_d3d8_present(dev);
            ASSERT_EQ(d0.ffa_draws + 1u, d1.ffa_draws); // (from the arrays)
            if (!old) {
                ASSERT_EQ(m0.used, m1.used);
                ASSERT_EQ(m0.pieces, m1.pieces);
                ASSERT_EQ(d0.scratch_deferred + 1u, d1.scratch_deferred);
            } else {
                ASSERT(m1.used >= m0.used + XG_N * 256u); // (the inputs' scratch taken before the arrays were asked)
            }
        }
        printf("scratch2 %s: arena %u KB given out, a served draw takes %d KB\n", old ? "old" : "on",
               (unsigned)(m0.used >> 10), (int)(m1.used >> 10) - (int)(m0.used >> 10));
        xg_done(dev, arena);
    }
    wl_d3d8_set_scratch_old(false);
    PASS();
}

// scratch2's keep at a present: a peak (one frame's draws of XG_N vertices fetched: about 620 KB of scratch) kept while
// the frames need it, then given back once the draws of the last D3D8_SCRATCH_IDLE_FRAMES frames need far less (300
// vertices: 75 KB), not kept for as long as any large draw comes; the other buffers given back at each present as before
TEST scratch2_a_peak_is_given_back_once_the_frames_no_longer_need_it(void) {
    uint8_t *arena = NULL;
    WlD3d8Device *dev;
    WlD3d8MemoryStats m1, m2;
    WlD3d8DrawStats d;
    uint32_t f;

    wl_d3d8_set_scratch_old(false);
    wl_d3d8_set_vbcdyn_old(true); // (xi vbcdyn: the two frames fetched as before, not from the frame's arrays)
    dev = xg_device(&arena, 8u << 20);
    ASSERT(dev != NULL);
    g_xg_n = XG_N;
    for (f = 0; f < 2u; f++) { // (its first two frames fetched: the arrays made at the third)
        xg_draw(dev);
        wl_d3d8_present(dev);
    }
    wl_d3d8_set_vbcdyn_old(false);
    wl_d3d8_memory_stats(dev, &m1);
    wl_d3d8_draw_stats(dev, &d);
    ASSERT_EQ(2u, d.scratch_kept); // (kept at both presents: the frames needed it)
    g_xg_n = 300u;
    for (f = 0; f < 130u; f++) {
        xg_draw(dev);
        wl_d3d8_present(dev);
    }
    wl_d3d8_memory_stats(dev, &m2);
    wl_d3d8_draw_stats(dev, &d);
    printf("scratch2: %u KB given out after the peak, %u KB 130 frames later; kept at %u presents\n",
           (unsigned)(m1.used >> 10), (unsigned)(m2.used >> 10), (unsigned)d.scratch_kept);
    ASSERT(m2.used + (512u << 10) <= m1.used); // (the inputs' 512 KB given back)
    ASSERT(d.scratch_kept < 2u + 120u);
    g_xg_n = XG_N;
    xg_done(dev, arena);
    PASS();
}

// One run: the device with an arena of room for the arrays' region and two of the flood's textures and `slack_kb` more
// (negative: less), warmed with small textures, then 60 frames. burst: textures 0 and 1 every frame, and at frames 20
// and 21 texture 2 on a third stage too (the three do not fit beside the region, two do: a shortage of two frames);
// else (a flood) the four in turn, one new a frame (two never fit beside the region: a shortage that lasts).
// r: the frames from the arrays, those drawn (no draw's scratch failed), the asks for room that failed (the draws' and
// the textures' "guest memory"), the textures made, the region given back, refused, given back by the keep's bound
typedef struct XgRun {
    uint32_t served, fails, drawn, made, given, kept, ended;
} XgRun;

static int xg_run(uint32_t used, int32_t slack_kb, bool burst, XgRun *r) {
    const uint32_t bytes = (uint32_t)((int32_t)(used + 2u * (uint32_t)XG_TEXB) + slack_kb * 1024 + 31) & ~31u;
    uint8_t *arena = NULL;
    WlD3d8Device *dev = xg_device(&arena, bytes);
    WlD3d8DrawStats d0, d1;
    WlD3d8Stats s0, s1;
    uint32_t f;

    if (dev == NULL) {
        return -1;
    }
    memset(r, 0, sizeof *r);
    xg_bind(dev, 0, 4);
    xg_bind(dev, 1, 5);
    (void)xg_warm(dev);
    wl_d3d8_draw_stats(dev, &d0);
    wl_d3d8_stats(dev, &s0);
    if (d0.vbc_region_given != 0) {
        return -2;
    }
    for (f = 0; f < 60u; f++) {
        WlD3d8DrawStats a, b;
        WlD3d8Stats sa, sb;
        uint32_t asked;

        xg_bind(dev, 0, burst ? 0 : (int)(f % 4u));
        xg_bind(dev, 1, burst ? 1 : (int)((f + 1u) % 4u));
        xg_bind(dev, 2, burst && (f == 20u || f == 21u) ? 2 : -1);
        asked = burst && (f == 20u || f == 21u) ? 3u : 2u;
        wl_d3d8_draw_stats(dev, &a);
        wl_d3d8_stats(dev, &sa);
        xg_draw(dev);
        wl_d3d8_draw_stats(dev, &b);
        wl_d3d8_stats(dev, &sb);
        r->served += b.ffa_draws - a.ffa_draws;
        // (drawn: from the arrays, or with no more "guest memory" than the textures of the draw not made: none of its
        // scratch's)
        r->drawn += b.ffa_draws != a.ffa_draws || sb.unsupported_memory - sa.unsupported_memory <= asked ? 1u : 0u;
        wl_d3d8_present(dev);
    }
    wl_d3d8_draw_stats(dev, &d1);
    wl_d3d8_stats(dev, &s1);
    r->fails = s1.unsupported_memory - s0.unsupported_memory;
    r->made = d1.textures_made - d0.textures_made;
    r->given = d1.vbc_region_given;
    r->kept = d1.vbc_region_kept - d0.vbc_region_kept;
    r->ended = d1.vbc_keep_ended - d0.vbc_keep_ended;
    for (f = 0; f < 3u; f++) {
        xg_bind(dev, f, -1);
    }
    xg_done(dev, arena);
    return 0;
}

TEST arrayskeep_a_texture_flood_leaves_the_serving_arrays(void) {
    uint8_t *arena = NULL;
    WlD3d8Device *dev;
    uint32_t used;
    static const char *const names[] = {"on, a burst", "old, a burst", "on, a flood", "old, a flood"};

    g_xg_n = 300u; // (a draw whose scratch fits once the region is given back: the old way draws too, fetched)
    dev = xg_device(&arena, 8u << 20);
    ASSERT(dev != NULL);
    xg_bind(dev, 0, 4); // (the warm frames' stages the flood's, their textures small: the arrays made for the flood's draw)
    xg_bind(dev, 1, 5);
    used = xg_warm(dev); // (the arena's needs before the flood: the arrays' region, the targets, the park, two textures)
    xg_done(dev, arena);
    for (int k = 0; k < 4; k++) {
        const bool burst = k < 2, old = (k & 1) != 0;
        XgRun r;

        wl_d3d8_set_arrays_keep(old ? 0u : 30u);
        ASSERT_EQ(0, xg_run(used, burst ? 300 : -64, burst, &r));
        printf("arrayskeep %s: %u of 60 frames from the arrays, %u drawn; asks for room failed %u, textures made %u; "
               "region given back %u, kept %u, given back by the bound %u\n",
               names[k], (unsigned)r.served, (unsigned)r.drawn, (unsigned)r.fails, (unsigned)r.made, (unsigned)r.given,
               (unsigned)r.kept, (unsigned)r.ended);
        ASSERT_EQ(60u, r.drawn); // (every way: the draw drawn every frame, its scratch never refused)
        if (k == 0) {
            // a shortage of two frames: the region kept, the arrays serving every frame; the third texture missing
            // those two frames alone (each failed ask the keep's)
            ASSERT_EQ(0u, r.given);
            ASSERT_EQ(0u, r.ended);
            ASSERT_EQ(60u, r.served);
            ASSERT(r.kept > 0u && r.kept <= (uint32_t)XG_KEEP_RUN);
            ASSERT(r.fails <= r.kept);
        } else if (k == 1) {
            // the old way: the region given back for it, the arrays gone a while after
            ASSERT_EQ(1u, r.given);
            ASSERT(r.served < 60u);
            ASSERT_EQ(0u, r.fails);
        } else if (k == 2) {
            // a shortage that lasts: refused only XG_KEEP_RUN frames running, then given back as the old way does
            ASSERT_EQ(1u, r.ended);
            ASSERT(r.given > 0u);
            ASSERT(r.fails <= (uint32_t)XG_KEEP_RUN);
        } else {
            ASSERT(r.given > 0u);
            ASSERT(r.served < 30u);
            ASSERT_EQ(0u, r.fails);
        }
    }
    wl_d3d8_set_arrays_keep(30u);
    g_xg_n = XG_N;
    PASS();
}

SUITE(d3d8_ffarrays) {
    RUN_TEST(unlit_fvf_and_declaration_from_the_arrays_to_the_bit);
    RUN_TEST(gx_lit_fvf_and_declaration_from_the_arrays_to_the_bit);
    RUN_TEST(a_texture_transform_or_a_linear_texture_from_the_arrays);
    RUN_TEST(a_linear_texture_through_a_transform_within_a_rounding);
    RUN_TEST(what_the_arrays_cannot_give_is_drawn_as_before);
    RUN_TEST(vcolit_a_vertex_colour_material_gx_lit_within_a_rounding);
    RUN_TEST(vcolit_a_sum_above_one_is_darker_on_gx);
    RUN_TEST(vcolit_the_processor_lights_what_gx_cannot);
    RUN_TEST(fetchlive_every_configuration_to_the_bit);
    RUN_TEST(lightheadroom_the_sun_with_the_vertex_colour);
    RUN_TEST(lightheadroom_the_sun_with_the_material_split_or_the_processors);
    RUN_TEST(lightheadroom_kept_programs_at_half_and_at_full_apart);
    RUN_TEST(lightheadroom_a_sum_past_two_is_the_processors);
    RUN_TEST(scratch2_an_array_served_draw_takes_no_scratch);
    RUN_TEST(scratch2_a_peak_is_given_back_once_the_frames_no_longer_need_it);
    RUN_TEST(arrayskeep_a_texture_flood_leaves_the_serving_arrays);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_ffarrays);
    GREATEST_MAIN_END();
}
