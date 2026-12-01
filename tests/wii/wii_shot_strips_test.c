/* SPDX-License-Identifier: MIT */
/*
 * FFXI_GX_SHOT's picture read back in strips against the whole-frame read:
 * - on the device with wl/gxsoft drawing (the host's kept picture), a picture
 *   of coloured rectangles read whole and in strips of 16, 7, 1 and 480 rows:
 *   the same bytes, with and without the back buffer's alpha; the strips'
 *   bounds refused;
 * - the Wii's untiling (d3d8_shot_rows, the device's code for the console,
 *   built on every host): a picture as GX's RGBA8 tiles in one block of the
 *   whole picture (wl_gx_shot_request's, the way before: d3d8shotold) read by
 *   the old whole-frame loop, against the same picture in bands of 16 rows
 *   (wl_gx_shot_request_bands') read in strips: the same bytes, the picture's
 *   own; with the 4:3 picture drawn narrow into a 16:9 EFB's columns too, and
 *   an EFB shorter than the back buffer (its last rows black). Built and run by
 *   tools/build_wii.py xiwl-test (tests/xiwl_tests.json), on the host and under
 *   qemu-ppc (--be).
 */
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

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

enum { BASE = 0x10000u, ARENA = 0x100000u, W = 640, H = 480 };

static uint8_t *g_arena;
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE))
		return NULL;
	return g_arena + (va - BASE);
}

static void begin(uint32_t back_format)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;

	g_arena = calloc(1, ARENA);
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = arena_ptr;
	cfg.back_format = back_format;
	(void)wl_d3d8_create(&cfg, &g_dev);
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

static uint32_t rnd(uint32_t *s)
{
	*s ^= *s << 13;
	*s ^= *s >> 17;
	*s ^= *s << 5;
	return *s;
}

/* the picture read in strips of `rows` rows (the last what is left) into out */
static WlResult read_strips(uint8_t *out, uint32_t rows)
{
	uint32_t y;

	for (y = 0; y < H; y += rows) {
		uint32_t n = H - y < rows ? H - y : rows;
		WlResult r = wl_d3d8_read_frame_rows(
			g_dev, out + (size_t)y * W * 4u, W, H, y, n);

		if (r != WL_OK)
			return r;
	}
	return WL_OK;
}

static enum greatest_test_res device_strips(uint32_t back_format)
{
	static const uint32_t strips[] = { 16, 7, 1, 480 };
	uint8_t *whole = malloc((size_t)W * H * 4u),
		*part = malloc((size_t)W * H * 4u);
	uint32_t seed = 0x5eedu + back_format, i, k;

	begin(back_format);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF0u | 1u, 0x80204060u, 1.0f, 0);
	for (i = 0; i < 60; i++) {
		int32_t rect[1][4];
		int32_t x0 = (int32_t)(rnd(&seed) % W),
			y0 = (int32_t)(rnd(&seed) % H);

		rect[0][0] = x0;
		rect[0][1] = y0;
		rect[0][2] = x0 + 1 + (int32_t)(rnd(&seed) % 200u);
		rect[0][3] = y0 + 1 + (int32_t)(rnd(&seed) % 150u);
		wl_d3d8_clear(g_dev, 1, (const int32_t (*)[4])rect, 0xF0u,
			      rnd(&seed), 1.0f, 0);
	}
	wl_d3d8_present(g_dev);
	ASSERT_EQ(WL_OK, wl_d3d8_read_frame(g_dev, whole, W, H));
	{
		/*
		 * (a picture of more than the clear's colour: the rectangles
		 * are in it)
		 */
		uint32_t differ = 0;

		for (i = 1; i < (uint32_t)W * H; i++)
			differ += memcmp(whole + i * 4u, whole, 4) != 0;
		ASSERT(differ > (uint32_t)W * H / 4u);
	}
	for (k = 0; k < ARRAY_SIZE(strips); k++) {
		memset(part, 0xA5, (size_t)W * H * 4u);
		ASSERT_EQ(WL_OK, read_strips(part, strips[k]));
		ASSERT_MEM_EQm("strips read the same bytes as the whole frame",
			       whole, part, (size_t)W * H * 4u);
	}
	/* (the strips' bounds) */
	ASSERT_EQ(WL_ERR_ARG, wl_d3d8_read_frame_rows(g_dev, part, W, H, 0, 0));
	ASSERT_EQ(WL_ERR_ARG, wl_d3d8_read_frame_rows(g_dev, part, W, H, H, 1));
	ASSERT_EQ(WL_ERR_ARG,
		  wl_d3d8_read_frame_rows(g_dev, part, W, H, H - 4u, 5));
	ASSERT_EQ(WL_ERR_ARG,
		  wl_d3d8_read_frame_rows(g_dev, part, W, H - 1u, 0, 1));
	ASSERT_EQ(WL_OK, wl_d3d8_read_frame_rows(g_dev, part, W, H, H - 4u, 4));
	ASSERT_MEM_EQ(whole + (size_t)(H - 4) * W * 4u, part,
		      (size_t)4 * W * 4u);
	end();
	free(whole);
	free(part);
	PASS();
}

TEST device_strips_argb(void)
{
	return device_strips(
		0x12u); /* A8R8G8B8 (runtime/portable/gfx_gx.c's back buffer) */
}

TEST device_strips_xrgb(void)
{
	return device_strips(0x16u); /* X8R8G8B8: no alpha, opaque */
}

/*
 * the Wii's untiling texel (x, y) of a picture fb_w wide written into GX's
 * RGBA8 tiles (d3d8_tile_texel's reverse)
 */
static void tile_put(uint8_t *tiles, uint32_t fb_w, uint32_t x, uint32_t y,
		     const uint8_t *rgba)
{
	uint32_t tiles_x = (fb_w + 3u) / 4u;
	uint8_t *t = tiles + ((size_t)(y / 4u) * tiles_x + x / 4u) * 64u;
	uint32_t i = (y % 4u) * 4u + x % 4u;

	t[2u * i] = rgba[3];
	t[2u * i + 1u] = rgba[0];
	t[32u + 2u * i] = rgba[1];
	t[32u + 2u * i + 1u] = rgba[2];
}

static size_t tiles_bytes(uint32_t fb_w, uint32_t rows)
{
	return (size_t)((fb_w + 3u) / 4u) * ((rows + 3u) / 4u) * 64u;
}

/* the EFB's picture (fb_w x efb_h, RGBA rows) into bands of band_rows rows */
static void **make_bands(const uint8_t *efb, uint32_t fb_w, uint32_t efb_h,
			 uint32_t band_rows, uint32_t *count)
{
	uint32_t n = (efb_h + band_rows - 1u) / band_rows, b, x, y;
	void **bands = calloc(n, sizeof(*bands));

	for (b = 0; b < n; b++) {
		uint32_t rows = efb_h - b * band_rows < band_rows ?
					efb_h - b * band_rows :
					band_rows;

		bands[b] = calloc(1, tiles_bytes(fb_w, rows));
		for (y = 0; y < rows; y++) {
			for (x = 0; x < fb_w; x++) {
				tile_put(bands[b], fb_w, x, y,
					 efb + ((size_t)(b * band_rows + y) *
							fb_w +
						x) * 4u);
			}
		}
	}
	*count = n;
	return bands;
}

static void free_bands(void **bands, uint32_t n)
{
	uint32_t i;

	for (i = 0; i < n; i++)
		free(bands[i]);
	free(bands);
}

/*
 * wl_d3d8_read_frame's loop of before (d3d8shotold): the whole picture from one
 * block of tiles, per texel
 */
static void old_whole(const WlD3d8Device *dev, const void *shot, uint32_t fb_w,
		      uint32_t efb_h, bool alpha, uint8_t *frame)
{
	uint32_t x, y;

	for (y = 0; y < H && y < efb_h; y++) {
		for (x = 0; x < W; x++) {
			uint32_t ex = (uint32_t)d3d8_efb_x(dev, (int)x);
			uint8_t *o = frame + ((size_t)y * W + x) * 4u;

			if (ex < fb_w)
				d3d8_tile_texel(shot, fb_w, ex, y, o);
			if (!alpha)
				o[3] = 0xFFu;
		}
	}
}

static enum greatest_test_res untile_case(bool narrow, uint32_t efb_h,
					  bool alpha)
{
	static const uint32_t strips[] = { 16, 7, 1, 480 };
	const uint32_t fb_w = 640;
	WlD3d8Device *dev = calloc(1, sizeof(*dev));
	uint8_t *efb = malloc((size_t)fb_w * efb_h * 4u);
	uint8_t *old = calloc(1, (size_t)W * H * 4u),
		*one = malloc((size_t)W * H * 4u),
		*part = malloc((size_t)W * H * 4u);
	uint32_t seed = 0xC0FFEEu ^ efb_h ^ (narrow ? 7u : 0u), n_whole,
		 n_bands, i, k, x, y;
	void **whole, **bands;

	dev->cfg.width = W;
	dev->cfg.height = H;
	if (narrow) {
		/*
		 * (a 4:3 picture drawn into a 16:9 screen's middle columns: the
		 * device's narrow mode)
		 */
		dev->narrow = true;
		dev->narrow_x = 80;
		dev->narrow_w = 480;
	}
	for (i = 0; i < fb_w * efb_h * 4u; i++)
		efb[i] = (uint8_t)rnd(&seed);
	whole = make_bands(efb, fb_w, efb_h, (efb_h + 3u) & ~3u,
			   &n_whole); /* (wl_gx_shot_request's one band) */
	bands = make_bands(efb, fb_w, efb_h, D3D8_SHOT_BAND_ROWS, &n_bands);
	ASSERT_EQ(1u, n_whole);
	old_whole(dev, whole[0], fb_w, efb_h, alpha, old);
	/* the old loop's picture is the EFB's, column for column */
	for (y = 0; y < H && y < efb_h; y++) {
		for (x = 0; x < W; x++) {
			const uint8_t *e =
				efb + ((size_t)y * fb_w +
				       (uint32_t)d3d8_efb_x(dev, (int)x)) *
					      4u;
			const uint8_t *o = old + ((size_t)y * W + x) * 4u;

			ASSERT(o[0] == e[0] && o[1] == e[1] && o[2] == e[2] &&
			       o[3] == (alpha ? e[3] : 0xFFu));
		}
	}
	/*
	 * (rows past the EFB: the old loop left them as they were, the strips
	 * black)
	 */
	for (y = efb_h; y < H; y++) {
		for (x = 0; x < W; x++) {
			uint8_t *o = old + ((size_t)y * W + x) * 4u;

			o[0] = o[1] = o[2] = 0u;
			o[3] = 0xFFu;
		}
	}
	d3d8_shot_rows(dev, whole, (efb_h + 3u) & ~3u, fb_w, efb_h, 0, H, alpha,
		       one);
	ASSERT_MEM_EQm("one band read whole: the old loop's bytes", old, one,
		       (size_t)W * H * 4u);
	for (k = 0; k < ARRAY_SIZE(strips); k++) {
		memset(part, 0xA5, (size_t)W * H * 4u);
		for (y = 0; y < H; y += strips[k]) {
			uint32_t rows = H - y < strips[k] ? H - y : strips[k];

			d3d8_shot_rows(dev, bands, D3D8_SHOT_BAND_ROWS, fb_w,
				       efb_h, y, rows, alpha,
				       part + (size_t)y * W * 4u);
		}
		ASSERT_MEM_EQm(
			"bands of 16 rows read in strips: the old loop's bytes",
			old, part, (size_t)W * H * 4u);
	}
	free_bands(whole, n_whole);
	free_bands(bands, n_bands);
	free(efb);
	free(old);
	free(one);
	free(part);
	free(dev);
	PASS();
}

TEST untile_wide_alpha(void)
{
	return untile_case(false, 480, true);
}

TEST untile_wide_opaque(void)
{
	return untile_case(false, 480, false);
}

TEST untile_narrow_alpha(void)
{
	return untile_case(true, 480, true);
}

TEST untile_short_efb(void)
{
	/*
	 * (a PAL-ish EFB shorter than the back buffer, not a multiple
	 * of 16)
	 */
	return untile_case(false, 456, true);
}

TEST untile_tall_efb(void)
{
	/*
	 * (an EFB taller than the back buffer: its last rows not read)
	 */
	return untile_case(true, 528, false);
}

SUITE(shot_strips_suite)
{
	RUN_TEST(device_strips_argb);
	RUN_TEST(device_strips_xrgb);
	RUN_TEST(untile_wide_alpha);
	RUN_TEST(untile_wide_opaque);
	RUN_TEST(untile_narrow_alpha);
	RUN_TEST(untile_short_efb);
	RUN_TEST(untile_tall_efb);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(shot_strips_suite);
	GREATEST_MAIN_END();
}
