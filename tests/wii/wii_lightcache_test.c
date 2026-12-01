/* SPDX-License-Identifier: MIT */
/*
 * The device's lamps kept under the light's and the VIEW's generations: the
 * same lit scenes drawn on wl/gxsoft with the lamps made every draw and kept,
 * after every kind of change (a colour alone, a light's position, direction,
 * cone or type, the VIEW, a light switched), the pictures the same bytes; the
 * kept ones used when only a colour or an enable moved; the dry check (both
 * ways every lamp, the Lamp bytes compared) finding no difference; and the dry
 * check finding a lamp made stale on purpose (a mutation: the generation not
 * bumped), so that it is not blind. Built and run by tools/build_wii.py
 * xiwl-test (tests/xiwl_tests.json), on the host and under qemu-ppc (--be).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum {
	BASE = 0x10000u,
	ARENA = 0x10000u,
	W = 640,
	H = 480,
	VA = 0x10000u,
	STRIDE = 36,
	NTRI = 4
};

static uint8_t *g_arena;
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE))
		return NULL;
	return g_arena + (va - BASE);
}

static void put32(uint32_t off, uint32_t v)
{ /* (a guest's little-endian word) */
	g_arena[off] = (uint8_t)v;
	g_arena[off + 1] = (uint8_t)(v >> 8);
	g_arena[off + 2] = (uint8_t)(v >> 16),
		      g_arena[off + 3] = (uint8_t)(v >> 24);
}

static uint32_t fw(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static const float k_ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				   0, 0, 1, 0, 0, 0, 0, 1 };
static const float k_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};

static void begin(void)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };
	WlD3d8Material mat;
	uint32_t t, k;

	g_arena = calloc(1, ARENA);
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&cfg, 0, sizeof(cfg));
	cfg.width = W;
	cfg.height = H;
	cfg.mem.ptr = arena_ptr;
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_viewport(g_dev, &vp);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_transform(g_dev, 0, k_ident);
	wl_d3d8_set_transform(g_dev, 1, k_proj);
	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = mat.diffuse[1] = mat.diffuse[2] = mat.diffuse[3] =
		1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.4f;
	wl_d3d8_set_material(g_dev, &mat);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, 1u);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF202020u);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_COLORVERTEX, 0u);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_NORMALIZENORMALS, 1u);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0x900u);
	wl_d3d8_set_fvf(g_dev, 0x152u);
	/*
	 * NTRI triangles in front of the camera, normals turned toward it and a
	 * little aside
	 */
	for (t = 0; t < NTRI; t++) {
		for (k = 0; k < 3; k++) {
			uint32_t o = (t * 3u + k) * STRIDE;
			float x = -2.0f + 1.1f * (float)t +
				  (k == 1 ? 1.0f : 0.0f),
			      y = -1.0f + (k == 2 ? 2.0f : 0.0f),
			      z = 4.0f + 0.3f * (float)t;
			float n[3] = { 0.2f * (float)k - 0.2f,
				       0.3f - 0.1f * (float)t, -0.9f };

			put32(o, fw(x)), put32(o + 4, fw(y)),
				put32(o + 8, fw(z));
			put32(o + 12, fw(n[0])), put32(o + 16, fw(n[1])),
				put32(o + 20, fw(n[2]));
			put32(o + 24, 0xFF808080u), put32(o + 28, fw(0.0f)),
				put32(o + 32, fw(0.0f));
		}
	}
}

static void end(void)
{
	wl_d3d8_destroy(g_dev);
	g_dev = NULL;
	wl_gxsoft_detach();
	wl_gx_shutdown();
	free(g_arena);
	g_arena = NULL;
}

struct Spec {
	uint32_t type;
	float diff, pos[3], dir[3], range, theta, phi;
};

static void set_light(uint32_t i, const struct Spec *s)
{
	WlD3d8Light l;

	memset(&l, 0, sizeof(l));
	l.type = s->type;
	l.diffuse[0] = s->diff, l.diffuse[1] = s->diff * 0.8f,
	l.diffuse[2] = s->diff * 0.6f, l.diffuse[3] = 1.0f;
	l.specular[0] = l.specular[1] = l.specular[2] = 0.0f;
	memcpy(l.position, s->pos, sizeof(l.position));
	memcpy(l.direction, s->dir, sizeof(l.direction));
	l.range = s->range;
	l.attenuation0 = 1.0f;
	l.attenuation1 = 0.05f;
	l.theta = s->theta;
	l.phi = s->phi;
	wl_d3d8_set_light(g_dev, i, &l);
}

/* a picture of the scene */
static uint8_t *draw_frame(void)
{
	uint8_t *p = malloc((size_t)W * H * 4u);

	wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF101010u, 1.0f, 0);
	wl_d3d8_draw_vertices_up(g_dev, 4 /* TRIANGLELIST */, NTRI, VA, STRIDE);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, p, W, H);
	return p;
}

enum { STEPS = 12 };

static void change(int step, struct Spec *spec, float *view)
{
	float v[16];

	memcpy(v, view, sizeof(v));
	switch (step) {
	case 0: /* nothing */
		break;
	case 1: /* a colour alone */
		spec[0].diff = 0.3f;
		set_light(0, &spec[0]);
		break;
	case 2:
		spec[1].pos[0] = -2.5f;
		set_light(1, &spec[1]);
		break;
	case 3:
		spec[0].dir[2] = -0.6f;
		set_light(0, &spec[0]);
		break;
	case 4:
		spec[2].theta = 0.7f, spec[2].phi = 1.5f;
		set_light(2, &spec[2]);
		break;
	case 5:
		v[12] = 1.5f, v[0] = 0.8f, v[1] = 0.6f, v[4] = -0.6f,
		v[5] = 0.8f;
		wl_d3d8_set_transform(g_dev, 0, v);
		memcpy(view, v, sizeof(v));
		break;
	case 6: /* the same VIEW again */
		wl_d3d8_set_transform(g_dev, 0, view);
		break;
	case 7: /* a light off */
		wl_d3d8_light_enable(g_dev, 1, 0);
		break;
	case 8: /* and on again */
		wl_d3d8_light_enable(g_dev, 1, 1);
		break;
	case 9: /* a type changed in place */
		spec[1].type = 2, spec[1].theta = 0.5f, spec[1].phi = 1.2f,
		spec[1].dir[1] = -1.0f;
		set_light(1, &spec[1]);
		break;
	case 10: /* the VIEW moved */
		v[13] = -1.0f;
		v[14] = 0.5f;
		wl_d3d8_set_transform(g_dev, 0, v);
		memcpy(view, v, sizeof(v));
		break;
	case 11: /* a colour alone, another light */
		spec[2].diff = 0.15f;
		set_light(2, &spec[2]);
		break;
	}
}

static void lights_up(struct Spec *spec)
{
	uint32_t i;

	for (i = 0; i < 3; i++) {
		set_light(i, &spec[i]);
		wl_d3d8_light_enable(g_dev, i, 1);
	}
}

#define SPECS                                                       \
	{ { 3, 0.7f, { 0, 0, 0 }, { 0.3f, -0.8f, 0.2f }, 0, 0, 0 }, \
	  { 1, 0.5f, { 1, 2, 3 }, { 0, 0, 0 }, 12, 0, 0 },          \
	  { 2, 0.9f, { -1, 4, 0.5f }, { 0.1f, -1, 0.3f }, 20, 0.4f, 1.1f } }

/*
 * every step's picture, the lamps made each draw (kept = 0) or kept (1), and
 * the dry check's counts
 */
static void run(int kept, int dry, uint8_t **pics, uint64_t *stats,
		uint64_t *kept_after_colour)
{
	struct Spec spec[3] = SPECS;
	float view[16];
	uint64_t a[3], b[3];
	int step;

	memcpy(view, k_ident, sizeof(view));
	begin();
	wl_d3d8_set_lightcache(kept != 0, dry != 0);
	wl_d3d8_lightcache_reset();
	lights_up(spec);
	for (step = 0; step < STEPS; step++) {
		change(step, spec, view);
		wl_d3d8_lightcache_stats(a);
		pics[step] = draw_frame();
		wl_d3d8_lightcache_stats(b);
		if (step == 0) { /* (the first draw makes every lamp) */
			/* ... and the next keeps them all */
			uint8_t *again = draw_frame();

			wl_d3d8_lightcache_stats(b);
			free(again);
		}
		if (step == 1)
			*kept_after_colour = b[1] - a[1];
	}
	wl_d3d8_lightcache_stats(stats);
	end();
}

TEST lamps_same_pictures(void)
{
	uint8_t *off[STEPS], *on[STEPS];
	uint64_t st_off[3], st_on[3], kept_colour = 0, junk = 0;
	int step, moved = 0;

	run(0, 0, off, st_off, &junk);
	ASSERT(st_off[0] == 0); /* (off: nothing counted) */
	run(1, 0, on, st_on, &kept_colour);
	for (step = 0; step < STEPS; step++) {
		ASSERT_MEM_EQm(
			"a step's picture the same bytes with the lamps kept",
			off[step], on[step], (size_t)W * H * 4u);
		if (step &&
		    memcmp(off[step], off[step - 1], (size_t)W * H * 4u) != 0) {
			moved++;
		}
	}
	ASSERT(moved >= 8); /* (the scenes are not all one picture) */
	ASSERT(st_on[0] > 0 && st_on[1] > 0 && st_on[1] < st_on[0]);
	ASSERT(st_on[2] == 0);
	/* a colour alone moved: all three lamps kept on the draw after it */
	ASSERT(kept_colour == 3);
	for (step = 0; step < STEPS; step++) {
		free(off[step]);
		free(on[step]);
	}
	PASS();
}

TEST lamps_dry_check(void)
{
	uint8_t *pics[STEPS];
	uint64_t st[3], junk = 0;
	int step;

	run(1, 1, pics, st, &junk);
	ASSERT(st[0] > 0 && st[1] > 0);
	ASSERT(st[2] == 0);
	for (step = 0; step < STEPS; step++)
		free(pics[step]);
	PASS();
}

/*
 * the dry check is not blind: the VIEW stored behind the device's back (no
 * generation bump) makes a stale lamp it finds
 */
TEST lamps_dry_check_finds_stale(void)
{
	struct Spec spec[3] = SPECS;
	uint64_t st[3];
	uint8_t *p;

	begin();
	wl_d3d8_set_lightcache(true, true);
	wl_d3d8_lightcache_reset();
	lights_up(spec);
	p = draw_frame();
	free(p);
	g_dev->transform[0][12] =
		2.0f; /* (no wl_d3d8_set_transform: the generation not moved) */
	p = draw_frame();
	free(p);
	wl_d3d8_lightcache_stats(st);
	ASSERT(st[2] > 0);
	wl_d3d8_set_lightcache(false, false);
	end();
	PASS();
}

TEST lamps_default_off(void)
{
	ASSERT(!wl_d3d8_get_lightcache());
	wl_d3d8_set_lightcache(true, false);
	ASSERT(wl_d3d8_get_lightcache());
	wl_d3d8_set_lightcache(false, false);
	ASSERT(!wl_d3d8_get_lightcache());
	PASS();
}

SUITE(lightcache_suite)
{
	RUN_TEST(lamps_default_off);
	RUN_TEST(lamps_same_pictures);
	RUN_TEST(lamps_dry_check);
	RUN_TEST(lamps_dry_check_finds_stale);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(lightcache_suite);
	GREATEST_MAIN_END();
}
