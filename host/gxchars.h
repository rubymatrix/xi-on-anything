/*
 * Characters on GX, PS2-style: the game's character meshes kept once in a cache
 * of the host's own and skinned natively each frame into arrays the back end
 * draws (d3d8.c's native tag, gfx_gx.c), the game's own mesh draw (f_1002dc10)
 * still walking the mesh and setting every state. Off unless FFXI_GX_CHARS=1
 * (and a back end that draws them: the Wii's), or FFXI_GX_CHARS_DRY=1 (the
 * check: the game draws, its skinned buffers compared with ours).
 */
#pragma once
#include <stdint.h>

struct Guest;

#if defined(FFXI_WII)
/*
 * gfx_gx.c's frame keys: the presents so far, and a frame named as a number or
 * as v<visit>+<k> (k frames after a crowd visit began).
 */
uint64_t gfx_gx_frames(void);
long gfx_gx_frame_parse(const char *s);
long gfx_gx_frame_abs(long key);
#endif
/*
 * once, from scene_setup: the switches (wrapped 0: the build has no mesh_draw
 * wrap or scene addresses, and a switch set is said to do nothing)
 */
void gxchars_setup(int wrapped);
/* whether a mesh draw should be offered (gxchars_mesh_draw) */
int gxchars_on(void);
/*
 * A character mesh draw (mesh_draw's wrap, scene.c): res the mesh's resource,
 * model its CYyModel, pal and nb the actor's own bone palette (scene.c's
 * search: 0 for the game's current one). 1: drawn (the game's own draw run with
 * the arrays, or in the dry check); 0: the caller runs the game's draw as
 * before.
 */
int gxchars_mesh_draw(struct Guest *g, uint32_t res, uint32_t model,
		      uint32_t pal, uint32_t nb);
/* once a frame (scene_frame) */
void gxchars_frame(void);
/*
 * host/levers.inc's gxchars lever: stage A paused or back (0). -1: not set up
 * at boot (FFXI_GX_CHARS=1 arms it), nothing done.
 */
int gxchars_pause(int paused);
int gxchars_paused(void);
/*
 * host/levers.inc's gxcharsb lever: stage A (1) or stage B (2) from the next
 * mesh, one boot (the cache, ring and hook the same; a mesh's program made at
 * its first walk, its segments' lists kept while it is). -1: not set up at boot
 * (FFXI_GX_CHARS=1 or 2 arms it) or no stage B in this build, nothing done.
 */
int gxchars_stage(int stage);
int gxchars_stage_get(void);
/*
 * host/levers.inc's charssil lever: in stage B a mesh whose draw
 * would run the silhouette pass (the player's projected shadow: the shadow mode
 * 1, the distance under 4, the model's target) is walked here too, its
 * silhouette drawn as a group of each segment's ops into the shadow target
 * (Begin once, End once a mesh: f_10033800/f_10033a70 as the game's), not left
 * to stage A. 1 on, 0 off (the default). -1: no stage B or no silhouette
 * addresses in this build, or not set up at boot (FFXI_GX_CHARS=2 arms it;
 * FFXI_GX_CHARS_SIL=1 sets it at the start).
 */
int gxchars_sil_set(int on);
int gxchars_sil_get(void);
/*
 * the game's heap block [lo, hi) freed (host64.c's heap_free hook): the meshes
 * read from it given up
 */
void gxchars_freed(uint32_t lo, uint32_t hi);
/*
 * host/levers.inc's palskin lever: a stage B mesh the palette skin takes is not
 * skinned by the processor: its group packets carry the mesh's bind columns and
 * each segment half is drawn by the segment's display list of matrix bytes and
 * indices, whose own indexed loads take the half's palette block's entries (the
 * actor's bones composed with the draw's matrices) into GX's ten matrices
 * (gfx.h struct GfxPalSkin). 1 on, 0 off (every mesh skinned as before). -1:
 * not armed at boot, nothing done.
 */
int gxchars_palskin_set(int on);
int gxchars_palskin_get(void);
/*
 * (tests) the palette skin's mutations, a bit each (host/gxchars.c's list); 0
 * none
 */
extern uint32_t gxchars_palskin_mutation;
