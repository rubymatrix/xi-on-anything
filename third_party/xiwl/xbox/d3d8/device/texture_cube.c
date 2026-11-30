// SPDX-License-Identifier: MIT
// xbox/d3d8/device: cube maps and volume textures, which GX has not (xbox/gpu/nv2a_texture.c's handling the model:
// read, not called).
//  - A cube map (the Format word's bit 2; six faces one after the other, each all its levels, 128-byte aligned:
//    XDK 3911 D3D8Types.h, xdk-research textures.md) is kept as its sphere map: an RGBA8 picture whose texel
//    (s, t) holds the cube's colour in the direction d = (2 mz mx, 2 mz my, 2 mz^2 - 1), m = (2s - 1, 1 - 2t, mz)
//    of unit length; a draw's direction (the coordinate a vertex program or the texture-coordinate generation
//    gives) becomes (s, t) per vertex: normalize(normalize(d) + (0, 0, 1)).xy halved and moved by 1/2, t down
//    (d3d8_sphere_st_fast). Exact at the vertices, interpolated across a primitive as a 2D coordinate is; the
//    directions toward -z share the sphere's rim. Each face's top level is read, nearest texel (Direct3D's face
//    selection: the major axis, then -z/-y, z/-y, x/z, x/-z, x/-y, -x/-y for +x..-z).
//  - A volume (the dimension field 3; texels in a 3D Morton order, x, y, z interleaved while each has bits) is
//    kept as its top level's slices, each a 2D texture, one after the other; a draw samples the slice at the mean
//    of its vertices' r (no filtering between slices).
// Both are logged once (d3d8_differs) when first drawn.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wl/codec/gx_tex.h"
#include "wl/gfx/gfx_sqrt.h"
#include "xbox/d3d8/device/d3d8_internal.h"

static bool is_dxt(WlXboxFormat f) {
    return f == WL_XBOX_DXT1 || f == WL_XBOX_DXT3 || f == WL_XBOX_DXT5;
}

// ---- the sphere map ----------------------------------------------------------------------------------
// (d3d8_sphere_st and d3d8_sphere_st_lean, the ways under program.c's switches d3d8vsh2old and d3d8vsh3old, were here:
// xi trim; a direction's (s, t) is d3d8_ext.h's d3d8_sphere_st_fast)

// a direction's cube face (Direct3D's 0..5: +x, -x, +y, -y, +z, -z) and its coordinates there, 0..1
static unsigned cube_face(const float d[3], float *s, float *t) {
    float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]), sc, tc, ma;
    unsigned face;

    if (ax >= ay && ax >= az) {
        ma = ax;
        face = d[0] >= 0.0f ? 0u : 1u;
        sc = d[0] >= 0.0f ? -d[2] : d[2];
        tc = -d[1];
    } else if (ay >= az) {
        ma = ay;
        face = d[1] >= 0.0f ? 2u : 3u;
        sc = d[0];
        tc = d[1] >= 0.0f ? d[2] : -d[2];
    } else {
        ma = az;
        face = d[2] >= 0.0f ? 4u : 5u;
        sc = d[2] >= 0.0f ? d[0] : -d[0];
        tc = -d[1];
    }
    ma = ma > 0.0f ? ma : 1.0f;
    *s = 0.5f * (sc / ma + 1.0f);
    *t = 0.5f * (tc / ma + 1.0f);
    return face;
}

// One level (w x h, `in` bytes at src) of an Xbox format as RGBA (w * h * 4 bytes), as GX would show its texels.
// pal: a P8's colours (D3DCOLOR's bytes B, G, R, A), else NULL.
static bool level_rgba(WlD3d8Device *dev, WlXboxFormat fmt, bool swizzled, bool x1, const uint8_t *src, size_t in, uint32_t w, uint32_t h,
                       const uint8_t *pal, uint32_t pal_count, uint8_t *rgba) {
    WlGxcFormat gxf = wl_xbox_gx_format(fmt);
    size_t out = wl_gxc_tex_bytes(gxf, w, h), i, n = (size_t)w * h;
    uint8_t *scratch = d3d8_mem_get(dev, out, true), *copy = NULL;
    bool ok = false;

    if (scratch == NULL) {
        return false;
    }
    if (x1) {
        // X1R5G5B5: the unused bit read as opaque
        copy = d3d8_mem_get(dev, in, true);
        if (copy == NULL) {
            d3d8_mem_put(dev, scratch);
            return false;
        }
        for (i = 0; i + 1u < in; i += 2u) {
            copy[i] = src[i];
            copy[i + 1u] = (uint8_t)(src[i + 1u] | 0x80u);
        }
        src = copy;
    }
    if (is_dxt(fmt)) {
        ok = wl_xbox_dxt_to_cmpr(fmt, src, in, w, h, scratch, out) != 0 && wl_gxc_decode(WL_GXC_CMPR, scratch, out, w, h, rgba) != 0;
        if (ok && fmt != WL_XBOX_DXT1) {
            size_t aout = wl_gxc_tex_bytes(WL_GXC_I4, w, h);
            uint8_t *a = d3d8_mem_get(dev, aout, true), *argba = d3d8_mem_get(dev, n * 4u, true);

            ok = a != NULL && argba != NULL && wl_xbox_dxt_alpha_i4(fmt, src, in, w, h, a, aout) != 0 &&
                 wl_gxc_decode(WL_GXC_I4, a, aout, w, h, argba) != 0;
            for (i = 0; ok && i < n; i++) {
                rgba[4u * i + 3u] = argba[4u * i];
            }
            d3d8_mem_put(dev, a);
            d3d8_mem_put(dev, argba);
        }
    } else if (fmt == WL_XBOX_P8) {
        uint8_t *idx = d3d8_mem_get(dev, n, true);

        ok = idx != NULL && pal != NULL && wl_xbox_to_gx(fmt, swizzled, 0, src, in, w, h, scratch, out) != 0 &&
             wl_gxc_decode_ci(WL_GXC_C8, scratch, out, w, h, idx) != 0;
        for (i = 0; ok && i < n; i++) {
            const uint8_t *c = pal + 4u * (idx[i] < pal_count ? idx[i] : 0u);

            rgba[4u * i] = c[2];
            rgba[4u * i + 1u] = c[1];
            rgba[4u * i + 2u] = c[0];
            rgba[4u * i + 3u] = c[3];
        }
        d3d8_mem_put(dev, idx);
    } else {
        ok = wl_xbox_to_gx(fmt, swizzled, 0, src, in, w, h, scratch, out) != 0 && wl_gxc_decode(gxf, scratch, out, w, h, rgba) != 0;
        for (i = 0; ok && i < n; i++) {
            // (I8's one byte: L8 a colour, opaque; A8 an alpha over white)
            if (fmt == WL_XBOX_L8) {
                rgba[4u * i + 3u] = 0xFFu;
            } else if (fmt == WL_XBOX_A8) {
                rgba[4u * i] = rgba[4u * i + 1u] = rgba[4u * i + 2u] = 0xFFu;
            }
        }
    }
    d3d8_mem_put(dev, scratch);
    d3d8_mem_put(dev, copy);
    return ok;
}

static bool make_cube(WlD3d8Device *dev, const WlD3d8Image *im, D3d8Texture *t, WlXboxFormat fmt, bool swizzled,
                      bool x1) {
    uint32_t format = im->format, w = 1u << ((format >> 20) & 0xFu), h = 1u << ((format >> 24) & 0xFu);
    uint32_t levels = (format >> 16) & 0xFu, face_bytes = 0, lw = w, lh = h, i, f, size, x, y;
    uint32_t pal_count = 0;
    const uint8_t *src, *pal = NULL;
    uint8_t *faces, *sphere, *img;
    size_t level0 = wl_xbox_level_bytes(fmt, w, h, 0), img_bytes;
    WlGxTexDesc desc;
    bool ok = true;

    levels = levels == 0 ? 1u : levels;
    for (i = 0; i < levels; i++) {
        face_bytes += (uint32_t)wl_xbox_level_bytes(fmt, lw, lh, 0);
        lw = lw > 1u ? lw / 2u : 1u;
        lh = lh > 1u ? lh / 2u : 1u;
    }
    face_bytes = (face_bytes + 127u) & ~127u;
    t->data_bytes = face_bytes * 6u;
    src = d3d8_guest(dev, im->data_va, t->data_bytes);
    if (fmt == WL_XBOX_P8) {
        pal_count = im->palette_size == 0 || im->palette_size > 256u ? 256u : im->palette_size;
        pal = d3d8_guest(dev, im->palette_va, pal_count * 4u);
        t->palette_size = pal_count;
    }
    if (src == NULL || level0 == 0 || (fmt == WL_XBOX_P8 && pal == NULL)) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, im->data_va);
        return false;
    }
    // the sphere map: twice the face's size, 32 to 256 texels a side
    size = w * 2u < 32u ? 32u : w * 2u > 256u ? 256u : w * 2u;
    faces = d3d8_mem_get(dev, (size_t)w * h * 4u * 6u, true);
    sphere = d3d8_mem_get(dev, (size_t)size * size * 4u, true);
    img_bytes = wl_gx_tex_bytes(WL_GX_TEX_RGBA8, size, size);
    img = d3d8_mem_get(dev, img_bytes, false);
    if (faces == NULL || sphere == NULL || img == NULL) {
        d3d8_mem_put(dev, faces);
        d3d8_mem_put(dev, sphere);
        d3d8_mem_put(dev, img);
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, (uint32_t)img_bytes);
        return false;
    }
    for (f = 0; f < 6u && ok; f++) {
        ok = level_rgba(dev, fmt, swizzled, x1, src + (size_t)f * face_bytes, level0, w, h, pal, pal_count,
                        faces + (size_t)f * w * h * 4u);
    }
    for (y = 0; y < size && ok; y++) {
        for (x = 0; x < size; x++) {
            float mx = 2.0f * ((float)x + 0.5f) / (float)size - 1.0f, my = 1.0f - 2.0f * ((float)y + 0.5f) / (float)size;
            float r2 = mx * mx + my * my, mz, d[3], s, tt;
            uint32_t fx, fy;

            if (r2 > 1.0f) {
                float k = 1.0f / sqrtf(r2);

                mx *= k;
                my *= k;
                r2 = 1.0f;
            }
            mz = sqrtf(1.0f - r2);
            d[0] = 2.0f * mz * mx;
            d[1] = 2.0f * mz * my;
            d[2] = 2.0f * mz * mz - 1.0f;
            f = cube_face(d, &s, &tt);
            fx = (uint32_t)(s * (float)w);
            fy = (uint32_t)(tt * (float)h);
            fx = fx >= w ? w - 1u : fx;
            fy = fy >= h ? h - 1u : fy;
            memcpy(sphere + ((size_t)y * size + x) * 4u, faces + (((size_t)f * h + fy) * w + fx) * 4u, 4u);
        }
    }
    ok = ok && wl_gxc_encode(WL_GXC_RGBA8, sphere, size, size, img, img_bytes) != 0;
    d3d8_mem_put(dev, faces);
    d3d8_mem_put(dev, sphere);
    if (!ok) {
        d3d8_mem_put(dev, img);
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    wl_gpu_buffer_commit(img, img_bytes);
    t->image = img;
    t->width = (uint16_t)size;
    t->height = (uint16_t)size;
    t->levels = 1;
    t->gx_format = WL_GX_TEX_RGBA8;
    t->linear = false;
    t->pow2 = true;
    t->contents = D3D8_CONTENTS_ALL;
    t->x.kind = D3D8_KIND_CUBE;
    memset(&desc, 0, sizeof desc);
    desc.image = img;
    desc.width = (uint16_t)size;
    desc.height = (uint16_t)size;
    desc.format = WL_GX_TEX_RGBA8;
    desc.mips = 1;
    if (wl_gx_tex_init_ex(&t->obj, &desc) != WL_OK) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    return true;
}

// ---- volumes ------------------------------------------------------------------------------------------

// the bits of a 3D Morton index that x, y and z take (x, y, z in turn while each has bits left)
static void masks3(uint32_t w, uint32_t h, uint32_t d, uint32_t *mx, uint32_t *my, uint32_t *mz) {
    uint32_t bit = 1u, sx = 1u, sy = 1u, sz = 1u;

    *mx = *my = *mz = 0;
    while (sx < w || sy < h || sz < d) {
        if (sx < w) {
            *mx |= bit;
            bit <<= 1;
            sx <<= 1;
        }
        if (sy < h) {
            *my |= bit;
            bit <<= 1;
            sy <<= 1;
        }
        if (sz < d) {
            *mz |= bit;
            bit <<= 1;
            sz <<= 1;
        }
    }
}

// v's bits spread over mask's (lowest first)
static uint32_t spread(uint32_t v, uint32_t mask) {
    uint32_t r = 0;

    while (mask != 0) {
        uint32_t low = mask & (~mask + 1u);

        if (v & 1u) {
            r |= low;
        }
        v >>= 1;
        mask &= ~low;
    }
    return r;
}

static bool make_volume(WlD3d8Device *dev, const WlD3d8Image *im, D3d8Texture *t, WlXboxFormat fmt, bool x1) {
    uint32_t format = im->format, w = 1u << ((format >> 20) & 0xFu), h = 1u << ((format >> 24) & 0xFu);
    uint32_t d = 1u << ((format >> 28) & 0xFu), bpp = (uint32_t)wl_xbox_texel_bytes(fmt), mx, my, mz, z, x, y;
    WlGxcFormat gxf = wl_xbox_gx_format(fmt);
    size_t slice = wl_gx_tex_bytes((WlGxTexFormat)gxf, w, h), all;
    const uint8_t *src;
    uint8_t *img, *lin;
    WlGxTexDesc desc;
    bool ok = true;

    if (bpp == 0 || is_dxt(fmt) || (uint64_t)w * h * d * bpp > 16u * 1024u * 1024u) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    t->data_bytes = w * h * d * bpp;
    src = d3d8_guest(dev, im->data_va, t->data_bytes);
    if (src == NULL) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, im->data_va);
        return false;
    }
    all = slice * d;
    img = d3d8_mem_get(dev, all, false);
    lin = d3d8_mem_get(dev, (size_t)w * h * bpp, true);
    if (img == NULL || lin == NULL) {
        d3d8_mem_put(dev, img);
        d3d8_mem_put(dev, lin);
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, (uint32_t)all);
        return false;
    }
    masks3(w, h, d, &mx, &my, &mz);
    for (z = 0; z < d && ok; z++) {
        uint32_t zb = spread(z, mz);

        for (y = 0; y < h; y++) {
            uint32_t yb = spread(y, my) | zb;

            for (x = 0; x < w; x++) {
                uint8_t *o = lin + ((size_t)y * w + x) * bpp;

                memcpy(o, src + (size_t)(spread(x, mx) | yb) * bpp, bpp);
                if (x1) {
                    o[1] |= 0x80u; // (X1R5G5B5: opaque)
                }
            }
        }
        ok = wl_xbox_to_gx(fmt, 0, w * bpp, lin, (size_t)w * h * bpp, w, h, img + z * slice, slice) != 0;
    }
    d3d8_mem_put(dev, lin);
    if (ok && fmt == WL_XBOX_P8) {
        uint32_t count = im->palette_size == 0 || im->palette_size > 256u ? 256u : im->palette_size;
        const uint8_t *pal = d3d8_guest(dev, im->palette_va, count * 4u);

        t->tlut_entries = d3d8_mem_get(dev, count * 2u, false);
        d3d8_mem_set_owner(dev, t->tlut_entries, WL_D3D8_OWNER_TLUT); // (xi texfirst S0: the census's owners)
        ok = pal != NULL && t->tlut_entries != NULL;
        if (ok) {
            wl_xbox_palette_to_tlut(WL_GXC_TLUT_RGB5A3, pal, count, t->tlut_entries);
            wl_gpu_buffer_commit(t->tlut_entries, count * 2u);
            (void)wl_gx_tlut_init(&t->tlut, t->tlut_entries, WL_GX_TLUT_RGB5A3, (uint16_t)count);
            t->tlut.key = d3d8_palette_key(dev, t); // (texbind: these entries are never written again)
            t->palette_size = count;
        }
    }
    if (!ok) {
        d3d8_mem_put(dev, img);
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    wl_gpu_buffer_commit(img, all);
    t->image = img;
    t->width = (uint16_t)w;
    t->height = (uint16_t)h;
    t->levels = 1;
    t->gx_format = (uint8_t)gxf;
    t->linear = false;
    t->pow2 = true;
    t->contents = fmt == WL_XBOX_L8 ? D3D8_CONTENTS_COLOR
                  : fmt == WL_XBOX_A8 ? D3D8_CONTENTS_ALPHA
                                      : D3D8_CONTENTS_ALL;
    t->x.kind = D3D8_KIND_VOLUME;
    t->x.depth = (uint16_t)d;
    t->x.slice_bytes = (uint32_t)slice;
    memset(&desc, 0, sizeof desc);
    desc.image = img;
    desc.width = (uint16_t)w;
    desc.height = (uint16_t)h;
    desc.format = (uint8_t)gxf;
    desc.mips = 1;
    if (wl_gx_tex_init_ex(&t->obj, &desc) != WL_OK) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    return true;
}

bool d3d8_texture_make_3d(WlD3d8Device *dev, const WlD3d8Image *im, D3d8Texture *t, WlXboxFormat fmt, bool swizzled,
                          bool x1) {
    bool ok;

    if (!swizzled && !is_dxt(fmt)) {
        // (a linear cube or volume: none in Direct3D 8)
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, im->format);
        return false;
    }
    ok = (im->format & 4u) != 0 ? make_cube(dev, im, t, fmt, swizzled, x1) : make_volume(dev, im, t, fmt, x1);
    if (ok) {
        dev->dstats.textures_made++;
    }
    return ok;
}

// ---- the draws ----------------------------------------------------------------------------------------

void d3d8_combine_kinds(WlD3d8Device *dev, D3d8Texture *const tex[4], D3d8Combine *out) {
    uint32_t s;

    out->x.sphere = 0;
    out->x.volume = 0;
    dev->x.wv_ok = false; // (the camera space is the draw's: light.c makes it again)
    for (s = 0; s < D3D8_STAGES; s++) {
        dev->x.r_sum[s] = 0.0f;
        dev->x.r_count[s] = 0;
        if (tex[s] == NULL) {
            continue;
        }
        if (tex[s]->x.kind == D3D8_KIND_CUBE) {
            out->x.sphere |= (uint8_t)(1u << s);
            d3d8_differs(dev, D3D8_DIF_CUBE_SPHERE, tex[s]->format);
        } else if (tex[s]->x.kind == D3D8_KIND_VOLUME) {
            out->x.volume |= (uint8_t)(1u << s);
            d3d8_differs(dev, D3D8_DIF_VOLUME_SLICE, tex[s]->format);
        }
    }
}

void d3d8_tex_coord(WlD3d8Device *dev, uint32_t stage, const float v[4], const D3d8Combine *c, float out[2]) {
    uint32_t bit = 1u << stage;

    if (c->x.sphere & bit) {
        d3d8_sphere_st_fast(v, out); // (d3d8vsh2old's and d3d8vsh3old's were program.c's switches: xi trim)
        return;
    }
    out[0] = v[0] * c->scale[stage][0];
    out[1] = v[1] * c->scale[stage][1];
    if (c->x.volume & bit) {
        dev->x.r_sum[stage] += v[2];
        dev->x.r_count[stage]++;
    }
}

void d3d8_volume_bind(WlD3d8Device *dev, const D3d8Combine *c, bool cpu, uint32_t m, const D3d8Decl *decl) {
    uint32_t s, i;

    if (c->x.volume == 0) {
        return;
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        D3d8Texture *t, tmp;
        WlGxTexDesc desc;
        uint32_t slice = 0;

        if (!(c->x.volume & (1u << s)) || !(c->texcoords & (1u << s))) {
            continue;
        }
        if (!cpu) {
            // (the transform unit's coordinates are made as the vertices are sent: r counted from them first)
            for (i = 0; i < m; i++) {
                float st[2];

                d3d8_ff_texcoord(dev, s, decl, (const float (*)[4])dev->inputs[i], c, st);
            }
        }
        t = d3d8_texture(dev, s);
        if (t == NULL || t->x.kind != D3D8_KIND_VOLUME || t->x.depth == 0) {
            continue;
        }
        if (dev->x.r_count[s] != 0) {
            float r = dev->x.r_sum[s] / (float)dev->x.r_count[s] * (float)t->x.depth;
            int k = r == r ? (int)floorf(r) : 0;

            slice = k < 0 ? 0u : k >= (int)t->x.depth ? t->x.depth - 1u : (uint32_t)k;
        }
        if (slice == 0) {
            continue; // (slice 0 is the object bound)
        }
        tmp = *t;
        tmp.image = (uint8_t *)t->image + (size_t)slice * t->x.slice_bytes;
        memset(&desc, 0, sizeof desc);
        desc.image = tmp.image;
        desc.width = t->width;
        desc.height = t->height;
        desc.format = t->gx_format;
        desc.mips = 1;
        if (wl_gx_tex_init_ex(&tmp.obj, &desc) == WL_OK) {
            d3d8_texture_bind(dev, s, s, &tmp);
        }
    }
}

// (spheremap: a cube map's sphere map made again in the camera's frame for a vertex program's reflection, GX's texgen
// reading it from the normal, was here: xi trim)
