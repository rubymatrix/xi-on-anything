/*
 * The Wii's controllers, read through WPAD. app_wii.c starts WPAD and the
 * way out shuts it down. Two threads scan, one at a time under one lock:
 * the game's once a frame (sdl_wii.c), and main_wii.c's watchdog every
 * 50 ms, which keeps HOME working while the game is loading.
 */
#pragma once

#include <stdint.h>

#include "wii_pad.h"

/*
 * Scans the controllers and notes how long HOME has been held on any
 * Remote or Classic Controller. The game's scan passes in for Remote 1's
 * reading. The watchdog's passes NULL: only it writes to the Remotes (the
 * pointer's format), since the way out may park the game's thread in an
 * IOS call. A moment's error keeps the last reading (xi_pad_grace).
 */
void xi_wii_pads_scan(struct XiPadIn *in);

/* Milliseconds HOME has been held as of the last scan, 0 if up. */
uint32_t xi_wii_pads_home_ms(void);

/* Start held on GameCube port 1 as of the last scan. */
int xi_wii_pads_gc_start(void);

/* The game's scans: how many, their time and the longest, in ticks. */
void xi_wii_pads_cost(uint32_t *polls, uint64_t *ticks, uint32_t *max_ticks);
