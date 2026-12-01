/*
 * Choosing a graphics back end when a build links several (GFX_MULTI: the
 * Windows host, with Direct3D 12 and Direct3D 11).
 *
 * Each back end defines GFX_BACKEND to its id and includes this header before
 * gfx.h. Its gfx.h entry points then become gfx_<id>_*, and it lists them in
 * a struct gfx_backend named gfx_backend_<id>. gfx_select.c defines the real
 * gfx.h calls, which go to the chosen back end. Builds with one back end
 * leave GFX_MULTI undefined, so nothing is renamed.
 */
#pragma once

#include <stdint.h>
#include <string.h>

#if defined(GFX_MULTI) && defined(GFX_BACKEND)
#define GFX_RENAME_(be, name) gfx_##be##_##name
#define GFX_RENAME(be, name) GFX_RENAME_(be, name)
#define gfx_profiling GFX_RENAME(GFX_BACKEND, profiling)
#define gfx_window_flags GFX_RENAME(GFX_BACKEND, window_flags)
#define gfx_init GFX_RENAME(GFX_BACKEND, init)
#define gfx_resize GFX_RENAME(GFX_BACKEND, resize)
#define gfx_buf_create GFX_RENAME(GFX_BACKEND, buf_create)
#define gfx_buf_destroy GFX_RENAME(GFX_BACKEND, buf_destroy)
#define gfx_buf_upload GFX_RENAME(GFX_BACKEND, buf_upload)
#define gfx_tex_create GFX_RENAME(GFX_BACKEND, tex_create)
#define gfx_tex_destroy GFX_RENAME(GFX_BACKEND, tex_destroy)
#define gfx_tex_upload GFX_RENAME(GFX_BACKEND, tex_upload)
#define gfx_tex_upload_rect GFX_RENAME(GFX_BACKEND, tex_upload_rect)
#define gfx_tex_read GFX_RENAME(GFX_BACKEND, tex_read)
#define gfx_tex_read_async GFX_RENAME(GFX_BACKEND, tex_read_async)
#define gfx_copy GFX_RENAME(GFX_BACKEND, copy)
#define gfx_set_targets GFX_RENAME(GFX_BACKEND, set_targets)
#define gfx_clear GFX_RENAME(GFX_BACKEND, clear)
#define gfx_draw GFX_RENAME(GFX_BACKEND, draw)
#define gfx_scene_done GFX_RENAME(GFX_BACKEND, scene_done)
#define gfx_trace_dump GFX_RENAME(GFX_BACKEND, trace_dump)
#define gfx_set_focus GFX_RENAME(GFX_BACKEND, set_focus)
#define gfx_set_moghouse GFX_RENAME(GFX_BACKEND, set_moghouse)
#define gfx_sun_shadows_shown GFX_RENAME(GFX_BACKEND, sun_shadows_shown)
#define gfx_sun_prime GFX_RENAME(GFX_BACKEND, sun_prime)
#define gfx_world_supported GFX_RENAME(GFX_BACKEND, world_supported)
#define gfx_sdf_supported GFX_RENAME(GFX_BACKEND, sdf_supported)
#define gfx_world_draw GFX_RENAME(GFX_BACKEND, world_draw)
#define gfx_world_time GFX_RENAME(GFX_BACKEND, world_time)
#define gfx_chars_draw GFX_RENAME(GFX_BACKEND, chars_draw)
#define gfx_chars_env GFX_RENAME(GFX_BACKEND, chars_env)
#define gfx_lamps GFX_RENAME(GFX_BACKEND, lamps)
#define gfx_set_fixed_light GFX_RENAME(GFX_BACKEND, set_fixed_light)
#define gfx_set_weather GFX_RENAME(GFX_BACKEND, set_weather)
#define gfx_shadow_begin GFX_RENAME(GFX_BACKEND, shadow_begin)
#define gfx_gi_zone GFX_RENAME(GFX_BACKEND, gi_zone)
#define gfx_gi_frame GFX_RENAME(GFX_BACKEND, gi_frame)
#define gfx_rt_supported GFX_RENAME(GFX_BACKEND, rt_supported)
#define gfx_present GFX_RENAME(GFX_BACKEND, present)
#define gfx_finish GFX_RENAME(GFX_BACKEND, finish)
#define gfx_set_sync_pipelines GFX_RENAME(GFX_BACKEND, set_sync_pipelines)
#define gfx_failures GFX_RENAME(GFX_BACKEND, failures)
#define gfx_now_ns GFX_RENAME(GFX_BACKEND, now_ns)
#define gfx_prof_front GFX_RENAME(GFX_BACKEND, prof_front)
#define gfx_prof_skip GFX_RENAME(GFX_BACKEND, prof_skip)
#define gfx_prof_shim GFX_RENAME(GFX_BACKEND, prof_shim)
#endif

#include "../gfx.h"

struct gfx_backend_info {
	const char *id; /* what --gfx takes: d3d12, d3d11, vulkan, metal */
	const char *title;
};

#if defined(GFX_MULTI)
/* A back end's gfx.h entry points, as gfx_select.c calls them. */
struct gfx_backend {
	struct gfx_backend_info info;
	int *profiling;
	uint64_t (*window_flags)(void);
	int (*init)(void *sdl_window, int vsync);
	void (*resize)(uint32_t w, uint32_t h);

	GfxBuf *(*buf_create)(uint32_t size);
	void (*buf_destroy)(GfxBuf *b);
	void (*buf_upload)(GfxBuf *b, const void *data, uint32_t size);

	GfxTex *(*tex_create)(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
			      uint32_t levels, int use);
	void (*tex_destroy)(GfxTex *t);
	void (*tex_upload)(GfxTex *t, uint32_t face, uint32_t level,
			   const void *src, uint32_t pitch);
	void (*tex_upload_rect)(GfxTex *t, uint32_t face, uint32_t level,
				uint32_t x, uint32_t y, uint32_t w, uint32_t h,
				const void *src, uint32_t pitch);
	void (*tex_read)(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			 uint32_t pitch);
	void (*tex_read_async)(GfxTex *t, uint32_t face, uint32_t level,
			       void *dst, uint32_t pitch);
	void (*copy)(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
		     uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst,
		     uint32_t dface, uint32_t dlevel, uint32_t dx, uint32_t dy);
	void (*set_targets)(GfxTex *color, uint32_t face, uint32_t level,
			    GfxTex *depth);
	void (*clear)(uint32_t nrects, const int32_t *rects, uint32_t flags,
		      uint32_t color, float z, uint32_t stencil,
		      const uint32_t vp[6]);
	void (*draw)(const GfxDraw *d);
	void (*scene_done)(GfxTex *color, const GfxScene *s);
	void (*trace_dump)(const char *path);
	void (*set_focus)(const float *pos);
	void (*set_moghouse)(int in);
	int (*sun_shadows_shown)(void);
	float (*sun_prime)(float *center);
	int (*world_supported)(void);
	int (*sdf_supported)(void);
	int (*world_draw)(const GfxWorldFrame *f);
	void (*world_time)(int pass);
	int (*chars_draw)(const GfxCharFrame *f);
	int (*chars_env)(void);
	void (*lamps)(const GfxWorldLight *l, uint32_t n);
	void (*set_fixed_light)(int fixed);
	void (*set_weather)(int weather);
	void (*shadow_begin)(const GfxShadowFrame *f);
	void (*gi_zone)(const GfxGiZone *z);
	void (*gi_frame)(const GfxGiFrame *f);
	int (*rt_supported)(void);
	void (*present)(GfxTex *backbuffer);
	void (*finish)(void);
	void (*set_sync_pipelines)(int on);
	uint32_t (*failures)(void);
	uint64_t (*now_ns)(void);
	void (*prof_front)(uint64_t ns);
	void (*prof_skip)(int reason);
	void (*prof_shim)(uint64_t ns);
};

extern const struct gfx_backend gfx_backend_d3d12;
extern const struct gfx_backend gfx_backend_d3d11;

/* The back ends in this build, the default first. Returns how many. */
int gfx_backends(const struct gfx_backend_info **list);
/*
 * Picks the back end the next gfx_init brings up. Call it before the window
 * is made. 0 for an id not in this build, which keeps the default.
 */
int gfx_select(const char *id);
#else
#if defined(__APPLE__)
#define GFX_ONLY_ID "metal"
#define GFX_ONLY_TITLE "Metal"
#elif defined(_WIN32)
#define GFX_ONLY_ID "d3d12"
#define GFX_ONLY_TITLE "Direct3D 12"
#elif defined(__linux__) && !defined(__ANDROID__)
#define GFX_ONLY_ID "vulkan"
#define GFX_ONLY_TITLE "Vulkan"
#else
#define GFX_ONLY_ID "default"
#define GFX_ONLY_TITLE "Default"
#endif
static inline int gfx_backends(const struct gfx_backend_info **list)
{
	static const struct gfx_backend_info only = { GFX_ONLY_ID,
						      GFX_ONLY_TITLE };
	*list = &only;
	return 1;
}

static inline int gfx_select(const char *id)
{
	return id && !strcmp(id, GFX_ONLY_ID);
}
#endif
