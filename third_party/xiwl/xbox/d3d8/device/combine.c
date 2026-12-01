// SPDX-License-Identifier: MIT
// xbox/d3d8/device: what colours a pixel. The fixed-function texture stages (D3DTSS_COLOROP, ALPHAOP and their
// arguments) as a TEV program, each stage one TEV stage of out = d (+|-) lerp(a, b, c) + bias, times a scale. The
// textures are bound to the maps the stages read (texture.c). (xi trim, 2026-11-23: the Xbox pixel shaders' register
// combiners, xbox/gpu/psh.h, are gone: FFXI draws with the texture stages alone; wii/xiwl README, "Trimmed".)
//
// The fixed function's registers: CURRENT is TEV's PREV, TEMP its REG1, TFACTOR REG2 (loaded before the first
// stage), a DXT3/5 texture's alpha (an I4 texture of its own in map stage + 4) REG0's alpha, put there by a
// stage of its own before the stage that reads it; lightheadroom: the diffuse colour doubled (GX's lights at half)
// REG0's colour, put there by the first stage. After the stages: the specular colour added
// (D3DRS_SPECULARENABLE) and a vertex's fog factor (the specular colour's alpha) blended with the fog colour.
// Last (revsub): REVSUBTRACT's source factor, the output times it.
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_shadow.h"
#include "xbox/d3d8/device/d3d8_internal.h"

// ---- the programs kept ------------------------------------------------------------------------------
// A draw's program is made from the state below (D3d8StateKey) and nothing else; made once, it is kept with what
// making it did besides (the textures bound, the unsupported counted, the draw counts) and found again by a later draw
// of the same state, those done again. The textures are looked up at every draw (texture.c) and bound again from
// the same stages; their kinds key the program, not the textures themselves.

enum {
    D3D8_STATE_SETS = 64,
    D3D8_STATE_WAYS = 8, // (512 programs, about 760 bytes each: the test title's levels drew 14% of their draws with a state
                         // not kept with 128, 4% with 512, nearly all of them known structures pushed out)
    D3D8_STATE_UNS = 6   // the unsupported a program's making may count, replayed (more: not kept)
};

typedef struct D3d8StateKey {
    uint32_t mode;   // (bit 0: a pixel shader's, never now), the vertex's fog, the specular sum, revsub << 3,
                     // D3D8_KEY_HALF
    uint32_t tex;    // byte n: stage n's texture: there, its contents, a DXT3/5 alpha map, a cube map
    uint32_t factor; // TEXTUREFACTOR (the fixed function's)
    uint32_t fog;    // FOGCOLOR (with the vertex's fog)
    uint32_t w[D3D8_KEY_WORDS]; // each stage's operations and arguments (STATE_TSS), the rest 0
} D3d8StateKey;

struct D3d8StateEntry {
    D3d8StateKey key;
    uint32_t hash;
    uint32_t stamp; // its last use (0: empty)
    WlTevProgram tev;
    uint8_t texcoords, colors;
    uint8_t bind, bind_alpha; // bit n: stage n's texture bound to map n, its alpha map to map n + 4
    uint8_t uns_count;        // unsupported counted in making it (over D3D8_STATE_UNS: not kept)
    uint8_t uns_what[D3D8_STATE_UNS];
    uint32_t uns_value[D3D8_STATE_UNS];
};

struct D3d8StateCache {
    D3d8StateEntry e[D3D8_STATE_SETS][D3D8_STATE_WAYS];
    uint32_t clock;
    D3d8StateEntry *last; // the last draw's program
    uint32_t last_gen;    // ... made or found at this WlD3d8Device.state_gen
    uint32_t last_read;   // ... the stages it read (state_key's)
    bool last_fog;        // ... with the vertex's fog
    bool last_half;       // ... doubling colour 0 (lightheadroom)
    uint8_t last_revsub;  // ... and revsub's stage (d3d8_revsub_stage)
};

// the texture-stage states a fixed-function program reads, per stage
static const WlD3d8Tss state_tss[] = {
    WL_D3D8_TSS_COLOROP,   WL_D3D8_TSS_COLORARG0, WL_D3D8_TSS_COLORARG1, WL_D3D8_TSS_COLORARG2, WL_D3D8_TSS_ALPHAOP,
    WL_D3D8_TSS_ALPHAARG0, WL_D3D8_TSS_ALPHAARG1, WL_D3D8_TSS_ALPHAARG2, WL_D3D8_TSS_RESULTARG,
};
enum { STATE_TSS = sizeof state_tss / sizeof state_tss[0] };
_Static_assert(STATE_TSS * D3D8_STAGES <= D3D8_KEY_WORDS, "the stages' states fit the key's words");

static bool g_state_old;  // wl_d3d8_state_old: devices made with the cache off
static bool g_combine2_old; // wl_d3d8_combine2_old: devices made sending every bind and apply
static bool g_psh3_old;     // wl_d3d8_psh3_old: devices made looking textures and targets up as before
static bool g_combine3_old; // wl_d3d8_set_combine3_old: devices made looking every stage's texture up, as before
static bool g_tev2_old;     // wl_d3d8_set_tev2_old: devices made leaving the programs' unread selections as made
static bool g_revsub_old;   // wl_d3d8_set_revsub_old: devices made drawing REVSUBTRACT with no source factor, as before
// (xi colourinst, 2026-11-24) wl_d3d8_set_noplane: a DXT3/5's alpha plane left out of the programs made (a diagnostic)
static bool g_noplane;

// 16777619 to the power n: the hash of n words of 0 in one multiply ((h ^ 0) * 16777619 n times; state_key3)
static uint32_t g_fnv_zeros[D3D8_KEY_WORDS + 1];

void wl_d3d8_state_old(void) {
    g_state_old = true;
    WL_LOG_I(D3D8_TAG, "each draw's TEV program made and sent whole (d3d8stateold)");
}

void wl_d3d8_combine2_old(void) {
    g_combine2_old = true;
    WL_LOG_I(D3D8_TAG, "every texture bound and every kept TEV program applied at each draw (d3d8combine2old)");
}

void wl_d3d8_psh3_old(void) {
    g_psh3_old = true;
    WL_LOG_I(D3D8_TAG, "textures and targets looked up as before (d3d8psh3old)");
}

void wl_d3d8_set_combine3_old(bool on) {
    if (on && !g_combine3_old) {
        WL_LOG_I(D3D8_TAG, "every stage's texture looked up at each draw and the programs' caches made at the first "
                           "draws, as before (d3d8combine3old)");
    }
    g_combine3_old = on;
    wl_gx_shadow_maps_search_old(on); // (GX's maps looked through word by word: gx_shadow.h)
}

void wl_d3d8_set_tev2_old(bool on) {
    if (on && !g_tev2_old) {
        WL_LOG_I(D3D8_TAG, "the TEV programs' unread selections as made, as before (d3d8tev2old)");
    }
    g_tev2_old = on;
}

void wl_d3d8_set_revsub_old(bool on) {
    if (on && !g_revsub_old) {
        WL_LOG_I(D3D8_TAG, "REVSUBTRACT drawn as GX's subtraction with no factors, the source's dropped, as before "
                           "(d3d8revsubold)");
    }
    g_revsub_old = on;
}

uint8_t d3d8_rs_keyed[WL_D3D8_RS_COUNT];

void d3d8_state_init(WlD3d8Device *dev) {
    unsigned i;

    // (state_key's render states; its texture-stage states are state_tss, D3D8_TSS_KEYED. The pixel shader's render
    // states were keyed too: nothing reads them now)
    d3d8_rs_keyed[WL_D3D8_RS_SPECULARENABLE] = 1;
    d3d8_rs_keyed[WL_D3D8_RS_TEXTUREFACTOR] = 1;
    d3d8_rs_keyed[WL_D3D8_RS_FOGCOLOR] = 1;
    dev->tev2_off = g_tev2_old;
    dev->revsub_off = g_revsub_old;
    dev->state_off = g_state_old;
    dev->combine2_off = g_combine2_old;
    dev->psh3_off = g_psh3_old;
    dev->combine3_off = g_combine3_old;
    g_fnv_zeros[0] = 1u;
    for (i = 1; i <= D3D8_KEY_WORDS; i++) {
        g_fnv_zeros[i] = g_fnv_zeros[i - 1] * 16777619u;
    }
    if (!dev->combine3_off && !dev->state_off) {
        // combine3: the programs kept (about 390 KB) made with the device, before a level's own blocks, not out of the
        // large holes a level's load leaves in the heap at its first draws (memheap's census); none: made at the first
        // draws as before. (The pixel shaders' translations, about 570 KB more, were made here too: xi trim)
        dev->state_cache = calloc(1, sizeof *dev->state_cache);
    }
}

void wl_d3d8_set_noplane(bool on) {
    g_noplane = on;
}

bool wl_d3d8_noplane(void) {
    return g_noplane;
}

void wl_d3d8_set_state_cache(WlD3d8Device *dev, bool on) {
    if (dev != NULL) {
        dev->state_off = !on;
    }
}

void d3d8_state_free(WlD3d8Device *dev) {
    free(dev->state_cache);
    dev->state_cache = NULL;
    dev->state_rec = NULL;
    dev->tev_last = NULL;
}

void d3d8_state_log(const WlD3d8Device *dev) {
    const WlD3d8DrawStats *d = &dev->dstats;

    WL_LOG_I(D3D8_TAG,
             "frame %u: TEV programs %u found kept (%u the draw before's), %u made and kept, %u made alone; binds held "
             "%u, applies held %u; texture lookups that looked through the cache %u",
             (unsigned)dev->frame, (unsigned)d->state_found, (unsigned)d->state_repeated, (unsigned)d->state_made,
             (unsigned)d->state_unkept, (unsigned)d->binds_held, (unsigned)d->applies_held, (unsigned)d->tex_scans);
}

// What making a program does besides the program, done and recorded for the entry being made (state_rec)
static void state_unsupported(WlD3d8Device *dev, D3d8Unsupported what, uint32_t value) {
    D3d8StateEntry *r = dev->state_rec;

    d3d8_unsupported(dev, what, value);
    if (r != NULL) {
        if (r->uns_count < D3D8_STATE_UNS) {
            r->uns_what[r->uns_count] = (uint8_t)what;
            r->uns_value[r->uns_count] = value;
        }
        r->uns_count = r->uns_count < 0xFFu ? (uint8_t)(r->uns_count + 1u) : r->uns_count;
    }
}

static void state_bind(WlD3d8Device *dev, uint32_t s, const D3d8Texture *t, bool alpha) {
    D3d8StateEntry *r = dev->state_rec;

    if (alpha) {
        d3d8_texture_bind_alpha(dev, s, s + 4u, t);
    } else {
        d3d8_texture_bind(dev, s, s, t);
    }
    if (r != NULL) {
        if (alpha) {
            r->bind_alpha |= (uint8_t)(1u << s);
        } else {
            r->bind |= (uint8_t)(1u << s);
        }
    }
}

// lightheadroom: the fixed function's program doubles colour 0, GX's lights at half (light.c gx_lights; draw.c sets
// WlD3d8Device.lit_half before d3d8_combine), a stage of its own (ff_combine). In the key's mode (D3D8_KEY_HALF, above revsub's bits 3..6), so that a program kept for one is not found
// for the other.
enum { D3D8_KEY_HALF = 1u << 7 };
_Static_assert(((D3D8_REVSUB_FACTOR | D3D8_REVSUB_ALPHA) << 3) < D3D8_KEY_HALF, "revsub's bits below the doubling's");

static inline bool combine_half(const WlD3d8Device *dev) {
    return dev->lit_half;
}

// the kinds of the textures the stages in `read` hold (D3d8StateKey.tex)
static uint32_t state_textures(D3d8Texture *const tex[D3D8_STAGES], uint32_t read) {
    uint32_t s, out = 0;

    for (s = 0; s < D3D8_STAGES; s++) {
        const D3d8Texture *t = tex[s];

        if (t != NULL && (read & (1u << s)) != 0) {
            out |= (1u | (uint32_t)t->contents << 1 | (uint32_t)t->has_alpha_map << 3 |
                    (uint32_t)(t->x.kind == D3D8_KIND_CUBE) << 4) << (8u * s);
        }
    }
    return out;
}

static uint32_t state_key(const WlD3d8Device *dev, bool vertex_fog, uint32_t revsub,
                          D3d8Texture *const tex[D3D8_STAGES], D3d8StateKey *k, uint32_t *read_out) {
    const uint32_t *rs = dev->rs;
    uint32_t s, i, h = 2166136261u, read = 0, *w = (uint32_t *)k;

    // (only the stages a program reads keyed: up to the first disabled; the states left behind in the others make the
    // same program)
    for (s = 0; s < D3D8_STAGES; s++) {
        uint32_t cop = dev->tss[s][WL_D3D8_TSS_COLOROP];

        if (cop <= D3D8_TOP_DISABLE || cop > D3D8_TOP_BUMPENVMAPLUMINANCE) {
            break; // (ff_combine's end)
        }
        read |= 1u << s;
        for (i = 0; i < STATE_TSS; i++) {
            k->w[s * STATE_TSS + i] = dev->tss[s][state_tss[i]];
        }
    }
    for (i = s * STATE_TSS; i < D3D8_KEY_WORDS; i++) {
        k->w[i] = 0;
    }
    k->mode = (uint32_t)vertex_fog << 1 | (uint32_t)(rs[WL_D3D8_RS_SPECULARENABLE] != 0) << 2 | revsub << 3 |
              (combine_half(dev) ? (uint32_t)D3D8_KEY_HALF : 0u);
    k->tex = state_textures(tex, read);
    *read_out = read;
    k->factor = rs[WL_D3D8_RS_TEXTUREFACTOR];
    k->fog = vertex_fog ? rs[WL_D3D8_RS_FOGCOLOR] : 0u;
    for (i = 0; i < sizeof *k / sizeof(uint32_t); i++) {
        h = (h ^ w[i]) * 16777619u;
    }
    return h ^ h >> 15;
}

// combine3: the stages a program made from the device's state reads (state_key's: up to the first disabled)
static uint32_t state_read(const WlD3d8Device *dev) {
    uint32_t s, read = 0;

    for (s = 0; s < D3D8_STAGES; s++) {
        uint32_t cop = dev->tss[s][WL_D3D8_TSS_COLOROP];

        if (cop <= D3D8_TOP_DISABLE || cop > D3D8_TOP_BUMPENVMAPLUMINANCE) {
            break; // (ff_combine's end)
        }
        read |= 1u << s;
    }
    return read;
}

// combine3: state_key's key and hash (the same, word for word) made in one pass from the stages `read` reads, the
// fixed function's words of 0 after its stages hashed in one multiply
static uint32_t state_key3(const WlD3d8Device *dev, bool vertex_fog, uint32_t revsub,
                           D3d8Texture *const tex[D3D8_STAGES], uint32_t read, D3d8StateKey *k) {
    const uint32_t *rs = dev->rs;
    uint32_t i, s, n = 0, h = 2166136261u;

    k->mode = (uint32_t)vertex_fog << 1 | (uint32_t)(rs[WL_D3D8_RS_SPECULARENABLE] != 0) << 2 | revsub << 3 |
              (combine_half(dev) ? (uint32_t)D3D8_KEY_HALF : 0u);
    k->tex = state_textures(tex, read);
    k->factor = rs[WL_D3D8_RS_TEXTUREFACTOR];
    k->fog = vertex_fog ? rs[WL_D3D8_RS_FOGCOLOR] : 0u;
    h = (h ^ k->mode) * 16777619u;
    h = (h ^ k->tex) * 16777619u;
    h = (h ^ k->factor) * 16777619u;
    h = (h ^ k->fog) * 16777619u;
    // (the stages read are the first ones: state_read)
    for (s = 0; s < D3D8_STAGES && (read >> s & 1u) != 0; s++) {
        const uint32_t *t = dev->tss[s];

        for (i = 0; i < STATE_TSS; i++, n++) {
            uint32_t v = t[state_tss[i]];

            k->w[n] = v;
            h = (h ^ v) * 16777619u;
        }
    }
    memset(&k->w[n], 0, (D3D8_KEY_WORDS - n) * sizeof k->w[0]);
    h *= g_fnv_zeros[D3D8_KEY_WORDS - n];
    return h ^ h >> 15;
}

// combine3: state_same's answer, its loop unrolled
static bool state_same3(const D3d8StateKey *a, const D3d8StateKey *b) {
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t i, d = 0;

#pragma GCC unroll 8
    for (i = 0; i < sizeof *a / sizeof(uint32_t); i++) {
        d |= x[i] ^ y[i];
    }
    return d == 0;
}

static bool state_same(const D3d8StateKey *a, const D3d8StateKey *b) {
    const uint32_t *x = (const uint32_t *)a, *y = (const uint32_t *)b;
    uint32_t i, d = 0;

    for (i = 0; i < sizeof *a / sizeof(uint32_t); i++) {
        d |= x[i] ^ y[i];
    }
    return d == 0;
}

// ---- the fixed function -----------------------------------------------------------------------------

// One argument as a half of a TEV stage reads it: its selector, the selector of its alpha in the colour half
// (D3DTA_ALPHAREPLICATE's, and what BLEND*ALPHA and the MODULATE*ALPHA ops read), and its complement.
typedef struct Arg {
    uint8_t sel, alpha_sel;
    bool comp;
} Arg;

typedef struct StageCtx {
    WlD3d8Device *dev;
    uint32_t stage;
    const D3d8Texture *tex;  // the stage's texture (NULL: none, read as 1)
    bool reads_texture, reads_diffuse, reads_specular, needs_one; // (what the stage's order and kasel must give)
    bool half; // lightheadroom: the diffuse colour read doubled, REG0's colour (ff_combine's first stage)
} StageCtx;

// colour half's selector of an argument (D3DTA_*), with its alpha's
static Arg color_arg(StageCtx *x, uint32_t ta) {
    Arg r = {WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, (ta & D3D8_TA_COMPLEMENT) != 0};
    bool rep = (ta & D3D8_TA_ALPHAREPLICATE) != 0;

    switch (ta & D3D8_TA_SELECTMASK) {
    case D3D8_TA_CURRENT:
        if (x->stage != 0) {
            r.sel = WL_TEV_CC_CPREV;
            r.alpha_sel = WL_TEV_CC_APREV;
            break;
        }
        // (stage 0's CURRENT is the diffuse colour)
        /* fall through */
    case D3D8_TA_DIFFUSE:
        // (lightheadroom: the colour lit at half, doubled into REG0 by the program's first stage; the alpha unlit, as is)
        r.sel = x->half ? WL_TEV_CC_C0 : WL_TEV_CC_RASC;
        r.alpha_sel = WL_TEV_CC_RASA;
        x->reads_diffuse = true;
        break;
    case D3D8_TA_SPECULAR:
        r.sel = WL_TEV_CC_RASC;
        r.alpha_sel = WL_TEV_CC_RASA;
        x->reads_specular = true;
        break;
    case D3D8_TA_TEXTURE:
        if (x->tex == NULL) {
            r.sel = r.alpha_sel = WL_TEV_CC_ONE;
            break;
        }
        x->reads_texture = true;
        r.sel = x->tex->contents == D3D8_CONTENTS_ALPHA ? WL_TEV_CC_ONE : WL_TEV_CC_TEXC;
        r.alpha_sel = x->tex->contents == D3D8_CONTENTS_COLOR ? WL_TEV_CC_ONE
                      : x->tex->has_alpha_map && !g_noplane         ? WL_TEV_CC_A0
                                                                    : WL_TEV_CC_TEXA;
        break;
    case D3D8_TA_TFACTOR:
        r.sel = WL_TEV_CC_C2;
        r.alpha_sel = WL_TEV_CC_A2;
        break;
    case D3D8_TA_TEMP:
        r.sel = WL_TEV_CC_C1;
        r.alpha_sel = WL_TEV_CC_A1;
        break;
    default:
        state_unsupported(x->dev, D3D8_UNS_TEXTURE_ARG, ta);
        break;
    }
    if (rep) {
        r.sel = r.alpha_sel;
    }
    return r;
}

// alpha half's selector of an argument (its alpha_sel the same)
static Arg alpha_arg(StageCtx *x, uint32_t ta) {
    Arg r = {WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, (ta & D3D8_TA_COMPLEMENT) != 0};

    switch (ta & D3D8_TA_SELECTMASK) {
    case D3D8_TA_CURRENT:
        if (x->stage != 0) {
            r.sel = WL_TEV_CA_APREV;
            break;
        }
        /* fall through */
    case D3D8_TA_DIFFUSE:
        r.sel = WL_TEV_CA_RASA;
        x->reads_diffuse = true;
        break;
    case D3D8_TA_SPECULAR:
        r.sel = WL_TEV_CA_RASA;
        x->reads_specular = true;
        break;
    case D3D8_TA_TEXTURE:
        if (x->tex == NULL || x->tex->contents == D3D8_CONTENTS_COLOR) {
            r.sel = WL_TEV_CA_KONST; // (1: the stage's kasel)
            x->needs_one = true;
            x->reads_texture = x->reads_texture || x->tex != NULL;
            break;
        }
        x->reads_texture = true;
        r.sel = x->tex->has_alpha_map && !g_noplane ? WL_TEV_CA_A0 : WL_TEV_CA_TEXA;
        break;
    case D3D8_TA_TFACTOR: r.sel = WL_TEV_CA_A2; break;
    case D3D8_TA_TEMP: r.sel = WL_TEV_CA_A1; break;
    default:
        state_unsupported(x->dev, D3D8_UNS_TEXTURE_ARG, ta);
        break;
    }
    r.alpha_sel = r.sel;
    return r;
}

typedef struct HalfForm {
    uint8_t a, b, c, d, op, bias, scale;
} HalfForm;

// The selector of 1 and of 0 in a half (the alpha half's 1 is its konst selection, KSEL_1)
static uint8_t one(StageCtx *x, bool alpha) {
    if (alpha) {
        x->needs_one = true;
        return WL_TEV_CA_KONST;
    }
    return WL_TEV_CC_ONE;
}

// x alone, or 1 - x when it is complemented: as lerp(a, b, c)'s a, b, c (d separate)
static void select_into(StageCtx *x, bool alpha, Arg v, HalfForm *f) {
    uint8_t zero = alpha ? WL_TEV_CA_ZERO : WL_TEV_CC_ZERO;

    if (v.comp) {
        // (1 - x) = lerp(1, 0, x)
        f->a = one(x, alpha);
        f->b = zero;
        f->c = v.sel;
    } else {
        f->a = v.sel;
        f->b = zero;
        f->c = zero;
    }
}

// A D3DTOP as one TEV half: out = d + lerp(a, b, c) (op ADD) or d - lerp (SUB), with a bias and a scale.
// false (an approximation drawn) for what one half cannot do.
static bool half_form(StageCtx *x, bool alpha, uint32_t op, Arg a0, Arg a1, Arg a2, HalfForm *f) {
    uint8_t zero = alpha ? WL_TEV_CA_ZERO : WL_TEV_CC_ZERO;
    bool exact = true;

    f->a = f->b = f->c = f->d = zero;
    f->op = WL_TEV_ADD;
    f->bias = WL_TEV_BIAS_ZERO;
    f->scale = WL_TEV_SCALE_1;
    switch (op) {
    case D3D8_TOP_SELECTARG1:
        select_into(x, alpha, a1, f);
        return true;
    case D3D8_TOP_SELECTARG2:
        select_into(x, alpha, a2, f);
        return true;
    case D3D8_TOP_MODULATE4X:
        f->scale = WL_TEV_SCALE_4;
        /* fall through */
    case D3D8_TOP_MODULATE2X:
        f->scale = f->scale == WL_TEV_SCALE_1 ? WL_TEV_SCALE_2 : f->scale;
        /* fall through */
    case D3D8_TOP_MODULATE:
        // x y = lerp(0, x, y); (1 - x) y = lerp(y, 0, x)
        if (a1.comp && !a2.comp) {
            f->a = a2.sel, f->b = zero, f->c = a1.sel;
        } else if (a2.comp && !a1.comp) {
            f->a = a1.sel, f->b = zero, f->c = a2.sel;
        } else {
            exact = !a1.comp;
            f->a = zero, f->b = a1.sel, f->c = a2.sel;
        }
        return exact;
    case D3D8_TOP_ADDSIGNED2X:
        f->scale = WL_TEV_SCALE_2;
        /* fall through */
    case D3D8_TOP_ADDSIGNED:
        f->bias = WL_TEV_BIAS_SUBHALF;
        /* fall through */
    case D3D8_TOP_ADD:
        // x + y: d = x, lerp's a = y (c 0); a complemented y as lerp(1, 0, y)
        f->d = a1.sel;
        select_into(x, alpha, a2, f);
        return !a1.comp;
    case D3D8_TOP_SUBTRACT:
        f->d = a1.sel;
        f->op = WL_TEV_SUB;
        select_into(x, alpha, a2, f);
        return !a1.comp;
    case D3D8_TOP_ADDSMOOTH:
        // x + y - x y = x + (1 - x) y
        f->d = a1.sel, f->a = a2.sel, f->c = a1.sel;
        return !a1.comp && !a2.comp;
    case D3D8_TOP_BLENDDIFFUSEALPHA:
    case D3D8_TOP_BLENDTEXTUREALPHA:
    case D3D8_TOP_BLENDFACTORALPHA:
    case D3D8_TOP_BLENDCURRENTALPHA:
    case D3D8_TOP_BLENDTEXTUREALPHAPM: {
        // x alpha + y (1 - alpha) = lerp(y, x, alpha); PM: x + y (1 - alpha)
        uint32_t ta = op == D3D8_TOP_BLENDDIFFUSEALPHA   ? D3D8_TA_DIFFUSE
                      : op == D3D8_TOP_BLENDFACTORALPHA  ? D3D8_TA_TFACTOR
                      : op == D3D8_TOP_BLENDCURRENTALPHA ? D3D8_TA_CURRENT
                                                         : D3D8_TA_TEXTURE;
        Arg s = alpha ? alpha_arg(x, ta) : color_arg(x, ta | D3D8_TA_ALPHAREPLICATE);

        f->a = a2.sel;
        f->c = s.sel;
        if (op == D3D8_TOP_BLENDTEXTUREALPHAPM) {
            f->d = a1.sel;
        } else {
            f->b = a1.sel;
        }
        return !a1.comp && !a2.comp;
    }
    case D3D8_TOP_MODULATEALPHA_ADDCOLOR:
        // x.rgb + x.a y
        f->d = a1.sel, f->b = a2.sel, f->c = a1.alpha_sel;
        return !alpha && !a1.comp && !a2.comp;
    case D3D8_TOP_MODULATECOLOR_ADDALPHA:
        // x y + x.a
        f->d = a1.alpha_sel, f->b = a1.sel, f->c = a2.sel;
        return !alpha && !a1.comp && !a2.comp;
    case D3D8_TOP_MODULATEINVALPHA_ADDCOLOR:
        // (1 - x.a) y + x
        f->d = a1.sel, f->a = a2.sel, f->c = a1.alpha_sel;
        return !alpha && !a1.comp && !a2.comp;
    case D3D8_TOP_MODULATEINVCOLOR_ADDALPHA:
        // (1 - x) y + x.a
        f->d = a1.alpha_sel, f->a = a2.sel, f->c = a1.sel;
        return !alpha && !a1.comp && !a2.comp;
    case D3D8_TOP_MULTIPLYADD:
        // a0 + x y
        f->d = a0.sel, f->b = a1.sel, f->c = a2.sel;
        return !a0.comp && !a1.comp && !a2.comp;
    case D3D8_TOP_LERP:
        // a0 x + (1 - a0) y
        f->a = a2.sel, f->b = a1.sel, f->c = a0.sel;
        return !a0.comp && !a1.comp && !a2.comp;
    default:
        // (DOTPRODUCT3, PREMODULATE, the bump maps: the first argument)
        select_into(x, alpha, a1, f);
        return false;
    }
}

static void half_set(WlTevStage *st, bool alpha, const HalfForm *f, uint8_t dest) {
    if (alpha) {
        wl_tev_stage_alpha(st, f->a, f->b, f->c, f->d, f->op, f->bias, f->scale, true, dest);
    } else {
        wl_tev_stage_color(st, f->a, f->b, f->c, f->d, f->op, f->bias, f->scale, true, dest);
    }
}

// game-mc3c: a stage half whose operation reads D3DTA_TEXTURE where the stage has no texture. The XDK's combiners
// (d3d8.lib LazySetCombiners and CombinerInput: no texture is the register -1, and a stage that reads it is made
// CURRENT's, stage 0's the diffuse colour) pass the colour on there, the half's operation dropped; it was read as 1
// (Midnight Club 3's intros: stages 1-3 SELECTARG1 of no texture, drawn white). The switch d3d8nulltexold
// (wl_d3d8_set_nulltex_old): read as 1, as before.
static bool g_nulltex_old;

void wl_d3d8_set_nulltex_old(bool on) {
    g_nulltex_old = on;
}

static bool op_reads_texture(uint32_t op, uint32_t a0, uint32_t a1, uint32_t a2) {
    bool t0 = (a0 & D3D8_TA_SELECTMASK) == D3D8_TA_TEXTURE, t1 = (a1 & D3D8_TA_SELECTMASK) == D3D8_TA_TEXTURE,
         t2 = (a2 & D3D8_TA_SELECTMASK) == D3D8_TA_TEXTURE;

    switch (op) {
    case D3D8_TOP_SELECTARG1: return t1;
    case D3D8_TOP_SELECTARG2: return t2;
    case D3D8_TOP_MULTIPLYADD:
    case D3D8_TOP_LERP: return t0 || t1 || t2;
    case D3D8_TOP_BLENDTEXTUREALPHA:
    case D3D8_TOP_BLENDTEXTUREALPHAPM: return true;
    default: return t1 || t2;
    }
}

// lightheadroom: a colour half's inputs of the rasterised colour read as the doubled diffuse colour (REG0's), and
// whether a half reads that
static void half_doubled(HalfForm *f) {
    f->a = f->a == WL_TEV_CC_RASC ? (uint8_t)WL_TEV_CC_C0 : f->a;
    f->b = f->b == WL_TEV_CC_RASC ? (uint8_t)WL_TEV_CC_C0 : f->b;
    f->c = f->c == WL_TEV_CC_RASC ? (uint8_t)WL_TEV_CC_C0 : f->c;
    f->d = f->d == WL_TEV_CC_RASC ? (uint8_t)WL_TEV_CC_C0 : f->d;
}

static bool reads_doubled(const WlTevStage *st) {
    unsigned k;

    for (k = 0; k < 4u; k++) {
        if (st->color.in[k] == WL_TEV_CC_C0) {
            return true;
        }
    }
    return false;
}

// lightheadroom (light.c gx_lights: every light's colour and COLOR0's ambient at half where a value passes 1, where
// that is exact: in a component either 2 RASC never passes 1 or it does at every vertex, so at every pixel): the
// program's first stage makes the diffuse colour Direct3D's, 2 RASC clamped at 1, in REG0's colour, which every stage
// reads for D3DTA_DIFFUSE (and stage 0's CURRENT) where it read RASC; the alpha (unlit) is RASA as before. Doubling
// before the stages is what makes the clamp Direct3D's: a stage of its own scale 2 would double after its operation (a
// MODULATE's min(1, 2 T RASC) where Direct3D's T min(1, 2 RASC): T against up to 2 T where 2 RASC passes 1). A stage whose colour is
// the diffuse colour alone (lerp(RASC, 0, 0), no d, bias or scale: SELECTARG of DIFFUSE, a read of no texture passing
// stage 0's CURRENT on, stage 0 disabled) takes RASC at scale 2 instead, the same bytes as the stage's: (RASC 256 2 +
// 128) >> 8 = 2 RASC, clamped at 255, either way (tev.c blend, GX.pdf's TEV); the first stage is dropped when no stage
// reads REG0's colour then. One stage more at most (eleven of GX's sixteen: four stages, four DXT alphas, the specular,
// the fog). Never REG0's colour otherwise: its alpha is the DXT3/5 alpha's, written by alpha halves alone.
static void ff_combine(WlD3d8Device *dev, bool vertex_fog, D3d8Combine *out, D3d8Texture *const tex[D3D8_STAGES]) {
    WlTevProgram *p = &out->tev;
    const bool half = combine_half(dev);
    uint32_t s;
    bool any = false;

    wl_tev_preload(p, WL_TEV_REG2, d3d8_gx_rgba(dev->rs[WL_D3D8_RS_TEXTUREFACTOR]));
    if (half) {
        WlTevStage *st = wl_tev_add_stage(p); // (its alpha half PREV's, passed on: wl_tev_add_stage's)

        wl_tev_stage_order(st, WL_TEV_NONE, WL_TEV_NONE, WL_TEV_CH_COLOR0A0);
        wl_tev_stage_color(st, WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, WL_TEV_CC_RASC, WL_TEV_ADD,
                           WL_TEV_BIAS_ZERO, WL_TEV_SCALE_2, true, WL_TEV_REG0);
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        const uint32_t *t = dev->tss[s];
        uint32_t cop = t[WL_D3D8_TSS_COLOROP], aop = t[WL_D3D8_TSS_ALPHAOP];
        StageCtx x = {dev, s, tex[s], false, false, false, false, half};
        HalfForm cf, af;
        WlTevStage *st;
        uint8_t dest = (t[WL_D3D8_TSS_RESULTARG] & D3D8_TA_SELECTMASK) == D3D8_TA_TEMP ? WL_TEV_REG1 : WL_TEV_PREV;
        bool ok;

        if (cop == D3D8_TOP_DISABLE || cop < D3D8_TOP_DISABLE || cop > D3D8_TOP_BUMPENVMAPLUMINANCE) {
            break;
        }
        ok = half_form(&x, false, cop, color_arg(&x, t[WL_D3D8_TSS_COLORARG0]), color_arg(&x, t[WL_D3D8_TSS_COLORARG1]),
                       color_arg(&x, t[WL_D3D8_TSS_COLORARG2]), &cf);
        if (aop == D3D8_TOP_DISABLE) {
            // (the alpha passes on: CURRENT's)
            ok = half_form(&x, true, D3D8_TOP_SELECTARG1, alpha_arg(&x, D3D8_TA_CURRENT),
                           alpha_arg(&x, D3D8_TA_CURRENT), alpha_arg(&x, D3D8_TA_CURRENT), &af) && ok;
        } else {
            ok = half_form(&x, true, aop, alpha_arg(&x, t[WL_D3D8_TSS_ALPHAARG0]), alpha_arg(&x, t[WL_D3D8_TSS_ALPHAARG1]),
                           alpha_arg(&x, t[WL_D3D8_TSS_ALPHAARG2]), &af) && ok;
        }
        if (tex[s] == NULL && !g_nulltex_old) { // (game-mc3c: a read of no texture passes CURRENT on, as the XDK's)
            if (op_reads_texture(cop, t[WL_D3D8_TSS_COLORARG0], t[WL_D3D8_TSS_COLORARG1], t[WL_D3D8_TSS_COLORARG2])) {
                Arg cur = color_arg(&x, D3D8_TA_CURRENT);

                half_form(&x, false, D3D8_TOP_SELECTARG1, cur, cur, cur, &cf);
            }
            if (aop != D3D8_TOP_DISABLE &&
                op_reads_texture(aop, t[WL_D3D8_TSS_ALPHAARG0], t[WL_D3D8_TSS_ALPHAARG1], t[WL_D3D8_TSS_ALPHAARG2])) {
                Arg cur = alpha_arg(&x, D3D8_TA_CURRENT);

                half_form(&x, true, D3D8_TOP_SELECTARG1, cur, cur, cur, &af);
            }
        }
        if (!ok) {
            state_unsupported(dev, D3D8_UNS_TEXTURE_OP, cop << 16 | aop);
        }
        if (x.reads_diffuse && x.reads_specular) {
            // (one colour channel a TEV stage: the diffuse)
            state_unsupported(dev, D3D8_UNS_TEXTURE_ARG, D3D8_TA_SPECULAR);
            x.reads_specular = false;
            if (half) {
                half_doubled(&cf); // (lightheadroom: the specular read as the diffuse there, as without it)
            }
        }
        if (half && cf.a == WL_TEV_CC_C0 && cf.b == WL_TEV_CC_ZERO && cf.c == WL_TEV_CC_ZERO &&
            cf.d == WL_TEV_CC_ZERO && cf.op == WL_TEV_ADD && cf.bias == WL_TEV_BIAS_ZERO && cf.scale == WL_TEV_SCALE_1) {
            cf.a = WL_TEV_CC_RASC; // (lightheadroom: the diffuse colour alone, doubled by this stage)
            cf.scale = WL_TEV_SCALE_2;
        }
        if (x.reads_texture && tex[s] != NULL && tex[s]->has_alpha_map && !g_noplane) {
            // the DXT3/5 alpha into REG0's alpha, from map s + 4 at the same coordinate. (xi texfirst S2) Keep this stage
            // before the colour stage below: GX scales a texcoord once, by the map of the last stage that reads it
            // (libogc __GX_SetSUTexRegs), so the colour map's size wins and the alpha map is read at the colour
            // texture's texel coordinates. With a plane of the colour's size either order worked; a shared 8x8 tile
            // (D3D8_ALPHA_TILE) reads its one value anywhere, but moved after the colour stage it would scale the
            // colour map's coordinate to 8 x 8 (gxsoft scales each map by its own size: its tests would not see that)
            st = wl_tev_add_stage(p);
            if (st == NULL) {
                break;
            }
            wl_tev_stage_order(st, (uint8_t)s, (uint8_t)(s + 4u), WL_TEV_NONE);
            wl_tev_stage_alpha(st, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_TEXA, WL_TEV_ADD,
                               WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_REG0);
            state_bind(dev, s, tex[s], true);
        }
        st = wl_tev_add_stage(p);
        if (st == NULL) {
            break;
        }
        wl_tev_stage_order(st, x.reads_texture ? (uint8_t)s : WL_TEV_NONE, x.reads_texture ? (uint8_t)s : WL_TEV_NONE,
                           x.reads_specular ? WL_TEV_CH_COLOR1A1 : x.reads_diffuse ? WL_TEV_CH_COLOR0A0 : WL_TEV_NONE);
        if (x.needs_one) {
            st->kasel = WL_TEV_KSEL_1;
        }
        half_set(st, false, &cf, dest);
        half_set(st, true, &af, dest);
        if (x.reads_texture) {
            out->texcoords |= (uint8_t)(1u << s);
            state_bind(dev, s, tex[s], false);
        }
        if (x.reads_specular) {
            out->colors = 2;
        }
        any = true;
    }
    if (!any) {
        // (stage 0 disabled: the diffuse colour)
        WlTevStage *st = wl_tev_add_stage(p);

        wl_tev_stage_order(st, WL_TEV_NONE, WL_TEV_NONE, WL_TEV_CH_COLOR0A0);
        wl_tev_stage_color(st, WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, WL_TEV_CC_RASC, WL_TEV_ADD,
                           WL_TEV_BIAS_ZERO, half ? WL_TEV_SCALE_2 : WL_TEV_SCALE_1, true, WL_TEV_PREV);
        wl_tev_stage_alpha(st, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_RASA, WL_TEV_ADD,
                           WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_PREV);
    }
    if (half) {
        uint32_t i;
        bool read = false;

        for (i = 1; i < p->stage_count; i++) {
            read = read || reads_doubled(&p->stages[i]);
        }
        if (!read) {
            // (no stage reads the doubled colour: the first stage dropped)
            memmove(&p->stages[0], &p->stages[1], (p->stage_count - 1u) * sizeof p->stages[0]);
            p->stage_count--;
            memset(&p->stages[p->stage_count], 0, sizeof p->stages[0]);
        }
    }
    if (dev->rs[WL_D3D8_RS_SPECULARENABLE] != 0) {
        WlTevStage *st = wl_tev_add_stage(p);

        if (st != NULL) {
            wl_tev_stage_order(st, WL_TEV_NONE, WL_TEV_NONE, WL_TEV_CH_COLOR1A1);
            wl_tev_stage_color(st, WL_TEV_CC_RASC, WL_TEV_CC_ZERO, WL_TEV_CC_ZERO, WL_TEV_CC_CPREV, WL_TEV_ADD,
                               WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_PREV);
            out->colors = 2;
        }
    }
    if (vertex_fog) {
        WlTevStage *st = wl_tev_add_stage(p);
        int slot = wl_tev_konst_slot(p, d3d8_gx_rgba(dev->rs[WL_D3D8_RS_FOGCOLOR]) | 0xFFu);

        if (st != NULL && slot >= 0) {
            // f the current colour + (1 - f) the fog's: lerp(fog, current, f)
            wl_tev_stage_order(st, WL_TEV_NONE, WL_TEV_NONE, WL_TEV_CH_COLOR1A1);
            st->kcsel = wl_tev_kcsel((uint32_t)slot, WL_TEV_K_RGB);
            wl_tev_stage_color(st, WL_TEV_CC_KONST, WL_TEV_CC_CPREV, WL_TEV_CC_RASA, WL_TEV_CC_ZERO, WL_TEV_ADD,
                               WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_PREV);
            out->colors = 2;
        }
    }
}

// ---- the pixel shader -------------------------------------------------------------------------------

// The textures of the stages in `stages`, those in `look` looked up (texture.c), the others none, and their
// coordinates' scales
static void combine_textures(WlD3d8Device *dev, D3d8Texture *tex[D3D8_STAGES], D3d8Combine *out, uint32_t stages,
                             uint32_t look) {
    uint32_t s;

    out->looked = (uint8_t)(look & stages);
    for (s = 0; s < D3D8_STAGES; s++) {
        if ((stages & (1u << s)) == 0) {
            continue;
        }
        tex[s] = (look & (1u << s)) != 0 ? d3d8_texture(dev, s) : NULL;
        if (tex[s] == NULL && (look & (1u << s)) != 0 && dev->tex_null_room && dev->tex_missing_draw != dev->draw + 1u) {
            // (xi crowdtex) a texture set and read, with no copy for want of room: drawn without it (counted once a
            // draw; one the device refuses on purpose, a format or size, is not)
            dev->tex_missing_draw = dev->draw + 1u;
            dev->dstats.tex_missing++;
        }
        out->textures[s] = tex[s];
        out->scale[s][0] = out->scale[s][1] = 1.0f;
        if (tex[s] != NULL && tex[s]->linear) {
            // (a linear texture's coordinates are its texels)
            out->scale[s][0] = 1.0f / (float)tex[s]->width;
            out->scale[s][1] = 1.0f / (float)tex[s]->height;
        }
    }
}

// tev2 (wave fps13): a stage's selections it does not read made one value in every program. the test title's programs differ from
// the one GX holds in four of their ~9 stages at an apply (d20), and a twentieth of the calls sent for them set a konst
// selection the stage does not read (no KONST input in that half) or a swap the stage does not read (no rasterised
// colour or texel input): they change nothing drawn. A program made here gets KSEL_1 (wl_tev_add_stage's) where a
// half reads no KONST and swap table 0 where the stage reads no rasterised colour or no texel, so that two programs
// that read the same differ in no other byte of a stage and the apply (gx_shadow.h's plan) sends nothing for it. A
// stage's output is the same for every value of a selection it does not read (GX.pdf's TEV: KONST is an input like
// the others, and the swap tables act only on the inputs they name). The switch d3d8tev2old: the selections as made.
void d3d8_tev2_canon(WlTevProgram *p) {
    unsigned i, k;

    for (i = 0; i < p->stage_count; i++) {
        WlTevStage *st = &p->stages[i];
        bool kc = false, ka = false, ras = false, texel = false;

        for (k = 0; k < 4u; k++) {
            uint8_t c = st->color.in[k], a = st->alpha.in[k];

            kc |= c == WL_TEV_CC_KONST;
            ka |= a == WL_TEV_CA_KONST;
            ras |= c == WL_TEV_CC_RASC || c == WL_TEV_CC_RASA || a == WL_TEV_CA_RASA;
            texel |= c == WL_TEV_CC_TEXC || c == WL_TEV_CC_TEXA || a == WL_TEV_CA_TEXA;
        }
        st->kcsel = kc ? st->kcsel : (uint8_t)WL_TEV_KSEL_1;
        st->kasel = ka ? st->kasel : (uint8_t)WL_TEV_KSEL_1;
        st->ras_swap = ras ? st->ras_swap : 0u;
        st->tex_swap = texel ? st->tex_swap : 0u;
    }
}

// revsub (d3d8_internal.h d3d8_revsub): REVSUBTRACT's source factor made by a last stage, the program's output (PREV,
// Direct3D's CURRENT) times it, so that GX's subtraction (dst - src, no factors) writes Direct3D's dst - src Fs. Each
// channel by TEV's d + a (1 - c) + b c (GX.pdf's TEV; c 255 taken as 256, so a factor of 1 keeps the colour): SRCALPHA
// lerp(0, C, As) = C As, INVSRCALPHA lerp(C, 0, As) = C (1 - As), SRCCOLOR lerp(0, C, C) = C C, INVSRCCOLOR
// lerp(C, 0, C) = C (1 - C). The alpha (D3D8_REVSUB_ALPHA) As times the factor's alpha the same way (SRCCOLOR's is
// As, INVSRCCOLOR's 1 - As), so that GX's subtraction of the alpha too writes Ad - As Fs; else passed on (the alpha
// test's; raster.c counts the draw where the alpha is written into an EFB with alpha).
// After the specular sum and the vertex's fog stage: Direct3D's blend reads the colour fogged, exact; a table fog is
// GX's, after the TEV (raster.c). No stage left (WL_TEV_MAX_STAGES): counted, the factor dropped.
static void revsub_stage(WlD3d8Device *dev, WlTevProgram *p, uint32_t revsub) {
    uint32_t f = revsub & D3D8_REVSUB_FACTOR;
    bool inv = f == D3D8_REVSUB_INVSRCALPHA || f == D3D8_REVSUB_INVSRCCOLOR;
    uint8_t c = f == D3D8_REVSUB_SRCCOLOR || f == D3D8_REVSUB_INVSRCCOLOR ? WL_TEV_CC_CPREV : WL_TEV_CC_APREV;
    WlTevStage *st;

    if (revsub == 0) {
        return;
    }
    st = wl_tev_add_stage(p);
    if (st == NULL) {
        state_unsupported(dev, D3D8_UNS_BLEND_OP, D3D8_BLENDOP_REVSUBTRACT);
        return;
    }
    wl_tev_stage_order(st, WL_TEV_NONE, WL_TEV_NONE, WL_TEV_NONE);
    wl_tev_stage_color(st, inv ? WL_TEV_CC_CPREV : WL_TEV_CC_ZERO, inv ? WL_TEV_CC_ZERO : WL_TEV_CC_CPREV, c,
                       WL_TEV_CC_ZERO, WL_TEV_ADD, WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_PREV);
    if (revsub & D3D8_REVSUB_ALPHA) {
        wl_tev_stage_alpha(st, inv ? WL_TEV_CA_APREV : WL_TEV_CA_ZERO, inv ? WL_TEV_CA_ZERO : WL_TEV_CA_APREV,
                           WL_TEV_CA_APREV, WL_TEV_CA_ZERO, WL_TEV_ADD, WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true,
                           WL_TEV_PREV);
    }
}

// The program made (the texture stages'); `revsub`: revsub's stage (d3d8_revsub_stage), after the program's
static void combine_make(WlD3d8Device *dev, bool vertex_fog, uint32_t revsub, D3d8Combine *out,
                         D3d8Texture *tex[D3D8_STAGES]) {
    wl_tev_program_init(&out->tev);
    ff_combine(dev, vertex_fog, out, tex);
    revsub_stage(dev, &out->tev, revsub);
    if (!dev->tev2_off) {
        d3d8_tev2_canon(&out->tev);
    }
}

// a kept program's other doings done again for this draw (its textures those of the same stages)
static void state_replay(WlD3d8Device *dev, const D3d8StateEntry *e, D3d8Texture *const tex[D3D8_STAGES],
                         D3d8Combine *out) {
    uint32_t s, n;

    out->program = &e->tev; // (out->tev not made)
    out->texcoords = e->texcoords;
    out->colors = e->colors;
    for (s = 0; s < D3D8_STAGES; s++) {
        if (e->bind_alpha & (1u << s)) {
            d3d8_texture_bind_alpha(dev, s, s + 4u, tex[s]);
        }
        if (e->bind & (1u << s)) {
            d3d8_texture_bind(dev, s, s, tex[s]);
        }
    }
    for (n = 0; n < e->uns_count; n++) {
        d3d8_unsupported(dev, (D3d8Unsupported)e->uns_what[n], e->uns_value[n]);
    }
}

bool d3d8_combine(WlD3d8Device *dev, bool vertex_fog, D3d8Combine *out) {
    D3d8Texture *tex[D3D8_STAGES];
    D3d8StateCache *c = NULL;
    D3d8StateEntry *e = NULL, *set = NULL;
    D3d8StateKey key;
    uint32_t w, hash = 0, read = 0, look = 0xFu, revsub = d3d8_revsub_stage(dev);
    bool again;

    out->texcoords = 0;
    out->colors = 1;
    if (!dev->state_off) {
        if (dev->state_cache == NULL) {
            dev->state_cache = calloc(1, sizeof *dev->state_cache); // (none: every program made, as before)
        }
        c = dev->state_cache;
    }
    // (no state the program is made from set to another value since the last draw, lightheadroom's doubling too)
    again = c != NULL && c->last != NULL && c->last->stamp != 0 && c->last_gen == dev->state_gen &&
            c->last_half == combine_half(dev);
    if (!dev->combine3_off) {
        // combine3: the textures of the stages the program reads alone (the last draw's stages while again): the test title's
        // draws leave textures bound on as many stages as they read, each looked up (its watch asked) and stamped
        look = again ? c->last_read : state_read(dev);
    }
    combine_textures(dev, tex, out, 0xFu, look);
    d3d8_combine_kinds(dev, tex, out); // (cube maps and volumes: texture_cube.c)
    if (c == NULL) {
        combine_make(dev, vertex_fog, revsub, out, tex);
        dev->dstats.state_unkept++;
        out->program = &out->tev;
        dev->tev_last = NULL;
        wl_tev_apply_unchecked(&out->tev);
        return true;
    }
    // ---- kept: the last draw's when no state was set to another value since (and its textures are of the same
    // kinds), else found by the state, or made into the set's least recently used
    c->clock = c->clock + 1u != 0 ? c->clock + 1u : 1u;
    if (again && c->last_fog == vertex_fog && c->last_revsub == revsub &&
        state_textures(tex, c->last_read) == c->last->key.tex) {
        e = c->last;
        dev->dstats.state_repeated++;
    } else {
        // (tev2's key kept from lookup to lookup was a pixel shader's: the fixed function's is state_key3's, with
        // tev2 on or off)
        if (dev->combine3_off) {
            hash = state_key(dev, vertex_fog, revsub, tex, &key, &read);
        } else {
            read = look;
            hash = state_key3(dev, vertex_fog, revsub, tex, read, &key);
        }
        set = c->e[hash & (D3D8_STATE_SETS - 1u)];
        for (w = 0; w < D3D8_STATE_WAYS; w++) {
            if (set[w].stamp != 0 && set[w].hash == hash &&
                (dev->combine3_off ? state_same(&set[w].key, &key) : state_same3(&set[w].key, &key))) {
                e = &set[w];
                break;
            }
        }
        c->last_read = read;
    }
    c->last_gen = dev->state_gen;
    c->last_fog = vertex_fog;
    c->last_half = combine_half(dev);
    c->last_revsub = (uint8_t)revsub;
    if (e != NULL) {
        e->stamp = c->clock;
        state_replay(dev, e, tex, out);
        dev->dstats.state_found++;
    } else {
        e = &set[0];
        for (w = 1; w < D3D8_STATE_WAYS; w++) {
            e = set[w].stamp < e->stamp ? &set[w] : e;
        }
        e->stamp = 0;
        e->bind = e->bind_alpha = e->uns_count = 0;
        dev->tev_last = NULL; // (the entry's program made again, perhaps the one last applied)
        dev->state_rec = e;
        out->program = &out->tev;
        combine_make(dev, vertex_fog, revsub, out, tex);
        if (e->uns_count <= D3D8_STATE_UNS) {
            e->key = key;
            e->hash = hash;
            e->stamp = c->clock;
            e->tev = out->tev;
            out->program = &e->tev;
            e->texcoords = out->texcoords;
            e->colors = out->colors;
            dev->dstats.state_made++;
        } else {
            dev->dstats.state_unkept++;
        }
        dev->state_rec = NULL;
    }
    c->last = e;
    // (what GX holds of it not sent again: gx_shadow.h; nothing at all when GX's TEV is as this device's last apply of
    // the same kept program left it: wl_tev_shadow_generation. A texture moved to another map since is followed by
    // its stages' orders at the next primitive, wl_tev_maps_follow, as the apply would have sent them)
    if (out->program == dev->tev_last && dev->tev_gen == wl_tev_shadow_generation()) {
        dev->dstats.applies_held++;
        return true;
    }
    wl_tev_apply_unchecked_ex(out->program, WL_TEV_APPLY_CHANGES);
    if (!dev->combine2_off && out->program != &out->tev) {
        dev->tev_last = out->program;
        dev->tev_gen = wl_tev_shadow_generation();
    } else {
        dev->tev_last = NULL;
    }
    return true;
}

// (xi nui, 2026-11-26) the program for the device's state made as d3d8_combine makes one it has not kept (combine3's lookups,
// the kinds, combine_make), for the native interface's recipe: no state cache, no apply (the native way applies it, through the
// same WL_TEV_APPLY_CHANGES as a kept program's). The stages the making bound recorded as a kept entry records them.
void d3d8_combine_nui(WlD3d8Device *dev, D3d8Combine *out, uint8_t *bind, uint8_t *bind_alpha) {
    D3d8Texture *tex[D3D8_STAGES];
    D3d8StateEntry rec, *was = dev->state_rec;

    uint32_t s, look = dev->combine3_off ? 0xFu : state_read(dev);

    out->texcoords = 0;
    out->colors = 1;
    // (combine_textures' loop for every stage, its lines: a call of it here would move its inlining into d3d8_combine)
    out->looked = (uint8_t)(look & 0xFu);
    for (s = 0; s < D3D8_STAGES; s++) {
        tex[s] = (look & (1u << s)) != 0 ? d3d8_texture(dev, s) : NULL;
        if (tex[s] == NULL && (look & (1u << s)) != 0 && dev->tex_null_room && dev->tex_missing_draw != dev->draw + 1u) {
            dev->tex_missing_draw = dev->draw + 1u;
            dev->dstats.tex_missing++;
        }
        out->textures[s] = tex[s];
        out->scale[s][0] = out->scale[s][1] = 1.0f;
        if (tex[s] != NULL && tex[s]->linear) {
            out->scale[s][0] = 1.0f / (float)tex[s]->width;
            out->scale[s][1] = 1.0f / (float)tex[s]->height;
        }
    }
    d3d8_combine_kinds(dev, tex, out);
    memset(&rec, 0, sizeof rec);
    dev->state_rec = &rec;
    combine_make(dev, false, d3d8_revsub_stage(dev), out, tex);
    dev->state_rec = was;
    out->program = &out->tev;
    *bind = rec.bind, *bind_alpha = rec.bind_alpha;
}
