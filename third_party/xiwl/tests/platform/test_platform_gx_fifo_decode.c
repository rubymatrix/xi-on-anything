// SPDX-License-Identifier: MIT
// The FIFO's commands decoded as the command processor reads them (gx_fifo_decode.h): synthetic streams of the
// hang draw's layout (positions, colour 0 and three coordinates by 16-bit index: 10 bytes a vertex) as libogc's
// GX_Begin sends its state, the rules on what it shows, the hook's size when the state was not seen, and the
// sync from inside a primitive's indices.
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_fifo_decode.h"

static uint8_t g_b[512];
static uint32_t g_n;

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

// the hang draw's state: descriptor (position 9-10, colour 0 13-14, coordinates 0-2 of the high word: 16-bit
// indices), format 7 (position xyz f32, colour rgba8, st f32), XF's counts, three generators from inputs 0-2
static void hang_state(uint32_t texgen2_row, uint32_t pos_matrix) {
    cp(0x50, 3u << 9 | 3u << 13);
    cp(0x60, 3u | 3u << 2 | 3u << 4);
    cp(0x77, 1u | 4u << 1 | 5u << 14 | 1u << 21 | 4u << 22);
    cp(0x87, 1u | 4u << 1 | 1u << 9 | 4u << 10);
    cp(0x97, 0);
    cp(0x30, pos_matrix | 60u << 6 | 60u << 12 | 60u << 18);
    xf(0x1008, 1u | 3u << 4);
    xf(0x1009, 1);
    xf(0x103F, 3);
    bp(0x00, 3u | 1u << 4);
    xf(0x1040, 5u << 7);
    xf(0x1041, 6u << 7);
    xf(0x1042, texgen2_row << 7);
}

static void prim(uint32_t count, uint32_t vertex_bytes) {
    uint32_t i;

    put8(0x90 | 7);
    put16(count);
    for (i = 0; i < count * vertex_bytes; i++) {
        put8(i & 1u ? 0x14 : 0x09);
    }
}

static uint32_t decode_all(WlGxDecode *s, uint32_t at, uint32_t *rules, WlGxCmd *last) {
    WlGxCmd c;
    uint32_t got, commands = 0;

    *rules = 0;
    memset(last, 0, sizeof *last);
    while ((got = wl_gx_fifo_decode_one(s, g_b, g_n, at, &c)) != 0) {
        *rules |= c.rules;
        *last = c;
        at += got;
        commands++;
    }
    return at == g_n ? commands : 1000u + at;
}

TEST hang_layout_decodes(void) {
    WlGxDecode s;
    WlGxCmd last;
    uint32_t rules;
    char text[96];

    g_n = 0;
    hang_state(7, 0);
    prim(6, 10);
    wl_gx_fifo_decode_init(&s);
    ASSERT_EQ(14u, decode_all(&s, 0, &rules, &last));
    ASSERT_EQ(0u, rules);
    ASSERT_EQ(WL_GX_CMD_PRIMITIVE, last.kind);
    ASSERT_EQ(10u, last.vertex_bytes);
    ASSERT(last.size_from_state);
    ASSERT_EQ(6u, last.count);
    ASSERT_EQ(10u, wl_gx_fifo_decode_vertex_bytes(&s, 7));
    ASSERT_EQ(0u, wl_gx_fifo_decode_vertex_bytes(&s, 0));
    wl_gx_fifo_cmd_text(&last, text, sizeof text);
    ASSERT_STR_EQ("PRIM tris/7 6 v x 10 B", text);
    PASS();
}

TEST broken_rules_flagged(void) {
    WlGxDecode s;
    WlGxCmd last;
    uint32_t rules;
    char text[96];

    // a generator from input 3 of a vertex of three, the position matrix's rows past 63
    g_n = 0;
    hang_state(8, 62);
    prim(3, 10);
    wl_gx_fifo_decode_init(&s);
    ASSERT_EQ(14u, decode_all(&s, 0, &rules, &last));
    ASSERT_EQ((uint32_t)(WL_GX_RULE_TEXGEN_INPUT | WL_GX_RULE_POS_MATRIX), rules);
    ASSERT_EQ((uint32_t)WL_GX_RULE_TEXGEN_INPUT, last.rules);
    wl_gx_fifo_cmd_text(&last, text, sizeof text);
    ASSERT_STR_EQ("PRIM tris/7 3 v x 10 B !texgen-input", text);
    // XF's counts against the descriptor's, BP's against XF's
    g_n = 0;
    hang_state(7, 0);
    xf(0x1008, 1u | 2u << 4);
    bp(0x00, 2u | 1u << 4);
    prim(3, 10);
    wl_gx_fifo_decode_init(&s);
    ASSERT_EQ(16u, decode_all(&s, 0, &rules, &last));
    ASSERT_EQ((uint32_t)(WL_GX_RULE_VCD_XF | WL_GX_RULE_GENMODE | WL_GX_RULE_TEXGEN_INPUT), last.rules);
    PASS();
}

static uint32_t hook_bytes(void *user, uint32_t at, unsigned format) {
    (void)at;
    return format == 7u ? *(const uint32_t *)user : 0u;
}

TEST size_from_hook_and_sync(void) {
    WlGxDecode s;
    WlGxCmd c, last;
    uint32_t rules, reach, ten = 10, start;

    // a primitive's tail (indices), then a token, a nop, a primitive whose state was not seen
    g_n = 0;
    prim(4, 10);
    start = 43;
    bp(0x48, 0x1234);
    put8(0);
    prim(5, 10);
    wl_gx_fifo_decode_init(&s);
    ASSERT_EQ(0u, wl_gx_fifo_decode_one(&s, g_b, g_n, start + 6u, &c));
    ASSERT_EQ(WL_GX_CMD_SIZE_UNKNOWN, c.kind);
    s.vertex_bytes = hook_bytes;
    s.user = &ten;
    ASSERT_EQ(start, wl_gx_fifo_decode_sync(&s, g_b, g_n, 30, &reach));
    ASSERT_EQ(g_n, reach);
    ASSERT_EQ(3u, decode_all(&s, start, &rules, &last));
    ASSERT_EQ(50u, last.count * last.vertex_bytes);
    ASSERT_FALSE(last.size_from_state);
    // a window cut inside the last primitive still reaches its end
    ASSERT_EQ(g_n - 7u, wl_gx_fifo_decode_reach(&s, g_b, g_n - 7u, start));
    PASS();
}

// the Dolphin a10 run's window (card 22): its 32-byte start inside the last vertex of the primitive before,
// whose tail B7 00 00 00 08 reads as a line strip of no vertices, a nop and a CP load of register 61 that meet
// the true reading (a BP load at +5) at +10: the sync takes the true one, of no rule broken
TEST sync_skips_a_tail_read_as_zero_vertices(void) {
    static const uint8_t tail[10] = {0x09, 0x14, 0x09, 0x14, 0x09, 0xB7, 0x00, 0x00, 0x00, 0x08};
    WlGxDecode s;
    WlGxCmd c;
    uint32_t rules, reach, ten = 10, window, i;

    g_n = 0;
    put8(0x90 | 7);
    put16(1);
    for (i = 0; i < sizeof tail; i++) {
        put8(tail[i]);
    }
    window = 3u + 5u;
    bp(0x29, 0x3C23C1);
    bp(0x32, 0x010003);
    hang_state(7, 0);
    prim(3, 10);
    wl_gx_fifo_decode_init(&s);
    s.vertex_bytes = hook_bytes;
    s.user = &ten;
    // (the misreading: a primitive of no vertices, breaking the rule)
    ASSERT_EQ(3u, wl_gx_fifo_decode_one(&s, g_b, g_n, window, &c));
    ASSERT_EQ(WL_GX_CMD_PRIMITIVE, c.kind);
    ASSERT_EQ(0u, c.count);
    ASSERT_EQ((uint32_t)WL_GX_RULE_ZERO_COUNT, c.rules & WL_GX_RULE_ZERO_COUNT);
    ASSERT_EQ(wl_gx_fifo_decode_reach(&s, g_b, g_n, window), wl_gx_fifo_decode_reach(&s, g_b, g_n, window + 5u));
    wl_gx_fifo_decode_init(&s);
    s.vertex_bytes = hook_bytes;
    s.user = &ten;
    ASSERT_EQ(window + 5u, wl_gx_fifo_decode_sync(&s, g_b, g_n, window, &reach));
    ASSERT_EQ(g_n, reach);
    decode_all(&s, window + 5u, &rules, &c);
    ASSERT_EQ(0u, rules & WL_GX_RULE_ZERO_COUNT);
    // from the primitive's own command (a known boundary) the same
    ASSERT_EQ(0u, wl_gx_fifo_decode_sync(&s, g_b, g_n, 0, &reach));
    ASSERT_EQ(g_n, reach);
    PASS();
}

SUITE(gx_fifo_decode_suite) {
    RUN_TEST(hang_layout_decodes);
    RUN_TEST(broken_rules_flagged);
    RUN_TEST(size_from_hook_and_sync);
    RUN_TEST(sync_skips_a_tail_read_as_zero_vertices);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_fifo_decode_suite);
    GREATEST_MAIN_END();
}
