// SPDX-License-Identifier: MIT
// The FIFO's commands decoded as the command processor reads them (gx_fifo_decode.h). The register
// layouts are the GameCube's and Wii's (the CP's vertex descriptor and attribute formats, the XF's
// texture coordinate generators), as libogc's gx.c writes them and Dolphin's VertexLoader reads them.
#include "wl/platform/gx_fifo_decode.h"

#include <stdio.h>
#include <string.h>

void wl_gx_fifo_decode_init(WlGxDecode *s) {
    memset(s, 0, sizeof *s);
}

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// a component's bytes: u8 s8 u16 s16 f32
static uint32_t comp_bytes(uint32_t format) {
    static const uint8_t bytes[8] = {1, 1, 2, 2, 4, 4, 4, 4};

    return bytes[format & 7u];
}

// an attribute's bytes for its descriptor's 2 bits (none, direct, 8-bit index, 16-bit index)
static uint32_t attr_bytes(uint32_t mode, uint32_t direct, uint32_t indices) {
    switch (mode & 3u) {
    case 1: return direct;
    case 2: return indices;
    case 3: return 2u * indices;
    default: return 0;
    }
}

uint32_t wl_gx_fifo_decode_vertex_bytes(const WlGxDecode *s, unsigned format) {
    uint32_t lo = s->vcd[0], hi = s->vcd[1], a, b, c, bytes = 0, n;
    static const uint8_t colour_bytes[8] = {2, 3, 4, 2, 3, 4, 4, 4};

    if (format > 7u || s->vcd_known != 3u || s->vat_known[format] != 7u) {
        return 0;
    }
    a = s->vat[format][0];
    b = s->vat[format][1];
    c = s->vat[format][2];
    // the matrix indices: the position's and each coordinate's, a byte each
    for (n = 0; n < 9u; n++) {
        bytes += (lo >> n) & 1u;
    }
    bytes += attr_bytes(lo >> 9, ((a & 1u) ? 3u : 2u) * comp_bytes(a >> 1), 1u);
    // (the normal: three numbers, or nine with the binormal and tangent; at one index, or three)
    {
        bool nbt = (a >> 9) & 1u;

        bytes += attr_bytes(lo >> 11, (nbt ? 9u : 3u) * comp_bytes(a >> 10), nbt && ((a >> 31) & 1u) ? 3u : 1u);
    }
    bytes += attr_bytes(lo >> 13, colour_bytes[(a >> 14) & 7u], 1u);
    bytes += attr_bytes(lo >> 15, colour_bytes[(a >> 18) & 7u], 1u);
    {
        // each coordinate's count bit and format: TEX0 in A, 1-3 and 4's count/format in B, 5-7 in C
        const uint32_t cnt_fmt[8] = {a >> 21, b, b >> 9, b >> 18, b >> 27, c >> 5, c >> 14, c >> 23};

        for (n = 0; n < 8u; n++) {
            bytes += attr_bytes(hi >> (2u * n), ((cnt_fmt[n] & 1u) ? 2u : 1u) * comp_bytes(cnt_fmt[n] >> 1), 1u);
        }
    }
    return bytes;
}

// what the vertex sends, as XF 0x1008 counts it: colours, normals (1: normal, 2: with binormal and
// tangent), coordinates
static void vcd_inputs(const WlGxDecode *s, unsigned format, uint32_t *colors, uint32_t *normals, uint32_t *tex) {
    uint32_t lo = s->vcd[0], n;

    *colors = (((lo >> 13) & 3u) != 0 ? 1u : 0u) + (((lo >> 15) & 3u) != 0 ? 1u : 0u);
    *normals = ((lo >> 11) & 3u) == 0 ? 0u : ((s->vat[format][0] >> 9) & 1u) ? 2u : 1u;
    *tex = 0;
    for (n = 0; n < 8u; n++) {
        *tex += ((s->vcd[1] >> (2u * n)) & 3u) != 0 ? 1u : 0u;
    }
}

// the transform unit's state a primitive draws with, against itself and the CP's
static uint32_t draw_rules(const WlGxDecode *s, unsigned format, uint32_t count) {
    uint32_t rules = 0, n, colors, normals, tex;
    bool vcd = s->vcd_known == 3u && (s->vat_known[format] & 1u);

    if (count == 0) {
        rules |= WL_GX_RULE_ZERO_COUNT;
    }
    if (s->vcd_known & 1u) {
        if (((s->vcd[0] >> 9) & 3u) == 0) {
            rules |= WL_GX_RULE_NO_POSITION;
        }
    }
    if (vcd && s->xf_in_known) {
        vcd_inputs(s, format, &colors, &normals, &tex);
        if (colors != (s->xf_in & 3u) || normals != ((s->xf_in >> 2) & 3u) || tex != ((s->xf_in >> 4) & 15u)) {
            rules |= WL_GX_RULE_VCD_XF;
        }
    }
    if (s->genmode_known && s->xf_texgens_known && (s->genmode & 15u) != (s->xf_texgens & 15u)) {
        rules |= WL_GX_RULE_GENMODE;
    }
    if (s->genmode_known && s->xf_colors_known && ((s->genmode >> 4) & 7u) != (s->xf_colors & 3u)) {
        rules |= WL_GX_RULE_GENMODE;
    }
    if (s->xf_texgens_known && s->xf_colors_known && (s->xf_texgens & 15u) == 0 && (s->xf_colors & 3u) == 0) {
        rules |= WL_GX_RULE_NO_OUTPUT;
    }
    if (s->xf_texgens_known && s->xf_in_known) {
        uint32_t texgens = s->xf_texgens & 15u, inputs = (s->xf_in >> 4) & 15u, nrm = (s->xf_in >> 2) & 3u;

        for (n = 0; n < texgens && n < 8u; n++) {
            uint32_t v = s->xf_texgen[n], type = (v >> 4) & 7u, row = (v >> 7) & 31u;

            if (!(s->xf_texgen_known & (1u << n)) || type != 0) {
                continue; // (a regular generator's input only)
            }
            if ((row == 1u && nrm < 1u) || ((row == 3u || row == 4u) && nrm < 2u) ||
                (row >= 5u && row - 5u >= inputs) || (row == 2u && (s->xf_in & 3u) == 0)) {
                rules |= WL_GX_RULE_TEXGEN_INPUT;
            }
        }
    }
    return rules;
}

static uint32_t matidx_rules(uint32_t v, unsigned first_tex) {
    uint32_t rules = 0, n;

    if (first_tex == 0 && (v & 63u) > 61u) {
        rules |= WL_GX_RULE_POS_MATRIX;
    }
    for (n = first_tex == 0 ? 1u : 0u; n < (first_tex == 0 ? 5u : 4u); n++) {
        if (((v >> (6u * n)) & 63u) > 62u) {
            rules |= WL_GX_RULE_TEX_MATRIX;
        }
    }
    return rules;
}

static uint32_t xf_write(WlGxDecode *s, uint32_t address, uint32_t v) {
    uint32_t rules = 0;

    if (address == 0x1008u) {
        s->xf_in = v;
        s->xf_in_known = true;
        if ((v & 3u) > 2u || ((v >> 2) & 3u) > 2u || ((v >> 4) & 15u) > 8u) {
            rules |= WL_GX_RULE_COUNTS;
        }
    } else if (address == 0x1009u) {
        s->xf_colors = v;
        s->xf_colors_known = true;
        rules |= (v & 3u) > 2u ? WL_GX_RULE_COUNTS : 0u;
    } else if (address >= 0x100Eu && address < 0x1012u) {
        s->xf_chan[address - 0x100Eu] = v;
        s->xf_chan_known |= (uint8_t)(1u << (address - 0x100Eu));
    } else if (address == 0x1012u) {
        s->xf_dualtex = v;
        s->xf_dualtex_known = true;
    } else if (address == 0x1018u || address == 0x1019u) {
        s->xf_matidx[address - 0x1018u] = v;
        s->xf_matidx_known |= (uint8_t)(1u << (address - 0x1018u));
        rules |= matidx_rules(v, address == 0x1018u ? 0u : 4u);
    } else if (address == 0x103Fu) {
        s->xf_texgens = v;
        s->xf_texgens_known = true;
        rules |= (v & 15u) > 8u ? WL_GX_RULE_COUNTS : 0u;
    } else if (address >= 0x1040u && address < 0x1048u) {
        unsigned n = address - 0x1040u;
        uint32_t type = (v >> 4) & 7u;

        s->xf_texgen[n] = v;
        s->xf_texgen_known |= (uint8_t)(1u << n);
        rules |= type > 3u ? WL_GX_RULE_TEXGEN_TYPE : 0u;
        rules |= ((v >> 7) & 31u) > 12u ? WL_GX_RULE_TEXGEN_SOURCE : 0u;
        if (type == 1u && ((v >> 12) & 7u) >= n) {
            rules |= WL_GX_RULE_EMBOSS;
        }
    } else if (address >= 0x1050u && address < 0x1058u) {
        s->xf_post[address - 0x1050u] = v;
        s->xf_post_known |= (uint8_t)(1u << (address - 0x1050u));
        rules |= (v & 63u) > 61u ? WL_GX_RULE_POST_MATRIX : 0u;
    }
    return rules;
}

static uint32_t cp_write(WlGxDecode *s, uint32_t reg, uint32_t v) {
    if (reg == 0x30u || reg == 0x40u) {
        s->cp_matidx[reg == 0x40u] = v;
        s->cp_matidx_known |= (uint8_t)(1u << (reg == 0x40u));
        return matidx_rules(v, reg == 0x30u ? 0u : 4u);
    }
    if (reg == 0x50u || reg == 0x60u) {
        s->vcd[reg == 0x60u] = v;
        s->vcd_known |= (uint8_t)(1u << (reg == 0x60u));
    } else if (reg >= 0x70u && reg < 0xA0u && (reg & 15u) < 8u) {
        unsigned k = (reg >> 4) - 7u, f = reg & 7u;

        s->vat[f][k] = v;
        s->vat_known[f] |= (uint8_t)(1u << k);
    }
    return 0;
}

uint32_t wl_gx_fifo_decode_one(WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t at, WlGxCmd *out) {
    uint32_t left = at < n ? n - at : 0, need, op;

    memset(out, 0, sizeof *out);
    out->at = at;
    if (left == 0) {
        out->kind = WL_GX_CMD_SHORT;
        return 0;
    }
    op = b[at];
    out->opcode = (uint8_t)op;
    switch (op) {
    case 0x00: out->kind = WL_GX_CMD_NOP; need = 1; break;
    case 0x44: out->kind = WL_GX_CMD_METRICS; need = 1; break;
    case 0x48: out->kind = WL_GX_CMD_INVAL_VC; need = 1; break;
    case 0x61: out->kind = WL_GX_CMD_BP; need = 5; break;
    case 0x08: out->kind = WL_GX_CMD_CP; need = 6; break;
    case 0x10: out->kind = WL_GX_CMD_XF; need = 5; break;
    case 0x20:
    case 0x28:
    case 0x30:
    case 0x38: out->kind = WL_GX_CMD_XF_INDEXED; need = 5; break;
    case 0x40: out->kind = WL_GX_CMD_CALL; need = 9; break;
    default:
        if (op >= 0x80u && op < 0xC0u) {
            out->kind = WL_GX_CMD_PRIMITIVE;
            need = 3;
            break;
        }
        out->kind = WL_GX_CMD_BAD;
        out->bytes = 1;
        return 0;
    }
    if (left < need) {
        out->kind = WL_GX_CMD_SHORT;
        return 0;
    }
    switch (out->kind) {
    case WL_GX_CMD_BP:
        out->reg = b[at + 1u];
        out->value = be32(b + at + 1u) & 0x00FFFFFFu;
        if (out->reg == 0x00u) {
            s->genmode = out->value;
            s->genmode_known = true;
        }
        break;
    case WL_GX_CMD_CP:
        out->reg = b[at + 1u];
        out->value = be32(b + at + 2u);
        out->rules = cp_write(s, out->reg, out->value);
        break;
    case WL_GX_CMD_XF: {
        uint32_t head = be32(b + at + 1u), i;

        out->reg = head & 0xFFFFu;
        out->count = ((head >> 16) & 15u) + 1u;
        need = 5u + 4u * out->count;
        if (left < need) {
            out->kind = WL_GX_CMD_SHORT;
            return 0;
        }
        out->value = be32(b + at + 5u);
        for (i = 0; i < out->count; i++) {
            out->rules |= xf_write(s, out->reg + i, be32(b + at + 5u + 4u * i));
        }
        break;
    }
    case WL_GX_CMD_XF_INDEXED: {
        uint32_t w = be32(b + at + 1u);

        out->value = w >> 16;
        out->count = ((w >> 12) & 15u) + 1u;
        out->reg = w & 0xFFFu;
        break;
    }
    case WL_GX_CMD_CALL:
        out->reg = be32(b + at + 1u);
        out->value = be32(b + at + 5u);
        break;
    case WL_GX_CMD_PRIMITIVE: {
        unsigned format = op & 7u;
        uint32_t size = wl_gx_fifo_decode_vertex_bytes(s, format);

        out->count = be16(b + at + 1u);
        out->size_from_state = size != 0;
        if (size == 0 && s->vertex_bytes != NULL) {
            size = s->vertex_bytes(s->user, at, format);
        }
        out->vertex_bytes = size;
        out->rules = draw_rules(s, format, out->count);
        if (size == 0) {
            out->kind = WL_GX_CMD_SIZE_UNKNOWN;
            out->bytes = 3;
            return 0;
        }
        need = 3u + out->count * size;
        if (left < need) {
            out->kind = WL_GX_CMD_SHORT;
            out->bytes = need;
            return 0;
        }
        break;
    }
    default: break;
    }
    out->bytes = need;
    return need;
}

// a CP load of a register libogc loads (the matrix indices, the descriptor, the formats, the arrays, the
// vertex cache's metric): another is a reading out of step
static bool cp_register_loaded(uint32_t reg) {
    return reg == 0x20u || reg == 0x30u || reg == 0x40u || reg == 0x50u || reg == 0x60u ||
           (reg >= 0x70u && reg < 0xA0u && (reg & 15u) < 8u) || (reg >= 0xA0u && reg < 0xC0u);
}

// how far the commands from `at` decode, and how many of them no writer sends (a primitive of no
// vertices, or one breaking another rule; a CP load of a register libogc never loads)
static uint32_t decode_reach(const WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t at, uint32_t *doubtful) {
    WlGxDecode copy = *s;
    WlGxCmd c;
    uint32_t got;

    *doubtful = 0;
    while (at < n) {
        got = wl_gx_fifo_decode_one(&copy, b, n, at, &c);
        *doubtful += c.rules != 0 || (c.kind == WL_GX_CMD_CP && !cp_register_loaded(c.reg)) ? 1u : 0u;
        if (got == 0) {
            return c.kind == WL_GX_CMD_SHORT ? n : at;
        }
        at += got;
    }
    return n;
}

uint32_t wl_gx_fifo_decode_reach(const WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t at) {
    uint32_t doubtful;

    return decode_reach(s, b, n, at, &doubtful);
}

// (of equal reaches the one with the fewest doubtful commands: two readings that meet decode alike from there,
// so that a command's tail read as a primitive of no vertices, a nop and a CP load does not win by being first)
uint32_t wl_gx_fifo_decode_sync(const WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t from, uint32_t *reach) {
    uint32_t best = from, best_reach = 0, best_doubtful = UINT32_MAX, at;

    for (at = from; at < from + 32u && at < n; at++) {
        uint32_t doubtful, r = decode_reach(s, b, n, at, &doubtful);

        if (r > best_reach || (r == best_reach && doubtful < best_doubtful)) {
            best = at;
            best_reach = r;
            best_doubtful = doubtful;
        }
    }
    if (reach != NULL) {
        *reach = best_reach;
    }
    return best;
}

const char *wl_gx_fifo_rule_name(unsigned bit) {
    static const char *const names[WL_GX_RULES] = {
        "texgen-type", "texgen-source", "texgen-input",  "post-matrix", "pos-matrix",  "tex-matrix",  "xf-counts",
        "vcd-vs-xf",   "genmode-vs-xf", "no-output",     "emboss",      "no-position", "zero-count",
    };

    return bit < WL_GX_RULES ? names[bit] : "?";
}

static const char *bp_name(uint32_t reg) {
    if (reg == 0x00u) return "genmode";
    if (reg >= 0x20u && reg < 0x28u) return reg == 0x20u ? "scissor" : "su";
    if (reg >= 0x28u && reg < 0x30u) return "tref";
    if (reg >= 0x30u && reg < 0x40u) return "su";
    if (reg >= 0x40u && reg < 0x44u) return "pe";
    if (reg == 0x45u) return "drawdone";
    if (reg == 0x47u || reg == 0x48u) return "token";
    if (reg >= 0x49u && reg < 0x53u) return "copy";
    if (reg >= 0x64u && reg < 0x66u) return "tlut";
    if (reg >= 0x66u && reg < 0x70u) return reg == 0x66u ? "texinval" : "bp";
    if (reg >= 0x80u && reg < 0xC0u) return "tex";
    if (reg >= 0xC0u && reg < 0xE0u) return "tev";
    if (reg >= 0xE0u && reg < 0xF0u) return "tevreg";
    if (reg >= 0xF0u && reg < 0xF6u) return "fog/alpha";
    if (reg >= 0xF6u && reg < 0xFEu) return "ksel";
    if (reg == 0xFEu) return "mask";
    return "bp";
}

size_t wl_gx_fifo_cmd_text(const WlGxCmd *c, char *out, size_t size) {
    static const char *const prims[8] = {"quads", "quads2", "tris", "strip", "fan", "lines", "linestrip", "points"};
    int n;

    switch (c->kind) {
    case WL_GX_CMD_NOP: n = snprintf(out, size, "nop"); break;
    case WL_GX_CMD_METRICS: n = snprintf(out, size, "metrics(44)"); break;
    case WL_GX_CMD_INVAL_VC: n = snprintf(out, size, "inval-vtx-cache"); break;
    case WL_GX_CMD_BP:
        n = snprintf(out, size, "BP %02x=%06x(%s)", (unsigned)c->reg, (unsigned)c->value, bp_name(c->reg));
        break;
    case WL_GX_CMD_CP: n = snprintf(out, size, "CP %02x=%08x", (unsigned)c->reg, (unsigned)c->value); break;
    case WL_GX_CMD_XF:
        n = snprintf(out, size, "XF %04x x%u=%08x%s", (unsigned)c->reg, (unsigned)c->count, (unsigned)c->value,
                     c->count > 1u ? ".." : "");
        break;
    case WL_GX_CMD_XF_INDEXED:
        n = snprintf(out, size, "XF-idx(%02x) %03x x%u index %u", c->opcode, (unsigned)c->reg, (unsigned)c->count,
                     (unsigned)c->value);
        break;
    case WL_GX_CMD_CALL:
        n = snprintf(out, size, "CALL-DL %08x %u B", (unsigned)c->reg, (unsigned)c->value);
        break;
    case WL_GX_CMD_PRIMITIVE:
    case WL_GX_CMD_SIZE_UNKNOWN:
        n = snprintf(out, size, "PRIM %s/%u %u v x %u B%s%s", prims[(c->opcode >> 3) & 7u], c->opcode & 7u,
                     (unsigned)c->count, (unsigned)c->vertex_bytes, c->size_from_state ? "" : "(ev)",
                     c->kind == WL_GX_CMD_SIZE_UNKNOWN ? " SIZE UNKNOWN" : "");
        break;
    case WL_GX_CMD_SHORT:
        if (c->opcode >= 0x80u && c->opcode < 0xC0u && c->vertex_bytes != 0) {
            // (a primitive the bytes end in)
            n = snprintf(out, size, "PRIM %s/%u %u v x %u B%s (past the bytes)", prims[(c->opcode >> 3) & 7u],
                         c->opcode & 7u, (unsigned)c->count, (unsigned)c->vertex_bytes,
                         c->size_from_state ? "" : "(ev)");
            break;
        }
        n = snprintf(out, size, "(cut: %02x..)", c->opcode);
        break;
    default: n = snprintf(out, size, "BAD %02x", c->opcode); break;
    }
    if (n < 0) {
        n = 0;
    }
    if (c->rules != 0 && (size_t)n < size) {
        unsigned bit;

        for (bit = 0; bit < WL_GX_RULES; bit++) {
            if ((c->rules >> bit) & 1u) {
                int m = snprintf(out + n, size - (size_t)n, " !%s", wl_gx_fifo_rule_name(bit));

                if (m < 0 || (size_t)(n + m) >= size) {
                    break;
                }
                n += m;
            }
        }
    }
    return (size_t)n < size ? (size_t)n : size - 1u;
}
