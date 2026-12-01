// SPDX-License-Identifier: MIT
// The software GX (gxsoft.h): wl/platform's host GX renderer.
#include "wl/gxsoft/gxsoft.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/hash.h"
#include "wl/codec/gx_tex.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_renderer_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"
#include "wl/platform/xfb.h"

#define EFB_W WL_GXSOFT_EFB_WIDTH
#define EFB_H WL_GXSOFT_EFB_HEIGHT
#define Z_FAR 0x00FFFFFFu

enum {
    // a vertex's numbers: the clip-space position, two colours (0..255), eight coordinates, their q
    // (1 but for a projected one's, which s and t are divided by at each pixel)
    A_CLIP = 0,
    A_COLOR = 4,
    A_TEX = 12,
    A_TQ = 28,
    // the parts of z' and w float32 drops (the exact product's less the float's), for the depth: vertex_depth
    A_ZLO = 36,
    A_WLO = 37,
    A_COUNT = 38,
    CLIP_MAX = 16,
    DECODED_MAX = 96,
    LEVELS_MAX = 11,
    LOOKUPS_MAX = 16
};

// The console's set-up (card 38's gxconf, the console against the models): a vertex's screen position snapped
// down to a twelfth of a pixel in GX's own coordinates (the viewport's 342 added: GX.pdf's XF viewport), each pixel
// covered and its depth taken at its centre, (x + 1/2, y + 1/2), from the plane through the snapped vertices. From
// that rule the integer-placed triangles of tri_basic, viewport_narrow and fan cover exactly the console's pixels
// (20, 10 and 6 differed at Dolphin's 7/12 without the snap), the depths of tri_depth_colour and depth_floor are the
// console's to 3 units of 2^24 (945 and 3 off before), and near_clip's 10,000-unit offset is the clip points' snap
// across a steep depth. Which way the transform unit rounds a vertex that lands within an ulp of a twelfth is not
// known (gxconf: depth_floor's corners went below theirs): positions here are the float numbers' own. "sampleold"
// (WL_GXSOFT_SAMPLEOLD): no snap, sampled at Dolphin's 7/12, as before
#define SAMPLE_OFFSET (7.0 / 12.0)
#define SAMPLE_CENTRE 0.5
#define SNAP_STEPS 12.0
#define GX_SCREEN_OFFSET 342.0
// how far beyond the viewport x and y are clipped (in its half-sizes): far enough never to be seen
#define GUARD 8.0f
// ...as the console's GX does: its guard band, +-2 w (GX.pdf 5.3 p36-37, Figure 5-3)
#define GUARD_GX 2.0f

typedef struct Level {
    uint32_t w, h;
    uint8_t *rgba;
} Level;

// a texture image decoded from GX's format into RGBA8 levels
typedef struct Decoded {
    const void *image;
    uint8_t format, mips;
    uint16_t width, height;
    const void *tlut;
    uint8_t tlut_format;
    uint16_t tlut_count;
    size_t source_bytes;
    uint64_t hash;
    bool checked; // since the texture cache was last emptied
    uint32_t used;
    uint32_t levels;
    Level level[LEVELS_MAX];
    uint8_t *memory;
} Decoded;

// what one TEV stage's lookup samples
typedef struct Lookup {
    uint8_t texcoord, map;
    const Decoded *d;
    uint8_t wrap_s, wrap_t, min_filter, mag_filter;
    float lod_bias;
    bool lod; // the level of detail matters (mipmaps, or a minifying filter unlike the magnifying one)
} Lookup;

// a vertex on the screen: its position, depth (0..1), 1 / w and attributes over w
typedef struct SVertex {
    double x, y;
    float z, iw;
    double zd; // the console's depth at the vertex, in 24-bit steps (vertex_depth)
    float a[A_COUNT];
} SVertex;

typedef struct Plan {
    const WlHostGxDirect *st;
    const WlTevProgram *tev;
    float p[6];
    bool orthographic;
    float vx, vy, vw, vh;
    int sx0, sy0, sx1, sy1; // the scissor ∩ the EFB, exclusive ends
    unsigned channels;      // colour channels sent (0..2)
    unsigned texgens;       // texture coordinates generated
    unsigned need_colors;   // channels the stages read (bit 0, bit 1)
    unsigned need_tex;      // coordinates the lookups read
    unsigned lookup_count;
    Lookup lookups[LOOKUPS_MAX];
    int8_t stage_lookup[WL_TEV_MAX_STAGES];
    WlGxSoftDraw info;
    // the clip model (wl_gxsoft_clip_model): the console's colours (affine on the screen, HW2 errata 1.2's
    // clip points), wrapped rather than held; the guard band's half-width in w
    bool hw, wrap;
    float guard;
    // a clip point found from the edge's first end, whichever side it is on (WL_GXSOFT_CLIPOLD)
    bool clip_old;
    // (the console model, not "edgeold") the triangle's texture coordinates halved this many times, by
    // coordinate and axis (texcoord_note: an extent over GX's 128K texels)
    uint8_t tex_halve[8][2];
} Plan;

static struct {
    bool attached;
    WlGxSoftConfig cfg;
    bool efb_alpha; // RGBA6_Z24 (else RGB8_Z24)
    uint8_t *color; // EFB_W * EFB_H * 4, as the pixels read back
    uint32_t *depth;
    uint32_t clear_rgba;
    // the display copy's rectangle (display_rect): the EFB's columns [disp_x, disp_x + disp_w) shown from
    // column disp_dst (disp_w 0: all of it), and whether it changed since the last frame began
    uint32_t disp_x, disp_w, disp_dst;
    bool disp_changed;
    WlGxSoftStats stats;
    uint8_t clip_model; // WlGxSoftClip
    bool clip_old;      // WL_GXSOFT_CLIPOLD in the environment at the attach
    bool sample_old;       // WL_GXSOFT_SAMPLEOLD in the environment at the attach
    bool edge_old;         // WL_GXSOFT_EDGEOLD: the console model's rules for non-finite corners, clip points and
                           // texel extents as before (edge cases: clip_polygon, texcoord_note)
    bool dither_old;    // WL_GXSOFT_DITHEROLD: an RGBA6 pixel truncated, never dithered (as before)
    bool blend_old;     // WL_GXSOFT_BLENDOLD: a blend's sum rounded (+128 before the shift), as before
    bool tex_old;       // WL_GXSOFT_TEXOLD: texture coordinates in floats and unquantized, as before
    bool screen_old;    // WL_GXSOFT_SCREENOLD: the viewport's arithmetic in doubles, as before
    bool divide_old;    // WL_GXSOFT_DIVIDEOLD: x/w and y/w with float32's own 1/w, as before
    bool depth_old;     // WL_GXSOFT_DEPTHOLD: the depth Z (1 + z/w) in floats, rounded, as before
    bool fog_old;       // WL_GXSOFT_FOGOLD: the fog from each pixel's own depth and the exact planes, as before
    bool xfmul_old;     // WL_GXSOFT_XFMULOLD: the position matrix multiplied as IEEE does (0 x inf NaN), as before
    uint32_t draw_index;
    uint32_t use;
    Decoded decoded[DECODED_MAX];
    WlTevProgram fallback;
} g;

// ---- the EFB --------------------------------------------------------------------------------------

// a channel as the EFB keeps it (RGBA6: six bits, widened as reads and copies widen them)
static uint8_t efb_channel(uint32_t v) {
    if (g.efb_alpha) {
        uint32_t six = (v & 0xFFu) >> 2;
        return (uint8_t)(six << 2 | six >> 4);
    }
    return (uint8_t)v;
}

static void efb_store(uint8_t *px, const uint8_t rgba[4], bool colour, bool alpha) {
    if (colour) {
        px[0] = efb_channel(rgba[0]);
        px[1] = efb_channel(rgba[1]);
        px[2] = efb_channel(rgba[2]);
    }
    if (alpha) {
        px[3] = g.efb_alpha ? efb_channel(rgba[3]) : 255u;
    }
}

// GX's dither (GX.pdf 11.4, man GXSetDither): with an RGBA6 EFB each colour channel's eight bits become six as
// ((c - (c >> 6)) << 2 + B[y & 3][x & 3]) >> 4 (Equation 11-7, "approximation actually used"), B the 4x4 Bayer
// matrix of Equation 11-3 (rows y, columns x, screen-aligned). Card 38's console matched it exactly: its RGBA6 cases
// (tri_basic_rgba6, tri_depth_colour_rgba6) are their RGB8 twins put through it, 19200 of 19200 samples each. The
// alpha is not dithered here (the SDK speaks of the colour components; the console's conformance cases say).
static const uint8_t k_bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

static uint8_t efb_channel_dithered(uint32_t v, int x, int y) {
    uint32_t six = (((v - (v >> 6)) << 2) + k_bayer[y & 3][x & 3]) >> 4;

    return (uint8_t)(six << 2 | six >> 4);
}

// a drawn pixel's store: efb_store, dithered when the EFB is RGBA6 and the dither on
static void efb_store_drawn(uint8_t *px, const uint8_t rgba[4], bool colour, bool alpha, bool dither, int x, int y) {
    if (colour && dither && g.efb_alpha && !g.dither_old) {
        px[0] = efb_channel_dithered(rgba[0], x, y);
        px[1] = efb_channel_dithered(rgba[1], x, y);
        px[2] = efb_channel_dithered(rgba[2], x, y);
        colour = false;
    }
    efb_store(px, rgba, colour, alpha);
}

static void efb_fill(int x0, int y0, int x1, int y1, bool colour, uint32_t rgba, bool depth, uint32_t z) {
    uint8_t c[4] = {(uint8_t)(rgba >> 24), (uint8_t)(rgba >> 16), (uint8_t)(rgba >> 8), (uint8_t)rgba};
    int x, y;

    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > (int)EFB_W ? (int)EFB_W : x1;
    y1 = y1 > (int)EFB_H ? (int)EFB_H : y1;
    for (y = y0; y < y1; y++) {
        for (x = x0; x < x1; x++) {
            size_t i = (size_t)y * EFB_W + (size_t)x;

            if (colour) {
                efb_store(&g.color[i * 4u], c, true, true);
            }
            if (depth) {
                g.depth[i] = z;
            }
        }
    }
}

static uint32_t depth24(float depth) {
    double d = (double)depth * 16777215.0;

    if (!(d > 0.0)) {
        return 0;
    }
    return d >= 16777215.0 ? Z_FAR : (uint32_t)(d + 0.5);
}

// ---- textures -------------------------------------------------------------------------------------

static void decoded_free(Decoded *d) {
    free(d->memory);
    memset(d, 0, sizeof *d);
}

static uint64_t source_hash(const void *image, size_t bytes, const void *tlut, uint16_t tlut_count) {
    uint64_t h = wl_fnv1a64(image, bytes);

    if (tlut != NULL) {
        h = wl_fnv1a64_update(h, tlut, (size_t)tlut_count * 2u);
    }
    return h;
}

static bool decode(Decoded *d) {
    size_t total = 0, offset = 0;
    uint32_t l, w = d->width, h = d->height;
    WlGxcFormat format = (WlGxcFormat)d->format;
    uint8_t palette[256 * 4];

    d->levels = d->mips == 0 ? 1u : d->mips;
    if (d->levels > LEVELS_MAX) {
        d->levels = LEVELS_MAX;
    }
    for (l = 0; l < d->levels; l++) {
        total += (size_t)w * h * 4u;
        w = w > 1u ? w >> 1 : 1u;
        h = h > 1u ? h >> 1 : 1u;
    }
    d->memory = malloc(total);
    if (d->memory == NULL) {
        return false;
    }
    if (format == WL_GXC_C4 || format == WL_GXC_C8) {
        uint32_t count = d->tlut != NULL ? d->tlut_count : 0u;

        memset(palette, 0, sizeof palette);
        if (count > 256u) {
            count = 256u;
        }
        if (count != 0) {
            wl_gxc_tlut_decode((WlGxcTlutFormat)d->tlut_format, d->tlut, count, palette);
        }
    }
    w = d->width;
    h = d->height;
    total = 0;
    for (l = 0; l < d->levels; l++) {
        size_t bytes = wl_gxc_tex_bytes(format, w, h);
        Level *level = &d->level[l];

        level->w = w;
        level->h = h;
        level->rgba = d->memory + total;
        if (format == WL_GXC_C4 || format == WL_GXC_C8) {
            size_t n = (size_t)w * h, i;
            uint8_t *indices = malloc(n);

            if (indices == NULL || wl_gxc_decode_ci(format, (const uint8_t *)d->image + offset, bytes, w, h, indices) == 0) {
                memset(level->rgba, 0, n * 4u);
            } else {
                for (i = 0; i < n; i++) {
                    memcpy(level->rgba + i * 4u, palette + (size_t)indices[i] * 4u, 4);
                }
            }
            free(indices);
        } else if (wl_gxc_decode(format, (const uint8_t *)d->image + offset, bytes, w, h, level->rgba) == 0) {
            memset(level->rgba, 0, (size_t)w * h * 4u);
        }
        total += (size_t)w * h * 4u;
        offset += bytes;
        w = w > 1u ? w >> 1 : 1u;
        h = h > 1u ? h >> 1 : 1u;
    }
    d->source_bytes = offset;
    g.stats.textures_decoded++;
    return true;
}

// a texture's bytes in GX's format, its levels one after the other (as decode reads them)
static size_t source_size(uint8_t format, uint16_t width, uint16_t height, uint8_t mips) {
    uint32_t l, levels = mips == 0 ? 1u : mips, w = width, h = height;
    size_t bytes = 0;

    levels = levels > LEVELS_MAX ? LEVELS_MAX : levels;
    for (l = 0; l < levels; l++) {
        bytes += wl_gxc_tex_bytes((WlGxcFormat)format, w, h);
        w = w > 1u ? w >> 1 : 1u;
        h = h > 1u ? h >> 1 : 1u;
    }
    return bytes;
}

// The decoded image of a texture object (or the ramp). Kept by what it is (its bytes' hash, format,
// size, levels and palette), not where it is: the host memory a texture lands in changes with the
// heap from build to build, and what is decoded must not. Its address only saves the hash: an image
// found at the same address since the texture cache was last emptied is taken as unchanged.
static const Decoded *decoded_get(const void *image, uint8_t format, uint16_t width, uint16_t height, uint8_t mips,
                                  const WlGxTlut *tlut) {
    Decoded *slot = NULL;
    unsigned i;
    const void *tlut_entries = tlut != NULL ? tlut->entries : NULL;
    uint16_t tlut_count = tlut != NULL ? tlut->count : 0u;
    uint8_t tlut_format = tlut != NULL ? tlut->format : 0u;
    uint64_t h;

    if (image == NULL || format >= WL_GXC_FORMAT_COUNT || width == 0 || height == 0) {
        return NULL;
    }
    mips = mips == 0 ? 1u : mips;
    g.use++;
    // (the same address, checked since the cache was emptied)
    for (i = 0; i < DECODED_MAX; i++) {
        Decoded *d = &g.decoded[i];

        if (d->memory != NULL && d->checked && d->image == image && d->format == format && d->width == width &&
            d->height == height && d->mips == mips && d->tlut == tlut_entries && d->tlut_count == tlut_count &&
            d->tlut_format == tlut_format) {
            d->used = g.use;
            return d;
        }
    }
    // (the same bytes, wherever they were)
    h = source_hash(image, source_size(format, width, height, mips), tlut_entries, tlut_count);
    for (i = 0; i < DECODED_MAX; i++) {
        Decoded *d = &g.decoded[i];

        if (d->memory != NULL && d->hash == h && d->format == format && d->width == width && d->height == height &&
            d->mips == mips && d->tlut_count == tlut_count && d->tlut_format == tlut_format) {
            d->image = image;
            d->tlut = tlut_entries;
            d->checked = true;
            d->used = g.use;
            return d;
        }
        if (slot == NULL || d->memory == NULL || (slot->memory != NULL && d->used < slot->used)) {
            slot = d;
        }
    }
    decoded_free(slot);
    slot->image = image;
    slot->format = format;
    slot->width = width;
    slot->height = height;
    slot->mips = mips;
    slot->tlut = tlut_entries;
    slot->tlut_count = tlut_count;
    slot->tlut_format = tlut_format;
    if (!decode(slot)) {
        decoded_free(slot);
        return NULL;
    }
    slot->hash = h;
    slot->checked = true;
    slot->used = g.use;
    return slot;
}

static void textures_unchecked(void) {
    unsigned i;

    for (i = 0; i < DECODED_MAX; i++) {
        g.decoded[i].checked = false;
    }
}

static int wrap_coord(int i, uint32_t size, uint8_t wrap) {
    int n = (int)size;

    switch (wrap) {
    case WL_GX_WRAP_REPEAT:
        i %= n;
        return i < 0 ? i + n : i;
    case WL_GX_WRAP_MIRROR: {
        int period = 2 * n, m = i % period;

        m = m < 0 ? m + period : m;
        return m < n ? m : period - 1 - m;
    }
    default:
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    }
}

// one level's texel at the coordinates (s, t) (0..1 the image), nearest or bilinear, as GX samples
// (bilinear with 7-bit fractions, half a texel back). The console's texel coordinates are kept to 1/64 of a
// texel, a coordinate exactly on that grid one step below it (card 39's gxtex: lin_frac_s's fraction steps by
// 2/128 every second pixel, lin_frac_t's t of exactly 1.5 texels drew 126/128 of texel 1, lin_2d and coord_0's
// fractions 2/128 and 4/128 under a pixel-centre sample; coord_0 at 0, 1K, 8K, 32K, 60K and -32K texels drew the
// same picture to the sample: no precision lost to 60K). texold (WL_GXSOFT_TEXOLD): unquantized, as before
#define TEXEL_GRID 64.0
static void level_sample(const Level *lv, const Lookup *k, double s, double t, bool linear, uint32_t out[4]) {
    double u = s * lv->w, v = t * lv->h;
    int c;

    if (!g.tex_old) {
        // (a millionth of a step under: the host's own rounding of an exact coordinate is not to take it up)
        u = floor(u * TEXEL_GRID - 1.0e-6) / TEXEL_GRID;
        v = floor(v * TEXEL_GRID - 1.0e-6) / TEXEL_GRID;
    }
    if (!linear) {
        int x = wrap_coord((int)floor(u), lv->w, k->wrap_s), y = wrap_coord((int)floor(v), lv->h, k->wrap_t);
        const uint8_t *p = lv->rgba + ((size_t)y * lv->w + (size_t)x) * 4u;

        for (c = 0; c < 4; c++) {
            out[c] = (uint32_t)p[c] << 14;
        }
    } else {
        double fu = floor(u * 128.0 - 64.0), fv = floor(v * 128.0 - 64.0);
        int iu = (int)fu, iv = (int)fv;
        int x0 = iu >> 7, y0 = iv >> 7;
        uint32_t fs = (uint32_t)(iu & 0x7F), ft = (uint32_t)(iv & 0x7F);
        int xa = wrap_coord(x0, lv->w, k->wrap_s), xb = wrap_coord(x0 + 1, lv->w, k->wrap_s);
        int ya = wrap_coord(y0, lv->h, k->wrap_t), yb = wrap_coord(y0 + 1, lv->h, k->wrap_t);
        const uint8_t *p00 = lv->rgba + ((size_t)ya * lv->w + (size_t)xa) * 4u;
        const uint8_t *p10 = lv->rgba + ((size_t)ya * lv->w + (size_t)xb) * 4u;
        const uint8_t *p01 = lv->rgba + ((size_t)yb * lv->w + (size_t)xa) * 4u;
        const uint8_t *p11 = lv->rgba + ((size_t)yb * lv->w + (size_t)xb) * 4u;
        uint32_t w00 = (128u - fs) * (128u - ft), w10 = fs * (128u - ft), w01 = (128u - fs) * ft, w11 = fs * ft;

        if (!g.tex_old) {
            // (along s first, each row truncated to an integer, then along t: card 39's gxtex, coord_0's blue (both
            // fractions at work) one under the single sum's in 2048 of 4096 samples, red and green (one) the same)
            for (c = 0; c < 4; c++) {
                uint32_t r0 = (p00[c] * (128u - fs) + p10[c] * fs) >> 7, r1 = (p01[c] * (128u - fs) + p11[c] * fs) >> 7;

                out[c] = (r0 * (128u - ft) + r1 * ft) << 7;
            }
            return;
        }
        for (c = 0; c < 4; c++) {
            out[c] = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
        }
    }
}

static bool filter_linear(uint8_t filter) {
    return filter == WL_GX_FILTER_LINEAR || filter == WL_GX_FILTER_LINEAR_MIP_NEAREST ||
           filter == WL_GX_FILTER_LINEAR_MIP_LINEAR;
}

// a lookup's texel at (s, t) with the level of detail `lod` (log2 of the texels a pixel spans)
static void lookup_sample(const Lookup *k, double s, double t, float lod, uint8_t out[4]) {
    const Decoded *d = k->d;
    uint32_t acc[4], other[4];
    int c;

    if (d == NULL) {
        memset(out, 0, 4);
        return;
    }
    // (magnified below a level of detail of 0, minified at 0 and above: card 39's gxtex lod_magmin, a texel a pixel
    // (k 1 and 1.02) drawn through the minifying filter; texold: magnified at 0, as before)
    if (!k->lod || (g.tex_old ? !(lod > 0.0f) : lod < 0.0f)) {
        level_sample(&d->level[0], k, s, t, filter_linear(k->lod ? k->mag_filter : k->min_filter), acc);
    } else {
        uint8_t f = k->min_filter;
        float max_lod = (float)(d->levels - 1u);
        // (GX keeps the level of detail with five fractional bits: card 39's gxtex lod_fine, a level blended by
        // 1/32 at a level of detail of 1/32, lod_quad; texold: four, as before)
        float steps = g.tex_old ? 16.0f : 32.0f;
        float q = floorf((lod > max_lod ? max_lod : lod) * steps) / steps;

        if (f == WL_GX_FILTER_NEAREST || f == WL_GX_FILTER_LINEAR || d->levels <= 1u) {
            level_sample(&d->level[0], k, s, t, filter_linear(f), acc);
        } else if (f == WL_GX_FILTER_NEAREST_MIP_NEAREST || f == WL_GX_FILTER_LINEAR_MIP_NEAREST) {
            uint32_t l = (uint32_t)floorf(q + 0.5f);

            level_sample(&d->level[l < d->levels ? l : d->levels - 1u], k, s, t, filter_linear(f), acc);
        } else {
            uint32_t l = (uint32_t)floorf(q), frac = (uint32_t)((q - floorf(q)) * steps), n = (uint32_t)steps;

            level_sample(&d->level[l], k, s, t, filter_linear(f), acc);
            if (frac != 0 && l + 1u < d->levels) {
                level_sample(&d->level[l + 1u], k, s, t, filter_linear(f), other);
                for (c = 0; c < 4; c++) {
                    // (the texels' integers blended, the sum floored: lod_fine's 63 of 64 bands so)
                    uint32_t a0 = g.tex_old ? acc[c] : acc[c] >> 14 << 14, a1 = g.tex_old ? other[c] : other[c] >> 14 << 14;

                    acc[c] = (a0 * (n - frac) + a1 * frac) / n;
                }
            }
        }
    }
    for (c = 0; c < 4; c++) {
        out[c] = (uint8_t)(acc[c] >> 14);
    }
}

// ---- the draw's plan ------------------------------------------------------------------------------

static bool power_of_two(uint32_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

static void lookup_prepare(Plan *plan, Lookup *k) {
    const WlHostGxDirect *st = plan->st;
    uint8_t map = k->map;

    k->d = NULL;
    k->lod = false;
    if (map >= 8 || st->map_kind[map] == WL_HOST_GX_MAP_NONE) {
        plan->info.issues |= WL_GXSOFT_ISSUE_NO_TEXTURE;
        return;
    }
    if (st->map_kind[map] == WL_HOST_GX_MAP_RAMP) {
        k->d = decoded_get(wl_gx_ramp_image(), WL_GXC_I8, WL_GX_RAMP_WIDTH, WL_GX_RAMP_HEIGHT, 1, NULL);
        k->wrap_s = k->wrap_t = WL_GX_WRAP_CLAMP;
        k->min_filter = k->mag_filter = WL_GX_FILTER_NEAREST;
        k->lod_bias = 0.0f;
        return;
    }
    {
        const WlGxTexObj *tex = &st->map_objects[map];
        const WlGxSampler *sm = &tex->sampler;
        const WlGxTlut *tlut = NULL;
        bool pow2 = power_of_two(tex->width) && power_of_two(tex->height);

        if (tex->format == WL_GX_TEX_C4 || tex->format == WL_GX_TEX_C8) {
            if (!st->tlut_loaded[map]) {
                plan->info.issues |= WL_GXSOFT_ISSUE_NO_TLUT;
                return;
            }
            tlut = &st->tluts[map];
        }
        k->d = decoded_get(wl_host_gx_tex_image(tex), tex->format, tex->width, tex->height, tex->mips, tlut);
        // (as the Wii backend loads the object: clamped unless a power of two, no mip filter
        // without mipmaps)
        k->wrap_s = pow2 ? sm->wrap_s : (uint8_t)WL_GX_WRAP_CLAMP;
        k->wrap_t = pow2 ? sm->wrap_t : (uint8_t)WL_GX_WRAP_CLAMP;
        // (no mip filter without mip levels, no blend between a colour-indexed texture's levels: platform.h)
        k->min_filter = wl_gx_min_filter_legal(sm->min_filter, tex->format, tex->mips);
        k->mag_filter = sm->mag_filter;
        k->lod_bias = tex->mips > 1u ? sm->lod_bias : 0.0f;
        k->lod = k->d != NULL && (k->d->levels > 1u || filter_linear(k->min_filter) != filter_linear(k->mag_filter));
    }
}

static void plan_make(Plan *plan, WlGxDirectPrim prim, uint32_t count) {
    const WlHostGxDirect *st = wl_host_gx_direct();
    const WlTevProgram *tev = wl_host_tev_last();
    unsigned n, si;

    memset(plan, 0, sizeof *plan);
    plan->st = st;
    plan->info.index = g.draw_index++;
    plan->info.prim = (uint8_t)prim;
    plan->info.vertices = count;
    plan->info.x0 = plan->info.y0 = 1e30f;
    plan->info.x1 = plan->info.y1 = -1e30f;
    plan->hw = g.clip_model != WL_GXSOFT_CLIP_FLOAT;
    plan->wrap = g.clip_model == WL_GXSOFT_CLIP_HARDWARE_WRAP;
    plan->guard = plan->hw ? GUARD_GX : GUARD;
    plan->clip_old = g.clip_old;
    if (tev == NULL) {
        tev = &g.fallback;
    }
    plan->tev = tev;
    if (!wl_tev_validate(tev, NULL)) {
        plan->info.issues |= WL_GXSOFT_ISSUE_TEV_INVALID;
    }
    // (the six numbers GX keeps of the matrix: GX_LoadProjectionMtx)
    plan->orthographic = st->orthographic;
    plan->p[0] = st->projection[0][0];
    plan->p[2] = st->projection[1][1];
    plan->p[4] = st->projection[2][2];
    plan->p[5] = st->projection[2][3];
    if (st->orthographic) {
        plan->p[1] = st->projection[0][3];
        plan->p[3] = st->projection[1][3];
    } else {
        plan->p[1] = st->projection[0][2];
        plan->p[3] = st->projection[1][2];
    }
    plan->vx = st->viewport[0];
    plan->vy = st->viewport[1];
    plan->vw = st->viewport[2];
    plan->vh = st->viewport[3];
    plan->sx0 = (int)st->scissor[0];
    plan->sy0 = (int)st->scissor[1];
    plan->sx1 = (int)(st->scissor[0] + st->scissor[2]);
    plan->sy1 = (int)(st->scissor[1] + st->scissor[3]);
    plan->sx1 = plan->sx1 > (int)EFB_W ? (int)EFB_W : plan->sx1;
    plan->sy1 = plan->sy1 > (int)EFB_H ? (int)EFB_H : plan->sy1;
    plan->channels = st->layout.colors > 2u ? 2u : st->layout.colors;
    for (n = 0; n < 8; n++) {
        if ((st->layout.texcoords | st->layout.texcoords_generated | st->layout.texcoords_projected |
             st->layout.texcoords_normal_sphere) &
            (1u << n)) {
            plan->texgens = n + 1u;
        }
    }
    for (si = 0; si < tev->stage_count && si < WL_TEV_MAX_STAGES; si++) {
        const WlTevStage *s = &tev->stages[si];
        unsigned k;

        plan->stage_lookup[si] = -1;
        if (s->channel == WL_TEV_CH_COLOR0A0 || s->channel == WL_TEV_CH_COLOR1A1) {
            unsigned ch = s->channel - WL_TEV_CH_COLOR0A0;

            plan->need_colors |= 1u << ch;
            if (ch >= plan->channels) {
                plan->info.issues |= WL_GXSOFT_ISSUE_NO_CHANNEL;
            }
        }
        if (s->texmap == WL_TEV_NONE) {
            continue;
        }
        if (s->texcoord >= 8u || s->texcoord >= plan->texgens) {
            plan->info.issues |= WL_GXSOFT_ISSUE_NO_TEXCOORD;
        } else {
            plan->need_tex |= 1u << s->texcoord;
        }
        for (k = 0; k < plan->lookup_count; k++) {
            if (plan->lookups[k].texcoord == s->texcoord && plan->lookups[k].map == s->texmap) {
                break;
            }
        }
        if (k == plan->lookup_count) {
            plan->lookups[k].texcoord = s->texcoord;
            plan->lookups[k].map = s->texmap;
            lookup_prepare(plan, &plan->lookups[k]);
            plan->lookup_count++;
        }
        plan->stage_lookup[si] = (int8_t)k;
    }
}

// ---- vertices -------------------------------------------------------------------------------------

// whether the transform unit's product of a matrix element and a position's number is a zero: either of them
// zero or denormal, the other whatever it is, infinity included (card 40's gxxf.bin f32_special and nan_mtx;
// xbox/tests/gpu/gxxf_model.c's mul). xfmulold (WL_GXSOFT_XFMULOLD): IEEE's products, as before
static bool xf_zero(float e, float v) {
    return !g.xfmul_old && (fpclassify(e) == FP_ZERO || fpclassify(e) == FP_SUBNORMAL || fpclassify(v) == FP_ZERO ||
                            fpclassify(v) == FP_SUBNORMAL);
}

// a row of the position matrix times the position, as float32 (and, ze, exactly)
static float xf_row(const float m[4], const float pos[3], double *exact) {
    float s = 0.0f;
    double d = 0.0;
    unsigned k;

    for (k = 0; k < 4u; k++) {
        float v = k < 3u ? pos[k] : 1.0f;
        float pr = xf_zero(m[k], v) ? ((signbit(m[k]) != 0) != (signbit(v) != 0) ? -0.0f : 0.0f) : m[k] * v;

        s = k == 0 ? pr : s + pr;
        d += xf_zero(m[k], v) ? 0.0 : (double)m[k] * v;
    }
    if (exact != NULL) {
        *exact = d;
    }
    return s;
}

static void vertex_transform(const Plan *plan, const WlGxDirectVertex *v, float a[A_COUNT]) {
    const float *p = plan->p;
    float x = v->position[0], y = v->position[1], z = v->position[2];
    double ze = (double)z, zc;
    unsigned c, n;

    // (the transform unit's position matrix, when set; a matrix_index layout's vertex's own of the palette)
    if (plan->st->layout.matrix_index && v->matrix >= 3u && v->matrix / 3u < WL_GX_DIRECT_MATRICES) {
        const float (*m)[4] = plan->st->palette[v->matrix / 3u];

        x = xf_row(m[0], v->position, NULL);
        y = xf_row(m[1], v->position, NULL);
        z = xf_row(m[2], v->position, &ze);
    } else if (plan->st->position_matrix_set) {
        const float (*m)[4] = plan->st->position_matrix;

        x = xf_row(m[0], v->position, NULL);
        y = xf_row(m[1], v->position, NULL);
        z = xf_row(m[2], v->position, &ze);
    }

    if (plan->orthographic) {
        a[A_CLIP + 0] = p[0] * x + p[1];
        a[A_CLIP + 1] = p[2] * y + p[3];
        a[A_CLIP + 3] = 1.0f;
    } else {
        a[A_CLIP + 0] = p[0] * x + p[1] * z;
        a[A_CLIP + 1] = p[2] * y + p[3] * z;
        a[A_CLIP + 3] = -z;
    }
    a[A_CLIP + 2] = p[4] * z + p[5];
    // (z' and w exactly, as the depth wants them: what float32 dropped, kept beside; card 39's flat depths
    // follow the exact z'/w, vertex_depth)
    zc = (double)p[4] * ze + (double)p[5];
    a[A_ZLO] = (float)(zc - (double)a[A_CLIP + 2]);
    a[A_WLO] = plan->orthographic ? 0.0f : (float)(-ze - (double)a[A_CLIP + 3]);
    if (plan->hw && !g.edge_old) {
        // (the console draws a corner whose x is NaN as one at +infinity: card 38's gxconf vertex_nan, the same
        // 2220 samples as vertex_inf's)
        for (n = 0; n < 2u; n++) {
            if (a[A_CLIP + n] != a[A_CLIP + n]) {
                a[A_CLIP + n] = INFINITY;
            }
        }
    }
    for (c = 0; c < 2; c++) {
        for (n = 0; n < 4; n++) {
            a[A_COLOR + c * 4u + n] = c < plan->channels ? (float)v->color[c][n] : 0.0f;
        }
    }
    for (n = 0; n < 8; n++) {
        float *t = &a[A_TEX + n * 2u];

        a[A_TQ + n] = 1.0f;
        if (n >= plan->texgens) {
            t[0] = t[1] = 0.0f;
        } else if (plan->st->layout.matrix_index && (plan->st->layout.texcoords_normal_sphere & (1u << n))) {
            // (approxskin: a sphere map's from the normal as sent through the texture matrix the vertex chose,
            // normalized, halved and moved by 1/2; a row no matrix was loaded at: the disc's centre)
            const float (*m)[4] = NULL;
            float d[3], length2;
            unsigned k, r;

            for (k = 0; k < WL_GX_DIRECT_SPHERE_ROWS && m == NULL; k++) {
                if ((plan->st->sphere_set & (1u << k)) && plan->st->sphere_rows[k] == v->texmatrix) {
                    m = (const float (*)[4])plan->st->sphere[k];
                }
            }
            for (r = 0; r < 3u; r++) {
                d[r] = m == NULL ? 0.0f
                                 : m[r][0] * v->normal[0] + m[r][1] * v->normal[1] + m[r][2] * v->normal[2] + m[r][3];
            }
            length2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            length2 = length2 > 0.0f ? 0.5f / sqrtf(length2) : 0.0f;
            t[0] = d[0] * length2 + 0.5f;
            t[1] = d[1] * length2 + 0.5f;
        } else if (plan->st->texgen[n].set) {
            // (a generator's matrix: from the vertex's coordinate n, (s, t, 1, 1), or its position as
            // sent, (x, y, z, 1))
            const float (*m)[4] = plan->st->texgen[n].m;
            float in[4];

            unsigned from = plan->st->texgen[n].source >= WL_GX_DIRECT_TG_INPUT0 &&
                                    plan->st->texgen[n].source < WL_GX_DIRECT_TG_INPUT0 + 8u
                                ? (unsigned)plan->st->texgen[n].source - (unsigned)WL_GX_DIRECT_TG_INPUT0
                                : n;

            if (plan->st->texgen[n].source == WL_GX_DIRECT_TG_POSITION) {
                in[0] = v->position[0], in[1] = v->position[1], in[2] = v->position[2], in[3] = 1.0f;
            } else {
                // (its own coordinate's numbers, or another's: WL_GX_DIRECT_TG_INPUT0 + k; one of a
                // single component (s) has t 0)
                in[0] = v->texcoord[from][0];
                in[1] = (plan->st->layout.texcoord_s & (1u << from)) ? 0.0f : v->texcoord[from][1];
                in[2] = 1.0f, in[3] = 1.0f;
            }
            t[0] = m[0][0] * in[0] + m[0][1] * in[1] + m[0][2] * in[2] + m[0][3] * in[3];
            t[1] = m[1][0] * in[0] + m[1][1] * in[1] + m[1][2] * in[2] + m[1][3] * in[3];
        } else if (plan->st->layout.texcoords_sphere & plan->st->layout.texcoords_projected & (1u << n)) {
            // (a sphere map's, from its direction: (x, y, z + 1) normalized, halved and moved by 1/2, q 1; spheremap:
            // through its frame's matrix in place of the pole's)
            float dx = v->texcoord[n][0], dy = v->texcoord[n][1], dz = v->texcoord_q[n] + 1.0f;

            if (plan->st->frame_set & (1u << n)) {
                const float (*f)[4] = plan->st->frame[n];
                const float ex = v->texcoord[n][0], ey = v->texcoord[n][1], ez = v->texcoord_q[n];

                dx = f[0][0] * ex + f[0][1] * ey + f[0][2] * ez + f[0][3];
                dy = f[1][0] * ex + f[1][1] * ey + f[1][2] * ez + f[1][3];
                dz = f[2][0] * ex + f[2][1] * ey + f[2][2] * ez + f[2][3];
            }
            float length2 = dx * dx + dy * dy + dz * dz, k = length2 > 0.0f ? 0.5f / sqrtf(length2) : 0.0f;

            // (straight behind, the disc's edge, as wl_nv2a_sphere_coordinates)
            t[0] = dx * k + 0.5f;
            t[1] = length2 > 0.0f ? dy * k + 0.5f : 1.0f;
        } else if (plan->st->layout.texcoords_projected & (1u << n)) {
            // (a projected coordinate, through its 3x4 identity: s and t divided by q at each pixel)
            t[0] = v->texcoord[n][0];
            t[1] = v->texcoord[n][1];
            a[A_TQ + n] = v->texcoord_q[n];
        } else if (plan->st->layout.texcoords & (1u << n)) {
            t[0] = v->texcoord[n][0];
            t[1] = (plan->st->layout.texcoord_s & (1u << n)) ? 0.0f : v->texcoord[n][1];
        } else {
            // (GX_TG_POS through the identity)
            t[0] = x;
            t[1] = y;
        }
    }
}

// the signed distance of a clip-space vertex inside plane `i` (inside: >= 0)
static float plane_distance(const float *a, unsigned i, float guard) {
    float x = a[A_CLIP + 0], y = a[A_CLIP + 1], z = a[A_CLIP + 2], w = a[A_CLIP + 3];

    switch (i) {
    case 0: return z + w;            // near: z' >= -w
    case 1: return -z;               // far: z' <= 0
    case 2: return w - 1.0e-6f;      // in front of the eye
    case 3: return guard * w - x;
    case 4: return guard * w + x;
    case 5: return guard * w - y;
    default: return guard * w + y;
    }
}

// a clip point put on the plane it was clipped at (x' = +-guard w, y' = +-guard w, z' = -w or 0)
static void clip_on_plane(float *a, unsigned plane, float guard) {
    float w = a[A_CLIP + 3];

    switch (plane) {
    case 0: a[A_CLIP + 2] = -w, a[A_ZLO] = -a[A_WLO]; break;
    case 1: a[A_CLIP + 2] = 0.0f, a[A_ZLO] = 0.0f; break;
    case 3: a[A_CLIP + 0] = guard * w; break;
    case 4: a[A_CLIP + 0] = -guard * w; break;
    case 5: a[A_CLIP + 1] = guard * w; break;
    case 6: a[A_CLIP + 1] = -guard * w; break;
    default: break;
    }
}

// a clip point's colour as the console's transform unit makes it (HW2 errata 1.2, Equation 1): the colour
// the screen-space interpolation of the edge has where the point lands, v = (v1 F w1 + v2 (1 - F) w2) /
// (w1 F + w2 (1 - F)), F the fraction of the way from v2 to v1 in clip space. Right while both w are above 0;
// with one below, the point lands beyond the end the other projects to, and the colour is extrapolated. Out
// of range, held to 0..255 or wrapped to 8 bits (WL_GXSOFT_CLIP_HARDWARE_WRAP)
static float clip_color_hw(const Plan *plan, float v1, float w1, float v2, float w2, float f) {
    float den = w1 * f + w2 * (1.0f - f), v;

    if (!(den != 0.0f)) {
        return v1;
    }
    v = (v1 * f * w1 + v2 * (1.0f - f) * w2) / den;
    if (!isfinite(v)) {
        return 0.0f;
    }
    if (plan->wrap) {
        v = floorf(v + 0.5f);
        v -= 256.0f * floorf(v / 256.0f);
        return v;
    }
    return v < 0.0f ? 0.0f : v > 255.0f ? 255.0f : v;
}

// Sutherland-Hodgman on the planes; the polygon's vertex count left (0: nothing)
static unsigned clip_polygon(const Plan *plan, float poly[CLIP_MAX][A_COUNT], unsigned n) {
    float out[CLIP_MAX][A_COUNT];
    unsigned plane, i, k;

    for (plane = 0; plane < 7 && n >= 3; plane++) {
        unsigned m = 0;
        bool all_in = true;

        for (i = 0; i < n; i++) {
            if (plane_distance(poly[i], plane, plan->guard) < 0.0f) {
                all_in = false;
                break;
            }
        }
        if (all_in) {
            continue;
        }
        for (i = 0; i < n; i++) {
            const float *a = poly[i], *b = poly[(i + 1u) % n];
            float da = plane_distance(a, plane, plan->guard), db = plane_distance(b, plane, plan->guard);

            if (da >= 0.0f && m < CLIP_MAX) {
                memcpy(out[m++], a, sizeof out[0]);
            }
            if ((da >= 0.0f) != (db >= 0.0f) && m < CLIP_MAX) {
                // (the point is found from the edge's inside end: from the outside one, a corner at x' 1e20 put
                // the point at 1e20 + (-0.5 - 1e20) t with t rounded to 1, that is 0, not the plane's 2 (the
                // conformance case guard_huge); clipold: from a, as before)
                bool from_a = plan->clip_old || da >= 0.0f;
                const float *p = from_a ? a : b, *q = from_a ? b : a;
                float dp = from_a ? da : db, dq = from_a ? db : da, t = dp / (dp - dq);

                for (k = 0; k < A_COUNT; k++) {
                    out[m][k] = p[k] + (q[k] - p[k]) * t;
                }
                if (plan->hw && !g.edge_old) {
                    // (the console's clip point: on the plane, the edge's other numbers at t; a corner at
                    // infinity, t 0, leaves the inside end's, not infinity times 0: card 38's gxconf vertex_inf drew
                    // the band from the inside corners to the guard band, gxsoft nothing)
                    for (k = 0; k < A_COUNT; k++) {
                        if (out[m][k] != out[m][k]) {
                            out[m][k] = t <= 0.5f ? p[k] : q[k];
                        }
                    }
                    clip_on_plane(out[m], plane, plan->guard);
                }
                if (plan->hw) {
                    // (the console's colours: p is v1 at the fraction F = 1 - t)
                    for (k = A_COLOR; k < A_TEX; k++) {
                        out[m][k] = clip_color_hw(plan, p[k], p[A_CLIP + 3], q[k], q[A_CLIP + 3], 1.0f - t);
                    }
                }
                m++;
            }
        }
        memcpy(poly, out, sizeof out[0] * m);
        n = m;
    }
    return n >= 3 ? n : 0;
}

// The console's depth at a vertex, in 24-bit steps, from its exact z' / w (zn, -1 .. 0): card 39's flat depths
// (gxconf depth_ortho, depth_ladder, depth_ladder_window, the sweeps' flat cells, gxtex's quads at 0.5) are
// ceil(2^24 (1 + zn)) moved by the binade of |zn|: +1 in [1/2, 1], 0 in [1/4, 1/2), -1 in [1/8, 1/4), -2 below
// (33 of 36 measured points and 269 of 343 depth_xf cells; Z (1 + zn) rounded: 14 of 36; zn from float32's z'
// and 1/w: 28 of 36, 138 of 343). Not GX's arithmetic itself, which is unknown: its measured result.
static double vertex_depth(double zn) {
    double m = fabs(zn);
    int step = m >= 0.5 ? 1 : m >= 0.25 ? 0 : m >= 0.125 ? -1 : -2;

    if (!(zn == zn)) {
        return 0.0;
    }
    return ceil(ldexp(1.0 + zn, 24)) + (double)step;
}

static void to_screen(const Plan *plan, const float *a, SVertex *s) {
    float w = a[A_CLIP + 3], iw = 1.0f / w, ixy = iw;
    unsigned k;

    if (!g.sample_old && !g.divide_old) {
        // (the console's x/w and y/w come out a little nearer the centre than float32's: its 1/w short by about
        // 2^-16 of itself. Card 39's sweeps: depth_ortho's corners on the twelfths' grid land a twelfth lower
        // on the right and bottom half of the screen (all 88 of 90, w 1), edge_persp's edges 387 -> 87 pixels
        // off, edge_slant 481 -> 78, fill_ties 860 -> 142, gxconf depth_floor and the straddle cuts exact;
        // 2^-15 .. 2^-19 alike, 2^-14 and 2^-21 worse. Not the depth: its z/w keeps float32's 1/w (vertex_depth)
        // divideold (WL_GXSOFT_DIVIDEOLD): float32's 1/w)
        ixy = iw * (1.0f - 1.0f / 65536.0f);
    }
    if (!g.sample_old && !g.screen_old) {
        // (GX's viewport in its own float32 arithmetic and coordinates, the 342 in: x' = x/w * (W/2) + (X + W/2 +
        // 342), y' = y/w * (-H/2) + (Y + H/2 + 342), as GXSetViewport loads it. Card 39's gxtex lin_2d: a corner
        // at y 32 is 374 exactly so, 31.999998 in doubles from the same float, snapped a twelfth lower: the
        // texture's t a twelfth of a pixel off down the whole quad. screenold (WL_GXSOFT_SCREENOLD): in doubles)
        float sx = plan->vw * 0.5f, ox = (plan->vx + plan->vw * 0.5f) + (float)GX_SCREEN_OFFSET;
        float sy = -plan->vh * 0.5f, oy = (plan->vy + plan->vh * 0.5f) + (float)GX_SCREEN_OFFSET;
        float xs = (a[A_CLIP + 0] * ixy) * sx + ox, ys = (a[A_CLIP + 1] * ixy) * sy + oy;

        s->x = (double)xs;
        s->y = (double)ys;
        s->x = floor(s->x * SNAP_STEPS) / SNAP_STEPS - GX_SCREEN_OFFSET;
        s->y = floor(s->y * SNAP_STEPS) / SNAP_STEPS - GX_SCREEN_OFFSET;
    } else {
        s->x = (double)plan->vx + (double)plan->vw * 0.5 * (1.0 + (double)(a[A_CLIP + 0] * ixy));
        s->y = (double)plan->vy + (double)plan->vh * 0.5 * (1.0 - (double)(a[A_CLIP + 1] * ixy));
    }
    if (!g.sample_old && g.screen_old) {
        // (snapped down to GX's twelfths of a pixel, in its coordinates)
        s->x = floor((s->x + GX_SCREEN_OFFSET) * SNAP_STEPS) / SNAP_STEPS - GX_SCREEN_OFFSET;
        s->y = floor((s->y + GX_SCREEN_OFFSET) * SNAP_STEPS) / SNAP_STEPS - GX_SCREEN_OFFSET;
    }
    s->z = 1.0f + a[A_CLIP + 2] * iw;
    s->zd = vertex_depth(((double)a[A_CLIP + 2] + (double)a[A_ZLO]) / ((double)w + (double)a[A_WLO]));
    s->iw = iw;
    for (k = A_COLOR; k < A_ZLO; k++) {
        s->a[k] = a[k] * iw;
    }
    if (plan->hw) {
        // (the console's rasterized colours run linearly across the screen, not for the perspective: HW2
        // errata 1.2, "only color is rasterized this way; texture coordinates are rasterized perspective-correct")
        for (k = A_COLOR; k < A_TEX; k++) {
            s->a[k] = a[k];
        }
    }
}

// ---- pixels ---------------------------------------------------------------------------------------

static bool compare(WlGxCompare func, uint32_t a, uint32_t b) {
    switch (func) {
    case WL_GX_NEVER: return false;
    case WL_GX_LESS: return a < b;
    case WL_GX_EQUAL: return a == b;
    case WL_GX_LEQUAL: return a <= b;
    case WL_GX_GREATER: return a > b;
    case WL_GX_NEQUAL: return a != b;
    case WL_GX_GEQUAL: return a >= b;
    default: return true;
    }
}

// the alpha compare (man GXSetAlphaCompare): (alpha comp0 ref0) op (alpha comp1 ref1)
static bool alpha_passes(const WlHostGxDirect *st, uint32_t alpha) {
    bool a = compare(st->alpha_func, alpha, st->alpha_ref), b;

    if (!st->alpha_two) {
        return a;
    }
    b = compare(st->alpha_func1, alpha, st->alpha_ref1);
    switch (st->alpha_op) {
    case WL_GX_AOP_OR: return a || b;
    case WL_GX_AOP_XOR: return a != b;
    case WL_GX_AOP_XNOR: return a == b;
    default: return a && b;
    }
}

// a logic op on one channel (man GXSetBlendMode; GX.pdf 11.3.3 Table 11-3)
static uint8_t logic_op(WlGxLogicOp op, uint8_t s, uint8_t d) {
    switch (op) {
    case WL_GX_LO_CLEAR: return 0x00;
    case WL_GX_LO_AND: return (uint8_t)(s & d);
    case WL_GX_LO_REVAND: return (uint8_t)(s & ~d);
    case WL_GX_LO_COPY: return s;
    case WL_GX_LO_INVAND: return (uint8_t)(~s & d);
    case WL_GX_LO_NOOP: return d;
    case WL_GX_LO_XOR: return (uint8_t)(s ^ d);
    case WL_GX_LO_OR: return (uint8_t)(s | d);
    case WL_GX_LO_NOR: return (uint8_t)~(s | d);
    case WL_GX_LO_EQUIV: return (uint8_t)~(s ^ d);
    case WL_GX_LO_INV: return (uint8_t)~d;
    case WL_GX_LO_REVOR: return (uint8_t)(s | ~d);
    case WL_GX_LO_INVCOPY: return (uint8_t)~s;
    case WL_GX_LO_INVOR: return (uint8_t)(~s | d);
    case WL_GX_LO_NAND: return (uint8_t)~(s & d);
    default: return 0xFF;
    }
}

// GXSetFog's numbers as the SDK loads them (libogc's GX_SetFog): A and C float32 cut to 11 mantissa bits (BP 0xEE,
// 0xF1 take bits 31..12), B as a 24-bit mantissa (B_m = B' 8388638, B' in [1/2, 1]) and an exponent B_e
static float fog_cut(float v) {
    uint32_t u;

    memcpy(&u, &v, sizeof u);
    u &= 0xFFFFF000u;
    memcpy(&v, &u, sizeof v);
    return v;
}

// the fog's t (before its 0..1 hold and its function) from the depth Zs as GX computes it (Dolphin's software
// renderer's formulas): orthographic t = A Zs' - C, perspective t = A 2^24 / (B_m - (Zs >> B_e)) - C. Zs' is the
// depth by (256/255)^2 / 2^24: card 39's gxconf_tev fog_ortho linear slots are then exact (F = x 256/255 rounded
// at a span's quad x, where Zs / 2^24 is x 255/256^2)
static double fog_hw_t(const WlGxDirectFog *f, uint32_t z24) {
    float s = f->start, e = f->end, n = f->near, fa = f->far, a, c, ze;

    if (f->type & 8u) {
        if (fa == n || e == s) {
            a = 0.0f, c = 0.0f;
        } else {
            float ia = 1.0f / (e - s);

            a = (fa - n) * ia;
            c = (s - n) * ia;
        }
        a = fog_cut(a), c = fog_cut(c);
        ze = (float)((double)a * (double)z24 * (65536.0 / 65025.0) / 16777216.0);
    } else {
        float A, B, bm;
        int be = 1;
        uint32_t bmi;
        double den;

        if (fa == n || e == s) {
            A = 0.0f, B = 0.5f, c = 0.0f;
        } else {
            A = (fa * n) / ((fa - n) * (e - s));
            B = fa / (fa - n);
            c = s / (e - s);
        }
        bm = B;
        while (bm > 1.0f) {
            bm /= 2.0f;
            be++;
        }
        while (bm > 0.0f && bm < 0.5f) {
            bm *= 2.0f;
            be--;
        }
        be = be < 0 ? 0 : be > 24 ? 24 : be;
        a = fog_cut(A / (float)(1u << be));
        c = fog_cut(c);
        bmi = (uint32_t)(bm * 8388638.0f) & 0xFFFFFFu;
        den = (double)bmi - (double)(z24 >> be);
        ze = den != 0.0 ? (float)((double)a * 16777216.0 / den) : 1e30f;
    }
    return (double)(ze - c);
}

// Fog (GX.pdf 11.1, man GXSetFog): the colour moved toward the fog's by the density F of the pixel's eye-space
// distance z: t = (z - s) / (e - s) held to 0..1, F = t (linear), 1 - 2^(-8 t) (exponential), 1 - 2^(-8 t^2)
// (squared), 2^(-8 (1 - t)) and 2^(-8 (1 - t)^2) (the reverses): man GXSetFog's equations. z from the depth and the
// near and far planes: n f / (f - depth (f - n)) for a perspective type, n + depth (f - n) for an orthographic one.
// F in 256ths, rounded; z from the quad's corner and GX's own numbers (fog_hw_t; pixel). Card 39's gxconf_tev
// pixels unlike the console's: fog_ortho 16698 -> 13008 of 36864, fog_persp 10158 -> 9540. Not modelled: the
// range adjustment (GXSetFogRangeAdj); the console's exponential curves (up to 5/256 over these at t 0); its
// perspective t growing faster than w toward the far end (+20% at w 24 for 1..50). fogold (WL_GXSOFT_FOGOLD): the
// pixel's own depth, z from the exact planes in doubles.
static void fog(const WlHostGxDirect *st, uint32_t z24, uint8_t c[4]) {
    const WlGxDirectFog *f = &st->fog;
    double depth = (double)z24 / 16777215.0, ze, t, density;
    uint32_t fi, k;

    if ((f->type & 7u) < 2u) {
        return;
    }
    if (f->type & 8u) {
        ze = (double)f->near + depth * ((double)f->far - (double)f->near);
    } else {
        double den = (double)f->far - depth * ((double)f->far - (double)f->near);

        ze = den > 0.0 ? (double)f->near * (double)f->far / den : 1e30;
    }
    t = f->end != f->start ? (ze - (double)f->start) / ((double)f->end - (double)f->start) : 0.0;
    if (!g.fog_old) {
        t = fog_hw_t(f, z24);
    }
    t = t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
    switch (f->type & 7u) {
    case 4: density = 1.0 - exp2(-8.0 * t); break;
    case 5: density = 1.0 - exp2(-8.0 * t * t); break;
    case 6: density = exp2(-8.0 * (1.0 - t)); break;
    case 7: density = exp2(-8.0 * (1.0 - t) * (1.0 - t)); break;
    default: density = t; break;
    }
    fi = (uint32_t)(density * 256.0 + 0.5);
    fi = fi > 256u ? 256u : fi;
    for (k = 0; k < 3; k++) {
        uint32_t fc = (f->rgba >> (24u - 8u * k)) & 0xFFu;

        c[k] = (uint8_t)((c[k] * (256u - fi) + fc * fi + 128u) >> 8);
    }
}

static uint32_t blend_factor(WlGxBlendFactor f, const uint8_t src[4], const uint8_t dst[4], bool source, unsigned c) {
    switch (f) {
    case WL_GX_BL_ZERO: return 0;
    case WL_GX_BL_ONE: return 255;
    case WL_GX_BL_OTHERCLR: return source ? dst[c] : src[c];
    case WL_GX_BL_INVOTHERCLR: return 255u - (source ? dst[c] : src[c]);
    case WL_GX_BL_SRCALPHA: return src[3];
    case WL_GX_BL_INVSRCALPHA: return 255u - src[3];
    case WL_GX_BL_DSTALPHA: return dst[3];
    default: return 255u - dst[3];
    }
}

static void blend(const WlHostGxDirect *st, const uint8_t src[4], const uint8_t dst[4], uint8_t out[4]) {
    unsigned c;

    switch (st->blend_mode) {
    case WL_GX_BM_BLEND:
        for (c = 0; c < 4; c++) {
            uint32_t fs = blend_factor(st->blend_source, src, dst, true, c);
            uint32_t fd = blend_factor(st->blend_destination, src, dst, false, c);
            uint32_t v;

            // (each factor widened to 0..256 by its top bit, the sum truncated: card 39's gxconf_tev blend_a and
            // blend_b, 786,432 channels of every factor pair, all as this; rounded, +128, 239,864 differed)
            fs += fs >> 7;
            fd += fd >> 7;
            v = (src[c] * fs + dst[c] * fd + (g.blend_old ? 128u : 0u)) >> 8;
            out[c] = (uint8_t)(v > 255u ? 255u : v);
        }
        break;
    case WL_GX_BM_SUBTRACT:
        for (c = 0; c < 4; c++) {
            out[c] = (uint8_t)(dst[c] > src[c] ? dst[c] - src[c] : 0);
        }
        break;
    case WL_GX_BM_LOGIC:
        for (c = 0; c < 4; c++) {
            out[c] = logic_op(st->logic_op, src[c], dst[c]);
        }
        break;
    default:
        memcpy(out, src, 4);
        break;
    }
}

typedef struct Triangle {
    SVertex v[3];
    double area;
    // the barycentric weights' steps across a pixel
    double dl_dx[3], dl_dy[3];
} Triangle;

static float attribute(const Triangle *t, const double l[3], unsigned k, float inv_den) {
    return (float)(l[0] * t->v[0].a[k] + l[1] * t->v[1].a[k] + l[2] * t->v[2].a[k]) * inv_den;
}

static float inverse_w(const Triangle *t, const double l[3]) {
    double d = l[0] * t->v[0].iw + l[1] * t->v[1].iw + l[2] * t->v[2].iw;

    return d != 0.0 ? (float)(1.0 / d) : 0.0f;
}

static uint8_t color_byte(float v) {
    return (uint8_t)(v <= 0.0f ? 0 : v >= 255.0f ? 255 : (int)(v + 0.5f));
}

// (the host reference's stencil: wl_gxsoft_pixel_test)
static WlGxSoftPixelTest g_pixel_test;

static bool pixel_test_late(int px, int py) {
    return g_pixel_test.test_late == NULL || g_pixel_test.test_late(g_pixel_test.user, (uint32_t)px, (uint32_t)py);
}

static void pixel_result(int px, int py, bool z_passed) {
    if (g_pixel_test.result != NULL) {
        g_pixel_test.result(g_pixel_test.user, (uint32_t)px, (uint32_t)py, z_passed);
    }
}

void wl_gxsoft_pixel_test(const WlGxSoftPixelTest *t) {
    memset(&g_pixel_test, 0, sizeof g_pixel_test);
    if (t != NULL) {
        g_pixel_test = *t;
    }
}

// A texture coordinate (s, t) at the weights l, in doubles (GX keeps a coordinate to 1/64 texel out to 60K
// texels, a float not: level_sample); qa: its q's attribute for a projected one (s and t divided by it), else 0
static void texcoord_d(const Triangle *t, const double l[3], unsigned a, unsigned qa, double out[2]) {
    double iw = l[0] * t->v[0].iw + l[1] * t->v[1].iw + l[2] * t->v[2].iw;

    iw = iw != 0.0 ? 1.0 / iw : 0.0;
    out[0] = (l[0] * t->v[0].a[a] + l[1] * t->v[1].a[a] + l[2] * t->v[2].a[a]) * iw;
    out[1] = (l[0] * t->v[0].a[a + 1u] + l[1] * t->v[1].a[a + 1u] + l[2] * t->v[2].a[a + 1u]) * iw;
    if (qa != 0u) {
        double q = (l[0] * t->v[0].a[qa] + l[1] * t->v[1].a[qa] + l[2] * t->v[2].a[qa]) * iw;

        out[0] = q != 0.0 ? out[0] / q : 0.0;
        out[1] = q != 0.0 ? out[1] / q : 0.0;
    }
}

// GX's log2 of a positive float in 32nds: the exponent and the mantissa's top five bits (a piecewise-linear log2,
// floored to its 32nds)
static int32_t fixed_log2(float f) {
    uint32_t x;

    memcpy(&x, &f, sizeof x);
    return ((int32_t)((x & 0x7F800000u) >> 23) - 127) * 32 + (int32_t)((x & 0x007FFFFFu) >> 18);
}

// A lookup's level of detail (in levels, 32nds exact; -1 magnified) as the console's texture unit makes it: from the
// 2 x 2 quad the pixel is in, the larger over its two diagonals (the diagonal form: the Wii backend loads every
// texture with do_edge_lod false, GXInitTexObjLOD) of the s and t differences in level-0 texels, rounded up to 1/128
// texel; its log2 in GX's piecewise-linear 32nds (the exponent and the mantissa's top five bits); the bias as GX
// keeps it (S2.5, libogc's (u8)(bias * 32)); below 0 magnified (GX.pdf 8.3.5: "negative LOD indicates
// magnification"), else held to the levels. Card 39's gxtex: lod_fine's 64 bands at log2 k in 64ths are 32 (k - 1)
// floored for k rounded up to a 128th (63 of 64), a level blended by 1/32 at 1/32 (lookup_sample); lod_rot's the
// diagonal's 1.366 k (+7 sixteenths), lod_edge_rot's (the edge form, 0.866 k) -3; lod_persp (w 1 to 8 across) 696
// samples off with both diagonals, 8456 with the first alone, 1668 the second; lod_magmin's k 1 minified.
// texold (WL_GXSOFT_TEXOLD): the larger of the two continuous derivatives' lengths and log2f, as before
static float lod_quad(const Triangle *t, const double l[3], int px, int py, unsigned a, unsigned qa, const Lookup *k) {
    double l00[3], l11[3], l10[3], l01[3], c00[2], c11[2], c10[2], c01[2], du, dv, rho, rho2;
    double ox = (double)(px & ~1) - (double)px, oy = (double)(py & ~1) - (double)py;
    int32_t lod, bias, top = (int32_t)(k->d->levels - 1u) * 32;
    unsigned j;

    for (j = 0; j < 3; j++) {
        l00[j] = l[j] + t->dl_dx[j] * ox + t->dl_dy[j] * oy;
        l11[j] = l00[j] + t->dl_dx[j] + t->dl_dy[j];
        l10[j] = l00[j] + t->dl_dx[j];
        l01[j] = l00[j] + t->dl_dy[j];
    }
    texcoord_d(t, l00, a, qa, c00);
    texcoord_d(t, l11, a, qa, c11);
    texcoord_d(t, l10, a, qa, c10);
    texcoord_d(t, l01, a, qa, c01);
    du = fabs(c11[0] - c00[0]) * (double)k->d->width;
    dv = fabs(c11[1] - c00[1]) * (double)k->d->height;
    rho = du > dv ? du : dv;
    du = fabs(c01[0] - c10[0]) * (double)k->d->width;
    dv = fabs(c01[1] - c10[1]) * (double)k->d->height;
    rho2 = du > dv ? du : dv;
    rho = rho > rho2 ? rho : rho2;
    // (rounded up to 1/128 texel: a millionth of a step under first, so the host's own rounding of an exact step
    // stays on it)
    rho = ceil(rho * 128.0 - 1.0e-6) / 128.0;
    lod = rho > 0.0 && rho < 1.0e30 ? fixed_log2((float)rho) : -2032 * 2;
    bias = (int32_t)(k->lod_bias * 32.0f);
    lod += bias;
    if (lod < 0) {
        return -1.0f; // (magnified: below 0 before the clamp; at 0 minified, lookup_sample)
    }
    lod = lod > top ? top : lod;
    return (float)lod / 32.0f;
}

// a pixel's depth: the plane through the vertices' (vertex_depth) at its sample, floored, a millionth of a step
// up first so that a flat triangle's weights summing a hair under 1 keep its depth. Card 39's console against
// the host, the depth exactly: gxconf's samples 33% -> 48%, gxtex's 1% -> 95%, the sweeps' 37% -> 62% (rounded
// instead: 43%, 93%, 61%). The console's sloped planes run about half a step under this one away from the
// clipper's cuts (tri_depth_colour exact 26% -> 67% so) and about one over it on the cuts' (straddle_1_cut):
// not modelled. depthold (WL_GXSOFT_DEPTHOLD): Z (1 + z/w) interpolated in floats, rounded)
static uint32_t pixel_depth(const Triangle *t, const double l[3]) {
    double zv = floor(l[0] * t->v[0].zd + l[1] * t->v[1].zd + l[2] * t->v[2].zd + 1.0e-6);

    return !(zv > 0.0) ? 0u : zv >= 16777215.0 ? Z_FAR : (uint32_t)zv;
}

static void pixel(Plan *plan, const Triangle *t, int px, int py, const double l[3]) {
    const WlHostGxDirect *st = plan->st;
    size_t i = (size_t)py * EFB_W + (size_t)px;
    uint32_t z = g.depth_old ? depth24((float)(l[0] * t->v[0].z + l[1] * t->v[1].z + l[2] * t->v[2].z))
                             : pixel_depth(t, l);
    bool z_test = st->z_test;
    uint8_t stage_tex[WL_TEV_MAX_STAGES][4], texels[LOOKUPS_MAX][4], ras[2][4], src[4], out[4];
    WlTevRegValue regs[WL_TEV_REG_COUNT];
    float inv = inverse_w(t, l);
    unsigned k, c, si;

    plan->info.pixels++;
    if (g_pixel_test.test != NULL && !g_pixel_test.test(g_pixel_test.user, (uint32_t)px, (uint32_t)py)) {
        return;
    }
    if (z_test && st->z_early) {
        if (!pixel_test_late(px, py)) {
            return;
        }
        if (!compare(st->z_func, z, g.depth[i])) {
            plan->info.z_failed++;
            pixel_result(px, py, false);
            return;
        }
        if (st->z_write) {
            g.depth[i] = z;
        }
    }
    for (c = 0; c < 2; c++) {
        for (k = 0; k < 4; k++) {
            ras[c][k] = (plan->need_colors & (1u << c))
                            ? color_byte(attribute(t, l, A_COLOR + c * 4u + k, plan->hw ? 1.0f : inv))
                            : 0u;
        }
    }
    for (k = 0; k < plan->lookup_count; k++) {
        const Lookup *lk = &plan->lookups[k];
        double s = 0.0, tt = 0.0;
        float lod = 0.0f;

        if (lk->texcoord < 8u && (plan->need_tex & (1u << lk->texcoord))) {
            unsigned a = A_TEX + lk->texcoord * 2u;

            if (!g.tex_old) {
                unsigned qa = (plan->st->layout.texcoords_projected & (1u << lk->texcoord)) != 0
                                  ? (unsigned)A_TQ + lk->texcoord
                                  : 0u;
                double c2[2];

                texcoord_d(t, l, a, qa, c2);
                s = c2[0];
                tt = c2[1];
                if (lk->lod && lk->d != NULL) {
                    lod = lod_quad(t, l, px, py, a, qa, lk);
                }
            } else {
                s = attribute(t, l, a, inv);
                tt = attribute(t, l, a + 1u, inv);
                if (plan->st->layout.texcoords_projected & (1u << lk->texcoord)) {
                    // (a projected coordinate: divided by its q here, at the pixel)
                    float q = attribute(t, l, A_TQ + lk->texcoord, inv);

                    s = q != 0.0f ? s / q : 0.0;
                    tt = q != 0.0f ? tt / q : 0.0;
                }
                if (lk->lod && lk->d != NULL) {
                    double lx[3], ly[3];
                    float sx, tx, sy, ty, rho_x, rho_y, rho;
                    unsigned j;

                    for (j = 0; j < 3; j++) {
                        lx[j] = l[j] + t->dl_dx[j];
                        ly[j] = l[j] + t->dl_dy[j];
                    }
                    {
                        float ix = inverse_w(t, lx), iy = inverse_w(t, ly);

                        float qx = 1.0f, qy = 1.0f;

                        if (plan->st->layout.texcoords_projected & (1u << lk->texcoord)) {
                            qx = attribute(t, lx, A_TQ + lk->texcoord, ix);
                            qy = attribute(t, ly, A_TQ + lk->texcoord, iy);
                            qx = qx != 0.0f ? qx : 1.0f;
                            qy = qy != 0.0f ? qy : 1.0f;
                        }
                        sx = attribute(t, lx, a, ix) / qx - (float)s;
                        tx = attribute(t, lx, a + 1u, ix) / qx - (float)tt;
                        sy = attribute(t, ly, a, iy) / qy - (float)s;
                        ty = attribute(t, ly, a + 1u, iy) / qy - (float)tt;
                    }
                    sx *= (float)lk->d->width;
                    sy *= (float)lk->d->width;
                    tx *= (float)lk->d->height;
                    ty *= (float)lk->d->height;
                    rho_x = sqrtf(sx * sx + tx * tx);
                    rho_y = sqrtf(sy * sy + ty * ty);
                    rho = rho_x > rho_y ? rho_x : rho_y;
                    lod = (rho > 0.0f ? log2f(rho) : -16.0f) + lk->lod_bias;
                }
            }
        }
        lookup_sample(lk, s, tt, lod, texels[k]);
    }
    for (si = 0; si < plan->tev->stage_count && si < WL_TEV_MAX_STAGES; si++) {
        if (plan->stage_lookup[si] >= 0) {
            memcpy(stage_tex[si], texels[plan->stage_lookup[si]], 4);
        } else {
            memset(stage_tex[si], 0, 4);
        }
    }
    wl_tev_eval_stages(plan->tev, (const uint8_t (*)[4])stage_tex, (const uint8_t (*)[4])ras, regs);
    // (the TEV's output is its eight low bits, as Dolphin hands it on)
    src[0] = (uint8_t)(regs[WL_TEV_PREV].r & 0xFF);
    src[1] = (uint8_t)(regs[WL_TEV_PREV].g & 0xFF);
    src[2] = (uint8_t)(regs[WL_TEV_PREV].b & 0xFF);
    src[3] = (uint8_t)(regs[WL_TEV_PREV].a & 0xFF);
    if (!alpha_passes(st, src[3])) {
        plan->info.alpha_failed++;
        return;
    }
    if (!(z_test && st->z_early) && !pixel_test_late(px, py)) {
        return;
    }
    if (z_test && !st->z_early) {
        if (!compare(st->z_func, z, g.depth[i])) {
            plan->info.z_failed++;
            pixel_result(px, py, false);
            return;
        }
        if (st->z_write) {
            g.depth[i] = z;
        }
    }
    if (!g.fog_old && (st->fog.type & 7u) >= 2u) {
        // (GX's fog is its 2x2 quad's: the depth at the quad's top-left corner, the plane's there, for all four;
        // card 39's fog_ortho, pairs of pixels alike, slots 0 and 16 exact so)
        double lq[3], cx = (double)(px & 1) + 0.5, cy = (double)(py & 1) + 0.5;
        unsigned j;

        for (j = 0; j < 3; j++) {
            lq[j] = l[j] - cx * t->dl_dx[j] - cy * t->dl_dy[j];
        }
        fog(st, pixel_depth(t, lq), src);
    } else {
        fog(st, z, src);
    }
    blend(st, src, &g.color[i * 4u], out);
    if (st->dst_alpha_on) {
        // (GXSetDstAlpha: the EFB's alpha written as the constant, not the blend's)
        out[3] = st->dst_alpha;
    }
    efb_store_drawn(&g.color[i * 4u], out, st->color_update, st->alpha_update, !st->dither_off, px, py);
    pixel_result(px, py, true);
    plan->info.written++;
    if ((float)px < plan->info.x0) {
        plan->info.x0 = (float)px;
    }
    if ((float)py < plan->info.y0) {
        plan->info.y0 = (float)py;
    }
    if ((float)px + 1.0f > plan->info.x1) {
        plan->info.x1 = (float)px + 1.0f;
    }
    if ((float)py + 1.0f > plan->info.y1) {
        plan->info.y1 = (float)py + 1.0f;
    }
}

// whether an edge (a to b) of a triangle wound clockwise on the screen is a top or a left edge
static bool top_left(const SVertex *a, const SVertex *b) {
    double dx = b->x - a->x, dy = b->y - a->y;

    return (dy == 0.0 && dx > 0.0) || dy < 0.0;
}

static double edge(const SVertex *a, const SVertex *b, double x, double y) {
    return (b->x - a->x) * (y - a->y) - (b->y - a->y) * (x - a->x);
}

static void triangle_fill(Plan *plan, const SVertex *a, const SVertex *b, const SVertex *c) {
    Triangle t;
    double minx, maxx, miny, maxy;
    int x0, x1, y0, y1, px, py;
    bool tl[3];
    unsigned j;
    const double sample = g.sample_old ? SAMPLE_OFFSET : SAMPLE_CENTRE;

    t.v[0] = *a;
    t.v[1] = *b;
    t.v[2] = *c;
    t.area = edge(&t.v[0], &t.v[1], t.v[2].x, t.v[2].y);
    if (t.area == 0.0 || t.area != t.area) {
        return;
    }
    if (t.area < 0.0) {
        SVertex swap = t.v[1];

        t.v[1] = t.v[2];
        t.v[2] = swap;
        t.area = -t.area;
    }
    tl[0] = top_left(&t.v[1], &t.v[2]);
    tl[1] = top_left(&t.v[2], &t.v[0]);
    tl[2] = top_left(&t.v[0], &t.v[1]);
    // (the weights are affine on the screen: their steps from the edges' slopes)
    t.dl_dx[0] = -(t.v[2].y - t.v[1].y) / t.area;
    t.dl_dy[0] = (t.v[2].x - t.v[1].x) / t.area;
    t.dl_dx[1] = -(t.v[0].y - t.v[2].y) / t.area;
    t.dl_dy[1] = (t.v[0].x - t.v[2].x) / t.area;
    t.dl_dx[2] = -(t.v[1].y - t.v[0].y) / t.area;
    t.dl_dy[2] = (t.v[1].x - t.v[0].x) / t.area;
    minx = maxx = t.v[0].x;
    miny = maxy = t.v[0].y;
    for (j = 1; j < 3; j++) {
        minx = t.v[j].x < minx ? t.v[j].x : minx;
        maxx = t.v[j].x > maxx ? t.v[j].x : maxx;
        miny = t.v[j].y < miny ? t.v[j].y : miny;
        maxy = t.v[j].y > maxy ? t.v[j].y : maxy;
    }
    x0 = (int)floor(minx - sample);
    x1 = (int)ceil(maxx - sample) + 1;
    y0 = (int)floor(miny - sample);
    y1 = (int)ceil(maxy - sample) + 1;
    x0 = x0 < plan->sx0 ? plan->sx0 : x0;
    y0 = y0 < plan->sy0 ? plan->sy0 : y0;
    x1 = x1 > plan->sx1 ? plan->sx1 : x1;
    y1 = y1 > plan->sy1 ? plan->sy1 : y1;
    for (py = y0; py < y1; py++) {
        double sy = (double)py + sample;

        for (px = x0; px < x1; px++) {
            double sx = (double)px + sample, e[3], l[3];

            e[0] = edge(&t.v[1], &t.v[2], sx, sy);
            e[1] = edge(&t.v[2], &t.v[0], sx, sy);
            e[2] = edge(&t.v[0], &t.v[1], sx, sy);
            if (e[0] < 0.0 || e[1] < 0.0 || e[2] < 0.0 || (e[0] == 0.0 && !tl[0]) || (e[1] == 0.0 && !tl[1]) ||
                (e[2] == 0.0 && !tl[2])) {
                continue;
            }
            for (j = 0; j < 3; j++) {
                l[j] = e[j] / t.area;
            }
            pixel(plan, &t, px, py, l);
        }
    }
}

// a drawn triangle's case for the console's transform unit (WlGxSoftDraw.straddling, true_clipped)
static void clip_note(Plan *plan, const float *a, const float *b, const float *c) {
    const float *v[3] = {a, b, c};
    unsigned i, k, behind = 0, outside = 0;
    bool differ = false;

    for (i = 0; i < 3; i++) {
        float w = v[i][A_CLIP + 3];

        behind += w <= 0.0f ? 1u : 0u;
        if (w <= 0.0f || fabsf(v[i][A_CLIP]) > GUARD_GX * w || fabsf(v[i][A_CLIP + 1]) > GUARD_GX * w ||
            v[i][A_CLIP + 2] < -w || v[i][A_CLIP + 2] > 0.0f) {
            outside++;
        }
    }
    if (outside != 0) {
        plan->info.true_clipped++;
    }
    if (behind == 0 || plan->orthographic) {
        return;
    }
    for (k = 0; k < 8u && !differ; k++) {
        if (plan->need_colors & (1u << (k / 4u))) {
            differ = a[A_COLOR + k] != b[A_COLOR + k] || a[A_COLOR + k] != c[A_COLOR + k];
        }
    }
    if (differ) {
        plan->info.straddling++;
    }
}

// a triangle's texture coordinates against what GX's texture unit holds (WL_GXSOFT_ISSUE_TEXEL_RANGE, _Q_SIGN):
// in texels, at most 128K across the triangle and, for a coordinate not moved toward 0 by whole repeats (a
// clamped or mirrored map's), within +-64K; a projected coordinate's q of one sign at the three corners
static void texcoord_note(Plan *plan, const float *a, const float *b, const float *c) {
    const float *v[3] = {a, b, c};
    unsigned k, i, j;

    for (k = 0; k < plan->lookup_count; k++) {
        const Lookup *lk = &plan->lookups[k];
        unsigned tc = lk->texcoord;
        bool projected = (plan->st->layout.texcoords_projected & ~plan->st->layout.texcoords_sphere & (1u << tc)) != 0;

        if (lk->d == NULL || tc >= 8u) {
            continue;
        }
        if (projected) {
            float q0 = v[0][A_TQ + tc], q1 = v[1][A_TQ + tc], q2 = v[2][A_TQ + tc];

            if (!((q0 > 0.0f && q1 > 0.0f && q2 > 0.0f) || (q0 < 0.0f && q1 < 0.0f && q2 < 0.0f))) {
                plan->info.issues |= WL_GXSOFT_ISSUE_Q_SIGN;
                continue;
            }
        }
        for (j = 0; j < 2u; j++) {
            float size = (float)(j == 0u ? lk->d->width : lk->d->height), lo = 0.0f, hi = 0.0f;
            bool biased = (j == 0u ? lk->wrap_s : lk->wrap_t) == WL_GX_WRAP_REPEAT;

            for (i = 0; i < 3u; i++) {
                float q = projected ? v[i][A_TQ + tc] : 1.0f, x = v[i][A_TEX + 2u * tc + j] / q * size;

                lo = i == 0u || x < lo ? x : lo;
                hi = i == 0u || x > hi ? x : hi;
            }
            if (!(hi - lo <= 131072.0f) || (!biased && !(lo >= -65536.0f && hi <= 65536.0f))) {
                plan->info.issues |= WL_GXSOFT_ISSUE_TEXEL_RANGE;
            }
            if (plan->hw && !g.edge_old && hi - lo > 131072.0f && hi - lo < 1.0e30f) {
                // (the console's coordinates over an extent beyond 128K texels: halved until within it, card 38's
                // gxconf tex_extent_over: 134400 texels across 128 pixels sampled at 525 a pixel, not 1050)
                unsigned h = 0;
                float e = hi - lo;

                while (e > 131072.0f && h < 30u) {
                    e *= 0.5f;
                    h++;
                }
                plan->tex_halve[tc][j] = (uint8_t)(h > plan->tex_halve[tc][j] ? h : plan->tex_halve[tc][j]);
            }
        }
    }
}

// A triangle (clip-space numbers): culled, clipped, filled. `cull` false for lines and points.
static void triangle(Plan *plan, const float *a, const float *b, const float *c, bool cull) {
    float poly[CLIP_MAX][A_COUNT];
    SVertex s[CLIP_MAX];
    unsigned n, i;
    double area = 0.0;

    plan->info.triangles++;
    memcpy(poly[0], a, sizeof poly[0]);
    memcpy(poly[1], b, sizeof poly[0]);
    memcpy(poly[2], c, sizeof poly[0]);
    n = clip_polygon(plan, poly, 3);
    if (n == 0) {
        plan->info.clipped++;
        return;
    }
    clip_note(plan, a, b, c);
    memset(plan->tex_halve, 0, sizeof plan->tex_halve);
    texcoord_note(plan, a, b, c);
    for (i = 0; i < 16u; i++) {
        if (plan->tex_halve[i / 2u][i % 2u] != 0u) {
            float scale = ldexpf(1.0f, -(int)plan->tex_halve[i / 2u][i % 2u]);
            unsigned v;

            for (v = 0; v < n; v++) {
                poly[v][A_TEX + i] *= scale;
            }
        }
    }
    for (i = 0; i < n; i++) {
        to_screen(plan, poly[i], &s[i]);
    }
    for (i = 0; i < n; i++) {
        const SVertex *p = &s[i], *q = &s[(i + 1u) % n];

        area += p->x * q->y - q->x * p->y;
    }
    if (cull) {
        // (y down: a positive area runs clockwise on the screen, GX's front face)
        WlGxCull mode = plan->st->cull;

        if (mode == WL_GX_CULL_ALL || (mode == WL_GX_CULL_FRONT && area > 0.0) ||
            (mode == WL_GX_CULL_BACK && area < 0.0)) {
            plan->info.culled++;
            return;
        }
    }
    for (i = 1; i + 1u < n; i++) {
        triangle_fill(plan, &s[0], &s[i], &s[i + 1u]);
    }
}

// a line or a point as a quad one pixel wide (in clip space, at the vertices' w)
static void thin_quad(Plan *plan, const float *a, const float *b) {
    float q[4][A_COUNT];
    float ax = a[A_CLIP] / a[A_CLIP + 3], ay = a[A_CLIP + 1] / a[A_CLIP + 3];
    float bx = b[A_CLIP] / b[A_CLIP + 3], by = b[A_CLIP + 1] / b[A_CLIP + 3];
    float px = 1.0f / (plan->vw > 0.0f ? plan->vw : 640.0f), py = 1.0f / (plan->vh > 0.0f ? plan->vh : 480.0f);
    float dx = (bx - ax) / (2.0f * px), dy = (by - ay) / (2.0f * py), len = sqrtf(dx * dx + dy * dy);
    float nx, ny;
    unsigned i;

    if (!(a[A_CLIP + 3] > 0.0f) || !(b[A_CLIP + 3] > 0.0f)) {
        return;
    }
    if (len > 0.0f) {
        nx = -dy / len * px;
        ny = dx / len * py;
    } else {
        // (a point: a pixel square)
        nx = px;
        ny = 0.0f;
        memcpy(q[0], a, sizeof q[0]);
        memcpy(q[1], a, sizeof q[0]);
        memcpy(q[2], a, sizeof q[0]);
        memcpy(q[3], a, sizeof q[0]);
        q[0][A_CLIP] -= px * a[A_CLIP + 3];
        q[0][A_CLIP + 1] -= py * a[A_CLIP + 3];
        q[1][A_CLIP] += px * a[A_CLIP + 3];
        q[1][A_CLIP + 1] -= py * a[A_CLIP + 3];
        q[2][A_CLIP] += px * a[A_CLIP + 3];
        q[2][A_CLIP + 1] += py * a[A_CLIP + 3];
        q[3][A_CLIP] -= px * a[A_CLIP + 3];
        q[3][A_CLIP + 1] += py * a[A_CLIP + 3];
        triangle(plan, q[0], q[1], q[2], false);
        triangle(plan, q[0], q[2], q[3], false);
        return;
    }
    for (i = 0; i < 4; i++) {
        const float *v = i < 2 ? a : b;
        float side = (i == 0 || i == 3) ? 1.0f : -1.0f;

        memcpy(q[i], v, sizeof q[0]);
        q[i][A_CLIP] += side * nx * v[A_CLIP + 3];
        q[i][A_CLIP + 1] += side * ny * v[A_CLIP + 3];
    }
    triangle(plan, q[0], q[1], q[2], false);
    triangle(plan, q[0], q[2], q[3], false);
}

static void on_draw(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    Plan plan;
    float (*a)[A_COUNT];
    uint32_t i;

    (void)user;
    if (count == 0 || g.color == NULL) {
        return;
    }
    a = malloc(sizeof *a * count);
    if (a == NULL) {
        return;
    }
    plan_make(&plan, prim, count);
    for (i = 0; i < count; i++) {
        vertex_transform(&plan, &vertices[i], a[i]);
    }
    switch (prim) {
    case WL_GX_DIRECT_TRIANGLES:
        for (i = 0; i + 2u < count; i += 3u) {
            triangle(&plan, a[i], a[i + 1u], a[i + 2u], true);
        }
        break;
    case WL_GX_DIRECT_TRIANGLE_STRIP:
        for (i = 0; i + 2u < count; i++) {
            if (i & 1u) {
                triangle(&plan, a[i + 1u], a[i], a[i + 2u], true);
            } else {
                triangle(&plan, a[i], a[i + 1u], a[i + 2u], true);
            }
        }
        break;
    case WL_GX_DIRECT_TRIANGLE_FAN:
        for (i = 1; i + 1u < count; i++) {
            triangle(&plan, a[0], a[i], a[i + 1u], true);
        }
        break;
    case WL_GX_DIRECT_QUADS:
        for (i = 0; i + 3u < count; i += 4u) {
            triangle(&plan, a[i], a[i + 1u], a[i + 2u], true);
            triangle(&plan, a[i], a[i + 2u], a[i + 3u], true);
        }
        break;
    case WL_GX_DIRECT_LINES:
        for (i = 0; i + 1u < count; i += 2u) {
            thin_quad(&plan, a[i], a[i + 1u]);
        }
        break;
    case WL_GX_DIRECT_LINE_STRIP:
        for (i = 0; i + 1u < count; i++) {
            thin_quad(&plan, a[i], a[i + 1u]);
        }
        break;
    default:
        for (i = 0; i < count; i++) {
            thin_quad(&plan, a[i], a[i]);
        }
        break;
    }
    free(a);
    g.stats.draws++;
    g.stats.triangles += plan.info.triangles;
    g.stats.culled += plan.info.culled;
    g.stats.clipped += plan.info.clipped;
    g.stats.straddling += plan.info.straddling;
    g.stats.true_clipped += plan.info.true_clipped;
    g.stats.straddling_draws += plan.info.straddling != 0 ? 1u : 0u;
    g.stats.pixels += plan.info.pixels;
    g.stats.written += plan.info.written;
    for (i = 0; i < WL_GXSOFT_ISSUES; i++) {
        if (plan.info.issues & (1u << i)) {
            g.stats.issue_draws[i]++;
        }
    }
    if (plan.info.written == 0) {
        plan.info.x0 = plan.info.y0 = plan.info.x1 = plan.info.y1 = 0.0f;
    }
    if (g.cfg.draw != NULL) {
        g.cfg.draw(g.cfg.user, &plan.info);
    }
}

// ---- copies, quads, frames ------------------------------------------------------------------------

static void efb_read(int x, int y, uint8_t rgba[4], uint32_t *z) {
    if (x < 0 || y < 0 || x >= (int)EFB_W || y >= (int)EFB_H) {
        memset(rgba, 0, 4);
        *z = 0;
        return;
    }
    memcpy(rgba, &g.color[((size_t)y * EFB_W + (size_t)x) * 4u], 4);
    *z = g.depth[(size_t)y * EFB_W + (size_t)x];
}

// the byte offset of texel (x, y) in a tiled image `w` texels wide, for blocks of bw by bh texels of
// `block` bytes
static size_t tile_offset(uint32_t x, uint32_t y, uint32_t w, uint32_t bw, uint32_t bh, uint32_t block) {
    uint32_t blocks_x = (w + bw - 1u) / bw;

    return ((size_t)(y / bh) * blocks_x + x / bw) * block;
}

static void on_copy(void *user, int x, int y, uint32_t w, uint32_t h, void *dst, unsigned format, bool clear) {
    uint8_t *out = dst;
    uint32_t tx, ty;

    (void)user;
    if (g.color == NULL || dst == NULL) {
        return;
    }
    if (format == WL_HOST_GX_COPY_Z24X8 || format == WL_GX_TEX_RGBA8) {
        memset(out, 0, wl_gx_tex_bytes(WL_GX_TEX_RGBA8, w, h));
    } else if (format < WL_GX_TEX_FORMAT_COUNT) {
        memset(out, 0, wl_gx_tex_bytes((WlGxTexFormat)format, w, h));
    }
    for (ty = 0; ty < h; ty++) {
        for (tx = 0; tx < w; tx++) {
            uint8_t px[4];
            uint32_t z;

            efb_read(x + (int)tx, y + (int)ty, px, &z);
            if (format == WL_HOST_GX_COPY_Z24X8 || format == WL_GX_TEX_RGBA8) {
                // (RGBA8 tiles: 4 by 4, the AR pairs then the GB pairs)
                uint8_t *b = out + tile_offset(tx, ty, w, 4, 4, 64);
                uint32_t k = (ty % 4u) * 4u + tx % 4u;

                if (format == WL_HOST_GX_COPY_Z24X8) {
                    px[3] = 0xFF;
                    px[0] = (uint8_t)(z >> 16);
                    px[1] = (uint8_t)(z >> 8);
                    px[2] = (uint8_t)z;
                }
                b[k * 2u] = px[3];
                b[k * 2u + 1u] = px[0];
                b[32u + k * 2u] = px[1];
                b[32u + k * 2u + 1u] = px[2];
            } else if (format == WL_GX_TEX_RGB565 || format == WL_GX_TEX_RGB5A3) {
                uint8_t *b = out + tile_offset(tx, ty, w, 4, 4, 32) + ((ty % 4u) * 4u + tx % 4u) * 2u;
                // (both truncated: "the least significant bits ... of the 8-bit colors are truncated", GX.pdf 8.4
                // p86; RGB5A3 opaque, RGB555, when the alpha's three bits are all set, else RGBA4443)
                uint32_t v = format == WL_GX_TEX_RGB565
                                 ? (uint32_t)(px[0] >> 3) << 11 | (uint32_t)(px[1] >> 2) << 5 | (uint32_t)(px[2] >> 3)
                             : (px[3] >> 5) == 7u
                                 ? 0x8000u | (uint32_t)(px[0] >> 3) << 10 | (uint32_t)(px[1] >> 3) << 5 |
                                       (uint32_t)(px[2] >> 3)
                                 : (uint32_t)(px[3] >> 5) << 12 | (uint32_t)(px[0] >> 4) << 8 |
                                       (uint32_t)(px[1] >> 4) << 4 | (uint32_t)(px[2] >> 4);

                b[0] = (uint8_t)(v >> 8);
                b[1] = (uint8_t)v;
            } else if (format == WL_GX_TEX_I8) {
                out[tile_offset(tx, ty, w, 8, 4, 32) + (ty % 4u) * 8u + tx % 8u] = px[0];
            } else if (format == WL_GX_TEX_IA8) {
                uint8_t *b = out + tile_offset(tx, ty, w, 4, 4, 32) + ((ty % 4u) * 4u + tx % 4u) * 2u;

                b[0] = px[3];
                b[1] = px[0];
            } else if (format == WL_GX_TEX_IA4) {
                // (the Wii backend's GX_CTF_RA4: the top 4 bits of R and of A, IA4's byte with the alpha in its high
                // nibble: GX.pdf 8.4, Table 8-4)
                out[tile_offset(tx, ty, w, 8, 4, 32) + (ty % 4u) * 8u + tx % 8u] =
                    (uint8_t)((px[3] & 0xF0u) | (px[0] >> 4));
            } else if (format == WL_GX_TEX_I4) {
                uint8_t *b = out + tile_offset(tx, ty, w, 8, 8, 32) + ((ty % 8u) * 8u + tx % 8u) / 2u;

                *b = (uint8_t)((tx & 1u) ? ((*b & 0xF0u) | (px[0] >> 4)) : ((*b & 0x0Fu) | (px[0] & 0xF0u)));
            }
        }
    }
    if (clear) {
        efb_fill(x, y, x + (int)w, y + (int)h, true, g.clear_rgba, true, Z_FAR);
    }
    g.stats.copies++;
    textures_unchecked();
}

static void on_restore(void *user, const void *colour, const void *depth, int x0, uint32_t w, uint32_t h) {
    const uint8_t *c = colour, *d = depth;
    const WlHostGxDirect *st = wl_host_gx_direct();
    uint32_t x, y, sx1 = st->scissor[0] + st->scissor[2], sy1 = st->scissor[1] + st->scissor[3];

    (void)user;
    if (g.color == NULL) {
        return;
    }
    if (x0 < 0) {
        return;
    }
    for (y = 0; y < h && y < EFB_H; y++) {
        for (x = 0; x < w && x + (uint32_t)x0 < EFB_W; x++) {
            uint32_t ex = x + (uint32_t)x0; // (the EFB's column)
            size_t i = (size_t)y * EFB_W + ex, o = tile_offset(x, y, w, 4, 4, 64);
            uint32_t k = (y % 4u) * 4u + x % 4u;
            uint8_t px[4];

            if (ex < st->scissor[0] || y < st->scissor[1] || ex >= sx1 || y >= sy1) {
                continue;
            }
            g.stats.restored++;
            if (c != NULL) {
                px[3] = c[o + k * 2u];
                px[0] = c[o + k * 2u + 1u];
                px[1] = c[o + 32u + k * 2u];
                px[2] = c[o + 32u + k * 2u + 1u];
                efb_store(&g.color[i * 4u], px, true, true);
            }
            if (d == NULL) {
                continue;
            }
            g.depth[i] = (uint32_t)d[o + k * 2u + 1u] << 16 | (uint32_t)d[o + 32u + k * 2u] << 8 |
                         (uint32_t)d[o + 32u + k * 2u + 1u];
        }
    }
    g.stats.restores++;
}

static void on_clear(void *user, bool colour, bool depth, uint32_t rgba, float z, int x, int y, int w, int h) {
    const WlHostGxDirect *st = wl_host_gx_direct();
    int x0 = x, y0 = y, x1 = x + w, y1 = y + h;

    (void)user;
    if (g.color == NULL) {
        return;
    }
    // (the quad within the scissor)
    x0 = x0 < (int)st->scissor[0] ? (int)st->scissor[0] : x0;
    y0 = y0 < (int)st->scissor[1] ? (int)st->scissor[1] : y0;
    x1 = x1 > (int)(st->scissor[0] + st->scissor[2]) ? (int)(st->scissor[0] + st->scissor[2]) : x1;
    y1 = y1 > (int)(st->scissor[1] + st->scissor[3]) ? (int)(st->scissor[1] + st->scissor[3]) : y1;
    efb_fill(x0, y0, x1, y1, colour, rgba, depth, depth24(z));
    g.stats.clears++;
}

static void on_squeeze(void *user, uint32_t back_w, uint32_t back_h, uint32_t x, uint32_t w) {
    uint8_t *copy;
    uint32_t px, py;

    (void)user;
    if (g.color == NULL || w == 0 || back_w == 0 || back_w > EFB_W || back_h > EFB_H) {
        return;
    }
    copy = malloc((size_t)back_w * back_h * 4u);
    if (copy == NULL) {
        return;
    }
    for (py = 0; py < back_h; py++) {
        memcpy(copy + (size_t)py * back_w * 4u, g.color + (size_t)py * EFB_W * 4u, (size_t)back_w * 4u);
    }
    efb_fill(0, 0, (int)back_w, (int)back_h, true, 0x000000FFu, true, Z_FAR);
    for (py = 0; py < back_h; py++) {
        for (px = x; px < x + w && px < back_w; px++) {
            double u = ((double)(px - x) + 0.5) * back_w / w - 0.5;
            int u0 = (int)floor(u);
            double f = u - u0;
            int ua = u0 < 0 ? 0 : u0, ub = u0 + 1 >= (int)back_w ? (int)back_w - 1 : u0 + 1;
            const uint8_t *a = copy + ((size_t)py * back_w + (size_t)ua) * 4u;
            const uint8_t *b = copy + ((size_t)py * back_w + (size_t)ub) * 4u;
            uint8_t v[4];
            unsigned c;

            for (c = 0; c < 4; c++) {
                v[c] = (uint8_t)(a[c] * (1.0 - f) + b[c] * f + 0.5);
            }
            efb_store(&g.color[((size_t)py * EFB_W + px) * 4u], v, true, true);
        }
    }
    free(copy);
}

static void on_frame_begin(void *user, uint32_t clear_rgba) {
    (void)user;
    g.clear_rgba = clear_rgba;
    if (g.color != NULL) {
        // (the display copy's clear: of its columns alone with a narrow one, as the console's)
        bool all = g.disp_w == 0u || g.disp_changed;
        efb_fill(all ? 0 : (int)g.disp_x, 0, all ? (int)EFB_W : (int)(g.disp_x + g.disp_w), (int)EFB_H, true,
                 clear_rgba, true, Z_FAR);
    }
    g.disp_changed = false;
}

static void on_display_rect(void *user, uint32_t src_x, uint32_t src_w, uint32_t dst_x) {
    (void)user;
    if (src_x + src_w > EFB_W) {
        src_w = 0;
    }
    g.disp_changed = g.disp_changed || src_x != g.disp_x || src_w != g.disp_w || dst_x != g.disp_dst;
    g.disp_x = src_w != 0u ? src_x : 0u;
    g.disp_w = src_w;
    g.disp_dst = src_w != 0u ? dst_x : 0u;
}

static void on_frame_end(void *user, uint32_t width, uint32_t height) {
    (void)user;
    if (g.color == NULL) {
        return;
    }
    width = width > EFB_W ? EFB_W : width;
    height = height > EFB_H ? EFB_H : height;
    g.stats.frames++;
    if (g.cfg.frame != NULL) {
        uint8_t *picture = malloc((size_t)width * height * 4u);
        uint32_t y;

        if (picture != NULL) {
            if (g.disp_w != 0u && g.disp_dst + g.disp_w <= width) {
                // (a narrow display copy: its columns into the picture's, the rest the XFB's black bars)
                for (y = 0; y < height; y++) {
                    uint8_t *row = picture + (size_t)y * width * 4u;
                    uint32_t x;

                    for (x = 0; x < width; x++) {
                        row[x * 4u] = row[x * 4u + 1u] = row[x * 4u + 2u] = 0;
                        row[x * 4u + 3u] = 0xFF;
                    }
                    memcpy(row + (size_t)g.disp_dst * 4u, g.color + ((size_t)y * EFB_W + g.disp_x) * 4u,
                           (size_t)g.disp_w * 4u);
                }
            } else {
                for (y = 0; y < height; y++) {
                    memcpy(picture + (size_t)y * width * 4u, g.color + (size_t)y * EFB_W * 4u, (size_t)width * 4u);
                }
            }
            g.cfg.frame(g.cfg.user, picture, width, height);
            free(picture);
        }
    }
    if (g.cfg.tv != NULL) {
        WlGxSoftDisplayCopy c = g.cfg.tv_copy;
        if (c.gamma10 == 0u) {
            wl_gxsoft_display_copy_default(&c);
        }
        uint32_t lines = wl_gxsoft_display_copy_lines(&c, height);
        uint8_t *xfb = malloc((size_t)width * 2u * lines);
        bool narrow = g.disp_w != 0u && g.disp_dst + g.disp_w <= width;

        if (xfb != NULL &&
            wl_gxsoft_display_copy(g.color, EFB_W, narrow ? g.disp_x : 0u, narrow ? g.disp_w : width, height,
                                   narrow ? g.disp_dst : 0u, width, &c, xfb) == WL_OK) {
            g.cfg.tv(g.cfg.user, xfb, width, lines);
        }
        free(xfb);
    }
}

// ---- the display copy into the XFB ----------------------------------------------------------------

void wl_gxsoft_display_copy_default(WlGxSoftDisplayCopy *c) {
    static const uint8_t none[7] = {0, 0, 21, 22, 21, 0, 0};

    memcpy(c->vfilter, none, sizeof c->vfilter);
    c->lines = 0;
    c->gamma10 = 10;
}

uint32_t wl_gxsoft_display_copy_lines(const WlGxSoftDisplayCopy *c, uint32_t src_h) {
    return c->lines != 0u ? c->lines : src_h;
}

WlResult wl_gxsoft_display_copy(const uint8_t *rgba, uint32_t stride, uint32_t src_x, uint32_t src_w, uint32_t src_h,
                                uint32_t dst_x, uint32_t width, const WlGxSoftDisplayCopy *c, uint8_t *xfb) {
    uint32_t lines = wl_gxsoft_display_copy_lines(c, src_h), above, line, below, y, x;
    uint8_t ramp[256];
    uint8_t *row;

    if (rgba == NULL || xfb == NULL || src_h == 0u || src_w == 0u || (src_x | src_w | dst_x | width) % 2u != 0u ||
        src_x + src_w > stride || dst_x + src_w > width) {
        return WL_ERR_ARG;
    }
    row = malloc((size_t)src_w * 4u);
    if (row == NULL) {
        return WL_ERR_NOMEM;
    }
    above = (uint32_t)c->vfilter[0] + c->vfilter[1];
    line = (uint32_t)c->vfilter[2] + c->vfilter[3] + c->vfilter[4];
    below = (uint32_t)c->vfilter[5] + c->vfilter[6];
    for (x = 0; x < 256u; x++) {
        double v = c->gamma10 == 10u || c->gamma10 == 0u ? (double)x : 255.0 * pow(x / 255.0, 10.0 / c->gamma10);
        ramp[x] = (uint8_t)(v + 0.5);
    }
    // (GXSetDispCopyYScale's step in 256ths of a line: the source's lines over the XFB's)
    uint32_t step = (uint32_t)(((uint64_t)src_h * 256u + lines / 2u) / lines);
    for (y = 0; y < lines; y++) {
        uint32_t sy = (uint32_t)(((uint64_t)y * step) >> 8);
        sy = sy < src_h ? sy : src_h - 1u;
        const uint8_t *a = rgba + ((size_t)(sy == 0u ? 0u : sy - 1u) * stride + src_x) * 4u;
        const uint8_t *m = rgba + ((size_t)sy * stride + src_x) * 4u;
        const uint8_t *b = rgba + ((size_t)(sy + 1u < src_h ? sy + 1u : sy) * stride + src_x) * 4u;
        uint8_t *line_out = xfb + (size_t)y * width * 2u;

        for (x = 0; x < src_w * 4u; x++) {
            uint32_t v = (a[x] * above + m[x] * line + b[x] * below + 32u) >> 6;
            row[x] = ramp[v > 255u ? 255u : v];
        }
        for (x = 0; x < width / 2u; x++) {
            if (x < dst_x / 2u || x >= (dst_x + src_w) / 2u) {
                // (the bars: the console's processor writes them black, a word of two pixels)
                line_out[x * 4u] = 0x10;
                line_out[x * 4u + 1u] = 0x80;
                line_out[x * 4u + 2u] = 0x10;
                line_out[x * 4u + 3u] = 0x80;
            }
        }
        wl_xfb_encode_line(row, src_w, line_out + (size_t)dst_x * 2u);
    }
    free(row);
    return WL_OK;
}

static uint32_t on_peek_z(void *user, int x, int y) {
    (void)user;
    if (g.depth == NULL || x < 0 || y < 0 || x >= (int)EFB_W || y >= (int)EFB_H) {
        return 0xFFFFFFFFu;
    }
    return g.depth[(size_t)y * EFB_W + (size_t)x] & 0xFFFFFFu;
}

static uint32_t on_peek(void *user, int x, int y) {
    uint8_t px[4];
    uint32_t z;

    (void)user;
    if (g.color == NULL) {
        return 0;
    }
    efb_read(x, y, px, &z);
    return (uint32_t)px[0] << 24 | (uint32_t)px[1] << 16 | (uint32_t)px[2] << 8 | px[3];
}

static void on_efb_alpha(void *user, bool on) {
    (void)user;
    g.efb_alpha = on;
}

static void on_texture_invalidate(void *user) {
    (void)user;
    textures_unchecked();
}

// ---- attaching ------------------------------------------------------------------------------------

void wl_gxsoft_clip_model(WlGxSoftClip model) {
    g.clip_model = (uint8_t)model;
}

WlResult wl_gxsoft_attach(const WlGxSoftConfig *cfg) {
    WlHostGxRenderer r;

    wl_gxsoft_detach();
    memset(&g, 0, sizeof g);
    g.color = malloc((size_t)EFB_W * EFB_H * 4u);
    g.depth = malloc((size_t)EFB_W * EFB_H * sizeof g.depth[0]);
    if (g.color == NULL || g.depth == NULL) {
        free(g.color);
        free(g.depth);
        g.color = NULL;
        g.depth = NULL;
        return WL_ERR_NOMEM;
    }
    if (cfg != NULL) {
        g.cfg = *cfg;
    }
    g.clear_rgba = 0x000000FFu;
    {
        const char *model = getenv("WL_GXSOFT_CLIP");

        g.clip_model = model == NULL                ? WL_GXSOFT_CLIP_FLOAT
                       : strcmp(model, "wrap") == 0 ? WL_GXSOFT_CLIP_HARDWARE_WRAP
                       : strcmp(model, "hw") == 0   ? WL_GXSOFT_CLIP_HARDWARE
                                                    : WL_GXSOFT_CLIP_FLOAT;
        g.clip_old = getenv("WL_GXSOFT_CLIPOLD") != NULL;
        g.sample_old = getenv("WL_GXSOFT_SAMPLEOLD") != NULL;
        g.edge_old = getenv("WL_GXSOFT_EDGEOLD") != NULL;
        g.dither_old = getenv("WL_GXSOFT_DITHEROLD") != NULL;
        g.blend_old = getenv("WL_GXSOFT_BLENDOLD") != NULL;
        g.tex_old = getenv("WL_GXSOFT_TEXOLD") != NULL;
        g.screen_old = getenv("WL_GXSOFT_SCREENOLD") != NULL;
        g.divide_old = getenv("WL_GXSOFT_DIVIDEOLD") != NULL;
        g.depth_old = getenv("WL_GXSOFT_DEPTHOLD") != NULL;
        g.fog_old = getenv("WL_GXSOFT_FOGOLD") != NULL;
        g.xfmul_old = getenv("WL_GXSOFT_XFMULOLD") != NULL;
        wl_tev_eval_divide2_old(getenv("WL_GXSOFT_TEVDIV2OLD") != NULL);
    }
    efb_fill(0, 0, (int)EFB_W, (int)EFB_H, true, g.clear_rgba, true, Z_FAR);
    // (GX's state before any program: the rasterized colour)
    wl_tev_recipe(&g.fallback, WL_GX_RECIPE_VERTEX_COLOR);
    memset(&r, 0, sizeof r);
    r.frame_begin = on_frame_begin;
    r.frame_end = on_frame_end;
    r.draw = on_draw;
    r.copy = on_copy;
    r.restore = on_restore;
    r.clear = on_clear;
    r.squeeze = on_squeeze;
    r.peek = on_peek;
    r.peek_z = on_peek_z;
    r.efb_alpha = on_efb_alpha;
    r.texture_invalidate = on_texture_invalidate;
    r.display_rect = on_display_rect;
    wl_host_gx_set_renderer(&r);
    g.attached = true;
    return WL_OK;
}

void wl_gxsoft_detach(void) {
    unsigned i;

    if (!g.attached) {
        return;
    }
    wl_host_gx_set_renderer(NULL);
    for (i = 0; i < DECODED_MAX; i++) {
        decoded_free(&g.decoded[i]);
    }
    free(g.color);
    free(g.depth);
    memset(&g, 0, sizeof g);
}

bool wl_gxsoft_attached(void) {
    return g.attached;
}

void wl_gxsoft_stats(WlGxSoftStats *out) {
    *out = g.stats;
}

const uint8_t *wl_gxsoft_efb(void) {
    return g.color;
}

uint32_t wl_gxsoft_depth(uint32_t x, uint32_t y) {
    if (g.depth == NULL || x >= EFB_W || y >= EFB_H) {
        return 0xFFFFFFFFu;
    }
    return g.depth[(size_t)y * EFB_W + x];
}

const char *wl_gxsoft_issue_name(unsigned bit) {
    static const char *const names[WL_GXSOFT_ISSUES] = {"TEV program invalid", "colour channel not sent",
                                                        "texture coordinate not generated", "texture map empty",
                                                        "TLUT not loaded", "texel coordinate beyond GX's range",
                                                        "projected q not of one sign"};

    return bit < WL_GXSOFT_ISSUES ? names[bit] : "?";
}
