/* Startup, arguments and the log for the port's Wii programs. See app_wii.h. */
#include "app_wii.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "log_behind.h"
#include "net_ring.h"
#include "net_stream.h"

#if defined(__wii__)
#include "exit_wii.h"
#include "ios_trace.h"
#include "loader/return_area.h"
#include "mmu_wii.h"
#include "plat.h"
#include <fat.h>
#include <gccore.h>
#include <ogc/cond.h>
#include <ogc/mutex.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/usbstorage.h>
#include <sdcard/wiisd_io.h>
#include <wiiuse/wpad.h>
#if defined(XI_WII_XIWL)
#include "wl/platform/fs.h"
#include "wl/platform/platform.h"
#endif

static void *g_xfb;
static int g_screen;

/*
 * The loader's stub. The Homebrew Channel (and wiiload through it) leaves its
 * reload code at 0x80001800, with "STUBHAXX" after the first word, and
 * libogc's exit jumps there. A copy is kept from the start and put back
 * before the jump, in case anything wrote over it. Dolphin booting the DOL
 * itself writes the signature with a 0 first word: then there is nothing to
 * go back to.
 */
#define LOADER_STUB 0x80001800u
/* Up to the OS globals at 0x80003000. This program starts at 0x80003F00. */
#define LOADER_STUB_SIZE 0x1800u
static u8 g_stub[LOADER_STUB_SIZE] __attribute__((aligned(32)));
static int g_have_stub;
/* A checksum of the copy itself, checked before the copy is used. */
static uint32_t g_stub_sum;

static uint32_t stub_sum(const u8 *p)
{
	uint32_t h = 2166136261u;

	for (uint32_t i = 0; i < LOADER_STUB_SIZE / 4u; ++i)
		h = (h ^ ((const uint32_t *)p)[i]) * 16777619u;
	return h;
}

static void keep_stub(void)
{
	if (g_have_stub)
		return;
	if (!memcmp((const void *)(LOADER_STUB + 4), "STUBHAXX", 8) &&
	    xi_return_read((const uint32_t *)LOADER_STUB)) {
		memcpy(g_stub, (const void *)LOADER_STUB, LOADER_STUB_SIZE);
		g_stub_sum = stub_sum(g_stub);
		g_have_stub = 1;
	}
}

int xi_wii_has_loader(void)
{
	return g_have_stub;
}

/*
 * Safe with interrupts off: no IOS, no lock. The stub is put back from the
 * copy when it differs (square 12 magenta), unless the copy itself changed
 * since the start (left as it is, square 12 cyan).
 */
void xi_wii_jump_to_loader(void)
{
	if (!g_have_stub)
		return;
	int how = XI_EXIT_OK;

	if (stub_sum(g_stub) != g_stub_sum)
		how = XI_EXIT_STUBCHANGED;
	else if (memcmp((const void *)LOADER_STUB, g_stub, LOADER_STUB_SIZE)) {
		memcpy((void *)LOADER_STUB, g_stub, LOADER_STUB_SIZE);
		DCFlushRange((void *)LOADER_STUB, LOADER_STUB_SIZE);
		ICInvalidateRange((void *)LOADER_STUB, LOADER_STUB_SIZE);
		how = XI_EXIT_RESTORED;
	}
	xi_wii_exit_stage(XI_EXIT_JUMP, how, NULL);
	((void (*)(void))LOADER_STUB)();
}

/*
 * Keeps the resident loader's area out of MEM2's arena before anything
 * carves from its top (Bluetooth's buffers, xiwl's claims). Called from the
 * game's main and from xi_wii_start for the plat-test.
 */
static int g_area_kept;
void xi_wii_keep_return_area(void)
{
	/*
	 * A loader's stub alone counts too: the area may hold a loader whose
	 * header was cut short, and the stub still copies from there.
	 */
	if ((xi_return_area_held() || xi_return_stub_is_loader()) &&
	    (uintptr_t)SYS_GetArena2Hi() > XI_RETURN_AT) {
		SYS_SetArena2Hi((void *)(uintptr_t)XI_RETURN_AT);
		g_area_kept = 1;
	}
}

void xi_wii_way_back_text(char *out, size_t n)
{
	const struct XiReturnArea *a = xi_return_area();
	const uint32_t *stub = (const uint32_t *)LOADER_STUB;
	uint32_t s[5];

	for (int i = 0; i < 5; ++i)
		s[i] = xi_return_read(&stub[i]);
	int signed_stub = s[1] == 0x53545542u && s[2] == 0x48415858u;
	const char *stub_is =
		!signed_stub		? "none (exit() instead)" :
		s[3] == XI_RETURN_MAGIC ? "this port's resident loader's" :
		s[3] == XI_RETURN_MAGIC_LEGACY ? "the legacy loader's" :
						 "the Homebrew Channel's";

	snprintf(
		out, n,
		"way back: the stub at 0x80001800 is %s (%08x %08x); the return area %s (magic %08x, %u KB, CRC %08x, port %u, run %u); MEM2's arena ends at %08x%s",
		stub_is, (unsigned int)s[0], (unsigned int)s[4],
		xi_return_area_valid() ? "holds this port's loader" :
		xi_return_area_held()  ? "holds a legacy loader" :
					 "is empty",
		(unsigned int)xi_return_read(&a->magic),
		(unsigned int)(xi_return_read(&a->dol_size) >> 10),
		(unsigned int)xi_return_read(&a->dol_crc),
		(unsigned int)xi_return_read(&a->port),
		(unsigned int)xi_return_read(&a->runs),
		(unsigned int)(uintptr_t)SYS_GetArena2Hi(),
		g_area_kept ? " (kept below the area from main's start)" :
		(xi_return_area_held() || xi_return_stub_is_loader()) ?
			      " (was below the area)" :
			      "");
}
#endif

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ARGS_MAX 64
static char *g_argv[ARGS_MAX];
static int g_argc;
/*
 * The card's log. Writers run on any thread, and the exit closes the log
 * under them. A writer counts itself in (g_log_users) and then reads
 * g_log_off. The close sets g_log_off, then waits for the count to reach 0
 * before its fclose (log_close). All three are shared without a lock, so
 * they are accessed with atomic builtins.
 */
static FILE *g_log;
static int g_log_off, g_log_users;

static FILE *log_file(void)
{
	return __atomic_load_n(&g_log, __ATOMIC_RELAXED);
}

int xi_wii_log_users(void)
{
	return __atomic_load_n(&g_log_users, __ATOMIC_RELAXED);
}

#if defined(__wii__)
#include "card_log.h"
/*
 * The way out's own lines once it has begun (exit_wii.h). They are kept here
 * rather than written from the logging thread: a game thread may be inside
 * libfat or the log's FILE, and the writer would wait on it for ever.
 * log_close writes them just before its fclose, on a bounded thread. Changed
 * with interrupts off.
 */
#define TAIL 8192u
static char g_tail[TAIL];
static uint32_t g_tail_n, g_tail_lost;
static int g_card_log_marked;
static void tail_put(const char *line)
{
	uint32_t n = (uint32_t)strlen(line);
	uint32_t level = IRQ_Disable();
	uint32_t at = __atomic_load_n(&g_tail_n, __ATOMIC_RELAXED);

	if (at + n + 1u <= TAIL) {
		memcpy(g_tail + at, line, n);
		g_tail[at + n] = '\n';
		__atomic_store_n(&g_tail_n, at + n + 1u, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&g_tail_lost, 1u, __ATOMIC_RELAXED);
	}
	IRQ_Restore(level);
}
/* Returns 1 when the line is the way out's own and went into the tail. */
static int log_to_tail(const char *line)
{
	if (!xi_wii_exiting() || xi_wii_exit_parkable())
		return 0;
	tail_put(line);
	return 1;
}
#endif

static FILE *log_enter(void)
{
	/* A full barrier: the flag is read after the count is seen. */
	__sync_fetch_and_add(&g_log_users, 1);
	FILE *f = __atomic_load_n(&g_log_off, __ATOMIC_RELAXED) ? NULL :
								  log_file();
#if defined(__wii__)
	/* Once the way out is under way, game threads do not reach the card. */
	if (f && xi_wii_exiting() && xi_wii_exit_parkable())
		f = NULL;
#endif
	if (!f)
		__sync_fetch_and_sub(&g_log_users, 1);
	return f;
}
static void log_leave(void)
{
	__sync_fetch_and_sub(&g_log_users, 1);
}

#if defined(__wii__)
/*
 * FFXI_WII_LOGBEHIND (log_behind.h, on by default, =0 for off): lines go into
 * a ring, and a writer thread (LWP 65) puts them in the file and syncs it,
 * so the game's thread does not wait for the SD card in xi_vlogf. The file's
 * lines and their order are the same either way.
 */
static struct XiLogBehind g_lb;
static struct XiLbOps g_lb_ops;
static int g_lb_on;

static int lb_on(void)
{
	return __atomic_load_n(&g_lb_on, __ATOMIC_RELAXED);
}
static mutex_t g_lb_mutex;
static cond_t g_lb_wake, g_lb_roomc;
static lwp_t g_lb_thread = LWP_THREAD_NULL;
static u8 g_lb_stack[16384] __attribute__((aligned(32)));
static void lb_lock(void *u)
{
	(void)u;
	LWP_MutexLock(g_lb_mutex);
}
static void lb_unlock(void *u)
{
	(void)u;
	LWP_MutexUnlock(g_lb_mutex);
}
static void lb_timed(cond_t c, uint32_t ms)
{
	struct timespec t = { (time_t)(ms / 1000u),
			      (long)(ms % 1000u) * 1000000L };
	LWP_CondTimedWait(c, g_lb_mutex, &t);
}
static void lb_sleep(void *u, uint32_t ms)
{
	(void)u;
	lb_timed(g_lb_wake, ms);
}
static void lb_wake(void *u)
{
	(void)u;
	LWP_CondSignal(g_lb_wake);
}
static void lb_wait_room(void *u, uint32_t ms)
{
	(void)u;
	lb_timed(g_lb_roomc, ms);
}
static void lb_room(void *u)
{
	(void)u;
	LWP_CondBroadcast(g_lb_roomc);
}
static void *lb_enter(void *u)
{
	(void)u;
	return log_enter();
}
static void lb_leave(void *u)
{
	(void)u;
	log_leave();
}
static void lb_write(void *u, void *f, const char *b, uint32_t n)
{
	(void)u;
	fwrite(b, 1, n, (FILE *)f);
}
static void lb_sync(void *u, void *f)
{
	(void)u;
	fflush((FILE *)f);
	fsync(fileno((FILE *)f));
}
static uint64_t lb_now(void *u)
{
	(void)u;
	return ticks_to_microsecs(gettime());
}
static void *lb_main(void *a)
{
	(void)a;
	xi_lb_writer_main(&g_lb, &g_lb_ops);
	return NULL;
}
static void lb_start(void)
{
	const char *e = getenv("FFXI_WII_LOGBEHIND");

	/* Unset or empty means on. */
	if ((e && *e == '0') || !log_file())
		return;
	char *ring = (char *)malloc(XI_LB_RING);

	if (!ring)
		return;
	xi_lb_init(&g_lb, ring, XI_LB_RING);
	g_lb_ops = (struct XiLbOps){ NULL,     lb_lock,	 lb_unlock,
				     lb_sleep, lb_wake,	 lb_wait_room,
				     lb_room,  lb_enter, lb_leave,
				     lb_write, lb_sync,	 lb_now };
	g_lb.synced_us = lb_now(NULL);
	LWP_MutexInit(&g_lb_mutex, false);
	LWP_CondInit(&g_lb_wake);
	LWP_CondInit(&g_lb_roomc);
	if (LWP_CreateThread(&g_lb_thread, lb_main, NULL, g_lb_stack,
			     sizeof(g_lb_stack), 65) < 0)
		return;
	__atomic_store_n(&g_lb_on, 1, __ATOMIC_RELAXED);
}
/*
 * Returns 1 when the line went to the ring or was dropped there, 0 when the
 * caller writes it itself.
 */
static int lb_line(const char *line, size_t n)
{
	if (!lb_on())
		return 0;
	/* The close is under way: drop it, as for a closed log. */
	if (__atomic_load_n(&g_log_off, __ATOMIC_RELAXED))
		return 1;
	/*
	 * The way out is under way: log_enter gives a game thread no file, so
	 * the line is dropped here too.
	 */
	if (xi_wii_exiting() && xi_wii_exit_parkable())
		return 1;
	xi_lb_line(&g_lb, &g_lb_ops, line, (uint32_t)n,
		   LWP_GetSelf() == g_lb_thread);
	return 1;
}
static void lb_stop_and_drain(FILE *f)
{
	if (!lb_on())
		return;
	__atomic_store_n(&g_lb_on, 0, __ATOMIC_RELAXED);
	lb_lock(NULL);
	g_lb.stop = 1;
	lb_wake(NULL);
	lb_unlock(NULL);
	xi_lb_drain(&g_lb, &g_lb_ops, f);
}
void xi_wii_logbehind_text(char *out, size_t n)
{
	if (!g_lb.buf) {
		snprintf(out, n, "log behind off");
		return;
	}
	lb_lock(NULL);
	snprintf(
		out, n,
		"log behind: %u lines %llu B, %u waited %llu us, %u dropped, peak %u B, %u writes %llu us, %u syncs %llu us (longest %llu us)",
		(unsigned int)g_lb.lines, (unsigned long long)g_lb.bytes,
		(unsigned int)g_lb.waits, (unsigned long long)g_lb.wait_us,
		(unsigned int)g_lb.dropped, (unsigned int)g_lb.peak,
		(unsigned int)g_lb.pieces, (unsigned long long)g_lb.write_us,
		(unsigned int)g_lb.syncs, (unsigned long long)g_lb.sync_us,
		(unsigned long long)g_lb.sync_max_us);
	lb_unlock(NULL);
}
#endif

/*
 * Returns 1 when closed (or there was no log), 0 when a writer is still
 * inside after `ms`. Then the log is left open, but no new writer gets in.
 */
static int log_close(uint32_t ms, int code)
{
	if (!log_file())
		return 1;
	__atomic_store_n(&g_log_off, 1, __ATOMIC_RELAXED);
	__sync_synchronize();
#if defined(__wii__)
	for (uint64_t t0 = gettime();
	     xi_wii_log_users() && ticks_to_millisecs(gettime() - t0) < ms;)
		usleep(1000);
#else
	(void)ms;
	(void)code;
#endif
	if (xi_wii_log_users())
		return 0;
	FILE *f = log_file();

	__atomic_store_n(&g_log, NULL, __ATOMIC_RELAXED);
#if defined(__wii__)
	lb_stop_and_drain(f);
	uint32_t tail_n = __atomic_load_n(&g_tail_n, __ATOMIC_RELAXED);
	uint32_t tail_lost = __atomic_load_n(&g_tail_lost, __ATOMIC_RELAXED);

	if (tail_n)
		fwrite(g_tail, 1, tail_n, f);
	if (tail_lost)
		fprintf(f,
			"(%u line(s) of the way out not kept: the tail was full)\n",
			(unsigned int)tail_lost);
	if (g_card_log_marked && !ferror(f) && fflush(f) == 0)
		fprintf(f, "[card log] exit %d, dropped %llu\n", code,
			(unsigned long long)tail_lost + g_lb.dropped);
#endif
	fclose(f);
	return 1;
}

static void add_arg(const char *a)
{
	if (g_argc < ARGS_MAX - 1 && a && *a)
		g_argv[g_argc++] = strdup(a);
}

/* run.args: one argument a line, as on the Switch and Android. */
static void read_run_args(void)
{
	FILE *f = fopen(XI_WII_DIR "/run.args", "r");

	if (!f)
		return;
	char line[512];

	while (fgets(line, sizeof(line), f)) {
		size_t n = strlen(line);

		while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
			line[--n] = 0;
		add_arg(line);
	}
	fclose(f);
}

const char *xi_wii_arg(const char *key)
{
	size_t k = strlen(key);

	for (int i = 0; i < g_argc; ++i)
		if (!strncmp(g_argv[i], key, k) && g_argv[i][k] == '=')
			return g_argv[i] + k + 1;
	return NULL;
}

int xi_wii_argc(void)
{
	return g_argc;
}
char **xi_wii_argv(void)
{
	return g_argv;
}

static uint64_t log_ms(void)
{
#if defined(__wii__)
	return ticks_to_millisecs(gettime());
#else
	return 0;
#endif
}

void xi_wii_screen_release(void)
{
	g_screen = 0;
}
int xi_wii_screen(void)
{
	return g_screen;
}

#if defined(__wii__)
/*
 * FFXI_WII_UART=1: every log line also goes to the UART. Off by default,
 * because SYS_Report busy-waits on the EXI for each line, about 0.85 ms a
 * frame in a busy scene.
 */
static int g_uart = -1;

void xi_wii_log_env(void)
{
	__atomic_store_n(&g_uart, -1, __ATOMIC_RELAXED);
}

static int uart_lines(void)
{
	int v = __atomic_load_n(&g_uart, __ATOMIC_RELAXED);

	if (v < 0) {
		const char *e = getenv("FFXI_WII_UART");

		v = (e && *e && *e != '0') ? 1 : 0;
		__atomic_store_n(&g_uart, v, __ATOMIC_RELAXED);
	}
	return v;
}
#endif

void xi_vlogf(const char *fmt, va_list ap)
{
	char line[1024];

	vsnprintf(line, sizeof(line), fmt, ap);
	size_t n = strlen(line);

	while (n && line[n - 1] == '\n')
		line[--n] = 0;
#if defined(__wii__)
	if (uart_lines())
		SYS_Report("%s\n", line);
	if (g_screen) {
		printf("%s\n", line);
		/* stdout is buffered, per thread. */
		fflush(stdout);
	}
#else
	fprintf(stderr, "%s\n", line);
#endif
#if defined(__wii__)
	if (log_to_tail(line)) {
		xi_net_stream_line(line);
		return;
	}
#endif
#if defined(__wii__)
	if (lb_line(line, n)) {
		xi_net_stream_line(line);
		return;
	}
#endif
	FILE *f = log_enter();

	if (f) {
		/*
		 * Flushed every 2 s at most, not each line. The SD card goes
		 * through IOS like the network, and a write per line (the
		 * packet log makes hundreds a second) kept the game's socket
		 * calls waiting. xi_wii_finish writes out the rest.
		 */
		static uint64_t last;
		uint64_t now = log_ms();

		fputs(line, f);
		fputc('\n', f);
		if (now - last >= 2000) {
			/*
			 * fsync too: libfat writes the file's size to the
			 * directory only on a close or a sync, and a run that
			 * hangs never closes its log.
			 */
			fflush(f);
			fsync(fileno(f));
			last = now;
		}
		log_leave();
	}
	xi_net_stream_line(line);
}

/*
 * A line for the card's log only: the stream's own troubles, which it cannot
 * send.
 */
void xi_wii_card_note(const char *line)
{
#if defined(__wii__)
	if (log_to_tail(line))
		return;
	if (lb_line(line, strlen(line)))
		return;
#endif
	FILE *f = log_enter();

	if (f) {
		fputs(line, f);
		fputc('\n', f);
		log_leave();
	}
}

/* Flushes and syncs the card's log now, without waiting for xi_vlogf. */
void xi_wii_card_sync(void)
{
#if defined(__wii__)
	/* The way out's log close writes it out, on a bounded thread. */
	if (xi_wii_exiting())
		return;
	if (lb_on()) {
		xi_lb_ask_sync(&g_lb, &g_lb_ops);
		return;
	}
#endif
	FILE *f = log_enter();

	if (f) {
		fflush(f);
		fsync(fileno(f));
		log_leave();
	}
}

void xi_logf(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	xi_vlogf(fmt, ap);
	va_end(ap);
}

void xi_wii_send_file(const char *path, const char *name)
{
	xi_net_stream_send_file(path, name);
}

/*
 * The end of the stream's stats line: what failed connections left for the
 * next and the files given up (net_ring.h). Empty when none.
 */
static const char *stream_kept_text(const struct XiNetStreamStats *st)
{
	static char text[128];

	return xi_net_kept_text(text, sizeof(text), st->bytes_kept,
				st->files_resent, st->files_dropped);
}

/*
 * The SD card's mount. Each mode makes sd: the default device, and when the
 * program was started from the card with arguments, its folder the working
 * one, as fatInitDefault does. A USB drive is mounted too, as usb:.
 *
 * - Default in the game: xiwl's mount (wl_platform_fs_mount), libfat over an
 *   xiwl disc whose driver calls take one lock, retry failed transfers and
 *   are counted by size.
 * - FFXI_WII_SDMOUNTOLD=1, and programs without xiwl such as the plat-test:
 *   libfat's own mount over this file's counting disc.
 * - FFXI_WII_SDMOUNTOLD=2: plain fatInitDefault.
 *
 * libdvm's cache is FFXI_WII_SDPAGES pages (default 16, 512 KB) of
 * FFXI_WII_SDSECTORS sectors (default 64; 8, 16, 32 and 128 also work).
 * fatInitDefault's 4 pages thrashed on path walks and the swap file's FAT:
 * a 9-deep path took 6651 page loads with 4 pages and 76 with 16.
 *
 * These switches are read from argv, because the mount comes before run.args
 * is read. When they are given only in run.args (Dolphin runs have no argv),
 * the card is mounted again before anything on it is opened (sd_remount).
 */
#if defined(__wii__)
/*
 * Overrides libfat's weak defaults in dvm_libogc.c. fatInitDefault and
 * fatMountSimple read them.
 */
unsigned int g_dvmDefaultCachePages = 16;
unsigned int g_dvmDefaultSectorsPerPage = 64;

/* libdvm's own default for a USB drive, as fatInitDefault mounts it */
#define USB_PAGES 4u
#define USB_SECTORS 64u

static struct XiSdCounts g_sd;
static struct XiSdLayout g_layout;
static lwp_t g_sd_pager_thread = LWP_THREAD_NULL;
static char g_mount_text[200] = "no card";
/* The card was mounted at the start, so the way out unmounts it. */
static int g_card_ok;

static void sd_count(int write, sec_t count, uint64_t t0)
{
	uint32_t us = (uint32_t)ticks_to_microsecs(gettime() - t0);
	uint32_t k = count <= 1u  ? 0u :
		     count <= 8u  ? 1u :
		     count <= 64u ? 2u :
		     count < 256u ? 3u :
				    4u;
	uint32_t level = IRQ_Disable();
	lwp_t pager = __atomic_load_n(&g_sd_pager_thread, __ATOMIC_RELAXED);

	++g_sd.n[write][k];
	g_sd.us[write][k] += us;
	g_sd.sectors[write] += count;
	if (pager != LWP_THREAD_NULL && pager == LWP_GetSelf()) {
		++g_sd.pager_n[write];
		g_sd.pager_us[write] += us;
		g_sd.pager_sectors[write] += count;
	}
	IRQ_Restore(level);
}

static bool cd_startup(void)
{
	return __io_wiisd.startup();
}
static bool cd_inserted(void)
{
	return __io_wiisd.isInserted();
}
static bool cd_clear(void)
{
	return __io_wiisd.clearStatus();
}
static bool cd_shutdown(void)
{
	return __io_wiisd.shutdown();
}
static bool cd_read(sec_t sector, sec_t count, void *buf)
{
	uint64_t t0 = gettime();
	bool ok = __io_wiisd.readSectors(sector, count, buf);

	sd_count(0, count, t0);
	return ok;
}
static bool cd_write(sec_t sector, sec_t count, const void *buf)
{
	uint64_t t0 = gettime();
	bool ok = __io_wiisd.writeSectors(sector, count, buf);

	sd_count(1, count, t0);
	return ok;
}
/* libdvm keeps the pointer, so it must outlive the mount. */
static DISC_INTERFACE g_count_disc = {
	.ioType = DEVICE_TYPE_WII_SD,
	.features = FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE |
		    FEATURE_WII_SD,
	.startup = cd_startup,
	.isInserted = cd_inserted,
	.readSectors = cd_read,
	.writeSectors = cd_write,
	.clearStatus = cd_clear,
	.shutdown = cd_shutdown,
};

void xi_wii_sd_pager(int on)
{
	__atomic_store_n(&g_sd_pager_thread,
			 on ? LWP_GetSelf() : LWP_THREAD_NULL,
			 __ATOMIC_RELAXED);
}

void xi_wii_sd_counts(struct XiSdCounts *out)
{
	memset(out, 0, sizeof(*out));
#if defined(XI_WII_XIWL)
	if (g_sd.kind == 2) {
		WlFsCmdCounts c;

		wl_platform_fs_sd_counts(&c);
		out->kind = 2;
		for (int w = 0; w < 2; ++w) {
			for (int k = 0; k < 5; ++k) {
				out->n[w][k] = c.n[w][k];
				out->us[w][k] = c.us[w][k];
			}
			out->sectors[w] = c.kib[w] * 2u;
		}
		return;
	}
#endif
	uint32_t level = IRQ_Disable();
	*out = g_sd;
	IRQ_Restore(level);
}

const char *xi_wii_sd_mount_text(void)
{
	return g_mount_text;
}

void xi_wii_sd_layout(struct XiSdLayout *out)
{
	*out = g_layout;
}

/*
 * The card's boot sectors, read once at the mount straight through its
 * driver, before any other thread uses the card: the MBR's first partition
 * (or a FAT boot sector at sector 0 when there is no partition table), then
 * its BPB.
 */
static uint8_t g_boot[512] __attribute__((aligned(32)));
static uint32_t le16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}
static uint32_t le32(const uint8_t *p)
{
	return le16(p) | le16(p + 2) << 16;
}
static int fat_boot(const uint8_t *b)
{
	return b[510] == 0x55 && b[511] == 0xAA &&
	       (b[0] == 0xEB || b[0] == 0xE9) && le16(b + 11) == 512u &&
	       b[13] && le16(b + 14) && b[16];
}

static void sd_layout_probe(unsigned int page_sectors)
{
	memset(&g_layout, 0, sizeof(g_layout));
	g_layout.page_sectors = page_sectors;
	uint32_t start = 0;

	if (!__io_wiisd.readSectors(0, 1, g_boot))
		return;
	if (!fat_boot(g_boot)) {
		if (g_boot[510] != 0x55 || g_boot[511] != 0xAA)
			return;
		for (int i = 0; i < 4 && !start; ++i) {
			const uint8_t *e = g_boot + 0x1BE + 16 * i;

			if (e[4])
				start = le32(e + 8);
		}
		if (!start || !__io_wiisd.readSectors(start, 1, g_boot) ||
		    !fat_boot(g_boot))
			return;
	}
	uint32_t fat = le16(g_boot + 0x16) ? le16(g_boot + 0x16) :
					     le32(g_boot + 0x24);
	/* FAT12/16's root folder. FAT32 has none. */
	uint32_t root = (le16(g_boot + 0x11) * 32u + 511u) / 512u;

	g_layout.cluster_sectors = g_boot[13];
	g_layout.data_sector =
		start + le16(g_boot + 14) + g_boot[16] * fat + root;
}

static const char *early_arg(int argc, char **argv, const char *key)
{
	size_t k = strlen(key);

	for (int i = 0; i < argc; ++i)
		if (argv[i] && !strncmp(argv[i], key, k) && argv[i][k] == '=')
			return argv[i] + k + 1;
	return NULL;
}

/*
 * Makes the program's folder the working one, as libdvm's dvmInit does for
 * fatInitDefault: argv[0] up to its last '/', when the loader passed
 * arguments.
 */
static void app_working_dir(void)
{
	const struct __argv *a = __system_argv;

	if (!a || a->argvMagic != ARGV_MAGIC || a->argc <= 0 || !a->argv ||
	    !a->argv[0])
		return;
	const char *slash = strrchr(a->argv[0], '/');
	char dir[256];
	size_t n = slash ? (size_t)(slash - a->argv[0]) + 1u : 0u;

	if (n && n < sizeof(dir)) {
		memcpy(dir, a->argv[0], n);
		dir[n] = 0;
		chdir(dir);
	}
}

static int sd_mount(int argc, char **argv)
{
	const char *e = early_arg(argc, argv, "FFXI_WII_SDPAGES");
	unsigned int pages = e && atoi(e) > 0 ? (unsigned int)atoi(e) : 16u;

	pages = pages > 32u ? 32u : pages;
	e = early_arg(argc, argv, "FFXI_WII_SDSECTORS");
	unsigned int sectors = e ? (unsigned int)atoi(e) : 64u;
	const char *sect_note = "";

	if (sectors != 8u && sectors != 16u && sectors != 32u &&
	    sectors != 64u && sectors != 128u) {
		sectors = 64u;
		sect_note = " (FFXI_WII_SDSECTORS takes 8, 16, 32, 64 or 128)";
	} else if (sectors != 64u) {
		sect_note =
			" (not 64: the swap file's 32 KB groups are not one page of the cache)";
	}
	g_dvmDefaultCachePages = pages;
	g_dvmDefaultSectorsPerPage = sectors;
	e = early_arg(argc, argv, "FFXI_WII_SDMOUNTOLD");
	int mode = e ? atoi(e) : 0;
#if !defined(XI_WII_XIWL)
	/* Without xiwl: libfat's own mount, counted. */
	if (mode == 0)
		mode = 1;
#endif
	int ok = 0;

	if (mode == 2) {
		ok = fatInitDefault();
		snprintf(
			g_mount_text, sizeof(g_mount_text),
			"sd: libfat's fatInitDefault (FFXI_WII_SDMOUNTOLD=2), %u cache pages of %u sectors%s (a USB drive's too)%s",
			pages, sectors, sect_note, ok ? "" : ": no card");
		if (ok)
			sd_layout_probe(sectors);
		return ok;
	}
	if (mode == 1) {
		ok = dvmProbeMountDiscIface("sd", &g_count_disc, pages,
					    sectors) > 0;
		g_sd.kind = ok ? 1u : 0u;
		snprintf(
			g_mount_text, sizeof(g_mount_text),
			"sd: libfat's own mount over the counting disc%s, %u cache pages of %u sectors%s%s",
			e ? " (FFXI_WII_SDMOUNTOLD=1)" : "", pages, sectors,
			sect_note, ok ? "" : ": no card");
		if (ok)
			sd_layout_probe(sectors);
	}
#if defined(XI_WII_XIWL)
	else {
		wl_platform_fs_sd_pages_set(pages);
		ok = wl_platform_fs_mount(WL_DEVICE_SD) == WL_OK;
		g_sd.kind = ok ? 2u : 0u;
		snprintf(
			g_mount_text, sizeof(g_mount_text),
			"sd: xiwl's mount, %u cache pages of 64 sectors%s (FFXI_WII_SDMOUNTOLD=1: libfat's own)",
			(unsigned int)wl_platform_fs_sd_pages(),
			ok ? "" : ": no card");
		if (ok)
			sd_layout_probe(64u);
		/*
		 * The USB drive, as fatInitDefault mounts it. Its
		 * fatMountSimple reads libdvm's defaults, so they are set to
		 * libdvm's 4 pages for it, saving 384 KB of MEM2.
		 */
		g_dvmDefaultCachePages = USB_PAGES;
		g_dvmDefaultSectorsPerPage = USB_SECTORS;
		wl_platform_fs_mount(WL_DEVICE_USB);
		g_dvmDefaultCachePages = pages;
		g_dvmDefaultSectorsPerPage = sectors;
	}
	if (mode != 1) {
		if (ok)
			app_working_dir();
		return ok;
	}
#endif
	/* The USB drive, as fatInitDefault mounts it. */
	dvmProbeMountDiscIface("usb", &__io_usbstorage, USB_PAGES, USB_SECTORS);
	if (ok)
		app_working_dir();
	return ok;
}

/*
 * Mounts the card again when the mount's switches are only in run.args
 * (Dolphin runs have no argv). Runs after run.args is read and before
 * anything on the card is opened. Returns -1 when nothing was asked.
 */
static int sd_remount(int argc, char **argv)
{
	static const char *const keys[] = { "FFXI_WII_SDMOUNTOLD",
					    "FFXI_WII_SDPAGES",
					    "FFXI_WII_SDSECTORS" };
	int asked = 0;

	for (size_t i = 0; i < ARRAY_SIZE(keys); ++i)
		asked |= !early_arg(argc, argv, keys[i]) && xi_wii_arg(keys[i]);
	if (!asked)
		return -1;
#if defined(XI_WII_XIWL)
	if (g_sd.kind == 2) {
		wl_platform_fs_unmount(WL_DEVICE_SD);
		wl_platform_fs_unmount(WL_DEVICE_USB);
	} else
#endif
	{
		fatUnmount("sd");
		fatUnmount("usb");
	}
	memset(&g_sd, 0, sizeof(g_sd));
	int ok = sd_mount(g_argc, g_argv);
	size_t n = strlen(g_mount_text);

	snprintf(g_mount_text + n, sizeof(g_mount_text) - n,
		 " (mounted again for run.args)");
	return ok;
}
#endif

/* A fatal error. */
static void (*g_fatal_hook)(const char *line, int logged);
void xi_wii_set_fatal_hook(void (*fn)(const char *line, int logged))
{
	__atomic_store_n(&g_fatal_hook, fn, __ATOMIC_RELAXED);
}

static void (*fatal_hook(void))(const char *line, int logged)
{
	return __atomic_load_n(&g_fatal_hook, __ATOMIC_RELAXED);
}

void xi_wii_fatal(const char *line)
{
#if defined(__wii__)
	SYS_Report("%s\n", line);
#endif
	static int once;

	if (!__sync_lock_test_and_set(&once, 1)) {
		void (*hook)(const char *line, int logged) = fatal_hook();

		if (hook)
			hook(line, 0);
		xi_logf("%s", line);
		xi_wii_card_sync();
		if (hook)
			hook(line, 1);
		else
			xi_wii_finish(3, 0);
	}
	/*
	 * A second thread's fatal error waits here, as does this one while the
	 * hook's way out runs on its own thread.
	 */
	for (;;)
#if defined(__wii__)
		usleep(1000000);
#else
		;
#endif
}

void xi_wii_start(int argc, char **argv, const char *log_name)
{
#if defined(__wii__)
	/* The game's main did this already, before xiwl. */
	xi_wii_keep_return_area();
	keep_stub();
	VIDEO_Init();
	GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);

	g_xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));
	console_init(g_xfb, 20, 20, mode->fbWidth, mode->xfbHeight,
		     mode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(mode);
	VIDEO_SetNextFramebuffer(g_xfb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (mode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();
	g_screen = 1;
	WPAD_Init();
	PAD_Init();
	int sd = sd_mount(argc, argv);
#else
	int sd = 1;
#endif
	/*
	 * argv[0] is the program's path when the Homebrew Channel starts it
	 * from the card. Sent with wiiload, it is the first argument given.
	 * So it is taken as an argument when it reads as one: key=value or an
	 * option.
	 */
	for (int i = 0; i < argc; ++i)
		if (i > 0 ||
		    (argv[i] && (argv[i][0] == '-' || strchr(argv[i], '='))))
			add_arg(argv[i]);
	if (sd) {
		mkdir("sd:/apps", 0777);
		mkdir(XI_WII_DIR, 0777);
		if (!g_argc)
			read_run_args();
#if defined(__wii__)
		if (g_argc && sd_remount(argc, argv) == 0)
			sd = 0;
#endif
		char path[160];

		snprintf(path, sizeof(path), XI_WII_DIR "/%s.log", log_name);
		FILE *f = fopen(path, "w");

		if (f)
			setvbuf(f, NULL, _IOFBF, 16 * 1024);
		__atomic_store_n(&g_log, f, __ATOMIC_RELAXED);
#if defined(__wii__)
		const char *key = xi_wii_arg("logkey");

		if (f && !strcmp(log_name, "host64") && xi_card_log_key(key))
			g_card_log_marked =
				fprintf(f, XI_CARD_LOG_BEGIN "%s\n", key) > 0;
		lb_start();
#endif
	}
	g_argv[g_argc] = NULL;
	const char *net = xi_wii_arg("net");

	if (net)
		xi_net_stream_open(net, xi_wii_arg("run") ? xi_wii_arg("run") :
							    log_name);
	xi_logf("XI on Anything (Wii): %s, %d argument(s)%s%s", log_name,
		g_argc, sd ? "" : ", no SD card", net ? ", log stream on" : "");
#if defined(__wii__)
	g_card_ok = sd;
	xi_logf("%s", g_mount_text);
	{
		char way[400];

		xi_wii_way_back_text(way, sizeof(way));
		xi_logf("%s", way);
		/*
		 * The resident loader's failure from the run before. It cannot
		 * report it over the network, so it leaves it on the card.
		 */
		FILE *lf = sd ? fopen(XI_WII_DIR "/loader-fail.txt", "r") :
				NULL;
		if (lf) {
			char why[200] = "";

			if (fgets(why, sizeof(why), lf))
				why[strcspn(why, "\r\n")] = 0;
			fclose(lf);
			remove(XI_WII_DIR "/loader-fail.txt");
			xi_logf("the resident loader failed before this run: %s",
				why);
		}
	}
#if defined(XI_WII_XIWL)
	/* The volume's line again: the mount's own came before the log. */
	if (g_sd.kind == 2)
		wl_platform_fs_sd_report();
#endif
#endif
}

#if !defined(__wii__)
void xi_wii_sd_counts(struct XiSdCounts *out)
{
	memset(out, 0, sizeof(*out));
}
void xi_wii_sd_layout(struct XiSdLayout *out)
{
	memset(out, 0, sizeof(*out));
}
void xi_wii_sd_pager(int on)
{
	(void)on;
}
const char *xi_wii_sd_mount_text(void)
{
	return "no card";
}
#endif

#if defined(__wii__)
static uint32_t env_ms(const char *name, uint32_t dflt)
{
	const char *e = getenv(name);

	return e && *e ? (uint32_t)strtoul(e, NULL, 10) : dflt;
}

static int env_on(const char *name, int dflt)
{
	const char *e = getenv(name);

	return e && *e ? *e != '0' : dflt;
}

static void hold_for_button(void)
{
	for (;;) {
		/* Hold the watchdog's stall clock while waiting. */
		xi_wii_exit_touch();
		WPAD_ScanPads();
		PAD_ScanPads();
		u32 w = WPAD_ButtonsDown(0);
		u16 p = PAD_ButtonsDown(0);

		if ((w & (WPAD_BUTTON_A | WPAD_BUTTON_HOME)) ||
		    (p & (PAD_BUTTON_START | PAD_BUTTON_A)))
			break;
		VIDEO_WaitVSync();
	}
}

static int g_log_closed;
static void log_close_body(void *arg)
{
	__atomic_store_n(&g_log_closed, log_close(1000, (int)(intptr_t)arg),
			 __ATOMIC_RELAXED);
}

/*
 * Syncs and closes swap.bin (the pager's lock held), then unmounts the card
 * as xiwl's wl_platform_exit does. libfat syncs the files still open.
 *
 * The card is not unmounted while a game file is open for writing, since
 * the unmount would commit it half written. Nor while a thread is inside
 * libfat or a card call is in flight, since the unmount frees the volume and
 * its lock under them.
 */
static char g_card_note[240];
static void card_close_body(void *arg)
{
	(void)arg;
	xi_mmu_exit_close(g_card_note, sizeof(g_card_note));
	size_t n = strlen(g_card_note);
	uint32_t writing = plat_wii_files_writing();
	uint32_t inside = plat_wii_files_inside();
	int busy = xi_ios_card_busy();

	if (writing || inside || busy) {
		snprintf(
			g_card_note + n, sizeof(g_card_note) - n,
			"; the card not unmounted (%u game file(s) open for writing, %u thread(s) inside libfat, %d card call(s) in flight)",
			(unsigned int)writing, (unsigned int)inside, busy);
		return;
	}
#if defined(XI_WII_XIWL)
	if (g_sd.kind == 2) {
		wl_platform_fs_unmount(WL_DEVICE_SD);
		wl_platform_fs_unmount(WL_DEVICE_USB);
		snprintf(g_card_note + n, sizeof(g_card_note) - n,
			 "; xiwl's mounts unmounted");
		return;
	}
#endif
	fatUnmount("sd");
	fatUnmount("usb");
	snprintf(g_card_note + n, sizeof(g_card_note) - n,
		 "; libfat's mounts unmounted");
}

/*
 * The hardened way out (exit_wii.h): the other threads parked first, then
 * each step bounded and shown as a numbered square on the TV. Switches:
 *
 * - FFXI_WII_EXITOLD=1: the old way out (xi_wii_finish below).
 * - FFXI_WII_EXIT_QUIESCE_MS (2000): the wait for game threads to park.
 * - FFXI_WII_EXITCARD=0: leave swap.bin and the card as they are.
 * - FFXI_WII_EXIT_CARD_MS (3000): the limit for closing them.
 * - FFXI_WII_EXIT_WPAD_MS (3000): WPAD_Shutdown's limit.
 * - FFXI_WII_EXITCPRESET=0: no command processor reset after
 *   SYS_ResetSystem.
 * - FFXI_WII_EXITDRAIN=0: no IPC drain before the jump.
 */
/* In sdl_wii.c, linked into the game only. */
void xi_audio_exit(void) __attribute__((weak));
static void finish_new(int code, int wait_button) __attribute__((noreturn));
static void finish_new(int code, int wait_button)
{
	/*
	 * Once only. A second thread here (the main thread's end racing the
	 * watchdog's leave) waits for ever.
	 */
	static int once;

	if (__sync_lock_test_and_set(&once, 1)) {
		xi_wii_exit_thread();
		for (;;)
			usleep(1000000);
	}
	/*
	 * Above the game's threads, below the watchdog and the bounded steps.
	 * At the game's 64, this thread would share the CPU with a game thread
	 * that spins without reaching a park point.
	 */
	LWP_SetThreadPriority(LWP_GetSelf(), 72);
	/* Stage 1, unless the watchdog's leave already reached it. */
	xi_wii_exit_begin();
	/* Stops the audio DMA so nothing plays on into the loader. */
	if (xi_audio_exit)
		xi_audio_exit();
	char note[400];
	int quiet = xi_wii_exit_quiesce(
		env_ms("FFXI_WII_EXIT_QUIESCE_MS", 2000), note, sizeof(note));
	int pager = xi_mmu_exit_lock(2000);
	size_t n = strlen(note);

	snprintf(note + n, sizeof(note) - n, "; the pager's lock %s",
		 pager ? "held" : "not taken in 2 s");
	xi_wii_exit_stage(XI_EXIT_QUIESCE,
			  quiet && pager ? XI_EXIT_OK : XI_EXIT_WARN, note);
	/*
	 * From here this thread's lines go to the stream and the UART at once,
	 * and to the card's log just before its close.
	 */
	if (xi_wii_arg("net")) {
		struct XiNetStreamStats st;

		xi_net_stream_stats(&st);
		xi_logf("log stream: %u connection(s), %u line(s) sent, %u dropped; %s%s",
			(unsigned int)st.connects, (unsigned int)st.lines_sent,
			(unsigned int)st.lines_dropped, xi_net_stream_why(),
			stream_kept_text(&st));
	}
	xi_logf("%s: exit %d", "done", code);
	int returned =
		xi_wii_bounded(log_close_body, (void *)(intptr_t)code, 1500);
	int closed = __atomic_load_n(&g_log_closed, __ATOMIC_RELAXED);

	xi_wii_exit_stage(XI_EXIT_LOG,
			  returned && closed ? XI_EXIT_OK : XI_EXIT_WARN,
			  !returned ? "fclose did not return in 1.5 s" :
			  !closed   ? "a writer still inside: left open" :
				      NULL);
	xi_net_stream_close(3000);
	xi_wii_exit_stage(XI_EXIT_STREAM, XI_EXIT_OK, NULL);
	if (wait_button)
		hold_for_button();
	if (!g_have_stub || !g_card_ok || !pager ||
	    !env_on("FFXI_WII_EXITCARD", 1))
		xi_wii_exit_stage(
			XI_EXIT_CARD, XI_EXIT_WARN,
			!g_have_stub ?
				"skipped (no stub: exit() closes the files)" :
			!g_card_ok ? "skipped (no card)" :
			!pager	   ? "skipped (the pager's lock not held)" :
				     "skipped (FFXI_WII_EXITCARD=0)");
	else {
		uint32_t card_ms = env_ms("FFXI_WII_EXIT_CARD_MS", 3000);
		int done = xi_wii_bounded(card_close_body, NULL, card_ms);
		char why[96];

		if (!done) {
			/*
			 * Do not shut down under a card transfer: the helper
			 * left inside fsync, close or the unmount may be in
			 * one. The watchdog allows 8 s from stage 4; this wait
			 * and the close take 6 s at most.
			 */
			uint64_t t0 = gettime();

			while (xi_ios_card_busy() &&
			       ticks_to_millisecs(gettime() - t0) < 3000)
				usleep(5000);
			snprintf(why, sizeof(why),
				 "did not finish in %u ms; the card's calls %s",
				 (unsigned int)card_ms,
				 xi_ios_card_busy() ?
					 "still in flight after 3 s more" :
					 "done");
		}
		int clean = done && !strstr(g_card_note, "not unmounted");

		xi_wii_exit_stage(XI_EXIT_CARD,
				  clean ? XI_EXIT_OK : XI_EXIT_WARN,
				  done ? g_card_note : why);
	}
	/* Stage 6. */
	xi_wii_wpad_shutdown(env_ms("FFXI_WII_EXIT_WPAD_MS", 3000));
	/* Dolphin booting the DOL itself: nothing to go back to. */
	if (!g_have_stub)
		exit(code);
	/*
	 * Read these now: getenv takes newlib's lock, which cannot be waited
	 * for with interrupts off.
	 */
	int cp_reset = env_on("FFXI_WII_EXITCPRESET", 1);
	int drain = env_on("FFXI_WII_EXITDRAIN", 1);

	xi_wii_exit_stage(XI_EXIT_RESET, XI_EXIT_OK, NULL);
	/*
	 * Our reset functions mark stages 8-10. Interrupts are off when it
	 * returns.
	 */
	SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
	if (cp_reset)
		xi_wii_cp_reset();
	if (drain)
		xi_wii_ipc_drain(10000);
	xi_wii_exit_stage(XI_EXIT_RETURNED, XI_EXIT_OK, NULL);
	xi_wii_jump_to_loader(); /* stage 12 */
	for (;;)
		;
}
#endif

void xi_wii_finish(int code, int wait_button)
{
#if defined(__wii__)
	if (!xi_wii_exit_old())
		finish_new(code, wait_button);
	if (xi_audio_exit)
		xi_audio_exit();
#endif
	/* FFXI_WII_EXITOLD=1: the old way out. */
	if (xi_wii_arg("net")) {
		struct XiNetStreamStats st;

		xi_net_stream_stats(&st);
		xi_logf("log stream: %u connection(s), %u line(s) sent, %u dropped; %s%s",
			(unsigned int)st.connects, (unsigned int)st.lines_sent,
			(unsigned int)st.lines_dropped, xi_net_stream_why(),
			stream_kept_text(&st));
	}
	xi_logf("%s: exit %d", "done", code);
	log_close(2000, code);
	xi_net_stream_close(3000);
#if defined(__wii__)
	if (wait_button)
		hold_for_button();
#endif
	(void)wait_button;
#if defined(__wii__)
	/*
	 * Back to the loader the way libogc's exit ends (system shutdown, then
	 * the stub), but without exit itself. newlib's cleanup there closes
	 * every open file, the game's included, while one of its threads may
	 * be stalled in a read holding the card's lock.
	 */
	if (g_have_stub) {
		VIDEO_SetBlack(true);
		VIDEO_Flush();
		SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
		xi_wii_jump_to_loader();
	}
#endif
	exit(code);
}
