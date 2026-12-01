// SPDX-License-Identifier: MIT
// The Wii build's replacements for libogc calls that do not do what the Nintendo SDK's do (libogc 3.1.0
// against the RVL SDK 3.2 and the Dolphin SDK; the audit, call by call, is wl/platform/README.md's
// "libogc vs the SDK"). Each area's replacement is on by default and has a switch that gives libogc's call
// back: an empty file in the title folder (xbox/runtime's boot reads them before the video starts), WL_XB_<NAME>
// on the host, where the switches only matter to the arithmetic below (the host has no libogc).
//
// The arithmetic is portable so the host's tests check it against the SDK's numbers; the calls that touch
// the hardware are in wii/sdk_<area>.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// The areas, as bits of the switch word. A set bit keeps libogc's call.
typedef enum {
    WL_SDK_OGC_GX = 1u << 0, // "ogcgx": the display copy's vertical scale (GX_GetYScaleFactor's, its line count)
    WL_SDK_OGC_OS = 1u << 1, // "ogcos": libogc's mutexes, semaphores and interrupt locks as they are
    WL_SDK_OGC_VI = 1u << 2, // "ogcvi": the XFB from SYS_AllocateFramebuffer
    WL_SDK_OGC_SD = 1u << 3, // "ogcsd": the SD card's calls, unlocked
    WL_SDK_OGC_PAD = 1u << 4,  // "ogcpad": an empty GameCube port never PAD_Reset (libogc's PAD_Read alone)
    WL_SDK_OGC_DPAD = 1u << 5, // "ogcdpad": opposite +Control Pad directions passed on together (libogc's wiiuse)
} WlSdkOgcArea;

// Gives libogc's calls back for `areas` (a set of WlSdkOgcArea bits); 0 (the default): the SDK's everywhere.
void wl_sdk_ogc_set_libogc(uint32_t areas);
extern uint32_t wl_sdk_ogc_libogc_bits; // (read in place by the hot inlines: wii/sdk_wii.h)
uint32_t wl_sdk_ogc_libogc(void);
// true: the area's SDK replacement is in use
bool wl_sdk_ogc_on(WlSdkOgcArea area);

// The switch file names and host variables of each area, for a caller that reads them (xbox/runtime's boot).
typedef struct {
    WlSdkOgcArea area;
    const char *file; // in the title folder
    const char *env;  // on the host
} WlSdkOgcSwitch;
extern const WlSdkOgcSwitch wl_sdk_ogc_switches[];
extern const uint32_t wl_sdk_ogc_switch_count;

// ---- GX: the display copy's vertical scale (the SDK's GXGetYScaleFactor and GXSetDispCopyYScale) --------------
// The XFB lines a display copy of `efb_height` EFB lines makes at the 8.8 fixed-point step `step` (256: one
// to one; GXSetDispCopyYScale's return, its __GXGetNumXfbLines).
uint32_t wl_sdk_gx_xfb_lines(uint32_t efb_height, uint32_t step);
// The step GXSetDispCopyYScale writes (BP 0x4E) for the scale `vscale`.
uint32_t wl_sdk_gx_y_step(float vscale);
// The largest scale whose copy of `efb_height` lines fits `xfb_height` lines (GXGetYScaleFactor).
float wl_sdk_gx_y_scale_factor(uint16_t efb_height, uint16_t xfb_height);

// Reads the switches from the folder `dir` (an empty file per area, sdk_ogc.c's table; on the host the
// variables too), sets them, and logs the areas that took libogc's calls back.
void wl_sdk_ogc_options(const char *dir);
