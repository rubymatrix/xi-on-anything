/*
 * The zone on GX, PS2-style: FFXI_GX_ZONE=1, the zone's static vertex buffers'
 * draws kept as display lists of their own vertices and called, the game's
 * DrawBGModel setting every state as ever. On by default on the Wii, off
 * elsewhere; FFXI_GX_ZONE_DRY=1 checks the cache on any host.
 */
#pragma once
#include <stdint.h>

/*
 * at the start (host64.c, before the device is made): the switches read, the
 * cache made when asked
 */
void gxzone_setup(void);
/* whether it is armed (FFXI_GX_ZONE=1 or the dry check) */
int gxzone_on(void);
/*
 * host/levers.inc's gxzone lever: 1 paused (every draw the old path, the cache
 * kept), 0 back; -1 not armed at boot
 */
int gxzone_pause(int paused);
int gxzone_paused(void);
/*
 * at each present (host64.c): the frame's budget again, the cap kept, the log
 * line
 */
void gxzone_frame(void);
/*
 * the positions' box (lo[3], hi[3], in the model's space) of the zone draw
 * (buffer, its guest memory, first vertex, D3DPT, primitives) if the cache
 * holds its entry, without building one: 1, else 0 (not armed, paused, no entry
 * yet)
 */
int gxzone_box(uint32_t vb, uint32_t mem, uint32_t first, uint32_t prim,
	       uint32_t count, float out[6]);
/*
 * the cache's generation: another at every entry built or dropped, a pause or a
 * resume (a box gxzone_box gave stays the box while it is the same)
 */
uint32_t gxzone_gen(void);
