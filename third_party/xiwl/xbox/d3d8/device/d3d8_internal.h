// SPDX-License-Identifier: MIT
// xbox/d3d8/device: the device's own parts (not for callers: d3d8.h and device.h are theirs).
//
// The Xbox's values the device reads (XDK 3911 D3D8Types.h; the same in every version): D3DCMP_* 0x200 +
// GX's order, D3DBLEND_* (GL's numbers), D3DBLENDOP_*, D3DCULL_* 0x900/0x901, D3DFOG_*, D3DTOP_*, D3DTA_*,
// D3DTADDRESS_*, D3DTEXF_*, D3DFVF_*, D3DVSD_* tokens and D3DVSDT_* types, D3DVSDE_* registers, D3DLOGICOP_*
// (GL's 0x1500 + GX's order), D3DZ_MAX_*.
#ifndef WL_XBOX_D3D8_DEVICE_INTERNAL_H
#define WL_XBOX_D3D8_DEVICE_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_ext.h"
#include "xbox/d3d8/device/device.h"

#define D3D8_TAG "d3d8"

enum {
    D3D8_STAGES = 4,
    D3D8_STREAMS = 16,
    D3D8_REGS = 16,      // vertex input registers v0..v15
    D3D8_TRANSFORMS = 10,
    D3D8_DECL_MAX = 32,  // stream elements of a declaration
    D3D8_DECL_CONSTS = 8,
    // textures kept at most (xi texfirst S3, 2026-11-23: 256 before; with smaller copies 256 entries would cap the
    // arena's use at about 27 KB a texture, and a slot's reuse, counted as WlD3d8DrawStats.textures_slot_reused, would
    // be the churn). The entries in use are WlD3d8Device.tex_cache_n (wl_d3d8_set_texcache: 512, or 256 as before)
    D3D8_TEX_CACHE = 512,
    D3D8_TEX_HINTS = 1024, // buckets of two hints to the entry a key was found in (a power of 2; 512 before S3)
    D3D8_ARENA_BLOCKS = 2048, // the arena's pieces at once (memory.c)
    D3D8_RETIRE_CAP = 512,    // pieces GX may still read, kept until it is past them (memory.c)
    D3D8_OLD_COPIES = 128,    // addresses of textures' copies made again, kept from a texture's next copies (memory.c)
    D3D8_OVER_PIECES = 256,   // (xi crowdtex) the overflow's pieces at most (memory.c d3d8_mem_overflow_get)
    D3D8_MEM_ALIGN = 32,
    // the vertex shader constants c[-96..95] (D3DVSD_CONST, SetVertexShaderConstant, the viewport's c[-38] and c[-37]),
    // kept and read back though no program reads them now: xbox/gpu/vsh.h's WL_XBOX_VSH_CONSTANT_COUNT and _BIAS
    D3D8_CONSTANTS = 192,
    D3D8_CONSTANT_BIAS = 96,
    // the words of combine.c's key after its head: the Xbox pixel shader's 57 once (WL_XBOX_PSH_WORDS), the texture
    // stages' 36 and zeros now; kept at 57 so that the keys and their hashes are what they were (xi trim)
    D3D8_KEY_WORDS = 57
};

// a texture's contents as the combiner reads them (D3d8Texture.contents; psh.h's WL_XBOX_PSH_TEXTURE_* before the trim)
enum {
    D3D8_CONTENTS_ALL,   // colour and alpha
    D3D8_CONTENTS_COLOR, // luminance alone (L8): alpha 1
    D3D8_CONTENTS_ALPHA  // alpha alone (A8): colour 1
};

// ---- Xbox values (XDK 3911 D3D8Types.h) ----
enum {
    D3D8_CMP_NEVER = 0x200,
    D3D8_CULL_NONE = 0, D3D8_CULL_CW = 0x900, D3D8_CULL_CCW = 0x901,
    D3D8_FOG_NONE = 0, D3D8_FOG_EXP = 1, D3D8_FOG_EXP2 = 2, D3D8_FOG_LINEAR = 3,
    D3D8_ZB_FALSE = 0, D3D8_ZB_TRUE = 1, D3D8_ZB_USEW = 2,
    D3D8_LOGICOP_NONE = 0, D3D8_LOGICOP_CLEAR = 0x1500,
    D3D8_BLENDOP_ADD = 0x8006, D3D8_BLENDOP_SUBTRACT = 0x800a, D3D8_BLENDOP_REVSUBTRACT = 0x800b,
    D3D8_FILL_SOLID = 0x1b02,
    D3D8_SHADE_GOURAUD = 0x1d01,
    D3D8_STENCILOP_KEEP = 0x1e00
};
enum { // D3DBLEND_*
    D3D8_BLEND_ZERO = 0, D3D8_BLEND_ONE = 1, D3D8_BLEND_SRCCOLOR = 0x300, D3D8_BLEND_INVSRCCOLOR,
    D3D8_BLEND_SRCALPHA, D3D8_BLEND_INVSRCALPHA, D3D8_BLEND_DESTALPHA, D3D8_BLEND_INVDESTALPHA,
    D3D8_BLEND_DESTCOLOR, D3D8_BLEND_INVDESTCOLOR, D3D8_BLEND_SRCALPHASAT
};
enum { // D3DTOP_*
    D3D8_TOP_DISABLE = 1, D3D8_TOP_SELECTARG1, D3D8_TOP_SELECTARG2, D3D8_TOP_MODULATE, D3D8_TOP_MODULATE2X,
    D3D8_TOP_MODULATE4X, D3D8_TOP_ADD, D3D8_TOP_ADDSIGNED, D3D8_TOP_ADDSIGNED2X, D3D8_TOP_SUBTRACT,
    D3D8_TOP_ADDSMOOTH, D3D8_TOP_BLENDDIFFUSEALPHA, D3D8_TOP_BLENDTEXTUREALPHA, D3D8_TOP_BLENDFACTORALPHA,
    D3D8_TOP_BLENDTEXTUREALPHAPM, D3D8_TOP_BLENDCURRENTALPHA, D3D8_TOP_PREMODULATE,
    D3D8_TOP_MODULATEALPHA_ADDCOLOR, D3D8_TOP_MODULATECOLOR_ADDALPHA, D3D8_TOP_MODULATEINVALPHA_ADDCOLOR,
    D3D8_TOP_MODULATEINVCOLOR_ADDALPHA, D3D8_TOP_DOTPRODUCT3, D3D8_TOP_MULTIPLYADD, D3D8_TOP_LERP,
    D3D8_TOP_BUMPENVMAP, D3D8_TOP_BUMPENVMAPLUMINANCE
};
enum { // D3DTA_*
    D3D8_TA_DIFFUSE = 0, D3D8_TA_CURRENT, D3D8_TA_TEXTURE, D3D8_TA_TFACTOR, D3D8_TA_SPECULAR, D3D8_TA_TEMP,
    D3D8_TA_SELECTMASK = 0x0F, D3D8_TA_COMPLEMENT = 0x10, D3D8_TA_ALPHAREPLICATE = 0x20
};
enum { // D3DTADDRESS_*, D3DTEXF_*
    D3D8_TADDRESS_WRAP = 1, D3D8_TADDRESS_MIRROR, D3D8_TADDRESS_CLAMP, D3D8_TADDRESS_BORDER, D3D8_TADDRESS_CLAMPTOEDGE,
    D3D8_TEXF_NONE = 0, D3D8_TEXF_POINT, D3D8_TEXF_LINEAR
};
enum { // D3DFVF_*
    D3D8_FVF_POSITION_MASK = 0x00E, D3D8_FVF_XYZ = 0x002, D3D8_FVF_XYZRHW = 0x004, D3D8_FVF_XYZB1 = 0x006,
    D3D8_FVF_NORMAL = 0x010, D3D8_FVF_PSIZE = 0x020, D3D8_FVF_DIFFUSE = 0x040, D3D8_FVF_SPECULAR = 0x080,
    D3D8_FVF_TEXCOUNT_SHIFT = 8
};
enum { // D3DVSDE_*: the vertex registers
    D3D8_VSDE_POSITION = 0, D3D8_VSDE_BLENDWEIGHT = 1, D3D8_VSDE_NORMAL = 2, D3D8_VSDE_DIFFUSE = 3,
    D3D8_VSDE_SPECULAR = 4, D3D8_VSDE_FOG = 5, D3D8_VSDE_TEXCOORD0 = 9
};
enum { // D3DVSDT_*
    D3D8_VSDT_FLOAT1 = 0x12, D3D8_VSDT_FLOAT2 = 0x22, D3D8_VSDT_FLOAT3 = 0x32, D3D8_VSDT_FLOAT4 = 0x42,
    D3D8_VSDT_D3DCOLOR = 0x40, D3D8_VSDT_SHORT1 = 0x15, D3D8_VSDT_SHORT2 = 0x25, D3D8_VSDT_SHORT3 = 0x35,
    D3D8_VSDT_SHORT4 = 0x45, D3D8_VSDT_NORMSHORT1 = 0x11, D3D8_VSDT_NORMSHORT2 = 0x21, D3D8_VSDT_NORMSHORT3 = 0x31,
    D3D8_VSDT_NORMSHORT4 = 0x41, D3D8_VSDT_NORMPACKED3 = 0x16, D3D8_VSDT_PBYTE1 = 0x14, D3D8_VSDT_PBYTE2 = 0x24,
    D3D8_VSDT_PBYTE3 = 0x34, D3D8_VSDT_PBYTE4 = 0x44, D3D8_VSDT_FLOAT2H = 0x72, D3D8_VSDT_NONE = 0x02
};

// What the device does not draw as asked: each logged once, every one counted (WlD3d8Stats.unsupported).
typedef enum D3d8Unsupported {
    D3D8_UNS_STENCIL,
    D3D8_UNS_ZBUFFER_W,
    D3D8_UNS_BLEND_FACTOR,
    D3D8_UNS_BLEND_OP,
    D3D8_UNS_COLOR_MASK,
    D3D8_UNS_ZBIAS_SLOPE,
    D3D8_UNS_FILL_MODE,
    D3D8_UNS_FLAT_SHADE,
    D3D8_UNS_LIGHTING,
    D3D8_UNS_TEXGEN,
    D3D8_UNS_VERTEX_BLEND,
    D3D8_UNS_TEXTURE_OP,
    D3D8_UNS_TEXTURE_ARG,
    D3D8_UNS_TEXTURE_FORMAT,
    D3D8_UNS_TEXTURE_KIND,
    D3D8_UNS_TEXTURE_ADDRESS,
    D3D8_UNS_PROJECTED_TEXCOORD,
    D3D8_UNS_DECLARATION,
    D3D8_UNS_VERTEX_PROGRAM,
    D3D8_UNS_PIXEL_SHADER,
    D3D8_UNS_PIXEL_SHADER_TEXTURE,
    D3D8_UNS_RENDER_TARGET,
    D3D8_UNS_SCISSOR,
    D3D8_UNS_PRIMITIVE,
    D3D8_UNS_MEMORY,
    D3D8_UNS_COUNT
} D3d8Unsupported;
void d3d8_unsupported(WlD3d8Device *dev, D3d8Unsupported what, uint32_t value);

// One element of a vertex declaration: register `reg` from `stream` at `offset`, of D3DVSDT type `type`.
typedef struct D3d8Element {
    uint8_t stream, reg, type;
    uint16_t offset;
} D3d8Element;
typedef struct D3d8Decl {
    D3d8Element el[D3D8_DECL_MAX];
    uint32_t count;
    uint16_t stride[D3D8_STREAMS];  // the bytes each stream's elements take (the stream's stride is SetStreamSource's)
    uint32_t streams;               // bit s: stream s is read
    uint32_t regs;                  // bit r: v[r] comes from a stream
    uint32_t const_count;           // D3DVSD_CONST loads, applied when the shader is set
    struct { int reg; uint32_t count; float v[4 * 16]; } consts[D3D8_DECL_CONSTS];
} D3d8Decl;

// (xi trim: the vertex programs' shapes, program.c's, program_light.c's and keyed.c's, were here)
// (a declaration for the fixed function: every shader now. A vertex program, its shape and the inputs it reads were
// here too: xi trim, wl_d3d8_create_vertex_shader makes no program)
struct WlD3d8VertexShader {
    D3d8Decl decl;
    bool rhw; // v0 a FLOAT4 (pre-transformed)
};

// A draw's words as the arrays' fixed-function draws have them (light.c d3d8_ff_cached; a programmable draw's, made
// by program.c, before the xi trim): the coordinates sent and GX's texgen matrices. Valid for the draw numbered `draw`
// alone.
enum { D3D8_TG_FROM_POSITION = 0xFF };
// skinarrays: a palette draw's words by kind (D3d8ProgramWords.kind, words_from_outputs): made at each vertex from
// the constants (VARYING: not kept), its matrix's index word (INDEX), the same at every vertex of the draw (UNIFORM:
// from the constants or a register no stream gives), or as the vertex's inputs alone make them (kept in arrays while
// the buffer is the same): component c of register r as fetched (REG + 4 r + c), colour 0's lit alpha word of
// |v[r]|^2 (ALPHA_SQUARE + r) or of +-v[r][c] (ALPHA_COMPONENT + 8 r + 2 c + negated)
enum {
    D3D8_WORDS_MAX = 32,
    D3D8_WK_VARYING = 0,
    D3D8_WK_REG = 0x100,
    D3D8_WK_ALPHA_SQUARE = 0x200,
    D3D8_WK_ALPHA_COMPONENT = 0x300,
    D3D8_WK_INDEX = 0xFFFE,
    D3D8_WK_UNIFORM = 0xFFFF
};
typedef struct D3d8ProgramWords {
    uint32_t draw;     // (WlD3d8Device.draw of the draw they were made for)
    uint32_t count;    // words a vertex
    uint8_t sent;      // the coordinates sent (the layout's texcoords)
    uint8_t generated; // ... GX's texgen makes from another coordinate's input (not sent)
    uint8_t texgen;    // the coordinates GX's texgen makes (sent or generated), the others the identity
    uint8_t sphere;    // the sphere maps GX makes from the direction sent (WlGxDirectLayout.texcoords_sphere)
    uint8_t first[D3D8_STAGES]; // each texgen coordinate's whose input it reads (itself: it is sent; vsh3:
                                // D3D8_TG_FROM_POSITION, GX's position)
    float tg[D3D8_STAGES][2][4];
    // skinarrays: the words made (d3d8_words_room's), and for a palette draw not blended (kinds) each word's kind
    // (D3D8_WK_*) and each GX attribute's first word (col[WL_GX_DIRECT_ARRAY_*], 0xFF: not sent)
    const uint32_t *words;
    bool kinds;
    uint16_t kind[D3D8_WORDS_MAX];
    uint8_t col[12];
} D3d8ProgramWords;

// (xi trim: a skinned program's matrix palette, its pieces and blend, its GX lighting, the plans kept and approxskin were
// here)

// watchask: an entry's write-watch answer kept (d3d8_watch_kept below)
typedef struct D3d8WatchKept {
    uint32_t gen, bits;
} D3d8WatchKept;

// A texture as GX draws it (texture.c).
typedef struct D3d8Texture {
    uint32_t key, data_va, format, size, palette_va, palette_size;
    uint32_t data_bytes, data_hash, palette_hash;
    uint32_t checked_frame, used_frame;
    uint32_t used_draw;  // the device's draw count at its last use (a draw's own textures are never given back)
    uint32_t gx_frame;   // GX's frame (wl_gx_frame_index) at its last use: its copies retired until GX is past it
    uint32_t stamp;      // the write watch's over its bytes (and palette) since they were last read; 0: none
    D3d8WatchKept kept;  // watchask: its "not written" kept (d3d8_watch_kept; gen 0: none)
    uint32_t recheck_until; // without a stamp: checked at every use until this frame (its bytes changed lately)
    bool valid;      // the GX copy is made
    // the only copy, its pieces' bytes (0: not held): the runtime gave its own up (WlD3d8Memory.hold). Never given back
    // for room.
    uint32_t held;
    bool in_overflow; // (xi crowdtex) a piece of its copy is the overflow's (wl_d3d8_set_texevict)
    // (xi crowdtex) a texture that found no room with texevict on: tried again after 1, 2, 4 ... 32 frames, this the
    // count of tries that found none (kept across the retry's entry_free; 0 once made)
    uint8_t retry_streak;
    bool no_room;    // (xi crowdtex) a failed entry's make found no room (not a format, size or memory refused)
    bool dirty;      // invalidate touched its memory: checked again at its next use
    // (xi colourinst, after review) texverify: the frame it was last verified in (~0: not since its make), its copy's
    // bytes (the colour map's and the alpha plane's, every level) and their hash (copy_hashed: taken)
    bool copy_hashed;
    uint32_t verified_frame, copy_bytes, alpha_bytes, copy_hash;
    uint32_t retry_frame; // (xi arrayskeep) not made because the arrays' region was kept for it: tried again from this
                          // frame (0: a failed entry is not tried again until it changes)
    bool linear;     // texel coordinates (a linear format)
    bool pow2;
    bool has_alpha_map; // DXT3/5: its alpha an I4 texture of its own (alpha_obj; with alpha_form TILE a shared one)
    // (xi texfirst S2) a DXT3/5's alpha as its I4 would hold it: one value v in every texel (alpha_const, alpha_v
    // 0..15), and how it is drawn (D3D8_ALPHA_*: a plane of its own, none for 0xF, the device's shared tile of v)
    bool alpha_const;
    uint8_t alpha_v, alpha_form;
    // (xi texfirst S0, FFXI_GX_TEXCENSUS) an A8R8G8B8 / X8R8G8B8 texture's classes measured at its make:
    // D3D8_CENSUS_MEASURED | colours (D3D8_CENSUS_COLOURS_*) | alpha << 2 (D3D8_CENSUS_ALPHA_*); 0: not measured
    uint8_t census;
    uint8_t contents;   // D3D8_CONTENTS_*
    uint16_t width, height;
    uint8_t levels;
    uint8_t gx_format;
    void *image, *alpha_image;
    void *tlut_entries;
    WlGxTexObj obj, alpha_obj;
    WlGxTlut tlut;
    D3d8TexExt x;    // cube, volume, render target (d3d8_ext.h)
} D3d8Texture;

// A vertex as the processor's path draws it: pixels of the back buffer (D3D's 0.53125 border in),
// depth 0..1, w (1: no perspective), colours 0..1 bytes, texture coordinates.
typedef struct D3d8Vertex {
    float x, y, depth, w;
    uint8_t color[2][4]; // r, g, b, a: diffuse, specular (its alpha the fog factor)
    float tex[4][2];
} D3d8Vertex;

// (xi texfirst S2) how a DXT3/5's alpha is drawn (D3d8Texture.alpha_form)
enum { D3D8_ALPHA_PLANE = 0, D3D8_ALPHA_NONE = 1, D3D8_ALPHA_TILE = 2 };
// (xi texfirst S0) the census's classes of an A8R8G8B8 texture (D3d8Texture.census): its colours (bits 0-1), its alpha
// (bits 2-3), whether every texel is grey (R = G = B, whatever its alpha: an I8 candidate with alpha FF, IA8's with
// another alpha), measured
enum {
    D3D8_CENSUS_COLOURS_16 = 0, D3D8_CENSUS_COLOURS_256 = 1, D3D8_CENSUS_COLOURS_MORE = 2,
    D3D8_CENSUS_ALPHA_FF = 0, D3D8_CENSUS_ALPHA_5A3 = 1, D3D8_CENSUS_ALPHA_OTHER = 2,
    D3D8_CENSUS_GREY = 0x40, D3D8_CENSUS_MEASURED = 0x80
};

// The arena (memory.c): its pieces recorded by offset, beside it, and (xi texfirst S0) each piece's owner in `owners`
// beside them, a byte each (WL_D3D8_OWNER_*, device.h; set by d3d8_mem_set_owner, a piece from the bottom a texture's
// and from the top scratch until its maker says otherwise; NULL: none kept).
typedef struct D3d8Block {
    uint32_t off, bytes;
} D3d8Block;
typedef struct D3d8Arena {
    uint8_t *base;       // NULL: none
    uint32_t bytes;
    D3d8Block *blocks;   // the pieces given out, by offset
    uint8_t *owners;     // (xi texfirst S0) blocks[i]'s owner at owners[i]
    uint32_t count, cap;
    uint32_t used, peak;
} D3d8Arena;
// A piece GX may still read (a texture's copy, its TLUT, a target's picture), given back once GX is past `fence`.
typedef struct D3d8Retired {
    void *p;
    uint32_t fence, bytes;
} D3d8Retired;
// The address a copy of a texture made again had, the texture's guest address and the frame the copy was given up in
// (memory.c d3d8_mem_old_copy)
typedef struct D3d8OldCopy {
    const void *p;
    uint32_t data_va, frame;
} D3d8OldCopy;
typedef struct D3d8Memory {
    D3d8Arena arena;
    D3d8Block *blocks;
    uint8_t *owners;        // (xi texfirst S0) the arena's owners (arena.owners)
    uint32_t failed;        // asks with no room left
    uint32_t evicted_live;  // textures given back that the frame had drawn (the arena short for a frame)
    // the pieces retired (memory.c d3d8_mem_retire), oldest first: a ring
    D3d8Retired retired[D3D8_RETIRE_CAP];
    uint32_t retired_head, retired_count, retired_bytes;
    bool retire_off;        // wl_d3d8_set_retire(dev, false): GX waited for, then the pieces given back at once
    bool idle;              // (within d3d8_mem_get, after a wait that passed: GX has nothing left to read)
    bool reused;            // a piece given back since GX's texture cache was last invalidated
    bool logged_many;       // the "many retired" line logged
    bool behind;            // the last ask found no room because GX's wait failed (pieces kept): worth asking again
    uint32_t retired_total, retired_peak, retired_peak_bytes, retire_waits, retire_kept, retire_many;
    // the addresses a texture made again had (a ring), kept from its next copies for a while (d3d8_mem_get with again)
    D3d8OldCopy old_copies[D3D8_OLD_COPIES];
    uint32_t old_head;
    bool again;             // the asks are a texture's copy made again (texture.c around make)
    bool asking_scratch;    // (xi arrayskeep) the ask is a draw's scratch (d3d8_grow): the arrays' region not kept for it
    bool asking_last;       // (xi arrayskeep) every texture given back: the arrays' lent piece asked for as the region is
    uint32_t ask_serial;    // (xi arrayskeep) d3d8_mem_get's asks
    bool keep_refused;      // (xi arrayskeep) the last ask was refused the arrays' region or lent piece (vbcache.c)
    bool same_address;      // wl_d3d8_set_new_address(dev, false): no address kept from the next copies (the way before)
    uint32_t readdressed, readdress_kept;
    // (xi crowdtex) the overflow's pieces (wl_d3d8_set_texevict: heap pieces for textures' copies when the arena has no
    // room), their bytes, now and at most, and the asks refused
    void *over_p[D3D8_OVER_PIECES];
    uint32_t over_n[D3D8_OVER_PIECES];
    // (refused: the bound reached or the table full; refused_room: the heap's room under its floor,
    // wl_d3d8_set_texevict_room; lost: a piece's bytes kept for good after a retire's wait failed, taken off the bound)
    uint32_t over_count, over_bytes, over_peak, over_refused, over_refused_room, over_lost;
    // (xi crowdtex) a texture's copy asked for (texture.c tex_piece's first ask) or the reserve made with texevict on:
    // textures of this frame and the last not given back for it, nor the vertex arrays' region (the overflow first).
    // Every other ask (targets, the park, scratch, cube and volume makes), and a copy's ask the overflow refused, as before
    bool keep_frames;
    // the textures held (WlD3d8Memory.hold) and their pieces' bytes
    uint32_t held_n, held_bytes;
    // the largest free piece under the alert's size at the last present (texture.c d3d8_textures_compact)
    bool alert;
} D3d8Memory;

typedef struct D3d8StateCache D3d8StateCache; // (combine.c's)
typedef struct D3d8StateEntry D3d8StateEntry;
// Immediate mode's draws gathered (batch.c): the vertices of the draws since the last flush, and of the one between
// Begin and End, in dev->inputs (only the registers their state reads); the pending draws' references as one primitive
enum {
    D3D8_BATCH_VERTICES = 256,                     // vertices gathered before the pending draws are drawn
    D3D8_BATCH_REFS = 3 * D3D8_BATCH_VERTICES,     // references (a fan's or strip's vertex up to three times)
    D3D8_BATCH_DRAWS = 128                         // the title's draws merged into one
};
typedef struct D3d8BatchDraw {
    uint32_t prim, first, count; // a pending draw: its primitive and vertices (dev->inputs[first..first + count))
} D3d8BatchDraw;
typedef struct D3d8Batch {
    uint32_t draws;    // the title's draws pending (0: none)
    uint32_t kind;     // their merged primitive: 5 triangles (lists, strips and fans), 8 quads, 2 lines, 1 points
    uint32_t verts;    // their vertices (dev->inputs[0..verts))
    uint32_t refs_n;   // their references (refs)
    uint32_t n;        // vertices gathered (the pending draws' and the open one's)
    uint32_t open;     // the open draw's first vertex (Begin to End)
    uint32_t live;     // the registers the open draw's vertices take from the current values (bit r: v[r])
    bool open_ok;      // the open draw may join the pending ones (its state draws through the processor)
    bool split;        // d3d8_batch_whole found a pending draw needs its own perspective: drawn one at a time
    uint32_t merging;  // the draws of the merged draw being drawn (sub[0..merging))
    uint32_t refs[D3D8_BATCH_REFS];
    D3d8BatchDraw sub[D3D8_BATCH_DRAWS];
} D3d8Batch;

// combine2: a GX map's last bind (texture.c d3d8_texture_bind)
typedef struct D3d8BindMemo {
    WlGxTexObj obj;   // the object bound
    uint32_t tss[6];  // the stage's states its sampler was made from (texture.c sampler_states)
    uint32_t gen;     // wl_gx_shadow_map_generation after the bind
    bool valid;
    // texbind: a colour-indexed one's palette (its WlGxTlut.key, 0: none) and the TLUT slot it was loaded into
    uint32_t tlut_key;
    uint8_t tlut_slot;
} D3d8BindMemo;

#define D3D8_C8_MEMO 16u // texbind: colour-indexed textures' objects kept (WlD3d8Device.c8_memo; a power of two)
// (xi, 2026-11-23) the Wii's shot in bands of this many rows (a multiple of 4: GX's tiles), at most this many bands
// (wl/platform/platform.h wl_gx_shot_request_bands' 64)
#define D3D8_SHOT_BAND_ROWS 16u
#define D3D8_SHOT_BANDS_MAX 64u

struct WlD3d8Device {
    WlD3d8Config cfg;
    float zscale; // the depth buffer's largest value (D3DZ_MAX_*), 1 with none
    bool has_depth;

    uint32_t rs[WL_D3D8_RS_COUNT];
    uint32_t tss[D3D8_STAGES][WL_D3D8_TSS_COUNT];
    float transform[D3D8_TRANSFORMS][16];
    WlD3d8Viewport vp;
    uint32_t scissor_count;
    int scissor_exclusive;
    int32_t scissor[1][4];
    WlD3d8Material material, back_material;
    WlD3d8Light lights[8];
    uint8_t lights_on;
    // (xi lightcache) the generations a lamp's kept numbers are keyed on: the slot's (a SetLight that moved its type,
    // position, direction, theta or phi) and the VIEW's (a SetTransform that changed it); lamp_gen[i] != 0 once kept
    uint32_t light_gen[8], view_gen;
    struct { uint32_t view_gen, light_gen; bool ok; float pos[3], dir[3], cos_theta, cos_phi; } lamp_kept[8];

    WlD3d8Image tex[D3D8_STAGES];
    bool tex_bound[D3D8_STAGES];
    struct { uint32_t va, stride; } stream[D3D8_STREAMS];
    uint32_t base_vertex;
    uint32_t fvf;
    D3d8Decl fvf_decl;
    uint32_t fvf_decl_of; // the FVF fvf_decl was made from
    WlD3d8VertexShader *vs;
    float constants[D3D8_CONSTANTS][4];

    // immediate mode
    bool in_begin;
    uint32_t begin_prim;
    float current[D3D8_REGS][4];   // each register's current value (SetVertexData*)
    float (*imm)[D3D8_REGS][4];
    uint32_t imm_count, imm_cap;

    // GX
    bool frame_open;
    bool gx_dirty;  // the GX state is unknown (a frame begun, a clear's quad): every group set again
    uint32_t clear_rgba;
    bool narrow;
    uint32_t narrow_x, narrow_w;
    bool anamorphic; // (xi wide) narrow from cfg.anamorphic_w: the back buffer wider than its columns, no pillarbox
    // (xi shadow, 2026-11-23) the EFB's column the surface drawn into starts at: a side target's (gx_target.h
    // wl_gx_target_origin), else 0; the viewport and scissors moved right by it
    uint32_t efb_ox;
    bool keep_frames;
    uint8_t *frame_rgba;    // the last presented picture (host: peeked; Wii: the shot untiled, d3d8shotold)
    void *shot;             // the Wii's shot buffer (GX's RGBA8 tiles; d3d8shotold)
    bool frame_kept, shot_pending;
    // (xi, 2026-11-23: shots in bands; wl_d3d8_set_shot_old) the Wii's shot as bands of D3D8_SHOT_BAND_ROWS rows, GX's
    // RGBA8 tiles each (40 KB at 640 wide), asked at a present (wl_gx_shot_request_bands), read back a strip at a time
    // (wl_d3d8_read_frame_rows: no untiled copy of the whole picture) and given back once its last row is read;
    // shot_ready once GX has written them, shot_nomem when a band could not be had (logged once)
    void *shot_band[D3D8_SHOT_BANDS_MAX];
    uint32_t shot_bands;
    bool shot_ready, shot_nomem, shot_nomem_logged;

    D3d8Texture cache[D3D8_TEX_CACHE];
    uint16_t tex_hint[D3D8_TEX_CACHE]; // an entry a key was found in, by its hash (texture.c)
    // (xi texfirst S3) the entries in use, cache[0 .. tex_cache_n - 1] (wl_d3d8_set_texcache, applied at a present:
    // d3d8_textures_cache_size), and the mask of tex_hint2's buckets in use (2 x tex_cache_n, a power of 2)
    uint32_t tex_cache_n, tex_hint_mask;
    uint32_t frame;
    uint32_t draw;  // draws begun (D3d8Texture.used_draw)
    uint32_t tex_missing_draw; // (xi crowdtex) draw + 1 of the last draw counted in dstats.tex_missing
    bool tex_null_room;        // (xi crowdtex) d3d8_texture's last NULL for want of room (not a refused format or size)
    // (xi zone Z3, 2026-11-24; wl_d3d8_external_again) counts every setter's change of a value but a texture's
    // (d3d8_batch_change's `changed`: render and stage states, transforms, the viewport, scissors, lights, material,
    // streams, the declaration, targets, clears, presents, every draw), and the textures' (wl_d3d8_set_texture)
    uint32_t z3_gen, z3_tex;
    D3d8Memory memory;

    // draw scratch
    float (*inputs)[D3D8_REGS][4];
    uint32_t inputs_cap;
    D3d8Vertex *verts;
    uint32_t verts_cap;
    WlGxDirectVertex *gx;
    uint32_t gx_cap;
    uint32_t *order, *refs, *seq, *list;
    uint32_t order_cap, refs_cap, seq_cap, list_cap;
    // (xi scratch2) the draws' largest inputs' and vertices' need (vertices) in this window and the one before, and the
    // frame this one began (memory.c d3d8_scratch_trim)
    uint32_t scratch_need[2], scratch_win_frame;

    // the arrays' draws' words (light.c d3d8_ff_cached) and the texgen GX holds (d3d8_ff_words_layout). (A vertex
    // program's probes, plans, matrix palette, GX lighting, approxskin, keyed draws, sphere maps' frames and their
    // switches were here too: xi trim)
    D3d8ProgramWords words;
    uint8_t tg_loaded;         // the coordinates whose texgen GX holds is not the identity
    struct D3d8VbCache *vbc;   // vertex buffers as GX's arrays (vbcache.c; NULL: none made, or the cache off)
    uint32_t vbc_kb;           // its budget (wl_d3d8_set_vbcache; 0: off)
    uint32_t vbc_entries;      // (vbcroom) its entries (wl_d3d8_set_vbcache_entries; 0: D3D8_VBC_ENTRIES)

    WlD3d8Stats stats;
    WlD3d8DrawStats dstats;
    uint32_t logged; // bit n: D3d8Unsupported n logged
    uint32_t trace_frame, trace_draws; // wl_d3d8_trace (0 draws: off)
    uint32_t skip_first, skip_last;    // wl_d3d8_trace_skip (0: none; first's top bit: every frame)
    // the draws' programs kept by their state (combine.c; NULL until the first draw, or none to be had)
    D3d8StateCache *state_cache;
    D3d8StateEntry *state_rec; // the entry a program being made is recorded into (NULL: none)
    bool state_off;            // wl_d3d8_set_state_cache(dev, false): made at every draw and sent whole
    uint32_t state_gen;        // counts the render states and texture-stage states set to other values
    // lightheadroom: the fixed-function program d3d8_combine makes doubles colour 0 (GX's lights at half: light.c
    // gx_lights, combine.c ff_combine), draw.c's choice before it; the last lit fixed-function draw's (the next one's guess)
    bool lit_half, lit_half_last;
    // combine2: a kept program's draw left close to free (combine.c, texture.c d3d8_texture_bind): each GX map's last
    // bind (its object, the stage's sampler states, wl_gx_shadow_map_generation after it) not sent again while the map
    // holds it; the program last applied (and wl_tev_shadow_generation after it) not applied again while GX holds it
    D3d8BindMemo bind_memo[8];
    const WlTevProgram *tev_last; // (NULL: none, or not to be trusted)
    uint32_t tev_gen;
    bool combine2_off;            // wl_d3d8_combine2_old: every bind and apply sent as before
    D3d8Ext x;       // targets, stencil, lighting (d3d8_ext.h)
    D3d8Batch batch; // immediate mode's draws gathered (batch.c)

    // overlap (wave fps4): where the device waited for GX (wl_d3d8_wait_stats), and the counts at the last 300-frame line
    WlD3d8WaitStats waits, waits_logged;

    // psh3 (wave fps5): a texture's entry found by its key among two hints a bucket, the most recent first (texture.c
    // d3d8_texture: the cache looked through only when neither holds it); the render targets' addresses side by side
    // (target.c d3d8_target_texture: one line read, not each target's). psh3_off: wl_d3d8_psh3_old, both as before
    uint16_t tex_hint2[D3D8_TEX_HINTS][2];
    uint32_t target_va[D3D8_TARGETS]; // targets[i].data_va
    uint32_t target_bits;             // bit d3d8_target_bit(va) of each target_va not 0: an address without its bit none
    bool psh3_off;

    // fetchcache (wave fps6): vertex buffers' converted inputs kept across draws (fetchcache.c; NULL: none made, or
    // the cache off), its budget in KB (wl_d3d8_set_fetchcache; 0: off)
    struct D3d8FetchCache *fc;
    uint32_t fc_kb;
    // vbmem (wave fps9): the textures made (dstats.textures_made) when last looked at for a lend, and the frame they
    // last grew (vbcache.c d3d8_lend_ok: none lent while a level's textures still come in)
    uint32_t lend_tex_made, lend_tex_frame;
    // combine3 (wave fps11, agent combine2): a draw's textures looked up for the stages its program reads alone, the
    // programs' caches made with the device (combine.c), a bind's memo turned away at the first word that differs
    // (texture.c), and each stage's last sampler with the states and texture shape it was made from (texture.c
    // sampler_of: made again only when they differ). combine3_off: wl_d3d8_set_combine3_old, all as before
    bool combine3_off;
    struct {
        uint32_t tss[6]; // (sampler_states')
        uint8_t shape;   // bit 0: a power of two, bit 1: mip levels
        bool valid;
        WlGxSampler s;
    } sampler_memo[D3D8_STAGES];
    // dlist (wave fps11): the draws from the arrays' display lists, by their indices (dlist.c; NULL until the first)
    struct D3d8Dlist *dl;
    // texbind (wave fps13, texture.c c8_object_kept): colour-indexed textures' objects as made for a stage and its
    // sampler, found by the palette's key (WlGxTlut.key), the image and the shape (width, height, levels)
    struct D3d8C8Memo {
        uint32_t tlut_key; // (0: none)
        const void *image;
        uint32_t shape;
        WlGxSampler s;
        uint8_t stage;
        WlGxTexObj obj;
    } c8_memo[D3D8_C8_MEMO];
    // tev2 (wave fps13, combine.c): the switch d3d8tev2old (tev2_off: the programs' unread selections as made)
    bool tev2_off;
    // revsub (raster.c d3d8_revsub): the switch d3d8revsubold (revsub_off: REVSUBTRACT drawn as GX's subtraction with
    // no factors, as before)
    bool revsub_off;
    // (xi texfirst S2, 2026-11-23) the shared constant alpha tiles: sixteen 8x8 I4 tiles, tile v all texels v (32 bytes
    // each, from the heap at the device's making, never given back while it lives), and their objects; the bytes the
    // makes have converted (S0: dstats.textures_made_kb)
    uint8_t *alpha_tiles;
    WlGxTexObj alpha_tile_obj[16];
    uint64_t made_bytes;
};

// ---- device.c ----
WlD3d8Memory *d3d8_mem(WlD3d8Device *dev);
const uint8_t *d3d8_guest(WlD3d8Device *dev, uint32_t va, uint32_t bytes);
// ---- memory.c ----
void d3d8_arena_init(D3d8Arena *a, void *base, uint32_t bytes, D3d8Block *blocks, uint32_t cap);
void *d3d8_arena_alloc(D3d8Arena *a, uint32_t bytes, bool high); // 32-byte aligned; high: from the top
bool d3d8_arena_free(D3d8Arena *a, const void *p);                // false: not the arena's
bool d3d8_arena_owns(const D3d8Arena *a, const void *p);
uint32_t d3d8_arena_largest(const D3d8Arena *a);
uint32_t d3d8_arena_size(const D3d8Arena *a, const void *p); // a piece's bytes (0: not one the arena gave)
uint32_t d3d8_arena_piece(const D3d8Arena *a, const void *p);    // its index in a->blocks (a->count: not a piece)
uint32_t d3d8_arena_gap_start(const D3d8Arena *a, uint32_t i);   // the free bytes before piece i: from ...
uint32_t d3d8_arena_gap_end(const D3d8Arena *a, uint32_t i);     // ... to (i == a->count: the arena's end)
// (xi texfirst S0) the owner of the piece at p (WL_D3D8_OWNER_*, device.h; nothing for a piece the arena did not give)
void d3d8_mem_set_owner(WlD3d8Device *dev, const void *p, uint8_t owner);
WlResult d3d8_memory_init(WlD3d8Device *dev);
void d3d8_memory_fini(WlD3d8Device *dev);
// GX's memory (32-byte aligned) from the arena, or the heap without one; textures given back for room. high: scratch
// and temporaries (the arena's top). NULL: no room.
void *d3d8_mem_get(WlD3d8Device *dev, size_t bytes, bool high);
// ... from free memory alone (the pieces GX is past given back first): nothing waited for, no texture given back
// (vbcache.c's region). NULL: no room.
void *d3d8_mem_get_free(WlD3d8Device *dev, size_t bytes, bool high);
void d3d8_mem_put(WlD3d8Device *dev, void *p);
// (xi crowdtex, wl_d3d8_set_texevict) a texture copy's piece from the overflow (the heap, counted against its bound);
// NULL: the switch off, the bound reached or the table full (counted). Given back as any piece (d3d8_mem_put, retired).
void *d3d8_mem_overflow_get(WlD3d8Device *dev, size_t bytes);
bool d3d8_mem_overflowed(const WlD3d8Device *dev, const void *p);
uint32_t d3d8_mem_overflow_size(const WlD3d8Device *dev, const void *p); // (an overflow piece's bytes; 0: none of its)
uint32_t wl_d3d8_texevict_bound(void); // (the overflow's bound in bytes: wl_d3d8_set_texevict's)
// A piece GX may still read (bound to a texture map or a target's copy since GX was last waited for) given back: kept
// until GX is past everything sent so far, or at once when its last use was in a frame GX has finished (last_frame:
// wl_gx_frame_index at its last use; D3D8_USED_NOW when not known). With the retire off: at once (the callers waited).
enum { D3D8_USED_NOW = 0xFFFFFFFFu };
void d3d8_mem_retire(WlD3d8Device *dev, void *p, uint32_t last_frame);
// p was a copy of the texture at data_va that is made again (the test title's font cache, its glyphs written between draws),
// given up now: for D3D8_OLD_COPY_FRAMES frames no copy made again (WlD3d8Memory.again) is given p's address, which
// an emulator's texture cache (Dolphin's: by address and a sample of the texels) would take for the copy that was there
void d3d8_mem_old_copy(WlD3d8Device *dev, const void *p, uint32_t data_va);
// Whether a copy of the texture at data_va was given up in the last D3D8_OLD_COPY_FRAMES frames (its next copy is one
// made again, even after the texture was given back for room)
bool d3d8_mem_had_copies(const WlD3d8Device *dev, uint32_t data_va);
// whether p is the address of a copy made again in the last frames (d3d8_mem_old_copy)
bool d3d8_mem_is_old_copy(const WlD3d8Device *dev, const void *p);
// Whether pieces are retired (else the old way: GX waited for before a piece it may read is given back)
bool d3d8_retiring(const WlD3d8Device *dev);
// The pieces GX is past given back (all: wait for GX first; false when that wait failed and some are kept)
bool d3d8_retired_release(WlD3d8Device *dev, bool all);
// The device's waits for GX, each counted and timed at its site (WlD3d8WaitStats): wl_gx_sync, and a fence's wait
// when it has not passed
bool d3d8_sync(WlD3d8Device *dev, WlD3d8WaitSite site);
bool d3d8_fence_wait(WlD3d8Device *dev, WlD3d8WaitSite site, uint32_t fence);
// A scratch buffer of at least `need` elements of `size`: p when it has them, else a larger one (p's contents
// copied when keep) and p given back; NULL with p given back and *cap 0 when there is no room.
void *d3d8_grow(WlD3d8Device *dev, void *p, uint32_t *cap, uint32_t need, size_t size, bool keep);
void d3d8_scratch_trim(WlD3d8Device *dev); // at a present: large scratch given back
// (xi scratch2: wl_d3d8_set_scratch_old) the inputs' and vertices' scratch for m vertices (false: no room); and the switch
bool d3d8_draw_scratch(WlD3d8Device *dev, uint32_t m);
bool d3d8_scratch_old(void);
enum {
    D3D8_SCRATCH_IDLE_FRAMES = 120,
    D3D8_SERVE_FRAMES = 60,
    D3D8_SERVE_MIN_ASKS = 32,
    D3D8_KEEP_REFUSALS = 16,  // (arrayskeep's bound, vbcache.c keep_refuse) asks refused the region a serve window
    D3D8_KEEP_REFUSE_RUN = 2, // ... and frames in a row with one (a texture refused is tried again once a frame)
};
void d3d8_scratch_free(WlD3d8Device *dev);
float d3d8_f(uint32_t bits);
uint32_t d3d8_gx_rgba(uint32_t argb); // D3DCOLOR (0xAARRGGBB) to 0xRRGGBBAA
void d3d8_frame_open(WlD3d8Device *dev);
int d3d8_efb_x(const WlD3d8Device *dev, int x); // the EFB's column of a back-buffer column
// (xi, 2026-11-23) GX's RGBA8 tiles (4x4 texels: 32 bytes of A, R pairs, then 32 of G, B) of a picture fb_width wide:
// texel (x, y) as RGBA
void d3d8_tile_texel(const uint8_t *tiles, uint32_t fb_width, uint32_t x, uint32_t y, uint8_t *rgba);
// (xi, 2026-11-23) rows y0 .. y0 + rows - 1 of the device's picture (cfg.width wide) as RGBA rows into rgba, from a shot
// in bands of band_rows rows each (bands[i] GX's RGBA8 tiles of rows i * band_rows on, fb_width wide; one band of all
// the rows is wl_gx_shot_request's single buffer): each column at its EFB column (d3d8_efb_x), opaque where the back
// buffer has no alpha; a column past fb_width or a row past efb_height black. wl_d3d8_read_frame_rows' untiling.
void d3d8_shot_rows(const WlD3d8Device *dev, void *const *bands, uint32_t band_rows, uint32_t fb_width,
                    uint32_t efb_height, uint32_t y0, uint32_t rows, bool alpha, uint8_t *rgba);

// ---- raster.c: render states to GX ----
// whether a D3DFORMAT has alpha: the back buffer's, the EFB then keeping it (RGBA6_Z24, as the device's create sets it)
static inline bool d3d8_format_alpha(uint32_t format) {
    switch (format & 0xFFu) {
    case 0x06: case 0x12: case 0x02: case 0x10: case 0x04: case 0x1D: case 0x3A: case 0x3F: return true;
    default: return false;
    }
}
void d3d8_raster_apply(WlD3d8Device *dev, bool perspective_fog, float fog_near, float fog_far);
void d3d8_raster_fog(WlD3d8Device *dev, bool perspective_fog, float fog_near, float fog_far); // (xi zone Z3: raster.c)
void d3d8_fog_held(uint8_t *type, float planes[2]); // (xi zone Z3: the fog GX holds, as fog_apply last sent it)
float d3d8_depth_bias(WlD3d8Device *dev); // the depth's pull toward the eye, 0..1 of the depth buffer
float d3d8_depth_bias_of(WlD3d8Device *dev, uint32_t zbias); // (xi packet runtime, C10) the same for a ZBIAS given
// (xi packet runtime, slice 2) a segment of runtime draws open (draw.c's): closed by every device entry that sends GX anything
// else, before it does (the caller's own exit runs first; this one is the device's own guard)
extern bool d3d8_pkt_is_open;
void d3d8_pkt_guard(WlD3d8Device *dev);
// (xi packet runtime, zpktfast: light.c) begin's light step with no vertices and d3d8_ff_known's for the external draw's
// range, in one, for the runtime's instance sets (draw.c pkt_light_made); d3d8_ff_lamp_ok: the draws it stands for begin's
// at (no vertex blending, no draw named for zpktx 4). no_range: colour 0's range not given (a test's mutation); *pend:
// begin would have left the choice pending (*pt: for a point light), so that the set takes the range's use and A and B
bool d3d8_ff_lamp_ok(const WlD3d8Device *dev);
bool d3d8_ff_lamp(WlD3d8Device *dev, const D3d8Decl *decl, const WlD3d8External *x, bool no_range, bool *vrange,
                  bool *pend, bool *pt, D3d8FfDraw *ff);
#define D3D8_PKT_GUARD(dev)                                                                                                    \
    do {                                                                                                                       \
        if (__builtin_expect(d3d8_pkt_is_open, 0))                                                                             \
            d3d8_pkt_guard(dev);                                                                                               \
    } while (0)
void d3d8_view_apply(WlD3d8Device *dev, bool whole); // the viewport (the D3D one, or the whole back buffer) and scissor
// (xi nui) d3d8_view_apply's values, not sent: the viewport (x, y, width, height) and the scissor (x, y, width, height)
void d3d8_view_of(const WlD3d8Device *dev, bool whole, float vp[4], uint32_t sc[4]);
// (xi nui) d3d8_raster_apply's values for a screen-space draw with no fog table (false: a fog table; nothing counted)
bool d3d8_raster_of(WlD3d8Device *dev, WlD3d8NuiRaster *out);
bool d3d8_raster_of_zgx(WlD3d8Device *dev, bool perspective, WlD3d8NuiRaster *out, uint8_t *fog_type); // (xi zonegx)
bool d3d8_fog_table(const WlD3d8Device *dev);
bool d3d8_fog_vertex(const WlD3d8Device *dev);
// revsub: D3DBLENDOP_REVSUBTRACT (the destination times its factor less the source times its: XDK 3911 D3D8Types.h
// 0x800B, GL's FUNC_REVERSE_SUBTRACT) with the destination's factor ONE, drawn exactly by GX's subtraction (dst - src,
// which takes no factors: GX.pdf 15.3.8, man GXSetBlendMode) of a source already times its factor: ONE as it is, ZERO
// as GX's blend ZERO, ONE (the destination kept), the others a TEV stage after the program's (combine.c revsub_stage)
// that multiplies the colour by the factor. D3D8_REVSUB_NONE: drawn as the blend states say (raster.c's other cases).
enum {
    D3D8_REVSUB_NONE = 0,
    D3D8_REVSUB_ONE,
    D3D8_REVSUB_ZERO,
    D3D8_REVSUB_SRCALPHA,    // (the stages': the colour times As, ...)
    D3D8_REVSUB_INVSRCALPHA, // (... times 1 - As,
    D3D8_REVSUB_SRCCOLOR,    // ... times itself,
    D3D8_REVSUB_INVSRCCOLOR, // ... times 1 - itself)
    D3D8_REVSUB_FACTOR = 7u,
    // the alpha times the factor's alpha too (As or 1 - As): GX's subtraction then writes Direct3D's Ad - As Fs. Not
    // with the alpha test on, which GX makes of the program's last alpha (man GXSetAlphaCompare) and Direct3D of As:
    // then As is passed on and Ad - As written. An EFB with alpha (a back buffer format with it) keeps that alpha, and
    // so do the render targets copied out of it (target.c), which later draws sample (a menu's target blended over the
    // picture by its alpha): such a draw that writes the alpha (COLORWRITEENABLE's bit 24) is counted (raster.c)
    D3D8_REVSUB_ALPHA = 8u
};
static inline uint32_t d3d8_revsub(const WlD3d8Device *dev) {
    const uint32_t *rs = dev->rs;
    uint32_t f;

    if (dev->revsub_off || rs[WL_D3D8_RS_ALPHABLENDENABLE] == 0 || rs[WL_D3D8_RS_BLENDOP] != D3D8_BLENDOP_REVSUBTRACT ||
        rs[WL_D3D8_RS_DESTBLEND] != D3D8_BLEND_ONE ||
        (rs[WL_D3D8_RS_LOGICOP] >= D3D8_LOGICOP_CLEAR && rs[WL_D3D8_RS_LOGICOP] <= D3D8_LOGICOP_CLEAR + 15u)) {
        return D3D8_REVSUB_NONE; // (a logic operation: no blend, raster.c)
    }
    switch (rs[WL_D3D8_RS_SRCBLEND]) {
    case D3D8_BLEND_ONE: return D3D8_REVSUB_ONE;
    case D3D8_BLEND_ZERO: return D3D8_REVSUB_ZERO;
    case D3D8_BLEND_SRCALPHA: f = D3D8_REVSUB_SRCALPHA; break;
    case D3D8_BLEND_INVSRCALPHA: f = D3D8_REVSUB_INVSRCALPHA; break;
    case D3D8_BLEND_SRCCOLOR: f = D3D8_REVSUB_SRCCOLOR; break;
    case D3D8_BLEND_INVSRCCOLOR: f = D3D8_REVSUB_INVSRCCOLOR; break;
    default: return D3D8_REVSUB_NONE;
    }
    // (D3DCMP_ALWAYS 0x207: a test that passes everywhere reads no alpha)
    if (rs[WL_D3D8_RS_ALPHATESTENABLE] != 0 && rs[WL_D3D8_RS_ALPHAFUNC] != D3D8_CMP_NEVER + 7u) {
        return f;
    }
    return f | D3D8_REVSUB_ALPHA;
}
// the TEV stage revsub adds to the draw's program (D3D8_REVSUB_SRCALPHA .. INVSRCCOLOR, with D3D8_REVSUB_ALPHA), or 0
static inline uint32_t d3d8_revsub_stage(const WlD3d8Device *dev) {
    uint32_t r = d3d8_revsub(dev);

    return (r & D3D8_REVSUB_FACTOR) >= D3D8_REVSUB_SRCALPHA ? r : 0u;
}

// ---- vertex.c: declarations and fetch ----
bool d3d8_decl_parse(WlD3d8Device *dev, const uint32_t *tokens, uint32_t words, D3d8Decl *out);
void d3d8_decl_from_fvf(uint32_t fvf, D3d8Decl *out);
const D3d8Decl *d3d8_decl_current(WlD3d8Device *dev);
// v[r] of vertex `index` of the streams (stream 0 replaced by data_va/stride when up_va != 0)
bool d3d8_fetch(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t index, uint32_t up_va, uint32_t up_stride,
                float (*v)[4]);
// ... and m vertices at once, into v[0..m): vertex i the index first + i (idx NULL) or idx[i] (each in first..first +
// span - 1). Each element's bytes for the span's vertices checked as one range and converted by a loop of its type,
// for the registers in `live` (bit r: v[r]) alone; those of them no element gives the current values; the other
// registers left as they were (every element's bytes checked still). false: a range not all guest memory (nothing
// reported: d3d8_fetch, vertex by vertex, finds the vertex at fault).
bool d3d8_fetch_draw(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t first, uint32_t span, const uint32_t *idx,
                     uint32_t m, uint32_t up_va, uint32_t up_stride, uint32_t live, float (*v)[D3D8_REGS][4]);
// the switch d3d8fetchold (wl_d3d8_set_fetch_old): the draws' vertices fetched and sent one at a time, as before
bool d3d8_fetch_old(void);
// the switch d3d8drawold (wl_d3d8_set_draw_old): the indices and the elements' conversions as before (draw.c)
bool d3d8_draw_old(void);
// the switch d3d8drawselfold (wl_d3d8_set_drawself_old): every stage's coordinates and both colours made (draw.c)
bool d3d8_drawself_old(void);
// the registers the fixed function reads (light.c, texture_cube.c): the position, blend weights, normal, diffuse,
// specular and texture sets 0..3
enum { D3D8_FF_INPUTS = 0x1Fu | 0xFu << D3D8_VSDE_TEXCOORD0 };

// ---- draw.c ----
typedef struct D3d8DrawSource {
    uint32_t up_va, up_stride;            // the UP forms' vertices (0: the streams)
    const float (*imm)[D3D8_REGS][4];     // immediate mode's vertices (NULL: none; dev->inputs: gathered there)
    uint32_t imm_n;                       // ... how many when indices reference them (0: count)
    bool merged;                          // immediate mode's pending draws as one (batch.c)
    const uint8_t *idx16;                 // the 16-bit indices in the guest's memory (indices NULL; device.c)
    uint32_t idx_base;                    // ... the base vertex added to each
    uint32_t idx_va;                      // (dlist) ... their address (the write watch's and a Lock's: dlist.c)
    const WlD3d8UpMap *map;               // (upwriter) the UP vertices as their caller would have copied them (NULL: as they are)
    unsigned prelit_mode;                 // one bounded creator submission (device.h); zero for ordinary draws
} D3d8DrawSource;
void d3d8_draw(WlD3d8Device *dev, uint32_t prim, uint32_t count, const uint32_t *indices, uint32_t start,
               const D3d8DrawSource *src);
void d3d8_trace_draw(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t m, bool rhw, bool xf);

// ---- combine.c: the texture stages as TEV programs ----
void d3d8_state_init(WlD3d8Device *dev); // (wl_d3d8_create: the switch d3d8stateold's)
void d3d8_state_free(WlD3d8Device *dev);
void d3d8_state_log(const WlD3d8Device *dev); // (every 300 presents: the programs kept, found, made)
typedef struct D3d8Combine {
    WlTevProgram tev;                // the program as made (not made when one kept was found)
    const WlTevProgram *program;     // the program applied: tev, or the one kept (combine.c)
    uint8_t texcoords; // bit n: GX texture coordinate n read
    uint8_t colors;    // 1 or 2 colours the vertices send
    float scale[D3D8_STAGES][2]; // each stage's coordinates times these (a linear texture's are in texels)
    D3d8CombineExt x;            // spheres and volumes (d3d8_ext.h)
    // (xi zone Z3, 2026-11-24) the stages looked up (combine3's) and the texture each one found (NULL: none)
    uint8_t looked;
    struct D3d8Texture *textures[D3D8_STAGES];
    // (a pixel shader's bumped reflection, its dependent lookups made per vertex, was `dependent`: xi trim)
} D3d8Combine;
// The program for the draw (the texture stages'), the textures bound to its maps.
bool d3d8_combine(WlD3d8Device *dev, bool vertex_fog, D3d8Combine *out);
// (xi nui) d3d8_combine's program made for the device's state without the state cache or the apply (its textures looked up and
// bound as the making binds them: bind, bind_alpha the stages bound to their colour map and their alpha map)
void d3d8_combine_nui(WlD3d8Device *dev, D3d8Combine *out, uint8_t *bind, uint8_t *bind_alpha);
// combine2: the render states and texture-stage states a draw's TEV program is made from (combine.c's key: the pixel
// shader's words, TEXTUREFACTOR, FOGCOLOR, SPECULARENABLE; the stages' operations, arguments and results), the only
// ones whose change moves WlD3d8Device.state_gen (device.c; every one with the switch d3d8combine2old)
extern uint8_t d3d8_rs_keyed[WL_D3D8_RS_COUNT]; // (filled by d3d8_state_init)
#define D3D8_TSS_KEYED                                                                                                 \
    (1u << WL_D3D8_TSS_COLOROP | 1u << WL_D3D8_TSS_COLORARG0 | 1u << WL_D3D8_TSS_COLORARG1 |                           \
     1u << WL_D3D8_TSS_COLORARG2 | 1u << WL_D3D8_TSS_ALPHAOP | 1u << WL_D3D8_TSS_ALPHAARG0 |                           \
     1u << WL_D3D8_TSS_ALPHAARG1 | 1u << WL_D3D8_TSS_ALPHAARG2 | 1u << WL_D3D8_TSS_RESULTARG)
static inline bool d3d8_rs_moves_state(const WlD3d8Device *dev, WlD3d8Rs rs) {
    return dev->combine2_off || d3d8_rs_keyed[rs] != 0;
}
static inline bool d3d8_tss_moves_state(const WlD3d8Device *dev, WlD3d8Tss tss) {
    return dev->combine2_off || (unsigned)tss >= 32u || ((D3D8_TSS_KEYED >> tss) & 1u) != 0;
}

// ---- batch.c: immediate mode's draws gathered, drawn as one where nothing changed between them ----
// The pending draws drawn (none: nothing): before any change of the state they draw with, any other draw, a clear, a
// present, a target switch, a write of memory they read and a read of what they draw into
void d3d8_batch_flush(WlD3d8Device *dev);
// ... when `changed` (a setter's new value differs from the one the pending draws take)
static inline void d3d8_batch_change(WlD3d8Device *dev, bool changed) {
    dev->z3_gen += changed ? 1u : 0u; // (xi zone Z3)
    if (changed && dev->batch.draws != 0) {
        d3d8_batch_flush(dev);
    }
}
// draw.c's merged draw, its vertices made by the processor: whether it draws each pending draw as that draw alone
// would (orthographic, and so each of them alone; no volume's slice) - else batch.c draws them one at a time
bool d3d8_batch_whole(WlD3d8Device *dev, uint32_t m, bool perspective, const D3d8Combine *c);
// the pending draws and their vertices added to the counts (wl_d3d8_stats: the title's draws since the present)
void d3d8_batch_stats(const WlD3d8Device *dev, WlD3d8Stats *out);
// a vertex shader deleted (device.c): the pending draws drawn, what was found of its program forgotten
void d3d8_batch_vs_gone(WlD3d8Device *dev, const WlD3d8VertexShader *vs);
// the switch d3d8batchold (wl_d3d8_set_batch_old): each immediate-mode draw drawn at its End, as before
bool d3d8_batch_old(void);

// ---- texture.c ----
D3d8Texture *d3d8_texture(WlD3d8Device *dev, uint32_t stage); // the stage's texture made for GX, NULL: none
void d3d8_texture_bind(WlD3d8Device *dev, uint32_t stage, uint32_t map, const D3d8Texture *t);
void d3d8_texture_bind_alpha(WlD3d8Device *dev, uint32_t stage, uint32_t map, const D3d8Texture *t);
// (xi zonegx 3) d3d8_texture_bind's sampler made once (its stage's states and sampler) and its bind with them given
void d3d8_texture_sampler_of_stage(WlD3d8Device *dev, uint32_t stage, const D3d8Texture *t, uint32_t tss[6], bool *known,
                                   WlGxSampler *s);
void d3d8_texture_bind_given(WlD3d8Device *dev, uint32_t map, const WlGxTexObj *obj, const uint32_t tss[6], bool known,
                             const WlGxSampler *s);
void d3d8_textures_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes);
void d3d8_textures_forget(WlD3d8Device *dev, uint32_t key);
bool d3d8_textures_rekey(WlD3d8Device *dev, uint32_t key, uint32_t new_key, uint32_t new_va);
void d3d8_textures_compact(WlD3d8Device *dev);
void d3d8_textures_clear(WlD3d8Device *dev);
// One texture given back for room (memory.c, the GPU waited for): false when none can go.
bool d3d8_textures_evict(WlD3d8Device *dev);
// The textures given back that make the free piece `bytes` asks for where it costs least (texture.c, evictroom):
// false when it gave none back (the least recently used then, d3d8_textures_evict).
bool d3d8_textures_evict_room(WlD3d8Device *dev, uint32_t bytes);
// (xi texfirst S7a) at a present, once the frame is sent: textures this frame did not draw given back until the
// largest free piece holds the reserve (wl_d3d8_set_texreserve_kb; 0: none, as before)
void d3d8_textures_reserve(WlD3d8Device *dev);
// (xi crowdtex) at a present: the overflow's textures not drawn in this frame or the one before given back
void d3d8_textures_overflow_trim(WlD3d8Device *dev);
// (xi texfirst S3) the cache's entries in use as wl_d3d8_set_texcache has them: at the device's making, and at a present
// (the frame sent): entries past a smaller size given back
void d3d8_textures_cache_size(WlD3d8Device *dev);
// (xi texfirst S2) the shared constant alpha tiles made (at the device's making) and given back (at its end)
void d3d8_alpha_tiles_init(WlD3d8Device *dev);
void d3d8_alpha_tiles_fini(WlD3d8Device *dev);

// ---- the arrays' draws' layout and words (light.c; program.c's, its vertex programs, before the xi trim) ----
// The layout set (wl_gx_direct_layout), as the draw's arrays' words have it where light.c's d3d8_ff_cached made them
// (dev->words: the coordinates sent, and GX's texgen matrices from each one's set after the layout); the coordinates
// of a draw without them the identity (light.c; program.c's d3d8_program_layout before the xi trim)
void d3d8_ff_words_layout(WlD3d8Device *dev, WlGxDirectLayout *layout);
// (draw.c) the scratch of a draw's m GX vertices of `count` words each, where emit_words sends them from; NULL: no room
uint32_t *d3d8_words_room(WlD3d8Device *dev, uint32_t m, uint32_t count);
// A draw nothing of whose vertices the processor makes (its position GX's transform unit's, its colours and fog the
// same at every vertex, its coordinates GX's texgen's from registers as fetched): the colours' words each vertex sends
// (count of them: the layout's colours) and the registers GX reads from the vertex buffer's arrays (vbcache.c: v0 and
// the coordinates' sources). dev->words set for the layout; false: not such a draw.
// approxenv: the words of a cached draw made once from its vertices into the arrays besides the registers (the normal
// GX lights colour 0 from, a colour's word: d3d8_ff_derive; a vertex program's outputs before the xi trim). All zero:
// none (the registers alone). Part of the arrays' key, so its fields (a program's, 0 now) are kept as they were.
enum { D3D8_DER_ALPHA_NONE, D3D8_DER_ALPHA_SQUARE, D3D8_DER_ALPHA_COMPONENT };
typedef struct D3d8Derived {
    uint32_t serial; // the program's (a vertex program's serial before the xi trim; D3D8_FF_SERIAL now)
    uint32_t regs;   // the input registers they read (fetched with the arrays')
    uint16_t live;   // the outputs the program was run for (0 now)
    uint8_t stages;  // the coordinates made as (s, t) in the arrays (sent, read at their index)
    uint8_t sphere;  // ... of them, a cube map's sphere-map coordinate of the direction (d3d8_sphere_st_fast)
    uint8_t colors;  // bit c: colour c's word in the arrays (each vertex's own, read at its index)
    uint8_t lit;     // 1: the normal v[normal] in the arrays (GX's lighting of colour 0: program_light.c)
    uint8_t normal;
    uint8_t alpha; // lit: colour 0's alpha (D3D8_DER_ALPHA_*: none, |v[alpha_reg]|^2, alpha_sign v[alpha_reg][alpha_c])
    uint8_t alpha_reg, alpha_c;
    uint8_t projective; // of stages, those divided by q at each vertex (as stage_coord)
    // spheremap: bit 0, the normal v[normal] in the arrays (not lit: a sphere map's direction GX's texgen reads, through
    // the camera's frame); bit 1, colour 1 (in the arrays) a bumped reflection's N's colour (N / |N| / 2 + 1/2, alpha 1)
    uint8_t spheremap;
    float alpha_sign;
    float scale[D3D8_STAGES][2]; // a coordinate's scale (a linear texture's texels; 1 for a sphere map)
    // sphere2 (wave fps12): the words of stages that read constants too (D3d8ProgramShape.const_t), made for the
    // constants whose 64-bit hash is ckey (0, 0: none: every derived word the vertices' alone); of them `volume`, a
    // volume's (its slice chosen at each draw by its vertices' mean r: d3d8_program_cached_volume)
    uint32_t ckey[2];
    uint8_t volume;
    // ffarrays (light.c d3d8_ff_cached): 1, a fixed-function draw's entry (serial D3D8_FF_SERIAL), its derived words the
    // normal as fetched (lit) and each colour of `colors` its word as fetched (none: its registers alone); no program run
    uint8_t ff;
    uint8_t pad2[2];
} D3d8Derived;
// (ffarrays) the serial of a fixed-function draw's derived words: never a program's (d3d8_program_compile skips it)
#define D3D8_FF_SERIAL 0xFFFFFFFFu
typedef struct D3d8CachedDraw {
    uint32_t colors[2], count;
    uint32_t regs;       // bit r: v[r] read from the arrays
    D3d8Derived derived; // approxenv: the words made from the vertices too (serial 0: none)
} D3d8CachedDraw;
// ffarrays (light.c): a fixed-function draw GX's transform unit takes, unlit or lit by GX's
// lights (ff: d3d8_ff_begin's), each sampled stage's coordinate a two-number set of the vertex's (a texture transform
// and a linear texture's scale GX's texgen matrix from it): the colours each vertex sends, the registers the arrays hold
// (v0, the sets), the derived words (the normal, the colours of the declaration), dev->words as for a program's draw.
// false: not such a draw (dev->words unchanged)
bool d3d8_ff_cached(WlD3d8Device *dev, const D3d8Combine *c, const D3d8Decl *decl, const D3d8FfDraw *ff,
                    D3d8CachedDraw *out);
bool d3d8_ffarrays_old(void); // (the switch d3d8ffarraysold: light.c)
// fetchlive (light.c): the registers a fixed-function draw reads (bit r: v[r]) by its state and, once made, the
// combine's colours and stages (c NULL: before it, every enabled stage's set, colour 1 where a stage, SPECULARENABLE or
// vertex fog may want it); D3D8_FF_INPUTS under the switch d3d8fetchliveold or for `all` (d3d8drawselfold, a trace:
// every stage's coordinates and both colours made)
uint32_t d3d8_ff_live(const WlD3d8Device *dev, const D3d8Combine *c, bool rhw, bool all);
bool d3d8_fetchlive_old(void); // (the switch d3d8fetchliveold: light.c)
// the derived words of m vertices (fetched into dev->inputs: d->regs) into words (count a vertex): the normal at
// at_normal, colour c's word at at_color[c] (light.c; program.c's d3d8_program_derive, its fixed-function part, before
// the xi trim). vbroom: at_normal D3D8_AT_NONE: the normal not stored (vbcache.c keeps it as a column of the fetched
// register's x, y, z)
enum { D3D8_AT_NONE = 0xFF };
bool d3d8_ff_derive(WlD3d8Device *dev, const D3d8Derived *d, uint32_t m, uint32_t *words, uint32_t count,
                    uint8_t at_normal, const uint8_t at_color[2]);

bool d3d8_drawoh3_old(void); // (the switch d3d8drawoh3old: draw.c; read by vbcache.c)
// watchask (wave fps12): the write watch's answers kept (WlD3d8Memory.written_kept, gen). An entry under the watch
// keeps a D3d8WatchKept: the generation its "not written" holds at (gen 0: none; set to 0 whenever it is armed) and
// its ranges' region bits. d3d8_watch_kept says whether it holds now: the generation the same (one load), or no move
// since for a page of its bits' regions (a load a bit; then kept at the generation read), so that the entry is not
// asked about again until a page of its regions moved it. d3d8_watch_first is what a set of asks starts with (gen 0
// where nothing is kept: the guest's "d3d8watchaskold" gives the device no written_kept), d3d8_watch_ask asks about
// one range and leaves the generation all of the set's answers so far hold at (0: not all kept) and their bits,
// d3d8_watch_spans asks about n ranges in turn (the entry's kept set from their answers when none was written).
#define D3D8_WATCH_FIRST 0xFFFFFFFFu
static inline bool d3d8_watch_kept(const WlD3d8Device *dev, D3d8WatchKept *k) {
    const uint32_t *gen = dev->cfg.mem.gen;
    uint32_t g, bits;

    if (k->gen == 0) {
        return false;
    }
    g = __atomic_load_n(&gen[0], __ATOMIC_ACQUIRE);
    if (g == k->gen) {
        return true;
    }
    for (bits = k->bits; bits != 0; bits &= bits - 1u) {
        if ((int32_t)(__atomic_load_n(&gen[1u + (uint32_t)__builtin_ctz(bits)], __ATOMIC_RELAXED) - k->gen) > 0) {
            return false;
        }
    }
    k->gen = g; // (nothing of its regions moved up to g)
    return true;
}
static inline D3d8WatchKept d3d8_watch_first(const WlD3d8Device *dev) {
    D3d8WatchKept k;

    k.gen = dev->cfg.mem.written_kept != NULL && dev->cfg.mem.gen != NULL ? D3D8_WATCH_FIRST : 0u;
    k.bits = 0;
    return k;
}
static inline bool d3d8_watch_ask(WlD3d8Device *dev, uint32_t va, uint32_t bytes, uint32_t stamp, D3d8WatchKept *acc) {
    const WlD3d8Memory *m = &dev->cfg.mem;
    uint32_t k = 0, bits = 0;
    bool w;

    if (acc->gen == 0) {
        return m->written(m->ctx, va, bytes, stamp);
    }
    w = m->written_kept(m->ctx, va, bytes, stamp, &k, &bits);
    acc->gen = !w && k != D3D8_WATCH_FIRST && (acc->gen == D3D8_WATCH_FIRST || acc->gen == k) ? k : 0u;
    acc->bits |= bits;
    return w;
}
// (the answers kept, *entry from a set of asks that found nothing written)
static inline void d3d8_watch_keep(D3d8WatchKept *entry, D3d8WatchKept acc) {
    entry->gen = acc.gen == D3D8_WATCH_FIRST ? 0u : acc.gen;
    entry->bits = acc.bits;
}
static inline bool d3d8_watch_spans(WlD3d8Device *dev, uint32_t n, const uint32_t *va, const uint32_t *bytes,
                                    const uint32_t *stamp, D3d8WatchKept *entry) {
    D3d8WatchKept acc;
    uint32_t s;

    if (d3d8_watch_kept(dev, entry)) {
        return false;
    }
    acc = d3d8_watch_first(dev);
    for (s = 0; s < n; s++) {
        if (d3d8_watch_ask(dev, va[s], bytes[s], stamp[s], &acc)) {
            return true;
        }
    }
    d3d8_watch_keep(entry, acc);
    return false;
}
// ---- vbcache.c: vertex buffers converted once into GX's arrays ----
// A draw's vertices (the registers of D3d8CachedDraw.regs: v0's x, y, z, each other's x, y) as GX's arrays: vertex i's
// words at words + i * count, register r's first at at[r]. Kept by the draw's first vertex, vertex count and each
// register's element (its address, stride, type), made at the second draw of the same vertices unchanged (the write
// watch, WlD3d8Memory.written, or a Lock: wl_d3d8_invalidate), the least recently drawn given back past a budget.
typedef struct D3d8VbcArrays {
    const uint32_t *words;
    uint32_t count;
    uint8_t at[D3D8_REGS];
    // approxenv: the derived words' places (D3d8Derived): a stage's (s, t), the normal, a colour's word (0: none)
    uint8_t at_tex[D3D8_STAGES], at_normal, at_color[2];
    // vbroom: register r's words an array of their own (cols[r], col_stride[r] bytes a vertex; NULL: words + at[r]),
    // the derived normal's (col_normal, 12 bytes a vertex; NULL: words + at_normal), the derived words those of `has`
    // (D3D8_VBC_HAS_*: their places then from 0)
    const uint32_t *cols[D3D8_REGS], *col_normal;
    // (dyncolour: dyn_columns) colour n's words a column of their own (4 bytes a vertex; NULL: words + at_color[n])
    const uint32_t *col_color[2];
    uint8_t col_stride[D3D8_REGS];
    uint8_t has;
    // lightheadroom: of a fixed-function lit entry with colour 0 (vcolit's), its least and most in each component over
    // the vertices (the DIFFUSE register as fetched: light.c d3d8_ff_known); the entry's slot (d3d8_vbcache_give_up)
    float c0_lo[3], c0_hi[3];
    // (xi crowdlit, pointlit) of such an entry, its positions' box (p_known: had; light.c d3d8_ff_known)
    float p_lo[3], p_hi[3];
    bool p_known;
    uint16_t slot;
    // dynarrays: d3d8_vbcache_find's false for a buffer the write watch found written (its arrays given up, or left
    // alone a while after it was): the draw's arrays may be made for the frame (d3d8_vbcache_dynamic); vbcdyn: for any
    // asked draw its buffer's arrays did not give (miss: why, WL_D3D8_VBCMISS_*; WL_D3D8_VBCMISS_NONE: given)
    bool changing;
    uint8_t miss;
    // dyntrans: a block of the frame's arrays not yet written back from the data cache (a GX-lit draw dynlit gathers:
    // d3d8_vbcache_dyn_commit if GX reads it after all, else d3d8_vbcache_dyn_back after the draw), its bytes
    bool dyn_defer;
    uint32_t dyn_bytes;
} D3d8VbcArrays;
enum { D3D8_VBC_HAS_NORMAL = 1u << 0, D3D8_VBC_HAS_COLOR0 = 1u << 1, D3D8_VBC_HAS_TEX0 = 1u << 3 };
// (vbcroom) the cache's entries by default (wl_d3d8_set_vbcache_entries), and at most (VBC_NONE below them)
enum { D3D8_VBC_ENTRIES = 2048, D3D8_VBC_ENTRIES_MAX = 8192 };
typedef struct D3d8VbCache D3d8VbCache;
enum { D3D8_VBC_DEFAULT_KB = 1024 };
bool d3d8_vbcache_on(const WlD3d8Device *dev);
// the draw's arrays for m vertices from `lo` of the declaration's streams (dev->inputs room for m vertices, its
// contents not kept); false: not kept (yet), the draw fetched and made as before
// (approxenv: derived, NULL or serial 0 for none: its words made into the arrays too, D3d8Derived)
bool d3d8_vbcache_find(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t regs,
                       const D3d8Derived *derived, D3d8VbcArrays *out);
// dynarrays (vbcache.c): a fixed-function draw's arrays made for this frame from its m vertices fetched (dev->inputs:
// v0, the coordinate registers of `regs`, the derived normal and colours of d3d8_ff_cached's derived words) into a
// piece of a ring GX reads, the same words d3d8_vbcache_find's arrays hold, in one block (out: no columns, slot none).
// Not made (the switch d3d8dynarraysold, no ring, its room in use by frames GX has not finished, a draw larger
// than a piece): the draw made as before. The ring: wl_d3d8_set_dynarrays_kb's KB (D3D8_DYN_KB by default) in up to
// D3D8_DYN_PIECES_MAX pieces of D3D8_DYN_PIECE_KB, a piece taken again once GX is past the last frame that drew from it
// (wl_gx_frame_retired), never waited for.
// Not `fetched`: made from the guest's bytes where every register the arrays hold is a FLOAT3 (v0, the normal), FLOAT2
// (a coordinate set) or D3DCOLOR (a colour) element (D3D8_DYN_MADE), else D3D8_DYN_FETCH: asked again once the draw's
// vertices are fetched. D3D8_DYN_NOT: not made. GX's lights at half waiting for colour 0's range (ff->half_pending:
// lightheadroom) chosen first from the colours' least and most (the guest's bytes or the fetched; d3d8_ff_known, as
// d3d8_vbcache_find's arrays' c0_lo, c0_hi): D3D8_DYN_CPU where they are not GX's (the processor's: the vertices to be
// fetched and lit, d3d8_ff_begin).
enum { D3D8_DYN_KB = 2048, D3D8_DYN_PIECE_KB = 128, D3D8_DYN_PIECES_MAX = 32 };
enum { D3D8_DYN_NOT = 0, D3D8_DYN_MADE, D3D8_DYN_FETCH, D3D8_DYN_CPU };
int d3d8_vbcache_dynamic(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t regs,
                         const D3d8Derived *derived, bool fetched, D3d8FfDraw *ff, D3d8VbcArrays *out);
// dyncache (vbcache.c): the direct path's elements in the words' order: v0 (FLOAT3), each coordinate set (FLOAT2, nreg of
// them, at most D3D8_STAGES), the normal (FLOAT3, lit), each colour (D3DCOLOR, colors bit j: colour j); each its guest
// bytes at the draw's first vertex (dyn_element's: every byte the m vertices read of it given), its stream's stride and
// the stream (the streams other than v0's are asked for ahead by the first element read from them)
typedef struct D3d8DynEls {
    const uint8_t *pos, *coord[D3D8_STAGES], *normal, *color[2];
    uint32_t s_pos, s_coord[D3D8_STAGES], s_normal, s_color[2];
    uint8_t st_pos, st_coord[D3D8_STAGES], st_normal, st_color[2];
    uint32_t nreg, colors;
    bool lit;
} D3d8DynEls;
// the m vertices' words (3 + 2 nreg + 3 for the normal + 1 a colour each) into block: 32-byte aligned, its bytes (the
// words rounded up to 32) its own (the padding past the last word may be zeroed). In one pass, a vertex's words at a
// time, each line zeroed in the data cache (dcbz) before its first word, the guest's bytes asked for ahead (dcbt);
// `columns` (the switch d3d8dyncacheold): a column at a time, as before. The same words either way. `bytes` the block's
// (the words rounded up to 32, as d3d8_vbcache_dynamic takes it from the ring); false, nothing written, where the block
// is not 32-byte aligned or not that size, or the shape not one D3d8DynEls holds (not reached).
bool d3d8_dyn_make(const D3d8DynEls *e, uint32_t m, uint32_t *block, uint32_t bytes, bool columns);
// dyntrans (vbcache.c): a block of the frame's arrays made with dyn_defer written back now (GX reads it: the gather
// not made after all), or given back to the ring after its draw (its words gathered into the FIFO, none read by GX)
void d3d8_vbcache_dyn_commit(WlD3d8Device *dev, D3d8VbcArrays *a);
void d3d8_vbcache_dyn_back(WlD3d8Device *dev, D3d8VbcArrays *a);
// (tests, xi dyntrans) dynlit's gather refused for every draw (draw.c dynlit_sources 0, as for a draw it cannot take):
// a GX-lit draw of the frame's arrays then read by index, its block written back after all (d3d8_vbcache_dyn_commit)
// and kept; false, as at the start: dynlit_sources's own answer
void d3d8_dynlit_refuse_for_tests(bool on);
#if !(defined(__powerpc__) || defined(__PPC__))
// (tests, off PowerPC, where the one pass has no dcbz or dcbt: on_zero is called where it would zero the line holding
// `at` (and must zero it itself, as dcbz would), on_touch where it would ask for that line; NULL, as at the start: none)
void d3d8_dyn_set_hooks(void (*on_zero)(uintptr_t at), void (*on_touch)(uintptr_t at));
#endif
// the arrays given to GX (after the layout) for the coordinates dev->words sends
void d3d8_vbcache_arrays(WlD3d8Device *dev, const D3d8VbcArrays *a);
// lightheadroom: the arrays d3d8_vbcache_find gave this draw of m vertices not drawn from after all (GX's lights not
// exact for their colours: the processor's), given up and not made again for a while (VBC_RETRY_FRAMES)
void d3d8_vbcache_give_up(WlD3d8Device *dev, const D3d8VbcArrays *a, uint32_t m);
void d3d8_vbcache_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes); // (wl_d3d8_invalidate: a Lock)
// (memory.c) the arrays' region given back for room (every array given up; not while the draw being made reads one):
// false when there is none to give
bool d3d8_vbcache_evict(WlD3d8Device *dev);
void d3d8_vbcache_free(WlD3d8Device *dev); // (wl_d3d8_destroy, GX waited for)
bool d3d8_dynarrays_old(void); // (the switch d3d8dynarraysold: vbcache.c)
bool d3d8_dyn_probe(void);     // (dyncolour: wl_d3d8_set_dyn_probe, vbcache.c)
bool d3d8_dyn_nolist(void);    // (dyncolour: wl_d3d8_set_dyn_nolist, vbcache.c)
bool d3d8_dyn_arms_on(void);   // (dynarms: wl_d3d8_set_dyn_arms, vbcache.c)
bool d3d8_dyn_log_on(void);    // (dynarms: wl_d3d8_set_dyn_log, vbcache.c)
bool d3d8_dyn_log_frame(uint32_t frame); // (... whether the device's frame is one it logs)
// dynarms' log of a draw from the frame's arrays (draw.c): one record a draw, a few to a line; the frame's last line
// at its present (device.c)
void d3d8_dyn_log_end(WlD3d8Device *dev);
// dynclass (device.h wl_d3d8_set_dyn_class, vbcache.c): whether a draw of the frame's arrays of this class (GX-lit or
// not) is taken from them, the GX frame being built's class
bool d3d8_dyn_class_takes(bool gx_lit);
// dynlit (device.h wl_d3d8_set_dynlit_old, vbcache.c): how a GX-lit draw from the frame's arrays is sent: its vertices'
// words gathered from the arrays and sent at each vertex (DIRECT, the default), its normal alone so (NORMAL: the
// switch dynlitnrm, the position and coordinates read by GX by index), or every attribute read by GX by index (OLD:
// dynlitold, as before)
enum { D3D8_DYNLIT_DIRECT = 0, D3D8_DYNLIT_NORMAL = 1, D3D8_DYNLIT_OLD = 2 };
unsigned d3d8_dynlit(void);
bool d3d8_dyn_dlog_on(void);              // (dynclass: wl_d3d8_set_dyn_dlog, vbcache.c)
bool d3d8_dyn_dlog_frame(uint32_t frame); // (... whether the device's frame is one it logs)
void d3d8_dyn_dlog_end(WlD3d8Device *dev); // (draw.c: the logged frame's lines written, at its present: device.c)
// (draw.c: the log's held lines' buffer malloc'd (on) or its lines written and freed (off); whether it is had)
bool d3d8_dyn_dlog_hold(bool on);

// ---- dlist.c (wave fps11): a draw from the arrays as a GX display list ----
// A draw from the vertex buffers' arrays (vbcache.c, rigid or skinned) sends the same bytes at every frame while its
// indices, its layout's stores and the words every vertex sends are unchanged: its primitives are recorded once into
// a display list (gx_direct.h, dlist) and called after. An entry is kept by the draw's indices (their address and
// count, the base vertex, the primitive), made at an array draw, its indices' bytes under the write watch (a Lock:
// d3d8_dlist_invalidate); at a later draw they are not read while unchanged (their range kept), and a list is made at
// the first array draw that finds them so, then called by each draw of the same bytes (the shape, the base, the words,
// a skinned draw's matrix bytes' version: D3d8DlList's key; two a draw's indices, its passes). Their memory is a
// region of D3D8_DL_DEFAULT_KB, the least recently called given up for room, a list given up retired until GX is past
// the last frame that called it. "d3d8dlistold" (WL_XB_D3D8DLISTOLD=1): every draw's indices read and its primitives
// sent, as before.
enum { D3D8_DL_DEFAULT_KB = 512, D3D8_DL_WORDS = 4 }; // (a list's key keeps at most D3D8_DL_WORDS words)
typedef struct D3d8DlHit {
    void *entry;                    // (dlist.c's: the draw's indices kept; NULL: none)
    bool unread;                    // its indices not read (unchanged): read before anything reads p.seq
    bool keyed;                     // the key below a draw dlist.c takes (an entry may be made at its emit)
    uint32_t va, count, base, prim; // the key: the indices' address and count, the base vertex, the primitive
    uint32_t l16, h16;              // (read) their smallest and largest, for d3d8_dlist_noted
    const uint8_t *idx;             // the indices' bytes (the draw's src->idx16: their sum, d3d8_dlist_noted)
} D3d8DlHit;
bool d3d8_dlist_old(void); // (the switch d3d8dlistold)
bool d3d8_dlist_on(const WlD3d8Device *dev);
// The draw's 16-bit indices (src->idx16, at src->idx_va) looked up: true when an entry keeps them unchanged since they
// were read (*l16, *h16 their smallest and largest; hit->unread: the caller reads them only where they are needed);
// false: the caller reads them (and, at an array draw, d3d8_dlist_noted)
bool d3d8_dlist_indices(WlD3d8Device *dev, const D3d8DrawSource *src, uint32_t prim, uint32_t count, uint32_t *l16,
                        uint32_t *h16, D3d8DlHit *hit);
// An array draw whose indices were read (hit->l16, h16): its entry made (or its range noted again after a write)
void d3d8_dlist_noted(WlD3d8Device *dev, D3d8DlHit *hit);
// The draw's list of the same bytes called (the layout set's `shape`, the references' base, the n words every vertex
// sends, a skinned draw's matrix bytes' `version`, 0 for a rigid draw's): false when none is (none called)
bool d3d8_dlist_call(WlD3d8Device *dev, D3d8DlHit *hit, uint64_t shape, uint32_t base, const uint32_t *words,
                     uint32_t n, uint32_t version);
// Room for a new list of `bytes` for the draw (32-byte aligned memory GX reads): NULL when none is to be made now
// (no room, its indices not seen unchanged, made again too often)
void *d3d8_dlist_room(WlD3d8Device *dev, D3d8DlHit *hit, uint32_t bytes);
// The list recorded into d3d8_dlist_room's memory kept with its key and called (true); list NULL or its bytes 0: the
// room given back (false)
bool d3d8_dlist_made(WlD3d8Device *dev, D3d8DlHit *hit, void *room, const WlGxDirectList *list, uint32_t base,
                     const uint32_t *words, uint32_t n, uint32_t version);
void d3d8_dlist_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes); // (a Lock: d3d8_vbcache_invalidate's)
void d3d8_dlist_free(WlD3d8Device *dev);                                    // (d3d8_vbcache_free's: GX waited for)
// The region's size for the devices whose region is had after this (0: D3D8_DL_DEFAULT_KB; a test's smaller one)
void d3d8_dlist_set_kb(uint32_t kb);

// ---- fetchcache.c: vertex buffers' converted inputs kept across draws ----
typedef struct D3d8FetchCache D3d8FetchCache;
enum { D3D8_FC_DEFAULT_KB = 512 };
// the draw's m vertices from `lo` of the declaration's streams (no user pointer, not spread) into v, the registers
// `live` as d3d8_fetch_draw makes them, the kept conversions copied from the cache; false: not kept (yet, or the
// cache off): v's contents undefined, the draw fetched as before
bool d3d8_fetchcache_draw(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                          float (*v)[D3D8_REGS][4]);
void d3d8_fetchcache_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes); // (wl_d3d8_invalidate: a Lock)
void d3d8_fetchcache_free(WlD3d8Device *dev);

// ---- vbmem (wave fps9): the vertex caches' room lent by the arena ----
// Each cache (vbcache.c, fetchcache.c) short of room in its budget at a frame asks the arena for one piece of its
// free memory (d3d8_mem_get_free: no texture given back for it) when the largest free piece holds it and
// D3D8_LEND_MARGIN_KB more and no texture was made for D3D8_LEND_SETTLE_FRAMES (a level's textures that still come in
// would be given room lower in the arena than it, and its scratch above them: a10 to d40 gave back twice the textures
// lent so), after a piece given back not before D3D8_LEND_RETRY_FRAMES (doubled at each, to D3D8_LEND_RETRY_MAX).
// memory.c gives the pieces back before any texture (d3d8_lent_back: the arrays' retired, GX may read them; the
// inputs' at once). d3d8vbmemold: none lent, and the least recently drawn found by a scan, as before. vbroom: the
// arrays' piece D3D8_VBC_LEND_ROOM_KB (their columns shared, the test title's d20 and c40 hold theirs in MEM1's 1 MB and a30's
// arena has no 2 MB free piece; d3d8vbroomold: D3D8_VBC_LEND_KB).
enum {
    D3D8_VBC_LEND_KB = 1024,
    D3D8_VBC_LEND_ROOM_KB = 512,
    D3D8_FC_LEND_KB = 1024,
    D3D8_LEND_MARGIN_KB = 1024,
    D3D8_LEND_SETTLE_FRAMES = 300,
    D3D8_LEND_RETRY_FRAMES = 600,
    D3D8_LEND_RETRY_MAX = 19200,
};
bool d3d8_vbmem_old(void);
bool d3d8_vbroom_old(void); // (the switch d3d8vbroomold: vbcache.c)
bool d3d8_vbcache_lend_back(WlD3d8Device *dev);    // false: none lent, or the draw being made reads from it
bool d3d8_fetchcache_lend_back(WlD3d8Device *dev); // false: none lent
bool d3d8_lent_back(WlD3d8Device *dev);            // (memory.c, before a texture is given back) either given back
bool d3d8_lend_ok(WlD3d8Device *dev, uint32_t bytes); // textures settled, the arena's largest free piece holds bytes + margin

// ---- fetch3 (wave fps11): the fetch and the kept conversions cheaper (vertex.c, fetchcache.c) ----
bool d3d8_fetch3_old(void); // (wl_d3d8_set_fetch3_old: the way before)
// a kept draw's other registers (fetchcache.c): d3d8_fetch_draw's of the m vertices from lo for the registers `live`
// but those `kept`, whose elements' ranges are not looked at again (looked at when the draw was kept, under the write
// watch since, in memory that stays the guest's: the caller copies them from the cache)
bool d3d8_fetch_draw_rest(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                          uint32_t kept, float (*v)[D3D8_REGS][4]);
// the kept conversions' cache and its block made at the device's creation (device.c) and at a new budget, not at the
// first entry made (mid-level: memheap's post); nothing with d3d8fetch3old or no write watch
void d3d8_fetchcache_init(WlD3d8Device *dev);

// ---- fetchexp (wave fps12): the floats' and NORMPACKED3's fetch and the kept copies two vertices a turn ----
bool d3d8_fetchexp_old(void); // (wl_d3d8_set_fetchexp_old, vertex.c: the way before)
// a kept draw's other registers (fetchcache.c): d3d8_fetch_draw_rest's, its plan's list of the elements it leaves to
// the fetch (els[0..n), in the declaration's order: those of the registers not kept) looked at alone
bool d3d8_fetch_draw_els(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                         const uint8_t *els, uint32_t n, float (*v)[D3D8_REGS][4]);

// ---- draw4 (wave fps13): a draw's own work less (draw.c, program.c's dispatch, fetchcache.c) ----
extern bool d3d8_draw4_off; // (wl_d3d8_set_draw4_old, draw.c: the way before; read in place on every draw)
static inline bool d3d8_draw4_old(void) {
    return d3d8_draw4_off;
}

// ---- texbind (wave fps13): a colour-indexed texture's bind held like the others' (texture.c) ----
extern bool d3d8_texbind_off; // (wl_d3d8_set_texbind_old, texture.c: the way before)
// the key of a colour-indexed texture's palette just made (t->tlut: its entries), another texture's of the same entries
uint32_t d3d8_palette_key(WlD3d8Device *dev, const D3d8Texture *t);

// ---- tev2 (wave fps13, combine.c) ----
// a program's selections its stages do not read made one value (KSEL_1, swap table 0): every program combine.c makes
void d3d8_tev2_canon(WlTevProgram *p);



// ---- xi zone Z4 (2026-11-24; docs/wii.md "The zone draw as a list call (Z4)"): the capture of begin's GX setters ----
// While d3d8_z4_cap is set (draw.c, a begin whose draw Z4 will keep a record of) every setter of the direct layer that
// wl_d3d8_external_begin's path makes is also logged by value (draw.c d3d8_z4_log_*); the setters the draw's matrices
// and lights are (position matrix, projection, lighting, material) are not in the record but run again each draw. The
// device files call the setters under their own names: these inline forms log, then make the real call.
extern bool d3d8_z4_cap;
bool d3d8_texture_touch(WlD3d8Device *dev, D3d8Texture *t, uint32_t key, const void *const img[3]); // (texture.c)
void d3d8_raster_fog_shape(WlGxDirectFog *fog, float start, float end, float density);                 // (raster.c)
void d3d8_fog_sent(float levels[2], uint32_t *rgba);                                                    // (raster.c)
void d3d8_raster_fog_set(const WlGxDirectFog *fog);                                              // (raster.c)
void d3d8_z4_log_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler, const WlGxTlut *tlut);
void d3d8_z4_log_tev(const WlTevProgram *p, uint32_t flags);
void d3d8_z4_log_raw(unsigned kind, unsigned a, unsigned b, unsigned c, unsigned d);
void d3d8_z4_log_ptr(unsigned kind, unsigned n, const void *data, unsigned bytes);
void d3d8_z4_log_lighting(const WlGxDirectLighting *l);
void d3d8_z4_log_material(unsigned c, uint32_t rgba);
enum {
    D3D8_Z4_TEX = 1, D3D8_Z4_TEV, D3D8_Z4_ZMODE, D3D8_Z4_ZEARLY, D3D8_Z4_ALPHA, D3D8_Z4_BLEND, D3D8_Z4_BLEND_EX,
    D3D8_Z4_CUPD, D3D8_Z4_CULL, D3D8_Z4_DITHER, D3D8_Z4_FOG, D3D8_Z4_LAYOUT, D3D8_Z4_TEXGEN
};
#define Z4_CAP __builtin_expect(d3d8_z4_cap, 0)
static inline void z4_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *s, const WlGxTlut *t) {
    if (Z4_CAP) d3d8_z4_log_texture(map, tex, s, t);
    (wl_gx_direct_texture)(map, tex, s, t);
}
static inline void z4_tev(const WlTevProgram *p) {
    if (Z4_CAP) d3d8_z4_log_tev(p, 0xFFFFFFFFu);
    (void)wl_tev_apply_unchecked(p);
}
static inline void z4_tev_ex(const WlTevProgram *p, uint32_t flags) {
    if (Z4_CAP) d3d8_z4_log_tev(p, flags);
    wl_tev_apply_unchecked_ex(p, flags);
}
static inline void z4_zmode(bool test, WlGxCompare f, bool write) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_ZMODE, test, (unsigned)f, write, 0);
    (wl_gx_direct_zmode)(test, f, write);
}
static inline void z4_zearly(bool e) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_ZEARLY, e, 0, 0, 0);
    (wl_gx_direct_zcompare_early)(e);
}
static inline void z4_alpha(WlGxCompare f, uint8_t r) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_ALPHA, (unsigned)f, r, 0, 0);
    (wl_gx_direct_alpha_compare)(f, r);
}
static inline void z4_blend(WlGxBlendMode m, WlGxBlendFactor s, WlGxBlendFactor d) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_BLEND, (unsigned)m, (unsigned)s, (unsigned)d, 0);
    (wl_gx_direct_blend)(m, s, d);
}
static inline void z4_blend_ex(WlGxBlendMode m, WlGxBlendFactor s, WlGxBlendFactor d, WlGxLogicOp op) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_BLEND_EX, (unsigned)m, (unsigned)s, (unsigned)d, (unsigned)op);
    (wl_gx_direct_blend_ex)(m, s, d, op);
}
static inline void z4_cupd(bool c, bool a) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_CUPD, c, a, 0, 0);
    (wl_gx_direct_color_update)(c, a);
}
static inline void z4_cull(WlGxCull c) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_CULL, (unsigned)c, 0, 0, 0);
    (wl_gx_direct_cull)(c);
}
static inline void z4_dither(bool on) {
    if (Z4_CAP) d3d8_z4_log_raw(D3D8_Z4_DITHER, on, 0, 0, 0);
    (wl_gx_direct_dither)(on);
}
static inline void z4_fog(const WlGxDirectFog *f) {
    if (Z4_CAP) d3d8_z4_log_ptr(D3D8_Z4_FOG, f != NULL, f, f != NULL ? (unsigned)sizeof *f : 0u);
    (wl_gx_direct_fog)(f);
}
static inline void z4_layout(const WlGxDirectLayout *l) {
    if (Z4_CAP) d3d8_z4_log_ptr(D3D8_Z4_LAYOUT, 0, l, (unsigned)sizeof *l);
    (wl_gx_direct_layout)(l);
}
static inline void z4_texgen(unsigned n, WlGxDirectTexSource src, const float m[2][4]) {
    if (Z4_CAP) {
        float z[8] = {0};
        d3d8_z4_log_ptr(D3D8_Z4_TEXGEN, n | (unsigned)src << 8 | (m != NULL ? 1u << 16 : 0u), m != NULL ? (const void *)m : (const void *)z, 32u);
    }
    (wl_gx_direct_texgen)(n, src, m);
}
static inline void z4_lighting(const WlGxDirectLighting *l) {
    if (Z4_CAP) d3d8_z4_log_lighting(l);
    (wl_gx_direct_lighting)(l);
}
static inline void z4_material(unsigned c, uint32_t rgba) {
    if (Z4_CAP) d3d8_z4_log_material(c, rgba);
    (wl_gx_direct_material)(c, rgba);
}
// (the device files' calls, under their names)
#define wl_gx_direct_texture z4_texture
#define wl_tev_apply_unchecked z4_tev
#define wl_tev_apply_unchecked_ex z4_tev_ex
#define wl_gx_direct_zmode z4_zmode
#define wl_gx_direct_zcompare_early z4_zearly
#define wl_gx_direct_alpha_compare z4_alpha
#define wl_gx_direct_blend z4_blend
#define wl_gx_direct_blend_ex z4_blend_ex
#define wl_gx_direct_color_update z4_cupd
#define wl_gx_direct_cull z4_cull
#define wl_gx_direct_dither z4_dither
#define wl_gx_direct_fog z4_fog
#define wl_gx_direct_layout z4_layout
#define wl_gx_direct_texgen z4_texgen
#define wl_gx_direct_lighting z4_lighting
#define wl_gx_direct_material z4_material

#endif
