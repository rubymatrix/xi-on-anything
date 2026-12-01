// SPDX-License-Identifier: MIT
// The GX command stream's rules (gx_rules.h): a legal stream of the direct layer's shape (a lit-less textured
// triangle: positions, colour 0 and coordinate 0 sent direct, one generator, one TEV stage, an RGBA6 EFB, map 0
// a 64x64 RGB565 in layout C's regions) breaks none; then one violation planted for every rule, each found
// alone (or with the rules it cannot be planted without); frames, copies and TLUT loads in sequence; a
// primitive and a command cut across two feeds; the BP mask.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_rules.h"

static uint8_t g_b[8192];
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

// the state a draw is sent with (map 0 and 1's registers, stages 0 and 1)
typedef struct {
    uint32_t genmode, tref0, cenv[2], aenv[2], ind0, iref, ztex, zmode, cmode0, cmode1, pe, alpha;
    uint32_t mode0[2], mode1[2], image0[2], image1[2], image2[2], image3[2], tlut[2];
    bool map1;
    uint32_t vcd_lo, vcd_hi, vat_a, vat_b, vat_c;
    uint32_t xf_in, xf_colors, xf_texgens, xf_texgen0, xf_post0, cp_mat0, xf_mat0;
    bool array0;
    uint32_t array0_base, array0_stride;
    uint8_t prim;
    uint16_t count;
    uint32_t vertex_bytes;
} St;

static St base(void) {
    St s;

    memset(&s, 0, sizeof s);
    s.genmode = 1u | 1u << 4;             // one generator, one channel, one stage
    s.tref0 = 0x40u | 7u << 19;           // stage 0: map 0, coordinate 0, on, colour 0 (stage 1: zero)
    s.cenv[0] = s.cenv[1] = 0x8F8AFu;     // TEXC * RASC, clamped, into PREV
    s.aenv[0] = s.aenv[1] = 0x8F2F0u;     // TEXA * RASA, clamped, into PREV
    s.zmode = 0x17u;                      // compare LEQUAL, update
    s.cmode0 = 0x18u;                     // colour and alpha updates
    s.pe = 0x41u;                         // RGBA6_Z24, Z before texturing
    s.alpha = 7u << 16 | 7u << 19;        // always
    s.mode0[0] = s.mode0[1] = 0x90u;      // clamp, linear, edge LOD
    s.image0[0] = 63u | 63u << 10 | 4u << 20; // 64x64 RGB565
    s.image0[1] = s.image0[0];
    s.image1[0] = 0xD8000u;               // 32K at 0
    s.image2[0] = 0x4000u | 0xD8000u;     // 32K at 512K
    s.image1[1] = 0x800u | 0xD8000u;      // map 1: 64K, 512K + 64K (layout C)
    s.image2[1] = 0x4800u | 0xD8000u;
    s.image3[0] = 0x100000u >> 5;
    s.image3[1] = 0x110000u >> 5;
    s.vcd_lo = 1u << 9 | 1u << 13;        // position, colour 0
    s.vcd_hi = 1u;                        // coordinate 0
    s.vat_a = 1u | 4u << 1 | 1u << 13 | 5u << 14 | 1u << 21 | 4u << 22 | 1u << 30;
    s.vat_b = 1u << 31;
    s.xf_in = 1u | 1u << 4;
    s.xf_colors = 1;
    s.xf_texgens = 1;
    s.xf_texgen0 = 5u << 7; // regular, from coordinate 0
    s.xf_post0 = 61;
    s.prim = 0x97;          // triangles, format 7
    s.count = 3;
    s.vertex_bytes = 24;
    return s;
}

static void map_regs(const St *s, unsigned n) {
    unsigned m = n;

    bp(0x80u + m, s->mode0[n]);
    bp(0x84u + m, s->mode1[n]);
    bp(0x88u + m, s->image0[n]);
    bp(0x8Cu + m, s->image1[n]);
    bp(0x90u + m, s->image2[n]);
    bp(0x94u + m, s->image3[n]);
    bp(0x98u + m, s->tlut[n]);
}

static void state(const St *s) {
    xf(0x1008, s->xf_in);
    xf(0x1009, s->xf_colors);
    xf(0x103F, s->xf_texgens);
    xf(0x1040, s->xf_texgen0);
    xf(0x1050, s->xf_post0);
    xf(0x1018, s->xf_mat0);
    cp(0x30, s->cp_mat0);
    cp(0x50, s->vcd_lo);
    cp(0x60, s->vcd_hi);
    cp(0x77, s->vat_a);
    cp(0x87, s->vat_b);
    cp(0x97, s->vat_c);
    if (s->array0) {
        cp(0xA0, s->array0_base);
        cp(0xB0, s->array0_stride);
    }
    bp(0x00, s->genmode);
    bp(0x10, s->ind0);
    bp(0x27, s->iref);
    bp(0x28, s->tref0);
    bp(0xC0, s->cenv[0]);
    bp(0xC1, s->aenv[0]);
    bp(0xC2, s->cenv[1]);
    bp(0xC3, s->aenv[1]);
    bp(0xF4, s->ztex);
    bp(0x40, s->zmode);
    bp(0x41, s->cmode0);
    bp(0x42, s->cmode1);
    bp(0x43, s->pe);
    bp(0xF3, s->alpha);
    map_regs(s, 0);
    if (s->map1) {
        map_regs(s, 1);
    }
    bp(0x63, 0); // (GXTexModeSync after the maps' loads, before the primitive: gx_direct_wii.c's texture flush)
}

static void draw(const St *s) {
    uint32_t i;

    put8(s->prim);
    put16(s->count);
    for (i = 0; i < s->count * s->vertex_bytes; i++) {
        put8(0x5A); // (vertex bytes: never read)
    }
}

static void run(const St *s) {
    state(s);
    draw(s);
}

// a texture copy of 64x64 RGB565 from the EFB's corner to `dst`
static void copy_tex(uint32_t dst, uint32_t x, uint32_t stride, uint32_t flags) {
    bp(0x49, x);
    bp(0x4A, 63u | 63u << 10);
    bp(0x4D, stride);
    bp(0x4B, dst >> 5);
    bp(0x52, 4u << 4 | 0x10000u | flags);
}

static void copy_disp(void) {
    bp(0x49, 0);
    bp(0x4A, 639u | 527u << 10);
    bp(0x4D, 40);
    bp(0x4B, 0x300000u >> 5);
    bp(0x52, 1u << 14 | 1u << 11);
}

static void inval_all(void) {
    bp(0x66, 0x1000);
    bp(0x66, 0x1100);
}

// ---- the plants ----------------------------------------------------------------------------------------------

static void p_texgen_type(void) {
    St s = base();
    s.xf_texgen0 = 5u << 4 | 5u << 7;
    run(&s);
}
static void p_texgen_source(void) {
    St s = base();
    s.xf_texgen0 = 13u << 7;
    run(&s);
}
static void p_texgen_input(void) {
    St s = base();
    s.xf_texgen0 = 6u << 7; // (coordinate 1: not sent)
    run(&s);
}
static void p_post_matrix(void) {
    St s = base();
    s.xf_post0 = 62;
    run(&s);
}
static void p_pos_matrix(void) {
    St s = base();
    s.cp_mat0 = s.xf_mat0 = 62;
    run(&s);
}
static void p_tex_matrix(void) {
    St s = base();
    s.cp_mat0 = s.xf_mat0 = 63u << 6;
    run(&s);
}
static void p_xf_counts(void) {
    St s = base();
    s.xf_colors = 3; // (and BP's channel count no longer XF's)
    run(&s);
}
static void p_vcd_xf(void) {
    St s = base();
    s.xf_in = 1u | 2u << 4;
    run(&s);
}
static void p_genmode_xf(void) {
    St s = base();
    s.genmode = 2u | 1u << 4;
    run(&s);
}
static void p_no_output(void) {
    St s = base();
    s.xf_texgens = 0;
    s.xf_colors = 0;
    s.genmode = 0;
    run(&s);
}
static void p_emboss(void) {
    St s = base();
    run(&s);
    xf(0x1041, 1u << 4 | 1u << 12); // (generator 1 embossed from itself)
    draw(&s);
}
static void p_no_position(void) {
    St s = base();
    s.vcd_lo = 1u << 13;
    s.vertex_bytes = 12;
    run(&s);
}
static void p_zero_count(void) {
    St s = base();
    s.count = 0;
    run(&s);
}
static void p_out_of_step(void) {
    St s = base();
    run(&s);
    put8(0x01);
}
static void p_prim_count(void) {
    St s = base();
    s.count = 4;
    run(&s);
}
static void p_vcd_tex_gap(void) {
    St s = base();
    s.vcd_hi = 1u | 1u << 4; // coordinates 0 and 2
    s.vat_b |= 1u << 9 | 4u << 10;
    s.xf_in = 1u | 2u << 4;
    s.vertex_bytes = 32;
    run(&s);
}
static void p_color1_alone(void) {
    St s = base();
    s.vcd_lo = 1u << 9 | 1u << 15;
    s.vat_a |= 1u << 17 | 5u << 18;
    run(&s);
}
static void p_mtxidx_only(void) {
    St s = base();
    s.vcd_lo = 1u | 3u << 9; // the position's matrix index, the position by 16-bit index
    s.vcd_hi = 0;
    s.xf_in = 0;
    s.xf_texgen0 = 1u << 2; // (from the position)
    s.array0 = true;
    s.array0_base = 0x200000;
    s.array0_stride = 12;
    s.vertex_bytes = 3;
    run(&s);
}
static void p_vat_format(void) {
    St s = base();
    s.vat_a = (s.vat_a & ~(7u << 1)) | 5u << 1;
    run(&s);
}
static void p_vat_revision(void) {
    St s = base();
    s.vat_a &= ~(1u << 30);
    run(&s);
}
static St indexed(uint32_t array, uint32_t stride) {
    St s = base();
    s.vcd_lo = 3u << 9 | 1u << 13;
    s.array0 = true;
    s.array0_base = array;
    s.array0_stride = stride;
    s.vertex_bytes = 14;
    return s;
}
static void p_array_null(void) {
    St s = indexed(0, 12);
    run(&s);
}
static void p_array_align(void) {
    St s = indexed(0x200002, 12);
    run(&s);
}
static void p_array_stride(void) {
    St s = indexed(0x200000, 8);
    run(&s);
}
static void p_matidx_cp_xf(void) {
    St s = base();
    s.cp_mat0 = 3;
    run(&s);
}
static void p_genmode_counts(void) {
    St s = base();
    s.genmode |= 5u << 16; // five indirect stages
    run(&s);
}
static void p_tev_coord(void) {
    St s = base();
    s.tref0 |= 1u << 3;
    run(&s);
}
static void p_tev_color(void) {
    St s = base();
    s.tref0 |= 1u << 7; // (channel 1 read, one channel rasterized)
    run(&s);
}
static void p_tev_last_prev(void) {
    St s = base();
    s.cenv[0] |= 1u << 22;
    run(&s);
}
static void p_tev_bump_stage0(void) {
    St s = base();
    s.tref0 |= 5u << 7;
    run(&s);
}
static St two_stages(void) {
    St s = base();
    s.genmode |= 1u << 10;
    s.tref0 = 0x40u | 1u << 12 | 1u << 18 | 7u << 19; // stage 1: map 1, coordinate 0
    s.map1 = true;
    return s;
}
static void p_tev_broadcast(void) {
    St s = two_stages();
    s.image0[1] = 31u | 31u << 10 | 4u << 20;
    run(&s);
}
static void p_ind_stage(void) {
    St s = base();
    s.ind0 = 1u << 9; // (matrix 0 through indirect stage 0, none set up)
    run(&s);
}
static void p_ind_coord(void) {
    St s = base();
    s.genmode |= 1u << 16;
    s.iref = 1u << 3;
    run(&s);
}
static void p_ztex_stage(void) {
    St s = base();
    s.ztex = 1u << 2;
    s.tref0 &= ~0x40u;
    run(&s);
}
static void p_alpha_zbefore(void) {
    St s = base();
    s.alpha = 4u << 16 | 7u << 19; // greater than 0
    run(&s);
}
static void p_blend_dstalpha(void) {
    St s = base();
    s.pe = 0x40;
    s.cmode0 = 1u | 1u << 3 | 6u << 8;
    run(&s);
}
static void p_alpha_fmt(void) {
    St s = base();
    s.pe = 0x40;
    run(&s);
}
static void p_blend_logic(void) {
    St s = base();
    s.cmode0 |= 3u;
    run(&s);
}
static void p_dither_fmt(void) {
    St s = base();
    s.pe = 0x40;
    s.cmode0 = 1u << 3 | 1u << 2;
    run(&s);
}
static void p_tex_field(void) {
    St s = base();
    s.image0[0] = (s.image0[0] & ~(15u << 20)) | 7u << 20;
    run(&s);
}
static void p_tex_pow2(void) {
    St s = base();
    s.image0[0] = 62u | 63u << 10 | 4u << 20; // 63 wide, repeated
    s.mode0[0] |= 1u;
    run(&s);
}
static void p_tex_ci_filter(void) {
    St s = base();
    s.image0[0] = 63u | 63u << 10 | 9u << 20; // C8
    s.mode0[0] = 0x10u | 2u << 5;              // NEAR_MIP_LIN
    s.mode1[0] = 16u << 8;
    s.image2[0] = 0x400u | 0xD8000u; // (odd levels in the low bank too)
    run(&s);
}
static void p_tex_lod(void) {
    St s = base();
    s.mode1[0] = 161u << 8;
    run(&s);
}
static void p_tex_aniso(void) {
    St s = base();
    s.mode0[0] |= 1u << 19;
    run(&s);
}
static void p_tmem_size(void) {
    St s = base();
    s.image1[0] = 0x20u | 0xD8000u; // at 1 KB
    run(&s);
}
static void p_tmem_bank(void) {
    St s = base();
    s.image0[0] = 63u | 63u << 10 | 6u << 20; // RGBA8, both halves in the low bank
    s.image2[0] = 0x400u | 0xD8000u;
    run(&s);
}
static void p_tmem_overlap(void) {
    St s = two_stages();
    s.image1[1] = 0x200u | 0xD8000u; // map 1 at 16K: inside map 0's 32K
    run(&s);
}
static void p_tmem_tlut(void) {
    St s = base();
    s.image1[0] = 0x4000u | 0xD8000u; // map 0 at 512K
    bp(0x64, 0x400000u >> 5);
    bp(0x65, 0u | 16u << 10); // a 256-entry TLUT at 512K
    run(&s);
}
static St c8(uint32_t tlut) {
    St s = base();
    s.image0[0] = 63u | 63u << 10 | 9u << 20;
    s.image3[0] = 0x120000u >> 5; // (an image of its own: map 0's RGB565 is at 0x100000)
    s.tlut[0] = tlut;
    return s;
}
static void p_tlut_align(void) {
    St s = c8(1);
    run(&s);
}
static void p_tlut_stomped(void) {
    St s = c8(16);
    bp(0x64, 0x400000u >> 5);
    bp(0x65, 16u | 16u << 10); // its table, 8 KB at 512K + 8K
    bp(0x64, 0x400200u >> 5);
    bp(0x65, 8u | 16u << 10); // another's, loaded 512 bytes apart: over the first half of it
    run(&s);
}
static void p_copy_odd(void) {
    copy_tex(0x200000, 1, 16, 0);
}
static void p_copy_efb(void) {
    copy_tex(0x200000, 600, 16, 0);
}
static void p_copy_format(void) {
    bp(0x49, 0);
    bp(0x4A, 63u | 63u << 10);
    bp(0x4D, 16);
    bp(0x4B, 0x200000u >> 5);
    bp(0x52, 5u << 4 | 8u); // format 13
}
static void p_copy_stride(void) {
    copy_tex(0x200000, 0, 8, 0);
}
static void p_copy_clear_update(void) {
    bp(0x40, 0x07); // Z compared, not written
    copy_tex(0x200000, 0, 16, 1u << 11);
}
static void p_copy_pixsync(void) {
    St s = base();
    state(&s);
    copy_tex(0x100000, 0, 16, 0); // into map 0's image
    draw(&s);
}
static void p_copy_tmem_stale(void) {
    St s = base();
    state(&s);
    copy_tex(0x100000, 0, 16, 0);
    bp(0x43, s.pe); // (GXPixModeSync)
    draw(&s);
}
static void p_tmem_alias(void) {
    St s = base();
    run(&s);
    s.image0[0] = 31u | 31u << 10 | 4u << 20; // another texture (32x32) made where map 0's was, no invalidation
    run(&s);
}
static void p_frame_vtx_inval(void) {
    copy_disp();
    inval_all();
    copy_disp();
}
static void p_frame_tex_inval(void) {
    copy_disp();
    put8(0x48);
    copy_disp();
}

static void p_tex_masked(void) {
    St s = base();
    state(&s);
    bp(0xFE, 0xFFu); // (the next write's low byte alone)
    bp(0x94, s.image3[0] + 1u);
    bp(0x0F, 0); // (the imask's texture flush)
    draw(&s);
}
static void p_tex_unflushed(void) {
    St s = base();
    state(&s);
    bp(0x94, s.image3[0] + 0x100u); // (another texture of the same size and format: image 3 alone)
    draw(&s);
}
static void p_su_scale(void) {
    St s = base();
    state(&s);
    bp(0x30, 31); // (coordinate 0 scaled for 32x32, map 0 64x64)
    bp(0x31, 31);
    draw(&s);
}

// a lit COLOR0 (light 0, the clamped dot product, material and ambient the registers') whose normal (F32) is read by
// index from an array at `array` of `stride` bytes; `nrm_mode` the descriptor's normal (1 direct, 3 INDEX16)
static void lit_draw(uint32_t nrm_mode, uint32_t array, uint32_t stride, uint32_t chan) {
    St s = base();

    s.vcd_lo = 1u << 9 | nrm_mode << 11 | 1u << 13;
    s.vat_a |= 4u << 10; // (the normal's F32)
    s.xf_in = 1u | 1u << 2 | 1u << 4;
    s.vertex_bytes = 24u + (nrm_mode == 1u ? 12u : 2u);
    state(&s);
    cp(0xA1, array);
    cp(0xB1, stride);
    xf(0x100E, chan);
    draw(&s);
}
#define LIT_CHAN (1u << 1 | 1u << 2 | 2u << 7) // (lit, light 0, GX_DF_CLAMP; material and ambient GX_SRC_REG)

static void p_chan_vtx_nocolor(void) {
    St s = base();
    s.vcd_lo = 1u << 9; // (no colour sent: XF's count 0)
    s.xf_in = 1u << 4;
    s.vertex_bytes = 20;
    state(&s);
    xf(0x100E, 1u); // (COLOR0's material the vertex's colour)
    draw(&s);
}
static void p_lit_nrm_rows(void) {
    lit_draw(3u, 0x00200014u, 32u, LIT_CHAN); // (dynarrays' rows: position, coordinates, normal at +20 of 32 bytes)
}

typedef struct {
    unsigned rule;
    void (*plant)(void);
    uint64_t also; // rules the plant cannot help breaking too
} Plant;

#define R(rule) ((uint64_t)1 << (rule))

static const Plant k_plants[] = {
    {WL_GXR_TEXGEN_TYPE, p_texgen_type, 0},
    {WL_GXR_TEXGEN_SOURCE, p_texgen_source, R(WL_GXR_TEXGEN_INPUT)},
    {WL_GXR_TEXGEN_INPUT, p_texgen_input, 0},
    {WL_GXR_POST_MATRIX, p_post_matrix, 0},
    {WL_GXR_POS_MATRIX, p_pos_matrix, 0},
    {WL_GXR_TEX_MATRIX, p_tex_matrix, 0},
    {WL_GXR_XF_COUNTS, p_xf_counts, R(WL_GXR_GENMODE_XF)},
    {WL_GXR_VCD_XF, p_vcd_xf, 0},
    {WL_GXR_GENMODE_XF, p_genmode_xf, 0},
    {WL_GXR_NO_OUTPUT, p_no_output, R(WL_GXR_TEV_COORD) | R(WL_GXR_TEV_COLOR)},
    {WL_GXR_EMBOSS, p_emboss, 0},
    {WL_GXR_NO_POSITION, p_no_position, 0},
    {WL_GXR_ZERO_COUNT, p_zero_count, 0},
    {WL_GXR_OUT_OF_STEP, p_out_of_step, 0},
    {WL_GXR_PRIM_COUNT, p_prim_count, 0},
    {WL_GXR_VCD_TEX_GAP, p_vcd_tex_gap, 0},
    {WL_GXR_COLOR1_ALONE, p_color1_alone, 0},
    {WL_GXR_MTXIDX_ONLY, p_mtxidx_only, 0},
    {WL_GXR_VAT_FORMAT, p_vat_format, 0},
    {WL_GXR_VAT_REVISION, p_vat_revision, 0},
    {WL_GXR_ARRAY_NULL, p_array_null, 0},
    {WL_GXR_ARRAY_ALIGN, p_array_align, 0},
    {WL_GXR_ARRAY_STRIDE, p_array_stride, 0},
    {WL_GXR_MATIDX_CP_XF, p_matidx_cp_xf, 0},
    {WL_GXR_GENMODE_COUNTS, p_genmode_counts, 0},
    {WL_GXR_TEV_COORD, p_tev_coord, 0},
    {WL_GXR_TEV_COLOR, p_tev_color, 0},
    {WL_GXR_TEV_LAST_PREV, p_tev_last_prev, 0},
    {WL_GXR_TEV_BUMP_STAGE0, p_tev_bump_stage0, 0},
    {WL_GXR_TEV_BROADCAST, p_tev_broadcast, 0},
    {WL_GXR_IND_STAGE, p_ind_stage, 0},
    {WL_GXR_IND_COORD, p_ind_coord, 0},
    {WL_GXR_ZTEX_STAGE, p_ztex_stage, 0},
    {WL_GXR_ALPHA_ZBEFORE, p_alpha_zbefore, 0},
    {WL_GXR_BLEND_DSTALPHA, p_blend_dstalpha, 0},
    {WL_GXR_ALPHA_FMT, p_alpha_fmt, 0},
    {WL_GXR_BLEND_LOGIC, p_blend_logic, 0},
    {WL_GXR_DITHER_FMT, p_dither_fmt, 0},
    {WL_GXR_TEX_FIELD, p_tex_field, 0},
    {WL_GXR_TEX_POW2, p_tex_pow2, 0},
    {WL_GXR_TEX_CI_FILTER, p_tex_ci_filter, 0},
    {WL_GXR_TEX_LOD, p_tex_lod, 0},
    {WL_GXR_TEX_ANISO, p_tex_aniso, 0},
    {WL_GXR_TMEM_SIZE, p_tmem_size, 0},
    {WL_GXR_TMEM_BANK, p_tmem_bank, 0},
    {WL_GXR_TMEM_OVERLAP, p_tmem_overlap, 0},
    {WL_GXR_TMEM_TLUT, p_tmem_tlut, 0},
    {WL_GXR_TLUT_ALIGN, p_tlut_align, 0},
    {WL_GXR_TLUT_STOMPED, p_tlut_stomped, 0},
    {WL_GXR_COPY_ODD, p_copy_odd, 0},
    {WL_GXR_COPY_EFB, p_copy_efb, 0},
    {WL_GXR_COPY_FORMAT, p_copy_format, 0},
    {WL_GXR_COPY_STRIDE, p_copy_stride, 0},
    {WL_GXR_COPY_CLEAR_UPDATE, p_copy_clear_update, 0},
    {WL_GXR_COPY_PIXSYNC, p_copy_pixsync, R(WL_GXR_COPY_TMEM_STALE)},
    {WL_GXR_COPY_TMEM_STALE, p_copy_tmem_stale, 0},
    {WL_GXR_FRAME_VTX_INVAL, p_frame_vtx_inval, 0},
    {WL_GXR_FRAME_TEX_INVAL, p_frame_tex_inval, 0},
    {WL_GXR_TMEM_ALIAS, p_tmem_alias, 0},
    {WL_GXR_TEX_MASKED, p_tex_masked, 0},
    {WL_GXR_TEX_UNFLUSHED, p_tex_unflushed, 0},
    {WL_GXR_SU_SCALE, p_su_scale, 0},
    {WL_GXR_CHAN_VTX_NOCOLOR, p_chan_vtx_nocolor, 0},
    {WL_GXR_LIT_NRM_ROWS, p_lit_nrm_rows, 0},
};

static WlGxRules g_r;

static void feed_all(void) {
    wl_gx_rules_init(&g_r);
    g_r.log = false;
    (void)wl_gx_rules_feed(&g_r, g_b, g_n, 0x00100000u);
}

TEST legal_stream_breaks_nothing(void) {
    St s = base();
    char text[256];

    g_n = 0;
    run(&s);
    draw(&s);
    // a frame as the runtime ends it: the display copy, the caches invalidated, a copy read back after its sync
    copy_disp();
    put8(0x48);
    inval_all();
    copy_tex(0x100000, 0, 16, 0);
    bp(0x43, s.pe);
    inval_all();
    draw(&s);
    copy_disp();
    // two maps sharing nothing, a C8 map with its own TLUT loaded
    s = two_stages();
    run(&s);
    s = c8(16);
    bp(0x64, 0x400000u >> 5);
    bp(0x65, 16u | 16u << 10);
    run(&s);
    feed_all();
    wl_gx_rules_counts_text(&g_r, text, sizeof text);
    ASSERT_EQm(text, 0u, wl_gx_rules_broken(&g_r));
    ASSERT(g_r.in_step);
    ASSERT_EQ(5u, g_r.primitives);
    ASSERT_EQ(2u, g_r.frames);
    ASSERT_EQ(0u, g_r.copies);
    PASS();
}

// wl_gx_begin_frame's stream for a frame that clears (gx_wii.c): the clear is a display copy, where a frame begins
// for the rules, so the frame's invalidations are sent after it as well as before. Card 33's boot sent them before it
// alone (draw 5 frame 1: frame-vtx-inval; GX.pdf E.3.2 p184); its frame-tex-inval was hidden by a texture copy's
// invalidation. Then a frame that does not clear.
static void begin_frame_stream(const St *s, bool inval_after_clear) {
    uint32_t f;

    for (f = 0; f < 2u; f++) {
        put8(0x48);
        inval_all();
        copy_disp(); // (clear_efb: the clear colour changed)
        if (inval_after_clear) {
            put8(0x48);
            inval_all();
        }
        run(s);
        copy_disp(); // (wl_gx_end_frame)
    }
    put8(0x48);
    inval_all();
    run(s);
    copy_disp();
}

TEST frame_invalidations_after_the_clearing_copy(void) {
    St s = base();
    char text[256];

    g_n = 0;
    begin_frame_stream(&s, false);
    feed_all();
    ASSERT_EQ(2u, g_r.count[WL_GXR_FRAME_VTX_INVAL]);
    ASSERT_EQ(2u, g_r.count[WL_GXR_FRAME_TEX_INVAL]);
    ASSERT_EQ(1u, g_r.cases[WL_GXR_FRAME_VTX_INVAL][0].frame); // (card 33's "frame 1")
    g_n = 0;
    begin_frame_stream(&s, true);
    feed_all();
    wl_gx_rules_counts_text(&g_r, text, sizeof text);
    ASSERT_EQm(text, 0u, wl_gx_rules_broken(&g_r));
    ASSERT_EQ(5u, g_r.frames);
    PASS();
}

// The coordinates' scale follows the map's size as GXBegin sends it, a flush after a load clears the hazard, the
// imask's as GXTexModeSync's (card 34's maps that kept their old texture: gx_direct_wii.c)
TEST texture_state_after_a_load(void) {
    St s = base();

    g_n = 0;
    state(&s);
    bp(0x30, 63);
    bp(0x31, 63);
    draw(&s); // (64x64: right)
    bp(0x88, 31u | 31u << 10 | 4u << 20); // (map 0 now 32x32: the scale not sent again)
    bp(0x0F, 0);
    draw(&s);
    bp(0x30, 31);
    bp(0x31, 31);
    draw(&s); // (sent: right again)
    bp(0x94, s.image3[0] + 0x4000u); // (another image, 512 KB on: no alias with the first, tmem-alias)
    draw(&s); // (no flush after the load)
    feed_all();
    ASSERT_EQ(1u, g_r.count[WL_GXR_SU_SCALE]);
    ASSERT_EQ(1u, g_r.cases[WL_GXR_SU_SCALE][0].draw);
    ASSERT_EQ(1u, g_r.count[WL_GXR_TEX_UNFLUSHED]);
    ASSERT_EQ(3u, g_r.cases[WL_GXR_TEX_UNFLUSHED][0].draw);
    ASSERT_EQ(0u, g_r.count[WL_GXR_TEX_MASKED]);
    ASSERT_EQ(1u, g_r.tex_flushes);
    ASSERT_EQ(1u, g_r.tex_syncs);
    // (map 0 made 32x32 at the same address with no whole invalidation: tmem-audit's tmem-alias, a third rule)
    ASSERT_EQ(2u, g_r.count[WL_GXR_TMEM_ALIAS]); // (draws 1 and 2 read the 32x32 image over the 64x64 one)
    ASSERT_EQ(4u, wl_gx_rules_broken(&g_r)); // (each rule's count summed: su-scale 1, tex-unflushed 1, tmem-alias 2)
    PASS();
}

TEST every_rule_has_a_plant(void) {
    uint64_t covered = 0;
    unsigned i;

    for (i = 0; i < sizeof k_plants / sizeof k_plants[0]; i++) {
        covered |= R(k_plants[i].rule);
    }
    ASSERT_EQ(WL_GXR_COUNT >= 64 ? ~(uint64_t)0 : (R(WL_GXR_COUNT % 64) - 1u), covered);
    PASS();
}

TEST each_plant_found(void) {
    static char why[256];
    unsigned i, rule;

    for (i = 0; i < sizeof k_plants / sizeof k_plants[0]; i++) {
        const Plant *p = &k_plants[i];

        g_n = 0;
        p->plant();
        feed_all();
        if (g_r.count[p->rule] == 0) {
            (void)snprintf(why, sizeof why, "%s not found", wl_gx_rule_name(p->rule));
            FAILm(why);
        }
        for (rule = 0; rule < WL_GXR_COUNT; rule++) {
            if (rule != p->rule && !(p->also & R(rule)) && g_r.count[rule] != 0) {
                (void)snprintf(why, sizeof why, "%s's plant also broke %s", wl_gx_rule_name(p->rule),
                               wl_gx_rule_name(rule));
                FAILm(why);
            }
        }
        // (its first case kept: the draw, the address, the register)
        if (g_r.cases[p->rule][0].at < 0x00100000u || g_r.cases[p->rule][0].at >= 0x00100000u + g_n) {
            (void)snprintf(why, sizeof why, "%s's case at %08x", wl_gx_rule_name(p->rule),
                           (unsigned)g_r.cases[p->rule][0].at);
            FAILm(why);
        }
    }
    PASS();
}

// dynlit: a lit channel's normal read by index from rows (the per-frame arrays' rows: +20 of 32 bytes; or 32-byte
// aligned rows of 32) breaks lit-nrm-rows, from a column of its own (12 bytes a vertex, aligned: the static arrays')
// or sent direct does not, nor rows read by an unlit channel; a lit channel's ambient the vertex's colour with none
// sent breaks chan-vtx-nocolor, the register's not, nor a channel past XF's count
TEST lit_normal_rows_and_channel_sources(void) {
    static const struct {
        uint32_t mode, array, stride, chan;
        bool rows;
    } k[] = {
        {3u, 0x00200014u, 32u, LIT_CHAN, true},  {3u, 0x00200000u, 32u, LIT_CHAN, true},
        {3u, 0x00200000u, 12u, LIT_CHAN, false}, {1u, 0x00200014u, 32u, LIT_CHAN, false},
        {3u, 0x00200014u, 32u, 0u, false},
    };
    char text[256];
    unsigned i;

    for (i = 0; i < sizeof k / sizeof k[0]; i++) {
        g_n = 0;
        lit_draw(k[i].mode, k[i].array, k[i].stride, k[i].chan);
        feed_all();
        wl_gx_rules_counts_text(&g_r, text, sizeof text);
        ASSERT_EQm(text, k[i].rows ? 1u : 0u, g_r.count[WL_GXR_LIT_NRM_ROWS]);
        // (a note, WL_GXR_NOTES: counted and kept, not broken)
        ASSERT_EQm(text, 0u, wl_gx_rules_broken(&g_r));
        ASSERT_EQm(text, 0u, g_r.broken_draws);
        ASSERT_EQm(text, k[i].rows ? 1u : 0u, wl_gx_rules_noted(&g_r));
        ASSERT_EQm(text, k[i].rows ? 1u : 0u, g_r.noted_draws);
        wl_gx_rules_notes_text(&g_r, text, sizeof text);
        ASSERT_STR_EQ(k[i].rows ? "lit-nrm-rows 1" : "none", text);
        wl_gx_rules_counts_text(&g_r, text, sizeof text);
        ASSERT_STR_EQ("none", text);
    }
    g_n = 0;
    lit_draw(1u, 0, 0, LIT_CHAN | 1u << 6); // (the ambient the vertex's: colour 0 is sent)
    feed_all();
    ASSERT_EQ(0u, wl_gx_rules_broken(&g_r));
    {
        St s = base();

        g_n = 0;
        s.vcd_lo = 1u << 9;
        s.xf_in = 1u << 4;
        s.vertex_bytes = 20;
        state(&s);
        xf(0x100E, LIT_CHAN | 1u << 6); // (lit, its ambient the vertex's colour, none sent)
        xf(0x100F, 1u);                // (COLOR1's material the vertex's: past XF's one channel, not rasterized)
        draw(&s);
        xf(0x100E, LIT_CHAN);
        draw(&s);
        feed_all();
        ASSERT_EQ(1u, g_r.count[WL_GXR_CHAN_VTX_NOCOLOR]);
        ASSERT_EQ(0u, g_r.cases[WL_GXR_CHAN_VTX_NOCOLOR][0].draw);
        ASSERT_EQ(1u, wl_gx_rules_broken(&g_r));
        ASSERT_EQ(1u, g_r.broken_draws);
        ASSERT_EQ(0u, wl_gx_rules_noted(&g_r));
    }
    PASS();
}

TEST draw_rules_count_draws(void) {
    St s = base();

    g_n = 0;
    s.mode0[0] |= 1u << 19; // (anisotropy without trilinear: every draw with it)
    run(&s);
    draw(&s);
    draw(&s);
    feed_all();
    ASSERT_EQ(3u, g_r.count[WL_GXR_TEX_ANISO]);
    ASSERT_EQ(3u, g_r.broken_draws);
    ASSERT_EQ(0u, g_r.cases[WL_GXR_TEX_ANISO][0].draw);
    ASSERT_EQ(2u, g_r.cases[WL_GXR_TEX_ANISO][2].draw);
    ASSERT_EQ((uint32_t)WL_GXR_SPACE_BP << 16 | 0x80u, g_r.cases[WL_GXR_TEX_ANISO][0].reg);
    PASS();
}

// a primitive cut by the feed's end: checked once, its vertices skipped in the next feed; a command cut: fed again
TEST cut_across_feeds(void) {
    St s = base();
    uint32_t prim_at, got, at;

    g_n = 0;
    state(&s);
    s.count = 30;
    s.tref0 |= 1u << 3; // (a rule, to count the checks)
    bp(0x28, s.tref0);
    prim_at = g_n;
    draw(&s);
    bp(0x41, s.cmode0); // (a command after it, to be cut)
    wl_gx_rules_init(&g_r);
    g_r.log = false;
    got = wl_gx_rules_feed(&g_r, g_b, prim_at + 100u, 0);
    ASSERT_EQ(prim_at + 100u, got);
    ASSERT_EQ(1u, g_r.primitives);
    ASSERT_EQ(3u + 30u * 24u - 100u, g_r.skip);
    at = got;
    got = wl_gx_rules_feed(&g_r, g_b + at, g_n - at - 2u, at); // (the BP write cut 2 bytes short)
    ASSERT_EQ(g_r.skip, 0u);
    ASSERT_EQ(g_n - at - 5u, got);
    at += got;
    got = wl_gx_rules_feed(&g_r, g_b + at, g_n - at, at);
    ASSERT_EQ(5u, got);
    ASSERT_EQ(1u, g_r.primitives);
    ASSERT_EQ(1u, g_r.count[WL_GXR_TEV_COORD]);
    ASSERT(g_r.in_step);
    ASSERT_EQ(s.cmode0, g_r.bp[0x41]);
    PASS();
}

TEST bp_mask_applies_to_next_write(void) {
    St s = base();

    g_n = 0;
    run(&s);
    bp(0xFE, 7u << 16);      // (the indirect stage count only, as GX_SetCoPlanar masks its bit)
    bp(0x00, 0xFFFFFFu);     // all ones: only bits 16-18 taken
    bp(0x41, s.cmode0 | 3u); // the mask spent: a whole write (blend and logic)
    draw(&s);
    feed_all();
    ASSERT_EQ(s.genmode | 7u << 16, g_r.bp[0x00]);
    ASSERT_EQ(1u, g_r.count[WL_GXR_GENMODE_COUNTS]);
    ASSERT_EQ(1u, g_r.count[WL_GXR_BLEND_LOGIC]);
    PASS();
}

TEST unknown_size_stops_the_feed(void) {
    St s = base();

    g_n = 0;
    draw(&s); // (no descriptor seen yet)
    feed_all();
    ASSERT_FALSE(g_r.in_step);
    ASSERT_EQ(1u, g_r.unknown_size);
    ASSERT_EQ(0u, wl_gx_rules_broken(&g_r));
    wl_gx_rules_restart(&g_r);
    ASSERT(g_r.in_step);
    PASS();
}

// tmem-alias: another texture made where one was read is legal once the texture cache is invalidated between
// (GX.pdf 8.7 p83), and the same texture read again is one image; a map larger than its region is counted, not a rule
TEST tmem_alias_after_invalidation_and_region_short(void) {
    St s = base();

    g_n = 0;
    run(&s);
    draw(&s);
    inval_all();
    s.image0[0] = 31u | 31u << 10 | 4u << 20; // (32x32 where the 64x64 was)
    run(&s);
    s.image0[0] = 255u | 255u << 10 | 4u << 20; // (256x256 RGB565: 128 KB in its 32K region)
    s.image3[0] = 0x200000u >> 5;
    run(&s);
    feed_all();
    ASSERT_EQ(0u, g_r.count[WL_GXR_TMEM_ALIAS]);
    ASSERT_EQ(0u, wl_gx_rules_broken(&g_r));
    ASSERT_EQ(1u, g_r.region_short_draws);
    ASSERT_EQ(2u, g_r.image_count); // (the 32x32 and the 256x256: the 64x64 forgotten at the invalidation)
    ASSERT_EQ(0u, g_r.images_lost);
    PASS();
}

SUITE(gx_rules) {
    RUN_TEST(tmem_alias_after_invalidation_and_region_short);
    RUN_TEST(legal_stream_breaks_nothing);
    RUN_TEST(frame_invalidations_after_the_clearing_copy);
    RUN_TEST(texture_state_after_a_load);
    RUN_TEST(every_rule_has_a_plant);
    RUN_TEST(each_plant_found);
    RUN_TEST(draw_rules_count_draws);
    RUN_TEST(lit_normal_rows_and_channel_sources);
    RUN_TEST(cut_across_feeds);
    RUN_TEST(bp_mask_applies_to_next_write);
    RUN_TEST(unknown_size_stops_the_feed);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_rules);
    GREATEST_MAIN_END();
}
