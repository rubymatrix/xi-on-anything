// SPDX-License-Identifier: MIT
// drawoh3: the work of a draw that an earlier one already did not done again (draw.c: no scratch cleared that the draw
// does not read, a draw's 16-bit indices put in order two pairs at a time and only copied where dlist.c knows their
// range; vbcache.c: a key's elements found in one pass over the declaration, hashed and compared as far as they go)
// gives GX what the way before gave it (the switch d3d8drawoh3old: wl_d3d8_set_drawoh3_old): every frame and the
// vertices GX took last to the bit, the same draws from the arrays and display lists. A synthetic scene (test_d3d8_dlist.c's
// grid) drawn by the fixed function from the arrays, then by the fixed function pre-transformed from the same indices
// (dlist.c's range known: copied), and short strips, fans and lists of every count from 1 to 11 whose smallest and
// largest index come last, first or between. (xi trim: the grid was drawn by a vertex program, bench_vsh_programs.inc's
// rigid one, and a skinned weights grid had a test of its own; the device makes no vertex program now.)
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

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480, VB = BASE + 0x1000u, IB = BASE + 0x40000u };
enum { SHORT_IB = BASE + 0x70000u, SHORTS = 11, SHORT_STRIDE = 0x40u, SCREEN = BASE + 0x78000u, SCREEN_STRIDE = 20 };
enum { COLS = 24, ROWS = 18, INDICES = (COLS - 1) * (ROWS - 1) * 6, STRIDE = 32, KEPT = 64, FRAMES = 8 };
enum { RIGID = 0 }; // (the scene: the only one now)

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4];
static uint8_t g_vertex_arena[256u << 10] __attribute__((aligned(32)));
static WlD3d8Device *g_dev;

// a run's frames and the vertices GX took last in each, as hashes; the pixels lit in each
typedef struct Run {
    uint64_t frame[FRAMES], kept[FRAMES], took; // (took: every primitive's kind, count and vertices as GX took them)
    uint32_t prims;
    uint32_t lit[FRAMES];
    WlD3d8DrawStats st;
    WlGxDirectStats gx;
} Run;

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

// the grid's triangle list (row r's quads at 6 * (COLS - 1) * r)
static void indices(void) {
    uint32_t q, k = 0;

    for (q = 0; q < (COLS - 1) * (ROWS - 1); q++) {
        const uint16_t a = (uint16_t)(q / (COLS - 1) * COLS + q % (COLS - 1)), b = (uint16_t)(a + 1);
        const uint16_t d = (uint16_t)(a + COLS), e = (uint16_t)(d + 1);
        const uint16_t tri[6] = {a, b, d, b, e, d};
        uint32_t i;

        for (i = 0; i < 6; i++, k++) {
            wl_wr_le16(g_arena + (IB - BASE) + 2u * k, tri[i]);
        }
    }
}

// short draws' indices: draw n (1..SHORTS) of n indices about vertex 5 COLS + 3 n, its largest last for n % 3 == 0,
// its smallest last for n % 3 == 1, both between for the rest
static void short_indices(void) {
    uint32_t n, i;

    for (n = 1; n <= SHORTS; n++) {
        const uint32_t at = SHORT_IB + (n - 1u) * SHORT_STRIDE, mid = 5u * COLS + 3u * n;

        for (i = 0; i < n; i++) {
            uint32_t v = mid + (i & 1u ? i : COLS + i);

            v = i + 1u == n && n % 3u == 0 ? mid + 2u * COLS + 9u : v;
            v = i + 1u == n && n % 3u == 1 ? mid - 2u * COLS : v;
            v = i == n / 2u && n % 3u == 2 ? mid - COLS - 1u : v;
            wl_wr_le16(g_arena + (at - BASE) + 2u * i, (uint16_t)v);
        }
    }
}

// the grid's vertices on the screen for the fixed function (XYZRHW, DIFFUSE): 24 pixels apart, each its own colour
static void screen_grid(void) {
    uint32_t r, c, va = SCREEN;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++, va += SCREEN_STRIDE) {
            putf(va, 24.0f + 24.0f * (float)c);
            putf(va + 4, 24.0f + 24.0f * (float)r);
            putf(va + 8, 0.5f);
            putf(va + 12, 1.0f);
            wl_wr_le32(g_arena + (va + 16 - BASE), 0xFF000000u | (r * COLS + c) * 0x9E3779u);
        }
    }
}

// test_d3d8_vbcache.c's grid: v0 FLOAT3, v9 and v10 NORMSHORT2
static void rigid_grid(void) {
    uint32_t r, c, va = VB;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++, va += STRIDE) {
            putf(va, -2.0f + 4.0f * (float)c / (COLS - 1));
            putf(va + 4, -1.5f + 3.0f * (float)r / (ROWS - 1));
            putf(va + 8, 4.0f + 4.0f * (float)r / (ROWS - 1));
            putf(va + 12, 0.0f);
            wl_wr_le32(g_arena + (va + 16 - BASE), 0x1FFu << 11);
            wl_wr_le16(g_arena + (va + 20 - BASE), (uint16_t)(c * 1000u));
            wl_wr_le16(g_arena + (va + 22 - BASE), (uint16_t)(r * 1000u));
            wl_wr_le16(g_arena + (va + 24 - BASE), (uint16_t)(c * 500u));
            wl_wr_le16(g_arena + (va + 26 - BASE), (uint16_t)(r * 500u));
        }
    }
}

// test_d3d8_dlist.c's transform: the program's perspective as the fixed function's projection (its transpose)
static void rigid_constants(unsigned f) {
    const float q = 100.0f / 99.9f, s = 0.2f + 0.01f * (float)f, k = 0.98f, dx = 0.3f, dz = 0.5f;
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

// FRAMES frames of `scene` (the switch d3d8drawoh3old `old`) into *r: the grid by the fixed function (from the arrays after
// its first frames), the grid's indices again by the fixed function (pre-transformed positions: the processor's), then
// each short draw as a strip, a fan, a list and a line strip by the fixed function
static void frames(unsigned scene, bool old, Run *r) {
    static const uint32_t rdecl[] = {0x20000000u,     0x40320000u | 0,  0x40120000u | 1, 0x40160000u | 2,
                                     0x40210000u | 9, 0x40210000u | 10, 0xFFFFFFFFu};
    static const uint32_t prims[] = {6, 7, 5, 4};
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8VertexShader *vs = NULL;
    uint32_t f, i, n, k;

    (void)scene;
    memset(r, 0, sizeof *r);
    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.mem.watch = arena_watch;
    cfg.mem.written = arena_written;
    cfg.vertex_arena = g_vertex_arena;
    cfg.vertex_arena_bytes = sizeof g_vertex_arena;
    wl_d3d8_set_drawoh3_old(old);
    (void)wl_d3d8_create(&cfg, &g_dev);
    (void)wl_d3d8_create_vertex_shader(g_dev, rdecl, 7u, NULL, 0, &vs);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 2);   // SELECTARG1
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 0); // DIFFUSE
    rigid_grid();
    screen_grid();
    indices();
    short_indices();
    g_into = r;
    wl_host_gx_direct_hook(take, NULL);
    for (f = 0; f < FRAMES; f++) {
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        wl_d3d8_set_vertex_shader(g_dev, vs);
        wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
        rigid_constants(f);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
        // (the fixed function's: the grid on the screen, the processor's draws)
        wl_d3d8_set_vertex_shader(g_dev, NULL);
        wl_d3d8_set_fvf(g_dev, 0x004 | 0x040);
        wl_d3d8_set_stream_source(g_dev, 0, SCREEN, SCREEN_STRIDE);
        wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
        for (n = 1; n <= SHORTS; n++) {
            for (k = 0; k < sizeof prims / sizeof prims[0]; k++) {
                wl_d3d8_draw_indexed_vertices(g_dev, prims[k], n, SHORT_IB + (n - 1u) * SHORT_STRIDE);
            }
        }
        r->kept[f] = hash(wl_host_gx_direct()->vertices, KEPT * sizeof(WlGxDirectVertex));
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
        r->frame[f] = hash(g_frame, sizeof g_frame);
        for (i = 0; i < (uint32_t)W * H; i++) {
            r->lit[f] += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
        }
    }
    g_into = NULL;
    wl_d3d8_draw_stats(g_dev, &r->st);
    wl_gx_direct_stats(&r->gx);
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    wl_d3d8_delete_vertex_shader(g_dev, vs);
    wl_d3d8_destroy(g_dev);
    wl_d3d8_set_drawoh3_old(false);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static enum greatest_test_res same_runs(const Run *a, const Run *b) {
    unsigned f;

    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ_FMT((unsigned long long)a->frame[f], (unsigned long long)b->frame[f], "%llx");
        ASSERT_EQ_FMT((unsigned long long)a->kept[f], (unsigned long long)b->kept[f], "%llx");
        ASSERT(b->lit[f] > 1000u);
    }
    ASSERT_EQ_FMT((unsigned long long)a->took, (unsigned long long)b->took, "%llx");
    ASSERT_EQ(a->prims, b->prims);
    ASSERT(b->prims > 0u);
    ASSERT_EQ(a->gx.draws, b->gx.draws);
    ASSERT_EQ(a->gx.vertices, b->gx.vertices);
    ASSERT_EQ(a->gx.list_calls, b->gx.list_calls);
    ASSERT_EQ(a->st.vbc_draws, b->st.vbc_draws);
    ASSERT_EQ(a->st.ska_draws, b->st.ska_draws);
    ASSERT_EQ(a->st.dl_known, b->st.dl_known);
    ASSERT_EQ(a->st.dl_calls, b->st.dl_calls);
    ASSERT_EQ(a->st.dl_made, b->st.dl_made);
    PASS();
}

static Run g_off, g_on;

TEST rigid_frames_the_same_as_before(void) {
    frames(RIGID, true, &g_off);
    frames(RIGID, false, &g_on);
    CHECK_CALL(same_runs(&g_off, &g_on));
    // (the grid from the arrays and its list called; its indices known for the fixed function's draw of them too)
    ASSERT(g_on.st.vbc_draws >= FRAMES - 2u);
    ASSERT(g_on.st.dl_calls >= FRAMES - 3u);
    ASSERT(g_on.st.dl_known >= 2u * (FRAMES - 3u));
    PASS();
}

SUITE(d3d8_drawoh3) {
    RUN_TEST(rigid_frames_the_same_as_before);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_drawoh3);
    GREATEST_MAIN_END();
}
