/*
 * The game on the Wii: host64's main (built as xi_host_main), run after the
 * Wii's own start (app_wii.h: the screen, the SD card, the arguments, the
 * log and the network log stream).
 *
 * Arguments come from argv, else from sd:/apps/xi-on-anything/run.args, one
 * per line. NAME=value with an upper-case NAME sets an environment
 * variable. net= and run= belong to the log stream. The rest go to host64,
 * for example --game "sd:/xi/FINAL FANTASY XI" --reg sd:/xi/wii.reg.
 *
 * stderr goes to the Wii's log. A watchdog thread ends the run back to the
 * loader on Reset, HOME held, Start on a GameCube controller, a fatal error
 * or FFXI_WII_TIMEOUT seconds (900; 0: never). FFXI_WII_HOLD=1 keeps the result
 * on screen at the end until a button is pressed. FFXI_WII_PAGERTEST=1 runs
 * the pager's stress test instead of the game.
 */
#include <ctype.h>
#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <unistd.h>

#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <tuxedo/thread.h>
#include <wiiuse/wpad.h>

#include "app_wii.h"
#include "arenas_wii.h"
#include "crash_capture.h"
#include "exit_wii.h"
#include "gthread.h"
#include "heap_watch.h"
#include "host_wii.h"
#include "ios_trace.h"
#include "loader/return_area.h"
#include "mmu_wii.h"
#include "net_stream.h"
#include "pads_wii.h"
#include "plat.h"
#include "region_map.h"
#include "tls_wii.h"
#include "wii_wide.h"
#include "wl/base/base.h"
#include "wl/platform/backtrace.h"
#include "wl/platform/fs.h"
#include "wl/platform/hitclock.h"
#include "wl/platform/hwcount.h"
#include "wl/platform/mem.h"
#include "wl/platform/memfast.h"
#include "wl/platform/platform.h"
#include "wl/platform/profile.h"
#if __has_include("hitclock_text.h") && defined(WL_HITCLOCK_BUILT)
/* Each hit clock part's path in text, made from this build's ELF. */
#include "hitclock_text.h"
#define HITCLOCK_TEXT g_hitclock_text
#else
#define HITCLOCK_TEXT NULL
#endif

static unsigned long frames_now(void)
{
	return __atomic_load_n(&xi_addons_frames, __ATOMIC_RELAXED);
}

static int env_is(const char *name, char c)
{
	const char *e = getenv(name);

	return e && *e == c;
}

/*
 * stderr, a line at a time, to the Wii's log. newlib keeps a stderr per
 * thread, but they all write through the device table's STD_ERR entry,
 * which this replaces.
 */
static char g_line[1024];
static size_t g_len;
static pthread_mutex_t g_line_lock = PTHREAD_MUTEX_INITIALIZER;

static ssize_t err_write(struct _reent *r, void *fd, const char *buf, size_t n)
{
	(void)r;
	(void)fd;
	pthread_mutex_lock(&g_line_lock);
	for (size_t i = 0; i < n; ++i) {
		if (buf[i] == '\n' || g_len == sizeof(g_line) - 1) {
			g_line[g_len] = 0;
			xi_logf("%s", g_line);
			g_len = 0;
			if (buf[i] == '\n')
				continue;
		}
		g_line[g_len++] = buf[i];
	}
	pthread_mutex_unlock(&g_line_lock);
	return (ssize_t)n;
}

static const devoptab_t g_err_tab = { .name = "xilog", .write_r = err_write };

static int env_arg(const char *a)
{
	const char *eq = strchr(a, '=');

	if (!eq || eq == a)
		return 0;
	for (const char *c = a; c < eq; ++c)
		if (!(isupper((unsigned char)*c) ||
		      isdigit((unsigned char)*c) || *c == '_'))
			return 0;
	return 1;
}

/*
 * host64 runs on a thread of its own. libogc's main thread has a 128 KB
 * stack, and a PowerPC frame keeps far more registers than an x86-64 one.
 * FFXI_WII_MAIN_STACK_KB, default 512.
 */
static int g_hargc, g_hcode;
static char **g_hargv;
static uint32_t g_host_stack;
/* The game's thread. libogc's pthread_t is its kernel thread. */
static pthread_t g_host_thread;

static void *host_thread(void *arg)
{
	(void)arg;
	xi_tls_thread_init();
	/*
	 * libogc 3 starts each thread's paired-single quantisation registers
	 * at zero. xiwl's byte and short loads need them set.
	 */
	wl_platform_wii_gqr_init();
	LWP_SetThreadPriority(LWP_GetSelf(), XI_WII_GAME_PRIORITY);
	xi_stack_paint(NULL, g_host_stack, 0);
	g_hcode = xi_host_main(g_hargc, g_hargv);
	return NULL;
}

/*
 * The way out. A program that cannot be left on a console has to be
 * unplugged. The button callbacks run in an interrupt, so they only set
 * the flag the watchdog polls.
 */
enum { OUT_NONE, OUT_LOADER, OUT_POWER, OUT_QUIT };
static int g_out;

static void set_out(int why)
{
	int none = OUT_NONE;

	__atomic_compare_exchange_n(&g_out, &none, why, 0, __ATOMIC_SEQ_CST,
				    __ATOMIC_SEQ_CST);
}

static int out_why(void)
{
	return __atomic_load_n(&g_out, __ATOMIC_SEQ_CST);
}

/*
 * A fatal error (xi_wii_fatal, the pager's) leaves through the watchdog
 * once its line is on the card, or after FATAL_WAIT_MS if the card does
 * not answer.
 */
#define FATAL_WAIT_MS 3000u
static int g_fatal, g_fatal_logged;
/* When the fatal error came, in ms of the time base. */
static uint32_t g_fatal_at;

static void on_fatal(const char *line, int logged)
{
	(void)line;
	if (logged) {
		__atomic_store_n(&g_fatal_logged, 1, __ATOMIC_SEQ_CST);
	} else {
		__atomic_store_n(&g_fatal_at,
				 (uint32_t)ticks_to_millisecs(gettime()),
				 __ATOMIC_SEQ_CST);
		__atomic_store_n(&g_fatal, 1, __ATOMIC_SEQ_CST);
	}
}

static void on_reset(u32 irq, void *ctx)
{
	(void)irq;
	(void)ctx;
	__atomic_store_n(&g_out, OUT_LOADER, __ATOMIC_SEQ_CST);
}

static void on_power(void)
{
	__atomic_store_n(&g_out, OUT_POWER, __ATOMIC_SEQ_CST);
}

/* QUIT from the PC over the log stream. */
static void on_quit(void)
{
	set_out(OUT_QUIT);
}

static void on_remote_power(s32 chan)
{
	(void)chan;
	__atomic_store_n(&g_out, OUT_POWER, __ATOMIC_SEQ_CST);
}

/*
 * The orderly way out, on a thread of its own: the log line, the log and
 * the stream closed, the system shut down, then the loader's stub. Each
 * step can wait on IOS, which answers one call at a time, so a game stalled
 * in an IOS call holds them all up. The watchdog bounds it.
 */
#define LEAVE_MS 10000u
static const char *g_why;
/*
 * Made at priority 72 from the start, between the watchdog and the game,
 * on a stack of its own. A pthread would start at the lowest priority and
 * never run while a game thread spins.
 */
static uint8_t g_leave_stack[64 * 1024] __attribute__((aligned(32)));

static void *leave(void *arg)
{
	int old = xi_wii_exit_old();

	(void)arg;
	if (old)
		LWP_SetThreadPriority(LWP_GetSelf(), 72);
	else
		xi_wii_exit_begin();
	if (out_why() == OUT_POWER) {
		xi_logf("power button: powering off");
		if (old)
			fflush(stderr);
		SYS_ResetSystem(SYS_POWEROFF, 0, 0);
	}
	xi_logf("%s: back to the loader", g_why);
	/*
	 * Not in the new way out: a game thread parked inside fprintf would
	 * hold stderr's lock.
	 */
	if (old)
		fflush(stderr);
	xi_wii_finish(__atomic_load_n(&g_fatal, __ATOMIC_SEQ_CST) ? 3 : 0, 0);
	return NULL;
}

/*
 * The heartbeat: every 5 s a line on the screen and Dolphin's log, from the
 * watchdog, which never waits on IOS. Whether it goes on after a run stops
 * says whether the CPU or IOS is stuck, and the IOS call in flight longest
 * says which. A thread under the game's priority copies the lines to the
 * card's log; it waits when the card does, the watchdog never.
 */
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BEATS 8
#define BEAT_LINE 2560
static char g_beats[BEATS][BEAT_LINE];
static uint32_t g_beat_head, g_beat_tail;

static void *beat_writer(void *arg)
{
	(void)arg;
	LWP_SetThreadPriority(LWP_GetSelf(), 40);
	for (;;) {
		uint32_t head;
		int wrote = 0;

		usleep(1000000);
		/* Finished threads no new one has joined yet (plat_posix.c). */
		plat_wii_reap();
		head = __atomic_load_n(&g_beat_head, __ATOMIC_ACQUIRE);
		while (g_beat_tail != head) {
			xi_wii_card_note(g_beats[g_beat_tail % BEATS]);
			__atomic_store_n(&g_beat_tail, g_beat_tail + 1,
					 __ATOMIC_RELEASE);
			wrote = 1;
		}
		if (wrote)
			xi_wii_card_sync();
	}
	return NULL;
}

static void beat_queue(const char *line)
{
	static int writer;
	uint32_t head = __atomic_load_n(&g_beat_head, __ATOMIC_RELAXED);
	uint32_t tail = __atomic_load_n(&g_beat_tail, __ATOMIC_ACQUIRE);

	if (!writer) {
		pthread_t t;

		writer = pthread_create(&t, NULL, beat_writer, NULL) == 0 ? 1 :
									    -1;
	}
	/* When the queue is full the card is stuck. The screen has it. */
	if (writer < 0 || head - tail >= BEATS)
		return;
	snprintf(g_beats[head % BEATS], BEAT_LINE, "%s", line);
	__atomic_store_n(&g_beat_head, head + 1, __ATOMIC_RELEASE);
}

/*
 * No frame in 5 s: where the game's thread is, from its saved context, with
 * the return addresses up its stack, for powerpc-eabi-addr2line.
 */
static void stalled_at(char *line, size_t cap)
{
	const KThread *t = (const KThread *)g_host_thread;
	size_t n = strlen(line);
	uint32_t ra[10];
	uint32_t k;

	n += (size_t)snprintf(line + n, cap - n,
			      " | game thread state %u pc %08x lr %08x:",
			      (unsigned int)t->state, (unsigned int)t->ctx.pc,
			      (unsigned int)t->ctx.lr);
	k = wl_platform_backtrace_from(t->ctx.gpr[1], t->ctx.lr, ra, 10);
	for (uint32_t i = 0; i < k && n + 10 < cap; ++i)
		n += (size_t)snprintf(line + n, cap - n, " %08x",
				      (unsigned int)ra[i]);
}

/* Lines off the beat's own: to the screen, Dolphin's log and the stream. */
static void beat_side(const char *line)
{
	if (xi_wii_screen())
		printf("%s\n", line);
	SYS_Report("%s\n", line);
	xi_net_stream_line(line);
}

#define PUT(...) \
	(n += n < cap ? (size_t)snprintf(out + n, cap - n, __VA_ARGS__) : 0u)

/*
 * The swap's reads (faults that read the card, their time, the KB) and
 * writes (pages, write calls, the time a page, the KB), the slow path's
 * time and its longest fault, the read-ahead's pages used and dropped, the
 * changed victims that were zeros, the slow path's time with the guest
 * lock held and on the game's thread, the swap file's slots, and the
 * writes by size.
 */
static size_t beat_swap(char *out, size_t cap, const struct XiMmuStats *m,
			const struct XiMmuStats *was)
{
	uint32_t dr = m->read - was->read, dw = m->written - was->written;
	uint32_t dwr = m->writes - was->writes;
	double rms = (double)(m->read_ns - was->read_ns) / 1e6;
	double wms = (double)(m->write_ns - was->write_ns) / 1e6;
	uint32_t dirty = m->ev_dirty - was->ev_dirty +
			 (m->zero_skipped - was->zero_skipped);
	size_t n = 0;

	if (!dr && !dw && m->slow == was->slow)
		return 0;
	PUT("; swap: %u faults read in %.0f ms (%.1f each, %u KB), %u pages in %u writes (%.2f ms a page, %u KB), slow %.0f ms (longest %.1f), ahead used %u of %u (dropped %u), zeros %u of %u changed (%u not written), with the guest lock %.1f s, game thread %.1f s; slots %u (peak %u of %u",
	    (unsigned int)dr, rms, dr ? rms / dr : 0.0,
	    (unsigned int)(m->read_kb - was->read_kb), (unsigned int)dw,
	    (unsigned int)dwr, dw ? wms / dw : 0.0,
	    (unsigned int)(m->write_kb - was->write_kb),
	    (double)(m->slow_ns - was->slow_ns) / 1e6,
	    (double)m->fault_max_us / 1e3,
	    (unsigned int)(m->prefetch_used - was->prefetch_used),
	    (unsigned int)(m->prefetched - was->prefetched),
	    (unsigned int)(m->prefetch_dropped - was->prefetch_dropped),
	    (unsigned int)(m->zero_dirty - was->zero_dirty),
	    (unsigned int)dirty,
	    (unsigned int)(m->zero_skipped - was->zero_skipped),
	    (double)(m->locked_ns - was->locked_ns) / 1e9,
	    (double)(m->game_ns - was->game_ns) / 1e9,
	    (unsigned int)m->slots_live, (unsigned int)m->slots_peak,
	    (unsigned int)m->slots_cap);
	if (m->single_writes != was->single_writes)
		PUT(", %u single",
		    (unsigned int)(m->single_writes - was->single_writes));
	PUT(")");
	if (dwr) {
		uint32_t h[6];

		for (int k = 0; k < 6; ++k)
			h[k] = m->write_hist[k] - was->write_hist[k];
		PUT(", writes by pages 1:%u 2-3:%u 4-7:%u 8-15:%u 16-31:%u 32+:%u",
		    (unsigned int)h[0], (unsigned int)h[1], (unsigned int)h[2],
		    (unsigned int)h[3], (unsigned int)h[4], (unsigned int)h[5]);
	}
	/* The fixed handle's exact reads: their runs, and slots not read. */
	if (m->read_runs != was->read_runs)
		PUT(", %u read runs (%u slots of the windows not read)",
		    (unsigned int)(m->read_runs - was->read_runs),
		    (unsigned int)(m->ahead_skipped - was->ahead_skipped));
	return n;
}

/*
 * The write-behind cleaner (FFXI_WII_CLEAN): pages cleaned ahead (batches,
 * write calls, KB, its card time, its lock time), the writes wasted
 * (changed again, lost to a decommit or discard, failed), its turns given
 * up to faults and to a freeze, the longest write call; then the reclaims
 * that still waited on a write of a changed victim, of all of them.
 */
static size_t beat_clean(char *out, size_t cap, const struct XiMmuStats *m,
			 const struct XiMmuStats *was)
{
	uint32_t dcl = m->reclaim_clean - was->reclaim_clean;
	uint32_t dwt = m->reclaim_waited - was->reclaim_waited;
	const char *dead = m->clean_dead == 1 ? ", GAVE UP: a write failed" :
			   m->clean_dead      ? ", GAVE UP: a write hung" :
						"";
	size_t n = 0;

	if (!m->clean_n && m->clean_batches == was->clean_batches)
		return 0;
	PUT("; clean (%u ahead%s): %u pages cleaned in %u batches, %u write calls %u KB %.0f ms, locked %.1f ms; wasted %u changed again, %u lost, %u not written; gave way %u times, frozen %u, longest call %u ms; reclaims that still waited on a write %u of %u",
	    (unsigned int)m->clean_n, dead,
	    (unsigned int)(m->clean_cleaned - was->clean_cleaned),
	    (unsigned int)(m->clean_batches - was->clean_batches),
	    (unsigned int)(m->clean_cmds - was->clean_cmds),
	    (unsigned int)(m->clean_kb - was->clean_kb),
	    (double)(m->clean_ns - was->clean_ns) / 1e6,
	    (double)(m->clean_lock_ns - was->clean_lock_ns) / 1e6,
	    (unsigned int)(m->clean_dirtied - was->clean_dirtied),
	    (unsigned int)(m->clean_lost - was->clean_lost),
	    (unsigned int)(m->clean_failed - was->clean_failed),
	    (unsigned int)(m->clean_yields - was->clean_yields),
	    (unsigned int)(m->clean_frozen - was->clean_frozen),
	    (unsigned int)m->clean_cmd_max_ms, (unsigned int)dwt,
	    (unsigned int)(dwt + dcl));
	return n;
}

/*
 * FFXI_WII_DISCARD: the freed heap blocks' pages, discarded or marked,
 * with a frame, changed, with a swap copy; skipped, again; their first
 * touches since. In count and check modes, the marked pages the pager
 * read back, wrote, and took back unwritten.
 */
static size_t beat_freed(char *out, size_t cap, const struct XiMmuStats *m,
			 const struct XiMmuStats *was)
{
	static const char *const modes[] = { "off", "discarded", "count",
					     "check" };
	size_t n = 0;

	if (m->freed_blocks == was->freed_blocks &&
	    m->freed_touched == was->freed_touched &&
	    m->freed_written == was->freed_written &&
	    m->freed_dropped == was->freed_dropped)
		return 0;
	PUT("; freed (%s): %u blocks, %u pages (%u framed, %u changed, %u copies; %u skipped, %u again), touched %u (%u loads",
	    m->discard < 4 ? modes[m->discard] : "off",
	    (unsigned int)(m->freed_blocks - was->freed_blocks),
	    (unsigned int)(m->freed_pages - was->freed_pages),
	    (unsigned int)(m->freed_frames - was->freed_frames),
	    (unsigned int)(m->freed_dirty - was->freed_dirty),
	    (unsigned int)(m->freed_slots - was->freed_slots),
	    (unsigned int)(m->freed_skipped - was->freed_skipped),
	    (unsigned int)(m->freed_again - was->freed_again),
	    (unsigned int)(m->freed_touched - was->freed_touched),
	    (unsigned int)(m->freed_loads - was->freed_loads));
	if (m->freed_stale != was->freed_stale)
		PUT(", %u stale, the last at %08x from %08x",
		    (unsigned int)(m->freed_stale - was->freed_stale),
		    (unsigned int)m->last_stale_ea,
		    (unsigned int)m->last_stale_pc);
	PUT(")");
	if (m->discard >= 2)
		PUT(", before a touch: read back %u, written %u, taken back unwritten %u",
		    (unsigned int)(m->freed_swapin - was->freed_swapin),
		    (unsigned int)(m->freed_written - was->freed_written),
		    (unsigned int)(m->freed_dropped - was->freed_dropped));
	return n;
}

/*
 * The card's commands by size (sectors 1, 2-8, 9-64, 65-255, 256+) and
 * time, with the pager's share on the counting disc.
 */
static size_t beat_card(char *out, size_t cap)
{
	static struct XiSdCounts was;
	struct XiSdCounts sd;
	uint32_t c[2] = { 0, 0 }, us[2] = { 0, 0 }, d[2][5];
	size_t n = 0;

	xi_wii_sd_counts(&sd);
	for (int w = 0; w < 2; ++w)
		for (int k = 0; k < 5; ++k) {
			d[w][k] = sd.n[w][k] - was.n[w][k];
			c[w] += d[w][k];
			us[w] += sd.us[w][k] - was.us[w][k];
		}
	if (sd.kind && (c[0] || c[1])) {
		PUT("; card: reads %u/%u/%u/%u/%u %.0f ms (%u KB), writes %u/%u/%u/%u/%u %.0f ms (%u KB)",
		    (unsigned int)d[0][0], (unsigned int)d[0][1],
		    (unsigned int)d[0][2], (unsigned int)d[0][3],
		    (unsigned int)d[0][4], us[0] / 1e3,
		    (unsigned int)((sd.sectors[0] - was.sectors[0]) / 2u),
		    (unsigned int)d[1][0], (unsigned int)d[1][1],
		    (unsigned int)d[1][2], (unsigned int)d[1][3],
		    (unsigned int)d[1][4], us[1] / 1e3,
		    (unsigned int)((sd.sectors[1] - was.sectors[1]) / 2u));
		if (sd.kind == 1)
			PUT(" (the pager's: %u reads %u KB %.0f ms, %u writes %u KB %.0f ms)",
			    (unsigned int)(sd.pager_n[0] - was.pager_n[0]),
			    (unsigned int)((sd.pager_sectors[0] -
					    was.pager_sectors[0]) /
					   2u),
			    (sd.pager_us[0] - was.pager_us[0]) / 1e3,
			    (unsigned int)(sd.pager_n[1] - was.pager_n[1]),
			    (unsigned int)((sd.pager_sectors[1] -
					    was.pager_sectors[1]) /
					   2u),
			    (sd.pager_us[1] - was.pager_us[1]) / 1e3);
	}
	was = sd;
	return n;
}

/*
 * The game's file opens and reads (the copies into guest memory apart),
 * then the reads by way: the DATs sector-direct (their card time, copies,
 * xiwl's commands, the reads that fell back to libfat) and the rest
 * through libfat.
 */
static size_t beat_files(char *out, size_t cap)
{
	static struct PlatWiiFileStats was;
	static uint32_t cmds_was;
	struct PlatWiiFileStats f;
	size_t n = 0;

	plat_wii_file_stats(&f);
	if (f.opens != was.opens || f.reads != was.reads)
		PUT("; files: %u opens %.0f ms, %u reads %u KB %.0f ms (copy %.0f ms)",
		    (unsigned int)(f.opens - was.opens),
		    (f.open_us - was.open_us) / 1e3,
		    (unsigned int)(f.reads - was.reads),
		    (unsigned int)((f.read_bytes - was.read_bytes) >> 10),
		    (f.read_us - was.read_us) / 1e3,
		    (f.copy_us - was.copy_us) / 1e3);
	if (f.reads != was.reads || f.direct_opens != was.direct_opens) {
		WlPlatformFsFixed x;
		uint32_t cmds;

		wl_platform_fs_fixed(&x);
		cmds = x.ro_read_commands - cmds_was;
		cmds_was = x.ro_read_commands;
		PUT("; dat: direct %u opens, %u reads %u KB %.0f ms (copy %.0f ms, %u commands, %u fell back), libfat %u reads %u KB %.0f ms",
		    (unsigned int)(f.direct_opens - was.direct_opens),
		    (unsigned int)(f.direct_reads - was.direct_reads),
		    (unsigned int)((f.direct_bytes - was.direct_bytes) >> 10),
		    (f.direct_us - was.direct_us) / 1e3,
		    (f.direct_copy_us - was.direct_copy_us) / 1e3,
		    (unsigned int)cmds,
		    (unsigned int)(f.direct_failed - was.direct_failed),
		    (unsigned int)(f.libfat_reads - was.libfat_reads),
		    (unsigned int)((f.libfat_bytes - was.libfat_bytes) >> 10),
		    (f.libfat_us - was.libfat_us) / 1e3);
	}
	was = f;
	return n;
}

/* The game thread's Sleep calls, and its waits for the guest lock after. */
static size_t beat_sleeps(char *out, size_t cap)
{
	static uint32_t was[3];
	uint32_t sl[3];
	size_t n = 0;

	gt_game_sleep_stats(&sl[0], &sl[1], &sl[2]);
	if (sl[0] != was[0])
		PUT("; game thread: %u Sleeps %.1f s, then the lock %.1f s",
		    (unsigned int)(sl[0] - was[0]), (sl[1] - was[1]) / 1e6,
		    (sl[2] - was[2]) / 1e6);
	memcpy(was, sl, sizeof(sl));
	return n;
}

#undef PUT

/*
 * The beat's account of the 5 s since the last, after the counts tools
 * read. A part with nothing to say is left out.
 */
static void beat_detail(char *out, size_t cap, const struct XiMmuStats *m)
{
	static struct XiMmuStats was;
	char lb[400];
	size_t n = 0;

	out[0] = 0;
	n += beat_swap(out + n, cap - n, m, &was);
	n += n < cap ? beat_clean(out + n, cap - n, m, &was) : 0;
	n += n < cap ? beat_freed(out + n, cap - n, m, &was) : 0;
	was = *m;
	n += n < cap ? beat_card(out + n, cap - n) : 0;
	n += n < cap ? beat_files(out + n, cap - n) : 0;
	n += n < cap ? beat_sleeps(out + n, cap - n) : 0;
	xi_wii_logbehind_text(lb, sizeof(lb));
	if (!strncmp(lb, "log behind:", 11) && n < cap)
		snprintf(out + n, cap - n, "; %s", lb);
	xi_mmu_max_reset();
}

/*
 * FFXI_WII_REUSE=1: the slow data faults that took a frame, by how many MB
 * more frames would have saved them, as "+M MB F%/T%" (F of the faults the
 * clock caused, T of their time); those it caused longer ago than it
 * measures ("beyond"); first touches apart, since no pool saves them; and
 * where half and nine tenths of that time would have gone. One part since
 * the last report, one since the start.
 */
static size_t reuse_part(char *out, size_t cap, const char *what,
			 const struct XiMmuReuse *r,
			 const struct XiMmuReuse *was)
{
	static const uint32_t marks[] = { 1,  2,  3,  4,  6,  8,
					  12, 16, 24, 32, 48, 64 };
	uint32_t n[XI_MMU_REUSE_CLASSES], back, cn = 0, half = 0, most = 0;
	uint32_t most_n = 0, mi = 0;
	double us[XI_MMU_REUSE_CLASSES], back_us, ct = 0;
	size_t k = 0;

#define PUT(...) \
	(k += k < cap ? (size_t)snprintf(out + k, cap - k, __VA_ARGS__) : 0u)
	for (int c = 0; c < XI_MMU_REUSE_CLASSES; ++c) {
		n[c] = r->n[c] - (was ? was->n[c] : 0);
		us[c] = (double)(r->us[c] - (was ? was->us[c] : 0));
	}
	back = n[XI_MMU_REUSE_FAR];
	back_us = us[XI_MMU_REUSE_FAR];
	for (uint32_t m = 0; m < r->mb; ++m) {
		back += n[m];
		back_us += us[m];
	}
	/* The code's faults: the share of the time no more data frames save. */
	PUT("%s: %u faults on pages the clock took back (%.1f s), %u first touches (%.1f s), %u needed no frame, %u code (%.1f s)",
	    what, (unsigned int)back, back_us / 1e6,
	    (unsigned int)n[XI_MMU_REUSE_COLD], us[XI_MMU_REUSE_COLD] / 1e6,
	    (unsigned int)n[XI_MMU_REUSE_NONE],
	    (unsigned int)n[XI_MMU_REUSE_CODE], us[XI_MMU_REUSE_CODE] / 1e6);
	if (!back)
		return k;
	PUT("; saved with more frames (faults/time):");
	for (uint32_t m = 0; m < r->mb; ++m) {
		cn += n[m];
		ct += us[m];
		if (!half && ct >= back_us * 0.5)
			half = m + 1;
		if (!most && ct >= back_us * 0.9)
			most = m + 1;
		if (!most_n && cn >= back * 0.9)
			most_n = m + 1;
		if (mi < ARRAY_SIZE(marks) && m + 1 == marks[mi]) {
			PUT(" +%u MB %u%%/%u%%", (unsigned int)(m + 1),
			    (unsigned int)(100.0 * cn / back),
			    (unsigned int)(back_us > 0 ? 100.0 * ct / back_us :
							 0));
			++mi;
		}
	}
	PUT("; beyond +%u MB %u%%/%u%%; half the time saved at %s%u MB, nine tenths at %s%u MB; nine tenths of the faults at %s%u MB",
	    (unsigned int)r->mb,
	    (unsigned int)(100.0 * n[XI_MMU_REUSE_FAR] / back),
	    (unsigned int)(back_us > 0 ?
				   100.0 * us[XI_MMU_REUSE_FAR] / back_us :
				   0),
	    half ? "+" : "more than +", (unsigned int)(half ? half : r->mb),
	    most ? "+" : "more than +", (unsigned int)(most ? most : r->mb),
	    most_n ? "+" : "more than +",
	    (unsigned int)(most_n ? most_n : r->mb));
#undef PUT
	return k;
}

/* Every FFXI_WII_REUSE_SECS (30, at least 5) seconds. */
static void reuse_report(u64 secs, uint32_t frames)
{
	/* Off the watchdog's stack. */
	static struct XiMmuReuse r, was;
	static char line[2][720];
	static long every;
	static u64 next, last;
	char what[80];

	if (!xi_mmu_reuse(&r))
		return;
	if (!every) {
		const char *e = getenv("FFXI_WII_REUSE_SECS");

		every = e && atol(e) >= 5 ? atol(e) : 30;
		next = (u64)every;
	}
	if (secs < next)
		return;
	snprintf(
		what, sizeof(what),
		"[reuse] %us, the last %lus (%u frames, %u dropped past +%u MB)",
		(unsigned int)secs, (unsigned long)(secs - last),
		(unsigned int)frames, (unsigned int)r.dropped,
		(unsigned int)r.mb);
	next = secs + (u64)every;
	last = secs;
	reuse_part(line[0], sizeof(line[0]), what, &r, &was);
	snprintf(what, sizeof(what), "[reuse] %us, since the start",
		 (unsigned int)secs);
	reuse_part(line[1], sizeof(line[1]), what, &r, NULL);
	was = r;
	for (int i = 0; i < 2; ++i)
		beat_side(line[i]);
}

/*
 * The cleaner's diagnostics (FFXI_WII_CLEAN_DIAG=1), on a line of their
 * own so a busy loading beat cannot crowd them out.
 */
static int clean_diag_text(char *out, size_t cap, u64 secs)
{
	static struct XiMmuCleanDiag was;
	struct XiMmuCleanDiag m;

	if (!xi_mmu_clean_diag(&m))
		return 0;
#define D(field) ((unsigned int)(m.field - was.field))
	snprintf(
		out, cap,
		"[clean-diag] %us: passes %u scans %u no-batch %u taken %u; scanned %u no-frame %u not-candidate %u (flags %u ref %u unchanged %u) zero %u candidates %u; slot-short %u missing-pages %u recheck %u; locks %u WAIT %.3f ms HELD %.3f ms (all passes, released locks)",
		(unsigned int)secs, D(passes), D(scans), D(no_batch), D(taken),
		D(scanned), D(no_frame),
		D(blocked) + D(referenced) + D(unchanged), D(blocked),
		D(referenced), D(unchanged), D(zero), D(candidates),
		D(slot_short), D(slot_missing), D(recheck), D(locks),
		(double)(m.wait_ns - was.wait_ns) / 1e6,
		(double)(m.held_ns - was.held_ns) / 1e6);
#undef D
	was = m;
	return 1;
}

/* Once: a game thread past 3/4 of its stack (FFXI_WII_STACK_KB too small). */
static void stack_lines(const struct XiStackStats *ss, char *hl, size_t cap)
{
	static int warned;
	static uint32_t records_then;

	if (ss->warn_depth && !warned) {
		warned = 1;
		snprintf(
			hl, cap,
			"[stack] warning: a game thread went %u bytes deep of its %u KB stack (fn %08x, guest %08x): past 3/4, raise FFXI_WII_STACK_KB",
			(unsigned int)ss->warn_depth,
			(unsigned int)(ss->warn_of >> 10),
			(unsigned int)ss->warn_fn, (unsigned int)ss->warn_tag);
		beat_side(hl);
	}
	/* Each new deepest of the game's threads, with its starts. */
	if (ss->game_records != records_then) {
		records_then = ss->game_records;
		snprintf(
			hl, cap,
			"[stack] game thread record: %u bytes deep of %u KB (fn %08x, guest %08x)",
			(unsigned int)ss->game_deepest,
			(unsigned int)(ss->game_of >> 10),
			(unsigned int)ss->game_fn, (unsigned int)ss->game_tag);
		SYS_Report("%s\n", hl);
		xi_net_stream_line(hl);
	}
}

/*
 * Every 30 s, and every beat once the heap has refused: who holds its
 * large blocks, the FFXI_HEAP_TOP (6, at most 64) largest owners, with the
 * stacks' and the reaper's figures. Past the first line's room the rest go
 * on "[heap] owners" lines.
 */
static void heap_lines(u64 secs, const struct XiHeapRoom *hr)
{
	static uint32_t failed_then;
	static int top_n;
	/* Off the watchdog's stack. */
	static char top[64 * 44 + 8], hl[1600];
	struct XiStackStats ss;
	uint32_t reaped, waiting, lost, reused, made, kept, bfreed, bpool,
		bspills;
	const char *t = top;
	int n;

	if (!top_n) {
		const char *e = getenv("FFXI_HEAP_TOP");

		top_n = e && atoi(e) > 0 ? atoi(e) : 6;
		if (top_n > 64)
			top_n = 64;
	}
	if (secs % 30 >= 5 && hr->failed == failed_then)
		return;
	failed_then = hr->failed;
	if (xi_heap_top(top, sizeof(top), top_n) <= 0)
		return;
	xi_stack_stats(&ss);
	plat_wii_reap_stats(&reaped, &waiting, &lost);
	plat_wii_stack_stats(&reused, &made, &kept);
	plat_wii_bounce_stats(&bfreed, &bpool, &bspills);
	n = snprintf(
		hl, sizeof(hl),
		"[heap] stacks: the deepest %u KB of %u, the game threads' %u KB of %u (%u threads, %u running; reaped %u, %u waiting, %u lost; stacks reused %u, made %u, kept %u; file buffers: pool %u, %u calls past it, %u threads' freed); %u large blocks not tracked; the large blocks held: ",
		(unsigned int)(ss.deepest >> 10),
		(unsigned int)(ss.deepest_of >> 10),
		(unsigned int)(ss.game_deepest >> 10),
		(unsigned int)(ss.game_of >> 10), (unsigned int)ss.seen,
		(unsigned int)ss.live, (unsigned int)reaped,
		(unsigned int)waiting, (unsigned int)lost, (unsigned int)reused,
		(unsigned int)made, (unsigned int)kept, (unsigned int)bpool,
		(unsigned int)bspills, (unsigned int)bfreed,
		(unsigned int)hr->big_dropped);
	while (*t && n > 0 && n < (int)sizeof(hl)) {
		/* As much of the list as the line holds, cut after an owner. */
		size_t room = sizeof(hl) - (size_t)n - 1, len = strlen(t);

		if (len > room) {
			len = room;
			while (len && strncmp(t + len, ", ", 2))
				--len;
			if (!len)
				break;
		}
		memcpy(hl + n, t, len);
		hl[n + len] = 0;
		t += len;
		if (!strncmp(t, ", ", 2))
			t += 2;
		beat_side(hl);
		n = snprintf(hl, sizeof(hl), "[heap] owners (more): ");
	}
	stack_lines(&ss, hl, sizeof(hl));
}

static int faultmap_on(void)
{
	static int on = -1;

	if (on < 0)
		on = getenv("FFXI_WII_FAULTMAP") &&
		     getenv("FFXI_WII_FAULTMAP")[0] == '1';
	return on;
}

static void heartbeat(u64 secs)
{
	static unsigned long frames_then;
	/* Off the watchdog's stack: only it beats. */
	static char line[BEAT_LINE], swap[1240], regions[820];
	static uint32_t reg_was[XI_REG_N][XI_REGC_N];
	unsigned long frames = frames_now();
	struct XiMmuStats m;
	struct XiHeapRoom hr;
	char ios[128], heap[420], refused[48] = "", dups[48] = "";
	int hn;

	xi_mmu_stats(&m);
	xi_ios_in_flight(ios, sizeof(ios));
	xi_heap_room(&hr);
	hn = snprintf(
		heap, sizeof(heap),
		"; heap's arenas %u/%u KB unclaimed (MEM2's least %u KB), %u KB in %u large blocks",
		(unsigned int)(hr.unclaimed1 >> 10),
		(unsigned int)(hr.unclaimed2 >> 10),
		(unsigned int)(hr.low2 >> 10),
		(unsigned int)(hr.big_bytes >> 10), (unsigned int)hr.big_live);
	if (hr.failed && hn > 0 && hn < (int)sizeof(heap))
		hn += snprintf(
			heap + hn, sizeof(heap) - (size_t)hn,
			" (%u allocations failed, the last %u bytes from %08x)",
			(unsigned int)hr.failed,
			(unsigned int)hr.last_failed_size,
			(unsigned int)hr.last_failed_from);
	if (hn > 0 && hn + 4 < (int)sizeof(heap)) {
		heap[hn++] = ';', heap[hn++] = ' ';
		if (xi_arenas_text(heap + hn, sizeof(heap) - (size_t)hn) <= 0)
			heap[hn - 2] = 0;
	}
	if (m.refused)
		snprintf(refused, sizeof(refused), ", %u refused (last %08x)",
			 (unsigned int)m.refused,
			 (unsigned int)m.last_refused_ea);
	if (m.dup_pte)
		snprintf(dups, sizeof(dups),
			 ", %u PTEs already there (%u wrong)",
			 (unsigned int)m.dup_pte, (unsigned int)m.dup_bad);
	beat_detail(swap, sizeof(swap), &m);
	/* FFXI_WII_FAULTMAP=1: the faults, reads and writes by region. */
	regions[0] = 0;
	if (faultmap_on()) {
		region_beat(regions, sizeof(regions),
			    (const uint32_t (*)[XI_REGC_N])m.reg,
			    (const uint32_t (*)[XI_REGC_N])reg_was);
		memcpy(reg_was, m.reg, sizeof(reg_was));
	}
	snprintf(
		line, sizeof(line),
		"[beat] %us: %lu frames (+%lu); mmu %u/%u used, %u slow, %u read, %u written%s%s%s%s%s; %s",
		(unsigned int)secs, frames, frames - frames_then,
		(unsigned int)m.frames_used, (unsigned int)m.frames,
		(unsigned int)m.slow, (unsigned int)m.read,
		(unsigned int)m.written, swap, regions, refused, dups, heap,
		ios);
	if (frames == frames_then && g_host_thread)
		stalled_at(line, sizeof(line));
	frames_then = frames;
	heap_lines(secs, &hr);
	reuse_report(secs, m.frames);
	if (xi_wii_screen()) {
		printf("%s\n", line);
		fflush(stdout);
	}
	/* Dolphin's log now: the writer never runs while the game spins. */
	SYS_Report("%s\n", line);
	xi_net_stream_line(line);
	beat_queue(line);
	if (clean_diag_text(line, sizeof(line), secs)) {
		beat_side(line);
		beat_queue(line);
	}
}

/*
 * FFXI_WII_PROFILE=<start s>,<seconds>[,<hz>]: xiwl's sampling profiler
 * from that many seconds after the start for that long (500 samples a
 * second by default), every thread's, then sent as lines of the network
 * log for wl_profile.py. The watchdog starts and stops it, as a busy game
 * never starves it.
 */
static struct {
	long at, secs;
	uint32_t hz;
	/* 0 not asked or done, 1 waiting, 2 running */
	int state;
	/* The ring is not made yet: it is made once the frames are. */
	int lazy;
	uint32_t *words;
	WlProfileRing ring;
} g_prof;

/*
 * The ring (1.1 MB at 20 s and 500 Hz) is made once the pager has its
 * frames, so it comes out of the host's keep, not out of the MEM2 the
 * frames are measured from. FFXI_WII_PROFILE_EARLY=1 makes it at the
 * watchdog's start.
 */
static int profile_ring(void)
{
	uint32_t depth = WL_PROFILE_MAX_DEPTH;
	uint32_t samples = (uint32_t)(g_prof.secs * (long)g_prof.hz) + 64;
	uint32_t words = samples * (WL_PROFILE_HEADER_WORDS + depth);

	g_prof.lazy = 0;
	g_prof.words = (uint32_t *)malloc((size_t)words * 4);
	if (g_prof.words &&
	    wl_profile_ring_init(&g_prof.ring, g_prof.words, words, depth,
				 WL_PROFILE_STOP_WHEN_FULL) == WL_OK)
		return 1;
	xi_logf("profile: no room for %u samples", (unsigned int)samples);
	free(g_prof.words);
	g_prof.words = NULL;
	g_prof.state = 0;
	return 0;
}

static void profile_init(void)
{
	const char *e = getenv("FFXI_WII_PROFILE");
	long at = 0, secs = 20, hz = 500;

	if (!e || !*e)
		return;
	if (sscanf(e, "%ld,%ld,%ld", &at, &secs, &hz) < 1 || secs <= 0 ||
	    hz <= 0 || hz > 5000)
		return;
	g_prof.at = at;
	g_prof.secs = secs;
	g_prof.hz = (uint32_t)hz;
	g_prof.state = 1;
	g_prof.lazy = 1;
	if (env_is("FFXI_WII_PROFILE_EARLY", '1'))
		profile_ring();
}

/*
 * The dump goes into the log stream as lines, from a thread of its own
 * that waits for room in the stream's ring. Not to the card: a dump
 * written there from here came back with its start written over and over.
 */
static void profile_line(void *user, const char *line)
{
	(void)user;
	if (!xi_net_stream_active()) {
		/* No stream: Dolphin's log. */
		SYS_Report("%s\n", line);
		return;
	}
	/* 30 s at most a line. */
	for (int waited = 0; xi_net_stream_active() &&
			     xi_net_stream_room() < 512u && waited < 6000;
	     ++waited)
		usleep(5000);
	xi_net_stream_line(line);
}

static void *profile_send(void *arg)
{
	char note[64];
	WlProfileDumpInfo info;
	uint32_t n;

	(void)arg;
	/* Above the game, under the stream: it sleeps when the ring is full. */
	LWP_SetThreadPriority(LWP_GetSelf(), 66);
	snprintf(note, sizeof(note), "from %lds for %lds", g_prof.at,
		 g_prof.secs);
	memset(&info, 0, sizeof(info));
	info.hz = g_prof.hz;
	info.main_thread = (uint32_t)(uintptr_t)g_host_thread;
	info.note = note;
	n = wl_profile_dump(&g_prof.ring, &info, profile_line, NULL);
	xi_logf("profile: %u lines sent", (unsigned int)n);
	return NULL;
}

static void profile_tick(u64 secs)
{
	pthread_t t;
	WlResult r;

	if (g_prof.state == 1 && g_prof.lazy &&
	    (xi_mmu_ready() || (long)secs >= g_prof.at) && !profile_ring())
		return;
	if (g_prof.state == 1 && (long)secs >= g_prof.at) {
		r = wl_profile_start(&g_prof.ring, g_prof.hz);
		xi_logf("profile: %s at %us, %ld s at %u Hz",
			r == WL_OK ? "started" : "not started",
			(unsigned int)secs, g_prof.secs,
			(unsigned int)g_prof.hz);
		g_prof.state = r == WL_OK ? 2 : 0;
	} else if (g_prof.state == 2 && (long)secs >= g_prof.at + g_prof.secs) {
		wl_profile_stop();
		g_prof.state = 0;
		xi_logf("profile: %u samples (%u dropped, %u late); sent as the log's WLPS lines",
			(unsigned int)g_prof.ring.count,
			(unsigned int)g_prof.ring.dropped,
			(unsigned int)g_prof.ring.late);
		if (pthread_create(&t, NULL, profile_send, NULL) != 0)
			xi_logf("profile: no thread to send it");
	}
}

/*
 * The loading mark: while no frame has come for LOADMARK_MS, four small
 * squares in the picture's bottom right corner light one at a time, drawn
 * by the CPU into the framebuffer the video interface scans. The game's
 * loaders present nothing for up to a minute, and this tells that from a
 * hang. xiwl draws the next frame into its other framebuffer, so the mark
 * goes with the first frame. FFXI_WII_LOADMARK=0: none.
 */
#define LOADMARK_MS 1000u

static void fb_store(uintptr_t addr, uint32_t v)
{
	__asm__ __volatile__("stw %0,0(%1)" : : "r"(v), "b"(addr) : "memory");
}

static void load_mark(uint32_t phase)
{
	static GXRModeObj *mode;
	uintptr_t a = (uintptr_t)VIDEO_GetCurrentFramebuffer();
	uintptr_t fb;
	uint32_t pitch, x0, y0, w, step;

	if (!mode)
		mode = VIDEO_GetPreferredMode(NULL);
	if (!a || !mode || mode->fbWidth < 128 || mode->xfbHeight < 64)
		return;
	if ((a & 0xC0000000u) != 0x80000000u &&
	    (a & 0xC0000000u) != 0xC0000000u)
		return;
	/* Uncached, so nothing to flush. Two pixels a word: Y U Y V. */
	fb = (a & 0x3FFFFFFFu) | 0xC0000000u;
	pitch = mode->fbWidth / 2u;
	x0 = (mode->fbWidth - 72u) / 2u;
	y0 = mode->xfbHeight - 40u;
	/* At 16:9 the picture is stretched: narrower squares stay square. */
	w = xi_wii_wide() ? 3u : 4u;
	step = 2u * w;
	for (uint32_t i = 0; i < 4; ++i) {
		/* White or dark grey. */
		uint32_t c = i == phase ? 0xEB80EB80u : 0x50805080u;

		for (uint32_t y = 0; y < 8; ++y)
			for (uint32_t x = 0; x < w; ++x)
				fb_store(fb + 4u * ((y0 + y) * pitch + x0 +
						    i * step + x),
					 c);
	}
}

/* A fatal error's line is on the card, or the card took too long. */
static int fatal_due(void)
{
	uint32_t now = (uint32_t)ticks_to_millisecs(gettime());

	if (!__atomic_load_n(&g_fatal, __ATOMIC_SEQ_CST))
		return 0;
	if (__atomic_load_n(&g_fatal_logged, __ATOMIC_SEQ_CST))
		return 1;
	return now - __atomic_load_n(&g_fatal_at, __ATOMIC_SEQ_CST) >=
	       FATAL_WAIT_MS;
}

/* Why the run should end now, or NULL. */
static const char *out_reason(u64 start, long limit, uint32_t home_ms, int scan)
{
	switch (out_why()) {
	case OUT_POWER:
		return "the power button";
	case OUT_LOADER:
		return "the Reset button";
	case OUT_QUIT:
		return "QUIT from the PC";
	}
	if (scan && xi_wii_pads_home_ms() >= home_ms)
		return "HOME held";
	if (scan && xi_wii_pads_gc_start())
		return "Start on the GameCube controller";
	if (limit > 0 && ticks_to_secs(gettime() - start) >= (u64)limit)
		return "the time limit (FFXI_WII_TIMEOUT)";
	if (fatal_due())
		return "a fatal error (the line before)";
	if (!xi_wii_exit_old() && xi_wii_exiting())
		return "the program's own end";
	return NULL;
}

/* FFXI_WII_EXITOLD=1: LEAVE_MS from the start, then the bare stub. */
static void leave_old(const char *why, u64 asked)
{
	while (ticks_to_millisecs(gettime() - asked) < LEAVE_MS)
		usleep(100000);
	SYS_Report("%s: the way out stuck for %u s; straight to the stub\n",
		   why, LEAVE_MS / 1000);
	if (xi_wii_has_loader()) {
		IRQ_Disable();
		xi_wii_jump_to_loader();
	}
}

/*
 * The hardened way out (exit_wii.h): its stages painted on the TV, and the
 * hard exit only once no stage has been reached for FFXI_WII_EXIT_STALL_MS
 * (default 8000).
 */
static void leave_watch(const char *why, u64 asked)
{
	const char *se = getenv("FFXI_WII_EXIT_STALL_MS");
	uint32_t stall = se && atoi(se) > 0 ? (uint32_t)atoi(se) : 8000u;

	for (;;) {
		uint32_t since;

		usleep(100000);
		xi_wii_exit_paint();
		since = xi_wii_exit_stage_now() ?
				xi_wii_exit_since_ms() :
				(uint32_t)ticks_to_millisecs(gettime() - asked);
		if (since >= stall)
			break;
	}
	xi_wii_exit_hard(why);
}

static void start_leave(void)
{
	lwp_t t;

	if (xi_wii_exit_old()) {
		pthread_t p;

		if (pthread_create(&p, NULL, leave, NULL) != 0)
			leave(NULL);
		return;
	}
	if (xi_wii_exiting())
		return;
	/* Marked at once, with no I/O: the game's threads park from now. */
	xi_wii_exit_mark();
	if (LWP_CreateThread(&t, leave, NULL, g_leave_stack,
			     sizeof(g_leave_stack), 72) < 0)
		SYS_Report("%s: no thread for the way out\n", g_why);
}

/*
 * The watchdog, at LWP priority 75 (FFXI_WII_WD_PRIO): above the game (64)
 * and under libogc's own drivers (the Wii Remotes' is 80). LWP's numbers
 * run the other way from pthread's: libogc 3 makes a pthread at the lowest
 * priority, so this thread sets its own. It polls every 50 ms and nothing
 * it calls waits on IOS. HOME counts once held FFXI_WII_HOME_MS (1000).
 */
static void *watchdog(void *arg)
{
	const char *pr = getenv("FFXI_WII_WD_PRIO");
	const char *hm = getenv("FFXI_WII_HOME_MS");
	const char *e = getenv("FFXI_WII_TIMEOUT");
	int scan = !env_is("FFXI_WII_WD_NOPADS", '1');
	int mark = !env_is("FFXI_WII_LOADMARK", '0');
	uint32_t home_ms = hm && *hm ? (uint32_t)strtoul(hm, NULL, 10) : 1000u;
	long limit = e ? atol(e) : 900;
	u64 start = gettime(), beat = start, mark_since = start, asked;
	unsigned long mark_frames = frames_now();
	const char *why = NULL;

	(void)arg;
	LWP_SetThreadPriority(LWP_GetSelf(), pr ? (u32)atoi(pr) : 75);
	home_ms = home_ms ? home_ms : 1u;
	profile_init();
	while (!why) {
		unsigned long fr = frames_now();
		u64 now;

		usleep(50000);
		now = gettime();
		profile_tick(ticks_to_secs(now - start));
		if (fr != mark_frames) {
			mark_frames = fr;
			mark_since = now;
		} else if (mark && ticks_to_millisecs(now - mark_since) >=
					   LOADMARK_MS) {
			load_mark((uint32_t)(ticks_to_millisecs(now) / 250u) &
				  3u);
		}
		if (ticks_to_millisecs(now - beat) >= 5000) {
			beat = now;
			heartbeat(ticks_to_secs(beat - start));
		}
		/* Under the game's own reads' lock (pads_wii.c). */
		if (scan)
			xi_wii_pads_scan(NULL);
		why = out_reason(start, limit, home_ms, scan);
	}
	g_why = why;
	start_leave();
	asked = gettime();
	if (xi_wii_exit_old())
		leave_old(why, asked);
	else
		leave_watch(why, asked);
	return NULL;
}

static void wl_sink(void *user, WlLogLevel level, const char *tag,
		    const char *line)
{
	(void)user;
	xi_logf("[wl] %s%s: %s",
		level == WL_LOG_LEVEL_ERROR ? "ERROR " :
		level == WL_LOG_LEVEL_WARN  ? "warning " :
					      "",
		tag, line);
}

/*
 * xiwl's memory system, up before anything else. GX's FIFO must be in MEM1,
 * and this program's code fills most of MEM1, so by the time the game makes
 * its device libogc's heap hands out MEM2. xiwl claims the top of MEM1 for
 * the FIFO and its thread stacks, and nothing of MEM2; the rest stays
 * libogc's. The pictures come up when the game makes its device.
 */
static void wl_start(void)
{
	WlMemTagDef tags[WL_TAG_BUILTIN_COUNT];
	WlMemConfig c;
	WlResult r;

	memcpy(tags, wl_mem_builtin_tags(), sizeof(tags));
	for (uint32_t i = 0; i < WL_TAG_BUILTIN_COUNT; ++i)
		tags[i].budget = 0;
	tags[WL_TAG_STACK].budget = 128u << 10;
	/* The processor waits when the FIFO fills. */
	tags[WL_TAG_GXFIFO].budget = 256u << 10;
	wl_mem_config_default(&c);
	c.tags = tags;
	c.tag_count = WL_TAG_BUILTIN_COUNT;
	c.frame_arena_size = 0;
	c.scene_stack_size = 0;
	c.claim[WL_MEM1] = WL_MEM_CLAIM_NEEDED;
	c.claim[WL_MEM2] = WL_MEM_CLAIM_NEEDED;
	wl_log_set_sink(wl_sink, NULL);
	/* A CPU exception's registers go to Dolphin's log first. */
	wl_platform_crash_report_install();
	/* MEM1 has about 4 MB free at the start. Leave a little. */
	wl_platform_mem1_leave(64u << 10);
	r = wl_mem_init(&c);
	if (r != WL_OK)
		SYS_Report("wl_mem_init: %s: no pictures\n", wl_result_name(r));
}

/*
 * The L2's fast mode: 64-byte fetch and two misses in flight, by xiwl's own
 * sequence, which also takes the mode's reset out of the Homebrew Channel's
 * reload stub so the way back to the loader is safe. libogc leaves the L2
 * fetching 32 bytes, one miss at a time, and every guest page is in MEM2.
 * Then HID0[SPD] cleared, so the cache may be reached speculatively, once
 * the BATs cover exactly MEM1 and MEM2. Before any thread runs.
 * FFXI_WII_L2FAST=0 and FFXI_WII_SPD0=0 among the arguments turn them off.
 */
static char g_tune_text[256];

static int arg_is(int argc, char **argv, const char *a)
{
	for (int i = 0; i < argc; ++i)
		if (argv[i] && !strcmp(argv[i], a))
			return 1;
	return 0;
}

static void cpu_tune(int argc, char **argv)
{
	int spd0 = !arg_is(argc, argv, "FFXI_WII_SPD0=0");
	WlCpuTune t;
	WlCpuTuneReport rep;
	size_t n;

	if (arg_is(argc, argv, "FFXI_WII_L2FAST=0")) {
		snprintf(
			g_tune_text, sizeof(g_tune_text),
			"cpu config: the L2 left as libogc set it (FFXI_WII_L2FAST=0)");
		return;
	}
	memset(&t, 0, sizeof(t));
	t.l2_fast = true;
	if (spd0) {
		wl_platform_mem_bats_exact();
		t.spd0 = true;
	}
	memset(&rep, 0, sizeof(rep));
	wl_platform_cpu_tune(&t, &rep);
	wl_cpu_tune_text(&t, &rep, g_tune_text, sizeof(g_tune_text));
	if (!spd0)
		return;
	n = strlen(g_tune_text);
	snprintf(
		g_tune_text + n, sizeof(g_tune_text) - n,
		"; spd0: HID0 %08x -> %08x, SPD %s (the default; FFXI_WII_SPD0=0 keeps it set)",
		(unsigned int)rep.hid0_before, (unsigned int)rep.hid0_after,
		rep.hid0_after & 0x200u ? "still set" : "cleared");
}

/*
 * The game's DATs read sector-direct (plat_posix.c, dat_direct.h) on
 * xiwl's read-only fixed handle. Off unless FFXI_WII_DATDIRECT=1: DATs
 * read at about 2 MB/s either way, the card's time going to the pager's
 * traffic, not to libfat.
 *
 * FFXI_WII_DATBOUNCE_KB: the host buffers for reads into guest memory (256;
 * 32 to 2048). FFXI_WII_DATBOUNCES: their number (2; 0 to 8). A reader
 * that finds none free uses its thread's own. FFXI_WII_DATCHECK: the opens
 * whose cluster map is checked against libfat's bytes (8; "all"). And
 * FFXI_WII_DATCMD_KB: the most one command moves (256; 4 to 2048), since
 * every other card call waits behind it.
 */
static void *dat_open(const char *path, int *fd, uint64_t *size)
{
	WlPlatformFile *h = NULL;

	if (wl_platform_fs_open(path, WL_FILE_FIXED_READ, &h) != WL_OK)
		return NULL;
	*fd = wl_platform_fs_fd(h);
	*size = wl_platform_fs_size(h);
	return h;
}

static int dat_read(void *h, uint64_t offset, void *dst, uint32_t size,
		    int sectors)
{
	WlPlatformFile *f = (WlPlatformFile *)h;

	return (sectors ?
			wl_platform_fs_read_sectors(f, offset, dst, size) :
			wl_platform_fs_read_at(f, offset, dst, size)) == WL_OK;
}

static void dat_close(void *h)
{
	wl_platform_fs_close((WlPlatformFile *)h);
}

static uint32_t env_u32(const char *name, uint32_t def)
{
	const char *e = getenv(name);

	return e && atoi(e) > 0 ? (uint32_t)atoi(e) : def;
}

static void dat_setup(void)
{
	static const struct PlatWiiDirect ops = { dat_open, dat_read,
						  dat_close };
	const char *on = getenv("FFXI_WII_DATDIRECT");
	const char *nb = getenv("FFXI_WII_DATBOUNCES");
	const char *ck = getenv("FFXI_WII_DATCHECK");
	uint32_t cmd_kb, bounce, n, check;

	if (!on || strcmp(on, "1")) {
		xi_logf("DAT reads: through libfat (FFXI_WII_DATDIRECT=1: sector-direct)");
		return;
	}
	cmd_kb = env_u32("FFXI_WII_DATCMD_KB", WL_FS_READ_MAX_SECTORS_RO / 2u);
	if (cmd_kb < 4u)
		cmd_kb = 4u;
	if (cmd_kb > WL_FS_READ_MAX_SECTORS_TOP / 2u)
		cmd_kb = WL_FS_READ_MAX_SECTORS_TOP / 2u;
	wl_platform_fs_fixed_read_max_set(cmd_kb * 2u);
	bounce = env_u32("FFXI_WII_DATBOUNCE_KB", 256u);
	bounce = bounce < 32u ? 32u : bounce > 2048u ? 2048u : bounce;
	n = nb ? (uint32_t)atoi(nb) : 2u;
	n = n > 8u ? 8u : n;
	check = ck && !strcmp(ck, "all") ? UINT32_MAX :
		ck			 ? (uint32_t)atoi(ck) :
					   8u;
	wl_platform_fs_fixed_check_set(check);
	plat_wii_direct_set(&ops, bounce, n);
	xi_logf("DAT reads: sector-direct (xiwl's read-only fixed handle), through %u buffers of %u KB, %u KB a command at most, the first %s opens' maps checked (FFXI_WII_DATDIRECT=0: libfat)",
		(unsigned int)n, (unsigned int)bounce, (unsigned int)cmd_kb,
		check == UINT32_MAX ? "all" :
		ck		    ? ck :
				      "8");
}

/*
 * memcpy, memmove, memset and memcmp are xiwl's memfast, linked through
 * --wrap: a cache line a loop, and dcbz on whole destination lines of
 * cached RAM. FFXI_WII_MEMFASTOLD=1 gives newlib's from here on; the build's
 * XI_WII_MEMFASTOLD=1 does not link it at all.
 */
static void memfast_note(void)
{
	void *(*cpy)(void *, const void *, size_t) = memcpy;
	int wrapped;

	/* The link sends memcpy to __wrap_memcpy when it wraps it. */
	__asm__ __volatile__("" : "+r"(cpy));
	wrapped = __wrap_memcpy && cpy == __wrap_memcpy;
	if (env_is("FFXI_WII_MEMFASTOLD", '1'))
		wl_memfast_set_enabled(false);
	xi_logf("memcpy & co.: %s",
		!wrapped ?
			"newlib's (not linked: XI_WII_MEMFASTOLD=1 at the build)" :
		wl_memfast_enabled() ?
			"xiwl's memfast (FFXI_WII_MEMFASTOLD=1: newlib's)" :
			"newlib's (FFXI_WII_MEMFASTOLD=1)");
}

/*
 * The console's own counters (xiwl's hwcount: the Broadway's PMCs, the
 * GP's and the vertex cache's, the FIFO's fill, and a verdict a second on
 * what bounds the frame), armed by a hwcount.txt in the program's folder.
 * FFXI_WII_HWCOUNT=1 writes one (a block every FFXI_WII_HWCOUNT_S seconds,
 * 5) before arming; FFXI_WII_HWCOUNT=0 removes it.
 */
static void hwcount_setup(void)
{
	static const char folder[] = XI_WII_DIR;
	const char *hc = getenv("FFXI_WII_HWCOUNT");
	char path[64];

	snprintf(path, sizeof(path), "%s/hwcount.txt", folder);
	if (hc && *hc == '0') {
		remove(path);
	} else if (hc && *hc == '1') {
		FILE *f = fopen(path, "w");
		const char *s = getenv("FFXI_WII_HWCOUNT_S");

		if (f) {
			fprintf(f,
				"# written by FFXI_WII_HWCOUNT=1\nseconds %d\ncpu 1\ngp 1\nvcache 1\ntimeline 1\nselftest 1\nfirst 60\n",
				s ? atoi(s) : 5);
			fclose(f);
		}
	}
	if (wl_hwcount_arm(folder) == WL_OK)
		xi_logf("hwcount: armed (%s/hwcount.txt; FFXI_WII_HWCOUNT=0 removes it)",
			folder);
}

static void hitclock_line(const char *text)
{
	xi_logf("[hitclock] %s", text);
}

/*
 * The hit clock: FFXI_WII_HITCLOCK=1 reads the performance monitor at each
 * part of one zone or character runtime hit in FFXI_WII_HITCLOCK_N (64), a
 * [hitclock] line a part every 2 s. Not with hwcount armed: both program
 * the counters. A DOL built without the probes says so.
 */
static void hitclock_setup(void)
{
#if defined(WL_HITCLOCK_BUILT)
	wl_hitclock_init(hitclock_line, HITCLOCK_TEXT);
#else
	(void)hitclock_line;
	if (env_is("FFXI_WII_HITCLOCK", '1'))
		xi_logf("[hitclock] not in this DOL (built without the probes; XI_WII_HITCLOCK=1 builds them in)");
#endif
}

/*
 * Splits the run's arguments: NAME=value into the environment, the log
 * stream's own dropped, the rest for host64. Returns host64's argc.
 */
static int host_args(char **args)
{
	int n = xi_wii_argc();
	char **in = xi_wii_argv();
	int k = 0;

	args[k++] = "host64";
	for (int i = 0; i < n; ++i) {
		char name[128];
		size_t len;

		if (!strncmp(in[i], "net=", 4) || !strncmp(in[i], "run=", 4) ||
		    !strncmp(in[i], "crashkey=", 9) ||
		    !strncmp(in[i], "logkey=", 7))
			continue;
		if (!env_arg(in[i])) {
			args[k++] = in[i];
			continue;
		}
		len = (size_t)(strchr(in[i], '=') - in[i]);
		if (len < sizeof(name)) {
			memcpy(name, in[i], len);
			name[len] = 0;
			setenv(name, in[i] + len + 1, 1);
			xi_logf("env %s", in[i]);
		}
	}
	args[k] = NULL;
	return k;
}

/*
 * A crash's screen reloads by itself after FFXI_WII_CRASHRELOAD seconds:
 * 30 under the resident loader, whose stub reloads IOS. Under the Homebrew
 * Channel's stub it waits for Reset, since a jump to that stub with IOS
 * requests in flight never comes back.
 */
static void crash_reload(void)
{
	const char *cr = getenv("FFXI_WII_CRASHRELOAD");
	int secs = cr ? atoi(cr) : xi_return_stub_is_loader() ? 30 : 0;

	if (secs > 0)
		__exception_setreload(secs);
	xi_logf("crash screen: %s",
		secs > 0 ? "reloads by itself" : "waits for Reset");
}

static void run_host(int argc, char **argv)
{
	const char *e = getenv("FFXI_WII_MAIN_STACK_KB");
	size_t stack = (size_t)(e && atoi(e) > 0 ? atoi(e) : 512) * 1024;
	pthread_attr_t at;
	pthread_t t;

	g_hargc = argc;
	g_hargv = argv;
	g_host_stack = (uint32_t)stack;
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, stack);
	if (pthread_create(&t, &at, host_thread, NULL) != 0) {
		xi_logf("host thread: not made, run on the main thread");
		host_thread(NULL);
		return;
	}
	g_host_thread = t;
	/* An LWP handle is the kernel thread's address, inverted. */
	xi_wii_exit_set_game_thread((lwp_t) ~(uintptr_t)t);
	xi_logf("host thread: %u KB of stack", (unsigned int)(stack / 1024));
	pthread_join(t, NULL);
	xi_wii_exit_set_game_thread(LWP_THREAD_NULL);
}

int main(int argc, char **argv)
{
	pthread_t w;
	char **args;
	int k, r;

	/* Before anything carves from MEM2's top (loader/return_area.h). */
	xi_wii_keep_return_area();
	xi_tls_thread_init();
	wl_start();
	xi_arm_crash_capture(argc, argv);
	cpu_tune(argc, argv);
	/*
	 * WiiConnect24 stopped before the network comes up: its requests
	 * would share IOS's network with the game's for the whole run.
	 */
	net_wc24cleanup();
	xi_wii_start(argc, argv, "host64");
	devoptab_list[STD_ERR] = &g_err_tab;
	if (g_tune_text[0])
		xi_logf("%s", g_tune_text);
	args = (char **)calloc((size_t)xi_wii_argc() + 2, sizeof(*args));
	k = host_args(args);
	/* (the arguments' settings are in the environment now) */
	xi_wii_log_env();
	/*
	 * The levers' boot settings into the environment now, before this
	 * file and the watchdog read theirs: setenv may move environ under a
	 * getenv. xi_host_main's own call then does nothing.
	 */
	xi_levers_boot();
	/* Before the pager's frames come from MEM2 (run_host). */
	xi_arenas_init();
	/* A profile boot logs the characters' counters too, unless told not. */
	if (getenv("FFXI_WII_PROFILE") && *getenv("FFXI_WII_PROFILE") &&
	    !getenv("FFXI_GX_CHARS_LOG"))
		setenv("FFXI_GX_CHARS_LOG", "1", 0);
	memfast_note();
	hwcount_setup();
	hitclock_setup();
	/* Up before the game's first socket. libogc's net_init can hang. */
	r = xi_wii_net_up(60000);
	xi_logf("network: %s (%d)", r < 0 ? "not up" : "up", r);
	SYS_SetResetCallback(on_reset);
	SYS_SetPowerCallback(on_power);
	WPAD_SetPowerButtonCallback(on_remote_power);
	if (!xi_wii_exit_old())
		xi_net_stream_set_quit(on_quit);
	crash_reload();
	if (pthread_create(&w, NULL, watchdog, NULL) == 0) {
		xi_wii_set_fatal_hook(on_fatal);
		xi_logf("way out: Reset, HOME, Start, or FFXI_WII_TIMEOUT");
	}
	/* Before the pager test too: its reader reads a .dat the game's way. */
	dat_setup();
	/*
	 * FFXI_WII_PAGERTEST=1: the pager's stress test instead of the game,
	 * with this build's start. Its options are FFXI_PT_<KEY>=value.
	 */
	if (env_is("FFXI_WII_PAGERTEST", '1')) {
		int passed = 0, failed = 0;

		xi_pager_test(&passed, &failed);
		fflush(stderr);
		xi_wii_finish(failed ? 1 : 0, env_is("FFXI_WII_HOLD", '1'));
		return failed ? 1 : 0;
	}
	run_host(k, args);
	fflush(stderr);
	xi_wii_finish(g_hcode, env_is("FFXI_WII_HOLD", '1'));
	return g_hcode;
}
