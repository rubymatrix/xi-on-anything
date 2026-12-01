/*
 * The launcher: sd:/apps/xi-on-anything/boot.dol, which the Homebrew Channel
 * starts. Its menus set the server, the account, the widescreen choice and
 * the game folder (settings.ini), and check for and apply HorizonXI's
 * updates. Play starts the game's own DOL, xi-on-anything.dol beside it,
 * with the settings as arguments. The game is a separate program, so none
 * of this takes its memory.
 *
 * The game starts the way the resident loader and the Homebrew Channel
 * start a program. Its DOL is read into MEM2. Its command line goes to
 * 0x817E0000 and into the DOL's argument block. The launcher closes what it
 * holds open in IOS, turns interrupts off, and copies go.S to 0x817F0000,
 * which puts the sections in place, clears the bss and jumps to the entry.
 *
 * IOS is not reloaded. The Homebrew Channel starts us on IOS 58 with AHB
 * access (meta.xml's <ahb_access/>), and a reload would take that away. The
 * game must find the console as the Homebrew Channel left it. The reload
 * stub at 0x80001800 is left alone, so the game's exit goes where ours would.
 *
 * Arguments come from meta.xml or a network boot. net=<pc-ip>:<port> and
 * run=<name> stream the log. NAME=value sets a variable. All but the
 * launcher's own go on to the game, before the settings' arguments, and the
 * stream carries on with the game's log.
 *
 * FFXI_WII_UPDATE=check|apply runs the updater with no menu, then goes back
 * to the loader (with FFXI_WII_UPDATE_FROM, _ONLY, _PEERS and --game).
 * FFXI_WII_LAUNCHER=0 starts the game at once with settings.ini's settings.
 * FFXI_WII_GAME_DOL starts another DOL, for tests.
 */
#include <ctype.h>
#include <dirent.h>
#include <fat.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <gccore.h>
#include <network.h>
#include <ogc/lwp_watchdog.h>
#include <wiiuse/wpad.h>

#include "launcher_app.h"
#include "loader/return_area.h"
#include "net_stream.h"
#include "update/xiupdate.h"

/* loader/go.S */
extern const uint8_t xi_go[], xi_go_end[];

/* Set from callbacks on other threads. */
static int g_power, g_quit;

#define ARGS_MAX 64
static int g_argc;
static char *g_argv[ARGS_MAX];
static FILE *g_log;
/* The text console shows, which it does not while GX has the TV. */
static int g_console = 1;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- The log, and what net_stream.c asks of its program ---- */

const char *xi_wii_arg(const char *key)
{
	size_t k = strlen(key);

	for (int i = 0; i < g_argc; ++i)
		if (!strncmp(g_argv[i], key, k) && g_argv[i][k] == '=')
			return g_argv[i] + k + 1;
	return NULL;
}

void xi_wii_card_note(const char *line)
{
	if (g_log) {
		fprintf(g_log, "%s\n", line);
		fflush(g_log);
	}
}

void xl_logf(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	pthread_mutex_lock(&g_log_lock);
	SYS_Report("%s\n", line);
	if (g_log) {
		fprintf(g_log, "%s\n", line);
		fflush(g_log);
	}
	if (g_console)
		printf("%s\n", line);
	pthread_mutex_unlock(&g_log_lock);
	xi_net_stream_line(line);
}

int xl_net_up(void)
{
	static int r = 1;

	if (r > 0) {
		r = xi_wii_net_up(60000);
		xl_logf("[launcher] network: %s (%d)", r < 0 ? "not up" : "up",
			r);
	}
	return r;
}

static int power_asked(void)
{
	return __atomic_load_n(&g_power, __ATOMIC_RELAXED);
}

int xl_stop_asked(void)
{
	return power_asked() || __atomic_load_n(&g_quit, __ATOMIC_RELAXED);
}

static void on_power(void)
{
	__atomic_store_n(&g_power, 1, __ATOMIC_RELAXED);
}

static void on_remote_power(s32 chan)
{
	(void)chan;
	__atomic_store_n(&g_power, 1, __ATOMIC_RELAXED);
}

static void on_quit(void)
{
	__atomic_store_n(&g_quit, 1, __ATOMIC_RELAXED);
}

/* ---- Starting and leaving ---- */

static void video_start(void)
{
	VIDEO_Init();
	GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);
	void *xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(mode));

	console_init(xfb, 20, 20, mode->fbWidth, mode->xfbHeight,
		     mode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(mode);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (mode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();
}

/* NAME=value with an upper-case name: a variable to set. */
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

static void card_off(void)
{
	if (g_log) {
		fclose(g_log);
		g_log = NULL;
	}
	fatUnmount("sd");
	fatUnmount("usb");
}

static void __attribute__((noreturn)) leave(int code)
{
	if (power_asked()) {
		xl_logf("[launcher] power button: powering off");
		card_off();
		SYS_ResetSystem(SYS_POWEROFF, 0, 0);
	}
	xl_logf("[launcher] back to the loader (%d)", code);
	xi_net_stream_close(2000);
	card_off();
	/*
	 * libogc's exit jumps to the reload stub at 0x80001800: the Homebrew
	 * Channel's or the resident loader's.
	 */
	exit(code);
}

/* ---- FFXI_WII_UPDATE=check|apply: the updater with no menu ---- */

static void update_log(void *user, const char *line)
{
	(void)user;
	xl_logf("%s", line);
}

static void update_progress(void *user, const struct XuProgress *p)
{
	static uint64_t last;
	static enum XuPhase was = XU_IDLE;
	uint64_t now = gettime();

	(void)user;
	if (p->phase == was && diff_sec(last, now) < 5)
		return;
	last = now;
	was = p->phase;
	if (p->phase == XU_DOWNLOAD || p->phase == XU_EXTRACT ||
	    p->phase == XU_VERIFY || p->phase == XU_METADATA)
		xl_logf("[update] %s %s: %llu of %llu KB, %u KB/s, %d peers (%d known)",
			xu_phase_name(p->phase), p->file,
			(unsigned long long)(p->done >> 10),
			(unsigned long long)(p->total >> 10),
			(unsigned int)(p->rate >> 10), p->peers,
			p->peers_known);
}

static int env_int(const char *name)
{
	const char *v = getenv(name);

	return v ? atoi(v) : 0;
}

static int update_run(const char *game)
{
	struct XuOptions o;
	const char *mode = getenv("FFXI_WII_UPDATE");

	memset(&o, 0, sizeof(o));
	o.game_dir = game;
	o.apply = !strcmp(mode, "apply");
	o.from = getenv("FFXI_WII_UPDATE_FROM");
	o.only = env_int("FFXI_WII_UPDATE_ONLY");
	o.max_peers = env_int("FFXI_WII_UPDATE_PEERS");
	o.log = update_log;
	o.progress = update_progress;
	if (!o.apply && strcmp(mode, "check"))
		xl_logf("[update] FFXI_WII_UPDATE=%s: check or apply; checking",
			mode);
	if (xl_net_up() < 0)
		return 1;

	uint64_t t0 = gettime();
	struct XuJob *j = xu_start(&o);
	struct XuProgress p;
	int rc;

	if (j) {
		while (!xu_finished(j)) {
			if (xl_stop_asked())
				xu_cancel(j);
			usleep(50000);
		}
		xu_poll(j, &p);
		rc = xu_join(j);
	} else {
		rc = xu_run(&o, NULL, &p);
	}
	xl_logf("[update] result %d: %s; installed %s (update %d), latest %s (update %d), %d pending, %llu KB to download, %llu MB free; %u s%s%s",
		rc, xu_phase_name(p.phase), p.installed_name, p.installed,
		p.latest_name, p.latest, p.pending,
		(unsigned long long)(p.need_bytes >> 10),
		(unsigned long long)(p.free_bytes >> 20),
		(unsigned int)diff_sec(t0, gettime()), p.error[0] ? "; " : "",
		p.error);
	return rc ? 1 : 0;
}

/* ---- The game ---- */

/*
 * Starts the game's DOL with these arguments, its path added as argv[0].
 * Returns only when it cannot, with the reason.
 */
static const char *start_game(int argc, const char *const *args)
{
	const char *env = getenv("FFXI_WII_GAME_DOL");
	const char *path = env && *env ? env : XL_GAME_DOL;
	FILE *f = fopen(path, "rb");

	if (!f)
		return "the game's DOL is not on the card (" XL_GAME_DOL
		       ", or FFXI_WII_GAME_DOL)";

	long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;

	fseek(f, 0, SEEK_SET);
	/*
	 * Taken from MEM2's arena. Nothing allocates there afterwards: this
	 * program ends here.
	 */
	uint8_t *buf = (uint8_t *)(((uintptr_t)SYS_GetArena2Lo() + 31u) &
				   ~(uintptr_t)31u);

	if (size < 0x100 ||
	    (uintptr_t)buf + (uintptr_t)size > (uintptr_t)SYS_GetArena2Hi()) {
		fclose(f);
		return "the game's DOL does not fit in MEM2";
	}
	SYS_SetArena2Lo(buf + size);

	size_t got = fread(buf, 1, (size_t)size, f);

	fclose(f);
	if (got != (size_t)size)
		return "the game's DOL could not be read";

	const char *why =
		xi_dol_check(buf, (uint32_t)size, (uint32_t)(uintptr_t)buf);

	if (why)
		return why;

	const char *av[ARGS_MAX + 1];
	int n = 0;

	av[n++] = path;
	for (int i = 0; i < argc && n < ARGS_MAX; ++i)
		av[n++] = args[i];

	char *const line = (char *)XI_DOL_ARGS_AT;
	uint32_t used = xi_dol_cmdline(line, XI_DOL_ARGS_ROOM, n, av);

	if (!used)
		return "the arguments do not fit";
	DCFlushRange(line, used);
	if (!xi_dol_put_args(buf, (uint32_t)size, XI_DOL_ARGS_AT, used))
		return "the game's DOL has no argument block";

	const uint32_t go_n = (uint32_t)(xi_go_end - xi_go);

	if (go_n > XI_DOL_GO_ROOM)
		return "go.S does not fit";
	xl_logf("[launcher] starting %s: %u KB, entry %08x, %d argument(s)",
		path, (unsigned int)(size >> 10),
		(unsigned int)xi_dol_entry(buf), n - 1);
	/*
	 * Close the stream without END: the game's own stream carries the run
	 * on. The game opens its own network handle too.
	 */
	xi_net_stream_handoff(2000);
	net_deinit();
	card_off();
	VIDEO_SetBlack(true);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	VIDEO_WaitVSync();
	memcpy((void *)XI_DOL_GO_AT, xi_go, go_n);
	DCFlushRange((void *)XI_DOL_GO_AT, go_n);
	ICInvalidateRange((void *)XI_DOL_GO_AT, go_n);
	DCFlushRange(buf, (uint32_t)size);
	/* Shuts the Remotes and IOS's other users down. */
	SYS_ResetSystem(SYS_SHUTDOWN, 0, 0);
	(void)IRQ_Disable();
	((void (*)(const uint8_t *, const uint8_t *))XI_DOL_GO_AT)(buf, buf);
	return "the jump came back";
}

static void read_args(int argc, char **argv)
{
	/*
	 * From the card, argv[0] is the program's path. Sent with wiiload, it
	 * is the first argument.
	 */
	for (int i = 0; i < argc && g_argc < ARGS_MAX; ++i) {
		if (!argv[i] || !argv[i][0] ||
		    (i == 0 && argv[i][0] != '-' && !strchr(argv[i], '=')))
			continue;
		g_argv[g_argc++] = argv[i];
		if (env_arg(argv[i])) {
			char name[128];
			size_t len = (size_t)(strchr(argv[i], '=') - argv[i]);

			if (len < sizeof(name)) {
				memcpy(name, argv[i], len);
				name[len] = 0;
				setenv(name, argv[i] + len + 1, 1);
			}
		}
	}
}

int main(int argc, char **argv)
{
	/*
	 * From the start, keep MEM1's top for the game's command line and
	 * go.S, and MEM2's for the resident loader's area.
	 */
	if ((uintptr_t)SYS_GetArena1Hi() > XI_DOL_ARGS_AT)
		SYS_SetArena1Hi((void *)(uintptr_t)XI_DOL_ARGS_AT);
	if ((xi_return_area_held() || xi_return_stub_is_loader()) &&
	    (uintptr_t)SYS_GetArena2Hi() > XI_RETURN_AT)
		SYS_SetArena2Hi((void *)(uintptr_t)XI_RETURN_AT);
	video_start();
	WPAD_Init();
	PAD_Init();

	int card = fatInitDefault();

	read_args(argc, argv);
	if (card) {
		mkdir("sd:/apps", 0777);
		mkdir(XL_DIR, 0777);
		g_log = fopen(XL_DIR "/launcher.log", "w");
	}

	const char *net = xi_wii_arg("net");

	if (net) {
		const char *run = xi_wii_arg("run");

		xi_net_stream_open(net, run ? run : "launcher");
		xi_net_stream_set_quit(on_quit);
	}
	SYS_SetPowerCallback(on_power);
	WPAD_SetPowerButtonCallback(on_remote_power);
	xl_logf("XI on Anything (Wii): the launcher, %d argument(s)%s%s",
		g_argc, card ? "" : ", no SD card",
		net ? ", log stream on" : "");

	struct XiLSettings s;
	int had = 0;

	xl_settings_load(&s, &had);

	DIR *usb = opendir("usb:/");

	if (usb)
		closedir(usb);

	static struct XiLauncher l;

	xi_l_init(&l, &s, usb != NULL, 1);

	const char *upd = getenv("FFXI_WII_UPDATE");

	if (upd && *upd && strcmp(upd, "0")) {
		const char *game = l.s.game;

		for (int i = 0; i + 1 < g_argc; ++i)
			if (!strcmp(g_argv[i], "--game"))
				game = g_argv[i + 1];
		leave(update_run(game));
	}

	if (!xi_l_menu_wanted(g_argc, g_argv)) {
		xl_logf("[launcher] FFXI_WII_LAUNCHER=0: the game with the card's settings, no menu");
	} else if (!xl_gfx_init()) {
		xl_logf("[launcher] no picture (GX, or memory for the font): the game starts with the card's settings");
		xl_gfx_shutdown();
	} else {
		g_console = 0;
		xl_logf("[launcher] shown (settings %s, %s)",
			had ? "read from the card" : "the defaults",
			l.have_usb ? "usb: mounted" : "no usb:");

		int act = xl_menu(&l, had);

		xl_gfx_shutdown();
		g_console = 1;
		if (act != XI_LA_PLAY)
			leave(0);
	}

	const char *args[ARGS_MAX];
	static char buf[2048];
	/*
	 * The Wii's game settings, wii.reg beside the game folder, passed as
	 * every network boot passes them when the card has them.
	 */
	char reg[XI_L_PATH];

	xi_ls_reg_path(&l.s, reg, sizeof(reg));

	FILE *rf = fopen(reg, "rb");

	if (rf)
		fclose(rf);
	xl_logf("[launcher] the Wii's game settings: %s %s", reg,
		rf ? "(--reg-final)" : "not on the card: the game's defaults");

	int n = xi_l_game_args(g_argc, g_argv, &l.s, rf ? reg : NULL, args,
			       ARGS_MAX - 1, buf, sizeof(buf));
	const char *wide = l.s.wide == XI_LW_43	 ? ", 4:3" :
			   l.s.wide == XI_LW_169 ? ", 16:9" :
						   "";

	xl_logf("[launcher] play: %s on %s as %s, the game at %s%s",
		l.s.server == XI_LS_CUSTOM ? "a custom server" : "HorizonXI",
		xi_ls_host(&l.s), l.s.user[0] ? l.s.user : "(no account)",
		l.s.game, wide);

	const char *why = n < 0 ? "too many arguments" : start_game(n, args);

	xl_logf("[launcher] the game did not start: %s", why);
	printf("\n  Press A or HOME to go back.\n");
	for (;;) {
		WPAD_ScanPads();
		if ((WPAD_ButtonsDown(0) &
		     (WPAD_BUTTON_A | WPAD_BUTTON_HOME)) ||
		    xl_stop_asked())
			break;
		VIDEO_WaitVSync();
	}
	leave(1);
}
