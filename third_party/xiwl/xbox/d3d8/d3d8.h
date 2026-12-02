// SPDX-License-Identifier: MIT
// xbox/d3d8: Direct3D 8 replaced, drawn on GX (the replacement's device).
//
// The REPLACEMENT path. A recompiled title's own Direct3D (the XDK's D3D8 library, linked into its XBE)
// does not run: its public functions are bound to native ones (guest.h), which call this device, which
// draws with GX through wl/platform. No push buffer is written or read and no NV2A is modelled. The
// TRANSLATION path, xbox/gpu, is the other way: the title's Direct3D runs as recompiled code and the NV2A
// push buffers it writes are translated into GX. The two never run together in one boot.
//
// The device is the same for every XDK version: it takes the replacement's state names (xdk_names.h) and
// the Xbox's values as they are (D3DCMP_* = 0x200.., D3DBLEND_*, D3DFORMAT words, D3DPT_* 1..10, D3DTS_*
// 0..9, the vertex shader's microcode, D3DPIXELSHADERDEF), which no XDK version changes. What a version
// changes (numbers, calling conventions, where the globals are) is guest/'s and xdk/'s business.
//
// Everything a title points at (textures, vertex and index data, shader tokens, palettes) is in guest
// memory and little-endian; the device reads it through WlD3d8Memory with wl_rd_le*, never by casting.
#ifndef WL_XBOX_D3D8_D3D8_H
#define WL_XBOX_D3D8_D3D8_H

#include <stdint.h>

#include "wl/base/base.h"
#include "xbox/d3d8/xdk_names.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WlD3d8Device WlD3d8Device;

// Guest memory: a host pointer to [va, va + bytes), or NULL when any of it is not mapped. The runtime's is
// wl_xb_ptr (xbox/runtime/mem.h); tests pass a flat arena.
// watch and written (optional, both or neither) are the runtime's write watch over guest memory by VA
// (wl_xb_phys_watch / wl_xb_phys_written at the VA's physical address, page granular): watch arms it over
// [va, va + bytes) and gives a stamp, 0 when the stores to part of it cannot be seen (memory not paged: the host
// without a frame limit); written says whether part of [va, va + bytes) may have been stored to since the stamp
// was had (true for 0). A texture under the watch is checked at every use and its bytes read again only when
// they were stored to; without one its bytes are hashed at its first use in each frame (at every use for a while
// after they were found changed).
typedef struct WlD3d8Memory {
    void *ctx;
    void *(*ptr)(void *ctx, uint32_t va, uint32_t bytes);
    uint32_t (*watch)(void *ctx, uint32_t va, uint32_t bytes);
    bool (*written)(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp);
    // Optional, with watch and written (both or neither): answers kept (wl_xb_watch_gen and
    // wl_xb_window_written_kept / wl_xb_phys_written_kept, xbox/runtime/mem.h). written_kept answers as written, and on
    // a false answer sets *kept to a nonzero generation when that answer stays true while gen[0] reads it, or while no
    // gen[1 + b] of the bits it sets in *bits reads past it (0: ask again); gen is the watch's 33 generation words
    // (read atomically). A cache keeps its entry's "not written" with the generation and its bits, and asks again
    // only once they moved.
    bool (*written_kept)(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp, uint32_t *kept, uint32_t *bits);
    const uint32_t *gen;
    // Optional: [va, va + bytes) was just converted into a texture's copy of the device's own, under the watch (the
    // runtime's wl_xb_phys_converted: its pages give their frames back first while they are not stored to).
    void (*converted)(void *ctx, uint32_t va, uint32_t bytes);
    // Optional: the device just made its copy of the texture at [va, va + bytes) and offers to hold it. true: the
    // runtime gives up its own copy of those bytes, so the device's is the only one. A held copy is never given back
    // for room. It goes only when its key is forgotten or the write watch says its bytes were written again. The
    // runtime moves the texture to an address of its own with wl_d3d8_rekey before it frees the bytes.
    bool (*hold)(void *ctx, uint32_t va, uint32_t bytes);
} WlD3d8Memory;

typedef struct WlD3d8Config {
    WlD3d8Memory mem;
    uint32_t width, height;  // the back buffer (D3DPRESENT_PARAMETERS; 640 x 480 when 0)
    uint32_t back_format;    // its D3DFORMAT (X8R8G8B8 when 0)
    uint32_t depth_format;   // the depth buffer's D3DFORMAT (D24S8 when 0; none: 0xFFFFFFFF)
    int widescreen;          // a 16:9 picture: drawn narrow as xbox/gpu draws it
    // (xi wide, 2026-11-27) A 16:9 picture anamorphic: the back buffer's width (850, say) drawn squeezed into the EFB's
    // first anamorphic_w columns (640: x times 0.75), every draw, clear, viewport, scissor and read-back mapped as a
    // pillarbox's narrow picture is (d3d8_efb_x), for a video interface that stretches the framebuffer across a 16:9
    // screen. 0 (or not narrower than the back buffer): none, the back buffer's pixels the EFB's.
    uint32_t anamorphic_w;
    // Memory of the device's own for what GX reads and the draws' scratch (the runtime's textures' arena, which
    // xbox/gpu's model does not take when the replacement is on): the device's until wl_d3d8_destroy. A texture
    // that does not fit gives back those the frame has not drawn, the least recently used first. NULL: the heap.
    void *arena;
    uint32_t arena_bytes;
    // Memory of the device's own for the vertex buffers it keeps as GX's arrays (the runtime's vertex arena, which
    // xbox/gpu's model would have had for its own: device/vbcache.c), 32-byte aligned, GX-readable. NULL: a piece of
    // `arena` (its top) when one is free.
    void *vertex_arena;
    uint32_t vertex_arena_bytes;
} WlD3d8Config;

// The device on GX. wl/platform's GX and video must be up (the platform's init); the device takes the
// EFB, sets every GX state it uses and leaves none of its own assumptions in GX between calls.
WlResult wl_d3d8_create(const WlD3d8Config *cfg, WlD3d8Device **out);
void wl_d3d8_destroy(WlD3d8Device *dev);

// ---- State -------------------------------------------------------------------------------------------
// Render states (the pixel shader's 0..56 included) and texture-stage states (stage 0..3) by the
// replacement's names; the values are the Xbox's.
void wl_d3d8_set_render_state(WlD3d8Device *dev, WlD3d8Rs rs, uint32_t value);
uint32_t wl_d3d8_get_render_state(const WlD3d8Device *dev, WlD3d8Rs rs);
void wl_d3d8_set_texture_stage_state(WlD3d8Device *dev, uint32_t stage, WlD3d8Tss tss, uint32_t value);
uint32_t wl_d3d8_get_texture_stage_state(const WlD3d8Device *dev, uint32_t stage, WlD3d8Tss tss);

// Transforms by the Xbox's D3DTS numbers: 0 VIEW, 1 PROJECTION, 2..5 TEXTURE0..3, 6..9 WORLD..WORLD3.
// m is row-major as D3DMATRIX (_11, _12, ...), m[4 * row + column].
void wl_d3d8_set_transform(WlD3d8Device *dev, uint32_t ts, const float m[16]);
void wl_d3d8_get_transform(const WlD3d8Device *dev, uint32_t ts, float m[16]);

typedef struct WlD3d8Viewport {
    uint32_t x, y, width, height;
    float min_z, max_z;
} WlD3d8Viewport;
void wl_d3d8_set_viewport(WlD3d8Device *dev, const WlD3d8Viewport *vp);
void wl_d3d8_get_viewport(const WlD3d8Device *dev, WlD3d8Viewport *vp);

// rects: x1, y1, x2, y2 each; exclusive as D3D's SetScissors. count 0: none.
void wl_d3d8_set_scissors(WlD3d8Device *dev, uint32_t count, int exclusive, const int32_t (*rects)[4]);

// Fixed-function lighting (D3DMATERIAL8 and D3DLIGHT8's fields, in their order).
typedef struct WlD3d8Material {
    float diffuse[4], ambient[4], specular[4], emissive[4]; // r, g, b, a
    float power;
} WlD3d8Material;
typedef struct WlD3d8Light {
    uint32_t type; // D3DLIGHT_POINT 1, SPOT 2, DIRECTIONAL 3
    float diffuse[4], specular[4], ambient[4];
    float position[3], direction[3];
    float range, falloff, attenuation0, attenuation1, attenuation2, theta, phi;
} WlD3d8Light;
void wl_d3d8_set_material(WlD3d8Device *dev, const WlD3d8Material *m);
void wl_d3d8_set_back_material(WlD3d8Device *dev, const WlD3d8Material *m);
void wl_d3d8_get_material(const WlD3d8Device *dev, int back, WlD3d8Material *m); // back: the back material
void wl_d3d8_set_light(WlD3d8Device *dev, uint32_t index, const WlD3d8Light *light);
void wl_d3d8_light_enable(WlD3d8Device *dev, uint32_t index, int on);

// ---- Resources ---------------------------------------------------------------------------------------
// A texture or surface as its resource header describes it (D3DPixelContainer: Data, Format, Size), the
// guest layer having added the resource's base to Data. The device keeps its own GX copy, keyed by `key`
// (the header's guest address) and checked against the data, so a title that rewrites texels in place
// (Lock returns a pointer; there is no Unlock that matters on the Xbox) is drawn with the new ones.
typedef struct WlD3d8Image {
    uint32_t key;         // the resource header's guest address (0: none)
    uint32_t data_va;     // the first texel
    uint32_t format;      // the Format word (D3DFORMAT_* fields: dimension, format, levels, log2 sizes, cube)
    uint32_t size;        // the Size word (linear formats: width - 1, height - 1, pitch / 64 - 1; else 0)
    uint32_t palette_va;  // P8: the palette's colours (D3DPalette's Data), else 0
    uint32_t palette_size;// P8: entries (256, 128, 64 or 32)
} WlD3d8Image;

// stage 0..3; NULL unbinds.
void wl_d3d8_set_texture(WlD3d8Device *dev, uint32_t stage, const WlD3d8Image *tex);
// The guest wrote [va, va + bytes) other than through the device (a copy, a Lock's pointer, a file read
// into a texture): what the device keeps of it is checked again at its next use.
void wl_d3d8_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes);
// The resource at key is gone (its last Release): the device drops what it keeps of it.
void wl_d3d8_forget(WlD3d8Device *dev, uint32_t key);
// A held texture (WlD3d8Memory.hold) moved from key `key` to `new_key`, its bytes now said to be at `new_va`. The
// device never reads them again, so new_va only has to be unique. False when no texture has that key.
bool wl_d3d8_rekey(WlD3d8Device *dev, uint32_t key, uint32_t new_key, uint32_t new_va);
// The share of the textures' arena that held copies may fill, in percent (0: none are held; 60 by default). Every
// device's. A copy is held only while it fits and a cache entry stays free for textures that are not held.
void wl_d3d8_set_hold_pct(uint32_t pct);

// Render targets. color NULL: the back buffer; depth NULL: none. A target that is a texture's surface is
// drawn in the EFB and copied out where the device's texture of that memory will find it.
void wl_d3d8_set_render_target(WlD3d8Device *dev, const WlD3d8Image *color, const WlD3d8Image *depth);
// The back buffer's surface (its first texel, Format and Size words), given once the guest has one: a texture
// over that memory, sampled while a target is drawn into, reads the picture drawn so far (the EFB's copy GX
// parked for the target), as the NV2A reads the frame buffer it draws into. NULL: none.
void wl_d3d8_set_back_buffer(WlD3d8Device *dev, const WlD3d8Image *back);

// ---- Vertices ----------------------------------------------------------------------------------------
// stream 0..15: the vertex data's guest address and stride.
void wl_d3d8_set_stream_source(WlD3d8Device *dev, uint32_t stream, uint32_t data_va, uint32_t stride);
// The index base of DrawIndexedVertices (SetIndices' BaseVertexIndex; the indices are passed with the draw).
void wl_d3d8_set_base_vertex(WlD3d8Device *dev, uint32_t base_vertex_index);

// Fixed-function vertices: the FVF code (D3DFVF_*), read from stream 0.
void wl_d3d8_set_fvf(WlD3d8Device *dev, uint32_t fvf);

// A vertex shader: its declaration (D3DVSD_* tokens: streams, registers, types; ends with D3DVSD_END), a host copy
// in the host's byte order; function NULL: a fixed-function shader with a declaration, the only kind this device
// makes. (xi trim: a programmable one's function, the Xbox's microcode, is counted unsupported and the call fails
// with WL_ERR_ARG; FFXI draws with the fixed function alone.)
typedef struct WlD3d8VertexShader WlD3d8VertexShader;
WlResult wl_d3d8_create_vertex_shader(WlD3d8Device *dev, const uint32_t *declaration, uint32_t declaration_words,
                                      const uint32_t *function, uint32_t function_words,
                                      WlD3d8VertexShader **out);
void wl_d3d8_delete_vertex_shader(WlD3d8Device *dev, WlD3d8VertexShader *vs);
// NULL: back to the FVF.
void wl_d3d8_set_vertex_shader(WlD3d8Device *dev, WlD3d8VertexShader *vs);
// The constants c[-96..95] (the Xbox's 192, kept and read back; no program reads them now); count is in vectors of
// four floats.
void wl_d3d8_set_vertex_shader_constant(WlD3d8Device *dev, int reg, const float *v, uint32_t count);
void wl_d3d8_get_vertex_shader_constant(const WlD3d8Device *dev, int reg, float *v, uint32_t count);

// ---- Pixel shader ------------------------------------------------------------------------------------
// def: D3DPIXELSHADERDEF's words; NULL: the fixed-function texture stages drive the combiners. (xi trim: the
// texture stages always do; a definition is counted unsupported and not taken, and the pixel-shader render states
// (WL_D3D8_RS_PS*) are kept but read by nothing. FFXI sets no pixel shader.)
void wl_d3d8_set_pixel_shader(WlD3d8Device *dev, const uint32_t *def, uint32_t def_words);

// ---- Drawing -----------------------------------------------------------------------------------------
// prim: the Xbox's D3DPT_* (1 POINTLIST, 2 LINELIST, 3 LINELOOP, 4 LINESTRIP, 5 TRIANGLELIST,
// 6 TRIANGLESTRIP, 7 TRIANGLEFAN, 8 QUADLIST, 9 QUADSTRIP, 10 POLYGON); counts are vertices, as the Xbox's
// DrawVertices takes them.
void wl_d3d8_draw_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t start, uint32_t count);
// indices_va: count 16-bit indices in guest memory, added to the base vertex.
void wl_d3d8_draw_indexed_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t indices_va);
// The UP forms: the vertices (and indices) are the caller's, at data_va with stride (stream 0 untouched).
void wl_d3d8_draw_vertices_up(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t data_va, uint32_t stride);
// (xi upwriter, W5-2) wl_d3d8_draw_vertices_up of pre-transformed (XYZRHW, DIFFUSE, TEX1) vertices as the caller would have
// them made first (runtime/portable/gfx_gx.c's copy): x' = ox + (x - ux) * sx, y' likewise, z = (z >= 1 ? 0.9999 : z) *
// 16777215, and where half is 0 or 1 the first coordinate set's v taken into that half of a tall texture (v * 2 - half).
// With the upwriter on and the draw one it takes this does the arithmetic as it writes; any other (the upwriter off, a
// draw it does not take) is made into a copy here and drawn as wl_d3d8_draw_vertices_up, so the picture is the same.
typedef struct WlD3d8UpMap {
    float ox, oy, ux, uy, sx, sy;
    int32_t half; // 0 or 1: the tall texture's half, -1 the whole
} WlD3d8UpMap;
void wl_d3d8_draw_vertices_up_mapped(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t data_va, uint32_t stride,
                                     const WlD3d8UpMap *map);
void wl_d3d8_draw_indexed_vertices_up(WlD3d8Device *dev, uint32_t prim, uint32_t count, uint32_t indices_va,
                                      uint32_t data_va, uint32_t stride);

// Immediate mode (Begin, SetVertexData*, End): reg is the vertex register (D3DVSDE_*: 0 position,
// 3 diffuse, 4 specular, 9.. texture coordinates); a write of the position register ends a vertex.
void wl_d3d8_begin(WlD3d8Device *dev, uint32_t prim);
void wl_d3d8_set_vertex_data(WlD3d8Device *dev, uint32_t reg, const float v[4]);
void wl_d3d8_end(WlD3d8Device *dev);

// flags: D3DCLEAR_TARGET 0xF0 (the Xbox's four channel bits), ZBUFFER 1, STENCIL 2; rects as SetScissors'.
void wl_d3d8_clear(WlD3d8Device *dev, uint32_t rect_count, const int32_t (*rects)[4], uint32_t flags,
                   uint32_t color, float z, uint32_t stencil);
// The back buffer to the screen at the next vertical blank (Present / Swap).
void wl_d3d8_present(WlD3d8Device *dev);

// ---- Checking ----------------------------------------------------------------------------------------
// The last presented picture as RGBA8, w x h (the back buffer's size): the host's from wl/gxsoft, the
// Wii's read back from the external frame buffer. For tests and the conformance programs.
WlResult wl_d3d8_read_frame(WlD3d8Device *dev, uint8_t *rgba, uint32_t w, uint32_t h);

typedef struct WlD3d8Stats {
    uint32_t frames;
    uint32_t draws, vertices;          // since the last present
    uint32_t unsupported;              // states and paths not drawn as asked (each logged once)
    uint32_t unsupported_memory;       // (xi, 2026-11-23) ... of those, for want of room ("guest memory": a texture's,
                                       // a target's or a draw's scratch not had; the arena's asks failed)
} WlD3d8Stats;
void wl_d3d8_stats(const WlD3d8Device *dev, WlD3d8Stats *out);

// ---- game-mc3 (wave fps12) ---------------------------------------------------------------------------
// The bytes a vertex of stream 0 takes in the vertex format in use (the vertex shader's declaration, else the FVF's):
// the push-buffer API's inline arrays (NV097 INLINE_ARRAY) lay their vertices out so, as DrawVerticesUP's.
uint32_t wl_d3d8_vertex_stride(WlD3d8Device *dev);
// game-mc3b: light index's D3DLIGHT8 as set into *light; 1 when it is enabled, 0 when not, -1 for no such light (the
// state blocks keep the lights so: guest_sb.c).
int wl_d3d8_get_light(const WlD3d8Device *dev, uint32_t index, WlD3d8Light *light);

// ---- game-ngb3 (wave fps12) --------------------------------------------------------------------------
// An indexed draw whose count indices are the caller's (a push buffer's ARRAY_ELEMENT16/32 words, gathered), not the
// guest's memory: the base vertex added and the streams read as DrawIndexedVertices does.
void wl_d3d8_draw_index_list(WlD3d8Device *dev, uint32_t prim, uint32_t count, const uint32_t *indices);

#ifdef __cplusplus
}
#endif

#endif
