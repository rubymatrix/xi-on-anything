// SPDX-License-Identifier: MIT
// The GX command stream checked against the hardware's rules (gx_rules.h). Register layouts as libogc's
// gx.c writes them (and Dolphin's BPMemory reads them): BP 0x00 GEN_MODE, 0x10+s the TEV's indirect
// commands, 0x27 the indirect order, 0x28+k the TEV order, 0x40-0x43 the pixel engine, 0x49-0x52 the EFB
// copy, 0x64-0x66 TLUT loads and TMEM invalidation, 0x80-0xBB the eight maps, 0xC0+2s/0xC1+2s the TEV's
// colour and alpha, 0xF3 the alpha compare, 0xF4 Z texturing, 0xFE the next write's mask; CP 0xA0+n and
// 0xB0+n the arrays.
#include "wl/platform/gx_rules.h"
#include "wl/platform/fault_note.h"

#include <stdio.h>
#include <string.h>

#include "wl/base/base.h"

#define TAG "GXRULES"
#define RULE(rule) ((uint64_t)1 << (rule))
_Static_assert(WL_GXR_COUNT <= 64, "a WlGxRule a bit of a uint64_t");
#define HALF_BANK 0x80000u // TMEM's low bank: 0 .. 512K; the high bank (TLUTs) 512K .. 1M
#define TMEM_BYTES 0x100000u

void wl_gx_rules_init(WlGxRules *r) {
    memset(r, 0, sizeof *r);
    wl_gx_fifo_decode_init(&r->dec);
    r->bp_mask = 0xFFFFFFu;
    memset(r->tlut_start, 0xFF, sizeof r->tlut_start);
    r->vertex_format = -1;
    r->alpha_always = true;
    r->in_step = true;
    r->pixel_dirty = true;
    r->log = true;
}

void wl_gx_rules_restart(WlGxRules *r) {
    r->skip = 0;
    r->frame_seen = false; // (the frame under way was not all seen)
    r->bp_mask = 0xFFFFFFu;
    r->in_step = true;
}

const char *wl_gx_rule_name(unsigned rule) {
    static const char *const names[WL_GXR_COUNT] = {
        "texgen-type",   "texgen-source",  "texgen-input",   "post-matrix",     "pos-matrix",     "tex-matrix",
        "xf-counts",     "vcd-vs-xf",      "genmode-vs-xf",  "no-output",       "emboss",         "no-position",
        "zero-count",    "out-of-step",    "prim-count",     "vcd-tex-gap",     "color1-alone",   "mtxidx-only",
        "vat-format",    "vat-revision",   "array-null",     "array-align",     "array-stride",   "matidx-cp-xf",
        "genmode-counts", "tev-coord",     "tev-color",      "tev-last-prev",   "tev-bump-stage0", "tev-broadcast",
        "ind-stage",     "ind-coord",      "ztex-stage",     "alpha-zbefore",   "blend-dstalpha", "alpha-fmt",
        "blend-logic",   "dither-fmt",     "tex-field",      "tex-pow2",        "tex-ci-filter",  "tex-lod",
        "tex-aniso",     "tmem-size",      "tmem-bank",      "tmem-overlap",    "tmem-tlut",      "tlut-align",
        "tlut-stomped",  "copy-odd",       "copy-efb",       "copy-format",     "copy-stride",    "copy-clear-update",
        "copy-pixsync",  "copy-tmem-stale", "frame-vtx-inval", "frame-tex-inval", "tmem-alias",
        "tex-masked",    "tex-unflushed",  "su-scale",        "chan-vtx-nocolor", "lit-nrm-rows",
    };

    return rule < WL_GXR_COUNT ? names[rule] : "?";
}

const char *wl_gx_rule_source(unsigned rule) {
    static const char *const sources[WL_GXR_COUNT] = {
        "man GXSetTexCoordGen2; GX.pdf 7.1 p54 Table 7-1",
        "man GXSetTexCoordGen2; GX.pdf 7.1 p54",
        "man GXSetTexCoordGen2; verifier W072-W077",
        "GX.pdf 5.6 p39-40; man GXSetTexCoordGen2",
        "GX.pdf 5.6 p39-40 (64 rows); man GXLoadPosMtxImm",
        "GX.pdf 5.6 p39-40; man GXLoadTexMtxImm",
        "man GXSetNumTexGens, GXSetNumChans; W033, W100",
        "GX.pdf 4.6.3 p30, App. C.2 p168 (XF 0x1008 from the descriptor)",
        "GX.pdf 4.6.3 p30-31 (GEN_MODE at GXBegin)",
        "man GXSetNumChans, GXSetNumTexGens; W056",
        "GX.pdf 7.1 p54; man GXSetTexCoordGen; W080-W083",
        "GX.pdf 4.1 p12; W057",
        "man GXBegin",
        "GX.pdf App. C p167; man GXBegin (only vertices inside GXBegin/GXEnd)",
        "man GXBegin; GX.pdf 4.4.1 p17",
        "GX.pdf 4.1 p13; man GXSetVtxDesc; W071",
        "man GXSetChanCtrl, GXSetVtxDesc; W070",
        "GC GPG HW2 Errata 1.3 (IV-2); man GXSetVtxDesc; W069",
        "man GXSetVtxAttrFmt; W058, W059",
        "SDK GXInit __GXInitRevisionBits",
        "man GXSetArray; SDK GXInit sets every array",
        "GX.pdf E.1 p181; man GXSetArray (4-byte aligned)",
        "man GXSetArray (base + index * stride)",
        "SDK __GXSetMatrixIndex (CP 0x30/0x40 with XF 0x1018/0x1019); W096",
        "man GXSetNumTexGens, GXSetNumChans, GXSetNumIndStages",
        "man GXSetTevOrder; W033",
        "man GXSetTevOrder, GXSetNumChans",
        "man GXSetNumTevStages, GXSetTevColorOp; GC GPG 9.6 I-96",
        "man GXSetTevOrder (GX_ALPHA_BUMP)",
        "man GXSetTevOrder; GC GPG 9.11 I-100",
        "man GXSetTevIndirect, GXSetNumIndStages; W007-W014",
        "man GXSetIndTexOrder; W007-W014",
        "man GXSetZTexture; GX.pdf 8.10 p88; GC GPG 9.10 I-100",
        "man GXSetZCompLoc; GC GPG 9.9 I-99",
        "man GXSetBlendMode",
        "man GXSetAlphaUpdate, GXSetDstAlpha",
        "man GXSetBlendMode; GC GPG 11.3",
        "man GXSetDither",
        "man GXInitTexObj, GXInitTexObjLOD",
        "man GXInitTexObj; GX.pdf 8.3.4 p64-65; W022, W023",
        "GX.pdf 8.3.1 p62, 8.3.5 p72; man GXInitTexObjCI; W024",
        "GX.pdf 8.3.5 p67; man GXInitTexObjLOD; W025-W028",
        "GX.pdf 8.3.5 p68; man GXInitTexObjLOD",
        "GX.pdf 8.6.2 p76; man GXInitTexCacheRegion",
        "GX.pdf 8.6.2 p75-76; man GXInitTexCacheRegion (its table)",
        "man GXInitTexCacheRegion (no two overlapping regions active)",
        "GX.pdf 8.6.1 p75, 8.6.5 p82",
        "GX.pdf 8.6.3 p76",
        "GX.pdf 8.6.3 p76 (an entry 16 times: 8 KB a 256-entry TLUT)",
        "GX.pdf 12.1.1 p129, 8.9 p86; man GXSetTexCopySrc",
        "GX.pdf 12.4 p137",
        "man GXSetTexCopyDst",
        "man GXSetTexCopyDst, GXGetTexBufferSize, GXSetDispCopyDst",
        "GX.pdf 12.1.7 p131, 8.9 p87; GC FAQ A008",
        "man GXCopyTex; GX.pdf 8.9 p87",
        "GX.pdf 8.7 p83; man GXInvalidateTexRegion",
        "GX.pdf E.3.2 p184; man GXInvalidateVtxCache",
        "GX.pdf E.3.2 p184; man GXInvalidateTexAll",
        "GX.pdf 8.6.2 p75 (tags are main-memory addresses), 8.7 p83; man GXInvalidateTexRegion",
        "GX.pdf App. C.4 p171 (a register's whole word); man GXSetCoPlanar (the mask: the next BP write only)",
        "man GXState (texture flush issue), GXTexModeSync; GX.pdf 8.8 p83 (a hazard counted: card 34)",
        "GX.pdf App. C.4 p171 (the coordinates scaled to the texture they look up), C.4.8-9 p174",
        "man GXSetChanCtrl, GXSetVtxDesc (a channel's colour from the vertex: the vertex sends it; XF takes colours by "
        "count); W070",
        "xiwl's console runs c31-c36 (xi-on-anything's chick: lit from per-frame rows, wrong on a Wii, Dolphin right)",
    };

    return rule < WL_GXR_COUNT ? sources[rule] : "?";
}

// ---- counting ------------------------------------------------------------------------------------------------

static void hit(WlGxRules *r, unsigned rule, uint32_t at, uint32_t reg, uint32_t value) {
    uint32_t k = r->count[rule]++;
    const bool note = (WL_GXR_NOTES & RULE(rule)) != 0;

    if (!note) {
        wl_fault_note(WL_FAULT_GX_RULE, rule, 0u, wl_gx_rule_name(rule)); // (fault_note.h: the flight recorder's)
    }

    if (k < WL_GX_RULES_LOGGED) {
        WlGxRuleCase *c = &r->cases[rule][k];
        static const char *const spaces[] = {"?", "BP", "CP", "XF", "PRIM"};
        unsigned space = (reg >> 16) & 7u;

        c->draw = r->primitives;
        c->frame = r->frames;
        c->at = r->address + at;
        c->reg = reg;
        c->value = value;
        if (r->log && note) {
            WL_LOG_I(TAG, "note %s: draw %u frame %u (FIFO %08x): %s %02x = %08x; %s", wl_gx_rule_name(rule),
                     (unsigned)c->draw, (unsigned)c->frame, (unsigned)c->at, spaces[space < 5u ? space : 0u],
                     (unsigned)(reg & 0xFFFFu), (unsigned)value, wl_gx_rule_source(rule));
        } else if (r->log) {
            WL_LOG_E(TAG, "%s: draw %u frame %u (FIFO %08x): %s %02x = %08x; %s", wl_gx_rule_name(rule),
                     (unsigned)c->draw, (unsigned)c->frame, (unsigned)c->at, spaces[space < 5u ? space : 0u],
                     (unsigned)(reg & 0xFFFFu), (unsigned)value, wl_gx_rule_source(rule));
        }
    }
}

static uint32_t rules_sum(const WlGxRules *r, bool notes) {
    uint32_t n = 0;
    unsigned rule;

    for (rule = 0; rule < WL_GXR_COUNT; rule++) {
        n += ((WL_GXR_NOTES & RULE(rule)) != 0) == notes ? r->count[rule] : 0u;
    }
    return n;
}

static void rules_text(const WlGxRules *r, bool notes, char *out, unsigned size) {
    unsigned rule, n = 0;

    if (size == 0) {
        return;
    }
    out[0] = '\0';
    for (rule = 0; rule < WL_GXR_COUNT; rule++) {
        int m;

        if (r->count[rule] == 0 || ((WL_GXR_NOTES & RULE(rule)) != 0) != notes) {
            continue;
        }
        m = snprintf(out + n, size - n, "%s%s %u", n != 0 ? ", " : "", wl_gx_rule_name(rule), (unsigned)r->count[rule]);
        if (m < 0 || n + (unsigned)m >= size) {
            break;
        }
        n += (unsigned)m;
    }
    if (n == 0) {
        (void)snprintf(out, size, "none");
    }
}

uint32_t wl_gx_rules_broken(const WlGxRules *r) {
    return rules_sum(r, false);
}

void wl_gx_rules_counts_text(const WlGxRules *r, char *out, unsigned size) {
    rules_text(r, false, out, size);
}

uint32_t wl_gx_rules_noted(const WlGxRules *r) {
    return rules_sum(r, true);
}

void wl_gx_rules_notes_text(const WlGxRules *r, char *out, unsigned size) {
    rules_text(r, true, out, size);
}

// ---- registers -----------------------------------------------------------------------------------------------

static inline bool bp_has(const WlGxRules *r, unsigned reg) {
    return (r->bp_known[reg >> 5] >> (reg & 31u)) & 1u;
}

static inline uint32_t bp_reg(unsigned reg) {
    return (uint32_t)WL_GXR_SPACE_BP << 16 | reg;
}

// a component's bytes (u8 s8 u16 s16 f32) and a colour's (565 888 888x 4444 6666 8888)
static uint32_t comp_bytes(uint32_t type) {
    static const uint8_t bytes[8] = {1, 1, 2, 2, 4, 4, 4, 4};

    return bytes[type & 7u];
}

static uint32_t colour_bytes(uint32_t type) {
    static const uint8_t bytes[8] = {2, 3, 4, 2, 3, 4, 4, 4};

    return bytes[type & 7u];
}

// a coordinate's count bit and type: TEX0 in VAT A from bit 21, 1-3 and 4's in B, 5-7 in C
static uint32_t tex_cnt_fmt(const WlGxRules *r, unsigned format, unsigned n, bool *known) {
    const uint32_t *v = r->dec.vat[format];
    static const uint8_t word[8] = {0, 1, 1, 1, 1, 2, 2, 2}, shift[8] = {21, 0, 9, 18, 27, 5, 14, 23};

    *known = (r->dec.vat_known[format] >> word[n]) & 1u;
    return v[word[n]] >> shift[n];
}

// ---- the vertex state ----------------------------------------------------------------------------------------

static void vertex_rule(WlGxRules *r, unsigned rule, uint32_t reg, uint32_t value) {
    if (!(r->vertex_rules & RULE(rule))) {
        r->vertex_rules |= RULE(rule);
        r->hit_reg[rule] = reg;
        r->hit_value[rule] = value;
    }
}

static void vertex_state(WlGxRules *r, unsigned format) {
    const WlGxDecode *s = &r->dec;
    uint32_t lo = s->vcd[0], hi = s->vcd[1], a = s->vat[format][0], b = s->vat[format][1], n;
    bool lo_known = s->vcd_known & 1u, hi_known = (s->vcd_known >> 1) & 1u, a_known = s->vat_known[format] & 1u;
    uint32_t cp50 = (uint32_t)WL_GXR_SPACE_CP << 16 | 0x50u, cp60 = (uint32_t)WL_GXR_SPACE_CP << 16 | 0x60u;
    uint32_t element[12] = {0};

    r->vertex_rules = 0;
    r->vertex_dirty = false;
    r->vertex_format = (int)format;
    if (hi_known) {
        for (n = 0; n + 1u < 8u; n++) {
            if (((hi >> (2u * n)) & 3u) == 0 && (hi >> (2u * (n + 1u))) != 0) {
                vertex_rule(r, WL_GXR_VCD_TEX_GAP, cp60, hi);
                break;
            }
        }
    }
    if (lo_known && ((lo >> 13) & 3u) == 0 && ((lo >> 15) & 3u) != 0) {
        vertex_rule(r, WL_GXR_COLOR1_ALONE, cp50, lo);
    }
    if (lo_known && hi_known && ((lo >> 9) & 3u) >= 2u && (lo & 0x1FFu) != 0 && ((lo >> 11) & 0x3Fu) == 0 && hi == 0) {
        vertex_rule(r, WL_GXR_MTXIDX_ONLY, cp50, lo);
    }
    if (lo_known && a_known) {
        uint32_t reg = (uint32_t)WL_GXR_SPACE_CP << 16 | (0x70u + format), nrm_type = (a >> 10) & 7u;
        bool nbt = (a >> 9) & 1u;

        if (((a >> 1) & 7u) > 4u || (((lo >> 11) & 3u) != 0 && nrm_type != 1u && nrm_type != 3u && nrm_type != 4u) ||
            (((lo >> 13) & 3u) != 0 && ((a >> 14) & 7u) > 5u) || (((lo >> 15) & 3u) != 0 && ((a >> 18) & 7u) > 5u)) {
            vertex_rule(r, WL_GXR_VAT_FORMAT, reg, a);
        }
        if (!((a >> 30) & 1u)) {
            vertex_rule(r, WL_GXR_VAT_REVISION, reg, a);
        }
        element[0] = ((a & 1u) ? 3u : 2u) * comp_bytes(a >> 1);
        element[1] = (nbt && !((a >> 31) & 1u) ? 9u : 3u) * comp_bytes(nrm_type);
        element[2] = colour_bytes(a >> 14);
        element[3] = colour_bytes(a >> 18);
    }
    if ((s->vat_known[format] >> 1) & 1u && !((b >> 31) & 1u)) {
        vertex_rule(r, WL_GXR_VAT_REVISION, (uint32_t)WL_GXR_SPACE_CP << 16 | (0x80u + format), b);
    }
    if (hi_known) {
        for (n = 0; n < 8u; n++) {
            bool known;
            uint32_t cf = tex_cnt_fmt(r, format, n, &known);

            if (((hi >> (2u * n)) & 3u) == 0 || !known) {
                continue;
            }
            if (((cf >> 1) & 7u) > 4u) {
                vertex_rule(r, WL_GXR_VAT_FORMAT, (uint32_t)WL_GXR_SPACE_CP << 16 | (0x70u + 0x10u * (n == 0 ? 0u : n < 5u ? 1u : 2u) + format),
                            cf);
            }
            element[4u + n] = ((cf & 1u) ? 2u : 1u) * comp_bytes(cf >> 1);
        }
    }
    // the arrays of the indexed attributes
    for (n = 0; n < 12u; n++) {
        uint32_t mode;

        if (n < 4u) {
            if (!lo_known) {
                continue;
            }
            mode = (lo >> (9u + 2u * n)) & 3u;
        } else {
            if (!hi_known) {
                continue;
            }
            mode = (hi >> (2u * (n - 4u))) & 3u;
        }
        if (mode < 2u) {
            continue;
        }
        if ((r->array_known >> n) & 1u) {
            uint32_t reg = (uint32_t)WL_GXR_SPACE_CP << 16 | (0xA0u + n);

            if (r->array[n] == 0) {
                vertex_rule(r, WL_GXR_ARRAY_NULL, reg, 0);
            } else if (r->array[n] & 3u) {
                vertex_rule(r, WL_GXR_ARRAY_ALIGN, reg, r->array[n]);
            }
        }
        if (((r->stride_known >> n) & 1u) && r->stride[n] != 0 && element[n] != 0 && r->stride[n] < element[n]) {
            vertex_rule(r, WL_GXR_ARRAY_STRIDE, (uint32_t)WL_GXR_SPACE_CP << 16 | (0xB0u + n), r->stride[n]);
        }
    }
    // the channels GX rasterizes (XF 0x1009) against what the vertex sends: a material (any channel's) or ambient (a
    // lit one's) the vertex's colour (XF 0x100E + n: COLOR0, COLOR1, ALPHA0, ALPHA1; bit 0 the material's source, bit
    // 1 lighting, bit 6 the ambient's source) with no such colour in XF's count (0x1008: colours by count); a lit one
    // whose normal the descriptor reads by index (CP 0x50 bits 11-12) from an array not its own (CP 0xA1, 0xB1)
    if (s->xf_colors_known) {
        const uint32_t chans = s->xf_colors & 3u;

        for (n = 0; n < 4u; n++) {
            const uint32_t v = s->xf_chan[n], ch = n & 1u, reg = (uint32_t)WL_GXR_SPACE_XF << 16 | (0x100Eu + n);
            const bool lit = (v >> 1) & 1u;

            if (ch >= chans || !((s->xf_chan_known >> n) & 1u)) {
                continue;
            }
            if (s->xf_in_known && (s->xf_in & 3u) <= ch && ((v & 1u) || (lit && ((v >> 6) & 1u)))) {
                vertex_rule(r, WL_GXR_CHAN_VTX_NOCOLOR, reg, v);
            }
            if (lit && lo_known && ((lo >> 11) & 3u) >= 2u &&
                ((((r->stride_known >> 1) & 1u) && element[1] != 0 && r->stride[1] != element[1]) ||
                 (((r->array_known >> 1) & 1u) && (r->array[1] & 31u) != 0))) {
                vertex_rule(r, WL_GXR_LIT_NRM_ROWS, (uint32_t)WL_GXR_SPACE_CP << 16 | 0xA1u, r->array[1]);
            }
        }
    }
    // the matrix indices' two copies
    for (n = 0; n < 2u; n++) {
        uint32_t mask = n == 0 ? 0x3FFFFFFFu : 0x00FFFFFFu;

        if (((s->cp_matidx_known & s->xf_matidx_known) >> n) & 1u &&
            ((s->cp_matidx[n] ^ s->xf_matidx[n]) & mask) != 0) {
            vertex_rule(r, WL_GXR_MATIDX_CP_XF, (uint32_t)WL_GXR_SPACE_XF << 16 | (0x1018u + n), s->xf_matidx[n]);
        }
    }
}

// ---- the maps ------------------------------------------------------------------------------------------------

static void map_rule(WlGxRulesMap *m, unsigned rule, uint32_t reg, uint32_t value) {
    unsigned k = rule - WL_GXR_MAP_FIRST;

    if (!(m->rules & RULE(rule))) {
        m->rules |= RULE(rule);
        m->reg[k] = reg;
        m->value[k] = value;
    }
}

static bool pow2(uint32_t v) {
    return v != 0 && (v & (v - 1u)) == 0;
}

static unsigned log2_floor(uint32_t v) {
    unsigned n = 0;

    while (v > 1u) {
        v >>= 1;
        n++;
    }
    return n;
}

// a level's bytes: whole 32-byte tiles (64 for RGBA8's two lines)
static uint32_t level_bytes(unsigned format, uint32_t w, uint32_t h) {
    uint32_t tw = 4, th = 4, tile = 32;

    switch (format) {
    case 0: // I4
    case 8: // C4
    case 14: // CMPR
        tw = 8;
        th = 8;
        break;
    case 1: // I8
    case 2: // IA4
    case 9: // C8
        tw = 8;
        break;
    case 6: tile = 64; break; // RGBA8
    default: break;
    }
    return ((w + tw - 1u) / tw) * ((h + th - 1u) / th) * tile;
}

static bool ranges_meet(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    return a0 < b1 && b0 < a1;
}

// whether TLUT loads wrote any 512-byte block of TMEM's [start, end)
static bool tlut_written(const WlGxRules *r, uint32_t start, uint32_t end) {
    uint32_t b0, b1, b;

    if (end <= HALF_BANK) {
        return false;
    }
    start = start > HALF_BANK ? start : HALF_BANK;
    end = end < TMEM_BYTES ? end : TMEM_BYTES;
    b0 = (start - HALF_BANK) >> 9;
    b1 = (end - HALF_BANK + 511u) >> 9;
    for (b = b0; b < b1;) {
        if ((b & 31u) == 0 && b + 32u <= b1) {
            if (r->tlut_written[b >> 5] != 0) {
                return true;
            }
            b += 32u;
            continue;
        }
        if ((r->tlut_written[b >> 5] >> (b & 31u)) & 1u) {
            return true;
        }
        b++;
    }
    return false;
}

// a cache region's register (image1 even, image2 odd) checked; its range in *out
static void region_check(WlGxRules *r, WlGxRulesMap *m, uint32_t v, unsigned reg, bool mip32, WlGxTmemRange *out) {
    uint32_t cw = (v >> 15) & 7u, ch = (v >> 18) & 7u, base = (v & 0x7FFFu) << 5, bytes;

    (void)r;
    if (cw != ch || cw < 3u || cw > 5u || (base & 2047u) != 0) {
        map_rule(m, WL_GXR_TMEM_SIZE, bp_reg(reg), v);
    }
    bytes = cw >= 3u && cw <= 5u ? 0x8000u << (2u * (cw - 3u)) : 0x8000u;
    if (mip32) {
        bytes *= 2u; // (a mipmapped 32-bit texture: each half holds the even and the odd levels' lines)
    }
    out->start = base;
    out->end = base + bytes;
    if ((base < HALF_BANK && out->end > HALF_BANK) || out->end > TMEM_BYTES) {
        map_rule(m, WL_GXR_TMEM_BANK, bp_reg(reg), v);
    }
}

static void map_verdict(WlGxRules *r, unsigned n) {
    WlGxRulesMap *m = &r->map[n];
    unsigned base = n < 4u ? 0x80u + n : 0xA0u + (n - 4u);
    unsigned r_mode0 = base, r_mode1 = base + 4u, r_image0 = base + 8u, r_image1 = base + 12u, r_image2 = base + 16u,
             r_image3 = base + 20u, r_tlut = base + 24u;
    uint32_t mode0 = r->bp[r_mode0], mode1 = r->bp[r_mode1], image0 = r->bp[r_image0];
    bool k_mode0 = bp_has(r, r_mode0), k_mode1 = bp_has(r, r_mode1), k_image0 = bp_has(r, r_image0);
    uint32_t w = (image0 & 0x3FFu) + 1u, h = ((image0 >> 10) & 0x3FFu) + 1u, format = (image0 >> 20) & 15u;
    uint32_t minf = (mode0 >> 5) & 7u, maxlod = (mode1 >> 8) & 0xFFu, minlod = mode1 & 0xFFu;
    bool mip_filter = k_mode0 && (minf & 3u) != 0 && (minf & 3u) != 3u;
    bool mipmapped = mip_filter && k_mode1 && maxlod > 0;
    bool ci = format >= 8u && format <= 10u;

    // (reg and value are read only under their rule's bit: not cleared)
    m->rules = 0;
    m->used[0].start = m->used[0].end = m->used[1].start = m->used[1].end = 0;
    m->image = m->image_end = m->width = m->height = m->layout = 0;
    m->region_short = false;
    if (k_image0) {
        m->width = w;
        m->height = h;
        if (format == 7u || (format >= 11u && format <= 13u) || format == 15u) {
            map_rule(m, WL_GXR_TEX_FIELD, bp_reg(r_image0), image0);
        }
    }
    if (k_mode0) {
        uint32_t ws = mode0 & 3u, wt = (mode0 >> 2) & 3u, aniso = (mode0 >> 19) & 3u;
        bool edge_off = (mode0 >> 8) & 1u, clamp = (mode0 >> 21) & 1u;

        if (ws == 3u || wt == 3u || (minf & 3u) == 3u || aniso == 3u) {
            map_rule(m, WL_GXR_TEX_FIELD, bp_reg(r_mode0), mode0);
        }
        if ((aniso != 0 && (minf != 6u || edge_off)) || (clamp && edge_off)) {
            map_rule(m, WL_GXR_TEX_ANISO, bp_reg(r_mode0), mode0);
        }
        if (k_image0) {
            if (((ws == 1u || ws == 2u) && !pow2(w)) || ((wt == 1u || wt == 2u) && !pow2(h)) ||
                (mipmapped && (!pow2(w) || !pow2(h)))) {
                map_rule(m, WL_GXR_TEX_POW2, bp_reg(r_image0), image0);
            }
            if (ci && (minf & 3u) == 2u) {
                map_rule(m, WL_GXR_TEX_CI_FILTER, bp_reg(r_mode0), mode0);
            }
        }
    }
    if (k_mode1) {
        if (maxlod > 160u || (mip_filter && minlod > maxlod) ||
            (mipmapped && k_image0 && maxlod > 16u * log2_floor(w > h ? w : h))) {
            map_rule(m, WL_GXR_TEX_LOD, bp_reg(r_mode1), mode1);
        }
    }
    // the TMEM it reads
    if (bp_has(r, r_image1) && !((r->bp[r_image1] >> 21) & 1u)) {
        bool k_format = k_image0;
        bool odd = k_format && (format == 6u || mipmapped);
        bool mip32 = k_format && format == 6u && mipmapped;

        region_check(r, m, r->bp[r_image1], r_image1, mip32, &m->used[0]);
        if (odd && bp_has(r, r_image2)) {
            region_check(r, m, r->bp[r_image2], r_image2, mip32, &m->used[1]);
            if (ranges_meet(m->used[0].start, m->used[0].end, m->used[1].start, m->used[1].end)) {
                map_rule(m, WL_GXR_TMEM_OVERLAP, bp_reg(r_image2), r->bp[r_image2]);
            }
            if (!ci && (m->used[0].start >= HALF_BANK) == (m->used[1].start >= HALF_BANK)) {
                map_rule(m, WL_GXR_TMEM_BANK, bp_reg(r_image2), r->bp[r_image2]);
            }
        }
        if (ci && (m->used[0].end > HALF_BANK || m->used[1].end > HALF_BANK)) {
            map_rule(m, WL_GXR_TMEM_BANK, bp_reg(r_image1), r->bp[r_image1]);
        }
        if (tlut_written(r, m->used[0].start, m->used[0].end) ||
            (m->used[1].end != 0 && tlut_written(r, m->used[1].start, m->used[1].end))) {
            map_rule(m, WL_GXR_TMEM_TLUT, bp_reg(r_image1), r->bp[r_image1]);
        }
    }
    // its TLUT
    if (ci && k_image0 && format != 10u && bp_has(r, r_tlut)) {
        uint32_t t = r->bp[r_tlut], off = t & 0x3FFu, need = format == 8u ? 1u : 16u, b;

        if (format == 9u && (off & 15u) != 0) {
            map_rule(m, WL_GXR_TLUT_ALIGN, bp_reg(r_tlut), t);
        }
        for (b = off; b < off + need && b < 1024u; b++) {
            if (r->tlut_start[b] != 0xFFFFu && r->tlut_start[b] != off) {
                map_rule(m, WL_GXR_TLUT_STOMPED, bp_reg(r_tlut), t);
                break;
            }
        }
    }
    // its image, for the copies' checks
    if (bp_has(r, r_image3) && k_image0) {
        uint32_t levels = 1, bytes = 0, lw = w, lh = h, l;

        if (mipmapped) {
            uint32_t most = log2_floor(w > h ? w : h), want = (maxlod + 15u) / 16u;

            levels = (want < most ? want : most) + 1u;
        }
        for (l = 0; l < levels; l++) {
            bytes += level_bytes(format, lw, lh);
            lw = lw > 1u ? lw >> 1 : 1u;
            lh = lh > 1u ? lh >> 1 : 1u;
        }
        m->image = (r->bp[r_image3] & 0xFFFFFFu) << 5;
        m->image_end = m->image + bytes;
        m->layout = image0 & 0xFFFFFFu;
        if (m->used[0].end != 0) {
            // (a cache, so legal: counted, not a rule. A 32-bit level's halves one in each bank; a mipmapped one's
            // even region holds its even and its odd levels' lines)
            uint32_t region = m->used[0].end - m->used[0].start, level0 = level_bytes(format, w, h);

            region >>= format == 6u && mipmapped ? 1u : 0u;
            level0 >>= format == 6u ? 1u : 0u;
            m->region_short = level0 > region;
        }
    }
}

// ---- the pixel state -----------------------------------------------------------------------------------------

static void pixel_rule(WlGxRules *r, unsigned rule, uint32_t reg, uint32_t value) {
    if (!(r->pixel_rules & RULE(rule))) {
        r->pixel_rules |= RULE(rule);
        r->hit_reg[rule] = reg;
        r->hit_value[rule] = value;
    }
}

static bool compare(uint32_t fn, uint32_t a, uint32_t ref) {
    switch (fn & 7u) {
    case 0: return false;
    case 1: return a < ref;
    case 2: return a == ref;
    case 3: return a <= ref;
    case 4: return a > ref;
    case 5: return a != ref;
    case 6: return a >= ref;
    default: return true;
    }
}

static void alpha_state(WlGxRules *r) {
    uint32_t v = r->bp[0xF3], a;

    r->alpha_dirty = false;
    r->alpha_always = true;
    if (!bp_has(r, 0xF3)) {
        return;
    }
    for (a = 0; a < 256u; a++) {
        bool p0 = compare(v >> 16, a, v & 0xFFu), p1 = compare(v >> 19, a, (v >> 8) & 0xFFu), pass;

        switch ((v >> 22) & 3u) {
        case 0: pass = p0 && p1; break;
        case 1: pass = p0 || p1; break;
        case 2: pass = p0 != p1; break;
        default: pass = p0 == p1; break;
        }
        if (!pass) {
            r->alpha_always = false;
            return;
        }
    }
}

static bool range_equal(const WlGxTmemRange *a, const WlGxTmemRange *b) {
    return a->start == b->start && a->end == b->end;
}

// Each coordinate's scale against the map it is scaled for, as GXBegin sets it (GX.pdf App. C.4 p171): the
// indirect stages' maps first, then the TEV's stages', the last stage reading a coordinate deciding
static void su_scale(WlGxRules *r, uint32_t ntev, uint32_t nind) {
    uint8_t scaled[8];
    uint32_t s, c;

    memset(scaled, 0xFF, sizeof scaled);
    if (bp_has(r, 0x27)) {
        for (s = 0; s < nind && s < 4u; s++) {
            uint32_t v = r->bp[0x27] >> (6u * s);

            scaled[(v >> 3) & 7u] = (uint8_t)(v & 7u);
        }
    }
    for (s = 0; s < ntev; s++) {
        unsigned tref = 0x28u + s / 2u;
        uint32_t f = (s & 1u) ? r->bp[tref] >> 12 : r->bp[tref];

        if (bp_has(r, tref) && ((f >> 6) & 1u)) {
            scaled[(f >> 3) & 7u] = (uint8_t)(f & 7u);
        }
    }
    for (c = 0; c < 8u; c++) {
        const WlGxRulesMap *m;
        unsigned ts0 = 0x30u + 2u * c, ts1 = ts0 + 1u;

        if (scaled[c] == 0xFFu || !bp_has(r, ts0) || !bp_has(r, ts1)) {
            continue;
        }
        m = &r->map[scaled[c]];
        if (m->width != 0 && ((r->bp[ts0] & 0xFFFFu) + 1u != m->width || (r->bp[ts1] & 0xFFFFu) + 1u != m->height)) {
            pixel_rule(r, WL_GXR_SU_SCALE, bp_reg(ts0), r->bp[ts0]);
        }
    }
}

static void pixel_state(WlGxRules *r) {
    uint32_t g = r->bp[0], ntexgen = g & 15u, nchan = (g >> 4) & 7u, ntev = ((g >> 10) & 15u) + 1u,
             nind = (g >> 16) & 7u, s, i;
    uint8_t coord_map[8];
    unsigned last_tref = 0;
    bool last_tex = false, last_known = false;

    r->pixel_dirty = false;
    r->pixel_rules = 0;
    r->used_maps = 0;
    memset(coord_map, 0xFF, sizeof coord_map);
    if (r->alpha_dirty) {
        alpha_state(r);
    }
    if (bp_has(r, 0x00)) {
        if (ntexgen > 8u || nchan > 2u || nind > 4u) {
            pixel_rule(r, WL_GXR_GENMODE_COUNTS, bp_reg(0x00), g);
        }
        for (s = 0; s < ntev; s++) {
            unsigned tref = 0x28u + s / 2u, cenv = 0xC0u + 2u * s, aenv = cenv + 1u;
            uint32_t f = (s & 1u) ? r->bp[tref] >> 12 : r->bp[tref];
            uint32_t map = f & 7u, coord = (f >> 3) & 7u, color = (f >> 7) & 7u;
            bool enable = (f >> 6) & 1u;

            if (bp_has(r, 0x10u + s)) {
                uint32_t ind = r->bp[0x10u + s];

                if ((((ind >> 7) & 3u) != 0 || ((ind >> 9) & 15u) != 0) && (ind & 3u) >= nind) {
                    pixel_rule(r, WL_GXR_IND_STAGE, bp_reg(0x10u + s), ind);
                }
            }
            if (!bp_has(r, tref)) {
                if (s + 1u == ntev) {
                    last_known = false;
                }
                continue;
            }
            if (s + 1u == ntev) {
                last_known = true;
                last_tex = enable;
                last_tref = tref;
            }
            if (enable) {
                r->used_maps |= (uint8_t)(1u << map);
                if (coord >= ntexgen) {
                    pixel_rule(r, WL_GXR_TEV_COORD, bp_reg(tref), r->bp[tref]);
                } else if (coord_map[coord] == 0xFFu) {
                    coord_map[coord] = (uint8_t)map;
                } else if (coord_map[coord] != map) {
                    const WlGxRulesMap *a = &r->map[coord_map[coord]], *b = &r->map[map];

                    if (a->width != 0 && b->width != 0 && (a->width != b->width || a->height != b->height)) {
                        pixel_rule(r, WL_GXR_TEV_BROADCAST, bp_reg(tref), r->bp[tref]);
                    }
                }
            }
            if (color >= 2u && color <= 4u) {
                pixel_rule(r, WL_GXR_TEV_COLOR, bp_reg(tref), r->bp[tref]);
            } else if ((color == 5u || color == 6u) && s == 0) {
                pixel_rule(r, WL_GXR_TEV_BUMP_STAGE0, bp_reg(tref), r->bp[tref]);
            } else if (color <= 1u && bp_has(r, cenv) && bp_has(r, aenv)) {
                uint32_t c = r->bp[cenv], a = r->bp[aenv], k;
                bool reads = false;

                for (k = 0; k < 4u; k++) {
                    uint32_t ci = (c >> (4u * k)) & 15u, ai = (a >> (4u + 3u * k)) & 7u;

                    reads = reads || ci == 10u || ci == 11u || ai == 5u;
                }
                if (reads && nchan < color + 1u) {
                    pixel_rule(r, WL_GXR_TEV_COLOR, bp_reg(tref), r->bp[tref]);
                }
            }
        }
        // the last stage writes PREV
        {
            unsigned cenv = 0xC0u + 2u * (ntev - 1u), aenv = cenv + 1u;

            if (bp_has(r, cenv) && ((r->bp[cenv] >> 22) & 3u) != 0) {
                pixel_rule(r, WL_GXR_TEV_LAST_PREV, bp_reg(cenv), r->bp[cenv]);
            }
            if (bp_has(r, aenv) && ((r->bp[aenv] >> 22) & 3u) != 0) {
                pixel_rule(r, WL_GXR_TEV_LAST_PREV, bp_reg(aenv), r->bp[aenv]);
            }
        }
        // the indirect stages
        if (bp_has(r, 0x27)) {
            for (i = 0; i < nind && i < 4u; i++) {
                uint32_t v = r->bp[0x27] >> (6u * i);

                r->used_maps |= (uint8_t)(1u << (v & 7u));
                if (((v >> 3) & 7u) >= ntexgen) {
                    pixel_rule(r, WL_GXR_IND_COORD, bp_reg(0x27), r->bp[0x27]);
                }
            }
        }
        su_scale(r, ntev, nind);
        if (bp_has(r, 0xF4) && ((r->bp[0xF4] >> 2) & 3u) != 0 && last_known && !last_tex) {
            pixel_rule(r, WL_GXR_ZTEX_STAGE, bp_reg(last_tref), r->bp[last_tref]);
        }
    }
    // the pixel engine
    if (bp_has(r, 0x43)) {
        uint32_t pe = r->bp[0x43], format = pe & 7u;

        if (!r->alpha_always && ((pe >> 6) & 1u) && bp_has(r, 0x40) && (r->bp[0x40] & 1u) && ((r->bp[0x40] >> 4) & 1u)) {
            pixel_rule(r, WL_GXR_ALPHA_ZBEFORE, bp_reg(0x43), pe);
        }
        if (bp_has(r, 0x41)) {
            uint32_t c = r->bp[0x41], src = (c >> 8) & 7u, dst = (c >> 5) & 7u;
            bool blend = c & 1u, logic = (c >> 1) & 1u, dither = (c >> 2) & 1u, aupd = (c >> 4) & 1u,
                 sub = (c >> 11) & 1u;

            if (blend && !sub && (src >= 6u || dst >= 6u) && format != 1u) {
                pixel_rule(r, WL_GXR_BLEND_DSTALPHA, bp_reg(0x41), c);
            }
            if ((aupd || (bp_has(r, 0x42) && ((r->bp[0x42] >> 8) & 1u))) && format != 1u) {
                pixel_rule(r, WL_GXR_ALPHA_FMT, bp_reg(0x41), c);
            }
            if (blend && logic) {
                pixel_rule(r, WL_GXR_BLEND_LOGIC, bp_reg(0x41), c);
            }
            if (dither && format == 0) {
                pixel_rule(r, WL_GXR_DITHER_FMT, bp_reg(0x41), c);
            }
        }
    }
    // two maps the draw reads with overlapping regions that are not one shared region
    {
        unsigned a, b, ka, kb;

        for (a = 0; a < 8u; a++) {
            if (!((r->used_maps >> a) & 1u)) {
                continue;
            }
            for (b = a + 1u; b < 8u; b++) {
                if (!((r->used_maps >> b) & 1u)) {
                    continue;
                }
                for (ka = 0; ka < 2u; ka++) {
                    for (kb = 0; kb < 2u; kb++) {
                        const WlGxTmemRange *x = &r->map[a].used[ka], *y = &r->map[b].used[kb];

                        if (x->end != 0 && y->end != 0 && ranges_meet(x->start, x->end, y->start, y->end) &&
                            !range_equal(x, y)) {
                            unsigned reg = (b < 4u ? 0x8Cu + b : 0xACu + (b - 4u)) + 4u * kb;

                            pixel_rule(r, WL_GXR_TMEM_OVERLAP, bp_reg(reg), r->bp[reg]);
                        }
                    }
                }
            }
        }
    }
}

// ---- copies, TLUT loads, invalidations -----------------------------------------------------------------------

static void copy_execute(WlGxRules *r, uint32_t v, uint32_t at) {
    bool disp = (v >> 14) & 1u, clear = (v >> 11) & 1u, half = (v >> 9) & 1u;
    uint32_t tl = r->bp[0x49], wh = r->bp[0x4A], x = tl & 0x3FFu, y = (tl >> 10) & 0x3FFu, w = (wh & 0x3FFu) + 1u,
             h = ((wh >> 10) & 0x3FFu) + 1u, stride = r->bp[0x4D] & 0x3FFu;
    bool rect = bp_has(r, 0x49) && bp_has(r, 0x4A), aa = bp_has(r, 0x43) && (r->bp[0x43] & 7u) == 2u;

    if (rect) {
        if ((x | y) & 1u) {
            hit(r, WL_GXR_COPY_ODD, at, bp_reg(0x49), tl);
        } else if ((w | h) & 1u) {
            hit(r, WL_GXR_COPY_ODD, at, bp_reg(0x4A), wh);
        }
        if (x + w > 640u || y + h > (aa ? 264u : 528u)) {
            hit(r, WL_GXR_COPY_EFB, at, bp_reg(0x4A), wh);
        }
    }
    if (clear) {
        if (bp_has(r, 0x40) && !((r->bp[0x40] >> 4) & 1u)) {
            hit(r, WL_GXR_COPY_CLEAR_UPDATE, at, bp_reg(0x40), r->bp[0x40]);
        } else if (bp_has(r, 0x41) && !((r->bp[0x41] >> 3) & 1u)) {
            hit(r, WL_GXR_COPY_CLEAR_UPDATE, at, bp_reg(0x41), r->bp[0x41]);
        }
    }
    if (disp) {
        // (a frame ends: since the last one, the vertex cache and the whole texture cache invalidated)
        if (r->frame_seen) {
            if (!r->frame_vtx_inval) {
                hit(r, WL_GXR_FRAME_VTX_INVAL, at, bp_reg(0x52), v);
            }
            if (!r->frame_tex_inval[0] || !r->frame_tex_inval[1]) {
                hit(r, WL_GXR_FRAME_TEX_INVAL, at, bp_reg(0x52), v);
            }
        }
        r->frame_seen = true;
        r->frame_vtx_inval = false;
        r->frame_tex_inval[0] = r->frame_tex_inval[1] = false;
        r->frames++;
        if (rect && bp_has(r, 0x4D) && stride < (w + 15u) / 16u) {
            hit(r, WL_GXR_COPY_STRIDE, at, bp_reg(0x4D), r->bp[0x4D]);
        }
        return;
    }
    {
        // the texture copy's format: bits 4-6 and 3 (libogc's GX_SetTexCopyDst); a Z copy when the EFB is Z24
        static const uint8_t bits[16] = {4, 8, 8, 16, 16, 16, 32, 8, 8, 8, 8, 16, 16, 0, 0, 0};
        static const uint16_t z_formats = 1u << 0 | 1u << 1 | 1u << 6 | 1u << 9 | 1u << 10 | 1u << 11 | 1u << 12;
        uint32_t format = ((v >> 4) & 7u) | (v & 8u), bpp = bits[format], tw, th, ow, oh, need, rows, bytes;
        bool z = bp_has(r, 0x43) && (r->bp[0x43] & 7u) == 3u;

        if (bpp == 0 || (z && !((z_formats >> format) & 1u))) {
            hit(r, WL_GXR_COPY_FORMAT, at, bp_reg(0x52), v);
            return;
        }
        if (!rect) {
            return;
        }
        tw = bpp == 4u || bpp == 8u ? 8u : 4u;
        th = bpp == 4u ? 8u : 4u;
        ow = half ? (w > 1u ? w / 2u : 1u) : w;
        oh = half ? (h > 1u ? h / 2u : 1u) : h;
        need = (ow + tw - 1u) / tw * (bpp == 32u ? 2u : 1u);
        rows = (oh + th - 1u) / th;
        if (bp_has(r, 0x4D) && stride < need) {
            hit(r, WL_GXR_COPY_STRIDE, at, bp_reg(0x4D), r->bp[0x4D]);
        }
        if (!bp_has(r, 0x4B)) {
            return;
        }
        bytes = (stride > need ? stride : need) * 32u * rows;
        if (r->copies == WL_GX_RULES_COPIES) {
            memmove(&r->copy[0], &r->copy[1], (WL_GX_RULES_COPIES - 1u) * sizeof r->copy[0]);
            r->copies--;
        }
        r->copy[r->copies].start = (r->bp[0x4B] & 0xFFFFFFu) << 5;
        r->copy[r->copies].end = r->copy[r->copies].start + bytes;
        r->copy[r->copies].seq = ++r->seq;
        r->copy[r->copies].pixsync = false;
        r->copies++;
    }
}

static void tlut_load(WlGxRules *r, uint32_t v) {
    uint32_t off = v & 0x3FFu, count = (v >> 10) & 0x7FFu, b;

    for (b = off; b < off + count && b < 1024u; b++) {
        r->tlut_start[b] = (uint16_t)off;
        r->tlut_written[b >> 5] |= 1u << (b & 31u);
    }
    r->map_dirty = 0xFF;
}

static void invalidate(WlGxRules *r, uint32_t v) {
    uint32_t first = v & 0x1FFu, size = (v >> 9) & 15u, units = size < 9u ? 1u << size : 512u, k, i;

    r->seq++;
    for (k = 0; k < units && first + k < 512u; k++) {
        r->inval_seq[first + k] = r->seq;
    }
    // (GX_InvalidateTexAll: 0x1000 and 0x1100, each half's 512 KB)
    for (i = 0; i < 2u; i++) {
        if (first <= 256u * i && first + units >= 256u * (i + 1u)) {
            r->full_inval_seq[i] = r->seq;
            r->frame_tex_inval[i] = true;
        }
    }
    // (the images read before both halves were invalidated: no line of them left, tmem-alias)
    for (i = k = 0; i < r->image_count; i++) {
        if (r->full_inval_seq[0] <= r->images[i].seq || r->full_inval_seq[1] <= r->images[i].seq) {
            r->images[k++] = r->images[i];
        }
    }
    r->images_dirty = r->images_dirty || k != r->image_count;
    r->image_count = k;
    // (copies synced and their TMEM invalidated whole: nothing left to check)
    for (i = 0; i < r->copies;) {
        if (r->copy[i].pixsync && r->full_inval_seq[0] > r->copy[i].seq && r->full_inval_seq[1] > r->copy[i].seq) {
            memmove(&r->copy[i], &r->copy[i + 1u], (r->copies - i - 1u) * sizeof r->copy[0]);
            r->copies--;
            continue;
        }
        i++;
    }
}

static void bp_write(WlGxRules *r, uint32_t reg, uint32_t value, uint32_t at) {
    uint32_t mask = r->bp_mask, i;

    r->bp_mask = 0xFFFFFFu;
    if (reg == 0xFEu) {
        r->bp_mask = value;
        return;
    }
    if (mask != 0xFFFFFFu && ((reg >= 0x30u && reg < 0x40u) || (reg >= 0x64u && reg < 0x67u) ||
                              (reg >= 0x80u && reg < 0xBCu && (reg & 0x1Fu) < 0x1Cu))) {
        hit(r, WL_GXR_TEX_MASKED, at, bp_reg(reg), value); // (part of a texture's state left as it was)
    }
    if (mask != 0xFFFFFFu) {
        if (!bp_has(r, reg)) {
            return; // (a masked write of a register not seen: still not known)
        }
        value = (r->bp[reg] & ~mask) | (value & mask);
    }
    r->bp[reg] = value;
    r->bp_known[reg >> 5] |= 1u << (reg & 31u);
    if (reg == 0x00u) {
        r->dec.genmode = value; // (the decoder's copy, the mask applied)
        r->dec.genmode_known = true;
        r->pixel_dirty = true;
    } else if ((reg >= 0x10u && reg < 0x20u) || (reg >= 0x27u && reg < 0x40u) || (reg >= 0x40u && reg < 0x43u) ||
               (reg >= 0xC0u && reg < 0xE0u) || reg == 0xF4u) {
        r->pixel_dirty = true; // (0x30-0x3F the coordinates' scale: su-scale)
    } else if (reg == 0x0Fu || reg == 0x63u) {
        r->tex_unflushed = 0; // (the imask's texture flush, GXTexModeSync)
        r->tex_flushes += reg == 0x0Fu ? 1u : 0u;
        r->tex_syncs += reg == 0x63u ? 1u : 0u;
    } else if (reg == 0x43u) {
        // (GXPixModeSync writes the PE control: the copies before it are done before a later draw reads them)
        for (i = 0; i < r->copies; i++) {
            r->copy[i].pixsync = true;
        }
        r->pixel_dirty = true;
    } else if (reg == 0xF3u) {
        r->alpha_dirty = true;
        r->pixel_dirty = true;
    } else if (reg >= 0x80u && reg < 0xBCu && (reg & 0x1Fu) < 0x1Cu) {
        r->map_dirty |= (uint8_t)(1u << ((reg & 3u) + (reg >= 0xA0u ? 4u : 0u)));
        r->tex_unflushed |= (uint8_t)(1u << ((reg & 3u) + (reg >= 0xA0u ? 4u : 0u)));
    } else if (reg == 0x65u) {
        tlut_load(r, value);
    } else if (reg == 0x66u) {
        invalidate(r, value);
    } else if (reg == 0x52u) {
        copy_execute(r, value, at);
    }
}

// ---- a primitive ---------------------------------------------------------------------------------------------

static void draw_hit(WlGxRules *r, uint64_t *seen, unsigned rule, uint32_t at, uint32_t reg, uint32_t value) {
    if (!(*seen & RULE(rule))) {
        *seen |= RULE(rule);
        hit(r, rule, at, reg, value);
    }
}

static uint32_t inval_least(const WlGxRules *r, const WlGxTmemRange *t) {
    uint32_t least = UINT32_MAX, k;

    for (k = t->start >> 11; k < 512u && k < (t->end + 2047u) >> 11; k++) {
        least = r->inval_seq[k] < least ? r->inval_seq[k] : least;
    }
    return least;
}

// A map's image against the images read since the last whole invalidation (tmem-alias): the same image (address,
// format and size) again is kept once; one overlapping it otherwise breaks the rule. Whether it does.
static bool image_alias(WlGxRules *r, const WlGxRulesMap *m) {
    uint32_t k;
    bool alias = false, same = false;

    for (k = 0; k < r->image_count; k++) {
        const WlGxRulesImage *e = &r->images[k];

        if (!ranges_meet(m->image, m->image_end, e->start, e->end)) {
            continue;
        }
        if (e->start == m->image && e->layout == m->layout) {
            same = true;
        } else {
            alias = true;
        }
    }
    if (!same) {
        if (r->image_count < WL_GX_RULES_IMAGES) {
            WlGxRulesImage *e = &r->images[r->image_count++];

            e->start = m->image;
            e->end = m->image_end;
            e->layout = m->layout;
            e->seq = r->seq;
        } else {
            r->images_lost++;
        }
    }
    return alias;
}

static void primitive(WlGxRules *r, const WlGxCmd *c, uint32_t at) {
    static const uint8_t multiple[8] = {4, 4, 3, 1, 1, 2, 1, 1}, least[8] = {4, 4, 3, 3, 3, 2, 2, 1};
    uint32_t kind = (c->opcode >> 3) & 7u, format = c->opcode & 7u, prim = (uint32_t)WL_GXR_SPACE_PRIM << 16 | c->opcode;
    uint64_t seen = 0, rules;
    unsigned n, rule;
    bool maps_changed = r->map_dirty != 0, pixel_changed = r->pixel_dirty;

    // (the decoder's: the transform unit's state against the descriptor, BP's counts; the decoder's rule n is
    // WlGxRule n)
    for (n = 0; n < WL_GX_RULES; n++) {
        if ((c->rules >> n) & 1u) {
            draw_hit(r, &seen, n, at, prim, c->count);
        }
    }
    if (c->count != 0 && (c->count % multiple[kind] != 0 || c->count < least[kind])) {
        draw_hit(r, &seen, WL_GXR_PRIM_COUNT, at, prim, c->count);
    }
    if (r->vertex_dirty || r->vertex_format != (int)format) {
        vertex_state(r, format);
    }
    while (r->map_dirty != 0) {
        n = (unsigned)__builtin_ctz(r->map_dirty);
        r->map_dirty &= (uint8_t)~(1u << n);
        map_verdict(r, n);
    }
    if (r->pixel_dirty || maps_changed) {
        pixel_state(r);
    }
    rules = r->pixel_rules | r->vertex_rules;
    while (rules != 0) {
        rule = (unsigned)__builtin_ctzll(rules);
        rules &= rules - 1u;
        draw_hit(r, &seen, rule, at, r->hit_reg[rule], r->hit_value[rule]);
    }
    // (the images looked up when the maps, the stages that read them or the images kept changed)
    bool images = maps_changed || pixel_changed || r->images_dirty, region_short = false;

    r->images_dirty = false;
    for (n = 0; n < 8u; n++) {
        const WlGxRulesMap *m = &r->map[n];
        unsigned k;

        if (!((r->used_maps >> n) & 1u)) {
            continue;
        }
        region_short = region_short || m->region_short;
        if (images && m->image_end != 0 && image_alias(r, m)) {
            unsigned image3 = (n < 4u ? 0x94u + n : 0xB4u + (n - 4u));

            draw_hit(r, &seen, WL_GXR_TMEM_ALIAS, at, bp_reg(image3), r->bp[image3]);
        }
        rules = m->rules;
        while (rules != 0) {
            rule = (unsigned)__builtin_ctzll(rules);
            rules &= rules - 1u;
            draw_hit(r, &seen, rule, at, m->reg[rule - WL_GXR_MAP_FIRST], m->value[rule - WL_GXR_MAP_FIRST]);
        }
        // a texture an EFB copy wrote: the copy synced, the map's TMEM invalidated since
        for (k = 0; k < r->copies && m->image_end != 0; k++) {
            unsigned image3 = (n < 4u ? 0x94u + n : 0xB4u + (n - 4u));

            if (!ranges_meet(m->image, m->image_end, r->copy[k].start, r->copy[k].end)) {
                continue;
            }
            if (!r->copy[k].pixsync) {
                draw_hit(r, &seen, WL_GXR_COPY_PIXSYNC, at, bp_reg(image3), r->bp[image3]);
            }
            if ((m->used[0].end != 0 && inval_least(r, &m->used[0]) < r->copy[k].seq) ||
                (m->used[1].end != 0 && inval_least(r, &m->used[1]) < r->copy[k].seq)) {
                draw_hit(r, &seen, WL_GXR_COPY_TMEM_STALE, at, bp_reg(image3), r->bp[image3]);
            }
        }
    }
    r->region_short_draws += region_short ? 1u : 0u;
    // a map written since the last primitive, with no texture flush after the write
    if ((r->used_maps & r->tex_unflushed) != 0) {
        n = (unsigned)__builtin_ctz((unsigned)(r->used_maps & r->tex_unflushed));
        rule = n < 4u ? 0x94u + n : 0xB4u + (n - 4u);
        draw_hit(r, &seen, WL_GXR_TEX_UNFLUSHED, at, bp_reg(rule), r->bp[rule]);
    }
    r->tex_unflushed = 0;
    r->broken_draws += (seen & ~WL_GXR_NOTES) != 0 ? 1u : 0u;
    r->noted_draws += (seen & WL_GXR_NOTES) != 0 ? 1u : 0u;
    r->primitives++;
}

// ---- the feed ------------------------------------------------------------------------------------------------

uint32_t wl_gx_rules_feed(WlGxRules *r, const uint8_t *b, uint32_t n, uint32_t address) {
    uint32_t at = 0, got, bit;
    WlGxCmd c;

    r->address = address;
    r->feeds++;
    if (r->skip != 0) {
        at = r->skip < n ? r->skip : n;
        r->skip -= at;
        r->bytes += at;
    }
    while (at < n && r->in_step) {
        if (b[at] == 0x00u) {
            at++; // (a NOP: the flushes' padding)
            r->bytes++;
            continue;
        }
        got = wl_gx_fifo_decode_one(&r->dec, b, n, at, &c);
        if (got == 0) {
            if (c.kind == WL_GX_CMD_SHORT && c.opcode >= 0x80u && c.opcode < 0xC0u && c.bytes != 0) {
                // (a primitive the bytes end inside: checked now, its vertices skipped as they come)
                primitive(r, &c, at);
                r->commands++;
                r->skip = c.bytes - (n - at);
                r->bytes += n - at;
                return n;
            }
            if (c.kind == WL_GX_CMD_BAD) {
                hit(r, WL_GXR_OUT_OF_STEP, at, 0, b[at]);
                r->in_step = false;
            } else if (c.kind == WL_GX_CMD_SIZE_UNKNOWN) {
                r->unknown_size++;
                r->in_step = false;
            }
            return at;
        }
        r->commands++;
        r->bytes += got;
        if (c.rules != 0 && c.kind != WL_GX_CMD_PRIMITIVE) {
            uint32_t reg = (uint32_t)(c.kind == WL_GX_CMD_CP ? WL_GXR_SPACE_CP : WL_GXR_SPACE_XF) << 16 | c.reg;

            for (bit = 0; bit < WL_GX_RULES; bit++) {
                if ((c.rules >> bit) & 1u) {
                    hit(r, bit, at, reg, c.value);
                }
            }
        }
        switch (c.kind) {
        case WL_GX_CMD_BP: bp_write(r, c.reg, c.value, at); break;
        case WL_GX_CMD_CP:
            if (c.reg >= 0xA0u && c.reg < 0xB0u) {
                r->array[c.reg - 0xA0u] = c.value;
                r->array_known |= (uint16_t)(1u << (c.reg - 0xA0u));
            } else if (c.reg >= 0xB0u && c.reg < 0xC0u) {
                r->stride[c.reg - 0xB0u] = c.value & 0xFFu;
                r->stride_known |= (uint16_t)(1u << (c.reg - 0xB0u));
            }
            r->vertex_dirty = true;
            break;
        case WL_GX_CMD_XF:
            // (the matrix indices; the input counts, channel count and channel controls: chan-vtx-nocolor's,
            // lit-nrm-rows')
            if ((c.reg <= 0x1019u && c.reg + c.count > 0x1018u) || (c.reg <= 0x1011u && c.reg + c.count > 0x1008u)) {
                r->vertex_dirty = true;
            }
            break;
        case WL_GX_CMD_INVAL_VC: r->frame_vtx_inval = true; break;
        case WL_GX_CMD_CALL: r->calls++; break; // (a display list: not followed)
        case WL_GX_CMD_PRIMITIVE: primitive(r, &c, at); break;
        default: break;
        }
        at += got;
    }
    return at;
}
