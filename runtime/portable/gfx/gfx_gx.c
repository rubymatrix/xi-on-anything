/*
 * The graphics back end on the Wii's GX: gfx.h on xiwl's Direct3D 8 device.
 *
 * xiwl's device draws Direct3D 8 with GX: texture stages as TEV programs,
 * lighting, fog, textures converted and cached, render targets through the
 * EFB. It was made for recompiled Xbox titles, whose Direct3D 8 is this
 * game's with other numbers. This file turns each of d3d8.c's draw packets
 * back into that device's states and one draw.
 *
 * - States use the Xbox's values: D3DCMP_* and D3DBLEND_* are OpenGL's
 *   numbers, D3DCULL_* 0x900/0x901, the colour write mask a byte a channel.
 * - Transforms: WORLD is the packet's world x view, VIEW the identity (the
 *   lights are in camera space already), PROJECTION the game's (GfxDraw.proj).
 * - Vertices stay where the game has them: a stream's guest address and
 *   stride, with the FVF the elements make. Pre-transformed (XYZRHW) ones are
 *   copied first, mapped from the game's viewport to the target's, their z
 *   put in the depth buffer's scale as the Xbox's are.
 * - Textures are given by the guest address of their first level. The device
 *   keeps its own GX copy and asks the write watch below whether to read it
 *   again, so d3d8.c must keep the guest's copies. Linear formats whose pitch
 *   is not a multiple of 64 bytes (an Xbox surface's always is) are copied
 *   into a padded buffer of this file's own.
 * - Render targets are the device's: an address of their own with no memory
 *   behind it. A read back is given the caller's buffer at that address.
 *
 * FFXI_WII_GFX=0 draws nothing and leaves the screen to the text console.
 * FFXI_GX_LOG=1 logs a line every two seconds.
 */
#include <malloc.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gfx.h"
#include "app_wii.h"
#include "guest.h"
#include "runtime.h"
#include "wii_wide.h"
#include "wl/base/base.h"
#include "wl/platform/mem.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"
#include "xbox/d3d8/device/target.h"

/* --- frame profile --- */
int gfx_profiling;
static uint32_t g_skips[GFX_NSKIPS];

uint64_t gfx_now_ns(void)
{
	return rt_monotonic_ns();
}

void gfx_prof_front(uint64_t ns)
{
	(void)ns;
}

void gfx_prof_shim(uint64_t ns)
{
	(void)ns;
}

void gfx_prof_skip(int reason)
{
	if (reason >= 0 && reason < GFX_NSKIPS)
		g_skips[reason]++;
}

/* --- objects --- */
struct GfxBuf {
	/* the game's memory: d3d8.c keeps it readable until the next upload */
	const uint8_t *data;
	uint32_t size;
	/* its guest address while the write watch follows it (g_bufs) */
	uint32_t va;
	/* g_clock at its last upload */
	uint32_t written_at;
};

struct GfxTex {
	int type, use;
	uint32_t fmt, w, h, levels;
	/* as the device takes it; data_va 0: nothing to draw with yet */
	WlD3d8Image im;
	/* our own copy: padded rows, or texels that were not the guest's */
	uint8_t *own;
	uint32_t own_pitch, own_bytes;
	uint32_t written_at;
	/* an Xbox linear format: the device takes its coordinates in texels */
	uint8_t linear;
	/* a render target being read back: what its address stands for */
	void *read_dst;
	uint32_t bytes;
	/*
	 * A DXT texture taller than GX's 1024 (the chat log's font, 1024x2048)
	 * goes to the device as two halves. A pre-transformed draw picks its
	 * half by its texture coordinates (gfx_draw).
	 */
	uint8_t tall;
	WlD3d8Image half[2];
};

static WlD3d8Device *g_dev;
static int g_up, g_log;
/* the back buffer: the first target made, or what Present is given */
static GfxTex *g_bb;
static GfxTex *g_target;
static GfxTex *g_depth;
/* the device has g_target and g_depth */
static int g_target_set;
static uint32_t g_clock = 1;
/* addresses for targets: nothing lives there */
static uint32_t g_fake_next = 0xE0000000u;
static uint32_t g_unsupported_tex, g_odd_layout;
static uint64_t g_frames_total;
static int g_view_stale;

static struct {
	uint64_t since, frames, draws, verts;
	uint64_t zero_draws;
} g_st;

/* this program's memory as an address the device can take: the pointer */
#define PVA(p) ((uint32_t)(uintptr_t)(p))

/* The guest's address for guest memory, the pointer itself for ours. */
static uint32_t va_of(const void *p)
{
	uintptr_t g = (uintptr_t)((const uint8_t *)p - GUEST_PTR(0));

	return g < 0x20000000u ? (uint32_t)g : PVA(p);
}

static int in_guest(const void *p)
{
	return (uintptr_t)((const uint8_t *)p - GUEST_PTR(0)) < 0x20000000u;
}

/* --- buffers: the game's own memory --- */
/*
 * The static buffers the write watch follows, sorted by guest address. The
 * device keeps a buffer's converted vertices across draws while it is not
 * written, and d3d8.c uploads a buffer again after a lock that writes it.
 * Without this every vertex of every draw was fetched and converted again.
 */
static struct GfxBuf **g_bufs;
static uint32_t g_nbufs, g_capbufs;

/* the first followed buffer whose address is va or more */
static uint32_t bufs_at(uint32_t va)
{
	uint32_t lo = 0, hi = g_nbufs;

	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;

		if (g_bufs[mid]->va < va)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

static void bufs_drop(GfxBuf *b)
{
	uint32_t i;

	if (!b->va)
		return;
	for (i = bufs_at(b->va); i < g_nbufs && g_bufs[i]->va == b->va; ++i) {
		if (g_bufs[i] == b) {
			memmove(&g_bufs[i], &g_bufs[i + 1],
				(g_nbufs - i - 1) * sizeof(*g_bufs));
			--g_nbufs;
			break;
		}
	}
	b->va = 0;
}

static void bufs_put(GfxBuf *b, uint32_t va)
{
	uint32_t i;

	if (g_nbufs == g_capbufs) {
		uint32_t cap = g_capbufs ? g_capbufs * 2 : 1024;
		GfxBuf **grown = realloc(g_bufs, cap * sizeof(*g_bufs));

		/* not followed: the device fetches it at every draw */
		if (!grown)
			return;
		g_bufs = grown;
		g_capbufs = cap;
	}
	i = bufs_at(va);
	memmove(&g_bufs[i + 1], &g_bufs[i], (g_nbufs - i) * sizeof(*g_bufs));
	g_bufs[i] = b;
	++g_nbufs;
	b->va = va;
}

static GfxBuf *bufs_get(uint32_t va, uint32_t bytes)
{
	uint32_t i = bufs_at(va + 1);
	GfxBuf *b;

	if (!i)
		return NULL;
	b = g_bufs[i - 1];
	return va >= b->va && (uint64_t)va + bytes <=
				       (uint64_t)b->va + b->size ?
		       b :
		       NULL;
}

GfxBuf *gfx_buf_create(uint32_t size)
{
	GfxBuf *b = calloc(1, sizeof(*b));

	if (b)
		b->size = size;
	return b;
}

void gfx_buf_destroy(GfxBuf *b)
{
	if (!b)
		return;
	/* what the device keeps of it goes: the memory is given back */
	if (b->va && g_dev)
		wl_d3d8_invalidate(g_dev, b->va, b->size);
	bufs_drop(b);
	free(b);
}

void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	uint32_t va;

	if (!b)
		return;
	va = data ? va_of(data) : 0;
	if (b->va != va || b->size != size) {
		bufs_drop(b);
		b->data = data;
		b->size = size;
		if (va >= 0x10000u && va < 0x20000000u && size)
			bufs_put(b, va);
	}
	b->written_at = ++g_clock;
}

/* --- textures by address, for the device's write watch --- */
#define MAP 4096u
#define MAP_HOLE ((GfxTex *)1)
static GfxTex *g_map[MAP];

static uint32_t map_slot(uint32_t va)
{
	return (va * 2654435761u) >> 20;
}

static void map_put(GfxTex *t)
{
	uint32_t i, n;

	if (!t->im.data_va)
		return;
	for (i = map_slot(t->im.data_va), n = 0; n < MAP;
	     i = (i + 1) & (MAP - 1), ++n) {
		if (!g_map[i] || g_map[i] == t || g_map[i] == MAP_HOLE) {
			g_map[i] = t;
			return;
		}
	}
}

static GfxTex *map_get(uint32_t va)
{
	uint32_t i, n;

	for (i = map_slot(va), n = 0; n < MAP && g_map[i];
	     i = (i + 1) & (MAP - 1), ++n)
		if (g_map[i] != MAP_HOLE && g_map[i]->im.data_va == va)
			return g_map[i];
	return NULL;
}

static void map_drop(GfxTex *t)
{
	uint32_t i, n;

	if (!t->im.data_va)
		return;
	for (i = map_slot(t->im.data_va), n = 0; n < MAP && g_map[i];
	     i = (i + 1) & (MAP - 1), ++n) {
		if (g_map[i] == t) {
			/* a hole the probes pass over */
			g_map[i] = MAP_HOLE;
			return;
		}
	}
}

/* The tall textures, so the watch can find their bottom halves. */
#define TALL 8
static GfxTex *g_tall[TALL];
/* this draw's half of each stage's tall texture: 0, 1, or -1 for whole */
static int8_t g_half[4];

static GfxTex *tall_get(uint32_t va)
{
	int i;

	for (i = 0; i < TALL; ++i)
		if (g_tall[i] && g_tall[i]->half[1].data_va == va)
			return g_tall[i];
	return NULL;
}

static void tall_drop(GfxTex *t)
{
	int i;

	if (!t->tall)
		return;
	if (g_dev) {
		wl_d3d8_forget(g_dev, t->half[0].key);
		wl_d3d8_forget(g_dev, t->half[1].key);
	}
	for (i = 0; i < TALL; ++i)
		if (g_tall[i] == t)
			g_tall[i] = NULL;
	t->tall = 0;
}

static void *mem_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	(void)bytes;
	if (va >= 0xE0000000u) {
		GfxTex *t = map_get(va);

		return t ? t->read_dst : NULL;
	}
	if (va >= 0x80000000u)
		return (void *)(uintptr_t)va;
	return va >= 0x10000u && va < 0x20000000u ? (void *)GUEST_PTR(va) :
						    NULL;
}

/*
 * Textures and static buffers are followed by their uploads. Anything else
 * (a draw's own vertices) is not: 0, and the device looks at the bytes itself.
 */
static uint32_t mem_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	return map_get(va) || tall_get(va) || bufs_get(va, bytes) ? g_clock : 0;
}

static bool mem_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp)
{
	GfxTex *t = map_get(va);

	(void)ctx;
	if (!t)
		t = tall_get(va);
	if (!t) {
		GfxBuf *b = bufs_get(va, bytes);

		return !b || !stamp || b->written_at > stamp;
	}
	return !stamp || t->written_at > stamp;
}

/* --- the device --- */
uint64_t gfx_window_flags(void)
{
	return 0;
}

static int env_on(const char *k)
{
	const char *e = getenv(k);

	return e && e[0] && e[0] != '0';
}

int gfx_init(void *sdl_window, int vsync)
{
	const char *prof = getenv("FFXI_PROFILE");
	const char *on = getenv("FFXI_WII_GFX");
	const char *mb = getenv("FFXI_WII_TEX_MB");
	uint32_t view_w, arena;
	WlD3d8Config cfg;
	WlVideoInfo vi;
	WlResult r;

	(void)sdl_window;
	(void)vsync;
	gfx_profiling = prof && prof[0] && prof[0] != '0';
	g_log = gfx_profiling || env_on("FFXI_GX_LOG");
	if (on && on[0] == '0')
		return 0;
	if (g_up)
		return 1;
	if (!wl_mem_ready()) {
		rt_log("[gx] xiwl's memory is not up: no pictures\n");
		return 0;
	}
	/*
	 * At 16:9 the game draws 850 columns. The device squeezes them into
	 * the EFB's 640 (anamorphic) and the video interface stretches the
	 * framebuffer back across the screen.
	 */
	view_w = (uint32_t)xi_wii_view_w();
	if (xi_wii_wide())
		(void)wl_platform_video_set_widescreen(WL_WIDESCREEN_STRETCH);
	r = wl_platform_video_init();
	/*
	 * A GX_PixModeSync before TEV colour register loads. Without it the
	 * console latches a wrong colour for some pixels (the SDK's GDTev.c).
	 */
	wl_tev_set_regsync(1);
	if (r == WL_OK)
		r = wl_gx_init();
	if (r != WL_OK) {
		rt_log("[gx] video or GX did not start (%s): no pictures\n",
		       wl_result_name(r));
		return 0;
	}
	arena = (uint32_t)(mb ? strtoul(mb, NULL, 10) : 12u) << 20;
	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = mem_ptr;
	cfg.mem.watch = mem_watch;
	cfg.mem.written = mem_written;
	cfg.width = view_w;
	cfg.height = 480;
	cfg.anamorphic_w = view_w > 640u ? 640u : 0u;
	/* A8R8G8B8: the menus are a target blended over the picture */
	cfg.back_format = 0x12;
	cfg.arena = memalign(32, arena);
	cfg.arena_bytes = cfg.arena ? arena : 0;
	r = wl_d3d8_create(&cfg, &g_dev);
	if (r != WL_OK) {
		rt_log("[gx] the Direct3D 8 device was not made (%s): no pictures\n",
		       wl_result_name(r));
		return 0;
	}
	wl_platform_video_info(&vi);
	rt_log("[gx] picture: %s, the game's %ux480; video %ux%u%s\n",
	       xi_wii_wide() ? "16:9" : "4:3", (unsigned int)view_w,
	       (unsigned int)vi.fb_width, (unsigned int)vi.xfb_height,
	       vi.progressive ? "p" : "i");
	/* the zone's ~29,000 static vertices take about 0.7 to 0.9 MB */
	wl_d3d8_set_vbcache(g_dev, 1536u);
	g_up = 1;
	/* the TV shows the pictures from here, not the log */
	xi_wii_screen_release();
	rt_log("[gx] up: xiwl's Direct3D 8 device on GX, %u MB for its textures and vertices%s\n",
	       arena >> 20, cfg.arena ? "" : " (not had: the heap's)");
	return 1;
}

void gfx_resize(uint32_t w, uint32_t h)
{
	(void)w;
	(void)h;
}

/* --- textures --- */
#define FMT_DXT1 0x31545844u
#define FMT_DXT2 0x32545844u
#define FMT_DXT3 0x33545844u
#define FMT_DXT4 0x34545844u
#define FMT_DXT5 0x35545844u

/*
 * A PC D3DFORMAT as the Xbox's: a linear one (rows, as the PC's are) or DXT.
 * 0: none. bpp: bytes a texel.
 */
static uint32_t xbox_format(uint32_t fmt, uint32_t *bpp, int *dxt)
{
	*dxt = 0;
	*bpp = 0;
	switch (fmt) {
	case 21: /* A8R8G8B8 */
		*bpp = 4;
		return 0x12;
	case 22: /* X8R8G8B8 */
		*bpp = 4;
		return 0x1E;
	case 23: /* R5G6B5 */
		*bpp = 2;
		return 0x11;
	case 24: /* X1R5G5B5 */
		*bpp = 2;
		return 0x1C;
	case 25: /* A1R5G5B5 */
		*bpp = 2;
		return 0x10;
	case 26: /* A4R4G4B4 */
		*bpp = 2;
		return 0x1D;
	case 28: /* A8 */
		*bpp = 1;
		return 0x1F;
	case 50: /* L8 */
		*bpp = 1;
		return 0x13;
	case 51: /* A8L8 */
		*bpp = 2;
		return 0x20;
	case FMT_DXT1:
		*dxt = 1;
		return 0x0C;
	case FMT_DXT2:
	case FMT_DXT3:
		*dxt = 1;
		return 0x0E;
	case FMT_DXT4:
	case FMT_DXT5:
		*dxt = 1;
		return 0x0F;
	default:
		return 0;
	}
}

static uint32_t log2u(uint32_t v)
{
	uint32_t n = 0;

	while ((1u << n) < v)
		++n;
	return n;
}

/* The Format and Size words of a 2D texture of one level. */
static void image_words(WlD3d8Image *im, uint32_t xf, int dxt, uint32_t w,
			uint32_t h, uint32_t pitch)
{
	/* two dimensions, one level */
	im->format = 0x20u | 0x09u | xf << 8 | 1u << 16;
	im->size = 0;
	if (dxt)
		im->format |= log2u(w) << 20 | log2u(h) << 24;
	else
		im->size = ((w - 1) & 0xFFFu) | ((h - 1) & 0xFFFu) << 12 |
			   (pitch / 64 - 1) << 24;
}

GfxTex *gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use)
{
	GfxTex *t;
	uint32_t pitch;

	if (!g_up)
		return NULL;
	t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->type = type;
	t->use = use;
	t->fmt = d3dfmt;
	t->w = w;
	t->h = h;
	t->levels = levels;
	if (use == GFX_USE_SAMPLE)
		return t;
	/* a target: an address of its own, the size of its picture */
	pitch = (w * 4 + 63) & ~63u;
	t->bytes = pitch * h;
	t->im.key = g_fake_next;
	t->im.data_va = g_fake_next;
	g_fake_next += (t->bytes + 0xFFFFu) & ~0xFFFFu;
	if (use == GFX_USE_DEPTH) {
		/* LIN_D24S8 */
		t->im.format = 0x20u | 0x09u | 0x2Eu << 8 | 1u << 16;
		t->im.size = ((w - 1) & 0xFFFu) | ((h - 1) & 0xFFFu) << 12 |
			     (pitch / 64 - 1) << 24;
	} else {
		image_words(&t->im, d3dfmt == 22 ? 0x1E : 0x12, 0, w, h, pitch);
	}
	t->linear = 1;
	map_put(t);
	if (use == GFX_USE_RT && !g_bb)
		g_bb = t;
	return t;
}

void gfx_tex_destroy(GfxTex *t)
{
	if (!t)
		return;
	if (g_bb == t)
		g_bb = NULL;
	if (g_target == t || g_depth == t) {
		if (g_target == t)
			g_target = NULL;
		if (g_depth == t)
			g_depth = NULL;
		g_target_set = 0;
	}
	if (t->im.key && g_dev)
		wl_d3d8_forget(g_dev, t->im.key);
	tall_drop(t);
	map_drop(t);
	free(t->own);
	free(t);
}

/*
 * The texels into our own copy: rows padded to 64 bytes, or a DXT level as
 * it is. Used when the pitch is not an Xbox surface's, or when the texels are
 * not the guest's (a texture pack, the vector icons): the caller may free
 * them, and the device reads a texture again by its address.
 */
static int own_copy(GfxTex *t, const uint8_t *src, uint32_t pitch, uint32_t bpp,
		    int dxt, uint32_t block)
{
	uint32_t y, p, rows, row_bytes;

	if (dxt) {
		p = (t->w + 3) / 4 * block;
		rows = (t->h + 3) / 4;
		row_bytes = p;
	} else {
		p = (t->w * bpp + 63) & ~63u;
		rows = t->h;
		row_bytes = t->w * bpp;
	}
	if (!t->own) {
		t->own_pitch = p;
		t->own_bytes = p * rows;
		t->own = memalign(32, t->own_bytes);
		if (!t->own)
			return 0;
		memset(t->own, 0, t->own_bytes);
	}
	for (y = 0; y < rows; ++y)
		memcpy(t->own + y * t->own_pitch, src + y * pitch, row_bytes);
	return 1;
}

static void tall_split(GfxTex *t, uint32_t xf, uint32_t va)
{
	/* DXT blocks are rows of 4x4 texels: the bottom half starts half way */
	uint32_t block = xf == 0x0C ? 8u : 16u;
	uint32_t at = (t->w / 4) * (t->h / 8) * block;
	int i, k;

	if (t->tall && t->half[0].data_va != va)
		tall_drop(t);
	for (k = 0; k < 2; ++k) {
		image_words(&t->half[k], xf, 1, t->w, t->h / 2, 0);
		t->half[k].data_va = va + (k ? at : 0);
		/* keys of their own: the whole's is one GX cannot have */
		t->half[k].key = t->half[k].data_va + 4;
	}
	if (t->tall)
		return;
	for (i = 0; i < TALL; ++i) {
		if (!g_tall[i]) {
			g_tall[i] = t;
			t->tall = 1;
			break;
		}
	}
}

void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch)
{
	uint32_t bpp, xf, va, use_pitch;
	int dxt;

	if (!t || face || level || !src || t->use != GFX_USE_SAMPLE ||
	    t->type != GFX_TEX_2D)
		return;
	xf = xbox_format(t->fmt, &bpp, &dxt);
	if (!xf || (dxt && ((t->w & (t->w - 1)) || (t->h & (t->h - 1)))) ||
	    t->w > 4096 || t->h > 4096) {
		if (!g_unsupported_tex++)
			rt_log("[gx] a texture of format %08x, %ux%u: not drawn (others like it counted)\n",
			       t->fmt, t->w, t->h);
		return;
	}
	va = va_of(src);
	use_pitch = pitch;
	if ((!dxt && (pitch & 63u)) || !in_guest(src)) {
		if (!own_copy(t, src, pitch, bpp, dxt, xf == 0x0C ? 8u : 16u))
			return;
		va = PVA(t->own);
		use_pitch = t->own_pitch;
	}
	if (t->im.data_va != va) {
		if (t->im.key && g_dev)
			wl_d3d8_forget(g_dev, t->im.key);
		map_drop(t);
		t->im.key = va;
		t->im.data_va = va;
		map_put(t);
	}
	image_words(&t->im, xf, dxt, t->w, t->h, use_pitch);
	t->linear = !dxt;
	if (dxt && t->h > 1024 && t->h <= 2048 && t->w <= 1024)
		tall_split(t, xf, va);
	else if (t->tall)
		tall_drop(t);
	t->written_at = ++g_clock;
}

void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch)
{
	uint32_t bpp, r, cols;
	int dxt;

	if (!t || face || level || !src || t->use != GFX_USE_SAMPLE)
		return;
	if (!xbox_format(t->fmt, &bpp, &dxt))
		return;
	if (t->own && !dxt) {
		cols = x + w <= t->w ? w : t->w - x;
		for (r = 0; r < h && y + r < t->h; ++r)
			memcpy(t->own + (y + r) * t->own_pitch + x * bpp,
			       (const uint8_t *)src + r * pitch, cols * bpp);
		t->written_at = ++g_clock;
	} else if (t->im.data_va) {
		/* the guest's copy has the new texels already: src is in it */
		t->written_at = ++g_clock;
	} else if (!x && !y && w >= t->w && h >= t->h) {
		gfx_tex_upload(t, face, level, src, pitch);
	}
}

static void zero_rows(GfxTex *t, void *dst, uint32_t pitch)
{
	uint32_t y, n = t->w * 4 < pitch ? t->w * 4 : pitch;

	for (y = 0; y < t->h; ++y)
		memset((uint8_t *)dst + y * pitch, 0, n);
}

/* A target's picture in D3D's layout. */
void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	uint8_t *rgba;
	uint32_t x, y;

	if (!t || face || level || !dst || !g_dev)
		return;
	zero_rows(t, dst, pitch);
	if (t->use != GFX_USE_RT)
		return;
	if (t == g_bb) {
		rgba = malloc((size_t)t->w * t->h * 4);
		if (rgba &&
		    wl_d3d8_read_frame(g_dev, rgba, t->w, t->h) == WL_OK)
			for (y = 0; y < t->h; ++y)
				for (x = 0; x < t->w; ++x) {
					const uint8_t *s =
						rgba +
						((size_t)y * t->w + x) * 4;
					uint8_t *o = (uint8_t *)dst +
						     y * pitch + x * 4;

					o[0] = s[2];
					o[1] = s[1];
					o[2] = s[0];
					o[3] = s[3];
				}
		free(rgba);
		return;
	}
	/* rows the target's address does not stand for */
	if (pitch != ((t->w * 4 + 63) & ~63u))
		return;
	/* the device writes the picture at the target's address: dst here */
	t->read_dst = dst;
	wl_d3d8_read_back(g_dev, t->im.data_va, t->bytes);
	t->read_dst = NULL;
}

/* The sky probe: not read here, so the sun's flare stays hidden. */
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	if (!t || face || level || !dst)
		return;
	zero_rows(t, dst, pitch);
}

void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	static int said;

	(void)src;
	(void)sface;
	(void)slevel;
	(void)sx;
	(void)sy;
	(void)dst;
	(void)dface;
	(void)dlevel;
	(void)dx;
	(void)dy;
	if (!said++)
		rt_log("[gx] a copy between targets (%ux%u): not done on the Wii yet\n",
		       w, h);
}

/* --- targets --- */
void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth)
{
	(void)face;
	(void)level;
	if (color != g_target || depth != g_depth) {
		g_target = color;
		g_depth = depth;
		g_target_set = 0;
	}
}

static int use_target(void)
{
	if (!g_dev || !g_target || g_target->use != GFX_USE_RT)
		return 0;
	if (!g_target_set) {
		wl_d3d8_set_render_target(
			g_dev, g_target == g_bb ? NULL : &g_target->im,
			g_depth ? &g_depth->im : NULL);
		g_target_set = 1;
		/* the viewport is now the whole target: set the draw's again */
		g_view_stale = 1;
	}
	return 1;
}

/* --- states --- */
static inline uint8_t sat8(float v)
{
	if (v <= 0)
		return 0;
	if (v >= 1)
		return 255;
	return (uint8_t)(v * 255.0f + 0.5f);
}

static uint32_t argb(const float c[4])
{
	return (uint32_t)sat8(c[3]) << 24 | (uint32_t)sat8(c[0]) << 16 |
	       (uint32_t)sat8(c[1]) << 8 | sat8(c[2]);
}

static uint32_t fbits(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

static uint32_t xb_cmp(uint8_t f)
{
	return 0x200u + (uint32_t)((f >= 1 && f <= 8 ? f : 8) - 1);
}

static uint32_t xb_blend(uint8_t b)
{
	if (b <= 1)
		return 0u;
	if (b == 2)
		return 1u;
	return b <= 11 ? 0x300u + (uint32_t)(b - 3) : 1u;
}

static uint32_t xb_blendop(uint8_t op)
{
	switch (op) {
	case 2:
		return 0x800au;
	case 3:
		return 0x800bu;
	case 4:
		return 0x8007u;
	case 5:
		return 0x8008u;
	default:
		return 0x8006u;
	}
}

static uint32_t xb_prim(uint32_t p)
{
	static const uint8_t m[7] = { 0, 1, 2, 4, 5, 6, 7 };

	return p < 7 ? m[p] : 0;
}

static void rs(WlD3d8Rs r, uint32_t v)
{
	wl_d3d8_set_render_state(g_dev, r, v);
}

static void tss(uint32_t stage, WlD3d8Tss s, uint32_t v)
{
	wl_d3d8_set_texture_stage_state(g_dev, stage, s, v);
}

static uint32_t vertex_count(uint32_t prim, uint32_t count)
{
	switch (prim) {
	case GFX_POINTLIST:
		return count;
	case GFX_LINELIST:
		return count * 2;
	case GFX_LINESTRIP:
		return count + 1;
	case GFX_TRIANGLELIST:
		return count * 3;
	case GFX_TRIANGLESTRIP:
	case GFX_TRIANGLEFAN:
		return count + 2;
	default:
		return 0;
	}
}

/* One element of an FVF, at the next offset of the position's stream. */
static int fvf_take(const GfxDraw *d, int r, uint32_t bytes, uint32_t *at)
{
	const GfxElem *e = &d->vs.el[r];
	int st = d->vs.el[GFX_R_POSITION].stream;

	if (e->stream != st || (uint32_t)d->u.offset[r] != *at)
		return 0;
	*at += bytes;
	return 1;
}

/*
 * The FVF the packet's elements make, when they are one stream's in an FVF's
 * order; 0 when they are not. *size: a vertex's bytes.
 */
static uint32_t fvf_of(const GfxDraw *d, uint32_t *size)
{
	/* D3DFVF_TEXCOORDSIZE1, 2, 3, 4 */
	static const uint8_t code[4] = { 3, 0, 1, 2 };
	const GfxElem *el = d->vs.el;
	uint32_t fvf = 0, at = 0, n, k;

	if (!el[GFX_R_POSITION].used || el[GFX_R_BLENDWEIGHT].used ||
	    el[GFX_R_BLENDINDICES].used || el[GFX_R_POSITION2].used)
		return 0;
	if (el[GFX_R_POSITION].type == GFX_FLOAT4 && d->vs.rhw) {
		fvf |= 0x004;
		if (!fvf_take(d, GFX_R_POSITION, 16, &at))
			return 0;
	} else if (el[GFX_R_POSITION].type == GFX_FLOAT3 && !d->vs.rhw) {
		fvf |= 0x002;
		if (!fvf_take(d, GFX_R_POSITION, 12, &at))
			return 0;
	} else {
		return 0;
	}
	if (el[GFX_R_NORMAL].used) {
		if (el[GFX_R_NORMAL].type != GFX_FLOAT3 ||
		    !fvf_take(d, GFX_R_NORMAL, 12, &at))
			return 0;
		fvf |= 0x010;
	}
	if (el[GFX_R_PSIZE].used) {
		if (!fvf_take(d, GFX_R_PSIZE, 4, &at))
			return 0;
		fvf |= 0x020;
	}
	if (el[GFX_R_DIFFUSE].used) {
		if (el[GFX_R_DIFFUSE].type != GFX_D3DCOLOR ||
		    !fvf_take(d, GFX_R_DIFFUSE, 4, &at))
			return 0;
		fvf |= 0x040;
	}
	if (el[GFX_R_SPECULAR].used) {
		if (el[GFX_R_SPECULAR].type != GFX_D3DCOLOR ||
		    !fvf_take(d, GFX_R_SPECULAR, 4, &at))
			return 0;
		fvf |= 0x080;
	}
	for (n = 0; n < 4 && el[GFX_R_TEXCOORD0 + n].used; ++n) {
		int r = GFX_R_TEXCOORD0 + (int)n;

		if (el[r].type > GFX_FLOAT4 ||
		    !fvf_take(d, r, 4u * (el[r].type + 1u), &at))
			return 0;
		fvf |= (uint32_t)code[el[r].type] << (16 + 2 * n);
	}
	for (k = n; k < 8; ++k)
		if (el[GFX_R_TEXCOORD0 + k].used)
			return 0;
	*size = at;
	return fvf | n << 8;
}

/* The guest's vertices are little-endian. */
static inline float le_f32(const uint8_t *p)
{
	uint32_t v = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
		     (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
	float f;

	memcpy(&f, &v, 4);
	return f;
}

static inline void put_le_f32(uint8_t *p, float f)
{
	uint32_t v;

	memcpy(&v, &f, 4);
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t index_at(const uint8_t *idx, uint32_t size, uint32_t i)
{
	if (size == 4)
		return (uint32_t)idx[4 * i] | (uint32_t)idx[4 * i + 1] << 8 |
		       (uint32_t)idx[4 * i + 2] << 16 |
		       (uint32_t)idx[4 * i + 3] << 24;
	return (uint32_t)idx[2 * i] | (uint32_t)idx[2 * i + 1] << 8;
}

/* What the device was last given: a draw like the one before sets nothing. */
static struct {
	int valid;
	GfxFsKey fs;
	GfxTex *tex[4];
	uint32_t tex_at[4];
	GfxSampler samp[4];
	uint8_t tci[4], ttf[4];
	GfxPipeKey pipe;
	GfxDepthKey depth;
	uint8_t cull, flat, lighting, normalize, localviewer, specular;
	uint8_t src[4], light_type[GFX_NLIGHTS], fogmode, range_fog;
	int32_t zbias;
	float alpha_ref, tfactor[4], fog[3], fogcolor[4], ambient[4];
	float mat[4][4], power;
	GfxLight light[GFX_NLIGHTS];
	float wv[16], proj[16], texm[4][16];
	uint32_t vp[6];
	int32_t scissor[4];
	uint32_t fvf;
	WlD3d8VertexShader *decl;
	uint32_t lights_on;
} g_last;

static const float IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				    0, 0, 1, 0, 0, 0, 0, 1 };

static void set_stage_ops(const GfxDraw *d, int i, const uint8_t *ttf)
{
	const GfxStage *s = &d->fs.st[i];
	uint32_t u = (uint32_t)i;

	tss(u, WL_D3D8_TSS_COLOROP, s->cop);
	tss(u, WL_D3D8_TSS_COLORARG1, s->ca1);
	tss(u, WL_D3D8_TSS_COLORARG2, s->ca2);
	tss(u, WL_D3D8_TSS_ALPHAOP, s->aop);
	tss(u, WL_D3D8_TSS_ALPHAARG1, s->aa1);
	tss(u, WL_D3D8_TSS_ALPHAARG2, s->aa2);
	tss(u, WL_D3D8_TSS_COLORARG0, s->ca0);
	tss(u, WL_D3D8_TSS_ALPHAARG0, s->aa0);
	tss(u, WL_D3D8_TSS_RESULTARG, s->result ? s->result : 1);
	tss(u, WL_D3D8_TSS_TEXCOORDINDEX,
	    (uint32_t)(d->vs.tci[i] & 15) | (uint32_t)(d->vs.tci[i] >> 4)
						    << 16);
	tss(u, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS,
	    (uint32_t)(ttf[i] & 0x7F) | ((ttf[i] & 0x80) ? 256u : 0u));
}

static void set_sampler(const GfxDraw *d, int i)
{
	const GfxSampler *sm = &d->samp[i];
	uint32_t u = (uint32_t)i;

	if (g_last.valid && !memcmp(&g_last.samp[i], sm, sizeof(*sm)))
		return;
	tss(u, WL_D3D8_TSS_ADDRESSU, sm->addr_u ? sm->addr_u : 1);
	tss(u, WL_D3D8_TSS_ADDRESSV, sm->addr_v ? sm->addr_v : 1);
	tss(u, WL_D3D8_TSS_MAGFILTER, sm->mag > 2 ? 2 : sm->mag ? sm->mag : 1);
	tss(u, WL_D3D8_TSS_MINFILTER, sm->min > 2 ? 2 : sm->min ? sm->min : 1);
	/* one level kept */
	tss(u, WL_D3D8_TSS_MIPFILTER, 0);
	g_last.samp[i] = *sm;
}

static void set_stages(const GfxDraw *d)
{
	const GfxFsKey *k = &d->fs;
	int n = k->nstages > 4 ? 4 : k->nstages;
	uint8_t ttf[4] = { 0, 0, 0, 0 };
	GfxTex *lin[4] = { NULL, NULL, NULL, NULL };
	int i, r, same;

	/*
	 * A linear texture's coordinates are its texels on the Xbox, and every
	 * texture that is not DXT, and every target, is given as linear. So
	 * the game's 0..1 are scaled by the texture's size in a texture
	 * transform, after the game's own when it has one.
	 */
	for (i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		ttf[i] = d->vs.ttf[i];
		if (t && t->im.data_va && t->linear && t->type == GFX_TEX_2D &&
		    t->use != GFX_USE_DEPTH) {
			lin[i] = t;
			if (!(ttf[i] & 0x7F))
				ttf[i] = (uint8_t)((ttf[i] & 0x80) | 2);
		}
	}
	same = g_last.valid && !memcmp(&g_last.fs, k, sizeof(*k)) &&
	       !memcmp(g_last.tci, d->vs.tci, 4) && !memcmp(g_last.ttf, ttf, 4);
	for (i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;
		const WlD3d8Image *img = NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		if (t)
			img = t->tall && g_half[i] >= 0 ? &t->half[g_half[i]] :
							  &t->im;
		if (!g_last.valid || g_last.tex[i] != t ||
		    (t && g_last.tex_at[i] != img->key)) {
			wl_d3d8_set_texture(g_dev, (uint32_t)i, img);
			g_last.tex[i] = t;
			g_last.tex_at[i] = img ? img->key : 0;
		}
		set_sampler(d, i);
		if (!same)
			set_stage_ops(d, i, ttf);
	}
	if (!same) {
		if (n < 4) {
			tss((uint32_t)n, WL_D3D8_TSS_COLOROP, 1);
			tss((uint32_t)n, WL_D3D8_TSS_ALPHAOP, 1);
		}
		rs(WL_D3D8_RS_ALPHATESTENABLE,
		   k->alpha_func && k->alpha_func != 8);
		rs(WL_D3D8_RS_ALPHAFUNC, xb_cmp(k->alpha_func));
		rs(WL_D3D8_RS_SPECULARENABLE, k->specular_add);
		g_last.fs = *k;
		memcpy(g_last.tci, d->vs.tci, 4);
		memcpy(g_last.ttf, ttf, 4);
	}
	for (i = 0; i < n; ++i) {
		float m[16];

		if (!(ttf[i] & 0x7F))
			continue;
		memcpy(m, (d->vs.ttf[i] & 0x7F) ? d->u.texm[i] : IDENTITY,
		       sizeof(m));
		/* row vectors: the scale after it scales its columns */
		if (lin[i])
			for (r = 0; r < 4; ++r) {
				m[r * 4] *= (float)lin[i]->w;
				m[r * 4 + 1] *= (float)lin[i]->h;
			}
		if (!g_last.valid || memcmp(g_last.texm[i], m, sizeof(m))) {
			wl_d3d8_set_transform(g_dev, 2u + (uint32_t)i, m);
			memcpy(g_last.texm[i], m, sizeof(m));
		}
	}
}

static void set_fog(const GfxDraw *d)
{
	/* the table's mode, or the vertex's as the table's: the Xbox has one */
	uint8_t mode = d->vs.rhw		  ? 0 :
		       d->fs.fog && d->fs.fog < 4 ? d->fs.fog :
						    d->vs.fog_vertex;
	float fog[3] = { d->u.params[2], d->u.params[3], d->u.params2[0] };

	if (g_last.valid && g_last.fogmode == mode &&
	    g_last.range_fog == d->vs.range_fog &&
	    !memcmp(g_last.fog, fog, sizeof(fog)) &&
	    !memcmp(g_last.fogcolor, d->u.fogcolor, sizeof(g_last.fogcolor)))
		return;
	rs(WL_D3D8_RS_FOGENABLE, mode != 0);
	rs(WL_D3D8_RS_FOGTABLEMODE, mode);
	rs(WL_D3D8_RS_RANGEFOGENABLE, d->vs.range_fog != 0);
	rs(WL_D3D8_RS_FOGSTART, fbits(fog[0]));
	rs(WL_D3D8_RS_FOGEND, fbits(fog[1]));
	rs(WL_D3D8_RS_FOGDENSITY, fbits(fog[2]));
	rs(WL_D3D8_RS_FOGCOLOR, argb(d->u.fogcolor));
	g_last.fogmode = mode;
	g_last.range_fog = d->vs.range_fog;
	memcpy(g_last.fog, fog, sizeof(fog));
	memcpy(g_last.fogcolor, d->u.fogcolor, sizeof(g_last.fogcolor));
}

static void set_raster(const GfxDraw *d)
{
	if (!g_last.valid || memcmp(&g_last.pipe, &d->pipe, sizeof(d->pipe))) {
		uint8_t m = d->pipe.write_mask;

		rs(WL_D3D8_RS_ALPHABLENDENABLE, d->pipe.blend != 0);
		rs(WL_D3D8_RS_SRCBLEND, xb_blend(d->pipe.src));
		rs(WL_D3D8_RS_DESTBLEND, xb_blend(d->pipe.dst));
		rs(WL_D3D8_RS_BLENDOP, xb_blendop(d->pipe.op));
		rs(WL_D3D8_RS_COLORWRITEENABLE,
		   ((m & 1) ? 1u << 16 : 0) | ((m & 2) ? 1u << 8 : 0) |
			   ((m & 4) ? 1u : 0) | ((m & 8) ? 1u << 24 : 0));
		g_last.pipe = d->pipe;
	}
	if (!g_last.valid ||
	    memcmp(&g_last.depth, &d->depth, sizeof(d->depth))) {
		rs(WL_D3D8_RS_ZENABLE, d->depth.zenable ? 1 : 0);
		rs(WL_D3D8_RS_ZFUNC, xb_cmp(d->depth.zfunc));
		rs(WL_D3D8_RS_ZWRITEENABLE, d->depth.zwrite != 0);
		g_last.depth = d->depth;
	}
	if (!g_last.valid || g_last.cull != d->cull) {
		rs(WL_D3D8_RS_CULLMODE, d->cull == 2 ? 0x900u :
					d->cull == 3 ? 0x901u :
						       0u);
		g_last.cull = d->cull;
	}
	if (!g_last.valid || g_last.flat != d->vs.flat) {
		rs(WL_D3D8_RS_SHADEMODE, d->vs.flat ? 0x1d00u : 0x1d01u);
		g_last.flat = d->vs.flat;
	}
	if (!g_last.valid || g_last.zbias != d->zbias) {
		rs(WL_D3D8_RS_ZBIAS, (uint32_t)d->zbias);
		g_last.zbias = d->zbias;
	}
	if (!g_last.valid || g_last.alpha_ref != d->u.params[1]) {
		float r = d->u.params[1];

		rs(WL_D3D8_RS_ALPHAREF, (uint32_t)(r < 0   ? 0 :
						   r > 255 ? 255 :
							     r));
		g_last.alpha_ref = d->u.params[1];
	}
	if (!g_last.valid ||
	    memcmp(g_last.tfactor, d->u.tfactor, sizeof(g_last.tfactor))) {
		rs(WL_D3D8_RS_TEXTUREFACTOR, argb(d->u.tfactor));
		memcpy(g_last.tfactor, d->u.tfactor, sizeof(g_last.tfactor));
	}
	set_fog(d);
}

static void set_material(const GfxU *u)
{
	WlD3d8Material m;

	if (g_last.valid && !memcmp(g_last.mat[0], u->mat_d, 16) &&
	    !memcmp(g_last.mat[1], u->mat_a, 16) &&
	    !memcmp(g_last.mat[2], u->mat_s, 16) &&
	    !memcmp(g_last.mat[3], u->mat_e, 16) &&
	    g_last.power == u->params[0])
		return;
	memcpy(m.diffuse, u->mat_d, 16);
	memcpy(m.ambient, u->mat_a, 16);
	memcpy(m.specular, u->mat_s, 16);
	memcpy(m.emissive, u->mat_e, 16);
	m.power = u->params[0];
	wl_d3d8_set_material(g_dev, &m);
	memcpy(g_last.mat[0], u->mat_d, 16);
	memcpy(g_last.mat[1], u->mat_a, 16);
	memcpy(g_last.mat[2], u->mat_s, 16);
	memcpy(g_last.mat[3], u->mat_e, 16);
	g_last.power = u->params[0];
}

static float clampf1(float v)
{
	return v > 1 ? 1 : v < -1 ? -1 : v;
}

static void set_light(const GfxDraw *d, uint32_t i)
{
	const GfxLight *g = &d->u.light[i];
	WlD3d8Light l;
	int c;

	if (g_last.valid && (g_last.lights_on >> i & 1) &&
	    g_last.light_type[i] == d->vs.light_type[i] &&
	    !memcmp(&g_last.light[i], g, sizeof(*g)))
		return;
	memset(&l, 0, sizeof(l));
	l.type = d->vs.light_type[i];
	memcpy(l.diffuse, g->diffuse, 16);
	memcpy(l.specular, g->specular, 16);
	memcpy(l.ambient, g->ambient, 16);
	/* the packet's direction points toward the light */
	for (c = 0; c < 3; ++c) {
		l.position[c] = g->pos[c];
		l.direction[c] = -g->dir[c];
	}
	l.range = g->pos[3];
	l.falloff = g->dir[3];
	l.attenuation0 = g->att[0];
	l.attenuation1 = g->att[1];
	l.attenuation2 = g->att[2];
	l.theta = 2.0f * acosf(clampf1(g->spot[0]));
	l.phi = 2.0f * acosf(clampf1(g->spot[1]));
	wl_d3d8_set_light(g_dev, i, &l);
	wl_d3d8_light_enable(g_dev, i, 1);
	g_last.light[i] = *g;
	g_last.light_type[i] = d->vs.light_type[i];
	g_last.lights_on |= 1u << i;
}

static void set_lighting(const GfxDraw *d)
{
	const GfxVsKey *k = &d->vs;
	uint8_t on = k->lighting && !k->rhw;
	uint8_t src[4] = { k->src_diffuse, k->src_specular, k->src_ambient,
			   k->src_emissive };
	uint32_t i, n;

	if (!g_last.valid || g_last.lighting != on ||
	    g_last.normalize != k->normalize ||
	    g_last.localviewer != k->localviewer ||
	    g_last.specular != k->specular || memcmp(g_last.src, src, 4)) {
		rs(WL_D3D8_RS_LIGHTING, on);
		rs(WL_D3D8_RS_NORMALIZENORMALS, k->normalize != 0);
		rs(WL_D3D8_RS_LOCALVIEWER, k->localviewer != 0);
		rs(WL_D3D8_RS_COLORVERTEX, 1);
		rs(WL_D3D8_RS_DIFFUSEMATERIALSOURCE, src[0]);
		rs(WL_D3D8_RS_SPECULARMATERIALSOURCE, src[1]);
		rs(WL_D3D8_RS_AMBIENTMATERIALSOURCE, src[2]);
		rs(WL_D3D8_RS_EMISSIVEMATERIALSOURCE, src[3]);
		g_last.lighting = on;
		g_last.normalize = k->normalize;
		g_last.localviewer = k->localviewer;
		g_last.specular = k->specular;
		memcpy(g_last.src, src, 4);
	}
	if (!on)
		return;
	if (!g_last.valid ||
	    memcmp(g_last.ambient, d->u.ambient, sizeof(g_last.ambient))) {
		rs(WL_D3D8_RS_AMBIENT, argb(d->u.ambient));
		memcpy(g_last.ambient, d->u.ambient, sizeof(g_last.ambient));
	}
	set_material(&d->u);
	n = k->nlights > GFX_NLIGHTS ? GFX_NLIGHTS : k->nlights;
	for (i = 0; i < n; ++i)
		set_light(d, i);
	for (i = n; i < GFX_NLIGHTS; ++i) {
		if (g_last.lights_on >> i & 1) {
			wl_d3d8_light_enable(g_dev, i, 0);
			g_last.lights_on &= ~(1u << i);
		}
	}
}

static void set_view(const GfxDraw *d)
{
	if (!g_last.valid || g_view_stale ||
	    memcmp(g_last.vp, d->vp, sizeof(g_last.vp))) {
		WlD3d8Viewport v = { d->vp[0], d->vp[1], d->vp[2],
				     d->vp[3], 0,	 1 };

		memcpy(&v.min_z, &d->vp[4], 4);
		memcpy(&v.max_z, &d->vp[5], 4);
		wl_d3d8_set_viewport(g_dev, &v);
		memcpy(g_last.vp, d->vp, sizeof(g_last.vp));
	}
	if (!g_last.valid || g_view_stale ||
	    memcmp(g_last.scissor, d->scissor, sizeof(g_last.scissor))) {
		if (d->scissor[2] > 0) {
			int32_t r[1][4] = { { d->scissor[0], d->scissor[1],
					      d->scissor[0] + d->scissor[2],
					      d->scissor[1] + d->scissor[3] } };

			wl_d3d8_set_scissors(g_dev, 1, 0,
					     (const int32_t (*)[4])r);
		} else {
			wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
		}
		memcpy(g_last.scissor, d->scissor, sizeof(g_last.scissor));
	}
	g_view_stale = 0;
}

static void set_transforms(const GfxDraw *d)
{
	if (g_last.valid && !memcmp(g_last.wv, d->u.wv, sizeof(g_last.wv)) &&
	    !memcmp(g_last.proj, d->proj, sizeof(g_last.proj)))
		return;
	/* D3DTS_WORLD, VIEW and PROJECTION as the Xbox numbers them */
	wl_d3d8_set_transform(g_dev, 6, d->u.wv);
	wl_d3d8_set_transform(g_dev, 0, IDENTITY);
	wl_d3d8_set_transform(g_dev, 1, d->proj);
	memcpy(g_last.wv, d->u.wv, sizeof(g_last.wv));
	memcpy(g_last.proj, d->proj, sizeof(g_last.proj));
}

/* --- clears --- */
void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	int32_t vx0 = (int32_t)vp[0], vy0 = (int32_t)vp[1];
	int32_t vx1 = (int32_t)(vp[0] + vp[2]), vy1 = (int32_t)(vp[1] + vp[3]);
	int32_t r[16][4];
	uint32_t f, i, n = 0, nr = nrects ? nrects : 1;

	if (!g_up || !use_target())
		return;
	if (!g_depth)
		flags &= 1;
	f = ((flags & 1) ? 0xF0u : 0) | ((flags & 2) ? 1u : 0) |
	    ((flags & 4) ? 2u : 0);
	if (!f)
		return;
	for (i = 0; i < nr && n < 16; ++i) {
		int32_t x0 = vx0, y0 = vy0, x1 = vx1, y1 = vy1;

		if (nrects) {
			const int32_t *q = &rects[4 * i];

			x0 = q[0] > x0 ? q[0] : x0;
			y0 = q[1] > y0 ? q[1] : y0;
			x1 = q[2] < x1 ? q[2] : x1;
			y1 = q[3] < y1 ? q[3] : y1;
		}
		if (x1 <= x0 || y1 <= y0)
			continue;
		r[n][0] = x0;
		r[n][1] = y0;
		r[n][2] = x1;
		r[n][3] = y1;
		++n;
	}
	if (n)
		wl_d3d8_clear(g_dev, n, (const int32_t (*)[4])r, f, color, z,
			      stencil);
}

/* --- draws --- */
/*
 * Copies of a frame's pre-transformed vertices, each draw's its own until the
 * frame is presented: the device may read a draw's vertices again by their
 * address, so one buffer reused for every draw drew every quad as the last.
 */
#define SCRATCH_CHUNK (256u * 1024u)
#define SCRATCH_CHUNKS 16
static uint8_t *g_scratch[SCRATCH_CHUNKS];
static uint32_t g_scratch_chunk, g_scratch_at;

static uint8_t *scratch(uint32_t bytes)
{
	uint8_t *p;

	bytes = (bytes + 31) & ~31u;
	if (bytes > SCRATCH_CHUNK)
		return NULL;
	if (g_scratch_at + bytes > SCRATCH_CHUNK) {
		if (g_scratch_chunk + 1 >= SCRATCH_CHUNKS)
			return NULL;
		++g_scratch_chunk;
		g_scratch_at = 0;
	}
	if (!g_scratch[g_scratch_chunk]) {
		g_scratch[g_scratch_chunk] = memalign(32, SCRATCH_CHUNK);
		if (!g_scratch[g_scratch_chunk])
			return NULL;
	}
	p = g_scratch[g_scratch_chunk] + g_scratch_at;
	g_scratch_at += bytes;
	return p;
}

/*
 * A layout that is no FVF's (the characters: positions in one stream, the
 * rest in another) becomes a fixed-function vertex shader with a declaration:
 * the Xbox's D3DVSD tokens (a stream, then its registers by offset, gaps
 * skipped), made once a layout and kept. NULL: a register or type the device
 * has none for.
 */
#define DECLS 32
#define DECL_WORDS 40
static struct {
	uint32_t tokens[DECL_WORDS], n;
	WlD3d8VertexShader *vs;
} g_decl[DECLS];
static uint32_t g_ndecl;

static int decl_reg(int r)
{
	switch (r) {
	case GFX_R_POSITION:
		return 0;
	case GFX_R_BLENDWEIGHT:
		return 1;
	case GFX_R_NORMAL:
		return 2;
	case GFX_R_DIFFUSE:
		return 3;
	case GFX_R_SPECULAR:
		return 4;
	default:
		if (r >= GFX_R_TEXCOORD0 && r < GFX_R_TEXCOORD0 + 4)
			return 9 + (r - GFX_R_TEXCOORD0);
		return -1;
	}
}

static uint32_t elem_bytes(uint32_t t)
{
	if (t == GFX_FLOAT2 || t == GFX_SHORT4)
		return 8u;
	if (t == GFX_FLOAT3)
		return 12u;
	return t == GFX_FLOAT4 ? 16u : 4u;
}

/* The stream's register at the least offset of at or more; -1 none. */
static int next_reg(const GfxDraw *d, int st, uint32_t at)
{
	int r, best = -1;

	for (r = 0; r < GFX_NREGS; ++r)
		if (d->vs.el[r].used && d->vs.el[r].stream == st &&
		    (uint32_t)d->u.offset[r] >= at &&
		    (best < 0 || d->u.offset[r] < d->u.offset[best]))
			best = r;
	return best;
}

/* The declaration's tokens; 0 when the device has none for the layout. */
static uint32_t decl_tokens(const GfxDraw *d, uint32_t *tok)
{
	/* FLOAT1-4, D3DCOLOR, -, SHORT2, SHORT4 */
	static const uint8_t type_of[8] = { 0x12, 0x22, 0x32, 0x42,
					    0x40, 0,	0x25, 0x45 };
	uint32_t n = 0, at, gap, type, k;
	int st, best, reg, any;

	for (st = 0; st < GFX_NSTREAMS; ++st) {
		any = 0;
		at = 0;
		while ((best = next_reg(d, st, at)) >= 0) {
			reg = decl_reg(best);
			type = d->vs.el[best].type < 8 ?
				       type_of[d->vs.el[best].type] :
				       0;
			if (reg < 0 || !type || n + 8 > DECL_WORDS - 2)
				return 0;
			if (!any) {
				tok[n++] = 0x20000000u | (uint32_t)st;
				any = 1;
			}
			/* bytes skipped, 15 at most a token */
			for (gap = (uint32_t)d->u.offset[best] - at; gap;
			     gap -= k) {
				k = gap > 15 ? 15 : gap;
				if (n > DECL_WORDS - 4)
					return 0;
				tok[n++] = 0x40000000u | 0x18000000u | k << 16;
			}
			tok[n++] = 0x40000000u | type << 16 | (uint32_t)reg;
			at = (uint32_t)d->u.offset[best] +
			     elem_bytes(d->vs.el[best].type);
		}
	}
	tok[n++] = 0xFFFFFFFFu;
	return n;
}

static WlD3d8VertexShader *decl_of(const GfxDraw *d)
{
	uint32_t tok[DECL_WORDS], n, i;
	WlD3d8VertexShader *vs = NULL;

	n = decl_tokens(d, tok);
	if (!n)
		return NULL;
	for (i = 0; i < g_ndecl; ++i)
		if (g_decl[i].n == n && !memcmp(g_decl[i].tokens, tok, n * 4))
			return g_decl[i].vs;
	if (g_ndecl == DECLS)
		return NULL;
	if (wl_d3d8_create_vertex_shader(g_dev, tok, n, NULL, 0, &vs) !=
		    WL_OK ||
	    !vs)
		return NULL;
	memcpy(g_decl[g_ndecl].tokens, tok, n * 4);
	g_decl[g_ndecl].n = n;
	g_decl[g_ndecl].vs = vs;
	rt_log("[gx] vertex layout %u: a declaration of %u tokens\n", g_ndecl,
	       n);
	++g_ndecl;
	return vs;
}

static void log_odd_layout(const GfxDraw *d)
{
	char line[400];
	size_t n = 0;
	int r;

	if (g_odd_layout++ >= 6)
		return;
	line[0] = 0;
	for (r = 0; r < GFX_NREGS && n + 24 < sizeof(line); ++r)
		if (d->vs.el[r].used)
			n += (size_t)snprintf(line + n, sizeof(line) - n,
					      " r%d:s%u t%u @%d", r,
					      d->vs.el[r].stream,
					      d->vs.el[r].type,
					      (int)d->u.offset[r]);
	rt_log("[gx] a draw whose vertices are not one stream in an FVF's order (not drawn; others counted): rhw %u;%s\n",
	       d->vs.rhw, line);
}

/*
 * Each stage's tall texture's half for a pre-transformed draw whose v all lie
 * in one half; off[i] is then the coordinate's offset in a vertex, for the
 * copy to map v into that half's 0..1. -1: the whole.
 */
static void tall_halves(const GfxDraw *d, const uint8_t *base, uint32_t size,
			uint32_t stride, const uint8_t *idx, uint32_t n,
			int32_t off[4])
{
	int i;

	for (i = 0; i < 4; ++i) {
		GfxTex *t = i < d->fs.nstages && d->fs.st[i].tex == 1 ?
				    d->tex[i] :
				    NULL;
		int set = d->vs.tci[i] & 15;
		float lo = 1e30f, hi = -1e30f;
		uint32_t to, k;

		off[i] = -1;
		g_half[i] = -1;
		if (!t || !t->tall || !d->vs.rhw || (d->vs.tci[i] >> 4) ||
		    set > 3 || !d->vs.el[GFX_R_TEXCOORD0 + set].used)
			continue;
		to = (uint32_t)d->u.offset[GFX_R_TEXCOORD0 + set] + 4;
		for (k = 0; k < n; ++k) {
			uint32_t ix = idx ? index_at(idx, d->index_size, k) : k;
			int32_t vi = (int32_t)ix + d->u.vofs;
			float v;

			if (vi < 0 || ((uint32_t)vi + 1) * stride > size)
				continue;
			v = le_f32(base + (uint32_t)vi * stride + to);
			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
		}
		if (lo > hi)
			continue;
		if (hi <= 0.5f + 1e-4f)
			g_half[i] = 0;
		else if (lo >= 0.5f - 1e-4f)
			g_half[i] = 1;
		if (g_half[i] >= 0)
			off[i] = (int32_t)to;
	}
}

/*
 * Pre-transformed vertices, copied: from the game's viewport to the target's,
 * z into the depth buffer's scale, indices followed.
 */
static void draw_rhw(const GfxDraw *d, uint32_t prim, uint32_t n,
		     const uint8_t *base, uint32_t size, uint32_t stride,
		     const uint8_t *idx, const int32_t tall_off[4])
{
	float ux = d->u.vp[0], uy = d->u.vp[1], uw = d->u.vp[2],
	      uh = d->u.vp[3];
	float sx = uw > 0 ? (float)d->vp[2] / uw : 1;
	float sy = uh > 0 ? (float)d->vp[3] / uh : 1;
	uint32_t po = (uint32_t)d->u.offset[GFX_R_POSITION], i;
	uint8_t *s = scratch(n * stride);
	int k;

	if (!s)
		return;
	for (i = 0; i < n; ++i) {
		uint32_t ix = idx ? index_at(idx, d->index_size, i) : i;
		int32_t vi = (int32_t)ix + d->u.vofs;
		uint8_t *o = s + i * stride;
		const uint8_t *p;
		float z;

		if (vi < 0 || ((uint32_t)vi + 1) * stride > size) {
			memset(o, 0, stride);
			continue;
		}
		p = base + (uint32_t)vi * stride;
		memcpy(o, p, stride);
		put_le_f32(o + po,
			   (float)d->vp[0] + (le_f32(p + po) - ux) * sx);
		put_le_f32(o + po + 4,
			   (float)d->vp[1] + (le_f32(p + po + 4) - uy) * sy);
		/*
		 * A vertex at depth 1 is pulled just inside the far plane. The
		 * console's GX clips at the near and far planes whatever the
		 * depth test (Dolphin does not), and the game lays its UI over
		 * the world with such a quad.
		 */
		z = le_f32(p + po + 8);
		if (z >= 1.0f)
			z = 0.9999f;
		put_le_f32(o + po + 8, z * 16777215.0f);
		for (k = 0; k < 4; ++k)
			if (tall_off[k] >= 0)
				put_le_f32(o + tall_off[k],
					   le_f32(p + tall_off[k]) * 2.0f -
						   (float)g_half[k]);
	}
	wl_d3d8_draw_vertices_up(g_dev, prim, n, PVA(s), stride);
}

/* A stream's vertices where the game has them, and their bytes; NULL none. */
static const uint8_t *stream_base(const GfxDraw *d, int k, uint32_t *size)
{
	const GfxBuf *b = d->buf[k];

	if (b && b->data && d->buf_off[k] < b->size) {
		*size = b->size - d->buf_off[k];
		return b->data + d->buf_off[k];
	}
	*size = d->size[k];
	return d->data[k];
}

static void draw_world(const GfxDraw *d, uint32_t prim, uint32_t n,
		       const uint8_t *base, uint32_t stride, const uint8_t *idx,
		       WlD3d8VertexShader *decl)
{
	int st = d->vs.el[GFX_R_POSITION].stream, k;
	/* an index counts from the stream's first vertex less the offset */
	uint32_t vofs = idx ? (uint32_t)(d->u.vofs * (int32_t)stride) : 0u;

	set_transforms(d);
	if (decl) {
		for (k = 0; k < GFX_NSTREAMS; ++k) {
			uint32_t s = (uint32_t)d->u.stride[k], bytes;
			const uint8_t *b = stream_base(d, k, &bytes);
			uint32_t ofs = idx ? (uint32_t)d->u.vofs * s : 0u;

			if (b)
				wl_d3d8_set_stream_source(g_dev, (uint32_t)k,
							  va_of(b) + ofs, s);
		}
		wl_d3d8_set_base_vertex(g_dev, 0);
		if (idx)
			wl_d3d8_draw_indexed_vertices(g_dev, prim, n,
						      va_of(idx));
		else
			wl_d3d8_draw_vertices(g_dev, prim, 0, n);
	} else if (d->buf[st] && d->buf[st]->va) {
		/*
		 * A followed static buffer goes as a stream: the device keeps
		 * its converted vertices across draws only for streams.
		 */
		wl_d3d8_set_stream_source(g_dev, 0, va_of(base) + vofs, stride);
		wl_d3d8_set_base_vertex(g_dev, 0);
		if (idx)
			wl_d3d8_draw_indexed_vertices(g_dev, prim, n,
						      va_of(idx));
		else
			wl_d3d8_draw_vertices(g_dev, prim, 0, n);
	} else if (idx) {
		wl_d3d8_draw_indexed_vertices_up(g_dev, prim, n, va_of(idx),
						 va_of(base) + vofs, stride);
	} else {
		wl_d3d8_draw_vertices_up(g_dev, prim, n, va_of(base), stride);
	}
}

static void set_layout(uint32_t fvf, WlD3d8VertexShader *decl)
{
	if (decl) {
		if (!g_last.valid || g_last.decl != decl) {
			wl_d3d8_set_vertex_shader(g_dev, decl);
			g_last.decl = decl;
			g_last.fvf = 0;
		}
	} else if (!g_last.valid || g_last.fvf != fvf || g_last.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, fvf);
		g_last.fvf = fvf;
		g_last.decl = NULL;
	}
}

/*
 * A world-view of zeros puts every vertex on one point: the game hides models
 * so, and drawing them would fetch and light each vertex for nothing.
 */
static int hidden(const GfxDraw *d)
{
	int k;

	if (d->vs.rhw)
		return 0;
	for (k = 0; k < 16; ++k)
		if (d->u.wv[k] != 0.0f)
			return 0;
	return 1;
}

void gfx_draw(const GfxDraw *d)
{
	uint32_t n, prim, vsize = 0, fvf, size = 0, stride;
	const uint8_t *base, *idx;
	WlD3d8VertexShader *decl = NULL;
	int32_t tall_off[4];
	int st;

	if (!g_up || !d->count)
		return;
	n = vertex_count(d->prim, d->count);
	prim = xb_prim(d->prim);
	if (!n || n > 65535 || !prim)
		return;
	if (d->vs.prog || d->fs.prog) {
		gfx_prof_skip(GFX_SKIP_NO_SHADER);
		return;
	}
	if (!use_target()) {
		gfx_prof_skip(GFX_SKIP_NO_TARGET);
		return;
	}
	if (hidden(d)) {
		g_st.zero_draws++;
		return;
	}
	fvf = fvf_of(d, &vsize);
	st = d->vs.el[GFX_R_POSITION].stream;
	if (!fvf && !d->vs.rhw && d->vs.el[GFX_R_POSITION].used)
		decl = decl_of(d);
	if (!fvf && !decl) {
		log_odd_layout(d);
		gfx_prof_skip(GFX_SKIP_STREAM);
		return;
	}
	base = stream_base(d, st, &size);
	stride = (uint32_t)d->u.stride[st];
	if (!base || (!decl && stride < vsize)) {
		gfx_prof_skip(GFX_SKIP_NO_BUFFER);
		return;
	}
	idx = d->indices;
	if (!idx && d->ibuf && d->ibuf->data)
		idx = d->ibuf->data + d->ibuf_off;
	if (idx && d->index_size != 2 && !d->vs.rhw) {
		gfx_prof_skip(GFX_SKIP_NO_INDICES);
		return;
	}
	tall_halves(d, base, size, stride, idx, n, tall_off);
	set_view(d);
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	set_layout(fvf, decl);
	if (d->vs.rhw)
		draw_rhw(d, prim, n, base, size, stride, idx, tall_off);
	else
		draw_world(d, prim, n, base, stride, idx, decl);
	g_last.valid = 1;
	g_st.draws++;
	g_st.verts += n;
}

/* --- present --- */
static void log_frame(void)
{
	uint64_t now = gfx_now_ns();
	WlD3d8Stats ds;
	double s, fr;

	if (!g_st.since) {
		g_st.since = now;
		return;
	}
	if (!g_log || now - g_st.since < 2000000000ull)
		return;
	wl_d3d8_stats(g_dev, &ds);
	s = (double)(now - g_st.since) * 1e-9;
	fr = (double)g_st.frames;
	rt_log("[gx] %.1f fps: %.0f draws, %.0f vertices a frame; not drawn: device %u, textures %u, layouts %u, no target %u, hidden %.0f a frame\n",
	       fr / s, g_st.draws / fr, g_st.verts / fr,
	       (unsigned int)ds.unsupported, g_unsupported_tex, g_odd_layout,
	       g_skips[GFX_SKIP_NO_TARGET], g_st.zero_draws / fr);
	memset(&g_st, 0, sizeof(g_st));
	g_st.since = now;
}

void gfx_present(GfxTex *backbuffer)
{
	if (!g_up)
		return;
	if (backbuffer && backbuffer != g_bb)
		g_bb = backbuffer;
	wl_d3d8_present(g_dev);
	g_scratch_chunk = 0;
	g_scratch_at = 0;
	++g_frames_total;
	/* after a present the next draw gives the device its target again */
	g_target_set = 0;
	g_st.frames++;
	log_frame();
}

/* --- what the Wii does not have: the scene renderer, its effects --- */
void gfx_scene_done(GfxTex *color, const GfxScene *s)
{
	(void)color;
	(void)s;
}

void gfx_fx_set(const char *key, float v)
{
	(void)key;
	(void)v;
}

float gfx_fx_get(const char *key)
{
	(void)key;
	return 0.0f;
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

float gfx_sun_prime(float *center)
{
	(void)center;
	return 0.0f;
}

int gfx_rt_supported(void)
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
	(void)l;
	(void)n;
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
	(void)out;
	(void)max;
	return 0;
}

void gfx_trace_dump(const char *path)
{
	(void)path;
}

/* The TV shows the whole picture: no safe area, wallpaper or touch controls. */
void gfx_set_present_rect(int x, int y, int w, int h)
{
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}

void gfx_set_wallpaper(const uint8_t *rgba, int w, int h)
{
	(void)rgba;
	(void)w;
	(void)h;
}

void gfx_set_touch_shapes(const GfxTouchShape *shapes, int n)
{
	(void)shapes;
	(void)n;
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
#define GFX_QUEUE_IMPL /* the back end's own gfx_* names */
#include "gfx_queue.h"
void gfx_prof_rt(int kind, uint64_t ns)
{
	(void)kind;
	(void)ns;
}

/* The render queue's read: nothing to wait for here. */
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
