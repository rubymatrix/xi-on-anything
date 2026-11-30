// SPDX-License-Identifier: MIT
// A stand-in for the TEV part of libogc's <ogc/gx.h> (test only): the constants with libogc's
// values, and calls that record the state they would write, so wl/platform/wii/tev_wii.c
// can be compiled and run on the host. tev_wii.c's static asserts compare tev.h against these
// values; the Wii build compares them against the real header.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef struct {
    u8 r, g, b, a;
} GXColor;

#define GX_TRUE 1
#define GX_FALSE 0

#define GX_COLOR0A0 4
#define GX_COLOR1A1 5
#define GX_COLORZERO 6
#define GX_COLORNULL 0xff
#define GX_DISABLE 0
#define GX_ENABLE 1
#define GX_SRC_REG 0
#define GX_SRC_VTX 1
#define GX_LIGHTNULL 0
#define GX_DF_NONE 0
#define GX_AF_NONE 2
#define GX_TEXCOORD0 0
#define GX_TEXCOORDNULL 0xff
#define GX_TEXMAP0 0
#define GX_MAX_TEXMAP 8
#define GX_TEXMAP_NULL 0xff

#define GX_CC_CPREV 0
#define GX_CC_APREV 1
#define GX_CC_C0 2
#define GX_CC_A0 3
#define GX_CC_C1 4
#define GX_CC_A1 5
#define GX_CC_C2 6
#define GX_CC_A2 7
#define GX_CC_TEXC 8
#define GX_CC_TEXA 9
#define GX_CC_RASC 10
#define GX_CC_RASA 11
#define GX_CC_ONE 12
#define GX_CC_HALF 13
#define GX_CC_KONST 14
#define GX_CC_ZERO 15
#define GX_CA_APREV 0
#define GX_CA_A0 1
#define GX_CA_A1 2
#define GX_CA_A2 3
#define GX_CA_TEXA 4
#define GX_CA_RASA 5
#define GX_CA_KONST 6
#define GX_CA_ZERO 7

#define GX_TEVSTAGE0 0
#define GX_MAX_TEVSTAGE 16
#define GX_TEV_ADD 0
#define GX_TEV_SUB 1
#define GX_TEV_COMP_R8_GT 8
#define GX_TEV_COMP_R8_EQ 9
#define GX_TEV_COMP_GR16_GT 10
#define GX_TEV_COMP_GR16_EQ 11
#define GX_TEV_COMP_BGR24_GT 12
#define GX_TEV_COMP_BGR24_EQ 13
#define GX_TEV_COMP_RGB8_GT 14
#define GX_TEV_COMP_RGB8_EQ 15
#define GX_TEV_COMP_A8_GT GX_TEV_COMP_RGB8_GT
#define GX_TEV_COMP_A8_EQ GX_TEV_COMP_RGB8_EQ
#define GX_TB_ZERO 0
#define GX_TB_ADDHALF 1
#define GX_TB_SUBHALF 2
#define GX_MAX_TEVBIAS 3
#define GX_CS_SCALE_1 0
#define GX_CS_SCALE_2 1
#define GX_CS_SCALE_4 2
#define GX_CS_DIVIDE_2 3
#define GX_MAX_TEVSCALE 4
#define GX_TEVPREV 0
#define GX_TEVREG0 1
#define GX_TEVREG1 2
#define GX_TEVREG2 3
#define GX_MAX_TEVREG 4

#define GX_KCOLOR0 0
#define GX_KCOLOR_MAX 4
#define GX_TEV_KCSEL_1 0x00
#define GX_TEV_KCSEL_1_2 0x04
#define GX_TEV_KCSEL_1_8 0x07
#define GX_TEV_KCSEL_K0 0x0C
#define GX_TEV_KCSEL_K0_R 0x10
#define GX_TEV_KCSEL_K0_G 0x14
#define GX_TEV_KCSEL_K0_B 0x18
#define GX_TEV_KCSEL_K0_A 0x1C
#define GX_TEV_KCSEL_K3_A 0x1F
#define GX_TEV_KASEL_1 0x00
#define GX_TEV_KASEL_1_8 0x07
#define GX_TEV_KASEL_K0_R 0x10
#define GX_TEV_KASEL_K0_G 0x14
#define GX_TEV_KASEL_K0_B 0x18
#define GX_TEV_KASEL_K0_A 0x1C
#define GX_TEV_KASEL_K3_A 0x1F
#define GX_MAX_TEVSWAP 4
#define GX_CH_RED 0
#define GX_CH_GREEN 1
#define GX_CH_BLUE 2
#define GX_CH_ALPHA 3

// GX_SetTevOp modes
#define GX_MODULATE 0
#define GX_REPLACE 3
#define GX_PASSCLR 4

// The rest, for the render targets (wii/gx_target_wii.c), with libogc's values
typedef float f32;
typedef f32 Mtx[3][4];
typedef f32 Mtx44[4][4];
typedef struct {
    void *image;
    u16 w, h; // (the lazy model's: its size and wrap, as libogc's object words hold them)
    u8 format, wrap_s, wrap_t;
} GXTexObj;
#define GX_TF_RGB565 0x4
#define GX_TF_RGBA8 0x6
#define GX_TF_Z8 0x11
#define GX_TF_Z24X8 0x16
#define GX_CLAMP 0
#define GX_NEAR 0
#define GX_LINEAR 1
#define GX_TEXMAP1 1
#define GX_TEV_SWAP0 0
#define GX_TEVSTAGE1 1
#define GX_ZT_DISABLE 0
#define GX_ZT_REPLACE 2
#define GX_QUADS 0x80
#define GX_VTXFMT0 0
#define GX_VA_POS 9
#define GX_VA_TEX0 13
#define GX_POS_XYZ 1
#define GX_F32 4
#define GX_TEX_ST 1
#define GX_TG_MTX2x4 1
#define GX_TG_TEX0 4
#define GX_IDENTITY 60
#define GX_PNMTX0 0
#define GX_DIRECT 1
#define GX_ORTHOGRAPHIC 1
#define GX_BM_NONE 0
#define GX_BL_ZERO 0
#define GX_BL_ONE 1
#define GX_LO_CLEAR 0
#define GX_ALWAYS 7
#define GX_AOP_AND 0
#define GX_CULL_NONE 0
#define GX_FOG_NONE 0

// The vertex descriptor and formats (wii/gx_flush_wii.c), with libogc's values
#define GX_TRIANGLES 0x90
#define GX_TRIANGLESTRIP 0x98
#define GX_VA_PNMTXIDX 0
#define GX_VA_TEX7MTXIDX 8
#define GX_VA_NRM 10
#define GX_VA_CLR0 11
#define GX_VA_CLR1 12
#define GX_VA_TEX7 20
#define GX_VA_MAXATTR 26
#define GX_VA_NULL 0xff
#define GX_MAX_VTXDESC_LISTSIZE (GX_VA_MAXATTR + 1)
#define GX_NONE 0
#define GX_INDEX8 2
#define GX_INDEX16 3
#define GX_U8 0
#define GX_S8 1
#define GX_U16 2
#define GX_S16 3
#define GX_RGB565 0
#define GX_RGBA8 5
#define GX_POS_XY 0
#define GX_NRM_XYZ 0
#define GX_TEX_S 0
#define GX_CLR_RGBA 1
typedef struct {
    u8 attr;
    u8 type;
} GXVtxDesc;
void GX_GetVtxDescv(GXVtxDesc *attr_list);
// the FIFO's vertex writes: logged with the bytes written so far (g_gx_stub.fifo_bytes)
void GX_Color1u32(u32 clr);
void GX_Position1x8(u8 index);

// What the stub logs: one line per call, "GX_Name arguments" (gx_stub_logf), in the order called.
// Memory a test names (gx_stub_name_memory) shows by name where a call takes it.
#define GX_STUB_LOG_LINES 512
#define GX_STUB_LOG_WIDTH 112
extern char g_gx_stub_log[GX_STUB_LOG_LINES][GX_STUB_LOG_WIDTH];
extern unsigned g_gx_stub_log_count;
void gx_stub_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void gx_stub_name_memory(const void *address, const char *name);
void gx_stub_clear_names(void);
const char *gx_stub_name(const void *address);

typedef struct {
    u8 texcoord;
    u32 texmap;
    u8 color;
    u8 ras_swap, tex_swap, kcsel, kasel;
    u8 cin[4], cop, cbias, cscale, cclamp, creg;
    u8 ain[4], aop, abias, ascale, aclamp, areg;
} GxStubStage;

typedef struct {
    GxStubStage stage[GX_MAX_TEVSTAGE];
    u8 num_stages, num_chans, num_texgens;
    u8 swap[4][4];
    GXColor kcolor[4];
    GXColor reg[4];
    unsigned calls;
    // the vertex descriptor (GX_SetVtxDesc), and the vertex bytes written into the FIFO
    u8 desc[GX_VA_TEX7 + 1];
    unsigned long fifo_bytes;
} GxStub;

extern GxStub g_gx_stub;
void gx_stub_reset(void);

void GX_SetNumTevStages(u8 num);
void GX_SetNumChans(u8 num);
void GX_SetChanCtrl(s32 channel, u8 enable, u8 ambsrc, u8 matsrc, u8 litmask, u8 diff_fn, u8 attn_fn);
void GX_SetNumTexGens(u32 num);
void GX_SetTevOrder(u8 stage, u8 texcoord, u32 texmap, u8 color);
void GX_SetTevSwapMode(u8 stage, u8 ras_sel, u8 tex_sel);
void GX_SetTevSwapModeTable(u8 id, u8 r, u8 g, u8 b, u8 a);
void GX_SetTevKColor(u8 id, GXColor c);
void GX_SetTevColor(u8 id, GXColor c);
void GX_SetTevKColorSel(u8 stage, u8 sel);
void GX_SetTevKAlphaSel(u8 stage, u8 sel);
void GX_SetTevColorIn(u8 stage, u8 a, u8 b, u8 c, u8 d);
void GX_SetTevAlphaIn(u8 stage, u8 a, u8 b, u8 c, u8 d);
void GX_SetTevColorOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 reg);
void GX_SetTevAlphaOp(u8 stage, u8 op, u8 bias, u8 scale, u8 clamp, u8 reg);
void GX_SetTevOp(u8 stage, u8 mode);

void GX_SetTexCopySrc(u16 left, u16 top, u16 w, u16 h);
void GX_SetTexCopyDst(u16 w, u16 h, u32 format, u8 mipmap);
void GX_CopyTex(void *dest, u8 clear);
void GX_PixModeSync(void);
void GX_DrawDone(void);
void GX_TexModeSync(void);
void GX_SetCopyClear(GXColor color, u32 zvalue);
void GX_InvalidateTexAll(void);
void GX_SetScissor(u32 x, u32 y, u32 w, u32 h);
void GX_LoadProjectionMtx(Mtx44 m, u8 type);
void GX_SetViewport(f32 x, f32 y, f32 w, f32 h, f32 near, f32 far);
void GX_SetBlendMode(u8 type, u8 src, u8 dst, u8 op);
void GX_SetAlphaCompare(u8 comp0, u8 ref0, u8 aop, u8 comp1, u8 ref1);
void GX_SetCullMode(u8 mode);
void GX_SetNumIndStages(u8 num);
void GX_SetTevDirect(u8 stage);
void GX_SetZTexture(u8 op, u8 format, u32 bias);
void GX_SetZCompLoc(u8 before_tex);
void GX_SetDither(u8 dither);
void GX_SetFog(u8 type, f32 startz, f32 endz, f32 nearz, f32 farz, GXColor col);
void guMtxIdentity(Mtx m);
void GX_LoadPosMtxImm(Mtx m, u32 id);
void GX_SetCurrentMtx(u32 id);
void GX_ClearVtxDesc(void);
void GX_SetVtxDesc(u8 attr, u8 type);
void GX_SetVtxAttrFmt(u8 fmt, u32 attr, u32 comp_type, u32 comp_size, u32 frac);
void GX_SetTexCoordGen(u16 coord, u32 type, u32 src, u32 mtx);
void GX_Begin(u8 prim, u8 fmt, u16 count);
void GX_Position3f32(f32 x, f32 y, f32 z);
void GX_TexCoord2f32(f32 s, f32 t);
void GX_End(void);
void GX_InitTexObj(GXTexObj *obj, void *image, u16 w, u16 h, u8 format, u8 wrap_s, u8 wrap_t, u8 mipmap);
void GX_InitTexObjFilterMode(GXTexObj *obj, u8 min, u8 mag);
void GX_LoadTexObj(GXTexObj *obj, u8 map);
// (as libogc's: the image's address as its register holds it, physical: (pointer & ~0xC0000000) >> 5 << 5)
void *GX_GetTexObjData(const GXTexObj *obj);
void GX_SetColorUpdate(u8 enable);
void GX_SetAlphaUpdate(u8 enable);
void GX_SetZMode(u8 enable, u8 func, u8 update);

// ---- libogc's lazy state (xi W5-1: wl/platform/wii/gx_raw_wii.c's tests) -------------------------------------------
// libogc 3.1.0 (libogc.a's gx.o, disassembled; docs/wii.md "Zone raw lists: libogc's lazy state after the list") keeps
// copies of GX's packed registers and writes some lazily: a setter stores its copy and raises a bit of its dirty word
// (__gxregs + 0x30), and __GX_SetDirtyState writes the copies of the bits raised at the next GX_Begin, GX_CallDispList or
// GX_Flush. Modelled here for the registers a zone draw's raw list holds and libogc rewrites from its copies: the texture
// coordinates' scales (bit 0x0001, BP 0x30-0x3F: __GX_SetSUTexRegs from the stage count of its genMode copy, its TEV
// orders' maps and coordinates, and each map's size and wrap as its last GX_LoadTexObj gave them), genMode (0x0004, BP
// 0x00: here its stage, colour and coordinate counts), the TEV orders (BP 0x28-0x2F, written at once from the copy whose
// one half GX_SetTevOrder sets), the PE control (BP 0x43: GX_SetZCompLoc's copy, GX_PixModeSync's write) and the
// channels' bits (0x0F00, 0xF000: XF, no BP effect here). The hardware: BP's registers as the FIFO set them, a display
// list's BP writes included (GX_CallDispList: the lazy flush first, then the list's commands, which no copy sees).
// (c217) Also the layout's packed registers: genMode's cull mode (GX_SetCullMode, 0x0004) and its coordinate and colour
// counts' XF copies (0x02000000: XF 0x103F; 0x01000000: XF 0x1009), the vertex descriptor (0x0008: CP 0x50/0x60 and XF
// 0x1008), the vertex formats (0x0010: CP 0x70-0x97 of the formats raised), the generators (0x00010000 << n: XF 0x1040 + n
// and 0x1050 + n), the matrix indices (0x04000000: CP 0x30/0x40 and XF 0x1018/0x1019, whole, from the copies: any
// generator's set, GX_SetCurrentMtx) and the channels' controls (0xF000: XF 0x100E-0x1011); CP's and XF's registers as the
// FIFO and a display list wrote them (libogc 3.1.0's __GX_SetDirtyState and setters, gx.c).
#define WL_GX_STUB 1 // (gx_raw_wii.c: libogc's dirty word and the BP writes are the model's)
#define GX_TEXMAP2 2
#define GX_TEXCOORD1 1
#define GX_REPEAT 1
#define GX_TF_I8 0x1
#define GX_CULL_FRONT 1
#define GX_CULL_BACK 2
#define GX_CULL_ALL 3
#define GX_VTXFMT7 7
#define GX_TEXMTX0 30
#define GX_TEXMTX1 33
#define GX_TG_MTX3x4 0
#define GX_TG_POS 0
#define GX_DTTIDENTITY 125
#define GX_DTTMTX0 64
#define GX_STUB_XF_REGS 0x60u // (XF 0x1000-0x105F)
typedef struct {
    u32 dirty;            // libogc's dirty word
    u32 gen_mode;         // genMode's copy (BP 0x00)
    u32 ras_order[11];    // the TEV orders' copies ([3 + stage / 2]: BP 0x28-0x2F)
    u32 tev_tex_map[16];  // the stages' maps as GX_SetTevOrder was given them
    u32 tex_coord_enable; // bit n: stage n has a coordinate
    u32 map_size[8];      // a map's image 0 word (its width - 1, height - 1, format) as its last load
    u32 map_wrap[8];      // a map's mode 0 word (wrap s, wrap t)
    u32 su_s[8], su_t[8]; // the coordinates' scales' copies (BP 0x30 + 2n, 0x31 + 2n)
    u32 pe_cntrl;         // the PE control's copy (BP 0x43)
    u32 mtx_idx_lo;       // the matrix indices' copies: the position's and coordinates 0-3's (CP 0x30, XF 0x1018)
    u32 mtx_idx_hi;       // coordinates 4-7's (CP 0x40, XF 0x1019)
    u32 vcd_lo, vcd_hi;   // the vertex descriptor's copies (CP 0x50, 0x60)
    u32 vat[8][3];        // the vertex formats' copies (CP 0x70 + f, 0x80 + f, 0x90 + f)
    u32 vat_raised;       // bit f: format f's copies owed (libogc's VATTable)
    u32 tex_gen[8], tex_gen2[8]; // the generators' copies (XF 0x1040 + n, 0x1050 + n)
    u32 chan_ctrl[4];     // the channels' controls' copies (XF 0x100E-0x1011: colour 0, colour 1, alpha 0, alpha 1)
    u32 bp[256];          // the hardware's BP registers (24 bits) as the FIFO wrote them
    u32 bp_known[8];      // bit r: BP register r written
    u32 bp_mask;          // BP 0xFE's mask for the next write
    u32 cp[256];          // the hardware's CP registers as the FIFO and a list wrote them
    u32 cp_known[8];      // bit r: CP register r written
    u32 xf[GX_STUB_XF_REGS];             // the hardware's XF registers 0x1000-0x105F
    u32 xf_known[GX_STUB_XF_REGS / 32u]; // bit a - 0x1000: written
    unsigned flushes, scales_written, lists_called;
} GxStubLazy;
extern GxStubLazy g_gx_stub_lazy;
// libogc's dirty word (gx_raw_wii.c's lazy_word on the console: __gxregs + 0x30 found in GX_Flush's code)
volatile u32 *gx_stub_lazy_word(void);
// a BP register's write into the FIFO (the gather pipe's 0x61 and its word)
void gx_stub_bp(u32 word);
// a CP register's write (0x08, its number, its word) and an XF register's (0x10: 0x1000-0x105F modelled)
void gx_stub_cp(u32 reg, u32 value);
void gx_stub_xf(u32 address, u32 value);
void GX_SetTexCoordGen2(u16 coord, u32 type, u32 src, u32 mtx, u32 normalize, u32 postmtx);
void GX_Flush(void);
void GX_CallDispList(void *list, u32 bytes);
// (xi packet runtime, slice 2) a list's CALL written to the pipe by hand: its commands, no lazy flush first
void gx_stub_call_raw(const void *list, u32 bytes);
void GX_SetChanAmbColor(s32 channel, GXColor color);
void GX_SetChanMatColor(s32 channel, GXColor color);
