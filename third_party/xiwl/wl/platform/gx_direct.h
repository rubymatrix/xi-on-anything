// SPDX-License-Identifier: MIT
// GX driven directly, for a renderer whose state is beyond wl_gx's recipes and its one vertex layout:
// an emulated GPU's (xbox/gpu's NV2A backend), which brings its own TEV programs (wl_tev_apply), up to
// two colours and eight texture coordinates a vertex, any blend factors, its own projection matrix
// and texture objects on any texture map. These calls bypass wl_gx's state shadow:
// wl_gx_direct_begin marks it unknown, and the caller then sets everything it relies on.
//
// The transform unit's flush: GX's transform unit can hang (GX_DrawDone, or a frame's token, never
// arrives) when a primitive it clips follows a raster state change such as an EFB copy, a draw-sync
// token or a draw-done. libogc names the remedy, GX_SetMisc(GX_MT_XF_FLUSH, GX_XF_FLUSH_SAFE), but its
// GX_Begin sends only the primitive (from disassembly of libogc's gx.o). So the
// first wl_gx_direct_draw after wl_gx_direct_begin or wl_gx_direct_flush_after is preceded by a strip
// of eight vertices of zeros in its own format, which are one point and draw nothing. Every draw-sync
// token wl/platform sends (a fence's, put off or not, wl_gx_sync's, a frame's, hwcount's marks) asks for
// the flush itself, as it goes into the FIFO.
// Its safe mode (wl_gx_direct_set_xf_flush_safe, off by default: an A/B of the console's GPU hangs) sends
// the strip before every primitive that follows any raster state (a BP register: blend, depth, the TEV, a
// texture or TLUT load, the generator mode), as the Nintendo SDK's GXSetMisc(GX_MT_XF_FLUSH,
// GX_XF_FLUSH_SAFE) has GXBegin do after any BP write: about three times the flushes (a10, 104 -> 337 a
// frame, 1.3% more FIFO bytes).
//
// Indexed attributes. An attribute the layout marks indexed is not sent with each vertex but read by
// GX from an array (wl_gx_direct_array) at a 16-bit index the vertex sends in its place
// (wl_gx_direct_vertex_index): geometry converted once and kept (xbox/gpu's vertex cache) costs the
// processor two bytes an attribute a vertex.
//
// The matrix palette. A layout with matrix_index has each vertex choose its position matrix among GX's ten
// (GX_PNMTX0 + 3 k, loaded by wl_gx_direct_position_matrices) by the index it sends first (GX_VA_PNMTXIDX, direct,
// one byte), as the GC/Wii SDK skins a model (the GC Graphics Programmer's Guide's "Matrix Index" and the RVL SDK's
// GXSetVtxDesc, GXLoadPosMtxImm): a skinned model's vertices each transformed by its own node's matrix with one
// projection. The index chooses the normal matrix too (GX_PNMTX0 + 3 k's, loaded by wl_gx_direct_normal_matrices),
// so a lit channel's normal goes through its vertex's own; such a layout's projected coordinates are sphere maps'
// directions alone. skinarrays: such a layout may index its other attributes too (WlGxDirectLayout.indexed), each
// vertex then its index byte (or two) first, direct (GX_VA_PNMTXIDX is direct alone: GXSetVtxDesc's page), then its
// indices and words (wl_gx_direct_vertices_matrix_index): a skinned buffer's vertices made once into arrays, only
// each vertex's matrix byte and its indices sent.
//
// The Wii backend is wii/gx_direct_wii.c; the host's (host/gx_direct_host.c) records what was asked
// (host/gx_direct_host.h).
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/platform.h"
#include "wl/platform/tev.h"

// blend modes and factors, in GX's numbering (GX_BM_*, GX_BL_*: the colour factors are the other
// side's, a source's factor of the destination colour and a destination's of the source colour)
typedef enum {
    WL_GX_BM_NONE = 0,
    WL_GX_BM_BLEND,
    WL_GX_BM_LOGIC,
    WL_GX_BM_SUBTRACT // destination minus source
} WlGxBlendMode;
typedef enum {
    WL_GX_BL_ZERO = 0,
    WL_GX_BL_ONE,
    WL_GX_BL_OTHERCLR,    // GX_BL_SRCCLR / GX_BL_DSTCLR
    WL_GX_BL_INVOTHERCLR, // GX_BL_INVSRCCLR / GX_BL_INVDSTCLR
    WL_GX_BL_SRCALPHA,
    WL_GX_BL_INVSRCALPHA,
    WL_GX_BL_DSTALPHA,
    WL_GX_BL_INVDSTALPHA
} WlGxBlendFactor;

typedef enum {
    WL_GX_DIRECT_POINTS = 0,
    WL_GX_DIRECT_LINES,
    WL_GX_DIRECT_LINE_STRIP,
    WL_GX_DIRECT_TRIANGLES,
    WL_GX_DIRECT_TRIANGLE_STRIP,
    WL_GX_DIRECT_TRIANGLE_FAN,
    WL_GX_DIRECT_QUADS
} WlGxDirectPrim;

// A vertex: its position (three floats, through the identity position matrix), its colours (bytes
// r, g, b, a) and texture coordinates; the layout says which of them are sent.
typedef struct WlGxDirectVertex {
    float position[3];
    uint8_t color[2][4];
    float texcoord[8][2];
    // a projected coordinate's q (WlGxDirectLayout.texcoords_projected), which GX divides s and t by
    float texcoord_q[8];
    // the normal (WlGxDirectLayout.lit), which the lit channels read
    float normal[3];
    // its position matrix's index (WlGxDirectLayout.matrix_index): 3 k for matrix k (GX_PNMTX0 + 3 k)
    uint8_t matrix;
    // its sphere map's texture matrix (WlGxDirectLayout.texcoords_normal_sphere): the row wl_gx_direct_sphere_matrices
    // gave the matrix
    uint8_t texmatrix;
} WlGxDirectVertex;

typedef struct WlGxDirectLayout {
    uint8_t colors;     // 0, 1 or 2: COLOR0A0, COLOR1A1 (the vertex's colours, unlit)
    uint8_t texcoords;  // bit n: texture coordinate n is sent (GX_VA_TEXn -> GX_TEXCOORDn, identity)
    uint8_t texcoord_s; // of them, those of one component (s); the others two (s, t)
    // bit n: texture coordinate n is not sent but made by the transform unit from the position
    // (wl_gx_direct_texgen with WL_GX_DIRECT_TG_POSITION) or from another coordinate's input
    // (WL_GX_DIRECT_TG_INPUT0 + k)
    uint8_t texcoords_generated;
    // the attributes read from arrays at the vertex's index (bit WL_GX_DIRECT_ARRAY_*: the position,
    // a colour, a texture coordinate the layout has), the others sent
    uint16_t indexed;
    // bit n: texture coordinate n is projective, (s, t, q) with q divided per pixel (not per vertex):
    // at most WL_GX_DIRECT_PROJECTED of them, not in texcoords. GX takes them as the vertex's normal
    // (one) or its normal, binormal and tangent (two or three: nine numbers, the unused zero), sent
    // after the position, and makes each through a 3x4 generator
    uint8_t texcoords_projected;
    // bit n: channel n lit by the transform unit from the vertex's normal (0 COLOR0, 1 ALPHA0,
    // 2 COLOR1, 3 ALPHA1; wl_gx_direct_lighting), its vertex colour unread. The normal (three
    // floats) is then sent after the position, and a layout's projected coordinates after it, in the
    // binormal and tangent (the normal's and theirs at most WL_GX_DIRECT_PROJECTED in all).
    uint8_t lit;
    // bit c: colour c (one of the layout's colours) is the same for every vertex and not sent: its
    // unlit channels' material is the register wl_gx_direct_material set (GX_SRC_REG, the value GX
    // would interpolate from equal vertex colours). A lit channel's material is the same register:
    // its components there white.
    uint8_t colors_register;
    // of texcoords_projected, bit n: a sphere map's coordinate, its three numbers not (s, t, q) but a
    // direction d of unit length (0 for none), from which the transform unit makes (s, t) =
    // normalize(d + (0, 0, 1)).xy / 2 + 1/2 (its normalize and second matrix), q 1: the processor's
    // wl_nv2a_sphere_coordinates for d's direction, in the GX's arithmetic
    uint8_t texcoords_sphere;
    // each vertex sends first its position matrix's index (the matrix palette, above): GX_VA_PNMTXIDX, one byte on the
    // wire, as words the vertex's first word (3 k for matrix k, in its low byte); with indexed, the byte (or two) a
    // vertex's own, wl_gx_direct_vertices_matrix_index's (skinarrays). lit: its normal
    // through matrix k's normal matrix (wl_gx_direct_normal_matrices); a sphere map's direction (texcoords_sphere) may
    // ride along too (after the normal when lit), the transform unit's normalize reading it as sent.
    uint8_t matrix_index;
    // approxskin: bit n (one at most; n below 4 with no other generated coordinate above 3): coordinate n a sphere
    // map's made by the transform unit from the vertex's normal as sent (a lit matrix_index layout's), through the
    // texture matrix the vertex chooses by a second index byte after its position matrix's (GX_VA_TEXnMTXIDX: the
    // first word's second byte, the row wl_gx_direct_sphere_matrices gave), normalized, halved and moved by 1/2
    // (the sphere map's second matrix): (s, t) = normalize(m (n, 1)).xy / 2 + 1/2. Not sent, nor in texcoords,
    // texcoords_generated or texcoords_projected. The GC Graphics Programmer's Guide's texgen from the normal by a
    // per-vertex texture matrix (GXSetVtxDesc's GX_VA_TEXnMTXIDX, GXSetTexCoordGen2's normalize and post-matrix).
    uint8_t texcoords_normal_sphere;
    // vcolit: of lit, bit n: lit channel n's material the vertex's colour n / 2 (GX_SRC_VTX: that colour sent, not in
    // colors_register), its light's sum (the ambient register and its lights, clamped) times the vertex's component,
    // as (m (i + (i >> 7))) >> 8 (GX.pdf Eq. 6-3); else the register's (white)
    uint8_t lit_vertex;
} WlGxDirectLayout;

// projected coordinates a layout may have
enum { WL_GX_DIRECT_PROJECTED = 3 };

// an indexed attribute (WlGxDirectLayout.indexed's bit, wl_gx_direct_array's attribute): the
// position, colour c (WL_GX_DIRECT_ARRAY_COLOR0 + c), texture coordinate n (..._TEXCOORD0 + n), the
// normal of a lit layout (three big-endian floats), or what GX takes as the normal of a layout with
// projected coordinates (the normal, or the normal, binormal and tangent: three or nine floats at one
// index, a lit layout's normal first)
enum {
    WL_GX_DIRECT_ARRAY_POSITION = 0,
    WL_GX_DIRECT_ARRAY_COLOR0 = 1,
    WL_GX_DIRECT_ARRAY_TEXCOORD0 = 3,
    WL_GX_DIRECT_ARRAY_NORMAL = 11
};

// The lit channels' light (WlGxDirectLayout.lit): channel n's value is
// clamp(ambient + dot(unit(normal_matrix * normal), direction[n]) * color[n], 0, 1) for each component it
// (the transformed normal made of unit length before the lighting, as GX's transform unit does: RVL SDK
// GX.pdf 5.1 p34, 6.3 p44; a scale in normal_matrix changes nothing)
// has (a colour channel r, g, b, an alpha channel a; ambient that of COLOR0A0 or COLOR1A1), the dot
// product signed (GX_DF_SIGNED) and the direction of unit length (a light at infinity). A channel
// may add more lights to its own, each a term of the same sum (extra[n]'s bit k: light 4 + k,
// extra_direction[k] and extra_color[k]), and take each dot product's maximum with 0 rather than
// the signed one (bit n of clamped: GX_DF_CLAMP), as a model lit by several lights is.
typedef struct WlGxDirectLighting {
    float normal_matrix[3][3];
    float direction[4][3];
    uint8_t color[4][4];
    uint8_t ambient[2][4];
    float extra_direction[4][3];
    uint8_t extra_color[4][4];
    uint8_t extra[4];
    // vcolit: bit k (0..3, not n): channel n adds light k too (direction[k], color[k]: another channel's own light, or
    // one no lit channel owns), so that a channel takes up to eight lights (GXSetChanCtrl's light mask); 0: none
    uint8_t shared[4];
    uint8_t clamped;
    // skinrest: bit n of point (n 0..3 a channel's own light, 4 + k extra light k) a point light rather than one at
    // infinity: at position[n] in the space the position matrix makes (the vertex's, GX's eye space), its direction
    // unit(position[n] - P) and its term times 1 / (k0 + k1 d + k2 d^2) (attenuation[n]: k0, k1, k2; d = |position[n]
    // - P|), the GX's distance attenuation (GXInitLightAttn's k's, GX_AF_SPOT with the angle's a0 1: GX.pdf 6.3; the
    // other lights of such a channel attenuated by 1). direction[n] / extra_direction[k] unread for it. 0: none.
    uint8_t point;
    float position[8][3];
    float attenuation[8][3];
} WlGxDirectLighting;
// The light of the lit channels, for the draws that follow (set after the layout).
void wl_gx_direct_lighting(const WlGxDirectLighting *lighting);
// (xi zone Z3, 2026-11-24) The same light but for its normal matrix (every field after normal_matrix what GX holds from
// the last wl_gx_direct_lighting): only the normal matrix loaded (an XF load of 9 words; the lights, the channels'
// ambients and materials left as GX holds them), and the copy kept as wl_gx_direct_lighting would keep it. false: GX
// holds another light (or none known), nothing sent; the caller loads it whole.
bool wl_gx_direct_lighting_normal(const WlGxDirectLighting *lighting);
// (xi zonegx 3) The same for a caller that knows every field after the normal matrix is what GX holds (it sent that light last,
// nothing having written GX's lights since: gx_shadow.h's epoch unmoved): the normal matrix m loaded where it differs, the rest's
// compare left out. false: no light known, or its normal matrix lost (wl_gx_direct_matrices_forget): the caller sends it whole.
bool wl_gx_direct_lighting_normal_rows(const float m[3][3]);
// The colour (0xRRGGBBAA) of colour c of a layout that takes it from the register
// (WlGxDirectLayout.colors_register), for the draws that follow (set after the layout and the lighting).
void wl_gx_direct_material(unsigned c, uint32_t rgba);

// what a texture coordinate is generated from (wl_gx_direct_texgen)
typedef enum {
    WL_GX_DIRECT_TG_TEXCOORD = 0, // the vertex's own coordinate n, as (s, t, 1, 1)
    WL_GX_DIRECT_TG_POSITION,     // its position as sent (before the position matrix), (x, y, z, 1)
    // the numbers the vertex sends for coordinate k (WL_GX_DIRECT_TG_INPUT0 + k, one the layout sends), as
    // (s, t, 1, 1): a generated coordinate (WlGxDirectLayout.texcoords_generated) made from another one's
    // input, several coordinates from one pair of numbers sent
    WL_GX_DIRECT_TG_INPUT0
} WlGxDirectTexSource;

// Starts direct drawing: wl_gx's shadow and this layer's are marked unknown, the position matrix 0
// is the identity, no indirect stages, and the next draw is flushed first.
void wl_gx_direct_begin(void);
// The vertices' layout (vertex format 7), the texture coordinate generators and colour channels.
void wl_gx_direct_layout(const WlGxDirectLayout *layout);
// Primitives of `count` vertices (at most 65535) in the layout set: all at once, or each vertex
// written into the FIFO as it is made (begin, `count` vertices, end).
void wl_gx_direct_draw(WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count);
void wl_gx_direct_primitive_begin(WlGxDirectPrim prim, uint32_t count);
void wl_gx_direct_vertex(const WlGxDirectVertex *vertex);
// The same vertex as the FIFO takes it in the layout set: `count` words, a matrix_index layout's index (one word,
// sent as its low byte), the position's three floats,
// a lit layout's normal (three floats), the projected coordinates' (s, t, q) in order (three words for one, nine for two or three, the
// unused zero), each colour as 0xRRGGBBAA, each texture coordinate's one or two floats (a float as its
// bits), in that order. On the Wii the words go into the FIFO as they are, without the layout's tests.
void wl_gx_direct_vertex_words(const uint32_t *words, uint32_t count);
// `n` such vertices, `count` words each, one call (a renderer's batch: no call a vertex)
void wl_gx_direct_vertices_words(const uint32_t *const *vertices, uint32_t n, uint32_t count);
// The same `n` vertices by reference (drawoh2: no list of pointers made first): vertex v's words at
// words + (refs[v] - base) * count, the same stream as wl_gx_direct_vertices_words given those pointers
void wl_gx_direct_vertices_refs(const uint32_t *words, const uint32_t *refs, uint32_t base, uint32_t n,
                                uint32_t count);
void wl_gx_direct_primitive_end(void);
// An indexed attribute's array (WL_GX_DIRECT_ARRAY_*), for the vertices that follow: element i at
// data + i * stride, in memory the GPU reads (32-byte aligned, written back from the cache). Its
// elements as the FIFO would take the attribute: the position three big-endian floats, a colour
// its bytes r, g, b, a, a texture coordinate its one or two big-endian floats. Set it after the
// layout.
void wl_gx_direct_array(unsigned attribute, const void *data, uint32_t stride);
// The same for an array whose elements are words as wl_gx_direct_vertex_words takes them, each a
// uint32_t in the processor's own order (a renderer's vertices made once and sent again by index:
// the attribute's words at data + i * stride). On the Wii these are the bytes wl_gx_direct_array
// describes; the host reads them as the processor wrote them.
void wl_gx_direct_array_words(unsigned attribute, const void *data, uint32_t stride);
// A vertex of the layout set with indexed attributes: `index` (into every array) for each of them,
// `count` words for the others, as wl_gx_direct_vertex_words takes them (the attributes the layout
// sends, in its order, the indexed ones left out).
void wl_gx_direct_vertex_index(uint16_t index, const uint32_t *words, uint32_t count);
// `n` such vertices, one call: vertex v's index indices[v] - base (indices NULL: v), the same `count`
// words for each
void wl_gx_direct_vertices_index(const uint32_t *indices, uint32_t base, uint32_t n, const uint32_t *words,
                                 uint32_t count);
// dynlit: `n` vertices of the layout set (not a matrix_index one), vertex v (its index i = indices[v] - base, indices
// NULL: v) sent as wl_gx_direct_vertices_index sends it, i for each indexed attribute, but its words its own: the
// layout's direct words in its order, taken from from[0], then from[1]..., source k's `count` words at
// from[k].words + i * from[k].stride (in words). Sources short of the layout's words: zeros for the rest (the vertex's
// size kept). A display list being recorded fails (a list takes the same words at every vertex) unless the layout has no
// indexed attribute (xi gxzone: then each vertex's words are recorded inline, the list a model's vertices). With no indexed
// attribute in the layout: the vertices wl_gx_direct_vertices_words sends given each vertex's words so gathered (an
// array draw sent as direct vertices, no array read: the console's GX-lit draws, gx_rules.h WL_GXR_LIT_NRM_ROWS).
typedef struct WlGxDirectGather {
    const uint32_t *words;
    uint32_t stride, count;
} WlGxDirectGather;
#define WL_GX_DIRECT_GATHER_MAX 8u    // sources at most
#define WL_GX_DIRECT_GATHER_WORDS 32u // a vertex's gathered words at most (more: zeros)
void wl_gx_direct_vertices_gather(const uint32_t *indices, uint32_t base, uint32_t n, const WlGxDirectGather *from,
                                  uint32_t from_count);
// `n` vertices of a layout whose position alone is indexed: vertex v's position index
// indices[first + v] - base (indices NULL: first + v), then `count` words of its own from
// vertices[v] + skip, as wl_gx_direct_vertices_words takes them (the position's words left out).
void wl_gx_direct_vertices_position_index(const uint32_t *indices, uint32_t base, uint32_t first, uint32_t n,
                                          const uint32_t *const *vertices, uint32_t skip, uint32_t count);
// skinarrays: `n` vertices of a matrix_index layout with indexed attributes: vertex v's index i (indices[v] - base,
// indices NULL: v) into every array, its matrix's index byte matrix[i] sent first (3 k for matrix k; a layout with
// texcoords_normal_sphere two bytes, matrix[2 i] and its texture matrix's matrix[2 i + 1]), then as
// wl_gx_direct_vertices_index: an index for each indexed attribute, the same `count` words for the others. The same
// vertices as wl_gx_direct_vertices_words given each vertex's words with its byte(s) in the first.
void wl_gx_direct_vertices_matrix_index(const uint8_t *matrix, const uint32_t *indices, uint32_t base, uint32_t n,
                                        const uint32_t *words, uint32_t count);
// Memory an array was read from has changed: GX's vertex cache emptied.
void wl_gx_direct_arrays_changed(void);
// A raster state change (an EFB copy, a token, a draw-done): the next draw is flushed first.
void wl_gx_direct_flush_after(void);
// Whether the flush is sent (on by default).
void wl_gx_direct_set_xf_flush(bool on);
// Whether it is also sent after any raster state, not only after a raster state change that waits (off by
// default; on: the switch "gxxfsafe", WL_XB_GX_XF_SAFE on the host)
void wl_gx_direct_set_xf_flush_safe(bool on);
// The FIFO read back (the switch "fifoverify"): one indexed primitive in `every` (0: off), at its end, waited for
// through a token and its bytes read back from the FIFO's ring uncached, compared with what its writer meant
// (gx_fifo_verify.h); the first differences and a count logged ("FIFOVERIFY"). The Wii's; the host takes and
// ignores it (its FIFO is a model: host/gx_fifo_check_host.h).
void wl_gx_direct_fifo_verify(uint32_t every);
// GX waited for after every primitive (`on`: the diagnostic switch "gxdrawsync", off by default): at
// wl_gx_direct_primitive_end (and so wl_gx_direct_draw's end) a draw-sync token sent behind the primitive and
// waited for, the processor doing nothing else (no wait work, the caller's lock kept: gx_wii.c's
// wl_gx_wii_draw_sync). The token is stored when it reaches the bottom of the pipeline, "the geometry has been
// rendered completely" (RVL SDK GX.pdf 13.6.2 p145); a token, not GXDrawDone (13.6.1: it may hang, and card
// 39's waited for ever on a hang the hang watcher never saw), with wl_gx_sync's timeout. So GX never draws
// while the processor writes memory: the live run as serial as a replay. Off: one branch a primitive. The host
// counts the waits and sends its model's token (wl_gx_sync; its GPU draws as it is told). The counts:
// WlGxDirectStats.draw_syncs, draw_sync_timeouts.
void wl_gx_direct_draw_sync(bool on);
// dynarms (xbox/d3d8's wl_d3d8_set_dyn_arms, diagnostics; nothing calls them by default):
// - wl_gx_direct_sync_now: GX waited for now, as wl_gx_direct_draw_sync waits after a primitive (a draw-sync token
//   sent and waited for, counted in WlGxDirectStats.draw_syncs; the token asks for the next draw's flush, as every
//   token does). Between primitives only: nothing inside a primitive or a list's recording. The host: wl_gx_sync.
// - wl_gx_direct_forget_lighting: the lighting's and the materials' shadows forgotten, and the layout's with `layout`
//   true: the next wl_gx_direct_lighting, wl_gx_direct_material and wl_gx_direct_layout load GX's registers again as
//   though they had changed (the layout's coordinate matrices with it: set them after the layout, as ever).
// - wl_gx_direct_load_counts: the layouts and the lightings loaded into GX since the start (calls that found GX
//   holding them already not counted), either pointer NULL when not wanted.
void wl_gx_direct_sync_now(void);
void wl_gx_direct_forget_lighting(bool layout);
// (xi crowdtex) The transform unit's matrices' shadows forgotten: the position matrix, the matrix palette's and their
// normal matrices, approxskin's sphere rows; the next load of each sent as though it had changed. (The coordinates'
// generators and sphere frames go with the layout: wl_gx_direct_forget_lighting(true).)
void wl_gx_direct_forget_matrices(void);
void wl_gx_direct_load_counts(uint32_t *layouts, uint32_t *lightings);
// (xi palskin, W5-5 step 3; docs/wii/palette-skin-design.md 5.5) The matrix palette loaded by a display list's own
// commands: the arrays GX's indexed matrix loads read (CP arrays 12 and 13: LOAD_INDX_A, opcode 0x20, reads position
// matrices from `pos` at index * pos_stride; LOAD_INDX_B, 0x28, normal matrices from `nrm`), each element the floats a
// load of its size takes (12 for a position matrix, 9 for a normal matrix, rows), as the processor wrote them
// (array_words' convention: the console reads big-endian floats, the host the processor's own); then GX's vertex cache
// emptied (the memory behind repeats every second frame). 32-byte aligned memory GX reads, written back first. Strides
// below 256. Called between primitives, before the list whose loads read them.
void wl_gx_direct_matrix_arrays(const void *pos, uint32_t pos_stride, const void *nrm, uint32_t nrm_stride);
// (xi palskin) After a list that loaded position and normal matrices by index: every belief this layer keeps about the
// transform unit's matrices dropped (wl_gx_direct_forget_matrices' position matrix, the palette's matrices and their
// normal matrices, approxskin's sphere rows) and also the lighting's normal matrix (GX_PNMTX0's), which such a load may
// overwrite: the next wl_gx_direct_lighting loads that matrix again even when the rest of the light is what GX holds
// (the lights themselves are not sent again). The lights, channels, materials and texture matrices are kept.
void wl_gx_direct_matrices_forget(void);
// (xi P3 step 3) whether GX's current matrix is a matrix_index layout's draw's (its vertices' bytes overwrote it: wl_gx_direct_layout
// sets GX_PNMTX0 current again at the next layout sent without the index), and that belief set: a palette record's run draws its list
// under a layout set by the packet runtime's host side alone (wl_gx_direct_pkt_layout), so the runtime keeps it: lost after a palette
// run, found again after a record's list that writes the matrix indices (CP 0x30, XF 0x1018). The host's player keeps the belief as
// its layout setter would (it models no current matrix)
bool wl_gx_direct_current_lost_get(void);
void wl_gx_direct_current_lost_set(bool lost);

// ---- (xi W5-1, 2026-11-25; docs/wii/zone-raw-design.md) a zone draw's state as a raw display list (gx_raw.h) ----------
// A draw's FIFO bytes read back (the console's ring, behind the PI's write pointer), filtered to the commands a later draw
// of the same record repeats, kept as a list; called before the draw's vertex list. A list writes GX's registers behind this
// layer's shadows: wl_gx_direct_raw_state forgets them (the layout's host side it sets). Refused on the host (no FIFO).
typedef struct WlGxDirectRaw {
    void *data;     // the list (32-byte aligned, written back from the data cache)
    uint32_t bytes; // a multiple of 32
    uint32_t pe;    // the pipe control (BP 0x43) it holds, 0xFFFFFFFF none
} WlGxDirectRaw;
// Whether the FIFO's ring can be read (the console, its ring in MEM1)
bool wl_gx_direct_raw_available(void);
// Every shadow of GX's registers forgotten (before a capture draw: every setter of its begin then writes), no GX command
void wl_gx_direct_raw_forget_all(void);
// GX_Flush and the PI's write pointer once the flush's burst is in the ring (the ring's physical address, 32-byte aligned),
// 0 when it cannot be had (not available, or the burst not seen in time)
uint32_t wl_gx_direct_raw_mark(void);
// The span [from, to) of the ring read and filtered (WL_GX_RAW_* in gx_raw.h; 0 made): `tfp` the draw gives the texture
// factor (TEV REG2), *missing the register an "incomplete" lacked (gx_raw.h), *span the bytes read
unsigned wl_gx_direct_raw_compile(uint32_t from, uint32_t to, bool tfp, WlGxDirectRaw *out, uint32_t *missing, uint32_t *span);
// A list given back (the caller waits for GX to be past the frames that called it)
void wl_gx_direct_raw_free(WlGxDirectRaw *raw);
// The layout the list was made under and a list called as a draw's state: the layout's host side set (no GX command), the
// list called, the shadows it wrote behind forgotten. false: nothing done (a layout this does not take, a flush owed, a
// bisection, a recording: the caller replays the record's setters)
bool wl_gx_direct_raw_state(const WlGxDirectRaw *raw, const WlGxDirectLayout *layout);
// Whether a layout is one wl_gx_direct_raw_state takes
bool wl_gx_direct_raw_layout_ok(const WlGxDirectLayout *layout);
// (xi P3, the characters on the packet runtime) a character group's span: an indexed draw's (its arrays the run's): the span filtered
// with the arrays' bases and the vertex cache's invalidates left out (gx_raw.h's wl_gx_raw_filter_indexed), and the layouts such a
// record takes (indexed arrays, no projected, sphere or normal-sphere coordinates; the matrix palette's index (xi P3 step 3: a palette
// draw's, W5-5's group, its matrix arrays' bases left out with the others), no sphere map's second matrix byte)
unsigned wl_gx_direct_raw_compile_indexed(uint32_t from, uint32_t to, bool tfp, WlGxDirectRaw *out, uint32_t *missing, uint32_t *span);
bool wl_gx_direct_raw_layout_ok_indexed(const WlGxDirectLayout *layout);
// (xi P3) the coordinates' arrays set since the layout written to their slots' registers now, not at the next primitive (a dry
// check's draw, which reads GX's registers with no primitive sent)
void wl_gx_direct_arrays_send(void);
// After wl_gx_direct_raw_state, a TEV colour register given a draw's value (wl_tev_preload_one's, the record's texture
// factor in REG2) with tevregsync's sync written as the list's own pipe control (raw->pe), not libogc's copy of another
// draw's: true when the list's was written. The host: wl_tev_preload_one
bool wl_gx_direct_raw_preload(const WlGxDirectRaw *raw, unsigned reg, uint32_t rgba);
// The raw run's own loads done, before the draw's vertex list: libogc's lazy bits that would rewrite a register the list
// wrote from a copy of another draw's dropped (the channels' kept: the run's own loads set them), counted; the bits dropped
// (0: none). Nothing on the host
uint32_t wl_gx_direct_raw_close(void);
// (c217) The raw hit's draw ended (wl_d3d8_external_end's, after a run that called a list): the check its close armed for
// the vertex list's call (libogc's lazy bits raised after the close, dropped and counted) owed no more. Nothing on the host
void wl_gx_direct_raw_end(void);
// the lists' counters (lazy: wl_gx_direct_raw_close's; pe_own: the preloads synced with the list's pipe control; late: the
// checks right before a raw hit's vertex list, of the bits raised after its close; layouts_again: the layouts the direct
// layer held sent whole again because a list had put libogc's copies of them behind, c217)
typedef struct WlGxDirectRawStats {
    uint64_t marks, marks_failed, compiled, calls, refused, forgets, span_bytes, list_bytes;
    uint64_t closes, lazy_dropped, pe_own;
    uint64_t late_checks, late_dropped, layouts_again;
    uint32_t span_max;
    uint32_t lazy_bits;  // every lazy bit dropped (libogc's dirty word's)
    uint32_t lazy_known; // 1: libogc's dirty word found (0: the closes drop nothing)
    uint32_t late_bits;  // every lazy bit the checks before the vertex list dropped
} WlGxDirectRawStats;
void wl_gx_direct_raw_stats(WlGxDirectRawStats *out);
// The register file the GX recorder (gx_record.h, armed at boot) holds once every command sent so far is read: NULL when
// not armed or lost. The dry check's.
const struct WlGxRegs *wl_gx_direct_raw_regs(void);
// ---- (xi packet runtime, slice 2; docs/wii/packet-runtime-design.md 3.6) a segment of runtime draws -------------------
// A segment is a run of zone draws whose state is the records' program and map lists (gx_pkt.h's wl_pkt_call) and their own
// loads through this layer's shadowed setters (the position and normal matrices, the projection, the lights, the fog, the
// texture factor), with nothing else drawn or set between them. The lists write the registers of the TEV, the maps, the raster
// and the layout behind this layer's shadows; no setter of those is called inside a segment, and the shadows are forgotten
// once, at its exit (as a raw list's call forgets them at each call: wl_gx_direct_raw_state). The per-draw setters' shadows stay
// true inside it (no list writes their registers).
// Whether a segment may start now: no recording, no primitive open, no texture flush, sync or arrays owed, no transform-unit
// flush owed (what wl_gx_direct_raw_state refuses)
bool wl_gx_direct_pkt_ok(void);
// A record's layout before its lists: its host side (what wl_gx_direct_raw_state sets: the order, the descriptor, the
// coordinates' inputs, the counts, the channels' control), no GX command of the layout's registers (the program list holds them).
// The host, which has no lists: the layout set through its setter
void wl_gx_direct_pkt_layout(const WlGxDirectLayout *layout);
// The segment's exit: the shadows the lists wrote behind forgotten (the TEV's applied orders first, then the maps and the rest:
// wl_gx_wii_raw_call's order), the layout sent whole by the next wl_gx_direct_layout (c217), the epoch moved; counted
void wl_gx_direct_pkt_exit(void);
uint64_t wl_gx_direct_pkt_exits(void);

// The TLUT slots packed 512 bytes apart from 0xF8000 as before card 20 (`packed`: the switch tlut512, nv2a_gx.c's
// SWITCH2_TLUT512; a load then overwrites the next 15 slots on the console), not 8K apart and 8K aligned
// (gx_shadow.h's wl_gx_shadow_tlut_tmem). Apart from wl_gx_bisect_set, which leaves it as it is.
void wl_gx_direct_tlut512(bool packed);

// Work left out of what GX gets, to find on a console what hangs its GPU by halving (each a switch
// of the title's folder; all off by default, and off they cost a branch). The host takes and
// ignores them.
typedef struct {
    bool no_textures;  // every map's texture one fixed 4x4 RGBA8 texture in MEM1 (no TLUT loads)
    bool no_tlut;      // C4 and C8 textures that fixed texture (no TLUT loads); the others as they are
    bool tlut_mem1;    // each TLUT copied into MEM1 before it is loaded (the entries are in MEM2)
    uint32_t max_draws; // only the first max_draws primitives of a frame reach GX (0: all)
    bool no_quads;     // no quad of the targets (the back buffer's restore, the clears, the squeeze)
    bool no_z_restore; // the back buffer's restore puts back the colour only (no Z texture)
    bool no_copies;    // no texture copy out of the EFB (the display's copy stays)
    // the texture coordinates in the vertex descriptor's slots of their own names, gaps and all
    // (TEX0, TEX2, TEX3), as before they were sent in its first slots: the hang of such draws back
    bool texcoord_gaps;
    // the depth on a console (a10's light beams and characters through walls, the Wii only):
    bool late_z;    // the depth test always after texturing (GX_SetZCompLoc(GX_FALSE): no early Z)
    bool vtx_inval; // GX's vertex cache invalidated before every primitive (stale indexed vertices)
    // the old ways, for an A/B on the console (the same bytes reach GX either way):
    bool pipe32;      // a vertex's words put in the FIFO a word a store (not two a move: lfd, stfd)
    bool copy_filter; // the copy filter written around each texture copy out of the EFB (not only when it changes)
    bool restore_whole; // the back buffer's restore puts back all it parked (not only what targets drew over)
    bool tlut_always;   // a colour-indexed texture's TLUT loaded at each bind (not only when its slot holds other bytes)
    bool regions_libogc; // libogc's texture cache regions (32K + 32K a map; not 128K + 128K for maps 0-2)
    // the texture cache regions as before (maps 0-2 128K + 128K, maps 3-7 on each other's halves), not apart
    // (gx_shadow.h's wl_gx_shadow_tmem)
    bool tmem_shared;
    // layout B of the texture cache regions: every map's halves in opposite banks and of one size, colour-indexed
    // textures in the even bank, as libogc's (map 0 128K + 128K, maps 1-7 32K + 32K), not maps 0-2 128K + 32K and
    // maps 5-7 in the odd bank alone (gx_shadow.h's WL_GX_TMEM_B; tmem_shared first)
    bool tmem_b;
    // the texture cache regions as fix/gx-hang laid them out (gx_shadow.h's WL_GX_TMEM_APART: maps 0-2 128K even
    // halves under 32K odd ones, maps 5-7 in the odd bank alone, colour-indexed textures of maps 5-7 in the
    // TLUTs' bank), not layout C (WL_GX_TMEM_C: every half 32K, opposite banks, room for mip levels); the
    // two switches above first
    bool tmem_apart;
    bool tex_whole;      // a bind that changes anything is GX_LoadTexObj's whole load (not only its registers that differ)
    bool arrays_always;  // GX_SetArray at each call (not only when its base or stride differs)
    bool pillarbox;      // a 16:9 pillarbox narrowed by a copy of the finished picture (wl_gx_draw_narrow refused)
    // a picture drawn narrow in the framebuffer's middle columns, as shown, and copied to the screen whole (not in
    // its last columns, the display copy taking those alone into the screen's middle: wl_gx_draw_narrow)
    bool narrow_mid;
    // a fence's token sent at once (not put off to where Dolphin cuts its batch anyway: gx_shadow.h)
    bool fence_eager;
    // each texture on the map its stage names (not GX's eight maps kept as a cache of textures: gx_shadow.h)
    bool maps_fixed;
    // the GPU hang report reads the GP's other registers and tries the SDK's recovery steps (gx_hang_wii.c); off,
    // it logs the FIFO's registers, the bytes and their decode alone (card 23's console froze before its first line)
    bool hang_try;
    // the GP's state after init as libogc's GX_Init leaves it (the switch gxinitold), not completed to the SDK's
    // GXInit state (its man page's "GXInit State Settings"): every map given the SDK's 4x4 white texture, every
    // array a valid base, every vertex format the default list (gx_wii.c's sdk_init_state)
    bool init_libogc;
    // no vertex cache and texture cache invalidate at each frame's start (the switch gxframeinvold), as before:
    // the GX guide's E.3.2 asks for both once a frame (wl_gx_begin_frame)
    bool frame_inv_old;
    // the frame buffer as before the SDK audit (wave 9, wl/platform/README.md "Video", its table "The frame buffer's rules"), each alone:
    bool quad_dither_old; // the targets' quads (restore, clear, squeeze) drawn with GX's dither on: an RGBA6 restore not exact
    bool quad_far_old;    // the targets' quads at clip z depth - 1: a clear at depth 1 on GX's far clip plane, which a console discards
    bool copy_clear_old;  // a clearing copy's update enables set through wl_gx's shadow (skipped when it believes them on)
    bool efb_format_old;  // a pixel format changed after wl_gx_init leaves the EFB's old bytes (not cleared at the next frame)
    bool copy_ia_old;     // wl_gx_copy_efb_texture's IA4/IA8 copies GX's luminance formats (16..235), not R and alpha
    // the texture state flush around a draw's map loads (card 34: draws right after a map's load sampled its old
    // texture; wii/gx_direct_wii.c's tex_flush): tex_flush_old none, as before (the switch texflushold);
    // tex_flush_imask the imask write the SDK's __GXFlushTextureState makes before each primitive after loads, not
    // GXTexModeSync (texflushimask); copy_tex_sync a GXTexModeSync after each run of EFB texture copies too
    // (copytexsync)
    bool tex_flush_old, tex_flush_imask, copy_tex_sync;
    // refs (wave fps12): wl_gx_direct_vertices_refs's vertices a vertex an iteration through the pipe as read once
    // (gx_pipe_words.h's wl_gx_pipe_refs*), not two an iteration with the pipe's address made in the loop's body
    // (wl_gx_pipe_refs2*: the same bytes; the switch d3d8refsold)
    bool refs_old;
} WlGxBisect;
void wl_gx_bisect_set(const WlGxBisect *bisect);
// The switches set (all off before wl_gx_bisect_set).
const WlGxBisect *wl_gx_bisect(void);

// The transform unit's position matrix for the draws that follow (row-major 3x4: (x', y', z') =
// m (x, y, z, 1), before the projection), NULL the identity (as wl_gx_direct_begin leaves it).
void wl_gx_direct_position_matrix(const float m[3][4]);
// The matrix palette's (a matrix_index layout's) position matrices 0..count-1 (at most WL_GX_DIRECT_MATRICES), as
// above: matrix 0 is the position matrix (wl_gx_direct_position_matrix's), matrix k GX_PNMTX0 + 3 k, which a vertex
// sending 3 k is transformed by. Each loaded where it differs from what GX holds.
enum { WL_GX_DIRECT_MATRICES = 10 };
void wl_gx_direct_position_matrices(const float (*m)[3][4], unsigned count);
// The matrix palette's normal matrices 0..count-1 (row-major 3x3: n' = m n), each loaded where it differs from what GX
// holds: a lit matrix_index layout's vertex sending 3 k lit through matrix k's (GX_PNMTX0 + 3 k: GXLoadNrmMtxImm), the
// transformed normal made of unit length before the lighting as any lit normal is. Matrix 0's is the lighting's
// (WlGxDirectLighting.normal_matrix): m[0] loaded where it differs from it, and the lighting's from then on (a draw
// sent in pieces, each with its own matrix 0). Set it after wl_gx_direct_lighting.
void wl_gx_direct_normal_matrices(const float (*m)[3][3], unsigned count);
// approxskin: the texture matrices 0..count-1 (row-major 3x4) of a layout's texcoords_normal_sphere, each loaded where
// it differs from what GX holds, at rows no other matrix of the draw uses: GX_TEXMTX4..8, then the palette's position
// matrices from GX_PNMTX9 down to GX_PNMTX0 + 3 palette (the draw's matrix palette using 0..palette-1). rows[k] is
// matrix k's row, the byte its vertices send. false (nothing loaded): more than WL_GX_DIRECT_SPHERE_ROWS - palette.
// A position matrix whose rows it took is loaded again by the next wl_gx_direct_position_matrices that asks for it.
enum { WL_GX_DIRECT_SPHERE_ROWS = 15 };
bool wl_gx_direct_sphere_matrices(const float (*m)[3][4], unsigned count, unsigned palette, uint8_t *rows);
// Texture coordinate n (0..7) made by the transform unit: (s, t) = m (the source's four numbers), m
// row-major 2x4; NULL: the identity from the vertex's coordinate n (as the layout makes it). Set it
// after the layout, which puts every coordinate back to the identity when it changes.
void wl_gx_direct_texgen(unsigned n, WlGxDirectTexSource source, const float m[2][4]);
// spheremap: sphere-map coordinate n (one of the layout's texcoords_sphere) made from its direction d through m
// (row-major 3x4) in place of the pole's d + (0, 0, 1): (s, t) = normalize(m (d, 1)).xy / 2 + 1/2 (its normalize
// and second matrix as before; GX_TEXMTX0 + 3 n holds m, as wl_gx_direct_texgen's would). A sphere map made in a
// frame of its own (a camera's) read at a normal: m that frame's rotation, its y row negated. NULL: the pole again.
// Set it after the layout, which puts the pole back when it changes.
void wl_gx_direct_sphere_frame(unsigned n, const float m[3][4]);
// The projection, a 4x4 row-major matrix (libogc's Mtx44), orthographic or perspective.
void wl_gx_direct_projection(const float m[4][4], bool orthographic);
// The viewport (depth 0..1) and scissor, in EFB pixels.
void wl_gx_direct_viewport(float x, float y, float w, float h);
void wl_gx_direct_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void wl_gx_direct_blend(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination);
void wl_gx_direct_zmode(bool test, WlGxCompare func, bool write);
// the depth test before texturing (true) or after it, so that an alpha test's discarded pixels
// write no depth (false)
void wl_gx_direct_zcompare_early(bool early);
// one compare of the TEV's alpha with a reference (always: no test)
void wl_gx_direct_alpha_compare(WlGxCompare func, uint8_t ref);
void wl_gx_direct_color_update(bool color, bool alpha);
void wl_gx_direct_cull(WlGxCull cull);

// ---- the pixel engine's other state (nv2a_gx sets none of it: the GX conformance cases, gxconf_tev.c, do) ----
// Logic ops in GX's numbering (GX_LO_*: man GXSetBlendMode; GX.pdf 11.3.3 Table 11-3), the op of
// WL_GX_BM_LOGIC. wl_gx_direct_blend sends GX_LO_CLEAR, as it always did.
typedef enum {
    WL_GX_LO_CLEAR = 0, WL_GX_LO_AND, WL_GX_LO_REVAND, WL_GX_LO_COPY, WL_GX_LO_INVAND, WL_GX_LO_NOOP, WL_GX_LO_XOR,
    WL_GX_LO_OR, WL_GX_LO_NOR, WL_GX_LO_EQUIV, WL_GX_LO_INV, WL_GX_LO_REVOR, WL_GX_LO_INVCOPY, WL_GX_LO_INVOR,
    WL_GX_LO_NAND, WL_GX_LO_SET
} WlGxLogicOp;
// How the alpha compare's two tests combine (GX_AOP_*: man GXSetAlphaCompare).
typedef enum { WL_GX_AOP_AND = 0, WL_GX_AOP_OR, WL_GX_AOP_XOR, WL_GX_AOP_XNOR } WlGxAlphaOp;
// Fog functions in GX's numbering (GX_FOG_*: man GXSetFog): bit 3 the orthographic form (the eye's distance
// linear in the depth), 2 linear, 4 exponential, 5 exponential squared, 6 and 7 their reverses.
typedef enum {
    WL_GX_FOG_NONE = 0,
    WL_GX_FOG_PERSP_LIN = 2, WL_GX_FOG_PERSP_EXP = 4, WL_GX_FOG_PERSP_EXP2, WL_GX_FOG_PERSP_REVEXP, WL_GX_FOG_PERSP_REVEXP2,
    WL_GX_FOG_ORTHO_LIN = 10, WL_GX_FOG_ORTHO_EXP = 12, WL_GX_FOG_ORTHO_EXP2, WL_GX_FOG_ORTHO_REVEXP,
    WL_GX_FOG_ORTHO_REVEXP2
} WlGxFogType;
typedef struct WlGxDirectFog {
    uint8_t type;      // WlGxFogType
    float start, end;  // startz, endz: the eye-space distances the function runs from and to
    float near, far;   // the projection's near and far planes
    uint32_t rgba;     // the fog's colour (its alpha unused)
    // horizontal range adjustment (man GXSetFogRangeAdj): GXInitFogAdjTable's table for a viewport `range_width`
    // wide drawn with `range_projection` (row-major, libogc's Mtx44), about the column `range_center`
    bool range_adjust;
    uint16_t range_center, range_width;
    float range_projection[4][4];
} WlGxDirectFog;
// GXSetBlendMode with its logic op.
void wl_gx_direct_blend_ex(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination, WlGxLogicOp op);
// GXSetAlphaCompare whole: (alpha comp0 ref0) op (alpha comp1 ref1). wl_gx_direct_alpha_compare(f, r) is
// (f, r, AND, ALWAYS, 0).
void wl_gx_direct_alpha_compare_ex(WlGxCompare comp0, uint8_t ref0, WlGxAlphaOp op, WlGxCompare comp1, uint8_t ref1);
// GXSetDither: an RGBA6 EFB's writes dithered (GX.pdf 11.4); on after GXInit. Sent at every call.
void wl_gx_direct_dither(bool on);
// GXSetDstAlpha: an RGBA6 EFB's alpha written as `alpha`, whatever the TEV's (which the alpha compare and the
// blend still read). Off after GXInit. Sent at every call.
void wl_gx_direct_dst_alpha(bool on, uint8_t alpha);
// GXSetFog (and GXSetFogRangeAdj); NULL: no fog, GXInit's. Sent at every call.
void wl_gx_direct_fog(const WlGxDirectFog *fog);
// A texture object (wl_gx_tex_init_ex) on texture map `map` (0..7), with a sampler (NULL: the
// object's) and, for C4/C8, its TLUT (loaded into the object's slot). An object the map already
// holds as it would be loaded is not loaded again (the TLUT is: its entries may have changed);
// wl/platform's own loads (its quads, wl_gx_tex_bind, the ramp) and wl_gx_invalidate_shadow make
// the maps they touch unknown. `map` is the map the TEV's stages name: GX's eight maps keep their last
// textures as a cache (gx_shadow.h; not with the switch gxmapsfixed), the texture going to the map that
// holds it already or to one no other stage's map is on, and the stages reading it there. After
// wl_gx_direct_begin the maps the draws read are bound again before them (their maps free until then).
void wl_gx_direct_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler, const WlGxTlut *tlut);
// GX's texture cache emptied: memory a texture was read from has changed.
void wl_gx_direct_texture_invalidate(void);
// The same, and GXTexModeSync before the next primitive whatever the texture flush's switches (the texture
// pipeline drained: man GXTexModeSync), counted (tex_invalidate_syncs): the run-time switch texinvalall's
// (xbox/gpu/nv2a_gx.c), every draw that samples a texture seeing the texels and TLUTs memory holds.
void wl_gx_direct_texture_invalidate_sync(void);
// Whether a colour-indexed texture's object is left as its map holds it after its TLUT's load (true: as before,
// the switch tlutreloadold). By default it is loaded again whole after the load (man GXLoadTlut, restriction
// 2: "If the TLUT portion of the CI texture is updated with the GXLoadTlut function, the texel data portion
// must be reloaded with the GXLoadTexObj"), counted (tlut_reloads).
void wl_gx_direct_tlut_reload_old(bool old);
// Whether a TLUT load reads the caller's table (true: as before, the switch tlutsrcold) instead of this layer's
// copy of the bytes the TLUT shadow compared (gx_direct_wii.c's tlut_pooled: the GP reads a load's entries when it
// comes to it, and the slot is then believed to hold them for as long as nothing loads over it). The host's GX
// reads the caller's table either way.
void wl_gx_direct_tlut_source_old(bool old);
// texbind: a bind's TLUT compared by its key where it has one (WlGxTlut.key: gx_shadow.h wl_gx_shadow_tlut_differs_key)
// and a texture object compared with its map's last a word at a time. true (the switch d3d8texbindold; also
// wl_gx_shadow_texbind_old): its bytes compared at every bind and the object by memcmp, as before. GX is sent the same
// either way.
void wl_gx_direct_texbind_old(bool old);

typedef struct WlGxDirectStats {
    uint32_t draws, vertices, flushes, layouts, textures;
    uint32_t textures_kept; // of the textures, the ones their map held already (the Wii's; not loaded)
    // GX calls the state setters and wl_tev_apply asked for, and of those the ones sent (the rest
    // GX held already: gx_shadow.h; counted alike on the host)
    uint32_t state_calls, state_sent;
    // TLUT (palette) loads the colour-indexed textures asked for, and of those the ones sent (the rest
    // found their slot holding the same bytes: gx_shadow.h; counted alike on the host)
    uint32_t tlut_calls, tlut_sent;
    // of the TLUTs sent, those whose texture's object was loaded again after them (the console's; the host counts
    // the loads the console would make: wl_gx_direct_tlut_reload_old), and the texture cache's invalidates with a
    // GXTexModeSync after them (wl_gx_direct_texture_invalidate_sync)
    uint32_t tlut_reloads, tex_invalidate_syncs;
    // the TLUT copies made for the loads to read (wl_gx_direct_tlut_source_old), and the loads that read the caller's
    // table instead (the switch tlutsrcold, or every copy held by a frame the GPU has not retired); the console's
    uint32_t tlut_copies, tlut_from_caller;
    // texture binds asked for, the ones that wrote something, of those the whole loads (GX_LoadTexObj),
    // and the BP writes they made (gx_shadow.h; counted alike on the host)
    uint32_t tex_binds, tex_changed, tex_loads, tex_writes;
    // GX_SetArray calls asked for and sent
    uint32_t array_calls, array_sent;
    // the FIFO's bytes by kind (WlGxFifoKind: a model, gx_shadow.h)
    uint64_t fifo[8];
    // Dolphin's batches, a model (gx_shadow.c): the primitives, the batches they made (a primitive after a
    // write that changed GX's state, the arrays' aside, starts one), and by kind the batches each kind of
    // write started, and started alone
    uint32_t primitives, batches;
    uint32_t batch_breaks[8], batch_alone[8];
    // tokens sent (gx_shadow.h), of them those after no other command, the batches a token started and
    // those it started alone, the texture cache's invalidations
    uint32_t tokens, tokens_idle, token_breaks, token_alone, tex_invalidates;
    // texture maps as a cache (gx_shadow.h): binds found in a map other than their stage's last, and TEV
    // orders sent only because a stage's texture moved to another map
    uint32_t tex_map_hits, tex_map_orders;
    // the waits for GX after a primitive (wl_gx_direct_draw_sync, the switch gxdrawsync) and those that timed out
    uint32_t draw_syncs, draw_sync_timeouts;
    // dlist: display lists recorded (wl_gx_direct_list_end's), recordings that failed, lists called and the bytes GX
    // read from them (the FIFO's bytes model counts a call's nine)
    uint32_t lists_made, lists_failed, list_calls;
    uint64_t list_bytes;
    // texbind: of the TLUTs asked for, those found in their slot by their key alone (gx_shadow.h
    // wl_gx_shadow_tlut_differs_key: no bytes compared)
    uint32_t tlut_keyed;
    // (xi palskin) the host's: indexed matrix loads a called list made (LOAD_INDX_A and _B); the console counts none
    uint32_t matrix_loads;
} WlGxDirectStats;
void wl_gx_direct_stats(WlGxDirectStats *out);

// ---- the flush for a renderer's own vertex formats ---------------------------------------------
// A renderer that sets GX's vertex descriptors and formats itself (indexed arrays, matrix indices,
// normals, any vertex format: a Direct3D device's) keeps the transform
// unit's flush through these. Each attribute format it sends directly is set through
// wl_gx_direct_vertex_format, which remembers its size; before a primitive,
// wl_gx_direct_flush_pending sends the flush if one is due (wl_gx_direct_flush_after, on unless
// wl_gx_direct_set_xf_flush turned it off): a strip of eight vertices of zeros in the primitive's
// own format, whose size is the vertex descriptor as GX_Begin will send it (GX_GetVtxDescv) and
// the sizes remembered. Where an attribute's size is not known, no flush is sent. The flushes count
// in wl_gx_direct_stats' and wl_gx_direct_flushes.

// GX's numbering of the vertex attributes, their inputs and formats (GX_VA_*, GX_NONE ..
// GX_INDEX16, GX_U8 .. GX_F32, GX_RGB565 .. GX_RGBA8, GX_POS_XY, GX_NRM_XYZ, GX_TEX_S)
enum {
    WL_GX_VA_PNMTXIDX = 0,
    WL_GX_VA_TEX7MTXIDX = 8,
    WL_GX_VA_POS = 9,
    WL_GX_VA_NRM = 10,
    WL_GX_VA_CLR0 = 11,
    WL_GX_VA_CLR1 = 12,
    WL_GX_VA_TEX0 = 13,
    WL_GX_VA_TEX7 = 20,
    WL_GX_VA_ATTRIBUTES = 26, // GX_VA_MAXATTR
    WL_GX_VA_END = 0xFF       // GX_VA_NULL: a descriptor list's end
};
enum { WL_GX_IN_NONE = 0, WL_GX_IN_DIRECT, WL_GX_IN_INDEX8, WL_GX_IN_INDEX16 };
enum { WL_GX_TYPE_U8 = 0, WL_GX_TYPE_S8, WL_GX_TYPE_U16, WL_GX_TYPE_S16, WL_GX_TYPE_F32 };
enum { WL_GX_COUNT_POS_XY = 0, WL_GX_COUNT_POS_XYZ, WL_GX_COUNT_NRM_XYZ = 0, WL_GX_COUNT_TEX_S = 0 };

// one entry of a vertex descriptor list (libogc's GXVtxDesc)
typedef struct WlGxVtxDesc {
    uint8_t attr, type;
} WlGxVtxDesc;

// The bytes an attribute sent directly takes in a vertex, by its format (GX_SetVtxAttrFmt's count
// and type); 0 for one not sized here (a normal other than XYZ, a type beyond the table).
uint8_t wl_gx_attribute_bytes(uint32_t attribute, uint32_t count, uint32_t type);
// The bytes of a vertex as GX_Begin sends it: the descriptor list (up to WL_GX_VA_END or `count`
// entries) and each directly sent attribute's bytes (`bytes`, by attribute); a matrix index is a
// byte, an index one or two. 0 when a direct attribute's size is not known.
uint32_t wl_gx_vertex_bytes(const WlGxVtxDesc *desc, unsigned count, const uint8_t bytes[WL_GX_VA_ATTRIBUTES]);
// Whether GX reads a vertex of this descriptor right: it misreads one whose attributes are its
// position and matrix indices alone (a vertex carrying a matrix index must send another attribute
// with it, a colour no channel reads where it needs none).
bool wl_gx_vertex_shape_ok(const WlGxVtxDesc *desc, unsigned count);

// GX_SetVtxAttrFmt, its size remembered for the flush (format 0..7)
void wl_gx_direct_vertex_format(uint8_t format, uint32_t attribute, uint32_t count, uint32_t type, uint32_t frac);
// The bytes of a vertex of `format` as the current descriptor sends it (0: a size not known).
uint32_t wl_gx_direct_vertex_bytes(uint8_t format);
// Whether GX reads the current descriptor's vertices right (wl_gx_vertex_shape_ok).
bool wl_gx_direct_vertex_shape_ok(void);
typedef enum {
    WL_GX_FLUSH_NOT_DUE = 0, // none due, or the flush turned off
    WL_GX_FLUSH_SENT,
    WL_GX_FLUSH_SIZE_UNKNOWN // due, but a direct attribute's size is not known: none sent
} WlGxFlushResult;
// The flush before a primitive of `format`, if one is due; none is due after it.
WlGxFlushResult wl_gx_direct_flush_pending(uint8_t format);
// GX_Begin (GX's primitive, GX_TRIANGLES ..), after the flush if one is due.
void wl_gx_direct_begin_format(uint8_t gx_primitive, uint8_t format, uint16_t count);
// the flushes sent, by wl_gx_direct_draw and wl_gx_direct_flush_pending
uint32_t wl_gx_direct_flushes(void);

// ---- the draw's state checked ------------------------------------------------------------------
// What the console's GPU cannot draw where Dolphin draws it, found in a draw's state: the colour
// channels and texture coordinates the transform unit makes for it (GX_SetNumChans,
// GX_SetNumTexGens), the texture maps loaded and the TEV program. A hung GPU on the Wii (its
// command processor stopped mid-primitive, Dolphin drawing the same frames) is looked for with it:
// the host's direct layer counts the draws with each finding (host/gx_direct_host.h), and the Wii's
// logs the first ones under [GXCHECK] when xiwl is built with WL_GX_CHECK (off: no cost).
enum {
    WL_GX_CHECK_NO_OUTPUT = 1u << 0, // neither a colour channel nor a texture coordinate
    WL_GX_CHECK_CHANNEL = 1u << 1,   // a stage's colour channel beyond the channels made
    WL_GX_CHECK_RAS_NULL = 1u << 2,  // a stage reads the rasterised colour with no channel ordered
    WL_GX_CHECK_TEXCOORD = 1u << 3,  // a stage's texture coordinate beyond the coordinates made
    WL_GX_CHECK_TEX_NULL = 1u << 4,  // a stage reads the texel with no texture map ordered
    WL_GX_CHECK_TEXMAP = 1u << 5,    // a stage's texture map holds no texture (maps_loaded)
    WL_GX_CHECK_STAGES = 1u << 6,    // no TEV stage, or more than GX has
    WL_GX_CHECKS = 7
};
// The findings (WL_GX_CHECK_*) for a draw with `chans` colour channels and `texgens` texture
// coordinates made, the texture maps holding a texture (bit n: map n) and the TEV program.
uint32_t wl_gx_check_draw(uint32_t chans, uint32_t texgens, uint32_t maps_loaded, const WlTevProgram *tev);
// A finding's short name (its bit's number), for logs.
const char *wl_gx_check_name(unsigned bit);
// The colour channels and texture coordinates the Wii's direct layer has GX make for a layout
// (wii/gx_direct_wii.c): its colours, one when it has neither colours nor coordinates (GX never
// makes neither), and coordinates up to the highest one it sends, makes or projects.
void wl_gx_direct_layout_outputs(const WlGxDirectLayout *layout, uint32_t *chans, uint32_t *texgens);

// ---- a layout's vertex as GX's command processor reads it --------------------------------------
// The vertex descriptor the Wii's direct layer gives GX for a layout (wii/gx_direct_wii.c sets it from
// this; the host's FIFO checker, host/gx_fifo_check_host.h, reads the vertices back with it). GX's slots
// are numbered as the arrays (WL_GX_DIRECT_ARRAY_*: the position 0, colour c 1 + c, coordinate slot k
// 3 + k, the normal 11); GX reads a vertex's slots in the order position, normal, colours, coordinates.
// The coordinates a vertex sends take the first coordinate slots in order (the transform unit is told
// how many there are, not which: XF 0x1008) unless `gaps` (the switch gxtexgap) leaves each in its
// own, and GX reads an indexed one from its SLOT's array (GX_SetArray of GX_VA_TEX0 + the slot): a
// layout of TEX0, TEX2 and TEX3 has coordinate 2 read through the array of GX_VA_TEX1.
typedef struct WlGxDirectDescriptor {
    // by slot: WL_GX_IN_NONE, WL_GX_IN_DIRECT or WL_GX_IN_INDEX16; its words, sent or in its array's
    // element (the position 3, the normal 3 or, with the binormal and tangent, 9, a colour 1 (RGBA8), a
    // coordinate 1 or 2)
    uint8_t input[12], words[12];
    // texture coordinate n's slot (its transform unit input: GX_TG_TEX0 + tex_slot[n]); an unsent one's n
    uint8_t tex_slot[8];
    // the vertex's stores in order: 0 an index, else that many words (the Wii's FIFO writer's items)
    uint8_t order[12], order_count;
    // a matrix_index layout's: its one byte first (GX_VA_PNMTXIDX, direct), before the slots
    bool matrix_index;
    // approxskin: and a second (texcoords_normal_sphere's GX_VA_TEXnMTXIDX)
    bool texmatrix_index;
} WlGxDirectDescriptor;
void wl_gx_direct_descriptor(const WlGxDirectLayout *layout, bool gaps, WlGxDirectDescriptor *out);
// The slot an attribute's array (wl_gx_direct_array) goes to under a descriptor: the attribute's own,
// a texture coordinate's tex_slot
unsigned wl_gx_direct_array_slot(const WlGxDirectDescriptor *desc, unsigned attribute);

// ---- dlist (wave fps11): display lists of a renderer's primitives ------------------------------
// A draw whose primitives' bytes are the same at every frame (its indices, its layout's stores and the words every
// vertex sends unchanged) recorded once into memory as GX's commands and called after: GX reads them by DMA through
// its own FIFO (RVL SDK GX.pdf 4.6 p27-31, Figure 4-10: "the GP has its own logic to handle GXCallDisplayList
// commands"), and the processor writes the call's nine bytes instead of every vertex's. They are recorded by the
// loops that write the FIFO (gx_pipe_words.h), into memory a byte at a time in GX's order: the bytes the vertices'
// calls would have sent. The list's rules (GX.pdf 4.6.1.2 p29-30, Appendix C p167-168; the RVL SDK's
// GXCallDisplayList and GXFastCallDisplayList pages): 32-byte aligned, a multiple of 32 bytes long, its end padded with
// GX_NOP (0x00, "all the data in the display list is interpreted"), flushed from the processor's data cache before
// GX calls it (DCStoreRange or DCFlushRange: wl_gpu_buffer_commit_nosync at its end, the sync paid at each call), no
// list called from a list, and primitives alone ("Geometry-only display lists can thus be used without worrying
// about side effects", 4.6.3): the vertex descriptor, formats and arrays are GX's at the call (C.2), set as for a
// primitive sent, and the lazy state libogc keeps is flushed by the call itself (GXCallDisplayList's, 4.6.3).
// GX may read a list until it is past the last frame that called it (wl_gx_frame_retired): its memory is neither
// written nor given back before.
typedef struct WlGxDirectList {
    const void *data;              // the list (32-byte aligned)
    uint32_t bytes;                // a multiple of 32 (0: none)
    uint32_t primitives, vertices; // its primitives and their vertices (counted as drawn at each call)
    uint64_t shape;                // the vertex's stores it was recorded in (wl_gx_direct_list_shape)
    // (xi gxzone, 2026-11-23) the caller's own mark, unread here: the D3D8 device's direct lists (draw.c) note in it
    // which items their vertices' words are, a shape packing runs of direct words by their total alone; 0 none
    uint32_t tag;
} WlGxDirectList;
// The stores of a vertex of the layout set, packed: a matrix_index layout's bytes (one, two with
// texcoords_normal_sphere), then each item (WlGxDirectDescriptor.order: a 16-bit index, or a run of words). A list
// is called only in the shape it was recorded in, where its bytes are the ones the vertices' calls would send.
// 0: none (no layout set, or one of more items than it packs)
uint64_t wl_gx_direct_list_shape(void);
// The bytes of a vertex of `shape` sent with `count` words (the vertices' calls': the matrix bytes, a 16-bit index
// for each indexed item, the words while they last)
uint32_t wl_gx_direct_list_vertex_bytes(uint64_t shape, uint32_t count);
// The bytes a list of `primitives` primitives of `vertices` vertices in all takes in `shape` with `count` words a
// vertex: what wl_gx_direct_list_begin's capacity must hold (a primitive's opcode and count, the padding)
uint32_t wl_gx_direct_list_room(uint64_t shape, uint32_t count, uint32_t primitives, uint32_t vertices);
// Recording: the primitives that follow (wl_gx_direct_primitive_begin, wl_gx_direct_vertices_index or
// wl_gx_direct_vertices_matrix_index, wl_gx_direct_primitive_end) are written into `memory` (32-byte aligned,
// `capacity` bytes, a multiple of 32, memory GX reads) instead of being sent; nothing else may be sent until
// wl_gx_direct_list_end. false (nothing recorded; the primitives are sent as before): a primitive or a recording
// open, no layout set, the memory not aligned, or a diagnostic that reads every primitive's own bytes on (the Wii's
// fifoverify and its GX rules, a bisection; the GX state ledger; the host's FIFO checker)
bool wl_gx_direct_list_begin(void *memory, uint32_t capacity);
// The recording's end: *out the list, padded and written back, true; false (out->bytes 0): it did not fit, held no
// primitive, or a vertex call a list does not take (the caller sends its primitives as before)
bool wl_gx_direct_list_end(WlGxDirectList *out);
// The list called: first the state a primitive is sent after (wl_gx_direct_primitive_begin's: a coordinate's array,
// the maps' loads, a token put off, the transform unit's flush strip), then the call (libogc's GX_CallDispList: its
// lazy state flushed, then GX_CMD_CALL_DL 0x40, the list's physical address and bytes). The host plays the list's
// primitives as GX reads them: each opcode and count, each vertex's stores by the vertex descriptor (an index read
// from its own slot's array, a direct attribute's words), GX_NOP skipped. false (nothing sent): the layout's shape is
// not the list's, a primitive or a recording open, or a diagnostic above on
bool wl_gx_direct_list_call(const WlGxDirectList *list);
// (xi zonegx 3) The same call for the zone's native way: its steps in its order, the layout's shape kept from the last call where
// no layout was set since (the shape's loop not walked a call), its parts on the hit clock (hitclock.h ZGXCSTATE, ZGXCGX)
bool wl_gx_direct_list_call_zgx(const WlGxDirectList *list);
