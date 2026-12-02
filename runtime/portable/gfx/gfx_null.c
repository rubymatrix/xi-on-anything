/*
 * The graphics back end for builds with none (headless, Linux). It accepts
 * everything and draws nothing. It keeps the real back ends' frame profile
 * (FFXI_PROFILE=1) with GPU time at 0, so a headless run measures the game's
 * CPU time alone.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gfx.h"
#include "../plat.h"
#include "runtime.h"

/* --- frame profile --- */
int gfx_profiling;
/* gfx.h's frame trace and frame pacing, which gfx_fx.c holds elsewhere */
int gfx_tracing;
uint32_t gfx_present_tag;
uint64_t gfx_present_at_ns;
int gfx_present_holds;
struct gfx_shown gfx_shown[GFX_SHOWN_RING];
uint32_t gfx_shown_made;
struct gfx_trace gfx_trace;

typedef struct Prof {
	uint64_t frames, draws, bytes, front_ns, present_ns, since_ns, shim_ns;
} Prof;

static Prof g_prof;
static uint32_t g_present_thread;

uint64_t gfx_now_ns(void)
{
	return rt_monotonic_ns();
}
void gfx_prof_front(uint64_t ns)
{
	g_prof.front_ns += ns;
}
void gfx_prof_skip(int reason)
{
	(void)reason;
}

void gfx_prof_shim(uint64_t ns)
{
	if (plat_thread_id() == g_present_thread)
		g_prof.shim_ns += ns;
}

/*
 * At each Present, every two seconds: the average frame and where the time went
 * (same format as gfx_d3d12.c).
 */
static void prof_frame(uint64_t present_start)
{
	uint64_t now = gfx_now_ns();
	g_prof.present_ns += now - present_start;
	g_prof.frames++;
	if (!g_prof.since_ns)
		g_prof.since_ns = now;
	if (now - g_prof.since_ns < 2000000000ull)
		return;
	double f = (double)g_prof.frames, ms = 1e-6 / f;
	double frame = (double)(now - g_prof.since_ns) * ms;
	double front = (double)g_prof.front_ns * ms,
	       pres = (double)g_prof.present_ns * ms,
	       shims = (double)g_prof.shim_ns * ms;
	if (shims > 0)
		fprintf(stderr,
			"[gfx] %.1f fps: frame %.2f ms = game code %.2f + API calls %.2f (draws %.2f [encode 0.00], probe wait 0.00, "
			"present %.2f [swap chain 0.00], other %.2f) | GPU 0.00 ms | %.0f draws, %.0f KB up, 0 new pipelines\n",
			f / ((double)(now - g_prof.since_ns) * 1e-9), frame,
			frame - shims, shims, front, pres, shims - front - pres,
			(double)g_prof.draws / f,
			(double)g_prof.bytes / f / 1024.0);
	else
		fprintf(stderr,
			"[gfx] %.1f fps: frame %.2f ms = game %.2f + d3d %.2f (encode 0.00) + present %.2f (gpu wait 0.00, swap chain 0.00) | "
			"GPU 0.00 ms | %.0f draws, %.0f KB up, 0 new pipelines\n",
			f / ((double)(now - g_prof.since_ns) * 1e-9), frame,
			frame - front - pres, front, pres,
			(double)g_prof.draws / f,
			(double)g_prof.bytes / f / 1024.0);
	fflush(stderr);
	memset(&g_prof, 0, sizeof g_prof);
	g_prof.since_ns = now;
}

/* --- device, which draws nothing --- */
uint64_t gfx_window_flags(void)
{
	return 0;
}

int gfx_init(void *sdl_window, int vsync)
{
	(void)sdl_window, (void)vsync;
	const char *prof = getenv("FFXI_PROFILE");
	gfx_profiling = prof && prof[0] && prof[0] != '0';
	return 0;
}
void gfx_resize(uint32_t w, uint32_t h)
{
	(void)w, (void)h;
}
GfxBuf *gfx_buf_create(uint32_t size)
{
	(void)size;
	return NULL;
}
void gfx_buf_destroy(GfxBuf *b)
{
	(void)b;
}
void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	(void)b, (void)data;
	g_prof.bytes += size;
}
GfxTex *gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use)
{
	(void)type, (void)d3dfmt, (void)w, (void)h, (void)levels, (void)use;
	return NULL;
}
void gfx_tex_destroy(GfxTex *t)
{
	(void)t;
}
void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch)
{
	(void)t, (void)face, (void)level, (void)src, (void)pitch;
}
void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch)
{
	(void)t, (void)face, (void)level, (void)x, (void)y, (void)w, (void)src;
	g_prof.bytes += (uint64_t)h * pitch;
}
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	(void)t, (void)face, (void)level, (void)dst, (void)pitch;
}
void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	(void)t, (void)face, (void)level, (void)dst, (void)pitch;
}
void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	(void)src, (void)sface, (void)slevel, (void)sx, (void)sy, (void)w,
		(void)h, (void)dst, (void)dface, (void)dlevel, (void)dx,
		(void)dy;
}
void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth)
{
	(void)color, (void)face, (void)level, (void)depth;
}
void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	(void)nrects, (void)rects, (void)flags, (void)color, (void)z,
		(void)stencil, (void)vp;
}
/* Counted so frame_budget.py can tell zone frames (>= 500 draws) from menus. */
void gfx_draw(const GfxDraw *d)
{
	(void)d;
	g_prof.draws++;
}
void gfx_present(GfxTex *backbuffer)
{
	(void)backbuffer;
	if (!gfx_profiling)
		return;
	g_present_thread = plat_thread_id();
	prof_frame(gfx_now_ns());
}
void gfx_scene_done(GfxTex *color, const GfxScene *s)
{
	(void)color, (void)s;
}
void gfx_fx_set(const char *key, float v)
{
	(void)key, (void)v;
}
void gfx_set_focus(const float *pos)
{
	(void)pos;
}
void gfx_set_moghouse(int in)
{
	(void)in;
}
int gfx_sun_shadows_shown(void)
{
	return 0;
}
int gfx_sun_shadows_on(void)
{
	return 0;
}
void gfx_set_sun_shadows_unseen(int unseen)
{
	(void)unseen;
}
float gfx_sun_prime(float *center)
{
	(void)center;
	return 0.0f;
}
int gfx_rt_supported(void)
{
	return 0;
}

/* Only Metal has the scene renderer, so the game's own draws stay. */
/* No distance-field glyphs here: texture packs' _sdf entries are not used. */
int gfx_sdf_supported(void)
{
	return 0;
}

int gfx_world_supported(void)
{
	return 0;
}
int gfx_world_draw(const GfxWorldFrame *f)
{
	(void)f;
	return 0;
}
void gfx_world_time(int pass)
{
	(void)pass;
}
void gfx_shadow_begin(const GfxShadowFrame *f)
{
	(void)f;
}
void gfx_gi_zone(const GfxGiZone *z)
{
	(void)z;
}
void gfx_gi_frame(const GfxGiFrame *f)
{
	(void)f;
}
int gfx_chars_draw(const GfxCharFrame *f)
{
	(void)f;
	return 0;
}
int gfx_chars_env(void)
{
	return 0;
}
void gfx_lamps(const GfxWorldLight *l, uint32_t n)
{
	(void)l, (void)n;
}
void gfx_set_fixed_light(int fixed)
{
	(void)fixed;
}
void gfx_set_weather(int weather)
{
	(void)weather;
}
void gfx_pass_timing(int on)
{
	(void)on;
}
int gfx_pass_report(char (*out)[96], int max)
{
	return (void)out, (void)max, 0;
}
float gfx_fx_get(const char *key)
{
	return (void)key, 0.0f;
}
void gfx_trace_dump(const char *path)
{
	(void)path;
}
void gfx_finish(void)
{
}
uint32_t gfx_failures(void)
{
	return 0;
}
void gfx_set_sync_pipelines(int on)
{
	(void)on;
}

#if defined(GFX_QUEUE)
#define GFX_QUEUE_IMPL /* use the back end's own gfx_* names */
#include "gfx_queue.h"
/* The render queue's read (gfx_queue.h). Nothing to wait for here. */
void gfx_tex_read_then(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		       uint32_t pitch, GfxqCall *call)
{
	gfx_tex_read(t, face, level, dst, pitch);
	gfxq_call_done(call);
}
void gfx_init_then(void *sdl_window, int vsync, GfxqCall *call)
{
	gfxq_call_result(call, gfx_init(sdl_window, vsync));
	gfxq_call_done(call);
}
void gfx_web_tick(void)
{
}
#endif
