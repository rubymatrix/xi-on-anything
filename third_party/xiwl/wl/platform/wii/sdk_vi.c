// SPDX-License-Identifier: MIT
// VI calls whose libogc version differs from the SDK's in what the console shows (sdk_wii.h).
//
// The XFB is read by the video interface from memory, and the processor writes it through the uncached
// address. libogc's SYS_AllocateFramebuffer (libogc/system.c) takes it from malloc with no cache operation, so
// lines of that memory still dirty in the data cache from its earlier use are written back over the picture
// whenever the cache evicts them. The SDK's rule for memory another unit reads (Dolphin SDK os/OSCache.c,
// DCInvalidateRange; RVL SDK man os/Cache) is to drop it from the cache before handing it over.
#include <malloc.h>
#include <ogc/cache.h>
#include <ogc/system.h>
#include <ogc/video.h>

#include "wl/platform/wii/sdk_wii.h"

void *wl_sdk_vi_alloc_framebuffer(GXRModeObj *rmode) {
    if (!wl_sdk_ogc_on(WL_SDK_OGC_VI)) {
        return SYS_AllocateFramebuffer(rmode);
    }
    u32 size = (VIDEO_GetFrameBufferSize(rmode) + 31u) & ~31u;
    void *p = memalign(32, size);
    if (p != NULL) {
        DCInvalidateRange(p, size);
    }
    return p;
}
