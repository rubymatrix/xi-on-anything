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
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <malloc.h>

#include "d3d8.h"
#include "gx_nui.h"
#include "hitclock_probe.h"
#include "gfx.h"
#include "gfx_gx.h"
#include "gfx_native.h"
#include "heap_watch.h"
#include "guest.h"
#include "plat.h"
#include "runtime.h"
#include "app_wii.h"
#include "arenas_wii.h"
#include "wii_wide.h"
#if defined(__wii__)
#include "zone_time.h"
#endif
#include "wl/base/base.h"
#include "wl/platform/mem.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_record.h"
#include "wl/platform/tev.h"
#include "wl/platform/gx_target.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/target.h"
#include "xbox/d3d8/device/device.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* --- the frame profile (as gfx_null.c's) */
int gfx_profiling;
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
static uint32_t g_skips[GFX_NSKIPS];
void gfx_prof_skip(int reason)
{
	if (reason >= 0 && reason < GFX_NSKIPS)
		g_skips[reason]++;
}

/* --- objects */
struct GfxBuf {
	/*
	 * the game's own memory (d3d8.c: it stays readable until the next
	 * upload)
	 */
	const uint8_t *data;
	uint32_t size;
	/*
	 * its guest address while it is followed (g_bufs), and g_clock at its
	 * last upload
	 */
	uint32_t va, written_at;
};

struct GfxTex {
	int type, use;
	uint32_t fmt, w, h, levels;
	/* as the device takes it; im.data_va 0: nothing to draw with yet */
	WlD3d8Image im;
	/*
	 * a padded copy of this file's (a linear format whose pitch an Xbox
	 * surface cannot have)
	 */
	uint8_t *own;
	uint32_t own_pitch, own_bytes;
	uint32_t written_at; /* g_clock at its last upload */
	/*
	 * an Xbox linear format: the device takes its texture coordinates in
	 * texels
	 */
	uint8_t linear;
	/*
	 * FFXI_D3D_TEX_ONCE: 1 the device holds the only copy of its texels
	 * (mem_hold), 2 its guest bytes let go (gfx_tex_drop_guest)
	 */
	uint8_t held;
	/* a render target being read back: what its address is, for the read */
	void *read_dst;
	uint32_t bytes; /* a target's: what its address stands for */
	/*
	 * A DXT texture taller than GX's 1024: given to the device as its top
	 * and bottom halves, a draw's half chosen by its coordinates
	 * (tall_choose; pre-transformed draws only, whose vertices are copied:
	 * their v remapped there)
	 */
	uint8_t tall;
	/* a target's: where the game made it (d3d8.c, gfx_gx_target_site) */
	uint32_t site_ra, site_up;
	WlD3d8Image half[2];
};

static WlD3d8Device *g_dev;
static int g_up, g_log;
static unsigned int g_creator_prelit;
/* (the characters' own arrays: below) */
static const struct D3d8NativeBackend g_native_be;
/* the back buffer: the first target made, or what Present is given */
static GfxTex *g_bb;
static GfxTex *g_target;
static GfxTex *g_depth;
static int g_target_set; /* the device has g_target and g_depth */
static uint32_t g_clock = 1;
/* targets' addresses: no memory there */
static uint32_t g_fake_next = 0xE0000000u;
static uint32_t g_unsupported_tex, g_odd_layout;
static uint64_t g_frames_total;
static int g_view_stale;
static uint8_t *g_arena;
static uint32_t g_arena_bytes;
/* the game's back buffer's width: 850 when it draws for 16:9 (wii_wide.h) */
static uint32_t g_view_w = 640u;

/*
 * FFXI_GX_DRAWKINDS=1, the lever drawkinds: every draw gfx_draw is given
 * counted by the kind it draws, a frame, in the [gx] kinds line (log only, with
 * FFXI_GX_LOG). The character, shadow and zone kinds are the draw's own marks
 * (the game's mesh draw, the shadow's and the zone's native packets); the
 * others the guest stack's (d3d8.c drawkind_of_stack): the interface's quads by
 * their pre-transformed vertices, the names' by the name code's frames, the
 * effects', the sky's, the zone's own old path by theirs; the rest are other. A
 * shadow packet counts its records (what the device draws); everything else one
 * a draw.
 */
enum {
	GXK_ZONE,
	GXK_CHARS,
	GXK_SHADOW,
	GXK_UI,
	GXK_NAMES,
	GXK_EFFECTS,
	GXK_SKY,
	GXK_OTHER,
	GX_NKINDS
};
static const char *const GX_KIND_NAMES[GX_NKINDS] = { "zone",	"characters",
						      "shadow", "UI quads",
						      "names",	"effects",
						      "sky",	"other" };
static int g_drawkinds;

static struct {
	uint64_t since, frames, draws, verts;
	/*
	 * the vertices of lit draws, and of them those GX's lights cannot light
	 * (the device's processor does: a point or spot light, specular, or a
	 * material from the vertex's colour; xiwl light.c gx_lights)
	 */
	uint64_t lit_verts, cpu_lit_verts;
	/* ... by each reason (a draw may have several) */
	uint64_t why_many, why_spec, why_vcol, why_point;
	uint64_t zero_draws,
		zero_verts; /* draws skipped: a world-view of zeros */
	/* FFXI_GX_DRAWKINDS: the window's draws by kind (gx_kind_name) */
	uint64_t kind[GX_NKINDS];
} g_st;
/*
 * the device's draw counts at the first log window's start: the windows' "a
 * frame" lines (lit, arrays a frame, room) take their first differences from
 * it, not from 0 (the counts since the device was made, over the first window's
 * frames alone)
 */
static WlD3d8DrawStats g_dr0;
static bool g_dr0_had;
/*
 * the [gx] line's processor-lit count the device's; FFXI_GX_LITLOGOLD=1 (or
 * FFXI_GX_STEP litlogold) this file's guess, as before
 */
static int g_litlog_old = -1;

static void gx_switches_reread(void); /* (below, with GX_SWITCHES) */
/*
 * charsresend (FFXI_GX_CHARS_RESEND=1, the lever charsresend, FFXI_GX_STEP
 * <f>:charsresend=<0|1>): a character's draw sends its whole state, the
 * device's shadows of GX's lighting, material, channels, layout, TEV and raster
 * forgotten first (wl_d3d8_forget_draw_state) - stage B's groups the walk's
 * first and each after a material record (struct GfxNative.resend), stage A's
 * and the game's draws each one of a mesh (GfxDraw.chars): the PS2's group
 * packet, complete for its CALL. Off by default until the console's A/B.
 * g_crowd: those sent so (resends), and the draws with a character tag (chars)
 */
/*
 * 2: GX's texture cache (TMEM) and vertex cache emptied at each too: the
 * hardware's caches told apart from the shadows. g_resend_due: a resend owed,
 * kept across a draw that returned before its state (a world-view of zeros, a
 * group of d3d8_native_group's that drew nothing: GfxDraw.chars 2), sent by the
 * next character draw
 */
static int g_chars_resend = -1, g_resend_due;
static struct {
	uint64_t resends, chars;
} g_crowd;
static int chars_resend_on(void)
{
	if (g_chars_resend < 0) {
		const char *e = getenv("FFXI_GX_CHARS_RESEND");

		g_chars_resend =
			e && (e[0] == '1' || e[0] == '2') ? e[0] - '0' : 0;
	}
	return g_chars_resend;
}
/*
 * (the same section) texevict (FFXI_GX_TEXEVICT=1, the lever texevict,
 * FFXI_GX_STEP <f>:texevict=<0|1>): textures drawn in this frame or the last
 * not given back for a texture's copy, a copy without room made in an overflow
 * of FFXI_GX_TEXOVER_KB (512; the step texover) from the heap (xiwl's
 * wl_d3d8_set_texevict), never past MEM2's last FFXI_GX_TEXOVER_FLOOR_KB (2048;
 * the step texfloor: the heap's room asked before each piece,
 * wl_d3d8_set_texevict_room). Turned off, the overflow is given back at the
 * next present. Off by default until the console's A/B
 */
static int g_texevict, g_texover_kb = 512, g_texfloor_kb = 2048;
static uint32_t heap_room_now(void)
{
	struct XiHeapRoom hr;

	xi_heap_room(&hr);
	/*
	 * (MEM2 past the heap: what it can still take; its own free blocks not
	 * counted)
	 */
	return hr.unclaimed2;
}
static void texevict_apply(void)
{
	wl_d3d8_set_texevict(g_texevict != 0,
			     (uint32_t)(g_texover_kb < 0 ? 0 : g_texover_kb));
	wl_d3d8_set_texevict_room(
		heap_room_now,
		(uint32_t)(g_texfloor_kb < 0 ? 0 : g_texfloor_kb));
}

static int env_on(const char *k)
{
	const char *e = getenv(k);

	return e && e[0] && e[0] != '0';
}

/* FFXI_GX_SHOTOLD=1: a shot read back whole into a third copy, as before */
static int g_shot_old;

/*
 * a frame of FFXI_GX_SHOT, FFXI_GX_STEP, FFXI_GX_TRACE, FFXI_GX_CHRTRACE,
 * FFXI_GX_REC, FFXI_GX_DTRACE (and host/gxchars.c's FFXI_GX_CHARS_LOG) given as
 * v<visit>+<k>: the k-th frame after the first of the crowd's visit <visit>,
 * gx_crowd.h (FFXI_GX_CROWD=<chars>[,<gap>]; the character draws
 * GfxDraw.chars's, stage B's groups each one). Followed only when such a frame
 * is given or FFXI_GX_CROWD is set (nothing looked at otherwise); each visit's
 * start and end logged ("[gx] crowd visit"). Known from the visit's first
 * present on: k 1 or more for a frame's draws (TRACE, CHRTRACE, DTRACE,
 * CHARS_LOG) or a shot (its bands kept from the present before)
 */
#include "gx_crowd.h"
static struct GxCrowd g_cv;
static long gx_frame_parse(const char *s, char **end)
{
	return gx_crowd_parse(&g_cv, s, end);
}
static long gx_frame_abs(long key)
{
	return key >= -1 ? key : gx_crowd_abs(&g_cv, key);
}
/* (for host/gxchars.c's FFXI_GX_CHARS_LOG) */
long gfx_gx_frame_parse(const char *s);
long gfx_gx_frame_parse(const char *s)
{
	return gx_frame_parse(s, NULL);
}
long gfx_gx_frame_abs(long key);
long gfx_gx_frame_abs(long key)
{
	return gx_frame_abs(key);
}
/*
 * at each present, before anything there reads a frame: this frame's character
 * draws, a visit begun or ended
 */
static void crowd_present(void)
{
	if (!g_cv.on)
		return;
	const int ev =
		gx_crowd_present(&g_cv, g_crowd.chars, (long)g_frames_total);
	if (ev > 0)
		rt_log("[gx] crowd visit %d: from frame %ld (%u character draws, FFXI_GX_CROWD's %u or more): v%d+<k> is frame %ld + k\n",
		       g_cv.visits, (long)g_frames_total,
		       (unsigned int)g_cv.chars, (unsigned int)g_cv.min,
		       g_cv.visits, (long)g_frames_total);
	else if (ev < 0)
		rt_log("[gx] crowd visit %d: ended at frame %ld (%u frames under %u character draws; %u at most a frame)\n",
		       g_cv.visits, (long)g_frames_total + 1 - (long)g_cv.gap,
		       (unsigned int)g_cv.gap, (unsigned int)(g_cv.min / 4u),
		       (unsigned int)g_cv.peak);
}
/*
 * the visits followed from the start when a frame of the switches is given as
 * v<visit>+<k>, or FFXI_GX_CROWD is set
 */
static void crowd_scan(void)
{
	static const char *const names[] = {
		"FFXI_GX_SHOT",	    "FFXI_GX_STEP", "FFXI_GX_TRACE",
		"FFXI_GX_CHRTRACE", "FFXI_GX_REC",  "FFXI_GX_DTRACE",
		"FFXI_GX_CHARS_LOG"
	};
	const char *e = getenv("FFXI_GX_CROWD");
	int on = e && *e;

	for (size_t i = 0; i < ARRAY_SIZE(names); ++i)
		on |= gx_crowd_relative(getenv(names[i]));
	if (on)
		gx_crowd_follow(&g_cv, e);
}

/*
 * FFXI_GX_TRACE=<frame>: read once (the draw path asked getenv at every draw:
 * 1.7% of the crowd's samples, c72)
 */
static long trace_frame(void)
{
	static long f = -2;

	if (f == -2)
		f = getenv("FFXI_GX_TRACE") ?
			    gx_frame_parse(getenv("FFXI_GX_TRACE"), NULL) :
			    -1;
	return f;
}
#define trace_now()             \
	(trace_frame() != -1 && \
	 (long)g_frames_total == gx_frame_abs(trace_frame()))
/*
 * FFXI_GX_CHRTRACE=<frame>: the character draws' "[gx] grp"/"[gx] chr" lines
 * and the "[gx] bind"/"[gx] stage" lines at that frame alone, without
 * FFXI_GX_TRACE's other effects at its frame (the zone's draws on the old path
 * for its "[gx] draw" lines, the targets read back and written at its present,
 * the arena scanned): a recorded frame's commands as an untraced frame's. Read
 * once
 */
static long chrtrace_frame(void)
{
	static long f = -2;

	if (f == -2)
		f = getenv("FFXI_GX_CHRTRACE") ?
			    gx_frame_parse(getenv("FFXI_GX_CHRTRACE"), NULL) :
			    -1;
	return f;
}
#define chrtrace_now()              \
	(trace_now() ||             \
	 (chrtrace_frame() != -1 && \
	  (long)g_frames_total == gx_frame_abs(chrtrace_frame())))

/*
 * this program's memory as an address the device can be given: the pointer
 * itself on the console (32 bits, above the guest's window); on a 64-bit host
 * (the host tests of this file, tests/wii_nui_test.c) a handle in
 * 0x80000000..0xDFFFFFFF, its 4 MB slot the pointer's 4 MB block's, given back
 * by mem_ptr
 */
#if UINTPTR_MAX > 0xFFFFFFFFu
static uintptr_t g_host_slot[384];
static uint32_t host_va(const void *p)
{
	const uintptr_t b = (uintptr_t)p >> 22;

	for (uint32_t i = 0; i < 384; ++i)
		if (g_host_slot[i] == b || !g_host_slot[i]) {
			g_host_slot[i] = b;
			return 0x80000000u + (i << 22) +
			       (uint32_t)((uintptr_t)p & 0x3FFFFFu);
		}
	rt_log("[gx] host: more than 384 blocks of 4 MB given the device\n");
	return 0;
}
static void *host_ptr(uint32_t va)
{
	const uint32_t i = (va - 0x80000000u) >> 22;

	return i < 384 && g_host_slot[i] ?
		       (void *)((g_host_slot[i] << 22) + (va & 0x3FFFFFu)) :
		       NULL;
}
#define PVA(p) host_va(p)
#else
#define PVA(p) ((uint32_t)(uintptr_t)(p))
#endif

/*
 * an address the device can be given for memory: the guest's own for guest
 * memory, the pointer itself for this program's (above the guest's window)
 */
static uint32_t va_of(const void *p)
{
	uintptr_t g = (uintptr_t)((const uint8_t *)p - GUEST_PTR(0));

	return g < 0x20000000u ? (uint32_t)g : PVA(p);
}

static int in_guest(const void *p)
{
	return (uintptr_t)((const uint8_t *)p - GUEST_PTR(0)) < 0x20000000u;
}

/* --- textures by address, for the device's write watch */
#define MAP 4096u
static GfxTex *g_map[MAP];

static uint32_t map_slot(uint32_t va)
{
	return (va * 2654435761u) >> 20;
}

static void map_put(GfxTex *t)
{
	if (!t->im.data_va)
		return;
	for (uint32_t i = map_slot(t->im.data_va), n = 0; n < MAP;
	     i = (i + 1) & (MAP - 1), ++n)
		if (!g_map[i] || g_map[i] == t || g_map[i] == (GfxTex *)1) {
			g_map[i] = t;
			return;
		}
}

static GfxTex *map_get(uint32_t va)
{
	for (uint32_t i = map_slot(va), n = 0; n < MAP && g_map[i];
	     i = (i + 1) & (MAP - 1), ++n)
		if (g_map[i] != (GfxTex *)1 && g_map[i]->im.data_va == va)
			return g_map[i];
	return NULL;
}

static void map_drop(GfxTex *t)
{
	if (!t->im.data_va)
		return;
	for (uint32_t i = map_slot(t->im.data_va), n = 0; n < MAP && g_map[i];
	     i = (i + 1) & (MAP - 1), ++n)
		if (g_map[i] == t) {
			g_map[i] =
				(GfxTex *)1; /* (a hole the probes pass over) */
			return;
		}
}

/* (the static buffers the write watch follows: below) */
static struct GfxBuf *bufs_get(uint32_t va, uint32_t bytes);

/*
 * the tall textures (GfxTex.tall), for the write watch's look-up of their
 * bottom halves' addresses
 */
#define TALL 8
static GfxTex *g_tall[TALL];
/*
 * the draw's half of each stage's tall texture: 0, 1, or -1 for the whole (not
 * drawn)
 */
static int8_t g_half[4];

static GfxTex *tall_get(uint32_t va)
{
	for (int i = 0; i < TALL; ++i)
		if (g_tall[i] && g_tall[i]->half[1].data_va == va)
			return g_tall[i];
	return NULL;
}

static void tall_drop(GfxTex *t)
{
	if (!t->tall)
		return;
	if (g_dev) {
		wl_d3d8_forget(g_dev, t->half[0].key);
		wl_d3d8_forget(g_dev, t->half[1].key);
	}
	for (int i = 0; i < TALL; ++i)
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
#if UINTPTR_MAX > 0xFFFFFFFFu
		return host_ptr(
			va); /* this program's own (the host's handle) */
#else
		return (void *)(uintptr_t)va; /* this program's own */
#endif
	return va >= 0x10000u && va < 0x20000000u ? (void *)GUEST_PTR(va) :
						    NULL;
}

/*
 * a texture's bytes are followed by its uploads; anything else (vertices) is
 * not followed: 0, and the device looks at the bytes itself
 */
static uint32_t mem_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	(void)bytes;
	return map_get(va) || tall_get(va) || bufs_get(va, bytes) ? g_clock : 0;
}

/*
 * FFXI_D3D_TEX_ONCE (d3d8.c): one copy of each texture, as on the PS2. The
 * device offers to hold its GX copy once made; a texture whose texels are the
 * guest's own takes the offer, and d3d8.c frees the guest's copy at its next
 * draw (gfx_tex_drop_guest).
 */
static int g_hold;
static uint32_t g_held_next, g_held_rects, g_hold_offers, g_hold_taken;
static uint32_t g_held_gone, g_held_again;
/* the memory alert (gfx_gx_mem_alert): its size, MEM2's part as of a present */
static uint32_t g_alert_kb = 1024u;
static int g_heap_alert;

static uint32_t env_u32(const char *k, uint32_t def)
{
	const char *e = getenv(k);

	return e && *e ? (uint32_t)strtoul(e, NULL, 10) : def;
}

/*
 * MEM2's part of the alert. newlib's heap gives no largest free block without
 * its lock, so the alert is MEM2's room past the heap under the alert's size
 * while an allocation failed in the last 128 presents.
 */
static void heap_alert_present(void)
{
	static uint32_t failed, since = 0xFFFFu;
	struct XiHeapRoom hr;

	xi_heap_room(&hr);
	if (hr.failed != failed)
		failed = hr.failed, since = 0;
	else if (since < 0xFFFFu)
		++since;
	g_heap_alert = hr.unclaimed2 < (g_alert_kb << 10) && since < 128u;
}

int gfx_gx_mem_alert(void)
{
	return g_heap_alert || (g_dev && wl_d3d8_memory_alert(g_dev));
}

static bool mem_hold(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	(void)bytes;
	GfxTex *t = map_get(va);

	++g_hold_offers;
	/*
	 * the texels the guest's, or a padded copy of this file's (which then
	 * goes too)
	 */
	if (!g_hold || !t || t->tall || t->use != GFX_USE_SAMPLE ||
	    t->type != GFX_TEX_2D || t->im.data_va != va ||
	    (t->own ? va != PVA(t->own) : va >= 0x20000000u))
		return false;
	t->held = 1;
	++g_hold_taken;
	return true;
}

/*
 * Held textures move to addresses of their own past the targets' (0xF8000000
 * up), where nothing is read: the guest's address is free for a new block.
 */
int gfx_tex_drop_guest(GfxTex *t)
{
	uint32_t va, was, was_va;

	if (!t || t->held != 1 || !g_dev)
		return 0;
	was = t->im.key;
	was_va = t->im.data_va;
	va = 0xF8000000u + (g_held_next++ & 0x1FFFFFu) * 64u;
	/* (in the map first: the device arms the watch at the new address) */
	map_drop(t);
	t->im.key = t->im.data_va = va;
	map_put(t);
	if (!wl_d3d8_rekey(g_dev, was, va, va)) {
		map_drop(t);
		t->im.key = was;
		t->im.data_va = was_va;
		map_put(t);
		t->held = 0;
		return 0;
	}
	t->held = 2;
	free(t->own);
	t->own = NULL;
	return 1;
}

static bool mem_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp)
{
	(void)ctx;
	(void)bytes;
	GfxTex *t = map_get(va);

	if (!t)
		t = tall_get(va);
	if (!t) {
		GfxBuf *b = bufs_get(va, bytes);

		return !b || !stamp || b->written_at > stamp;
	}
	return !stamp || t->written_at > stamp;
}

/* --- the device */
uint64_t gfx_window_flags(void)
{
	return 0;
}

int gfx_init(void *sdl_window, int vsync)
{
	(void)sdl_window;
	(void)vsync;
	const char *prof = getenv("FFXI_PROFILE");

	gfx_profiling = prof && prof[0] && prof[0] != '0';
	g_log = gfx_profiling || env_on("FFXI_GX_LOG");
	const char *on = getenv("FFXI_WII_GFX");

	if (on && on[0] == '0')
		return 0;
	if (g_up)
		return 1;
	if (!wl_mem_ready()) {
		rt_log("[gx] xiwl's memory is not up (wii/main_wii.c): no pictures\n");
		return 0;
	}
	{
		/*
		 * (FFXI_GX_WL=<names>: xiwl's own bisection switches for its GX
		 * layer, wl/platform/gx_direct.h's WlGxBisect)
		 */
		const char *e = getenv("FFXI_GX_WL");

		if (e && *e) {
			WlGxBisect b = *wl_gx_bisect();

			b.tex_whole = strstr(e, "tex_whole") != NULL;
			b.maps_fixed = strstr(e, "maps_fixed") != NULL;
			b.regions_libogc = strstr(e, "regions_libogc") != NULL;
			b.no_textures = strstr(e, "no_textures") != NULL;
			b.init_libogc = strstr(e, "init_libogc") != NULL;
			b.pipe32 = strstr(e, "pipe32") != NULL;
			b.quad_far_old = strstr(e, "quad_far_old") != NULL;
			wl_gx_bisect_set(&b);
			rt_log("[gx] xiwl's GX switches: %s\n", e);
		}
	}
	/*
	 * FFXI_GX_REC=<frame>[,<frame>...]: xiwl's GX recorder (gx_record.h)
	 * armed before GX_Init, its shadow reading every FIFO command from then
	 * on (the crowd's frames a little slower for it); a frame's recording
	 * asked at that frame's present (gfx_present)
	 */
	const char *rec_env = getenv("FFXI_GX_REC");
	const char *cdry = getenv("FFXI_GX_CPKT_DRY");

	if ((rec_env && *rec_env) ||
	    (getenv("FFXI_GX_ZONE4RAW_DRY") &&
	     *getenv("FFXI_GX_ZONE4RAW_DRY") &&
	     *getenv("FFXI_GX_ZONE4RAW_DRY") != '0') ||
	    (getenv("FFXI_GX_ZPKT_DRY") && *getenv("FFXI_GX_ZPKT_DRY") &&
	     *getenv("FFXI_GX_ZPKT_DRY") != '0') ||
	    (cdry && *cdry && *cdry != '0'))
		wl_gx_record_arm();
	/*
	 * the crowd's visits followed from the start when a frame is given as
	 * v<visit>+<k> (crowd_present)
	 */
	crowd_scan();
	/*
	 * the game drawing for 16:9 (wii_wide.h: Wii Settings,
	 * FFXI_WII_WIDESCREEN): the video interface stretches the framebuffer
	 * across the screen (xiwl's default on a 16:9 setting is the 4:3
	 * picture pillarboxed), and the device draws the game's 850 columns
	 * into the EFB's 640 (anamorphic, below)
	 */
	g_view_w = (uint32_t)xi_wii_view_w();
	if (xi_wii_wide())
		(void)wl_platform_video_set_widescreen(WL_WIDESCREEN_STRETCH);
	WlResult r = wl_platform_video_init();

	if (r == WL_OK)
	/*
	 * tevregsync, on by default: GX_PixModeSync before TEV register
	 * preloads works around the console's colour load delay (the SDK's
	 * GDTev.c does the same). FFXI_GX_TEVREGSYNC=0 turns it off.
	 */
	{
		const char *e = getenv("FFXI_GX_TEVREGSYNC");

		wl_tev_set_regsync(e && *e ? atoi(e) : 1);
	}
	r = wl_gx_init();
	if (rec_env && *rec_env)
		rt_log("[gx] rec: FFXI_GX_REC=%s, the recorder %s (the GXREC lines say why)\n",
		       rec_env,
		       r == WL_OK && wl_gx_record_armed() ? "armed" :
							    "not armed");
	if (r != WL_OK) {
		rt_log("[gx] video or GX did not start (%s): no pictures\n",
		       wl_result_name(r));
		return 0;
	}
	const char *mb = getenv("FFXI_WII_TEX_MB");
	uint32_t arena = (uint32_t)(mb ? strtoul(mb, NULL, 10) : 12u) << 20;
	WlD3d8Config cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.mem.ptr = mem_ptr, cfg.mem.watch = mem_watch,
	cfg.mem.written = mem_written;
	{
		const char *e = getenv("FFXI_D3D_TEX_ONCE");

		g_hold = !(e && *e) || atoi(e) != 0;
		if (g_hold)
			cfg.mem.hold = mem_hold;
		e = getenv("FFXI_GX_HOLD_PCT");
		if (e && *e)
			wl_d3d8_set_hold_pct((uint32_t)strtoul(e, NULL, 10));
		/*
		 * The 2004 PS2 client's compaction and alert (xiwl texture.c
		 * d3d8_textures_compact): FFXI_GX_COMPACT_KB (1536, 0 none),
		 * FFXI_GX_ALERT_KB (1024), FFXI_GX_COMPACT_US (500 a frame)
		 */
		g_alert_kb = env_u32("FFXI_GX_ALERT_KB", 1024u);
		wl_d3d8_set_compact(env_u32("FFXI_GX_COMPACT_KB", 1536u),
				    g_alert_kb,
				    env_u32("FFXI_GX_COMPACT_US", 500u));
	}
	cfg.width = g_view_w;
	cfg.height = 480;
	/* (16:9: x times 0.75 into the EFB, the TV stretching it back) */
	cfg.anamorphic_w = g_view_w > 640u ? 640u : 0u;
	/*
	 * A8R8G8B8: an EFB with alpha (the game's menus are a target blended
	 * over the picture)
	 */
	cfg.back_format = 0x12;
	cfg.arena = memalign(32, arena);
	if (cfg.arena)
		/*
		 * (zeroed: the log's measure of how much of it has been used,
		 * gfx_present)
		 */
		memset(cfg.arena, 0, arena);
	g_arena = (uint8_t *)cfg.arena;
	g_arena_bytes = arena;
	cfg.arena_bytes = cfg.arena ? arena : 0;
	/*
	 * FFXI_GX_VBC_OWN=1: the vertex arrays' region of their own,
	 * FFXI_GX_VBC_KB (1536) of the arena's top given to them
	 * (WlD3d8Config.vertex_arena: never given back for a texture; the
	 * textures' arena that much smaller). Off by default: the arrays'
	 * region comes from the arena and is kept there while the arrays serve
	 * (FFXI_GX_VBC_KEEP)
	 */
	if (cfg.arena && env_on("FFXI_GX_VBC_OWN")) {
		const char *kb = getenv("FFXI_GX_VBC_KB");
		uint32_t own = (kb ? (uint32_t)strtoul(kb, NULL, 10) : 1536u)
			       << 10;
		own = own > arena / 2u ? arena / 2u : own & ~31u;
		cfg.arena_bytes = arena - own;
		cfg.vertex_arena = (uint8_t *)cfg.arena + (arena - own);
		cfg.vertex_arena_bytes = own;
		/* (the log's "arena used": the textures' part alone) */
		g_arena_bytes = arena - own;
		rt_log("[gx] FFXI_GX_VBC_OWN=1: the vertex arrays' own %u KB of the arena, the textures' %u KB\n",
		       own >> 10, (arena - own) >> 10);
	}
	r = wl_d3d8_create(&cfg, &g_dev);
	if (r != WL_OK) {
		rt_log("[gx] the Direct3D 8 device was not made (%s): no pictures\n",
		       wl_result_name(r));
		return 0;
	}
	{
		WlVideoInfo vi;

		wl_platform_video_info(&vi);
		rt_log("[gx] picture: %s, the game's %ux480 %s; video %ux%u%s%s (FFXI_WII_WIDESCREEN=0 4:3, =1 16:9)\n",
		       xi_wii_wide() ? "16:9" : "4:3", (unsigned int)g_view_w,
		       g_view_w > 640u ?
			       "drawn into the EFB's 640 columns (anamorphic, the TV stretches it)" :
			       "as the EFB's",
		       (unsigned int)vi.fb_width, (unsigned int)vi.xfb_height,
		       vi.progressive ? "p" : "i",
		       vi.widescreen ?
			       (vi.pillarbox ?
					", a 16:9 TV: the 4:3 picture pillarboxed" :
					", a 16:9 TV: stretched across it") :
			       ", a 4:3 TV");
	}
	/*
	 * FFXI_GX_EFBPROBE=1: the EFB's rows under each depth set-up, on the
	 * console (wii/efb_probe.c)
	 */
	if (env_on("FFXI_GX_EFBPROBE")) {
		extern void xi_efb_probe(void (*log)(const char *fmt, ...))
			__attribute__((weak));
		if (xi_efb_probe)
			xi_efb_probe(rt_log);
	}
	/*
	 * xiwl's arrays for fixed-function draws of static buffers (its
	 * ffarrays: GX reads the vertices by index, a draw kept as a display
	 * list; xbox/d3d8/device/light.c d3d8_ff_cached), on unless
	 * FFXI_GX_FFOLD=1, the budget for their arrays FFXI_GX_VBC_KB (default
	 * 1536: the zone's ~29,000 such vertices need about 0.7-0.9 MB)
	 */
	wl_d3d8_set_ffarrays_old(env_on("FFXI_GX_FFOLD"));
	/*
	 * FFXI_GX_LIGHTCLAMP=1: the zone's overbright sun (red 1.2) lit by GX
	 * as white in that component (xiwl's lightclamp: approximate) rather
	 * than every sun-lit vertex lit by the processor
	 */
	wl_d3d8_set_light_clamp(env_on("FFXI_GX_LIGHTCLAMP"));
	/*
	 * (xiwl's newer paths each with its way back, for bisecting a
	 * console-only fault: FFXI_GX_VCOLITOLD=1 the vertex-colour material
	 * lit by the processor again, FFXI_GX_FETCHLIVEOLD=1 every
	 * fixed-function register fetched)
	 */
	wl_d3d8_set_vcolit_old(env_on("FFXI_GX_VCOLITOLD"));
	wl_d3d8_set_fetchlive_old(env_on("FFXI_GX_FETCHLIVEOLD"));
	/*
	 * FFXI_GX_POINTLITOLD=1 lights the zone's lamps on the CPU again;
	 * otherwise GX lights them within FFXI_GX_POINTTOL 255ths (1).
	 * FFXI_GX_EYEALL=1 puts every GX-lit draw in eye space.
	 * FFXI_GX_LHBOUNDOLD, _LHTOL, _MATWORDSOLD and _LITBUDGETOLD bring back
	 * the older lighting choices. All can be stepped.
	 */
	wl_d3d8_set_pointlit_old(env_on("FFXI_GX_POINTLITOLD"));
	{
		const char *t = getenv("FFXI_GX_POINTTOL");

		wl_d3d8_set_point_tol(t ? (uint32_t)strtoul(t, NULL, 10) : 1u);
		t = getenv("FFXI_GX_LHTOL");
		wl_d3d8_set_lh_tol(t ? (uint32_t)strtoul(t, NULL, 10) : 0u);
	}
	wl_d3d8_set_eye_mode(env_on("FFXI_GX_EYEALL") ? 1u : 0u);
	/*
	 * FFXI_GX_LAMPSGX=1: a projection's constant x, y offset (p12, p13)
	 * folded into GX's eye space and the lights' positions, so the zone's
	 * lamp draws (point-eye refusals) are lit by GX;
	 * the lever lampsgx
	 */
	wl_d3d8_set_lampsgx(env_on("FFXI_GX_LAMPSGX"));
	/*
	 * FFXI_GX_POINTVTX=1|2: a point light the draw's box refuses (its sum 0
	 * at the box's nearest distance) taken at the nearest vertex's; 2 the
	 * dry check. FFXI_GX_PROLITLOG=1: the processor-lit draws counted by
	 * reason (the [gx] prolit line)
	 */
	{
		const char *t = getenv("FFXI_GX_POINTVTX");

		wl_d3d8_set_pointvtx(t ? (unsigned int)strtoul(t, NULL, 10) :
					 0u);
	}
	wl_d3d8_set_prolitlog(env_on("FFXI_GX_PROLITLOG"));
	{
		const char *mode = getenv("FFXI_GX_CREATOR_PRELIT");

		g_creator_prelit = mode && !strcmp(mode, "1") ? 1u :
				   mode && !strcmp(mode, "2") ? 2u :
								0u;
		if (g_creator_prelit)
			rt_log("[gx] creator prelit: %s\n",
			       g_creator_prelit == 2 ?
				       "compare, draw ordinary" :
				       "write vertices");
	}
	/*
	 * FFXI_GX_DRAWKINDS=1: the draws counted by kind, a frame (the [gx]
	 * kinds line)
	 */
	g_drawkinds = env_on("FFXI_GX_DRAWKINDS"),
	d3d8_set_drawkinds(g_drawkinds);
	/*
	 * FFXI_GX_UPWRITER=1: the UP draws of the interface, names and ground
	 * shadow written as GX's words straight from the game's bytes (the
	 * device's draw.c up_emit)
	 */
	wl_d3d8_set_upwriter(env_on("FFXI_GX_UPWRITER"));
	/*
	 * FFXI_GX_BRIGHTVTX=1: vcolit's bright-inexact draws at half where no
	 * vertex's own colour passes 1 (the zone's arrays given to the device
	 * by host/gxzone.c); 2 the dry check
	 */
	{
		const char *t = getenv("FFXI_GX_BRIGHTVTX");

		wl_d3d8_set_brightvtx(t ? (unsigned int)strtoul(t, NULL, 10) :
					  0u);
	}
	wl_d3d8_set_lhbound_old(env_on("FFXI_GX_LHBOUNDOLD"));
	wl_d3d8_set_matwords_old(env_on("FFXI_GX_MATWORDSOLD"));
	wl_d3d8_set_litbudget_old(env_on("FFXI_GX_LITBUDGETOLD"));
	/*
	 * xiwl's dynarrays: fixed-function draws whose buffer is rewritten
	 * every frame (the characters) drawn from arrays made that frame in a
	 * ring GX reads (FFXI_GX_DYNOLD=1 the way back: every such vertex sent
	 * by the processor), the ring's size FFXI_GX_DYN_KB (xiwl's default
	 * 2048)
	 */
	/*
	 * (off by default for now: on a console some of their models came out
	 * in wrong colours, runs c23-c29, Dolphin right; FFXI_GX_DYNOLD=0 turns
	 * them on)
	 */
	{
		/*
		 * (both classes by default, FFXI_GX_DYNCLASS=<mask> (1 lit, 2
		 * unlit, 3 both); FFXI_GX_DYNOLD=1 none on the arrays. The
		 * GX-lit ones read their normals by index from the frame's ring
		 * wrong on a console (runs c36, c41: in rows or a column
		 * alike); xiwl now sends a lit draw's vertices as words
		 * gathered from the arrays (dynlit; c41: 499 of 500 frames
		 * right, 11.5 fps in GM Home against 10.8 with no arrays))
		 */
		const char *e = getenv("FFXI_GX_DYNOLD");
		const char *k = getenv("FFXI_GX_DYNCLASS");

		wl_d3d8_set_dynarrays_old(e && e[0] == '1');
		wl_d3d8_set_dyn_class(k ? (unsigned int)strtoul(k, NULL, 0) :
					  3u);
		/*
		 * (xiwl's dynlit, on by default: a GX-lit draw of the frame's
		 * arrays sent as words gathered from them, the console's wrong
		 * colours of c36 read by index; FFXI_GX_DYNLITOLD=1 by index as
		 * before)
		 */
		wl_d3d8_set_dynlit_old(env_on("FFXI_GX_DYNLITOLD"));
	}
	/*
	 * (their conversion in one pass a vertex with dcbz ahead of the writes
	 * and dcbt ahead of the reads: xiwl's dyncache; FFXI_GX_DYNCACHEOLD=1 a
	 * column at a time, as before)
	 */
	wl_d3d8_set_dyncache_old(env_on("FFXI_GX_DYNCACHEOLD"));
	/*
	 * FFXI_GX_TEXVERIFY=1 (the step texverify): a cached texture's guest
	 * bytes hashed at each use the write watch let through, a difference
	 * from its copy logged (16 lines at most; xiwl's
	 * wl_d3d8_set_texverify). Off by default
	 */
	wl_d3d8_set_texverify(env_on("FFXI_GX_TEXVERIFY"));
	/*
	 * FFXI_GX_SCRATCHOLD=1: every draw's scratch had before the arrays are
	 * asked, a large one given back at each present, as before;
	 * FFXI_GX_VBC_KEEP=<percent> (30; 0 the way before): the arrays' region
	 * and lent piece kept for a texture's room while they serve that share
	 * of their draws (arrayskeep; never for a draw's scratch, and only two
	 * frames running: a shortage that lasts gives them back as before, the
	 * "[gx] room:" line's "given back by the bound"). Both steppable
	 * (FFXI_GX_STEP scratchold, vbckeep)
	 */
	wl_d3d8_set_scratch_old(env_on("FFXI_GX_SCRATCHOLD"));
	/*
	 * FFXI_GX_SHOT's picture taken in bands of 16 rows (about 40 KB each)
	 * and written to the card a strip at a time (gfx_present), given back
	 * once written: 1.2 MB of the heap during the shot at most, not 3.6 MB
	 * (one block of the tiled picture, its untiled copy and a third copy
	 * here), 2.4 MB of which stayed and starved the characters' arrays.
	 * FFXI_GX_SHOTOLD=1 takes the shot whole.
	 */
	g_shot_old = env_on("FFXI_GX_SHOTOLD");
	wl_d3d8_set_shot_old(g_shot_old);
	{
		const char *k = getenv("FFXI_GX_VBC_KEEP");

		wl_d3d8_set_arrays_keep(k ? (uint32_t)strtoul(k, NULL, 10) :
					    30u);
	}
	{
		const char *kb = getenv("FFXI_GX_DYN_KB");

		if (kb)
			wl_d3d8_set_dynarrays_kb(
				(uint32_t)strtoul(kb, NULL, 10));
	}
	{
		const char *kb = getenv("FFXI_GX_VBC_KB");

		wl_d3d8_set_vbcache(
			g_dev, kb ? (uint32_t)strtoul(kb, NULL, 10) : 1536u);
	}
	/*
	 * FFXI_GX_VBC_ENTRIES=<n> (2048): vertex array cache entries, about 0.5
	 * KB each; a crowd needs about 1,200 a frame. FFXI_GX_VBCDYNOLD=1 and
	 * FFXI_GX_DYNTRANSOLD=1 bring back the older per-frame array rules. All
	 * can be stepped.
	 */
	{
		const char *n = getenv("FFXI_GX_VBC_ENTRIES");

		wl_d3d8_set_vbcache_entries(
			g_dev, n ? (uint32_t)strtoul(n, NULL, 10) : 0u);
	}
	wl_d3d8_set_vbcdyn_old(env_on("FFXI_GX_VBCDYNOLD"));
	wl_d3d8_set_dyntrans_old(env_on("FFXI_GX_DYNTRANSOLD"));
	/*
	 * Texture memory switches, all steppable:
	 * - FFXI_GX_LAZYDEPTHOLD=1 parks the back buffer's depth at every park.
	 * - FFXI_GX_DXTALPHAOLD=1 gives a one-alpha DXT3/5 its own alpha plane.
	 * - FFXI_GX_TEXRESERVE_KB=<KB> (256) frees undrawn textures at each
	 *   present until the largest free piece is that large.
	 * - FFXI_GX_TEXCENSUS=1 measures each A8R8G8B8 texture for the log.
	 * - FFXI_GX_TEXCACHE=<entries> (512) sizes the texture cache.
	 */
	wl_d3d8_set_lazydepth_old(env_on("FFXI_GX_LAZYDEPTHOLD"));
	/*
	 * side targets: a target that comes while the world's has the EFB and
	 * fits in its columns right of it (the character shadow's, at d3d8.c's
	 * FFXI_GX_SHADOWSIZE 128) is drawn there, the world kept in the EFB:
	 * neither copied out nor drawn back at each of the game's switches
	 * between them. FFXI_GX_SIDEOLD=1 (FFXI_GX_STEP sideold, at a frame's
	 * end): at the EFB's origin, as before
	 */
	/*
	 * (off by default until its console colour fault is fixed: c86 drew the
	 * player teal and the shadow red beside the world, c88 at the origin
	 * drew right; FFXI_GX_SIDE=1 places it beside, FFXI_GX_SIDEOLD=1 keeps
	 * it at the origin)
	 */
	{
		const char *side = getenv("FFXI_GX_SIDE");

		wl_d3d8_set_side_targets(side && side[0] == '1');
	}
	wl_d3d8_set_dxtalpha_old(env_on("FFXI_GX_DXTALPHAOLD"));
	wl_d3d8_set_texcensus(env_on("FFXI_GX_TEXCENSUS"));
	{
		const char *kb = getenv("FFXI_GX_TEXRESERVE_KB");

		wl_d3d8_set_texreserve_kb(kb ? (uint32_t)strtoul(kb, NULL, 10) :
					       256u);
	}
	{
		const char *n = getenv("FFXI_GX_TEXCACHE");
		/* (applied at the first present) */
		wl_d3d8_set_texcache(n ? (uint32_t)strtoul(n, NULL, 10) : 512u);
	}
	if (env_on("FFXI_GX_VERIFY"))
		/*
		 * (xiwl's check of the FIFO's bytes against GX's rules: its
		 * findings in the log)
		 */
		wl_gx_direct_fifo_verify(1);
	{
		/*
		 * texevict and its overflow; charsresend read at its first use
		 */
		const char *kb = getenv("FFXI_GX_TEXOVER_KB");
		const char *fl = getenv("FFXI_GX_TEXOVER_FLOOR_KB");

		g_texevict = env_on("FFXI_GX_TEXEVICT");
		g_texover_kb = kb && *kb ? (int)strtol(kb, NULL, 10) : 512;
		g_texfloor_kb = fl && *fl ? (int)strtol(fl, NULL, 10) : 2048;
		texevict_apply();
		(void)chars_resend_on();
	}
	/*
	 * (host/levers.inc's gx.<switch> levers: each one's value as the set-up
	 * above read it)
	 */
	gx_switches_reread();
	g_up = 1;
	/* (host/gxchars.c's arrays drawn here: FFXI_GX_CHARS=1) */
	d3d8_native_backend(&g_native_be);
	{
		/*
		 * the TV shows the pictures from here: the text console stops
		 * drawing log lines
		 */
		if (!env_on("FFXI_GX_KEEP_CONSOLE"))
			xi_wii_screen_release();
	}
	rt_log("[gx] up: xiwl's Direct3D 8 device on GX, %u MB for its textures and vertices%s\n",
	       arena >> 20, cfg.arena ? "" : " (not had: the heap's)");
	return 1;
}
void gfx_resize(uint32_t w, uint32_t h)
{
	(void)w;
	(void)h;
}

/* --- buffers: the game's own memory */
/*
 * The static buffers followed by the write watch (mem_watch, mem_written), by
 * their guest addresses in order: the device keeps a buffer's converted
 * vertices across draws (xiwl's fetchcache.c) while it is not written, and
 * d3d8.c uploads a buffer again at the draw after a lock that writes it.
 * Without this the device fetched and converted every vertex of every draw
 * again: 27% of the zone's time on the console.
 */
static GfxBuf **g_bufs;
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
	if (!b->va)
		return;
	for (uint32_t i = bufs_at(b->va); i < g_nbufs && g_bufs[i]->va == b->va;
	     ++i)
		if (g_bufs[i] == b) {
			memmove(&g_bufs[i], &g_bufs[i + 1],
				(g_nbufs - i - 1) * sizeof(*g_bufs));
			--g_nbufs;
			break;
		}
	b->va = 0;
}

static void bufs_put(GfxBuf *b, uint32_t va)
{
	if (g_nbufs == g_capbufs) {
		uint32_t cap = g_capbufs ? g_capbufs * 2 : 1024;
		GfxBuf **grown =
			(GfxBuf **)realloc(g_bufs, cap * sizeof(*g_bufs));
		if (!grown)
			/*
			 * (not followed: the device fetches it at every draw,
			 * as before)
			 */
			return;
		g_bufs = grown;
		g_capbufs = cap;
	}
	uint32_t i = bufs_at(va);

	memmove(&g_bufs[i + 1], &g_bufs[i], (g_nbufs - i) * sizeof(*g_bufs));
	g_bufs[i] = b;
	++g_nbufs;
	b->va = va;
}

static GfxBuf *bufs_get(uint32_t va, uint32_t bytes)
{
	uint32_t i = bufs_at(va + 1);

	if (!i)
		return NULL;
	GfxBuf *b = g_bufs[i - 1];

	return va >= b->va && (uint64_t)va + bytes <=
				       (uint64_t)b->va + b->size ?
		       b :
		       NULL;
}

GfxBuf *gfx_buf_create(uint32_t size)
{
	GfxBuf *b = (GfxBuf *)calloc(1, sizeof(*b));

	if (b)
		b->size = size;
	return b;
}
void gfx_buf_destroy(GfxBuf *b)
{
	if (!b)
		return;
	if (b->va && g_dev)
		/*
		 * (what the device keeps of it given up: the memory goes back)
		 */
		wl_d3d8_invalidate(g_dev, b->va, b->size);
	bufs_drop(b);
	free(b);
}
void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	if (!b)
		return;
	uint32_t va = data ? va_of(data) : 0;

	if (b->va != va || b->size != size) {
		bufs_drop(b);
		b->data = (const uint8_t *)data;
		b->size = size;
		if (va >= 0x10000u && va < 0x20000000u && size)
			bufs_put(b, va);
	}
	b->written_at = ++g_clock;
}

/* --- textures */
#define FMT_DXT1 0x31545844u
#define FMT_DXT2 0x32545844u
#define FMT_DXT3 0x33545844u
#define FMT_DXT4 0x34545844u
#define FMT_DXT5 0x35545844u

/*
 * a D3DFORMAT of the PC's as the Xbox's: a linear one (rows, as the PC's are),
 * or DXT; 0 none. bpp: bytes a texel
 */
static uint32_t xbox_format(uint32_t fmt, uint32_t *bpp, int *dxt)
{
	*dxt = 0, *bpp = 0;
	switch (fmt) {
	case 21:
		*bpp = 4;
		return 0x12; /* A8R8G8B8 */
	case 22:
		*bpp = 4;
		return 0x1E; /* X8R8G8B8 */
	case 23:
		*bpp = 2;
		return 0x11; /* R5G6B5 */
	case 24:
		*bpp = 2;
		return 0x1C; /* X1R5G5B5 */
	case 25:
		*bpp = 2;
		return 0x10; /* A1R5G5B5 */
	case 26:
		*bpp = 2;
		return 0x1D; /* A4R4G4B4 */
	case 28:
		*bpp = 1;
		return 0x1F; /* A8 */
	case 50:
		*bpp = 1;
		return 0x13; /* L8 */
	case 51:
		*bpp = 2;
		return 0x20; /* A8L8 */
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

/* the Format and Size words of a 2D texture of one level */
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
	if (!g_up)
		return NULL;
	GfxTex *t = (GfxTex *)calloc(1, sizeof(*t));

	if (!t)
		return NULL;
	t->type = type, t->use = use, t->fmt = d3dfmt, t->w = w, t->h = h,
	t->levels = levels;
	if (use != GFX_USE_SAMPLE) {
		/*
		 * a target: an address of its own, the size of its picture,
		 * where there is no memory
		 */
		uint32_t pitch = (w * 4 + 63) & ~63u;

		t->bytes = pitch * h;
		t->im.key = t->im.data_va = g_fake_next;
		g_fake_next += (t->bytes + 0xFFFFu) & ~0xFFFFu;
		if (use == GFX_USE_DEPTH)
			/* LIN_D24S8 */
			t->im.format = 0x20u | 0x09u | 0x2Eu << 8 | 1u << 16,
			t->im.size = ((w - 1) & 0xFFFu) |
				     ((h - 1) & 0xFFFu) << 12 |
				     (pitch / 64 - 1) << 24;
		else
			image_words(&t->im, d3dfmt == 22 ? 0x1E : 0x12, 0, w, h,
				    pitch);
		t->linear = 1;
		map_put(t);
		if (use == GFX_USE_RT && !g_bb)
			g_bb = t;
	}
	return t;
}

/*
 * where the game made a render target or a depth surface: its return address
 * and the next one up its stack, logged with the target's address here
 * (FFXI_GX_LOG=1) and kept for the per-target lines of the log
 */
void gfx_gx_target_site(GfxTex *t, uint32_t ra, uint32_t up)
{
	if (!t || t->use == GFX_USE_SAMPLE)
		return;
	t->site_ra = ra;
	t->site_up = up;
	if (g_log)
		rt_log("[gx] target %08x: %ux%u format %u, %s, %u KB as RGBA8, made by the game at %08x (from %08x)\n",
		       (unsigned int)t->im.data_va, (unsigned int)t->w,
		       (unsigned int)t->h, (unsigned int)t->fmt,
		       t->use == GFX_USE_DEPTH ?
			       "a depth surface" :
		       t->type == GFX_TEX_CUBE ?
			       "a cube render target (a face)" :
			       "a render target",
		       (unsigned int)((t->bytes + 1023u) >> 10),
		       (unsigned int)ra, (unsigned int)up);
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
	g_held_gone += t->held == 2;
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
	g_held_again += t->held == 2;
	t->held = 0;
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
	if (!t || face || level || !src || t->use != GFX_USE_SAMPLE)
		return;
	uint32_t bpp;
	int dxt;

	if (!xbox_format(t->fmt, &bpp, &dxt))
		return;
	if (t->held == 2) {
		/* (the guest's copy is gone: the held one is kept as it was) */
		++g_held_rects;
		return;
	}
	if (t->own && !dxt) {
		for (uint32_t r = 0; r < h && y + r < t->h; ++r)
			memcpy(t->own + (y + r) * t->own_pitch + x * bpp,
			       (const uint8_t *)src + r * pitch,
			       (x + w <= t->w ? w : t->w - x) * bpp);
		t->written_at = ++g_clock;
	}
	/* the guest's copy has the new texels already (src is in it) */
	else if (t->im.data_va)
		t->written_at = ++g_clock;
	else if (!x && !y && w >= t->w && h >= t->h)
		gfx_tex_upload(t, face, level, src, pitch);
}

/*
 * a target's picture into D3D's layout: the device writes it at the target's
 * address, which is dst for the read
 */
void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	if (!t || face || level || !dst || !g_dev)
		return;
	for (uint32_t y = 0; y < t->h; ++y)
		memset((uint8_t *)dst + y * pitch, 0,
		       t->w * 4 < pitch ? t->w * 4 : pitch);
	if (t->use != GFX_USE_RT)
		return;
	if (t == g_bb) {
		uint8_t *rgba = (uint8_t *)malloc((size_t)t->w * t->h * 4);

		if (rgba &&
		    wl_d3d8_read_frame(g_dev, rgba, t->w, t->h) == WL_OK)
			for (uint32_t y = 0; y < t->h; ++y)
				for (uint32_t x = 0; x < t->w; ++x) {
					const uint8_t *s =
						rgba +
						((size_t)y * t->w + x) * 4;
					uint8_t *o = (uint8_t *)dst +
						     y * pitch + x * 4;
					o[0] = s[2], o[1] = s[1], o[2] = s[0],
					o[3] = s[3];
				}
		free(rgba);
		return;
	}
	if (pitch != ((t->w * 4 + 63) & ~63u))
		return; /* (rows the target's address does not stand for) */
	t->read_dst = dst;
	wl_d3d8_read_back(g_dev, t->im.data_va, t->bytes);
	t->read_dst = NULL;
}
/*
 * (the game's sky probe, a frame late where the back end can: not read here, so
 * the sun's flare is hidden)
 */
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	if (!t || face || level || !dst)
		return;
	for (uint32_t y = 0; y < t->h; ++y)
		memset((uint8_t *)dst + y * pitch, 0,
		       t->w * 4 < pitch ? t->w * 4 : pitch);
}
void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	(void)src, (void)sface, (void)slevel, (void)sx, (void)sy, (void)dst,
		(void)dface, (void)dlevel, (void)dx, (void)dy;
	static int said;

	if (!said++)
		rt_log("[gx] a copy between targets (%ux%u): not done on the Wii yet\n",
		       w, h);
}

/* --- targets */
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
		/*
		 * (SetRenderTarget makes the viewport the whole of the new
		 * target: the packet's is given again)
		 */
		g_view_stale = 1;
	}
	return 1;
}

/* --- states */
static inline uint8_t sat8(float v)
{
	return v <= 0 ? 0 : v >= 1 ? 255 : (uint8_t)(v * 255.0f + 0.5f);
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
	return b <= 1  ? 0u :
	       b == 2  ? 1u :
	       b <= 11 ? 0x300u + (uint32_t)(b - 3) :
			 1u;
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
	p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16),
	p[3] = (uint8_t)(v >> 24);
}

/*
 * what the device was last given, a group at a time: a draw like the one before
 * sets nothing again
 */
static struct {
	int valid;
	GfxFsKey fs;
	GfxTex *tex[4];
	uint32_t tex_at[4];
	GfxSampler samp[4];
	uint8_t tci[4], ttf[4];
	GfxPipeKey pipe;
	GfxDepthKey depth;
	uint8_t cull, flat, lighting, normalize, localviewer, specular, src[4],
		light_type[GFX_NLIGHTS], fogmode, range_fog;
	int32_t zbias;
	float alpha_ref, tfactor[4], fog[3], fogcolor[4], ambient[4], mat[4][4],
		power;
	GfxLight light[GFX_NLIGHTS];
	float wv[16], proj[16], texm[4][16];
	uint32_t vp[6];
	int32_t scissor[4];
	uint32_t fvf;
	WlD3d8VertexShader *decl;
	uint32_t lights_on;
} L;

static const float IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				    0, 0, 1, 0, 0, 0, 0, 1 };

/*
 * FFXI_GX_FAKETEX=1: every sampled texture a solid 16x16 one (RGBA8: R FF, G
 * 60, B 20), =2 a DXT1 one (CMPR, red), to tell the paths apart; also the step
 * faketex=<0|1|2> (FFXI_GX_STEP, the lever gx.faketex), which makes the next
 * draw bind every stage again. -1: the variable not read yet. Each image made
 * at its first use
 */
static int g_fake = -1;
static const WlD3d8Image *fake_image(void)
{
	static WlD3d8Image fim[2];
	static uint8_t made[2];

	if (g_fake < 0) {
		g_fake = getenv("FFXI_GX_FAKETEX") ?
				 atoi(getenv("FFXI_GX_FAKETEX")) :
				 0;
		/* (any other value on: the RGBA8 one, as before) */
		g_fake = g_fake < 0 ? 0 : g_fake;
	}
	if (!g_fake)
		return NULL;
	const int k2 = g_fake == 2;
	WlD3d8Image *f = &fim[k2];

	if (!made[k2]) {
		uint8_t *px = (uint8_t *)memalign(32, 64 * 16);

		if (!px)
			return NULL;
		for (int k = 0; k < 64 * 16; k += 4)
			/* B, G, R, A */
			px[k] = 0x20, px[k + 1] = 0x60, px[k + 2] = 0xFF,
			px[k + 3] = 0xFF;
		if (k2)
			/* 4x4 blocks: c0 red, c1 blue, every texel c0 */
			for (int k = 0; k < 16 * 8; k += 8)
				px[k] = 0x00, px[k + 1] = 0xF8,
				px[k + 2] = 0x1F, px[k + 3] = 0x00,
				px[k + 4] = px[k + 5] = px[k + 6] = px[k + 7] =
					0;
		f->key = f->data_va = PVA(px);
		image_words(f, k2 ? 0x0C : 0x12, k2, 16, 16, 64);
		made[k2] = 1;
	}
	return f;
}

static void set_stages(const GfxDraw *d)
{
	const GfxFsKey *k = &d->fs;
	int n = k->nstages > 4 ? 4 : k->nstages;
	/*
	 * The transform flags as the device is given them. A linear texture's
	 * coordinates are its texels there (the Xbox's rule for its linear
	 * formats, which every texture that is not DXT, and every target, is
	 * given as): the game's 0..1 are scaled by the texture's size in a
	 * texture transform, after the game's own when it has one.
	 */
	uint8_t ttf[4] = { 0, 0, 0, 0 };
	GfxTex *lin[4] = { NULL, NULL, NULL, NULL };

	for (int i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		ttf[i] = d->vs.ttf[i];
		if (t && t->im.data_va && t->linear && t->type == GFX_TEX_2D &&
		    t->use != GFX_USE_DEPTH) {
			lin[i] = t;
			if (!(ttf[i] & 0x7F))
				ttf[i] = (uint8_t)((ttf[i] & 0x80) | 2);
		}
	}
	int same = L.valid && !memcmp(&L.fs, k, sizeof(*k)) &&
		   !memcmp(L.tci, d->vs.tci, 4) && !memcmp(L.ttf, ttf, 4);
	for (int i = 0; i < n; ++i) {
		const GfxStage *s = &k->st[i];
		GfxTex *t = s->tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		const WlD3d8Image *img = t ? (t->tall && g_half[i] >= 0 ?
						      &t->half[g_half[i]] :
						      &t->im) :
					     NULL;
		if (!L.valid || L.tex[i] != t ||
		    (t && L.tex_at[i] != img->key)) {
			const WlD3d8Image *fim = t && t->use == GFX_USE_SAMPLE ?
							 fake_image() :
							 NULL;
			wl_d3d8_set_texture(g_dev, (uint32_t)i,
					    fim ? fim : img);
			L.tex[i] = t;
			L.tex_at[i] = img ? img->key : 0;
			if (t && chrtrace_now()) {
				/*
				 * (the guest's bytes and their sum at
				 * FFXI_GX_TRACE's frame alone: FFXI_GX_CHRTRACE
				 * reads no guest memory, its frame's paging as
				 * an untraced frame's)
				 */
				const uint8_t *b =
					trace_now() ?
						(const uint8_t *)mem_ptr(
							NULL, t->im.data_va,
							16) :
						NULL;
				uint32_t sum = 0;

				if (b && t->use == GFX_USE_SAMPLE)
					for (uint32_t k = 0;
					     k < 4096 && k < t->w * t->h / 2;
					     ++k)
						sum += b[k];
				rt_log("[gx] bind %u: %ux%u fmt %x use %d va %08x key %08x format %08x size %08x own %p bytes %02x %02x %02x %02x %02x %02x %02x %02x sum %u\n",
				       i, t->w, t->h, t->fmt, t->use,
				       t->im.data_va, t->im.key, t->im.format,
				       t->im.size, t->own, b ? b[0] : 0,
				       b ? b[1] : 0, b ? b[2] : 0, b ? b[3] : 0,
				       b ? b[4] : 0, b ? b[5] : 0, b ? b[6] : 0,
				       b ? b[7] : 0, sum);
			}
		}
		if (!L.valid ||
		    memcmp(&L.samp[i], &d->samp[i], sizeof(L.samp[i]))) {
			const GfxSampler *sm = &d->samp[i];

			tss((uint32_t)i, WL_D3D8_TSS_ADDRESSU,
			    sm->addr_u ? sm->addr_u : 1);
			tss((uint32_t)i, WL_D3D8_TSS_ADDRESSV,
			    sm->addr_v ? sm->addr_v : 1);
			tss((uint32_t)i, WL_D3D8_TSS_MAGFILTER,
			    sm->mag > 2 ? 2 :
			    sm->mag	? sm->mag :
					  1);
			tss((uint32_t)i, WL_D3D8_TSS_MINFILTER,
			    sm->min > 2 ? 2 :
			    sm->min	? sm->min :
					  1);
			tss((uint32_t)i, WL_D3D8_TSS_MIPFILTER,
			    0); /* (one level kept) */
			L.samp[i] = *sm;
		}
		if (same)
			continue;
		tss((uint32_t)i, WL_D3D8_TSS_COLOROP, s->cop);
		tss((uint32_t)i, WL_D3D8_TSS_COLORARG1, s->ca1);
		tss((uint32_t)i, WL_D3D8_TSS_COLORARG2, s->ca2);
		tss((uint32_t)i, WL_D3D8_TSS_ALPHAOP, s->aop);
		tss((uint32_t)i, WL_D3D8_TSS_ALPHAARG1, s->aa1);
		tss((uint32_t)i, WL_D3D8_TSS_ALPHAARG2, s->aa2);
		static int plain = -1;

		if (plain < 0)
			plain = getenv("FFXI_GX_PLAINTSS") ?
					atoi(getenv("FFXI_GX_PLAINTSS")) :
					0;
		if (chrtrace_now())
			rt_log("[gx] stage %d: c %u(%02x,%02x,%02x) a %u(%02x,%02x,%02x) result %u\n",
			       i, s->cop, s->ca1, s->ca2, s->ca0, s->aop,
			       s->aa1, s->aa2, s->aa0, s->result);
		if (plain & 1)
			continue;
		tss((uint32_t)i, WL_D3D8_TSS_COLORARG0, s->ca0);
		tss((uint32_t)i, WL_D3D8_TSS_ALPHAARG0, s->aa0);
		tss((uint32_t)i, WL_D3D8_TSS_RESULTARG,
		    s->result ? s->result : 1);
		tss((uint32_t)i, WL_D3D8_TSS_TEXCOORDINDEX,
		    (uint32_t)(d->vs.tci[i] & 15) |
			    (uint32_t)(d->vs.tci[i] >> 4) << 16);
		tss((uint32_t)i, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS,
		    (uint32_t)(ttf[i] & 0x7F) | ((ttf[i] & 0x80) ? 256u : 0u));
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
		L.fs = *k;
		memcpy(L.tci, d->vs.tci, 4);
		memcpy(L.ttf, ttf, 4);
	}
	for (int i = 0; i < n; ++i) {
		if (!(ttf[i] & 0x7F))
			continue;
		float m[16];

		memcpy(m, (d->vs.ttf[i] & 0x7F) ? d->u.texm[i] : IDENTITY,
		       sizeof(m));
		if (lin[i])
			/*
			 * (row vectors: the scale after it is its columns
			 * scaled)
			 */
			for (int r = 0; r < 4; ++r) {
				m[r * 4] *= (float)lin[i]->w;
				m[r * 4 + 1] *= (float)lin[i]->h;
			}
		if (!L.valid || memcmp(L.texm[i], m, sizeof(m))) {
			wl_d3d8_set_transform(g_dev, 2u + (uint32_t)i, m);
			memcpy(L.texm[i], m, sizeof(m));
		}
	}
}

static void set_raster(const GfxDraw *d)
{
	if (!L.valid || memcmp(&L.pipe, &d->pipe, sizeof(d->pipe))) {
		rs(WL_D3D8_RS_ALPHABLENDENABLE, d->pipe.blend != 0);
		rs(WL_D3D8_RS_SRCBLEND, xb_blend(d->pipe.src));
		rs(WL_D3D8_RS_DESTBLEND, xb_blend(d->pipe.dst));
		rs(WL_D3D8_RS_BLENDOP, xb_blendop(d->pipe.op));
		uint8_t m = d->pipe.write_mask;

		rs(WL_D3D8_RS_COLORWRITEENABLE,
		   ((m & 1) ? 1u << 16 : 0) | ((m & 2) ? 1u << 8 : 0) |
			   ((m & 4) ? 1u : 0) | ((m & 8) ? 1u << 24 : 0));
		L.pipe = d->pipe;
	}
	if (!L.valid || memcmp(&L.depth, &d->depth, sizeof(d->depth))) {
		rs(WL_D3D8_RS_ZENABLE, d->depth.zenable ? 1 : 0);
		rs(WL_D3D8_RS_ZFUNC, xb_cmp(d->depth.zfunc));
		rs(WL_D3D8_RS_ZWRITEENABLE, d->depth.zwrite != 0);
		L.depth = d->depth;
	}
	if (!L.valid || L.cull != d->cull)
		rs(WL_D3D8_RS_CULLMODE, d->cull == 2 ? 0x900u :
					d->cull == 3 ? 0x901u :
						       0u),
			L.cull = d->cull;
	if (!L.valid || L.flat != d->vs.flat)
		rs(WL_D3D8_RS_SHADEMODE, d->vs.flat ? 0x1d00u : 0x1d01u),
			L.flat = d->vs.flat;
	if (!L.valid || L.zbias != d->zbias) {
		rs(WL_D3D8_RS_ZBIAS, (uint32_t)d->zbias);
		L.zbias = d->zbias;
	}
	if (!L.valid || L.alpha_ref != d->u.params[1]) {
		float r = d->u.params[1];

		rs(WL_D3D8_RS_ALPHAREF, (uint32_t)(r < 0   ? 0 :
						   r > 255 ? 255 :
							     r));
		L.alpha_ref = d->u.params[1];
	}
	if (!L.valid || memcmp(L.tfactor, d->u.tfactor, sizeof(L.tfactor)))
		rs(WL_D3D8_RS_TEXTUREFACTOR, argb(d->u.tfactor)),
			memcpy(L.tfactor, d->u.tfactor, sizeof(L.tfactor));
	/*
	 * fog: the table's mode, or the vertex's as the table's (the Xbox has
	 * the one)
	 */
	uint8_t mode = d->vs.rhw		  ? 0 :
		       d->fs.fog && d->fs.fog < 4 ? d->fs.fog :
						    d->vs.fog_vertex;
	float fog[3] = { d->u.params[2], d->u.params[3], d->u.params2[0] };

	if (!L.valid || L.fogmode != mode || L.range_fog != d->vs.range_fog ||
	    memcmp(L.fog, fog, sizeof(fog)) ||
	    memcmp(L.fogcolor, d->u.fogcolor, sizeof(L.fogcolor))) {
		rs(WL_D3D8_RS_FOGENABLE, mode != 0);
		rs(WL_D3D8_RS_FOGTABLEMODE, mode);
		rs(WL_D3D8_RS_RANGEFOGENABLE, d->vs.range_fog != 0);
		rs(WL_D3D8_RS_FOGSTART, fbits(fog[0]));
		rs(WL_D3D8_RS_FOGEND, fbits(fog[1]));
		rs(WL_D3D8_RS_FOGDENSITY, fbits(fog[2]));
		rs(WL_D3D8_RS_FOGCOLOR, argb(d->u.fogcolor));
		L.fogmode = mode;
		L.range_fog = d->vs.range_fog;
		memcpy(L.fog, fog, sizeof(fog));
		memcpy(L.fogcolor, d->u.fogcolor, sizeof(L.fogcolor));
	}
}

static void set_lighting(const GfxDraw *d)
{
	const GfxVsKey *k = &d->vs;
	uint8_t on = k->lighting && !k->rhw;
	uint8_t src[4] = { k->src_diffuse, k->src_specular, k->src_ambient,
			   k->src_emissive };
	if (!L.valid || L.lighting != on || L.normalize != k->normalize ||
	    L.localviewer != k->localviewer || L.specular != k->specular ||
	    memcmp(L.src, src, 4)) {
		rs(WL_D3D8_RS_LIGHTING, on);
		rs(WL_D3D8_RS_NORMALIZENORMALS, k->normalize != 0);
		rs(WL_D3D8_RS_LOCALVIEWER, k->localviewer != 0);
		rs(WL_D3D8_RS_COLORVERTEX, 1);
		rs(WL_D3D8_RS_DIFFUSEMATERIALSOURCE, src[0]);
		rs(WL_D3D8_RS_SPECULARMATERIALSOURCE, src[1]);
		rs(WL_D3D8_RS_AMBIENTMATERIALSOURCE, src[2]);
		rs(WL_D3D8_RS_EMISSIVEMATERIALSOURCE, src[3]);
		L.lighting = on, L.normalize = k->normalize,
		L.localviewer = k->localviewer, L.specular = k->specular;
		memcpy(L.src, src, 4);
	}
	if (!on)
		return;
	const GfxU *u = &d->u;

	if (!L.valid || memcmp(L.ambient, u->ambient, sizeof(L.ambient)))
		rs(WL_D3D8_RS_AMBIENT, argb(u->ambient)),
			memcpy(L.ambient, u->ambient, sizeof(L.ambient));
	if (!L.valid || memcmp(L.mat[0], u->mat_d, 16) ||
	    memcmp(L.mat[1], u->mat_a, 16) || memcmp(L.mat[2], u->mat_s, 16) ||
	    memcmp(L.mat[3], u->mat_e, 16) || L.power != u->params[0]) {
		WlD3d8Material m;

		memcpy(m.diffuse, u->mat_d, 16);
		memcpy(m.ambient, u->mat_a, 16);
		memcpy(m.specular, u->mat_s, 16);
		memcpy(m.emissive, u->mat_e, 16);
		m.power = u->params[0];
		wl_d3d8_set_material(g_dev, &m);
		memcpy(L.mat[0], u->mat_d, 16);
		memcpy(L.mat[1], u->mat_a, 16);
		memcpy(L.mat[2], u->mat_s, 16);
		memcpy(L.mat[3], u->mat_e, 16);
		L.power = u->params[0];
	}
	uint32_t n = k->nlights > GFX_NLIGHTS ? GFX_NLIGHTS : k->nlights;

	for (uint32_t i = 0; i < n; ++i) {
		if (L.valid && (L.lights_on >> i & 1) &&
		    L.light_type[i] == k->light_type[i] &&
		    !memcmp(&L.light[i], &u->light[i], sizeof(L.light[i])))
			continue;
		const GfxLight *g = &u->light[i];
		WlD3d8Light l;

		memset(&l, 0, sizeof(l));
		l.type = k->light_type[i];
		memcpy(l.diffuse, g->diffuse, 16),
			memcpy(l.specular, g->specular, 16),
			memcpy(l.ambient, g->ambient, 16);
		for (int c = 0; c < 3; ++c)
			/* (the packet's points toward the light) */
			l.position[c] = g->pos[c], l.direction[c] = -g->dir[c];
		l.range = g->pos[3];
		l.falloff = g->dir[3];
		l.attenuation0 = g->att[0], l.attenuation1 = g->att[1],
		l.attenuation2 = g->att[2];
		l.theta = 2.0f * acosf(g->spot[0] > 1  ? 1 :
				       g->spot[0] < -1 ? -1 :
							 g->spot[0]);
		l.phi = 2.0f * acosf(g->spot[1] > 1  ? 1 :
				     g->spot[1] < -1 ? -1 :
						       g->spot[1]);
		wl_d3d8_set_light(g_dev, i, &l);
		wl_d3d8_light_enable(g_dev, i, 1);
		L.light[i] = *g;
		L.light_type[i] = k->light_type[i];
		L.lights_on |= 1u << i;
	}
	for (uint32_t i = n; i < GFX_NLIGHTS; ++i)
		if (L.lights_on >> i & 1)
			wl_d3d8_light_enable(g_dev, i, 0),
				L.lights_on &= ~(1u << i);
}

/* --- clears */
void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	if (!g_up || !use_target())
		return;
	if (!g_depth)
		flags &= 1;
	uint32_t f = ((flags & 1) ? 0xF0u : 0) | ((flags & 2) ? 1u : 0) |
		     ((flags & 4) ? 2u : 0);
	if (!f)
		return;
	int32_t vx0 = (int32_t)vp[0], vy0 = (int32_t)vp[1],
		vx1 = (int32_t)(vp[0] + vp[2]), vy1 = (int32_t)(vp[1] + vp[3]);
	int32_t r[16][4];
	uint32_t n = 0, nr = nrects ? nrects : 1;

	for (uint32_t i = 0; i < nr && n < 16; ++i) {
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
	if (trace_now())
		rt_log("[gx] clear: target %s%ux%u flags %x color %08x z %.2f rects %u (%d,%d-%d,%d)\n",
		       g_target == g_bb ? "back " : "", g_target->w,
		       g_target->h, flags, color, z, n, n ? r[0][0] : 0,
		       n ? r[0][1] : 0, n ? r[0][2] : 0, n ? r[0][3] : 0);
}

/* --- draws */
/*
 * the copies of a frame's pre-transformed vertices: each draw's its own until
 * the frame is presented
 */
#define SCRATCH_CHUNK (256u * 1024u)
#define SCRATCH_CHUNKS 16
static uint8_t *g_scratch[SCRATCH_CHUNKS];
static uint32_t g_scratch_chunk, g_scratch_at;

static uint8_t *scratch(uint32_t bytes)
{
	bytes = (bytes + 31) & ~31u;
	if (bytes > SCRATCH_CHUNK)
		return NULL;
	if (g_scratch_at + bytes > SCRATCH_CHUNK) {
		if (g_scratch_chunk + 1 >= SCRATCH_CHUNKS)
			return NULL;
		++g_scratch_chunk;
		g_scratch_at = 0;
	}
	if (!g_scratch[g_scratch_chunk])
		g_scratch[g_scratch_chunk] =
			(uint8_t *)memalign(32, SCRATCH_CHUNK);
	if (!g_scratch[g_scratch_chunk])
		return NULL;
	uint8_t *p = g_scratch[g_scratch_chunk] + g_scratch_at;

	g_scratch_at += bytes;
	return p;
}

/*
 * A layout that is no FVF's (the characters: positions in one stream, the rest
 * in another) as a fixed-function vertex shader with a declaration: the Xbox's
 * D3DVSD tokens (a stream, then its registers by offset, the gaps skipped),
 * made once a layout and kept. NULL: a register or type the device has none
 * for.
 */
#define DECLS 32
static struct {
	uint32_t tokens[40], n;
	WlD3d8VertexShader *vs;
} g_decl[DECLS];
static uint32_t g_ndecl;

static WlD3d8VertexShader *decl_of(const GfxDraw *d)
{
	/* FLOAT1-4, D3DCOLOR, -, SHORT2, SHORT4 */
	static const uint8_t type_of[8] = { 0x12, 0x22, 0x32, 0x42,
					    0x40, 0,	0x25, 0x45 };
	uint32_t tok[40], n = 0;

	for (int st = 0; st < GFX_NSTREAMS; ++st) {
		int any = 0;
		uint32_t at = 0;

		for (;;) {
			/* the stream's next register by offset */
			int best = -1;

			for (int r = 0; r < GFX_NREGS; ++r)
				if (d->vs.el[r].used &&
				    d->vs.el[r].stream == st &&
				    (uint32_t)d->u.offset[r] >= at &&
				    (best < 0 ||
				     d->u.offset[r] < d->u.offset[best]))
					best = r;
			if (best < 0)
				break;
			int reg =
				best == GFX_R_POSITION	  ? 0 :
				best == GFX_R_BLENDWEIGHT ? 1 :
				best == GFX_R_NORMAL	  ? 2 :
				best == GFX_R_DIFFUSE	  ? 3 :
				best == GFX_R_SPECULAR	  ? 4 :
				best >= GFX_R_TEXCOORD0 &&
						best < GFX_R_TEXCOORD0 + 4 ?
							 9 + (best -
							      GFX_R_TEXCOORD0) :
							 -1;
			uint32_t type = d->vs.el[best].type < 8 ?
						type_of[d->vs.el[best].type] :
						0;
			if (reg < 0 || !type || n + 8 > 38)
				return NULL;
			if (!any) {
				tok[n++] = 0x20000000u | (uint32_t)st;
				any = 1;
			}
			for (uint32_t gap = (uint32_t)d->u.offset[best] - at;
			     gap;) {
				uint32_t k = gap > 15 ? 15 : gap;

				if (n > 36)
					return NULL;
				/* bytes skipped */
				tok[n++] = 0x40000000u | 0x18000000u | k << 16;
				gap -= k;
			}
			tok[n++] = 0x40000000u | type << 16 | (uint32_t)reg;
			uint32_t t = d->vs.el[best].type;

			at = (uint32_t)d->u.offset[best] +
			     (t == GFX_FLOAT2 || t == GFX_SHORT4 ? 8u :
			      t == GFX_FLOAT3			 ? 12u :
			      t == GFX_FLOAT4			 ? 16u :
								   4u);
		}
	}
	tok[n++] = 0xFFFFFFFFu;
	for (uint32_t i = 0; i < g_ndecl; ++i)
		if (g_decl[i].n == n && !memcmp(g_decl[i].tokens, tok, n * 4))
			return g_decl[i].vs;
	if (g_ndecl == DECLS)
		return NULL;
	WlD3d8VertexShader *vs = NULL;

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

/*
 * FFXI_GX_UP=1: every FVF draw by a user pointer, as before the static buffers
 * were drawn as streams
 */
static int getenv_cached_up(void)
{
	static int up = -1;

	if (up < 0)
		up = env_on("FFXI_GX_UP");
	return up;
}

static uint32_t ll_hash(uint32_t h, const void *p, size_t b)
{
	for (size_t q = 0; q < b; ++q)
		h = (h ^ ((const uint8_t *)p)[q]) * 16777619u;
	return h;
}

/*
 * FFXI_GX_LIGHTLOG=<frame>[,<n>]: from frame <frame>, each distinct set of a
 * lit draw's lights, material, sources, NORMALIZENORMALS and ambient logged
 * once ('[gx] lights #k'), at most <n> (64) of them: each light's type (1
 * point, 2 spot, 3 directional), Ld, La, range and attenuation a0 a1 a2, and
 * the device's reason its processor lit that draw (xiwl's wl_d3d8_ff_last_why:
 * gx for GX's lights)
 */
static void light_log(const GfxDraw *d, uint32_t n)
{
	static long from = -2, most = 64, logged;
	static uint32_t seen[256];

	if (from == -2) {
		const char *e = getenv("FFXI_GX_LIGHTLOG");

		from = e ? strtol(e, (char **)&e, 10) : -1;
		if (e && *e == ',')
			most = strtol(e + 1, NULL, 10);
	}
	if (from < 0 || (long)g_frames_total < from || logged >= most ||
	    logged >= 256)
		return;
	const GfxVsKey *k = &d->vs;
	const GfxU *u = &d->u;
	uint32_t nl = k->nlights > GFX_NLIGHTS ? GFX_NLIGHTS : k->nlights,
		 h = 2166136261u;
	h = ll_hash(h, &k->normalize, 1);
	h = ll_hash(h, &k->src_diffuse, 4);
	h = ll_hash(h, &nl, sizeof(nl));
	h = ll_hash(h, k->light_type, nl);
	h = ll_hash(h, u->mat_d, 64);
	h = ll_hash(h, u->ambient, 16);
	for (uint32_t i = 0; i < nl; ++i) {
		h = ll_hash(h, u->light[i].diffuse, 16);
		h = ll_hash(h, u->light[i].ambient, 16);
		h = ll_hash(h, &u->light[i].pos[3], 4);
		h = ll_hash(h, u->light[i].att, 12);
	}
	for (long i = 0; i < logged; ++i)
		if (seen[i] == h)
			return;
	seen[logged++] = h;
	char line[1400];
	int at = snprintf(
		line, sizeof(line),
		"[gx] lights #%ld frame %llu: %s; %u vertices, %u lights, normalize %u, ambient (%.3f %.3f %.3f), sources d%u s%u a%u e%u, material d(%.3f %.3f %.3f %.3f) a(%.3f %.3f %.3f) e(%.3f %.3f %.3f)",
		logged - 1, (unsigned long long)g_frames_total,
		wl_d3d8_ff_why_name(wl_d3d8_ff_last_why(g_dev)), n, nl,
		k->normalize, u->ambient[0], u->ambient[1], u->ambient[2],
		k->src_diffuse, k->src_specular, k->src_ambient,
		k->src_emissive, u->mat_d[0], u->mat_d[1], u->mat_d[2],
		u->mat_d[3], u->mat_a[0], u->mat_a[1], u->mat_a[2], u->mat_e[0],
		u->mat_e[1], u->mat_e[2]);
	for (uint32_t i = 0; i < nl && at > 0 && at < (int)sizeof(line); ++i) {
		const GfxLight *g = &u->light[i];

		at += snprintf(
			line + at, sizeof(line) - (size_t)at,
			"; %u: Ld(%.3f %.3f %.3f) La(%.3f %.3f %.3f) range %.2f att %.4g %.4g %.4g",
			k->light_type[i], g->diffuse[0], g->diffuse[1],
			g->diffuse[2], g->ambient[0], g->ambient[1],
			g->ambient[2], g->pos[3], g->att[0], g->att[1],
			g->att[2]);
	}
	rt_log("%s\n", line);
}

/*
 * --- the characters' own arrays (FFXI_GX_CHARS=1)
 *
 * A packet whose vertices are the host's skinned arrays (GfxDraw.native).
 * The state is set as for any draw, then the device's external draw reads the
 * arrays by index through a display list kept per (mesh, first index, count,
 * primitive), or gathers each vertex. A draw the device refuses (lights it
 * cannot do on GX) is drawn from a copy of the vertices instead. Lists are
 * freed once GX is past the last frame that called them; a slot keeps one per
 * layout (the scene and its shadow).
 */
/*
 * The lists' memory: MEM2's zone-lists arena first (arenas_wii.h), the heap
 * when it has no room
 */
#pragma weak xi_arena_alloc
#pragma weak xi_arena_free

static void *list_mem(uint32_t bytes)
{
	void *p = xi_arena_alloc ? xi_arena_alloc(XI_ARENA_ZONE, bytes) : NULL;

	return p ? p : memalign(32, bytes);
}

static void list_mem_free(void *p)
{
	if (!(xi_arena_free && xi_arena_free(p)))
		free(p);
}

struct NativeList {
	WlGxDirectList gl;
	void *mem;
	uint32_t bytes, gx_frame;
	struct NativeList *next; /* (pending: the list released) */
	struct NativeList *alt; /* the slot's list under another layout */
	/* a zone draw's (host/gxzone.c: its bytes counted in g_zst) */
	uint8_t zone;
};
/* released, GX perhaps reading them still */
static struct NativeList *g_nl_pending;
static struct {
	uint64_t draws, indices, fallback, nothing, lists_made, list_calls,
		sent, list_kb, list_bytes, released, freed;
	uint64_t no_scratch, no_memory, bad_index, commits, commit_kb,
		idx_bytes;
	uint64_t why[WL_D3D8_EXT_WHY_COUNT];
} g_nst;
static int g_native_gather = -1;
static const uint32_t *g_native_last_pos;
#include "gfx_gx_zone.h"
static struct GxZoneStats g_zst;
/*
 * stage Z3: FFXI_GX_ZONE3=1 arms it with Z1 (FFXI_GX_ZONE=1) and Z2
 * (FFXI_GX_WORLD=1), off by default; FFXI_GX_ZONE3_DRY=N the dry check of one
 * run in N (1: every run; arms it too); FFXI_GX_ZONE3_LOG=1 a [gxzone3] line
 * every 2 s and one at each FFXI_LEVER_AB window's end (also with
 * FFXI_GX_LOG=1); the lever gxzone3 (host/levers.inc) pauses it (0) or brings
 * it back (1). zone_draw's draws and time (its state set, the run or begin, the
 * list), by the lever's state, for those lines (g_z3c: gfx_gx_zone.h's clock).
 */
static struct GxZone3Stats g_z3st;
static struct GxZone3Clock g_z3c;
static int g_z3_armed = -1, g_z3_on, g_z3_log;
static unsigned int g_z3_dry;

static int zone3_env(const char *k)
{
	const char *v = getenv(k);

	return v && *v && *v != '0';
}

static void zone3_arm(void)
{
	if (g_z3_armed >= 0)
		return;
	const char *dry = getenv("FFXI_GX_ZONE3_DRY");
	const long every =
		zone3_env("FFXI_GX_ZONE3_DRY") ? strtol(dry, NULL, 10) : 0;
	g_z3_dry = every > 0 ? (unsigned int)every : 0;
	const int asked = g_z3_dry || zone3_env("FFXI_GX_ZONE3");
	const int z1 = zone3_env("FFXI_GX_ZONE"),
		  z2 = zone3_env("FFXI_GX_WORLD");
	g_z3_armed = asked && z1 && z2;
	g_z3_on = g_z3_armed;
	g_z3_log = zone3_env("FFXI_GX_ZONE3_LOG");
	/* (off: begin keeps no record, its cost as before Z3) */
	wl_d3d8_external_again_enable(g_z3_armed && g_z3_on);
	if (asked) {
		char how[160];

		if (!g_z3_armed)
			snprintf(
				how, sizeof(how),
				"not armed: it needs FFXI_GX_ZONE=1 (Z1's lists) and FFXI_GX_WORLD=1 (Z2)");
		else if (g_z3_dry)
			snprintf(
				how, sizeof(how),
				"on, the dry check of one run in %u (%s)",
				g_z3_dry,
				g_z3_dry == 1 ?
					"each compared with begin's draw of the same" :
					"the runs between run as without it");
		else
			snprintf(how, sizeof(how), "on");
		rt_log("[gxzone3] stage Z3 (the zone's run: a draw like the one before but its world sends the matrices alone) %s%s\n",
		       how,
		       g_z3_armed ?
			       " (FFXI_GX_ZONE3, FFXI_GX_ZONE3_DRY=N, FFXI_GX_ZONE3_LOG; the gxzone3 lever)" :
			       "");
	}
}

/*
 * the lever lightcache (host/levers.inc): the device's lamps kept
 * (xbox/d3d8/device/light.c); the dry check by FFXI_LIGHTCACHE_DRY=1
 */
static void lightcache_extra(uint64_t out[3])
{
	wl_d3d8_lightcache_stats(out);
}
void gfx_gx_lightcache_set(int on)
{
	const char *dry = getenv("FFXI_LIGHTCACHE_DRY");

	wl_d3d8_set_lightcache(on != 0, dry && *dry == '1');
	d3d8_lightcache_extra = lightcache_extra;
}

/* the lever gxzone3 (host/levers.inc): -1 not armed at boot */
int gfx_gx_zone3_set(int on)
{
	zone3_arm();
	if (!g_z3_armed)
		return -1;
	g_z3_on = on != 0;
	wl_d3d8_external_again_enable(g_z3_on != 0);
	return 0;
}
int gfx_gx_zone3_get(void)
{
	zone3_arm();
	return g_z3_armed && g_z3_on;
}

/*
 * stage Z4: FFXI_GX_ZONE4=1 (2: the same on the host and the console: level 2's
 * display lists of the record are not built) arms it with Z1 (FFXI_GX_ZONE=1)
 * and Z2 (FFXI_GX_WORLD=1), off by default; FFXI_GX_ZONE4_DRY=N the dry check
 * of one hit in N (1: every hit; arms it too); FFXI_GX_ZONE4_LOG=1 a [gxzone4]
 * line every 2 s and one at each FFXI_LEVER_AB window's end (also with
 * FFXI_GX_LOG=1); FFXI_GX_ZONE4_KB (512) the records' bytes,
 * FFXI_GX_ZONE4_BUILD (48) the records made a frame; the lever gxzone4 pauses
 * it (0: the records kept, none used) or brings it back (1). zone_draw's draws
 * and time by the lever's state (g_z4c) for those lines.
 */
#include "gfx_gx_zone4.h"
#include "gfx_gx_zpkt.h"
#include "gfx_gx_cpkt.h"
/*
 * The characters' packet runtime, armed by default (FFXI_GX_CPKT=0 turns it
 * off; the lever cpkt pauses it). Character groups are captured as Z4 records
 * in their own store and replayed by the runtime. FFXI_GX_CPKT_DRY=N checks
 * one hit in N; _LOG prints the [cpkt] line; _KB, _BUILD (24), _SETS (128) and
 * _AGE (256 frames) are its caps. Its tables come from idle MEM1 arena memory
 * (FFXI_GX_CPKT_MEM1=0: the heap); records and lists from the heap.
 */
static struct GxCpkt *g_cpk;
static int g_cpk_armed = -1, g_cpk_log;
static int g_cpk_mem1_on = 1;
/* (bytes the tables took from MEM1; asked of it but not there: the heap's) */
static uint64_t g_cpk_mem1, g_cpk_mem1_short;
static void *cpkt_mem(size_t bytes)
{
	if (g_cpk_mem1_on) {
		/* (128 KB left for libogc's sbrk, were it still in MEM1) */
		void *p = xi_mem1_take((uint32_t)bytes, 128u << 10);

		if (p)
			return g_cpk_mem1 += bytes, p;
		g_cpk_mem1_short += bytes;
	}
	(void)bytes;
	return NULL;
}
static void cpkt_arm_env(void);
/*
 * (host/gxchars.c: the walk's own clock for the [cpkt] line, since its last
 * call; weak, for a build without stage B)
 */
extern void gxchars_cpkt_clock(double *walk_us, double *mesh_us,
			       uint64_t *groups) __attribute__((weak));
static struct Zone4 g_z4;
static struct GxZone4Clock g_z4c;
static int g_z4_armed = -1, g_z4_on, g_z4_log;
static unsigned int g_z4_dry;
/*
 * FFXI_GX_ZONE4RAW=1: a Z4 record's state kept as a raw GX display list made
 * from the FIFO bytes of its capture draw, called in place of the record's
 * setters at a hit (wl_d3d8_z4raw_*; the console alone: the host has no FIFO to
 * read). FFXI_GX_ZONE4RAW_DRY=N the dry check of one hit in N (arms it, and the
 * GX recorder at boot): the register files after the raw run and after begin's
 * draw of the same compared, over every register a zone primitive reads;
 * FFXI_GX_ZONE4RAW_LOG=1 a [gxzone4raw] line every 2 s and at each
 * FFXI_LEVER_AB window's end. The lever gxzone4raw (bit 0 raw lists, bit 1 the
 * hoist above d3d8_host_draw; 0 the setters, level 1).
 */
static int g_z4r_armed, g_z4r_on, g_z4r_log;
struct GxZ4RawClock {
	/* (by the lever's state: [0] level 1, [1] raw lists) */
	uint64_t ns[2], draws[2], runs[2], frames[2];
	/* (the run alone, state and list call: by what it did) */
	uint64_t run_ns[2], run_n[2];
};
static struct GxZ4RawClock g_z4rc;
static uint32_t g_z4_epoch; /* (the switches' count: in every key) */
static struct Z4SIndex *g_z4s;
static int g_z4h_armed, g_z4h_on;
static const struct D3d8Z4Fns g_z4h_fns;
/*
 * the packet runtime under the ways: FFXI_GX_ZPKT=2 arms it (with the hoist,
 * FFXI_GX_ZONE4RAW 2 or 3), the records' raw lists split into program and map
 * lists (FFXI_GX_ZPKT_LIST_KB, 256 on the Wii, 128 elsewhere), the lever zpkt 1
 * or 2 (the runtime); FFXI_GX_ZPKT_DRY=N its dry check one hit in N;
 * FFXI_GX_ZPKT_LOG=1 the [zpkt] line
 */
static struct {
	int armed, log;
	/*
	 * the lever zpktx's bits (FFXI_GX_ZPKTX): 1 the lamps kept, 2 none
	 * bound, 4 the processor-lit draws, 8 the light sets made at the run,
	 * 16 the body's setters deferred
	 */
	uint32_t ext;
	/*
	 * the kept colours' cap (FFXI_GX_ZPKT_LIT_KB, 128) and their dry check
	 * (FFXI_GX_ZPKT_DRY's N)
	 */
	uint32_t lit_cap, lit_dry;
	/*
	 * (zpktfast) the lever's value (FFXI_GX_ZPKT_FAST; 1 on the Wii): any
	 * odd value every item, else a bit each: 2 the lamps, 4 the lights'
	 * copy, 8 the heads by their number, 16 the values held, 32 the scene's
	 * step once, 64 the front's gates held
	 */
	uint32_t fast;
	/* the pass the device was last given its view and transforms for */
	uint32_t pass;
	int pass_ok;
	/*
	 * the light set's key, made again where the lights' generation or the
	 * record's vertex key's lighting fields moved
	 */
	uint32_t ls_lgen;
	uint8_t ls_flags[8 + GFX_NLIGHTS];
	uint64_t ls_key;
	int ls_ok;
	/*
	 * (the dry check's: its draw's register file and its compare's counts,
	 * the heap's, made when the dry check is armed)
	 */
	struct ZpktDry {
		WlGxRegs regs;
		struct GxZone4Stats st;
	} *dry;
	uint64_t dry_unread, lskeys;
	struct GxZpktStats st;
	/*
	 * (the [zpkt] line's window start, the heap's: made at its first line)
	 */
	struct ZpktLog {
		struct D3d8PktFront f0;
		WlD3d8PktStats p0;
		uint64_t k0;
		uint64_t tried0, hits0, z4ext0;
		WlD3d8LitKeepStats lk0;
		uint64_t df0[3];
		uint64_t de0;
		/*
		 * (zpktfast 8: the heads given by their number, held in the
		 * packet, from the record)
		 */
		uint64_t hg0, hk0, hn0;
	} *lg;
} g_zpkt;
/*
 * the lever's bits given to the device and the front (the kept colours made or
 * freed with bit 4)
 */
static void zpktx_apply(void)
{
	wl_d3d8_z4_ext(g_zpkt.ext);
	d3d8_zone4_pktx_set(g_zpkt.ext);
	wl_d3d8_set_litkeep((g_zpkt.ext & 4u) != 0, g_zpkt.lit_cap,
			    g_zpkt.lit_dry);
}
/*
 * the lever's value to its parts: any odd value every item (126:
 * z4_zpktfast_items); 2 the lamps (the passes numbered by their content,
 * d3d8.c; an instance's set found by the sets' index and made in one light
 * step, the device's), 4 the lights' copy left in the hoist's packet where it
 * holds it (d3d8.c); 8 the records' heads by their number (here: z4h_way_find);
 * 16 the draw's own values held by their words, the Z1 entry's packet filled in
 * its own fields (d3d8.c); 32 the scene's step once a hit, the sun's directions
 * by their words (d3d8.c); 64 the front's gates held for the segment (d3d8.c)
 */
static struct {
	int on;
	/*
	 * (the heap's, made at the first use; NULL with dead: no memory, every
	 * head copied from its record)
	 */
	struct Z4Heads *t;
	int dead;
	/*
	 * the partial packet whose head is the table's (but for the lights'
	 * count and kinds)
	 */
	struct Z4HeadHeld held;
	uint32_t dry_tick;
	/*
	 * (the struct Zone4's flushes the table was last emptied at:
	 * z4_heads_sync)
	 */
	uint32_t flushes;
	uint64_t given, kept, none, dry, dry_different, emptied;
} g_zhead;
static void zpktfast_apply(void)
{
	const uint32_t v = z4_zpktfast_items(g_zpkt.fast);

	d3d8_zone4_pkt_fast(((v & 2u) ? 1u : 0u) | ((v & 4u) ? 2u : 0u) |
			    ((v & 16u) ? 4u : 0u) | ((v & 32u) ? 8u : 0u) |
			    ((v & 64u) ? 16u : 0u));
	wl_d3d8_pkt_fast((v & 2u) ? 1u : 0u);
	g_zhead.on = (v & 8u) != 0;
	/* (the next hit copies the head in, whatever the packet holds) */
	g_zhead.held.pkt = NULL;
}
/*
 * FFXI_GX_ZONE4_KEY=1 leaves out of the key the values the draw's state does
 * not read (fog values with no fog, the alpha reference with no alpha test, the
 * texture factor no stage uses) and holds the captures under a MEM2 floor
 * (FFXI_GX_ZONE4_FLOOR_KB, 1024); FFXI_GX_ZONE4_CHURN=1 logs, per field, how
 * the key of a draw of an entry differs from that entry's last miss. Both off
 * by default
 */
static int g_z4_neg = -1;
/* (g_z4_key and g_z4_fogkey: gfx_gx_zone4.h's, with the key) */
static int g_z4_churn = -1;
/*
 * the fog's values, its colour and the texture factor are not in the key; the
 * draw sends them with the run (gfx_gx_zone4.h's Z4Per, as the matrices and
 * lights are sent), so that a record is reused as the fog moves.
 * FFXI_GX_ZONE4_FOGKEY=1: the key as before (the values in it, a record a miss
 * where one changes), for an A/B. Draws with a shader's program keep them in
 * the key either way
 */

static uint32_t g_z4_floor_kb = 1024;
static void zone4_hook_drop(const void *entry)
{
	zone4_forget_owner(&g_z4, entry);
}
/*
 * (host/gxzone_core.c's: the zone's entries told to Z4 as they are dropped;
 * weak, for a build without the zone's cache)
 */
extern void (*gxz_drop_hook)(const void *entry) __attribute__((weak));
/* the other zone draws are the guest's DrawPrimitive wrapper's */
static int gxworld_body(void)
{
	return &gxworld_in_body != NULL && gxworld_in_body;
}

static int zone4_env(const char *k)
{
	const char *v = getenv(k);

	return v && *v && *v != '0';
}
/* Z1, Z2 and Z4 are on by default; =0 turns each off. */
static int zone4_env_on(const char *k)
{
	const char *v = getenv(k);

	if (v && *v)
		return *v != '0';
	return 1;
}

/* the runtime's items (FFXI_GX_ZPKTX) and its fast path (FFXI_GX_ZPKT_FAST) */
static void zpkt_items_env(long pdry)
{
	const char *xb = getenv("FFXI_GX_ZPKTX");
	const char *lk = getenv("FFXI_GX_ZPKT_LIT_KB");
	const char *fb = getenv("FFXI_GX_ZPKT_FAST");
	uint32_t fv;

	/*
	 * 11 by default: the lamps, none bound, and the sets made at the run.
	 * 4 and 16 gained nothing.
	 */
	g_zpkt.ext = xb && *xb ? (uint32_t)strtoul(xb, NULL, 0) & 31u : 11u;
	g_zpkt.lit_cap = (lk && atoi(lk) > 0 ? (uint32_t)atoi(lk) : 128u) << 10;
	g_zpkt.lit_dry = pdry > 0 ? (uint32_t)pdry : 0u;
	zpktx_apply();
	/* the bits at boot: 1 (every item) by default, 0 off */
	g_zpkt.fast = fb && *fb ? (uint32_t)strtoul(fb, NULL, 0) & 127u : 1u;
	zpktfast_apply();
	if (!g_zpkt.fast)
		return;
	fv = z4_zpktfast_items(g_zpkt.fast);
	rt_log("[zpktfast] the zone's hit made straight (zpktfast %u):%s%s%s%s%s%s\n",
	       (unsigned int)g_zpkt.fast,
	       (fv & 2u) ?
		       " the passes numbered by their content, an instance's light set found by the sets' index and made in one light step;" :
		       "",
	       (fv & 4u) ?
		       " the lights' copy left in the packet where it holds it;" :
		       "",
	       (fv & 8u) ? " (8) the records' heads by their number;" : "",
	       (fv & 16u) ?
		       " (16) the draw's own values held by their words, the Z1 entry's packet in its own fields;" :
		       "",
	       (fv & 32u) ?
		       " (32) the scene's step once a hit, the sun's directions by their words;" :
		       "",
	       (fv & 64u) ? " (64) the front's gates held for the segment;" :
			    "");
}

/* the packet runtime: records' raw lists split into program and map lists */
static void zpkt_arm(void)
{
	const char *lk = getenv("FFXI_GX_ZPKT_LIST_KB");
	const char *pd = getenv("FFXI_GX_ZPKT_DRY");
	const long pdry = zone4_env("FFXI_GX_ZPKT_DRY") ? strtol(pd, NULL, 10) :
							  0;
	const uint32_t lkb = lk && atoi(lk) > 0 ? (uint32_t)atoi(lk) : 256u;

	g_zpkt.armed = 1;
	g_zpkt.log = zone4_env("FFXI_GX_ZPKT_LOG");
	zpkt_items_env(pdry);
	wl_d3d8_z4raw_split(true, lkb << 10, pdry > 0);
	/* the runtime's dry draws are Z4's dry check's too */
	if (pdry > 0)
		wl_d3d8_z4_dry(1);
	d3d8_zone4_pkt_arm(1, pdry > 0 ? (uint32_t)pdry : 0u);
	rt_log("[zpkt] the packet runtime armed: a way's record drawn in segments, its program and map lists called where it is not the record GX holds, the instance's matrices once an instance, the light set, fog and texture factor where they moved; the lists' store %u KB%s (FFXI_GX_ZPKT_DRY=N, _LOG, _LIST_KB; the zpkt lever, 1 slice 1's run, 2 the runtime)\n",
	       lkb, pdry > 0 ? ", the dry check on" : "");
}

static void zone4_arm_env(void)
{
	if (g_z4_armed >= 0)
		return;
	const char *dry = getenv("FFXI_GX_ZONE4_DRY");
	const long every =
		zone4_env("FFXI_GX_ZONE4_DRY") ? strtol(dry, NULL, 10) : 0;
	const char *rdry = getenv("FFXI_GX_ZONE4RAW_DRY");
	const long revery =
		zone4_env("FFXI_GX_ZONE4RAW_DRY") ? strtol(rdry, NULL, 10) : 0;
	g_z4_dry = every > 0  ? (unsigned int)every :
		   revery > 0 ? (unsigned int)revery :
				0;
	const int asked = g_z4_dry || zone4_env_on("FFXI_GX_ZONE4");
	const int z1 = zone4_env_on("FFXI_GX_ZONE"),
		  z2 = zone4_env_on("FFXI_GX_WORLD");
	g_z4_armed = asked && z1 && z2;
	g_z4_on = g_z4_armed;
	g_z4_log = zone4_env("FFXI_GX_ZONE4_LOG");
	if (g_z4_key < 0)
		g_z4_key = zone4_env("FFXI_GX_ZONE4_KEY");
	if (g_z4_churn < 0)
		g_z4_churn = zone4_env("FFXI_GX_ZONE4_CHURN");
	if (g_z4_neg < 0) {
		const char *nv = getenv("FFXI_GX_ZONE4_NEG");

		g_z4_neg = zone4_env_on("FFXI_GX_ZONE4_NEG");
		if (g_z4_neg && nv && *nv == '2')
			g_z4_neg = 2;
		if (g_z4_neg && !(nv && *nv))
			g_z4_neg = 2;
	}
	if (g_z4_fogkey < 0)
		g_z4_fogkey = zone4_env("FFXI_GX_ZONE4_FOGKEY");
	if (g_z4_armed) {
		const char *kb = getenv("FFXI_GX_ZONE4_KB");
		const char *bd = getenv("FFXI_GX_ZONE4_BUILD");

		zone4_init(&g_z4,
			   (kb && atoi(kb) > 0 ? (uint32_t)atoi(kb) : 512u)
				   << 10,
			   bd && atoi(bd) > 0 ? (uint32_t)atoi(bd) : 48u);
		g_z4.neg_on = g_z4_neg > 0 ? g_z4_neg : 0;
		g_z4.zp = d3d8_zone4_handles();
		{
			const char *fl = getenv("FFXI_GX_ZONE4_FLOOR_KB");

			if (fl && *fl && atoi(fl) >= 0)
				g_z4_floor_kb = (uint32_t)atoi(fl);
			g_z4.room = heap_room_now;
			g_z4.floor_bytes = g_z4_key > 0 ? g_z4_floor_kb << 10 :
							  0;
		}
		wl_d3d8_z4_enable(1);
		wl_d3d8_z4_dry(g_z4_dry != 0);
		/*
		 * (FFXI_GX_ZONE4RAW=N: bit 0 raw lists, bit 1 the hoist; a dry
		 * check alone is bit 0's as before, and the hoist's too when
		 * bit 1)
		 */
		const char *rv = getenv("FFXI_GX_ZONE4RAW");
		int rbits = zone4_env("FFXI_GX_ZONE4RAW") ? atoi(rv) : 0;

		if (zone4_env("FFXI_GX_ZONE4RAW") && rbits <= 0)
			rbits = 1;
		/*
		 * the Wii's default since: 2, the hoist with the records found
		 * by the game's own model; FFXI_GX_ZONE4RAW=0 turns it off, 1
		 * raw lists alone, 3 both
		 */
		if (!(rv && *rv) && !revery)
			rbits = 3;
		if (!rbits && revery > 0)
			rbits = 1;
		g_z4r_log = zone4_env("FFXI_GX_ZONE4RAW_LOG");
		if (rbits & 2) {
			/*
			 * the record found by the game's own model (ways),
			 * FFXI_GX_ZPKT=0: by the hoist's S-key and its index,
			 * as before (the reference the ways are compared with)
			 */
			const char *zk = getenv("FFXI_GX_ZPKT");
			/*
			 * 2 by default, the packet runtime; 1 the plain run,
			 * 0 the S-key
			 */
			if (!(zk && *zk))
				zk = "2";
			const int ways = !(zk && *zk && atoi(zk) == 0);

			if (!ways && !g_z4s)
				g_z4s = (struct Z4SIndex *)calloc(
					1, sizeof(*g_z4s));
			if ((ways || g_z4s) && !(g_z4_fogkey > 0)) {
				g_z4h_armed = g_z4h_on = 1;
				d3d8_zone4_ways_set(ways);
				d3d8_zone4_hoist_hook(
					&g_z4h_fns, g_z4_dry,
					g_z4_log || g_z4r_log ||
						zone4_env("FFXI_GX_ZPKT_LOG"));
				d3d8_zone4_hoist_set(1);
				if (ways && zk && *zk && atoi(zk) >= 2)
					zpkt_arm();
				rt_log("[gxzone4raw] the hoist armed: a zone submesh draw whose record is known is drawn before d3d8_host_draw (%s, no packet built)%s (FFXI_GX_ZONE4RAW_DRY=N, _LOG; the gxzone4raw lever, value 2)\n",
				       ways ? "its record found by the game's own model: a way for each submesh, the read set's id, no S-key" :
					      "the S-key of the device's state (FFXI_GX_ZPKT=0)",
				       g_z4_dry ?
					       ", the dry check on (one hit in N goes the whole path and is compared)" :
					       "");
			} else
				rt_log("[gxzone4raw] the hoist not armed: %s\n",
				       g_z4_fogkey > 0 ?
					       "FFXI_GX_ZONE4_FOGKEY=1 keeps the fog's values in the key" :
					       "no room");
		}
		if (rbits & 1) {
			if (!wl_gx_direct_raw_available())
				rt_log("[gxzone4raw] not armed: raw lists are the console's (they are made from the FIFO's bytes); the records' setters run here\n");
			else {
				g_z4r_armed = g_z4r_on = g_z4.raw = 1;
				wl_d3d8_z4raw_arm(1);
				wl_d3d8_z4raw_use(1);
				rt_log("[gxzone4raw] armed: a record's state kept as a raw GX display list from its capture draw's FIFO bytes, called at a hit%s (FFXI_GX_ZONE4RAW_DRY=N, _LOG; the gxzone4raw lever)\n",
				       revery > 0 ?
					       ", the dry check on (the register files compared)" :
					       "");
			}
		}
		if (g_zpkt.armed && !g_z4r_armed)
			rt_log("[zpkt] no program or map lists without raw lists (FFXI_GX_ZONE4RAW=3 has them, 2 not; and the console's FIFO): every hit is slice 1's run, the [zpkt] line's \"slice 1's run (no lists)\"\n");
		if (&gxz_drop_hook)
			gxz_drop_hook = zone4_hook_drop;
	}
	if (asked) {
		char how[200];

		if (!g_z4_armed)
			snprintf(
				how, sizeof(how),
				"not armed: it needs FFXI_GX_ZONE=1 (Z1's lists) and FFXI_GX_WORLD=1 (Z2)");
		else if (g_z4_dry)
			snprintf(
				how, sizeof(how),
				"on, the dry check of one hit in %u (%s)",
				g_z4_dry,
				g_z4_dry == 1 ?
					"each compared with begin's draw of the same" :
					"the hits between run as without it");
		else
			snprintf(how, sizeof(how), "on");
		rt_log("[gxzone4] stage Z4 (the zone draw as a list call: a record of the draw's state replayed, its matrices, lights and list the draw's) %s%s%s\n",
		       how,
		       g_z4_armed ?
			       (g_z4_fogkey > 0 ?
					"; the fog's values and colour and the texture factor IN the key (FFXI_GX_ZONE4_FOGKEY=1)" :
					"; the fog's values and colour and the texture factor sent with each run (FFXI_GX_ZONE4_FOGKEY=1: in the key)") :
			       "",
		       g_z4_armed ?
			       " (FFXI_GX_ZONE4, FFXI_GX_ZONE4_DRY=N, _KB, _BUILD, _LOG; the gxzone4 lever)" :
			       "");
	}
}

/* the lever gxzone4 (host/levers.inc): -1 not armed at boot */
int gfx_gx_zone4_set(int on)
{
	zone4_arm_env();
	if (!g_z4_armed)
		return -1;
	g_z4_on = on != 0;
	g_z4.paused = !g_z4_on;
	wl_d3d8_z4_enable(g_z4_on != 0);
	return 0;
}
int gfx_gx_zone4_get(void)
{
	zone4_arm_env();
	return g_z4_armed && g_z4_on;
}

/*
 * the lever gxzone4raw (host/levers.inc): bit 0 a hit calls its record's raw
 * list (0 its setters replayed: level 1), bit 1 the hoist (a hit drawn before
 * d3d8_host_draw; 0 the whole path as before); a bit not armed at boot is left
 * as it is; -1 neither armed at boot, -2 a value out of 0..3
 */
int gfx_gx_zone4raw_set(int v)
{
	zone4_arm_env();
	if (!g_z4r_armed && !g_z4h_armed)
		return -1;
	if (v < 0 || v > 3)
		return -2;
	if (g_z4r_armed) {
		g_z4r_on = v & 1;
		wl_d3d8_z4raw_use((v & 1) != 0);
	}
	if (g_z4h_armed) {
		g_z4h_on = (v & 2) != 0;
		d3d8_zone4_hoist_set(g_z4h_on);
	}
	return 0;
}
/* the lever zpkt (host/levers.inc): -1 not armed at boot (FFXI_GX_ZPKT=2) */
int gfx_gx_zpkt_set(int v)
{
	zone4_arm_env();
	if (!g_zpkt.armed)
		return -1;
	wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_ENTRY);
	return d3d8_zone4_pkt_set(v);
}
int gfx_gx_zpkt_get(void)
{
	zone4_arm_env();
	return g_zpkt.armed ? d3d8_zone4_pkt_get() : 0;
}
/*
 * the lever zpktx (host/levers.inc): the bits of its items, each off by
 * default; -1 the runtime not armed at boot (FFXI_GX_ZPKT=2), -2 a value past
 * the five bits. The records are kept across a switch: a record of a kind whose
 * bit is off is refused at a run (the whole path draws it, as before the item)
 */
int gfx_gx_zpktx_set(int v)
{
	zone4_arm_env();
	if (!g_zpkt.armed)
		return -1;
	if (v < 0 || v > 31)
		return -2;
	wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_ENTRY);
	g_zpkt.ext = (uint32_t)v;
	zpktx_apply();
	return 0;
}
int gfx_gx_zpktx_get(void)
{
	zone4_arm_env();
	return g_zpkt.armed ? (int)g_zpkt.ext : 0;
}
/*
 * (zpktfast) the lever zpktfast (host/levers.inc): 0 off, 1 every item, else a
 * bit each (2 the lamps, 4 the lights' copy, 8 the heads by their number, 16
 * the values held, 32 the scene's step once, 64 the front's gates held); -1 the
 * runtime not armed at boot, -2 a value past the bits. Nothing is flushed:
 * every item is exact under either value (the sets the device keeps are their
 * key's in every field, the passes' numbers stand for their content)
 */
int gfx_gx_zpktfast_set(int v)
{
	zone4_arm_env();
	if (!g_zpkt.armed)
		return -1;
	if (v < 0 || v > 127)
		return -2;
	wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_ENTRY);
	g_zpkt.fast = (uint32_t)v;
	zpktfast_apply();
	return 0;
}
int gfx_gx_zpktfast_get(void)
{
	zone4_arm_env();
	return g_zpkt.armed ? (int)g_zpkt.fast : 0;
}

int gfx_gx_zone4raw_get(void)
{
	zone4_arm_env();
	return (g_z4r_armed > 0 && g_z4r_on ? 1 : 0) |
	       (g_z4h_armed > 0 && g_z4h_on ? 2 : 0);
}

/*
 * a switch moved (a lever set, a step taken): every record given up and the
 * epoch in the key moved, the records of before being a state that was another
 * switch's
 */
void gfx_gx_zone4_flush(void)
{
	g_z4_epoch++;
	if (g_cpk)
		cpkt_flush(g_cpk);
	if (g_z4_armed > 0) {
		zone4_flush(&g_z4);
		zone4_neg_clear(&g_z4);
	}
}

/*
 * the lever z4neg: a key whose capture was not kept for the draw's own state is
 * not armed again for 32 frames; 2 also the churn slots (a draw outside the
 * zone's body whose key is new at each miss); -1 not armed at boot. The table
 * is emptied at each set
 */
int gfx_gx_zone4_neg_set(int on)
{
	zone4_arm_env();
	if (!g_z4_armed)
		return -1;
	g_z4_neg = on <= 0 ? 0 : on >= 2 ? 2 : 1;
	g_z4.neg_on = g_z4_neg;
	zone4_neg_clear(&g_z4);
	return 0;
}
int gfx_gx_zone4_neg_get(void)
{
	zone4_arm_env();
	return g_z4_armed > 0 && g_z4_neg > 0 ? g_z4_neg : 0;
}

/*
 * the lever z4key (host/levers.inc): the key without the values the draw does
 * not read, and the capture floor; -1 not armed at boot. A switch: the records
 * of before end (the lever system's flush)
 */
int gfx_gx_zone4_key_set(int on)
{
	zone4_arm_env();
	if (!g_z4_armed)
		return -1;
	g_z4_key = on != 0;
	g_z4.floor_bytes = g_z4_key ? g_z4_floor_kb << 10 : 0;
	return 0;
}
int gfx_gx_zone4_key_get(void)
{
	zone4_arm_env();
	return g_z4_armed > 0 && g_z4_key > 0;
}

/*
 * the fields of the key one by one (the churn log's names and hashes; zone4_key
 * puts them together)
 */
enum {
	Z4F_VS,
	Z4F_FS,
	Z4F_PIPE,
	Z4F_DEPTH,
	Z4F_TEX,
	Z4F_TEXKEY,
	Z4F_SAMP,
	Z4F_TEXM,
	Z4F_CULLZ,
	Z4F_AREF,
	Z4F_FOGV,
	Z4F_TFACTOR,
	Z4F_FOGCOLOR,
	Z4F_LIST,
	Z4F_COUNT
};
static const char *const z4f_name[Z4F_COUNT] = {
	"vertex key", "fragment key",
	"blend",      "depth",
	"texture",    "texture key/size",
	"sampler",    "texture matrix",
	"cull/zbias", "alpha ref",
	"fog values", "texture factor",
	"fog colour", "list"
};

/*
 * the key of a zone draw: the packet's every field the state set above reads
 * (set_stages, set_raster, set_lighting: but the lights' values, which are the
 * light set's, and the viewport, scissor, world and projection, which are not
 * the record's), with the entry's identity and the epoch (the values:
 * gfx_gx_zone4.h's zone4_key_values)
 */
static uint64_t zone4_key(const GfxDraw *d, const struct GfxNative *x)
{
	struct Z4Hash h = { 0x811C9DC5u, 0x1B873593u };
	const GfxFsKey *k = &d->fs;
	const int n = k->nstages > 4 ? 4 : k->nstages;

	z4h_put(&h, &d->vs, sizeof(d->vs));
	z4h_put(&h, k, sizeof(*k));
	z4h_put(&h, &d->pipe, sizeof(d->pipe));
	z4h_put(&h, &d->depth, sizeof(d->depth));
	for (int i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		z4h_ptr(&h, t);
		if (t)
			z4h_u32(&h, t->im.key), z4h_u32(&h, t->w),
				z4h_u32(&h, t->h), z4h_u32(&h, t->linear);
		z4h_put(&h, &d->samp[i], sizeof(d->samp[i]));
		if (d->vs.ttf[i] & 0x7F)
			z4h_put(&h, d->u.texm[i], 64);
	}
	z4h_u32(&h, d->cull);
	z4h_u32(&h, (uint32_t)d->zbias);
	zone4_key_values(&h, d);
	z4h_ptr(&h, x->owner);
	z4h_ptr(&h, x->list);
	z4h_u32(&h, x->nverts);
	z4h_u32(&h, g_z4_epoch);
	return z4h_done(&h);
}

/*
 * the churn log: each field's hash for a draw (as the key reads it, the lever's
 * way), kept per (owner, list) at a miss, and the fields that differ from the
 * last miss of the same counted; the first value that moved of each field kept
 * to print
 */
struct Z4Churn {
	uint32_t id; /* (owner, list, nverts) hashed; 0 empty */
	uint32_t f[Z4F_COUNT];
};
enum { Z4_CHURN_SLOTS = 2048 };
static struct Z4Churn *g_z4_churn_tab;
static uint64_t g_z4_churn_new, g_z4_churn_same, g_z4_churn_diff[Z4F_COUNT],
	g_z4_churn_only[Z4F_COUNT], g_z4_churn_misses;
/* (a field's first old and new hash, the first change) */
static uint32_t g_z4_churn_ex[Z4F_COUNT][2];

static uint32_t z4_h32(const void *p, size_t n)
{
	struct Z4Hash h = { 0x1234567u, 0x7654321u };

	z4h_put(&h, p, n);
	return h.a ^ h.b;
}

/*
 * a draw's (owner, list, nverts) hashed, never 0: the churn log's id and z4neg
 * 2's churn slot
 */
static uint32_t zone4_churn_id(const struct GfxNative *x)
{
	const uintptr_t lp[3] = { (uintptr_t)x->owner, (uintptr_t)x->list,
				  (uintptr_t)x->nverts };
	return z4_h32(lp, sizeof(lp)) | 1u;
}

static void zone4_churn_note(const GfxDraw *d, const struct GfxNative *x)
{
	if (!g_z4_churn_tab)
		g_z4_churn_tab = (struct Z4Churn *)calloc(
			Z4_CHURN_SLOTS, sizeof(struct Z4Churn));
	if (!g_z4_churn_tab)
		return;
	const GfxFsKey *k = &d->fs;
	const int n = k->nstages > 4 ? 4 : k->nstages;
	int rfog = 1, raref = 1, rtf = 1;

	if (g_z4_key > 0)
		zone4_reads(d, &rfog, &raref, &rtf);
	if (zone4_per_draw(d))
		rfog = rtf = 0;
	uint32_t f[Z4F_COUNT];

	memset(f, 0, sizeof(f));
	f[Z4F_VS] = z4_h32(&d->vs, sizeof(d->vs));
	f[Z4F_FS] = z4_h32(k, sizeof(*k));
	f[Z4F_PIPE] = z4_h32(&d->pipe, sizeof(d->pipe));
	f[Z4F_DEPTH] = z4_h32(&d->depth, sizeof(d->depth));
	for (int i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		const uintptr_t tp = (uintptr_t)t;

		f[Z4F_TEX] = f[Z4F_TEX] * 31u + z4_h32(&tp, sizeof(tp));
		if (t) {
			const uint32_t v[4] = { t->im.key, t->w, t->h,
						t->linear };
			f[Z4F_TEXKEY] =
				f[Z4F_TEXKEY] * 31u + z4_h32(v, sizeof(v));
		}
		f[Z4F_SAMP] = f[Z4F_SAMP] * 31u +
			      z4_h32(&d->samp[i], sizeof(d->samp[i]));
		if (d->vs.ttf[i] & 0x7F)
			f[Z4F_TEXM] =
				f[Z4F_TEXM] * 31u + z4_h32(d->u.texm[i], 64);
	}
	const uint32_t cz[2] = { (uint32_t)d->cull, (uint32_t)d->zbias };

	f[Z4F_CULLZ] = z4_h32(cz, sizeof(cz));
	f[Z4F_AREF] = raref ? z4_h32(&d->u.params[1], 4) : 0;
	f[Z4F_FOGV] =
		rfog ? z4_h32(&d->u.params[2], 8) ^ z4_h32(d->u.params2, 4) : 0;
	f[Z4F_TFACTOR] = rtf ? z4_h32(d->u.tfactor, 16) : 0;
	f[Z4F_FOGCOLOR] = rfog ? z4_h32(d->u.fogcolor, 16) : 0;
	const uint32_t id = zone4_churn_id(x);

	f[Z4F_LIST] = 0;
	struct Z4Churn *c = &g_z4_churn_tab[id % Z4_CHURN_SLOTS];

	g_z4_churn_misses++;
	if (c->id == id) {
		unsigned int nd = 0, which = 0;

		for (unsigned int i = 0; i < Z4F_COUNT; ++i)
			if (c->f[i] != f[i]) {
				if (!g_z4_churn_diff[i])
					g_z4_churn_ex[i][0] = c->f[i],
					g_z4_churn_ex[i][1] = f[i];
				g_z4_churn_diff[i]++;
				nd++;
				which = i;
			}
		if (nd == 1)
			g_z4_churn_only[which]++;
		else if (!nd)
			/*
			 * (the same fields, a miss again: evicted, or refused
			 * and made again)
			 */
			g_z4_churn_same++;
	} else
		g_z4_churn_new++;
	c->id = id;
	memcpy(c->f, f, sizeof(f));
}

static int zone4_churn_text(char *out, size_t size)
{
	int at = snprintf(
		out, size,
		"churn: misses %llu, of an entry not seen %llu, with the key as the entry's last miss's %llu; fields that differed (alone)",
		(unsigned long long)g_z4_churn_misses,
		(unsigned long long)g_z4_churn_new,
		(unsigned long long)g_z4_churn_same);
	for (unsigned int i = 0; i < Z4F_COUNT && at >= 0 && (size_t)at < size;
	     ++i)
		if (g_z4_churn_diff[i])
			at += snprintf(out + at, size - (size_t)at,
				       "; %s %llu (%llu) first %08x -> %08x",
				       z4f_name[i],
				       (unsigned long long)g_z4_churn_diff[i],
				       (unsigned long long)g_z4_churn_only[i],
				       g_z4_churn_ex[i][0],
				       g_z4_churn_ex[i][1]);
	return at;
}

/*
 * (zone4_lskey, the light set's key: gfx_z4hoist.h; d3d8.c's hoist makes the
 * same from the device's state)
 */

/*
 * charslist: the books of the character group lists. FFXI_GX_CHARSLIST=1 (stage
 * B by index, FFXI_GX_CHARS=2) keeps, per stage B group, the bit-0 key (below)
 * of its state under its mesh segment, and counts: the groups that would find a
 * record, the distinct records a 2 s window needs, the variants a segment
 * holds, the light sets that repeat, the groups a list would not serve. This is
 * the design's counts boot (its section 11); the groups are drawn as before, a
 * list is not yet made or called (the capture from the FIFO and the run, the
 * console's, are not built: wii/xiwl's wl_gx_raw_filter_indexed is the filter
 * they need). The lever charslist: 1 counting, 0 not; armed at boot.
 */
#include "gfx_gx_charslist.h"
#include "gfx_gx_palskin.h"
static struct Charslist *g_cl;
static int g_cl_armed = -1, g_cl_on;

static void charslist_arm_env(void)
{
	if (g_cl_armed >= 0)
		return;
	const char *v = getenv("FFXI_GX_CHARSLIST");

	g_cl_armed = v && *v && *v != '0';
	if (g_cl_armed) {
		g_cl = (struct Charslist *)calloc(1, sizeof(*g_cl));
		g_cl_armed = g_cl != NULL;
		g_cl_on = g_cl_armed;
		if (g_cl_armed)
			rt_log("[charslist] counting stage B groups' state records (no lists are made: the capture and the run are not built); needs FFXI_GX_CHARS=2 and by index\n");
	}
}

int gfx_gx_charslist_set(int on)
{
	charslist_arm_env();
	if (!g_cl_armed)
		return -1;
	g_cl_on = on != 0;
	return 0;
}
int gfx_gx_charslist_get(void)
{
	charslist_arm_env();
	return g_cl_armed > 0 && g_cl_on;
}
/*
 * a switch (any other lever) moved: the records of before are a state that was
 * another's
 */
void gfx_gx_charslist_flush(void)
{
	if (g_cl)
		cl_flush(g_cl);
}

/*
 * the group's key, bit 0 (the design's 6.1): zone4_key's recipe over the
 * GfxDraw, without the values a group loads at each call (the lights, the
 * ambient and material, the texture factor, the fog's values and colour), with
 * the segment and the mesh's identity
 */
static uint64_t charslist_key(const GfxDraw *d, const struct GfxNative *x)
{
	struct Z4Hash h = { 0x7F4A7C15u, 0x2545F491u };
	const GfxFsKey *k = &d->fs;
	const int n = k->nstages > 4 ? 4 : k->nstages;

	z4h_put(&h, &d->vs, sizeof(d->vs));
	z4h_put(&h, k, sizeof(*k));
	z4h_put(&h, &d->pipe, sizeof(d->pipe));
	z4h_put(&h, &d->depth, sizeof(d->depth));
	for (int i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		z4h_ptr(&h, t);
		if (t)
			z4h_u32(&h, t->im.key), z4h_u32(&h, t->w),
				z4h_u32(&h, t->h), z4h_u32(&h, t->linear);
		z4h_put(&h, &d->samp[i], sizeof(d->samp[i]));
		if (d->vs.ttf[i] & 0x7F)
			z4h_put(&h, d->u.texm[i], 64);
	}
	z4h_u32(&h, d->cull);
	z4h_u32(&h, (uint32_t)d->zbias);
	z4h_put(&h, &d->u.params[1], 4); /* (alpha ref) */
	z4h_ptr(&h, x->owner), z4h_ptr(&h, x->list), z4h_u32(&h, x->nverts),
		z4h_u32(&h, x->half ? 2u : 1u);
	const uint64_t v = z4h_done(&h);

	return v ? v : 1;
}

/* one stage B group that reaches the device's begin */
static void charslist_group(const GfxDraw *d, const struct GfxNative *x)
{
	if (x->interleave)
		g_cl->w.interleave++;
	cl_note(g_cl, x->list, charslist_key(d, x), zone4_lskey(d),
		wl_gx_frame_index());
}

/* the line every 2 s (the log's frame count `fr`) */
static void charslist_log(double fr)
{
	if (!g_cl || !g_cl_on || !g_cl->w.groups)
		return;
	uint32_t live = 0;
	const struct ClWindow w = cl_window_take(g_cl, &live);

	rt_log("[charslist] a frame %.1f groups: records found %.1f (%.0f%%), new %.1f, evicted %.1f; distinct records in the window %u (%u KB at %d B; most %u), segments over %d variants %.1f, held %u; light sets: repeated %.1f, derived %.1f, unlit %.1f; not served: point light %.1f, blended (interleave) %.1f, no declaration %.1f; flushes %llu\n",
	       w.groups / fr, w.hits / fr,
	       w.groups ? 100.0 * (double)w.hits / (double)w.groups : 0.0,
	       w.new_rec / fr, w.evicted / fr, live,
	       (unsigned int)((uint64_t)live * CL_REC_BYTES >> 10),
	       (int)CL_REC_BYTES, g_cl->live_max, (int)CL_VARIANTS,
	       w.over_variants / fr, g_cl->held, w.ls_hits / fr,
	       w.ls_derived / fr, w.unlit / fr, w.point / fr, w.interleave / fr,
	       w.no_decl / fr, (unsigned long long)g_cl->flushes);
}

static void native_release(void *list)
{
	const uint32_t now = wl_gx_frame_index();

	for (struct NativeList *l = (struct NativeList *)list; l;) {
		struct NativeList *alt = l->alt;

		l->alt = NULL;
		l->gx_frame = zp_list_retire_frame(l->gx_frame, now);
		l->next = g_nl_pending;
		g_nl_pending = l;
		g_nst.released++;
		l = alt;
	}
}

static void native_written(const void *p, uint32_t bytes)
{
	/* (32-byte aligned starts: the arrays' and the cache's) */
	uintptr_t a = (uintptr_t)p & ~(uintptr_t)31;

	wl_gpu_buffer_commit((void *)a,
			     ((uintptr_t)p - a + bytes + 31u) & ~31u);
}

static uint32_t native_gpu_frame(void)
{
	return wl_gx_frame_index();
}
static int native_gpu_retired(uint32_t f)
{
	return wl_gx_frame_retired(f) ? 1 : 0;
}

static void native_frame(void)
{
	for (struct NativeList **pp = &g_nl_pending; *pp;) {
		struct NativeList *l = *pp;

		if (wl_gx_frame_retired(l->gx_frame)) {
			*pp = l->next;
			if (l->zone)
				g_zst.list_bytes -= l->bytes;
			else
				g_nst.list_bytes -= l->bytes;
			list_mem_free(l->mem);
			free(l);
			g_nst.freed++;
		} else
			pp = &l->next;
	}
	/*
	 * (the ring's arrays are new memory each frame: GX's vertex cache
	 * emptied again)
	 */
	g_native_last_pos = NULL;
}

static void native_cpu_lit(uint32_t *draws, uint32_t *vertices)
{
	wl_d3d8_cpu_lit_counts(g_dev, draws, vertices);
}
static const struct D3d8NativeBackend g_native_be = {
	native_release, native_written, native_gpu_frame, native_gpu_retired,
	native_cpu_lit
};

/*
 * the packet's indices (the game's, little-endian) as the device takes them,
 * and their range
 */
static uint32_t *native_indices(const GfxDraw *d, uint32_t n, uint32_t *lo,
				uint32_t *hi)
{
	static uint32_t *buf;
	static uint32_t cap;

	if (n > cap) {
		uint32_t c = n < 4096 ? 4096 : n;
		uint32_t *b = (uint32_t *)realloc(buf, c * sizeof(*b));

		if (!b)
			return NULL;
		buf = b;
		cap = c;
		g_nst.idx_bytes = (uint64_t)c * sizeof(*b);
	}
	gfx_native_indices((const uint8_t *)d->indices, n, buf, lo, hi);
	return buf;
}

/*
 * the fallback: the vertices lo..hi as the guest's (XYZ | NORMAL | TEX1,
 * little-endian floats), the packet's indices less lo; the device lights them
 * on the processor as the old path's draw of that range
 */
static void native_fallback(const GfxDraw *d, uint32_t n, uint32_t prim,
			    const uint32_t *idx, uint32_t lo, uint32_t hi)
{
	const struct GfxNative *x = d->native;
	uint32_t vbytes = (hi - lo + 1) * 32;
	uint8_t *s = scratch(vbytes + n * 2);

	if (!s) {
		/* (not drawn: counted, the "[gx] chars" line) */
		g_nst.no_scratch++;
		return;
	}
	gfx_native_guest(x->pos, x->nrm, x->tex, lo, hi, idx, n, s, s + vbytes);
	wl_d3d8_set_vertex_shader(g_dev, NULL);
	wl_d3d8_set_fvf(g_dev, 0x112u); /* XYZ | NORMAL | TEX1 */
	wl_d3d8_set_base_vertex(g_dev, 0);
	wl_d3d8_draw_indexed_vertices_up(g_dev, prim, n, va_of(s + vbytes),
					 va_of(s), 32);
	g_nst.fallback++;
}

/* a list of the slot's under the layout begun, called (1), else 0 */
static int native_call(struct NativeList *l)
{
	for (; l; l = l->alt)
		if (wl_d3d8_external_call(g_dev, &l->gl))
			return l->gx_frame = wl_gx_frame_index(),
			       g_nst.list_calls++, 1;
	return 0;
}

/*
 * FFXI_GX_CHARS_NRM: index (the default: GX reads stage B's vertices by
 * index, about 10% faster in a crowd) or direct
 */
static int native_gather_default(void)
{
	const char *e = getenv("FFXI_GX_CHARS_NRM");

	if (e && *e)
		return strcmp(e, "index") != 0;
	return 0;
}

/*
 * 1: drawn (or nothing to draw, or dropped and counted); 0: the device would
 * not take it so (the fallback's)
 */
static int native_draw(const GfxDraw *d, uint32_t n, uint32_t prim,
		       const uint32_t *idx, uint32_t lo, uint32_t hi)
{
	const struct GfxNative *x = d->native;

	if (g_native_gather < 0)
		g_native_gather = native_gather_default();
	WlD3d8External e;

	memset(&e, 0, sizeof(e));
	e.position = x->pos;
	e.normal = x->nrm;
	e.texcoord = x->tex;
	e.position_stride = 12;
	e.normal_stride = 12;
	e.texcoord_stride = 8;
	if (x->box) {
		/*
		 * (the draw's own vertices' box when it reaches part of the
		 * mesh: a point light's choice as the old path's)
		 */
		float b[6];

		if (lo > 0 || hi + 1 < x->nverts)
			gfx_native_box(x->pos, lo, hi, b);
		else
			memcpy(b, x->box, sizeof(b));
		e.box_known = true;
		memcpy(e.box_lo, b, 12);
		memcpy(e.box_hi, b + 3, 12);
	}
	e.gather = g_native_gather != 0;
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(g_dev, &e, &why)) {
		g_nst.why[why < WL_D3D8_EXT_WHY_COUNT ? why : 0]++;
		if (why == WL_D3D8_EXT_NOTHING)
			return g_nst.nothing++, 1;
		return 0;
	}
	if (!wl_d3d8_external_gathered(g_dev) && x->committed &&
	    !*x->committed) {
		/*
		 * (GX reads them by index: written back from the processor's
		 * cache before the draw's first word)
		 */
		native_written(x->pos, x->nverts * 12);
		native_written(x->nrm, x->nverts * 12);
		*x->committed = 1;
		g_nst.commits++,
			g_nst.commit_kb += (x->nverts * 24 + 1023) >> 10;
	}
	if (x->pos != g_native_last_pos)
		/* (new arrays where GX's vertex cache may hold old) */
		wl_gx_direct_arrays_changed(), g_native_last_pos = x->pos;
	int done = 0;

	if (!wl_d3d8_external_gathered(g_dev) && x->list) {
		struct NativeList *l = (struct NativeList *)*x->list;

		done = native_call(l);
		if (!done) {
			/*
			 * recorded under this layout and called; the slot keeps
			 * it and the one before (another layout's)
			 */
			uint32_t room = wl_d3d8_external_room(g_dev, prim, n);
			struct NativeList *nl =
				room ? (struct NativeList *)calloc(
					       1, sizeof(*nl)) :
				       NULL;

			if (nl)
				nl->mem = list_mem(room);
			if (nl && nl->mem &&
			    wl_d3d8_external_record(g_dev, prim, idx, n,
						    nl->mem, room, &nl->gl) &&
			    wl_d3d8_external_call(g_dev, &nl->gl)) {
				nl->bytes = room;
				nl->gx_frame = wl_gx_frame_index();
				g_nst.list_bytes += room, g_nst.lists_made++,
					g_nst.list_calls++;
				if (l) {
					native_release(l->alt);
					l->alt = NULL;
				}
				nl->alt = l;
				*x->list = nl;
				done = 1;
			} else if (nl) {
				list_mem_free(nl->mem);
				free(nl);
			}
		}
	}
	if (!done) {
		wl_d3d8_external_send(g_dev, prim, idx, n);
		g_nst.sent++;
	}
	wl_d3d8_external_end(g_dev);
	g_nst.draws++;
	g_nst.indices += n;
	return 1;
}

/*
 * --- the zone's own display lists --------- A packet of a static zone vertex
 * buffer's draw (GfxDraw.native with zone 1, FFXI_GX_ZONE=1): gfx_gx_zone.h's
 * zone_ready (no state set yet), its state set as every draw's (set_stages,
 * set_raster, set_lighting, the FVF, the transforms), then gfx_gx_zone.h's
 * zone_device_draw (the device's direct external draw and the draw's display
 * list, called or recorded). Not taken (0: the old path, the packet's streams
 * being the game's): the budget spent before any list of it was made, a draw
 * the device lights on the processor (a point light it cannot give, a light too
 * bright to be exact) or whose colours its vertices do not give, or a bring-up
 * switch or trace on (zone_bringup: they act on the old path's draws alone).
 */
static int zone_bringup(void)
{
	/*
	 * (FFXI_GX_NOZ, NOTEX, NOBLEND, ADD, TC0, SEL change the old path's
	 * state after set_stages; FFXI_GX_TRACE's frame and FFXI_GX_LIGHTLOG
	 * log the old path's draws: on, the zone's draws go that way so that
	 * what they show is the zone's)
	 */
	static int on = -1;
	static long light_from = -2;

	if (on < 0) {
		on = env_on("FFXI_GX_NOZ") || env_on("FFXI_GX_NOTEX") ||
		     env_on("FFXI_GX_NOBLEND") || env_on("FFXI_GX_ADD") ||
		     env_on("FFXI_GX_TC0") || env_on("FFXI_GX_SEL");
		const char *e = getenv("FFXI_GX_LIGHTLOG");

		light_from = e ? strtol(e, NULL, 10) : -1;
	}
	return on || trace_now() ||
	       (light_from >= 0 && (long)g_frames_total >= light_from);
}

static int zone_draw_state(const GfxDraw *d, uint32_t n, uint32_t prim,
			   uint32_t fvf, int z3);
static void count_lit(const GfxDraw *d, uint32_t n);

struct ZoneDrawArgs {
	const GfxDraw *d;
	uint32_t n, prim, fvf;
};
static int zone_draw_z3(void *ctx, int on)
{
	const struct ZoneDrawArgs *a = (const struct ZoneDrawArgs *)ctx;

	return zone_draw_state(a->d, a->n, a->prim, a->fvf, on);
}

static int zone_draw(const GfxDraw *d, uint32_t n, uint32_t prim, uint32_t fvf)
{
	const struct GfxNative *x = d->native;

	if (zone_bringup() || !zone_ready(x, n, fvf, &g_zst))
		return 0;
	zone3_arm();
	zone4_arm_env();
	if (g_z4_armed > 0) {
		const int on = g_z4_on != 0, timed = g_z4_log || g_z4r_log;
		const uint64_t runs = g_z4.st.runs,
			       t0 = timed ? gfx_now_ns() : 0;
		const int r = zone_draw_state(d, n, prim, fvf, 0);

		g_z4c.ns[on] += timed ? gfx_now_ns() - t0 : 0;
		g_z4c.draws[on]++;
		g_z4c.runs[on] += g_z4.st.runs != runs;
		if (g_z4r_armed) {
			const int ron = g_z4r_on != 0;

			g_z4rc.ns[ron] += timed ? gfx_now_ns() - t0 : 0;
			g_z4rc.draws[ron]++;
			g_z4rc.runs[ron] += g_z4.st.runs != runs;
		}
		return r;
	}
	if (g_z3_armed <= 0)
		return zone_draw_state(d, n, prim, fvf, 0);
	/*
	 * (armed: counted, on or paused alike, and timed with the [gxzone3]
	 * lines)
	 */
	struct ZoneDrawArgs a = { d, n, prim, fvf };

	return zone3_clocked(&g_z3c, &g_z3st, g_z3_on,
			     g_z3_log || g_log ? gfx_now_ns : NULL,
			     zone_draw_z3, &a);
}

/*
 * zone_draw's state and draw; z3: a draw like the one before but for its world
 * run again (gfx_gx_zone.h's zone3_device_draw), its world given to the device
 * there and not set here
 */
/*
 * the viewport and scissor the draw gives, set where they are not what the
 * device holds (zone_draw_state's first lines; the hoist's hit makes the same)
 */
static void zone_view_set(const GfxDraw *d)
{
	if (!L.valid || g_view_stale || memcmp(L.vp, d->vp, sizeof(L.vp))) {
		WlD3d8Viewport v = { d->vp[0], d->vp[1], d->vp[2],
				     d->vp[3], 0,	 1 };
		memcpy(&v.min_z, &d->vp[4], 4);
		memcpy(&v.max_z, &d->vp[5], 4);
		wl_d3d8_set_viewport(g_dev, &v);
		memcpy(L.vp, d->vp, sizeof(L.vp));
	}
	if (!L.valid || g_view_stale ||
	    memcmp(L.scissor, d->scissor, sizeof(L.scissor))) {
		if (d->scissor[2] > 0) {
			int32_t r[1][4] = { { d->scissor[0], d->scissor[1],
					      d->scissor[0] + d->scissor[2],
					      d->scissor[1] + d->scissor[3] } };
			wl_d3d8_set_scissors(g_dev, 1, 0,
					     (const int32_t (*)[4])r);
		} else
			wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
		memcpy(L.scissor, d->scissor, sizeof(L.scissor));
	}
	g_view_stale = 0;
	for (int i = 0; i < 4; ++i)
		/*
		 * (a tall texture whole: no pre-transformed draw's half left
		 * from the draw before)
		 */
		g_half[i] = -1;
}

/*
 * --- bit 1, the hoist (d3d8.c's d3d8_host_zone4_draw;
 * runtime/portable/gfx_z4hoist.h): the back end's half. The S-index binds a
 * hoisted key to the packet key of a record; a hit's find and run are called
 * from d3d8.c with the partial packet it made; the whole path (zone_draw_state)
 * binds the S-key it was left, at each draw it makes. FFXI_GX_ZONE4RAW=2 (3
 * with raw lists) arms it; the lever gxzone4raw's value 2 turns it on and off.
 */
static struct {
	uint64_t binds, rebinds, rebind_tex, incomplete, head_changed,
		collisions, nohandle;
	char first[320];
	uint64_t runs, ns;
} g_z4hs;
static struct {
	int valid, recap;
	/*
	 * the hoist's run refused this draw: the whole path does not run the
	 * record again
	 */
} g_z4h_fail;
/*
 * the textures' signature as the record's key holds them (zone4_key's view of
 * each stage), with d3d8.c's (the texture objects')
 */
static uint64_t z4h_texsig(const GfxDraw *d, uint64_t tsig)
{
	struct Z4Hash h = { 0x1F83D9ABu, 0x5BE0CD19u };
	const int n = d->fs.nstages > 4 ? 4 : d->fs.nstages;

	z4h_put(&h, &tsig, 8);
	for (int i = 0; i < n; ++i) {
		GfxTex *t = d->fs.st[i].tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		z4h_ptr(&h, t);
		if (t)
			z4h_u32(&h, t->im.key), z4h_u32(&h, t->w),
				z4h_u32(&h, t->h), z4h_u32(&h, t->linear);
	}
	const uint64_t k = z4h_done(&h);

	return k ? k : 1;
}

static int z4h_find(uint64_t skey, uint64_t tsig, GfxDraw *hd, uint64_t *pkey)
{
	g_z4h_fail.valid = 0;
	if (!g_z4_on || g_z4.paused || !g_z4s)
		return 0;
	const struct Z4SSlot *sl = z4s_find(g_z4s, skey);

	if (!sl)
		return 0;
	const struct Z4Entry *e = zone4_find(&g_z4, sl->pkey);

	if (!e || !e->has_head)
		return 0;
	z4_head_to(hd, &e->head);
	/* (zpktfast 8: the packet's head the record's copy) */
	g_zhead.held.pkt = NULL;
	if (z4h_texsig(hd, tsig) != sl->tsig)
		return -1;
	*pkey = sl->pkey;
	return 1;
}

/*
 * the stages a draw gives the device a texture at (set_stages' rule: a stage
 * that reads one, a 2D texture with guest data, not a depth's), asked only of a
 * record with a stage read with none bound
 */
static uint32_t z4h_tex_bound(const GfxDraw *d, const WlD3d8Z4Rec *r)
{
	uint32_t m = 0;

	if (!wl_d3d8_z4_rec_nonebound(r))
		return 0;
	for (int i = 0; i < d->fs.nstages && i < 4; ++i) {
		const GfxTex *t = d->fs.st[i].tex == 1 ? d->tex[i] : NULL;

		m |= t && t->im.data_va && t->type == GFX_TEX_2D &&
				     t->use != GFX_USE_DEPTH ?
			     1u << i :
			     0u;
	}
	return m;
}

/*
 * a hit: gfx_draw's and zone_draw's gates, then zone_draw_state's fast branch,
 * for the partial packet (1 drawn; 0 refused: nothing of it counted, the whole
 * path draws it and does not run the record again if it was the record that
 * refused)
 */
static int z4h_run_e(GfxDraw *hd, const struct GfxNative *x, uint64_t pkey,
		     struct Z4Entry *ze_in, uint32_t prim_d3d, uint32_t n)
{
	const uint32_t prim = xb_prim(prim_d3d);

	if (!g_up || !n || n > 65535 || !prim || !g_z4_on || g_z4.paused ||
	    zone_bringup() || n != x->nverts || !x->list || !*x->list ||
	    !x->words || !x->can_record || !use_target())
		return 0;
	const uint64_t t0 = (g_z4_log || g_z4r_log) ? gfx_now_ns() : 0;

	zone_view_set(hd);
	WlD3d8Z4Per per;

	zone4_per_of(hd, &per);
	const uint64_t zls = zone4_lskey(hd);
	struct Z4Entry *ze = ze_in;

	if (ze && !zpkt_nonebound_ok(ze->rec, z4h_tex_bound(hd, ze->rec)))
		return 0;
	if (ze)
		zone4_touch(&g_z4, ze);
	else
		ze = zone4_lookup(&g_z4, pkey);
	if (!ze)
		return 0;
	int valid = L.valid, recap = 0;

	zone4_world_prep(g_dev, hd->u.wv, hd->proj, &valid, L.wv, L.proj, 0);
	L.valid = valid;
	const int ran = zone4_run_draw(&g_z4, g_dev, x, ze, hd->u.wv, zls, &per,
				       prim, n, wl_gx_frame_index(), &g_zst,
				       &recap);
	if (ran) {
		memcpy(L.wv, hd->u.wv, 64);
		g_st.draws++;
		g_st.verts += n;
		if (hd->vs.lighting)
			count_lit(hd, n);
		g_z4hs.runs++;
		g_z4hs.ns += t0 ? gfx_now_ns() - t0 : 0;
		return 1;
	}
	/*
	 * (refused: the device's world is the draw's where the run got so far;
	 * set again, so that L tells the truth)
	 */
	wl_d3d8_set_transform(g_dev, 6, hd->u.wv);
	memcpy(L.wv, hd->u.wv, 64);
	g_z4h_fail.valid = 1;
	g_z4h_fail.recap = recap;
	return 0;
}

static int z4h_run(GfxDraw *hd, const struct GfxNative *x, uint64_t pkey,
		   uint32_t prim_d3d, uint32_t n)
{
	return z4h_run_e(hd, x, pkey, NULL, prim_d3d, n);
}

/*
 * the way's record (the Z4 entry its handle named), as find gives the S-key's:
 * its keys into the partial packet, its packet key, and the Z1 entry it is of
 * (kept with it: zone4_forget_owner ends it with the entry, so a live record's
 * owner is live)
 */
static int z4h_way_find(void *rec, GfxDraw *hd, uint64_t *pkey,
			const void **owner)
{
	struct Z4Entry *e = (struct Z4Entry *)rec;

	g_z4h_fail.valid = 0;
	if (!g_z4_on || g_z4.paused || !e->owner)
		return 0;
	if (g_zhead.on) {
		/*
		 * (zpktfast 8) the head by its number: the table's, not the
		 * record's copy; not at all where the packet holds it. A
		 * record's number is asked at its first hit under the lever
		 * (its head read once), and again wherever its head is written
		 * again
		 */
		g_zhead.emptied +=
			(uint64_t)z4_heads_sync(g_zhead.t, &g_zhead.held,
						&g_zhead.flushes, g_z4.flushes);
		uint32_t id = e->head_id;

		if (!id && e->has_head && !g_zhead.dead) {
			if (!g_zhead.t)
				g_zhead.t = (struct Z4Heads *)calloc(
					1, sizeof(*g_zhead.t));
			if (!g_zhead.t)
				g_zhead.dead = 1;
			id = e->head_id =
				(uint16_t)(g_zhead.t ? z4_heads_id(g_zhead.t,
								   &e->head) :
						       Z4_HEAD_NONE);
		}
		if (id && id != Z4_HEAD_NONE && g_zhead.t) {
			g_zhead.kept += (uint64_t)z4_head_give(
				hd, g_zhead.t, id, &g_zhead.held, 0);
			g_zhead.given++;
			if (g_zpkt.lit_dry &&
			    ++g_zhead.dry_tick >= g_zpkt.lit_dry) {
				/*
				 * (FFXI_GX_ZPKT_DRY=N: one hit in N, the
				 * packet's head against the record's own, every
				 * field)
				 */
				g_zhead.dry_tick = 0;
				g_zhead.dry++;
				g_zhead.dry_different +=
					!z4_head_same(hd, &e->head);
			}
			*pkey = e->key, *owner = e->owner;
			return 1;
		}
		g_zhead.none += id == Z4_HEAD_NONE;
	}
	if (!e->has_head)
		return 0;
	z4_head_to(hd, &e->head);
	g_zhead.held.pkt = NULL;
	*pkey = e->key, *owner = e->owner;
	return 1;
}
static int z4h_way_run(GfxDraw *hd, const struct GfxNative *x, void *rec,
		       uint32_t prim_d3d, uint32_t n)
{
	return z4h_run_e(hd, x, ((struct Z4Entry *)rec)->key,
			 (struct Z4Entry *)rec, prim_d3d, n);
}

/*
 * the runtime's hit: z4h_run_e's gates, then the device's view and transforms
 * given where the pass is another (zone_view_set, zone4_world_prep: the back
 * end's world is world x view, the device's view the identity), the draw's own
 * values and light set's key (made again where the lights' generation or the
 * record's lighting moved), and gfx_gx_zpkt.h's zpkt_draw. -1: the record has
 * no lists. A dry check's draw (ids->dry): its state's register file kept for
 * zone4_dry's compare with begin's
 */
/*
 * the draw's lighting state given to the device for a light set made at the
 * run: what the whole path gives it (set_lighting: the lights, the material,
 * the ambient, the lighting states; set_stages' SPECULARENABLE, L's belief of
 * the stages made void where it is set here; the fixed function's format),
 * nothing to GX
 */
static void z4h_pkt_lights(void *ctx)
{
	const GfxDraw *d = (const GfxDraw *)ctx;

	set_lighting(d);
	if (wl_d3d8_get_render_state(g_dev, WL_D3D8_RS_SPECULARENABLE) !=
	    d->fs.specular_add) {
		rs(WL_D3D8_RS_SPECULARENABLE, d->fs.specular_add);
		/*
		 * (no draw's: set_stages sets every stage state again at the
		 * next draw)
		 */
		L.fs.nstages = 0xFF;
	}
	if (!L.valid || L.fvf != 0x152u || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, 0x152u);
		L.fvf = 0x152u;
		L.decl = NULL;
	}
}

static int z4h_pkt_run(GfxDraw *hd, const struct GfxNative *x, void *rec,
		       uint32_t prim_d3d, uint32_t n,
		       const struct D3d8PktIds *ids)
{
	const uint32_t prim = xb_prim(prim_d3d);
	struct Z4Entry *ze = (struct Z4Entry *)rec;

	if (!g_up || !n || n > 65535 || !prim || !g_z4_on || g_z4.paused ||
	    zone_bringup() || n != x->nverts || !x->list || !*x->list ||
	    !x->words || !x->can_record || !use_target()) {
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	if (!wl_d3d8_z4_has_lists(ze->rec)) {
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_MISS);
		return -1;
	}
	if (!wl_d3d8_pkt_open() || !g_zpkt.pass_ok ||
	    g_zpkt.pass != ids->pass) {
		/*
		 * (the pass's: the viewport and scissor, the projection and the
		 * view, as the whole path gives the device them)
		 */
		zone_view_set(hd);
		int valid = L.valid;

		zone4_world_prep(g_dev, hd->u.wv, hd->proj, &valid, L.wv,
				 L.proj, 0);
		L.valid = valid;
		g_zpkt.pass = ids->pass;
		g_zpkt.pass_ok = 1;
	}
	WlD3d8Z4Per per;

	zone4_per_of(hd, &per);
	uint64_t ls = 0;

	HC_BEGIN(WL_HC_ZLSKEY);
	if (hd->vs.lighting && !hd->vs.rhw) {
		const GfxVsKey *k = &hd->vs;
		uint8_t f[8 + GFX_NLIGHTS] = { k->normalize,	k->localviewer,
					       k->specular,	k->src_diffuse,
					       k->src_specular, k->src_ambient,
					       k->src_emissive, k->nlights };
		memcpy(f + 8, k->light_type, GFX_NLIGHTS);
		if (!(g_zpkt.ls_ok && g_zpkt.ls_lgen == ids->lgen &&
		      !memcmp(g_zpkt.ls_flags, f, sizeof(f)))) {
			g_zpkt.ls_key = zone4_lskey(hd),
			g_zpkt.ls_lgen = ids->lgen, g_zpkt.ls_ok = 1;
			memcpy(g_zpkt.ls_flags, f, sizeof(f));
			g_zpkt.lskeys++;
		}
		ls = g_zpkt.ls_key;
	}
	HC_END(WL_HC_ZLSKEY);
	const WlD3d8PktIn in = { hd->u.wv, ids->inst, ids->pass, ids->zbias, ls,
				 &per,	   NULL,      NULL,	 NULL };
	const struct ZpktGive give = { z4h_pkt_lights, hd, x };
	unsigned int why = 0;
	const int r = zpkt_draw(&g_z4, g_dev, x, ze, &in, n,
				wl_gx_frame_index(), &g_zst, &g_zpkt.st,
				ids->dry, &why, z4h_tex_bound(hd, ze->rec),
				(g_zpkt.ext & 9u) ? &give : NULL);
	if (ids->dry) {
		if (r) {
			const WlGxRegs *g = wl_gx_direct_raw_regs();

			if (!g_zpkt.dry)
				g_zpkt.dry = (struct ZpktDry *)calloc(
					1, sizeof(*g_zpkt.dry));
			if (g && g_zpkt.dry)
				memcpy(&g_zpkt.dry->regs, g,
				       sizeof(g_zpkt.dry->regs)),
					g_z4.pkt_regs = &g_zpkt.dry->regs,
					g_z4.pkt_st = &g_zpkt.dry->st;
			else
				g_zpkt.dry_unread++;
			memcpy(L.wv, hd->u.wv, 64);
		}
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_DRY);
		return 0;
	}
	if (!r)
		return 0;
	memcpy(L.wv, hd->u.wv, 64); /* (the device's world is the instance's) */
	g_st.draws++, g_st.verts += n;
	if (hd->vs.lighting)
		count_lit(hd, n);
	return 1;
}
static void z4h_pkt_exit(unsigned int cause)
{
	wl_d3d8_pkt_exit(g_dev, cause);
}

static const struct D3d8Z4Fns g_z4h_fns = { &g_z4_epoch, z4h_find,
					    z4h_run,	 z4h_way_find,
					    z4h_way_run, z4h_pkt_run,
					    z4h_pkt_exit };

/*
 * the whole path's end for a draw the hoist kept an S-key for: the key bound to
 * the packet key it found (its record's head kept with the record), an earlier
 * binding of the key to another packet key counted: the textures moved (the
 * signature says so), or the S-key is incomplete, the dry check's finding (the
 * first one named)
 */
/*
 * the whole path's end for a draw a way was left for: the record it found,
 * bound to the way under the tag (by a handle: the record's slot, made here).
 * The way's own record under the very tag, alive, and another found now: the
 * tag is incomplete (counted, the first differing key of the two heads named),
 * or the textures moved since (the stages' generations say so)
 */
static void z4h_after_way(const GfxDraw *d, uint64_t zkey,
			  const struct D3d8Z4Pend *p)
{
	if (p->dry)
		d3d8_zone4_dry_pkey(zkey, 0);
	if (!zkey)
		return;
	struct Z4Entry *e = zone4_find(&g_z4, zkey);
	int same = 0;
	const struct Z4Entry *oe =
		(const struct Z4Entry *)d3d8_zone4_way_old(p, &same);
	struct Z4Head h;

	z4_head_of(&h, d);
	if (oe && oe != e) {
		if (!same)
			g_z4hs.rebind_tex++;
		else if (!g_z4hs.incomplete++)
			snprintf(
				g_z4hs.first, sizeof(g_z4hs.first),
				"the way's tag (V %08x %08x, read set %u, texture %08x, buffer %08x, %u primitives) named packet key %016llx, this draw's is %016llx; the record before %s",
				p->tag.v0, p->tag.v1, p->tag.rset, p->tag.tex0,
				p->tag.vb, p->tag.count,
				(unsigned long long)oe->key,
				(unsigned long long)zkey,
				!oe->has_head ?
					"has no head" :
				memcmp(&oe->head.vs, &h.vs, sizeof(h.vs)) ?
					"differs in its vertex key" :
				memcmp(&oe->head.fs, &h.fs, sizeof(h.fs)) ?
					"differs in its fragment key" :
				memcmp(&oe->head.pipe, &h.pipe,
				       sizeof(h.pipe)) ?
					"differs in its blend key" :
				memcmp(&oe->head.depth, &h.depth,
				       sizeof(h.depth)) ?
					"differs in its depth key" :
					"has the same heads (a value of the key the read set lacks: cull, z bias, a sampler, a texture matrix, the Z1 entry)");
		g_z4hs.rebinds++;
	}
	if (!e)
		return;
	if (e->has_head && memcmp(&e->head, &h, sizeof(h)))
		g_z4hs.head_changed++;
	/* (zpktfast 8: its number asked again at its next hit) */
	e->head = h;
	e->has_head = 1;
	e->head_id = 0;
	const uint32_t slot = zp_ref(d3d8_zone4_handles(), &e->zslot, e);

	if (!slot) {
		/*
		 * (the handle table is full: the draw stays the whole path's)
		 */
		g_z4hs.nohandle++;
		return;
	}
	d3d8_zone4_way_bind(p, slot);
	g_z4hs.binds++;
}

static void z4h_after(const GfxDraw *d, uint64_t zkey)
{
	const struct D3d8Z4Pend *p = d3d8_zone4_pending();

	g_z4h_fail.valid = 0;
	if (g_z4.pkt_regs) {
		g_z4.pkt_regs = NULL;
		g_zpkt.dry_unread++;
	}
	if (p && p->way) {
		z4h_after_way(d, zkey, p);
		return;
	}
	if (!p || !g_z4s)
		return;
	if (p->dry)
		d3d8_zone4_dry_pkey(zkey, 0);
	if (!zkey)
		return;
	const uint64_t tsig = z4h_texsig(d, p->tsig);
	struct Z4Entry *e = zone4_find(&g_z4, zkey);
	const struct Z4SSlot *old = z4s_find(g_z4s, p->skey);

	if (old && old->pkey != zkey) {
		if (old->tsig != tsig)
			g_z4hs.rebind_tex++;
		else {
			if (!g_z4hs.incomplete++) {
				const struct Z4Entry *oe =
					zone4_find(&g_z4, old->pkey);
				struct Z4Head h;

				z4_head_of(&h, d);
				snprintf(
					g_z4hs.first, sizeof(g_z4hs.first),
					"S-key %016llx was bound to packet key %016llx, this draw's is %016llx; the record before %s",
					(unsigned long long)p->skey,
					(unsigned long long)old->pkey,
					(unsigned long long)zkey,
					!oe ? "is gone" :
					!oe->has_head ?
					      "has no head" :
					memcmp(&oe->head.vs, &h.vs,
					       sizeof(h.vs)) ?
					      "differs in its vertex key" :
					memcmp(&oe->head.fs, &h.fs,
					       sizeof(h.fs)) ?
					      "differs in its fragment key" :
					memcmp(&oe->head.pipe, &h.pipe,
					       sizeof(h.pipe)) ?
					      "differs in its blend key" :
					memcmp(&oe->head.depth, &h.depth,
					       sizeof(h.depth)) ?
					      "differs in its depth key" :
					      "has the same heads (a value of the key the S-key lacks: cull, z bias, a sampler, the world's mirror)");
			}
		}
		g_z4hs.rebinds++;
	}
	if (!e) {
		if (old && old->pkey != zkey)
			/* (it named a record this draw's state no longer is) */
			z4s_place(g_z4s, p->skey)->skey = 0;
		return;
	}
	struct Z4Head h;

	z4_head_of(&h, d);
	if (e->has_head && memcmp(&e->head, &h, sizeof(h)))
		g_z4hs.head_changed++;
	/* (zpktfast 8: its number asked again at its next hit) */
	e->head = h;
	e->has_head = 1;
	e->head_id = 0;
	struct Z4SSlot *sl = z4s_place(g_z4s, p->skey);

	if (sl->skey && sl->skey != p->skey)
		g_z4hs.collisions++;
	sl->skey = p->skey;
	sl->pkey = zkey;
	sl->tsig = tsig;
	g_z4hs.binds++;
}

static int zone_draw_state_x(const GfxDraw *d, uint32_t n, uint32_t prim,
			     uint32_t fvf, int z3, uint64_t *zkey_out);
static int zone_draw_state(const GfxDraw *d, uint32_t n, uint32_t prim,
			   uint32_t fvf, int z3)
{
	uint64_t zkey = 0;
	const int r = zone_draw_state_x(d, n, prim, fvf, z3, &zkey);

	if (g_z4h_armed)
		z4h_after(d, zkey);
	return r;
}

static int zone_draw_state_x(const GfxDraw *d, uint32_t n, uint32_t prim,
			     uint32_t fvf, int z3, uint64_t *zkey_out)
{
	const struct GfxNative *x = d->native;

	zone_view_set(d);
	/*
	 * (stage Z4: the draw's key looked up before the state is set: a record
	 * the device validates runs the whole draw; else the old path below,
	 * which captures one when asked)
	 */
	struct Z4Entry *ze = NULL;
	uint64_t zkey = 0, zls = 0;
	WlD3d8Z4Per per;
	int zcap = 0, fast = 0;

	if (g_z4_armed > 0 && g_z4_on) {
		zkey = zone4_key(d, x);
		zls = zone4_lskey(d);
		*zkey_out = zkey;
		zone4_per_of(d, &per);
		ze = zone4_lookup(&g_z4, zkey);
		zcap = ze == NULL;
		if (!ze && g_z4_churn > 0)
			zone4_churn_note(d, x);
		const struct D3d8Z4Pend *hp =
			g_z4h_armed ? d3d8_zone4_pending() : NULL;
		/*
		 * (a draw the hoist chose for its dry check is Z4's dry check's
		 * too)
		 */
		fast = ze && (hp && hp->dry ? 0 :
					      (!g_z4_dry ||
					       ++g_z4.dry_tick < g_z4_dry));
		if (ze && !fast)
			g_z4.dry_tick = 0;
		if (fast) {
			int valid = L.valid, recap = 0, ran = 0;

			if (g_z4h_fail.valid) {
				/*
				 * (the hoist's run of this record refused it:
				 * the world set again there; the capture it
				 * asks for is made here)
				 */
				recap = g_z4h_fail.recap;
				g_z4h_fail.valid = 0;
			} else {
				zone4_world_prep(g_dev, d->u.wv, d->proj,
						 &valid, L.wv, L.proj, 0);
				L.valid = valid;
				/* the run alone, timed for either log */
				const uint64_t tr =
					g_z4r_armed && (g_z4_log || g_z4r_log) ?
						gfx_now_ns() :
						0;
				ran = zone4_run_draw(&g_z4, g_dev, x, ze,
						     d->u.wv, zls, &per, prim,
						     n, wl_gx_frame_index(),
						     &g_zst, &recap);
				if (tr && ran) {
					const int rw = wl_d3d8_z4raw_used();

					g_z4rc.run_ns[rw] += gfx_now_ns() - tr,
						g_z4rc.run_n[rw]++;
				}
			}
			if (ran)
				return memcpy(L.wv, d->u.wv, 64), 1;
			/*
			 * (refused: the device's world is the draw's where the
			 * run got so far; set again, so that L tells the truth)
			 */
			wl_d3d8_set_transform(g_dev, 6, d->u.wv);
			memcpy(L.wv, d->u.wv, 64);
			zcap = recap;
		}
	}
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	if (!L.valid || L.fvf != fvf || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, fvf);
		L.fvf = fvf;
		L.decl = NULL;
	}
	int valid = L.valid;

	if (ze && !fast) {
		/*
		 * (the dry check of a hit: the world and projection as the old
		 * path gives them, then the run and begin's draw)
		 */
		zone4_world_prep(g_dev, d->u.wv, d->proj, &valid, L.wv, L.proj,
				 1);
		L.valid = valid;
		const int dr = zone4_dry(&g_z4, g_dev, x, ze, d->u.wv, zls,
					 &per, prim, n, wl_gx_frame_index(),
					 &g_zst);
		memcpy(L.wv, d->u.wv, 64);
		if (dr)
			return 1;
	}
	if (zcap && g_z4_armed > 0 && g_z4_on) {
		/*
		 * (z4neg 2: a draw outside the zone's body, the effects'
		 * element meshes, has a churn slot; the body's never)
		 */
		const uint32_t cid = g_z4.neg_on >= 2 && !gxworld_body() ?
					     zone4_churn_id(x) :
					     0u;
		(void)zone4_arm_x(&g_z4, g_dev, zkey, x->owner, zls, cid);
	}
	/*
	 * (the world and projection where they changed, Z3's run first:
	 * gfx_gx_zone.h, gxzone3-test runs the same)
	 */
	const int r = zone3_world_draw(g_dev, x, prim, n, wl_gx_frame_index(),
				       &g_zst, &g_z3st, z3 && g_z4_armed <= 0,
				       g_z3_dry, d->u.wv, d->proj, &valid, L.wv,
				       L.proj);
	L.valid = valid;
	g_z4.caller = gxworld_body();
	/* (the capture begin made, kept; none when begin was not reached) */
	zone4_done(&g_z4);
	return r;
}

/*
 * (host/levers.inc, FFXI_LEVER_AB's window measured (end 0) and closed (end 1),
 * window n) the [gxzone3] window line: zone_draw's figures in the window by the
 * lever's state, beside the [lever] window line
 */
void gfx_gx_zone3_window(int end, int n)
{
	static struct GxZone3Clock at;
	static int open = -1;

	if (g_z3_armed <= 0)
		return;
	if (!end) {
		at = g_z3c;
		open = n;
		return;
	}
	if (open != n || !(g_z3_log || g_log))
		return;
	char t[400];

	zone3_clock_text(t, sizeof(t), &g_z3c, &at, 1);
	rt_log("[gxzone3] window %d: %s\n", n, t);
	open = -1;
}

/*
 * the [gxzone4raw] clock's text: zone_draw's draws and time by the lever's
 * state, and the run alone (the state's list call and the draw's own loads, the
 * vertex list's call: the figure the plan's gate reads) by what it did
 */
static int zone4raw_clock_text(char *out, size_t size,
			       const struct GxZ4RawClock *now,
			       const struct GxZ4RawClock *then)
{
	int at = 0;

	if (size)
		out[0] = 0;
	for (int k = 1; k >= 0 && at >= 0 && (size_t)at < size; --k) {
		const uint64_t f = now->frames[k] - then->frames[k],
			       d = now->draws[k] - then->draws[k],
			       r = now->runs[k] - then->runs[k];
		const uint64_t ns = now->ns[k] - then->ns[k],
			       rn = now->run_n[k] - then->run_n[k],
			       rns = now->run_ns[k] - then->run_ns[k];
		if (!f && !rn)
			continue;
		at += snprintf(
			out + at, size - (size_t)at,
			"%s%s: %llu frames, zone draws %.1f a frame (runs %.1f), zone_draw %.2f ms a frame, %.1f us a draw; the run %.1f us a hit (%.1f a frame)",
			at ? "; " : "", k ? "raw lists" : "level 1",
			(unsigned long long)f, f ? (double)d / (double)f : 0.0,
			f ? (double)r / (double)f : 0.0,
			f ? (double)ns / (double)f / 1e6 : 0.0,
			d ? (double)ns / (double)d / 1e3 : 0.0,
			rn ? (double)rns / (double)rn / 1e3 : 0.0,
			f ? (double)rn / (double)f : 0.0);
	}
	if (!at && size)
		at = snprintf(out, size, "no frames");
	return at;
}

/* (host/levers.inc) the [gxzone4raw] window line */
void gfx_gx_zone4raw_window(int end, int n)
{
	static struct GxZ4RawClock at;
	static int open = -1;

	if (!g_z4r_armed)
		return;
	if (!end) {
		at = g_z4rc;
		open = n;
		return;
	}
	if (open != n || !(g_z4r_log || g_z4_log))
		return;
	char t[700];

	zone4raw_clock_text(t, sizeof(t), &g_z4rc, &at);
	WlD3d8Z4RawStats s;

	wl_d3d8_z4raw_stats(&s);
	rt_log("[gxzone4raw] window %d: %s; raw runs %llu, fell back to the record's setters %llu\n",
	       n, t, (unsigned long long)s.runs,
	       (unsigned long long)s.fell_back);
	open = -1;
}

/*
 * (host/levers.inc, FFXI_LEVER_AB's window measured (end 0) and closed (end 1),
 * window n) the [gxzone4] window line
 */
void gfx_gx_zone4_window(int end, int n)
{
	static struct GxZone4Clock at;
	static int open = -1;

	if (g_z4_armed <= 0)
		return;
	if (!end) {
		at = g_z4c;
		open = n;
		return;
	}
	if (open != n || !(g_z4_log))
		return;
	char t[400];

	zone4_clock_text(t, sizeof(t), &g_z4c, &at, 1);
	rt_log("[gxzone4] window %d: %s\n", n, t);
	open = -1;
}

/*
 * --- stage B (FFXI_GX_CHARS=2): host/gxchars.c walks the mesh itself
 *
 * A group packet is one state's run of primitives, for both halves of a
 * mirrored mesh. One external draw covers the group: by index through one
 * display list of every op, or gathered op by op. Opaque groups draw half 0
 * then half 1; blended ones keep the game's order. A point light or the
 * device's refusal falls back to one op at a time.
 */
static struct {
	uint64_t groups, ops, halves, repoints, lists_made, list_calls, per_op,
		fallback_ops, nothing;
} g_nbst;
static void count_lit(const GfxDraw *d, uint32_t n);

static void native_fallback_x(const struct GfxNative *x, uint32_t n,
			      uint32_t prim, const uint32_t *idx, uint32_t lo,
			      uint32_t hi)
{
	uint32_t vbytes = (hi - lo + 1) * 32;
	uint8_t *s = scratch(vbytes + n * 2);

	if (!s) {
		g_nst.no_scratch++;
		return;
	}
	gfx_native_guest(x->pos, x->nrm, x->tex, lo, hi, idx, n, s, s + vbytes);
	wl_d3d8_set_vertex_shader(g_dev, NULL);
	wl_d3d8_set_fvf(g_dev, 0x112u); /* XYZ | NORMAL | TEX1 */
	wl_d3d8_set_base_vertex(g_dev, 0);
	wl_d3d8_draw_indexed_vertices_up(g_dev, prim, n, va_of(s + vbytes),
					 va_of(s), 32);
	g_nst.fallback++;
	g_nbst.fallback_ops++;
}

static void native_ext_of(const struct GfxNative *x, WlD3d8External *e)
{
	memset(e, 0, sizeof(*e));
	e->position = x->pos;
	e->normal = x->nrm;
	e->texcoord = x->tex;
	e->position_stride = 12;
	e->normal_stride = 12;
	e->texcoord_stride = 8;
	if (x->box) {
		e->box_known = true;
		memcpy(e->box_lo, x->box, 12);
		memcpy(e->box_hi, x->box + 3, 12);
	}
	e->gather = g_native_gather != 0;
}

static void native_commit(const struct GfxNative *x)
{
	if (x && x->committed && !*x->committed) {
		native_written(x->pos, x->nverts * 12);
		native_written(x->nrm, x->nverts * 12);
		*x->committed = 1;
		g_nst.commits++,
			g_nst.commit_kb += (x->nverts * 24 + 1023) >> 10;
	}
}

/*
 * the group's display list under the layout begun (the slot's, else recorded
 * now): NULL none
 */
static struct NativeList *native_group_list(const struct GfxNative *x)
{
	if (!x->list)
		return NULL;
	struct NativeList *l = (struct NativeList *)*x->list;

	for (struct NativeList *k = l; k; k = k->alt)
		if (k->gl.shape == wl_gx_direct_list_shape() && k->gl.bytes)
			return k;
	enum { MAXOPS = 64 };
	if (x->nops > MAXOPS)
		return NULL;
	uint32_t prims[MAXOPS], counts[MAXOPS];
	const uint32_t *idx[MAXOPS];

	for (uint32_t i = 0; i < x->nops; ++i)
		prims[i] = x->ops[i].prim == 4 ? 5u : 6u,
		counts[i] = x->ops[i].count, idx[i] = x->idx + x->ops[i].first;
	uint32_t room = wl_d3d8_external_room_n(g_dev, x->nops, prims, counts);
	struct NativeList *nl =
		room ? (struct NativeList *)calloc(1, sizeof(*nl)) : NULL;

	if (nl)
		nl->mem = list_mem(room);
	if (nl && nl->mem &&
	    wl_d3d8_external_record_n(g_dev, x->nops, prims, idx, counts,
				      nl->mem, room, &nl->gl)) {
		nl->bytes = room;
		nl->gx_frame = wl_gx_frame_index();
		g_nst.list_bytes += room, g_nst.lists_made++,
			g_nbst.lists_made++;
		if (l) {
			native_release(l->alt);
			l->alt = NULL;
		}
		nl->alt = l;
		*x->list = nl;
		return nl;
	}
	if (nl) {
		list_mem_free(nl->mem);
		free(nl);
	}
	return NULL;
}

/*
 * At FFXI_GX_TRACE's frame, one log line per character draw ("[gx] grp k:" for
 * groups, "[gx] chr k:" for single draws): the path taken, halves, ops, arrays,
 * the lighting state, stages 0 and 1, and the device's draw number for
 * FFXI_GX_DTRACE. The GX registers themselves come from FFXI_GX_REC.
 */
static uint32_t g_chr_k;
static uint64_t g_chr_frame = ~0ull;
static const char *g_grp_path;
static int g_grp_gathered, g_grp_list;
static uint32_t dev_next_draw(void)
{
	WlD3d8Stats ds;

	wl_d3d8_stats(g_dev, &ds);
	return ds.draws + 1u;
}
static void chr_trace(const GfxDraw *d, const char *kind, const char *path,
		      uint32_t devdraw, int gathered, int list, uint32_t nidx_a)
{
	const struct GfxNative *x = d->native;

	if (g_chr_frame != g_frames_total) {
		g_chr_frame = g_frames_total;
		g_chr_k = 0;
	}
	uint32_t nidx = 0;

	for (uint32_t i = 0; i < x->nops; ++i)
		nidx += x->ops[i].count;
	if (!x->nops)
		nidx = nidx_a; /* (stage A: the draw's indices) */
	char line[1400];
	int n = snprintf(
		line, sizeof(line),
		"[gx] %s %u: %s halves %u nops %u nidx %u nverts %u pos %p/%p nrm %p/%p tex %p gathered %d list %d interleave %u resend %u chars %u lit %u nlights %u tf %08x amb %.3f %.3f %.3f md %.3f %.3f %.3f ma %.3f %.3f %.3f me %.3f %.3f %.3f",
		kind, (unsigned int)g_chr_k++, path, x->half ? 2u : 1u,
		(unsigned int)x->nops, (unsigned int)nidx,
		(unsigned int)x->nverts, (const void *)x->pos,
		x->half ? (const void *)x->half->pos : NULL,
		(const void *)x->nrm,
		x->half ? (const void *)x->half->nrm : NULL,
		(const void *)x->tex, gathered, list,
		(unsigned int)x->interleave, (unsigned int)x->resend,
		(unsigned int)d->chars, (unsigned int)d->vs.lighting,
		(unsigned int)d->vs.nlights, (unsigned int)argb(d->u.tfactor),
		(double)d->u.ambient[0], (double)d->u.ambient[1],
		(double)d->u.ambient[2], (double)d->u.mat_d[0],
		(double)d->u.mat_d[1], (double)d->u.mat_d[2],
		(double)d->u.mat_a[0], (double)d->u.mat_a[1],
		(double)d->u.mat_a[2], (double)d->u.mat_e[0],
		(double)d->u.mat_e[1], (double)d->u.mat_e[2]);
	for (uint32_t i = 0; i < d->vs.nlights && i < GFX_NLIGHTS && n > 0 &&
			     (size_t)n < sizeof(line);
	     ++i) {
		const GfxLight *l = &d->u.light[i];

		n += snprintf(line + n, sizeof(line) - (size_t)n,
			      " L%u t%u d %.3f %.3f %.3f a %.3f %.3f %.3f",
			      (unsigned int)i,
			      (unsigned int)d->vs.light_type[i],
			      (double)l->diffuse[0], (double)l->diffuse[1],
			      (double)l->diffuse[2], (double)l->ambient[0],
			      (double)l->ambient[1], (double)l->ambient[2]);
	}
	for (int i = 0;
	     i < 2 && i < d->fs.nstages && n > 0 && (size_t)n < sizeof(line);
	     ++i) {
		const GfxStage *st = &d->fs.st[i];
		const GfxTex *t = L.tex[i];

		n += snprintf(
			line + n, sizeof(line) - (size_t)n,
			" s%d c %u(%02x,%02x) a %u(%02x,%02x) tex %08x key %08x fmt %x format %08x%s",
			i, st->cop, st->ca1, st->ca2, st->aop, st->aa1, st->aa2,
			t ? (unsigned int)t->im.data_va : 0u,
			(unsigned int)L.tex_at[i],
			t ? (unsigned int)t->fmt : 0u,
			t ? (unsigned int)t->im.format : 0u,
			t && t->use == GFX_USE_SAMPLE && g_fake > 0 ? " fake" :
								      "");
	}
	if (n > 0 && (size_t)n < sizeof(line))
		snprintf(line + n, sizeof(line) - (size_t)n, " devdraw %u",
			 (unsigned int)devdraw);
	rt_log("%s\n", line);
}

static void native_group_body(const GfxDraw *d, WlD3d8VertexShader *decl);
static void native_group_body_x(const GfxDraw *d, WlD3d8VertexShader *decl);
/*
 * the key of a group's record: the packet's fields the state set reads
 * (zone4_key's recipe over the GfxDraw, the charslist key's: the values a group
 * loads at each run, the lights, the ambient and material, the texture factor,
 * the fog's values and colour, left out), not the mesh's identity (the record
 * holds no geometry: segments of one state share it)
 */
static uint64_t cpkt_key(const GfxDraw *d, int halves, int pal)
{
	struct Z4Hash h = { 0x3C6EF372u, 0xA54FF53Au };
	const GfxFsKey *k = &d->fs;
	const int n = k->nstages > 4 ? 4 : k->nstages;

	z4h_put(&h, &d->vs, sizeof(d->vs));
	z4h_put(&h, k, sizeof(*k));
	z4h_put(&h, &d->pipe, sizeof(d->pipe));
	z4h_put(&h, &d->depth, sizeof(d->depth));
	for (int i = 0; i < n; ++i) {
		GfxTex *t = k->st[i].tex == 1 ? d->tex[i] : NULL;

		if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
			  t->use == GFX_USE_DEPTH))
			t = NULL;
		z4h_ptr(&h, t);
		if (t)
			z4h_u32(&h, t->im.key), z4h_u32(&h, t->w),
				z4h_u32(&h, t->h), z4h_u32(&h, t->linear);
		z4h_put(&h, &d->samp[i], sizeof(d->samp[i]));
		if (d->vs.ttf[i] & 0x7F)
			z4h_put(&h, d->u.texm[i], 64);
	}
	z4h_u32(&h, d->cull), z4h_u32(&h, (uint32_t)d->zbias),
		z4h_u32(&h, (uint32_t)halves | (pal ? 0x100u : 0u));
	z4h_put(&h, &d->u.params[1], 4); /* (alpha ref) */
	const uint64_t v = z4h_done(&h);

	return v ? v : 2;
}
/*
 * the half the whole path's group took: its record's (a capture taken), else
 * its light set's (the front's key), 0 unlit; -1 none known
 */
static int cpkt_half_now(void)
{
	if (g_cpk->took_slot) {
		const struct Z4Entry *e = (const struct Z4Entry *)zp_get(
			g_cpk->tab, g_cpk->took_slot, g_cpk->took_gen);
		if (e)
			return wl_d3d8_z4_rec_half(e->rec) ? 1 : 0;
	}
	return g_cpk->pend_lkey ? wl_d3d8_cpkt_set_half(g_cpk->pend_lkey) : 0;
}
/*
 * the palette's steps around each half's list call (gfx_gx_palskin.h's struct
 * PalskinHook): before the first, the dry check's matrices; after the first,
 * the capture taken; after each, the dry check's register files read
 */
static void cpkt_pal_hook(void *ctx, unsigned int h, unsigned int halves,
			  int after)
{
	if (!g_cpk)
		return;
	if (!after) {
		if (h == 0)
			cpkt_dry_pal(g_cpk, g_dev);
		return;
	}
	if (h == 0)
		cpkt_first(g_cpk, (const GfxDraw *)ctx);
	cpkt_dry_whole(g_cpk, h, halves);
}
static void native_group_body(const GfxDraw *d, WlD3d8VertexShader *decl)
{
	if (__builtin_expect(g_cpk_armed < 0, 0))
		cpkt_arm_env();
	native_group_body_x(d, decl);
	if (g_cpk && (g_cpk->pend || g_cpk->dry_want)) {
		if (g_cpk->pend)
			cpkt_end(g_cpk, cpkt_half_now());
		cpkt_dry_done(g_cpk);
	}
}
static void native_group(const GfxDraw *d, WlD3d8VertexShader *decl)
{
	if (!chrtrace_now()) {
		native_group_body(d, decl);
		return;
	}
	const uint32_t devdraw = dev_next_draw();

	g_grp_path = "ext";
	g_grp_gathered = -1;
	g_grp_list = 0;
	native_group_body(d, decl);
	chr_trace(d, "grp", g_grp_path, devdraw, g_grp_gathered, g_grp_list, 0);
}

static void native_group_body_x(const GfxDraw *d, WlD3d8VertexShader *decl)
{
	const struct GfxNative *x = d->native;
	const struct GfxNative *hx[2] = { x, x->half };
	uint32_t halves = x->half ? 2u : 1u;

	if (g_native_gather < 0) {
		g_native_gather = native_gather_default();
		charslist_arm_env();
	}
	g_nbst.groups++;
	g_nbst.ops += x->nops;
	g_nbst.halves += halves;
	for (uint32_t i = 0; i < x->nops; ++i)
		if (x->ops[i].hi >= x->nverts || !x->ops[i].count) {
			/*
			 * (the walk leaves out ops of no primitives, its
			 * compile refuses the rest: counted, not drawn)
			 */
			g_nst.bad_index++;
			g_grp_path = "badindex";
			return;
		}
	int point = 0;

	for (uint32_t i = 0;
	     d->vs.lighting && i < d->vs.nlights && i < GFX_NLIGHTS; ++i)
		point |= d->vs.light_type[i] != 3;
	uint32_t nidx = 0;

	for (uint32_t i = 0; i < x->nops; ++i)
		nidx += x->ops[i].count;
	struct GfxNative skx[2];

	if (x->pal) {
		/*
		 * the group's halves by GX's matrix palette; those it leaves
		 * drawn below from today's arrays, made now by the mesh draw's
		 * skin
		 */
		if (g_cl_on)
			charslist_group(d, x);
		int skinned = 0;
		const int cp = g_cpk && (g_cpk->pend || g_cpk->dry_want);

		if (g_cpk && g_cpk->pend)
			cpkt_begin(g_cpk, g_dev,
				   cpkt_need_key(g_cpk) ?
					   cpkt_key(d, (int)halves, 1) :
					   0);
		const struct PalskinHook hk = { cpkt_pal_hook,
						(void *)(uintptr_t)d };
		const unsigned int left =
			palskin_group(g_dev, x, point, decl != NULL, skx,
				      &skinned, cp ? &hk : NULL);
		if (left && g_cpk && g_cpk->pend)
			cpkt_fell(g_cpk);
		if (!left) {
			g_grp_path = "palette";
			g_st.verts += (uint64_t)nidx * halves;
			if (d->vs.lighting)
				count_lit(d, nidx * halves);
			return;
		}
		if (!skinned) {
			g_grp_path = "palette-dropped";
			return;
		}
		x = &skx[0], hx[0] = x, hx[1] = x->half,
		halves = x->half ? 2u : 1u;
	}
	if (!decl) {
		if (g_cl_on)
			g_cl->w.no_decl++;
		for (uint32_t i = 0; i < x->nops; ++i)
			for (uint32_t h = 0; h < halves; ++h) {
				const struct GfxNativeOp *o = &x->ops[i];

				native_fallback_x(hx[h], o->count,
						  xb_prim(o->prim),
						  x->idx + o->first, o->lo,
						  o->hi);
			}
		L.decl = NULL;
		L.fvf = 0x112u;
		g_grp_path = "fallback";
		return;
	}
	if (point) {
		/* (a point light: each draw's own box, as stage A's) */
		g_nbst.per_op++;
		if (g_cl_on)
			g_cl->w.point++;
		g_grp_path = "point";
		int fell = 0;

		for (uint32_t i = 0; i < x->nops; ++i)
			for (uint32_t h = 0; h < halves; ++h) {
				const struct GfxNativeOp *o = &x->ops[i];

				if (fell)
					/*
					 * (the fallback's FVF put back for the
					 * next)
					 */
					wl_d3d8_set_vertex_shader(g_dev, decl),
						fell = 0;
				struct GfxNative one = *hx[h];

				one.tex = x->tex, one.nverts = x->nverts,
				one.list = NULL, one.nops = 0, one.half = NULL;
				GfxDraw dd;
				/* (native_draw reads its arrays alone) */
				memcpy(&dd, d, sizeof(dd));
				dd.native = &one;
				if (!native_draw(
					    &dd, o->count, xb_prim(o->prim),
					    x->idx + o->first, o->lo, o->hi)) {
					native_fallback_x(&one, o->count,
							  xb_prim(o->prim),
							  x->idx + o->first,
							  o->lo, o->hi);
					fell = 1;
				}
			}
		if (fell) {
			L.decl = NULL;
			L.fvf = 0x112u;
		}
		g_st.verts += (uint64_t)nidx * halves;
		if (d->vs.lighting)
			count_lit(d, nidx * halves);
		return;
	}
	if (g_cl_on && !d->native->pal)
		charslist_group(d, x);
	if (g_cpk && g_cpk->pend)
		cpkt_begin(g_cpk, g_dev,
			   cpkt_need_key(g_cpk) ? cpkt_key(d, (int)halves, 0) :
						  0);
	WlD3d8External e;

	native_ext_of(x, &e);
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(g_dev, &e, &why)) {
		g_nst.why[why < WL_D3D8_EXT_WHY_COUNT ? why : 0]++;
		if (why == WL_D3D8_EXT_NOTHING) {
			g_nst.nothing++;
			g_nbst.nothing++;
			g_grp_path = "nothing";
			return;
		}
		g_grp_path = "refused";
		for (uint32_t i = 0; i < x->nops; ++i)
			for (uint32_t h = 0; h < halves; ++h) {
				const struct GfxNativeOp *o = &x->ops[i];
				struct GfxNative one = *hx[h];

				one.tex = x->tex;
				one.nverts = x->nverts;
				native_fallback_x(&one, o->count,
						  xb_prim(o->prim),
						  x->idx + o->first, o->lo,
						  o->hi);
			}
		L.decl = NULL;
		L.fvf = 0x112u;
		return;
	}
	const int gathered = wl_d3d8_external_gathered(g_dev);

	g_grp_gathered = gathered;
	if (!gathered)
		for (uint32_t h = 0; h < halves; ++h)
			native_commit(hx[h]);
	if (x->pos != g_native_last_pos) {
		wl_gx_direct_arrays_changed();
		g_native_last_pos = x->pos;
	}
	uint32_t at = 0; /* (the half the arrays point at) */

	if (x->interleave) {
		for (uint32_t i = 0; i < x->nops; ++i)
			for (uint32_t h = 0; h < halves; ++h) {
				const struct GfxNativeOp *o = &x->ops[i];

				if (h != at) {
					WlD3d8External eh;

					native_ext_of(hx[h], &eh);
					eh.texcoord = x->tex;
					(void)wl_d3d8_external_arrays(g_dev,
								      &eh);
					g_native_last_pos = hx[h]->pos, at = h,
					g_nbst.repoints++;
				}
				wl_d3d8_external_send(g_dev, xb_prim(o->prim),
						      x->idx + o->first,
						      o->count),
					g_nst.sent++;
			}
	} else {
		struct NativeList *l = !gathered ? native_group_list(x) : NULL;

		for (uint32_t h = 0; h < halves; ++h) {
			if (h != at) {
				WlD3d8External eh;

				native_ext_of(hx[h], &eh);
				eh.texcoord = x->tex;
				(void)wl_d3d8_external_arrays(g_dev, &eh);
				g_native_last_pos = hx[h]->pos, at = h,
				g_nbst.repoints++;
			}
			if (l && wl_d3d8_external_call(g_dev, &l->gl)) {
				l->gx_frame = wl_gx_frame_index();
				g_nst.list_calls++;
				g_nbst.list_calls++;
				g_grp_list = 1;
				if (g_cpk) {
					if (h == 0)
						cpkt_first(g_cpk, d);
					cpkt_dry_whole(g_cpk, h, halves);
				}
				continue;
			}
			for (uint32_t i = 0; i < x->nops; ++i) {
				const struct GfxNativeOp *o = &x->ops[i];

				wl_d3d8_external_send(g_dev, xb_prim(o->prim),
						      x->idx + o->first,
						      o->count),
					g_nst.sent++;
			}
		}
	}
	wl_d3d8_external_end(g_dev);
	g_nst.draws += x->nops * halves,
		g_nst.indices += (uint64_t)nidx * halves;
	g_st.verts += (uint64_t)nidx * halves;
	if (d->vs.lighting)
		count_lit(d, nidx * halves);
}

/*
 * --- the characters' runtime hit (d3d8.c's d3d8_chars_group: the way's record,
 * the front's values): gfx_draw's prelude for a character group (the target,
 * the resend's mark paid, the counts), the pass's view where the device holds
 * another's (gfx_draw's viewport, scissor and transforms for a native group, as
 * it would give them), each half's arrays written back for GX (native_commit's)
 * and GX's vertex cache emptied by the whole path's rule, then gfx_gx_cpkt.h's
 * cpkt_draw; the books native_group_body and gfx_draw keep for a group drawn
 * (the lists' calls, the halves, the vertices, gx_lights' counts). 0: refused
 * (the segment closed; the front's whole path draws it, gfx_draw's books its)
 */
static struct {
	int pass_ok;
	uint32_t pass;
	int (*blocks)(void *owner, const float P[12], const float N[9], int lit,
		      const float *out[2]);
} g_cpkv;
static int g_cpk_pal = 1;
/*
 * the palette's blocks asked by a timed run: their clock apart from the
 * device's (the composition is the palette's)
 */
static int cpkt_blocks_timed(void *owner, const float P[12], const float N[9],
			     int lit, const float *out[2])
{
	const uint64_t t = gfx_now_ns();
	const int r = g_cpkv.blocks(owner, P, N, lit, out);

	g_cpk->st.run_blocks_ns += gfx_now_ns() - t;
	g_cpk->st.blocks_asked++;
	return r;
}
static int cpkt_run_fn(const struct GfxNative *x, void *rec,
		       const struct D3d8CpktIn *in)
{
	const uint64_t tr0 = g_cpk_log ? gfx_now_ns() : 0;
	struct Z4Entry *e = (struct Z4Entry *)rec;
	const uint32_t halves = x->half ? 2u : 1u;
	/*
	 * a palette group's record is a palette draw's (the way's tag and the
	 * record's key hold the kind: never another)
	 */
	const struct GfxPalSkin *ps = x->pal;
	const int pshape = e ? wl_d3d8_z4_rec_palette(e->rec) : -1;

	if (!g_up || !g_cpk || !e || !x->list || x->interleave ||
	    chrtrace_now() || !use_target() || (ps != NULL) != (pshape >= 0) ||
	    (ps && !g_cpk_pal)) {
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_MISS);
		return g_cpk ? (g_cpk->st.not_armed++, 0) : 0;
	}
	if (g_native_gather < 0) {
		g_native_gather = native_gather_default();
		charslist_arm_env();
	}
	int zero = 1;

	for (int k = 0; k < 16 && zero; ++k)
		zero = in->wv[k] == 0.0f;
	uint32_t nidx = 0;
	int bad = g_native_gather != 0;

	for (uint32_t i = 0; i < x->nops && !bad; ++i)
		bad = x->ops[i].hi >= x->nverts || !x->ops[i].count,
		nidx += x->ops[i].count;
	if (zero || bad) {
		/*
		 * (a world-view of zeros, a bad index, the arrays gathered: the
		 * whole path's own counts and returns)
		 */
		g_cpk->st.wv_zero += zero;
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	if (g_zpkt.ext & 4u)
		/*
		 * (gfx_draw's first step: a zone fallback's name not carried to
		 * this draw)
		 */
		wl_d3d8_litkeep_cancel();
	if (!wl_d3d8_pkt_open() || !g_cpkv.pass_ok || g_cpkv.pass != in->pass) {
		/*
		 * (the pass's view: gfx_draw's for a native group, where the
		 * device holds another)
		 */
		static const int32_t none[4] = { 0, 0, 0, 0 };

		if (!L.valid || g_view_stale ||
		    memcmp(L.vp, in->vp, sizeof(L.vp))) {
			WlD3d8Viewport v = { in->vp[0], in->vp[1], in->vp[2],
					     in->vp[3], 0,	   1 };
			memcpy(&v.min_z, &in->vp[4], 4);
			memcpy(&v.max_z, &in->vp[5], 4);
			wl_d3d8_set_viewport(g_dev, &v);
			memcpy(L.vp, in->vp, sizeof(L.vp));
		}
		if (!L.valid || g_view_stale ||
		    memcmp(L.scissor, none, sizeof(L.scissor))) {
			wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
			memcpy(L.scissor, none, sizeof(L.scissor));
		}
		g_view_stale = 0;
		if (!L.valid || memcmp(L.proj, in->proj, sizeof(L.proj))) {
			wl_d3d8_set_transform(g_dev, 6, in->wv);
			wl_d3d8_set_transform(g_dev, 0, IDENTITY);
			wl_d3d8_set_transform(g_dev, 1, in->proj);
			memcpy(L.wv, in->wv, sizeof(L.wv));
			memcpy(L.proj, in->proj, sizeof(L.proj));
		}
		g_cpkv.pass = in->pass;
		g_cpkv.pass_ok = 1;
	}
	const struct GfxNative *hx[2] = { x, x->half };
	const WlD3d8Z4Per per = { in->fog[0], in->fog[1], in->fog[2],
				  argb(in->fogcolor), argb(in->tfactor) };
	WlD3d8CpktIn din;

	memset(&din, 0, sizeof(din));
	din.world = in->wv, din.inst = in->inst, din.pass = in->pass,
	din.zbias = in->zbias, din.lkey = in->lkey, din.per = &per;
	din.texcoord = x->tex;
	din.halves = (uint8_t)halves;
	WlGxDirectList pl;
	uint32_t refs = 0;

	if (ps) {
		uint32_t bytes = 0, prims = 0;
		const void *data = ps->list(ps->owner, x->pal_seg,
					    (uint32_t)pshape, &bytes, &prims,
					    &refs);
		if (!data || !bytes) {
			g_cpk->st.no_list++;
			wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_MISS);
			return 0;
		}
		memset(&pl, 0, sizeof(pl));
		pl.data = data, pl.bytes = bytes, pl.primitives = prims,
		pl.vertices = refs, pl.shape = wl_d3d8_z4_rec_shape(e->rec);
		din.list = &pl;
		din.blocks = ps->blocks;
		din.owner = ps->owner;
		if (tr0)
			g_cpkv.blocks = ps->blocks,
			din.blocks = cpkt_blocks_timed;
		for (uint32_t h = 0; h < halves; ++h) {
			din.position[h] = ps->pos;
			din.normal[h] = ps->nrm;
		}
	} else {
		for (uint32_t h = 0; h < halves; ++h)
			native_commit(hx[h]);
		din.inval0 = x->pos != g_native_last_pos;
		for (uint32_t h = 0; h < halves; ++h) {
			din.position[h] = hx[h]->pos;
			din.normal[h] = hx[h]->nrm;
		}
	}
	unsigned int why = 0;
	const uint64_t tr1 = tr0 ? gfx_now_ns() : 0,
		       bl0 = g_cpk->st.run_blocks_ns;
	const int r = cpkt_draw(g_cpk, g_dev, x, e, &din, in->dry, &why);

	if (tr0) {
		const uint64_t bl = g_cpk->st.run_blocks_ns - bl0,
			       dv = gfx_now_ns() - tr1;
		g_cpk->st.run_prep_ns += tr1 - tr0,
			g_cpk->st.run_dev_ns += dv > bl ? dv - bl : 0,
			g_cpk->st.run_timed++;
	}
	if ((r || in->dry) && why == WL_D3D8_PKT_OK) {
		/*
		 * (the device's world the instance's (the instance slot set
		 * it), its arrays the last half's; a palette group's leave the
		 * arrays last drawn as its whole path does)
		 */
		memcpy(L.wv, in->wv, sizeof(L.wv));
		if (!ps)
			g_native_last_pos = hx[halves - 1]->pos;
	} else if (!r) {
		/*
		 * (refused: the device's world the group's whether or not the
		 * run reached the instance slot, so that L tells the truth:
		 * z4h_run_e's rule)
		 */
		wl_d3d8_set_transform(g_dev, 6, in->wv);
		memcpy(L.wv, in->wv, sizeof(L.wv));
	}
	if (!r)
		return 0;
	if (g_drawkinds)
		g_st.kind[GXK_CHARS]++;
	g_crowd.chars++;
	/*
	 * (the hit's state its record's whole: what a resend would send again)
	 */
	g_resend_due = 0;
	g_nbst.groups++;
	g_nbst.ops += x->nops;
	g_nbst.halves += halves;
	if (ps) {
		ps->st->groups++, ps->st->halves += halves,
			ps->st->calls += halves,
			ps->st->refs += (uint64_t)refs * halves;
	} else {
		g_nbst.repoints += halves - 1;
		g_nbst.list_calls += halves;
		g_nst.list_calls += halves, g_nst.draws += x->nops * halves,
			g_nst.indices += (uint64_t)nidx * halves;
	}
	g_st.verts += (uint64_t)nidx * halves;
	g_st.draws++;
	if (in->hd && in->hd->vs.lighting)
		count_lit(in->hd, nidx * halves);
	return 1;
}
static int cpkt_set_half_fn(uint64_t lkey)
{
	return wl_d3d8_cpkt_set_half(lkey);
}
static int cpkt_head_fn(void *rec, GfxDraw *hd)
{
	return cpkt_head(rec, hd);
}
static void cpkt_arm_fn(uint64_t lkey, int cap, int cmp, void *old)
{
	cpkt_arm_next(g_cpk, lkey, cap, cmp, (const struct Z4Entry *)old);
}
static uint32_t cpkt_taken_fn(uint32_t *gen, unsigned int *why)
{
	return cpkt_taken(g_cpk, gen, why);
}
static void cpkt_exit_fn(unsigned int cause)
{
	wl_d3d8_pkt_exit(g_dev, cause);
}
static struct D3d8CpktFns g_cpk_fns = {
	NULL,	     &g_z4_epoch,   cpkt_set_half_fn, cpkt_head_fn, cpkt_run_fn,
	cpkt_arm_fn, cpkt_taken_fn, cpkt_exit_fn,     cpkt_mem
};

static void cpkt_arm_env(void)
{
	if (g_cpk_armed >= 0)
		return;
	g_cpk_armed = 0;
	/* armed and on by default; FFXI_GX_CPKT=0 takes the whole path */
	if (!zone4_env_on("FFXI_GX_CPKT"))
		return;
	zone4_arm_env();
	if (!g_z4_armed) {
		rt_log("[cpkt] not armed: the characters' records are Z4's (FFXI_GX_ZONE4, with Z1 and Z2)\n");
		return;
	}
	const char *kb = getenv("FFXI_GX_CPKT_KB");
	const char *bd = getenv("FFXI_GX_CPKT_BUILD");
	const char *ss = getenv("FFXI_GX_CPKT_SETS");
	const char *dr = getenv("FFXI_GX_CPKT_DRY");
	const char *lg = getenv("FFXI_GX_CPKT_LOG");
	const char *ag = getenv("FFXI_GX_CPKT_AGE");
	const char *m1 = getenv("FFXI_GX_CPKT_MEM1");
	const uint32_t dry = zone4_env("FFXI_GX_CPKT_DRY") ?
				     (uint32_t)strtoul(dr, NULL, 10) :
				     0u;
	g_cpk_log = zone4_env("FFXI_GX_CPKT_LOG") ? atoi(lg) : 0;
	g_cpk_mem1_on = !(m1 && m1[0] == '0');
	int heap = 0;
	struct GxCpkt *c = (struct GxCpkt *)cpkt_mem(sizeof(*c));

	if (!c) {
		c = (struct GxCpkt *)calloc(1, sizeof(*c));
		heap = 1;
	}
	if (!c)
		return;
	cpkt_init_a(c, (kb && atoi(kb) > 0 ? (uint32_t)atoi(kb) : 192u) << 10,
		    bd && atoi(bd) > 0 ? (uint32_t)atoi(bd) : 24u,
		    ss && atoi(ss) > 0 ? (uint32_t)atoi(ss) : 128u, cpkt_mem);
	if (ag && *ag)
		c->age = (uint32_t)strtoul(ag, NULL, 10);
	if (!c->armed) {
		if (heap)
			free(c);
		rt_log("[cpkt] not armed: no memory for its tables\n");
		return;
	}
	/* (gxroom_low's floor, the characters' arrays' first) */
	c->store.room = heap_room_now;
	c->store.floor_bytes = 0;
	c->store.raw = wl_gx_direct_raw_available() ? 1 : 0;
	wl_d3d8_z4_enable(1);
	if (c->store.raw) {
		/*
		 * (the records' raw lists, split into the zone's program and
		 * map store: its cap 192 KB with both, 128 the zone's alone)
		 */
		const char *lk = getenv("FFXI_GX_ZPKT_LIST_KB");

		wl_d3d8_z4raw_arm(1);
		wl_d3d8_z4raw_split(
			true,
			(lk && atoi(lk) > 0 ? (uint32_t)atoi(lk) : 192u) << 10,
			dry > 0 || zone4_env("FFXI_GX_ZPKT_DRY"));
	}
	g_cpk = c;
	g_cpk_fns.tab = c->tab;
	d3d8_cpkt_hook(&g_cpk_fns, dry, g_cpk_log > 0, g_cpk_log);
	{
		const char *pe = getenv("FFXI_GX_CPKT_PAL");

		g_cpk_pal = pe && *pe ? atoi(pe) != 0 : 1;
		d3d8_cpkt_palette(g_cpk_pal);
	}
	g_cpk_armed = 1;
	rt_log("[cpkt] the characters on the packet runtime armed (P3 steps 1 and 3): a stage B group whose way names its record drawn in segments of the zone's protocol, its lists called where GX holds another record's, the instance's matrices, the light set, fog and texture factor where they moved, each half's arrays and the segment's list (a palette group's: the bind columns, each half's block and the segment's palette list); records %u KB, %u captures a frame, %u light sets, the palette groups %s%s%s (FFXI_GX_CPKT_DRY=N, _LOG, _KB, _BUILD, _SETS, _PAL=0; the cpkt and cpktpal levers)\n",
	       c->store.cap >> 10, c->store.build, c->sets,
	       g_cpk_pal ? "on" : "off (FFXI_GX_CPKT_PAL=0)",
	       dry ? ", the dry check on" : "",
	       c->store.raw ?
		       "" :
		       "; no raw lists here (the console's FIFO): every capture \"no lists\"");
}
/*
 * the lever cpkt (host/levers.inc): 1 the runtime, 0 the whole path (the
 * records kept); -1 not armed at boot
 */
int gfx_gx_cpkt_set(int v)
{
	cpkt_arm_env();
	if (g_cpk_armed <= 0)
		return -1;
	if (wl_d3d8_pkt_open())
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_ENTRY);
	return d3d8_cpkt_set(v);
}
int gfx_gx_cpkt_get(void)
{
	cpkt_arm_env();
	return g_cpk_armed > 0 ? d3d8_cpkt_get() : 0;
}
/*
 * the lever cpktpal: 1 the palette groups on the runtime too, 0 theirs the
 * whole path (the records kept); -1 not armed
 */
int gfx_gx_cpktpal_set(int v)
{
	cpkt_arm_env();
	if (g_cpk_armed <= 0)
		return -1;
	if (wl_d3d8_pkt_open())
		wl_d3d8_pkt_exit(g_dev, WL_D3D8_PKT_EXIT_ENTRY);
	g_cpk_pal = v != 0;
	d3d8_cpkt_palette(g_cpk_pal);
	return 0;
}
int gfx_gx_cpktpal_get(void)
{
	cpkt_arm_env();
	return g_cpk_armed > 0 && g_cpk_pal;
}

/*
 * the [cpkt] line every 2 s (FFXI_GX_CPKT_LOG): the front's groups, hits and
 * misses by reason, its clock by part, the back end's runs and captures, the
 * device's draws, sets and segments, the store, the dry check
 */
static struct CpktLog {
	uint64_t since, frames;
	struct D3d8CpktFront f;
	struct GxCpktStats b;
	WlD3d8CpktStats d;
	WlD3d8PktStats p;
} *g_cpk_lg;
static void cpkt_log_due(uint64_t now)
{
	if (!g_cpk_log || !g_cpk)
		return;
	if (!g_cpk_lg)
		g_cpk_lg = (struct CpktLog *)calloc(1, sizeof(*g_cpk_lg));
	if (!g_cpk_lg)
		return;
	struct CpktLog *o = g_cpk_lg;

	if (!o->since) {
		o->since = now;
		o->frames = g_frames_total;
		d3d8_cpkt_stats(&o->f), o->b = g_cpk->st,
					wl_d3d8_cpkt_stats(&o->d),
					wl_d3d8_pkt_stats(&o->p);
		return;
	}
	if (now - o->since < 2000000000ull)
		return;
	struct D3d8CpktFront f;
	WlD3d8CpktStats d;
	WlD3d8PktStats p;

	d3d8_cpkt_stats(&f);
	wl_d3d8_cpkt_stats(&d);
	wl_d3d8_pkt_stats(&p);
	const struct GxCpktStats *b = &g_cpk->st;
	const double fr = (double)(g_frames_total - o->frames ?
					   g_frames_total - o->frames :
					   1);
	char gates[300], miss[300], why[300], nocap[300];
	int at = 0;

	gates[0] = miss[0] = why[0] = nocap[0] = 0;
	for (unsigned int k = 1;
	     d3d8_cpkt_gate_name(k) && at >= 0 && at < (int)sizeof(gates); ++k)
		if (f.gate[k] != o->f.gate[k])
			at += snprintf(gates + at, sizeof(gates) - (size_t)at,
				       "%s%s %.1f", at ? ", " : "",
				       d3d8_cpkt_gate_name(k),
				       (double)(f.gate[k] - o->f.gate[k]) / fr);
	at = 0;
	for (unsigned int k = 0;
	     d3d8_cpkt_miss_name(k) && at >= 0 && at < (int)sizeof(miss); ++k)
		if (f.miss[k] != o->f.miss[k])
			at += snprintf(miss + at, sizeof(miss) - (size_t)at,
				       "%s%s %.1f", at ? ", " : "",
				       d3d8_cpkt_miss_name(k),
				       (double)(f.miss[k] - o->f.miss[k]) / fr);
	at = 0;
	for (unsigned int k = 1;
	     k < WL_D3D8_PKT_WHY_COUNT && at >= 0 && at < (int)sizeof(why); ++k)
		if (b->why[k] != o->b.why[k])
			at += snprintf(why + at, sizeof(why) - (size_t)at,
				       "%s%s %.1f", at ? ", " : "",
				       wl_d3d8_pkt_why_name(k),
				       (double)(b->why[k] - o->b.why[k]) / fr);
	at = 0;
	for (unsigned int k = 1;
	     k < WL_D3D8_Z4_NOCAP_COUNT && at >= 0 && at < (int)sizeof(nocap);
	     ++k)
		if (b->nocap[k] != o->b.nocap[k]) {
			at += snprintf(nocap + at, sizeof(nocap) - (size_t)at,
				       "%s%s %.1f", at ? ", " : "",
				       wl_d3d8_z4_nocap_name(k),
				       (double)(b->nocap[k] - o->b.nocap[k]) /
					       fr);
			if (k != WL_D3D8_Z4_NOCAP_UNARMED)
				continue;
			/*
			 * (unarmed by why: the device's count at begin, the
			 * first test of the indexed rule that held)
			 */
			const char *sep = " (";

			for (unsigned int u = 0;
			     u < WL_D3D8_CPKT_UNARM_COUNT && at >= 0 &&
			     at < (int)sizeof(nocap);
			     ++u)
				if (d.unarmed[u] != o->d.unarmed[u])
					at += snprintf(
						nocap + at,
						sizeof(nocap) - (size_t)at,
						"%s%s %.1f", sep,
						wl_d3d8_cpkt_unarmed_name(u),
						(double)(d.unarmed[u] -
							 o->d.unarmed[u]) /
							fr),
						sep = ", ";
			if (sep[0] == ',' && at >= 0 && at < (int)sizeof(nocap))
				at += snprintf(nocap + at,
					       sizeof(nocap) - (size_t)at, ")");
		}
	const uint64_t hn = f.hit_n - o->f.hit_n, wn = f.whole_n - o->f.whole_n;
	const double hus =
		hn ? (double)(f.hit_ns - o->f.hit_ns) / (double)hn / 1e3 : 0.0;
	double walk_us = 0.0, mesh_us = 0.0;
	uint64_t walk_groups = 0;

	if (gxchars_cpkt_clock)
		gxchars_cpkt_clock(&walk_us, &mesh_us, &walk_groups);
	rt_log("[cpkt] %.1f s, lever %d: a frame: groups %.1f (palette %.1f), hits %.1f (palette %.1f; %.1f us each: the hook %.1f, the runtime %.1f, the notes %.1f), the whole path %.1f (%.1f us each); misses %.1f (%s), gates %s; the walk %.1f us a group (its own, the groups' calls out), %.1f us a mesh outside the walk; runs refused %.1f (%s), no list %.1f; ways made %llu (%llu KB), bound %.1f (again %.1f), full %.1f; negative marks %.2f (skipped %.1f); captures armed %.1f, made %.1f (shared %.1f, kept %.1f), not made: %s, not begun %.2f, no lists %.2f, over the budget %.1f, MEM2's floor %.1f, the cap %.1f, evicted %.1f; tag incomplete %llu%s%s; records %u (%u KB of %u), programs %u, light sets %u (kept %.1f, unknown at the hook %.1f, refused %.1f); device: draws %.1f, halves %.1f; read set: ids made %.2f (moved %.2f), %u ids; light keys made %.1f; dry: %llu, compared %llu, different %llu (read set stale %llu, light key %llu)%s%s; register files %llu, different %llu, unread %llu, second halves %llu different %llu, tag %llu, sets compared %llu different %llu%s%s\n",
	       (double)(now - o->since) * 1e-9, d3d8_cpkt_get(),
	       (double)(f.groups - o->f.groups) / fr,
	       (double)(f.pal_groups - o->f.pal_groups) / fr,
	       (double)(f.hits - o->f.hits) / fr,
	       (double)(f.pal_hits - o->f.pal_hits) / fr, hus,
	       hn ? (double)(f.hook_ns - o->f.hook_ns) / (double)hn / 1e3 : 0.0,
	       hn ? (double)(f.run_ns - o->f.run_ns) / (double)hn / 1e3 : 0.0,
	       hn ? (double)(f.note_ns - o->f.note_ns) / (double)hn / 1e3 : 0.0,
	       (double)wn / fr,
	       wn ? (double)(f.whole_ns - o->f.whole_ns) / (double)wn / 1e3 :
		    0.0,
	       (double)(f.misses - o->f.misses) / fr, miss[0] ? miss : "none",
	       gates[0] ? gates : "none", walk_us, mesh_us,
	       (double)(b->refused - o->b.refused) / fr, why[0] ? why : "none",
	       (double)(b->no_list - o->b.no_list) / fr,
	       (unsigned long long)f.ways_made,
	       (unsigned long long)(f.ways_bytes >> 10),
	       (double)(f.bound - o->f.bound) / fr,
	       (double)(f.rebound - o->f.rebound) / fr,
	       (double)(f.way_full - o->f.way_full) / fr,
	       (double)(f.neg_made - o->f.neg_made) / fr,
	       (double)(f.neg_skipped - o->f.neg_skipped) / fr,
	       (double)(f.cap_armed - o->f.cap_armed) / fr,
	       (double)(b->made - o->b.made) / fr,
	       (double)(b->shared - o->b.shared) / fr,
	       (double)(b->kept - o->b.kept) / fr, nocap[0] ? nocap : "none",
	       (double)(b->unbegun - o->b.unbegun) / fr,
	       (double)(b->nolists - o->b.nolists) / fr,
	       (double)(b->over_build - o->b.over_build) / fr,
	       (double)(b->over_floor - o->b.over_floor) / fr,
	       (double)(b->over_cap - o->b.over_cap) / fr,
	       (double)(b->evicted - o->b.evicted) / fr,
	       (unsigned long long)b->incomplete,
	       b->first[0] ? ", the first: " : "", b->first, g_cpk->store.count,
	       g_cpk->store.bytes >> 10, g_cpk->store.cap >> 10, d.programs,
	       d.sets_live, (double)(d.sets_kept - o->d.sets_kept) / fr,
	       (double)(f.sets_unknown - o->f.sets_unknown) / fr,
	       (double)(d.set_refused - o->d.set_refused) / fr,
	       (double)(d.draws - o->d.draws) / fr,
	       (double)(d.halves - o->d.halves) / fr,
	       (double)(f.rset_made - o->f.rset_made) / fr,
	       (double)(f.rset_moves - o->f.rset_moves) / fr, f.rset_ids,
	       (double)(f.lkey_made - o->f.lkey_made) / fr,
	       (unsigned long long)f.dry, (unsigned long long)f.dry_compared,
	       (unsigned long long)f.dry_different,
	       (unsigned long long)f.dry_rset_stale,
	       (unsigned long long)f.dry_lkey,
	       f.dry_first[0] ? ", the first: " : "", f.dry_first,
	       (unsigned long long)b->dry_compared,
	       (unsigned long long)b->dry_different,
	       (unsigned long long)b->dry_unread,
	       (unsigned long long)b->dry_half_compared,
	       (unsigned long long)b->dry_half_different,
	       (unsigned long long)b->dry_tag,
	       (unsigned long long)d.sets_compared,
	       (unsigned long long)d.sets_different,
	       b->dry_first[0] ? "; the first register: " : "", b->dry_first);
	/*
	 * the palette groups' own: the front's, the back end's runs and
	 * captures, the device's draws, the dry check's matrices
	 */
	rt_log("[cpkt] palette (lever %d): a frame: groups %.1f, hits %.1f, misses %.1f, the gate \"palette off\" %.1f; runs asked %.1f, drawn %.1f, refused for the blocks %.1f; captures made %.1f, given up (the palette left the group to the old way) %.1f, records made %.1f; device: palette draws %.1f, halves %.1f, today's records refused for a palette's current matrix %.1f; dry: draws %llu, matrices compared %llu, different %llu\n",
	       gfx_gx_cpktpal_get(),
	       (double)(f.pal_groups - o->f.pal_groups) / fr,
	       (double)(f.pal_hits - o->f.pal_hits) / fr,
	       (double)(f.pal_misses - o->f.pal_misses) / fr,
	       (double)(f.gate[D3D8_CPKT_GATE_PALETTE] -
			o->f.gate[D3D8_CPKT_GATE_PALETTE]) /
		       fr,
	       (double)(b->pal_asked - o->b.pal_asked) / fr,
	       (double)(b->pal_drawn - o->b.pal_drawn) / fr,
	       (double)(b->why[WL_D3D8_PKT_PALETTE] -
			o->b.why[WL_D3D8_PKT_PALETTE]) /
		       fr,
	       (double)(b->pal_made - o->b.pal_made) / fr,
	       (double)(b->pal_fell - o->b.pal_fell) / fr,
	       (double)(d.pal_captured - o->d.pal_captured) / fr,
	       (double)(d.pal_draws - o->d.pal_draws) / fr,
	       (double)(d.pal_halves - o->d.pal_halves) / fr,
	       (double)(d.current_refused - o->d.current_refused) / fr,
	       (unsigned long long)b->dry_pal,
	       (unsigned long long)b->dry_pal_compared,
	       (unsigned long long)b->dry_pal_different);
	{
		/*
		 * the captures not wasted (every refusal before anything
		 * compiled, the key's record bound with nothing captured), the
		 * negative marks and their backoff, the ways' policy, the
		 * store's age, the "scene" misses by reason, the hit's clock by
		 * part
		 */
		char sc[300];

		at = 0;
		sc[0] = 0;
		for (unsigned int k = 0;
		     d3d8_cpkt_scene_name(k) && at >= 0 && at < (int)sizeof(sc);
		     ++k)
			if (f.scene_why[k] != o->f.scene_why[k])
				at += snprintf(sc + at, sizeof(sc) - (size_t)at,
					       "%s%s %.1f", at ? ", " : "",
					       d3d8_cpkt_scene_name(k),
					       (double)(f.scene_why[k] -
							o->f.scene_why[k]) /
						       fr);
		const uint64_t rt = b->run_timed - o->b.run_timed,
			       mn = f.miss_n - o->f.miss_n;
#define CPK_US(x, n) ((n) ? (double)(x) / (double)(n) / 1e3 : 0.0)
		rt_log("[cpkt] waste: a frame: keys made %.1f (not needed %.1f); captures bound to their key's record with nothing captured: at begin %.1f, after the whole path (the set unknown at begin) %.1f; deferred (the set unknown, no record) %.1f; the half another %.2f; refused before compiling: the budget %.1f, MEM2's floor %.1f (stale records given back %.1f), the cap %.1f; negative marks %.2f (for room %.2f), skipped %.1f; first sights: a way taken from the least recently used %.1f, none taken (every way used this frame) %.1f; records aged out %.2f; the scene: %s; hits after the scene's end %.1f; a hit (us): the gates %.1f, the tag and way %.1f, the record and scene %.1f; the run: before the device %.1f, the blocks %.1f (%.2f asked a run), the device %.1f; a miss's front %.1f us\n",
		       (double)(b->keys_made - o->b.keys_made) / fr,
		       (double)(b->keys_skipped - o->b.keys_skipped) / fr,
		       (double)(b->pre_shared - o->b.pre_shared) / fr,
		       (double)(b->post_shared - o->b.post_shared) / fr,
		       (double)(b->deferred - o->b.deferred) / fr,
		       (double)(b->pre_half_diff - o->b.pre_half_diff) / fr,
		       (double)(b->over_build - o->b.over_build) / fr,
		       (double)(b->over_floor - o->b.over_floor) / fr,
		       (double)(b->recycled - o->b.recycled) / fr,
		       (double)(b->over_cap_pre - o->b.over_cap_pre) / fr,
		       (double)(f.neg_made - o->f.neg_made) / fr,
		       (double)(f.neg_room - o->f.neg_room) / fr,
		       (double)(f.neg_skipped - o->f.neg_skipped) / fr,
		       (double)(f.way_full - o->f.way_full) / fr,
		       (double)(f.way_kept - o->f.way_kept) / fr,
		       (double)(b->aged - o->b.aged) / fr,
		       sc[0] ? sc : "no misses",
		       (double)(f.late_hits - o->f.late_hits) / fr,
		       CPK_US(f.hook_gate_ns - o->f.hook_gate_ns, hn),
		       CPK_US(f.hook_tag_ns - o->f.hook_tag_ns, hn),
		       CPK_US(f.hook_rec_ns - o->f.hook_rec_ns, hn),
		       CPK_US(b->run_prep_ns - o->b.run_prep_ns, rt),
		       CPK_US(b->run_blocks_ns - o->b.run_blocks_ns, rt),
		       rt ? (double)(b->blocks_asked - o->b.blocks_asked) /
				       (double)rt :
			    0.0,
		       CPK_US(b->run_dev_ns - o->b.run_dev_ns, rt),
		       CPK_US(f.miss_ns - o->f.miss_ns, mn));
#undef CPK_US
		/*
		 * the memory: what the tables took of MEM1's idle arena (or of
		 * the heap where it had none), the records' and the shared
		 * program and map store's MEM2
		 */
		WlD3d8Z4SplitStats ss;

		wl_d3d8_z4raw_split_stats(&ss);
		struct XiHeapRoom hr;

		xi_heap_room(&hr);
		const unsigned int m1left = hr.unclaimed1 >> 10;

		rt_log("[cpkt] memory: MEM1's idle arena %llu KB taken by the tables (%llu KB asked of it when it had none: the heap's), %u KB left; the tables: the back end %u KB, the handles %u KB, the device's programs and light sets %u KB, the front's %llu KB (ways: %llu live, %llu KB pooled); MEM2: records %u KB (%u, cap %u KB), the program and map store %u KB (%u P, %u M lists; the zone's and the characters', cap %u KB)\n",
		       (unsigned long long)(g_cpk_mem1 >> 10),
		       (unsigned long long)(g_cpk_mem1_short >> 10), m1left,
		       (unsigned int)(sizeof(*g_cpk) >> 10),
		       (unsigned int)(sizeof(*g_cpk->tab) >> 10),
		       d.table_bytes >> 10,
		       (unsigned long long)(f.front_bytes >> 10),
		       (unsigned long long)f.ways_live,
		       (unsigned long long)(f.ways_pool_bytes >> 10),
		       g_cpk->store.bytes >> 10, g_cpk->store.count,
		       g_cpk->store.cap >> 10,
		       (ss.bytes[0] + ss.bytes[1]) >> 10, ss.lists[0],
		       ss.lists[1], ss.cap >> 10);
	}
	if (g_cpk_log >= 2) {
		char pe[300];

		at = 0;
		pe[0] = 0;
		for (unsigned int r = 0; r < WL_D3D8_PKT_EXIT_COUNT &&
					 at >= 0 && at < (int)sizeof(pe);
		     ++r)
			if (p.exits[r] != o->p.exits[r])
				at += snprintf(
					pe + at, sizeof(pe) - (size_t)at,
					"%s%s %.1f", at ? ", " : "",
					wl_d3d8_pkt_exit_name(r),
					(double)(p.exits[r] - o->p.exits[r]) /
						fr);
		rt_log("[cpkt] step 0: a frame: segments %.1f (both kinds), ended by: %s; CONT %.1f, lists called %.1f, loads: position %.1f, light sets %.1f, normal matrices %.1f, fog %.1f, REG2 %.1f; instances %.1f, classes %.1f; the walk's groups %llu\n",
		       (double)(p.enters - o->p.enters) / fr,
		       pe[0] ? pe : "none", (double)(p.cont - o->p.cont) / fr,
		       (double)(p.lists_called - o->p.lists_called) / fr,
		       (double)(p.pos_loads - o->p.pos_loads) / fr,
		       (double)(p.set_loads - o->p.set_loads) / fr,
		       (double)(p.nrm_loads - o->p.nrm_loads) / fr,
		       (double)(p.fog_loads - o->p.fog_loads) / fr,
		       (double)(p.reg2_loads - o->p.reg2_loads) / fr,
		       (double)(p.inst_made - o->p.inst_made) / fr,
		       (double)(p.class_made - o->p.class_made) / fr,
		       (unsigned long long)walk_groups);
	}
	o->since = now, o->frames = g_frames_total, o->f = f, o->b = *b,
	o->d = d, o->p = p;
}

/*
 * gx_lights' refusals of a lit draw, each counted (more than 5 lights,
 * specular, a material source that is a colour the vertices have, a light that
 * is not directional)
 */
static void count_lit(const GfxDraw *d, uint32_t n)
{
	int dif = d->vs.el[GFX_R_DIFFUSE].used,
	    spe = d->vs.el[GFX_R_SPECULAR].used;
	uint8_t srcs[3] = { d->vs.src_diffuse, d->vs.src_ambient,
			    d->vs.src_emissive };
	int many = d->vs.nlights > 5, spec = d->vs.specular != 0, vcol = 0,
	    point = 0;
	for (int k = 0; k < 3; ++k)
		vcol |= (srcs[k] == 1 && dif) || (srcs[k] == 2 && spe);
	for (uint32_t i = 0; i < d->vs.nlights && i < GFX_NLIGHTS; ++i)
		/* (D3DLIGHT_DIRECTIONAL alone is GX's) */
		point |= d->vs.light_type[i] != 3;
	g_st.lit_verts += n;
	if (many | spec | vcol | point)
		g_st.cpu_lit_verts += n;
	g_st.why_many += many ? n : 0;
	g_st.why_spec += spec ? n : 0;
	g_st.why_vcol += vcol ? n : 0;
	g_st.why_point += point ? n : 0;
}

/*
 * --- the ground shadow as one external draw: an actor's records, each a mesh's
 * world, culling and triangles, the state set once as every draw's (set_stages,
 * set_raster, set_lighting, the FVF, the transforms of the first record), the
 * device's direct external draw begun once, then for each record its world and
 * culling within the draw (wl_d3d8_external_world, _cull: GX's position matrix
 * and projection, its culling) and its vertices sent from the host's words; one
 * end. A world the device will not take within the draw (the depth of another
 * kind): the draw ended and begun again at it. Refused at the first begin:
 * nothing drawn here (result[0] 0), the caller's old path draws each record.
 * ---
 */
static struct {
	uint64_t packets, records, tris, again, dropped, refused, nothing;
	uint32_t why[WL_D3D8_EXT_WHY_COUNT];
} g_shs;

static int shadow_draw(const GfxDraw *d, uint32_t fvf)
{
	const struct GfxNative *x = d->native;

	if (!L.valid || g_view_stale || memcmp(L.vp, d->vp, sizeof(L.vp))) {
		WlD3d8Viewport v = { d->vp[0], d->vp[1], d->vp[2],
				     d->vp[3], 0,	 1 };
		memcpy(&v.min_z, &d->vp[4], 4);
		memcpy(&v.max_z, &d->vp[5], 4);
		wl_d3d8_set_viewport(g_dev, &v);
		memcpy(L.vp, d->vp, sizeof(L.vp));
	}
	if (!L.valid || g_view_stale ||
	    memcmp(L.scissor, d->scissor, sizeof(L.scissor))) {
		if (d->scissor[2] > 0) {
			int32_t r[1][4] = { { d->scissor[0], d->scissor[1],
					      d->scissor[0] + d->scissor[2],
					      d->scissor[1] + d->scissor[3] } };
			wl_d3d8_set_scissors(g_dev, 1, 0,
					     (const int32_t (*)[4])r);
		} else
			wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
		memcpy(L.scissor, d->scissor, sizeof(L.scissor));
	}
	g_view_stale = 0;
	for (int i = 0; i < 4; ++i)
		g_half[i] = -1;
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	if (!L.valid || L.fvf != fvf || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, fvf);
		L.fvf = fvf;
		L.decl = NULL;
	}
	if (!L.valid || memcmp(L.wv, d->u.wv, sizeof(L.wv)) ||
	    memcmp(L.proj, d->proj, sizeof(L.proj))) {
		wl_d3d8_set_transform(g_dev, 6, d->u.wv);
		wl_d3d8_set_transform(g_dev, 0, IDENTITY);
		wl_d3d8_set_transform(g_dev, 1, d->proj);
		memcpy(L.wv, d->u.wv, sizeof(L.wv));
		memcpy(L.proj, d->proj, sizeof(L.proj));
	}
	L.valid = 1;
	WlD3d8External e;

	memset(&e, 0, sizeof(e));
	e.direct = true;
	e.has_color = true;
	e.color_hi[0] = e.color_hi[1] = e.color_hi[2] = 1.0f;
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(g_dev, &e, &why)) {
		g_shs.why[why < WL_D3D8_EXT_WHY_COUNT ? why : 0]++;
		x->result[1] = why + 1u;
		if (why == WL_D3D8_EXT_NOTHING)
			return g_shs.nothing++, x->result[0] = 1, 1;
		g_shs.refused++;
		return 0;
	}
	/* (D3DCULL 1 NONE, 2 CW, 3 CCW as the device has them) */
	static const uint32_t cull_of[4] = { 0u, 0u, 0x900u, 0x901u };
	uint32_t last = x->srec[0].cull, drawn = 0, dropped = 0;

	for (uint32_t k = 0; k < x->nsrec; ++k) {
		const struct GfxShadowRec *r = &x->srec[k];

		if (k) {
			unsigned int w = 0;

			if (!wl_d3d8_external_world(g_dev, r->wv, &w)) {
				/*
				 * (the world's depth another kind, or the
				 * draw's state a world cannot move: ended, and
				 * begun at this world)
				 */
				wl_d3d8_external_end(g_dev);
				wl_d3d8_set_transform(g_dev, 6, r->wv);
				wl_d3d8_set_render_state(g_dev,
							 WL_D3D8_RS_CULLMODE,
							 cull_of[r->cull & 3u]);
				x->result[2]++;
				g_shs.again++;
				if (!wl_d3d8_external_begin(g_dev, &e, &why)) {
					dropped = x->nsrec - k;
					break;
				}
			} else if (r->cull != last)
				(void)wl_d3d8_external_cull(
					g_dev, cull_of[r->cull & 3u]);
			last = r->cull;
		}
		WlD3d8External a = e;
		const uint32_t *w = x->sverts + 6u * r->first;

		a.position = w;
		a.color = w + 3;
		a.texcoord = w + 4;
		a.position_stride = a.color_stride = a.texcoord_stride = 24;
		wl_d3d8_external_send_direct(g_dev, &a, 5, r->tris * 3u);
		drawn++;
		g_shs.tris += r->tris;
	}
	wl_d3d8_external_end(g_dev);
	/*
	 * (the device's world and culling are the last drawn record's now: what
	 * L says)
	 */
	memcpy(L.wv, x->srec[x->nsrec - 1 - dropped].wv, sizeof(L.wv));
	L.cull = (uint8_t)last;
	x->result[0] = 1;
	x->result[3] = dropped;
	g_shs.packets++;
	g_shs.records += drawn;
	g_shs.dropped += dropped;
	return 1;
}

/*
 * the packet's counters for the host's line (result[]: refused begins by reason
 * are in the [gx] lines' sum)
 */
void gfx_gx_shadow_stats(uint64_t out[7], uint32_t why[8])
{
	out[0] = g_shs.packets, out[1] = g_shs.records, out[2] = g_shs.tris,
	out[3] = g_shs.again, out[4] = g_shs.dropped, out[5] = g_shs.refused,
	out[6] = g_shs.nothing;
	/* the caller has room for eight reasons */
	if (why)
		for (int i = 0; i < 8; ++i)
			why[i] = i < WL_D3D8_EXT_WHY_COUNT ? g_shs.why[i] : 0;
}

/*
 * The packet still has each submitted stream's length here. mem_ptr at the
 * device boundary translates a VA but cannot tell whether a range fits the
 * guest's original VB.
 */
static int creator_prelit_packet(const GfxDraw *d, uint32_t n)
{
	if (d->native || !d->vs.lighting || d->vs.src_emissive != 1 ||
	    n > 1002 || d->fs.nstages != 1 || d->fs.st[0].tex != 1 ||
	    !d->tex[0] || d->vs.ttf[0] || d->vs.tci[0] ||
	    d->vs.el[GFX_R_NORMAL].used || !d3d8_creator_prelit_site())
		return 0;
	for (unsigned int i = 0; i < 3; ++i) {
		uint32_t stride = 12u - i * 4u, size = d->size[i];

		if (d->buf[i]) {
			if (!d->buf[i]->data ||
			    d->buf_off[i] >= d->buf[i]->size)
				return 0;
			size = d->buf[i]->size - d->buf_off[i];
		} else if (!d->data[i])
			return 0;
		if (d->u.stride[i] != (int32_t)stride || n * stride > size)
			return 0;
	}
	return 1;
}

void gfx_draw(const GfxDraw *d)
{
	if (!g_up)
		return;
	if (g_zpkt.ext & 4u)
		wl_d3d8_litkeep_cancel();
	/*
	 * (charsresend, below: owed before any return that leaves this draw's
	 * state unsent, paid by the next one's)
	 */
	if (d->chars &&
	    (d->chars == 2 || !d->native || !d->native->nops ||
	     d->native->resend) &&
	    chars_resend_on())
		g_resend_due = 1;
	if (!d->count)
		return;
	uint32_t n = vertex_count(d->prim, d->count), prim = xb_prim(d->prim);

	if (!n || n > 65535 || !prim)
		return;
	if (g_drawkinds) {
		unsigned int k = d->chars			? GXK_CHARS :
				 d->native && d->native->shadow ? GXK_SHADOW :
				 d->native && d->native->zone	? GXK_ZONE :
				 d->vs.rhw && d->kind != GFX_KIND_NAMES ?
								GXK_UI :
				 d->kind == GFX_KIND_NAMES   ? GXK_NAMES :
				 d->kind == GFX_KIND_EFFECTS ? GXK_EFFECTS :
				 d->kind == GFX_KIND_SKY     ? GXK_SKY :
				 d->kind == GFX_KIND_ZONE    ? GXK_ZONE :
				 d->kind == GFX_KIND_UI	     ? GXK_UI :
							       GXK_OTHER;
		g_st.kind[k] += k == GXK_SHADOW && d->native->nsrec ?
					d->native->nsrec :
					1;
	}
	if (d->vs.prog || d->fs.prog) {
		gfx_prof_skip(GFX_SKIP_NO_SHADER); /* (the census saw none) */
		return;
	}
	if (!use_target()) {
		gfx_prof_skip(GFX_SKIP_NO_TARGET);
		return;
	}
	if (!d->vs.rhw) {
		/*
		 * a world-view of zeros: every vertex on one point, nothing
		 * drawn
		 */
		int zero = 1;

		for (int k = 0; k < 16 && zero; ++k)
			zero = d->u.wv[k] == 0.0f;
		if (zero) {
			g_st.zero_draws++;
			g_st.zero_verts += d->count;
			return;
		}
	}
	if (d->chars) {
		/*
		 * (charsresend, above: a stage B group only where its state is
		 * new, any other character draw each; one owed by a draw that
		 * returned early paid here)
		 */
		g_crowd.chars++;
		if (g_resend_due && chars_resend_on())
			wl_d3d8_forget_draw_state(g_dev,
						  chars_resend_on() == 2),
				g_crowd.resends++;
		g_resend_due = 0;
	}
	uint32_t vsize = 0, fvf = fvf_of(d, &vsize);
	int st = d->vs.el[GFX_R_POSITION].stream;
	WlD3d8VertexShader *decl =
		!fvf && !d->vs.rhw && d->vs.el[GFX_R_POSITION].used ?
			decl_of(d) :
			NULL;
	if (!fvf && !decl) {
		if (g_odd_layout++ < 6) {
			char line[400];
			size_t n2 = 0;

			for (int r = 0; r < GFX_NREGS && n2 + 24 < sizeof(line);
			     ++r)
				if (d->vs.el[r].used)
					n2 += (size_t)snprintf(
						line + n2, sizeof(line) - n2,
						" r%d:s%u t%u @%d", r,
						d->vs.el[r].stream,
						d->vs.el[r].type,
						(int)d->u.offset[r]);
			rt_log("[gx] a draw whose vertices are not one stream in an FVF's order (not drawn; others counted): rhw %u strides %d %d %d %d;%s\n",
			       d->vs.rhw, (int)d->u.stride[0],
			       (int)d->u.stride[1], (int)d->u.stride[2],
			       (int)d->u.stride[3], line);
		}
		gfx_prof_skip(GFX_SKIP_STREAM);
		return;
	}
	if (d->native && d->native->shadow) {
		/*
		 * the ground shadow's packet (shadow_draw above): drawn, or
		 * left to the caller's old path (result[0] 0)
		 */
		if (!decl && fvf == 0x142u && shadow_draw(d, fvf)) {
			g_st.draws += d->native->nsrec;
			g_st.verts += n;
			return;
		}
		return;
	}
	if (d->native && d->native->zone) {
		/*
		 * the zone's own display lists (above): drawn so, else the old
		 * path below (the packet's streams the game's)
		 */
		if (!decl && zone_draw(d, n, prim, fvf)) {
			g_st.draws++;
			g_st.verts += n;
			if (d->vs.lighting)
				count_lit(d, n);
			return;
		}
		g_zst.fallback++;
		if ((g_zpkt.ext & 4u) && d->vs.lighting && !gxroom_low())
			wl_d3d8_litkeep_next();
	} else if (d->native) {
		/*
		 * the characters' own arrays: the state as every draw's, then
		 * the device's external draw (above)
		 */
		if (!d->native->nops && (!d->indices || d->index_size != 2))
			return; /* (a group, stage B's, has its own indices) */
		if (!L.valid || g_view_stale ||
		    memcmp(L.vp, d->vp, sizeof(L.vp))) {
			WlD3d8Viewport v = { d->vp[0], d->vp[1], d->vp[2],
					     d->vp[3], 0,	 1 };
			memcpy(&v.min_z, &d->vp[4], 4);
			memcpy(&v.max_z, &d->vp[5], 4);
			wl_d3d8_set_viewport(g_dev, &v);
			memcpy(L.vp, d->vp, sizeof(L.vp));
		}
		if (!L.valid || g_view_stale ||
		    memcmp(L.scissor, d->scissor, sizeof(L.scissor))) {
			if (d->scissor[2] > 0) {
				int32_t r[1][4] = {
					{ d->scissor[0], d->scissor[1],
					  d->scissor[0] + d->scissor[2],
					  d->scissor[1] + d->scissor[3] }
				};
				wl_d3d8_set_scissors(g_dev, 1, 0,
						     (const int32_t (*)[4])r);
			} else
				wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
			memcpy(L.scissor, d->scissor, sizeof(L.scissor));
		}
		g_view_stale = 0;
		for (int i = 0; i < 4; ++i)
			/*
			 * (a tall texture whole: no pre-transformed draw's half
			 * left from the draw before)
			 */
			g_half[i] = -1;
		set_stages(d);
		set_raster(d);
		set_lighting(d);
		if (decl && (!L.valid || L.decl != decl))
			wl_d3d8_set_vertex_shader(g_dev, decl), L.decl = decl,
								L.fvf = 0;
		if (!L.valid || memcmp(L.wv, d->u.wv, sizeof(L.wv)) ||
		    memcmp(L.proj, d->proj, sizeof(L.proj))) {
			wl_d3d8_set_transform(g_dev, 6, d->u.wv);
			wl_d3d8_set_transform(g_dev, 0, IDENTITY);
			wl_d3d8_set_transform(g_dev, 1, d->proj);
			memcpy(L.wv, d->u.wv, sizeof(L.wv));
			memcpy(L.proj, d->proj, sizeof(L.proj));
		}
		L.valid = 1;
		if (d->native->nops) {
			/*
			 * (stage B: a segment of a mesh, both halves; its
			 * vertices counted there)
			 */
			native_group(d, decl);
			g_st.draws++;
			return;
		}
		uint32_t lo = 0, hi = 0;
		const uint32_t *idx = native_indices(d, n, &lo, &hi);

		if (!idx) {
			g_nst.no_memory++; /* (not drawn: counted) */
			return;
		}
		if (hi >= d->native->nverts) {
			/*
			 * (an index past the mesh's vertices: not drawn,
			 * counted; the game's DIP names them all)
			 */
			g_nst.bad_index++;
			return;
		}
		/*
		 * (FFXI_GX_CHRTRACE: the line after the draw, its path the one
		 * taken: A the device's, A-refused the device's refusal and the
		 * processor's copy, A-fallback no declaration)
		 */
		const int chr_tr = chrtrace_now();
		const uint32_t chr_dd = chr_tr ? dev_next_draw() : 0u;
		int drawn_a = decl && native_draw(d, n, prim, idx, lo, hi);

		if (!drawn_a) {
			native_fallback(d, n, prim, idx, lo, hi);
			L.decl = NULL;
			L.fvf = 0x112u;
		}
		if (chr_tr)
			chr_trace(d, "chr",
				  drawn_a ? "A" :
				  decl	  ? "A-refused" :
					    "A-fallback",
				  chr_dd, -1, 0, n);
		g_st.draws++;
		g_st.verts += n;
		if (d->vs.lighting)
			count_lit(d, n);
		return;
	}
	const uint8_t *base = NULL;
	uint32_t size = 0;

	if (d->buf[st] && d->buf[st]->data && d->buf_off[st] < d->buf[st]->size)
		base = d->buf[st]->data + d->buf_off[st],
		size = d->buf[st]->size - d->buf_off[st];
	else if (d->data[st]) {
		base = (const uint8_t *)d->data[st];
		size = d->size[st];
	}
	uint32_t stride = (uint32_t)d->u.stride[st];

	if (!base || (!decl && stride < vsize)) {
		gfx_prof_skip(GFX_SKIP_NO_BUFFER);
		return;
	}
	const uint8_t *idx = (const uint8_t *)d->indices;

	if (!idx && d->ibuf && d->ibuf->data)
		idx = d->ibuf->data + d->ibuf_off;
	if (idx && d->index_size != 2 && !d->vs.rhw) {
		/* (32-bit indices: the census saw no indexed draw at all) */
		gfx_prof_skip(GFX_SKIP_NO_INDICES);
		return;
	}
	/*
	 * each stage's tall texture's half for this draw (GfxTex.tall): a
	 * pre-transformed draw's v all in one half; the copy below takes v into
	 * that half's 0..1
	 */
	int32_t tall_off[4] = { -1, -1, -1, -1 };

	for (int i = 0; i < 4; ++i) {
		g_half[i] = -1;
		GfxTex *t = i < d->fs.nstages && d->fs.st[i].tex == 1 ?
				    d->tex[i] :
				    NULL;
		int set = d->vs.tci[i] & 15;

		if (!t || !t->tall || !d->vs.rhw || (d->vs.tci[i] >> 4) ||
		    set > 3 || !d->vs.el[GFX_R_TEXCOORD0 + set].used)
			continue;
		uint32_t to = (uint32_t)d->u.offset[GFX_R_TEXCOORD0 + set] + 4;
		float lo = 1e30f, hi = -1e30f;

		for (uint32_t k = 0; k < n; ++k) {
			uint32_t ix = k;

			if (idx)
				ix = d->index_size == 4 ?
					     (uint32_t)idx[4 * k] |
						     (uint32_t)idx[4 * k + 1]
							     << 8 |
						     (uint32_t)idx[4 * k + 2]
							     << 16 |
						     (uint32_t)idx[4 * k + 3]
							     << 24 :
					     (uint32_t)idx[2 * k] |
						     (uint32_t)idx[2 * k + 1]
							     << 8;
			int32_t vi = (int32_t)ix + d->u.vofs;

			if (vi < 0 || ((uint32_t)vi + 1) * stride > size)
				continue;
			float v = le_f32(base + (uint32_t)vi * stride + to);

			lo = v < lo ? v : lo;
			hi = v > hi ? v : hi;
		}
		if (lo > hi)
			continue;
		g_half[i] = hi <= 0.5f + 1e-4f ? 0 :
			    lo >= 0.5f - 1e-4f ? 1 :
						 -1;
		if (g_half[i] >= 0)
			tall_off[i] = (int32_t)to;
	}

	if (!L.valid || g_view_stale || memcmp(L.vp, d->vp, sizeof(L.vp))) {
		WlD3d8Viewport v = { d->vp[0], d->vp[1], d->vp[2],
				     d->vp[3], 0,	 1 };
		memcpy(&v.min_z, &d->vp[4], 4);
		memcpy(&v.max_z, &d->vp[5], 4);
		wl_d3d8_set_viewport(g_dev, &v);
		memcpy(L.vp, d->vp, sizeof(L.vp));
	}
	if (!L.valid || g_view_stale ||
	    memcmp(L.scissor, d->scissor, sizeof(L.scissor))) {
		if (d->scissor[2] > 0) {
			int32_t r[1][4] = { { d->scissor[0], d->scissor[1],
					      d->scissor[0] + d->scissor[2],
					      d->scissor[1] + d->scissor[3] } };
			wl_d3d8_set_scissors(g_dev, 1, 0,
					     (const int32_t (*)[4])r);
		} else
			wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
		memcpy(L.scissor, d->scissor, sizeof(L.scissor));
	}
	g_view_stale = 0;
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	{
		/*
		 * (bring-up switches: FFXI_GX_NOZ no depth test, FFXI_GX_NOTEX
		 * no textures, FFXI_GX_NOBLEND no blending)
		 */
		static int noz = -1, notex, noblend, add, tc0, sel;

		if (noz < 0)
			noz = env_on("FFXI_GX_NOZ"),
			notex = env_on("FFXI_GX_NOTEX"),
			noblend = env_on("FFXI_GX_NOBLEND"),
			add = env_on("FFXI_GX_ADD"),
			tc0 = env_on("FFXI_GX_TC0"),
			sel = env_on("FFXI_GX_SEL");
		if (noz)
			rs(WL_D3D8_RS_ZENABLE, 0),
				memset(&L.depth, 0xFF, sizeof(L.depth));
		if (notex)
			for (uint32_t i = 0; i < 4; ++i) {
				wl_d3d8_set_texture(g_dev, i, NULL);
				L.tex[i] = NULL;
			}
		if (noblend)
			rs(WL_D3D8_RS_ALPHABLENDENABLE, 0),
				rs(WL_D3D8_RS_ALPHATESTENABLE, 0),
				memset(&L.pipe, 0xFF, sizeof(L.pipe)),
				memset(&L.fs, 0xFF, sizeof(L.fs));
		/* (texture + diffuse: a black texture shows the diffuse) */
		if (add)
			tss(0, WL_D3D8_TSS_COLOROP, 7),
				tss(0, WL_D3D8_TSS_ALPHAOP, 3),
				memset(&L.fs, 0xFF, sizeof(L.fs));
		if (tc0) /* (plain texture coordinates: set 0, no transform) */
			tss(0, WL_D3D8_TSS_TEXCOORDINDEX, 0),
				tss(0, WL_D3D8_TSS_TEXTURETRANSFORMFLAGS, 0),
				memset(&L.fs, 0xFF, sizeof(L.fs));
/* (the host's tests compile this file too: no GQRs there) */
#if defined(__PPC__)
		{
			static int said;
			uint32_t g6, g7, g0;

			__asm__ __volatile__(
				"mfspr %0, 918\n\tmfspr %1, 919\n\tmfspr %2, 912"
				: "=r"(g6), "=r"(g7), "=r"(g0));
			if ((g6 != 0x00040004u || g7 != 0x00070007u || g0) &&
			    said < 5)
				++said, rt_log("[gx] GQR6 %08x GQR7 %08x GQR0 %08x at a draw (frame %u): not xiwl's (00040004, 00070007, 0)\n",
					       g6, g7, g0,
					       (unsigned int)g_frames_total);
		}
#endif
		if (trace_now())
			rt_log("[gx] coords: tci %02x %02x ttf %02x %02x ncoord %u %u texkind %u %u samp0 %u/%u %u/%u/%u\n",
			       d->vs.tci[0], d->vs.tci[1], d->vs.ttf[0],
			       d->vs.ttf[1], d->fs.st[0].ncoord,
			       d->fs.st[1].ncoord, d->fs.st[0].tex,
			       d->fs.st[1].tex, d->samp[0].addr_u,
			       d->samp[0].addr_v, d->samp[0].mag,
			       d->samp[0].min, d->samp[0].mip);
		if (sel) /* (the texture alone) */
			tss(0, WL_D3D8_TSS_COLOROP, 2),
				tss(0, WL_D3D8_TSS_COLORARG1, 2),
				tss(0, WL_D3D8_TSS_ALPHAOP, 3),
				memset(&L.fs, 0xFF, sizeof(L.fs));
	}
	if (decl) {
		if (!L.valid || L.decl != decl)
			wl_d3d8_set_vertex_shader(g_dev, decl), L.decl = decl,
								L.fvf = 0;
	} else if (!L.valid || L.fvf != fvf || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, fvf);
		L.fvf = fvf;
		L.decl = NULL;
	}

	{
		/*
		 * FFXI_GX_TRACE=<frame>: every draw of that frame, a line each
		 */
		static long trace = -2;
		static uint64_t frame_no;

		if (trace == -2)
			trace = getenv("FFXI_GX_TRACE") ?
					atol(getenv("FFXI_GX_TRACE")) :
					-1;
		if (trace >= 0 && (long)g_frames_total == trace) {
			(void)frame_no;
			uint32_t po = (uint32_t)d->u.offset[GFX_R_POSITION],
				 to = (uint32_t)d->u.offset[GFX_R_TEXCOORD0];
			const uint8_t *p0 = base;
			const uint8_t *p2 = base + (n > 2 ? 2 : 0) * stride;
			GfxTex *t0 = d->tex[0];
			const uint8_t *dp = p0 + d->u.offset[GFX_R_DIFFUSE];
			uint32_t dif = 0;

			if (d->vs.el[GFX_R_DIFFUSE].used)
				dif = dp[0] | dp[1] << 8 | dp[2] << 16 |
				      (uint32_t)dp[3] << 24;

			rt_log("[gx] draw: target %s%ux%u rhw %u fvf %03x n %u prim %u stride %u | p0 %.1f %.1f %.4f %.3f p2 %.1f %.1f | uv0 %.3f %.3f uv2 %.3f %.3f | vp %u,%u %ux%u u.vp %.0f,%.0f %.0fx%.0f | tex0 %s%ux%u fmt %x va %08x | stages %u c %u(%u,%u) a %u(%u,%u) | blend %u %u/%u z %u/%u/%u atest %u ref %.0f cull %u dif %08x\n",
			       g_target == g_bb ? "back " : "", g_target->w,
			       g_target->h, d->vs.rhw, fvf, n, d->prim, stride,
			       le_f32(p0 + po), le_f32(p0 + po + 4),
			       le_f32(p0 + po + 8),
			       d->vs.rhw ? le_f32(p0 + po + 12) : 0.0f,
			       le_f32(p2 + po), le_f32(p2 + po + 4),
			       d->vs.el[GFX_R_TEXCOORD0].used ?
				       le_f32(p0 + to) :
				       -1.0f,
			       d->vs.el[GFX_R_TEXCOORD0].used ?
				       le_f32(p0 + to + 4) :
				       -1.0f,
			       d->vs.el[GFX_R_TEXCOORD0].used ?
				       le_f32(p2 + to) :
				       -1.0f,
			       d->vs.el[GFX_R_TEXCOORD0].used ?
				       le_f32(p2 + to + 4) :
				       -1.0f,
			       d->vp[0], d->vp[1], d->vp[2], d->vp[3],
			       d->u.vp[0], d->u.vp[1], d->u.vp[2], d->u.vp[3],
			       t0 ? (t0->use == GFX_USE_RT ? "target " : "") :
				    "none ",
			       t0 ? t0->w : 0, t0 ? t0->h : 0, t0 ? t0->fmt : 0,
			       t0 ? t0->im.data_va : 0, d->fs.nstages,
			       d->fs.st[0].cop, d->fs.st[0].ca1,
			       d->fs.st[0].ca2, d->fs.st[0].aop,
			       d->fs.st[0].aa1, d->fs.st[0].aa2, d->pipe.blend,
			       d->pipe.src, d->pipe.dst, d->depth.zenable,
			       d->depth.zfunc, d->depth.zwrite,
			       d->fs.alpha_func, d->u.params[1], d->cull,
			       (unsigned int)dif);
		}
	}
	if (d->vs.rhw && !idx && fvf == 0x144u && stride >= 28 &&
	    (uint64_t)n * stride <= size && tall_off[1] < 0 &&
	    tall_off[2] < 0 && tall_off[3] < 0 &&
	    (tall_off[0] < 0 || tall_off[0] == 24) && wl_d3d8_get_upwriter()) {
		/*
		 * the interface's quads (XYZRHW, DIFFUSE, TEX1) not copied: the
		 * device does this copy's arithmetic as it writes the vertices'
		 * words from the game's bytes (the same words), or on the
		 * vertices it fetched where it takes the draw the old way
		 */
		float ux = d->u.vp[0], uy = d->u.vp[1], uw = d->u.vp[2],
		      uh = d->u.vp[3];
		float sx = uw > 0 ? (float)d->vp[2] / uw : 1,
		      sy = uh > 0 ? (float)d->vp[3] / uh : 1;
		WlD3d8UpMap map = { (float)d->vp[0],
				    (float)d->vp[1],
				    ux,
				    uy,
				    sx,
				    sy,
				    tall_off[0] >= 0 ? (int32_t)g_half[0] :
						       -1 };
		wl_d3d8_draw_vertices_up_mapped(g_dev, prim, n, va_of(base),
						stride, &map);
	} else if (d->vs.rhw) {
		/*
		 * copied: from the game's viewport to the target's, z in the
		 * depth buffer's scale; indices followed
		 */
		uint8_t *s = scratch(n * stride);

		if (!s)
			return;
		float ux = d->u.vp[0], uy = d->u.vp[1], uw = d->u.vp[2],
		      uh = d->u.vp[3];
		float sx = uw > 0 ? (float)d->vp[2] / uw : 1,
		      sy = uh > 0 ? (float)d->vp[3] / uh : 1;
		uint32_t po = (uint32_t)d->u.offset[GFX_R_POSITION];

		for (uint32_t i = 0; i < n; ++i) {
			uint32_t ix = i;

			if (idx)
				ix = d->index_size == 4 ?
					     (uint32_t)idx[4 * i] |
						     (uint32_t)idx[4 * i + 1]
							     << 8 |
						     (uint32_t)idx[4 * i + 2]
							     << 16 |
						     (uint32_t)idx[4 * i + 3]
							     << 24 :
					     (uint32_t)idx[2 * i] |
						     (uint32_t)idx[2 * i + 1]
							     << 8;
			int32_t vi = (int32_t)ix + d->u.vofs;
			uint8_t *o = s + i * stride;

			if (vi < 0 || ((uint32_t)vi + 1) * stride > size) {
				memset(o, 0, stride);
				continue;
			}
			const uint8_t *p = base + (uint32_t)vi * stride;

			memcpy(o, p, stride);
			put_le_f32(o + po, (float)d->vp[0] +
						   (le_f32(p + po) - ux) * sx);
			put_le_f32(o + po + 4,
				   (float)d->vp[1] +
					   (le_f32(p + po + 4) - uy) * sy);
			{
				/*
				 * a vertex at depth 1, on the far plane, pulled
				 * just inside it: the console clips it (GX
				 * clips at the near and far planes whatever the
				 * depth test), Dolphin does not. The game's UI
				 * is laid over the world by such a quad (its
				 * 640x480 target, z 1, no depth test): the TV
				 * had no UI until this
				 */
				float z = le_f32(p + po + 8);

				if (z >= 1.0f)
					z = 0.9999f;
				put_le_f32(o + po + 8, z * 16777215.0f);
			}
			for (int k = 0; k < 4; ++k)
				if (tall_off[k] >= 0)
					put_le_f32(o + tall_off[k],
						   le_f32(p + tall_off[k]) *
								   2.0f -
							   (float)g_half[k]);
		}
		wl_d3d8_draw_vertices_up(g_dev, prim, n, PVA(s), stride);
	} else {
		if (!L.valid || memcmp(L.wv, d->u.wv, sizeof(L.wv)) ||
		    memcmp(L.proj, d->proj, sizeof(L.proj))) {
			wl_d3d8_set_transform(g_dev, 6, d->u.wv);
			wl_d3d8_set_transform(g_dev, 0, IDENTITY);
			wl_d3d8_set_transform(g_dev, 1, d->proj);
			memcpy(L.wv, d->u.wv, sizeof(L.wv));
			memcpy(L.proj, d->proj, sizeof(L.proj));
		}
		if (decl) {
			/*
			 * each stream where the game has it (an index counted
			 * from its first vertex less the packet's offset)
			 */
			for (int k = 0; k < GFX_NSTREAMS; ++k) {
				const struct GfxBuf *gb = d->buf[k];
				const uint8_t *b = (const uint8_t *)d->data[k];
				uint32_t at;

				if (gb && gb->data && d->buf_off[k] < gb->size)
					b = gb->data + d->buf_off[k];
				if (!b)
					continue;
				at = va_of(b);
				if (idx)
					at += (uint32_t)(d->u.vofs *
							 d->u.stride[k]);
				wl_d3d8_set_stream_source(
					g_dev, (uint32_t)k, at,
					(uint32_t)d->u.stride[k]);
			}
			wl_d3d8_set_base_vertex(g_dev, 0);
			if (idx)
				wl_d3d8_draw_indexed_vertices(g_dev, prim, n,
							      va_of(idx));
			else if (g_creator_prelit &&
				 creator_prelit_packet(d, n))
				wl_d3d8_draw_creator_vertices(g_dev, prim, n,
							      g_creator_prelit);
			else
				wl_d3d8_draw_vertices(g_dev, prim, 0, n);
		} else if (d->buf[st] && d->buf[st]->va &&
			   !getenv_cached_up()) {
			/*
			 * a followed static buffer's (bufs_put): from a stream,
			 * so the device keeps its converted vertices across
			 * draws (xiwl's fetchcache.c reads only streams, not a
			 * user pointer's)
			 */
			wl_d3d8_set_stream_source(
				g_dev, 0,
				va_of(base) +
					(idx ? (uint32_t)(d->u.vofs *
							  (int32_t)stride) :
					       0u),
				stride);
			wl_d3d8_set_base_vertex(g_dev, 0);
			if (idx)
				wl_d3d8_draw_indexed_vertices(g_dev, prim, n,
							      va_of(idx));
			else
				wl_d3d8_draw_vertices(g_dev, prim, 0, n);
		} else if (idx)
			/*
			 * an index is counted from the stream's first vertex
			 * less the packet's offset
			 */
			wl_d3d8_draw_indexed_vertices_up(
				g_dev, prim, n, va_of(idx),
				va_of(base) +
					(uint32_t)(d->u.vofs * (int32_t)stride),
				stride);
		else
			wl_d3d8_draw_vertices_up(g_dev, prim, n, va_of(base),
						 stride);
	}
	L.valid = 1;
	g_st.draws++;
	g_st.verts += n;
	if (d->vs.lighting && !d->vs.rhw) {
		count_lit(d, n);
		light_log(d, n);
	}
}

/*
 * --- the interface drawn natively into GX: the back end's side. gfx_draw's
 * steps for a screen-space XYZRHW DIFFUSE TEX1 strip by the upwriter, in the
 * pieces the native way asks once each: a segment's view (the target, the
 * viewport, the scissor), a material's recipe (the stages, raster and lighting
 * states given the device as gfx_draw gives them, the device's derivation), a
 * texture change (its tall half's image). L, what the device was last given,
 * stays true in each; the segment's end forgets it (gfx_gx_nui_leave), and the
 * device's beliefs above the platform's shadows, so that the next draw of the
 * old path gives the device and GX everything again.
 */
WlD3d8Device *gfx_gx_nui_device(void)
{
	return g_up ? g_dev : NULL;
}

/*
 * the bring-up and trace switches gfx_draw reads between its states and its
 * draw (uplan 1's list): none of them for the native way
 */
static int nui_dbg(void)
{
	static int dbg = -1;

	if (dbg < 0)
		dbg = env_on("FFXI_GX_NOZ") || env_on("FFXI_GX_NOTEX") ||
		      env_on("FFXI_GX_NOBLEND") || env_on("FFXI_GX_ADD") ||
		      env_on("FFXI_GX_TC0") || env_on("FFXI_GX_SEL") ||
		      getenv("FFXI_GX_TRACE") != NULL ||
		      getenv("FFXI_GX_PLAINTSS") != NULL;
	/* (FFXI_GX_FAKETEX, fake_image's switch, read here as there) */
	static int fake = -1;

	if (fake < 0)
		fake = getenv("FFXI_GX_FAKETEX") ?
			       atoi(getenv("FFXI_GX_FAKETEX")) :
			       0;
	return dbg || g_drawkinds || trace_now() || fake > 0;
}

int gfx_gx_nui_view(const uint32_t vp[6], int32_t zbias, WlD3d8NuiView *out)
{
	static const int32_t none[4];

	if (!g_up || nui_dbg() || !wl_d3d8_get_upwriter() || !use_target())
		return 0;
	if (!L.valid || L.zbias != zbias)
		/* (set_raster's: the view's bias is the draw's) */
		rs(WL_D3D8_RS_ZBIAS, (uint32_t)zbias), L.zbias = zbias;
	if (g_zpkt.ext & 4u)
		wl_d3d8_litkeep_cancel();
	if (!L.valid || g_view_stale || memcmp(L.vp, vp, sizeof(L.vp))) {
		WlD3d8Viewport v = { vp[0], vp[1], vp[2], vp[3], 0, 1 };

		memcpy(&v.min_z, &vp[4], 4);
		memcpy(&v.max_z, &vp[5], 4);
		wl_d3d8_set_viewport(g_dev, &v);
		memcpy(L.vp, vp, sizeof(L.vp));
	}
	if (!L.valid || g_view_stale ||
	    memcmp(L.scissor, none, sizeof(L.scissor))) {
		wl_d3d8_set_scissors(g_dev, 0, 0, NULL);
		memcpy(L.scissor, none, sizeof(L.scissor));
	}
	g_view_stale = 0;
	return wl_d3d8_nui_view(g_dev, out);
}

unsigned int gfx_gx_nui_recipe(const struct GfxDraw *d, int half, void *out)
{
	if (!g_up || nui_dbg())
		return 200;
	/*
	 * (its layout FVF 0x144's: d3d8.c built it with that shader, the
	 * writers' only)
	 */
	if (!d->vs.rhw || d->vs.prog || d->fs.prog ||
	    !d->vs.el[GFX_R_POSITION].used || !d->vs.el[GFX_R_DIFFUSE].used ||
	    !d->vs.el[GFX_R_TEXCOORD0].used)
		return 201;
	GfxTex *t = d->fs.nstages && d->fs.st[0].tex == 1 ? d->tex[0] : NULL;

	if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
		  t->use == GFX_USE_DEPTH || t->linear))
		return 202;
	for (int i = 0; i < 4; ++i)
		g_half[i] = -1;
	g_half[0] = (int8_t)(t && t->tall ? half : -1);
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	if (!L.valid || L.fvf != 0x144u || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, 0x144u);
		L.fvf = 0x144u;
		L.decl = NULL;
	}
	L.valid = 1;
	return wl_d3d8_nui_recipe(g_dev, (WlD3d8NuiRecipe *)out);
}

void *gfx_gx_nui_texture(void *gpu, int half, const uint32_t sampler[5],
			 uint8_t *kind, int *refused)
{
	GfxTex *t = (GfxTex *)gpu;
	*refused = 0;
	/*
	 * (the device's stage 0 given here: L's texture and sampler no longer
	 * what it holds)
	 */
	L.valid = 0;
	if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
		  t->use == GFX_USE_DEPTH || t->linear))
		return *refused = 1, NULL;
	const WlD3d8Image *img =
		t ? (t->tall && half >= 0 ? &t->half[half] : &t->im) : NULL;
	void *e = wl_d3d8_nui_texture(g_dev, img, sampler, kind);
	*refused = t && !e;
	return e;
}

/*
 * the texture is drawn in halves (GfxTex.tall: taller than GX's 1024): the
 * vertices' v taken into the half's (WlD3d8UpMap.half)
 */
int gfx_gx_nui_half(const void *gpu)
{
	return gpu && ((const GfxTex *)gpu)->tall;
}

void gfx_gx_nui_leave(void)
{
	L.valid = 0;
	g_view_stale = 1;
	if (g_dev)
		wl_d3d8_nui_leave(g_dev);
}

/*
 * --- the zone natively into GX: the back end's side (d3d8.h d3d8_zgx_*,
 * host/zonegx.inc). zone_draw's steps for a zone submesh in the pieces the
 * native path asks once each: the segment's view, a material's derivation (the
 * stages, raster and lighting states, the format and the world given the device
 * as zone_draw gives them, then the device's derivation of begin's state,
 * wl_d3d8_zgx_make), a texture change (gfx_gx_nui_texture's), the entry's list
 * of the material's layout. L stays true in each; the segment's end forgets it
 * (gfx_gx_zgx_leave) with the device's beliefs above the platform's shadows
 */
WlD3d8Device *gfx_gx_zgx_device(void)
{
	return g_up ? g_dev : NULL;
}

int gfx_gx_zgx_view(const GfxDraw *d, float vp[4], uint32_t sc[4])
{
	if (!g_up || nui_dbg() || zone_bringup() || !use_target())
		return 0;
	zone_view_set(d);
	if (g_zpkt.ext & 4u)
		wl_d3d8_litkeep_cancel();
	/*
	 * (the device's state a zone draw's, as zone_draw gives it: the pass's
	 * raster and lighting states, the format, the world-view and the
	 * projection, which the native path's classes read - the depth's bias,
	 * the eye's form - with no make in the segment)
	 */
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	if (!L.valid || L.fvf != 0x152u || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, 0x152u);
		L.fvf = 0x152u;
		L.decl = NULL;
	}
	int valid = 0;

	zone4_world_prep(g_dev, d->u.wv, d->proj, &valid, L.wv, L.proj, 1);
	L.valid = valid;
	return wl_d3d8_zgx_view(g_dev, vp, sc);
}

unsigned int gfx_gx_zgx_make(const GfxDraw *d, const struct GfxNative *x,
			     void *mat, int market)
{
	WlD3d8ZgxMat *m = (WlD3d8ZgxMat *)mat;

	if (!g_up || nui_dbg() || zone_bringup())
		return 200;
	if (d->vs.rhw || d->vs.prog || d->fs.prog || !x || !x->zone || !x->list)
		return 201;
	for (int i = 0; i < 4; ++i)
		g_half[i] = -1;
	GfxTex *t = d->fs.nstages && d->fs.st[0].tex == 1 ? d->tex[0] : NULL;

	if (t && (!t->im.data_va || t->type != GFX_TEX_2D ||
		  t->use == GFX_USE_DEPTH || t->linear || t->tall))
		return 202;
	set_stages(d);
	set_raster(d);
	set_lighting(d);
	if (!L.valid || L.fvf != 0x152u || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, 0x152u);
		L.fvf = 0x152u;
		L.decl = NULL;
	}
	int valid = L.valid;

	zone4_world_prep(g_dev, d->u.wv, d->proj, &valid, L.wv, L.proj, 1);
	L.valid = valid;
	WlD3d8External e;

	zone_external(x, &e);
	const unsigned int w = wl_d3d8_zgx_make(g_dev, &e, m, market != 0);

	if (w == WL_D3D8_ZGX_CPULIT)
		/*
		 * (brightvtx: the entry's vertices made for its next draws, as
		 * begin's refusal asks)
		 */
		zone_bright_ask(g_dev, x, &e, WL_D3D8_EXT_LIGHT);
	return w;
}

/*
 * (zonegx 2) a light set made alone: the lighting states and lights of d
 * (d3d8.c's of State: its light fields alone) given the device as zone_draw
 * gives them (set_lighting), the format the zone's, then the device's light
 * step for the entry and the instance's world-view (wl_d3d8_zgx_lmake). The
 * processor's lights refused: brightvtx asked for the entry's vertices, as the
 * make asks
 */
unsigned int gfx_gx_zgx_lmake(const GfxDraw *d, const struct GfxNative *x,
			      const float wv[16], void *mat)
{
	WlD3d8ZgxMat *m = (WlD3d8ZgxMat *)mat;

	if (!g_up || nui_dbg() || zone_bringup())
		return 200;
	if (d->vs.rhw || d->vs.prog || !d->vs.lighting || !x || !x->zone ||
	    !x->list)
		return 201;
	HC_BEGIN(WL_HC_ZGXLMSET);
	set_lighting(d);
	if (!L.valid || L.fvf != 0x152u || L.decl) {
		wl_d3d8_set_vertex_shader(g_dev, NULL);
		wl_d3d8_set_fvf(g_dev, 0x152u);
		L.fvf = 0x152u;
		L.decl = NULL;
	}
	HC_END(WL_HC_ZGXLMSET);
	WlD3d8External e;

	zone_external(x, &e);
	HC_BEGIN(WL_HC_ZGXLMDEV);
	const unsigned int w = wl_d3d8_zgx_lmake(g_dev, &e, wv, m);

	HC_END(WL_HC_ZGXLMDEV);
	if (w == WL_D3D8_ZGX_CPULIT)
		zone_bright_ask(g_dev, x, &e, WL_D3D8_EXT_LIGHT);
	return w;
}

const WlGxDirectList *gfx_gx_zgx_list(const struct GfxNative *x, uint32_t tag,
				      int market)
{
	struct NativeList *l = NULL;

	if (!zpkt_glist(x, tag, &l) && market)
		l = zone_market_list(g_dev, x, tag, &g_zst);
	if (!l)
		return NULL;
	/* (GX reads it this frame: kept past it) */
	l->gx_frame = wl_gx_frame_index();
	return &l->gl;
}

void gfx_gx_zgx_books(const GfxDraw *d, uint32_t draws, uint32_t verts,
		      uint32_t lit_verts)
{
	g_st.draws += draws;
	g_st.verts += verts;
	g_zst.list_calls += draws;
	g_zst.draws += draws;
	g_zst.verts += verts;
	if (d && lit_verts)
		count_lit(d, lit_verts);
}

void gfx_gx_zgx_leave(int lit_half)
{
	L.valid = 0;
	g_view_stale = 1;
	if (g_dev)
		wl_d3d8_zgx_leave(g_dev, lit_half != 0);
}

/* --- the pixel probe (FFXI_GX_PIXLOG) */
/*
 * FFXI_GX_PIXLOG=<from>,<to>[,<every>]: logs four fixed points of the picture
 * ('[px] <frame> <arm> r g b ...') each <every>th frame in the range, read from
 * xiwl's half-size picture stream without waiting for GX. Three 150 KB slots
 * are taken at <from> and freed after <to>. An <every> that would only sample
 * some dynarms arms is moved to the next one that does not.
 */
enum { PX_SLOTS = 3, PX_POINTS = 4 };
struct PxSlot {
	uint8_t *mem;
	uint32_t cap, bytes, w, h, gx;
	long frame;
	unsigned int arm;
	int busy;
};
static struct PxSlot g_px[PX_SLOTS];
static long g_px_from = -1, g_px_to = -1, g_px_every = 1, g_px_step = 1,
	    g_px_frame;
static unsigned int g_px_arm, g_px_rot, g_px_arms_rot;
/*
 * (FFXI_GX_STEP's dynclass=<mask> set: the pixel log's <arm> carries the
 * frame's class; rotated)
 */
static int g_px_cls, g_px_cls_rot;
static int g_px_parsed, g_px_on, g_px_want;
static const uint16_t g_px_at[PX_POINTS][2] = { { 323, 188 },
						{ 290, 263 },
						{ 575, 195 },
						{ 296, 185 } };

/*
 * (xiwl's end_frame, on this thread inside wl_d3d8_present) a slot for the
 * frame's picture, or none
 */
static void *px_take(void *user, uint32_t index, uint32_t w, uint32_t h,
		     uint32_t bytes)
{
	(void)user;
	if (!g_px_want)
		return NULL;
	for (int i = 0; i < PX_SLOTS; ++i)
		if (!g_px[i].busy && g_px[i].mem && bytes <= g_px[i].cap) {
			struct PxSlot *p = &g_px[i];

			p->busy = 1, p->gx = index, p->frame = g_px_frame,
			p->arm = g_px_arm, p->w = w, p->h = h, p->bytes = bytes;
			return p->mem;
		}
	return NULL;
}

/*
 * the frames sampled: every g_px_every'th, or the next count sharing no factor
 * with the rotation's length g_px_rot
 */
static void px_fit_step(void)
{
	long e = g_px_every;

	for (;; ++e) {
		long a = e, b = (long)(g_px_rot ? g_px_rot : 1u);

		while (b) {
			long t = a % b;

			a = b;
			b = t;
		}
		if (a == 1)
			break;
	}
	if (e != g_px_step && (g_px_from >= 0 || g_px_on))
		rt_log("[px] every %ld frames%s (FFXI_GX_PIXLOG's %ld, the dynarms rotation %u frames long)\n",
		       e,
		       e != g_px_every ?
			       " instead, so that every arm is sampled" :
			       "",
		       g_px_every, g_px_rot);
	g_px_step = e;
}

/*
 * (FFXI_GX_STEP's dynarms=<mask>) the rotation's length: the base unless 32 (no
 * base frames), then each of the arms 1..16; times dynclass's (5) while it
 * rotates
 */
static void px_arms(unsigned int mask)
{
	unsigned int n = 0;

	for (unsigned int k = 0; k < 5u; ++k)
		n += mask >> k & 1u;
	g_px_arms_rot = n ? n + !(mask & 32u) : 0u;
	g_px_rot = g_px_cls_rot ? (g_px_arms_rot ? g_px_arms_rot : 1u) * 5u :
				  g_px_arms_rot;
	px_fit_step();
}

/*
 * (FFXI_GX_STEP's dynclass=<mask>) from then on the pixel log's <arm> 10000 +
 * 1000 x NOLIST + 100 x (the frame's class's lit 1 / unlit 2 bits) + the arm
 * (xiwl's wl_d3d8_dyn_class: 10300 both, 10100 lit alone, 10200 unlit alone,
 * 10000 neither, 11300 both with no list); its rotation (8) 5 frames long, the
 * sampling fitted to it
 */
static void px_class(unsigned int mask)
{
	g_px_cls = 1;
	g_px_cls_rot = (mask & 8u) != 0;
	g_px_rot = g_px_cls_rot ? (g_px_arms_rot ? g_px_arms_rot : 1u) * 5u :
				  g_px_arms_rot;
	px_fit_step();
}

/* the pixel log's <arm> of the frame being built */
static unsigned int px_arm_now(void)
{
	unsigned int arm = wl_d3d8_dyn_arm();

	if (!g_px_cls)
		return arm;
	unsigned int k = wl_d3d8_dyn_class();

	return 10000u + (k >> 2 & 1u) * 1000u + (k & 3u) * 100u + arm;
}

/*
 * point k's mean of 3x3 pixels of a slot's RGB565 tiles (4x4 pixels, 32 bytes
 * each, a row of tiles at a time)
 */
static void px_point(const struct PxSlot *p, int k, unsigned int rgb[3])
{
	int cx = (int)((uint32_t)g_px_at[k][0] * p->w / 640u),
	    cy = (int)((uint32_t)g_px_at[k][1] * p->h / 480u);
	uint32_t tiles_row = (p->w + 3u) / 4u, sum[3] = { 0, 0, 0 }, n = 0;

	for (int y = cy - 1; y <= cy + 1; ++y)
		for (int x = cx - 1; x <= cx + 1; ++x) {
			if (x < 0 || y < 0 || (uint32_t)x >= p->w ||
			    (uint32_t)y >= p->h)
				continue;
			size_t at =
				((size_t)((uint32_t)y / 4u) * tiles_row +
				 (uint32_t)x / 4u) *
					32u +
				(((uint32_t)y & 3u) * 4u + ((uint32_t)x & 3u)) *
					2u;
			uint32_t v = (uint32_t)p->mem[at] << 8 | p->mem[at + 1];
			uint32_t r = v >> 11 & 31u, g = v >> 5 & 63u,
				 b = v & 31u;
			sum[0] += r << 3 | r >> 2, sum[1] += g << 2 | g >> 4,
				sum[2] += b << 3 | b >> 2;
			++n;
		}
	for (int c = 0; c < 3; ++c)
		rgb[c] = n ? (sum[c] + n / 2u) / n : 0u;
}

/*
 * at each present: the window's start and end, and the retired slots read and
 * logged
 */
static void px_present(void)
{
	if (!g_px_parsed) {
		g_px_parsed = 1;
		const char *e = getenv("FFXI_GX_PIXLOG");

		if (e && *e) {
			char *c = NULL;

			g_px_from = strtol(e, &c, 10);
			g_px_to = c && *c == ',' ? strtol(c + 1, &c, 10) :
						   g_px_from;
			g_px_every = c && *c == ',' ? strtol(c + 1, &c, 10) : 1;
			g_px_every = g_px_every < 1 ? 1 : g_px_every;
			if (g_px_to < g_px_from)
				g_px_from = -1;
			px_fit_step();
		}
	}
	if (g_px_from < 0)
		return;
	long now = (long)g_frames_total;

	if (!g_px_on && now >= g_px_from && now <= g_px_to) {
		int had = 0;

		for (int i = 0; i < PX_SLOTS; ++i) {
			g_px[i].cap = 320u * 240u * 2u;
			g_px[i].mem = (uint8_t *)memalign(32, g_px[i].cap);
			g_px[i].busy = 0;
			had += g_px[i].mem != NULL;
		}
		if (!had) {
			rt_log("[px] no memory for the pictures' slots: no pixel log\n");
			g_px_from = -1;
			return;
		}
		WlD3d8Stats ds;

		wl_d3d8_stats(g_dev, &ds);
		rt_log("[px] frames %ld to %ld every %ld: '<frame> <arm>' then r g b at the hair (323,188), the hand (290,263), the chocobo (575,195), the cape (296,185), 3x3 of the half-size picture; the device's frame (dynlog f) = frame %+ld, the GX frame (dynlog g) = frame %+ld\n",
		       g_px_from, g_px_to, g_px_every, (long)ds.frames - now,
		       (long)wl_gx_frame_index() - now);
		wl_gx_stream_set(px_take, NULL);
		g_px_on = 1;
	}
	if (!g_px_on)
		return;
	int busy = 0;

	for (int i = 0; i < PX_SLOTS; ++i) {
		struct PxSlot *p = &g_px[i];

		if (!p->busy)
			continue;
		if (!wl_gx_frame_retired(p->gx)) {
			++busy;
			continue;
		}
		/*
		 * (what the GPU wrote: the slot's lines dropped before it is
		 * read)
		 */
		wl_gpu_buffer_invalidate(p->mem, p->bytes);
		unsigned int v[PX_POINTS][3];

		for (int k = 0; k < PX_POINTS; ++k)
			px_point(p, k, v[k]);
		rt_log("[px] %ld %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
		       p->frame, p->arm, v[0][0], v[0][1], v[0][2], v[1][0],
		       v[1][1], v[1][2], v[2][0], v[2][1], v[2][2], v[3][0],
		       v[3][1], v[3][2]);
		p->busy = 0;
	}
	if (now > g_px_to && !busy) {
		wl_gx_stream_set(NULL, NULL);
		for (int i = 0; i < PX_SLOTS; ++i) {
			free(g_px[i].mem);
			g_px[i].mem = NULL;
		}
		g_px_on = 0;
		g_px_from = -1;
	}
}

/*
 * host/levers.inc's gx.<switch> levers: a switch of FFXI_GX_STEP's set at the
 * next present, where its steps are. GX_SWITCHES are the names the steps below
 * know (keep the two together): the variable each is read from at the start,
 * the build's value without it, and how it may move (GX_SW_*): a lever's value
 * is the one it has now (the variable's at the start, else the build's; then
 * the last step's), so an A/B's "off" is what the run had.
 */
enum {
	/*
	 * takes effect at the next draws, holds no state: swapped as often as
	 * asked
	 */
	GX_SW_NOW = 0,
	/*
	 * leaves a state behind (a cache's contents, textures given back, a
	 * target's layout): its effect carries into the frames after a change,
	 * so an A/B gives it a long settle
	 */
	GX_SW_SLOW = 1,
	/*
	 * acts on an event (every array or texture given back and made again, a
	 * target's next make): set once (FFXI_LEVERS), never swapped by an A/B
	 */
	GX_SW_EVENT = 2,
	GX_SW_NUM = 4, /* a number, not a 0/1 switch: an A/B names its value */
};
static const struct {
	const char *name;
	const char *env; /* NULL: none */
	long def;
	unsigned int kind;
} GX_SWITCHES[] = {
	{ "dynold", "FFXI_GX_DYNOLD", 0, GX_SW_NOW },
	{ "scratchold", "FFXI_GX_SCRATCHOLD", 0, GX_SW_NOW },
	{ "vbckeep", "FFXI_GX_VBC_KEEP", 30, GX_SW_SLOW | GX_SW_NUM },
	{ "lazydepthold", "FFXI_GX_LAZYDEPTHOLD", 0, GX_SW_NOW },
	{ "sideold", "FFXI_GX_SIDEOLD", 0, GX_SW_SLOW },
	{ "shadowsize", "FFXI_GX_SHADOWSIZE", 128, GX_SW_EVENT | GX_SW_NUM },
	{ "shadowinset", "FFXI_GX_SHADOWINSET", 1, GX_SW_NOW },
	{ "dxtalphaold", "FFXI_GX_DXTALPHAOLD", 0, GX_SW_EVENT },
	{ "texreserve", "FFXI_GX_TEXRESERVE_KB", 256, GX_SW_SLOW | GX_SW_NUM },
	{ "texcache", "FFXI_GX_TEXCACHE", 512, GX_SW_EVENT | GX_SW_NUM },
	{ "texclear", NULL, 0, GX_SW_EVENT },
	{ "dyncacheold", "FFXI_GX_DYNCACHEOLD", 0, GX_SW_NOW },
	{ "dynprobe", NULL, 0, GX_SW_NOW },
	{ "dynnprobe", NULL, 0, GX_SW_NOW },
	{ "dyncols", NULL, 0, GX_SW_NOW | GX_SW_NUM },
	{ "dynnolist", NULL, 0, GX_SW_NOW },
	{ "dynnoinval", NULL, 0, GX_SW_NOW },
	{ "dynarms", NULL, 0, GX_SW_NOW | GX_SW_NUM },
	{ "dynlog", NULL, 0, GX_SW_NOW },
	{ "dynclass", "FFXI_GX_DYNCLASS", 3, GX_SW_NOW | GX_SW_NUM },
	{ "dyndlog", NULL, 0, GX_SW_NOW | GX_SW_NUM },
	{ "dlistold", NULL, 0, GX_SW_NOW },
	{ "dynlitold", "FFXI_GX_DYNLITOLD", 0, GX_SW_NOW },
	{ "dynlitnrm", NULL, 0, GX_SW_NOW },
	{ "vtxinval", NULL, 0, GX_SW_NOW },
	{ "vcolitold", "FFXI_GX_VCOLITOLD", 0, GX_SW_NOW },
	{ "fetchliveold", "FFXI_GX_FETCHLIVEOLD", 0, GX_SW_NOW },
	{ "ffold", "FFXI_GX_FFOLD", 0, GX_SW_SLOW },
	{ "lightclamp", "FFXI_GX_LIGHTCLAMP", 0, GX_SW_NOW },
	{ "pointlitold", "FFXI_GX_POINTLITOLD", 0, GX_SW_NOW },
	{ "pointtol", "FFXI_GX_POINTTOL", 1, GX_SW_NOW | GX_SW_NUM },
	{ "eyeall", "FFXI_GX_EYEALL", 0, GX_SW_NOW },
	{ "lhboundold", "FFXI_GX_LHBOUNDOLD", 0, GX_SW_NOW },
	{ "lhtol", "FFXI_GX_LHTOL", 0, GX_SW_NOW | GX_SW_NUM },
	{ "matwordsold", "FFXI_GX_MATWORDSOLD", 0, GX_SW_NOW },
	{ "litbudgetold", "FFXI_GX_LITBUDGETOLD", 0, GX_SW_NOW },
	{ "litlogold", "FFXI_GX_LITLOGOLD", 0, GX_SW_NOW },
	{ "vbcentries", "FFXI_GX_VBC_ENTRIES", 0, GX_SW_EVENT | GX_SW_NUM },
	{ "vbcdynold", "FFXI_GX_VBCDYNOLD", 0, GX_SW_SLOW },
	{ "dyntransold", "FFXI_GX_DYNTRANSOLD", 0, GX_SW_NOW },
	{ "charsresend", "FFXI_GX_CHARS_RESEND", 0, GX_SW_NOW },
	{ "texevict", "FFXI_GX_TEXEVICT", 0, GX_SW_SLOW },
	{ "texover", "FFXI_GX_TEXOVER_KB", 512, GX_SW_SLOW | GX_SW_NUM },
	{ "texfloor", "FFXI_GX_TEXOVER_FLOOR_KB", 2048,
	  GX_SW_SLOW | GX_SW_NUM },
	{ "faketex", "FFXI_GX_FAKETEX", 0, GX_SW_NOW | GX_SW_NUM },
	{ "noplane", NULL, 0, GX_SW_NOW },
	{ "statecache", NULL, 1, GX_SW_NOW },
	{ "texverify", "FFXI_GX_TEXVERIFY", 0, GX_SW_NOW },
	{ "tevregsync", "FFXI_GX_TEVREGSYNC", 1, GX_SW_NOW | GX_SW_NUM },
	{ "lampsgx", "FFXI_GX_LAMPSGX", 0, GX_SW_NOW },
	{ "pointvtx", "FFXI_GX_POINTVTX", 0, GX_SW_NOW | GX_SW_NUM },
	{ "prolitlog", "FFXI_GX_PROLITLOG", 0, GX_SW_NOW },
	{ "drawkinds", "FFXI_GX_DRAWKINDS", 0, GX_SW_NOW },
	{ "upwriter", "FFXI_GX_UPWRITER", 0, GX_SW_NOW },
	/* (vcolit's bright draws by their vertices; 2 dry) */
	{ "brightvtx", "FFXI_GX_BRIGHTVTX", 0, GX_SW_NOW | GX_SW_NUM },
};
enum { GX_NSWITCHES = ARRAY_SIZE(GX_SWITCHES) };
static long g_gx_sw_now[GX_NSWITCHES];
static int g_gx_sw_read;

static int gx_switch(const char *name)
{
	for (int i = 0; i < GX_NSWITCHES; ++i)
		if (!strcmp(GX_SWITCHES[i].name, name))
			return i;
	return -1;
}

/*
 * each switch's value at the start: its variable's (as the device's set-up
 * reads it), else the build's
 */
static void gx_switches_read(void)
{
	if (g_gx_sw_read)
		return;
	g_gx_sw_read = 1;
	for (int i = 0; i < GX_NSWITCHES; ++i) {
		const char *e =
			GX_SWITCHES[i].env ? getenv(GX_SWITCHES[i].env) : NULL;
		g_gx_sw_now[i] = e && *e ? strtol(e, NULL, 0) :
					   GX_SWITCHES[i].def;
	}
}

static void gx_switches_reread(void)
{
	g_gx_sw_read = 0;
	gx_switches_read();
}

int gfx_gx_lever_info(const char *name, unsigned int *kind, long *now)
{
	int i = gx_switch(name);

	if (i < 0)
		return -1;
	gx_switches_read();
	if (kind)
		*kind = GX_SWITCHES[i].kind;
	if (now)
		*now = g_gx_sw_now[i];
	return 0;
}

/*
 * 0 queued, -1 no room (a present takes the queue: a few a frame fit), -2 no
 * such switch
 */
static char g_lever_steps[512];

int gfx_gx_lever_step(const char *name, long val)
{
	if (gx_switch(name) < 0)
		return -2;
	size_t at = strlen(g_lever_steps);
	int n = snprintf(NULL, 0, "%s0:%s=%ld", at ? "," : "", name, val);

	if (n < 0 || at + (size_t)n >= sizeof(g_lever_steps))
		return -1;
	snprintf(g_lever_steps + at, sizeof(g_lever_steps) - at, "%s0:%s=%ld",
		 at ? "," : "", name, val);
	return 0;
}

/*
 * noplane's and statecache's last values: each step leaves the state cache off
 * while noplane is on
 */
static int g_noplane, g_statecache = 1;

/*
 * FFXI_GX_REC=<frame>[,<frame>...] (8 at most): records the frame after each
 * into sd:/apps/xi-on-anything/rec_<n>.gxf and sends the file with the run's
 * files. A request while another is recording is dropped. No shot is taken of
 * a recorded frame, and the heap's room is logged around it, since the
 * recorder's bands come from the heap.
 */
static struct {
	int parsed, n;
	long at[8], pending, pending_abs;
	uint32_t n0, failed0;
	char path[96], name[48];
} g_rec = { 0, 0, { 0 }, -1, -1, 0, 0, { 0 }, { 0 } };
static void rec_parse(void)
{
	if (g_rec.parsed)
		return;
	g_rec.parsed = 1;
	const char *e = getenv("FFXI_GX_REC");

	for (const char *c = e ? e : ""; *c && g_rec.n < 8;) {
		char *end;
		long f = gx_frame_parse(c, &end);

		if (end == c)
			break;
		if (f > 0 || f < -1)
			g_rec.at[g_rec.n++] = f;
		for (c = end; *c == ',' || *c == ' ';)
			++c;
	}
}
/* frame f recorded (asked at f - 1), or a recording under way */
static int rec_holds(long f)
{
	rec_parse();
	if (!g_rec.n)
		return 0;
	if (g_rec.pending >= 0 || wl_gx_record_busy())
		return 1;
	for (int i = 0; i < g_rec.n; ++i)
		if (gx_frame_abs(g_rec.at[i]) == f - 1)
			return 1;
	return 0;
}
static void rec_room(char *line, size_t size)
{
	struct XiHeapRoom hr;

	xi_heap_room(&hr);
	snprintf(
		line, size,
		"the heap's room: MEM2 %u KB unclaimed, %u KB free in the heap, %u allocations refused so far",
		(unsigned int)(hr.unclaimed2 >> 10),
		(unsigned int)(hr.heap_free >> 10), (unsigned int)hr.failed);
}
static void rec_present(void)
{
	rec_parse();
	if (!g_rec.n)
		return;
	if (g_rec.pending >= 0) {
		const int written = wl_gx_record_written() != g_rec.n0;

		if (written || !wl_gx_record_busy()) {
			char room[160];

			rec_room(room, sizeof(room));
			struct XiHeapRoom hr;

			xi_heap_room(&hr);
			if (written)
				rt_log("[gx] rec %ld: written to %s (frame %ld recorded), sent with the run's files as %s; %s (%u refused since the request)\n",
				       g_rec.pending_abs, g_rec.path,
				       g_rec.pending_abs + 1, g_rec.name, room,
				       (unsigned int)(hr.failed -
						      g_rec.failed0));
			else
				rt_log("[gx] rec %ld: ended without a file (the GXREC lines say why); %s (%u refused since the request)\n",
				       g_rec.pending_abs, room,
				       (unsigned int)(hr.failed -
						      g_rec.failed0));
			if (written)
				xi_wii_send_file(g_rec.path, g_rec.name);
			g_rec.pending = -1;
		}
	}
	for (int i = 0; i < g_rec.n; ++i) {
		const long f = gx_frame_abs(g_rec.at[i]);

		if (f < 0 || (long)g_frames_total != f)
			continue;
		if (g_rec.pending >= 0 || wl_gx_record_busy()) {
			rt_log("[gx] rec %ld: busy (frame %ld's recording under way): not asked\n",
			       f, g_rec.pending_abs);
			continue;
		}
		snprintf(g_rec.name, sizeof(g_rec.name), "rec_%ld.gxf", f);
		snprintf(g_rec.path, sizeof(g_rec.path),
			 "sd:/apps/xi-on-anything/%s", g_rec.name);
		char info[64], room[160];

		snprintf(info, sizeof(info), "xi_present %ld\nxi_recorded %ld",
			 f, f + 1);
		g_rec.n0 = wl_gx_record_written();
		struct XiHeapRoom hr;

		xi_heap_room(&hr);
		g_rec.failed0 = hr.failed;
		rec_room(room, sizeof(room));
		WlResult r = wl_gx_record_request(g_rec.path, info);

		rt_log("[gx] rec %ld: %s (%s: the next frame, %ld, recorded); %s\n",
		       f, wl_result_name(r), g_rec.path, f + 1, room);
		if (r == WL_OK) {
			/* (f absolute: a v<visit>+<k> key is negative) */
			g_rec.pending = f;
			g_rec.pending_abs = f;
			/*
			 * (FFXI_GX_TRACE's frame the recorded one: its zone's
			 * draws take the old path there, zone_bringup)
			 */
			if (trace_frame() != -1 &&
			    gx_frame_abs(trace_frame()) == f + 1)
				rt_log("[gx] rec %ld: FFXI_GX_TRACE's frame is the one recorded: the zone's draws go the old way in it (FFXI_GX_CHRTRACE gives the character lines alone)\n",
				       f);
		}
	}
}

/*
 * (the same) FFXI_GX_DTRACE=<frame>[,<draws>]: at the present before <frame>
 * (v<visit>+<k> too, k 1 or more), the device's own trace (wl_d3d8_trace) of
 * its next <draws> draws (400 by default: the net stream's ring is 256 KB and
 * these lines are about 700 bytes; the log's "log stream:... dropped" says what
 * was lost), "[wl] d3d8: draw F.N:..." each: the primitive, blend, z, alpha
 * test, the stages' textures (format/address), TEXTUREFACTOR, the lights,
 * AMBIENT, the material and each stage's operations. N lines up with the "[gx]
 * grp"/"[gx] chr" lines' devdraw (FFXI_GX_CHRTRACE at the same frame). While it
 * logs, the device fetches every fixed-function register live (draw.c), as its
 * trace does: not on a recorded frame
 */
static void dtrace_present(void)
{
	static long at = -2, draws;

	if (at == -2) {
		const char *e = getenv("FFXI_GX_DTRACE");

		at = e && *e ? gx_frame_parse(e, NULL) : -1;
		const char *c = e ? strchr(e, ',') : NULL;

		draws = c ? atol(c + 1) : 400;
		if (draws <= 0)
			draws = 400;
	}
	const long f = at != -1 ? gx_frame_abs(at) : -1;

	if (f > 0 && (long)g_frames_total + 1 == f) {
		wl_d3d8_trace(g_dev, 0, (uint32_t)draws);
		rt_log("[gx] dtrace: the device's next %ld draws logged (frame %ld's on)%s\n",
		       draws, f,
		       rec_holds(f) ?
			       "; FFXI_GX_REC records that frame: its commands changed by the trace" :
			       "");
	}
}

/*
 * the presents so far (FFXI_GX_TRACE's frame numbers): host/gxchars.c's
 * FFXI_GX_CHARS_LOG=<frame>
 */
uint64_t gfx_gx_frames(void);
uint64_t gfx_gx_frames(void)
{
	return g_frames_total;
}

/* a switch of FFXI_GX_STEP or the levers set now; 0: no such switch */
static int gx_step_apply(const char *name, long val)
{
	int on = val != 0;

	if (!strcmp(name, "dynold"))
		wl_d3d8_set_dynarrays_old(on);
	else if (!strcmp(name, "scratchold"))
		wl_d3d8_set_scratch_old(on);
	else if (!strcmp(name, "vbckeep"))
		wl_d3d8_set_arrays_keep((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "lazydepthold"))
		wl_d3d8_set_lazydepth_old(on);
	/*
	 * (the shadow target without the
	 * ping-pong: side targets' way back;
	 * the shadow's size, taken at the
	 * game's next make of its target, a
	 * zone's: d3d8.c)
	 */
	else if (!strcmp(name, "sideold"))
		wl_d3d8_set_side_targets(!on);
	else if (!strcmp(name, "shadowsize"))
		d3d8_set_shadow_size((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "shadowinset"))
		d3d8_set_shadow_inset(on);
	else if (!strcmp(name, "dxtalphaold"))
		wl_d3d8_set_dxtalpha_old(on);
	else if (!strcmp(name, "texreserve"))
		wl_d3d8_set_texreserve_kb((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "charsresend"))
		g_chars_resend = val < 0 ? 0 :
				 val > 2 ? 2 :
					   (int)val,
		g_resend_due = 0;
	else if (!strcmp(name, "texevict"))
		g_texevict = on, texevict_apply();
	else if (!strcmp(name, "texover"))
		g_texover_kb = (int)(val < 0 ? 0 : val), texevict_apply();
	else if (!strcmp(name, "texfloor"))
		g_texfloor_kb = (int)(val < 0 ? 0 : val), texevict_apply();
	else if (!strcmp(name, "texcache"))
		/*
		 * (S3: at the next present; 0
		 * the default)
		 */
		wl_d3d8_set_texcache((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "texclear")) {
		if (on)
			wl_d3d8_clear_textures(g_dev);
	} else if (!strcmp(name, "dyncacheold"))
		wl_d3d8_set_dyncache_old(on);
	/*
	 * (the per-frame arrays' colour fault
	 * on the console, xiwl's probes:
	 * device.h's reading rules)
	 */
	else if (!strcmp(name, "dynprobe"))
		wl_d3d8_set_dyn_probe(on);
	else if (!strcmp(name, "dynnprobe"))
		wl_d3d8_set_dyn_normal_probe(on);
	else if (!strcmp(name, "dyncols"))
		wl_d3d8_set_dyn_columns((unsigned int)val);
	else if (!strcmp(name, "dynnolist"))
		wl_d3d8_set_dyn_nolist(on);
	else if (!strcmp(name, "dynnoinval"))
		wl_d3d8_set_dyn_noinval(on);
	else if (!strcmp(name, "dynarms"))
		wl_d3d8_set_dyn_arms((unsigned int)val),
			px_arms((unsigned int)val);
	else if (!strcmp(name, "dynlog"))
		wl_d3d8_set_dyn_log(on);
	else if (!strcmp(name, "dynclass"))
		wl_d3d8_set_dyn_class((unsigned int)val),
			px_class((unsigned int)val);
	else if (!strcmp(name, "dyndlog"))
		wl_d3d8_set_dyn_dlog(val == 1 ? 30u :
						(uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "dlistold"))
		wl_d3d8_set_dlist_old(on);
	/*
	 * (xiwl's dynlit: the GX-lit draws of
	 * the frame's arrays sent as words,
	 * gathered from the arrays; dynlitold=1
	 * read by GX by index as before,
	 * dynlitnrm=1 the normal alone sent:
	 * device.h)
	 */
	else if (!strcmp(name, "dynlitold"))
		wl_d3d8_set_dynlit_old(on);
	else if (!strcmp(name, "dynlitnrm"))
		wl_d3d8_set_dynlit_normal(on);
	else if (!strcmp(name, "vtxinval")) {
		WlGxBisect b = *wl_gx_bisect();

		b.vtx_inval = on;
		wl_gx_bisect_set(&b);
	} else if (!strcmp(name, "vcolitold"))
		wl_d3d8_set_vcolit_old(on);
	else if (!strcmp(name, "fetchliveold"))
		wl_d3d8_set_fetchlive_old(on);
	else if (!strcmp(name, "ffold"))
		wl_d3d8_set_ffarrays_old(on);
	else if (!strcmp(name, "lightclamp"))
		wl_d3d8_set_light_clamp(on);
	else if (!strcmp(name, "pointlitold"))
		wl_d3d8_set_pointlit_old(on);
	else if (!strcmp(name, "pointtol"))
		wl_d3d8_set_point_tol((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "eyeall"))
		wl_d3d8_set_eye_mode(on ? 1u : 0u);
	else if (!strcmp(name, "lhboundold"))
		wl_d3d8_set_lhbound_old(on);
	else if (!strcmp(name, "lhtol"))
		wl_d3d8_set_lh_tol((uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "matwordsold"))
		wl_d3d8_set_matwords_old(on);
	else if (!strcmp(name, "litbudgetold"))
		wl_d3d8_set_litbudget_old(on);
	else if (!strcmp(name, "litlogold"))
		g_litlog_old = on;
	else if (!strcmp(name, "vbcentries"))
		wl_d3d8_set_vbcache_entries(g_dev,
					    (uint32_t)(val < 0 ? 0 : val));
	else if (!strcmp(name, "vbcdynold"))
		wl_d3d8_set_vbcdyn_old(on);
	else if (!strcmp(name, "dyntransold"))
		wl_d3d8_set_dyntrans_old(on);
	/*
	 * faketex replaces every texture with a fake; noplane drops the DXT3/5
	 * alpha planes; statecache turns the TEV program cache on or off;
	 * texverify hashes cached textures at each use
	 */
	else if (!strcmp(name, "faketex"))
		/*
		 * (as FFXI_GX_FAKETEX: 2 the
		 * DXT1, any other on the RGBA8)
		 */
		g_fake = val <= 0 ? 0 : (int)val, L.valid = 0;
	else if (!strcmp(name, "noplane"))
		g_noplane = on, wl_d3d8_set_noplane(on),
		wl_d3d8_set_state_cache(g_dev, !on && g_statecache);
	else if (!strcmp(name, "statecache"))
		g_statecache = on,
		wl_d3d8_set_state_cache(g_dev, on && !g_noplane);
	else if (!strcmp(name, "texverify"))
		wl_d3d8_set_texverify(on);
	else if (!strcmp(name, "lampsgx"))
		wl_d3d8_set_lampsgx(on);
	else if (!strcmp(name, "upwriter"))
		wl_d3d8_set_upwriter(on);
	else if (!strcmp(name, "pointvtx"))
		wl_d3d8_set_pointvtx((unsigned int)(val < 0 ? 0 : val));
	else if (!strcmp(name, "prolitlog"))
		wl_d3d8_set_prolitlog(on);
	else if (!strcmp(name, "brightvtx"))
		wl_d3d8_set_brightvtx((unsigned int)(val < 0 ? 0 : val));
	else if (!strcmp(name, "drawkinds"))
		g_drawkinds = on, d3d8_set_drawkinds(on);
	/*
	 * (1 GX_PixModeSync, 2 GX_DrawDone
	 * before TEV register loads)
	 */
	else if (!strcmp(name, "tevregsync"))
		wl_tev_set_regsync((int)val);
	else
		return 0;
	return 1;
}

/* the Z4 lines, every 2 s: the window since `since`, from c0 and w */
static void z4_log(uint64_t now, uint64_t since, struct GxZone4Clock c0,
		   struct GxZone4Stats w)
{
	const uint64_t frames = g_z4c.frames[1] - c0.frames[1];
	const double fr = (double)(frames ? frames : 1);
	char why[240], nocap[240], clock[400];
	int at = 0, bt = 0;

	why[0] = nocap[0] = 0;
	for (unsigned int r = 1;
	     r < WL_D3D8_Z4_WHY_COUNT && at >= 0 && at < (int)sizeof(why); ++r)
		if (g_z4.st.refused[r] != w.refused[r])
			at += snprintf(
				why + at, sizeof(why) - (size_t)at, "%s%s %.1f",
				at ? ", " : "", wl_d3d8_z4_why_name(r),
				(double)(g_z4.st.refused[r] - w.refused[r]) /
					fr);
	for (unsigned int r = 1;
	     r < WL_D3D8_Z4_NOCAP_COUNT && bt >= 0 && bt < (int)sizeof(nocap);
	     ++r)
		if (g_z4.st.nocap[r] != w.nocap[r])
			bt += snprintf(nocap + bt, sizeof(nocap) - (size_t)bt,
				       "%s%s %.1f", bt ? ", " : "",
				       wl_d3d8_z4_nocap_name(r),
				       (double)(g_z4.st.nocap[r] - w.nocap[r]) /
					       fr);
	zone4_clock_text(clock, sizeof(clock), &g_z4c, &c0, 1);
	rt_log("[gxzone4] %.1f s: %s; records %u (%u KB of %u), a frame: asked %.1f, hits %.1f, captured %.1f (replaced %.1f, evicted %.1f, over the build budget %.1f, MEM2 under the %u KB floor %.1f), refused: %s; not kept: %s; lever %s; flushed %llu; dry: compared %llu, different %llu (begin refused %llu; key incomplete %llu; FIFO bytes after the run: state %llu tev %llu texture %llu matrix %llu layout %llu; a value %llu)%s%s\n",
	       (double)(now - since) * 1e-9, clock, g_z4.count,
	       g_z4.bytes >> 10, g_z4.cap >> 10,
	       (double)(g_z4.st.asked - w.asked) / fr,
	       (double)(g_z4.st.hits - w.hits) / fr,
	       (double)(g_z4.st.captured - w.captured) / fr,
	       (double)(g_z4.st.replaced - w.replaced) / fr,
	       (double)(g_z4.st.evicted - w.evicted) / fr,
	       (double)(g_z4.st.over_build - w.over_build) / fr,
	       gxroom_floor_kb(),
	       (double)(g_z4.st.over_floor - w.over_floor) / fr,
	       why[0] ? why : "none", nocap[0] ? nocap : "none",
	       g_z4_on ? "on" : "paused", (unsigned long long)g_z4.st.flushed,
	       (unsigned long long)g_z4.st.compared,
	       (unsigned long long)g_z4.st.different,
	       (unsigned long long)g_z4.st.begin_refused,
	       (unsigned long long)g_z4.st.key_incomplete,
	       (unsigned long long)g_z4.st.diff_fifo[WL_GX_FIFO_STATE],
	       (unsigned long long)g_z4.st.diff_fifo[WL_GX_FIFO_TEV],
	       (unsigned long long)g_z4.st.diff_fifo[WL_GX_FIFO_TEXTURE],
	       (unsigned long long)g_z4.st.diff_fifo[WL_GX_FIFO_MATRIX],
	       (unsigned long long)g_z4.st.diff_fifo[WL_GX_FIFO_LAYOUT],
	       (unsigned long long)g_z4.st.diff_field,
	       g_z4.st.first[0] ? "; the first: " : "", g_z4.st.first);
	{
		/*
		 * the "texture" not-kept captures by what the
		 * stage read, by the caller (the wrapper
		 * f_1000ca00 / the body); step 1: the arms the
		 * negative cache did not make
		 */
		char tx[400], ng[200];
		int ta = 0, na = 0;

		for (unsigned int c = 0; c < 2; ++c)
			for (unsigned int k = 0;
			     k < WL_D3D8_Z4_TEX_COUNT && ta >= 0 &&
			     ta < (int)sizeof(tx);
			     ++k)
				if (g_z4.st.texwhy[c][k] != w.texwhy[c][k])
					ta += snprintf(
						tx + ta,
						sizeof(tx) - (size_t)ta,
						"%s%s %s %.1f", ta ? ", " : "",
						c ? "body" : "f_1000ca00",
						wl_d3d8_z4_texwhy_name(k),
						(double)(g_z4.st.texwhy[c][k] -
							 w.texwhy[c][k]) /
							fr);
		for (unsigned int r = 1; r < WL_D3D8_Z4_NOCAP_COUNT &&
					 na >= 0 && na < (int)sizeof(ng);
		     ++r)
			if (g_z4.st.neg_skipped[r] != w.neg_skipped[r])
				na += snprintf(ng + na, sizeof(ng) - (size_t)na,
					       "%s%s %.1f", na ? ", " : "",
					       wl_d3d8_z4_nocap_name(r),
					       (double)(g_z4.st.neg_skipped[r] -
							w.neg_skipped[r]) /
						       fr);
		if (ta > 0 || na > 0 || g_z4.neg_on)
			rt_log("[gxzone4] a frame: not kept for texture by what the stage read: %s; negative cache %s: made %.1f, arms skipped %s, entries run out %.1f; churn slots (z4neg 2) %s: arms skipped churn %.1f, blocks made %.1f, run out %.1f\n",
			       ta > 0 ? tx : "none", g_z4.neg_on ? "on" : "off",
			       (double)(g_z4.st.neg_made - w.neg_made) / fr,
			       na > 0 ? ng : "none",
			       (double)(g_z4.st.neg_dropped - w.neg_dropped) /
				       fr,
			       g_z4.neg_on >= 2 ? "on" : "off",
			       (double)(g_z4.st.churn_skipped -
					w.churn_skipped) /
				       fr,
			       (double)(g_z4.st.churn_made - w.churn_made) / fr,
			       (double)(g_z4.st.churn_dropped -
					w.churn_dropped) /
				       fr);
	}
	if (g_z4_key > 0 || g_z4.st.over_floor)
		rt_log("[gxzone4] key lever %s, captures not made under the MEM2 floor of %u KB: %llu\n",
		       g_z4_key > 0 ? "on" : "off", g_z4_floor_kb,
		       (unsigned long long)g_z4.st.over_floor);
	if (g_z4_churn > 0) {
		char ch[900];

		zone4_churn_text(ch, sizeof(ch));
		rt_log("[gxzone4] %s\n", ch);
	}
	if (g_z4r_armed) {
		static struct GxZ4RawClock rc0;
		WlD3d8Z4RawStats rs;
		WlGxDirectRawStats ds;
		char rwhy[200], rclock[700];
		int rt = 0;

		wl_d3d8_z4raw_stats(&rs);
		wl_gx_direct_raw_stats(&ds);
		rwhy[0] = 0;
		for (unsigned int r = 1; r < WL_D3D8_Z4RAW_WHYS && rt >= 0 &&
					 rt < (int)sizeof(rwhy);
		     ++r)
			if (rs.why[r])
				rt += snprintf(rwhy + rt,
					       sizeof(rwhy) - (size_t)rt,
					       "%s%s %llu", rt ? ", " : "",
					       wl_d3d8_z4raw_why_name(r),
					       (unsigned long long)rs.why[r]);
		zone4raw_clock_text(rclock, sizeof(rclock), &g_z4rc, &rc0);
		char rregs[200];

		zone4_raw_regs_text(rregs, sizeof(rregs), &g_z4.st);
		rt_log("[gxzone4raw] %s; lever %s; captures begun %llu (no mark %llu), lists made %llu (%llu KB; the span at most %llu B), refused: %s%s; runs %llu, fell back %llu (layout refused %llu); lists freed late %llu; the ring marked %llu (failed %llu), calls %llu, forgets %llu; libogc's lazy bits after a list: %s, dropped at %llu of %llu closes (bits %08x), raised after the close at %llu of %llu vertex lists (bits %08x), REG2 synced with the list's PE control %llu, layouts sent again after a list %llu; dry: compared %llu, different %llu (unread %llu; BP %llu CP %llu XF %llu; a stage, coordinate or attribute past the counts only %llu; by register: %s)%s%s\n",
		       rclock, g_z4r_on ? "raw" : "level 1",
		       (unsigned long long)rs.begun,
		       (unsigned long long)rs.no_mark,
		       (unsigned long long)rs.compiled,
		       (unsigned long long)(rs.list_bytes >> 10),
		       (unsigned long long)rs.span_max, rwhy[0] ? rwhy : "none",
		       rs.first_missing ?
			       (rs.first_missing & 0x20000u ?
					" (incomplete: first XF register missing)" :
				rs.first_missing & 0x10000u ?
					" (incomplete: first missing a CP register)" :
					" (incomplete: first missing a BP register)") :
			       "",
		       (unsigned long long)rs.runs,
		       (unsigned long long)rs.fell_back,
		       (unsigned long long)rs.layout_refused,
		       (unsigned long long)rs.freed_late,
		       (unsigned long long)ds.marks,
		       (unsigned long long)ds.marks_failed,
		       (unsigned long long)ds.calls,
		       (unsigned long long)ds.forgets,
		       ds.lazy_known ? "found" :
		       ds.closes     ? "NOT FOUND (nothing dropped)" :
				       "not looked for",
		       (unsigned long long)ds.lazy_dropped,
		       (unsigned long long)ds.closes,
		       (unsigned int)ds.lazy_bits,
		       (unsigned long long)ds.late_dropped,
		       (unsigned long long)ds.late_checks,
		       (unsigned int)ds.late_bits,
		       (unsigned long long)ds.pe_own,
		       (unsigned long long)ds.layouts_again,
		       (unsigned long long)g_z4.st.raw_compared,
		       (unsigned long long)g_z4.st.raw_different,
		       (unsigned long long)g_z4.st.raw_unread,
		       (unsigned long long)g_z4.st.raw_diff_class[0],
		       (unsigned long long)g_z4.st.raw_diff_class[1],
		       (unsigned long long)g_z4.st.raw_diff_class[2],
		       (unsigned long long)g_z4.st.raw_past, rregs,
		       g_z4.st.raw_first[0] ? "; the first: " : "",
		       g_z4.st.raw_first);
		if (rs.first_missing)
			rt_log("[gxzone4raw] the first incomplete: register %s %02x\n",
			       rs.first_missing & 0x20000u ? "XF" :
			       rs.first_missing & 0x10000u ? "CP" :
							     "BP",
			       rs.first_missing & 0xFFFFu);
		if (rs.refs[0].n) {
			char rr[400];
			int q = 0;

			for (unsigned int k = 0; k < 8 && rs.refs[k].n &&
						 q >= 0 && q < (int)sizeof(rr);
			     ++k) {
				const unsigned int kind =
					(rs.refs[k].ref >> 16) & 15u;
				q += snprintf(
					rr + q, sizeof(rr) - (size_t)q,
					"%s%s %s %04x x%llu", q ? ", " : "",
					wl_d3d8_z4raw_why_name(rs.refs[k].why),
					kind == 1 ? "BP" :
					kind == 2 ? "XF" :
					kind == 3 ? "XF indexed" :
						    "opcode",
					rs.refs[k].ref & 0xFFFFu,
					(unsigned long long)rs.refs[k].n);
			}
			rt_log("[gxzone4raw] refused for: %s%s\n", rr,
			       rs.refs_other ? " (and others)" : "");
		}
		rc0 = g_z4rc;
	}
	if (g_z4h_armed) {
		/*
		 * the hoist's line: a frame's attempts, hits
		 * and their time, what refused, the S-key's
		 * books
		 */
		static struct D3d8Z4HStats h0;
		static uint64_t hb0, hr0, hi0, hh0;
		struct D3d8Z4HStats hs;
		char hwhy[300];
		int ht = 0;

		d3d8_zone4_hoist_stats(&hs);
		hwhy[0] = 0;
		for (unsigned int r = 0; d3d8_zone4_hoist_why(r) && ht >= 0 &&
					 ht < (int)sizeof(hwhy);
		     ++r)
			if (hs.refused[r] != h0.refused[r])
				ht += snprintf(hwhy + ht,
					       sizeof(hwhy) - (size_t)ht,
					       "%s%s %.1f", ht ? ", " : "",
					       d3d8_zone4_hoist_why(r),
					       (double)(hs.refused[r] -
							h0.refused[r]) /
						       fr);
		const uint64_t hhits = hs.hits - h0.hits;
		char hgate[200];
		int gt = 0;

		hgate[0] = 0;
		for (unsigned int r = 0; d3d8_zone4_hoist_gate_why(r) &&
					 gt >= 0 && gt < (int)sizeof(hgate);
		     ++r)
			if (hs.gates[r] != h0.gates[r])
				gt += snprintf(
					hgate + gt, sizeof(hgate) - (size_t)gt,
					"%s%s %.1f", gt ? ", " : " (the gate: ",
					d3d8_zone4_hoist_gate_why(r),
					(double)(hs.gates[r] - h0.gates[r]) /
						fr);
		if (gt > 0 && gt < (int)sizeof(hgate) - 1) {
			hgate[gt++] = ')';
			hgate[gt] = 0;
		}
		/*
		 * the ways' books: the read set's ids and
		 * refreshes, ways bound and given up, the
		 * handles and the models
		 */
		static struct D3d8ZpStats z0;
		struct D3d8ZpStats zs;
		char zw[420];

		d3d8_zone4_zp_stats(&zs);
		if (d3d8_zone4_ways_on())
			snprintf(
				zw, sizeof(zw),
				"; ways: read-set ids made %.2f a frame (refreshed %.1f), ways bound %.1f (rebound %.1f, a live one given up %.2f), tag incomplete %llu, no handle %llu; handles %u (most %u, table full %llu); models %u, %u of %u KB (made %llu, again %llu, given up %llu; refused: cap %llu, MEM2's floor %llu, memory %llu)",
				(double)(zs.ids - z0.ids) / fr,
				(double)(zs.refreshes - z0.refreshes) / fr,
				(double)(zs.bound - z0.bound) / fr,
				(double)(zs.rebound - z0.rebound) / fr,
				(double)(zs.evicted - z0.evicted) / fr,
				(unsigned long long)g_z4hs.incomplete,
				(unsigned long long)g_z4hs.nohandle, zs.handles,
				zs.handles_peak,
				(unsigned long long)zs.handles_full, zs.models,
				zs.model_bytes >> 10, zs.model_cap >> 10,
				(unsigned long long)zs.model_made,
				(unsigned long long)zs.model_remade,
				(unsigned long long)zs.model_evicted,
				(unsigned long long)zs.model_refused_cap,
				(unsigned long long)zs.model_refused_floor,
				(unsigned long long)zs.model_refused_nomem);
		else
			zw[0] = 0;
		z0 = zs;
		rt_log("[gxzone4h] %.1f s, lever %s: a frame: tried %.1f, drawn before d3d8_host_draw %.1f (%.1f us each, the whole of d3d8.c's and the back end's work; the run alone %.1f us), refused: %s%s; no S-key binding %.1f, back end refused %.1f; R hashed %.1f, R stores counted %.1f, S-keys made %.1f; S-index: bound %.1f, rebound %.1f (textures moved %.1f, key incomplete %llu), heads changed %llu, collisions %llu; dry: compared %llu, different %llu (not reached %llu; the read set's id stale %llu, the Z1 entry %llu)%s%s%s%s%s\n",
		       (double)(now - since) * 1e-9, g_z4h_on ? "on" : "off",
		       (double)(hs.tried - h0.tried) / fr, (double)hhits / fr,
		       hhits ? (double)(hs.drawn_ns - h0.drawn_ns) /
				       (double)hhits / 1e3 :
			       0.0,
		       g_z4hs.runs != hr0 ?
			       (double)(g_z4hs.ns - hi0) /
				       (double)(g_z4hs.runs - hr0) / 1e3 :
			       0.0,
		       hwhy[0] ? hwhy : "none", hgate,
		       (double)(hs.find_miss - h0.find_miss) / fr,
		       (double)(hs.run_refused - h0.run_refused) / fr,
		       (double)(hs.rmade - h0.rmade) / fr,
		       (double)(hs.rgen_bumps - h0.rgen_bumps) / fr,
		       (double)(hs.skey_made - h0.skey_made) / fr,
		       (double)(g_z4hs.binds - hb0) / fr,
		       (double)(g_z4hs.rebinds - hh0) / fr,
		       (double)g_z4hs.rebind_tex / fr,
		       (unsigned long long)g_z4hs.incomplete,
		       (unsigned long long)g_z4hs.head_changed,
		       (unsigned long long)g_z4hs.collisions,
		       (unsigned long long)hs.dry_compared,
		       (unsigned long long)hs.dry_different,
		       (unsigned long long)hs.dry_unbound,
		       (unsigned long long)hs.dry_rset_stale,
		       (unsigned long long)hs.dry_z1,
		       hs.dry_first[0] ? "; the first different: " : "",
		       hs.dry_first,
		       g_z4hs.first[0] ? "; the first incomplete: " : "",
		       g_z4hs.first, zw);
		h0 = hs, hb0 = g_z4hs.binds, hr0 = g_z4hs.runs, hi0 = g_z4hs.ns,
		hh0 = g_z4hs.rebinds;
		if (g_zpkt.armed && (g_zpkt.log || g_z4_log || g_z4r_log) &&
		    !g_zpkt.lg)
			g_zpkt.lg =
				(struct ZpktLog *)calloc(1, sizeof(*g_zpkt.lg));
		if (g_zpkt.armed && (g_zpkt.log || g_z4_log || g_z4r_log) &&
		    g_zpkt.lg) {
			/*
			 * the runtime's line: its hits a frame
			 * and their clock (hook to return),
			 * CONT, the loads it made, the segments
			 * by how they ended, what refused, the
			 * lazy word, the store of program and
			 * map lists, the dry check. The
			 * window's start (f0, p0, k0) the
			 * heap's: nothing of it in MEM1's
			 * statics
			 */
			struct D3d8PktFront f0 = g_zpkt.lg->f0;
			WlD3d8PktStats p0 = g_zpkt.lg->p0;
			const uint64_t k0 = g_zpkt.lg->k0;
			struct D3d8PktFront f;
			WlD3d8PktStats ps;
			WlD3d8Z4SplitStats ss;

			d3d8_zone4_pkt_stats(&f);
			wl_d3d8_pkt_stats(&ps);
			wl_d3d8_z4raw_split_stats(&ss);
			char pw[400], pe[300];
			int at = 0;

			pw[0] = 0;
			for (unsigned int r = 1;
			     r < WL_D3D8_PKT_WHY_COUNT && at >= 0 &&
			     at < (int)sizeof(pw);
			     ++r)
				if (ps.refused[r] != p0.refused[r])
					at += snprintf(pw + at,
						       sizeof(pw) - (size_t)at,
						       "%s%s %.1f",
						       at ? ", " : "",
						       wl_d3d8_pkt_why_name(r),
						       (double)(ps.refused[r] -
								p0.refused[r]) /
							       fr);
			at = 0;
			pe[0] = 0;
			for (unsigned int r = 0;
			     r < WL_D3D8_PKT_EXIT_COUNT && at >= 0 &&
			     at < (int)sizeof(pe);
			     ++r)
				if (ps.exits[r] != p0.exits[r])
					at += snprintf(pe + at,
						       sizeof(pe) - (size_t)at,
						       "%s%s %.1f",
						       at ? ", " : "",
						       wl_d3d8_pkt_exit_name(r),
						       (double)(ps.exits[r] -
								p0.exits[r]) /
							       fr);
			const uint64_t timed = f.timed - f0.timed,
				       drawn = ps.draws - p0.draws;
			struct GxZone4Stats dst = { 0 };

			if (g_zpkt.dry)
				dst = g_zpkt.dry->st;
			rt_log("[zpkt] %.1f s, lever %d: a frame: runtime hits %.1f (%.1f us each, hook to return), CONT %.1f, lists called %.1f, loads: position %.1f, light sets %.1f, normal matrices %.1f, fog %.1f, REG2 %.1f; instances %.1f, classes %.1f; slice 1's run (no lists) %.1f; refused: %s; segments %.1f, ended by: %s (the front's hook %.1f, the device's guard %.1f); lazy bits: at entries %llu (%x), at exits %llu (%x), at closes %x; light sets' copies %.2f, keys %.2f; lists: P %u (%u KB, shared %llu), M %u (%u KB, shared %llu), split %llu, kept whole %llu (cap %llu, order %llu, bad %llu), store %u of %u KB (most %u), waiting %u; dry: %llu draws, register files compared %llu, different %llu, unread %llu (%llu)%s%s\n",
			       (double)(now - since) * 1e-9,
			       d3d8_zone4_pkt_get(), (double)drawn / fr,
			       timed ? (double)(f.drawn_ns - f0.drawn_ns) /
					       (double)timed / 1e3 :
				       0.0,
			       (double)(ps.cont - p0.cont) / fr,
			       (double)(ps.lists_called - p0.lists_called) / fr,
			       (double)(ps.pos_loads - p0.pos_loads) / fr,
			       (double)(ps.set_loads - p0.set_loads) / fr,
			       (double)(ps.nrm_loads - p0.nrm_loads) / fr,
			       (double)(ps.fog_loads - p0.fog_loads) / fr,
			       (double)(ps.reg2_loads - p0.reg2_loads) / fr,
			       (double)(ps.inst_made - p0.inst_made) / fr,
			       (double)(ps.class_made - p0.class_made) / fr,
			       (double)(f.nolists - f0.nolists) / fr,
			       pw[0] ? pw : "none",
			       (double)(ps.enters - p0.enters) / fr,
			       pe[0] ? pe : "none",
			       (double)(f.hook_exits - f0.hook_exits) / fr,
			       (double)(ps.guarded - p0.guarded) / fr,
			       (unsigned long long)ps.lazy_entry,
			       (unsigned int)ps.lazy_entry_bits,
			       (unsigned long long)ps.lazy_exit,
			       (unsigned int)ps.lazy_exit_bits,
			       (unsigned int)ps.close_bits,
			       (double)(f.lights_made - f0.lights_made) / fr,
			       (double)(g_zpkt.lskeys - k0) / fr, ss.lists[0],
			       ss.bytes[0] >> 10,
			       (unsigned long long)ss.shared[0], ss.lists[1],
			       ss.bytes[1] >> 10,
			       (unsigned long long)ss.shared[1],
			       (unsigned long long)ss.split,
			       (unsigned long long)(ss.whole_kept[0] +
						    ss.whole_kept[1] +
						    ss.whole_kept[2] +
						    ss.whole_kept[3]),
			       (unsigned long long)ss.whole_kept[0],
			       (unsigned long long)ss.whole_kept[1],
			       (unsigned long long)ss.whole_kept[2],
			       (ss.bytes[0] + ss.bytes[1]) >> 10, ss.cap >> 10,
			       ss.peak_bytes >> 10, ss.retiring,
			       (unsigned long long)ps.dry,
			       (unsigned long long)dst.raw_compared,
			       (unsigned long long)dst.raw_different,
			       (unsigned long long)dst.raw_unread,
			       (unsigned long long)g_zpkt.dry_unread,
			       g_zpkt.dry && g_zpkt.dry->st.raw_first[0] ?
				       "; the first different: " :
				       "",
			       g_zpkt.dry ? g_zpkt.dry->st.raw_first : "");
			{
				/*
				 * the [zpktx] line: the lever's
				 * bits, the misses a frame (the
				 * way's draws the runtime did
				 * not draw: the gate's "misses
				 * under 30"), the segments a
				 * frame (its "transitions under
				 * 25"), and each item's counts
				 */
				struct D3d8Z4HStats hs;
				WlD3d8Z4Stats zd;

				d3d8_zone4_hoist_stats(&hs);
				wl_d3d8_z4_stats(&zd);
				WlD3d8LitKeepStats lk;
				uint64_t df[3], dd[4];

				wl_d3d8_litkeep_stats(&lk);
				d3d8_zone4_deferred_stats(df);
				d3d8_zone4_deferred_dry(dd);
				rt_log("[zpktx] lever %u: a frame: misses %.1f (the way's draws not drawn by the runtime, of %.1f), segments %.1f; an instance's set (1): drawn %.1f, sets kept %.1f, made %.1f, given up %.1f; none bound (2): drawn %.1f; the table's sets made at the run (8): %.1f; refused: the kind off %.1f, the set made not the record's %.1f, not given %.1f; Z4's own run refused as slice 3's kind %.1f; the processor's colours kept (4): hits %.1f (%.0f vertices), made %.1f (%.0f), given up %.1f, refused %.1f, %u of %u KB, dry %llu different %llu; the body's setters (16): deferred %.1f, settled %.1f (early, a release from elsewhere: %.1f), made at once %.1f, dry: settlements compared %llu, different %llu, past the log %llu\n",
				       (unsigned int)g_zpkt.ext,
				       (double)((hs.tried - g_zpkt.lg->tried0) -
						(drawn)) /
					       fr,
				       (double)(hs.tried - g_zpkt.lg->tried0) /
					       fr,
				       (double)(ps.enters - p0.enters) / fr,
				       (double)(ps.ilit_draws - p0.ilit_draws) /
					       fr,
				       (double)(ps.iset_kept - p0.iset_kept) /
					       fr,
				       (double)(ps.iset_made - p0.iset_made) /
					       fr,
				       (double)(ps.iset_evicted -
						p0.iset_evicted) /
					       fr,
				       (double)(ps.nonebound_draws -
						p0.nonebound_draws) /
					       fr,
				       (double)(ps.set_made - p0.set_made) / fr,
				       (double)(ps.refused[WL_D3D8_PKT_EXT] -
						p0.refused[WL_D3D8_PKT_EXT]) /
					       fr,
				       (double)(ps.refused[WL_D3D8_PKT_MADE] -
						p0.refused[WL_D3D8_PKT_MADE]) /
					       fr,
				       (double)(ps.not_given - p0.not_given) /
					       fr,
				       (double)(zd.refused[WL_D3D8_Z4_EXT] -
						g_zpkt.lg->z4ext0) /
					       fr,
				       (double)(lk.hits - g_zpkt.lg->lk0.hits) /
					       fr,
				       (double)(lk.hit_vertices -
						g_zpkt.lg->lk0.hit_vertices) /
					       fr,
				       (double)(lk.made - g_zpkt.lg->lk0.made) /
					       fr,
				       (double)(lk.made_vertices -
						g_zpkt.lg->lk0.made_vertices) /
					       fr,
				       (double)(lk.evicted -
						g_zpkt.lg->lk0.evicted) /
					       fr,
				       (double)(lk.refused -
						g_zpkt.lg->lk0.refused) /
					       fr,
				       lk.bytes >> 10, lk.cap >> 10,
				       (unsigned long long)lk.dry,
				       (unsigned long long)lk.dry_different,
				       (double)(df[0] - g_zpkt.lg->df0[0]) / fr,
				       (double)(df[1] - g_zpkt.lg->df0[1]) / fr,
				       (double)(dd[3] - g_zpkt.lg->de0) / fr,
				       (double)(df[2] - g_zpkt.lg->df0[2]) / fr,
				       (unsigned long long)dd[0],
				       (unsigned long long)dd[1],
				       (unsigned long long)dd[2]);
				g_zpkt.lg->tried0 = hs.tried,
				g_zpkt.lg->hits0 = hs.hits,
				g_zpkt.lg->z4ext0 = zd.refused[WL_D3D8_Z4_EXT];
				g_zpkt.lg->lk0 = lk;
				memcpy(g_zpkt.lg->df0, df, sizeof(df));
				g_zpkt.lg->de0 = dd[3];
			}
			/*
			 * (zpktfast) the [zpktfast] line: the
			 * lever's value, a frame's passes whose
			 * content took its number again, the
			 * lights' copies left in the packet,
			 * the instances' sets made in one light
			 * step, and the dry check's compare of
			 * those sets (found or made) with
			 * begin's step: compared, different
			 * (the console's "0 different")
			 */
			rt_log("[zpktfast] lever %u: a frame: passes numbered again by their content %.1f, the lights' copy left in the packet %.1f, an instance's set made in one light step %.1f (kept %.1f, made %.1f); dry: sets compared with begin's step %llu, different %llu\n",
			       (unsigned int)g_zpkt.fast,
			       (double)(f.pass_kept - f0.pass_kept) / fr,
			       (double)(f.lights_kept - f0.lights_kept) / fr,
			       (double)(ps.fast_made - p0.fast_made) / fr,
			       (double)(ps.iset_kept - p0.iset_kept) / fr,
			       (double)(ps.iset_made - p0.iset_made) / fr,
			       (unsigned long long)ps.fast_dry,
			       (unsigned long long)ps.fast_dry_different);
			/*
			 * the [zpktfast2] line: the fast path's items a frame,
			 * and the dry checks' compares
			 */
			rt_log("[zpktfast2] a frame: heads given by their number %.1f (held in the packet %.1f, from the record %.1f; the table's %u of %u, emptied %llu), values held %.1f, the Z1 packet in its own fields %.1f, the scene's note from its plan %.1f, the sun's directions held %.1f (made %.1f), gates held %.1f; dry: heads compared %llu, different %llu; values compared %llu, different %llu; the hold compared %llu, different %llu\n",
			       (double)(g_zhead.given - g_zpkt.lg->hg0) / fr,
			       (double)(g_zhead.kept - g_zpkt.lg->hk0) / fr,
			       (double)(g_zhead.none - g_zpkt.lg->hn0) / fr,
			       g_zhead.t ? (unsigned int)g_zhead.t->n : 0u,
			       (unsigned int)Z4_HEADS_CAP,
			       (unsigned long long)g_zhead.emptied,
			       (double)(f.vals_held - f0.vals_held) / fr,
			       (double)(f.native_lean - f0.native_lean) / fr,
			       (double)(f.scene_planned - f0.scene_planned) /
				       fr,
			       (double)(f.sun_kept - f0.sun_kept) / fr,
			       (double)(f.sun_made - f0.sun_made) / fr,
			       (double)(f.gates_held - f0.gates_held) / fr,
			       (unsigned long long)g_zhead.dry,
			       (unsigned long long)g_zhead.dry_different,
			       (unsigned long long)f.vals_dry,
			       (unsigned long long)f.vals_dry_different,
			       (unsigned long long)f.hold_dry,
			       (unsigned long long)f.hold_dry_different);
			g_zpkt.lg->hg0 = g_zhead.given,
			g_zpkt.lg->hk0 = g_zhead.kept,
			g_zpkt.lg->hn0 = g_zhead.none;
			g_zpkt.lg->f0 = f, g_zpkt.lg->p0 = ps,
			g_zpkt.lg->k0 = g_zpkt.lskeys;
		}
	}
}

/* --- present */
void gfx_present(GfxTex *backbuffer)
{
	if (!g_up)
		return;
	if (backbuffer && backbuffer != g_bb)
		g_bb = backbuffer;
	heap_alert_present();
	crowd_present();
	const unsigned int px_drawn = px_arm_now();
	/*
	 * FFXI_GX_SHOT=<frame>[,<frame>...]: the picture presented at those
	 * frames (up to 8), as the TV has it, written to the card and sent with
	 * the run's files, to set beside Dolphin's
	 */
	const char *shot_at = getenv("FFXI_GX_SHOT");
	int shot = 0, shot_next = 0;

	if (shot_at)
		for (const char *c = shot_at; *c;) {
			/* (v<visit>+<k>: above) */
			const long at =
				gx_frame_abs(gx_frame_parse(c, (char **)&c));
			shot |= (long)g_frames_total == at,
				shot_next |= (long)g_frames_total + 1 == at;
			while (*c == ',' || *c == ' ')
				++c;
			if (!at)
				break;
		}
	/*
	 * no shot of a frame FFXI_GX_REC records, nor of one while its
	 * recording is under way: the shot's bands (about 1.2 MB, kept from the
	 * present before) beside the recorder's own for its picture ran the
	 * crowd's heap short; the recording's 'P' is that frame's picture
	 */
	if (shot && rec_holds((long)g_frames_total))
		shot = 0,
		rt_log("[gx] frame %lu: no shot (FFXI_GX_REC's recording; its 'P' is the picture)\n",
		       (unsigned long)g_frames_total);
	if (shot_next && rec_holds((long)g_frames_total + 1))
		shot_next = 0;
	if (shot_next)
		/*
		 * (the device keeps the picture it presents from here: read
		 * back below)
		 */
		wl_d3d8_keep_frames(g_dev, true);
	/*
	 * FFXI_GX_BISECT=1: xiwl's newer paths switched during the run, a step
	 * every 100 frames from frame 1900, for
	 * FFXI_GX_SHOT=1800,2000,2200,2400 to show each: 1900 the light clamp
	 * off; 2100 the clamp on and the vertex-colour lighting the
	 * processor's; 2300 that back and every fixed-function register fetched
	 */
	if (env_on("FFXI_GX_BISECT")) {
		if (g_frames_total == 1900)
			wl_d3d8_set_light_clamp(false),
				rt_log("[gx] bisect: light clamp off\n");
		else if (g_frames_total == 2100)
			wl_d3d8_set_light_clamp(true),
				wl_d3d8_set_vcolit_old(true),
				rt_log("[gx] bisect: clamp on, vcolit old\n");
		else if (g_frames_total == 2300)
			wl_d3d8_set_vcolit_old(false),
				wl_d3d8_set_fetchlive_old(true),
				rt_log("[gx] bisect: vcolit back, fetchlive old\n");
	}
	/*
	 * FFXI_GX_STEP=<frame>:<switch>=<value>[,...]: sets a switch at that
	 * frame, to compare a console run's shots on either side of it. The
	 * switches are the names gx_step_apply knows; frames may be given as
	 * v<visit>+<k>.
	 */
	for (int lever = 0; lever < 2; ++lever)
		if (lever ? g_lever_steps[0] != 0 :
			    getenv("FFXI_GX_STEP") != NULL)
			for (const char *c = lever ? g_lever_steps :
						     getenv("FFXI_GX_STEP");
			     *c;) {
				char name[24];
				/*
				 * (v<visit>+<k>: above; -1 its visit not begun)
				 */
				long at = gx_frame_abs(
					gx_frame_parse(c, (char **)&c));
				size_t n = 0;

				if (*c != ':')
					break;
				for (++c;
				     *c && *c != '=' && n + 1 < sizeof(name);
				     ++c)
					name[n++] = *c;
				name[n] = 0;
				if (*c != '=')
					break;
				long val = strtol(c + 1, (char **)&c, 10);

				if ((long)g_frames_total == at || lever) {
					/*
					 * (Z4: a switch moved: the records of
					 * before end)
					 */
					gfx_gx_zone4_flush();
					if (!gx_step_apply(name, val))
						name[0] = '?';
					/*
					 * (every name above is in GX_SWITCHES)
					 */
					if (name[0] != '?' &&
					    gx_switch(name) >= 0) {
						gx_switches_read();
						g_gx_sw_now[gx_switch(name)] =
							val;
					}
					if (lever)
						rt_log("[gx] lever at frame %ld: %s %ld\n",
						       (long)g_frames_total,
						       name, val);
					else
						rt_log("[gx] step at frame %ld: %s %ld\n",
						       at, name, val);
				}
				while (*c == ',' || *c == ' ')
					++c;
			}
	g_lever_steps[0] = 0;
	/*
	 * (the targets themselves for FFXI_GX_TRACE only: read back on the
	 * console they came out one flat colour)
	 */
	if (trace_now() && rec_holds((long)g_frames_total))
		rt_log("[gx] trace at frame %lu: its targets not read back nor the arena scanned (FFXI_GX_REC records it)\n",
		       (unsigned long)g_frames_total);
	else if (trace_now()) {
		{
			/*
			 * (how much of the device's arena holds anything, a
			 * megabyte at a time)
			 */
			char line[200];
			size_t n = 0;

			for (uint32_t mb = 0; mb < (g_arena_bytes >> 20) &&
					      n + 12 < sizeof(line);
			     ++mb) {
				uint32_t nz = 0;

				for (uint32_t k = 0; k < (1u << 20); k += 16)
					nz += g_arena[(mb << 20) + k] != 0;
				n += (size_t)snprintf(
					line + n, sizeof(line) - n, " %u", nz);
			}
			rt_log("[gx] arena at %p: nonzero samples a MB (of 65536):%s\n",
			       g_arena, line);
		}
		/*
		 * the traced frame's targets as files beside the log
		 * (sd:/apps/xi-on-anything/rt<n>_<w>x<h>.bgra: B, G, R, A rows)
		 */
		int k = 0;

		for (uint32_t i = 0; i < MAP; ++i) {
			GfxTex *t = g_map[i];

			if (!t || t == (GfxTex *)1 || t->use != GFX_USE_RT ||
			    t == g_bb)
				continue;
			uint32_t pitch = (t->w * 4 + 63) & ~63u;
			uint8_t *px = (uint8_t *)malloc((size_t)pitch * t->h);

			if (!px)
				continue;
			gfx_tex_read(t, 0, 0, px, pitch);
			char path[96];

			snprintf(path, sizeof(path),
				 "sd:/apps/xi-on-anything/rt%d_%ux%u_%u.bgra",
				 k++, t->w, t->h, pitch);
			FILE *f = fopen(path, "wb");

			if (f)
				fwrite(px, 1, (size_t)pitch * t->h, f),
					fclose(f);
			uint32_t a0 = 0, a255 = 0, amid = 0;

			for (uint32_t y = 0; y < t->h; ++y)
				for (uint32_t x = 0; x < t->w; ++x) {
					uint8_t a = px[(size_t)y * pitch +
						       x * 4 + 3];
					a0 += a == 0, a255 += a == 255,
						amid += a && a != 255;
				}
			rt_log("[gx] target %08x %ux%u written to %s; alpha 0 at %u, 255 at %u, between at %u\n",
			       t->im.data_va, t->w, t->h, path,
			       (unsigned int)a0, (unsigned int)a255,
			       (unsigned int)amid);
			if (f && t->w >= 256)
				xi_wii_send_file(path, strrchr(path, '/') + 1);
			free(px);
		}
		g_target_set = 0;
	}
	/*
	 * (FFXI_GX_PIXLOG: the frames retired since read and logged, the window
	 * begun or ended; this frame's picture taken by the stream at its
	 * end_frame within the present, with its arm)
	 */
	px_present();
	g_px_frame = (long)g_frames_total;
	g_px_want = g_px_on && g_px_frame <= g_px_to &&
		    (g_px_frame - g_px_from) % g_px_step == 0;
	g_px_arm = g_px_want ? px_drawn : 0u;
#if defined(__wii__)
	WlD3d8Stats zone_stats;
	const int timing_zone = xi_zone_time_pending;

	if (timing_zone)
		/* present resets this frame's draws */
		wl_d3d8_stats(g_dev, &zone_stats);
#endif
	wl_d3d8_present(g_dev);
#if defined(__wii__)
	if (timing_zone)
		xi_zone_time_present((uint32_t)g_frames_total,
				     zone_stats.draws);
#endif
	g_px_want = 0;
	if (shot && !g_shot_old) {
		/*
		 * the picture presented, as the TV has it (the EFB's, before
		 * the display copy): RGBA rows, 640 (16:9: 850) x 480, read
		 * back 16 rows at a time into one 40 KB strip and written to
		 * the card as they come (wl_d3d8_read_frame_rows), the device's
		 * bands given back after the last; the device kept on for a
		 * next frame's shot
		 */
		enum { STRIP_ROWS = 16 };
		/*
		 * (16:9: 850 wide, the EFB's columns widened back as the TV
		 * shows them)
		 */
		const uint32_t vw = g_view_w;
		uint8_t *px = (uint8_t *)malloc(vw * STRIP_ROWS * 4u);
		WlResult fr = px ? wl_d3d8_read_frame_rows(g_dev, px, vw, 480,
							   0, STRIP_ROWS) :
				   WL_ERR_NOMEM;
		uint32_t y = 0;

		if (fr == WL_OK) {
			char path[96], name[48];

			snprintf(name, sizeof(name), "frame_%lu_%ux480.rgba",
				 (unsigned long)g_frames_total,
				 (unsigned int)vw);
			snprintf(path, sizeof(path),
				 "sd:/apps/xi-on-anything/%s", name);
			FILE *f = fopen(path, "wb");
			int wrote = f != NULL;

			for (; fr == WL_OK;) {
				if (wrote)
					wrote = fwrite(px, 1,
						       vw * STRIP_ROWS * 4u,
						       f) ==
						vw * STRIP_ROWS * 4u;
				y += STRIP_ROWS;
				if (y >= 480u)
					break;
				fr = wl_d3d8_read_frame_rows(g_dev, px, vw, 480,
							     y, STRIP_ROWS);
			}
			if (f && fclose(f) != 0)
				wrote = 0;
			if (fr == WL_OK && wrote) {
				rt_log("[gx] frame %lu written to %s\n",
				       (unsigned long)g_frames_total, path);
				xi_wii_send_file(path, name);
			} else if (fr == WL_OK)
				rt_log("[gx] frame %lu not written to %s\n",
				       (unsigned long)g_frames_total, path);
		}
		if (fr != WL_OK)
			rt_log("[gx] frame %lu not read back (%s%s)\n",
			       (unsigned long)g_frames_total,
			       wl_result_name(fr),
			       y ? ", part of the way" : "");
		free(px);
		if (!shot_next)
			/*
			 * (and the device's bands given back, if a read stopped
			 * short)
			 */
			wl_d3d8_keep_frames(g_dev, false);
	}
	if (shot && g_shot_old) {
		/*
		 * the picture presented, as the TV has it (read back from the
		 * XFB): RGBA rows, 640 (16:9: 850) x 480
		 */
		const uint32_t vw = g_view_w;
		uint8_t *px = (uint8_t *)malloc(vw * 480u * 4u);
		WlResult fr = px ? wl_d3d8_read_frame(g_dev, px, vw, 480) :
				   WL_ERR_NOMEM;
		if (fr != WL_OK)
			rt_log("[gx] frame %lu not read back (%s)\n",
			       (unsigned long)g_frames_total,
			       wl_result_name(fr));
		if (fr == WL_OK) {
			char path[96], name[48];

			snprintf(name, sizeof(name), "frame_%lu_%ux480.rgba",
				 (unsigned long)g_frames_total,
				 (unsigned int)vw);
			snprintf(path, sizeof(path),
				 "sd:/apps/xi-on-anything/%s", name);
			FILE *f = fopen(path, "wb");

			if (f) {
				fwrite(px, 1, vw * 480u * 4u, f);
				fclose(f);
				rt_log("[gx] frame %lu written to %s\n",
				       (unsigned long)g_frames_total, path);
				xi_wii_send_file(path, name);
			}
		}
		free(px);
		wl_d3d8_keep_frames(g_dev, false);
	}
	rec_present();
	dtrace_present();
	g_scratch_chunk = 0;
	g_scratch_at = 0;
	native_frame();
	++g_frames_total;
	/*
	 * (the device's target after a present is given again at the next draw)
	 */
	g_target_set = 0;
	g_st.frames++;
	uint64_t now = gfx_now_ns();

	if (g_z3_armed > 0) {
		/*
		 * every 2 s: zone_draw's draws, runs and time a frame by the
		 * lever's state, the run's way (of the runs those with their
		 * textures bound; the draws begun for no list kept, the
		 * device's refusals by reason; the old path after a run), the
		 * dry check's comparisons
		 */
		static uint64_t since, w[4];
		static struct GxZone3Clock c0;

		zone3_clock_frame(&g_z3c, g_z3_on);
		if (!since) {
			since = now;
			c0 = g_z3c;
		}
		if ((g_z3_log || g_log) && now - since >= 2000000000ull) {
			const uint64_t frames = g_z3c.frames[1] - c0.frames[1];
			const double fr = (double)(frames ? frames : 1);
			char why[200], clock[400];
			int at = 0;

			why[0] = 0;
			for (unsigned int r = 1;
			     r < WL_D3D8_Z3_WHY_COUNT && at >= 0 &&
			     at < (int)sizeof(why);
			     ++r)
				if (g_z3st.refused[r])
					at += snprintf(why + at,
						       sizeof(why) - (size_t)at,
						       "%s%s %.1f",
						       at ? ", " : "",
						       wl_d3d8_z3_why_name(r),
						       g_z3st.refused[r] / fr);
			zone3_clock_text(clock, sizeof(clock), &g_z3c, &c0, 1);
			rt_log("[gxzone3] %.1f s: %s; on, a frame: runs with their textures bound %.1f, no list %.1f, refused: %s; the old path after a run %.1f; lever %s; dry: compared %llu, different %llu (begin refused %llu; FIFO bytes after a run: state %llu tev %llu texture %llu matrix %llu layout %llu; a value %llu)%s%s\n",
			       (double)(now - since) * 1e-9, clock,
			       (g_z3st.runs_tex - w[0]) / fr,
			       (g_z3st.no_list - w[1]) / fr,
			       why[0] ? why : "none",
			       (g_z3st.drawn_old - w[2]) / fr,
			       g_z3_on ? "on" : "paused",
			       (unsigned long long)g_z3st.compared,
			       (unsigned long long)g_z3st.different,
			       (unsigned long long)g_z3st.begin_refused,
			       (unsigned long long)
				       g_z3st.diff_fifo[WL_GX_FIFO_STATE],
			       (unsigned long long)
				       g_z3st.diff_fifo[WL_GX_FIFO_TEV],
			       (unsigned long long)
				       g_z3st.diff_fifo[WL_GX_FIFO_TEXTURE],
			       (unsigned long long)
				       g_z3st.diff_fifo[WL_GX_FIFO_MATRIX],
			       (unsigned long long)
				       g_z3st.diff_fifo[WL_GX_FIFO_LAYOUT],
			       (unsigned long long)g_z3st.diff_field,
			       g_z3st.first[0] ? "; the first: " : "",
			       g_z3st.first);
			w[0] = g_z3st.runs_tex, w[1] = g_z3st.no_list,
			w[2] = g_z3st.drawn_old;
			memset(g_z3st.refused, 0, sizeof(g_z3st.refused));
			since = now;
			c0 = g_z3c;
		}
	}
	if (g_z4_armed > 0) {
		/*
		 * every 2 s: zone_draw's draws, runs and time a frame by the
		 * lever's state, the records kept and their bytes, hits,
		 * refusals by reason, the captures' fates, the dry check
		 */
		static uint64_t since;
		static struct GxZone4Clock c0;
		static struct GxZone4Stats w;

		zone4_clock_frame(&g_z4c, g_z4_on);
		if (g_z4r_armed)
			g_z4rc.frames[g_z4r_on != 0]++;
		zone4_frame(&g_z4);
		if (g_cpk) {
			cpkt_frame(g_cpk);
			cpkt_log_due(now);
		}
		if (!since) {
			since = now;
			c0 = g_z4c;
		}
		if (zpkt_lines_due(g_z4_log, g_z4r_log, g_zpkt.log) &&
		    now - since >= 2000000000ull) {
			z4_log(now, since, c0, w);
			w = g_z4.st;
			since = now;
			c0 = g_z4c;
		}
	}
	if (!g_st.since) {
		g_st.since = now;
		if (!g_dr0_had) {
			wl_d3d8_draw_stats(g_dev, &g_dr0);
			g_dr0_had = true;
		}
	}
	if (g_log && now - g_st.since >= 2000000000ull) {
		WlD3d8Stats ds;

		wl_d3d8_stats(g_dev, &ds);
		WlD3d8DrawStats dr;

		wl_d3d8_draw_stats(g_dev, &dr);
		double s = (double)(now - g_st.since) * 1e-9,
		       fr = (double)g_st.frames;
		/*
		 * the arena's high water, roughly: the quarter-megabytes in
		 * which a sample (one byte in 4 KB) has been written
		 */
		uint32_t touched = 0;

		for (uint32_t q = 0; q < (g_arena_bytes >> 18); ++q)
			for (uint32_t k = 0; k < (1u << 18); k += 4096)
				if (g_arena[(q << 18) + k]) {
					++touched;
					break;
				}
		if (g_litlog_old < 0)
			g_litlog_old = env_on("FFXI_GX_LITLOGOLD");
		if (g_litlog_old)
			rt_log("[gx] %.1f fps: %.0f draws, %.0f vertices a frame; not drawn as asked %u (the device's count), textures refused %u, odd vertex layouts %u, no target %u; arena used to %.2f of %u MB; lit %.0f vertices a frame, %.0f of them by the processor (over 5 lights %.0f, specular %.0f, vertex-colour material %.0f, point or spot %.0f); skipped %.0f draws (%.0f vertices) a frame with a world-view of zeros\n",
			       fr / s, g_st.draws / fr, g_st.verts / fr,
			       ds.unsupported, g_unsupported_tex, g_odd_layout,
			       g_skips[GFX_SKIP_NO_TARGET], touched / 4.0,
			       (unsigned int)(g_arena_bytes >> 20),
			       g_st.lit_verts / fr, g_st.cpu_lit_verts / fr,
			       g_st.why_many / fr, g_st.why_spec / fr,
			       g_st.why_vcol / fr, g_st.why_point / fr,
			       g_st.zero_draws / fr, g_st.zero_verts / fr);
		{
			/*
			 * the device's own count of the vertices its processor
			 * lit (xiwl's light.c d3d8_ff_begin: the vertices
			 * fetched, each once a draw), by reason, a frame; and
			 * the "[gx] lit:" line: GX's point lights, the
			 * vertex-colour material's half, the material's words
			 */
			static WlD3d8DrawStats lw;
			static bool lw_had;
			char why[640];
			int at = 0;

			why[0] = 0;
			if (!lw_had) {
				lw = g_dr0;
				lw_had = true;
			}
			for (unsigned int r = 1;
			     r < WL_D3D8_FFWHY_COUNT && at >= 0 &&
			     at < (int)sizeof(why);
			     ++r)
				if (dr.ff_cpu_why[r] != lw.ff_cpu_why[r])
					at += snprintf(
						why + at,
						sizeof(why) - (size_t)at,
						"%s%s %.0f (%.1f draws)",
						at ? ", " : "",
						wl_d3d8_ff_why_name(r),
						(dr.ff_cpu_why[r] -
						 lw.ff_cpu_why[r]) /
							fr,
						(dr.ff_cpu_why_draws[r] -
						 lw.ff_cpu_why_draws[r]) /
							fr);
			char why_us[320];

			if (dr.prelit_draws != lw.prelit_draws)
				rt_log("[gx] creator prelit: %u draws, %u vertices, %u dry draws, %u mismatched vertices this window\n",
				       dr.prelit_draws - lw.prelit_draws,
				       dr.prelit_vertices - lw.prelit_vertices,
				       dr.prelit_dry_draws -
					       lw.prelit_dry_draws,
				       dr.prelit_bad_vertices -
					       lw.prelit_bad_vertices);
			int at_us = 0;

			why_us[0] = 0;
			for (unsigned int r = 1;
			     r < WL_D3D8_FFWHY_COUNT && at_us >= 0 &&
			     at_us < (int)sizeof(why_us);
			     ++r)
				if (dr.ff_cpu_why_us[r] != lw.ff_cpu_why_us[r])
					at_us += snprintf(
						why_us + at_us,
						sizeof(why_us) - (size_t)at_us,
						"%s%s %.0f", at_us ? ", " : "",
						wl_d3d8_ff_why_name(r),
						(dr.ff_cpu_why_us[r] -
						 lw.ff_cpu_why_us[r]) /
							fr);
			if (!g_litlog_old)
				rt_log("[gx] %.1f fps: %.0f draws, %.0f vertices a frame; not drawn as asked %u (the device's count), textures refused %u, odd vertex layouts %u, no target %u; arena used to %.2f of %u MB; lit %.0f vertices a frame (as drawn), the processor lighting %.0f vertices of %.1f draws (the device's count: %s); skipped %.0f draws (%.0f vertices) a frame with a world-view of zeros\n",
				       fr / s, g_st.draws / fr, g_st.verts / fr,
				       ds.unsupported, g_unsupported_tex,
				       g_odd_layout,
				       g_skips[GFX_SKIP_NO_TARGET],
				       touched / 4.0,
				       (unsigned int)(g_arena_bytes >> 20),
				       g_st.lit_verts / fr,
				       (dr.ff_cpu_vertices -
					lw.ff_cpu_vertices) /
					       fr,
				       (dr.ff_cpu_draws - lw.ff_cpu_draws) / fr,
				       why[0] ? why : "none",
				       g_st.zero_draws / fr,
				       g_st.zero_verts / fr);
			rt_log("[gx] lit: a frame, GX's point lights in %.1f draws (%.1f given, %.1f left out past their range, %.1f straddled), %.1f draws in GX's eye space; the vertex-colour material at half %.1f (by the lights' bound %.1f, within FFXI_GX_LHTOL %.1f), a sum past 1 at half or not for its colours %.1f; normals Direct3D leaves unnormalised %.1f; the material's colours sent as words %.1f; every draw sent as structures %.1f\n",
			       (dr.pl_draws - lw.pl_draws) / fr,
			       (dr.pl_lights - lw.pl_lights) / fr,
			       (dr.pl_dropped - lw.pl_dropped) / fr,
			       (dr.pl_straddle - lw.pl_straddle) / fr,
			       (dr.pl_eye - lw.pl_eye) / fr,
			       (dr.lh_draws - lw.lh_draws) / fr,
			       (dr.lh_bound_draws - lw.lh_bound_draws) / fr,
			       (dr.lh_tol_draws - lw.lh_tol_draws) / fr,
			       (dr.lh_bright - lw.lh_bright) / fr,
			       (dr.ff_unnormal - lw.ff_unnormal) / fr,
			       (dr.mat_words - lw.mat_words) / fr,
			       (dr.emit_structs - lw.emit_structs) / fr);
			if (g_drawkinds) {
				char kl[200];
				int ka = 0;

				kl[0] = 0;
				for (unsigned int k = 0;
				     k < GX_NKINDS && ka >= 0 &&
				     ka < (int)sizeof(kl);
				     ++k)
					ka += snprintf(kl + ka,
						       sizeof(kl) - (size_t)ka,
						       "%s%s %.1f",
						       k ? ", " : "",
						       GX_KIND_NAMES[k],
						       g_st.kind[k] / fr);
				rt_log("[gx] kinds: a frame, the draws given to the back end by kind: %s (%.1f in all; the line above's %.0f counts the draws the back end drew)\n",
				       kl,
				       (double)(g_st.kind[0] + g_st.kind[1] +
						g_st.kind[2] + g_st.kind[3] +
						g_st.kind[4] + g_st.kind[5] +
						g_st.kind[6] + g_st.kind[7]) /
					       fr,
				       g_st.draws / fr);
			}
			if (wl_d3d8_get_prolitlog() ||
			    dr.pv_dry_draws != lw.pv_dry_draws ||
			    dr.pv_draws != lw.pv_draws)
				rt_log("[gx] prolit: a frame, by reason the microseconds the processor's lighting took: %s; point-atten's lights %.1f (box held the light %.1f; the nearest vertex clear of it %.1f, not %.1f; least distance to a vertex %g); bright-inexact's vertices %.0f, %.0f of them clamped; the lit inputs of %.1f draws seen: unchanged %.1f, the view alone %.1f, the lights %.1f, the vertices %.1f, new %.1f; pointvtx: %.1f draws GX's by the vertices, dry %.1f draws (%.0f vertices, %.0f at a sum of 0)\n",
				       why_us[0] ? why_us : "none",
				       (dr.pa_lights - lw.pa_lights) / fr,
				       (dr.pa_box0 - lw.pa_box0) / fr,
				       (dr.pa_vtx_clear - lw.pa_vtx_clear) / fr,
				       (dr.pa_vtx_bad - lw.pa_vtx_bad) / fr,
				       (double)dr.pa_vmin,
				       (dr.bi_verts - lw.bi_verts) / fr,
				       (dr.bi_clamped - lw.bi_clamped) / fr,
				       (dr.rp_draws - lw.rp_draws) / fr,
				       (dr.rp_same - lw.rp_same) / fr,
				       (dr.rp_view - lw.rp_view) / fr,
				       (dr.rp_lights - lw.rp_lights) / fr,
				       (dr.rp_verts - lw.rp_verts) / fr,
				       (dr.rp_new - lw.rp_new) / fr,
				       (dr.pv_draws - lw.pv_draws) / fr,
				       (dr.pv_dry_draws - lw.pv_dry_draws) / fr,
				       (dr.pv_dry_verts - lw.pv_dry_verts) / fr,
				       (dr.pv_dry_bad - lw.pv_dry_bad) / fr);
			if (wl_d3d8_get_brightvtx() || dr.bv_draws ||
			    dr.bv_dry_draws)
				/*
				 * (brightvtx) vcolit's draws past the bound
				 * that their vertices took at half, those a
				 * vertex kept the processor's; the dry check's
				 * would-be draws, its vertices the processor
				 * lit past 1 (0), and the external begins whose
				 * verdict from the zone's arrays differed from
				 * the fetched vertices' (0)
				 */
				rt_log("[gx] brightvtx %u: a frame %.1f draws at half by their vertices (%.0f vertices), %.1f kept the processor's by a vertex, %.1f verdicts walked (the rest kept); dry: %.1f draws (%.0f vertices), %u vertices past (since the start), %u verdicts differing\n",
				       wl_d3d8_get_brightvtx(),
				       (dr.bv_draws - lw.bv_draws) / fr,
				       (dr.bv_vertices - lw.bv_vertices) / fr,
				       (dr.bv_kept - lw.bv_kept) / fr,
				       (dr.bv_walks - lw.bv_walks) / fr,
				       (dr.bv_dry_draws - lw.bv_dry_draws) / fr,
				       (dr.bv_dry_vertices -
					lw.bv_dry_vertices) /
					       fr,
				       dr.bv_dry_bad, dr.bv_dry_differ);
			lw = dr;
		}
		if (wl_d3d8_get_upwriter() || dr.upw_draws) {
			/*
			 * UP draws written as words from the game's bytes since
			 * the start: draws and vertices, of them the
			 * interface's (pre-transformed), those set up and drawn
			 * the old way after all, and the draws it asked of and
			 * refused by the first reason
			 */
			rt_log("[gx] upwriter %s: %u draws (%u vertices; %u pre-transformed), %u the old way late; refused: primitive %u, format %u, state %u, memory %u, not flat %u (since the start)\n",
			       wl_d3d8_get_upwriter() ? "on" : "off",
			       (unsigned int)dr.upw_draws,
			       (unsigned int)dr.upw_vertices,
			       (unsigned int)dr.upw_rhw,
			       (unsigned int)dr.upw_late,
			       (unsigned int)dr.upw_refused[WL_D3D8_UPW_PRIM],
			       (unsigned int)dr.upw_refused[WL_D3D8_UPW_FORMAT],
			       (unsigned int)dr.upw_refused[WL_D3D8_UPW_STATE],
			       (unsigned int)dr.upw_refused[WL_D3D8_UPW_MEMORY],
			       (unsigned int)dr.upw_refused[WL_D3D8_UPW_FLAT]);
		}
		rt_log("[gx] arrays: fixed-function draws %u of %u asked (%u vertices), refused %u (processor-lit %u, coordinates %u, other %u); arrays seen %u, made %u, changed %u, dropped %u; lists called %u; budget peak %u KB, slots full %u, no memory %u (since the start); per-frame arrays %u draws (%u vertices; %u draws converted from the guest's bytes), refused %u, no room %u, ring %u KB, in one pass %u, colour 0 not in the arrays %u; region given back %u, kept %u (kept then given back by its bound %u), lent piece kept %u; scratch left to the fetch %u, kept at a present %u\n",
		       (unsigned int)dr.ffa_draws, (unsigned int)dr.ffa_asked,
		       (unsigned int)dr.ffa_vertices,
		       (unsigned int)dr.ffa_refused,
		       (unsigned int)dr.ffa_refused_lit,
		       (unsigned int)dr.ffa_refused_coords,
		       (unsigned int)dr.ffa_refused_other,
		       (unsigned int)dr.vbc_seen, (unsigned int)dr.vbc_made,
		       (unsigned int)dr.vbc_changed,
		       (unsigned int)dr.vbc_dropped, (unsigned int)dr.dl_calls,
		       (unsigned int)dr.vbc_peak_kb,
		       (unsigned int)dr.vbc_slots_full,
		       (unsigned int)dr.vbc_nomem, (unsigned int)dr.dyn_draws,
		       (unsigned int)dr.dyn_vertices,
		       (unsigned int)dr.dyn_direct,
		       (unsigned int)dr.dyn_refused, (unsigned int)dr.dyn_nomem,
		       (unsigned int)dr.dyn_kb, (unsigned int)dr.dyn_rows,
		       (unsigned int)dr.dyn_reg_c0,
		       (unsigned int)dr.vbc_region_given,
		       (unsigned int)dr.vbc_region_kept,
		       (unsigned int)dr.vbc_keep_ended,
		       (unsigned int)dr.vbc_lend_kept,
		       (unsigned int)dr.scratch_deferred,
		       (unsigned int)dr.scratch_kept);
		{
			static WlD3d8DrawStats aw;
			static bool aw_had;
			char miss[320], dyn[320], room[240];
			int mi = 0, di = 0, ri = 0;

			miss[0] = dyn[0] = room[0] = 0;
			if (!aw_had) {
				aw = g_dr0;
				aw_had = true;
			}
			for (unsigned int r = 0; r < WL_D3D8_VBCMISS_COUNT;
			     ++r) {
				if (mi >= 0 && mi < (int)sizeof(miss))
					mi += snprintf(
						miss + mi,
						sizeof(miss) - (size_t)mi,
						"%s%s %.1f", r ? ", " : "",
						wl_d3d8_vbc_miss_name(r),
						(dr.vbc_miss[r] -
						 aw.vbc_miss[r]) /
							fr);
				if (di >= 0 && di < (int)sizeof(dyn))
					di += snprintf(dyn + di,
						       sizeof(dyn) - (size_t)di,
						       "%s%s %.1f",
						       r ? ", " : "",
						       wl_d3d8_vbc_miss_name(r),
						       (dr.dyn_why[r] -
							aw.dyn_why[r]) /
							       fr);
			}
			/*
			 * (the reasons that sum to "no room", then those that
			 * are not of it: the region asked again later, a
			 * column)
			 */
			for (unsigned int r = 0;
			     r < WL_D3D8_VBCNOMEM_COUNT && ri >= 0 &&
			     ri < (int)sizeof(room);
			     ++r)
				ri += snprintf(room + ri,
					       sizeof(room) - (size_t)ri,
					       "%s%s %.1f",
					       r == WL_D3D8_VBCNOMEM_SUMMED ?
						       "; not of it: " :
					       r ? ", " :
						   "",
					       wl_d3d8_vbc_nomem_name(r),
					       (dr.vbc_nomem_why[r] -
						aw.vbc_nomem_why[r]) /
						       fr);
			const double asked = (dr.ffa_asked - aw.ffa_asked) / fr,
				     served =
					     (dr.ffa_draws - aw.ffa_draws) / fr,
				     dyns = (dr.dyn_draws - aw.dyn_draws) / fr;
			rt_log("[gx] arrays a frame: asked %.1f, from their arrays %.1f, from the frame's arrays %.1f, fetched %.1f; processor-lit (not asked) %.1f; not from their arrays by why: %s; of them from the frame's arrays: %s; slots full %.1f (the entry looked at least lately this frame's %.1f), none to give up %.1f, left alone skipped %.1f; entries given up for a new buffer %.1f, watches not armed %.1f; arrays seen %.1f, made %.1f, changed %.1f, dropped %.1f, no room %.1f (%s); the frame's arrays refused %.1f, no room %.1f (no ring %.1f), %.1f KB, given back after the draw %.1f (%.1f KB), gathered %.1f, written back late %.1f; entries %u live of %u, budget %u KB used (peak %u)\n",
			       asked, served, dyns,
			       asked > served + dyns ? asked - served - dyns :
						       0.0,
			       (dr.ffa_refused_lit - aw.ffa_refused_lit) / fr,
			       miss, dyn,
			       (dr.vbc_slots_full - aw.vbc_slots_full) / fr,
			       (dr.vbc_slots_now - aw.vbc_slots_now) / fr,
			       (dr.vbc_slots_none - aw.vbc_slots_none) / fr,
			       (dr.vbc_stale_skips - aw.vbc_stale_skips) / fr,
			       (dr.vbc_replaced - aw.vbc_replaced) / fr,
			       (dr.vbc_unwatched - aw.vbc_unwatched) / fr,
			       (dr.vbc_seen - aw.vbc_seen) / fr,
			       (dr.vbc_made - aw.vbc_made) / fr,
			       (dr.vbc_changed - aw.vbc_changed) / fr,
			       (dr.vbc_dropped - aw.vbc_dropped) / fr,
			       (dr.vbc_nomem - aw.vbc_nomem) / fr, room,
			       (dr.dyn_refused - aw.dyn_refused) / fr,
			       (dr.dyn_nomem - aw.dyn_nomem) / fr,
			       (dr.dyn_noring - aw.dyn_noring) / fr,
			       (dr.dyn_kb - aw.dyn_kb) / fr,
			       (dr.dyn_back - aw.dyn_back) / fr,
			       (dr.dyn_back_kb - aw.dyn_back_kb) / fr,
			       (dr.dyn_lit_gathered - aw.dyn_lit_gathered) / fr,
			       (dr.dyn_late_commits - aw.dyn_late_commits) / fr,
			       (unsigned int)dr.vbc_live,
			       (unsigned int)dr.vbc_entries,
			       (unsigned int)dr.vbc_used_kb,
			       (unsigned int)dr.vbc_peak_kb);
			aw = dr;
		}
		{
			/*
			 * the characters' own arrays drawn (FFXI_GX_CHARS=1), a
			 * frame: external draws, their indices, display lists
			 * made and called, sent instead, drawn as before (the
			 * device's refusals by reason), the lists' KB held and
			 * those released but not yet freed
			 */
			static WlD3d8DrawStats xw;
			static uint64_t nw[11];

			if (g_nst.draws || g_nst.fallback || g_nst.nothing ||
			    g_nst.no_scratch || g_nst.no_memory ||
			    g_nst.bad_index) {
				char why[256];
				int at = 0;

				why[0] = 0;
				for (unsigned int r = 1;
				     r < WL_D3D8_EXT_WHY_COUNT && at >= 0 &&
				     at < (int)sizeof(why);
				     ++r)
					if (dr.ext_refused[r] !=
					    xw.ext_refused[r])
						at += snprintf(
							why + at,
							sizeof(why) -
								(size_t)at,
							"%s%s %.1f",
							at ? ", " : "",
							wl_d3d8_ext_why_name(r),
							(dr.ext_refused[r] -
							 xw.ext_refused[r]) /
								fr);
				uint32_t pend = 0;

				for (struct NativeList *l = g_nl_pending; l;
				     l = l->next)
					++pend;
				/*
				 * (not drawn, each counted: no scratch for the
				 * fallback's copy, no memory for the indices,
				 * an index past the mesh; the arrays written
				 * back for GX (by index) and their KB; the
				 * memory held: the lists, the indices' buffer)
				 */
				rt_log("[gx] chars: a frame %.1f external draws (%.0f indices), lists made %.1f, called %.1f, sent %.1f (%s); drawn as before %.1f (%s), nothing %.1f; not drawn: no scratch %.1f, no memory %.1f, bad index %.1f; arrays written back %.1f (%.1f KB); lists %llu KB held, %u released waiting for GX, indices %llu KB\n",
				       (g_nst.draws - nw[0]) / fr,
				       (g_nst.indices - nw[1]) / fr,
				       (g_nst.lists_made - nw[2]) / fr,
				       (g_nst.list_calls - nw[3]) / fr,
				       (g_nst.sent - nw[4]) / fr,
				       g_native_gather ? "gathered" :
							 "by index",
				       (g_nst.fallback - nw[5]) / fr,
				       why[0] ? why : "none",
				       g_nst.nothing / fr,
				       (g_nst.no_scratch - nw[6]) / fr,
				       (g_nst.no_memory - nw[7]) / fr,
				       (g_nst.bad_index - nw[8]) / fr,
				       (g_nst.commits - nw[9]) / fr,
				       (g_nst.commit_kb - nw[10]) / fr,
				       (unsigned long long)(g_nst.list_bytes >>
							    10),
				       pend,
				       (unsigned long long)(g_nst.idx_bytes >>
							    10));
			}
			{
				/*
				 * (stage B, FFXI_GX_CHARS=2) the groups a
				 * frame: their ops and halves, the arrays
				 * re-pointed, the groups' lists made and
				 * called, groups drawn op by op for a point
				 * light, ops drawn by the fallback
				 */
				static uint64_t bw[9];

				if (g_nbst.groups != bw[0])
					rt_log("[gx] chars B: a frame %.1f groups (%.1f ops, %.1f halves), re-pointed %.1f, group lists made %.1f, called %.1f; op by op (a point light) %.1f groups; ops by the fallback %.1f, nothing %.1f\n",
					       (g_nbst.groups - bw[0]) / fr,
					       (g_nbst.ops - bw[1]) / fr,
					       (g_nbst.halves - bw[2]) / fr,
					       (g_nbst.repoints - bw[3]) / fr,
					       (g_nbst.lists_made - bw[4]) / fr,
					       (g_nbst.list_calls - bw[5]) / fr,
					       (g_nbst.per_op - bw[6]) / fr,
					       (g_nbst.fallback_ops - bw[7]) /
						       fr,
					       (g_nbst.nothing - bw[8]) / fr);
				bw[0] = g_nbst.groups, bw[1] = g_nbst.ops,
				bw[2] = g_nbst.halves, bw[3] = g_nbst.repoints;
				bw[4] = g_nbst.lists_made,
				bw[5] = g_nbst.list_calls,
				bw[6] = g_nbst.per_op,
				bw[7] = g_nbst.fallback_ops;
				bw[8] = g_nbst.nothing;
			}
			charslist_log(fr);
			nw[0] = g_nst.draws, nw[1] = g_nst.indices,
			nw[2] = g_nst.lists_made, nw[3] = g_nst.list_calls;
			nw[4] = g_nst.sent, nw[5] = g_nst.fallback,
			g_nst.nothing = 0;
			nw[6] = g_nst.no_scratch, nw[7] = g_nst.no_memory,
			nw[8] = g_nst.bad_index, nw[9] = g_nst.commits;
			nw[10] = g_nst.commit_kb;
			xw = dr;
		}
		{
			/*
			 * the zone's own display lists (FFXI_GX_ZONE=1), a
			 * frame: draws so drawn and their vertices, lists
			 * recorded (KB; of them again for a slot of another
			 * layout's) and called, sent at once (no memory for a
			 * list), the old path (the frame's build budget or the
			 * cache's room spent, the device's refusals by reason,
			 * no list possible), nothing to draw; the lists' KB
			 * held (those released and not yet freed by GX
			 * included); the heap's room (wii/heap_watch.c: the
			 * lists are the heap's, not the device arena's)
			 */
			static uint64_t zw[13];
			static WlD3d8DrawStats zx;
			const uint64_t zn[13] = {
				g_zst.draws,	  g_zst.verts,
				g_zst.lists_made, g_zst.list_kb,
				g_zst.list_calls, g_zst.sent,
				g_zst.fallback,	  g_zst.waiting,
				g_zst.refused,	  g_zst.nothing,
				g_zst.no_memory,  g_zst.again,
				g_zst.no_room
			};
			if (memcmp(zn, zw, sizeof(zn))) {
				char why[256];
				int at = 0;

				why[0] = 0;
				for (unsigned int r = 1;
				     r < WL_D3D8_EXT_WHY_COUNT && at >= 0 &&
				     at < (int)sizeof(why);
				     ++r)
					if (g_zst.why[r])
						at += snprintf(
							why + at,
							sizeof(why) -
								(size_t)at,
							"%s%s %.1f",
							at ? ", " : "",
							wl_d3d8_ext_why_name(r),
							g_zst.why[r] / fr);
				struct XiHeapRoom hr;

				xi_heap_room(&hr);
				rt_log("[gx] zone: a frame %.1f draws from lists (%.0f vertices), lists made %.1f (%.1f KB; again for another layout %.1f), called %.1f, sent %.1f; the old path %.1f (waiting for the budget or room %.1f, refused %.1f: %s, no list possible %.1f), nothing %.1f, no memory %.1f; lists %llu KB held (the freed-later included); the heap: MEM2 %u KB unclaimed (least %u), allocations failed %u; the device: direct %.1f, lists %.1f, sent %.1f\n",
				       (zn[0] - zw[0]) / fr,
				       (zn[1] - zw[1]) / fr,
				       (zn[2] - zw[2]) / fr,
				       (double)(zn[3] - zw[3]) / fr,
				       (zn[11] - zw[11]) / fr,
				       (zn[4] - zw[4]) / fr,
				       (zn[5] - zw[5]) / fr,
				       (zn[6] - zw[6]) / fr,
				       (zn[7] - zw[7]) / fr,
				       (zn[8] - zw[8]) / fr,
				       why[0] ? why : "none",
				       (zn[12] - zw[12]) / fr,
				       (zn[9] - zw[9]) / fr,
				       (zn[10] - zw[10]) / fr,
				       (unsigned long long)(g_zst.list_bytes >>
							    10),
				       (unsigned int)(hr.unclaimed2 >> 10),
				       (unsigned int)(hr.low2 >> 10),
				       (unsigned int)hr.failed,
				       (dr.ext_direct - zx.ext_direct) / fr,
				       (dr.ext_direct_lists -
					zx.ext_direct_lists) /
					       fr,
				       (dr.ext_direct_sent -
					zx.ext_direct_sent) /
					       fr);
			}
			memcpy(zw, zn, sizeof(zw));
			memset(g_zst.why, 0, sizeof(g_zst.why));
			zx = dr;
		}
		{
			static WlD3d8MemoryStats mw;
			static WlD3d8DrawStats dw;
			static bool dw_had;

			if (!dw_had) {
				dw = g_dr0;
				dw_had = true;
			}
			static uint32_t uw;
			WlD3d8MemoryStats ms;

			wl_d3d8_memory_stats(g_dev, &ms);
			WlD3d8WaitStats wt;
			static WlD3d8WaitStats ww;

			wl_d3d8_wait_stats(g_dev, &wt);
			rt_log("[gx] room: asks failed %u, not drawn for want of room %u, textures made %u, given back %u (%u the frame had drawn, %u for the reserve), arrays' region kept %u (given back by the bound %u) since the last line; largest free %u KB, %u of %u KB given out; made %u KB in %.1f ms a frame (%.2f ms a make), entries reused %u; GX waited for room %u times (%.1f ms), asks that waited for GX %u\n",
			       (unsigned int)(ms.failed - mw.failed),
			       (unsigned int)(ds.unsupported_memory - uw),
			       (unsigned int)(dr.textures_made -
					      dw.textures_made),
			       (unsigned int)(ms.evicted - mw.evicted),
			       (unsigned int)(ms.evicted_live -
					      mw.evicted_live),
			       (unsigned int)(dr.textures_reserved -
					      dw.textures_reserved),
			       (unsigned int)(dr.vbc_region_kept -
					      dw.vbc_region_kept),
			       (unsigned int)(dr.vbc_keep_ended -
					      dw.vbc_keep_ended),
			       (unsigned int)(ms.largest_free >> 10),
			       (unsigned int)(ms.used >> 10),
			       (unsigned int)(ms.arena_bytes >> 10),
			       (unsigned int)(dr.textures_made_kb -
					      dw.textures_made_kb),
			       (dr.make_us - dw.make_us) / 1000.0 / fr,
			       dr.textures_made != dw.textures_made ?
				       (dr.make_us - dw.make_us) / 1000.0 /
					       (dr.textures_made -
						dw.textures_made) :
				       0.0,
			       (unsigned int)(dr.textures_slot_reused -
					      dw.textures_slot_reused),
			       (unsigned int)(wt.count[WL_D3D8_WAIT_ROOM] -
					      ww.count[WL_D3D8_WAIT_ROOM]),
			       (double)(wt.us[WL_D3D8_WAIT_ROOM] -
					ww.us[WL_D3D8_WAIT_ROOM]) /
				       1000.0,
			       (unsigned int)(ms.retire_waits -
					      mw.retire_waits));
			rt_log("[gx] held: %u textures, %u KB (the only copies; offers %u, taken %u, destroyed %u, uploaded again %u), partial uploads to them skipped %u; compacted: %u pieces, %u KB in %.1f ms, %u full passes since the last line; memory alert %s (arena %s, MEM2 %s)\n",
			       (unsigned int)ms.held,
			       (unsigned int)(ms.held_bytes >> 10),
			       (unsigned int)g_hold_offers,
			       (unsigned int)g_hold_taken,
			       (unsigned int)g_held_gone,
			       (unsigned int)g_held_again,
			       (unsigned int)g_held_rects,
			       (unsigned int)(dr.compact_moves -
					      dw.compact_moves),
			       (unsigned int)(dr.compact_kb - dw.compact_kb),
			       (dr.compact_us - dw.compact_us) / 1000.0,
			       (unsigned int)(dr.compact_full -
					      dw.compact_full),
			       gfx_gx_mem_alert() ? "up" : "down",
			       wl_d3d8_memory_alert(g_dev) ? "up" : "down",
			       g_heap_alert ? "up" : "down");
			mw = ms;
			dw = dr;
			uw = ds.unsupported_memory;
			ww = wt;
		}
		{
			/*
			 * the draws drawn without a texture they had set (the
			 * device had no copy: not made for want of room, or
			 * refused), a frame and since the start; the character
			 * draws (a mesh's, GfxDraw.chars) and those of them
			 * sent whole (charsresend); the overflow (texevict):
			 * its KB now, at most and its bound, the textures made
			 * into it and given back from it, the asks it refused
			 */
			static WlD3d8DrawStats cw;
			static uint64_t cc[2];
			static bool cw_had;

			if (!cw_had) {
				cw = g_dr0;
				cw_had = true;
			}
			WlD3d8MemoryStats ms;

			wl_d3d8_memory_stats(g_dev, &ms);
			rt_log("[gx] crowd: drawn without their texture for want of room %.1f a frame (%u since the start); character draws %.1f, sent whole %.1f (charsresend %d), the device's state forgotten %.1f; texevict %d: overflow %u KB (peak %u, bound %u), made into it %.1f, given back %.1f, refused %u (the bound) and %u (MEM2 under the floor of %u KB; %u KB unclaimed now), %u KB kept for good, since the start\n",
			       (dr.tex_missing - cw.tex_missing) / fr,
			       (unsigned int)dr.tex_missing,
			       (g_crowd.chars - cc[0]) / fr,
			       (g_crowd.resends - cc[1]) / fr,
			       chars_resend_on(),
			       (dr.state_forgets - cw.state_forgets) / fr,
			       g_texevict,
			       (unsigned int)(ms.overflow_bytes >> 10),
			       (unsigned int)(ms.overflow_peak >> 10),
			       (unsigned int)(ms.overflow_cap >> 10),
			       (dr.tex_overflow_made - cw.tex_overflow_made) /
				       fr,
			       (dr.tex_overflow_freed - cw.tex_overflow_freed) /
				       fr,
			       (unsigned int)ms.overflow_refused,
			       (unsigned int)ms.overflow_refused_room,
			       (unsigned int)(ms.overflow_floor >> 10),
			       (unsigned int)(heap_room_now() >> 10),
			       (unsigned int)(ms.overflow_lost >> 10));
			cw = dr;
			cc[0] = g_crowd.chars;
			cc[1] = g_crowd.resends;
			/*
			 * texverify's counts since the start, once it has
			 * hashed any
			 */
			uint32_t tvh = 0, tvd = 0, tvt = 0, tvc = 0;

			wl_d3d8_texverify_counts(&tvh, &tvd, &tvt, &tvc);
			if (tvh || tvt)
				rt_log("[gx] texverify: %u textures hashed at a use the watch let through (once a frame each), %u differed from their copy, %u copies re-keyed to a twin header, %u GX copies changed since their make, since the start\n",
				       (unsigned int)tvh, (unsigned int)tvd,
				       (unsigned int)tvt, (unsigned int)tvc);
			if (wl_tev_regsync_count())
				rt_log("[gx] tevregsync %d: %llu syncs before TEV register loads since the start\n",
				       wl_tev_regsync(),
				       (unsigned long long)
					       wl_tev_regsync_count());
		}
		/*
		 * the textures held now, by their GX copy (count/KB), the
		 * DXT3/5 of one alpha value and their planes' KB, duplicates,
		 * the A8R8G8B8 classes (FFXI_GX_TEXCENSUS=1), and the arena by
		 * owner: what the textures can have of it
		 */
		{
			WlD3d8TexCensus c;
			WlGxTargetStats ts;

			wl_d3d8_texture_census(g_dev, &c);
			wl_gx_target_stats(&ts, false);
			rt_log("[gx] textures: %u live (%u KB): RGBA8 %u/%u, RGB565 %u/%u, RGB5A3 %u/%u, I8 %u/%u, IA8 %u/%u, I4 %u/%u, CMPR %u/%u, CMPR+I4 %u/%u (+%u KB of I4), C8 %u/%u, other %u/%u; DXT3/5 of one alpha %u (their I4 %u KB; no plane %u, the shared tile %u); duplicates %u (%u KB); RGBA8 measured %u: colours <=16 %u, <=256 %u, more %u, alpha FF %u, RGB5A3's %u, other %u, grey %u (alpha FF %u); arena KB: textures %u, TLUTs %u, targets %u, park %u, arrays %u, lent %u, scratch %u (retired %u); park depth copies %u, colour %u since the start\n",
			       (unsigned int)c.live, (unsigned int)c.live_kb,
			       (unsigned int)c.count[WL_D3D8_TC_RGBA8],
			       (unsigned int)c.kb[WL_D3D8_TC_RGBA8],
			       (unsigned int)c.count[WL_D3D8_TC_RGB565],
			       (unsigned int)c.kb[WL_D3D8_TC_RGB565],
			       (unsigned int)c.count[WL_D3D8_TC_RGB5A3],
			       (unsigned int)c.kb[WL_D3D8_TC_RGB5A3],
			       (unsigned int)c.count[WL_D3D8_TC_I8],
			       (unsigned int)c.kb[WL_D3D8_TC_I8],
			       (unsigned int)c.count[WL_D3D8_TC_IA8],
			       (unsigned int)c.kb[WL_D3D8_TC_IA8],
			       (unsigned int)c.count[WL_D3D8_TC_I4],
			       (unsigned int)c.kb[WL_D3D8_TC_I4],
			       (unsigned int)c.count[WL_D3D8_TC_CMPR],
			       (unsigned int)c.kb[WL_D3D8_TC_CMPR],
			       (unsigned int)c.count[WL_D3D8_TC_CMPR_I4],
			       (unsigned int)c.kb[WL_D3D8_TC_CMPR_I4],
			       (unsigned int)c.i4_kb,
			       (unsigned int)c.count[WL_D3D8_TC_C8],
			       (unsigned int)c.kb[WL_D3D8_TC_C8],
			       (unsigned int)(c.count[WL_D3D8_TC_IA4] +
					      c.count[WL_D3D8_TC_OTHER]),
			       (unsigned int)(c.kb[WL_D3D8_TC_IA4] +
					      c.kb[WL_D3D8_TC_OTHER]),
			       (unsigned int)c.alpha_const,
			       (unsigned int)c.alpha_const_i4_kb,
			       (unsigned int)c.alpha_none,
			       (unsigned int)c.alpha_tile, (unsigned int)c.dup,
			       (unsigned int)c.dup_kb,
			       (unsigned int)c.rgba8_measured,
			       (unsigned int)c.rgba8_colours[0],
			       (unsigned int)c.rgba8_colours[1],
			       (unsigned int)c.rgba8_colours[2],
			       (unsigned int)c.rgba8_alpha[0],
			       (unsigned int)c.rgba8_alpha[1],
			       (unsigned int)c.rgba8_alpha[2],
			       (unsigned int)c.rgba8_grey,
			       (unsigned int)c.rgba8_grey_ff,
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_TEXTURE],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_TLUT],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_TARGET],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_PARK],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_ARRAYS],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_LENT],
			       (unsigned int)c.owner_kb[WL_D3D8_OWNER_SCRATCH],
			       (unsigned int)c.retired_kb,
			       (unsigned int)ts.depths, (unsigned int)ts.parks);
		}
		/*
		 * each render target's slot with something done in this window,
		 * or new: its address here, size and format, where the game
		 * made it, the KB of the arena its picture took and at which of
		 * the device's frames, and in the window its draws, clears,
		 * samplings, resolves (and their KB), reloads and draws that
		 * wrote depth while the back buffer was parked. Then every
		 * target's resolves, reloads and the back buffer's parks in the
		 * window, and the menus' target drawn straight into the back
		 * buffer (d3d8.c's FFXI_UI_DIRECT and FFXI_UI_DEPTH)
		 */
		{
			static WlD3d8TargetCensus was[WL_D3D8_TARGET_SLOTS];
			static WlGxTargetStats tw;
			static struct D3d8UiCounts uw;
			WlD3d8TargetCensus now[WL_D3D8_TARGET_SLOTS], none;
			WlGxTargetStats ts;
			struct D3d8UiCounts uc;
			unsigned int n = wl_d3d8_target_census(
					     g_dev, now, WL_D3D8_TARGET_SLOTS),
				     live = 0, idle = 0, kb = 0;
			memset(&none, 0, sizeof(none));
			wl_gx_target_stats(&ts, false);
			for (unsigned int i = 0; i < n; ++i) {
				const WlD3d8TargetCensus *c = &now[i];

				if (!c->data_va)
					continue;
				live++;
				kb += c->kb;
				/*
				 * (the same slot as last time: its address,
				 * format and take; a slot made again in the
				 * window has its counts from 0, below the last
				 * line's)
				 */
				const WlD3d8TargetCensus *w = &was[i];
				const WlD3d8TargetCensus *p = &none;

				if (w->data_va == c->data_va &&
				    w->format == c->format &&
				    w->taken_frame == c->taken_frame &&
				    c->draws >= w->draws &&
				    c->clears >= w->clears &&
				    c->resolves >= w->resolves)
					p = w;
				uint32_t dd = c->draws - p->draws,
					 dc = c->clears - p->clears,
					 ds2 = c->samples - p->samples;
				uint32_t dr = c->resolves - p->resolves,
					 dl = c->reloads - p->reloads,
					 dz = c->zwrites - p->zwrites;
				uint64_t rb =
					c->resolve_bytes - p->resolve_bytes;
				if (p != &none && !dd && !dc && !ds2 && !dr &&
				    !dl && !dz) {
					idle++;
					continue;
				}
				const GfxTex *t = map_get(c->data_va);

				rt_log("[gx] target %08x %ux%u format %u%s%s, made at %08x (from %08x): %u KB%s, taken at frame %u; in this window draws %u, clears %u, samples %u, resolves %u (%u KB), reloads %u, depth-writing draws while parked %u, beside the owner %u%s\n",
				       (unsigned int)c->data_va,
				       (unsigned int)c->width,
				       (unsigned int)c->height,
				       t ? (unsigned int)t->fmt : 0u,
				       p == &none ? " (new)" : "",
				       c->owner ? " (has the EFB)" : "",
				       t ? (unsigned int)t->site_ra : 0u,
				       t ? (unsigned int)t->site_up : 0u,
				       (unsigned int)c->kb,
				       c->taken ?
					       "" :
					       " (none taken: drawn, not copied)",
				       (unsigned int)c->taken_frame,
				       (unsigned int)dd, (unsigned int)dc,
				       (unsigned int)ds2, (unsigned int)dr,
				       (unsigned int)(rb >> 10),
				       (unsigned int)dl, (unsigned int)dz,
				       (unsigned int)(c->sides - p->sides),
				       c->no_side ?
					       " (kept from the side: drawn there with depth)" :
					       "");
			}
			memcpy(was, now, n * sizeof(now[0]));
			rt_log("[gx] targets: %u (%u KB), %u idle in this window; resolves %u (%u KB), reloads %u, parks %u (%u KB) with depth %u (%u KB), restores %u; side targets %s: placed %u, returned to %u, resolved %u, refused for the back buffer %u, wiped %u since the last line\n",
			       live, kb, idle,
			       (unsigned int)(ts.resolves - tw.resolves),
			       (unsigned int)((ts.resolve_bytes -
					       tw.resolve_bytes) >>
					      10),
			       (unsigned int)(ts.reloads - tw.reloads),
			       (unsigned int)(ts.parks - tw.parks),
			       (unsigned int)((ts.park_bytes - tw.park_bytes) >>
					      10),
			       (unsigned int)(ts.depths - tw.depths),
			       (unsigned int)((ts.depth_bytes -
					       tw.depth_bytes) >>
					      10),
			       (unsigned int)(ts.restores - tw.restores),
			       wl_gx_target_side_on() ? "on" :
							"off (FFXI_GX_SIDEOLD)",
			       (unsigned int)(ts.sides - tw.sides),
			       (unsigned int)(ts.side_returns -
					      tw.side_returns),
			       (unsigned int)(ts.side_resolves -
					      tw.side_resolves),
			       (unsigned int)(ts.side_refused -
					      tw.side_refused),
			       (unsigned int)(ts.side_wipes - tw.side_wipes));
			d3d8_ui_counts(&uc);
			if (uc.direct || uc.depth_off || uc.frames) {
				uint32_t g[D3D8_UI_GUARDS];

				for (int k = 0; k < D3D8_UI_GUARDS; ++k)
					g[k] = uc.guards[k] - uw.guards[k];
				rt_log("[gx] ui direct %d, depth off %d: frames %u, the menus into the back buffer %u, through their target for a guard %u; first quads skipped %u, drawn %u; composites skipped %u; guards: clear %u, destalpha %u, read %u, sample %u, alpha 0 %u, quad %u, composite %u, depth %u since the last line\n",
				       uc.direct, uc.depth_off,
				       (unsigned int)(uc.frames - uw.frames),
				       (unsigned int)(uc.direct_frames -
						      uw.direct_frames),
				       (unsigned int)(uc.guarded_frames -
						      uw.guarded_frames),
				       (unsigned int)(uc.quads_skipped -
						      uw.quads_skipped),
				       (unsigned int)(uc.quads_drawn -
						      uw.quads_drawn),
				       (unsigned int)(uc.composites_skipped -
						      uw.composites_skipped),
				       (unsigned int)g[D3D8_UI_GUARD_CLEAR],
				       (unsigned int)g[D3D8_UI_GUARD_DESTALPHA],
				       (unsigned int)g[D3D8_UI_GUARD_READ],
				       (unsigned int)g[D3D8_UI_GUARD_SAMPLE],
				       (unsigned int)g[D3D8_UI_GUARD_ALPHA0],
				       (unsigned int)g[D3D8_UI_GUARD_QUAD],
				       (unsigned int)g[D3D8_UI_GUARD_COMPOSITE],
				       (unsigned int)g[D3D8_UI_GUARD_DEPTH]);
			}
			tw = ts;
			uw = uc;
		}
		memset(&g_st, 0, sizeof(g_st));
		g_st.since = now;
	}
}

/* --- what the Wii does not have: the scene renderer, its effects */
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

int gfx_chars_env(void)
{
	return 0;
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
