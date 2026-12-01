/*
 * The zone's run: tools/build_wii.py gxzone3-test, on the host and
 * (--be) on 32-bit big-endian PowerPC under qemu-ppc.
 *
 * A synthetic zone in guest memory (gxzone-test's model: a triangle list and
 * nine strips of FVF 0x152, the guest's little-endian bytes) drawn as several
 * instances a frame, each its own world, through host/gxzone.c's tag three ways
 * from the same start, gfx_gx.c's zone_draw stood in for (the state set on
 * xiwl's Direct3D 8 device before each draw, a value the same as the device's
 * setting nothing):
 *  - A, begin's: the world set, then zone_device_draw (the device's direct
 *    external draw begun and the draw's list called);
 *  - B, the run's: zone3_device_draw first with the world (the device runs the
 *    draw again when its state is the last draw's but for the world and its
 *    textures: wl_d3d8_external_again), else the world set and begin's;
 *  - C, the dry check (FFXI_GX_ZONE3_DRY): B's run, then begin's draw of the
 *    same at once, which must send nothing (GX's FIFO accounts, gx_shadow.h:
 *    every kind but the primitives') and have sent what the run sent, to the
 *    bit. For each scene (unlit and blended; the sun, GX's lights per
 *    instance's normal matrix; the sun past 1 at half, colour 0's range read
 *    (the half exact for every range, and not for the strips' bright colours);
 *    table fog; two textures in turn, the run binding them; an alpha reference
 *    changed for one instance; a texture's bytes written in the middle of a
 *    frame; a point light, which never runs; mirrored worlds; the instances of
 *    one entry in turn, a run of the same list):
 *  - the pictures A and B drawn by wl/gxsoft, byte for byte;
 *  - the state GX holds at every primitive (wl_host_gx_direct's: the layout,
 *    the position matrix, the generators, the lights, the projection, the
 *    viewport, scissor, blend, depth, alpha test, cull, fog, logic op, dither,
 *    destination alpha, each map's texture and sampler and TLUT, and the TEV
 *    program applied), A's and B's in order, the same;
 *  - B ran the draws it should (and refused for the reasons it should), C
 *    compared every run and found none different;
 *  - the FIFO's state bytes (every kind but the primitives') A against B: what
 *    the runs leave out. D, the dry check of one run in three
 *    (FFXI_GX_ZONE3_DRY=3): the runs between two checks run on one after
 *    another as B's, so a run after a run (what FFXI_GX_ZONE3=1 makes) is
 *    checked too. More scenes: GX written between two draws by another layer
 *    (its epoch); GX written during a run's texture lookup (the guest memory's
 *    watch: the epoch asked again after the lookups); another draw between two
 *    zone draws (the old path's, the same state); the eye mode switched
 *    mid-frame (the eye space); a swizzled and a linear texture in turn (the
 *    scale: a texture set to another of another program, refused); the sun past
 *    1 with the light clamp (FFXI_GX_LIGHTCLAMP: a bright range lit, armed, its
 *    half not from no range, then a dim one); table fog with worlds whose depth
 *    planes round apart (the fog sent again). Mutations (wl_d3d8_z3_mutation, a
 *    bit each), each found by the picture or the state and by the dry check: a
 *    run whose textures are not looked up (the texture written in the frame), a
 *    run's position matrix moved, a run's normal matrix not made (the sun), a
 *    run that does not ask whether a state changed (the alpha reference), one
 *    that does not ask colour 0's range (the strips' bright colours, the
 *    processor's lights), the fog's planes never sent again, the epoch not
 *    asked (GX written between), the eye not asked, a texture's program not
 *    compared, the half's range taken without begin's own holding, a run that
 *    does not keep the planes it sent (D's chains), the epoch not asked again
 *    after the lookups; and the draw's number not asked, which the others cover
 *    (the same picture, refused the same: the evidence that the guard is a
 *    second one), found only with the state and the epoch not asked as well.
 *    Units: zone_draw's clock (gfx_gx_zone.h zone3_clocked: the paused lever's
 *    draws counted and timed, as the on's), the device's switch
 *    (wl_d3d8_external_again_enable: off, no record and no run) and a begin not
 *    direct keeping none. `bench <a|b|n> <scene> <draws>`: that many zone draws
 *    of one entry in one look, the world changed at each (count-only: GX's
 *    commands counted, nothing drawn), for wii/xiwl/tools/qemu_icount.py's cost
 *    a draw under qemu-ppc (n: the state set and the tag alone, no zone draw:
 *    the part the others' counts are taken from); the test's own cost lines
 *    time the zone draw alone (gfx_gx.c's zone_draw after its state setting), A
 *    against B. The last line: "gxzone3-test: <n> checks passed" or the
 *    failures' count.
 */
#include <math.h>
#include <stdarg.h>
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
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/tev_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/device.h"

unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;

enum {
	/* (S_TEXFMT's linear texture, 16 x 4) */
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
	H = 192,
	INST = 5,
	FRAMES = 3,
	PRIMS = 4096
};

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
static void native_release(void *list)
{
	for (struct NativeList *l = (struct NativeList *)list; l;) {
		struct NativeList *alt = l->alt;

		free(l->mem);
		free(l);
		l = alt;
	}
}
#include "gfx_gx_zone.h"
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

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
void d3d8_zone_native_hook(const struct GfxNative *(*fn)(const void *owner))
{
	(void)fn;
}
void d3d8_zone_native_lean_hook(const struct GfxNative *(*fn)(const void *))
{
	(void)fn;
}

/* the device */
static uint8_t g_frame[W * H * 4];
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
static const float g_proj[16] = {
	1.299f,		0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0,
	-50.0f / 49.0f, 0
};

static WlD3d8Device *dev_open(int soft)
{
	static WlGxSoftConfig sc;
	WlD3d8Config dc;
	WlD3d8Device *dev = NULL;
	WlD3d8Viewport vp = { 0, 0, W, H, 0.0f, 1.0f };

	memset(&sc, 0, sizeof(sc));
	wl_gx_init();
	wl_host_gx_direct_reset();
	wl_host_tev_reset();
	if (soft)
		wl_gxsoft_attach(&sc);
	memset(&dc, 0, sizeof(dc));
	dc.width = W;
	dc.height = H;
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
	"two textures in turn, the sun, no program kept (the statecache step off)"
};

static int lit_of(enum Scene s)
{
	return s == S_SUN || s == S_HALF || s == S_HALFMIX || s == S_TEX2SUN ||
	       s == S_LAMP || s == S_MIRRORED || s == S_EYEFLIP ||
	       s == S_HALFCLAMP || s == S_TEX2NOKEEP;
}

/*
 * the draw's state, every draw (gfx_gx.c's set_stages, set_raster,
 * set_lighting: the device's setters, a value the same as its own setting
 * nothing)
 */
static void state_of(WlD3d8Device *dev, enum Scene s, int inst, int draw)
{
	WlD3d8Material mat;
	WlD3d8Light l;
	WlD3d8Image im;
	const int lit = lit_of(s);
	const float sun =
		s == S_HALF || ((s == S_HALFMIX || s == S_HALFCLAMP) &&
				g_frame_no > 0) ?
			1.35f :
		s == S_LAMP ? 0.35f :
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
	wl_d3d8_set_light(dev, 0, &l);
	wl_d3d8_light_enable(dev, 0, 1);
	if (s == S_LAMP) {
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
		wl_d3d8_set_light(dev, 2, &l);
		wl_d3d8_light_enable(dev, 2, 1);
	} else
		wl_d3d8_light_enable(dev, 2, 0);
	memset(&im, 0, sizeof(im));
	const int second =
		(s == S_TEX2 || s == S_TEX2SUN || s == S_TEX2NOKEEP) &&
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
	wl_d3d8_set_texture(dev, 0, &im);
	/* MODULATE2X */
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLOROP, 5u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_COLORARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAOP, 4u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG1, 2u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ALPHAARG2, 0u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSU, 1u);
	wl_d3d8_set_texture_stage_state(dev, 0, WL_D3D8_TSS_ADDRESSV, 1u);
	wl_d3d8_set_texture_stage_state(dev, 1, WL_D3D8_TSS_COLOROP, 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHATESTENABLE,
				 s == S_AREF || s == S_SUN ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAREF,
				 s == S_AREF && inst == 2 ? 0xA0u : 0x60u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHAFUNC, 0x204u);
	const int blended = s == S_UNLIT || s == S_GXTOUCH ||
			    s == S_LOOKTOUCH || s == S_OTHERDRAW;
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ALPHABLENDENABLE,
				 blended ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_SRCBLEND, 0x302u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_DESTBLEND, 0x303u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZWRITEENABLE,
				 blended ? 0u : 1u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGENABLE,
				 s == S_FOG || s == S_FOGROUND ? 1u : 0u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGTABLEMODE, 3u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGSTART, fword(3.0f));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGEND, fword(9.5f));
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_FOGCOLOR, 0xFF406080u);
	wl_d3d8_set_render_state(dev, WL_D3D8_RS_CULLMODE,
				 s == S_MIRRORED && (inst & 1) ? 0x901u :
								 0x900u);
	wl_d3d8_set_fvf(dev, 0x152u);
}

/*
 * instance i's world at frame f: spread over the screen, turned, scaled (the
 * normal matrix not a rotation's), mirrored
 */
static void world_of(enum Scene s, int f, int i, float w[16])
{
	const float a = 0.3f + 0.05f * (float)f + 0.4f * (float)i, ca = cosf(a),
		    sa = sinf(a);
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
 * what GX holds for the primitive drawn: every field of the host's model that
 * draws it but the counts
 */
static void prim_hook(void *user, WlGxDirectPrim prim,
		      const WlGxDirectVertex *v, uint32_t count)
{
	(void)user;
	(void)prim;
	(void)v;
	(void)count;
	if (!g_trace)
		return;
	const WlHostGxDirect *s = wl_host_gx_direct();
	const uint64_t h0 = 1469598103934665603ull;
	uint64_t f[F_COUNT];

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
	f[F_MAPS] = fnv(h0, s->map_kind, sizeof(s->map_kind));
	f[F_OBJECTS] = fnv(h0, s->map_objects, sizeof(s->map_objects));
	f[F_SAMPLERS] = fnv(h0, s->samplers, sizeof(s->samplers));
	f[F_TLUTS] = fnv(h0, s->tlut_loaded, sizeof(s->tlut_loaded));
	const WlTevProgram *t = wl_host_tev_last();

	f[F_TEV] = t ? fnv(h0, t, sizeof(*t)) : 0;
	if (g_trace->prims < PRIMS)
		memcpy(g_trace->state[g_trace->prims], f, sizeof(f));
	g_trace->prims++;
}

/* a run of the scene: A (begin's), B, C */
enum DrawWay {
	/* (the dry check of one run in three: B's chains between) */
	/*
	 * (the bench's: the state set and the tag, no zone draw: what the
	 * others' counts are taken from)
	 */
	WAY_A,
	WAY_B,
	WAY_C,
	WAY_D,
	WAY_N
};
struct Run {
	struct GxZoneStats st;
	struct GxZone3Stats z3;
	uint32_t old_path, lit;
	/*
	 * (the device's runs that sent the fog's planes, its records; GX
	 * written)
	 */
	uint32_t fog_sent, noted, touched;
	/* (the last record's program: an address, not none; -1 no record) */
	int program_kept;
	/*
	 * (gfx_gx.c's L for the zone draws: what the device's world and
	 * projection are)
	 */
	int lvalid;
	float lwv[16], lproj[16];
	/* the FIFO's bytes of each kind the frames sent */
	uint64_t fifo[WL_GX_FIFO_KINDS];
	struct Trace trace;
};

/*
 * one zone draw as gfx_gx.c's zone_draw makes it (its state set above), its
 * world and projection by gfx_gx_zone.h's zone3_world_draw (gfx_gx.c's own: L
 * the run's): 1 drawn from its list, 0 the old path
 */
static int zone_draw_as_gx(WlD3d8Device *dev, enum DrawWay way,
			   const struct GfxNative *x, uint32_t xprim,
			   uint32_t n, const float world[16], struct Run *run)
{
	const unsigned int dry = way == WAY_C ? 1u : way == WAY_D ? 3u : 0u;

	return zone3_world_draw(dev, x, xprim, n, wl_gx_frame_index(), &run->st,
				&run->z3, way != WAY_A, dry, world, g_proj,
				&run->lvalid, run->lwv, run->lproj);
}

/*
 * an old path's draw (gfx_gx.c's other paths keep L as they set the transforms)
 */
static void old_draw(WlD3d8Device *dev, struct Run *run, const float world[16],
		     uint32_t mem, uint32_t prim, uint32_t first, uint32_t n)
{
	wl_d3d8_set_transform(dev, 6, world);
	wl_d3d8_set_transform(dev, 0, g_ident);
	wl_d3d8_set_transform(dev, 1, g_proj);
	memcpy(run->lwv, world, 64);
	memcpy(run->lproj, g_proj, 64);
	run->lvalid = 1;
	wl_d3d8_set_stream_source(dev, 0, mem, 36);
	wl_d3d8_draw_vertices(dev, prim, first, n);
}

static void draw_scene(enum Scene s, enum DrawWay way, struct Run *run,
		       int soft)
{
	memset(run, 0, sizeof(*run));
	g_dim = s == S_HALF ? 1 : s == S_HALFMIX ? 2 : s == S_HALFCLAMP ? 3 : 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(soft);

	if (s == S_TEX2NOKEEP)
		/*
		 * (colourinst's statecache=0: every program the combine's own,
		 * none kept)
		 */
		wl_d3d8_set_state_cache(dev, false);
	wl_d3d8_external_again_enable(true);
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
		wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
		gxzone_frame();
		for (int i = 0; i < INST; ++i) {
			float world[16];

			world_of(s, f, i, world);
			if (s == S_TEXWRITE && i == 3) {
				/*
				 * (the game's thread writes a texture between
				 * two instances)
				 */
				write_texture(TEX, 3u + (uint32_t)f);
				g_wgen++;
			}
			/* (another layer's GX write between two zone draws) */
			if (s == S_GXTOUCH && i == 2)
				gx_touch();
			if (s == S_LOOKTOUCH && i == 2)
				/*
				 * (... from within the next draw's texture
				 * lookup)
				 */
				g_touch_armed = 1;
			if (s == S_EYEFLIP && (i == 2 || i == 4))
				/*
				 * (wl_d3d8_set_eye_mode: GX's eye space for
				 * every lit draw)
				 */
				wl_d3d8_set_eye_mode(i == 2 ? 1u : 0u);
			for (uint32_t d = 0; d < 1 + STRIPS; ++d) {
				/*
				 * (S_SAME: one entry's instances in turn: the
				 * strip 4 drawn at every instance before the
				 * next draw)
				 */
				const struct ZDraw *z =
					&g_draws[s == S_SAME ? 4 : d];
				if (s == S_SAME)
					world_of(s, f, (int)d, world),
						world[14] += 0.1f * (float)i;
				const uint32_t n = gxz_vertices(z->prim,
								z->count),
					       xprim = z->prim + 1;
				state_of(dev, s, i, (int)d);
				const struct GfxNative *x =
					g_zone ? g_zone(z->vb, z->mem, z->size,
							z->first, z->prim,
							z->count) :
						 NULL;
				if (!(x && zone_ready(x, n, 0x152u, &run->st) &&
				      zone_draw_as_gx(dev, way, x, xprim, n,
						      world, run))) {
					run->old_path++;
					old_draw(dev, run, world, z->mem, xprim,
						 z->first, n);
				}
				if (s == S_OTHERDRAW && i == 2 && d == STRIPS) {
					/*
					 * (a draw of the old path's, the same
					 * state and world, after the instance's
					 * last zone draw)
					 */
					const struct ZDraw *o = &g_draws[1];

					old_draw(dev, run, world, o->mem,
						 o->prim + 1, o->first,
						 gxz_vertices(o->prim,
							      o->count));
				}
			}
		}
		WlD3d8ExtSent last;

		run->program_kept = wl_d3d8_external_sent(dev, &last) ?
					    last.program != NULL :
					    -1;
		wl_d3d8_present(dev);
		if (soft)
			(void)wl_d3d8_read_frame(dev, g_frame, W, H);
	}
	wl_gx_shadow_fifo_counts(f1);
	for (unsigned int k = 0; k < WL_GX_FIFO_KINDS; ++k)
		run->fifo[k] = f1[k] - f0[k];
	WlD3d8DrawStats ds;

	wl_d3d8_draw_stats(dev, &ds);
	run->fog_sent = ds.ext_again_fog;
	run->noted = ds.ext_again_noted;
	run->touched = (uint32_t)g_touched;
	wl_d3d8_set_eye_mode(0);
	wl_d3d8_set_light_clamp(false);
	wl_host_gx_direct_hook(NULL, NULL);
	g_trace = NULL;
	for (uint32_t i = 0; soft && i < (uint32_t)W * H; ++i)
		run->lit += (g_frame[4 * i] | g_frame[4 * i + 1] |
			     g_frame[4 * i + 2]) != 0;
	dev_close(dev, soft);
	(void)gxzone_pause(1);
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_BUILD_KB");
	unsetenv("FFXI_GX_ZONE_KB");
}

/*
 * draw_scene in a process of its own (fork): every way from the same start,
 * xiwl's and the GX layer's statics (the shadow's maps as a cache, its stamps)
 * as at the test's start, the run and its picture given back
 */
static void run_scene(enum Scene s, enum DrawWay way, struct Run *run)
{
	struct Shared {
		struct Run run;
		uint8_t frame[W * H * 4];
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

/* the first primitive whose state differs (-1: none, the same count) */
static long trace_diff(const struct Trace *a, const struct Trace *b)
{
	const uint64_t n = a->prims < b->prims ? a->prims : b->prims;

	for (uint64_t i = 0; i < n && i < PRIMS; ++i)
		if (memcmp(a->state[i], b->state[i], sizeof(a->state[i]))) {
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

	for (uint32_t i = 0; i < (uint32_t)W * H * 4; ++i)
		n += ref[i] != g_frame[i];
	return n;
}

static void test_scenes(void)
{
	static uint8_t ref[W * H * 4];
	static struct Run a, b, c, dd;
	char what[240];

	for (int si = 0; si < S_COUNT; ++si) {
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
		char why[200];
		int at = 0;

		why[0] = 0;
		for (unsigned int r = 1; r < WL_D3D8_Z3_WHY_COUNT; ++r)
			if (b.z3.refused[r])
				at += snprintf(
					why + at, sizeof(why) - (size_t)at,
					"%s%s %llu", at ? ", " : "",
					wl_d3d8_z3_why_name(r),
					(unsigned long long)b.z3.refused[r]);
		printf("%s: %u pixels lit (A %u), %u bytes differ (C %u, D %u); primitives %llu (A %llu), state differs at %ld (C %ld, D %ld); runs %llu of %llu asked (textures bound %llu; fog sent %u; no list %llu; refused: %s); the old path A %u B %u; dry: compared %llu, different %llu%s%s; one in three: compared %llu of %llu runs, different %llu%s%s; GX's state bytes A %llu B %llu (%.0f%%)\n",
		       SCENES[s], b.lit, a.lit, px, pxc, pxd,
		       (unsigned long long)b.trace.prims,
		       (unsigned long long)a.trace.prims, td, tdc, tdd,
		       (unsigned long long)b.z3.runs,
		       (unsigned long long)b.z3.asked,
		       (unsigned long long)b.z3.runs_tex, b.fog_sent,
		       (unsigned long long)b.z3.no_list, why[0] ? why : "none",
		       a.old_path, b.old_path,
		       (unsigned long long)c.z3.compared,
		       (unsigned long long)c.z3.different,
		       c.z3.first[0] ? ", the first: " : "", c.z3.first,
		       (unsigned long long)dd.z3.compared,
		       (unsigned long long)dd.z3.runs,
		       (unsigned long long)dd.z3.different,
		       dd.z3.first[0] ? ", the first: " : "", dd.z3.first,
		       (unsigned long long)state_bytes(&a),
		       (unsigned long long)state_bytes(&b),
		       state_bytes(&a) ? 100.0 * (double)state_bytes(&b) /
						 (double)state_bytes(&a) :
					 0.0);
		if (state_bytes(&b) > state_bytes(&a))
			printf("  (state bytes by kind, A/B: state %llu/%llu tev %llu/%llu texture %llu/%llu tlut %llu/%llu array %llu/%llu matrix %llu/%llu layout %llu/%llu)\n",
			       (unsigned long long)a.fifo[0],
			       (unsigned long long)b.fifo[0],
			       (unsigned long long)a.fifo[1],
			       (unsigned long long)b.fifo[1],
			       (unsigned long long)a.fifo[2],
			       (unsigned long long)b.fifo[2],
			       (unsigned long long)a.fifo[3],
			       (unsigned long long)b.fifo[3],
			       (unsigned long long)a.fifo[4],
			       (unsigned long long)b.fifo[4],
			       (unsigned long long)a.fifo[5],
			       (unsigned long long)b.fifo[5],
			       (unsigned long long)a.fifo[6],
			       (unsigned long long)b.fifo[6]);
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
		check(c.z3.compared == c.z3.runs && c.z3.different == 0 &&
			      c.z3.runs == b.z3.runs,
		      what);
		snprintf(
			what, sizeof(what),
			"%s: one run in three compared, the runs between as B's, none different",
			SCENES[s]);
		check(dd.z3.runs == b.z3.runs &&
			      dd.z3.compared == dd.z3.runs / 3 &&
			      dd.z3.different == 0,
		      what);
		snprintf(what, sizeof(what),
			 "%s: the old path no more than A's", SCENES[s]);
		check(b.old_path == a.old_path && c.old_path == a.old_path &&
			      dd.old_path == a.old_path,
		      what);
		/*
		 * what runs: a draw after another of its state but its world,
		 * from the second frame on every list kept
		 */
		const uint64_t per_frame = INST * (1 + STRIPS),
			       most = (FRAMES - 1) * (per_frame - 1);
		snprintf(what, sizeof(what),
			 "%s: the runs taken where they should be", SCENES[s]);
		switch (s) {
		/*
		 * (a point light's choice is the box's in the world: never
		 * armed)
		 */
		case S_LAMP:
			check(b.z3.runs == 0 &&
				      b.z3.refused[WL_D3D8_Z3_UNARMED] > 0,
			      what);
			break;
		/*
		 * (colour 0's range read: the list's and the strips' differ,
		 * the half exact for both: every one runs)
		 */
		case S_HALF:
			check(b.z3.runs >= most &&
				      b.z3.refused[WL_D3D8_Z3_RANGE] == 0 &&
				      state_bytes(&b) <= state_bytes(&a),
			      what);
			break;
		case S_HALFMIX:
			/*
			 * (the strips' lists made at the first frame's sun;
			 * then their range, where the half is not exact as for
			 * the list's, refused for range: begin's lights then,
			 * the processor's)
			 */
			check(b.z3.refused[WL_D3D8_Z3_RANGE] > 0 &&
				      state_bytes(&b) <= state_bytes(&a),
			      what);
			break;
		case S_HALFCLAMP:
			/*
			 * (the bright strips lit by the clamp, armed with their
			 * own range's lights: the next range, though the half
			 * holds for it, refused for range)
			 */
			check(b.z3.runs > 0 &&
				      b.z3.refused[WL_D3D8_Z3_RANGE] >=
					      (FRAMES - 1) * INST &&
				      b.z3.refused[WL_D3D8_Z3_UNARMED] == 0,
			      what);
			break;
		/*
		 * (the alpha reference set to another value for instance 2, and
		 * back for 3: state)
		 */
		case S_AREF:
			check(b.z3.runs > 0 && b.z3.refused[WL_D3D8_Z3_STATE] >=
						       2 * (FRAMES - 1),
			      what);
			break;
		/*
		 * (its copy made again at the first draw after the write:
		 * texture)
		 */
		case S_TEXWRITE:
			check(b.z3.runs > 0 &&
				      b.z3.refused[WL_D3D8_Z3_TEXTURE] >=
					      FRAMES - 1,
			      what);
			break;
		case S_TEX2:
		/*
		 * (every draw a texture other than the last's: the run binds
		 * it)
		 */
		case S_TEX2SUN:
			check(b.z3.runs >= (FRAMES - 1) * per_frame - FRAMES &&
				      b.z3.runs_tex >= most &&
				      b.program_kept == 1,
			      what);
			break;
		case S_TEX2NOKEEP:
			/*
			 * (no program kept, none recorded: a texture other than
			 * the last's refused, never bound by a run; the same
			 * textures' runs need none)
			 */
			check(b.z3.runs_tex == 0 &&
				      b.z3.refused[WL_D3D8_Z3_TEXTURE] >=
					      most / 2 &&
				      b.program_kept == 0,
			      what);
			break;
		/*
		 * (every draw a texture of another scale than the last's:
		 * refused after the combine, never run)
		 */
		case S_TEXFMT:
			check(b.z3.runs == 0 &&
				      b.z3.refused[WL_D3D8_Z3_TEXTURE] >= most,
			      what);
			break;
		/*
		 * (the cull mode set to another at every other instance: state)
		 */
		case S_MIRRORED:
			check(b.z3.runs > 0 &&
				      b.z3.refused[WL_D3D8_Z3_STATE] > 0,
			      what);
			break;
		/*
		 * (the epoch moved, the state set by the other draw: state,
		 * once a frame, besides the clear's)
		 */
		case S_GXTOUCH:
		case S_OTHERDRAW:
			check(b.z3.runs >= most - FRAMES &&
				      b.z3.refused[WL_D3D8_Z3_STATE] >=
					      (FRAMES - 1) + FRAMES,
			      what);
			break;
		/*
		 * (GX written within the lookup: refused there, texture, once a
		 * frame)
		 */
		case S_LOOKTOUCH:
			check(b.z3.runs >= most - FRAMES &&
				      b.z3.refused[WL_D3D8_Z3_TEXTURE] >=
					      FRAMES - 1 &&
				      b.touched == FRAMES,
			      what);
			break;
		/* (the eye space another at instances 2 and 4: eye) */
		case S_EYEFLIP:
			check(b.z3.runs >= most - 2 * FRAMES &&
				      b.z3.refused[WL_D3D8_Z3_EYE] >=
					      2 * (FRAMES - 1),
			      what);
			break;
		/*
		 * (every draw runs; at the instances whose planes rounded apart
		 * the fog sent again)
		 */
		case S_FOGROUND:
			check(b.z3.runs >= most &&
				      b.fog_sent >= 3 * (FRAMES - 1),
			      what);
			break;
		/*
		 * (every draw from the second frame on but the frame's first:
		 * the clear's); GX's state bytes no more
		 */
		default:
			check(b.z3.runs >= most &&
				      state_bytes(&b) <= state_bytes(&a),
			      what);
			break;
		}
	}
}

/*
 * the mutations: each found by the picture or GX's state, and by the dry check
 * (C: every run; D: one in three, chains between)
 */
static void test_mutations(void)
{
	enum {
		/*
		 * (a guard another covers: B's picture and state still A's, the
		 * same runs)
		 */
		BY_C = 1,
		BY_D = 2,
		NOT = 4
	};
	static const struct {
		uint32_t m;
		enum Scene s;
		unsigned int by;
		const char *what;
	} mu[] = {
		{ 1u << 1, S_TEXWRITE, BY_C | BY_D,
		  "a run's textures not looked up" },
		{ 1u << 2, S_UNLIT, BY_C | BY_D,
		  "a run's position matrix moved" },
		{ 1u << 3, S_SUN, BY_C | BY_D,
		  "a run's normal matrix not made" },
		{ 1u << 4, S_AREF, BY_C,
		  "a run that does not ask whether a state changed" },
		{ 1u << 5, S_HALFMIX, BY_C,
		  "a run that does not ask colour 0's range" },
		{ 1u << 6, S_FOGROUND, BY_C | BY_D,
		  "the fog's planes never sent again" },
		{ 1u << 8 | 1u << 13, S_GXTOUCH, BY_C | BY_D,
		  "GX's epoch not asked (GX written between two draws)" },
		{ 1u << 8, S_GXTOUCH, NOT,
		  "GX's epoch not asked before the world's work (asked again after the target's)" },
		{ 1u << 9, S_EYEFLIP, BY_C, "the eye space not asked" },
		{ 1u << 10, S_TEXFMT, BY_C | BY_D,
		  "a texture set to another taken whatever its scale" },
		{ 1u << 11, S_HALFCLAMP, BY_C,
		  "another range taken where the half holds for it but not for begin's" },
		{ 1u << 12, S_FOGROUND, BY_C | BY_D,
		  "a run that does not keep the fog's planes it sent (a run after a run)" },
		{ 1u << 13, S_LOOKTOUCH, BY_C | BY_D,
		  "GX's epoch not asked again after the lookups" },
		{ 1u << 7 | 1u << 4 | 1u << 8 | 1u << 13, S_OTHERDRAW, BY_C,
		  "the draw's number, the state and the epoch not asked" },
		{ 1u << 7, S_OTHERDRAW, NOT,
		  "the draw's number not asked (the state and the epoch cover it)" }
	};
	static uint8_t ref[W * H * 4];
	static struct Run a, b, c, dd, b0;
	char what[240];

	for (unsigned int k = 0; k < ARRAY_SIZE(mu); ++k) {
		run_scene(mu[k].s, WAY_A, &a);
		memcpy(ref, g_frame, sizeof(ref));
		if (mu[k].by & NOT)
			run_scene(mu[k].s, WAY_B, &b0);
		wl_d3d8_z3_mutation = mu[k].m;
		run_scene(mu[k].s, WAY_B, &b);
		const uint32_t px = frame_diff(ref);

		run_scene(mu[k].s, WAY_C, &c);
		run_scene(mu[k].s, WAY_D, &dd);
		wl_d3d8_z3_mutation = 0;
		const long td = trace_diff(&a.trace, &b.trace);
		char why[200];
		int at = 0;

		why[0] = 0;
		for (unsigned int r = 1; r < WL_D3D8_Z3_WHY_COUNT; ++r)
			if (b.z3.refused[r])
				at += snprintf(
					why + at, sizeof(why) - (size_t)at,
					"%s%s %llu", at ? ", " : "",
					wl_d3d8_z3_why_name(r),
					(unsigned long long)b.z3.refused[r]);
		printf("mutation, %s (%s): %u bytes of the picture differ, GX's state differs at primitive %ld (runs %llu, refused: %s); the dry check: compared %llu, different %llu (the first: %s); one in three: compared %llu, different %llu (the first: %s)\n",
		       mu[k].what, SCENES[mu[k].s], px, td,
		       (unsigned long long)b.z3.runs, why[0] ? why : "none",
		       (unsigned long long)c.z3.compared,
		       (unsigned long long)c.z3.different, c.z3.first,
		       (unsigned long long)dd.z3.compared,
		       (unsigned long long)dd.z3.different, dd.z3.first);
		if (mu[k].by & NOT) {
			snprintf(
				what, sizeof(what),
				"the mutation, %s: B's picture and state A's, the same runs as without it",
				mu[k].what);
			check(px == 0 && td < 0 && c.z3.different == 0 &&
				      dd.z3.different == 0 &&
				      b.z3.runs == b0.z3.runs,
			      what);
			continue;
		}
		snprintf(what, sizeof(what),
			 "the mutation, %s: the run's GX state not begin's",
			 mu[k].what);
		check(td >= 0, what);
		if (mu[k].by & BY_C) {
			snprintf(what, sizeof(what),
				 "the mutation, %s: found by the dry check",
				 mu[k].what);
			check(c.z3.different > 0, what);
		}
		if (mu[k].by & BY_D) {
			snprintf(
				what, sizeof(what),
				"the mutation, %s: found by the dry check of one run in three",
				mu[k].what);
			check(dd.z3.different > 0, what);
		}
	}
}

/* units */
static uint64_t g_fake_ns;
static uint64_t fake_now(void)
{
	return g_fake_ns += 1000;
} /* (each read 1 us on: a draw's two reads, 1 us) */
static int fake_draw(void *ctx, int on)
{
	struct GxZone3Stats *z = (struct GxZone3Stats *)ctx;

	z->runs += on != 0; /* (on: a run) */
	return 1;
}

/*
 * zone_draw's clock (gfx_gx_zone.h zone3_clocked, gfx_gx.c's zone_draw once
 * armed): the paused lever's draws counted and timed as the on's, so the A/B's
 * paused windows give the ms a frame its on windows are set against
 */
static void test_clock(void)
{
	struct GxZone3Clock c, c0;
	struct GxZone3Stats z;
	char t[400];

	memset(&c, 0, sizeof(c));
	memset(&z, 0, sizeof(z));
	c0 = c;
	for (int f = 0; f < 4; ++f) {
		const int on = f >= 2;

		for (int k = 0; k < 10; ++k)
			(void)zone3_clocked(&c, &z, on, fake_now, fake_draw,
					    &z);
		zone3_clock_frame(&c, on);
	}
	zone3_clock_text(t, sizeof(t), &c, &c0, 1);
	printf("the clock: %s\n", t);
	check(c.draws[0] == 20 && c.draws[1] == 20 && c.ns[0] == 20000 &&
		      c.ns[1] == 20000 && c.runs[0] == 0 && c.runs[1] == 20 &&
		      c.frames[0] == 2 && c.frames[1] == 2,
	      "the clock: the paused lever's draws counted and timed as the on's");
	check(strstr(t,
		     "on: 2 frames, zone draws 10.0 a frame (runs 10.0), zone_draw 0.01 ms a frame, 1.0 us a draw") !=
			      NULL &&
		      strstr(t,
			     "paused: 2 frames, zone draws 10.0 a frame (runs 0.0), zone_draw 0.01 ms a frame, 1.0 us a draw") !=
			      NULL,
	      "the clock's line: on and paused, each its own");
	struct GxZone3Clock c1 = c;
	(void)zone3_clocked(&c1, &z, 1, NULL, fake_draw, &z);
	check(c1.draws[1] == 21 && c1.ns[1] == 20000,
	      "the clock untimed: counted, no clock read");
}

/*
 * the device's switch: off, a begin keeps no record and nothing runs; on, a
 * begin not direct keeps none either
 */
static void test_switch(void)
{
	static struct Run r;

	memset(&r, 0, sizeof(r));
	g_dim = 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(0);

	wl_host_gx_direct_count_only(true);
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	gxzone_frame();
	const struct ZDraw *z = &g_draws[4];
	const uint32_t n = gxz_vertices(z->prim, z->count), xprim = z->prim + 1;
	WlD3d8DrawStats ds;
	WlD3d8ExtSent sent;
	float world[16];
	unsigned int runs_off = 0, runs_on = 0;

	for (int on = 0; on < 2; ++on) {
		wl_d3d8_external_again_enable(on != 0);
		for (int k = 0; k < 8; ++k) {
			world_of(S_UNLIT, 0, k, world);
			state_of(dev, S_UNLIT, 0, k);
			const struct GfxNative *x = g_zone(z->vb, z->mem,
							   z->size, z->first,
							   z->prim, z->count);
			if (x && zone_ready(x, n, 0x152u, &r.st))
				(void)zone_draw_as_gx(dev, WAY_B, x, xprim, n,
						      world, &r);
		}
		if (!on) {
			wl_d3d8_draw_stats(dev, &ds);
			runs_off = (unsigned int)r.z3.runs;
			check(ds.ext_again_noted == 0 &&
				      !wl_d3d8_external_sent(dev, &sent),
			      "the device's switch off: no begin keeps a record, none armed");
		} else
			runs_on = (unsigned int)(r.z3.runs - runs_off);
	}
	check(runs_off == 0 && runs_on >= 6,
	      "the device's switch: off, nothing runs; on, the runs");
	/*
	 * a begin not direct (gxchars' kind: the arrays given): no record kept
	 */
	wl_d3d8_draw_stats(dev, &ds);
	const uint32_t noted = ds.ext_again_noted;
	WlD3d8External e;

	memset(&e, 0, sizeof(e));
	e.position = rt_guest_base + MEM_B;
	e.position_stride = 36;
	e.texcoord = rt_guest_base + MEM_B + 28;
	e.texcoord_stride = 36;
	e.normal = rt_guest_base + MEM_B + 12;
	e.normal_stride = 36;
	unsigned int why = 0;
	/* (no colour 0: a draw of the arrays, as gxchars') */
	wl_d3d8_set_fvf(dev, 0x112u);
	const bool begun = wl_d3d8_external_begin(dev, &e, &why);

	if (begun)
		wl_d3d8_external_end(dev);
	wl_d3d8_draw_stats(dev, &ds);
	printf("a begin not direct: %s (%s); records %u before, %u after\n",
	       begun ? "begun" : "refused", wl_d3d8_ext_why_name(why), noted,
	       ds.ext_again_noted);
	check(begun && ds.ext_again_noted == noted &&
		      !wl_d3d8_external_sent(dev, &sent),
	      "a begin not direct keeps no record (none armed)");
	wl_host_gx_direct_count_only(false);
	dev_close(dev, 0);
	(void)gxzone_pause(1);
	unsetenv("FFXI_GX_ZONE");
	unsetenv("FFXI_GX_ZONE_BUILD_KB");
	unsetenv("FFXI_GX_ZONE_KB");
}

/* the cost a draw */
static uint64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/*
 * `draws` zone draws of the strip 4, its world changed at each, the state set
 * before each as gfx_gx.c does; count-only (nothing drawn): the device's and
 * the GX layer's own work. Returns the nanoseconds of the draws after the first
 * 64.
 */
static uint64_t bench(enum Scene s, enum DrawWay way, uint32_t draws,
		      struct Run *run)
{
	memset(run, 0, sizeof(*run));
	g_dim = s == S_HALF ? 1 : s == S_HALFMIX ? 2 : s == S_HALFCLAMP ? 3 : 0;
	write_zone();
	setenv("FFXI_GX_ZONE", "1", 1);
	setenv("FFXI_GX_ZONE_BUILD_KB", "8192", 1);
	setenv("FFXI_GX_ZONE_KB", "8192", 1);
	gxzone_setup();
	WlD3d8Device *dev = dev_open(0);

	wl_d3d8_external_again_enable(way == WAY_B);
	wl_host_gx_direct_count_only(true);
	wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
	gxzone_frame();
	const struct ZDraw *z = &g_draws[4];
	const uint32_t n = gxz_vertices(z->prim, z->count), xprim = z->prim + 1;
	uint64_t t = 0;

	for (uint32_t k = 0; k < draws + 64u; ++k) {
		float world[16];

		world_of(s, 0, (int)(k % 7u), world);
		world[12] += 1e-4f * (float)(k & 1023u);
		state_of(dev, s, 0, (int)k);
		const struct GfxNative *x = g_zone(z->vb, z->mem, z->size,
						   z->first, z->prim, z->count);
		if (!x || !zone_ready(x, n, 0x152u, &run->st)) {
			run->old_path++;
			continue;
		}
		if (way == WAY_N)
			continue;
		/*
		 * (timed: the zone draw alone, gfx_gx.c's zone_draw after its
		 * state setting)
		 */
		const uint64_t t0 = now_ns();
		const int drawn =
			zone_draw_as_gx(dev, way, x, xprim, n, world, run);
		t += k >= 64 ? now_ns() - t0 : 0;
		run->old_path += !drawn;
	}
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
		printf("cost a draw, %s: A (begin's) %.0f ns, B (the run's) %.0f ns (%.2fx; runs %llu of %u, the old path %u)\n",
		       SCENES[sc[i]], (double)ta / draws, (double)tb / draws,
		       tb ? (double)ta / (double)tb : 0.0,
		       (unsigned long long)b.z3.runs, draws + 64u, b.old_path);
		check(b.z3.runs >= draws && a.old_path == 0 && b.old_path == 0,
		      "the bench's draws all run (B) and drawn (A)");
	}
}

int main(int argc, char **argv)
{
	rt_guest_base = (unsigned char *)calloc(1, MEM);
	draws_make();
	if (argc == 5 && !strcmp(argv[1], "bench")) {
		/*
		 * (tools/qemu_icount.py: bench <a|b> <scene> <draws>; two sizes
		 * give the cost a draw)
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
		       (unsigned long long)r.z3.runs, r.old_path);
		return 0;
	}
	test_scenes();
	test_mutations();
	test_clock();
	test_switch();
	test_cost();
	printf("gxzone3-test: %d checks, %d failed\n", g_checks, g_fails);
	if (g_fails)
		return 1;
	printf("gxzone3-test: %d checks passed\n", g_checks);
	return 0;
}
