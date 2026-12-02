/*
 * host/pace.c against a made-up display: a fixed refresh, frames shown in
 * order one refresh apart at most, and a queue of images. A frame is ready
 * once it is handed over and the GPU has done its part, which starts when
 * the frame's own work ends. It goes up on the first refresh a compositor's
 * delay after that, and no sooner than the time the pacer asks for. An
 * image is free again a little after the refresh before the one its
 * successor goes up on. That is how Metal's drawables were measured to
 * behave.
 *
 *   python3 tools/build_posix.py pacetest
 *
 * Each case runs a few thousand frames and checks the frame rate kept, how
 * many aimed frames went up on their aim, and how far the world's clock is
 * from the display's. With a frame trace's CSV as its argument it also
 * runs that trace's frame work, uncapped, and prints the result.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pace.h"

#define MS 1e6
#define FRAMES 4000
#define QUEUE 64

struct display {
	double hz; /* the mode's rate, as the pacer is told */
	double period; /* the real one, ns */
	double gpu; /* the GPU's work left when a frame's own ends, ns */
	double comp; /* from a frame being ready to it going up, ns */
	double jitter; /* of that, ns */
	int can_hold;
	int steady; /* 0: frames go up at any time (variable refresh) */
	int images; /* the queue's, 3 or 2 */
};

struct work {
	double mean, spread; /* ns */
	unsigned int hitch_every; /* 0 for none */
	double hitch; /* ns */
	unsigned int change_at; /* from this frame on the mean is later */
	double later;
	const double *list; /* a trace's work instead, ns */
	unsigned int count;
};

struct result {
	double fps, aimed, on_aim, early, late, off_p90, off_max, latency;
	unsigned int steps[6];
};

struct report {
	uint32_t tag;
	uint64_t called, waited, shown;
};

static int failed;
static uint32_t g_rand = 12345;

static double uniform(void)
{
	g_rand = g_rand * 1664525u + 1013904223u;
	return (double)(g_rand >> 8) / 16777216.0;
}

/* Close to a bell curve: mean 0, spread about 1. */
static double bell(void)
{
	return (uniform() + uniform() + uniform() + uniform() - 2.0) * 1.73;
}

static int by_value(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return (x > y) - (x < y);
}

/* How far from its own running median each value is: p90 and max. */
static void spread(const double *v, unsigned int n, double *p90, double *max)
{
	double *d = malloc(n * sizeof(*d)), w[61];
	unsigned int i, a, b;

	for (i = 0; i < n; ++i) {
		a = i < 30 ? 0 : i - 30;
		b = i + 31 > n ? n : i + 31;
		memcpy(w, v + a, (b - a) * sizeof(*w));
		qsort(w, b - a, sizeof(*w), by_value);
		d[i] = fabs(v[i] - w[(b - a) / 2]);
	}
	qsort(d, n, sizeof(*d), by_value);
	*p90 = n ? d[n * 9 / 10] : 0.0;
	*max = n ? d[n - 1] : 0.0;
	free(d);
}

static double work_of(const struct work *w, unsigned int frame)
{
	double ns;

	if (w->list)
		return w->list[frame % w->count];
	ns = w->change_at && frame >= w->change_at ? w->later : w->mean;
	ns += w->spread * bell();
	if (w->hitch_every && frame % w->hitch_every == w->hitch_every - 1)
		ns += w->hitch;
	return ns < 0.2 * MS ? 0.2 * MS : ns;
}

/*
 * Runs frames through the pacer and measures those from frame from on.
 * comp_at, when set, gives the compositor's delay for a frame number, for
 * a lead that changes mid-run.
 */
static void run(const struct display *d, const struct work *w, uint32_t cap,
		unsigned int frames, unsigned int from,
		double (*comp_at)(unsigned int), struct result *r)
{
	struct report q[QUEUE];
	unsigned int head = 0, tail = 0, frame, n_off = 0, aimed = 0;
	unsigned int on = 0, early = 0, late = 0, counted = 0;
	uint64_t t = 1000000000000ull, phase = t - 7 * MS, start = 0;
	uint64_t limiter = 0, waiting[2] = { 0, 0 }, last_top = t, free_at;
	int64_t prev = -1;
	double world = 0, *off = malloc(frames * sizeof(*off)), usual = 1.0;
	double latency = 0;

	memset(r, 0, sizeof(*r));
	pace_reset();
	pace_enable(1);
	pace_display(d->hz, d->can_hold);
	for (frame = 0; frame < frames; ++frame) {
		struct pace_frame f = { 0 };
		struct pace_present p;
		struct pace_landed l;
		uint64_t top, begun, done, given, called, ready, shown;
		double comp = comp_at ? comp_at(frame) : d->comp, dt, hz;
		int64_t m, held, aim = -1;
		int is_aimed;

		while (head != tail && q[head % QUEUE].shown + MS / 2 <= t) {
			struct report *s = &q[head++ % QUEUE];

			pace_shown(s->tag, s->called, s->waited, s->shown, t,
				   &l);
		}
		top = t;
		usual = (double)(top - last_top) * 60e-9;
		last_top = top;
		is_aimed = pace_begin(top, cap, usual, &f);
		dt = is_aimed ? f.dt : usual;
		if (is_aimed && f.start_ns > t)
			t = f.start_ns + (uint64_t)(uniform() * 0.05 * MS);
		begun = t;
		t += (uint64_t)work_of(w, frame);
		done = t;
		hz = pace_hz(t);
		if (!is_aimed && cap && (!hz || cap < hz * 0.99)) {
			/* frame.c's own limiter: a free-running beat */
			if (!limiter || t > limiter + 1000000000ull / cap)
				limiter = t;
			if (t < limiter)
				t = limiter;
			limiter += 1000000000ull / cap;
		}
		pace_present(done, t, &p);
		/* the host's own time before the back end asks for an image */
		t += (uint64_t)((0.15 + 0.3 * uniform()) * MS);
		given = t;
		/* every image busy: wait for the oldest frame's to come back */
		free_at = waiting[d->images == 2] - (uint64_t)d->period +
			  (uint64_t)((1.0 + 0.6 * uniform()) * MS);
		if (waiting[d->images == 2] && free_at > t)
			t = free_at;
		called = t;
		ready = done + (uint64_t)d->gpu;
		if (ready < called)
			ready = called;
		comp += d->jitter * bell();
		m = (int64_t)ceil(((double)(ready - phase) + comp) / d->period);
		if (m <= prev)
			m = prev + 1;
		if (p.at_ns && d->can_hold) {
			held = (int64_t)ceil(
				(double)(int64_t)(p.at_ns - phase) / d->period);
			if (m < held)
				m = held;
		}
		shown = phase + (uint64_t)llround((double)m * d->period);
		if (!d->steady)
			shown = ready + (uint64_t)(comp + uniform() * 5 * MS);
		prev = m;
		waiting[0] = waiting[1];
		waiting[1] = shown;
		q[tail % QUEUE].tag = p.tag;
		q[tail % QUEUE].called = called;
		q[tail % QUEUE].waited = called - given;
		q[tail++ % QUEUE].shown = shown;
		t += (uint64_t)(0.2 * MS);
		world += dt * 1e9 / 60.0;
		if (frame < from)
			continue;
		if (!start)
			start = top;
		++counted;
		off[n_off++] = (double)(shown - phase) - world;
		latency += (double)(shown - begun);
		if (!is_aimed)
			continue;
		++aimed;
		aim = llround((double)(f.aim_ns - phase) / d->period);
		on += m == aim;
		early += m < aim;
		late += m > aim;
		r->steps[f.step < 5 ? f.step : 5]++;
	}
	r->fps = counted ? counted * 1e9 / (double)(last_top - start) : 0.0;
	r->aimed = counted ? 100.0 * aimed / counted : 0.0;
	r->on_aim = aimed ? 100.0 * on / aimed : 0.0;
	r->early = aimed ? 100.0 * early / aimed : 0.0;
	r->late = aimed ? 100.0 * late / aimed : 0.0;
	r->latency = counted ? latency / counted / MS : 0.0;
	spread(off, n_off, &r->off_p90, &r->off_max);
	r->off_p90 /= MS;
	r->off_max /= MS;
	free(off);
}

static void print_case(const char *name, const struct result *r)
{
	printf("%-34s %6.1f fps, aimed %5.1f%%: on %5.1f early %4.1f late %4.1f; world off p90 %5.2f max %5.2f ms; steps 1:%u 2:%u 3:%u 4:%u 5+:%u; %4.1f ms to show\n",
	       name, r->fps, r->aimed, r->on_aim, r->early, r->late, r->off_p90,
	       r->off_max, r->steps[1], r->steps[2], r->steps[3], r->steps[4],
	       r->steps[5], r->latency);
}

static void expect(const char *name, const char *what, double got, double lo,
		   double hi)
{
	if (got >= lo && got <= hi)
		return;
	printf("FAILED %s: %s is %.2f, not %.2f to %.2f\n", name, what, got, lo,
	       hi);
	failed = 1;
}

/* A case that must keep a frame rate and the world in step with it. */
static void keeps(const char *name, const struct display *d,
		  const struct work *w, uint32_t cap, double fps_lo,
		  double fps_hi, struct result *r)
{
	run(d, w, cap, FRAMES, w->change_at ? w->change_at + 200 : FRAMES / 4,
	    NULL, r);
	print_case(name, r);
	expect(name, "fps", r->fps, fps_lo, fps_hi);
	expect(name, "world off p90 ms", r->off_p90, 0.0, 0.5);
}

/* One that must also follow the display, on_aim percent of frames on aim. */
static void follows(const char *name, const struct display *d,
		    const struct work *w, uint32_t cap, double fps_lo,
		    double fps_hi, double on_aim)
{
	struct result r;

	keeps(name, d, w, cap, fps_lo, fps_hi, &r);
	expect(name, "aimed %", r.aimed, 99.0, 100.0);
	expect(name, "on aim %", r.on_aim, on_aim, 100.0);
}

static double comp_steps(unsigned int frame)
{
	return frame < 1800 ? 10.6 * MS : frame < 2900 ? 6 * MS : 15 * MS;
}

/* A trace's frame work: its interval less the limiter's wait, ms to ns. */
static unsigned int trace_work(const char *path, double **out)
{
	FILE *f = fopen(path, "r");
	char line[2048];
	unsigned int n = 0, cap = 0;

	*out = NULL;
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		double frame, t, interval, game, hook, wait = 0;

		if (sscanf(line, "%lf,%lf,%lf,%lf,%lf,%lf", &frame, &t,
			   &interval, &game, &hook, &wait) < 5 ||
		    interval <= 0)
			continue;
		if (n == cap) {
			cap = cap ? cap * 2 : 1024;
			*out = realloc(*out, cap * sizeof(**out));
		}
		(*out)[n++] = (interval - wait) * MS;
	}
	fclose(f);
	return n;
}

int main(int argc, char **argv)
{
	const struct display hz100 = {
		100.0, 10.002 * MS, 7.5 * MS, 10.6 * MS, 0.5 * MS, 1, 1, 3
	};
	const struct display hz100_two = {
		100.0, 10.002 * MS, 7.5 * MS, 10.6 * MS, 0.5 * MS, 1, 1, 2
	};
	const struct display hz100_no_hold = {
		100.0, 10.002 * MS, 7.5 * MS, 10.6 * MS, 0.5 * MS, 0, 1, 3
	};
	const struct display hz60 = {
		60.0, 16.668 * MS, 7.5 * MS, 17.5 * MS, 0.5 * MS, 1, 1, 3
	};
	const struct display hz144 = { 144.0,	 6.9446 * MS, 4 * MS, 8 * MS,
				       0.3 * MS, 1,	      1,      3 };
	/* a lead longer than the queue: the GPU sets the pace */
	const struct display hz144_gpu = {
		144.0, 6.9446 * MS, 14 * MS, 8 * MS, 0.3 * MS, 1, 1, 3
	};
	const struct display vrr = { 100.0,    10.002 * MS, 7.5 * MS, 10.6 * MS,
				     0.5 * MS, 1,	    0,	      3 };
	const struct work slow = { 15 * MS, 2.5 * MS, 0, 0, 0, 0, NULL, 0 };
	const struct work mid = { 8 * MS, 1.2 * MS, 0, 0, 0, 0, NULL, 0 };
	const struct work fast = { 4 * MS, 0.5 * MS, 0, 0, 0, 0, NULL, 0 };
	const struct work near = { 9 * MS, 0.8 * MS, 0, 0, 0, 0, NULL, 0 };
	const struct work hitchy = { 15 * MS, 2.5 * MS, 97,   30 * MS,
				     0,	      0,	NULL, 0 };
	const struct work eases = { 15 * MS, 1.5 * MS, 0,    0,
				    1500,    4 * MS,   NULL, 0 };
	const struct work eases_near = { 15 * MS, 1.0 * MS, 0,	  0,
					 1500,	  9 * MS,   NULL, 0 };
	const struct work loads = { 4 * MS, 0.5 * MS, 0,    0,
				    1500,   15 * MS,  NULL, 0 };
	struct result r;

	follows("uncapped 100 Hz, 15 ms work", &hz100, &slow, 0, 62, 68, 93);
	follows("the same, two images", &hz100_two, &slow, 0, 58, 68, 93);
	follows("60 on 100 Hz", &hz100, &mid, 60, 59.5, 60.5, 99);
	follows("30 on 100 Hz", &hz100, &mid, 30, 29.8, 30.2, 99);
	follows("30 on 100 Hz, 15 ms work", &hz100, &slow, 30, 29.8, 30.2, 99);
	follows("30 on 60 Hz", &hz60, &mid, 30, 29.8, 30.2, 99);
	follows("60 on 144 Hz", &hz144, &fast, 60, 59.5, 60.5, 99);
	follows("120 on 144 Hz", &hz144, &fast, 120, 119, 121, 99);
	/* the lead is known from the heavy frames before */
	follows("100 Hz, 15 ms work, then 4", &hz100, &eases, 0, 99, 101, 99);
	follows("100 Hz, 15 ms work, then 9", &hz100, &eases_near, 0, 90, 101,
		90);
	follows("100 Hz, 4 ms work, then 15", &hz100, &loads, 0, 62, 68, 93);

	/* the cap is close to what the machine can do */
	run(&hz100, &slow, 60, FRAMES, FRAMES / 4, NULL, &r);
	print_case("60 on 100 Hz, 15 ms work", &r);
	expect("60 near the limit", "fps", r.fps, 57.0, 60.5);
	expect("60 near the limit", "aimed %", r.aimed, 99.0, 100.0);
	expect("60 near the limit", "on aim %", r.on_aim, 85.0, 100.0);

	/*
	 * The display is the limit from the start. Frames wait for an image,
	 * so the lead is seldom seen. Aimed or not, the queue paces them.
	 */
	keeps("uncapped 100 Hz, 4 ms work", &hz100, &fast, 0, 99, 101, &r);
	keeps("uncapped 100 Hz, 9 ms work", &hz100, &near, 0, 93, 101, &r);
	keeps("uncapped 60 Hz, 8 ms work", &hz60, &mid, 0, 59.5, 60.5, &r);
	keeps("120 on 100 Hz", &hz100, &fast, 120, 99, 101, &r);
	keeps("144 on 100 Hz", &hz100, &fast, 144, 99, 101, &r);
	keeps("60 on 60 Hz", &hz60, &mid, 60, 59.5, 60.5, &r);
	keeps("144 on 144 Hz", &hz144, &fast, 144, 143, 145, &r);

	run(&hz144_gpu, &fast, 0, FRAMES, FRAMES / 4, NULL, &r);
	print_case("uncapped 144 Hz, the GPU the limit", &r);
	expect("GPU the limit", "late %", r.late * r.aimed / 100.0, 0.0, 5.0);

	run(&hz100, &hitchy, 0, FRAMES, FRAMES / 4, NULL, &r);
	print_case("uncapped 100 Hz, a hitch each 97", &r);
	expect("hitches", "aimed %", r.aimed, 90.0, 100.0);
	expect("hitches", "on aim %", r.on_aim, 88.0, 100.0);

	run(&hz100, &slow, 0, FRAMES, FRAMES / 4, comp_steps, &r);
	print_case("uncapped 100 Hz, the lead changes", &r);
	expect("lead changes", "aimed %", r.aimed, 90.0, 100.0);
	expect("lead changes", "on aim %", r.on_aim, 90.0, 100.0);
	run(&hz100, &mid, 60, FRAMES, FRAMES / 4, comp_steps, &r);
	print_case("60 on 100 Hz, the lead changes", &r);
	expect("lead changes at 60", "on aim %", r.on_aim, 97.0, 100.0);

	/* no way to hold a frame, or no refresh to aim at: no frame is aimed */
	run(&hz100_no_hold, &slow, 0, FRAMES, FRAMES / 4, NULL, &r);
	print_case("the back end cannot hold", &r);
	expect("cannot hold", "aimed %", r.aimed, 0.0, 0.0);
	run(&vrr, &slow, 0, FRAMES, FRAMES / 4, NULL, &r);
	print_case("no steady refresh", &r);
	expect("no steady refresh", "aimed %", r.aimed, 0.0, 0.0);

	if (argc > 1) {
		struct work traced = { 0 };
		double *list;

		traced.count = trace_work(argv[1], &list);
		traced.list = list;
		if (traced.count) {
			run(&hz100, &traced, 0, traced.count, traced.count / 4,
			    NULL, &r);
			print_case("the trace's work", &r);
			run(&hz100, &traced, 60, traced.count, traced.count / 4,
			    NULL, &r);
			print_case("the trace's work, 60", &r);
			run(&hz100, &traced, 30, traced.count, traced.count / 4,
			    NULL, &r);
			print_case("the trace's work, 30", &r);
		}
		free(list);
	}
	printf(failed ? "pace_test: FAILED\n" : "pace_test: ok\n");
	return failed;
}
