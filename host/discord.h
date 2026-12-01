/*
 * Discord Rich Presence (discord.c): shows the character, job and zone on
 * the player's Discord profile, over the Discord client's local IPC
 * socket. FFXI_DISCORD=0 turns it off. FFXI_DISCORD_APP_ID picks the
 * application, else the built-in one is used. FFXI_DISCORD_NAME=0 leaves
 * out the character's name. The activity clears when the game exits,
 * because Discord sees the socket close.
 */
#pragma once

/*
 * Reads the settings. Nothing connects until the first frame of the
 * sign-in screen or the game.
 */
void discord_init(void);
/*
 * Called from the Present hook on the game thread, guest lock held. Every
 * few seconds it reads the game state and sends it if it changed. It
 * connects and reconnects to Discord on its own.
 */
void discord_frame(void);
/*
 * Called from the sign-in screen's loop before the game runs. Shows
 * "Signing in" without reading game memory.
 */
void discord_signin_frame(void);
