/*
 * The sun and moon as the scene renderer shows them (the sky_chase setting).
 * scene.c includes this ahead of everything that reads the game's light.
 *
 * The game places its sun from its clock every frame. Read from its code,
 * the clock moves in steps of about 0.004 degrees every 60 ms, with a jump
 * of about 0.08 degrees at each Vana'diel minute (2.4 s).
 *
 * sky_chase 2 (the default) keeps a clock of our own that runs at the game
 * clock's rate and is pulled toward it over SKY_PULL seconds, and places the
 * sun from it with the game's own formula (XiArea::SetSunMoonTime). So the
 * light moves a little every frame. Where the clock's light and the game's
 * stay over SKY_OFF apart, the clock is moved to match (sky_resync), or the
 * game's light is shown when no clock time matches. The shown light never
 * jumps to either (sky_ease): it turns at most SKY_TURN a second, and over a
 * larger change it fades out and back in. FFXI_SKY_EASE=0 shows them at once,
 * the game's light as soon as the two differ. sky_chase 1
 * chases the game's light instead: after each step it turns toward it at a
 * steady rate, one step behind.
 *
 * Only the main light's direction is set. sky_turn turns any other direction
 * from the game (the second light, the sun's place) by the same rotation, so
 * sun and moon stay together. Near the horizon the main light dims to nothing
 * (sky_swap), so the swap between sun and moon is never seen. Other colours
 * are left as the game has them.
 */
#define SKY_MAIN_DIR 0x14c /* float3: main light direction (where it goes) */
#define SKY_SUN 0xa4 /* float3: the sun's place in the sky, y down */
#define SKY_SNAP 0.79f /* 45 degrees */
#define SKY_HOUR 144.0f /* seconds in a Vana'diel hour */
#define SKY_DAY 5184000 /* clock ticks in a Vana'diel day */
#define SKY_TICKS_H 216000 /* clock ticks in a Vana'diel hour */
#define SKY_ENV_TIME \
	0x1c8 /* int: the time the game's sun uses, < 0 its clock */
#define SKY_DEG 57.29578f
#define SKY_ENV_TILT 0x1cc /* int16: degrees the sun's path turns about x */
#define SKY_RATE 1500.0 /* the game's clock ticks a real second */
#define SKY_PULL 10.0 /* seconds: our clock's pull toward the game's */
#define SKY_MINUTE 3600 /* ticks: further apart, our clock takes the game's */
#define SKY_OFF 0.0524f /* 3 degrees */
#define SKY_SWAP 0.05f /* the sun's height where the main light is full */
#define SKY_TURN 0.5236f /* 30 degrees a second: the fastest turn */
#define SKY_BIG 0.4363f /* 25 degrees: a change this large fades out and in */
#define SKY_FADE 0.4f /* seconds the main light takes to fade out, or in */
#define SKY_RESYNC 2.0f /* seconds apart before the clock moves to match */
#define SKY_RESYNC_GAP 30.0f /* seconds at least between two moves */
#define SKY_UNDO 120.0f /* seconds a move back to the last place is held */
#define SKY_UNDO_TICKS 54000.0 /* a quarter hour: a move back */

static struct {
	uint32_t frame; /* the frame this was last worked out for */
	int ran; /* frame is set */
	uint32_t env;
	int have;
	float game[3]; /* the game's main light at its last step */
	float shown[3];
	float rate; /* radians a second */
	uint64_t step_at, last_at; /* the last step's time, the last frame's */
	float gap; /* seconds between the last two steps, 0 not known */
	/* the turn from the game's light to the one shown */
	float axis[3], c, s;
	/* the trace and the step log */
	float was_game[3], was_shown[3];
	int was_have;
	uint32_t steps;
	float step_max;
	uint64_t told_at;
	/* each env's colours last frame, for amb_step */
	struct {
		uint32_t env, n; /* n: the sky frame it was last seen */
		float c[6];
	} amb[64];
	uint32_t amb_frame; /* g_frame_no when last seen */
	uint32_t amb_n; /* sky frames: one per new g_frame_no */
	int amb_told;
	float amb_most;
	/* our clock (sky_clock_*) */
	double clock; /* ticks */
	int clock_have, clocked, off_told;
	float sun_up; /* our sun's height, sine; NAN not known */
	uint32_t time_env, time_was; /* the env whose time it set, its own */
	/* sky_ease */
	int eased, fading; /* eased this frame; fading out to swap */
	float fade; /* the main light's strength, 0-1 */
	float off_for; /* seconds the clock's light has been off the game's */
	double corr; /* ticks the clock moved to match the game's light */
	double corr_was; /* corr before the last move */
	float since; /* seconds since the last move */
	uint32_t resyncs;
	int held_told;
} g_sky;

static float sky_dot(const float *a, const float *b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void sky_cross(float *o, const float *a, const float *b)
{
	o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2],
	o[2] = a[0] * b[1] - a[1] * b[0];
}

/* exact for small angles too, where acos is not */
static float sky_angle(const float *a, const float *b)
{
	float x[3];

	sky_cross(x, a, b);
	return atan2f(sqrtf(sky_dot(x, x)), sky_dot(a, b));
}

/* a turned toward b by at most step radians, along the great circle */
static void sky_toward(float *a, const float *b, float step)
{
	float ang = sky_angle(a, b);

	if (ang <= step || ang < 1e-6f) {
		memcpy(a, b, 12);
		return;
	}
	float k = sinf(ang), wa = sinf(ang - step) / k, wb = sinf(step) / k;

	for (int i = 0; i < 3; ++i)
		a[i] = a[i] * wa + b[i] * wb;
	float n = sqrtf(sky_dot(a, a));

	for (int i = 0; i < 3; ++i)
		a[i] /= n;
}

#ifdef FFXI_SCENE_ENV
/* t, ticks, into [0, day) or, with half, [-day / 2, day / 2). */
static double sky_wrap(double t, int half)
{
	t = fmod(t + (half ? SKY_DAY / 2 : 0), SKY_DAY);
	if (t < 0.0)
		t += SKY_DAY;
	return half ? t - SKY_DAY / 2 : t;
}

/*
 * Our clock, in ticks of the game's day: it runs at SKY_RATE times
 * sky_clock_scale, moved by sky_clock_offset hours. At scale 1 and offset 0
 * it is pulled toward the game's clock, and takes it when they are over a
 * game minute apart (a zone change, the server setting the clock). Else it
 * runs free, a test clock.
 */
static float sky_clock(float dt)
{
#ifdef FFXI_SCENE_CLOCK
	double t = (double)(rd32(FFXI_SCENE_CLOCK) % SKY_DAY);
	float scale = gfx_fx_get("sky_clock_scale"),
	      off = gfx_fx_get("sky_clock_offset");

	if (!g_sky.clock_have) {
		g_sky.clock = t, g_sky.clock_have = 1;
	} else {
		g_sky.clock += SKY_RATE * dt * scale;
		double d = sky_wrap(t - g_sky.clock, 1);

		double pull = 1.0 - exp(-dt / SKY_PULL);

		if (scale == 1.0f && off == 0.0f)
			g_sky.clock = fabs(d) > SKY_MINUTE ?
					      t :
					      g_sky.clock + d * pull;
	}
	g_sky.clock = sky_wrap(g_sky.clock, 0);
	return (float)sky_wrap(g_sky.clock + off * SKY_TICKS_H, 0);
#else
	(void)dt;
	return NAN;
#endif
}

/*
 * The main light's direction (where it goes, as the env's +0x14c) at clock
 * t, as the game places it: the sun on a circle turned about x by the env's
 * tilt, the moon opposite. Sets g_sky.sun_up.
 */
static void sky_place(float *o, uint32_t env, float t)
{
	float a = t * (1.0f / SKY_DAY) * 6.283f,
	      tilt = (float)(int16_t)rd16(env + SKY_ENV_TILT) * 0.017452778f;
	float s[3] = { sinf(a), cosf(a) * cosf(tilt), cosf(a) * sinf(tilt) };

	g_sky.sun_up = s[1]; /* (y down: a light going down is up) */
	for (int i = 0; i < 3; ++i)
		o[i] = s[1] >= 0.0f ? s[i] : -s[i];
}

/*
 * sky_clock_game 1 hands the scene renderer's clock to the game's sun and
 * moon through the env's own time override, so the game's light (and so
 * every shadow) follows a sped-up day. The env's value is put back when
 * the key is turned off or the env changes.
 */
static void sky_clock_game(uint32_t env, float t)
{
	int on = env && !isnan(t) && gfx_fx_get("sky_clock_game") > 0.0f;

	if (g_sky.time_env && (!on || env != g_sky.time_env)) {
		if (rd32(FFXI_SCENE_ENV) == g_sky.time_env)
			wr32(g_sky.time_env + SKY_ENV_TIME, g_sky.time_was);
		g_sky.time_env = 0;
	}
	if (!on)
		return;
	if (!g_sky.time_env) {
		g_sky.time_env = env;
		g_sky.time_was = rd32(env + SKY_ENV_TIME);
		rt_log("[recomp] scene: sky: the game's sun follows sky_clock_scale %.1f\n",
		       (double)gfx_fx_get("sky_clock_scale"));
	}
	wr32(env + SKY_ENV_TIME, (uint32_t)t);
}

/*
 * The trace's light columns, and once a minute a log line of the game's own
 * steps. g is the game's main light this frame, shown the light drawn;
 * NULL when there is none.
 */
static void sky_watch(const float *g, const float *shown, uint64_t now)
{
	float step = 0.0f;

	if (g && g_sky.was_have) {
		step = sky_angle(g_sky.was_game, g);
		if (step > 1e-7f) {
			++g_sky.steps;
			if (step > g_sky.step_max)
				g_sky.step_max = step;
		}
	}
	if (!g_sky.told_at)
		g_sky.told_at = now;
	if (now - g_sky.told_at >= 60000000000ull) {
		double span = (double)(now - g_sky.told_at) * 1e-9;

		if (g_sky.steps)
			rt_log("[recomp] scene: sky: the game's light stepped %u times in %.0f s, largest %.3f degrees, %.3f s apart on average\n",
			       g_sky.steps, span,
			       (double)(g_sky.step_max * SKY_DEG),
			       span / g_sky.steps);
		g_sky.told_at = now, g_sky.steps = 0, g_sky.step_max = 0.0f;
	}
	if (gfx_tracing && g) {
		gfx_trace.scene.game_step = g_sky.was_have ? step * SKY_DEG :
							     NAN;
		gfx_trace.scene.sun_step =
			g_sky.was_have ?
				sky_angle(g_sky.was_shown, shown) * SKY_DEG :
				NAN;
		gfx_trace.scene.sun_lag = sky_angle(shown, g) * SKY_DEG;
	}
	g_sky.was_have = g != NULL;
	if (g)
		memcpy(g_sky.was_game, g, 12),
			memcpy(g_sky.was_shown, shown, 12);
}

#endif

/*
 * The trace's amb_step: the largest change of any ambient or sun colour
 * channel (0-1) since the last frame, over every env the frame's draws use.
 * Each env is matched to itself, since each light tree node has its own.
 */
static void sky_colours(uint32_t env, const float *amb, const float *sun)
{
	float c[6] = { amb[0], amb[1], amb[2], sun[0], sun[1], sun[2] };
	int at = -1, empty = -1;

	/*
	 * g_frame_no can step more than once a frame, so count frames here.
	 * The first traced frame logs the step, once.
	 */
	if (g_sky.amb_frame != g_frame_no) {
		if (gfx_tracing && !g_sky.amb_told && g_sky.amb_n) {
			g_sky.amb_told = 1;
			fprintf(stderr,
				"[recomp] scene: amb_step: frame counter moved %u since the last frame\n",
				g_frame_no - g_sky.amb_frame);
		}
		g_sky.amb_frame = g_frame_no;
		++g_sky.amb_n;
		g_sky.amb_most = -1.0f;
	}
	for (int i = 0; i < 64 && at < 0; ++i) {
		if (g_sky.amb[i].env == env)
			at = i;
		else if (empty < 0 && (!g_sky.amb[i].env ||
				       g_sky.amb[i].n + 2 < g_sky.amb_n))
			empty = i;
	}
	if (at < 0) {
		if (empty < 0)
			return;
		g_sky.amb[empty].env = env;
		g_sky.amb[empty].n = g_sky.amb_n;
		memcpy(g_sky.amb[empty].c, c, sizeof c);
		return;
	}
	if (g_sky.amb[at].n == g_sky.amb_n)
		return;
	if (g_sky.amb[at].n + 1 == g_sky.amb_n) {
		for (int i = 0; i < 6; ++i)
			g_sky.amb_most =
				fmaxf(g_sky.amb_most,
				      fabsf(c[i] - g_sky.amb[at].c[i]));
		if (gfx_tracing)
			gfx_trace.scene.amb_step = g_sky.amb_most;
	}
	g_sky.amb[at].n = g_sky.amb_n;
	memcpy(g_sky.amb[at].c, c, sizeof c);
}

#ifdef FFXI_SCENE_ENV
/* The turn from the game's light g to the shown one, for sky_turn. */
static void sky_set_turn(const float *g)
{
	float ax[3];

	sky_cross(ax, g, g_sky.shown);
	float s = sqrtf(sky_dot(ax, ax));

	if (s > 1e-7f) {
		for (int i = 0; i < 3; ++i)
			g_sky.axis[i] = ax[i] / s;
		g_sky.s = s, g_sky.c = sky_dot(g, g_sky.shown);
	}
}

/*
 * sky_chase 2: the shown light from our clock. With the game's clock (scale
 * 1, offset 0) it takes the game's sun or moon as the game does, and the
 * game's light where the two are over SKY_OFF apart. A test clock is shown
 * as it is.
 */
static int sky_ease_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_SKY_EASE");

		on = !e || strcmp(e, "0");
	}
	return on;
}

/*
 * The clock's light at t moved by g_sky.corr, as the game would show it: its
 * sun or moon as g has it.
 */
static void sky_clock_light(float *o, uint32_t env, const float *g, float t,
			    int test)
{
	sky_place(o, env, (float)sky_wrap(t + g_sky.corr, 0));
	if (!test && sky_dot(o, g) < 0.0f)
		for (int i = 0; i < 3; ++i)
			o[i] = -o[i]; /* the game swapped sooner or later */
}

/*
 * Move the clock (g_sky.corr) so it places the light at g, the game's: its sun
 * at g, or its moon there, whichever time is nearer the clock as moved now.
 * apart is how far off it is now. Returns 1 when moved, 0 when no time on
 * the sun's path gives g, -1 when held: within SKY_RESYNC_GAP of the last
 * move, or back to where that move came from within SKY_UNDO. The game's
 * light wanders for a while after its clock is set, and following it there
 * and back moved the clock 3 hours each way.
 */
static int sky_resync(uint32_t env, const float *g, float t, float apart)
{
	float tilt = (float)(int16_t)rd16(env + SKY_ENV_TILT) * 0.017452778f;
	double now = t + g_sky.corr, best = 0.0;
	float after = 0.0f;
	int found = 0;

	for (int k = 0; k < 2; ++k) {
		float s[3] = { k ? -g[0] : g[0], k ? -g[1] : g[1],
			       k ? -g[2] : g[2] };
		float a = atan2f(s[0], s[1] * cosf(tilt) + s[2] * sinf(tilt));
		double c = sky_wrap(a / 6.283 * SKY_DAY - now, 1);
		float o[3], off;

		sky_place(o, env, (float)sky_wrap(now + c, 0));
		off = sky_angle(o, g);
		if (off <= SKY_OFF && (!found || fabs(c) < fabs(best)))
			best = c, after = off, found = 1;
	}
	if (!found)
		return 0;
	double to = g_sky.corr + best;
	int back = fabs(sky_wrap(to - g_sky.corr_was, 1)) < SKY_UNDO_TICKS;

	if (g_sky.resyncs && (g_sky.since < SKY_RESYNC_GAP ||
			      (back && g_sky.since < SKY_UNDO))) {
		if (!g_sky.held_told)
			rt_log("[recomp] scene: sky: a %+.2f hour move to match the game's light held, %.0f s after the last\n",
			       best / SKY_TICKS_H, (double)g_sky.since);
		g_sky.held_told = 1;
		return -1;
	}
	rt_log("[recomp] scene: sky: the clock moves %+.2f hours to match the game's light (%.1f degrees off before, %.1f after)\n",
	       best / SKY_TICKS_H, (double)(apart * SKY_DEG),
	       (double)(after * SKY_DEG));
	g_sky.resyncs++;
	g_sky.corr_was = g_sky.corr, g_sky.corr = to;
	g_sky.since = 0.0f, g_sky.held_told = 0;
	return 1;
}

/*
 * Turn the shown light toward to at SKY_TURN a second. Over SKY_BIG apart,
 * fade the main light out, take to, and fade back in.
 */
static void sky_ease(const float *to, float dt)
{
	g_sky.eased = 1;
	if (!g_sky.have) {
		memcpy(g_sky.shown, to, 12);
		g_sky.fade = 1.0f, g_sky.fading = 0;
		return;
	}
	if (!g_sky.fading && sky_angle(g_sky.shown, to) > SKY_BIG)
		g_sky.fading = 1;
	if (g_sky.fading) {
		g_sky.fade -= dt / SKY_FADE;
		if (g_sky.fade <= 0.0f) {
			memcpy(g_sky.shown, to, 12);
			g_sky.fade = 0.0f, g_sky.fading = 0;
		}
		return;
	}
	sky_toward(g_sky.shown, to, SKY_TURN * dt);
	g_sky.fade = fminf(1.0f, g_sky.fade + dt / SKY_FADE);
}

static void sky_from_clock(uint32_t env, const float *g, float t, float dt)
{
	float o[3];
	int test = gfx_fx_get("sky_clock_scale") != 1.0f ||
		   gfx_fx_get("sky_clock_offset") != 0.0f;
	int ease = sky_ease_on() && !test;

	if (!ease || !g_sky.have)
		g_sky.corr = g_sky.corr_was = 0.0, g_sky.off_for = 0.0f,
		g_sky.resyncs = 0;
	g_sky.since += dt;
	sky_clock_light(o, env, g, t, test);
	float apart = sky_angle(o, g);

	if (ease) {
		/* A short difference is the game's light stepping. */
		int r = 0;

		g_sky.off_for = apart > SKY_OFF ? g_sky.off_for + dt : 0.0f;
		if (g_sky.off_for > SKY_RESYNC)
			r = sky_resync(env, g, t, apart);
		if (r > 0) {
			sky_clock_light(o, env, g, t, test);
			apart = sky_angle(o, g), g_sky.off_for = 0.0f;
		}
		/* Held, the clock's light is shown, not the game's. */
		g_sky.clocked = g_sky.off_for <= SKY_RESYNC || r < 0;
	} else
		g_sky.clocked = test || apart <= SKY_OFF;
	if (!g_sky.clocked && !g_sky.off_told) {
		g_sky.off_told = 1;
		rt_log("[recomp] scene: sky: the clock's light is %.1f degrees off the game's; the game's is shown\n",
		       (double)(apart * SKY_DEG));
	}
	if (ease)
		sky_ease(g_sky.clocked ? o : g, dt);
	else
		memcpy(g_sky.shown, g_sky.clocked ? o : g, 12);
	g_sky.have = 1, g_sky.env = env;
	sky_set_turn(g);
}

/* sky_chase 1: turns the shown light toward g, the game's, for this frame. */
static void sky_chase(uint32_t env, const float *g, uint64_t now, float dt)
{
	float jump = g_sky.have ? sky_angle(g_sky.game, g) : 0.0f;

	if (!g_sky.have || env != g_sky.env || jump >= SKY_SNAP) {
		memcpy(g_sky.game, g, 12), memcpy(g_sky.shown, g, 12);
		g_sky.env = env, g_sky.have = 1;
		g_sky.rate = 0.0f, g_sky.gap = 0.0f, g_sky.step_at = now;
		return;
	}
	if (jump > 1e-4f) {
		float gap = (float)((double)(now - g_sky.step_at) * 1e-9);
		/*
		 * The first step after a snap has no gap to go by, so it
		 * takes a Vana'diel hour.
		 */
		float due = g_sky.gap > 0.0f ? g_sky.gap : SKY_HOUR;

		g_sky.gap = gap, g_sky.step_at = now;
		memcpy(g_sky.game, g, 12);
		g_sky.rate =
			sky_angle(g_sky.shown, g) / (due > 0.02f ? due : 0.02f);
	}
	sky_toward(g_sky.shown, g, g_sky.rate * (dt > 0.25f ? 0.25f : dt));
	sky_set_turn(g);
}
#endif

static void sky_frame(void)
{
	if (g_sky.ran && g_sky.frame == g_frame_no)
		return;
	g_sky.frame = g_frame_no, g_sky.ran = 1;
	g_sky.c = 1.0f, g_sky.s = 0.0f;
#ifdef FFXI_SCENE_ENV
	uint32_t env = rd32(FFXI_SCENE_ENV);
	uint32_t rec = env ? rd32(env + 0x18) : 0;
	float g[3] = { env ? rdf32(env + SKY_MAIN_DIR) : 0.0f,
		       env ? rdf32(env + SKY_MAIN_DIR + 4) : 0.0f,
		       env ? rdf32(env + SKY_MAIN_DIR + 8) : 0.0f };
	float n = sqrtf(sky_dot(g, g));
	uint64_t now = gfx_now_ns();
	float dt = g_sky.last_at ?
			   (float)((double)(now - g_sky.last_at) * 1e-9) :
			   0.0f;
	float clock = sky_clock(dt > 0.25f ? 0.25f : dt);
	float mode = gfx_fx_get("sky_chase");

	g_sky.last_at = now;
	g_sky.clocked = 0, g_sky.sun_up = NAN, g_sky.eased = 0;
	sky_clock_game(env, clock);
	if (gfx_tracing && !isnan(clock))
		gfx_trace.scene.sky_hour = clock / (float)SKY_TICKS_H;
	if (!env || (rec && (rd8(rec) & 1)) || !(n > 1e-6f)) {
		g_sky.have = 0;
		sky_watch(NULL, NULL, now);
		return;
	}
	for (int i = 0; i < 3; ++i)
		g[i] /= n;
	if (mode >= 1.5f && !isnan(clock) &&
	    (int32_t)rd32(env + SKY_ENV_TIME) < 0)
		sky_from_clock(env, g, clock, dt > 0.25f ? 0.25f : dt);
	else if (mode >= 1.5f && !isnan(clock) && g_sky.time_env == env)
		/* the override is ours */
		sky_from_clock(env, g, clock, dt > 0.25f ? 0.25f : dt);
	else if (mode > 0.0f)
		sky_chase(env, g, now, dt);
	else
		g_sky.have = 0;
	sky_watch(g, g_sky.have ? g_sky.shown : g, now);
	if (gfx_tracing && g_sky.eased)
		gfx_trace.scene.sun_fade = g_sky.fade;
#endif
}

/* Turns v, a direction or place from the game's sky, as the light is shown. */
static void sky_turn(float *v)
{
	sky_frame();
	if (!g_sky.have || g_sky.s == 0.0f)
		return;
	const float *k = g_sky.axis;
	float c = g_sky.c, s = g_sky.s, kv = sky_dot(k, v);
	float x[3];

	sky_cross(x, k, v);

	for (int i = 0; i < 3; ++i)
		v[i] = v[i] * c + x[i] * s + k[i] * kv * (1.0f - c);
}

/*
 * The main light's colour share near the horizon: 0 where the sun crosses it
 * (the game swaps sun and moon there), 1 at SKY_SWAP and beyond. 1 without
 * our clock. Times the fade of a large change (sky_ease).
 */
static float sky_swap(void)
{
	float k = 1.0f;

	sky_frame();
	if (g_sky.clocked && !isnan(g_sky.sun_up)) {
		float t = fabsf(g_sky.sun_up) / SKY_SWAP;

		t = t > 1.0f ? 1.0f : t;
		k = t * t * (3.0f - 2.0f * t);
	}
	return g_sky.eased ? k * g_sky.fade : k;
}

/* The sun's height in the sky as shown (y down, as the game's). */
static float sky_sun_y(uint32_t env)
{
	float p[3] = { rdf32(env + SKY_SUN), rdf32(env + SKY_SUN + 4),
		       rdf32(env + SKY_SUN + 8) };

	sky_turn(p);
	return p[1];
}
