// SPDX-License-Identifier: MIT
// The GX recording (gx_record.h) on synthetic streams: the shadow learns the registers (BP's mask included), a
// recording writes the snapshot, the commands as fed and the memory they read before them (the indexed arrays from
// their smallest to their largest index, a draw's texture, a TLUT load), skips what the frame's own EFB copy wrote,
// writes an unchanged range once, and reads the same whether the bytes come whole or a few at a time.
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/platform/gx_record.h"

static uint8_t g_b[1024];
static uint32_t g_n;
static uint8_t g_mem[0x8000];

static void put8(uint32_t v) {
    g_b[g_n++] = (uint8_t)v;
}
static void put16(uint32_t v) {
    put8(v >> 8);
    put8(v);
}
static void put32(uint32_t v) {
    put16(v >> 16);
    put16(v);
}
static void bp(uint32_t reg, uint32_t v) {
    put8(0x61);
    put32(reg << 24 | (v & 0xFFFFFFu));
}
static void cp(uint32_t reg, uint32_t v) {
    put8(0x08);
    put8(reg);
    put32(v);
}
static void xf(uint32_t address, uint32_t v) {
    put8(0x10);
    put32(address);
    put32(v);
}

static bool mem_read(void *user, uint32_t address, void *dst, uint32_t bytes) {
    (void)user;
    if (address > sizeof g_mem || bytes > sizeof g_mem - address) {
        return false;
    }
    memcpy(dst, g_mem + address, bytes);
    return true;
}

static uint8_t *g_file;
static uint32_t g_file_n, g_file_cap;

static WlResult file_write(void *user, const void *data, uint32_t bytes) {
    (void)user;
    if (g_file_n + bytes > g_file_cap) {
        g_file_cap = (g_file_n + bytes) * 2u;
        g_file = realloc(g_file, g_file_cap);
    }
    memcpy(g_file + g_file_n, data, bytes);
    g_file_n += bytes;
    return WL_OK;
}

// the state: positions direct (three floats), colour 0 by a 16-bit index, coordinate 0 by an 8-bit one; a TEV
// stage reading map 0, an 8x8 RGBA8 texture at 0x3000
static void state(void) {
    cp(0x50, 1u << 9 | 3u << 13);       // POS direct, CLR0 index16
    cp(0x60, 2u);                       // TEX0 index8
    cp(0x70, 1u | 4u << 1 | 5u << 14 | 1u << 21 | 4u << 22 | 1u << 30); // XYZ f32, RGBA8888, ST f32
    cp(0x80, 1u << 31);
    cp(0x90, 0);
    cp(0xA2, 0x1000);
    cp(0xB2, 4);
    cp(0xA4, 0x2000);
    cp(0xB4, 8);
    bp(0x00, 1u << 4 | 1u);            // a colour, a coordinate, one stage
    bp(0x28, 1u << 6);                 // stage 0: map 0, coordinate 0
    bp(0x80, 4u << 5);                 // linear, no mipmap
    bp(0x88, 7u | 7u << 10 | 6u << 20); // 8x8 RGBA8
    bp(0x94, 0x3000u >> 5);
    xf(0x1008, 0x11);
}

static void triangle(uint16_t c0, uint16_t c1, uint16_t c2, uint8_t t0, uint8_t t1, uint8_t t2) {
    const uint16_t c[3] = {c0, c1, c2};
    const uint8_t t[3] = {t0, t1, t2};

    put8(0x90);
    put16(3);
    for (unsigned v = 0; v < 3; v++) {
        put32(0x3F800000u);
        put32(0);
        put32(0);
        put16(c[v]);
        put8(t[v]);
    }
}

typedef struct {
    char tag;
    uint32_t address, bytes, at;
} Rec;

static unsigned records(Rec *out, unsigned most) {
    uint32_t at = 12;
    unsigned n = 0;

    while (at + 5u <= g_file_n && n < most) {
        out[n].tag = (char)g_file[at];
        out[n].bytes = wl_rd_le32(g_file + at + 1);
        out[n].at = at + 5u;
        out[n].address = out[n].bytes >= 4u ? wl_rd_le32(g_file + at + 5) : 0u;
        at += 5u + out[n].bytes;
        n++;
    }
    return n;
}

static unsigned find(const Rec *r, unsigned n, char tag, uint32_t address) {
    for (unsigned i = 0; i < n; i++) {
        if (r[i].tag == tag && r[i].address == address) {
            return i;
        }
    }
    return n;
}

static void feed(WlGxRecorder *rec, const uint8_t *b, uint32_t n, uint32_t piece) {
    for (uint32_t at = 0; at < n;) {
        uint32_t take = piece == 0u ? n - at : (at * 7u + piece) % piece + 1u;

        take = take > n - at ? n - at : take;
        wl_gx_recorder_feed(rec, b + at, take);
        at += take;
    }
}

static WlGxRecorder g_rec;

static enum greatest_test_res record_once(uint32_t piece) {
    WlGxRecordSink sink = {NULL, file_write};
    static Rec r[4096];
    unsigned n, i;
    uint32_t c_bytes = 0, shadow;
    uint8_t tlut_loaded[32];

    for (i = 0; i < sizeof g_mem; i++) {
        g_mem[i] = (uint8_t)(i * 13u + 1u);
    }
    g_file_n = 0;
    wl_gx_recorder_init(&g_rec, mem_read, NULL);
    // the shadow: the state, a TLUT load (32 bytes at 0x4000 to TMEM offset 16), a masked write
    g_n = 0;
    state();
    bp(0x64, 0x4000u >> 5);
    bp(0x65, 16u | 1u << 10);
    bp(0xFE, 0x00000F);
    bp(0x80, 0xFFFFF5u); // (only the wrap bits land: the filter kept)
    shadow = g_n;
    feed(&g_rec, g_b, g_n, piece);
    ASSERT_FALSE(wl_gx_recorder_lost(&g_rec));
    ASSERT_EQ_FMT(4u << 5 | 5u, g_rec.regs.bp[0x80], "0x%x");
    ASSERT(wl_gx_regs_xf_known(&g_rec.regs, 0x1008));
    ASSERT_EQ(0u, g_file_n);
    // (the TLUT's memory used for something else before the recorded frame: the recording holds what the load read)
    memcpy(tlut_loaded, g_mem + 0x4000, sizeof tlut_loaded);
    memset(g_mem + 0x4000, 0xA5, sizeof tlut_loaded);
    // the recording: two triangles reading colours 2..5 and coordinates 1..7, an EFB copy to 0x5000 and a draw
    // whose texture is there
    ASSERT_EQ(WL_OK, wl_gx_recorder_begin(&g_rec, &sink, "frame 1\n"));
    g_n = 0;
    triangle(2, 5, 3, 1, 1, 7);
    triangle(2, 5, 3, 1, 1, 7); // (the same memory: not written again)
    bp(0x49, 0);
    bp(0x4A, 7u | 7u << 10);
    bp(0x4B, 0x5000u >> 5);
    bp(0x4D, 2);
    bp(0x52, 6u << 4); // (RGBA8 to a texture)
    bp(0x94, 0x5000u >> 5);
    triangle(0, 0, 0, 0, 0, 0);
    feed(&g_rec, g_b, g_n, piece);
    ASSERT_EQ(WL_OK, wl_gx_recorder_end(&g_rec));
    ASSERT_FALSE(wl_gx_recorder_lost(&g_rec));

    ASSERT_EQ(0, memcmp(g_file, "WLGXFIFO\x01\0\0\0", 12));
    n = records(r, 4096);
    ASSERT_EQ('I', r[0].tag);
    ASSERT_EQ('S', r[1].tag);
    // the snapshot: BP 0x80 as the masked write left it
    ASSERT_EQ_FMT(4u << 5 | 5u, wl_rd_le32(g_file + r[1].at + 4u + 0x80u * 4u), "0x%x");
    // the TLUT the shadow saw, at its TMEM offset, as the load read it (flagged so)
    i = find(r, n, 'T', 16u | WL_GX_RECORD_TLUT_LOADED);
    ASSERT(i < n);
    ASSERT_EQ(4u + 32u, r[i].bytes);
    ASSERT_EQ(0, memcmp(g_file + r[i].at + 4u, tlut_loaded, 32));
    ASSERT_EQ(1u, g_rec.stats.tluts);
    ASSERT_EQ(1u, g_rec.stats.tluts_kept);
    // colours 2..5 (16-bit index, 4-byte stride and element), coordinates 1..7 (8-byte stride and element), the
    // texture's 256 bytes, each once, before the commands that read them
    i = find(r, n, 'M', 0x1008);
    ASSERT(i < n);
    ASSERT_EQ(4u + 16u, r[i].bytes);
    ASSERT_EQ(0, memcmp(g_file + r[i].at + 4u, g_mem + 0x1008, 16));
    ASSERT(find(r, n, 'M', 0x2008) < n);
    ASSERT_EQ(4u + 56u, r[find(r, n, 'M', 0x2008)].bytes);
    ASSERT(find(r, n, 'M', 0x3000) < n);
    ASSERT_EQ(4u + 256u, r[find(r, n, 'M', 0x3000)].bytes);
    ASSERT_EQ(find(r, n, 'M', 0x5000), n); // (the copy's own)
    ASSERT_EQ(1u, g_rec.stats.copy_skipped);
    ASSERT_EQ(3u, g_rec.stats.memory_same); // (the second triangle's three ranges)
    // the third triangle's colour 0 and coordinate 0
    ASSERT(find(r, n, 'M', 0x1000) < n);
    ASSERT(find(r, n, 'M', 0x2000) < n);
    // the commands as fed, whole
    {
        uint8_t *all = malloc(g_n);
        for (i = 0; i < n; i++) {
            if (r[i].tag == 'C') {
                memcpy(all + c_bytes, g_file + r[i].at, r[i].bytes);
                c_bytes += r[i].bytes;
            }
        }
        ASSERT_EQ(g_n, c_bytes);
        ASSERT_EQ(0, memcmp(all, g_b, g_n));
        free(all);
    }
    ASSERT_EQ('E', r[n - 1u].tag);
    (void)shadow;
    PASS();
}

TEST whole_pieces(void) {
    CHECK_CALL(record_once(0));
    PASS();
}

TEST cut_pieces(void) {
    CHECK_CALL(record_once(3));
    CHECK_CALL(record_once(7));
    PASS();
}

TEST unknown_command_is_lost(void) {
    static const uint8_t bad[3] = {0x61, 0x00, 0x07};
    static const uint8_t worse[1] = {0x05};

    wl_gx_recorder_init(&g_rec, mem_read, NULL);
    ASSERT(wl_gx_recorder_feed(&g_rec, bad, sizeof bad));
    ASSERT(wl_gx_recorder_feed(&g_rec, worse, 0)); // (the BP load still owes two bytes: not lost yet)
    ASSERT_FALSE(wl_gx_recorder_lost(&g_rec));
    {
        static const uint8_t rest[3] = {0x00, 0x01, 0x05};
        ASSERT_FALSE(wl_gx_recorder_feed(&g_rec, rest, sizeof rest));
    }
    ASSERT(wl_gx_recorder_lost(&g_rec));
    ASSERT_EQ(1u, g_rec.parser.bad);
    PASS();
}

TEST vertex_bytes_and_fields(void) {
    WlGxRegs r;
    WlGxIndexField f[16];

    wl_gx_regs_init(&r);
    g_n = 0;
    ASSERT_EQ(0u, wl_gx_regs_vertex_bytes(&r, 0));
    {
        WlGxParser p;
        wl_gx_parser_init(&p, &r, NULL);
        state();
        ASSERT(wl_gx_parser_feed(&p, g_b, g_n));
        wl_gx_parser_free(&p);
    }
    ASSERT_EQ(15u, wl_gx_regs_vertex_bytes(&r, 0));
    ASSERT_EQ(2u, wl_gx_regs_index_fields(&r, 0, f));
    ASSERT_EQ(12u, f[0].offset);
    ASSERT_EQ(2u, f[0].size);
    ASSERT_EQ(2u, f[0].array);
    ASSERT_EQ(4u, f[0].element);
    ASSERT_EQ(14u, f[1].offset);
    ASSERT_EQ(4u, f[1].array);
    ASSERT_EQ(8u, f[1].element);
    PASS();
}

// ---- the console picture's bands (wl_gx_picture_band_check) ------------------------------------------------------

// A band of 16 rows of a 640-wide framebuffer; the narrow copy 480 wide, a widened band holding it from column 80
#define PB_ROWS 16u
#define PB_WIDE (160u * 4u * 64u)
#define PB_NARROW (120u * 4u * 64u)
static uint8_t g_pb[PB_WIDE];

static void pb_fill(void) {
    for (uint32_t k = 0; k < PB_WIDE; k += 4u) {
        memcpy(g_pb + k, WL_GX_PICTURE_FILL, 4);
    }
}

static void pb_copy(void) {
    for (uint32_t k = 0; k < PB_NARROW; k++) {
        g_pb[k] = (uint8_t)(k * 7u + 1u); // (a picture: neither the fill nor black)
    }
}

// wl_gx_shot_done's widening (gx_wii.c's shot_widen): each tile row moved to the wide stride from column 80, the
// bars opaque black
static void pb_widen(void) {
    uint32_t narrow_row = 120u * 64u, wide_row = 160u * 64u, left = 20u * 64u;
    for (uint32_t r = 4u; r-- > 0;) {
        uint8_t *row = g_pb + r * wide_row;
        memmove(row + left, g_pb + r * narrow_row, narrow_row);
        for (uint32_t i = 0; i < wide_row; i++) {
            if (i < left || i >= left + narrow_row) {
                row[i] = (i % 64u) < 32u && (i & 1u) == 0u ? 0xFFu : 0u;
            }
        }
    }
}

TEST picture_band_judged(void) {
    char why[200];

    // copied, the fill past it: as GX copied it
    pb_fill();
    pb_copy();
    ASSERT_EQ(0u, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, true));
    // never copied: the fill left
    pb_fill();
    ASSERT_EQ((uint32_t)WL_GX_PICTURE_NOT_WRITTEN, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, true));
    // a line of the copy not written
    pb_fill();
    pb_copy();
    memcpy(g_pb + 4096, g_pb + PB_NARROW, 32);
    ASSERT_EQ((uint32_t)WL_GX_PICTURE_NOT_WRITTEN, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, true));
    // a byte past the copy written by another
    pb_fill();
    pb_copy();
    g_pb[PB_WIDE - 1u] ^= 0xFFu;
    ASSERT_EQ((uint32_t)WL_GX_PICTURE_OVERWRITTEN, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, true));
    // widened in place (card 38's menu.gxf): a layout, not a fault; and in an older recording (no fill) the same
    pb_fill();
    pb_copy();
    pb_widen();
    ASSERT_EQ((uint32_t)WL_GX_PICTURE_WIDENED, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, true));
    ASSERT_EQ((uint32_t)WL_GX_PICTURE_WIDENED, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 480, 640, 80, false));
    // the copy as wide as the framebuffer: never widened
    ASSERT_EQ(0u, wl_gx_picture_band_check(g_pb, PB_WIDE, PB_ROWS, 640, 640, 80, false));
    ASSERT_STR_EQ("none", wl_gx_picture_flags_text(0, why, sizeof why));
    ASSERT_STR_EQ("bands not written (the fill left), bands of unequal widths",
                  wl_gx_picture_flags_text(WL_GX_PICTURE_NOT_WRITTEN | WL_GX_PICTURE_WIDTHS, why, sizeof why));
    PASS();
}

SUITE(gx_record_suite) {
    RUN_TEST(picture_band_judged);
    RUN_TEST(vertex_bytes_and_fields);
    RUN_TEST(whole_pieces);
    RUN_TEST(cut_pieces);
    RUN_TEST(unknown_command_is_lost);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_record_suite);
    GREATEST_MAIN_END();
}
