// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the render states GX's pixel engine takes (depth, blending, the alpha test, culling, the
// colour mask, fog, the depth bias), the viewport and the scissor.
#include <math.h>
#include <string.h>

#include "xbox/d3d8/device/d3d8_internal.h"

static WlGxCompare compare(uint32_t d3dcmp) {
    // D3DCMP_NEVER 0x200 .. ALWAYS 0x207: GX's order (GX_NEVER .. GX_ALWAYS)
    return d3dcmp >= 0x200u && d3dcmp <= 0x207u ? (WlGxCompare)(d3dcmp - 0x200u) : WL_GX_ALWAYS;
}

// A D3DBLEND factor as GX's, false when GX has none like it. GX's colour factors are the other side's: a
// source's factor reads the destination's colour, a destination's the source's (man GXSetBlendMode).
static bool blend_factor(uint32_t f, bool source, WlGxBlendFactor *out) {
    switch (f) {
    case D3D8_BLEND_ZERO: *out = WL_GX_BL_ZERO; return true;
    case D3D8_BLEND_ONE: *out = WL_GX_BL_ONE; return true;
    case D3D8_BLEND_SRCALPHA: *out = WL_GX_BL_SRCALPHA; return true;
    case D3D8_BLEND_INVSRCALPHA: *out = WL_GX_BL_INVSRCALPHA; return true;
    case D3D8_BLEND_DESTALPHA: *out = WL_GX_BL_DSTALPHA; return true;
    case D3D8_BLEND_INVDESTALPHA: *out = WL_GX_BL_INVDSTALPHA; return true;
    case D3D8_BLEND_SRCCOLOR: *out = WL_GX_BL_OTHERCLR; return !source;
    case D3D8_BLEND_INVSRCCOLOR: *out = WL_GX_BL_INVOTHERCLR; return !source;
    case D3D8_BLEND_DESTCOLOR: *out = WL_GX_BL_OTHERCLR; return source;
    case D3D8_BLEND_INVDESTCOLOR: *out = WL_GX_BL_INVOTHERCLR; return source;
    case D3D8_BLEND_SRCALPHASAT: *out = WL_GX_BL_SRCALPHA; return false; // (min(As, 1 - Ad): as As)
    default: *out = source ? WL_GX_BL_ONE : WL_GX_BL_ZERO; return false;
    }
}

// (a pixel shader's final combiner did its own fog: no pixel shader now, xi trim)
static bool fog_on(const WlD3d8Device *dev) {
    return dev->rs[WL_D3D8_RS_FOGENABLE] != 0;
}

bool d3d8_fog_table(const WlD3d8Device *dev) {
    return fog_on(dev) && dev->rs[WL_D3D8_RS_FOGTABLEMODE] != D3D8_FOG_NONE;
}

// fog from the vertex's own factor (a pre-transformed vertex's specular alpha, a program's oFog): the table off
bool d3d8_fog_vertex(const WlD3d8Device *dev) {
    return fog_on(dev) && dev->rs[WL_D3D8_RS_FOGTABLEMODE] == D3D8_FOG_NONE;
}

// The depth's pull toward the eye in 0..1 of the depth buffer: D3DRS_ZBIAS v (0..16) is the polygon offset -v
// depth steps (XDK 3911 SetRenderState_ZBias: ZOFFSET -v, ZSLOPESCALE -v/4, the solid offset on: xdk-research
// depth-render-states.md finding 2); or the polygon offset states themselves. The slope term is not drawn.
float d3d8_depth_bias(WlD3d8Device *dev) {
    return d3d8_depth_bias_of(dev, dev->rs[WL_D3D8_RS_ZBIAS]);
}

// (xi packet runtime, C10) the same for a draw's ZBIAS given (its render state as begin's set_raster would set it), the device's
// own then not read
float d3d8_depth_bias_of(WlD3d8Device *dev, uint32_t zbias) {
    float steps = 0.0f;

    if (zbias != 0) {
        steps = (float)(zbias & 0xFFu);
        d3d8_unsupported(dev, D3D8_UNS_ZBIAS_SLOPE, zbias);
    } else if (dev->rs[WL_D3D8_RS_SOLIDOFFSETENABLE] != 0) {
        float slope = d3d8_f(dev->rs[WL_D3D8_RS_POLYGONOFFSETZSLOPESCALE]);

        steps = -d3d8_f(dev->rs[WL_D3D8_RS_POLYGONOFFSETZOFFSET]);
        if (slope != 0.0f) {
            d3d8_unsupported(dev, D3D8_UNS_ZBIAS_SLOPE, dev->rs[WL_D3D8_RS_POLYGONOFFSETZSLOPESCALE]);
        }
    }
    if (!(steps == steps) || dev->zscale <= 0.0f) {
        return 0.0f;
    }
    return steps / dev->zscale;
}

// (xi zone Z3, 2026-11-24) what fog_apply last sent, the only writer of GX's fog (its type and depth planes): the
// fog GX holds, which wl_d3d8_external_sent gives the dry check (the shadow does not count the fog's sends)
static uint8_t g_fog_type_held;
static float g_fog_held[2];
// (xi zone Z4, wave 6: the values the fog last sent was made of, for the dry check; zero with no fog)
static float g_fog_sent[2];
static uint32_t g_fog_sent_rgba;

void d3d8_fog_held(uint8_t *type, float planes[2]) {
    *type = g_fog_type_held;
    planes[0] = g_fog_held[0];
    planes[1] = g_fog_held[1];
}

void d3d8_fog_sent(float levels[2], uint32_t *rgba) {
    levels[0] = g_fog_sent[0];
    levels[1] = g_fog_sent[1];
    *rgba = g_fog_sent_rgba;
}

static void fog_sent_note(const WlGxDirectFog *fog) {
    g_fog_sent[0] = fog != NULL ? fog->start : 0.0f;
    g_fog_sent[1] = fog != NULL ? fog->end : 0.0f;
    g_fog_sent_rgba = fog != NULL ? fog->rgba : 0u;
}

// A fog's start and end from the render states' values (D3DFOG_EXP's 1 - e^(-d z) is GX's 1 - 2^(-8 z / end) for
// end = 8 ln 2 / d, EXP2's 1 - e^(-(d z)^2) GX's 1 - 2^(-8 (z / end)^2) for end = sqrt(8 ln 2) / d (man GXSetFog's
// equations)), by the fog's type (WlGxFogType's low three bits: 2 linear, 4 EXP, 5 EXP2; the perspective or orthographic
// half is the type's own). fog_apply's and a Z4 record's replay's alike (the values are the draw's: the record keeps none).
void d3d8_raster_fog_shape(WlGxDirectFog *fog, float start, float end, float density) {
    switch (fog->type & 7u) {
    case 4:
        fog->start = 0.0f;
        fog->end = density > 0.0f ? 5.5451774f / density : 1e30f;
        break;
    case 5:
        fog->start = 0.0f;
        fog->end = density > 0.0f ? 2.3548200f / density : 1e30f;
        break;
    default:
        fog->start = start;
        fog->end = end;
        break;
    }
}

static void fog_apply(WlD3d8Device *dev, bool perspective, float n, float f) {
    WlGxDirectFog fog;
    float start, end, density;
    uint8_t base = perspective ? 0u : 8u;

    if (!d3d8_fog_table(dev)) {
        wl_gx_direct_fog(NULL);
        g_fog_type_held = 0;
        fog_sent_note(NULL);
        return;
    }
    start = d3d8_f(dev->rs[WL_D3D8_RS_FOGSTART]);
    end = d3d8_f(dev->rs[WL_D3D8_RS_FOGEND]);
    density = d3d8_f(dev->rs[WL_D3D8_RS_FOGDENSITY]);
    memset(&fog, 0, sizeof fog);
    switch (dev->rs[WL_D3D8_RS_FOGTABLEMODE]) {
    case D3D8_FOG_EXP:
        fog.type = (uint8_t)(base + WL_GX_FOG_PERSP_EXP);
        break;
    case D3D8_FOG_EXP2:
        fog.type = (uint8_t)(base + WL_GX_FOG_PERSP_EXP2);
        break;
    default:
        fog.type = (uint8_t)(base + WL_GX_FOG_PERSP_LIN);
        break;
    }
    d3d8_raster_fog_shape(&fog, start, end, density);
    fog.near = n;
    fog.far = f;
    fog.rgba = d3d8_gx_rgba(dev->rs[WL_D3D8_RS_FOGCOLOR]);
    wl_gx_direct_fog(&fog);
    g_fog_type_held = fog.type;
    g_fog_held[0] = n;
    g_fog_held[1] = f;
    fog_sent_note(&fog);
}

// (xi zone Z3, 2026-11-24) the fog alone, as d3d8_raster_apply sends it (wl_d3d8_external_again: a world whose depth
// planes moved by a rounding, nothing else of the raster changed)
void d3d8_raster_fog(WlD3d8Device *dev, bool perspective_fog, float fog_near, float fog_far) {
    fog_apply(dev, perspective_fog, fog_near, fog_far);
}

void d3d8_raster_apply(WlD3d8Device *dev, bool perspective_fog, float fog_near, float fog_far) {
    const uint32_t *rs = dev->rs;
    bool ztest = rs[WL_D3D8_RS_ZENABLE] != D3D8_ZB_FALSE && dev->has_depth;
    bool atest = rs[WL_D3D8_RS_ALPHATESTENABLE] != 0;
    uint32_t mask = rs[WL_D3D8_RS_COLORWRITEENABLE], rgb = mask & 0x00010101u, revsub;

    if (rs[WL_D3D8_RS_ZENABLE] == D3D8_ZB_USEW) {
        d3d8_unsupported(dev, D3D8_UNS_ZBUFFER_W, rs[WL_D3D8_RS_ZENABLE]);
    }
    wl_gx_direct_zmode(ztest, compare(rs[WL_D3D8_RS_ZFUNC]), ztest && rs[WL_D3D8_RS_ZWRITEENABLE] != 0);
    // (an alpha-tested pixel that fails writes no depth: the test before the depth's)
    wl_gx_direct_zcompare_early(!atest);
    if (atest) {
        wl_gx_direct_alpha_compare(compare(rs[WL_D3D8_RS_ALPHAFUNC]), (uint8_t)rs[WL_D3D8_RS_ALPHAREF]);
    } else {
        wl_gx_direct_alpha_compare(WL_GX_ALWAYS, 0);
    }
    if (rs[WL_D3D8_RS_LOGICOP] >= D3D8_LOGICOP_CLEAR && rs[WL_D3D8_RS_LOGICOP] <= D3D8_LOGICOP_CLEAR + 15u) {
        // D3DLOGICOP_* are GL's 0x1500.. in GX's order (GX.pdf Table 11-3)
        wl_gx_direct_blend_ex(WL_GX_BM_LOGIC, WL_GX_BL_ONE, WL_GX_BL_ZERO,
                              (WlGxLogicOp)(rs[WL_D3D8_RS_LOGICOP] - D3D8_LOGICOP_CLEAR));
    } else if (rs[WL_D3D8_RS_ALPHABLENDENABLE] != 0 && (revsub = d3d8_revsub(dev)) != D3D8_REVSUB_NONE) {
        // revsub: dst - src Fs, Fs ONE or the TEV's (combine.c revsub_stage, the program's output times it); the
        // source's factor not GX's, so not checked as one
        uint32_t f = revsub & D3D8_REVSUB_FACTOR;

        if (f == D3D8_REVSUB_ZERO) {
            wl_gx_direct_blend(WL_GX_BM_BLEND, WL_GX_BL_ZERO, WL_GX_BL_ONE); // (dst - 0: the destination, alpha too)
        } else {
            // Table fog is GX's, after the TEV (GX.pdf 11.1): the factor's stage then multiplies the colour before its
            // fog, Direct3D after (the fog is the pixel's before the blend). The same for As or 1 - As with a black fog
            // (the fog then a scale of the colour; the alpha is not fogged), not otherwise: counted.
            bool fog_differs = f != D3D8_REVSUB_ONE && d3d8_fog_table(dev) &&
                               ((rs[WL_D3D8_RS_FOGCOLOR] & 0x00FFFFFFu) != 0 || f == D3D8_REVSUB_SRCCOLOR ||
                                f == D3D8_REVSUB_INVSRCCOLOR);
            // With the alpha test on the factor's stage passes As on for it (D3D8_REVSUB_ALPHA clear): Ad - As is
            // written where Direct3D writes Ad - As Fs. An EFB with alpha keeps it, and so do the targets copied out of
            // it, which later draws sample: counted where the alpha is written into such an EFB.
            bool alpha_differs = d3d8_revsub_stage(dev) != 0u && (revsub & D3D8_REVSUB_ALPHA) == 0 &&
                                 (mask & 0x01000000u) != 0 && d3d8_format_alpha(dev->cfg.back_format);

            if (fog_differs || alpha_differs) {
                d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            }
            wl_gx_direct_blend(WL_GX_BM_SUBTRACT, WL_GX_BL_ONE, WL_GX_BL_ONE);
        }
    } else if (rs[WL_D3D8_RS_ALPHABLENDENABLE] != 0) {
        WlGxBlendFactor src, dst;
        bool ok = blend_factor(rs[WL_D3D8_RS_SRCBLEND], true, &src);

        ok = blend_factor(rs[WL_D3D8_RS_DESTBLEND], false, &dst) && ok;
        if (!ok) {
            d3d8_unsupported(dev, D3D8_UNS_BLEND_FACTOR, rs[WL_D3D8_RS_SRCBLEND] << 16 | (rs[WL_D3D8_RS_DESTBLEND] & 0xFFFFu));
        }
        switch (rs[WL_D3D8_RS_BLENDOP]) {
        case D3D8_BLENDOP_ADD:
            wl_gx_direct_blend(WL_GX_BM_BLEND, src, dst);
            break;
        case D3D8_BLENDOP_REVSUBTRACT:
            // (destination minus source: GX's subtract, which takes no factors; those revsub draws exactly above, the
            // others' factors dropped, and all of them with the switch d3d8revsubold)
            if (rs[WL_D3D8_RS_SRCBLEND] != D3D8_BLEND_ONE || rs[WL_D3D8_RS_DESTBLEND] != D3D8_BLEND_ONE) {
                d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            }
            wl_gx_direct_blend(WL_GX_BM_SUBTRACT, WL_GX_BL_ONE, WL_GX_BL_ONE);
            break;
        default:
            d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            wl_gx_direct_blend(WL_GX_BM_BLEND, src, dst);
            break;
        }
    } else {
        wl_gx_direct_blend(WL_GX_BM_NONE, WL_GX_BL_ONE, WL_GX_BL_ZERO);
    }
    if (rgb != 0 && rgb != 0x00010101u) {
        d3d8_unsupported(dev, D3D8_UNS_COLOR_MASK, mask);
    }
    wl_gx_direct_color_update(rgb != 0, (mask & 0x01000000u) != 0);
    switch (rs[WL_D3D8_RS_CULLMODE]) {
    // the winding on the screen (y down): GX's front face clockwise
    case D3D8_CULL_CW: wl_gx_direct_cull(WL_GX_CULL_FRONT); break;
    case D3D8_CULL_CCW: wl_gx_direct_cull(WL_GX_CULL_BACK); break;
    default: wl_gx_direct_cull(WL_GX_CULL_NONE); break;
    }
    // (the stencil: stencil.c's depth layers, set after these states)
    if (rs[WL_D3D8_RS_FILLMODE] != D3D8_FILL_SOLID) {
        d3d8_unsupported(dev, D3D8_UNS_FILL_MODE, rs[WL_D3D8_RS_FILLMODE]);
    }
    if (rs[WL_D3D8_RS_SHADEMODE] != D3D8_SHADE_GOURAUD) {
        d3d8_unsupported(dev, D3D8_UNS_FLAT_SHADE, rs[WL_D3D8_RS_SHADEMODE]);
    }
    wl_gx_direct_dither(rs[WL_D3D8_RS_DITHERENABLE] != 0);
    fog_apply(dev, perspective_fog, fog_near, fog_far);
}

// The viewport: D3D's (the transform unit maps clip space into it: the NV2A's border of 0.53125 pixel in)
// or the whole back buffer (vertices already in its pixels); and the scissor, the viewport within the
// back buffer and SetScissors' rectangle. A picture drawn narrow maps both into its columns.
void d3d8_view_apply(WlD3d8Device *dev, bool whole) {
    float x = 0.0f, y = 0.0f, w = (float)dev->cfg.width, h = (float)dev->cfg.height;
    float k = dev->narrow ? (float)dev->narrow_w / (float)dev->cfg.width : 1.0f;
    float ox = dev->narrow ? (float)dev->narrow_x : (float)dev->efb_ox; // (xi shadow: a side target's column)
    int x0 = (int)dev->vp.x, y0 = (int)dev->vp.y, x1 = x0 + (int)dev->vp.width, y1 = y0 + (int)dev->vp.height;

    if (!whole) {
        x = (float)dev->vp.x + 0.53125f;
        y = (float)dev->vp.y + 0.53125f;
        w = (float)dev->vp.width;
        h = (float)dev->vp.height;
    }
    wl_gx_direct_viewport(ox + x * k, y, w * k, h);
    if (dev->scissor_count != 0) {
        const int32_t *r = dev->scissor[0];

        x0 = r[0] > x0 ? r[0] : x0;
        y0 = r[1] > y0 ? r[1] : y0;
        x1 = r[2] < x1 ? r[2] : x1;
        y1 = r[3] < y1 ? r[3] : y1;
    }
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > (int)dev->cfg.width ? (int)dev->cfg.width : x1;
    y1 = y1 > (int)dev->cfg.height ? (int)dev->cfg.height : y1;
    if (x1 <= x0 || y1 <= y0) {
        // (nothing: a scissor of one pixel off the back buffer's corner draws nothing seen)
        x0 = 0, y0 = (int)dev->cfg.height, x1 = 1, y1 = y0 + 1;
    }
    x0 = d3d8_efb_x(dev, x0);
    x1 = d3d8_efb_x(dev, x1);
    wl_gx_direct_scissor((uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
}

// (xi zone Z4, 2026-11-24) a record's fog sent as fog_apply sends it (NULL: none), the fog GX holds kept as it keeps it
void d3d8_raster_fog_set(const WlGxDirectFog *fog) {
    (wl_gx_direct_fog)(fog);
    fog_sent_note(fog);
    if (fog == NULL) {
        g_fog_type_held = 0;
        return;
    }
    g_fog_type_held = fog->type;
    g_fog_held[0] = fog->near;
    g_fog_held[1] = fog->far;
}

// ---- (xi nui, 2026-11-26) the values d3d8_view_apply and d3d8_raster_apply send, made and not sent: the native interface's view
// (once a segment) and recipe (once a material) take them; the arithmetic is theirs, line for line (the host test's pictures and
// register files compare the two ways)
void d3d8_view_of(const WlD3d8Device *dev, bool whole, float vp[4], uint32_t sc[4]) {
    float x = 0.0f, y = 0.0f, w = (float)dev->cfg.width, h = (float)dev->cfg.height;
    float k = dev->narrow ? (float)dev->narrow_w / (float)dev->cfg.width : 1.0f;
    float ox = dev->narrow ? (float)dev->narrow_x : (float)dev->efb_ox;
    int x0 = (int)dev->vp.x, y0 = (int)dev->vp.y, x1 = x0 + (int)dev->vp.width, y1 = y0 + (int)dev->vp.height;

    if (!whole) {
        x = (float)dev->vp.x + 0.53125f;
        y = (float)dev->vp.y + 0.53125f;
        w = (float)dev->vp.width;
        h = (float)dev->vp.height;
    }
    vp[0] = ox + x * k, vp[1] = y, vp[2] = w * k, vp[3] = h;
    if (dev->scissor_count != 0) {
        const int32_t *r = dev->scissor[0];

        x0 = r[0] > x0 ? r[0] : x0;
        y0 = r[1] > y0 ? r[1] : y0;
        x1 = r[2] < x1 ? r[2] : x1;
        y1 = r[3] < y1 ? r[3] : y1;
    }
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > (int)dev->cfg.width ? (int)dev->cfg.width : x1;
    y1 = y1 > (int)dev->cfg.height ? (int)dev->cfg.height : y1;
    if (x1 <= x0 || y1 <= y0) {
        x0 = 0, y0 = (int)dev->cfg.height, x1 = 1, y1 = y0 + 1;
    }
    x0 = d3d8_efb_x(dev, x0);
    x1 = d3d8_efb_x(dev, x1);
    sc[0] = (uint32_t)x0, sc[1] = (uint32_t)y0, sc[2] = (uint32_t)(x1 - x0), sc[3] = (uint32_t)(y1 - y0);
}

bool d3d8_raster_of(WlD3d8Device *dev, WlD3d8NuiRaster *out) {
    const uint32_t *rs = dev->rs;
    bool ztest = rs[WL_D3D8_RS_ZENABLE] != D3D8_ZB_FALSE && dev->has_depth;
    bool atest = rs[WL_D3D8_RS_ALPHATESTENABLE] != 0;
    uint32_t mask = rs[WL_D3D8_RS_COLORWRITEENABLE], rgb = mask & 0x00010101u, revsub;

    if (d3d8_fog_table(dev)) {
        return false; // (the interface's draws have none: a fog table's draw goes the old way)
    }
    if (rs[WL_D3D8_RS_ZENABLE] == D3D8_ZB_USEW) {
        d3d8_unsupported(dev, D3D8_UNS_ZBUFFER_W, rs[WL_D3D8_RS_ZENABLE]);
    }
    out->ztest = ztest, out->zfunc = (uint8_t)compare(rs[WL_D3D8_RS_ZFUNC]), out->zwrite = ztest && rs[WL_D3D8_RS_ZWRITEENABLE] != 0;
    out->zearly = !atest;
    out->acomp = (uint8_t)(atest ? compare(rs[WL_D3D8_RS_ALPHAFUNC]) : WL_GX_ALWAYS);
    out->aref = (uint8_t)(atest ? (uint8_t)rs[WL_D3D8_RS_ALPHAREF] : 0u);
    out->blogic = WL_GX_LO_CLEAR;
    if (rs[WL_D3D8_RS_LOGICOP] >= D3D8_LOGICOP_CLEAR && rs[WL_D3D8_RS_LOGICOP] <= D3D8_LOGICOP_CLEAR + 15u) {
        out->bmode = WL_GX_BM_LOGIC, out->bsrc = WL_GX_BL_ONE, out->bdst = WL_GX_BL_ZERO;
        out->blogic = (uint8_t)(rs[WL_D3D8_RS_LOGICOP] - D3D8_LOGICOP_CLEAR);
    } else if (rs[WL_D3D8_RS_ALPHABLENDENABLE] != 0 && (revsub = d3d8_revsub(dev)) != D3D8_REVSUB_NONE) {
        uint32_t f = revsub & D3D8_REVSUB_FACTOR;

        if (f == D3D8_REVSUB_ZERO) {
            out->bmode = WL_GX_BM_BLEND, out->bsrc = WL_GX_BL_ZERO, out->bdst = WL_GX_BL_ONE;
        } else {
            bool fog_differs = f != D3D8_REVSUB_ONE && d3d8_fog_table(dev) &&
                               ((rs[WL_D3D8_RS_FOGCOLOR] & 0x00FFFFFFu) != 0 || f == D3D8_REVSUB_SRCCOLOR ||
                                f == D3D8_REVSUB_INVSRCCOLOR);
            bool alpha_differs = d3d8_revsub_stage(dev) != 0u && (revsub & D3D8_REVSUB_ALPHA) == 0 &&
                                 (mask & 0x01000000u) != 0 && d3d8_format_alpha(dev->cfg.back_format);

            if (fog_differs || alpha_differs) {
                d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            }
            out->bmode = WL_GX_BM_SUBTRACT, out->bsrc = WL_GX_BL_ONE, out->bdst = WL_GX_BL_ONE;
        }
    } else if (rs[WL_D3D8_RS_ALPHABLENDENABLE] != 0) {
        WlGxBlendFactor src, dst;
        bool ok = blend_factor(rs[WL_D3D8_RS_SRCBLEND], true, &src);

        ok = blend_factor(rs[WL_D3D8_RS_DESTBLEND], false, &dst) && ok;
        if (!ok) {
            d3d8_unsupported(dev, D3D8_UNS_BLEND_FACTOR, rs[WL_D3D8_RS_SRCBLEND] << 16 | (rs[WL_D3D8_RS_DESTBLEND] & 0xFFFFu));
        }
        switch (rs[WL_D3D8_RS_BLENDOP]) {
        case D3D8_BLENDOP_ADD:
            out->bmode = WL_GX_BM_BLEND, out->bsrc = (uint8_t)src, out->bdst = (uint8_t)dst;
            break;
        case D3D8_BLENDOP_REVSUBTRACT:
            if (rs[WL_D3D8_RS_SRCBLEND] != D3D8_BLEND_ONE || rs[WL_D3D8_RS_DESTBLEND] != D3D8_BLEND_ONE) {
                d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            }
            out->bmode = WL_GX_BM_SUBTRACT, out->bsrc = WL_GX_BL_ONE, out->bdst = WL_GX_BL_ONE;
            break;
        default:
            d3d8_unsupported(dev, D3D8_UNS_BLEND_OP, rs[WL_D3D8_RS_BLENDOP]);
            out->bmode = WL_GX_BM_BLEND, out->bsrc = (uint8_t)src, out->bdst = (uint8_t)dst;
            break;
        }
    } else {
        out->bmode = WL_GX_BM_NONE, out->bsrc = WL_GX_BL_ONE, out->bdst = WL_GX_BL_ZERO;
    }
    if (rgb != 0 && rgb != 0x00010101u) {
        d3d8_unsupported(dev, D3D8_UNS_COLOR_MASK, mask);
    }
    out->cupd = rgb != 0, out->aupd = (mask & 0x01000000u) != 0;
    switch (rs[WL_D3D8_RS_CULLMODE]) {
    case D3D8_CULL_CW: out->cull = WL_GX_CULL_FRONT; break;
    case D3D8_CULL_CCW: out->cull = WL_GX_CULL_BACK; break;
    default: out->cull = WL_GX_CULL_NONE; break;
    }
    if (rs[WL_D3D8_RS_FILLMODE] != D3D8_FILL_SOLID) {
        d3d8_unsupported(dev, D3D8_UNS_FILL_MODE, rs[WL_D3D8_RS_FILLMODE]);
    }
    if (rs[WL_D3D8_RS_SHADEMODE] != D3D8_SHADE_GOURAUD) {
        d3d8_unsupported(dev, D3D8_UNS_FLAT_SHADE, rs[WL_D3D8_RS_SHADEMODE]);
    }
    out->dither = rs[WL_D3D8_RS_DITHERENABLE] != 0;
    return true;
}

// ---- (xi zonegx, 2026-11-27) d3d8_raster_of with the fog's table taken: the zone natively into GX (draw_zgx.inc) makes a material's
// raster once and sends the fog itself at its draws, by fog_apply's type, shape and colour (the planes the instance's class's)
bool d3d8_raster_of_zgx(WlD3d8Device *dev, bool perspective, WlD3d8NuiRaster *out, uint8_t *fog_type) {
    const uint32_t *rs = dev->rs;
    const uint32_t keep = rs[WL_D3D8_RS_FOGENABLE];
    bool ok;

    *fog_type = 0;
    if (d3d8_fog_table(dev)) {
        const uint8_t base = perspective ? 0u : 8u;

        switch (rs[WL_D3D8_RS_FOGTABLEMODE]) {
        case D3D8_FOG_EXP: *fog_type = (uint8_t)(base + WL_GX_FOG_PERSP_EXP); break;
        case D3D8_FOG_EXP2: *fog_type = (uint8_t)(base + WL_GX_FOG_PERSP_EXP2); break;
        default: *fog_type = (uint8_t)(base + WL_GX_FOG_PERSP_LIN); break;
        }
        dev->rs[WL_D3D8_RS_FOGENABLE] = 0; // (d3d8_raster_of's refusal of a fog table: its other values are the fog's own)
    }
    ok = d3d8_raster_of(dev, out);
    dev->rs[WL_D3D8_RS_FOGENABLE] = keep;
    return ok;
}
