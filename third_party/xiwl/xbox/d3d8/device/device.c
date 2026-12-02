// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the device's lifecycle, its state, clears, presents and what it reports.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/base.h"
#include "wl/base/endian.h"
#include "wl/platform/gx_target.h"
#include "xbox/d3d8/device/d3d8_internal.h"

// ---- small things ----------------------------------------------------------------------------------

const uint8_t *d3d8_guest(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    if (dev->cfg.mem.ptr == NULL || bytes == 0) {
        return NULL;
    }
    return (const uint8_t *)dev->cfg.mem.ptr(dev->cfg.mem.ctx, va, bytes);
}

float d3d8_f(uint32_t bits) {
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static uint32_t f_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

uint32_t d3d8_gx_rgba(uint32_t argb) {
    return (argb << 8) | (argb >> 24);
}

static const char *const g_uns_names[D3D8_UNS_COUNT] = {
    "stencil", "w-buffer", "blend factor", "blend op", "colour write mask", "z-bias slope", "fill mode",
    "flat shading", "fixed-function lighting", "texture coordinate generation", "vertex blending",
    "texture op", "texture argument", "texture format", "texture kind (cube, volume, size)", "texture address",
    "projected texture coordinate", "vertex declaration", "vertex program", "pixel shader",
    "pixel shader texture mode", "render target", "exclusive scissor", "primitive", "guest memory",
};

void d3d8_unsupported(WlD3d8Device *dev, D3d8Unsupported what, uint32_t value) {
    dev->stats.unsupported++;
    dev->stats.unsupported_memory += what == D3D8_UNS_MEMORY ? 1u : 0u;
    if ((unsigned)what < 32u && (dev->logged & (1u << what)) == 0) {
        dev->logged |= 1u << what;
        WL_LOG_W(D3D8_TAG, "not drawn as asked: %s (0x%X); logged once", g_uns_names[what], (unsigned)value);
    }
}

// ---- defaults ---------------------------------------------------------------------------------------

static void set_rs(WlD3d8Device *dev, WlD3d8Rs rs, uint32_t v) {
    dev->rs[rs] = v;
}

// Direct3D 8's initial states (the D3DRENDERSTATETYPE and D3DTEXTURESTAGESTATETYPE pages' defaults)
static void defaults(WlD3d8Device *dev) {
    uint32_t s;

    memset(dev->rs, 0, sizeof dev->rs);
    set_rs(dev, WL_D3D8_RS_ZENABLE, dev->has_depth ? D3D8_ZB_TRUE : D3D8_ZB_FALSE);
    set_rs(dev, WL_D3D8_RS_ZFUNC, D3D8_CMP_NEVER + 3u); // LESSEQUAL
    set_rs(dev, WL_D3D8_RS_ZWRITEENABLE, 1);
    set_rs(dev, WL_D3D8_RS_ALPHAFUNC, D3D8_CMP_NEVER + 7u); // ALWAYS
    set_rs(dev, WL_D3D8_RS_SRCBLEND, D3D8_BLEND_ONE);
    set_rs(dev, WL_D3D8_RS_DESTBLEND, D3D8_BLEND_ZERO);
    set_rs(dev, WL_D3D8_RS_BLENDOP, D3D8_BLENDOP_ADD);
    set_rs(dev, WL_D3D8_RS_CULLMODE, D3D8_CULL_CCW);
    set_rs(dev, WL_D3D8_RS_FRONTFACE, D3D8_CULL_CW);
    set_rs(dev, WL_D3D8_RS_COLORWRITEENABLE, 0x01010101u);
    set_rs(dev, WL_D3D8_RS_SHADEMODE, D3D8_SHADE_GOURAUD);
    set_rs(dev, WL_D3D8_RS_FILLMODE, D3D8_FILL_SOLID);
    set_rs(dev, WL_D3D8_RS_BACKFILLMODE, D3D8_FILL_SOLID);
    set_rs(dev, WL_D3D8_RS_LIGHTING, 1);
    set_rs(dev, WL_D3D8_RS_COLORVERTEX, 1);
    set_rs(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);  // D3DMCS_COLOR1
    set_rs(dev, WL_D3D8_RS_SPECULARMATERIALSOURCE, 2); // D3DMCS_COLOR2
    set_rs(dev, WL_D3D8_RS_TEXTUREFACTOR, 0xFFFFFFFFu);
    set_rs(dev, WL_D3D8_RS_FOGEND, f_bits(1.0f));
    set_rs(dev, WL_D3D8_RS_FOGDENSITY, f_bits(1.0f));
    set_rs(dev, WL_D3D8_RS_STENCILFUNC, D3D8_CMP_NEVER + 7u);
    set_rs(dev, WL_D3D8_RS_STENCILFAIL, D3D8_STENCILOP_KEEP);
    set_rs(dev, WL_D3D8_RS_STENCILZFAIL, D3D8_STENCILOP_KEEP);
    set_rs(dev, WL_D3D8_RS_STENCILPASS, D3D8_STENCILOP_KEEP);
    set_rs(dev, WL_D3D8_RS_STENCILMASK, 0xFFu);
    set_rs(dev, WL_D3D8_RS_STENCILWRITEMASK, 0xFFu);
    set_rs(dev, WL_D3D8_RS_POINTSIZE, f_bits(1.0f));
    set_rs(dev, WL_D3D8_RS_POINTSCALE_A, f_bits(1.0f));
    set_rs(dev, WL_D3D8_RS_LINEWIDTH, f_bits(1.0f));
    set_rs(dev, WL_D3D8_RS_MULTISAMPLEMASK, 0xFFFFFFFFu);
    set_rs(dev, WL_D3D8_RS_DITHERENABLE, 0);
    memset(dev->tss, 0, sizeof dev->tss);
    for (s = 0; s < D3D8_STAGES; s++) {
        uint32_t *t = dev->tss[s];

        t[WL_D3D8_TSS_COLOROP] = s == 0 ? D3D8_TOP_MODULATE : D3D8_TOP_DISABLE;
        t[WL_D3D8_TSS_ALPHAOP] = s == 0 ? D3D8_TOP_SELECTARG1 : D3D8_TOP_DISABLE;
        t[WL_D3D8_TSS_COLORARG1] = D3D8_TA_TEXTURE;
        t[WL_D3D8_TSS_COLORARG2] = D3D8_TA_CURRENT;
        t[WL_D3D8_TSS_ALPHAARG1] = D3D8_TA_TEXTURE;
        t[WL_D3D8_TSS_ALPHAARG2] = D3D8_TA_CURRENT;
        t[WL_D3D8_TSS_COLORARG0] = D3D8_TA_CURRENT;
        t[WL_D3D8_TSS_ALPHAARG0] = D3D8_TA_CURRENT;
        t[WL_D3D8_TSS_RESULTARG] = D3D8_TA_CURRENT;
        t[WL_D3D8_TSS_TEXCOORDINDEX] = s;
        t[WL_D3D8_TSS_ADDRESSU] = D3D8_TADDRESS_WRAP;
        t[WL_D3D8_TSS_ADDRESSV] = D3D8_TADDRESS_WRAP;
        t[WL_D3D8_TSS_ADDRESSW] = D3D8_TADDRESS_WRAP;
        t[WL_D3D8_TSS_MAGFILTER] = D3D8_TEXF_POINT;
        t[WL_D3D8_TSS_MINFILTER] = D3D8_TEXF_POINT;
        t[WL_D3D8_TSS_MIPFILTER] = D3D8_TEXF_NONE;
        t[WL_D3D8_TSS_MAXANISOTROPY] = 1;
    }
}

// the depth buffer's largest value (XDK 3911 D3D8Types.h D3DZ_MAX_*) by its D3DFORMAT's format field
static float depth_max(uint32_t format, bool *has) {
    uint32_t f = format == 0 ? 0x2Au : (format & 0xFFu);

    *has = format != 0xFFFFFFFFu;
    switch (f) {
    case 0x2C: case 0x30: return 65535.0f;   // D16, LIN_D16
    case 0x2D: case 0x31: return 511.9375f;  // F16, LIN_F16
    default: return 16777215.0f;             // D24S8, LIN_D24S8 (F24S8 drawn as fixed point)
    }
}

// ---- waits ------------------------------------------------------------------------------------------

static bool g_overlap_old; // wl_d3d8_set_overlap_old
static bool g_shot_old;    // wl_d3d8_set_shot_old (xi, 2026-11-23)

void wl_d3d8_set_shot_old(bool old) {
    if (old && !g_shot_old) {
        WL_LOG_I(D3D8_TAG, "a shot read back whole into a kept copy, as before (d3d8shotold)");
    }
    g_shot_old = old;
}

void wl_d3d8_set_overlap_old(bool old) {
    if (old && !g_overlap_old) {
        WL_LOG_I(D3D8_TAG, "each frame's end waits for GX to finish it, as before (d3d8overlapold)");
    }
    g_overlap_old = old;
}

void wl_d3d8_wait_note(WlD3d8Device *dev, WlD3d8WaitSite site, uint64_t t0_us) {
    uint64_t d;
    uint32_t us;

    if (dev == NULL || (unsigned)site >= WL_D3D8_WAIT_SITES) {
        return;
    }
    d = wl_platform_time_us() - t0_us;
    us = d > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)d;
    dev->waits.count[site]++;
    dev->waits.us[site] += us;
    dev->waits.max_us[site] = us > dev->waits.max_us[site] ? us : dev->waits.max_us[site];
}

void wl_d3d8_wait_stats(const WlD3d8Device *dev, WlD3d8WaitStats *out) {
    if (dev != NULL && out != NULL) {
        *out = dev->waits;
    }
}

const char *wl_d3d8_wait_name(WlD3d8WaitSite site) {
    static const char *const names[WL_D3D8_WAIT_SITES] = {"end_frame", "retire",  "room", "texture", "target",
                                                          "read_back", "vbcache", "shot", "vblank"};
    return (unsigned)site < WL_D3D8_WAIT_SITES ? names[site] : "?";
}

// every 300 presents: each site's waits since the last line, their time and the longest yet (a warning: a run's log at
// its default level shows where the processor waited for GX, per frame)
static void waits_log(WlD3d8Device *dev) {
    char line[512];
    size_t at = 0;
    unsigned i;

    for (i = 0; i < WL_D3D8_WAIT_SITES && at < sizeof line; i++) {
        uint32_t n = dev->waits.count[i] - dev->waits_logged.count[i];
        uint64_t us = dev->waits.us[i] - dev->waits_logged.us[i];
        int k;

        if (n == 0) {
            continue;
        }
        k = snprintf(line + at, sizeof line - at, "%s%s %u (%u ms, longest %u us)", at != 0 ? ", " : "",
                     wl_d3d8_wait_name((WlD3d8WaitSite)i), (unsigned)n, (unsigned)(us / 1000u),
                     (unsigned)dev->waits.max_us[i]);
        at = k > 0 ? at + (size_t)k : at;
    }
    WL_LOG_W(D3D8_TAG, "frame %u: GX waits over the last 300 presents (frames %s): %s", (unsigned)dev->frame,
             g_overlap_old ? "not overlapped, d3d8overlapold" : "overlapped", at != 0 ? line : "none");
    dev->waits_logged = dev->waits;
}

bool d3d8_sync(WlD3d8Device *dev, WlD3d8WaitSite site) {
    uint64_t t0 = wl_platform_time_us();
    bool ok = wl_gx_sync();

    wl_d3d8_wait_note(dev, site, t0);
    return ok;
}

bool d3d8_fence_wait(WlD3d8Device *dev, WlD3d8WaitSite site, uint32_t fence) {
    uint64_t t0;
    bool ok;

    if (wl_gx_fence_passed(fence)) {
        return true;
    }
    t0 = wl_platform_time_us();
    ok = wl_gx_fence_wait(fence);
    wl_d3d8_wait_note(dev, site, t0);
    return ok;
}

// ---- lifecycle --------------------------------------------------------------------------------------

WlResult wl_d3d8_create(const WlD3d8Config *cfg, WlD3d8Device **out) {
    WlD3d8Device *dev;
    uint32_t r;

    if (cfg == NULL || out == NULL) {
        return WL_ERR_ARG;
    }
    *out = NULL;
    if (!wl_gx_ready()) {
        return WL_ERR_STATE;
    }
    dev = calloc(1, sizeof *dev);
    if (dev == NULL) {
        return WL_ERR_NOMEM;
    }
    dev->cfg = *cfg;
    if (dev->cfg.width == 0 || dev->cfg.height == 0) {
        dev->cfg.width = 640;
        dev->cfg.height = 480;
    }
    if (dev->cfg.width > 1024u || dev->cfg.height > 528u) {
        free(dev);
        return WL_ERR_ARG;
    }
    if (dev->cfg.back_format == 0) {
        dev->cfg.back_format = 0x1Eu; // LIN_X8R8G8B8
    }
    dev->zscale = depth_max(dev->cfg.depth_format, &dev->has_depth);
    if (d3d8_memory_init(dev) != WL_OK) {
        free(dev);
        return WL_ERR_NOMEM;
    }
    d3d8_alpha_tiles_init(dev); // (xi texfirst S2: before any texture)
    d3d8_textures_cache_size(dev); // (xi texfirst S3: the cache's entries in use, wl_d3d8_set_texcache)
    defaults(dev);
    d3d8_state_init(dev);
    dev->vbc_kb = D3D8_VBC_DEFAULT_KB; // (vbcache.c: wl_d3d8_set_vbcache)
    dev->fc_kb = D3D8_FC_DEFAULT_KB;   // (fetchcache.c: wl_d3d8_set_fetchcache)
    d3d8_fetchcache_init(dev);         // (fetch3: its cache and block made now, not mid-level)
    for (r = 0; r < 10; r++) {
        uint32_t i;
        for (i = 0; i < 16; i++) {
            dev->transform[r][i] = (i % 5u) == 0 ? 1.0f : 0.0f;
        }
    }
    for (r = 0; r < D3D8_REGS; r++) {
        dev->current[r][3] = 1.0f;
    }
    dev->current[D3D8_VSDE_DIFFUSE][0] = dev->current[D3D8_VSDE_DIFFUSE][1] = dev->current[D3D8_VSDE_DIFFUSE][2] = 1.0f;
    {
        WlD3d8Viewport vp = {0, 0, dev->cfg.width, dev->cfg.height, 0.0f, 1.0f};
        wl_d3d8_set_viewport(dev, &vp);
    }
    dev->fvf_decl_of = 0xFFFFFFFFu;
    dev->clear_rgba = 0x000000FFu;
#if defined(__wii__)
    dev->keep_frames = false;
#else
    dev->keep_frames = true;
#endif
    wl_gx_set_efb_alpha(d3d8_format_alpha(dev->cfg.back_format));
    // (xi wide) an anamorphic picture: the back buffer's columns squeezed into the EFB's first anamorphic_w, which are
    // the back buffer as the GX layer sees it (its parks, its targets' room)
    if (dev->cfg.anamorphic_w != 0u && dev->cfg.anamorphic_w < dev->cfg.width) {
        dev->narrow = dev->anamorphic = true;
        dev->narrow_x = 0u;
        dev->narrow_w = dev->cfg.anamorphic_w;
    }
    wl_gx_target_set_back_buffer_size(dev->anamorphic ? dev->narrow_w : dev->cfg.width, dev->cfg.height);
    d3d8_target_lazy_depth(); // (xi texfirst S1: the park's depth when a target writes depth: target.c)
    // (the next frame begun while GX draws this one: everything GX may read is retired until it is past it)
    wl_gx_set_frame_overlap(!g_overlap_old);
    // a 4:3 picture on a 16:9 screen drawn narrow, as xbox/gpu draws it (a title's own 16:9 picture whole)
    if (dev->anamorphic) {
        WL_LOG_I(D3D8_TAG, "16:9 anamorphic: the back buffer's %u columns drawn into the EFB's %u", (unsigned)dev->cfg.width,
                 (unsigned)dev->narrow_w);
    } else if (!dev->cfg.widescreen && wl_gx_draw_narrow(true)) {
        if (wl_gx_target_picture(&dev->narrow_x, &dev->narrow_w) && dev->narrow_w != 0) {
            dev->narrow = true;
            WL_LOG_I(D3D8_TAG, "16:9: the picture drawn into columns %u..%u", (unsigned)dev->narrow_x,
                     (unsigned)(dev->narrow_x + dev->narrow_w));
        } else {
            (void)wl_gx_draw_narrow(false);
        }
    }
    WL_LOG_I(D3D8_TAG, "device %ux%u, back 0x%X, depth 0x%X (max %.0f)", (unsigned)dev->cfg.width,
             (unsigned)dev->cfg.height, (unsigned)dev->cfg.back_format, (unsigned)dev->cfg.depth_format,
             (double)dev->zscale);
    *out = dev;
    return WL_OK;
}

#if defined(__wii__)
static void shot_bands_free(WlD3d8Device *dev);
#endif

void wl_d3d8_destroy(WlD3d8Device *dev) {
    if (dev == NULL) {
        return;
    }
    d3d8_batch_change(dev, true);
    if (dev->frame_open) {
        (void)wl_gx_end_frame();
        dev->frame_open = false;
    }
    (void)d3d8_sync(dev, WL_D3D8_WAIT_SHOT);
    wl_gx_set_frame_overlap(false);
    if (dev->narrow && !dev->anamorphic) {
        (void)wl_gx_draw_narrow(false);
    }
    d3d8_textures_clear(dev);
    d3d8_vbcache_free(dev);
    d3d8_fetchcache_free(dev);
    d3d8_ext_destroy(dev);
    d3d8_scratch_free(dev);
    d3d8_state_free(dev);
    d3d8_memory_fini(dev);
    d3d8_alpha_tiles_fini(dev);
#if defined(__wii__)
    shot_bands_free(dev);
#endif
    free(dev->frame_rgba);
    free(dev->shot);
    free(dev);
}

void d3d8_frame_open(WlD3d8Device *dev) {
    if (!dev->frame_open) {
        wl_gx_begin_frame(dev->clear_rgba);
        dev->frame_open = true;
        dev->gx_dirty = true;
    }
}

// ---- state ------------------------------------------------------------------------------------------

void wl_d3d8_set_render_state(WlD3d8Device *dev, WlD3d8Rs rs, uint32_t value) {
    if (dev == NULL || (unsigned)rs >= WL_D3D8_RS_COUNT) {
        return;
    }
    // (combine.c: a draw's program found again without a look; only the states it is made from move it)
    dev->state_gen += dev->rs[rs] != value && d3d8_rs_moves_state(dev, rs);
    d3d8_batch_change(dev, dev->rs[rs] != value); // (immediate mode's pending draws: batch.c)
    dev->rs[rs] = value;
}

uint32_t wl_d3d8_get_render_state(const WlD3d8Device *dev, WlD3d8Rs rs) {
    return dev != NULL && (unsigned)rs < WL_D3D8_RS_COUNT ? dev->rs[rs] : 0;
}

void wl_d3d8_set_texture_stage_state(WlD3d8Device *dev, uint32_t stage, WlD3d8Tss tss, uint32_t value) {
    if (dev == NULL || stage >= D3D8_STAGES || (unsigned)tss >= WL_D3D8_TSS_COUNT) {
        return;
    }
    dev->state_gen += dev->tss[stage][tss] != value && d3d8_tss_moves_state(dev, tss);
    d3d8_batch_change(dev, dev->tss[stage][tss] != value);
    dev->tss[stage][tss] = value;
}

uint32_t wl_d3d8_get_texture_stage_state(const WlD3d8Device *dev, uint32_t stage, WlD3d8Tss tss) {
    if (dev == NULL || stage >= D3D8_STAGES || (unsigned)tss >= WL_D3D8_TSS_COUNT) {
        return 0;
    }
    return dev->tss[stage][tss];
}

void wl_d3d8_set_transform(WlD3d8Device *dev, uint32_t ts, const float m[16]) {
    if (dev != NULL && ts < D3D8_TRANSFORMS && m != NULL) {
        d3d8_batch_change(dev, memcmp(dev->transform[ts], m, sizeof dev->transform[ts]) != 0);
        dev->view_gen += ts == 0u && memcmp(dev->transform[0], m, sizeof dev->transform[0]) != 0; // (xi lightcache)
        memcpy(dev->transform[ts], m, sizeof dev->transform[ts]);
    }
}

void wl_d3d8_get_transform(const WlD3d8Device *dev, uint32_t ts, float m[16]) {
    if (dev != NULL && ts < D3D8_TRANSFORMS && m != NULL) {
        memcpy(m, dev->transform[ts], sizeof dev->transform[ts]);
    }
}

// The viewport, and the constants a vertex program reads it from as the XDK's SetViewport writes them
// (xdk-research vertex-pushbuffer-perf.md finding 1: c[-38] the scale (w/2, -h/2, (MaxZ - MinZ) ZScale, 0),
// c[-37] the offset (x + w/2 + 0.53125, y + h/2 + 0.53125, MinZ ZScale, 0); 0.53125 the NV2A's border, no
// multisampling)
void wl_d3d8_set_viewport(WlD3d8Device *dev, const WlD3d8Viewport *vp) {
    float *scale, *offset;

    if (dev == NULL || vp == NULL) {
        return;
    }
    d3d8_batch_change(dev, memcmp(&dev->vp, vp, sizeof *vp) != 0);
    dev->vp = *vp;
    scale = dev->constants[D3D8_CONSTANT_BIAS - 38];
    offset = dev->constants[D3D8_CONSTANT_BIAS - 37];
    scale[0] = (float)vp->width * 0.5f;
    scale[1] = -(float)vp->height * 0.5f;
    scale[2] = (vp->max_z - vp->min_z) * dev->zscale;
    scale[3] = 0.0f;
    offset[0] = (float)vp->x + (float)vp->width * 0.5f + 0.53125f;
    offset[1] = (float)vp->y + (float)vp->height * 0.5f + 0.53125f;
    offset[2] = vp->min_z * dev->zscale;
    offset[3] = 0.0f;
}

void wl_d3d8_get_viewport(const WlD3d8Device *dev, WlD3d8Viewport *vp) {
    if (dev != NULL && vp != NULL) {
        *vp = dev->vp;
    }
}

void wl_d3d8_set_scissors(WlD3d8Device *dev, uint32_t count, int exclusive, const int32_t (*rects)[4]) {
    if (dev == NULL) {
        return;
    }
    d3d8_batch_change(dev, true);
    dev->scissor_count = 0;
    if (count == 0 || rects == NULL) {
        return;
    }
    if (exclusive || count > 1) {
        d3d8_unsupported(dev, D3D8_UNS_SCISSOR, count);
    }
    if (exclusive) {
        return;
    }
    memcpy(dev->scissor[0], rects[0], sizeof dev->scissor[0]);
    dev->scissor_count = 1;
    dev->scissor_exclusive = 0;
}

void wl_d3d8_set_material(WlD3d8Device *dev, const WlD3d8Material *m) {
    if (dev != NULL && m != NULL) {
        d3d8_batch_change(dev, memcmp(&dev->material, m, sizeof *m) != 0);
        dev->material = *m;
    }
}

void wl_d3d8_set_back_material(WlD3d8Device *dev, const WlD3d8Material *m) {
    if (dev != NULL && m != NULL) {
        d3d8_batch_change(dev, memcmp(&dev->back_material, m, sizeof *m) != 0);
        dev->back_material = *m;
    }
}

// (game-doa3c: a state block's capture)
void wl_d3d8_get_material(const WlD3d8Device *dev, int back, WlD3d8Material *m) {
    if (dev != NULL && m != NULL) {
        *m = back ? dev->back_material : dev->material;
    }
}

void wl_d3d8_set_light(WlD3d8Device *dev, uint32_t index, const WlD3d8Light *light) {
    if (dev != NULL && light != NULL && index < 8u) {
        const WlD3d8Light *o = &dev->lights[index];

        d3d8_batch_change(dev, memcmp(o, light, sizeof *light) != 0);
        // (xi lightcache) the slot's generation moves with what its lamp's numbers are made of, not its colours
        dev->light_gen[index] += o->type != light->type || memcmp(o->position, light->position, sizeof o->position) != 0 ||
                                 memcmp(o->direction, light->direction, sizeof o->direction) != 0 ||
                                 memcmp(&o->theta, &light->theta, sizeof o->theta) != 0 ||
                                 memcmp(&o->phi, &light->phi, sizeof o->phi) != 0;
        dev->lights[index] = *light;
    }
}

void wl_d3d8_light_enable(WlD3d8Device *dev, uint32_t index, int on) {
    if (dev != NULL && index < 8u) {
        d3d8_batch_change(dev, ((dev->lights_on >> index) & 1u) != (on ? 1u : 0u));
        dev->lights_on = (uint8_t)(on ? dev->lights_on | (1u << index) : dev->lights_on & ~(1u << index));
    }
}

int wl_d3d8_get_light(const WlD3d8Device *dev, uint32_t index, WlD3d8Light *light) {
    if (dev == NULL || light == NULL || index >= 8u) {
        return -1;
    }
    *light = dev->lights[index];
    return (dev->lights_on >> index) & 1u;
}

// ---- resources --------------------------------------------------------------------------------------

// (field by field: the guest glue binds a texture at nearly every draw, and a call of memcmp costs more than this)
static inline bool image_differs(const WlD3d8Image *a, const WlD3d8Image *b) {
    return ((a->key ^ b->key) | (a->data_va ^ b->data_va) | (a->format ^ b->format) | (a->size ^ b->size) |
            (a->palette_va ^ b->palette_va) | (a->palette_size ^ b->palette_size)) != 0;
}

void wl_d3d8_set_texture(WlD3d8Device *dev, uint32_t stage, const WlD3d8Image *tex) {
    if (dev == NULL || stage >= D3D8_STAGES) {
        return;
    }
    {
        const bool changed = (tex != NULL && tex->data_va != 0) != dev->tex_bound[stage] ||
                             (dev->tex_bound[stage] && image_differs(&dev->tex[stage], tex));

        // (xi zone Z3: a texture's change counted apart, z3_tex, not in z3_gen: d3d8_batch_change's flush alone)
        dev->z3_tex += changed ? 1u : 0u;
        if (changed && dev->batch.draws != 0) {
            d3d8_batch_flush(dev);
        }
    }
    dev->tex_bound[stage] = tex != NULL && tex->data_va != 0;
    if (dev->tex_bound[stage]) {
        dev->tex[stage] = *tex;
    } else {
        memset(&dev->tex[stage], 0, sizeof dev->tex[stage]);
    }
}

void wl_d3d8_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    if (dev != NULL && bytes != 0) {
        d3d8_batch_change(dev, true);
        d3d8_textures_invalidate(dev, va, bytes);
        d3d8_targets_invalidate(dev, va, bytes);
        d3d8_vbcache_invalidate(dev, va, bytes);
        d3d8_fetchcache_invalidate(dev, va, bytes);
    }
}

void wl_d3d8_forget(WlD3d8Device *dev, uint32_t key) {
    if (dev != NULL && key != 0) {
        d3d8_batch_change(dev, true);
        d3d8_textures_forget(dev, key);
        d3d8_targets_forget(dev, key);
    }
}

bool wl_d3d8_rekey(WlD3d8Device *dev, uint32_t key, uint32_t new_key, uint32_t new_va) {
    if (dev == NULL || key == 0 || new_key == 0) {
        return false;
    }
    d3d8_batch_change(dev, true);
    return d3d8_textures_rekey(dev, key, new_key, new_va);
}

void wl_d3d8_set_render_target(WlD3d8Device *dev, const WlD3d8Image *color, const WlD3d8Image *depth) {
    if (dev != NULL) {
        D3D8_PKT_GUARD(dev);
        d3d8_batch_change(dev, true);
        d3d8_target_set(dev, color, depth); // (target.c)
    }
}

void wl_d3d8_set_back_buffer(WlD3d8Device *dev, const WlD3d8Image *back) {
    if (dev != NULL) {
        d3d8_batch_change(dev, true);
        d3d8_target_back_buffer(dev, back); // (target.c)
    }
}

// ---- vertices ---------------------------------------------------------------------------------------

void wl_d3d8_set_stream_source(WlD3d8Device *dev, uint32_t stream, uint32_t data_va, uint32_t stride) {
    if (dev != NULL && stream < D3D8_STREAMS) {
        d3d8_batch_change(dev, dev->stream[stream].va != data_va || dev->stream[stream].stride != stride);
        dev->stream[stream].va = data_va;
        dev->stream[stream].stride = stride;
    }
}

void wl_d3d8_set_base_vertex(WlD3d8Device *dev, uint32_t base_vertex_index) {
    if (dev != NULL) {
        d3d8_batch_change(dev, dev->base_vertex != base_vertex_index);
        dev->base_vertex = base_vertex_index;
    }
}

// The fixed function's colours its declaration does not give, set as a fixed-function shader is (an FVF, or a
// declaration without a program): "The default behavior for Direct3D when diffuse or specular color is not specified
// in an FVF or vertex shader stream declaration with the fixed function pipeline, is to initialize these values to
// defaults", white diffuse and back diffuse, black specular and back specular, "overwriting the corresponding
// persistent attributes" (XDK 4361 help: "Persistent Vertex Attributes", CreateVertexShader's Usage; the
// D3DUSAGE_PERSISTENT* flags it names are in no XDK's headers). The XDK's SetVertexShader (JSRF's, 4134: 0x190490)
// pushes SET_VERTEX_DATA4UB of registers 3, 4, 7 and 8 (methods 0x194C, 0x1950, 0x195C, 0x1960) with 0xFFFFFFFF or 0
// for each its declaration lacks, so a SetVertexData after it still counts. JSRF's level (FVF XYZ | TEX2) was drawn
// with the black diffuse its Begin/End draws had left. The switch d3d8ffcolorold (wl_d3d8_set_ffcolor_old): the
// persistent values kept, as before.
static bool g_ffcolor_old;

void wl_d3d8_set_ffcolor_old(bool on) {
    if (on && !g_ffcolor_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function shaders keep the persistent colours, as before (d3d8ffcolorold)");
    }
    g_ffcolor_old = on;
}

static void ff_default_colors(WlD3d8Device *dev, const D3d8Decl *decl) {
    static const uint8_t regs[4] = {3, 4, 7, 8}; // D3DVSDE_DIFFUSE, SPECULAR, BACKDIFFUSE, BACKSPECULAR
    unsigned i;

    if (g_ffcolor_old || decl == NULL) {
        return;
    }
    for (i = 0; i < 4u; i++) {
        uint32_t r = regs[i];
        float v = r == 3u || r == 7u ? 1.0f : 0.0f; // (0xFFFFFFFF or 0: the alpha too)
        float *c = dev->current[r];

        if ((decl->regs >> r & 1u) == 0 && (c[0] != v || c[1] != v || c[2] != v || c[3] != v)) {
            d3d8_batch_change(dev, true);
            c[0] = c[1] = c[2] = c[3] = v;
        }
    }
}

void wl_d3d8_set_fvf(WlD3d8Device *dev, uint32_t fvf) {
    if (dev != NULL) {
        d3d8_batch_change(dev, dev->fvf != fvf || dev->vs != NULL);
        dev->fvf = fvf;
        dev->vs = NULL;
        if (!g_ffcolor_old) {
            ff_default_colors(dev, d3d8_decl_current(dev));
        }
    }
}

WlResult wl_d3d8_create_vertex_shader(WlD3d8Device *dev, const uint32_t *declaration, uint32_t declaration_words,
                                      const uint32_t *function, uint32_t function_words,
                                      WlD3d8VertexShader **out) {
    WlD3d8VertexShader *vs;
    uint32_t i;

    if (dev == NULL || out == NULL) {
        return WL_ERR_ARG;
    }
    *out = NULL;
    vs = calloc(1, sizeof *vs);
    if (vs == NULL) {
        return WL_ERR_NOMEM;
    }
    if (declaration != NULL && !d3d8_decl_parse(dev, declaration, declaration_words, &vs->decl)) {
        free(vs);
        return WL_ERR_ARG;
    }
    for (i = 0; i < vs->decl.count; i++) {
        if (vs->decl.el[i].reg == D3D8_VSDE_POSITION) {
            vs->rhw = vs->decl.el[i].type == D3D8_VSDT_FLOAT4;
        }
    }
    if (function != NULL) {
        // (xi trim: the Xbox vertex programs, xbox/gpu/vsh.c and program.c, are not in this library; FFXI's draws are
        // the fixed function's, runtime/portable/gfx_gx.c makes declarations alone. A program is counted unsupported
        // and not made, as one too long for the NV2A was)
        free(vs);
        d3d8_unsupported(dev, D3D8_UNS_VERTEX_PROGRAM, function_words);
        return WL_ERR_ARG;
    }
    *out = vs;
    return WL_OK;
}

void wl_d3d8_delete_vertex_shader(WlD3d8Device *dev, WlD3d8VertexShader *vs) {
    if (vs == NULL) {
        return;
    }
    d3d8_batch_vs_gone(dev, vs);
    if (dev != NULL && dev->vs == vs) {
        dev->vs = NULL;
    }
    free(vs);
}

void wl_d3d8_set_vertex_shader(WlD3d8Device *dev, WlD3d8VertexShader *vs) {
    uint32_t i;

    if (dev == NULL) {
        return;
    }
    d3d8_batch_change(dev, dev->vs != vs);
    dev->vs = vs;
    if (vs == NULL) {
        return;
    }
    ff_default_colors(dev, &vs->decl); // (a declaration for the fixed function: every shader's now, xi trim)
    // the declaration's constants (D3DVSD_CONST) are loaded as the shader is set
    for (i = 0; i < vs->decl.const_count; i++) {
        wl_d3d8_set_vertex_shader_constant(dev, vs->decl.consts[i].reg, vs->decl.consts[i].v, vs->decl.consts[i].count);
    }
}

void wl_d3d8_set_vertex_shader_constant(WlD3d8Device *dev, int reg, const float *v, uint32_t count) {
    uint32_t i;

    if (dev == NULL || v == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        int r = reg + (int)i + D3D8_CONSTANT_BIAS;

        if (r >= 0 && r < D3D8_CONSTANTS) {
            const bool moved = memcmp(dev->constants[r], v + 4u * i, sizeof dev->constants[r]) != 0;

            d3d8_batch_change(dev, moved);
            if (moved) {
                memcpy(dev->constants[r], v + 4u * i, sizeof dev->constants[r]);
            }
        }
    }
}

void wl_d3d8_get_vertex_shader_constant(const WlD3d8Device *dev, int reg, float *v, uint32_t count) {
    uint32_t i;

    if (dev == NULL || v == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        int r = reg + (int)i + D3D8_CONSTANT_BIAS;

        if (r >= 0 && r < D3D8_CONSTANTS) {
            memcpy(v + 4u * i, dev->constants[r], sizeof dev->constants[r]);
        } else {
            memset(v + 4u * i, 0, 4u * sizeof(float));
        }
    }
}

// ---- pixel shader -----------------------------------------------------------------------------------

// (xi trim: the Xbox pixel shaders' register combiners, xbox/gpu/psh.c, are not in this library; FFXI's draws are the
// texture stages' alone, runtime/portable/gfx_gx.c never sets one. A shader set is counted unsupported, its words not
// taken, and the draws go on with the texture stages; NULL, the texture stages, is what they are drawn with anyway)
void wl_d3d8_set_pixel_shader(WlD3d8Device *dev, const uint32_t *def, uint32_t def_words) {
    if (dev != NULL && def != NULL) {
        d3d8_unsupported(dev, D3D8_UNS_PIXEL_SHADER, def_words);
    }
}

// ---- drawing ----------------------------------------------------------------------------------------

void wl_d3d8_draw_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t start, uint32_t count) {
    D3d8DrawSource src = {0};

    if (dev != NULL) {
        d3d8_draw(dev, prim, count, NULL, start, &src);
    }
}

void wl_d3d8_draw_creator_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t count, unsigned mode) {
    D3d8DrawSource src = {.prelit_mode = mode <= 2u ? mode : 0u};

    if (dev != NULL) {
        d3d8_draw(dev, prim, count, NULL, 0, &src);
    }
}

// the 16-bit indices of a draw read once, with the base vertex
static const uint32_t *read_indices(WlD3d8Device *dev, uint32_t count, uint32_t indices_va, uint32_t base) {
    const uint8_t *p = d3d8_guest(dev, indices_va, count * 2u);
    uint32_t i;

    if (p == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, indices_va);
        return NULL;
    }
    dev->order = d3d8_grow(dev, dev->order, &dev->order_cap, count, sizeof *dev->order, false);
    if (dev->order == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, count);
        return NULL;
    }
    for (i = 0; i < count; i++) {
        dev->order[i] = (uint32_t)wl_rd_le16(p + 2u * i) + base;
    }
    return dev->order;
}

// the 16-bit indices given to the draw where they are (draw.c reads each once, straight into its references): false
// when they are read here the way before (the switch d3d8drawold; a base vertex the indices would wrap past, a count
// whose bytes do not fit 32 bits); src->idx16 NULL when they are not the guest's memory (reported)
static bool index_source(WlD3d8Device *dev, uint32_t count, uint32_t indices_va, uint32_t base, D3d8DrawSource *src) {
    if (d3d8_draw_old() || base > 0xFFFF0000u || count > (1u << 24)) {
        return false;
    }
    src->idx16 = d3d8_guest(dev, indices_va, count * 2u);
    src->idx_base = base;
    src->idx_va = indices_va; // (dlist: the indices' watch, dlist.c)
    if (src->idx16 == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, indices_va);
    }
    return true;
}

void wl_d3d8_draw_indexed_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t indices_va) {
    D3d8DrawSource src = {0};
    const uint32_t *idx;

    if (dev == NULL || count == 0) {
        return;
    }
    if (index_source(dev, count, indices_va, dev->base_vertex, &src)) {
        if (src.idx16 != NULL) {
            d3d8_draw(dev, prim, count, NULL, 0, &src);
        }
        return;
    }
    idx = read_indices(dev, count, indices_va, dev->base_vertex);
    if (idx != NULL) {
        d3d8_draw(dev, prim, count, idx, 0, &src);
    }
}

void wl_d3d8_draw_vertices_up(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t data_va, uint32_t stride) {
    D3d8DrawSource src = {.up_va = data_va, .up_stride = stride};

    if (dev != NULL && data_va != 0) {
        d3d8_draw(dev, prim, count, NULL, 0, &src);
    }
}

void wl_d3d8_draw_vertices_up_mapped(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t data_va, uint32_t stride,
                                     const WlD3d8UpMap *map) {
    D3d8DrawSource src = {.up_va = data_va, .up_stride = stride, .map = map};

    if (dev != NULL && data_va != 0) {
        d3d8_draw(dev, prim, count, NULL, 0, &src);
    }
}

void wl_d3d8_draw_indexed_vertices_up(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t indices_va,
                                      uint32_t data_va, uint32_t stride) {
    D3d8DrawSource src = {.up_va = data_va, .up_stride = stride};
    const uint32_t *idx;

    if (dev == NULL || count == 0 || data_va == 0) {
        return;
    }
    if (index_source(dev, count, indices_va, 0, &src)) {
        if (src.idx16 != NULL) {
            d3d8_draw(dev, prim, count, NULL, 0, &src);
        }
        return;
    }
    idx = read_indices(dev, count, indices_va, 0);
    if (idx != NULL) {
        d3d8_draw(dev, prim, count, idx, 0, &src);
    }
}

// ---- clear and present ------------------------------------------------------------------------------

// the EFB's column of the back buffer's column x (a picture drawn narrow: its columns)
int d3d8_efb_x(const WlD3d8Device *dev, int x) {
    if (!dev->narrow) {
        return x + (int)dev->efb_ox; // (xi shadow: a side target's column, else 0)
    }
    return (int)dev->narrow_x + (int)(((int64_t)x * (int64_t)dev->narrow_w + (int64_t)(dev->cfg.width / 2u)) /
                                      (int64_t)dev->cfg.width);
}

static void clear_rect(WlD3d8Device *dev, bool colour, bool depth, uint32_t rgba, float z, int x0, int y0, int x1,
                       int y1) {
    int vx0 = (int)dev->vp.x, vy0 = (int)dev->vp.y;
    int vx1 = vx0 + (int)dev->vp.width, vy1 = vy0 + (int)dev->vp.height;

    // (clipped to the viewport and the back buffer, as Direct3D 8's Clear)
    x0 = x0 < vx0 ? vx0 : x0;
    y0 = y0 < vy0 ? vy0 : y0;
    x1 = x1 > vx1 ? vx1 : x1;
    y1 = y1 > vy1 ? vy1 : y1;
    x1 = x1 > (int)dev->cfg.width ? (int)dev->cfg.width : x1;
    y1 = y1 > (int)dev->cfg.height ? (int)dev->cfg.height : y1;
    x0 = x0 < 0 ? 0 : x0;
    y0 = y0 < 0 ? 0 : y0;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    x0 = d3d8_efb_x(dev, x0);
    x1 = d3d8_efb_x(dev, x1);
    // (the quad is clipped by GX's scissor: the rectangle's own)
    wl_gx_direct_scissor((uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0));
    wl_gx_target_clear(colour, depth, rgba, z, x0, y0, x1 - x0, y1 - y0);
}

void wl_d3d8_clear(WlD3d8Device *dev, uint32_t rect_count, const int32_t (*rects)[4], uint32_t flags,
                   uint32_t color, float z, uint32_t stencil) {
    bool colour = (flags & 0xF0u) != 0, depth = (flags & 1u) != 0 && dev != NULL && dev->has_depth;
    uint32_t rgba = d3d8_gx_rgba(color), i;

    (void)stencil;
    if (dev != NULL) {
        D3D8_PKT_GUARD(dev);
    }
    if (dev == NULL || (!colour && !depth)) {
        return;
    }
    d3d8_batch_change(dev, true);
    if (colour && (flags & 0xF0u) != 0xF0u) {
        d3d8_unsupported(dev, D3D8_UNS_COLOR_MASK, flags);
    }
    d3d8_frame_open(dev);
    // (game-burnout3f: a clear of all the surface's colour needs none of a target's picture drawn back: target.c)
    (void)d3d8_target_draw_clear(dev, (flags & 0xF0u) == 0xF0u && (rect_count == 0 || rects == NULL) && dev->vp.x == 0 &&
                                          dev->vp.y == 0 && dev->vp.width >= dev->cfg.width &&
                                          dev->vp.height >= dev->cfg.height,
                                 depth);
    z = z < 0.0f ? 0.0f : z > 1.0f ? 1.0f : z;
    if (rect_count == 0 || rects == NULL) {
        if (colour && depth && dev->vp.x == 0 && dev->vp.y == 0 && dev->vp.width >= dev->cfg.width &&
            dev->vp.height >= dev->cfg.height) {
            // (the colour the next frame's EFB is cleared with, free at the frame's start)
            dev->clear_rgba = rgba;
        }
        clear_rect(dev, colour, depth, rgba, z, 0, 0, (int)dev->cfg.width, (int)dev->cfg.height);
    } else {
        for (i = 0; i < rect_count; i++) {
            clear_rect(dev, colour, depth, rgba, z, rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
        }
    }
    dev->gx_dirty = true;
}

// GX's RGBA8 tiles (4x4 texels, 32 bytes of A, R then 32 of G, B) of a picture `w` wide: texel (x, y)
void d3d8_tile_texel(const uint8_t *tiles, uint32_t w, uint32_t x, uint32_t y, uint8_t *rgba) {
    uint32_t tiles_x = (w + 3u) / 4u;
    const uint8_t *t = tiles + ((size_t)(y / 4u) * tiles_x + x / 4u) * 64u;
    uint32_t i = (y % 4u) * 4u + x % 4u;

    rgba[3] = t[2u * i];
    rgba[0] = t[2u * i + 1u];
    rgba[1] = t[32u + 2u * i];
    rgba[2] = t[32u + 2u * i + 1u];
}

void d3d8_shot_rows(const WlD3d8Device *dev, void *const *bands, uint32_t band_rows, uint32_t fb_width,
                    uint32_t efb_height, uint32_t y0, uint32_t rows, bool alpha, uint8_t *rgba) {
    uint32_t w = dev->cfg.width, x, y;

    for (y = y0; y < y0 + rows; y++) {
        const uint8_t *band = y < efb_height ? (const uint8_t *)bands[y / band_rows] : NULL;
        uint8_t *o = rgba + (size_t)(y - y0) * w * 4u;

        for (x = 0; x < w; x++, o += 4) {
            uint32_t ex = (uint32_t)d3d8_efb_x(dev, (int)x);

            if (band != NULL && ex < fb_width) {
                d3d8_tile_texel(band, fb_width, ex, y % band_rows, o);
            } else {
                o[0] = o[1] = o[2] = 0u;
                o[3] = 0xFFu;
            }
            if (!alpha) {
                o[3] = 0xFFu;
            }
        }
    }
}

#if defined(__wii__)
// (xi, 2026-11-23) the shot's bands given back (asked for again at the next present that keeps a picture). A request
// not yet taken is withdrawn and GX waited for, past any copy into them; if that wait fails they are kept: memory GX
// may still write is never freed
static void shot_bands_free(WlD3d8Device *dev) {
    uint32_t i;

    if (dev->shot_bands == 0u) {
        return;
    }
    if (dev->shot_pending) {
        wl_gx_shot_request_bands(NULL, 0u, 0u, 0u);
        if (!d3d8_sync(dev, WL_D3D8_WAIT_SHOT)) {
            return;
        }
        dev->shot_pending = false;
    }
    for (i = 0; i < dev->shot_bands; i++) {
        free(dev->shot_band[i]);
        dev->shot_band[i] = NULL;
    }
    dev->shot_bands = 0u;
    dev->shot_ready = false;
}

// (xi, 2026-11-23) the picture this present finishes asked for as bands of D3D8_SHOT_BAND_ROWS rows (made now if
// there are none): about 40 KB each rather than one block of the whole picture's 1.2 MB, nor a second, untiled copy of
// it. A band not had: those had given back, the shot not asked (wl_d3d8_read_frame_rows answers WL_ERR_NOMEM), logged
// once
static void shot_bands_request(WlD3d8Device *dev) {
    WlVideoInfo info;
    uint32_t n, i;

    wl_platform_video_info(&info);
    n = (info.efb_height + D3D8_SHOT_BAND_ROWS - 1u) / D3D8_SHOT_BAND_ROWS;
    if (n == 0u || n > D3D8_SHOT_BANDS_MAX) {
        return;
    }
    if (dev->shot_bands == 0u) {
        for (i = 0; i < n; i++) {
            uint32_t left = info.efb_height - i * D3D8_SHOT_BAND_ROWS;
            uint32_t rows = left < D3D8_SHOT_BAND_ROWS ? left : D3D8_SHOT_BAND_ROWS;
            size_t bytes = (wl_gx_tex_bytes(WL_GX_TEX_RGBA8, info.fb_width, rows) + 31u) & ~(size_t)31u;

            dev->shot_band[i] = aligned_alloc(32, bytes);
            if (dev->shot_band[i] == NULL) {
                if (!dev->shot_nomem_logged) {
                    dev->shot_nomem_logged = true;
                    WL_LOG_W(D3D8_TAG, "shot: no room for its band %u of %u (%u bytes): no picture kept (logged once)",
                             (unsigned)i + 1u, (unsigned)n, (unsigned)bytes);
                }
                while (i-- > 0u) {
                    free(dev->shot_band[i]);
                    dev->shot_band[i] = NULL;
                }
                dev->shot_nomem = true;
                return;
            }
        }
        dev->shot_bands = n;
    }
    dev->shot_nomem = false;
    dev->shot_ready = false;
    wl_gx_shot_request_bands(dev->shot_band, n, D3D8_SHOT_BAND_ROWS, WL_GX_SHOT_NEXT);
    dev->shot_pending = true;
}
#endif

static void keep_picture(WlD3d8Device *dev) {
    uint32_t w = dev->cfg.width, h = dev->cfg.height, x, y;
    bool alpha = d3d8_format_alpha(dev->cfg.back_format);

#if defined(__wii__)
    if (!g_shot_old) {
        shot_bands_request(dev);
        (void)w, (void)h, (void)x, (void)y, (void)alpha;
        return;
    }
#endif
    if (dev->frame_rgba == NULL) {
        dev->frame_rgba = malloc((size_t)w * h * 4u);
        if (dev->frame_rgba == NULL) {
            return;
        }
    }
#if defined(__wii__)
    {
        WlVideoInfo info;
        size_t bytes;

        wl_platform_video_info(&info);
        bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, info.fb_width, info.efb_height);
        if (dev->shot == NULL) {
            dev->shot = aligned_alloc(32, (bytes + 31u) & ~(size_t)31u);
            if (dev->shot == NULL) {
                return;
            }
        }
        wl_gx_shot_request(dev->shot);
        dev->shot_pending = true;
    }
    (void)x, (void)y, (void)alpha;
#else
    wl_gx_peek_alpha(alpha ? WL_GX_PEEK_ALPHA_EFB : WL_GX_PEEK_ALPHA_FF);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t p = wl_gx_peek_rgba(d3d8_efb_x(dev, (int)x), (int)y);
            uint8_t *o = dev->frame_rgba + ((size_t)y * w + x) * 4u;

            o[0] = (uint8_t)(p >> 24);
            o[1] = (uint8_t)(p >> 16);
            o[2] = (uint8_t)(p >> 8);
            o[3] = alpha ? (uint8_t)p : 0xFFu;
        }
    }
    dev->frame_kept = true;
#endif
}

void wl_d3d8_present(WlD3d8Device *dev) {
    if (dev == NULL) {
        return;
    }
    D3D8_PKT_GUARD(dev);
    d3d8_batch_change(dev, true);
    d3d8_frame_open(dev);
    d3d8_target_present(dev);
    if (dev->keep_frames) {
        keep_picture(dev);
    }
    if (__builtin_expect(d3d8_dyn_dlog_on(), 0)) {
        d3d8_dyn_dlog_end(dev); // (dynclass: the logged frame's lines)
    }
    if (__builtin_expect(d3d8_dyn_log_on() || d3d8_dyn_arms_on(), 0)) {
        // (dynarms, device.h: the frame's last records of the log, and every 30 presents the arm of the GX frame)
        d3d8_dyn_log_end(dev);
        if (d3d8_dyn_arms_on() && dev->frame % 30u == 0u) {
            WL_LOG_I(D3D8_TAG, "dynarms: frame %u, GX frame %u, arm %u", (unsigned)dev->frame,
                     (unsigned)wl_gx_frame_index(), wl_d3d8_dyn_arm());
        }
    }
    {
        // (the frame's end: without the overlap GX waited for to finish it, with it the frame before, so that the
        // next frame's processor work runs while GX draws this one (GX.pdf 13.7.2 p148); a free XFB either way. Set at
        // each present, a store: xbox/gpu's model, made or destroyed in between, sets it too)
        uint64_t t0 = wl_platform_time_us();

        wl_gx_set_frame_overlap(!g_overlap_old);
        (void)wl_gx_end_frame();
        wl_d3d8_wait_note(dev, WL_D3D8_WAIT_END_FRAME, t0);
    }
    dev->frame_open = false;
    (void)d3d8_retired_release(dev, false); // (the pieces GX is past back to the arena: memory.c)
    d3d8_scratch_trim(dev); // (a big draw's scratch back to the textures: memory.c)
    d3d8_textures_cache_size(dev); // (xi texfirst S3: a size the switch texcache changed, the frame sent)
    d3d8_textures_compact(dev); // (the PS2's compaction, under its free-space rules: texture.c)
    d3d8_textures_reserve(dev); // (xi texfirst S7a: room for the next frame's makes, from textures this one did not draw)
    d3d8_textures_overflow_trim(dev); // (xi crowdtex: the overflow's textures the last two frames did not draw)
    dev->frame++;
    dev->stats.frames++;
    dev->stats.draws = 0;
    dev->stats.vertices = 0;
    if (dev->frame % 300u == 0u) {
        // (every 300 presents: what the textures and the arena did, for a run on the console or in an emulator
        // that ends before the device is destroyed)
        WlD3d8MemoryStats ms;
        const WlD3d8DrawStats *d = &dev->dstats;

        wl_d3d8_memory_stats(dev, &ms);
        WL_LOG_I(D3D8_TAG,
                 "frame %u: textures %u made, %u made again (%u within a frame), %u checked (%u KB), %u answered by "
                 "the watch, %u given back (%u the frame had drawn); arena %u KB used, largest free %u KB, %u asks "
                 "found no room; copies made again moved off an old copy's address %u, kept there %u; a copy found by "
                 "another header %u; entries reused %u, given back for the reserve %u",
                 (unsigned)dev->frame, (unsigned)d->textures_made, (unsigned)d->textures_remade,
                 (unsigned)d->textures_remade_in_frame, (unsigned)d->textures_checked, (unsigned)d->textures_checked_kb,
                 (unsigned)d->textures_watched, (unsigned)d->textures_evicted, (unsigned)ms.evicted_live,
                 (unsigned)(ms.used >> 10), (unsigned)(ms.largest_free >> 10), (unsigned)ms.failed,
                 (unsigned)ms.readdressed, (unsigned)ms.readdress_kept, (unsigned)d->textures_shared,
                 (unsigned)d->textures_slot_reused, (unsigned)d->textures_reserved);
        d3d8_state_log(dev);
        waits_log(dev);
    }
}

void wl_d3d8_trace(WlD3d8Device *dev, uint32_t frame, uint32_t draws) {
    if (dev != NULL) {
        dev->trace_frame = frame;
        dev->trace_draws = draws;
    }
}

void wl_d3d8_trace_skip(WlD3d8Device *dev, uint32_t first, uint32_t last) {
    if (dev != NULL) {
        dev->skip_first = first;
        dev->skip_last = last;
    }
}

void wl_d3d8_keep_frames(WlD3d8Device *dev, bool on) {
    if (dev != NULL) {
        dev->keep_frames = on;
#if defined(__wii__)
        if (!on) {
            shot_bands_free(dev); // (a shot not read: its bands given back)
        }
#endif
    }
}

WlResult wl_d3d8_read_frame(WlD3d8Device *dev, uint8_t *rgba, uint32_t w, uint32_t h) {
    return wl_d3d8_read_frame_rows(dev, rgba, w, h, 0u, h);
}

WlResult wl_d3d8_read_frame_rows(WlD3d8Device *dev, uint8_t *rgba, uint32_t w, uint32_t h, uint32_t y0, uint32_t rows) {
    if (dev == NULL || rgba == NULL || w != dev->cfg.width || h != dev->cfg.height || rows == 0u || y0 >= h ||
        rows > h - y0) {
        return WL_ERR_ARG;
    }
    d3d8_batch_change(dev, true);
#if defined(__wii__)
    if (dev->shot_bands != 0u) {
        // (xi, 2026-11-23: the shot in bands) these rows untiled straight into the caller's
        WlVideoInfo info;

        if (dev->shot_pending) {
            (void)d3d8_sync(dev, WL_D3D8_WAIT_SHOT);
            if (!wl_gx_shot_done()) {
                return WL_ERR_STATE;
            }
            dev->shot_pending = false;
            dev->shot_ready = true;
        }
        if (!dev->shot_ready) {
            return WL_ERR_STATE;
        }
        wl_platform_video_info(&info);
        d3d8_shot_rows(dev, dev->shot_band, D3D8_SHOT_BAND_ROWS, info.fb_width, info.efb_height, y0, rows,
                       d3d8_format_alpha(dev->cfg.back_format), rgba);
        if (y0 + rows >= h) {
            shot_bands_free(dev); // (the last rows read: the bands given back)
        }
        return WL_OK;
    }
    if (dev->shot_nomem) {
        return WL_ERR_NOMEM;
    }
    if (dev->shot_pending) {
        WlVideoInfo info;
        uint32_t x, y;
        bool alpha = d3d8_format_alpha(dev->cfg.back_format);

        (void)d3d8_sync(dev, WL_D3D8_WAIT_SHOT);
        if (!wl_gx_shot_done() || dev->frame_rgba == NULL) {
            return WL_ERR_STATE;
        }
        wl_platform_video_info(&info);
        // (the shot is the EFB's columns: a picture drawn narrow is read back from its own)
        for (y = 0; y < h && y < info.efb_height; y++) {
            for (x = 0; x < w; x++) {
                uint32_t ex = (uint32_t)d3d8_efb_x(dev, (int)x);
                uint8_t *o = dev->frame_rgba + ((size_t)y * w + x) * 4u;

                if (ex < info.fb_width) {
                    d3d8_tile_texel(dev->shot, info.fb_width, ex, y, o);
                }
                if (!alpha) {
                    o[3] = 0xFFu;
                }
            }
        }
        dev->shot_pending = false;
        dev->frame_kept = true;
    }
#endif
    if (!dev->frame_kept) {
        dev->keep_frames = true;
        return WL_ERR_STATE;
    }
    memcpy(rgba, dev->frame_rgba + (size_t)y0 * w * 4u, (size_t)rows * w * 4u);
    return WL_OK;
}

void wl_d3d8_stats(const WlD3d8Device *dev, WlD3d8Stats *out) {
    if (dev != NULL && out != NULL) {
        *out = dev->stats;
        d3d8_batch_stats(dev, out); // (immediate mode's pending draws counted: batch.c)
    }
}

void wl_d3d8_draw_stats(const WlD3d8Device *dev, WlD3d8DrawStats *out) {
    if (dev != NULL && out != NULL) {
        *out = dev->dstats;
    }
}

// ---- game-ngb3 (wave fps12): a push buffer's indices (the glue's RunPushBuffer, guest_dev.c) ----
void wl_d3d8_draw_index_list(WlD3d8Device *dev, uint32_t prim, uint32_t count, const uint32_t *indices) {
    D3d8DrawSource src = {0};
    uint32_t i;

    if (dev == NULL || count == 0 || indices == NULL) {
        return;
    }
    dev->order = d3d8_grow(dev, dev->order, &dev->order_cap, count, sizeof *dev->order, false);
    if (dev->order == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, count);
        return;
    }
    for (i = 0; i < count; i++) {
        dev->order[i] = indices[i] + dev->base_vertex;
    }
    d3d8_draw(dev, prim, count, dev->order, 0, &src);
}
