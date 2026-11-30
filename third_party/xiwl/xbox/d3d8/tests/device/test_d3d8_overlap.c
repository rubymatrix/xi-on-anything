// SPDX-License-Identifier: MIT
// Frame overlap (device.h wl_d3d8_set_overlap_old false, the default): a present's end of frame waits only for GX to
// finish the frame before, so the next frame's processor work runs while GX still draws this one (RVL SDK GX.pdf 13.7.2
// p148). The host's GX draws at each command, so it is made a frame behind here: the frame's draws are recorded as
// the memory GX reads by address (each texture map's image, each indexed array: wl_host_gx_direct_hook) with a copy of
// their bytes, the host's GX is told to stall at the frame's end (wl_host_gx_set_stalled: no fence of it passes, the
// frame is not retired) and only catches up once the next frame's processor work is done: its textures made again,
// a vertex buffer's arrays given up and another's made in their room (vbcache.c), its render target made again at another size (target.c). Every byte
// the frame's draws read must then be as it was, which is what GX catching up would read, but for a live target's
// picture (GX's own copy, written in its order). The pictures are the way before's (d3d8overlapold) byte for byte, and
// the overlapped frames wait for nothing. Synthetic scenes, drawn by wl/gxsoft.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/host/gx_renderer_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, PAGES = ARENA / 4096u, W = 640, H = 480, FRAMES = 6 };
// the mesh (test_d3d8_vbcache.c's grid), the quads' vertices, a 128 x 128 A8R8G8B8 texture, a linear target
enum { VB = BASE + 0x1000u, VB2 = BASE + 0x8000u, IB = BASE + 0x40000u, QV = BASE + 0x50000u, TEX = BASE + 0x60000u };
enum { RT = BASE + 0xA0000u, TEX_BYTES = 128u * 128u * 4u };
enum { COLS = 24, ROWS = 18, VERTS = COLS * ROWS, INDICES = (COLS - 1) * (ROWS - 1) * 6, STRIDE = 32 };


static uint8_t *g_arena;
static uint8_t *g_gpu;
static WlD3d8Device *g_dev;
static WlD3d8VertexShader *g_vs;
static uint32_t g_page_epoch[PAGES], g_now;
static uint8_t g_pictures[2][FRAMES][W * H * 4];

// ---- the memory a frame's draws read by address ----

enum { REGIONS = 64 };
typedef struct {
    const uint8_t *p;
    size_t bytes;
    uint8_t *copy;
} Region;
// [g_cur] the frame being drawn's, [!g_cur] the frame before's (GX behind)
static Region g_regions[2][REGIONS];
static uint32_t g_counts[2], g_cur, g_read_lost, g_indexed_seen;

static void region_add(const void *p, size_t bytes) {
    Region *r = g_regions[g_cur];
    uint32_t i, count = g_counts[g_cur];

    if (p == NULL || bytes == 0) {
        return;
    }
    for (i = 0; i < count; i++) {
        if (r[i].p == p && r[i].bytes == bytes) {
            return; // (the same bytes: GX reads them as they were at the first draw, nothing wrote them since)
        }
    }
    if (count == REGIONS) {
        g_read_lost++;
        return;
    }
    r[count].p = p;
    r[count].bytes = bytes;
    r[count].copy = malloc(bytes);
    memcpy(r[count].copy, p, bytes);
    g_counts[g_cur]++;
}

static void regions_clear(uint32_t which) {
    while (g_counts[which] != 0) {
        free(g_regions[which][--g_counts[which]].copy);
    }
}

// each draw: the texture maps loaded and, for a draw by index, the arrays its layout reads (the mesh's vertices)
static void on_draw(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    const WlHostGxDirect *d = wl_host_gx_direct();
    unsigned k;

    (void)user, (void)prim, (void)vertices, (void)count;
    for (k = 0; k < 8; k++) {
        if (d->map_kind[k] == WL_HOST_GX_MAP_TEXTURE) {
            const WlGxTexObj *o = &d->map_objects[k];

            region_add(wl_host_gx_tex_image(o), wl_gx_tex_bytes_mips((WlGxTexFormat)o->format, o->width, o->height,
                                                                     o->mips != 0 ? o->mips : 1u));
        }
    }
    if (d->indexed_vertices != g_indexed_seen) {
        g_indexed_seen = d->indexed_vertices;
        for (k = 0; k < 12; k++) {
            if (d->layout.indexed >> k & 1u) {
                // (the mesh's vertices 0..VERTS-1: the last element's first two words at most, the arrays of one
                // vertex's words sharing their memory)
                region_add(d->arrays[k], (size_t)d->array_strides[k] * (VERTS - 1u) + 8u);
            }
        }
    }
}

// a live target's picture: GX copies into it again in its order, after the reads queued before
static bool live_target(const uint8_t *p) {
    unsigned i;

    for (i = 0; i < D3D8_TARGETS; i++) {
        if (g_dev->x.targets[i].memory != NULL && (const uint8_t *)g_dev->x.targets[i].memory == p) {
            return true;
        }
    }
    return false;
}

// the frame before's regions whose bytes changed since its draws read them (live targets aside)
static uint32_t regions_changed(uint32_t *checked) {
    const Region *r = g_regions[g_cur ^ 1u];
    uint32_t i, n = 0, count = g_counts[g_cur ^ 1u];

    *checked = 0;
    for (i = 0; i < count; i++) {
        if (live_target(r[i].p)) {
            continue;
        }
        (*checked)++;
        if (memcmp(r[i].p, r[i].copy, r[i].bytes) != 0) {
            fprintf(stderr, "region %u (%p, %u bytes) changed while GX was behind\n", (unsigned)i,
                    (const void *)r[i].p, (unsigned)r[i].bytes);
            n++;
        }
    }
    return n;
}

// ---- the guest's memory, under a page-granular write watch (test_d3d8_retire.c's) ----

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t fake_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    return arena_ptr(NULL, va, bytes) != NULL ? g_now : 0u;
}

static bool fake_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    uint32_t p;

    (void)ctx;
    if (stamp == 0 || arena_ptr(NULL, va, bytes) == NULL) {
        return true;
    }
    for (p = (va - BASE) / 4096u; p <= (va - BASE + bytes - 1u) / 4096u; p++) {
        if (g_page_epoch[p] > stamp) {
            return true;
        }
    }
    return false;
}

static void stored(uint32_t va, uint32_t bytes) {
    uint32_t i;

    for (i = 0; i < bytes; i += 4096u) {
        g_page_epoch[(va + i - BASE) / 4096u] = ++g_now;
    }
    g_page_epoch[(va + bytes - 1u - BASE) / 4096u] = ++g_now;
}

static void put32(uint32_t va, uint32_t v) {
    wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    put32(va, u);
}

// ---- the scene ----

// test_d3d8_vbcache.c's grid (v0 FLOAT3, v9 and v10 NORMSHORT2) at vb, at depth z0, a triangle list over it
static void grid(uint32_t vb, float z0, uint32_t scale) {
    uint32_t r, c, k = 0, va = vb;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++, va += STRIDE) {
            putf(va, -2.0f + 4.0f * (float)c / (COLS - 1));
            putf(va + 4, -1.5f + 3.0f * (float)r / (ROWS - 1));
            putf(va + 8, z0 + 4.0f * (float)r / (ROWS - 1));
            putf(va + 12, 0.0f);
            put32(va + 16, 0x1FFu << 11);
            wl_wr_le16(g_arena + (va + 20 - BASE), (uint16_t)(c * scale));
            wl_wr_le16(g_arena + (va + 22 - BASE), (uint16_t)(r * scale));
            wl_wr_le16(g_arena + (va + 24 - BASE), (uint16_t)(c * scale / 2u));
            wl_wr_le16(g_arena + (va + 26 - BASE), (uint16_t)(r * scale / 2u));
        }
    }
    for (r = 0; r + 1 < ROWS; r++) {
        for (c = 0; c + 1 < COLS; c++) {
            uint16_t a = (uint16_t)(r * COLS + c), b = (uint16_t)(a + 1), d = (uint16_t)(a + COLS), e = (uint16_t)(d + 1);
            const uint16_t tri[6] = {a, b, d, b, e, d};
            uint32_t i;

            for (i = 0; i < 6; i++, k++) {
                wl_wr_le16(g_arena + (IB - BASE) + 2u * k, tri[i]);
            }
        }
    }
    stored(vb, VERTS * STRIDE);
}

// texture 0's texels: a gradient in `argb`'s hue, stored as the guest does (the watch sees it)
static void fill(uint32_t argb) {
    uint32_t i;

    for (i = 0; i < TEX_BYTES; i += 4u) {
        put32(TEX + i, (argb & 0xFF000000u) | ((argb & 0xFFFFFFu) ^ (i >> 4 & 0x3Fu) * 0x010101u));
    }
    stored(TEX, TEX_BYTES);
}

enum { FVF_RHW = 0x004 | 0x040 | 0x100 }; // XYZRHW, DIFFUSE, TEX1: 28 bytes

// a white quad (x0, y0)-(x1, y1), its coordinates 0..s by 0..t (its vertices at QV + 0x80 * slot)
static void quad(unsigned slot, float x0, float y0, float x1, float y1, float s, float t) {
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, s, 0}, {x0, y1, 0, t}, {x1, y1, s, t}};
    uint32_t va = QV + 0x80u * slot, at = va;
    unsigned k;

    for (k = 0; k < 4; k++, at += 28u) {
        putf(at, v[k][0]);
        putf(at + 4, v[k][1]);
        putf(at + 8, 0.5f * 16777215.0f);
        putf(at + 12, 1.0f);
        put32(at + 16, 0xFFFFFFFFu);
        putf(at + 20, v[k][2]);
        putf(at + 24, v[k][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

static void texture0(void) {
    WlD3d8Image im;

    memset(&im, 0, sizeof im);
    im.key = 0x1000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 7u << 20 | 7u << 24; // swizzled A8R8G8B8, 128 x 128
    wl_d3d8_set_texture(g_dev, 0, &im);
}

// the linear A8R8G8B8 target at RT, w x w (pitch w * 4, a multiple of 64)
static void target_image(uint32_t w, WlD3d8Image *im) {
    memset(im, 0, sizeof *im);
    im->key = 0x2000u;
    im->data_va = RT;
    im->format = 0x2u << 4 | 0x12u << 8 | 1u << 16;
    im->size = (w - 1u) | (w - 1u) << 12 | (w * 4u / 64u - 1u) << 24;
}

// test_d3d8_vbcache.c's transform: a vertex program's perspective (test_d3d8_vsh.c's c[0..3], the scene's before the
// xi trim) as the fixed function's projection, its transpose; the world and view the identity
static void constants(void) {
    const float q = 100.0f / 99.9f, s = 0.2f, k = 0.98f, dx = 0.3f, dz = 0.5f;
    const float m[4][4] = {{k, 0, s, dx}, {0, 1, 0, 0}, {-s * q, 0, k * q, (dz - 0.1f) * q}, {-s, 0, k, dz}};
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float p[16];
    unsigned r, c;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            p[4 * c + r] = m[r][c];
        }
    }
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 6, ident);
    wl_d3d8_set_transform(g_dev, 1, p);
}

static void begin(bool overlap_old) {
    static const uint32_t decl[] = {0x20000000u, 0x40320000u | 0, 0x40120000u | 1, 0x40160000u | 2,
                                    0x40210000u | 9, 0x40210000u | 10, 0xFFFFFFFFu};
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    uint32_t s;

    g_arena = calloc(1, ARENA);
    g_gpu = aligned_alloc(32, 4u << 20);
    memset(g_page_epoch, 0, sizeof g_page_epoch);
    g_now = 1;
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_set_stalled(false);
    wl_gxsoft_attach(&soft);
    wl_d3d8_set_overlap_old(overlap_old);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.mem.watch = fake_watch;
    cfg.mem.written = fake_written;
    cfg.arena = g_gpu;
    cfg.arena_bytes = 4u << 20;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_keep_frames(g_dev, true);
    wl_d3d8_set_vbcache(g_dev, 12u); // (one mesh's arrays, 12 KB, fit; two do not)
    grid(VB, 4.0f, 1000u);
    grid(VB2, 5.0f, 800u);
    g_vs = NULL;
    (void)wl_d3d8_create_vertex_shader(g_dev, decl, sizeof decl / sizeof decl[0], NULL, 0, &g_vs);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    for (s = 0; s < 3; s++) {
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLOROP, s == 0 ? 4u : 1u); // MODULATE, DISABLE
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG1, 2);             // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG2, 0);             // DIFFUSE
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_TEXCOORDINDEX, s % 2u);
    }
    wl_host_gx_direct_hook(on_draw, NULL);
    g_indexed_seen = wl_host_gx_direct()->indexed_vertices;
}

static void end(void) {
    wl_host_gx_direct_hook(NULL, NULL);
    regions_clear(0);
    regions_clear(1);
    wl_host_gx_set_stalled(false);
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    wl_d3d8_delete_vertex_shader(g_dev, g_vs);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_overlap_old(false);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    free(g_gpu);
    g_arena = NULL;
    g_gpu = NULL;
}

// frame f's processor work: the target drawn (its size every other frame another: made again), texture 0 made again,
// two meshes drawn, A's bytes changed at frames 3 and 5 (its arrays, drawn the frame before, given up), B made when
// there is room (the vertex buffers' arrays' budget holds one mesh's), then two quads
static void frame_draws(uint32_t f) {
    static const uint32_t colours[FRAMES] = {0xFFC02010u, 0xFF10C020u, 0xFF2010C0u,
                                             0xFFC0C010u, 0xFF10C0C0u, 0xFFC010C0u};
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8Image rt;
    uint32_t tw = f & 1u ? 32u : 64u;

    target_image(tw, &rt);
    wl_d3d8_set_render_target(g_dev, &rt, NULL);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, colours[(f + 3u) % FRAMES], 1.0f, 0);
    wl_d3d8_set_texture(g_dev, 0, NULL);
    quad(0, 4, 4, (float)tw - 4.0f, (float)tw / 2.0f, 1, 1); // (white over part of it)
    wl_d3d8_set_render_target(g_dev, NULL, NULL);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF000000u, 1.0f, 0);
    fill(colours[f]);
    if (f == 3u || f == 5u) {
        grid(VB, 4.0f + (float)f * 0.25f, 1000u - f * 50u); // (mesh A's bytes changed: its arrays given up)
    }
    texture0();
    wl_d3d8_set_vertex_shader(g_dev, g_vs);
    wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
    constants();
    wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
    wl_d3d8_set_stream_source(g_dev, 0, VB2, STRIDE); // (mesh B: made once there is room, A's given up)
    wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
    quad(1, 20, 300, 148, 428, 1, 1);
    wl_d3d8_set_texture(g_dev, 0, &rt);
    quad(2, 200, 300, 200.0f + 2.0f * (float)tw, 300.0f + 2.0f * (float)tw, (float)tw, (float)tw); // (texels)
}

// FRAMES frames; with `behind`, the host's GX a frame behind: stalled at each frame's end (the frame not retired, none
// of its fences passed) and caught up only once the next frame's processor work is done, the bytes the frame's draws
// read checked then: what GX catching up reads
static enum greatest_test_res run(bool overlap_old, bool behind, uint8_t (*pictures)[W * H * 4]) {
    WlD3d8DrawStats st;
    WlGxStats gs0, gs1;
    uint32_t f, checked, syncs0;

    begin(overlap_old);
    regions_clear(0);
    regions_clear(1);
    g_cur = 0;
    g_read_lost = 0;
    wl_gx_stats(&gs0);
    syncs0 = wl_host_gx_state()->sync_calls;
    for (f = 0; f < FRAMES; f++) {
        frame_draws(f); // (recorded into g_regions[g_cur])
        if (behind) {
            if (f != 0) {
                ASSERT_EQ(0u, regions_changed(&checked));
                ASSERT(checked >= 2u); // (texture 0's copy, the mesh's arrays, the target's picture made again)
                wl_host_gx_set_stalled(false); // (GX past the frame before)
            }
            regions_clear(g_cur ^ 1u);
            g_cur ^= 1u;
            wl_host_gx_set_stalled(true); // (GX not done with this frame at its present)
        }
        wl_d3d8_present(g_dev);
        ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, pictures[f], W, H));
    }
    ASSERT_EQ(0u, g_read_lost);
    wl_gx_stats(&gs1);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT(st.vbc_draws >= 2u); // (the mesh drawn from its arrays)
    ASSERT(st.textures_remade >= FRAMES - 1u);
    if (!overlap_old) {
        // (overlapped: no frame's end, nor anything else, waited for GX)
        ASSERT_EQ(gs0.gpu_waits, gs1.gpu_waits);
        ASSERT_EQ(syncs0, wl_host_gx_state()->sync_calls);
    } else {
        ASSERT_EQ(gs0.gpu_waits + FRAMES, gs1.gpu_waits); // (each frame's end, the way before)
    }
    end();
    PASS();
}

TEST the_frames_overlap_and_draw_as_before(void) {
    uint32_t f;

    CHECK_CALL(run(true, false, g_pictures[0]));
    CHECK_CALL(run(false, false, g_pictures[1]));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_MEM_EQ(g_pictures[0][f], g_pictures[1][f], sizeof g_pictures[0][f]);
    }
    PASS();
}

TEST nothing_a_frame_read_changes_while_gx_is_a_frame_behind(void) {
    uint32_t f, lit = 0, i;

    CHECK_CALL(run(true, false, g_pictures[1]));
    CHECK_CALL(run(false, true, g_pictures[0]));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_MEM_EQ(g_pictures[1][f], g_pictures[0][f], sizeof g_pictures[0][f]);
    }
    for (i = 0; i < (uint32_t)W * H; i++) {
        const uint8_t *p = &g_pictures[0][FRAMES - 1][4 * i];
        lit += (p[0] | p[1] | p[2]) != 0 ? 1u : 0u;
    }
    ASSERT(lit > 20000u); // (the mesh and both quads drawn)
    PASS();
}

SUITE(d3d8_overlap) {
    RUN_TEST(the_frames_overlap_and_draw_as_before);
    RUN_TEST(nothing_a_frame_read_changes_while_gx_is_a_frame_behind);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_overlap);
    GREATEST_MAIN_END();
}
