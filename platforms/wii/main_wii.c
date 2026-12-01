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
 * on screen at the end until a button is pressed.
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
#include "crash_capture.h"
#include "exit_wii.h"
#include "heap_watch.h"
#include "host_wii.h"
#include "ios_trace.h"
#include "loader/return_area.h"
#include "mmu_wii.h"
#include "net_stream.h"
#include "pads_wii.h"
#include "plat.h"
#include "tls_wii.h"
#include "wii_wide.h"
#include "wl/base/base.h"
#include "wl/platform/backtrace.h"
#include "wl/platform/mem.h"
#include "wl/platform/platform.h"

static unsigned long frames_now(void)
{
	return __atomic_load_n(&xi_addons_frames, __ATOMIC_RELAXED);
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
#define BEATS 8
#define BEAT_LINE 1024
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

static void heartbeat(u64 secs)
{
	static unsigned long frames_then;
	static char line[BEAT_LINE];
	unsigned long frames = frames_now();
	struct XiMmuStats m;
	struct XiHeapRoom hr;
	char ios[128];

	xi_mmu_stats(&m);
	xi_ios_in_flight(ios, sizeof(ios));
	xi_heap_room(&hr);
	snprintf(
		line, sizeof(line),
		"[beat] %us: %lu frames (+%lu); mmu %u/%u used, %u slow, %u read, %u written; heap's arenas %u/%u KB unclaimed, %u KB in %u large blocks, %u failed; %s",
		(unsigned int)secs, frames, frames - frames_then,
		(unsigned int)m.frames_used, (unsigned int)m.frames,
		(unsigned int)m.slow, (unsigned int)m.read,
		(unsigned int)m.written, (unsigned int)(hr.unclaimed1 >> 10),
		(unsigned int)(hr.unclaimed2 >> 10),
		(unsigned int)(hr.big_bytes >> 10), (unsigned int)hr.big_live,
		(unsigned int)hr.failed, ios);
	if (frames == frames_then && g_host_thread)
		stalled_at(line, sizeof(line));
	frames_then = frames;
	if (xi_wii_screen()) {
		printf("%s\n", line);
		fflush(stdout);
	}
	SYS_Report("%s\n", line);
	xi_net_stream_line(line);
	beat_queue(line);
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

static int env_is(const char *name, char c)
{
	const char *e = getenv(name);

	return e && *e == c;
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
	while (!why) {
		unsigned long fr = frames_now();
		u64 now;

		usleep(50000);
		now = gettime();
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
	/*
	 * WiiConnect24 stopped before the network comes up: its requests
	 * would share IOS's network with the game's for the whole run.
	 */
	net_wc24cleanup();
	xi_wii_start(argc, argv, "host64");
	devoptab_list[STD_ERR] = &g_err_tab;
	args = (char **)calloc((size_t)xi_wii_argc() + 2, sizeof(*args));
	k = host_args(args);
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
	run_host(k, args);
	fflush(stderr);
	xi_wii_finish(g_hcode, env_is("FFXI_WII_HOLD", '1'));
	return g_hcode;
}
