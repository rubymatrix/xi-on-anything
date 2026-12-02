/*
 * Frame trace (frametrace.h). Each frame runs, on the game's thread:
 *
 *   last frame presented
 *     game     the game's own work: the world, its draws, and any wait
 *              for the GPU to free a frame
 *   frametrace_hook_begin   the host's Present callback starts
 *     hook     the host's per-frame work
 *     wait     frame.c's limiter holding the frame to its cap
 *   frametrace_hook_end
 *     swap     the back end's present, the swap chain's included
 *   frametrace_presented    a row is written
 *
 * The interval is the time between two presents. On an even pace it stays
 * the same; stutter shows as rows where it jumps, and the other columns
 * say which part grew. The back end's own columns (gfx.h's gfx_trace) say
 * where its present went. Where the system says when a frame reached the
 * display (DXGI, Metal, VK_GOOGLE_display_timing), the trace has it too,
 * so a frame held on screen for two refreshes shows even when the interval
 * looks even. With display pacing (pace.h) a row also has the refresh its
 * frame was aimed at, and the frames that went up since the last row: each
 * one's number, when, and how far off its aim.
 *
 * Rows go through a large stdio buffer, flushed once a second, so the
 * file stays whole if the game is closed mid-trace. The self_ms column is
 * the trace's own cost in the frame before.
 */
#include "frametrace.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "build.h"
#include "frame.h"
#include "gfx.h"
#include "plat.h"
#include "runtime.h"
#include "../runtime/portable/winapi/k32.h"

#include <SDL3/SDL.h>

/* Real SDL. The other builds' SDL (platforms/) knows only the main display. */
#if defined(_WIN32) && !defined(FFXI_UWP) || defined(__APPLE__) || \
	defined(__linux__) && !defined(__SWITCH__)
#define HAVE_DISPLAYS 1
#endif

#define MAX_SECONDS 3600
/* frames kept for the summary: 20 minutes at 1000 fps */
#define MAX_KEPT (1u << 20)

/* the parts of a frame, ms, kept for the summary */
enum { K_INTERVAL, K_GAME, K_HOOK, K_WAIT, K_SWAP, K_PARTS };
struct kept {
	float ms[K_PARTS];
};

static char g_dir[1024], g_path[1200];
static unsigned int g_env_seconds; /* FFXI_FRAMETRACE, until it starts */
static FILE *g_f;
static struct k32_reads g_reads; /* ReadFile's totals at the last row */
static char *g_buf;
static uint64_t g_start, g_end, g_flushed;

#define MAX_LANDED 8

/* this frame, so far */
static struct {
	uint64_t hook_begin, hook_end, wait_ns, self_ns;
	int64_t late_ns;
	int limited, reset, paced;
	double raw, median, dt, drift;
	uint32_t whole, divisor, limit;
	unsigned int flags;
	uint64_t idle_ns; /* waited at the frame's top, before its work */
	/* display pacing */
	uint32_t tag, step;
	uint64_t aim_ns;
	double lead_ms;
	struct {
		uint32_t tag;
		uint64_t shown_ns;
		int aimed, off;
	} landed[MAX_LANDED];
	unsigned int nlanded;
} g_cur;
static uint64_t g_last; /* the last present, 0 for none */

/* for the summary */
static struct kept *g_kept;
static uint32_t g_nkept, g_cap, g_frames;
static uint32_t g_resets, g_late_wakes, g_waits, g_paced_off;
static uint32_t g_aimed, g_on_aim, g_early, g_late;
static uint64_t g_wait_total;
static uint32_t g_limit_seen;
static struct gfx_trace g_prev; /* gfx_trace's totals at the last row */
static uint32_t g_vblank0;
static uint64_t g_vblank0_ns;
static uint64_t g_shown_ns; /* the last frame that reached the display */
static uint32_t g_held[5]; /* shown frames held 1, 2, 3, 4 or more refreshes */
static double g_refresh_hz; /* the game's display, 0 when unknown */

int frametrace_active(void)
{
	return g_f != NULL;
}

const char *frametrace_path(void)
{
	return g_path;
}

void frametrace_setup(const char *dir)
{
	const char *s = getenv("FFXI_FRAMETRACE");
	long n = s ? strtol(s, NULL, 10) : 0;

	snprintf(g_dir, sizeof(g_dir), "%s", dir ? dir : "");
	g_env_seconds =
		n > 0 ? (unsigned int)(n > MAX_SECONDS ? MAX_SECONDS : n) : 0;
	if (g_env_seconds)
		rt_log("[frametrace] tracing %u s from first entering the world\n",
		       g_env_seconds);
}

static const char *env_or(const char *name, const char *none)
{
	const char *v = getenv(name);

	return v && *v ? v : none;
}

#if HAVE_DISPLAYS
/* the system, every display, and the game's window, as comment lines */
static void describe_displays(FILE *f)
{
	SDL_PowerState power = SDL_GetPowerInfo(NULL, NULL);

	fprintf(f, "# system: %s, %d logical CPUs, %d MB RAM, %s\n",
		SDL_GetPlatform(), SDL_GetNumLogicalCPUCores(),
		SDL_GetSystemRAM(),
		power == SDL_POWERSTATE_ON_BATTERY ? "on battery" :
		power == SDL_POWERSTATE_NO_BATTERY ? "no battery" :
						     "on power");
	if (!SDL_WasInit(SDL_INIT_VIDEO))
		return;
	int nwin = 0, ndisp = 0;

	SDL_Window **wins = SDL_GetWindows(&nwin);
	SDL_Window *win = wins && nwin > 0 ? wins[0] : NULL;
	SDL_DisplayID mine = win ? SDL_GetDisplayForWindow(win) : 0;
	SDL_DisplayID *ids = SDL_GetDisplays(&ndisp);

	SDL_free(wins);
	for (int i = 0; ids && i < ndisp; ++i) {
		const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(ids[i]);
		const char *name = SDL_GetDisplayName(ids[i]);

		if (!m)
			continue;
		if (ids[i] == mine)
			g_refresh_hz = m->refresh_rate;
		fprintf(f, "# display %d: %s, %dx%d at %.3f Hz (%d/%d)%s\n", i,
			name ? name : "?", m->w, m->h, (double)m->refresh_rate,
			m->refresh_rate_numerator, m->refresh_rate_denominator,
			ids[i] == mine ? ", the game's" : "");
	}
	SDL_free(ids);
	if (!win)
		return;
	SDL_WindowFlags fl = SDL_GetWindowFlags(win);
	int w = 0, h = 0, pw = 0, ph = 0;

	SDL_GetWindowSize(win, &w, &h);
	SDL_GetWindowSizeInPixels(win, &pw, &ph);
	fprintf(f, "# window: %dx%d (%dx%d pixels), %s%s\n", w, h, pw, ph,
		!(fl & SDL_WINDOW_FULLSCREEN)	 ? "windowed" :
		SDL_GetWindowFullscreenMode(win) ? "exclusive fullscreen" :
						   "borderless fullscreen",
		fl & SDL_WINDOW_INPUT_FOCUS ? ", focused" : "");
}
#else
static void describe_displays(FILE *f)
{
	const SDL_DisplayMode *m =
		SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());

	if (!m)
		return;
	g_refresh_hz = m->refresh_rate;
	fprintf(f, "# display: %dx%d at %.3f Hz\n", m->w, m->h,
		(double)m->refresh_rate);
}
#endif

static void header(FILE *f)
{
	fprintf(f, "# xi-on-anything frame trace, game build %s\n", FFXI_BUILD);
	g_refresh_hz = 0;
	describe_displays(f);
	fprintf(f,
		"# env: FFXI_VSYNC=%s FFXI_FPS_LIMIT=%s FFXI_BG_FPS=%s FFXI_FRAME_MODE=%s FFXI_D3D_WORKER=%s FFXI_GFX=%s\n",
		env_or("FFXI_VSYNC", "-"), env_or("FFXI_FPS_LIMIT", "-"),
		env_or("FFXI_BG_FPS", "-"), env_or("FFXI_FRAME_MODE", "-"),
		env_or("FFXI_D3D_WORKER", "-"), env_or("FFXI_GFX", "-"));
	fputs("# flags: U uncapped, M menus at 30, P unpaced, A addon's divisor, B background, W in world, L limiter waited, R limiter restarted\n",
	      f);
	fputs("frame,t_ms,interval_ms,game_ms,hook_ms,wait_ms,late_ms,swap_ms,gpu_wait_ms,acquire_ms,present_ms,queue_ms,shown,vblank,shown_ms,gaps_ms,raw_dt,median_dt,dt,whole,drift,divisor,limit,flags,self_ms,px,py,pz,ex,ey,ez,ax,ay,az,read_ms,read_kb,tex_made,tex_ms,tag,step,aim_ms,lead_ms,landed\n",
	      f);
}

static void reset_summary(void)
{
	g_nkept = g_frames = 0;
	g_resets = g_late_wakes = g_waits = g_paced_off = 0;
	g_aimed = g_on_aim = g_early = g_late = 0;
	g_wait_total = 0;
	g_limit_seen = 0;
	g_vblank0 = 0;
	g_vblank0_ns = g_shown_ns = 0;
	memset(g_held, 0, sizeof(g_held));
}

int frametrace_start(unsigned int seconds)
{
	if (g_f)
		return 0;
	if (!seconds)
		seconds = 60;
	if (seconds > MAX_SECONDS)
		seconds = MAX_SECONDS;
	time_t now = time(NULL);
	struct tm *tm = localtime(&now);
	char stamp[32] = "now";

	if (tm)
		strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", tm);
	size_t n = strlen(g_dir);
	int sep = n && g_dir[n - 1] != '/' && g_dir[n - 1] != '\\';

	snprintf(g_path, sizeof(g_path), "%s%sframetrace-%s.csv", g_dir,
		 sep ? (plat_path_sep == '\\' ? "\\" : "/") : "", stamp);
	g_f = fopen(g_path, "w");
	if (!g_f) {
		rt_log("[frametrace] cannot write %s\n", g_path);
		return 0;
	}
	if (!g_buf)
		g_buf = malloc(1 << 18);
	if (g_buf)
		setvbuf(g_f, g_buf, _IOFBF, 1 << 18);
	header(g_f);
	fflush(g_f);
	reset_summary();
	g_env_seconds = 0;
	g_start = rt_monotonic_ns();
	g_flushed = g_start;
	g_end = g_start + (uint64_t)seconds * 1000000000ull;
	g_last = 0;
	memset(&g_cur, 0, sizeof(g_cur));
	g_prev = gfx_trace;
	g_reads = k32_reads;
	gfx_tracing = 1;
	rt_log("[frametrace] tracing %u s to %s\n", seconds, g_path);
	return 1;
}

static int by_float(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;

	return (x > y) - (x < y);
}

/* the p-th fraction of sorted values */
static double pct(const float *v, uint32_t n, double p)
{
	if (!n)
		return 0.0;
	uint32_t i = (uint32_t)(p * (double)(n - 1) + 0.5);

	return v[i < n ? i : n - 1];
}

static void summary(void)
{
	double secs = (double)(rt_monotonic_ns() - g_start) * 1e-9;
	uint32_t n = g_nkept;

	if (!n) {
		rt_log("[frametrace] no frames traced\n");
		return;
	}
	float *v = malloc(n * sizeof(*v));

	if (!v)
		return;
	double sum = 0.0, sq = 0.0;

	for (uint32_t i = 0; i < n; ++i) {
		v[i] = g_kept[i].ms[K_INTERVAL];
		sum += v[i];
		sq += (double)v[i] * v[i];
	}
	double mean = sum / n, sd = sqrt(fmax(sq / n - mean * mean, 0.0));

	qsort(v, n, sizeof(*v), by_float);
	double med = pct(v, n, 0.5);

	rt_log("[frametrace] %u frames in %.1f s (%.1f fps); frame interval ms: median %.2f, p90 %.2f, p99 %.2f, p99.9 %.2f, max %.2f, spread (sd) %.2f\n",
	       g_frames, secs, g_frames / secs, med, pct(v, n, 0.9),
	       pct(v, n, 0.99), pct(v, n, 0.999), v[n - 1], sd);
	/*
	 * A hitch is a frame over 1.5 times the median. Each is charged to
	 * the part of the frame that grew the most past its own median.
	 */
	float *part = malloc(n * sizeof(*part));
	double pmed[K_PARTS] = { 0 };

	for (int k = K_GAME; part && k < K_PARTS; ++k) {
		for (uint32_t i = 0; i < n; ++i)
			part[i] = g_kept[i].ms[k];
		qsort(part, n, sizeof(*part), by_float);
		pmed[k] = pct(part, n, 0.5);
	}
	free(part);
	uint32_t hitches = 0, by[K_PARTS] = { 0 };

	for (uint32_t i = 0; i < n; ++i) {
		const float *f = g_kept[i].ms;

		if (f[K_INTERVAL] <= med * 1.5)
			continue;
		++hitches;
		int worst = K_GAME;

		for (int k = K_GAME + 1; k < K_PARTS; ++k)
			if (f[k] - pmed[k] > f[worst] - pmed[worst])
				worst = k;
		++by[worst];
	}
	rt_log("[frametrace] hitches (over 1.5x the median): %u, %.1f a minute; the part that grew: game %u, host hook %u, limiter %u, present %u\n",
	       hitches, hitches * 60.0 / secs, by[K_GAME], by[K_HOOK],
	       by[K_WAIT], by[K_SWAP]);
	if (g_limit_seen)
		rt_log("[frametrace] limiter at %u fps: waited in %u frames, %.2f ms on average; woke over 1 ms late %u times; restarted %u times\n",
		       g_limit_seen, g_waits,
		       g_waits ? (double)g_wait_total * 1e-6 / g_waits : 0.0,
		       g_late_wakes, g_resets);
	if (g_prev.vblank > g_vblank0 && g_prev.shown_ns > g_vblank0_ns)
		rt_log("[frametrace] display: %.3f Hz measured\n",
		       (double)(g_prev.vblank - g_vblank0) * 1e9 /
			       (double)(g_prev.shown_ns - g_vblank0_ns));
	if (g_held[1] + g_held[2] + g_held[3] + g_held[4])
		rt_log("[frametrace] frames shown for 1 refresh %u, 2 %u, 3 %u, 4 or more %u\n",
		       g_held[1], g_held[2], g_held[3], g_held[4]);
	if (g_paced_off)
		rt_log("[frametrace] the world's delta was over 25%% off the frame's interval in %u frames\n",
		       g_paced_off);
	if (g_aimed)
		rt_log("[frametrace] display pacing: %u frames aimed at a refresh; %.1f%% went up on it, %u before, %u after\n",
		       g_aimed, 100.0 * g_on_aim / g_aimed, g_early, g_late);
	free(v);
}

void frametrace_stop(void)
{
	if (!g_f)
		return;
	gfx_tracing = 0;
	fclose(g_f);
	g_f = NULL;
	summary();
	rt_log("[frametrace] wrote %s\n", g_path);
	free(g_kept);
	g_kept = NULL;
	g_cap = 0;
}

void frametrace_hook_begin(void)
{
	if (!g_f)
		return;
	/*
	 * The last frame never reported its present (the d3d8 worker presents
	 * on its own thread): write its row now. Its swap_ms then holds this
	 * frame's game work too.
	 */
	if (g_cur.hook_end)
		frametrace_presented();
	if (g_f)
		g_cur.hook_begin = rt_monotonic_ns();
}

void frametrace_hook_end(uint32_t divisor, uint32_t limit, unsigned int flags)
{
	if (!g_f) {
		if (g_env_seconds && (flags & FT_WORLD))
			frametrace_start(g_env_seconds);
		return;
	}
	g_cur.hook_end = rt_monotonic_ns();
	g_cur.divisor = divisor;
	g_cur.limit = limit;
	g_cur.flags = flags;
}

void frametrace_pace(double raw, double median, double dt, uint32_t whole,
		     double drift)
{
	if (!g_f)
		return;
	g_cur.paced = 1;
	g_cur.raw = raw;
	g_cur.median = median;
	g_cur.dt = dt;
	g_cur.whole = whole;
	g_cur.drift = drift;
}

void frametrace_limiter(uint64_t wait_ns, int64_t late_ns, int reset)
{
	if (!g_f)
		return;
	g_cur.limited = 1;
	g_cur.wait_ns = wait_ns;
	g_cur.late_ns = late_ns;
	g_cur.reset = reset;
}

void frametrace_idle(uint64_t wait_ns, int64_t late_ns)
{
	if (!g_f)
		return;
	g_cur.limited = 1;
	g_cur.idle_ns = wait_ns;
	g_cur.late_ns = late_ns;
}

void frametrace_aim(uint32_t tag, unsigned int step, uint64_t aim_ns,
		    double lead_ms)
{
	if (!g_f)
		return;
	g_cur.tag = tag;
	g_cur.step = step;
	g_cur.aim_ns = aim_ns;
	g_cur.lead_ms = lead_ms;
}

void frametrace_landed(uint32_t tag, uint64_t shown_ns, int aimed, int off)
{
	unsigned int n = g_cur.nlanded;

	if (!g_f || n == MAX_LANDED)
		return;
	g_cur.landed[n].tag = tag;
	g_cur.landed[n].shown_ns = shown_ns;
	g_cur.landed[n].aimed = aimed;
	g_cur.landed[n].off = off;
	g_cur.nlanded = n + 1;
	if (!aimed)
		return;
	++g_aimed;
	if (off < 0)
		++g_early;
	else if (off > 0)
		++g_late;
	else
		++g_on_aim;
}

/* The display pacing columns: tag,step,aim_ms,lead_ms,landed. */
static void pacing_columns(void)
{
	unsigned int i;

	if (g_cur.tag)
		fprintf(g_f, "%u,", g_cur.tag);
	else
		fputs(",", g_f);
	if (g_cur.step)
		fprintf(g_f, "%u,%.3f,%.3f,", g_cur.step,
			((double)g_cur.aim_ns - (double)g_start) * 1e-6,
			g_cur.lead_ms);
	else
		fputs(",,,", g_f);
	for (i = 0; i < g_cur.nlanded; ++i) {
		fprintf(g_f, "%s%u:%.3f", i ? " " : "", g_cur.landed[i].tag,
			((double)g_cur.landed[i].shown_ns - (double)g_start) *
				1e-6);
		if (g_cur.landed[i].aimed)
			fprintf(g_f, ":%d", g_cur.landed[i].off);
	}
	fputs("\n", g_f);
}

static double ms(uint64_t ns)
{
	return (double)ns * 1e-6;
}

static double ms_between(uint64_t a, uint64_t b)
{
	return a && b >= a ? (double)(b - a) * 1e-6 : 0.0;
}

static void hold(uint32_t refreshes)
{
	if (refreshes)
		++g_held[refreshes < 4 ? refreshes : 4];
}

/*
 * The frames that reached the display since the last row. Counts how many
 * refreshes each stayed up, from the refresh count where there is one
 * (DXGI). Elsewhere it writes the gaps between them, ms, and counts from
 * those.
 */
static void shown_gaps(const struct gfx_trace *t)
{
	uint32_t n = t->shown - g_prev.shown;
	int first = 1;

	if (!t->shown || !n)
		return;
	if (t->vblank) {
		if (!g_vblank0) {
			g_vblank0 = t->vblank;
			g_vblank0_ns = t->shown_ns;
		}
		if (n == 1 && g_prev.vblank && t->vblank >= g_prev.vblank)
			hold(t->vblank - g_prev.vblank);
		return;
	}
	if (n > GFX_TRACE_RING) {
		/* too many to have kept: start again from the newest */
		g_shown_ns = t->shown_ns;
		return;
	}
	for (uint32_t i = g_prev.shown + 1; i != t->shown + 1; ++i) {
		uint64_t ns = t->shown_at[i % GFX_TRACE_RING];

		if (g_shown_ns && ns > g_shown_ns) {
			double gap = ms(ns - g_shown_ns);

			fprintf(g_f, "%s%.3f", first ? "" : " ", gap);
			first = 0;
			if (g_refresh_hz > 0)
				hold((uint32_t)(gap * g_refresh_hz * 1e-3 +
						0.5));
		}
		g_shown_ns = ns;
	}
}

static void keep(const struct kept *k)
{
	if (g_nkept == g_cap) {
		uint32_t cap = g_cap ? g_cap * 2 : 4096;
		struct kept *more;

		if (cap > MAX_KEPT || g_nkept >= MAX_KEPT)
			return;
		more = realloc(g_kept, cap * sizeof(*more));
		if (!more)
			return;
		g_kept = more;
		g_cap = cap;
	}
	g_kept[g_nkept++] = *k;
}

void frametrace_presented(void)
{
	if (!g_f)
		return;
	uint64_t now = rt_monotonic_ns();
	uint64_t waited = g_cur.wait_ns + g_cur.idle_ns;
	struct gfx_trace t = gfx_trace;
	float pos[3], cam[6];

	frame_motion(pos, cam);
	struct kept k;
	float *f = k.ms;

	f[K_INTERVAL] = (float)ms_between(g_last, now);
	f[K_GAME] = (float)(ms_between(g_last, g_cur.hook_begin) -
			    ms(g_cur.idle_ns));
	f[K_WAIT] = (float)ms(waited);
	f[K_HOOK] = (float)(ms_between(g_cur.hook_begin, g_cur.hook_end) -
			    ms(g_cur.wait_ns));
	f[K_SWAP] = (float)ms_between(g_cur.hook_end, now);
	char flags[16], *fp = flags;
	unsigned int fl = g_cur.flags;

	if (fl & FT_UNCAPPED)
		*fp++ = 'U';
	if (fl & FT_MENUS30)
		*fp++ = 'M';
	if (fl & FT_UNPACED)
		*fp++ = 'P';
	if (fl & FT_ADDON)
		*fp++ = 'A';
	if (fl & FT_BACKGROUND)
		*fp++ = 'B';
	if (fl & FT_WORLD)
		*fp++ = 'W';
	if (g_cur.limited && waited)
		*fp++ = 'L';
	if (g_cur.reset)
		*fp++ = 'R';
	*fp = 0;
	fprintf(g_f, "%u,%.3f,%.3f,%.3f,%.3f,%.3f,", g_frames,
		ms_between(g_start, now), f[K_INTERVAL], f[K_GAME], f[K_HOOK],
		f[K_WAIT]);
	if (g_cur.limited)
		fprintf(g_f, "%.3f,", (double)g_cur.late_ns * 1e-6);
	else
		fputs(",", g_f);
	fprintf(g_f, "%.3f,%.3f,%.3f,%.3f,%.3f,", f[K_SWAP],
		ms(t.gpu_wait_ns - g_prev.gpu_wait_ns),
		ms(t.acquire_ns - g_prev.acquire_ns),
		ms(t.present_ns - g_prev.present_ns),
		ms(t.queue_ns - g_prev.queue_ns));
	/* only when another frame reached the display since the last row */
	if (t.shown != g_prev.shown && t.shown_ns)
		fprintf(g_f, "%u,%u,%.3f,", t.shown, t.vblank,
			((double)t.shown_ns - (double)g_start) * 1e-6);
	else
		fputs(",,,", g_f);
	shown_gaps(&t);
	fputs(",", g_f);
	if (g_cur.paced)
		fprintf(g_f, "%.4f,%.4f,%.4f,%u,%.4f,", g_cur.raw, g_cur.median,
			g_cur.dt, g_cur.whole, g_cur.drift);
	else
		fputs(",,,,,", g_f);
	fprintf(g_f,
		"%u,%u,%s,%.3f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,",
		g_cur.divisor, g_cur.limit, flags, ms(g_cur.self_ns), pos[0],
		pos[1], pos[2], cam[0], cam[1], cam[2], cam[3], cam[4], cam[5]);
	fprintf(g_f, "%.3f,%.1f,%u,%.3f,", ms(k32_reads.ns - g_reads.ns),
		(double)(k32_reads.bytes - g_reads.bytes) / 1024.0,
		t.tex_made - g_prev.tex_made, ms(t.tex_ns - g_prev.tex_ns));
	pacing_columns();
	g_reads = k32_reads;
	if (g_last)
		keep(&k);
	++g_frames;
	if (g_cur.limit)
		g_limit_seen = g_cur.limit;
	if (g_cur.limited && waited) {
		++g_waits;
		g_wait_total += waited;
	}
	if (g_cur.limited && waited && g_cur.late_ns > 1000000)
		++g_late_wakes;
	g_resets += g_cur.reset;
	/* an aimed frame's delta is the display's time, not the interval */
	if (g_cur.paced && !g_cur.step && g_last &&
	    fabs(g_cur.dt * 1000.0 / 60.0 - f[K_INTERVAL]) >
		    0.25 * f[K_INTERVAL])
		++g_paced_off;
	g_prev = t;
	g_last = now;
	memset(&g_cur, 0, sizeof(g_cur));
	if (now - g_flushed >= 1000000000ull) {
		fflush(g_f);
		g_flushed = now;
	}
	if (now >= g_end) {
		frametrace_stop();
		return;
	}
	g_cur.self_ns = rt_monotonic_ns() - now;
}
