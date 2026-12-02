/*
 * Frame pacing against the display (pace.h).
 *
 * It keeps three things.
 *
 * The display's clock. Frames go up on refreshes, so the times the back
 * end reports are refresh times. The newest is the anchor, and refreshes
 * are numbered from it. The period starts at the display mode's and
 * follows the gaps between reports.
 *
 * The lead. A frame handed to the back end goes up on the first refresh at
 * least one lead later: the GPU's work, then the compositor. It starts as
 * the least time frames took before aiming began (lead_learn).
 *
 * Where frames are. The refresh the world is stepped to (the last aim)
 * and the refresh the last frame goes up on. They differ when a frame's
 * work ran past its refresh. That frame shows late, and the next step is
 * longer to catch up.
 *
 * A frame is aimed at the first refresh it can make: its work, estimated
 * from the last frames', then the lead. Under a cap it is aimed at the
 * cap's beat when that is later (60 fps on 100 Hz: 2, 2, 1 refreshes).
 * Where the GPU cannot keep up with the refresh rate, its rate is a cap
 * too (gpu_learn). A frame with time to spare starts its work later, at
 * most a refresh before it must. One still finished early is held by the
 * back end, so it cannot go up before its aim.
 *
 * A wait before the hand-over would not do for that hold. The GPU works
 * through it, the lead after it is shorter, and how much shorter depends
 * on the wait.
 */
#include "pace.h"

#include <math.h>
#include <string.h>

#define MS 1e6 /* ns */
#define SENT 64 /* presents remembered until their reports come */
#define LAGS 64 /* reports the first lead is the least of */
#define LAG_COUNT 24 /* reports before that lead is trusted */
#define WORKS 15 /* frames the work estimate is the median of */
#define OUTCOMES 64 /* aimed frames the miss count looks back over */
#define MISSES 24 /* that many off their aim: stop and start again */
#define LOCK_GAPS 30 /* steady gaps before the clock is trusted */
/* a wait this long for a window image, ns: every image was busy */
#define BLOCKED (0.5 * MS)
#define NO_AIM INT64_MIN
#define STALE (300 * MS) /* no report for this long: the clock is old */
#define PAUSE (3000 * MS) /* the first stop; each one after is twice as long */
#define PAUSE_MOST (60000 * MS)
#define SETTLED 1000 /* aimed frames without a stop: the next is short again */
#define RATES 30 /* reports the rate frames go up at is taken over */
#define CUT 0.95 /* the GPU's rate is cut to this when frames queue for it */
#define LATE_SPAN 32 /* aimed frames a cut looks back over */
#define LATE_CUT 6 /* that many late cut the GPU's rate */
#define RAISE_GAP 240 /* aimed frames without a cut before a raise */
#define RAISE 1.02

struct sent {
	uint32_t tag;
	uint64_t given; /* when the caller gave it to the back end */
	int64_t aim; /* the refresh aimed at, NO_AIM for none */
	int late; /* its report says it went up after its aim */
	int waited; /* the back end waited for a window image for it */
};

static int g_on = 1, g_can_hold;
/* the display's clock */
static double g_nominal; /* the mode's refresh period, ns; 0 unknown */
static double g_period; /* the measured one */
static uint64_t g_anchor_ns; /* when the newest reported frame went up */
static int64_t g_anchor; /* that refresh's number */
static unsigned int g_steady; /* gaps in a row that fit the period */
static unsigned int g_strikes; /* gaps in a row that did not */
static uint64_t g_heard; /* the caller's clock at the last report */
static int g_reports;
/* the lead, ns */
static double g_lead;
static double g_lead_first; /* the lead when aiming started */
static double g_lags[LAGS];
static unsigned int g_lag_at, g_lag_count;
/* frames */
static struct sent g_sent[SENT];
static uint32_t g_seq; /* presents so far */
static uint32_t g_tag;
static double g_works[WORKS]; /* ns from a frame's start to its work's end */
static unsigned int g_work_at, g_work_count;
static uint64_t g_top; /* when this frame's work starts, 0 when unknown */
static int g_following; /* the last frame was aimed */
static int g_aimed; /* this frame is */
static int64_t g_aim; /* this frame's refresh */
static int64_t g_world; /* the refresh the world is stepped to */
static int64_t g_shown; /* the refresh the last frame sent goes up on */
static double g_beat; /* the cap's refresh for this frame */
static double g_rate; /* the rate g_beat was kept at, 0 none */
/* the frames a second the GPU keeps up with, 0 when it keeps up */
static double g_gpu;
static unsigned int g_since_cut; /* aimed frames since g_gpu changed */
static unsigned int g_lates; /* late ones in this span of LATE_SPAN */
static uint64_t g_rates[RATES]; /* the last reports' times */
static uint8_t g_rate_waits[RATES]; /* and which had waited for an image */
static unsigned int g_rate_at, g_rate_count;
static uint8_t g_missed[OUTCOMES];
static unsigned int g_missed_at;
static uint64_t g_paused_until;
static double g_pause = PAUSE; /* how long the next stop lasts */
static unsigned int g_since_pause; /* aimed frames since the last */
static struct pace_stats g_stats;

static double clamp(double v, double lo, double hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* From the anchor to t, ns. Negative before it. */
static double since_anchor(uint64_t t)
{
	return (double)(int64_t)(t - g_anchor_ns);
}

static uint64_t refresh_ns(int64_t n)
{
	return g_anchor_ns +
	       (uint64_t)llround((double)(n - g_anchor) * g_period);
}

/* The first refresh at or after t. A thousandth of one early counts. */
static int64_t refresh_after(uint64_t t)
{
	return g_anchor + (int64_t)ceil(since_anchor(t) / g_period - 1e-3);
}

static int64_t refresh_near(uint64_t t)
{
	return g_anchor + llround(since_anchor(t) / g_period);
}

/* Aiming stops. The lead is taken afresh before it starts again. */
static void unfollow(void)
{
	g_following = 0;
	g_aimed = 0;
	g_lag_count = g_lag_at = 0;
	memset(g_missed, 0, sizeof(g_missed));
}

void pace_reset(void)
{
	double nominal = g_nominal;
	int on = g_on, can_hold = g_can_hold;

	g_period = g_nominal = 0;
	g_anchor_ns = 0;
	g_anchor = 0;
	g_steady = g_strikes = 0;
	g_heard = 0;
	g_reports = 0;
	g_lead = 0;
	g_seq = 0;
	g_work_at = g_work_count = 0;
	g_top = 0;
	g_paused_until = 0;
	g_pause = PAUSE;
	g_since_pause = 0;
	g_gpu = 0;
	g_rate_at = g_rate_count = 0;
	memset(g_sent, 0, sizeof(g_sent));
	memset(&g_stats, 0, sizeof(g_stats));
	unfollow();
	g_on = on;
	pace_display(nominal ? 1e9 / nominal : 0.0, can_hold);
}

void pace_enable(int on)
{
	g_on = on;
	if (!on)
		unfollow();
}

void pace_display(double hz, int can_hold)
{
	double nominal = hz >= 20.0 && hz <= 1000.0 ? 1e9 / hz : 0.0;

	g_can_hold = can_hold;
	if (nominal == g_nominal)
		return;
	g_nominal = g_period = nominal;
	g_anchor_ns = 0;
	g_steady = g_strikes = 0;
	unfollow();
}

/*
 * A frame went up at shown. Fits it to the clock. One gap that is no whole
 * number of refreshes is noise. Three in a row mean the clock moved (a
 * new display mode) or there is none to follow (variable refresh).
 */
static void clock_take(uint64_t shown, uint64_t now)
{
	double gap, n;

	g_heard = now;
	g_reports = 1;
	if (!g_period)
		return;
	if (!g_anchor_ns) {
		g_anchor_ns = shown;
		return;
	}
	if (shown <= g_anchor_ns)
		return;
	gap = since_anchor(shown);
	n = floor(gap / g_period + 0.5);
	if (n >= 1.0 && fabs(gap - n * g_period) <= 0.15 * g_period) {
		if (n <= 4.0)
			g_period += (gap / n - g_period) * 0.05;
		g_period = clamp(g_period, g_nominal * 0.99, g_nominal * 1.01);
		g_strikes = 0;
		if (g_steady < LOCK_GAPS)
			++g_steady;
	} else {
		if (++g_strikes < 3)
			return;
		g_period = g_nominal;
		g_steady = g_strikes = 0;
		unfollow();
	}
	g_anchor += n >= 1.0 ? (int64_t)n : 1;
	g_anchor_ns = shown;
}

/*
 * Before aiming starts, the lead is the least any frame was seen to take.
 * Frames a caller's limiter kept back first took less than the lead, so it
 * can start short. Late frames then lengthen it (lead_learn).
 */
static void lag_take(double lag)
{
	unsigned int i;

	g_lags[g_lag_at] = lag;
	g_lag_at = (g_lag_at + 1) % LAGS;
	if (g_lag_count < LAGS)
		++g_lag_count;
	g_lead = g_lags[0];
	for (i = 1; i < g_lag_count; ++i)
		if (g_lags[i] < g_lead)
			g_lead = g_lags[i];
}

/* 1 when the frame, handed over at from, was too late for its aim. */
static int slow(const struct sent *s, uint64_t from)
{
	return (double)(int64_t)(refresh_ns(s->aim) - from) < g_lead;
}

/*
 * What an aimed frame's report says of the lead. It was handed over at
 * from and went up on refresh at, lag later.
 *
 * A held frame keeps its window image until the frame after it goes up.
 * With too long a lead, too many frames are held at once and the next one
 * waits for an image. It then starts late, and so do the ones after it,
 * which would lengthen the lead further. So a frame that waited, or came
 * after one that did, says nothing of the lead, and late frames lengthen
 * it by a little at a time, never past half a refresh over its start.
 */
static void lead_learn(const struct sent *s, const struct sent *before,
		       int64_t at, uint64_t from, int waited, double lag)
{
	if (waited)
		return;
	if (at <= s->aim) {
		/*
		 * It made its refresh in lag, so the lead is no longer. Go
		 * slowly: the quickest frames would pull the lead under what
		 * most frames need.
		 */
		if (lag < g_lead)
			g_lead -= (g_lead - lag) * 0.1;
		return;
	}
	/*
	 * Late. That proves a longer lead only when nothing else kept it
	 * back: the frame before it, or its own work.
	 */
	if ((before && (before->late || before->waited)) || slow(s, from))
		return;
	g_lead += g_period / 8;
	if (g_lead > g_lead_first + g_period / 2)
		g_lead = g_lead_first + g_period / 2;
}

/*
 * Counts an aimed frame that went up off its aim for no reason of its own.
 * Too many mean this display does not behave as assumed: stop for a while,
 * longer each time until aiming has gone well for a good stretch.
 */
static void miss_count(int missed, uint64_t now)
{
	unsigned int i, n = 0;

	if (g_since_pause < SETTLED)
		++g_since_pause;
	else
		g_pause = PAUSE;
	g_missed[g_missed_at] = (uint8_t)missed;
	g_missed_at = (g_missed_at + 1) % OUTCOMES;
	for (i = 0; i < OUTCOMES; ++i)
		n += g_missed[i];
	if (n < MISSES)
		return;
	g_paused_until = now + (uint64_t)g_pause;
	g_pause = g_pause * 2 > PAUSE_MOST ? PAUSE_MOST : g_pause * 2;
	g_since_pause = 0;
	unfollow();
}

static void rate_take(uint64_t shown, int waited)
{
	g_rates[g_rate_at] = shown;
	g_rate_waits[g_rate_at] = (uint8_t)waited;
	g_rate_at = (g_rate_at + 1) % RATES;
	if (g_rate_count < RATES)
		++g_rate_count;
}

/* The work a frame is expected to take, ns: the last frames' median. */
static double work_estimate(void)
{
	double sorted[WORKS];
	unsigned int i, j;

	if (!g_work_count)
		return g_period;
	memcpy(sorted, g_works, g_work_count * sizeof(*sorted));
	for (i = 1; i < g_work_count; ++i)
		for (j = i; j && sorted[j - 1] > sorted[j]; --j) {
			double t = sorted[j];

			sorted[j] = sorted[j - 1];
			sorted[j - 1] = t;
		}
	return sorted[g_work_count / 2];
}

/* The rate the last frames went up at, 0 unknown. */
static double shown_rate(void)
{
	uint64_t first = g_rates[g_rate_at];
	uint64_t last = g_rates[(g_rate_at + RATES - 1) % RATES];

	if (g_rate_count < RATES || last <= first)
		return 0.0;
	return (RATES - 1) * 1e9 / (double)(last - first);
}

/*
 * That rate when most of those frames waited for an image and it is under
 * the refresh rate. Near the refresh rate the display is the limit.
 */
static double rate_bound(void)
{
	unsigned int i, waits = 0;
	double rate = shown_rate();

	for (i = 0; i < RATES; ++i)
		waits += g_rate_waits[i];
	if (waits < RATES / 2 || rate >= 0.97e9 / g_period)
		return 0.0;
	/* frames whose own work fills that time: the work is the limit */
	return work_estimate() < 0.8e9 / rate ? rate : 0.0;
}

/*
 * The GPU's rate. Frames sent faster than the GPU draws them queue for it.
 * They wait for a window image and go up late, and the queue keeps them
 * late. So aiming keeps under the rate frames went up at while they waited,
 * when that is under the refresh rate. An aimed frame late for no work of
 * its own cuts that rate a little. A long run without one raises it again,
 * until the GPU keeps up with every refresh.
 */
static void gpu_learn(int late)
{
	double hz = 1e9 / g_period;

	++g_since_cut;
	g_lates += late;
	if (g_since_cut % LATE_SPAN == 0)
		g_lates = 0;
	if (g_lates >= LATE_CUT) {
		g_lates = 0;
		if (!g_gpu)
			g_gpu = shown_rate() ? shown_rate() : hz;
		g_gpu *= CUT;
		g_since_cut = 0;
		return;
	}
	if (g_gpu && g_since_cut >= RAISE_GAP) {
		g_gpu *= RAISE;
		if (g_gpu >= hz * 0.99)
			g_gpu = 0;
		g_since_cut = 0;
	}
}

int pace_shown(uint32_t tag, uint64_t called_ns, uint64_t wait_ns,
	       uint64_t shown_ns, uint64_t now, struct pace_landed *landed)
{
	struct sent *s = NULL, *before = NULL;
	unsigned int ago, kept = g_seq < SENT ? g_seq : SENT;
	int waited = wait_ns >= (uint64_t)BLOCKED;
	uint64_t from;
	int64_t at, off;
	double lag;

	clock_take(shown_ns, now);
	if (!tag || !g_period)
		return 0;
	for (ago = 0; ago < kept; ++ago) {
		s = &g_sent[(g_seq - 1 - ago) % SENT];
		if (s->tag == tag)
			break;
	}
	if (ago == kept)
		return 0;
	rate_take(shown_ns, waited);
	/* the lead runs from the caller's hand-over, or the end of that wait */
	from = waited ? called_ns : s->given;
	if (shown_ns <= from)
		return 0;
	lag = (double)(shown_ns - from);
	at = refresh_near(shown_ns);
	/* the frames sent after it each go up at least a refresh later */
	if (g_following && g_shown < at + ago)
		g_shown = at + ago;
	if (s->aim == NO_AIM) {
		if (!g_following)
			lag_take(lag);
		return 0;
	}
	if (ago + 1 < kept)
		before = &g_sent[(g_seq - 2 - ago) % SENT];
	off = at - s->aim;
	s->late = off > 0;
	s->waited = waited;
	if (off < 0)
		++g_stats.early;
	else if (off > 0)
		++g_stats.late;
	else
		++g_stats.on_aim;
	landed->ago = ago;
	landed->off = (int)clamp((double)off, -99.0, 99.0);
	if (!g_following)
		return 1;
	gpu_learn(off > 0 && !slow(s, s->given));
	lead_learn(s, before, at, from, waited, lag);
	/* late through its own work is no miss; late in the queue is */
	miss_count(off != 0 && !(off > 0 && slow(s, s->given)), now);
	return 1;
}

enum pace_state pace_state(uint64_t now)
{
	if (!g_on)
		return PACE_OFF;
	if (!g_reports || (double)(now - g_heard) >= STALE)
		return PACE_NO_REPORTS;
	if (!g_can_hold)
		return PACE_NO_HOLD;
	if (!g_period || g_steady < LOCK_GAPS)
		return PACE_NO_CLOCK;
	if (now < g_paused_until)
		return PACE_PAUSED;
	if (g_lag_count < LAG_COUNT)
		return PACE_NO_LEAD;
	return g_following ? PACE_FOLLOWING : PACE_IDLE;
}

double pace_hz(uint64_t now)
{
	return pace_state(now) >= PACE_NO_LEAD ? 1e9 / g_period : 0.0;
}

int pace_begin(uint64_t now, uint32_t cap, double usual_dt,
	       struct pace_frame *f)
{
	/* spare time for a frame slower than the last ones */
	double margin = clamp(0.2 * g_period, 0.5 * MS, 2.0 * MS);
	double hz, dt, need, beat, rate;
	int64_t first, due, n;
	uint64_t start;

	g_top = now;
	g_aimed = 0;
	if (pace_state(now) < PACE_IDLE) {
		if (g_following)
			unfollow();
		return 0;
	}
	hz = 1e9 / g_period;
	/* from its top to going up: its work, then the lead */
	need = work_estimate() + margin + g_lead;
	first = refresh_after(now + (uint64_t)need);
	if (g_following && first <= g_shown)
		first = g_shown + 1;
	n = first;
	if (!g_following && !g_gpu)
		g_gpu = rate_bound() * CUT;
	rate = cap;
	if (g_gpu && (!rate || g_gpu < rate))
		rate = g_gpu;
	/* a rate at or over the refresh rate: the display holds it */
	if (rate && rate < hz * 0.99) {
		beat = hz / rate;
		if (g_following && g_rate)
			g_beat += beat;
		else
			g_beat = (double)first;
		due = llround(g_beat);
		/* a whole beat off (a stall, a new clock): start again */
		if ((double)(first - due) > beat ||
		    (double)(due - first) > beat + 1.0) {
			g_beat = (double)first;
			due = first;
		}
		/* behind by less: frames come as fast as they can */
		n = due > first ? due : first;
	}
	g_rate = rate && rate < hz * 0.99 ? rate : 0.0;
	if (!g_following) {
		/* the first aimed frame steps as the frames before it did */
		int64_t usual = llround(usual_dt * 1e9 / 60.0 / g_period);

		g_world = n - (usual > 1 ? usual : 1);
		g_shown = first - 1;
		g_following = 1;
		g_lead_first = g_lead;
	}
	dt = (double)(n - g_world) * g_period * 60e-9;
	/* a stall steps no further than the game's own cap */
	f->dt = dt > 20.0 ? 20.0 : dt;
	f->step = (unsigned int)(n - g_world);
	f->aim_ns = refresh_ns(n);
	/*
	 * With time to spare it starts later, a refresh before it must. That
	 * refresh is room for a frame slower than expected.
	 */
	start = f->aim_ns - (uint64_t)(need + g_period);
	f->start_ns = (int64_t)(start - now) > 0 ? start : 0;
	if (f->start_ns)
		g_top = f->start_ns;
	g_world = g_aim = n;
	g_aimed = 1;
	++g_stats.aimed;
	return 1;
}

void pace_present(uint64_t done, uint64_t now, struct pace_present *p)
{
	struct sent *s = &g_sent[g_seq++ % SENT];
	int64_t before = g_shown, n;

	memset(p, 0, sizeof(*p));
	if (!++g_tag)
		++g_tag;
	p->tag = g_tag;
	s->tag = g_tag;
	s->given = now;
	s->aim = NO_AIM;
	s->late = 0;
	s->waited = 0;
	if (g_top && done > g_top) {
		g_works[g_work_at] = (double)(done - g_top);
		g_work_at = (g_work_at + 1) % WORKS;
		if (g_work_count < WORKS)
			++g_work_count;
	}
	g_top = 0;
	if (!g_aimed) {
		g_following = 0;
		return;
	}
	g_aimed = 0;
	s->aim = g_aim;
	if (slow(s, now)) {
		/* its work ran past its refresh: it goes up on a later one */
		n = refresh_after(now + (uint64_t)g_lead);
		g_shown = n > before ? n : before + 1;
		++g_stats.slow;
		return;
	}
	g_shown = g_aim;
	/*
	 * Done early, it would go up before its aim: the back end holds it to
	 * half a refresh before its refresh.
	 */
	p->at_ns = refresh_ns(g_aim) - (uint64_t)(g_period * 0.5);
}

int pace_able(void)
{
	return g_reports && g_can_hold;
}

void pace_stats(struct pace_stats *s)
{
	*s = g_stats;
	s->hz = g_period && g_steady >= LOCK_GAPS ? 1e9 / g_period : 0.0;
	s->lead_ms = g_lead / MS;
}
