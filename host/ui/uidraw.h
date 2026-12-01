/*
 * Draws screens host64 shows before the game runs (sign-in). It uses the
 * graphics back end the game will use (gfx.h), on the SDL window the game
 * later takes over (user32_adopt_window), so there is one window and no
 * second device. It draws datui.h's quads, the game's own UI art.
 *
 * Main thread only, and only before the game creates its device.
 */
#pragma once

#include <stdint.h>

#include "datui.h"
#include "gfx.h"
#include "../../runtime/portable/gfx/gfx_queue.h" /* -DGFX_QUEUE: calls go via the render queue */

typedef struct UiTex {
	char name[24];
	uint32_t w, h;
	GfxTex *gpu;
	int smooth; /* 1: filtered, clamped; 0: point, wrap (game art) */
} UiTex;

/* The images of one DAT, by the names its quads carry. */
typedef struct UiTexSet {
	unsigned n;
	UiTex tex[32];
} UiTexSet;

/* Brings up the back end on sdl_window. 0 if it cannot (no Metal). */
int uidraw_open(void *sdl_window);
/* Drops the screens' back buffer; device and window stay for the game. */
void uidraw_close(void);

/*
 * Adds f's images category/names (a NULL-terminated list) to the set.
 * Returns the number added.
 */
unsigned uidraw_load(UiTexSet *set, const DatFile *f, const char *category,
		     const char *const *names);
/*
 * Adds an in-memory picture (RGBA, top row first) to the set as name,
 * smoothly filtered. Returns 1, or 0 on failure.
 */
int uidraw_load_rgba(UiTexSet *set, const char *name, const uint8_t *rgba,
		     uint32_t w, uint32_t h);
/*
 * Same, for a larger copy of an image the quads address in lw x lh
 * texels (a texture pack's 4x font). It replaces the set's image of that
 * name, if any.
 */
int uidraw_load_rgba_scaled(UiTexSet *set, const char *name,
			    const uint8_t *rgba, uint32_t w, uint32_t h,
			    uint32_t lw, uint32_t lh);
void uidraw_free(UiTexSet *set);

/*
 * Starts a frame at the window's pixel size (the back buffer follows it),
 * cleared to argb.
 */
void uidraw_begin(uint32_t argb, int *w, int *h);
/*
 * Draws quads whose images are in set, in order, blended over what is
 * there. Quads with other images are skipped.
 */
void uidraw_quads(const UiTexSet *set, const UiQuad *q, unsigned n);
/* A flat rectangle, argb (for fields' carets and the like). */
void uidraw_rect(float x0, float y0, float x1, float y1, uint32_t argb);
void uidraw_end(void);
