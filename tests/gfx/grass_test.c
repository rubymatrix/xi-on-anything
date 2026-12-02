/*
 * The grass's device-free half (runtime/portable/gfx/gfx_grass.h): which
 * textures are grass, where tufts grow, and that they grow the same way every
 * time. Run by tools/build_posix.py grasstest.
 */
#include <stdio.h>

#include "../../runtime/portable/gfx/gfx_grass.h"

static int g_fail;

#define CHECK(c)                                                            \
	do {                                                                \
		if (!(c)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			g_fail = 1;                                         \
		}                                                           \
	} while (0)

static void test_tint(void)
{
	uint8_t px[8 * 8 * 4];
	uint32_t tint;

	for (int i = 0; i < 64; ++i)
		px[i * 4] = 40, px[i * 4 + 1] = 120, px[i * 4 + 2] = 60,
		       px[i * 4 + 3] = 255;
	CHECK(grass_tex_tint(21, 8, 8, 32, px, &tint));
	CHECK(tint == 0x3c7828u);

	for (int i = 0; i < 64; ++i)
		px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = 128;
	CHECK(!grass_tex_tint(21, 8, 8, 32, px, &tint));

	/* DXT1: both end colours a 5:6:5 green */
	uint8_t dxt[2 * 2 * 8];

	for (int b = 0; b < 4; ++b) {
		uint16_t c = 6 << 11 | 40 << 5 | 5;

		dxt[b * 8] = dxt[b * 8 + 2] = (uint8_t)c;
		dxt[b * 8 + 1] = dxt[b * 8 + 3] = (uint8_t)(c >> 8);
		memset(dxt + b * 8 + 4, 0, 4);
	}
	CHECK(grass_tex_tint(0x31545844u, 8, 8, 16, dxt, &tint));

	/* a format it cannot read */
	CHECK(!grass_tex_tint(41, 8, 8, 8, px, &tint));
}

/* a square of level ground at height y, two triangles */
static void ground(struct grass *g, float x0, float z0, float side, float y)
{
	float p[2][3][3] = {
		{ { x0, y, z0 }, { x0 + side, y, z0 }, { x0, y, z0 + side } },
		{ { x0 + side, y, z0 },
		  { x0 + side, y, z0 + side },
		  { x0, y, z0 + side } },
	};
	float n[3][3] = { { 0, -1, 0 }, { 0, -1, 0 }, { 0, -1, 0 } };
	uint32_t c[3] = { 0xff808080u, 0xff808080u, 0xff808080u };

	grass_add(g, p[0], n, c);
	grass_add(g, p[1], n, c);
}

static uint32_t total_tufts(const struct grass *g)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < g->ncell; ++i)
		n += g->cell[i].nv / 8;
	return n;
}

static void test_grow(void)
{
	struct grass g;
	struct grass_conf k = { 40.0f, 4.0f, 0.5f, 0.6f, 35.0f, 0.1f };
	float at[3] = { 4.0f, 0.0f, 4.0f };

	grass_init(&g);
	ground(&g, 0.0f, 0.0f, 8.0f, 0.0f);
	CHECK(g.ntri == 2);
	ground(&g, 0.0f, 0.0f, 8.0f, 0.0f); /* the same ground again */
	CHECK(g.ntri == 2);
	CHECK(g.ncell == 4); /* its far edges touch the next cells */

	grass_update(&g, &k, at, NULL, NULL);

	/* 64 square units at 4 a unit, all kept near the player */
	uint32_t n = total_tufts(&g);

	CHECK(n > 200 && n < 312);

	/* every tuft in its cell, its roots on the ground, its tips above */
	const struct grass_cell *c = &g.cell[0];

	for (uint32_t i = 0; i < c->nv; ++i) {
		const struct grass_vtx *v = &c->v[i];

		CHECK(v->p[0] > -1.0f && v->p[0] < 9.0f);
		CHECK(v->p[2] > -1.0f && v->p[2] < 9.0f);
		if (v->uv[1] == 0.0f)
			CHECK(v->p[1] < -0.2f);
		else
			CHECK(v->p[1] >= 0.0f && v->p[1] < 0.1f);
	}
	CHECK(c->ni == c->nv / 8 * 12);
	for (uint32_t i = 0; i < c->ni; ++i)
		CHECK(c->ix[i] < c->nv);

	/* the same again, vertex for vertex */
	struct grass_vtx *first =
		(struct grass_vtx *)malloc(c->nv * sizeof(*first));
	uint32_t nv = c->nv;

	memcpy(first, c->v, nv * sizeof(*first));
	k.width = 0.61f; /* a new conf builds again */
	grass_update(&g, &k, at, NULL, NULL);
	k.width = 0.6f;
	grass_update(&g, &k, at, NULL, NULL);
	CHECK(g.cell[0].nv == nv);
	CHECK(!memcmp(first, g.cell[0].v, nv * sizeof(*first)));
	free(first);

	/* far away: fewer tufts, then none */
	float far[3] = { 4.0f + 30.0f, 0.0f, 4.0f };

	grass_update(&g, &k, far, NULL, NULL);
	CHECK(total_tufts(&g) < n / 2);
	far[0] = 4.0f + 200.0f;
	grass_update(&g, &k, far, NULL, NULL);
	CHECK(total_tufts(&g) == 0);

	grass_reset(&g, NULL, NULL);
	CHECK(g.ntri == 0 && g.ncell == 0);
	free(g.tri);
}

static void test_slope(void)
{
	struct grass g;
	struct grass_conf k = { 40.0f, 4.0f, 0.5f, 0.6f, 35.0f, 0.0f };
	float at[3] = { 4.0f, 0.0f, 4.0f };

	/* 45 degrees: taken, but steeper than the slope setting */
	float p[3][3] = { { 0, 0, 0 }, { 8, 0, 0 }, { 0, -8, 8 } };
	float n[3][3] = { { 0 } };
	uint32_t c[3] = { 0xff808080u, 0xff808080u, 0xff808080u };

	grass_init(&g);
	grass_add(&g, p, n, c);
	CHECK(g.ntri == 1);
	grass_update(&g, &k, at, NULL, NULL);
	CHECK(total_tufts(&g) == 0);
	k.slope = 50.0f;
	grass_update(&g, &k, at, NULL, NULL);
	CHECK(total_tufts(&g) > 0);

	/* a wall: never taken */
	float w[3][3] = { { 0, 0, 0 }, { 8, 0, 0 }, { 0, -8, 0 } };

	grass_add(&g, w, n, c);
	CHECK(g.ntri == 1);
	grass_reset(&g, NULL, NULL);
}

static void test_blades(void)
{
	static uint32_t px[64 * 64], mip[32 * 32];
	int solid = 0, clear = 0;

	grass_blades(px, 64);
	for (int i = 0; i < 64 * 64; ++i)
		px[i] >> 24 ? solid++ : clear++;
	CHECK(solid > 64 * 64 / 20);
	CHECK(clear > 64 * 64 / 2);
	/* the roots row has blades, the top row has fewer or none */
	int bottom = 0, top = 0;

	for (int x = 0; x < 64; ++x)
		bottom += !!(px[63 * 64 + x] >> 24), top += !!(px[x] >> 24);
	CHECK(bottom > top);
	grass_mip(px, 64, mip);
	solid = 0;
	for (int i = 0; i < 32 * 32; ++i)
		solid += !!(mip[i] >> 24);
	CHECK(solid > 0);
}

static void test_sway(void)
{
	struct grass g;
	struct grass_conf k = { 40.0f, 4.0f, 0.5f, 0.6f, 35.0f, 0.2f };
	float at[3] = { 4.0f, 0.0f, 4.0f };

	grass_init(&g);
	ground(&g, 0.0f, 0.0f, 8.0f, 0.0f);
	grass_update(&g, &k, at, NULL, NULL);

	const struct grass_cell *c = &g.cell[0];
	struct grass_vtx *out =
		(struct grass_vtx *)malloc(c->nv * sizeof(*out));
	int moved = 0;

	grass_sway(c, k.wind, 1.0f, out);
	for (uint32_t i = 0; i < c->nv; ++i) {
		if (c->v[i].uv[1] != 0.0f) /* roots stay */
			CHECK(!memcmp(c->v[i].p, out[i].p, 12));
		else
			moved += memcmp(c->v[i].p, out[i].p, 12) != 0;
	}
	CHECK(moved > 0);
	free(out);
	grass_reset(&g, NULL, NULL);
}

int main(void)
{
	test_tint();
	test_grow();
	test_slope();
	test_blades();
	test_sway();
	printf(g_fail ? "grass_test: FAIL\n" : "grass_test: ok\n");
	return g_fail;
}
