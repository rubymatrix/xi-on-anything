// SPDX-License-Identifier: MIT
// Vertex buffers converted once into GX's arrays (vbcache.c): a static mesh that needs nothing of the processor at each
// vertex (the fixed function's, unlit, through GX's transform unit: its colour the current one, its coordinates two
// sets as fetched; xi trim: bench_vsh_programs.inc's rigid program before, through the same clip space, its
// coordinates GX's texgen's from v4 and v5) is drawn from arrays by index from its second draw on, and draws what the way before
// draws (wl_d3d8_set_vbcache(dev, 0)) to the bit; bytes stored into the buffer (seen by the write watch) or under a
// Lock (wl_d3d8_invalidate) are drawn at the next frame; without a watch, or with a budget too small, nothing is kept.
// The arrays' region from the heap (no arena given) or a vertex arena of the device's (WlD3d8Config.vertex_arena).
// The write watch is the test's: every store the test makes counts against every stamp. Drawn by wl/gxsoft.
// vbmem: with a device arena that has room to spare, a frame beyond the budget is lent a piece of it (drawn from arrays
// whole, as before to the bit), given back for a texture's room before any texture (and not lent again for a while);
// with the switch d3d8vbmemold none is lent.
// vbroom: a buffer drawn in two passes that read other registers keeps each register's words once (columns shared by
// the passes' entries), drawn as before to the bit, its bytes stored into made again as the new words; with the switch
// d3d8vbroomold each entry's words its own.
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
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480, VB = BASE + 0x1000u, IB = BASE + 0x40000u };
enum { TEX = BASE + 0x60000u, COLS = 24, ROWS = 18, INDICES = (COLS - 1) * (ROWS - 1) * 6, STRIDE = 32 };

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4], g_before[W * H * 4];
static WlD3d8Device *g_dev;
static WlD3d8VertexShader *g_vs;
static uint32_t g_stores; // the test's stores to the arena the watch has seen
static bool g_varena;     // the device given a vertex arena of its own (else its arrays' region from the heap)
static uint8_t g_vertex_arena[64u << 10] __attribute__((aligned(32)));
static uint32_t g_varena_bytes = sizeof g_vertex_arena; // (the part of it given)
static uint32_t g_darena_bytes; // (vbmem) a device arena of this size (textures, the arrays' lent piece); 0: none
static void *g_darena;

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

// test_d3d8_vsh.c's grid: v0 FLOAT3 (z from z0 to z0 + 4 down the rows), v9 and v10 NORMSHORT2 (c, r times `scale`,
// coordinate sets 0 and 1; v4 and v5 the program's); a triangle list over it
static void grid(float z0, uint32_t scale) {
    uint32_t r, c, k = 0, va = VB;

    for (r = 0; r < ROWS; r++) {
        for (c = 0; c < COLS; c++, va += STRIDE) {
            putf(va, -2.0f + 4.0f * (float)c / (COLS - 1));
            putf(va + 4, -1.5f + 3.0f * (float)r / (ROWS - 1));
            putf(va + 8, z0 + 4.0f * (float)r / (ROWS - 1));
            putf(va + 12, 0.0f);
            wl_wr_le32(g_arena + (va + 16 - BASE), 0x1FFu << 11);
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
}

// the program's c[0..3] perspective (test_d3d8_vsh.c's), as the fixed function's: the projection its transpose (D3D's
// row vectors), the world and view the identity, so that the clip-space position is the program's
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

// a device with the mesh's fixed-function declaration, the cache's budget `kb` (0: off), the write watch the test's or
// none, a checker texture on stages 0..2 (each times the one before; stage 2 of coordinate set 0), the depth test on
static void begin(uint32_t kb, bool watch) {
    static const uint32_t decl[] = {0x20000000u, 0x40320000u | 0, 0x40120000u | 1, 0x40160000u | 2,
                                    0x40210000u | 9, 0x40210000u | 10, 0xFFFFFFFFu};
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8Image im;
    uint32_t i, s;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    if (watch) {
        cfg.mem.watch = arena_watch;
        cfg.mem.written = arena_written;
    }
    if (g_varena) {
        cfg.vertex_arena = g_vertex_arena;
        cfg.vertex_arena_bytes = g_varena_bytes;
    }
    if (g_darena_bytes != 0) {
        g_darena = aligned_alloc(32, g_darena_bytes);
        cfg.arena = g_darena;
        cfg.arena_bytes = g_darena != NULL ? g_darena_bytes : 0u;
    }
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_vbcache(g_dev, kb);
    g_vs = NULL;
    (void)wl_d3d8_create_vertex_shader(g_dev, decl, sizeof decl / sizeof decl[0], NULL, 0, &g_vs);
    wl_d3d8_set_vertex_shader(g_dev, g_vs);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203u); // LESSEQUAL
    // (a 4 x 4 A8R8G8B8 checker, swizzled or not: every texel its own colour)
    for (i = 0; i < 16; i++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * i, 0xFF000000u | (i * 0x0F3355u & 0xFFFFFFu) | 0x202020u);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    for (s = 0; s < 3; s++) {
        wl_d3d8_set_texture(g_dev, s, &im);
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_COLORARG2, s == 0 ? 0u : 1u); // DIFFUSE, CURRENT
        wl_d3d8_set_texture_stage_state(g_dev, s, WL_D3D8_TSS_TEXCOORDINDEX, s % 2u);
    }
}

static void end(void) {
    wl_d3d8_set_vertex_shader(g_dev, NULL);
    wl_d3d8_delete_vertex_shader(g_dev, g_vs);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
    free(g_darena);
    g_darena = NULL;
}

static bool g_two; // each frame draws the mesh and then its rows from the second on again (another span of vertices)
static uint32_t g_two_times = 1; // (vbroom) the second span's draws a frame
static bool g_pass2; // (vbroom) each frame draws the mesh again with stage 1 off (coordinate 1 not read: v0 and v4)

// a frame of the mesh (its constants set, the back buffer cleared) into g_frame
static void frame(void) {
    constants();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
    if (g_two) {
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 8u); // ALWAYS: the second over the first
        wl_d3d8_set_stream_source(g_dev, 0, VB + COLS * STRIDE, STRIDE);
        for (uint32_t k = 0; k < g_two_times; k++) {
            wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES - (COLS - 1) * 6, IB);
        }
        wl_d3d8_set_stream_source(g_dev, 0, VB, STRIDE);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203u);
    }
    if (g_pass2) {
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 8u); // ALWAYS: the second over the first
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 1); // DISABLE
        wl_d3d8_draw_indexed_vertices(g_dev, 5, INDICES, IB);
        wl_d3d8_set_texture_stage_state(g_dev, 1, WL_D3D8_TSS_COLOROP, 4);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203u);
    }
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

// pixels of g_frame that differ from g_before, and those lit (not the clear's black)
static uint32_t differing(uint32_t *lit) {
    uint32_t i, n = 0;

    *lit = 0;
    for (i = 0; i < (uint32_t)W * H; i++) {
        n += memcmp(&g_frame[4 * i], &g_before[4 * i], 3) != 0 ? 1u : 0u;
        *lit += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
    }
    return n;
}

// the way before's picture of the mesh (grid(z0, scale)) into g_before
static void before(float z0, uint32_t scale) {
    begin(0, true);
    grid(z0, scale);
    frame();
    memcpy(g_before, g_frame, sizeof g_frame);
    end();
}

TEST a_static_mesh_is_drawn_from_arrays_as_before(bool varena) {
    WlD3d8DrawStats st;
    uint32_t lit, f;

    g_varena = varena;
    before(4.0f, 1000u);
    begin(256u, true);
    grid(4.0f, 1000u);
    for (f = 0; f < 4; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
        ASSERT(lit > 5000u);
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(4u, st.vbc_asked);
    ASSERT_EQ(1u, st.vbc_seen);
    ASSERT_EQ(1u, st.vbc_made);
    ASSERT_EQ(3u, st.vbc_draws);
    // (xi vbcdyn: the first frame's draw, its buffer first seen, from arrays made for the frame: its references too)
    ASSERT_EQ(1u, st.dyn_draws);
    ASSERT_EQ(1u, st.dyn_why[WL_D3D8_VBCMISS_FIRST]);
    ASSERT_EQ(1u, st.vbc_miss[WL_D3D8_VBCMISS_FIRST]);
    ASSERT_EQ(4u * INDICES, st.vbc_refs);
    ASSERT_EQ(0u, st.vbc_changed);
    end();
    g_varena = false;
    PASS();
}

// bytes stored into the buffer between frames (the watch sees them, or a Lock says so): the next frame draws them
static enum greatest_test_res changed_bytes_drawn(bool lock) {
    WlD3d8DrawStats st;
    uint32_t lit, f;

    before(6.0f, 700u);
    begin(256u, true);
    grid(4.0f, 1000u);
    for (f = 0; f < 3; f++) {
        frame();
    }
    ASSERT(differing(&lit) > 1000u); // (the old mesh: another picture)
    grid(6.0f, 700u);
    if (lock) {
        wl_d3d8_invalidate(g_dev, VB, ROWS * COLS * STRIDE); // (the watch saw nothing)
    } else {
        g_stores++;
    }
    for (f = 0; f < 4; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
        ASSERT(lit > 5000u);
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.vbc_changed);
    ASSERT_EQ(2u, st.vbc_made); // (made again once seen unchanged)
    ASSERT_EQ(2u + 3u, st.vbc_draws); // (frame 4 found them changed: seen again, made at frame 5)
    end();
    PASS();
}

TEST bytes_the_watch_saw_stored_are_drawn_at_the_next_frame(void) {
    CHECK_CALL(changed_bytes_drawn(false));
    PASS();
}

TEST bytes_under_a_lock_are_drawn_at_the_next_frame(void) {
    CHECK_CALL(changed_bytes_drawn(true));
    PASS();
}

TEST nothing_is_kept_without_a_watch_or_room(void) {
    WlD3d8DrawStats st;
    uint32_t lit, f, pass;

    before(4.0f, 1000u);
    for (pass = 0; pass < 2; pass++) {
        // (no watch; then a budget of 1 KB, under the mesh's arrays' 12 KB)
        begin(pass == 0 ? 256u : 1u, pass != 0);
        grid(4.0f, 1000u);
        for (f = 0; f < 3; f++) {
            frame();
            ASSERT_EQ(0u, differing(&lit));
        }
        wl_d3d8_draw_stats(g_dev, &st);
        ASSERT_EQ(0u, st.vbc_draws);
        ASSERT_EQ(0u, st.vbc_made);
        ASSERT_EQ(pass == 0 ? 0u : 3u, st.vbc_asked);
        end();
    }
    PASS();
}

// a budget that holds one of a frame's two spans: the other drawn as before at each frame, the first's arrays not
// given up for it (made once, not again at every draw)
TEST a_frame_beyond_the_budget_draws_the_rest_as_before(void) {
    WlD3d8DrawStats st;
    uint32_t lit, f;

    g_two = true;
    before(4.0f, 1000u);
    begin(20u, true); // (the whole mesh's arrays 12096 bytes, the other span's 11424)
    grid(4.0f, 1000u);
    for (f = 0; f < 6; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(1u, st.vbc_made);
    ASSERT_EQ(5u, st.vbc_draws);
    ASSERT_EQ(0u, st.vbc_evicted);
    end();
    g_two = false;
    PASS();
}

// vbmem: a vertex arena that holds one of a frame's two spans and a device arena with room to spare: the other's arrays
// in a piece the arena lends (both drawn from arrays, as before to the bit); a texture's ask the arena holds only
// without the piece has it given back (no texture given back), the other span drawn as before from then on; with the
// switch d3d8vbmemold nothing is lent
TEST a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture(bool old) {
    WlD3d8DrawStats st;
    WlD3d8MemoryStats ms;
    uint32_t lit, f;
    void *p, *fill;

    g_two = true;
    before(4.0f, 1000u);
    g_varena = true;
    g_varena_bytes = 16u << 10; // (the whole mesh's arrays 12096 bytes, the other span's 11424)
    g_darena_bytes = (uint32_t)(D3D8_VBC_LEND_KB + D3D8_LEND_MARGIN_KB + 512u) << 10;
    wl_d3d8_set_vbmem_old(old);
    begin(64u, true);
    grid(4.0f, 1000u);
    for (f = 0; f < 6; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
        ASSERT(lit > 5000u);
        if (f == 0) {
            // (the checker made at the first frame: its textures settled, as a level's are D3D8_LEND_SETTLE_FRAMES on)
            g_dev->lend_tex_made = g_dev->dstats.textures_made - g_dev->dstats.textures_remade;
            g_dev->lend_tex_frame = g_dev->frame - D3D8_LEND_SETTLE_FRAMES;
        }
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 1u : 2u, st.vbc_made);
    ASSERT_EQ(old ? 5u : 10u, st.vbc_draws);
    ASSERT_EQ(old ? 0u : 1u, st.vbc_lends);
    ASSERT_EQ(old ? 0u : (uint32_t)D3D8_VBC_LEND_ROOM_KB, st.vbc_lent_kb); // (vbroom: the smaller piece)
    ASSERT_EQ(0u, st.vbc_evicted);
    // (the arena's free memory taken, then a texture's room at a later draw: had with the lent piece given back, no
    // texture given back; the last draw read from the piece)
    g_dev->draw++;
    wl_d3d8_memory_stats(g_dev, &ms);
    fill = d3d8_mem_get(g_dev, ms.largest_free, false);
    ASSERT(fill != NULL);
    p = d3d8_mem_get(g_dev, 512u << 10, false);
    ASSERT_EQ(old, p == NULL);
    d3d8_mem_put(g_dev, p);
    d3d8_mem_put(g_dev, fill);
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 0u : 1u, st.vbc_lent_back);
    ASSERT_EQ(0u, st.vbc_lent_kb);
    ASSERT_EQ(old ? 1u : 0u, st.textures_evicted); // (the switch: the checker given back, and no room still)
    for (f = 0; f < 3; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(old ? 1u : 2u, st.vbc_made); // (the other span not lent again for a while: drawn as before)
    ASSERT_EQ(old ? 8u : 13u, st.vbc_draws);
    ASSERT_EQ(old ? 0u : 1u, st.vbc_lends);
    end();
    wl_d3d8_set_vbmem_old(false);
    g_two = false;
    g_varena = false;
    g_varena_bytes = sizeof g_vertex_arena;
    g_darena_bytes = 0;
    PASS();
}

// vbroom: the mesh and a second pass of it that reads v0 and v4 alone: their entries share the
// columns of v0 and v4 (made once), the frames as before to the bit; the buffer stored into: the first pass's entry
// finds the kept columns' words older than its fetch and makes new ones, the second's then takes them
TEST a_buffer_drawn_in_two_passes_keeps_its_words_once(bool old) {
    static uint8_t later[W * H * 4];
    WlD3d8DrawStats st;
    uint32_t lit, f;

    g_pass2 = true;
    before(6.0f, 700u);
    memcpy(later, g_before, sizeof later);
    before(4.0f, 1000u);
    wl_d3d8_set_vbroom_old(old);
    begin(256u, true);
    grid(4.0f, 1000u);
    for (f = 0; f < 4; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
        ASSERT(lit > 5000u);
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(2u, st.vbc_made);
    ASSERT_EQ(6u, st.vbc_draws);
    ASSERT_EQ(old ? 0u : 3u, st.vbr_col_made); // (v0, v4, v5)
    ASSERT_EQ(old ? 0u : 2u, st.vbr_col_shared); // (the second pass's v0 and v4)
    ASSERT_EQ(old ? 0u : 12096u >> 10, st.vbr_col_kb); // (432 vertices of 12 + 8 + 8 bytes)
    // (two frames of the first pass alone: it finds its bytes stored into, then makes its arrays while the second's
    // entry still holds the old columns; then both passes again)
    memcpy(g_before, later, sizeof g_before);
    grid(6.0f, 700u);
    g_stores++;
    g_pass2 = false;
    frame();
    frame();
    g_pass2 = true;
    for (f = 0; f < 3; f++) {
        frame();
        ASSERT_EQ(0u, differing(&lit));
        ASSERT(lit > 5000u);
    }
    wl_d3d8_draw_stats(g_dev, &st);
    ASSERT_EQ(2u, st.vbc_changed);
    ASSERT_EQ(4u, st.vbc_made);
    ASSERT_EQ(old ? 0u : 6u, st.vbr_col_made); // (the first pass's v0, v4 and v5 made anew)
    ASSERT_EQ(old ? 0u : 2u, st.vbr_col_newer); // (... its v0 and v4 found with the old words)
    ASSERT_EQ(old ? 0u : 4u, st.vbr_col_shared); // (the second pass's v0 and v4 taken from them)
    ASSERT_EQ(old ? 0u : 12096u >> 10, st.vbr_col_kb); // (the old columns freed)
    end();
    wl_d3d8_set_vbroom_old(false);
    g_pass2 = false;
    PASS();
}

// vbroom: a budget that holds one of a frame's two spans, the first drawn once a frame and the second three times: the
// second's arrays (three times the work spared for about the same bytes) take the first's room from the frame after
// both were seen, the first drawn as before from then on (to the bit either way); with the switch d3d8vbroomold the
// first keeps its arrays and the second is drawn as before at every frame
TEST arrays_drawn_more_take_the_room_of_those_drawn_less(bool old) {
    WlD3d8DrawStats st;
    uint32_t lit, f;

    g_two = true;
    g_two_times = 3;
    before(4.0f, 1000u);
    wl_d3d8_set_vbroom_old(old);
    begin(20u, true); // (the whole mesh's arrays 12096 bytes, the other span's 11424)
    grid(4.0f, 1000u);
    for (f = 0; f < 10; f++) {
        g_two_times = f < 3 ? 1u : 3u; // (the first's arrays made first, at the second frame)
        frame();
        ASSERT_EQ(0u, differing(&lit));
    }
    wl_d3d8_draw_stats(g_dev, &st);
    // (new: the first's at frames 2 to 4, given up at frame 4 for the second's third draw; the second's three a frame
    // from frame 5 on; old: the first's at frames 2 to 10)
    ASSERT_EQ(old ? 1u : 2u, st.vbc_made);
    ASSERT_EQ(old ? 9u : 3u + 6u * 3u, st.vbc_draws);
    ASSERT_EQ(old ? 0u : 1u, st.vbr_value_drops);
    end();
    wl_d3d8_set_vbroom_old(false);
    g_two_times = 1;
    g_two = false;
    PASS();
}

SUITE(d3d8_vbcache) {
    RUN_TEST1(a_static_mesh_is_drawn_from_arrays_as_before, false);
    RUN_TEST1(a_static_mesh_is_drawn_from_arrays_as_before, true);
    RUN_TEST(bytes_the_watch_saw_stored_are_drawn_at_the_next_frame);
    RUN_TEST(bytes_under_a_lock_are_drawn_at_the_next_frame);
    RUN_TEST(nothing_is_kept_without_a_watch_or_room);
    RUN_TEST(a_frame_beyond_the_budget_draws_the_rest_as_before);
    RUN_TEST1(a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture, false);
    RUN_TEST1(a_frame_beyond_the_budget_is_lent_room_given_back_for_a_texture, true);
    RUN_TEST1(a_buffer_drawn_in_two_passes_keeps_its_words_once, false);
    RUN_TEST1(a_buffer_drawn_in_two_passes_keeps_its_words_once, true);
    RUN_TEST1(arrays_drawn_more_take_the_room_of_those_drawn_less, false);
    RUN_TEST1(arrays_drawn_more_take_the_room_of_those_drawn_less, true);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_vbcache);
    GREATEST_MAIN_END();
}
