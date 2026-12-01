/*
 * The crowd's visits as a clock. Console frame numbers drift between boots, so
 * the diagnostic switches (FFXI_GX_SHOT, _STEP, _TRACE, _CHRTRACE, _REC,
 * _DTRACE, FFXI_GX_CHARS_LOG) accept v<visit>+<k>: the k-th frame of crowd
 * visit <visit> (1-8). A visit starts at a frame with <min> character draws
 * and ends after <gap> frames below a quarter of that
 * (FFXI_GX_CROWD=<min>[,<gap>], 100 and 30). A plain frame is kept as itself,
 * v<V>+<k> as -2 - ((V - 1) * GX_CROWD_K + k).
 */
#pragma once

#include <stdint.h>
#include <stdlib.h>

enum { GX_CROWD_VISITS = 8 };
#define GX_CROWD_K 1000000L

struct GxCrowd {
	int on, in, visits;
	uint32_t min, gap, quiet;
	uint64_t last, peak,
		chars; /* (chars: the frame's at the last present) */
	int had_last;
	long start[GX_CROWD_VISITS];
};

/*
 * the visits followed from now on (FFXI_GX_CROWD's value or NULL for the
 * defaults)
 */
static inline void gx_crowd_follow(struct GxCrowd *c, const char *env)
{
	if (c->on)
		return;
	c->on = 1;
	c->min = 100;
	c->gap = 30;
	c->had_last = 0;
	if (env && *env) {
		char *end;
		long m = strtol(env, &end, 10);

		if (m > 0)
			c->min = (uint32_t)m;
		if (*end == ',' && atol(end + 1) > 0)
			c->gap = (uint32_t)atol(end + 1);
	}
}

/*
 * a frame at s: a number (strtol's), or v<V>+<k> (the visits followed from then
 * on); nothing read: 0, *end = s
 */
static inline long gx_crowd_parse(struct GxCrowd *c, const char *s, char **end)
{
	if (*s != 'v' && *s != 'V')
		return strtol(s, end, 10);
	char *e;
	long v = strtol(s + 1, &e, 10), k;

	if (e == s + 1 || v < 1 || v > GX_CROWD_VISITS || *e != '+' ||
	    e[1] < '0' || e[1] > '9') {
		if (end)
			*end = (char *)s;
		return 0;
	}
	k = strtol(e + 1, end, 10);
	k = k < 0 ? 0 : k >= GX_CROWD_K ? GX_CROWD_K - 1 : k;
	if (!c->on)
		gx_crowd_follow(c, getenv("FFXI_GX_CROWD"));
	return -2 - ((v - 1) * GX_CROWD_K + k);
}

/*
 * the present's count a key names now: -1 not known (its visit not begun) or
 * none
 */
static inline long gx_crowd_abs(const struct GxCrowd *c, long key)
{
	if (key >= -1)
		return key;
	long r = -2 - key, v = r / GX_CROWD_K;

	return v < c->visits ? c->start[v] + r % GX_CROWD_K : -1;
}

/* whether s names a frame as v<visit>+<k> anywhere (a list's) */
static inline int gx_crowd_relative(const char *s)
{
	for (; s && *s; ++s)
		if ((*s == 'v' || *s == 'V') && s[1] >= '1' && s[1] <= '9')
			return 1;
	return 0;
}

/*
 * at the present of `frame`, `total` the character draws counted since the
 * start: 1 a visit begun at this frame, -1 one ended (its last busy frame
 * is frame + 1 - gap), 0 neither. c->chars the frame's own count
 */
static inline int gx_crowd_present(struct GxCrowd *c, uint64_t total,
				   long frame)
{
	if (!c->on)
		return 0;
	if (!c->had_last)
		/* (the counts from the first present followed on) */
		c->last = total, c->had_last = 1;
	const uint64_t n = total - c->last;

	c->last = total;
	c->chars = n;
	if (!c->in) {
		if (n >= c->min && c->visits < GX_CROWD_VISITS) {
			c->in = 1;
			c->quiet = 0;
			c->peak = n;
			c->start[c->visits++] = frame;
			return 1;
		}
		return 0;
	}
	c->peak = n > c->peak ? n : c->peak;
	if (n * 4u >= c->min)
		c->quiet = 0;
	else if (++c->quiet >= c->gap) {
		c->in = 0;
		return -1;
	}
	return 0;
}
