// SPDX-License-Identifier: MIT
// revsub (xbox/d3d8 raster.c, combine.c revsub_stage): D3DBLENDOP_REVSUBTRACT (dst Fd - src Fs) with Fd ONE drawn by
// GX's subtraction (dst - src, no factors) of the program's output times Fs. A textured, vertex-coloured quad (a 4x4
// texture of sixteen colours and alphas, stage 0 MODULATE for both) over a known background, each factor's pixels
// against Direct3D's result computed here (within 2 of a 0..255 byte), with no "not drawn as asked"; the vertex's
// fog (the factor of the colour fogged), the alpha test (As tested, not As Fs), the alpha written (Ad - As Fs; with the
// alpha test on Ad - As, counted where an EFB with alpha keeps it), a pixel shader's program, the kept programs (a
// REVSUBTRACT draw between two of the same states blended by ADD) and the switch d3d8revsubold (the factor dropped,
// counted, as before).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/base.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"
#include "xbox/gpu/xbox_tex.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };
enum { VB = BASE + 0x1000u, TEX = BASE + 0x10000u };

// D3DBLEND_* and D3DBLENDOP_* (XDK 3911 D3D8Types.h, GL's numbers)
enum {
    ZERO = 0, ONE = 1, SRCCOLOR = 0x300, INVSRCCOLOR = 0x301, SRCALPHA = 0x302, INVSRCALPHA = 0x303,
    OP_ADD = 0x8006, OP_REVSUBTRACT = 0x800B
};
// D3DTOP_MODULATE, D3DTA_DIFFUSE, D3DTA_TEXTURE
enum { TOP_MODULATE = 4, TA_DIFFUSE = 0, TA_TEXTURE = 2 };

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4];
static WlD3d8Device *g_dev;
static unsigned g_blend_op_lines; // the log's "not drawn as asked: blend op" lines

static void sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user, (void)level, (void)tag;
    if (strstr(line, "not drawn as asked: blend op") != NULL) {
        g_blend_op_lines++;
    }
}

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

static void begin(uint32_t back_format) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.back_format = back_format;
    (void)wl_d3d8_create(&cfg, &g_dev);
    g_blend_op_lines = 0;
    wl_log_set_sink(sink, NULL);
}

static void end(void) {
    wl_log_set_sink(NULL, NULL);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static void present(void) {
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

static const uint8_t *px(int x, int y) {
    return g_frame + ((size_t)y * W + (size_t)x) * 4u;
}

static uint32_t unsupported(void) {
    WlD3d8Stats st;

    wl_d3d8_stats(g_dev, &st);
    return st.unsupported;
}

// ---- the scene --------------------------------------------------------------------------------------

// the background (D3DCOLOR) and the quad's vertex colour
#define BACK 0xFFC8B4A0u
#define VERTEX 0xC0E0A0FFu
#define FOG 0xFF2050F0u

// texel (x, y) of the 4x4 A8R8G8B8 texture: sixteen colours, four alphas
static uint32_t texel(uint32_t x, uint32_t y) {
    return (0x20u + 0x40u * x) << 24 | (0x40u + 0x30u * y) << 16 | (0xF0u - 0x20u * x) << 8 | (0x80u + 0x10u * (x + y));
}

static void texture(void) {
    uint8_t lin[4 * 4 * 4];
    uint32_t x, y;
    WlD3d8Image im;

    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            wl_wr_le32(lin + (y * 4 + x) * 4, texel(x, y));
        }
    }
    (void)wl_xbox_swizzle(lin, sizeof lin, 4, 4, 4, g_arena + (TEX - BASE), 64);
    memset(&im, 0, sizeof im);
    im.key = TEX;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24; // 2D A8R8G8B8 4 x 4
    wl_d3d8_set_texture(g_dev, 0, &im);
}

// the scene's states: no culling or depth, stage 0 TEXTURE x DIFFUSE for the colour and the alpha
static void states(void) {
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 0);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, TOP_MODULATE);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, TA_TEXTURE);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, TA_DIFFUSE);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAOP, TOP_MODULATE);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG1, TA_TEXTURE);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_ALPHAARG2, TA_DIFFUSE);
    texture();
}

static void blend(uint32_t op, uint32_t src, uint32_t dst) {
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_BLENDOP, op);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND, src);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND, dst);
}

// a 64x64 quad at (x0, y0), XYZRHW | DIFFUSE | SPECULAR | TEX1 (the specular's alpha the vertex's fog factor), drawn
static void quad(uint32_t va, float x0, float y0, uint32_t specular) {
    static const float xy[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    uint32_t k, v = va;

    for (k = 0; k < 4; k++) {
        putf(v, x0 + 64.0f * xy[k][0]);
        putf(v + 4, y0 + 64.0f * xy[k][1]);
        putf(v + 8, 0.5f * 16777215.0f);
        putf(v + 12, 1.0f);
        put32(v + 16, VERTEX);
        put32(v + 20, specular);
        putf(v + 24, xy[k][0]);
        putf(v + 28, xy[k][1]);
        v += 32u;
    }
    wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x080 | 0x100);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 32);
}

static double byte_of(uint32_t c, unsigned shift) {
    return (double)((c >> shift) & 0xFFu);
}

// Direct3D's pixel of texel (x, y) over the background: the source s = T V (fogged by f, the vertex's factor, toward
// FOG when fogged), the blend op's result in 0..255; channel 3 the alpha (not fogged)
static double want(uint32_t op, uint32_t src, uint32_t dst, uint32_t x, uint32_t y, double f, bool fogged,
                   unsigned ch) {
    static const unsigned shift[4] = {16, 8, 0, 24};
    uint32_t t = texel(x, y);
    double s = byte_of(t, shift[ch]) * byte_of(VERTEX, shift[ch]) / 255.0;
    double as = byte_of(t, 24) * byte_of(VERTEX, 24) / 255.0;
    double d = byte_of(BACK, shift[ch]), fs, fd, v;

    if (fogged && ch < 3) {
        s = s * f + byte_of(FOG, shift[ch]) * (1.0 - f);
    }
    switch (src) {
    case ZERO: fs = 0.0; break;
    case ONE: fs = 1.0; break;
    case SRCALPHA: fs = as / 255.0; break;
    case INVSRCALPHA: fs = 1.0 - as / 255.0; break;
    case SRCCOLOR: fs = (ch < 3 ? s : as) / 255.0; break;
    default: fs = 1.0 - (ch < 3 ? s : as) / 255.0; break;
    }
    fd = dst == ONE ? 1.0 : dst == ZERO ? 0.0 : dst == INVSRCALPHA ? 1.0 - as / 255.0 : as / 255.0;
    v = op == OP_REVSUBTRACT ? d * fd - (ch < 3 ? s : as) * fs : (ch < 3 ? s : as) * fs + d * fd;
    return v < 0.0 ? 0.0 : v > 255.0 ? 255.0 : v;
}

// the largest difference of the quad at (x0, y0)'s sixteen texels' channels from Direct3D's (channels 0..2, or 3)
static double quad_error(int x0, int y0, uint32_t op, uint32_t src, uint32_t dst, double f, bool fogged,
                         bool alpha) {
    double worst = 0.0;
    uint32_t x, y;
    unsigned ch;

    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            const uint8_t *p = px(x0 + 16 * (int)x + 8, y0 + 16 * (int)y + 8);

            for (ch = alpha ? 3u : 0u; ch < (alpha ? 4u : 3u); ch++) {
                double e = fabs((double)p[ch] - want(op, src, dst, x, y, f, fogged, ch));

                worst = e > worst ? e : worst;
            }
        }
    }
    return worst;
}

static const uint32_t k_factors[6] = {SRCALPHA, INVSRCALPHA, SRCCOLOR, INVSRCCOLOR, ONE, ZERO};

// ---- tests ------------------------------------------------------------------------------------------

// each source factor over the background: Direct3D's dst - src Fs within 2, nothing counted or logged
TEST each_factor_as_direct3d(void) {
    unsigned i;

    begin(0);
    states();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    for (i = 0; i < 6; i++) {
        blend(OP_REVSUBTRACT, k_factors[i], ONE);
        quad(VB + 0x100u * i, 40.0f + 100.0f * (float)i, 100.0f, 0xFF000000u);
    }
    present();
    for (i = 0; i < 6; i++) {
        double e = quad_error(40 + 100 * (int)i, 100, OP_REVSUBTRACT, k_factors[i], ONE, 1.0, false, false);

        printf("revsub factor 0x%X: within %.2f\n", (unsigned)k_factors[i], e);
        ASSERT(e <= 2.0);
    }
    ASSERT_EQ(0u, unsupported());
    ASSERT_EQ(0u, g_blend_op_lines);
    end();
    PASS();
}

// the switch d3d8revsubold: the factor dropped (dst - src), counted and logged, as before
TEST the_old_switch_drops_the_factor(void) {
    wl_d3d8_set_revsub_old(true);
    begin(0);
    states();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_REVSUBTRACT, SRCALPHA, ONE);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    present();
    ASSERT(quad_error(40, 100, OP_REVSUBTRACT, ONE, ONE, 1.0, false, false) <= 2.0);
    ASSERT(quad_error(40, 100, OP_REVSUBTRACT, SRCALPHA, ONE, 1.0, false, false) > 20.0);
    ASSERT(unsupported() != 0u);
    ASSERT_EQ(1u, g_blend_op_lines);
    end();
    wl_d3d8_set_revsub_old(false);
    PASS();
}

// the vertex's fog (a TEV stage before the factor's): Direct3D's blend reads the colour fogged
TEST with_the_vertex_fog(void) {
    static const uint32_t factors[3] = {SRCALPHA, SRCCOLOR, INVSRCCOLOR};
    unsigned i;

    begin(0);
    states();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, FOG);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    for (i = 0; i < 3; i++) {
        blend(OP_REVSUBTRACT, factors[i], ONE);
        quad(VB + 0x100u * i, 40.0f + 100.0f * (float)i, 100.0f, 0x99000000u); // (f 0x99: 60% the colour)
    }
    present();
    for (i = 0; i < 3; i++) {
        double e = quad_error(40 + 100 * (int)i, 100, OP_REVSUBTRACT, factors[i], ONE, 0x99 / 255.0, true, false);

        printf("revsub factor 0x%X, vertex fog: within %.2f\n", (unsigned)factors[i], e);
        ASSERT(e <= 2.0);
    }
    ASSERT_EQ(0u, unsupported());
    ASSERT_EQ(0u, g_blend_op_lines);
    end();
    PASS();
}

// the alpha test reads As, not As Fs: GREATER 0x40 passes texel columns 1 to 3 (As 0x48, 0x78, 0xA8), where As As
// (20, 56, 110) would pass column 3 alone
TEST the_alpha_test_reads_the_source_alpha(void) {
    uint32_t x, y;

    begin(0);
    states();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204); // GREATER
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x40);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_REVSUBTRACT, SRCALPHA, ONE);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    present();
    for (y = 0; y < 4; y++) {
        for (x = 0; x < 4; x++) {
            const uint8_t *p = px(40 + 16 * (int)x + 8, 100 + 16 * (int)y + 8);
            unsigned ch;

            for (ch = 0; ch < 3; ch++) {
                double w = x == 0 ? byte_of(BACK, 16u - 8u * ch)
                                  : want(OP_REVSUBTRACT, SRCALPHA, ONE, x, y, 1.0, false, ch);

                ASSERT(fabs((double)p[ch] - w) <= 2.0);
            }
        }
    }
    ASSERT_EQ(0u, unsupported());
    end();
    PASS();
}

// the alpha written (a back buffer with alpha: GX's RGBA6, six bits a channel): Ad - As Fs, as Direct3D's blend of
// the alpha by the same op and factors
TEST the_alpha_written(void) {
    unsigned i;

    begin(0x12); // LIN_A8R8G8B8
    states();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    for (i = 0; i < 4; i++) {
        blend(OP_REVSUBTRACT, k_factors[i], ONE);
        quad(VB + 0x100u * i, 40.0f + 100.0f * (float)i, 100.0f, 0xFF000000u);
    }
    present();
    for (i = 0; i < 4; i++) {
        double e = quad_error(40 + 100 * (int)i, 100, OP_REVSUBTRACT, k_factors[i], ONE, 1.0, false, true);

        printf("revsub factor 0x%X, the alpha written (six bits): within %.2f\n", (unsigned)k_factors[i], e);
        ASSERT(e <= 5.0); // (a six-bit step is 4.05)
    }
    ASSERT_EQ(0u, unsupported());
    end();
    PASS();
}

// With the alpha test on (GREATER 0: every texel passes) As is passed on for it, so Ad - As is written, not Direct3D's
// Ad - As Fs: in an EFB with alpha (which the targets copied out of it keep) counted where the alpha is written, the
// colour Direct3D's still (as with the test off, GX's RGBA6); not counted for ONE (Ad - As is Direct3D's) or with
// COLORWRITEENABLE's alpha bit clear
TEST the_alpha_test_with_the_alpha_written_is_counted(void) {
    static const uint32_t factors[2] = {SRCALPHA, INVSRCCOLOR};
    unsigned i;

    begin(0x12); // LIN_A8R8G8B8
    states();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC, 0x204); // GREATER
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_REVSUBTRACT, ONE, ONE);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    blend(OP_REVSUBTRACT, SRCALPHA, ONE);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0x00010101u); // (the alpha not written)
    quad(VB + 0x100u, 140.0f, 100.0f, 0xFF000000u);
    ASSERT_EQ(0u, unsupported());
    ASSERT_EQ(0u, g_blend_op_lines);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORWRITEENABLE, 0x01010101u);
    for (i = 0; i < 2; i++) {
        blend(OP_REVSUBTRACT, factors[i], ONE);
        quad(VB + 0x200u + 0x100u * i, 240.0f + 100.0f * (float)i, 100.0f, 0xFF000000u);
        ASSERT_EQ(i + 1u, unsupported()); // (each draw counted)
    }
    ASSERT_EQ(1u, g_blend_op_lines);
    present();
    // (GX's RGBA6, six bits a channel: the colour within two of its steps, 8.1, the alpha within one and a bit, 5)
    ASSERT(quad_error(40, 100, OP_REVSUBTRACT, ONE, ONE, 1.0, false, false) <= 8.1);
    ASSERT(quad_error(40, 100, OP_REVSUBTRACT, ONE, ONE, 1.0, false, true) <= 5.0);
    ASSERT(quad_error(140, 100, OP_REVSUBTRACT, SRCALPHA, ONE, 1.0, false, false) <= 8.1);
    ASSERT(quad_error(140, 100, OP_REVSUBTRACT, ZERO, ONE, 1.0, false, true) <= 5.0); // (the background's alpha kept)
    for (i = 0; i < 2; i++) {
        int x0 = 240 + 100 * (int)i;
        double colour = quad_error(x0, 100, OP_REVSUBTRACT, factors[i], ONE, 1.0, false, false);
        double as_one = quad_error(x0, 100, OP_REVSUBTRACT, ONE, ONE, 1.0, false, true);
        double d3d = quad_error(x0, 100, OP_REVSUBTRACT, factors[i], ONE, 1.0, false, true);

        printf("revsub factor 0x%X, the alpha test on: colour within %.2f, the alpha Ad - As within %.2f, %.2f from "
               "Direct3D's\n", (unsigned)factors[i], colour, as_one, d3d);
        ASSERT(colour <= 8.1);
        ASSERT(as_one <= 5.0);
        ASSERT(d3d > 20.0); // (what the count is for)
    }
    end();
    PASS();
}

// The kept programs: a REVSUBTRACT draw between two draws of the same states blended by ADD (SRCALPHA, INVSRCALPHA),
// nothing else set between them, each drawn its own way (the factor's stage keyed: not the ADD draws' program)
TEST kept_programs_do_not_mix(void) {
    begin(0);
    states();
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_ADD, SRCALPHA, INVSRCALPHA);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    blend(OP_REVSUBTRACT, SRCCOLOR, ONE);
    quad(VB + 0x100u, 140.0f, 100.0f, 0xFF000000u);
    blend(OP_ADD, SRCALPHA, INVSRCALPHA);
    quad(VB + 0x200u, 240.0f, 100.0f, 0xFF000000u);
    blend(OP_REVSUBTRACT, SRCCOLOR, ONE);
    quad(VB + 0x300u, 340.0f, 100.0f, 0xFF000000u);
    present();
    ASSERT(quad_error(40, 100, OP_ADD, SRCALPHA, INVSRCALPHA, 1.0, false, false) <= 2.0);
    ASSERT(quad_error(140, 100, OP_REVSUBTRACT, SRCCOLOR, ONE, 1.0, false, false) <= 2.0);
    ASSERT(quad_error(240, 100, OP_ADD, SRCALPHA, INVSRCALPHA, 1.0, false, false) <= 2.0);
    ASSERT(quad_error(340, 100, OP_REVSUBTRACT, SRCCOLOR, ONE, 1.0, false, false) <= 2.0);
    ASSERT_EQ(0u, unsupported());
    end();
    PASS();
}

// a pixel shader's program (r0 = t0 v0, the final combiner off) gets the factor's stage too. (xi trim: the device takes
// no pixel shader now, counts it unsupported and draws with the texture stages, whose defaults draw r0 = t0 v0 too: the
// factor's stage after them)
TEST a_pixel_shader_program(void) {
    uint32_t def[60];

    begin(0);
    states();
    memset(def, 0, sizeof def);
    def[0] = 0x18140000u;  // PSALPHAINPUTS0: t0.a, v0.a
    def[34] = 0x08040000u; // PSRGBINPUTS0: t0, v0
    def[26] = 0x000000C0u; // PSALPHAOUTPUTS0: AB to r0
    def[45] = 0x000000C0u; // PSRGBOUTPUTS0
    def[53] = 1u;          // PSCOMBINERCOUNT: one
    def[54] = 1;           // PSTEXTUREMODES: stage 0 PROJECT2D
    wl_d3d8_set_pixel_shader(g_dev, def, 60);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_REVSUBTRACT, SRCALPHA, ONE);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    blend(OP_REVSUBTRACT, INVSRCCOLOR, ONE);
    quad(VB + 0x100u, 140.0f, 100.0f, 0xFF000000u);
    // (the same blended by ADD, then by REVSUBTRACT again: the key's head made again)
    blend(OP_ADD, SRCALPHA, INVSRCALPHA);
    quad(VB + 0x200u, 240.0f, 100.0f, 0xFF000000u);
    blend(OP_REVSUBTRACT, SRCALPHA, ONE);
    quad(VB + 0x300u, 340.0f, 100.0f, 0xFF000000u);
    present();
    {
        double e0 = quad_error(40, 100, OP_REVSUBTRACT, SRCALPHA, ONE, 1.0, false, false);
        double e1 = quad_error(140, 100, OP_REVSUBTRACT, INVSRCCOLOR, ONE, 1.0, false, false);

        printf("revsub, a pixel shader's: SRCALPHA within %.2f, INVSRCCOLOR within %.2f\n", e0, e1);
        ASSERT(e0 <= 2.0 && e1 <= 2.0);
        ASSERT(quad_error(240, 100, OP_ADD, SRCALPHA, INVSRCALPHA, 1.0, false, false) <= 2.0);
        ASSERT(quad_error(340, 100, OP_REVSUBTRACT, SRCALPHA, ONE, 1.0, false, false) <= 2.0);
    }
    ASSERT_EQ(0u, g_blend_op_lines);
    end();
    PASS();
}

// a table fog of a colour (GX's, after the TEV) with SRCCOLOR: not exact, counted
TEST a_table_fog_is_counted(void) {
    begin(0);
    states();
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGENABLE, 1);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGTABLEMODE, 3); // LINEAR
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_FOGCOLOR, FOG);
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, BACK, 1.0f, 0);
    blend(OP_REVSUBTRACT, SRCCOLOR, ONE);
    quad(VB, 40.0f, 100.0f, 0xFF000000u);
    present();
    ASSERT_EQ(1u, g_blend_op_lines);
    end();
    PASS();
}

SUITE(d3d8_revsub_suite) {
    RUN_TEST(each_factor_as_direct3d);
    RUN_TEST(the_old_switch_drops_the_factor);
    RUN_TEST(with_the_vertex_fog);
    RUN_TEST(the_alpha_test_reads_the_source_alpha);
    RUN_TEST(the_alpha_written);
    RUN_TEST(the_alpha_test_with_the_alpha_written_is_counted);
    RUN_TEST(kept_programs_do_not_mix);
    RUN_TEST(a_pixel_shader_program);
    RUN_TEST(a_table_fog_is_counted);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_revsub_suite);
    GREATEST_MAIN_END();
}
