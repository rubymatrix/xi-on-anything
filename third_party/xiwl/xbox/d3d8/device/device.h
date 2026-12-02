// SPDX-License-Identifier: MIT
// xbox/d3d8/device: what the device on GX offers beyond d3d8.h (its tests, the conformance programs, logs).
//
// How it draws:
//  - fixed-function XYZ vertices on GX's transform unit (the world, view and projection as its position
//    matrix and projection, the viewport and depth range folded in); a projection GX cannot hold (a depth
//    that is not a function of w alone) through the processor instead;
//  - pre-transformed (XYZRHW) vertices through the processor: pixels, a depth and w, drawn by GX with the
//    perspective that gives the same depth (a + b / w fitted over the draw) so that colours and texture coordinates
//    are interpolated for the perspective; a draw no such fit holds orthographic, its depth exact at the vertices;
//  - the texture stages as a TEV program (combine.c);
//  - (xi trim, 2026-11-23: no vertex programs, xbox/gpu/vsh.h, and no pixel shaders, xbox/gpu/psh.h: FFXI draws with
//    the fixed function alone. wl_d3d8_create_vertex_shader with a function and wl_d3d8_set_pixel_shader with a
//    definition count D3D8_UNS_VERTEX_PROGRAM and D3D8_UNS_PIXEL_SHADER; the draw statistics of programs and pixel
//    shaders below stay 0. wii/xiwl README, "Trimmed")
//  - textures converted by xbox/gpu/xbox_tex.h and kept, keyed by their header's address and checked against
//    their bytes once a frame.
#ifndef WL_XBOX_D3D8_DEVICE_DEVICE_H
#define WL_XBOX_D3D8_DEVICE_DEVICE_H

#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/gx_direct.h" // (xi zone Z3: WlD3d8ExtSent's lighting)
#include "wl/platform/tev.h"       // (xi nui: WlD3d8NuiRecipe's program)

#include "xbox/d3d8/d3d8.h"

#ifdef __cplusplus
extern "C" {
#endif

// Each present keeps its picture for wl_d3d8_read_frame (on by default on the host, where it is peeked out of
// wl/gxsoft's EFB; off on the Wii, where it costs an EFB copy a frame: the first wl_d3d8_read_frame turns it on
// and returns WL_ERR_STATE until a present has kept one).
void wl_d3d8_keep_frames(WlD3d8Device *dev, bool on);
// (xi, 2026-11-23: shots in bands) rows y0 .. y0 + rows - 1 of the kept picture as RGBA8 rows into rgba (rows * w * 4
// bytes; w x h the back buffer's size), as wl_d3d8_read_frame's are (which reads all h of them through this): a caller
// writing a picture out reads it in strips, with no buffer of the whole picture. The Wii's picture is a shot in bands
// of 16 rows (about 40 KB each, made at the present that keeps it), each read untiled straight into rgba; reading its
// last row gives the bands back, as wl_d3d8_keep_frames(false) does a picture not read; WL_ERR_NOMEM when its bands
// could not be had (logged once). wl_d3d8_set_shot_old(true), "d3d8shotold" (FFXI_GX_SHOTOLD=1): as before, one block
// of the whole tiled picture and an untiled copy of it, both kept until the device is destroyed.
WlResult wl_d3d8_read_frame_rows(WlD3d8Device *dev, uint8_t *rgba, uint32_t w, uint32_t h, uint32_t y0, uint32_t rows);
void wl_d3d8_set_shot_old(bool old);

// skinkeys: where a skinned program's draw went (WlD3d8DrawStats.skw_*). GX: nothing of the program run at any vertex.
// The position the processor's (skin_plan refused): KEYS more keys than the key table, PROBE a key's probes not the
// standard form, SLOTS more than ten matrices (d3d8skintexold), SMALL too few vertices / immediate / no v0, OFF a
// switch or no memory. The position GX's, the program run for the rest: LIT_* colour 0 not GX's lighting (the shape's
// none; a normal not of unit length; a matrix not a rotation, its nodes' blend far apart; a colour; the rest), FOG
// colour 1 and the reflection not tried (fog, a bumped reflection, no such shape), NEAR the eye too near, ACOLOR a
// colour 1 GX's bytes do not hold, ASPLIT the reflection of a draw in pieces, REST anything else run.
enum {
    WL_D3D8_SKW_GX, WL_D3D8_SKW_KEYS, WL_D3D8_SKW_PROBE, WL_D3D8_SKW_SLOTS, WL_D3D8_SKW_SMALL, WL_D3D8_SKW_OFF,
    WL_D3D8_SKW_LIT_NONE, WL_D3D8_SKW_LIT_NORMAL, WL_D3D8_SKW_LIT_MATRIX, WL_D3D8_SKW_LIT_COLOR, WL_D3D8_SKW_LIT_OTHER,
    WL_D3D8_SKW_FOG, WL_D3D8_SKW_NEAR, WL_D3D8_SKW_ACOLOR, WL_D3D8_SKW_ASPLIT, WL_D3D8_SKW_REST, WL_D3D8_SKW_COUNT
};

// (xi crowdlit) the reasons a fixed-function draw is lit by the processor: wl_d3d8_set_lightheadroom_old's notes below
enum {
    WL_D3D8_FFWHY_NONE = 0,
    WL_D3D8_FFWHY_COUNT_LIGHTS,
    WL_D3D8_FFWHY_SPECULAR,
    WL_D3D8_FFWHY_BLEND,
    WL_D3D8_FFWHY_SRC_DA,
    WL_D3D8_FFWHY_SRC_COLOR2,
    WL_D3D8_FFWHY_SRC_EMISSIVE,
    WL_D3D8_FFWHY_SRC_ME,
    WL_D3D8_FFWHY_SRC_OLD,
    WL_D3D8_FFWHY_POINT,
    WL_D3D8_FFWHY_POINT_EYE,
    WL_D3D8_FFWHY_POINT_ATTEN,
    WL_D3D8_FFWHY_POINT_RANGE,
    WL_D3D8_FFWHY_POINT_AMBIENT,
    WL_D3D8_FFWHY_POINT_SUM,
    WL_D3D8_FFWHY_POINT_ROUND,
    WL_D3D8_FFWHY_SPOT,
    WL_D3D8_FFWHY_NEGATIVE,
    WL_D3D8_FFWHY_BRIGHT_OVER2,
    WL_D3D8_FFWHY_BRIGHT_A2,
    WL_D3D8_FFWHY_BRIGHT_B2,
    WL_D3D8_FFWHY_BRIGHT_INEXACT,
    WL_D3D8_FFWHY_BRIGHT_SPLIT,
    WL_D3D8_FFWHY_BRIGHT_OLD,
    WL_D3D8_FFWHY_COLORS,
    WL_D3D8_FFWHY_NOTXF,
    WL_D3D8_FFWHY_COUNT
};

// (xi vbcroom) why an asked fixed-function draw was not drawn from its buffer's arrays (vbcache.c): WRITTEN its buffer
// found written (or left alone a while after it was: dynarrays' own), FIRST its buffer first seen (the watch armed),
// SLOTS no entry free (every entry looked at in this frame or the one before), STALE left alone a while for another
// cause (not watched, its arrays refused), NOMEM its arrays not made (no room: WL_D3D8_VBCNOMEM_*, a column's slot,
// the fetch), OTHER its key not had (an element with no stream, a stride past 65535). NONE (not counted): drawn from
// them. wl_d3d8_vbc_miss_name: each one's short name for a log.
enum {
    WL_D3D8_VBCMISS_WRITTEN = 0,
    WL_D3D8_VBCMISS_FIRST,
    WL_D3D8_VBCMISS_SLOTS,
    WL_D3D8_VBCMISS_STALE,
    WL_D3D8_VBCMISS_NOMEM,
    WL_D3D8_VBCMISS_OTHER,
    WL_D3D8_VBCMISS_COUNT,
    WL_D3D8_VBCMISS_NONE = 0xFF
};
// (xi vbcroom) why arrays found no room (vbcache.c arrays_room, region_get, make_col). Those below
// WL_D3D8_VBCNOMEM_SUMMED are each a count of WlD3d8DrawStats.vbc_nomem, and sum to it: BIG more than the budget,
// REGION no region had from the arena (none free), WAIT given up for arrays of more value a while ago, SKIP this frame
// found no room for as much already, ROOM none after giving up what could be, STARVED (d3d8vbroomold's approxenv) arrays
// with derived words while others lately found none. Past it, not vbc_nomem's: LATER the region given back (for a
// texture) or not had, asked again only later; COLS every column's slot taken. wl_d3d8_vbc_nomem_name: each one's
// short name.
enum {
    WL_D3D8_VBCNOMEM_BIG = 0,
    WL_D3D8_VBCNOMEM_REGION,
    WL_D3D8_VBCNOMEM_WAIT,
    WL_D3D8_VBCNOMEM_SKIP,
    WL_D3D8_VBCNOMEM_ROOM,
    WL_D3D8_VBCNOMEM_STARVED,
    WL_D3D8_VBCNOMEM_SUMMED,
    WL_D3D8_VBCNOMEM_LATER = WL_D3D8_VBCNOMEM_SUMMED,
    WL_D3D8_VBCNOMEM_COLS,
    WL_D3D8_VBCNOMEM_COUNT
};
const char *wl_d3d8_vbc_miss_name(unsigned why);
const char *wl_d3d8_vbc_nomem_name(unsigned why);

// Why wl_d3d8_external_begin did not begin a draw.
enum {
    WL_D3D8_EXT_OK = 0,
    WL_D3D8_EXT_NOTHING, // nothing to draw (a stencil test that fails everywhere): the draw is done
    WL_D3D8_EXT_SHAPE,   // pretransformed, vertex blending, an immediate-mode draw open, no position or normal
    WL_D3D8_EXT_COMBINE, // the texture stages not made (or a volume texture)
    WL_D3D8_EXT_NOTXF,   // not GX's transform unit (a projection it cannot hold)
    WL_D3D8_EXT_LIGHT,   // lit by the processor (wl_d3d8_ff_last_why says why)
    WL_D3D8_EXT_COORDS,  // a coordinate that is not set 0's two floats as sent (generated, projected)
    WL_D3D8_EXT_COLORS,  // (xi gxzone) direct: a colour the caller's vertices do not give
    WL_D3D8_EXT_PALETTE, // (xi palskin) palette: a layout the palette's lists do not take
    WL_D3D8_EXT_WHY_COUNT
};

// How the draws since the device was made went (for logs and tests).
typedef struct WlD3d8DrawStats {
    uint32_t xf_draws;         // fixed function on GX's transform unit
    uint32_t cpu_draws;        // vertices made by the processor (pre-transformed, programs, a projection GX cannot hold)
    uint32_t perspective;      // ... drawn with a fitted perspective
    uint32_t orthographic;     // ... drawn orthographic (screen space, or no fit held)
    uint32_t culled;           // primitives dropped (behind the eye with no perspective)
    uint32_t textures_made;    // textures converted for GX
    uint32_t textures_checked; // textures checked against their bytes
    uint32_t textures_checked_kb; // ... the KB they hashed
    uint32_t textures_evicted; // textures given back for room (the heap full)
    uint32_t textures_remade;  // textures made again (their bytes changed), each into new memory
    uint32_t textures_watched; // uses answered by the write watch (WlD3d8Memory.written) without reading the bytes
    uint32_t textures_remade_in_frame; // ... of the remade, found changed after their frame's first use
    uint32_t ps_draws;         // draws with a pixel shader
    uint32_t ps_approximate;   // ... whose program psh.h approximated
    uint32_t ps_unbiased;      // ... whose signed sums were made unsigned first (xbox/gpu/psh_bias.h)
    uint32_t ps_dependent;     // ... whose bumped reflection's lookups were made per vertex (combine.c)
    // the vertices' fetch and GX's vertices (vertex.c d3d8_fetch_draw, draw.c emit_words)
    uint32_t fetch_ranged;     // draws whose vertices were fetched at once (each element a range, a loop of its type)
    uint32_t fetch_each;       // draws fetched vertex by vertex (immediate mode, a range not memory, the switch
                               // d3d8fetchold)
    uint32_t emit_words;       // draws whose GX vertices were made once each as words and sent by reference
    uint32_t emit_structs;     // draws sent as WlGxDirectVertex structures (a lit layout, the switch)
    uint32_t emit_vertices;    // GX vertices made as words (each once a draw)
    // the draws' TEV programs (combine.c): found kept from an earlier draw of the same state, made and kept, made
    // and not kept (the switch d3d8stateold, a pixel shader psh.h could not make, or more to replay than an entry holds)
    uint32_t state_found, state_made, state_unkept;
    uint32_t state_repeated; // ... of those found, the draw before's (no state set to another value since)
    // ... the pixel shaders' translations for the programs made: the ways tried (xbox/gpu/psh.h
    // wl_xbox_psh_translate_tries: one pass over the combiners each)
    uint32_t state_ps_tries;
    // vertex programs (program.c)
    uint32_t vsh_programs;     // programs compiled
    uint32_t vsh_native;       // ... found compiled ahead of time (the title's wl_xb_title_vsh_natives)
    uint32_t vsh_draws;        // draws with a program
    uint32_t vsh_native_draws; // ... run by its compiled-ahead functions (else interpreted)
    uint32_t vsh_xf_draws;     // ... whose position GX's transform unit made (from v0 and the probes' matrix)
    uint32_t vsh_probes;       // ... whose probes were run (the program or the constants its position reads changed)
    uint32_t vsh_vertices;     // vertices run
    uint32_t vsh_once_draws;   // draws whose colours or fog (the same at every vertex) were made once
    // ... draws whose position stayed the processor's: the program's shape (not affine in v0, skinned), the draw
    // (few vertices, immediate, v0 of four components, the stencil's depths), the probes (no standard screen-space
    // conversion, a depth that is not a function of w, w not positive)
    uint32_t vsh_cpu_shape, vsh_cpu_draw, vsh_cpu_probe;
    // immediate mode's draws gathered (batch.c)
    uint32_t batch_merged;     // the title's draws drawn as part of a merged draw (two or more as one GX draw)
    uint32_t batch_draws;      // merged draws
    uint32_t batch_split;      // ... drawn one at a time after all (a draw's own perspective or a volume's slice)
    // a draw's 16-bit indices (draw.c): read once from the guest's buffer into the references GX's primitives take
    uint32_t index_draws;      // draws whose 16-bit indices were read straight into their references
    uint32_t index_based;      // ... of those, whose smallest index was not 0 (the references made from the vertices'
                               // first in a second pass)
    // program.c's GX vertices: draws whose vertices' words it made from the program's outputs in one pass; of them
    // those with coordinates GX's texgen made from an input register, their coordinates so made and those of them
    // sent (one a register: the others read its input); the texgen probes run (the program or its constants changed)
    uint32_t vsh2_words, vsh2_tg_draws, vsh2_tg_stages, vsh2_tg_sent, vsh2_tg_probes;
    // ... the coordinates made at each vertex (thousands of vertices times coordinates): by the processor, of them a
    // sphere map's (a cube map's direction, a bumped reflection's), and by GX's texgen
    uint32_t vsh2_cpu_kcoords, vsh2_sphere_kcoords, vsh2_tg_kcoords;
    uint32_t vsh2_sphere_xf; // draws whose sphere maps GX made from the direction (of unit length) the processor sent
    // vertex buffers as GX's arrays (vbcache.c): draws that asked (nothing of their vertices the processor's), of them
    // drawn from arrays by index and their vertices; entries first seen, arrays made (and their KB), found changed
    // (the write watch or a Lock), arrays given up (changed or for room), of them for room, not made for want of room
    uint32_t vbc_asked, vbc_draws, vbc_vertices, vbc_seen, vbc_made, vbc_made_kb, vbc_changed, vbc_dropped;
    uint32_t vbc_evicted, vbc_nomem;
    uint32_t vbc_region_given; // ... their whole region given back to the arena for a texture (taken again later)
    uint32_t vbc_refs; // ... the references of the draws drawn from arrays (each a 16-bit index in the FIFO)
    // program.c's matrix palette: skinned programs' draws whose position GX's transform unit made (each vertex through
    // one of up to ten position matrices, made from the probes of each distinct value of the registers its position
    // reads besides v0), their vertices, the keys probed and the matrices loaded; the skinned draws left to the
    // processor by more keys than kept, more matrices than GX has, probes not of the standard form or the draw (few
    // vertices, immediate, v0 of four components, the stencil's depths), and their vertices
    // (skin_ortho: of the draws, those of an orthographic projection: a shadow's into its texture)
    uint32_t skin_draws, skin_vertices, skin_keys, skin_slots, skin_ortho;
    uint32_t skin_cpu_keys, skin_cpu_slots, skin_cpu_probe, skin_cpu_draw, skin_cpu_vertices;
    // combine2 (combine.c, texture.c): the textures' binds not sent (the GX map held the object as bound), and the
    // kept programs not applied again (GX's TEV held it as the last apply left it)
    uint32_t binds_held, applies_held;
    // drawself (draw.c): the processor's orthographic draws sent with their primitives as they are (no vertex behind
    // the eye: no list made, nothing looked at to cull), and those whose every w was the same (seen with no division)
    uint32_t self_ortho_kept, self_ortho_flat;
    // vsh3: draws with a coordinate GX's texgen makes from the position as sent (program.c tg_position)
    uint32_t vsh3_tg_position_draws;
    // skintex: skinned draws of more matrices than GX's ten on its palette all the same, sent in pieces of ten matrices
    // at most (draw.c emit_split): the draws, their vertices and the pieces; and the matrix palette's draws whose sphere
    // maps GX made (the processor's direction sent)
    uint32_t skin_split_draws, skin_split_vertices, skin_split_pieces, skin_sphere_xf;
    // psh3 (texture.c): the texture lookups that looked through the whole cache (the key in neither hint)
    uint32_t tex_scans;
    // skinlight (program_light.c): draws whose colour 0 GX's lighting made (of them on the matrix palette), their
    // vertices; the draws of a lit shape left to the processor by a normal not of unit length (a vertex's, or a
    // palette matrix's), a colour or factor GX's bytes do not hold, or the rest (the maximum's 0 not 0, too many
    // lights, an alpha not one value or input)
    uint32_t lit_draws, lit_palette, lit_vertices;
    uint32_t lit_cpu_normal, lit_cpu_matrix, lit_cpu_color, lit_cpu_other;
    // fetchcache (fetchcache.c): draws with conversions to keep and their vertices, of them those whose kept conversions
    // were copied from the cache; entries first seen, made (and their KB), found changed (the write watch or a Lock),
    // given up for room, not made for want of room
    uint32_t fc_asked, fc_asked_vertices, fc_draws, fc_vertices, fc_seen, fc_made, fc_made_kb, fc_changed, fc_evicted;
    uint32_t fc_nomem;
    // plan (program.c): a rigid program's probes kept by the constants' generation (no constant moved since) or by
    // the constants its position reads compared (made: vsh_probes); a skinned program's keys whose rows were kept or
    // probed, and its draws whose every key was kept
    uint32_t plan_probes_same, plan_probes_compared, plan_keys_kept, plan_keys_made, plan_skin_kept;
    // texmem (texture.c): texture lookups that found another header's copy of the same bytes, format and size
    uint32_t textures_shared;
    // approxenv (program.c, vbcache.c): draws from the arrays with words made once from their vertices (D3d8Derived),
    // their vertices, of them lit by GX from the arrays' normal; arrays not kept for a normal not of unit length
    uint32_t env_draws, env_vertices, env_lit, env_refused;
    // approxskin (program_light.c): lit palette draws whose colour 1 GX lit, whose reflection coordinate GX made from
    // the normal, their vertices, those of them the program was not run for; the draws of the shape left to the
    // processor by the eye too near (the nodes too far apart in its view), a colour GX's bytes do not hold, a split
    // draw or too many matrices for the texture matrices, or the rest
    uint32_t approx_d1_draws, approx_tex_draws, approx_vertices, approx_norun_draws;
    uint32_t approx_cpu_near, approx_cpu_color, approx_cpu_slots, approx_cpu_other;
    // spheremap (program.c, texture_cube.c): draws whose reflection GX's texgen made from the normal in the camera's
    // sphere map, their vertices; camera maps made; a map asked for with the frame's remakes spent, its other picture
    // still GX's, no room for it; draws of the shape left to the processor (no map, the probes' check failed)
    uint32_t sm_draws, sm_vertices, sm_made, sm_spent, sm_busy, sm_no_room, sm_cpu_map, sm_cpu_check;
    // particles (keyed.c): draws of a program keyed by one register made from each key's affine forms, their
    // vertices, keys and probe vertices; those left to the processor for too few vertices, too many keys (or no
    // memory), or a check (not the standard screen-space conversion, not a perspective's depth)
    uint32_t keyed_draws, keyed_vertices, keyed_keys, keyed_probes;
    uint32_t keyed_cpu_few, keyed_cpu_many, keyed_cpu_check;
    // skinkeys (program.c): every draw of a skinned program by where its vertices' work went (WL_D3D8_SKW_*: on GX
    // whole, or the program run at each vertex and why), draws and vertices; the draws of more keys than the key
    // table holds blended by the processor from each node pair's rows (skin_blend_plan), their pairs and probe
    // vertices; those left to the processor for more pairs than the table, or a check (not affine in the weights, not
    // the standard tail, an orthographic projection); of the blended lit ones, those whose normals GX made of unit
    // length (lit by GX as an approximation: approx_n), and those refused for it
    uint32_t skw_draws[WL_D3D8_SKW_COUNT], skw_vertices[WL_D3D8_SKW_COUNT];
    uint32_t skw_wide_draws, skw_wide_pairs, skw_wide_probes, skw_wide_cpu_pairs, skw_wide_cpu_check;
    uint32_t skw_lit_approx, skw_lit_refused;
    // ... the lit palette draws whose colour 1 or reflection approxskin left the processor made from each vertex's
    // world position and normal (program_light.c d3d8_skin_eval), the program not run for them, and their vertices
    uint32_t skw_eval_draws, skw_eval_vertices;
    // skinrest (program_light.c, program.c): lit palette draws with point lights (GX's eye space) and their lights,
    // those whose colour 0's alpha the processor made from the world position (the slice), those refused for a point
    // light (not in GX's eye space: a split draw, an orthographic projection, a skewed camera; a cone; more lights than
    // GX's five), and the skinned draws whose depth was taken from the camera's constants
    uint32_t skr_point_draws, skr_point_lights, skr_slice_draws, skr_cpu_eye, skr_cpu_spot, skr_cpu_many;
    uint32_t skr_zconst_draws;
    // litplan: blended draws whose words were made in one pass (blend_words_one; vertices)
    uint32_t lp_one_draws, lp_one_vertices;
    uint32_t lp_slice_draws; // (skinrest's alpha slices run compiled: program_light.c slice_compile)
    // vbmem (wave fps9): the arena's free memory lent to the vertex arrays (vbcache.c) and the kept inputs
    // (fetchcache.c) while the textures leave it: KB lent now, pieces lent and given back (a texture's ask); asks not
    // looked at in a frame that had found no room for as much (each a no room too); each one's KB in use now and at most;
    // buffers first seen with every entry drawn this frame or the one before (not kept: no entry given up for them)
    uint32_t vbc_lent_kb, vbc_lends, vbc_lent_back, vbc_full_skips, vbc_used_kb, vbc_peak_kb, vbc_slots_full;
    uint32_t fc_lent_kb, fc_lends, fc_lent_back, fc_full_skips, fc_used_kb, fc_peak_kb, fc_slots_full;
    // rigidskin (wave fps10, program.c rigid_snap): skinned draws whose vertices were each made their larger weight's
    // node's, their vertices, of those the vertices whose weights were between (moved), and the draws left exact (a
    // weight out of [0, 1])
    uint32_t rs_draws, rs_vertices, rs_moved, rs_refused;
    // skinarrays (wave fps10, vbcache.c): skinned draws that asked for their buffer's arrays, first seen, arrays made
    // (and their KB), draws drawn from them (their vertices, the references sent, the stand-in vertices fetched for
    // their plans), refused when made (a word made at each vertex, a split palette), drawn as before after all (the
    // stand-ins' words not the arrays'), matrix bytes made again (the keys' index words moved), no room
    uint32_t ska_asked, ska_seen, ska_made, ska_made_kb, ska_draws, ska_vertices, ska_refs, ska_standins;
    uint32_t ska_refused, ska_missed, ska_rebuilt, ska_nomem;
    // planmemo2 (wave fps11, program.c): draws whose plan took its per-vertex work kept by its source (and their
    // vertices), entries whose work was kept, and those found changed (the write watch)
    uint32_t pm_kept_draws, pm_kept_vertices, pm_made, pm_changed;
    // dlist (wave fps11, dlist.c): array draws whose indices were found unchanged (not read), entries made for draws'
    // indices, of those found written since (their lists given up), display lists made (and their KB), calls (their
    // vertices, and the list bytes GX read, in KB), lists made again in another's place (another pass, other words),
    // makes refused (made again too often, no room) and recordings that failed (the draw sent as before)
    uint32_t dl_known, dl_entries, dl_written, dl_made, dl_made_kb, dl_calls, dl_call_vertices, dl_call_kb;
    uint32_t dl_remade, dl_refused, dl_nomem, dl_failed;
    // (dlist) indices the write watch saw stored into (their pages) or a Lock named whose bytes were the same: kept
    uint32_t dl_same;
    // (slice) alpha slices run over their values (program_light.c sl2_chunk), and the operations of those draws' chunks
    uint32_t sl2_draws, sl2_ops;
    // (evictroom) of textures_evicted, those given back for the piece an ask found no room for (texture.c)
    uint32_t textures_evicted_room;
    // the arena compacted (texture.c d3d8_textures_compact): pieces moved, their KB, the time it took, and the passes
    // that waited for GX and did the whole arena (the alert)
    uint32_t compact_moves, compact_kb, compact_us, compact_full;
    // vbroom (wave fps12, vbcache.c): register columns taken from another entry's (the same words), made, found with
    // other words than the draw's fetch (made anew), and the columns' KB now; arrays given up for arrays of more value
    uint32_t vbr_col_shared, vbr_col_made, vbr_col_newer, vbr_col_kb, vbr_value_drops;
    // sphere2 (wave fps12, program.c): draws whose coordinates read constants asked for from the arrays (their key seen
    // at an earlier frame), refused for a key not yet seen so, and those drawn from the arrays and their vertices
    uint32_t s2_asked, s2_unseen, s2_draws, s2_vertices;
    // texbind (wave fps13, texture.c): colour-indexed textures' binds, and of those the ones held (map and TLUT slot
    // holding them already: nothing sent)
    uint32_t tb_c8_binds, tb_c8_held;
    // skin4 (wave fps13, skin_memo.c): skinned draws whose colour 1 and reflections were copied from an earlier frame's
    // (the same keys, constants and vertices), their vertices, draws kept for that, and those found moved to the ring's head
    uint32_t skin4_hit_draws, skin4_hit_vertices, skin4_kept_draws, skin4_moved_draws;
    // ffarrays (light.c, vbcache.c): fixed-function draws of GX's transform unit that asked for their buffer's arrays,
    // those drawn from them (and their vertices), and those whose vertices could not be (the processor's lights, a
    // generated, projected or odd-sized coordinate, a cube map or volume, a pixel shader)
    uint32_t ffa_asked, ffa_draws, ffa_vertices, ffa_refused;
    // ... of the refused (d3d8_ff_cached): lit by the processor (GX's lights cannot give it), a coordinate set the
    // arrays cannot hold (generated, projected, not 2 components), the rest (a pixel shader, a sphere or volume map,
    // more than 2 colours, no position)
    uint32_t ffa_refused_lit, ffa_refused_coords, ffa_refused_other;
    // lightheadroom (light.c gx_lights): fixed-function draws GX lit at half (a light or the ambient past 1, exact at
    // every pixel for the vertices' colours), colour 0 doubled by the TEV; of all draws, those whose program was made
    // again for it (draw.c: the guess, the last lit draw's, wrong); draws GX lit with a light past 1 split into lights
    // within 1 (the material's colours); draws not at half for their vertices' colours alone (a triangle's on both
    // sides of 1: lit as before, at full, by the processor or with lightclamp)
    uint32_t lh_draws, lh_again, lh_split, lh_bright;
    // dynarrays (vbcache.c d3d8_vbcache_dynamic, draw.c): fixed-function draws whose buffer the watch found written
    // (their arrays given up) drawn from arrays made for the frame, and their vertices; such draws drawn as before (GX's
    // lights at half not settled, a draw larger than a piece of the ring), those that found the ring's room in use by
    // frames GX has not finished (the ring's room: wl_d3d8_set_dynarrays_kb), and the ring's KB taken
    // (of the drawn, those made from the guest's bytes with no fetch: FLOAT3, FLOAT2 and D3DCOLOR elements alone; of
    // those, the ones made in one pass a vertex at a time, each line zeroed in the cache first: dyncache)
    uint32_t dyn_draws, dyn_vertices, dyn_refused, dyn_nomem, dyn_kb, dyn_direct, dyn_rows;
    // dyncolour: of the drawn, those whose colour 0 is not in the frame's arrays (GX-lit by the material register, or
    // unlit with a colour 0 word sent at each vertex: wl_d3d8_set_dyn_probe marks those in draw.c)
    uint32_t dyn_reg_c0;
    // dynlit: of the drawn, the GX-lit ones whose vertices' words were gathered from the arrays and sent at each vertex
    // (wl_d3d8_set_dynlit_old's off: all of them; dynlitnrm: their normal alone)
    uint32_t dyn_lit_gathered;
    // (xi, 2026-11-23) scratch2: draws whose inputs' and vertices' scratch was left to their fetch (the arrays' draws:
    // none taken when the arrays serve them), and presents that kept a large inputs' or vertices' scratch (one was
    // needed within D3D8_SCRATCH_IDLE_FRAMES, and it is at most twice that); arrayskeep: asks for a texture's room that left the arrays' region, or their lent
    // piece, where it was because the arrays were serving (wl_d3d8_set_arrays_keep: each a failed ask, memory's `failed`
    // and the draws' D3D8_UNS_MEMORY), and the times its bound gave them back after all
    uint32_t scratch_deferred, scratch_kept;
    uint32_t vbc_region_kept, vbc_lend_kept, vbc_keep_ended;
    // (xi texfirst S0, 2026-11-23) the KB the textures' makes took (their copies, alpha planes and TLUTs) and the time
    // the makes took, guest faults while their bytes were read among it (microseconds); (S3) entries of the texture
    // cache taken for a new texture while they held one (given back without a count in textures_evicted); (S7a)
    // textures given back at a present for the reserve (wl_d3d8_set_texreserve_kb; also in textures_evicted)
    uint32_t textures_made_kb, make_us, textures_slot_reused, textures_reserved;
    // (xi crowdlit S0, 2026-11-23) fixed-function lit draws whose vertices the processor lit (light.c d3d8_ff_begin),
    // their vertices, and those vertices by the reason (WL_D3D8_FFWHY_*: ff_cpu_why[0] unused) and the draws by it
    uint32_t ff_cpu_draws, ff_cpu_vertices;
    uint32_t ff_cpu_why[WL_D3D8_FFWHY_COUNT], ff_cpu_why_draws[WL_D3D8_FFWHY_COUNT];
    // ... GX-lit draws with a point light GX's (pointlit), the point lights given to GX, those left out (the draw beyond their range: Direct3D's 0, exact), those whose
    // range the draw straddles (within the tolerance), the draws drawn in GX's eye space (`eye`); lit draws whose
    // normals Direct3D does not make unit (NORMALIZENORMALS off) while the world-view scales them (GX does: the
    // difference GX's lights have always had)
    uint32_t pl_draws, pl_lights, pl_dropped, pl_straddle, pl_eye, ff_unnormal;
    // (xi W7-1, pointvtx, prolitlog) draws GX's by the vertices' distance (pointvtx 1); in the dry check (2): draws it
    // would take, their vertices and those whose attenuation sum the processor found 0 (must stay 0)
    uint32_t pv_draws, pv_dry_draws, pv_dry_verts, pv_dry_bad;
    // (prolitlog) the processor-lit draws by reason: the microseconds lighting took; the point lights of the point-atten
    // draws, those whose box held the light (dmin 0), whose nearest vertex was clear of it (den above 1e-6) and not, the
    // least distance to a vertex; bright-inexact's vertices and those with a colour component clamped at 1; the lit
    // inputs' repeats from one frame to the next (draws seen, kept: all, the view alone changed, the lights, the vertices)
    uint32_t ff_cpu_why_us[WL_D3D8_FFWHY_COUNT];
    uint32_t pa_lights, pa_box0, pa_vtx_clear, pa_vtx_bad, bi_verts, bi_clamped;
    float pa_vmin;
    uint32_t rp_draws, rp_same, rp_view, rp_lights, rp_verts, rp_new;
    // ... (lightbound) vcolit's draws at half that the loose bound of the lights' sum (every N.L 1) would have refused
    // or left at full, and (lhtol) those at half within the tolerance rather than exact
    uint32_t lh_bound_draws, lh_tol_draws;
    // ... (matwords) GX-lit draws of the material's colours sent as words (colour 0 the register's)
    uint32_t mat_words;
    // (xi brightvtx, 2026-11-25; written for the port: docs/wii.md "LOD at the game's pick, and the bright strips by their
    // vertices") vcolit's draws past lightheadroom's bound (bright-inexact: colour 0's most times the lights' bound B past
    // 1) that the vertices' own lit values took at half (no vertex's Mv S past 1, no S past 2: wl_d3d8_set_brightvtx 1),
    // their vertices; those the vertices kept the processor's (a vertex past); (2, the dry check) those it would take and
    // their vertices, the vertices among those the processor then lit past 1 (or S past 2: must stay 0), and the external
    // begins whose verdict from the caller's arrays was not the one from the vertices fetched for the same draw (0)
    uint32_t bv_draws, bv_vertices, bv_kept, bv_dry_draws, bv_dry_vertices, bv_dry_bad, bv_dry_differ;
    uint32_t bv_walks; // ... the verdicts walked over the vertices (the rest found kept for the arrays, lights and view)
    // (xi vbcroom, 2026-11-23: wl_d3d8_set_vbcache_entries, wl_d3d8_set_vbcdyn_old, wl_d3d8_set_dyntrans_old) the asked
    // draws vbcache.c did not draw from their buffer's arrays, by why (WL_D3D8_VBCMISS_*), and of them those the
    // frame's arrays drew (dynarrays); the arrays not made for want of room, by why (WL_D3D8_VBCNOMEM_*); of
    // vbc_slots_full, those whose least recently looked at entry was looked at in this frame (the rest: the frame
    // before); finds of an entry left alone a while (found written VBC_STALE_MAX times, not watched, refused);
    // the entries live and had (gauges); the frame's arrays' draws whose block was given back after the draw
    // (dyntrans) and its KB; of dyn_nomem, those with no ring had (the rest: its next piece GX's still)
    uint32_t vbc_miss[WL_D3D8_VBCMISS_COUNT], dyn_why[WL_D3D8_VBCMISS_COUNT];
    uint32_t vbc_nomem_why[WL_D3D8_VBCNOMEM_COUNT];
    uint32_t vbc_slots_now, vbc_stale_skips, vbc_live, vbc_entries;
    uint32_t dyn_back, dyn_back_kb, dyn_noring;
    // ... (the reviews) of vbc_miss[SLOTS], those with no entry to give up at all (every one the draw's: the rest are
    // vbc_slots_full); the watches not armed (a buffer the write watch does not follow, a dynamic one: its entry left
    // alone, then found written, never drawn from its arrays); the entries given up for a new buffer's (churn: a
    // buffer written at a new place every frame is first seen every frame)
    uint32_t vbc_slots_none, vbc_unwatched, vbc_replaced;
    // ... (dyntrans) the frame's arrays' blocks not written back at their make that GX read after all (the gather not
    // made: written back then, d3d8_vbcache_dyn_commit, and kept)
    uint32_t dyn_late_commits;
    // (xi gxchars, 2026-11-23) external draws (wl_d3d8_external_begin below): those begun, their indices sent, the
    // display lists recorded and called for them, the primitives sent from the processor instead (no list, a list of
    // another layout's shape, or a gathered draw: ext_gathered), and the draws refused by the reason
    // (WL_D3D8_EXT_*: ext_refused[0] unused)
    uint32_t ext_draws, ext_indices, ext_lists_made, ext_list_calls, ext_sent, ext_gathered;
    uint32_t ext_refused[WL_D3D8_EXT_WHY_COUNT];
    // (xi gxzone, 2026-11-23) of the external draws, those begun direct (WlD3d8External.direct), their lists of vertices
    // inline recorded (also in ext_lists_made) and their vertices sent at once instead (also in ext_sent)
    uint32_t ext_direct, ext_direct_lists, ext_direct_sent;
    // (xi crowdtex, 2026-11-24) draws drawn without a texture they had set for want of room: a stage it reads whose
    // copy the device could not make for want of memory (texture.c d3d8_texture NULL; not a format, size or memory the
    // device refuses on purpose, counted elsewhere: unsupported_*), counted once a draw;
    // the device's shadows of GX's lighting, material and TEV forgotten (wl_d3d8_forget_draw_state); textures made into
    // the overflow (wl_d3d8_set_texevict) and given back from it at a present (not drawn in that frame or the one before)
    uint32_t tex_missing, state_forgets, tex_overflow_made, tex_overflow_freed;
    // (xi zone Z3, 2026-11-24) of the external draws, those run again (wl_d3d8_external_again: also in ext_draws and
    // ext_direct), of them with a texture set to another, and the runs refused by the reason (WL_D3D8_Z3_*); the runs that
    // sent the fog's planes (a rounding of the world moved them); the begins that kept a record for a run (Z3 enabled,
    // a direct draw: wl_d3d8_external_again_enable)
    uint32_t ext_again, ext_again_tex;
    uint32_t ext_again_refused[8];
    uint32_t ext_again_fog, ext_again_noted;
    // (xi upwriter, W5-2) UP draws written as words straight from the caller's bytes (draw.c up_emit), the draws, their
    // vertices, and of them the pre-transformed ones (XYZRHW; the rest the transform unit's); the draws that were set up
    // for it and went the old way after all because the program the state makes is not one it takes (upw_late); and the
    // UP draws it asked of and refused, by the first reason (WL_D3D8_UPW_*, [0] unused)
    uint32_t upw_draws, upw_vertices, upw_rhw, upw_late;
    uint32_t upw_refused[8];
    uint32_t prelit_draws, prelit_vertices, prelit_dry_draws, prelit_bad_vertices;
    // (xi shadowz1, 2026-11-25) within a direct draw, the worlds given (wl_d3d8_external_world) and the cullings changed
    // (wl_d3d8_external_cull)
    uint32_t ext_world, ext_culls;
} WlD3d8DrawStats;
enum { WL_D3D8_UPW_PRIM = 1, WL_D3D8_UPW_FORMAT, WL_D3D8_UPW_STATE, WL_D3D8_UPW_MEMORY, WL_D3D8_UPW_FLAT, WL_D3D8_UPW_COUNT };
void wl_d3d8_draw_stats(const WlD3d8Device *dev, WlD3d8DrawStats *out);
// Whether each draw's TEV program is kept by the state it was made from, found again for a draw of the same state,
// and sent to GX as the changes from what GX holds (on, the default), or made and sent whole at every draw (off: the
// way before; the title switch "d3d8stateold", WL_XB_D3D8STATEOLD=1 on the host: wl_d3d8_state_old)
void wl_d3d8_set_state_cache(WlD3d8Device *dev, bool on);
// (xi colourinst, 2026-11-24: a diagnostic for the crowd's colours, docs/wii.md) noplane: a DXT3/5 texture's alpha plane
// (the I4 map s + 4 read into REG0's alpha by a stage of its own) left out of the programs made from now on, its alpha
// read as the colour map's own (CMPR: 255, so a cutout draws opaque) and the colour as ever. Programs kept before are
// found again by their state, which does not say this, so turn the state cache off while it is on. Every device's; off
// by default (nothing changes).
void wl_d3d8_set_noplane(bool on);
bool wl_d3d8_noplane(void);
// At boot, before the title makes its device: the devices made after it start with the state cache off (the guest's
// wl_d3d8_guest_state_old)
void wl_d3d8_state_old(void);
// At boot, before the title makes its device: every texture's bind and every kept program's apply sent at each draw,
// as before, where the default sends neither when GX holds it already from the same device's last (gx_shadow.h's
// generations; the title switch "d3d8combine2old", WL_XB_D3D8COMBINE2OLD=1 on the host: the guest's
// wl_d3d8_guest_combine2_old)
void wl_d3d8_combine2_old(void);
// At boot, before the title makes its device: a stage's texture found by one hint or the whole cache and a render
// target's by each target's record, as before (the title switch
// "d3d8psh3old", WL_XB_D3D8PSH3OLD=1 on the host: the guest's wl_d3d8_guest_psh3_old)
void wl_d3d8_psh3_old(void);

// The device's memory (memory.c): the arena WlD3d8Config.arena gave it (all 0 without one: the heap's).
typedef struct WlD3d8MemoryStats {
    uint32_t arena_bytes;      // the arena's usable bytes
    uint32_t used, peak;       // bytes given out now, and at most
    uint32_t largest_free;     // the largest piece free
    uint32_t pieces;           // pieces given out (textures' copies, targets, the park, scratch)
    uint32_t evicted;          // textures given back for room (WlD3d8DrawStats.textures_evicted)
    uint32_t evicted_live;     // ... of those, ones the frame had drawn (the arena too small for a frame's)
    uint32_t failed;           // asks that found no room with every texture it could give back gone
    // Pieces GX may still read (a texture's copy made again or given back, a target's picture) are kept until GX is
    // past the draws sent before them (a draw-sync token: wl_gx_fence), then given back (GX.pdf 13.6 p145)
    uint32_t retired_now, retired_bytes; // kept now, and their bytes
    uint32_t retired, retired_peak, retired_peak_bytes; // kept in all, at most at once (pieces, bytes)
    uint32_t retire_waits;     // waits for GX an ask for room made (none was free, some were kept)
    uint32_t retire_kept;      // pieces kept for good: GX's wait for them failed (a hang) with no room to keep them
    // A texture's copy made again is not given an address one of the copies made again had in the last frames
    // (d3d8_mem_old_copy): pieces passed over for another, and asks that found no other free (the old address taken)
    uint32_t readdressed, readdress_kept;
    // (xi crowdtex, wl_d3d8_set_texevict) the overflow's bytes held now and at most, its bound, and the asks it refused
    // (the bound reached, or its table of pieces full); those refused for the heap's room (under the floor of
    // wl_d3d8_set_texevict_room, its floor here; 0: none asked), and its bytes kept for good after a retire's wait failed
    uint32_t overflow_bytes, overflow_peak, overflow_cap, overflow_refused;
    uint32_t overflow_refused_room, overflow_floor, overflow_lost;
    // textures whose copy is the only one (WlD3d8Memory.hold), and their pieces' bytes
    uint32_t held, held_bytes;
} WlD3d8MemoryStats;
void wl_d3d8_memory_stats(const WlD3d8Device *dev, WlD3d8MemoryStats *out);

// (xi texfirst S0, 2026-11-23) The textures held and the arena's pieces at a moment, for the log: the live textures by
// their GX copy (CMPR_I4: a DXT3/5's, its colour's KB here and its alpha plane's in i4_kb), DXT3/5 textures whose
// alpha is one value (alpha_const; alpha_const_i4_kb: the KB their own planes hold; of them alpha_none drawn with no
// plane, alpha 0xF, and alpha_tile with the device's shared tile), duplicates (entries whose bytes' hash, format and
// size equal an earlier entry's) and their KB, and the arena's KB by owner. With wl_d3d8_set_texcensus on, each
// A8R8G8B8 texture made is measured too: its colours (16 or fewer, 256 or fewer, more) and its alpha (all 0xFF, each
// one of RGB5A3's eight values, other), counted in rgba8_colours and rgba8_alpha (D3D8_CENSUS_ALPHA_*), and apart
// those whose every texel is grey, R = G = B (rgba8_grey; of them rgba8_grey_ff with alpha all 0xFF: I8 holds them
// exactly, IA8 the others). With wl_d3d8_set_dxtalpha_old on, the DXT3/5 of one alpha value are looked for only with
// wl_d3d8_set_texcensus on (alpha_const 0 otherwise: the makes cost what they did before).
enum {
    WL_D3D8_TC_RGBA8, WL_D3D8_TC_RGB565, WL_D3D8_TC_RGB5A3, WL_D3D8_TC_I8, WL_D3D8_TC_IA8, WL_D3D8_TC_I4,
    WL_D3D8_TC_IA4, WL_D3D8_TC_CMPR, WL_D3D8_TC_CMPR_I4, WL_D3D8_TC_C8, WL_D3D8_TC_OTHER, WL_D3D8_TC_COUNT
};
// the arena's owners (memory.c's pieces): textures' copies and alpha planes, TLUTs, render targets' pictures, the
// back buffer's park, the vertex arrays' region and their lent pieces, scratch (draws', conversions')
enum {
    WL_D3D8_OWNER_TEXTURE, WL_D3D8_OWNER_TLUT, WL_D3D8_OWNER_TARGET, WL_D3D8_OWNER_PARK, WL_D3D8_OWNER_ARRAYS,
    WL_D3D8_OWNER_LENT, WL_D3D8_OWNER_SCRATCH, WL_D3D8_OWNER_COUNT
};
typedef struct WlD3d8TexCensus {
    uint32_t live, live_kb;                                  // textures with a copy, and their KB (planes, TLUTs too)
    uint32_t count[WL_D3D8_TC_COUNT], kb[WL_D3D8_TC_COUNT];  // ... by their copy's GX format
    uint32_t i4_kb;                                          // DXT3/5's own alpha planes
    uint32_t alpha_const, alpha_const_i4_kb, alpha_none, alpha_tile;
    uint32_t rgba8_measured, rgba8_colours[3], rgba8_alpha[3], rgba8_grey, rgba8_grey_ff;
    uint32_t dup, dup_kb;
    uint32_t owner_kb[WL_D3D8_OWNER_COUNT];
    uint32_t retired_kb;                                     // of the arena's, pieces kept until GX is past them
} WlD3d8TexCensus;
void wl_d3d8_texture_census(const WlD3d8Device *dev, WlD3d8TexCensus *out);
// Every device's: A8R8G8B8 textures measured at their make (colours and alpha classes, about 1 ms a 256 x 256 on the
// console), off by default (FFXI_GX_TEXCENSUS=1)
void wl_d3d8_set_texcensus(bool on);
// (xi texfirst S2) Every device's: a DXT3 or DXT5 texture whose alpha is one value in every texel drawn with no alpha
// plane (the value 0xF: CMPR's own alpha, 255) or with the device's shared 8x8 tile of the value, not an I4 plane of its
// size (the default); true (the switch FFXI_GX_DXTALPHAOLD): a plane for each, as before. Takes effect at the next
// make: clear the cache (wl_d3d8_clear_textures) to have every texture made again in the chosen form.
void wl_d3d8_set_dxtalpha_old(bool on);
// The textures' copies given back (GX waited for first), each made again at its next use
void wl_d3d8_clear_textures(WlD3d8Device *dev);
// (xi colourinst, 2026-11-24: a diagnostic) texverify: a texture found in the cache whose bytes the write watch says
// were not written (no check due) has them hashed anyway and compared with the hash its copy was made from; a difference
// is logged (its key, address, size, format and the frame), and so is a copy taken over by another header of the same
// bytes (texmem's twin, both keys): 16 lines at most in a run, the rest counted (wl_d3d8_texverify_counts). The copy
// is used as before either way. Every device's; off by default (nothing hashed).
void wl_d3d8_set_texverify(bool on);
// textures hashed, differences found, twins re-keyed, GX copies found changed since the start. (After review) a texture
// is verified once a frame, and its GX copy (colour map and alpha plane) is hashed too, against its hash at the make
// (or at its first verify when the switch was turned on after it): a copy written over or shared is counted in
// `copies` and logged among the 16 lines
void wl_d3d8_texverify_counts(uint32_t *hashed, uint32_t *differ, uint32_t *twins, uint32_t *copies);
// (xi texfirst S1) Every device's: the back buffer's depth parked for a render target only when a draw or clear writes
// depth into the target (gx_target.h wl_gx_target_set_lazy_depth; the device asks wl_gx_target_depth_write first), the
// default; true (the switch FFXI_GX_LAZYDEPTHOLD): parked with the colour at every park, as before.
void wl_d3d8_set_lazydepth_old(bool on);
// (xi targets P0, 2026-11-23) The render targets' slots at a moment, for the log: each slot's colour surface (data_va 0:
// the slot is empty), its size and format word, the KB its picture holds in the arena (0: none, a target the EFB only
// draws), whether its memory was taken and at which frame, whether it has the EFB now (owner) or is the surface drawn
// into (current), and since the slot was made its draws, clears, samplings (its picture found for a texture stage),
// resolves (and their bytes), reloads (targetreload's quads) and draws that wrote depth while the back buffer was
// parked. The counts only grow while a slot keeps its surface: a caller's window is the difference of two calls.
enum { WL_D3D8_TARGET_SLOTS = 16 };
typedef struct WlD3d8TargetCensus {
    uint32_t data_va, format;
    uint16_t width, height;
    uint32_t kb;
    bool taken, owner, current;
    uint32_t taken_frame;
    uint32_t draws, clears, samples, resolves, reloads, zwrites;
    uint64_t resolve_bytes;
    uint32_t sides; // (xi shadow) its takings of the EFB beside the owner (wl_d3d8_set_side_targets)
    bool no_side;   // ...kept from the side for good (drawn there with depth)
} WlD3d8TargetCensus;
// Fills out[0 .. max) (at most WL_D3D8_TARGET_SLOTS) and returns how many it filled.
unsigned wl_d3d8_target_census(const WlD3d8Device *dev, WlD3d8TargetCensus *out, unsigned max);
// (xi texfirst S7a) Every device's: at each present, once the frame is sent, textures the frame did not draw are given
// back until the largest free piece of the arena is at least `kb` (default 256; 0: nothing given back there, as before),
// so that the next frame's makes find room without waiting for GX mid-frame (WlD3d8DrawStats.textures_reserved).
void wl_d3d8_set_texreserve_kb(uint32_t kb);
// (xi crowdtex, 2026-11-24; docs/wii.md "Crowd colours and textures kept") Every device's, off by default (the way
// before): `on`, a texture drawn in this frame or the one before is never given back for room (texture.c evict_room,
// d3d8_textures_evict; the PS2 double-buffers its packets, each frame's textures are its own until it is drawn), and a
// copy that then finds no room in the arena is made in an overflow taken from the heap (MEM2 on the Wii), at most
// `over_kb` KB in all (0: none), each piece retired and given back as an arena's is. At each present the overflow's
// textures not drawn in that frame or the one before are given back (WlD3d8DrawStats.tex_overflow_freed). With the
// overflow full too, the frame's own textures may go for room as before, rather than a draw without its texture.
// No effect while everything fits: nothing is given back for room then, either way. The keep applies to a texture's
// copy alone (and the reserve at a present): render targets, the park, scratch, cube and volume makes ask as before.
// Turned off (or `over_kb` made smaller), the overflow's textures (all, or the least recently drawn past the bound) are
// given back at the next present, so that the old path is the old path again within a run.
void wl_d3d8_set_texevict(bool on, uint32_t over_kb);
bool wl_d3d8_texevict(void);
// (xi crowdtex) The heap's room asked before each overflow piece (`room`: the bytes the heap can still take, the Wii's
// MEM2 past the heap; NULL: not asked, the default), a piece refused unless `floor_kb` KB and its own bytes are left:
// the overflow never takes the host's last memory (WlD3d8MemoryStats.overflow_refused_room). Every device's.
void wl_d3d8_set_texevict_room(uint32_t (*room)(void), uint32_t floor_kb);
// (xi crowdtex) Every shadow that lets a draw skip what GX is thought to hold forgotten, so that the next draw sends its
// whole state whatever GX holds: the PS2's group packet, complete for its CALL (MakeGroupPacket). Forgotten: the
// lighting (the lights, ambient, material, channels) and the layout (wl_gx_direct_forget_lighting); the position, normal,
// skinning and sphere-map matrices (wl_gx_direct_forget_matrices); the TEV with its konst, preloads and swaps, the raster
// setters and the texture maps' binds, the device's too (wl_gx_invalidate_shadow, the maps' generation moved on); the
// TLUT slots (wl_gx_shadow_tlut_forget: palettes loaded again); the device's last applied program. With `caches`, GX's
// own caches emptied too: its texture cache (TMEM, wl_gx_direct_texture_invalidate) and its vertex cache
// (wl_gx_direct_arrays_changed). Not covered: what no shadow skips (an XF flush GX may need; the hardware's ordering).
// Between draws only (an immediate batch's pending draws drawn first). Counted in WlD3d8DrawStats.state_forgets.
void wl_d3d8_forget_draw_state(WlD3d8Device *dev, bool caches);
// (xi texfirst S3) Every device's: the texture cache's entries in use, 16 to 512 (0: 512, the default; 256 the way
// before, with 512 hint buckets), and the hint buckets twice that (a power of 2). Applied by each device at its next
// present, entries past a smaller size given back then (the switch FFXI_GX_TEXCACHE / step texcache).
void wl_d3d8_set_texcache(uint32_t entries);
// The PS2 2004 client's compaction rules for the textures' arena, every device's: a pass at each present while the
// largest free piece is at most compact_kb (0: never), bounded by budget_us; under alert_kb the alert is up, GX is
// waited for and the whole arena is done. Defaults 1536, 1024 and 500.
void wl_d3d8_set_compact(uint32_t compact_kb, uint32_t alert_kb, uint32_t budget_us);
// Whether the textures' arena was under the alert at the last present (its largest free piece under alert_kb).
bool wl_d3d8_memory_alert(const WlD3d8Device *dev);
// Whether the memory GX may still read is retired until GX is past it (on, the default) or GX is waited for before
// it is given back (off: the way before; the title switch "d3d8retireold", WL_XB_D3D8RETIREOLD=1 on the host)
void wl_d3d8_set_retire(WlD3d8Device *dev, bool on);
// Whether a texture's copy made again (its bytes changed: the test title's font cache) is kept from the addresses its earlier
// copies had for a while (on, the default) or may be given one at once (off: the way before; the title switch
// "d3d8sameaddr", WL_XB_D3D8SAMEADDR=1 on the host). An emulator's texture cache that knows a texture by its address
// and a sample of its texels (Dolphin's by default: 128 eight-byte words) took a copy back at an earlier copy's address
// for that copy when the glyphs written between them missed the samples ("Re ei e" for "Reveille")
void wl_d3d8_set_new_address(WlD3d8Device *dev, bool on);
// Whether every device's draws fetch each vertex element by element and send each GX vertex from a cleared structure
// (on: the way before; the title switch "d3d8fetchold", WL_XB_D3D8FETCHOLD=1 on the host) or (off, the default) fetch
// a draw's vertices at once, each element's bytes checked as one range and converted by a loop of its type (spread
// indices each distinct one once), and send GX's vertices as words made once a vertex (WlD3d8DrawStats.fetch_ranged, emit_words). The pictures are the same.
void wl_d3d8_set_fetch_old(bool on);
// Whether every device's immediate-mode draws (Begin, SetVertexData*, End) are each drawn at their End, every
// register's current value kept with each vertex (on: the way before; the title switch "d3d8batchold",
// WL_XB_D3D8BATCHOLD=1 on the host) or (off, the default) gathered with only the registers their state reads,
// consecutive ones drawn through the processor with no change of state between them drawn as one GX draw
// (WlD3d8DrawStats.batch_*). The pictures are the same.
void wl_d3d8_set_batch_old(bool on);
// Whether every device's draws take their 16-bit indices and their vertices' elements the way before (on: the title
// switch "d3d8drawold", WL_XB_D3D8DRAWOLD=1 on the host: the indices read into 32-bit ones, scanned, made references
// and copied into the primitives; integers made floats through a double) or (off, the default) the indices read once
// straight into the primitives' references with their range, the integers made floats through their bits
// (WlD3d8DrawStats.index_*). The pictures are the same.
void wl_d3d8_set_draw_old(bool on);
// The immediate-mode draws gathered so far drawn: the guest's bridge calls it before a function that may write memory
// they read or read what they draw into (a Lock, a fence, IsBusy, a Register); the device's own functions call it
// before anything that changes what they draw with.
void wl_d3d8_batch_flush(WlD3d8Device *dev);
// Vertex buffers converted once into GX's arrays and drawn by index (vbcache.c), at most `kb` KB of the device's
// memory (1024 KB by default, at most the vertex arena); 0: off, the way before (the title switch "d3d8vbcacheold",
// WL_XB_D3D8VBCACHEOLD=1 on the host; the budget "d3d8vbcachekb" holding a number, WL_XB_D3D8VBCACHEKB=N)
void wl_d3d8_set_vbcache(WlD3d8Device *dev, uint32_t kb);
// (xi vbcroom, 2026-11-23) the vertex buffers' arrays' entries: one a distinct draw of a buffer (its first vertex,
// vertex count, elements), each ~0.5 KB of the heap, with half as many buckets, twice as many columns past 512 and
// a ring of pieces given up half the columns'. 0: the default, D3D8_VBC_ENTRIES (2048); 64 to 8192; 512 the tables
// of before, to the entry. A change gives the cache's arrays up (as wl_d3d8_set_vbcache), made again at the next
// ask. Where the memory is not had, 512 (logged). The Markets' crowd of 30 asks ~1,200-1,300 draws a frame of more
// buffers than 512 entries held: the later ones, the characters', found no entry ("slots full") and were fetched.
void wl_d3d8_set_vbcache_entries(WlD3d8Device *dev, uint32_t n);
// (xi vbcdyn, 2026-11-23) every asked fixed-function draw the buffer's arrays do not give (no entry, first seen, left
// alone, no room: WlD3d8DrawStats.vbc_miss) drawn from arrays made for the frame (dynarrays: the same words, from the
// guest's bytes as they are), not only a buffer the watch found written. true (every device's; the title switch
// "d3d8vbcdynold"): a buffer found written alone, the others fetched and sent as before.
void wl_d3d8_set_vbcdyn_old(bool on);
// (xi dyntrans, 2026-11-23) a GX-lit draw of the frame's arrays whose words dynlit gathers into the FIFO: its block
// not written back from the data cache, and given back to the ring after the draw (GX reads none of it), so the
// ring holds only blocks GX reads. true (every device's; "d3d8dyntransold"): every block written back and kept until
// GX is past its frame, as before.
void wl_d3d8_set_dyntrans_old(bool on);
// At boot, before the title makes its device: whether the devices made after it end each frame with a wait for GX to
// finish it (true: the way before; the title switch "d3d8overlapold", WL_XB_D3D8OVERLAPOLD=1 on the host) or (false,
// the default) go on with the next frame while GX draws this one, waiting only for the frame before it
// (wl_gx_set_frame_overlap, as xbox/gpu's translation does: GX.pdf 13.7.2 p148). Memory GX reads by address is never
// given back before GX is past the draws that read it, whichever frame they were in: a texture's copies and a target's
// picture are retired behind a draw-sync token (memory.c), the vertex buffers' arrays until GX has finished the frame
// that last drew from them (vbcache.c); read-backs and screenshots wait for all of GX. The host's GX is done at each
// command: its pictures and its game are the same either way. Set at each present.
void wl_d3d8_set_overlap_old(bool old);

// Where the device waits, a diagnostic: each site's waits and their time (wl_platform_time_us around the wait alone:
// a fence already passed is not timed nor counted). The device logs them every 300 presents (a warning: each site's
// waits since the line before, their time in ms and the longest yet).
typedef enum {
    WL_D3D8_WAIT_END_FRAME, // wl_gx_end_frame at a present: GX's frame (no overlap) or the one before it, a free XFB
    WL_D3D8_WAIT_RETIRE,    // memory.c: the retired pieces' ring full, its oldest waited for
    WL_D3D8_WAIT_ROOM,      // memory.c: an ask with no room: GX waited for, everything retired given back
    WL_D3D8_WAIT_TEXTURE,   // texture.c: a copy given back or made again the way before the retire; textures cleared
    WL_D3D8_WAIT_TARGET,    // target.c: a target made again or forgotten the way before the retire
    WL_D3D8_WAIT_READ_BACK, // target.c: a target's picture read back into the guest's memory
    WL_D3D8_WAIT_VBCACHE,   // vbcache.c: the ring of arrays given up full; the vertex arena written again
    WL_D3D8_WAIT_SHOT,      // device.c: a screenshot read (wl_d3d8_read_frame); the device destroyed
    WL_D3D8_WAIT_VBLANK,    // the guest's BlockUntilVerticalBlank (wl_d3d8_wait_note)
    WL_D3D8_WAIT_SITES
} WlD3d8WaitSite;
typedef struct WlD3d8WaitStats {
    uint32_t count[WL_D3D8_WAIT_SITES];
    uint64_t us[WL_D3D8_WAIT_SITES];
    uint32_t max_us[WL_D3D8_WAIT_SITES]; // the longest one
} WlD3d8WaitStats;
void wl_d3d8_wait_stats(const WlD3d8Device *dev, WlD3d8WaitStats *out);
// A wait at `site` that began at `t0_us` (wl_platform_time_us) and ends now, counted (the guest's own waits)
void wl_d3d8_wait_note(WlD3d8Device *dev, WlD3d8WaitSite site, uint64_t t0_us);
// The site's name in the log (a short word)
const char *wl_d3d8_wait_name(WlD3d8WaitSite site);
// The default (false): the processor's orthographic draws with no vertex behind the eye send their strips and fans as
// they are (not made lists, nothing looked at to cull), every w the same is seen without a division at each vertex
// (WlD3d8DrawStats.self_*), and a depth bias of 0 is not taken from each vertex. true (every device's; the title
// switch "d3d8drawselfold", WL_XB_D3D8DRAWSELFOLD=1 on the host): the way before. The pictures are the same.
void wl_d3d8_set_drawself_old(bool on);
// A vertex buffer's converted inputs (its packed normals', normalized shorts', bytes' and colours' floats) kept across
// draws (fetchcache.c), at most `kb` KB of the heap (512 KB by default) had at the first entry made: a draw of the
// same vertices, unchanged (the write watch, a Lock), copies them instead of converting again. 0: off, the way before
// (the title switch "d3d8fetchcacheold", WL_XB_D3D8FETCHCACHEOLD=1 on the host; the budget "d3d8fetchcachekb" holding
// a number, WL_XB_D3D8FETCHCACHEKB=N). The inputs are the same to the bit.
void wl_d3d8_set_fetchcache(WlD3d8Device *dev, uint32_t kb);
// The default (false): two texture headers of the same bytes, format, size and palette share one GX copy (texture.c;
// the copy the same either way). true (every device's; the title switch "d3d8texmemold", WL_XB_D3D8TEXMEMOLD=1 on the
// host): each header's a copy of its own, as before.
void wl_d3d8_set_texmem_old(bool on);

// drawoh2 (wave fps9): a draw's words sent by reference (no list of their addresses made first), its references made
// relative only where the vertices' numbers are needed, and program.c's per-vertex loops with their choices made once
// a draw (the switch "d3d8drawoh2old", WL_XB_D3D8DRAWOH2OLD=1 on the host: as before; GX is sent the same either way).
void wl_d3d8_set_drawoh2_old(bool on);
// vbmem (wave fps9): the vertex arrays (vbcache.c) and the kept inputs (fetchcache.c) given room beyond their budgets
// out of the arena's free memory while the textures leave it (a piece each, lent at a frame short of room, given back
// before any texture is: memory.c), and their least recently drawn found without a scan. true (every device's; the
// title switch "d3d8vbmemold", WL_XB_D3D8VBMEMOLD=1 on the host): their budgets alone and the scans, as before.
void wl_d3d8_set_vbmem_old(bool on);
// (xi, 2026-11-23: wii/xiwl/README.md, "Local changes") scratch2: a fixed-function draw the arrays may give (ffarrays)
// takes the inputs' and vertices' scratch (256 + 56 bytes a vertex, from the arena's top: room a texture would have) only
// when its vertices are fetched after all, not before the arrays are asked; and a present gives a large inputs' or
// vertices' scratch back only once none was needed for D3D8_SCRATCH_IDLE_FRAMES frames, or when it is more than twice
// the largest those frames needed (else at every present, to be taken again at the next frame's big draw, textures given
// back for it; every other scratch buffer still at every present). true (every device's): both as before
// ("d3d8scratchold").
void wl_d3d8_set_scratch_old(bool on);
// (xi, 2026-11-23) arrayskeep: the vertex arrays' region (taken from the arena) and their lent piece are not given back
// for a texture's room while the arrays served at least `pct` percent of the draws that asked for them over the last
// D3D8_SERVE_FRAMES frames (the ask for room then fails, as it would with the arrays in a region of their own,
// WlD3d8Config.vertex_arena); given back, the region was seldom had again in a full arena, and every such draw was the
// processor's from then on. Not for a draw's scratch (a fetched draw without it is not drawn at all), and only a while:
// past D3D8_KEEP_REFUSALS asks refused in a window, or asks refused in more than D3D8_KEEP_REFUSE_RUN frames in a row (a
// frame's textures that do not fit beside the region), given back as before. 30 by default; 0 (every device's): given
// back first, as before ("d3d8arrayskeepold").
void wl_d3d8_set_arrays_keep(uint32_t pct);
// combine3 (wave fps11): a draw's textures looked up for the stages its TEV program reads alone (half of the test title's bound
// stages are not read), its state's key made in one pass, the programs' caches made with the device instead of at the
// first draws of a level (970 KB of the heap), a bind's memo turned away at the first word that differs, and GX's maps
// looked through by their image's address first (gx_shadow.h). The same programs, binds and pictures. true (devices
// made after; the title switch "d3d8combine3old", WL_XB_D3D8COMBINE3OLD=1 on the host): every stage looked up, as before.
void wl_d3d8_set_combine3_old(bool on);
// fetch3 (wave fps11): a draw's vertex fetch cheaper, the inputs the same to the bit: every type converted by a loop of its
// own (PBYTE3, SHORT1 and the rarer ones no longer through a switch at each vertex), the kept conversions found and
// copied with less work a draw, and their block made with the device. true (every device's; the title switch
// "d3d8fetch3old", WL_XB_D3D8FETCH3OLD=1 on the host): the fetch and the kept conversions as before.
void wl_d3d8_set_fetch3_old(bool on);
// dlist (wave fps11): a draw from the vertex buffers' arrays (rigid or skinned) recorded once as a GX display list and
// called after while its indices, layout and words are unchanged (dlist.c): GX reads its primitives by DMA, the
// processor neither reads its indices nor writes its vertices' bytes. GX draws the same primitives. true (every
// device's; the title switch "d3d8dlistold", WL_XB_D3D8DLISTOLD=1 on the host): every draw's indices read and its
// primitives sent through the FIFO, as before.
void wl_d3d8_set_dlist_old(bool on);
// psqfetch (wave fps11): on the console the integer vertex types (D3DCOLOR, PBYTE, SHORT, NORMSHORT) converted by the
// paired singles' quantized loads through GQR6 (u8), with no integer stored and loaded back as a float; the same floats
// to the bit. true (every device's; the title switch "d3d8psqold", WL_XB_D3D8PSQOLD=1 on the host, where C is the only
// way and nothing changes): by C, as before.
void wl_d3d8_set_psq_old(bool on);
// fetchexp (wave fps12): the floats and NORMPACKED3 of vertices in sequence converted two vertices a turn (vertex.c)
// and a kept draw's conversions copied likewise (fetchcache.c), the same inputs to the bit. true (every device's; the
// title switch "d3d8fetchexpold", WL_XB_D3D8FETCHEXPOLD=1 on the host): as before.
void wl_d3d8_set_fetchexp_old(bool on);
// drawoh3 (wave fps12): the work of a draw that an earlier one already did not done again: no scratch cleared that
// the draw does not read, a vertex buffer's key made with one pass over the declaration, the indices read two at a
// time (draw.c, vbcache.c); GX is sent the same. true (every device's; the title switch "d3d8drawoh3old",
// WL_XB_D3D8DRAWOH3OLD=1 on the host): as before.
void wl_d3d8_set_drawoh3_old(bool on);
// A fixed-function shader set (wl_d3d8_set_fvf, or a vertex shader without a program) sets the diffuse and specular
// (and back ones) its declaration does not give to white and black, as the XDK's SetVertexShader does (device.c); on:
// the persistent values SetVertexData left are kept, as before (the title folder's "d3d8ffcolorold"). Every device's.
void wl_d3d8_set_ffcolor_old(bool on);
// Textures given back for room the least recently used first, as before (on), or those that make the piece asked
// for at the least cost (the default: texture.c d3d8_textures_evict_room; the title folder's "d3d8evictroomold").
void wl_d3d8_set_evictroom_old(bool on);
// stencil2 (game-doa3c): a stencil mark (ALWAYS, REPLACE) of a value of several bits is no depth layer, drawn as if its
// test passed (stencil.c). true (every device's; the title switch "d3d8stencil2old", WL_XB_D3D8STENCIL2OLD=1 on the
// host): any value marks, as before.
void wl_d3d8_set_stencil2_old(bool on);
// vbroom (wave fps12): a rigid draw's register words in the vertex buffers' arrays (vbcache.c) kept as columns, each
// shared by every entry whose fetch made the same words (a buffer's passes by other programs), the derived words each
// entry's own. true (every device's; the title switch "d3d8vbroomold", WL_XB_D3D8VBROOMOLD=1 on the host): every
// entry's words its own block, as before.
void wl_d3d8_set_vbroom_old(bool on);
// stencilcount (game-doa3d): a test of stencil bits only INVERT, INCR or DECR wrote (a count: a shadow volume's), and
// a counting draw that writes neither colour nor depth, are not drawn (stencil.c). true (every device's; the title
// switch "d3d8stencilcountold", WL_XB_D3D8STENCILCOUNTOLD=1 on the host): drawn as if their tests passed, as before.
void wl_d3d8_set_stencilcount_old(bool on);
// nulltex (game-mc3c): a fixed-function stage half that reads D3DTA_TEXTURE where the stage has no texture passes
// CURRENT on (stage 0: the diffuse colour), as the XDK's combiners do (combine.c). true (every device's; the title
// switch "d3d8nulltexold", WL_XB_D3D8NULLTEXOLD=1 on the host): the texture read as 1, as before.
void wl_d3d8_set_nulltex_old(bool on);
// parkwhole (game-mc3c): a render target that samples the back buffer while it has GX's EFB is marked, and the back
// buffer is parked whole when it takes the EFB, not only the part it can draw over (target.c). true (every device's;
// the title switch "d3d8parkwholeold", WL_XB_D3D8PARKWHOLEOLD=1 on the host): parked in part, as before.
void wl_d3d8_set_parkwhole_old(bool on);
// efbtarget (game-mc3c): a render target larger than the back buffer that fits the EFB (640 by 528) is drawn and
// copied out within the EFB's room (target.c, gx_target.h wl_gx_target_set_efb_targets). true (every device's; the
// title switch "d3d8efbtargetold", WL_XB_D3D8EFBTARGETOLD=1 on the host): drawn and not copied out, as before.
void wl_d3d8_set_efbtarget_old(bool on);

// A diagnostic: from presented frame `frame` on, the next `draws` draws each logged on one line (the primitive, the
// vertex path, the pixel shader's words, each stage's texture, the first vertex as drawn). 0 draws: off (the
// default; nothing is looked at). A title's run sets it from WL_XB_D3D8_TRACE=<frame>:<draws> (guest/).
void wl_d3d8_trace(WlD3d8Device *dev, uint32_t frame, uint32_t draws);
// ... and the draws numbered first to last of the trace's frame (the trace's numbering) not drawn, to see what they
// add (WL_XB_D3D8_TRACE=<frame>:<draws>:<first>-<last>); last 0: none; first's top bit set: of every frame
// (WL_XB_D3D8_SKIP=<first>-<last>)
void wl_d3d8_trace_skip(WlD3d8Device *dev, uint32_t first, uint32_t last);

// glue4 (wave fps12): a vertex buffer's key compared in place (vbcache.c), the same answer as before. true (every
// device's; the title switch "d3d8glue4old", WL_XB_D3D8GLUE4OLD=1 on the host): by memcmp, as before.
void wl_d3d8_set_glue4_old(bool on);
// stencilcount2 (game-ngb3): a test of counted stencil bits and the layer's bit together reads the count as 0 (EQUAL to
// another count not drawn: NGB's shadow hulls); true (every device's; the title switch "d3d8stencilcount2old",
// WL_XB_D3D8STENCILCOUNT2OLD=1 on the host): the layer's test, as before (stencil.c).
void wl_d3d8_set_stencilcount2_old(bool on);
// targets16 (game-burnout3e): sixteen render targets kept, not eight (Burnout 3's race draws into twelve a frame: a
// cube map's six faces, its 640x480 scene and a blur chain; with eight each was made again every frame, its picture
// gone before it was sampled). true (every device's; the title switch "d3d8targets16old", WL_XB_D3D8TARGETS16OLD=1 on
// the host): eight, as before (target.c).
void wl_d3d8_set_targets16_old(bool on);
// stencilclear (game-ngb4): a draw that writes the depth layer's stencil bit clear (ALWAYS, REPLACE) ends the layer:
// marks and tests of the bit drawn as if they passed (NGB's world marks bit 1 and its characters clear it: the marks in
// the near range hid them); true (every device's; the title switch "d3d8stencilclearold", WL_XB_D3D8STENCILCLEAROLD=1
// on the host): the layer kept, as before (stencil.c).
void wl_d3d8_set_stencilclear_old(bool on);
// targetreload (game-burnout3f): a render target that takes GX's EFB again in a frame, after other surfaces drew over
// part of it, has that part of its picture drawn back from its memory (Burnout 3's lens flare drawn into its scene
// target after the blur chain: a black quarter where the sky was). true (every device's; the title switch
// "d3d8targetreloadold", WL_XB_D3D8TARGETRELOADOLD=1 on the host): nothing drawn back, as before (target.c).
void wl_d3d8_set_targetreload_old(bool on);
// (xi shadow, 2026-11-23) side targets: a render target that takes GX's EFB while another target has it, and fits in the
// EFB's columns right of it (gx_target.h wl_gx_target_set_side), is drawn there, the other kept in the EFB: neither is
// copied out nor drawn back as the game switches between them (FFXI's character shadow drawn chunk by chunk between the
// world's draws: about 45 copies and 43 reloads a frame before), the side's picture copied out when a draw samples it,
// it is read back, another surface takes the EFB, or the frame ends. A target drawn with a depth test or writes, or the
// stencil, is not placed beside (its depth there is not its own); one there that is drawn so is taken to the EFB's
// origin (its picture drawn back) and kept from the side for good, logged once. Off by default (every device's); FFXI's
// front end turns it on (FFXI_GX_SIDEOLD=1 off, as before).
void wl_d3d8_set_side_targets(bool on);


// draw4 (wave fps13): a draw's own work less: a list's primitives behind the eye culled whole, the per-draw counts
// carried only when they reach a thousand, the kept inputs' plan of the last draw looked at first (draw.c, program.c,
// fetchcache.c); GX is sent the same. true (every device's; the title switch "d3d8draw4old", WL_XB_D3D8DRAW4OLD=1 on
// the host): as before.
void wl_d3d8_set_draw4_old(bool on);
// (xi lightcache, CATALOG M1) the lamps' camera-space numbers kept under the light's and the VIEW's generations
// (light.c lamps_of): on = 1 kept, with dry = 1 both ways every lamp of every draw and the Lamp bytes compared (the
// uncached kept); off by default. stats: lamps, kept ones used, bytes that differed.
void wl_d3d8_set_lightcache(bool on, bool dry);
bool wl_d3d8_get_lightcache(void);
void wl_d3d8_lightcache_stats(uint64_t out[3]);
void wl_d3d8_lightcache_reset(void);
// texbind (wave fps13): a colour-indexed texture's bind held while its map and its TLUT slot hold it (its palette known
// by a key, not its bytes: gx_shadow.h wl_gx_shadow_tlut_differs_key), and its sampler from the stage's memo
// (texture.c); GX is sent the same or the same in effect. true (every device's; the title switch "d3d8texbindold",
// WL_XB_D3D8TEXBINDOLD=1 on the host; also wl/platform's wl_gx_direct_texbind_old): as before.
void wl_d3d8_set_texbind_old(bool on);
// gxmat (wave fps13): GX's matrices and projection compared and kept a word at a time where they are given, the display
// lists recorded a store a store, two 64-bit divisions of a hot path avoided (gx_shadow.h's gxmat block, vbcache.c,
// program.c d3d8_skin_sample); GX is sent the same words. true (the title switch "d3d8gxmatold",
// WL_XB_D3D8GXMATOLD=1 on the host): as before.
void wl_d3d8_set_gxmat_old(bool on);
// tev2 (wave fps13): the combiner's program found by a key kept from lookup to lookup (the pixel shader's words a setter
// changed brought in) and the selections a TEV stage does not read made one value in every program (combine.c), so that
// GX is sent less for the same effect. true (every device's; the title switch "d3d8tev2old", WL_XB_D3D8TEV2OLD=1 on the
// host): as before.
void wl_d3d8_set_tev2_old(bool on);
// ffarrays: a fixed-function draw GX's transform unit takes (its position as fetched), unlit or lit by GX's lights, of
// a vertex buffer drawn before drawn from arrays made once (vbcache.c) and its indices as a display list (dlist.c), as
// a vertex program's: GX reads each vertex's position, normal, colours and coordinates at its index, a stage's texture
// transform and a linear texture's scale its texgen matrix (within a rounding; without them to the bit). true (every
// device's; the title switch "d3d8ffarraysold", WL_XB_D3D8FFARRAYSOLD=1 on the host): every such vertex fetched, made
// and sent, as before.
void wl_d3d8_set_ffarrays_old(bool on);
// lightclamp (opt-in, off by default): GX lights a draw whose light colour has a component over 1 (an overbright light)
// that lightheadroom cannot give exactly (or every one, with the switch d3d8lightheadroomold), clamped to 1 and at full,
// rather than leave its lighting to the processor; approximate in that component (light.c gx_lights).
void wl_d3d8_set_light_clamp(bool on);
// fetchlive: a fixed-function draw's fetch fills and converts the registers its state reads alone (light.c d3d8_ff_live:
// the position, colour 0, the normal when lit or a coordinate is generated from it, the blend weights with VERTEXBLEND,
// colour 1 when sent, the sets of the stages whose coordinates are made), not every register the fixed function may read
// (D3D8_FF_INPUTS: the blend weights, normal, both colours and four sets at every vertex); GX is sent the same. true
// (every device's; the title switch "d3d8fetchliveold", WL_XB_D3D8FETCHLIVEOLD=1 on the host): D3D8_FF_INPUTS, as before.
void wl_d3d8_set_fetchlive_old(bool on);
// vcolit: GX's lights for a fixed-function draw whose material's diffuse and ambient are the vertex's colour 0
// (COLORVERTEX, DIFFUSEMATERIALSOURCE and AMBIENTMATERIALSOURCE D3DMCS_COLOR1, the emissive the material's and zero):
// COLOR0 lit with the vertex's colour as GX's material (its ambient register Ga + sum La, each light's colour Ld), the
// vertex's alpha unlit, exact while the light's sum stays within 1 (GX clamps it before the product, Direct3D after;
// at half where a light or the ambient passes 1 and that is exact: lightheadroom),
// and up to eight directional lights (COLOR0 sharing GX's lights 1..3); such draws then drawn from the arrays too
// (ffarrays, the arrays' colour 0), those fetched sent as words (the normal after the position). true (every device's; "d3d8vcolitold", WL_XB_D3D8VCOLITOLD=1 on the host): lit by
// the processor, five lights at most GX's, as before.
void wl_d3d8_set_vcolit_old(bool on);
// lightheadroom: GX's lights for a fixed-function draw whose light colour (Ld with the vertex's colour as the material,
// Md Ld with the material's) or vcolit's ambient register passes 1, which GX's bytes cannot hold (light.c gx_lights).
// The material's colours: a light past 1 split into lights of its direction within 1 while they fit COLOR0's eight
// (exact). vcolit, every value within 2: every light's colour and COLOR0's ambient register at half and colour 0 doubled
// by the TEV, clamped at 1, before any stage reads it (combine.c, a stage of its own; none for a stage of the diffuse
// colour alone), where that is Direct3D's at every pixel: in each component no vertex's lit colour past 1 or every one's
// at least 1, from colour 0's range over the draw's vertices (vbcache.c keeps the arrays'). Else as before: a light over
// 1 the processor's (or clamped: lightclamp), lights within 1 at full; draws whose values are all within 1 as before.
// true (every device's; the title switch "d3d8lightheadroomold", WL_XB_D3D8LIGHTHEADROOMOLD=1 on the host): every value
// at full, no light split, as before (a light over 1 the processor's, vcolit's ambient over 1 clamped).
void wl_d3d8_set_lightheadroom_old(bool on);
// (xi crowdlit, 2026-11-23: docs/wii.md "Lighting on GX for the crowd") why the processor lit a fixed-function draw
// (WlD3d8DrawStats.ff_cpu_why, wl_d3d8_ff_last_why): more lights than GX takes; SPECULARENABLE; VERTEXBLEND; the
// material sources not GX's (the diffuse and ambient not both colour 1; a source colour 2; the emissive the vertex's;
// the material's emissive not 0; the switch d3d8vcolitold); a point light (the switch pointlitold, the projection not
// one GX's eye space can take, its attenuation's terms negative or 0, the draw straddling its range or its ambient
// varying over the draw past the tolerance, vcolit's sum past 1 with it neither at full nor at half within the tolerance); a spot light; a negative light colour; a light past 1 (over 2; vcolit's
// ambient over 2; the sum past 2 with the ambient under 1; at half but not exact for the draw's colours; the material's
// split not fitting eight lights; lightheadroomold); the combine's colours not one; not GX's transform unit.
// a short name of a reason (WL_D3D8_FFWHY_*), for a log
const char *wl_d3d8_ff_why_name(unsigned why);
// the reason the device's last fixed-function lit draw was lit by the processor (0: GX's lights, or unlit)
unsigned wl_d3d8_ff_last_why(const WlD3d8Device *dev);
// (xi, 2026-11-25) the draws and vertices the processor has lit since the start (WlD3d8DrawStats.ff_cpu_draws,
// ff_cpu_vertices), read at a draw without the stats' copy (host/gxworld.c's LOD count)
void wl_d3d8_cpu_lit_counts(const WlD3d8Device *dev, uint32_t *draws, uint32_t *vertices);
// pointlit: GX's lights for a point light of a fixed-function draw GX's lights take otherwise (vcolit's or the
// material's colours): its position in GX's eye space (the draw's position matrix then the world-view, z negated, and
// its projection GX's own: d3d8_ff_eye), its attenuation 1 / (a0 + a1 d + a2 d^2) GX's distance attenuation (GX_AF_SPOT,
// the angle's 1), the same function of d. Direct3D's range (no light past it, its ambient too) GX has not: from the
// draw's box (the arrays' or the vertices fetched) in camera space, a light the draw lies wholly beyond left out (exact),
// wholly within given (exact within GX's rounding), straddled given while what it lights past the range is within the
// tolerance; its ambient (La att(d), which GX's channel cannot attenuate) folded into the ambient register at the middle
// of its least and most over the draw, within the tolerance (exact for La 0). Spots stay the processor's. true (every
// device's; FFXI_GX_POINTLITOLD=1): a point light the processor's, as before.
void wl_d3d8_set_pointlit_old(bool on);
// ... the tolerance, in 255ths of a colour (default 1): what a light past its range and an ambient folded may add
void wl_d3d8_set_point_tol(uint32_t bytes);
// litbudget: a GX-lit draw with a point light kept only while every error pointlit's formulation has, summed, is
// within that tolerance (beyond GX's own rounding of a light's colour, which a light within its range never
// multiplies by more than 1 while a0 >= 1): what the draw past a straddled range takes, the ambient folded, vcolit's
// sum clamped before the product at full (colour 0 times B - 1), and the colour's 8-bit rounding times the
// attenuation past 1 (1 / (a0 + a1 d + a2 d^2) over 1 where a0 < 1: GX multiplies the rounded byte; else
// point-round); and no GX-lit draw whose folded ambient may be below 0 (a negative light's or material's ambient:
// GX's register clamps it to 0; negative). true (FFXI_GX_LITBUDGETOLD=1): the range's and the ambient's errors
// against the tolerance, the clamp's on its own, the rounding and a negative ambient not counted, as before.
void wl_d3d8_set_litbudget_old(bool on);
// ... eye: 0 (default) GX's eye space the camera's only for a draw with a point light GX's; 1 for every GX-lit draw whose
// projection allows it (the same transform for every lit draw: no draw's depths rounded otherwise than its neighbour's)
void wl_d3d8_set_eye_mode(unsigned mode);
// (xi lampsgx, W4-4) a projection's constant x, y offset folded into GX's eye space: the zone's lamps lit by GX
void wl_d3d8_set_lampsgx(bool on);
// (xi W7-1, lever pointvtx) a point light's attenuation sum taken at the draw's nearest VERTEX where the box's distance (0:
// the box holds the light) gives 0: 0 off (as before), 1 on, 2 the dry check (the decision as before; the rule's draws
// counted and their vertices' sums checked); prolitlog: the processor-lit draws counted by reason (log only)
void wl_d3d8_set_pointvtx(unsigned mode);
void wl_d3d8_set_prolitlog(bool on);
bool wl_d3d8_get_prolitlog(void);
bool wl_d3d8_get_lampsgx(void);
// (xi brightvtx, default 0) vcolit's bright-inexact draws decided by their vertices: lightheadroom's half is exact at every
// pixel in a component where no vertex's Direct3D colour Mv S passes 1 (and no S passes 2, which GX's sum at half holds);
// the bound (colour 0's most times B, every N.L 1) refuses draws whose vertices never reach it. 1: such a draw at half
// when every vertex's own value, computed as the processor's lighting computes it (light.c light_vertex's arithmetic),
// is within those (the vertices fetched, or an external draw's WlD3d8External.vtx); else the processor's as before.
// 2: the dry check: the decision as before (the processor's), and where the vertices would have taken the draw, its
// lit vertices checked (WlD3d8DrawStats.bv_dry_*). Draws so taken are not kept by Z4 or Z3 (a record's light set is
// checked by colour 0's range alone, and the vertices' verdict is the instance's: its world-view's).
void wl_d3d8_set_brightvtx(unsigned mode);
unsigned wl_d3d8_get_brightvtx(void);
// Normal-less three-stream creator draws: 0 ordinary (default), 1 write prelit GX vertices,
// 2 compare every candidate vertex with the ordinary words and send the ordinary words.
void wl_d3d8_draw_creator_vertices(WlD3d8Device *dev, uint32_t prim, uint32_t count, unsigned mode);
// (xi packet runtime, slice 3, zpktx 4; W7-1 step 3) the processor's lit colours kept: a draw the caller names (wl_d3d8_litkeep_next,
// the next draw the processor lights) keeps the colours light_vertex makes for its vertices under a key of every input it reads (the
// lights whole and in the camera's space, the material, the ambient and the lighting states, the world-view and its normals' matrix,
// the format's registers, and each vertex's position, normal and colours as fetched); while the key repeats they are copied in and
// the vertices are not lit again. The heap's, cap_bytes in all, the least recently used given up first; dry_every N: one hit in N lit
// again and compared to the bit (the fresh drawn). Off: freed
typedef struct WlD3d8LitKeepStats {
    uint64_t hits, hit_vertices, made, made_vertices, evicted, refused, dry, dry_different;
    uint32_t bytes, cap;
} WlD3d8LitKeepStats;
void wl_d3d8_set_litkeep(bool on, uint32_t cap_bytes, uint32_t dry_every);
// the next draw named (its first light step binds it to the device's draw number; its vertices' step consumes it; another draw's
// step drops it), and the name dropped (the caller's draw ended without the device lighting its vertices)
void wl_d3d8_litkeep_next(void);
void wl_d3d8_litkeep_cancel(void);
void wl_d3d8_litkeep_stats(WlD3d8LitKeepStats *out);
// (tests) the key's inputs left out, a bit each: 1 the world-view and its normals' matrix, 2 the lights, 4 the material, 8 the lighting
// states, 16 the format's registers, 32 the vertices' positions, 64 their normals, 128 their colours
extern uint32_t wl_d3d8_litkeep_mutation;
// upwriter (xi W5-2, default off): a DrawPrimitiveUP of triangles in the two forms FFXI's interface, names and ground
// shadow use (XYZRHW + DIFFUSE + TEX1, or XYZ + DIFFUSE + TEX1 with no lighting, fog or blending; the stage's coordinates
// as the vertex has them) written as GX's words straight from the caller's bytes: no fetch into floats, no vertex
// structures, no sequence of references. The state, program, matrices and everything GX is sent are the draw's own as
// before; a draw the form does not fit (or whose program it does not take) goes the old way. The same bytes to GX.
void wl_d3d8_set_upwriter(bool on);
bool wl_d3d8_get_upwriter(void);
// (tests) the writer takes no draw after its state is set, so that every such draw goes the old way late
void wl_d3d8_set_upwriter_late_for_tests(bool on);
// lightbound: vcolit's sum at its most (B, lightheadroom's half: exact where no vertex's colour passes 1, colour 0 times
// B within 1) bounded by the lights' directions: for a unit normal the directional lights facing it sum to N . (sum of
// c_i L_i) over that subset, at most its length; B the ambient plus the largest such length over the subsets (two lights
// 90 degrees apart, 1.2 and 0.6: 1.34, not 1.8), exact. true (FFXI_GX_LHBOUNDOLD=1): B the ambient plus every light's
// colour, as before.
void wl_d3d8_set_lhbound_old(bool on);
// lhtol (opt-in, default 0): vcolit at half where colour 0 times B passes 1 by at most this many 255ths (GX brighter by
// at most that much where a triangle's vertices lie on both sides of 1), rather than the processor's
void wl_d3d8_set_lh_tol(uint32_t bytes);
// matwords: a GX-lit draw of the material's colours (colour 0 the material register's) fetched and sent as words made
// once a vertex (the position, the normal, the coordinates) by reference, not a WlGxDirectVertex at each index; the same
// vertices. true (FFXI_GX_MATWORDSOLD=1): as structures, as before.
void wl_d3d8_set_matwords_old(bool on);
// revsub: D3DBLENDOP_REVSUBTRACT (dst Fd - src Fs) with Fd ONE and Fs SRCALPHA, INVSRCALPHA, SRCCOLOR, INVSRCCOLOR or
// ZERO drawn exactly (raster.c, combine.c revsub_stage): GX's subtraction (dst - src, no factors) of the program's
// output times Fs by a last TEV stage (ZERO: the destination kept), the alpha written Ad - As Fs while the alpha test
// is off (with it on Ad - As, counted where the alpha is written into an EFB with alpha). true (every device's; the
// title switch "d3d8revsubold", WL_XB_D3D8REVSUBOLD=1 on the host): such draws drawn as GX's subtraction with the
// source's factor dropped and counted as not drawn as asked, as before.
void wl_d3d8_set_revsub_old(bool on);
// dynarrays: a fixed-function draw GX's transform unit takes whose vertex buffer the write watch finds written at every
// frame (vbcache.c: its arrays given up, a title's skinned characters) drawn from arrays made for this frame (its
// fetched registers converted into a piece of a ring GX reads once, vbcache.c d3d8_vbcache_dynamic) at its indices
// (emit_index, the indices' display list when they did not change: dlist.c), not by a vertex made and sent at each
// reference. true (every device's; the title switch "d3d8dynarraysold", WL_XB_D3D8DYNARRAYSOLD=1 on the host): such
// draws fetched, made and sent at each vertex, as before.
void wl_d3d8_set_dynarrays_old(bool on);
// dynarrays: the KB of the ring the frames' arrays are made in (every device's, for a ring made after the call: at a
// device's first such draw), in pieces of 128 KB (2 to 32 of them; a draw larger than a piece made as before), a piece
// taken again once GX is past the last frame that drew from it; a frame's arrays past what the ring has free (the
// frame GX draws holding its own) made as before, counted (WlD3d8DrawStats.dyn_nomem). 0: the default, 2048 (two
// frames of xi-on-anything's ~22,000 characters' vertices at 32-36 bytes each, the frames overlapping by one); 64 to
// 65536. Where the memory is not had, half as much down to 256 KB, else none (logged). The title switch "d3d8dynkb"
// holding a number, WL_XB_D3D8DYNKB=N on the host.
void wl_d3d8_set_dynarrays_kb(uint32_t kb);
// dyncache: dynarrays' arrays made from the guest's bytes in one pass, a vertex's words at a time in order, each line
// of the block zeroed in the data cache (dcbz) before its first word instead of fetched, the guest's bytes asked for
// ahead (dcbt) in two streams (vbcache.c dyn_rows; the same words to the bit). true (every device's; the title switch
// "d3d8dyncacheold", WL_XB_D3D8DYNCACHEOLD=1 on the host): a column at a time (each element a pass over the
// vertices), as before.
void wl_d3d8_set_dyncache_old(bool on);
// dyncolour: switches that look into dynarrays' wrong colours on the console (xi-on-anything's characters and props
// bright yellow or purple on a real Wii, their shapes right; Dolphin right), every device's, all off by default
// (vbcache.c d3d8_vbcache_dynamic, draw.c). None is a fix; each separates one cause:
// - dyn_probe: colour 0 of every draw from the frame's arrays marked as it is made (after GX's lights at half were
//   chosen from the real colours): its green and alpha alone at even GX frames (wl_gx_frame_index), its blue and alpha
//   alone at odd ones, red always 0. In the arrays' words (CLR0) where they hold it; else the material register (GX-lit
//   by the material's colours, its alpha kept) or the word sent at each vertex (unlit; draw.c). For a draw lit by GX
//   with the vertex's colour as the material, colour 0's material register red for a draw from the frame's arrays,
//   white for the others (GX ignores it for both). Reading a shot: one hue of green or blue (the frame's): colour 0
//   read fresh from its place; the other frame's hue: stale lines; any red: not the marked words (uniform red the
//   register, mixed hues or speckles a wrong place: a float's bits read as a colour carry red). A model nearly black
//   at one frame's parity is right where its texture lacks that component; fog adds its colour to distant models.
// - dyn_normal_probe: the normal of every such draw lit by GX (0, 1, 0) at even GX frames, (0, -1, 0) at odd ones
//   (unit length: GX does not normalise): a draw lit evenly, flat (at (0, -1, 0) usually the ambient alone). GX applies
//   each draw's normal matrix, so draws, and a model's parts, differ from each other; lit and unlit vertices mixed
//   within one draw (speckled, a triangle at a time): NRM read from a wrong place or stale.
// - dyn_columns(mask): the frame's arrays' words of bit 0 each colour, bit 1 the normal, bit 2 each coordinate set as a
//   column of their own (4, 12 and 8 bytes a vertex) after the block's rows (v0 and the rest), each column 32-byte
//   aligned, as ffarrays' static arrays have them (make_cols); bit 3 each row padded to whole 32-byte lines (its words 0
//   past the attributes, none moved: 9 words 16). The same words GX reads (the same frames to the bit), the bytes a
//   draw the same but for the columns' padding to 32 (bit 3: up to twice). 0: rows alone (pos, coordinates, normal,
//   colours). A column moves the rows' stride too (36 bytes a row with one set lit by the vertex's colour: 32 with the
//   colours out, 24 the normal, 28 the coordinates, 12 all three, 64 padded): an attribute is misread where only the
//   masks taking it out of the rows fix it; every mask, or 8, fixing it: the rows' stride or their crossing of lines;
//   7 (the static arrays' layout) not fixing it: the ring or its timing, not the layout.
// - dyn_noinval: GX's vertex cache not invalidated at the frame's first such draw (dyn_room's
//   wl_gx_direct_arrays_changed; wl_gx_begin_frame invalidates it at every frame anyway).
// - dyn_nolist: such draws' indices sent at each draw (emit_index), their display list neither recorded nor called
//   (the other draws' lists as before; wl_d3d8_set_dlist_old turns every draw's off).
// A step that seems to fix the colours is checked against WlD3d8DrawStats.dyn_nomem and dyn_refused: a draw that
// found no room, drawn as before, is drawn right.
void wl_d3d8_set_dyn_probe(bool on);
void wl_d3d8_set_dyn_normal_probe(bool on);
void wl_d3d8_set_dyn_columns(unsigned mask);
void wl_d3d8_set_dyn_noinval(bool on);
void wl_d3d8_set_dyn_nolist(bool on);
// dynarms: the colour fault's corrected run (NPC models' lit colours wrong on the console alone, the player's own draws
// from the frame's arrays right; colour 0 the material's and lit, so the lighting's term wrong: its lights, ambient,
// light mask, normal matrix or normals, perhaps lighting XF state reloaded just before an indexed or list draw and not
// in effect on the hardware). Every device's, off by default, none a fix. wl_d3d8_set_dyn_arms(mask): the arms of `mask`
// rotated by GX frame (wl_gx_frame_index), applied only to the draws from the frame's arrays (draw.c, vbcache.c): the
// rotation the base (nothing changed: unless WL_D3D8_DYN_ARM_NOBASE) then each arm of the mask, lowest bit first, GX
// frame g's the rotation's (g mod n)th; wl_d3d8_dyn_arm says the GX frame being built's (0: the base, or off). Logged
// when set (the rotation and the GX frame then), and every 30 presents while on (the device frame, the GX frame and its
// arm). The arms:
// - RESEND: the lighting's, the materials' and the layout's shadows forgotten before the draw's layout and lighting
//   (wl_gx_direct_forget_lighting): GX's registers loaded again for it. NPCs cured: a stale shadow; the player wrong too:
//   the reload itself the hazard.
// - PRESYNC: GX waited for (wl_gx_direct_sync_now, a draw-sync token) before the draw writes any of its transform unit's
//   state (its position matrix, projection and viewport first, then its raster state, layout, normal matrix, lights,
//   channels, ambient and material; its textures and TEV set before it): no earlier work in flight while those are
//   written. The token asks for the flush's strip before its primitive too, so PRESYNC holds XFFLUSH.
// - XFFLUSH: the transform unit's flush (wl_gx_direct_flush_after: the strip of eight vertices of zeros) after the
//   draw's state and before its primitive or list call.
// - NPROBE: dyn_normal_probe's normal for that frame's draws, (0, 1, 0) at every such frame (dyn_normal_probe's own
//   alternates by the GX frame's parity).
// - LIGHTS0: the light colours (red, green, blue of each light) zeroed for the draw, the ambient and the material kept:
//   a draw lit by the ambient alone if GX takes it. Not a pure probe of the ambient: the zeroed lights differ from what
//   GX holds, so each LIGHTS0 draw loads its lights again just before its indexed or list draw (and the next lit draw
//   the real ones), so a LIGHTS0 draw still lit by its lights (brighter than ambient x material: the log's a and m) is
//   a reload that did not take effect, not an ambient, material or channel fault. Logged with the zeroed colours.
// wl_d3d8_set_dyn_log(on): while on, a frame in 30 (the first with such draws 30 or more frames after the last logged,
// and one of the arms' base frames when the rotation has them) each draw from the frame's arrays logged ("dynlog", three
// records a line, at most 96 draws a frame, the line begun with the device's frame f, the GX frame g and the arm; the
// frame's lines held and written at its present, none among its draws): its vertices m, the draw before's m, whether its lighting
// (l) and its layout (y) were loaded into GX (shadow misses: wl_gx_direct_load_counts), GX-lit or not, the vertex's
// colour as the material (v) or the material's colour, the light mask of colour 0, the ambient, the colours of the
// lights in the mask, a hash of the normal matrix (FNV-1a of its nine floats' bits), and the frame's arm.
enum {
    WL_D3D8_DYN_ARM_RESEND = 1u,
    WL_D3D8_DYN_ARM_PRESYNC = 2u,
    WL_D3D8_DYN_ARM_XFFLUSH = 4u,
    WL_D3D8_DYN_ARM_NPROBE = 8u,
    WL_D3D8_DYN_ARM_LIGHTS0 = 16u,
    WL_D3D8_DYN_ARM_ALL = 31u,
    WL_D3D8_DYN_ARM_NOBASE = 32u // (no base frames: the arms alone in turn, one arm alone every frame)
};
void wl_d3d8_set_dyn_arms(unsigned mask);
unsigned wl_d3d8_dyn_arm(void);
void wl_d3d8_set_dyn_log(bool on);
// dynclass: which of the draws dynarrays would take from the frame's arrays do (the chick's colours wrong on the
// console in nearly every frame with dynarrays on, its lit and unlit passes both suspect). Every device's, read at each
// such draw (draw.c), so a run can change it at any frame. wl_d3d8_set_dyn_class(mask): bit 0 (LIT) the draws GX
// lights, bit 1 (UNLIT) the unlit ones; a draw of a class not in the mask fetched, made and sent at each vertex as
// d3d8dynarraysold has it, in the same frame as the others. Bit 2 (NOLIST): the taken draws' indices sent, no display
// list (dyn_nolist's, for this word alone). Bit 3 (ROTATE): the rest ignored, the GX frame g's class the rotation's (g
// mod 5)th: 3 (both: the default), 1 (lit alone), 2 (unlit alone), 0 (neither: d3d8dynarraysold's frame), 7 (both, no
// list); 5 frames, no factor shared with the chick's cycle of ~32. 3 the default (today's); wl_d3d8_dyn_class gives the
// GX frame being built's (a mask of bits 0..2), what that frame's draws take. wl_d3d8_set_dyn_dlog(every): the focused
// log of those draws ("dyndlog"; 0 off): the first frame with such a draw from the call on, then one frame in `every`
// (1 every frame: about 25 KB a frame for 148 such draws, too much for the console's stream; 30 about 1 KB a frame).
// Each call starts again (the next such frame logged): one frame logged at a chosen frame with every 100000; each call
// first writes the lines held so far (0 at a logged frame's present loses none of it). Every such draw of a logged frame
// logged, none left out, up to two records a line and a line never past 480 characters (wl_log_write's 512), the
// frame's lines held (48 KB malloc'd while the log is on, freed at 0) and written at its present, then
// "dyndlog f<F>: <n> draws (a <n>, o <n>, x <n>)". A line:
//   dyndlog f<device frame> g<GX frame> k<the frame's class> #<first record's number>: <record>; <record>;
// a record:
//   d<draw number in the frame> <U unlit | L GX-lit><how> m<vertices> p<pass> vb<stream 0's address>
//   ib<the indices' address>+<base vertex> l<list> c<source><word> [P] [a<ambient RGB>[h]] [t<stage>:<Format>/<texels>
//   [/p<palette>] [g<GX format>[@<TLUT slot>:<palette key><+|->]]]... B<blend on>:<src>/<dst>/<op> F<fog on>
//   A<alpha test on>:<func>/<ref> Z<z on>:<func>/<write> x<stage 0's TEXCOORDINDEX>/<TEXTURETRANSFORMFLAGS>
//   T<TEV stages>:<FNV-1a of the TEV program>
// U/L: the class as decided (GX-lit or not, before the processor's lights; P after the colour: a GX-lit draw drawn with
// the processor's lights, as d3d8dynarraysold's half_pending). how: a the frame's arrays; o fetched and sent at each vertex (its class not taken, or d3d8dynarraysold); x the arrays
// tried and not made (the processor's lights, no room). pass: 0 for a draw whose stream 0 and indices are not the last
// such draw's, else one more (a mesh's passes). list (an array draw's display list): h called, r recorded and called, n
// none asked (NOLIST, dyn_nolist), g none (dynlit: a GX-lit draw's words gathered and sent), k u s m f none had (not
// keyed, its indices only noted, too many words or no shape, no room, recording failed); - not an array draw. source
// (colour 0, its word 0xRRGGBBAA): a the arrays' word of the first vertex, w the word sent at each vertex, r the
// register (the material of a lit draw; 0 unlit), v the first vertex's fetched colour. The ambient of a lit draw (h:
// GX's lights at half). Each bound stage: the texture's Format word and addresses;
// the GX map's last bind (the stage's map) and, colour-indexed, its TLUT slot and palette key and
// whether the slot still holds that palette (gx_shadow.h wl_gx_shadow_tlut_holds). Render states as the title set them
// (hex); the TEV program applied (combine.c), its stages, swaps, konsts and preloads hashed. Only such draws logged: a
// mesh's pass drawn from its static arrays (not written since: cached) or lit by the processor before the class is
// asked is not (its pass number then skips). A frame of one class is not the default's passes of that class to the bit:
// the other class's passes, sent at each vertex, note their indices (shared with the taken ones), so the taken passes'
// lists go otherwise (compare the l letters).
enum {
    WL_D3D8_DYN_CLASS_LIT = 1u,
    WL_D3D8_DYN_CLASS_UNLIT = 2u,
    WL_D3D8_DYN_CLASS_NOLIST = 4u,
    WL_D3D8_DYN_CLASS_ROTATE = 8u,
    WL_D3D8_DYN_CLASS_DEFAULT = 3u,
    WL_D3D8_DYN_CLASS_ROTATION = 5u // (the rotation's length)
};
void wl_d3d8_set_dyn_class(unsigned mask);
unsigned wl_d3d8_dyn_class(void);
void wl_d3d8_set_dyn_dlog(uint32_t every);
// dynlit: the GX-lit draws from the frame's arrays (dynarrays; GX lights colour 0 from the arrays' normal) sent as
// direct vertices: each vertex's words (position, normal, a colour the arrays hold, coordinates) gathered by the
// processor from the arrays (rows or columns) at its index and sent in the layout's order (gx_direct.h
// wl_gx_direct_vertices_gather), what GX read from them to the bit; no array read by GX, no display list (the dyndlog's
// list letter g). Console run c36: GX-lit draws read from the arrays by index drew the chick in wrong colours in nearly
// every frame (0 to 19 of 280 right), sent at each vertex in every frame right (280 of 280), Dolphin right either way;
// the unlit draws from the arrays right by index. Every device's, read at each such draw. wl_d3d8_set_dynlit_old(true)
// (the switch dynlitold): by index, as before. wl_d3d8_set_dynlit_normal(true) (dynlitnrm, a probe; dynlitold first):
// the normal alone sent at each vertex, the position, coordinates and colours read by index. Counted:
// WlD3d8DrawStats.dyn_lit_gathered (the draws so sent).
void wl_d3d8_set_dynlit_old(bool on);
void wl_d3d8_set_dynlit_normal(bool on);

// (xi gxchars, 2026-11-23; written for the port: docs/wii.md "Characters on GX, PS2-style") An external draw: a
// fixed-function, non-pretransformed draw whose vertices the caller made itself into arrays (FFXI's characters, skinned
// by the processor from a cache of their own), drawn under the device's state as one of its own draws would be. Begun,
// the device has done the state half of a draw (draw.c d3d8_draw): the frame and the current target opened, the TEV
// program and the textures, the stencil, the lights (GX's: a draw the processor would light is refused), the transform
// unit's matrices and projection, the raster states, the layout (the position, a lit draw's normal and every stage's
// coordinates read from the caller's arrays by index; colour 0 the material register) and the arrays; the caller then
// sends primitives of indices into the arrays (wl_d3d8_external_send) or calls a display list it recorded under such a
// layout (wl_d3d8_external_record, wl_d3d8_external_call), and ends the draw. The current vertex declaration (or FVF)
// must have a position, a normal when lit and coordinate set 0 of two floats, which every stage that reads a
// coordinate takes (TEXCOORDINDEX 0, its texture transform the device's as ever). No vertex blending, no vertex fog
// (not drawn, as d3d8_draw), no volume texture.
struct WlGxDirectList; // (wl/platform/gx_direct.h)
typedef struct WlD3d8External {
    // three floats a vertex (x, y, z; the normal's x, y, z), each a uint32_t in the processor's own order (the bytes
    // wl_gx_direct_array_words takes), and coordinate set 0's two; 32-byte aligned, written back from the processor's
    // cache, in memory GX reads; strides in bytes
    const void *position, *normal, *texcoord;
    uint32_t position_stride, normal_stride, texcoord_stride;
    // the positions' box (object space), for a point light's choice (light.c); else unknown
    bool box_known;
    float box_lo[3], box_hi[3];
    // a lit draw's vertices sent whole at each vertex from the arrays (gathered by the processor: dynlit's way, which
    // console run c36 drew right where GX-lit draws read by index did not), no display list; false: read by GX by index
    bool gather;
    // (xi gxzone, 2026-11-23; written for the port: docs/wii.md "The zone on GX, PS2-style") direct: a draw of a vertex
    // buffer's vertices that the caller keeps as a display list of their own, the PS2's prebuilt packet: the layout's
    // every item sent at each vertex (no array read by index; `gather` unread), the vertices recorded inline
    // (wl_d3d8_external_record_direct) or sent at once (wl_d3d8_external_send_direct) from arrays given there, so that
    // the arrays above are not read by begin. The current declaration's colour 0 (its DIFFUSE), when the draw takes it
    // from the vertex (unlit, or lit with the vertex's colour as its material: vcolit), is the caller's (has_color: its
    // vertices have it; else refused, WL_D3D8_EXT_COLORS), its least and most red, green and blue color_lo, color_hi
    // (0..1 as a D3DCOLOR is fetched, byte * (1 / 255): the choice of GX's lights at half, light.c's lightheadroom, as
    // the vertex buffer's arrays' c0_lo, c0_hi). A colour 1 the vertices give, or the register's word at each vertex
    // (a list would hold it), is refused (WL_D3D8_EXT_COLORS).
    bool direct, has_color;
    float color_lo[3], color_hi[3];
    // direct, at the record or send: colour 0's word at each vertex (0xRRGGBBAA as the processor's uint32_t: the
    // D3DCOLOR's bytes in GX's order), color_stride bytes apart
    const void *color;
    uint32_t color_stride;
    // (xi brightvtx) direct: the draw's every vertex's normal (object space) and colour 0, vtx_n of them, read by begin
    // when its lights are vcolit's past the bound (wl_d3d8_set_brightvtx); NULL: not given
    const struct WlD3d8VtxNc *vtx;
    uint32_t vtx_n;
    uint32_t vtx_key; // ... the caller's hash of those vertices' bytes: begin keeps its verdict for them under the lights
                      // and world-view it was made for (with the arrays' address and count), made again when one changes
    // (xi palskin, W5-5 step 3; docs/wii/palette-skin-design.md 5.5) the vertices skinned by GX's matrix palette: the
    // arrays above are the mesh's bind columns (position and normal by index, 12-byte rows, and coordinate set 0), the
    // layout a matrix_index one (each vertex its PNMTXIDX byte first, then its indices: position, normal when lit,
    // coordinate 0 when a stage reads it), read by index (`gather` unread). The caller's display lists load the matrices
    // their vertices name (wl_gx_direct_matrix_arrays before each call) and are called (wl_d3d8_external_call) under
    // the shape begun (wl_d3d8_external_palette_shape). Refused (WL_D3D8_EXT_PALETTE) where the layout is not one of
    // those three shapes: a coordinate generated from the position or a sphere map's, two stages' coordinates, colour
    // words at each vertex, a vertex's colour as the material. `box_known` false: no point light can be chosen (a point
    // light among the lights refuses it too, WL_D3D8_EXT_LIGHT's reasons aside). The end forgets the matrices' beliefs
    // (wl_gx_direct_matrices_forget): the lists wrote GX's matrix memory.
    bool palette;
} WlD3d8External;
// (xi brightvtx) a vertex's normal (three floats, the processor's own) and colour 0 (0xRRGGBBAA as the processor's
// uint32_t, as WlD3d8External.color: the D3DCOLOR's bytes in GX's order)
typedef struct WlD3d8VtxNc {
    float n[3];
    uint32_t rgba;
} WlD3d8VtxNc;
// false: not begun (*why the reason; the caller draws it as before, or not at all for WL_D3D8_EXT_NOTHING)
bool wl_d3d8_external_begin(WlD3d8Device *dev, const WlD3d8External *x, unsigned *why);
// primitives (the Xbox's D3DPT_TRIANGLELIST 5 or TRIANGLESTRIP 6) of `count` indices into the arrays, sent now
void wl_d3d8_external_send(WlD3d8Device *dev, uint32_t prim, const uint32_t *indices, uint32_t count);
// The bytes a display list of those primitives takes under the layout begun (0: none can be made for it: a gathered
// draw, words at each vertex), recorded into `memory` (32-byte aligned, `bytes` of it, memory GX reads) without being
// sent: false nothing recorded (out->bytes 0). A list is called under a layout of the same shape only
// (WlGxDirectList.shape: false, nothing sent; the caller sends the primitives, or records it again).
uint32_t wl_d3d8_external_room(WlD3d8Device *dev, uint32_t prim, uint32_t count);
bool wl_d3d8_external_record(WlD3d8Device *dev, uint32_t prim, const uint32_t *indices, uint32_t count, void *memory,
                             uint32_t bytes, struct WlGxDirectList *out);
bool wl_d3d8_external_call(WlD3d8Device *dev, const struct WlGxDirectList *list);
// (xi gxchars stage B, 2026-11-23) Between the primitives of the draw begun, its arrays pointed elsewhere: another
// copy of the same vertices in the same layout (a character's mirrored half), the box and gather as begun. Read by
// index: GX's arrays set again and its vertex cache emptied; gathered: the sources. false: none begun, or an array the
// layout reads missing.
bool wl_d3d8_external_arrays(WlD3d8Device *dev, const WlD3d8External *x);
// (stage B) One display list of several primitives (n of them: prims[i] the Xbox's 5 or 6, counts[i] indices at
// indices[i]): its room under the layout begun (0: none can be made), and its recording, as _room and _record for one.
uint32_t wl_d3d8_external_room_n(WlD3d8Device *dev, uint32_t n, const uint32_t *prims, const uint32_t *counts);
bool wl_d3d8_external_record_n(WlD3d8Device *dev, uint32_t n, const uint32_t *prims, const uint32_t *const *indices,
                               const uint32_t *counts, void *memory, uint32_t bytes, struct WlGxDirectList *out);
// whether the draw begun gathers its vertices (the processor reads the arrays: GX reads none of them by index; a lit
// draw asked to, unless its vertices send words from the register too)
bool wl_d3d8_external_gathered(const WlD3d8Device *dev);
void wl_d3d8_external_end(WlD3d8Device *dev);
// (xi gxzone) A direct draw begun (WlD3d8External.direct): the bytes a display list of its `count` vertices of primitive
// `prim` (5 a list, 6 a strip: the vertices in order, no indices) takes under the layout begun (0: none); recorded from
// the arrays of `arrays` (position, normal, texcoord, color and their strides: the words begin did not read) into
// `memory` (32-byte aligned, `bytes`, memory GX reads) without being sent, false nothing recorded; or sent at once. A
// list is called (wl_d3d8_external_call) under a layout of the same shape only, as any other.
uint32_t wl_d3d8_external_room_direct(WlD3d8Device *dev, uint32_t prim, uint32_t count);
bool wl_d3d8_external_record_direct(WlD3d8Device *dev, const WlD3d8External *arrays, uint32_t prim, uint32_t count,
                                    void *memory, uint32_t bytes, struct WlGxDirectList *out);
void wl_d3d8_external_send_direct(WlD3d8Device *dev, const WlD3d8External *arrays, uint32_t prim, uint32_t count);
// a short name of a refusal (WL_D3D8_EXT_*), for a log
const char *wl_d3d8_ext_why_name(unsigned why);
// (xi palskin) The palette draw begun (WlD3d8External.palette): its vertex's shape, 0 lit (PNMTXIDX, the position's,
// normal's and coordinate 0's indices), 1 unlit with coordinate 0 (PNMTXIDX, position, coordinate), 2 unlit with no
// coordinate (PNMTXIDX, position); -1 none begun. wl_d3d8_external_matrices: the position matrix (GX's 3x4, rows: x' =
// m (x, y, z, 1), what a vertex of matrix 0 would be transformed by) and the normal matrix (3x3, rows; the identity
// unlit) the draw loaded, which the caller's palette entries compose with; false none begun.
int wl_d3d8_external_palette_shape(const WlD3d8Device *dev);
bool wl_d3d8_external_matrices(const WlD3d8Device *dev, float pos[3][4], float nrm[3][3]);
// (tests) 0 none; else a bit each: 0 a palette draw's end forgets no matrix belief; 1 it forgets the position matrices'
// alone (wl_gx_direct_forget_matrices: the lighting's normal matrix believed still what GX holds)
extern uint32_t wl_d3d8_pal_mutation;
// (xi zone Z3, 2026-11-24; written for the port: docs/wii.md "The zone's run (Z3)") The PS2's DMA CALL of a model
// group's packet with only its matrix changed. Right after a direct draw (begun, its list called or recorded, ended),
// the next direct draw whose device state is that one's but for its world (transform 6, given here: it becomes the
// device's) and, perhaps, the textures set on its stages: begun as begin would begin it, sending only what the world
// moves (GX's position matrix, its projection, the fog's depth planes where a rounding moved them, the lit channels'
// normal matrix with the same lights) and the textures' binds (the combine's own, its kept program the same). Refused
// (false, *why WL_D3D8_Z3_*; nothing sent, the caller begins it) when: none armed (the last begin not direct, refused,
// lit with a point light given or left out, the stencil on, a vertex shader); any state set to another value since
// (z3_gen), another draw, another frame, GX's state touched (gx_shadow.h's epoch: anything sent but primitives, or a
// shadow forgotten), an immediate-mode draw pending; colour 0's range not the same where lightheadroom read it
// (`x`'s color_lo, color_hi); the world's depth not of the same kind, or its eye space not; an EFB copy the target's
// draw sent; a texture's copy made again, or a texture set whose program is not the same. A refusal after the device's
// steps (target, texture) leaves the world set and a draw counted: begin's take it from there, as from any state.
// Run (true): *why WL_D3D8_Z3_OK, or WL_D3D8_Z3_TEXTURE when a texture set to another was bound.
enum {
    WL_D3D8_Z3_OK = 0,
    WL_D3D8_Z3_UNARMED,
    WL_D3D8_Z3_STATE,
    WL_D3D8_Z3_RANGE,
    WL_D3D8_Z3_DEPTH,
    WL_D3D8_Z3_EYE,
    WL_D3D8_Z3_TARGET,
    WL_D3D8_Z3_TEXTURE,
    WL_D3D8_Z3_WHY_COUNT
};
bool wl_d3d8_external_again(WlD3d8Device *dev, const WlD3d8External *x, const float world[16], unsigned *why);
const char *wl_d3d8_z3_why_name(unsigned why);
// (xi shadowz1, 2026-11-25; written for the port: docs/wii.md "The ground shadow on the receivers' own lists") Within a
// direct draw begun (wl_d3d8_external_begin with direct set: unlit, no fog table, no stencil plan, no vertex shader), the
// world (transform 6: the caller's world times its view) another: the device's, its composite's position matrix and
// projection sent to GX as begin sends them for it, nothing else (the PS2's DMA CALL of one model's packet under another
// matrix, drawn here a mesh at a time between one begin and its end). false (nothing sent, the device's world as it was; *why
// WL_D3D8_Z3_UNARMED or _DEPTH): no such draw begun, or a world whose depth is not of the same kind as begin's: the caller
// ends the draw and begins it again. wl_d3d8_external_cull: within a direct draw begun the culling (D3D8_CULL_*) another,
// the device's state and GX's; false when none is begun.
bool wl_d3d8_external_world(WlD3d8Device *dev, const float world[16], unsigned *why);
bool wl_d3d8_external_cull(WlD3d8Device *dev, uint32_t cull);
// What the last direct draw begun or run again sent of what a run moves, and from what (the dry check's comparison of
// a run with begin's draw of the same: every field the same). true: a run may follow it.
typedef struct WlD3d8ExtSent {
    float pos[3][4], proj[4][4];
    bool ortho, lit, fog, eye, vtx_material, again;
    float fog_near, fog_far;
    WlGxDirectLighting lighting; // (lit)
    uint32_t material;
    const void *program;         // (the TEV program kept)
    uint32_t tag;                // (the layout's: WlGxDirectList.tag)
    const void *textures[4];     // (each stage looked up)
    // the fog GX holds (its type, 0 none, and depth planes), as the device last sent it: wl_d3d8_external_sent's, not the
    // draw's record (the shadow does not count the fog's sends, so the dry check compares these)
    uint8_t fog_type_held;
    float fog_held[2];
} WlD3d8ExtSent;
bool wl_d3d8_external_sent(const WlD3d8Device *dev, WlD3d8ExtSent *out);
// no run after the last draw (the dry check, between a run and begin's draw of the same)
void wl_d3d8_external_disarm(WlD3d8Device *dev);
// Runs allowed (true) or not (false, the default): off, begin keeps no record of its draw (its cost as before Z3) and
// every run is refused as not armed. The caller's switch (gfx_gx.c: FFXI_GX_ZONE3 and the gxzone3 lever).
void wl_d3d8_external_again_enable(bool on);
// (tests) 0 none; else a bit (1u << n) each, any together: 1 a run's textures not looked up; 2 a run's position matrix
// moved; 3 a run's normal matrix not made; 4 a run that does not ask whether a state changed (z3_gen); 5 a run that does
// not ask colour 0's range; 6 the fog's planes never sent again; 7 another draw not asked; 8 GX's epoch not asked;
// 9 the eye space not asked; 10 a texture set to another taken whatever its program, colours, coordinates and scales;
// 11 another colour range taken where the half holds for it though begin's own did not (half_fast); 12 a run that does
// not keep the fog's planes it sent; 13 GX's epoch not asked again after the target's draw and the lookups
extern uint32_t wl_d3d8_z3_mutation;

// (xi zone Z4, 2026-11-24; written for the port: docs/wii.md "The zone draw as a list call (Z4)") A zone draw as a record
// kept from an earlier draw of the same key (the caller's) replayed: the TEV program, the maps' textures, the raster, the
// layout and its generators as begin sent them, then the draw's own matrices, fog planes, lights. wl_d3d8_z4_capture
// before a begin asks it to log what it sends (the device's beliefs above GX's shadows forgotten first, so the log is
// complete); wl_d3d8_z4_take after it gives the record (the caller's to keep and free) or why not; wl_d3d8_z4_run for a
// draw whose record is kept is the whole of begin, a direct draw open for the caller's list call and end. `lskey`: the
// light set (a hash of the draw's lights, ambient and material in GX's space, 0 unlit); the lights' derived numbers kept
// per set by the capture and used for any record of the set, a colour range's half as the run again's rule.
typedef struct WlD3d8Z4Rec WlD3d8Z4Rec;
enum {
    WL_D3D8_Z4_OK = 0,
    WL_D3D8_Z4_UNARMED,
    WL_D3D8_Z4_STATE,
    WL_D3D8_Z4_LIGHT,
    WL_D3D8_Z4_RANGE,
    WL_D3D8_Z4_DEPTH,
    WL_D3D8_Z4_EYE,
    WL_D3D8_Z4_TARGET,
    WL_D3D8_Z4_TEXTURE,
    // (xi packet runtime, slice 3) a record of a kind only the runtime runs (its light set the instance's: made at the run), or of
    // a kind whose lever is off (a stage with none bound): not run here, and no capture asked (the old path draws it)
    WL_D3D8_Z4_EXT,
    WL_D3D8_Z4_WHY_COUNT
};
enum {
    WL_D3D8_Z4_NOCAP_MADE = 0,
    WL_D3D8_Z4_NOCAP_REFUSED,
    WL_D3D8_Z4_NOCAP_UNARMED,
    WL_D3D8_Z4_NOCAP_OVERFLOW,
    WL_D3D8_Z4_NOCAP_TEXTURE,
    WL_D3D8_Z4_NOCAP_PROGRAMS,
    WL_D3D8_Z4_NOCAP_MEMORY,
    WL_D3D8_Z4_NOCAP_NOBEGIN,
    WL_D3D8_Z4_NOCAP_COUNT
};
// (xi W7-4 step 2) what the stage a capture refused for "texture" read: the first stage the test failed on
enum {
    WL_D3D8_Z4_TEX_NONE = 0, // no texture bound to a stage that reads one
    WL_D3D8_Z4_TEX_MISSING,  // bound, with no copy made (no room, a format the device refuses)
    WL_D3D8_Z4_TEX_BACK,     // the back buffer's picture
    WL_D3D8_Z4_TEX_TARGET,   // a render target's picture, not valid or without its key or guest address
    WL_D3D8_Z4_TEX_INVALID,  // a cache texture whose GX copy is not made
    WL_D3D8_Z4_TEX_NODATA,   // no guest address
    WL_D3D8_Z4_TEX_NOKEY,    // no key
    WL_D3D8_Z4_TEX_COUNT
};
typedef struct WlD3d8Z4Stats {
    uint64_t made, runs;
    uint64_t refused[WL_D3D8_Z4_WHY_COUNT], nocap[WL_D3D8_Z4_NOCAP_COUNT];
    uint64_t texwhy[WL_D3D8_Z4_TEX_COUNT]; // the "texture" not-kept captures by what the stage read
} WlD3d8Z4Stats;
void wl_d3d8_z4_enable(bool on);
void wl_d3d8_z4_dry(bool on);
void wl_d3d8_z4_stats(WlD3d8Z4Stats *out);
const char *wl_d3d8_z4_why_name(unsigned why);
const char *wl_d3d8_z4_nocap_name(unsigned why);
const char *wl_d3d8_z4_texwhy_name(unsigned kind);
unsigned wl_d3d8_z4_texwhy_last(void); // the last "texture" not-kept capture's kind
void wl_d3d8_z4_capture(WlD3d8Device *dev, uint64_t lskey);
void wl_d3d8_z4_abort(void);
WlD3d8Z4Rec *wl_d3d8_z4_take(unsigned *why);
uint32_t wl_d3d8_z4_rec_bytes(const WlD3d8Z4Rec *r);
unsigned wl_d3d8_z4_programs(void); // (the table of TEV programs the records name: given back all at once, wl_d3d8_z4_reset)
void wl_d3d8_z4_free(WlD3d8Z4Rec *r);
void wl_d3d8_z4_reset(void);
bool wl_d3d8_z4_same_ops(const WlD3d8Z4Rec *a, const WlD3d8Z4Rec *b);
// The values of a draw a record does not keep (xi wave 6, C2: they changed every frame or draw and, in the key, made
// the record a miss): the fog's start, end and density, its colour and the texture factor (D3DCOLORs), as the render
// states would hold them for the draw. A record makes its fog's levels, its colour and its program's REG2 (the texture
// factor) from them at every run, as begin makes them from the render states.
typedef struct WlD3d8Z4Per {
    float fog_start, fog_end, fog_density;
    uint32_t fog_color, tfactor;
} WlD3d8Z4Per;
// `per` NULL: the device's own render states' values
bool wl_d3d8_z4_run(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8External *x, const float world[16], uint64_t lskey,
                    const WlD3d8Z4Per *per, unsigned *why);
const char *wl_d3d8_z4_compare_sent(void);
// (xi W5-1, 2026-11-25; docs/wii/zone-raw-design.md, the spike) A record's state as a raw GX display list made from the FIFO
// bytes of its capture draw (wl_gx_direct_raw_*): wl_d3d8_z4raw_begin after wl_d3d8_z4_capture (every shadow forgotten, the
// ring marked), wl_d3d8_z4raw_compile after the capture draw's list call (the ring marked again, the span filtered and kept
// in the record); a run (wl_d3d8_z4_run) with wl_d3d8_z4raw_use(true) calls that list in place of the record's setters, the
// draw's own values (fog, texture factor, matrices, lights) loaded as before. A record without a list runs as before.
enum { WL_D3D8_Z4RAW_WHYS = 12 };
typedef struct WlD3d8Z4RawStats {
    uint64_t begun, no_mark, compiled, kept_ops, runs, fell_back, layout_refused, call_refused;
    uint64_t why[WL_D3D8_Z4RAW_WHYS]; // (gx_raw.h's WL_GX_RAW_*: the compiles refused)
    uint64_t list_bytes, span_max, freed_late;
    uint32_t first_missing; // (the first register an "incomplete" lacked: gx_raw.h)
    // (the registers the compiles were refused for: gx_raw.h's WL_GX_RAW_REF_* | register, by count; 0 none)
    struct { uint32_t ref, why; uint64_t n; } refs[8];
    uint64_t refs_other; // (refused for a register past the table's eight)
} WlD3d8Z4RawStats;
void wl_d3d8_z4raw_arm(bool on);
void wl_d3d8_z4raw_use(bool on);
bool wl_d3d8_z4raw_used(void); // (the last run was raw)
void wl_d3d8_z4raw_begin(void);
void wl_d3d8_z4raw_compile(WlD3d8Z4Rec *r); // (r NULL: the capture ended without a record)
bool wl_d3d8_z4raw_has(const WlD3d8Z4Rec *r);
void wl_d3d8_z4raw_stats(WlD3d8Z4RawStats *out);
const char *wl_d3d8_z4raw_why_name(unsigned why);
// ---- (xi packet runtime, slice 2; docs/wii/packet-runtime-design.md 3.1, 3.3-3.6, with the critique's C1, C2, C5, C6, C8,
// C10) ------------------------------------------------------------------------------------------------------------------
// A record's raw list split into a program list and a list each texture map (gx_raw.h's wl_gx_raw_split), both kept in a store
// by their bytes (gx_pkt.h), at the record's making: wl_d3d8_z4raw_split(true, cap) (FFXI_GX_ZPKT=2). A list over the store's
// cap, or a split refused, leaves the record its whole list. A run (wl_d3d8_z4_run) of a split record calls its lists in turn.
// `verify`: each split proven at its making (WlGxParser over both, the dry check's boots)
void wl_d3d8_z4raw_split(bool on, uint32_t cap_bytes, bool verify);
// whether the record's state is its program and map lists (or, with wl_d3d8_pkt_model, may be run as if it were)
bool wl_d3d8_z4_has_lists(const WlD3d8Z4Rec *r);
// the record's layout tag (the direct draw's: its vertex list's must be the same)
uint32_t wl_d3d8_z4_rec_tag(const WlD3d8Z4Rec *r);
// ---- (xi packet runtime, slice 3; docs/wii/packet-runtime-design.md section 8 "S3", the lever zpktx) ----------------------------
// The kinds of zone draw a capture keeps and a run takes beyond slice 2's, a bit each (0 none: the records and runs as before):
//  1 a lit draw whose light set is its instance's (a point light given, kept or left out by its distance from the draw's box: the
//    PS2's DrawBGModelWithPointLight; or brightvtx's half by the draw's vertices under the world-view): the record kept without a
//    light set, its set made at each run of the runtime by begin's own light step (light.c's gx_lights on the draw's lights, the
//    instance's world, the entry's box, range and vertices) and kept under every one of those (the entry, the lights' key, the
//    pass, the world's bytes); Z4's own run (wl_d3d8_z4_run) never takes such a record (WL_D3D8_Z4_EXT: the old path draws it);
//  2 a stage the program reads with no texture bound (its GX state begin's: combine passes CURRENT on, no map loaded): kept, the
//    stage's touch left out at a run (the caller checks the stage still has none: wl_d3d8_z4_rec_nonebound);
//  8 a light set not in the table at the runtime's run made there by begin's own light step on the draw's lights (as a capture
//    makes it) and entered in the table, instead of refused (W7-10: a turning camera's sets are new every frame).
// A run of a record of a kind whose bit is off is refused (WL_D3D8_Z4_EXT, WL_D3D8_PKT_EXT): a lever's window off is today's.
void wl_d3d8_z4_ext(uint32_t bits);
uint32_t wl_d3d8_z4_ext_get(void);
bool wl_d3d8_z4_rec_ilit(const WlD3d8Z4Rec *r);           // (bit 1's kind)
uint32_t wl_d3d8_z4_rec_nonebound(const WlD3d8Z4Rec *r);  // (bit 2's: the stages, a bit each, read with none bound)
// (bit 1) the sets made for an entry (a zone entry's identity, the caller's `owner`) forgotten: its release (another entry may be
// made at its address with other vertices)
void wl_d3d8_pkt_forget_owner(const void *owner);
typedef struct WlD3d8Z4SplitStats {
    uint64_t split, whole_kept[4], verified, verify_failed; // (whole_kept by gx_raw.h's WL_GX_RAW_SPLIT_*, [0] the store's cap)
    uint64_t made[2], shared[2], given_up, freed, refused_cap, refused_memory; // (the store's: P [0], M [1])
    uint32_t lists[2], bytes[2], peak_bytes, retiring, cap;
} WlD3d8Z4SplitStats;
void wl_d3d8_z4raw_split_stats(WlD3d8Z4SplitStats *out);
// The runtime: a zone draw whose record has its lists, drawn inside a segment (the PS2's packet CALLed): the record's lists
// called when it is not the record GX holds (the PS2's CONT), the instance's matrices loaded when the instance or its z bias
// class is not GX's (made once an instance and class from begin's own bodies: C2's projection and fog planes per instance),
// the light set and normal matrix, the fog and the texture factor when they differ from what GX holds, then the draw's vertex
// list `g` (its tag the record's). Every load is the direct layer's setter begin uses; nothing of the TEV, the maps, the raster
// or the layout is set by a setter inside a segment, and their shadows are forgotten once, at its exit.
// A segment opens at a draw when none is open (the device in a state to begin a draw, the direct layer's wl_gx_direct_pkt_ok,
// libogc's lazy bits owed written first, the viewport and scissor given), and is closed (wl_d3d8_pkt_exit) by the caller before
// anything else draws or sets the device; it is also closed and opened again at a draw that finds GX's state moved since the
// last (the shadows' epoch: another layer wrote GX) or another pass (`in->pass`).
typedef struct WlD3d8PktIn {
    const float *world;        // the draw's world (the back end's: world x view, the device's view the identity)
    uint32_t inst;             // the instance: another number whenever the world, VIEW, PROJECTION or the viewport moved
    uint32_t pass;             // the pass: another number whenever the device's projection or viewport were set again
    uint32_t zbias;            // the draw's ZBIAS (its render state, as begin's set_raster gives it: C10)
    uint64_t lskey;            // the light set (0 unlit)
    const WlD3d8Z4Per *per;    // the draw's own values (the fog's, the texture factor)
    // (slice 3) the zone entry the draw is of (its identity: the sets made at the run are kept by it), and what the device asks of the
    // caller to make a light set at the run (wl_d3d8_z4_ext's bits 1 and 8): the draw's lighting state given to the device (its lights,
    // the material, the ambient and the lighting states, the fixed function's vertex format, as the whole path gives them) and the
    // entry's whole external draw into `full` (its box, colour range and vertices); false: not given (the draw refused). NULL: never
    const void *owner;
    bool (*give)(void *ctx, WlD3d8External *full);
    void *ctx;
} WlD3d8PktIn;
enum {
    WL_D3D8_PKT_OK = 0,
    WL_D3D8_PKT_NOLISTS, // the record has no lists (the caller's slice-1 path)
    WL_D3D8_PKT_NOLIST,  // no vertex list of the record's layout
    WL_D3D8_PKT_STATE,   // the device not in a state to begin (a draw open, a batch, a flush owed, GX touched)
    WL_D3D8_PKT_LIGHT,   // the light set not known, or another half
    WL_D3D8_PKT_RANGE,   // colour 0's range not the set's
    WL_D3D8_PKT_DEPTH,   // the world's depth of another kind
    WL_D3D8_PKT_EYE,     // the eye of another kind
    WL_D3D8_PKT_TARGET,  // the target's draw sent an EFB copy
    WL_D3D8_PKT_TEXTURE, // a texture's copy moved or was written
    WL_D3D8_PKT_CALL,    // the vertex list's call refused (its shape not the layout's)
    WL_D3D8_PKT_EXT,     // (slice 3) a record of a kind whose zpktx bit is off
    WL_D3D8_PKT_MADE,    // (slice 3) the light set made at the run refused: not GX's, or not the record's (its half, eye, material)
    WL_D3D8_PKT_PALETTE, // (xi P3 step 3) a palette record's blocks not had (the caller's composition refused: no memory)
    WL_D3D8_PKT_WHY_COUNT
};
enum {
    WL_D3D8_PKT_EXIT_MISS = 0, // a draw of the zone's not drawn here (the whole path next)
    WL_D3D8_PKT_EXIT_ENTRY,    // a device entry from elsewhere (the game's calls, another walk's)
    WL_D3D8_PKT_EXIT_PRESENT,  // the frame's end
    WL_D3D8_PKT_EXIT_MOVED,    // GX's state moved behind the segment (another layer's write: the epoch)
    WL_D3D8_PKT_EXIT_PASS,     // another pass (the projection or viewport set again)
    WL_D3D8_PKT_EXIT_DRY,      // a dry check's draw
    WL_D3D8_PKT_EXIT_REFUSED,  // a draw refused after the segment had sent its state (the target, a texture, the call)
    WL_D3D8_PKT_EXIT_KIND,     // (P3) a draw of the other kind (a zone draw after characters', or the reverse): never one segment
    WL_D3D8_PKT_EXIT_COUNT
};
typedef struct WlD3d8PktStats {
    uint64_t draws, cont, enters, exits[WL_D3D8_PKT_EXIT_COUNT], refused[WL_D3D8_PKT_WHY_COUNT];
    uint64_t lists_called, pos_loads, proj_loads, set_loads, nrm_loads, fog_loads, reg2_loads, inst_made, class_made;
    uint64_t lazy_entry, lazy_entry_bits, lazy_exit, lazy_exit_bits, close_bits, model_runs;
    uint64_t dry, dry_reset;
    uint64_t guarded; // (segments the device's own guard closed: an entry the caller had not closed it for)
    // (slice 3) bit 1: the instance's sets found kept and made, the draws of such records; bit 8: the table's sets made at the run;
    // bit 2: the draws of records with a stage read with none bound; the sets the device asked the caller for and was not given
    uint64_t iset_kept, iset_made, ilit_draws, set_made, nonebound_draws, not_given, iset_evicted;
    // (zpktfast) the instances' sets made in one light step; at the dry check's draws, those found or made the fast way compared
    // with begin's step then d3d8_ff_known's, and of them different
    uint64_t fast_made, fast_dry, fast_dry_different;
} WlD3d8PktStats;
bool wl_d3d8_pkt_draw(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8External *x, const WlD3d8PktIn *in,
                      const struct WlGxDirectList *g, unsigned *why);
void wl_d3d8_pkt_exit(WlD3d8Device *dev, unsigned cause);
bool wl_d3d8_pkt_open(void);
void wl_d3d8_pkt_stats(WlD3d8PktStats *out);
const char *wl_d3d8_pkt_why_name(unsigned why);
const char *wl_d3d8_pkt_exit_name(unsigned cause);
// (C8) the next wl_d3d8_pkt_draw a dry check's: its state sent as a hit's (`reset`: the held identities forgotten first, a full
// reload; else as the segment left them) and its vertex list not called; the caller reads GX's registers then, closes the segment
// and has begin draw the same
void wl_d3d8_pkt_dry_next(bool reset);
// (the host's tests) a record without lists run as if its setters were its lists (the replay, its fog and texture factor left to
// the runtime's own loads): the runtime's logic on the host, which has no FIFO to make lists from
void wl_d3d8_pkt_model(bool on);
// (xi packet runtime, zpktfast, 2026-11-26; docs/wii.md "The zone's hit made straight") bit 1: an instance's light set (zpktx 1)
// found by the sets' index (a tag and use a set, 768 bytes: not a scan of every set, some 54 KB read at every lamp's draw), and
// where it is made, begin's light step with no vertices and d3d8_ff_known's in one (light.c d3d8_ff_lamp: the lamps made once, the
// world-view the instance's, gx_lights asked once with the range). A set is still its key's in every field. With the dry check
// (wl_d3d8_pkt_dry_next) every such set is compared with begin's step then d3d8_ff_known's (WlD3d8PktStats.fast_dry). 0: as before
void wl_d3d8_pkt_fast(uint32_t bits);
uint32_t wl_d3d8_pkt_fast_get(void);
// (tests) 0 none, else a bit each: 0 a record's lists not called when it is not the held one (CONT always), 1 the position matrix
// not loaded at another instance, 2 the light set not loaded at another set, 3 the fog not loaded when it moved, 4 the texture
// factor not loaded when it moved, 5 the projection loaded once a segment (a pass's, not the instance's: C2), 6 the exit's forget left
// out, 7 an instance's set kept whatever its world, 8 (zpktfast) the one light step without colour 0's range
extern uint32_t wl_d3d8_pkt_mutation;
// (tests) 0 none; else a bit (1u << n) each: 0 a run's textures not touched; 1 its position matrix moved; 2 its normal matrix
// not made; 3 the fog's planes not the draw's; 4 the light set not asked (any taken); 5 a record's texture binds not replayed;
// 6 its raster (blend, z, fog) not replayed; 7 the draw's fog values and texture factor not given (the record's zeros)
extern uint32_t wl_d3d8_z4_mutation;
// ---- (xi packet runtime for the characters, P3 step 1; docs/wii.md "Characters on the packet runtime, P3 step 1") ------------
// A character group (host/gxchars.c's stage B walk: a segment of a mesh, both halves read by index from the caller's arrays) drawn
// as the zone's records are drawn, in a segment of the zone's protocol (a segment holds draws of one kind: a zone draw closes a
// character segment and the reverse, WL_D3D8_PKT_EXIT_KIND):
//  - its state a Z4 record captured from an indexed external draw (wl_d3d8_cpkt_capture before the whole path's begin, the record
//    taken by wl_d3d8_z4_take after its first half's list call): the record's setters as Z4's, its raw list made from the span with
//    the arrays' bases and the vertex cache's invalidates left out (gx_raw.h's wl_gx_raw_filter_indexed) and split into program and
//    map lists in the zone's store; the TEV programs it names in a table of the characters' own (wl_d3d8_cpkt_reset gives them up);
//  - its light set from the characters' table (wl_d3d8_cpkt_arm's slots), kept under the caller's key (the device's lights, the
//    material, the ambient, the lighting states, VIEW and PROJECTION as the caller's state has them) by begin's own light step at a
//    whole-path draw (wl_d3d8_cpkt_set_next, mode 1); mode 2 compares begin's step with the set kept (the dry check's item 4);
//  - its instance's matrices from the instance slot (the zone's pkt_class: begin's own bodies), the set and normal matrix, the fog
//    and the texture factor where GX holds another, then for each half its arrays (the direct layer's setters, begin's) and the
//    segment's vertex list (its shape the record's).
void wl_d3d8_cpkt_arm(bool on, uint32_t sets);
void wl_d3d8_cpkt_capture(WlD3d8Device *dev, uint64_t lkey);
void wl_d3d8_cpkt_set_next(uint64_t lkey, unsigned mode);
int wl_d3d8_cpkt_set_half(uint64_t lkey); // the set kept under lkey: its half (0 or 1), -1 none
void wl_d3d8_cpkt_reset(void);            // the characters' programs and light sets given up (their records first: the caller's)
unsigned wl_d3d8_cpkt_programs(void);
unsigned wl_d3d8_cpkt_programs_cap(void); // (xi P3 round 2) the programs' table's slots
// (xi P3 round 2) the allocator of the characters' tables (the programs and the light sets), before wl_d3d8_cpkt_arm: bytes zeroed,
// never given back (NULL, the default: the heap's calloc; the caller's takes MEM1's idle arena first). Their bytes in the stats
void wl_d3d8_cpkt_mem(void *(*alloc)(size_t bytes));
bool wl_d3d8_z4_rec_indexed(const WlD3d8Z4Rec *r);
uint64_t wl_d3d8_z4_rec_shape(const WlD3d8Z4Rec *r); // (an indexed record's vertex list shape: wl_gx_direct_list_shape's at its capture)
bool wl_d3d8_z4_rec_half(const WlD3d8Z4Rec *r);
// (xi P3 step 3) a palette record's vertex shape (a palette draw's capture, WlD3d8External.palette: 0 lit, 1 unlit with coordinate
// 0, 2 unlit with none, as wl_d3d8_external_palette_shape), -1 a record of today's arrays
int wl_d3d8_z4_rec_palette(const WlD3d8Z4Rec *r);
typedef struct WlD3d8CpktIn {
    const float *world;         // the instance's world-view (the back end's world x view; the device's view the identity)
    uint32_t inst, pass, zbias; // as WlD3d8PktIn's
    uint64_t lkey;              // the light set's key (0 unlit)
    const WlD3d8Z4Per *per;     // the group's own values (the fog's, the texture factor)
    const void *texcoord;       // the coordinates (both halves'), 8 bytes a vertex
    const void *position[2], *normal[2]; // each half's arrays, 12 bytes a vertex
    uint8_t halves;             // 1 or 2
    uint8_t inval0;             // GX's vertex cache emptied before the first half (the whole path's rule: its arrays not the last drawn)
    const struct WlGxDirectList *list; // the segment's vertex list (its shape the record's)
    // (xi P3 step 3, a palette record's: W5-5's group drawn by GX's matrix palette) position[0] and normal[0] the mesh's bind columns
    // (both halves read them), list the segment's palette list of the record's shape; blocks(owner, P, N, lit, out) the halves'
    // palette blocks for the position matrix and normal matrix the run loads (the class's: begin's numbers, as a palette draw's
    // begin gives them to its caller, wl_d3d8_external_matrices), out[h] each half's (96-byte entries, the normal matrix at +48)
    int (*blocks)(void *owner, const float P[12], const float N[9], int lit, const float *out[2]);
    void *owner;
} WlD3d8CpktIn;
bool wl_d3d8_cpkt_draw(WlD3d8Device *dev, WlD3d8Z4Rec *r, const WlD3d8CpktIn *in, unsigned *why);
// (the dry check, after a wl_d3d8_cpkt_draw that wl_d3d8_pkt_dry_next made a dry one: its state and first half's arrays sent, nothing
// drawn) the second half's arrays set and sent as the draw's second half sets them, for the caller to read the arrays' registers again
void wl_d3d8_cpkt_dry_half(WlD3d8Device *dev, const WlD3d8CpktIn *in);
// why a character group's capture was not armed at its begin (the Z4 capture's "unarmed"): the first of the indexed rule's tests
// that held, in its order. (A vertex shader is none of them: every shader of this device is a declaration for the fixed function,
// wl_d3d8_create_vertex_shader making no program, and the whole path draws a character group under the declaration of its
// streams, gfx_gx.c decl_of; before P3 step 1's fix of c265 the rule asked for none, as the zone's direct draws' does, and every
// character capture was unarmed by it)
enum {
    WL_D3D8_CPKT_UNARM_DIRECT = 0, // a direct draw's (the zone's arrays), not one read by index
    WL_D3D8_CPKT_UNARM_GATHER,     // the arrays gathered (dynlit's sources)
    WL_D3D8_CPKT_UNARM_COLORS,     // a register's colour words at each vertex
    WL_D3D8_CPKT_UNARM_STENCIL,    // a stencil plan (STENCILENABLE)
    WL_D3D8_CPKT_UNARM_PROCESSOR,  // lit by the processor, not GX
    WL_D3D8_CPKT_UNARM_PENDING,    // a point light's choice not made
    WL_D3D8_CPKT_UNARM_POINT,      // a point light given or left out (the set the instance's)
    WL_D3D8_CPKT_UNARM_BYVTX,      // brightvtx's half by the vertices
    WL_D3D8_CPKT_UNARM_MATERIAL,   // the vertex's colour the material
    WL_D3D8_CPKT_UNARM_PALCOLOR,   // (xi P3 step 3) a palette draw's colour words made the channels' registers (an unlit draw's)
    WL_D3D8_CPKT_UNARM_COUNT
};
const char *wl_d3d8_cpkt_unarmed_name(unsigned why);
typedef struct WlD3d8CpktStats {
    uint64_t draws, halves, captured, cap_refused, sets_kept, sets_found, sets_missing, sets_compared, sets_different;
    uint64_t not_lit, dry_halves, set_refused;
    uint64_t unarmed[WL_D3D8_CPKT_UNARM_COUNT]; // (captures not armed at their begin, by why)
    uint64_t pal_captured, pal_draws, pal_halves; // (xi P3 step 3) palette records made, palette draws run, their halves
    uint64_t current_refused; // (xi P3 step 3) runs of today's records refused, GX's current matrix a palette draw's and their lists not setting it
    uint32_t programs, sets_live;
    uint32_t table_bytes; // (xi P3 round 2) the programs' and light sets' tables
} WlD3d8CpktStats;
void wl_d3d8_cpkt_stats(WlD3d8CpktStats *out);
// (xi P3 step 3, the dry check) the position and normal matrices the last dry draw of a palette record composed its blocks for
// (false: the last dry draw was not a palette record's), for the caller to compare with the whole path's (wl_d3d8_external_matrices)
bool wl_d3d8_cpkt_dry_matrices(float pos[3][4], float nrm[3][3]);
// (tests) bits of the characters' own steps: 0 the second half drawn from the first half's arrays (no re-point), 1 the set's half not
// compared with the record's, 2 the light set not loaded at another set (the last group's colours kept); (xi P3 step 3) 3 a palette
// run's position and normal matrices not forgotten after its lists (the next run believes GX holds its class's), 4 a palette
// record's second half called with the first half's block, 5 a record's lists taken as writing no matrix indices (a run of today's
// arrays after a palette draw refused); the shared steps take wl_d3d8_pkt_mutation's bits
extern uint32_t wl_d3d8_cpkt_mutation;

// ---- (xi nui, 2026-11-26) the interface drawn natively into GX (runtime/portable/gx_nui.c, docs/wii.md "The interface natively
// into GX (nui)"). The device is asked once a segment (the view), once a recipe (a material's GX configuration) and once a texture
// change (its cache's entry, bound), never per draw: the quads' words go into the FIFO by wl_d3d8_nui_quad, the state by the
// recipe's GX setters (gx_native.h). Each derivation is d3d8_draw's for a screen-space XYZRHW DIFFUSE TEX1 strip the upwriter
// takes (up_check, up_state_ok, words_layout), from the device's state as gfx_gx.c set it for such a draw; nothing is drawn.
typedef struct WlD3d8NuiView {
    float proj[4][4];  // the orthographic projection d3d8_draw makes for it (2 / width, -2 / height)
    float vp[4];       // the viewport d3d8_view_apply(dev, true) sends: x, y, width, height
    uint32_t sc[4];    // its scissor: x, y, width, height
    float zscale, bias; // the depth's scale (z / zscale) and d3d8_depth_bias
    uint8_t tg_reset;  // the coordinates whose texgen GX held was not the identity (put back by the caller's layout)
} WlD3d8NuiView;
// The view of the device's current target, viewport and scissor for such draws, the frame opened, the target's EFB taken and GX
// begun where it was dirty, as d3d8_draw does before its state; false: the device does not draw them by the upwriter's way now
// (the upwriter off, a diagnostic or trace on, immediate mode open, a stencil plan or depth remap for them)
bool wl_d3d8_nui_view(WlD3d8Device *dev, WlD3d8NuiView *out);
typedef struct WlD3d8NuiRaster {
    uint8_t ztest, zfunc, zwrite, zearly; // wl_gx_direct_zmode, wl_gx_direct_zcompare_early
    uint8_t acomp, aref;                  // wl_gx_direct_alpha_compare
    uint8_t bmode, bsrc, bdst, blogic;    // wl_gx_direct_blend_ex (blogic: WL_GX_LO_CLEAR for every mode but WL_GX_BM_LOGIC)
    uint8_t cupd, aupd, cull, dither;     // wl_gx_direct_color_update, _cull, _dither
} WlD3d8NuiRaster;
typedef struct WlD3d8NuiRecipe {
    WlTevProgram tev;   // the program d3d8_combine made (not applied)
    WlD3d8NuiRaster r;  // d3d8_raster_apply's values (the fog off: a fog table refuses)
    uint8_t colors, texcoords; // the layout's (d3d8_draw's, before d3d8_ff_words_layout)
    uint8_t bind, bind_alpha;  // bit 0: stage 0's texture bound to map 0, to map 4 as its alpha map (combine's)
    uint8_t tex_kind;          // stage 0's texture's kind the program was made for (wl_d3d8_nui_texture's; 0 none read)
    float scale[2];            // stage 0's coordinates times these (up_emit's su, sv)
} WlD3d8NuiRecipe;
// 0: the recipe of the device's current state made (out), stage 0's texture looked up and bound as combine binds it; else why not
// (1 the vertex format or a program, 2 the vertices' fog or stage 0's coordinates, 3 combine refused, 4 a program the words are not
// made for, 5 a fog table, 6 a stencil plan or depth remap, 7 a cube or volume texture)
unsigned wl_d3d8_nui_recipe(WlD3d8Device *dev, WlD3d8NuiRecipe *out);
// Stage 0's texture `im` (NULL: none) with these sampler states (ADDRESSU, ADDRESSV, MAGFILTER, MINFILTER, MIPFILTER as gfx_gx.c's
// set_stages gives them) set as the device's stage 0 and looked up in its cache (converted where it must be, its watch asked, as a
// draw's lookup does): the entry (NULL: none, or one the native way does not take: linear, a cube or volume, no copy for want of
// room) and its kind (1 | contents << 1 | alpha map << 3, the program's key's)
void *wl_d3d8_nui_texture(WlD3d8Device *dev, const WlD3d8Image *im, const uint32_t sampler[5], uint8_t *kind);
// the entry wl_d3d8_nui_texture gave bound as a recipe's program reads it (bind, bind_alpha: its bits), the device's own bind
void wl_d3d8_nui_bind(WlD3d8Device *dev, void *texture, uint8_t bind, uint8_t bind_alpha);
// One quad (a strip of four XYZRHW DIFFUSE TEX1 vertices at mem, 28 bytes apart) into the FIFO as up_emit writes it: the map
// (gfx_gx.c's WlD3d8UpMap), the view's bias and depth scale, the recipe's coordinates (tex: 1 sent, su, sv their scales)
void wl_d3d8_nui_quad(const uint8_t *mem, const WlD3d8UpMap *map, float zscale, float bias, uint32_t tex, float su, float sv);
// The native way's segment over: what the device believes GX holds above the platform's shadows forgotten (the program applied)
void wl_d3d8_nui_leave(WlD3d8Device *dev);
// ---- (xi zonegx, 2026-11-27) the zone natively into GX (draw_zgx.inc; the port's host/zonegx.inc, gfx_gx.c gfx_gx_zgx_*). Cold
// makers only: a material's derivation (wl_d3d8_external_begin's for a direct draw, made and not sent), an instance's class (its
// transform unit for a world and a z bias), the segment's view; the caller sends GX through the platform's shadowed setters.
enum {
    WL_D3D8_ZGX_OK = 0,
    WL_D3D8_ZGX_SHAPE,   // not a direct fixed-function draw of the device's (a program, pre-transformed, blended vertices)
    WL_D3D8_ZGX_STATE,   // a stencil plan, vertex fog, the raster refused
    WL_D3D8_ZGX_DEPTH,   // the composite's depth is not of begin's kinds
    WL_D3D8_ZGX_COMBINE, // a sphere or volume map
    WL_D3D8_ZGX_CPULIT,  // the processor's lights (a point light GX cannot give exactly, a light too bright to be exact)
    WL_D3D8_ZGX_COLORS,  // a colour the vertices do not give, a register's word at every vertex
    WL_D3D8_ZGX_COORDS,  // a coordinate set or texgen the direct lists do not hold
    WL_D3D8_ZGX_TEXTURE, // more than stage 0, or stage 0's texture linear, paletted, a cube or volume
    WL_D3D8_ZGX_WHY_COUNT
};
typedef struct WlD3d8ZgxMat {
    WlTevProgram tev;          // the program begin's combine makes (not applied)
    WlD3d8NuiRaster r;         // d3d8_raster_apply's values but the fog's
    uint8_t fog_type;          // fog_apply's type (0 none); its shape, planes and colour the draw's
    WlGxDirectLayout layout;   // the layout d3d8_ff_words_layout sends
    uint32_t tag;              // the direct list's tag the layout records and calls (ext_direct_tag's)
    uint8_t bind, bind_alpha;  // stage 0's texture to map 0, its alpha map to map 4 (combine's)
    uint8_t has_tex, tex_kind; // stage 0 read, and its texture's kind the program was made for
    void *tex0;                // its texture (the device's: wl_d3d8_nui_bind's) as the derivation found it
    uint32_t sampler[5];       // stage 0's ADDRESSU, ADDRESSV, MAGFILTER, MINFILTER, MIPFILTER as the draw gave them
    bool ortho;
    // the light set begin's light step made for the draw (lit): GX's lights, the material, the half and its test of another range
    bool lit, vtx_material, eye, half, used_range, half_fast, inst;
    uint8_t market_why;         // a terrain draw given native approximation, or an lmake's CPU-light refusal
    float lh_a[3], lh_b[3], c_lo[3], c_hi[3];
    WlGxDirectLighting lighting; // (its normal matrix the instance's: wl_d3d8_zgx_lights)
    uint32_t material;
} WlD3d8ZgxMat;
typedef struct WlD3d8ZgxClass {
    bool ortho, eye, flip;
    float pos[3][4], proj[4][4], pos_e[3][4], proj_e[4][4], fn, ffar;
    float wvm[16], nwv[9];
} WlD3d8ZgxClass;
// the segment's view (the frame opened, the target's EFB taken, GX begun where dirty, the texgens put back): its viewport and scissor
bool wl_d3d8_zgx_view(WlD3d8Device *dev, float vp[4], uint32_t sc[4]);
// a material of the device's state now (as gfx_gx.c set it for a zone draw of the entry x): WL_D3D8_ZGX_OK made, else why not
unsigned wl_d3d8_zgx_make(WlD3d8Device *dev, const WlD3d8External *x, WlD3d8ZgxMat *m, bool market);
// Cold list for a Z1 strip taken by market lighting. Uses the original nine-word records in strip order.
uint32_t wl_d3d8_zgx_strip_room(WlD3d8Device *dev, uint32_t tag, uint32_t n);
bool wl_d3d8_zgx_strip_record(WlD3d8Device *dev, uint32_t tag, const uint32_t *words, uint32_t n,
                              void *memory, uint32_t bytes, WlGxDirectList *out);
// Approximation uses a different half for rendering; a CPU-lit strip leaves the following draw with half off.
void wl_d3d8_zgx_market_committed(WlD3d8Device *dev);
// (zonegx 2) a light set made alone for the device's lights now and world-view wv: m's light set's fields (lit .. material) as
// wl_d3d8_zgx_make makes them; WL_D3D8_ZGX_OK, else CPULIT, COLORS or SHAPE. Under a kept recipe of the draw's key alone
unsigned wl_d3d8_zgx_lmake(WlD3d8Device *dev, const WlD3d8External *x, const float wv[16], WlD3d8ZgxMat *m);
// an instance's class for world-view wv (the device's world) and z bias: begin's position matrix, projection, fog planes, its eye form
// where lit_eye; the device's world and world-view the instance's. false: a depth not of begin's kinds
bool wl_d3d8_zgx_class(WlD3d8Device *dev, const float wv[16], uint32_t zbias, bool lit_eye, WlD3d8ZgxClass *c);
// the material's lights sent with the class's normal matrix (the normal matrix alone where GX holds the rest)
void wl_d3d8_zgx_lights(const WlD3d8ZgxMat *m, const WlD3d8ZgxClass *c, bool eye);
// the fog fog_apply would send for the material, the class and the draw's values
void wl_d3d8_zgx_fog(const WlD3d8ZgxMat *m, const WlD3d8ZgxClass *c, float start, float end, float density, uint32_t color,
                     WlGxDirectFog *out);
// d3d8_ff_known's first test: lightheadroom's half exact for colour 0's range lo..hi, from a set's b and a
bool wl_d3d8_zgx_half_holds(const float lo[3], const float hi[3], const float b[3], const float a[3]);
// the fog sent as fog_apply sends it (NULL: none), the device's belief of it kept
void wl_d3d8_zgx_fog_set(const WlGxDirectFog *fog);
// a texture wl_d3d8_nui_texture gave looked at again (its copy the same, the write watch asked, its use stamped): false not so
bool wl_d3d8_zgx_touch(WlD3d8Device *dev, void *texture);
// (zonegx 3) a submesh's texture bind kept in the caller's plan: the device's entry, its copy's memories and key (the touch's), its
// shape, stage 0's six sampler states and the GX sampler d3d8_texture_bind makes of them, the recipe's map bits
typedef struct WlD3d8ZgxBind {
    void *t;
    const void *img[3];
    uint32_t key;
    uint32_t tss[6];
    WlGxSampler s;
    uint8_t shape, bind, bind_alpha;
    bool known, ok;
} WlD3d8ZgxBind;
// made right after wl_d3d8_nui_texture and wl_d3d8_nui_bind bound `texture` with the recipe's states (stage 0 the device's holding
// them); false: not kept (a paletted texture)
bool wl_d3d8_zgx_bind_keep(WlD3d8Device *dev, void *texture, uint8_t bind, uint8_t bind_alpha, WlD3d8ZgxBind *b);
// the kept bind sent as the lookup and wl_d3d8_nui_bind would send it (the touch first: its copy the same, the write watch asked,
// its use stamped; stage 0's LOD bias the same); false: nothing sent, the caller's lookup and bind
bool wl_d3d8_zgx_bind_send(WlD3d8Device *dev, const WlD3d8ZgxBind *b);
// (zonegx 3) the normal rows wl_d3d8_zgx_lights sends for class c (eye: the material's eye form)
void wl_d3d8_zgx_normal_rows(const WlD3d8ZgxClass *c, bool eye, float out[3][3]);
// (zonegx 3) a class kept across instances and frames: the device inputs it is made under besides its world-view, z bias and eye
// form (wl_d3d8_zgx_class_env), and the device's world and world-view left as a make leaves them (wl_d3d8_zgx_class_again)
#define WL_D3D8_ZGX_ENV_WORDS 39u
void wl_d3d8_zgx_class_env(const WlD3d8Device *dev, uint32_t out[WL_D3D8_ZGX_ENV_WORDS]);
void wl_d3d8_zgx_class_again(WlD3d8Device *dev, const float wv[16], const WlD3d8ZgxClass *c);
// the segment's draws counted as begin and the list call count them (at its end)
void wl_d3d8_zgx_counts(WlD3d8Device *dev, uint32_t draws, uint32_t vertices);
// the segment over: the device's beliefs above the platform's shadows forgotten
void wl_d3d8_zgx_leave(WlD3d8Device *dev, bool lit_half);
#ifdef __cplusplus
}
#endif

#endif
