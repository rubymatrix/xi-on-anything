/*
 * FFXiMain past 60 fps.
 *
 * The game steps its world by a frame delta in sixtieths of a second. Its
 * frame pacer ("frame_pace", once a frame) measures the frame, averages the
 * last four, truncates to whole sixtieths and clamps between the frame-rate
 * divisor and 20. It stores that at +0x28 of the game object. Two getters
 * ("frame_dt", "frame_dt2") hand it out, never below 1.0. At a divisor of 1
 * or 2 that is exact. At 0 (no wait) every frame counts as a whole
 * sixtieth, so the world runs as fast as the frames: 120 fps plays at
 * double speed.
 *
 * While the player's frame rate is Uncapped, the getters' callers get the
 * real delta: wall-clock time since the last frame, in sixtieths, at most
 * 20. The exception is callers that truncate it into integer state, found
 * by tools/version/frame_sites.py (a countdown t = (int)(t - dt), a step
 * count n = (int)dt). A fraction there gains or loses a whole step each
 * frame. They get the frame's whole sixtieths instead, with the remainder
 * carried over. Over time both add up to the wall clock. The frame counter's
 * getter ("frame_count") counts those sixtieths too, since some callers
 * turn it into time (an angle of 16 degrees a frame).
 *
 * The pacer still stores the delta for code that reads +0x28 directly (its
 * 60 / delta, the frame rate it keeps). The hook stores the real one there.
 * While uncapped, the player's cap (Frame Rate 60, 120, 144) or
 * FFXI_FPS_LIMIT=n waits out each frame to an even pace. Vsync (on unless
 * FFXI_VSYNC=0) already holds it to the display.
 *
 * At any divisor of 0, the player's or an addon's, the wait for the server
 * steps once per sixtieth of wall clock (frame_net_wait). It steps once a
 * frame and gives up at 3600 (FFXI-3001).
 *
 * FFXI_FRAMELOG=1 logs the frame rate, the mean delta and the sixtieths
 * handed out each second.
 */
#include "frame.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "addons/game.h"
#include "build.h"
#include "frametrace.h"
#include "gthread.h"
#include "plat.h"
#include "runtime.h"

#if defined(FFXI_HOOK_FRAME_PACE) && defined(FFXI_WRAP_FRAME_DT) &&            \
	defined(FFXI_WRAP_FRAME_DT2) && defined(FFXI_WRAP_FRAME_COUNT) &&      \
	defined(FFXI_WRAP_FRAME_YIELD) &&                                      \
	defined(FFXI_FRAME_INT_SITE_COUNT) &&                                  \
	defined(FFXI_FRAME_WAIT_SITE_COUNT) &&                                 \
	defined(FFXI_HOOK_FRAME_EASE) && defined(FFXI_WRAP_FRAME_NET) &&       \
	defined(FFXI_FRAME_NET_CLOCK) && defined(FFXI_FRAME_CAM_ONCE) &&       \
	defined(FFXI_HOOK_FRAME_CAM_TICK) &&                                   \
	defined(FFXI_HOOK_FRAME_CAM_SWING) &&                                  \
	defined(FFXI_HOOK_FRAME_CAM_WAIT) && defined(FFXI_HOOK_FRAME_LOOK1) && \
	defined(FFXI_HOOK_FRAME_LOOK2) && defined(FFXI_HOOK_FRAME_CAM1) &&     \
	defined(FFXI_HOOK_FRAME_CAM2) && defined(FFXI_HOOK_FRAME_CAM3) &&      \
	defined(FFXI_HOOK_FRAME_CAM4)
#define HAVE_FRAME 1
extern GuestFn rt_wrap_frame_net;
extern const GuestFn rt_orig_frame_net;
extern GuestFn rt_hook_frame_cam_tick, rt_hook_frame_cam_swing,
	rt_hook_frame_cam_wait, rt_hook_frame_look1, rt_hook_frame_look2;
/* the third-person camera's step count and its two eases' toward the player */
static const uint32_t CAM_ONCE[] = { FFXI_FRAME_CAM_ONCE };
extern GuestFn rt_hook_frame_cam1, rt_hook_frame_cam2, rt_hook_frame_cam3,
	rt_hook_frame_cam4;
extern GuestFn rt_hook_frame_pace, rt_hook_frame_ease, rt_wrap_frame_dt,
	rt_wrap_frame_dt2, rt_wrap_frame_count, rt_wrap_frame_yield;
extern const GuestFn rt_orig_frame_dt, rt_orig_frame_dt2, rt_orig_frame_count,
	rt_orig_frame_yield;
static const uint32_t INT_SITES[] = { FFXI_FRAME_INT_SITES }; /* ascending */
#ifdef FFXI_FRAME_ONCE_SITE_COUNT
/* loops that step once per sixtieth, run once a frame instead (frame_loop) */
static const uint32_t ONCE_SITES[] = { FFXI_FRAME_ONCE_SITES };
#endif
static const uint32_t WAIT_SITES[] = {
	FFXI_FRAME_WAIT_SITES
}; /* the lobby's counted waits */
#endif

static int
	g_on; /* this frame: the player's uncapped frame rate, the real delta handed out */
static int
	g_menus30; /* this frame: out of the world at the player's 60 fps or uncapped, kept to the menus' 30 fps pace */
static int
	g_unpaced; /* this frame: the game's divisor is 0, the player's or an addon's (FastCS) */
static double g_dt = 1.0; /* this frame's delta, sixtieths */
static double g_carry; /* the sixtieths not yet handed out whole */
static double g_dt_sum; /* 0 to start the steady delta again */
static uint32_t g_whole; /* this frame's whole sixtieths */
static uint32_t g_ticks =
	1; /* every whole sixtieth so far: the frame counter's stand-in */
static uint64_t g_last; /* the last pace's clock, ns; 0 to start again */
static uint32_t g_limit; /* this frame's cap: the player's, or FFXI_FPS_LIMIT */
static uint32_t g_env_limit; /* FFXI_FPS_LIMIT */
static uint64_t g_next; /* the limiter's next frame, ns */
static int g_log;
static uint32_t g_log_frames, g_log_whole;
static double g_log_dt;
static uint64_t g_log_since;
/*
 * For bisecting:
 *  - FFXI_FRAME_MODE: every caller gets a float, or whole sixtieths, or the
 *    game's own getter
 *  - FFXI_FRAME_FLIP: callers whose kind is flipped
 *  - FFXI_FRAMELOG=2: log the callers seen each second
 */
enum { MODE_SPLIT, MODE_FLOAT, MODE_WHOLE, MODE_ORIG };
static int g_mode;
static uint32_t g_flip[64];
static unsigned g_nflip;
#define SITE_SLOTS 512
static struct {
	uint32_t ret, n;
} g_seen[SITE_SLOTS];

#if HAVE_FRAME
static int int_site(uint32_t ret)
{
	unsigned lo = 0, hi = FFXI_FRAME_INT_SITE_COUNT;
	while (lo < hi) {
		unsigned mid = (lo + hi) / 2;
		if (INT_SITES[mid] == ret)
			return 1;
		if (INT_SITES[mid] < ret)
			lo = mid + 1;
		else
			hi = mid;
	}
	return 0;
}

static int flipped(uint32_t ret)
{
	for (unsigned i = 0; i < g_nflip; ++i)
		if (g_flip[i] == ret)
			return 1;
	return 0;
}

static void seen(uint32_t ret)
{
	unsigned h = (ret * 2654435761u) >> 23;
	for (unsigned i = 0; i < SITE_SLOTS;
	     ++i, h = (h + 1) & (SITE_SLOTS - 1))
		if (g_seen[h].ret == ret || !g_seen[h].ret) {
			g_seen[h].ret = ret, ++g_seen[h].n;
			return;
		}
}

static void seen_report(void)
{
	char line[4096];
	int n = 0;
	for (unsigned i = 0; i < SITE_SLOTS; ++i)
		if (g_seen[i].ret && n < (int)sizeof line - 32)
			n += snprintf(line + n, sizeof line - n, " %08x%s:%u",
				      g_seen[i].ret,
				      int_site(g_seen[i].ret) ? "i" : "f",
				      g_seen[i].n);
	rt_log("[recomp] frame sites:%s\n", n ? line : " none");
	memset(g_seen, 0, sizeof g_seen);
}

/*
 * The pacer, with the game object in esi. Runs after it stored its delta
 * (+0x28) and the same clamped to 20 (+0x2c).
 */
static void frame_pace(Guest *g)
{
	if (!g_on)
		return;
	uint64_t now = rt_monotonic_ns();
	double dt = g_last ? (double)(now - g_last) * 60e-9 : 1.0;
	g_last = now;
	if (dt > 20.0)
		dt = 20.0; /* a stall (loading, a dragged window) steps no further than the game's own cap */
	if (dt < 1e-3)
		dt = 1e-3;
	double raw = dt;
	/*
	 * A steady delta: the median of the last 15 frames' lengths, nudged
	 * by a twentieth of the world's drift from the wall clock. A frame's
	 * own length jitters with when the display takes it (the game waits
	 * for a drawable), but the display shows frames at an even pace. The
	 * raw length would move things unevenly between shown frames. Over
	 * time the world still keeps wall-clock time.
	 */
	static double ring[15], world, wall;
	static unsigned at, n;
	if (!g_dt_sum)
		n = 0, at = 0, world = wall = 0,
		g_dt_sum = 1; /* (re)starting */
	ring[at] = dt, at = (at + 1) % 15;
	if (n < 15)
		++n;
	double sorted[15];
	memcpy(sorted, ring, sizeof sorted);
	for (unsigned i = 1; i < n; ++i)
		for (unsigned j = i; j && sorted[j - 1] > sorted[j]; --j) {
			double t = sorted[j];
			sorted[j] = sorted[j - 1], sorted[j - 1] = t;
		}
	double median = sorted[n / 2];
	wall += dt;
	/*
	 * A dropped frame (1.5 times the usual length) moves the world all of
	 * it at once: one hitch. Catching up over later frames would look
	 * like a slow-down, then a rush.
	 */
	if (dt <= median * 1.5) {
		double fix = (wall - world) * 0.05;
		if (fix > median * 0.25)
			fix = median * 0.25;
		if (fix < -median * 0.25)
			fix = -median * 0.25;
		dt = median + fix;
		if (wall - world > 20.0 || world - wall > 20.0)
			world = wall; /* a stall: start again from the wall clock */
	}
	world += dt;
	g_dt = dt;
	g_carry += dt;
	g_whole = (uint32_t)g_carry;
	g_carry -= g_whole;
	frametrace_pace(raw, median, dt, g_whole, wall - world);
	g_ticks += g_whole;
	if (!g_ticks)
		g_ticks = 1; /* as the game's counter: never 0 */
	float f = (float)dt;
	if (g_mode != MODE_ORIG)
		wrf32(g->esi + 0x28, f), wrf32(g->esi + 0x2c, f);
	if (g_log) {
		++g_log_frames, g_log_dt += dt, g_log_whole += g_whole;
		if (!g_log_since)
			g_log_since = now;
		if (now - g_log_since >= 1000000000ull) {
			double s = (double)(now - g_log_since) * 1e-9;
			rt_log("[recomp] frame: %.1f fps, delta %.3f (%.1f sixtieths/s), %u whole (%.1f/s)\n",
			       g_log_frames / s, g_log_dt / g_log_frames,
			       g_log_dt / s, g_log_whole, g_log_whole / s);
			g_log_frames = g_log_whole = 0, g_log_dt = 0,
			g_log_since = now;
			if (g_log >= 2)
				seen_report();
		}
	}
}

/* fld [game+0x28], at least 1.0 (ecx the game object, eax FPU status) */
static void frame_dt_value(Guest *g, const GuestFn orig)
{
	if (!g_on || g_mode == MODE_ORIG) {
		orig(g);
		return;
	}
	uint32_t ret = rd32(g->esp);
	if (g_log >= 2)
		seen(ret);
	/*
	 * The third-person camera steps once every frame, scaled to the
	 * frame's length (cam_ease and the hooks after it). So it moves with
	 * the character it follows, not a whole sixtieth at a time.
	 */
	if (g_mode == MODE_SPLIT &&
	    (ret == CAM_ONCE[0] || ret == CAM_ONCE[1] || ret == CAM_ONCE[2] ||
	     ret == CAM_ONCE[3])) {
		fpush(g, 1.0);
		rt_return(g, g->eax, 0);
		return;
	}
#ifdef FFXI_FRAME_ONCE_SITE_COUNT
	for (unsigned int i = 0;
	     g_mode == MODE_SPLIT && i < FFXI_FRAME_ONCE_SITE_COUNT; ++i)
		if (ret == ONCE_SITES[i]) {
			fpush(g, 1.0);
			rt_return(g, g->eax, 0);
			return;
		}
#endif
	int whole = g_mode == MODE_WHOLE ||
		    (g_mode == MODE_SPLIT && int_site(ret));
	if (g_nflip && flipped(ret))
		whole = !whole;
	fpush(g, whole ? (double)g_whole : g_dt);
	rt_return(g, g->eax, 0);
}

static void frame_dt(Guest *g)
{
	frame_dt_value(g, rt_orig_frame_dt);
}
static void frame_dt2(Guest *g)
{
	frame_dt_value(g, rt_orig_frame_dt2);
}

static void frame_count(Guest *g)
{
	if (!g_on || g_mode == MODE_ORIG) {
		rt_orig_frame_count(g);
		return;
	}
	rt_return(g, g_ticks, 0);
}

/*
 * The lobby runs as a coroutine on its own thread and waits a frame at a
 * time. The wait is cdecl with one argument: a flag to wait for, 0 for one
 * frame, or -1 when leaving the lobby.
 *
 * Some loops count those frames (fades, transitions, the network bar held
 * up for so many), timed for the 30 fps the game shipped at. At 60 fps and
 * uncapped, such a wait lasts until the next thirtieth of wall clock, so
 * they take as long as intended. The deadline carries over, so the steps
 * average 30 a second. Its other waits poll the network's state for a value
 * that may last a single frame, so they stay a frame long.
 */
static uint64_t g_yield_due;

static void frame_yield(Guest *g)
{
	uint32_t ret = rd32(g->esp);
	int counted = 0;
	for (unsigned i = 0; i < FFXI_FRAME_WAIT_SITE_COUNT; ++i)
		counted |= WAIT_SITES[i] == ret;
	/* a wait on a flag (nonzero argument) ends when the flag is set */
	if (!g_menus30 || g_mode == MODE_ORIG || rt_arg(g, 0) || !counted) {
		rt_orig_frame_yield(g);
		return;
	}
	const uint64_t tick = 1000000000ull / 30;
	uint64_t now = rt_monotonic_ns();
	g_yield_due = g_yield_due && now < g_yield_due + tick ?
			      g_yield_due + tick :
			      now + tick;
	uint32_t esp = g->esp;
	for (int frames = 0;; ++frames) {
		rt_orig_frame_yield(
			g); /* returns for the caller: esp past the return address */
		if ((int32_t)g->eax < 0 || !g_menus30 ||
		    rt_monotonic_ns() >= g_yield_due || frames > 240)
			return;
		g->esp =
			esp; /* the caller's return address and argument are still there: wait again */
	}
}

/*
 * The zone connection's tick runs once a frame. It handles what arrived and
 * sends what is due (sends keep their own clock). Uncapped, it runs 30
 * times a second, as at the shipped 30 fps. The frames between return as an
 * idle tick does (cdecl, al = 1).
 */
static uint64_t g_net_due;
static uint32_t
	g_net_ms; /* the connection clock's milliseconds of the frames skipped */

static void frame_net(Guest *g)
{
	if (!g_on || g_mode == MODE_ORIG) {
		rt_orig_frame_net(g);
		return;
	}
	/*
	 * The connection clock ([frame_net_clock], +8 the milliseconds since
	 * its last frame) moves on every frame. Its send timers add up +8 at
	 * each tick, so a tick also gets the skipped frames' milliseconds.
	 */
	uint32_t clock = rd32(FFXI_FRAME_NET_CLOCK);
	const uint64_t tick = 1000000000ull / 30;
	uint64_t now = rt_monotonic_ns();
	if (g_net_due && now < g_net_due) {
		if (clock)
			g_net_ms += rd32(clock + 8);
		rt_return(g, (g->eax & ~0xffu) | 1u, 0);
		return;
	}
	g_net_due = g_net_due && now < g_net_due + tick ? g_net_due + tick :
							  now + tick;
	if (clock)
		wr32(clock + 8, rd32(clock + 8) + g_net_ms);
	g_net_ms = 0;
	rt_orig_frame_net(g);
}
#endif

#if defined(FFXI_WRAP_FRAME_NET_WAIT)
extern GuestFn rt_wrap_frame_net_wait;
extern const GuestFn rt_orig_frame_net_wait;

/*
 * The wait for the server (signing in, a zone change) counts one step per
 * call, one call a frame, and gives up at 3600 steps (FFXI-3001). That is a
 * minute at 60 fps, but a second on a loading screen drawn at 3000.
 *
 * While the game's divisor is 0 (the player's uncapped, or an addon's such
 * as FastCS in a zone change), it steps once per sixtieth of wall clock, at
 * most once a frame. Calls in between return "not yet" (cdecl, eax 0). At
 * the game's own 30 and 60 fps, every call steps.
 */
static uint64_t g_wait_last;
static double g_wait_carry;

static void frame_net_wait(Guest *g)
{
	if (!g_unpaced || g_mode == MODE_ORIG) {
		g_wait_last = 0, g_wait_carry = 0;
		rt_orig_frame_net_wait(g);
		return;
	}
	uint64_t now = rt_monotonic_ns();
	double d = g_wait_last ? (double)(now - g_wait_last) * 60e-9 : 1.0;
	g_wait_last = now;
	g_wait_carry +=
		d < 1.0 ?
			d :
			1.0; /* (a long frame, or the first wait in a while: one step, as at 60) */
	if (g_wait_carry < 1.0) {
		rt_return(g, 0, 0);
		return;
	}
	g_wait_carry -= 1.0;
	rt_orig_frame_net_wait(g);
}
#endif

#if HAVE_FRAME
/*
 * The scene camera (title, character select, cutscenes) eases toward its
 * next pose by a fraction k of the way each frame, whatever the frame's
 * length. Above the frame rate it was made for, the ease ends sooner. So k
 * becomes 1 - (1 - k)^frames for this frame's length. frames counts at 30 a
 * second out of the world (the pace it was made for) and 60 in the world
 * (the pace players know). k is on the x87 stack and at [esp+0xc].
 */
/*
 * This frame's length in frames of the kept pace: 30 a second out of the
 * world, 60 in it. 0 when the game's own pacing is in effect (30 fps, or 60
 * in the world).
 */
static double ease_frames(void)
{
	if (!g_on && !g_menus30)
		return 0.0;
	return (g_on ? g_dt : 1.0) * (g_menus30 ? 0.5 : 1.0);
}

/* Scales a per-frame fraction k to this frame's length */
static double ease_step(double k, double frames)
{
	return 1.0 - pow(1.0 - k, frames);
}

static void frame_ease(Guest *g)
{
	double frames = ease_frames(), k = ST(0);
	if (!frames || !(k > 0.0 && k < 1.0))
		return;
	double e = ease_step(k, frames);
	ST(0) = e;
	wrf32(g->esp + 0xc, (float)e);
}

/*
 * The third-person camera keeps its distance to its target between 3 and 6
 * by a fraction of the way each frame: back by half past 100, by 0.012
 * past 6, out by 0.125 under 3 (character select's opening move). Hooked
 * before each fmul by k, with the step's other factor on the x87 stack.
 * Scales k so the product is the step for this frame's length.
 */
static void cam_ease(Guest *g, double k)
{
	double frames = ease_frames();
	if (frames)
		ST(0) *= ease_step(k, frames) / k;
}

static void frame_cam1(Guest *g)
{
	cam_ease(g, 0.5);
}
static void frame_cam2(Guest *g)
{
	cam_ease(g, 0.012);
}
static void frame_cam3(Guest *g)
{
	cam_ease(g, 0.125);
}
static void frame_cam4(Guest *g)
{
	cam_ease(g, 0.125);
}

/*
 * The step's counter drops by 1 a step. Make it drop by the frame's delta
 * (before fsub [1.0], st0 the counter).
 */
static void frame_cam_tick(Guest *g)
{
	if (g_on && g_mode == MODE_SPLIT)
		ST(0) += 1.0 - g_dt;
}

/*
 * The step's wait after the player moves drops by 1 a step (eax, about to
 * be stored). Make it drop by the whole sixtieths this frame ends, so it
 * waits as long as at 60 fps, even across a long frame. The game resets it
 * to 0 when its own step goes below (dec; jns), so a bigger step stops
 * there too.
 */
static void frame_cam_wait(Guest *g)
{
	if (!g_on || g_mode != MODE_SPLIT)
		return;
	int32_t left = (int32_t)g->eax + 1 - (int32_t)g_whole;
	g->eax = (uint32_t)(left < 0 && (int32_t)g->eax >= 0 ? 0 : left);
}

/*
 * The camera's look-at follows the player by a quarter of the way a step
 * (an eighth in another state). It steps once a frame, so the fraction (the
 * scale's argument, at [esp+4] at the call) is scaled to the frame's
 * length. It keeps up with the player every frame.
 */
static void look_ease(Guest *g, double k)
{
	double frames = ease_frames();
	if (frames && g_mode == MODE_SPLIT)
		wrf32(g->esp + 4, (float)ease_step(k, frames));
}

static void frame_look1(Guest *g)
{
	look_ease(g, 0.25);
}
static void frame_look2(Guest *g)
{
	look_ease(g, 0.125);
}

/*
 * The step's swing behind the player is a fixed amount a step. Multiply it
 * by the frame's delta (before its last fmul).
 */
static void frame_cam_swing(Guest *g)
{
	if (g_on && g_mode == MODE_SPLIT)
		ST(0) *= g_dt;
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_GATE1) && \
	defined(FFXI_HOOK_FRAME_GATE_BACK)
#define HAVE_GATES 1
extern GuestFn rt_hook_frame_gate1, rt_hook_frame_gate2, rt_hook_frame_gate3,
	rt_hook_frame_gate4, rt_hook_frame_gate5, rt_hook_frame_gate6,
	rt_hook_frame_gate7, rt_hook_frame_gate_back;

/*
 * Movement gates compare a step this frame with a fixed amount (0.01, 0.02)
 * to tell moving from standing. The amounts suit a step of a sixtieth or
 * more. Past 60 fps a slow walk's step falls under them, and the game
 * treats the actor as standing (no turn to face the move, not marked as
 * moved). Before the compare, the step on the x87 stack is scaled up to a
 * sixtieth's worth.
 */
static double gate_scale(void)
{
	return g_on && g_mode == MODE_SPLIT && g_dt < 1.0 ? g_dt : 1.0;
}

static void frame_gate(Guest *g)
{
	ST(0) /= gate_scale();
}

/* The one compare that keeps the step (fcom): scaled back after it. */
static void frame_gate_back(Guest *g)
{
	ST(0) *= gate_scale();
}
#endif

#if HAVE_FRAME && defined(FFXI_FRAME_ONCE_SITE_COUNT) && \
	defined(FFXI_HOOK_FRAME_KMUL1) && defined(FFXI_HOOK_FRAME_VSTEP2)
#define HAVE_LOOPS 1
extern GuestFn rt_hook_frame_kmul1, rt_hook_frame_kmul2, rt_hook_frame_kmul3,
	rt_hook_frame_karg1, rt_hook_frame_karg2, rt_hook_frame_karg3,
	rt_hook_frame_karg4, rt_hook_frame_karg5, rt_hook_frame_kst,
	rt_hook_frame_klerp, rt_hook_frame_vcount1, rt_hook_frame_vstep1,
	rt_hook_frame_vcount2, rt_hook_frame_vstep2;

/*
 * Loops that step something once per sixtieth of the delta: an actor's
 * drawn position and heading, the first-person and lock-on cameras, a
 * model's direction, and two things moved by a velocity. A loop counting
 * down a float delta runs once for a fraction, so above 60 fps it steps
 * once a frame, too fast. One counting whole sixtieths steps unevenly.
 *
 * Uncapped, each runs once a frame (frame_once_sites, or the count set to
 * 1 below), and its step is made one for the frame's length. A step of k
 * of the way becomes 1 - (1 - k)^frames. A velocity's step is the frame's
 * share of it.
 */
static double loop_frames(void)
{
	return g_on && g_mode == MODE_SPLIT ? g_dt : 0.0;
}

static double loop_k(double k)
{
	double f = loop_frames();

	return f && k > 0.0 && k < 1.0 ? ease_step(k, f) : k;
}

/* before fmul [k], the step's other factor on the x87 stack */
static void kmul(Guest *g, uint32_t fmul)
{
	double k = rdf32(rd32(fmul + 2));

	if (loop_frames() && k > 0.0 && k < 1.0)
		ST(0) *= loop_k(k) / k;
}

static void frame_kmul1(Guest *g)
{
	kmul(g, FFXI_HOOK_FRAME_KMUL1);
}
static void frame_kmul2(Guest *g)
{
	kmul(g, FFXI_HOOK_FRAME_KMUL2);
}
static void frame_kmul3(Guest *g)
{
	kmul(g, FFXI_HOOK_FRAME_KMUL3);
}

/* at a call to scale a vector by k, k its second argument */
static void frame_karg(Guest *g)
{
	if (loop_frames())
		wrf32(g->esp + 4, (float)loop_k(rdf32(g->esp + 4)));
}

/* before fmul st(1), k just loaded */
static void frame_kst(Guest *g)
{
	ST(0) = loop_k(ST(0));
}

/* at a blend keeping t of its own value (its fourth argument): t^frames */
static void frame_klerp(Guest *g)
{
	double f = loop_frames(), t = rdf32(g->esp + 0xc);

	if (f && t > 0.0 && t < 1.0)
		wrf32(g->esp + 0xc, (float)pow(t, f));
}

/* the velocity loops' count, about to be stored: one step */
static void frame_vcount(Guest *g)
{
	if (loop_frames())
		ST(0) = 1.0;
}

/*
 * After the step added the velocity (the position and the velocity still
 * the call's arguments): makes it the frame's share.
 */
static void frame_vstep(Guest *g)
{
	double f = loop_frames();

	if (!f)
		return;
	uint32_t pos = rd32(g->esp), vel = rd32(g->esp + 4);

	for (int i = 0; i < 3; ++i)
		wrf32(pos + 4 * i, (float)(rdf32(pos + 4 * i) +
					   rdf32(vel + 4 * i) * (f - 1.0)));
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_REMOTE1) && \
	defined(FFXI_HOOK_FRAME_REMOTE2)
#define HAVE_REMOTE 1
extern GuestFn rt_hook_frame_remote1, rt_hook_frame_remote2;

/*
 * Another actor moves toward where the server says it is by (target -
 * position) / R each sixtieth, R the sixtieths left. R drops by whole
 * sixtieths, so above 60 fps it stays the same for a few frames, and a
 * move that should end in this sixtieth ends short of the target (or
 * jumps the rest). After fild R: R less the part of a sixtieth already
 * spent, at least this frame's delta, so the move ends on the target.
 */
static void frame_remote(Guest *g)
{
	if (!g_on || g_mode != MODE_SPLIT)
		return;
	double spent = g_whole + g_carry - g_dt; /* before this frame */

	if (spent < 0.0)
		spent = 0.0;
	double left = ST(0) - spent;

	ST(0) = left > g_dt ? left : g_dt;
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_BLEND3) && \
	defined(FFXI_HOOK_FRAME_EMA_TAKE)
#define HAVE_BLENDS 1
extern GuestFn rt_hook_frame_ema_keep, rt_hook_frame_ema_take,
	rt_hook_frame_blend1, rt_hook_frame_blend2, rt_hook_frame_blend3;

/*
 * Blends that move k of the way a frame. Two scale k by the delta
 * (min(dt * k, 1): the sun's light, shadow directions), which past 60 fps
 * moves less than a 60 fps frame would in the same time. The walk
 * animation's rate keeps a of its old value a frame, whatever its length.
 * Uncapped, each moves as far as it would at 60 fps: 1 - (1 - k)^dt.
 */
static int blend_on(void)
{
	return g_on && g_mode == MODE_SPLIT;
}

/* before fmul [k], the delta on the x87 stack */
static void blend(Guest *g, uint32_t fmul)
{
	double k = rdf32(rd32(fmul + 2));

	if (blend_on() && k > 0.0 && k < 1.0 && ST(0) > 0.0)
		ST(0) = ease_step(k, ST(0)) / k;
}

static void frame_blend1(Guest *g)
{
	blend(g, FFXI_HOOK_FRAME_BLEND1);
}
static void frame_blend2(Guest *g)
{
	blend(g, FFXI_HOOK_FRAME_BLEND2);
}
static void frame_blend3(Guest *g)
{
	blend(g, FFXI_HOOK_FRAME_BLEND3);
}

/* before fmul [a], the old value on the x87 stack */
static void frame_ema_keep(Guest *g)
{
	double a = rdf32(rd32(FFXI_HOOK_FRAME_EMA_KEEP + 2));

	if (blend_on() && a > 0.0)
		ST(0) *= pow(a, g_dt) / a;
}

/* before fmul [1 - a], the new value on the x87 stack */
static void frame_ema_take(Guest *g)
{
	double a = rdf32(rd32(FFXI_HOOK_FRAME_EMA_KEEP + 2));
	double b = rdf32(rd32(FFXI_HOOK_FRAME_EMA_TAKE + 2));

	if (blend_on() && b > 0.0)
		ST(0) *= (1.0 - pow(a, g_dt)) / b;
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_TICK_MOUNT) && \
	defined(FFXI_HOOK_FRAME_TICK_NET)
#define HAVE_TICKS 1
extern GuestFn rt_hook_frame_tick_mount, rt_hook_frame_tick_emote,
	rt_hook_frame_tick_caret, rt_hook_frame_tick_menu1,
	rt_hook_frame_tick_menu2, rt_hook_frame_tick_menu3,
	rt_hook_frame_tick_menu4, rt_hook_frame_tick_net;

/*
 * Counters the game steps by 1 a drawn frame: a mount's load wait, a
 * trust's emote, the chat caret's blink, the menu cursors and the network
 * icon. Uncapped they run as fast as the frames. Each step is made the
 * frame's whole sixtieths (none on most frames past 60 fps), the game's
 * own 60 fps pace. Hooked with the step in a register, about to be stored.
 */
static uint32_t tick_more(void)
{
	return g_on && g_mode == MODE_SPLIT ? g_whole - 1 : 0;
}

static void frame_tick_eax(Guest *g)
{
	g->eax += tick_more();
}

/* a mount's wait acts on one exact count, so its step is at most 1 */
static void frame_tick_mount(Guest *g)
{
	if (tick_more() == (uint32_t)-1)
		--g->eax;
}

static void frame_tick_ecx(Guest *g)
{
	g->ecx += tick_more();
}

static void frame_tick_esi(Guest *g)
{
	g->esi += tick_more();
}

/* after inc [esi+0x1c] */
static void frame_tick_mem(Guest *g)
{
	wr32(g->esi + 0x1c, rd32(g->esi + 0x1c) + tick_more());
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_QUIT1) && \
	defined(FFXI_HOOK_FRAME_QUIT2)
#define HAVE_QUIT 1
extern GuestFn rt_hook_frame_quit1, rt_hook_frame_quit2;

/*
 * Each shutdown stage waits up to 900 frames, 30 s at the shipped 30 fps.
 * Uncapped, the count (eax, before the decrement about to be stored) drops
 * once for each 30th of a second the frame ends. It stops at 0, where the
 * game ends the wait.
 */
static uint32_t quit_left(const Guest *g)
{
	uint32_t n = g->eax,
		 steps = (g_ticks >> 1) - ((g_ticks - g_whole) >> 1);
	return n > steps ? n - steps : 0;
}

static void frame_quit1(Guest *g)
{
	if (g_on && g_mode == MODE_SPLIT && (int32_t)g->eax > 0)
		g->ecx = quit_left(g);
}

static void frame_quit2(Guest *g)
{
	if (g_on && g_mode == MODE_SPLIT && (int32_t)g->eax > 0)
		g->edx = quit_left(g);
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_POLL1) && \
	defined(FFXI_HOOK_FRAME_POLL2)
#define HAVE_POLLS 1
extern GuestFn rt_hook_frame_poll1, rt_hook_frame_poll2;

/*
 * The help desk polls (int)(dt / 2) times a frame, so never past 30 fps.
 * After _ftol: once for each 30th of a second the frame ends.
 */
static void frame_poll(Guest *g)
{
	if (g_on && g_mode == MODE_SPLIT)
		g->eax = (g_ticks >> 1) - ((g_ticks - g_whole) >> 1);
}
#endif

#if HAVE_FRAME && defined(FFXI_HOOK_FRAME_TURN_SUB1) && \
	defined(FFXI_HOOK_FRAME_TURN_ADD2) && defined(FFXI_HOOK_FRAME_WIND)
#define HAVE_STEPS 1
extern GuestFn rt_hook_frame_turn_sub1, rt_hook_frame_turn_add1,
	rt_hook_frame_turn_sub2, rt_hook_frame_turn_add2, rt_hook_frame_wind;

/*
 * A fixed step a drawn frame: the character preview's turn (fsub or fadd
 * of the angle) and cloth wind's gust (fsub). Before the instruction, with
 * its constant at the instruction plus 2: the step becomes k times the
 * frame's delta.
 */
static void step(Guest *g, uint32_t at, double sign)
{
	if (g_on && g_mode == MODE_SPLIT)
		ST(0) += sign * rdf32(rd32(at + 2)) * (1.0 - g_dt);
}

static void frame_turn_sub1(Guest *g)
{
	step(g, FFXI_HOOK_FRAME_TURN_SUB1, 1.0);
}
static void frame_turn_add1(Guest *g)
{
	step(g, FFXI_HOOK_FRAME_TURN_ADD1, -1.0);
}
static void frame_turn_sub2(Guest *g)
{
	step(g, FFXI_HOOK_FRAME_TURN_SUB2, 1.0);
}
static void frame_turn_add2(Guest *g)
{
	step(g, FFXI_HOOK_FRAME_TURN_ADD2, -1.0);
}
static void frame_wind(Guest *g)
{
	step(g, FFXI_HOOK_FRAME_WIND, 1.0);
}
#endif

int frame_supported(void)
{
#if HAVE_FRAME
	return 1;
#else
	return 0;
#endif
}

void frame_setup(void)
{
	const char *s = getenv("FFXI_FPS_LIMIT");
	long n = s ? strtol(s, NULL, 10) : 0;
	g_env_limit = n > 0 && n <= 1000 ? (uint32_t)n : 0;
	s = getenv("FFXI_FRAMELOG");
	g_log = s ? atoi(s) : 0;
	s = getenv("FFXI_FRAME_MODE");
	g_mode = !s		     ? MODE_SPLIT :
		 !strcmp(s, "float") ? MODE_FLOAT :
		 !strcmp(s, "whole") ? MODE_WHOLE :
		 !strcmp(s, "orig")  ? MODE_ORIG :
				       MODE_SPLIT;
	for (s = getenv("FFXI_FRAME_FLIP"); s && *s && g_nflip < 64;) {
		char *end;
		unsigned long a = strtoul(s, &end, 16);
		if (end == s)
			break;
		g_flip[g_nflip++] = (uint32_t)a;
		s = *end ? end + 1 : end;
	}
#if defined(FFXI_WRAP_FRAME_NET_WAIT)
	rt_wrap_frame_net_wait = frame_net_wait;
#elif HAVE_FRAME
	rt_log("[recomp] frame: build %s has no wait-for-the-server site (tools/version/frame_sites.py); an uncapped zone change "
	       "can time out (FFXI-3001)\n",
	       FFXI_BUILD);
#endif
#if HAVE_FRAME
	rt_hook_frame_pace = frame_pace;
	rt_hook_frame_ease = frame_ease;
	rt_hook_frame_cam1 = frame_cam1, rt_hook_frame_cam2 = frame_cam2;
	rt_hook_frame_cam3 = frame_cam3, rt_hook_frame_cam4 = frame_cam4;
	rt_hook_frame_cam_tick = frame_cam_tick,
	rt_hook_frame_cam_swing = frame_cam_swing;
	rt_hook_frame_cam_wait = frame_cam_wait;
	rt_hook_frame_look1 = frame_look1, rt_hook_frame_look2 = frame_look2;
	rt_wrap_frame_dt = frame_dt;
	rt_wrap_frame_dt2 = frame_dt2;
	rt_wrap_frame_count = frame_count;
	rt_wrap_frame_yield = frame_yield;
	rt_wrap_frame_net = frame_net;
#if HAVE_GATES
	rt_hook_frame_gate1 = rt_hook_frame_gate2 = rt_hook_frame_gate3 =
		frame_gate;
	rt_hook_frame_gate4 = rt_hook_frame_gate5 = rt_hook_frame_gate6 =
		frame_gate;
	rt_hook_frame_gate7 = frame_gate;
	rt_hook_frame_gate_back = frame_gate_back;
#endif
#if HAVE_REMOTE
	rt_hook_frame_remote1 = rt_hook_frame_remote2 = frame_remote;
#endif
#if HAVE_BLENDS
	rt_hook_frame_blend1 = frame_blend1,
	rt_hook_frame_blend2 = frame_blend2;
	rt_hook_frame_blend3 = frame_blend3;
	rt_hook_frame_ema_keep = frame_ema_keep;
	rt_hook_frame_ema_take = frame_ema_take;
#endif
#if HAVE_TICKS
	rt_hook_frame_tick_mount = frame_tick_mount;
	rt_hook_frame_tick_caret = frame_tick_eax;
	rt_hook_frame_tick_menu1 = rt_hook_frame_tick_menu2 = frame_tick_eax;
	rt_hook_frame_tick_menu4 = frame_tick_eax;
	rt_hook_frame_tick_emote = frame_tick_ecx;
	rt_hook_frame_tick_net = frame_tick_esi;
	rt_hook_frame_tick_menu3 = frame_tick_mem;
#endif
#if HAVE_QUIT
	rt_hook_frame_quit1 = frame_quit1, rt_hook_frame_quit2 = frame_quit2;
#endif
#if HAVE_POLLS
	rt_hook_frame_poll1 = rt_hook_frame_poll2 = frame_poll;
#endif
#if HAVE_STEPS
	rt_hook_frame_turn_sub1 = frame_turn_sub1;
	rt_hook_frame_turn_add1 = frame_turn_add1;
	rt_hook_frame_turn_sub2 = frame_turn_sub2;
	rt_hook_frame_turn_add2 = frame_turn_add2;
	rt_hook_frame_wind = frame_wind;
#endif
#if HAVE_LOOPS
	rt_hook_frame_kmul1 = frame_kmul1, rt_hook_frame_kmul2 = frame_kmul2;
	rt_hook_frame_kmul3 = frame_kmul3;
	rt_hook_frame_karg1 = rt_hook_frame_karg2 = rt_hook_frame_karg3 =
		frame_karg;
	rt_hook_frame_karg4 = rt_hook_frame_karg5 = frame_karg;
	rt_hook_frame_kst = frame_kst;
	rt_hook_frame_klerp = frame_klerp;
	rt_hook_frame_vcount1 = rt_hook_frame_vcount2 = frame_vcount;
	rt_hook_frame_vstep1 = rt_hook_frame_vstep2 = frame_vstep;
#endif
#else
	rt_log("[recomp] frame: build %s has no frame delta sites (tools/version/frame_sites.py); uncapped runs as the game does\n",
	       FFXI_BUILD);
#endif
}

void frame_motion(float pos[3], float cam[6])
{
	int32_t pi = xi_game_player_index();
	/*
	 * The scene: Modern's DISP_SCENE, the global the delta getters read
	 * too. 0 in a build without all of Modern's sites.
	 */
	uint32_t e = pi >= 0 ? xi_game_entity((uint32_t)pi) : 0,
		 game = FFXI_MODERN_DISP_SCENE ? rd32(FFXI_MODERN_DISP_SCENE) :
						 0,
		 c = game ? rd32(game + 0x50) : 0;
	memset(pos, 0, 3 * sizeof(*pos));
	memset(cam, 0, 6 * sizeof(*cam));
	if (e)
		xi_game_rd(e + 4, pos, 3 * sizeof(*pos));
	if (c)
		xi_game_rd(c + 0x44, cam, 6 * sizeof(*cam));
}

/*
 * FFXI_MOTIONLOG=<file> (debugging) writes a line a frame: the time, the
 * delta, the player's position and the camera's eye. Use it to measure how
 * evenly things move from frame to frame.
 */
static void motion_log(void)
{
	static FILE *f;
	static int init;
	if (!init) {
		init = 1;
		const char *p = getenv("FFXI_MOTIONLOG");
		if (p)
			f = fopen(p, "w");
	}
	if (!f)
		return;
	float p[3], c[6];

	frame_motion(p, c);
	fprintf(f,
		"%llu %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %u\n",
		(unsigned long long)rt_monotonic_ns(), g_on ? g_dt : 0.0, p[0],
		p[1], p[2], c[0], c[1], c[2], c[3], c[4], c[5], g_whole);
	fflush(f);
}

void frame_present(int uncapped, int menus30, uint32_t limit, int unpaced)
{
	motion_log();
	g_menus30 = menus30, g_unpaced = unpaced;
	if ((g_env_limit ? g_env_limit : limit) != g_limit)
		g_limit = g_env_limit ? g_env_limit : limit, g_next = 0;
#if HAVE_FRAME
	if (uncapped != g_on) {
		g_on = uncapped;
		g_last = 0, g_carry = 0, g_whole = 0, g_dt = 1.0, g_next = 0,
		g_dt_sum = 0;
		g_net_due = 0,
		g_net_ms =
			0; /* (a tick held back then would give the next uncapped stretch its milliseconds) */
		rt_log("[recomp] frame: %s\n",
		       g_on ? "uncapped, the world at the wall clock's speed" :
			      "the game's own pacing");
	}
#endif
	if (!g_on || !g_limit)
		return;
	uint64_t period = 1000000000ull / g_limit, now = rt_monotonic_ns();
	uint64_t start = now;

	if (!g_next || now > g_next + period) {
		g_next =
			now; /* late by a whole frame: start again from now, not catch up */
		frametrace_limiter(0, 0, 1);
	} else if (g_next > now) {
		/* drop the guest lock like the game's Sleep: network runs */
		int held = gt_holds();
		if (held)
			gt_unlock();
		while (g_next >
		       now + 2000000ull) /* sleep to within 2 ms, then spin the rest */
		{
			plat_sleep_ms((uint32_t)((g_next - now) / 1000000ull) -
				      1);
			now = rt_monotonic_ns();
		}
		uint64_t woke = now;

		while ((now = rt_monotonic_ns()) < g_next)
			;
		if (held)
			gt_lock();
		frametrace_limiter(rt_monotonic_ns() - start,
				   (int64_t)(woke - g_next), 0);
	} else
		frametrace_limiter(0, (int64_t)(now - g_next), 0);
	g_next += period;
}
