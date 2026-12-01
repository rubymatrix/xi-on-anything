/*
 * Levers: the Wii's switches by name, set at the start or swapped within one
 * run for an A/B. This header reads no guest memory, so tests/wii/levers_test.c
 * runs it on the host. It holds the registry, the FFXI_LEVERS and FFXI_LEVER_AB
 * parsers, the A/B's schedule and window figures, and the nearest-first order.
 * host/levers.inc applies the levers.
 *
 * A lever is runtime (set between two frames) or boot (an environment variable
 * read at the start). "on" is the PS2's behaviour, "off" the other value. A
 * lever that leaves state behind asks the A/B for a longer settle. One that
 * acts on an event is set once and refused by an A/B.
 *
 * FFXI_LEVERS="name=value,..." sets levers at the start. A runtime value is
 * applied at the first frame it can be and held there.
 *
 * FFXI_LEVER_AB="<arm>,<arm>,...;period=<s>;settle=<s>;..." swaps them in one
 * run. An arm is a lever or several joined by '+'; a member is "name",
 * "name=<on>" or "name=<off>:<on>". The states are the baseline, each arm alone
 * and, with all=1, every arm. order=alt (the default) puts a baseline between
 * every two arms; shuffle and rr run each state once a cycle. Options: period
 * (8 s), settle (2 s), settlef (3 frames), minframes (3), all, order, seed (1),
 * cycles (0: until the run ends), delay (10 s after the first zone-in), hold
 * (10 s after any zone-in). A zone-in closes the window it falls in. Each
 * window ends in one "[lever] window" line that tools/lever_ab.py fits against
 * the baselines around it.
 */
#pragma once

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the registry ---- */
enum {
	LV_RUNTIME = 0,
	LV_BOOT = 1,
	LV_NAME = 40,
	/* the fixed levers and those made from a pattern */
	LV_MAX = 96,
};

/* set's results */
enum {
	LV_OK = 0,
	/* not yet (no Config, no device): tried again next frame */
	LV_LATER = -1,
	/* not in this build, out of range, or not armed at boot */
	LV_NEVER = -2,
};

struct Lever {
	char name[LV_NAME];
	const char *alias; /* another name, or NULL */
	const char *desc; /* what 1 (or the value) does */
	int kind; /* LV_RUNTIME, LV_BOOT */
	const char *def; /* the build's own value, in words */
	int has_off; /* off is fixed (a switch); else the value the A/B found */
	double off, on; /* off: not the PS2's; on: the PS2's behaviour */

	/*
	 * LV_BOOT: the variable set; LV_RUNTIME: one the lever needs at boot to
	 * be armed (or NULL)
	 */
	const char *env;
	/*
	 * LV_AB_OK, or LV_AB_NO: set once (FFXI_LEVERS), never swapped by an
	 * A/B
	 */
	const char *arm; /* that variable's value to arm it */
	int (*set)(const struct Lever *l, double v, char *why,
		   size_t n); /* LV_RUNTIME */
	int (*get)(const struct Lever *l, double *v); /* 1 known */
	int id; /* a pattern's number (cfg<id>) */
	char key[32]; /* a pattern's name (gx.<key>, env.<key>) */
	int ab;
	/*
	 * an A/B with it settles at least this long after each state is set (0:
	 * the A/B's own)
	 */
	float settle_s;
	float period_s; /* ... and its windows are at least this long */
};

enum {
	LV_AB_OK = 0,
	LV_AB_NO = 1,
};

struct LvReg {
	struct Lever l[LV_MAX];
	int n;
	/* a name no lever has: one made from a pattern into *out (1), or 0 */
	int (*pattern)(const char *name, struct Lever *out);
};

static inline struct Lever *lv_add(struct LvReg *r, const struct Lever *l)
{
	if (r->n >= LV_MAX)
		return NULL;
	r->l[r->n] = *l;
	return &r->l[r->n++];
}

static inline struct Lever *lv_find(struct LvReg *r, const char *name)
{
	for (int i = 0; i < r->n; ++i)
		if (!strcmp(r->l[i].name, name) ||
		    (r->l[i].alias && !strcmp(r->l[i].alias, name)))
			return &r->l[i];
	struct Lever made;

	memset(&made, 0, sizeof(made));
	if (r->pattern && strlen(name) < LV_NAME && r->pattern(name, &made)) {
		snprintf(made.name, sizeof(made.name), "%s", name);
		return lv_add(r, &made);
	}
	return NULL;
}

/*
 * a value: a number (1, 0.7, -3), or on/off/yes/no/true/false; 0 if it is none
 */
static inline int lv_value(const char *s, double *v)
{
	if (!s || !*s)
		return 0;
	if (!strcmp(s, "on") || !strcmp(s, "yes") || !strcmp(s, "true"))
		return *v = 1.0, 1;
	if (!strcmp(s, "off") || !strcmp(s, "no") || !strcmp(s, "false"))
		return *v = 0.0, 1;
	char *end;
	double d = strtod(s, &end);

	if (end == s || *end)
		return 0;
	return *v = d, 1;
}

/* ---- FFXI_LEVERS: "name=value,name=value" ---- */
struct LvSetting {
	char name[LV_NAME];
	char val[48]; /* as given ("" for a bare name: on) */
};

/*
 * the settings of s (',' or ' ' between them) into out: their count, or -1 with
 * err said
 */
static inline int lv_parse_settings(const char *s, struct LvSetting *out,
				    int max, char *err, size_t errn)
{
	int n = 0;

	if (err && errn)
		err[0] = 0;
	while (s && *s) {
		while (*s == ',' || *s == ' ' || *s == '\t')
			++s;
		if (!*s)
			break;
		const char *e = s;

		while (*e && *e != ',' && *e != ' ' && *e != '\t')
			++e;
		const char *eq = memchr(s, '=', (size_t)(e - s));
		size_t nl = (size_t)((eq ? eq : e) - s),
		       vl = eq ? (size_t)(e - eq - 1) : 0;
		if (!nl || nl >= LV_NAME || vl >= sizeof(out[0].val)) {
			if (err)
				snprintf(
					err, errn,
					"\"%.*s\": a name of 1-%d characters and a value of at most %d",
					(int)(e - s), s, LV_NAME - 1,
					(int)sizeof(out[0].val) - 1);
			return -1;
		}
		if (n >= max) {
			if (err)
				snprintf(err, errn, "more than %d settings",
					 max);
			return -1;
		}
		memcpy(out[n].name, s, nl), out[n].name[nl] = 0;
		if (eq)
			memcpy(out[n].val, eq + 1, vl);
		out[n].val[vl] = 0;
		++n;
		s = e;
	}
	return n;
}

/* ---- FFXI_LEVER_AB's arms and options ---- */
enum {
	LV_ARMS = 12, /* arms in one A/B */
	LV_MEMBERS = 8, /* levers in one arm */
	LV_STATES = LV_ARMS + 2,
};

struct LvMember {
	char name[LV_NAME];
	int has_off, has_on;
	double off, on;
};

struct LvArm {
	struct LvMember m[LV_MEMBERS];
	int n;
	char label[64]; /* the names joined by '+' */
};

/* struct LvAbSpec.order */
enum {
	/* base, arm, base, arm, ...: the arms shuffled each cycle */
	LV_ORDER_ALT = 0,
	LV_ORDER_SHUFFLE = 1, /* every state once a cycle, shuffled */
	LV_ORDER_RR = 2, /* every state once a cycle, in turn */
};

struct LvAbSpec {
	struct LvArm arm[LV_ARMS];
	int narms;
	double period_s, delay_s, hold_s, settle_s;
	int settle_frames, minframes, all, order, cycles;
	uint32_t seed;
};

static inline void lv_ab_defaults(struct LvAbSpec *s)
{
	memset(s, 0, sizeof(*s));
	s->period_s = 8.0, s->delay_s = 10.0, s->hold_s = 10.0,
	s->settle_s = 2.0;
	s->settle_frames = 3, s->minframes = 3, s->order = LV_ORDER_ALT,
	s->seed = 1;
}

/* one member "name", "name=<on>" or "name=<off>:<on>" */
static inline int lv_parse_member(const char *s, size_t len, struct LvMember *m,
				  char *err, size_t errn)
{
	memset(m, 0, sizeof(*m));
	const char *eq = memchr(s, '=', len);
	size_t nl = eq ? (size_t)(eq - s) : len;

	if (!nl || nl >= LV_NAME)
		return snprintf(err, errn,
				"\"%.*s\": no lever name, or a name too long",
				(int)len, s),
		       -1;
	memcpy(m->name, s, nl);
	m->name[nl] = 0;
	if (!eq)
		return 0;
	char v[64];
	size_t vl = len - nl - 1;

	if (!vl || vl >= sizeof(v))
		return snprintf(err, errn,
				"\"%.*s\": no value, or one too long", (int)len,
				s),
		       -1;
	memcpy(v, eq + 1, vl);
	v[vl] = 0;
	char *colon = strchr(v, ':');

	if (colon) {
		*colon = 0;
		if (!lv_value(v, &m->off) || !lv_value(colon + 1, &m->on))
			return snprintf(err, errn,
					"\"%.*s\": <off>:<on> are numbers",
					(int)len, s),
			       -1;
		m->has_off = m->has_on = 1;
		return 0;
	}
	if (!lv_value(v, &m->on))
		return snprintf(err, errn,
				"\"%.*s\": the value is a number (or on/off)",
				(int)len, s),
		       -1;
	m->has_on = 1;
	return 0;
}

static inline int lv_ab_option(struct LvAbSpec *s, const char *k, size_t kl,
			       const char *v, size_t vl, char *err, size_t errn)
{
	char val[32];

	if (!vl || vl >= sizeof(val))
		return snprintf(err, errn, "option \"%.*s\" has no value",
				(int)kl, k),
		       -1;
	memcpy(val, v, vl);
	val[vl] = 0;
#define LV_KEY(name) (kl == sizeof(name) - 1 && !memcmp(k, name, kl))
	if (LV_KEY("order")) {
		if (!strcmp(val, "alt"))
			s->order = LV_ORDER_ALT;
		else if (!strcmp(val, "shuffle"))
			s->order = LV_ORDER_SHUFFLE;
		else if (!strcmp(val, "rr"))
			s->order = LV_ORDER_RR;
		else
			return snprintf(err, errn,
					"order is alt, shuffle or rr"),
			       -1;
		return 0;
	}
	double d;

	if (!lv_value(val, &d))
		return snprintf(err, errn,
				"option %.*s: \"%s\" is not a number", (int)kl,
				k, val),
		       -1;
	if (LV_KEY("period"))
		s->period_s = d;
	else if (LV_KEY("settle"))
		s->settle_s = d;
	else if (LV_KEY("settlef"))
		s->settle_frames = (int)d;
	else if (LV_KEY("minframes"))
		s->minframes = (int)d;
	else if (LV_KEY("all"))
		s->all = d != 0;
	else if (LV_KEY("seed"))
		s->seed = (uint32_t)d;
	else if (LV_KEY("cycles"))
		s->cycles = (int)d;
	else if (LV_KEY("delay"))
		s->delay_s = d;
	else if (LV_KEY("hold"))
		s->hold_s = d;
	else
		return snprintf(
			       err, errn,
			       "no option \"%.*s\" (period, settle, settlef, minframes, all, order, seed, cycles, delay, hold)",
			       (int)kl, k),
		       -1;
#undef LV_KEY
	if (s->period_s < 0.5 || s->period_s > 3600 || s->settle_s < 0 ||
	    s->settle_s > 3600 || s->settle_frames < 0 ||
	    s->settle_frames > 100000 || s->minframes < 1 || s->cycles < 0 ||
	    s->delay_s < 0 || s->hold_s < 0)
		return snprintf(err, errn, "option %.*s=%s out of range",
				(int)kl, k, val),
		       -1;
	return 0;
}

/* "a,b=1,c=0:2+d;period=8;settle=10" into *s (defaults first); 0, or -1 with err said */
static inline int lv_ab_parse(const char *text, struct LvAbSpec *s, char *err,
			      size_t errn)
{
	lv_ab_defaults(s);
	if (err && errn)
		err[0] = 0;
	if (!text || !*text)
		return snprintf(err, errn, "empty"), -1;
	const char *semi = strchr(text, ';');
	const char *arms_end = semi ? semi : text + strlen(text);
	/* the arms: ',' between them, '+' between an arm's levers */
	for (const char *c = text; c < arms_end;) {
		while (c < arms_end && (*c == ',' || *c == ' '))
			++c;
		if (c >= arms_end)
			break;
		const char *e = c;

		while (e < arms_end && *e != ',')
			++e;
		if (s->narms >= LV_ARMS)
			return snprintf(err, errn, "more than %d arms",
					LV_ARMS),
			       -1;
		struct LvArm *a = &s->arm[s->narms++];

		memset(a, 0, sizeof(*a));
		for (const char *p = c; p < e;) {
			const char *q = p;

			while (q < e && *q != '+')
				++q;
			if (a->n >= LV_MEMBERS)
				return snprintf(
					       err, errn,
					       "more than %d levers in one arm",
					       LV_MEMBERS),
				       -1;
			if (q == p || (q < e && q + 1 == e))
				return snprintf(err, errn,
						"an empty lever in \"%.*s\"",
						(int)(e - c), c),
				       -1;
			if (lv_parse_member(p, (size_t)(q - p), &a->m[a->n],
					    err, errn) < 0)
				return -1;
			size_t at = strlen(a->label),
			       nl = strlen(a->m[a->n].name);
			if (at + (a->n ? 1 : 0) + nl < sizeof(a->label)) {
				if (a->n)
					a->label[at++] = '+';
				memcpy(a->label + at, a->m[a->n].name, nl + 1);
			}
			a->n++;
			p = q < e ? q + 1 : q;
		}
		c = e;
	}
	if (!s->narms)
		return snprintf(err, errn, "no arm"), -1;
	for (int i = 0; i < s->narms; ++i)
		for (int j = 0; j < i; ++j)
			if (!strcmp(s->arm[i].label, s->arm[j].label)) {
				char label[sizeof(s->arm[i].label)];

				memcpy(label, s->arm[i].label, sizeof(label));
				return snprintf(err, errn, "arm %s twice",
						label),
				       -1;
			}
	/* the options */
	for (const char *c = semi; c && *c;) {
		while (*c == ';' || *c == ' ')
			++c;
		if (!*c)
			break;
		const char *e = c;

		while (*e && *e != ';')
			++e;
		const char *eq = memchr(c, '=', (size_t)(e - c));

		if (!eq)
			return snprintf(err, errn,
					"option \"%.*s\" is <name>=<value>",
					(int)(e - c), c),
			       -1;
		if (lv_ab_option(s, c, (size_t)(eq - c), eq + 1,
				 (size_t)(e - eq - 1), err, errn) < 0)
			return -1;
		c = e;
	}
	if (s->settle_s >= s->period_s)
		return snprintf(
			       err, errn,
			       "settle (%g s) is the period (%g s) or more: nothing measured",
			       s->settle_s, s->period_s),
		       -1;
	return 0;
}

/* ---- the schedule ---- */
/*
 * state 0 the baseline, 1..narms that arm on alone, narms + 1 every arm on
 * (all=1)
 */
static inline int lv_states(const struct LvAbSpec *s)
{
	return 1 + s->narms + (s->all ? 1 : 0);
}

static inline int lv_state_arm_on(const struct LvAbSpec *s, int state, int arm)
{
	return state == arm + 1 || (s->all && state == s->narms + 1);
}

static inline void lv_state_label(const struct LvAbSpec *s, int state,
				  char *out, size_t n)
{
	if (state == 0)
		snprintf(out, n, "base");
	else if (state <= s->narms)
		snprintf(out, n, "%s", s->arm[state - 1].label);
	else
		snprintf(out, n, "all");
}

/*
 * the Wii's `layout` lever: tag is xi_wii_layout's address, the order file's
 * hash in a DOL linked with an order (build_wii.py host --layout), 0 in a
 * default link. The link decides it: setting the value it has is accepted, the
 * other refused as build time. Here so that tests/wii/levers_test.c checks them
 * without the Wii's build
 */
static inline int lv_layout_check(unsigned int tag, double v, char *why,
				  size_t n)
{
	if ((v != 0) == (tag != 0))
		return LV_OK;
	snprintf(
		why, n,
		"build time: this DOL was linked %s (build_wii.py host --layout, XI_WII_LAYOUT)",
		tag ? "with an order" : "in the default order");
	return LV_NEVER;
}
static inline const char *lv_layout_def(unsigned int tag)
{
	return tag ? "1 (this DOL linked with an order: build_wii.py host --layout)" :
		     "0 (this DOL in the default order; XI_WII_LAYOUT at the build)";
}
static inline int lv_layout_line(unsigned int tag, char *out, size_t n)
{
	if (tag)
		return snprintf(
			out, n,
			"[lever] layout: .text in a profile's order (order %08x: build_wii.py host --layout)\n",
			tag);
	return snprintf(out, n, "[lever] layout: .text in the default order\n");
}

/*
 * (the Wii) whether a lever's set ends Z4's records (gfx_gx_zone4_flush: a
 * switch moved the picture's state, the records of before another state's). Not
 * the levers that choose how a record is drawn, whose records stay true under
 * either value: gxzone4 (paused or not), gxzone4raw (raw lists, the hoist),
 * z4neg, and zpkt; zpktx; cpkt (the characters' records stay true
 * under either value, kept across its A/B as the design's section 9 has it) and
 * cpktpal (likewise, the palette groups' records). Here so that
 * tests/wii/levers_test.c checks it without the Wii's build
 */
static inline int lv_flushes_zone4(const char *name)
{
	return strcmp(name, "gxzone4") != 0 &&
	       strcmp(name, "gxzone4raw") != 0 && strcmp(name, "z4neg") != 0 &&
	       strcmp(name, "zpkt") != 0 && strcmp(name, "zpktx") != 0 &&
	       strcmp(name, "zpktfast") != 0 && strcmp(name, "cpkt") != 0 &&
	       strcmp(name, "cpktpal") != 0;
}

/*
 * a window's frames: their times (the first LV_WIN_MS for the percentiles), the
 * device's counts, the scene
 */
enum {
	LV_WIN_MS = 2048,
	/*
	 * A frame this long is a load (a zone's, a model's, a menu's), not the
	 * scene's cost, and flags its window: LV_STALL_K times the window's
	 * median, and at least LV_STALL_MIN_MS.
	 */
	LV_STALL_K = 5,
	LV_STALL_MIN_MS = 1000,
};

/* a window's flags */
enum {
	LV_F_ZONED = 1, /* a zone-in fell in it */
	LV_F_STALL = 2, /* a frame of a load (lv_stall_ms) */
	/* a lever of the state was not set (not yet, or refused) */
	LV_F_SETERR = 4,
	LV_F_SHORT = 8, /* fewer frames than minframes (closed by a zone-in) */
};

struct LvSample {
	/* characters drawn this frame (XiActor::SysDraw's count, 0x1048b500) */
	double frame_ms; /* since the frame before */
	uint32_t draws, verts; /* the device's, this frame */
	uint32_t chars;
	/* the pager's data-fault time so far (Wii), cumulative; < 0 none */
	int zone; /* the zone (the last zone-in's), -1 not known */
	int zoned; /* a new zone-in was seen this frame */
	double faults_ms;
	/*
	 * actors in the game's list (drawn or not: what no lever moves, the
	 * scene), -1 not known
	 */
	int actors;
	/*
	 * buffers in DISPBUFF, the display list the actors' objects are made
	 * from (dispobj's cap leaves them), -1 not known
	 */
	int buffers;
};

struct LvWin {
	int n; /* the window's number */
	int state;
	/*
	 * the state before it (its after-effects, if any, fall in this window),
	 * -1 none
	 */
	int prev;
	uint32_t frames;
	double sum_ms, max_ms;
	float ms[LV_WIN_MS];
	uint64_t draws, verts, chars;
	uint32_t chars_max;
	uint64_t actors; /* summed over the frames that knew it */
	uint32_t actors_n;
	uint64_t buffers; /* likewise */
	uint32_t buffers_n;
	int zone;
	/* the pager's time at the window's measured start and end */
	double faults0, faults1;
	uint64_t t_set, t0, t1; /* ms: set, measured from, to */
	unsigned int flags;
};

struct LvWinSum {
	double mean, med, p90, max;
	double draws, verts, chars; /* a frame */
	double faults_per_s; /* < 0 none */
	double secs;
	double actors; /* a frame, < 0 not known */
	double buffers; /* a frame, < 0 not known */
};

static inline int lv_cmp_float(const void *a, const void *b)
{
	float x = *(const float *)a, y = *(const float *)b;

	return x < y ? -1 : x > y;
}

/* the q-quantile (0..1) of v[0..n) sorted: the nearest rank */
static inline double lv_quantile_sorted(const float *v, uint32_t n, double q)
{
	if (!n)
		return 0.0;
	double r = q * (double)n;
	uint32_t k = (uint32_t)ceil(r);

	k = k < 1 ? 1 : k > n ? n : k;
	return v[k - 1];
}

static inline void lv_win_sum(const struct LvWin *w, struct LvWinSum *s)
{
	memset(s, 0, sizeof(*s));
	s->faults_per_s = -1.0, s->actors = -1.0, s->buffers = -1.0;
	if (!w->frames)
		return;
	uint32_t k = w->frames < LV_WIN_MS ? w->frames : LV_WIN_MS;
	static float tmp[LV_WIN_MS];

	memcpy(tmp, w->ms, k * sizeof(*tmp));
	qsort(tmp, k, sizeof(*tmp), lv_cmp_float);
	s->mean = w->sum_ms / w->frames;
	s->med = lv_quantile_sorted(tmp, k, 0.5);
	s->p90 = lv_quantile_sorted(tmp, k, 0.9);
	s->max = w->max_ms;
	s->draws = (double)w->draws / w->frames,
	s->verts = (double)w->verts / w->frames,
	s->chars = (double)w->chars / w->frames;
	s->secs = (double)(w->t1 - w->t0) / 1000.0;
	if (w->faults0 >= 0 && w->faults1 >= w->faults0 && s->secs > 0)
		s->faults_per_s = (w->faults1 - w->faults0) / s->secs;
	if (w->actors_n)
		s->actors = (double)w->actors / w->actors_n;
	if (w->buffers_n)
		s->buffers = (double)w->buffers / w->buffers_n;
}

/*
 * a frame of a load in w: one of LV_STALL_K times the window's median and
 * LV_STALL_MIN_MS or more
 */
static inline double lv_stall_ms(const struct LvWin *w)
{
	struct LvWinSum s;

	lv_win_sum(w, &s);
	double t = LV_STALL_K * s.med;

	return t > LV_STALL_MIN_MS ? t : LV_STALL_MIN_MS;
}

/* the line every window ends in (tools/lever_ab.py reads it) */
static inline int lv_win_line(const struct LvAbSpec *spec,
			      const struct LvWin *w, char *out, size_t n)
{
	struct LvWinSum s;

	lv_win_sum(w, &s);
	char label[80], prev[80] = "-", flags[64] = "", actors[24] = "-",
			buffers[24] = "-";
	lv_state_label(spec, w->state, label, sizeof(label));
	if (w->prev >= 0)
		lv_state_label(spec, w->prev, prev, sizeof(prev));
	if (s.actors >= 0)
		snprintf(actors, sizeof(actors), "%.1f", s.actors);
	if (s.buffers >= 0)
		snprintf(buffers, sizeof(buffers), "%.1f", s.buffers);
	static const char *const NAMES[] = { "zoned", "stall", "seterr",
					     "short" };
	for (int i = 0; i < 4; ++i)
		if (w->flags & (1u << i)) {
			size_t at = strlen(flags);

			snprintf(flags + at, sizeof(flags) - at, "%s%s",
				 at ? "," : "", NAMES[i]);
		}
	char faults[24];

	if (s.faults_per_s >= 0)
		snprintf(faults, sizeof(faults), "%.0f", s.faults_per_s);
	else
		snprintf(faults, sizeof(faults), "-");
	return snprintf(
		out, n,
		"[lever] window %d state %s zone %d chars %.1f frames %u ms %.1f/%.1f/%.1f draws %.0f verts %.0f max %.1f faults %s t %.1f flags %s prev %s actors %s buffers %s",
		w->n, label, w->zone, s.chars, w->frames, s.mean, s.med, s.p90,
		s.draws, s.verts, s.max, faults, s.secs, flags[0] ? flags : "-",
		prev, actors, buffers);
}

/* lv_ab_frame's events (bits) */
enum {
	/* set ab->state's levers now (they hold from the next frame) */
	LV_EV_SET = 1,
	/* the settle is over: ab->win's measured part begins */
	LV_EV_MEASURE = 2,
	LV_EV_WINDOW = 4, /* ab->done_win is a closed window: log it */
	LV_EV_DONE = 8, /* every cycle run: put the levers back */
	LV_EV_START = 16, /* the A/B begins (with the first SET) */
};

enum {
	LV_PH_WAIT, /* for the first zone-in and the delay after it */
	LV_PH_HOLD, /* after a zone-in, until hold_s has passed */
	LV_PH_SETTLE, /* a state set, its first frames not measured */
	LV_PH_MEASURE, /* its window */
	LV_PH_DONE,
};

struct LvAb {
	struct LvAbSpec spec;
	int nstates, order[2 * LV_STATES], ncycle, pos, cycle, state;
	int phase;
	uint32_t settled; /* the settle's frames so far */
	uint64_t t_until; /* WAIT/HOLD: until when */
	int seen_zone;
	uint32_t rng;
	int windows;
	/* for the window being made (SETERR from the set) */
	unsigned int pending_flags;
	struct LvWin win, done_win;
};

static inline uint32_t lv_rand(uint32_t *x)
{
	uint32_t v = *x ? *x : 0x9e3779b9u;

	v ^= v << 13, v ^= v >> 17, v ^= v << 5;
	return *x = v;
}

/*
 * the next cycle's order. alt: two baselines, then each arm (and all) shuffled
 * with the baseline between them (base, base, a, base, c, base, b); shuffle:
 * every state once, shuffled (Fisher-Yates); rr: in turn. Never starting with
 * the state the last ended in (alt: no arm on both sides of one baseline across
 * two cycles).
 */
static inline void lv_ab_cycle(struct LvAb *ab, int last)
{
	int st[LV_STATES], n = 0, alt = ab->spec.order == LV_ORDER_ALT;

	for (int i = alt ? 1 : 0; i < ab->nstates; ++i)
		st[n++] = i;
	if (ab->spec.order != LV_ORDER_RR)
		for (int i = n - 1; i > 0; --i) {
			int j = (int)(lv_rand(&ab->rng) % (uint32_t)(i + 1)),
			    t = st[i];
			st[i] = st[j];
			st[j] = t;
		}
	/*
	 * (alt: not the arm that ended the last cycle on both sides of one
	 * baseline)
	 */
	if (n > 1 && st[0] == last) {
		int t = st[0];

		st[0] = st[1];
		st[1] = t;
	}
	ab->ncycle = 0;
	/*
	 * Two baselines to start: the second follows a baseline, the reference
	 * tools/lever_ab.py measures each arm's carry-over against.
	 */
	if (alt)
		ab->order[ab->ncycle++] = 0;
	for (int i = 0; i < n; ++i) {
		if (alt)
			ab->order[ab->ncycle++] = 0;
		ab->order[ab->ncycle++] = st[i];
	}
	ab->pos = 0;
}

static inline void lv_ab_init(struct LvAb *ab, const struct LvAbSpec *s)
{
	memset(ab, 0, sizeof(*ab));
	ab->spec = *s;
	ab->nstates = lv_states(s);
	ab->rng = s->seed ? s->seed : 1u;
	ab->phase = LV_PH_WAIT;
	ab->state = -1;
	lv_ab_cycle(ab, -1);
}

static inline void lv_ab_begin_window(struct LvAb *ab, uint64_t now, int prev)
{
	struct LvWin *w = &ab->win;
	int state = ab->state;

	memset(w, 0, sizeof(*w));
	w->n = ab->windows + 1, w->state = state, w->prev = prev, w->zone = -1,
	w->t_set = now;
	w->faults0 = w->faults1 = -1.0;
	w->flags = ab->pending_flags;
	ab->settled = 0;
	ab->phase = LV_PH_SETTLE;
}

/*
 * the window so far closed into done_win (if it measured anything):
 * LV_EV_WINDOW, or 0
 */
static inline int lv_ab_close(struct LvAb *ab, unsigned int flags)
{
	struct LvWin *w = &ab->win;

	if (ab->phase != LV_PH_MEASURE || !w->frames)
		return 0;
	w->flags |= flags;
	if (w->frames < (uint32_t)ab->spec.minframes)
		w->flags |= LV_F_SHORT;
	if (w->max_ms >= lv_stall_ms(w))
		w->flags |= LV_F_STALL;
	ab->windows++;
	ab->done_win = *w;
	return LV_EV_WINDOW;
}

/*
 * the next state in the cycle (a new cycle when this one is done): LV_EV_SET,
 * or LV_EV_DONE after the last cycle
 */
static inline int lv_ab_next(struct LvAb *ab, uint64_t now)
{
	int prev = ab->state;

	if (++ab->pos >= ab->ncycle) {
		ab->cycle++;
		if (ab->spec.cycles && ab->cycle >= ab->spec.cycles) {
			ab->phase = LV_PH_DONE;
			return LV_EV_DONE;
		}
		lv_ab_cycle(ab, ab->state);
	}
	ab->state = ab->order[ab->pos];
	ab->pending_flags = 0;
	lv_ab_begin_window(ab, now, prev);
	return LV_EV_SET;
}

/*
 * One presented frame (s: the frame that just ended, drawn in the state set
 * before it). Returns LV_EV_* bits; on LV_EV_SET the caller sets ab->state's
 * levers, on LV_EV_WINDOW logs ab->done_win, on LV_EV_DONE puts them back.
 */
static inline int lv_ab_frame(struct LvAb *ab, uint64_t now,
			      const struct LvSample *s)
{
	int ev = 0;

	if (ab->phase == LV_PH_DONE)
		return 0;
	if (s->zoned) {
		/*
		 * a zone-in: the window it fell in closed (flagged), nothing
		 * measured until the hold is over
		 */
		int first = !ab->seen_zone;

		ab->seen_zone = 1;
		if (ab->phase == LV_PH_MEASURE || ab->phase == LV_PH_SETTLE) {
			ev |= lv_ab_close(ab, LV_F_ZONED);
			ab->phase = LV_PH_HOLD,
			ab->t_until =
				now + (uint64_t)(ab->spec.hold_s * 1000.0);
		} else if (ab->phase == LV_PH_WAIT)
			ab->t_until =
				now + (uint64_t)((first ? ab->spec.delay_s :
							  ab->spec.hold_s) *
						 1000.0);
		else
			ab->t_until =
				now + (uint64_t)(ab->spec.hold_s * 1000.0);
		return ev;
	}
	switch (ab->phase) {
	case LV_PH_WAIT:
		if (!ab->seen_zone || now < ab->t_until)
			return 0;
		ab->state = ab->order[0];
		ab->pending_flags = 0;
		lv_ab_begin_window(ab, now, -1);
		return LV_EV_START | LV_EV_SET;
	case LV_PH_HOLD:
		if (now < ab->t_until)
			return 0;
		/*
		 * the same state again, its levers set again (a zone-in may
		 * have put a game's own value back); what came before it is
		 * this state itself (the hold)
		 */
		ab->pending_flags = 0;
		lv_ab_begin_window(ab, now, ab->state);
		return LV_EV_SET;
	/*
	 * (settle_s and settlef: a time, so a crowd's slow frames and a quiet
	 * scene's fast ones settle alike, and at least a few frames)
	 */
	case LV_PH_SETTLE:
		++ab->settled;
		if (ab->settled < (uint32_t)ab->spec.settle_frames ||
		    (double)(now - ab->win.t_set) < ab->spec.settle_s * 1000.0)
			return 0;
		ab->phase = LV_PH_MEASURE;
		ab->win.t0 = now, ab->win.t1 = now,
		ab->win.faults0 = ab->win.faults1 = s->faults_ms;
		ev |= LV_EV_MEASURE;
		if (ab->spec.settle_frames > 0 || ab->spec.settle_s > 0)
			/* (this frame was the settle's last: not measured) */
			return ev;
		/* settle=0: this frame is the first measured, from its start */
		ab->win.t0 = now > (uint64_t)s->frame_ms ?
				     now - (uint64_t)s->frame_ms :
				     0;
		/* fall through */
	case LV_PH_MEASURE: {
		struct LvWin *w = &ab->win;

		if (w->frames < LV_WIN_MS)
			w->ms[w->frames] = (float)s->frame_ms;
		w->frames++;
		w->sum_ms += s->frame_ms;
		w->max_ms = s->frame_ms > w->max_ms ? s->frame_ms : w->max_ms;
		w->draws += s->draws, w->verts += s->verts,
			w->chars += s->chars;
		w->chars_max = s->chars > w->chars_max ? s->chars :
							 w->chars_max;
		if (s->actors >= 0)
			w->actors += (uint64_t)s->actors, w->actors_n++;
		if (s->buffers >= 0)
			w->buffers += (uint64_t)s->buffers, w->buffers_n++;
		if (w->zone < 0)
			w->zone = s->zone;
		w->t1 = now;
		w->faults1 = s->faults_ms;
		if ((double)(now - w->t_set) >= ab->spec.period_s * 1000.0 &&
		    w->frames >= (uint32_t)ab->spec.minframes) {
			ev |= lv_ab_close(ab, 0);
			ev |= lv_ab_next(ab, now);
		}
		return ev;
	}
	default:
		return ev;
	}
}

/*
 * ---- nearest first ----
 * XiActor::SysDraw (f_10082d70) does one bubble pass a frame over the actor
 * list by +0x8c (the depth from the eye; < 0 not drawn) and draws in list
 * order, and the cap counts the characters in the order they are drawn: an
 * actor new at the list's tail moves one place a frame toward the head, so for
 * a while the cap is spent on farther ones. The PS2's PutDisplayList walks
 * DISPBUFF's distance buckets nearest first. lv_nearest_order sorts the list
 * fully by the game's own key (ascending, stable: what the bubble pass
 * converges to when no key is a NaN), so the pass finds it in order and the cap
 * keeps the nearest. A NaN goes last here; in the game's pass (fcompp, test
 * ah,5, jp) it never swaps and so stands as a barrier where it is: the orders
 * differ then, harmlessly (an actor with a NaN depth is not drawn either way).
 * order[] gets the indices of key[] in their new order.
 */
static inline void lv_nearest_order(const float *key, int n, int *order)
{
	for (int i = 0; i < n; ++i)
		order[i] = i;
	for (int i = 1; i < n; ++i) {
		int v = order[i], j = i;
		float kv = key[v];

		while (j > 0) {
			float ku = key[order[j - 1]];
			/*
			 * (move v before u only when u is greater, or u is NaN
			 * and v is not: equal keys keep their order)
			 */
			int before = (kv == kv) && (ku != ku || ku > kv);

			if (!before)
				break;
			order[j] = order[j - 1];
			--j;
		}
		order[j] = v;
	}
}
