/*
 * _ftol natively: the CRT's float-to-int helper (the "ftol" wrap) as native
 * code with the translation's exact result. FFXI_FTOL=1 or the ftolnat lever
 * turns it on. Off by default.
 */
#pragma once
#include <stdint.h>

#include "guest.h"

/* The translation's slot for the wrap (recomp.py --wraps). */
extern GuestFn rt_wrap_ftol;

/* At start-up (host64.c): reads FFXI_FTOL and sets the wrap when asked. */
void ftol_setup(void);
/*
 * The ftolnat lever (host/levers.inc): 1 native, 0 the translation's.
 * Returns -1 when this build has no wrap.
 */
int ftol_set(int on);
int ftol_get(void);
/* At each present (host64.c): a [ftol] line every 5 s while it is on. */
void ftol_frame(void);
