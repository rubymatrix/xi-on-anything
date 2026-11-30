// SPDX-License-Identifier: MIT
// dynarrays: a fixed-function draw GX's transform unit takes whose vertex buffer is written at every frame (the write
// watch finds it so: its arrays given up, vbcache.c) drawn from arrays made for the frame (vbcache.c
// d3d8_vbcache_dynamic: its registers converted into a piece of a ring GX reads) at its indices, the indices' display
// list called from the third such frame (dlist.c: they do not change), gives the frames of every vertex fetched, made
// and sent (the switch d3d8dynarraysold: wl_d3d8_set_dynarrays_old) to the bit, and the vertices GX took too. A
// synthetic bumped grid whose positions and normals move at every frame, in a declaration of two streams (v0 and the
// normal FLOAT3 in stream 0, written at every frame; a D3DCOLOR and a FLOAT2 set in stream 1, not) and in an FVF of
// XYZ | NORMAL | DIFFUSE | TEX1 (written at every frame), its indices not, textured, unlit and lit by a directional light
// (GX's lights: the material's colours, or the vertex's colour as the material); the arrays made from the guest's bytes
// (FLOAT3, FLOAT2, D3DCOLOR elements) or, with a SHORT2 set, from the fetch. Drawn as before (none of the frame's
// arrays): a point light (the processor's), a generated coordinate, the UP form, the vertex's colour lit by the sun
// where GX's lights at half are not exact for its colours (lightheadroom: the processor's), a draw larger than a piece of
// the ring, and a buffer drawn unchanged (ffarrays' arrays, made once). The vertex's colour lit by the sun with colours
// within 1/2 (xi-on-anything's characters) GX's at half from the frame's arrays, chosen from the colours' range (the
// guest's bytes, or the fetch). The ring itself: many buffers a frame, its pieces taken in turn and wrapping, GX's
// vertex cache by the FIFO checker's model; GX stalled (no frame retired: the ring's pieces held, the draws made as
// before) and GX a frame behind (the console's overlap). dyncache: every scene drawn a third time with the arrays made a
// column at a time (the switch d3d8dyncacheold: wl_d3d8_set_dyncache_old), its frames and the vertices GX took those of
// the default (one pass, each line zeroed first) to the bit; a grid of an odd count whose blocks pass the data cache's
// 32 KB, unlit, GX-lit and by the sun. dyncolour (device.h wl_d3d8_set_dyn_*): the colours, the normal and the
// coordinate sets as columns (every mask), the rows padded to whole lines, no vertex-cache invalidate of dyn_room's and
// no display list give the default's frames and vertices to the bit; the probes mark colour 0 (green or blue alone by
// the GX frame: in the arrays, the material register or the word sent) or the normal ((0, +-1, 0)) of every vertex and
// nothing else. dynclass (device.h wl_d3d8_set_dyn_class): each mask and the rotation give the default's frames and
// vertices to the bit, a frame drawing from its arrays its classes' draws alone, in every scene and in a frame of both
// (each buffer drawn lit then unlit); dyndlog logs every such draw of its frames. Drawn by wl/gxsoft.
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 320, H = 240, FRAMES = 6, FRAMES_MAX = 32, BUFS_MAX = 16 };
enum {
    VB_PN = BASE + 0x1000u,    // the declaration's stream 0: v0, the normal (24 bytes a vertex)
    VB_REST = BASE + 0x40000u, // its stream 1: a D3DCOLOR, (u, v) FLOAT2 or SHORT2 (12 or 8)
    VB_FVF = BASE + 0x60000u,  // XYZ | NORMAL | DIFFUSE | TEX1 (36)
    VB_MANY = BASE + 0x64000u, // (g_bufs past 1) the declaration's stream 0 of each buffer, one after another
    IB = BASE + 0xC0000u,
    TEX = BASE + 0xF0000u // a 4 x 4 swizzled A8R8G8B8 checker
};
enum { FVF_XYZ = 0x002, FVF_NORMAL = 0x010, FVF_DIFFUSE = 0x040, FVF_TEX1 = 0x100 };

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4];
static uint32_t g_gen; // the stores into the moving buffers the watch has seen
static WlD3d8Device *g_dev;
static uint32_t g_cols = 24, g_rows = 18; // the grid
static bool g_short; // stream 1's set a SHORT2 (made from the fetch)
static bool g_nodiffuse; // (dyncolour) the declaration's D3DCOLOR skipped: colour 0 the current value's, sent
// the frames drawn, the buffers drawn a frame (past 1: each its own stream 0 at VB_MANY, the declaration), GX stalled
// from this frame on (none: UINT32_MAX), and GX a frame behind (each frame's end not retired until the next one's)
static uint32_t g_frames = FRAMES, g_bufs = 1, g_stall_from = UINT32_MAX;
static bool g_lag;
static bool g_columns; // (dyncache: the frame's arrays made a column at a time, d3d8dyncacheold)
// dyncolour's switches for a run (device.h wl_d3d8_set_dyn_*), and the frame being drawn
static unsigned g_dyn_cols;
static bool g_dyn_probe, g_dyn_nprobe, g_dyn_noinval, g_dyn_nolist;
static uint32_t g_at_frame;
// dynarms' arms and log for a run (device.h wl_d3d8_set_dyn_arms, wl_d3d8_set_dyn_log)
static unsigned g_dyn_arms;
static bool g_dyn_log;
static uint32_t g_log_lines; // (the "dyn" lines the log's sink took: log_take)
// dynclass's classes and focused log for a run (device.h wl_d3d8_set_dyn_class, wl_d3d8_set_dyn_dlog); g_twice: each
// buffer drawn twice in a row a frame (g_bufs past 1), lit (the scene's lighting) then unlit, a mesh's two passes
static unsigned g_dyn_class = WL_D3D8_DYN_CLASS_DEFAULT;
static uint32_t g_dyn_dlog;
static bool g_twice;
// (dyndlog: the texture bound at stages 1..3 too, the longest records; the frame index whose present the log is turned
// off just before, as a step at a logged frame: UINT32_MAX none)
static bool g_stages4;
static uint32_t g_dlog_off_at = UINT32_MAX;
// dynlit (device.h): the GX-lit draws of the frame's arrays read by GX by index as before (dynlitold), their normal
// alone sent at each vertex (dynlitnrm); neither: their words gathered and sent at each vertex (the default)
static bool g_dynlit_old, g_dynlit_nrm;
static bool g_last_lit; // (the last run's scene GX-lit: frames())
// (xi vbcroom) vbcdyn: every asked draw the buffer's arrays do not give from the frame's arrays (the first frame's
// too); off (the suite's own cases, which count dynarrays' draws from the second frame): d3d8vbcdynold. dyntrans: off
// (g_dyntrans_old) the gathered blocks kept in the ring as before
static bool g_vbcdyn, g_dyntrans_old;

static uint32_t verts(void) {
    return g_cols * g_rows;
}

static uint32_t indices(void) {
    return (g_cols - 1u) * (g_rows - 1u) * 6u;
}

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_gen + 1u;
}

// (the moving buffers, stream 0 and the FVF's, written at every frame; the rest never)
static bool arena_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    const uint64_t end = (uint64_t)va + bytes;
    const bool moving = (va < VB_PN + 24u * verts() && end > VB_PN) || (va < VB_FVF + 36u * verts() && end > VB_FVF) ||
                        (va < VB_MANY + 24u * verts() * BUFS_MAX && end > VB_MANY);

    (void)ctx;
    return moving && stamp != g_gen + 1u;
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
    bool fvf;       // the FVF (else the declaration of two streams)
    unsigned light; // 0 unlit, 1 a directional light (GX's), 2 a point light (the processor's)
    bool vcol;      // (light 1) the vertex's colour the material's diffuse and ambient
    bool sun;       // (vcol) a light past 1 (xi-on-anything's sun), the vertices' colours within 1/2: GX's at half
    bool bright;    // (sun) the vertices' colours to 1: GX's at half not exact for them (the processor's)
    bool generated; // stage 0's coordinate generated (CAMERASPACEPOSITION)
    bool up;        // the UP form (the FVF's vertices and the indices the caller's)
    bool still;     // nothing written between frames (ffarrays' arrays, made once)
} Cfg;

// the grid at frame f: a bump z = 0.4 sin(1.3 x + 0.3 f) cos(1.1 y) over x -2..2, y -1.5..1.5, its normal toward the
// eye (-z); colours every vertex's own, (u, v) 0..3 and 0..2
static void grid(const Cfg *cfg, uint32_t f, bool rest) {
    const float ph = 0.3f * (float)f;
    uint32_t r, c;

    for (r = 0; r < g_rows; r++) {
        for (c = 0; c < g_cols; c++) {
            const uint32_t i = r * g_cols + c, pn = VB_PN + 24u * i, fvf = VB_FVF + 36u * i;
            const uint32_t st = VB_REST + (g_short ? 8u : 12u) * i;
            const float x = -2.0f + 4.0f * (float)c / (float)(g_cols - 1u);
            const float y = -1.5f + 3.0f * (float)r / (float)(g_rows - 1u);
            const float z = 0.4f * sinf(1.3f * x + ph) * cosf(1.1f * y);
            const float zx = 0.52f * cosf(1.3f * x + ph) * cosf(1.1f * y), zy = -0.44f * sinf(1.3f * x + ph) * sinf(1.1f * y);
            const float l = sqrtf(zx * zx + zy * zy + 1.0f);
            const float n[3] = {zx / l, zy / l, -1.0f / l};
            const float u = 3.0f * (float)c / (float)(g_cols - 1u), v = 2.0f * (float)r / (float)(g_rows - 1u);
            const uint32_t h = i * 0x9E3779u;
            // (the alpha every vertex's own where the colour is sent; GX-lit by the material's colours, colour 0 not
            // sent, the register's: as the vertices' own, 1, the structures' colour then the same)
            const uint32_t alpha = cfg->light == 1 && !cfg->vcol ? 0xFF000000u : i * 0x01030507u & 0xFF000000u;
            const uint32_t color = cfg->sun && !cfg->bright ? 0xFF000000u | 0x202020u | (h & 0x005F5F5Fu)
                                                            : alpha | 0x00404040u | (h & 0x00BFBFBFu);
            uint32_t b;

            putf(pn, x), putf(pn + 4, y), putf(pn + 8, z);
            putf(pn + 12, n[0]), putf(pn + 16, n[1]), putf(pn + 20, n[2]);
            for (b = 0; g_bufs > 1u && b < g_bufs; b++) {
                // (buffer b: its own bump, a quarter of the grid along x and moved back a little)
                const uint32_t q = VB_MANY + 24u * (b * verts() + i);
                const float zb = 0.4f * sinf(1.3f * x + ph + 0.7f * (float)b) * cosf(1.1f * y) + 0.15f * (float)b;

                putf(q, 0.25f * x - 1.5f + 0.2f * (float)b), putf(q + 4, y), putf(q + 8, zb);
                putf(q + 12, n[0]), putf(q + 16, n[1]), putf(q + 20, n[2]);
            }
            putf(fvf, x), putf(fvf + 4, y), putf(fvf + 8, z);
            putf(fvf + 12, n[0]), putf(fvf + 16, n[1]), putf(fvf + 20, n[2]);
            wl_wr_le32(g_arena + (fvf + 24 - BASE), color);
            putf(fvf + 28, u), putf(fvf + 32, v);
            if (rest) {
                wl_wr_le32(g_arena + (st - BASE), color);
                if (g_short) {
                    wl_wr_le16(g_arena + (st + 4 - BASE), (uint16_t)(c % 4u));
                    wl_wr_le16(g_arena + (st + 6 - BASE), (uint16_t)(r % 3u));
                } else {
                    putf(st + 4, u), putf(st + 8, v);
                }
            }
        }
    }
    if (rest) {
        uint32_t k = 0;

        for (r = 0; r + 1u < g_rows; r++) {
            for (c = 0; c + 1u < g_cols; c++) {
                const uint16_t a = (uint16_t)(r * g_cols + c), b = (uint16_t)(a + 1u), d = (uint16_t)(a + g_cols);
                const uint16_t e = (uint16_t)(d + 1u), tri[6] = {a, b, d, b, e, d};

                for (unsigned j = 0; j < 6; j++, k++) {
                    wl_wr_le16(g_arena + (IB - BASE) + 2u * k, tri[j]);
                }
            }
        }
    }
}

static void lights(const Cfg *cfg) {
    WlD3d8Material mat;
    WlD3d8Light l;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.3f;
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, cfg->vcol ? 1u : 0u);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);  // COLOR1
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1);  // COLOR1
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 0); // MATERIAL (zero)
    memset(&l, 0, sizeof l);
    l.type = cfg->light == 1 ? 3u : 1u; // (directional; a point light: the processor's)
    l.diffuse[0] = cfg->sun ? 1.2f : 0.75f;
    l.diffuse[1] = cfg->sun ? 0.835f : 0.75f;
    l.diffuse[2] = cfg->sun ? 0.424f : 0.75f;
    l.direction[0] = 0.3f, l.direction[1] = -0.2f, l.direction[2] = 0.93f;
    l.position[0] = 1.0f, l.position[1] = 1.0f, l.position[2] = -2.0f;
    l.range = 100.0f;
    l.attenuation0 = 1.0f;
    wl_d3d8_set_light(g_dev, 0, &l);
    wl_d3d8_light_enable(g_dev, 0, 1);
}

// a run's frames as hashes, the pixels lit in each, the vertices GX took, the statistics (and the draws from the
// frame's arrays and those that found no room in the ring after each frame)
typedef struct Run {
    uint64_t frame[FRAMES_MAX], took;
    uint32_t lit[FRAMES_MAX], prims, dyn_at[FRAMES_MAX], nomem_at[FRAMES_MAX];
    WlD3d8DrawStats st;
    // (dyncolour) the vertices GX took hashed but for colour 0's red, green and blue and the normal; past the first
    // frame, the vertices whose colour 0 is green and alpha alone, blue and alpha alone, neither (red not 0, or both
    // green and blue or neither); whose normal is (0, 1, 0), (0, -1, 0), neither; the frames of each mark
    uint64_t took_rest;
    uint32_t c_green, c_blue, c_bad, n_up, n_down, n_bad;
    uint32_t green_frames, blue_frames, up_frames, down_frames;
    uint32_t inval; // (the times GX's vertex cache was invalidated: wl_gx_direct_arrays_changed)
    // (dynarms) each frame's arm and GX frame (wl_d3d8_dyn_arm, wl_gx_frame_index before its present) and its pixels'
    // red, green and blue summed; the layouts and lightings GX loaded, the waits for GX and the transform unit's flushes
    // in the run; the "dyn" log lines written among a frame's draws (none: the log's lines held for its present)
    unsigned arm[FRAMES_MAX];
    uint32_t gx[FRAMES_MAX];
    uint64_t bright[FRAMES_MAX];
    uint32_t layouts, lightings, syncs, flushes, mid_log;
} Run;

static Run *g_into;

// (each vertex's fields alone: the structure's padding past texmatrix is what the stack held where the processor made
// the vertex, as a draw of 47 x 31 showed after the tests before it; texmatrix its last field, so a field added after
// it is not left out of the hash unseen)
_Static_assert((offsetof(WlGxDirectVertex, texmatrix) + 1u + _Alignof(WlGxDirectVertex) - 1u) /
                       _Alignof(WlGxDirectVertex) * _Alignof(WlGxDirectVertex) ==
                   sizeof(WlGxDirectVertex),
               "take(): a field past texmatrix in WlGxDirectVertex, to be hashed");
static void take(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    const uint32_t p = (uint32_t)prim;
    uint32_t i;

    (void)user;
    if (g_into != NULL) {
        g_into->took = (g_into->took ^ hash(&p, sizeof p) ^ hash(&count, sizeof count)) * 1099511628211ull;
        for (i = 0; i < count; i++) {
            WlGxDirectVertex rest = vertices[i];
            const uint8_t *c0 = vertices[i].color[0];
            const float *nv = vertices[i].normal;

            g_into->took = (g_into->took ^ hash(&vertices[i], offsetof(WlGxDirectVertex, texmatrix) + 1u)) *
                           1099511628211ull;
            memset(rest.color[0], 0, 3);
            memset(rest.normal, 0, sizeof rest.normal);
            g_into->took_rest = (g_into->took_rest ^ hash(&rest, offsetof(WlGxDirectVertex, texmatrix) + 1u)) *
                                1099511628211ull;
            if (g_at_frame != 0) {
                const bool g = c0[0] == 0 && c0[1] != 0 && c0[2] == 0, b = c0[0] == 0 && c0[1] == 0 && c0[2] != 0;

                g_into->c_green += g ? 1u : 0u;
                g_into->c_blue += b ? 1u : 0u;
                g_into->c_bad += !g && !b ? 1u : 0u;
                g_into->n_up += nv[0] == 0.0f && nv[1] == 1.0f && nv[2] == 0.0f ? 1u : 0u;
                g_into->n_down += nv[0] == 0.0f && nv[1] == -1.0f && nv[2] == 0.0f ? 1u : 0u;
                g_into->n_bad += nv[0] != 0.0f || (nv[1] != 1.0f && nv[1] != -1.0f) || nv[2] != 0.0f ? 1u : 0u;
            }
        }
        g_into->prims++;
    }
}

// FRAMES frames of the grid drawn as `cfg` says (the switch d3d8dynarraysold `old`) into *out, the moving buffers
// written before each (the watch sees them) and the world turned a little
static void frames(const Cfg *cfg, bool old, Run *out) {
    // v0 and the normal FLOAT3 from stream 0; v3 D3DCOLOR and v9 FLOAT2 (or SHORT2) from stream 1
    const uint32_t decl[] = {0x20000000u, 0x40320000u | 0, 0x40320000u | 2, 0x20000001u,
                             g_nodiffuse ? 0x50010000u : 0x40400000u | 3, // (a dword skipped, or v3)
                             (g_short ? 0x40250000u : 0x40220000u) | 9, 0xFFFFFFFFu};
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // (Direct3D's left-handed perspective: 60 degrees, 4:3, z 1..50)
    static const float proj[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8VertexShader *vs = NULL;
    WlD3d8Image im;
    uint32_t f, i;

    memset(out, 0, sizeof *out);
    g_last_lit = cfg->light == 1u;
    g_arena = calloc(1, ARENA);
    g_gen = 0;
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
    wl_d3d8_set_dynarrays_old(old);
    wl_d3d8_set_dyncache_old(g_columns);
    wl_d3d8_set_dyn_columns(g_dyn_cols);
    wl_d3d8_set_dyn_probe(g_dyn_probe);
    wl_d3d8_set_dyn_normal_probe(g_dyn_nprobe);
    wl_d3d8_set_dyn_noinval(g_dyn_noinval);
    wl_d3d8_set_dyn_nolist(g_dyn_nolist);
    wl_d3d8_set_dyn_arms(g_dyn_arms);
    wl_d3d8_set_dyn_log(g_dyn_log);
    wl_d3d8_set_dyn_class(g_dyn_class);
    wl_d3d8_set_dyn_dlog(g_dyn_dlog);
    wl_d3d8_set_dynlit_old(g_dynlit_old);
    wl_d3d8_set_dynlit_normal(g_dynlit_nrm);
    wl_d3d8_set_vbcdyn_old(!g_vbcdyn);
    wl_d3d8_set_dyntrans_old(g_dyntrans_old);
    wl_gx_direct_load_counts(&out->layouts, &out->lightings);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache(g_dev, 256u);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, cfg->light != 0 ? 1u : 0u);
    if (cfg->light != 0) {
        lights(cfg);
    }
    for (i = 0; i < 16; i++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * i, 0xFF000000u | (i * 0x0F3355u & 0xFFFFFFu) | 0x303030u);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    if (g_stages4) {
        for (i = 1; i < 4u; i++) {
            wl_d3d8_set_texture(g_dev, i, &im);
        }
    }
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, 0); // DIFFUSE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_TEXCOORDINDEX, cfg->generated ? 0x20000u : 0u);
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj);
    grid(cfg, 0, true);
    if (!cfg->fvf) {
        (void)wl_d3d8_create_vertex_shader(g_dev, decl, sizeof decl / sizeof decl[0], NULL, 0, &vs);
        wl_d3d8_set_vertex_shader(g_dev, vs);
        wl_d3d8_set_stream_source(g_dev, 0, VB_PN, 24);
        wl_d3d8_set_stream_source(g_dev, 1, VB_REST, g_short ? 8u : 12u);
    } else {
        wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_DIFFUSE | FVF_TEX1);
        wl_d3d8_set_stream_source(g_dev, 0, VB_FVF, 36);
    }
    g_into = out;
    wl_host_gx_direct_hook(take, NULL);
    for (f = 0; f < g_frames; f++) {
        const float a = 0.3f + 0.04f * (float)f, ca = cosf(a), sa = sinf(a);
        const uint32_t marks[4] = {out->c_green, out->c_blue, out->n_up, out->n_down};
        const float world[16] = {ca, 0, -sa, 0, 0, 1, 0, 0, sa, 0, ca, 0, 0.1f, 0, 4.5f, 1};
        const uint32_t lines = g_log_lines;

        if (f != 0 && !cfg->still) {
            grid(cfg, f, false); // (the moving buffers written: seen by the watch at this frame's draw)
            g_gen++;
        }
        wl_d3d8_set_transform(g_dev, 6, world);
        if (f == g_stall_from) {
            wl_host_gx_set_stalled(true); // (GX stalled: no frame from this one on retired)
        }
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        if (cfg->up) {
            wl_d3d8_draw_indexed_vertices_up(g_dev, 5, indices(), IB, VB_FVF, 36);
        } else if (g_bufs > 1u) {
            uint32_t b;

            for (b = 0; b < g_bufs; b++) {
                wl_d3d8_set_stream_source(g_dev, 0, VB_MANY + 24u * verts() * b, 24);
                wl_d3d8_draw_indexed_vertices(g_dev, 5, indices(), IB);
                if (g_twice) {
                    // (the buffer's second pass, unlit; the next buffer's first lit again)
                    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
                    wl_d3d8_draw_indexed_vertices(g_dev, 5, indices(), IB);
                    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, cfg->light != 0 ? 1u : 0u);
                }
            }
        } else {
            wl_d3d8_draw_indexed_vertices(g_dev, 5, indices(), IB);
        }
        out->arm[f] = wl_d3d8_dyn_arm();
        out->gx[f] = wl_gx_frame_index();
        out->mid_log += g_log_lines - lines;
        if (f == g_dlog_off_at) {
            wl_d3d8_set_dyn_dlog(0); // (off at a logged frame's present, before it: its lines written still)
        }
        if (g_lag) {
            // (GX a frame behind: this frame retired only once the next has ended, as the console's overlap)
            wl_host_gx_set_stalled(false);
            wl_host_gx_set_stalled(true);
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
        out->frame[f] = hash(g_frame, sizeof g_frame);
        out->green_frames += out->c_green != marks[0] ? 1u : 0u;
        out->blue_frames += out->c_blue != marks[1] ? 1u : 0u;
        out->up_frames += out->n_up != marks[2] ? 1u : 0u;
        out->down_frames += out->n_down != marks[3] ? 1u : 0u;
        g_at_frame = f + 1u;
        for (i = 0; i < (uint32_t)W * H; i++) {
            out->lit[f] += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
            out->bright[f] += (uint64_t)g_frame[4 * i] + g_frame[4 * i + 1] + g_frame[4 * i + 2];
        }
        wl_d3d8_draw_stats(g_dev, &out->st);
        out->dyn_at[f] = out->st.dyn_draws;
        out->nomem_at[f] = out->st.dyn_nomem;
    }
    wl_host_gx_set_stalled(false);
    out->inval = wl_host_gx_direct()->arrays_changed;
    {
        WlGxDirectStats gs;
        uint32_t layouts, lightings;

        wl_gx_direct_stats(&gs);
        wl_gx_direct_load_counts(&layouts, &lightings);
        out->layouts = layouts - out->layouts;
        out->lightings = lightings - out->lightings;
        out->syncs = gs.draw_syncs;
        out->flushes = gs.flushes;
    }
    g_into = NULL;
    wl_host_gx_direct_hook(NULL, NULL);
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    if (vs != NULL) {
        wl_d3d8_delete_vertex_shader(g_dev, vs);
    }
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_dynarrays_old(false);
    wl_d3d8_set_dyncache_old(false);
    wl_d3d8_set_dyn_columns(0);
    wl_d3d8_set_dyn_probe(false);
    wl_d3d8_set_dyn_normal_probe(false);
    wl_d3d8_set_dyn_noinval(false);
    wl_d3d8_set_dyn_nolist(false);
    wl_d3d8_set_dyn_arms(0);
    wl_d3d8_set_dyn_log(false);
    wl_d3d8_set_dyn_class(WL_D3D8_DYN_CLASS_DEFAULT);
    wl_d3d8_set_dyn_dlog(0);
    wl_d3d8_set_dynlit_old(false);
    wl_d3d8_set_dynlit_normal(false);
    wl_d3d8_set_vbcdyn_old(false);
    wl_d3d8_set_dyntrans_old(false);
    g_at_frame = 0;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static Run g_off, g_on, g_col;

// the switch's run and the default's give the same frames to the bit, and the vertices GX took (no texgen matrix); and
// dyncache's switch's run (the frame's arrays a column at a time) the default's, every draw from the frame's arrays the
// same, made in one pass by the default alone
static enum greatest_test_res same_frames(const Cfg *cfg) {
    uint32_t f;

    frames(cfg, true, &g_off);
    frames(cfg, false, &g_on);
    g_columns = true;
    frames(cfg, false, &g_col);
    g_columns = false;
    for (f = 0; f < g_frames; f++) {
        ASSERT(g_off.lit[f] > 5000u);
        ASSERT_EQ_FMT((unsigned long long)g_off.frame[f], (unsigned long long)g_on.frame[f], "%llx");
        ASSERT_EQ_FMT((unsigned long long)g_on.frame[f], (unsigned long long)g_col.frame[f], "%llx");
        ASSERT_EQ(g_on.dyn_at[f], g_col.dyn_at[f]);
    }
    ASSERT_EQ(g_off.prims, g_on.prims);
    ASSERT_EQ_FMT((unsigned long long)g_off.took, (unsigned long long)g_on.took, "%llx");
    ASSERT_EQ(g_on.prims, g_col.prims);
    ASSERT_EQ_FMT((unsigned long long)g_on.took, (unsigned long long)g_col.took, "%llx");
    ASSERT_EQ(0u, g_off.st.dyn_draws); // (the switch: every vertex made and sent)
    ASSERT_EQ(g_on.st.dyn_direct, g_on.st.dyn_rows); // (dyncache: every draw made from the guest's bytes in one pass)
    ASSERT_EQ(g_on.st.dyn_direct, g_col.st.dyn_direct);
    ASSERT_EQ(0u, g_col.st.dyn_rows);
    PASS();
}

// the default's run drew from the frame's arrays from its second frame (the first: the buffer seen), the indices'
// display list recorded at the third and called from it; `direct`: made from the guest's bytes, no fetch
static enum greatest_test_res from_the_frames_arrays(bool direct) {
    ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_draws);
    ASSERT_EQ((FRAMES - 1u) * verts(), g_on.st.dyn_vertices);
    ASSERT_EQ(direct ? FRAMES - 1u : 0u, g_on.st.dyn_direct);
    ASSERT_EQ(0u, g_on.st.dyn_nomem);
    ASSERT_EQ(0u, g_on.st.ffa_draws); // (the buffer's own arrays never made: written at every frame)
    ASSERT(g_on.st.vbc_changed >= 1u);
    if (g_last_lit && !g_dynlit_old) {
        // (dynlit: a GX-lit draw's words gathered and sent at each vertex, no list)
        ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_lit_gathered);
        ASSERT_EQ(0u, g_on.st.dl_calls);
    } else {
        ASSERT_EQ(0u, g_on.st.dyn_lit_gathered);
        ASSERT(g_on.st.dl_calls >= FRAMES - 2u);
    }
    ASSERT(g_on.st.dyn_kb >= 1u);
    PASS();
}

// ... and the way before for a draw the frame's arrays do not give
static enum greatest_test_res as_before(void) {
    ASSERT_EQ(0u, g_on.st.dyn_draws);
    ASSERT_EQ(0u, g_on.st.dyn_vertices);
    PASS();
}

TEST declaration_and_fvf_written_every_frame_unlit_to_the_bit(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 2; d++) {
        memset(&c, 0, sizeof c);
        c.fvf = d != 0;
        CHECK_CALL(same_frames(&c));
        CHECK_CALL(from_the_frames_arrays(true));
    }
    PASS();
}

TEST declaration_and_fvf_written_every_frame_gx_lit_to_the_bit(void) {
    Cfg c;
    unsigned d, v, w;

    for (d = 0; d < 2; d++) {
        for (v = 0; v < 2; v++) {
            memset(&c, 0, sizeof c);
            c.fvf = d != 0;
            c.light = 1;
            c.vcol = v != 0; // (vcolit: the vertex's colour the material, a D3DCOLOR in the arrays)
            for (w = 0; w < 3u; w++) {
                // (dynlit: the words gathered and sent, dynlitold by index, dynlitnrm the normal alone sent)
                g_dynlit_old = w == 1u;
                g_dynlit_nrm = w == 2u;
                CHECK_CALL(same_frames(&c));
                CHECK_CALL(from_the_frames_arrays(true));
                ASSERT_EQ(0u, g_on.st.ffa_refused_lit);
            }
            g_dynlit_old = g_dynlit_nrm = false;
        }
    }
    PASS();
}

TEST a_short2_set_made_from_the_fetch(void) {
    Cfg c;

    g_short = true;
    memset(&c, 0, sizeof c);
    c.light = 1;
    CHECK_CALL(same_frames(&c));
    g_short = false;
    CHECK_CALL(from_the_frames_arrays(false));
    PASS();
}

TEST what_the_frames_arrays_do_not_give_is_drawn_as_before(void) {
    Cfg c;

    memset(&c, 0, sizeof c); // (a point light: the processor's lights; xi crowdlit: GX's now, so pointlitold)
    c.fvf = true;
    c.light = 2;
    {
        enum greatest_test_res res;

        wl_d3d8_set_pointlit_old(true);
        res = same_frames(&c);
        wl_d3d8_set_pointlit_old(false); // (back before a failure returns: the later cases at the default)
        CHECK_CALL(res);
    }
    CHECK_CALL(as_before());
    ASSERT(g_on.st.ffa_refused_lit > 0u);
    // (xi crowdlit, pointlit at the default: the point light GX's, its distance from the per-frame arrays' box made
    // from the guest's positions (vbcache.c dyn_p0): from the frame's arrays, GX-lit, the same frames)
    memset(&c, 0, sizeof c);
    c.fvf = true;
    c.light = 2;
    CHECK_CALL(same_frames(&c));
    printf("dynarrays pointlit: from the frame's arrays %u draws, GX's point lights in %u, the processor's %u\n",
           (unsigned)g_on.st.dyn_draws, (unsigned)g_on.st.pl_draws, (unsigned)g_on.st.ff_cpu_draws);
    ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_draws);
    ASSERT_EQ(0u, g_on.st.dyn_refused);
    ASSERT_EQ(0u, g_on.st.ff_cpu_draws);
    ASSERT(g_on.st.pl_draws >= FRAMES - 1u);
    memset(&c, 0, sizeof c); // (a coordinate generated from the camera-space position)
    c.generated = true;
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(as_before());
    ASSERT(g_on.st.ffa_refused_coords > 0u);
    memset(&c, 0, sizeof c); // (the UP form: not a vertex buffer's)
    c.fvf = true;
    c.up = true;
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(as_before());
    memset(&c, 0, sizeof c); // (the vertex's colour to 1 lit by the sun: GX's at half not exact, the processor's)
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    c.bright = true;
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(as_before());
    ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_refused);
    ASSERT_EQ(0u, g_on.st.lh_draws);
    memset(&c, 0, sizeof c); // (nothing written: the buffer's own arrays, made at its second frame)
    c.light = 1;
    c.still = true;
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(as_before());
    ASSERT_EQ(FRAMES - 1u, g_on.st.ffa_draws);
    PASS();
}

// xi-on-anything's characters: the vertex's colour (within 1/2) the material, lit by its sun (red 1.2): GX's lights
// at half (lightheadroom), chosen for the colours' least and most before the frame's arrays are made (the guest's
// D3DCOLOR bytes, or the fetch's colours with a SHORT2 set), the frames and the vertices GX took those of the switch's
// (where the half is chosen from the colours fetched) to the bit
TEST the_vertex_colour_lit_by_the_sun_at_half_from_the_frames_arrays_to_the_bit(void) {
    Cfg c;
    unsigned d;

    for (d = 0; d < 3; d++) {
        memset(&c, 0, sizeof c);
        c.fvf = d == 1;
        c.light = 1;
        c.vcol = true;
        c.sun = true;
        g_short = d == 2; // (made from the fetch: the colours' range from dev->inputs)
        CHECK_CALL(same_frames(&c));
        g_short = false;
        CHECK_CALL(from_the_frames_arrays(d != 2));
        ASSERT_EQ(0u, g_on.st.dyn_refused);
        ASSERT_EQ(0u, g_on.st.ffa_refused_lit);
        ASSERT(g_on.st.lh_draws >= FRAMES - 1u); // (at half)
        ASSERT_EQ(g_off.st.lh_draws, g_on.st.lh_draws);
    }
    PASS();
}

// the FIFO checker's findings since its reset: no primitive of a wrong size, none read otherwise, no element read
// through a line of GX's vertex cache the processor wrote after GX cached it
// (dynlit: a GX-lit scene's draws gathered read nothing by index, dynlitnrm's their position and coordinates; neither
// reads a lit channel's normal by index)
static enum greatest_test_res fifo_clean(void) {
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();
    const bool gathered = g_last_lit && !g_dynlit_old;

    ASSERT(r->primitives > 0u);
    if (gathered && !g_dynlit_nrm && !g_twice) {
        ASSERT_EQ(0u, r->vc_reads);
    } else if (!gathered || g_dynlit_nrm) {
        ASSERT(r->vc_reads > 0u); // (a scene of both classes: its unlit passes' reads, as its class takes them)
    }
    if (gathered) {
        ASSERT_EQ(0u, r->lit_indexed_normals);
        ASSERT_EQ(0u, r->lit_row_normals);
    }
    ASSERT_EQ(0u, r->desyncs);
    ASSERT_EQ(0u, r->mismatches);
    ASSERT_EQ(0u, r->vc_stale);
    PASS();
}

// the ring itself: 16 buffers a frame, each its own stream 0 written at every frame (the sun's at half: 9 words a vertex,
// 15.2 KB a draw, two 128 KB pieces a frame), in a ring of 512 KB (4 pieces: wrapping every second frame) over 12 frames:
// every such draw from the frame's arrays, the frames those of the switch to the bit, GX's vertex cache never read
// stale (the FIFO checker's model: a piece's lines an earlier frame's). GX stalled from frame 3: the pieces taken by
// frames GX has not finished never taken again (the draws made as before, counted no room, the draws from the frame's
// arrays no more from the frame the four are held), the frames still the switch's. (xi dyntrans: these GX-lit draws'
// words are gathered, GX reads no block of theirs: with dyntrans each block given back after its draw, the ring never
// held, GX stalled or not; the ring's own cases with d3d8dyntransold, every block kept as before)
TEST the_ring_wraps_and_never_takes_a_piece_gx_has_not_finished(void) {
    Cfg c;
    uint32_t f;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    g_frames = 12;
    g_bufs = 16;
    g_stall_from = 3;
    wl_d3d8_set_dynarrays_kb(512);
    wl_host_gx_fifo_check(true);
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c)); // (dyntrans: GX stalled from frame 3, every such draw from the frame's arrays)
    CHECK_CALL(fifo_clean());
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_on.st.dyn_draws);
    ASSERT_EQ(g_on.st.dyn_draws, g_on.st.dyn_back);
    ASSERT_EQ(g_on.st.dyn_draws, g_on.st.dyn_lit_gathered);
    ASSERT_EQ(0u, g_on.st.dyn_nomem);
    ASSERT(g_on.st.dyn_back_kb > 512u * 4u); // (more than the ring, every block given back)
    g_stall_from = UINT32_MAX;
    wl_host_gx_fifo_check(false);
    g_dyntrans_old = true;
    wl_host_gx_fifo_check(true);
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(fifo_clean());
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_on.st.dyn_draws);
    ASSERT_EQ(0u, g_on.st.dyn_nomem);
    ASSERT_EQ(0u, g_on.st.dyn_refused);
    ASSERT(g_on.st.dyn_kb > 512u * 4u); // (the ring taken four times over and more)

    g_stall_from = 3;
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(fifo_clean());
    ASSERT(g_on.st.dyn_nomem > 0u);
    ASSERT_EQ(g_on.dyn_at[4], g_on.dyn_at[g_frames - 1u]); // (frames 3 and 4 took the four pieces: none more)
    ASSERT(g_on.dyn_at[4] > g_on.dyn_at[2]);
    for (f = 5; f < g_frames; f++) {
        ASSERT_EQ(g_bufs, g_on.nomem_at[f] - g_on.nomem_at[f - 1u]); // (each such draw made as before)
    }
    ASSERT_EQ(0u, g_on.st.dyn_back);
    g_stall_from = UINT32_MAX;
    g_frames = FRAMES;
    g_bufs = 1;
    g_dyntrans_old = false;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// GX a frame behind (the console's overlap: a frame retired once the next has ended): a ring of two frames' arrays
// (512 KB for two pieces a frame) holds the frame being built and the one GX draws, every such draw from the frame's
// arrays; a ring of 256 KB (two pieces) is held by the frame GX draws, the next frame's draws made as before (counted
// no room), the frames to the bit either way
TEST gx_a_frame_behind_the_ring_holds_two_frames(void) {
    Cfg c;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    g_frames = 10;
    g_bufs = 16;
    g_lag = true;
    g_dyntrans_old = true; // (the ring's own case: every block kept, dyntrans's above)
    wl_d3d8_set_dynarrays_kb(512);
    wl_host_gx_fifo_check(true);
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(fifo_clean());
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_on.st.dyn_draws);
    ASSERT_EQ(0u, g_on.st.dyn_nomem);
    wl_d3d8_set_dynarrays_kb(256);
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c));
    CHECK_CALL(fifo_clean());
    ASSERT(g_on.st.dyn_nomem >= g_bufs);
    ASSERT(g_on.st.dyn_draws >= g_bufs);
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_on.st.dyn_draws + g_on.st.dyn_nomem);
    g_dyntrans_old = false;
    wl_host_gx_fifo_check_reset();
    CHECK_CALL(same_frames(&c)); // (dyntrans: the 256 KB ring never held)
    CHECK_CALL(fifo_clean());
    ASSERT_EQ(0u, g_on.st.dyn_nomem);
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_on.st.dyn_draws);
    g_lag = false;
    g_frames = FRAMES;
    g_bufs = 1;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// dyncache: a grid of 47 x 31 vertices (1457, odd; its rows odd too) whose blocks pass the data cache's 32 KB (6 to 9
// words a vertex: 34 to 51 KB), every line of them zeroed before its first word, unlit, GX-lit by the material's
// colours and by the sun with the vertex's colour, the declaration and the FVF: the frames and the vertices GX took
// those of the arrays made a column at a time (and of every vertex sent) to the bit
TEST blocks_past_the_data_cache_of_an_odd_count_to_the_bit(void) {
    Cfg c;
    unsigned d, l;

    g_cols = 47;
    g_rows = 31;
    for (d = 0; d < 2; d++) {
        for (l = 0; l < 3; l++) {
            memset(&c, 0, sizeof c);
            c.fvf = d != 0;
            c.light = l != 0 ? 1u : 0u;
            c.vcol = l == 2;
            c.sun = l == 2;
            CHECK_CALL(same_frames(&c));
            ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_draws); // (from the frame's arrays at every frame but the first)
            ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_direct);
            ASSERT_EQ(0u, g_on.st.dyn_nomem);
            ASSERT_EQ(0u, g_on.st.dyn_refused);
            ASSERT(g_on.st.dyn_kb >= (FRAMES - 1u) * 32u); // (more than 32 KB a draw)
        }
    }
    g_cols = 24;
    g_rows = 18;
    PASS();
}

TEST a_draw_larger_than_a_piece_of_the_ring_is_drawn_as_before(void) {
    Cfg c;

    // (64 x 72 vertices of 8 words: 147 KB, more than a piece's D3D8_DYN_PIECE_KB)
    g_cols = 64;
    g_rows = 72;
    memset(&c, 0, sizeof c);
    c.light = 1;
    CHECK_CALL(same_frames(&c));
    g_cols = 24;
    g_rows = 18;
    CHECK_CALL(as_before());
    ASSERT_EQ(FRAMES - 1u, g_on.st.dyn_refused);
    PASS();
}

// ---- dyncolour: the switches that look into the frame's arrays' colours on the console (device.h) ----------------
// The scenes the switches are tried on: unlit (the declaration, the FVF), GX-lit by the material's colours, by the
// vertex's colour, by the sun at half (the FVF), by the vertex's colour with a SHORT2 set (made from the fetch), and
// unlit with no colour in the declaration (colour 0 the current value's word, sent at each vertex)
enum { DC_SCENES = 7 };
static void dc_scene(unsigned k, Cfg *c) {
    memset(c, 0, sizeof *c);
    c->fvf = k == 1u || k == 4u;
    c->light = k >= 2u && k <= 5u ? 1u : 0u;
    c->vcol = k == 3u || k == 4u || k == 5u;
    c->sun = k == 4u;
    g_short = k == 5u;
    g_nodiffuse = k == 6u;
}

static void dc_unscene(void) {
    g_short = false;
    g_nodiffuse = false;
}

static Run g_dbg;

// the switches' run of the scene (g_dyn_*, cleared after) into g_dbg, the default's run of it in g_on (dc_runs: made
// first): the same draws from the frame's arrays, made the same way, none without room
static enum greatest_test_res dc_switched(const Cfg *c) {
    const bool pad = (g_dyn_cols & 8u) != 0; // (the padded rows made a column at a time: not counted in dyn_rows)

    frames(c, false, &g_dbg);
    g_dyn_cols = 0;
    g_dyn_probe = g_dyn_nprobe = g_dyn_noinval = g_dyn_nolist = false;
    g_dyn_arms = 0;
    g_dyn_log = false;
    ASSERT_EQ(g_frames - 1u, g_on.st.dyn_draws / g_bufs);
    ASSERT_EQ(g_on.st.dyn_draws, g_dbg.st.dyn_draws);
    ASSERT_EQ(g_on.st.dyn_direct, g_dbg.st.dyn_direct);
    if (!pad) {
        ASSERT_EQ(g_on.st.dyn_rows, g_dbg.st.dyn_rows);
    }
    ASSERT_EQ(0u, g_dbg.st.dyn_nomem);
    ASSERT_EQ(g_on.prims, g_dbg.prims);
    PASS();
}

// ... the default's run made first
static enum greatest_test_res dc_runs(const Cfg *c) {
    const unsigned cols = g_dyn_cols;
    const bool probe = g_dyn_probe, nprobe = g_dyn_nprobe, noinval = g_dyn_noinval, nolist = g_dyn_nolist;
    const unsigned arms = g_dyn_arms;
    const bool log = g_dyn_log;

    g_dyn_cols = 0;
    g_dyn_probe = g_dyn_nprobe = g_dyn_noinval = g_dyn_nolist = false;
    g_dyn_arms = 0;
    g_dyn_log = false;
    frames(c, false, &g_on);
    g_dyn_cols = cols;
    g_dyn_probe = probe, g_dyn_nprobe = nprobe, g_dyn_noinval = noinval, g_dyn_nolist = nolist;
    g_dyn_arms = arms;
    g_dyn_log = log;
    CHECK_CALL(dc_switched(c));
    PASS();
}

// ... and the switches' frames and the vertices GX took the default's to the bit
static enum greatest_test_res dc_same(void) {
    uint32_t f;

    for (f = 0; f < g_frames; f++) {
        ASSERT_EQ_FMT((unsigned long long)g_on.frame[f], (unsigned long long)g_dbg.frame[f], "%llx");
    }
    ASSERT_EQ_FMT((unsigned long long)g_on.took, (unsigned long long)g_dbg.took, "%llx");
    PASS();
}

// dyn_columns: the masks 1, 2, 4 and 7 (the colours, the normal, the coordinate sets, each alone and together as columns of
// their own), 8 (the rows padded to whole lines) and 15 (the columns and the padded rows) in every scene, from the guest's
// bytes (the one pass; 7 and 15 a column at a time too, d3d8dyncacheold) and from the fetch: the frames and the vertices
// GX took the rows' to the bit, the bytes a draw the rows' and at most the columns' padding (the padded rows' up to
// 8 / 3 of them)
TEST dyn_columns_give_the_rows_frames_to_the_bit(void) {
    static const unsigned masks[] = {1, 2, 4, 7, 8, 15};
    unsigned k, i, mask, old;
    Cfg c;

    for (old = 0; old < 2u; old++) {
        for (k = 0; k < DC_SCENES; k++) {
            for (i = old != 0 ? 3u : 0u; i < sizeof masks / sizeof masks[0]; i += old != 0 && i == 3u ? 2u : 1u) {
                mask = masks[i];
                dc_scene(k, &c);
                g_columns = old != 0;
                g_dyn_cols = mask;
                if (i == (old != 0 ? 3u : 0u)) {
                    CHECK_CALL(dc_runs(&c));
                } else {
                    CHECK_CALL(dc_switched(&c)); // (the scene's default run kept from the first mask's)
                }
                CHECK_CALL(dc_same());
                dc_unscene();
                ASSERT(g_dbg.st.dyn_kb >= g_on.st.dyn_kb);
                if (mask & 8u) {
                    ASSERT(g_dbg.st.dyn_kb <= g_on.st.dyn_kb * 3u + (FRAMES - 1u) * 5u * 32u / 1024u + 1u);
                } else {
                    ASSERT(g_dbg.st.dyn_kb <= g_on.st.dyn_kb + (FRAMES - 1u) * 5u * 32u / 1024u + 1u);
                }
            }
        }
    }
    PASS();
}

// ... and in the ring of 16 buffers a frame (wrapping, GX a frame behind too): GX's vertex cache never read stale (the
// FIFO checker's model), every such draw from the frame's arrays, the frames and the vertices GX took the rows' to the
// bit
TEST dyn_columns_in_the_ring_read_nothing_stale(void) {
    // (the colours, then with the normal and the coordinates, the padded rows, all)
    static const unsigned masks[] = {1, 7, 8, 15};
    unsigned i, lag;
    Cfg c;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    g_frames = 12;
    g_bufs = 16;
    wl_d3d8_set_dynarrays_kb(512);
    wl_host_gx_fifo_check(true);
    for (lag = 0; lag < 2u; lag++) {
        g_lag = lag != 0;
        frames(&c, false, &g_on);
        for (i = 0; i < sizeof masks / sizeof masks[0]; i++) {
            // (the padded rows' 16 words for 9 in a ring of twice the room: a frame's share of it about the rows')
            wl_d3d8_set_dynarrays_kb(masks[i] & 8u ? 1024u : 512u);
            g_dyn_cols = masks[i];
            wl_host_gx_fifo_check_reset();
            CHECK_CALL(dc_switched(&c));
            CHECK_CALL(fifo_clean());
            CHECK_CALL(dc_same());
            ASSERT_EQ((g_frames - 1u) * g_bufs, g_dbg.st.dyn_draws);
        }
    }
    g_dyn_cols = 0;
    g_lag = false;
    g_frames = FRAMES;
    g_bufs = 1;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// dyn_noinval (no invalidate of dyn_room's) and dyn_nolist (no display list for such draws): every scene's frames and
// the vertices GX took the default's to the bit; no list called with dyn_nolist (the default's called from the third
// frame); with dyn_noinval in the wrapping ring, GX's vertex cache still never read stale (wl_gx_begin_frame's
// invalidate), the vertex cache invalidated less often
TEST dyn_noinval_and_dyn_nolist_give_the_same_frames(void) {
    unsigned k, which;
    Cfg c;

    for (which = 0; which < 2u; which++) {
        for (k = 0; k < DC_SCENES; k++) {
            dc_scene(k, &c);
            g_dyn_noinval = which == 0;
            g_dyn_nolist = which == 1;
            CHECK_CALL(dc_runs(&c));
            CHECK_CALL(dc_same());
            dc_unscene();
            if (which == 0) {
                ASSERT_EQ(g_on.inval - (FRAMES - 1u), g_dbg.inval); // (dyn_room's, once a frame of them, not)
            } else {
                // (dynlit: a GX-lit scene's draws never a list)
                if (g_last_lit) {
                    ASSERT_EQ(0u, g_on.st.dl_calls);
                } else {
                    ASSERT(g_on.st.dl_calls >= FRAMES - 2u);
                }
                ASSERT_EQ(0u, g_dbg.st.dl_calls);
                ASSERT_EQ(g_on.inval, g_dbg.inval);
            }
        }
    }
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    g_frames = 12;
    g_bufs = 16;
    wl_d3d8_set_dynarrays_kb(512);
    wl_host_gx_fifo_check(true);
    frames(&c, false, &g_on);
    wl_host_gx_fifo_check_reset();
    g_dyn_noinval = true;
    CHECK_CALL(dc_switched(&c));
    CHECK_CALL(fifo_clean());
    CHECK_CALL(dc_same());
    ASSERT_EQ((g_frames - 1u) * g_bufs, g_dbg.st.dyn_draws);
    g_frames = FRAMES;
    g_bufs = 1;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// dyn_probe: in every scene whose arrays hold colour 0 (rows and colour columns), and unlit with colour 0 sent at each
// vertex (no colour in the declaration), past the first frame every vertex GX took has colour 0's red 0 and green
// alone (even GX frames) or blue alone (odd), both seen, everything else of the vertices the default's to the bit (its
// alpha kept); the first frame (no draw from the frame's arrays) the default's; GX's lights at half chosen the same
// (lh_draws). GX-lit by the material's colours, colour 0 the material register (marked, which the host's lit channel
// reads as white): the frames the default's; with d3d8dynarraysold, nothing marked: the frames the default's.
// dyn_reg_c0: the draws whose colour 0 is not in the arrays
TEST dyn_probe_marks_colour_0_alone(void) {
    static const unsigned with_colour[] = {0, 1, 3, 4, 5, 6};
    unsigned i, cols;
    uint32_t f;
    Cfg c;

    for (cols = 0; cols < 2u; cols++) {
        for (i = 0; i < sizeof with_colour / sizeof with_colour[0]; i++) {
            const bool sent = with_colour[i] == 6u;

            dc_scene(with_colour[i], &c);
            g_dyn_probe = true;
            g_dyn_cols = cols;
            CHECK_CALL(dc_runs(&c));
            dc_unscene();
            ASSERT_EQ_FMT((unsigned long long)g_on.frame[0], (unsigned long long)g_dbg.frame[0], "%llx");
            for (f = 1; f < FRAMES; f++) {
                ASSERT(g_on.frame[f] != g_dbg.frame[f]);
            }
            ASSERT_EQ_FMT((unsigned long long)g_on.took_rest, (unsigned long long)g_dbg.took_rest, "%llx");
            ASSERT(g_on.took != g_dbg.took);
            ASSERT_EQ(0u, g_dbg.c_bad);
            ASSERT(g_dbg.c_green > 0u && g_dbg.c_blue > 0u);
            ASSERT_EQ(FRAMES - 1u, g_dbg.green_frames + g_dbg.blue_frames);
            ASSERT(g_dbg.green_frames >= 2u && g_dbg.blue_frames >= 2u);
            ASSERT_EQ(g_on.st.lh_draws, g_dbg.st.lh_draws);
            ASSERT_EQ(sent ? g_dbg.st.dyn_draws : 0u, g_dbg.st.dyn_reg_c0);
            ASSERT_EQ(g_on.st.dyn_reg_c0, g_dbg.st.dyn_reg_c0);
        }
    }
    dc_scene(2, &c); // (GX-lit by the material's colours: colour 0 the register's, not in the arrays)
    g_dyn_probe = true;
    CHECK_CALL(dc_runs(&c));
    // (the host's lit channel takes the register as white, as d3d8 always sets it (gx_direct_host.c): the mark is the
    // console's to show, the frames here the default's)
    CHECK_CALL(dc_same());
    ASSERT(g_dbg.st.dyn_draws > 0u);
    ASSERT_EQ(g_dbg.st.dyn_draws, g_dbg.st.dyn_reg_c0);
    dc_scene(3, &c); // (d3d8dynarraysold: no draw from the frame's arrays)
    frames(&c, true, &g_off);
    g_dyn_probe = true;
    frames(&c, true, &g_dbg);
    g_dyn_probe = false;
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ_FMT((unsigned long long)g_off.frame[f], (unsigned long long)g_dbg.frame[f], "%llx");
    }
    ASSERT_EQ_FMT((unsigned long long)g_off.took, (unsigned long long)g_dbg.took, "%llx");
    PASS();
}

// dyn_normal_probe: in every GX-lit scene (rows and a normal column), past the first frame every vertex GX took has the
// normal (0, 1, 0) (even GX frames) or (0, -1, 0) (odd), both seen, everything else of the vertices (colour 0 too) the
// default's to the bit; unlit, nothing marked (no normal): the frames the default's
TEST dyn_normal_probe_marks_the_normal_alone(void) {
    unsigned k, cols;
    Cfg c;

    for (cols = 0; cols < 4u; cols += 2u) {
        for (k = 2; k <= 5u; k++) { // (the GX-lit scenes)
            dc_scene(k, &c);
            g_dyn_nprobe = true;
            g_dyn_cols = cols;
            CHECK_CALL(dc_runs(&c));
            dc_unscene();
            ASSERT_EQ_FMT((unsigned long long)g_on.frame[0], (unsigned long long)g_dbg.frame[0], "%llx");
            ASSERT_EQ_FMT((unsigned long long)g_on.took_rest, (unsigned long long)g_dbg.took_rest, "%llx");
            ASSERT(g_on.took != g_dbg.took);
            ASSERT_EQ(0u, g_dbg.n_bad);
            ASSERT(g_dbg.n_up > 0u && g_dbg.n_down > 0u);
            ASSERT_EQ(FRAMES - 1u, g_dbg.up_frames + g_dbg.down_frames);
        }
    }
    dc_scene(0, &c);
    g_dyn_nprobe = true;
    CHECK_CALL(dc_runs(&c));
    CHECK_CALL(dc_same());
    PASS();
}

// ---- dynarms: arms rotated by GX frame for the frame's arrays' draws, and their lighting's log (device.h) ---------

// RESEND, PRESYNC and XFFLUSH (in turn after the base, and each alone at every frame) in every scene: the frames and the
// vertices GX took the default's to the bit, each arm seen: RESEND the layouts (and in a GX-lit scene the lightings)
// loaded again, PRESYNC a wait for GX at each draw from the frame's arrays, XFFLUSH a flush at each
TEST dyn_arms_resend_presync_xfflush_give_the_same_frames(void) {
    static const unsigned masks[] = {
        WL_D3D8_DYN_ARM_RESEND | WL_D3D8_DYN_ARM_PRESYNC | WL_D3D8_DYN_ARM_XFFLUSH,
        WL_D3D8_DYN_ARM_RESEND | WL_D3D8_DYN_ARM_NOBASE, WL_D3D8_DYN_ARM_PRESYNC | WL_D3D8_DYN_ARM_NOBASE,
        WL_D3D8_DYN_ARM_XFFLUSH | WL_D3D8_DYN_ARM_NOBASE};
    unsigned k, i;
    uint32_t f, seen;
    Cfg c;

    for (k = 0; k < DC_SCENES; k++) {
        for (i = 0; i < sizeof masks / sizeof masks[0]; i++) {
            dc_scene(k, &c);
            g_dyn_arms = masks[i];
            CHECK_CALL(dc_runs(&c));
            dc_unscene();
            CHECK_CALL(dc_same());
            for (f = 1, seen = 0; f < FRAMES; f++) {
                seen |= g_dbg.arm[f] != 0 ? g_dbg.arm[f] : 64u;
                ASSERT_EQ(0u, g_on.arm[f]);
            }
            ASSERT_EQ(masks[i] & WL_D3D8_DYN_ARM_NOBASE ? masks[i] & WL_D3D8_DYN_ARM_ALL : masks[i] | 64u, seen);
        }
    }
    // (each arm alone at every frame, four buffers a frame drawn with the same layout and lighting, which the default
    // loads at the first alone)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    g_bufs = 4;
    for (i = 1; i < sizeof masks / sizeof masks[0]; i++) {
        g_dyn_arms = masks[i];
        CHECK_CALL(dc_runs(&c));
        CHECK_CALL(dc_same());
        if (masks[i] & WL_D3D8_DYN_ARM_RESEND) {
            ASSERT(g_dbg.layouts >= g_on.layouts + (FRAMES - 1u) * (g_bufs - 1u));
            ASSERT(g_dbg.lightings >= g_on.lightings + (FRAMES - 1u) * (g_bufs - 1u));
        } else if (masks[i] & WL_D3D8_DYN_ARM_PRESYNC) {
            ASSERT_EQ(g_on.syncs + g_dbg.st.dyn_draws, g_dbg.syncs);
        } else {
            ASSERT(g_dbg.flushes >= g_on.flushes + (FRAMES - 1u) * (g_bufs - 1u));
        }
    }
    g_bufs = 1;
    // (the arms in a ring that wraps, sixteen buffers a frame: no stale vertex read, the same frames)
    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    c.sun = true;
    g_frames = 12;
    g_bufs = 16;
    wl_d3d8_set_dynarrays_kb(512);
    wl_host_gx_fifo_check(true);
    frames(&c, false, &g_on);
    wl_host_gx_fifo_check_reset();
    g_dyn_arms = WL_D3D8_DYN_ARM_RESEND | WL_D3D8_DYN_ARM_PRESYNC | WL_D3D8_DYN_ARM_XFFLUSH;
    CHECK_CALL(dc_switched(&c));
    CHECK_CALL(fifo_clean());
    CHECK_CALL(dc_same());
    g_frames = FRAMES;
    g_bufs = 1;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// NPROBE: alone at every frame, dyn_normal_probe's run to the bit at the probe's even GX frames (the normal (0, 1, 0)),
// and at its odd ones the same normal still (every NPROBE frame alike, whatever the rotation's length: not the probe's
// (0, -1, 0)); after the base in turn, its frames dyn_normal_probe's or (0, 1, 0)'s and the base's frames the default's
TEST dyn_arms_nprobe_is_the_normal_probe(void) {
    unsigned k;
    uint32_t f, probed, odd;
    Cfg c;
    static Run probe;

    for (k = 2; k <= 5u; k++) { // (the GX-lit scenes)
        dc_scene(k, &c);
        g_dyn_nprobe = true;
        frames(&c, false, &probe);
        g_dyn_nprobe = false;
        g_dyn_arms = WL_D3D8_DYN_ARM_NPROBE | WL_D3D8_DYN_ARM_NOBASE;
        frames(&c, false, &g_dbg);
        for (f = 0, odd = 0; f < FRAMES; f++) {
            if ((probe.gx[f] & 1u) == 0) { // (the probe's (0, 1, 0) at that frame)
                ASSERT_EQ_FMT((unsigned long long)probe.frame[f], (unsigned long long)g_dbg.frame[f], "%llx");
            } else if (f != 0) {
                odd++;
            }
        }
        ASSERT(odd >= 2u);
        ASSERT_EQ(0u, g_dbg.down_frames);  // (no draw's normal (0, -1, 0))
        ASSERT(probe.down_frames >= 2u);   // (the probe's at its odd frames)
        ASSERT_EQ(FRAMES - 1u, g_dbg.up_frames);
        g_dyn_arms = WL_D3D8_DYN_ARM_NPROBE;
        CHECK_CALL(dc_runs(&c));
        dc_unscene();
        for (f = 1, probed = 0; f < FRAMES; f++) {
            const bool np = g_dbg.arm[f] == WL_D3D8_DYN_ARM_NPROBE;
            const Run *want = np ? &probe : &g_on;

            probed += np ? 1u : 0u;
            if (!np || (probe.gx[f] & 1u) == 0) {
                ASSERT_EQ_FMT((unsigned long long)want->frame[f], (unsigned long long)g_dbg.frame[f], "%llx");
            }
        }
        ASSERT(probed >= 2u && probed <= 3u);
        ASSERT_EQ(0u, g_dbg.down_frames);
        ASSERT_EQ(probed, g_dbg.up_frames);
        ASSERT(g_on.frame[1] != probe.frame[1]);
    }
    PASS();
}

// LIGHTS0: in a GX-lit scene its frames darker than the default's (lit by the ambient alone), the base's frames the
// default's to the bit, the same draws; unlit, nothing changed
TEST dyn_arms_lights0_lights_by_the_ambient_alone(void) {
    unsigned k;
    uint32_t f, dark;
    Cfg c;

    for (k = 0; k < DC_SCENES; k++) {
        dc_scene(k, &c);
        g_dyn_arms = WL_D3D8_DYN_ARM_LIGHTS0;
        CHECK_CALL(dc_runs(&c));
        dc_unscene();
        if (c.light != 1u) {
            CHECK_CALL(dc_same());
            continue;
        }
        ASSERT_EQ_FMT((unsigned long long)g_on.frame[0], (unsigned long long)g_dbg.frame[0], "%llx");
        for (f = 1, dark = 0; f < FRAMES; f++) {
            if (g_dbg.arm[f] == WL_D3D8_DYN_ARM_LIGHTS0) {
                dark++;
                ASSERT(g_dbg.bright[f] < g_on.bright[f]);
                ASSERT(g_dbg.lit[f] > 5000u); // (the ambient's light: the grid still drawn)
            } else {
                ASSERT_EQ(0u, g_dbg.arm[f]);
                ASSERT_EQ_FMT((unsigned long long)g_on.frame[f], (unsigned long long)g_dbg.frame[f], "%llx");
            }
        }
        ASSERT(dark >= 2u);
    }
    PASS();
}

static char g_logged[65536];
static size_t g_logged_len;

static void log_take(void *user, WlLogLevel level, const char *tag, const char *line) {
    const size_t n = strlen(line);

    (void)user, (void)level, (void)tag;
    g_log_lines += strncmp(line, "dyn", 3) == 0 ? 1u : 0u;
    if (strncmp(line, "dyn", 3) == 0 && g_logged_len + n + 2u < sizeof g_logged) {
        memcpy(g_logged + g_logged_len, line, n);
        g_logged_len += n;
        g_logged[g_logged_len++] = '\n';
        g_logged[g_logged_len] = '\0';
    }
}

// the records of a line set's frame: how many, and how many hold `what`
static uint32_t records(const char *what, uint32_t *holding) {
    const char *p = g_logged;
    uint32_t n = 0;

    *holding = 0;
    while ((p = strstr(p, " m")) != NULL) {
        const char *end = strchr(p, ';');

        if (end == NULL) {
            break;
        }
        char *after = NULL;

        (void)strtoul(p + 2, &after, 10);
        if (p[2] >= '0' && p[2] <= '9' && after != NULL && strncmp(after, " p", 2) == 0) {
            const char *hit = strstr(p, what);

            n++;
            *holding += hit != NULL && hit < end ? 1u : 0u;
        }
        p = end;
    }
    return n;
}

// dynlog: frames 1 and 31 logged (the first with draws from the frame's arrays, then 30 frames on), one record for each
// such draw (four buffers a frame), its vertices, the first's lighting and layout loaded and the others' not (the same
// lighting), the light's mask and colour; with RESEND every draw's loaded; with an arm after the base, base frames
// alone logged; the frames the default's to the bit; the arms' line at frame 30
TEST dyn_arms_log_records_each_draw(void) {
    char m[16];
    uint32_t n, loaded, held;
    Cfg c;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    g_frames = 32;
    g_bufs = 4;
    snprintf(m, sizeof m, " m%u p", (unsigned)verts());
    g_logged_len = 0;
    g_logged[0] = '\0';
    wl_log_set_sink(log_take, NULL);
    g_dyn_log = true;
    CHECK_CALL(dc_runs(&c));
    CHECK_CALL(dc_same());
    ASSERT_EQ(0u, g_dbg.mid_log); // (the frame's lines written at its present, none among its draws)
    ASSERT(strstr(g_logged, "dynlog f1 ") != NULL && strstr(g_logged, "dynlog f31 ") != NULL);
    ASSERT(strstr(g_logged, "dynlog f2 ") == NULL && strstr(g_logged, "dynlog f30 ") == NULL);
    n = records(m, &held);
    ASSERT_EQ(2u * g_bufs, n);
    ASSERT_EQ(2u * g_bufs, held);
    (void)records(" l1 y1 v k01 a", &loaded);
    ASSERT_EQ(2u, loaded);
    (void)records(" l0 y0 v k01 a", &held);
    ASSERT_EQ(2u * (g_bufs - 1u), held);
    (void)records(" c", &held);
    ASSERT_EQ(2u * g_bufs, held);
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dyn_log = true;
    g_dyn_arms = WL_D3D8_DYN_ARM_RESEND | WL_D3D8_DYN_ARM_NOBASE;
    CHECK_CALL(dc_switched(&c));
    CHECK_CALL(dc_same());
    ASSERT(strstr(g_logged, "dynarms: frame 30") != NULL);
    ASSERT_EQ(2u * g_bufs, records(" l1 y1 ", &loaded));
    ASSERT_EQ(2u * g_bufs, loaded);
    ASSERT(strstr(g_logged, " arm1 ") != NULL);
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dyn_log = true;
    g_dyn_arms = WL_D3D8_DYN_ARM_LIGHTS0; // (base, lights0 in turn: the base frames alone logged)
    CHECK_CALL(dc_switched(&c));
    ASSERT(records(m, &held) >= g_bufs);
    ASSERT(strstr(g_logged, " arm0 ") != NULL && strstr(g_logged, " arm16 ") == NULL);
    (void)records(" c000000 ", &held);
    ASSERT_EQ(0u, held);
    // (LIGHTS0 alone: logged with the zeroed lights GX got, the ambient kept)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dyn_log = true;
    g_dyn_arms = WL_D3D8_DYN_ARM_LIGHTS0 | WL_D3D8_DYN_ARM_NOBASE;
    CHECK_CALL(dc_switched(&c));
    ASSERT_EQ(2u * g_bufs, records(" c000000 ", &held));
    ASSERT_EQ(2u * g_bufs, held);
    ASSERT(strstr(g_logged, " arm16 ") != NULL);
    wl_log_set_sink(NULL, NULL);
    g_frames = FRAMES;
    g_bufs = 1;
    PASS();
}

// ---- dynclass: the classes of draws taken from the frame's arrays, and their focused log (device.h) ----------------
// the dyn draws of frame f of a run
static uint32_t dyn_in(const Run *r, uint32_t f) {
    return f == 0 ? r->dyn_at[0] : r->dyn_at[f] - r->dyn_at[f - 1u];
}

// a run with dynclass's `mask` (g_dbg) beside the default's (g_on, made before): the frames and the vertices GX took
// the default's to the bit, none without room; each frame's draws from the frame's arrays the default's share of the
// classes the frame's class takes among the scene's (`has`: bit 0 GX-lit draws, bit 1 unlit, as many of each)
static enum greatest_test_res class_run(const Cfg *c, unsigned mask, unsigned has) {
    static const uint8_t rot[WL_D3D8_DYN_CLASS_ROTATION] = {3, 1, 2, 0, 7};
    const uint32_t classes = (uint32_t)__builtin_popcount(has & 3u);
    uint32_t f;

    g_dyn_class = mask;
    frames(c, false, &g_dbg);
    g_dyn_class = WL_D3D8_DYN_CLASS_DEFAULT;
    CHECK_CALL(dc_same());
    ASSERT_EQ(g_on.prims, g_dbg.prims);
    ASSERT_EQ(0u, g_dbg.st.dyn_nomem);
    for (f = 0; f < g_frames; f++) {
        const unsigned k = (mask & WL_D3D8_DYN_CLASS_ROTATE) ? rot[g_dbg.gx[f] % WL_D3D8_DYN_CLASS_ROTATION] : mask;
        const uint32_t takes = (uint32_t)__builtin_popcount(k & has & 3u);

        ASSERT_EQ_FMT(dyn_in(&g_on, f) / classes * takes, dyn_in(&g_dbg, f), "%u");
    }
    if ((mask & 7u) == (WL_D3D8_DYN_CLASS_DEFAULT | WL_D3D8_DYN_CLASS_NOLIST)) {
        ASSERT_EQ(0u, g_dbg.st.dl_calls); // (no list for such draws: the only draws past the first frame)
    }
    PASS();
}

// dynclass in every scene (unlit, GX-lit by the material, by the vertex's colour, by the sun at half, from the fetch,
// no colour): each mask (0 neither class, 1 the GX-lit, 2 the unlit, 7 both with no list, the rotation) gives the
// default's frames and the vertices GX took to the bit, the frame's arrays drawn from in the frames whose class takes
// the scene's alone
TEST dyn_class_each_mask_gives_the_default_frames(void) {
    static const unsigned masks[] = {0, 1, 2, 3, 7, WL_D3D8_DYN_CLASS_ROTATE};
    unsigned k, i;
    Cfg c;

    for (k = 0; k < DC_SCENES; k++) {
        dc_scene(k, &c);
        g_frames = 11; // (every item of the rotation twice past the first frame)
        frames(&c, false, &g_on);
        ASSERT(g_on.st.dyn_draws >= g_frames - 1u);
        for (i = 0; i < sizeof masks / sizeof masks[0]; i++) {
            CHECK_CALL(class_run(&c, masks[i], c.light != 0 ? 1u : 2u));
        }
        dc_unscene();
        g_frames = FRAMES;
    }
    PASS();
}

// ... and in a frame of both classes, eight buffers each drawn lit then unlit (a mesh's two passes, the second of the
// same arrays' buffer), 16 draws from the frame's arrays a frame in a ring of 512 KB (wrapping), GX a frame behind too:
// each class's own draws alone taken (8 a frame each), the frames those of d3d8dynarraysold and the default to the bit,
// GX's vertex cache never read stale (the FIFO checker's model)
TEST dyn_class_in_a_frame_of_both_classes(void) {
    static const unsigned masks[] = {0, 1, 2, 7, WL_D3D8_DYN_CLASS_ROTATE};
    static const uint8_t rot[WL_D3D8_DYN_CLASS_ROTATION] = {3, 1, 2, 0, 7};
    unsigned i, lag;
    uint32_t f;
    Cfg c;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    g_frames = 12;
    g_bufs = 8;
    g_twice = true;
    wl_d3d8_set_dynarrays_kb(1024);
    wl_host_gx_fifo_check(true);
    for (lag = 0; lag < 2u; lag++) {
        g_lag = lag != 0;
        frames(&c, true, &g_off);
        frames(&c, false, &g_on);
        for (f = 0; f < g_frames; f++) {
            ASSERT_EQ_FMT((unsigned long long)g_off.frame[f], (unsigned long long)g_on.frame[f], "%llx");
            ASSERT_EQ(f == 0 ? 0u : 2u * g_bufs, dyn_in(&g_on, f));
        }
        ASSERT_EQ_FMT((unsigned long long)g_off.took, (unsigned long long)g_on.took, "%llx");
        for (i = 0; i < sizeof masks / sizeof masks[0]; i++) {
            wl_host_gx_fifo_check_reset();
            g_dyn_class = masks[i];
            frames(&c, false, &g_dbg);
            g_dyn_class = WL_D3D8_DYN_CLASS_DEFAULT;
            if (masks[i] != 0) {
                CHECK_CALL(fifo_clean());
            }
            CHECK_CALL(dc_same());
            ASSERT_EQ(0u, g_dbg.st.dyn_nomem);
            for (f = 1; f < g_frames; f++) {
                const unsigned k = (masks[i] & WL_D3D8_DYN_CLASS_ROTATE) ? rot[g_dbg.gx[f] % WL_D3D8_DYN_CLASS_ROTATION]
                                                                          : masks[i];

                ASSERT_EQ(((k & 1u) ? g_bufs : 0u) + ((k & 2u) ? g_bufs : 0u), dyn_in(&g_dbg, f));
            }
        }
    }
    g_lag = false;
    g_twice = false;
    g_frames = FRAMES;
    g_bufs = 1;
    wl_d3d8_set_dynarrays_kb(0);
    wl_host_gx_fifo_check(false);
    PASS();
}

// the focused log's lines: none past 480 characters (wl_log_write's 512), each ended by a record's ';'; how many
static uint32_t dd_lines_bounded(uint32_t *longest) {
    const char *p = g_logged;
    uint32_t n = 0;

    *longest = 0;
    while ((p = strstr(p, "dyndlog f")) != NULL) {
        const char *end = strchr(p, '\n');
        const size_t len = end != NULL ? (size_t)(end - p) : strlen(p);
        size_t k = 9;

        while (k < len && p[k] >= '0' && p[k] <= '9') {
            k++;
        }
        if (k < len && p[k] == ' ') { // (a line of records, not the frame's count "dyndlog f<F>: ")
            n++;
            *longest = len > *longest ? (uint32_t)len : *longest;
            if (len > 480u || p[len - 1] != ';') {
                return UINT32_MAX;
            }
        }
        p += len;
    }
    return n;
}

// the records holding `what` among those of the focused log
static uint32_t dd_count(const char *what) {
    const char *p = g_logged;
    uint32_t n = 0;

    while ((p = strstr(p, what)) != NULL) {
        n++;
        p += strlen(what);
    }
    return n;
}

// dyndlog every 30: frames 1 and 31 logged (the first with such draws, then 30 frames on), every draw of the frame's
// arrays of each a record (four buffers each drawn lit then unlit: 8, none left out), with dynclass 1 the lit ones from
// the frame's arrays and the unlit fetched and sent (a, o), each buffer's second its pass 1, the lists called at frame
// 31 (h), colour 0 from the arrays or fetched (a, v), the texture's Format and
// address, the TEV program; the frame's count; none among the frame's draws; the frames the default's. Every 100000:
// frame 1 alone. Every frame, 32 such draws a frame: none left out, no line past 480 characters (with four stages bound
// too). dynclass 2: the lit passes L (their class as decided) and sent at each vertex. Turned off at a logged frame's
// present: that frame's lines written
TEST dyn_dlog_records_every_draw_of_a_frame(void) {
    char tex[48];
    Cfg c;

    memset(&c, 0, sizeof c);
    c.light = 1;
    c.vcol = true;
    g_frames = 32;
    g_bufs = 4;
    g_twice = true;
    frames(&c, false, &g_on);
    g_logged_len = 0;
    g_logged[0] = '\0';
    wl_log_set_sink(log_take, NULL);
    g_dyn_dlog = 30;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_LIT, 3u));
    g_dyn_dlog = 0;
    ASSERT_EQ(0u, g_dbg.mid_log);
    ASSERT(strstr(g_logged, "dyndlog f1 g") != NULL && strstr(g_logged, "dyndlog f31 g") != NULL);
    ASSERT(strstr(g_logged, "dyndlog f2 ") == NULL && strstr(g_logged, "dyndlog f30 ") == NULL);
    ASSERT(strstr(g_logged, "dyndlog f1: 8 draws (a 4, o 4, x 0)") != NULL);
    ASSERT(strstr(g_logged, "dyndlog f31: 8 draws (a 4, o 4, x 0)") != NULL);
    ASSERT_EQ(16u, dd_count(";"));
    ASSERT_EQ(8u, dd_count(" La m"));
    ASSERT_EQ(8u, dd_count(" Uo m"));
    ASSERT_EQ(8u, dd_count(" p1 "));
    ASSERT_EQ(8u, dd_count(" p0 "));
    ASSERT_EQ(8u, dd_count(" l-"));
    ASSERT_EQ(8u, dd_count(" cv"));
    ASSERT_EQ(8u, dd_count(" ca"));
    snprintf(tex, sizeof tex, " t0:%x/%x", 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24, (unsigned)TEX);
    ASSERT_EQ(16u, dd_count(tex));
    ASSERT_EQ(16u, dd_count(" T"));
    {
        const char *f31 = strstr(g_logged, "dyndlog f31 g");

        // (dynlit: the lit passes' words gathered, no list: g; dynlitold below, the lists called from the third frame)
        ASSERT(f31 != NULL && strstr(f31, " lg ") != NULL && strstr(f31, " lh ") == NULL);
    }
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dyn_dlog = 30;
    g_dynlit_old = true;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_LIT, 3u));
    g_dynlit_old = false;
    g_dyn_dlog = 0;
    {
        const char *f31 = strstr(g_logged, "dyndlog f31 g");

        ASSERT(f31 != NULL && strstr(f31, " lh ") != NULL && strstr(f31, " lg ") == NULL);
    }
    // (every 100000: the first such frame alone; dynclass 3 every draw from the frame's arrays)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dyn_dlog = 100000;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_DEFAULT, 3u));
    g_dyn_dlog = 0;
    ASSERT(strstr(g_logged, "dyndlog f1: 8 draws (a 8, o 0, x 0)") != NULL);
    ASSERT_EQ(8u, dd_count(";"));
    // (every frame, 32 such draws a frame, none left out)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_bufs = 16;
    g_frames = 3;
    frames(&c, false, &g_on);
    g_dyn_dlog = 1;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_DEFAULT, 3u));
    g_dyn_dlog = 0;
    ASSERT_EQ(0u, g_dbg.mid_log);
    ASSERT(strstr(g_logged, "dyndlog f1: 32 draws (a 32, o 0, x 0)") != NULL);
    ASSERT(strstr(g_logged, "dyndlog f2: 32 draws (a 32, o 0, x 0)") != NULL);
    {
        uint32_t longest, lines = dd_lines_bounded(&longest);

        ASSERT(lines != UINT32_MAX && lines >= 32u);
    }
    // (the longest records, four stages bound: no line past 480 characters, none cut, every record kept)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_bufs = 4;
    g_stages4 = true;
    frames(&c, false, &g_on);
    g_dyn_dlog = 1;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_DEFAULT, 3u));
    g_dyn_dlog = 0;
    g_stages4 = false;
    ASSERT(strstr(g_logged, "dyndlog f1: 8 draws (a 8, o 0, x 0)") != NULL);
    ASSERT_EQ(16u, dd_count(" t3:"));
    ASSERT_EQ(16u, dd_count(";"));
    {
        uint32_t longest, lines = dd_lines_bounded(&longest);

        ASSERT(lines != UINT32_MAX && lines >= 8u);
        ASSERT(longest > 300u); // (two records of four stages: ~375)
    }
    // (dynclass 2: the lit passes logged L as their class was decided, sent at each vertex; the unlit from the arrays)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_frames = 32;
    frames(&c, false, &g_on);
    g_dyn_dlog = 30;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_UNLIT, 3u));
    ASSERT_EQ(8u, dd_count(" Lo m"));
    ASSERT_EQ(8u, dd_count(" Ua m"));
    // (off at frame 1's present, before it: frame 1's lines and count written, nothing later)
    g_logged_len = 0;
    g_logged[0] = '\0';
    g_dlog_off_at = 1;
    CHECK_CALL(class_run(&c, WL_D3D8_DYN_CLASS_DEFAULT, 3u));
    g_dlog_off_at = UINT32_MAX;
    g_dyn_dlog = 0;
    ASSERT(strstr(g_logged, "dyndlog f1: 8 draws (a 8, o 0, x 0)") != NULL);
    ASSERT_EQ(8u, dd_count(";"));
    ASSERT(strstr(g_logged, "dyndlog f31") == NULL);
    wl_log_set_sink(NULL, NULL);
    g_twice = false;
    g_frames = FRAMES;
    g_bufs = 1;
    PASS();
}

// dynlit: in every GX-lit scene (by the material's colours, by the vertex's colour, by the sun at half, from the fetch)
// the FIFO checker finds a lit channel's normal read by index from the frame's rows (an array not its own: gx_rules.h
// WL_GXR_LIT_NRM_ROWS, the console's wrong colours) with dynlitold alone; by default no lit channel's normal read by
// index and nothing read by index at all (every such draw's words gathered and sent, no list); dynlitnrm the normal
// alone sent, the position and coordinates still read by index; dynlitold with the normal a column of its own
// (dyn_columns 2: 12 bytes a vertex, aligned, as the static arrays have it) read by index but not from the rows. The
// frames and the vertices GX took the same to the bit in all four, every draw of a frame from the frame's arrays
static enum greatest_test_res dynlit_fifo(unsigned way, const Cfg *c) {
    const WlGxFifoCheck *r = wl_host_gx_fifo_check_result();

    wl_host_gx_fifo_check_reset();
    g_dynlit_old = way == 0u || way == 3u;
    g_dynlit_nrm = way == 2u;
    g_dyn_cols = way == 3u ? 2u : 0u;
    frames(c, false, way == 0u ? &g_on : &g_dbg);
    g_dynlit_old = g_dynlit_nrm = false;
    g_dyn_cols = 0;
    ASSERT(r->primitives > 0u);
    ASSERT_EQm(r->first, 0u, r->desyncs);
    ASSERT_EQm(r->first, 0u, r->mismatches);
    ASSERT_EQ(0u, r->vc_stale);
    if (way == 0u) {
        ASSERT(r->lit_indexed_normals > 0u);
        ASSERT_EQ(r->lit_indexed_normals, r->lit_row_normals); // (every one from the rows)
        ASSERT(strstr(r->lit_row_first, "the normal read by index") != NULL);
        ASSERT_EQ(0u, g_on.st.dyn_lit_gathered);
        ASSERT_EQ(g_frames - 1u, g_on.st.dyn_draws);
        PASS();
    }
    CHECK_CALL(dc_same());
    ASSERT_EQ(g_frames - 1u, g_dbg.st.dyn_draws);
    ASSERT_EQ(0u, r->lit_row_normals);
    if (way == 3u) {
        ASSERT(r->lit_indexed_normals > 0u);
        ASSERT_EQ(0u, g_dbg.st.dyn_lit_gathered);
    } else {
        ASSERT_EQ(0u, r->lit_indexed_normals);
        ASSERT_EQ(g_frames - 1u, g_dbg.st.dyn_lit_gathered);
        ASSERT_EQ(0u, g_dbg.st.dl_calls);
        if (way == 1u) {
            ASSERT_EQ(0u, r->vc_reads);
        } else {
            ASSERT(r->vc_reads > 0u);
        }
    }
    PASS();
}

TEST dynlit_reads_no_lit_normal_from_the_rows(void) {
    unsigned k, way;
    Cfg c;

    wl_host_gx_fifo_check(true);
    for (k = 2; k <= 5u; k++) { // (the GX-lit scenes)
        for (way = 0; way < 4u; way++) {
            dc_scene(k, &c);
            CHECK_CALL(dynlit_fifo(way, &c));
            dc_unscene();
        }
    }
    wl_host_gx_fifo_check(false);
    PASS();
}

// (xi vbcroom, the reviews) before each case, the settings the ring's cases change back as at the start, so that a case
// that fails before it restores them does not change the cases after it
static void settings_as_at_the_start(void *udata) {
    (void)udata;
    g_frames = FRAMES;
    g_bufs = 1;
    g_stall_from = UINT32_MAX;
    g_lag = false;
    g_dyntrans_old = false;
    wl_d3d8_set_dynarrays_kb(0);
}

SUITE(d3d8_dynarrays) {
    SET_SETUP(settings_as_at_the_start, NULL);
    RUN_TEST(declaration_and_fvf_written_every_frame_unlit_to_the_bit);
    RUN_TEST(declaration_and_fvf_written_every_frame_gx_lit_to_the_bit);
    RUN_TEST(dynlit_reads_no_lit_normal_from_the_rows);
    RUN_TEST(a_short2_set_made_from_the_fetch);
    RUN_TEST(what_the_frames_arrays_do_not_give_is_drawn_as_before);
    RUN_TEST(the_vertex_colour_lit_by_the_sun_at_half_from_the_frames_arrays_to_the_bit);
    RUN_TEST(the_ring_wraps_and_never_takes_a_piece_gx_has_not_finished);
    RUN_TEST(gx_a_frame_behind_the_ring_holds_two_frames);
    RUN_TEST(blocks_past_the_data_cache_of_an_odd_count_to_the_bit);
    RUN_TEST(a_draw_larger_than_a_piece_of_the_ring_is_drawn_as_before);
    RUN_TEST(dyn_columns_give_the_rows_frames_to_the_bit);
    RUN_TEST(dyn_columns_in_the_ring_read_nothing_stale);
    RUN_TEST(dyn_noinval_and_dyn_nolist_give_the_same_frames);
    RUN_TEST(dyn_probe_marks_colour_0_alone);
    RUN_TEST(dyn_normal_probe_marks_the_normal_alone);
    RUN_TEST(dyn_arms_resend_presync_xfflush_give_the_same_frames);
    RUN_TEST(dyn_arms_nprobe_is_the_normal_probe);
    RUN_TEST(dyn_arms_lights0_lights_by_the_ambient_alone);
    RUN_TEST(dyn_arms_log_records_each_draw);
    RUN_TEST(dyn_class_each_mask_gives_the_default_frames);
    RUN_TEST(dyn_class_in_a_frame_of_both_classes);
    RUN_TEST(dyn_dlog_records_every_draw_of_a_frame);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_dynarrays);
    GREATEST_MAIN_END();
}
