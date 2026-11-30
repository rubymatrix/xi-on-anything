/*
 * Entry point of the Nintendo Switch build (docs/platforms/switch.md).
 *
 * libnx's main brings up the system services the game needs (sockets, the
 * screen size) and adds the arguments in
 * sdmc:/switch/xi-on-anything/run.args. It finds the game folder that
 * tools/build_switch.py setup copied beside them and logs to host64.log
 * there. Then it starts the portable host (host64.c, with main renamed to
 * xi_host_main), as ios_main.c and android_main.c do.
 *
 * Switch-only options, removed before host64 sees the command line:
 *   --switch-layout nintendo|xbox   face buttons (sdl_nx.c): A confirms
 *                                   (the default), or B by position
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>

#include "../../host/frame.h"
#include "nx_bridge.h"

int xi_host_main(int argc, char **argv);
extern int xi_host_game_started; /* host64.c */

#define APP_DIR "sdmc:/switch/xi-on-anything"
#define MAX_ARGS 64

/*
 * --- back to the sign-in screen ---
 *
 * The game exits by itself after a lost connection or a logout. On a PC the
 * launcher is still there, but here the app would close. When started from
 * its HOME menu icon (a forwarder: an installed application whose hbloader
 * loads this .nro), the app restarts instead (appletRestartProgram). The
 * forwarder opens the sign-in screen again, and Remember password signs in
 * with one press.
 *
 * It must be a new process, not this .nro reloaded by hbloader
 * (envSetNextLoad). The game's threads (thread pool, render thread) outlive
 * the game, and only the process exit stops them.
 *
 * No restart when started with R held over a game (it would start that game
 * again), when the player closed the app (HOME), or when the sign-in screen
 * was left without a game (B). FFXI_SWITCH_RELOGIN=0 (run.args) turns it
 * off. Runs when main returns and when the game calls exit().
 */
#define TITLE \
	"XI on Anything" /* the .nro's name (tools/build_switch.py), which a forwarder made of it has */

/* whether this process is the forwarder: the running application's name is this .nro's */
static int is_forwarder(void)
{
	u64 id = 0;
	if (appletGetAppletType() != AppletType_Application ||
	    R_FAILED(svcGetInfo(&id, InfoType_ProgramId, CUR_PROCESS_HANDLE,
				0)) ||
	    R_FAILED(nsInitialize()))
		return 0;
	int yes = 0;
	u64 size = 0;
	NsApplicationControlData *d =
		(NsApplicationControlData *)malloc(sizeof *d);
	if (d && R_SUCCEEDED(nsGetApplicationControlData(
			 NsApplicationControlSource_Storage, id, d, sizeof *d,
			 &size)))
		for (int i = 0; i < 16 && !yes; ++i)
			yes = !strcmp(d->nacp.lang[i].name, TITLE);
	free(d);
	nsExit();
	return yes;
}

static void back_to_signin(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	const char *off = getenv("FFXI_SWITCH_RELOGIN");
	if (!xi_host_game_started || nx_exit_requested() ||
	    (off && !strcmp(off, "0")))
		return;
	if (!is_forwarder()) {
		fprintf(stderr,
			"[switch] the game ended (started over a game, not from its HOME menu icon: it closes)\n");
		return;
	}
	Result rc = appletRestartProgram(NULL, 0);
	if (R_SUCCEEDED(rc))
		fprintf(stderr,
			"[switch] the game ended: restarting, back to the sign-in screen\n");
	else
		fprintf(stderr,
			"[switch] the game ended; could not restart: 0x%x\n",
			rc);
	fflush(stderr);
}

/*
 * Socket buffers. The game keeps a few TCP connections (lobby, map, sign-in)
 * and one UDP socket. libnx's defaults suit a couple of small transfers.
 */
static const SocketInitConfig SOCKETS = {
	.tcp_tx_buf_size = 0x8000,
	.tcp_rx_buf_size = 0x10000,
	.tcp_tx_buf_max_size = 0x40000,
	.tcp_rx_buf_max_size = 0x40000,
	.udp_tx_buf_size = 0x2400,
	.udp_rx_buf_size = 0xA500,
	.sb_efficiency = 8,
	.num_bsd_sessions = 8,
	.bsd_service_type = BsdServiceType_Auto,
};

/*
 * --- the CPU clock ---
 *
 * The game's own thread limits the frame rate: 26 ms a frame at the
 * 1020 MHz games run at (docs/switch.md). Two ways past it, both undone when
 * the app ends:
 *
 * - Load boost. A watcher thread sees a zone change (no frame for 300 ms,
 *   since the load is one long frame) and turns on appletSetCpuBoostMode
 *   FastLoad (CPU at 1785 MHz, GPU at its lowest). It turns off after 5
 *   frames so the low GPU clock does not last into play.
 *   FFXI_SWITCH_LOADBOOST=0 disables it.
 * - FFXI_SWITCH_CPU=<MHz> (run.args, e.g. 1785) holds the CPU at that clock
 *   through clkrst, as sys-clk does (Atmosphère's homebrew loader has the
 *   permission). It is set again every few seconds, since dock and sleep
 *   modes reset it. More frames, less battery, a warmer console.
 */
static int g_clk_mhz;
static ClkrstSession g_clk;
static int g_clk_open;
static u32 g_clk_was;

static void clock_start(void)
{
	const char *e = getenv("FFXI_SWITCH_CPU");
	g_clk_mhz = e ? atoi(e) : 0;
	if (g_clk_mhz <= 0)
		return;
	Result rc = clkrstInitialize();
	if (R_SUCCEEDED(rc))
		rc = clkrstOpenSession(&g_clk, PcvModuleId_CpuBus, 3);
	if (R_FAILED(rc)) {
		fprintf(stderr,
			"[switch] FFXI_SWITCH_CPU: no clock control (clkrst 0x%x); the CPU stays at the system's\n",
			rc);
		g_clk_mhz = 0;
		return;
	}
	g_clk_open = 1;
	clkrstGetClockRate(&g_clk, &g_clk_was);
	rc = clkrstSetClockRate(&g_clk, (u32)g_clk_mhz * 1000000u);
	u32 now = 0;
	clkrstGetClockRate(&g_clk, &now);
	fprintf(stderr, "[switch] CPU clock: %u MHz, was %u MHz (set: 0x%x)\n",
		now / 1000000u, g_clk_was / 1000000u, rc);
}

/*
 * FFXI_SWITCH_GPU=<MHz> (run.args, e.g. 614) holds the GPU at that clock in
 * handheld mode, as FFXI_SWITCH_CPU does for the CPU. Docked, the system's
 * 768 MHz is left alone, and the clock is set again when undocked. In a busy
 * town at 307 MHz the GPU is ~72% busy at 25 fps and ~88% at 30, leaving no
 * room for work moved onto it. Skipped while the loading boost runs, which
 * sets the GPU to its lowest on purpose.
 */
static int g_gclk_mhz;
static ClkrstSession g_gclk;
static int g_gclk_open;
static u32 g_gclk_was;

static int handheld(void)
{
	return appletGetOperationMode() == AppletOperationMode_Handheld;
}

static void gpu_clock_start(void)
{
	const char *e = getenv("FFXI_SWITCH_GPU");
	g_gclk_mhz = e ? atoi(e) : 0;
	if (g_gclk_mhz <= 0)
		return;
	Result rc = clkrstInitialize();
	if (R_SUCCEEDED(rc)) {
		rc = clkrstOpenSession(&g_gclk, PcvModuleId_GPU, 3);
		if (R_FAILED(rc))
			clkrstExit();
	}
	if (R_FAILED(rc)) {
		fprintf(stderr,
			"[switch] FFXI_SWITCH_GPU: no clock control (clkrst 0x%x); the GPU stays at the system's\n",
			rc);
		g_gclk_mhz = 0;
		return;
	}
	g_gclk_open = 1;
	clkrstGetClockRate(&g_gclk, &g_gclk_was);
	rc = handheld() ?
		     clkrstSetClockRate(&g_gclk, (u32)g_gclk_mhz * 1000000u) :
		     0;
	u32 now = 0;
	clkrstGetClockRate(&g_gclk, &now);
	fprintf(stderr,
		"[switch] GPU clock: %u MHz, was %u MHz (%s, set: 0x%x)\n",
		now / 1000000u, g_gclk_was / 1000000u,
		handheld() ? "handheld" : "docked: left to the system", rc);
}

/*
 * The loading boost's watcher. It logs nothing, because stdio from another
 * thread breaks the main thread's. The game's thread logs its changes
 * (switch_clock_frame).
 */
static Thread g_watch;
static volatile int g_watch_run, g_boost_on;
static volatile uint64_t g_last_present_ns;
static volatile uint32_t g_presents, g_boost_turns, g_boost_failed;

static void boost_watch(void *arg)
{
	(void)arg;
	uint32_t at = 0;
	while (g_watch_run) {
		svcSleepThread(50000000ll);
		uint64_t last = g_last_present_ns,
			 now = armTicksToNs(armGetSystemTick());
		if (!last)
			continue; /* the game not drawing yet: the sign-in screen's own frames aren't counted */
		if (!g_boost_on && now - last > 300000000ull) {
			if (R_FAILED(appletSetCpuBoostMode(
				    ApmCpuBoostMode_FastLoad))) {
				g_boost_failed = 1;
				return;
			}
			g_boost_on = 1, at = g_presents, g_boost_turns++;
		} else if (g_boost_on && g_presents - at >= 5) {
			appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
			g_boost_on = 0, g_boost_turns++;
		}
	}
}

static void boost_start(void)
{
	const char *e = getenv("FFXI_SWITCH_LOADBOOST");
	if ((e && *e == '0') ||
	    g_clk_mhz >= 1785) /* a CPU held at 1785 has nothing to gain */
		return;
	g_watch_run = 1;
	if (R_FAILED(threadCreate(&g_watch, boost_watch, NULL, NULL, 0x4000,
				  0x2C, -2)) ||
	    R_FAILED(threadStart(&g_watch)))
		g_watch_run = 0;
}

static void clock_end(void)
{
	if (g_watch_run) {
		g_watch_run = 0;
		threadWaitForExit(&g_watch);
		threadClose(&g_watch);
	}
	if (g_boost_on)
		appletSetCpuBoostMode(ApmCpuBoostMode_Normal), g_boost_on = 0;
	if (g_clk_open) {
		if (g_clk_was)
			clkrstSetClockRate(&g_clk, g_clk_was);
		clkrstCloseSession(&g_clk);
		clkrstExit();
		g_clk_open = 0;
	}
	if (g_gclk_open) {
		if (g_gclk_was && handheld())
			clkrstSetClockRate(&g_gclk, g_gclk_was);
		clkrstCloseSession(&g_gclk);
		clkrstExit();
		g_gclk_open = 0;
	}
}

/*
 * FFXI_PROFILE: logs the CPU, GPU and memory clocks every 10 s, as set by
 * the system, sys-clk or Horizon OC. A GPU held low shows as Present's wait
 * in the profile.
 */
/*
 * FFXI_PROFILE: how idle each application core (0-2) is, i.e. what a thread
 * moved off the game's core would find. The kernel reports a core's idle
 * time only to a thread on that core. So one lowest-priority thread per core
 * reads it each second. A core with no idle time never runs its thread, so
 * the reading goes stale and shows as busy. The game thread does the logging
 * (clock_report), because stdio from another thread breaks the main one's.
 */
static volatile uint32_t g_idle_pm[3]; /* idle in the last second, per mille */
static volatile uint64_t g_idle_at[3]; /* when read, ns */
static Thread g_idle_t[3];
/*
 * ... and the GPU's load: busy per mille from the GPU's own counter (what
 * sys-clk shows). Core 2's reader reads it ten times a second and averages
 * it between reports. It shows whether the GPU has room for more work.
 */
static u32 g_gpu_fd;
static int g_gpu_ok;
static volatile uint32_t g_gpu_sum, g_gpu_n;
#define NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD 0x80044715u
static void gpu_sample(void)
{
	u32 load = 0;
	if (g_gpu_ok &&
	    R_SUCCEEDED(
		    nvIoctl(g_gpu_fd, NVGPU_GPU_IOCTL_PMU_GET_GPU_LOAD, &load)))
		__atomic_add_fetch(&g_gpu_sum, load, __ATOMIC_RELAXED),
			__atomic_add_fetch(&g_gpu_n, 1, __ATOMIC_RELEASE);
}

static void idle_main(void *arg)
{
	int core = (int)(intptr_t)arg;
	u64 last = 0, t0 = armGetSystemTick();
	if (R_FAILED(svcGetInfo(&last, InfoType_IdleTickCount, INVALID_HANDLE,
				(u64)-1))) {
		g_idle_pm[core] = 0xFFFFFFFFu;
		return;
	}
	for (;;) {
		if (core == 2)
			for (int i = 0; i < 10; ++i)
				svcSleepThread(100000000ll), gpu_sample();
		else
			svcSleepThread(1000000000ll);
		u64 idle = 0, t = armGetSystemTick();
		if (R_FAILED(svcGetInfo(&idle, InfoType_IdleTickCount,
					INVALID_HANDLE, (u64)-1)))
			return;
		g_idle_pm[core] =
			t > t0 ? (uint32_t)((idle - last) * 1000u / (t - t0)) :
				 0;
		g_idle_at[core] = armTicksToNs(t);
		last = idle, t0 = t;
	}
}

static void idle_start(void)
{
	if (R_SUCCEEDED(nvInitialize()) &&
	    R_SUCCEEDED(nvOpen(&g_gpu_fd, "/dev/nvhost-ctrl-gpu")))
		g_gpu_ok = 1;
	else
		fprintf(stderr, "[switch] GPU load: not readable\n");
	/* 0x3B: an application's lowest priority (0x3F is refused) */
	for (int c = 0; c < 3; ++c) {
		Result rc = threadCreate(&g_idle_t[c], idle_main,
					 (void *)(intptr_t)c, NULL, 0x2000,
					 0x3B, c);
		if (R_SUCCEEDED(rc))
			rc = threadStart(&g_idle_t[c]);
		if (R_FAILED(rc)) {
			g_idle_pm[c] = 0xFFFFFFFFu;
			fprintf(stderr,
				"[switch] cores: no idle reader on core %d (0x%x)\n",
				c, rc);
		}
	}
}

/*
 * Threads from pthread_create (Mesa's glthread and shader queue). libnx puts
 * them on the process's default core at its own priority. idle_report logs
 * their core and priority, since stdio from another thread breaks the main
 * one's. FFXI_SWITCH_PTHREAD_CORE=<0-2> moves them to that core at the
 * game's priority (linked with --wrap=__syscall_thread_create,
 * tools/build_switch.py). libnx's struct __pthread_t begins with its Thread,
 * whose first member is the handle.
 */
struct __pthread_t;
int __real___syscall_thread_create(struct __pthread_t **thread,
				   void *(*func)(void *), void *arg,
				   void *stack, size_t sz);
static struct {
	uint32_t n;
	int32_t core[16], prio[16], func_rva[16], moved[16];
} g_pt;
static uint32_t g_pt_said;
int __wrap___syscall_thread_create(struct __pthread_t **thread,
				   void *(*func)(void *), void *arg,
				   void *stack, size_t sz)
{
	int r = __real___syscall_thread_create(thread, func, arg, stack, sz);
	if (r || !thread || !*thread)
		return r;
	Handle h = *(const Handle *)*thread;
	s32 core = -1, prio = -1;
	u64 mask = 0;
	svcGetThreadCoreMask(&core, &mask, h);
	svcGetThreadPriority(&prio, h);
	/*
	 * glthread's worker is the thread the render thread makes (the only
	 * one on core 1). FFXI_SAMPLE_THREAD=glthread samples it.
	 */
	if (svcGetCurrentProcessorNumber() == 1) {
		extern void sampler_thread_handle(const char *role,
						  unsigned handle);
		sampler_thread_handle("glthread", (unsigned)h);
	}
	static int want = -2;
	if (want == -2) {
		const char *e = getenv("FFXI_SWITCH_PTHREAD_CORE");
		want = e && *e >= '0' && *e <= '2' ? *e - '0' : -1;
	}
	int moved = 0;
	if (want >= 0) {
		/*
		 * Keep their own priority, below the game's. At the game's
		 * priority on core 2, glthread took the d3d8 worker's time
		 * there (0x2d) and a busy town dropped from ~53 to ~37 fps.
		 * FFXI_SWITCH_PTHREAD_PRIO=main gives them the game's priority.
		 */
		moved = R_SUCCEEDED(
			svcSetThreadCoreMask(h, want, 1ull << want));
		const char *pe = getenv("FFXI_SWITCH_PTHREAD_PRIO");
		if (pe && !strcmp(pe, "main")) {
			s32 main_prio = 0x2c;
			svcGetThreadPriority(&main_prio, CUR_THREAD_HANDLE);
			svcSetThreadPriority(h, (u32)main_prio);
		}
	}
	uint32_t i = __atomic_fetch_add(&g_pt.n, 1, __ATOMIC_RELAXED);
	if (i < 16) {
		extern void _start(void);
		g_pt.core[i] = core, g_pt.prio[i] = prio,
		g_pt.moved[i] = moved ? want : -1;
		g_pt.func_rva[i] =
			(int32_t)((uintptr_t)func - (uintptr_t)&_start);
	}
	return r;
}

static void idle_report(void)
{
	{
		uint32_t n = __atomic_load_n(&g_pt.n, __ATOMIC_RELAXED);
		for (; g_pt_said < n && g_pt_said < 16; ++g_pt_said)
			fprintf(stderr,
				"[switch] pthread %u (function at 0x%x in the .nro): made on core %d at priority 0x%x%s%s\n",
				g_pt_said, (unsigned)g_pt.func_rva[g_pt_said],
				(int)g_pt.core[g_pt_said],
				(unsigned)g_pt.prio[g_pt_said],
				g_pt.moved[g_pt_said] >= 0 ?
					", moved to core " :
					"",
				g_pt.moved[g_pt_said] >= 0 ?
					(g_pt.moved[g_pt_said] == 0 ? "0" :
					 g_pt.moved[g_pt_said] == 1 ? "1" :
								      "2") :
					"");
	}
	uint64_t now = armTicksToNs(armGetSystemTick());
	char s[3][24];
	for (int c = 0; c < 3; ++c) {
		if (g_idle_pm[c] == 0xFFFFFFFFu)
			snprintf(s[c], sizeof s[c], "not readable");
		else if (!g_idle_at[c] || now - g_idle_at[c] > 3000000000ull)
			snprintf(s[c], sizeof s[c], "busy (no idle)");
		else
			snprintf(s[c], sizeof s[c], "%u.%u%% idle",
				 g_idle_pm[c] / 10u, g_idle_pm[c] % 10u);
	}
	fprintf(stderr, "[switch] cores (last second): 0 %s, 1 %s, 2 %s\n",
		s[0], s[1], s[2]);
	/* the threads' jobs when they change (here: stdio from the main thread alone) */
	extern uint32_t plat_thread_list(char *out, size_t n);
	static uint32_t said_threads;
	static char tl[2048];
	uint32_t nt = plat_thread_list(tl, sizeof tl);
	if (nt != said_threads)
		said_threads = nt,
		fprintf(stderr,
			"[switch] threads (job's offset in the .nro, core, priority): %s\n",
			tl);
	uint32_t n = __atomic_exchange_n(&g_gpu_n, 0, __ATOMIC_ACQUIRE);
	uint32_t sum = __atomic_exchange_n(&g_gpu_sum, 0, __ATOMIC_RELAXED);
	if (n)
		fprintf(stderr,
			"[switch] GPU load: %u.%u%% busy (%u readings)\n",
			sum / n / 10u, sum / n % 10u, n);
}

static void clock_report(uint64_t now)
{
	static int state; /* 0 not tried, 1 open, -1 not available */
	static ClkrstSession s[3];
	static uint64_t at;
	if (state < 0 || (state && now - at < 10000000000ull))
		return;
	at = now;
	if (!state) {
		const char *e = getenv("FFXI_PROFILE");
		static const PcvModuleId ids[3] = { PcvModuleId_CpuBus,
						    PcvModuleId_GPU,
						    PcvModuleId_EMC };
		state = -1;
		if (!(e && *e && *e != '0') || R_FAILED(clkrstInitialize()))
			return;
		for (int i = 0; i < 3; ++i)
			if (R_FAILED(clkrstOpenSession(&s[i], ids[i], 3))) {
				while (i--)
					clkrstCloseSession(&s[i]);
				clkrstExit();
				fprintf(stderr,
					"[switch] clocks: not readable\n");
				return;
			}
		state = 1;
		idle_start();
	} else
		idle_report();
	u32 hz[3] = { 0 };
	for (int i = 0; i < 3; ++i)
		clkrstGetClockRate(&s[i], &hz[i]);
	fprintf(stderr,
		"[switch] clocks: CPU %u MHz, GPU %u MHz, memory %u MHz (%s)\n",
		hz[0] / 1000000u, hz[1] / 1000000u, hz[2] / 1000000u,
		appletGetOperationMode() == AppletOperationMode_Console ?
			"docked" :
			"handheld");
}

/* each frame, from host64.c's present hook (the game's thread) */
void switch_clock_frame(void)
{
	static uint64_t checked;
	static uint32_t said_turns;
	static int said_failed;
	uint64_t now = armTicksToNs(armGetSystemTick());
	g_last_present_ns = now;
	g_presents++;
	clock_report(now);
	if (g_boost_turns != said_turns) {
		said_turns = g_boost_turns;
		fprintf(stderr, "[switch] loading boost %s (%u turns)\n",
			g_boost_on ? "on" : "off", said_turns);
	}
	if (g_boost_failed && !said_failed)
		said_failed = 1,
		fprintf(stderr, "[switch] loading boost unavailable\n");
	if (g_clk_open && now - checked > 3000000000ull) {
		/* the system's performance modes (dock, sleep) put their clock back */
		checked = now;
		u32 hz = 0;
		static int undone, said_undone;
		if (R_SUCCEEDED(clkrstGetClockRate(&g_clk, &hz)) &&
		    hz / 1000000u != (u32)g_clk_mhz) {
			clkrstSetClockRate(&g_clk, (u32)g_clk_mhz * 1000000u);
			/*
			 * Reset at every check: another tool holds the clocks.
			 * sys-clk re-applies its profile within a moment, so
			 * ours never lasts. Say so once.
			 */
			if (++undone >= 3 && !said_undone) {
				said_undone = 1;
				fprintf(stderr,
					"[switch] FFXI_SWITCH_CPU: the CPU keeps going back to %u MHz: another tool sets the clocks "
					"(sys-clk?); set %d MHz there instead\n",
					hz / 1000000u, g_clk_mhz);
			}
		} else
			undone = 0;
	}
	static uint64_t gchecked;
	if (g_gclk_open && now - gchecked > 3000000000ull) {
		gchecked = now;
		u32 hz = 0;
		static int gundone, said_gundone;
		if (handheld() && !g_boost_on &&
		    R_SUCCEEDED(clkrstGetClockRate(&g_gclk, &hz)) &&
		    hz / 1000000u != (u32)g_gclk_mhz) {
			clkrstSetClockRate(&g_gclk, (u32)g_gclk_mhz * 1000000u);
			if (++gundone >= 3 && !said_gundone) {
				said_gundone = 1;
				fprintf(stderr,
					"[switch] FFXI_SWITCH_GPU: the GPU keeps going back to %u MHz: another tool sets the clocks "
					"(sys-clk?); set %d MHz there instead\n",
					hz / 1000000u, g_gclk_mhz);
			}
		} else
			gundone = 0;
	}
}

/* run.args: one literal argument per line (no shell expansion), as on Android and iOS. */
static int read_args(const char *path, char **out, int room)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return 0;
	int n = 0;
	char line[2048];
	while (n < room && fgets(line, sizeof line, f)) {
		size_t len = strcspn(line, "\r\n");
		line[len] = 0;
		if ((!strncmp(line, "FFXI_", 5) || !strncmp(line, "mesa_", 5) ||
		     !strncmp(line, "MESA_", 5) ||
		     !strncmp(line, "NOUVEAU_", 8)) &&
		    strchr(line, '=')) {
			/*
			 * FFXI_NAME=value sets an environment variable, since
			 * there is no shell to set one. Mesa's too
			 * (mesa_glthread=false runs its driver work on the
			 * render thread, not a thread of its own).
			 */
			char *eq = strchr(line, '=');
			*eq = 0;
			setenv(line, eq + 1, 1);
			fprintf(stderr, "[switch] set %s=%s\n", line, eq + 1);
		} else if (len)
			out[n++] = strdup(line);
	}
	fclose(f);
	return n;
}

static int has_arg(int argc, char **argv, const char *name)
{
	for (int i = 1; i < argc; ++i)
		if (!strcmp(argv[i], name))
			return 1;
	return 0;
}

static int is_dir(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* the screen: 1920x1080 on a TV, 1280x720 in the hand */
static void view_size(void)
{
	int docked = appletGetOperationMode() == AppletOperationMode_Console;
	nx_set_view_size(docked ? 1920 : 1280, docked ? 1080 : 720);
}

/*
 * Docking and undocking while the game runs. Applet messages reach this hook
 * on the thread that runs appletMainLoop. sdl_nx.c's input polling calls it
 * through appletMainLoop's hook list.
 */
static AppletHookCookie g_hook;
static void applet_hook(AppletHookType type, void *param)
{
	(void)param;
	if (type == AppletHookType_OnOperationMode)
		view_size();
}

int main(int argc, char **argv)
{
	mkdir("sdmc:/switch", 0777);
	mkdir(APP_DIR, 0777);
	chdir(APP_DIR);
	/*
	 * Empty the log, then open both streams to append. With stderr at its
	 * own offset ("w"), its lines and stdout's (OutputDebugString)
	 * overwrite each other. Keep the previous run's log, so a crash's log
	 * survives the next start.
	 */
	remove(APP_DIR "/host64.prev.log");
	rename(APP_DIR "/host64.log", APP_DIR "/host64.prev.log");
	FILE *empty = fopen(APP_DIR "/host64.log", "w");
	if (empty)
		fclose(empty);
	if (freopen(APP_DIR "/host64.log", "a", stderr))
		setvbuf(stderr, NULL, _IOLBF, 0);
	if (freopen(APP_DIR "/host64.log", "a", stdout))
		setvbuf(stdout, NULL, _IOLBF, 0);

	Result rc = socketInitialize(&SOCKETS);
	if (R_FAILED(rc))
		fprintf(stderr,
			"[switch] socketInitialize failed: 0x%x (no network)\n",
			rc);
	appletHook(&g_hook, applet_hook, NULL);
	view_size();
	/* the Home button suspends the game rather than ending it; the console's sleep ends the connections */
	appletSetFocusHandlingMode(
		AppletFocusHandlingMode_SuspendHomeSleepNotify);

	static char *args[MAX_ARGS];
	int n = 0;
	args[n++] = argc > 0 && argv[0] ? argv[0] :
					  (char *)APP_DIR "/xi-on-anything.nro";
	for (int i = 1; i < argc && n < MAX_ARGS; ++i)
		args[n++] = argv[i];
	n += read_args(APP_DIR "/run.args", args + n, MAX_ARGS - 12 - n);

	/* the Switch's own options, out of the command line */
	for (int i = 1; i < n;) {
		if (!strcmp(args[i], "--switch-layout") && i + 1 < n) {
			nx_set_layout(!strcmp(args[i + 1], "xbox"));
			memmove(args + i, args + i + 2,
				(size_t)(n - i - 2) * sizeof *args);
			n -= 2;
			continue;
		}
		/*
		 * --switch-env NAME=VALUE sets an environment variable
		 * (FFXI_FRAMELOG=1 logs the frame rate in host64.log each
		 * second). A line FFXI_NAME=value alone does the same
		 * (read_args). A --switch-env whose FFXI_ line read_args took
		 * is dropped, since host64 stops at an unknown option.
		 */
		if (!strcmp(args[i], "--switch-env")) {
			int has = i + 1 < n && strchr(args[i + 1], '=') &&
				  args[i + 1][0] != '-';
			if (has) {
				putenv(args[i + 1]);
				fprintf(stderr, "[switch] set %s\n",
					args[i + 1]);
			}
			memmove(args + i, args + i + 1 + has,
				(size_t)(n - i - 1 - has) * sizeof *args);
			n -= 1 + has;
			continue;
		}
		++i;
	}

	/*
	 * Default frame rate, unless run.args sets one. Uncapped when this
	 * build has frame delta sites (tools/frame_sites.py), so the world
	 * keeps wall-clock speed at whatever rate the console draws (60 at
	 * most). Otherwise 30, which the console holds. Without the sites the
	 * game counts time in frames, so at 60 the world runs slow whenever
	 * frames drop (docs/switch.md, Performance).
	 */
	if (!has_arg(n, args, "--fps-divisor") &&
	    !has_arg(n, args, "--fps-limit")) {
		args[n++] = "--fps-divisor";
		args[n++] = frame_supported() ? "0" : "2";
		fprintf(stderr,
			"[switch] frame rate: %s (run.args has no --fps-divisor)\n",
			frame_supported() ?
				"uncapped, this build has frame delta sites" :
				"30 fps, this build has no frame delta sites");
	}

	static char game[] = APP_DIR "/SquareEnix/FINAL FANTASY XI";
	if (!has_arg(n, args, "--game") && is_dir(game)) {
		args[n++] = "--game";
		args[n++] = game;
	}
	if (!has_arg(n, args, "--game"))
		fprintf(stderr,
			"[switch] no game folder: copy it with tools/build_switch.py setup --game (to %s)\n",
			game);
	static char reg[] = APP_DIR "/ffxi.reg",
		    overlay[] = APP_DIR "/settings.reg",
		    data[] = APP_DIR "/data";
	struct stat st;
	if (!has_arg(n, args, "--reg") && stat(reg, &st) == 0) {
		args[n++] = "--reg";
		args[n++] = reg;
		/*
		 * The Switch's defaults (platforms/switch/switch.reg: screen
		 * size, windowed) override the desktop's, but not what the
		 * player saves (the overlay).
		 */
		static char sw_reg[] = APP_DIR "/switch.reg";
		if (stat(sw_reg, &st) == 0) {
			args[n++] = "--reg";
			args[n++] = sw_reg;
		}
	}
	if (!has_arg(n, args, "--reg-overlay")) {
		args[n++] = "--reg-overlay";
		args[n++] = overlay;
	}
	if (!has_arg(n, args, "--data-dir")) {
		mkdir(data, 0777);
		args[n++] = "--data-dir";
		args[n++] = data;
	}
	/*
	 * Mesa's disk shader cache (only in a Mesa that has one: see
	 * XI_SWITCH_MESA in docs/switch.md) goes in the game's own folder,
	 * not sdmc:/.mesa, which other homebrew uses. A program compiled once
	 * is read back at the next start.
	 *
	 * No Discord to talk to. Scene effects and the frame-rate gauge are
	 * off by default, as on iOS (Config > Modern still turns them on).
	 */
	static char cache[] = APP_DIR "/shader-cache";
	mkdir(cache, 0777);
	setenv("MESA_SHADER_CACHE_DIR", cache, 0);
	setenv("FFXI_DISCORD", "0", 0);
	setenv("FFXI_FX", "0", 0);
	setenv("FFXI_FPS", "0", 0);
	/*
	 * The game's thread limits a busy town. So its D3D calls run on a
	 * worker thread (core 2), and its characters are skinned and drawn on
	 * the GPU where the build has their addresses
	 * (docs/platforms/switch.md, Performance). FFXI_D3D_WORKER=0 and
	 * FFXI_SCENE_CHARS=0 in run.args turn them off.
	 */
	setenv("FFXI_D3D_WORKER", "1", 0);
	setenv("FFXI_SCENE_CHARS", "1", 0);
	args[n] = NULL;
	fprintf(stderr, "[switch] host64 with %d arguments:", n - 1);
	for (int i = 1; i < n; ++i)
		fprintf(stderr, " %s",
			i > 1 && (!strcmp(args[i - 1], "--pass") ||
				  !strcmp(args[i - 1], "--otp")) ?
				"(hidden)" :
				args[i]);
	fprintf(stderr, "\n");
	clock_start();
	gpu_clock_start();
	boost_start();
	atexit(clock_end); /* the game may end with exit() too */
	atexit(back_to_signin);
	int ret = xi_host_main(n, args);
	clock_end();
	fprintf(stderr, "[switch] host exit %d\n", ret);
	back_to_signin();
	appletUnhook(&g_hook);
	socketExit();
	fflush(NULL);
	return ret;
}
