/*
 * The IOS calls in flight, for the watchdog's line on the screen: which
 * device, which request, which thread, and since when. IOS answers one
 * request at a time per device, and the card and network threads all wait on
 * it. When a run stops, this shows whether a call never came back.
 *
 * libogc's synchronous calls are wrapped by the linker (build_wii.py passes
 * -Wl,--wrap=IOS_Open and so on). The SD card (libfat over /dev/sdio) and the
 * network (/dev/net/ip/top) go through them. IOS_IoctlvFormat is varargs and
 * not wrapped; the network's send and receive use it, and net_wii.c makes
 * those non-blocking.
 *
 * Slots are written with interrupts off and read by the watchdog without a
 * lock, so their fields are accessed with atomic builtins.
 */
#include "ios_trace.h"

#include <stdio.h>
#include <string.h>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "exit_wii.h"

#define SLOTS 16
#define FDS 32

struct Call {
	const char *op; /* NULL: free. Stored last, with release order. */
	s32 fd, req;
	u64 since;
	lwp_t thread;
};

static struct Call g_calls[SLOTS];
static char g_dev[FDS][28]; /* the path each fd was opened with */
static u32 g_total;

static int enter(const char *op, s32 fd, s32 req)
{
	u32 level = IRQ_Disable();

	__atomic_store_n(&g_total,
			 __atomic_load_n(&g_total, __ATOMIC_RELAXED) + 1,
			 __ATOMIC_RELAXED);
	for (int i = 0; i < SLOTS; ++i) {
		struct Call *c = &g_calls[i];

		if (__atomic_load_n(&c->op, __ATOMIC_RELAXED))
			continue;
		__atomic_store_n(&c->fd, fd, __ATOMIC_RELAXED);
		__atomic_store_n(&c->req, req, __ATOMIC_RELAXED);
		c->since = gettime();
		__atomic_store_n(&c->thread, LWP_GetSelf(), __ATOMIC_RELAXED);
		__atomic_store_n(&c->op, op, __ATOMIC_RELEASE);
		IRQ_Restore(level);
		return i;
	}
	IRQ_Restore(level);
	return -1;
}

static void done(int i)
{
	if (i >= 0)
		__atomic_store_n(&g_calls[i].op, NULL, __ATOMIC_RELEASE);
}

/*
 * The way out's quiesce (exit_wii.h): once it has begun, a game thread parks
 * here before a new call, except a card call. Card calls come from inside
 * libfat, which holds the volume's and the cache's locks between calls. A
 * thread parked there would hold them for ever and block the log's and the
 * card's close. So card calls finish, and the quiesce waits for them.
 */
static int card_path(const char *path)
{
	return path && !strncmp(path, "/dev/sdio", 9);
}
static int card_fd(s32 fd)
{
	return fd >= 0 && fd < FDS && !strncmp(g_dev[fd], "sdio", 4);
}
static void gate(s32 fd, const char *path)
{
	if (!xi_wii_exiting() || !xi_wii_exit_parkable())
		return;
	if (path ? card_path(path) : card_fd(fd))
		return;
	xi_wii_exit_park("an IOS call");
}

s32 __wrap_IOS_Open(const char *path, u32 mode)
{
	gate(-1, path);
	int i = enter("open", -1, 0);
	s32 fd = __real_IOS_Open(path, mode);

	done(i);
	if (fd >= 0 && fd < FDS && path)
		snprintf(g_dev[fd], sizeof(g_dev[fd]), "%s",
			 strncmp(path, "/dev/", 5) ? path : path + 5);
	return fd;
}
s32 __wrap_IOS_Close(s32 fd)
{
	gate(fd, NULL);
	int i = enter("close", fd, 0);
	s32 r = __real_IOS_Close(fd);

	done(i);
	return r;
}
s32 __wrap_IOS_Seek(s32 fd, s32 where, s32 whence)
{
	gate(fd, NULL);
	int i = enter("seek", fd, 0);
	s32 r = __real_IOS_Seek(fd, where, whence);

	done(i);
	return r;
}
s32 __wrap_IOS_Read(s32 fd, void *buf, s32 len)
{
	gate(fd, NULL);
	int i = enter("read", fd, len);
	s32 r = __real_IOS_Read(fd, buf, len);

	done(i);
	return r;
}
s32 __wrap_IOS_Write(s32 fd, const void *buf, s32 len)
{
	gate(fd, NULL);
	int i = enter("write", fd, len);
	s32 r = __real_IOS_Write(fd, buf, len);

	done(i);
	return r;
}
s32 __wrap_IOS_Ioctl(s32 fd, s32 ioctl, void *in, s32 len_in, void *io,
		     s32 len_io)
{
	gate(fd, NULL);
	int i = enter("ioctl", fd, ioctl);
	s32 r = __real_IOS_Ioctl(fd, ioctl, in, len_in, io, len_io);

	done(i);
	return r;
}
s32 __wrap_IOS_Ioctlv(s32 fd, s32 ioctl, s32 cnt_in, s32 cnt_io, ioctlv *argv)
{
	gate(fd, NULL);
	int i = enter("ioctlv", fd, ioctl);
	s32 r = __real_IOS_Ioctlv(fd, ioctl, cnt_in, cnt_io, argv);

	done(i);
	return r;
}

static const char *call_op(int i)
{
	return __atomic_load_n(&g_calls[i].op, __ATOMIC_ACQUIRE);
}

static u32 total(void)
{
	return __atomic_load_n(&g_total, __ATOMIC_RELAXED);
}

int xi_ios_in_flight(char *out, size_t n)
{
	u64 now = gettime(), oldest = 0;
	int k = -1, count = 0;
	struct Call c;

	for (int i = 0; i < SLOTS; ++i) {
		if (!call_op(i))
			continue;
		++count;
		u64 age = now - g_calls[i].since;

		if (k < 0 || age > oldest) {
			k = i;
			oldest = age;
		}
	}
	if (k < 0) {
		snprintf(out, n, "IOS idle (%u calls)", (unsigned int)total());
		return 0;
	}
	c.op = call_op(k);
	c.fd = __atomic_load_n(&g_calls[k].fd, __ATOMIC_RELAXED);
	c.req = __atomic_load_n(&g_calls[k].req, __ATOMIC_RELAXED);
	c.thread = __atomic_load_n(&g_calls[k].thread, __ATOMIC_RELAXED);
	/* It may have come back meanwhile. */
	if (!c.op) {
		snprintf(out, n, "IOS idle (%u calls)", (unsigned int)total());
		return 0;
	}
	const char *dev =
		c.fd >= 0 && c.fd < FDS && g_dev[c.fd][0] ? g_dev[c.fd] : "?";
	snprintf(out, n,
		 "IOS: %s %s %d for %u ms (thread %u; %d in flight, %u calls)",
		 dev, c.op, (int)c.req,
		 (unsigned int)ticks_to_millisecs(oldest),
		 (unsigned int)c.thread, count, (unsigned int)total());
	return count;
}

int xi_ios_busy_others(void)
{
	int n = 0;

	for (int i = 0; i < SLOTS; ++i) {
		lwp_t t = __atomic_load_n(&g_calls[i].thread, __ATOMIC_RELAXED);

		if (call_op(i) && t != LWP_THREAD_NULL &&
		    xi_wii_exit_thread_parkable(t))
			++n;
	}
	return n;
}

int xi_ios_card_busy(void)
{
	int n = 0;

	for (int i = 0; i < SLOTS; ++i)
		if (call_op(i) &&
		    card_fd(__atomic_load_n(&g_calls[i].fd, __ATOMIC_RELAXED)))
			++n;
	return n;
}
