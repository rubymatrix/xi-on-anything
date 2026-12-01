/*
 * Checks host/levers.h on the host: the FFXI_LEVERS and FFXI_LEVER_AB parsers,
 * the registry's names and patterns, the A/B's schedule, a window's figures
 * and line, and the nearest-first order.
 *
 * Build it with -Ihost -Iruntime/portable/gfx -lm and run it with
 * [--log run.txt].
 *
 * With --log it simulates a run through the real schedule and writes it as
 * the game would log it, for tests/lever_ab_test.py: three scenes in turn
 * with drift and noise, and arms with known effects (fast -10%, crowd -25% in
 * the crowd only, null, broken, verts, sticky with an after-effect, stally
 * with a 3 s load frame in 40% of its windows).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "levers.h"
#include "gx_crowd.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

static void test_settings(void)
{
	struct LvSetting s[8];
	char err[160];
	int n = lv_parse_settings(
		"chars=15, nearfirst,cfg62=25 gx.shadowsize=128", s, 8, err,
		sizeof(err));
	check(n == 4, "settings: four, ',' and ' ' between");
	check(n == 4 && !strcmp(s[0].name, "chars") && !strcmp(s[0].val, "15"),
	      "settings: name and value");
	check(n == 4 && !strcmp(s[1].name, "nearfirst") && !s[1].val[0],
	      "settings: a bare name");
	check(n == 4 && !strcmp(s[3].name, "gx.shadowsize") &&
		      !strcmp(s[3].val, "128"),
	      "settings: a dotted name");
	check(lv_parse_settings("=1", s, 8, err, sizeof(err)) < 0 && err[0],
	      "settings: no name refused, said why");
	check(lv_parse_settings("a,b,c", s, 2, err, sizeof(err)) < 0,
	      "settings: more than max refused");
	check(lv_parse_settings("", s, 8, err, sizeof(err)) == 0,
	      "settings: none");
	double v;

	check(lv_value("on", &v) && v == 1 && lv_value("off", &v) && v == 0 &&
		      lv_value("0.7", &v) && v == 0.7 && lv_value("-1", &v) &&
		      v == -1,
	      "values: on/off and numbers");
	check(!lv_value("x", &v) && !lv_value("1x", &v) && !lv_value("", &v),
	      "values: not numbers refused");
}

static void test_ab_parse(void)
{
	struct LvAbSpec s;
	char err[160];
	int r = lv_ab_parse(
		"pose,chars=15,cfg62=10:25+drawk=0.7;period=6;settle=4;settlef=5;all=1;order=rr;seed=7;cycles=3",
		&s, err, sizeof(err));
	check(r == 0, "ab: parses");
	check(s.narms == 3, "ab: three arms");
	check(s.arm[0].n == 1 && !s.arm[0].m[0].has_on &&
		      !s.arm[0].m[0].has_off,
	      "ab: a bare lever has neither value");
	check(s.arm[1].m[0].has_on && s.arm[1].m[0].on == 15 &&
		      !s.arm[1].m[0].has_off,
	      "ab: name=<on>");
	check(s.arm[2].n == 2 && s.arm[2].m[0].has_off &&
		      s.arm[2].m[0].off == 10 && s.arm[2].m[0].on == 25 &&
		      s.arm[2].m[1].on == 0.7,
	      "ab: an arm of two, <off>:<on>");
	check(!strcmp(s.arm[2].label, "cfg62+drawk"), "ab: the arm's label");
	check(s.period_s == 6 && s.settle_s == 4 && s.settle_frames == 5 &&
		      s.all && s.order == LV_ORDER_RR && s.seed == 7 &&
		      s.cycles == 3,
	      "ab: options");
	check(lv_states(&s) == 5, "ab: base, three arms, all");
	check(lv_state_arm_on(&s, 0, 0) == 0 && lv_state_arm_on(&s, 2, 1) &&
		      !lv_state_arm_on(&s, 2, 0) && lv_state_arm_on(&s, 4, 0) &&
		      lv_state_arm_on(&s, 4, 2),
	      "ab: which arms each state has on");
	char label[80];

	lv_state_label(&s, 0, label, sizeof(label));
	int ok = !strcmp(label, "base");

	lv_state_label(&s, 3, label, sizeof(label));
	ok &= !strcmp(label, "cfg62+drawk");
	lv_state_label(&s, 4, label, sizeof(label));
	ok &= !strcmp(label, "all");
	check(ok, "ab: state labels");
	check(lv_ab_parse("a;period=8", &s, err, sizeof(err)) == 0 &&
		      s.settle_s == 2 && s.settle_frames == 3 &&
		      s.minframes == 3 && s.order == LV_ORDER_ALT &&
		      s.delay_s == 10,
	      "ab: defaults (settle 2 s, the baseline between arms)");
	check(lv_ab_parse("a;settle=10;period=20", &s, err, sizeof(err)) == 0 &&
		      s.settle_s == 10 && s.period_s == 20,
	      "ab: settle checked against the period after every option");
	check(lv_ab_parse("a;period=4;settle=4", &s, err, sizeof(err)) < 0 &&
		      strstr(err, "settle"),
	      "ab: a settle of the period or more refused");
	check(lv_ab_parse("a;order=shuffle", &s, err, sizeof(err)) == 0 &&
		      s.order == LV_ORDER_SHUFFLE &&
		      lv_ab_parse("a;order=alt", &s, err, sizeof(err)) == 0 &&
		      s.order == LV_ORDER_ALT &&
		      lv_ab_parse("a;order=x", &s, err, sizeof(err)) < 0,
	      "ab: order alt, shuffle, rr");
	check(lv_ab_parse("a;bogus=1", &s, err, sizeof(err)) < 0 &&
		      strstr(err, "bogus"),
	      "ab: an unknown option refused");
	check(lv_ab_parse("a;period=x", &s, err, sizeof(err)) < 0,
	      "ab: a bad number refused");
	check(lv_ab_parse("a;period=0.1", &s, err, sizeof(err)) < 0,
	      "ab: a period out of range refused");
	check(lv_ab_parse("a,a", &s, err, sizeof(err)) < 0,
	      "ab: an arm twice refused");
	check(lv_ab_parse("a=x", &s, err, sizeof(err)) < 0,
	      "ab: a bad value refused");
	check(lv_ab_parse("a+", &s, err, sizeof(err)) < 0,
	      "ab: an empty member refused");
	check(lv_ab_parse(";period=8", &s, err, sizeof(err)) < 0,
	      "ab: no arm refused");
	check(lv_ab_parse("a,b,c,d,e,f,g,h,i,j,k,l,m", &s, err, sizeof(err)) <
		      0,
	      "ab: too many arms refused");
}

/* ---- the registry ---- */
static int pattern(const char *name, struct Lever *out)
{
	if (!strncmp(name, "cfg", 3) && name[3])
		return out->id = atoi(name + 3), out->kind = LV_RUNTIME, 1;
	return 0;
}

static void test_registry(void)
{
	static struct LvReg r;

	memset(&r, 0, sizeof(r));
	r.pattern = pattern;
	struct Lever a = { "nearfirst", "E11", "x",	 LV_RUNTIME, "0",  1,
			   0,		1,     NULL,	 NULL,	     NULL, NULL,
			   0,		"",    LV_AB_OK, 0,	     0 };
	lv_add(&r, &a);
	check(lv_find(&r, "nearfirst") == &r.l[0] &&
		      lv_find(&r, "E11") == &r.l[0],
	      "registry: by name and alias");
	struct Lever *c = lv_find(&r, "cfg62");

	check(c && c->id == 62 && !strcmp(c->name, "cfg62") && r.n == 2,
	      "registry: a pattern made into a lever");
	check(lv_find(&r, "cfg62") == c && r.n == 2,
	      "registry: a pattern's lever found again, not made twice");
	check(!lv_find(&r, "nothing"), "registry: an unknown name");
}

/* ---- the schedule ---- */
static struct LvSample sample(double ms, int zone, int zoned)
{
	struct LvSample s;

	memset(&s, 0, sizeof(s));
	s.frame_ms = ms, s.draws = 100, s.verts = 1000, s.chars = 5,
	s.zone = zone, s.zoned = zoned, s.faults_ms = -1;
	return s;
}

static void test_schedule(void)
{
	struct LvAbSpec spec;
	char err[160];

	lv_ab_parse(
		"a,b,c;period=1;settle=0.03;settlef=2;delay=0.5;hold=0.5;all=1;order=shuffle",
		&spec, err, sizeof(err));
	static struct LvAb ab;

	lv_ab_init(&ab, &spec);
	uint64_t t = 1000;
	struct LvSample s = sample(20, -1, 0);
	int ev = 0;

	for (int i = 0; i < 50; ++i, t += 20)
		ev |= lv_ab_frame(&ab, t, &s);
	check(ev == 0, "schedule: nothing before a zone-in");
	s = sample(20, 235, 1);
	ev = lv_ab_frame(&ab, t, &s);
	check(ev == 0, "schedule: the zone-in starts the delay");
	s = sample(20, 235, 0);
	int frames = 0;

	for (ev = 0; !(ev & LV_EV_SET) && frames < 100; ++frames) {
		t += 20;
		ev = lv_ab_frame(&ab, t, &s);
	}
	check((ev & LV_EV_START) && (ev & LV_EV_SET) && frames >= 24 &&
		      frames <= 26,
	      "schedule: the first state after the delay");
	int first = ab.state;
	/* the settle: two frames, then measure */
	t += 20;
	ev = lv_ab_frame(&ab, t, &s);
	check(ev == 0 && ab.phase == LV_PH_SETTLE,
	      "schedule: the first settle frame not measured");
	t += 20;
	ev = lv_ab_frame(&ab, t, &s);
	check(ev == LV_EV_MEASURE && ab.win.frames == 0,
	      "schedule: the settle's last frame starts the measure");
	int seen[LV_STATES] = { 0 };
	int windows = 0, sets = 1, bad = 0, repeats = 0, last = first;

	seen[first]++;
	/*
	 * run 3 cycles (5 states each) at 20 ms a frame, the frame time a
	 * function of the state
	 */
	while (windows < 15) {
		t += 20;
		s.frame_ms = 10.0 + ab.state;
		ev = lv_ab_frame(&ab, t, &s);
		if (ev & LV_EV_WINDOW) {
			++windows;
			const struct LvWin *w = &ab.done_win;
			struct LvWinSum sum;

			lv_win_sum(w, &sum);
			bad += w->frames < 40 || w->frames > 50 ||
			       fabs(sum.mean - (10.0 + w->state)) > 1e-6 ||
			       w->flags || w->zone != 235;
		}
		if (ev & LV_EV_SET) {
			++sets;
			seen[ab.state]++;
			repeats += ab.state == last;
			last = ab.state;
		}
	}
	check(!bad,
	      "schedule: each window measured its own state's frames, about period - settle of them, unflagged");
	int each = 1;

	for (int i = 0; i < ab.nstates; ++i)
		each &= seen[i] == 3 || (seen[i] == 4 && windows + 1 == sets);
	check(each, "schedule: every state once a cycle");
	check(!repeats, "schedule: never the same state twice in a row");
	/* a zone-in mid-window: closed, flagged, held, the same state again */
	for (int i = 0; i < 12; ++i) {
		t += 20;
		lv_ab_frame(&ab, t, &s);
	}
	int state = ab.state;

	s.zoned = 1;
	s.zone = 236;
	t += 20;
	ev = lv_ab_frame(&ab, t, &s);
	check((ev & LV_EV_WINDOW) && (ab.done_win.flags & LV_F_ZONED) &&
		      ab.phase == LV_PH_HOLD,
	      "schedule: a zone-in closes the window, flagged, and holds");
	s.zoned = 0;
	int held = 0;

	for (ev = 0; !(ev & LV_EV_SET) && held < 100; ++held) {
		t += 20;
		ev = lv_ab_frame(&ab, t, &s);
	}
	check(held >= 24 && held <= 26 && ab.state == state,
	      "schedule: after the hold, the same state set again");
	check(ab.win.prev == state,
	      "schedule: after a hold, the window's predecessor is its own state");
	/* a stall */
	for (int i = 0; i < 2; ++i) {
		t += 20;
		lv_ab_frame(&ab, t, &s);
	}
	s.frame_ms = 2500;
	t += 2500;
	lv_ab_frame(&ab, t, &s);
	s.frame_ms = 20;
	for (ev = 0; !(ev & LV_EV_WINDOW);) {
		t += 20;
		ev = lv_ab_frame(&ab, t, &s);
	}
	check((ab.done_win.flags & LV_F_STALL) != 0,
	      "schedule: a frame of 2.5 s flags its window");
	int prev_ok = ab.win.prev == ab.done_win.state;

	check(prev_ok,
	      "schedule: the next window's predecessor is the state before it");
}

/*
 * order=alt: two baselines, then the baseline between every two arms; each
 * window's predecessor logged
 */
static void test_alt(void)
{
	struct LvAbSpec spec;
	char err[160];

	lv_ab_parse("a,b,c;period=1;settle=0.1;delay=0;seed=5", &spec, err,
		    sizeof(err));
	static struct LvAb ab;

	lv_ab_init(&ab, &spec);
	uint64_t t = 0;
	struct LvSample s = sample(20, 1, 1);

	lv_ab_frame(&ab, t, &s);
	s.zoned = 0;
	int seq[64], prevs[64], n = 0;

	while (n < 28) {
		t += 20;
		int ev = lv_ab_frame(&ab, t, &s);

		if (ev & LV_EV_WINDOW)
			seq[n] = ab.done_win.state, prevs[n] = ab.done_win.prev,
			++n;
	}
	int ok = 1, arms_seen[4] = { 0 };

	/* cycles of 7: base, base, x, base, y, base, z */
	for (int c = 0; c < 4; ++c) {
		const int *q = seq + 7 * c;

		ok &= q[0] == 0 && q[1] == 0 && q[3] == 0 && q[5] == 0 &&
		      q[2] && q[4] && q[6];
		ok &= q[2] != q[4] && q[4] != q[6] && q[2] != q[6];
		arms_seen[q[2]]++, arms_seen[q[4]]++, arms_seen[q[6]]++;
		ok &= prevs[7 * c + 1] == 0 && prevs[7 * c + 2] == 0 &&
		      prevs[7 * c + 3] == q[2];
	}
	check(ok && arms_seen[1] == 4 && arms_seen[2] == 4 && arms_seen[3] == 4,
	      "alt: base, base, then the baseline between every two arms, each arm once a cycle, the predecessors logged");
	check(prevs[0] == -1, "alt: the first window has no predecessor");
	/*
	 * the settle a time: at 20 ms a frame, 0.1 s is 5 frames (more than
	 * settlef's 3)
	 */
	lv_ab_init(&ab, &spec);
	t = 0;
	s.zoned = 1;
	lv_ab_frame(&ab, t, &s);
	s.zoned = 0;
	int ev = 0, frames = 0;

	for (; !(ev & LV_EV_SET); t += 20)
		ev = lv_ab_frame(&ab, t, &s);
	for (ev = 0; !(ev & LV_EV_MEASURE); ++frames, t += 20)
		ev = lv_ab_frame(&ab, t, &s);
	check(frames == 5,
	      "settle: 0.1 s at 20 ms a frame is five frames, not settlef's three");
}

static void test_stall(void)
{
	static struct LvWin w;

	memset(&w, 0, sizeof(w));
	for (int i = 0; i < 20; ++i) {
		w.ms[w.frames++] = 450;
		w.sum_ms += 450;
	}
	check(lv_stall_ms(&w) == 2250,
	      "stall: five times a crowd window's median (450 ms)");
	memset(&w, 0, sizeof(w));
	for (int i = 0; i < 60; ++i) {
		w.ms[w.frames++] = 90;
		w.sum_ms += 90;
	}
	check(lv_stall_ms(&w) == LV_STALL_MIN_MS,
	      "stall: a quiet window's 1 s at least");
}

static void test_cycles_and_settle0(void)
{
	struct LvAbSpec spec;
	char err[160];

	lv_ab_parse(
		"a;period=1;settle=0;settlef=0;delay=0;cycles=2;minframes=5;order=shuffle",
		&spec, err, sizeof(err));
	static struct LvAb ab;

	lv_ab_init(&ab, &spec);
	uint64_t t = 0;
	struct LvSample s = sample(400, 1, 1);

	lv_ab_frame(&ab, t, &s);
	s.zoned = 0;
	int ev, windows = 0, done = 0, frames_first = -1;

	for (int i = 0; i < 200 && !done; ++i) {
		t += 400;
		ev = lv_ab_frame(&ab, t, &s);
		if (ev & LV_EV_WINDOW) {
			if (frames_first < 0)
				frames_first = (int)ab.done_win.frames;
			++windows;
		}
		done = (ev & LV_EV_DONE) != 0;
	}
	check(done && windows == 4,
	      "cycles=2: two cycles of two states, then done");
	check(frames_first == 5,
	      "settle=0 and minframes=5: a 1 s window of 400 ms frames waits for its fifth");
	check(lv_ab_frame(&ab, t + 400, &s) == 0, "done: nothing more");
}

static void test_window(void)
{
	static struct LvWin w;

	memset(&w, 0, sizeof(w));
	w.n = 7, w.state = 1, w.prev = 0, w.zone = 235, w.t0 = 1000,
	w.t1 = 9000, w.faults0 = 100, w.faults1 = 900;
	w.actors = 300, w.actors_n = 10, w.buffers = 3350, w.buffers_n = 10;
	const float ms[] = { 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };

	for (int i = 0; i < 10; ++i)
		w.ms[i] = ms[9 - i], w.sum_ms += ms[i], w.frames++,
		w.max_ms = 100;
	w.draws = 1000, w.verts = 50000, w.chars = 123;
	struct LvWinSum s;

	lv_win_sum(&w, &s);
	check(fabs(s.mean - 55) < 1e-9 && s.med == 50 && s.p90 == 90 &&
		      s.max == 100,
	      "window: mean, median, p90, max");
	check(s.draws == 100 && s.verts == 5000 &&
		      fabs(s.chars - 12.3) < 1e-9 &&
		      fabs(s.faults_per_s - 100) < 1e-9,
	      "window: a frame's counts, the faults a second");
	struct LvAbSpec spec;
	char err[160], line[400];

	lv_ab_parse("fxbudget+opens", &spec, err, sizeof(err));
	w.flags = LV_F_ZONED | LV_F_SETERR;
	lv_win_line(&spec, &w, line, sizeof(line));
	check(!strncmp(
		      line,
		      "[lever] window 7 state fxbudget+opens zone 235 chars 12.3 frames 10 ms 55.0/50.0/90.0 draws 100 verts 5000 max 100.0 faults 100 t 8.0 flags zoned,seterr",
		      strlen("[lever] window 7 state fxbudget+opens zone 235 chars 12.3 frames 10 ms 55.0/50.0/90.0 draws 100 verts 5000 max 100.0 faults 100 t 8.0 flags zoned,seterr")),
	      "window: the line");
	check(strstr(line, " prev base actors 30.0 buffers 335.0") != NULL,
	      "window: its predecessor, the actors in the list and the buffers in DISPBUFF");
	printf("     %s\n", line);
}

static void test_nearest(void)
{
	const float k1[] = { 5, 1, 3, 1, 2 };
	int o[64];

	lv_nearest_order(k1, 5, o);
	check(o[0] == 1 && o[1] == 3 && o[2] == 4 && o[3] == 2 && o[4] == 0,
	      "nearest: ascending, equal keys in their order");
	const float k2[] = { NAN, -1, 4, NAN, 0 };

	lv_nearest_order(k2, 5, o);
	check(o[0] == 1 && o[1] == 4 && o[2] == 2 && o[3] == 0 && o[4] == 3,
	      "nearest: NaN last, negatives first");
	const float k3[] = { 1, 2, 3 };

	lv_nearest_order(k3, 3, o);
	check(o[0] == 0 && o[1] == 1 && o[2] == 2,
	      "nearest: a sorted list left as it is");
	/*
	 * against a bubble pass run to its end (the game's, every frame until
	 * nothing moves)
	 */
	uint32_t x = 12345;
	int ok = 1;

	for (int round = 0; round < 200 && ok; ++round) {
		float k[64];
		int n = 1 + (int)(lv_rand(&x) % 64u), b[64];

		for (int i = 0; i < n; ++i)
			k[i] = (float)(lv_rand(&x) % 16u) - 4.0f, b[i] = i;
		for (int moved = 1; moved;) {
			moved = 0;
			for (int i = 0; i + 1 < n; ++i)
				if (k[b[i + 1]] < k[b[i]]) {
					int tmp = b[i];

					b[i] = b[i + 1], b[i + 1] = tmp,
					moved = 1;
				}
		}
		lv_nearest_order(k, n, o);
		for (int i = 0; i < n; ++i)
			ok &= o[i] == b[i];
	}
	check(ok,
	      "nearest: what the game's bubble pass converges to, 200 random lists");
}

/* ---- a simulated run, logged ---- */
static double gauss(uint32_t *x)
{
	double u = (lv_rand(x) + 1.0) / 4294967297.0,
	       v = (lv_rand(x) + 1.0) / 4294967297.0;
	return sqrt(-2.0 * log(u)) * cos(6.283185307179586 * v);
}

static void simulate(const char *path)
{
	FILE *f = fopen(path, "w");

	if (!f) {
		check(0, "the simulated log opened");
		return;
	}
	struct LvAbSpec spec;
	char err[160], line[400], label[80];
	/*
	 * arms: 0 fast, 1 crowd, 2 null, 3 broken, 4 verts, 5 sticky, 6 stally
	 */
	lv_ab_parse(
		"fast,crowd,null,broken,verts,sticky,stally;period=6;settle=2;delay=5;hold=5;all=1;seed=3",
		&spec, err, sizeof(err));
	static struct LvAb ab;

	lv_ab_init(&ab, &spec);
	uint32_t rng = 99;
	uint64_t t = 0;
	/*
	 * scenes: quiet (GM Home: 1 character, 90 ms), street (6, 125 ms),
	 * crowd (25, 450 ms), 16 minutes each, a slow drift of +-8%, the
	 * scene's makeup (arrivals, effects) a factor of sd 8% held for 3 s at
	 * a time, and 10% noise a frame; the zone changes between them
	 */
	const struct {
		int zone, chars, actors;
		double ms;
	} scene[3] = { { 210, 1, 3, 90 },
		       { 235, 6, 40, 125 },
		       { 235, 25, 120, 450 } };
	int zone_prev = -1, cur = -1, before = -1, stall_due = 0, win_n = -1;
	uint64_t set_at = 0, makeup_until = 0;
	double makeup = 1.0;

	for (int sc = 0; sc < 3; ++sc) {
		uint64_t end = t + 16 * 60 * 1000;
		int zoned = scene[sc].zone != zone_prev;

		zone_prev = scene[sc].zone;
		fprintf(f,
			"[I][hw] verdict: CPU-bound (a block before the A/B)\n");
		while (t < end) {
			int st = ab.state < 0 ? 0 : ab.state;

			/*
			 * (a new window: the state set again, maybe the same,
			 * the baseline after a baseline)
			 */
			if (ab.win.n != win_n)
				win_n = ab.win.n, before = cur, cur = st,
				set_at = t,
				stall_due = lv_state_arm_on(&spec, st, 6) &&
					    lv_rand(&rng) % 10u < 4;
			double k = 1.0, kv = 1.0;

			for (int a = 0; a < spec.narms; ++a)
				if (lv_state_arm_on(&spec, st, a)) {
					k *= a == 0 ? 0.90 :
					     a == 1 ? (sc == 2 ? 0.75 : 1.0) :
					     a == 4 ? 0.92 :
					     a == 5 ? 0.95 :
						      1.0;
					kv *= a == 4 ? 0.5 : 1.0;
				}
			/*
			 * sticky's after-effect: the next window's frames 15%
			 * slower
			 */
			if (before >= 0 && lv_state_arm_on(&spec, before, 5) &&
			    !lv_state_arm_on(&spec, st, 5))
				k *= 1.15;
			if (t >= makeup_until)
				makeup = 1.0 + 0.08 * gauss(&rng),
				makeup_until = t + 3000;
			double drift = 1.0 + 0.08 * sin((double)t / 70000.0);
			double ms = scene[sc].ms * drift * makeup * k *
				    (1.0 + 0.10 * gauss(&rng));
			ms = ms < 5 ? 5 : ms;
			if (stall_due && t - set_at > 3000)
				ms = 3000, stall_due = 0;
			t += (uint64_t)ms;
			struct LvSample s;

			memset(&s, 0, sizeof(s));
			s.frame_ms = ms, s.zone = scene[sc].zone,
			s.zoned = zoned, s.chars = (uint32_t)scene[sc].chars;
			s.draws = 400 + 60 * (uint32_t)scene[sc].chars;
			s.verts = (uint32_t)((30000 + 6000 * scene[sc].chars) *
					     kv * makeup);
			s.actors = (int)(scene[sc].actors * makeup + 0.5);
			s.buffers = 8 * s.actors;
			s.faults_ms = -1;
			zoned = 0;
			int ev = lv_ab_frame(&ab, t, &s);

			if (ev & LV_EV_WINDOW) {
				lv_win_line(&spec, &ab.done_win, line,
					    sizeof(line));
				fprintf(f, "%s\n", line);
			}
			if (ev & LV_EV_SET) {
				lv_state_label(&spec, ab.state, label,
					       sizeof(label));
				fprintf(f,
					"[lever] set state %s (window %d): ...\n",
					label, ab.windows + 1);
				if (lv_state_arm_on(&spec, ab.state, 3))
					fprintf(f,
						"[gx] something failed in this state\n");
			}
			if (ev & LV_EV_MEASURE)
				fprintf(f, "[lever] measure %d\n", ab.win.n);
			if (ab.phase == LV_PH_MEASURE &&
			    lv_rand(&rng) % 40u == 0)
				fprintf(f, "[I][hw] verdict: %s (x)\n",
					st ? "GPU-bound" : "CPU-bound");
		}
	}
	/* the run ends inside a window */
	lv_state_label(&spec, ab.state, label, sizeof(label));
	fprintf(f, "[lever] set state %s (window %d): ...\n", label,
		ab.windows + 1);
	fclose(f);
	check(ab.windows > 400, "over four hundred simulated windows logged");
	printf("     simulated %d windows into %s\n", ab.windows, path);
}

/*
 * the Wii's `layout` lever's logic (host/levers.inc under FFXI_WII, which this
 * test is not built with)
 */
static void test_layout(void)
{
	char why[160] = "";

	check(lv_layout_check(0, 0, why, sizeof(why)) == LV_OK &&
		      lv_layout_check(0x4040ce4d, 1, why, sizeof(why)) == LV_OK,
	      "layout: the value the link gave is accepted");
	check(lv_layout_check(0, 1, why, sizeof(why)) == LV_NEVER &&
		      strstr(why, "build time") &&
		      strstr(why, "in the default order"),
	      "layout: on in a default DOL refused as build time");
	check(lv_layout_check(0x4040ce4d, 0, why, sizeof(why)) == LV_NEVER &&
		      strstr(why, "with an order"),
	      "layout: off in an ordered DOL refused as build time");
	check(!strncmp(lv_layout_def(0), "0 ", 2) &&
		      !strncmp(lv_layout_def(0x4040ce4d), "1 ", 2),
	      "layout: the lever list's default is this DOL's value");
	char line[128];

	lv_layout_line(0x4040ce4d, line, sizeof(line));
	int ok = !strcmp(
		line,
		"[lever] layout: .text in a profile's order (order 4040ce4d: build_wii.py host --layout)\n");
	lv_layout_line(0, line, sizeof(line));
	ok &= !strcmp(line, "[lever] layout: .text in the default order\n");
	check(ok, "layout: the boot line says which link");
}

/*
 * the Wii's lever sets that end Z4's records: not those that choose how a
 * record is drawn (zpkt's A/B, 1 against 2, keeps the records it draws both
 * ways)
 */
static void test_zone4_flush(void)
{
	check(!lv_flushes_zone4("zpkt") && !lv_flushes_zone4("gxzone4raw") &&
		      !lv_flushes_zone4("gxzone4") &&
		      !lv_flushes_zone4("z4neg"),
	      "zone4 flush: the levers of how a record is drawn keep the records (zpkt among them)");
	check(!lv_flushes_zone4("zpktx") && lv_flushes_zone4("zpktxx"),
	      "zone4 flush: slice 3's zpktx keeps the records (a kind whose bit is off refused at a run)");
	check(!lv_flushes_zone4("zpktfast") && lv_flushes_zone4("zpktfas"),
	      "zone4 flush: zpktfast keeps the records (every item exact under either value)");
	check(!lv_flushes_zone4("cpkt") && !lv_flushes_zone4("cpktpal") &&
		      lv_flushes_zone4("cpktx") && lv_flushes_zone4("cpk"),
	      "zone4 flush: cpkt and cpktpal keep the records (the characters' and the zone's) across their A/B");
	check(lv_flushes_zone4("gxzone") && lv_flushes_zone4("lod") &&
		      lv_flushes_zone4("charslist") && lv_flushes_zone4("zpk"),
	      "zone4 flush: any other lever's set ends them");
}

/*
 * runtime/portable/gfx/gx_crowd.h: v<visit>+<k> frames, the visits found from a
 * frame's character draws, their ends, the keys before their visit
 */
static void test_crowd(void)
{
	struct GxCrowd c;
	char *end;

	memset(&c, 0, sizeof(c));
	unsetenv("FFXI_GX_CROWD");
	const char *s = "2250,v2+40,v1+0";
	long a = gx_crowd_parse(&c, s, &end);

	check(a == 2250 && *end == ',' && !c.on,
	      "crowd: a plain frame as itself, nothing followed");
	long b = gx_crowd_parse(&c, end + 1, &end);

	check(b < -1 && *end == ',' && c.on && c.min == 100 && c.gap == 30,
	      "crowd: v2+40 a key, the visits followed");
	long z = gx_crowd_parse(&c, end + 1, &end);

	check(z < -1 && z != b && !*end, "crowd: v1+0 another key");
	check(gx_crowd_abs(&c, a) == 2250 && gx_crowd_abs(&c, -1) == -1,
	      "crowd: plain frames and none as they are");
	check(gx_crowd_abs(&c, b) == -1 && gx_crowd_abs(&c, z) == -1,
	      "crowd: before its visit, no frame");
	static const char *const bad[] = { "v0+3", "v9+3", "v2",
					   "v2+",  "v+3",  "vx" };
	int ok = 1;

	for (size_t i = 0; i < ARRAY_SIZE(bad); ++i)
		ok &= gx_crowd_parse(&c, bad[i], &end) == 0 && end == bad[i];
	check(ok, "crowd: v0, v9, no + or k refused as nothing read");
	check(gx_crowd_relative("1960:faketex=1,v2+5:noplane=1") &&
		      !gx_crowd_relative("1960:texverify=1,2000:vbckeep=3"),
	      "crowd: a list's relative frame found, switch names not taken for one");
	/*
	 * a run: 0 character draws to frame 99 (loading), the crowd 250 a frame
	 * from 100 to 199 with one dip to 10 (a frame), loading 200-299, a
	 * sparse street at 80 a frame 300-349 (above a quarter, under 100: no
	 * visit), the crowd again from 350
	 */
	uint64_t total = 0;
	int began[4] = { 0 }, ended[4] = { 0 }, nb = 0, ne = 0;

	for (long f = 0; f < 420; ++f) {
		uint64_t n = f < 100 ? 0 :
			     f < 200 ? (f == 150 ? 10 : 250) :
			     f < 300 ? 0 :
			     f < 350 ? 80 :
				       260;
		total += n;
		int ev = gx_crowd_present(&c, total, f);

		if (ev > 0 && nb < 4)
			began[nb++] = (int)f;
		if (ev < 0 && ne < 4)
			ended[ne++] = (int)f;
	}
	check(nb == 2 && began[0] == 100 && began[1] == 350,
	      "crowd: visits begin at the first frame of 100 or more");
	check(ne == 1 && ended[0] == 229,
	      "crowd: a visit ends after 30 frames under 25 (a dip of one frame does not)");
	check(gx_crowd_abs(&c, z) == 100 && gx_crowd_abs(&c, b) == 390,
	      "crowd: v1+0 and v2+40 named once begun");
	/* FFXI_GX_CROWD=<min>,<gap> */
	struct GxCrowd d;

	memset(&d, 0, sizeof(d));
	setenv("FFXI_GX_CROWD", "100,5", 1);
	(void)gx_crowd_parse(&d, "v1+1", &end);
	check(d.on && d.min == 100 && d.gap == 5,
	      "crowd: FFXI_GX_CROWD's chars and gap");
	unsetenv("FFXI_GX_CROWD");
	/* (counts from before the visits were followed: not this frame's) */
	total = 1000;
	check(gx_crowd_present(&d, total, 7) == 0 && d.chars == 0,
	      "crowd: the first present's count from there");
	check(gx_crowd_present(&d, total + 100, 8) == 1 && d.start[0] == 8,
	      "crowd: then a frame's own");
}

int main(int argc, char **argv)
{
	test_settings();
	test_ab_parse();
	test_registry();
	test_schedule();
	test_alt();
	test_stall();
	test_cycles_and_settle0();
	test_window();
	test_nearest();
	test_layout();
	test_zone4_flush();
	test_crowd();
	if (argc == 3 && !strcmp(argv[1], "--log"))
		simulate(argv[2]);
	printf("%d passed, %d failed\n", g_passed, g_failed);
	return g_failed != 0;
}
