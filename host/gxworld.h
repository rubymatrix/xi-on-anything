/*
 * The zone instance natively: the game's KO_MapLocation::DrawBGModel done from
 * the host for each instance its model pick (the lod_pick hook) hands over,
 * instead of by the translation. FFXI_GX_WORLD=1 turns it on; it is on by
 * default on the Wii. FFXI_GX_WORLD_DRY=1 checks it on any host.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/*
 * once, after the device exists (host64.c, beside gxzone_setup): the switches
 */
void gxworld_setup(void);
/*
 * once a frame (host64.c's Present hook): the windowed factor asked again, the
 * dry check's last body finished, the log
 */
void gxworld_frame(void);
/*
 * whether it acts on picks (armed and the build has its addresses): lod_pick
 * asks it before the scene renderer
 */
int gxworld_on(void);
/*
 * at the lod_pick hook: the rest of DrawBGModel done here for the model the
 * pick chose (after host64.c's level of detail) and 0 returned, so the game's
 * own goes to its end; or the model, the game drawing it (left: a gate, paused,
 * or the dry check)
 */
uint32_t gxworld_pick(Guest *g, uint32_t model);
/*
 * the lever (host/levers.inc gxworld): paused (1) every instance the game's
 * again, at once (the game's caches are what it left: nothing to put back); -1
 * not armed at boot
 */
int gxworld_pause(int paused);
int gxworld_paused(void);
/*
 * the dry check's memory held (bytes): three device states made once, and the
 * two draw records, grown to the largest instance's draws and kept (the
 * "[gxworld]" line's "held")
 */
uint32_t gxworld_dry_held(void);
/*
 * zonecull (host/levers.inc): a submesh whose gxzone list box (host/gxzone.c)
 * is wholly outside the view frustum is not drawn (it would have drawn no
 * pixel; the PS2's DrawBGModel VisibleCheck of each group). Off by default
 * (FFXI_GX_ZONECULL=1 on at boot); the "[gxworld]" line counts the boxes and
 * those outside either way (with FFXI_GX_WORLD_LOG=1). -1 not armed
 */
int gxworld_cull_set(int on);
int gxworld_cull_get(void);
/*
 * (zonegx) the zone natively into GX (host/zonegx.inc; FFXI_GX_ZONEGX=1, the
 * lever zonegx): on (1) or off (0) from the next frame's zone; -1 not in this
 * build or no memory
 */
int gxworld_zonegx_set(int on);
int gxworld_zonegx_get(void);
