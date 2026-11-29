/* The zone load's texture work in native code.
 *
 * A zone change loads a few hundred textures, and FFXiMain builds each one's mip chain with the D3DX it links
 * statically: D3DXLoadSurfaceFromSurface (f_102d5b45 in 2026-11-02) per level, box-filtering the level above. Most
 * zone textures are DXT1 or DXT3, so D3DX's block encoder compresses every 4x4 block of every level again: the
 * colours dithered to 5:6:5, then OptimizeRGB's eight Newton steps for the two end points, all x87 code. Translated,
 * the encoder was 55-60% of a zone change's 0.7 s without a frame, and the game's normal maps (heights to ARGB
 * normals) another 16%.
 *
 * Here those functions are C, as wraps (recomp/meta/builds.json "wraps"):
 *   dxt_encode_rgb  D3DX's EncodeBC1: eax = the block's 16 colours (float r, g, b, a), [esp+4] the 8 bytes out,
 *                   [esp+8] nonzero for DXT1's colour key (alpha under 0.5); cdecl, returns 0.
 *   dxt_encode_bc2  D3DX's DXT3 block: (16 bytes out, colours), cdecl; the 4-bit alphas dithered, then EncodeBC1.
 *   tex_normal_map  the game's normal map, thiscall (record, D3DLOCKED_RECT*): the record's W x H heights (this
 *                   +0x34, +0x36) to one ARGB normal each, written W*H in a row from the rect's bits; ret 8.
 * The translation holds x87 values as doubles and rounds one to float where the code stores a dword (guest.h). The
 * C here rounds at the same points, in the same order, so its blocks and normals are the translation's, byte for
 * byte. FFXI_TEXLOAD=check runs both on every call and logs every difference; FFXI_TEXLOAD=0 keeps the translation.
 *
 * Two cases go back to the translation: an x87 precision control of 24 bits, under which the translation rounds
 * every result to float (the game thread runs at 53), and a block with a point a step and a half before the first
 * end point, where OptimizeRGB's step index goes negative and D3DX reads its stack below its step table.
 *
 * The encoder's helper f_102f38ff, called before each run of truncating conversions, leaves the caller's control
 * word in a global its callers reload ("d3dx_fpu_cw"): the word in the low half, the high half of ecx at the call
 * in the high half. The wraps leave the value the last call would have. */
#include "texload.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "runtime.h"

/* The translation never fuses a multiply and an add: neither may this. */
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

#if defined(FFXI_WRAP_DXT_ENCODE_RGB) && defined(FFXI_WRAP_DXT_ENCODE_BC2) && defined(FFXI_WRAP_TEX_NORMAL_MAP) &&                    \
    defined(FFXI_D3DX_FPU_CW)
#define HAVE_TEXLOAD 1
extern GuestFn rt_wrap_dxt_encode_rgb, rt_wrap_dxt_encode_bc2, rt_wrap_tex_normal_map;
extern const GuestFn rt_orig_dxt_encode_rgb, rt_orig_dxt_encode_bc2, rt_orig_tex_normal_map;

/* D3DX's float constants */
#define K31 0.0322580636f      /* 1/31 */
#define K63 0.0158730168f      /* 1/63 */
#define K15 0.0666666701f      /* 1/15 */
#define LUM_R 0.297036648f     /* luminance weights over green's: 0.2125/0.7154, 1, 0.0721/0.7154 */
#define LUM_B 0.100782782f
#define LUM_INV_R 3.36658812f  /* and their inverses */
#define LUM_INV_B 9.9223299f
#define THIRD 0.333333343f
#define TWO_THIRDS 0.666666687f
#define EPSILON 1.52587890625e-05f /* (0.25/64)^2 */
static const float PC3[3] = { 1.0f, 0.5f, 0.0f }, PD3[3] = { 0.0f, 0.5f, 1.0f };
static const float PC4[4] = { 1.0f, TWO_THIRDS, THIRD, 0.0f }, PD4[4] = { 0.0f, THIRD, TWO_THIRDS, 1.0f };
static const unsigned ORDER3[3] = { 0, 2, 1 }, ORDER4[4] = { 0, 2, 3, 1 };

typedef struct
{
    float r, g, b, a;
} Rgba;

enum
{
    DEFER, /* back to the translation */
    KEYED, /* every pixel under DXT1's key: f_102f38ff not called */
    FLAT,  /* both end points one 5:6:5 colour: its last call from Encode565 of the second */
    FULL   /* its last call with ecx 0 */
};

static int g_mode; /* 0 off, 1 on, 2 check */

static float F(double x) { return (float)x; }

/* fistp dword with the rounding control at truncate: out of range and NaN give the integer indefinite */
static int32_t trunc32(double x) { return x > -2147483649.0 && x < 2147483648.0 ? (int32_t)x : INT32_MIN; }

/* the translation computes in doubles unless the precision control is 24 bits */
static int x87_double(const Guest* g) { return ((g->fcw >> 8) & 3u) != 0; }

static void put_block(uint8_t out[8], uint16_t c0, uint16_t c1, uint32_t bits)
{
    memcpy(out, &c0, 2);
    memcpy(out + 2, &c1, 2);
    memcpy(out + 4, &bits, 4);
}

/* f_102f3941: clamped to [0, 1], to 5:6:5 (in a dword: a NaN's indefinite spills over) */
static uint32_t encode565(const float c[3])
{
    static const double scale[3] = { 31.0, 63.0, 31.0 };
    int32_t q[3];
    for (int k = 0; k < 3; k++)
    {
        float v = c[k] < 0.0f ? 0.0f : c[k] > 1.0f ? 1.0f : c[k];
        q[k] = trunc32(F(v * scale[k] + 0.5));
    }
    return ((uint32_t)q[0] << 6 | (uint32_t)q[1]) << 5 | (uint32_t)q[2];
}

/* f_102f37bf (the word's red from its low 16 bits, green and blue from the dword, as the original) */
static void decode565(uint32_t w, float c[3])
{
    c[0] = F((double)((w & 0xffffu) >> 11) * K31);
    c[1] = F((double)((w >> 5) & 0x3fu) * K63);
    c[2] = F((double)(w & 0x1fu) * K31);
}

/* f_102f3d40, OptimizeRGB: the end points x, y of the 16 points' axis. DEFER when a step index goes negative. */
static int optimize_rgb(const float pt[16][3], unsigned steps, float x[3], float y[3])
{
    const float *pc = steps == 3 ? PC3 : PC4, *pd = steps == 3 ? PD3 : PD4;
    float xr = LUM_R, xg = 1.0f, xb = LUM_B, yr = 0.0f, yg = 0.0f, yb = 0.0f;
    for (int i = 0; i < 16; i++)
    {
        const float* p = pt[i];
        if (p[0] < xr)
            xr = p[0];
        if (p[1] < xg)
            xg = p[1];
        if (p[2] < xb)
            xb = p[2];
        if (p[0] > yr)
            yr = p[0];
        if (yg < p[1])
            yg = p[1];
        if (p[2] > yb)
            yb = p[2];
    }
    float abr = F((double)yr - xr), abg = F((double)yg - xg);
    double abb = (double)yb - xb;
    double ab = abb * abb + (double)abg * abg;
    ab = ab + (double)abr * abr;
    float abf = F(ab);
    if (ab < (double)FLT_MIN)
        goto done;
    double inv = 1.0 / ab;
    float dr = F(abr * inv), dg = F(abg * inv), db = F(inv * abb);
    float mr = F(((double)yr + xr) * 0.5), mg = F(((double)yg + xg) * 0.5), mb = F(((double)yb + xb) * 0.5);
    /* the four diagonals' spread: the first summed in a double, the others in floats */
    double d0 = 0.0;
    float d1 = 0.0f, d2 = 0.0f, d3 = 0.0f;
    for (int i = 0; i < 16; i++)
    {
        const float* p = pt[i];
        float ptr = F(((double)p[0] - mr) * dr), ptg = F(((double)p[1] - mg) * dg);
        double ptb = ((double)p[2] - mb) * db;
        double f = ((double)ptg + ptb) + ptr;
        d0 = d0 + f * f;
        f = ((double)ptg + ptr) - ptb;
        d1 = F(f * f + d1);
        double rg = (double)ptr - ptg;
        f = rg + ptb;
        d2 = F(f * f + d2);
        f = rg - ptb;
        d3 = F(f * f + d3);
    }
    double best = d0;
    unsigned dir = 0;
    if (best < d1)
        best = d1, dir = 1;
    if (best < d2)
        best = d2, dir = 2;
    if (best < d3)
        best = d3, dir = 3;
    if (dir & 2)
    {
        float t = xg;
        xg = yg, yg = t;
    }
    if (dir & 1)
    {
        float t = xb;
        xb = yb, yb = t;
    }
    if (abf < 1.0f / 4096.0f)
        goto done;
    float last = F((double)(steps - 1));
    for (int iter = 0; iter < 8; iter++)
    {
        float s[4][3];
        for (unsigned k = 0; k < steps; k++)
        {
            s[k][0] = F((double)xr * pc[k] + (double)yr * pd[k]);
            s[k][1] = F((double)xg * pc[k] + (double)yg * pd[k]);
            s[k][2] = F((double)xb * pc[k] + (double)yb * pd[k]);
        }
        double vr = (double)yr - xr;
        float vg = F((double)yg - xg);
        double vb = (double)yb - xb;
        double len = vb * vb + (double)vg * vg;
        len = len + vr * vr;
        if (len < 1.0 / 4096.0)
            break;
        double scale = last / len;
        float dirr = F(scale * vr), dirg = F(vg * scale), dirb = F(scale * vb);
        float d2x = 0.0f, d2y = 0.0f, dxr = 0.0f, dxg = 0.0f, dxb = 0.0f, dyr = 0.0f, dyg = 0.0f, dyb = 0.0f;
        for (int i = 0; i < 16; i++)
        {
            const float* p = pt[i];
            double dot = ((double)p[1] - xg) * dirg + ((double)p[0] - xr) * dirr;
            dot = dot + ((double)p[2] - xb) * dirb;
            int32_t k;
            if (dot >= last)
                k = (int32_t)steps - 1;
            else if ((k = trunc32(F((double)F(dot) + 0.5))) < 0)
                return DEFER;
            double er = (double)s[k][0] - p[0];
            float eg = F((double)s[k][1] - p[1]);
            double eb = (double)s[k][2] - p[2];
            double fc = (double)pc[k] * 0.125, fd = (double)pd[k] * 0.125;
            d2x = F(fc * pc[k] + d2x);
            dxr = F(fc * er + dxr);
            dxg = F(fc * eg + dxg);
            dxb = F(fc * eb + dxb);
            d2y = F(fd * pd[k] + d2y);
            dyr = F(fd * er + dyr);
            dyg = F(eg * fd + dyg);
            dyb = F(fd * eb + dyb);
        }
        if (d2x > 0.0f)
        {
            double f = -1.0 / d2x;
            xr = F(dxr * f + xr), xg = F(dxg * f + xg), xb = F(f * dxb + xb);
        }
        if (d2y > 0.0f)
        {
            double f = -1.0 / d2y;
            yr = F(dyr * f + yr), yg = F(dyg * f + yg), yb = F(f * dyb + yb);
        }
        if ((double)dxr * dxr < EPSILON && (double)dxg * dxg < EPSILON && (double)dxb * dxb < EPSILON &&
            (double)dyr * dyr < EPSILON && (double)dyg * dyg < EPSILON && (double)dyb * dyb < EPSILON)
            break;
    }
done:
    x[0] = xr, x[1] = xg, x[2] = xb;
    y[0] = yr, y[1] = yg, y[2] = yb;
    return FULL;
}

/* Floyd-Steinberg onto the block's later pixels; the 1/16 share takes green and blue as rounded to float */
static void diffuse(float e[16][3], int i, double r, double g, double b, float g16, float b16)
{
    if ((i & 3) != 3)
    {
        e[i + 1][0] = F(r * 0.4375 + e[i + 1][0]);
        e[i + 1][1] = F(g * 0.4375 + e[i + 1][1]);
        e[i + 1][2] = F(b * 0.4375 + e[i + 1][2]);
    }
    if (i >= 12)
        return;
    if (i & 3)
    {
        e[i + 3][0] = F(r * 0.1875 + e[i + 3][0]);
        e[i + 3][1] = F(g * 0.1875 + e[i + 3][1]);
        e[i + 3][2] = F(b * 0.1875 + e[i + 3][2]);
    }
    e[i + 4][0] = F(r * 0.3125 + e[i + 4][0]);
    e[i + 4][1] = F(g * 0.3125 + e[i + 4][1]);
    e[i + 4][2] = F(b * 0.3125 + e[i + 4][2]);
    if ((i & 3) != 3)
    {
        e[i + 5][0] = F(r * 0.0625 + e[i + 5][0]);
        e[i + 5][1] = F(g16 * 0.0625 + e[i + 5][1]);
        e[i + 5][2] = F(b16 * 0.0625 + e[i + 5][2]);
    }
}

/* f_102f42ab, EncodeBC1 (the luminance's green weight is 1: its products are left out) */
static int encode_rgb(const Rgba pt[16], int key, uint8_t out[8])
{
    unsigned steps = 4;
    if (key)
    {
        unsigned n = 0;
        for (int i = 0; i < 16; i++)
            n += pt[i].a < 0.5f;
        if (n == 16)
        {
            put_block(out, 0x0000, 0xffff, 0xffffffffu);
            return KEYED;
        }
        steps = n ? 3 : 4;
    }
    /* to 5:6:5 with the error diffused, weighted by luminance */
    float err[16][3], q[16][3];
    memset(err, 0, sizeof err);
    for (int i = 0; i < 16; i++)
    {
        float cr = F((double)err[i][0] + pt[i].r), cg = F((double)pt[i].g + err[i][1]), cb = F((double)err[i][2] + pt[i].b);
        float qr = F((double)trunc32(F(cr * 31.0 + 0.5)) * K31);
        float qg = F((double)trunc32(F(cg * 63.0 + 0.5)) * K63);
        double qb = (double)trunc32(F(cb * 31.0 + 0.5)) * K31;
        double eg = (double)cg - qg, eb = (double)cb - qb;
        diffuse(err, i, (double)cr - qr, eg, eb, F(eg), F(eb));
        q[i][0] = F(qr * (double)LUM_R), q[i][1] = qg, q[i][2] = F(qb * LUM_B);
    }
    float a[3], b[3];
    if (optimize_rgb(q, steps, a, b) == DEFER)
        return DEFER;
    float c[3] = { F(a[0] * (double)LUM_INV_R), a[1], F(a[2] * (double)LUM_INV_B) };
    float d[3] = { F(b[0] * (double)LUM_INV_R), b[1], F(b[2] * (double)LUM_INV_B) };
    uint32_t wa = encode565(c), wb = encode565(d);
    if (steps == 4 && (uint16_t)wa == (uint16_t)wb)
    {
        put_block(out, (uint16_t)wa, (uint16_t)wb, 0);
        return FLAT;
    }
    decode565(wa, c);
    decode565(wb, d);
    float ea[3] = { F(c[0] * (double)LUM_R), c[1], F(c[2] * (double)LUM_B) };
    float eb[3] = { F(d[0] * (double)LUM_R), d[1], F(d[2] * (double)LUM_B) };
    /* the steps between the end points, in the order DXT1 numbers them */
    float s[4][3];
    uint16_t c0 = (uint16_t)wa, c1 = (uint16_t)wb;
    if ((steps == 3) != ((uint16_t)wa <= (uint16_t)wb))
    {
        c0 = (uint16_t)wb, c1 = (uint16_t)wa;
        memcpy(s[0], eb, sizeof s[0]), memcpy(s[1], ea, sizeof s[1]);
    }
    else
        memcpy(s[0], ea, sizeof s[0]), memcpy(s[1], eb, sizeof s[1]);
    double v[3] = { (double)s[1][0] - s[0][0], (double)s[1][1] - s[0][1], (double)s[1][2] - s[0][2] };
    const unsigned* order = steps == 3 ? ORDER3 : ORDER4;
    for (int k = 0; k < 3; k++)
        if (steps == 3)
            s[2][k] = F(0.5 * v[k] + s[0][k]);
        else
        {
            s[2][k] = F((double)THIRD * v[k] + s[0][k]);
            s[3][k] = F(v[k] * TWO_THIRDS + s[0][k]);
        }
    float last = F((double)(steps - 1)), vr = F(v[0]), vb = F(v[2]);
    double scale = 0.0;
    if (c0 != c1)
    {
        double len = (double)vb * vb + v[1] * v[1];
        scale = last / (len + (double)vr * vr);
    }
    float dir[3] = { F(vr * scale), F(scale * v[1]), F(scale * vb) };
    /* each pixel to its nearest step, the error diffused again */
    uint32_t bits = 0;
    memset(err, 0, sizeof err);
    for (int i = 0; i < 16; i++)
    {
        if (steps == 3 && pt[i].a < 0.5f)
        {
            bits = bits >> 2 | 0xc0000000u;
            continue;
        }
        float cr = F((double)LUM_R * pt[i].r + err[i][0]), cg = F((double)pt[i].g + err[i][1]),
              cb = F((double)LUM_B * pt[i].b + err[i][2]);
        double dot = ((double)cr - s[0][0]) * dir[0] + ((double)cb - s[0][2]) * dir[2];
        dot = dot + ((double)cg - s[0][1]) * dir[1];
        unsigned k;
        if (dot <= 0.0)
            k = 0;
        else if (dot >= last)
            k = 1;
        else
        {
            int32_t j = trunc32(F(dot + 0.5));
            if (j < 0) /* a NaN */
                return DEFER;
            k = order[j];
        }
        bits = bits >> 2 | (uint32_t)k << 30;
        double eg = (double)cg - s[k][1];
        float ebf = F((double)cb - s[k][2]);
        diffuse(err, i, (double)cr - s[k][0], eg, ebf, F(eg), ebf);
    }
    put_block(out, c0, c1, bits);
    return FULL;
}

/* f_102f4dc4: DXT3's alphas, 4 bits each with the error diffused along the block, then its colours */
static int encode_bc2(const Rgba pt[16], uint8_t out[16])
{
    uint32_t bits[2] = { 0, 0 };
    float err[16] = { 0 };
    for (int i = 0; i < 16; i++)
    {
        double a = (double)err[i] + pt[i].a;
        float af = F(a);
        int32_t u = trunc32(F(a * 15.0 + 0.5));
        bits[i >> 3] = bits[i >> 3] >> 4 | (uint32_t)u << 28;
        double e = (double)af - (u < 0 ? (double)u + 4294967296.0 : (double)u) * K15;
        if ((i & 3) != 3)
            err[i + 1] = F(0.4375 * e + err[i + 1]);
        if (i < 12)
        {
            if (i & 3)
                err[i + 3] = F(0.1875 * e + err[i + 3]);
            err[i + 4] = F(0.3125 * e + err[i + 4]);
            if ((i & 3) != 3)
                err[i + 5] = F(e * 0.0625 + err[i + 5]);
        }
    }
    memcpy(out, bits, 8);
    return encode_rgb(pt, 0, out + 8);
}

/* f_1001e0a0: a Sobel filter over the heights, wrapping at the edges, to a normal (x, y, z) in the red, green and
 * blue bytes. W and H are powers of two: the offsets wrap with W - 1 and W * H - 1. */
static void normal_map(uint32_t heights, int32_t w, int32_t h, uint8_t* out)
{
    uint32_t mask = (uint32_t)w * (uint32_t)h - 1u, wm = (uint32_t)w - 1u;
    uint32_t cur = heights, prev = (uint32_t)-w;
    for (int32_t row = 0; row < h; row++, prev += (uint32_t)w, cur += (uint32_t)w)
    {
        uint32_t p = heights + (prev & mask), n = heights + ((cur - heights + (uint32_t)w) & mask);
        for (uint32_t x = 0; x < (uint32_t)w; x++, out += 4)
        {
            uint32_t xm = (x - 1u) & wm, xp = (x + 1u) & wm;
            int32_t pm = rd8(p + xm), pp = rd8(p + xp), nm = rd8(n + xm), np = rd8(n + xp);
            int32_t dy = (rd8(p + x) - rd8(n + x)) * 2 - np - nm + pp + pm;
            int32_t dx = (rd8(cur + xm) - rd8(cur + xp)) * 2 - pp - np + pm + nm;
            uint32_t len2 = (uint32_t)dx * (uint32_t)dx + (uint32_t)dy * (uint32_t)dy + 0xfe01u;
            uint32_t r = 0, g = 0, b = 0x80;
            if (len2)
            {
                double k = 127.0 / sqrt((double)len2);
                r = (uint32_t)(int64_t)(dy * k) + 0x80u;
                g = (uint32_t)(int64_t)(dx * k) + 0x80u;
                b = 0x80u - (uint32_t)(int64_t)(k * -255.0);
            }
            uint32_t v = (r << 8 | g) << 8 | b;
            memcpy(out, &v, 4);
        }
    }
}

/* FFXI_TEXLOAD=check: counts per wrap, logged when a burst of calls (a zone change) ends */
typedef struct
{
    const char* name;
    unsigned calls, differ, deferred;
    uint64_t native_ns, orig_ns;
} Tally;
static Tally g_tally[3] = { { "dxt_encode_rgb" }, { "dxt_encode_bc2" }, { "tex_normal_map" } };
static uint64_t g_last_ns;

static void tally_flush(uint64_t now)
{
    if (now - g_last_ns > 500000000ull)
        for (int i = 0; i < 3; i++)
        {
            Tally* t = &g_tally[i];
            if (t->calls)
                rt_log("[texload] check: %s %u calls, %u differ, %u deferred; translation %.1f ms, native %.1f ms\n",
                    t->name, t->calls, t->differ, t->deferred, t->orig_ns / 1e6, t->native_ns / 1e6);
            t->calls = t->differ = t->deferred = 0;
            t->native_ns = t->orig_ns = 0;
        }
    g_last_ns = now;
}

/* the dword f_102f38ff left in d3dx_fpu_cw: ecx's high half over the control word */
static void put_fpu_cw(const Guest* g, uint32_t ecx) { wr32(FFXI_D3DX_FPU_CW + RD, (ecx & 0xffff0000u) | g->fcw); }

/* after EncodeBC1 entered with esp = sp */
static void fpu_cw_after(const Guest* g, int path, uint32_t sp)
{
    if (path == FLAT)
        put_fpu_cw(g, sp - 0x3c); /* Encode565's ecx: EncodeBC1's ebp (sp - 0x74) + 0x38 */
    else if (path == FULL)
        put_fpu_cw(g, 0);
}

/* Runs the original after the native result was made, compares the guest's bytes and d3dx_fpu_cw with it. */
static void check(Guest* g, Tally* t, GuestFn orig, uint32_t out, const void* mine, size_t size, int path, uint32_t cw,
    uint64_t native_ns)
{
    uint64_t t0 = rt_monotonic_ns();
    orig(g);
    uint64_t t1 = rt_monotonic_ns();
    t->calls++;
    t->native_ns += native_ns;
    t->orig_ns += t1 - t0;
    if (path == DEFER)
    {
        t->deferred++;
        return;
    }
    if (!memcmp(GUEST_PTR(out), mine, size) && rd32(FFXI_D3DX_FPU_CW + RD) == cw)
        return;
    if (t->differ++ < 20)
    {
        const uint8_t *a = GUEST_PTR(out), *b = mine;
        size_t i = 0;
        while (i < size && a[i] == b[i])
            i++;
        rt_log("[texload] check: %s differs at byte %u of %u (translation %02x, native %02x); fpu cw %08x, native %08x\n",
            t->name, (unsigned)i, (unsigned)size, i < size ? a[i] : 0, i < size ? b[i] : 0, rd32(FFXI_D3DX_FPU_CW + RD), cw);
    }
}

/* both encoders: EncodeBC1 runs with esp at sp */
static void wrap_block(Guest* g, int bc2, uint32_t out, uint32_t colours, int key, uint32_t sp)
{
    Tally* t = &g_tally[bc2];
    GuestFn orig = bc2 ? rt_orig_dxt_encode_bc2 : rt_orig_dxt_encode_rgb;
    uint8_t mine[16];
    size_t size = bc2 ? 16 : 8;
    uint64_t t0 = g_mode == 2 ? rt_monotonic_ns() : 0;
    Rgba pt[16];
    memcpy(pt, GUEST_PTR(colours), sizeof pt);
    int path = !x87_double(g) ? DEFER : bc2 ? encode_bc2(pt, mine) : encode_rgb(pt, key, mine);
    if (g_mode == 2)
    {
        uint64_t now = rt_monotonic_ns();
        tally_flush(now);
        uint32_t before = rd32(FFXI_D3DX_FPU_CW + RD);
        fpu_cw_after(g, path, sp);
        uint32_t cw = rd32(FFXI_D3DX_FPU_CW + RD);
        wr32(FFXI_D3DX_FPU_CW + RD, before);
        check(g, t, orig, out, mine, size, path, cw, now - t0);
        return;
    }
    if (path == DEFER)
    {
        orig(g);
        return;
    }
    memcpy(GUEST_PTR(out), mine, size);
    fpu_cw_after(g, path, sp);
    rt_return(g, 0, 0);
}

static void dxt_encode_rgb(Guest* g) { wrap_block(g, 0, rt_arg(g, 0), g->eax, rt_arg(g, 1) != 0, g->esp); }
/* EncodeBC1 from it runs 0x6c below its own entry */
static void dxt_encode_bc2(Guest* g) { wrap_block(g, 1, rt_arg(g, 0), rt_arg(g, 1), 0, g->esp - 0x6c); }

static void tex_normal_map(Guest* g)
{
    int32_t w = (int16_t)rd16(g->ecx + 0x34), h = (int16_t)rd16(g->ecx + 0x36);
    uint32_t heights = rd32(rt_arg(g, 0) + 0x20), out = rd32(rt_arg(g, 1) + 4);
    if (!x87_double(g))
    {
        rt_orig_tex_normal_map(g);
        return;
    }
    size_t size = (size_t)w * (size_t)h * 4;
    if (g_mode == 2)
    {
        uint64_t t0 = rt_monotonic_ns();
        uint8_t* mine = malloc(size);
        normal_map(heights, w, h, mine);
        uint64_t now = rt_monotonic_ns();
        tally_flush(now);
        check(g, &g_tally[2], rt_orig_tex_normal_map, out, mine, size, FULL, rd32(FFXI_D3DX_FPU_CW + RD), now - t0);
        free(mine);
        return;
    }
    normal_map(heights, w, h, GUEST_PTR(out));
    rt_return(g, (uint32_t)w, 8);
}
#endif

void texload_setup(void)
{
#if HAVE_TEXLOAD
    const char* s = getenv("FFXI_TEXLOAD");
    g_mode = !s ? 1 : !strcmp(s, "check") ? 2 : strcmp(s, "0") != 0;
    if (!g_mode)
        return;
    rt_wrap_dxt_encode_rgb = dxt_encode_rgb;
    rt_wrap_dxt_encode_bc2 = dxt_encode_bc2;
    rt_wrap_tex_normal_map = tex_normal_map;
    if (g_mode == 2)
        rt_log("[texload] check: the translation and the native encoder and normal maps run side by side\n");
#else
    rt_log("[texload] build %s has no native texture encoder; the translation runs\n", FFXI_BUILD);
#endif
}
