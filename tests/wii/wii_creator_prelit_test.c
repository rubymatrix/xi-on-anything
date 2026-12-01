/* SPDX-License-Identifier: MIT */
/*
 * Compare the real device's ordinary, direct and dry submissions. Fork from one
 * warmed device so even GX's retained texture pointers and array bindings can
 * be compared without masking addresses.
 */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
	POS = 0x1000,
	UV = 0x5000,
	COLOR = 0x8000,
	NORMAL = 0xa000,
	TEX = 0xe000,
	N = 1002
};
static uint8_t guest[65536], wrong[4 * N];
static unsigned int mode, mutation, checks, expected_draws, expected_vertices;
static uint32_t corrupt_once;
static WlD3d8Device *dev;
static WlD3d8VertexShader *plain, *with_normal;
static FILE *gold;
static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				    0, 0, 1, 0, 0, 0, 0, 1 };
static WlD3d8Material material = { .diffuse = { .8f, .8f, .8f, 1 } };
static WlD3d8Light lamp = { .type = 3,
			    .direction = { 0, 0, 1 },
			    .diffuse = { .7f, .5f, .2f, 1 } };
static WlD3d8Image target = { .key = 1,
			      .data_va = 0x100000,
			      .format = 0x11229,
			      .size = 31u << 24 | 511u << 12 | 511u };
static WlD3d8Image depth = { .key = 2,
			     .data_va = 0x200000,
			     .format = 0x12e29,
			     .size = 31u << 24 | 511u << 12 | 511u };
static WlD3d8Image texture = { .key = 3,
			       .data_va = TEX,
			       .format = 0x11229,
			       .size = 3u << 12 | 15u };

static void *memory(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	if (va == COLOR && corrupt_once) {
		corrupt_once = 0;
		return mutation == 2 ? NULL : wrong;
	}
	return va < sizeof(guest) && bytes <= sizeof(guest) - va ? guest + va :
								   NULL;
}

static uint32_t watch(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	(void)va;
	(void)bytes;
	return 0; /* rewritten dynamic buffers, as on the creator route */
}

static bool written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp)
{
	(void)ctx;
	(void)va;
	(void)bytes;
	(void)stamp;
	return true;
}

static void compare(const void *bytes, size_t n)
{
	if (!mode) {
		assert(fwrite(bytes, 1, n, gold) == n);
	} else {
		uint8_t buf[4096];
		const uint8_t *p = bytes;

		while (n) {
			size_t k = n < sizeof(buf) ? n : sizeof(buf);

			assert(fread(buf, 1, k, gold) == k);
			if (memcmp(p, buf, k)) {
				fprintf(stderr,
					"mode %u mutation %u comparison %u file offset %ld\n",
					mode, mutation, checks,
					ftell(gold) - (long)k);
				abort();
			}
			p += k;
			n -= k;
		}
	}
	checks++;
}

static void primitive(void *ctx, WlGxDirectPrim prim, const WlGxDirectVertex *v,
		      uint32_t n)
{
	const WlHostGxDirect *gx = wl_host_gx_direct();
	const WlGxTarget *current = wl_gx_target_current();
	const bool offscreen = current != NULL;
	(void)ctx;
	assert(!gx->short_draws && !gx->wire_mismatches);
	/*
	 * layout through lighting, raster, sampler, textures &
	 * TLUTs
	 */
	compare(gx, offsetof(WlHostGxDirect, begins));
	compare(gx->arrays, sizeof(gx->arrays));
	compare(gx->array_strides, sizeof(gx->array_strides));
	compare(wl_host_tev_last(), sizeof(WlTevProgram));
	compare(&offscreen, sizeof(offscreen));
	if (offscreen)
		compare(current, sizeof(*current));
	compare(&prim, sizeof(prim));
	compare(&n, sizeof(n));
	compare(v,
		sizeof(*v) * n); /* also the wrap at 768 vertices in a strip */
}

static void pixels(void)
{
	WlGxSoftStats soft;

	wl_gxsoft_stats(&soft);
	assert(soft.written != 0);
	size_t bytes = WL_GXSOFT_EFB_WIDTH * WL_GXSOFT_EFB_HEIGHT * 4u;

	compare(wl_gxsoft_efb(), bytes);
	uint32_t row[WL_GXSOFT_EFB_WIDTH];

	for (unsigned int y = 0; y < WL_GXSOFT_EFB_HEIGHT; ++y) {
		for (unsigned int x = 0; x < WL_GXSOFT_EFB_WIDTH; ++x)
			row[x] = wl_gxsoft_depth(x, y);
		compare(row, sizeof(row));
	}
}

static void putf(unsigned int at, float value)
{
	uint32_t w;

	memcpy(&w, &value, 4);
	wl_wr_le32(guest + at, w);
}

static void vertices(unsigned int pose)
{
	for (unsigned int i = 0; i < N; ++i) {
		float x = (float)(i / 2) / 500.0f, y = (float)(i % 2);

		putf(POS + 12 * i, x * 1.8f - .9f);
		putf(POS + 12 * i + 4, y * .7f - .6f + (float)pose * .16f);
		putf(POS + 12 * i + 8, .65f - (float)pose * .08f);
		putf(UV + 8 * i, x + (float)pose * .09f);
		putf(UV + 8 * i + 4, y);
		putf(NORMAL + 12 * i + 8, -1);
		uint32_t c = (i + pose) * 0x759b61c3u;

		wl_wr_le32(guest + COLOR + 4 * i,
			   pose ? c : (i & 1 ? 0xffffffffu : 0));
	}
}

static void rs(WlD3d8Rs r, uint32_t v)
{
	wl_d3d8_set_render_state(dev, r, v);
}
static void tss(WlD3d8Tss r, uint32_t v)
{
	wl_d3d8_set_texture_stage_state(dev, 0, r, v);
}

static void init(void *arena, uint32_t bytes)
{
	WlD3d8Config cfg = {
		.width = 640,
		.height = 480,
		.back_format = 0x12,
		.arena = arena,
		.arena_bytes = bytes,
		.mem = { .ptr = memory, .watch = watch, .written = written }
	};
	uint32_t decl[] = { 0x20000000, 0x40320000, 0x20000001,
			    0x40220009, 0x20000002, 0x40400003,
			    UINT32_MAX, 0x40320002, UINT32_MAX };
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_host_tev_reset();
	assert(wl_gxsoft_attach(NULL) == WL_OK);
	assert(wl_d3d8_create(&cfg, &dev) == WL_OK);
	assert(wl_d3d8_create_vertex_shader(dev, decl, 7, NULL, 0, &plain) ==
	       WL_OK);
	decl[6] = 0x20000003;
	assert(wl_d3d8_create_vertex_shader(dev, decl, 9, NULL, 0,
					    &with_normal) == WL_OK);
	wl_d3d8_set_vbcache(dev, 1536);
	wl_d3d8_set_render_target(dev, &target, &depth);
	wl_d3d8_set_transform(dev, 0, identity);
	wl_d3d8_set_transform(dev, 1, identity);
	wl_d3d8_set_transform(dev, 6, identity);
	wl_d3d8_set_stream_source(dev, 0, POS, 12);
	wl_d3d8_set_stream_source(dev, 1, UV, 8);
	wl_d3d8_set_stream_source(dev, 2, COLOR, 4);
	wl_d3d8_set_stream_source(dev, 3, NORMAL, 12);
	wl_d3d8_set_vertex_shader(dev, plain);
	wl_d3d8_set_material(dev, &material);
	for (unsigned int i = 0; i < 4; ++i) {
		wl_d3d8_set_light(dev, i, &lamp);
		wl_d3d8_light_enable(dev, i, 1);
	}
	rs(WL_D3D8_RS_LIGHTING, 1);
	rs(WL_D3D8_RS_AMBIENT, 0x464a4d);
	rs(WL_D3D8_RS_COLORVERTEX, 1);
	rs(WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 0);
	rs(WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1);
	rs(WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 1);
	rs(WL_D3D8_RS_SPECULARMATERIALSOURCE, 2);
	rs(WL_D3D8_RS_LOCALVIEWER, 0);
	rs(WL_D3D8_RS_ZENABLE, 1);
	rs(WL_D3D8_RS_CULLMODE, 0);
	for (unsigned int t = 0; t < 64; ++t)
		wl_wr_le32(guest + TEX + 4 * t, 0xff000000u | (t * 0x23497u));
	wl_d3d8_set_texture(dev, 0, &texture);
	tss(WL_D3D8_TSS_COLOROP, 4);
	tss(WL_D3D8_TSS_COLORARG1, 2);
	tss(WL_D3D8_TSS_COLORARG2, 0);
	tss(WL_D3D8_TSS_ALPHAOP, 2);
	tss(WL_D3D8_TSS_ALPHAARG1, 0);
	tss(WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 2);
	float uv[16];

	memcpy(uv, identity, sizeof(uv));
	uv[0] = 16;
	uv[5] = 4;
	uv[8] = .1234f;
	wl_d3d8_set_transform(dev, 2, uv);
	vertices(0);
}

static unsigned int primitives;

static void count_primitive(void *ctx, WlGxDirectPrim prim,
			    const WlGxDirectVertex *v, uint32_t n)
{
	(void)ctx;
	(void)prim;
	(void)v;
	(void)n;
	++primitives;
}

/*
 * The words fit, but the ordinary fetch's input registers do not. No arm may
 * emit a strip.
 */
static void short_arena(unsigned int how)
{
	static _Alignas(32) uint8_t arena[128u * 1024u];
	pid_t child = fork();

	assert(child >= 0);
	if (!child) {
		init(arena, sizeof(arena));
		wl_host_gx_direct_hook(count_primitive, NULL);
		wl_d3d8_draw_creator_vertices(dev, 6, N, how);
		assert(primitives == 0 && dev->dstats.prelit_draws == 0);
		_exit(0);
	}
	int status;

	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
	       WEXITSTATUS(status) == 0);
}

static void warm(void)
{
	wl_d3d8_draw_vertices(dev, 6, 0, N);
	assert(dev->dstats.prelit_draws == 0 &&
	       dev->dstats.ff_cpu_vertices == N);
}

static void draw(uint32_t prim, uint32_t start, uint32_t n, bool eligible)
{
	unsigned int before = dev->dstats.prelit_draws;

	if (mode && start == 0)
		wl_d3d8_draw_creator_vertices(dev, prim, n, mode);
	else
		wl_d3d8_draw_vertices(dev, prim, start, n);
	assert(dev->dstats.prelit_draws - before ==
	       (unsigned int)(eligible && mode));
	if (eligible) {
		expected_draws++;
		expected_vertices += n;
	}
}

static void scene(void)
{
	wl_d3d8_clear(dev, 0, NULL, 0xf1, 0xff182038, 1, 0);
	rs(WL_D3D8_RS_ALPHABLENDENABLE, 1);
	rs(WL_D3D8_RS_SRCBLEND, 0x302);
	rs(WL_D3D8_RS_DESTBLEND, 0x303);
	memset(wrong, 0x16, sizeof(wrong));
	corrupt_once = mutation != 0;
	draw(6, 0, N, mutation != 2);
	assert(!corrupt_once);
	WlGxSoftStats first;

	wl_gxsoft_stats(&first);
	pixels();
	/*
	 * exactly the same stream VAs, new position, UV and COLOR1 read
	 * each draw
	 */
	vertices(1);
	for (unsigned int i = 0; i < 4; ++i)
		wl_d3d8_light_enable(dev, i, 0);
	rs(WL_D3D8_RS_AMBIENT, 0x91c047);
	rs(WL_D3D8_RS_ALPHABLENDENABLE, 0);
	rs(WL_D3D8_RS_ZWRITEENABLE, 1);
	draw(5, 0, 999, true);
	WlGxSoftStats second;

	wl_gxsoft_stats(&second);
	assert(second.written > first.written);
	/* generated camera position with the texture matrix and scale */
	tss(WL_D3D8_TSS_TEXCOORDINDEX, 2u << 16);
	draw(6, 0, N, false);
	tss(WL_D3D8_TSS_TEXCOORDINDEX, 0);
	pixels();

	/*
	 * Neighbour with normals, vertex alpha and nonzero material emission
	 * (the rejected fold).
	 */
	wl_d3d8_set_vertex_shader(dev, with_normal);
	draw(6, 0, N, false); /* still src-emissive, but now with a normal */
	rs(WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);
	rs(WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 0);
	material.emissive[1] = .19f;
	wl_d3d8_set_material(dev, &material);
	rs(WL_D3D8_RS_ALPHATESTENABLE, 1);
	rs(WL_D3D8_RS_ALPHAFUNC, 0x204);
	rs(WL_D3D8_RS_ALPHAREF, 95);
	draw(6, 0, N, false);
	assert(dev->x.ff_last_why == WL_D3D8_FFWHY_SRC_ME);
	pixels();
	wl_d3d8_set_vertex_shader(dev, plain);
	rs(WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 1);
	draw(5, 0, 12, false); /* wrong diffuse source */
	rs(WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 0);
	material.diffuse[0] = INFINITY;
	wl_d3d8_set_material(dev, &material);
	draw(5, 0, 12, false);
	material.diffuse[0] = .8f;
	material.diffuse[3] = .33f;
	wl_d3d8_set_material(dev, &material);
	draw(5, 0, 12, false);
	material.diffuse[3] = 1;
	wl_d3d8_set_material(dev, &material);
	draw(5, 3, 12, false);
	for (unsigned int i = 0; i < 4; ++i)
		wl_d3d8_light_enable(dev, i, 1);
	lamp.ambient[0] = .1f;
	wl_d3d8_set_light(dev, 1, &lamp);
	draw(5, 0, 12, false);
	lamp.ambient[0] = 0;
	lamp.type = 1;
	wl_d3d8_set_light(dev, 1, &lamp);
	draw(5, 0, 12, false);
	lamp.type = 3;
	wl_d3d8_set_light(dev, 1, &lamp);
	tss(WL_D3D8_TSS_TEXCOORDINDEX, 1);
	draw(5, 0, 12, false);
	tss(WL_D3D8_TSS_TEXCOORDINDEX, 0);
	tss(WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 258);
	draw(5, 0, 12, false);
	tss(WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 2);
	wl_d3d8_set_stream_source(dev, 2, COLOR, 8);
	draw(5, 0, 12, false);
	wl_d3d8_set_stream_source(dev, 2, COLOR, 4);
	draw(6, 0, N, true);
	wl_d3d8_set_render_target(dev, NULL, NULL);
	/* resolve the preview and sample it on the following target */
	wl_d3d8_set_texture(dev, 0, &target);
	draw(6, 0, N, false);
	pixels();
}

static void run(unsigned int how, unsigned int fault)
{
	rewind(gold);
	pid_t child = fork();

	assert(child >= 0);
	if (!child) {
		mode = how;
		mutation = fault;
		wl_host_gx_direct_hook(primitive, NULL);
		scene();
		assert(dev->dstats.prelit_dry_draws ==
		       (mode == 2 ? expected_draws : 0));
		assert(dev->dstats.prelit_vertices ==
		       (mode ? expected_vertices : 0));
		assert(dev->dstats.prelit_bad_vertices ==
		       (mutation == 1 ? N : 0));
		if (mode)
			assert(fgetc(gold) == EOF);
		assert(fflush(gold) == 0);
		_exit(0);
	}
	int status;

	assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
	       WEXITSTATUS(status) == 0);
}

int main(void)
{
	for (unsigned int how = 0; how < 3; ++how)
		short_arena(how);
	init(NULL, 0);
	warm();
	gold = tmpfile();
	assert(gold);
	run(0, 0);
	run(1, 0);
	run(2, 0);
	/*
	 * corrupt only the candidate's COLOR1 range; dry must catch it AND
	 * draw the ordinary pixels
	 */
	run(2, 1);
	/*
	 * candidate cannot map a whole span: the ordinary fetch must
	 * actually draw it
	 */
	run(1, 2);
	fclose(gold);
	puts("creator prelit: GX primitives, vertices, state, RGBA and Z match");
	return 0;
}
