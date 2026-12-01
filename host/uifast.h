/*
 * Two small interface functions as native code:
 *  - kmitem: KmItem::Proc (wrap km_proc) with its tail, the 81-slot loop and
 *    the empty-slot count. FFXI_KMITEM=1 or the lever; FFXI_KMITEM_DRY=1 runs
 *    both and compares.
 *  - name2: the nameplate's second line (wrap name2_line). An empty string only
 *    sets the world matrix. FFXI_NAME2=1 or the lever; FFXI_NAME2_DRY=1 runs
 *    both and compares. Off by default.
 */
#pragma once

#include "guest.h"

/* at the start (host64.c): the variables read, the wraps set when asked */
void uifast_setup(void);
/*
 *  host/levers.inc's kmitem and name2: 1 native, 0 the game's; -1 when this
 *  build has no wrap, -2 held by the dry check
 */
int kmitem_set(int on);
int kmitem_get(void);
/*
 *  the PS2's m_UpdateCount gate on KmItem::Proc (FFXI_KMITEM_GATE=1, the kmgate
 *  lever): 1 on, 0 off; -1, -2 as above
 */
int kmgate_set(int on);
int kmgate_get(void);
int name2_set(int on);
int name2_get(void);
/*
 *  the dry checks' differences so far (item bytes, this+6/+8, a draw reached, a
 *  matrix), and their calls (the tests')
 */
unsigned int uifast_dry_bad(void);
unsigned int uifast_dry_calls(void);
/* at each present (host64.c): the [uifast] line every 5 s while one is on */
void uifast_frame(void);

/* The translation's wrap and hook slots this module uses. */
extern GuestFn rt_wrap_km_proc;
extern const GuestFn rt_orig_km_proc;
extern GuestFn rt_wrap_name2_line;
extern const GuestFn rt_orig_name2_line;
extern GuestFn rt_hook_name2_draw;
