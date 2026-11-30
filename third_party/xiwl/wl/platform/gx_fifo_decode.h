// SPDX-License-Identifier: MIT
// The FIFO's commands decoded as the command processor reads them (the GPU hang report's window,
// wii/gx_hang_wii.c, and the FIFO read back's, the switch "fifoverify"): one command at a time (BP,
// CP and XF register loads, the indexed XF loads, a display list's call, the vertex cache's
// invalidation, primitives with their vertices), with the state a primitive's size depends on (the
// CP's vertex descriptor and attribute formats) and the transform unit's state the rules below check
// (the matrix indices, the texture coordinate generators, the input and output counts), learnt from
// the loads decoded. What was not seen is not known: a rule is checked only on what the bytes showed.
// Free of libogc, so that a host test drives it with synthetic bytes.
//
// A primitive's vertex size comes from the descriptor and the format when both were decoded, else
// from the caller's `vertex_bytes` hook (the hang report's primitive events carry their layout's size).
// A start inside a command is found by wl_gx_fifo_decode_sync: of the 32 starts after an address the
// FIFO's write pointer gave (the gather pipe moves it by 32 bytes), the one that decodes furthest, and of
// those the one with the fewest commands no writer sends (a primitive breaking a rule, a primitive of no
// vertices among them; a CP load of a register libogc never loads): a command's tail can read as such
// commands and meet the true reading a few bytes on.
#ifndef WL_PLATFORM_GX_FIFO_DECODE_H
#define WL_PLATFORM_GX_FIFO_DECODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    WL_GX_CMD_NOP,          // 0x00
    WL_GX_CMD_BP,           // 0x61 rr vvvvvv
    WL_GX_CMD_CP,           // 0x08 rr vvvvvvvv
    WL_GX_CMD_XF,           // 0x10 (count - 1) << 16 | address, then the words
    WL_GX_CMD_XF_INDEXED,   // 0x20/0x28/0x30/0x38 index << 16 | (count - 1) << 12 | address
    WL_GX_CMD_CALL,         // 0x40 address size
    WL_GX_CMD_METRICS,      // 0x44
    WL_GX_CMD_INVAL_VC,     // 0x48
    WL_GX_CMD_PRIMITIVE,    // 0x80-0xBF: kind | format, count, the vertices
    WL_GX_CMD_BAD,          // no command GX knows: the reading is out of step
    WL_GX_CMD_SHORT,        // the bytes end inside the command
    WL_GX_CMD_SIZE_UNKNOWN, // a primitive whose vertex size is not known
} WlGxCmdKind;

// The rules (WlGxCmd.rules): what the SDK keeps true and the GPU is not known to survive otherwise.
enum {
    WL_GX_RULE_TEXGEN_TYPE = 1u << 0,   // a generator's type past colour 1 (XF 0x1040+n bits 4-6)
    WL_GX_RULE_TEXGEN_SOURCE = 1u << 1, // a generator's source row past texture coordinate 7 (bits 7-11)
    WL_GX_RULE_TEXGEN_INPUT = 1u << 2,  // at a primitive: a generator reads an input the vertex does not send
    WL_GX_RULE_POST_MATRIX = 1u << 3,   // a post-transform matrix whose rows pass 63 (index > 61)
    WL_GX_RULE_POS_MATRIX = 1u << 4,    // a position/normal matrix index whose rows pass 63 (> 61)
    WL_GX_RULE_TEX_MATRIX = 1u << 5,    // a texture matrix index whose rows pass 63 (> 61 for 3x4, > 62 2x4)
    WL_GX_RULE_COUNTS = 1u << 6,        // an XF count out of range (generators > 8, colours > 2, inputs)
    WL_GX_RULE_VCD_XF = 1u << 7,        // at a primitive: the CP's descriptor and XF's input counts differ
    WL_GX_RULE_GENMODE = 1u << 8,       // at a primitive: BP's generator/channel counts and XF's differ
    WL_GX_RULE_NO_OUTPUT = 1u << 9,     // at a primitive: no colour channel and no generator
    WL_GX_RULE_EMBOSS = 1u << 10,       // an emboss generator whose source is not an earlier generator
    WL_GX_RULE_NO_POSITION = 1u << 11,  // at a primitive: the descriptor sends no position
    WL_GX_RULE_ZERO_COUNT = 1u << 12,   // a primitive of no vertices
    WL_GX_RULES = 13
};

typedef struct WlGxDecode {
    // the CP's: descriptor (0x50, 0x60), formats (0x70+f, 0x80+f, 0x90+f), matrix indices (0x30, 0x40)
    uint32_t vcd[2], vat[8][3], cp_matidx[2];
    uint8_t vcd_known;    // bit n: vcd[n]
    uint8_t vat_known[8]; // bit k: vat[f][k]
    uint8_t cp_matidx_known;
    // XF's: matrix indices (0x1018, 0x1019), input counts (0x1008), colours (0x1009), dual texture
    // (0x1012), generators (0x103F), each generator (0x1040+n) and its post matrix (0x1050+n)
    uint32_t xf_matidx[2], xf_in, xf_colors, xf_dualtex, xf_texgens, xf_texgen[8], xf_post[8];
    uint8_t xf_matidx_known;
    uint8_t xf_texgen_known, xf_post_known;
    // XF's channel controls (0x100E COLOR0, 0x100F COLOR1, 0x1010 ALPHA0, 0x1011 ALPHA1), bit n of xf_chan_known
    uint32_t xf_chan[4];
    uint8_t xf_chan_known;
    bool xf_in_known, xf_colors_known, xf_dualtex_known, xf_texgens_known;
    // BP's generation mode (register 0x00)
    uint32_t genmode;
    bool genmode_known;
    // a primitive's vertex bytes when the state does not give them (0: not known)
    uint32_t (*vertex_bytes)(void *user, uint32_t at, unsigned format);
    void *user;
} WlGxDecode;

typedef struct {
    WlGxCmdKind kind;
    uint8_t opcode;
    uint32_t at, bytes;
    uint32_t reg;          // BP's, CP's register; XF's first address; an indexed load's address
    uint32_t value;        // BP's 24 bits, CP's word, XF's first word; an indexed load's index
    uint32_t count;        // XF's words, an indexed load's; a primitive's vertices
    uint32_t vertex_bytes; // a primitive's
    bool size_from_state;  // a primitive's size from the decoded descriptor (else the hook's)
    uint32_t rules;        // WL_GX_RULE_* broken by this command (a primitive: by the state it draws with)
} WlGxCmd;

void wl_gx_fifo_decode_init(WlGxDecode *s);
// The command at b[at..n): *out filled, the state learnt; its bytes (0: BAD, SHORT or SIZE_UNKNOWN).
uint32_t wl_gx_fifo_decode_one(WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t at, WlGxCmd *out);
// A format's vertex bytes from the decoded descriptor and format (0: not all known).
uint32_t wl_gx_fifo_decode_vertex_bytes(const WlGxDecode *s, unsigned format);
// How far a decode from `at` goes (n when it reaches the end, a command cut there included), on a
// copy of the state.
uint32_t wl_gx_fifo_decode_reach(const WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t at);
// Of the starts from .. from + 31 (below n), the one that decodes furthest (the first of equals);
// its reach in *reach.
uint32_t wl_gx_fifo_decode_sync(const WlGxDecode *s, const uint8_t *b, uint32_t n, uint32_t from, uint32_t *reach);
// A rule's short name (bit index 0 .. WL_GX_RULES - 1).
const char *wl_gx_fifo_rule_name(unsigned bit);
// The command as text ("BP 28 0123ab", "XF 1040 x2 00000280", "PRIM tris/7 1350 x 10 B"); its length.
size_t wl_gx_fifo_cmd_text(const WlGxCmd *c, char *out, size_t size);

#endif
