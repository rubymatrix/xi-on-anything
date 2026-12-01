// SPDX-License-Identifier: MIT
// The recording calls of gx_stub/ogc/gx.h. GX_SetTevOp follows libogc's: the first stage's default
// input is the rasterised colour, later stages' the previous stage. Every call is also written to a
// log of text lines (gx_stub_logf), for tests of the order of GX calls.
#include <ogc/gx.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

GxStub g_gx_stub;
GxStubLazy g_gx_stub_lazy;
char g_gx_stub_log[GX_STUB_LOG_LINES][GX_STUB_LOG_WIDTH];
unsigned g_gx_stub_log_count;

void gx_stub_logf(const char *fmt, ...) {
    if (g_gx_stub_log_count >= GX_STUB_LOG_LINES) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(g_gx_stub_log[g_gx_stub_log_count++], GX_STUB_LOG_WIDTH, fmt, ap);
    va_end(ap);
}

static void lazy_reset(void);

void gx_stub_reset(void) {
    memset(&g_gx_stub, 0, sizeof g_gx_stub);
    lazy_reset();
    g_gx_stub_log_count = 0;
    // GX_Init's swap tables: RGBA, RRRA, GGGA, BBBA
    for (u8 t = 0; t < 4; t++) {
        for (u8 i = 0; i < 4; i++) {
            g_gx_stub.swap[t][i] = i == 3 ? GX_CH_ALPHA : (t == 0 ? i : (u8)(t - 1));
        }
    }
}

// Memory the test names (gx_stub_name_memory) shows by its name in the log.
static struct {
    const void *address;
    const char *name;
} g_names[8];
static unsigned g_name_count;

void gx_stub_name_memory(const void *address, const char *name) {
    if (g_name_count < sizeof g_names / sizeof g_names[0]) {
        g_names[g_name_count].address = address;
        g_names[g_name_count].name = name;
        g_name_count++;
    }
}

void gx_stub_clear_names(void) {
    g_name_count = 0;
}

const char *gx_stub_name(const void *address) {
    for (unsigned i = 0; i < g_name_count; i++) {
        if (g_names[i].address == address) {
            return g_names[i].name;
        }
    }
    return "?";
}

// ---- libogc's lazy state (ogc/gx.h: gx.o's __GX_SetDirtyState and its setters, as disassembled) ------------------

#define LZ g_gx_stub_lazy

static void lazy_reset(void) {
    memset(&LZ, 0, sizeof LZ);
    // (GX_Init's: each copy's register number in its top byte, the maps' none)
    for (unsigned i = 0; i < 11u; i++) {
        LZ.ras_order[i] = (u32)(0x25u + i) << 24; // (0x28 at [3])
    }
    for (unsigned i = 0; i < 8u; i++) {
        LZ.su_s[i] = (u32)(0x30u + 2u * i) << 24;
        LZ.su_t[i] = (u32)(0x31u + 2u * i) << 24;
    }
    for (unsigned i = 0; i < 16u; i++) {
        LZ.tev_tex_map[i] = GX_TEXMAP_NULL;
    }
    LZ.pe_cntrl = 0x43000000u;
    LZ.bp_mask = 0xFFFFFFu;
    // (GX_Init's: GX_SetCurrentMtx(GX_PNMTX0), each coordinate GX_SetTexCoordGen(n, GX_TG_MTX2x4, GX_TG_TEXn, GX_IDENTITY),
    // the formats' byte dequantisation and vertex cache bits)
    LZ.mtx_idx_lo = (u32)GX_IDENTITY << 6 | (u32)GX_IDENTITY << 12 | (u32)GX_IDENTITY << 18 | (u32)GX_IDENTITY << 24;
    LZ.mtx_idx_hi = (u32)GX_IDENTITY | (u32)GX_IDENTITY << 6 | (u32)GX_IDENTITY << 12 | (u32)GX_IDENTITY << 18;
    for (unsigned i = 0; i < 8u; i++) {
        LZ.tex_gen[i] = (5u + i) << 7;
        LZ.tex_gen2[i] = GX_DTTIDENTITY - GX_DTTMTX0;
        LZ.vat[i][0] = 0x40000000u;
        LZ.vat[i][1] = 0x80000000u;
    }
}

volatile u32 *gx_stub_lazy_word(void) {
    return &LZ.dirty;
}

void gx_stub_cp(u32 reg, u32 value) {
    reg &= 0xFFu;
    LZ.cp[reg] = value;
    LZ.cp_known[reg >> 5] |= 1u << (reg & 31u);
}

void gx_stub_xf(u32 address, u32 value) {
    if (address >= 0x1000u && address < 0x1000u + GX_STUB_XF_REGS) {
        const u32 a = address - 0x1000u;

        LZ.xf[a] = value;
        LZ.xf_known[a >> 5] |= 1u << (a & 31u);
    }
}

void gx_stub_bp(u32 word) {
    const unsigned reg = word >> 24;
    const u32 value = word & 0xFFFFFFu;

    if (reg == 0xFEu) {
        LZ.bp_mask = value; // (the next write's mask)
        return;
    }
    LZ.bp[reg] = (LZ.bp[reg] & ~LZ.bp_mask) | (value & LZ.bp_mask);
    LZ.bp_known[reg >> 5] |= 1u << (reg & 31u);
    LZ.bp_mask = 0xFFFFFFu;
}

// __SetSURegs: coordinate `coord`'s scales from map `map`'s size and wrap (the repeat bit: wrap & 1)
static void lazy_su(u32 map, u32 coord) {
    const u32 wd = LZ.map_size[map] & 0x3FFu, ht = (LZ.map_size[map] >> 10) & 0x3FFu;
    const u32 ws = LZ.map_wrap[map] & 3u, wt = (LZ.map_wrap[map] >> 2) & 3u;

    LZ.su_s[coord] = (LZ.su_s[coord] & ~0x1FFFFu) | wd | (ws & 1u) << 16;
    LZ.su_t[coord] = (LZ.su_t[coord] & ~0x1FFFFu) | ht | (wt & 1u) << 16;
    gx_stub_bp(LZ.su_s[coord]);
    gx_stub_bp(LZ.su_t[coord]);
    LZ.scales_written++;
}

// __GX_SetDirtyState for the bits modelled (no indirect stages: genMode's bits 16-18 stay 0 here)
static void lazy_flush(void) {
    if (LZ.dirty == 0u) {
        return;
    }
    LZ.flushes++;
    if (LZ.dirty & 0x0001u) {
        const u32 stages = ((LZ.gen_mode >> 10) & 15u) + 1u;

        for (u32 i = 0; i < stages; i++) {
            const u32 reg = 3u + (i >> 1), map = LZ.tev_tex_map[i] & 0xFFu;
            const u32 coord = (i & 1u) ? (LZ.ras_order[reg] >> 15) & 7u : (LZ.ras_order[reg] >> 3) & 7u;

            if (map != 0xFFu && (LZ.tex_coord_enable & (1u << i)) != 0u) {
                lazy_su(map, coord);
            }
        }
    }
    if (LZ.dirty & 0x0004u) {
        gx_stub_bp(LZ.gen_mode);
    }
    if (LZ.dirty & 0x0008u) {
        // (__GX_SetVCD: the descriptor, then __GX_XfVtxSpecs' counts: colours, normals, coordinates)
        u32 colours = 0, coords = 0;

        gx_stub_cp(0x50, LZ.vcd_lo);
        gx_stub_cp(0x60, LZ.vcd_hi);
        colours += (LZ.vcd_lo & 0x6000u) != 0u;
        colours += (LZ.vcd_lo & 0x18000u) != 0u;
        for (u32 n = 0; n < 8u; n++) {
            coords += ((LZ.vcd_hi >> (2u * n)) & 3u) != 0u;
        }
        gx_stub_xf(0x1008, coords << 4 | (((LZ.vcd_lo >> 11) & 3u) != 0u ? 1u : 0u) << 2 | colours);
    }
    if (LZ.dirty & 0x0010u) {
        for (u32 f = 0; f < 8u; f++) {
            if (LZ.vat_raised & (1u << f)) {
                gx_stub_cp(0x70u + f, LZ.vat[f][0]);
                gx_stub_cp(0x80u + f, LZ.vat[f][1]);
                gx_stub_cp(0x90u + f, LZ.vat[f][2]);
            }
        }
        LZ.vat_raised = 0;
    }
    if (LZ.dirty & 0x0100F000u) {
        // (__GX_SetChanCntrl: the colour count from genMode's copy, then each control raised)
        if (LZ.dirty & 0x01000000u) {
            gx_stub_xf(0x1009, (LZ.gen_mode >> 4) & 7u);
        }
        for (u32 i = 0; i < 4u; i++) {
            if (LZ.dirty & (0x1000u << i)) {
                gx_stub_xf(0x100Eu + i, LZ.chan_ctrl[i]);
            }
        }
    }
    if (LZ.dirty & 0x02FF0000u) {
        // (__GX_SetTexCoordGen: the coordinate count from genMode's copy, then each generator raised)
        if (LZ.dirty & 0x02000000u) {
            gx_stub_xf(0x103F, LZ.gen_mode & 15u);
        }
        for (u32 n = 0; n < 8u; n++) {
            if (LZ.dirty & (0x00010000u << n)) {
                gx_stub_xf(0x1040u + n, LZ.tex_gen[n]);
                gx_stub_xf(0x1050u + n, LZ.tex_gen2[n]);
            }
        }
    }
    if (LZ.dirty & 0x04000000u) {
        // (__GX_SetMatrixIndex(0) and (5): both registers whole, from the copies)
        gx_stub_cp(0x30, LZ.mtx_idx_lo);
        gx_stub_xf(0x1018, LZ.mtx_idx_lo);
        gx_stub_cp(0x40, LZ.mtx_idx_hi);
        gx_stub_xf(0x1019, LZ.mtx_idx_hi);
    }
    LZ.dirty = 0;
}

void GX_Flush(void) {
    lazy_flush();
}

// (libogc's: the lazy state flushed, then 0x40, the list's address and size; GX reads the list, whose BP writes land in
// the registers and in no copy)
static void list_apply(const void *list, u32 bytes);

void GX_CallDispList(void *list, u32 bytes) {
    lazy_flush();
    list_apply(list, bytes);
}

// (xi packet runtime, slice 2) a list's CALL written to the pipe by hand (wl/platform/wii/gx_pkt_wii.c): no lazy flush
void gx_stub_call_raw(const void *list, u32 bytes) {
    list_apply(list, bytes);
}

static void list_apply(const void *list, u32 bytes) {
    const u8 *b = (const u8 *)list;
    u32 at = 0;

    LZ.lists_called++;
    while (at < bytes) {
        const u8 op = b[at];

        if (op == 0x00u) {
            at++;
        } else if (op == 0x61u && bytes - at >= 5u) {
            gx_stub_bp((u32)b[at + 1] << 24 | (u32)b[at + 2] << 16 | (u32)b[at + 3] << 8 | b[at + 4]);
            at += 5u;
        } else if (op == 0x08u && bytes - at >= 6u) {
            gx_stub_cp(b[at + 1], (u32)b[at + 2] << 24 | (u32)b[at + 3] << 16 | (u32)b[at + 4] << 8 | b[at + 5]);
            at += 6u;
        } else if (op == 0x10u && bytes - at >= 5u) {
            const u32 n = ((((u32)b[at + 1] << 8 | b[at + 2]) & 15u) + 1u), address = (u32)b[at + 3] << 8 | b[at + 4];

            for (u32 i = 0; i < n && bytes - at >= 9u + 4u * i; i++) {
                const u8 *v = b + at + 5u + 4u * i;

                gx_stub_xf(address + i, (u32)v[0] << 24 | (u32)v[1] << 16 | (u32)v[2] << 8 | v[3]);
            }
            at += 5u + 4u * n;
        } else {
            break; // (a primitive: the vertex list's, nothing modelled)
        }
    }
}

void GX_SetNumTevStages(u8 num) {
    LZ.gen_mode = (LZ.gen_mode & ~0x3C00u) | (u32)((num - 1u) & 15u) << 10;
    LZ.dirty |= 0x0004u;
    g_gx_stub.num_stages = num; g_gx_stub.calls++; gx_stub_logf("GX_SetNumTevStages %u", num);
}
void GX_SetNumChans(u8 num) {
    LZ.gen_mode = (LZ.gen_mode & ~0x70u) | (u32)(num & 7u) << 4;
    LZ.dirty |= 0x01000004u;
    g_gx_stub.num_chans = num; g_gx_stub.calls++; gx_stub_logf("GX_SetNumChans %u", num);
}
void GX_SetChanCtrl(s32 channel, u8 enable, u8 ambsrc, u8 matsrc, u8 litmask, u8 diff_fn, u8 attn_fn) {
    // (the control's word as a model: its arguments packed; GX_COLOR0A0 sets colour 0's and alpha 0's)
    const u32 word = (u32)matsrc | (u32)enable << 1 | (u32)ambsrc << 6 | (u32)(litmask & 15u) << 2 |
                     (u32)diff_fn << 7 | (u32)(attn_fn & 3u) << 9 | (u32)(litmask >> 4) << 11;
    const u32 bits = channel == GX_COLOR0A0 ? 0x5000u : channel == GX_COLOR1A1 ? 0xA000u : 0x1000u << (channel & 3);

    for (u32 i = 0; i < 4u; i++) {
        if (bits & (0x1000u << i)) {
            LZ.chan_ctrl[i] = word;
        }
    }
    LZ.dirty |= bits;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetChanCtrl %d %u %u %u %u %u %u", (int)channel, enable, ambsrc, matsrc, litmask, diff_fn, attn_fn);
}
void GX_SetChanAmbColor(s32 channel, GXColor color) {
    (void)color;
    LZ.dirty |= channel == GX_COLOR1A1 || channel == 1 || channel == 3 ? 0x0200u : 0x0100u;
}
void GX_SetChanMatColor(s32 channel, GXColor color) {
    (void)color;
    LZ.dirty |= channel == GX_COLOR1A1 || channel == 1 || channel == 3 ? 0x0800u : 0x0400u;
}
void GX_SetNumTexGens(u32 num) {
    LZ.gen_mode = (LZ.gen_mode & ~0xFu) | (num & 15u);
    LZ.dirty |= 0x02000004u;
    g_gx_stub.num_texgens = (u8)num; g_gx_stub.calls++; gx_stub_logf("GX_SetNumTexGens %u", (unsigned)num);
}
// (libogc's: the stage's half of its pair's copy set, the pair written at once, the scales owed)
void GX_SetTevOrder(u8 stage, u8 texcoord, u32 texmap, u8 color) {
    static const u8 colid[9] = {0, 1, 0, 1, 0, 1, 7, 5, 6}; // (_gxtevcolid)
    const u32 reg = 3u + ((stage >> 1) & 7u);
    u32 texm = texmap & ~0x100u, texc, col = color != GX_COLORNULL && color < 9u ? colid[color] : 7u /* GX_ALPHA_BUMP */;
    const u32 on = texmap == GX_TEXMAP_NULL || (texmap & 0x100u) ? 0u : 1u;

    LZ.tev_tex_map[stage & 15u] = texmap;
    texm = texm >= GX_MAX_TEXMAP ? 0u : texm;
    if (texcoord >= 8u) {
        texc = 0;
        LZ.tex_coord_enable &= ~(1u << stage);
    } else {
        texc = texcoord;
        LZ.tex_coord_enable |= 1u << stage;
    }
    if (stage & 1u) {
        LZ.ras_order[reg] = (LZ.ras_order[reg] & ~0x7F000u) | texm << 12 | texc << 15;
        LZ.ras_order[reg] = (LZ.ras_order[reg] & ~0x3C0000u) | col << 19 | on << 18;
    } else {
        LZ.ras_order[reg] = (LZ.ras_order[reg] & ~0x7Fu) | texm | texc << 3;
        LZ.ras_order[reg] = (LZ.ras_order[reg] & ~0x3C0u) | col << 7 | on << 6;
    }
    gx_stub_bp(LZ.ras_order[reg]);
    LZ.dirty |= 0x0001u;

    GxStubStage *s = &g_gx_stub.stage[stage];
    s->texcoord = texcoord;
    s->texmap = texmap;
    s->color = color;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevOrder %u %u %u %u", stage, texcoord, (unsigned)texmap, color);
}
void GX_SetTevSwapMode(u8 stage, u8 ras_sel, u8 tex_sel) {
    g_gx_stub.stage[stage].ras_swap = ras_sel;
    g_gx_stub.stage[stage].tex_swap = tex_sel;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevSwapMode %u %u %u", stage, ras_sel, tex_sel);
}
void GX_SetTevSwapModeTable(u8 id, u8 r, u8 g, u8 b, u8 a) {
    g_gx_stub.swap[id][0] = r;
    g_gx_stub.swap[id][1] = g;
    g_gx_stub.swap[id][2] = b;
    g_gx_stub.swap[id][3] = a;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevSwapModeTable %u %u %u %u %u", id, r, g, b, a);
}
void GX_SetTevKColor(u8 id, GXColor c) { g_gx_stub.kcolor[id] = c; g_gx_stub.calls++; gx_stub_logf("GX_SetTevKColor %u %u %u %u %u", id, c.r, c.g, c.b, c.a); }
void GX_SetTevColor(u8 id, GXColor c) { g_gx_stub.reg[id] = c; g_gx_stub.calls++; gx_stub_logf("GX_SetTevColor %u %u %u %u %u", id, c.r, c.g, c.b, c.a); }
void GX_SetTevKColorSel(u8 stage, u8 sel) { g_gx_stub.stage[stage].kcsel = sel; g_gx_stub.calls++; gx_stub_logf("GX_SetTevKColorSel %u %u", stage, sel); }
void GX_SetTevKAlphaSel(u8 stage, u8 sel) { g_gx_stub.stage[stage].kasel = sel; g_gx_stub.calls++; gx_stub_logf("GX_SetTevKAlphaSel %u %u", stage, sel); }
void GX_SetTevColorIn(u8 stage, u8 a, u8 b, u8 c, u8 d) {
    u8 *in = g_gx_stub.stage[stage].cin;
    in[0] = a; in[1] = b; in[2] = c; in[3] = d;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevColorIn %u %u %u %u %u", stage, a, b, c, d);
}
void GX_SetTevAlphaIn(u8 stage, u8 a, u8 b, u8 c, u8 d) {
    u8 *in = g_gx_stub.stage[stage].ain;
    in[0] = a; in[1] = b; in[2] = c; in[3] = d;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevAlphaIn %u %u %u %u %u", stage, a, b, c, d);
}
void GX_SetTevColorOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 reg) {
    GxStubStage *s = &g_gx_stub.stage[stage];
    s->cop = op; s->cbias = bias; s->cscale = scale; s->cclamp = clamp; s->creg = reg;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevColorOp %u %u %u %u %u %u", stage, op, bias, scale, clamp, reg);
}
void GX_SetTevAlphaOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 reg) {
    GxStubStage *s = &g_gx_stub.stage[stage];
    s->aop = op; s->abias = bias; s->ascale = scale; s->aclamp = clamp; s->areg = reg;
    g_gx_stub.calls++;
    gx_stub_logf("GX_SetTevAlphaOp %u %u %u %u %u %u", stage, op, bias, scale, clamp, reg);
}
void GX_SetTevOp(u8 stage, u8 mode) {
    u8 dc = stage == GX_TEVSTAGE0 ? GX_CC_RASC : GX_CC_CPREV;
    u8 da = stage == GX_TEVSTAGE0 ? GX_CA_RASA : GX_CA_APREV;
    switch (mode) {
    case GX_MODULATE:
        GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_TEXC, dc, GX_CC_ZERO);
        GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_TEXA, da, GX_CA_ZERO);
        break;
    case GX_REPLACE:
        GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_TEXC);
        GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_TEXA);
        break;
    default: // GX_PASSCLR
        GX_SetTevColorIn(stage, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, dc);
        GX_SetTevAlphaIn(stage, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, da);
        break;
    }
    GX_SetTevColorOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    GX_SetTevAlphaOp(stage, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
}

// ---- the rest of what the render targets call (log only) ---------------------------------------------

void GX_SetTexCopySrc(u16 left, u16 top, u16 w, u16 h) { gx_stub_logf("GX_SetTexCopySrc %u %u %u %u", left, top, w, h); }
void GX_SetTexCopyDst(u16 w, u16 h, u32 format, u8 mipmap) { gx_stub_logf("GX_SetTexCopyDst %u %u %#x %u", w, h, (unsigned)format, mipmap); }
void GX_CopyTex(void *dest, u8 clear) { gx_stub_logf("GX_CopyTex %s %u", gx_stub_name(dest), clear); }
void GX_PixModeSync(void) {
    gx_stub_bp(LZ.pe_cntrl); // (libogc's: its PE control copy written)
    gx_stub_logf("GX_PixModeSync");
}
void GX_DrawDone(void) { gx_stub_logf("GX_DrawDone"); }
void GX_TexModeSync(void) { gx_stub_logf("GX_TexModeSync"); }
void GX_SetCopyClear(GXColor color, u32 zvalue) {
    gx_stub_logf("GX_SetCopyClear %u %u %u %u 0x%X", color.r, color.g, color.b, color.a, (unsigned)zvalue);
}
void GX_InvalidateTexAll(void) { gx_stub_logf("GX_InvalidateTexAll"); }
void GX_SetScissor(u32 x, u32 y, u32 w, u32 h) { gx_stub_logf("GX_SetScissor %u %u %u %u", (unsigned)x, (unsigned)y, (unsigned)w, (unsigned)h); }
void GX_LoadProjectionMtx(Mtx44 m, u8 type) {
    gx_stub_logf("GX_LoadProjectionMtx %s %g %g %g %g %g %g %g", type == GX_ORTHOGRAPHIC ? "ortho" : "persp",
                 (double)m[0][0], (double)m[0][3], (double)m[1][1], (double)m[1][3], (double)m[2][2], (double)m[2][3],
                 (double)m[3][3]);
}
void GX_SetViewport(f32 x, f32 y, f32 w, f32 h, f32 near, f32 far) {
    gx_stub_logf("GX_SetViewport %g %g %g %g %g %g", (double)x, (double)y, (double)w, (double)h, (double)near, (double)far);
}
void GX_SetBlendMode(u8 type, u8 src, u8 dst, u8 op) { gx_stub_logf("GX_SetBlendMode %u %u %u %u", type, src, dst, op); }
void GX_SetAlphaCompare(u8 comp0, u8 ref0, u8 aop, u8 comp1, u8 ref1) {
    gx_stub_logf("GX_SetAlphaCompare %u %u %u %u %u", comp0, ref0, aop, comp1, ref1);
}
// (libogc's: genMode's copy, bit 0x0004; GX_CULL_FRONT is the hardware's 2, GX_CULL_BACK its 1)
void GX_SetCullMode(u8 mode) {
    static const u8 cm2hw[4] = {0, 2, 1, 3};

    LZ.gen_mode = (LZ.gen_mode & ~0xC000u) | (u32)cm2hw[mode & 3u] << 14;
    LZ.dirty |= 0x0004u;
    gx_stub_logf("GX_SetCullMode %u", mode);
}
void GX_SetNumIndStages(u8 num) { gx_stub_logf("GX_SetNumIndStages %u", num); }
void GX_SetTevDirect(u8 stage) { gx_stub_logf("GX_SetTevDirect %u", stage); }
void GX_SetZTexture(u8 op, u8 format, u32 bias) { gx_stub_logf("GX_SetZTexture %u %#x %u", op, format, (unsigned)bias); }
void GX_SetZCompLoc(u8 before_tex) {
    LZ.pe_cntrl = (LZ.pe_cntrl & ~0x40u) | (u32)(before_tex & 1u) << 6;
    gx_stub_bp(LZ.pe_cntrl);
    gx_stub_logf("GX_SetZCompLoc %u", before_tex);
}
void GX_SetDither(u8 dither) { gx_stub_logf("GX_SetDither %u", dither); }
void GX_SetFog(u8 type, f32 startz, f32 endz, f32 nearz, f32 farz, GXColor col) {
    gx_stub_logf("GX_SetFog %u %g %g %g %g %02x%02x%02x%02x", type, (double)startz, (double)endz, (double)nearz, (double)farz,
                 col.r, col.g, col.b, col.a);
}
void guMtxIdentity(Mtx m) {
    memset(m, 0, sizeof(Mtx));
    m[0][0] = m[1][1] = m[2][2] = 1.0f;
}
void GX_LoadPosMtxImm(Mtx m, u32 id) {
    bool identity = m[0][0] == 1.0f && m[1][1] == 1.0f && m[2][2] == 1.0f && m[0][1] == 0.0f && m[0][3] == 0.0f;
    gx_stub_logf("GX_LoadPosMtxImm %s %u", identity ? "identity" : "other", (unsigned)id);
}
void GX_SetCurrentMtx(u32 id) {
    LZ.mtx_idx_lo = (LZ.mtx_idx_lo & ~0x3Fu) | (id & 0x3Fu);
    LZ.dirty |= 0x04000000u;
    gx_stub_logf("GX_SetCurrentMtx %u", (unsigned)id);
}
void GX_ClearVtxDesc(void) {
    memset(g_gx_stub.desc, 0, sizeof g_gx_stub.desc);
    LZ.vcd_lo = LZ.vcd_hi = 0;
    LZ.dirty |= 0x0008u;
    gx_stub_logf("GX_ClearVtxDesc");
}
// (libogc's copies: the matrix indices' bits 0-8, the position 9-10, the normal 11-12, the colours 13-16 low; the
// coordinates two bits each high)
void GX_SetVtxDesc(u8 attr, u8 type) {
    if (attr <= GX_VA_TEX7) {
        g_gx_stub.desc[attr] = type;
    }
    if (attr <= GX_VA_TEX7MTXIDX) {
        LZ.vcd_lo = (LZ.vcd_lo & ~(1u << attr)) | (u32)(type & 1u) << attr;
    } else if (attr >= GX_VA_POS && attr <= GX_VA_CLR1) {
        const u32 at = 9u + 2u * (u32)(attr - GX_VA_POS);

        LZ.vcd_lo = (LZ.vcd_lo & ~(3u << at)) | (u32)(type & 3u) << at;
    } else if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) {
        const u32 at = 2u * (u32)(attr - GX_VA_TEX0);

        LZ.vcd_hi = (LZ.vcd_hi & ~(3u << at)) | (u32)(type & 3u) << at;
    }
    LZ.dirty |= 0x0008u;
    gx_stub_logf("GX_SetVtxDesc %u %u", attr, type);
}
// (as libogc lists it: every attribute up to GX_VA_TEX7 with its input, then the end)
void GX_GetVtxDescv(GXVtxDesc *attr_list) {
    unsigned attribute;

    for (attribute = 0; attribute <= GX_VA_TEX7; attribute++) {
        attr_list[attribute].attr = (u8)attribute;
        attr_list[attribute].type = g_gx_stub.desc[attribute];
    }
    attr_list[attribute].attr = GX_VA_NULL;
    attr_list[attribute].type = 0;
}
void GX_Color1u32(u32 clr) {
    g_gx_stub.fifo_bytes += 4;
    gx_stub_logf("GX_Color1u32 %#x", (unsigned)clr);
}
void GX_Position1x8(u8 index) {
    g_gx_stub.fifo_bytes += 1;
    gx_stub_logf("GX_Position1x8 %u", index);
}
// (libogc's copies: VAT A's position (bits 0-8), normal (9-12), colours (13-16, 17-20) and coordinate 0 (21-29); B's
// coordinates 1-3 (nine bits each) and 4's count and size (27-30); C's coordinate 4's shift (0-4) and 5-7 (nine each))
void GX_SetVtxAttrFmt(u8 fmt, u32 attr, u32 comp_type, u32 comp_size, u32 frac) {
    static const u8 tex_at[8][2] = {{0, 21}, {1, 0}, {1, 9}, {1, 18}, {1, 27}, {2, 5}, {2, 14}, {2, 23}};
    u32 *v = LZ.vat[fmt & 7u];
    const u32 field = (comp_type & 1u) | (comp_size & 7u) << 1 | (frac & 31u) << 4;

    if (attr == GX_VA_POS) {
        v[0] = (v[0] & ~0x1FFu) | field;
    } else if (attr == GX_VA_NRM) {
        v[0] = (v[0] & ~0x1E00u) | (field & 15u) << 9;
    } else if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
        const u32 at = attr == GX_VA_CLR0 ? 13u : 17u;

        v[0] = (v[0] & ~(15u << at)) | (field & 15u) << at;
    } else if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) {
        const u32 n = attr - GX_VA_TEX0, w = tex_at[n][0], at = tex_at[n][1];

        if (n == 4u) {
            v[1] = (v[1] & ~(15u << 27)) | (field & 15u) << 27;
            v[2] = (v[2] & ~31u) | (field >> 4);
        } else {
            v[w] = (v[w] & ~(0x1FFu << at)) | field << at;
        }
    }
    LZ.vat_raised |= 1u << (fmt & 7u);
    LZ.dirty |= 0x0010u;
    gx_stub_logf("GX_SetVtxAttrFmt %u %u %u %u %u", fmt, (unsigned)attr, (unsigned)comp_type, (unsigned)comp_size,
                 (unsigned)frac);
}
// (libogc's GX_SetTexCoordGen2: the generator's copies, the coordinate's matrix in the matrix indices' copy; its generator's
// bit and the matrix indices' raised)
static void tex_coord_gen(u16 coord, u32 type, u32 src, u32 mtx, u32 normalize, u32 postmtx) {
    static const u8 at[8] = {6, 12, 18, 24, 0, 6, 12, 18};
    const u32 n = coord & 7u, row = src == GX_TG_POS ? 0u : src >= GX_TG_TEX0 && src < GX_TG_TEX0 + 8u ? 5u + (src - GX_TG_TEX0) : 1u;

    if (coord >= 8u) {
        return;
    }
    LZ.tex_gen[n] = (type == GX_TG_MTX3x4 ? 2u : 0u) | (src == GX_TG_POS ? 1u : 0u) << 2 | row << 7;
    LZ.tex_gen2[n] = (normalize & 1u) << 8 | ((postmtx - GX_DTTMTX0) & 0x3Fu);
    if (n < 4u) {
        LZ.mtx_idx_lo = (LZ.mtx_idx_lo & ~(0x3Fu << at[n])) | (mtx & 0x3Fu) << at[n];
    } else {
        LZ.mtx_idx_hi = (LZ.mtx_idx_hi & ~(0x3Fu << at[n])) | (mtx & 0x3Fu) << at[n];
    }
    LZ.dirty |= 0x04000000u | 0x00010000u << n;
}
void GX_SetTexCoordGen(u16 coord, u32 type, u32 src, u32 mtx) {
    tex_coord_gen(coord, type, src, mtx, GX_FALSE, GX_DTTIDENTITY);
    gx_stub_logf("GX_SetTexCoordGen %u %u %u %u", coord, (unsigned)type, (unsigned)src, (unsigned)mtx);
}
void GX_SetTexCoordGen2(u16 coord, u32 type, u32 src, u32 mtx, u32 normalize, u32 postmtx) {
    tex_coord_gen(coord, type, src, mtx, normalize, postmtx);
    gx_stub_logf("GX_SetTexCoordGen2 %u %u %u %u %u %u", coord, (unsigned)type, (unsigned)src, (unsigned)mtx,
                 (unsigned)normalize, (unsigned)postmtx);
}
void GX_Begin(u8 prim, u8 fmt, u16 count) {
    lazy_flush(); // (libogc's GX_Begin: the lazy state first)
    gx_stub_logf("GX_Begin %#x %u %u", prim, fmt, count);
}
void GX_Position3f32(f32 x, f32 y, f32 z) { gx_stub_logf("GX_Position3f32 %g %g %g", (double)x, (double)y, (double)z); }
void GX_TexCoord2f32(f32 s, f32 t) { gx_stub_logf("GX_TexCoord2f32 %g %g", (double)s, (double)t); }
void GX_End(void) { gx_stub_logf("GX_End"); }
void GX_InitTexObj(GXTexObj *obj, void *image, u16 w, u16 h, u8 format, u8 wrap_s, u8 wrap_t, u8 mipmap) {
    obj->image = image;
    obj->w = w, obj->h = h, obj->format = format, obj->wrap_s = wrap_s, obj->wrap_t = wrap_t;
    gx_stub_logf("GX_InitTexObj %s %u %u %#x %u %u %u", gx_stub_name(image), w, h, format, wrap_s, wrap_t, mipmap);
}
void GX_InitTexObjFilterMode(GXTexObj *obj, u8 min, u8 mag) {
    (void)obj;
    gx_stub_logf("GX_InitTexObjFilterMode %u %u", min, mag);
}
void *GX_GetTexObjData(const GXTexObj *obj) {
    return (void *)(uintptr_t)(((uint32_t)(uintptr_t)obj->image & 0x3FFFFFFFu) >> 5 << 5);
}
// (libogc's GX_LoadTexObjPreloaded: the map's registers written, its size and wrap kept for the scales, which are owed)
void GX_LoadTexObj(GXTexObj *obj, u8 map) {
    const u32 at = (u32)(map & 3u) + (map >= 4u ? 0x20u : 0u);

    if (map < 8u) {
        LZ.map_size[map] = (u32)((obj->w - 1u) & 0x3FFu) | (u32)((obj->h - 1u) & 0x3FFu) << 10 | (u32)(obj->format & 15u) << 20;
        LZ.map_wrap[map] = (u32)(obj->wrap_s & 3u) | (u32)(obj->wrap_t & 3u) << 2;
        gx_stub_bp((0x80u + at) << 24 | LZ.map_wrap[map]);
        gx_stub_bp((0x88u + at) << 24 | LZ.map_size[map]);
        LZ.dirty |= 0x0001u;
    }
    gx_stub_logf("GX_LoadTexObj %s %u", gx_stub_name(obj->image), map);
}
void GX_SetColorUpdate(u8 enable) { gx_stub_logf("GX_SetColorUpdate %u", enable); }
void GX_SetAlphaUpdate(u8 enable) { gx_stub_logf("GX_SetAlphaUpdate %u", enable); }
void GX_SetZMode(u8 enable, u8 func, u8 update) { gx_stub_logf("GX_SetZMode %u %u %u", enable, func, update); }
