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

#include <stddef.h>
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
/*
 * Display pacing (pace.h): frames are aimed at the display's refreshes and
 * move the world by the time between them. Off unless FFXI_DISPLAY_PACE=1.
 * It needs a back end that says when frames go up and can hold one until
 * its refresh. frame_display_able is 1 when it is on and this back end can.
 * frame_display_status writes its state in a few words, for the player.
 */
void frame_display_pace(int on);
int frame_display_able(void);
void frame_display_status(char *out, size_t n);
