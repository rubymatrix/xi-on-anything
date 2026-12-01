/*
 * CalcLightMatrix as native code: an actor's five light records ranked and
 * blended, the best four into the device's slots, the top light, the area's
 * ambient and fog, the target flash and the fog render states, with the x87's
 * order and rounding. FFXI_CALCLIGHT=1 or the calclight lever turns it on;
 * FFXI_CALCLIGHT_DRY=1 runs both and compares. Off by default.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* at the start (host64.c): the variables read, the wrap set when asked */
void calclight_setup(void);
/* once a frame (host64.c): the [calclight] line every 5 s while it is on */
void calclight_frame(void);
/*
 *  host/levers.inc's calclight: 1 native, 0 the game's; -1 when this build has
 *  no wrap, -2 held by the dry check
 */
int calclight_set(int on);
int calclight_get(void);
/* the dry check's counts (tests) */
void calclight_dry_counts(uint32_t *compared, uint32_t *different);

/* The translation's wrap and hook slots this module uses. */
extern GuestFn rt_wrap_calc_light;
extern const GuestFn rt_orig_calc_light;
