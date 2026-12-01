/* SPDX-License-Identifier: MIT */
/*
 * xiwl's device under the colour hunt's two device switches:
 * - noplane (wl_d3d8_set_noplane): a DXT3 whose alpha varies is drawn with its
 *   I4 plane, a TEV stage of its own reading map s + 4 into REG0's alpha, only
 *   while the switch is off; on, the program has no such stage, the alpha is
 *   the CMPR map's own (255) and the picture is the opaque texture's, blended
 *   or alpha-tested; turned off again, the plane is back. A texture without a
 *   plane makes the same program either way. With the state cache off (as the
 *   port's step turns it) the same pixels.
 * - texverify (wl_d3d8_set_texverify): a texture's bytes changed behind the
 *   write watch between two draws of one frame (the second a use with no check
 *   due) are hashed and counted as differing only with the switch on; nothing
 *   hashed while it is off. Once a frame a texture; its GX copy
 *   written over is counted apart (copies), its hash taken at the make or,
 *   turned on later, at the first verify.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, GPU = 1u << 20, W = 640, H = 480 };
enum {
	VB = BASE + 0x1000u,
	TEX = BASE + 0x20000u,
	SLOT = 0x2000u
}; /* (a 64 x 64 DXT3 is 4 KB) */
enum { DXT1 = 0x0C, DXT3 = 0x0E };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE))
		return NULL;
	return g_arena + (va - BASE);
}

static void put32(uint32_t va, uint32_t v)
{
	wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	put32(va, u);
}

static void begin(void)
{
	WlGxSoftConfig soft;
	WlD3d8Config cfg;

	g_arena = calloc(1, ARENA);
	g_gpu = aligned_alloc(32, GPU);
	memset(&soft, 0, sizeof(soft));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_gxsoft_attach(&soft);
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = arena_ptr;
	cfg.arena = g_gpu;
	cfg.arena_bytes = GPU;
	(void)wl_d3d8_create(&cfg, &g_dev);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
	wl_d3d8_set_fvf(g_dev, 0x004 | 0x040 | 0x100);
}

static void end(void)
{
	wl_d3d8_destroy(g_dev);
	g_dev = NULL;
	wl_gxsoft_detach();
	wl_gx_shutdown();
	free(g_arena);
	free(g_gpu);
	g_arena = NULL;
	g_gpu = NULL;
}

static uint32_t rhw_vertex(uint32_t va, float x, float y, float u, float v)
{
	putf(va, x);
	putf(va + 4, y);
	putf(va + 8, 0.5f * 16777215.0f);
	putf(va + 12, 1.0f);
	put32(va + 16, 0xFFFFFFFFu);
	putf(va + 20, u);
	putf(va + 24, v);
	return va + 28u;
}

/*
 * a colour block, red and blue (c0 > c1: four colours), each row's texels
 * indices 0, 1, 2, 3
 */
static void colour_block(uint8_t *c)
{
	wl_wr_le16(c, 0xF800u);
	wl_wr_le16(c + 2, 0x001Fu);
	c[4] = c[5] = c[6] = c[7] = 0xE4u;
}

/*
 * a DXT3 of 16 x 16 blocks: every alpha nibble `a`, or (a < 0) varying from
 * texel to texel
 */
static void dxt3(unsigned int slot, int a)
{
	uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
	unsigned int b, k;

	for (b = 0; b < 256u; b++, p += 16) {
		for (k = 0; k < 8u; k++) {
			unsigned int lo = a >= 0 ? (unsigned int)a :
						   (b + 2u * k) & 15u,
				     hi = a >= 0 ? (unsigned int)a :
						   (b + 2u * k + 7u) & 15u;

			p[k] = (uint8_t)(hi << 4 | lo);
		}
		colour_block(p + 8);
	}
}

/* a DXT1 of 16 x 16 blocks (no alpha) */
static void dxt1(unsigned int slot)
{
	uint8_t *p = g_arena + (TEX + slot * SLOT - BASE);
	unsigned int b;

	for (b = 0; b < 256u; b++, p += 8)
		colour_block(p);
}

static void draw_slot(unsigned int slot, uint32_t f, float x, float y)
{
	WlD3d8Image im;
	uint32_t va;

	memset(&im, 0, sizeof(im));
	im.key = 0x7000u + slot;
	im.data_va = TEX + slot * SLOT;
	im.format = 0x2u << 4 | f << 8 | 1u << 16 | 6u << 20 | 6u << 24;
	wl_d3d8_set_texture(g_dev, 0, &im);
	va = rhw_vertex(VB, x, y, 0, 0);
	va = rhw_vertex(va, x + 64, y, 1, 0);
	va = rhw_vertex(va, x, y + 64, 0, 1);
	(void)rhw_vertex(va, x + 64, y + 64, 1, 1);
	wl_d3d8_draw_vertices_up(g_dev, 6, 4, VB, 28);
}

/*
 * the last draw's program: its stage count and whether a stage reads a map past
 * the stages' own (the plane's, s + 4)
 */
static void last_program(uint32_t *stages, bool *plane)
{
	const WlTevProgram *p = g_dev->tev_last;
	uint32_t i;

	*stages = 0;
	*plane = false;
	if (p == NULL)
		return;
	*stages = p->stage_count;
	for (i = 0; i < p->stage_count; i++) {
		if (p->stages[i].texmap != WL_TEV_NONE &&
		    p->stages[i].texmap >= 4u) {
			*plane = true;
		}
	}
}

struct Programs {
	uint32_t stages_varying, stages_dxt1;
	bool plane_varying, plane_dxt1;
};

/*
 * the scene: a varying DXT3 blended over grey, a DXT1, then the varying DXT3
 * alpha-tested at 0x80 (GREATEREQUAL); `slot0` the texture drawn first and
 * third (0 the varying one, 2 an opaque DXT3 of the same colours); the programs
 * found
 */
static void scene(bool noplane, bool cache, unsigned int slot0, uint8_t *frame,
		  struct Programs *pr)
{
	wl_d3d8_set_noplane(noplane);
	begin();
	if (!cache)
		wl_d3d8_set_state_cache(g_dev, false);
	dxt3(0, -1);
	dxt1(1);
	dxt3(2, 15);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF808080u, 1.0f, 0);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 1);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_SRCBLEND,
				 0x302); /* SRCALPHA */
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_DESTBLEND,
				 0x303); /* INVSRCALPHA */
	draw_slot(slot0, DXT3, 10, 10);
	last_program(&pr->stages_varying, &pr->plane_varying);
	draw_slot(1, DXT1, 90, 10);
	last_program(&pr->stages_dxt1, &pr->plane_dxt1);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHABLENDENABLE, 0);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHATESTENABLE, 1);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAREF, 0x80);
	wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ALPHAFUNC,
				 0x206); /* GREATEREQUAL */
	draw_slot(slot0, DXT3, 10, 100);
	wl_d3d8_present(g_dev);
	(void)wl_d3d8_read_frame(g_dev, frame, W, H);
	end();
	wl_d3d8_set_noplane(false);
}

static uint8_t g_plane[W * H * 4], g_noplane[W * H * 4], g_opaque[W * H * 4],
	g_nocache[W * H * 4], g_back[W * H * 4];

TEST plane_stage_only_with_noplane(void)
{
	struct Programs a, b, c, d;

	ASSERT_FALSE(wl_d3d8_noplane()); /* (off by default) */
	scene(false, true, 0, g_plane, &a);
	scene(true, true, 0, g_noplane, &b);
	scene(false, true, 2, g_opaque, &c);
	scene(false, true, 0, g_back, &d);
	/*
	 * the varying DXT3's program: the plane's stage and the colour's with
	 * the switch off, the colour's alone on
	 */
	ASSERT(a.plane_varying);
	ASSERT_EQ(2u, a.stages_varying);
	ASSERT_FALSE(b.plane_varying);
	ASSERT_EQ(1u, b.stages_varying);
	/* a DXT1 (no plane): the same program either way */
	ASSERT_FALSE(a.plane_dxt1);
	ASSERT_FALSE(b.plane_dxt1);
	ASSERT_EQ(a.stages_dxt1, b.stages_dxt1);
	/*
	 * the picture: with the plane, blended and cut out (not the opaque
	 * texture's); without, the opaque texture's exactly
	 */
	ASSERT(memcmp(g_plane, g_opaque, sizeof(g_plane)) != 0);
	ASSERT_EQ(0, memcmp(g_noplane, g_opaque, sizeof(g_noplane)));
	/* turned off again: the plane back, the first picture's pixels */
	ASSERT(d.plane_varying);
	ASSERT_EQ(0, memcmp(g_back, g_plane, sizeof(g_back)));
	PASS();
}

TEST noplane_with_the_state_cache_off(void)
{
	struct Programs a, b;

	scene(true, false, 0, g_nocache, &a);
	ASSERT_EQ(0, memcmp(g_nocache, g_noplane, sizeof(g_nocache)));
	scene(false, false, 0, g_nocache, &b);
	ASSERT_EQ(0, memcmp(g_nocache, g_plane, sizeof(g_nocache)));
	PASS();
}

/*
 * draws of one texture in a frame (no mem.watch: checked once a frame, so a
 * later use in the frame is a cache hit with no check due): `guest` its guest
 * bytes changed after the first draw, `copy` its GX copy's bytes changed there
 * (the converted copy written over behind the device); a third draw in the same
 * frame (verified once a frame)
 */
struct Verify {
	uint32_t hashed, differ, copies;
};

static D3d8Texture *entry_of(uint32_t key)
{
	uint32_t i;

	for (i = 0; i < g_dev->tex_cache_n; i++) {
		if (g_dev->cache[i].data_va != 0 &&
		    g_dev->cache[i].key == key) {
			return &g_dev->cache[i];
		}
	}
	return NULL;
}

static void verify_scene(bool on, bool guest, bool copy, bool on_late,
			 struct Verify *v)
{
	uint32_t h0, d0, t0, c0, h1, d1, t1, c1;
	D3d8Texture *t;

	wl_d3d8_texverify_counts(&h0, &d0, &t0, &c0);
	wl_d3d8_set_texverify(on && !on_late);
	begin();
	dxt1(1);
	wl_d3d8_clear(g_dev, 0, NULL, 0xF0u, 0xFF808080u, 1.0f, 0);
	draw_slot(1, DXT1, 10, 10);
	if (on_late) {
		/*
		 * (turned on after the make: the copy's hash taken at its first
		 * verify, the next frame's differs)
		 */
		wl_d3d8_set_texverify(true);
		draw_slot(1, DXT1, 50, 10);
		wl_d3d8_present(g_dev);
		/* (the frame's first use: checked, not verified) */
		draw_slot(1, DXT1, 10, 10);
	}
	if (guest) {
		/* (the first block's c0 green: the copy now stale) */
		wl_wr_le16(g_arena + (TEX + SLOT - BASE), 0x07E0u);
	}
	if (copy)
		t = entry_of(0x7001u);
	if (copy && t && t->image) {
		/* (the copy's first block written over) */
		((uint8_t *)t->image)[1] ^= 0x5Au;
	}
	draw_slot(1, DXT1, 90, 10);
	draw_slot(1, DXT1, 170, 10);
	wl_d3d8_present(g_dev);
	end();
	wl_d3d8_set_texverify(false);
	wl_d3d8_texverify_counts(&h1, &d1, &t1, &c1);
	v->hashed = h1 - h0;
	v->differ = d1 - d0;
	v->copies = c1 - c0;
}

TEST texverify_counts_a_change_behind_the_watch(void)
{
	struct Verify v;

	verify_scene(false, true, true, false, &v);
	ASSERT_EQ(0u, v.hashed);
	ASSERT_EQ(0u, v.differ);
	ASSERT_EQ(0u, v.copies);
	/*
	 * the guest's bytes changed: one difference; the second and third draws
	 * of the frame hashed once
	 */
	verify_scene(true, true, false, false, &v);
	ASSERT_EQ(1u, v.hashed);
	ASSERT_EQ(1u, v.differ);
	ASSERT_EQ(0u, v.copies);
	/* nothing changed: hashed, no difference */
	verify_scene(true, false, false, false, &v);
	ASSERT_EQ(1u, v.hashed);
	ASSERT_EQ(0u, v.differ);
	ASSERT_EQ(0u, v.copies);
	PASS();
}

TEST texverify_sees_the_copy_written_over(void)
{
	struct Verify v;

	/*
	 * the GX copy written over, the guest's bytes the same: the copy's
	 * change alone
	 */
	verify_scene(true, false, true, false, &v);
	ASSERT_EQ(1u, v.hashed);
	ASSERT_EQ(0u, v.differ);
	ASSERT_EQ(1u, v.copies);
	/*
	 * turned on after the make: the first verify takes the copy's hash, the
	 * next frame's sees the change
	 */
	verify_scene(true, false, true, true, &v);
	ASSERT_EQ(2u, v.hashed);
	ASSERT_EQ(0u, v.differ);
	ASSERT_EQ(1u, v.copies);
	PASS();
}

SUITE(xi_colourinst_suite)
{
	RUN_TEST(plane_stage_only_with_noplane);
	RUN_TEST(noplane_with_the_state_cache_off);
	RUN_TEST(texverify_counts_a_change_behind_the_watch);
	RUN_TEST(texverify_sees_the_copy_written_over);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(xi_colourinst_suite);
	GREATEST_MAIN_END();
}
