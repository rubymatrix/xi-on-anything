/*
 * The scene renderer's hooks into the game (scene.c). While the scene setting
 * is on, the graphics back end (gfx_world_draw) draws the zone's instances, as
 * the game picks them, in place of the game's own draws.
 */
#pragma once
#include <stdint.h>

/*
 * Call once, after the device exists. Checks the setting, the back end's
 * support and the build's addresses.
 */
void scene_setup(void);
/*
 * Called from host64's Present hook. The frame is done and the next one starts
 * empty.
 */
void scene_frame(void);
/*
 * Called from host64's level-of-detail hook (1017cb9c, 2026-09-03) after the
 * game picks a model. Takes the instance, the model the game will draw, its
 * light list, and whether it rides the moving sub-map. Returns the model the
 * game should draw: 0 when the scene renderer took the instance.
 */
uint32_t scene_zone_pick(uint32_t inst, uint32_t model, uint32_t lights,
			 int moving);
