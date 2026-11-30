// SPDX-License-Identifier: MIT
// xbox/d3d8's device: immediate mode as the test title draws its text, HUD and effects (test_d3d8_batch.c draws it with the
// draws gathered and one at a time and compares the pictures; bench_d3d8_imm.c counts its instructions on ppc-be).
// the test title's are triangle fans of 4 vertices (Begin, SetVertexData colour, coordinates and position for each, End) with
// the same texture and states set again between two draws. Guest memory a flat little-endian arena with a texture.
// (xi trim: the test title's went through a vertex program that took the position by a matrix, c[0..3], through the screen-space
// conversion, w 1; the device makes no program now, so the declaration is the fixed function's, v0 a FLOAT4: the
// position in pixels as the program made it from is_ortho's, pre-transformed, its w 1. The matrices are still set as
// constants, which nothing reads.)
#ifndef XBOX_D3D8_TESTS_DEVICE_D3D8_IMM_SCENE_H
#define XBOX_D3D8_TESTS_DEVICE_D3D8_IMM_SCENE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

enum {
    IS_BASE = 0x10000u,
    IS_ARENA = 0x10000u,
    IS_TEX = IS_BASE,          // an 8 x 8 A8R8G8B8 texture
    IS_TEX2 = IS_BASE + 0x400u, // another
    IS_UP = IS_BASE + 0x800u    // DrawVerticesUP's vertices (XYZRHW | DIFFUSE, 20 bytes)
};

static uint8_t *is_arena;
static WlD3d8VertexShader *is_vs, *is_vs_ff;
static bool is_w_of_z; // (xi trim) is_persp's: each glyph's w its z, as the program made it (v0.w its 1 / w)
static WlD3d8Image is_tex, is_tex2;

static inline void *is_arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < IS_BASE || va - IS_BASE > IS_ARENA || bytes > IS_ARENA - (va - IS_BASE)) {
        return NULL;
    }
    return is_arena + (va - IS_BASE);
}

// c[0..3] (rows): pixels to clip space, w 1 (the screen's 640 x 480, z as it is)
static const float is_ortho[16] = {1.0f / 320.0f, 0, 0, -1.0f, 0, -1.0f / 240.0f, 0, 1.0f,
                                   0, 0, 1.0f, 0, 0, 0, 0, 1.0f};
// ... and with w = z (a perspective: each fan at its own depth, its own w)
static const float is_persp[16] = {1.0f / 320.0f, 0, 0, -1.0f, 0, -1.0f / 240.0f, 0, 1.0f,
                                   0, 0, 1.0f, 0, 0, 0, 1.0f, 0};

static inline void is_put32(uint32_t va, uint32_t v) {
    wl_wr_le32(is_arena + (va - IS_BASE), v);
}

static inline void is_putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    is_put32(va, u);
}

static inline int is_setup(WlD3d8Device *dev) {
    // v0 FLOAT4, v3 D3DCOLOR, v9 FLOAT2 (immediate mode reads no stream; the declaration names the registers)
    static const uint32_t decl[] = {0x20000000u, 0x40420000u | 0, 0x40400000u | 3, 0x40220000u | 9, 0xFFFFFFFFu};
    uint32_t i;

    for (i = 0; i < 64; i++) {
        is_put32(IS_TEX + 4u * i, 0xFF000000u | (i * 0x0F0B07u));
        is_put32(IS_TEX2 + 4u * i, 0x80000000u | (i * 0x0305F1u));
    }
    memset(&is_tex, 0, sizeof is_tex);
    is_tex.key = 0x7000u;
    is_tex.data_va = IS_TEX;
    is_tex.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24;
    is_tex2 = is_tex;
    is_tex2.key = 0x7100u;
    is_tex2.data_va = IS_TEX2;
    if (wl_d3d8_create_vertex_shader(dev, decl, 5, NULL, 0, &is_vs) != WL_OK) {
        return -1;
    }
    is_vs_ff = NULL;
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 0);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE, 0);
    return 0;
}

// the test title's state before a string: the program, its matrix, the texture, the stage's operations, blending
static inline void is_state(WlD3d8Device *dev, const WlD3d8Image *tex, const float *matrix) {
    wl_d3d8_set_vertex_shader(dev, is_vs);
    wl_d3d8_set_vertex_shader_constant(dev, 0, matrix, 4);
    is_w_of_z = matrix == is_persp;
    wl_d3d8_set_texture(dev, 0, tex);
    wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 4); // MODULATE
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
}

// one glyph: a fan of 4 at (x, y), w x h pixels, depth z; the colour and coordinates set before each position
static inline void is_glyph(WlD3d8Device *dev, uint32_t prim, float x, float y, float w, float h, float z,
                            uint32_t argb) {
    static const float corner[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    float c[4] = {(float)((argb >> 16) & 0xFFu) / 255.0f, (float)((argb >> 8) & 0xFFu) / 255.0f,
                  (float)(argb & 0xFFu) / 255.0f, (float)(argb >> 24) / 255.0f};
    unsigned k;

    wl_d3d8_begin(dev, prim);
    for (k = 0; k < 4; k++) {
        float t[4] = {corner[k][0], corner[k][1], 0.0f, 1.0f};
        float p[4] = {x + w * corner[k][0], y + h * corner[k][1], z, is_w_of_z ? 1.0f / z : 1.0f};

        wl_d3d8_set_vertex_data(dev, 3, c);
        wl_d3d8_set_vertex_data(dev, 9, t);
        wl_d3d8_set_vertex_data(dev, 0, p);
    }
    wl_d3d8_end(dev);
}

// a string of n glyphs with the test title's states set again (the same values) before each, as the test title sets them
static inline void is_string(WlD3d8Device *dev, uint32_t n, float x, float y, uint32_t argb) {
    uint32_t i;

    for (i = 0; i < n; i++) {
        is_state(dev, &is_tex, is_ortho);
        is_glyph(dev, 7, x + 9.0f * (float)(i % 64u), y + 13.0f * (float)(i / 64u), 8.0f, 12.0f, 0.5f,
                 argb ^ (i * 0x00010203u));
    }
}

static inline void is_teardown(WlD3d8Device *dev) {
    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_delete_vertex_shader(dev, is_vs);
    is_vs = NULL;
}

#endif
