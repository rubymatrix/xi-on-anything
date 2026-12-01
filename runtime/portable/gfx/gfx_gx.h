/*
 * The Wii's GX back end's calls for d3d8.c, beside gfx.h's: where the game
 * made a target, and the zone drawn natively into GX.
 */
#pragma once
#include <stdint.h>

struct GfxDraw;
struct GfxNative;
struct GfxTex;

void gfx_gx_target_site(struct GfxTex *t, uint32_t ra, uint32_t up);
unsigned int gfx_gx_zgx_make(const struct GfxDraw *d, const struct GfxNative *x,
			     void *m, int market);
unsigned int gfx_gx_zgx_lmake(const struct GfxDraw *d,
			      const struct GfxNative *x, const float wv[16],
			      void *m);
int gfx_gx_zgx_view(const struct GfxDraw *d, float vp[4], uint32_t sc[4]);
void gfx_gx_zgx_leave(int lit_half);
void gfx_gx_zgx_books(const struct GfxDraw *d, uint32_t draws, uint32_t verts,
		      uint32_t lit_verts);
