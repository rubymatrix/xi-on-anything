// SPDX-License-Identifier: MIT
// xbox/d3d8's device: a workload-shaped scene for the vertex fetch and GX's vertices (test_d3d8_fetch.c draws it with
// the fetch of before and the one of now and compares the pictures; bench_d3d8_fetch.c counts its instructions on
// ppc-be). A 16 x 16 grid (256 vertices) drawn as an indexed list (1350 indices) and an indexed strip (510), through
// the fixed function with a compressed declaration (FLOAT3 position, NORMPACKED3 normal, D3DCOLOR, SHORT2 texture
// coordinate), with a declaration of two streams (FLOAT3; D3DCOLOR and FLOAT2), an FVF with a normal, and
// pre-transformed vertices; a texture bound so that the coordinates are sent. Guest memory a flat little-endian arena.
// (xi trim: the compressed declaration's draws went through a vertex program, test_d3d8_device.c's g_clip_program;
// the device makes no program now, so they are the fixed function's, through the same world, view and projection.)
#ifndef XBOX_D3D8_TESTS_DEVICE_D3D8_FETCH_SCENE_H
#define XBOX_D3D8_TESTS_DEVICE_D3D8_FETCH_SCENE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

enum {
    FS_BASE = 0x10000u,
    FS_ARENA = 0x100000u,
    FS_GRID = 16,
    FS_VERTS = FS_GRID * FS_GRID,
    FS_LIST = (FS_GRID - 1) * (FS_GRID - 1) * 6,
    FS_VB_HALO = FS_BASE + 0x1000u,   // 24 bytes a vertex
    FS_VB_POS = FS_BASE + 0x4000u,    // 12
    FS_VB_CT = FS_BASE + 0x6000u,     // 12 (colour, two floats)
    FS_VB_FVF = FS_BASE + 0x8000u,    // 36
    FS_VB_RHW = FS_BASE + 0xC000u,    // 28
    FS_IB_LIST = FS_BASE + 0x10000u,
    FS_IB_STRIP = FS_BASE + 0x12000u,
    FS_TEX = FS_BASE + 0x14000u,
    FS_IB_SPARSE = FS_BASE + 0x16000u,
    FS_VB_SPARSE = FS_BASE + 0x20000u, // 24 bytes a vertex, 0..255 and FS_FAR..FS_FAR + 2
    FS_FAR = 3000,
    FS_RHW_VERTS = 64,
    FS_DRAWS = 6
};

static uint8_t *fs_arena;
static uint32_t fs_strip_count;
// (xi trim) the compressed declaration's projection: the program's c[0..3] as the fixed function's (x 0.4, y 0.4,
// z 0.1, w 1: orthographic, as the program's clip space was), and the other draws' perspective
static float fs_ortho[16], fs_persp[16];
static WlD3d8VertexShader *fs_vs_prog, *fs_vs_ff;

static inline void *fs_arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < FS_BASE || va - FS_BASE > FS_ARENA || bytes > FS_ARENA - (va - FS_BASE)) {
        return NULL;
    }
    return fs_arena + (va - FS_BASE);
}

static inline void fs_put32(uint32_t va, uint32_t v) {
    wl_wr_le32(fs_arena + (va - FS_BASE), v);
}

static inline void fs_putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    fs_put32(va, u);
}

static inline void fs_put16(uint32_t va, uint16_t v) {
    wl_wr_le16(fs_arena + (va - FS_BASE), v);
}

// the grid's vertex (x, y) of FS_GRID: a position on a slanted plane, a colour, a normal and coordinates of its own
static inline void fs_grid(int x, int y, float p[3], uint32_t *argb, uint32_t *packed, int16_t st[2]) {
    int nx = (x * 37 + y * 11) % 1023 - 511, ny = (y * 53 + x * 7) % 1023 - 511, nz = (x * y * 13) % 511 - 255;

    p[0] = -1.5f + 3.0f * (float)x / (float)(FS_GRID - 1);
    p[1] = 1.5f - 3.0f * (float)y / (float)(FS_GRID - 1);
    p[2] = 4.0f + 0.1f * (float)x + 0.05f * (float)y;
    *argb = 0xFF000000u | (uint32_t)(x * 16) << 16 | (uint32_t)(y * 16) << 8 | (uint32_t)((x ^ y) * 16);
    *packed = ((uint32_t)nx & 0x7FFu) | ((uint32_t)ny & 0x7FFu) << 11 | ((uint32_t)nz & 0x3FFu) << 22;
    st[0] = (int16_t)(x - 3);
    st[1] = (int16_t)(y * 2 - 9);
}

// the scene's vertices, indices, texture and shaders on a device made with fs_arena_ptr
static inline int fs_setup(WlD3d8Device *dev) {
    // v0 FLOAT3, v2 NORMPACKED3, v3 D3DCOLOR, v9 SHORT2 from stream 0 (24 bytes)
    static const uint32_t decl_prog[] = {0x20000000u, 0x40320000u | 0, 0x40160000u | 2, 0x40400000u | 3,
                                         0x40250000u | 9, 0xFFFFFFFFu};
    // v0 FLOAT3 from stream 0; v3 D3DCOLOR and v9 FLOAT2 from stream 1
    static const uint32_t decl_ff[] = {0x20000000u, 0x40320000u | 0, 0x20000001u, 0x40400000u | 3,
                                       0x40220000u | 9, 0xFFFFFFFFu};
    static const float c0[16] = {0.4f, 0, 0, 0, 0, 0.4f, 0, 0, 0, 0, 0.1f, 0, 0, 0, 0, 1};
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float *proj = fs_persp;
    const float zn = 1.0f, zf = 100.0f, q = zf / (zf - zn);
    WlD3d8Image im;
    uint32_t i, k = 0;
    int x, y;

    for (y = 0; y < FS_GRID; y++) {
        for (x = 0; x < FS_GRID; x++) {
            uint32_t v = (uint32_t)(y * FS_GRID + x), argb, packed;
            int16_t st[2];
            float p[3];

            fs_grid(x, y, p, &argb, &packed, st);
            fs_putf(FS_VB_HALO + v * 24u, p[0]);
            fs_putf(FS_VB_HALO + v * 24u + 4u, p[1]);
            fs_putf(FS_VB_HALO + v * 24u + 8u, p[2]);
            fs_put32(FS_VB_HALO + v * 24u + 12u, packed);
            fs_put32(FS_VB_HALO + v * 24u + 16u, argb);
            fs_put16(FS_VB_HALO + v * 24u + 20u, (uint16_t)st[0]);
            fs_put16(FS_VB_HALO + v * 24u + 22u, (uint16_t)st[1]);
            fs_putf(FS_VB_POS + v * 12u, p[0]);
            fs_putf(FS_VB_POS + v * 12u + 4u, p[1]);
            fs_putf(FS_VB_POS + v * 12u + 8u, p[2]);
            fs_put32(FS_VB_CT + v * 12u, argb);
            fs_putf(FS_VB_CT + v * 12u + 4u, (float)x / 4.0f);
            fs_putf(FS_VB_CT + v * 12u + 8u, (float)y / 4.0f);
            // XYZ | NORMAL | DIFFUSE | TEX1: 36 bytes
            fs_putf(FS_VB_FVF + v * 36u, p[0]);
            fs_putf(FS_VB_FVF + v * 36u + 4u, p[1]);
            fs_putf(FS_VB_FVF + v * 36u + 8u, p[2] + 1.0f);
            fs_putf(FS_VB_FVF + v * 36u + 12u, 0.0f);
            fs_putf(FS_VB_FVF + v * 36u + 16u, 0.0f);
            fs_putf(FS_VB_FVF + v * 36u + 20u, -1.0f);
            fs_put32(FS_VB_FVF + v * 36u + 24u, argb ^ 0x00FFFFFFu);
            fs_putf(FS_VB_FVF + v * 36u + 28u, (float)y / 8.0f);
            fs_putf(FS_VB_FVF + v * 36u + 32u, (float)x / 8.0f);
        }
    }
    // the list: two triangles a cell
    for (y = 0; y + 1 < FS_GRID; y++) {
        for (x = 0; x + 1 < FS_GRID; x++) {
            uint16_t a = (uint16_t)(y * FS_GRID + x), b = (uint16_t)(a + 1), c = (uint16_t)(a + FS_GRID),
                     d = (uint16_t)(c + 1);
            const uint16_t t[6] = {a, b, c, b, d, c};

            for (i = 0; i < 6; i++) {
                fs_put16(FS_IB_LIST + 2u * k++, t[i]);
            }
        }
    }
    // the strip: a row pair at a time, joined by two repeated indices
    k = 0;
    for (y = 0; y + 1 < FS_GRID; y++) {
        if (y > 0) {
            fs_put16(FS_IB_STRIP + 2u * k++, (uint16_t)((y + 1) * FS_GRID - 1));
            fs_put16(FS_IB_STRIP + 2u * k++, (uint16_t)(y * FS_GRID));
        }
        for (x = 0; x < FS_GRID; x++) {
            fs_put16(FS_IB_STRIP + 2u * k++, (uint16_t)(y * FS_GRID + x));
            fs_put16(FS_IB_STRIP + 2u * k++, (uint16_t)((y + 1) * FS_GRID + x));
        }
    }
    fs_strip_count = k;
    // spread indices: the grid's list in a copy of its vertices and one triangle far after them (vertices 3000..3002)
    memcpy(fs_arena + (FS_VB_SPARSE - FS_BASE), fs_arena + (FS_VB_HALO - FS_BASE), 24u * FS_VERTS);
    memcpy(fs_arena + (FS_IB_SPARSE - FS_BASE), fs_arena + (FS_IB_LIST - FS_BASE), 2u * FS_LIST);
    for (i = 0; i < 3; i++) {
        uint32_t va = FS_VB_SPARSE + (FS_FAR + i) * 24u;

        fs_putf(va, i == 1 ? 2.0f : -2.0f);
        fs_putf(va + 4, i == 2 ? -2.0f : 2.0f);
        fs_putf(va + 8, 3.0f);
        fs_put32(va + 12, 0x1FFFFFFFu);
        fs_put32(va + 16, 0xFFFF8040u);
        fs_put32(va + 20, 0x00010002u);
        fs_put16(FS_IB_SPARSE + 2u * (FS_LIST + i), (uint16_t)(FS_FAR + i));
    }
    // pre-transformed: XYZRHW | DIFFUSE | TEX1, a strip across the screen (28 bytes)
    for (i = 0; i < FS_RHW_VERTS; i++) {
        uint32_t va = FS_VB_RHW + i * 28u;

        fs_putf(va, 20.0f + 9.0f * (float)(i / 2u));
        fs_putf(va + 4, (i & 1u) ? 460.0f : 380.0f);
        fs_putf(va + 8, 0.25f * 16777215.0f);
        fs_putf(va + 12, 1.0f / (1.0f + (float)i * 0.05f));
        fs_put32(va + 16, 0xFF203040u + i * 0x030201u);
        fs_putf(va + 20, (float)i / 8.0f);
        fs_putf(va + 24, (float)(i & 1u));
    }
    // a 4 x 4 A8R8G8B8 texture (its texels in any order)
    for (i = 0; i < 16; i++) {
        fs_put32(FS_TEX + 4u * i, 0xFF000000u | (i * 0x0F0B07u));
    }
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = FS_TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(dev, 0, &im);
    if (wl_d3d8_create_vertex_shader(dev, decl_prog, 6, NULL, 0, &fs_vs_prog) != WL_OK ||
        wl_d3d8_create_vertex_shader(dev, decl_ff, 6, NULL, 0, &fs_vs_ff) != WL_OK) {
        return -1;
    }
    memcpy(fs_ortho, c0, sizeof fs_ortho);
    memset(proj, 0, sizeof fs_persp);
    proj[0] = 0.75f;
    proj[5] = 1.0f;
    proj[10] = q;
    proj[11] = 1.0f;
    proj[14] = -q * zn;
    wl_d3d8_set_transform(dev, 1, fs_ortho); // (the compressed declaration's: fs_draws sets each group's)
    wl_d3d8_set_transform(dev, 0, ident);
    wl_d3d8_set_transform(dev, 6, ident);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE, 0);
    return 0;
}

// the scene's draws (FS_DRAWS): 5 indexed draws of the grid (three of the compressed declaration, one of them with a
// triangle whose indices are far from the others', one of two streams, one of the FVF) and the pre-transformed strip
static inline void fs_draws(WlD3d8Device *dev) {
    wl_d3d8_set_transform(dev, 1, fs_ortho);
    wl_d3d8_set_vertex_shader(dev, fs_vs_prog);
    wl_d3d8_set_stream_source(dev, 0, FS_VB_HALO, 24);
    wl_d3d8_set_base_vertex(dev, 0);
    wl_d3d8_draw_indexed_vertices(dev, 5, FS_LIST, FS_IB_LIST);
    wl_d3d8_draw_indexed_vertices(dev, 6, fs_strip_count, FS_IB_STRIP);
    wl_d3d8_set_stream_source(dev, 0, FS_VB_SPARSE, 24);
    wl_d3d8_draw_indexed_vertices(dev, 5, FS_LIST + 3u, FS_IB_SPARSE);
    wl_d3d8_set_transform(dev, 1, fs_persp);
    wl_d3d8_set_vertex_shader(dev, fs_vs_ff);
    wl_d3d8_set_stream_source(dev, 0, FS_VB_POS, 12);
    wl_d3d8_set_stream_source(dev, 1, FS_VB_CT, 12);
    wl_d3d8_draw_indexed_vertices(dev, 5, FS_LIST, FS_IB_LIST);
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_set_fvf(dev, 0x002 | 0x010 | 0x040 | 0x100);
    wl_d3d8_set_stream_source(dev, 0, FS_VB_FVF, 36);
    wl_d3d8_draw_indexed_vertices(dev, 6, fs_strip_count, FS_IB_STRIP);
    wl_d3d8_set_fvf(dev, 0x004 | 0x040 | 0x100);
    wl_d3d8_draw_vertices_up(dev, 6, FS_RHW_VERTS, FS_VB_RHW, 28);
}

// one frame of them, cleared and presented
static inline void fs_frame(WlD3d8Device *dev) {
    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    fs_draws(dev);
    wl_d3d8_present(dev);
}

static inline void fs_teardown(WlD3d8Device *dev) {
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_delete_vertex_shader(dev, fs_vs_prog);
    wl_d3d8_delete_vertex_shader(dev, fs_vs_ff);
    fs_vs_prog = fs_vs_ff = NULL;
}

#endif
