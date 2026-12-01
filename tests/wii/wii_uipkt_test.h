/* The translated functions tests/wii/wii_uipkt_test.c links with. */
#pragma once

#include "guest.h"
#include "gfx.h"

#if defined(UIPKT_MUTATE)
extern int uipkt_mut;
#endif
void f_10120790(struct Guest *g);
void f_1011fe10(struct Guest *g);
void f_101203f0(struct Guest *g);
void f_1011d030(struct Guest *g);
void f_1011d060(struct Guest *g);
void f_10026ad0(struct Guest *g);
void __real_gfx_draw(const GfxDraw *d);
