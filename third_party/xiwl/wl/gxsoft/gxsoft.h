// SPDX-License-Identifier: MIT
// A software GX for the host (gxsoft.c): what a program asks of GX through wl/platform on the host
// (the direct layer, gx_direct.h; TEV programs, tev.h; render targets, gx_target.h; frames) drawn
// into an EFB on the processor, the way the console's GX draws it, so that a host build or a
// replayed capture shows the frames a Wii would show without a Wii or Dolphin. It attaches to the
// host backend of wl/platform as its renderer (host/gx_renderer_host.h) and reads the state each
// draw is made with from the host's recorders.
//
// What it does, as GX (and Dolphin, against which it is checked) does it:
//  - vertices: the position through the identity position matrix and the projection as GX keeps
//    it (its six numbers: an orthographic one x' = p0 x + p1, y' = p2 y + p3, z' = p4 z + p5, w 1;
//    a perspective one x' = p0 x + p1 z, y' = p2 y + p3 z, z' = p4 z + p5, w -z; the rest of the
//    matrix is not looked at), clipped where z' leaves [-w, 0] (the near and far planes) or w
//    nears 0, then the viewport (depth 0..1 as 1 + z' / w); the texture coordinates through
//    GX_TG_MTX2x4 identity generators (a coordinate the layout does not send is generated from the
//    position, as the Wii backend does), the colours unlit from the vertex;
//  - primitives: triangle lists, strips (every other one reversed), fans, quads (two triangles),
//    lines and points one pixel wide; culling by the winding on the screen (y down: a triangle
//    whose corners run clockwise is GX's front face, GX_CULL_FRONT discards it, as Dolphin
//    measures it); pixels sampled at 7/12 of a pixel, the top-left rule on edges; attributes
//    interpolated for the perspective, the depth across the screen;
//  - textures: each stage's own lookup (its texture map at its texture coordinate), decoded from
//    GX's formats with wl/codec (CMPR's 5/8 : 3/8 blend, colour-indexed through their TLUT), the
//    ramp (wl_gx_ramp_bind), clamp, repeat and mirror (clamp for a size that is not a power of
//    two, as the Wii backend forces), nearest and bilinear filtering with GX's 7-bit fractions,
//    mipmaps by a level of detail from the coordinates' derivatives;
//  - the TEV program stage by stage (wl_tev_eval_stages: konst, swap tables, colour channels),
//    its output as GX hands it on (8 bits), the alpha compare, the depth test before or after
//    texturing, blending (GX's factors, subtract), the colour and alpha updates;
//  - the EFB: 640 by 528 pixels, RGBA6_Z24 (six bits a channel) or RGB8_Z24 (alpha reads 255) as
//    wl_gx_set_efb_alpha chose, a 24-bit depth; copies out of it into textures (render targets,
//    wl_gx_copy_efb_texture) in GX's tile order, the parked back buffer put back, clear quads, and
//    the display copy of each frame.
//  - the display copy into the XFB, for the picture the TV shows (WlGxSoftConfig.tv,
//    wl_gxsoft_display_copy): the copy's vertical filter, Y scale and gamma, the RGB-to-YCbCr
//    conversion with its chroma down-sampling (wl/platform/xfb.h), a narrow copy's columns placed in
//    the XFB with its bars black.
// Not modelled: indirect texturing, fog, logic ops, dithering, anti-aliasing (the copy's sample
// pattern is taken as pixel-centred), GX's texture cache (memory is read as it is at the draw; a
// texture whose memory changed is noticed by its bytes).
//
// Host and ppc-be only (it needs wl/platform's host backend). One at a time, as there is one GX.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "wl/base/base.h"

#define WL_GXSOFT_EFB_WIDTH 640u
#define WL_GXSOFT_EFB_HEIGHT 528u

// a draw's state that GX takes as it is, though it is probably not what was meant
enum {
    WL_GXSOFT_ISSUE_TEV_INVALID = 1u << 0, // the TEV program has errors (wl_tev_validate): computed anyway
    WL_GXSOFT_ISSUE_NO_CHANNEL = 1u << 1,  // a stage reads a colour channel the layout does not send (0)
    WL_GXSOFT_ISSUE_NO_TEXCOORD = 1u << 2, // a stage reads a texture coordinate no generator makes (0)
    WL_GXSOFT_ISSUE_NO_TEXTURE = 1u << 3,  // a stage reads a texture map nothing was loaded into (0)
    WL_GXSOFT_ISSUE_NO_TLUT = 1u << 4,     // a colour-indexed texture without its TLUT (0)
    // a triangle's texture coordinate beyond what GX's texture unit holds: the texel coordinate space is +-64K
    // texels and a primitive spans at most 128K of them (GX.pdf 8.3.4; a repeating texture's coordinates are
    // moved toward 0 by whole repeats first, GXSetTexCoordBias): drawn here as asked, on the console the texture
    // wraps and moves over the whole triangle (GPG IV-3.5)
    WL_GXSOFT_ISSUE_TEXEL_RANGE = 1u << 5,
    // a triangle's projected coordinate whose q is not of one sign at its corners: GX does not clip (s, t, q)
    // (GPG IV-3.5, "Complications when q is greater than zero": "multiple aberrant sheared copies of the texture
    // scintillate and strobe over the triangle"); drawn here divided at each pixel
    WL_GXSOFT_ISSUE_Q_SIGN = 1u << 6,
    WL_GXSOFT_ISSUES = 7
};

// What one primitive did.
typedef struct WlGxSoftDraw {
    uint32_t index;        // primitives since the attach
    uint8_t prim;          // WlGxDirectPrim
    uint32_t vertices;
    uint32_t triangles;    // triangles (lines, points) assembled
    uint32_t culled;       // ...culled by the winding
    uint32_t clipped;      // ...left with nothing by the near and far planes
    // ...drawn across w = 0 (a vertex behind the eye, part of it on the screen) with colours that differ:
    // the case of HW2 errata 1.2, whose colours the console extrapolates (wl_gxsoft_clip_model)
    uint32_t straddling;
    // ...drawn truly clipped by GX's transform unit: a vertex beyond the guard band (+-2 w in x or y) or
    // the near or far plane (GX.pdf 5.3 p36-37: the slow path, and the XF stall bug's condition, HW2 errata 1.4)
    uint32_t true_clipped;
    uint32_t pixels;       // pixels covered within the scissor
    uint32_t z_failed;     // ...that failed the depth test
    uint32_t alpha_failed; // ...that failed the alpha compare
    uint32_t written;      // ...that reached the EFB
    uint32_t issues;       // WL_GXSOFT_ISSUE_* bits
    float x0, y0, x1, y1;  // the bounds of what was covered (pixels), when anything was
} WlGxSoftDraw;

// The display copy as GX makes it (GX.txt 12.1; the console's: wl/platform/wii/gx_wii.c setup_copy and
// end_frame), its settings: the vertical filter's seven weights in 64ths (GXSetCopyFilter: with the
// pixel-centred sample pattern of a copy without antialiasing, the line above takes the first two, the
// line itself the next three, the line below the last two; lines beyond the source clamped to its
// first and last, GXSetCopyClamp's top and bottom); the XFB's lines (GXSetDispCopyYScale: each XFB line
// from the source line its place falls on, in steps of 1/256 of a line; 0: the source's, no scale);
// and the gamma in tenths (GXSetDispCopyGamma: 10 none, 17, 22; a value is raised to 10 / gamma).
// The weighted sum is rounded to the nearest and clamped; the console's own rounding is not known
// beyond the sum of 64 being the identity.
typedef struct WlGxSoftDisplayCopy {
    uint8_t vfilter[7];
    uint32_t lines;
    uint32_t gamma10;
} WlGxSoftDisplayCopy;

// The console's (libogc's render modes for 480p and 480i, which gx_wii.c copies with: 0,0,21,22,21,0,0,
// no filter; no Y scale; gamma 1.0)
void wl_gxsoft_display_copy_default(WlGxSoftDisplayCopy *c);
// the XFB's lines for a source of `src_h` lines
uint32_t wl_gxsoft_display_copy_lines(const WlGxSoftDisplayCopy *c, uint32_t src_h);
// The display copy of `rgba`'s (RGBA8 rows of `stride` pixels) columns [src_x, src_x + src_w) of lines
// [0, src_h) into `xfb` (4:2:2, `width` pixels a line, wl_gxsoft_display_copy_lines lines) from column
// dst_x, its other columns black (the console's bars, blackened by its processor). WL_ERR_ARG for an
// odd column or width, or a copy outside the XFB.
WlResult wl_gxsoft_display_copy(const uint8_t *rgba, uint32_t stride, uint32_t src_x, uint32_t src_w, uint32_t src_h,
                                uint32_t dst_x, uint32_t width, const WlGxSoftDisplayCopy *c, uint8_t *xfb);

typedef struct WlGxSoftConfig {
    // each display copy (wl_gx_end_frame): the picture, `width` by `height` RGBA8 rows (NULL: none)
    void (*frame)(void *user, const uint8_t *rgba, uint32_t width, uint32_t height);
    // each primitive, once drawn (NULL: none)
    void (*draw)(void *user, const WlGxSoftDraw *draw);
    void *user;
    // each display copy, after `frame`: the XFB it makes, the picture the TV shows (wl_gxsoft_display_copy
    // with tv_copy, of the display copy's rectangle), `width` pixels by `lines` of 4:2:2 (NULL: none;
    // wl/platform/xfb.h decodes it). tv_copy's gamma10 0: wl_gxsoft_display_copy_default's.
    void (*tv)(void *user, const uint8_t *yuyv, uint32_t width, uint32_t lines);
    WlGxSoftDisplayCopy tv_copy;
} WlGxSoftConfig;

typedef struct WlGxSoftStats {
    uint32_t frames, draws, triangles, culled, clipped, pixels, written;
    uint32_t copies, restores, clears;
    uint32_t restored; // pixels the restores wrote (within the scissor): the EFB traffic of putting the back buffer back
    uint32_t issue_draws[WL_GXSOFT_ISSUES]; // draws with each issue, by bit number
    uint32_t textures_decoded;              // texture images decoded (again when their bytes changed)
    uint32_t straddling, true_clipped;      // triangles, as WlGxSoftDraw counts them
    uint32_t straddling_draws;              // primitives with any straddling triangle
} WlGxSoftStats;

// How a clipped triangle's colours are drawn.
//  - WL_GXSOFT_CLIP_FLOAT (the default): every attribute interpolated for the perspective, the clip
//    points' colours where the edge crosses the plane: the picture the program meant.
//  - WL_GXSOFT_CLIP_HARDWARE: as the console's GX draws them. The rasterized colours run linearly across
//    the screen (not for the perspective), and a clip point's colour is HW2 errata 1.2's
//    (v1 F w1 + v2 (1 - F) w2) / (w1 F + w2 (1 - F)), F the clip-space fraction, which extrapolates
//    where one w is below 0 (GC Graphics Programmer's Guide, HW2 Errata 1.2 IV-1; HW1 Errata), held
//    to 0..255 (the erratum: "color values going out of range"); the guard band +-2 w (GX.pdf 5.3).
//  - WL_GXSOFT_CLIP_HARDWARE_WRAP: the same, the out-of-range colour wrapped to 8 bits instead
//    (tf-clip-bug.c's "the colors can flip around!"): which of the two the console does is not written.
// WL_GXSOFT_CLIP=hw or =wrap in the environment chooses at the attach.
typedef enum WlGxSoftClip {
    WL_GXSOFT_CLIP_FLOAT = 0,
    WL_GXSOFT_CLIP_HARDWARE = 1,
    WL_GXSOFT_CLIP_HARDWARE_WRAP = 2
} WlGxSoftClip;
void wl_gxsoft_clip_model(WlGxSoftClip model);

// Attaches the software GX as the host GX's renderer (cfg may be NULL), its EFB black with the far
// depth. WL_ERR_NOMEM without memory for the EFB.
WlResult wl_gxsoft_attach(const WlGxSoftConfig *cfg);
// Detaches it and gives its memory back.
void wl_gxsoft_detach(void);
bool wl_gxsoft_attached(void);
void wl_gxsoft_stats(WlGxSoftStats *out);
// The EFB's colour as GX holds it (six-bit channels widened as a copy widens them), RGBA8 rows of
// WL_GXSOFT_EFB_WIDTH pixels, WL_GXSOFT_EFB_HEIGHT of them; NULL when not attached.
const uint8_t *wl_gxsoft_efb(void);
// A pixel's depth (24 bits), 0xFFFFFFFF outside the EFB or when not attached.
uint32_t wl_gxsoft_depth(uint32_t x, uint32_t y);
// A test of each pixel ahead of the depth test, and what became of each pixel it passed (the depth
// test failed or passed; nothing when the alpha compare discarded it): the NV2A's stencil for the
// host's reference pictures (xbox/gpu/nv2a_stencil.h, xbox_nv2a_replay --stencil-sw). NULL: none.
typedef struct WlGxSoftPixelTest {
    bool (*test)(void *user, uint32_t x, uint32_t y);
    void (*result)(void *user, uint32_t x, uint32_t y, bool z_passed);
    void *user;
    // (may be NULL) a test at the NV2A's place of its stencil test: after the alpha compare, just
    // ahead of the depth test (before an early depth test, which comes before the alpha compare;
    // before the blend when there is no depth test); false drops the pixel (xbox/tests/gpu's
    // stencil oracle)
    bool (*test_late)(void *user, uint32_t x, uint32_t y);
} WlGxSoftPixelTest;
void wl_gxsoft_pixel_test(const WlGxSoftPixelTest *t);
// A short name of an issue bit's number, for logs.
const char *wl_gxsoft_issue_name(unsigned bit);
