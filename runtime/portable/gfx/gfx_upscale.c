/*
 * The upscaler's shared rules (gfx_upscale.h): Halton jitter, mip bias and
 * history resets. The back ends call these instead of keeping their own.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gfx_upscale.h"

static struct {
	float jit[2]; /* this frame's draw offset */
	float sign[2]; /* the scaler's jitter sign */
	float bias;
	uint32_t phase;
	int reset;
	const char *why; /* the last reason logged */
	double why_at; /* when, s */
	uint32_t again; /* resets for that reason not logged since */
	int env_read;
	int jtest, sanitize, upin;
} g_us = { .sign = { 1.0f, 1.0f } };

static void read_env(void)
{
	const char *e;

	if (g_us.env_read)
		return;
	g_us.env_read = 1;
	e = getenv("FFXI_UP_JITTER_TEST");
	g_us.jtest = e && atoi(e) > 0;
	e = getenv("FFXI_UP_SANITIZE");
	g_us.sanitize = e && atoi(e) > 0;
	e = getenv("FFXI_FX_DEBUG");
	g_us.upin = e && !strcmp(e, "upin");
	/* The sign is settled by the checker test, so only it may change it. */
	e = getenv("FFXI_UP_JSIGN");
	if (e && g_us.jtest &&
	    sscanf(e, "%f,%f", &g_us.sign[0], &g_us.sign[1]) == 2) {
		g_us.sign[0] = g_us.sign[0] < 0.0f ? -1.0f : 1.0f;
		g_us.sign[1] = g_us.sign[1] < 0.0f ? -1.0f : 1.0f;
	}
	if (g_us.jtest)
		fprintf(stderr,
			"[recomp] gfx: upscaling: jitter test checker, jitter sign %+.0f,%+.0f\n",
			g_us.sign[0], g_us.sign[1]);
	if (g_us.sanitize)
		fprintf(stderr,
			"[recomp] gfx: upscaling: input clamped to finite, 0-65000\n");
	if (g_us.upin)
		fprintf(stderr,
			"[recomp] gfx: upscaling: bad input pixels in magenta\n");
}

static float halton(uint32_t i, uint32_t b)
{
	float f = 1.0f, r = 0.0f;

	while (i) {
		f /= (float)b;
		r += f * (float)(i % b);
		i /= b;
	}
	return r;
}

void gfx_up_begin_frame(float render_scale, enum gfx_up_kind kind)
{
	uint32_t n;

	read_env();
	g_us.jit[0] = g_us.jit[1] = 0.0f;
	g_us.bias = 0.0f;
	if (kind != GFX_UP_TEMPORAL)
		return;
	/* Sample textures as at the final size: the scaler gathers it. */
	g_us.bias = log2f(render_scale);
	/* Halton (2, 3) points, about 8 per output pixel. */
	n = (uint32_t)(8.0f / (render_scale * render_scale));
	n = n < 8 ? 8 : n > 64 ? 64 : n;
	g_us.phase = (g_us.phase + 1) % n;
	g_us.jit[0] = halton(g_us.phase + 1, 2) - 0.5f;
	g_us.jit[1] = halton(g_us.phase + 1, 3) - 0.5f;
}

void gfx_up_jitter(float out[2])
{
	out[0] = g_us.jit[0];
	out[1] = g_us.jit[1];
}

void gfx_up_scaler_jitter(float out[2])
{
	out[0] = g_us.jit[0] * g_us.sign[0];
	out[1] = g_us.jit[1] * g_us.sign[1];
}

float gfx_up_mip_bias(void)
{
	return g_us.bias;
}

static double now_s(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* One line per reason, and at most one a second while it repeats. */
void gfx_up_reset(const char *why)
{
	double t = now_s();

	g_us.reset = 1;
	if (g_us.why == why && t - g_us.why_at < 1.0) {
		g_us.again++;
		return;
	}
	if (g_us.again)
		fprintf(stderr,
			"[recomp] gfx: upscaling: history reset: %s, %u more times\n",
			g_us.why, g_us.again);
	fprintf(stderr, "[recomp] gfx: upscaling: history reset: %s\n", why);
	g_us.why = why;
	g_us.why_at = t;
	g_us.again = 0;
}

int gfx_up_take_reset(void)
{
	int r = g_us.reset;

	g_us.reset = 0;
	return r;
}

int gfx_up_jitter_test(void)
{
	read_env();
	return g_us.jtest;
}

int gfx_up_sanitize(void)
{
	read_env();
	return g_us.sanitize;
}

int gfx_up_show_input(void)
{
	read_env();
	return g_us.upin;
}
