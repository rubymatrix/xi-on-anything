/*
 * Grass: tufts grown on the zone's grassy ground around the player.
 *
 * This is the part with no device in it, so tests can run it on its own.
 * d3d8.c feeds it and draws what it builds (d3d8_grass.inc):
 *
 * - grass_tex_tint() looks at a ground texture once and says whether it is
 *   grass, by its average colour.
 * - grass_add() takes each ground triangle drawn with such a texture, in
 *   world space, once. Triangles go into square cells on the ground.
 * - grass_update() builds tufts for the cells near the player and frees the
 *   ones left behind. Far cells keep fewer tufts.
 * - grass_sway() bends the tops of a cell's tufts in the wind.
 *
 * A tuft is two crossed quads with a few blades drawn on them
 * (grass_blades()). Its vertices are the game's zone format (FVF 0x152), so
 * it draws with the ground's own lighting and fog.
 *
 * Every tuft comes from a hash of its triangle, so the same ground grows the
 * same grass every time. The game's world has y pointing down.
 */
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define GRASS_CELL 8.0f /* a cell's side, in world units */
#define GRASS_MAX_TRIS 131072
#define GRASS_CELL_TUFTS 4096 /* 8 vertices each: under 65536 */
#define GRASS_BUILDS 8 /* cells built in one frame, nearest first */

/* FVF 0x152: position, normal, D3DCOLOR, one texture coordinate */
struct grass_vtx {
	float p[3], n[3];
	uint32_t c;
	float uv[2];
};

struct grass_tri {
	float p[3][3], n[3][3];
	uint32_t c[3]; /* ground colour: vertex colour times texture tint */
	float up; /* cosine of the face's tilt from level */
	float area;
	uint32_t seed;
};

struct grass_conf {
	float radius; /* world units from the player */
	float density; /* tufts per square unit, near the player */
	float height, width; /* a tuft's, in world units */
	float slope; /* the steepest ground grown on, in degrees */
	float wind; /* how far tips sway, as a share of the height */
};

struct grass_cell {
	int32_t cx, cz;
	uint32_t *tri, ntri, cap;
	struct grass_vtx *v;
	uint16_t *ix;
	uint32_t nv, ni;
	float lo[3], hi[3]; /* the tufts' bounds */
	int8_t band; /* the density band built, -1 none */
	uint8_t dirty; /* the mesh changed since the device last took it */
	void *gpu[2]; /* the caller's vertex and index buffers */
};

struct grass {
	struct grass_tri *tri;
	uint32_t ntri, tcap;
	struct grass_cell *cell;
	uint32_t ncell, ccap;
	int32_t *map; /* cell index + 1 by (cx, cz), open addressing */
	uint32_t mcap;
	uint64_t *seen; /* draws and triangles already taken */
	uint32_t nseen, scap;
	struct grass_conf conf;
	uint32_t full; /* GRASS_MAX_TRIS reached */
};

/* Releases a cell's device buffers (gpu[]). */
typedef void (*GrassDrop)(struct grass_cell *c, void *ctx);

static inline uint32_t grass_hash(uint32_t x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

static inline float grass_rand(uint32_t *s)
{
	*s = grass_hash(*s + 0x9e3779b9u);
	return (float)(*s >> 8) * (1.0f / 16777216.0f);
}

/*
 * Whether an average colour (0..255) is grass: green above red and well above
 * blue. Dry grass is yellow-green, so red may come close.
 */
static inline int grass_green(float r, float g, float b)
{
	return g >= 24.0f && g >= r * 0.98f && g >= b * 1.2f && g - b >= 10.0f;
}

static inline void grass_565(uint32_t v, float *rgb)
{
	rgb[0] = (float)((v >> 11) & 31) * (255.0f / 31.0f);
	rgb[1] = (float)((v >> 5) & 63) * (255.0f / 63.0f);
	rgb[2] = (float)(v & 31) * (255.0f / 31.0f);
}

/*
 * The average colour of a texture level, as 0x00RRGGBB in *tint, and whether
 * it is grass. format is a D3DFORMAT; pitch is bytes per row, or per block row
 * for DXT. Formats it cannot read are not grass.
 */
static int grass_tex_tint(uint32_t format, uint32_t w, uint32_t h,
			  uint32_t pitch, const uint8_t *px, uint32_t *tint)
{
	double sum[3] = { 0, 0, 0 };
	uint64_t n = 0;
	uint32_t block = format == 0x31545844u ? 8u :
			 (format == 0x32545844u || format == 0x33545844u ||
			  format == 0x34545844u || format == 0x35545844u) ?
						 16u :
						 0u;

	*tint = 0;
	if (!px || !w || !h)
		return 0;
	if (block) {
		/* each block's two end colours: close enough to its average */
		for (uint32_t y = 0; y < (h + 3) / 4; ++y) {
			const uint8_t *row = px + (size_t)y * pitch;

			for (uint32_t x = 0; x < (w + 3) / 4; ++x) {
				const uint8_t *b = row + x * block + block - 8;
				float c0[3], c1[3];

				grass_565(b[0] | b[1] << 8, c0);
				grass_565(b[2] | b[3] << 8, c1);
				for (int k = 0; k < 3; ++k)
					sum[k] += c0[k] + c1[k];
				n += 2;
			}
		}
	} else {
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t *row = px + (size_t)y * pitch;

			for (uint32_t x = 0; x < w; ++x) {
				float c[3];
				uint32_t v;

				switch (format) {
				case 21: /* A8R8G8B8 */
				case 22: /* X8R8G8B8 */
					c[0] = row[x * 4 + 2];
					c[1] = row[x * 4 + 1];
					c[2] = row[x * 4];
					break;
				case 23: /* R5G6B5 */
					grass_565(row[x * 2] | row[x * 2 + 1]
								       << 8,
						  c);
					break;
				case 24: /* X1R5G5B5 */
				case 25: /* A1R5G5B5 */
					v = row[x * 2] | row[x * 2 + 1] << 8;
					c[0] = (float)((v >> 10) & 31) *
					       8.2258f;
					c[1] = (float)((v >> 5) & 31) * 8.2258f;
					c[2] = (float)(v & 31) * 8.2258f;
					break;
				case 26: /* A4R4G4B4 */
					v = row[x * 2] | row[x * 2 + 1] << 8;
					c[0] = (float)((v >> 8) & 15) * 17.0f;
					c[1] = (float)((v >> 4) & 15) * 17.0f;
					c[2] = (float)(v & 15) * 17.0f;
					break;
				default:
					return 0;
				}
				for (int k = 0; k < 3; ++k)
					sum[k] += c[k];
				n++;
			}
		}
	}
	if (!n)
		return 0;

	float r = (float)(sum[0] / (double)n), g = (float)(sum[1] / (double)n),
	      b = (float)(sum[2] / (double)n);

	*tint = (uint32_t)(r + 0.5f) << 16 | (uint32_t)(g + 0.5f) << 8 |
		(uint32_t)(b + 0.5f);
	return grass_green(r, g, b);
}

/*
 * A colour times a tint, per channel (255 is one), with alpha kept. Both are
 * D3DCOLOR layout.
 */
static inline uint32_t grass_mul(uint32_t c, uint32_t tint, float k)
{
	uint32_t out = c & 0xff000000u;

	for (int s = 0; s < 24; s += 8) {
		float v = (float)((c >> s) & 255) * (float)((tint >> s) & 255) *
			  (k / 255.0f);

		out |= (uint32_t)(v > 255.0f ? 255.0f : v) << s;
	}
	return out;
}

/*
 * The blade texture: size x size A8R8G8B8 texels, a few tapering blades
 * standing on the bottom edge. Colour runs from dark at the root to white at
 * the tip; the vertex colour gives the hue. Texels around the blades keep
 * the blades' colour, so filtering adds no dark fringe.
 */
static void grass_blades(uint32_t *px, int size)
{
	uint32_t s = 0x6a09e667u;
	const int blades = 9;

	for (int i = 0; i < size * size; ++i)
		px[i] = 0x00b0b0b0u;
	for (int k = 0; k < blades; ++k) {
		float root = (0.06f + 0.88f * grass_rand(&s)) * (float)size;
		float tall = (0.55f + 0.45f * grass_rand(&s)) * (float)size;
		float half = (0.025f + 0.025f * grass_rand(&s)) * (float)size;
		float bend = (grass_rand(&s) - 0.5f) * 0.45f * (float)size;
		float hue = grass_rand(&s);

		for (int y = 0; y < size; ++y) {
			/* t: 0 at the root (the bottom row), 1 at the tip */
			float t = (float)(size - 1 - y) / tall;

			if (t > 1.0f)
				continue;

			float cx = root + bend * t * t;
			float hw = half * (1.0f - t) + 0.35f;
			float lum = 0.55f + 0.45f * t;
			uint32_t r = (uint32_t)(255.0f * lum *
						(0.92f + 0.08f * hue)),
				 g = (uint32_t)(255.0f * lum),
				 b = (uint32_t)(255.0f * lum *
						(0.88f - 0.1f * hue));

			for (int x = (int)(cx - hw); x <= (int)(cx + hw); ++x) {
				if (x < 0 || x >= size)
					continue;
				px[y * size + x] = 0xff000000u | r << 16 |
						   g << 8 | b;
			}
		}
	}
}

/*
 * The next mip level of the blade texture: a 2x2 box, its alpha raised so thin
 * blades still pass the alpha test far away.
 */
static void grass_mip(const uint32_t *src, int size, uint32_t *dst)
{
	int half = size / 2;

	for (int y = 0; y < half; ++y)
		for (int x = 0; x < half; ++x) {
			uint32_t q[4] = { src[2 * y * size + 2 * x],
					  src[2 * y * size + 2 * x + 1],
					  src[(2 * y + 1) * size + 2 * x],
					  src[(2 * y + 1) * size + 2 * x + 1] };
			uint32_t out = 0;

			for (int sh = 0; sh < 32; sh += 8) {
				uint32_t sum = 0;

				for (int k = 0; k < 4; ++k)
					sum += (q[k] >> sh) & 255;
				sum = (sum + 2) / 4;
				if (sh == 24)
					sum = sum * 3 / 2 > 255 ? 255 :
								  sum * 3 / 2;
				out |= sum << sh;
			}
			dst[y * half + x] = out;
		}
}

static void grass_init(struct grass *g)
{
	memset(g, 0, sizeof(*g));
}

/* Forgets everything: a new zone. drop releases each cell's buffers. */
static void grass_reset(struct grass *g, GrassDrop drop, void *ctx)
{
	for (uint32_t i = 0; i < g->ncell; ++i) {
		struct grass_cell *c = &g->cell[i];

		if (drop && (c->gpu[0] || c->gpu[1]))
			drop(c, ctx);
		free(c->tri);
		free(c->v);
		free(c->ix);
	}
	free(g->tri);
	free(g->cell);
	free(g->map);
	free(g->seen);

	struct grass_conf conf = g->conf;

	grass_init(g);
	g->conf = conf;
}

/*
 * Marks a key as taken. 1 when it already was; 0 when it is new (or the set is
 * full, so nothing more is taken).
 */
static int grass_seen(struct grass *g, uint64_t key)
{
	if (!key)
		key = 1;
	if ((g->nseen + 1) * 2 > g->scap) {
		uint32_t cap = g->scap ? g->scap * 2 : 4096;
		uint64_t *s = (uint64_t *)calloc(cap, sizeof(*s));

		if (!s)
			return 1;
		for (uint32_t i = 0; i < g->scap; ++i) {
			uint64_t k = g->seen[i];
			uint32_t j;

			if (!k)
				continue;
			j = grass_hash((uint32_t)k ^ (uint32_t)(k >> 32));
			while (s[j & (cap - 1)])
				j++;
			s[j & (cap - 1)] = k;
		}
		free(g->seen);
		g->seen = s;
		g->scap = cap;
	}

	uint32_t j = grass_hash((uint32_t)key ^ (uint32_t)(key >> 32));

	for (;; ++j) {
		uint64_t *at = &g->seen[j & (g->scap - 1)];

		if (*at == key)
			return 1;
		if (!*at) {
			*at = key, g->nseen++;
			return 0;
		}
	}
}

static inline uint32_t grass_cell_hash(int32_t cx, int32_t cz)
{
	return grass_hash((uint32_t)cx * 0x9e3779b1u ^ (uint32_t)cz);
}

/* The cell at (cx, cz), made when make is set; NULL when there is none. */
static struct grass_cell *grass_cell(struct grass *g, int32_t cx, int32_t cz,
				     int make)
{
	if (g->mcap) {
		for (uint32_t j = grass_cell_hash(cx, cz);; ++j) {
			int32_t i = g->map[j & (g->mcap - 1)];

			if (!i)
				break;
			if (g->cell[i - 1].cx == cx && g->cell[i - 1].cz == cz)
				return &g->cell[i - 1];
		}
	}
	if (!make)
		return NULL;
	if (g->ncell == g->ccap) {
		uint32_t cap = g->ccap ? g->ccap * 2 : 256;
		struct grass_cell *c =
			(struct grass_cell *)realloc(g->cell, cap * sizeof(*c));

		if (!c)
			return NULL;
		g->cell = c;
		g->ccap = cap;
	}
	if ((g->ncell + 1) * 2 > g->mcap) {
		uint32_t cap = g->mcap ? g->mcap * 2 : 512;
		int32_t *m = (int32_t *)calloc(cap, sizeof(*m));

		if (!m)
			return NULL;
		for (uint32_t i = 0; i < g->ncell; ++i) {
			uint32_t j =
				grass_cell_hash(g->cell[i].cx, g->cell[i].cz);

			while (m[j & (cap - 1)])
				j++;
			m[j & (cap - 1)] = (int32_t)i + 1;
		}
		free(g->map);
		g->map = m;
		g->mcap = cap;
	}

	struct grass_cell *c = &g->cell[g->ncell];
	uint32_t j = grass_cell_hash(cx, cz);

	memset(c, 0, sizeof(*c));
	c->cx = cx, c->cz = cz, c->band = -1;
	while (g->map[j & (g->mcap - 1)])
		j++;
	g->map[j & (g->mcap - 1)] = (int32_t)(g->ncell + 1);
	g->ncell++;
	return c;
}

static inline void grass_sub(float *r, const float *a, const float *b)
{
	r[0] = a[0] - b[0], r[1] = a[1] - b[1], r[2] = a[2] - b[2];
}

static inline void grass_cross(float *r, const float *a, const float *b)
{
	r[0] = a[1] * b[2] - a[2] * b[1];
	r[1] = a[2] * b[0] - a[0] * b[2];
	r[2] = a[0] * b[1] - a[1] * b[0];
}

/*
 * One ground triangle in world space: positions, normals and colours (D3DCOLOR
 * layout, tint already in). Ground facing more than about 80 degrees from up
 * is dropped; grass_update() applies the slope setting. The same triangle given
 * twice is taken once.
 */
static void grass_add(struct grass *g, const float p[3][3], const float n[3][3],
		      const uint32_t c[3])
{
	float e1[3], e2[3], fn[3];

	if (g->ntri >= GRASS_MAX_TRIS) {
		g->full = 1;
		return;
	}
	grass_sub(e1, p[1], p[0]);
	grass_sub(e2, p[2], p[0]);
	grass_cross(fn, e1, e2);

	float len = sqrtf(fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2]);

	if (!(len > 1e-6f) || !isfinite(len))
		return;

	/* winding says nothing here: up is -y whichever way it faces */
	float up = fabsf(fn[1]) / len;

	if (up < 0.17f)
		return;

	uint32_t seed = 0x2545f491u;

	for (int v = 0; v < 3; ++v)
		for (int k = 0; k < 3; ++k)
			seed = grass_hash(seed ^ (uint32_t)(int32_t)lrintf(
							 p[v][k] * 32.0f));
	if (grass_seen(g, (uint64_t)seed << 32 | 0x7472u))
		return;
	if (g->ntri == g->tcap) {
		uint32_t cap = g->tcap ? g->tcap * 2 : 4096;
		struct grass_tri *t =
			(struct grass_tri *)realloc(g->tri, cap * sizeof(*t));

		if (!t)
			return;
		g->tri = t;
		g->tcap = cap;
	}

	struct grass_tri *t = &g->tri[g->ntri];

	memcpy(t->p, p, sizeof(t->p));
	for (int v = 0; v < 3; ++v) {
		float l = sqrtf(n[v][0] * n[v][0] + n[v][1] * n[v][1] +
				n[v][2] * n[v][2]);

		/* a normal pointing down (+y) or missing: the face's, up */
		if (!(l > 1e-6f) || n[v][1] > 0.0f) {
			float s = fn[1] > 0.0f ? -1.0f / len : 1.0f / len;

			for (int k = 0; k < 3; ++k)
				t->n[v][k] = fn[k] * s;
		} else {
			for (int k = 0; k < 3; ++k)
				t->n[v][k] = n[v][k] / l;
		}
	}
	memcpy(t->c, c, sizeof(t->c));
	t->up = up;
	t->area = 0.5f * len;
	t->seed = seed;

	/* into every cell its bounds touch */
	float lo[2] = { p[0][0], p[0][2] }, hi[2] = { p[0][0], p[0][2] };

	for (int v = 1; v < 3; ++v) {
		lo[0] = fminf(lo[0], p[v][0]);
		hi[0] = fmaxf(hi[0], p[v][0]);
		lo[1] = fminf(lo[1], p[v][2]);
		hi[1] = fmaxf(hi[1], p[v][2]);
	}

	int32_t x0 = (int32_t)floorf(lo[0] / GRASS_CELL),
		x1 = (int32_t)floorf(hi[0] / GRASS_CELL),
		z0 = (int32_t)floorf(lo[1] / GRASS_CELL),
		z1 = (int32_t)floorf(hi[1] / GRASS_CELL);

	/* a triangle no ground has: thousands of cells */
	if (x1 - x0 > 64 || z1 - z0 > 64)
		return;
	for (int32_t cz = z0; cz <= z1; ++cz)
		for (int32_t cx = x0; cx <= x1; ++cx) {
			struct grass_cell *cl = grass_cell(g, cx, cz, 1);

			if (!cl)
				continue;
			if (cl->ntri == cl->cap) {
				uint32_t cap = cl->cap ? cl->cap * 2 : 16;
				uint32_t *r = (uint32_t *)realloc(
					cl->tri, cap * sizeof(*r));

				if (!r)
					continue;
				cl->tri = r;
				cl->cap = cap;
			}
			cl->tri[cl->ntri++] = g->ntri;
			cl->band = -1; /* new ground: build again */
		}
	g->ntri++;
}

/* The share of tufts a band keeps: all near the player, fewer far away. */
static inline float grass_keep(int band)
{
	static const float keep[4] = { 1.0f, 0.55f, 0.3f, 0.16f };

	return keep[band < 0 ? 0 : band > 3 ? 3 : band];
}

static inline float grass_dist(const struct grass_cell *c, const float at[3])
{
	float dx = ((float)c->cx + 0.5f) * GRASS_CELL - at[0];
	float dz = ((float)c->cz + 0.5f) * GRASS_CELL - at[2];

	return sqrtf(dx * dx + dz * dz);
}

/* The band a cell this far away gets, or -1 for none. */
static inline int grass_band(float d, float radius)
{
	if (d > radius + GRASS_CELL * 0.71f)
		return -1;
	return d < radius * 0.3f  ? 0 :
	       d < radius * 0.55f ? 1 :
	       d < radius * 0.8f  ? 2 :
				    3;
}

/* Builds a cell's tufts for a band. 0 when out of memory. */
static int grass_build(struct grass *g, struct grass_cell *c, int band)
{
	const struct grass_conf *k = &g->conf;
	float x0 = (float)c->cx * GRASS_CELL, z0 = (float)c->cz * GRASS_CELL;
	float keep = grass_keep(band);
	float min_up = cosf(k->slope * 3.14159265f / 180.0f);
	uint32_t tufts = 0;

	if (!c->v) {
		c->v = (struct grass_vtx *)malloc(GRASS_CELL_TUFTS * 8 *
						  sizeof(*c->v));
		c->ix = (uint16_t *)malloc(GRASS_CELL_TUFTS * 12 *
					   sizeof(*c->ix));
		if (!c->v || !c->ix) {
			free(c->v);
			free(c->ix);
			c->v = NULL;
			c->ix = NULL;
			return 0;
		}
	}
	c->lo[0] = c->lo[1] = c->lo[2] = 1e30f;
	c->hi[0] = c->hi[1] = c->hi[2] = -1e30f;
	for (uint32_t i = 0; i < c->ntri && tufts < GRASS_CELL_TUFTS; ++i) {
		const struct grass_tri *t = &g->tri[c->tri[i]];

		if (t->up < min_up)
			continue;

		float want = t->area * k->density;
		uint32_t s = t->seed;
		uint32_t n = (uint32_t)want;

		if (grass_rand(&s) < want - (float)n)
			n++;
		if (n > 65536)
			n = 65536;
		for (uint32_t j = 0; j < n && tufts < GRASS_CELL_TUFTS; ++j) {
			float r1 = sqrtf(grass_rand(&s)), r2 = grass_rand(&s);
			float r3 = grass_rand(&s), yaw = grass_rand(&s);
			float hv = grass_rand(&s), cv = grass_rand(&s);
			float lean = grass_rand(&s), flip = grass_rand(&s);
			float b[3] = { 1.0f - r1, r1 * (1.0f - r2), r1 * r2 };
			float p[3], nm[3];

			for (int a = 0; a < 3; ++a) {
				p[a] = b[0] * t->p[0][a] + b[1] * t->p[1][a] +
				       b[2] * t->p[2][a];
				nm[a] = b[0] * t->n[0][a] + b[1] * t->n[1][a] +
					b[2] * t->n[2][a];
			}
			if (r3 >= keep || p[0] < x0 ||
			    p[0] >= x0 + GRASS_CELL || p[2] < z0 ||
			    p[2] >= z0 + GRASS_CELL)
				continue;

			/* the nearest corner's colour, a little varied */
			int near = b[0] >= b[1] && b[0] >= b[2] ? 0 :
				   b[1] >= b[2]			? 1 :
								  2;
			uint32_t col = grass_mul(t->c[near], 0xffffffu,
						 0.85f + 0.3f * cv);
			float h = k->height * (0.65f + 0.7f * hv);
			float w = k->width * 0.5f;
			float a = yaw * 3.14159265f;
			float lx = (lean - 0.5f) * 0.3f * h * cosf(a * 3.0f);
			float lz = (lean - 0.5f) * 0.3f * h * sinf(a * 3.0f);
			struct grass_vtx *v = &c->v[tufts * 8];
			uint16_t *ix = &c->ix[tufts * 12];
			uint16_t base = (uint16_t)(tufts * 8);

			for (int q = 0; q < 2; ++q) {
				float dx = cosf(a + q * 1.5707963f) * w;
				float dz = sinf(a + q * 1.5707963f) * w;
				float u0 = flip < 0.5f ? 0.0f : 1.0f;

				for (int e = 0; e < 4; ++e) {
					struct grass_vtx *o = &v[q * 4 + e];
					float side = e & 1 ? 1.0f : -1.0f;
					int top = e >= 2;

					/* roots sink into the ground */
					o->p[0] = p[0] + side * dx +
						  (top ? lx : 0.0f);
					o->p[1] = p[1] + (top ? -h : 0.04f * h);
					o->p[2] = p[2] + side * dz +
						  (top ? lz : 0.0f);
					memcpy(o->n, nm, sizeof(o->n));
					o->c = col;
					o->uv[0] = e & 1 ? 1.0f - u0 : u0;
					o->uv[1] = top ? 0.0f : 1.0f;
					for (int m = 0; m < 3; ++m) {
						c->lo[m] = fminf(c->lo[m],
								 o->p[m]);
						c->hi[m] = fmaxf(c->hi[m],
								 o->p[m]);
					}
				}

				uint16_t qb = (uint16_t)(base + q * 4);
				uint16_t *qi = ix + q * 6;

				qi[0] = qb, qi[1] = (uint16_t)(qb + 1),
				qi[2] = (uint16_t)(qb + 2);
				qi[3] = (uint16_t)(qb + 2),
				qi[4] = (uint16_t)(qb + 1),
				qi[5] = (uint16_t)(qb + 3);
			}
			tufts++;
		}
	}
	c->nv = tufts * 8, c->ni = tufts * 12;
	c->band = (int8_t)band;
	c->dirty = 1;
	return 1;
}

static void grass_unbuild(struct grass_cell *c, GrassDrop drop, void *ctx)
{
	if (drop && (c->gpu[0] || c->gpu[1]))
		drop(c, ctx);
	c->gpu[0] = c->gpu[1] = NULL;
	free(c->v);
	free(c->ix);
	c->v = NULL;
	c->ix = NULL;
	c->nv = c->ni = 0;
	c->band = -1;
}

/*
 * Makes the cells around at[] (the player, in world space) match the settings:
 * builds the nearest that need it, a few a frame, and frees the far ones. A
 * new conf rebuilds everything.
 */
static void grass_update(struct grass *g, const struct grass_conf *k,
			 const float at[3], GrassDrop drop, void *ctx)
{
	if (memcmp(&g->conf, k, sizeof(*k))) {
		g->conf = *k;
		for (uint32_t i = 0; i < g->ncell; ++i)
			grass_unbuild(&g->cell[i], drop, ctx);
	}

	/* the nearest cells wanting a build */
	struct grass_cell *want[GRASS_BUILDS];
	float wd[GRASS_BUILDS];
	int nw = 0;

	for (uint32_t i = 0; i < g->ncell; ++i) {
		struct grass_cell *c = &g->cell[i];
		float d = grass_dist(c, at);
		int band = grass_band(d, k->radius);

		if (band < 0) {
			/* a little past the edge before it goes */
			if (c->v && d > k->radius + GRASS_CELL * 2.0f)
				grass_unbuild(c, drop, ctx);
			continue;
		}
		if (c->band == band && c->v)
			continue;

		int j;

		if (nw < GRASS_BUILDS)
			j = nw++;
		else if (d < wd[GRASS_BUILDS - 1])
			j = GRASS_BUILDS - 1;
		else
			continue;
		while (j > 0 && wd[j - 1] > d) {
			want[j] = want[j - 1];
			wd[j] = wd[j - 1];
			j--;
		}
		want[j] = c, wd[j] = d;
	}
	for (int i = 0; i < nw; ++i) {
		struct grass_cell *c = want[i];

		if (c->gpu[0] || c->gpu[1]) {
			if (drop)
				drop(c, ctx);
			c->gpu[0] = c->gpu[1] = NULL;
		}
		grass_build(g, c, grass_band(wd[i], k->radius));
	}
}

/*
 * A cell's vertices with their tips bent by the wind at time t (seconds), into
 * out (c->nv of them). Gusts roll across the ground, so neighbours sway
 * together.
 */
static void grass_sway(const struct grass_cell *c, float wind, float t,
		       struct grass_vtx *out)
{
	memcpy(out, c->v, c->nv * sizeof(*out));
	for (uint32_t i = 0; i < c->nv; i += 4) {
		struct grass_vtx *top = &out[i + 2];
		float h = top->p[1] - out[i].p[1]; /* negative: up is -y */
		float x = top->p[0], z = top->p[2];
		float gust = sinf(t * 1.3f + x * 0.21f + z * 0.13f) * 0.7f +
			     sinf(t * 2.9f + x * 0.53f - z * 0.37f) * 0.3f;
		float off = gust * wind * -h;

		for (int e = 2; e < 4; ++e) {
			out[i + e].p[0] += off * 0.8f;
			out[i + e].p[2] += off * 0.6f;
		}
	}
}
