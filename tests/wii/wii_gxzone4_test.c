/*
 * The zone draw as a list call: tools/build_wii.py gxzone4-test,
 * on the host and (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * gxzone3-test's synthetic zone (a triangle list and nine strips of FVF 0x152
 * in guest memory) and its 19 scenes (the unlit and blended, the sun, the sun
 * past 1 at half, table fog, two textures in turn, an alpha reference changed
 * for one instance, a texture written in the frame, a point light, mirrored
 * worlds, one entry's instances in turn, GX written between two draws, the eye
 * mode switched, a swizzled and a linear texture in turn, the light clamp,
 * depth planes that round apart, no program kept) drawn through gxzone's lists
 * four ways from the same start, gfx_gx.c's zone_draw stood in for (the state
 * set on xiwl's Direct3D 8 device before a draw that is not a hit, as
 * gfx_gx.c's set_stages, set_raster and set_lighting set it, and not before a
 * hit):
 *  - A, begin's: the state, the world, then zone_device_draw;
 *  - B, zone4's: the draw's key (this test's own: every value of the scene's
 *    state the state set reads but the lights', the entry, the epoch) looked
 *    up; a hit run from its record (the state not set at all); a miss the old
 *    path with a capture kept under the key; the lights' set a key of its own;
 *  - C, the dry check of every hit (FFXI_GX_ZONE4_DRY=1: the run, then begin's
 *    draw of the same with its log kept: the FIFO bytes it sends after the run
 *    none, its sends the run's to the bit, its setters the record's);
 *  - D, the dry check of one hit in three, the hits between run as B's. For
 *    each scene: the pictures A and B (and C, D) drawn by wl/gxsoft, byte for
 *    byte; the state GX holds at every primitive (wl_host_gx_direct's, hashed
 *    field by field) A's and B's in order the same; the runs where they should
 *    be; the dry check having compared every hit and found none different; the
 *    FIFO's state bytes B against A (what the hits leave out). Invalidation
 *    scenes: a texture written in the frame and its copy made again (the
 *    record's pointers: the draw refused for its texture, a new record), a
 *    program pushed out of the statecache (the record's own copy: no effect),
 *    the gxzone entry dropped (gxz_drop_hook: its records end), a switch
 *    flipped mid-frame (the epoch: every record), a record evicted for room
 *    (the cap), the build budget (a frame's captures capped, the rest the old
 *    path). Mutations (wl_d3d8_z4_mutation, a bit each, and the test's key's
 *    omissions), each found by the picture or the state and by the dry check: a
 *    run's textures not touched, its position matrix moved, its normal matrix
 *    not made, the fog's planes not its own, the light set not asked, a
 *    record's binds or raster left out of its replay; a key without the alpha
 *    reference, the cull mode. `bench <a|b|n> <scene> <draws>`: that many zone
 *    draws of one entry in one look, the world changed at each (count-only),
 *    for wii/xiwl/tools/qemu_icount.py's cost a draw under qemu-ppc. The last
 *    line: "gxzone4-test: <n> checks passed" or the failures' count.
 */
#include <math.h>

#include "wii_frame_log.h"
#include "wii_wide.h" /* (FFXI_WII_WIDESCREEN=1: the 16:9 run, g_bw) */
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "d3d8.h"
#include "gfx.h"
#include "guest.h"
#include "gxzone.h"
#include "gxzone_core.h"
#include "runtime.h"

#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"
#include "xbox/d3d8/device/d3d8_internal.h"

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

enum {
	/* (S_TEXFMT's linear texture, 16 x 4) */
	/*
	 * (FFXI_WII_WIDESCREEN=1: a 16:9 back buffer of 342 x 192 drawn
	 * anamorphic into the EFB's 256 columns)
	 */
	/* instances a frame */
	/* the primitives' states kept a run */
	MEM = 2u << 20,
	COLS = 14,
	ROWS = 10,
	TRIS = (COLS - 1) * (ROWS - 1) * 2,
	LIST_VERTS = TRIS * 3,
	STRIP_VERTS = 2 * COLS,
	STRIPS = ROWS - 1,
	VB_A = 0x7000,
	VB_B = 0x7100,
	MEM_A = 0x10000,
	MEM_B = 0x30000,
	TEX = 0x40000,
	TEX2 = 0x41000,
	TEX3 = 0x42000,
	W = 256,
	WW = 342,
	H = 192,
	INST = 5,
	FRAMES = 3,
	PRIMS = 4096
};
/* the back buffer's width: W, or WW in the 16:9 run */
static uint32_t g_bw = W;

static int g_checks, g_fails;
static void check(int ok, const char *what)
{
	++g_checks;
	if (!ok) {
		++g_fails;
		printf("FAIL: %s\n", what);
	}
}

static uint32_t fword(float f)
{
	uint32_t u;

	memcpy(&u, &f, 4);
	return u;
}

/* the synthetic zone (gxzone-test's model) */
static int g_dim;
static int g_frame_no; /* (the frame drawn: S_HALFMIX's sun) */
/* (S_MIX's sequence: another seed, another sequence) */
static uint32_t g_mix_seed;
static void put_vertex(uint32_t va, float x, float y, float z, float nx,
		       float ny, float nz, uint32_t d3dcolor, float u, float v)
{
	const float f[6] = { x, y, z, nx, ny, nz };

	for (int k = 0; k < 6; ++k)
		wr32(va + 4 * k, fword(f[k]));
	wr32(va + 24, d3dcolor);
	wr32(va + 28, fword(u));
	wr32(va + 32, fword(v));
}

static void grid_vertex(uint32_t c, uint32_t r, uint32_t va, int strip)
{
	const float x = -2.0f + 4.0f * (float)c / (COLS - 1),
		    y = -1.5f + 3.0f * (float)r / (ROWS - 1);
	const float z = 0.4f * sinf(1.3f * x) * cosf(1.1f * y);
	const float zx = 0.52f * cosf(1.3f * x) * cosf(1.1f * y),
		    zy = -0.44f * sinf(1.3f * x) * sinf(1.1f * y);
	const float l = sqrtf(zx * zx + zy * zy + 1.0f);
	const uint32_t k = g_dim == 3 && !strip			? 1u :
			   g_dim == 1 || (g_dim == 2 && !strip) ? 2u :
								  5u;
	const uint32_t a = 0x40u + (c * 13u + r * 7u) % 0xC0u;
	const uint32_t rr = (0x30u + c * 13u) * k / 5u,
		       gg = (0x40u + r * 16u) * k / 5u,
		       bb = (0xE0u - c * 9u) * k / 5u;
	put_vertex(va, x, y, z, zx / l, zy / l, -1.0f / l,
		   a << 24 | rr << 16 | gg << 8 | bb,
		   1.6f * (float)c / (COLS - 1) - 0.3f,
		   1.4f * (float)r / (ROWS - 1) - 0.2f);
}

static void write_texture(uint32_t va, uint32_t salt)
{
	for (uint32_t t = 0; t < 16; ++t)
		wr32(va + 4 * t, 0xFF000000u |
					 ((t + salt) * 0x0F3355u & 0xFFFFFFu) |
					 0x808080u);
}

static void write_zone(void)
{
	uint32_t k = 0;

	for (uint32_t r = 0; r + 1 < ROWS; ++r)
		for (uint32_t c = 0; c + 1 < COLS; ++c) {
			const uint32_t tri[6][2] = {
				{ c, r },     { c + 1, r },	{ c, r + 1 },
				{ c + 1, r }, { c + 1, r + 1 }, { c, r + 1 }
			};
			for (int j = 0; j < 6; ++j, ++k)
				grid_vertex(tri[j][0], tri[j][1],
					    MEM_A + GXZ_STRIDE * k, 0);
		}
	for (uint32_t r = 0; r < STRIPS; ++r)
		for (uint32_t c = 0; c < COLS; ++c) {
			uint32_t i = r * STRIP_VERTS + 2 * c;

			grid_vertex(c, r + 1, MEM_B + GXZ_STRIDE * i, 1);
			grid_vertex(c, r, MEM_B + GXZ_STRIDE * (i + 1), 1);
		}
	write_texture(TEX, 0);
	write_texture(TEX2, 7);
	for (uint32_t t = 0; t < 64; ++t)
		wr32(TEX3 + 4 * t,
		     0xFF000000u | ((t * 0x1F2D3Bu) & 0xFFFFFFu) | 0x404040u);
}

/*
 * another layer's GX write (no device call): the blend off where the device
 * left it on
 */
static int g_touch_armed, g_touched;
static void gx_touch(void)
{
	wl_gx_direct_blend(WL_GX_BM_NONE, WL_GX_BL_ONE, WL_GX_BL_ZERO);
	g_touched++;
}

/* the glue's stand-ins (gxzone-test's) */
static char g_log[16384];
void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	size_t at = strlen(g_log);

	if (at < sizeof(g_log) - 1)
		vsnprintf(g_log + at, sizeof(g_log) - at, fmt, ap);
	va_end(ap);
}
uint64_t rt_monotonic_ns(void)
{
	return 0;
}

struct NativeList {
	WlGxDirectList gl;
	void *mem;
	uint32_t bytes, gx_frame;
	struct NativeList *next;
	struct NativeList *alt;
	uint8_t zone;
};
/*
 * (C1) a list given up waits for GX to retire the frame that last called it,
 * and at the latest the frame current when it is given up (gfx_zpkt.h's
 * zp_list_retire_frame, gfx_gx.c's native_release's own): the test's GX frames
 * end at wl_d3d8_present
 */
static struct NativeList *g_pending;
static uint32_t g_released, g_freed;
/*
 * (a runtime that CALLs the list without stamping it: the stamp 0 at the
 * release)
 */
static int g_clear_stamp;
static void native_release(void *list)
{
	const uint32_t now = wl_gx_frame_index();

	for (struct NativeList *l = (struct NativeList *)list; l;) {
		struct NativeList *alt = l->alt;

		l->alt = NULL;
		if (g_clear_stamp)
			l->gx_frame = 0;
		l->gx_frame = zp_list_retire_frame(l->gx_frame, now);
		l->next = g_pending;
		g_pending = l;
		++g_released;
		l = alt;
	}
}
static void native_frame_test(int all)
{
	for (struct NativeList **pp = &g_pending; *pp;) {
		struct NativeList *l = *pp;

		if (all || wl_gx_frame_retired(l->gx_frame))
			*pp = l->next, free(l->mem), free(l), ++g_freed;
		else
			pp = &l->next;
	}
}
/* (a stand-in for the draw's device: the lists of one scene's run) */
/*
 * the frame whose draws are followed by every gxzone entry dropped (their lists
 * called this frame)
 */
static int g_late_drop = -1;
/*
 * the records get slots in a handle table (what gfx_gx.c's z4h_after does) and
 * are checked each frame
 */
static int g_zp_test;
/*
 * the arena's room as a test sets it (host/gxroom.h: under
 * FFXI_GX_MEM_FLOOR_KB, 1024, no new list or record)
 */
#include "gxroom.h"
static uint32_t g_room_kb = 0xFFFFFFFFu;
static uint32_t room_probe(void)
{
	return g_room_kb;
}
uint32_t (*gxroom_probe)(void) = room_probe;

#include "gfx_gx_zone.h"
#include "gfx_gx_zone4.h"

/* zone4_arm_x with no churn slot, as the old path's arm */
static int test_arm(struct Zone4 *z, WlD3d8Device *dev, uint64_t key,
		    const void *owner, uint64_t lskey)
{
	return zone4_arm_x(z, dev, key, owner, lskey, 0);
}
#include "gfx_gx_zpkt.h"
#include "gx_native.h" /* (zonegx: the native way G) */
#include "zgx_mem.h"
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static inline unsigned long long ull(uint64_t x)
{
	return x;
}

/* two of the packet runtime's exit counts together */
static inline uint64_t exits_of(const uint64_t *e, int a, int b)
{
	return e[a] + e[b];
}

static const struct D3d8NativeBackend g_be = { native_release, NULL, NULL, NULL,
					       NULL };
const struct D3d8NativeBackend *d3d8_native_backend_get(void)
{
	return &g_be;
}
static void (*g_watch)(uint32_t, int);
int d3d8_add_buffer_watch(void (*fn)(uint32_t iface, int released))
{
	return g_watch = fn, 1;
}
static const struct GfxNative *(*g_zone)(uint32_t vb, uint32_t mem,
					 uint32_t size, uint32_t first,
					 uint32_t prim, uint32_t count);
static int g_zone_any;
void d3d8_zone_hook(const struct GfxNative *(*fn)(uint32_t vb, uint32_t mem,
						  uint32_t size, uint32_t first,
						  uint32_t prim,
						  uint32_t count),
		    int any)
{
	g_zone = fn;
	g_zone_any = any;
}
static const struct GfxNative *(*g_native_full)(const void *owner);
static const struct GfxNative *(*g_native_lean)(const void *owner);
void d3d8_zone_native_hook(const struct GfxNative *(*fn)(const void *owner))
{
	g_native_full = fn;
}
void d3d8_zone_native_lean_hook(const struct GfxNative *(*fn)(const void *))
{
	g_native_lean = fn;
}
/*
 * at each lookup of the scene drawn with the check on: the entry's packet
 * filled by the lean way after another entry's (the last lookup's) against the
 * lookup's own full one, every byte
 */
static int g_lean_check;
static const void *g_lean_prev;
static uint64_t g_lean_compared, g_lean_different;

/* the device */
static uint8_t g_frame[WW * H * 4];
/* the guest's writes (a texture's bytes): the watch's stamp */
static uint32_t g_wgen = 1;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes)
{
	(void)ctx;
	return va < MEM && bytes <= MEM - va ? rt_guest_base + va : NULL;
}
static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes)
{
	return (void)ctx, (void)va, (void)bytes, g_wgen;
}
static bool arena_written(void *ctx, uint32_t va, uint32_t bytes,
			  uint32_t stamp)
{
	(void)ctx;
	(void)va;
	(void)bytes;
	if (g_touch_armed) {
		/*
		 * (S_LOOKTOUCH: GX written from within a texture's lookup, the
		 * watch asked)
		 */
		g_touch_armed = 0;
		gx_touch();
	}
	return stamp != g_wgen;
}

static const float g_ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
				   0, 0, 1, 0, 0, 0, 0, 1 };
static float g_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};
/*
 * (the 16:9 run projects for its back buffer's shape as the game does, hor+:
 * the same height, more at the sides)
 */

static WlD3d8Device *dev_open(int soft)
{
	static WlGxSoftConfig sc;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, g_bw, H, 0.0f, 1.0f };

	memset(&sc, 0, sizeof(sc));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_host_tev_reset();
	if (soft)
		wl_gxsoft_attach(&sc);
	memset(&dc, 0, sizeof(dc));
	dc.width = g_bw;
	dc.height = H;
	dc.anamorphic_w = g_bw > W ? W : 0; /* (16:9: anamorphic) */
	dc.mem.ptr = arena_ptr;
	dc.mem.watch = arena_watch;
	dc.mem.written = arena_written;
	(void)wl_d3d8_create(&dc, &dev);
	wl_d3d8_set_vbcache(dev, 2048u);
	wl_d3d8_set_viewport(dev, &vp);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	return dev;
}

static void dev_close(WlD3d8Device *dev, int soft)
{
	wl_d3d8_destroy(dev);
	if (soft)
		wl_gxsoft_detach();
	wl_gx_shutdown();
}

/* the scenes */
enum Scene {
	S_UNLIT,
	S_SUN,
	S_HALF,
	S_HALFMIX,
	S_FOG,
	S_TEX2,
	S_TEX2SUN,
	S_AREF,
	S_TEXWRITE,
	S_LAMP,
	S_MIRRORED,
	S_SAME,
	S_GXTOUCH,
	S_LOOKTOUCH,
	S_OTHERDRAW,
	S_EYEFLIP,
	S_TEXFMT,
	S_HALFCLAMP,
	S_FOGROUND,
	S_TEX2NOKEEP,
	S_FOGCHURN,
	S_MIX,
	S_LAMPS,
	S_BRIGHT,
	S_NONE,
	S_TURN,
	S_COUNT
};
static const char *const SCENES[S_COUNT] = {
	"unlit, blended",
	"the sun",
	"the sun past 1 (half)",
	"the sun past 1 from the second frame, the strips' colours bright (the half's range)",
	"table fog",
	"two textures in turn",
	"two textures in turn, the sun",
	"an alpha reference changed for one instance",
	"a texture written in the frame",
	"a point light",
	"mirrored",
	"one entry's instances in turn",
	"GX written between two draws (another layer)",
	"GX written during a run's texture lookup",
	"another draw between two zone draws (the same state)",
	"the eye mode switched mid-frame",
	"a swizzled and a linear texture in turn",
	"the sun past 1, the strips bright, the light clamp",
	"table fog, worlds whose depth planes round apart",
	"two textures in turn, the sun, no program kept (the statecache step off)",
	"table fog and a texture factor read, their values and the fog's colour changed every frame and instance",
	"a random sequence: entries in random turn, lit and unlit, two z bias classes, fog, the texture factor, other writes between",
	"lamps by the instance (a range taking some instances, one box holding the light), the camera still",
	"the sun past 1 over bright colours (brightvtx: the half by the vertices, by the instance)",
	"stage 0 reading the texture with none bound in every other draw",
	"the camera turning (the lights in the camera's space another every frame)"
};

static int lit_of(enum Scene s)
{
	return s == S_SUN || s == S_HALF || s == S_HALFMIX || s == S_TEX2SUN ||
	       s == S_LAMP || s == S_MIRRORED || s == S_EYEFLIP ||
	       s == S_HALFCLAMP || s == S_TEX2NOKEEP || s == S_LAMPS ||
	       s == S_BRIGHT || s == S_NONE || s == S_TURN;
}

/*
 * S_MIX, the runtime's skip logic over a random sequence: each instance's ten
 * zone draws are entries picked at random among five (an entry drawn twice in a
 * row is the record GX holds: CONT), each entry's state its instance's class's
 * (one of three: lit or not, the second texture, the alpha test, blended with
 * the z bias the zone's body gives the blend, table fog, stage 1 reading the
 * texture factor, the cull), the sun the instance's (two light sets in turn);
 * the fog's values, its colour and the texture factor each draw's own; at
 * random between two draws another layer's GX write (the epoch) or another draw
 * (the device's guard), and the pass moved at an instance's start (d3d8.c's
 * front: the projection, the viewport or a switch set again)
 */
struct Mix {
	int entry, lit, tex2, atest, blend, fog, tfp, cull;
	float sun;
	uint32_t zbias;
};
static uint32_t mix_hash(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t h = a * 0x9E3779B1u ^ b * 0x85EBCA77u ^ c * 0xC2B2AE3Du ^
		     g_mix_seed;
	h ^= h >> 15;
	h *= 0x2C1B3C6Du;
	h ^= h >> 12;
	h *= 0x297A2D39u;
	h ^= h >> 15;
	return h;
}
static struct Mix mix_of(int frame, int inst, int draw)
{
	struct Mix m;

	m.entry = (int)(mix_hash(0x51u + (uint32_t)frame, (uint32_t)inst,
				 (uint32_t)draw) %
			5u);
	const uint32_t st =
		mix_hash(0xA7u, (uint32_t)m.entry, (uint32_t)(inst % 3));
	m.lit = (int)(st & 1u);
	m.tex2 = (int)(st >> 1 & 1u);
	m.atest = (int)(st >> 2 & 1u);
	m.blend = (int)(st >> 3 & 1u);
	m.fog = (int)(st >> 4 & 1u);
	m.tfp = (int)(st >> 5 & 1u);
	m.cull = (int)(st >> 6 & 1u);
	m.sun = inst & 1 ? 0.8f : 0.6f;
	m.zbias = m.blend ? 2u : 0u;
	return m;
}

/*
 * the values a record does not keep: the fog's start, end and colour and the
 * texture factor. The scene S_FOGCHURN changes them every frame, instance and
 * draw; the others' are the same throughout
 */
static void per_of(enum Scene s, int inst, int draw, WlD3d8Z4Per *per)
{
	memset(per, 0, sizeof(*per));
	per->fog_start = 3.0f;
	per->fog_end = 9.5f;
	per->fog_color = 0xFF406080u;
	per->tfactor = 0xFFFFFFFFu;
	if (s == S_FOGCHURN || s == S_MIX) {
		const int k = g_frame_no * 7 + inst * 3 +
			      (s == S_MIX ? draw * 5 + (int)(g_mix_seed % 7u) :
					    (draw & 3));
		per->fog_start = 2.0f + 0.37f * (float)(k % 11);
		per->fog_end = 9.0f + 0.5f * (float)(k % 13);
		per->fog_color = 0xFF000000u |
				 (uint32_t)(0x30 + 9 * (k % 17)) << 16 |
				 (uint32_t)(0x50 + 7 * (k % 19)) << 8 |
				 (uint32_t)(0x70 + 5 * (k % 23));
		per->tfactor = 0xFF000000u |
			       (uint32_t)(0xE0 - 6 * (k % 13)) << 16 |
			       (uint32_t)(0xFF - 5 * (k % 17)) << 8 |
			       (uint32_t)(0xC0 + 3 * (k % 11));
	}
}

/*
 * the draw's lighting state (gfx_gx.c's set_lighting: the lights, the material,
 * the ambient and the lighting states; and the fixed function's format):
 * state_of's first part, and what 's runtime asks of the caller to make a light
 * set at the run
 */
static void state_lights(WlD3d8Device *dev, enum Scene s, int inst, int draw)
{
	WlD3d8Material mat;
	WlD3d8Light l;
	const struct Mix mx = s == S_MIX ? mix_of(g_frame_no, inst, draw) :
					   (struct Mix){ 0 };
	const int lit = s == S_MIX ? mx.lit : lit_of(s);
	const float sun =
		s == S_MIX ? mx.sun :
		s == S_HALF ||
				((s == S_HALFMIX || s == S_HALFCLAMP) &&
				 g_frame_no > 0) ||
				s == S_BRIGHT ?
			     1.35f :
		s == S_LAMP || s == S_LAMPS ? 0.35f :
		s == S_TURN		    ? 0.6f + 0.2f * (float)(inst & 1) :
					      0.8f;
	memset(&mat, 0, sizeof(mat));
	mat.diffuse[0] = 0.9f;
	mat.diffuse[1] = 0.8f;
	mat.diffuse[2] = 0.6f;
	mat.diffuse[3] = 1.0f;
	mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.5f;
	wl_d3d8_set_material(dev, &mat);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, lit ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_COLORVERTEX, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_NORMALIZENORMALS, 1u);
	memset(&l, 0, sizeof(l));
	l.type = 3;
	l.diffuse[0] = sun;
	l.diffuse[1] = sun * 0.9f;
	l.diffuse[2] = sun * 0.7f;
	l.direction[0] = 0.3f;
	l.direction[1] = -0.2f;
	l.direction[2] = 0.93f;
	if (s == S_BRIGHT)
		/* (gxzone-test's bright look) */
		l.direction[0] = 0.953f, l.direction[1] = 0.286f,
		l.direction[2] = -0.095f;
	if (s == S_TURN) {
		/*
		 * (the camera turning: the lights in the camera's space another
		 * every frame, the lights' key with them)
		 */
		const float a = 0.21f * (float)g_frame_no, ca = cosf(a),
			    sa = sinf(a);
		l.direction[0] = 0.3f * ca + 0.93f * sa;
		l.direction[2] = -0.3f * sa + 0.93f * ca;
	}
	wl_d3d8_set_light(dev, 0, &l);
	wl_d3d8_light_enable(dev, 0, 1);
	if (s == S_LAMP || s == S_LAMPS) {
		memset(&l, 0, sizeof(l));
		l.type = 1;
		l.diffuse[0] = 0.3f;
		l.diffuse[1] = 0.25f;
		l.diffuse[2] = 0.2f;
		l.position[0] = 1.0f;
		l.position[1] = 0.5f;
		l.position[2] = 3.0f;
		l.range = 100.0f;
		l.attenuation0 = 1.0f;
		l.attenuation2 = 0.1f;
		if (s == S_LAMPS) {
			/*
			 * (lamps by the instance: a range that takes the near
			 * instances and leaves the far ones out, each
			 * instance's choice its own, the light inside the
			 * second instance's box; the range the instance's, as a
			 * lamp's handle is)
			 */
			l.position[0] = -1.4f;
			l.position[1] = 0.2f;
			l.position[2] = 5.6f;
			l.range = 2.6f + 0.4f * (float)(inst % 2);
			l.attenuation0 = 0.6f;
			l.attenuation1 = 0.2f;
			l.attenuation2 = 0.05f;
		}
		wl_d3d8_set_light(dev, 2, &l);
		wl_d3d8_light_enable(dev, 2, 1);
	} else
		wl_d3d8_light_enable(dev, 2, 0);
	wl_d3d8_set_fvf(dev, 0x152u);
}

/*
 * the draw's state, every draw (gfx_gx.c's set_stages, set_raster,
 * set_lighting: the device's setters, a value the same as its own setting
 * nothing)
 */
static void state_of(WlD3d8Device *dev, enum Scene s, int inst, int draw)
{
	WlD3d8Image im;
	const struct Mix mx = s == S_MIX ? mix_of(g_frame_no, inst, draw) :
					   (struct Mix){ 0 };
	state_lights(dev, s, inst, draw);
	memset(&im, 0, sizeof(im));
	const int second = s == S_MIX ? mx.tex2 :
					(s == S_TEX2 || s == S_TEX2SUN ||
					 s == S_TEX2NOKEEP) &&
						(draw & 1);
	im.key = second ? 0x5100u : 0x5000u;
	im.data_va = second ? TEX2 : TEX;
	im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
	if (s == S_TEXFMT && (draw & 1)) {
		/*
		 * (linear A8R8G8B8, 16 x 4, its pitch 64: the coordinates in
		 * texels, the stage's scale another)
		 */
		im.key = 0x5200u;
		im.data_va = TEX3;
		im.format = 0x2u << 4 | 0x12u << 8 | 1u << 16;
		im.size = 15u | 3u << 12;
	}
	/*
	 * (S_NONE: stage 0 reads the texture with none bound in every other
	 * draw: combine passes CURRENT on, no map)
	 */
	wl_d3d8_set_texture(dev, 0, s == S_NONE && (draw & 1) ? NULL : &im);
	/* MODULATE2X */
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 5u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP, 4u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSU, 1u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSV, 1u);
	if (s == S_FOGCHURN || (s == S_MIX && mx.tfp)) {
		/*
		 * (a texture on stage 1 too: the device looks a stage's texture
		 * up whatever its arguments, and a record of a stage whose
		 * texture is none is not kept)
		 */
		WlD3d8Image im1 = im;

		im1.key = 0x5100u;
		im1.data_va = TEX2;
		wl_d3d8_set_texture(dev, 1, &im1);
		/*
		 * (stage 1 reads the texture factor: MODULATE of CURRENT and
		 * TFACTOR)
		 */
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						4u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG1,
						1u);
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLORARG2,
						3u);
	} else
		wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP,
						1u);
	wl_d3d8_set_render_state(
		dev, WL_D3D8_RS_ALPHATESTENABLE,
		s == S_AREF || s == S_SUN || (s == S_MIX && mx.atest) ? 1u :
									0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAREF,
				 s == S_AREF && inst == 2 ? 0xA0u : 0x60u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAFUNC, 0x204u);
	const int blended = s == S_MIX ? mx.blend :
					 s == S_UNLIT || s == S_GXTOUCH ||
						 s == S_LOOKTOUCH ||
						 s == S_OTHERDRAW;
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE,
				 blended ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_SRCBLEND, 0x302u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DESTBLEND, 0x303u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZWRITEENABLE,
				 blended ? 0u : 1u);
	/*
	 * (S_MIX: the zone body's z bias, the blend's against the opaque's: the
	 * runtime's two classes of an instance)
	 */
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZBIAS,
				 s == S_MIX ? mx.zbias : 0u);
	WlD3d8Z4Per per;

	per_of(s, inst, draw, &per);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGENABLE,
				 s == S_FOG || s == S_FOGROUND ||
						 s == S_FOGCHURN ||
						 (s == S_MIX && mx.fog) ?
					 1u :
					 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGTABLEMODE, 3u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGSTART,
				 fword(per.fog_start));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGEND, fword(per.fog_end));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGCOLOR, per.fog_color);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_TEXTUREFACTOR, per.tfactor);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE,
				 (s == S_MIRRORED && (inst & 1)) ||
						 (s == S_MIX && mx.cull) ?
					 0x901u :
					 0x900u);
}

/*
 * instance i's world at frame f: spread over the screen, turned, scaled (the
 * normal matrix not a rotation's), mirrored
 */
static void world_of(enum Scene s, int f, int i, float w[16])
{
	const float a = 0.3f +
			(s == S_LAMPS || s == S_BRIGHT || s == S_NONE ?
				 0.0f :
				 0.05f * (float)f) +
			0.4f * (float)i,
		    ca = cosf(a), sa = sinf(a);
	const float k = 0.45f + 0.05f * (float)i,
		    m = s == S_MIRRORED && (i & 1) ? -1.0f : 1.0f;
	const float x = -2.4f + 1.2f * (float)i,
		    y = 0.3f * (float)((i % 3) - 1);
	/*
	 * (S_FOGROUND: depths whose fog planes round apart, instance to
	 * instance: n 1+, 1+, 1-, 1+, 1- (2^-21 apart))
	 */
	const float z = s == S_FOGROUND ? 9.0f + 0.613f * (float)i :
					  5.0f + 0.6f * (float)i;
	const float v[16] = { m * k * ca, 0, -m * k * sa, 0, 0, k, 0, 0,
			      k * sa,	  0, k * ca,	  0, x, y, z, 1 };
	memcpy(w, v, sizeof(v));
}

/* the zone's draws: (buffer, memory, size, first vertex, D3DPT, primitives) */
struct ZDraw {
	uint32_t vb, mem, size, first, prim, count;
};
static struct ZDraw g_draws[1 + STRIPS];
static void draws_make(void)
{
	g_draws[0] = (struct ZDraw){ VB_A, MEM_A, LIST_VERTS * 36, 0, 4, TRIS };
	for (uint32_t r = 0; r < STRIPS; ++r)
		g_draws[1 + r] = (struct ZDraw){ VB_B,
						 MEM_B,
						 STRIPS * STRIP_VERTS * 36,
						 r * STRIP_VERTS,
						 5,
						 STRIP_VERTS - 2 };
}

/* GX's state at every primitive */
enum {
	F_LAYOUT,
	F_POSITION,
	F_TEXGEN,
	F_LIGHTS,
	F_PROJECTION,
	F_VIEW,
	F_RASTER,
	F_FOG,
	F_MAPS,
	F_OBJECTS,
	F_SAMPLERS,
	F_TLUTS,
	F_TEV,
	F_COUNT
};
static const char *const FIELDS[F_COUNT] = {
	"layout",      "position matrix",      "generators", "lights",
	"projection",  "viewport and scissor", "raster",     "fog",
	"maps' kinds", "maps' objects",	       "samplers",   "TLUTs",
	"TEV program"
};
struct Trace {
	uint64_t prims;
	uint64_t state[PRIMS][F_COUNT];
	uint64_t tevl[PRIMS];
};
static struct Trace *g_trace;

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = (const uint8_t *)p;

	for (size_t i = 0; i < n; ++i)
		h = (h ^ b[i]) * 1099511628211ull;
	return h;
}

/*
 * the state the runtime's dry draw left, compared at the next primitive
 * (begin's of the same draw)
 */
struct DryCounts {
	uint32_t compared, different, first_field;
};
static int g_dry_armed;
static uint64_t g_dry_state[F_COUNT];
static struct DryCounts *g_dry_run;

/*
 * what GX holds now: every field of the host's model that draws a primitive but
 * the counts
 */
/* (state_now's: the TEV program's hash with logical maps) */
static uint64_t g_tev_logical;
static void state_now(uint64_t f[F_COUNT], int dry)
{
	const WlHostGxDirect *s = wl_host_gx_direct();
	const uint64_t h0 = 1469598103934665603ull;

	f[F_LAYOUT] = fnv(h0, &s->layout, sizeof(s->layout));
	f[F_POSITION] = fnv(fnv(h0, &s->position_matrix_set,
				sizeof(s->position_matrix_set)),
			    s->position_matrix, sizeof(s->position_matrix));
	f[F_TEXGEN] = fnv(h0, s->texgen, sizeof(s->texgen));
	f[F_LIGHTS] =
		s->layout.lit ? fnv(h0, &s->lighting, sizeof(s->lighting)) : 0;
	f[F_PROJECTION] = fnv(fnv(h0, s->projection, sizeof(s->projection)),
			      &s->orthographic, sizeof(s->orthographic));
	f[F_VIEW] = fnv(fnv(h0, s->viewport, sizeof(s->viewport)), s->scissor,
			sizeof(s->scissor));
	const uint32_t raster[] = { (uint32_t)s->blend_mode,
				    (uint32_t)s->blend_source,
				    (uint32_t)s->blend_destination,
				    s->z_test,
				    s->z_write,
				    s->z_early,
				    (uint32_t)s->z_func,
				    (uint32_t)s->alpha_func,
				    s->alpha_ref,
				    s->color_update,
				    s->alpha_update,
				    (uint32_t)s->cull,
				    (uint32_t)s->logic_op,
				    s->alpha_two,
				    (uint32_t)s->alpha_op,
				    (uint32_t)s->alpha_func1,
				    s->alpha_ref1,
				    s->dither_off,
				    s->dst_alpha_on,
				    s->dst_alpha };
	f[F_RASTER] = fnv(h0, raster, sizeof(raster));
	f[F_FOG] = fnv(h0, &s->fog, sizeof(s->fog));
	/*
	 * (the maps as the TEV's logical maps see them: GX's eight maps keep
	 * their last textures as a cache, so which of them a texture is on
	 * depends on the history of binds, which a capture (the device's
	 * beliefs forgotten) does not share)
	 */
	f[F_MAPS] = f[F_OBJECTS] = f[F_SAMPLERS] = h0;
	for (uint32_t m = 0; m < 4; ++m) {
		const uint32_t p = wl_gx_shadow_map_of(m);

		f[F_MAPS] =
			fnv(f[F_MAPS], &s->map_kind[p], sizeof(s->map_kind[p]));
		/*
		 * (the object's description, not its words: they hold the
		 * copy's address, which another run's allocations move)
		 */
		const WlGxTexObj *o = &s->map_objects[p];
		const uint32_t desc[5] = { o->width, o->height, o->format,
					   o->mips, o->tlut };
		f[F_OBJECTS] = fnv(f[F_OBJECTS], desc, sizeof(desc));
		if (dry)
			/*
			 * (the dry check's: within a run, the copy's words too)
			 */
			f[F_OBJECTS] =
				fnv(f[F_OBJECTS], o->opaque, sizeof(o->opaque));
		f[F_SAMPLERS] = fnv(f[F_SAMPLERS], &s->samplers[p],
				    sizeof(s->samplers[p]));
	}
	f[F_TLUTS] = fnv(h0, s->tlut_loaded, sizeof(s->tlut_loaded));
	const WlTevProgram *t = wl_host_tev_last();

	f[F_TEV] = t && !dry ? fnv(h0, t, sizeof(*t)) : 0;
	g_tev_logical = 0;
	if (t) {
		/*
		 * (the program with each stage's map as what the stage reads
		 * there: the map's kind, its object and sampler. Which of GX's
		 * eight maps holds a texture is the map cache's history, and a
		 * segment's exit forgets the cache: the binds after it land on
		 * other maps than A's history put them on, the same texture
		 * read, the same picture)
		 */
		WlTevProgram q = *t;
		uint64_t h = h0;

		for (unsigned int i = 0;
		     i < q.stage_count && i < WL_TEV_MAX_STAGES; ++i) {
			const uint32_t m = q.stages[i].texmap;

			if (m < 8) {
				const WlGxTexObj *o = &s->map_objects[m];
				const uint32_t desc[5] = { o->width, o->height,
							   o->format, o->mips,
							   o->tlut };
				h = fnv(fnv(fnv(h, &s->map_kind[m],
						sizeof(s->map_kind[m])),
					    desc, sizeof(desc)),
					&s->samplers[m],
					sizeof(s->samplers[m]));
				if (dry)
					h = fnv(h, o->opaque,
						sizeof(o->opaque));
			}
			q.stages[i].texmap = m < 8 ? 0 : (uint8_t)m;
		}
		g_tev_logical = fnv(fnv(h0, &q, sizeof(q)), &h, sizeof(h));
		if (dry)
			f[F_TEV] = g_tev_logical,
			f[F_MAPS] = f[F_OBJECTS] = f[F_SAMPLERS] = 0;
	}
}

/* what GX holds for the primitive drawn */
static void prim_hook(void *user, WlGxDirectPrim prim,
		      const WlGxDirectVertex *v, uint32_t count)
{
	(void)user;
	(void)prim;
	(void)v;
	(void)count;
	uint64_t f[F_COUNT];

	if (g_dry_armed && g_dry_run) {
		state_now(f, 1);
		g_dry_armed = 0;
		g_dry_run->compared++;
		for (unsigned int k = 0; k < F_COUNT; ++k)
			if (f[k] != g_dry_state[k]) {
				if (!g_dry_run->different++)
					g_dry_run->first_field = k + 1;
				break;
			}
	}
	if (!g_trace)
		return;
	state_now(f, 0);
	if (g_trace->prims < PRIMS)
		memcpy(g_trace->state[g_trace->prims], f, sizeof(f)),
			g_trace->tevl[g_trace->prims] = g_tev_logical;
	g_trace->prims++;
}
/* a run of the scene: A (begin's), B, C, D (of one in three) */
enum DrawWay {
	/* (the bench's: the state set, no zone draw) */
	/*
	 * (the runtime's dry check every hit, from a full reload and as the
	 * segment left GX in turn: C8)
	 */
	/*
	 * (zonegx: the zone natively into GX - the device's derivation as a
	 * gx_native recipe, the native path's sends)
	 */
	WAY_A,
	WAY_B,
	WAY_C,
	WAY_D,
	WAY_N,
	WAY_P,
	WAY_PD,
	WAY_G
};

/*
 * the test's key omissions (a bit each: a field of the scene's state the key
 * leaves out)
 */
static uint32_t g_key_omit;
enum { OMIT_AREF = 1, OMIT_CULL = 2, OMIT_TEX = 4 };
static int g_key_fogvals;
static uint32_t g_scene_epoch; /* (the test's switch epoch: in the key) */

struct Run {
	struct GxZoneStats st;
	struct GxZone4Stats z4;
	uint32_t old_path, lit, built_over, touched;
	int lvalid;
	float lwv[16], lproj[16];
	uint64_t fifo[WL_GX_FIFO_KINDS];
	uint32_t records, record_bytes;
	uint64_t made, runs_made;
	WlD3d8Z4Stats dev;
	struct Trace trace;
	/* the records' handles and the lists given up late */
	uint32_t zp_bound, zp_stale_after_drop, zp_dangling, zp_live_mismatch,
		zp_live_end, zp_count_end, zp_after_flush;
	uint32_t rel_late, freed_same_frame, freed_after_present, freed_total,
		released_total;
	/*
	 * the runtime's: its counts, the dry checks (the state its draw left
	 * against begin's of the same, field by field)
	 */
	WlD3d8PktStats pkt;
	struct GxZpktStats zp;
	WlD3d8LitKeepStats lk;
	uint32_t pkt_pass, dry_n, dry_unread;
	struct DryCounts dry;
	uint64_t pkt_exits_gx;
	/*
	 * (zonegx: the native way G's draws, its falls to begin's, its lists
	 * refused)
	 */
	uint64_t zgx_native, zgx_fell, zgx_listfail;
	uint64_t zgx_room;
	/*
	 * (... and the lazy cache as the scene's run left it: the run is
	 * forked)
	 */
	uint32_t zgx_rc_count, zgx_rc_chunks, zgx_rc_bytes;
	uint64_t zgx_rc_refused;
	/*
	 * (the light sets made alone against the make's; the scene runs forked)
	 */
	uint64_t lm_same, lm_differ, lm_refused_same;
	/* (round 3's sends by kind) */
	uint64_t r3_bk_sent, r3_bk_kept, r3_ck_kept, r3_nrm, r3_same, r3_whole;
};

/*
 * the key of a draw of scene s, instance i, zone draw d: every value state_of
 * reads that is not the lights' or the world's
 */
static uint64_t key_of(enum Scene s, int inst, int draw,
		       const struct GfxNative *x)
{
	struct Z4Hash h = { 0x811C9DC5u, 0x1B873593u };
	const int second =
		(s == S_TEX2 || s == S_TEX2SUN || s == S_TEX2NOKEEP) &&
		(draw & 1);
	const int texfmt = s == S_TEXFMT && (draw & 1);

	z4h_u32(&h, (uint32_t)s);
	if (s == S_MIX) {
		/*
		 * (every field of the entry's state the record keeps: not the
		 * fog's values, its colour or the texture factor)
		 */
		const struct Mix m = mix_of(g_frame_no, inst, draw);

		z4h_u32(&h, (uint32_t)(m.lit | m.tex2 << 1 | m.atest << 2 |
				       m.blend << 3 | m.fog << 4 | m.tfp << 5 |
				       m.cull << 6) |
				    m.zbias << 8);
	}
	if (!(g_key_omit & OMIT_TEX))
		z4h_u32(&h, (uint32_t)second | (uint32_t)texfmt << 1);
	if (!(g_key_omit & OMIT_AREF))
		z4h_u32(&h, s == S_AREF && inst == 2 ? 0xA0u : 0x60u);
	if (!(g_key_omit & OMIT_CULL))
		z4h_u32(&h, s == S_MIRRORED && (inst & 1) ? 0x901u : 0x900u);
	if (g_key_fogvals) {
		WlD3d8Z4Per per;

		per_of(s, inst, draw, &per);
		z4h_put(&h, &per, sizeof(per));
	}
	z4h_ptr(&h, x->owner);
	z4h_ptr(&h, x->list);
	z4h_u32(&h, x->nverts);
	z4h_u32(&h, g_scene_epoch);
	return z4h_done(&h);
}

/*
 * the light set: the sun's strength (the frame's, for the scenes that change
 * it), a point light; 0 unlit
 */
static uint64_t lskey_of(enum Scene s)
{
	if (!lit_of(s))
		return 0;
	const int sunbig =
		s == S_HALF ||
		((s == S_HALFMIX || s == S_HALFCLAMP) && g_frame_no > 0) ||
		s == S_BRIGHT;
	return 0x1000u | (uint64_t)sunbig << 1 | (uint64_t)(s == S_LAMP) << 2 |
	       (uint64_t)(s == S_BRIGHT) << 3 |
	       (uint64_t)(s == S_TURN ? 0x10u + (uint32_t)g_frame_no : 0u)
		       << 4 |
	       (uint64_t)g_scene_epoch << 12;
}

struct SceneAt {
	enum Scene s;
	int inst, draw;
};

/*
 * the draw's light set (S_MIX: the draw's own, lit or not, the instance's sun)
 * and its z bias (the runtime is given State's ZBIAS)
 */
static uint64_t lskey_at(struct SceneAt at)
{
	if (at.s == S_LAMPS)
		/* (the instance's lamp: its range) */
		return 0x3000u | (uint64_t)(at.inst % 2) << 1 |
		       (uint64_t)g_scene_epoch << 8;
	if (at.s == S_TURN)
		/* (the instance's sun: two sets a frame) */
		return lskey_of(at.s) | (uint64_t)(at.inst & 1) << 20;
	if (at.s != S_MIX)
		return lskey_of(at.s);
	const struct Mix m = mix_of(g_frame_no, at.inst, at.draw);

	return m.lit ? 0x2000u | (uint64_t)(m.sun > 0.7f) << 1 |
			       (uint64_t)g_scene_epoch << 8 :
		       0u;
}
static uint32_t zbias_at(struct SceneAt at)
{
	return at.s == S_MIX ? mix_of(g_frame_no, at.inst, at.draw).zbias : 0u;
}

/*
 * the runtime's instance and pass, as d3d8.c's front numbers them: another
 * instance at every world (the scene's instance, or S_SAME's draw), another
 * pass where the device's projection or the eye mode moved
 */
static uint32_t g_pkt_inst = 1, g_pkt_pass = 1;
/* (WAY_PD: the dry check one hit in this many) */
static uint32_t g_pd_every = 4;
static uint32_t g_ext;
static uint32_t g_bound_now;
static int g_ext_off_at = -1;
static int g_give_stale;
static int g_bv_wii;

/*
 * what the runtime asks of the caller to make a light set at the run: the
 * draw's lighting state (state_of's first part)
 */
struct TestGive {
	WlD3d8Device *dev;
	struct SceneAt at;
};
static void test_lights(void *ctx)
{
	const struct TestGive *g = (const struct TestGive *)ctx;

	if (!g_give_stale)
		state_lights(g->dev, g->at.s, g->at.inst, g->at.draw);
}

/*
 * a zone draw as gfx_gx.c's zpkt_run makes it: a record with its lists drawn by
 * the runtime; anything else, or a refusal, closes the segment and goes the
 * whole path (begin, a capture where B's would make one)
 */
static int zone_draw_pkt(WlD3d8Device *dev, enum DrawWay way, struct SceneAt at,
			 const struct GfxNative *x, uint32_t xprim, uint32_t n,
			 const float world[16], struct Run *run,
			 struct Zone4 *z4)
{
	const uint64_t key = key_of(at.s, at.inst, at.draw, x),
		       ls = lskey_at(at);
	WlD3d8Z4Per per;

	per_of(at.s, at.inst, at.draw, &per);
	struct Z4Entry *ze = zone4_find(z4, key);
	int zcap = ze == NULL;
	unsigned int why = 0, dry = 0;

	if (ze && wl_d3d8_z4_has_lists(ze->rec)) {
		if (!wl_d3d8_pkt_open() || run->pkt_pass != g_pkt_pass) {
			/* (the pass's: the projection) */
			zone4_world_prep(dev, world, g_proj, &run->lvalid,
					 run->lwv, run->lproj, 0);
			run->pkt_pass = g_pkt_pass;
		}
		const WlD3d8PktIn in = { world,	       g_pkt_inst, g_pkt_pass,
					 zbias_at(at), ls,	   &per,
					 NULL,	       NULL,	   NULL };
		/*
		 * (one hit in four a dry check's (g_pd_every), from a full
		 * reload and as the segment left GX in turn: the hits between
		 * skip)
		 */
		if (way == WAY_PD && ++run->dry_n % g_pd_every == 0u)
			dry = (run->dry_n / g_pd_every) & 1u ? 1u : 2u;
		struct TestGive tg = { dev, at };
		const struct ZpktGive gv = { test_lights, &tg, NULL };

		if (zpkt_draw(z4, dev, x, ze, &in, n, wl_gx_frame_index(),
			      &run->st, &run->zp, dry, &why, g_bound_now,
			      (g_ext & 9u) ? &gv : NULL)) {
			/*
			 * (the device's world is the instance's: gfx_gx.c's
			 * L.wv likewise)
			 */
			memcpy(run->lwv, world, 64);
			if (!dry)
				return 1;
			/*
			 * (C8: GX's state as the runtime's draw left it,
			 * against begin's of the same draw at its primitive)
			 */
			state_now(g_dry_state, 1);
			g_dry_armed = 1;
			g_dry_run = &run->dry;
			wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_DRY);
		} else
			zcap = why == WL_D3D8_PKT_LIGHT ||
			       why == WL_D3D8_PKT_RANGE ||
			       why == WL_D3D8_PKT_TEXTURE;
	}
	wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
	state_of(dev, at.s, at.inst, at.draw);
	if (zcap)
		(void)test_arm(z4, dev, key, x->owner, ls);
	const int r = zone3_world_draw(dev, x, xprim, n, wl_gx_frame_index(),
				       &run->st, NULL, 0, 0, world, g_proj,
				       &run->lvalid, run->lwv, run->lproj);
	zone4_done(z4);
	if (g_dry_armed)
		/* (begin drew no primitive of it: nothing compared) */
		g_dry_armed = 0, run->dry_unread++;
	return r;
}

/*
 * one zone draw as gfx_gx.c's zone_draw_state makes it (gfx_gx_zone4.h's
 * pieces, in its order); 1 drawn from its list, 0 the old path (the state set,
 * as gfx_gx.c's old path leaves it)
 */
/*
 * G: the zone natively into GX as host/zonegx.inc draws it - the device's
 * derivation of the draw's state (wl_d3d8_zgx_make) kept as a gx_native recipe
 * (by its content: one pointer a recipe), applied by gxn_apply; the texture
 * bound as the derivation binds it; the instance's class (wl_d3d8_zgx_class)
 * for the position matrix and projection; the lights and the fog as the native
 * path sends them; the gxzone list of the recipe's layout called. A draw it
 * cannot take (refused, or no list of its layout yet: its first) is begin's,
 * the device's beliefs forgotten first, as the native path's fall closes its
 * segment.
 */
static struct {
	int known;
	uint64_t native, fell;
	struct GxnRecipe rec[64];
	uint32_t nrec;
	uint32_t epoch;
	/*
	 * (ZGX_MUT: 1 the class's eye form ignored, 2 the fog's planes not the
	 * class's, 4 the raster's cull dropped from the recipe; 3 the lights
	 * not sent; 5 the light set made alone with another world-view)
	 */
	uint32_t mut;
	/*
	 * lmake: every lit draw's light set made again alone
	 * (wl_d3d8_zgx_lmake) and sent in the make's place; the sets compared
	 * field by field with the make's (the same, or refused where the make's
	 * light step refused)
	 */
	int lmake;
	/*
	 * r3: round 3's sends - the bind kept (wl_d3d8_zgx_bind_send, the maps'
	 * reads forgotten first so that it sends), the class kept by its
	 * world-view, z bias, eye form and the device's inputs
	 * (wl_d3d8_zgx_class_env, _again), the held light's normal matrix alone
	 * or nothing (wl_d3d8_zgx_normal_rows,
	 * wl_gx_direct_lighting_normal_rows), the zone's list call; r3_mut: 1
	 * the kept bind's sampler another, 2 the kept class's device world
	 * left, 3 the normal rows' eye form ignored
	 */
	int r3, r3_mut;
	struct {
		void *t;
		uint32_t samp[5];
		uint8_t bits, ok;
		WlD3d8ZgxBind b;
	} bk[16];
	struct {
		float wv[16];
		uint32_t zbias, env[WL_D3D8_ZGX_ENV_WORDS];
		uint8_t lit, ok;
		WlD3d8ZgxClass c;
	} ck[16];
	WlGxDirectLighting lsent;
	float nsent[3][3];
	int lsent_ok;
	uint32_t r3_epoch;
	struct Run *run; /* (r3: the counts' run) */
	/*
	 * room: the recipes kept as host/zonegx.inc keeps them, in a lazy cache
	 * whose chunks obey zonegx's room rule; a recipe refused is the draw's
	 * fall to begin's
	 */
	int room;
	struct GxnCache *rc;
} g_zgt;
static int zgt_lset_eq(const WlD3d8ZgxMat *a, const WlD3d8ZgxMat *b)
{
	return a->lit == b->lit &&
	       !memcmp(&a->lighting, &b->lighting, sizeof(a->lighting)) &&
	       a->material == b->material &&
	       a->vtx_material == b->vtx_material && a->eye == b->eye &&
	       a->half == b->half && a->used_range == b->used_range &&
	       a->half_fast == b->half_fast && a->inst == b->inst &&
	       !memcmp(a->lh_a, b->lh_a, sizeof(a->lh_a)) &&
	       !memcmp(a->lh_b, b->lh_b, sizeof(a->lh_b)) &&
	       !memcmp(a->c_lo, b->c_lo, sizeof(a->c_lo)) &&
	       !memcmp(a->c_hi, b->c_hi, sizeof(a->c_hi));
}
static void zgx_leave_if(WlD3d8Device *dev)
{
	if (g_zgt.known) {
		wl_d3d8_zgx_leave(dev, false);
		g_zgt.known = 0;
	}
}
static const struct GxnRecipe *zgt_recipe(const WlD3d8ZgxMat *m)
{
	struct GxnRecipe r;

	memset(&r, 0, sizeof(r));
	r.tev = m->tev;
	r.px.ztest = m->r.ztest;
	r.px.zfunc = m->r.zfunc;
	r.px.zwrite = m->r.zwrite;
	r.px.zearly = m->r.zearly;
	r.px.acomp = m->r.acomp;
	r.px.aref = m->r.aref;
	r.px.bmode = m->r.bmode;
	r.px.bsrc = m->r.bsrc;
	r.px.bdst = m->r.bdst;
	r.px.blogic = m->r.blogic;
	r.px.cupd = m->r.cupd;
	r.px.aupd = m->r.aupd;
	r.px.cull = m->r.cull;
	r.px.dither = m->r.dither;
	if (g_zgt.mut == 4)
		r.px.cull = 0;
	r.layout = m->layout;
	for (uint32_t i = 0; i < g_zgt.nrec; ++i) {
		struct GxnRecipe q = g_zgt.rec[i];

		q.tev_id = 0;
		if (!memcmp(&q, &r, sizeof(r)))
			return &g_zgt.rec[i];
	}
	const uint32_t i = g_zgt.nrec < 64 ? g_zgt.nrec++ : 63;

	g_zgt.rec[i] = r;
	gxn_recipe_seal(&g_zgt.rec[i]);
	return &g_zgt.rec[i];
}
/*
 * room's recipe: kept in the lazy cache by its content's hash (the content
 * compared too); NULL: none kept and its chunk refused (zonegx's room rule)
 */
struct ZgtKey {
	uint32_t h[4];
};
static const struct GxnRecipe *zgt_recipe_room(const WlD3d8ZgxMat *m)
{
	struct GxnRecipe r;

	memset(&r, 0, sizeof(r));
	r.tev = m->tev;
	r.px.ztest = m->r.ztest;
	r.px.zfunc = m->r.zfunc;
	r.px.zwrite = m->r.zwrite;
	r.px.zearly = m->r.zearly;
	r.px.acomp = m->r.acomp;
	r.px.aref = m->r.aref;
	r.px.bmode = m->r.bmode;
	r.px.bsrc = m->r.bsrc;
	r.px.bdst = m->r.bdst;
	r.px.blogic = m->r.blogic;
	r.px.cupd = m->r.cupd;
	r.px.aupd = m->r.aupd;
	r.px.cull = m->r.cull;
	r.px.dither = m->r.dither;
	r.layout = m->layout;
	struct ZgtKey k;
	const uint8_t *b = (const uint8_t *)&r;
	uint32_t h1 = 2166136261u, h2 = 0x9e3779b9u;

	for (size_t i = 0; i < sizeof(r); ++i)
		h1 = (h1 ^ b[i]) * 16777619u,
		h2 = (h2 + b[i]) * 0x85ebca6bu ^ (h2 >> 13);
	k.h[0] = h1;
	k.h[1] = h2;
	k.h[2] = (uint32_t)sizeof(r);
	k.h[3] = 0;
	struct GxnRecipe *v = (struct GxnRecipe *)gxn_cache_find(g_zgt.rc, &k);

	if (v) {
		struct GxnRecipe q = *v;

		q.tev_id = 0;
		if (!memcmp(&q, &r, sizeof(r)))
			return v;
		++k.h[3]; /* (another content of the same hash: its own key) */
		v = (struct GxnRecipe *)gxn_cache_find(g_zgt.rc, &k);
		if (v)
			return v;
	}
	int emptied = 0;

	v = (struct GxnRecipe *)gxn_cache_add(g_zgt.rc, &k, &emptied);
	if (!v)
		return NULL;
	if (emptied)
		gxn_unknown();
	*v = r;
	gxn_recipe_seal(v);
	return v;
}
/*
 * r3's class: the one kept for the same world-view, z bias, eye form and device
 * inputs, else made and kept
 */
static int zgt_class(WlD3d8Device *dev, const float world[16], uint32_t zbias,
		     bool lit, WlD3d8ZgxClass *c)
{
	uint32_t env[WL_D3D8_ZGX_ENV_WORDS];

	wl_d3d8_zgx_class_env(dev, env);
	for (unsigned int i = 0; i < 16; ++i)
		if (g_zgt.ck[i].ok && g_zgt.ck[i].zbias == zbias &&
		    g_zgt.ck[i].lit == lit &&
		    !memcmp(g_zgt.ck[i].wv, world, 64) &&
		    !memcmp(g_zgt.ck[i].env, env, sizeof(env))) {
			*c = g_zgt.ck[i].c;
			if (g_zgt.r3_mut != 2)
				wl_d3d8_zgx_class_again(dev, world, c);
			g_zgt.run->r3_ck_kept++;
			return 1;
		}
	if (!wl_d3d8_zgx_class(dev, world, zbias, lit, c))
		return 0;
	static unsigned int next;
	const unsigned int i = next++ % 16u;

	memcpy(g_zgt.ck[i].wv, world, 64);
	memcpy(g_zgt.ck[i].env, env, sizeof(env));
	g_zgt.ck[i].zbias = zbias;
	g_zgt.ck[i].lit = lit;
	g_zgt.ck[i].c = *c;
	g_zgt.ck[i].ok = 1;
	return 1;
}
/*
 * r3's bind: the maps' reads forgotten (so that a bind sends), then the kept
 * bind for the texture, sampler words and map bits where one is kept and its
 * touch holds, else wl_d3d8_nui_bind's and kept
 */
static void zgt_bind(WlD3d8Device *dev, const WlD3d8ZgxMat *m)
{
	const uint8_t bits = (uint8_t)(m->bind | m->bind_alpha << 4);

	wl_gx_shadow_maps_begin();
	for (unsigned int i = 0; i < 16; ++i)
		if (g_zgt.bk[i].ok && g_zgt.bk[i].t == m->tex0 &&
		    g_zgt.bk[i].bits == bits &&
		    !memcmp(g_zgt.bk[i].samp, m->sampler, 20)) {
			WlD3d8ZgxBind b = g_zgt.bk[i].b;

			if (g_zgt.r3_mut == 1)
				b.s.wrap_s =
					b.s.wrap_s == WL_GX_WRAP_CLAMP ?
						WL_GX_WRAP_REPEAT :
						/* (another sampler kept) */
						WL_GX_WRAP_CLAMP;
			if (wl_d3d8_zgx_bind_send(dev, &b)) {
				g_zgt.run->r3_bk_sent++;
				return;
			}
			g_zgt.bk[i].ok = 0;
		}
	wl_d3d8_nui_bind(dev, m->tex0, m->bind, m->bind_alpha);
	static unsigned int next;
	const unsigned int i = next++ % 16u;

	if (wl_d3d8_zgx_bind_keep(dev, m->tex0, m->bind, m->bind_alpha,
				  &g_zgt.bk[i].b)) {
		g_zgt.bk[i].t = m->tex0;
		memcpy(g_zgt.bk[i].samp, m->sampler, 20);
		g_zgt.bk[i].bits = bits;
		g_zgt.bk[i].ok = 1;
		g_zgt.run->r3_bk_kept++;
	}
}
/*
 * r3's light: where GX holds the same light (nothing written since the last
 * native draw's end) its normal rows alone, or nothing where they are the same;
 * else whole
 */
static void zgt_lights(const WlD3d8ZgxMat *m, const WlD3d8ZgxClass *c,
		       uint32_t epoch_in)
{
	const size_t at = offsetof(WlGxDirectLighting, direction);
	float nrm[3][3];

	wl_d3d8_zgx_normal_rows(c, g_zgt.r3_mut == 3 ? false : m->eye, nrm);
	if (g_zgt.lsent_ok && epoch_in == g_zgt.r3_epoch &&
	    !memcmp((const uint8_t *)&g_zgt.lsent + at,
		    (const uint8_t *)&m->lighting + at,
		    sizeof(g_zgt.lsent) - at)) {
		if (!memcmp(nrm, g_zgt.nsent, sizeof(nrm))) {
			g_zgt.run->r3_same++;
			return;
		}
		if (wl_gx_direct_lighting_normal_rows(
			    (const float (*)[3])nrm)) {
			memcpy(g_zgt.nsent, nrm, sizeof(nrm));
			g_zgt.run->r3_nrm++;
			return;
		}
	}
	wl_d3d8_zgx_lights(m, c, m->eye);
	g_zgt.lsent = m->lighting;
	g_zgt.lsent_ok = 1;
	wl_d3d8_zgx_normal_rows(c, m->eye, g_zgt.nsent);
	g_zgt.run->r3_whole++;
}
static int zone_draw_zgx(WlD3d8Device *dev, struct SceneAt at,
			 const struct GfxNative *x, uint32_t xprim, uint32_t n,
			 const float world[16], struct Run *run)
{
	/*
	 * (r3: GX as the last native draw left it, where nothing wrote it
	 * since)
	 */
	const uint32_t epoch_in = wl_gx_shadow_epoch();

	g_zgt.run = run;
	state_of(dev, at.s, at.inst, at.draw);
	zone4_world_prep(dev, world, g_proj, &run->lvalid, run->lwv, run->lproj,
			 1);
	WlD3d8External e;

	zone_external(x, &e);
	WlD3d8ZgxMat m;
	struct NativeList *nl = NULL;
	const WlGxDirectList *gl = NULL;
	WlD3d8ZgxClass c;
	const unsigned int mw = wl_d3d8_zgx_make(dev, &e, &m, false);

	if (mw == WL_D3D8_ZGX_OK)
		gl = zpkt_glist(x, m.tag, &nl);
	if (g_zgt.lmake &&
	    (mw == WL_D3D8_ZGX_CPULIT || (mw == WL_D3D8_ZGX_OK && m.lit))) {
		WlD3d8ZgxMat lm = m;
		float wv2[16];

		memcpy(wv2, world, sizeof(wv2));
		if (g_zgt.mut == 5)
			/*
			 * (another world-view: the normals' matrix and the
			 * eye's test the instance's)
			 */
			wv2[0] *= 0.5f, wv2[5] *= 0.5f;
		const unsigned int lw = wl_d3d8_zgx_lmake(dev, &e, wv2, &lm);

		/* (the device's world-view the draw's again) */
		if (g_zgt.mut == 5)
			(void)wl_d3d8_zgx_lmake(dev, &e, world,
						&(WlD3d8ZgxMat){ 0 });
		if (mw == WL_D3D8_ZGX_CPULIT)
			lw == WL_D3D8_ZGX_CPULIT ? run->lm_refused_same++ :
						   run->lm_differ++;
		else if (lw == WL_D3D8_ZGX_OK && zgt_lset_eq(&lm, &m))
			run->lm_same++;
		else
			run->lm_differ++;
		if (mw == WL_D3D8_ZGX_OK && lw == WL_D3D8_ZGX_OK)
			m = lm; /* (the set made alone sent) */
	}
	if (gl && !(g_zgt.r3 ? zgt_class(dev, world, zbias_at(at), m.lit, &c) :
			       wl_d3d8_zgx_class(dev, world, zbias_at(at),
						 m.lit, &c)))
		gl = NULL;
	const struct GxnRecipe *rp = NULL;

	if (gl && g_zgt.room)
		rp = zgt_recipe_room(&m);
	if (gl && g_zgt.room && !rp) {
		gl = NULL;
		run->zgx_room++;
	}
	if (g_zgt.room)
		run->zgx_rc_bytes = gxn_cache_bytes(
			g_zgt.rc, &run->zgx_rc_chunks, &run->zgx_rc_refused),
		run->zgx_rc_count = gxn_cache_count(g_zgt.rc);
	/*
	 * (another layer wrote GX since the last native draw: the recipe sent
	 * whole)
	 */
	if (gl && g_zgt.known && wl_gx_shadow_epoch() != g_zgt.epoch)
		gxn_unknown();
	if (gl && !g_zgt.known) {
		float vp[4];
		uint32_t sc[4];

		if (!wl_d3d8_zgx_view(dev, vp, sc))
			gl = NULL;
		else {
			wl_gx_direct_viewport(vp[0], vp[1], vp[2], vp[3]);
			wl_gx_direct_scissor(sc[0], sc[1], sc[2], sc[3]);
			gxn_unknown();
			g_zgt.known = 1;
		}
	}
	if (!gl) {
		if (g_zgt.known) {
			wl_d3d8_zgx_leave(dev, false);
			g_zgt.known = 0;
		}
		g_zgt.fell++;
		run->zgx_fell++;
		/*
		 * (the device given the draw's state again, as gfx_gx.c's L
		 * forgotten at the leave)
		 */
		run->lvalid = 0;
		state_of(dev, at.s, at.inst, at.draw);
		return zone3_world_draw(dev, x, xprim, n, wl_gx_frame_index(),
					&run->st, NULL, 0, 0, world, g_proj,
					&run->lvalid, run->lwv, run->lproj);
	}
	gxn_apply(rp ? rp : zgt_recipe(&m));
	if (m.has_tex && g_zgt.r3)
		zgt_bind(dev, &m);
	else if (m.has_tex)
		/*
		 * (the derivation's combine bound it already: held, nothing
		 * sent)
		 */
		wl_d3d8_nui_bind(dev, m.tex0, m.bind, m.bind_alpha);
	const bool eye = m.lit && m.eye && !c.ortho && g_zgt.mut != 1;

	wl_gx_direct_position_matrix(eye ? (const float (*)[4])c.pos_e :
					   (const float (*)[4])c.pos);
	wl_gx_direct_projection(eye ? (const float (*)[4])c.proj_e :
				      (const float (*)[4])c.proj,
				c.ortho);
	if (m.lit && g_zgt.mut != 3) {
		if (g_zgt.r3)
			zgt_lights(&m, &c, epoch_in);
		else
			wl_d3d8_zgx_lights(&m, &c, m.eye);
		if (!m.vtx_material)
			wl_gx_direct_material(0, m.material);
	}
	if (m.fog_type) {
		WlD3d8Z4Per per;

		per_of(at.s, at.inst, at.draw, &per);
		WlGxDirectFog f;
		WlD3d8ZgxClass cf = c;

		if (g_zgt.mut == 2) {
			cf.fn = 0.0f;
			cf.ffar = 1.0f;
		}
		wl_d3d8_zgx_fog(&m, &cf, per.fog_start, per.fog_end,
				per.fog_density, per.fog_color, &f);
		wl_d3d8_zgx_fog_set(&f);
	} else
		wl_d3d8_zgx_fog_set(NULL);
	if (!(g_zgt.r3 ? wl_gx_direct_list_call_zgx(gl) :
			 wl_gx_direct_list_call(gl)))
		return run->zgx_listfail++, 0;
	nl->gx_frame = wl_gx_frame_index();
	wl_d3d8_zgx_counts(dev, 1, gl->vertices);
	/*
	 * (the device's beliefs: begin's next draw sends what it holds again;
	 * GX's shadows kept)
	 */
	wl_d3d8_zgx_leave(dev, m.half);
	g_zgt.epoch = wl_gx_shadow_epoch();
	g_zgt.r3_epoch = g_zgt.epoch;
	g_zgt.native++;
	run->zgx_native++;
	return 1;
}

static int zone_draw_as_gx(WlD3d8Device *dev, enum DrawWay way,
			   struct SceneAt at, const struct GfxNative *x,
			   uint32_t xprim, uint32_t n, const float world[16],
			   struct Run *run, struct Zone4 *z4)
{
	if (way == WAY_G)
		return zone_draw_zgx(dev, at, x, xprim, n, world, run);
	if (way == WAY_A || way == WAY_N) {
		state_of(dev, at.s, at.inst, at.draw);
		return zone3_world_draw(dev, x, xprim, n, wl_gx_frame_index(),
					&run->st, NULL, 0, 0, world, g_proj,
					&run->lvalid, run->lwv, run->lproj);
	}
	if (way == WAY_P || way == WAY_PD)
		return zone_draw_pkt(dev, way, at, x, xprim, n, world, run, z4);
	const unsigned int dry = way == WAY_C ? 1u : way == WAY_D ? 3u : 0u;
	const uint64_t key = key_of(at.s, at.inst, at.draw, x),
		       ls = lskey_at(at);
	WlD3d8Z4Per per;

	per_of(at.s, at.inst, at.draw, &per);
	struct Z4Entry *ze = zone4_lookup(z4, key);
	int zcap = ze == NULL, fast = ze && (!dry || ++z4->dry_tick < dry);

	if (ze && !fast)
		z4->dry_tick = 0;
	if (fast) {
		int recap = 0;

		zone4_world_prep(dev, world, g_proj, &run->lvalid, run->lwv,
				 run->lproj, 0);
		if (zone4_run_draw(z4, dev, x, ze, world, ls, &per, xprim, n,
				   wl_gx_frame_index(), &run->st, &recap))
			return memcpy(run->lwv, world, 64), 1;
		wl_d3d8_set_transform(dev, 6, world);
		memcpy(run->lwv, world, 64);
		zcap = recap;
	}
	state_of(dev, at.s, at.inst, at.draw);
	if (ze && !fast) {
		zone4_world_prep(dev, world, g_proj, &run->lvalid, run->lwv,
				 run->lproj, 1);
		const int dr = zone4_dry(z4, dev, x, ze, world, ls, &per, xprim,
					 n, wl_gx_frame_index(), &run->st);
		memcpy(run->lwv, world, 64);
		if (dr)
			return 1;
	}
	if (zcap)
		(void)test_arm(z4, dev, key, x->owner, ls);
	const int r = zone3_world_draw(dev, x, xprim, n, wl_gx_frame_index(),
				       &run->st, NULL, 0, 0, world, g_proj,
				       &run->lvalid, run->lwv, run->lproj);
	zone4_done(z4);
	return r;
}

/*
 * an old path's draw (gfx_gx.c's other paths keep L as they set the transforms)
 */
static void zgx_leave_if(WlD3d8Device *dev);
static void old_draw(WlD3d8Device *dev, struct Run *run, const float world[16],
		     uint32_t mem, uint32_t prim, uint32_t first, uint32_t n)
{
	/*
	 * (zonegx: another draw, the native way's segment closed, as d3d8.c's
	 * entry closes it)
	 */
	zgx_leave_if(dev);
	if (g_ext & 4u)
		wl_d3d8_litkeep_next();
	wl_d3d8_set_transform(dev, 6, world);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	memcpy(run->lwv, world, 64);
	memcpy(run->lproj, g_proj, 64);
	run->lvalid = 1;
	wl_d3d8_set_stream_source(dev, 0, mem, 36);
	wl_d3d8_draw_vertices(dev, prim, first, n);
}

static struct Zone4 *g_z4_hooked;
static void hook_drop(const void *entry)
{
	if (g_z4_hooked)
		zone4_forget_owner(g_z4_hooked, entry);
}

static uint32_t g_build = 48, g_cap = 512u << 10;
/* (the MEM2 floor: the room the test's heap has, the floor; 0: none) */
static uint32_t g_room_now, g_floor;
static uint32_t room_fn(void)
{
	return g_room_now;
}
static int g_neg;
static int g_drop_frame = -1;

static void draw_scene(enum Scene s, enum DrawWay way, struct Run *run,
		       int soft)
{
	memset(run, 0, sizeof(*run));
	g_dim = s == S_HALF ? 1 : s == S_HALFMIX ? 2 : s == S_HALFCLAMP ? 3 : 0;
	g_scene_epoch = 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(soft);
	struct Zone4 *z4 = (struct Zone4 *)calloc(1, sizeof(*z4));

	zone4_init(z4, g_cap, g_build);
	z4->neg_on = g_neg;
	static struct ZpTab zptab;

	zp_tab_init(&zptab);
	z4->zp = g_zp_test ? &zptab : NULL;
	struct {
		uint16_t slot;
		uint32_t gen;
	} bound[512];
	uint32_t nbound = 0;

	g_released = g_freed = 0;
	if (g_floor) {
		z4->room = room_fn;
		z4->floor_bytes = g_floor;
	}
	g_z4_hooked = z4;
	gxz_drop_hook = hook_drop;
	wl_d3d8_z4_reset();
	if (s == S_TEX2NOKEEP)
		wl_d3d8_set_state_cache(dev, false);
	wl_d3d8_external_again_enable(false);
	wl_d3d8_z4_enable(way == WAY_B || way == WAY_C || way == WAY_D ||
			  way == WAY_P || way == WAY_PD);
	wl_d3d8_z4_dry(way == WAY_C || way == WAY_D);
	wl_d3d8_z4_ext(way == WAY_A || way == WAY_N || way == WAY_G ? 0u :
								      g_ext);
	wl_d3d8_set_brightvtx(s == S_BRIGHT || g_bv_wii ? 1u : 0u);
	wl_d3d8_set_litkeep(way != WAY_A && way != WAY_N && way != WAY_G &&
				    (g_ext & 4u),
			    512u << 10, way == WAY_PD ? 1u : 0u);
	WlD3d8LitKeepStats lk0;

	wl_d3d8_litkeep_stats(&lk0);
	/* (the host has no FIFO: the records' setters are the lists' model) */
	wl_d3d8_pkt_model(way == WAY_P || way == WAY_PD);
	WlD3d8PktStats pkt0;

	wl_d3d8_pkt_stats(&pkt0);
	const uint64_t gx_exits0 = wl_gx_direct_pkt_exits();

	wl_d3d8_set_eye_mode(0);
	wl_d3d8_set_light_clamp(s == S_HALFCLAMP);
	g_touch_armed = 0;
	g_touched = 0;
	g_trace = &run->trace;
	wl_host_gx_direct_hook(prim_hook, NULL);
	uint64_t f0[WL_GX_FIFO_KINDS], f1[WL_GX_FIFO_KINDS];

	wl_gx_shadow_fifo_counts(f0);
	for (int f = 0; f < FRAMES; ++f) {
		g_frame_no = f;
		if (f == g_ext_off_at)
			wl_d3d8_z4_ext(0u);
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		if (g_zgt.known)
			wl_d3d8_zgx_leave(dev, false);
		/*
		 * (zonegx: GX's state another's since: the segment's crossing
		 * in at the frame's first native draw)
		 */
		g_zgt.known = 0;
		gxzone_frame();
		zone4_frame(z4);
		if (f == g_drop_frame)
			/*
			 * (every entry and list given up, the hook told of
			 * each)
			 */
			(void)gxzone_pause(1), (void)gxzone_pause(0);
		if (z4->zp) {
			/*
			 * (the handles bound at the last frame's end: each that
			 * still resolves names a record the store still holds;
			 * the live slots are the records that have one)
			 */
			for (uint32_t k = 0; k < nbound; ++k) {
				const struct Z4Entry *e =
					(const struct Z4Entry *)zp_get(
						z4->zp, bound[k].slot,
						bound[k].gen);
				int held = e == NULL;

				for (const struct Z4Entry *q = z4->lru_head;
				     q && !held; q = q->lru_next)
					held = q == e;
				run->zp_dangling += !held;
				if (f == g_drop_frame && f > 0)
					run->zp_stale_after_drop += e == NULL;
			}
			uint32_t with = 0;

			for (const struct Z4Entry *q = z4->lru_head; q;
			     q = q->lru_next)
				with += q->zslot != 0;
			run->zp_live_mismatch += with != z4->zp->live;
		}
		for (int i = 0; i < INST; ++i) {
			float world[16];

			world_of(s, f, i, world);
			g_pkt_inst++;
			/*
			 * (S_MIX: the pass moved at this instance: the segment
			 * opened again, the view given again)
			 */
			if (s == S_MIX &&
			    mix_hash(0x99u, (uint32_t)f, (uint32_t)i) % 3u ==
				    0u)
				g_pkt_pass++;
			if (s == S_TEXWRITE && i == 3) {
				write_texture(TEX, 3u + (uint32_t)f);
				g_wgen++;
			}
			if (s == S_GXTOUCH && i == 2)
				gx_touch();
			if (s == S_LOOKTOUCH && i == 2)
				g_touch_armed = 1;
			if (s == S_EYEFLIP && (i == 2 || i == 4)) {
				wl_d3d8_set_eye_mode(i == 2 ? 1u : 0u);
				g_scene_epoch++;
				/*
				 * (a switch moved: d3d8.c's front moves its
				 * pass with the switches' epoch)
				 */
				g_pkt_pass++;
				/*
				 * (a switch moved: gfx_gx_zone4_flush, from the
				 * lever)
				 */
				zone4_flush(z4);
			}
			for (uint32_t d = 0; d < 1 + STRIPS; ++d) {
				const struct ZDraw *z =
					&g_draws[s == S_SAME ? 4 :
						 s == S_MIX  ? (uint32_t)mix_of(
								       f, i,
								       (int)d)
								       .entry :
							       d];
				const uint32_t ev =
					s == S_MIX ?
						mix_hash(0x77u + (uint32_t)f,
							 (uint32_t)i, d) :
						0u;
				/*
				 * (another layer's write between two zone
				 * draws: the epoch)
				 */
				if (s == S_MIX && ev % 7u == 3u)
					gx_touch();
				if (s == S_SAME)
					world_of(s, f, (int)d, world),
						world[14] += 0.1f * (float)i,
						g_pkt_inst++;
				const uint32_t n = gxz_vertices(z->prim,
								z->count),
					       xprim = z->prim + 1;
				const struct GfxNative *x =
					g_zone ? g_zone(z->vb, z->mem, z->size,
							z->first, z->prim,
							z->count) :
						 NULL;
				if (g_lean_check && x && g_native_lean &&
				    g_native_full) {
					const struct GfxNative a = *x;
					const void *own = x->owner;

					if (g_lean_prev && g_lean_prev != own)
						(void)g_native_lean(
							g_lean_prev);
					const struct GfxNative *b =
						g_native_lean(own);
					g_lean_compared++;
					g_lean_different +=
						!b || memcmp(&a, b, sizeof(a));
					const struct GfxNative *c =
						g_native_full(own);
					g_lean_different +=
						!c || memcmp(&a, c, sizeof(a));
					g_lean_prev = own;
					x = c;
				}
				const struct SceneAt at = { s, i, (int)d };

				if (!(x && zone_ready(x, n, 0x152u, &run->st) &&
				      zone_draw_as_gx(dev, way, at, x, xprim, n,
						      world, run, z4))) {
					run->old_path++;
					old_draw(dev, run, world, z->mem, xprim,
						 z->first, n);
				}
				if (s == S_OTHERDRAW && i == 2 && d == STRIPS) {
					const struct ZDraw *o = &g_draws[1];

					old_draw(dev, run, world, o->mem,
						 o->prim + 1, o->first,
						 gxz_vertices(o->prim,
							      o->count));
				}
				if (s == S_MIX && ev % 11u == 5u) {
					/*
					 * (another draw between two zone draws,
					 * with this draw's state in every way:
					 * the device's guard)
					 */
					const struct ZDraw *o = &g_draws[2];

					state_of(dev, s, i, (int)d);
					old_draw(dev, run, world, o->mem,
						 o->prim + 1, o->first,
						 gxz_vertices(o->prim,
							      o->count));
				}
			}
		}
		if (z4->zp) {
			nbound = 0;
			for (struct Z4Entry *e = z4->lru_head;
			     e && nbound < 512; e = e->lru_next) {
				const uint32_t sl =
					zp_ref(z4->zp, &e->zslot, e);
				if (sl)
					bound[nbound].slot = (uint16_t)sl,
					bound[nbound].gen = z4->zp->gen[sl],
					++nbound;
			}
			run->zp_bound = nbound;
		}
		if (f == g_late_drop) {
			const uint32_t r0 = g_released, f0_ = g_freed;
			(void)gxzone_pause(1);
			(void)gxzone_pause(0);
			run->rel_late = g_released - r0;
			native_frame_test(0);
			run->freed_same_frame = g_freed - f0_;
			wl_d3d8_present(dev);
			const uint32_t f1_ = g_freed;

			native_frame_test(0);
			run->freed_after_present = g_freed - f1_;
		} else
			wl_d3d8_present(dev);
		native_frame_test(0);
		if (soft)
			(void)wl_d3d8_read_frame(dev, g_frame, g_bw, H),
				frame_log(g_bw > W ? "gxzone4_wide" : "gxzone4",
					  g_frame, g_bw, H);
	}
	wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
	{
		WlD3d8PktStats p1;

		wl_d3d8_pkt_stats(&p1);
		uint64_t *a = (uint64_t *)&p1;
		const uint64_t *b0 = (const uint64_t *)&pkt0;

		for (size_t k = 0; k < sizeof(p1) / sizeof(uint64_t); ++k)
			a[k] -= b0[k];
		run->pkt = p1;
		run->pkt_exits_gx = wl_gx_direct_pkt_exits() - gx_exits0;
	}
	wl_d3d8_pkt_model(false);
	g_dry_run = NULL;
	g_dry_armed = 0;
	run->zp_live_end = z4->zp ? z4->zp->live : 0;
	run->zp_count_end = z4->count;
	wl_gx_shadow_fifo_counts(f1);
	for (unsigned int k = 0; k < WL_GX_FIFO_KINDS; ++k)
		run->fifo[k] = f1[k] - f0[k];
	run->z4 = z4->st;
	run->records = z4->count;
	run->record_bytes = z4->bytes;
	wl_d3d8_z4_stats(&run->dev);
	run->touched = (uint32_t)g_touched;
	wl_d3d8_set_eye_mode(0);
	wl_d3d8_set_light_clamp(false);
	wl_d3d8_set_brightvtx(0u);
	wl_d3d8_z4_ext(0u);
	{
		WlD3d8LitKeepStats lk1;

		wl_d3d8_litkeep_stats(&lk1);
		uint64_t *a = (uint64_t *)&lk1;
		const uint64_t *b0 = (const uint64_t *)&lk0;

		for (size_t k = 0;
		     k < offsetof(WlD3d8LitKeepStats, bytes) / sizeof(uint64_t);
		     ++k)
			a[k] -= b0[k];
		run->lk = lk1;
	}
	wl_d3d8_set_litkeep(false, 0, 0);
	wl_host_gx_direct_hook(NULL, NULL);
	g_trace = NULL;
	for (uint32_t i = 0; soft && i < (uint32_t)g_bw * H; ++i)
		run->lit += (g_frame[4 * i] | g_frame[4 * i + 1] |
			     g_frame[4 * i + 2]) != 0;
	zone4_flush(z4);
	run->zp_after_flush = z4->zp ? z4->zp->live : 0;
	g_z4_hooked = NULL;
	gxz_drop_hook = NULL;
	free(z4);
	wl_d3d8_z4_enable(false);
	wl_d3d8_z4_dry(false);
	dev_close(dev, soft);
	(void)gxzone_pause(1);
	run->freed_total = g_freed;
	run->released_total = g_released;
	native_frame_test(1);
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_BUILD_KB");
	unsetenv("FFXI_GX_ZONE_KB");
}

/* draw_scene in a process of its own (fork): every way from the same start */
static void run_scene(enum Scene s, enum DrawWay way, struct Run *run)
{
	struct Shared {
		struct Run run;
		uint8_t frame[WW * H * 4];
		int done;
	};
	struct Shared *sh =
		(struct Shared *)mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE,
				      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) {
		draw_scene(s, way, run, 1);
		return;
	}
	memset(sh, 0, sizeof(*sh));
	fflush(stdout);
	const pid_t pid = fork();

	if (pid == 0) {
		draw_scene(s, way, &sh->run, 1);
		memcpy(sh->frame, g_frame, sizeof(g_frame));
		sh->done = 1;
		fflush(stdout);
		_exit(0);
	}
	int st = 0;

	if (pid > 0)
		(void)waitpid(pid, &st, 0);
	if (pid < 0 || !sh->done) {
		printf("  (the way's process failed: drawn here)\n");
		draw_scene(s, way, run, 1);
	} else {
		memcpy(run, &sh->run, sizeof(*run));
		memcpy(g_frame, sh->frame, sizeof(g_frame));
	}
	munmap(sh, sizeof(*sh));
}

static uint64_t state_bytes(const struct Run *r)
{
	uint64_t n = 0;

	for (unsigned int k = 0; k < WL_GX_FIFO_KINDS; ++k)
		n += k != WL_GX_FIFO_VERTEX ? r->fifo[k] : 0;
	return n;
}

static long trace_diff_x(const struct Trace *a, const struct Trace *b,
			 int logical);
static long trace_diff(const struct Trace *a, const struct Trace *b)
{
	return trace_diff_x(a, b, 0);
}
/*
 * the runtime's: the TEV program's maps compared as the logical maps they read
 * (a segment's exit forgets the maps' cache, and the binds after it land on
 * other maps of GX's eight than A's history put them on: the same texture read,
 * the same picture)
 */
static long trace_diff_l(const struct Trace *a, const struct Trace *b)
{
	return trace_diff_x(a, b, 1);
}
static long trace_diff_x(const struct Trace *a, const struct Trace *b,
			 int logical)
{
	const uint64_t n = a->prims < b->prims ? a->prims : b->prims;

	for (uint64_t i = 0; i < n && i < PRIMS; ++i)
		if (logical ? memcmp(a->state[i], b->state[i],
				     F_MAPS * sizeof(a->state[i][0])) ||
				      a->state[i][F_TLUTS] !=
					      b->state[i][F_TLUTS] ||
				      a->tevl[i] != b->tevl[i] :
			      memcmp(a->state[i], b->state[i],
				     sizeof(a->state[i])) != 0) {
			char line[300];
			int at = snprintf(line, sizeof(line),
					  "  (primitive %llu: differs in",
					  (unsigned long long)i);
			for (unsigned int k = 0;
			     k < F_COUNT && at > 0 && at < (int)sizeof(line);
			     ++k)
				if (a->state[i][k] != b->state[i][k])
					at += snprintf(line + at,
						       sizeof(line) -
							       (size_t)at,
						       " %s;", FIELDS[k]);
			printf("%s)\n", line);
			return (long)i;
		}
	return a->prims == b->prims ? -1 : (long)n;
}

static uint32_t frame_diff(const uint8_t *ref)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < (uint32_t)g_bw * H * 4; ++i)
		n += ref[i] != g_frame[i];
	return n;
}

static void why_text(const struct Run *r, char *out, size_t size)
{
	int at = 0;

	out[0] = 0;
	for (unsigned int k = 1; k < WL_D3D8_Z4_WHY_COUNT; ++k)
		if (r->z4.refused[k] && at >= 0 && (size_t)at < size)
			at += snprintf(out + at, size - (size_t)at, "%s%s %llu",
				       at ? ", " : "", wl_d3d8_z4_why_name(k),
				       (unsigned long long)r->z4.refused[k]);
	if (!at)
		snprintf(out, size, "none");
}

static void test_scenes(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, b, c, dd;
	char what[240], why[200];
	const uint64_t per_frame = INST * (1 + STRIPS);

	for (int si = 0; si < S_MIX; ++si) {
		const enum Scene s = (enum Scene)si;

		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(s, WAY_B, &b);
		const uint32_t px = frame_diff(ref);

		run_scene(s, WAY_C, &c);
		const uint32_t pxc = frame_diff(ref);

		run_scene(s, WAY_D, &dd);
		const uint32_t pxd = frame_diff(ref);
		const long td = trace_diff(&a.trace, &b.trace),
			   tdc = trace_diff(&a.trace, &c.trace),
			   tdd = trace_diff(&a.trace, &dd.trace);
		why_text(&b, why, sizeof(why));
		printf("%s: %u pixels lit (A %u), %u bytes differ (C %u, D %u); primitives %llu (A %llu), state differs at %ld (C %ld, D %ld); hits %llu of %llu asked, runs %llu, captured %llu (not kept: unarmed %llu, other %llu), refused: %s; records %u (%u B); the old path A %u B %u; dry: compared %llu, different %llu%s%s; one in three: compared %llu of %llu runs, different %llu%s%s; GX's state bytes A %llu B %llu (%.0f%%)\n",
		       SCENES[s], b.lit, a.lit, px, pxc, pxd,
		       (unsigned long long)b.trace.prims,
		       (unsigned long long)a.trace.prims, td, tdc, tdd,
		       (unsigned long long)b.z4.hits,
		       (unsigned long long)b.z4.asked,
		       (unsigned long long)b.z4.runs,
		       (unsigned long long)b.z4.captured,
		       ull(b.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED]),
		       ull(b.dev.nocap[WL_D3D8_Z4_NOCAP_OVERFLOW] +
			   b.dev.nocap[WL_D3D8_Z4_NOCAP_TEXTURE] +
			   b.dev.nocap[WL_D3D8_Z4_NOCAP_PROGRAMS] +
			   b.dev.nocap[WL_D3D8_Z4_NOCAP_MEMORY]),
		       why, b.records, b.record_bytes, a.old_path, b.old_path,
		       (unsigned long long)c.z4.compared,
		       (unsigned long long)c.z4.different,
		       c.z4.first[0] ? ", the first: " : "", c.z4.first,
		       (unsigned long long)dd.z4.compared,
		       (unsigned long long)dd.z4.runs,
		       (unsigned long long)dd.z4.different,
		       dd.z4.first[0] ? ", the first: " : "", dd.z4.first,
		       (unsigned long long)state_bytes(&a),
		       (unsigned long long)state_bytes(&b),
		       state_bytes(&a) ? 100.0 * (double)state_bytes(&b) /
						 (double)state_bytes(&a) :
					 0.0);
		const uint32_t least = s == S_SAME     ? 500u :
				       s == S_FOGROUND ? 400u :
							 3000u;
		snprintf(what, sizeof(what),
			 "%s: B's picture A's, byte for byte (and C's, D's)",
			 SCENES[s]);
		check(a.lit > least && b.lit == a.lit && px == 0 && pxc == 0 &&
			      pxd == 0,
		      what);
		snprintf(what, sizeof(what),
			 "%s: GX's state at every primitive A's (B, C and D)",
			 SCENES[s]);
		check(td < 0 && tdc < 0 && tdd < 0 && a.trace.prims > 0, what);
		snprintf(what, sizeof(what),
			 "%s: the dry check compared every run, none different",
			 SCENES[s]);
		check(c.z4.compared == c.z4.runs &&
			      (c.z4.different == 0 ||
			       (s == S_TEX2NOKEEP && c.z4.diff_field == 0 &&
				c.z4.key_incomplete == 0)),
		      what);
		snprintf(what, sizeof(what),
			 "%s: one hit in three compared, none different",
			 SCENES[s]);
		check((dd.z4.different == 0 ||
		       (s == S_TEX2NOKEEP && dd.z4.diff_field == 0 &&
			dd.z4.key_incomplete == 0)) &&
			      (int64_t)dd.z4.compared >=
				      (int64_t)((dd.z4.runs + dd.z4.compared) /
						4) -
					      1,
		      what);
		snprintf(what, sizeof(what),
			 "%s: the old path no more than A's", SCENES[s]);
		check(b.old_path == a.old_path && c.old_path == a.old_path &&
			      dd.old_path == a.old_path,
		      what);
		snprintf(what, sizeof(what),
			 "%s: GX's state bytes no more than A's", SCENES[s]);
		check(state_bytes(&b) <= state_bytes(&a), what);
		snprintf(what, sizeof(what),
			 "%s: the runs taken where they should be", SCENES[s]);
		switch (s) {
		/*
		 * (a point light's choice is the box's in the world: no record
		 * is ever kept)
		 */
		case S_LAMP:
			check(b.z4.runs == 0 &&
				      b.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED] >
					      0 &&
				      b.records == 0,
			      what);
			break;
		case S_HALF:
		case S_HALFMIX:
		/*
		 * (the half's range: some draws refuse for range or the light
		 * set; runs among them)
		 */
		case S_HALFCLAMP:
			check(b.z4.runs >= per_frame / 2, what);
			break;
		/*
		 * (its copy made again at the first draw after the write: the
		 * texture, once a frame at least)
		 */
		case S_TEXWRITE:
			check(b.z4.runs > 100 &&
				      b.dev.refused[WL_D3D8_Z4_TEXTURE] >=
					      FRAMES - 1,
			      what);
			break;
		case S_EYEFLIP:
			check(b.z4.runs > 60 && b.z4.flushed >= 2, what);
			break;
		/*
		 * (fifteen keys, two light sets in turn: a record captured
		 * under one sun refused under the other)
		 */
		case S_MIX:
			check(b.z4.runs >= per_frame, what);
			break;
		/*
		 * (a record for each entry's key in frame 0, every other draw a
		 * run)
		 */
		default:
			check(b.z4.runs >=
				      per_frame * FRAMES - 2 * (1 + STRIPS) * 2,
			      what);
			break;
		}
	}
}

/*
 * Lighting is deliberately different. Check the shape, live GX state, and the
 * next ordinary draw.
 */
static uint64_t g_market_successor[F_COUNT];
static uint64_t market_fixture(int point, float lamp_x, float range,
			       int mutation, int refusal, int texture)
{
	static struct Trace trace;
	static struct Run old;
	const uint32_t n = 6, bytes = n * GXZ_STRIDE;
	float vp[4];
	uint32_t sc[4];
	uint8_t guest[6 * GXZ_STRIDE];
	const float z[3] = { 4.125f, 3.875f, 4.125f };
	const uint32_t color[3] = { 0xFF9090A0u, 0xFFF0B070u, 0xFF9090A0u };
	const unsigned int why = point ? WL_D3D8_FFWHY_POINT_ATTEN :
					 WL_D3D8_FFWHY_BRIGHT_INEXACT;
	WlD3d8ZgxMat m;
	WlD3d8ZgxClass c;
	struct GxZoneStats st = { 0 };

	write_texture(TEX, 0);
	for (unsigned int i = 0; i < n; ++i)
		put_vertex(MEM_B + i * GXZ_STRIDE,
			   (float)((int)i / 2 - 1) * 1.5f, i & 1 ? -1.0f : 1.0f,
			   z[i / 2], 0, 1, 0, color[i / 2],
			   (float)(i / 2) * 0.5f, (float)(i & 1));
	memcpy(guest, rt_guest_base + MEM_B, bytes);
	setenv("FFXI_GX_ZONE", "1", 1);
	gxzone_setup();
	gxzone_frame();
	const struct GfxNative *x = g_zone(VB_B, MEM_B, bytes, 0, 5, n - 2);

	if (!x)
		return check(0, "market: gxzone entry"), 0;
	WlD3d8Device *dev = dev_open(1);

	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	state_of(dev, S_SUN, 0, 0);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
	if (!texture)
		wl_d3d8_set_texture(dev, 0, NULL);
	WlD3d8Light light = { 0 };

	light.type = point ? 1u : 3u;
	light.direction[1] = -1.0f;
	light.position[0] = lamp_x;
	light.position[1] = 0.75f;
	light.position[2] = 4.0f;
	light.range = range;
	light.attenuation1 = 0.125f;
	light.attenuation2 = 0.25f;
	light.diffuse[0] = point ? 0.42f : 1.5f;
	light.diffuse[1] = 0.26f;
	light.diffuse[2] = 0.15f;
	wl_d3d8_set_light(dev, 0, &light);
	wl_d3d8_set_transform(dev, 6, g_ident);
	if (refusal == 1)
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_TWOSIDEDLIGHTING, 1u);
	if (refusal == 2)
		wl_d3d8_set_render_state(dev, WL_D3D8_RS_STENCILENABLE, 1u);
	if (refusal == 4)
		wl_d3d8_set_texture_stage_state(dev, 0,
						WL_D3D8_TSS_TEXCOORDINDEX, 1u);
	dev->lit_half_last = true; /* a half-lit predecessor */
	uint32_t rs[ARRAY_SIZE(dev->rs)];

	memcpy(rs, dev->rs, sizeof(rs));
	WlD3d8External e;

	zone_external(x, &e);
	g_trace = &trace;
	trace.prims = 0;
	wl_host_gx_direct_hook(prim_hook, NULL);
	const unsigned int off = wl_d3d8_zgx_make(dev, &e, &m, false);

	check(off == (refusal == 2 ? WL_D3D8_ZGX_STATE : WL_D3D8_ZGX_CPULIT),
	      "market off: ordinary derivation refuses");
	const unsigned int on = wl_d3d8_zgx_make(dev, &e, &m, true);
	const bool refused = refusal == 1 || refusal == 2 || refusal == 4 ||
			     (point && range < 2.0f);
	check(refused ? on != WL_D3D8_ZGX_OK :
			on == WL_D3D8_ZGX_OK && m.market_why == why,
	      "market on: only the intended refusal is admitted");
	check(trace.prims == 0 && dev->lit_half_last,
	      "market: preparation submits nothing and preserves the predecessor's half");
	if (refusal == 4)
		check(on == WL_D3D8_ZGX_COORDS,
		      "market: later coordinate guard still refuses");
	if (on == WL_D3D8_ZGX_OK && !refused && refusal != 3) {
		check(m.lit && m.half && m.eye == (point != 0) &&
			      m.vtx_material && m.has_tex == !!texture,
		      "market: vertex material, live perspective and texture, half for bright sum");
		if (point) {
			const float knee = range / 32.0f;

			check(m.lighting.point == 1u &&
				      m.lighting.position[0][0] == lamp_x &&
				      m.lighting.position[0][1] ==
					      light.position[1] &&
				      m.lighting.position[0][2] ==
					      -light.position[2] &&
				      m.lighting.attenuation[0][0] ==
					      fmaxf(1.0f / 16.0f,
						    light.attenuation1 * knee +
							    light.attenuation2 *
								    knee *
								    knee) &&
				      m.lighting.attenuation[0][1] ==
					      light.attenuation1 &&
				      m.lighting.attenuation[0][2] ==
					      light.attenuation2,
			      "market: GX light position and finite attenuation follow the live lamp");
		} else
			check(!m.lighting.point &&
				      m.lighting.color[0][0] == 191u &&
				      m.lighting.direction[0][1] == 1.0f,
			      "market: overbright sun keeps direction and uses half-scaled color");
		g_room_kb = 0;
		check(!zone_market_list(dev, x, m.tag, &st) && !*x->list &&
			      trace.prims == 0,
		      "market: cold list refuses under the gxzone floor before submitting");
		g_room_kb = 0xFFFFFFFFu;
		struct NativeList *nl = zone_market_list(dev, x, m.tag, &st);

		check(nl && *x->list == nl && nl->gl.vertices == n &&
			      trace.prims == 0,
		      "market: original strip recorded in its gxzone slot without submitting");
		if (nl && wl_d3d8_zgx_view(dev, vp, sc) &&
		    wl_d3d8_zgx_class(dev, g_ident, 0, m.lit, &c)) {
			wl_gx_direct_viewport(vp[0], vp[1], vp[2], vp[3]);
			wl_gx_direct_scissor(sc[0], sc[1], sc[2], sc[3]);
			gxn_unknown();
			gxn_apply(zgt_recipe(&m));
			if (m.has_tex)
				wl_d3d8_nui_bind(dev, m.tex0, m.bind,
						 m.bind_alpha);
			wl_gx_direct_position_matrix(
				m.eye ? (const float (*)[4])c.pos_e :
					(const float (*)[4])c.pos);
			wl_gx_direct_projection(
				m.eye ? (const float (*)[4])c.proj_e :
					(const float (*)[4])c.proj,
				c.ortho);
			if (mutation == 1)
				m.lighting.position[0][0] =
					-m.lighting.position[0][0];
			wl_d3d8_zgx_lights(&m, &c, m.eye);
			wl_d3d8_zgx_fog_set(NULL);
			check(wl_gx_direct_list_call_zgx(&nl->gl) &&
				      trace.prims == 1,
			      "market: one native list call in the original draw position");
			const WlHostGxDirect *gx = wl_host_gx_direct();

			check(gx->prim == WL_GX_DIRECT_TRIANGLE_STRIP &&
				      gx->count == n && gx->z_test &&
				      gx->z_write && gx->layout.lit_vertex &&
				      gx->layout.texcoords == !!texture &&
				      !gx->wire_mismatches &&
				      gx->vertices[2].position[2] == z[1],
			      "market: GX receives strip, depth, vertex material, and UV layout");
			check(!memcmp(gx->lighting.position,
				      m.lighting.position,
				      sizeof(m.lighting.position)) &&
				      !memcmp(gx->lighting.attenuation,
					      m.lighting.attenuation,
					      sizeof(m.lighting.attenuation)),
			      "market: GX registers receive the derived live lamps");
			wl_d3d8_zgx_counts(dev, 1, n);
			if (mutation != 2)
				wl_d3d8_zgx_market_committed(dev);
			wl_d3d8_zgx_leave(dev, false);
		}
	} else
		old_draw(dev, &old, g_ident, MEM_B, 6, 0, n);
	check(trace.prims == 1, "market: either route submits exactly once");
	check(memcmp(rs, dev->rs, sizeof(rs)) == 0 &&
		      !memcmp(guest, rt_guest_base + MEM_B, bytes),
	      "market: unchanged render-state words and guest source bytes");
	const bool successor_half = dev->lit_half_last;

	wl_d3d8_present(dev);
	(void)wl_d3d8_read_frame(dev, g_frame, g_bw, H);
	const size_t left = 4u * (H * 5u / 8u * g_bw + g_bw * 3u / 8u);
	const size_t right = 4u * (H * 5u / 8u * g_bw + g_bw * 5u / 8u);
	const uint64_t result = g_frame[left] | (uint64_t)g_frame[right] << 8 |
				(uint64_t)successor_half << 16;
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	state_of(dev, S_SUN, 0, 0);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_STENCILENABLE, 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_TWOSIDEDLIGHTING, 0u);
	old_draw(dev, &old, g_ident, MEM_B, 6, 0, n);
	check(trace.prims == 2,
	      "market: successor is the next submitted strip");
	memcpy(g_market_successor, trace.state[1], sizeof(trace.state[1]));
	g_market_successor[F_TEV] = trace.tevl[1];
	wl_d3d8_present(dev);
	(void)wl_d3d8_read_frame(dev, g_frame, g_bw, H);
	wl_host_gx_direct_hook(NULL, NULL);
	g_trace = NULL;
	dev_close(dev, 1);
	gxzone_pause(1);
	native_frame_test(1);
	unsetenv("FFXI_GX_ZONE");
	return result;
}

static int market_list_words(const uint8_t *bytes, const uint32_t *words,
			     uint32_t n)
{
	if (bytes[0] != 0x9fu || ((uint32_t)bytes[1] << 8 | bytes[2]) != n)
		return 0;
	bytes += 3;
	for (uint32_t i = 0; i < n * 9u; ++i, bytes += 4) {
		const uint32_t word = (uint32_t)bytes[0] << 24 |
				      (uint32_t)bytes[1] << 16 |
				      (uint32_t)bytes[2] << 8 | bytes[3];
		if (word != words[i])
			return 0;
	}
	return 1;
}

static void test_market_list_order(void)
{
	enum { CHUNK = 768, N = CHUNK + 2 };
	uint32_t words[N * 9];
	const uint32_t tag = 0x80009007u;
	WlGxDirectList gl;
	WlD3d8Device *dev = dev_open(0);

	for (uint32_t i = 0; i < N * 9u; ++i)
		words[i] = i == 0 ? 0x80000000u : 0x01234567u + i;
	const uint32_t room = wl_d3d8_zgx_strip_room(dev, tag, N);
	uint8_t *memory = ZONE_MEMALIGN(room);

	check(memory &&
		      !wl_d3d8_zgx_strip_record(dev, tag, words, N, memory, 32u,
						&gl) &&
		      !gl.data,
	      "market: scratch shortage publishes no list");
	if (memory &&
	    wl_d3d8_zgx_strip_record(dev, tag, words, N, memory, room, &gl)) {
		check(gl.primitives == 2 && gl.vertices == N + 2 &&
			      market_list_words(memory, words, CHUNK) &&
			      market_list_words(memory + 3 + CHUNK * 36,
						words + (CHUNK - 2) * 9, 4),
		      "market: original words, signed zero, UV and two-reference strip seam");
		memory[3] ^= 0x80u;
		check(!market_list_words(memory, words, CHUNK),
		      "market mutation caught: lost signed zero in source order");
	} else
		check(0, "market: two-chunk strip records");
	free(memory);
	dev_close(dev, 0);
}

static void test_market_lights(void)
{
	const uint64_t left = market_fixture(1, -1.0f, 5.0f, 0, 0, 0);
	uint64_t successor[F_COUNT];
	static uint8_t successor_frame[sizeof(g_frame)];

	memcpy(successor, g_market_successor, sizeof(successor));
	memcpy(successor_frame, g_frame, sizeof(successor_frame));
	const uint64_t old = market_fixture(1, -1.0f, 5.0f, 0, 3, 0);
	bool same = true;

	for (unsigned int i = 0; i < F_COUNT; ++i) {
		/*
		 * Physical map slots may hold different old entries. The
		 * logical TEV checksum includes the maps and samplers it reads.
		 */
		if (i >= F_MAPS && i <= F_SAMPLERS)
			continue;
		if (g_market_successor[i] != successor[i])
			printf("market successor differs: %s\n", FIELDS[i]),
				same = false;
	}
	check(same && !(old >> 16) &&
		      !memcmp(successor_frame, g_frame,
			      sizeof(successor_frame)),
	      "market: following ordinary draw's GX state and frame match the CPU-lit predecessor");
	const uint64_t right = market_fixture(1, 1.0f, 5.0f, 0, 0, 0);
	const uint64_t moved = market_fixture(1, -1.0f, 5.0f, 1, 0, 0);
	const uint64_t inherited = market_fixture(1, -1.0f, 5.0f, 2, 0, 0);

	printf("market lamp: left RGB red %u/%u, right %u/%u, moved %u/%u\n",
	       (unsigned int)left & 255u, (unsigned int)(left >> 8) & 255u,
	       (unsigned int)right & 255u, (unsigned int)(right >> 8) & 255u,
	       (unsigned int)moved & 255u, (unsigned int)(moved >> 8) & 255u);
	check((left & 255u) > ((left >> 8) & 255u) &&
		      (right & 255u) < ((right >> 8) & 255u),
	      "market: lit footprint follows the lamp across the strip in gxsoft");
	check(moved == right && moved != left,
	      "market mutation caught: GX lamp position reversed");
	check(!(left >> 16) && inherited >> 16,
	      "market mutation caught: incorrect half inherited by the next draw");
	(void)market_fixture(1, -1.0f, 1.0f, 0, 0, 0);
	(void)market_fixture(1, -1.0f, 5.0f, 0, 1, 0);
	(void)market_fixture(0, 0.0f, 0.0f, 0, 2, 0);
	(void)market_fixture(0, 0.0f, 0.0f, 0, 4, 1);
	check(market_fixture(0, 0.0f, 0.0f, 0, 0, 1) & 0xffffu,
	      "market: bright textured strip remains visible");
	test_market_list_order();
}

/*
 * every scene drawn the native way (G) against begin's (A): the pictures byte
 * for byte, GX's state at every primitive; most draws native; then the
 * mutations (ZGX_MUT) each caught by the picture or the state
 */
static void test_zgx(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, g;
	char what[240];
	uint64_t native = 0, fell = 0;

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;
		/* (the runtime's own scenes: test_runtime_mix) */
		if (s == S_MIX || s == S_TURN)
			continue;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		const uint64_t n0 = g_zgt.native, f0 = g_zgt.fell;

		g_zgt.mut = 0;
		run_scene(s, WAY_G, &g);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);
		(void)n0;
		(void)f0;
		const uint64_t nn = g.zgx_native, nf = g.zgx_fell;

		native += nn;
		fell += nf;
		printf("zgx %s: %u pixels lit (A %u), %u bytes differ; primitives %llu (A %llu), state differs at %ld; native draws %llu, begin's %llu\n",
		       SCENES[s], g.lit, a.lit, px,
		       (unsigned long long)g.trace.prims,
		       (unsigned long long)a.trace.prims, td,
		       (unsigned long long)nn, (unsigned long long)nf);
		snprintf(what, sizeof(what),
			 "zgx %s: G's picture A's, byte for byte", SCENES[s]);
		check(g.lit == a.lit && px == 0, what);
		snprintf(what, sizeof(what),
			 "zgx %s: GX's state at every primitive A's",
			 SCENES[s]);
		check(td < 0 && a.trace.prims > 0, what);
		snprintf(what, sizeof(what),
			 "zgx %s: no list call refused (%llu)", SCENES[s],
			 (unsigned long long)g.zgx_listfail);
		check(g.zgx_listfail == 0, what);
		snprintf(
			what, sizeof(what),
			"zgx %s: drawn natively (all but each layout's first, the processor's lights)",
			SCENES[s]);
		/*
		 * (the processor's lights: brightvtx's and the half's range
		 * past the bound; a linear texture; a texture factor read by a
		 * program the native way does not take yet: begin's draws, the
		 * native way's falls)
		 */
		check(s == S_LAMP || s == S_LAMPS || s == S_BRIGHT ||
			      s == S_NONE || s == S_HALFMIX || s == S_TEXFMT ||
			      s == S_FOGCHURN || nn > nf,
		      what);
	}
	printf("zgx: %llu draws natively, %llu begin's\n",
	       (unsigned long long)native, (unsigned long long)fell);
	/*
	 * the light sets made alone: every scene again with them sent, against
	 * begin's; their fields the make's
	 */
	g_zgt.lmake = 1;
	uint64_t lm_same = 0, lm_differ = 0, lm_refused_same = 0;

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;

		if (s == S_MIX || s == S_TURN)
			continue;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		g_zgt.mut = 0;
		run_scene(s, WAY_G, &g);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);

		snprintf(
			what, sizeof(what),
			"zgx %s, the light sets made alone: G's picture A's, byte for byte, and GX's state",
			SCENES[s]);
		check(g.lit == a.lit && px == 0 && td < 0, what);
		lm_same += g.lm_same;
		lm_differ += g.lm_differ;
		lm_refused_same += g.lm_refused_same;
	}
	printf("zgx: the light sets made alone: %llu the make's, %llu refused as the make's light step, %llu different\n",
	       (unsigned long long)lm_same, (unsigned long long)lm_refused_same,
	       (unsigned long long)lm_differ);
	check(lm_same > 0 && lm_refused_same > 0 && lm_differ == 0,
	      "zgx: every light set made alone the make's");
	{
		/*
		 * (its mutation: the set made for another world-view; found by
		 * the compare)
		 */
		g_zgt.mut = 5;
		run_scene(S_TEX2SUN, WAY_G, &g);
		g_zgt.mut = 0;
		printf("zgx mutation the light set made alone for another world-view: %llu sets different\n",
		       (unsigned long long)g.lm_differ);
		check(g.lm_differ > 0,
		      "zgx mutation caught: the light set made alone for another world-view");
	}
	g_zgt.lmake = 0;
	/*
	 * round 3's sends (r3): every scene again, against begin's; then each
	 * of its mutations caught
	 */
	g_zgt.r3 = 1;
	uint64_t r3[6] = { 0, 0, 0, 0, 0, 0 };

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;

		if (s == S_MIX || s == S_TURN)
			continue;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		g_zgt.mut = 0;
		g_zgt.r3_mut = 0;
		g_zgt.lsent_ok = 0;
		run_scene(s, WAY_G, &g);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);

		snprintf(
			what, sizeof(what),
			"zgx %s, round 3's sends: G's picture A's, byte for byte, and GX's state",
			SCENES[s]);
		check(g.lit == a.lit && px == 0 && td < 0, what);
		r3[0] += g.r3_bk_sent;
		r3[1] += g.r3_bk_kept;
		r3[2] += g.r3_ck_kept;
		r3[3] += g.r3_whole;
		r3[4] += g.r3_nrm;
		r3[5] += g.r3_same;
		printf("zgx %s, round 3: binds kept sent %llu (kept %llu), classes kept %llu, the light whole %llu, its normal matrix alone %llu, nothing %llu; %u bytes differ, state differs at %ld\n",
		       SCENES[s], (unsigned long long)g.r3_bk_sent,
		       (unsigned long long)g.r3_bk_kept,
		       (unsigned long long)g.r3_ck_kept,
		       (unsigned long long)g.r3_whole,
		       (unsigned long long)g.r3_nrm,
		       (unsigned long long)g.r3_same, px, td);
	}
	printf("zgx: round 3: binds kept sent %llu (kept %llu), classes kept %llu, the light whole %llu, its normal matrix alone %llu, nothing %llu\n",
	       (unsigned long long)r3[0], (unsigned long long)r3[1],
	       (unsigned long long)r3[2], (unsigned long long)r3[3],
	       (unsigned long long)r3[4], (unsigned long long)r3[5]);
	check(r3[0] > 0 && r3[2] > 0 && r3[4] > 0 && r3[5] > 0,
	      "zgx: round 3's kept binds, kept classes, the normal matrix alone and nothing sent all taken");
	{
		static const struct {
			int mut;
			enum Scene s;
			const char *name;
		} r3m[] = { { 1, S_TEX2SUN, "the kept bind's sampler another" },
			    { 3, S_EYEFLIP,
			      "the normal rows' eye form ignored" } };
		for (unsigned int k = 0; k < ARRAY_SIZE(r3m); ++k) {
			run_scene(r3m[k].s, WAY_A, &a);
			memcpy(ref, g_frame, sizeof(ref));
			g_zgt.r3_mut = r3m[k].mut;
			g_zgt.lsent_ok = 0;
			run_scene(r3m[k].s, WAY_G, &g);
			g_zgt.r3_mut = 0;
			const uint32_t px = frame_diff(ref);
			const long td = trace_diff(&a.trace, &g.trace);

			printf("zgx mutation %s (%s): %u bytes differ, state differs at %ld\n",
			       r3m[k].name, SCENES[r3m[k].s], px, td);
			snprintf(what, sizeof(what), "zgx mutation caught: %s",
				 r3m[k].name);
			check(px != 0 || td >= 0, what);
		}
	}
	g_zgt.r3 = 0;
	static const struct {
		uint32_t mut;
		enum Scene s;
		const char *name;
	} mu[] = { { 2, S_FOG, "the fog's planes not the class's" },
		   { 3, S_TEX2SUN, "the lights not sent" },
		   { 4, S_MIRRORED, "the cull out of the recipe" },
		   { 1, S_EYEFLIP, "the eye form ignored" } };
	for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
		run_scene(mu[k].s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		g_zgt.mut = mu[k].mut;
		run_scene(mu[k].s, WAY_G, &g);
		g_zgt.mut = 0;
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);

		printf("zgx mutation %s (%s): %u bytes differ, state differs at %ld\n",
		       mu[k].name, SCENES[mu[k].s], px, td);
		snprintf(what, sizeof(what), "zgx mutation caught: %s",
			 mu[k].name);
		check(px != 0 || td >= 0, what);
	}
	/*
	 * the recipes in host/zonegx.inc's lazy cache (gxn_cache_new_lazy,
	 * chunks under zonegx's room rule): with room every scene against
	 * begin's as before, its chunks as the recipes made; then MEM2 forced
	 * into the band under zonegx's floor and over gxroom's: no chunk, every
	 * draw that needed a recipe refused and drawn begin's way - the
	 * pictures and GX's state begin's; the cache given back
	 * (gxn_cache_trim)
	 */
	g_zgt.room = 1;
	g_zgt.rc = gxn_cache_new_lazy((uint32_t)sizeof(struct ZgtKey),
				      (uint32_t)sizeof(struct GxnRecipe), 256,
				      16, zgx_room_ok);
	check(g_zgt.rc != NULL, "zgx room: the lazy cache made");
	uint32_t ch0 = 0;
	const uint32_t b0 = gxn_cache_bytes(g_zgt.rc, &ch0, NULL);

	check(ch0 == 0 && b0 < 16u << 10,
	      "zgx room: the lazy cache's slots alone at first (under 16 KB, no chunk)");
	uint64_t rn = 0, rr = 0;
	uint32_t most_n = 0, most_ch = 0, most_b = 0, bad_ch = 0;

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;

		if (s == S_MIX || s == S_TURN)
			continue;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(s, WAY_G, &g);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);

		snprintf(
			what, sizeof(what),
			"zgx %s, the recipes in the lazy cache: G's picture A's, byte for byte, and GX's state",
			SCENES[s]);
		check(g.lit == a.lit && px == 0 && td < 0, what);
		rn += g.zgx_native;
		rr += g.zgx_room + g.zgx_rc_refused;
		bad_ch += g.zgx_rc_chunks != (g.zgx_rc_count + 15u) / 16u;
		if (g.zgx_rc_count > most_n)
			most_n = g.zgx_rc_count, most_ch = g.zgx_rc_chunks,
			most_b = g.zgx_rc_bytes;
	}
	printf("zgx room: with room %llu draws natively, %llu refused; a scene's recipes at most %u, in %u chunks, %u KB of the heap (the eager cache's 256 slots %u KB)\n",
	       (unsigned long long)rn, (unsigned long long)rr, most_n, most_ch,
	       most_b >> 10,
	       (unsigned int)((256u *
			       (16u + 1u +
				((sizeof(struct GxnRecipe) + 31u) & ~31u))) >>
			      10));
	check(rn > 0 && rr == 0 && bad_ch == 0 && most_n > 0,
	      "zgx room: with room nothing refused, the chunks as the recipes made");
	/*
	 * (the cache given back, here in the parent: its recipes made in a
	 * trial of its own)
	 */
	for (int k = 0; k < 40; ++k) {
		struct ZgtKey key = { { (uint32_t)k, 1, 2, 3 } };
		int emptied = 0;
		(void)gxn_cache_add(g_zgt.rc, &key, &emptied);
	}
	uint32_t ch1 = 0;
	uint64_t ref1 = 0;

	check(gxn_cache_bytes(g_zgt.rc, &ch1, NULL) > b0 && ch1 == 3 &&
		      gxn_cache_count(g_zgt.rc) == 40,
	      "zgx room: 40 values in 3 chunks");
	/*
	 * to 3/4 of the slots (192: 12 chunks), then the add that empties the
	 * cache: no new chunk, the old values forgotten, the new found
	 */
	int emptied_at = -1;

	for (int k = 40; k < 193; ++k) {
		struct ZgtKey key = { { (uint32_t)k, 1, 2, 3 } };
		int emptied = 0;
		uint32_t *v =
			(uint32_t *)gxn_cache_add(g_zgt.rc, &key, &emptied);
		if (v)
			*v = 0xA5000000u + (uint32_t)k;
		if (emptied && emptied_at < 0)
			emptied_at = k;
	}
	gxn_cache_bytes(g_zgt.rc, &ch1, NULL);
	{
		struct ZgtKey k0 = { { 0, 1, 2, 3 } },
			      k191 = { { 191, 1, 2, 3 } },
			      k192 = { { 192, 1, 2, 3 } };
		const uint32_t *v192 =
			(const uint32_t *)gxn_cache_find(g_zgt.rc, &k192);
		printf("zgx room: the lazy cache emptied at value %d; %u values after, %u chunks\n",
		       emptied_at, gxn_cache_count(g_zgt.rc), ch1);
		check(emptied_at == 192 && gxn_cache_count(g_zgt.rc) == 1 &&
			      ch1 == 12 && !gxn_cache_find(g_zgt.rc, &k0) &&
			      !gxn_cache_find(g_zgt.rc, &k191) && v192 &&
			      *v192 == 0xA50000C0u,
		      "zgx room: the lazy cache empties at 3/4 of its slots, its 12 chunks kept, the old values forgotten, the new found");
	}
	gxn_cache_trim(g_zgt.rc);
	gxn_unknown();
	check(gxn_cache_bytes(g_zgt.rc, &ch1, NULL) == b0 && ch1 == 0 &&
		      gxn_cache_count(g_zgt.rc) == 0,
	      "zgx room: the cache given back (its chunks freed, its slots alone)");
	g_room_kb = gxroom_floor_kb() + ZGX_ROOM_KB - 1;
	check(!gxroom_low() && zgx_room_low(),
	      "zgx room: the band (gxroom's floor over, zonegx's under)");
	rn = rr = 0;
	uint64_t lists = 0;

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;

		if (s == S_MIX || s == S_TURN)
			continue;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(s, WAY_G, &g);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff(&a.trace, &g.trace);

		snprintf(
			what, sizeof(what),
			"zgx %s, under zonegx's floor: every recipe refused, begin's picture and GX's state",
			SCENES[s]);
		check(g.lit == a.lit && px == 0 && td < 0 && g.zgx_native == 0,
		      what);
		rn += g.zgx_native;
		rr += g.zgx_room;
		lists += g.st.lists_made + g.st.list_calls;
		ch1 += g.zgx_rc_chunks;
		ref1 += g.zgx_rc_refused;
	}
	printf("zgx room: under zonegx's floor %llu draws natively, %llu refused for room (begin's); chunks %u, refused %llu; gxzone's lists made and called %llu\n",
	       (unsigned long long)rn, (unsigned long long)rr, ch1,
	       (unsigned long long)ref1, (unsigned long long)lists);
	check(rn == 0 && rr > 0 && ch1 == 0 && ref1 == rr,
	      "zgx room: under zonegx's floor no chunk allocated, every refusal begin's way");
	check(lists > 0,
	      "zgx room: under zonegx's floor (over gxroom's) gxzone's lists still made and called");
	g_room_kb = 0xFFFFFFFFu;
	g_zgt.room = 0;
}

/*
 * step 1: the negative cache. Every scene with it on draws the picture and GX's
 * state of the scene without it (and of the old path), and a scene whose
 * captures are never kept (the lamps: not armed) makes far fewer of them
 */
static void test_neg(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, off, on;
	char what[240];

	for (int si = 0; si < S_MIX; ++si) {
		const enum Scene s = (enum Scene)si;

		g_neg = 0;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(s, WAY_B, &off);
		g_neg = 1;
		run_scene(s, WAY_B, &on);
		g_neg = 0;
		const uint32_t px = frame_diff(ref);

		snprintf(
			what, sizeof(what),
			"%s, z4neg on: A's picture byte for byte, GX's state at every primitive A's",
			SCENES[s]);
		check(px == 0 && trace_diff(&a.trace, &on.trace) < 0 &&
			      on.lit == a.lit,
		      what);
		snprintf(
			what, sizeof(what),
			"%s, z4neg on: the hits and runs the same, the captures no more",
			SCENES[s]);
		check(on.z4.hits == off.z4.hits && on.z4.runs == off.z4.runs &&
			      on.z4.captured <= off.z4.captured,
		      what);
		uint64_t skipped = 0;

		for (unsigned int r = 0; r < WL_D3D8_Z4_NOCAP_COUNT; ++r)
			skipped += on.z4.neg_skipped[r];
		snprintf(what, sizeof(what),
			 "%s, z4neg off: nothing skipped, no entry made",
			 SCENES[s]);
		check(off.z4.neg_made == 0 &&
			      off.z4.neg_skipped[WL_D3D8_Z4_NOCAP_UNARMED] == 0,
		      what);
		if (s == S_LAMP) {
			snprintf(
				what, sizeof(what),
				"the lamps, z4neg on: captures not kept %llu against %llu, the arms skipped %llu",
				(unsigned long long)
					on.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED],
				(unsigned long long)
					off.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED],
				(unsigned long long)skipped);
			printf("%s\n", what);
			const uint64_t un_off =
				off.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED];
			const uint64_t un_on =
				on.dev.nocap[WL_D3D8_Z4_NOCAP_UNARMED];
			check(un_off > 0 && skipped > 0 &&
				      un_on + skipped == un_off &&
				      un_on < un_off / 2,
			      what);
		}
		/*
		 * a key whose capture was not kept for a texture: counted by
		 * what the stage read, by the caller
		 */
		uint64_t tw = 0;

		for (unsigned int c = 0; c < 2; ++c)
			for (unsigned int k = 0; k < WL_D3D8_Z4_TEX_COUNT; ++k)
				tw += off.z4.texwhy[c][k];
		snprintf(what, sizeof(what),
			 "%s: the texture split adds up to the texture count",
			 SCENES[s]);
		check(tw == off.dev.nocap[WL_D3D8_Z4_NOCAP_TEXTURE], what);
	}
	/*
	 * the table's own rules: an entry ends at its frame, at its owner's
	 * release, at the epoch's clear; a key of another state is none
	 */
	struct Zone4 z;

	zone4_init(&z, 1 << 20, 10);
	z.neg_on = 1;
	z.frame = 5;
	z.neg[3 % Z4_NEG_SLOTS] = (struct Z4Neg){ 3, (const void *)0x10,
						  5 + Z4_NEG_FRAMES,
						  WL_D3D8_Z4_NOCAP_UNARMED };
	z.neg[4 % Z4_NEG_SLOTS] = (struct Z4Neg){ 4, (const void *)0x20,
						  5 + Z4_NEG_FRAMES,
						  WL_D3D8_Z4_NOCAP_TEXTURE };
	check(test_arm(&z, NULL, 3, NULL, 0) == 0 &&
		      z.st.neg_skipped[WL_D3D8_Z4_NOCAP_UNARMED] == 1 &&
		      !z.pending,
	      "z4neg: a key not kept is not armed");
	check(test_arm(&z, NULL, 3 + Z4_NEG_SLOTS, NULL, 0) == 1 && z.pending,
	      "z4neg: another key of the same slot is armed");
	z.pending = 0;
	zone4_forget_owner(&z, (const void *)0x10);
	check(test_arm(&z, NULL, 3, NULL, 0) == 1 && z.pending,
	      "z4neg: the owner's release ends the entry");
	z.pending = 0;
	z.frame = 5 + Z4_NEG_FRAMES;
	check(test_arm(&z, NULL, 4, NULL, 0) == 1 && z.st.neg_dropped == 1,
	      "z4neg: 32 frames on the entry has run out");
	z.pending = 0, z.neg[4 % Z4_NEG_SLOTS] = (struct Z4Neg){
		4, (const void *)0x20, z.frame + 9, WL_D3D8_Z4_NOCAP_NOBEGIN
	};
	zone4_neg_clear(&z);
	check(test_arm(&z, NULL, 4, NULL, 0) == 1,
	      "z4neg: a switch (the clear) ends the entries");
	z.pending = 0, z.neg_on = 0,
	z.neg[4 % Z4_NEG_SLOTS] = (struct Z4Neg){ 4, NULL, z.frame + 9,
						  WL_D3D8_Z4_NOCAP_NOBEGIN };
	check(test_arm(&z, NULL, 4, NULL, 0) == 1,
	      "z4neg: off, every miss armed");
}

/*
 * (z4neg 2, N6-host) a record kept under `key` as zone4_done keeps one (no
 * device record: the slot's rules alone)
 */
static struct Z4Entry *churn_put(struct Zone4 *z, uint64_t key,
				 const void *owner)
{
	struct Z4Entry *e = (struct Z4Entry *)calloc(1, sizeof(*e));

	e->key = key;
	e->owner = owner;
	e->frame = z->frame;
	e->bytes = (uint32_t)sizeof(*e);
	e->next = z->bucket[key % Z4_BUCKETS];
	z->bucket[key % Z4_BUCKETS] = e;
	zone4_front(z, e);
	z->bytes += e->bytes;
	z->count++;
	return e;
}

/*
 * one draw as zone_draw_state_x makes it: looked up, and on a miss armed (with
 * the churn id: outside the body) and kept
 */
static int churn_draw(struct Zone4 *z, uint64_t key, const void *owner,
		      uint32_t cid, int *captured)
{
	if (zone4_lookup(z, key))
		return 1;
	if (zone4_arm_x(z, NULL, key, owner, 0, cid)) {
		z->pending = 0;
		churn_put(z, key, owner);
		++*captured;
	}
	return 0;
}

static void churn_free(struct Zone4 *z)
{
	while (z->lru_head) {
		struct Z4Entry *e = z->lru_head;

		zone4_unlink(z, e);
		free(e);
	}
	memset(z->bucket, 0, sizeof(z->bucket));
	z->bytes = z->count = 0;
}

/* z4neg 2: the churn slots of the draws outside the zone's body */
static void test_neg_churn(void)
{
	static struct Zone4 z;
	const void *own = (const void *)0x40;
	char what[200];
	/*
	 * a draw outside the body whose key is new every frame: captured at
	 * most twice, then not armed for 32 frames, then tried again
	 */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	int cap = 0, cap_first = 0;

	for (uint32_t f = 1; f <= 40; ++f) {
		z.frame = f;
		z.built = 0;
		(void)churn_draw(&z, 0x1000u + f, own, 77u, &cap);
		if (f == 34)
			cap_first = cap;
	}
	check(cap_first == 2 && z.st.churn_made >= 1 &&
		      z.st.churn_skipped >= 32,
	      "z4neg 2: a key new every frame captured twice, then not armed for 32 frames");
	snprintf(
		what, sizeof(what),
		"z4neg 2: after the 32 frames tried again (captures %d by frame 40, blocks run out %llu)",
		cap, (unsigned long long)z.st.churn_dropped);
	check(cap == 4 && z.st.churn_dropped == 1, what);
	churn_free(&z);
	/* the same draw at level 1: every miss armed */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 1;
	cap = 0;
	for (uint32_t f = 1; f <= 40; ++f)
		z.frame = f, z.built = 0,
		(void)churn_draw(&z, 0x1000u + f, own, 77u, &cap);
	check(cap == 40 && z.st.churn_skipped == 0,
	      "z4neg 1: no churn slots, every miss armed");
	churn_free(&z);
	/*
	 * a draw outside the body with a stable key: captured once and then hit
	 */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	cap = 0;
	int hits = 0;

	for (uint32_t f = 1; f <= 40; ++f)
		z.frame = f, z.built = 0,
		hits += churn_draw(&z, 0x2222u, own, 78u, &cap);
	check(cap == 1 && hits == 39 && z.st.churn_skipped == 0,
	      "z4neg 2: a stable key captured once, then hit");
	/*
	 * ... whose state then moves now and then (the key changes, each record
	 * hit before the next change): never blocked
	 */
	for (uint32_t f = 41; f <= 100; ++f)
		z.frame = f, z.built = 0,
		hits += churn_draw(&z, 0x3000u + f / 5, own, 78u, &cap);
	check(z.st.churn_skipped == 0 && cap == 1 + 13,
	      "z4neg 2: a key that moves every few frames, its records hit: never blocked");
	churn_free(&z);
	/*
	 * two instances of one mesh, two stable keys, one of them not captured
	 * in its first frame (the budget): not blocked
	 */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	cap = 0;
	hits = 0;
	/* (frame 1: B's capture over the budget) */
	z.frame = 1;
	z.built = z.build;
	(void)churn_draw(&z, 0xB0u, own, 79u, &cap);
	z.built = 0;
	(void)churn_draw(&z, 0xA0u, own, 79u, &cap);
	for (uint32_t f = 2; f <= 40; ++f) {
		z.frame = f;
		z.built = 0;
		hits += churn_draw(&z, 0xB0u, own, 79u, &cap);
		hits += churn_draw(&z, 0xA0u, own, 79u, &cap);
	}
	check(cap == 2 && z.st.churn_skipped == 0 && hits == 2 * 39 - 1,
	      "z4neg 2: two instances' stable keys, one late: both kept, never blocked");
	churn_free(&z);
	/*
	 * a key new every frame but drawn twice in it (each record hit once):
	 * its captures used, never blocked
	 */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	cap = 0;
	hits = 0;
	for (uint32_t f = 1; f <= 40; ++f) {
		z.frame = f;
		z.built = 0;
		hits += churn_draw(&z, 0x7000u + f, own, 81u, &cap);
		hits += churn_draw(&z, 0x7000u + f, own, 81u, &cap);
	}
	check(cap == 40 && hits == 40 && z.st.churn_skipped == 0,
	      "z4neg 2: a new key a frame whose records are hit: never blocked");
	churn_free(&z);
	/*
	 * a draw of the zone's body (no churn id) whose key changes every
	 * frame: never blocked
	 */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	cap = 0;
	for (uint32_t f = 1; f <= 40; ++f)
		z.frame = f, z.built = 0,
		(void)churn_draw(&z, 0x5000u + f, own, 0u, &cap);
	check(cap == 40 && z.st.churn_skipped == 0,
	      "z4neg 2: a body draw whose key changes is never blocked");
	churn_free(&z);
	/* an owner's release, and a switch, clear its slot */
	zone4_init(&z, 1 << 24, 48);
	z.neg_on = 2;
	cap = 0;
	for (uint32_t f = 1; f <= 3; ++f)
		z.frame = f, z.built = 0,
		(void)churn_draw(&z, 0x6000u + f, (const void *)0x50, 80u,
				 &cap);
	z.frame = 4;
	check(zone4_arm_x(&z, NULL, 0x6004u, (const void *)0x50, 0, 80u) == 0,
	      "z4neg 2: blocked before the release");
	for (struct Z4Entry *e = z.lru_head; e; e = e->lru_next)
		/*
		 * (the records kept apart: only the slot's owner is released)
		 */
		e->owner = NULL;
	zone4_forget_owner(&z, (const void *)0x50);
	check(zone4_arm_x(&z, NULL, 0x6004u, (const void *)0x50, 0, 80u) == 1,
	      "z4neg 2: the owner's release clears its slot");
	z.pending = 0;
	for (uint32_t f = 5; f <= 7; ++f)
		z.frame = f, z.built = 0,
		(void)churn_draw(&z, 0x6100u + f, (const void *)0x50, 80u,
				 &cap);
	z.frame = 8;
	check(zone4_arm_x(&z, NULL, 0x6108u, (const void *)0x50, 0, 80u) == 0,
	      "z4neg 2: blocked again");
	zone4_neg_clear(&z);
	check(zone4_arm_x(&z, NULL, 0x6108u, (const void *)0x50, 0, 80u) == 1,
	      "z4neg 2: a switch (the clear) clears the slots");
	z.pending = 0;
	churn_free(&z);
}

/*
 * the invalidation scenes: the gxzone entry dropped, the cap's eviction, the
 * build budget
 */
static void test_invalidation(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, b, c;
	char what[240];
	/*
	 * the gxzone entries dropped at the second frame: the records of them
	 * end (gxz_drop_hook), new ones are made
	 */
	g_drop_frame = 1;
	run_scene(S_SUN, WAY_A, &a);
	memcpy(ref, g_frame, sizeof(ref));
	run_scene(S_SUN, WAY_B, &b);
	const uint32_t px = frame_diff(ref);

	run_scene(S_SUN, WAY_C, &c);
	printf("the gxzone entries dropped at frame 1: %u bytes differ; captured %llu, replaced %llu, runs %llu; dry: compared %llu, different %llu%s%s\n",
	       px, (unsigned long long)b.z4.captured,
	       (unsigned long long)b.z4.replaced, (unsigned long long)b.z4.runs,
	       (unsigned long long)c.z4.compared,
	       (unsigned long long)c.z4.different,
	       c.z4.first[0] ? ", the first: " : "", c.z4.first);
	check(px == 0 && trace_diff(&a.trace, &b.trace) < 0,
	      "the gxzone entries dropped: B's picture and state A's");
	check(b.z4.captured >= 2 * (1 + STRIPS) - 2 && b.z4.runs > 0,
	      "the gxzone entries dropped: records made again, runs still taken");
	check(c.z4.different == 0 && c.z4.compared == c.z4.runs,
	      "the gxzone entries dropped: the dry check finds none different");
	g_drop_frame = -1;
	/*
	 * the cap: room for a few records only: the least recently drawn given
	 * up, the picture A's
	 */
	g_cap = 1400;
	run_scene(S_SUN, WAY_B, &b);
	const uint32_t pxc = frame_diff(ref);

	printf("the cap 1400 B: %u bytes differ; records %u (%u B), evicted %llu, over the cap %llu, runs %llu\n",
	       pxc, b.records, b.record_bytes, (unsigned long long)b.z4.evicted,
	       (unsigned long long)b.z4.over_cap,
	       (unsigned long long)b.z4.runs);
	snprintf(
		what, sizeof(what),
		"the cap: the picture A's, the records within it, some given up for room");
	check(pxc == 0 && b.record_bytes <= 1400 &&
		      (b.z4.evicted > 0 || b.z4.over_cap > 0),
	      what);
	g_cap = 512u << 10;
	/*
	 * the build budget: two a frame: the others the old path, the picture
	 * A's
	 */
	g_build = 2;
	run_scene(S_SUN, WAY_B, &b);
	const uint32_t pxb = frame_diff(ref);

	printf("the build budget 2 a frame: %u bytes differ; captured %llu, over the budget %llu, runs %llu\n",
	       pxb, (unsigned long long)b.z4.captured,
	       (unsigned long long)b.z4.over_build,
	       (unsigned long long)b.z4.runs);
	check(pxb == 0 && b.z4.over_build > 0 && b.z4.captured <= 2 * FRAMES,
	      "the build budget: capped, the picture A's");
	g_build = 48;
	/*
	 * the MEM2 floor: room under it, no capture: the picture A's, none
	 * made; room over it, as without
	 */
	g_floor = 1u << 20;
	g_room_now = (1u << 20) - 1;
	run_scene(S_SUN, WAY_B, &b);
	const uint32_t pxf = frame_diff(ref);

	printf("the floor, room under it B: %u bytes differ; captured %llu, over the floor %llu, runs %llu\n",
	       pxf, (unsigned long long)b.z4.captured,
	       (unsigned long long)b.z4.over_floor,
	       (unsigned long long)b.z4.runs);
	check(pxf == 0 && b.z4.captured == 0 && b.z4.over_floor > 0 &&
		      b.z4.runs == 0,
	      "the floor: no capture under it, the picture A's");
	g_room_now = 1u << 20;
	run_scene(S_SUN, WAY_B, &b);
	const uint32_t pxg = frame_diff(ref);

	check(pxg == 0 && b.z4.captured > 0 && b.z4.over_floor == 0 &&
		      b.z4.runs > 0,
	      "the floor: room at it, records made and run");
	g_floor = 0;
	g_room_now = 0;
	/* the lever paused: records kept, none used */
	run_scene(S_SUN, WAY_A, &a);
}

/*
 * the handle table, the model table, the records' slots through the store's
 * drops, and the lists given up after a CALL in the same frame
 */
static void test_handles(void)
{
	/*
	 * the handle table: a slot reused is another life (the generation moves
	 * at every making and giving back), the table full
	 */
	{
		static struct ZpTab t;

		zp_tab_init(&t);
		int a = 1, b = 2;
		uint16_t sa = 0, sb = 0;
		const uint32_t s1 = zp_ref(&t, &sa, &a);
		const struct ZpHandle h1 = zp_handle(&t, s1);

		check(s1 != 0 && zp_get(&t, h1.slot, h1.gen) == &a &&
			      zp_ref(&t, &sa, &a) == s1,
		      "handles: a slot, found by its handle, the same slot asked again");
		zp_unref(&t, s1);
		sa = 0;
		check(zp_get(&t, h1.slot, h1.gen) == NULL && t.live == 0,
		      "handles: given back, the handle names nothing");
		const uint32_t s2 = zp_ref(&t, &sb, &b);

		check(s2 == s1 && t.gen[s2] != h1.gen &&
			      zp_get(&t, h1.slot, h1.gen) == NULL &&
			      zp_get(&t, s2, t.gen[s2]) == &b,
		      "handles: the slot reused (a record made at the freed one's place) is another life: the old handle names nothing (the ABA)");
		uint32_t last = 0, gens = 0, repeat = 0;

		for (int i = 0; i < 4 * ZP_SLOTS; ++i) {
			uint16_t sl = 0;
			const uint32_t x = zp_ref(&t, &sl, &a);

			repeat += t.gen[x] == last;
			last = t.gen[x];
			++gens;
			zp_unref(&t, x);
		}
		check(repeat == 0 && gens == 4u * ZP_SLOTS,
		      "handles: no generation repeats over many makings of one slot");
		zp_unref(&t, s2);
		uint16_t *sls = (uint16_t *)calloc(ZP_SLOTS + 4, sizeof(*sls));
		uint32_t got = 0;

		for (int i = 0; i < ZP_SLOTS + 3; ++i)
			got += zp_ref(&t, &sls[i], &a) != 0;
		check(got == ZP_SLOTS - 1 && t.full == 4,
		      "handles: a full table gives no slot, counted (%u slots given)");
		zp_unref(&t, sls[0]);
		uint16_t one = 0;

		check(zp_ref(&t, &one, &b) != 0,
		      "handles: a slot given back is given out again");
		free(sls);
	}
	/*
	 * the model table: the cap, the floor, the least recently drawn given
	 * up (none drawn this frame or the last), a model given up freed two
	 * frames on, a model whose groups moved made again in place, the ids'
	 * epoch
	 */
	{
		static struct ZpModels m;

		zp_models_init(&m, 3 * zp_model_bytes(4));
		struct ZpModel *a = zp_model_make(&m, 0x1000, 0x2000, 1, 4, 0);
		struct ZpModel *b = zp_model_make(&m, 0x1100, 0x2100, 1, 4, 0);
		struct ZpModel *c = zp_model_make(&m, 0x1200, 0x2200, 1, 4, 0);

		check(a && b && c && m.count == 3,
		      "models: three made under the cap");
		check(zp_model_make(&m, 0x1300, 0x2300, 1, 4, 0) == NULL &&
			      m.refused_cap == 1,
		      "models: the cap reached with every model drawn this frame: none made");
		check(zp_model_make(&m, 0x1300, 0x2300, 1, 4, 1) == NULL &&
			      m.refused_floor == 1,
		      "models: MEM2 under its floor: none made");
		zp_models_frame(&m);
		zp_models_frame(&m);
		check(zp_model_find(&m, 0x1100, 0x2100, 1) == b,
		      "models: found by the guest model's address (made the most recent, once a frame)");
		zp_models_frame(&m);
		zp_model_find(&m, 0x1100, 0x2100, 1); /* (b drawn this frame) */
		struct ZpModel *d = zp_model_make(&m, 0x1300, 0x2300, 1, 4, 0);

		check(d != NULL && m.evicted >= 1 &&
			      zp_model_find(&m, 0x1100, 0x2100, 1) == b,
		      "models: room made by giving up the least recently drawn, never the one drawn now");
		check(m.retire != NULL,
		      "models: the one given up is not freed at once (a parked guest thread may hold it)");
		zp_models_frame(&m);
		zp_models_frame(&m);
		check(m.retire == NULL, "models: freed two frames on");
		check(zp_model_find(&m, 0x1100, 0x9999, 1) == NULL,
		      "models: groups moved: no record for the model");
		struct ZpModel *b2 = zp_model_make(&m, 0x1100, 0x9999, 1, 2, 0);

		check(b2 == b && b2->groups == 0x9999 && b2->nsub == 2 &&
			      b2->cap_sub == 4 && m.remade == 1,
		      "models: made again in place: the pointer a parked thread holds stays good");
		struct ZpWay *w = zp_pair(b2, 1);

		w[0].slot = 7;
		w[1].slot = 8;
		*zp_mru(b2, 1) = 1;
		m.epoch++;
		zp_model_reset(&m, b2);
		check(w[0].slot == 0 && w[1].slot == 0 && *zp_mru(b2, 1) == 0 &&
			      b2->epoch == m.epoch,
		      "models: an older epoch of the read set's ids: every way void");
		const uint32_t bytes = m.bytes;

		zp_models_flush(&m);
		zp_models_frame(&m);
		zp_models_frame(&m);
		zp_models_frame(&m);
		check(m.count == 0 && m.bytes == 0 && m.retire == NULL &&
			      bytes > 0,
		      "models: flushed: all given up, all freed");
	}
	/*
	 * the records' slots through the store's drops: every handle that
	 * resolves names a record the store holds, the live slots are the
	 * records that have one, none left after a flush
	 */
	static struct Run r;
	struct {
		const char *what;
		int drop_frame;
		uint32_t cap;
		enum Scene s;
	} cases[] = { { "gxzone's entries dropped", 1, 512u << 10, S_SUN },
		      { "the cap 1400 B", -1, 1400, S_SUN },
		      { "a switch (the eye flipped)", -1, 512u << 10,
			S_EYEFLIP } };
	g_zp_test = 1;
	for (unsigned int i = 0; i < ARRAY_SIZE(cases); ++i) {
		char what[200];

		g_drop_frame = cases[i].drop_frame;
		g_cap = cases[i].cap;
		run_scene(cases[i].s, WAY_B, &r);
		printf("handles, %s: %u bound at the last frame's end, %u of them stale after the drop; dangling %u, live-slot mismatches %u, live %u of %u records, after a flush %u\n",
		       cases[i].what, r.zp_bound, r.zp_stale_after_drop,
		       r.zp_dangling, r.zp_live_mismatch, r.zp_live_end,
		       r.zp_count_end, r.zp_after_flush);
		snprintf(
			what, sizeof(what),
			"handles, %s: no handle names a record the store gave up, the slots are the records', none after a flush",
			cases[i].what);
		check(r.zp_bound > 0 && r.zp_dangling == 0 &&
			      r.zp_live_mismatch == 0 &&
			      r.zp_live_end == r.zp_count_end &&
			      r.zp_after_flush == 0,
		      what);
		if (cases[i].drop_frame >= 0)
			check(r.zp_stale_after_drop > 0,
			      "handles: the handles of the records gxzone's drop ended are stale at once");
	}
	g_drop_frame = -1;
	g_cap = 512u << 10;
	g_zp_test = 0;
	/*
	 * a list given up after the frame's draws called it (its entry dropped
	 * late in the frame): kept until GX retires the frame, not freed at
	 * once; the same with a stamp that says it was never called (a runtime
	 * that CALLs a list without stamping it)
	 */
	for (int clear = 0; clear < 4; ++clear) {
		g_clear_stamp = clear & 1;
		g_late_drop = 2;
		run_scene(S_SUN, clear >= 2 ? WAY_P : WAY_B, &r);
		printf("lists given up late in a frame%s%s: %u released, %u freed that frame, %u at the next; freed %u of %u in all\n",
		       clear & 1 ? " (stamp cleared)" : "",
		       clear >= 2 ? " (the runtime's hits)" : "", r.rel_late,
		       r.freed_same_frame, r.freed_after_present, r.freed_total,
		       r.released_total);
		if (clear >= 2)
			check(r.pkt.draws > 0,
			      "lists: the runtime drew the frame whose lists are given up late");
		check(r.rel_late > 0 && r.freed_same_frame == 0 &&
			      r.freed_after_present >= r.rel_late,
		      clear & 1 ?
			      "lists: given up late with no stamp: kept until the current frame is retired, then freed" :
			      "lists: given up late in a frame that called them: kept until the frame is retired, then freed");
	}
	g_clear_stamp = 0;
	g_late_drop = -1;
	/*
	 * (C5) a hit by handle makes the record the most recent once a frame:
	 * the order moves at the first and not after
	 */
	{
		static struct Zone4 z;

		zone4_init(&z, 1 << 20, 10);
		struct Z4Entry *e[3];

		for (int i = 0; i < 3; ++i) {
			e[i] = (struct Z4Entry *)calloc(1,
							sizeof(struct Z4Entry));
			e[i]->key = (uint64_t)i + 1;
			e[i]->bytes = 100;
			e[i]->frame = 0;
			e[i]->next = z.bucket[e[i]->key % Z4_BUCKETS];
			z.bucket[e[i]->key % Z4_BUCKETS] = e[i];
			zone4_front(&z, e[i]);
			z.count++;
			z.bytes += 100;
		}
		z.frame = 5;
		zone4_touch(&z, e[0]);
		check(z.lru_head == e[0] && e[0]->frame == 5,
		      "LRU: the first hit of a frame makes the record the most recent");
		zone4_touch(&z, e[1]);
		zone4_touch(&z, e[0]);
		check(z.lru_head == e[1] && e[0]->frame == 5 &&
			      e[1]->frame == 5,
		      "LRU: a second hit in the frame moves nothing");
		check(z.st.asked == 3 && z.st.hits == 3,
		      "LRU: the hits counted as lookups' are");
		z.zp = NULL;
		zone4_flush(&z);
	}
}

/*
 * the mutations: each found by the picture or GX's state, and by the dry check
 */
static void test_mutations(void)
{
	enum {
		/* (a key omission: the test's, not the device's) */
		BY_C = 1,
		BY_D = 2,
		KEY = 4
	};
	static const struct {
		uint32_t m, omit;
		enum Scene s;
		unsigned int by;
		const char *what;
	} mu[] = {
		{ 1u << 0, 0, S_TEXWRITE, BY_C | BY_D,
		  "a run's textures not touched" },
		{ 1u << 1, 0, S_UNLIT, BY_C | BY_D,
		  "a run's position matrix moved" },
		{ 1u << 2, 0, S_SUN, BY_C | BY_D,
		  "a run's normal matrix not made" },
		{ 1u << 3, 0, S_FOGROUND, BY_C | BY_D,
		  "the fog's planes not the draw's" },
		{ 1u << 4, 0, S_HALFMIX, BY_C,
		  "the light set not asked (any set taken)" },
		{ 1u << 5, 0, S_TEX2, BY_C | BY_D,
		  "a record's texture binds not replayed" },
		{ 1u << 6, 0, S_FOGROUND, BY_C | BY_D,
		  "a record's raster (fog among it) not replayed" },
		{ 1u << 7, 0, S_FOGCHURN, BY_C | BY_D,
		  "the draw's fog values, fog colour and texture factor not given" },
		{ 0, OMIT_AREF, S_AREF, BY_C | KEY,
		  "a key without the alpha reference" },
		{ 0, OMIT_CULL, S_MIRRORED, BY_C | KEY,
		  "a key without the cull mode" }
	};
	static uint8_t ref[WW * H * 4];
	static struct Run a, b, c, dd;
	char what[240];

	for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
		run_scene(mu[k].s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		wl_d3d8_z4_mutation = mu[k].m;
		g_key_omit = mu[k].omit;
		run_scene(mu[k].s, WAY_B, &b);
		const uint32_t px = frame_diff(ref);

		run_scene(mu[k].s, WAY_C, &c);
		run_scene(mu[k].s, WAY_D, &dd);
		wl_d3d8_z4_mutation = 0;
		g_key_omit = 0;
		const long td = trace_diff(&a.trace, &b.trace);

		printf("mutation, %s (%s): %u bytes of the picture differ, GX's state differs at primitive %ld (runs %llu); the dry check: compared %llu, different %llu (the first: %s); one in three: compared %llu, different %llu\n",
		       mu[k].what, SCENES[mu[k].s], px, td,
		       (unsigned long long)b.z4.runs,
		       (unsigned long long)c.z4.compared,
		       (unsigned long long)c.z4.different, c.z4.first,
		       (unsigned long long)dd.z4.compared,
		       (unsigned long long)dd.z4.different);
		snprintf(what, sizeof(what),
			 "the mutation, %s: the run's GX state not begin's",
			 mu[k].what);
		check(td >= 0, what);
		if (mu[k].by & BY_C) {
			snprintf(what, sizeof(what),
				 "the mutation, %s: found by the dry check",
				 mu[k].what);
			check(c.z4.different > 0, what);
		}
		if (mu[k].by & BY_D) {
			snprintf(
				what, sizeof(what),
				"the mutation, %s: found by the dry check of one hit in three",
				mu[k].what);
			check(dd.z4.different > 0, what);
		}
	}
}

/*
 * the packet runtime, every scene: B's records drawn by the runtime
 * (WlD3d8PktIn, gfx_gx_zpkt.h's zpkt_draw) in segments, the host's model of the
 * lists (the records' setters but the fog, REG2 as kept); P's picture and GX's
 * state at every primitive A's; the dry check (C8) every hit, from a full
 * reload and as the segment left GX in turn, its state against begin's of the
 * same draw, field by field. The segments: opened at a hit, closed by a miss,
 * another layer's write (the epoch: S_GXTOUCH, S_LOOKTOUCH's from within a
 * texture's lookup), another draw (S_OTHERDRAW: the device's own guard), the
 * eye mode's switch (another pass), the frame's end. CONT (the record GX holds
 * again) where a scene draws one entry's instances in turn (S_SAME)
 */
static void test_runtime(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, p, pd;
	char what[300];
	const uint64_t per_frame = INST * (1 + STRIPS);

	for (int si = 0; si < S_COUNT; ++si) {
		const enum Scene s = (enum Scene)si;

		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(s, WAY_P, &p);
		const uint32_t px = frame_diff(ref);

		run_scene(s, WAY_PD, &pd);
		const uint32_t pxd = frame_diff(ref);
		const long td = trace_diff_l(&a.trace, &p.trace),
			   tdd = trace_diff_l(&a.trace, &pd.trace);
		printf("runtime, %s: %u bytes differ (dry %u); state differs at %ld (dry %ld); drawn %llu, CONT %llu, segments %llu (exits: miss %llu, entry %llu, present %llu, moved %llu, pass %llu, refused %llu; the device's guard %llu; the direct layer's %llu); lists called %llu, loads: position %llu, light sets %llu, normal matrices %llu, fog %llu, REG2 %llu; instances %llu, classes %llu; refused: lights %llu, range %llu, texture %llu, no list %llu; the old path A %u P %u; dry: compared %u of %llu, different %u (first field %u), unread %u, full reloads %llu\n",
		       SCENES[s], px, pxd, td, tdd,
		       (unsigned long long)p.pkt.draws,
		       (unsigned long long)p.pkt.cont,
		       (unsigned long long)p.pkt.enters,
		       (unsigned long long)p.pkt.exits[WL_D3D8_PKT_EXIT_MISS],
		       (unsigned long long)p.pkt.exits[WL_D3D8_PKT_EXIT_ENTRY],
		       ull(p.pkt.exits[WL_D3D8_PKT_EXIT_PRESENT]),
		       (unsigned long long)p.pkt.exits[WL_D3D8_PKT_EXIT_MOVED],
		       (unsigned long long)p.pkt.exits[WL_D3D8_PKT_EXIT_PASS],
		       ull(p.pkt.exits[WL_D3D8_PKT_EXIT_REFUSED]),
		       (unsigned long long)p.pkt.guarded,
		       (unsigned long long)p.pkt_exits_gx,
		       (unsigned long long)p.pkt.lists_called,
		       (unsigned long long)p.pkt.pos_loads,
		       (unsigned long long)p.pkt.set_loads,
		       (unsigned long long)p.pkt.nrm_loads,
		       (unsigned long long)p.pkt.fog_loads,
		       (unsigned long long)p.pkt.reg2_loads,
		       (unsigned long long)p.pkt.inst_made,
		       (unsigned long long)p.pkt.class_made,
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_LIGHT],
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_RANGE],
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_TEXTURE],
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_NOLIST],
		       a.old_path, p.old_path, pd.dry.compared,
		       (unsigned long long)pd.pkt.dry, pd.dry.different,
		       pd.dry.first_field, pd.dry_unread,
		       (unsigned long long)pd.pkt.dry_reset);
		const uint32_t least = s == S_SAME     ? 500u :
				       s == S_FOGROUND ? 400u :
				       s == S_MIX      ? 1500u :
							 3000u;
		snprintf(
			what, sizeof(what),
			"runtime, %s: P's picture A's, byte for byte (and the dry check's)",
			SCENES[s]);
		check(a.lit > least && p.lit == a.lit && px == 0 && pxd == 0,
		      what);
		snprintf(
			what, sizeof(what),
			"runtime, %s: GX's state at every primitive A's (P, and the dry check's)",
			SCENES[s]);
		check(td < 0 && tdd < 0 && a.trace.prims > 0, what);
		snprintf(
			what, sizeof(what),
			"runtime, %s: the dry check compared every dry draw, none different",
			SCENES[s]);
		check(pd.dry.compared == pd.pkt.dry && pd.dry.different == 0 &&
			      pd.dry_unread == 0 &&
			      (s == S_LAMP || s == S_LAMPS || s == S_BRIGHT ||
			       pd.pkt.dry_reset > 0),
		      what);
		snprintf(what, sizeof(what),
			 "runtime, %s: the old path no more than A's",
			 SCENES[s]);
		check(p.old_path == a.old_path && pd.old_path == a.old_path,
		      what);
		snprintf(
			what, sizeof(what),
			"runtime, %s: every segment closed, the lazy word clear at every entry and exit",
			SCENES[s]);
		{
			uint64_t ex = 0;

			for (unsigned int k = 0; k < WL_D3D8_PKT_EXIT_COUNT;
			     ++k)
				ex += p.pkt.exits[k];
			check(ex == p.pkt.enters &&
				      p.pkt_exits_gx == p.pkt.enters &&
				      p.pkt.lazy_entry == 0 &&
				      p.pkt.lazy_exit == 0 &&
				      p.pkt.close_bits == 0,
			      what);
		}
		snprintf(what, sizeof(what),
			 "runtime, %s: the runtime drew where B's runs are",
			 SCENES[s]);
		switch (s) {
		case S_LAMP:
		case S_LAMPS:
		case S_BRIGHT:
			check(p.pkt.draws == 0, what);
			break;
		/*
		 * (the stages with none bound not kept: the textured half
		 * alone)
		 */
		case S_NONE:
			check(p.pkt.draws >= per_frame * FRAMES / 2 -
						      (1 + STRIPS) &&
				      p.pkt.draws <= per_frame * FRAMES / 2,
			      what);
			break;
		/*
		 * (each frame's first draw finds the set unknown: refused,
		 * captured again, the frame's other draws hit)
		 */
		case S_TURN:
			check(p.pkt.draws >= per_frame * FRAMES -
						      2 * (1 + STRIPS) -
						      FRAMES &&
				      p.pkt.refused[WL_D3D8_PKT_LIGHT] >=
					      FRAMES - 1,
			      what);
			break;
		case S_HALF:
		case S_HALFMIX:
		case S_HALFCLAMP:
			check(p.pkt.draws >= per_frame / 2, what);
			break;
		case S_TEXWRITE:
			check(p.pkt.draws > 100 &&
				      p.pkt.refused[WL_D3D8_PKT_TEXTURE] >=
					      FRAMES - 1,
			      what);
			break;
		case S_EYEFLIP:
			check(p.pkt.draws > 60 &&
				      exits_of(p.pkt.exits,
					       WL_D3D8_PKT_EXIT_PASS,
					       WL_D3D8_PKT_EXIT_MISS) >= 2,
			      what);
			break;
		/*
		 * (every way a segment ends, CONT, both z bias classes of an
		 * instance, every load skipped and made)
		 */
		case S_MIX:
			check(p.pkt.draws >= per_frame && p.pkt.cont > 0 &&
				      p.pkt.exits[WL_D3D8_PKT_EXIT_MOVED] > 0 &&
				      p.pkt.guarded > 0 &&
				      p.pkt.exits[WL_D3D8_PKT_EXIT_PASS] > 0 &&
				      p.pkt.class_made > p.pkt.inst_made &&
				      p.pkt.set_loads > 0 &&
				      p.pkt.fog_loads > 0 &&
				      p.pkt.reg2_loads > 0 &&
				      p.pkt.pos_loads < p.pkt.draws,
			      what);
			break;
		default:
			check(p.pkt.draws >=
				      per_frame * FRAMES - 2 * (1 + STRIPS) * 2,
			      what);
			break;
		}
		if (s == S_GXTOUCH || s == S_LOOKTOUCH) {
			snprintf(
				what, sizeof(what),
				"runtime, %s: another layer's write closed the segment (the epoch)",
				SCENES[s]);
			check(p.pkt.exits[WL_D3D8_PKT_EXIT_MOVED] >= FRAMES,
			      what);
		}
		if (s == S_OTHERDRAW) {
			snprintf(
				what, sizeof(what),
				"runtime, %s: another draw closed the segment (the device's guard)",
				SCENES[s]);
			check(p.pkt.guarded >= FRAMES * 2, what);
		}
		if (s == S_SAME) {
			snprintf(
				what, sizeof(what),
				"runtime, %s: one entry's instances in turn: CONT, the lists not called again",
				SCENES[s]);
			check(p.pkt.cont > 0 &&
				      p.pkt.lists_called + p.pkt.cont ==
					      p.pkt.draws,
			      what);
		}
		if (s == S_UNLIT || s == S_SUN) {
			/*
			 * (the instance's matrices once an instance: ten
			 * submeshes an instance, one position load each)
			 */
			snprintf(
				what, sizeof(what),
				"runtime, %s: the position matrix loaded once an instance (and segment)",
				SCENES[s]);
			check(p.pkt.pos_loads <=
					      p.pkt.inst_made + p.pkt.enters &&
				      p.pkt.pos_loads < p.pkt.draws / 2,
			      what);
		}
	}
}

/*
 * the runtime's mutations (wl_d3d8_pkt_mutation), each found by the picture or
 * GX's state against begin's, and by the dry check where it sees it: the skip
 * logic C8 asks to be proven
 */
static void test_runtime_mutations(void)
{
	static const struct {
		uint32_t m;
		enum Scene s;
		int dry; /* (the dry check finds it too) */
		const char *what;
	} mu[] = {
		{ 1u << 0, S_TEX2, 1,
		  "the record's lists not called when another record is drawn (CONT always)" },
		{ 1u << 1, S_UNLIT, 1,
		  "the position matrix not loaded at another instance" },
		{ 1u << 2, S_SUN, 1,
		  "the light set and normal matrix not loaded at another instance" },
		{ 1u << 3, S_FOGCHURN, 1,
		  "the fog not loaded when its values moved" },
		{ 1u << 4, S_FOGCHURN, 1,
		  "the texture factor not loaded when it moved" },
		{ 1u << 5, S_FOGROUND, 1,
		  "the projection loaded once a segment, a pass's, not the instance's (C2)" }
	};
	static uint8_t ref[WW * H * 4];
	static struct Run a, p, pd;
	char what[300];

	for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
		run_scene(mu[k].s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		wl_d3d8_pkt_mutation = mu[k].m;
		run_scene(mu[k].s, WAY_P, &p);
		const uint32_t px = frame_diff(ref);

		run_scene(mu[k].s, WAY_PD, &pd);
		wl_d3d8_pkt_mutation = 0;
		const long td = trace_diff_l(&a.trace, &p.trace);

		printf("runtime mutation, %s (%s): %u bytes of the picture differ, GX's state differs at primitive %ld; the dry check: compared %u, different %u (the first field %u)\n",
		       mu[k].what, SCENES[mu[k].s], px, td, pd.dry.compared,
		       pd.dry.different, pd.dry.first_field);
		snprintf(
			what, sizeof(what),
			"the runtime's mutation, %s: GX's state or the picture not begin's",
			mu[k].what);
		check(td >= 0 || px != 0, what);
		if (mu[k].dry) {
			snprintf(
				what, sizeof(what),
				"the runtime's mutation, %s: found by the dry check",
				mu[k].what);
			check(pd.dry.different > 0, what);
		}
	}
}

/*
 * the misses made hits, each under its zpktx bit, drawn by the runtime (P) and
 * with its dry check one hit in four (PD) against begin's (A): the lamps (1: a
 * point light's choice made at the run from the instance's world and the
 * entry's box, kept by the entry and the world while the camera is still),
 * brightvtx's half by the vertices (1), a stage read with none bound (2), the
 * camera turning (8: the light set made at the run instead of refused); all of
 * them on a random sequence and over the sun past 1. zone4's own run with the
 * bits (2 its run takes the record; 1 it never does, the old path draws it).
 * The mutations: an instance's set found without its world, a set made without
 * the draw's lights given; the lever off between two frames (the records kept,
 * refused at their runs); a stage with none bound that the draw binds
 */
static void test_slice3_in(void);
static void test_slice3_fast(void);
static void test_slice3(void)
{
	/*
	 * (the review) in the desktop's lighting and in the Wii's (brightvtx on
	 * in every scene: the half by the vertices where the range's bound
	 * refuses it, as the console draws)
	 */
	for (g_bv_wii = 0; g_bv_wii < 2; ++g_bv_wii) {
		if (g_bv_wii)
			printf(", brightvtx on in every scene (the Wii's default):\n");
		test_slice3_in();
		test_slice3_fast();
	}
	g_bv_wii = 0;
}

/*
 * the device's half of the lever: an instance's light set found by the sets'
 * index and made in one light step (light.c d3d8_ff_lamp: begin's step and
 * d3d8_ff_known's in one). Every scene drawn by the runtime with it (P)
 * and with its dry check one hit in four (PD) against begin's (A): the pictures
 * byte for byte, GX's state at every primitive, every dry draw none different,
 * and at each dry draw every instance's set (found or made the fast way)
 * compared with the one begin's step then d3d8_ff_known's make on the same
 * state, field by field, none different; the sets kept as without the lever.
 * The mutations, found by the dry check's compare of the sets (and the picture
 * or state where they show): the one step without colour 0's range (bit 8); an
 * instance's set found without its world (bit 7, through the index)
 */
static void test_slice3_fast(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, p, pd, q;
	char what[300];
	static const struct {
		enum Scene s;
		uint32_t ext;
	} sc[] = { { S_LAMP, 1u },    { S_LAMPS, 1u },	{ S_BRIGHT, 1u },
		   { S_LAMPS, 11u },  { S_MIX, 11u },	{ S_HALFMIX, 9u },
		   { S_EYEFLIP, 9u }, { S_LAMPS, 15u }, { S_BRIGHT, 15u },
		   { S_LAMP, 15u },   { S_SUN, 11u } };
	for (unsigned int k = 0; k < ARRAY_SIZE(sc); ++k) {
		const enum Scene s = sc[k].s;

		g_ext = 0;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		g_ext = sc[k].ext;
		/* (the lever off: the sets as kept and made before it) */
		run_scene(s, WAY_P, &q);
		wl_d3d8_pkt_fast(1u);
		run_scene(s, WAY_P, &p);
		const uint32_t px = frame_diff(ref);

		run_scene(s, WAY_PD, &pd);
		const uint32_t pxd = frame_diff(ref);

		wl_d3d8_pkt_fast(0u);
		g_ext = 0;
		const long td = trace_diff_l(&a.trace, &p.trace),
			   tdd = trace_diff_l(&a.trace, &pd.trace);
		printf("zpktfast, %s, zpktx %u%s: %u bytes differ (dry %u); state differs at %ld (dry %ld); an instance's set drawn %llu, kept %llu, made %llu (in one step %llu; without the lever: drawn %llu, kept %llu, made %llu); dry: compared %u of %llu, different %u; the sets compared with begin's step %llu, different %llu\n",
		       SCENES[s], sc[k].ext, g_bv_wii ? ", brightvtx" : "", px,
		       pxd, td, tdd, (unsigned long long)p.pkt.ilit_draws,
		       (unsigned long long)p.pkt.iset_kept,
		       (unsigned long long)p.pkt.iset_made,
		       (unsigned long long)p.pkt.fast_made,
		       (unsigned long long)q.pkt.ilit_draws,
		       (unsigned long long)q.pkt.iset_kept,
		       (unsigned long long)q.pkt.iset_made, pd.dry.compared,
		       (unsigned long long)pd.pkt.dry, pd.dry.different,
		       (unsigned long long)pd.pkt.fast_dry,
		       (unsigned long long)pd.pkt.fast_dry_different);
		snprintf(
			what, sizeof(what),
			"zpktfast, %s, zpktx %u: P's picture and GX's state at every primitive A's (and the dry check's)",
			SCENES[s], sc[k].ext);
		check(px == 0 && pxd == 0 && td < 0 && tdd < 0 &&
			      a.trace.prims > 0 && p.lit == a.lit,
		      what);
		snprintf(
			what, sizeof(what),
			"zpktfast, %s, zpktx %u: the dry check compared every dry draw, none different",
			SCENES[s], sc[k].ext);
		check(pd.dry.compared == pd.pkt.dry && pd.dry.different == 0 &&
			      pd.dry_unread == 0,
		      what);
		snprintf(
			what, sizeof(what),
			"zpktfast, %s, zpktx %u: the instances' sets as without the lever (drawn, kept, made); each made in one step; at the dry draws every set compared with begin's step, none different",
			SCENES[s], sc[k].ext);
		check(p.pkt.ilit_draws == q.pkt.ilit_draws &&
			      p.pkt.iset_kept == q.pkt.iset_kept &&
			      p.pkt.iset_made == q.pkt.iset_made &&
			      p.pkt.fast_made == p.pkt.iset_made &&
			      q.pkt.fast_made == 0 &&
			      pd.pkt.fast_dry_different == 0 &&
			      (pd.pkt.fast_dry > 0) == (pd.pkt.ilit_draws > 0 &&
							pd.pkt.dry > 0) &&
			      p.old_path == a.old_path,
		      what);
		if (s == S_LAMPS && (sc[k].ext & 1u)) {
			snprintf(
				what, sizeof(what),
				"zpktfast, %s, zpktx %u: the still camera's sets kept by the index",
				SCENES[s], sc[k].ext);
			check(p.pkt.iset_kept > 0 &&
				      p.pkt.iset_made < p.pkt.ilit_draws,
			      what);
		}
	}
	/*
	 * the mutations, under the lever, each found by the dry check's compare
	 * of the sets (every hit a dry draw)
	 */
	{
		static const struct {
			enum Scene s;
			uint32_t ext, mut;
			const char *what;
		} mu[] = {
			{ S_LAMPS, 1u, 1u << 8,
			  "the one light step without colour 0's range" },
			{ S_BRIGHT, 1u, 1u << 8,
			  "the one light step without colour 0's range (the half by the vertices)" },
			{ S_LAMPS, 1u, 1u << 7,
			  "an instance's set found by the index without its world (another instance's choice)" }
		};
		for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
			g_ext = 0;
			run_scene(mu[k].s, WAY_A, &a);
			memcpy(ref, g_frame, sizeof(ref));
			g_ext = mu[k].ext;
			wl_d3d8_pkt_mutation = mu[k].mut;
			wl_d3d8_pkt_fast(1u);
			run_scene(mu[k].s, WAY_P, &p);
			const uint32_t px = frame_diff(ref);

			g_pd_every = 1;
			run_scene(mu[k].s, WAY_PD, &pd);
			g_pd_every = 4;
			wl_d3d8_pkt_fast(0u);
			g_ext = 0;
			wl_d3d8_pkt_mutation = 0;
			const long td = trace_diff_l(&a.trace, &p.trace);

			printf("zpktfast's mutation, %s (%s%s): %u bytes differ, state differs at %ld; the sets compared with begin's step %llu, different %llu; the dry check %u of %u different, %u unread\n",
			       mu[k].what, SCENES[mu[k].s],
			       g_bv_wii ? ", brightvtx" : "", px, td,
			       (unsigned long long)pd.pkt.fast_dry,
			       (unsigned long long)pd.pkt.fast_dry_different,
			       pd.dry.different, pd.dry.compared,
			       pd.dry_unread);
			snprintf(
				what, sizeof(what),
				"zpktfast's mutation, %s: found by the dry check",
				mu[k].what);
			check(pd.pkt.fast_dry_different > 0 ||
				      pd.dry.different + pd.dry_unread > 0,
			      what);
		}
	}
}
static void test_slice3_in(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, p, pd, b, c;
	char what[300];
	const uint64_t per_frame = INST * (1 + STRIPS);
	static const struct {
		enum Scene s;
		uint32_t ext;
	} sc[] = { { S_LAMP, 1u },    { S_LAMPS, 1u },	 { S_BRIGHT, 1u },
		   { S_NONE, 2u },    { S_TURN, 8u },	 { S_LAMPS, 11u },
		   { S_MIX, 11u },    { S_SUN, 11u },	 { S_HALFMIX, 9u },
		   { S_EYEFLIP, 9u }, { S_LAMPS, 4u },	 { S_BRIGHT, 4u },
		   { S_LAMPS, 15u },  { S_BRIGHT, 15u }, { S_LAMP, 15u } };
	for (unsigned int k = 0; k < ARRAY_SIZE(sc); ++k) {
		const enum Scene s = sc[k].s;

		g_ext = 0;
		run_scene(s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		g_ext = sc[k].ext;
		run_scene(s, WAY_P, &p);
		const uint32_t px = frame_diff(ref);

		run_scene(s, WAY_PD, &pd);
		const uint32_t pxd = frame_diff(ref);

		g_ext = 0;
		const long td = trace_diff_l(&a.trace, &p.trace),
			   tdd = trace_diff_l(&a.trace, &pd.trace);
		printf(", %s, zpktx %u: %u bytes differ (dry %u); state differs at %ld (dry %ld); drawn %llu (an instance's set %llu, none bound %llu); the instances' sets kept %llu, made %llu (given up %llu); the table's sets made %llu; refused: lights %llu, made not the record's %llu, kind off %llu; not given %llu; segments %llu; the old path A %u P %u; dry: compared %u of %llu, different %u (first field %u), unread %u\n",
		       SCENES[s], sc[k].ext, px, pxd, td, tdd,
		       (unsigned long long)p.pkt.draws,
		       (unsigned long long)p.pkt.ilit_draws,
		       (unsigned long long)p.pkt.nonebound_draws,
		       (unsigned long long)p.pkt.iset_kept,
		       (unsigned long long)p.pkt.iset_made,
		       (unsigned long long)p.pkt.iset_evicted,
		       (unsigned long long)p.pkt.set_made,
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_LIGHT],
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_MADE],
		       (unsigned long long)p.pkt.refused[WL_D3D8_PKT_EXT],
		       (unsigned long long)p.pkt.not_given,
		       (unsigned long long)p.pkt.enters, a.old_path, p.old_path,
		       pd.dry.compared, (unsigned long long)pd.pkt.dry,
		       pd.dry.different, pd.dry.first_field, pd.dry_unread);
		if (sc[k].ext & 4u)
			printf("  the processor's colours kept: hits %llu (%llu vertices), made %llu (%llu), given up %llu, refused %llu; dry: %llu lit again, %llu different\n",
			       (unsigned long long)p.lk.hits,
			       (unsigned long long)p.lk.hit_vertices,
			       (unsigned long long)p.lk.made,
			       (unsigned long long)p.lk.made_vertices,
			       (unsigned long long)p.lk.evicted,
			       (unsigned long long)p.lk.refused,
			       (unsigned long long)pd.lk.dry,
			       (unsigned long long)pd.lk.dry_different);
		snprintf(
			what, sizeof(what),
			", %s, zpktx %u: P's picture A's, byte for byte (and the dry check's)",
			SCENES[s], sc[k].ext);
		check(a.lit > 400u && p.lit == a.lit && px == 0 && pxd == 0,
		      what);
		snprintf(
			what, sizeof(what),
			", %s, zpktx %u: GX's state at every primitive A's (P, and the dry check's)",
			SCENES[s], sc[k].ext);
		check(td < 0 && tdd < 0 && a.trace.prims > 0, what);
		snprintf(
			what, sizeof(what),
			", %s, zpktx %u: the dry check compared every dry draw, none different",
			SCENES[s], sc[k].ext);
		check(pd.dry.compared == pd.pkt.dry &&
			      (pd.pkt.dry > 0 || !(sc[k].ext & 11u)) &&
			      pd.dry.different == 0 && pd.dry_unread == 0,
		      what);
		snprintf(
			what, sizeof(what),
			", %s, zpktx %u: the old path A's; every segment closed, the lazy word clear",
			SCENES[s], sc[k].ext);
		{
			uint64_t ex = 0;

			for (unsigned int e = 0; e < WL_D3D8_PKT_EXIT_COUNT;
			     ++e)
				ex += p.pkt.exits[e];
			check(p.old_path == a.old_path &&
				      pd.old_path == a.old_path &&
				      ex == p.pkt.enters &&
				      p.pkt.lazy_entry == 0 &&
				      p.pkt.lazy_exit == 0 &&
				      p.pkt.close_bits == 0 &&
				      p.pkt.not_given == 0,
			      what);
		}
		if (sc[k].ext & 4u) {
			/*
			 * (the processor's draws of a still camera: their
			 * colours kept from the second frame; the dry check's
			 * hits lit again, the same)
			 */
			snprintf(
				what, sizeof(what),
				", %s, zpktx %u: the processor's colours kept, the dry check's none different",
				SCENES[s], sc[k].ext);
			check(s == S_LAMP ? p.lk.made == 0 :
					    (p.lk.hits > 0 && pd.lk.dry > 0 &&
					     pd.lk.dry_different == 0 &&
					     pd.lk.hits == 0),
			      what);
		}
		snprintf(what, sizeof(what),
			 ", %s, zpktx %u: the misses made hits", SCENES[s],
			 sc[k].ext);
		switch (s) {
		/*
		 * (every lamp draw after its capture, its set made at each run:
		 * the worlds turn every frame)
		 */
		case S_LAMP:
			check(p.pkt.ilit_draws >= per_frame * (FRAMES - 1) &&
				      p.pkt.iset_made >= p.pkt.ilit_draws,
			      what);
			break;
		/*
		 * (the GX-lit lamp draws after their capture; the camera still:
		 * the sets made at the second frame kept at the third)
		 */
		case S_LAMPS:
			check(!(sc[k].ext & 1u) ||
				      (p.pkt.ilit_draws >=
					       (per_frame -
						a.old_path / FRAMES) *
							       (FRAMES - 1) -
						       2 &&
				       p.pkt.iset_kept > 0 &&
				       p.pkt.iset_made < p.pkt.ilit_draws),
			      what);
			break;
		/*
		 * (the strips at half by their vertices, captured at the second
		 * frame, hits at the third)
		 */
		case S_BRIGHT:
			check(!(sc[k].ext & 1u) ||
				      (p.pkt.ilit_draws > 0 &&
				       p.pkt.ilit_draws + p.old_path +
						       per_frame >=
					       per_frame * FRAMES - 2),
			      what);
			break;
		/*
		 * (the draws with none bound kept: hits from the second frame)
		 */
		case S_NONE:
			check(p.pkt.nonebound_draws >=
					      per_frame * (FRAMES - 1) / 2 &&
				      p.pkt.draws >= per_frame * (FRAMES - 1),
			      what);
			break;
		/*
		 * (every frame's sets made at the run: no refusal for the
		 * lights)
		 */
		case S_TURN:
			check(p.pkt.set_made >= FRAMES - 1 &&
				      p.pkt.refused[WL_D3D8_PKT_LIGHT] == 0 &&
				      p.pkt.draws >= per_frame * (FRAMES - 1),
			      what);
			break;
		default:
			check(p.pkt.draws > 0, what);
			break;
		}
	}
	/*
	 * zone4's own run with the bits: a record with none bound run there
	 * (the stage's touch left out); an instance's set never (the old path)
	 */
	{
		static const struct {
			enum Scene s;
			uint32_t ext;
		} zs[] = { { S_NONE, 2u }, { S_LAMPS, 1u }, { S_LAMP, 3u } };
		for (unsigned int k = 0; k < ARRAY_SIZE(zs); ++k) {
			g_ext = 0;
			run_scene(zs[k].s, WAY_A, &a);
			memcpy(ref, g_frame, sizeof(ref));
			g_ext = zs[k].ext;
			run_scene(zs[k].s, WAY_B, &b);
			const uint32_t px = frame_diff(ref);

			run_scene(zs[k].s, WAY_C, &c);
			const uint32_t pxc = frame_diff(ref);

			g_ext = 0;
			const long td = trace_diff(&a.trace, &b.trace),
				   tdc = trace_diff(&a.trace, &c.trace);
			printf(", zone4's own run, %s, zpktx %u: %u bytes differ (C %u), state at %ld (C %ld); runs %llu, records %u, refused as 's kind %llu; the old path A %u B %u; dry: compared %llu of %llu runs, different %llu%s%s\n",
			       SCENES[zs[k].s], zs[k].ext, px, pxc, td, tdc,
			       (unsigned long long)b.z4.runs, b.records,
			       ull(b.dev.refused[WL_D3D8_Z4_EXT]), a.old_path,
			       b.old_path, (unsigned long long)c.z4.compared,
			       (unsigned long long)c.z4.runs,
			       (unsigned long long)c.z4.different,
			       c.z4.first[0] ? ", the first: " : "",
			       c.z4.first);
			snprintf(
				what, sizeof(what),
				", zone4's own run, %s, zpktx %u: B's and C's pictures and state A's, the dry check none different",
				SCENES[zs[k].s], zs[k].ext);
			check(px == 0 && pxc == 0 && td < 0 && tdc < 0 &&
				      c.z4.compared == c.z4.runs &&
				      c.z4.different == 0 &&
				      b.old_path == a.old_path,
			      what);
			snprintf(
				what, sizeof(what),
				", zone4's own run, %s, zpktx %u: its runs where they should be",
				SCENES[zs[k].s], zs[k].ext);
			check(zs[k].s == S_NONE ?
				      b.z4.runs >= per_frame * (FRAMES - 1) :
				      b.z4.runs == 0 && b.records > 0 &&
					      b.dev.refused[WL_D3D8_Z4_EXT] > 0,
			      what);
		}
	}
	/* the mutations and the lever's switch */
	{
		static const struct {
			enum Scene s;
			uint32_t ext, mut;
			int stale, off_at, bound;
			const char *what;
		} mu[] = {
			{ S_LAMPS, 1u, 1u << 7, 0, -1, 0,
			  "an instance's set found without its world (another instance's choice)" },
			{ S_BRIGHT, 4u, 1u << 31, 0, -1, 0,
			  "the processor's colours kept without the world-view in their key" },
			{ S_TURN, 8u, 0u, 1, -1, 0,
			  "a set made at the run without the draw's lights given (the device's as the last draw left them)" },
			{ S_LAMPS, 3u, 0u, 0, 2, 0,
			  "the lever off at the third frame (the records kept, refused at their runs)" },
			{ S_NONE, 2u, 0u, 0, -1, 1,
			  "stage 0 bound where the record has none (the caller's check)" }
		};
		for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
			g_ext = 0;
			run_scene(mu[k].s, WAY_A, &a);
			memcpy(ref, g_frame, sizeof(ref));
			g_ext = mu[k].ext;
			wl_d3d8_pkt_mutation = mu[k].mut & 0x7FFFFFFFu;
			g_give_stale = mu[k].stale;
			g_ext_off_at = mu[k].off_at;
			/*
			 * (the kept colours' mutation: bit 31 of the table's)
			 */
			wl_d3d8_litkeep_mutation = mu[k].mut >> 31;
			g_bound_now = mu[k].bound ? 1u : 0u;
			run_scene(mu[k].s, WAY_P, &p);
			const uint32_t px = frame_diff(ref);
			/*
			 * (every hit a dry draw: the one where another
			 * instance's set is taken among them)
			 */
			g_pd_every = 1;
			run_scene(mu[k].s, WAY_PD, &pd);
			g_pd_every = 4;
			g_ext = 0;
			wl_d3d8_pkt_mutation = 0;
			g_give_stale = 0;
			g_ext_off_at = -1;
			g_bound_now = 0;
			wl_d3d8_litkeep_mutation = 0;
			const long td = trace_diff_l(&a.trace, &p.trace);

			printf(", %s (%s): %u bytes differ, state differs at %ld; drawn %llu (an instance's set %llu, none bound %llu), refused as the kind off %llu, for the texture %llu; the dry check: %u of %u different, %u begin refused (the processor's)\n",
			       mu[k].what, SCENES[mu[k].s], px, td,
			       (unsigned long long)p.pkt.draws,
			       (unsigned long long)p.pkt.ilit_draws,
			       (unsigned long long)p.pkt.nonebound_draws,
			       (unsigned long long)
				       p.pkt.refused[WL_D3D8_PKT_EXT],
			       (unsigned long long)
				       p.pkt.refused[WL_D3D8_PKT_TEXTURE],
			       pd.dry.different, pd.dry.compared,
			       pd.dry_unread);
			if (mu[k].off_at >= 0) {
				snprintf(
					what, sizeof(what),
					", %s: the pictures and state A's, the kind refused after the switch",
					mu[k].what);
				check(px == 0 && td < 0 &&
					      p.pkt.refused[WL_D3D8_PKT_EXT] >
						      0 &&
					      pd.dry.different == 0,
				      what);
			} else if (mu[k].bound) {
				snprintf(
					what, sizeof(what),
					", %s: refused (the whole path), the pictures and state A's",
					mu[k].what);
				check(px == 0 && td < 0 &&
					      p.pkt.nonebound_draws == 0 &&
					      p.pkt.draws > 0 &&
					      pd.dry.different == 0,
				      what);
			} else {
				/*
				 * (the dry check's draw the runtime took and
				 * begin refused, the processor's: its state not
				 * read, a difference all the same)
				 */
				snprintf(
					what, sizeof(what),
					"'s mutation, %s: found by the picture or state and by the dry check",
					mu[k].what);
				check((td >= 0 || px != 0) &&
					      (pd.dry.different +
							       pd.dry_unread >
						       0 ||
					       pd.lk.dry_different > 0),
				      what);
			}
		}
	}
}

/*
 * the skip logic over random sequences (S_MIX, C8): several seeds, the dry
 * check one hit in 2, 3, 4 and 5 (from a full reload and as the segment left GX
 * in turn), P's and the dry boots' pictures and GX's state at every primitive
 * A's; and each of the runtime's mutations found there by the picture or the
 * state and by the dry check
 */
static void test_runtime_mix(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, p, pd;
	char what[300];
	static const uint32_t seeds[] = { 0u,	   0x1234u,   0xBEEFu,
					  0x5EEDu, 0xC0FFEEu, 0x77u };
	static const uint32_t every[] = { 2u, 3u, 4u, 5u };
	uint32_t bad = 0, runs = 0, compared = 0, cont = 0, classes = 0,
		 insts = 0;
	for (unsigned int k = 0; k < ARRAY_SIZE(seeds); ++k) {
		g_mix_seed = seeds[k];
		run_scene(S_MIX, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		run_scene(S_MIX, WAY_P, &p);
		const uint32_t px = frame_diff(ref);
		const long td = trace_diff_l(&a.trace, &p.trace);
		int ok = a.lit > 800u && p.lit == a.lit && px == 0 && td < 0 &&
			 p.old_path == a.old_path && p.pkt.lazy_entry == 0 &&
			 p.pkt.lazy_exit == 0;
		if (!ok)
			printf("  (S_MIX seed %x: lit A %u P %u, lazy bits at entries %llu, exits %llu)\n",
			       seeds[k], a.lit, p.lit,
			       (unsigned long long)p.pkt.lazy_entry,
			       (unsigned long long)p.pkt.lazy_exit);
		cont += (uint32_t)p.pkt.cont;
		classes += (uint32_t)p.pkt.class_made;
		insts += (uint32_t)p.pkt.inst_made;
		for (unsigned int e = 0; e < ARRAY_SIZE(every); ++e) {
			g_pd_every = every[e];
			run_scene(S_MIX, WAY_PD, &pd);
			const uint32_t pxd = frame_diff(ref);
			const long tdd = trace_diff_l(&a.trace, &pd.trace);
			const int dok = pxd == 0 && tdd < 0 &&
					pd.dry.compared == pd.pkt.dry &&
					pd.dry.different == 0 &&
					pd.dry_unread == 0 &&
					pd.pkt.dry_reset > 0 &&
					pd.pkt.dry > pd.pkt.dry_reset;
			if (!dok)
				printf("  (S_MIX seed %x, the dry check one hit in %u: %u bytes differ, state at %ld, compared %u of %llu, different %u, unread %u, full reloads %llu)\n",
				       seeds[k], every[e], pxd, tdd,
				       pd.dry.compared,
				       (unsigned long long)pd.pkt.dry,
				       pd.dry.different, pd.dry_unread,
				       (unsigned long long)pd.pkt.dry_reset);
			ok = ok && dok;
			compared += pd.dry.compared;
			if (pd.dry.different)
				printf("  (S_MIX seed %x, the dry check one hit in %u: %u of %u different, the first field %u)\n",
				       seeds[k], every[e], pd.dry.different,
				       pd.dry.compared, pd.dry.first_field);
			++runs;
		}
		g_pd_every = 4;
		bad += !ok;
		if (!ok)
			printf("  (S_MIX seed %x: %u bytes differ, state differs at %ld; the old path A %u P %u)\n",
			       seeds[k], px, td, a.old_path, p.old_path);
	}
	printf("runtime, random sequences: %u seeds, %u dry boots, %u dry draws compared; CONT %u, classes %u over %u instances; %u seeds not A's\n",
	       (unsigned int)(ARRAY_SIZE(seeds)), runs, compared, cont, classes,
	       insts, bad);
	check(bad == 0 && compared > 0 && cont > 0 && classes > insts,
	      "runtime, random sequences: every seed's picture and state A's, every dry draw compared, none different");
	/* the mutations, each found on a random sequence */
	g_mix_seed = seeds[1];
	run_scene(S_MIX, WAY_A, &a);
	memcpy(ref, g_frame, sizeof(ref));
	for (unsigned int m = 0; m < 6; ++m) {
		wl_d3d8_pkt_mutation = 1u << m;
		run_scene(S_MIX, WAY_P, &p);
		const uint32_t px = frame_diff(ref);

		g_pd_every = 2;
		run_scene(S_MIX, WAY_PD, &pd);
		g_pd_every = 4;
		wl_d3d8_pkt_mutation = 0;
		const long td = trace_diff_l(&a.trace, &p.trace);

		printf("runtime mutation %u on a random sequence: %u bytes differ, state differs at %ld; the dry check: %u of %u different\n",
		       m, px, td, pd.dry.different, pd.dry.compared);
		snprintf(
			what, sizeof(what),
			"runtime mutation %u on a random sequence: found by the picture or state, and by the dry check",
			m);
		check((td >= 0 || px != 0) && pd.dry.different > 0, what);
	}
	g_mix_seed = 0;
}

/*
 * the store of program and map lists: one list for the same bytes (the records
 * naming it counted), none over the cap; a list given up waits for GX to retire
 * the later of the frame that last called it and the frame it was given up in,
 * not freed before, freed after
 */
static void test_store(void)
{
	/*
	 * (the review) the 2-second lines with FFXI_GX_ZPKT_LOG alone: the
	 * console check's dry boot sets it and no other _LOG
	 */
	check(zpkt_lines_due(0, 0, 1) && zpkt_lines_due(1, 0, 0) &&
		      zpkt_lines_due(0, 1, 0) && !zpkt_lines_due(0, 0, 0),
	      "the [zpkt] line due with FFXI_GX_ZPKT_LOG alone (and the zone4 lines' own switches as before)");
	WlPktStore st;
	uint8_t a[64], b[64];

	memset(a, 0x61, sizeof(a));
	memset(b, 0x62, sizeof(b));
	wl_pkt_store_init(&st, 4096);
	WlPktList *l1 = wl_pkt_list_intern(&st, a, 64, 0);
	WlPktList *l2 = wl_pkt_list_intern(&st, a, 64, 0);
	WlPktList *l3 = wl_pkt_list_intern(&st, b, 64, 1);
	WlPktList *l4 = wl_pkt_list_intern(&st, a, 64, 1);

	check(l1 && l1 == l2 && l1->refs == 2 && l3 && l3 != l1 && l4 &&
		      l4 != l1 && ((uintptr_t)l1->data & 31u) == 0,
	      "the store: the same bytes one list (its records counted), another kind or bytes another");
	WlPktStoreStats ps;

	wl_pkt_store_stats(&st, &ps);
	check(ps.made[0] == 1 && ps.shared[0] == 1 && ps.made[1] == 2 &&
		      ps.lists[0] == 1 && ps.lists[1] == 2 && ps.bytes[0] == 64,
	      "the store's counts");
	uint8_t big[4096];

	memset(big, 7, sizeof(big));
	check(wl_pkt_list_intern(&st, big, sizeof(big), 0) == NULL,
	      "the store: a list over the cap not made");
	check(wl_pkt_list_intern(&st, a, 48, 0) == NULL,
	      "the store: a list not a multiple of 32 refused");
	/*
	 * (C1) a list called in this frame, given up in it: waits for the
	 * frame's retirement
	 */
	const uint32_t now = wl_gx_frame_index();

	wl_pkt_list_stamp(l3, now);
	wl_pkt_list_unref(&st, l1, now);
	check(l1->refs == 1,
	      "the store: a list still named by a record is kept");
	wl_pkt_list_unref(&st, l1, now);
	wl_pkt_list_unref(&st, l3, now);
	wl_pkt_store_drain(&st, false);
	wl_pkt_store_stats(&st, &ps);
	check(ps.retiring == 2 && ps.freed == 0 &&
			      wl_pkt_list_intern(&st, b, 64, 1) != l3 ?
		      1 :
		      ps.retiring == 2,
	      "the store: lists given up in the frame that called them not freed in it");
	wl_pkt_store_drain(&st, true);
	wl_pkt_store_stats(&st, &ps);
	check(ps.retiring == 0 && ps.freed == 2,
	      "the store: lists given up freed once GX retired their frame (all, here)");
	/* every other list given back */
	WlPktList *rest[2] = { l4, NULL };

	for (int k = 0; k < 2; ++k)
		if (rest[k])
			wl_pkt_list_unref(&st, rest[k], now);
	wl_pkt_store_drain(&st, true);
}

/*
 * a scene whose fog values, fog colour and texture factor change
 * every frame and draw. The key without them (the default) keeps one record for
 * each entry and every draw is a run; the key as before
 * (FFXI_GX_ZONE4_FOGKEY=1's, here g_key_fogvals) makes each change a miss. Both
 * draw A's picture and GX's state, and the dry check finds none different
 */
static void test_fogchurn(void)
{
	static uint8_t ref[WW * H * 4];
	static struct Run a, b, o, c;
	const uint64_t per_frame = INST * (1 + STRIPS);

	run_scene(S_FOGCHURN, WAY_A, &a);
	memcpy(ref, g_frame, sizeof(ref));
	run_scene(S_FOGCHURN, WAY_B, &b);
	const uint32_t px = frame_diff(ref);

	g_key_fogvals = 1;
	run_scene(S_FOGCHURN, WAY_B, &o);
	const uint32_t pxo = frame_diff(ref);

	g_key_fogvals = 0;
	run_scene(S_FOGCHURN, WAY_C, &c);
	const uint32_t pxc = frame_diff(ref);

	printf("fog churn: the key without the values: hits %llu of %llu asked, runs %llu, captured %llu, programs %u; the key with them: hits %llu, runs %llu, captured %llu; the picture's bytes differing from A: %u (with them %u, dry %u); dry: compared %llu, different %llu%s%s\n",
	       (unsigned long long)b.z4.hits, (unsigned long long)b.z4.asked,
	       (unsigned long long)b.z4.runs, (unsigned long long)b.z4.captured,
	       wl_d3d8_z4_programs(), (unsigned long long)o.z4.hits,
	       (unsigned long long)o.z4.runs, (unsigned long long)o.z4.captured,
	       px, pxo, pxc, (unsigned long long)c.z4.compared,
	       (unsigned long long)c.z4.different,
	       c.z4.first[0] ? ", the first: " : "", c.z4.first);
	check(a.lit > 3000 && b.lit == a.lit && px == 0 && pxo == 0 && pxc == 0,
	      "fog churn: the pictures A's, with the values out of the key and in it");
	check(trace_diff(&a.trace, &b.trace) < 0 &&
		      trace_diff(&a.trace, &o.trace) < 0 &&
		      trace_diff(&a.trace, &c.trace) < 0,
	      "fog churn: GX's state at every primitive A's, the key either way");
	check(b.z4.hits >= per_frame * (FRAMES - 1) &&
		      b.z4.captured <= per_frame,
	      "fog churn: the key without the values hits at every draw after the first frame");
	check(o.z4.hits < b.z4.hits / 4,
	      "fog churn: the key with the values (the old way) misses where they change");
	check(c.z4.compared == c.z4.runs && c.z4.different == 0,
	      "fog churn: the dry check compared every run, none different");
}

/*
 * the real key's values (gfx_gx_zone4.h's zone4_key_values, which gfx_gx.c's
 * zone4_key puts in the key): the fog's values, colour and the texture factor
 * out of it by default, in it with FOGKEY and for a draw with a shader's
 * program; the alpha reference in it
 */
static uint64_t vkey(const GfxDraw *d)
{
	struct Z4Hash h = { 1, 2 };

	zone4_key_values(&h, d);
	return z4h_done(&h);
}
static void test_realkey(void)
{
	static GfxDraw d;

	memset(&d, 0, sizeof(d));
	d.fs.nstages = 1;
	d.fs.fog = 3;
	d.fs.alpha_func = 5;
	d.u.params[1] = 96.0f;
	d.u.params[2] = 3.0f;
	d.u.params[3] = 9.5f;
	d.u.params2[0] = 0.5f;
	d.u.fogcolor[0] = 0.25f;
	d.u.fogcolor[1] = 0.375f;
	d.u.fogcolor[2] = 0.5f;
	d.u.fogcolor[3] = 1.0f;
	d.u.tfactor[0] = d.u.tfactor[1] = d.u.tfactor[2] = d.u.tfactor[3] =
		1.0f;
	GfxDraw e = d;

	e.u.params[2] = 4.25f;
	e.u.params[3] = 11.0f;
	e.u.params2[0] = 0.75f;
	e.u.fogcolor[0] = 0.75f;
	e.u.tfactor[1] = 0.5f;
	GfxDraw f = d;

	f.u.params[1] = 160.0f; /* (the alpha reference: still read) */
	g_z4_key = 0;
	g_z4_fogkey = 0;
	check(vkey(&d) == vkey(&e),
	      "the key: the fog's values, its colour and the texture factor not in it");
	check(vkey(&d) != vkey(&f), "the key: the alpha reference still in it");
	g_z4_key = 1;
	check(vkey(&d) == vkey(&e) && vkey(&d) != vkey(&f),
	      "the key, z4key on: the values still out of it");
	g_z4_key = 0;
	g_z4_fogkey = 1;
	check(vkey(&d) != vkey(&e),
	      "the key with FOGKEY: the fog's values and colour and the texture factor in it as before");
	GfxDraw g = d, h = d, i = d;

	g.u.params[2] = 4.25f;
	h.u.fogcolor[0] = 0.75f;
	i.u.tfactor[1] = 0.5f;
	check(vkey(&d) != vkey(&g) && vkey(&d) != vkey(&h) &&
		      vkey(&d) != vkey(&i),
	      "the key with FOGKEY: each of them alone moves it");
	g_z4_fogkey = 0;
	GfxDraw p = d, q = e;

	p.fs.prog = q.fs.prog = 7;
	check(vkey(&p) != vkey(&q),
	      "the key: a draw with a pixel shader's program keeps the values in it");
	p = d;
	q = e;
	p.vs.prog = q.vs.prog = 7;
	check(vkey(&p) != vkey(&q),
	      "the key: a draw with a vertex shader's program keeps the values in it");
	WlD3d8Z4Per per;

	zone4_per_of(&e, &per);
	check(per.fog_start == 4.25f && per.fog_end == 11.0f &&
		      per.fog_density == 0.75f &&
		      per.fog_color == 0xFFBF6080u &&
		      per.tfactor == 0xFFFF80FFu,
	      "the draw's own values: the packet's fog levels, density, colour and texture factor as the device's render states");
	g_z4_key = -1;
	g_z4_fogkey = -1;
}

/* units */
/*
 * (zpktfast 16) the lean fill of the gxzone entry's packet: a scene drawn with
 * the check at every lookup
 */
static void test_lean(void)
{
	static struct Run r;

	g_lean_check = 1;
	g_lean_prev = NULL;
	g_lean_compared = g_lean_different = 0;
	draw_scene(S_UNLIT, WAY_P, &r, 1);
	g_lean_check = 0;
	char what[200];

	snprintf(
		what, sizeof(what),
		"zpktfast 16: the gxzone packet filled in the entry's own fields the full fill's, every byte (%llu compared, %llu different)",
		(unsigned long long)g_lean_compared,
		(unsigned long long)g_lean_different);
	check(g_lean_compared > 20 && g_lean_different == 0, what);
}

static void test_units(void)
{
	/*
	 * the clock: every draw counted and timed by the lever's state, a line
	 * each
	 */
	struct GxZone4Clock c, c0;
	char t[400];

	memset(&c, 0, sizeof(c));
	c0 = c;
	for (int f = 0; f < 4; ++f) {
		const int on = f >= 2;

		c.ns[on] += 10000;
		c.draws[on] += 10;
		c.runs[on] += on ? 10 : 0;
		zone4_clock_frame(&c, on);
	}
	zone4_clock_text(t, sizeof(t), &c, &c0, 1);
	printf("the clock: %s\n", t);
	check(strstr(t,
		     "on: 2 frames, zone draws 10.0 a frame (runs 10.0), zone_draw 0.01 ms a frame, 1.0 us a draw") !=
			      NULL &&
		      strstr(t,
			     "paused: 2 frames, zone draws 10.0 a frame (runs 0.0), zone_draw 0.01 ms a frame, 1.0 us a draw") !=
			      NULL,
	      "the clock's line: on and paused, each its own");
	/*
	 * (zpktfast) the lever's value to its items: any odd value every item
	 * (3, 5, 7 kept bit 0's "every item"), an even one its bits
	 */
	{
		static const uint32_t in[] = {
			0, 1, 2, 3, 5, 7, 9, 24, 126, 127
		};
		static const uint32_t want[] = { 0,   126, 2,  126, 126,
						 126, 126, 24, 126, 126 };
		int bad = 0;

		for (unsigned int k = 0; k < ARRAY_SIZE(in); ++k)
			if (z4_zpktfast_items(in[k]) != want[k])
				printf("zpktfast %u: items %u, not %u\n", in[k],
				       z4_zpktfast_items(in[k]), want[k]),
					bad++;
		check(!bad,
		      "zpktfast: any odd value every item (1, 3, 5, 7, 9, 127: 126), an even value its bits");
	}
	/*
	 * (zpktfast 8) the heads' table: 128 heads fill it, a new head then
	 * given none (its record's head copied as before); a flush (every
	 * record given up: gfx_gx_zone4_flush, a zone's change, zone4_frame's
	 * programs made new) empties it at the next hit's step, the packet
	 * holding none; the new head numbered again
	 */
	{
		struct Z4Heads *ht = (struct Z4Heads *)calloc(1, sizeof(*ht));
		struct Zone4 *z = (struct Zone4 *)calloc(1, sizeof(*z));

		zone4_init(z, 1u << 20, 1u << 20);
		struct Z4HeadHeld held = { (const GfxDraw *)ht, 7 };
		uint32_t seen = z->flushes;
		struct Z4Head h;

		memset(&h, 0, sizeof(h));
		int numbered = 1;

		for (uint32_t i = 0; i < Z4_HEADS_CAP; ++i)
			memcpy(&h, &i, sizeof(i)),
				numbered &= z4_heads_id(ht, &h) == i + 1;
		uint32_t i = 1000;

		memcpy(&h, &i, sizeof(i));
		const uint32_t full = z4_heads_id(ht, &h);
		/* (no flush: the table as it was) */
		const int kept = z4_heads_sync(ht, &held, &seen, z->flushes);
		const uint32_t full2 = z4_heads_id(ht, &h);

		zone4_flush(z);
		const int emptied = z4_heads_sync(ht, &held, &seen, z->flushes);
		const uint32_t again = z4_heads_id(ht, &h);
		const int twice = z4_heads_sync(ht, &held, &seen, z->flushes);

		printf("the heads' table: full %u, after the flush %u (emptied %d, the held packet %s)\n",
		       full, again, emptied, held.pkt ? "kept" : "none");
		check(numbered && full == Z4_HEAD_NONE && !kept &&
			      full2 == Z4_HEAD_NONE && emptied == 1 &&
			      again == 1 && !held.pkt && !twice && ht->n == 1,
		      "zpktfast 8: the heads' table full gives none; emptied at the step after a flush (the held packet none), numbered again");
		free(z);
		free(ht);
	}
	/*
	 * the raw lists' dry check by register: two register files, three
	 * registers different, counted by register; the five commonest named,
	 * the rest counted together, a table full counted apart
	 */
	{
		static WlGxRegs ra, rb;
		static struct GxZone4Stats rs;
		char first[200] = "", regs[200];

		memset(&rs, 0, sizeof(rs));
		zone4_raw_regs_text(regs, sizeof(regs), &rs);
		check(!strcmp(regs, "none"),
		      "the raw registers' line: none before any difference");
		memset(ra.bp_known, 0xFF, sizeof(ra.bp_known));
		memset(rb.bp_known, 0xFF, sizeof(rb.bp_known));
		ra.bp[0x30] = 0x0101FF;
		rb.bp[0x30] = 0x0100FF;
		ra.bp[0x28] = 1;
		ra.bp[0x43] = 0x40;
		for (int k = 0; k < 3; ++k)
			check(zone4_raw_compare(&ra, &rb, k ? NULL : first,
						k ? 0 : sizeof(first),
						&rs) == 3,
			      "the raw compare: three registers");
		ra.bp[0x28] = 0;
		ra.bp[0x43] = 0;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 1,
		      "the raw compare: one register");
		zone4_raw_regs_text(regs, sizeof(regs), &rs);
		printf("the raw registers: %s (the first: %s)\n", regs, first);
		check(!strcmp(regs, "BP 30 x4, BP 28 x3, BP 43 x3") &&
			      !strcmp(first,
				      "BP 28: the run left 000001, begin 000000") &&
			      rs.raw_diff_class[0] == 10,
		      "the raw registers' line: by count, the first by number");
		for (unsigned int i = 0; i < 30; ++i)
			zone4_raw_reg_count(&rs, 3u << 16 | (0x1040u + i));
		zone4_raw_regs_text(regs, sizeof(regs), &rs);
		printf("the raw registers, a full table: %s\n", regs);
		check(strstr(regs,
			     "BP 30 x4, BP 28 x3, BP 43 x3, XF 1040 x1, XF 1041 x1 (the others x28)") !=
				      NULL &&
			      rs.raw_regs_other == 9,
		      "the raw registers' line: the five, the others counted (a full table's too)");
		/*
		 * a pair register's half of a stage past the count (genMode:
		 * one stage) is no draw's: counted apart, not different; the
		 * used half, or a stage count that differs, is
		 */
		memset(&rs, 0, sizeof(rs));
		/* (one stage, one channel) */
		ra.bp[0x30] = rb.bp[0x30];
		ra.bp[0x00] = rb.bp[0x00] = 0x0010;
		/* (stage 1's order: past) */
		ra.bp[0x28] = 0x3A5000u | 0x49;
		rb.bp[0x28] = 0x049;
		/* (stage 1's konst selects: past) */
		ra.bp[0xF6] = 0xFFC000u | 0x1F0;
		rb.bp[0xF6] = 0x1F0;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 0 &&
			      rs.raw_past == 2,
		      "the raw compare: a stage past the count");
		ra.bp[0x28] ^= 0x1; /* (stage 0's map) */
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 1,
		      "the raw compare: a used stage's half");
		/* (two stages in the run's) */
		ra.bp[0x28] ^= 0x1;
		ra.bp[0x00] = 0x0410;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 3,
		      "the raw compare: the stage counts differ");
		zone4_raw_regs_text(regs, sizeof(regs), &rs);
		printf("the raw registers, past the count: %s\n", regs);
		check(!strcmp(regs,
			      "BP f6 past x2, BP 28 x2, BP 28 past x1, BP 00 x1, BP f6 x1"),
		      "the raw registers' line: past the count named");
		/*
		 * a matrix index of a coordinate past the coordinate count (CP
		 * 0x30, XF 0x1018), a vertex format's field of an attribute the
		 * descriptor does not send (CP 0x77): libogc's copies, no
		 * draw's; counted apart when both files hold the same count and
		 * descriptor. A coordinate within the count, an attribute sent,
		 * or counts that differ: different
		 */
		memset(&rs, 0, sizeof(rs));
		memset(&ra, 0, sizeof(ra));
		memset(&rb, 0, sizeof(rb));
		memset(ra.cp_known, 0xFF, sizeof(ra.cp_known));
		memset(rb.cp_known, 0xFF, sizeof(rb.cp_known));
		memset(ra.xf_known, 0xFF, sizeof(ra.xf_known));
		memset(rb.xf_known, 0xFF, sizeof(rb.xf_known));
		ra.xf[0x103F] = rb.xf[0x103F] = 1; /* (one coordinate) */
		/* (the position, coordinate 0) */
		ra.cp[0x50] = rb.cp[0x50] = 0x200;
		ra.cp[0x60] = rb.cp[0x60] = 0x1;
		/* (coordinate 1's matrix: past) */
		ra.cp[0x30] = 60u << 6 | 33u << 12;
		rb.cp[0x30] = 60u << 6 | 60u << 12;
		ra.xf[0x1018] = ra.cp[0x30];
		rb.xf[0x1018] = rb.cp[0x30];
		/* (the normal's count: not sent) */
		ra.cp[0x77] = 0x40000000u | 1u << 9;
		rb.cp[0x77] = 0x40000000u;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 0 &&
			      rs.raw_past == 3,
		      "the raw compare: a coordinate and an attribute past");
		ra.cp[0x30] ^= 1u << 6; /* (coordinate 0's matrix) */
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 1,
		      "the raw compare: a coordinate within the count");
		/* (coordinate 0's count: sent) */
		ra.cp[0x30] ^= 1u << 6;
		ra.cp[0x77] ^= 1u << 21;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 1,
		      "the raw compare: an attribute sent");
		/* (two coordinates in the run's) */
		ra.cp[0x77] ^= 1u << 21;
		ra.xf[0x103F] = 2;
		check(zone4_raw_compare(&ra, &rb, NULL, 0, &rs) == 3,
		      "the raw compare: the coordinate counts differ");
		zone4_raw_regs_text(regs, sizeof(regs), &rs);
		printf("the raw registers, coordinates and attributes past: %s\n",
		       regs);
		check(strstr(regs, "CP 30 past x2") != NULL &&
			      strstr(regs, "XF 1018 past x3") != NULL &&
			      strstr(regs, "CP 77 past x3") != NULL,
		      "the raw registers' line: a coordinate's and an attribute's past named");
	}
	/* the hash: a field moved moves it; the same bytes, the same */
	struct Z4Hash h1 = { 1, 2 }, h2 = { 1, 2 }, h3 = { 1, 2 };
	const uint8_t b1[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
	uint8_t b2[10];

	memcpy(b2, b1, 10);
	b2[9] = 11;
	z4h_put(&h1, b1, 10);
	z4h_put(&h2, b1, 10);
	z4h_put(&h3, b2, 10);
	check(z4h_done(&h1) == z4h_done(&h2) && z4h_done(&h1) != z4h_done(&h3),
	      "the key's hash: the same bytes the same, one moved another");
	/*
	 * the table: lookup, replace, eviction by the least recently drawn,
	 * never one of this frame
	 */
	struct Zone4 z;

	zone4_init(&z, 4 * (sizeof(struct Z4Entry) + 8), 10);
	check(zone4_lookup(&z, 7) == NULL && z.st.miss == 1,
	      "the table: a key not there misses");
	z.paused = 1;
	check(zone4_lookup(&z, 7) == NULL && z.st.paused == 1,
	      "the table: paused, no lookup");
	z.paused = 0;
	/*
	 * under the arena's floor no capture is armed (counted); at it, the
	 * build budget's own rules
	 */
	g_room_kb = 500;
	check(test_arm(&z, NULL, 1, NULL, 0) == 0 && z.st.over_floor == 1 &&
		      !z.pending,
	      "the floor: MEM2 under it, no capture armed, counted");
	g_room_kb = 0xFFFFFFFFu;
}

/* the cost a draw */
static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/*
 * `draws` zone draws of the strip 4, its world changed at each (count-only:
 * nothing drawn). A: the state set and the old path as shipped; B: zone4's (the
 * key, the lookup, the run or the capture). Returns the nanoseconds of the
 * draws after the first 64.
 */
static uint64_t bench(enum Scene s, enum DrawWay way, uint32_t draws,
		      struct Run *run)
{
	memset(run, 0, sizeof(*run));
	g_dim = s == S_HALF ? 1 : s == S_HALFMIX ? 2 : s == S_HALFCLAMP ? 3 : 0;
	g_scene_epoch = 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(0);
	struct Zone4 *z4 = (struct Zone4 *)calloc(1, sizeof(*z4));

	zone4_init(z4, g_cap, g_build);
	wl_d3d8_z4_reset();
	wl_d3d8_external_again_enable(false);
	wl_d3d8_z4_enable(way == WAY_B);
	wl_host_gx_direct_count_only(true);
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	gxzone_frame();
	zone4_frame(z4);
	const struct ZDraw *z = &g_draws[4];
	const uint32_t n = gxz_vertices(z->prim, z->count), xprim = z->prim + 1;
	uint64_t t = 0;

	for (uint32_t k = 0; k < draws + 64u; ++k) {
		float world[16];

		world_of(s, 0, (int)(k % 7u), world);
		world[12] += 1e-4f * (float)(k & 1023u);
		const struct GfxNative *x = g_zone(z->vb, z->mem, z->size,
						   z->first, z->prim, z->count);
		if (!x || !zone_ready(x, n, 0x152u, &run->st)) {
			run->old_path++;
			continue;
		}
		if (way == WAY_N) {
			state_of(dev, s, 0, (int)k);
			continue;
		}
		const struct SceneAt at = { s, 0, (int)k };
		const uint64_t t0 = now_ns();
		const int drawn = zone_draw_as_gx(dev, way, at, x, xprim, n,
						  world, run, z4);
		t += k >= 64 ? now_ns() - t0 : 0;
		run->old_path += !drawn;
	}
	run->z4 = z4->st;
	zone4_flush(z4);
	free(z4);
	wl_d3d8_z4_enable(false);
	wl_host_gx_direct_count_only(false);
	dev_close(dev, 0);
	(void)gxzone_pause(1);
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_BUILD_KB");
	unsetenv("FFXI_GX_ZONE_KB");
	return t;
}

/*
 * the cost a draw in the census's shape: the zone's ten entries in turn,
 * another instance every three draws, begin's (A), zone4's run (B) and the
 * runtime's (P, its model of the lists: the records' setters, which the
 * console's lists replace with a CALL) on this host, count-only
 */
static uint64_t bench_mix(enum Scene s, enum DrawWay way, uint32_t draws,
			  struct Run *run)
{
	memset(run, 0, sizeof(*run));
	g_dim = 0;
	g_scene_epoch = 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(0);
	struct Zone4 *z4 = (struct Zone4 *)calloc(1, sizeof(*z4));

	zone4_init(z4, g_cap, g_build);
	wl_d3d8_z4_reset();
	wl_d3d8_external_again_enable(false);
	wl_d3d8_z4_enable(way != WAY_A);
	wl_d3d8_pkt_model(way == WAY_P);
	wl_host_gx_direct_count_only(true);
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	gxzone_frame();
	zone4_frame(z4);
	uint64_t t = 0;
	float world[16];

	for (uint32_t k = 0; k < draws + 64u; ++k) {
		const struct ZDraw *z = &g_draws[k % (1 + STRIPS)];

		if (k % 3u == 0) {
			world_of(s, 0, (int)(k % 7u), world);
			world[12] += 1e-4f * (float)(k & 1023u);
			g_pkt_inst++;
		}
		const uint32_t n = gxz_vertices(z->prim, z->count),
			       xprim = z->prim + 1;
		const struct GfxNative *x = g_zone(z->vb, z->mem, z->size,
						   z->first, z->prim, z->count);
		if (!x || !zone_ready(x, n, 0x152u, &run->st)) {
			run->old_path++;
			continue;
		}
		const struct SceneAt at = { s, 0, (int)(k % (1 + STRIPS)) };
		const uint64_t t0 = now_ns();
		const int drawn = zone_draw_as_gx(dev, way, at, x, xprim, n,
						  world, run, z4);
		t += k >= 64 ? now_ns() - t0 : 0;
		run->old_path += !drawn;
	}
	wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_PRESENT);
	wl_d3d8_pkt_stats(&run->pkt);
	run->z4 = z4->st;
	zone4_flush(z4);
	free(z4);
	wl_d3d8_z4_enable(false);
	wl_d3d8_pkt_model(false);
	wl_host_gx_direct_count_only(false);
	dev_close(dev, 0);
	(void)gxzone_pause(1);
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_BUILD_KB");
	unsetenv("FFXI_GX_ZONE_KB");
	return t;
}

static void test_cost(void)
{
	{
		static const enum Scene sm[] = { S_UNLIT, S_SUN, S_FOG };

		for (unsigned int i = 0; i < ARRAY_SIZE(sm); ++i) {
			static struct Run a, b, p;
			const uint32_t draws = 6000;
			uint64_t ta = ~0ull, tb = ~0ull, tp = ~0ull;

			for (int rep = 0; rep < 3; ++rep) {
				const uint64_t xa = bench_mix(sm[i], WAY_A,
							      draws, &a),
					       xb = bench_mix(sm[i], WAY_B,
							      draws, &b);
				WlD3d8PktStats p0;

				wl_d3d8_pkt_stats(&p0);
				const uint64_t xp =
					bench_mix(sm[i], WAY_P, draws, &p);
				p.pkt.draws -= p0.draws;
				p.pkt.cont -= p0.cont;
				p.pkt.pos_loads -= p0.pos_loads;
				ta = xa < ta ? xa : ta;
				tb = xb < tb ? xb : tb;
				tp = xp < tp ? xp : tp;
			}
			printf("cost a draw in the census's shape (ten entries in turn, an instance every three draws), %s: A (begin's) %.0f ns, B (zone4's run) %.0f ns, P (the runtime, the lists' model) %.0f ns (B/P %.2fx; the runtime drew %llu, CONT %llu, position loads %llu; the old path A %u B %u P %u)\n",
			       SCENES[sm[i]], (double)ta / draws,
			       (double)tb / draws, (double)tp / draws,
			       tp ? (double)tb / (double)tp : 0.0,
			       (unsigned long long)p.pkt.draws,
			       (unsigned long long)p.pkt.cont,
			       (unsigned long long)p.pkt.pos_loads, a.old_path,
			       b.old_path, p.old_path);
			check(p.pkt.draws >= draws && p.old_path == 0,
			      "the census-shaped bench's draws all the runtime's (P)");
		}
	}
	static const enum Scene sc[] = { S_UNLIT, S_SUN, S_TEX2SUN };

	for (unsigned int i = 0; i < ARRAY_SIZE(sc); ++i) {
		static struct Run a, b;
		const uint32_t draws = 4000;
		uint64_t ta = bench(sc[i], WAY_A, draws, &a),
			 tb = bench(sc[i], WAY_B, draws, &b);
		ta = ta < bench(sc[i], WAY_A, draws, &a) ?
			     ta :
			     bench(sc[i], WAY_A, draws, &a);
		tb = tb < bench(sc[i], WAY_B, draws, &b) ?
			     tb :
			     bench(sc[i], WAY_B, draws, &b);
		printf("cost a draw, %s: A (begin's, the state set as gfx_gx.c's: a value the same sets nothing) %.0f ns, B (zone4's, no state set on a hit) %.0f ns (%.2fx; runs %llu of %u, the old path %u)\n",
		       SCENES[sc[i]], (double)ta / draws, (double)tb / draws,
		       tb ? (double)ta / (double)tb : 0.0,
		       (unsigned long long)b.z4.runs, draws + 64u, b.old_path);
		check(b.z4.runs >= draws && a.old_path == 0 && b.old_path == 0,
		      "the bench's draws all run (B) and drawn (A)");
	}
}

int main(int argc, char **argv)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	if (xi_wii_wide())
		g_bw = WW, g_proj[0] = 1.732f * (float)H / (float)WW,
		printf("gxzone4-test: 16:9, a %ux%u back buffer drawn anamorphic into %u columns\n",
		       (unsigned int)WW, (unsigned int)H, (unsigned int)W);
	draws_make();
	if (argc == 5 && !strcmp(argv[1], "bench")) {
		/*
		 * (tools/qemu_icount.py: bench <a|b|n> <scene> <draws>; two
		 * sizes give the cost a draw)
		 */
		static struct Run r;
		const enum DrawWay way = argv[2][0] == 'b' ? WAY_B :
					 argv[2][0] == 'n' ? WAY_N :
							     WAY_A;
		const int si = atoi(argv[3]);
		const enum Scene s = si >= 0 && si < S_COUNT ? (enum Scene)si :
							       S_UNLIT;
		const uint64_t t =
			bench(s, way, (uint32_t)strtoul(argv[4], NULL, 10), &r);
		printf("bench %s, %s: %llu ns, runs %llu, the old path %u\n",
		       argv[2], SCENES[s], (unsigned long long)t,
		       (unsigned long long)r.z4.runs, r.old_path);
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "zgx")) {
		test_zgx();
		test_market_lights();
		printf("gxzone4-test (zgx): %d checks, %d failed\n", g_checks,
		       g_fails);
		return g_fails != 0;
	}
	test_scenes();
	test_runtime();
	test_runtime_mutations();
	test_runtime_mix();
	test_slice3();
	test_store();
	test_neg();
	test_neg_churn();
	test_invalidation();
	test_handles();
	test_mutations();
	test_fogchurn();
	test_realkey();
	test_lean();
	test_units();
	test_cost();
	printf("gxzone4-test: %d checks, %d failed\n", g_checks, g_fails);
	if (g_fails)
		return 1;
	printf("gxzone4-test: %d checks passed\n", g_checks);
	return 0;
}
