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
/*
 * FFXI_D3D_TEX_ONCE: 1 when the device holds the only copy of t's texels and
 * t no longer names its guest bytes. The caller then frees those bytes.
 */
int gfx_tex_drop_guest(struct GfxTex *t);
/*
 * The 2004 PS2 client's memory alert: 1 while the textures' arena or MEM2's
 * room has no free piece of FFXI_GX_ALERT_KB (1024), as of the last present.
 */
int gfx_gx_mem_alert(void);
unsigned int gfx_gx_zgx_make(const struct GfxDraw *d, const struct GfxNative *x,
			     void *m, int market);
unsigned int gfx_gx_zgx_lmake(const struct GfxDraw *d,
			      const struct GfxNative *x, const float wv[16],
			      void *m);
int gfx_gx_zgx_view(const struct GfxDraw *d, float vp[4], uint32_t sc[4]);
void gfx_gx_zgx_leave(int lit_half);
void gfx_gx_zgx_books(const struct GfxDraw *d, uint32_t draws, uint32_t verts,
		      uint32_t lit_verts);
