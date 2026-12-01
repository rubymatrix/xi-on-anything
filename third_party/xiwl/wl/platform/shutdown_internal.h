// SPDX-License-Identifier: MIT
// What the backends' wl_platform_exit shares (shutdown.c). Not for programs.
#pragma once

#include "wl/platform/platform.h"

// The wind-down every exit starts with, once: the shutdown hooks, then the audio output and the
// motors stopped. A second caller waits here for the first to leave the program.
void wl_platform_shutdown_prepare(WlExitTarget target);

// Forgets the hooks and that an exit was under way (host tests, which survive an exit).
void wl_platform_shutdown_reset(void);

// The Wii's (video_wii.c): the screen darkened before leaving, as the RVL Reset and Shutdown guide 4.2 asks
// before a reset or shutdown (VISetBlack, VIFlush, VIWaitForRetrace), so no frame is scanned half updated on
// the way out. The retraces waited for by their count, 100 ms at most (an exit with the retrace interrupt
// off goes on). Nothing before wl_platform_video_init.
void wl_platform_video_black_for_exit(void);
