// SPDX-License-Identifier: MIT
// The switches of the libogc replacements and their portable arithmetic (sdk_ogc.h).
#include "wl/platform/sdk_ogc.h"

#include <stdio.h>
#include <stdlib.h>

#include "wl/platform/fs.h"
#include "wl/platform/platform.h"

uint32_t wl_sdk_ogc_libogc_bits; // the areas that keep libogc's call

const WlSdkOgcSwitch wl_sdk_ogc_switches[] = {
    {WL_SDK_OGC_GX, "ogcgx", "WL_XB_OGCGX"},
    {WL_SDK_OGC_OS, "ogcos", "WL_XB_OGCOS"},
    {WL_SDK_OGC_VI, "ogcvi", "WL_XB_OGCVI"},
    {WL_SDK_OGC_SD, "ogcsd", "WL_XB_OGCSD"},
    {WL_SDK_OGC_PAD, "ogcpad", "WL_XB_OGCPAD"},
    {WL_SDK_OGC_DPAD, "ogcdpad", "WL_XB_OGCDPAD"},
};
const uint32_t wl_sdk_ogc_switch_count = sizeof wl_sdk_ogc_switches / sizeof wl_sdk_ogc_switches[0];

void wl_sdk_ogc_set_libogc(uint32_t areas) {
    wl_sdk_ogc_libogc_bits = areas;
}

uint32_t wl_sdk_ogc_libogc(void) {
    return wl_sdk_ogc_libogc_bits;
}

bool wl_sdk_ogc_on(WlSdkOgcArea area) {
    return (wl_sdk_ogc_libogc_bits & (uint32_t)area) == 0;
}

void wl_sdk_ogc_options(const char *dir) {
    char flag[WL_FS_PATH_MAX];
    char said[64];
    size_t n = 0;
    uint32_t areas = 0;
    said[0] = '\0';
    for (uint32_t i = 0; i < wl_sdk_ogc_switch_count; i++) {
        const WlSdkOgcSwitch *sw = &wl_sdk_ogc_switches[i];
        snprintf(flag, sizeof flag, "%s/%s", dir, sw->file);
        bool old = wl_platform_fs_exists(flag);
#if !defined(__wii__)
        old = old || getenv(sw->env) != NULL;
#endif
        if (old) {
            areas |= (uint32_t)sw->area;
            int w = snprintf(said + n, sizeof said - n, " %s", sw->file);
            n = w > 0 && (size_t)w < sizeof said - n ? n + (size_t)w : n;
        }
    }
    wl_sdk_ogc_set_libogc(areas);
    WL_LOG_I("sdk_ogc", "libogc's calls replaced by the SDK's%s%s", areas != 0 ? " but for" : " everywhere", said);
}

// The Dolphin SDK's __GXGetNumXfbLines (GXFrameBuf.c): (h - 1) * 256 / step + 1 lines, one more when the step
// is a reduction between 1/2 and 1 whose odd part divides the height (the copy's filter then reaches one more
// line), at most 1024. libogc's halves the step while it is ODD (the SDK's while it is even), so for a step
// with a factor of two the two disagree on that last line.
uint32_t wl_sdk_gx_xfb_lines(uint32_t efb_height, uint32_t step) {
    if (efb_height == 0 || step == 0) {
        return 0;
    }
    uint32_t lines = (efb_height - 1u) * 0x100u / step + 1u;
    if (step > 0x80u && step < 0x100u) {
        uint32_t odd = step;
        while (odd % 2u == 0) {
            odd /= 2u;
        }
        if (efb_height % odd == 0) {
            lines++;
        }
    }
    return lines > 0x400u ? 0x400u : lines;
}

uint32_t wl_sdk_gx_y_step(float vscale) {
    return (uint32_t)(256.0f / vscale) & 0x1FFu;
}

// GXGetYScaleFactor: the scale is XFB lines over EFB lines (libogc's starts from its inverse, EFB over XFB,
// and returns the last scale it tried, not the last that fit: a PAL 528-line EFB on a 574-line XFB gets the
// step 235 and a 575-line copy, one line past the XFB, where the SDK's gives 236 and 572 lines).
float wl_sdk_gx_y_scale_factor(uint16_t efb_height, uint16_t xfb_height) {
    if (efb_height == 0 || xfb_height == 0) {
        return 1.0f;
    }
    uint32_t target = xfb_height;
    float scale = (float)xfb_height / (float)efb_height;
    uint32_t lines = wl_sdk_gx_xfb_lines(efb_height, wl_sdk_gx_y_step(scale));
    while (lines > xfb_height && target > 1u) {
        target--;
        scale = (float)target / (float)efb_height;
        lines = wl_sdk_gx_xfb_lines(efb_height, wl_sdk_gx_y_step(scale));
    }
    float fit = scale;
    while (lines < xfb_height) {
        fit = scale;
        target++;
        scale = (float)target / (float)efb_height;
        lines = wl_sdk_gx_xfb_lines(efb_height, wl_sdk_gx_y_step(scale));
    }
    return fit;
}
