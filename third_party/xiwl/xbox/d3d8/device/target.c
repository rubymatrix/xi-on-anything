// SPDX-License-Identifier: MIT
// xbox/d3d8/device: render targets (target.h). SetRenderTarget names a surface; the device keeps it as the
// surface drawn into (its size in cfg.width and cfg.height while it is, the back buffer's kept aside, no narrow
// picture) and, at the next draw or clear, has GX's EFB change owner (wl_gx_target_use: the back buffer parked,
// the target drawn at the EFB's origin). The copy a target leaves when the EFB changes owner again is its
// picture: a texture of the device's own, found by the guest address of its first texel before the texture
// cache is looked in. The depth surface: none turns the depth test off (Direct3D's draws with no Z buffer);
// any other is GX's one depth buffer, whose back-buffer part gx_target parks and puts back.
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "wl/codec/gx_tex.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/target.h"

static const char *const g_dif_names[D3D8_DIF_COUNT] = {
    "a cube map sampled as its sphere map", "a volume drawn as one slice (the draw's mean r)",
    "the stencil given by depth layers", "a stencil test drawn as if it passed",
    "a target with alpha drawn in an EFB without alpha", "a target larger than the back buffer: drawn, not copied",
    "a present while a target is set: back to the back buffer", "a target sampled while drawn into: its last picture",
    "lighting GX's lights cannot give: the processor's", "two-sided lighting: the front material alone",
    "D3DTSS_TCI_SPHERE: OpenGL's sphere map in Direct3D's camera space",
    "the back buffer sampled with no picture parked: its guest memory",
    "a stencil count's test (a shadow volume's) not drawn: no plane to count in",
};

void d3d8_differs(WlD3d8Device *dev, D3d8Differs what, uint32_t value) {
    if ((unsigned)what < 32u && (dev->x.differs_logged & (1u << what)) == 0) {
        dev->x.differs_logged |= 1u << what;
        WL_LOG_I(D3D8_TAG, "drawn otherwise: %s (0x%X); logged once", g_dif_names[what], (unsigned)value);
    }
}

// ---- a surface's shape ------------------------------------------------------------------------------

// The colour formats a target is drawn in (XDK 3911 D3D8Types.h D3DFMT_*: the format field), its texel bytes;
// 0 for one that is not
static uint32_t target_bpp(uint32_t f, bool *linear, bool *rgb565) {
    *rgb565 = f == 0x05u || f == 0x11u;
    *linear = f >= 0x10u;
    switch (f) {
    case 0x06: case 0x07: case 0x12: case 0x1E: return 4; // A8R8G8B8, X8R8G8B8
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x1C: case 0x1D: return 2;
    default: return 0;
    }
}

static bool shape(const WlD3d8Image *im, uint32_t *w, uint32_t *h, uint32_t *pitch, uint32_t *bpp, bool *linear,
                  bool *rgb565) {
    *bpp = target_bpp((im->format >> 8) & 0xFFu, linear, rgb565);
    if (*bpp == 0) {
        return false;
    }
    if (*linear) {
        *w = (im->size & 0xFFFu) + 1u;
        *h = ((im->size >> 12) & 0xFFFu) + 1u;
        *pitch = ((im->size >> 24) + 1u) * 64u;
        if (*pitch < *w * *bpp) {
            return false;
        }
    } else {
        *w = 1u << ((im->format >> 20) & 0xFu);
        *h = 1u << ((im->format >> 24) & 0xFu);
        *pitch = *w * *bpp;
    }
    return *w <= 1024u && *h <= 1024u;
}

// ---- the targets kept -------------------------------------------------------------------------------

// (psh3) a target address's bit in WlD3d8Device.target_bits: its 4 KB page and the next bits folded into 32
static uint32_t target_bit(uint32_t va) {
    return 1u << ((va >> 12 ^ va >> 17 ^ va >> 22) & 31u);
}

static void target_va_set(WlD3d8Device *dev, unsigned i, uint32_t va) {
    unsigned k;

    dev->target_va[i] = va;
    dev->target_bits = 0;
    for (k = 0; k < D3D8_TARGETS; k++) {
        dev->target_bits |= dev->target_va[k] != 0 ? target_bit(dev->target_va[k]) : 0u;
    }
}

static void target_free(WlD3d8Device *dev, D3d8Target *t) {
    d3d8_mem_retire(dev, t->memory, D3D8_USED_NOW); // (GX may still copy into it or read it: memory.c)
    free(t->tex);
    memset(t, 0, sizeof *t);
    target_va_set(dev, (unsigned)(t - dev->x.targets), 0);
}

void d3d8_ext_destroy(WlD3d8Device *dev) {
    unsigned i;

    for (i = 0; i < D3D8_TARGETS; i++) {
        target_free(dev, &dev->x.targets[i]);
    }
    free(dev->x.back_tex);
    dev->x.back_tex = NULL;
}

// the target of a colour surface, made if new (an old one with another shape made again): its number (1..), 0
// for one that cannot be drawn into
// game-mc3c: a target larger than the back buffer (Midnight Club 3's menus: drawn into a 512 by 512 target, then
// shown on a building's face) is drawn and resolved within the EFB's room of 640 by 528 (wl_gx_target_set_efb_targets)
// when it fits; it was drawn and not copied out, its texture the guest's memory (white). The switch d3d8efbtargetold
// (wl_d3d8_set_efbtarget_old): not copied out, as before.
static bool g_efbtarget_old;

// targets16 (game-burnout3e): the slots a new target may take (D3D8_TARGETS); eight with the switch, as before. The
// 5849 XDK's SetRenderTarget takes any surface: Burnout 3's race draws into twelve targets a frame (a cube map's six
// faces, two more, its 640x480 scene and a chain of three blurs), and with eight slots each new one took the slot of
// one drawn earlier in the same frame (the scene's picture made again in memory another target had used, the faces gone
// before the car's reflection sampled them), a wait for GX at each.
static uint32_t g_target_slots = D3D8_TARGETS;

void wl_d3d8_set_targets16_old(bool on) {
    g_target_slots = on ? 8u : D3D8_TARGETS;
}

void wl_d3d8_set_efbtarget_old(bool on) {
    g_efbtarget_old = on;
}

static void resolved(WlD3d8Device *dev, const WlGxTarget *r);
static void resolved_side(WlD3d8Device *dev, const WlGxTarget *r);

static int target_of(WlD3d8Device *dev, const WlD3d8Image *im) {
    D3d8Ext *x = &dev->x;
    uint32_t w, h, pitch, bpp, i;
    bool linear, rgb565;
    D3d8Target *t = NULL;
    size_t bytes;

    if (!shape(im, &w, &h, &pitch, &bpp, &linear, &rgb565)) {
        d3d8_unsupported(dev, D3D8_UNS_RENDER_TARGET, im->format);
        return 0;
    }
    for (i = 0; i < D3D8_TARGETS; i++) {
        if (x->targets[i].data_va == im->data_va) {
            t = &x->targets[i];
            break;
        }
    }
    if (t != NULL && t->format == im->format && t->size == im->size) {
        t->key = im->key;
        t->used_frame = dev->frame;
        return (int)(t - x->targets) + 1;
    }
    if (t == NULL) {
        // (an empty one, else the one drawn longest ago that is not GX's owner; of the first eight with targets16old)
        int pick = -1;

        for (i = 0; i < g_target_slots; i++) {
            const D3d8Target *c = &x->targets[i];

            if (c->data_va == 0) {
                pick = (int)i;
                break;
            }
            // (xi shadow: nor the one beside it, gx_target's side target)
            if ((int)i + 1 != x->owner && !wl_gx_target_held(c) &&
                (pick < 0 || c->used_frame < x->targets[pick].used_frame)) {
                pick = (int)i;
            }
        }
        if (pick < 0) {
            return 0;
        }
        t = &x->targets[pick];
    }
    if (t->data_va != 0) {
        if (!d3d8_retiring(dev)) {
            (void)d3d8_sync(dev, WL_D3D8_WAIT_TARGET); // (the way before the retire: the GPU done with its copy before it goes)
        }
        if ((int)(t - x->targets) + 1 == x->owner || wl_gx_target_held(t)) {
            // (the owner changes shape: GX's owner is the back buffer before it is made again; xi shadow: so for the
            // target beside it, the other one's picture kept as it is resolved)
            const WlGxTarget *r = wl_gx_target_use(NULL);

            if (r != NULL && r->user != (uintptr_t)(t - x->targets) + 1u) {
                resolved(dev, r);
            }
            r = wl_gx_target_side_resolved();
            if (r != NULL && r->user != (uintptr_t)(t - x->targets) + 1u) {
                resolved_side(dev, r);
            }
            x->owner = 0;
            dev->efb_ox = 0;
        }
    }
    target_free(dev, t);
    t->key = im->key;
    t->data_va = im->data_va;
    target_va_set(dev, (unsigned)(t - x->targets), im->data_va);
    t->format = im->format;
    t->size = im->size;
    t->data_bytes = pitch * h;
    t->width = (uint16_t)w;
    t->height = (uint16_t)h;
    t->linear = linear;
    t->rgb565 = rgb565;
    t->used_frame = dev->frame;
    t->gx.id = t;
    // (xi wide) an anamorphic device: a target wider than the back buffer's EFB columns squeezed as the back buffer is
    uint32_t bw = dev->anamorphic ? dev->cfg.anamorphic_w : x->back_w;
    if (dev->anamorphic && w > bw && x->back_w > bw) {
        uint32_t sq = (uint32_t)(((uint64_t)w * bw + x->back_w / 2u) / x->back_w);
        t->sq_w = (uint16_t)(sq < 4u ? 4u : sq);
        WL_LOG_I(D3D8_TAG, "16:9: a target of %ux%u drawn squeezed into %u columns, as the back buffer", (unsigned)w,
                 (unsigned)h, (unsigned)t->sq_w);
    }
    t->gx.width = (uint16_t)(((t->sq_w != 0u ? t->sq_w : w) + 3u) & ~3u);
    t->gx.height = (uint16_t)((h + 3u) & ~3u);
    t->gx.format = (uint8_t)(rgb565 ? WL_GX_TEX_RGB565 : WL_GX_TEX_RGBA8);
    t->gx.user = (uintptr_t)(t - x->targets) + 1u;
    bytes = wl_gx_target_bytes(&t->gx);
    if ((t->gx.width > bw || t->gx.height > x->back_h) && !g_efbtarget_old) {
        // (game-mc3c: a target larger than the back buffer drawn within the EFB's own room, 640 by 528)
        wl_gx_target_set_efb_targets(true);
    }
    uint32_t room_w = bw, room_h = x->back_h;
    if (!g_efbtarget_old) {
        wl_gx_target_room(&room_w, &room_h);
        room_w = room_w > bw ? room_w : bw;
        room_h = room_h > x->back_h ? room_h : x->back_h;
    }
    if (t->gx.width <= room_w && t->gx.height <= room_h && bytes != 0) {
        t->memory = d3d8_mem_get(dev, bytes, false);
        d3d8_mem_set_owner(dev, t->memory, WL_D3D8_OWNER_TARGET); // (xi texfirst S0: the census's owners)
        t->taken_frame = dev->frame; // (xi targets P0: the log's take, at its first)
        t->tex = calloc(1, sizeof *t->tex);
        t->gx.memory = t->memory;
        if (t->memory == NULL || t->tex == NULL || !wl_gx_target_resolvable(&t->gx, room_w, room_h)) {
            d3d8_mem_put(dev, t->memory);
            free(t->tex);
            t->memory = NULL;
            t->tex = NULL;
            t->gx.memory = NULL;
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, (uint32_t)bytes);
        }
        t->taken = t->memory != NULL; // (xi targets P0: a take that failed, or was given back, reads as none)
    } else {
        // (a target larger than the back buffer: drawn within the EFB, not copied out; its texture the guest's)
        d3d8_differs(dev, D3D8_DIF_TARGET_SIZE, w << 16 | h);
    }
    if ((im->format >> 8 & 0xFFu) != 0x07u && (im->format >> 8 & 0xFFu) != 0x1Eu && !rgb565 &&
        !d3d8_format_alpha(dev->cfg.back_format)) {
        d3d8_differs(dev, D3D8_DIF_TARGET_ALPHA, im->format);
    }
    return (int)(t - x->targets) + 1;
}

// the picture a resolve left in a target's memory, as a texture
static void resolved(WlD3d8Device *dev, const WlGxTarget *r) {
    D3d8Target *t;
    D3d8Texture *tex;
    WlGxTexDesc desc;

    if (r == NULL || r->user == 0 || r->user > D3D8_TARGETS) {
        return;
    }
    t = &dev->x.targets[r->user - 1u];
    t->n_resolves++; // (xi targets P0)
    t->n_resolve_bytes += wl_gx_target_bytes(r);
    if (t->memory == NULL || t->tex == NULL) {
        return;
    }
    t->resolved = true;
    // resident: its memory now the GPU's (a block new to GX was invalidated at this, its first resolve), so its next
    // resolves need no invalidate of the whole destination (the processor never stores into a target's memory; it
    // reads it only in read_back_one, which invalidates first): that invalidate was 6.5% of a frame's time on the
    // console in xi-on-anything's zone (2026-11-21), up to 1.2 MB a resolve. target_free's memset clears it.
    t->gx.resident = true;
    t->guest_stale = true;
    t->efb_kept = true; // (targetreload: its picture in the EFB still, nothing drawn over it yet)
    t->efb_frame = dev->frame;
    t->over_w = t->over_h = 0;
    tex = t->tex;
    if (tex->valid) {
        return;
    }
    memset(tex, 0, sizeof *tex);
    tex->key = t->key;
    tex->data_va = t->data_va;
    tex->format = t->format;
    tex->size = t->size;
    tex->width = t->width;
    tex->height = t->height;
    tex->levels = 1;
    tex->gx_format = t->gx.format;
    tex->image = t->memory;
    tex->linear = t->linear;
    tex->pow2 = (t->width & (t->width - 1u)) == 0 && (t->height & (t->height - 1u)) == 0;
    tex->contents = D3D8_CONTENTS_ALL;
    tex->x.target = true;
    memset(&desc, 0, sizeof desc);
    desc.image = t->memory;
    desc.width = t->sq_w != 0u ? t->sq_w : t->width; // (xi wide: a squeezed target's picture; its coordinates the same fractions)
    desc.height = t->height;
    desc.format = t->gx.format;
    desc.mips = 1;
    tex->valid = wl_gx_tex_init_ex(&tex->obj, &desc) == WL_OK;
    if (!tex->valid) {
        d3d8_unsupported(dev, D3D8_UNS_RENDER_TARGET, t->format);
    }
}

// ---- the surface drawn into --------------------------------------------------------------------------

// the device's surface: the back buffer (0) or a target (1..), its size, picture and depth
static void surface(WlD3d8Device *dev, int which, bool depth) {
    D3d8Ext *x = &dev->x;

    x->current = which;
    if (which == 0) {
        dev->cfg.width = x->back_w;
        dev->cfg.height = x->back_h;
        dev->narrow = x->back_narrow;
        dev->narrow_x = x->back_narrow_x;
        dev->narrow_w = x->back_narrow_w;
    } else {
        const D3d8Target *t = &x->targets[which - 1];

        dev->cfg.width = t->width;
        dev->cfg.height = t->height;
        dev->narrow = t->sq_w != 0u; // (xi wide: a squeezed target drawn into its own columns)
        if (dev->narrow) {
            dev->narrow_x = 0u;
            dev->narrow_w = t->sq_w;
        }
    }
    // (no depth surface: Direct3D draws with no Z buffer)
    dev->has_depth = x->back_has_depth && depth;
    dev->gx_dirty = true;
}

void d3d8_target_set(WlD3d8Device *dev, const WlD3d8Image *color, const WlD3d8Image *depth) {
    D3d8Ext *x = &dev->x;
    WlD3d8Viewport vp;
    int want = 0;

    if (!x->saved) {
        x->back_w = dev->cfg.width;
        x->back_h = dev->cfg.height;
        x->back_narrow = dev->narrow;
        x->back_narrow_x = dev->narrow_x;
        x->back_narrow_w = dev->narrow_w;
        x->back_has_depth = dev->has_depth;
        x->saved = true;
    }
    if (color != NULL && color->data_va != 0) {
        want = target_of(dev, color);
    }
    surface(dev, want, depth != NULL && depth->data_va != 0);
    // (Direct3D 8: the viewport becomes all of the new target)
    memset(&vp, 0, sizeof vp);
    vp.width = dev->cfg.width;
    vp.height = dev->cfg.height;
    vp.max_z = 1.0f;
    wl_d3d8_set_viewport(dev, &vp);
}

// targetreload (game-burnout3f): a render target is a surface that keeps what was drawn into it (XDK 5849: a
// SetRenderTarget names the surface's memory, and the NV2A draws over what that memory holds; nothing clears it), but
// here its picture is in the EFB only while it has the EFB: a target that takes the EFB again in the frame, after
// other surfaces drew over part of it (each from the EFB's origin), found their pixels there, and its next resolve
// copied them into its picture. Burnout 3's race draws its scene into a 640x480 target, then a chain of blurs into
// 320x240 and 160x120 targets, then the sun's lens flare into the scene target again: the scene's top left quarter
// became the blur's dark picture, drawn into the back buffer as a black rectangle where the sky was. Now each target
// with a picture in the EFB counts the part the owners since have drawn over, and taking the EFB again in the same
// frame has that part drawn back from its memory (wl_gx_target_reload; RGBA8 targets: an RGB565 one as before), unless
// what takes it is a clear of all its colour. The switch d3d8targetreloadold (wl_d3d8_set_targetreload_old): nothing
// drawn back, as before.
static bool g_targetreload_old;

void wl_d3d8_set_targetreload_old(bool on) {
    g_targetreload_old = on;
}

// the EFB taken by the surface `now` (a target, or NULL: the back buffer). xi shadow: `side`, it is drawn beside the
// owner (gx_target's side target), from its column dev->efb_ox; `fresh`, its picture was not there before (a side
// target placed now, or one taken from the side to the EFB's origin)
static void efb_taken(WlD3d8Device *dev, D3d8Target *now, bool whole_colour, bool side, bool fresh) {
    D3d8Ext *x = &dev->x;
    uint32_t w = now != NULL ? now->gx.width : dev->anamorphic ? dev->cfg.anamorphic_w : x->back_w;
    uint32_t h = now != NULL ? now->gx.height : x->back_h, i;

    if (side) {
        // (the side's columns: over only the pictures kept that reach them)
        w += dev->efb_ox;
    }
    w = w < 0xFFFFu ? w : 0xFFFFu;
    h = h < 0xFFFFu ? h : 0xFFFFu;
    for (i = 0; i < D3D8_TARGETS; i++) {
        D3d8Target *k = &x->targets[i];

        if (k != now && k->efb_kept && (!side || k->gx.width > dev->efb_ox)) {
            k->over_w = (uint16_t)(k->over_w > w ? k->over_w : w);
            k->over_h = (uint16_t)(k->over_h > h ? k->over_h : h);
        }
    }
    if (now != NULL && fresh) {
        // (its picture is not in the EFB where it is drawn now: all of it drawn back, as resolved this frame)
        if (now->efb_frame == dev->frame && now->resolved && !whole_colour &&
            wl_gx_target_reload(now->gx.width, now->gx.height)) {
            now->n_reloads++;
        }
    } else if (now != NULL && !side && now->efb_kept && now->efb_frame == dev->frame && now->resolved &&
               !whole_colour && now->over_w != 0 && now->over_h != 0 && wl_gx_target_reload(now->over_w, now->over_h)) {
        now->n_reloads++; // (xi targets P0)
    }
    if (now != NULL) {
        now->efb_kept = false; // (its picture is the EFB's own again until its next resolve)
    }
}

// xi shadow (2026-11-23): side targets (device.h wl_d3d8_set_side_targets, gx_target.h wl_gx_target_set_side)
static bool g_side_on;

void wl_d3d8_set_side_targets(bool on) {
    if (on != g_side_on) {
        WL_LOG_I(D3D8_TAG, "render targets %s", on ? "beside the owner when they fit (side targets)"
                                                   : "at the EFB's origin, as before (side targets off)");
    }
    g_side_on = on;
    wl_gx_target_set_side(on);
}

// A resolve copied from beside the owner (gx_target's side target's column, not the EFB's origin) kept as its picture:
// resolved() books it at the origin with nothing drawn over it, but at the origin are the owner's pixels, so all of it
// counts as drawn over. A later taking of the origin that is not fresh (the side another target's by then, or the
// owner reshaped) draws all of it back, not nothing (xi shadow review, 2026-11-23: 122,066 pixels on gxsoft)
static void resolved_side(WlD3d8Device *dev, const WlGxTarget *r) {
    resolved(dev, r);
    if (r != NULL && r->user != 0 && r->user <= D3D8_TARGETS) {
        D3d8Target *t = &dev->x.targets[r->user - 1u];

        if (t->efb_kept) {
            t->over_w = t->gx.width;
            t->over_h = t->gx.height;
        }
    }
}

// the target's side resolve (gx_target's, after a call that may have made one) kept as its picture
static void side_resolved(WlD3d8Device *dev) {
    resolved_side(dev, wl_gx_target_side_resolved());
}

// a target held in the EFB (the owner, or the side target) copied out now, for a draw or a read of it
static void flushed(WlD3d8Device *dev, const D3d8Target *t) {
    bool side = wl_gx_target_is_side(t);
    const WlGxTarget *r = wl_gx_target_flush(t);

    if (side) {
        resolved_side(dev, r);
    } else {
        resolved(dev, r);
    }
}

// xi texfirst S1 (2026-11-23): the back buffer's park kept its depth too, 1.2 MB of the arena at 640 x 480 and a Z24X8
// copy and restore at each park, though a target drawn without depth (FFXI's menus) leaves the EFB's depth the back
// buffer's. With gx_target's lazy depth the depth is parked only when something is about to write depth into a target:
// a clear of its depth (gx_target's own wl_gx_target_clear) or a draw with the depth test and writes on and a depth
// surface (GX writes depth only with its test on: raster.c; stencil.c's draws never add writes), here before its
// state is sent. The switch d3d8lazydepthold (wl_d3d8_set_lazydepth_old, FFXI_GX_LAZYDEPTHOLD=1): parked at every park,
// as before.
static bool g_lazydepth_old;

void d3d8_target_lazy_depth(void) {
    wl_gx_target_set_lazy_depth(!g_lazydepth_old);
}

void wl_d3d8_set_lazydepth_old(bool on) {
    if (on != g_lazydepth_old) {
        WL_LOG_I(D3D8_TAG, "the back buffer's depth parked %s (d3d8lazydepthold %d)",
                 on ? "at every park, as before" : "only when a target writes depth", on ? 1 : 0);
    }
    g_lazydepth_old = on;
    d3d8_target_lazy_depth();
}

static bool take_efb(WlD3d8Device *dev, bool whole_colour, bool depth);

bool d3d8_target_draw(WlD3d8Device *dev) {
    // (xi shadow: a draw with a depth test or writes, or the stencil, into a target is not drawn beside the owner)
    bool depth = dev->has_depth && (dev->rs[WL_D3D8_RS_ZENABLE] != D3D8_ZB_FALSE || dev->rs[WL_D3D8_RS_STENCILENABLE] != 0);
    bool changed = take_efb(dev, false, depth);

    if (dev->x.current != 0) {
        D3d8Target *t = &dev->x.targets[dev->x.current - 1];

        t->n_draws++; // (xi targets P0)
        if (dev->has_depth && dev->rs[WL_D3D8_RS_ZENABLE] != D3D8_ZB_FALSE && dev->rs[WL_D3D8_RS_ZWRITEENABLE] != 0) {
            uint32_t pw, ph;

            if (wl_gx_target_parked_colour(&pw, &ph) != NULL) {
                t->n_zwrites++; // (xi targets P0: what lazy depth parks the depth for)
            }
            if (wl_gx_target_depth_write()) { // (S1: nothing when it is parked already, or there is no park, or lazy
                                              // depth is off)
                dev->gx_dirty = true; // (an EFB copy was sent: GX's state set again, as after a change of owner)
            }
        }
    }
    return changed;
}

bool d3d8_target_draw_clear(WlD3d8Device *dev, bool whole_colour, bool depth) {
    bool changed = take_efb(dev, whole_colour, depth);

    if (dev->x.current != 0) {
        dev->x.targets[dev->x.current - 1].n_clears++; // (xi targets P0)
    }
    return changed;
}

static bool take_efb(WlD3d8Device *dev, bool whole_colour, bool depth) {
    D3d8Ext *x = &dev->x;
    bool changed = false;
    D3d8Target *now = x->current != 0 ? &x->targets[x->current - 1] : NULL;
    // (xi shadow: a target beside the owner drawn with depth: to the EFB's origin, and kept from the side for good)
    bool evict = now != NULL && depth && wl_gx_target_is_side(now);

    if (x->owner != x->current || evict) {
        const D3d8Target *t = now;
        bool was_side = now != NULL && wl_gx_target_is_side(now), on_side;

        if (t != NULL && (t->reads_back || x->park_whole)) { // (game-mc3c: whole for a target that reads the picture)
            x->park_whole = t->reads_back;
            wl_gx_target_set_park_whole(t->reads_back);
        }
        if (evict && !now->no_side) {
            now->no_side = true;
            WL_LOG_I(D3D8_TAG, "a %ux%u target beside the owner drawn with depth (a test, writes or the stencil): at the "
                     "EFB's origin from now on; logged once a target", (unsigned)now->width, (unsigned)now->height);
        }
        resolved(dev, wl_gx_target_use_ex(t != NULL ? &t->gx : NULL, g_side_on && now != NULL && !now->no_side && !depth));
        side_resolved(dev);
        on_side = wl_gx_target_on_side();
        dev->efb_ox = wl_gx_target_origin();
        if (!g_targetreload_old) {
            // (fresh: placed beside the owner now, or taken from beside it to the EFB's origin)
            efb_taken(dev, now, whole_colour, on_side, on_side ? !was_side : was_side);
        }
        if (on_side && !was_side) {
            now->n_sides++;
        }
        x->owner = x->current;
        dev->gx_dirty = true;
        changed = true;
    }
    if (x->current == 0) {
        wl_gx_target_drawn();
    } else {
        x->targets[x->current - 1].used_frame = dev->frame;
    }
    return changed;
}

void d3d8_target_present(WlD3d8Device *dev) {
    D3d8Ext *x = &dev->x;

    if (x->current != 0) {
        d3d8_differs(dev, D3D8_DIF_TARGET_PRESENT, (uint32_t)x->current);
        surface(dev, 0, true);
    }
    if (x->owner != 0) {
        resolved(dev, wl_gx_target_use(NULL));
        side_resolved(dev); // (xi shadow: the target beside it too)
        x->owner = 0;
        dev->gx_dirty = true;
    }
    dev->efb_ox = 0;
}

// ---- the back buffer sampled ------------------------------------------------------------------------

void d3d8_target_back_buffer(WlD3d8Device *dev, const WlD3d8Image *back) {
    D3d8Ext *x = &dev->x;
    uint32_t w, h, pitch, bpp;
    bool linear, rgb565;

    x->back_data_va = 0;
    if (back != NULL && back->data_va != 0 && shape(back, &w, &h, &pitch, &bpp, &linear, &rgb565)) {
        x->back_data_va = back->data_va;
        x->back_bytes = pitch * h;
        x->back_tex_w = w;
        x->back_tex_h = h;
        x->back_linear = linear;
    }
}

// A texture over the back buffer's memory (the test title's screen effects: a blur of the picture drawn so far into a
// target, then back) reads what the NV2A has drawn there; here the EFB holds it, and while a target has the EFB
// its copy parked for the target (wl_gx_target_parked_colour, as xbox/gpu's nv2a_gx.c target_texture reads it):
// a texture of the guest surface's size and coordinates over the parked RGBA8 image (a picture drawn narrow is
// parked narrow, its columns alone: the coordinates are fractions of the surface's width either way). With
// nothing parked (the back buffer has the EFB, or nothing was drawn) the guest's memory is the texture, as before.
// game-mc3c: a target that reads the back buffer while it has the EFB (Midnight Club 3's glow: the picture so far
// drawn into a 256 by 256 target, then blurred) found the back buffer parked only where the target can draw over:
// the guest's memory was read instead (white). Such a target is marked, and the back buffer is parked whole when it
// takes the EFB (wl_gx_target_set_park_whole), as xbox/gpu's nv2a_gx.c does for its readers. The switch
// d3d8parkwholeold (wl_d3d8_set_parkwhole_old): parked in part, as before.
static bool g_parkwhole_old;

void wl_d3d8_set_parkwhole_old(bool on) {
    g_parkwhole_old = on;
}

static D3d8Texture *back_texture(WlD3d8Device *dev) {
    D3d8Ext *x = &dev->x;
    // (x->back_* are kept from the first SetRenderTarget, before which no target has the EFB)
    uint32_t w = 0, h = 0, whole_w = x->back_narrow ? x->back_narrow_w : x->back_w & ~3u;
    const void *parked = x->owner != 0 && x->saved ? wl_gx_target_parked_colour(&w, &h) : NULL;
    WlGxTargetStats st;
    D3d8Texture *tex;
    WlGxTexDesc desc;

    if (parked == NULL || w < whole_w || h < (x->back_h & ~3u)) {
        d3d8_differs(dev, D3D8_DIF_BACK_UNPARKED, x->back_data_va);
        if (parked != NULL && !g_parkwhole_old && !x->targets[x->owner - 1].reads_back) {
            // (game-mc3c: a target that reads the picture, parked in part for it: parked whole for it from its next
            // taking of the EFB on)
            x->targets[x->owner - 1].reads_back = true;
            WL_LOG_I(D3D8_TAG, "the back buffer read while a target of %ux%u has the EFB (%ux%u of it parked): parked "
                     "whole for it from now on", (unsigned)x->targets[x->owner - 1].width,
                     (unsigned)x->targets[x->owner - 1].height, (unsigned)w, (unsigned)h);
        }
        return NULL;
    }
    if (x->back_tex == NULL && (x->back_tex = calloc(1, sizeof *x->back_tex)) == NULL) {
        return NULL;
    }
    tex = x->back_tex;
    wl_gx_target_stats(&st, false);
    if (tex->valid && tex->image == parked && tex->x.slice_bytes == (w << 16 | h) && x->back_parks == st.parks) {
        return tex;
    }
    // (parked anew at each change of the EFB's owner: GX's texture cache may hold the last park)
    wl_gx_direct_texture_invalidate();
    x->back_parks = st.parks;
    memset(tex, 0, sizeof *tex);
    tex->data_va = x->back_data_va;
    tex->width = (uint16_t)x->back_tex_w;
    tex->height = (uint16_t)x->back_tex_h;
    tex->levels = 1;
    tex->gx_format = WL_GX_TEX_RGBA8;
    tex->image = (void *)(uintptr_t)parked;
    tex->linear = x->back_linear;
    tex->pow2 = false;
    tex->contents = D3D8_CONTENTS_ALL;
    tex->x.target = true;
    tex->x.slice_bytes = w << 16 | h; // (the parked size it was made for)
    memset(&desc, 0, sizeof desc);
    desc.image = tex->image;
    desc.width = (uint16_t)w;
    desc.height = (uint16_t)h;
    desc.format = WL_GX_TEX_RGBA8;
    desc.mips = 1;
    tex->valid = wl_gx_tex_init_ex(&tex->obj, &desc) == WL_OK;
    return tex->valid ? tex : NULL;
}

D3d8Texture *d3d8_target_texture(WlD3d8Device *dev, const WlD3d8Image *im) {
    unsigned i;

    if (dev->x.back_data_va != 0 && im->data_va == dev->x.back_data_va) {
        return back_texture(dev);
    }
    if (!dev->psh3_off && (dev->target_bits & target_bit(im->data_va)) == 0) {
        return NULL; // (psh3: no target at the image's address; the bits are made of every target's)
    }
    for (i = 0; i < D3D8_TARGETS; i++) {
        D3d8Target *t = &dev->x.targets[i];

        // (psh3: the targets' addresses side by side read first, a target's own record only where one is the image's)
        if (!dev->psh3_off && dev->target_va[i] != im->data_va) {
            continue;
        }
        if (t->data_va == im->data_va && t->data_va != 0 && wl_gx_target_held(t)) {
            // (xi shadow: a target beside the owner, or the owner under a side target's draws, drawn into since its
            // last copy: copied out now, for this draw)
            flushed(dev, t);
        }
        if (t->data_va == im->data_va && t->data_va != 0 && t->resolved && t->tex != NULL && t->tex->valid) {
            if ((int)i + 1 == dev->x.owner) {
                d3d8_differs(dev, D3D8_DIF_TARGET_FEEDBACK, t->data_va);
            }
            t->used_frame = dev->frame;
            t->n_samples++; // (xi targets P0)
            return t->tex;
        }
    }
    return NULL;
}

void d3d8_targets_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    unsigned i;

    for (i = 0; i < D3D8_TARGETS; i++) {
        D3d8Target *t = &dev->x.targets[i];

        if (t->data_va != 0 && va < t->data_va + t->data_bytes && t->data_va < va + bytes) {
            // (the guest wrote its memory: those bytes are the texture now, until it is drawn into again)
            t->resolved = false;
            t->guest_stale = false;
        }
    }
}

void d3d8_targets_forget(WlD3d8Device *dev, uint32_t key) {
    unsigned i;

    for (i = 0; i < D3D8_TARGETS; i++) {
        D3d8Target *t = &dev->x.targets[i];

        if (t->data_va != 0 && t->key == key && (int)i + 1 != dev->x.owner && (int)i + 1 != dev->x.current &&
            !wl_gx_target_held(t)) { // (xi shadow: nor the one beside the owner)
            if (!d3d8_retiring(dev)) {
                (void)d3d8_sync(dev, WL_D3D8_WAIT_TARGET);
            }
            target_free(dev, t);
        }
    }
}

// (xi targets P0, 2026-11-23) the slots for the log (device.h)
_Static_assert((int)WL_D3D8_TARGET_SLOTS >= (int)D3D8_TARGETS, "wl_d3d8_target_census: WL_D3D8_TARGET_SLOTS holds every slot");
unsigned wl_d3d8_target_census(const WlD3d8Device *dev, WlD3d8TargetCensus *out, unsigned max) {
    unsigned i, n = max < D3D8_TARGETS ? max : D3D8_TARGETS;

    for (i = 0; i < n; i++) {
        const D3d8Target *t = &dev->x.targets[i];
        WlD3d8TargetCensus *o = &out[i];

        memset(o, 0, sizeof *o);
        if (t->data_va == 0) {
            continue;
        }
        o->data_va = t->data_va;
        o->format = t->format;
        o->width = t->width;
        o->height = t->height;
        o->kb = t->memory != NULL ? (uint32_t)((wl_gx_target_bytes(&t->gx) + 1023u) >> 10) : 0u;
        o->taken = t->taken;
        o->taken_frame = t->taken_frame;
        o->owner = (int)i + 1 == dev->x.owner;
        o->current = (int)i + 1 == dev->x.current;
        o->draws = t->n_draws;
        o->clears = t->n_clears;
        o->samples = t->n_samples;
        o->resolves = t->n_resolves;
        o->reloads = t->n_reloads;
        o->zwrites = t->n_zwrites;
        o->resolve_bytes = t->n_resolve_bytes;
        o->sides = t->n_sides;
        o->no_side = t->no_side;
    }
    return n;
}

// ---- read back ----------------------------------------------------------------------------------------

// one pixel (r, g, b, a bytes) in a surface format's texel (little-endian)
static void put_texel(uint32_t f, const uint8_t *c, uint8_t *o) {
    uint32_t v;

    switch (f) {
    case 0x06: case 0x07: case 0x12: case 0x1E:
        o[0] = c[2];
        o[1] = c[1];
        o[2] = c[0];
        o[3] = f == 0x07u || f == 0x1Eu ? 0xFFu : c[3];
        return;
    case 0x05: case 0x11:
        v = (uint32_t)(c[0] >> 3) << 11 | (uint32_t)(c[1] >> 2) << 5 | (uint32_t)(c[2] >> 3);
        break;
    case 0x04: case 0x1D:
        v = (uint32_t)(c[3] >> 4) << 12 | (uint32_t)(c[0] >> 4) << 8 | (uint32_t)(c[1] >> 4) << 4 | (uint32_t)(c[2] >> 4);
        break;
    default: // A1R5G5B5, X1R5G5B5
        v = (uint32_t)(c[0] >> 3) << 10 | (uint32_t)(c[1] >> 3) << 5 | (uint32_t)(c[2] >> 3) |
            (f == 0x03u || f == 0x1Cu || c[3] >= 0x80u ? 0x8000u : 0u);
        break;
    }
    wl_wr_le16(o, (uint16_t)v);
}

// A read-back's memory looked at before the invalidate, the first few times (the Wii's: its cached view against the
// uncached mirror, +0x40000000): whether the picture GX copied is in memory at all, flat (one word throughout), zero, or
// only hidden by the cache. On the console a target sampled as a texture drew nothing (xi-on-anything's UI, 2026-11-21)
// while Dolphin's was right.
static void read_back_check(const D3d8Target *t, size_t bytes) {
#if defined(__wii__)
    static uint32_t reported;
    const uint32_t *cached = (const uint32_t *)t->memory;
    const volatile uint32_t *raw = (const volatile uint32_t *)((uintptr_t)t->memory + 0x40000000u);
    uint32_t i, n = (uint32_t)(bytes / 32u), differ = 0, zero = 0, first, distinct = 0, prev;

    if (reported >= 12u || t->memory == NULL || n == 0) {
        return;
    }
    reported++;
    first = prev = raw[0];
    for (i = 0; i < n; i++) {
        uint32_t m = raw[i * 8u], c = cached[i * 8u];

        differ += m != c;
        zero += m == 0;
        if (m != prev && distinct < 1000u) {
            distinct++;
        }
        prev = m;
    }
    WL_LOG_I(D3D8_TAG, "read back %ux%u: memory's words (one a line, %u lines) %u zero, %u changes, first %08x; the cache "
             "held another word in %u lines", (unsigned)t->gx.width, (unsigned)t->gx.height, (unsigned)n, (unsigned)zero,
             (unsigned)distinct, (unsigned)first, (unsigned)differ);
#else
    (void)t, (void)bytes;
#endif
}

static WlResult read_back_one(WlD3d8Device *dev, D3d8Target *t) {
    uint32_t f = (t->format >> 8) & 0xFFu, w4 = t->gx.width, h4 = t->gx.height, bpp, pitch, x, y;
    WlD3d8Image im;
    uint8_t *rgba, *dst, *lin = NULL;
    bool linear, rgb565;
    size_t src_bytes = wl_gx_target_bytes(&t->gx);
    uint32_t w, h;

    memset(&im, 0, sizeof im);
    im.format = t->format;
    im.size = t->size;
    if (!shape(&im, &w, &h, &pitch, &bpp, &linear, &rgb565)) {
        return WL_ERR_UNSUPPORTED;
    }
    dst = dev->cfg.mem.ptr != NULL ? (uint8_t *)dev->cfg.mem.ptr(dev->cfg.mem.ctx, t->data_va, t->data_bytes) : NULL;
    rgba = d3d8_mem_get(dev, (size_t)w4 * h4 * 4u, true);
    if (!linear && rgba != NULL) {
        lin = d3d8_mem_get(dev, (size_t)w * h * bpp, true);
    }
    if (dst == NULL || rgba == NULL || (!linear && lin == NULL)) {
        d3d8_mem_put(dev, rgba);
        d3d8_mem_put(dev, lin);
        return dst == NULL ? WL_ERR_RANGE : WL_ERR_NOMEM;
    }
    if (!d3d8_sync(dev, WL_D3D8_WAIT_READ_BACK)) {
        d3d8_mem_put(dev, rgba);
        d3d8_mem_put(dev, lin);
        return WL_ERR_AGAIN; // (GX not done: what the memory holds is not the picture yet)
    }
    read_back_check(t, src_bytes);
    // the processor's cache over the picture GX wrote: a line it holds (a speculative fill, a read before) is not it
    wl_gpu_buffer_invalidate(t->memory, src_bytes);
    if (wl_gxc_decode(rgb565 ? WL_GXC_RGB565 : WL_GXC_RGBA8, t->memory, src_bytes, w4, h4, rgba) == 0) {
        d3d8_mem_put(dev, rgba);
        d3d8_mem_put(dev, lin);
        return WL_ERR_FAILED;
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint8_t *o = linear ? dst + (size_t)y * pitch + (size_t)x * bpp : lin + ((size_t)y * w + x) * bpp;
            // (xi wide: a squeezed target's column for each of the guest's)
            uint32_t sx = t->sq_w != 0u ? (uint32_t)(((2u * (uint64_t)x + 1u) * t->sq_w) / (2u * (uint64_t)w)) : x;

            put_texel(f, rgba + ((size_t)y * w4 + (sx < w4 ? sx : w4 - 1u)) * 4u, o);
        }
    }
    if (!linear) {
        (void)wl_xbox_swizzle(lin, (size_t)w * h * bpp, w, h, bpp, dst, t->data_bytes);
    }
    d3d8_mem_put(dev, rgba);
    d3d8_mem_put(dev, lin);
    t->guest_stale = false;
    // (a texture made from this memory checked again at its next use, whatever the write watch saw of the device's
    // own stores)
    d3d8_textures_invalidate(dev, t->data_va, t->data_bytes);
    return WL_OK;
}

WlResult wl_d3d8_read_back(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    WlResult r = WL_ERR_NOT_FOUND;
    unsigned i;

    if (dev == NULL || bytes == 0) {
        return WL_ERR_ARG;
    }
    d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first: batch.c)
    for (i = 0; i < D3D8_TARGETS; i++) {
        D3d8Target *t = &dev->x.targets[i];

        if (t->data_va != 0 && wl_gx_target_held(t) && va < t->data_va + t->data_bytes &&
            t->data_va < va + bytes) {
            flushed(dev, t); // (xi shadow: a target beside the owner, or the owner, copied out first)
        }
        if (t->data_va != 0 && t->resolved && t->guest_stale && t->memory != NULL && va < t->data_va + t->data_bytes &&
            t->data_va < va + bytes) {
            WlResult one = read_back_one(dev, t);

            if (one != WL_OK || r == WL_ERR_NOT_FOUND) {
                r = one;
            }
        }
    }
    return r;
}
