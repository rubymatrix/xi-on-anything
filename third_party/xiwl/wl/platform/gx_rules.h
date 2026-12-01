// SPDX-License-Identifier: MIT
// The GX command stream checked against the hardware's rules: every command the FIFO carries decoded
// (gx_fifo_decode.h: BP, CP and XF register loads, primitives), the registers they leave tracked, and at
// each primitive the state it draws with checked against the rules the Revolution SDK and the GameCube
// Graphics Programmer's Guide state (each rule's source in wl_gx_rule_source): the TEV's stage, coordinate,
// channel and indirect counts, texture fields, TMEM regions against their banks, each other and the TLUTs
// loaded, the TLUTs' alignment and what last wrote them, the vertex descriptor against the formats and the
// arrays, the matrix indices' two copies, EFB copies' rectangles, formats and strides, and the syncs the SDK
// requires (GXPixModeSync and a texture cache invalidation between an EFB copy and a draw that reads it,
// the vertex and texture caches invalidated once a frame). A command GX cannot read where one is due (the
// stream out of step: the GPU misreads it too) is counted as a rule of its own.
//
// What was not seen is not known: a rule is checked only on registers the bytes fed have written. The
// console's feed (wii/gx_direct_wii.c, armed with the switch fifoverify) reads the FIFO's ring behind the
// write pointer; the host's tests feed synthetic bytes. Vertex data is skipped by its size, never read.
// Each broken rule is counted (a draw-time rule once a draw), its first WL_GX_RULES_LOGGED cases logged
// ("GXRULES": the draw, the register and its value, the rule's source) and kept in `cases`.
// Free of libogc.
#ifndef WL_PLATFORM_GX_RULES_H
#define WL_PLATFORM_GX_RULES_H

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_fifo_decode.h"

typedef enum {
    // the decoder's (gx_fifo_decode.h's WL_GX_RULE_*, in its order)
    WL_GXR_TEXGEN_TYPE,
    WL_GXR_TEXGEN_SOURCE,
    WL_GXR_TEXGEN_INPUT,
    WL_GXR_POST_MATRIX,
    WL_GXR_POS_MATRIX,
    WL_GXR_TEX_MATRIX,
    WL_GXR_XF_COUNTS,
    WL_GXR_VCD_XF,
    WL_GXR_GENMODE_XF,
    WL_GXR_NO_OUTPUT,
    WL_GXR_EMBOSS,
    WL_GXR_NO_POSITION,
    WL_GXR_ZERO_COUNT,
    // the stream
    WL_GXR_OUT_OF_STEP, // a command GX does not know where one is due
    // vertices (CP)
    WL_GXR_PRIM_COUNT,    // a primitive's vertex count its kind cannot take
    WL_GXR_VCD_TEX_GAP,   // coordinates not enabled consecutively from TEX0
    WL_GXR_COLOR1_ALONE,  // CLR1 without CLR0
    WL_GXR_MTXIDX_ONLY,   // a vertex of a position index and matrix indices alone (HW2 errata 1.3)
    WL_GXR_VAT_FORMAT,    // an attribute's component type GX has none for (normals: signed only)
    WL_GXR_VAT_REVISION,  // VAT A bit 30 or VAT B bit 31 clear (GXInit's revision bits)
    WL_GXR_ARRAY_NULL,    // an indexed attribute whose array base is 0
    WL_GXR_ARRAY_ALIGN,   // an indexed attribute's array base not 4-byte aligned
    WL_GXR_ARRAY_STRIDE,  // an indexed attribute's stride, not 0, below its element's bytes
    WL_GXR_MATIDX_CP_XF,  // the CP's and XF's matrix indices differ
    // the TEV and the pixel engine (BP)
    WL_GXR_GENMODE_COUNTS, // GEN_MODE: generators > 8, channels > 2, indirect stages > 4
    WL_GXR_TEV_COORD,      // an enabled stage's coordinate past the generated ones
    WL_GXR_TEV_COLOR,      // a stage reads a colour channel not rasterized (or an id GX has none for)
    WL_GXR_TEV_LAST_PREV,  // the last stage's colour or alpha not written to PREV
    WL_GXR_TEV_BUMP_STAGE0, // GX_ALPHA_BUMP(N) on stage 0
    WL_GXR_TEV_BROADCAST,  // a coordinate sent to maps of different sizes
    WL_GXR_IND_STAGE,      // an indirect lookup through an indirect stage past the count
    WL_GXR_IND_COORD,      // an indirect stage's coordinate past the generated ones
    WL_GXR_ZTEX_STAGE,     // Z texturing on with the last stage reading no texture
    WL_GXR_ALPHA_ZBEFORE,  // an alpha test with Z compared and written before texturing
    WL_GXR_BLEND_DSTALPHA, // DSTALPHA/INVDSTALPHA blending without RGBA6
    WL_GXR_ALPHA_FMT,      // alpha update or a constant destination alpha without RGBA6
    WL_GXR_BLEND_LOGIC,    // blending and a logic op both on
    WL_GXR_DITHER_FMT,     // dithering with RGB8_Z24
    // textures and TMEM
    WL_GXR_TEX_FIELD,     // a texture format, wrap or filter value GX has none for
    WL_GXR_TEX_POW2,      // REPEAT/MIRROR or mipmaps on a size not a power of two
    WL_GXR_TEX_CI_FILTER, // colour-indexed with NEAR_MIP_LIN/LIN_MIP_LIN
    WL_GXR_TEX_LOD,       // min LOD above max, max LOD above 10 or above the image's levels
    WL_GXR_TEX_ANISO,     // anisotropy without LIN_MIP_LIN and edge LOD; bias clamp without edge LOD
    WL_GXR_TMEM_SIZE,     // a cache region's size not 32K/128K/512K or its base not 2 KB aligned
    WL_GXR_TMEM_BANK,     // a region across the banks; CI out of the low bank; 32-bit/mipmap halves in one bank
    WL_GXR_TMEM_OVERLAP,  // two regions a draw reads overlapping and not equal
    WL_GXR_TMEM_TLUT,     // a cache region over TMEM a TLUT load wrote
    WL_GXR_TLUT_ALIGN,    // a C8 map's TLUT not aligned to its 8 KB
    WL_GXR_TLUT_STOMPED,  // a CI map's TLUT entries last written by a load that began elsewhere
    // EFB copies
    WL_GXR_COPY_ODD,          // a copy's source left, top, width or height odd
    WL_GXR_COPY_EFB,          // a copy's source past the EFB (640x528, 640x264 antialiased)
    WL_GXR_COPY_FORMAT,       // a texture copy's format GX has none for
    WL_GXR_COPY_STRIDE,       // a copy's destination stride below a row of its tiles (lines)
    WL_GXR_COPY_CLEAR_UPDATE, // a clearing copy with Z or colour updates off (that buffer kept)
    WL_GXR_COPY_PIXSYNC,      // a draw reads an EFB copy's texture with no GXPixModeSync since the copy
    WL_GXR_COPY_TMEM_STALE,   // a draw reads an EFB copy's texture with its TMEM not invalidated since
    WL_GXR_FRAME_VTX_INVAL,   // a frame (display copy to display copy) with no vertex cache invalidation
    WL_GXR_FRAME_TEX_INVAL,   // a frame with no whole texture cache invalidation
    // a draw reads an image whose main memory overlaps another image (another address or another format and
    // size) read since the last whole texture cache invalidation: the cache's tags are main-memory addresses
    // (GX.pdf 8.6.2 p75), so lines cached for the one are served to the other (8.7 p83: a new texture copied
    // into the memory of one used before is invalidated first)
    WL_GXR_TMEM_ALIAS,
    // the texture state's hazards (card 34: draws after a map's load sampled its old texture)
    WL_GXR_TEX_MASKED,    // a texture, coordinate scale, TLUT load or invalidation register written under a BP mask
    WL_GXR_TEX_UNFLUSHED, // a draw reads a map written since the last primitive with no texture flush after the write
    WL_GXR_SU_SCALE,      // a coordinate's scale (SU_TS0/1) not the size of the map its stage reads
    // the channels at a primitive (XF 0x100E-0x1011 for each channel below XF 0x1009's count)
    WL_GXR_CHAN_VTX_NOCOLOR, // a channel's material, or a lit one's ambient, the vertex's colour, which it does not send
    // a lit channel whose normal is read by index from an array not its own (a stride other than the normal's bytes, or
    // a base not 32-byte aligned: interleaved rows). Not an SDK rule: the console's GX-lit draws of xiwl's per-frame
    // rows (normal at +20 of 32-byte rows) drew wrong colours on a Wii (runs c31-c36), Dolphin right; the static
    // arrays' normal columns (12 bytes, aligned) right on both. A note (WL_GXR_NOTES), not a broken rule: the test title's
    // skinned GX-lit draws read their normals from rows too, the mechanism not settled
    WL_GXR_LIT_NRM_ROWS,
    WL_GXR_COUNT
} WlGxRule;

// The notes: rules counted, logged and kept like the others but not broken (no SDK rule says so; what the console
// showed, its cause not settled): left out of wl_gx_rules_broken, broken_draws and the fault recorder, listed by
// wl_gx_rules_notes_text
#define WL_GXR_NOTES ((uint64_t)1 << WL_GXR_LIT_NRM_ROWS)

#define WL_GX_RULES_LOGGED 3u // cases of each rule logged and kept
#define WL_GX_RULES_COPIES 8u // texture copies remembered until synced and invalidated
#define WL_GX_RULES_IMAGES 64u // images read since the last whole texture cache invalidation (tmem-alias)

// a register's space in a case's `reg` (bits 16-23), its number below
enum { WL_GXR_SPACE_BP = 1, WL_GXR_SPACE_CP = 2, WL_GXR_SPACE_XF = 3, WL_GXR_SPACE_PRIM = 4 };

typedef struct {
    uint32_t draw;  // primitives decoded before it
    uint32_t frame; // display copies decoded before it
    uint32_t at;    // the command's address (the feed's `address` + its offset)
    uint32_t reg;   // space << 16 | register (a primitive: its opcode)
    uint32_t value; // the register's value (a primitive: its vertex count)
} WlGxRuleCase;

// a TMEM range [start, end) in bytes (end 0: none)
typedef struct {
    uint32_t start, end;
} WlGxTmemRange;

// a map's verdict, computed when its registers change
#define WL_GXR_MAP_FIRST WL_GXR_TEX_FIELD // the rules a map's own registers break: these to TLUT_STOMPED
#define WL_GXR_MAP_RULES (WL_GXR_TLUT_STOMPED - WL_GXR_TEX_FIELD + 1)

typedef struct {
    uint64_t rules; // bit per WlGxRule
    uint32_t reg[WL_GXR_MAP_RULES], value[WL_GXR_MAP_RULES]; // (the register and value each names)
    WlGxTmemRange used[2]; // the regions the texture reads (even, odd)
    uint32_t image, image_end; // its image in GX's addresses (image_end 0: not known)
    uint32_t width, height;    // (0: not known)
    uint32_t layout;           // image0's format and size (tmem-alias: one image, one layout)
    bool region_short;         // its level 0 (a bank's half of a 32-bit one) larger than its even region
} WlGxRulesMap;

// an image read since the last whole texture cache invalidation (tmem-alias)
typedef struct {
    uint32_t start, end, layout, seq; // (seq: the event number when read; a whole invalidation after it ends it)
} WlGxRulesImage;

typedef struct WlGxRules {
    WlGxDecode dec; // the CP's descriptor and formats, the XF's state (gx_fifo_decode.h)
    // BP: every register as last written (a BP mask, register 0xFE, applied), bit r of bp_known[r / 32]
    uint32_t bp[256], bp_known[8], bp_mask;
    // CP: the arrays' bases (0xA0 + n) and strides (0xB0 + n), bit n of array_known / stride_known
    uint32_t array[16], stride[16];
    uint16_t array_known, stride_known;
    // TMEM: per 512-byte block of the high bank, the block the TLUT load that last wrote it began at
    // (0xFFFF: none since the feed began), and a bit per block written by any; per 2 KB of TMEM, the
    // event number of the last invalidation over it
    uint16_t tlut_start[1024];
    uint32_t tlut_written[32];
    uint32_t inval_seq[512];
    uint32_t full_inval_seq[2]; // each half's last whole invalidation
    // the texture copies not yet synced and invalidated
    struct {
        uint32_t start, end, seq;
        bool pixsync;
    } copy[WL_GX_RULES_COPIES];
    uint32_t copies, seq; // (seq: copies and invalidations numbered)
    // the images draws read since the last whole invalidation (tmem-alias)
    WlGxRulesImage images[WL_GX_RULES_IMAGES];
    uint32_t image_count;
    bool images_dirty; // (an invalidation forgot images: the next draw's maps looked up again)
    // derived, recomputed when the registers they come from change
    WlGxRulesMap map[8];
    uint8_t map_dirty;   // bit n: map n's registers written since its verdict
    bool pixel_dirty;    // GEN_MODE, the TEV's or the pixel engine's registers written
    bool vertex_dirty;   // the CP's registers or the XF's matrix indices written
    bool alpha_dirty;    // the alpha compare written
    bool alpha_always;   // the alpha compare passes every alpha (or is not known)
    int vertex_format;   // the format vertex_hits is for (-1: none)
    uint8_t used_maps;   // the maps the TEV and the indirect stages read
    uint64_t pixel_rules, vertex_rules; // the rules the pixel and the vertex state break (bit per WlGxRule)
    uint32_t hit_reg[WL_GXR_COUNT], hit_value[WL_GXR_COUNT]; // (the register and value each names)
    // the texture state: bit n map n's registers written since the last texture flush (BP 0x0F, the imask
    // __GXFlushTextureState writes, or 0x63, GXTexModeSync) or primitive; the flushes and syncs seen
    uint8_t tex_unflushed;
    uint32_t tex_flushes, tex_syncs;
    // frames: since the last display copy
    bool frame_seen, frame_vtx_inval, frame_tex_inval[2];
    // the stream
    uint32_t skip;    // a primitive's vertex bytes still to come
    bool in_step;     // false after a command GX does not know or a primitive of unknown size
    uint32_t address; // the feed's address of b[0] (for the cases)
    // counts
    uint64_t commands, bytes;
    uint32_t primitives, frames, broken_draws, unknown_size, calls, feeds;
    uint32_t noted_draws; // the draws a note (WL_GXR_NOTES) counted, broken or not
    // not rules: draws reading a map whose level 0 is larger than its cache region (legal, the region a cache:
    // GX.pdf 8.6.2 p75; slower), and images tmem-alias could not keep (its table full until an invalidation)
    uint32_t region_short_draws, images_lost;
    uint32_t count[WL_GXR_COUNT];
    WlGxRuleCase cases[WL_GXR_COUNT][WL_GX_RULES_LOGGED];
    bool log; // log each rule's first cases as they come (else only kept)
} WlGxRules;

void wl_gx_rules_init(WlGxRules *r);
// The feed starts again at a command boundary (after a token: wii/gx_direct_wii.c): the state is kept, a
// primitive's skip dropped.
void wl_gx_rules_restart(WlGxRules *r);
// The commands in b[0..n), `address` the address of b[0]: decoded, tracked and checked. Returns the bytes
// taken: n, or the start of a command the bytes end inside (fed again with the bytes that follow), or where
// the stream went out of step (in_step false: the feed starts again at a known boundary).
uint32_t wl_gx_rules_feed(WlGxRules *r, const uint8_t *b, uint32_t n, uint32_t address);
// A rule's short name and its source (document, section, page; the SDK verifier's warning).
const char *wl_gx_rule_name(unsigned rule);
const char *wl_gx_rule_source(unsigned rule);
// The rules broken in all (draws or commands), and their counts as one line ("name count ...") of at most
// size - 1 characters; the notes' (WL_GXR_NOTES) in all and their counts the same way. Each line is "none" if
// there are none.
uint32_t wl_gx_rules_broken(const WlGxRules *r);
void wl_gx_rules_counts_text(const WlGxRules *r, char *out, unsigned size);
uint32_t wl_gx_rules_noted(const WlGxRules *r);
void wl_gx_rules_notes_text(const WlGxRules *r, char *out, unsigned size);

#endif
