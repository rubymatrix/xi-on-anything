// SPDX-License-Identifier: MIT
// The GX recording's register file, parser and recorder (gx_record.h). Register layouts as gx_rules.c and
// gx_fifo_decode.c read them (libogc's gx.c writes them so; Dolphin's BPMemory, CPMemory and XFMemory name them):
// CP 0x50/0x60 the vertex descriptor, 0x70+f/0x80+f/0x90+f the formats A/B/C, 0xA0+n/0xB0+n the arrays' bases and
// strides; BP 0x00 GEN_MODE, 0x28+k the TEV order, 0x52 the EFB copy, 0x64/0x65 the TLUT load, 0x80-0xBB the maps.
#include "wl/platform/gx_record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t be16(const uint8_t *p) {
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

void wl_gx_regs_init(WlGxRegs *r) {
    memset(r, 0, sizeof *r);
    r->bp_mask = 0xFFFFFFu;
}

// ---- vertices ---------------------------------------------------------------------------------------------------

static uint32_t comp_bytes(uint32_t format) {
    static const uint8_t bytes[8] = {1, 1, 2, 2, 4, 4, 4, 4}; // u8 s8 u16 s16 f32
    return bytes[format & 7u];
}

static uint32_t colour_bytes(uint32_t format) {
    static const uint8_t bytes[8] = {2, 3, 4, 2, 3, 4, 4, 4}; // 565 888 888x 4444 6666 8888
    return bytes[format & 7u];
}

static bool vertex_known(const WlGxRegs *r, unsigned format) {
    return format < 8u && wl_gx_regs_cp_known(r, 0x50u) && wl_gx_regs_cp_known(r, 0x60u) &&
           wl_gx_regs_cp_known(r, 0x70u + format) && wl_gx_regs_cp_known(r, 0x80u + format) &&
           wl_gx_regs_cp_known(r, 0x90u + format);
}

// Walks a vertex's attributes in GX's order: each one's descriptor mode (1 direct, 2 an 8-bit index, 3 a 16-bit one),
// its direct bytes, its array and element bytes, and how many indices it has (a normal of three)
typedef struct {
    uint32_t bytes;
    unsigned fields;
    WlGxIndexField *field;
} VertexWalk;

static void walk_attr(VertexWalk *w, uint32_t mode, uint32_t direct, unsigned array, uint32_t element, unsigned n) {
    unsigned k;

    switch (mode & 3u) {
    case 1: w->bytes += direct; break;
    case 2:
    case 3:
        for (k = 0; k < n; k++) {
            uint32_t size = (mode & 3u) == 3u ? 2u : 1u;

            if (w->field != NULL && w->fields < 16u) {
                w->field[w->fields].offset = (uint8_t)(w->bytes < 255u ? w->bytes : 255u);
                w->field[w->fields].size = (uint8_t)size;
                w->field[w->fields].array = (uint8_t)array;
                w->field[w->fields].element = (uint16_t)element;
                w->fields++;
            }
            w->bytes += size;
        }
        break;
    default: break;
    }
}

static void walk(const WlGxRegs *r, unsigned format, VertexWalk *w) {
    uint32_t lo = r->cp[0x50], hi = r->cp[0x60], a = r->cp[0x70 + format], b = r->cp[0x80 + format],
             c = r->cp[0x90 + format], n;

    for (n = 0; n < 9u; n++) {
        w->bytes += (lo >> n) & 1u; // (the matrix indices: a byte each, never indexed)
    }
    {
        uint32_t e = ((a & 1u) ? 3u : 2u) * comp_bytes(a >> 1);
        walk_attr(w, lo >> 9, e, 0, e, 1);
    }
    {
        bool nbt = (a >> 9) & 1u, three = nbt && ((a >> 31) & 1u);
        uint32_t comp = comp_bytes(a >> 10);
        // (the normal, binormal and tangent at one index, or three indices of a normal's size each)
        walk_attr(w, lo >> 11, (nbt ? 9u : 3u) * comp, 1, (three || !nbt ? 3u : 9u) * comp, three ? 3u : 1u);
    }
    walk_attr(w, lo >> 13, colour_bytes(a >> 14), 2, colour_bytes(a >> 14), 1);
    walk_attr(w, lo >> 15, colour_bytes(a >> 18), 3, colour_bytes(a >> 18), 1);
    {
        const uint32_t cnt_fmt[8] = {a >> 21, b, b >> 9, b >> 18, b >> 27, c >> 5, c >> 14, c >> 23};

        for (n = 0; n < 8u; n++) {
            uint32_t e = ((cnt_fmt[n] & 1u) ? 2u : 1u) * comp_bytes(cnt_fmt[n] >> 1);
            walk_attr(w, hi >> (2u * n), e, 4u + n, e, 1);
        }
    }
}

uint32_t wl_gx_regs_vertex_bytes(const WlGxRegs *r, unsigned format) {
    VertexWalk w = {0, 0, NULL};

    if (!vertex_known(r, format)) {
        return 0;
    }
    walk(r, format, &w);
    return w.bytes;
}

unsigned wl_gx_regs_index_fields(const WlGxRegs *r, unsigned format, WlGxIndexField out[16]) {
    VertexWalk w = {0, 0, out};

    if (!vertex_known(r, format)) {
        return 0;
    }
    walk(r, format, &w);
    return w.fields;
}

// ---- textures ---------------------------------------------------------------------------------------------------

uint32_t wl_gx_tex_level_bytes(unsigned gx_format, uint32_t w, uint32_t h) {
    uint32_t tw = 4, th = 4, tile = 32;

    switch (gx_format) {
    case 0:  // I4
    case 8:  // C4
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

static unsigned map_reg(unsigned map, unsigned k) {
    // (k: 0 mode0, 1 mode1, 2 image0, 3 image1, 4 image2, 5 image3, 6 TLUT; maps 4-7 from 0xA0)
    return (map < 4u ? 0x80u : 0xA0u) + 4u * k + (map & 3u);
}

uint32_t wl_gx_regs_texture_bytes(const WlGxRegs *r, unsigned map, uint32_t *address) {
    uint32_t mode0, mode1, image0, w, h, format, levels = 1, bytes = 0, l;
    unsigned minf;

    if (map >= 8u || !wl_gx_regs_bp_known(r, map_reg(map, 2)) || !wl_gx_regs_bp_known(r, map_reg(map, 5))) {
        return 0;
    }
    mode0 = r->bp[map_reg(map, 0)];
    mode1 = r->bp[map_reg(map, 1)];
    image0 = r->bp[map_reg(map, 2)];
    *address = (r->bp[map_reg(map, 5)] & 0xFFFFFFu) << 5;
    w = (image0 & 0x3FFu) + 1u;
    h = ((image0 >> 10) & 0x3FFu) + 1u;
    format = (image0 >> 20) & 15u;
    minf = (mode0 >> 5) & 7u;
    if (minf != 0u && minf != 4u) {
        // (a mipmap filter: the levels to the maximum LOD, a sixteenth a step, as far as the size goes)
        uint32_t most = 1, d = w > h ? w : h;

        while (d > 1u) {
            d >>= 1;
            most++;
        }
        levels = ((mode1 >> 8) & 0xFFu) / 16u + 1u;
        levels = levels > most ? most : levels;
    }
    for (l = 0; l < levels; l++) {
        uint32_t lw = w >> l, lh = h >> l;
        bytes += wl_gx_tex_level_bytes(format, lw ? lw : 1u, lh ? lh : 1u);
    }
    return bytes;
}

// ---- the parser -------------------------------------------------------------------------------------------------

void wl_gx_parser_init(WlGxParser *p, WlGxRegs *regs, const WlGxParseHooks *hooks) {
    memset(p, 0, sizeof *p);
    p->regs = regs;
    if (hooks != NULL) {
        p->hooks = *hooks;
    }
}

void wl_gx_parser_free(WlGxParser *p) {
    free(p->whole);
    p->whole = NULL;
    p->whole_cap = p->whole_n = 0;
}

void wl_gx_parser_resume(WlGxParser *p) {
    p->lost = false;
    p->in_primitive = false;
    p->part_n = p->part_need = 0;
}

// a command's bytes from its first (0: GX knows no such command; at least 5 for an XF load, known once 5 are in)
static uint32_t command_need(const uint8_t *c, uint32_t have) {
    switch (c[0]) {
    case 0x00:
    case 0x44:
    case 0x48: return 1;
    case 0x61: return 5;
    case 0x08: return 6;
    case 0x10: return have >= 5u ? 5u + 4u * (((be32(c + 1) >> 16) & 15u) + 1u) : 5u;
    case 0x20:
    case 0x28:
    case 0x30:
    case 0x38: return 5;
    case 0x40: return 9;
    default: return c[0] >= 0x80u && c[0] < 0xC0u ? 3u : 0u;
    }
}

static void xf_store(WlGxParser *p, uint32_t address, uint32_t v) {
    WlGxRegs *r = p->regs;

    if (address < WL_GX_XF_WORDS) {
        r->xf[address] = v;
        r->xf_known[address >> 5] |= 1u << (address & 31u);
    }
    if (p->hooks.xf != NULL) {
        p->hooks.xf(p->hooks.user, address, v);
    }
}

static void call_list(WlGxParser *p, uint32_t address, uint32_t size) {
    WlGxParser sub;
    uint8_t *bytes;

    p->lists++;
    if (p->hooks.read == NULL || p->depth >= 2u || size == 0u || size > (1u << 20)) {
        p->lists_unread++;
        return;
    }
    bytes = malloc(size);
    if (bytes == NULL || !p->hooks.read(p->hooks.user, address, bytes, size)) {
        free(bytes);
        p->lists_unread++;
        return;
    }
    wl_gx_parser_init(&sub, p->regs, &p->hooks);
    sub.depth = p->depth + 1u;
    (void)wl_gx_parser_feed(&sub, bytes, size);
    p->bad += sub.bad;
    p->unknown_size += sub.unknown_size;
    p->primitives += sub.primitives;
    p->vertices += sub.vertices;
    p->commands += sub.commands;
    wl_gx_parser_free(&sub);
    free(bytes);
}

static void primitive_done(WlGxParser *p) {
    unsigned k;

    p->in_primitive = false;
    if (p->hooks.indexed != NULL) {
        for (k = 0; k < p->fields; k++) {
            if (p->lo[k] != 0xFFFFFFFFu) {
                p->hooks.indexed(p->hooks.user, p->field[k].array, p->lo[k], p->hi[k], p->field[k].element);
            }
        }
    }
    if (p->hooks.primitive != NULL) {
        p->hooks.primitive(p->hooks.user, p->opcode, p->count, p->whole, p->vsize);
    }
}

// a whole vertex's indices taken (its bytes at v)
static void vertex_done(WlGxParser *p, const uint8_t *v) {
    unsigned k;

    for (k = 0; k < p->fields; k++) {
        const WlGxIndexField *f = &p->field[k];
        uint32_t i = f->size == 2u ? be16(v + f->offset) : v[f->offset];

        if (i == (f->size == 2u ? 0xFFFFu : 0xFFu)) {
            p->skipped_indices++; // (GX skips the vertex: GX.pdf 4.2 p14)
            continue;
        }
        p->lo[k] = i < p->lo[k] ? i : p->lo[k];
        p->hi[k] = i > p->hi[k] || p->hi[k] == 0xFFFFFFFFu ? i : p->hi[k];
    }
    if (p->hooks.primitive != NULL && p->whole != NULL) {
        memcpy(p->whole + p->whole_n, v, p->vsize);
        p->whole_n += p->vsize;
    }
}

static void primitive_begin(WlGxParser *p, const uint8_t *c) {
    unsigned format = c[0] & 7u, k;

    p->opcode = c[0];
    p->count = be16(c + 1);
    p->vsize = wl_gx_regs_vertex_bytes(p->regs, format);
    p->primitives++;
    if (p->vsize == 0u) {
        p->unknown_size++;
        p->lost = true;
        return;
    }
    if (p->vsize > sizeof p->vertex) {
        p->bad++;
        p->lost = true;
        return;
    }
    p->fields = p->hooks.indexed != NULL ? wl_gx_regs_index_fields(p->regs, format, p->field) : 0u;
    for (k = 0; k < p->fields; k++) {
        p->lo[k] = 0xFFFFFFFFu;
        p->hi[k] = 0xFFFFFFFFu;
    }
    p->whole_n = 0;
    if (p->hooks.primitive != NULL) {
        uint32_t need = p->count * p->vsize;

        if (need > p->whole_cap) {
            uint8_t *grown = realloc(p->whole, need);
            if (grown == NULL) {
                p->lost = true;
                return;
            }
            p->whole = grown;
            p->whole_cap = need;
        }
    }
    if (p->hooks.command != NULL) {
        p->hooks.command(p->hooks.user, p->opcode, p->count, p->vsize);
    }
    p->vertices += p->count;
    p->left = p->count;
    p->vfill = 0;
    p->in_primitive = true;
    if (p->left == 0u) {
        primitive_done(p);
    }
}

// a whole command (not a primitive's vertices)
static void command(WlGxParser *p, const uint8_t *c) {
    WlGxRegs *r = p->regs;
    uint32_t i;

    p->commands++;
    switch (c[0]) {
    case 0x61: {
        uint32_t reg = c[1], v = be32(c + 1) & 0xFFFFFFu, old = r->bp[reg], mask = r->bp_mask;

        r->bp_mask = 0xFFFFFFu;
        if (reg == 0xFEu) {
            r->bp_mask = v;
        }
        if (mask != 0xFFFFFFu) {
            v = (old & ~mask) | (v & mask);
        }
        r->bp[reg] = v;
        r->bp_known[reg >> 5] |= 1u << (reg & 31u);
        if (reg >= 0xE0u && reg < 0xE8u) {
            if ((v >> 23) & 1u) {
                r->tev_konst[reg - 0xE0u] = v;
            } else {
                r->tev_reg[reg - 0xE0u] = v;
            }
        }
        if (p->hooks.bp != NULL) {
            p->hooks.bp(p->hooks.user, reg, old, v);
        }
        break;
    }
    case 0x08: {
        uint32_t reg = c[1], v = be32(c + 2);

        r->cp[reg] = v;
        r->cp_known[reg >> 5] |= 1u << (reg & 31u);
        if (p->hooks.cp != NULL) {
            p->hooks.cp(p->hooks.user, reg, v);
        }
        break;
    }
    case 0x10: {
        uint32_t head = be32(c + 1), address = head & 0xFFFFu, n = ((head >> 16) & 15u) + 1u;

        for (i = 0; i < n; i++) {
            xf_store(p, address + i, be32(c + 5u + 4u * i));
        }
        break;
    }
    case 0x20:
    case 0x28:
    case 0x30:
    case 0x38: {
        // (an indexed XF load: from array 12 + (op - 0x20) / 8 at the index, `n` words to the address)
        uint32_t w = be32(c + 1), index = w >> 16, n = ((w >> 12) & 15u) + 1u, address = w & 0xFFFu;
        unsigned array = 12u + ((c[0] - 0x20u) >> 3);
        uint32_t at = r->cp[0xA0u + array] + index * (r->cp[0xB0u + array] & 0xFFFu);
        uint8_t words[64];

        if (p->hooks.indexed != NULL) {
            p->hooks.indexed(p->hooks.user, array, index, index, n * 4u);
        }
        if (p->hooks.read == NULL || !p->hooks.read(p->hooks.user, at, words, n * 4u)) {
            p->xf_indexed_unread++;
            break;
        }
        for (i = 0; i < n; i++) {
            xf_store(p, address + i, be32(words + 4u * i));
        }
        break;
    }
    case 0x40: {
        uint32_t address = be32(c + 1), size = be32(c + 5);

        if (p->hooks.command != NULL) {
            p->hooks.command(p->hooks.user, 0x40, address, size);
        }
        call_list(p, address, size);
        break;
    }
    case 0x48:
        if (p->hooks.command != NULL) {
            p->hooks.command(p->hooks.user, 0x48, 0, 0);
        }
        break;
    default: break;
    }
}

bool wl_gx_parser_feed(WlGxParser *p, const uint8_t *b, uint32_t n) {
    uint32_t at = 0;

    if (p->lost) {
        return false;
    }
    p->bytes += n;
    while (at < n) {
        if (p->in_primitive) {
            // (the vertices: whole ones in place, a cut one through the vertex buffer)
            if (p->vfill == 0u && p->fields == 0u && p->hooks.primitive == NULL) {
                uint32_t whole = (n - at) / p->vsize;

                whole = whole > p->left ? p->left : whole;
                at += whole * p->vsize;
                p->left -= whole;
            } else {
                while (p->left != 0u && p->vfill == 0u && n - at >= p->vsize) {
                    vertex_done(p, b + at);
                    at += p->vsize;
                    p->left--;
                }
            }
            if (p->left != 0u && at < n) {
                uint32_t take = p->vsize - p->vfill;

                take = take > n - at ? n - at : take;
                memcpy(p->vertex + p->vfill, b + at, take);
                p->vfill += take;
                at += take;
                if (p->vfill == p->vsize) {
                    p->vfill = 0;
                    vertex_done(p, p->vertex);
                    p->left--;
                }
            }
            if (p->left == 0u) {
                primitive_done(p);
            }
            continue;
        }
        if (p->part_n == 0u) {
            uint32_t need = command_need(b + at, n - at);

            if (need == 0u) {
                p->bad++;
                p->lost = true;
                return false;
            }
            if (n - at >= need && (b[at] != 0x10u || n - at >= 5u)) {
                need = command_need(b + at, n - at);
                if (n - at >= need) {
                    if (b[at] >= 0x80u) {
                        primitive_begin(p, b + at);
                    } else {
                        command(p, b + at);
                    }
                    at += need;
                    if (p->lost) {
                        return false;
                    }
                    continue;
                }
            }
        }
        // (a command cut by the piece's end: its bytes gathered)
        p->part[p->part_n++] = b[at++];
        p->part_need = command_need(p->part, p->part_n);
        if (p->part_need == 0u) {
            p->bad++;
            p->lost = true;
            return false;
        }
        if (p->part_n == p->part_need) {
            p->part_n = 0;
            if (p->part[0] >= 0x80u) {
                primitive_begin(p, p->part);
            } else {
                command(p, p->part);
            }
            if (p->lost) {
                return false;
            }
        }
    }
    return !p->lost;
}

// ---- the recorder -----------------------------------------------------------------------------------------------

static uint32_t hash_words(uint32_t h, const uint8_t *b, uint32_t n) {
    uint32_t i;

    for (i = 0; i + 4u <= n; i += 4u) {
        uint32_t w;
        memcpy(&w, b + i, 4);
        h = (h ^ w) * 0x01000193u;
        h ^= h >> 15;
    }
    for (; i < n; i++) {
        h = (h ^ b[i]) * 0x01000193u;
    }
    return h;
}

static WlResult put(WlGxRecorder *rec, const void *data, uint32_t bytes) {
    WlResult r;

    if (rec->error != WL_OK) {
        return rec->error;
    }
    r = rec->sink.write(rec->sink.user, data, bytes);
    if (r != WL_OK) {
        rec->error = r;
        rec->recording = false;
    }
    return r;
}

static WlResult put_head(WlGxRecorder *rec, char tag, uint32_t bytes) {
    uint8_t h[5];

    h[0] = (uint8_t)tag;
    put32(h + 1, bytes);
    return put(rec, h, 5);
}

WlResult wl_gx_recorder_put(WlGxRecorder *rec, char tag, const void *a, uint32_t a_bytes, const void *b,
                            uint32_t b_bytes) {
    if (put_head(rec, tag, a_bytes + b_bytes) != WL_OK || (a_bytes != 0u && put(rec, a, a_bytes) != WL_OK) ||
        (b_bytes != 0u && put(rec, b, b_bytes) != WL_OK)) {
        return rec->error;
    }
    return WL_OK;
}

// the range's hash, read in pieces (false: not readable)
static bool range_hash(WlGxRecorder *rec, uint32_t address, uint32_t bytes, uint32_t *hash) {
    uint32_t h = 0x811C9DC5u, done = 0;

    while (done < bytes) {
        uint32_t take = bytes - done > sizeof rec->piece ? (uint32_t)sizeof rec->piece : bytes - done;

        if (!rec->read(rec->read_user, address + done, rec->piece, take)) {
            return false;
        }
        h = hash_words(h, rec->piece, take);
        done += take;
    }
    *hash = h;
    return true;
}

// an 'M' record of the range, its hash as written (false: its first piece was not readable, nothing written)
static bool range_write(WlGxRecorder *rec, uint32_t address, uint32_t bytes, uint32_t *hash) {
    uint32_t h = 0x811C9DC5u, done = 0;
    uint8_t a[4];

    while (done < bytes) {
        uint32_t take = bytes - done > sizeof rec->piece ? (uint32_t)sizeof rec->piece : bytes - done;

        if (!rec->read(rec->read_user, address + done, rec->piece, take)) {
            if (done == 0u) {
                return false;
            }
            memset(rec->piece, 0, take); // (memory's end inside the range: zeros, the record whole)
        }
        if (done == 0u) {
            put32(a, address);
            if (put_head(rec, 'M', 4u + bytes) != WL_OK || put(rec, a, 4) != WL_OK) {
                return false;
            }
        }
        h = hash_words(h, rec->piece, take);
        if (put(rec, rec->piece, take) != WL_OK) {
            return false;
        }
        done += take;
    }
    *hash = h;
    rec->stats.memory_records++;
    rec->stats.memory_bytes += bytes;
    return true;
}

static void remember(WlGxRecorder *rec, uint32_t address, uint32_t bytes) {
    unsigned i;
    uint32_t hash;

    if (!rec->recording || bytes == 0u) {
        return;
    }
    if (bytes > WL_GX_RECORD_RANGE_MAX) {
        rec->stats.too_large++;
        return;
    }
    for (i = 0; i < rec->copies; i++) {
        if (address < rec->copy[i].end && rec->copy[i].start < address + bytes) {
            rec->stats.copy_skipped++; // (the frame's own copy wrote it: the player's copy has its bytes)
            return;
        }
    }
    for (i = rec->seen_n; i-- > 0;) {
        if (rec->seen[i].address == address && rec->seen[i].bytes == bytes) {
            if (!range_hash(rec, address, bytes, &hash)) {
                rec->stats.unreadable++;
                return;
            }
            if (hash == rec->seen[i].hash) {
                rec->stats.memory_same++;
                return;
            }
            if (range_write(rec, address, bytes, &hash)) {
                rec->seen[i].hash = hash;
                rec->stats.memory_again++;
            }
            return;
        }
    }
    if (!range_write(rec, address, bytes, &hash)) {
        rec->stats.unreadable += rec->error == WL_OK ? 1u : 0u;
        return;
    }
    if (rec->seen_n < WL_GX_RECORD_SEEN) {
        rec->seen[rec->seen_n].address = address;
        rec->seen[rec->seen_n].bytes = bytes;
        rec->seen[rec->seen_n].hash = hash;
        rec->seen_n++;
    }
}

static void on_indexed(void *user, unsigned array, uint32_t lo, uint32_t hi, uint32_t element) {
    WlGxRecorder *rec = user;
    uint32_t base = rec->regs.cp[0xA0u + array] & 0x3FFFFFFFu, stride = rec->regs.cp[0xB0u + array] & 0xFFFu;

    remember(rec, base + lo * stride, (hi - lo) * stride + element);
}

// the maps a draw reads: each enabled TEV stage's (and indirect stage's) of GEN_MODE's counts
static void draw_textures(WlGxRecorder *rec) {
    const WlGxRegs *r = &rec->regs;
    uint32_t genmode = r->bp[0], stages = ((genmode >> 10) & 15u) + 1u, ind = (genmode >> 16) & 7u, s;
    uint32_t maps = 0, address, bytes;
    unsigned m;

    for (s = 0; s < stages; s++) {
        uint32_t t = r->bp[0x28u + s / 2u] >> ((s & 1u) ? 12u : 0u);

        if ((t >> 6) & 1u) {
            maps |= 1u << (t & 7u);
        }
    }
    for (s = 0; s < ind; s++) {
        maps |= 1u << ((r->bp[0x27] >> (6u * s)) & 7u);
    }
    for (m = 0; m < 8u; m++) {
        if ((maps >> m) & 1u) {
            bytes = wl_gx_regs_texture_bytes(r, m, &address);
            remember(rec, address, bytes);
        }
    }
}

static void on_command(void *user, uint8_t opcode, uint32_t a, uint32_t b) {
    WlGxRecorder *rec = user;

    if (opcode >= 0x80u) {
        draw_textures(rec);
    } else if (opcode == 0x40u) {
        remember(rec, a, b);
    }
}

static bool on_read(void *user, uint32_t address, void *dst, uint32_t bytes) {
    WlGxRecorder *rec = user;

    return rec->read != NULL && rec->read(rec->read_user, address, dst, bytes);
}

static void tlut_seen(WlGxRecorder *rec, uint32_t tmem, uint32_t bytes, uint32_t address) {
    unsigned i, k = 0;

    // (a load covers what it overwrites: the loads it overlaps forgotten)
    for (i = 0; i < rec->tluts; i++) {
        uint32_t s = rec->tlut[i].tmem * 512u, e = s + rec->tlut[i].bytes;

        if (!(s < tmem * 512u + bytes && tmem * 512u < e)) {
            rec->tlut[k++] = rec->tlut[i];
        }
    }
    rec->tluts = k;
    if (rec->tluts == WL_GX_RECORD_TLUTS) {
        memmove(&rec->tlut[0], &rec->tlut[1], (WL_GX_RECORD_TLUTS - 1u) * sizeof rec->tlut[0]);
        rec->tluts--;
    }
    rec->tlut[rec->tluts].tmem = (uint16_t)tmem;
    rec->tlut[rec->tluts].bytes = bytes;
    rec->tlut[rec->tluts].address = address;
    // (the bytes as the load reads them, kept: the memory may hold something else by a later frame's start)
    rec->tlut[rec->tluts].kept = bytes != 0u && bytes <= WL_GX_RECORD_TLUT_BYTES && rec->read != NULL &&
                                 rec->read(rec->read_user, address, rec->tlut[rec->tluts].data, bytes);
    rec->tluts++;
}

static void on_bp(void *user, uint32_t reg, uint32_t old, uint32_t v) {
    WlGxRecorder *rec = user;
    const WlGxRegs *r = &rec->regs;

    (void)old;
    if (reg == 0x65u) {
        // (a TLUT load: BP 0x64's address, `count` x 16 entries of 2 bytes to TMEM offset x 512)
        uint32_t address = (r->bp[0x64] & 0xFFFFFFu) << 5, bytes = ((v >> 10) & 0x7FFu) * 32u;

        tlut_seen(rec, v & 0x3FFu, bytes, address);
        remember(rec, address, bytes);
    } else if (reg == 0x52u && !((v >> 14) & 1u) && rec->recording) {
        // (an EFB copy to a texture: the bytes its rectangle, format and stride write, gx_rules.c's copy_execute)
        static const uint8_t bits[16] = {4, 8, 8, 16, 16, 16, 32, 8, 8, 8, 8, 16, 16, 0, 0, 0};
        uint32_t wh = r->bp[0x4A], w = (wh & 0x3FFu) + 1u, h = ((wh >> 10) & 0x3FFu) + 1u;
        uint32_t format = ((v >> 4) & 7u) | (v & 8u), bpp = bits[format] ? bits[format] : 32u;
        bool half = (v >> 9) & 1u;
        uint32_t ow = half ? (w > 1u ? w / 2u : 1u) : w, oh = half ? (h > 1u ? h / 2u : 1u) : h;
        uint32_t tw = bpp == 4u || bpp == 8u ? 8u : 4u, th = bpp == 4u ? 8u : 4u;
        uint32_t need = (ow + tw - 1u) / tw * (bpp == 32u ? 2u : 1u), stride = r->bp[0x4D] & 0x3FFu;
        uint32_t start = (r->bp[0x4B] & 0xFFFFFFu) << 5, bytes = (stride > need ? stride : need) * 32u * ((oh + th - 1u) / th);

        if (rec->copies == WL_GX_RECORD_COPIES) {
            memmove(&rec->copy[0], &rec->copy[1], (WL_GX_RECORD_COPIES - 1u) * sizeof rec->copy[0]);
            rec->copies--;
        }
        rec->copy[rec->copies].start = start;
        rec->copy[rec->copies].end = start + bytes;
        rec->copies++;
    }
}

void wl_gx_recorder_init(WlGxRecorder *rec, bool (*read)(void *user, uint32_t address, void *dst, uint32_t bytes),
                         void *user) {
    WlGxParseHooks hooks;

    memset(rec, 0, sizeof *rec);
    rec->read = read;
    rec->read_user = user;
    wl_gx_regs_init(&rec->regs);
    memset(&hooks, 0, sizeof hooks);
    hooks.user = rec;
    hooks.bp = on_bp;
    hooks.indexed = on_indexed;
    hooks.command = on_command;
    hooks.read = on_read;
    wl_gx_parser_init(&rec->parser, &rec->regs, &hooks);
}

bool wl_gx_recorder_lost(const WlGxRecorder *rec) {
    return rec->parser.lost;
}

bool wl_gx_recorder_feed(WlGxRecorder *rec, const uint8_t *b, uint32_t n) {
    bool ok;

    if (!rec->recording) {
        // (the shadow: the indexed attributes' ranges are not wanted, nor the textures)
        void (*indexed)(void *, unsigned, uint32_t, uint32_t, uint32_t) = rec->parser.hooks.indexed;

        rec->parser.hooks.indexed = NULL;
        rec->parser.hooks.command = NULL;
        ok = wl_gx_parser_feed(&rec->parser, b, n);
        rec->parser.hooks.indexed = indexed;
        rec->parser.hooks.command = on_command;
        return ok;
    }
    ok = wl_gx_parser_feed(&rec->parser, b, n); // (the memory read first: its records come before the bytes)
    if (n != 0u && rec->recording) {
        (void)wl_gx_recorder_put(rec, 'C', b, n, NULL, 0);
        rec->stats.command_bytes += n;
    }
    return ok;
}

WlResult wl_gx_recorder_begin(WlGxRecorder *rec, const WlGxRecordSink *sink, const char *info) {
    uint8_t head[12], n[4];
    uint32_t i;

    if (rec->recording || sink == NULL || sink->write == NULL || rec->read == NULL) {
        return WL_ERR_STATE;
    }
    if (rec->parser.lost) {
        return WL_ERR_STATE;
    }
    rec->sink = *sink;
    rec->error = WL_OK;
    memset(&rec->stats, 0, sizeof rec->stats);
    rec->seen_n = 0;
    rec->copies = 0;
    memcpy(head, "WLGXFIFO", 8);
    put32(head + 8, WL_GX_RECORD_VERSION);
    if (put(rec, head, sizeof head) != WL_OK) {
        return rec->error;
    }
    if (info != NULL && wl_gx_recorder_put(rec, 'I', info, (uint32_t)strlen(info), NULL, 0) != WL_OK) {
        return rec->error;
    }
    {
        // ('S': the counts and words, then the known bits; the words little-endian as the file's numbers)
        uint32_t bytes = 4u + 256u * 4u + 4u + 256u * 4u + 4u + WL_GX_XF_WORDS * 4u + (8u + 8u + WL_GX_XF_KNOWN_WORDS) * 4u + 64u;
        const uint32_t *parts[8] = {rec->regs.bp,       rec->regs.cp,       rec->regs.xf,      rec->regs.bp_known,
                                    rec->regs.cp_known, rec->regs.xf_known, rec->regs.tev_reg, rec->regs.tev_konst};
        const uint32_t counts[8] = {256u, 256u, WL_GX_XF_WORDS, 8u, 8u, WL_GX_XF_KNOWN_WORDS, 8u, 8u};

        if (put_head(rec, 'S', bytes) != WL_OK) {
            return rec->error;
        }
        for (i = 0; i < 8u; i++) {
            uint32_t k, at = 0;

            if (i < 3u) {
                put32(n, counts[i]);
                if (put(rec, n, 4) != WL_OK) {
                    return rec->error;
                }
            }
            for (k = 0; k < counts[i]; k++) {
                put32(rec->piece + at, parts[i][k]);
                at += 4u;
                if (at == sizeof rec->piece || k + 1u == counts[i]) {
                    if (put(rec, rec->piece, at) != WL_OK) {
                        return rec->error;
                    }
                    at = 0;
                }
            }
        }
    }
    for (i = 0; i < rec->tluts; i++) {
        // ('T': the TMEM a load wrote before the frame, the bytes it read when they were kept, else its memory now)
        uint32_t bytes = rec->tlut[i].bytes, done = 0;

        if (bytes == 0u || bytes > 0x8000u) {
            continue;
        }
        put32(n, rec->tlut[i].tmem | (rec->tlut[i].kept ? WL_GX_RECORD_TLUT_LOADED : 0u));
        if (put_head(rec, 'T', 4u + bytes) != WL_OK || put(rec, n, 4) != WL_OK) {
            return rec->error;
        }
        if (rec->tlut[i].kept) {
            if (put(rec, rec->tlut[i].data, bytes) != WL_OK) {
                return rec->error;
            }
            rec->stats.tluts++;
            rec->stats.tluts_kept++;
            continue;
        }
        while (done < bytes) {
            uint32_t take = bytes - done > sizeof rec->piece ? (uint32_t)sizeof rec->piece : bytes - done;

            if (!rec->read(rec->read_user, rec->tlut[i].address + done, rec->piece, take)) {
                memset(rec->piece, 0, take);
            }
            if (put(rec, rec->piece, take) != WL_OK) {
                return rec->error;
            }
            done += take;
        }
        rec->stats.tluts++;
    }
    rec->recording = true;
    return WL_OK;
}

WlResult wl_gx_recorder_end(WlGxRecorder *rec) {
    uint8_t e[24];

    if (!rec->recording) {
        return rec->error != WL_OK ? rec->error : WL_ERR_STATE;
    }
    rec->recording = false;
    put32(e, (uint32_t)rec->stats.command_bytes);
    put32(e + 4, rec->stats.memory_records);
    put32(e + 8, (uint32_t)rec->stats.memory_bytes);
    put32(e + 12, rec->stats.copy_skipped);
    put32(e + 16, rec->stats.unreadable);
    put32(e + 20, rec->parser.bad);
    return wl_gx_recorder_put(rec, 'E', e, sizeof e, NULL, 0);
}

// ---- the console's picture ----------------------------------------------------------------------------------------

static bool line_filled(const uint8_t *b) {
    for (unsigned i = 0; i < 32u; i += 4u) {
        if (memcmp(b + i, WL_GX_PICTURE_FILL, 4) != 0) {
            return false;
        }
    }
    return true;
}

// GX's RGBA8 opaque black tile (AR pairs: A 0xFF, R 0; then GB pairs 0), as wl_gx_shot_done's bars
static bool tile_black(const uint8_t *t) {
    for (unsigned i = 0; i < 64u; i++) {
        if (t[i] != (i < 32u && (i & 1u) == 0u ? 0xFFu : 0u)) {
            return false;
        }
    }
    return true;
}

uint32_t wl_gx_picture_band_check(const uint8_t *band, uint32_t bytes, uint32_t rows, uint32_t copy_w, uint32_t width,
                                  uint32_t left, bool filled) {
    uint32_t trows = (rows + 3u) / 4u, ctiles = (copy_w + 3u) / 4u, wtiles = (width + 3u) / 4u, ltiles = left / 4u;
    uint32_t copied = ctiles * trows * 64u, wide = wtiles * trows * 64u, flags = 0, at, to = copied;

    if (band == NULL || copy_w == 0u || rows == 0u || copied > bytes) {
        return 0;
    }
    if (copy_w < width && ltiles + ctiles <= wtiles && wide <= bytes) {
        // (widened: every tile row's bars black. A narrow band whose tiles there are opaque black, a black picture,
        // reads as widened too; with the fill, the line past the narrow copy must have changed as well)
        bool bars = !filled || !line_filled(band + copied);
        for (uint32_t r = 0; r < trows && bars; r++) {
            const uint8_t *row = band + (size_t)r * wtiles * 64u;
            for (uint32_t t = 0; t < wtiles && bars; t++) {
                bars = (t >= ltiles && t < ltiles + ctiles) || tile_black(row + (size_t)t * 64u);
            }
        }
        if (bars) {
            flags |= WL_GX_PICTURE_WIDENED;
            to = wide; // (the picture's tiles moved into the wide rows)
        }
    }
    if (!filled) {
        return flags;
    }
    for (at = 0; at + 32u <= to; at += 32u) {
        if (line_filled(band + at)) {
            flags |= WL_GX_PICTURE_NOT_WRITTEN;
            break;
        }
    }
    for (at = to; at + 32u <= bytes; at += 32u) {
        if (!line_filled(band + at)) {
            flags |= WL_GX_PICTURE_OVERWRITTEN;
            break;
        }
    }
    return flags;
}

const char *wl_gx_picture_flags_text(uint32_t flags, char *buf, size_t size) {
    static const char *const names[] = {"bands not copied", "bands not written (the fill left)",
                                        "bytes past a copy written (another writer)", "bands of unequal widths",
                                        "the shot taken in another frame",
                                        "widened in place to the framebuffer's width"};
    size_t n = 0;

    if (size == 0u) {
        return buf;
    }
    buf[0] = '\0';
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
        if ((flags >> i) & 1u) {
            int k = snprintf(buf + n, size - n, "%s%s", n != 0u ? ", " : "", names[i]);
            if (k < 0 || (size_t)k >= size - n) {
                break;
            }
            n += (size_t)k;
        }
    }
    if (n == 0u) {
        snprintf(buf, size, "none");
    }
    return buf;
}
