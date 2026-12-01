/*
 * The hit clock's probes: the performance monitor read at the entry and exit
 * of each part of one zone or character runtime hit in N (FFXI_WII_HITCLOCK=1).
 * They are built only for the console with XI_WII_HITCLOCK=1; elsewhere they
 * compile to nothing.
 */
#pragma once
#if defined(__has_include)
#if __has_include("wl/platform/hitclock.h")
#include "wl/platform/hitclock.h"
#if defined(WL_HITCLOCK_BUILT)
#define XI_HITCLOCK_PROBES 1
#endif
#endif
#endif
#if defined(XI_HITCLOCK_PROBES)
#define HC_HIT_BEGIN(kind) wl_hitclock_hit_begin(kind)
#define HC_HIT_END(kind) wl_hitclock_hit_end(kind)
#define HC_BEGIN(part) wl_hitclock_begin(part)
#define HC_END(part) wl_hitclock_end(part)
#define HC_DRAWN() wl_hitclock_drawn()
#else
/* The parts' names are xiwl's: a build without it has none to evaluate. */
#define HC_HIT_BEGIN(kind) ((void)sizeof(#kind))
#define HC_HIT_END(kind) ((void)sizeof(#kind))
#define HC_BEGIN(part) ((void)sizeof(#part))
#define HC_END(part) ((void)sizeof(#part))
#define HC_DRAWN() ((void)0)
#endif
