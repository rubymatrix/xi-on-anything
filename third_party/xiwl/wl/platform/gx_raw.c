// SPDX-License-Identifier: MIT
// A zone draw's state as a raw GX display list: the filter over a FIFO span (gx_raw.h).
#include "wl/platform/gx_raw.h"

#include "wl/platform/gx_record.h"

#include <string.h>

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

const char *wl_gx_raw_why_name(unsigned why) {
    static const char *const names[WL_GX_RAW_WHY_COUNT] = {"ok",  "action", "primitive", "incomplete",
                                                           "tlut", "pass",   "bad",       "nocall",
                                                           "toobig"};
    return why < (unsigned)WL_GX_RAW_WHY_COUNT ? names[why] : "?";
}

// ---- the classes -------------------------------------------------------------------------------------------------

// BP (Dolphin's BPMemory.h numbering, GX.pdf's registers). Per draw: the fog (range adjust 0xE8-0xED, parameters
// 0xEE-0xF1, colour 0xF2) and, with tfp, TEV REG2 (0xE6/0xE7 as the colour registers, not the konst pair: bit 23 of the
// value). Refused: the draw-done and token registers, the EFB copy's, the texture preload (0x60-0x62, and 0x63 with a
// value: 0x63 written 0 is GXTexModeSync, kept), the TLUT load, the cache invalidate and the metrics. Pass: the scissor and its offset. Everything else is the draw's own state.
unsigned wl_gx_raw_bp_class(unsigned reg, bool tfp, uint32_t value) {
    if (reg >= 0xE8u && reg <= 0xF2u) {
        return WL_GX_RAW_DRAW;
    }
    if ((reg == 0xE6u || reg == 0xE7u) && tfp && ((value >> 23) & 1u) == 0u) {
        return WL_GX_RAW_DRAW;
    }
    if (reg == 0x63u && value == 0u) {
        // GXTexModeSync (the direct layer's, before the first primitive after a map's load: gx_direct_wii.c's
        // tex_flush_before_primitive): no lasting state, kept in its place after the loads it follows (c208: every
        // capture refused for it, 2,121). Not 0: a TMEM preload's start, refused below.
        return WL_GX_RAW_KEPT;
    }
    if ((reg >= 0x45u && reg <= 0x58u && reg != 0x4Cu) || (reg >= 0x60u && reg <= 0x63u) || reg == 0x66u ||
        reg == 0x67u || reg == 0x68u || (reg >= 0x6Cu && reg <= 0x6Fu)) {
        return WL_GX_RAW_REFUSED;
    }
    if (reg == 0x64u || reg == 0x65u) {
        return WL_GX_RAW_REFUSED; // (the TLUT load: told apart by the caller)
    }
    if (reg == 0x20u || reg == 0x21u) {
        return WL_GX_RAW_DRAW; // (the scissor: the draw's, sent after the list through d3d8_view_apply's shadowed setter)
    }
    if (reg == 0x59u) {
        return WL_GX_RAW_PASS_CLASS; // (the scissor box offset: the target's, written by no draw)
    }
    return WL_GX_RAW_KEPT;
}

// XF memory and registers (c202 found every capture refused for the viewport and the scissor: the capture's begin forgets the
// shadows, so d3d8_view_apply's wl_gx_direct_viewport and _scissor write again inside the span; the span held XF 0x101A
// (GX_SetViewport's six words) and BP 0x20/0x21 (GX_SetScissor), not the pipe's misc registers the first version feared).
// XF register map (Dolphin's XFMemory.h; GX.pdf's XF chapter): 0x1000 error, 0x1001 diagnostics, 0x1002 state0, 0x1003
// state1, 0x1004 clock (GX_Init's 0x1000 write is the only libogc writes of them): not a draw's, refused. 0x1005 clip
// disable (GX_SetClipMode): state, kept. 0x1006 perf0 (the metrics' select, GX_SetGPMetric): a window's, not recordable
// (pass). 0x1007 unused (pass). 0x1012 the dual texture transform enable (GX_Init's): state, kept. 0x1013-0x1017 unused
// (refused). Per draw (dropped; the draw loads each after the list): the viewport (0x101A-0x101F), the position matrix slot 0
// (0x0000-0x000B), its normal matrix (0x0400-0x0408), the projection (0x1020-0x1026), the lights (0x0600-0x067F) and the
// channels' ambient, material and control (0x100A-0x1011). Kept: the texture matrices and the post matrices, the clip mode,
// the vertex spec and counts (0x1008, 0x1009), the dual transform (0x1012), the matrix indices (0x1018, 0x1019), the texgens
// (0x103F-0x105F).
// Other addresses: across (-1).
static int xf_class_of(unsigned address) {
    static const struct {
        uint16_t lo, hi;
        uint8_t cls;
    } t[] = {
        {0x0000, 0x000C, WL_GX_RAW_DRAW},       {0x000C, 0x0078, WL_GX_RAW_REFUSED}, {0x0078, 0x0100, WL_GX_RAW_KEPT},
        {0x0100, 0x0400, WL_GX_RAW_REFUSED},    {0x0400, 0x0409, WL_GX_RAW_DRAW},    {0x0409, 0x0500, WL_GX_RAW_REFUSED},
        {0x0500, 0x0600, WL_GX_RAW_KEPT},       {0x0600, 0x0680, WL_GX_RAW_DRAW},    {0x0680, 0x1000, WL_GX_RAW_REFUSED},
        {0x1000, 0x1005, WL_GX_RAW_REFUSED},    {0x1005, 0x1006, WL_GX_RAW_KEPT},    {0x1006, 0x1008, WL_GX_RAW_PASS_CLASS},
        {0x1008, 0x100A, WL_GX_RAW_KEPT},       {0x100A, 0x1012, WL_GX_RAW_DRAW},
        {0x1012, 0x1013, WL_GX_RAW_KEPT},       {0x1013, 0x1018, WL_GX_RAW_REFUSED}, {0x1018, 0x101A, WL_GX_RAW_KEPT},
        {0x101A, 0x1020, WL_GX_RAW_DRAW},
        {0x1020, 0x1027, WL_GX_RAW_DRAW},       {0x1027, 0x103F, WL_GX_RAW_REFUSED}, {0x103F, 0x1060, WL_GX_RAW_KEPT},
    };
    unsigned i;

    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        if (address >= t[i].lo && address < t[i].hi) {
            return t[i].cls;
        }
    }
    return WL_GX_RAW_REFUSED; // (beyond the table: a register nothing here knows)
}

// A load's words are one class, or it is across (-1): a light's sixteen, a matrix's twelve, a channel's four
int wl_gx_raw_xf_class(unsigned address, unsigned n) {
    const int first = xf_class_of(address);
    unsigned i;

    if (n == 0u) {
        return -1;
    }
    for (i = 1; i < n; i++) {
        if (xf_class_of(address + i) != first) {
            return -1;
        }
    }
    return first;
}

// the registers a kept list is compared over (the dry check): what the list's classes write
bool wl_gx_raw_bp_compared(unsigned reg) {
    // (not the mask, the texture flush, the pipe control or GXTexModeSync's 0x63: commands, no state to compare)
    return wl_gx_raw_bp_class(reg, false, 0u) == WL_GX_RAW_KEPT && reg != 0xFEu && reg != 0x0Fu && reg != 0x43u && reg != 0x63u;
}

bool wl_gx_raw_xf_compared(unsigned address) {
    return wl_gx_raw_xf_class(address, 1u) == WL_GX_RAW_KEPT;
}

// ---- the filter --------------------------------------------------------------------------------------------------

// every draw needs these in a span: genMode (0x00), the z mode (0x40), the blend (0x41), the alpha compare (0xF3), TEV
// stage 0's colour and alpha (0xC0, 0xC1) and orders (0x28); CP's VCD (0x50, 0x60) and format 7's VAT (0x77, 0x87, 0x97);
// XF's vertex spec (0x1008) and texgen count (0x103F)
static const uint8_t k_need_bp[] = {0x00, 0x40, 0x41, 0xF3, 0xC0, 0xC1, 0x28};
static const uint8_t k_need_cp[] = {0x50, 0x60, 0x77, 0x87, 0x97};

static inline bool bit_get(const uint32_t *set, unsigned reg) {
    return (set[(reg & 0xFFu) >> 5] >> (reg & 31u)) & 1u;
}

unsigned wl_gx_raw_filter(const uint8_t *span, uint32_t n, bool tfp, uint8_t *out, uint32_t cap, WlGxRawInfo *info) {
    WlGxRawInfo local;
    WlGxRawInfo *o = info != NULL ? info : &local;
    uint32_t at = 0, w = 0, xf_words = 0;
    unsigned calls = 0, why = WL_GX_RAW_OK, i;
    bool xf_spec = false, xf_texgens = false;
    uint32_t ref = 0;

    memset(o, 0, sizeof *o);
    o->pe = 0xFFFFFFFFu;
    while (at < n && why == WL_GX_RAW_OK) {
        const uint8_t op = span[at];
        uint32_t need;

        if (calls != 0u && op != 0x00u) {
            why = WL_GX_RAW_NOCALL; // (anything but NOPs after the vertex list's call)
            break;
        }
        switch (op) {
        case 0x00: o->nops++; at++; continue;
        case 0x61: need = 5u; break;
        case 0x08: need = 6u; break;
        case 0x10: need = n - at >= 5u ? 5u + 4u * (((be32(span + at + 1) >> 16) & 15u) + 1u) : 5u; break;
        case 0x20:
        case 0x28:
        case 0x30:
        case 0x38: need = 5u; break;
        case 0x40: need = 9u; break;
        case 0x48: need = 1u; break;
        default: need = 0u; break;
        }
        if (need == 0u) {
            why = op >= 0x80u ? WL_GX_RAW_PRIMITIVE : WL_GX_RAW_BAD;
            break;
        }
        if (n - at < need) {
            why = WL_GX_RAW_BAD;
            break;
        }
        switch (op) {
        case 0x61: {
            const unsigned reg = span[at + 1];
            const uint32_t value = be32(span + at + 1) & 0xFFFFFFu;
            const unsigned cls = wl_gx_raw_bp_class(reg, tfp, value);

            if (reg == 0x64u || reg == 0x65u) {
                why = WL_GX_RAW_TLUT;
                ref = WL_GX_RAW_REF_BP | reg;
            } else if (cls == WL_GX_RAW_REFUSED) {
                why = WL_GX_RAW_ACTION;
                ref = WL_GX_RAW_REF_BP | reg;
            } else if (cls == WL_GX_RAW_PASS_CLASS) {
                why = WL_GX_RAW_PASS;
                ref = WL_GX_RAW_REF_BP | reg;
            } else if (cls == WL_GX_RAW_DRAW) {
                o->dropped++;
            } else {
                // (kept: the register and the mask register before it; BP 0xFE's own write applies to the next, so it
                // stays with the write it masks)
                if (w + 5u > cap) {
                    why = WL_GX_RAW_TOOBIG;
                    break;
                }
                memcpy(out + w, span + at, 5u);
                w += 5u;
                o->kept++;
                o->bp_seen[reg >> 5] |= 1u << (reg & 31u);
                o->pe = reg == 0x43u ? value : o->pe;
            }
            break;
        }
        case 0x08: {
            const unsigned reg = span[at + 1];

            if (w + 6u > cap) {
                why = WL_GX_RAW_TOOBIG;
                break;
            }
            memcpy(out + w, span + at, 6u);
            w += 6u;
            o->kept++;
            o->cp_seen[reg >> 5] |= 1u << (reg & 31u);
            break;
        }
        case 0x10: {
            const uint32_t head = be32(span + at + 1);
            const unsigned address = head & 0xFFFFu, count = ((head >> 16) & 15u) + 1u;
            const int cls = wl_gx_raw_xf_class(address, count);

            if (cls < 0) {
                why = WL_GX_RAW_BAD;
                ref = WL_GX_RAW_REF_XF | address;
            } else if (cls == WL_GX_RAW_REFUSED) {
                why = WL_GX_RAW_ACTION;
                ref = WL_GX_RAW_REF_XF | address;
            } else if (cls == WL_GX_RAW_PASS_CLASS) {
                why = WL_GX_RAW_PASS;
                ref = WL_GX_RAW_REF_XF | address;
            } else if (cls == WL_GX_RAW_DRAW) {
                o->dropped++;
                o->xf_seen |= address == 0x0000u ? 1u : address == 0x0400u ? 2u : address == 0x1020u ? 4u : 0u;
            } else {
                if (w + need > cap) {
                    why = WL_GX_RAW_TOOBIG;
                    break;
                }
                memcpy(out + w, span + at, need);
                w += need;
                o->kept++;
                xf_words += count;
                xf_spec = xf_spec || (address <= 0x1008u && address + count > 0x1008u);
                xf_texgens = xf_texgens || (address <= 0x103Fu && address + count > 0x103Fu);
            }
            break;
        }
        case 0x20:
        case 0x28:
        case 0x30:
        case 0x38: {
            // (an indexed XF load: its destination by the class table; the lights' and matrices' of the draw are the
            // draw's, any other one is refused: a zone draw makes none)
            const unsigned address = be32(span + at + 1) & 0xFFFu, count = ((be32(span + at + 1) >> 12) & 15u) + 1u;
            const int cls = wl_gx_raw_xf_class(address, count);

            if (cls == WL_GX_RAW_DRAW) {
                o->dropped++;
            } else {
                why = WL_GX_RAW_ACTION;
                ref = WL_GX_RAW_REF_XFIDX | address;
            }
            break;
        }
        case 0x40:
            o->call_address = be32(span + at + 1);
            o->call_bytes = be32(span + at + 5);
            calls++;
            break;
        case 0x48:
            why = WL_GX_RAW_ACTION; // (a vertex cache invalidate: a zone draw's vertices are direct)
            ref = WL_GX_RAW_REF_OP | op;
            break;
        default: why = WL_GX_RAW_BAD; break;
        }
        at += need;
    }
    if (why == WL_GX_RAW_OK && calls != 1u) {
        why = WL_GX_RAW_NOCALL;
    }
    if (why == WL_GX_RAW_OK) {
        for (i = 0; i < sizeof k_need_bp; i++) {
            if (!bit_get(o->bp_seen, k_need_bp[i])) {
                o->missing = k_need_bp[i];
                why = WL_GX_RAW_INCOMPLETE;
                break;
            }
        }
        for (i = 0; why == WL_GX_RAW_OK && i < sizeof k_need_cp; i++) {
            if (!bit_get(o->cp_seen, k_need_cp[i])) {
                o->missing = 0x10000u | k_need_cp[i];
                why = WL_GX_RAW_INCOMPLETE;
            }
        }
        if (why == WL_GX_RAW_OK && (!xf_spec || !xf_texgens)) {
            o->missing = 0x20000u | (!xf_spec ? 0x1008u : 0x103Fu);
            why = WL_GX_RAW_INCOMPLETE;
        }
    }
    (void)xf_words;
    if (why != WL_GX_RAW_OK) {
        o->bytes = 0;
        o->refused = ref;
        return why;
    }
    // (padded to 32 with NOPs: a list's size is a multiple of its alignment)
    {
        const uint32_t padded = (w + 31u) & ~31u;

        if (padded > cap) {
            o->bytes = 0;
            return WL_GX_RAW_TOOBIG;
        }
        memset(out + w, 0, padded - w);
        o->bytes = padded;
    }
    return WL_GX_RAW_OK;
}

// ---- the indexed mode ----------------------------------------------------------------------------------------------------

unsigned wl_gx_raw_filter_indexed(const uint8_t *span, uint32_t n, bool tfp, uint8_t *out, uint32_t cap, WlGxRawInfo *info,
                                  const WlGxRawIndexed *opt, uint8_t *tmp, WlGxRawIndexedInfo *ix) {
    WlGxRawIndexedInfo local;
    WlGxRawIndexedInfo *k = ix != NULL ? ix : &local;
    uint32_t at = 0, w = 0;

    memset(k, 0, sizeof *k);
    while (at < n) {
        const uint8_t op = span[at];
        uint32_t need = 0;
        bool drop = false;

        switch (op) {
        case 0x00: need = 1u; break;
        case 0x61: need = 5u; break;
        case 0x08: need = 6u; break;
        case 0x10: need = n - at >= 5u ? 5u + 4u * (((be32(span + at + 1) >> 16) & 15u) + 1u) : 0u; break;
        case 0x20:
        case 0x28:
        case 0x30:
        case 0x38: need = 5u; break;
        case 0x40: need = 9u; break;
        case 0x48: need = 1u; break;
        default: need = 0u; break;
        }
        if (need == 0u || n - at < need) {
            // (a command the filter will refuse by its own rule: the rest copied unchanged)
            memcpy(tmp + w, span + at, n - at);
            w += n - at;
            break;
        }
        if (op == 0x08 && span[at + 1] >= 0xA0u && span[at + 1] <= 0xAFu) {
            k->arrays |= 1u << (span[at + 1] - 0xA0u);
            k->bases++;
            drop = true;
        } else if (op == 0x48) {
            k->invalidates++;
            drop = true;
        } else if (op == 0x10 && opt != NULL && opt->xf_drop_lo != opt->xf_drop_hi) {
            const uint32_t head = be32(span + at + 1);
            const unsigned address = head & 0xFFFFu, count = ((head >> 16) & 15u) + 1u;

            if (address >= opt->xf_drop_lo && address + count <= opt->xf_drop_hi) {
                k->xf_dropped++;
                drop = true;
            }
        }
        if (!drop) {
            memcpy(tmp + w, span + at, need);
            w += need;
        }
        at += need;
    }
    return wl_gx_raw_filter(tmp, w, tfp, out, cap, info);
}

// ---- (xi packet runtime, slice 2) the split into P and M lists (gx_raw.h) ------------------------------------------------

const char *wl_gx_raw_split_why_name(unsigned why) {
    static const char *const names[WL_GX_RAW_SPLIT_WHYS] = {"ok", "order", "bad", "room"};
    return why < (unsigned)WL_GX_RAW_SPLIT_WHYS ? names[why] : "?";
}

// the map a BP register is of (0-7), or -1: TX_SETMODE0/1, SETIMAGE0-3 and SETTLUT of maps 0-3 (0x80-0x9B) and 4-7 (0xA0-0xBB)
static int split_map_of(unsigned reg) {
    if (reg >= 0x80u && reg <= 0x9Bu) {
        return (int)(reg & 3u);
    }
    if (reg >= 0xA0u && reg <= 0xBBu) {
        return (int)(reg & 3u) + 4;
    }
    return -1;
}

static uint32_t split_cmd_bytes(const uint8_t *p, uint32_t left) {
    switch (p[0]) {
    case 0x00: return 1u;
    case 0x61: return left >= 5u ? 5u : 0u;
    case 0x08: return left >= 6u ? 6u : 0u;
    case 0x10: {
        const uint32_t need = left >= 5u ? 5u + 4u * (((be32(p + 1) >> 16) & 15u) + 1u) : 0u;
        return need <= left ? need : 0u;
    }
    default: return 0u;
    }
}

static bool split_put(uint8_t *out, uint32_t cap, uint32_t *at, const uint8_t *src, uint32_t n) {
    if (out == NULL || *at + n > cap) {
        return false;
    }
    memcpy(out + *at, src, n);
    *at += n;
    return true;
}

static bool split_pad(uint8_t *out, uint32_t cap, uint32_t *at) {
    const uint32_t padded = (*at + 31u) & ~31u;
    if (out == NULL || padded > cap) {
        return false;
    }
    memset(out + *at, 0, padded - *at);
    *at = padded;
    return true;
}

unsigned wl_gx_raw_split(const uint8_t *list, uint32_t n, uint8_t *out_p, uint32_t cap_p, uint8_t *const out_m[8], uint32_t cap_m,
                         WlGxRawSplit *info) {
    WlGxRawSplit local;
    WlGxRawSplit *o = info != NULL ? info : &local;
    uint32_t at, first_map = 0xFFFFFFFFu, last_map = 0, pw = 0;
    // (the texture flush and sync commands: where they are, a mask write before each kept with it)
    uint8_t pre[32], post[32];
    uint32_t npre = 0, npost = 0;
    unsigned k;

    memset(o, 0, sizeof *o);
    o->pe = 0xFFFFFFFFu;
    // (a first walk: the commands' sizes, where the first and last map loads are)
    for (at = 0; at < n;) {
        const uint32_t c = split_cmd_bytes(list + at, n - at);
        if (c == 0u) {
            return WL_GX_RAW_SPLIT_BAD;
        }
        if (list[at] == 0x61u && split_map_of(list[at + 1]) >= 0) {
            first_map = first_map == 0xFFFFFFFFu ? at : first_map;
            last_map = at;
        }
        at += c;
    }
    for (at = 0; at < n;) {
        const uint8_t *cmd = list + at;
        uint32_t c = split_cmd_bytes(cmd, n - at), c2 = 0;
        const uint8_t *next = NULL;
        int map = -1;
        bool flush = false;

        if (cmd[0] == 0x00u) {
            at += c;
            continue; // (the filter's padding: each list is padded again)
        }
        if (cmd[0] == 0x61u && cmd[1] == 0xFEu) {
            // (the mask goes with the write it masks, the next BP command)
            next = cmd + c;
            if (at + c >= n || next[0] != 0x61u || (c2 = split_cmd_bytes(next, n - at - c)) != 5u || next[1] == 0xFEu) {
                return WL_GX_RAW_SPLIT_BAD;
            }
        }
        {
            const uint8_t *w = next != NULL ? next : cmd;
            if (w[0] == 0x61u) {
                map = split_map_of(w[1]);
                flush = w[1] == 0x0Fu || w[1] == 0x63u;
                if (w[1] == 0x43u) {
                    o->pe = be32(w + 1) & 0xFFFFFFu;
                }
            }
        }
        if (flush && first_map != 0xFFFFFFFFu) {
            if (at < first_map) {
                if (npre + c + c2 > sizeof pre) {
                    return WL_GX_RAW_SPLIT_BAD;
                }
                memcpy(pre + npre, cmd, c + c2), npre += c + c2;
            } else if (at > last_map) {
                if (npost + c + c2 > sizeof post) {
                    return WL_GX_RAW_SPLIT_BAD;
                }
                memcpy(post + npost, cmd, c + c2), npost += c + c2;
            } else {
                return WL_GX_RAW_SPLIT_ORDER;
            }
            o->flush_cmds++;
        } else if (map >= 0) {
            if (out_m == NULL || out_m[map] == NULL) {
                return WL_GX_RAW_SPLIT_ROOM;
            }
            o->maps |= (uint8_t)(1u << map);
            o->m_cmds++;
        } else {
            if (!split_put(out_p, cap_p, &pw, cmd, c + c2)) {
                return WL_GX_RAW_SPLIT_ROOM;
            }
            o->p_cmds++;
        }
        at += c + c2;
    }
    // the map lists: the flush before, the map's own loads in the list's order, the sync after
    for (k = 0; k < 8u; k++) {
        uint32_t w = 0;
        if (!(o->maps & (1u << k))) {
            continue;
        }
        if (!split_put(out_m[k], cap_m, &w, pre, npre)) {
            return WL_GX_RAW_SPLIT_ROOM;
        }
        for (at = 0; at < n;) {
            const uint8_t *cmd = list + at;
            uint32_t c = split_cmd_bytes(cmd, n - at), c2 = 0;
            const uint8_t *wr = cmd;
            if (cmd[0] == 0x61u && cmd[1] == 0xFEu) {
                c2 = 5u, wr = cmd + c;
            }
            if (wr[0] == 0x61u && split_map_of(wr[1]) == (int)k && !split_put(out_m[k], cap_m, &w, cmd, c + c2)) {
                return WL_GX_RAW_SPLIT_ROOM;
            }
            at += c + c2;
        }
        if (!split_put(out_m[k], cap_m, &w, post, npost) || !split_pad(out_m[k], cap_m, &w)) {
            return WL_GX_RAW_SPLIT_ROOM;
        }
        o->m_bytes[k] = w;
    }
    if (!split_pad(out_p, cap_p, &pw)) {
        return WL_GX_RAW_SPLIT_ROOM;
    }
    o->p_bytes = pw;
    return WL_GX_RAW_SPLIT_OK;
}

static bool split_feed(struct WlGxRegs *r, const uint8_t *b, uint32_t n) {
    WlGxParser p;
    WlGxParseHooks hooks;
    bool ok;

    memset(&hooks, 0, sizeof hooks);
    wl_gx_parser_init(&p, r, &hooks);
    ok = n == 0u || wl_gx_parser_feed(&p, b, n);
    ok = ok && !p.lost && p.part_n == 0u;
    wl_gx_parser_free(&p);
    return ok;
}

bool wl_gx_raw_split_verify(const uint8_t *list, uint32_t n, const uint8_t *p, uint32_t pn, const uint8_t *const m[8],
                            const uint32_t mn[8], struct WlGxRegs *a, struct WlGxRegs *b) {
    unsigned k;

    wl_gx_regs_init(a);
    wl_gx_regs_init(b);
    if (!split_feed(a, list, n) || !split_feed(b, p, pn)) {
        return false;
    }
    for (k = 0; k < 8u; k++) {
        if (m != NULL && mn != NULL && mn[k] != 0u && !split_feed(b, m[k], mn[k])) {
            return false;
        }
    }
    return memcmp(a->bp_known, b->bp_known, sizeof a->bp_known) == 0 && memcmp(a->cp_known, b->cp_known, sizeof a->cp_known) == 0 &&
           memcmp(a->xf_known, b->xf_known, sizeof a->xf_known) == 0 && memcmp(a->bp, b->bp, sizeof a->bp) == 0 &&
           memcmp(a->cp, b->cp, sizeof a->cp) == 0 && memcmp(a->xf, b->xf, sizeof a->xf) == 0 &&
           memcmp(a->tev_reg, b->tev_reg, sizeof a->tev_reg) == 0 && memcmp(a->tev_konst, b->tev_konst, sizeof a->tev_konst) == 0;
}
