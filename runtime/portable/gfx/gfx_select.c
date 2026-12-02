/*
 * gfx.h's entry points for a build with several back ends (GFX_MULTI,
 * gfx_select.h). Each goes to the back end gfx_select chose. If its gfx_init
 * fails, the others are tried in order, the default first. A Parallels VM's
 * adapter, for one, has no Direct3D 12 that gfx_d3d12.c can use, but has
 * Direct3D 11.
 */
#include <stdio.h>
#include <string.h>

#include "gfx_select.h"

/* The default first. */
#define NALL 2
static const struct gfx_backend *const g_all[NALL] = { &gfx_backend_d3d12,
						       &gfx_backend_d3d11 };

static const struct gfx_backend *g_be = &gfx_backend_d3d12;
static int g_up; /* a back end's gfx_init succeeded: it stays */

int gfx_profiling;

int gfx_backends(const struct gfx_backend_info **list)
{
	static struct gfx_backend_info info[NALL];

	for (int i = 0; i < NALL; ++i)
		info[i] = g_all[i]->info;
	*list = info;
	return NALL;
}

int gfx_select(const char *id)
{
	for (int i = 0; i < NALL; ++i) {
		if (id && !strcmp(id, g_all[i]->info.id)) {
			if (!g_up)
				g_be = g_all[i];
			return 1;
		}
	}
	return 0;
}

int gfx_init(void *sdl_window, int vsync)
{
	const struct gfx_backend *want = g_be;
	int ok = g_be->init(sdl_window, vsync);

	for (int i = 0; !ok && !g_up && i < NALL; ++i) {
		if (g_all[i] == want)
			continue;
		fprintf(stderr, "[recomp] gfx: %s failed; trying %s\n",
			g_be->info.title, g_all[i]->info.title);
		g_be = g_all[i];
		ok = g_be->init(sdl_window, vsync);
	}
	if (!ok) {
		g_be = want;
		return 0;
	}
	if (!g_up)
		fprintf(stderr, "[recomp] gfx: drawing with %s\n",
			g_be->info.title);
	g_up = 1;
	gfx_profiling = *g_be->profiling;
	return 1;
}

uint64_t gfx_window_flags(void)
{
	return g_be->window_flags();
}

void gfx_resize(uint32_t w, uint32_t h)
{
	g_be->resize(w, h);
}

GfxBuf *gfx_buf_create(uint32_t size)
{
	return g_be->buf_create(size);
}

void gfx_buf_destroy(GfxBuf *b)
{
	g_be->buf_destroy(b);
}

void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	g_be->buf_upload(b, data, size);
}

GfxTex *gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use)
{
	return g_be->tex_create(type, d3dfmt, w, h, levels, use);
}

void gfx_tex_destroy(GfxTex *t)
{
	g_be->tex_destroy(t);
}

void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch)
{
	g_be->tex_upload(t, face, level, src, pitch);
}

void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch)
{
	g_be->tex_upload_rect(t, face, level, x, y, w, h, src, pitch);
}

void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	g_be->tex_read(t, face, level, dst, pitch);
}

void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	g_be->tex_read_async(t, face, level, dst, pitch);
}

void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	g_be->copy(src, sface, slevel, sx, sy, w, h, dst, dface, dlevel, dx,
		   dy);
}

void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth)
{
	g_be->set_targets(color, face, level, depth);
}

void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	g_be->clear(nrects, rects, flags, color, z, stencil, vp);
}

void gfx_draw(const GfxDraw *d)
{
	g_be->draw(d);
}

void gfx_scene_done(GfxTex *color, const GfxScene *s)
{
	g_be->scene_done(color, s);
}

void gfx_trace_dump(const char *path)
{
	g_be->trace_dump(path);
}

void gfx_set_focus(const float *pos)
{
	g_be->set_focus(pos);
}

void gfx_set_moghouse(int in)
{
	g_be->set_moghouse(in);
}

int gfx_sun_shadows_shown(void)
{
	return g_be->sun_shadows_shown();
}

float gfx_sun_prime(float *center)
{
	return g_be->sun_prime(center);
}

int gfx_world_supported(void)
{
	return g_be->world_supported();
}

int gfx_sdf_supported(void)
{
	return g_be->sdf_supported();
}

int gfx_world_draw(const GfxWorldFrame *f)
{
	return g_be->world_draw(f);
}

void gfx_world_time(int pass)
{
	g_be->world_time(pass);
}

int gfx_chars_draw(const GfxCharFrame *f)
{
	return g_be->chars_draw(f);
}

int gfx_chars_env(void)
{
	return g_be->chars_env();
}

void gfx_lamps(const GfxWorldLight *l, uint32_t n)
{
	g_be->lamps(l, n);
}

void gfx_set_fixed_light(int fixed)
{
	g_be->set_fixed_light(fixed);
}

void gfx_set_weather(int weather)
{
	g_be->set_weather(weather);
}

void gfx_shadow_begin(const GfxShadowFrame *f)
{
	g_be->shadow_begin(f);
}

void gfx_gi_zone(const GfxGiZone *z)
{
	g_be->gi_zone(z);
}

void gfx_gi_frame(const GfxGiFrame *f)
{
	g_be->gi_frame(f);
}

int gfx_rt_supported(void)
{
	return g_be->rt_supported();
}

void gfx_present(GfxTex *backbuffer)
{
	g_be->present(backbuffer);
}

void gfx_finish(void)
{
	g_be->finish();
}

void gfx_set_sync_pipelines(int on)
{
	g_be->set_sync_pipelines(on);
}

uint32_t gfx_failures(void)
{
	return g_be->failures();
}

uint64_t gfx_now_ns(void)
{
	return g_be->now_ns();
}

void gfx_prof_front(uint64_t ns)
{
	g_be->prof_front(ns);
}

void gfx_prof_skip(int reason)
{
	g_be->prof_skip(reason);
}

void gfx_prof_shim(uint64_t ns)
{
	g_be->prof_shim(ns);
}
