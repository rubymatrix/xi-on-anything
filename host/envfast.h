/*
 * XiColorEnv's fog and light getters as native code (wraps env_fog, env_dist,
 * env_light, env_clip), bit for bit with the translation. The envget lever or
 * FFXI_ENVGET=1 sets all four; FFXI_ENVGET_DRY=1 runs both on every call and
 * compares. Off by default.
 */
#pragma once

#include "guest.h"

/* at the start (host64.c): the variables read, the wraps set when asked */
void envfast_setup(void);
/*
 *  host/levers.inc's envget: 1 native, 0 the game's; -1 when this build has no
 *  wraps, -2 held by the dry check
 */
int envfast_set(int on);
int envfast_get(void);
/* the dry check's differences so far, and its calls (the tests') */
unsigned int envfast_dry_bad(void);
unsigned int envfast_dry_calls(void);
/* at each present (host64.c): the [envfast] line every 5 s while it is on */
void envfast_frame(void);

/* The translation's wrap and hook slots this module uses. */
extern GuestFn rt_wrap_env_fog, rt_wrap_env_dist, rt_wrap_env_light,
	rt_wrap_env_clip;
extern const GuestFn rt_orig_env_fog, rt_orig_env_dist, rt_orig_env_light,
	rt_orig_env_clip;
