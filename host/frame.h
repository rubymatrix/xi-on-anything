/*
 * FFXiMain past 60 fps (frame.c). The frame delta's users get the real
 * delta in sixtieths of a second, not at least one whole sixtieth a frame.
 * So the world keeps its speed at any frame rate.
 *
 * It is on only while the player's frame rate is Uncapped (divisor 0). 30
 * and 60 fps, and an addon's divisor (FastCS's 0, which runs cutscenes
 * fast), work as the game does them. But at any divisor of 0 the wait for
 * the server keeps wall-clock pace, or a zone change times out
 * (frame_net_wait).
 */
#pragma once

#include <stdint.h>

/*
 * Installs the hooks and reads FFXI_FPS_LIMIT (a frame cap while uncapped,
 * over the player's) and FFXI_FRAMELOG=1. A build that
 * tools/version/frame_sites.py has not seen keeps the game's pacing.
 */
void frame_setup(void);
/*
 * Called from the Present hook each frame.
 *   uncapped  the player's uncapped frame rate is in effect
 *   menus30   the menus out of the world keep their 30 fps pace (the
 *             player's 60 fps or uncapped there)
 *   limit     the player's cap while uncapped (Frame Rate 60, 120, 144; 0
 *             none). Each frame is waited out to an even pace.
 *             FFXI_FPS_LIMIT, when set, replaces it.
 *   unpaced   the game's divisor is 0, the player's or an addon's. The wait
 *             for the server then keeps wall-clock pace (frame_net_wait).
 */
void frame_present(int uncapped, int menus30, uint32_t limit, int unpaced);
/*
 * Whether this build can run uncapped at the game's speed. Config > Display
 * offers Uncapped only then.
 */
int frame_supported(void);
/*
 * The player's position and the camera's eye and look-at point, in world
 * units. Zeros for what is not there yet.
 */
void frame_motion(float pos[3], float cam[6]);
