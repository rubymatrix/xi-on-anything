// SPDX-License-Identifier: MIT
// xbox/d3d8/device: vertex declarations (D3DVSD_* tokens, FVF codes) and the fetch of a vertex's registers from
// the streams in guest memory (little-endian), every D3DVSDT type the Xbox has (XDK 3911 D3D8Types.h).
#include <string.h>

#include "wl/base/endian.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#if defined(__wii__)
#include "wl/platform/wii/psq_wii.h"
#endif

// the bytes a D3DVSDT type takes in the stream, 0 for an unknown one
static uint32_t type_bytes(uint32_t type) {
    switch (type) {
    case D3D8_VSDT_FLOAT1: return 4;
    case D3D8_VSDT_FLOAT2: return 8;
    case D3D8_VSDT_FLOAT3: return 12;
    case D3D8_VSDT_FLOAT4: return 16;
    case D3D8_VSDT_D3DCOLOR: return 4;
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_NORMSHORT1: return 2;
    case D3D8_VSDT_SHORT2: case D3D8_VSDT_NORMSHORT2: return 4;
    case D3D8_VSDT_SHORT3: case D3D8_VSDT_NORMSHORT3: return 6;
    case D3D8_VSDT_SHORT4: case D3D8_VSDT_NORMSHORT4: return 8;
    case D3D8_VSDT_NORMPACKED3: return 4;
    case D3D8_VSDT_PBYTE1: return 1;
    case D3D8_VSDT_PBYTE2: return 2;
    case D3D8_VSDT_PBYTE3: return 3;
    case D3D8_VSDT_PBYTE4: return 4;
    case D3D8_VSDT_FLOAT2H: return 12;
    default: return 0;
    }
}

static bool add_element(D3d8Decl *d, uint32_t stream, uint32_t reg, uint32_t type, uint32_t *offset) {
    uint32_t bytes = type_bytes(type);
    D3d8Element *e;

    if (type == D3D8_VSDT_NONE) {
        // (no stream data: the register keeps its current value)
        return true;
    }
    if (bytes == 0 || d->count >= D3D8_DECL_MAX || reg >= D3D8_REGS || stream >= D3D8_STREAMS || *offset > 0xFF00u) {
        return false;
    }
    e = &d->el[d->count++];
    e->stream = (uint8_t)stream;
    e->reg = (uint8_t)reg;
    e->type = (uint8_t)type;
    e->offset = (uint16_t)*offset;
    *offset += bytes;
    d->stride[stream] = (uint16_t)*offset;
    d->streams |= 1u << stream;
    d->regs |= 1u << reg;
    return true;
}

// D3DVSD tokens (XDK 3911 D3D8Types.h D3DVSD_TOKENTYPE): the type in bits 29..31; STREAM (1) the stream in
// 0..3 (bit 28: the tessellator's); STREAMDATA (2) the register in 0..4 and the type in 16..23, or with bit
// 28 a skip of dwords (bits 16..19; bit 27 too: of bytes); TESSELLATOR (3); CONSTMEM (4) a count in 25..28
// and the address + 96 in 0..7, followed by its vectors; EXT (5) a count in 24..28 of words that follow;
// END 0xFFFFFFFF; NOP 0.
bool d3d8_decl_parse(WlD3d8Device *dev, const uint32_t *t, uint32_t words, D3d8Decl *out) {
    uint32_t i = 0, stream = 0, offset = 0;

    memset(out, 0, sizeof *out);
    while (i < words) {
        uint32_t tok = t[i++], kind = tok >> 29;

        if (tok == 0xFFFFFFFFu) {
            return true;
        }
        switch (kind) {
        case 0: // NOP
            break;
        case 1: // STREAM
            if (tok & 0x10000000u) {
                d3d8_unsupported(dev, D3D8_UNS_DECLARATION, tok);
                return false;
            }
            stream = tok & 0xFu;
            offset = out->stride[stream];
            break;
        case 2: // STREAMDATA
            if (tok & 0x10000000u) {
                uint32_t n = (tok >> 16) & 0xFu;

                offset += (tok & 0x08000000u) ? n : 4u * n;
                if (stream < D3D8_STREAMS) {
                    out->stride[stream] = (uint16_t)offset;
                    out->streams |= 1u << stream;
                }
            } else if (!add_element(out, stream, tok & 0x1Fu, (tok >> 16) & 0xFFu, &offset)) {
                d3d8_unsupported(dev, D3D8_UNS_DECLARATION, tok);
                return false;
            }
            break;
        case 4: { // CONSTMEM
            uint32_t n = (tok >> 25) & 0xFu, k;
            int reg = (int)(tok & 0xFFu) - D3D8_CONSTANT_BIAS;

            if (i + 4u * n > words || n > 16u || out->const_count >= D3D8_DECL_CONSTS) {
                d3d8_unsupported(dev, D3D8_UNS_DECLARATION, tok);
                return false;
            }
            out->consts[out->const_count].reg = reg;
            out->consts[out->const_count].count = n;
            for (k = 0; k < 4u * n; k++) {
                out->consts[out->const_count].v[k] = d3d8_f(t[i + k]);
            }
            out->const_count++;
            i += 4u * n;
            break;
        }
        case 5: // EXT
            i += (tok >> 24) & 0x1Fu;
            break;
        default: // TESSELLATOR and the others
            d3d8_unsupported(dev, D3D8_UNS_DECLARATION, tok);
            return false;
        }
    }
    // (no END: what was read)
    return out->count != 0;
}

// An FVF code as the declaration it means (D3D's FVF vertex layout: the position, blend weights, normal,
// point size, diffuse, specular, then the texture coordinates, their sizes in bits 16.. two a set)
void d3d8_decl_from_fvf(uint32_t fvf, D3d8Decl *out) {
    uint32_t offset = 0, pos = fvf & D3D8_FVF_POSITION_MASK, n, i;

    memset(out, 0, sizeof *out);
    if (pos == D3D8_FVF_XYZRHW) {
        (void)add_element(out, 0, D3D8_VSDE_POSITION, D3D8_VSDT_FLOAT4, &offset);
    } else if (pos != 0) {
        (void)add_element(out, 0, D3D8_VSDE_POSITION, D3D8_VSDT_FLOAT3, &offset);
        if (pos >= D3D8_FVF_XYZB1) {
            // (XYZB1..XYZB4: one to four blend weights)
            static const uint8_t weights[5] = {D3D8_VSDT_FLOAT1, D3D8_VSDT_FLOAT2, D3D8_VSDT_FLOAT3, D3D8_VSDT_FLOAT4,
                                               D3D8_VSDT_FLOAT4};
            uint32_t k = (pos - D3D8_FVF_XYZB1) / 2u;

            (void)add_element(out, 0, D3D8_VSDE_BLENDWEIGHT, weights[k > 4u ? 4u : k], &offset);
        }
    }
    if (fvf & D3D8_FVF_NORMAL) {
        (void)add_element(out, 0, D3D8_VSDE_NORMAL, D3D8_VSDT_FLOAT3, &offset);
    }
    if (fvf & D3D8_FVF_PSIZE) {
        offset += 4u;
        out->stride[0] = (uint16_t)offset;
    }
    if (fvf & D3D8_FVF_DIFFUSE) {
        (void)add_element(out, 0, D3D8_VSDE_DIFFUSE, D3D8_VSDT_D3DCOLOR, &offset);
    }
    if (fvf & D3D8_FVF_SPECULAR) {
        (void)add_element(out, 0, D3D8_VSDE_SPECULAR, D3D8_VSDT_D3DCOLOR, &offset);
    }
    n = (fvf >> D3D8_FVF_TEXCOUNT_SHIFT) & 0xFu;
    for (i = 0; i < n && i < 4u; i++) {
        // D3DFVF_TEXTUREFORMAT2 0, 1 three, 2 four, 3 one
        static const uint8_t types[4] = {D3D8_VSDT_FLOAT2, D3D8_VSDT_FLOAT3, D3D8_VSDT_FLOAT4, D3D8_VSDT_FLOAT1};

        (void)add_element(out, 0, D3D8_VSDE_TEXCOORD0 + i, types[(fvf >> (16u + 2u * i)) & 3u], &offset);
    }
    out->streams |= 1u;
}

const D3d8Decl *d3d8_decl_current(WlD3d8Device *dev) {
    if (dev->vs != NULL) {
        return &dev->vs->decl;
    }
    if (dev->fvf_decl_of != dev->fvf) {
        d3d8_decl_from_fvf(dev->fvf, &dev->fvf_decl);
        dev->fvf_decl_of = dev->fvf;
    }
    return &dev->fvf_decl;
}

static float fl(const uint8_t *p) {
    return d3d8_f(wl_rd_le32(p));
}

static float norm(int v, float max) {
    float r = (float)v * (1.0f / max);
    return r < -1.0f ? -1.0f : r;
}

static int sext(uint32_t v, unsigned bits) {
    uint32_t sign = 1u << (bits - 1u);
    return (int)((v ^ sign) - sign);
}

// one element's register from its bytes: the components a type has, the rest (0, 0, 0, 1)
static void element(uint32_t type, const uint8_t *p, float *v) {
    uint32_t n = (type >> 4) & 0xFu, i;

    v[0] = v[1] = v[2] = 0.0f;
    v[3] = 1.0f;
    switch (type) {
    case D3D8_VSDT_FLOAT1: case D3D8_VSDT_FLOAT2: case D3D8_VSDT_FLOAT3: case D3D8_VSDT_FLOAT4:
        for (i = 0; i < n; i++) {
            v[i] = fl(p + 4u * i);
        }
        break;
    case D3D8_VSDT_D3DCOLOR:
        // (the bytes B, G, R, A: x red)
        v[0] = (float)p[2] * (1.0f / 255.0f);
        v[1] = (float)p[1] * (1.0f / 255.0f);
        v[2] = (float)p[0] * (1.0f / 255.0f);
        v[3] = (float)p[3] * (1.0f / 255.0f);
        break;
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_SHORT2: case D3D8_VSDT_SHORT3: case D3D8_VSDT_SHORT4:
        for (i = 0; i < n; i++) {
            v[i] = (float)(int16_t)wl_rd_le16(p + 2u * i);
        }
        break;
    case D3D8_VSDT_NORMSHORT1: case D3D8_VSDT_NORMSHORT2: case D3D8_VSDT_NORMSHORT3: case D3D8_VSDT_NORMSHORT4:
        for (i = 0; i < n; i++) {
            v[i] = norm((int16_t)wl_rd_le16(p + 2u * i), 32767.0f);
        }
        break;
    case D3D8_VSDT_NORMPACKED3: {
        // three signed normalized fields of 11, 11 and 10 bits from the lowest
        uint32_t w = wl_rd_le32(p);

        v[0] = norm(sext(w & 0x7FFu, 11), 1023.0f);
        v[1] = norm(sext((w >> 11) & 0x7FFu, 11), 1023.0f);
        v[2] = norm(sext(w >> 22, 10), 511.0f);
        break;
    }
    case D3D8_VSDT_PBYTE1: case D3D8_VSDT_PBYTE2: case D3D8_VSDT_PBYTE3: case D3D8_VSDT_PBYTE4:
        for (i = 0; i < n; i++) {
            v[i] = (float)p[i] * (1.0f / 255.0f);
        }
        break;
    case D3D8_VSDT_FLOAT2H:
        // (x, y, 0, w)
        v[0] = fl(p);
        v[1] = fl(p + 4);
        v[3] = fl(p + 8);
        break;
    default:
        break;
    }
}

bool d3d8_fetch(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t index, uint32_t up_va, uint32_t up_stride,
                float (*v)[4]) {
    uint32_t i;

    memcpy(v, dev->current, sizeof dev->current);
    for (i = 0; i < decl->count; i++) {
        const D3d8Element *e = &decl->el[i];
        uint32_t va, stride, bytes = type_bytes(e->type);
        const uint8_t *p;

        if (up_va != 0 && e->stream == 0) {
            va = up_va;
            stride = up_stride;
        } else {
            va = dev->stream[e->stream].va;
            stride = dev->stream[e->stream].stride;
        }
        if (va == 0) {
            return false;
        }
        p = d3d8_guest(dev, va + index * stride + e->offset, bytes);
        if (p == NULL) {
            return false;
        }
        element(e->type, p, v[e->reg]);
    }
    return true;
}

// ---- a draw's vertices at once ---------------------------------------------------------------------------------------

// The way before (the title switch "d3d8fetchold", WL_XB_D3D8FETCHOLD=1 on the host): each vertex fetched element by
// element, its registers all copied from the current values first, and each GX vertex made in a cleared structure
static bool g_fetch_old;

void wl_d3d8_set_fetch_old(bool on) {
    if (on && !g_fetch_old) {
        WL_LOG_I(D3D8_TAG, "vertices fetched and sent one at a time, as before (d3d8fetchold)");
    }
    g_fetch_old = on;
}

bool d3d8_fetch_old(void) {
    return g_fetch_old;
}

// The way before fetch3 (the title switch "d3d8fetch3old", WL_XB_D3D8FETCH3OLD=1 on the host): the rarer types through
// element_fast's whole switch at each vertex, every element's range looked at, the kept conversions found as before
static bool g_fetch3_old;

void wl_d3d8_set_fetch3_old(bool on) {
    if (on && !g_fetch3_old) {
        WL_LOG_I(D3D8_TAG, "vertices fetched and their kept conversions found as before (d3d8fetch3old)");
    }
    g_fetch3_old = on;
}

bool d3d8_fetch3_old(void) {
    return g_fetch3_old;
}

// psqfetch (wave fps11): on the console the integer types (D3DCOLOR, PBYTE, SHORT, NORMSHORT) converted by the paired
// singles' quantized loads, the same floats; the switch "d3d8psqold" (WL_XB_D3D8PSQOLD=1 on the host, where C is the
// only way and the switch changes nothing): by C, as before. (Logged the first time only: a test turns it on and off)
static bool g_psq_old, g_psq_old_logged;

void wl_d3d8_set_psq_old(bool on) {
    if (on && !g_psq_old_logged) {
        g_psq_old_logged = true;
        WL_LOG_I(D3D8_TAG, "vertices' integer types converted by C, as before (d3d8psqold)");
    }
    g_psq_old = on;
}

// fetchexp (wave fps12): the floats and NORMPACKED3 of a draw's vertices in sequence two vertices a turn, each word by
// the byte-reversed load's indexed form (rows_float, rows_packed); the switch "d3d8fetchexpold"
// (WL_XB_D3D8FETCHEXPOLD=1): as before (fetchcache.c's copies too). The same bits either way
static bool g_fetchexp_old;

void wl_d3d8_set_fetchexp_old(bool on) {
    if (on && !g_fetchexp_old) {
        WL_LOG_I(D3D8_TAG, "vertices' floats and kept conversions copied as before (d3d8fetchexpold)");
    }
    g_fetchexp_old = on;
}

bool d3d8_fetchexp_old(void) {
    return g_fetchexp_old;
}

// a byte's unsigned normalized value, b / 255 as element makes it (the arithmetic folded at compile time is the
// processor's: the product of two exact floats rounded once): a load for a D3DCOLOR's or PBYTE's component instead of
// an integer's conversion through a double (the 750 has no instruction for it)
#define D3D8_U1(k) ((float)(k) * (1.0f / 255.0f))
#define D3D8_U4(k) D3D8_U1(k), D3D8_U1((k) + 1), D3D8_U1((k) + 2), D3D8_U1((k) + 3)
#define D3D8_U16(k) D3D8_U4(k), D3D8_U4((k) + 4), D3D8_U4((k) + 8), D3D8_U4((k) + 12)
#define D3D8_U64(k) D3D8_U16(k), D3D8_U16((k) + 16), D3D8_U16((k) + 32), D3D8_U16((k) + 48)
static const float g_unorm8[256] = {D3D8_U64(0), D3D8_U64(64), D3D8_U64(128), D3D8_U64(192)};
#undef D3D8_U64
#undef D3D8_U16
#undef D3D8_U4
#undef D3D8_U1

static inline float fl_fast(const uint8_t *p) {
    uint32_t u = wl_rd_le32(p);
    float f;

    memcpy(&f, &u, sizeof f);
    return f;
}

// An integer's float (|v| < 2^22) from its bits: the float 1.5 * 2^23 + v (its mantissa's low bits v) less 1.5 * 2^23,
// both exact. (float)v is the same value but the 750 has no conversion instruction: GCC makes it through a double
// stored and loaded again, its high word too, and a rounding (the switch d3d8drawold's way)
static inline float int_float(int32_t v) {
    uint32_t u = 0x4B400000u + (uint32_t)v;
    float f;

    memcpy(&f, &u, sizeof f);
    return f - 12582912.0f;
}

static inline float norm_bits(int v, float max) {
    float r = int_float(v) * (1.0f / max);
    return r < -1.0f ? -1.0f : r;
}

// NORMPACKED3's fields' values, norm()'s of each (made by it at the first draw: the same floats): an 11-bit field's
// (x, y) at its bits, a 10-bit one's (z) at 2048 + its bits. the test title's most common element (its normals, binormals and
// tangents: 103M of the 323M elements fetched in a play of the menu, a10 and d40): a field a load instead of ~10
// instructions through the stack (12 KB the first-level cache keeps while a draw's vertices are fetched)
static float g_packed[2048 + 1024];
static bool g_packed_made;

static void packed_make(void) {
    uint32_t k;

    for (k = 0; k < 2048u; k++) {
        g_packed[k] = norm(sext(k, 11), 1023.0f);
    }
    for (k = 0; k < 1024u; k++) {
        g_packed[2048u + k] = norm(sext(k, 10), 511.0f);
    }
    g_packed_made = true;
}

// element's values for a type known where it is inlined (each read before the register is written: the bytes may
// alias it as far as the compiler knows), D3DCOLOR and PBYTE through g_unorm8; the integers' floats from their bits
// (int_float) unless `old` (the switch d3d8drawold)
static inline __attribute__((always_inline)) void element_fast(uint32_t type, const uint8_t *p, float *v, bool old) {
    uint32_t n = (type >> 4) & 0xFu, i;
    float r[4] = {0.0f, 0.0f, 0.0f, 1.0f};

    switch (type) {
    case D3D8_VSDT_FLOAT1: case D3D8_VSDT_FLOAT2: case D3D8_VSDT_FLOAT3: case D3D8_VSDT_FLOAT4:
        for (i = 0; i < n; i++) {
            r[i] = fl_fast(p + 4u * i);
        }
        break;
    case D3D8_VSDT_D3DCOLOR:
        r[0] = g_unorm8[p[2]];
        r[1] = g_unorm8[p[1]];
        r[2] = g_unorm8[p[0]];
        r[3] = g_unorm8[p[3]];
        break;
    case D3D8_VSDT_PBYTE1: case D3D8_VSDT_PBYTE2: case D3D8_VSDT_PBYTE3: case D3D8_VSDT_PBYTE4:
        for (i = 0; i < n; i++) {
            r[i] = g_unorm8[p[i]];
        }
        break;
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_SHORT2: case D3D8_VSDT_SHORT3: case D3D8_VSDT_SHORT4:
        for (i = 0; i < n; i++) {
            int16_t x = (int16_t)wl_rd_le16(p + 2u * i);

            r[i] = old ? (float)x : int_float(x);
        }
        break;
    case D3D8_VSDT_NORMSHORT1: case D3D8_VSDT_NORMSHORT2: case D3D8_VSDT_NORMSHORT3: case D3D8_VSDT_NORMSHORT4:
        for (i = 0; i < n; i++) {
            int16_t x = (int16_t)wl_rd_le16(p + 2u * i);

            r[i] = old ? norm(x, 32767.0f) : norm_bits(x, 32767.0f);
        }
        break;
    case D3D8_VSDT_NORMPACKED3: {
        uint32_t w = wl_rd_le32(p);

        if (old) {
            r[0] = norm(sext(w & 0x7FFu, 11), 1023.0f);
            r[1] = norm(sext((w >> 11) & 0x7FFu, 11), 1023.0f);
            r[2] = norm(sext(w >> 22, 10), 511.0f);
        } else {
            r[0] = g_packed[w & 0x7FFu];
            r[1] = g_packed[(w >> 11) & 0x7FFu];
            r[2] = g_packed[2048u + (w >> 22)];
        }
        break;
    }
    case D3D8_VSDT_FLOAT2H:
        r[0] = fl_fast(p);
        r[1] = fl_fast(p + 4);
        r[3] = fl_fast(p + 8);
        break;
    default:
        break;
    }
    v[0] = r[0];
    v[1] = r[1];
    v[2] = r[2];
    v[3] = r[3];
}

// the types convert's switch had no loop of their own for before fetch3 (d3d8fetch3old: through element_fast's switch)
static bool rare_type(uint32_t type) {
    switch (type) {
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_SHORT3: case D3D8_VSDT_SHORT4: case D3D8_VSDT_NORMSHORT4:
    case D3D8_VSDT_PBYTE1: case D3D8_VSDT_PBYTE3: case D3D8_VSDT_FLOAT2H:
        return true;
    default:
        return false;
    }
}

#if defined(__wii__)
#define D3D8_PSQ 1
// ---- psqfetch: the integer types by quantized loads (wl/platform/wii/psq_wii.h, which gives the rules) -------------
// One function a type: its rows (the m vertices' element) in one asm statement, f0-f5 the work and f6-f13 the eight
// pairs of its table. The values element_fast makes, to the bit: a byte's float exact and times (1.0f / 255.0f) by one
// ps_mul (g_unorm8's product, folded at compile time under the same rounding to nearest); an int16's exact; a
// NORMSHORT's times (1.0f / 32767.0f) by one ps_mul, then below -1 made -1 (norm_bits). A component the type lacks is
// (0, 0, 0, 1)'s. The types whose one chain of dependent steps a vertex would stall the in-order FPU (SHORT1, SHORT2,
// NORMSHORT1, NORMSHORT2) take two vertices a turn, their steps interleaved; SHORT3/4 and NORMSHORT3/4 interleave their
// own two halves. Instructions a vertex, with the loop's: D3DCOLOR 11, PBYTE1/2 7, PBYTE3/4 9, SHORT1 9.5, SHORT2 11.5,
// SHORT3 19, SHORT4 21, NORMSHORT1 12.5, NORMSHORT2 14.5, NORMSHORT3 25, NORMSHORT4 27 (+5 with indices: the address)
#define D3D8_PSQ_OS ((int)(D3D8_REGS * 4 * sizeof(float))) // (one vertex's registers: psq_st's displacement takes 2 of them)
_Static_assert(D3D8_PSQ_OS + 8 < 2048, "psq_st's displacement is 12 bits, signed");

// f6 to f13 for the bytes: (0, 1), unused (3), the scale, PBYTE3's (b, 1) and PBYTE1's (b, 0) scale, unused
static const float g_psq_k_u8[16] __attribute__((aligned(8))) = {
    0.0f, 1.0f, 1.0f, 256.0f, 32768.0f, 32768.0f, 65536.0f, 65536.0f,
    1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f, 1.0f / 255.0f, 0.0f, 0.0f, 0.0f};
// for the int16: (0, 1), a byte pair's weights (1, 256), 32768 and 65536 (the sign's correction), the NORMSHORT scale,
// NORMSHORT3's (z, 1) scale, -1 (the clamp), (0, 0)
static const float g_psq_k_s16[16] __attribute__((aligned(8))) = {
    0.0f, 1.0f, 1.0f, 256.0f, 32768.0f, 32768.0f, 65536.0f, 65536.0f,
    1.0f / 32767.0f, 1.0f / 32767.0f, 1.0f / 32767.0f, 1.0f, -1.0f, -1.0f, 0.0f, 0.0f};

// the bytes' rows: lo (x, y) and hi (z, w) as named at each function below
#define D3D8_PSQ_COLOR(ra)                                                                                             \
    WL_PSQ_U8X2("0", "0", ra) WL_PSQ_U8X2("1", "2", ra) WL_PSQ_MUL("0", "0", "10") WL_PSQ_MUL("1", "1", "10")          \
        WL_PSQ_MERGE01("2", "1", "0") WL_PSQ_MERGE01("3", "0", "1") // (B, G), (R, A) -> (R, G), (B, A)
#define D3D8_PSQ_PBYTE1(ra) WL_PSQ_U8X1("0", "0", ra) WL_PSQ_MUL("2", "0", "12")
#define D3D8_PSQ_PBYTE2(ra) WL_PSQ_U8X2("0", "0", ra) WL_PSQ_MUL("2", "0", "10")
#define D3D8_PSQ_PBYTE3(ra)                                                                                            \
    WL_PSQ_U8X2("0", "0", ra) WL_PSQ_U8X1("1", "2", ra) WL_PSQ_MUL("2", "0", "10") WL_PSQ_MUL("3", "1", "11")
#define D3D8_PSQ_PBYTE4(ra)                                                                                            \
    WL_PSQ_U8X2("0", "0", ra) WL_PSQ_U8X2("1", "2", ra) WL_PSQ_MUL("2", "0", "10") WL_PSQ_MUL("3", "1", "10")

// the int16 rows: two at da(ra) into f2 (scratch f0, f1) and two at db(rb) into f5 (scratch f3, f4), interleaved
#define D3D8_PSQ_S2S2(ra, da, rb, db)                                                                                  \
    WL_PSQ_LE16X2_A("0", da, ra) WL_PSQ_LE16X2_B("1", da, ra) WL_PSQ_LE16X2_A("3", db, rb)                             \
        WL_PSQ_LE16X2_B("4", db, rb) WL_PSQ_LE16X2_C("2", "0", "1") WL_PSQ_LE16X2_C("5", "3", "4")                     \
            WL_PSQ_LE16X2_D("1", "0") WL_PSQ_LE16X2_D("4", "3") WL_PSQ_LE16X2_E("2", "1", "7")                         \
                WL_PSQ_LE16X2_E("5", "4", "7") WL_PSQ_FIX_A("1", "2", "8") WL_PSQ_FIX_A("4", "5", "8")                 \
                    WL_PSQ_FIX_B("0", "2", "9") WL_PSQ_FIX_B("3", "5", "9") WL_PSQ_FIX_C("2", "1", "0")                \
                        WL_PSQ_FIX_C("5", "4", "3")
// one at 0(ra) into f2 and one at 0(rb) into f5, each as (v, 0)
#define D3D8_PSQ_S1S1(ra, rb)                                                                                          \
    WL_PSQ_LE16X1_A("0", "0", ra) WL_PSQ_LE16X1_A("3", "0", rb) WL_PSQ_LE16X1_B("0", "7") WL_PSQ_LE16X1_B("3", "7")    \
        WL_PSQ_LE16X1_C("2", "0", "13") WL_PSQ_LE16X1_C("5", "3", "13") WL_PSQ_FIX_A("1", "2", "8")                    \
            WL_PSQ_FIX_A("4", "5", "8") WL_PSQ_FIX_B("0", "2", "9") WL_PSQ_FIX_B("3", "5", "9")                        \
                WL_PSQ_FIX_C("2", "1", "0") WL_PSQ_FIX_C("5", "4", "3")
// two at 0(ra) into f2 and the third at 4(ra) into f5 as (z, 1)
#define D3D8_PSQ_S2S1(ra)                                                                                              \
    WL_PSQ_LE16X2_A("0", "0", ra) WL_PSQ_LE16X2_B("1", "0", ra) WL_PSQ_LE16X1_A("3", "4", ra)                         \
        WL_PSQ_LE16X2_C("2", "0", "1") WL_PSQ_LE16X1_B("3", "7") WL_PSQ_LE16X2_D("1", "0")                             \
            WL_PSQ_LE16X1_C("5", "3", "6") WL_PSQ_LE16X2_E("2", "1", "7") WL_PSQ_FIX_A("4", "5", "8")                  \
                WL_PSQ_FIX_B("3", "5", "9") WL_PSQ_FIX_A("1", "2", "8") WL_PSQ_FIX_C("5", "4", "3")                    \
                    WL_PSQ_FIX_B("0", "2", "9") WL_PSQ_FIX_C("2", "1", "0")
// a row alone (an odd last vertex): two int16 at 0(ra), or one as (v, 0), into f2
#define D3D8_PSQ_S2(ra) WL_PSQ_LE16X2("2", "1", "0", "0", ra, "7", "8", "9")
#define D3D8_PSQ_S1(ra) WL_PSQ_LE16X1("2", "1", "0", "0", ra, "13", "7", "8", "9")
// NORMSHORT: f2 times f10 and f5 times kb (f10, or f11 for a (z, 1)), each made at least -1 (f12)
#define D3D8_PSQ_N2(kb)                                                                                                \
    WL_PSQ_MUL("2", "2", "10") WL_PSQ_MUL("5", "5", kb) WL_PSQ_CLAMP_A("1", "2", "12") WL_PSQ_CLAMP_A("4", "5", "12")  \
        WL_PSQ_CLAMP_B("2", "1", "12") WL_PSQ_CLAMP_B("5", "4", "12")
#define D3D8_PSQ_N1 WL_PSQ_MUL("2", "2", "10") WL_PSQ_CLAMP_A("1", "2", "12") WL_PSQ_CLAMP_B("2", "1", "12")

#define D3D8_PSQ_SHORT1X2(ra, rb) D3D8_PSQ_S1S1(ra, rb)
#define D3D8_PSQ_SHORT2X2(ra, rb) D3D8_PSQ_S2S2(ra, "0", rb, "0")
#define D3D8_PSQ_SHORT3(ra) D3D8_PSQ_S2S1(ra)
#define D3D8_PSQ_SHORT4(ra) D3D8_PSQ_S2S2(ra, "0", ra, "4")
#define D3D8_PSQ_NSHORT1X2(ra, rb) D3D8_PSQ_S1S1(ra, rb) D3D8_PSQ_N2("10")
#define D3D8_PSQ_NSHORT2X2(ra, rb) D3D8_PSQ_S2S2(ra, "0", rb, "0") D3D8_PSQ_N2("10")
#define D3D8_PSQ_NSHORT3(ra) D3D8_PSQ_S2S1(ra) D3D8_PSQ_N2("11")
#define D3D8_PSQ_NSHORT4(ra) D3D8_PSQ_S2S2(ra, "0", ra, "4") D3D8_PSQ_N2("10")
#define D3D8_PSQ_NSHORT1(ra) D3D8_PSQ_S1(ra) D3D8_PSQ_N1
#define D3D8_PSQ_NSHORT2(ra) D3D8_PSQ_S2(ra) D3D8_PSQ_N1

// m >= 1 rows from p, `s` apart (ix NULL) or at (ix[i] - f) strides, into o (one vertex's registers apart): a row a
// turn, or two (body2 into lo, hi and lo2, hi2; body1 for the odd last)
#define D3D8_PSQ_FN1(name, tab, body, lo, hi)                                                                          \
    static __attribute__((noinline)) void name(const uint8_t *p, uint32_t s, const uint32_t *ix, uint32_t f,          \
                                               uint32_t m, float *o) {                                                 \
        const uint8_t *a = p;                                                                                          \
                                                                                                                       \
        if (ix == NULL) {                                                                                              \
            __asm__ volatile(WL_PSQ_K8 WL_PSQ_ROWS1_SEQ(body("%[a]"), lo, hi)                                          \
                             : [a] "+b"(a), [o] "+b"(o)                                                                \
                             : [k] "b"(tab), [m] "r"(m), [s] "r"(s), [os] "i"(D3D8_PSQ_OS)                               \
                             : WL_PSQ_CLOBBERS);                                                                       \
        } else {                                                                                                       \
            __asm__ volatile(WL_PSQ_K8 WL_PSQ_ROWS1_IDX(body("%[a]"), lo, hi)                                          \
                             : [a] "=&b"(a), [o] "+b"(o), [ix] "+b"(ix)                                                \
                             : [k] "b"(tab), [m] "r"(m), [s] "r"(s), [f] "r"(f), [p] "r"(p), [os] "i"(D3D8_PSQ_OS)       \
                             : WL_PSQ_CLOBBERS);                                                                       \
        }                                                                                                              \
        (void)a;                                                                                                       \
    }
#define D3D8_PSQ_FN2(name, tab, body2, lo, hi, lo2, hi2, body1)                                                        \
    static __attribute__((noinline)) void name(const uint8_t *p, uint32_t s, const uint32_t *ix, uint32_t f,          \
                                               uint32_t m, float *o) {                                                 \
        const uint8_t *a = p, *b;                                                                                      \
        uint32_t n;                                                                                                    \
                                                                                                                       \
        if (ix == NULL) {                                                                                              \
            __asm__ volatile(WL_PSQ_K8 WL_PSQ_ROWS2_SEQ(body2("%[a]", "%[b]"), lo, hi, lo2, hi2, body1("%[a]"))        \
                             : [a] "+b"(a), [b] "=&b"(b), [n] "=&r"(n), [o] "+b"(o)                                    \
                             : [k] "b"(tab), [m] "r"(m), [s] "r"(s), [os] "i"(D3D8_PSQ_OS),                              \
                               [os8] "i"(D3D8_PSQ_OS + 8), [os2] "i"(2 * D3D8_PSQ_OS)                                  \
                             : WL_PSQ_CLOBBERS);                                                                       \
        } else {                                                                                                       \
            __asm__ volatile(WL_PSQ_K8 WL_PSQ_ROWS2_IDX(body2("%[a]", "%[b]"), lo, hi, lo2, hi2, body1("%[a]"))        \
                             : [a] "=&b"(a), [b] "=&b"(b), [n] "=&r"(n), [o] "+b"(o), [ix] "+b"(ix)                    \
                             : [k] "b"(tab), [m] "r"(m), [s] "r"(s), [f] "r"(f), [p] "r"(p), [os] "i"(D3D8_PSQ_OS),      \
                               [os8] "i"(D3D8_PSQ_OS + 8), [os2] "i"(2 * D3D8_PSQ_OS)                                  \
                             : WL_PSQ_CLOBBERS);                                                                       \
        }                                                                                                              \
        (void)a, (void)b, (void)n;                                                                                     \
    }

D3D8_PSQ_FN1(psq_d3dcolor, g_psq_k_u8, D3D8_PSQ_COLOR, "2", "3")
D3D8_PSQ_FN1(psq_pbyte1, g_psq_k_u8, D3D8_PSQ_PBYTE1, "2", "6")
D3D8_PSQ_FN1(psq_pbyte2, g_psq_k_u8, D3D8_PSQ_PBYTE2, "2", "6")
D3D8_PSQ_FN1(psq_pbyte3, g_psq_k_u8, D3D8_PSQ_PBYTE3, "2", "3")
D3D8_PSQ_FN1(psq_pbyte4, g_psq_k_u8, D3D8_PSQ_PBYTE4, "2", "3")
D3D8_PSQ_FN2(psq_short1, g_psq_k_s16, D3D8_PSQ_SHORT1X2, "2", "6", "5", "6", D3D8_PSQ_S1)
D3D8_PSQ_FN2(psq_short2, g_psq_k_s16, D3D8_PSQ_SHORT2X2, "2", "6", "5", "6", D3D8_PSQ_S2)
D3D8_PSQ_FN1(psq_short3, g_psq_k_s16, D3D8_PSQ_SHORT3, "2", "5")
D3D8_PSQ_FN1(psq_short4, g_psq_k_s16, D3D8_PSQ_SHORT4, "2", "5")
D3D8_PSQ_FN2(psq_nshort1, g_psq_k_s16, D3D8_PSQ_NSHORT1X2, "2", "6", "5", "6", D3D8_PSQ_NSHORT1)
D3D8_PSQ_FN2(psq_nshort2, g_psq_k_s16, D3D8_PSQ_NSHORT2X2, "2", "6", "5", "6", D3D8_PSQ_NSHORT2)
D3D8_PSQ_FN1(psq_nshort3, g_psq_k_s16, D3D8_PSQ_NSHORT3, "2", "5")
D3D8_PSQ_FN1(psq_nshort4, g_psq_k_s16, D3D8_PSQ_NSHORT4, "2", "5")

// convert's rows by the type's function above (m >= 1, o = vertex 0's register): false for a type it has none for
// (the floats, NORMPACKED3: no integer converted, or no field a quantized load reads)
static inline __attribute__((always_inline)) bool psq_convert(uint32_t type, const uint8_t *p, uint32_t s,
                                                              const uint32_t *ix, uint32_t f, uint32_t m, float *o) {
    switch (type) {
    case D3D8_VSDT_D3DCOLOR: psq_d3dcolor(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_PBYTE1: psq_pbyte1(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_PBYTE2: psq_pbyte2(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_PBYTE3: psq_pbyte3(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_PBYTE4: psq_pbyte4(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_SHORT1: psq_short1(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_SHORT2: psq_short2(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_SHORT3: psq_short3(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_SHORT4: psq_short4(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_NORMSHORT1: psq_nshort1(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_NORMSHORT2: psq_nshort2(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_NORMSHORT3: psq_nshort3(p, s, ix, f, m, o); return true;
    case D3D8_VSDT_NORMSHORT4: psq_nshort4(p, s, ix, f, m, o); return true;
    default: return false;
    }
}
#else
#define D3D8_PSQ 0
#endif

// ---- fetchexp: the floats and NORMPACKED3 of vertices in sequence, two a turn ---------------------------------------
// The words moved as they are (a float's bits, a table's float's bits: element_fast's values, to the bit), each read by
// the byte-reversed load's indexed form at an offset held in a register (the processor's lwbrx has no displacement
// form: GCC added each word's offset to the address first), the components the type lacks stored from registers
typedef uint32_t __attribute__((may_alias)) d3d8_vword;
enum { D3D8_VW = D3D8_REGS * 4 }; // (one vertex's registers, in words)

static inline uint32_t fx_opaque(uint32_t k) {
#if defined(__GNUC__)
    __asm__("" : "+r"(k)); // (not folded into the address: kept in a register across the loop)
#endif
    return k;
}

static inline const d3d8_vword *fx_opaque_ptr(const d3d8_vword *p) {
#if defined(__GNUC__)
    __asm__("" : "+b"(p)); // (a table's address in a register: its loads indexed, not each from the section's anchor)
#endif
    return p;
}

// FLOATn (n 1 to 4) of m vertices from p (`s` apart) into o (vertex 0's register): (x, 0, 0, 1) to (x, y, z, w)
static inline __attribute__((always_inline)) void rows_float(const uint8_t *p, uint32_t s, uint32_t m, d3d8_vword *o,
                                                             const uint32_t n) {
    const uint32_t k4 = fx_opaque(4u), k8 = fx_opaque(8u), k12 = fx_opaque(12u), s2 = 2u * s;
    const uint32_t zero = 0u, one = 0x3F800000u; // (0.0f's and 1.0f's bits)
    const uint8_t *q = p + s;
    uint32_t k;

    for (k = m >> 1; k != 0u; k--, p += s2, q += s2, o += 2u * D3D8_VW) {
        const uint32_t a0 = wl_rd_le32(p), a1 = n > 1u ? wl_rd_le32(p + k4) : zero;
        const uint32_t a2 = n > 2u ? wl_rd_le32(p + k8) : zero, a3 = n > 3u ? wl_rd_le32(p + k12) : one;
        const uint32_t b0 = wl_rd_le32(q), b1 = n > 1u ? wl_rd_le32(q + k4) : zero;
        const uint32_t b2 = n > 2u ? wl_rd_le32(q + k8) : zero, b3 = n > 3u ? wl_rd_le32(q + k12) : one;

        o[0] = a0, o[1] = a1, o[2] = a2, o[3] = a3;
        o[D3D8_VW] = b0, o[D3D8_VW + 1] = b1, o[D3D8_VW + 2] = b2, o[D3D8_VW + 3] = b3;
    }
    if (m & 1u) {
        const uint32_t a0 = wl_rd_le32(p), a1 = n > 1u ? wl_rd_le32(p + k4) : zero;
        const uint32_t a2 = n > 2u ? wl_rd_le32(p + k8) : zero, a3 = n > 3u ? wl_rd_le32(p + k12) : one;

        o[0] = a0, o[1] = a1, o[2] = a2, o[3] = a3;
    }
}

// NORMPACKED3 of m vertices from p (`s` apart) into o: g_packed's floats (element_fast's), w 1
static inline __attribute__((always_inline)) void rows_packed(const uint8_t *p, uint32_t s, uint32_t m,
                                                              d3d8_vword *o) {
    const d3d8_vword *const t = fx_opaque_ptr((const d3d8_vword *)(const void *)g_packed);
    const d3d8_vword *const tz = fx_opaque_ptr((const d3d8_vword *)(const void *)(g_packed + 2048));
    const uint32_t s2 = 2u * s, one = 0x3F800000u;
    const uint8_t *q = p + s;
    uint32_t k;

    for (k = m >> 1; k != 0u; k--, p += s2, q += s2, o += 2u * D3D8_VW) {
        const uint32_t a = wl_rd_le32(p), b = wl_rd_le32(q);
        const uint32_t a0 = t[a & 0x7FFu], a1 = t[(a >> 11) & 0x7FFu], a2 = tz[a >> 22];
        const uint32_t b0 = t[b & 0x7FFu], b1 = t[(b >> 11) & 0x7FFu], b2 = tz[b >> 22];

        o[0] = a0, o[1] = a1, o[2] = a2, o[3] = one;
        o[D3D8_VW] = b0, o[D3D8_VW + 1] = b1, o[D3D8_VW + 2] = b2, o[D3D8_VW + 3] = one;
    }
    if (m & 1u) {
        const uint32_t a = wl_rd_le32(p);
        const uint32_t a0 = t[a & 0x7FFu], a1 = t[(a >> 11) & 0x7FFu], a2 = tz[a >> 22];

        o[0] = a0, o[1] = a1, o[2] = a2, o[3] = one;
    }
}

// convert's rows by the loops above (fetchexp: vertices in sequence, the floats and NORMPACKED3): false for any other
static inline __attribute__((always_inline)) bool fx_convert(uint32_t type, const uint8_t *p, uint32_t s, uint32_t m,
                                                             float *o) {
    d3d8_vword *w = (d3d8_vword *)(void *)o;

    switch (type) {
    case D3D8_VSDT_FLOAT1: rows_float(p, s, m, w, 1u); return true;
    case D3D8_VSDT_FLOAT2: rows_float(p, s, m, w, 2u); return true;
    case D3D8_VSDT_FLOAT3: rows_float(p, s, m, w, 3u); return true;
    case D3D8_VSDT_FLOAT4: rows_float(p, s, m, w, 4u); return true;
    case D3D8_VSDT_NORMPACKED3: rows_packed(p, s, m, w); return true;
    default: return false;
    }
}

// m vertices' register `reg` (into v[i][reg]) from the bytes at p, vertex i's `stride` apart (idx NULL) or at
// (idx[i] - first) strides, the type's conversion inlined
static inline __attribute__((always_inline)) void convert(uint32_t type, const uint8_t *p, uint32_t stride,
                                                          const uint32_t *idx, uint32_t first, uint32_t m,
                                                          float (*v)[D3D8_REGS][4], uint32_t reg) {
    bool old = d3d8_draw_old();
    uint32_t i;

#if D3D8_PSQ
    // (psqfetch: not under d3d8psqold, nor under an older switch of the fetch: d3d8drawold's conversions, d3d8fetch3old's
    // rarer types through the whole switch)
    if (!g_psq_old && !old && !(g_fetch3_old && rare_type(type)) && m != 0 &&
        psq_convert(type, p, stride, idx, first, m, v[0][reg])) {
        return;
    }
#endif
    // (fetchexp: not under d3d8fetchexpold, nor d3d8drawold's conversions)
    if (!g_fetchexp_old && !old && idx == NULL && fx_convert(type, p, stride, m, v[0][reg])) {
        return;
    }
#define D3D8_CONVERT_AS(t, old)                                                                                    \
    if (idx == NULL) {                                                                                                 \
        for (i = 0; i < m; i++, p += stride) {                                                                         \
            element_fast(t, p, v[i][reg], old);                                                                        \
        }                                                                                                              \
    } else {                                                                                                           \
        for (i = 0; i < m; i++) {                                                                                      \
            element_fast(t, p + (size_t)(idx[i] - first) * stride, v[i][reg], old);                                    \
        }                                                                                                              \
    }
#define D3D8_CONVERT(t)                                                                                                \
    case t:                                                                                                            \
        D3D8_CONVERT_AS(t, false)                                                                                      \
        break;
// (an integer type: its old conversion under the switch d3d8drawold)
#define D3D8_CONVERT_INT(t)                                                                                            \
    case t:                                                                                                            \
        if (old) {                                                                                                     \
            D3D8_CONVERT_AS(t, true)                                                                                   \
        } else {                                                                                                       \
            D3D8_CONVERT_AS(t, false)                                                                                  \
        }                                                                                                              \
        break;
    // (fetch3: the rarer types each by a loop of its own too, a30's grass's PBYTE3 and SHORT1 among them; the switch
    // d3d8fetch3old: those through element_fast's whole switch at each vertex, as before)
    switch (g_fetch3_old && rare_type(type) ? 0u : type) {
    D3D8_CONVERT(D3D8_VSDT_FLOAT1)
    D3D8_CONVERT(D3D8_VSDT_FLOAT2)
    D3D8_CONVERT(D3D8_VSDT_FLOAT3)
    D3D8_CONVERT(D3D8_VSDT_FLOAT4)
    D3D8_CONVERT(D3D8_VSDT_D3DCOLOR)
    D3D8_CONVERT_INT(D3D8_VSDT_SHORT2)
    D3D8_CONVERT_INT(D3D8_VSDT_NORMSHORT1)
    D3D8_CONVERT_INT(D3D8_VSDT_NORMSHORT2)
    D3D8_CONVERT_INT(D3D8_VSDT_NORMSHORT3)
    D3D8_CONVERT_INT(D3D8_VSDT_NORMPACKED3)
    D3D8_CONVERT(D3D8_VSDT_PBYTE2)
    D3D8_CONVERT(D3D8_VSDT_PBYTE4)
    D3D8_CONVERT_INT(D3D8_VSDT_SHORT1)
    D3D8_CONVERT_INT(D3D8_VSDT_SHORT3)
    D3D8_CONVERT_INT(D3D8_VSDT_SHORT4)
    D3D8_CONVERT_INT(D3D8_VSDT_NORMSHORT4)
    D3D8_CONVERT(D3D8_VSDT_PBYTE1)
    D3D8_CONVERT(D3D8_VSDT_PBYTE3)
    D3D8_CONVERT(D3D8_VSDT_FLOAT2H)
    default:
        // (the rarer types through the whole switch)
        for (i = 0; i < m; i++) {
            element_fast(type, p + (size_t)(idx != NULL ? idx[i] - first : i) * stride, v[i][reg], old);
        }
        break;
    }
#undef D3D8_CONVERT_INT
#undef D3D8_CONVERT
#undef D3D8_CONVERT_AS
}

// every element in the declaration's order (fetch_draw's list when it is given none)
static const uint8_t g_els_all[D3D8_DECL_MAX] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
                                                 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};

// d3d8_fetch_draw's work; the elements of the registers `checked` (fetch3: a kept draw's, their ranges looked at when it
// was made and under the write watch since, in memory that stays the guest's) neither looked at again nor converted;
// only the elements els[0..n) (in the declaration's order) looked at, or every one (els NULL: fetchexp's lists, those
// a kept draw's plan leaves to the fetch, d3d8_fetch_draw_els)
static __attribute__((noinline)) bool fetch_draw(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t first, uint32_t span,
                                                  const uint32_t *idx, uint32_t m, uint32_t up_va, uint32_t up_stride,
                                                  uint32_t live, float (*v)[D3D8_REGS][4], uint32_t checked,
                                                  const uint8_t *els, uint32_t n) {
    const uint8_t *base[D3D8_DECL_MAX];
    uint32_t stride[D3D8_DECL_MAX], i, j, r, fill;

    if (m == 0 || span == 0) {
        return m == 0;
    }
    if (!g_packed_made) {
        packed_make();
    }
    if (els == NULL) {
        els = g_els_all;
        n = decl->count < D3D8_DECL_MAX ? decl->count : D3D8_DECL_MAX;
    }
    // each element's bytes for the span's vertices checked as one range (a range not all guest memory: false, and
    // the caller fetches vertex by vertex, which finds the vertex at fault)
    for (j = 0; j < n; j++) {
        const D3d8Element *e = &decl->el[i = els[j]];
        uint64_t at, bytes;
        uint32_t va;

        if (checked & (1u << e->reg)) {
            continue;
        }
        if (up_va != 0 && e->stream == 0) {
            va = up_va;
            stride[i] = up_stride;
        } else {
            va = dev->stream[e->stream].va;
            stride[i] = dev->stream[e->stream].stride;
        }
        at = (uint64_t)va + (uint64_t)first * stride[i] + e->offset;
        bytes = (uint64_t)(span - 1u) * stride[i] + type_bytes(e->type);
        if (va == 0 || at + bytes > 0x100000000ull) {
            return false;
        }
        base[i] = d3d8_guest(dev, (uint32_t)at, (uint32_t)bytes);
        if (base[i] == NULL) {
            return false;
        }
    }
    // the registers the draw reads that no element gives: the current values (SetVertexData*)
    fill = live & ~decl->regs & ((1u << D3D8_REGS) - 1u);
    for (r = 0; fill != 0; r++, fill >>= 1) {
        if (fill & 1u) {
            // (the value read once: the compiler cannot know the stores do not change it)
            const float c0 = dev->current[r][0], c1 = dev->current[r][1], c2 = dev->current[r][2];
            const float c3 = dev->current[r][3];

            for (i = 0; i < m; i++) {
                v[i][r][0] = c0;
                v[i][r][1] = c1;
                v[i][r][2] = c2;
                v[i][r][3] = c3;
            }
        }
    }
    // the elements the draw reads, in the declaration's order (a register given twice: the later one's)
    live &= ~checked;
    for (j = 0; j < n; j++) {
        i = els[j];
        if (live & (1u << decl->el[i].reg)) {
            convert(decl->el[i].type, base[i], stride[i], idx, first, m, v, decl->el[i].reg);
        }
    }
    return true;
}

bool d3d8_fetch_draw(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t first, uint32_t span, const uint32_t *idx,
                     uint32_t m, uint32_t up_va, uint32_t up_stride, uint32_t live, float (*v)[D3D8_REGS][4]) {
    return fetch_draw(dev, decl, first, span, idx, m, up_va, up_stride, live, v, 0u, NULL, 0u);
}

bool d3d8_fetch_draw_rest(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                          uint32_t kept, float (*v)[D3D8_REGS][4]) {
    return fetch_draw(dev, decl, lo, m, NULL, m, 0, 0, live, v, kept, NULL, 0u);
}

bool d3d8_fetch_draw_els(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                         const uint8_t *els, uint32_t n, float (*v)[D3D8_REGS][4]) {
    return fetch_draw(dev, decl, lo, m, NULL, m, 0, 0, live, v, 0u, els, n);
}

// ---- game-mc3 (wave fps12): the vertex format's stride (d3d8.h) ------------------------------------------------------
uint32_t wl_d3d8_vertex_stride(WlD3d8Device *dev) {
    return dev != NULL ? d3d8_decl_current(dev)->stride[0] : 0u;
}
