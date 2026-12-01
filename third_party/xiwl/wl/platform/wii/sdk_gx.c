// SPDX-License-Identifier: MIT
// GX calls whose libogc version differs from the SDK's in what the console does (sdk_wii.h).
//
// The display copy's vertical scale. libogc's GX_GetYScaleFactor starts from the inverse of the SDK's scale
// (EFB lines over XFB lines), returns the last scale it tried rather than the last that fit, and its line
// count halves the step while it is odd where the SDK's does while it is even (Dolphin SDK GXFrameBuf.c,
// GXGetYScaleFactor and __GXGetNumXfbLines; RVL SDK man gx/Framebuffer/GXGetYScaleFactor). With the EFB and the
// XFB the same height (NTSC, EURGB60, 480p) both give the step 256; a PAL 528-line EFB on a 574-line XFB gets
// 235 from libogc, a 575-line copy into a 574-line XFB (one line written past it), and 236 (572 lines) from
// the SDK's.
#include <ogc/gx.h>

#include "wl/platform/wii/sdk_wii.h"

u32 wl_sdk_gx_disp_copy_y_scale(u16 efb_height, u16 xfb_height) {
    if (!wl_sdk_ogc_on(WL_SDK_OGC_GX)) {
        return GX_SetDispCopyYScale(GX_GetYScaleFactor(efb_height, xfb_height));
    }
    f32 scale = wl_sdk_gx_y_scale_factor(efb_height, xfb_height);
    // libogc's writes BP 0x4E and the copy's scale-enable bit as the SDK's (the step 256 / scale, enabled when
    // not 256); its line count is ignored: it reads the copy source's height, which the caller sets after
    (void)GX_SetDispCopyYScale(scale);
    return wl_sdk_gx_xfb_lines(efb_height, wl_sdk_gx_y_step(scale));
}
