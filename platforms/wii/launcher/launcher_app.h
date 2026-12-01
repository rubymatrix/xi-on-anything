/*
 * What the launcher program's parts share. The launcher is the card's
 * boot.dol. launcher_main.c starts it, reads the arguments, logs, runs
 * FFXI_WII_UPDATE for network tests and starts the game. launcher_wii.c
 * draws the menus with GX and reads the controllers. launcher_update.c is
 * the "Check for updates" screen over the updater in update/.
 */
#pragma once

#include <stdint.h>

#include "launcher_core.h"

#define XL_DIR "sd:/apps/xi-on-anything"
#define XL_GAME_DOL XL_DIR "/xi-on-anything.dol"
#define XL_SETTINGS XL_DIR "/settings.ini"

/*
 * A line to Dolphin's log, the card's launcher.log, the network stream
 * (net=), and the screen while the text console shows.
 */
void xl_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Brings the network up once, for the updater. 0, or IOS's error. */
int xl_net_up(void);
/* A power button or the PC's QUIT was pressed: the menus leave. */
int xl_stop_asked(void);

/* The menus, until Play (XI_LA_PLAY) or Exit (XI_LA_EXIT). */
int xl_gfx_init(void);
void xl_gfx_shutdown(void);
int xl_menu(struct XiLauncher *l, int had_file);
/* settings.ini's settings, or the defaults. *had: the card has the file. */
void xl_settings_load(struct XiLSettings *s, int *had);
/* Drawing the screens share. x, y in the 640 x 480 column; rgba 0xRRGGBBAA. */
void xl_frame_begin(const char *heading);
/* The frame shows at the next retrace. */
void xl_frame_end(const char *hints);
int xl_text(int x, int y, uint32_t rgba, const char *s, int big);
int xl_text_width(const char *s, int big);
int xl_text_fit(int x, int y, uint32_t rgba, const char *s, int w, int right);
void xl_rect(int x, int y, int w, int h, int radius, uint32_t rgba);
/* The frame's presses (XI_LI_*). */
uint32_t xl_poll(void);

/* "Check for updates" for the settings' game folder, over the menu's screen. */
void xl_update_screen(const struct XiLauncher *l);

#define XL_GOLD 0xE8C877FFu
#define XL_WHITE 0xF2F0E8FFu
#define XL_GREY 0x8C96AAFFu
#define XL_DIM 0x56607AFFu
#define XL_PANEL 0x18284ACCu
#define XL_ROW 0x2E4A80FFu
#define XL_RED 0xE0705AFFu
#define XL_GREEN 0x2F6B45FFu
