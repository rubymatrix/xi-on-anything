/*
 * Grass (fx.txt "grass"): tufts on the zone's grassy ground, drawn into the
 * world's scene. An include unit of d3d8.c, every host but the Wii. The tufts
 * themselves are gfx/gfx_grass.h's.
 *
 * - grass_note() looks at each draw of the world. A zone draw (FVF 0x152,
 *   opaque, static buffer) whose texture is green gives its triangles, once,
 *   and its device state. That state is the template the tufts draw with, so
 *   they take the ground's lights, material and fog.
 * - grass_flush() runs when the world's scene ends, before the scene effects.
 *   It grows the cells around the player and draws them into the scene's
 *   target and depth.
 *
 * Everything is dropped at a zone change: half a second with no world drawn,
 * or no player.
 */
#include "../gfx/gfx_grass.h"
#include "../gfx/gfx_key.h"

static struct {
	struct grass g;
	int on; /* the setting, at the last frame */
	int fx_ready;
	struct grass_conf conf;
	GfxDraw tpl; /* a ground draw of this scene */
	int have_tpl;
	float view[16], proj[16];
	GfxTex *color, *depth; /* where the ground went */
	uint32_t cf, cl;
	GfxTex *blade;
	float focus[3];
	int has_focus;
	int fresh; /* reset for this zone change already */
	struct grass_vtx *sway;
	uint32_t sway_cap;
	uint64_t t0;
} g_grass;

static void grass_drop(struct grass_cell *c, void *ctx);

static void grass_fx_frame(void)
{
	int on = gfx_fx_get("grass") != 0.0f;

	if (on != g_grass.on) {
		if (!on)
			grass_reset(&g_grass.g, grass_drop, NULL);
		g_grass.on = on;
	}
	if (on) {
		g_grass.conf = (struct grass_conf){
			.radius = fminf(fmaxf(gfx_fx_get("grass_radius"), 4.0f),
					200.0f),
			.density =
				fminf(fmaxf(gfx_fx_get("grass_density"), 0.1f),
				      64.0f),
			.height = fminf(
				fmaxf(gfx_fx_get("grass_height"), 0.05f), 5.0f),
			.width = fminf(fmaxf(gfx_fx_get("grass_width"), 0.05f),
				       5.0f),
			.slope = fminf(fmaxf(gfx_fx_get("grass_slope"), 5.0f),
				       80.0f),
			.wind = fminf(fmaxf(gfx_fx_get("grass_wind"), 0.0f),
				      1.0f),
		};
	}
	g_grass.fx_ready = 1;
}

/* d3d8.h: from the render queue, in order with the draws */
void d3d8_grass_focus(const float *pos)
{
	g_grass.has_focus = pos != NULL;
	if (pos)
		memcpy(g_grass.focus, pos, sizeof(g_grass.focus));
}

static void grass_drop(struct grass_cell *c, void *ctx)
{
	(void)ctx;
	if (c->gpu[0])
		gfx_buf_destroy((GfxBuf *)c->gpu[0]);
	if (c->gpu[1])
		gfx_buf_destroy((GfxBuf *)c->gpu[1]);
	c->gpu[0] = c->gpu[1] = NULL;
}

/* A zone change: nothing kept from the zone before. */
static void grass_new_place(void)
{
	if (g_sunv.idle < 30 && g_grass.has_focus) {
		g_grass.fresh = 0;
		return;
	}
	if (g_grass.fresh)
		return;
	grass_reset(&g_grass.g, grass_drop, NULL);
	g_grass.fresh = 1;
}

/*
 * Whether a texture is grass, from its smallest level of at least 8x8 that is
 * in memory. Decided once per texture.
 */
static int grass_texture(Obj *t, uint32_t *tint)
{
	if (!t || t->kind != O_TEXTURE)
		return 0;
	if (!t->grass) {
		t->grass = 1;
		for (int l = (int)t->nsubs - 1; l >= 0; --l) {
			Obj *s = obj(t->subs[l]);

			if (!s || !s->mem || s->width < 8 || s->height < 8)
				continue;
			if (grass_tex_tint(s->format, s->width, s->height,
					   fmt_pitch(s->format, s->width),
					   (const uint8_t *)GUEST_PTR(s->mem),
					   &t->grass_tint))
				t->grass = 2;
			if (getenv("FFXI_GRASS_LOG"))
				rt_log("[recomp] grass: texture %08x %ux%u tint %06x: %s\n",
				       t->guest, s->width, s->height,
				       t->grass_tint,
				       t->grass == 2 ? "grass" : "not grass");
			break;
		}
	}
	*tint = t->grass_tint;
	return t->grass == 2;
}

static void grass_xform(float *out, const float *v, const float *m, float w)
{
	for (int j = 0; j < 3; ++j)
		out[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] +
			 w * m[12 + j];
}

/* A ground draw's triangles, in world space, into the grass. */
static void grass_take(const Obj *vb, uint32_t prim, uint32_t count,
		       uint32_t first, uint32_t tint)
{
	const float *world = g_dev.cur.xf[24];
	uint32_t nv = prim == 4 ? count * 3 : count + 2;

	if ((uint64_t)(first + nv) * 36 > vb->size)
		return;

	const uint8_t *base =
		(const uint8_t *)GUEST_PTR(vb->mem) + (size_t)first * 36;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t at[3];
		float p[3][3], n[3][3];
		uint32_t c[3];

		if (prim == 4)
			at[0] = i * 3, at[1] = i * 3 + 1, at[2] = i * 3 + 2;
		else
			at[0] = i, at[1] = i + 1, at[2] = i + 2;
		for (int v = 0; v < 3; ++v) {
			const uint8_t *src = base + (size_t)at[v] * 36;
			float pos[3], nrm[3];

			memcpy(pos, src, 12);
			memcpy(nrm, src + 12, 12);
			memcpy(&c[v], src + 24, 4);
			grass_xform(p[v], pos, world, 1.0f);
			grass_xform(n[v], nrm, world, 0.0f);
			c[v] = grass_mul(c[v], tint, 1.0f);
		}
		grass_add(&g_grass.g, p, n, c);
	}
}

/* scene_note's draw: grass ground or not. */
static void grass_note(const GfxDraw *d, uint32_t prim, uint32_t count,
		       uint32_t first, uint32_t indices, uint32_t up_data)
{
	if (!g_grass.on || !d->caster || indices || up_data || d->vs.prog ||
	    d->vs.rhw || d->pipe.blend || (prim != 4 && prim != 5) ||
	    g_dev.cur.vs != 0x152u || g_dev.cur.stride[0] != 36)
		return;

	Obj *vb = cur_stream(0);
	uint32_t tint;

	if (!vb || vb->kind != O_VB || !vb->mem || vb->water ||
	    (vb->usage & 0x200u /* D3DUSAGE_DYNAMIC */) ||
	    !grass_texture(cur_tex(0), &tint))
		return;
	grass_new_place();

	const float *w = g_dev.cur.xf[24];
	struct {
		uint32_t vb, serial, prim, count, first;
		float world[16];
	} key = { vb->guest, vb->serial, prim, count, first, { 0 } };

	memcpy(key.world, w, sizeof(key.world));
	if (!grass_seen(&g_grass.g, gfx_key_hash(&key, sizeof(key))))
		grass_take(vb, prim, count, first, tint);

	/* the template: copied once per scene unless targets change */
	Obj *rt = cur_rt(), *ds = cur_ds();
	uint32_t cf, cl, df, dl;
	GfxTex *color, *depth;

	if (!rt || !ds)
		return;
	color = surface_gpu(rt, &cf, &cl);
	depth = surface_gpu(ds, &df, &dl);
	if (!color || !depth)
		return;
	if (!g_grass.have_tpl || g_grass.color != color ||
	    g_grass.depth != depth || g_grass.cf != cf || g_grass.cl != cl) {
		g_grass.color = color;
		g_grass.depth = depth;
		g_grass.cf = cf;
		g_grass.cl = cl;
		g_grass.tpl = *d;
		memcpy(g_grass.view, g_dev.cur.xf[2], 64);
		memcpy(g_grass.proj, g_dev.cur.xf[3], 64);
		g_grass.have_tpl = 1;
	}
}

static GfxTex *grass_blade_texture(void)
{
	enum { SIZE = 64, LEVELS = 5 };
	static uint32_t px[2][SIZE * SIZE];

	if (g_grass.blade)
		return g_grass.blade;
	g_grass.blade = gfx_tex_create(GFX_TEX_2D, FMT_A8R8G8B8, SIZE, SIZE,
				       LEVELS, GFX_USE_SAMPLE);
	if (!g_grass.blade)
		return NULL;
	grass_blades(px[0], SIZE);
	for (int l = 0, s = SIZE; l < LEVELS; ++l, s /= 2) {
		gfx_tex_upload(g_grass.blade, 0, 0 + l, px[l & 1],
			       (uint32_t)s * 4);
		if (l + 1 < LEVELS)
			grass_mip(px[l & 1], s, px[(l + 1) & 1]);
	}
	return g_grass.blade;
}

/* Whether a box in world space may be in view: not wholly past one side. */
static int grass_visible(const float *vp, const float *lo, const float *hi)
{
	int out[6] = { 0 };

	for (int k = 0; k < 8; ++k) {
		float p[3] = { k & 1 ? hi[0] : lo[0], k & 2 ? hi[1] : lo[1],
			       k & 4 ? hi[2] : lo[2] };
		float c[4];

		for (int j = 0; j < 4; ++j)
			c[j] = p[0] * vp[j] + p[1] * vp[4 + j] +
			       p[2] * vp[8 + j] + vp[12 + j];
		out[0] += c[0]<-c[3], out[1] += c[0]> c[3];
		out[2] += c[1]<-c[3], out[3] += c[1]> c[3];
		out[4] += c[2]<0.0f, out[5] += c[2]> c[3];
	}
	for (int j = 0; j < 6; ++j)
		if (out[j] == 8)
			return 0;
	return 1;
}

/* The world's scene is done: grow and draw the grass into it. */
static void grass_flush(void)
{
	if (!g_grass.fx_ready)
		grass_fx_frame();
	if (!g_grass.on || !g_grass.have_tpl)
		return;
	g_grass.have_tpl = 0;
	if (g_grass.color != g_scene.rt)
		return;

	struct grass_conf k = g_grass.conf;
	float at[3];

	if (g_grass.has_focus) {
		memcpy(at, g_grass.focus, sizeof(at));
	} else {
		/* the camera: the view's translation, unrotated */
		const float *v = g_grass.view;

		for (int j = 0; j < 3; ++j)
			at[j] = -(v[12] * v[j * 4] + v[13] * v[j * 4 + 1] +
				  v[14] * v[j * 4 + 2]);
	}
	grass_update(&g_grass.g, &k, at, grass_drop, NULL);

	GfxTex *blade = grass_blade_texture();

	if (!blade)
		return;

	/* the template as a tuft's draw: world space, the blade texture */
	GfxDraw *d = &g_grass.tpl;
	float vp[16];

	mat_mul(vp, g_grass.view, g_grass.proj);
	memcpy(d->u.wvp, vp, 64);
	memcpy(d->u.wv, g_grass.view, 64);
	normal_matrix(d->u.wvit, g_grass.view);
	d->vs.ntex = 1;
	d->vs.tci[0] = 0, d->vs.ttf[0] = 0;
	d->fs.nstages = 1;
	memset(&d->fs.st[1], 0, sizeof(d->fs.st) - sizeof(d->fs.st[0]));
	d->fs.st[0].tex = 1, d->fs.st[0].projected = 0, d->fs.st[0].ncoord = 2;
	d->fs.st[0].aop = 2, d->fs.st[0].aa1 = 2; /* SELECTARG1, TEXTURE */
	d->fs.alpha_func = 5; /* GREATER */
	d->u.params[1] = 96.0f;
	d->pipe.blend = 0;
	d->depth.zenable = 1, d->depth.zwrite = 1;
	memset(d->tex, 0, sizeof(d->tex));
	d->tex[0] = blade;
	d->samp[0].addr_u = d->samp[0].addr_v = 3; /* CLAMP */
	d->samp[0].mag = d->samp[0].min = d->samp[0].mip = 2; /* LINEAR */
	d->samp[0].max_level = 0, d->samp[0].lod_cap = 0;
	d->cull = 1; /* NONE */
	d->caster = 0, d->water = 0, d->zbias = 0;
	d->scissor[2] = 0;
	d->vs_tokens = d->ps_tokens = NULL;
	d->vs_token_count = d->ps_token_count = 0;
	for (int s = 0; s < GFX_NSTREAMS; ++s)
		d->data[s] = NULL, d->buf[s] = NULL, d->buf_off[s] = 0,
		d->size[s] = 0;
	d->u.vofs = 0;
	d->prim = GFX_TRIANGLELIST, d->vertex_start = 0;
	d->index_size = 2;

	if (!g_grass.t0)
		g_grass.t0 = rt_monotonic_ns();

	float t = (float)((double)(rt_monotonic_ns() - g_grass.t0) * 1e-9);

	set_targets_cached(g_grass.color, g_grass.cf, g_grass.cl,
			   g_grass.depth);
	for (uint32_t i = 0; i < g_grass.g.ncell; ++i) {
		struct grass_cell *c = &g_grass.g.cell[i];
		float dist = grass_dist(c, at);

		if (!c->ni || grass_band(dist, k.radius) < 0 ||
		    !grass_visible(vp, c->lo, c->hi))
			continue;
		d->count = c->ni / 3;
		d->indices = c->ix;
		d->ibuf = NULL, d->ibuf_off = 0;
		/* the nearest sway; the rest stand still on the GPU */
		if (k.wind > 0.0f && dist < k.radius * 0.3f + GRASS_CELL) {
			if (g_grass.sway_cap < c->nv) {
				struct grass_vtx *s =
					(struct grass_vtx *)realloc(
						g_grass.sway,
						c->nv * sizeof(*s));

				if (!s)
					continue;
				g_grass.sway = s, g_grass.sway_cap = c->nv;
			}
			grass_sway(c, k.wind, t, g_grass.sway);
			d->buf[0] = NULL;
			d->data[0] = g_grass.sway;
			d->size[0] = c->nv * (uint32_t)sizeof(struct grass_vtx);
		} else {
			if (c->dirty || !c->gpu[0]) {
				grass_drop(c, NULL);
				c->gpu[0] = gfx_buf_create(
					c->nv *
					(uint32_t)sizeof(struct grass_vtx));
				c->gpu[1] = gfx_buf_create(c->ni * 2);
				if (!c->gpu[0] || !c->gpu[1]) {
					grass_drop(c, NULL);
					continue;
				}
				gfx_buf_upload(
					(GfxBuf *)c->gpu[0], c->v,
					c->nv * (uint32_t)sizeof(
							struct grass_vtx));
				gfx_buf_upload((GfxBuf *)c->gpu[1], c->ix,
					       c->ni * 2);
				c->dirty = 0;
			}
			d->data[0] = NULL;
			d->buf[0] = (GfxBuf *)c->gpu[0], d->buf_off[0] = 0;
			d->size[0] = c->nv * (uint32_t)sizeof(struct grass_vtx);
			d->ibuf = (GfxBuf *)c->gpu[1];
		}
		gfx_draw(d);
	}
}
