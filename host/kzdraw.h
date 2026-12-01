/*
 * KzObject::Draw as native code. FFXI_KZDRAW=1 (or the kzdraw lever) runs the
 * game's draw of a character model here: its render and stage states, texture
 * matrices, part loop and each part's lights and meshes. Device calls go
 * through d3d8_host_* instead of the COM thunks. Off by default.
 *
 * FFXI_KZDRAW_LIGHTS=1 sets an actor's lights once, not per part, as the PS2
 * does. FFXI_KZDRAW_DRY=1 runs the game's function and the native plan from the
 * same state and compares them; the game keeps its result.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* at the start (host64.c): the switches read, the wrap set when asked */
void kzdraw_setup(void);
/*
 *  host/levers.inc's kzdraw lever: 1 native, 0 the game's; -1 when this build
 *  has no wrap (or its constants differ)
 */
int kzdraw_set(int on);
int kzdraw_get(void);
/*
 *  its kzdrawlights lever: lights once (an actor's lights once, not each part)
 *  in the native function, 1 or 0; takes effect with kzdraw on
 */
int kzdraw_lights_set(int on);
int kzdraw_lights_get(void);
/* at each present (host64.c): the [kzdraw] line every 5 s while it is on */
void kzdraw_frame(void);
/*
 *  the dry check's totals: calls compared, the different ones, the first
 *  difference (tests/wii/kzdraw_test.c)
 */
void kzdraw_dry_counts(uint32_t *compared, uint32_t *different, char *first,
		       unsigned int first_n);

/* The translation's wrap and hook slots this module uses. */
extern GuestFn rt_wrap_kz_draw, rt_wrap_pose, rt_wrap_mesh_draw;
extern const GuestFn rt_orig_kz_draw, rt_orig_pose, rt_orig_mesh_draw;
extern GuestFn rt_wrap_shadow_ground;
