// SPDX-License-Identifier: MIT
// The switch gxstatefull's bytes (gx_statefull.h) on synthetic register files: what it sends, read
// back by the recording's parser (gx_record.h), sets every state register the shadow knows to its
// value (BP's mask, the TEV's two colour sets and XF's runs included) and every never-written one
// with a GX.pdf default to that default; it never writes a register that acts when written (the
// counters, draw done, tokens, the EFB copy, the bounding box, the TLUT load, the invalidate, the
// mask) save TexModeSync's 0x63 at its end; sent again from the register file it made, the bytes
// are the same; and the never-written list names what was left to the boot.
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_record.h"
#include "wl/platform/gx_statefull.h"

static uint8_t g_b[4096];
static uint32_t g_n;

static void put8(uint32_t v) {
    g_b[g_n++] = (uint8_t)v;
}
static void put32(uint32_t v) {
    put8(v >> 24);
    put8(v >> 16);
    put8(v >> 8);
    put8(v);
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

// the switch's bytes, collected
typedef struct {
    uint8_t *b;
    uint32_t n, cap, calls;
} Buf;

static void collect(void *user, const uint8_t *b, uint32_t n) {
    Buf *o = user;

    if (o->n + n > o->cap) {
        o->cap = (o->n + n) * 2u + 256u;
        o->b = realloc(o->b, o->cap);
    }
    memcpy(o->b + o->n, b, n);
    o->n += n;
    o->calls++;
}

static void build(const WlGxRegs *r, Buf *o, WlGxStatefullStats *st) {
    WlGxStatefullSink sink = {o, collect};

    memset(o, 0, sizeof *o);
    wl_gx_statefull_build(r, &sink, st);
}

// BP writes seen by the read-back's parser: every register written, in order
static uint32_t g_bp_order[4096], g_bp_n;

static void on_bp(void *user, uint32_t reg, uint32_t old, uint32_t v) {
    (void)user;
    (void)old;
    (void)v;
    if (g_bp_n < 4096u) {
        g_bp_order[g_bp_n++] = reg;
    }
}

// the bytes read back into a fresh register file
static bool read_back(const Buf *o, WlGxRegs *out) {
    WlGxParser p;
    WlGxParseHooks hooks;
    bool ok;

    memset(&hooks, 0, sizeof hooks);
    hooks.bp = on_bp;
    g_bp_n = 0;
    wl_gx_regs_init(out);
    wl_gx_parser_init(&p, out, &hooks);
    ok = wl_gx_parser_feed(&p, o->b, o->n);
    ok = ok && p.part_n == 0u && !p.in_primitive && p.bad == 0u;
    wl_gx_parser_free(&p);
    return ok;
}

static bool acts(uint32_t reg) {
    switch (reg) {
    case 0x23:
    case 0x24:
    case 0x45:
    case 0x46:
    case 0x47:
    case 0x48:
    case 0x52:
    case 0x55:
    case 0x56:
    case 0x57:
    case 0x64:
    case 0x65:
    case 0x66:
    case 0x67:
    case 0x69:
    case 0xFE:
        return true;
    default:
        return false;
    }
}

// a shadow as a run leaves it: some of every kind written, BP's mask used once, both TEV sets
static void shadow(WlGxRegs *r) {
    WlGxParser p;

    g_n = 0;
    cp(0x30, 0x00000000);
    cp(0x50, 1u << 9 | 1u << 13);
    cp(0x60, 1u);
    cp(0x70, 1u | 4u << 1 | 5u << 14 | 1u << 21 | 4u << 22 | 1u << 30);
    cp(0xA0, 0x123400);
    cp(0xB0, 12);
    // XF: a run of position matrix words, a texgen, the viewport, an unused register, the error
    // register
    for (uint32_t i = 0; i < 20u; i++) {
        xf(i, 0x3F800000u + i);
    }
    xf(0x1040, 0x280);
    xf(0x101A, 0x43A00000u);
    xf(0x1030, 7);    // (unused: never sent)
    xf(0x1000, 0x3F); // (error: never sent)
    bp(0x00, 0x010411);
    bp(0x28, 0x3BF040);
    bp(0xC0, 0x08AFF8);
    bp(0xC1, 0x08FF80);
    bp(0x88, 0x0A51FF);
    bp(0xFE, 0x0000FF); // the mask: only the low byte of the next write
    bp(0x41, 0xFFFFAA);
    bp(0xE0, 0x800012 | 1u << 23); // konst 0
    bp(0xE1, 0x340056 | 1u << 23);
    bp(0xE0, 0x0FF011); // colour register PREV
    bp(0xE1, 0x022033);
    bp(0x45, 2);        // (draw done: never sent)
    bp(0x52, 0x4003);   // (the EFB copy: never sent)
    bp(0x66, 0x001000); // (the invalidate: never sent)
    wl_gx_regs_init(r);
    wl_gx_parser_init(&p, r, NULL);
    (void)wl_gx_parser_feed(&p, g_b, g_n);
    wl_gx_parser_free(&p);
}

TEST known_registers_sent_as_held(void) {
    WlGxRegs a, b;
    Buf o;
    WlGxStatefullStats st;

    shadow(&a);
    ASSERT_EQ_FMT(0x0000AAu, a.bp[0x41] & 0xFFu, "%x"); // (the mask applied in the shadow)
    build(&a, &o, &st);
    ASSERT(read_back(&o, &b));
    for (uint32_t reg = 0; reg < 256u; reg++) {
        if (wl_gx_statefull_bp_state(reg) && wl_gx_regs_bp_known(&a, reg) &&
            (reg < 0xE0u || reg > 0xE7u)) {
            ASSERT(wl_gx_regs_bp_known(&b, reg));
            ASSERT_EQ_FMT(a.bp[reg], b.bp[reg], "%06x");
        }
        if (wl_gx_statefull_cp_state(reg) && wl_gx_regs_cp_known(&a, reg)) {
            ASSERT_EQ_FMT(a.cp[reg], b.cp[reg], "%08x");
        }
    }
    for (uint32_t i = 0; i < 8u; i++) {
        ASSERT_EQ_FMT(a.tev_reg[i] & 0x7FFFFFu, b.tev_reg[i] & 0x7FFFFFu, "%06x");
        ASSERT_EQ_FMT(a.tev_konst[i] & 0x7FFFFFu, b.tev_konst[i] & 0x7FFFFFu, "%06x");
    }
    ASSERT_EQ_FMT(0x0FF011u, b.tev_reg[0], "%06x");
    ASSERT_EQ_FMT(0x800012u | 1u << 23, b.tev_konst[0], "%06x");
    for (uint32_t i = 0; i < 20u; i++) {
        ASSERT(wl_gx_regs_xf_known(&b, i));
        ASSERT_EQ_FMT(a.xf[i], b.xf[i], "%08x");
    }
    ASSERT_EQ_FMT(0x280u, b.xf[0x1040], "%x");
    ASSERT_EQ_FMT(0x43A00000u, b.xf[0x101A], "%08x");
    ASSERT_FALSE(wl_gx_regs_xf_known(&b, 0x1030));
    ASSERT_FALSE(wl_gx_regs_xf_known(&b, 0x1000));
    ASSERT_EQ(20u + 2u, st.xf);
    ASSERT_EQ(o.n, st.bytes);
    free(o.b);
    PASS();
}

TEST never_acts_and_ends_with_the_sync(void) {
    WlGxRegs a, b;
    Buf o;

    shadow(&a);
    build(&a, &o, NULL);
    ASSERT(read_back(&o, &b));
    ASSERT(g_bp_n >= 2u);
    for (uint32_t i = 0; i < g_bp_n; i++) {
        ASSERT_FALSE(acts(g_bp_order[i]));
        ASSERT(g_bp_order[i] != 0x63u || i == g_bp_n - 1u);
    }
    ASSERT_EQ(0x0Fu, g_bp_order[0]);           // the texture state flushed first
    ASSERT_EQ(0x0Fu, g_bp_order[g_bp_n - 2u]); // and again
    ASSERT_EQ(0x63u, g_bp_order[g_bp_n - 1u]); // TexModeSync last
    // the TEV's colour register pairs: BG three times a set
    {
        unsigned bg1 = 0;
        for (uint32_t i = 0; i < g_bp_n; i++) {
            bg1 += g_bp_order[i] == 0xE1u;
        }
        ASSERT_EQ(6u, bg1);
    }
    free(o.b);
    PASS();
}

TEST unknown_go_to_defaults_or_are_left(void) {
    WlGxRegs a, b;
    Buf o;
    WlGxStatefullStats st;
    uint32_t v, defaults = 0, left = 0;

    wl_gx_regs_init(&a); // (nothing written: every register is the boot's)
    build(&a, &o, &st);
    ASSERT(read_back(&o, &b));
    for (uint32_t reg = 0; reg < 256u; reg++) {
        if (!wl_gx_statefull_bp_state(reg) || (reg >= 0xE0u && reg <= 0xE7u)) {
            continue;
        }
        if (wl_gx_statefull_bp_default(reg, &v)) {
            ASSERT(wl_gx_regs_bp_known(&b, reg));
            ASSERT_EQ_FMT(v, b.bp[reg], "%06x");
            defaults++;
        } else {
            ASSERT(reg == 0x0Fu || !wl_gx_regs_bp_known(&b, reg)); // (0x0F: the flush's own write)
            left++;
        }
    }
    ASSERT_EQ(defaults + 8u, st.bp_default); // (+ the TEV's four pairs, two sets each)
    ASSERT_EQ(left, st.bp_left);
    ASSERT_EQ(0u, st.bp);
    ASSERT_EQ(0u, st.cp);
    ASSERT_EQ(0u, st.xf);
    ASSERT(st.cp_left > 0u && st.xf_left > 0u);
    // the documented defaults' encodings: GXSetIndTexMtx's zero matrix at 2^0, GXSetTevOp's REPLACE
    // and PASSCLR
    ASSERT_EQ_FMT(0x400000u, b.bp[0x06], "%06x");
    ASSERT_EQ_FMT(0x000000u, b.bp[0x07], "%06x");
    ASSERT_EQ_FMT(0x400000u, b.bp[0x08], "%06x");
    ASSERT_EQ_FMT(0x08FFF8u, b.bp[0xC0], "%06x");
    ASSERT_EQ_FMT(0x08FFC0u, b.bp[0xC1], "%06x");
    ASSERT_EQ_FMT(0x08FFF0u, b.bp[0xC2], "%06x");
    ASSERT_EQ_FMT(0x08FF80u, b.bp[0xC3], "%06x");
    ASSERT_FALSE(
        wl_gx_statefull_bp_default(0x40, &v)); // (Appendix B sets the Z mode: never defaulted)
    ASSERT_FALSE(wl_gx_statefull_bp_state(0x52));
    ASSERT_FALSE(wl_gx_statefull_bp_state(0xFE));
    ASSERT_FALSE(wl_gx_statefull_bp_state(0x9C));
    free(o.b);
    PASS();
}

TEST sent_again_the_same(void) {
    WlGxRegs a, b, c;
    Buf o1, o2;

    shadow(&a);
    build(&a, &o1, NULL);
    ASSERT(read_back(&o1, &b));
    build(&b, &o2, NULL);
    ASSERT(read_back(&o2, &c));
    ASSERT_EQ(o1.n, o2.n);
    ASSERT_MEM_EQ(o1.b, o2.b, o1.n);
    free(o1.b);
    free(o2.b);
    PASS();
}

TEST unwritten_list(void) {
    WlGxRegs a;
    char text[2048], small[16];
    size_t n;

    shadow(&a);
    n = wl_gx_statefull_unwritten_text(&a, text, sizeof text);
    ASSERT_EQ(strlen(text), n);
    ASSERT(strncmp(text, "BP 01-04", 8) == 0); // (0x00 written)
    ASSERT(strstr(text,
                  "BP 01-04 06-1f(default) 20-22 25-27(default) 29-2f 30-3f(default) 40 42-44 ") !=
           NULL);
    ASSERT(strstr(text, " c2-df(default)") != NULL); // stages after 0
    ASSERT(strstr(text, " c2-df(default) e2-e7(default) e8 e9-ed(default) ee-fd;") !=
           NULL); // TEV pairs 1-3, fog
    ASSERT(strstr(text, "; CP 40 71-77 80-87 90-97 a1-af b1-bf;") != NULL);
    ASSERT(strstr(text, "; XF 1005 1008-1012 1018-1019 101b-1026 103f 1041-1047 1050-1057") !=
           NULL);
    // cut to a small buffer: still a string, the whole length told
    ASSERT_EQ(n, wl_gx_statefull_unwritten_text(&a, small, sizeof small));
    ASSERT_EQ(sizeof small - 1u, strlen(small));
    PASS();
}

SUITE(gx_statefull_suite) {
    RUN_TEST(known_registers_sent_as_held);
    RUN_TEST(never_acts_and_ends_with_the_sync);
    RUN_TEST(unknown_go_to_defaults_or_are_left);
    RUN_TEST(sent_again_the_same);
    RUN_TEST(unwritten_list);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_statefull_suite);
    GREATEST_MAIN_END();
}
