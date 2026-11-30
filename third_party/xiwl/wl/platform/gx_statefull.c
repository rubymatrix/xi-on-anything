// SPDX-License-Identifier: MIT
// The switch gxstatefull's register set, defaults and bytes (gx_statefull.h). Register layouts as
// gx_record.c and gx_replay.c read them (libogc's gx.c the encoder, Dolphin's BPMemory the names).
#include "wl/platform/gx_statefull.h"

#include <stdio.h>
#include <string.h>

#include "wl/base/endian.h"

// ---- which registers
// -----------------------------------------------------------------------------------------------

bool wl_gx_statefull_bp_state(unsigned reg) {
    if (reg >= 0x100u) {
        return false;
    }
    if (reg >= 0x80u) {
        // the maps: 0x80-0x9B and 0xA0-0xBB (modes, images, TLUT; 0x9C-0x9F and 0xBC-0xBF are no
        // map's), the TEV's stages 0xC0-0xDF, its colour registers 0xE0-0xE7 (sent apart), fog,
        // alpha compare, Z texture and the konst selections 0xE8-0xFD; 0xFE the mask and 0xFF
        // nothing
        return (reg <= 0x9Bu) || (reg >= 0xA0u && reg <= 0xBBu) || (reg >= 0xC0u && reg <= 0xFDu);
    }
    switch (reg) {
    case 0x00: // GEN_MODE
    case 0x01: // the display copy's filter coefficients (GXSetCopyFilter)
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x0F: // the indirect maps' mask (written as the texture state's flush)
    case 0x20: // the scissor
    case 0x21:
    case 0x22: // line and point widths
    case 0x25: // the indirect coordinates' scales
    case 0x26:
    case 0x27: // the indirect order
    case 0x40: // Z mode, blend, constant alpha, the pixel format and Z compare's place, the field
               // mask
    case 0x41:
    case 0x42:
    case 0x43:
    case 0x44:
    case 0x49: // the EFB copy's source, size and destination
    case 0x4A:
    case 0x4B:
    case 0x4D: // its stride, vertical scale, clear colour and Z
    case 0x4E:
    case 0x4F:
    case 0x50:
    case 0x51:
    case 0x53: // its vertical filter
    case 0x54:
    case 0x58: // (libogc's GX_Init writes 0x0F: the SDK's revision bits)
    case 0x59: // the scissor's offset
    case 0x68: // the field mode
        return true;
    default:
        // the indirect matrices 0x06-0x0E, the TEV's indirect stages 0x10-0x1F, the TEV order
        // 0x28-0x2F, the coordinates' scales 0x30-0x3F
        return (reg >= 0x06u && reg <= 0x0Eu) || (reg >= 0x10u && reg <= 0x1Fu) ||
               (reg >= 0x28u && reg <= 0x3Fu);
    }
}

bool wl_gx_statefull_cp_state(unsigned reg) {
    // the matrix indices, the vertex descriptor, the eight formats' VAT words, the arrays' bases
    // and strides
    return reg == 0x30u || reg == 0x40u || reg == 0x50u || reg == 0x60u ||
           (reg >= 0x70u && reg <= 0x77u) || (reg >= 0x80u && reg <= 0x87u) ||
           (reg >= 0x90u && reg <= 0x97u) || (reg >= 0xA0u && reg <= 0xBFu);
}

bool wl_gx_statefull_xf_state(unsigned a) {
    // memory: position/texture matrices, normal matrices, post-transform matrices, lights
    if (a < 0x100u || (a >= 0x400u && a < 0x460u) || (a >= 0x500u && a < 0x600u) ||
        (a >= 0x600u && a < 0x680u)) {
        return true;
    }
    // registers: clip disable; the vertex's inputs, colours, ambient and material colours, the
    // channels' controls, the dual texture transform; the matrix indices, viewport, projection; the
    // texgens; the post-transform texgens
    return a == 0x1005u || (a >= 0x1008u && a <= 0x1012u) || (a >= 0x1018u && a <= 0x1026u) ||
           (a >= 0x103Fu && a <= 0x1047u) || (a >= 0x1050u && a <= 0x1057u);
}

// ---- the defaults of the registers GXInit does not set
// ---------------------------------------------------------------
//
// Every register GXInit's documented state sets (GX.pdf Appendix B, Code B-1 "GXInit Defaults",
// p.163-166; the man page GXInit "GXInit State Settings") is written by libogc's GX_Init from its
// first commands on, and the SDK's maps, arrays and vertex formats (which libogc's does not set) by
// gx_wii.c's sdk_init_state: the shadow, which starts at GX_Init's first command, has them all.
// GX.pdf has no table of the hardware's reset values, so a register outside that state has a
// default here only where GX.pdf documents the state the register encodes and the encoding of its
// neutral value follows from the documented call; the rest are left as the boot left them (and
// logged).
//
// GXSetTevOp (GX.pdf 9.4 p.92): GX_REPLACE for stage 0 in Appendix B; GX_PASSCLR passes the
// previous stage's colour on (GX_CC_CPREV / GX_CA_APREV after stage 0): inputs a, b, c zero, d the
// previous, add, no bias, scale 1, clamped, into PREV (libogc's GX_SetTevOp and
// GX_SetTevColorIn/AlphaIn encode it so).
#define TEV_CLAMP (1u << 19)
#define TEV_COLOR_PASS (0xFu << 12 | 0xFu << 8 | 0xFu << 4 | 0x0u | TEV_CLAMP)    // d = GX_CC_CPREV
#define TEV_COLOR_REPLACE (0xFu << 12 | 0xFu << 8 | 0xFu << 4 | 0x8u | TEV_CLAMP) // d = GX_CC_TEXC
#define TEV_ALPHA_PASS                                                                             \
    (0x7u << 13 | 0x7u << 10 | 0x7u << 7 | 0x0u << 4 | TEV_CLAMP) // d = GX_CA_APREV
#define TEV_ALPHA_REPLACE                                                                          \
    (0x7u << 13 | 0x7u << 10 | 0x7u << 7 | 0x4u << 4 | TEV_CLAMP) // d = GX_CA_TEXA

bool wl_gx_statefull_bp_default(unsigned reg, uint32_t *value) {
    uint32_t v;

    if (reg >= 0x06u && reg <= 0x0Eu) {
        // The indirect matrices: GXSetIndTexMtx (GX.pdf 10.3, Code 10-3 p.112) with a zero matrix
        // at scale 2^0; no matrix is set by Appendix B, whose GXSetNumIndStages(0) and
        // GXSetTevDirect on every stage read none. The scale exponent + 17 is split over the three
        // words' bits 22-23 (libogc's GX_SetIndTexMatrix): 17 = 01 00 01.
        v = ((reg - 0x06u) % 3u) == 1u ? 0u : 1u << 22;
    } else if (reg == 0x0Fu || (reg >= 0x10u && reg <= 0x1Fu) || reg == 0x25u || reg == 0x26u) {
        // the indirect maps' mask, the stages' indirect commands, the indirect scales: Appendix B's
        // GXSetNumIndStages(0), GXSetTevDirect and GXSetIndTexCoordScale(GX_ITS_1) (10.1 Code 10-2
        // p.110) are 0
        v = 0;
    } else if (reg == 0x27u) {
        // the indirect order: GXSetIndTexOrder (10.1, Code 10-1 p.110) of every indirect stage to
        // GX_TEXCOORD0 and GX_TEXMAP0, read by no stage with Appendix B's GXSetNumIndStages(0)
        v = 0;
    } else if (reg >= 0x30u && reg <= 0x3Fu) {
        // a coordinate's scale (the size minus one; GXSetTexCoordScaleManually, 7.3 Code 7-4
        // p.56, 10.4.3 Code 10-7 p.115) at 1, its line and point offsets off (Appendix B's
        // GXEnableTexOffsets(GX_DISABLE, GX_DISABLE))
        v = 0;
    } else if ((reg >= 0x98u && reg <= 0x9Bu) || (reg >= 0xB8u && reg <= 0xBBu)) {
        // a map's TLUT: read only for a colour-index format, whose GXLoadTexObj writes it (8.4
        // p.72, 8.5 p.73); Appendix B loads no colour-index map. 0: the first TLUT, IA8
        v = 0;
    } else if (reg >= 0xC0u && reg <= 0xDFu) {
        // a TEV stage: GXSetTevOp (9.4 p.92), GX_REPLACE on stage 0 as Appendix B, GX_PASSCLR after
        // it
        unsigned stage = (reg - 0xC0u) / 2u;
        bool alpha = ((reg - 0xC0u) & 1u) != 0u;

        v = alpha ? (stage == 0u ? TEV_ALPHA_REPLACE : TEV_ALPHA_PASS)
                  : (stage == 0u ? TEV_COLOR_REPLACE : TEV_COLOR_PASS);
    } else if (reg >= 0xE9u && reg <= 0xEDu) {
        // the fog's range adjustment table (GXInitFogAdjTable, 11.1.2 Code 11-2 p.122): read only
        // with the adjustment on, Appendix B's GXSetFogRangeAdj(GX_DISABLE, 0, 0) leaves it off. 0
        v = 0;
    } else {
        return false;
    }
    *value = v;
    return true;
}

// ---- the bytes
// -----------------------------------------------------------------------------------------------------

typedef struct {
    const WlGxStatefullSink *sink;
    WlGxStatefullStats *st;
} Out;

static void out(Out *o, const uint8_t *b, uint32_t n) {
    o->st->bytes += n;
    o->sink->bytes(o->sink->user, b, n);
}

static void put_bp(Out *o, uint32_t reg, uint32_t v) {
    uint8_t c[5] = {0x61, (uint8_t)reg, (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    out(o, c, 5);
}

static void put_cp(Out *o, uint32_t reg, uint32_t v) {
    uint8_t c[6] = {
        0x08, (uint8_t)reg, (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    out(o, c, 6);
}

static void put_xf(Out *o, uint32_t address, const uint32_t *words, uint32_t n) {
    uint8_t c[5 + 64];

    c[0] = 0x10;
    wl_wr_be32(c + 1, ((n - 1u) << 16) | (address & 0xFFFFu));
    for (uint32_t i = 0; i < n; i++) {
        wl_wr_be32(c + 5u + 4u * i, words[i]);
    }
    out(o, c, 5u + 4u * n);
}

// the TEV's colour register or konst pair n (0xE0 + 2n, 0xE1 + 2n), as GX_SetTevColor /
// GX_SetTevKColor write them
static void put_tev(Out *o, unsigned n, uint32_t ra, uint32_t bg, bool konst) {
    uint32_t set = konst ? 1u << 23 : 0u;

    ra = (ra & ~(1u << 23)) | set;
    bg = (bg & ~(1u << 23)) | set;
    put_bp(o, 0xE0u + 2u * n, ra);
    put_bp(o, 0xE1u + 2u * n, bg);
    // (BG three times: "this two calls should obviously flush the Write Gather Pipe", libogc's
    // gx.c, as the SDK's)
    put_bp(o, 0xE1u + 2u * n, bg);
    put_bp(o, 0xE1u + 2u * n, bg);
}

void wl_gx_statefull_build(const WlGxRegs *r, const WlGxStatefullSink *sink,
                           WlGxStatefullStats *stats) {
    WlGxStatefullStats local;
    Out o = {sink, stats != NULL ? stats : &local};
    uint32_t reg, i, run[16], run_n = 0, run_at = 0, imask;

    memset(o.st, 0, sizeof *o.st);
    // CP
    for (reg = 0; reg < 0x100u; reg++) {
        if (!wl_gx_statefull_cp_state(reg)) {
            continue;
        }
        if (wl_gx_regs_cp_known(r, reg)) {
            put_cp(&o, reg, r->cp[reg]);
            o.st->cp++;
        } else {
            o.st->cp_left++;
        }
    }
    // XF: runs of known words, 16 at most a load
    for (i = 0; i <= WL_GX_XF_WORDS; i++) {
        bool state = i < WL_GX_XF_WORDS && wl_gx_statefull_xf_state(i);
        bool take = state && wl_gx_regs_xf_known(r, i);

        if (state && !take && i >= 0x1000u) {
            o.st->xf_left++; // (memory never loaded is no register: not counted)
        }
        if (take && run_n != 0u && run_at + run_n == i && run_n < 16u) {
            run[run_n++] = r->xf[i];
            continue;
        }
        if (run_n != 0u) {
            put_xf(&o, run_at, run, run_n);
            o.st->xf += run_n;
            run_n = 0;
        }
        if (take) {
            run_at = i;
            run[run_n++] = r->xf[i];
        }
    }
    // BP: the texture state flushed, every state register, the TEV's colour registers, flushed
    // again, TexModeSync
    imask = wl_gx_regs_bp_known(r, 0x0F) ? r->bp[0x0F] : 0u;
    put_bp(&o, 0x0F, imask);
    for (reg = 0; reg < 0x100u; reg++) {
        uint32_t v;

        if (!wl_gx_statefull_bp_state(reg) || (reg >= 0xE0u && reg <= 0xE7u)) {
            continue;
        }
        if (wl_gx_regs_bp_known(r, reg)) {
            put_bp(&o, reg, r->bp[reg]);
            o.st->bp++;
        } else if (wl_gx_statefull_bp_default(reg, &v)) {
            put_bp(&o, reg, v);
            o.st->bp_default++;
        } else {
            o.st->bp_left++;
        }
    }
    for (i = 0; i < 4u; i++) {
        bool known =
            wl_gx_regs_bp_known(r, 0xE0u + 2u * i) || wl_gx_regs_bp_known(r, 0xE1u + 2u * i);

        // (a set never written: 0, black; GX.pdf 9.9 p.100 and Appendix B give the registers no
        // value, and the shadow keeps the two sets apart only by the last write's bit 23, so a
        // known pair's other set may be the 0 too)
        put_tev(&o, i, r->tev_konst[2u * i], r->tev_konst[2u * i + 1u], true);
        put_tev(&o, i, r->tev_reg[2u * i], r->tev_reg[2u * i + 1u], false);
        if (known) {
            o.st->bp += 2u;
        } else {
            o.st->bp_default += 2u;
        }
    }
    put_bp(&o, 0x0F, imask);
    put_bp(&o, 0x63, 0); // (GX_TexModeSync's word)
}

// ---- the never-written list
// ----------------------------------------------------------------------------------------

typedef struct {
    char *buf;
    size_t size, at;
} Text;

static void text(Text *t, const char *s) {
    size_t n = strlen(s);

    if (t->size != 0u && t->at + 1u < t->size) {
        size_t room = t->size - 1u - t->at;
        memcpy(t->buf + t->at, s, n < room ? n : room);
        t->buf[t->at + (n < room ? n : room)] = '\0';
    }
    t->at += n;
}

// a run [from, to] of never-written registers, "(default)" when sent at their default
static void run_text(Text *t, uint32_t from, uint32_t to, bool def, bool wide) {
    char s[32];

    if (from == to) {
        snprintf(s, sizeof s, wide ? " %04x%s" : " %02x%s", (unsigned)from, def ? "(default)" : "");
    } else {
        snprintf(s, sizeof s, wide ? " %04x-%04x%s" : " %02x-%02x%s", (unsigned)from, (unsigned)to,
                 def ? "(default)" : "");
    }
    text(t, s);
}

size_t wl_gx_statefull_unwritten_text(const WlGxRegs *r, char *buf, size_t size) {
    Text t = {buf, size, 0};
    uint32_t a, from = 0, unused;
    bool open = false, open_def = false;

    if (size != 0u) {
        buf[0] = '\0';
    }
    text(&t, "BP");
    for (a = 0; a <= 0x100u; a++) {
        bool hit = a < 0x100u && wl_gx_statefull_bp_state(a) && !wl_gx_regs_bp_known(r, a);
        bool def = hit && (wl_gx_statefull_bp_default(a, &unused) || (a >= 0xE0u && a <= 0xE7u));

        if (open && (!hit || def != open_def)) {
            run_text(&t, from, a - 1u, open_def, false);
            open = false;
        }
        if (hit && !open) {
            open = true;
            open_def = def;
            from = a;
        }
    }
    text(&t, "; CP");
    for (a = 0; a <= 0x100u; a++) {
        bool hit = a < 0x100u && wl_gx_statefull_cp_state(a) && !wl_gx_regs_cp_known(r, a);

        if (open && !hit) {
            run_text(&t, from, a - 1u, false, false);
            open = false;
        }
        if (hit && !open) {
            open = true;
            from = a;
        }
    }
    text(&t, "; XF");
    for (a = 0x1000u; a <= WL_GX_XF_WORDS; a++) {
        bool hit = a < WL_GX_XF_WORDS && wl_gx_statefull_xf_state(a) && !wl_gx_regs_xf_known(r, a);

        if (open && !hit) {
            run_text(&t, from, a - 1u, false, true);
            open = false;
        }
        if (hit && !open) {
            open = true;
            from = a;
        }
    }
    return t.at;
}
