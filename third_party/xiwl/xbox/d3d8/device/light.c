// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the fixed function's vertex work beyond the transform: vertex blending, lighting, and the
// texture coordinates (generated or the vertex's, the texture transform). Direct3D 8's rules (the D3D8 SDK's
// "Mathematics of Lighting", "Vertex Blending", "Texture Coordinate Processing"; the values XDK 3911
// D3D8Types.h's: D3DLIGHT_*, D3DMCS_*, D3DVBF_*, D3DTSS_TCI_*, D3DTTFF_*), in camera space (world x view).
//  - Vertex blending (D3DRS_VERTEXBLEND: 1, 3, 5 weights for 2, 3, 4 matrices, the last 1 minus the others; the
//    Xbox's 2, 4, 6 as many weights as matrices): positions and normals blended by WORLD..WORLD3 on the processor,
//    then written back in WORLD's object space, so the draw goes on as an unblended one (GX's transform unit or
//    the processor's).
//  - Lighting: GX's lights when they give the same (the transform unit's draw, directional lights only, at most
//    eight (vcolit; five before), no specular, the material's colours rather than the vertex's, each light's colour
//    times the material's within 0..1): channel COLOR0 lit, its ambient Me + Ma (Ga + sum La), each light Md Ld, the
//    material register white with the material's alpha. vcolit: the diffuse and ambient both the vertex's colour 0
//    (the emissive the material's, zero) COLOR0's material the vertex's colour (GX_SRC_VTX), its ambient Ga + sum
//    La, each light Ld, the alpha the vertex's: exact while that sum stays within 1 (GX clamps it before the vertex's
//    colour multiplies it, Direct3D after). lightheadroom (gx_lights): a light past 1 split into lights within 1 (the
//    material's colours), or vcolit's values at half and colour 0 doubled by the TEV where exact at every pixel. (xi
//    crowdlit) pointlit: a point light GX's too (its distance attenuation GX's, in GX's eye space made the camera's:
//    d3d8_ff_eye), Direct3D's range and a light's ambient from the draw's box within a tolerance; lightbound:
//    vcolit's bound of the sum by the lights' directions; the processor's reasons counted. Else
//    the processor lights each vertex (points with
//    their range and attenuation, spots with their cone, specular by the half vector, LOCALVIEWER, the
//    material sources) into its diffuse and specular colours (logged once).
//  - Texture coordinates: D3DTSS_TCI_CAMERASPACENORMAL, CAMERASPACEPOSITION, CAMERASPACEREFLECTIONVECTOR (R = 2
//    (E.N) N - E, E toward the eye), OBJECT (the position as sent) and SPHERE (OpenGL's sphere map of the
//    reflection vector, z toward the eye, logged once) made per vertex, then the texture transform
//    (D3DTTFF_COUNTn: the vector by D3DTS_TEXTUREn; PROJECTED's divide not made, counted).
#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "xbox/d3d8/device/d3d8_internal.h"

enum { D3D8_LIGHT_POINT = 1, D3D8_LIGHT_SPOT = 2, D3D8_LIGHT_DIRECTIONAL = 3 };
enum { D3D8_MCS_MATERIAL = 0, D3D8_MCS_COLOR1 = 1, D3D8_MCS_COLOR2 = 2 };
enum {
    D3D8_TCI_CAMERASPACENORMAL = 0x10000, D3D8_TCI_CAMERASPACEPOSITION = 0x20000,
    D3D8_TCI_CAMERASPACEREFLECTIONVECTOR = 0x30000, D3D8_TCI_OBJECT = 0x40000, D3D8_TCI_SPHERE = 0x50000
};

// ---- matrices (row-major, row vectors: v' = v M) -----------------------------------------------------------

static void mul4(const float *a, const float *b, float *out) {
    float t[16];
    unsigned r, c;

    for (r = 0; r < 4; r++) {
        for (c = 0; c < 4; c++) {
            t[4 * r + c] = a[4 * r] * b[c] + a[4 * r + 1] * b[4 + c] + a[4 * r + 2] * b[8 + c] + a[4 * r + 3] * b[12 + c];
        }
    }
    memcpy(out, t, sizeof t);
}

static void upper3(const float *m, float *out) {
    unsigned r, c;

    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) {
            out[3 * r + c] = m[4 * r + c];
        }
    }
}

static bool inverse3(const float *m, float *out) {
    float c0 = m[4] * m[8] - m[5] * m[7], c1 = m[5] * m[6] - m[3] * m[8], c2 = m[3] * m[7] - m[4] * m[6];
    float det = m[0] * c0 + m[1] * c1 + m[2] * c2, k;

    if (!(fabsf(det) > 1e-30f)) {
        return false;
    }
    k = 1.0f / det;
    out[0] = c0 * k;
    out[1] = (m[2] * m[7] - m[1] * m[8]) * k;
    out[2] = (m[1] * m[5] - m[2] * m[4]) * k;
    out[3] = c1 * k;
    out[4] = (m[0] * m[8] - m[2] * m[6]) * k;
    out[5] = (m[2] * m[3] - m[0] * m[5]) * k;
    out[6] = c2 * k;
    out[7] = (m[1] * m[6] - m[0] * m[7]) * k;
    out[8] = (m[0] * m[4] - m[1] * m[3]) * k;
    return true;
}

static void transpose3(const float *m, float *out) {
    float t[9];
    unsigned r, c;

    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) {
            t[3 * r + c] = m[3 * c + r];
        }
    }
    memcpy(out, t, sizeof t);
}

// the normals' matrix of m (row vectors: n' = n (m3^-1)^T), m3 itself when it has no inverse
static void normal_matrix(const float *m, float *out) {
    float m3[9], inv[9];

    upper3(m, m3);
    if (inverse3(m3, inv)) {
        transpose3(inv, out);
    } else {
        memcpy(out, m3, sizeof m3);
    }
}

// an affine matrix's inverse (its 3x3 inverted, the translation moved back); false: none
static bool inverse_affine(const float *m, float *out) {
    float m3[9], inv[9];
    unsigned r, c;

    upper3(m, m3);
    if (!inverse3(m3, inv)) {
        return false;
    }
    memset(out, 0, 16u * sizeof(float));
    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) {
            out[4 * r + c] = inv[3 * r + c];
        }
    }
    for (c = 0; c < 3; c++) {
        out[12 + c] = -(m[12] * inv[c] + m[13] * inv[3 + c] + m[14] * inv[6 + c]);
    }
    out[15] = 1.0f;
    return true;
}

static void point(const float *p, const float *m, float *out) {
    unsigned c;

    for (c = 0; c < 3; c++) {
        out[c] = p[0] * m[c] + p[1] * m[4 + c] + p[2] * m[8 + c] + m[12 + c];
    }
}

static void vec3(const float *v, const float *m9, float *out) {
    float t[3];
    unsigned c;

    for (c = 0; c < 3; c++) {
        t[c] = v[0] * m9[c] + v[1] * m9[3 + c] + v[2] * m9[6 + c];
    }
    memcpy(out, t, sizeof t);
}

static float dot3(const float *a, const float *b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void normalize3(float *v) {
    float l = sqrtf(dot3(v, v));

    if (l > 1e-30f) {
        v[0] /= l;
        v[1] /= l;
        v[2] /= l;
    }
}

static bool has_reg(const D3d8Decl *decl, uint32_t reg) {
    return (decl->regs & (1u << reg)) != 0;
}

// ---- vertex blending ----------------------------------------------------------------------------------

static void blend(WlD3d8Device *dev, uint32_t m) {
    uint32_t vb = dev->rs[WL_D3D8_RS_VERTEXBLEND], mats, i, k;
    bool implicit = (vb & 1u) != 0;
    float inv0[16], w0n[9], nm[4][9];

    if (vb == 0 || vb > 6u) {
        if (vb != 0) {
            d3d8_unsupported(dev, D3D8_UNS_VERTEX_BLEND, vb);
        }
        return;
    }
    mats = implicit ? (vb + 3u) / 2u : vb / 2u + 1u;
    if (!inverse_affine(dev->transform[6], inv0)) {
        d3d8_unsupported(dev, D3D8_UNS_VERTEX_BLEND, 0x100u | vb);
        return;
    }
    for (k = 0; k < mats; k++) {
        normal_matrix(dev->transform[6 + k], nm[k]);
    }
    upper3(dev->transform[6], w0n);
    transpose3(w0n, w0n); // (back into WORLD's object space: n_w (W0_3)^T, as WORLD's normals' matrix undoes)
    for (i = 0; i < m; i++) {
        float (*in)[4] = dev->inputs[i];
        float pw[4] = {0, 0, 0, 0}, nw[3] = {0, 0, 0}, rest = 1.0f;

        for (k = 0; k < mats; k++) {
            const float *w = dev->transform[6 + k];
            float wt = implicit && k + 1u == mats ? rest : in[D3D8_VSDE_BLENDWEIGHT][k], p[3], n[3];

            rest -= wt;
            point(in[D3D8_VSDE_POSITION], w, p);
            vec3(in[D3D8_VSDE_NORMAL], nm[k], n);
            pw[0] += wt * p[0];
            pw[1] += wt * p[1];
            pw[2] += wt * p[2];
            pw[3] += wt * (w[3] * in[D3D8_VSDE_POSITION][0] + w[7] * in[D3D8_VSDE_POSITION][1] +
                           w[11] * in[D3D8_VSDE_POSITION][2] + w[15]);
            nw[0] += wt * n[0];
            nw[1] += wt * n[1];
            nw[2] += wt * n[2];
        }
        if (fabsf(pw[3]) > 1e-20f) {
            // (the blend's w divided out: the same point once projected)
            pw[0] /= pw[3];
            pw[1] /= pw[3];
            pw[2] /= pw[3];
        }
        point(pw, inv0, in[D3D8_VSDE_POSITION]);
        in[D3D8_VSDE_POSITION][3] = 1.0f;
        vec3(nw, w0n, in[D3D8_VSDE_NORMAL]);
    }
}

// ---- lighting -----------------------------------------------------------------------------------------

// vcolit: GX's lights for a material whose diffuse and ambient are the vertex's colour 0 (and the emissive zero), and
// for up to eight directional lights. "d3d8vcolitold" (WL_XB_D3D8VCOLITOLD=1): such draws lit by the processor, at most
// five lights GX's, as before.
static bool g_vcolit_old; // (the switch d3d8vcolitold: wl_d3d8_set_vcolit_old)

void wl_d3d8_set_vcolit_old(bool on) {
    if (on && !g_vcolit_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a vertex's colour as the material, more than five lights: the "
                           "processor's (d3d8vcolitold)");
    }
    g_vcolit_old = on;
}

static void argb_floats(uint32_t argb, float *out) {
    out[0] = (float)((argb >> 16) & 0xFFu) / 255.0f;
    out[1] = (float)((argb >> 8) & 0xFFu) / 255.0f;
    out[2] = (float)(argb & 0xFFu) / 255.0f;
    out[3] = (float)(argb >> 24) / 255.0f;
}

// a material colour by its source (D3DMCS_*): the material's, or the vertex's colour when it has it
static const float *source(const WlD3d8Device *dev, const D3d8Decl *decl, const float (*in)[4], WlD3d8Rs rs,
                           const float *material) {
    uint32_t s = dev->rs[WL_D3D8_RS_COLORVERTEX] != 0 ? dev->rs[rs] : D3D8_MCS_MATERIAL;

    if (s == D3D8_MCS_COLOR1 && has_reg(decl, D3D8_VSDE_DIFFUSE)) {
        return in[D3D8_VSDE_DIFFUSE];
    }
    if (s == D3D8_MCS_COLOR2 && has_reg(decl, D3D8_VSDE_SPECULAR)) {
        return in[D3D8_VSDE_SPECULAR];
    }
    return material;
}

// the camera-space light of each enabled light (direction toward the light for a directional one)
typedef struct Lamp {
    const WlD3d8Light *l;
    float pos[3], dir[3]; // camera space: a point's position; the direction it shines (unit)
    float cos_theta, cos_phi;
} Lamp;

// (xi lightcache, CATALOG M1) a lamp's camera-space numbers made once for a light's and the VIEW's generation: the
// light's position and direction through the view, the direction unit, the cone's cosines. wl_d3d8_set_lightcache.
static bool lc_on, lc_dry;
static struct { uint64_t lamps, kept, mismatches; } lc_stats;

void wl_d3d8_set_lightcache(bool on, bool dry) {
    lc_dry = dry;
    lc_on = on || dry;
}
bool wl_d3d8_get_lightcache(void) {
    return lc_on;
}
void wl_d3d8_lightcache_stats(uint64_t out[3]) {
    out[0] = lc_stats.lamps, out[1] = lc_stats.kept, out[2] = lc_stats.mismatches;
}
void wl_d3d8_lightcache_reset(void) {
    memset(&lc_stats, 0, sizeof lc_stats);
}

static void lamp_derive(const WlD3d8Light *l, const float *view, const float *v3, Lamp *a) {
    point(l->position, view, a->pos);
    vec3(l->direction, v3, a->dir);
    normalize3(a->dir);
    a->cos_theta = cosf(l->theta * 0.5f);
    a->cos_phi = cosf(l->phi * 0.5f);
}

static uint32_t lamps_of(WlD3d8Device *dev, Lamp *lamps) {
    const float *view = dev->transform[0];
    float v3[9];
    uint32_t i, n = 0;

    upper3(view, v3);
    for (i = 0; i < 8u; i++) {
        const WlD3d8Light *l = &dev->lights[i];
        Lamp *a = &lamps[n];

        if (!(dev->lights_on & (1u << i)) || l->type < D3D8_LIGHT_POINT || l->type > D3D8_LIGHT_DIRECTIONAL) {
            continue;
        }
        a->l = l;
        if (lc_on) {
            __typeof__(dev->lamp_kept[0]) *k = &dev->lamp_kept[i];
            bool hit = k->ok && k->view_gen == dev->view_gen && k->light_gen == dev->light_gen[i];

            if (!hit) {
                lamp_derive(l, view, v3, a);
                memcpy(k->pos, a->pos, sizeof k->pos);
                memcpy(k->dir, a->dir, sizeof k->dir);
                k->cos_theta = a->cos_theta, k->cos_phi = a->cos_phi;
                k->view_gen = dev->view_gen, k->light_gen = dev->light_gen[i], k->ok = true;
            } else {
                memcpy(a->pos, k->pos, sizeof a->pos);
                memcpy(a->dir, k->dir, sizeof a->dir);
                a->cos_theta = k->cos_theta, a->cos_phi = k->cos_phi;
            }
            lc_stats.lamps++, lc_stats.kept += hit;
            if (lc_dry) {
                Lamp ref = *a;

                lamp_derive(l, view, v3, &ref);
                if (memcmp(&ref.pos, &a->pos, sizeof(Lamp) - offsetof(Lamp, pos)) != 0) {
                    lc_stats.mismatches++;
                    *a = ref;
                }
            }
        } else {
            lamp_derive(l, view, v3, a);
        }
        n++;
    }
    return n;
}

static void light_vertex(const WlD3d8Device *dev, const D3d8Decl *decl, float (*in)[4], const Lamp *lamps, uint32_t n) {
    const WlD3d8Material *mat = &dev->material;
    const float *md = source(dev, decl, (const float (*)[4])in, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, mat->diffuse);
    const float *ma = source(dev, decl, (const float (*)[4])in, WL_D3D8_RS_AMBIENTMATERIALSOURCE, mat->ambient);
    const float *ms = source(dev, decl, (const float (*)[4])in, WL_D3D8_RS_SPECULARMATERIALSOURCE, mat->specular);
    const float *me = source(dev, decl, (const float (*)[4])in, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, mat->emissive);
    bool specular = dev->rs[WL_D3D8_RS_SPECULARENABLE] != 0, local = dev->rs[WL_D3D8_RS_LOCALVIEWER] != 0;
    float p[3], nrm[3] = {0, 0, 0}, amb[3] = {0, 0, 0}, dif[3] = {0, 0, 0}, spe[3] = {0, 0, 0}, ga[4], eye[3];
    float out_d[4], out_s[4];
    uint32_t i, c;

    point(in[D3D8_VSDE_POSITION], dev->x.wv, p);
    if (has_reg(decl, D3D8_VSDE_NORMAL)) {
        vec3(in[D3D8_VSDE_NORMAL], dev->x.nwv, nrm);
        if (dev->rs[WL_D3D8_RS_NORMALIZENORMALS] != 0) {
            normalize3(nrm);
        }
    }
    if (local) {
        eye[0] = -p[0];
        eye[1] = -p[1];
        eye[2] = -p[2];
        normalize3(eye);
    } else {
        eye[0] = 0.0f;
        eye[1] = 0.0f;
        eye[2] = -1.0f;
    }
    for (i = 0; i < n; i++) {
        const WlD3d8Light *l = lamps[i].l;
        float ld[3], att = 1.0f, spot = 1.0f, ndl, k;

        if (l->type == D3D8_LIGHT_DIRECTIONAL) {
            ld[0] = -lamps[i].dir[0];
            ld[1] = -lamps[i].dir[1];
            ld[2] = -lamps[i].dir[2];
        } else {
            float dist, den;

            ld[0] = lamps[i].pos[0] - p[0];
            ld[1] = lamps[i].pos[1] - p[1];
            ld[2] = lamps[i].pos[2] - p[2];
            dist = sqrtf(dot3(ld, ld));
            if (dist > l->range) {
                continue;
            }
            normalize3(ld);
            den = l->attenuation0 + l->attenuation1 * dist + l->attenuation2 * dist * dist;
            att = den > 1e-20f ? 1.0f / den : 1.0f;
            if (l->type == D3D8_LIGHT_SPOT) {
                float rho = -dot3(ld, lamps[i].dir);

                if (rho <= lamps[i].cos_phi) {
                    spot = 0.0f;
                } else if (rho <= lamps[i].cos_theta) {
                    float span = lamps[i].cos_theta - lamps[i].cos_phi;

                    spot = span > 1e-20f ? (rho - lamps[i].cos_phi) / span : 1.0f;
                    spot = l->falloff == 1.0f ? spot : powf(spot, l->falloff);
                }
            }
        }
        k = att * spot;
        for (c = 0; c < 3; c++) {
            amb[c] += l->ambient[c] * k;
        }
        ndl = dot3(nrm, ld);
        if (!(ndl > 0.0f)) {
            continue;
        }
        for (c = 0; c < 3; c++) {
            dif[c] += l->diffuse[c] * ndl * k;
        }
        if (specular) {
            float h[3] = {ld[0] + eye[0], ld[1] + eye[1], ld[2] + eye[2]}, ndh;

            normalize3(h);
            ndh = dot3(nrm, h);
            if (ndh > 0.0f) {
                float sp = powf(ndh, mat->power) * k;

                for (c = 0; c < 3; c++) {
                    spe[c] += l->specular[c] * sp;
                }
            }
        }
    }
    argb_floats(dev->rs[WL_D3D8_RS_AMBIENT], ga);
    for (c = 0; c < 3; c++) {
        out_d[c] = me[c] + ma[c] * (ga[c] + amb[c]) + md[c] * dif[c];
        out_s[c] = ms[c] * spe[c];
    }
    out_d[3] = md[3];
    out_s[3] = in[D3D8_VSDE_SPECULAR][3];
    memcpy(in[D3D8_VSDE_DIFFUSE], out_d, sizeof out_d);
    memcpy(in[D3D8_VSDE_SPECULAR], out_s, sizeof out_s);
}

static uint8_t byte01(float v) {
    return !(v > 0.0f) ? 0 : v >= 1.0f ? 255 : (uint8_t)(v * 255.0f + 0.5f);
}

// vcolit: the material sources GX's lights take (COLORVERTEX's): 0 every colour the material's; 1 the diffuse and the
// ambient both the vertex's colour 0 (DIFFUSE of the declaration), the emissive the material's and zero (Me + Ma (Ga +
// sum La) + Md sum Ld N.L = Mv (Ga + sum La + sum Ld N.L): GX's COLOR0 of the vertex's material, the sum clamped before
// the product where Direct3D clamps after it, the same while the sum stays within 1; at half where a value passes 1,
// lightheadroom's gx_lights); -1 neither (a colour of the
// vertex the emissive or one of the two alone, colour 1 one of them: the processor's; *why the reason, WL_D3D8_FFWHY_*)
static int gx_sources(const WlD3d8Device *dev, const D3d8Decl *decl, uint8_t *why) {
    static const WlD3d8Rs srcs[3] = {WL_D3D8_RS_DIFFUSEMATERIALSOURCE, WL_D3D8_RS_AMBIENTMATERIALSOURCE,
                                     WL_D3D8_RS_EMISSIVEMATERIALSOURCE};
    const WlD3d8Material *mat = &dev->material;
    bool vtx[3];
    uint32_t i;

    if (dev->rs[WL_D3D8_RS_COLORVERTEX] == 0) {
        return 0;
    }
    for (i = 0; i < 3u; i++) {
        const uint32_t s = dev->rs[srcs[i]];

        vtx[i] = (s == D3D8_MCS_COLOR1 && has_reg(decl, D3D8_VSDE_DIFFUSE)) ||
                 (s == D3D8_MCS_COLOR2 && has_reg(decl, D3D8_VSDE_SPECULAR));
    }
    if (!vtx[0] && !vtx[1] && !vtx[2]) {
        return 0;
    }
    if (g_vcolit_old || vtx[2] || !vtx[0] || !vtx[1] || dev->rs[srcs[0]] != D3D8_MCS_COLOR1 ||
        dev->rs[srcs[1]] != D3D8_MCS_COLOR1 || mat->emissive[0] != 0.0f || mat->emissive[1] != 0.0f ||
        mat->emissive[2] != 0.0f) {
        // (xi crowdlit S0: the first of the reasons that holds)
        *why = g_vcolit_old ? (uint8_t)WL_D3D8_FFWHY_SRC_OLD
               : vtx[2]     ? (uint8_t)WL_D3D8_FFWHY_SRC_EMISSIVE
               : (vtx[0] && dev->rs[srcs[0]] == D3D8_MCS_COLOR2) || (vtx[1] && dev->rs[srcs[1]] == D3D8_MCS_COLOR2)
                   ? (uint8_t)WL_D3D8_FFWHY_SRC_COLOR2
               : !vtx[0] || !vtx[1] ? (uint8_t)WL_D3D8_FFWHY_SRC_DA
                                    : (uint8_t)WL_D3D8_FFWHY_SRC_ME;
        return -1;
    }
    return 1;
}

// lightclamp (opt-in, wl_d3d8_set_light_clamp): a light colour component over 1 (GX's colours stop at 1) clamped to 1
// so GX lights the draw, rather than the processor; approximate where the light is overbright (xi-on-anything's sun,
// (1.2, 0.835, 0.424), sent every zone draw to the processor). Off: refused, as before.
static bool g_light_clamp;

void wl_d3d8_set_light_clamp(bool on) {
    g_light_clamp = on;
}

// lightheadroom: GX's light colours and ambient registers are bytes (0..1), so a light brighter than white (xi-on-anything's
// sun, (1.2, 0.835, 0.424), ~23,000 vertices a frame) was refused, the processor lighting every vertex. Direct3D clamps
// a vertex's lit colour at 1 after its sum (the D3D8 SDK's "Mathematics of Lighting"), the rasteriser interpolating the
// clamped colours; GX clamps the channel's sum at 1 (its illumination: GX.pdf Eq. 6-4) before the material multiplies it
// (Eq. 6-3), at the vertex too. S is the sum a vertex's component takes (each N.L at least 0, so S is at least A), B its
// most (every N.L 1; the lights' colours at least 0, else refused), A the ambient register's value.
//  - The material's colours (the top's: the material register white, A = Me + Ma (Ga + sum La), each light Md Ld):
//    Direct3D's min(1, S), GX's min(1, S) at the vertex too while each Md Ld is within 1 (an A over 1 makes both 1):
//    exact. A light past 1 is split into k lights of the same direction, each Md Ld / k (k = 2 within 2, ...), while the
//    lights fit COLOR0's eight: the same sum, GX's clamp of it Direct3D's, exact at every vertex and so at every pixel.
//    Where they do not fit: the processor's, as before (rare). At half (below) GX's 2 min(1, S / 2), clamped, would be
//    Direct3D's at the vertex but not between vertices on both sides of S = 1, and S passes 1 where the light does.
//  - vcolit (gx_sources': Mv the vertex's colour, A = Ga + sum La, each light Ld): Direct3D's min(1, Mv S), GX's at full
//    Mv min(1, S): the same while S is within 1, darker past it (vcolit's approximation, kept as before while every
//    value GX holds is within 1, whatever B). A light's Ld or A past 1, every value within 2: at half, every light's
//    colour and A halved and the TEV doubling colour 0, clamped at 1, into a register of its own before any stage reads
//    it (combine.c ff_combine; the program's key D3D8_KEY_HALF). GX's at a vertex Mv min(1, S / 2), doubled and clamped
//    min(1, Mv min(2, S)). The rasteriser interpolates before the doubling: at a pixel of weights w_i (sum 1) of the
//    vertices i, Direct3D's sum w_i min(1, Mv_i S_i), GX's min(1, sum w_i Mv_i min(2, S_i)). In a component where no
//    vertex's Mv S passes 1 (the most Mv times B within 1, B within 2: so min(2, S) = S) both are sum w_i Mv_i S_i, no
//    clamp acting; where every vertex's is at least 1 (the least Mv times A at least 1: Mv at least 1 / A, at least 1/2,
//    so Mv min(2, S) at least min(2 Mv, Mv A), at least 1) both are 1. Either way exact at every pixel (half_exact, each
//    component apart, from colour 0's least and most over the draw's vertices: those fetched, or the arrays' entry's,
//    vbcache.c). Between (a triangle whose vertices lie on both sides of 1 is brighter on GX: min(1, the mean) against
//    the mean of the min(1, ...)s), as before: lights within 1 at full, a light past 1 the processor's. So the doubling's
//    clamp acts only where every vertex's colour is 1, the stages reading 1 there: Direct3D's T min(1, 2 R) for a
//    MODULATE, where a stage's own scale 2 would give min(1, 2 T R), brighter (combine.c). A value at half rounds to
//    1/510 and the doubled colour's step is 2/255 (GX's lighting cuts its sum and product toward 0: gx_direct_host.c
//    lit_component): within a byte or two of the processor's. Not under a pixel shader (its v0 not the program's to
//    double).
// The alpha is unlit (the material's or the vertex's: never split, halved or doubled). So: at full while every value GX
// holds fits (the material's: each Md Ld within 1; vcolit: each Ld and A within 1, B as it may be, as before); the
// material's lights split where they fit; vcolit at half where that is exact at every pixel; else as before: vcolit's
// lights within 1 at full (an A past 1 clamped: approximate), a light past 1 refused (the processor's, exact), or with
// lightclamp each component of a light over 1 made 1 (approximate) and lit at full.
// "d3d8lightheadroomold" (WL_XB_D3D8LIGHTHEADROOMOLD=1): every value at full, no light split, as before (a light over 1
// refused, or clamped with lightclamp; vcolit's sum past 1 clamped before the product).
static bool g_lightheadroom_old; // (the switch d3d8lightheadroomold: wl_d3d8_set_lightheadroom_old)

void wl_d3d8_set_lightheadroom_old(bool on) {
    if (on && !g_lightheadroom_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a light over 1 refused or clamped and a vertex's colour lit by a sum "
                           "over 1 clamped before the product, as before (d3d8lightheadroomold)");
    }
    g_lightheadroom_old = on;
}

// ---- xi crowdlit (2026-11-23; docs/wii.md "Lighting on GX for the crowd"): pointlit, lightbound, lhtol, S0's reasons ---
// pointlit: a point light GX's (device.h wl_d3d8_set_pointlit_old); its tolerance in 255ths; GX's eye space the
// camera's for the point-lit draws alone (0) or every GX-lit one (1). lightbound (wl_d3d8_set_lhbound_old), lhtol
// (wl_d3d8_set_lh_tol, 255ths).
static bool g_pointlit_old;
static uint32_t g_point_tol = 1u;
static unsigned g_eye_mode;
static bool g_lhbound_old;
static uint32_t g_lh_tol;
static bool g_litbudget_old;
static bool g_lampsgx;
static bool g_eye_why_logged;

void wl_d3d8_set_pointlit_old(bool on) {
    if (on && !g_pointlit_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a point light the processor's, as before (pointlitold)");
    }
    g_pointlit_old = on;
}

void wl_d3d8_set_point_tol(uint32_t bytes) {
    g_point_tol = bytes > 255u ? 255u : bytes;
}

void wl_d3d8_set_eye_mode(unsigned mode) {
    g_eye_mode = mode;
}

// (xi lampsgx, W4-4) a projection with a constant clip-space offset (p12 in x, p13 in y: the half-pixel shift) fitted
// to GX's: the offset p12 / p00 a rigid shift of the eye space's x (p13 / p11 of its y), GX's lights' positions shifted
// with it, so a point light's distances do not change. Off: such a projection is refused as before (point-eye).
void wl_d3d8_set_lampsgx(bool on) {
    if (on && !g_lampsgx) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a projection's constant x, y offset folded into GX's eye space, the "
                           "zone's lamps lit by GX (lampsgx)");
    }
    g_lampsgx = on;
}

bool wl_d3d8_get_lampsgx(void) {
    return g_lampsgx;
}

// (xi zonegx 3) the switches the eye's tests and form read (d3d8_ff_eye_of, eye_fits_wv), as one word: a class kept under them
uint32_t d3d8_ff_eye_switches(void) {
    return (uint32_t)g_eye_mode | (g_pointlit_old ? 1u << 8 : 0u) | (g_lampsgx ? 1u << 9 : 0u);
}

void wl_d3d8_set_lhbound_old(bool on) {
    if (on && !g_lhbound_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: vcolit's bound of the lights' sum every light's colour, as before "
                           "(lhboundold)");
    }
    g_lhbound_old = on;
}

void wl_d3d8_set_lh_tol(uint32_t bytes) {
    g_lh_tol = bytes > 255u ? 255u : bytes;
}

void wl_d3d8_set_litbudget_old(bool on) {
    if (on && !g_litbudget_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a point light's errors each against the tolerance, its colour's "
                           "rounding and a negative ambient not counted, as before (litbudgetold)");
    }
    g_litbudget_old = on;
}

const char *wl_d3d8_ff_why_name(unsigned why) {
    static const char *const names[WL_D3D8_FFWHY_COUNT] = {
        "gx",         "lights",       "specular",   "blend",      "src-da",     "src-color2", "src-emissive",
        "src-me",     "src-old",      "point",      "point-eye",  "point-atten", "point-range", "point-ambient",
        "point-sum",  "point-round",
        "spot",       "negative",     "bright-2",   "bright-a2",  "bright-b2",  "bright-inexact", "bright-split",
        "bright-old", "colors",       "notxf"};

    return why < (unsigned)WL_D3D8_FFWHY_COUNT ? names[why] : "?";
}

unsigned wl_d3d8_ff_last_why(const WlD3d8Device *dev) {
    return dev != NULL ? dev->x.ff_last_why : 0u;
}

void wl_d3d8_cpu_lit_counts(const WlD3d8Device *dev, uint32_t *draws, uint32_t *vertices) {
    *draws = dev != NULL ? dev->dstats.ff_cpu_draws : 0u;
    *vertices = dev != NULL ? dev->dstats.ff_cpu_vertices : 0u;
}

// pointlit: whether GX's eye space may be the camera's (z negated, GX's perspective looking down -z) with the
// projection GX's own: Direct3D's projection a perspective of that shape (x of the camera's x and z, y of its y and z,
// w its z times s > 0, z of z alone: no term GX's projection lacks), the world-view's z not all 0 (d3d8_ff_eye)
static bool eye_fits_wv(const WlD3d8Device *dev, const float *wv) {
    const float *p = dev->transform[1];
    const bool off = p[12] != 0.0f || p[13] != 0.0f;

    return p[1] == 0.0f && p[2] == 0.0f && p[3] == 0.0f && p[4] == 0.0f && p[6] == 0.0f && p[7] == 0.0f &&
           (p[11] > 0.0f || (g_lampsgx && p[11] < 0.0f)) &&
           (!off || (g_lampsgx && p[0] != 0.0f && p[5] != 0.0f)) && p[15] == 0.0f &&
           (wv[2] != 0.0f || wv[6] != 0.0f || wv[10] != 0.0f);
}

// (lampsgx) whether GX's eye space is the camera's with z negated (a left-handed projection, p11 > 0: the camera looks
// down +z) or the camera's as it is (p11 < 0, a right-handed one: it looks down -z, as GX's does)
bool d3d8_ff_eye_flip(const WlD3d8Device *dev) {
    return dev->transform[1][11] > 0.0f;
}

static bool eye_fits(const WlD3d8Device *dev) {
    return eye_fits_wv(dev, dev->x.wv);
}

// (lampsgx) the eye space's x, y shifts for the projection's constant offsets (0 with the lever off or no offset)
static void eye_shift(const WlD3d8Device *dev, float *dx, float *dy) {
    const float *p = dev->transform[1];

    *dx = g_lampsgx && p[0] != 0.0f ? p[12] / p[0] : 0.0f;
    *dy = g_lampsgx && p[5] != 0.0f ? p[13] / p[5] : 0.0f;
}

// the first refusal for the projection, once: which terms the projection has, to find what a console's lamps fail on
static void eye_why_log(const WlD3d8Device *dev) {
    const float *p = dev->transform[1], *w = dev->x.wv;

    if (g_eye_why_logged) {
        return;
    }
    g_eye_why_logged = true;
    WL_LOG_I(D3D8_TAG,
             "point-eye refusal (lampsgx %d): projection p0 %g p1 %g p2 %g p3 %g | p4 %g p5 %g p6 %g p7 %g | p8 %g p9 %g "
             "p10 %g p11 %g | p12 %g p13 %g p14 %g p15 %g; world-view z column %g %g %g",
             g_lampsgx ? 1 : 0, (double)p[0], (double)p[1], (double)p[2], (double)p[3], (double)p[4], (double)p[5],
             (double)p[6], (double)p[7], (double)p[8], (double)p[9], (double)p[10], (double)p[11], (double)p[12],
             (double)p[13], (double)p[14], (double)p[15], (double)w[2], (double)w[6], (double)w[10]);
}

void d3d8_ff_eye(const WlD3d8Device *dev, float pos[3][4], float proj[4][4]) {
    const float *wv = dev->x.wv, *p = dev->transform[1], s = fabsf(p[11]);
    const float zs = d3d8_ff_eye_flip(dev) ? -1.0f : 1.0f; // (eye z = zs x the camera's z)
    float dx, dy;
    unsigned k;

    eye_shift(dev, &dx, &dy);
    // (eye = (x, y, -z) of the camera's; GX's x' = p00 x + p02 z_eye, y' = p11 y + p12 z_eye, w' = -z_eye = z: the clip
    // space's x, y and w divided by s; its depth z' / w' the same as the composite's: p22 kept, p23 divided by s)
    for (k = 0; k < 4u; k++) {
        pos[0][k] = wv[4u * k];
        pos[1][k] = wv[4u * k + 1u];
        pos[2][k] = zs * wv[4u * k + 2u];
    }
    pos[0][3] += dx;
    pos[1][3] += dy;
    proj[0][0] = p[0] / s;
    proj[0][2] = zs * p[8] / s;
    proj[1][1] = p[5] / s;
    proj[1][2] = zs * p[9] / s;
    proj[2][3] = proj[2][3] / s;
}

// the draw's vertices' range (colour 0, and the position where `pos`: a point light's) over the m vertices fetched
static void range_of_inputs(const WlD3d8Device *dev, uint32_t m, bool pos, D3d8FfRange *r) {
    uint32_t i, c;

    for (c = 0; c < 3u; c++) {
        r->c_lo[c] = r->c_hi[c] = dev->inputs[0][D3D8_VSDE_DIFFUSE][c];
        r->p_lo[c] = r->p_hi[c] = dev->inputs[0][D3D8_VSDE_POSITION][c];
    }
    for (i = 1; i < m; i++) {
        const float *cv = dev->inputs[i][D3D8_VSDE_DIFFUSE];

        for (c = 0; c < 3u; c++) {
            r->c_lo[c] = cv[c] < r->c_lo[c] ? cv[c] : r->c_lo[c];
            r->c_hi[c] = cv[c] > r->c_hi[c] ? cv[c] : r->c_hi[c];
        }
    }
    for (i = 1; pos && i < m; i++) {
        const float *pv = dev->inputs[i][D3D8_VSDE_POSITION];

        for (c = 0; c < 3u; c++) {
            r->p_lo[c] = pv[c] < r->p_lo[c] ? pv[c] : r->p_lo[c];
            r->p_hi[c] = pv[c] > r->p_hi[c] ? pv[c] : r->p_hi[c];
        }
    }
    r->p_known = pos;
    r->vpos = pos ? &dev->inputs[0][D3D8_VSDE_POSITION][0] : NULL; // (pointvtx: the vertices fetched)
    r->vstep = (uint32_t)(sizeof dev->inputs[0] / sizeof(float));
    r->vcount = m;
}

// ---- xi W7-1 (docs/wii.md "The zone's processor-lit draws"): pointvtx and prolitlog ---
// pointvtx: a point light the box's distance refuses (the draw's box holds the light, a0 0: the sum is 0 at distance 0)
// taken at the least distance over the draw's vertices where they are in hand (D3d8FfRange.vpos): Direct3D's and GX's
// attenuation are the same 1 / sum at every vertex with a sum above 0, and the least distance bounds every vertex's
// from below. 1 on, 2 the dry check (decided as before, the rule's draws counted and their vertices' sums checked).
static unsigned g_pointvtx;
static bool g_pv_try;
static bool g_prolitlog;

void wl_d3d8_set_pointvtx(unsigned mode) {
    if (mode != 0 && g_pointvtx == 0) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: a point light's attenuation at the draw's nearest vertex where its box "
                           "holds the light (pointvtx %u%s)", mode, mode == 2u ? ", the dry check: decided as before" : "");
    }
    g_pointvtx = mode > 2u ? 2u : mode;
}

void wl_d3d8_set_prolitlog(bool on) {
    if (on && !g_prolitlog) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: the processor-lit draws counted by reason (prolitlog)");
    }
    g_prolitlog = on;
}

bool wl_d3d8_get_prolitlog(void) {
    return g_prolitlog;
}

// the least distance from the point p (camera space) to the vertices of r (object space through wv), widened a little
// downward for the floats' roundings as box_distances is; false: no vertices in hand
static bool vertex_dmin(const float *wv, const D3d8FfRange *r, const float p[3], float *dmin) {
    float least = 3.0e38f;
    uint32_t i;

    if (r->vpos == NULL || r->vcount == 0) {
        return false;
    }
    for (i = 0; i < r->vcount; i++) {
        float c[3], d0, d1, d2, d;

        point(r->vpos + (size_t)i * r->vstep, wv, c);
        d0 = p[0] - c[0], d1 = p[1] - c[1], d2 = p[2] - c[2];
        d = d0 * d0 + d1 * d1 + d2 * d2;
        least = d < least ? d : least;
    }
    *dmin = sqrtf(least) * (1.0f - 1e-4f) - 1e-6f;
    return true;
}

// pointlit: the distance of a point at p (camera space) from the draw's box (object space lo..hi through the
// world-view: the camera-space box of centre c and half-extents e holding it), least and most, widened a little for
// the floats' roundings
static void box_distances(const float *wv, const float lo[3], const float hi[3], const float p[3], float *dmin,
                          float *dmax) {
    float oc[3], h[3], c[3], in = 0.0f, out = 0.0f;
    unsigned j;

    for (j = 0; j < 3u; j++) {
        oc[j] = 0.5f * (lo[j] + hi[j]);
        h[j] = 0.5f * (hi[j] - lo[j]);
    }
    point(oc, wv, c);
    for (j = 0; j < 3u; j++) {
        const float e = fabsf(h[0] * wv[j]) + fabsf(h[1] * wv[4u + j]) + fabsf(h[2] * wv[8u + j]);
        const float d = fabsf(p[j] - c[j]), q = d - e, f = d + e;

        in += q > 0.0f ? q * q : 0.0f;
        out += f * f;
    }
    *dmin = sqrtf(in) * (1.0f - 1e-4f) - 1e-6f;
    *dmax = sqrtf(out) * (1.0f + 1e-4f) + 1e-6f;
}

// lightbound: the most of sum_i c_i max(0, N . L_i) over unit normals N, each component apart: the largest length of
// sum c_i L_i over the subsets of the n lights (the lights a normal faces), kept for the last lights asked (the
// directions and colours the same: the lights' set changes seldom)
static struct {
    uint32_t n;
    float in[8][6];
    float out[3];
    bool valid;
} g_bound;

static void lights_bound(const float (*dir)[3], const float (*col)[3], uint32_t n, float out[3]) {
    float in[8][6];
    uint32_t i, mask, c;

    memset(in, 0, sizeof in);
    for (i = 0; i < n; i++) {
        memcpy(in[i], dir[i], 3u * sizeof(float));
        memcpy(in[i] + 3, col[i], 3u * sizeof(float));
    }
    if (g_bound.valid && g_bound.n == n && memcmp(g_bound.in, in, sizeof in) == 0) {
        memcpy(out, g_bound.out, sizeof g_bound.out);
        return;
    }
    out[0] = out[1] = out[2] = 0.0f;
    for (mask = 1; mask < (1u << n); mask++) {
        for (c = 0; c < 3u; c++) {
            float v[3] = {0.0f, 0.0f, 0.0f}, len;

            for (i = 0; i < n; i++) {
                if (mask & (1u << i)) {
                    v[0] += col[i][c] * dir[i][0];
                    v[1] += col[i][c] * dir[i][1];
                    v[2] += col[i][c] * dir[i][2];
                }
            }
            len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            out[c] = len > out[c] ? len : out[c];
        }
    }
    for (c = 0; c < 3u; c++) {
        out[c] = out[c] * (1.0f + 1e-5f) + 1e-6f; // (the roundings: never under the true bound)
    }
    g_bound.n = n;
    memcpy(g_bound.in, in, sizeof in);
    memcpy(g_bound.out, out, sizeof g_bound.out);
    g_bound.valid = true;
}

// lightheadroom: whether vcolit at half may be exact at every pixel, colour 0 within 0..1 (each component's B within 2,
// or its A at least 1), and whether it is for colour 0's least and most lo..hi in each component (see above: no vertex's
// colour past 1, or every one's at least 1; lhtol: colour 0 times B past 1 by at most tol)
static bool half_may(const float b[3], const float a[3]) {
    return (b[0] <= 2.0f || a[0] >= 1.0f) && (b[1] <= 2.0f || a[1] >= 1.0f) && (b[2] <= 2.0f || a[2] >= 1.0f);
}

static bool half_exact(const float lo[3], const float hi[3], const float b[3], const float a[3], float tol) {
    uint32_t c;

    for (c = 0; c < 3; c++) {
        if (!((b[c] <= 2.0f && hi[c] * b[c] <= 1.0f + tol) || lo[c] * a[c] >= 1.0f)) {
            return false;
        }
    }
    return true;
}

// (xi zone Z3, 2026-11-24) d3d8_ff_known's first test: lightheadroom's half, chosen at gx_lights from no range (ambient
// register a, sum at its most b), exact for colour 0's range lo..hi (then the lights as gx_lights made them at half)
bool d3d8_ff_half_holds(const float lo[3], const float hi[3], const float b[3], const float a[3]) {
    return half_exact(lo, hi, b, a, 0.0f);
}

// (xi zone Z3, 2026-11-24) GX's normal matrix from the world-view's normals' matrix (row vectors n nwv: as GX's
// column-vector matrix, its transpose; in GX's eye space its z negated): gx_lights' and wl_d3d8_external_again's
void d3d8_ff_normal_rows(const float nwv[9], bool eye, float out[3][3]) {
    unsigned i, c;

    for (i = 0; i < 3; i++) {
        for (c = 0; c < 3; c++) {
            out[i][c] = eye && i == 2u ? -nwv[3 * c + i] : nwv[3 * c + i];
        }
    }
}

// (xi zone Z3) the world-view and its normals' matrix of `world` (d3d8_ff_begin's: world x view, then normal_matrix; one
// compiled body for both, so that a run's numbers are begin's bit for bit whatever the compiler fuses)
__attribute__((noinline)) void d3d8_ff_world_view(const WlD3d8Device *dev, const float world[16], float wv[16],
                                                  float nwv[9]) {
    mul4(world, dev->transform[0], wv);
    normal_matrix(wv, nwv);
}

// (xi zone Z3) gx_lights' eye for a draw with no point light given (pl_kept 0) and the world-view `wv`
bool d3d8_ff_eye_of(const WlD3d8Device *dev, const float wv[16]) {
    return g_eye_mode == 1u && !g_pointlit_old && eye_fits_wv(dev, wv);
}

// (xi brightvtx, 2026-11-25; written for the port: docs/wii.md "LOD at the game's pick, and the bright strips by their
// vertices") lightheadroom's half is exact at every pixel in a component where no vertex's Direct3D colour passes 1 (see
// the top: both are then sum w_i Mv_i S_i, no clamp acting) and GX's sum at half holds every S (S within 2). half_exact
// asks it of the bound, colour 0's most times B (every N.L 1); here it is asked of each vertex: its colour computed as
// light_vertex computes it, to the bit (out = Me + Ma (Ga + sum La) + Md sum Ld N.L, vcolit's Ma = Md = Mv, Me 0), and its
// sum S = Ga + sum La + sum Ld N.L. Directional lights alone (the caller's: no point light). nc NULL: the m vertices
// fetched (dev->inputs, before light_vertex lights them); else nc's m (an external draw's: WlD3d8External.vtx). A vertex
// whose colour 0 is 0 in a component takes 0 there either way.
// (brightvtx) the verdicts of the caller's arrays kept (an external draw's, begun at every frame: Z4 keeps none), each
// under every input vtx_bright_ok reads but the vertices (the arrays' address, count and the caller's hash of them): the
// world-view's normals' matrix, the ambient, NORMALIZENORMALS, the material's emissive, each lamp's direction, diffuse and
// ambient. A still view's lights repeat: the walk over the vertices made once.
enum { BV_MEMO = 16, BV_KEY = 9 + 1 + 1 + 1 + 3 + 8 * 9 };
typedef struct BvMemo {
    const void *vtx;
    uint32_t n, vkey, nk;
    uint32_t key[BV_KEY];
    bool ok;
} BvMemo;
static BvMemo g_bv_memo[BV_MEMO];
static unsigned g_bv_next;

static unsigned g_brightvtx;

void wl_d3d8_set_brightvtx(unsigned mode) {
    mode = mode > 2u ? 2u : mode;
    if (mode != 0u && mode != g_brightvtx) {
        WL_LOG_I(D3D8_TAG, "fixed-function lighting: vcolit's draws past the bound decided by their vertices' own values "
                           "(brightvtx %u%s)", mode, mode == 2u ? ": the dry check, the processor's as before" : "");
    }
    g_brightvtx = mode;
    memset(g_bv_memo, 0, sizeof g_bv_memo); // (a verdict kept for arrays given back since: none kept across a change)
}

unsigned wl_d3d8_get_brightvtx(void) {
    return g_brightvtx;
}

static uint32_t bv_key_of(const WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n, uint32_t *key) {
    uint32_t k = 0, i;

    memcpy(key + k, dev->x.nwv, 9u * sizeof(float)), k += 9u;
    key[k++] = decl->regs;
    key[k++] = dev->rs[WL_D3D8_RS_AMBIENT];
    key[k++] = dev->rs[WL_D3D8_RS_NORMALIZENORMALS] != 0 ? 1u : 0u;
    memcpy(key + k, dev->material.emissive, 3u * sizeof(float)), k += 3u;
    for (i = 0; i < n && i < 8u; i++) {
        memcpy(key + k, lamps[i].dir, 3u * sizeof(float)), k += 3u;
        memcpy(key + k, lamps[i].l->diffuse, 3u * sizeof(float)), k += 3u;
        memcpy(key + k, lamps[i].l->ambient, 3u * sizeof(float)), k += 3u;
    }
    return k;
}

static bool vtx_bright_walk(const WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n,
                            const WlD3d8VtxNc *nc, uint32_t m);

static bool vtx_bright_ok(WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n,
                          const WlD3d8VtxNc *nc, uint32_t m) {
    uint32_t key[BV_KEY], nk, i;
    BvMemo *b;

    if (nc == NULL || n > 8u) {
        dev->dstats.bv_walks++;
        return vtx_bright_walk(dev, decl, lamps, n, nc, m);
    }
    nk = bv_key_of(dev, decl, lamps, n, key);
    for (i = 0; i < (uint32_t)BV_MEMO; i++) {
        b = &g_bv_memo[i];
        if (b->vtx == nc && b->n == m && b->vkey == dev->x.bv_key && b->nk == nk &&
            memcmp(b->key, key, nk * sizeof(uint32_t)) == 0) {
            return b->ok;
        }
    }
    b = &g_bv_memo[g_bv_next++ % (unsigned)BV_MEMO];
    dev->dstats.bv_walks++;
    b->ok = vtx_bright_walk(dev, decl, lamps, n, nc, m);
    b->vtx = nc, b->n = m, b->vkey = dev->x.bv_key, b->nk = nk;
    memcpy(b->key, key, nk * sizeof(uint32_t));
    return b->ok;
}

static bool vtx_bright_walk(const WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n,
                            const WlD3d8VtxNc *nc, uint32_t m) {
    const WlD3d8Material *mat = &dev->material;
    const bool unit = dev->rs[WL_D3D8_RS_NORMALIZENORMALS] != 0;
    float ga[4];
    uint32_t i, k, c;

    if (!has_reg(decl, D3D8_VSDE_NORMAL) || !has_reg(decl, D3D8_VSDE_DIFFUSE) || (nc == NULL && dev->inputs == NULL)) {
        return false;
    }
    argb_floats(dev->rs[WL_D3D8_RS_AMBIENT], ga);
    for (i = 0; i < m; i++) {
        float nrm[3], amb[3] = {0, 0, 0}, dif[3] = {0, 0, 0}, col[3];

        if (nc != NULL) {
            vec3(nc[i].n, dev->x.nwv, nrm);
            col[0] = (float)(nc[i].rgba >> 24) * (1.0f / 255.0f); // (as the fetch makes a D3DCOLOR's: vertex.c)
            col[1] = (float)((nc[i].rgba >> 16) & 0xFFu) * (1.0f / 255.0f);
            col[2] = (float)((nc[i].rgba >> 8) & 0xFFu) * (1.0f / 255.0f);
        } else {
            vec3(dev->inputs[i][D3D8_VSDE_NORMAL], dev->x.nwv, nrm);
            memcpy(col, dev->inputs[i][D3D8_VSDE_DIFFUSE], sizeof col);
        }
        if (unit) {
            normalize3(nrm);
        }
        for (k = 0; k < n; k++) {
            const WlD3d8Light *l = lamps[k].l;
            const float kk = 1.0f; // (light_vertex's att * spot: 1 for a directional light)
            const float ld[3] = {-lamps[k].dir[0], -lamps[k].dir[1], -lamps[k].dir[2]};
            float ndl;

            for (c = 0; c < 3; c++) {
                amb[c] += l->ambient[c] * kk;
            }
            ndl = dot3(nrm, ld);
            if (!(ndl > 0.0f)) {
                continue;
            }
            for (c = 0; c < 3; c++) {
                dif[c] += l->diffuse[c] * ndl * kk;
            }
        }
        for (c = 0; c < 3; c++) {
            const float out = mat->emissive[c] + col[c] * (ga[c] + amb[c]) + col[c] * dif[c];

            if (!(out <= 1.0f) || (col[c] > 0.0f && !(ga[c] + amb[c] + dif[c] <= 2.0f))) {
                return false;
            }
        }
    }
    return true;
}

// GX's lights for the draw, if they give what Direct3D does (see the top), split or at half where a value passes 1
// (lightheadroom, above). vcolit's half asks colour 0's range: r's, else the m vertices fetched; neither (m 0:
// ffarrays' draw before its vertices are known) chooses the half for now (D3d8FfDraw.half_pending: d3d8_ff_known).
// pointlit: a point light's distance from the draw's box (r's, else the m vertices'; neither: pt_pending, chosen once
// known). false: the processor's, ff->why its reason.
static bool gx_lights_impl(WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n, uint32_t m,
                           const D3d8FfRange *rin, D3d8FfDraw *ff, uint8_t market_why) {
    const WlD3d8Material *mat = &dev->material;
    WlGxDirectLighting *g = &ff->lighting;
    const bool headroom = !g_lightheadroom_old;
    const float ptol = (float)g_point_tol / 255.0f;
    float ga[4], amb[3] = {0, 0, 0}, amb_lo[3] = {0, 0, 0}, amb_hi[3] = {0, 0, 0}, v[8][3], a[3], a_lo[3], a_hi[3];
    float b[3], bl[3], bpt[3] = {0, 0, 0}, err_d[3] = {0, 0, 0}, err_a[3] = {0, 0, 0}, mul_d[3], mul_a[3];
    float att_of[8], ah_of[8], a0_of[8], most = 0.0f, most_a = 0.0f, k;
    float ddir[8][3];
    uint32_t i, c, j, split[8], slots = 0, kept = 0, ndir = 0;
    const Lamp *use[8];
    D3d8FfRange local;
    const D3d8FfRange *r = rin;
    int sources;
    uint8_t why = 0;
    bool half = false, clamp = false, can_half, exact = false, any_point = false, eye;

    ff->half = ff->split = ff->half_pending = ff->bright = false;
    ff->can_half = false;
    ff->point = ff->eye = ff->pt_pending = ff->by_bound = ff->by_tol = ff->unnormal = false;
    ff->by_vtx = ff->bv_dry = false; // (brightvtx: this call's verdict alone)
    ff->pl_kept = ff->pl_dropped = ff->pl_straddle = 0;
    ff->pv_flip = ff->pv_would = false;
    ff->why = 0;
    // (vcolit: up to eight, lights 1..3 shared by COLOR0 after its own and the four extras; five before)
    if (n > (g_vcolit_old ? 5u : 8u)) {
        ff->why = WL_D3D8_FFWHY_COUNT_LIGHTS;
        return false;
    }
    if (dev->rs[WL_D3D8_RS_SPECULARENABLE] != 0 || dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0) {
        ff->why = dev->rs[WL_D3D8_RS_SPECULARENABLE] != 0 ? WL_D3D8_FFWHY_SPECULAR : WL_D3D8_FFWHY_BLEND;
        return false;
    }
    sources = gx_sources(dev, decl, &why);
    if (sources < 0) {
        ff->why = why;
        return false;
    }
    for (i = 0; i < n; i++) {
        const WlD3d8Light *l = lamps[i].l;

        if (l->type == D3D8_LIGHT_SPOT) {
            ff->why = WL_D3D8_FFWHY_SPOT; // (GX's angle term has no top clamp: Direct3D's cone not GX's)
            return false;
        }
        if (l->type == D3D8_LIGHT_POINT) {
            if (market_why && (market_why != WL_D3D8_FFWHY_POINT_ATTEN || !(l->range > 0.0f) || !isfinite(l->range) ||
                               !isfinite(l->attenuation0) || !isfinite(l->attenuation1) || !isfinite(l->attenuation2))) {
                return false;
            }
            if (g_pointlit_old) {
                ff->why = WL_D3D8_FFWHY_POINT;
                return false;
            }
            // (GX's 1 / (k0 + k1 d + k2 d^2) Direct3D's while the terms are at least 0 and the sum positive: falling
            // with d, so its least and most over the draw at the draw's farthest and nearest distances)
            if (!(l->attenuation0 >= 0.0f && l->attenuation1 >= 0.0f && l->attenuation2 >= 0.0f)) {
                ff->why = WL_D3D8_FFWHY_POINT_ATTEN;
                return false;
            }
            any_point = true;
        }
    }
    if (any_point && !eye_fits(dev)) {
        eye_why_log(dev);
        ff->why = WL_D3D8_FFWHY_POINT_EYE;
        return false;
    }
    if (any_point && r == NULL) {
        if (m == 0) {
            // (the draw's box not known yet: GX's for now, chosen once it is: d3d8_ff_known, or d3d8_ff_begin with the
            // vertices fetched)
            ff->pt_pending = ff->half_pending = true;
            ff->vtx_material = sources != 0;
            return true;
        }
        range_of_inputs(dev, m, true, &local);
        r = &local;
    }
    if (any_point && !r->p_known) {
        ff->why = WL_D3D8_FFWHY_POINT_RANGE;
        return false;
    }
    for (c = 0; c < 3u; c++) {
        // (what multiplies a light's error: vcolit's colour 0 at its most, the material's diffuse and ambient)
        mul_d[c] = sources != 0 ? (r != NULL ? r->c_hi[c] : 1.0f) : 1.0f;
        mul_a[c] = sources != 0 ? (r != NULL ? r->c_hi[c] : 1.0f) : fabsf(mat->ambient[c]);
    }
    for (i = 0; i < n; i++) {
        const WlD3d8Light *l = lamps[i].l;
        const bool pt = l->type != D3D8_LIGHT_DIRECTIONAL;
        float top = 0.0f, al = 1.0f, ah = 1.0f, den_r = 0.0f, a0 = l->attenuation0;
        bool straddle = false;

        if (pt) {
            const float a1 = l->attenuation1, a2 = l->attenuation2;
            float dmin, dmax, den;

            box_distances(dev->x.wv, r->p_lo, r->p_hi, lamps[i].pos, &dmin, &dmax);
            dmin = dmin > 0.0f ? dmin : 0.0f;
            if (dmin > l->range) {
                ff->pl_dropped++; // (the draw wholly past its range: Direct3D's nothing of it, its ambient too: exact)
                continue;
            }
            den = a0 + a1 * dmin + a2 * dmin * dmin;
            if (market_why) {
                // GX cannot cut off a point lamp at a radius. Use it only where the whole box is in range
                // (or the ordinary wholly-outside case above). Soften singular falloff near the live lamp.
                if (!(dmax <= l->range)) {
                    return false;
                }
                if (!(den > 1e-6f)) {
                    const float knee = l->range * (1.0f / 32.0f);
                    if (a1 == 0.0f && a2 == 0.0f) {
                        return false;
                    }
                    a0 = fmaxf(1.0f / 16.0f, a0 + a1 * knee + a2 * knee * knee);
                    den = a0 + a1 * dmin + a2 * dmin * dmin;
                }
                if (!isfinite(den) || !isfinite(a0 + a1 * dmax + a2 * dmax * dmax)) {
                    return false;
                }
            }
            if (!(den > 1e-6f) && (g_pointvtx == 1u || g_pv_try)) {
                // (xi W7-1, pointvtx: the box holds the light; the least distance over the vertices instead, where
                // they are in hand. Every vertex is at least that far, the sum never falls with the distance (its terms
                // at least 0), so above 1e-6 here it is at every vertex: Direct3D's 1 / sum is GX's)
                float vd;

                if (vertex_dmin(dev->x.wv, r, lamps[i].pos, &vd)) {
                    vd = vd > dmin ? vd : dmin;
                    if (vd > l->range) {
                        ff->pl_dropped++; // (every vertex past its range: Direct3D's nothing of it: exact)
                        ff->pv_flip = true;
                        continue;
                    }
                    den = a0 + a1 * vd + a2 * vd * vd;
                    if (den > 1e-6f) {
                        dmin = vd;
                        ff->pv_flip = true;
                    }
                }
            }
            if (!(den > 1e-6f)) {
                ff->why = WL_D3D8_FFWHY_POINT_ATTEN; // (Direct3D's 1 where the sum is 0, GX's not)
                return false;
            }
            ah = 1.0f / den;
            if (dmax > l->range) {
                // (some of the draw past its range: GX lights it by at most 1 / den(range) there)
                straddle = true;
                den_r = a0 + a1 * l->range + a2 * l->range * l->range;
                al = 0.0f;
            } else {
                al = 1.0f / (a0 + a1 * dmax + a2 * dmax * dmax);
            }
        }
        for (c = 0; c < 3u; c++) {
            // (the vertex's material: the light's colour alone, the vertex's colour GX's material)
            const float x1 = l->ambient[c] * al, x2 = l->ambient[c] * ah;

            v[kept][c] = sources != 0 ? l->diffuse[c] : l->diffuse[c] * mat->diffuse[c];
            if (v[kept][c] < 0.0f) {
                ff->why = WL_D3D8_FFWHY_NEGATIVE;
                return false;
            }
            top = v[kept][c] > top ? v[kept][c] : top;
            amb[c] += l->ambient[c] * ((al + ah) * 0.5f); // (pointlit: its ambient at the middle of its range)
            amb_lo[c] += x1 < x2 ? x1 : x2;
            amb_hi[c] += x1 < x2 ? x2 : x1;
            if (pt) {
                bpt[c] += v[kept][c] * ah;
                err_a[c] += mul_a[c] * fabsf(l->ambient[c]) * (ah - al) * 0.5f;
                err_d[c] += straddle ? mul_d[c] * v[kept][c] / den_r : 0.0f;
            }
        }
        if (pt) {
            ff->pl_kept++;
            ff->pl_straddle = (uint8_t)(ff->pl_straddle + (straddle ? 1u : 0u));
        } else {
            memcpy(ddir[ndir], lamps[i].dir, sizeof ddir[ndir]);
            ndir++;
        }
        att_of[kept] = pt ? 1.0f : 0.0f;
        ah_of[kept] = ah; // (litbudget: the most its attenuation multiplies its colour by over the draw)
        a0_of[kept] = a0;
        use[kept] = &lamps[i];
        most = top > most ? top : most;
        // (the material's: the lights of colour within 1 it takes, each top / split; 9 past 8)
        split[kept] = top <= 1.0f ? 1u : top <= 8.0f ? (uint32_t)ceilf(top) : 9u;
        slots += split[kept];
        kept++;
    }
    for (c = 0; c < 3u; c++) {
        if (!market_why && err_d[c] + err_a[c] > ptol) {
            ff->why = err_d[c] >= err_a[c] ? WL_D3D8_FFWHY_POINT_RANGE : WL_D3D8_FFWHY_POINT_AMBIENT;
            return false;
        }
    }
    argb_floats(dev->rs[WL_D3D8_RS_AMBIENT], ga);
    for (c = 0; c < 3; c++) {
        // (the vertex's material: Ga + sum La, the vertex's colour times it by GX; Me 0)
        if (sources != 0) {
            a[c] = ga[c] + amb[c];
            a_lo[c] = ga[c] + amb_lo[c];
            a_hi[c] = ga[c] + amb_hi[c];
        } else {
            const float x1 = mat->ambient[c] * (ga[c] + amb_lo[c]), x2 = mat->ambient[c] * (ga[c] + amb_hi[c]);

            a[c] = mat->emissive[c] + mat->ambient[c] * (ga[c] + amb[c]);
            a_lo[c] = mat->emissive[c] + (x1 < x2 ? x1 : x2);
            a_hi[c] = mat->emissive[c] + (x1 < x2 ? x2 : x1);
        }
        bl[c] = a_hi[c]; // (B: the sum at its most; every light's colour, as before)
        for (i = 0; i < kept; i++) {
            bl[c] += att_of[i] == 0.0f ? v[i][c] : 0.0f;
        }
        bl[c] += bpt[c];
        most_a = a[c] > most_a ? a[c] : most_a;
        if (!g_litbudget_old && a_lo[c] < 0.0f) {
            // (litbudget: the folded ambient below 0 somewhere, which GX's register makes 0: brighter by it times the
            // material, unbounded)
            ff->why = WL_D3D8_FFWHY_NEGATIVE;
            return false;
        }
    }
    memcpy(b, bl, sizeof b);
    if (sources != 0 && !g_lhbound_old && ndir > 1u) {
        // (lightbound: the directional lights' sum bounded by their directions, exact)
        float dcol[8][3], bd[3];
        uint32_t q = 0;

        for (i = 0; i < kept; i++) {
            if (att_of[i] == 0.0f) {
                memcpy(dcol[q++], v[i], sizeof dcol[0]);
            }
        }
        lights_bound((const float (*)[3])ddir, (const float (*)[3])dcol, ndir, bd);
        for (c = 0; c < 3u; c++) {
            const float t = a_hi[c] + bd[c] + bpt[c];

            b[c] = t < bl[c] ? t : bl[c];
        }
    }
    // (vcolit at half: a value GX holds past 1, every one within 2, exact at every pixel for some colours 0; pointlit:
    // or the sum past 1 with a point light given, which vcolit's approximation at full is not taken for)
    can_half = headroom && sources != 0 &&
               (most > 1.0f || most_a > 1.0f || (ff->pl_kept != 0 && (b[0] > 1.0f || b[1] > 1.0f || b[2] > 1.0f))) &&
               most <= 2.0f && most_a <= 2.0f && half_may(b, a_lo);
    ff->can_half = can_half; // (zpktfast: d3d8_ff_lamp's alone)
    memcpy(ff->ch_a, a_lo, sizeof ff->ch_a);
    memcpy(ff->ch_b, b, sizeof ff->ch_b);
    if (can_half && r == NULL && m != 0) {
        range_of_inputs(dev, m, false, &local);
        r = &local;
    }
    if (can_half && r != NULL) {
        exact = half_exact(r->c_lo, r->c_hi, b, a_lo, 0.0f);
        if (!exact && g_lh_tol != 0u) {
            exact = ff->by_tol = half_exact(r->c_lo, r->c_hi, b, a_lo, (float)g_lh_tol / 255.0f);
        }
        ff->by_bound = exact && !ff->by_tol && !(half_may(bl, a_lo) && half_exact(r->c_lo, r->c_hi, bl, a_lo, 0.0f));
    }
    if (!market_why && can_half && !exact && g_brightvtx != 0u && !any_point && sources != 0) {
        // (xi brightvtx) the bound refused the half: the vertices' own values decide where they are in hand (fetched: m,
        // no range given; or an external draw's arrays, draw.c's begin, beside its range)
        const WlD3d8VtxNc *nc = rin != NULL ? dev->x.bv_vtx : NULL;
        const uint32_t cnt = rin != NULL ? (nc != NULL ? dev->x.bv_n : 0u) : m;

        if (cnt != 0u) {
            const bool ok = vtx_bright_ok(dev, decl, lamps, n, nc, cnt);

            if (g_brightvtx == 1u) {
                exact = ff->by_vtx = ok;
                dev->dstats.bv_draws += ok ? 1u : 0u;
                dev->dstats.bv_vertices += ok ? cnt : 0u;
                dev->dstats.bv_kept += ok ? 0u : 1u;
            } else {
                // (the dry check: the decision as before; the processor's lighting of the draw checks the verdict)
                ff->bv_dry = ok;
                if (nc != NULL) {
                    dev->x.bv_pend = ok ? 1 : -1;
                    dev->x.bv_pend_n = cnt;
                }
            }
        }
    }
    if (market_why) {
        if (sources == 0 || most > 2.0f || most_a > 2.0f ||
            (market_why == WL_D3D8_FFWHY_POINT_ATTEN && ff->pl_kept == 0)) {
            return false;
        }
        // TEV restores the half after interpolation. This path allows earlier saturation in GX's light sum.
        half = market_why == WL_D3D8_FFWHY_BRIGHT_INEXACT || most > 1.0f ||
               b[0] > 1.0f || b[1] > 1.0f || b[2] > 1.0f;
    } else if (can_half && r == NULL) {
        half = true; // (for now: the vertices not known, d3d8_ff_known decides)
        ff->half_pending = true;
        memcpy(ff->lh_a, a_lo, sizeof ff->lh_a);
        memcpy(ff->lh_b, b, sizeof ff->lh_b);
        memcpy(ff->lh_bl, bl, sizeof ff->lh_bl);
    } else if (exact) {
        half = true; // (exact at every pixel)
    } else if (g_litbudget_old && most <= 1.0f && sources != 0 && ff->pl_kept != 0 &&
               (r->c_hi[0] * (b[0] - 1.0f) > ptol || r->c_hi[1] * (b[1] - 1.0f) > ptol ||
                r->c_hi[2] * (b[2] - 1.0f) > ptol)) {
        // (pointlit, vcolit at full: GX's Mv min(1, S) darker than Direct3D's min(1, Mv S) by Mv (S - 1) where S passes
        // 1, at most colour 0's most times B - 1: past the tolerance, the processor's)
        ff->bright = can_half;
        ff->why = WL_D3D8_FFWHY_POINT_SUM;
        return false;
    } else if (most <= 1.0f) {
        // (every light within 1: at full, as before; vcolit's sum past 1, or an A past 1, clamped by GX before the
        // product, approximate, as before)
        ff->bright = can_half; // (at half but for the vertices' colours)
    } else if (headroom && sources == 0 && slots <= 8u) {
        // (the material's: each light past 1 as lights of the same direction within 1, exact; split below)
    } else if (g_light_clamp) {
        // (lightclamp: each component over 1 made 1, approximate; then lit as lights within 1, at full)
        clamp = true;
        ff->bright = can_half;
    } else {
        ff->bright = can_half;
        // (a light past 1 that GX cannot give: the processor's, as before)
        ff->why = !headroom        ? WL_D3D8_FFWHY_BRIGHT_OLD
                  : sources == 0   ? WL_D3D8_FFWHY_BRIGHT_SPLIT
                  : most > 2.0f    ? WL_D3D8_FFWHY_BRIGHT_OVER2
                  : most_a > 2.0f  ? WL_D3D8_FFWHY_BRIGHT_A2
                  : !can_half      ? WL_D3D8_FFWHY_BRIGHT_B2
                                   : WL_D3D8_FFWHY_BRIGHT_INEXACT;
        return false;
    }
    k = half ? 0.5f : 1.0f;
    if (!market_why && !g_litbudget_old && ff->pl_kept != 0) {
        // (litbudget: every error of the formulation summed against the one tolerance: the range's and the ambient's
        // (above); vcolit at full, the sum clamped before the product (colour 0's most times B - 1); each point light's
        // colour rounded to a byte, which GX multiplies by its attenuation: past what a light within 1 rounds to)
        for (c = 0; c < 3u; c++) {
            const float e_sum = sources != 0 && !half && !clamp && b[c] > 1.0f ? r->c_hi[c] * (b[c] - 1.0f) : 0.0f;
            float e_q = 0.0f;

            for (i = 0; i < kept; i++) {
                const uint32_t copies = !clamp && !half && sources == 0 ? split[i] : 1u;
                const float x = clamp && v[i][c] > 1.0f ? 1.0f : v[i][c];
                const float sent = (float)byte01(x * k / (float)copies) * (float)copies / (255.0f * k);

                e_q += att_of[i] != 0.0f && ah_of[i] > 1.0f ? mul_d[c] * fabsf(sent - x) * (ah_of[i] - 1.0f) : 0.0f;
            }
            if (err_d[c] + err_a[c] + e_sum + e_q > ptol) {
                ff->bright = can_half;
                ff->why = e_sum >= e_q ? WL_D3D8_FFWHY_POINT_SUM : WL_D3D8_FFWHY_POINT_ROUND;
                return false;
            }
        }
    }
    // (pointlit: GX's eye space the camera's, z negated: for a point light's distance; eye mode 1 every such draw)
    eye = ff->pl_kept != 0 || (g_eye_mode == 1u && !g_pointlit_old && eye_fits(dev));
    memset(g, 0, sizeof *g);
    for (i = 0, j = 0; i < kept; i++) {
        // (the material's light past 1 in split[i] slots when it is split, else in one)
        const uint32_t copies = !clamp && !half && sources == 0 ? split[i] : 1u;
        const WlD3d8Light *l = use[i]->l;
        uint32_t s;

        for (s = 0; s < copies; s++, j++) {
            // (slot 0 COLOR0's own, 1..4 the extras 4..7, 5..7 GX's lights 1..3 shared)
            const uint32_t gl = j == 0 ? 0u : j < 5u ? 3u + j : j - 4u;
            float *dir = j == 0 ? g->direction[0] : j < 5u ? g->extra_direction[j - 1u] : g->direction[j - 4u];
            uint8_t *col = j == 0 ? g->color[0] : j < 5u ? g->extra_color[j - 1u] : g->color[j - 4u];

            for (c = 0; c < 3; c++) {
                // (lightclamp: an overbright light given as white in that component: approximate)
                col[c] = byte01((clamp && v[i][c] > 1.0f ? 1.0f : v[i][c]) * k / (float)copies);
                dir[c] = -use[i]->dir[c];
            }
            if (eye && d3d8_ff_eye_flip(dev)) {
                dir[2] = -dir[2];
            }
            if (att_of[i] != 0.0f) {
                float sx, sy;

                // (pointlit: GX's light at the light's position in GX's eye space, attenuated by distance alone; lampsgx:
                // the eye space shifted by the projection's offset, the light with it)
                eye_shift(dev, &sx, &sy);
                g->point |= (uint8_t)(1u << gl);
                g->position[gl][0] = use[i]->pos[0] + sx;
                g->position[gl][1] = use[i]->pos[1] + sy;
                g->position[gl][2] = d3d8_ff_eye_flip(dev) ? -use[i]->pos[2] : use[i]->pos[2];
                g->attenuation[gl][0] = a0_of[i];
                g->attenuation[gl][1] = l->attenuation1;
                g->attenuation[gl][2] = l->attenuation2;
            }
            col[3] = 0xFFu;
            if (j >= 5u) {
                g->shared[0] |= (uint8_t)(1u << (j - 4u));
            } else if (j != 0) {
                g->extra[0] |= (uint8_t)(1u << (j - 1u));
            }
        }
    }
    for (c = 0; c < 3; c++) {
        g->ambient[0][c] = byte01(a[c] * k);
    }
    g->ambient[0][3] = 0xFFu;
    g->clamped = 1u; // (Direct3D's max(0, N.L))
    // (row vectors n nwv: as GX's column-vector matrix, its transpose; in GX's eye space its z negated)
    d3d8_ff_normal_rows(dev->x.nwv, eye && d3d8_ff_eye_flip(dev), g->normal_matrix);
    if (dev->rs[WL_D3D8_RS_NORMALIZENORMALS] == 0) {
        // (S0: Direct3D lights by the normal as the world-view makes it, GX by it made unit)
        const float *w = dev->x.wv;

        for (i = 0; i < 3u && !ff->unnormal; i++) {
            const float len2 = w[4 * i] * w[4 * i] + w[4 * i + 1] * w[4 * i + 1] + w[4 * i + 2] * w[4 * i + 2];

            ff->unnormal = fabsf(len2 - 1.0f) > 2e-3f;
        }
    }
    ff->vtx_material = sources != 0;
    ff->half = half;
    ff->split = j > kept;
    ff->point = ff->pl_kept != 0;
    ff->eye = eye;
    ff->material = 0xFFFFFF00u | byte01(mat->diffuse[3]);
    return true;
}

// lightheadroom's counts of a draw's lights once chosen (not while the half waits for colour 0's range); (xi crowdlit)
// pointlit's and lightbound's of a GX-lit one
// gx_lights_impl's choice; pointvtx 2 (the dry check) asks it twice, once with the rule on in a copy: a draw the rule
// would take is flagged (pv_would) and decided as before
static bool gx_lights(WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n, uint32_t m,
                      const D3d8FfRange *rin, D3d8FfDraw *ff) {
    if (g_pointvtx == 2u) {
        D3d8FfDraw t = *ff;
        bool ok, real;

        g_pv_try = true;
        ok = gx_lights_impl(dev, decl, lamps, n, m, rin, &t, 0);
        g_pv_try = false;
        real = gx_lights_impl(dev, decl, lamps, n, m, rin, ff, 0);
        ff->pv_would = ok && !real && t.pv_flip;
        return real;
    }
    return gx_lights_impl(dev, decl, lamps, n, m, rin, ff, 0);
}

static void lh_count(WlD3d8Device *dev, const D3d8FfDraw *ff) {
    if (!ff->half_pending) {
        dev->dstats.lh_draws += ff->half ? 1u : 0u;
        dev->dstats.lh_split += ff->split ? 1u : 0u;
        dev->dstats.lh_bright += ff->bright ? 1u : 0u;
        if (ff->gx_lit) {
            dev->dstats.lh_bound_draws += ff->half && ff->by_bound ? 1u : 0u;
            dev->dstats.lh_tol_draws += ff->half && ff->by_tol ? 1u : 0u;
            dev->dstats.pl_draws += ff->point ? 1u : 0u;
            dev->dstats.pl_lights += ff->pl_kept;
            dev->dstats.pl_dropped += ff->pl_dropped;
            dev->dstats.pl_straddle += ff->pl_straddle;
            dev->dstats.pl_eye += ff->eye ? 1u : 0u;
            dev->dstats.pv_draws += ff->pv_flip ? 1u : 0u;
            dev->dstats.ff_unnormal += ff->unnormal ? 1u : 0u;
        }
    }
}

// ---- xi W7-1, prolitlog: the processor-lit draws counted (log only) and pointvtx's dry check ---
static uint32_t fnv(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;

    while (n--) {
        h = (h ^ *b++) * 16777619u;
    }
    return h;
}

// what the lighting reads besides the vertices (the lights' fields and mask, the material, the lit render states) and
// the world-view apart, then the vertices' positions, normals and colour 0
static struct {
    uint32_t id, lights, view, verts;
    bool live;
} g_rp[256];
static uint32_t g_pl_lines;

static void prolit_dry_check(WlD3d8Device *dev, const Lamp *lamps, uint32_t n, uint32_t m) {
    uint32_t i, k, bad = 0;

    for (k = 0; k < n; k++) {
        const WlD3d8Light *l = lamps[k].l;

        if (l->type != D3D8_LIGHT_POINT) {
            continue;
        }
        for (i = 0; i < m; i++) {
            float p[3], d[3], dist, den;

            point(dev->inputs[i][D3D8_VSDE_POSITION], dev->x.wv, p);
            d[0] = lamps[k].pos[0] - p[0], d[1] = lamps[k].pos[1] - p[1], d[2] = lamps[k].pos[2] - p[2];
            dist = sqrtf(dot3(d, d));
            if (dist > l->range) {
                continue;
            }
            den = l->attenuation0 + l->attenuation1 * dist + l->attenuation2 * dist * dist;
            bad += den > 1e-6f ? 0u : 1u; // (the processor's own 1 where the sum is 0, GX's not)
        }
    }
    dev->dstats.pv_dry_draws++;
    dev->dstats.pv_dry_verts += m;
    dev->dstats.pv_dry_bad += bad;
    if (bad != 0 && g_pl_lines < 64u) {
        g_pl_lines++;
        WL_LOG_W(D3D8_TAG, "pointvtx dry check: %u of %u vertices at a sum of 0 or less (the rule is wrong for this draw)",
                 (unsigned)bad, (unsigned)m);
    }
}

static void prolit_count(WlD3d8Device *dev, const Lamp *lamps, uint32_t n, uint32_t m, const D3d8FfDraw *ff) {
    const uint32_t why = ff->why < (uint8_t)WL_D3D8_FFWHY_COUNT ? ff->why : 0u;
    uint32_t id = 2166136261u, lh = 2166136261u, vh = 2166136261u, wh = 2166136261u, i, k;
    const uint32_t rs[] = {WL_D3D8_RS_AMBIENT, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, WL_D3D8_RS_AMBIENTMATERIALSOURCE,
                           WL_D3D8_RS_SPECULARMATERIALSOURCE, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, WL_D3D8_RS_COLORVERTEX,
                           WL_D3D8_RS_NORMALIZENORMALS, WL_D3D8_RS_LIGHTING, WL_D3D8_RS_SPECULARENABLE,
                           WL_D3D8_RS_VERTEXBLEND, WL_D3D8_RS_LOCALVIEWER, WL_D3D8_RS_TWOSIDEDLIGHTING};
    D3d8FfRange rl;
    float vmin_all = 3.0e38f;
    uint32_t slot, key;
    bool first_log = false;

    range_of_inputs(dev, m, true, &rl);
    // the draw's identity: its size and three vertices' positions
    id = fnv(id, &m, sizeof m);
    id = fnv(id, dev->inputs[0][D3D8_VSDE_POSITION], 12u);
    id = fnv(id, dev->inputs[m / 2u][D3D8_VSDE_POSITION], 12u);
    id = fnv(id, dev->inputs[m - 1u][D3D8_VSDE_POSITION], 12u);
    // the lights, material and states
    lh = fnv(lh, &dev->lights_on, sizeof dev->lights_on);
    for (k = 0; k < n; k++) {
        const WlD3d8Light *l = lamps[k].l;

        lh = fnv(lh, &l->type, sizeof l->type);
        lh = fnv(lh, l->diffuse, sizeof l->diffuse);
        lh = fnv(lh, l->specular, sizeof l->specular);
        lh = fnv(lh, l->ambient, sizeof l->ambient);
        lh = fnv(lh, l->position, sizeof l->position);
        lh = fnv(lh, l->direction, sizeof l->direction);
        lh = fnv(lh, &l->range, 7u * sizeof(float));
    }
    lh = fnv(lh, &dev->material, sizeof dev->material);
    for (i = 0; i < sizeof rs / sizeof rs[0]; i++) {
        lh = fnv(lh, &dev->rs[rs[i]], sizeof dev->rs[0]);
    }
    wh = fnv(wh, dev->x.wv, 16u * sizeof(float));
    wh = fnv(wh, dev->x.nwv, 9u * sizeof(float));
    wh = fnv(wh, dev->transform[0], 16u * sizeof(float)); // (the view: the lights' camera-space numbers)
    for (i = 0; i < m; i++) {
        vh = fnv(vh, dev->inputs[i][D3D8_VSDE_POSITION], 12u);
        vh = fnv(vh, dev->inputs[i][D3D8_VSDE_NORMAL], 12u);
        vh = fnv(vh, dev->inputs[i][D3D8_VSDE_DIFFUSE], 16u);
    }
    slot = (id ^ (id >> 8)) & 255u;
    key = id;
    dev->dstats.rp_draws++;
    if (!g_rp[slot].live || g_rp[slot].id != id) {
        dev->dstats.rp_new++;
    } else if (g_rp[slot].lights == lh && g_rp[slot].verts == vh && g_rp[slot].view == wh) {
        dev->dstats.rp_same++;
    } else if (g_rp[slot].lights == lh && g_rp[slot].verts == vh) {
        dev->dstats.rp_view++;
    } else if (g_rp[slot].lights != lh) {
        dev->dstats.rp_lights++;
    } else {
        dev->dstats.rp_verts++;
    }
    first_log = !g_rp[slot].live || g_rp[slot].id != id;
    g_rp[slot].live = true, g_rp[slot].id = id, g_rp[slot].lights = lh, g_rp[slot].view = wh, g_rp[slot].verts = vh;

    if (why == WL_D3D8_FFWHY_POINT_ATTEN || why == WL_D3D8_FFWHY_POINT_RANGE || why == WL_D3D8_FFWHY_POINT_AMBIENT) {
        for (k = 0; k < n; k++) {
            const WlD3d8Light *l = lamps[k].l;
            float bmin, bmax, vmin = 0.0f, den_b, den_v;

            if (l->type != D3D8_LIGHT_POINT) {
                continue;
            }
            box_distances(dev->x.wv, rl.p_lo, rl.p_hi, lamps[k].pos, &bmin, &bmax);
            bmin = bmin > 0.0f ? bmin : 0.0f;
            vertex_dmin(dev->x.wv, &rl, lamps[k].pos, &vmin);
            vmin = vmin > bmin ? vmin : bmin;
            vmin_all = vmin < vmin_all ? vmin : vmin_all;
            den_b = l->attenuation0 + l->attenuation1 * bmin + l->attenuation2 * bmin * bmin;
            den_v = l->attenuation0 + l->attenuation1 * vmin + l->attenuation2 * vmin * vmin;
            dev->dstats.pa_lights++;
            dev->dstats.pa_box0 += den_b > 1e-6f ? 0u : 1u;
            dev->dstats.pa_vtx_clear += den_b > 1e-6f || den_v > 1e-6f ? 1u : 0u;
            dev->dstats.pa_vtx_bad += den_b > 1e-6f || den_v > 1e-6f ? 0u : 1u;
            if (first_log && g_pl_lines < 64u) {
                g_pl_lines++;
                // the clock state: the first directional light's colour (the sun's, which the in-game clock moves)
                WL_LOG_I(D3D8_TAG,
                         "prolit %s: draw %08x, %u vertices, frame %u: light %u a0 %g a1 %g a2 %g range %g; nearest distance "
                         "by box %g, by vertex %g; sum at the box's %g, at the vertex's %g",
                         wl_d3d8_ff_why_name(why), (unsigned)key, (unsigned)m, (unsigned)dev->frame, (unsigned)k,
                         l->attenuation0, l->attenuation1, l->attenuation2, l->range, bmin, vmin, den_b, den_v);
            }
        }
        if (vmin_all < dev->dstats.pa_vmin || dev->dstats.pa_vmin == 0.0f) {
            dev->dstats.pa_vmin = vmin_all < 3.0e38f ? vmin_all : dev->dstats.pa_vmin;
        }
    } else if (first_log && g_pl_lines < 64u) {
        g_pl_lines++;
        WL_LOG_I(D3D8_TAG, "prolit %s: draw %08x, %u vertices, frame %u", wl_d3d8_ff_why_name(why), (unsigned)key,
                 (unsigned)m, (unsigned)dev->frame);
    }
    if (first_log && g_pl_lines < 64u) {
        for (k = 0; k < n; k++) {
            if (lamps[k].l->type == D3D8_LIGHT_DIRECTIONAL) {
                g_pl_lines++;
                WL_LOG_I(D3D8_TAG, "prolit clock state of draw %08x: the sun's colour %g %g %g", (unsigned)key,
                         lamps[k].l->diffuse[0], lamps[k].l->diffuse[1], lamps[k].l->diffuse[2]);
                break;
            }
        }
    }
}

uint32_t wl_d3d8_litkeep_mutation;
// (xi packet runtime, slice 3, zpktx 4; docs/wii.md "The packet runtime, slice 3", W7-1 step 3) The processor's lit colours kept: a
// draw lit by the processor (gx_lights refused it: a point light's attenuation at the draw's box, a bright strip with a vertex past 1)
// keeps the colours light_vertex made for its vertices, under a key of every input light_vertex reads: the lights (each enabled one's
// whole description and its numbers in the camera's space), the material, the ambient and the lighting states, the world-view and its
// normals' matrix, the format's registers, and the vertices' own inputs (the position, normal and both colours of each, hashed as the
// fetch left them). While the key repeats the colours are copied in and light_vertex is not run; the PS2's VU1 lights every vertex at
// every frame, the EE none: this is the nearest the Wii comes, the work done once per change of the lights. The draw itself (the fetch,
// the words) is as before. Exact by construction (a function of its inputs, all keyed); its dry check lights one hit in N again and
// compares the colours to the bit. Only a draw the caller names (wl_d3d8_litkeep_next: the zone's old path) and only while on; the
// colours are the heap's (MEM2's), capped, the least recently used given up first
enum { LK_SLOTS = 64 };
typedef struct LkEntry {
    uint64_t lkey, vkey;
    uint32_t m, used, bytes;
    float *col; // m x 8: each vertex's DIFFUSE, then SPECULAR, as light_vertex leaves them
} LkEntry;
static struct {
    bool on, next, next_bound; // (the review: next is the named draw's alone: bound to the device's draw number at its first light step)
    uint32_t next_draw;
    uint32_t cap, bytes, clock, dry_every, dry_tick;
    LkEntry *e; // (LK_SLOTS, the heap's: made when on, freed when off; nothing of it in MEM1's statics)
    WlD3d8LitKeepStats st;
} g_lk;

void wl_d3d8_set_litkeep(bool on, uint32_t cap_bytes, uint32_t dry_every) {
    unsigned k;

    if (!on && g_lk.e != NULL) {
        for (k = 0; k < LK_SLOTS; k++) {
            free(g_lk.e[k].col);
        }
        free(g_lk.e);
        g_lk.e = NULL;
        g_lk.bytes = 0;
    }
    if (on && g_lk.e == NULL) {
        g_lk.e = (LkEntry *)calloc(LK_SLOTS, sizeof *g_lk.e);
    }
    g_lk.on = on && g_lk.e != NULL, g_lk.next = false, g_lk.cap = cap_bytes, g_lk.dry_every = dry_every, g_lk.dry_tick = 0;
}
void wl_d3d8_litkeep_next(void) {
    g_lk.next = g_lk.on, g_lk.next_bound = false;
}
void wl_d3d8_litkeep_cancel(void) {
    g_lk.next = false;
}
void wl_d3d8_litkeep_stats(WlD3d8LitKeepStats *out) {
    *out = g_lk.st;
    out->bytes = g_lk.bytes, out->cap = g_lk.cap;
}

// (a hash two lanes wide, a word at a time: the keys' inputs as their bytes)
typedef struct {
    uint32_t a, b;
} LkHash;
static inline void lk_put(LkHash *h, const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    size_t i;

    for (i = 0; i + 4u <= n; i += 4u) {
        uint32_t w;

        memcpy(&w, s + i, 4);
        h->a = (h->a ^ w) * 16777619u;
        h->b = (h->b + w) * 0x9E3779B1u;
        h->b ^= h->b >> 15;
    }
    for (; i < n; i++) {
        h->a = (h->a ^ s[i]) * 16777619u;
        h->b = (h->b + s[i]) * 0x85EBCA77u;
    }
}
static inline uint64_t lk_done(const LkHash *h) {
    const uint64_t k = (uint64_t)h->a << 32 | h->b;
    return k ? k : 1u;
}

// every input light_vertex reads but the vertices: the lights (whole, and their numbers in the camera's space), the material, the
// lighting states, the world-view and its normals' matrix, the format's registers
static uint64_t lk_lights_key(const WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n) {
    static const WlD3d8Rs rs[] = {WL_D3D8_RS_AMBIENT, WL_D3D8_RS_COLORVERTEX, WL_D3D8_RS_DIFFUSEMATERIALSOURCE,
                                  WL_D3D8_RS_SPECULARMATERIALSOURCE, WL_D3D8_RS_AMBIENTMATERIALSOURCE,
                                  WL_D3D8_RS_EMISSIVEMATERIALSOURCE, WL_D3D8_RS_NORMALIZENORMALS, WL_D3D8_RS_SPECULARENABLE,
                                  WL_D3D8_RS_LOCALVIEWER, WL_D3D8_RS_LIGHTING};
    LkHash h = {0x811C9DC5u, 0x1B873593u};
    uint32_t i, v[sizeof rs / sizeof rs[0] + 2];

    lk_put(&h, &n, 4);
    for (i = 0; i < n && !(wl_d3d8_litkeep_mutation & 2u); i++) {
        lk_put(&h, lamps[i].l, sizeof *lamps[i].l);
        lk_put(&h, lamps[i].pos, sizeof lamps[i].pos);
        lk_put(&h, lamps[i].dir, sizeof lamps[i].dir);
        lk_put(&h, &lamps[i].cos_theta, 4);
        lk_put(&h, &lamps[i].cos_phi, 4);
    }
    if (!(wl_d3d8_litkeep_mutation & 4u)) {
        lk_put(&h, &dev->material, sizeof dev->material);
    }
    for (i = 0; i < sizeof rs / sizeof rs[0]; i++) {
        v[i] = (wl_d3d8_litkeep_mutation & 8u) ? 0u : dev->rs[rs[i]];
    }
    v[i++] = decl != NULL && !(wl_d3d8_litkeep_mutation & 16u) ? decl->regs : 0u;
    v[i++] = (uint32_t)((wl_d3d8_litkeep_mutation & 1u) ? 0u : 1u);
    lk_put(&h, v, sizeof v);
    if (!(wl_d3d8_litkeep_mutation & 1u)) {
        lk_put(&h, dev->x.wv, sizeof dev->x.wv);
        lk_put(&h, dev->x.nwv, sizeof dev->x.nwv);
    }
    return lk_done(&h);
}

// the vertices' inputs light_vertex reads: each one's position, normal and two colours as the fetch left them
static uint64_t lk_vertices_key(const WlD3d8Device *dev, uint32_t m) {
    LkHash h = {0x2545F491u, 0x9E3779B9u};
    const uint32_t mut = wl_d3d8_litkeep_mutation; // (read once: the loop is the key's cost)
    uint32_t i;

    lk_put(&h, &m, 4);
    for (i = 0; i < m; i++) {
        const float(*in)[4] = (const float(*)[4])dev->inputs[i];

        if (!(mut & 32u)) {
            lk_put(&h, in[D3D8_VSDE_POSITION], 12);
        }
        if (!(mut & 64u)) {
            lk_put(&h, in[D3D8_VSDE_NORMAL], 12);
        }
        if (!(mut & 128u)) {
            lk_put(&h, in[D3D8_VSDE_DIFFUSE], 16);
            lk_put(&h, in[D3D8_VSDE_SPECULAR], 16);
        }
    }
    return lk_done(&h);
}

// the lighting loop of d3d8_ff_begin for a draw the caller named: the kept colours where the key repeats, else lit and kept
static void lk_light(WlD3d8Device *dev, const D3d8Decl *decl, const Lamp *lamps, uint32_t n, uint32_t m) {
    const uint64_t lkey = lk_lights_key(dev, decl, lamps, n), vkey = lk_vertices_key(dev, m);
    const uint32_t bytes = m * 32u;
    LkEntry *hit = NULL, *slot = NULL;
    uint32_t i, k;

    for (k = 0; k < LK_SLOTS; k++) {
        LkEntry *e = &g_lk.e[k];

        if (e->col != NULL && e->lkey == lkey && e->vkey == vkey && e->m == m) {
            hit = e;
            break;
        }
    }
    if (hit != NULL) {
        hit->used = ++g_lk.clock;
        if (g_lk.dry_every != 0u && ++g_lk.dry_tick >= g_lk.dry_every) {
            // (the dry check: lit again, the processor's colours against the kept, to the bit; the fresh ones drawn)
            bool same = true;

            g_lk.dry_tick = 0;
            for (i = 0; i < m; i++) {
                light_vertex(dev, decl, dev->inputs[i], lamps, n);
                same = same && memcmp(dev->inputs[i][D3D8_VSDE_DIFFUSE], hit->col + 8u * i, 16) == 0 &&
                       memcmp(dev->inputs[i][D3D8_VSDE_SPECULAR], hit->col + 8u * i + 4u, 16) == 0;
            }
            g_lk.st.dry++;
            g_lk.st.dry_different += same ? 0u : 1u;
            return;
        }
        for (i = 0; i < m; i++) {
            memcpy(dev->inputs[i][D3D8_VSDE_DIFFUSE], hit->col + 8u * i, 16);
            memcpy(dev->inputs[i][D3D8_VSDE_SPECULAR], hit->col + 8u * i + 4u, 16);
        }
        g_lk.st.hits++;
        g_lk.st.hit_vertices += m;
        return;
    }
    for (i = 0; i < m; i++) {
        light_vertex(dev, decl, dev->inputs[i], lamps, n);
    }
    g_lk.st.made++;
    g_lk.st.made_vertices += m;
    if (bytes == 0u || bytes > g_lk.cap) {
        g_lk.st.refused++;
        return;
    }
    // (room: the least recently used given up until the cap holds it; a slot: an empty one, else the least recently used)
    for (;;) {
        LkEntry *lru = NULL;

        for (k = 0; k < LK_SLOTS; k++) {
            LkEntry *e = &g_lk.e[k];

            if (e->col == NULL) {
                slot = slot != NULL ? slot : e;
            } else if (lru == NULL || g_lk.clock - e->used > g_lk.clock - lru->used) {
                lru = e;
            }
        }
        if (g_lk.bytes + bytes <= g_lk.cap && slot != NULL) {
            break;
        }
        if (lru == NULL) {
            g_lk.st.refused++;
            return;
        }
        g_lk.bytes -= lru->bytes;
        free(lru->col);
        memset(lru, 0, sizeof *lru);
        g_lk.st.evicted++;
        slot = NULL;
    }
    slot->col = (float *)malloc(bytes);
    if (slot->col == NULL) {
        g_lk.st.refused++;
        return;
    }
    for (i = 0; i < m; i++) {
        memcpy(slot->col + 8u * i, dev->inputs[i][D3D8_VSDE_DIFFUSE], 16);
        memcpy(slot->col + 8u * i + 4u, dev->inputs[i][D3D8_VSDE_SPECULAR], 16);
    }
    slot->lkey = lkey, slot->vkey = vkey, slot->m = m, slot->bytes = bytes, slot->used = ++g_lk.clock;
    g_lk.bytes += bytes;
}

void d3d8_ff_begin(WlD3d8Device *dev, uint32_t m, const D3d8Decl *decl, uint8_t xf_why, D3d8FfDraw *ff) {
    Lamp lamps[8];
    uint32_t n = 0, i;
    bool lk = false;

    if (g_lk.next) {
        // (xi packet runtime, slice 3's review, zpktx 4: the named draw's alone. Bound to the device's draw at its first light step;
        // consumed at its vertices' (whatever lights them: GX's lights, a diagnostic's path); a later draw's step finds another number
        // and drops it, so that a draw the caller did not name (a character's, the processor-lit) never keeps its colours)
        if (!g_lk.next_bound) {
            g_lk.next_bound = true, g_lk.next_draw = dev->draw;
        }
        if (g_lk.next_draw != dev->draw) {
            g_lk.next = false;
        } else if (m != 0u) {
            lk = true, g_lk.next = false;
        }
    }
    memset(ff, 0, sizeof *ff);
    blend(dev, m);
    d3d8_ff_world_view(dev, dev->transform[6], dev->x.wv, dev->x.nwv); // (xi zone Z3: the run's own, one body)
    dev->x.wv_ok = true;
    if (dev->rs[WL_D3D8_RS_LIGHTING] == 0) {
        return;
    }
    if (dev->rs[WL_D3D8_RS_TWOSIDEDLIGHTING] != 0) {
        d3d8_differs(dev, D3D8_DIF_TWO_SIDED, 1);
    }
    n = lamps_of(dev, lamps);
    ff->gx_lit = xf_why == 0 && gx_lights(dev, decl, lamps, n, m, NULL, ff);
    if (xf_why != 0) {
        ff->why = xf_why;
    }
    lh_count(dev, ff);
    dev->x.ff_last_why = ff->gx_lit ? 0u : ff->why;
    if (ff->gx_lit) {
        return;
    }
    if (n != 0) {
        d3d8_differs(dev, D3D8_DIF_LIGHT_PROCESSOR, n);
    }
    if (m != 0) {
        // (S0: the processor's lighting, by its reason)
        const uint32_t why = ff->why < (uint8_t)WL_D3D8_FFWHY_COUNT ? ff->why : 0u;

        dev->dstats.ff_cpu_draws++;
        dev->dstats.ff_cpu_vertices += m;
        dev->dstats.ff_cpu_why[why] += m;
        dev->dstats.ff_cpu_why_draws[why]++;
        if (ff->pv_would) {
            prolit_dry_check(dev, lamps, n, m); // (pointvtx 2: the rule's draw, its vertices' sums)
        }
        if (g_prolitlog) {
            prolit_count(dev, lamps, n, m, ff);
            {
                const uint64_t t1 = wl_platform_time_us();

                for (i = 0; i < m; i++) {
                    light_vertex(dev, decl, dev->inputs[i], lamps, n);
                }
                dev->dstats.ff_cpu_why_us[why] += (uint32_t)(wl_platform_time_us() - t1);
            }
            if (why == WL_D3D8_FFWHY_BRIGHT_INEXACT) {
                for (i = 0; i < m; i++) {
                    const float *c = dev->inputs[i][D3D8_VSDE_DIFFUSE];

                    dev->dstats.bi_verts++;
                    dev->dstats.bi_clamped += c[0] >= 1.0f || c[1] >= 1.0f || c[2] >= 1.0f ? 1u : 0u;
                }
            }
            return;
        }
    }
    if (g_brightvtx == 2u && m != 0u && (ff->bv_dry || (dev->x.bv_pend != 0 && dev->x.bv_pend_n == m))) {
        // (xi brightvtx's dry check) the draw the vertices would have taken at half, lit by the processor as before: no
        // vertex's colour past 1, nor its sum past 2 (out = Mv S, so S = out / Mv where Mv is above 0); and the external
        // begin's verdict from the caller's arrays against this one from the vertices fetched
        uint32_t bad = 0, c;

        for (i = 0; i < m; i++) {
            float c0[3];
            const float *o = dev->inputs[i][D3D8_VSDE_DIFFUSE];

            memcpy(c0, dev->inputs[i][D3D8_VSDE_DIFFUSE], sizeof c0);
            light_vertex(dev, decl, dev->inputs[i], lamps, n);
            for (c = 0; c < 3u; c++) {
                if (!(o[c] <= 1.0f) || (c0[c] > 0.0f && !(o[c] <= 2.0f * c0[c] * (1.0f + 1e-6f)))) {
                    bad++;
                    break;
                }
            }
        }
        if (ff->bv_dry) {
            dev->dstats.bv_dry_draws++;
            dev->dstats.bv_dry_vertices += m;
            dev->dstats.bv_dry_bad += bad;
        }
        if (dev->x.bv_pend != 0 && dev->x.bv_pend_n == m) {
            dev->dstats.bv_dry_differ += (dev->x.bv_pend > 0) != ff->bv_dry ? 1u : 0u;
            dev->dstats.bv_dry_bad += !ff->bv_dry && dev->x.bv_pend > 0 ? bad : 0u;
        }
        dev->x.bv_pend = 0;
        return;
    }
    if (lk) {
        // (xi packet runtime, slice 3, zpktx 4: the colours kept, the caller's named draw)
        lk_light(dev, decl, lamps, n, m);
        return;
    }
    for (i = 0; i < m; i++) {
        light_vertex(dev, decl, dev->inputs[i], lamps, n);
    }
}

bool d3d8_ff_known(WlD3d8Device *dev, const D3d8Decl *decl, const D3d8FfRange *r, D3d8FfDraw *ff) {
    Lamp lamps[8];
    uint32_t n;

    if (ff->half_pending && !ff->pt_pending && half_exact(r->c_lo, r->c_hi, ff->lh_b, ff->lh_a, 0.0f)) {
        ff->half_pending = false; // (at half, as gx_lights programmed it: exact for these colours)
        ff->by_bound = !(half_may(ff->lh_bl, ff->lh_a) && half_exact(r->c_lo, r->c_hi, ff->lh_bl, ff->lh_a, 0.0f));
        lh_count(dev, ff);
        dev->x.ff_last_why = 0;
        return true;
    }
    n = lamps_of(dev, lamps);
    ff->gx_lit = gx_lights(dev, decl, lamps, n, 0u, r, ff);
    dev->x.ff_last_why = ff->gx_lit ? 0u : ff->why;
    if (ff->gx_lit) {
        lh_count(dev, ff); // (else counted where d3d8_ff_begin lights the vertices fetched)
    }
    return ff->gx_lit;
}

bool d3d8_ff_zone_market(WlD3d8Device *dev, const D3d8Decl *decl, const D3d8FfRange *r, D3d8FfDraw *ff) {
    const uint8_t why = ff->why;
    Lamp lamps[8];

    if ((why != WL_D3D8_FFWHY_POINT_ATTEN && why != WL_D3D8_FFWHY_BRIGHT_INEXACT) ||
        dev->rs[WL_D3D8_RS_TWOSIDEDLIGHTING] || !d3d8_ff_lamp_ok(dev)) {
        return false;
    }
    const uint32_t n = lamps_of(dev, lamps);
    ff->gx_lit = gx_lights_impl(dev, decl, lamps, n, 0u, r, ff, why);
    return ff->gx_lit;
}

// (xi packet runtime, zpktfast, 2026-11-26; written for the port: docs/wii.md "The zone's hit made straight") whether
// d3d8_ff_lamp may stand for d3d8_ff_begin with no vertices then d3d8_ff_known: no vertex blending (begin's blend() then
// does nothing; gx_lights refuses a blend anyway) and no draw named for zpktx 4's kept colours (begin's first lines bind or
// drop that name: left to begin)
bool d3d8_ff_lamp_ok(const WlD3d8Device *dev) {
    return dev->rs[WL_D3D8_RS_VERTEXBLEND] == 0 && !g_lk.next;
}

// (zpktfast) the light step of the runtime's instance sets in one: what d3d8_ff_begin(dev, 0, decl, 0) then, its half or a
// point light's choice pending, d3d8_ff_known with the external draw's range give, for a draw d3d8_ff_lamp_ok takes, with
// LIGHTING on and the world-view the device's (dev->x.wv, nwv: d3d8_ff_world_view of transform[6], the caller's).
//  - Every refusal of gx_lights before its pending branches (the light count, specular, blending, the sources, a spot, a
//    point light's attenuation, the eye) reads no range: begin's refuses where this one does, and no later one is begin's
//    (a pending begin is GX-lit).
//  - A point light among the lamps: begin's gx_lights (m 0, no range) leaves the choice pending (pt_pending), which
//    d3d8_ff_known makes by gx_lights with the range: the one call here.
//  - Directional lights alone: begin's gx_lights with no range is final where it cannot take the half (can_half false:
//    nothing of gx_lights then reads the range: its colours' most only multiply a point light's errors); where it can,
//    it waits, and d3d8_ff_known takes the half when half_exact(range, B, A) holds, the same test gx_lights with the
//    range makes first (A and B the same numbers: neither reads the range), with the lights begin made at half, which
//    gx_lights with the range makes the same (nothing after the choice reads the range without a point light); else it
//    asks gx_lights with the range, as here.
// vcolit's colour range is given where begin would find the material the vertex's (gx_sources' answer, before gx_lights
// asks it) and the draw gives colour 0 (no_range: never, a test's mutation). The lamps are made once (lamps_of: begin's
// and d3d8_ff_known's are the same numbers). *pend: begin would have left the choice pending (the caller's set then
// holds the range's use, and for the half alone begin's A and B: ff->ch_a, ch_b), *pt: for a point light; *vrange: the
// range's colours given
bool d3d8_ff_lamp(WlD3d8Device *dev, const D3d8Decl *decl, const WlD3d8External *x, bool no_range, bool *vrange,
                  bool *pend, bool *pt, D3d8FfDraw *ff) {
    Lamp lamps[8];
    D3d8FfRange rg;
    uint8_t why = 0;
    uint32_t n, k;
    bool vr, any_point = false;

    memset(ff, 0, sizeof *ff);
    if (dev->rs[WL_D3D8_RS_TWOSIDEDLIGHTING] != 0) {
        d3d8_differs(dev, D3D8_DIF_TWO_SIDED, 1);
    }
    n = lamps_of(dev, lamps);
    for (k = 0; k < n; k++) {
        any_point = any_point || lamps[k].l->type == D3D8_LIGHT_POINT;
    }
    vr = !no_range && x->direct && x->has_color && gx_sources(dev, decl, &why) > 0;
    for (k = 0; k < 3u; k++) {
        rg.c_lo[k] = vr ? x->color_lo[k] : 0.0f;
        rg.c_hi[k] = vr ? x->color_hi[k] : 1.0f;
        rg.p_lo[k] = x->box_lo[k];
        rg.p_hi[k] = x->box_hi[k];
    }
    rg.p_known = x->box_known;
    rg.vpos = NULL, rg.vstep = rg.vcount = 0;
    dev->x.bv_vtx = vr && x->vtx != NULL && x->vtx_n != 0u ? x->vtx : NULL;
    dev->x.bv_n = dev->x.bv_vtx != NULL ? x->vtx_n : 0u;
    dev->x.bv_key = x->vtx_key;
    ff->gx_lit = gx_lights(dev, decl, lamps, n, 0u, &rg, ff);
    dev->x.bv_vtx = NULL;
    dev->x.bv_n = 0u;
    dev->x.ff_last_why = ff->gx_lit ? 0u : ff->why;
    if (ff->gx_lit) {
        lh_count(dev, ff); // (d3d8_ff_known's; the caller puts the device's light counters back, as begin's are)
    }
    *vrange = vr;
    *pt = ff->gx_lit && any_point;
    *pend = ff->gx_lit && (any_point || ff->can_half);
    return ff->gx_lit;
}

void d3d8_ff_layout(const D3d8FfDraw *ff, WlGxDirectLayout *layout) {
    if (ff->gx_lit && ff->vtx_material) {
        layout->lit = 1u;        // COLOR0 lit, its material the vertex's colour 0, sent (its alpha the vertex's)
        layout->lit_vertex = 1u; // (vcolit)
    } else if (ff->gx_lit) {
        layout->lit = 1u;             // COLOR0 lit (its alpha the register's)
        layout->colors_register |= 1u; // colour 0 not sent: the material register
    }
}

void d3d8_ff_lighting(const D3d8FfDraw *ff) {
    if (ff->gx_lit) {
        wl_gx_direct_lighting(&ff->lighting);
        if (!ff->vtx_material) {
            wl_gx_direct_material(0, ff->material);
        }
    }
}

// ---- texture coordinates ------------------------------------------------------------------------------

// the source vector of a fixed-function stage's coordinate set (v[9 + set]): the components its type has, then
// 1, then 0s (a FLOAT2's (u, v, 1, 0), Direct3D's convention for the texture transform)
static void set_source(const D3d8Decl *decl, const float (*v)[4], uint32_t set, float *src) {
    uint32_t reg = D3D8_VSDE_TEXCOORD0 + (set & 3u), i, n = 2;

    for (i = 0; i < decl->count; i++) {
        if (decl->el[i].reg == reg) {
            n = (decl->el[i].type >> 4) & 0xFu;
        }
    }
    memcpy(src, v[reg], 4u * sizeof(float));
    if (n < 4u) {
        src[n] = 1.0f;
        for (i = n + 1u; i < 4u; i++) {
            src[i] = 0.0f;
        }
    }
}

// a generated coordinate (D3DTSS_TCI_*) of vertex v, false for a mode the device does not know
static bool generate(WlD3d8Device *dev, uint32_t mode, const D3d8Decl *decl, const float (*v)[4], float *src) {
    float p[3], n[3] = {0, 0, 0}, e[3], r[3], k;

    if (mode == D3D8_TCI_OBJECT) {
        memcpy(src, v[D3D8_VSDE_POSITION], 3u * sizeof(float));
        src[3] = 1.0f;
        return true;
    }
    if (!dev->x.wv_ok) {
        mul4(dev->transform[6], dev->transform[0], dev->x.wv);
        normal_matrix(dev->x.wv, dev->x.nwv);
        dev->x.wv_ok = true;
    }
    point(v[D3D8_VSDE_POSITION], dev->x.wv, p);
    if (has_reg(decl, D3D8_VSDE_NORMAL)) {
        vec3(v[D3D8_VSDE_NORMAL], dev->x.nwv, n);
        normalize3(n);
    }
    src[3] = 1.0f;
    switch (mode) {
    case D3D8_TCI_CAMERASPACENORMAL:
        memcpy(src, n, sizeof n);
        return true;
    case D3D8_TCI_CAMERASPACEPOSITION:
        memcpy(src, p, sizeof p);
        return true;
    case D3D8_TCI_CAMERASPACEREFLECTIONVECTOR:
    case D3D8_TCI_SPHERE:
        // E toward the eye (LOCALVIEWER) or along -z; R = 2 (E.N) N - E
        if (dev->rs[WL_D3D8_RS_LOCALVIEWER] != 0) {
            e[0] = -p[0];
            e[1] = -p[1];
            e[2] = -p[2];
            normalize3(e);
        } else {
            e[0] = 0.0f;
            e[1] = 0.0f;
            e[2] = -1.0f;
        }
        k = 2.0f * dot3(e, n);
        r[0] = k * n[0] - e[0];
        r[1] = k * n[1] - e[1];
        r[2] = k * n[2] - e[2];
        if (mode == D3D8_TCI_SPHERE) {
            // (OpenGL's: m = 2 |R + (0, 0, 1)| with its z toward the eye (Direct3D's -z), t down)
            float mm = 2.0f * sqrtf(r[0] * r[0] + r[1] * r[1] + (1.0f - r[2]) * (1.0f - r[2]));

            d3d8_differs(dev, D3D8_DIF_SPHERE_TEXGEN, mode);
            mm = mm > 1e-20f ? mm : 1.0f;
            src[0] = r[0] / mm + 0.5f;
            src[1] = 0.5f - r[1] / mm;
            src[2] = 1.0f;
            src[3] = 0.0f;
            return true;
        }
        memcpy(src, r, sizeof r);
        return true;
    default:
        return false;
    }
}

void d3d8_ff_texcoord(WlD3d8Device *dev, uint32_t stage, const D3d8Decl *decl, const float (*v)[4],
                      const D3d8Combine *c, float out[2]) {
    uint32_t tci = dev->tss[stage][WL_D3D8_TSS_TEXCOORDINDEX], flags = dev->tss[stage][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS];
    float src[4], t[4];

    if ((tci & 0xFFFF0000u) == 0 || !generate(dev, tci & 0xFFFF0000u, decl, v, src)) {
        if ((tci & 0xFFFF0000u) != 0) {
            d3d8_unsupported(dev, D3D8_UNS_TEXGEN, tci);
        }
        set_source(decl, v, tci, src);
    }
    if ((flags & 0xFFu) != 0) {
        const float *m = dev->transform[2 + stage];
        unsigned k;

        for (k = 0; k < 4; k++) {
            t[k] = src[0] * m[k] + src[1] * m[4 + k] + src[2] * m[8 + k] + src[3] * m[12 + k];
        }
        if (flags & 0x100u) {
            d3d8_unsupported(dev, D3D8_UNS_PROJECTED_TEXCOORD, flags);
        }
        d3d8_tex_coord(dev, stage, t, c, out);
        return;
    }
    d3d8_tex_coord(dev, stage, src, c, out);
}

// ---- fetchlive: the registers a fixed-function draw reads -----------------------------------------------------------
// The fetch fills each register of `live` the declaration has not with the current value at every vertex, and converts
// each it has (vertex.c fetch_draw); D3D8_FF_INPUTS made it fill and convert the blend weights, the normal, colour 1 and
// four coordinate sets for every vertex whatever the draw read of them. A fixed-function draw reads: the position; colour
// 0 (the vertices' colour, lit or not: gx_vertex sends it, the processor's lighting writes it); the blend weights and
// the normal with VERTEXBLEND (blend); the normal when lit (GX's lights or the processor's) or when a stage's coordinate
// is generated from it (CAMERASPACENORMAL, CAMERASPACEREFLECTIONVECTOR, SPHERE: generate); colour 1 when the vertices
// send it (the combine's two colours: a stage's SPECULAR, SPECULARENABLE, vertex fog) or a material source is it; stage
// n's coordinate set (TEXCOORDINDEX's) for each stage whose coordinates are made (the combine's; before it, every
// enabled stage, a pixel shader's every stage). "d3d8fetchliveold" (WL_XB_D3D8FETCHLIVEOLD=1): D3D8_FF_INPUTS, as
// before.
static bool g_fetchlive_old; // (the switch d3d8fetchliveold: wl_d3d8_set_fetchlive_old)

void wl_d3d8_set_fetchlive_old(bool on) {
    if (on && !g_fetchlive_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws: every register the fixed function may read fetched (d3d8fetchliveold)");
    }
    g_fetchlive_old = on;
}

bool d3d8_fetchlive_old(void) {
    return g_fetchlive_old;
}

// (before the combine) whether a stage's argument is colour 1, SPECULARENABLE or vertex fog: the combine's two colours
static bool ff_two_colors(const WlD3d8Device *dev, uint32_t *stages) {
    bool two = dev->rs[WL_D3D8_RS_SPECULARENABLE] != 0 || d3d8_fog_vertex(dev);
    uint32_t s, k;

    *stages = 0u;
    for (s = 0; s < D3D8_STAGES; s++) {
        static const WlD3d8Tss args[6] = {WL_D3D8_TSS_COLORARG0, WL_D3D8_TSS_COLORARG1, WL_D3D8_TSS_COLORARG2,
                                          WL_D3D8_TSS_ALPHAARG0, WL_D3D8_TSS_ALPHAARG1, WL_D3D8_TSS_ALPHAARG2};
        const uint32_t cop = dev->tss[s][WL_D3D8_TSS_COLOROP];

        if (cop <= D3D8_TOP_DISABLE || cop > D3D8_TOP_BUMPENVMAPLUMINANCE) {
            break; // (combine.c ff_combine's last stage)
        }
        *stages |= 1u << s;
        for (k = 0; k < 6u; k++) {
            two = two || (dev->tss[s][args[k]] & D3D8_TA_SELECTMASK) == D3D8_TA_SPECULAR;
        }
    }
    return two;
}

uint32_t d3d8_ff_live(const WlD3d8Device *dev, const D3d8Combine *c, bool rhw, bool all) {
    const bool lit = !rhw && dev->rs[WL_D3D8_RS_LIGHTING] != 0;
    uint32_t live = 1u << D3D8_VSDE_POSITION | 1u << D3D8_VSDE_DIFFUSE, stages, n;
    bool two;

    if (g_fetchlive_old || all) {
        return D3D8_FF_INPUTS;
    }
    if (c != NULL) {
        stages = c->texcoords & ((1u << D3D8_STAGES) - 1u);
        two = c->colors >= 2u;
    } else {
        two = ff_two_colors(dev, &stages);
    }
    if (!rhw && dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0) {
        live |= 1u << D3D8_VSDE_BLENDWEIGHT | 1u << D3D8_VSDE_NORMAL;
    }
    if (lit) {
        live |= 1u << D3D8_VSDE_NORMAL;
        if (dev->rs[WL_D3D8_RS_COLORVERTEX] != 0 && (dev->rs[WL_D3D8_RS_DIFFUSEMATERIALSOURCE] == D3D8_MCS_COLOR2 ||
                                                     dev->rs[WL_D3D8_RS_AMBIENTMATERIALSOURCE] == D3D8_MCS_COLOR2 ||
                                                     dev->rs[WL_D3D8_RS_SPECULARMATERIALSOURCE] == D3D8_MCS_COLOR2 ||
                                                     dev->rs[WL_D3D8_RS_EMISSIVEMATERIALSOURCE] == D3D8_MCS_COLOR2)) {
            live |= 1u << D3D8_VSDE_SPECULAR; // (light_vertex's source)
        }
    }
    if (two) {
        live |= 1u << D3D8_VSDE_SPECULAR;
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        const uint32_t tci = dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX], mode = tci & 0xFFFF0000u;

        if (!(stages & (1u << n))) {
            continue;
        }
        if (mode == D3D8_TCI_CAMERASPACENORMAL || mode == D3D8_TCI_CAMERASPACEREFLECTIONVECTOR ||
            mode == D3D8_TCI_SPHERE) {
            live |= 1u << D3D8_VSDE_NORMAL; // (generate: the position and the normal)
        } else if (mode != D3D8_TCI_CAMERASPACEPOSITION && mode != D3D8_TCI_OBJECT) {
            live |= 1u << (D3D8_VSDE_TEXCOORD0 + (tci & 3u)); // (the set as sent; a mode not known: set_source's)
        }
    }
    return live;
}

// ---- ffarrays: a fixed-function draw from the vertex buffer's arrays ------------------------------------------------
// A draw GX's transform unit takes (its position as fetched) that is unlit or lit by GX's lights (d3d8_ff_begin's
// gx_lit), each sampled stage's coordinate a two-number set of the vertex's (no generated coordinate, no PROJECTED, not
// a cube map's or a volume's), no pixel shader, made nothing of by the processor at each vertex but what the
// arrays hold (vbcache.c, the same as a vertex program's): v0 and each set's register as fetched, the normal GX lights
// by, a colour's word as fetched. A stage's texture transform and a linear texture's scale become GX's texgen matrix
// from the set (GX's input (s, t, 1, 1), Direct3D's FLOAT2 (u, v, 1, 0): the third column the transform's third row,
// the fourth 0), within a rounding of the processor's; with neither, the coordinate is the set as sent, to the bit.
// "d3d8ffarraysold" (WL_XB_D3D8FFARRAYSOLD=1): every such vertex fetched, made and sent, as before.

static bool g_ffarrays_old; // (the switch d3d8ffarraysold: wl_d3d8_set_ffarrays_old)

void wl_d3d8_set_ffarrays_old(bool on) {
    if (on && !g_ffarrays_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws: every vertex fetched, made and sent (d3d8ffarraysold)");
    }
    g_ffarrays_old = on;
}

bool d3d8_ffarrays_old(void) {
    return g_ffarrays_old;
}

// the components of the declaration's element of register reg (the later of two, as the fetch's), 0: none
static uint32_t element_comps(const D3d8Decl *decl, uint32_t reg) {
    uint32_t i, n = 0;

    for (i = 0; i < decl->count; i++) {
        if (decl->el[i].reg == reg) {
            n = (decl->el[i].type >> 4) & 0xFu;
        }
    }
    return n;
}

static uint32_t rgba_of(const float *v) {
    return (uint32_t)byte01(v[0]) << 24 | (uint32_t)byte01(v[1]) << 16 | (uint32_t)byte01(v[2]) << 8 | byte01(v[3]);
}

bool d3d8_ff_cached(WlD3d8Device *dev, const D3d8Combine *c, const D3d8Decl *decl, const D3d8FfDraw *ff,
                    D3d8CachedDraw *out) {
    D3d8ProgramWords *pw = &dev->words;
    D3d8Derived *dv = &out->derived;
    const uint32_t stages = c->texcoords & ((1u << D3D8_STAGES) - 1u);
    const bool lit = dev->rs[WL_D3D8_RS_LIGHTING] != 0;
    float tg[D3D8_STAGES][2][4];
    uint32_t n, k, sent = 0, texgen = 0, regs = 1u << D3D8_VSDE_POSITION;

    if (lit && (!ff->gx_lit || !has_reg(decl, D3D8_VSDE_NORMAL))) {
        dev->dstats.ffa_refused_lit++;
        return false;
    }
    if (c->colors > 2u || (c->texcoords & ~((1u << D3D8_STAGES) - 1u)) != 0 ||
        ((c->x.sphere | c->x.volume) & stages) != 0 || !has_reg(decl, D3D8_VSDE_POSITION)) {
        dev->dstats.ffa_refused_other++;
        return false;
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        const uint32_t tci = dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX];
        const uint32_t flags = dev->tss[n][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS];
        const uint32_t reg = D3D8_VSDE_TEXCOORD0 + (tci & 3u);

        if (!(stages & (1u << n))) {
            continue;
        }
        if ((tci & 0xFFFF0000u) != 0 || (flags & 0x100u) != 0 || element_comps(decl, reg) != 2u) {
            dev->dstats.ffa_refused_coords++;
            return false; // (a generated coordinate, a projected one, a set of another size: the processor's)
        }
        for (k = 0; k < 2u; k++) {
            // (t[k] = u m[k] + v m[4 + k] + m[8 + k] (+ 0 m[12 + k]), times the stage's scale: d3d8_ff_texcoord's)
            const float *m = dev->transform[2 + n];
            const float s = c->scale[n][k];
            const bool xform = (flags & 0xFFu) != 0;

            tg[n][k][0] = (xform ? m[k] : k == 0 ? 1.0f : 0.0f) * s;
            tg[n][k][1] = (xform ? m[4 + k] : k == 1 ? 1.0f : 0.0f) * s;
            tg[n][k][2] = (xform ? m[8 + k] : 0.0f) * s;
            tg[n][k][3] = 0.0f;
        }
        if (tg[n][0][0] != 1.0f || tg[n][0][1] != 0.0f || tg[n][0][2] != 0.0f || tg[n][1][0] != 0.0f ||
            tg[n][1][1] != 1.0f || tg[n][1][2] != 0.0f) {
            texgen |= 1u << n; // (else the set as sent: the identity)
        }
        sent |= 1u << n;
        regs |= 1u << reg;
    }
    memset(dv, 0, sizeof *dv);
    out->count = 0;
    if (lit) {
        // (GX's lights: the normal as fetched in the arrays, colour 0 the register d3d8_ff_lighting sets; one colour;
        // vcolit: a material of the vertex's colour, colour 0 the declaration's DIFFUSE in the arrays too, as fetched)
        dv->lit = 1;
        dv->normal = D3D8_VSDE_NORMAL;
        dv->regs |= 1u << D3D8_VSDE_NORMAL;
        if (ff->vtx_material) {
            dv->colors = 1u;
            dv->regs |= 1u << D3D8_VSDE_DIFFUSE;
        }
    } else {
        for (k = 0; k < c->colors; k++) {
            // (a colour of the declaration's in the arrays, as fetched; else the current value's word at every vertex)
            const uint32_t reg = k == 0 ? D3D8_VSDE_DIFFUSE : D3D8_VSDE_SPECULAR;

            if (has_reg(decl, reg)) {
                dv->colors |= (uint8_t)(1u << k);
                dv->regs |= 1u << reg;
            } else {
                out->colors[out->count++] = rgba_of(dev->current[reg]);
            }
        }
    }
    // (keyed apart from a program's entries, its derived words or none: program.c's serial never this one; valued by
    // the fixed function's work a vertex, vbcache.c value_num)
    dv->serial = D3D8_FF_SERIAL;
    dv->ff = 1;
    out->regs = regs;
    // (dev->words as d3d8_program_cached sets them: the layout's coordinates, GX's texgen matrices from each one's set)
    pw->kinds = false;
    pw->draw = dev->draw;
    pw->count = out->count;
    pw->texgen = (uint8_t)texgen;
    pw->sphere = 0;
    pw->sent = (uint8_t)sent;
    pw->generated = 0;
    for (n = 0; n < D3D8_STAGES; n++) {
        if (texgen & (1u << n)) {
            pw->first[n] = (uint8_t)n;
            memcpy(pw->tg[n], tg[n], sizeof pw->tg[n]);
        }
    }
    return true;
}

// ---- the arrays' fixed-function words and layout (xi trim: program.c's, its vertex programs' parts left out) ----------

// program.c's byte01 (draw.c's to the bit: 0 for v <= 0 and a NaN, 255 from 1 on, else v 255 + 1/2 cut), as one product
// and two selects before the conversion: v 255 + 1/2 is at most 1/2 for v <= 0 and 255.5 or more for v >= 1 only
static inline uint8_t derive_byte01(float v) {
    float f = v * 255.0f + 0.5f;

#if defined(__powerpc__) || defined(__PPC__)
    // (the selects as fsel, which gcc makes branches of: f >= 0 ? f : 0, a NaN 0 and -0 cut to 0 as 0 is; then
    // f - 255 >= 0 ? 255 : f, the difference exact near 255)
    {
        float zero = 0.0f, top = 255.0f, past;

        __asm__("fsel %0,%1,%1,%2" : "=f"(f) : "f"(f), "f"(zero));
        past = f - top;
        __asm__("fsel %0,%1,%2,%3" : "=f"(f) : "f"(past), "f"(top), "f"(f));
    }
#else
    f = f > 0.0f ? f : 0.0f;
    f = f < 255.0f ? f : 255.0f;
#endif
    return (uint8_t)f;
}

// ... as GX's word (0xRRGGBBAA: draw.c's rgba_word of its color_bytes)
static inline uint32_t derive_color_word(const float *v) {
    return (uint32_t)derive_byte01(v[0]) << 24 | (uint32_t)derive_byte01(v[1]) << 16 |
           (uint32_t)derive_byte01(v[2]) << 8 | derive_byte01(v[3]);
}

// ... a float stored as the word at w: the float's own store (stfs), not a store, a load and a store of its bits
// through the stack (program.c's put_f)
typedef float __attribute__((may_alias)) D3d8FloatWord;
static inline void derive_put_f(uint32_t *w, float f) {
    *(D3d8FloatWord *)w = f;
}

bool d3d8_ff_derive(WlD3d8Device *dev, const D3d8Derived *d, uint32_t m, uint32_t *words, uint32_t count,
                    uint8_t at_normal, const uint8_t at_color[2]) {
    const float (*in)[D3D8_REGS][4] = (const float (*)[D3D8_REGS][4])dev->inputs;
    uint32_t i, n, *w;

    // (ffarrays, d3d8_ff_cached: the normal as fetched, as the fixed function's vertices send it for GX's lights, and
    // each colour's word as fetched, draw.c's vertex_words; no program. Every entry's derived words are d3d8_ff_cached's
    // now, d->ff 1: a vertex program's, program.c's, are not made)
    for (i = 0, w = words; i < m; i++, w += count) {
        if (d->lit && at_normal != D3D8_AT_NONE) { // (vbroom: kept as a column, vbcache.c)
            const float *nv = in[i][d->normal];

            derive_put_f(&w[at_normal], nv[0]);
            derive_put_f(&w[at_normal + 1u], nv[1]);
            derive_put_f(&w[at_normal + 2u], nv[2]);
        }
        for (n = 0; n < 2u; n++) {
            if (d->colors >> n & 1u) {
                w[at_color[n]] = derive_color_word(in[i][n == 0 ? D3D8_VSDE_DIFFUSE : D3D8_VSDE_SPECULAR]);
            }
        }
    }
    return true;
}

void d3d8_ff_words_layout(WlD3d8Device *dev, WlGxDirectLayout *layout) {
    const D3d8ProgramWords *w = &dev->words;
    uint8_t tg = w->draw == dev->draw ? w->texgen : 0u, back;
    unsigned n;

    if (w->draw == dev->draw) {
        // (program.c's skin_on: the matrix palette was a skinned program's alone; GX's lights for a program's colour 0,
        // approxskin's colour 1 and a program's sphere maps' frames too: none of them made now)
        layout->matrix_index = dev->x.pal_layout; // (xi palskin: a palette draw's, draw.c)
        layout->texcoords = w->sent;
        layout->texcoords_generated = w->generated;
        layout->texcoords_projected = w->sphere;
        layout->texcoords_sphere = w->sphere;
    }
    wl_gx_direct_layout(layout);
    // (a sphere map's generator is the layout's)
    back = (uint8_t)(dev->tg_loaded & ~tg & ~layout->texcoords_projected & ~layout->texcoords_normal_sphere);
    for (n = 0; (tg | back) != 0 && n < D3D8_STAGES; n++) {
        if (tg & (1u << n)) {
            wl_gx_direct_texgen(n,
                                w->first[n] == n                       ? WL_GX_DIRECT_TG_TEXCOORD
                                : w->first[n] == D3D8_TG_FROM_POSITION ? WL_GX_DIRECT_TG_POSITION
                                                                       : (WlGxDirectTexSource)(WL_GX_DIRECT_TG_INPUT0 + w->first[n]),
                                (const float (*)[4])w->tg[n]);
        } else if (back & (1u << n)) {
            wl_gx_direct_texgen(n, WL_GX_DIRECT_TG_TEXCOORD, NULL);
        }
    }
    dev->tg_loaded = tg;
}
