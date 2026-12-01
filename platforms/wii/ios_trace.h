/*
 * The IOS calls in flight, for the watchdog's line on the screen. See
 * ios_trace.c.
 */
#pragma once

#include <stddef.h>

#include <gctypes.h>
#include <ogc/ipc.h>

/*
 * Writes a line on the oldest call still waiting for IOS, such as
 * "IOS: sdio/slot0 ioctlv 7 for 1234 ms (thread 5; 2 in flight, 81234
 * calls)", or "IOS idle". Returns how many calls are in flight. Reads only
 * memory: no IOS call, no lock.
 */
int xi_ios_in_flight(char *out, size_t n);
/*
 * Calls in flight from the game's threads, not the way out's own nor
 * libogc's drivers'. The exit's quiesce waits for this to reach 0.
 */
int xi_ios_busy_others(void);
/*
 * Calls in flight to the SD card (/dev/sdio), from any thread. The way out
 * shuts nothing down while one is running.
 */
int xi_ios_card_busy(void);

/* libogc's own calls, reached through the linker's --wrap. */
s32 __real_IOS_Open(const char *path, u32 mode);
s32 __real_IOS_Close(s32 fd);
s32 __real_IOS_Seek(s32 fd, s32 where, s32 whence);
s32 __real_IOS_Read(s32 fd, void *buf, s32 len);
s32 __real_IOS_Write(s32 fd, const void *buf, s32 len);
s32 __real_IOS_Ioctl(s32 fd, s32 ioctl, void *in, s32 len_in, void *io,
		     s32 len_io);
s32 __real_IOS_Ioctlv(s32 fd, s32 ioctl, s32 cnt_in, s32 cnt_io, ioctlv *argv);
