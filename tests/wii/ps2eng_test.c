/* host/ps2eng.h's decisions, run on the host. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "ps2eng.h"

static int g_pass, g_fail;

#define CHECK(c)                                                        \
	do {                                                            \
		if (c)                                                  \
			g_pass++;                                       \
		else {                                                  \
			g_fail++;                                       \
			fprintf(stderr, "%s:%d: FAILED %s\n", __FILE__, \
				__LINE__, #c);                          \
		}                                                       \
	} while (0)

/* Pose only drawn actors. */
static struct Ps2PoseIn pose_base(void)
{
	struct Ps2PoseIn in;

	memset(&in, 0, sizeof(in));
	in.actor = 0x2000;
	in.player = 0x1000;
	in.target = 0x3000;
	in.player_known = 1;
	in.posed = 1;
	in.near2 = 30.0f * 30.0f;
	in.dist2 = 100.0f * 100.0f;
	return in;
}

static void test_pose(void)
{
	struct Ps2PoseIn in = pose_base();

	CHECK(ps2_pose_keep(&in) ==
	      PS2_POSE_SKIP); /* far, posed, nobody's: skipped */
	in = pose_base();
	in.event = 1;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_EVENT);
	in = pose_base();
	in.player_known = 0;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_UNKNOWN);
	in = pose_base();
	in.actor = in.player;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_PLAYER);
	in = pose_base();
	in.actor = in.target;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_TARGET);
	/* no target: 0 matches no actor */
	in = pose_base();
	in.target = 0;
	in.actor = 0x2000;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_SKIP);
	in = pose_base();
	in.attached = 1;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_EFFECTS);
	in = pose_base();
	in.posed = 0;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_UNPOSED);
	in = pose_base();
	in.dist2 = 29.0f * 29.0f;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_NEAR);
	/* At the edge: kept. Footsteps test < 900 strictly. */
	in = pose_base();
	in.dist2 = 900.0f;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_NEAR);
	/* no camera: kept */
	in = pose_base();
	in.dist2 = NAN;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_NEAR);
	/* no near rule */
	in = pose_base();
	in.near2 = 0.0f;
	in.dist2 = 1.0f;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_SKIP);
	/* the order: the player before effects, effects before near */
	in = pose_base();
	in.actor = in.player;
	in.attached = 1;
	in.dist2 = 1.0f;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_PLAYER);
	in = pose_base();
	in.attached = 1;
	in.dist2 = 1.0f;
	CHECK(ps2_pose_keep(&in) == PS2_POSE_EFFECTS);
	for (int r = 0; r < PS2_POSE_REASONS; ++r)
		CHECK(strcmp(ps2_pose_reason(r), "?") != 0);
	CHECK(strcmp(ps2_pose_reason(PS2_POSE_REASONS), "?") == 0);
}

/* The pressure, and effect density by load. */
static int near_(float a, float b)
{
	return fabsf(a - b) < 1e-2f;
}

static void test_pressure(void)
{
	struct Ps2Pressure p;

	ps2_pressure_init(&p, 50, 150, 100, 400);
	ps2_pressure_frame(&p, 1000, 0, 0);
	CHECK(p.level == 0.0f && !p.alert); /* the first frame: no time yet */
	for (int i = 1; i <= 100; ++i) /* 30 fps */
		ps2_pressure_frame(&p, 1000 + 33u * i, 0, 0);
	CHECK(near_(p.frame_ms, 33.0f) && p.level == 0.0f && !p.alert);
	for (int i = 1; i <= 100; ++i) /* 10 fps: half way */
		ps2_pressure_frame(&p, 4300 + 100u * i, 0, 0);
	CHECK(near_(p.frame_ms, 100.0f) && near_(p.level, 0.5f) && !p.alert);
	uint64_t t = 14300;

	for (int i = 1; i <= 100;
	     ++i) /* 2 fps, the crowd: full, alert (neck 9 is 150 ms) */
		ps2_pressure_frame(&p, t += 500, 0, 0);
	CHECK(near_(p.level, 1.0f) && p.alert);
	/*
	 * a loading screen's 30 s frame counts as 2 s, and the average comes
	 * back down
	 */
	ps2_pressure_frame(&p, t += 30000, 0, 0);
	CHECK(p.frame_ms < 700.0f);
	for (int i = 1; i <= 200; ++i)
		ps2_pressure_frame(&p, t += 20, 0, 0);
	CHECK(p.level == 0.0f && !p.alert);
	/* the averaging: one slow frame among fast ones is not an alert */
	ps2_pressure_frame(&p, t += 400, 0, 0);
	CHECK(!p.alert);
	for (int i = 1; i <= 50; ++i)
		ps2_pressure_frame(&p, t += 20, 0, 0);

	/*
	 * the pager: 250 ms of faults a second is half way, 400 alerts, fast
	 * frames or not
	 */
	uint32_t ms = 1000;

	ps2_pressure_frame(&p, t += 20, 1, ms);
	CHECK(!p.have_rate);
	for (int i = 1; i <= 50; ++i)
		ps2_pressure_frame(&p, t += 20, 1,
				   ms += 5); /* 5 ms a 20 ms frame: 250 ms/s */
	CHECK(p.have_rate && near_(p.fault_rate, 250.0f) &&
	      near_(p.level, 0.5f) && !p.alert);
	for (int i = 1; i <= 100; ++i)
		ps2_pressure_frame(&p, t += 20, 1, ms += 9); /* 450 ms/s */
	CHECK(p.level == 1.0f && p.alert);
	for (int i = 1; i <= 100; ++i)
		ps2_pressure_frame(&p, t += 20, 1, ms); /* none */
	CHECK(p.fault_rate == 0.0f && p.level == 0.0f && !p.alert);
	/* the counter wraps */
	ms = 0xfffffff0u;
	for (int i = 1; i <= 100; ++i)
		ps2_pressure_frame(&p, t += 20, 1, ms += 2);
	CHECK(near_(p.fault_rate, 100.0f) && p.level == 0.0f);
	/* the clock going back starts a new window, no rate from it */
	ps2_pressure_frame(&p, t - 5000, 1, ms);
	CHECK(near_(p.fault_rate, 100.0f));

	CHECK(ps2_ramp(10, 50, 150) == 0.0f && ps2_ramp(150, 50, 150) == 1.0f &&
	      ps2_ramp(NAN, 50, 150) == 0.0f);
	CHECK(ps2_ramp(60, 50, 50) == 1.0f); /* room = slow: a step */
}

static void test_fx(void)
{
	CHECK(near_(ps2_fx_factor(0.0f, 0.3f), 1.0f));
	CHECK(near_(ps2_fx_factor(1.0f, 0.3f), 0.3f));
	CHECK(near_(ps2_fx_factor(0.5f, 0.3f), 0.65f));
	CHECK(near_(ps2_fx_factor(2.0f, 0.3f), 0.3f) &&
	      near_(ps2_fx_factor(-1.0f, 0.3f), 1.0f));
	CHECK(near_(ps2_fx_factor(1.0f, 1.0f),
		    1.0f)); /* FFXI_PS2_FXMIN=1: never scaled */
	/*
	 * a floor of 0 would be "effects off" (three draw paths skip a factor
	 * of exactly 0.0): held at PS2_FX_MIN_FLOOR
	 */
	CHECK(near_(ps2_fx_factor(1.0f, 0.0f), PS2_FX_MIN_FLOOR) &&
	      ps2_fx_factor(1.0f, 0.0f) > 0.0f);
	CHECK(near_(ps2_fx_factor(1.0f, -3.0f), PS2_FX_MIN_FLOOR) &&
	      near_(ps2_fx_factor(1.0f, 7.0f), 1.0f));
}

/* The magic skip. */
static struct Ps2MagicIn magic_base(void)
{
	struct Ps2MagicIn in;

	memset(&in, 0, sizeof(in));
	in.alert = 1;
	in.player_id = 0x01000123;
	in.have_result = 1;
	in.caster_id = 0x01000456;
	in.kind = 4; /* magic */
	in.targets = 2;
	in.target_id[0] = 0x0100a001;
	in.target_id[1] = 0x0100a002;
	return in;
}

static void test_magic(void)
{
	struct Ps2MagicIn in = magic_base();

	CHECK(ps2_magic_decide(&in) ==
	      PS2_MAGIC_SKIP); /* another's spell on others, under alert */
	in = magic_base();
	in.alert = 0;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_CALM);
	in = magic_base();
	in.player_id = 0;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_UNKNOWN);
	in = magic_base();
	in.have_result = 0;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_UNKNOWN);
	in = magic_base();
	in.caster_is_player = 1;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_CASTER);
	in = magic_base();
	in.caster_id = in.player_id;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_CASTER);
	in = magic_base();
	in.target_id[1] = in.player_id;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_TARGET);
	in = magic_base();
	in.targets = 64;
	in.target_id[63] = in.player_id;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_TARGET);
	/* past the count: not a target */
	in = magic_base();
	in.targets = 1;
	in.target_id[1] = in.player_id;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_SKIP);
	/* The count is held to the array. */
	in = magic_base();
	in.targets = 1000;
	in.target_id[63] = 7;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_SKIP);
	/* no targets */
	in = magic_base();
	in.targets = 0;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_SKIP);
	for (uint32_t k = 0; k < 0x20; ++k) {
		in = magic_base();
		in.kind = k;
		int tech = k == 3 || k == 0xe || k == 0xf;

		CHECK(ps2_magic_decide(&in) ==
		      (tech ? PS2_MAGIC_TECH : PS2_MAGIC_SKIP));
	}
	/* the player's own: never skipped, whatever the kind or the alert */
	in = magic_base();
	in.caster_is_player = 1;
	in.kind = 3;
	CHECK(ps2_magic_decide(&in) == PS2_MAGIC_CASTER);
	for (int r = 0; r < PS2_MAGIC_REASONS; ++r)
		CHECK(strcmp(ps2_magic_reason(r), "?") != 0);
}

/* Effects in a fixed budget. */
/*
 * A toy effects' heap with room for cap elements, each living life_ms.
 * spawns_per_frame spawns a frame, one element each. With the budget on a
 * refused spawn makes none. Returns the fallbacks; *made counts elements.
 */
static unsigned int budget_sim(int on, int cap, int spawns_per_frame,
			       uint64_t life_ms, unsigned int frames,
			       unsigned int *made, unsigned int *refused)
{
	enum { MAXLIVE = 100000 };
	static uint64_t dies[MAXLIVE];
	static int in_heap[MAXLIVE];
	int live = 0, used = 0;
	unsigned int fell = 0;
	struct Ps2FxBudget b = { 500, 0, 0 };
	*made = *refused = 0;
	for (unsigned int f = 0; f < frames; ++f) {
		uint64_t now = 1000 + 33ull * f;

		for (int i = 0; i < live;) /* the dead go */
			if (dies[i] <= now) {
				used -= in_heap[i];
				dies[i] = dies[live - 1];
				in_heap[i] = in_heap[live - 1];
				live--;
			} else
				++i;
		for (int k = 0; k < spawns_per_frame; ++k) {
			if (on && !ps2_fxbudget_spawn(&b, now)) {
				(*refused)++;
				continue;
			}
			int in = used < cap;

			used += in;
			fell += !in;
			if (live < MAXLIVE) {
				dies[live] = now + life_ms;
				in_heap[live] = in;
				live++;
			}
			(*made)++;
			if (on)
				ps2_fxbudget_alloc(&b, in, now);
		}
	}
	return fell;
}

static void test_budget(void)
{
	struct Ps2FxBudget b = { 500, 0, 0 };

	CHECK(ps2_fxbudget_spawn(&b, 100)); /* room */
	ps2_fxbudget_alloc(&b, 1, 100);
	CHECK(!b.full && ps2_fxbudget_spawn(&b, 101));
	ps2_fxbudget_alloc(&b, 0, 200); /* a fallback: full */
	CHECK(b.full && !ps2_fxbudget_spawn(&b, 201) &&
	      !ps2_fxbudget_spawn(&b, 699));
	CHECK(ps2_fxbudget_spawn(&b, 700)); /* the probe */
	CHECK(!ps2_fxbudget_spawn(&b, 701)); /* one a probe interval */
	/* The probe fell back too: still full, the next a whole interval on. */
	ps2_fxbudget_alloc(&b, 0, 702);
	CHECK(b.full && !ps2_fxbudget_spawn(&b, 1199) &&
	      ps2_fxbudget_spawn(&b, 1200));
	ps2_fxbudget_alloc(&b, 1, 1201); /* it landed: room again */
	CHECK(!b.full && ps2_fxbudget_spawn(&b, 1202) &&
	      ps2_fxbudget_spawn(&b, 1203));
	/*
	 * a fallback from a call never refused (a one-shot's) while full does
	 * not move the probe
	 */
	ps2_fxbudget_alloc(&b, 0, 2000);
	ps2_fxbudget_alloc(&b, 0, 2400);
	CHECK(ps2_fxbudget_spawn(&b, 2500));

	/*
	 * the toy heap: 1,000 elements of room, 60 spawns a frame living 1 s
	 * (2,000 wanted at once)
	 */
	unsigned int made_off, made_on, ref_off, ref_on;
	unsigned int fell_off =
		budget_sim(0, 1000, 60, 1000, 3000, &made_off, &ref_off);
	unsigned int fell_on =
		budget_sim(1, 1000, 60, 1000, 3000, &made_on, &ref_on);
	printf("  budget toy: off %u made, %u fell back; on %u made, %u fell back, %u refused\n",
	       made_off, fell_off, made_on, fell_on, ref_on);
	CHECK(fell_off > 50000 && ref_off == 0);
	CHECK(fell_on <=
	      1 + 3000u * 33 / 500); /* at most the first and one a probe */
	CHECK(made_on >
	      2900 * 30 / 2); /* the heap stays about full: not starved */
	/* within the room, nothing is refused */
	unsigned int fell_fit =
		budget_sim(1, 1000, 10, 1000, 3000, &made_on, &ref_on);
	CHECK(fell_fit == 0 && ref_on == 0 && made_on == 30000);
}

/* Time-sliced opens. */
static struct Ps2Opens opens_base(int budget)
{
	struct Ps2Opens o;

	memset(&o, 0, sizeof(o));
	o.budget = budget;
	o.max_wait_ms = 1000;
	o.backlog = 8;
	o.busy = 16;
	return o;
}

static const struct Ps2OpenIn OPEN_PLAIN = {
	0, 0, 2, 0
}; /* no hold, no event, 2 loads under way */

static int opens_allow(struct Ps2Opens *o, uint32_t task, uint64_t now)
{
	return ps2_opens_allow(o, task, now, &OPEN_PLAIN);
}

/*
 * The game's load tasks as its per-frame task function runs them. A task
 * starts only while the counter is 16 or under, and raises it at once. A
 * read takes read_frames frames, then the gate decides. An open ends the
 * task and lowers the counter. Returns the frames to load them all.
 * *longest is the longest load from its start, in frames. *stalled counts
 * frames in which a queued load could not start.
 */
static int opens_game(struct Ps2Opens *o, int loads, int read_frames,
		      uint64_t frame_ms, int *longest, int *stalled,
		      unsigned int *reasons)
{
	enum { MAX = 64 };
	int started[MAX], state[MAX], at[MAX];
	int queued = loads, live = 0, frames = 0, next = 0, done = 0;
	uint64_t now = 0;
	*longest = 0, *stalled = 0;
	for (int i = 0; i < MAX; ++i)
		state[i] = -1;
	while (done < loads && frames < 10000) {
		ps2_opens_frame(o);
		int refused = 0;
		/*
		 * the frame's tasks, oldest first: each running task, then the
		 * new ones (one per load wanting to start)
		 */
		for (int i = 0; i < next; ++i) {
			if (state[i] == 1 && frames - at[i] >= read_frames)
				state[i] = 2;
			if (state[i] == 2) {
				struct Ps2OpenIn in = { 0, 0, live, 0 };
				int r = ps2_opens_allow(
					o, 0x1000u + (uint32_t)i * 0x50u, now,
					&in);
				if (reasons)
					reasons[r]++;
				if (r != PS2_OPEN_WAIT) {
					state[i] = -2;
					live--;
					done++;
					int took = frames - started[i];
					*longest = took > *longest ? took :
								     *longest;
				}
			}
		}
		while (queued && next < MAX) {
			if (live > 0x10) {
				refused = 1;
				break;
			}
			live++;
			queued--;
			started[next] = frames;
			at[next] = frames;
			state[next] = 1;
			next++;
		}
		*stalled += refused;
		now += frame_ms;
		frames++;
	}
	return done == loads ? frames : -1;
}

static void test_opens(void)
{
	struct Ps2Opens o = opens_base(1);

	ps2_opens_frame(&o);
	CHECK(opens_allow(&o, 0x100, 0) == PS2_OPEN_NOW);
	CHECK(opens_allow(&o, 0x200, 0) == PS2_OPEN_WAIT);
	CHECK(opens_allow(&o, 0x300, 0) == PS2_OPEN_WAIT);
	CHECK(opens_allow(&o, 0x200, 10) ==
	      PS2_OPEN_WAIT); /* asked again in the frame: still waits */
	CHECK(o.waited == 3 && o.tasks == 2); /* three deferrals, two tasks */
	ps2_opens_frame(&o);
	CHECK(o.waited_last == 3 && o.waited == 0 && o.opened == 0);
	CHECK(opens_allow(&o, 0x200, 33) ==
	      PS2_OPEN_NOW); /* the next frame: one more */
	CHECK(opens_allow(&o, 0x300, 33) == PS2_OPEN_WAIT);
	CHECK(o.longest_ms == 33 && o.tasks == 2);
	/* waited max_wait_ms: through, past the budget */
	CHECK(opens_allow(&o, 0x300, 1000) == PS2_OPEN_WAITED && o.opened == 2);
	CHECK(o.longest_ms == 1000);
	/* its entry is gone: a new wait starts afresh */
	CHECK(opens_allow(&o, 0x300, 1001) == PS2_OPEN_WAIT && o.tasks == 3);
	/* a forgotten task (cancelled while it waited) leaves no entry */
	ps2_opens_forget(&o, 0x300, 1002);
	for (int i = 0; i < PS2_OPENS_WAITING; ++i)
		CHECK(o.w[i].task != 0x300);
	/* the hold, an event, no gate; the hold first */
	struct Ps2OpenIn hold = { 1, 1, 2, 0 }, event = { 0, 1, 2, 0 };

	CHECK(ps2_opens_allow(&o, 0x400, 1001, &hold) == PS2_OPEN_HOLD);
	CHECK(ps2_opens_allow(&o, 0x500, 1001, &event) == PS2_OPEN_EVENT);
	o = opens_base(0);
	CHECK(opens_allow(&o, 0x100, 0) == PS2_OPEN_OFF &&
	      opens_allow(&o, 0x200, 0) == PS2_OPEN_OFF);
	/*
	 * busy: the game's counter at 16 or more (one more task and state 0
	 * starts none), every one opens
	 */
	o = opens_base(1);
	opens_allow(&o, 0x100, 0);
	struct Ps2OpenIn busy = { 0, 0, 16, 0 }, under = { 0, 0, 15, 0 },
			 unknown = { 0, 0, -1, 0 };
	CHECK(ps2_opens_allow(&o, 0x200, 0, &busy) == PS2_OPEN_BUSY &&
	      ps2_opens_allow(&o, 0x300, 0, &busy) == PS2_OPEN_BUSY);
	CHECK(ps2_opens_allow(&o, 0x400, 0, &under) == PS2_OPEN_WAIT &&
	      ps2_opens_allow(&o, 0x500, 0, &unknown) == PS2_OPEN_WAIT);
	o.busy = 0;
	CHECK(ps2_opens_allow(&o, 0x600, 0, &busy) ==
	      PS2_OPEN_WAIT); /* FFXI_PS2_OPENS_BUSY=0: no such rule */
	/* the backlog: 8 waited last frame, every one opens this frame */
	o = opens_base(1);
	for (uint32_t t = 1; t <= 9; ++t)
		opens_allow(&o, t * 16, 0);
	CHECK(o.waited == 8);
	ps2_opens_frame(&o);
	for (uint32_t t = 2; t <= 9; ++t)
		CHECK(opens_allow(&o, t * 16, 33) == PS2_OPEN_BACKLOG);
	o = opens_base(1);
	for (uint32_t t = 1; t <= 8; ++t) /* 7 waited: the gate stays */
		opens_allow(&o, t * 16, 0);
	ps2_opens_frame(&o);
	CHECK(opens_allow(&o, 2 * 16, 33) == PS2_OPEN_NOW &&
	      opens_allow(&o, 3 * 16, 33) == PS2_OPEN_WAIT);
	/* the table full: through */
	o = opens_base(1);
	o.backlog = 0;
	opens_allow(&o, 1, 0);
	for (uint32_t t = 2; t < 2 + PS2_OPENS_WAITING; ++t)
		CHECK(opens_allow(&o, t, 0) == PS2_OPEN_WAIT);
	CHECK(opens_allow(&o, 0x9999, 0) == PS2_OPEN_FULL);
	/*
	 * entries of tasks that went away free themselves after 10 waits (and a
	 * second)
	 */
	ps2_opens_frame(&o);
	ps2_opens_frame(&o);
	CHECK(opens_allow(&o, 0x7777, 5000) == PS2_OPEN_NOW);
	CHECK(opens_allow(&o, 0x8888, 5000) == PS2_OPEN_FULL);
	CHECK(opens_allow(&o, 0x8888, 11001) == PS2_OPEN_WAIT);
	/*
	 * the memory alert: one open a frame even with the gate off, and the
	 * hold, events, busy and the backlog let nothing through
	 */
	struct Ps2OpenIn alert = { 1, 1, 16, 1 };

	o = opens_base(0);
	CHECK(ps2_opens_allow(&o, 0x100, 0, &alert) == PS2_OPEN_NOW);
	CHECK(ps2_opens_allow(&o, 0x200, 0, &alert) == PS2_OPEN_WAIT);
	o.waited_last = 9;
	CHECK(ps2_opens_allow(&o, 0x300, 0, &alert) == PS2_OPEN_WAIT);
	ps2_opens_frame(&o);
	CHECK(ps2_opens_allow(&o, 0x200, 0, &alert) == PS2_OPEN_NOW);

	/*
	 * a burst at 30 fps: 6 reads done in one frame open one a frame over 6
	 * frames (under the backlog of 8)
	 */
	o = opens_base(1);
	int pending[40], left = 6, frames = 0, most = 0;

	for (int i = 0; i < 40; ++i)
		pending[i] = i < 6;
	uint64_t now = 0;

	while (left && frames < 1000) {
		ps2_opens_frame(&o);
		int opened = 0;

		for (int i = 0; i < 40; ++i)
			if (pending[i] &&
			    opens_allow(&o, 0x1000u + (uint32_t)i * 0x50u,
					now) != PS2_OPEN_WAIT) {
				pending[i] = 0;
				left--;
				opened++;
			}
		most = opened > most ? opened : most;
		now += 33;
		frames++;
	}
	CHECK(!left && frames == 6 && most == 1 && o.longest_ms == 5 * 33);
	/*
	 * the same burst at 2 fps: the wait cap opens the rest the third frame
	 * (1000 ms)
	 */
	o = opens_base(1);
	left = 6;
	frames = 0;
	now = 0;
	for (int i = 0; i < 40; ++i)
		pending[i] = i < 6;
	while (left && frames < 1000) {
		ps2_opens_frame(&o);
		for (int i = 0; i < 40; ++i)
			if (pending[i] &&
			    opens_allow(&o, 0x1000u + (uint32_t)i * 0x50u,
					now) != PS2_OPEN_WAIT) {
				pending[i] = 0;
				left--;
			}
		now += 500;
		frames++;
	}
	CHECK(!left && frames == 3);

	/*
	 * The game's cap (the behaviour review): 40 loads queued, at most 17
	 * tasks live, reads of 2 frames, 30 fps. Without the backlog and busy
	 * rules the deferred tasks hold the 17 slots and state 0 refuses new
	 * loads; with them the gate gives way before the game's cap stops
	 * loading.
	 */
	unsigned int why[PS2_OPEN_REASONS];
	int longest, stalled;

	o = opens_base(0);
	int f_pc = opens_game(&o, 40, 2, 33, &longest, &stalled, NULL);
	int stalled_pc = stalled;

	o = opens_base(1);
	o.backlog = 0;
	o.busy = 0;
	int f_bare = opens_game(&o, 40, 2, 33, &longest, &stalled, NULL);
	int stalled_bare = stalled, longest_bare = longest;

	memset(why, 0, sizeof(why));
	o = opens_base(1);
	int f_rules = opens_game(&o, 40, 2, 33, &longest, &stalled, why);

	printf("  opens toy (the game's 17 tasks, 40 loads, 2-frame reads, 30 fps): the PC %d frames (%d stalled), one a\n"
	       "  frame with no rules %d frames (%d stalled, a load %d frames at most), with backlog 8 and busy 16 %d frames\n"
	       "  (%d stalled, %d at most; opened now %u, backlog %u, busy %u, waited %u)\n",
	       f_pc, stalled_pc, f_bare, stalled_bare, longest_bare, f_rules,
	       stalled, longest, why[PS2_OPEN_NOW], why[PS2_OPEN_BACKLOG],
	       why[PS2_OPEN_BUSY], why[PS2_OPEN_WAITED]);
	CHECK(f_pc > 0 && f_bare > 0 && f_rules > 0);
	CHECK(stalled_bare >
	      stalled); /* the finding: deferred tasks stop new loads */
	CHECK(f_rules < f_bare); /* and the rules give way */
	CHECK(why[PS2_OPEN_BACKLOG] + why[PS2_OPEN_BUSY] > 0 &&
	      why[PS2_OPEN_FULL] == 0);
	/*
	 * the PS2's 32 can never be reached here: with the game's cap no more
	 * than 17 tasks are ever told to wait
	 */
	o = opens_base(1);
	o.backlog = 0;
	o.busy = 0;
	memset(why, 0, sizeof(why));
	opens_game(&o, 64, 2, 33, &longest, &stalled, why);
	CHECK(why[PS2_OPEN_FULL] == 0);
	for (int r = 0; r < PS2_OPEN_REASONS; ++r)
		CHECK(strcmp(ps2_open_reason(r), "?") != 0);
}

int main(void)
{
	test_pose();
	test_pressure();
	test_fx();
	test_magic();
	test_budget();
	test_opens();
	printf("ps2eng-test: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
