// SPDX-License-Identifier: MIT
// xbox/d3d8/device: render targets, for the guest layer.
//
// A texture's surface set as the render target (wl_d3d8_set_render_target) is drawn in GX's EFB at its origin,
// within its size, the back buffer parked meanwhile (wl/platform/gx_target.h); when another surface takes the
// EFB the target's pixels are copied out of it (an EFB copy, GX's RGBA8 or RGB565) into the device's own memory,
// and a later draw that samples a texture over the target's guest memory reads that copy. The guest's memory is
// not written: a title that reads it (a Lock of the surface or the texture, a copy by the processor) asks the
// device first with wl_d3d8_read_back, which writes the last picture into it in the surface's format. A title's
// own writes there (wl_d3d8_invalidate) make the guest's bytes the texture again.
#ifndef WL_XBOX_D3D8_DEVICE_TARGET_H
#define WL_XBOX_D3D8_DEVICE_TARGET_H

#include <stdint.h>

#include "xbox/d3d8/d3d8.h"

#ifdef __cplusplus
extern "C" {
#endif

// Writes the pictures of the targets over [va, va + bytes) into guest memory, in their surfaces' formats
// (A8R8G8B8, X8R8G8B8, R5G6B5, A1R5G5B5, X1R5G5B5, A4R4G4B4; swizzled or linear), waiting for the GPU first.
// WL_ERR_NOT_FOUND: no target there holds a picture the guest lacks (nothing to do); WL_ERR_UNSUPPORTED: one
// in another format (not written).
WlResult wl_d3d8_read_back(WlD3d8Device *dev, uint32_t va, uint32_t bytes);

#ifdef __cplusplus
}
#endif

#endif
