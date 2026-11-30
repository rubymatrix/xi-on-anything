// SPDX-License-Identifier: MIT
// xi shadow (2026-11-23, docs/wii.md "The shadow target without the ping-pong"): side targets (device.h
// wl_d3d8_set_side_targets, gx_target.h wl_gx_target_set_side). FFXI's character shadow as its mesh draw makes it
// (f_1002da20): the world's target (512 x 512, with depth) drawn chunk by chunk, each chunk drawn again as a
// silhouette into the shadow's target (128 x 128 here, the front end's FFXI_GX_SHADOWSIZE; Z off, the colour TFACTOR's,
// cleared at the first chunk alone), the world's target taken back after each; then the receiver, the ground drawn
// again sampling the shadow (blend ZERO / INVSRCCOLOR, the diffuse 0x80404040, bilinear, clamped); then the world
// stretched onto the back buffer. Drawn on gxsoft with side targets and without (the shadow at the EFB's origin, the
// world copied out and drawn back at every change: the way before), the pictures must be the same byte for byte, the
// silhouettes drawn both through the transform (XYZ, the viewport moved to the side's column) and pre-transformed
// (XYZRHW). With sides the frame copies the world once (at the stretch) and the shadow once (at its first sampling),
// and draws nothing back; without, about two copies and two reloads a chunk.
// The cases the side does not take, each the same picture either way: a silhouette drawn with the depth test on (the
// target taken to the EFB's origin, its picture drawn back, kept from the side for good; the world then fits beside
// the shadow for the receiver's draws, Z off, and the shadow, the owner, is copied out when they sample it); a read
// back of the shadow in the middle of the frame (the side copied out first, the read compared in the first frame, the
// silhouettes moving from frame to frame); a world as wide as the back buffer (no room: not placed).
// And the bookkeeping of what each kept picture has had drawn over it (target.c efb_taken): the shadow, copied out from
// beside the world when another small target takes the side, then drawn with depth at the EFB's origin (its picture
// drawn back whole: it was never at the origin); a target as wide as the back buffer kept from before the world, its
// columns right of the world drawn over by the shadow's tile, then drawn into again (those columns drawn back too).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_target.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"
#include "xbox/d3d8/device/target.h"

enum { BASE = 0x10000u, ARENA = 0x400000u, GPU = 12u << 20, W = 640, H = 480 };
enum {
    VB = BASE + 0x1000u,
    WORLD = BASE + 0x40000u,   // 512 x 512 A8R8G8B8 (1 MB)
    SHADOW = BASE + 0x140000u, // 128 x 128 (64 KB)
    DEPTH = BASE + 0x160000u,
    OTHER = BASE + 0x180000u,  // 64 x 64 (16 KB)
    BIG = BASE + 0x200000u,    // 640 x 480 (1.2 MB)
    CHUNKS = 6,
    FRAMES = 2,
};

static uint8_t *g_arena;
static uint8_t *g_gpu;
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static void put32(uint32_t va, uint32_t v) {
    wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put32(va, u);
}

static void begin(bool side) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    WlGxTargetStats ignored;

    wl_d3d8_set_side_targets(side);
    g_arena = calloc(1, ARENA);
    g_gpu = aligned_alloc(32, GPU);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.arena = g_gpu;
    cfg.arena_bytes = GPU;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203); // LESSEQUAL
    wl_gx_target_stats(&ignored, true);
}

static void end(void) {
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    free(g_gpu);
    g_arena = NULL;
    g_gpu = NULL;
    wl_d3d8_set_side_targets(false);
    wl_gx_target_set_efb_targets(false);
}

enum { FVF_RHW = 0x004 | 0x040 | 0x100, FVF_XYZ = 0x002 | 0x040 }; // XYZRHW DIFFUSE TEX1 (28 bytes); XYZ DIFFUSE (16)

static uint32_t rhw_vertex(uint32_t va, float x, float y, float z, uint32_t argb, float u, float v) {
    putf(va, x);
    putf(va + 4, y);
    putf(va + 8, z * 16777215.0f);
    putf(va + 12, 1.0f);
    put32(va + 16, argb);
    putf(va + 20, u);
    putf(va + 24, v);
    return va + 28u;
}

// a pre-transformed quad, its texture coordinates (0, 0) to (u1, v1)
static void quad_uv(uint32_t va, float x0, float y0, float x1, float y1, float z, uint32_t argb, float u1, float v1) {
    uint32_t v = rhw_vertex(va, x0, y0, z, argb, 0, 0);
    v = rhw_vertex(v, x1, y0, z, argb, u1, 0);
    v = rhw_vertex(v, x0, y1, z, argb, 0, v1);
    (void)rhw_vertex(v, x1, y1, z, argb, u1, v1);
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

// a triangle through the transform (the world, view and projection the identity: clip space)
static void tri_xyz(uint32_t va, const float p[3][3], uint32_t argb) {
    for (int i = 0; i < 3; i++) {
        putf(va + 16u * (uint32_t)i, p[i][0]);
        putf(va + 16u * (uint32_t)i + 4, p[i][1]);
        putf(va + 16u * (uint32_t)i + 8, p[i][2]);
        put32(va + 16u * (uint32_t)i + 12, argb);
    }
    wl_d3d8_set_fvf(g_dev, FVF_XYZ);
    wl_d3d8_draw_vertices_up(g_dev, 5, 3, va, 16); // TRIANGLELIST, three vertices
}

static WlD3d8Image image(uint32_t va, uint32_t w, uint32_t h) {
    WlD3d8Image im;

    memset(&im, 0, sizeof im);
    im.key = va + 0x8000u;
    im.data_va = va;
    im.format = 0x2u << 4 | 0x12u << 8 | 1u << 16; // LIN_A8R8G8B8
    im.size = (w - 1u) | (h - 1u) << 12 | (w * 4u / 64u - 1u) << 24;
    return im;
}

static void stage0(uint32_t op, uint32_t arg1, uint32_t arg2) {
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, op);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, arg1);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, arg2);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, op);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, arg1);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG2, arg2);
}

enum { PLAIN, DEPTH_TEST, READ_BACK, WIDE, SWAP, WIDE_KEPT };

typedef struct {
    uint32_t resolves, reloads, sides, side_resolves, shadow_sides;
    bool shadow_no_side;
    uint8_t read[128 * 128 * 4]; // READ_BACK: the shadow's guest bytes after its read back in the first frame
    uint8_t big[W * H * 4];      // WIDE_KEPT: the wide target's guest bytes read back at each frame's end (the last's)
    uint8_t frame[W * H * 4];
} Run;

// The scene's FRAMES frames (`kind`: one of the cases above), the last frame's picture and the counts into *r
static void scene(int kind, Run *r) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    const uint32_t ww = kind == WIDE ? 640u : 512u, wh = kind == WIDE ? 480u : 512u;
    WlD3d8Image world = image(WORLD, ww, wh), shadow = image(SHADOW, 128, 128), other = image(OTHER, 64, 64),
                big = image(BIG, W, H), depth;
    WlD3d8TargetCensus cen[WL_D3D8_TARGET_SLOTS];
    WlGxTargetStats st;
    unsigned n, i;
    int f, c;

    memset(&depth, 0, sizeof depth);
    depth.data_va = DEPTH;
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, ident);
    wl_d3d8_set_transform(g_dev, 6, ident);
    for (f = 0; f < FRAMES; f++) {
        uint32_t vb = VB;

        if (kind == WIDE_KEPT) {
            // a target as wide as the back buffer drawn before the world, its pixels right of the world's 512 too
            wl_d3d8_set_render_target(g_dev, &big, NULL);
            wl_d3d8_set_texture(g_dev, 0, NULL);
            stage0(2, 0, 0);
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 0);
            wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF808080u, 1.0f, 0);
            quad_uv(vb, 520, 8, 600, 110, 0.0f, 0xFF00E060u, 0, 0);
            vb += 0x80u;
        }
        // the world: its target cleared, colour and depth
        wl_d3d8_set_render_target(g_dev, &world, &depth);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        stage0(2, 0, 0); // SELECTARG1 DIFFUSE
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 0);
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF203040u, 1.0f, 0);
        for (c = 0; c < CHUNKS; c++) {
            // the chunk's world draw, Z on
            float x0 = 40.0f + 60.0f * (float)c, y0 = 60.0f + 30.0f * (float)c;
            quad_uv(vb, x0, y0, x0 + 90.0f, y0 + 140.0f, 0.5f - 0.05f * (float)c, 0xFF000000u | (0x2040C0u * (uint32_t)(c + 1) & 0xFFFFFFu),
                    0, 0);
            vb += 0x80u;
            // Begin: the shadow's target, cleared (its colour, to 0) at the first chunk; TFACTOR 0x80FFFFFF as
            // SELECTARG2, Z off; the same chunk again as its silhouette
            wl_d3d8_set_render_target(g_dev, &shadow, &depth);
            if (c == 0) {
                wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0x00000000u, 1.0f, 0);
            }
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, kind == DEPTH_TEST && c == 3 ? 1u : 0u);
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 0);
            if (kind == DEPTH_TEST && c == 3) {
                wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x207); // ALWAYS (the picture the same either way)
            }
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_TEXTUREFACTOR, 0x80FFFFFFu);
            stage0(3, 0, 3); // SELECTARG2 TFACTOR
            if (c % 2 == 0) {
                float sx = 10.0f + 15.0f * (float)c + 5.0f * (float)f; // (moving: each frame's silhouettes its own)
                quad_uv(vb, sx, 20.0f, sx + 18.0f, 100.0f, 0.0f, 0xFF000000u, 0, 0);
            } else {
                const float tri[3][3] = {{-0.8f + 0.2f * (float)c, -0.6f, 0.5f},
                                         {-0.3f + 0.2f * (float)c, 0.7f, 0.5f},
                                         {0.1f + 0.2f * (float)c, -0.2f, 0.5f}};
                tri_xyz(vb, tri, 0xFF000000u);
            }
            vb += 0x80u;
            if (kind == DEPTH_TEST && c == 3) {
                wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203);
            }
            if (kind == SWAP && c == 3) {
                // another small target, Z off: beside the world in the shadow's place (the shadow copied out from
                // there); then the shadow again with the depth test on (ALWAYS): at the EFB's origin, its picture
                // drawn back there whole
                wl_d3d8_set_render_target(g_dev, &other, &depth);
                quad_uv(vb, 4, 4, 40, 40, 0.0f, 0xFF4080F0u, 0, 0);
                vb += 0x80u;
                wl_d3d8_set_render_target(g_dev, &shadow, &depth);
                wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
                wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x207); // ALWAYS
                quad_uv(vb, 70, 30, 90, 90, 0.0f, 0xFF000000u, 0, 0);
                vb += 0x80u;
                wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZFUNC, 0x203);
            }
            if (kind == WIDE_KEPT && c == 2) {
                // the wide target again (Z off, no depth surface), after the shadow's tile went over its columns
                // right of the world's
                wl_d3d8_set_render_target(g_dev, &big, NULL);
                quad_uv(vb, 10, 300, 50, 340, 0.0f, 0xFFF0F000u, 0, 0);
                vb += 0x80u;
            }
            // End: the world again, Z and writes on
            wl_d3d8_set_render_target(g_dev, &world, &depth);
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZWRITEENABLE, 1);
            stage0(2, 0, 0);
        }
        if (kind == READ_BACK) {
            // a lock of the shadow's surface in the middle of the frame, after a world draw (which, before, copied
            // the shadow out as it took the EFB back): its picture so far written to its memory
            quad_uv(vb, 300, 300, 340, 340, 0.2f, 0xFF10F010u, 0, 0);
            vb += 0x80u;
            WlResult res = wl_d3d8_read_back(g_dev, SHADOW, 128u * 128u * 4u);

            (void)res;
            if (f == 0) { // (the first frame's: the shadow's memory holds no picture before it)
                memcpy(r->read, g_arena + (SHADOW - BASE), sizeof r->read);
            }
        }
        // the receiver: the ground drawn again over the world, sampling the shadow: ZERO / INVSRCCOLOR, MODULATE
        // with the diffuse 0x80404040, bilinear and clamped
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, 0);      // ZERO
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, 0x301); // INVSRCCOLOR
        wl_d3d8_set_texture(g_dev, 0, &shadow);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MINFILTER, 2); // LINEAR
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MAGFILTER, 2);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ADDRESSU, 3); // CLAMP
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ADDRESSV, 3);
        stage0(4, 2, 0); // MODULATE TEXTURE DIFFUSE
        for (i = 0; i < 9; i++) {
            float tx = 60.0f + 120.0f * (float)(i % 3), ty = 80.0f + 120.0f * (float)(i / 3);
            quad_uv(vb, tx, ty, tx + 120.0f, ty + 120.0f, 0.0f, 0x80404040u, 128.0f, 128.0f); // (a linear texture's texels)
            vb += 0x80u;
        }
        wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 0);
        if (kind == WIDE_KEPT) {
            (void)wl_d3d8_read_back(g_dev, BIG, (uint32_t)sizeof r->big);
            memcpy(r->big, g_arena + (BIG - BASE), sizeof r->big);
        }
        // the world stretched onto the back buffer, point sampled
        wl_d3d8_set_render_target(g_dev, NULL, &depth);
        wl_d3d8_set_texture(g_dev, 0, &world);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MINFILTER, 1);
        wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_MAGFILTER, 1);
        stage0(2, 2, 0); // SELECTARG1 TEXTURE
        quad_uv(vb, 0, 0, W, H, 0.0f, 0xFFFFFFFFu, (float)ww, (float)wh);
        wl_d3d8_set_texture(g_dev, 0, NULL);
        wl_d3d8_present(g_dev);
        if (f == FRAMES - 2) {
            wl_gx_target_stats(&st, true); // (the counts of the last frame alone)
        }
    }
    (void)wl_d3d8_read_frame(g_dev, r->frame, W, H);
    wl_gx_target_stats(&st, false);
    r->resolves = st.resolves;
    r->reloads = st.reloads;
    r->sides = st.sides;
    r->side_resolves = st.side_resolves;
    n = wl_d3d8_target_census(g_dev, cen, WL_D3D8_TARGET_SLOTS);
    for (i = 0; i < n; i++) {
        if (cen[i].data_va == SHADOW) {
            r->shadow_sides = cen[i].sides;
            r->shadow_no_side = cen[i].no_side;
        }
    }
}

static Run g_old, g_new;

static unsigned differing(const uint8_t *a, const uint8_t *b, size_t n) {
    unsigned d = 0;
    for (size_t i = 0; i < n; i += 4) {
        d += memcmp(a + i, b + i, 4) != 0;
    }
    return d;
}

static enum greatest_test_res same_picture(int kind) {
    begin(false);
    scene(kind, &g_old);
    end();
    begin(true);
    scene(kind, &g_new);
    end();
    fprintf(stderr, "case %d, the last frame: as before resolves %u reloads %u; with sides resolves %u (%u of the side) "
            "reloads %u, placed %u; the shadow's takings beside the world %u, kept from the side %d; %u pixels differ\n",
            kind, (unsigned)g_old.resolves, (unsigned)g_old.reloads, (unsigned)g_new.resolves,
            (unsigned)g_new.side_resolves, (unsigned)g_new.reloads, (unsigned)g_new.sides, (unsigned)g_new.shadow_sides,
            (int)g_new.shadow_no_side, differing(g_old.frame, g_new.frame, sizeof g_old.frame));
    ASSERT_EQ(0, memcmp(g_old.frame, g_new.frame, sizeof g_old.frame));
    ASSERT_EQ(0u, g_old.sides);
    PASS();
}

TEST shadow_beside_the_world_gives_the_same_picture_with_two_copies(void) {
    CHECK_CALL(same_picture(PLAIN));
    // (the picture holds the scene: the world's quads, the shadow darkening them, the clear colour)
    ASSERT(differing(g_new.frame, g_new.frame + 4, sizeof g_new.frame - 4) > 1000u);
    // as before: the world copied out at each of the 6 silhouettes and drawn back after, the shadow copied at each
    // return to the world, drawn back at each silhouette after the first: 2 x 6 + 1 copies, 2 x 6 - 1 reloads
    ASSERT_EQ(2u * CHUNKS + 1u, g_old.resolves);
    ASSERT_EQ(2u * CHUNKS - 1u, g_old.reloads);
    // with sides: the shadow once (at the receiver's first sampling), the world once (at the stretch); nothing back
    ASSERT_EQ(2u, g_new.resolves);
    ASSERT_EQ(1u, g_new.side_resolves);
    ASSERT_EQ(0u, g_new.reloads);
    ASSERT_EQ(1u, g_new.sides);
    ASSERT_EQ((unsigned)FRAMES, g_new.shadow_sides);
    PASS();
}

TEST a_silhouette_with_the_depth_test_takes_the_origin(void) {
    CHECK_CALL(same_picture(DEPTH_TEST));
    ASSERT(g_new.shadow_no_side);
    ASSERT_EQ(1u, g_new.shadow_sides); // (the first frame's, until the draw with depth; none after)
    // (the shadow at the origin from then on, 128 wide: the world, larger, is not placed beside it when it comes back
    // with Z off for the receiver; it takes the origin)
    ASSERT_EQ(0u, g_new.sides);
    PASS();
}

TEST a_read_back_in_the_frame_copies_the_side_first(void) {
    CHECK_CALL(same_picture(READ_BACK));
    ASSERT_EQ(0, memcmp(g_old.read, g_new.read, sizeof g_old.read));
    ASSERT(differing(g_new.read, g_new.read + 4, sizeof g_new.read - 4) != 0u); // (the silhouettes are there)
    ASSERT_EQ(1u, g_new.sides);
    PASS();
}

// (xi shadow review, 2026-11-23: the shadow booked as if its picture were at the origin, drawn over the world there:
// 122,066 pixels differed)
TEST a_target_copied_from_the_side_is_drawn_back_whole_at_the_origin(void) {
    CHECK_CALL(same_picture(SWAP));
    ASSERT(g_new.reloads != 0u);
    ASSERT_FALSE(g_new.shadow_no_side); // (not evicted from the side: taken at the origin after it had left it)
    PASS();
}

TEST a_wide_target_kept_has_the_tiles_columns_drawn_back(void) {
    CHECK_CALL(same_picture(WIDE_KEPT));
    fprintf(stderr, "the wide target's picture: %u pixels differ\n", differing(g_old.big, g_new.big, sizeof g_old.big));
    ASSERT_EQ(0, memcmp(g_old.big, g_new.big, sizeof g_old.big));
    // (the picture holds its clear, its first quad right of the world's columns and its second)
    ASSERT_EQ(0xFFu, g_new.big[(4u * W + 560u) * 4u + 3u]);
    ASSERT(memcmp(g_new.big + (4u * W + 560u) * 4u, g_new.big + (40u * W + 560u) * 4u, 4) != 0);
    ASSERT(g_new.sides != 0u);
    PASS();
}

TEST a_world_as_wide_as_the_back_buffer_leaves_no_room(void) {
    CHECK_CALL(same_picture(WIDE));
    ASSERT_EQ(0u, g_new.sides);
    ASSERT_EQ(0u, g_new.shadow_sides);
    PASS();
}

SUITE(side_suite) {
    RUN_TEST(shadow_beside_the_world_gives_the_same_picture_with_two_copies);
    RUN_TEST(a_silhouette_with_the_depth_test_takes_the_origin);
    RUN_TEST(a_read_back_in_the_frame_copies_the_side_first);
    RUN_TEST(a_world_as_wide_as_the_back_buffer_leaves_no_room);
    RUN_TEST(a_target_copied_from_the_side_is_drawn_back_whole_at_the_origin);
    RUN_TEST(a_wide_target_kept_has_the_tiles_columns_drawn_back);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(side_suite);
    GREATEST_MAIN_END();
}
