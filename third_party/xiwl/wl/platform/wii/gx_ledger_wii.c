// SPDX-License-Identifier: MIT
// The GX state ledger's feed on the console (gx_ledger.h): libogc's GX calls wrapped (the linker's --wrap, set
// in wl/platform's CMakeLists.txt), each telling the ledger the slots it sets before it runs. A call inside a
// display list being recorded sets nothing on GX (the list's commands go to memory): not told; a display list
// called makes every slot unknown. Off (wl_gx_ledger_active false), a wrapper is a load, a branch and the call.
#include <ogc/gx.h>
#include <string.h>

#include "wl/platform/gx_ledger.h"

static bool g_listing; // (GX_BeginDispList .. GX_EndDispList: the calls go into the list)

#define ON (__builtin_expect(wl_gx_ledger_active, 0) && !g_listing)

static uint32_t fbits(f32 f) {
    uint32_t w;

    memcpy(&w, &f, sizeof w);
    return w;
}

static uint32_t colour_word(GXColor c) {
    return (uint32_t)c.r << 24 | (uint32_t)c.g << 16 | (uint32_t)c.b << 8 | c.a;
}

static void put(unsigned slot, const uint32_t *w, unsigned n, uint32_t aux) {
    wl_gx_ledger_set(slot, wl_gx_ledger_hash(w, n), aux, slot < WL_GX_LEDGER_SINGLES ? w : NULL, n);
}

static void put_bytes(unsigned slot, const void *p, size_t bytes, uint32_t salt) {
    uint32_t w[17];
    size_t n = bytes / 4u < 16u ? bytes / 4u : 16u;

    memcpy(w, p, n * 4u);
    w[n] = salt;
    wl_gx_ledger_set(slot, wl_gx_ledger_hash(w, (unsigned)n + 1u), 0, NULL, 0);
}

// ---- the transform unit ------------------------------------------------------------------------------

void __real_GX_SetViewport(f32, f32, f32, f32, f32, f32);
void __wrap_GX_SetViewport(f32, f32, f32, f32, f32, f32);
void __wrap_GX_SetViewport(f32 x, f32 y, f32 w, f32 h, f32 n, f32 f) {
    if (ON) {
        uint32_t v[6] = {fbits(x), fbits(y), fbits(w), fbits(h), fbits(n), fbits(f)};

        wl_gx_ledger_set(WL_GX_LEDGER_VIEWPORT, wl_gx_ledger_hash(v, 6), 0, v, 4);
    }
    __real_GX_SetViewport(x, y, w, h, n, f);
}

void __real_GX_LoadProjectionMtx(Mtx44, u8);
void __wrap_GX_LoadProjectionMtx(Mtx44, u8);
void __wrap_GX_LoadProjectionMtx(Mtx44 mt, u8 type) {
    if (ON) {
        uint32_t v[17];

        memcpy(v, mt, 64);
        v[16] = type;
        wl_gx_ledger_set(WL_GX_LEDGER_PROJECTION, wl_gx_ledger_hash(v, 17), type, NULL, 0);
    }
    __real_GX_LoadProjectionMtx(mt, type);
}

static void matrix(unsigned slot, const void *mt, unsigned words, uint32_t salt) {
    uint32_t v[13];

    memcpy(v, mt, words * 4u);
    v[words] = salt;
    wl_gx_ledger_set(slot, wl_gx_ledger_hash(v, words + 1u), 0, NULL, 0);
}

void __real_GX_LoadPosMtxImm(Mtx, u32);
void __wrap_GX_LoadPosMtxImm(Mtx, u32);
void __wrap_GX_LoadPosMtxImm(Mtx mt, u32 id) {
    if (ON && id <= 62u) {
        matrix(WL_GX_LEDGER_XF_MTX + id / 3u, mt, 12, 0);
    }
    __real_GX_LoadPosMtxImm(mt, id);
}

void __real_GX_LoadNrmMtxImm(Mtx, u32);
void __wrap_GX_LoadNrmMtxImm(Mtx, u32);
void __wrap_GX_LoadNrmMtxImm(Mtx mt, u32 id) {
    if (ON && id / 3u < 10u) {
        matrix(WL_GX_LEDGER_NRM_MTX + id / 3u, mt, 12, 0);
    }
    __real_GX_LoadNrmMtxImm(mt, id);
}

void __real_GX_LoadTexMtxImm(Mtx, u32, u8);
void __wrap_GX_LoadTexMtxImm(Mtx, u32, u8);
void __wrap_GX_LoadTexMtxImm(Mtx mt, u32 id, u8 type) {
    if (ON) {
        unsigned words = type == GX_MTX2x4 ? 8u : 12u;

        if (id >= GX_DTTMTX0 && (id - GX_DTTMTX0) / 3u < 20u) {
            matrix(WL_GX_LEDGER_POST_MTX + (id - GX_DTTMTX0) / 3u, mt, words, type);
        } else if (id <= 62u) {
            matrix(WL_GX_LEDGER_XF_MTX + id / 3u, mt, words, type);
        }
    }
    __real_GX_LoadTexMtxImm(mt, id, type);
}

void __real_GX_SetCurrentMtx(u32);
void __wrap_GX_SetCurrentMtx(u32);
void __wrap_GX_SetCurrentMtx(u32 id) {
    if (ON) {
        put(WL_GX_LEDGER_CURRENT_MTX, &id, 1, id);
    }
    __real_GX_SetCurrentMtx(id);
}

void __real_GX_SetNumTexGens(u32);
void __wrap_GX_SetNumTexGens(u32);
void __wrap_GX_SetNumTexGens(u32 n) {
    if (ON) {
        put(WL_GX_LEDGER_NUM_TEXGENS, &n, 1, n);
    }
    __real_GX_SetNumTexGens(n);
}

static void texgen(u16 gen, u32 type, u32 src, u32 mtx, u32 normalize, u32 post) {
    uint32_t v[5] = {type, src, mtx, normalize, post};

    if (gen < 8u) {
        wl_gx_ledger_set(WL_GX_LEDGER_TEXGEN + gen, wl_gx_ledger_hash(v, 5), (mtx & 0xFFu) | (post & 0xFFu) << 8, NULL,
                         0);
    }
}

void __real_GX_SetTexCoordGen(u16, u32, u32, u32);
void __wrap_GX_SetTexCoordGen(u16, u32, u32, u32);
void __wrap_GX_SetTexCoordGen(u16 gen, u32 type, u32 src, u32 mtx) {
    if (ON) {
        texgen(gen, type, src, mtx, GX_FALSE, GX_DTTIDENTITY); // (libogc's: GX_SetTexCoordGen2's defaults)
    }
    __real_GX_SetTexCoordGen(gen, type, src, mtx);
}

void __real_GX_SetTexCoordGen2(u16, u32, u32, u32, u32, u32);
void __wrap_GX_SetTexCoordGen2(u16, u32, u32, u32, u32, u32);
void __wrap_GX_SetTexCoordGen2(u16 gen, u32 type, u32 src, u32 mtx, u32 normalize, u32 post) {
    if (ON) {
        texgen(gen, type, src, mtx, normalize, post);
    }
    __real_GX_SetTexCoordGen2(gen, type, src, mtx, normalize, post);
}

// ---- vertices -----------------------------------------------------------------------------------------

void __real_GX_ClearVtxDesc(void);
void __wrap_GX_ClearVtxDesc(void);
void __wrap_GX_ClearVtxDesc(void) {
    if (ON) {
        uint32_t none = GX_NONE;
        unsigned a;

        for (a = 0; a < 26u; a++) {
            wl_gx_ledger_set(WL_GX_LEDGER_VTXDESC + a, wl_gx_ledger_hash(&none, 1), GX_NONE, NULL, 0);
        }
    }
    __real_GX_ClearVtxDesc();
}

void __real_GX_SetVtxDesc(u8, u8);
void __wrap_GX_SetVtxDesc(u8, u8);
void __wrap_GX_SetVtxDesc(u8 attr, u8 type) {
    if (ON && attr < 26u) {
        uint32_t t = type;

        wl_gx_ledger_set(WL_GX_LEDGER_VTXDESC + attr, wl_gx_ledger_hash(&t, 1), type, NULL, 0);
    }
    __real_GX_SetVtxDesc(attr, type);
}

void __real_GX_SetVtxAttrFmt(u8, u32, u32, u32, u32);
void __wrap_GX_SetVtxAttrFmt(u8, u32, u32, u32, u32);
void __wrap_GX_SetVtxAttrFmt(u8 fmt, u32 attr, u32 comp, u32 type, u32 frac) {
    if (ON) {
        int slot = wl_gx_ledger_vat_slot(fmt, attr);
        uint32_t v[3] = {comp, type, frac};

        if (slot >= 0) {
            wl_gx_ledger_set((unsigned)slot, wl_gx_ledger_hash(v, 3), 0, NULL, 0);
        }
    }
    __real_GX_SetVtxAttrFmt(fmt, attr, comp, type, frac);
}

void __real_GX_SetArray(u32, void *, u8);
void __wrap_GX_SetArray(u32, void *, u8);
void __wrap_GX_SetArray(u32 attr, void *ptr, u8 stride) {
    if (ON && attr < 26u) {
        uint32_t v[2] = {(uint32_t)(uintptr_t)ptr, stride};

        wl_gx_ledger_set(WL_GX_LEDGER_ARRAY + attr, wl_gx_ledger_hash(v, 2), 0, NULL, 0);
    }
    __real_GX_SetArray(attr, ptr, stride);
}

void __real_GX_Begin(u8, u8, u16);
void __wrap_GX_Begin(u8, u8, u16);
void __wrap_GX_Begin(u8 primitive, u8 fmt, u16 count) {
    if (ON) {
        wl_gx_ledger_primitive(fmt);
    }
    __real_GX_Begin(primitive, fmt, count);
}

void __real_GX_BeginDispList(void *, u32);
void __wrap_GX_BeginDispList(void *, u32);
void __wrap_GX_BeginDispList(void *list, u32 size) {
    g_listing = true;
    __real_GX_BeginDispList(list, size);
}

u32 __real_GX_EndDispList(void);
u32 __wrap_GX_EndDispList(void);
u32 __wrap_GX_EndDispList(void) {
    g_listing = false;
    return __real_GX_EndDispList();
}

void __real_GX_CallDispList(void *, u32);
void __wrap_GX_CallDispList(void *, u32);
void __wrap_GX_CallDispList(void *list, u32 bytes) {
    if (ON) {
        wl_gx_ledger_forget(); // (what the list sets is not known here)
    }
    __real_GX_CallDispList(list, bytes);
}

// ---- the colour channels -------------------------------------------------------------------------------

void __real_GX_SetNumChans(u8);
void __wrap_GX_SetNumChans(u8);
void __wrap_GX_SetNumChans(u8 n) {
    if (ON) {
        uint32_t v = n;

        put(WL_GX_LEDGER_NUM_CHANS, &v, 1, n);
    }
    __real_GX_SetNumChans(n);
}

void __real_GX_SetChanCtrl(s32, u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetChanCtrl(s32, u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetChanCtrl(s32 chan, u8 enable, u8 amb, u8 mat, u8 lights, u8 diff, u8 attn) {
    if (ON) {
        uint32_t v[6] = {enable, amb, mat, lights, diff, attn}, h = wl_gx_ledger_hash(v, 6);
        uint32_t aux = (enable ? 1u : 0u) | (uint32_t)lights << 8;

        // (GX_COLOR0 0, COLOR1 1, ALPHA0 2, ALPHA1 3; COLOR0A0 4 and COLOR1A1 5 both halves)
        if (chan >= 0 && chan < 4) {
            wl_gx_ledger_set(WL_GX_LEDGER_CHAN_CTRL + (unsigned)chan, h, aux, NULL, 0);
        } else if (chan == GX_COLOR0A0 || chan == GX_COLOR1A1) {
            wl_gx_ledger_set(WL_GX_LEDGER_CHAN_CTRL + (unsigned)(chan - 4), h, aux, NULL, 0);
            wl_gx_ledger_set(WL_GX_LEDGER_CHAN_CTRL + (unsigned)(chan - 2), h, aux, NULL, 0);
        }
    }
    __real_GX_SetChanCtrl(chan, enable, amb, mat, lights, diff, attn);
}

static unsigned pair_of(s32 chan) {
    return (unsigned)(chan == GX_COLOR1 || chan == GX_ALPHA1 || chan == GX_COLOR1A1);
}

void __real_GX_SetChanAmbColor(s32, GXColor);
void __wrap_GX_SetChanAmbColor(s32, GXColor);
void __wrap_GX_SetChanAmbColor(s32 chan, GXColor c) {
    if (ON) {
        uint32_t v[2] = {(uint32_t)chan, colour_word(c)};

        wl_gx_ledger_set(WL_GX_LEDGER_AMB_COLOR + pair_of(chan), wl_gx_ledger_hash(v, 2), 0, NULL, 0);
    }
    __real_GX_SetChanAmbColor(chan, c);
}

void __real_GX_SetChanMatColor(s32, GXColor);
void __wrap_GX_SetChanMatColor(s32, GXColor);
void __wrap_GX_SetChanMatColor(s32 chan, GXColor c) {
    if (ON) {
        uint32_t v[2] = {(uint32_t)chan, colour_word(c)};

        wl_gx_ledger_set(WL_GX_LEDGER_MAT_COLOR + pair_of(chan), wl_gx_ledger_hash(v, 2), 0, NULL, 0);
    }
    __real_GX_SetChanMatColor(chan, c);
}

void __real_GX_LoadLightObj(const GXLightObj *, u8);
void __wrap_GX_LoadLightObj(const GXLightObj *, u8);
void __wrap_GX_LoadLightObj(const GXLightObj *lit, u8 id) {
    if (ON && id != 0) {
        put_bytes(WL_GX_LEDGER_LIGHT + (unsigned)__builtin_ctz(id), lit, sizeof *lit, 0);
    }
    __real_GX_LoadLightObj(lit, id);
}

// ---- the TEV -------------------------------------------------------------------------------------------

void __real_GX_SetNumTevStages(u8);
void __wrap_GX_SetNumTevStages(u8);
void __wrap_GX_SetNumTevStages(u8 n) {
    if (ON) {
        uint32_t v = n;

        put(WL_GX_LEDGER_NUM_TEV_STAGES, &v, 1, n);
    }
    __real_GX_SetNumTevStages(n);
}

void __real_GX_SetTevOrder(u8, u8, u32, u8);
void __wrap_GX_SetTevOrder(u8, u8, u32, u8);
void __wrap_GX_SetTevOrder(u8 stage, u8 coord, u32 map, u8 colour) {
    if (ON && stage < 16u) {
        uint32_t v[3] = {coord, map, colour};

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_ORDER + stage, wl_gx_ledger_hash(v, 3),
                         coord | (map & 0x1FFu) << 8 | (uint32_t)colour << 20, NULL, 0);
    }
    __real_GX_SetTevOrder(stage, coord, map, colour);
}

void __real_GX_SetTevSwapMode(u8, u8, u8);
void __wrap_GX_SetTevSwapMode(u8, u8, u8);
void __wrap_GX_SetTevSwapMode(u8 stage, u8 ras, u8 tex) {
    if (ON && stage < 16u) {
        uint32_t v[2] = {ras, tex};

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_SWAP + stage, wl_gx_ledger_hash(v, 2), ras | (uint32_t)tex << 8, NULL, 0);
    }
    __real_GX_SetTevSwapMode(stage, ras, tex);
}

void __real_GX_SetTevKColorSel(u8, u8);
void __wrap_GX_SetTevKColorSel(u8, u8);
void __wrap_GX_SetTevKColorSel(u8 stage, u8 sel) {
    if (ON && stage < 16u) {
        uint32_t v = sel;

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_KCSEL + stage, wl_gx_ledger_hash(&v, 1), sel, NULL, 0);
    }
    __real_GX_SetTevKColorSel(stage, sel);
}

void __real_GX_SetTevKAlphaSel(u8, u8);
void __wrap_GX_SetTevKAlphaSel(u8, u8);
void __wrap_GX_SetTevKAlphaSel(u8 stage, u8 sel) {
    if (ON && stage < 16u) {
        uint32_t v = sel;

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_KASEL + stage, wl_gx_ledger_hash(&v, 1), sel, NULL, 0);
    }
    __real_GX_SetTevKAlphaSel(stage, sel);
}

static void tev_in(unsigned family, u8 stage, u8 a, u8 b, u8 c, u8 d) {
    uint32_t v[4] = {a, b, c, d};

    if (stage < 16u) {
        wl_gx_ledger_set(family + stage, wl_gx_ledger_hash(v, 4),
                         a | (uint32_t)b << 8 | (uint32_t)c << 16 | (uint32_t)d << 24, NULL, 0);
    }
}

static void tev_op(unsigned family, u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 dest) {
    uint32_t v[5] = {op, bias, scale, clamp, dest};

    if (stage < 16u) {
        wl_gx_ledger_set(family + stage, wl_gx_ledger_hash(v, 5), dest, NULL, 0);
    }
}

void __real_GX_SetTevColorIn(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevColorIn(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevColorIn(u8 stage, u8 a, u8 b, u8 c, u8 d) {
    if (ON) {
        tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, a, b, c, d);
    }
    __real_GX_SetTevColorIn(stage, a, b, c, d);
}

void __real_GX_SetTevAlphaIn(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevAlphaIn(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevAlphaIn(u8 stage, u8 a, u8 b, u8 c, u8 d) {
    if (ON) {
        tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, a, b, c, d);
    }
    __real_GX_SetTevAlphaIn(stage, a, b, c, d);
}

void __real_GX_SetTevColorOp(u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetTevColorOp(u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetTevColorOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 dest) {
    if (ON) {
        tev_op(WL_GX_LEDGER_TEV_COLOR_OP, stage, op, bias, scale, clamp, dest);
    }
    __real_GX_SetTevColorOp(stage, op, bias, scale, clamp, dest);
}

void __real_GX_SetTevAlphaOp(u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetTevAlphaOp(u8, u8, u8, u8, u8, u8);
void __wrap_GX_SetTevAlphaOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 dest) {
    if (ON) {
        tev_op(WL_GX_LEDGER_TEV_ALPHA_OP, stage, op, bias, scale, clamp, dest);
    }
    __real_GX_SetTevAlphaOp(stage, op, bias, scale, clamp, dest);
}

// libogc's GX_SetTevOp: its inputs by mode (stage 0's default the rasterised colour, the others' PREV), then
// ADD, no bias, scale 1, clamped, into PREV; told as those four calls (its own calls are not wrapped)
void __real_GX_SetTevOp(u8, u8);
void __wrap_GX_SetTevOp(u8, u8);
void __wrap_GX_SetTevOp(u8 stage, u8 mode) {
    if (ON) {
        u8 dc = stage == GX_TEVSTAGE0 ? GX_CC_RASC : GX_CC_CPREV, da = stage == GX_TEVSTAGE0 ? GX_CA_RASA : GX_CA_APREV;

        switch (mode) {
        case GX_MODULATE:
            tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, GX_CC_ZERO, GX_CC_TEXC, dc, GX_CC_ZERO);
            tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, GX_CA_ZERO, GX_CA_TEXA, da, GX_CA_ZERO);
            break;
        case GX_DECAL:
            tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, dc, GX_CC_TEXC, GX_CC_TEXA, GX_CC_ZERO);
            tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, da);
            break;
        case GX_BLEND:
            tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, dc, GX_CC_ONE, GX_CC_TEXC, GX_CC_ZERO);
            tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, GX_CA_ZERO, GX_CA_TEXA, da, GX_CA_ZERO);
            break;
        case GX_REPLACE:
            tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
            tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
            break;
        default: // (GX_PASSCLR)
            tev_in(WL_GX_LEDGER_TEV_COLOR_IN, stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, dc);
            tev_in(WL_GX_LEDGER_TEV_ALPHA_IN, stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, da);
            break;
        }
        tev_op(WL_GX_LEDGER_TEV_COLOR_OP, stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
        tev_op(WL_GX_LEDGER_TEV_ALPHA_OP, stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    }
    __real_GX_SetTevOp(stage, mode);
}

void __real_GX_SetTevSwapModeTable(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevSwapModeTable(u8, u8, u8, u8, u8);
void __wrap_GX_SetTevSwapModeTable(u8 id, u8 r, u8 g, u8 b, u8 a) {
    if (ON && id < 4u) {
        uint32_t v[4] = {r, g, b, a};

        wl_gx_ledger_set(WL_GX_LEDGER_SWAP_TABLE + id, wl_gx_ledger_hash(v, 4), 0, NULL, 0);
    }
    __real_GX_SetTevSwapModeTable(id, r, g, b, a);
}

void __real_GX_SetTevKColor(u8, GXColor);
void __wrap_GX_SetTevKColor(u8, GXColor);
void __wrap_GX_SetTevKColor(u8 id, GXColor c) {
    if (ON && id < 4u) {
        uint32_t v = colour_word(c);

        wl_gx_ledger_set(WL_GX_LEDGER_KCOLOR + id, wl_gx_ledger_hash(&v, 1), 0, NULL, 0);
    }
    __real_GX_SetTevKColor(id, c);
}

void __real_GX_SetTevColor(u8, GXColor);
void __wrap_GX_SetTevColor(u8, GXColor);
void __wrap_GX_SetTevColor(u8 id, GXColor c) {
    if (ON && id < 4u) {
        uint32_t v = colour_word(c);

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_REG + id, wl_gx_ledger_hash(&v, 1), 0, NULL, 0);
    }
    __real_GX_SetTevColor(id, c);
}

void __real_GX_SetTevDirect(u8);
void __wrap_GX_SetTevDirect(u8);
void __wrap_GX_SetTevDirect(u8 stage) {
    if (ON && stage < 16u) {
        uint32_t v = 0;

        wl_gx_ledger_set(WL_GX_LEDGER_TEV_IND + stage, wl_gx_ledger_hash(&v, 1), 0, NULL, 0);
    }
    __real_GX_SetTevDirect(stage);
}

void __real_GX_SetNumIndStages(u8);
void __wrap_GX_SetNumIndStages(u8);
void __wrap_GX_SetNumIndStages(u8 n) {
    if (ON) {
        uint32_t v = n;

        put(WL_GX_LEDGER_NUM_IND_STAGES, &v, 1, n);
    }
    __real_GX_SetNumIndStages(n);
}

// ---- textures ------------------------------------------------------------------------------------------

void __real_GX_LoadTexObj(GXTexObj *, u8);
void __wrap_GX_LoadTexObj(GXTexObj *, u8);
void __wrap_GX_LoadTexObj(GXTexObj *obj, u8 map) {
    if (ON && map < 8u) {
        put_bytes(WL_GX_LEDGER_TEXMAP + map, obj, sizeof *obj, 0);
    }
    __real_GX_LoadTexObj(obj, map);
}

void __real_GX_LoadTexObjPreloaded(GXTexObj *, GXTexRegion *, u8);
void __wrap_GX_LoadTexObjPreloaded(GXTexObj *, GXTexRegion *, u8);
void __wrap_GX_LoadTexObjPreloaded(GXTexObj *obj, GXTexRegion *region, u8 map) {
    if (ON && map < 8u) {
        uint32_t w[12];

        memcpy(w, obj, 32);
        memcpy(w + 8, region, 16);
        wl_gx_ledger_set(WL_GX_LEDGER_TEXMAP + map, wl_gx_ledger_hash(w, 12), 0, NULL, 0);
    }
    __real_GX_LoadTexObjPreloaded(obj, region, map);
}

void __real_GX_LoadTlut(GXTlutObj *, u32);
void __wrap_GX_LoadTlut(GXTlutObj *, u32);
void __wrap_GX_LoadTlut(GXTlutObj *obj, u32 name) {
    if (ON && name < 20u) {
        put_bytes(WL_GX_LEDGER_TLUT + name, obj, sizeof *obj, 0);
    }
    __real_GX_LoadTlut(obj, name);
}

// ---- the pixel engine and the rasteriser ---------------------------------------------------------------

void __real_GX_SetScissor(u32, u32, u32, u32);
void __wrap_GX_SetScissor(u32, u32, u32, u32);
void __wrap_GX_SetScissor(u32 x, u32 y, u32 w, u32 h) {
    if (ON) {
        uint32_t v[4] = {x, y, w, h};

        put(WL_GX_LEDGER_SCISSOR, v, 4, 0);
    }
    __real_GX_SetScissor(x, y, w, h);
}

#define SINGLE(slot, ...)                                                                                          \
    do {                                                                                                           \
        uint32_t v_[] = {__VA_ARGS__};                                                                             \
        put(slot, v_, (unsigned)(sizeof v_ / sizeof v_[0]), v_[0]);                                                \
    } while (0)

void __real_GX_SetBlendMode(u8, u8, u8, u8);
void __wrap_GX_SetBlendMode(u8, u8, u8, u8);
void __wrap_GX_SetBlendMode(u8 type, u8 src, u8 dst, u8 op) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_BLEND, type, src, dst, op);
    }
    __real_GX_SetBlendMode(type, src, dst, op);
}

void __real_GX_SetZMode(u8, u8, u8);
void __wrap_GX_SetZMode(u8, u8, u8);
void __wrap_GX_SetZMode(u8 enable, u8 func, u8 update) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_ZMODE, enable, func, update);
    }
    __real_GX_SetZMode(enable, func, update);
}

void __real_GX_SetZCompLoc(u8);
void __wrap_GX_SetZCompLoc(u8);
void __wrap_GX_SetZCompLoc(u8 before) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_ZCOMPLOC, before);
    }
    __real_GX_SetZCompLoc(before);
}

void __real_GX_SetAlphaCompare(u8, u8, u8, u8, u8);
void __wrap_GX_SetAlphaCompare(u8, u8, u8, u8, u8);
void __wrap_GX_SetAlphaCompare(u8 comp0, u8 ref0, u8 aop, u8 comp1, u8 ref1) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_ALPHA_COMPARE, comp0, ref0, aop, (uint32_t)comp1 << 8 | ref1);
    }
    __real_GX_SetAlphaCompare(comp0, ref0, aop, comp1, ref1);
}

void __real_GX_SetColorUpdate(u8);
void __wrap_GX_SetColorUpdate(u8);
void __wrap_GX_SetColorUpdate(u8 on) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_COLOR_UPDATE, on);
    }
    __real_GX_SetColorUpdate(on);
}

void __real_GX_SetAlphaUpdate(u8);
void __wrap_GX_SetAlphaUpdate(u8);
void __wrap_GX_SetAlphaUpdate(u8 on) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_ALPHA_UPDATE, on);
    }
    __real_GX_SetAlphaUpdate(on);
}

void __real_GX_SetCullMode(u8);
void __wrap_GX_SetCullMode(u8);
void __wrap_GX_SetCullMode(u8 mode) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_CULL, mode);
    }
    __real_GX_SetCullMode(mode);
}

void __real_GX_SetDither(u8);
void __wrap_GX_SetDither(u8);
void __wrap_GX_SetDither(u8 on) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_DITHER, on);
    }
    __real_GX_SetDither(on);
}

void __real_GX_SetZTexture(u8, u8, u32);
void __wrap_GX_SetZTexture(u8, u8, u32);
void __wrap_GX_SetZTexture(u8 op, u8 fmt, u32 bias) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_ZTEXTURE, op, fmt, bias);
    }
    __real_GX_SetZTexture(op, fmt, bias);
}

void __real_GX_SetFog(u8, f32, f32, f32, f32, GXColor);
void __wrap_GX_SetFog(u8, f32, f32, f32, f32, GXColor);
void __wrap_GX_SetFog(u8 type, f32 start, f32 end, f32 n, f32 f, GXColor c) {
    if (ON) {
        uint32_t v[6] = {type, fbits(start), fbits(end), fbits(n), fbits(f), colour_word(c)};

        wl_gx_ledger_set(WL_GX_LEDGER_FOG, wl_gx_ledger_hash(v, 6), type, v, 4);
    }
    __real_GX_SetFog(type, start, end, n, f, c);
}

void __real_GX_SetPixelFmt(u8, u8);
void __wrap_GX_SetPixelFmt(u8, u8);
void __wrap_GX_SetPixelFmt(u8 pix, u8 z) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_PIXEL_FORMAT, pix, z);
    }
    __real_GX_SetPixelFmt(pix, z);
}

void __real_GX_SetFieldMode(u8, u8);
void __wrap_GX_SetFieldMode(u8, u8);
void __wrap_GX_SetFieldMode(u8 field, u8 half) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_FIELD_MODE, field, half);
    }
    __real_GX_SetFieldMode(field, half);
}

// ---- the copies ----------------------------------------------------------------------------------------

void __real_GX_SetCopyClear(GXColor, u32);
void __wrap_GX_SetCopyClear(GXColor, u32);
void __wrap_GX_SetCopyClear(GXColor c, u32 z) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_COPY_CLEAR, colour_word(c), z);
    }
    __real_GX_SetCopyClear(c, z);
}

void __real_GX_SetCopyFilter(u8, u8[12][2], u8, u8[7]);
void __wrap_GX_SetCopyFilter(u8, u8[12][2], u8, u8[7]);
void __wrap_GX_SetCopyFilter(u8 aa, u8 pattern[12][2], u8 vf, u8 filter[7]) {
    if (ON) {
        uint32_t v[11] = {aa, vf};

        if (pattern != NULL) {
            memcpy(&v[2], pattern, 24);
        }
        if (filter != NULL) {
            memcpy(&v[8], filter, 7);
        }
        wl_gx_ledger_set(WL_GX_LEDGER_COPY_FILTER, wl_gx_ledger_hash(v, 11), aa, v, 2);
    }
    __real_GX_SetCopyFilter(aa, pattern, vf, filter);
}

void __real_GX_SetTexCopySrc(u16, u16, u16, u16);
void __wrap_GX_SetTexCopySrc(u16, u16, u16, u16);
void __wrap_GX_SetTexCopySrc(u16 x, u16 y, u16 w, u16 h) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_TEX_COPY, x, y, w, h);
    }
    __real_GX_SetTexCopySrc(x, y, w, h);
}

void __real_GX_SetDispCopySrc(u16, u16, u16, u16);
void __wrap_GX_SetDispCopySrc(u16, u16, u16, u16);
void __wrap_GX_SetDispCopySrc(u16 x, u16 y, u16 w, u16 h) {
    if (ON) {
        SINGLE(WL_GX_LEDGER_DISP_COPY, x, y, w, h);
    }
    __real_GX_SetDispCopySrc(x, y, w, h);
}
