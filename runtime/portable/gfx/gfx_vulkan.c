/*
 * The graphics back end on Vulkan 1.3 (Linux). It implements gfx.h on one
 * VkDevice, with the same model as gfx_metal.m.
 *
 * - Frames: one command buffer at a time, submitted at Present or when the CPU
 *   needs a result. Up to three frames are in flight, each with its own upload
 *   ring. Vertex, index and uniform bytes are copied into the ring per draw, so
 *   the game may rewrite a buffer as soon as a draw returns, as D3D allows. One
 *   timeline semaphore counts submissions. A frame is done when it reaches the
 *   value of its last one.
 * - Rendering is dynamic, with no render pass objects. A pass opens on the
 *   first draw or clear after the targets change. It closes when they change
 *   again, at Present, or for a transfer. A clear of the whole target becomes
 *   the next pass's load op. A partial clear is vkCmdClearAttachments.
 * - Images track their optimal layout (color/depth attachment, transfer, or
 *   shader read-only) and synchronize through targeted Vulkan 1.3 barriers.
 *   Only storage-image passes (GI probe updates) use VK_IMAGE_LAYOUT_GENERAL.
 * - Pipelines come from the generated GLSL (gfx_msl.c, gfx_glsl_generate),
 *   compiled to SPIR-V with glslang on worker threads and cached by key. Depth,
 *   stencil, culling, depth bias and topology are dynamic state, so a key is
 *   the functions, blending and target formats.
 * - Bindings are pushed per draw (VK_KHR_push_descriptor), as Metal sets them:
 *   the uniforms, the four vertex streams as storage buffers (the functions
 *   fetch their own vertices), and the textures.
 * - Textures are device-local images, filled from the ring with a copy. If the
 *   frame has not drawn with the texture yet, the copy goes in a command buffer
 *   submitted ahead of the frame's, so an upload does not break the pass.
 *   Formats Vulkan samples differently (X8, L8, A8, A8L8) are views with a
 *   swizzle. 16-bit color formats are widened to BGRA8 on upload, as on Metal.
 *
 * The rest is ported from gfx_metal.m, with the same CPU side (gfx_scene.c):
 * - Scene effects (gfx_scene_done), sun shadow maps and water: FX_GLSL.
 * - Pass timing (gfx_pass_timing): timestamp queries around each pass, read
 *   when the frame's slot comes round again.
 * - The scene renderer's zone and characters (gfx_world_draw, gfx_chars_draw;
 *   host/scene.c): WORLD_GLSL and CHARS_GLSL, drawn into the game's targets in
 *   its pass.
 * - Sun and moon shadows (gfx_shadow_begin): caster passes between the game's
 *   and at frame end (CAST_GLSL), receivers in SHADOW_GLSL.
 * - Occlusion (SAO_GLSL when the scene is done, AO_GLSL), highlights
 *   (SPEC_GLSL) and lamps (LAMP_GLSL: tiles, cubes at frame end beside the
 *   character shadow layers, glows).
 * - Modern fog (FOG_GLSL, or a volume in the shafts' march with the sun's
 *   cascades).
 * - Post effects on the finished scene: bloom (the scene's additive draws
 *   recorded and drawn again, glow_new), depth of field and sun shafts
 *   (POST_GLSL, SHAFT_GLSL).
 * - The HDR scene (scene_hdr): the world target made float in place, with one
 *   tonemap.
 * - Bounce light (gfx_gi_zone, gfx_gi_frame): Metal's probes as compute passes
 *   with ray queries (GI_KERNELS_GLSL), read by the zone and characters
 *   (GI_GLSL). Occlusion rays trace the same structure.
 */
#include "volk.h" /* Vulkan loaded at run time, not linked to the loader */

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "vk_mem_alloc.h"
#pragma clang diagnostic pop

#include "../cachedir.h"
#include "../gfx.h"
#if defined(GFX_QUEUE)
#define GFX_QUEUE_IMPL
#include "gfx_queue.h"
#endif
#include "gfx_fx.h"
#include "gfx_key.h"
#include "gfx_msl.h"
#include "gfx_scene.h"

#define FRAMES 3
#define GFX_PROBES \
	8 /* reads of one surface per frame that keep their own history */
#define GFX_READBACKS ((FRAMES + 1) * GFX_PROBES)
#define RING_CHUNK (8u << 20)
#define RING_ALIGN 256 /* >= every min*OffsetAlignment a device may ask for */

/* D3DFORMAT values the back end maps */
enum {
	F_A8R8G8B8 = 21,
	F_X8R8G8B8 = 22,
	F_R5G6B5 = 23,
	F_X1R5G5B5 = 24,
	F_A1R5G5B5 = 25,
	F_A4R4G4B4 = 26,
	F_A8 = 28,
	F_L8 = 50,
	F_A8L8 = 51,
	F_V8U8 = 60,
	F_D24S8 = 75,
	F_D24X8 = 77,
	F_D16 = 80,
};
#define FOURCC(a, b, c, d)                                              \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
	 ((uint32_t)(d) << 24))

enum {
	CONV_NONE,
	CONV_565,
	CONV_X555,
	CONV_1555,
	CONV_4444,
	CONV_F16, /* 8-bit target made RGBA16F (scene_hdr): BGRA8 <-> half */
};

/* Bindings of the draw functions' set (gfx_msl.h) */
enum {
	B_U = 0,
	B_STREAM0 = 1,
	B_SHADOW = 5,
	B_RT_OUT = 6, /* ray tracing capture (GfxVsKey.shadow 2): corners out */
	B_RT_C = 7,
	B_TEX0 = 8,
	B_WATER_U = 16,
	B_WATER_COL = 17,
	B_WATER_DEPTH = 18,
	B_RT_IDX = 19,
	B_COUNT = 20,
};

#define VK_CHECK(x)                                                          \
	do {                                                                 \
		VkResult r_ = (x);                                           \
		if (r_ != VK_SUCCESS)                                        \
			fprintf(stderr,                                      \
				"[recomp] gfx: %s failed: %d (%s:%d)\n", #x, \
				(int)r_, __FILE__, __LINE__);                \
	} while (0)

struct GfxTex {
	VkImage img;
	VmaAllocation mem;
	VkImageView view; /* what is sampled: all levels, swizzled if needed */
	VkImageView
		mipview; /* a large target's whole chain, once scene-filtered */
	VkImageView *rtv; /* attachment views per face and level, made lazily */
	VkFormat vf;
	VkImageAspectFlags aspect;
	int type, use, conv;
	uint32_t fmt, w, h, levels;
	uint32_t block; /* bytes per 4x4 block if compressed, else 0 */
	uint32_t texel; /* bytes per texel in Vulkan's layout */
	uint64_t used; /* the last frame serial that referenced it */
	uint64_t rec; /* the command buffer (g_cb_index) that last used it */
	int has_stencil, x8;
	uint32_t mips; /* t->levels, or a whole chain for a large target */
	uint32_t filled; /* the levels uploaded so far, a bit each */
	uint64_t scene; /* mips match level 0 (scene filter); 0 once redrawn */
	/* per-level sampled views, made lazily (AO depth) */
	VkImageView *levelv;
	/*
	 * A render target's depth: the one its first level was last drawn with,
	 * and the one its world casters were last drawn with. The scene effects
	 * read these.
	 */
	struct GfxTex *depth_seen, *depth_world;
	struct GfxTex *rt_prev,
		*rt_next; /* the render targets, for a depth surface's destruction to reach */
	/*
	 * Async readbacks (gfx_tex_read_async): staging buffers and the frame
	 * each was recorded in
	 */
	VkBuffer rb[GFX_READBACKS];
	VmaAllocation rbm[GFX_READBACKS];
	void *rbp[GFX_READBACKS];
	uint32_t rbsize[GFX_READBACKS];
	uint64_t rb_serial[GFX_READBACKS];
	uint32_t rb_face[GFX_READBACKS], rb_level[GFX_READBACKS],
		rb_index[GFX_READBACKS];
	uint64_t rb_frame;
	uint32_t rb_count;
	uint32_t nlayers; /* 2D array layers (shadow maps), else 0 */
	VkImageLayout layout;
	VkPipelineStageFlags2 last_stage;
	VkAccessFlags2 last_access;
	uint32_t bindless; /* 1-based Set 1 bindless slot, 0 unassigned */
};

struct GfxBuf {
	VkBuffer b;
	VmaAllocation mem;
	void *p;
	uint32_t size;
	uint64_t used;
	uint64_t up_last,
		up_prev; /* the frames of its last two uploads (buf_volatile) */
	/*
	 * The bytes it was last filled from, which the caller keeps (gfx.h;
	 * d3d8.c uses the buffer's own memory), as in gfx_d3d12.c. draw_clip0
	 * reads these instead of p, which is write-combined. The sun cache's
	 * copies (cache_copy) still read p. They are made when the scene is
	 * done, and by then the game may have written newer bytes than the draw
	 * used.
	 */
	const uint8_t *cpu;
	uint32_t cpu_size;
};

typedef struct Chunk {
	VkBuffer buf;
	VmaAllocation mem;
	uint8_t *p;
	uint32_t used, size;
} Chunk;

/* What a frame let go of, destroyed once the GPU is past it */
typedef struct Trash {
	int kind; /* 0 image, 1 view, 2 buffer, 3 acceleration structure */
	uint64_t h;
	VmaAllocation mem;
} Trash;

typedef struct Frame {
	Chunk *chunks;
	uint32_t nchunks, cur;
	VkCommandPool pool;
	VkCommandBuffer *cbs;
	uint32_t ncbs, cbs_used;
	uint64_t serial; /* the frame recorded in this slot */
	uint64_t value; /* timeline value of its last submission */
	Trash *trash;
	uint32_t ntrash, cap;
	VkSemaphore acquired; /* swapchain image's, waited on by the present */
} Frame;

static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qfam;
static VmaAllocator g_vma;
static VkPhysicalDeviceProperties g_props;
static int g_has_bc, g_has_aniso, g_has_lines, g_has_mirror_once,
	g_has_large_points;
static int g_has_clamp; /* depth clamp instead of clip (shadow casters) */
static int g_has_rt; /* ray queries and what rt_capture needs (gfx_init) */
static int g_has_bindless; /* Set 1 UPDATE_AFTER_BIND texture/sampler arrays */
static VkDeviceSize g_ubo_align = RING_ALIGN, g_ssbo_align = RING_ALIGN;
static uint32_t g_max_push_desc = 32;
/* VK_GOOGLE_display_timing: when each present reached the display */
static int g_has_timing;
static float g_max_aniso;
/* D24S8/D24X8: D32_SFLOAT_S8_UINT if supported */
static VkFormat g_depth_format;
static PFN_vkCmdPushDescriptorSetKHR p_push;

static VkSemaphore g_tl; /* the timeline: one step per submission */
static uint64_t g_submits;
static Frame g_frames[FRAMES];
static uint32_t g_frame;
static uint64_t g_serial = 1; /* the frame being recorded */
static _Atomic uint64_t g_serial_pub = 1;
static _Atomic int g_dev_ready;
static uint64_t g_completed; /* the last frame the GPU finished */
static int g_frame_open;
static VkCommandBuffer g_cb; /* the frame's commands being recorded */
/*
 * GPU time per pass (gfx_pass_timing). Each timed pass writes a timestamp
 * before and after into the frame's query pool. The frame gets two more: the
 * start of its first command buffer and the end of the present. They are read
 * when the slot comes round again, FRAMES - 1 frames late.
 */
enum { TS_MAX = 128, TS_FRAME = 2 * TS_MAX, TS_QUERIES = TS_FRAME + 2 };
static VkQueryPool g_ts_pool[FRAMES];
static uint8_t
	g_ts_pass[FRAMES]
		 [TS_MAX]; /* each frame's timed passes' GFX_PASS_* in order */
static uint32_t g_ts_n[FRAMES]; /* how many */
/* 0 untimed, 1 reset and start written, 2 end too */
static uint8_t g_ts_state[FRAMES];
static uint64_t
	g_ts_mask; /* the queue's valid timestamp bits; 0: no timestamps */
static double g_ts_period; /* ns a tick */
static int g_pass =
	GFX_PASS_COMP; /* what the next fx_pass or rt_pass times as */
static int g_pass_next =
	-1; /* how the next pass on the game's targets is timed */
static int g_pass_ts = -1; /* the open pass's ts_begin, for its ts_end */
static VkCommandBuffer g_upcb; /* uploads to submit ahead of g_cb */
static uint64_t g_cb_index = 1;
static int g_in_pass, g_dirty;
static int g_up_dirty; /* pending transfer writes in g_upcb */

/*
 * Persistent Set 1 bindless descriptor table for the scene renderer (2D
 * textures, cube maps and samplers). Freed texture slots go through trash() so
 * in-flight frames never see an overwritten descriptor.
 */
enum {
	BINDLESS_TEX_MAX = 8192,
	BINDLESS_CUBE_MAX = 256,
	BINDLESS_SAMP_MAX = 256,
};
static struct {
	VkDescriptorPool pool;
	VkDescriptorSetLayout dsl;
	VkDescriptorSet set;
	uint32_t tex_cap, cube_cap, samp_cap;
	uint32_t tex_next, cube_next, samp_next;
	uint32_t *tex_free, *cube_free;
	uint32_t tex_nfree, cube_nfree;
} g_bindless;

static VkDescriptorSetLayout g_dsl, g_util_dsl;
static VkPipelineLayout g_layout, g_util_layout;
static VkPipelineCache g_vkcache;
static VkBuffer g_dummy;
static VmaAllocation g_dummy_mem;
static GfxTex *g_dummy2d, *g_white2d, *g_dummycube;
static VkSampler g_lin_samp, g_near_samp,
	g_cmp_samp; /* the fixed samplers (gfx_init) */

static GfxTex *g_rt;
static uint32_t g_rt_face, g_rt_level;
static GfxTex *g_ds;
static GfxTex *g_scratch_depth;
static uint32_t g_pending_clear; /* D3DCLEAR flags for the next load ops */
static float g_clear_color[4], g_clear_z;
static uint32_t g_clear_stencil;
static VkPipeline g_bound;
/*
 * The dynamic state draw_encode last set in this command buffer, so unchanged
 * state is not set again. valid is 0 once something else binds a pipeline or a
 * new buffer begins. Setting it all on every draw cost 10-15% of the frame in
 * crowds on RADV (Radeon 8060S).
 */
static struct {
	int valid;
	VkBool32 zt, zw, st, dbe;
	VkCompareOp zop, sop;
	VkStencilOp sf, sp, sz;
	uint32_t sread, swrite, sref;
	VkCullModeFlags cull;
	VkPrimitiveTopology topo;
	float bias;
	VkViewport vp;
	VkRect2D sc;
	VkBuffer ib;
	VkDeviceSize ioff;
	VkIndexType itype;
} g_dyn;

/*
 * Pushed descriptors and last uniform block for draw_encode. valid resets with
 * g_dyn.valid whenever another pipeline layout or pass runs. The last ring
 * slice stays valid for the whole frame (g_serial) and is reused by u_gen.
 */
static struct {
	int valid;
	VkDescriptorBufferInfo u;
	VkDescriptorBufferInfo stream[GFX_NSTREAMS];
	uint8_t stream_set;
	VkDescriptorImageInfo tex[8];
	uint8_t tex_set;
	uint64_t last_u_serial;
	uint64_t last_u_gen;
	size_t last_u_need;
	VkBuffer last_u_buf;
	VkDeviceSize last_u_off;
} g_draw_desc;

static SDL_Window *g_window;
static VkSurfaceKHR g_surface;
static VkSwapchainKHR g_swap;
static VkFormat g_swap_format;
static VkExtent2D g_swap_extent;
static uint32_t g_swap_count;
static VkImage *g_swap_images;
static VkImageView *g_swap_views;
static VkSemaphore
	*g_swap_done; /* per image: its rendering finished, for the present */
static int g_vsync, g_swap_stale;
static VkPipeline g_present_pipe, g_present_cas_pipe, g_overlay_pipe;
static VkFormat g_present_pipe_format;

/* Frame-rate overlay (g_fxs.fps): presents counted over half-second windows */
static uint64_t g_fps_since;
static uint32_t g_fps_frames;
static char g_fps_text[32] = "-- FPS";

/* --- small hash maps (key bytes -> object) --- */
typedef struct MapEnt {
	uint64_t hash;
	void *key;
	size_t klen;
	void *obj;
} MapEnt;

typedef struct Map {
	MapEnt *e;
	uint32_t cap, n;
} Map;

static void *map_get(Map *m, const void *key, size_t klen)
{
	if (!m->cap)
		return NULL;
	uint64_t h = gfx_key_hash(key, klen);
	for (uint32_t i = (uint32_t)h & (m->cap - 1);;
	     i = (i + 1) & (m->cap - 1)) {
		MapEnt *e = &m->e[i];
		if (!e->hash)
			return NULL;
		if (e->hash == h && e->klen == klen &&
		    gfx_key_eq(e->key, key, klen))
			return e->obj;
	}
}

static void map_put(Map *m, const void *key, size_t klen, void *obj)
{
	if ((m->n + 1) * 2 > m->cap) {
		Map old = *m;
		m->cap = m->cap ? m->cap * 2 : 256;
		m->e = (MapEnt *)calloc(m->cap, sizeof *m->e);
		m->n = 0;
		for (uint32_t i = 0; i < old.cap; ++i)
			if (old.e[i].hash) {
				uint32_t j = (uint32_t)old.e[i].hash &
					     (m->cap - 1);
				while (m->e[j].hash)
					j = (j + 1) & (m->cap - 1);
				m->e[j] = old.e[i];
				m->n++;
			}
		free(old.e);
	}
	uint64_t h = gfx_key_hash(key, klen);
	uint32_t j = (uint32_t)h & (m->cap - 1);
	while (m->e[j].hash)
		j = (j + 1) & (m->cap - 1);
	m->e[j].hash = h;
	m->e[j].key = malloc(klen);
	memcpy(m->e[j].key, key, klen);
	m->e[j].klen = klen;
	m->e[j].obj = obj;
	m->n++;
}

static Map g_pipes, g_samplers;

/* --- the frame profile --- */
int gfx_profiling;

typedef struct Prof {
	uint64_t frames, draws, bytes, pipelines, draw_ns, sem_ns, acquire_ns,
		present_ns, since_ns;
	uint64_t shim_ns, probe_ns;
} Prof;

static Prof g_prof;
static _Atomic uint64_t g_prof_front_ns;
static _Atomic uint64_t g_prof_skips[GFX_NSKIPS];
static pthread_t g_present_thread;

uint64_t gfx_now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void gfx_prof_front(uint64_t ns)
{
	atomic_fetch_add_explicit(&g_prof_front_ns, ns, memory_order_relaxed);
}
void gfx_prof_skip(int reason)
{
	if (reason >= 0 && reason < GFX_NSKIPS)
		atomic_fetch_add_explicit(&g_prof_skips[reason], 1,
					  memory_order_relaxed);
}

void gfx_prof_shim(uint64_t ns)
{
	if (pthread_equal(pthread_self(), g_present_thread))
		g_prof.shim_ns += ns;
}

/* Every two seconds at Present: the average frame and where it went */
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
	uint64_t front_ns = atomic_exchange_explicit(&g_prof_front_ns, 0,
						     memory_order_relaxed);
	double front = (double)front_ns * ms, enc = (double)g_prof.draw_ns * ms;
	double sem = (double)g_prof.sem_ns * ms,
	       acq = (double)g_prof.acquire_ns * ms,
	       pres = (double)g_prof.present_ns * ms;
	fprintf(stderr,
		"[gfx] %.1f fps: frame %.2f ms = game %.2f + d3d %.2f (encode %.2f) + present %.2f (gpu wait %.2f, acquire %.2f) | "
		"%.0f draws, %.0f KB up, %llu new pipelines\n",
		f / ((double)(now - g_prof.since_ns) * 1e-9), frame,
		frame - front - pres, front, enc, pres, sem, acq,
		(double)g_prof.draws / f, (double)g_prof.bytes / f / 1024.0,
		(unsigned long long)g_prof.pipelines);
	static const char *const WHY[GFX_NSKIPS] = {
		"no shader",	      "stream>=4",	   "no position",
		"no buffer data",     "range past buffer", "no indices",
		"pipeline not ready", "no target"
	};
	int any = 0;

	for (int i = 0; i < GFX_NSKIPS; ++i) {
		uint64_t sk = atomic_exchange_explicit(&g_prof_skips[i], 0,
						       memory_order_relaxed);

		if (sk)
			fprintf(stderr, "%s%s %llu",
				any++ ? ", " : "[gfx]   skipped draws (2 s): ",
				WHY[i], (unsigned long long)sk);
	}
	if (any)
		fprintf(stderr, "\n");
	memset(&g_prof, 0, sizeof g_prof);
	g_prof.since_ns = now;
}

static _Atomic uint32_t g_failures;

uint32_t gfx_failures(void)
{
	return atomic_load(&g_failures);
}

/*
 * --- host memory buffers the GPU reads (ring, static buffers, readbacks) ---
 */
static int host_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
		       int readback, VkBuffer *b, VmaAllocation *m, void **p)
{
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = size;
	bi.usage = usage;
	VmaAllocationCreateInfo ai = { 0 };
	ai.usage = readback ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST :
			      VMA_MEMORY_USAGE_AUTO;
	ai.flags =
		VMA_ALLOCATION_CREATE_MAPPED_BIT |
		(readback ?
			 VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT :
			 VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
	VmaAllocationInfo info;
	if (vmaCreateBuffer(g_vma, &bi, &ai, b, m, &info) != VK_SUCCESS) {
		fprintf(stderr, "[recomp] gfx: buffer of %llu bytes failed\n",
			(unsigned long long)size);
		return 0;
	}
	*p = info.pMappedData;
	return 1;
}

#define RING_USAGE                            \
	(VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | \
	 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | \
	 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT)

/*
 * --- frames, command buffers and the upload ring ---
 *
 * Destroyed once the frame that may have used it is done. Between frames that
 * is the last frame: g_frame is the next one, whose slot is emptied as it
 * opens, while the two before may still be drawing.
 */
static void trash(int kind, uint64_t h, VmaAllocation mem)
{
	if (!h)
		return;
	Frame *f = &g_frames[g_frame_open ? g_frame :
					    (g_frame + FRAMES - 1) % FRAMES];
	if (f->ntrash == f->cap) {
		f->cap = f->cap ? f->cap * 2 : 64;
		f->trash = (Trash *)realloc(f->trash, f->cap * sizeof(Trash));
	}
	f->trash[f->ntrash++] = (Trash){ kind, h, mem };
}

/*
 * Pipelines built per target format (fmt_build), each on first use. Two formats
 * are kept, so the world target can switch between 8-bit and float (scene_hdr)
 * without rebuilding. A third replaces the older one, whose pipelines are
 * destroyed once the frame is done.
 */
enum {
	FP_FX_COMP, /* the effects' composite and anti-aliasing */
	FP_FX_AA,
	FP_BLOOM_COMP, /* the post effects': screened, added (an HDR scene) */
	FP_BLOOM_ADD,
	FP_DOF_COMP,
	FP_SHAFT_COMP,
	FP_SHAFT_ADD,
	FP_SHAFT_DBG,
	FP_SHAFT_VOL, /* shafts as fog volume: premultiplied over (lazy) */
	FP_FOG, /* the modern fog: over by its alpha */
	FP_GLOW, /* the lamps' glows */
	FP_HDR_COPY, /* the world target into its other format */
	FP_COUNT,
};
static struct {
	VkFormat fmt[2];
	VkPipeline p[2][FP_COUNT];
	uint32_t tried[2], next;
} g_fmtp;
static VkPipeline fmt_build(VkFormat f, int which);

/*
 * Pipeline which (FP_*) for format f. VK_NULL_HANDLE if it failed; it is not
 * tried again.
 */
static VkPipeline fmt_pipe(VkFormat f, int which)
{
	uint32_t i = 0;
	while (i < 2 && !(g_fmtp.fmt[i] == f && f))
		++i;
	if (i == 2) {
		i = g_fmtp.next, g_fmtp.next ^= 1;
		for (int k = 0; k < FP_COUNT; ++k)
			trash(4, (uint64_t)(uintptr_t)g_fmtp.p[i][k], NULL),
				g_fmtp.p[i][k] = VK_NULL_HANDLE;
		g_fmtp.fmt[i] = f, g_fmtp.tried[i] = 0;
	}
	if (!(g_fmtp.tried[i] >> which & 1))
		g_fmtp.tried[i] |= 1u << which,
			g_fmtp.p[i][which] = fmt_build(f, which);
	return g_fmtp.p[i][which];
}

static void empty_trash(Frame *f)
{
	for (uint32_t i = 0; i < f->ntrash; ++i) {
		Trash *t = &f->trash[i];
		if (t->kind == 0)
			vmaDestroyImage(g_vma, (VkImage)(uintptr_t)t->h,
					t->mem);
		else if (t->kind == 1)
			vkDestroyImageView(g_dev, (VkImageView)(uintptr_t)t->h,
					   NULL);
		else if (t->kind == 3)
			vkDestroyAccelerationStructureKHR(
				g_dev,
				(VkAccelerationStructureKHR)(uintptr_t)t->h,
				NULL);
		else if (t->kind == 4)
			vkDestroyPipeline(g_dev, (VkPipeline)(uintptr_t)t->h,
					  NULL);
		else if (t->kind == 5) {
			if (g_bindless.tex_free &&
			    g_bindless.tex_nfree < g_bindless.tex_cap)
				g_bindless.tex_free[g_bindless.tex_nfree++] =
					(uint32_t)t->h;
		} else if (t->kind == 6) {
			if (g_bindless.cube_free &&
			    g_bindless.cube_nfree < g_bindless.cube_cap)
				g_bindless.cube_free[g_bindless.cube_nfree++] =
					(uint32_t)t->h;
		} else
			vmaDestroyBuffer(g_vma, (VkBuffer)(uintptr_t)t->h,
					 t->mem);
	}
	f->ntrash = 0;
}

static void wait_value(uint64_t v)
{
	if (!v)
		return;
	VkSemaphoreWaitInfo wi = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO };
	wi.semaphoreCount = 1;
	wi.pSemaphores = &g_tl;
	wi.pValues = &v;
	VK_CHECK(vkWaitSemaphores(g_dev, &wi, UINT64_MAX));
}

/* The newest frame the GPU has finished */
static uint64_t completed(void)
{
	uint64_t v = 0;
	vkGetSemaphoreCounterValue(g_dev, g_tl, &v);
	for (int i = 0; i < FRAMES; ++i)
		if (g_frames[i].serial && g_frames[i].value &&
		    g_frames[i].value <= v &&
		    g_frames[i].serial > g_completed &&
		    g_frames[i].serial < g_serial)
			g_completed = g_frames[i].serial;
	return g_completed;
}

/* Adds a finished slot's timestamps to the profile's sums. */
static void ts_read(uint32_t slot)
{
	uint32_t n = g_ts_n[slot];
	int state = g_ts_state[slot];
	g_ts_n[slot] = 0, g_ts_state[slot] = 0;
	if (!state)
		return;
	uint64_t t[TS_QUERIES];
	if (n &&
	    vkGetQueryPoolResults(g_dev, g_ts_pool[slot], 0, 2 * n,
				  2 * n * sizeof(uint64_t), t, sizeof(uint64_t),
				  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
		/* as gfx_metal.m: from its start or last pass's end */
		uint64_t last = 0;
		for (uint32_t i = 0; i < n; ++i) {
			uint64_t a = t[2 * i] & g_ts_mask,
				 z = t[2 * i + 1] & g_ts_mask;
			if (a < last)
				a = last;
			if (z > a)
				gfx_pass_add(g_ts_pass[slot][i],
					     (uint64_t)((double)(z - a) *
							g_ts_period));
			if (z > last)
				last = z;
		}
	}
	if (state == 2 &&
	    vkGetQueryPoolResults(g_dev, g_ts_pool[slot], TS_FRAME, 2,
				  2 * sizeof(uint64_t), t, sizeof(uint64_t),
				  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
		uint64_t a = t[0] & g_ts_mask, z = t[1] & g_ts_mask;
		if (z > a)
			gfx_pass_gpu((uint64_t)((double)(z - a) * g_ts_period));
	}
	gfx_pass_frame();
}

/*
 * Starts the frame's first command buffer: resets its pool (outside a pass) and
 * writes the frame's start.
 */
static void ts_frame_start(VkCommandBuffer cb)
{
	if (g_ts_state[g_frame] || !gfx_pass_timing_on())
		return;
	if (!g_ts_mask) {
		static int said;
		if (!said++)
			fprintf(stderr,
				"[recomp] gfx: no GPU timestamps on this queue: no time per pass in the profile\n");
		return;
	}
	vkCmdResetQueryPool(cb, g_ts_pool[g_frame], 0, TS_QUERIES);
	vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			    g_ts_pool[g_frame], TS_FRAME);
	g_ts_state[g_frame] = 1;
}

/*
 * Starts a timed pass, before it begins rendering and after gpu_sync's barrier.
 * Returns its index for ts_end, or -1 if untimed.
 */
static int ts_begin(VkCommandBuffer cb, int pass)
{
	uint32_t i = g_ts_n[g_frame];
	if (g_ts_state[g_frame] != 1 || i >= TS_MAX)
		return -1;
	vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
			    g_ts_pool[g_frame], 2 * i);
	g_ts_pass[g_frame][i] = (uint8_t)pass;
	g_ts_n[g_frame] = i + 1;
	return (int)i;
}

/* Ends a timed pass, after its rendering ends. */
static void ts_end(VkCommandBuffer cb, int i)
{
	if (i >= 0)
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
				    g_ts_pool[g_frame], 2 * (uint32_t)i + 1);
}

/*
 * FFXI_GPU_TIMES=<path>: GPU time per group of draws. A timestamp is written
 * whenever the game's draw call site changes (GfxDraw.site) and around the back
 * end's own passes. Each second, <path> gets the time and draw count per site.
 * It is a probe for the draw census. When off, it costs one test per draw.
 */
#define GT_MAX 4096
enum {
	GT_FRAME = 1,
	GT_FX,
	GT_SUN,
	GT_MIPS,
	GT_PRESENT,
	GT_END,
	GT_COPY,
	GT_WATER,
	GT_FXP = 16
};
typedef struct {
	VkQueryPool pool;
	uint32_t n;
	uint64_t tag[GT_MAX];
	uint32_t draws[GT_MAX];
} GtFrame;
typedef struct {
	uint64_t tag, ns;
	uint32_t draws, segs, used;
} GtSum;
static int g_gt_on = -1;
static FILE *g_gt_out;
static GtFrame g_gt[FRAMES];
static uint64_t g_gt_last, g_gt_frames, g_gt_frame_ns;
static GtSum g_gt_sum[16384];
static double g_gt_next;

static int gt_enabled(void)
{
	if (g_gt_on < 0) {
		const char *p = getenv("FFXI_GPU_TIMES");
		g_gt_on = p && *p && (g_gt_out = fopen(p, "w")) != NULL;
	}
	return g_gt_on;
}

static double gt_epoch(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void gt_add(uint64_t tag, uint64_t ns, uint32_t draws)
{
	uint32_t h = (uint32_t)((tag * 0x9E3779B97F4A7C15ull) >> 50) & 16383u;
	/* all slots taken this second: sample dropped */
	for (uint32_t k = 0; g_gt_sum[h].used && g_gt_sum[h].tag != tag;
	     ++k, h = (h + 1) & 16383u)
		if (k == 16383u)
			return;
	GtSum *e = &g_gt_sum[h];
	e->used = 1, e->tag = tag, e->ns += ns, e->draws += draws, e->segs++;
}

/*
 * Reads the slot's timestamps from its last frame, which the GPU has finished.
 */
static void gt_collect(void)
{
	GtFrame *t = &g_gt[g_frame];
	static uint64_t v[GT_MAX];
	if (t->n >= 2 &&
	    vkGetQueryPoolResults(g_dev, t->pool, 0, t->n, t->n * sizeof v[0],
				  v, sizeof v[0],
				  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
		double per = g_props.limits.timestampPeriod;
		for (uint32_t i = 0; i < t->n; ++i)
			v[i] &= g_ts_mask; /* the queue's valid bits only */
		for (uint32_t i = 0; i + 1 < t->n; ++i)
			gt_add(t->tag[i],
			       v[i + 1] > v[i] ?
				       (uint64_t)((v[i + 1] - v[i]) * per) :
				       0,
			       t->draws[i]);
		g_gt_frame_ns +=
			v[t->n - 1] > v[0] ?
				(uint64_t)((v[t->n - 1] - v[0]) * per) :
				0,
			g_gt_frames++;
	}
	if (t->n)
		vkResetQueryPool(g_dev, t->pool, 0, t->n);
	t->n = 0;
	double now = gt_epoch();
	if (now < g_gt_next)
		return;
	g_gt_next = now + 1.0;
	fprintf(g_gt_out, "t %.3f frames %llu gpu_ms %.3f\n", now,
		(unsigned long long)g_gt_frames, g_gt_frame_ns / 1e6);
	for (uint32_t i = 0; i < 16384; ++i)
		if (g_gt_sum[i].used)
			fprintf(g_gt_out, "%016llx %llu %u %u\n",
				(unsigned long long)g_gt_sum[i].tag,
				(unsigned long long)g_gt_sum[i].ns,
				g_gt_sum[i].draws, g_gt_sum[i].segs);
	fflush(g_gt_out);
	memset(g_gt_sum, 0, sizeof g_gt_sum);
	g_gt_frames = g_gt_frame_ns = 0;
}

static void frame_begin(void)
{
	if (g_frame_open)
		return;
	Frame *f = &g_frames[g_frame];
	uint64_t t0 = gfx_profiling || gfx_tracing ? gfx_now_ns() : 0;
	wait_value(f->value);
	if (gfx_profiling)
		g_prof.sem_ns += gfx_now_ns() - t0;
	if (gfx_tracing)
		gfx_trace.gpu_wait_ns += gfx_now_ns() - t0;
	ts_read(g_frame);
	if (g_gt_on > 0)
		gt_collect();
	completed();
	empty_trash(f);
	if (f->cbs_used)
		VK_CHECK(vkResetCommandPool(g_dev, f->pool, 0));
	f->cbs_used = 0;
	for (uint32_t i = 0; i < f->nchunks; ++i)
		f->chunks[i].used = 0;
	f->cur = 0;
	f->serial = g_serial;
	f->value = 0;
	g_draw_desc.last_u_gen = 0;
	g_draw_desc.last_u_serial = 0;
	g_frame_open = 1;
}

static uint32_t layers(const GfxTex *t);

static void full_barrier(VkCommandBuffer cb)
{
	VkMemoryBarrier2 m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
	VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

	m.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	m.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
	m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT |
			  VK_ACCESS_2_MEMORY_WRITE_BIT;
	di.memoryBarrierCount = 1;
	di.pMemoryBarriers = &m;
	vkCmdPipelineBarrier2(cb, &di);
}

static void mem_barrier2(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage,
			 VkAccessFlags2 src_access,
			 VkPipelineStageFlags2 dst_stage,
			 VkAccessFlags2 dst_access)
{
	VkMemoryBarrier2 m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
	VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

	m.srcStageMask = src_stage;
	m.srcAccessMask = src_access;
	m.dstStageMask = dst_stage;
	m.dstAccessMask = dst_access;
	di.memoryBarrierCount = 1;
	di.pMemoryBarriers = &m;
	vkCmdPipelineBarrier2(cb, &di);
}

static void
tex_transition_range(VkCommandBuffer cb, GfxTex *t, VkImageLayout old_layout,
		     VkImageLayout new_layout, VkPipelineStageFlags2 src_stage,
		     VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
		     VkAccessFlags2 dst_access, uint32_t level0,
		     uint32_t nlevels)
{
	VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
	VkImageSubresourceRange sr = { t->aspect, level0, nlevels, 0,
				       layers(t) };
	VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

	b.srcStageMask = src_stage ? src_stage :
				     VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = old_layout;
	b.newLayout = new_layout;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = t->img;
	b.subresourceRange = sr;
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cb, &di);
}

static const VkAccessFlags2 WRITE_ACCESS_BITS =
	VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
	VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
	VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
	VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

/*
 * Transitions t to new_layout with targeted Vulkan 1.3 stage/access masks.
 * Skips the barrier for read-after-read in the same layout.
 */
static void tex_transition(VkCommandBuffer cb, GfxTex *t,
			   VkImageLayout new_layout,
			   VkPipelineStageFlags2 dst_stage,
			   VkAccessFlags2 dst_access)
{
	int write_hazard, dst_writes;

	if (!t)
		return;
	write_hazard = (t->last_access & WRITE_ACCESS_BITS) != 0;
	dst_writes = (dst_access & WRITE_ACCESS_BITS) != 0;
	if (t->layout == new_layout && !write_hazard && !dst_writes) {
		t->last_stage |= dst_stage;
		t->last_access |= dst_access;
		return;
	}
	tex_transition_range(cb, t, t->layout, new_layout, t->last_stage,
			     write_hazard ? t->last_access : 0, dst_stage,
			     dst_access, 0, t->mips);
	t->layout = new_layout;
	t->last_stage = dst_stage;
	t->last_access = dst_access;
}

static void bindless_drop(GfxTex *t)
{
	if (!t || !t->bindless)
		return;
	trash(t->type == GFX_TEX_CUBE ? 6 : 5, t->bindless, NULL);
	t->bindless = 0;
}

static uint32_t bindless_tex(GfxTex *t)
{
	VkDescriptorImageInfo ii = { VK_NULL_HANDLE, VK_NULL_HANDLE,
				     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	uint32_t slot = 0;
	int cube;

	if (!g_has_bindless || !t || !t->view || !g_bindless.set)
		return 0;
	if (t->bindless)
		return t->bindless;
	cube = t->type == GFX_TEX_CUBE;
	if (cube) {
		if (g_bindless.cube_nfree)
			slot = g_bindless.cube_free[--g_bindless.cube_nfree];
		else if (g_bindless.cube_next < g_bindless.cube_cap)
			slot = g_bindless.cube_next++;
	} else {
		if (g_bindless.tex_nfree)
			slot = g_bindless.tex_free[--g_bindless.tex_nfree];
		else if (g_bindless.tex_next < g_bindless.tex_cap)
			slot = g_bindless.tex_next++;
	}
	if (!slot)
		return 0;
	ii.imageView = t->view;
	w.dstSet = g_bindless.set;
	w.dstBinding = cube ? 1 : 0;
	w.dstArrayElement = slot;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	w.pImageInfo = &ii;
	vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
	t->bindless = slot;
	return slot;
}

static inline uint32_t bindless_tex_fast(GfxTex *t)
{
	return t && t->bindless ? t->bindless : bindless_tex(t);
}

static uint32_t bindless_samp_reg(VkSampler s)
{
	VkDescriptorImageInfo ii = { s, VK_NULL_HANDLE,
				     VK_IMAGE_LAYOUT_UNDEFINED };
	VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	uint32_t slot;

	if (!g_has_bindless || !s || !g_bindless.set)
		return 0;
	if (g_bindless.samp_next >= g_bindless.samp_cap)
		return 0;
	slot = g_bindless.samp_next++;
	w.dstSet = g_bindless.set;
	w.dstBinding = 2;
	w.dstArrayElement = slot;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	w.pImageInfo = &ii;
	vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
	return slot;
}

static const VkStructureType BFI_STYPE =
	VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
static const VkStructureType AS_COPY_STYPE =
	VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR;
static const VkDescriptorType COMB_SAMP_TYPE =
	VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
static const VkPipelineStageFlags2 AS_BUILD_ST =
	VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
static const VkPipelineStageFlags2 AS_COPY_ST =
	VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_COPY_BIT_KHR;
static const VkAccessFlags2 AS_WR_AC =
	VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
static const VkAccessFlags2 AS_RD_AC =
	VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;

static void bindless_init(void)
{
	if (!g_has_bindless)
		return;
	VkDescriptorSetLayoutBinding b[3] = {
		{ 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_bindless.tex_cap,
		  VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
		{ 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g_bindless.cube_cap,
		  VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
		{ 2, VK_DESCRIPTOR_TYPE_SAMPLER, g_bindless.samp_cap,
		  VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
	};
	VkDescriptorBindingFlags bf[3] = {
		VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
			VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
		VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
			VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
		VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
			VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
	};
	VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = { BFI_STYPE };
	VkDescriptorSetLayoutCreateInfo dl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};

	bfi.bindingCount = 3;
	bfi.pBindingFlags = bf;
	dl.pNext = &bfi;
	dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
	dl.bindingCount = 3;
	dl.pBindings = b;
	if (vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_bindless.dsl) !=
	    VK_SUCCESS) {
		g_has_bindless = 0;
		return;
	}
	VkDescriptorPoolSize ps[2] = {
		{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
		  g_bindless.tex_cap + g_bindless.cube_cap },
		{ VK_DESCRIPTOR_TYPE_SAMPLER, g_bindless.samp_cap },
	};
	VkDescriptorPoolCreateInfo pi = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO
	};
	pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
	pi.maxSets = 1, pi.poolSizeCount = 2, pi.pPoolSizes = ps;
	if (vkCreateDescriptorPool(g_dev, &pi, NULL, &g_bindless.pool) !=
	    VK_SUCCESS) {
		g_has_bindless = 0;
		return;
	}
	VkDescriptorSetAllocateInfo ai = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO
	};
	ai.descriptorPool = g_bindless.pool, ai.descriptorSetCount = 1,
	ai.pSetLayouts = &g_bindless.dsl;
	if (vkAllocateDescriptorSets(g_dev, &ai, &g_bindless.set) !=
	    VK_SUCCESS) {
		g_has_bindless = 0;
		return;
	}
	g_bindless.tex_free = (uint32_t *)malloc(g_bindless.tex_cap * 4u);
	g_bindless.cube_free = (uint32_t *)malloc(g_bindless.cube_cap * 4u);
	/* Slot 0 is reserved for dummy2d, dummycube and g_lin_samp. */
	g_bindless.tex_next = 1;
	g_bindless.cube_next = 1;
	g_bindless.samp_next = 0;
	VkDescriptorImageInfo di[3] = {
		{ VK_NULL_HANDLE, g_dummy2d->view,
		  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
		{ VK_NULL_HANDLE, g_dummycube->view,
		  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
		{ g_lin_samp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED },
	};
	VkWriteDescriptorSet w[3] = {
		{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET },
		{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET },
		{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET },
	};
	w[0].dstSet = g_bindless.set, w[0].dstBinding = 0,
	w[0].descriptorCount = 1,
	w[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
	w[0].pImageInfo = &di[0];
	w[1].dstSet = g_bindless.set, w[1].dstBinding = 1,
	w[1].descriptorCount = 1,
	w[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
	w[1].pImageInfo = &di[1];
	w[2].dstSet = g_bindless.set, w[2].dstBinding = 2,
	w[2].descriptorCount = 1,
	w[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
	w[2].pImageInfo = &di[2];
	vkUpdateDescriptorSets(g_dev, 3, w, 0, NULL);
	g_bindless.samp_next = 1;
}

static VkCommandBuffer new_cb(void)
{
	frame_begin();
	Frame *f = &g_frames[g_frame];
	if (f->cbs_used == f->ncbs) {
		f->cbs = (VkCommandBuffer *)realloc(
			f->cbs, (f->ncbs + 4) * sizeof(VkCommandBuffer));
		VkCommandBufferAllocateInfo ai = {
			VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO
		};
		ai.commandPool = f->pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 4;
		VK_CHECK(
			vkAllocateCommandBuffers(g_dev, &ai, f->cbs + f->ncbs));
		f->ncbs += 4;
	}
	VkCommandBuffer cb = f->cbs[f->cbs_used++];
	VkCommandBufferBeginInfo bi = {
		VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO
	};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VK_CHECK(vkBeginCommandBuffer(cb, &bi));
	return cb;
}

static void gt_mark(uint64_t tag);

/* The frame's command buffer, begun */
static VkCommandBuffer cmd(void)
{
	if (!g_cb) {
		g_cb = new_cb();
		g_dirty = 0;
		g_bound = VK_NULL_HANDLE, g_dyn.valid = 0;
		ts_frame_start(g_cb);
		if (g_gt_on > 0 && !g_gt[g_frame].n)
			gt_mark(GT_FRAME);
	}
	return g_cb;
}

/* Writes a timestamp. What follows, up to the next one, counts for tag. */
static void gt_mark(uint64_t tag)
{
	if (!g_ts_mask) /* the queue has no timestamps (none valid when the device was set up) */
	{
		g_gt_on = 0;
		fprintf(stderr,
			"[recomp] gfx: no GPU timestamps on this queue: FFXI_GPU_TIMES off\n");
		return;
	}
	VkCommandBuffer cb = cmd();
	GtFrame *t = &g_gt[g_frame];
	if (!t->pool) {
		VkQueryPoolCreateInfo qi = {
			VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO
		};
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
		qi.queryCount = GT_MAX;
		VK_CHECK(vkCreateQueryPool(g_dev, &qi, NULL, &t->pool));
		vkResetQueryPool(g_dev, t->pool, 0, GT_MAX);
	}
	if (t->n >= GT_MAX - 1 && tag != GT_END)
		return; /* the rest of the frame goes to the last one */
	if (t->n == GT_MAX)
		return;
	vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, t->pool,
			    t->n);
	t->tag[t->n] = tag, t->draws[t->n] = 0, t->n++;
	g_gt_last = tag;
}

/*
 * The uploads' command buffer. It is submitted just before the frame's, so it
 * may only touch what the frame's commands so far have not.
 */
static VkCommandBuffer upcmd(void)
{
	if (!g_upcb) {
		g_upcb = new_cb();
		g_up_dirty = 0;
	}
	return g_upcb;
}

/*
 * Ensures the frame's command buffer is begun. Per-resource layout transitions
 * and targeted barriers handle pass synchronization; full_barrier is only used
 * when a caller explicitly marks g_dirty.
 */
static void gpu_sync(void)
{
	VkCommandBuffer cb = cmd();
	if (g_dirty)
		full_barrier(cb), g_dirty = 0;
}

/* n bytes of this frame's ring, with the buffer and offset for binding */
/* the last ring() chunk: its bytes and size */
static const uint8_t *g_ring_base;
static uint32_t g_ring_size;

static void *ring(size_t n, size_t align, VkBuffer *buf, VkDeviceSize *off)
{
	frame_begin();
	Frame *f = &g_frames[g_frame];
	if (align < 16)
		align = 16;
	for (;; f->cur++) {
		if (f->cur == f->nchunks) {
			uint32_t size = n + align > RING_CHUNK ?
						(uint32_t)(n + align) :
						RING_CHUNK;
			f->chunks = (Chunk *)realloc(
				f->chunks, (f->nchunks + 1) * sizeof(Chunk));
			Chunk *c = &f->chunks[f->nchunks];
			memset(c, 0, sizeof *c);
			void *p = NULL;
			host_buffer(size, RING_USAGE, 0, &c->buf, &c->mem, &p);
			c->p = (uint8_t *)p;
			c->size = size;
			f->nchunks++;
		}
		Chunk *c = &f->chunks[f->cur];
		uint32_t at = (uint32_t)((c->used + align - 1) & ~(align - 1));
		if (at + n <= c->size) {
			c->used = at + (uint32_t)n;
			g_prof.bytes += n;
			*buf = c->buf;
			*off = at;
			g_ring_base = c->p, g_ring_size = c->size;
			return c->p + at;
		}
	}
}

/*
 * Allocates need bytes in the ring while guaranteeing view_size bytes remain
 * in the chunk so a larger static UBO descriptor range stays in bounds.
 */
static void *ring_ubo(size_t need, size_t view_size, VkBuffer *buf,
		      VkDeviceSize *off)
{
	Frame *f;
	size_t align, reserve;

	frame_begin();
	f = &g_frames[g_frame];
	align = (size_t)g_ubo_align;
	if (align < 64)
		align = 64;
	reserve = view_size > need ? view_size : need;
	for (;; f->cur++) {
		Chunk *c;
		uint32_t at;

		if (f->cur == f->nchunks) {
			uint32_t size = reserve + align > RING_CHUNK ?
						(uint32_t)(reserve + align) :
						RING_CHUNK;
			void *p = NULL;

			f->chunks = (Chunk *)realloc(
				f->chunks, (f->nchunks + 1) * sizeof(Chunk));
			c = &f->chunks[f->nchunks];
			memset(c, 0, sizeof(*c));
			host_buffer(size, RING_USAGE, 0, &c->buf, &c->mem, &p);
			c->p = (uint8_t *)p;
			c->size = size;
			f->nchunks++;
		}
		c = &f->chunks[f->cur];
		at = (uint32_t)((c->used + align - 1) & ~(align - 1));
		if (at + reserve <= c->size) {
			c->used = at + (uint32_t)need;
			g_prof.bytes += need;
			*buf = c->buf;
			*off = at;
			g_ring_base = c->p;
			g_ring_size = c->size;
			return c->p + at;
		}
	}
}

/* Copies n bytes of p into the ring as a uniform or storage binding. */
static VkDescriptorBufferInfo ring_put(const void *p, size_t n)
{
	VkDescriptorBufferInfo bi = { VK_NULL_HANDLE, 0, n };
	size_t align = (size_t)(g_ubo_align > g_ssbo_align ? g_ubo_align :
							     g_ssbo_align);
	if (align < 64)
		align = 64;
	memcpy(ring(n, align, &bi.buffer, &bi.offset), p, n);
	return bi;
}

/*
 * Like ring_put, but puts the bytes once a frame while they stay the same. The
 * scene renderer's zone and character batches share these uniforms. k holds the
 * last put and its bytes.
 */
typedef struct RingSame {
	uint64_t serial;
	VkDescriptorBufferInfo bi;
	uint8_t last[1536];
} RingSame;

static VkDescriptorBufferInfo ring_same(RingSame *k, const void *p, size_t n)
{
	if (n > sizeof k->last)
		return ring_put(p, n);
	if (k->serial != g_serial || k->bi.range != n || memcmp(k->last, p, n))
		k->bi = ring_put(p, n), memcpy(k->last, p, n),
		k->serial = g_serial;
	return k->bi;
}

static void end_pass(void)
{
	if (g_in_pass) {
		vkCmdEndRendering(g_cb);
		g_in_pass = 0;
		if (g_pass_ts >= 0)
			ts_end(g_cb, g_pass_ts), g_pass_ts = -1;
	}
}

static void tex_sample(GfxTex *t)
{
	if (!t || (t->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
		   !(t->last_access & WRITE_ACCESS_BITS)))
		return;
	end_pass();
	tex_transition(cmd(), t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

static inline void tex_sample_fast(GfxTex *t)
{
	if (t && (t->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
		  (t->last_access & WRITE_ACCESS_BITS)))
		tex_sample(t);
}

static int begin_pass(void);

/*
 * Closes the pass. If a clear is still pending, opens a pass first so the clear
 * happens before what comes next (a copy, a readback, other targets).
 */
static void flush_pass(void)
{
	if (g_pending_clear)
		begin_pass();
	end_pass();
}

/*
 * Submits the uploads first, then the frame's commands. wait_sem and signal_sem
 * are the present's binary semaphores.
 */
static void submit_ex(int wait, VkSemaphore wait_sem, VkSemaphore signal_sem)
{
	flush_pass();
	VkCommandBuffer cbs[2];
	uint32_t n = 0;
	if (g_upcb) {
		if (g_up_dirty) {
			VkPipelineStageFlags2 dst_st =
				VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT |
				VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
				VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
				VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			VkAccessFlags2 dst_ac = VK_ACCESS_2_INDEX_READ_BIT |
						VK_ACCESS_2_SHADER_READ_BIT;

			mem_barrier2(g_upcb, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				     VK_ACCESS_2_TRANSFER_WRITE_BIT, dst_st,
				     dst_ac);
			g_up_dirty = 0;
		}
		VK_CHECK(vkEndCommandBuffer(g_upcb));
		cbs[n++] = g_upcb;
	}
	if (g_cb) {
		VK_CHECK(vkEndCommandBuffer(g_cb));
		cbs[n++] = g_cb;
	}
	if (!n && !wait_sem && !signal_sem)
		return;
	uint64_t value = ++g_submits;
	uint64_t values[2] = { value, 0 };
	VkSemaphore sig[2] = { g_tl, signal_sem };
	VkTimelineSemaphoreSubmitInfo ti = {
		VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO
	};
	ti.signalSemaphoreValueCount = signal_sem ? 2 : 1;
	ti.pSignalSemaphoreValues = values;
	uint64_t wait_values[1] = { 0 };
	ti.waitSemaphoreValueCount = wait_sem ? 1 : 0;
	ti.pWaitSemaphoreValues = wait_values;
	VkPipelineStageFlags stage =
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	si.pNext = &ti;
	si.commandBufferCount = n;
	si.pCommandBuffers = cbs;
	si.signalSemaphoreCount = signal_sem ? 2 : 1;
	si.pSignalSemaphores = sig;
	si.waitSemaphoreCount = wait_sem ? 1 : 0;
	si.pWaitSemaphores = &wait_sem;
	si.pWaitDstStageMask = &stage;
	VK_CHECK(vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE));
	g_frames[g_frame].value = value;
	g_cb = g_upcb = VK_NULL_HANDLE;
	g_cb_index++;
	if (wait)
		wait_value(value);
}

static void submit(int wait)
{
	submit_ex(wait, VK_NULL_HANDLE, VK_NULL_HANDLE);
}

/* --- formats --- */
static VkFormat vk_format(uint32_t fmt, int use, int *conv, uint32_t *block,
			  uint32_t *texel, VkComponentMapping *sw)
{
	*conv = CONV_NONE, *block = 0, *texel = 4;
	*sw = (VkComponentMapping){ VK_COMPONENT_SWIZZLE_IDENTITY,
				    VK_COMPONENT_SWIZZLE_IDENTITY,
				    VK_COMPONENT_SWIZZLE_IDENTITY,
				    VK_COMPONENT_SWIZZLE_IDENTITY };
	if (use == GFX_USE_DEPTH)
		return fmt == F_D16 ? VK_FORMAT_D16_UNORM : g_depth_format;
	switch (fmt) {
	case F_A8R8G8B8:
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_X8R8G8B8:
		sw->a = VK_COMPONENT_SWIZZLE_ONE;
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_R5G6B5:
		*conv = CONV_565;
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_X1R5G5B5:
		*conv = CONV_X555;
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_A1R5G5B5:
		*conv = CONV_1555;
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_A4R4G4B4:
		*conv = CONV_4444;
		return VK_FORMAT_B8G8R8A8_UNORM;
	case F_A8:
		*texel = 1;
		*sw = (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ZERO,
					    VK_COMPONENT_SWIZZLE_ZERO,
					    VK_COMPONENT_SWIZZLE_ZERO,
					    VK_COMPONENT_SWIZZLE_R };
		return VK_FORMAT_R8_UNORM;
	case F_L8:
		*texel = 1;
		*sw = (VkComponentMapping){ VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_ONE };
		return VK_FORMAT_R8_UNORM;
	case F_A8L8:
		*texel = 2;
		*sw = (VkComponentMapping){ VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_R,
					    VK_COMPONENT_SWIZZLE_G };
		return VK_FORMAT_R8G8_UNORM;
	case F_V8U8:
		*texel = 2;
		return VK_FORMAT_R8G8_SNORM;
	}
	if (fmt == FOURCC('D', 'X', 'T', '1'))
		return *block = 8, VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	if (fmt == FOURCC('D', 'X', 'T', '2') ||
	    fmt == FOURCC('D', 'X', 'T', '3'))
		return *block = 16, VK_FORMAT_BC2_UNORM_BLOCK;
	if (fmt == FOURCC('D', 'X', 'T', '4') ||
	    fmt == FOURCC('D', 'X', 'T', '5'))
		return *block = 16, VK_FORMAT_BC3_UNORM_BLOCK;
	return VK_FORMAT_B8G8R8A8_UNORM;
}

static uint32_t d3d_bpp(uint32_t fmt)
{
	switch (fmt) {
	case F_A8:
	case F_L8:
		return 1;
	case F_R5G6B5:
	case F_X1R5G5B5:
	case F_A1R5G5B5:
	case F_A4R4G4B4:
	case F_A8L8:
	case F_V8U8:
		return 2;
	default:
		return 4;
	}
}

static uint32_t expand(uint32_t v, int bits)
{
	return bits == 1 ? (v ? 255u : 0u) :
			   (v << (8 - bits)) |
				   (v >> (2 * bits - 8 > 0 ? 2 * bits - 8 : 0));
}

static uint16_t f16_from_unit(uint32_t v) /* 0..255 / 255 as a half float */
{
	if (!v)
		return 0;
	float f = (float)v / 255.0f;
	int e;
	float m = frexpf(f, &e); /* f = m * 2^e, m in [0.5, 1) */
	if (e < -13) /* (a subnormal half; 1/255 isn't one) */
		return (uint16_t)lrintf(f * 16777216.0f);
	return (uint16_t)(((uint32_t)(e + 14) << 10) +
			  ((uint32_t)lrintf(m * 2048.0f) -
			   1024u)); /* (a carry: the next exponent) */
}

static uint8_t
unit_from_f16(uint16_t h) /* a half float saturated to 0..1, as a byte */
{
	uint32_t e = h >> 10 & 31, m = h & 1023;
	if (h & 0x8000)
		return 0;
	if (e == 31)
		return m ? 0 : 255;
	float f = e ? ldexpf((float)(m | 1024), (int)e - 25) :
		      ldexpf((float)m, -24);
	return f >= 1.0f ? 255 : (uint8_t)lrintf(f * 255.0f);
}

/*
 * Converts one row of a 16-bit D3D format to BGRA8 (CONV_F16: BGRA8 to
 * RGBA16F).
 */
static void convert_row(int conv, const uint8_t *src, uint8_t *dst, uint32_t w)
{
	if (conv == CONV_F16) {
		for (uint32_t x = 0; x < w; ++x) {
			const uint8_t *p = src + 4 * x;
			uint16_t *d = (uint16_t *)(dst + 8 * x);
			d[0] = f16_from_unit(p[2]), d[1] = f16_from_unit(p[1]),
			d[2] = f16_from_unit(p[0]), d[3] = f16_from_unit(p[3]);
		}
		return;
	}
	for (uint32_t x = 0; x < w; ++x) {
		uint32_t p = (uint32_t)src[2 * x] |
			     ((uint32_t)src[2 * x + 1] << 8),
			 r, g, b, a;
		switch (conv) {
		case CONV_565:
			r = expand(p >> 11, 5), g = expand((p >> 5) & 63, 6),
			b = expand(p & 31, 5), a = 255;
			break;
		case CONV_X555:
			r = expand((p >> 10) & 31, 5),
			g = expand((p >> 5) & 31, 5), b = expand(p & 31, 5),
			a = 255;
			break;
		case CONV_1555:
			r = expand((p >> 10) & 31, 5),
			g = expand((p >> 5) & 31, 5), b = expand(p & 31, 5),
			a = (p & 0x8000) ? 255 : 0;
			break;
		default:
			r = (p >> 8 & 15) * 17, g = (p >> 4 & 15) * 17,
			b = (p & 15) * 17, a = (p >> 12) * 17;
			break;
		}
		dst[4 * x] = (uint8_t)b, dst[4 * x + 1] = (uint8_t)g,
			dst[4 * x + 2] = (uint8_t)r,
			dst[4 * x + 3] = (uint8_t)a;
	}
}

/* --- static buffers --- */
#define STATIC_USAGE                          \
	(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | \
	 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)

/*
 * Static vertex/index buffers prefer DEVICE_LOCAL memory. On ReBAR/UMA GPUs
 * VMA maps them directly for zero-copy writes; on non-ReBAR GPUs p stays NULL
 * and gfx_buf_upload stages through the upload ring.
 */
static int static_buffer(VkDeviceSize size, VkBuffer *b, VmaAllocation *m,
			 void **p)
{
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VmaAllocationCreateInfo ai = { 0 };
	VmaAllocationInfo info;
	VkMemoryPropertyFlags mp = 0;

	bi.size = size;
	bi.usage = STATIC_USAGE;
	ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	ai.flags =
		VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
		VMA_ALLOCATION_CREATE_HOST_ACCESS_ALLOW_TRANSFER_INSTEAD_BIT |
		VMA_ALLOCATION_CREATE_MAPPED_BIT;
	if (vmaCreateBuffer(g_vma, &bi, &ai, b, m, &info) != VK_SUCCESS) {
		fprintf(stderr, "[recomp] gfx: buffer of %llu bytes failed\n",
			(unsigned long long)size);
		return 0;
	}
	vmaGetAllocationMemoryProperties(g_vma, *m, &mp);
	*p = (mp & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? info.pMappedData :
							  NULL;
	return 1;
}

static void sun_cache_forget(VkBuffer buf);

/*
 * A static buffer the game keeps rewriting (uploaded in two frames within the
 * last 300). Its draws cannot be replayed from it later, so the sun cache keeps
 * a copy instead.
 */
static int buf_volatile(const GfxBuf *b)
{
	return b->up_prev && b->up_last - b->up_prev <= 300 &&
	       g_serial - b->up_last <= 300;
}

GfxBuf *gfx_buf_create(uint32_t size)
{
	if (!g_dev || !size)
		return NULL;
	GfxBuf *b = (GfxBuf *)calloc(1, sizeof *b);
	b->size = size;
	if (!static_buffer((size + 3) & ~3u, &b->b, &b->mem, &b->p)) {
		free(b);
		return NULL;
	}
	return b;
}

void gfx_buf_destroy(GfxBuf *b)
{
	if (!b)
		return;
	sun_cache_forget(b->b);
	trash(2, (uint64_t)(uintptr_t)b->b, b->mem);
	free(b);
}

void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	if (!b)
		return;
	if (size > b->size)
		size = b->size;
	sun_cache_forget(
		b->b); /* new contents: the cache's copy no longer matches */
#if defined(GFX_QUEUE)
	/* Queued uploads pass transient batch memory recycled after run. */
	b->cpu = NULL, b->cpu_size = 0;
#else
	b->cpu = (const uint8_t *)data, b->cpu_size = size;
#endif
	if (b->up_last != g_serial)
		b->up_prev = b->up_last, b->up_last = g_serial;
	if (b->used > completed()) {
		/*
		 * Recorded or running work still reads the old contents:
		 * rename.
		 */
		trash(2, (uint64_t)(uintptr_t)b->b, b->mem);
		static_buffer((b->size + 3) & ~3u, &b->b, &b->mem, &b->p);
	}
	if (b->p) {
		memcpy(b->p, data, size);
		vmaFlushAllocation(g_vma, b->mem, 0, size);
	} else if (size) {
		VkBuffer sb;
		VkDeviceSize soff;
		VkCommandBuffer cb;
		VkBufferCopy c;

		memcpy(ring(size, 16, &sb, &soff), data, size);
		cb = upcmd();
		if (g_up_dirty)
			mem_barrier2(cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				     VK_ACCESS_2_TRANSFER_WRITE_BIT,
				     VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				     VK_ACCESS_2_TRANSFER_WRITE_BIT);
		c = (VkBufferCopy){ soff, 0, size };
		vkCmdCopyBuffer(cb, sb, b->b, 1, &c);
		g_up_dirty = 1;
	}
}

/* --- textures --- */
static void level_size(const GfxTex *t, uint32_t level, uint32_t *w,
		       uint32_t *h)
{
	*w = t->w >> level ? t->w >> level : 1;
	*h = (t->type == GFX_TEX_CUBE ? t->w : t->h) >> level;
	if (!*h)
		*h = 1;
}

static uint32_t layers(const GfxTex *t)
{
	return t->nlayers ? t->nlayers : t->type == GFX_TEX_CUBE ? 6 : 1;
}

static VkImageView make_view(const GfxTex *t, VkImageViewType type,
			     uint32_t level0, uint32_t nlevels, uint32_t layer0,
			     uint32_t nlayers, const VkComponentMapping *sw,
			     VkImageAspectFlags aspect)
{
	VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	vi.image = t->img;
	vi.viewType = type;
	vi.format = t->vf;
	if (sw)
		vi.components = *sw;
	vi.subresourceRange = (VkImageSubresourceRange){ aspect, level0,
							 nlevels, layer0,
							 nlayers };
	VkImageView v = VK_NULL_HANDLE;
	VK_CHECK(vkCreateImageView(g_dev, &vi, NULL, &v));
	return v;
}

static GfxTex *g_rts; /* the render targets (GfxTex.rt_next) */

/*
 * force: the format to use (the effects' own targets, the float world target),
 * else the D3D format's. plain: no mip chain for a large render target (the
 * effects' own). array: a 2D array of that many layers (its view one layer),
 * else 0. usage: flags beyond use's (a storage image).
 */
static GfxTex *tex_make(int type, uint32_t fmt, uint32_t w, uint32_t h,
			uint32_t levels, int use, VkFormat force, int plain,
			uint32_t array, VkImageUsageFlags usage)
{
	GfxTex *t = (GfxTex *)calloc(1, sizeof *t);
	VkComponentMapping sw;
	t->vf = vk_format(fmt, use, &t->conv, &t->block, &t->texel, &sw);
	if (force && force != t->vf) {
		t->vf = force;
		/*
		 * A target made float keeps the game's reads and writes BGRA8,
		 * converted. Its readbacks are sized by texel.
		 */
		if (force == VK_FORMAT_R16G16B16A16_SFLOAT &&
		    use == GFX_USE_RT && t->texel == 4)
			t->texel = 8, t->conv = CONV_F16;
	}
	t->type = type, t->use = use, t->fmt = fmt, t->w = w ? w : 1,
	t->h = h ? h : 1, t->levels = levels ? levels : 1;
	t->nlayers = array;
	t->has_stencil = use == GFX_USE_DEPTH &&
			 (t->vf == VK_FORMAT_D32_SFLOAT_S8_UINT ||
			  t->vf == VK_FORMAT_D24_UNORM_S8_UINT);
	t->x8 = fmt == F_X8R8G8B8;
	t->aspect = use == GFX_USE_DEPTH ?
			    VK_IMAGE_ASPECT_DEPTH_BIT |
				    (t->has_stencil ?
					     VK_IMAGE_ASPECT_STENCIL_BIT :
					     0) :
			    VK_IMAGE_ASPECT_COLOR_BIT;
	if (t->block && !g_has_bc) {
		fprintf(stderr,
			"[recomp] gfx: the device has no BC texture compression: DXT textures stay empty\n");
		t->vf = VK_FORMAT_B8G8R8A8_UNORM; /* TODO: decode on the CPU */
	}
	t->mips = t->levels;
	/*
	 * A large color target (FFXI's background) gets a whole mip chain. The
	 * finished scene is shrunk through it, not with one bilinear sample per
	 * screen pixel (scene_mips).
	 */
	if (use == GFX_USE_RT && !plain && type == GFX_TEX_2D &&
	    t->levels == 1 && t->w >= 1024 && t->h >= 1024)
		while ((t->w >> t->mips) || (t->h >> t->mips))
			t->mips++;
	VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	ii.flags = type == GFX_TEX_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT :
					  0;
	ii.imageType = VK_IMAGE_TYPE_2D;
	ii.format = t->vf;
	ii.extent = (VkExtent3D){ t->w, type == GFX_TEX_CUBE ? t->w : t->h, 1 };
	ii.mipLevels = t->mips;
	ii.arrayLayers = layers(t);
	ii.samples = VK_SAMPLE_COUNT_1_BIT;
	ii.tiling = VK_IMAGE_TILING_OPTIMAL;
	ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
		   VK_IMAGE_USAGE_TRANSFER_DST_BIT |
		   VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	if (use == GFX_USE_RT)
		ii.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	else if (use == GFX_USE_DEPTH)
		ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
			   VK_IMAGE_USAGE_SAMPLED_BIT |
			   VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
			   VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ii.usage |= usage;
	ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	VmaAllocationCreateInfo ai = { 0 };
	ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	if (vmaCreateImage(g_vma, &ii, &ai, &t->img, &t->mem, NULL) !=
	    VK_SUCCESS) {
		fprintf(stderr,
			"[recomp] gfx: texture %ux%u format %u failed\n", w, h,
			fmt);
		free(t);
		return NULL;
	}
	VkImageViewType vt = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY :
			     type == GFX_TEX_CUBE ? VK_IMAGE_VIEW_TYPE_CUBE :
						    VK_IMAGE_VIEW_TYPE_2D;
	if (use == GFX_USE_DEPTH) /* sampled (the scene effects): depth alone */
		t->view = make_view(t, vt, 0, t->mips, 0, layers(t), NULL,
				    VK_IMAGE_ASPECT_DEPTH_BIT);
	else {
		/*
		 * The game's draws see the levels it made. The rest of a large
		 * target's chain stays empty until the scene filter builds it.
		 */
		t->view = make_view(t, vt, 0, t->levels, 0, layers(t), &sw,
				    VK_IMAGE_ASPECT_COLOR_BIT);
		if (t->mips > t->levels)
			t->mipview = make_view(t, vt, 0, t->mips, 0, layers(t),
					       &sw, VK_IMAGE_ASPECT_COLOR_BIT);
	}
	if (use != GFX_USE_SAMPLE)
		t->rtv = (VkImageView *)calloc((size_t)layers(t) * t->mips,
					       sizeof(VkImageView));
	if (use == GFX_USE_RT) {
		t->rt_next = g_rts;
		if (g_rts)
			g_rts->rt_prev = t;
		g_rts = t;
	}
	/*
	 * Clear new textures and leave them in SHADER_READ_ONLY_OPTIMAL so
	 * GFX_USE_SAMPLE textures never need a layout transition before draws.
	 */
	{
		VkCommandBuffer cb = upcmd();

		t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
		t->last_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
		t->last_access = 0;
		if (use == GFX_USE_DEPTH) {
			VkClearDepthStencilValue z = { 1.0f, 0 };
			VkImageSubresourceRange rng = { t->aspect, 0, t->mips,
							0, layers(t) };

			tex_transition(cb, t,
				       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				       VK_ACCESS_2_TRANSFER_WRITE_BIT);
			vkCmdClearDepthStencilImage(
				cb, t->img,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1,
				&rng);
		} else if (!t->block || !g_has_bc) {
			VkClearColorValue c = { { 0, 0, 0, 0 } };
			VkImageSubresourceRange rng = { t->aspect, 0, t->mips,
							0, layers(t) };

			tex_transition(cb, t,
				       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				       VK_ACCESS_2_TRANSFER_WRITE_BIT);
			vkCmdClearColorImage(
				cb, t->img,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1,
				&rng);
		}
		tex_transition(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	}
	return t;
}

static GfxTex *tex_create(int type, uint32_t fmt, uint32_t w, uint32_t h,
			  uint32_t levels, int use, VkFormat force, int plain)
{
	return tex_make(type, fmt, w, h, levels, use, force, plain, 0, 0);
}

GfxTex *gfx_tex_create(int type, uint32_t fmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use)
{
	if (!g_dev)
		return NULL;
	return tex_create(type, fmt, w, h, levels, use, VK_FORMAT_UNDEFINED, 0);
}

static void sun_cache_forget_tex(const GfxTex *t);
static void water_forget(const GfxTex *t);
static void fsr_forget(const GfxTex *t);
static void sao_forget(const GfxTex *t);
static void glows_forget(const GfxTex *t);
static void glows_redrawn(const GfxTex *t);
static void hdr_forget(const GfxTex *t);

/*
 * Lets go of what the effects keep of t (caches, history), when t goes or its
 * image changes.
 */
static void tex_forget(const GfxTex *t)
{
	sun_cache_forget_tex(t);
	glows_forget(t);
	hdr_forget(t);
	water_forget(t);
	sao_forget(t);
	fsr_forget(t);
}

void gfx_tex_destroy(GfxTex *t)
{
	if (!t)
		return;
	if (g_rt == t)
		end_pass(), g_rt = NULL;
	if (g_ds == t)
		end_pass(), g_ds = NULL;
	if (t->use == GFX_USE_RT) {
		if (t->rt_prev)
			t->rt_prev->rt_next = t->rt_next;
		else
			g_rts = t->rt_next;
		if (t->rt_next)
			t->rt_next->rt_prev = t->rt_prev;
	} else if (t->use == GFX_USE_DEPTH) /* no render target remembers it */
		for (GfxTex *r = g_rts; r; r = r->rt_next) {
			if (r->depth_seen == t)
				r->depth_seen = NULL;
			if (r->depth_world == t)
				r->depth_world = NULL;
		}
	tex_forget(t);
	bindless_drop(t);
	if (t->levelv)
		for (uint32_t i = 0; i < t->mips; ++i)
			trash(1, (uint64_t)(uintptr_t)t->levelv[i], NULL);
	free(t->levelv);
	trash(1, (uint64_t)(uintptr_t)t->view, NULL);
	trash(1, (uint64_t)(uintptr_t)t->mipview, NULL);
	if (t->rtv)
		for (uint32_t i = 0; i < layers(t) * t->mips; ++i)
			trash(1, (uint64_t)(uintptr_t)t->rtv[i], NULL);
	free(t->rtv);
	trash(0, (uint64_t)(uintptr_t)t->img, t->mem);
	for (int i = 0; i < GFX_READBACKS; ++i)
		trash(2, (uint64_t)(uintptr_t)t->rb[i], t->rbm[i]);
	free(t);
}

/*
 * The command buffer for a transfer touching t: the uploads' one when the frame
 * has not used t yet, else the frame's own, outside a pass.
 */
static VkCommandBuffer transfer_cb(GfxTex *t)
{
	if (t->rec != g_cb_index || !g_cb)
		return upcmd();
	flush_pass();
	return cmd();
}

void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch)
{
	if (!t || level >= t->levels || !w || !h)
		return;
	if (level < 32)
		t->filled |= 1u << level;
	uint32_t lw, lh;
	level_size(t, level, &lw, &lh);
	if (x >= lw || y >= lh)
		return;
	if (x + w > lw)
		w = lw - x;
	if (y + h > lh)
		h = lh - y;
	if (t->block && !g_has_bc)
		return;
	uint32_t rows = t->block ? (h + 3) / 4 : h;
	uint32_t row_bytes = t->block ? ((w + 3) / 4) * t->block : w * t->texel;
	VkBuffer buf;
	VkDeviceSize off;
	uint8_t *dst =
		(uint8_t *)ring((size_t)row_bytes * rows, 16, &buf, &off);
	const uint8_t *s = (const uint8_t *)src;
	for (uint32_t r = 0; r < rows; ++r) {
		if (t->conv)
			convert_row(t->conv, s + (size_t)r * pitch,
				    dst + (size_t)r * row_bytes, w);
		else
			memcpy(dst + (size_t)r * row_bytes,
			       s + (size_t)r * pitch, row_bytes);
	}
	VkBufferImageCopy c = { 0 };
	c.bufferOffset = off;
	c.imageSubresource =
		(VkImageSubresourceLayers){ t->aspect, level, face, 1 };
	c.imageOffset = (VkOffset3D){ (int32_t)x, (int32_t)y, 0 };
	c.imageExtent = (VkExtent3D){ w, h, 1 };
	{
		VkCommandBuffer cb = transfer_cb(t);

		tex_transition(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_WRITE_BIT);
		vkCmdCopyBufferToImage(cb, buf, t->img,
				       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
				       &c);
		tex_transition(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	}
	t->used = g_serial;
}

void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch)
{
	if (!t || level >= t->levels)
		return;
	uint32_t w, h;
	level_size(t, level, &w, &h);
	gfx_tex_upload_rect(t, face, level, 0, 0, w, h, src, pitch);
}

/* Converts rows of a read-back level from Vulkan's layout to D3D's. */
static void copy_out(const GfxTex *t, const uint8_t *s, uint32_t w, uint32_t h,
		     uint32_t row, void *dst, uint32_t pitch)
{
	uint32_t bpp = d3d_bpp(t->fmt);
	for (uint32_t y = 0; y < h; ++y) {
		uint8_t *d = (uint8_t *)dst + (size_t)y * pitch;
		if (!t->conv)
			memcpy(d, s + (size_t)y * row, (size_t)w * bpp);
		/* the float world target: saturated, as the tonemap's input */
		else if (t->conv == CONV_F16)
			for (uint32_t x = 0; x < w; ++x) {
				const uint16_t *p =
					(const uint16_t *)(s + (size_t)y * row +
							   8 * x);
				d[4 * x] = unit_from_f16(p[2]),
				      d[4 * x + 1] = unit_from_f16(p[1]),
				      d[4 * x + 2] = unit_from_f16(p[0]);
				d[4 * x + 3] = unit_from_f16(p[3]);
			}
		else /* 16-bit color targets: back from BGRA8 */
			for (uint32_t x = 0; x < w; ++x) {
				const uint8_t *p = s + (size_t)y * row + 4 * x;
				uint32_t b = p[0], g = p[1], r = p[2], a = p[3],
					 v;
				switch (t->conv) {
				case CONV_565:
					v = (r >> 3) << 11 | (g >> 2) << 5 |
					    b >> 3;
					break;
				case CONV_4444:
					v = (a >> 4) << 12 | (r >> 4) << 8 |
					    (g >> 4) << 4 | b >> 4;
					break;
				default:
					v = (a >= 128 ? 0x8000u : 0) |
					    (r >> 3) << 10 | (g >> 3) << 5 |
					    b >> 3;
					break;
				}
				d[2 * x] = (uint8_t)v,
				      d[2 * x + 1] = (uint8_t)(v >> 8);
			}
	}
}

/* Records a copy of the level into buf with the frame's other work. */
static void queue_readback(GfxTex *t, uint32_t face, uint32_t level, uint32_t w,
			   uint32_t h, VkBuffer buf)
{
	VkCommandBuffer cb;
	VkBufferImageCopy c = { 0 };

	flush_pass();
	cb = cmd();
	if (g_dirty) {
		full_barrier(cb);
		g_dirty = 0;
	}
	tex_transition(cb, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		       VK_ACCESS_2_TRANSFER_READ_BIT);
	c.imageSubresource =
		(VkImageSubresourceLayers){ t->aspect, level, face, 1 };
	c.imageExtent = (VkExtent3D){ w, h, 1 };
	vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			       buf, 1, &c);
	if (t->use == GFX_USE_SAMPLE)
		tex_transition(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	/* The host reads it after the submission's wait. */
	mem_barrier2(cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		     VK_ACCESS_2_TRANSFER_WRITE_BIT,
		     VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
	t->used = g_serial;
	t->rec = g_cb_index;
}

void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	if (!t || level >= t->levels || t->use == GFX_USE_DEPTH || t->block)
		return;
	uint32_t w, h;
	level_size(t, level, &w, &h);
	uint32_t row = w * t->texel;
	VkBuffer buf;
	VmaAllocation mem;
	void *p;
	if (!host_buffer((VkDeviceSize)row * h,
			 VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &buf, &mem, &p))
		return;
	queue_readback(t, face, level, w, h, buf);
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	submit(1);
	if (gfx_profiling)
		g_prof.probe_ns += gfx_now_ns() - t0;
	vmaInvalidateAllocation(g_vma, mem, 0, VK_WHOLE_SIZE);
	copy_out(t, (const uint8_t *)p, w, h, row, dst, pitch);
	vmaDestroyBuffer(g_vma, buf, mem);
}

/*
 * A surface read several times a frame keeps each read's history apart (see
 * gfx_metal.m). The k-th read this frame gets the k-th read of the newest frame
 * the GPU has finished.
 */
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	if (!t || level >= t->levels || t->use == GFX_USE_DEPTH || t->block)
		return;
	uint32_t w, h;
	level_size(t, level, &w, &h);
	uint32_t row = w * t->texel;
	if (t->rb_frame != g_serial)
		t->rb_frame = g_serial, t->rb_count = 0;
	uint32_t index = t->rb_count++;
	if (index >= GFX_PROBES) {
		gfx_tex_read(t, face, level, dst, pitch);
		return;
	}
	uint64_t done = completed();
	int best = -1;
	for (int i = 0; i < GFX_READBACKS; ++i)
		if (t->rb[i] && t->rb_serial[i] && t->rb_serial[i] <= done &&
		    t->rb_index[i] == index && t->rb_face[i] == face &&
		    t->rb_level[i] == level &&
		    (best < 0 || t->rb_serial[i] > t->rb_serial[best]))
			best = i;
	if (best < 0)
		gfx_tex_read(
			t, face, level, dst,
			pitch); /* nothing finished for this read: wait, once */
	else {
		vmaInvalidateAllocation(g_vma, t->rbm[best], 0, VK_WHOLE_SIZE);
		copy_out(t, (const uint8_t *)t->rbp[best], w, h, row, dst,
			 pitch);
	}
	int slot = -1;
	for (int i = 0; i < GFX_READBACKS && slot < 0; ++i)
		if (i != best && (!t->rb_serial[i] || t->rb_serial[i] <= done))
			slot = i;
	if (slot < 0)
		return;
	if (!t->rb[slot] || t->rbsize[slot] < row * h) {
		if (t->rb[slot])
			trash(2, (uint64_t)(uintptr_t)t->rb[slot],
			      t->rbm[slot]);
		t->rb[slot] = VK_NULL_HANDLE;
		if (!host_buffer((VkDeviceSize)row * h,
				 VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1,
				 &t->rb[slot], &t->rbm[slot], &t->rbp[slot]))
			return;
		t->rbsize[slot] = row * h;
	}
	queue_readback(t, face, level, w, h, t->rb[slot]);
	t->rb_serial[slot] = g_serial, t->rb_face[slot] = face,
	t->rb_level[slot] = level, t->rb_index[slot] = index;
}

void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	VkCommandBuffer cb;
	VkImageCopy c = { 0 };

	if (!src || !dst || src->vf != dst->vf || src->aspect != dst->aspect ||
	    !w || !h)
		return;
	glows_redrawn(dst);
	flush_pass();
	cb = cmd();
	if (g_dirty) {
		full_barrier(cb);
		g_dirty = 0;
	}
	c.srcSubresource =
		(VkImageSubresourceLayers){ src->aspect, slevel, sface, 1 };
	c.srcOffset = (VkOffset3D){ (int32_t)sx, (int32_t)sy, 0 };
	c.dstSubresource =
		(VkImageSubresourceLayers){ dst->aspect, dlevel, dface, 1 };
	c.dstOffset = (VkOffset3D){ (int32_t)dx, (int32_t)dy, 0 };
	c.extent = (VkExtent3D){ w, h, 1 };
	if (src == dst) {
		tex_transition(cb, src, VK_IMAGE_LAYOUT_GENERAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_READ_BIT |
				       VK_ACCESS_2_TRANSFER_WRITE_BIT);
		vkCmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img,
			       VK_IMAGE_LAYOUT_GENERAL, 1, &c);
	} else {
		tex_transition(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_READ_BIT);
		tex_transition(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_WRITE_BIT);
		vkCmdCopyImage(cb, src->img,
			       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->img,
			       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
	}
	if (src->use == GFX_USE_SAMPLE)
		tex_transition(cb, src,
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	if (dst != src && dst->use == GFX_USE_SAMPLE)
		tex_transition(cb, dst,
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	src->used = dst->used = g_serial;
	src->rec = dst->rec = g_cb_index;
	if (!dlevel)
		dst->scene = 0;
}

/*
 * --- render passes ---
 *
 * A frame goes to the GPU in one submission at Present, or earlier when a
 * readback must wait for it. Splitting it into chunks of ~100 draws does not
 * let the GPU start sooner, since it is busy with the previous frame, and the
 * extra submissions cost. With effects off, one submission per frame was 2-7%
 * faster in every replay scene, and left thermal headroom for the GPU clock to
 * rise.
 */

static void color_size(uint32_t *w, uint32_t *h)
{
	level_size(g_rt, g_rt_level, w, h);
}

static VkImageView attachment_view(GfxTex *t, uint32_t face, uint32_t level)
{
	VkImageView *v = &t->rtv[face * t->mips + level];
	if (!*v)
		*v = make_view(t, VK_IMAGE_VIEW_TYPE_2D, level, 1, face, 1,
			       NULL, t->aspect);
	return *v;
}

/*
 * The depth attachment for the current color target: the bound one if it is at
 * least as large, else a scratch one of the color target's size.
 */
static GfxTex *depth_attachment(void)
{
	if (!g_ds || !g_rt)
		return NULL;
	uint32_t w, h;
	color_size(&w, &h);
	if (g_ds->w >= w && g_ds->h >= h)
		return g_ds;
	if (!g_scratch_depth || g_scratch_depth->w != w ||
	    g_scratch_depth->h != h || g_scratch_depth->vf != g_ds->vf) {
		gfx_tex_destroy(g_scratch_depth);
		g_scratch_depth = tex_create(GFX_TEX_2D, g_ds->fmt, w, h, 1,
					     GFX_USE_DEPTH, g_ds->vf, 1);
	}
	return g_scratch_depth;
}

static int begin_pass(void)
{
	VkCommandBuffer cb;
	uint32_t w, h;
	VkRenderingAttachmentInfo ca = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	VkRenderingAttachmentInfo da = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	VkRenderingAttachmentInfo sa = da;
	GfxTex *depth;
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };

	if (g_in_pass)
		return 1;
	if (!g_rt)
		return 0;
	gpu_sync();
	cb = g_cb;
	color_size(&w, &h);
	tex_transition(cb, g_rt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
			       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	ca.imageView = attachment_view(g_rt, g_rt_face, g_rt_level);
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = (g_pending_clear & 1) ? VK_ATTACHMENT_LOAD_OP_CLEAR :
					    VK_ATTACHMENT_LOAD_OP_LOAD;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	memcpy(ca.clearValue.color.float32, g_clear_color,
	       sizeof(g_clear_color));
	depth = depth_attachment();
	ri.renderArea.extent = (VkExtent2D){ w, h };
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &ca;
	if (depth) {
		tex_transition(
			cb, depth,
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
			VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
				VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
			VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
				VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
		da.imageView = attachment_view(depth, 0, 0);
		da.imageLayout =
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		da.loadOp = (g_pending_clear & 2) ?
				    VK_ATTACHMENT_LOAD_OP_CLEAR :
				    VK_ATTACHMENT_LOAD_OP_LOAD;
		da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		da.clearValue.depthStencil.depth = g_clear_z;
		ri.pDepthAttachment = &da;
		if (depth->has_stencil) {
			sa = da;
			sa.loadOp = (g_pending_clear & 4) ?
					    VK_ATTACHMENT_LOAD_OP_CLEAR :
					    VK_ATTACHMENT_LOAD_OP_LOAD;
			sa.clearValue.depthStencil.stencil = g_clear_stencil;
			ri.pStencilAttachment = &sa;
		}
		depth->used = g_serial, depth->rec = g_cb_index;
		if (!g_rt_face && !g_rt_level)
			g_rt->depth_seen = depth;
	}
	g_pending_clear = 0;
	if (g_pass_next >= 0)
		g_pass_ts = ts_begin(g_cb, g_pass_next), g_pass_next = -1;
	vkCmdBeginRendering(g_cb, &ri);
	g_in_pass = 1;
	g_bound = VK_NULL_HANDLE, g_dyn.valid = 0;
	g_rt->used = g_serial, g_rt->rec = g_cb_index;
	if (!g_rt_face && !g_rt_level)
		g_rt->scene = 0; /* drawn to: its mips are behind */
	return 1;
}

void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth)
{
	if (color == g_rt && face == g_rt_face && level == g_rt_level &&
	    depth == g_ds)
		return;
	if (g_dev)
		flush_pass(); /* a clear nothing drew after still happens */
	g_rt = color, g_rt_face = face, g_rt_level = level, g_ds = depth;
	if (g_in_pass)
		end_pass();
	if (color)
		glows_redrawn(color);
}

/*
 * --- shaders and pipelines, built off the game's thread ---
 *
 * A pipeline for a new key is built on a worker thread. Draws that need it are
 * skipped until it is ready, so the game never waits for the compiler. Every
 * key built is recorded in the pipeline cache file and built again at start-up,
 * as in gfx_metal.m. The driver's own cache (VkPipelineCache, saved beside it)
 * makes those builds quick.
 */
typedef struct LibKey {
	GfxVsKey vs;
	GfxFsKey fs;
} LibKey;

static int alpha_tested(const GfxFsKey *k)
{
	return k->alpha_func && k->alpha_func != 8;
}

typedef struct PipeKey {
	LibKey lib;
	GfxPipeKey pipe;
	uint32_t color, depth, stencil; /* VkFormat */
	uint8_t x8, topo, fill,
		pad; /* topo: 0 points, 1 lines, 2 triangles; fill: 1 lines */
} PipeKey;

#define PIPE_FAILED ((void *)1)
#define PIPE_MAGIC 0x314B5056u /* "VPK1" */

typedef struct PipeEntry {
	void *_Atomic state; /* NULL building, PIPE_FAILED, or the VkPipeline */
} PipeEntry;

typedef struct PipeJob {
	PipeKey k;
	uint32_t *vs, *ps;
	uint32_t nvs, nps;
	PipeEntry *e;
	int record;
	struct PipeJob *next;
} PipeJob;

static int g_sync_pipelines;
static char g_pipe_cache[1024], g_vk_cache_file[1024];
static pthread_mutex_t g_job_lock = PTHREAD_MUTEX_INITIALIZER,
		       g_file_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_job_cond = PTHREAD_COND_INITIALIZER;
static PipeJob *g_jobs, *g_jobs_tail;
static int g_workers;

void gfx_set_sync_pipelines(int on)
{
	g_sync_pipelines = on;
}

static uint32_t *copy_tok(const uint32_t *t, uint32_t *n)
{
	*n = 0;
	if (!t)
		return NULL;
	uint32_t k = 0;
	while (k < 65536 && t[k] != 0x0000FFFFu)
		k++;
	k++;
	uint32_t *c = (uint32_t *)malloc(4u * k);
	memcpy(c, t, 4u * k);
	*n = k;
	return c;
}

/*
 * Compiles text to SPIR-V: a vertex (0), fragment (1) or compute (2) function,
 * with GFX_VS, GFX_FS or GFX_CS defined.
 */
static VkShaderModule compile_glsl(const char *text, int fragment)
{
	size_t n = strlen(text);
	char *src = (char *)malloc(n + 64);
	snprintf(src, n + 64, "#version 460\n#define %s\n%s",
		 fragment == 2 ? "GFX_CS" :
		 fragment      ? "GFX_FS" :
				 "GFX_VS",
		 text);
	glslang_stage_t stage = fragment == 2 ? GLSLANG_STAGE_COMPUTE :
				fragment      ? GLSLANG_STAGE_FRAGMENT :
						GLSLANG_STAGE_VERTEX;
	glslang_input_t in = { 0 };
	in.language = GLSLANG_SOURCE_GLSL;
	in.stage = stage;
	in.client = GLSLANG_CLIENT_VULKAN;
	in.client_version = GLSLANG_TARGET_VULKAN_1_3;
	in.target_language = GLSLANG_TARGET_SPV;
	in.target_language_version = GLSLANG_TARGET_SPV_1_6;
	in.code = src;
	in.default_version = 450;
	in.default_profile = GLSLANG_NO_PROFILE;
	in.messages = GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT;
	in.resource = glslang_default_resource();
	VkShaderModule m = VK_NULL_HANDLE;
	glslang_shader_t *sh = glslang_shader_create(&in);
	glslang_program_t *prog = NULL;
	if (!glslang_shader_preprocess(sh, &in) ||
	    !glslang_shader_parse(sh, &in)) {
		fprintf(stderr, "[recomp] gfx: GLSL compile failed: %s\n%s\n",
			glslang_shader_get_info_log(sh), src);
		goto done;
	}
	prog = glslang_program_create();
	glslang_program_add_shader(prog, sh);
	if (!glslang_program_link(prog, GLSLANG_MSG_SPV_RULES_BIT |
						GLSLANG_MSG_VULKAN_RULES_BIT)) {
		fprintf(stderr, "[recomp] gfx: GLSL link failed: %s\n",
			glslang_program_get_info_log(prog));
		goto done;
	}
	/*
	 * Not glslang_program_SPIRV_generate, which runs the SPIRV-Tools
	 * validator on every module. The kit's glslang is built without
	 * SPIRV-Tools (platforms/linux/kit.sh, ENABLE_OPT off), but the system
	 * glslang on ARM Linux has it, and it crashed in spvtools::val on the
	 * pipeline workers. Its findings went nowhere anyway.
	 */
	glslang_spv_options_t so = { 0 };
	so.disable_optimizer = true;
	glslang_program_SPIRV_generate_with_options(prog, stage, &so);
	VkShaderModuleCreateInfo mi = {
		VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO
	};
	mi.codeSize = glslang_program_SPIRV_get_size(prog) * 4;
	mi.pCode = glslang_program_SPIRV_get_ptr(prog);
	VK_CHECK(vkCreateShaderModule(g_dev, &mi, NULL, &m));
done:
	if (prog)
		glslang_program_delete(prog);
	glslang_shader_delete(sh);
	free(src);
	if (!m)
		atomic_fetch_add(&g_failures, 1);
	return m;
}

static VkBlendFactor blend_factor(uint32_t f, int x8)
{
	switch (f) {
	case 1:
		return VK_BLEND_FACTOR_ZERO;
	case 2:
		return VK_BLEND_FACTOR_ONE;
	case 3:
		return VK_BLEND_FACTOR_SRC_COLOR;
	case 4:
		return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case 5:
		return VK_BLEND_FACTOR_SRC_ALPHA;
	case 6:
		return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case 7:
		return x8 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_DST_ALPHA;
	case 8:
		return x8 ? VK_BLEND_FACTOR_ZERO :
			    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case 9:
		return VK_BLEND_FACTOR_DST_COLOR;
	case 10:
		return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case 11:
		return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	default:
		return VK_BLEND_FACTOR_ONE;
	}
}

static VkBlendOp blend_op(uint32_t op)
{
	switch (op) {
	case 2:
		return VK_BLEND_OP_SUBTRACT;
	case 3:
		return VK_BLEND_OP_REVERSE_SUBTRACT;
	case 4:
		return VK_BLEND_OP_MIN;
	case 5:
		return VK_BLEND_OP_MAX;
	default:
		return VK_BLEND_OP_ADD;
	}
}

/*
 * A pipeline from two modules into ncolor color targets, one blend each, with
 * the fixed state the key gives. fs may be null for depth alone.
 */
static VkPipeline
make_pipeline_n(VkShaderModule vs, VkShaderModule fs, VkPipelineLayout layout,
		const VkPipelineColorBlendAttachmentState *blend,
		const VkFormat *color, uint32_t ncolor, VkFormat depth,
		VkFormat stencil, VkPrimitiveTopology topo, VkPolygonMode fill,
		const VkDynamicState *dyn, uint32_t ndyn, int discard)
{
	/*
	 * discard: 1 makes the rasterizer discard (ray tracing's capture, which
	 * needs only the vertex function's writes). 2 clamps depth rather than
	 * clipping it where the device can (the scene renderer's shadow
	 * casters).
	 */
	VkPipelineShaderStageCreateInfo st[2] = {
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
		{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }
	};
	st[0].stage = VK_SHADER_STAGE_VERTEX_BIT, st[0].module = vs,
	st[0].pName = "main";
	st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, st[1].module = fs,
	st[1].pName = "main";
	VkPipelineVertexInputStateCreateInfo vi = {
		VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
	};
	VkPipelineInputAssemblyStateCreateInfo ia = {
		VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO
	};
	ia.topology = topo;
	VkPipelineViewportStateCreateInfo vp = {
		VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO
	};
	vp.viewportCount = vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs = {
		VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO
	};
	rs.polygonMode = fill;
	rs.rasterizerDiscardEnable = (discard & 1) ? VK_TRUE : VK_FALSE;
	rs.depthClampEnable = (discard & 2) && g_has_clamp ? VK_TRUE : VK_FALSE;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
	rs.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo ms = {
		VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO
	};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineDepthStencilStateCreateInfo ds = {
		VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
	};
	ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
	ds.front.compareOp = ds.back.compareOp = VK_COMPARE_OP_ALWAYS;
	VkPipelineColorBlendStateCreateInfo cb = {
		VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO
	};
	cb.attachmentCount = ncolor; /* none: depth alone (the sun's maps) */
	cb.pAttachments = blend;
	VkPipelineDynamicStateCreateInfo dy = {
		VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO
	};
	dy.dynamicStateCount = ndyn;
	dy.pDynamicStates = dyn;
	VkPipelineRenderingCreateInfo ri = {
		VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO
	};
	ri.colorAttachmentCount = ncolor;
	ri.pColorAttachmentFormats = color;
	ri.depthAttachmentFormat = depth;
	ri.stencilAttachmentFormat = stencil;
	VkGraphicsPipelineCreateInfo pi = {
		VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO
	};
	pi.pNext = &ri;
	pi.stageCount = fs ? 2 : 1;
	pi.pStages = st;
	pi.pVertexInputState = &vi;
	pi.pInputAssemblyState = &ia;
	pi.pViewportState = &vp;
	pi.pRasterizationState = &rs;
	pi.pMultisampleState = &ms;
	pi.pDepthStencilState = &ds;
	pi.pColorBlendState = &cb;
	pi.pDynamicState = &dy;
	pi.layout = layout;
	VkPipeline p = VK_NULL_HANDLE;
	if (vkCreateGraphicsPipelines(g_dev, g_vkcache, 1, &pi, NULL, &p) !=
	    VK_SUCCESS) {
		atomic_fetch_add(&g_failures, 1);
		fprintf(stderr, "[recomp] gfx: pipeline failed\n");
		return VK_NULL_HANDLE;
	}
	return p;
}

static VkPipeline
make_pipeline(VkShaderModule vs, VkShaderModule fs, VkPipelineLayout layout,
	      const VkPipelineColorBlendAttachmentState *blend, VkFormat color,
	      VkFormat depth, VkFormat stencil, VkPrimitiveTopology topo,
	      VkPolygonMode fill, const VkDynamicState *dyn, uint32_t ndyn,
	      int discard)
{
	return make_pipeline_n(vs, fs, layout, blend, &color, color ? 1 : 0,
			       depth, stencil, topo, fill, dyn, ndyn, discard);
}

static const VkDynamicState DRAW_DYNAMIC[] = {
	VK_DYNAMIC_STATE_VIEWPORT,
	VK_DYNAMIC_STATE_SCISSOR,
	VK_DYNAMIC_STATE_DEPTH_BIAS,
	VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
	VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
	VK_DYNAMIC_STATE_STENCIL_REFERENCE,
	VK_DYNAMIC_STATE_CULL_MODE,
	VK_DYNAMIC_STATE_FRONT_FACE,
	VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
	VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
	VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
	VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
	VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
	VK_DYNAMIC_STATE_STENCIL_OP,
	VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
};

/*
 * The modules for a pair of shader keys, compiled once. Pipelines that differ
 * only in blending, attachments or topology share them, since the source
 * depends on the keys alone. Kept for the session in g_libs, under g_lib_lock,
 * because several workers build pipelines.
 */
typedef struct Lib {
	VkShaderModule vm, fm; /* fm VK_NULL_HANDLE for depth alone */
	int ok;
} Lib;

static Map g_libs;
static pthread_mutex_t g_lib_lock = PTHREAD_MUTEX_INITIALIZER;

static const Lib *library(const LibKey *k, const uint32_t *vs,
			  const uint32_t *ps)
{
	pthread_mutex_lock(&g_lib_lock);
	Lib *l = (Lib *)map_get(&g_libs, k, sizeof *k);
	pthread_mutex_unlock(&g_lib_lock);
	if (l)
		return l;
	l = (Lib *)calloc(1, sizeof *l);
	char *src = gfx_glsl_generate(&k->vs, &k->fs, vs, ps);
	if (src) {
		/*
		 * Captured for ray tracing: no fragment function at all. The
		 * sun's maps draw depth alone unless alpha-tested, but bounce
		 * light draws its casters in color, so build_pipeline leaves
		 * the function out.
		 */
		int none = k->vs.shadow == 2;
		l->vm = compile_glsl(src, 0);
		l->fm = l->vm && !none ? compile_glsl(src, 1) : VK_NULL_HANDLE;
		l->ok = l->vm && (l->fm || none);
		free(src);
	} else
		atomic_fetch_add(&g_failures, 1);
	pthread_mutex_lock(&g_lib_lock);
	Lib *had = (Lib *)map_get(&g_libs, k, sizeof *k);
	if (had) /* another worker compiled it meanwhile */
	{
		if (l->vm)
			vkDestroyShaderModule(g_dev, l->vm, NULL);
		if (l->fm)
			vkDestroyShaderModule(g_dev, l->fm, NULL);
		free(l);
		l = had;
	} else
		map_put(&g_libs, k, sizeof *k, l);
	pthread_mutex_unlock(&g_lib_lock);
	return l;
}

static VkPipeline build_pipeline(const PipeKey *k, const uint32_t *vs,
				 const uint32_t *ps)
{
	const Lib *l = library(&k->lib, vs, ps);
	VkShaderModule vm = l->vm, fm = l->fm;
	if (k->lib.vs.shadow && !alpha_tested(&k->lib.fs) &&
	    !k->pipe.write_mask) /* depth alone: no fragment work */
		fm = VK_NULL_HANDLE;
	VkPipeline p = VK_NULL_HANDLE;
	if (l->ok) {
		VkPipelineColorBlendAttachmentState b = { 0 };
		uint32_t wm = k->pipe.write_mask;
		b.colorWriteMask = ((wm & 1) ? VK_COLOR_COMPONENT_R_BIT : 0) |
				   ((wm & 2) ? VK_COLOR_COMPONENT_G_BIT : 0) |
				   ((wm & 4) ? VK_COLOR_COMPONENT_B_BIT : 0) |
				   ((wm & 8) ? VK_COLOR_COMPONENT_A_BIT : 0);
		if (k->pipe.blend) {
			uint32_t sf = k->pipe.src, df = k->pipe.dst;
			if (sf == 12) /* BOTHSRCALPHA */
				sf = 5, df = 6;
			else if (sf == 13) /* BOTHINVSRCALPHA */
				sf = 6, df = 5;
			b.blendEnable = VK_TRUE;
			b.srcColorBlendFactor = b.srcAlphaBlendFactor =
				blend_factor(sf, k->x8);
			b.dstColorBlendFactor = b.dstAlphaBlendFactor =
				blend_factor(df, k->x8);
			/*
			 * SRC_ALPHA_SATURATE is not allowed for alpha. There it
			 * is ONE.
			 */
			if (b.srcAlphaBlendFactor ==
			    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE)
				b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			if (b.dstAlphaBlendFactor ==
			    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE)
				b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
			b.colorBlendOp = b.alphaBlendOp = blend_op(k->pipe.op);
		}
		static const VkPrimitiveTopology TOPO[3] = {
			VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
			VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
			VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
		};
		p = make_pipeline(
			vm, fm, g_layout, &b, (VkFormat)k->color,
			(VkFormat)k->depth, (VkFormat)k->stencil, TOPO[k->topo],
			k->fill ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
			DRAW_DYNAMIC,
			sizeof DRAW_DYNAMIC / sizeof DRAW_DYNAMIC[0],
			k->lib.vs.shadow == 2);
	}
	return p;
}

/*
 * One cache file record: magic, the key, then each shader's tokens (count
 * first).
 */
static void record_job(const PipeJob *j)
{
	if (!g_pipe_cache[0])
		return;
	pthread_mutex_lock(&g_file_lock);
	FILE *f = fopen(g_pipe_cache, "ab");
	if (f) {
		uint32_t v[2] = { PIPE_MAGIC, (uint32_t)sizeof(PipeKey) };
		fwrite(v, 4, 2, f);
		fwrite(&j->k, sizeof(PipeKey), 1, f);
		fwrite(&j->nvs, 4, 1, f);
		if (j->nvs)
			fwrite(j->vs, 4, j->nvs, f);
		fwrite(&j->nps, 4, 1, f);
		if (j->nps)
			fwrite(j->ps, 4, j->nps, f);
		fclose(f);
	}
	pthread_mutex_unlock(&g_file_lock);
}

static void run_job(PipeJob *j)
{
	VkPipeline p = build_pipeline(&j->k, j->vs, j->ps);
	atomic_store(&j->e->state, p ? (void *)p : PIPE_FAILED);
	if (p && j->record)
		record_job(j);
	free(j->vs);
	free(j->ps);
	free(j);
}

static void *worker(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&g_job_lock);
		while (!g_jobs)
			pthread_cond_wait(&g_job_cond, &g_job_lock);
		PipeJob *j = g_jobs;
		g_jobs = j->next;
		if (!g_jobs)
			g_jobs_tail = NULL;
		pthread_mutex_unlock(&g_job_lock);
		run_job(j);
	}
	return NULL;
}

static void queue_job(const PipeKey *k, const uint32_t *vs, uint32_t nvs,
		      const uint32_t *ps, uint32_t nps, int record)
{
	if (map_get(&g_pipes, k, sizeof *k))
		return;
	PipeEntry *e = (PipeEntry *)calloc(1, sizeof *e);
	map_put(&g_pipes, k, sizeof *k, e);
	PipeJob *j = (PipeJob *)calloc(1, sizeof *j);
	j->k = *k, j->e = e, j->record = record;
	if (nvs)
		j->vs = (uint32_t *)malloc(4u * nvs),
		memcpy(j->vs, vs, 4u * nvs), j->nvs = nvs;
	if (nps)
		j->ps = (uint32_t *)malloc(4u * nps),
		memcpy(j->ps, ps, 4u * nps), j->nps = nps;
	g_prof.pipelines++;
	if (g_sync_pipelines || !g_workers) {
		run_job(j);
		return;
	}
	pthread_mutex_lock(&g_job_lock);
	if (g_jobs_tail)
		g_jobs_tail->next = j;
	else
		g_jobs = j;
	g_jobs_tail = j;
	pthread_cond_signal(&g_job_cond);
	pthread_mutex_unlock(&g_job_lock);
}

/* At start-up, rebuilds the keys earlier sessions built, in the background. */
static void prewarm_pipelines(void)
{
	char dir[900];
	if (!cache_dir(dir, sizeof dir))
		return;
	snprintf(g_pipe_cache, sizeof g_pipe_cache, "%s/pipelines-vk.v1", dir);
	FILE *f = fopen(g_pipe_cache, "rb");
	if (!f)
		return;
	uint32_t n = 0, hdr[2];
	while (fread(hdr, 4, 2, f) == 2 && hdr[0] == PIPE_MAGIC &&
	       hdr[1] == sizeof(PipeKey)) {
		PipeKey k;
		uint32_t nvs = 0, nps = 0, *vs = NULL, *ps = NULL;
		int ok = fread(&k, sizeof k, 1, f) == 1 &&
			 fread(&nvs, 4, 1, f) == 1 && nvs <= 65536;
		if (ok && nvs)
			vs = (uint32_t *)malloc(4u * nvs),
			ok = fread(vs, 4, nvs, f) == nvs;
		ok = ok && fread(&nps, 4, 1, f) == 1 && nps <= 65536;
		if (ok && nps)
			ps = (uint32_t *)malloc(4u * nps),
			ok = fread(ps, 4, nps, f) == nps;
		if (ok)
			queue_job(&k, vs, nvs, ps, nps, 0), n++;
		free(vs);
		free(ps);
		if (!ok)
			break;
	}
	fclose(f);
	fprintf(stderr,
		"[recomp] gfx: building %u pipelines from %s in the background\n",
		n, g_pipe_cache);
}

/* The driver's pipeline cache, beside the keys */
static void vk_cache_load(void)
{
	char dir[900];
	VkPipelineCacheCreateInfo ci = {
		VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
	};
	void *data = NULL;
	if (!g_sync_pipelines && cache_dir(dir, sizeof dir)) {
		snprintf(g_vk_cache_file, sizeof g_vk_cache_file,
			 "%s/pipelines-vk.cache", dir);
		FILE *f = fopen(g_vk_cache_file, "rb");
		if (f) {
			fseek(f, 0, SEEK_END);
			long n = ftell(f);
			fseek(f, 0, SEEK_SET);
			if (n > 0 && (data = malloc((size_t)n)) &&
			    fread(data, 1, (size_t)n, f) == (size_t)n)
				ci.initialDataSize = (size_t)n,
				ci.pInitialData = data;
			fclose(f);
		}
	}
	if (vkCreatePipelineCache(g_dev, &ci, NULL, &g_vkcache) != VK_SUCCESS) {
		ci.initialDataSize = 0, ci.pInitialData = NULL;
		vkCreatePipelineCache(g_dev, &ci, NULL, &g_vkcache);
	}
	free(data);
}

/*
 * Saves the driver's cache to disk about once a minute while new pipelines
 * arrive.
 */
static void vk_cache_save(void)
{
	static uint64_t last, last_count;
	if (!g_vk_cache_file[0] || g_pipes.n == last_count)
		return;
	uint64_t now = gfx_now_ns();
	if (last && now - last < 60000000000ull)
		return;
	last = now, last_count = g_pipes.n;
	size_t n = 0;
	if (vkGetPipelineCacheData(g_dev, g_vkcache, &n, NULL) != VK_SUCCESS ||
	    !n)
		return;
	void *data = malloc(n);
	if (vkGetPipelineCacheData(g_dev, g_vkcache, &n, data) == VK_SUCCESS) {
		char tmp[1100];
		snprintf(tmp, sizeof tmp, "%s.tmp", g_vk_cache_file);
		FILE *f = fopen(tmp, "wb");
		if (f) {
			int ok = fwrite(data, 1, n, f) == n;
			fclose(f);
			if (ok)
				rename(tmp, g_vk_cache_file);
		}
	}
	free(data);
}

/*
 * The pipeline for a key, queued for building the first time. NULL until built.
 * An 8-entry MRU cache avoids hashing and probing g_pipes across repeated
 * draws.
 */
enum { PIPE_MRU = 8 };
static struct {
	PipeKey key[PIPE_MRU];
	uint64_t hash[PIPE_MRU];
	VkPipeline pipe[PIPE_MRU];
	uint8_t ord[PIPE_MRU];
	uint8_t n;
} g_pipe_mru;

static VkPipeline pipeline_for(const PipeKey *k, const uint32_t *vs_tokens,
			       const uint32_t *ps_tokens)
{
	uint64_t h;
	PipeEntry *e;
	void *st;
	VkPipeline p;

	h = gfx_key_hash(k, sizeof(*k));
	for (uint8_t i = 0; i < g_pipe_mru.n; ++i) {
		uint8_t s = g_pipe_mru.ord[i];

		if (g_pipe_mru.hash[s] == h &&
		    !memcmp(&g_pipe_mru.key[s], k, sizeof(*k))) {
			if (i) {
				memmove(&g_pipe_mru.ord[1], &g_pipe_mru.ord[0],
					i);
				g_pipe_mru.ord[0] = s;
			}
			return g_pipe_mru.pipe[s];
		}
	}
	e = (PipeEntry *)map_get(&g_pipes, k, sizeof(*k));
	if (!e) {
		uint32_t nvs = 0, nps = 0;
		uint32_t *vs = k->lib.vs.prog ? copy_tok(vs_tokens, &nvs) :
						NULL;
		uint32_t *ps = k->lib.fs.prog ? copy_tok(ps_tokens, &nps) :
						NULL;

		queue_job(k, vs, nvs, ps, nps, !g_sync_pipelines);
		free(vs);
		free(ps);
		e = (PipeEntry *)map_get(&g_pipes, k, sizeof(*k));
	}
	st = atomic_load(&e->state);
	p = st && st != PIPE_FAILED ? (VkPipeline)st : VK_NULL_HANDLE;
	if (p) {
		uint8_t s;

		if (g_pipe_mru.n < PIPE_MRU) {
			s = g_pipe_mru.n++;
			memmove(&g_pipe_mru.ord[1], &g_pipe_mru.ord[0], s);
		} else {
			s = g_pipe_mru.ord[PIPE_MRU - 1];
			memmove(&g_pipe_mru.ord[1], &g_pipe_mru.ord[0],
				PIPE_MRU - 1);
		}
		g_pipe_mru.ord[0] = s;
		g_pipe_mru.key[s] = *k;
		g_pipe_mru.hash[s] = h;
		g_pipe_mru.pipe[s] = p;
	}
	return p;
}

static uint8_t topo_class(uint32_t prim)
{
	return prim == GFX_POINTLIST			     ? 0 :
	       prim == GFX_LINELIST || prim == GFX_LINESTRIP ? 1 :
							       2;
}

/*
 * Two-way set-associative pipeline cache keyed by GfxDraw.pipe_gen and target
 * state. Skips PipeKey construction and hashing on repeated front-end states.
 */
enum { PIPE_GEN_SETS = 32 };
struct pipe_gen_ent {
	uint64_t gen;
	VkPipeline pipe;
	uint32_t color, depth, flags;
};
static struct pipe_gen_ent g_pipe_gen[PIPE_GEN_SETS][2];

static VkPipeline pipeline(const GfxDraw *d, GfxTex *depth, int *water)
{
	uint32_t color = (uint32_t)g_rt->vf;
	uint32_t dfmt = depth ? (uint32_t)depth->vf : 0;
	uint8_t has_st = depth && depth->has_stencil ? 1 : 0;
	uint8_t x8 = (uint8_t)g_rt->x8;
	uint8_t topo = topo_class(d->prim);
	uint8_t fill = (uint8_t)(d->fill == 2 && topo == 2 && g_has_lines);
	uint8_t pixel = 0;
	uint8_t wmode = (uint8_t)*water;
	uint32_t flags;
	struct pipe_gen_ent *set = NULL;
	PipeKey k;
	VkPipeline p;

	/* The world's lit draws are lit per pixel (gfx_msl.c pixel_lit). */
	if (g_fxs.fx != 0.0f && g_fxs.light != 0.0f && d->vs.lighting &&
	    !d->vs.rhw && !d->vs.prog && !d->vs.flat)
		pixel = g_fxs.light >= 2.0f ? 2 : 1;
	flags = (uint32_t)has_st | ((uint32_t)x8 << 1) | ((uint32_t)topo << 2) |
		((uint32_t)fill << 4) | ((uint32_t)wmode << 5) |
		((uint32_t)pixel << 7);
	if (d->pipe_gen) {
		uint64_t h = d->pipe_gen ^ ((uint64_t)color << 11) ^
			     ((uint64_t)dfmt << 22) ^ ((uint64_t)flags << 33);
		uint32_t idx = (uint32_t)((h * 0x9E3779B97F4A7C15ull) >> 59);

		set = g_pipe_gen[idx];
		if (set[0].gen == d->pipe_gen && set[0].color == color &&
		    set[0].depth == dfmt && set[0].flags == flags)
			return set[0].pipe;
		if (set[1].gen == d->pipe_gen && set[1].color == color &&
		    set[1].depth == dfmt && set[1].flags == flags) {
			struct pipe_gen_ent tmp = set[1];

			set[1] = set[0];
			set[0] = tmp;
			return tmp.pipe;
		}
	}
	memset(&k, 0, sizeof(k));
	k.lib.vs = d->vs;
	k.lib.fs = d->fs;
	k.pipe = d->pipe;
	k.lib.vs.water = wmode == 1;
	k.lib.fs.water = wmode;
	k.lib.vs.pixel = pixel;
	k.color = color;
	k.depth = dfmt;
	k.stencil = has_st ? dfmt : 0;
	k.x8 = x8;
	k.topo = topo;
	k.fill = fill;
	p = pipeline_for(&k, d->vs_tokens, d->ps_tokens);
	if (p) {
		if (set) {
			set[1] = set[0];
			set[0].gen = d->pipe_gen;
			set[0].pipe = p;
			set[0].color = color;
			set[0].depth = dfmt;
			set[0].flags = flags;
		}
		return p;
	}
	if (k.lib.vs.pixel) {
		/*
		 * Per-pixel lighting still building: light per vertex
		 * meanwhile.
		 */
		k.lib.vs.pixel = 0;
		p = pipeline_for(&k, d->vs_tokens, d->ps_tokens);
	}
	if (!p && *water) {
		/* Water still building: draw it as the game did meanwhile. */
		k.lib.vs.water = k.lib.fs.water = 0;
		*water = 0;
		p = pipeline_for(&k, d->vs_tokens, d->ps_tokens);
	}
	return p;
}

/* --- samplers --- */
static VkSamplerAddressMode address(uint32_t a)
{
	switch (a) {
	case 2:
		return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
	case 3:
		return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	case 4:
		return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
	case 5:
		return g_has_mirror_once ?
			       VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE :
			       VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	default:
		return VK_SAMPLER_ADDRESS_MODE_REPEAT;
	}
}

struct samp_entry {
	uint64_t key;
	VkSampler s;
	uint32_t bindless;
};

enum { SAMP_DM_SIZE = 64 };
static struct samp_entry g_samp_dm[SAMP_DM_SIZE];

static uint64_t sampler_pack_key(const GfxSampler *k)
{
	uint64_t au = k->addr_u >= 2 && k->addr_u <= 5 ? k->addr_u : 1;
	uint64_t av = k->addr_v >= 2 && k->addr_v <= 5 ? k->addr_v : 1;
	uint64_t aw = k->addr_w >= 2 && k->addr_w <= 5 ? k->addr_w : 1;
	uint64_t mag = k->mag >= 3 ? 2 : k->mag >= 2 ? 1 : 0;
	uint64_t min = k->min >= 3 ? 2 : k->min >= 2 ? 1 : 0;
	uint64_t mip = k->mip >= 2 ? 2 : k->mip == 1 ? 1 : 0;
	uint64_t aniso = ((k->min == 3 || k->mag == 3) && k->max_aniso > 1 &&
			  g_has_aniso) ?
				 (k->max_aniso > 16 ? 16 : k->max_aniso) :
				 0;
	uint64_t ml = mip ? k->max_level : 0;
	uint64_t lc = mip ? k->lod_cap : 0;
	uint32_t a = k->border >> 24, rgb = k->border & 0xFFFFFFu;
	uint64_t bc = a < 128 ? 0 : rgb >= 0x808080u ? 2 : 1;

	return 1ull | (au << 1) | (av << 4) | (aw << 7) | (mag << 10) |
	       (min << 12) | (mip << 14) | (bc << 16) | (aniso << 18) |
	       (ml << 24) | (lc << 32);
}

static VkSampler sampler_by_key(const GfxSampler *k, uint64_t pk,
				uint32_t *bindless_id)
{
	uint32_t slot = (uint32_t)((pk * 0x9E3779B97F4A7C15ull) >> 58) &
			(SAMP_DM_SIZE - 1);
	struct samp_entry *e;

	if (g_samp_dm[slot].key == pk) {
		if (bindless_id)
			*bindless_id = g_samp_dm[slot].bindless;
		return g_samp_dm[slot].s;
	}
	e = (struct samp_entry *)map_get(&g_samplers, &pk, sizeof(pk));
	if (!e) {
		VkSamplerCreateInfo si = {
			VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO
		};
		uint32_t a = k->border >> 24, rgb = k->border & 0xFFFFFFu;
		VkSampler s;

		si.addressModeU = address(k->addr_u);
		si.addressModeV = address(k->addr_v);
		si.addressModeW = address(k->addr_w);
		si.magFilter = k->mag >= 2 ? VK_FILTER_LINEAR :
					     VK_FILTER_NEAREST;
		si.minFilter = k->min >= 2 ? VK_FILTER_LINEAR :
					     VK_FILTER_NEAREST;
		si.mipmapMode = k->mip >= 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR :
					      VK_SAMPLER_MIPMAP_MODE_NEAREST;
		if ((k->min == 3 || k->mag == 3) && k->max_aniso > 1 &&
		    g_has_aniso) {
			si.anisotropyEnable = VK_TRUE;
			si.maxAnisotropy = k->max_aniso > g_max_aniso ?
						   g_max_aniso :
						   (float)k->max_aniso;
		}
		if (k->mip == 0) /* not mipmapped: the first level alone */
			si.minLod = 0.0f, si.maxLod = 0.25f;
		else {
			si.minLod = (float)k->max_level;
			si.maxLod = k->lod_cap ? (float)(k->lod_cap - 1) :
						 VK_LOD_CLAMP_NONE;
			if (si.maxLod < si.minLod)
				si.maxLod = si.minLod;
		}
		si.borderColor =
			a < 128 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
			rgb >= 0x808080u ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE :
					   VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
		VK_CHECK(vkCreateSampler(g_dev, &si, NULL, &s));
		e = (struct samp_entry *)malloc(sizeof(*e));
		e->key = pk;
		e->s = s;
		e->bindless = bindless_samp_reg(s);
		map_put(&g_samplers, &pk, sizeof(pk), e);
	} else if (g_has_bindless && !e->bindless && g_bindless.set)
		e->bindless = bindless_samp_reg(e->s);
	g_samp_dm[slot] = *e;
	if (bindless_id)
		*bindless_id = e->bindless;
	return e->s;
}

static VkSampler sampler_ex(const GfxSampler *k, uint32_t *bindless_id)
{
	return sampler_by_key(k, sampler_pack_key(k), bindless_id);
}

static VkSampler sampler(const GfxSampler *k)
{
	return sampler_ex(k, NULL);
}

/* --- drawing --- */
static VkCompareOp compare(uint32_t f)
{
	switch (f) {
	case 1:
		return VK_COMPARE_OP_NEVER;
	case 2:
		return VK_COMPARE_OP_LESS;
	case 3:
		return VK_COMPARE_OP_EQUAL;
	case 4:
		return VK_COMPARE_OP_LESS_OR_EQUAL;
	case 5:
		return VK_COMPARE_OP_GREATER;
	case 6:
		return VK_COMPARE_OP_NOT_EQUAL;
	case 7:
		return VK_COMPARE_OP_GREATER_OR_EQUAL;
	default:
		return VK_COMPARE_OP_ALWAYS;
	}
}

static VkStencilOp stencil_op(uint32_t op)
{
	switch (op) {
	case 2:
		return VK_STENCIL_OP_ZERO;
	case 3:
		return VK_STENCIL_OP_REPLACE;
	case 4:
		return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case 5:
		return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case 6:
		return VK_STENCIL_OP_INVERT;
	case 7:
		return VK_STENCIL_OP_INCREMENT_AND_WRAP;
	case 8:
		return VK_STENCIL_OP_DECREMENT_AND_WRAP;
	default:
		return VK_STENCIL_OP_KEEP;
	}
}

/*
 * D3D's viewport clamped to the target, as a Vulkan viewport with y flipped
 * (negative height), since D3D clip space has y up and Vulkan's has y down. 0
 * when none of it is left.
 */
static VkViewport
	g_set_vp; /* last viewport and scissor set (glow_new keeps them) */
static VkRect2D g_set_sc;

static int set_viewport(const uint32_t vp[6])
{
	float zmin, zmax;
	memcpy(&zmin, &vp[4], 4);
	memcpy(&zmax, &vp[5], 4);
	uint32_t w, h;
	color_size(&w, &h);
	double x = vp[0], y = vp[1], vw = vp[2], vh = vp[3];
	if (x > w)
		x = w;
	if (y > h)
		y = h;
	if (x + vw > w)
		vw = w - x;
	if (y + vh > h)
		vh = h - y;
	if (vw <= 0 || vh <= 0)
		return 0;
	VkViewport v = { (float)x, (float)(y + vh), (float)vw, (float)-vh, zmin,
			 zmax };
	if (!g_dyn.valid || memcmp(&g_dyn.vp, &v, sizeof v))
		vkCmdSetViewport(g_cb, 0, 1, &v), g_dyn.vp = v;
	g_set_vp = v;
	return 1;
}

/* GfxDraw.scissor clamped to the target. None means all of it. */
static void set_scissor(const int32_t sc[4])
{
	uint32_t w, h;
	color_size(&w, &h);
	int64_t x0 = 0, y0 = 0, x1 = w, y1 = h;
	if (sc[2] > 0) {
		x0 = sc[0] < 0 ? 0 : sc[0];
		y0 = sc[1] < 0 ? 0 : sc[1];
		x1 = (int64_t)sc[0] + sc[2];
		y1 = (int64_t)sc[1] + sc[3];
		if (x1 > w)
			x1 = w;
		if (y1 > h)
			y1 = h;
		if (x0 > x1)
			x0 = x1;
		if (y0 > y1)
			y0 = y1;
	}
	VkRect2D r = { { (int32_t)x0, (int32_t)y0 },
		       { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } };
	if (!g_dyn.valid || memcmp(&g_dyn.sc, &r, sizeof r))
		vkCmdSetScissor(g_cb, 0, 1, &r), g_dyn.sc = r;
	g_set_sc = r;
}

/* Index count for a D3D primitive count */
static uint32_t vertex_count(uint32_t prim, uint32_t n)
{
	switch (prim) {
	case GFX_POINTLIST:
		return n;
	case GFX_LINELIST:
		return n * 2;
	case GFX_LINESTRIP:
		return n + 1;
	case GFX_TRIANGLELIST:
		return n * 3;
	case GFX_TRIANGLESTRIP:
		return n + 2;
	case GFX_TRIANGLEFAN:
		return n * 3; /* as a list */
	default:
		return 0;
	}
}

static VkPrimitiveTopology vk_prim(uint32_t prim)
{
	switch (prim) {
	case GFX_POINTLIST:
		return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case GFX_LINELIST:
		return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case GFX_LINESTRIP:
		return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case GFX_TRIANGLESTRIP:
		return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	default:
		return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	}
}

/*
 * The scene filter (gfx_metal.m scene_mips). A large render target drawn
 * smaller onto a large target is sampled through its mips, built here from its
 * current contents.
 */
static void scene_mips(const GfxDraw *d)
{
	if (g_fxs.fx == 0.0f || g_fxs.filter == 0.0f || !d->vs.rhw || !g_rt)
		return;
	uint32_t tw, th;
	color_size(&tw, &th);
	/*
	 * Only onto a large target: not the flare's probe, nor the game's
	 * 256x256 targets (gfx_metal.m).
	 */
	if (tw < 512 || th < 512)
		return;
	for (int i = 0; i < 8; ++i) {
		GfxTex *t = d->tex[i];
		int wanted = d->fs.prog || i < d->fs.nstages ? d->fs.st[i].tex :
							       0;
		if (!wanted || !t || t == g_rt || !t->mipview || t->mips < 2 ||
		    t->scene)
			continue;
		if (t->w <= tw && t->h <= th)
			continue; /* not made smaller */
		if (g_gt_on > 0 && g_gt_last != GT_MIPS)
			gt_mark(GT_MIPS);
		flush_pass();
		gpu_sync();
		VkCommandBuffer cb = g_cb;
		int wh = (t->last_access & WRITE_ACCESS_BITS) != 0;

		tex_transition_range(cb, t, t->layout,
				     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				     t->last_stage, wh ? t->last_access : 0,
				     VK_PIPELINE_STAGE_2_BLIT_BIT,
				     VK_ACCESS_2_TRANSFER_READ_BIT, 0, 1);
		tex_transition_range(cb, t, VK_IMAGE_LAYOUT_UNDEFINED,
				     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				     VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
				     VK_PIPELINE_STAGE_2_BLIT_BIT,
				     VK_ACCESS_2_TRANSFER_WRITE_BIT, 1,
				     t->mips - 1);
		for (uint32_t l = 1; l < t->mips; ++l) {
			uint32_t sw, sh, dw, dh;
			level_size(t, l - 1, &sw, &sh);
			level_size(t, l, &dw, &dh);
			VkImageBlit b = { 0 };
			b.srcSubresource = (VkImageSubresourceLayers){
				VK_IMAGE_ASPECT_COLOR_BIT, l - 1, 0, 1
			};
			b.srcOffsets[1] =
				(VkOffset3D){ (int32_t)sw, (int32_t)sh, 1 };
			b.dstSubresource = (VkImageSubresourceLayers){
				VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1
			};
			b.dstOffsets[1] =
				(VkOffset3D){ (int32_t)dw, (int32_t)dh, 1 };
			vkCmdBlitImage(cb, t->img,
				       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				       t->img,
				       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
				       &b, VK_FILTER_LINEAR);
			tex_transition_range(
				cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				VK_PIPELINE_STAGE_2_BLIT_BIT,
				VK_ACCESS_2_TRANSFER_WRITE_BIT,
				VK_PIPELINE_STAGE_2_BLIT_BIT,
				VK_ACCESS_2_TRANSFER_READ_BIT, l, 1);
		}
		tex_transition_range(cb, t,
				     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				     VK_PIPELINE_STAGE_2_BLIT_BIT,
				     VK_ACCESS_2_TRANSFER_WRITE_BIT,
				     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0,
				     t->mips);
		t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		t->last_stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		t->last_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
		t->scene = g_serial, t->used = g_serial, t->rec = g_cb_index;
	}
}

/*
 * --- the sun's shadow map: the scene's casters, drawn again from the sun ---
 *
 * Each opaque draw of the scene (GfxDraw.caster) is recorded as it is encoded:
 * its pipeline key and its buffers, uniforms and textures, all alive until the
 * frame ends. When the scene is done (gfx_scene_done) they are drawn again into
 * a depth map from the sun, as in gfx_metal.m. A record also keeps where its
 * bytes are on the CPU, because the cache copies what the game rewrites.
 */
typedef struct Caster {
	LibKey lib;
	const uint32_t *vs, *ps;
	VkBuffer vb[GFX_NSTREAMS], ub, ib;
	VkDeviceSize voff[GFX_NSTREAMS], uoff, ioff;
	/* whole CPU buffer each is bound from, and size */
	const uint8_t *vbp[GFX_NSTREAMS];
	size_t vblen[GFX_NSTREAMS];
	const uint8_t *ibp;
	size_t iblen;
	const GfxU *up; /* uniforms as bound: g_caster_u, not the ring */
	/*
	 * Textures for an alpha test and the bounce light's map (in color). The
	 * cache keeps only an alpha test's.
	 */
	VkImageView tex[8];
	GfxSampler samp[8];
	VkPrimitiveTopology prim;
	uint32_t n, vstart;
	uint8_t itype; /* 0 no indices, 2 or 4 bytes each */
	uint8_t fixed; /* all from buffers the game keeps (zone): cached */
	uint8_t keep; /* placed object, not fixed: cached as a copy */
	uint8_t has_pos;
	uint8_t lost_tex; /* alpha test texture destroyed: drawn, not cached */
	int32_t zbias;
	float clip0[4]; /* first vertex in clip space (gfx_clip0) */
} Caster;

static Caster *g_casters;
static uint32_t g_ncasters, g_casters_cap;
/*
 * Each caster's uniforms in host memory (g_casters[i].up is &g_caster_u[i]), as
 * in gfx_d3d12.c. The ring is write-combined, so reading it back is uncached.
 * sun_cache_update's copy from it took 40 ms of a 50 ms frame in Bastok
 * Markets.
 */
static GfxU *g_caster_u;

static void casters_clear(void)
{
	g_ncasters = 0;
}

/*
 * --- the glow: additive draws drawn again for the post bloom ---
 *
 * The world's lamps, spell effects and the sun's halo are additive draws
 * (destination blended by ONE). Each one into a 3D scene's target is recorded
 * as it is encoded: its pipeline, dynamic state and bindings, all alive until
 * the frame ends. When the scene is done, post_glow draws them again onto black
 * over the scene's depth. That gives what glows, as bright as it was added
 * (post_bloom; gfx_metal.m's glow_new).
 */
typedef struct Glow {
	const GfxTex
		*rt; /* target, compared only (gfx_tex_destroy drops glows) */
	VkFormat fmt; /* the format its pipeline was built for */
	GfxTex *depth_tex; /* depth texture tested (NULL: none) */
	VkImageView depth; /* depth attachment tested (VK_NULL_HANDLE: none) */
	int stencil; /* that attachment has stencil */
	VkPipeline pipe;
	VkViewport vp;
	VkRect2D sc;
	VkCompareOp zfunc;
	VkCullModeFlags cull;
	VkPrimitiveTopology topo;
	uint8_t ztest, nw, indexed;
	uint8_t stale; /* a target it sampled was drawn again */
	const GfxTex *targets[8]; /* the render targets it sampled, else NULL */
	int32_t zbias;
	uint32_t bind; /* its nw bindings, from here in g_glow_binds */
	VkBuffer ib;
	VkDeviceSize ioff;
	VkIndexType itype;
	uint32_t n, vstart;
} Glow;

static Glow *g_glows;
static uint32_t g_nglows, g_glows_cap;
/* A glow's binding: a write of one buffer or one image */
typedef struct GlowBind {
	uint32_t binding;
	VkDescriptorType type;
	union {
		VkDescriptorBufferInfo b;
		VkDescriptorImageInfo i;
	};
} GlowBind;
static GlowBind *g_glow_binds;
static uint32_t g_nglow_binds, g_glow_binds_cap;

static void glows_clear(void)
{
	g_nglows = g_nglow_binds = 0;
}

/* Keeps the draw's writes for its glow. */
static void glow_binds(Glow *g, const VkWriteDescriptorSet *w, uint32_t nw)
{
	if (g_nglow_binds + nw > g_glow_binds_cap) {
		while (g_nglow_binds + nw > g_glow_binds_cap)
			g_glow_binds_cap =
				g_glow_binds_cap ? g_glow_binds_cap * 2 : 4096;
		g_glow_binds = (GlowBind *)realloc(
			g_glow_binds, g_glow_binds_cap * sizeof *g_glow_binds);
	}
	g->bind = g_nglow_binds, g->nw = (uint8_t)nw;
	for (uint32_t k = 0; k < nw; ++k) {
		GlowBind *b = &g_glow_binds[g_nglow_binds++];
		b->binding = w[k].dstBinding, b->type = w[k].descriptorType;
		if (w[k].pBufferInfo)
			b->b = *w[k].pBufferInfo;
		else
			b->i = *w[k].pImageInfo;
	}
}

/*
 * The game draws some effect textures into small targets and reuses them in
 * the frame. A glow that sampled one is drawn again only at the frame's end,
 * when the target holds something else. Drop those once t is drawn or copied
 * to again.
 */
static void glows_redrawn(const GfxTex *t)
{
	for (uint32_t i = 0; i < g_nglows; ++i)
		for (int k = 0; k < 8; ++k)
			if (g_glows[i].targets[k] == t)
				g_glows[i].stale = 1;
}

/* When a target goes, its glows go too. */
static void glows_forget(const GfxTex *t)
{
	uint32_t k = 0;
	for (uint32_t i = 0; i < g_nglows; ++i)
		if (g_glows[i].rt != t && g_glows[i].depth_tex != t)
			g_glows[k++] = g_glows[i];
	g_nglows = k;
}

/*
 * A glow record for this draw if it glows: post bloom on, and an additive 3D
 * draw into the target's first level.
 */
static Glow *glow_new(const GfxDraw *d, int water)
{
	if (g_fxs.post_bloom <= 0.0f || g_fxs.bloom_emissive_fx <= 0.0f ||
	    water || d->vs.rhw || !d->pipe.blend || d->pipe.dst != 2 ||
	    d->depth.stencil || g_rt_face || g_rt_level || !g_rt ||
	    g_nglows >= 4096)
		return NULL;
	/*
	 * Not the sky's own layers, which are drawn round the camera (no
	 * translation in world x view) and would haze the whole sky. The sun
	 * and a bright sky glow through the threshold instead.
	 */
	if (!d->vs.prog &&
	    fabsf(d->u.wv[12]) + fabsf(d->u.wv[13]) + fabsf(d->u.wv[14]) <
		    1e-3f)
		return NULL;
	if (g_nglows == g_glows_cap)
		g_glows_cap = g_glows_cap ? g_glows_cap * 2 : 256,
		g_glows = (Glow *)realloc(g_glows, g_glows_cap * sizeof(Glow));
	Glow *g = &g_glows[g_nglows++];
	memset(g, 0, sizeof *g);
	g->rt = g_rt, g->fmt = g_rt->vf, g->zbias = d->zbias;
	return g;
}

/*
 * Clip-space position of the draw's first vertex in out (gfx_clip0). 0 when it
 * cannot be found.
 */
static int draw_clip0(const GfxDraw *d, float out[4])
{
	const uint8_t *base[GFX_NSTREAMS];
	size_t have[GFX_NSTREAMS];
	for (int s = 0; s < GFX_NSTREAMS; ++s) {
		base[s] = NULL, have[s] = 0;
		if (d->buf[s]) {
			const GfxBuf *b = d->buf[s];
			const uint8_t *p = b->cpu ? b->cpu :
						    (const uint8_t *)b->p;
			uint32_t n = b->cpu ? b->cpu_size : b->size;

			if (p) {
				base[s] = p + d->buf_off[s];
				have[s] = n > d->buf_off[s] ?
						  n - d->buf_off[s] :
						  0;
			}
		} else if (d->data[s])
			base[s] = (const uint8_t *)d->data[s],
			have[s] = d->size[s];
	}
	return gfx_clip0(d, base, have, out);
}

/*
 * A shader's tokens kept for casters. DeleteVertexShader frees the game's copy,
 * but a sun cache entry may build its shadow pipeline from them long after. One
 * copy per program (its hash, as in the pipeline keys), kept for the session.
 */
static const uint32_t *tokens_kept(uint32_t prog, int pixel, const uint32_t *t)
{
	static Map kept;
	static uint32_t last_prog[2];
	static const uint32_t *last[2];
	if (!prog || !t)
		return t;
	if (last[pixel] && last_prog[pixel] == prog)
		return last[pixel];
	uint64_t key = (uint64_t)prog << 1 | (uint64_t)pixel;
	uint32_t *c = (uint32_t *)map_get(&kept, &key, sizeof key);
	if (!c) {
		uint32_t n;
		c = copy_tok(t, &n);
		map_put(&kept, &key, sizeof key, c);
	}
	last_prog[pixel] = prog, last[pixel] = c;
	return c;
}

static Caster *caster_new(const GfxDraw *d)
{
	if (g_ncasters == g_casters_cap) {
		g_casters_cap = g_casters_cap ? g_casters_cap * 2 : 1024;
		g_casters = (Caster *)realloc(g_casters,
					      g_casters_cap * sizeof(Caster));
		g_caster_u = (GfxU *)realloc(g_caster_u,
					     g_casters_cap * sizeof(GfxU));
		for (uint32_t i = 0; i < g_ncasters; ++i)
			g_casters[i].up = &g_caster_u[i];
	}
	Caster *c = &g_casters[g_ncasters];
	memset(c, 0, sizeof *c);
	c->up = &g_caster_u[g_ncasters++];
	c->lib.vs = d->vs, c->lib.fs = d->fs;
	c->vs = tokens_kept(d->vs.prog, 0, d->vs_tokens),
	c->ps = tokens_kept(d->fs.prog, 1, d->ps_tokens);
	c->zbias = d->zbias;
	c->fixed = d->prim != GFX_TRIANGLEFAN && (!d->indices || d->ibuf);
	c->has_pos = (uint8_t)draw_clip0(d, c->clip0);
	return c;
}

static int water_mode(const GfxDraw *d);
static int water_capture(void);
static uint32_t water_bind(VkWriteDescriptorSet *w, VkDescriptorBufferInfo *bi,
			   VkDescriptorImageInfo *ii);

static VkImageView fsr_view(GfxTex *t, const uint32_t vp[6]);

static void draw_encode(const GfxDraw *d)
{
	/*
	 * The world drawn onto a larger target (FSR 1): what is sampled in its
	 * place, made first because it ends the pass.
	 */
	VkImageView fsr[8] = { 0 };
	if (g_fxs.upscale >= 0.5f && d->vs.rhw && g_rt)
		for (int i = 0; i < 8; ++i) {
			int wanted = d->fs.prog || i < d->fs.nstages ?
					     d->fs.st[i].tex :
					     0;
			if (wanted == 1 && d->tex[i] && d->tex[i] != g_rt)
				fsr[i] = fsr_view(d->tex[i], d->vp);
		}
	int water = g_rt ? water_mode(d) : 0;
	if (water && !water_capture())
		water = 0;
	for (int i = 0; i < 8; ++i) {
		int wanted = d->fs.prog || i < d->fs.nstages ? d->fs.st[i].tex :
							       0;
		GfxTex *t = d->tex[i];

		if (wanted && t && t != g_rt && t->use != GFX_USE_DEPTH &&
		    !fsr[i])
			tex_sample_fast(t);
	}
	if (!begin_pass()) {
		gfx_prof_skip(GFX_SKIP_NO_TARGET);
		return;
	}
	GfxTex *depth = depth_attachment();
	VkPipeline p = pipeline(d, depth, &water);
	if (!p) {
		gfx_prof_skip(
			GFX_SKIP_PIPELINE); /* still building (or failed) */
		return;
	}
	if (!set_viewport(d->vp))
		return;
	VkCommandBuffer cb = g_cb;
	if (p != g_bound)
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p),
			g_bound = p;
	set_scissor(d->scissor);
	GfxDepthKey dk = d->depth;
	if (!depth)
		memset(&dk, 0, sizeof dk);
	int stencil = dk.stencil && depth && depth->has_stencil,
	    v = g_dyn.valid;
	VkBool32 zt = dk.zenable ? VK_TRUE : VK_FALSE,
		 zw = dk.zenable && dk.zwrite ? VK_TRUE : VK_FALSE;
	VkCompareOp zop = dk.zenable ? compare(dk.zfunc) : VK_COMPARE_OP_ALWAYS;
	if (!v || g_dyn.zt != zt)
		vkCmdSetDepthTestEnable(cb, zt), g_dyn.zt = zt;
	if (!v || g_dyn.zw != zw)
		vkCmdSetDepthWriteEnable(cb, zw), g_dyn.zw = zw;
	if (!v || g_dyn.zop != zop)
		vkCmdSetDepthCompareOp(cb, zop), g_dyn.zop = zop;
	VkBool32 st = stencil ? VK_TRUE : VK_FALSE;
	if (!v || g_dyn.st != st)
		vkCmdSetStencilTestEnable(cb, st), g_dyn.st = st;
	VkStencilOp sf = stencil ? stencil_op(dk.sfail) : VK_STENCIL_OP_KEEP;
	VkStencilOp sp = stencil ? stencil_op(dk.spass) : VK_STENCIL_OP_KEEP,
		    sz = stencil ? stencil_op(dk.szfail) : VK_STENCIL_OP_KEEP;
	VkCompareOp sop = stencil ? compare(dk.sfunc) : VK_COMPARE_OP_ALWAYS;
	uint32_t sread = stencil ? dk.sread : 0xFF,
		 swrite = stencil ? dk.swrite : 0,
		 sref = stencil ? d->stencil_ref : 0;
	if (!v || g_dyn.sf != sf || g_dyn.sp != sp || g_dyn.sz != sz ||
	    g_dyn.sop != sop) {
		vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sf, sp,
				  sz, sop);
		g_dyn.sf = sf, g_dyn.sp = sp, g_dyn.sz = sz, g_dyn.sop = sop;
	}
	if (!v || g_dyn.sread != sread)
		vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
					   sread),
			g_dyn.sread = sread;
	if (!v || g_dyn.swrite != swrite)
		vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
					 swrite),
			g_dyn.swrite = swrite;
	if (!v || g_dyn.sref != sref)
		vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
					 sref),
			g_dyn.sref = sref;
	/*
	 * D3D's front faces are clockwise on screen. CULL_CCW (the default)
	 * culls the back ones.
	 */
	if (!v)
		vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
	VkCullModeFlags cull = d->cull == 3 ? VK_CULL_MODE_BACK_BIT :
			       d->cull == 2 ? VK_CULL_MODE_FRONT_BIT :
					      VK_CULL_MODE_NONE;
	if (!v || g_dyn.cull != cull)
		vkCmdSetCullMode(cb, cull), g_dyn.cull = cull;
	VkBool32 dbe = d->zbias ? VK_TRUE : VK_FALSE;
	if (!v || g_dyn.dbe != dbe)
		vkCmdSetDepthBiasEnable(cb, dbe), g_dyn.dbe = dbe;
	if (!v || g_dyn.bias != (float)d->zbias)
		vkCmdSetDepthBias(cb, -(float)d->zbias, 0.0f,
				  -(float)d->zbias * 0.5f),
			g_dyn.bias = (float)d->zbias;
	VkPrimitiveTopology topo = vk_prim(d->prim);
	if (!v || g_dyn.topo != topo)
		vkCmdSetPrimitiveTopology(cb, topo), g_dyn.topo = topo;
	if (!v) {
		g_dyn.ib = VK_NULL_HANDLE;
		g_draw_desc.valid = 0;
		g_draw_desc.stream_set = 0;
		g_draw_desc.tex_set = 0;
	}
	uint32_t smask = 0;
	int dvalid;
	VkWriteDescriptorSet w[B_COUNT];
	VkDescriptorBufferInfo bi[GFX_NSTREAMS + 2];
	VkDescriptorImageInfo ii[10];
	uint32_t nw = 0;
	size_t need;
	Caster *rec;
	uint32_t rem[GFX_NSTREAMS] = { 0 };
	int any_rem = 0;
	int32_t adj_off[20];
	size_t off_pos = offsetof(GfxU, offset);
	size_t off_end = off_pos + sizeof(adj_off);
	VkBuffer ub;
	VkDeviceSize uoff;
	int u_same;

	g_dyn.valid = 1;
	dvalid = g_draw_desc.valid;
	for (int r = 0; r < GFX_NREGS; ++r)
		if (d->vs.el[r].used)
			smask |= 1u << d->vs.el[r].stream;
	/*
	 * The uniforms the draw's functions read, as in gfx_metal.m: what the
	 * key uses, with room for the whole struct. Each stream's bytes past
	 * its binding's aligned offset are added to its registers.
	 */
	need = offsetof(GfxU, light) + (size_t)d->vs.nlights * sizeof(GfxLight);
	if (d->vs.prog)
		need = offsetof(GfxU, psc);
	if (d->fs.prog)
		need = sizeof(GfxU);
	if (d->caster && !g_rt_face && !g_rt_level && depth)
		g_rt->depth_world = depth;
	rec = d->caster && g_fxs.fx != 0.0f && g_fxs.sun > 0.0f ?
		      caster_new(d) :
		      NULL;
	for (int s = 0; s < GFX_NSTREAMS; ++s) {
		int used = (smask >> s) & 1;
		VkDescriptorBufferInfo *b = &bi[1 + s];

		if (!used && !rec)
			continue;
		if (d->buf[s]) {
			VkDeviceSize at =
				d->buf_off[s] / g_ssbo_align * g_ssbo_align;

			rem[s] = (uint32_t)(d->buf_off[s] - at);
			any_rem |= rem[s] != 0;
			*b = (VkDescriptorBufferInfo){ d->buf[s]->b, at,
						       VK_WHOLE_SIZE };
			d->buf[s]->used = g_serial;
			if (rec) {
				rec->vb[s] = d->buf[s]->b, rec->voff[s] = at;
				rec->vbp[s] = (const uint8_t *)d->buf[s]->p,
				rec->vblen[s] = d->buf[s]->size;
				if (buf_volatile(d->buf[s]))
					rec->fixed = 0;
			}
		} else if (d->data[s] && d->size[s]) {
			VkBuffer vb;
			VkDeviceSize voff;
			void *vp = ring(d->size[s], g_ssbo_align, &vb, &voff);

			memcpy(vp, d->data[s], d->size[s]);
			*b = (VkDescriptorBufferInfo){ vb, voff,
						       (d->size[s] + 3) & ~3u };
			if (rec)
				rec->vb[s] = vb, rec->voff[s] = voff,
				rec->vbp[s] = g_ring_base,
				rec->vblen[s] = g_ring_size, rec->fixed = 0;
		} else {
			*b = (VkDescriptorBufferInfo){ g_dummy, 0,
						       VK_WHOLE_SIZE };
			if (rec)
				rec->vb[s] = g_dummy;
		}
		if (!used)
			continue;
		if (!dvalid || !(g_draw_desc.stream_set & (1u << s)) ||
		    g_draw_desc.stream[s].buffer != b->buffer ||
		    g_draw_desc.stream[s].offset != b->offset ||
		    g_draw_desc.stream[s].range != b->range) {
			w[nw] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			w[nw].dstBinding = B_STREAM0 + (uint32_t)s;
			w[nw].descriptorCount = 1;
			w[nw].descriptorType =
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			w[nw++].pBufferInfo = b;
			g_draw_desc.stream[s] = *b;
			g_draw_desc.stream_set |= (uint8_t)(1u << s);
		}
	}
	if (any_rem) {
		memcpy(adj_off, d->u.offset, sizeof(adj_off));
		for (int r = 0; r < GFX_NREGS; ++r)
			if (d->vs.el[r].used && rem[d->vs.el[r].stream])
				adj_off[r] += (int32_t)rem[d->vs.el[r].stream];
	}
	u_same = d->u_gen && !any_rem &&
		 g_draw_desc.last_u_serial == g_serial &&
		 g_draw_desc.last_u_gen == d->u_gen &&
		 g_draw_desc.last_u_need >= need;
	if (u_same) {
		ub = g_draw_desc.last_u_buf;
		uoff = g_draw_desc.last_u_off;
	} else {
		GfxU *u = (GfxU *)ring_ubo(need, sizeof(GfxU), &ub, &uoff);

		if (!any_rem) {
			memcpy(u, &d->u, need);
		} else {
			memcpy(u, &d->u, off_pos);
			memcpy((uint8_t *)u + off_pos, adj_off,
			       sizeof(adj_off));
			if (need > off_end)
				memcpy((uint8_t *)u + off_end,
				       (const uint8_t *)&d->u + off_end,
				       need - off_end);
		}
		g_draw_desc.last_u_gen = any_rem ? 0 : d->u_gen;
		g_draw_desc.last_u_serial = g_serial;
		g_draw_desc.last_u_need = need;
		g_draw_desc.last_u_buf = ub;
		g_draw_desc.last_u_off = uoff;
	}
	if (rec) {
		rec->ub = ub;
		rec->uoff = uoff;
		memcpy(&g_caster_u[g_ncasters - 1], &d->u, need);
		if (any_rem)
			memcpy(g_caster_u[g_ncasters - 1].offset, adj_off,
			       sizeof(adj_off));
	}
	bi[0] = (VkDescriptorBufferInfo){ ub, uoff, sizeof(GfxU) };
	if (!dvalid || g_draw_desc.u.buffer != ub ||
	    g_draw_desc.u.offset != uoff) {
		w[nw] = (VkWriteDescriptorSet){
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w[nw].dstBinding = B_U;
		w[nw].descriptorCount = 1;
		w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		w[nw++].pBufferInfo = &bi[0];
		g_draw_desc.u = bi[0];
	}
	uint32_t tmask = 0;

	for (int i = 0; i < 8; ++i) {
		int wanted = d->fs.prog || i < d->fs.nstages ? d->fs.st[i].tex :
							       0;
		if (!wanted)
			continue;
		tmask |= 1u << i;
		GfxTex *t = d->tex[i];
		VkImageView view;
		GfxSampler sk = d->samp[i];

		if (!t || t == g_rt || t->use == GFX_USE_DEPTH ||
		    (wanted == 2) != (t->type == GFX_TEX_CUBE))
			view = wanted == 2 ? g_dummycube->view :
					     g_dummy2d->view;
		else if (fsr[i])
			view = fsr[i], t->used = g_serial, t->rec = g_cb_index;
		else {
			view = t->view;
			if (g_fxs.fx != 0.0f) {
				/*
				 * The world's solid textures with every mip
				 * present: trilinear and anisotropic
				 * (gfx_metal.m draw_encode).
				 */
				if (!d->vs.rhw && d->depth.zwrite &&
				    !d->fs.st[i].projected &&
				    g_fxs.aniso > 1.0f && t->levels > 1 &&
				    t->levels < 32 &&
				    t->filled == (1u << t->levels) - 1 &&
				    sk.min >= 2)
					sk.min = 3, sk.mip = 2,
					sk.max_aniso =
						(uint8_t)(g_fxs.aniso > 16.0f ?
								  16.0f :
								  g_fxs.aniso);
				/*
				 * The finished scene drawn smaller: sample
				 * through its mips.
				 */
				else if (t->scene && t->mipview)
					sk.min = 3, sk.mag = 2, sk.mip = 2,
					sk.max_aniso = 16, sk.max_level = 0,
					view = t->mipview;
			}
			t->used = g_serial, t->rec = g_cb_index;
		}
		ii[i] = (VkDescriptorImageInfo){
			sampler(&sk), view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		if (!dvalid || !(g_draw_desc.tex_set & (1u << i)) ||
		    g_draw_desc.tex[i].sampler != ii[i].sampler ||
		    g_draw_desc.tex[i].imageView != ii[i].imageView) {
			w[nw] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			w[nw].dstBinding = B_TEX0 + (uint32_t)i;
			w[nw].descriptorCount = 1;
			w[nw].descriptorType =
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			w[nw++].pImageInfo = &ii[i];
			g_draw_desc.tex[i] = ii[i];
			g_draw_desc.tex_set |= (uint8_t)(1u << i);
		}
		if (rec)
			rec->tex[i] = view, rec->samp[i] = sk;
	}
	if (water)
		nw += water_bind(&w[nw], &bi[GFX_NSTREAMS + 1], &ii[8]);
	if (nw)
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, nw, w);
	g_draw_desc.valid = 1;

	uint32_t n = vertex_count(d->prim, d->count);
	VkBuffer buf;
	VkDeviceSize off;
	if (rec)
		rec->prim = vk_prim(d->prim), rec->n = n,
		rec->vstart = d->vertex_start;
	Glow *gl = glow_new(d, water);
	if (gl) {
		gl->depth_tex = depth;
		gl->depth = depth ? attachment_view(depth, 0, 0) :
				    VK_NULL_HANDLE,
		gl->stencil = depth && depth->has_stencil;
		gl->pipe = p, gl->vp = g_set_vp, gl->sc = g_set_sc;
		gl->ztest = dk.zenable != 0,
		gl->zfunc = dk.zenable ? compare(dk.zfunc) :
					 VK_COMPARE_OP_ALWAYS;
		gl->cull = d->cull == 3 ? VK_CULL_MODE_BACK_BIT :
			   d->cull == 2 ? VK_CULL_MODE_FRONT_BIT :
					  VK_CULL_MODE_NONE;
		gl->topo = vk_prim(d->prim);
		gl->n = n;
		gl->vstart = d->vertex_start;
		{
			VkWriteDescriptorSet gw[B_COUNT];
			uint32_t gnw = 0;

			gw[gnw] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			gw[gnw].dstBinding = B_U;
			gw[gnw].descriptorCount = 1;
			gw[gnw].descriptorType =
				VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			gw[gnw++].pBufferInfo = &bi[0];
			for (int s = 0; s < GFX_NSTREAMS; ++s) {
				if (!(smask & (1u << s)))
					continue;
				gw[gnw] = (VkWriteDescriptorSet){
					VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
				};
				gw[gnw].dstBinding = B_STREAM0 + (uint32_t)s;
				gw[gnw].descriptorCount = 1;
				gw[gnw].descriptorType =
					VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				gw[gnw++].pBufferInfo = &bi[1 + s];
			}
			for (int i = 0; i < 8; ++i) {
				if (!(tmask & (1u << i)))
					continue;
				gw[gnw] = (VkWriteDescriptorSet){
					VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
				};
				gw[gnw].dstBinding = B_TEX0 + (uint32_t)i;
				gw[gnw].descriptorCount = 1;
				gw[gnw].descriptorType = COMB_SAMP_TYPE;
				gw[gnw++].pImageInfo = &ii[i];
			}
			glow_binds(gl, gw, gnw);
		}
		for (int i = 0; i < 8; ++i) {
			const GfxTex *t = d->tex[i];

			if ((tmask & (1u << i)) && t &&
			    t->use != GFX_USE_SAMPLE)
				gl->targets[i] = t;
		}
	}
	if (d->prim == GFX_TRIANGLEFAN) {
		/* A list with the same vertices, as on Metal */
		uint32_t *idx = (uint32_t *)ring((size_t)n * 4, 16, &buf, &off);

		for (uint32_t i = 0; i < d->count; ++i) {
			uint32_t k[3] = { 0, i + 1, i + 2 };

			for (int j = 0; j < 3; ++j) {
				if (!d->indices)
					idx[3 * i + j] = d->vertex_start + k[j];
				else if (d->index_size == 2)
					idx[3 * i + j] =
						((const uint16_t *)
							 d->indices)[k[j]];
				else
					idx[3 * i + j] =
						((const uint32_t *)
							 d->indices)[k[j]];
			}
		}
		vkCmdBindIndexBuffer(cb, buf, off, VK_INDEX_TYPE_UINT32);
		g_dyn.ib = buf, g_dyn.ioff = off,
		g_dyn.itype = VK_INDEX_TYPE_UINT32;
		vkCmdDrawIndexed(cb, n, 1, 0, 0, 0);
		if (rec)
			rec->prim = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
			rec->ib = buf, rec->ioff = off, rec->ibp = g_ring_base,
			rec->iblen = g_ring_size, rec->itype = 4;
		if (gl)
			gl->indexed = 1, gl->ib = buf, gl->ioff = off,
			gl->itype = VK_INDEX_TYPE_UINT32;
	} else if (d->ibuf) {
		d->ibuf->used = g_serial;
		if (rec) {
			rec->ib = d->ibuf->b, rec->ioff = d->ibuf_off,
			rec->itype = (uint8_t)(d->index_size == 2 ? 2 : 4);
			rec->ibp = (const uint8_t *)d->ibuf->p,
			rec->iblen = d->ibuf->size;
			if (buf_volatile(d->ibuf))
				rec->fixed = 0;
		}
		VkIndexType itype = d->index_size == 2 ? VK_INDEX_TYPE_UINT16 :
							 VK_INDEX_TYPE_UINT32;
		if (g_dyn.ib != d->ibuf->b || g_dyn.ioff != d->ibuf_off ||
		    g_dyn.itype != itype) {
			vkCmdBindIndexBuffer(cb, d->ibuf->b, d->ibuf_off,
					     itype);
			g_dyn.ib = d->ibuf->b, g_dyn.ioff = d->ibuf_off,
			g_dyn.itype = itype;
		}
		vkCmdDrawIndexed(cb, n, 1, 0, 0, 0);
		if (gl)
			gl->indexed = 1, gl->ib = d->ibuf->b,
			gl->ioff = d->ibuf_off, gl->itype = itype;
	} else if (d->indices) {
		void *idx = ring((size_t)n * d->index_size, 16, &buf, &off);
		memcpy(idx, d->indices, (size_t)n * d->index_size);
		VkIndexType itype = d->index_size == 2 ? VK_INDEX_TYPE_UINT16 :
							 VK_INDEX_TYPE_UINT32;
		vkCmdBindIndexBuffer(cb, buf, off, itype);
		g_dyn.ib = buf, g_dyn.ioff = off, g_dyn.itype = itype;
		vkCmdDrawIndexed(cb, n, 1, 0, 0, 0);
		if (rec)
			rec->ib = buf, rec->ioff = off, rec->ibp = g_ring_base,
			rec->iblen = g_ring_size,
			rec->itype = (uint8_t)(d->index_size == 2 ? 2 : 4);
		if (gl)
			gl->indexed = 1, gl->ib = buf, gl->ioff = off,
			gl->itype = itype;
	} else
		vkCmdDraw(cb, n, 1, d->vertex_start, 0);
}

void gfx_draw(const GfxDraw *d)
{
	if (!g_dev || !d->count)
		return;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	scene_mips(d);
	if (g_gt_on > 0 && d->site != g_gt_last)
		gt_mark(d->site);
	draw_encode(d);
	if (g_gt_on > 0 && g_gt[g_frame].n)
		g_gt[g_frame].draws[g_gt[g_frame].n - 1]++;
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0, g_prof.draws++;
}

/* --- clears --- */
void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	if (!g_dev || !g_rt)
		return;
	if (!g_ds)
		flags &= 1;
	if (!flags)
		return;
	float c[4] = { ((color >> 16) & 255) / 255.0f,
		       ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f,
		       (color >> 24) / 255.0f };
	uint32_t w, h;
	color_size(&w, &h);
	int whole = !nrects && vp[0] == 0 && vp[1] == 0 && vp[2] >= w &&
		    vp[3] >= h;
	if (whole) {
		/* The next pass starts cleared, so close this one. */
		end_pass();
		g_pending_clear |= flags;
		if (flags & 1)
			memcpy(g_clear_color, c, sizeof c);
		if (flags & 2)
			g_clear_z = z;
		if (flags & 4)
			g_clear_stencil = stencil;
		return;
	}
	if (!begin_pass())
		return;
	GfxTex *depth = depth_attachment();
	VkClearAttachment ca[2];
	uint32_t nca = 0;
	if (flags & 1) {
		ca[nca].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		ca[nca].colorAttachment = 0;
		memcpy(ca[nca++].clearValue.color.float32, c, sizeof c);
	}
	VkImageAspectFlags za =
		((flags & 2) && depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
		((flags & 4) && depth && depth->has_stencil ?
			 VK_IMAGE_ASPECT_STENCIL_BIT :
			 0);
	if (za) {
		ca[nca].aspectMask = za;
		ca[nca].colorAttachment = 0;
		ca[nca].clearValue.depthStencil.depth = z;
		ca[nca++].clearValue.depthStencil.stencil = stencil;
	}
	if (!nca)
		return;
	/* The viewport, intersected with each rectangle */
	int32_t vx0 = (int32_t)vp[0], vy0 = (int32_t)vp[1],
		vx1 = vx0 + (int32_t)vp[2], vy1 = vy0 + (int32_t)vp[3];
	if (vx1 > (int32_t)w)
		vx1 = (int32_t)w;
	if (vy1 > (int32_t)h)
		vy1 = (int32_t)h;
	int32_t whole_rect[4] = { vx0, vy0, vx1, vy1 };
	if (!nrects)
		rects = whole_rect, nrects = 1;
	for (uint32_t i = 0; i < nrects; ++i) {
		int32_t x0 = rects[4 * i] > vx0 ? rects[4 * i] : vx0,
			y0 = rects[4 * i + 1] > vy0 ? rects[4 * i + 1] : vy0;
		int32_t x1 = rects[4 * i + 2] < vx1 ? rects[4 * i + 2] : vx1,
			y1 = rects[4 * i + 3] < vy1 ? rects[4 * i + 3] : vy1;
		if (x0 < 0)
			x0 = 0;
		if (y0 < 0)
			y0 = 0;
		if (x1 <= x0 || y1 <= y0)
			continue;
		VkClearRect r = { { { x0, y0 },
				    { (uint32_t)(x1 - x0),
				      (uint32_t)(y1 - y0) } },
				  0,
				  1 };
		vkCmdClearAttachments(g_cb, nca, ca, 1, &r);
	}
}

/*
 * --- scene effects (gfx_scene_done) ---
 *
 * gfx_metal.m's, on Vulkan. When fx is on, these run in place on the finished
 * 3D scene: ambient occlusion, the sun's shadows (maps and contact shadows),
 * height fog, bloom, god rays and a color grade. FXAA runs on its own (aa). The
 * passes are FX_MSL's in GLSL, one text with each pass under FX_<NAME>.
 * Uniforms are FxU (gfx_scene.h) at binding 0, textures t0..t5 at 1-6, and the
 * sun's maps again through a compare sampler at 7 and 8. Each pass is a
 * full-screen triangle into its own target.
 */
static const char FX_GLSL[] =
	"layout(std140, set = 0, binding = 0) uniform FxUB {\n"
	"  vec4 proj;   // P00, P11, P20, P21\n"
	"  vec4 zp;     // P22, P32, viewport MinZ, MaxZ\n"
	"  vec4 vp;     // the scene viewport in target pixels: x, y, width, height\n"
	"  vec4 size;   // target width, height; occlusion width, height\n"
	"  vec4 ao;     // radius, strength, bias, largest radius in pixels\n"
	"  vec4 grade;  // strength, saturation, contrast, debug\n"
	"  vec4 hand;   // P23: 1 for a left-handed projection, -1 for a right-handed one\n"
	"  vec4 up;     // world up in view space\n"
	"  vec4 sun;    // view space, toward the light; w = 1 when the scene has one\n"
	"  vec4 suncol; // its color\n"
	"  vec4 sunuv;  // its place in the viewport (0..1), z = how much of it shows\n"
	"  vec4 fogc;   // fog color, a = density at the camera's height\n"
	"  vec4 fogp;   // falloff with height, most fog, sun glow, its forward scattering (g)\n"
	"  vec4 bloom;  // threshold, strength, knee\n"
	"  vec4 rays;   // strength, decay, length\n"
	"  vec4 shadow; // contact shadows: strength, ray length, thickness, how far out\n"
	"  mat4 lmat;   // view space to the sun's map\n"
	"  vec4 smap;   // strength, a texel in world units, depth bias, penumbra\n"
	"  vec4 smap2;  // depth units per map width, sun_face, sun_min, world units per depth unit\n"
	"  mat4 reproj; // view space to the frame before's clip space\n"
	"  vec4 hist;   // 1 when the frame before is there, the pattern's turn this frame, its weight\n"
	"  mat4 lmatn;  // the near cascade: view space to its map\n"
	"  vec4 smapn;  // its texel in world units, depth bias, penumbra, slope\n"
	"  vec4 smapn2; // its depth units, 1 when it is there, 1 for hard edges\n"
	"  vec4 aop;    // the occlusion's taps this frame\n"
	"  mat4 gimat;  // the bounce light: view space to its map\n"
	"  mat4 giinv;  // its map back to view space\n"
	"  vec4 gi;     // its strength (0: none), its reach in the map's uv and in world units, the level read\n"
	"  vec4 gip;    // 1 when its frame before is there, that one's weight, its samples, how far it reaches\n"
	"} u;\n"
	"#ifdef FX_RT\n" /* (ray tracing's passes: RT_GLSL's counts too) */
	"layout(push_constant) uniform FxPC { ivec2 dir; ivec2 pad; uvec4 rtp; } pc;\n"
	"#else\n"
	"layout(push_constant) uniform FxPC { ivec2 dir; } pc;\n"
	"#endif\n"
	"#ifdef GFX_VS\n"
	"layout(location = 0) out vec2 vuv;\n"
	"void main() {\n"
	"  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
	"  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"  vuv = p;\n"
	"}\n"
	"#else\n"
	"layout(location = 0) in vec2 vuv;\n"
	"layout(location = 0) out vec4 oc;\n"
	"layout(set = 0, binding = 1) uniform sampler2D t0;\n"
	"layout(set = 0, binding = 2) uniform sampler2D t1;\n"
	"layout(set = 0, binding = 3) uniform sampler2D t2;\n"
	"layout(set = 0, binding = 4) uniform sampler2D t3;\n"
	"layout(set = 0, binding = 5) uniform sampler2D t4;\n"
	"layout(set = 0, binding = 6) uniform sampler2D t5;\n"
	"layout(set = 0, binding = 7) uniform sampler2DShadow smc;  /* t1 with a compare sampler */\n"
	"layout(set = 0, binding = 8) uniform sampler2DShadow smnc; /* t2 with a compare sampler */\n"
	"layout(set = 0, binding = 9) uniform sampler2D t6;\n"
	"const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);\n"
	"float view_z(float d) {\n"
	"  d = (d - u.zp.z) / max(u.zp.w - u.zp.z, 1e-6);\n"
	"  float z = u.zp.y / (d * u.hand.x - u.zp.x);\n"
	"  return d >= 0.999999 || !(z * u.hand.x > 0.0) ? 0.0 : z;\n"
	"}\n"
	"// px a pixel's centre in the target; every draw went through the position fixup (D3D's pixel\n"
	"// centres onto Vulkan's: half a pixel right and down), so the point it shows is the one half a\n"
	"// pixel up and left of it (gfx_metal.m's view_pos)\n"
	"vec3 view_pos(vec2 px, float z) {\n"
	"  px -= 0.5;\n"
	"  vec2 ndc = vec2((px.x - u.vp.x) / u.vp.z * 2.0 - 1.0, 1.0 - (px.y - u.vp.y) / u.vp.w * 2.0);\n"
	"  float w = z * u.hand.x;\n"
	"  return vec3((ndc.x * w - u.proj.z * z) / u.proj.x, (ndc.y * w - u.proj.w * z) / u.proj.y, z);\n"
	"}\n"
	"float depth_at(sampler2D dt, vec2 px) { return texelFetch(dt, ivec2(px), 0).r; }\n"
	"vec3 pos_at(sampler2D dt, vec2 px) {\n"
	"  px = clamp(px, u.vp.xy, u.vp.xy + u.vp.zw - 1.0);\n"
	"  px = floor(px) + 0.5;\n"
	"  return view_pos(px, view_z(depth_at(dt, px)));\n"
	"}\n"
	"bool outside(vec2 q) { return any(lessThan(q, u.vp.xy)) || any(greaterThanEqual(q, u.vp.xy + u.vp.zw)); }\n"
	"\n"
	"#ifdef FX_LINZ\n"
	"void main() {\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  oc = vec4(view_z(depth_at(t0, px)), 0.0, 0.0, 0.0);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_ZMIP\n"
	"void main() {\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = textureSize(t0, 0) - 1;\n"
	"  oc = texelFetch(t0, min(p * 2 + ivec2(p.y & 1, p.x & 1), hi), 0);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_AO\n"
	"vec3 pos_ic(vec2 c) {\n" /* pos_at(t0, c + 0.5) for c whole: vp is whole pixels */
	"  c = clamp(c, u.vp.xy, u.vp.xy + u.vp.zw - 1.0);\n"
	"  return view_pos(c + 0.5, view_z(texelFetch(t0, ivec2(c), 0).r));\n"
	"}\n"
	"vec3 pos_lz(vec2 q, float r) {\n" /* q within the viewport (main's outside): t >= 0 */
	"  vec2 t = (q - u.vp.xy) * u.size.zw / u.vp.zw;\n"
	"  int lv = clamp(int(log2(max(r * u.size.z / u.vp.z, 1.0))) - 3, 0, 3);\n"
	"  ivec2 p = min(ivec2(t) >> lv, (ivec2(u.size.zw) >> lv) - 1);\n" /* t3: fx_lz, size.zw, 8 or more, 4 levels */
	"  return view_pos(q, texelFetch(t3, p, lv).r);\n"
	"}\n"
	"vec2 c_at(vec3 R, float rd) {\n" /* a contact step: where it shows, the depth there (view_z's), its test */
	"  vec2 ndc = vec2(R.x * u.proj.x + R.z * u.proj.z, R.y * u.proj.y + R.z * u.proj.w) / rd;\n"
	"  return u.vp.xy + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * u.vp.zw;\n"
	"}\n"
	"bool c_out(vec2 q) { return any(lessThan(q, u.vp.xy)) || any(greaterThanEqual(q + 0.5, u.vp.xy + u.vp.zw)); }\n"
	"float c_depth(vec2 q) {\n" /* read at q + 0.5, where the fixup drew it; clamped for a step read ahead */
	"  return (depth_at(t0, clamp(q + 0.5, u.vp.xy, u.vp.xy + u.vp.zw - 1.0)) - u.zp.z) / max(u.zp.w - u.zp.z, 1e-6);\n"
	"}\n"
	"bool c_hit(float dd, float rd) {\n"
	"  float sd = u.zp.y / (dd * u.hand.x - u.zp.x) * u.hand.x;\n"
	"  float in_front = rd - sd;\n"
	"  return !(dd >= 0.999999) && sd > 0.0 && in_front > 0.005 * rd + 0.02 && in_front < u.shadow.z + 0.01 * rd;\n"
	"}\n"
	"float sun_shadow(vec3 P, vec3 N, float dist, float k) {\n"
	"  float nl = dot(N, u.sun.xyz);\n"
	"  float fade = smoothstep(0.0, 0.15, nl) * (1.0 - smoothstep(0.6 * u.shadow.w, u.shadow.w, dist));\n"
	"  if (fade <= 0.0) return 1.0;\n"
	"  int NS = max(int(u.aop.y), 1);\n" /* contact_steps, jittered by k and gathered over frames */
	"  vec3 O = P + N * (0.01 * dist);\n"
	"  float rns = 1.0 / float(NS);\n"
	"  for (int i = 0; i < NS; i += 3) {\n" /* 3 steps a turn: their reads issued, then each step as before */
	"    float a0 = (float(i) + k) * rns, a1 = (float(i + 1) + k) * rns, a2 = (float(i + 2) + k) * rns;\n"
	"    vec3 R0 = O + u.sun.xyz * (u.shadow.y * a0 * a0), R1 = O + u.sun.xyz * (u.shadow.y * a1 * a1);\n"
	"    vec3 R2 = O + u.sun.xyz * (u.shadow.y * a2 * a2);\n"
	"    float rd0 = R0.z * u.hand.x, rd1 = R1.z * u.hand.x, rd2 = R2.z * u.hand.x;\n"
	"    vec2 q0 = c_at(R0, rd0), q1 = c_at(R1, rd1), q2 = c_at(R2, rd2);\n"
	"    float d0 = c_depth(q0), d1 = c_depth(q1), d2 = c_depth(q2);\n"
	"    if (rd0 <= 0.05 || c_out(q0)) break;\n"
	"    if (c_hit(d0, rd0)) return 1.0 - fade * (1.0 - a0 * a0);\n"
	"    if (i + 1 == NS || rd1 <= 0.05 || c_out(q1)) break;\n"
	"    if (c_hit(d1, rd1)) return 1.0 - fade * (1.0 - a1 * a1);\n"
	"    if (i + 2 == NS || rd2 <= 0.05 || c_out(q2)) break;\n"
	"    if (c_hit(d2, rd2)) return 1.0 - fade * (1.0 - a2 * a2);\n"
	"  }\n"
	"  return 1.0;\n"
	"}\n"
	"const vec2 DISK[16] = vec2[16](vec2(-0.94, -0.40), vec2(0.95, -0.77), vec2(-0.09, -0.93), vec2(0.34, 0.29),\n"
	"  vec2(-0.92, 0.46), vec2(-0.82, -0.88), vec2(-0.38, 0.28), vec2(0.97, 0.76), vec2(0.44, -0.98),\n"
	"  vec2(0.54, -0.47), vec2(-0.26, -0.42), vec2(-0.42, 0.87), vec2(0.31, 0.92), vec2(0.79, 0.19),\n"
	"  vec2(-0.03, 0.04), vec2(0.15, -0.33));\n"
	"float sun_look(sampler2D sm, sampler2DShadow cmp, mat4 lm, vec4 p, float du, float minw, vec3 P,\n"
	"               vec3 N, float dist, float k, bool hard, out float edge) {\n"
	"  vec3 Q = P + N * (1.5 * p.x + 0.002 * dist);\n"
	"  vec4 lc = lm * vec4(Q, 1.0);\n"
	"  vec2 uv = vec2(lc.x * 0.5 + 0.5, 0.5 - lc.y * 0.5);\n"
	"  vec2 e = abs(lc.xy);\n"
	"  edge = lc.z >= 1.0 ? 0.0 : 1.0 - smoothstep(0.8, 0.95, max(e.x, e.y));\n"
	"  if (edge <= 0.0) return 1.0;\n"
	"  float z = lc.z - p.y, sz = float(textureSize(sm, 0).x), tx = 1.0 / sz;\n"
	"  float a = k * 6.2831853, ca = cos(a), sa = sin(a);\n"
	"  vec2 us = uv * sz;\n" /* (uv + D * 32 tx) sz to the bit: sz a power of two (the maps, the stand-in) */
	"  mat2 rot = mat2(vec2(ca, sa), vec2(-sa, ca));\n"
	"  float bs = 0.0;\n"
	"  int n = 0;\n"
	"  for (int i = 0; i < 16; ++i) {\n"
	"    vec2 q = clamp(us + DISK[i] * 32.0, 0.0, sz - 1.0);\n"
	"    float d = texelFetch(sm, ivec2(q), 0).r;\n"
	"    if (d < z) bs += d;\n"
	"    n += int(d < z);\n"
	"  }\n"
	"  if (n == 0) return 1.0;\n"
	"  float bn = float(n);\n"
	"  float pen = clamp((z - bs / bn) * p.z, hard ? 0.5 * tx : max(1.5 * tx, 0.02 / (p.x * sz)), 32.0 * tx);\n"
	"  float near = minw > 0.0 ? smoothstep(0.5 * minw, 1.5 * minw, (z - bs / bn) * du) : 1.0;\n"
	"  if (near == 0.0) return 1.0;\n" /* mix(1.0, s / 16.0, 0.0): 1.0 whatever s is */
	"  float zc = z - pen * p.w, s = 0.0;\n"
	"  for (int i = 0; i < 16; ++i) s += texture(cmp, vec3(uv + rot * DISK[i] * pen, zc));\n"
	"  return mix(1.0, s / 16.0, near);\n"
	"}\n"
	"float sun_map(vec3 P, vec3 N, float dist, float k) {\n"
	"  float nl = dot(N, u.sun.xyz);\n"
	"  float face = mix(1.0 - 0.6 * u.smap2.y, 1.0, smoothstep(-0.3, 0.25, nl)), use = smoothstep(-0.05, 0.15, nl);\n"
	/*
	 * Facing away from the sun: still looked up, but shaded only by casters
	 * a unit or more away (gfx_hlsl.c).
	 */
	"  float mw = mix(max(u.smap2.z, 1.0), u.smap2.z, use);\n"
	"  float en = 0.0, ef = 0.0, s = 1.0;\n"
	"  if (u.smapn2.y > 0.0)\n"
	"    s = sun_look(t2, smnc, u.lmatn, u.smapn, u.smapn2.x, mw, P, N, dist, k, u.smapn2.z > 0.0, en);\n"
	"  if (en < 1.0) {\n"
	"    float sf = sun_look(t1, smc, u.lmat, vec4(u.smap.yzw, u.smap2.x), u.smap2.w, mw, P, N, dist, k, u.smapn2.z > 0.0, ef);\n"
	"    s = mix(sf, s, en);\n"
	"  }\n"
	"  return min(mix(1.0, s, max(en, ef)), face);\n" /* the face's shade with a map or without */
	"}\n"
	"void main() {\n"
	"  vec2 kc = floor(u.vp.xy + vuv * u.vp.zw), px = kc + 0.5;\n"
	"  vec3 P = pos_ic(kc);\n"
	"  float dist = P.z * u.hand.x;\n"
	"  if (dist <= 0.0) { oc = vec4(1.0, 0.0, 1.0, 1.0); return; }\n"
	"  vec3 r = pos_ic(kc + vec2(1, 0)) - P, l = P - pos_ic(kc - vec2(1, 0));\n"
	"  vec3 d = pos_ic(kc + vec2(0, 1)) - P, t = P - pos_ic(kc - vec2(0, 1));\n"
	/*
	 * At the viewport's edge one neighbor is the pixel itself (pos_at
	 * clamps to it). That gives zero, and its cross product a NaN.
	 */
	"  vec3 dx = (abs(r.z) < abs(l.z) && dot(r, r) > 0.0) || dot(l, l) == 0.0 ? r : l;\n"
	"  vec3 dy = (abs(d.z) < abs(t.z) && dot(d, d) > 0.0) || dot(t, t) == 0.0 ? d : t;\n"
	"  vec3 nc = cross(dx, dy);\n"
	"  vec3 N = dot(nc, nc) > 1e-24 ? normalize(nc) : -normalize(P);\n"
	"  if (dot(N, P) > 0.0) N = -N;\n"
	"  const int BAYER[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);\n"
	"  ivec2 cell = ivec2(gl_FragCoord.xy) & 3;\n"
	"  float k = fract((float(BAYER[cell.y * 4 + cell.x]) + 0.5) / 16.0 + u.hist.y);\n"
	"  float sh = u.shadow.x > 0.0 && u.sun.w > 0.0 ? sun_shadow(P, N, dist, k) : 1.0;\n"
	"  float mp = u.smap.x > 0.0 && u.sun.w > 0.0 ? sun_map(P, N, dist, k) : 1.0;\n"
	"  float rad = u.ao.x, rpx = min(rad * u.proj.y * 0.5 * u.vp.w / dist, u.ao.w);\n"
	"  if (u.ao.y <= 0.0 || rpx < 2.0) { oc = vec4(1.0, dist, mp, sh); return; }\n"
	"  int NS = max(int(u.aop.x), 1);\n"
	"  float sum = 0.0, rns = 1.0 / float(NS), rr = 1.0 / (rad * rad);\n"
	"  for (int i = 0; i < NS; ++i) {\n"
	"    float a = (float(i) + k) * rns;\n"
	"    float ang = float(i) * 2.3999632 + k * 6.2831853;\n"
	"    vec2 q = px + vec2(cos(ang), sin(ang)) * (a * rpx);\n"
	"    if (outside(q)) continue;\n"
	"    vec3 Q = pos_lz(q, a * rpx);\n"
	"    if (Q.z == 0.0 || dist - Q.z * u.hand.x > 0.5 * rad) continue;\n"
	"    vec3 v = Q - P;\n"
	"    float vv = dot(v, v), vn = dot(v, N);\n"
	"    float q2 = vv * rr, fall = clamp(1.0 - q2 * q2, 0.0, 1.0);\n"
	"    sum += fall * max(vn * inversesqrt(vv + 1e-6) - u.ao.z, 0.0);\n"
	"  }\n"
	"  float facing = smoothstep(0.1, 0.4, dot(N, -P) / dist);\n"
	"  oc = vec4(clamp(1.0 - 3.0 * facing * sum / float(NS), 0.0, 1.0), dist, mp, sh);\n"
	"}\n"
	"#endif\n"
	"\n"
	/*
	 * Bounce light (gfx_hlsl.c's fx_gi says what each step does). t0 is
	 * depth, t1 the map's depth, t2 its color. Output rgb is the light, a
	 * the distance.
	 */
	"#ifdef FX_GI\n"
	"vec3 normal_at(vec2 px, vec3 P) {\n"
	"  vec3 r = pos_at(t0, px + vec2(1, 0)) - P, l = P - pos_at(t0, px - vec2(1, 0));\n"
	"  vec3 d = pos_at(t0, px + vec2(0, 1)) - P, t = P - pos_at(t0, px - vec2(0, 1));\n"
	"  vec3 dx = (abs(r.z) < abs(l.z) && dot(r, r) > 0.0) || dot(l, l) == 0.0 ? r : l;\n"
	"  vec3 dy = (abs(d.z) < abs(t.z) && dot(d, d) > 0.0) || dot(t, t) == 0.0 ? d : t;\n"
	"  vec3 nc = cross(dx, dy);\n"
	"  vec3 N = dot(nc, nc) > 1e-24 ? normalize(nc) : -normalize(P);\n"
	"  return dot(N, P) > 0.0 ? -N : N;\n"
	"}\n"
	"void main() {\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  vec3 P = pos_at(t0, px);\n"
	"  float dist = P.z * u.hand.x;\n"
	"  oc = vec4(0.0);\n"
	"  if (dist <= 0.0) return;\n"
	"  oc.a = dist;\n"
	"  vec4 q = u.gimat * vec4(P, 1.0);\n"
	"  vec2 e = abs(q.xy);\n"
	"  float edge = (1.0 - smoothstep(0.8, 0.95, max(e.x, e.y))) * (1.0 - smoothstep(0.7 * u.gip.w, u.gip.w, dist));\n"
	"  if (edge <= 0.0 || q.z >= 1.0) return;\n"
	"  vec3 N = normal_at(px, P);\n"
	"  vec2 uv = vec2(q.x * 0.5 + 0.5, 0.5 - q.y * 0.5), sz = vec2(textureSize(t1, 0));\n"
	"  const int BAYER[16] = int[16](0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);\n"
	"  ivec2 cell = ivec2(gl_FragCoord.xy) & 3;\n"
	"  float k = fract((float(BAYER[cell.y * 4 + cell.x]) + 0.5) / 16.0 + u.hist.y);\n"
	"  int NS = max(int(u.gip.z), 1);\n"
	"  float r2 = u.gi.z * u.gi.z;\n"
	"  vec3 sum = vec3(0.0);\n"
	"  for (int i = 0; i < NS; ++i) {\n"
	"    float t = (float(i) + k) / float(NS), a = float(i) * 2.3999632 + k * 6.2831853;\n"
	"    vec2 us = uv + vec2(cos(a), sin(a)) * (sqrt(t) * u.gi.y);\n"
	"    if (any(lessThanEqual(us, vec2(0.0))) || any(greaterThanEqual(us, vec2(1.0)))) continue;\n"
	"    float zs = texelFetch(t1, ivec2(us * sz), 0).r;\n"
	"    if (zs >= 1.0) continue;\n"
	"    vec4 x = u.giinv * vec4(us.x * 2.0 - 1.0, 1.0 - us.y * 2.0, zs, 1.0);\n"
	"    vec3 v = x.xyz / x.w - P;\n"
	"    float dd = dot(v, v) + 1e-4;\n"
	"    vec3 vn = v * inversesqrt(dd);\n"
	"    float w = clamp(dot(N, vn), 0.0, 1.0) * clamp(0.25 - 0.75 * dot(u.sun.xyz, vn), 0.0, 1.0) * r2 / (dd + 0.25 * r2) *\n"
	"      clamp(2.0 - dd / r2, 0.0, 1.0);\n"
	"    sum += textureLod(t2, us, u.gi.w).rgb * w;\n"
	"  }\n"
	"  oc.rgb = sum * (u.gi.x * edge / float(NS));\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_GITEMP\n"
	"void main() {\n"
	"  vec4 c = texelFetch(t0, ivec2(gl_FragCoord.xy), 0);\n"
	"  oc = c;\n"
	"  if (c.a <= 0.0 || u.gip.x == 0.0) return;\n"
	"  vec2 px = u.vp.xy + vuv * u.vp.zw;\n"
	"  vec3 P = view_pos(px, c.a * u.hand.x);\n"
	"  vec4 pcl = u.reproj * vec4(P, 1.0);\n"
	"  if (pcl.w <= 1e-4) return;\n"
	"  vec2 puv = vec2(pcl.x / pcl.w * 0.5 + 0.5, 0.5 - pcl.y / pcl.w * 0.5);\n"
	"  if (any(lessThan(puv, vec2(0.0))) || any(greaterThan(puv, vec2(1.0)))) return;\n"
	"  vec4 h = texture(t1, puv);\n"
	"  if (!(h.a > 0.0) || abs(h.a - pcl.w) > 0.04 * pcl.w) return;\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = textureSize(t0, 0) - 1;\n"
	"  vec3 lo = c.rgb, up = c.rgb;\n"
	"  for (int dy = -1; dy <= 1; ++dy)\n"
	"    for (int dx = -1; dx <= 1; ++dx) {\n"
	"      vec4 t = texelFetch(t0, clamp(p + ivec2(dx, dy), ivec2(0), hi), 0);\n"
	"      if (t.a > 0.0 && abs(t.a - c.a) < 0.05 * c.a) lo = min(lo, t.rgb), up = max(up, t.rgb);\n"
	"    }\n"
	"  vec3 give = 0.1 * (up - lo) + 0.01;\n"
	"  oc = vec4(mix(c.rgb, clamp(h.rgb, lo - give, up + give), u.gip.y), c.a);\n"
	"}\n"
	"#endif\n"
	"\n"
	/*
	 * One level of the bounce light's map from the level above: the average
	 * of the 2x2 over it.
	 */
	"#ifdef FX_MIP\n"
	"void main() { oc = texture(t0, vuv); }\n"
	"#endif\n"
	"\n"
	"#ifdef FX_BLUR\n"
	"void main() {\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = ivec2(u.size.zw) - 1;\n"
	"  vec4 c = texelFetch(t0, p, 0);\n"
	"  if (c.y <= 0.0) { oc = c; return; }\n"
	"  vec3 s = c.xzw;\n"
	"  float w = 1.0, sw = 1.0;\n"
	"  vec2 ss = c.zw;\n"
	"  for (int i = -2; i <= 2; ++i) {\n"
	"    if (i == 0) continue;\n"
	"    vec4 t = texelFetch(t0, clamp(p + pc.dir * i, ivec2(0), hi), 0);\n"
	"    float k = (abs(i) == 2 ? 0.5 : 1.0) * clamp(1.0 - abs(t.y - c.y) / (0.03 * c.y), 0.0, 1.0);\n"
	"    s.x += t.x * k, w += k;\n"
	"    if (abs(i) == 1 && u.smapn2.z == 0.0) ss += t.zw * (0.5 * k), sw += 0.5 * k;\n"
	"  }\n"
	"  oc = vec4(s.x / w, c.y, ss / sw);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_TEMPORAL\n"
	"void main() {\n"
	"  vec4 c = texelFetch(t0, ivec2(gl_FragCoord.xy), 0);\n"
	"  oc = c;\n"
	"  if (c.y <= 0.0 || u.hist.x == 0.0) return;\n"
	"  vec2 px = u.vp.xy + vuv * u.vp.zw;\n"
	"  vec3 P = view_pos(px, c.y * u.hand.x);\n"
	"  vec4 pcl = u.reproj * vec4(P, 1.0);\n"
	"  if (pcl.w <= 1e-4) return;\n"
	"  vec2 puv = vec2(pcl.x / pcl.w * 0.5 + 0.5, 0.5 - pcl.y / pcl.w * 0.5);\n"
	"  if (any(lessThan(puv, vec2(0.0))) || any(greaterThan(puv, vec2(1.0)))) return;\n"
	"  vec4 h = texture(t1, puv);\n"
	"  if (!(h.y > 0.0) || abs(h.y - pcl.w) > 0.04 * pcl.w) return;\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = ivec2(u.size.zw) - 1;\n"
	"  vec3 lo = c.xzw, up = c.xzw;\n"
	"  for (int dy = -1; dy <= 1; ++dy)\n"
	"    for (int dx = -1; dx <= 1; ++dx) {\n"
	"      vec4 t = texelFetch(t0, clamp(p + ivec2(dx, dy), ivec2(0), hi), 0);\n"
	"      if (t.y > 0.0 && abs(t.y - c.y) < 0.05 * c.y) lo = min(lo, t.xzw), up = max(up, t.xzw);\n"
	"    }\n"
	"  const vec3 give = vec3(0.06, 0.02, 0.02);\n"
	"  vec3 m = mix(c.xzw, clamp(h.xzw, lo - give, up + give), u.hist.z);\n"
	"  oc = vec4(m.x, c.y, m.y, m.z);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_BRIGHT\n"
	"void main() {\n"
	"  vec2 uv = (u.vp.xy + vuv * u.vp.zw) / u.size.xy, t = 1.0 / u.size.xy;\n"
	"  vec3 c = 0.25 * (texture(t0, uv + t * vec2(-1, -1)).rgb + texture(t0, uv + t * vec2(1, -1)).rgb +\n"
	"                   texture(t0, uv + t * vec2(-1, 1)).rgb + texture(t0, uv + t * vec2(1, 1)).rgb);\n"
	/*
	 * Shade it as the composite will. The scene is read as it was before
	 * occlusion and sun shadows, so a character drawn dark in a cliff's
	 * shadow would otherwise glow as bright as in the open.
	 */
	"  if (u.ao.y > 0.0 || u.shadow.x > 0.0 || u.smap.x > 0.0) {\n"
	"    vec4 os = textureLod(t1, vuv, 0.0);\n"
	"    c *= mix(1.0, os.x, u.ao.y) * mix(1.0, os.z, u.smap.x) * mix(1.0, os.w, u.shadow.x);\n"
	"  }\n"
	"  float l = max(c.r, max(c.g, c.b)), k = u.bloom.z;\n"
	"  float soft = clamp(l - u.bloom.x + k, 0.0, 2.0 * k);\n"
	"  soft = soft * soft / (4.0 * k + 1e-5);\n"
	"  oc = vec4(c * (max(soft, l - u.bloom.x) / max(l, 1e-5)), 1.0);\n"
	"}\n"
	"#endif\n"
	"\n"
	/*
	 * FSR 1, the upscaler on back ends other than Metal. The host draws the
	 * world smaller (upscale_background). EASU scales it up to the size the
	 * game shows it at, and RCAS sharpens it. Ported from AMD FidelityFX
	 * Super Resolution 1.0, third_party/fsr1/ffx_fsr1.h (the 32-bit float
	 * paths). Copyright (c) 2021 Advanced Micro Devices, Inc. All rights
	 * reserved. MIT license (third_party/fsr1/license.txt).
	 *
	 * u.vp: the input's size, then the output's. u.size: the input
	 * texture's size, then RCAS's strength (its con).
	 */
	"#if defined(FX_EASU) || defined(FX_RCAS)\n"
	"float fsr_rcp_lo(float a) { return uintBitsToFloat(0x7ef07ebbu - floatBitsToUint(a)); }\n"
	"float fsr_rcp_med(float a) { float b = uintBitsToFloat(0x7ef19fffu - floatBitsToUint(a)); return b * (-b * a + 2.0); }\n"
	"float fsr_rsq_lo(float a) { return uintBitsToFloat(0x5f347d74u - (floatBitsToUint(a) >> 1u)); }\n"
	"#endif\n"
	"#ifdef FX_EASU\n"
	"void easu_tap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {\n"
	"  vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;\n"
	"  float d2 = min(v.x * v.x + v.y * v.y, clp);\n"
	"  float wB = 2.0 / 5.0 * d2 - 1.0, wA = lob * d2 - 1.0;\n"
	"  wB *= wB, wA *= wA;\n"
	"  wB = 25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0);\n"
	"  float w = wB * wA;\n"
	"  aC += c * w, aW += w;\n"
	"}\n"
	"void easu_set(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
	"  float dc = lD - lC, cb = lC - lB;\n"
	"  float lenX = fsr_rcp_lo(max(abs(dc), abs(cb)));\n"
	"  float dirX = lD - lB;\n"
	"  dir.x += dirX * w;\n"
	"  lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);\n"
	"  len += lenX * lenX * w;\n"
	"  float ec = lE - lC, ca = lC - lA;\n"
	"  float lenY = fsr_rcp_lo(max(abs(ec), abs(ca)));\n"
	"  float dirY = lE - lA;\n"
	"  dir.y += dirY * w;\n"
	"  lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);\n"
	"  len += lenY * lenY * w;\n"
	"}\n"
	"void main() {\n"
	"  vec2 ip = floor(gl_FragCoord.xy);\n"
	"  vec2 k = u.vp.xy / u.vp.zw, rcp = 1.0 / u.size.xy;\n"
	"  vec2 pp = ip * k + (0.5 * k - 0.5);\n"
	"  vec2 fp = floor(pp);\n"
	"  pp -= fp;\n"
	"  vec2 p0 = fp * rcp + vec2(rcp.x, -rcp.y);\n"
	"  vec2 p1 = p0 + vec2(-1.0, 2.0) * rcp, p2 = p0 + vec2(1.0, 2.0) * rcp, p3 = p0 + vec2(0.0, 4.0) * rcp;\n"
	"  vec4 bczzR = textureGather(t0, p0, 0), bczzG = textureGather(t0, p0, 1), bczzB = textureGather(t0, p0, 2);\n"
	"  vec4 ijfeR = textureGather(t0, p1, 0), ijfeG = textureGather(t0, p1, 1), ijfeB = textureGather(t0, p1, 2);\n"
	"  vec4 klhgR = textureGather(t0, p2, 0), klhgG = textureGather(t0, p2, 1), klhgB = textureGather(t0, p2, 2);\n"
	"  vec4 zzonR = textureGather(t0, p3, 0), zzonG = textureGather(t0, p3, 1), zzonB = textureGather(t0, p3, 2);\n"
	"  vec4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG), ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);\n"
	"  vec4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG), zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);\n"
	"  float bL = bczzL.x, cL = bczzL.y, iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;\n"
	"  float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w, oL = zzonL.z, nL = zzonL.w;\n"
	"  vec2 dir = vec2(0.0);\n"
	"  float len = 0.0;\n"
	"  easu_set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
	"  easu_set(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
	"  easu_set(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
	"  easu_set(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
	"  vec2 dir2 = dir * dir;\n"
	"  float dirR = dir2.x + dir2.y;\n"
	"  bool zro = dirR < 1.0 / 32768.0;\n"
	"  dirR = zro ? 1.0 : fsr_rsq_lo(dirR);\n"
	"  dir.x = zro ? 1.0 : dir.x;\n"
	"  dir *= dirR;\n"
	"  len = len * 0.5;\n"
	"  len *= len;\n"
	"  float stretch = (dir.x * dir.x + dir.y * dir.y) * fsr_rcp_lo(max(abs(dir.x), abs(dir.y)));\n"
	"  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
	"  float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;\n"
	"  float clp = fsr_rcp_lo(lob);\n"
	"  vec3 f = vec3(ijfeR.z, ijfeG.z, ijfeB.z), g = vec3(klhgR.w, klhgG.w, klhgB.w);\n"
	"  vec3 j = vec3(ijfeR.y, ijfeG.y, ijfeB.y), kk = vec3(klhgR.x, klhgG.x, klhgB.x);\n"
	"  vec3 min4 = min(min(f, g), min(j, kk)), max4 = max(max(f, g), max(j, kk));\n"
	"  vec3 aC = vec3(0.0);\n"
	"  float aW = 0.0;\n"
	"  easu_tap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.x, bczzG.x, bczzB.x));\n"
	"  easu_tap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.y, bczzG.y, bczzB.y));\n"
	"  easu_tap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, vec3(ijfeR.x, ijfeG.x, ijfeB.x));\n"
	"  easu_tap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);\n"
	"  easu_tap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);\n"
	"  easu_tap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, vec3(ijfeR.w, ijfeG.w, ijfeB.w));\n"
	"  easu_tap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kk);\n"
	"  easu_tap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, vec3(klhgR.y, klhgG.y, klhgB.y));\n"
	"  easu_tap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, vec3(klhgR.z, klhgG.z, klhgB.z));\n"
	"  easu_tap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);\n"
	"  easu_tap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.z, zzonG.z, zzonB.z));\n"
	"  easu_tap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.w, zzonG.w, zzonB.w));\n"
	"  oc = vec4(min(max4, max(min4, aC / aW)), textureLod(t0, (fp + pp + 0.5) * rcp, 0.0).a);\n"
	"}\n"
	"#endif\n"
	"#ifdef FX_RCAS\n"
	"void main() {\n"
	"  ivec2 sp = ivec2(gl_FragCoord.xy), hi = ivec2(u.vp.zw) - 1;\n"
	"  vec3 b = texelFetch(t0, clamp(sp + ivec2(0, -1), ivec2(0), hi), 0).rgb;\n"
	"  vec3 d = texelFetch(t0, clamp(sp + ivec2(-1, 0), ivec2(0), hi), 0).rgb;\n"
	"  vec4 ea = texelFetch(t0, sp, 0);\n"
	"  vec3 e = ea.rgb;\n"
	"  vec3 f = texelFetch(t0, clamp(sp + ivec2(1, 0), ivec2(0), hi), 0).rgb;\n"
	"  vec3 h = texelFetch(t0, clamp(sp + ivec2(0, 1), ivec2(0), hi), 0).rgb;\n"
	"  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
	"  vec3 hitMin = min(mn4, e) / (4.0 * mx4);\n"
	"  vec3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0);\n"
	"  vec3 lobeC = max(-hitMin, hitMax);\n"
	"  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeC.r, max(lobeC.g, lobeC.b)), 0.0)) * u.size.z;\n"
	"  float rcpL = fsr_rcp_med(4.0 * lobe + 1.0);\n"
	"  oc = vec4((lobe * (b + d + h + f) + e) * rcpL, ea.a);\n"
	"}\n"
	"#endif\n"
	"#ifdef FX_FXAA\n"
	"const float FXAA_Q[10] = float[10](1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0);\n"
	"float fxaa_luma(vec2 p, vec2 lo, vec2 hi) { return dot(texture(t0, clamp(p, lo, hi)).rgb, LUMA); }\n"
	"void main() {\n"
	"  vec2 rcp = 1.0 / u.size.xy, uv = gl_FragCoord.xy * rcp;\n"
	"  vec2 lo = u.vp.z > 0.0 ? (u.vp.xy + 0.5) * rcp : 0.5 * rcp;\n"
	"  vec2 hi = u.vp.z > 0.0 ? (u.vp.xy + u.vp.zw - 0.5) * rcp : 1.0 - 0.5 * rcp;\n"
	"  vec3 c = texture(t0, clamp(uv, lo, hi)).rgb;\n"
	"  float lm = dot(c, LUMA);\n"
	"  float ln = fxaa_luma(uv + vec2(0, -rcp.y), lo, hi), ls = fxaa_luma(uv + vec2(0, rcp.y), lo, hi);\n"
	"  float lw = fxaa_luma(uv + vec2(-rcp.x, 0), lo, hi), le = fxaa_luma(uv + vec2(rcp.x, 0), lo, hi);\n"
	"  float mx = max(lm, max(max(ln, ls), max(lw, le))), mn = min(lm, min(min(ln, ls), min(lw, le))), range = mx - mn;\n"
	"  vec3 res = c;\n"
	"  if (range >= max(0.0312, mx * 0.125)) {\n"
	"    float lnw = fxaa_luma(uv + vec2(-rcp.x, -rcp.y), lo, hi), lne = fxaa_luma(uv + vec2(rcp.x, -rcp.y), lo, hi);\n"
	"    float lsw = fxaa_luma(uv + vec2(-rcp.x, rcp.y), lo, hi), lse = fxaa_luma(uv + vec2(rcp.x, rcp.y), lo, hi);\n"
	"    float eh = abs(lnw + lne - 2.0 * ln) + 2.0 * abs(lw + le - 2.0 * lm) + abs(lsw + lse - 2.0 * ls);\n"
	"    float ev = abs(lnw + lsw - 2.0 * lw) + 2.0 * abs(ln + ls - 2.0 * lm) + abs(lne + lse - 2.0 * le);\n"
	"    bool horz = eh >= ev;\n"
	"    float l1 = horz ? ln : lw, l2 = horz ? ls : le, g1 = abs(l1 - lm), g2 = abs(l2 - lm);\n"
	"    float stp = horz ? rcp.y : rcp.x, lavg, grad;\n"
	"    if (g1 >= g2) { stp = -stp; lavg = 0.5 * (l1 + lm); grad = g1; } else { lavg = 0.5 * (l2 + lm); grad = g2; }\n"
	"    vec2 e = uv, along = horz ? vec2(rcp.x, 0) : vec2(0, rcp.y);\n"
	"    if (horz) e.y += stp * 0.5; else e.x += stp * 0.5;\n"
	"    vec2 p1 = e - along, p2 = e + along;\n"
	"    float d1 = fxaa_luma(p1, lo, hi) - lavg, d2 = fxaa_luma(p2, lo, hi) - lavg;\n"
	"    bool r1 = abs(d1) >= grad * 0.25, r2 = abs(d2) >= grad * 0.25;\n"
	"    for (int i = 0; i < 10 && !(r1 && r2); ++i) {\n"
	"      if (!r1) { p1 -= along * FXAA_Q[i]; d1 = fxaa_luma(p1, lo, hi) - lavg; r1 = abs(d1) >= grad * 0.25; }\n"
	"      if (!r2) { p2 += along * FXAA_Q[i]; d2 = fxaa_luma(p2, lo, hi) - lavg; r2 = abs(d2) >= grad * 0.25; }\n"
	"    }\n"
	"    float dist1 = horz ? uv.x - p1.x : uv.y - p1.y, dist2 = horz ? p2.x - uv.x : p2.y - uv.y;\n"
	"    bool near1 = dist1 < dist2;\n"
	"    float dmin = min(dist1, dist2), len = dist1 + dist2;\n"
	"    bool mid_lower = lm < lavg, good = ((near1 ? d1 : d2) < 0.0) != mid_lower;\n"
	"    float off = good ? -dmin / len + 0.5 : 0.0;\n"
	"    float avg = (2.0 * (ln + ls + lw + le) + lnw + lne + lsw + lse) / 12.0;\n"
	"    float sub = clamp(abs(avg - lm) / range, 0.0, 1.0);\n"
	"    sub = (-2.0 * sub + 3.0) * sub * sub;\n"
	"    off = max(off, sub * sub * 0.75);\n"
	"    vec2 f = uv;\n"
	"    if (horz) f.y += off * stp; else f.x += off * stp;\n"
	"    res = texture(t0, clamp(f, lo, hi)).rgb;\n"
	"  }\n"
	"  if (u.grade.x > 0.0) {\n"
	"    vec3 gx = clamp(mix(vec3(dot(res, LUMA)), res, u.grade.y), 0.0, 1.0);\n"
	"    gx = mix(gx, gx * gx * (3.0 - 2.0 * gx), u.grade.z);\n"
	"    res = mix(res, gx, u.grade.x);\n"
	"  }\n"
	"  oc = vec4(res, 1.0);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_DOWN\n"
	"void main() {\n"
	"  vec2 tx = 1.0 / vec2(textureSize(t0, 0));\n"
	"  oc = 0.25 * (texture(t0, vuv + tx * vec2(-1, -1)) + texture(t0, vuv + tx * vec2(1, -1)) +\n"
	"               texture(t0, vuv + tx * vec2(-1, 1)) + texture(t0, vuv + tx * vec2(1, 1)));\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_GAUSS\n"
	"void main() {\n"
	"  vec2 tx = vec2(pc.dir) / vec2(textureSize(t0, 0));\n"
	"  vec4 c = texture(t0, vuv) * 0.2270270;\n"
	"  c += (texture(t0, vuv + tx * 1.3846154) + texture(t0, vuv - tx * 1.3846154)) * 0.3162162;\n"
	"  c += (texture(t0, vuv + tx * 3.2307692) + texture(t0, vuv - tx * 3.2307692)) * 0.0702703;\n"
	"  oc = c;\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_RAYMASK\n"
	"void main() {\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  if (view_z(depth_at(t1, px)) != 0.0) { oc = vec4(0.0); return; }\n"
	"  vec3 c = texture(t0, px / u.size.xy).rgb;\n"
	"  vec2 d = (vuv - u.sunuv.xy) * vec2(u.proj.y / u.proj.x, 1.0);\n"
	"  float glow = clamp(1.0 - length(d) / 0.6, 0.0, 1.0);\n"
	"  oc = vec4(c * smoothstep(0.35, 0.9, dot(c, LUMA)) * glow * glow, 1.0);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_RAYS\n"
	"void main() {\n"
	"  const int NS = 64;\n"
	"  vec2 uv = vuv, stp = (vuv - u.sunuv.xy) * (u.rays.z / float(NS));\n"
	"  vec3 acc = vec3(0.0);\n"
	"  float w = 1.0;\n"
	"  for (int i = 0; i < NS; ++i) { acc += texture(t0, uv).rgb * w; w *= u.rays.y; uv -= stp; }\n"
	"  oc = vec4(acc * (4.0 / float(NS)), 1.0);\n"
	"}\n"
	"#endif\n"
	"\n"
	"#ifdef FX_COMP\n"
	"vec3 ao_at(vec2 uv, float dist) {\n"
	"  if (dist <= 0.0) return vec3(1.0);\n"
	"  vec2 g = uv * u.size.zw - 0.5, f = fract(g);\n"
	"  ivec2 i0 = ivec2(floor(g)), hi = ivec2(u.size.zw) - 1;\n"
	"  vec3 s = vec3(0.0);\n"
	"  float w = 0.0;\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    ivec2 o = ivec2(k & 1, k >> 1);\n"
	"    vec4 t = texelFetch(t1, clamp(i0 + o, ivec2(0), hi), 0);\n"
	"    float bw = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);\n"
	"    float dw = t.y > 0.0 ? 1.0 / (1e-3 + abs(t.y - dist) / dist) : 1e-3;\n"
	"    s += t.xzw * bw * dw, w += bw * dw;\n"
	"  }\n"
	"  return w > 0.0 ? s / w : vec3(1.0);\n"
	"}\n"
	"vec3 screen(vec3 a, vec3 b) { return 1.0 - (1.0 - clamp(a, 0.0, 1.0)) * (1.0 - clamp(b, 0.0, 1.0)); }\n"
	/*
	 * Bounce light at uv from its half-size map: the four texels around it,
	 * each weighted by how close its distance is.
	 */
	"vec3 gi_at(vec2 uv, float dist) {\n"
	"  if (dist <= 0.0) return vec3(0.0);\n"
	"  ivec2 sz = textureSize(t6, 0), hi = sz - 1;\n"
	"  vec2 g = uv * vec2(sz) - 0.5, f = fract(g);\n"
	"  ivec2 i0 = ivec2(floor(g));\n"
	"  vec3 s = vec3(0.0);\n"
	"  float w = 0.0;\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    ivec2 o = ivec2(k & 1, k >> 1);\n"
	"    vec4 t = texelFetch(t6, clamp(i0 + o, ivec2(0), hi), 0);\n"
	"    float bw = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);\n"
	"    float dw = t.a > 0.0 ? 1.0 / (1e-3 + abs(t.a - dist) / dist) : 1e-3;\n"
	"    s += t.rgb * bw * dw, w += bw * dw;\n"
	"  }\n"
	"  return w > 0.0 ? s / w : vec3(0.0);\n"
	"}\n"
	"void main() {\n"
	"  vec2 px = gl_FragCoord.xy;\n"
	"  vec4 c = texelFetch(t0, ivec2(px), 0);\n"
	"  int dbg = int(u.grade.w);\n"
	"  float vz = view_z(depth_at(t2, px));\n" /* once: the grade wants it always */
	"  vec3 os = u.ao.y > 0.0 || u.shadow.x > 0.0 || u.smap.x > 0.0 ? ao_at(vuv, vz * u.hand.x) : vec3(1.0);\n"
	/*
	 * What glows (a lamp's glass, a lit doorway: near white in a color) is
	 * light, not a surface. Occlusion leaves it alone, or it grays lamps
	 * that stand next to walls.
	 */
	"  float o = mix(os.x, 1.0, smoothstep(0.6, 0.95, max(c.r, max(c.g, c.b)))), sun = mix(1.0, os.y, u.smap.x) * mix(1.0, os.z, u.shadow.x);\n"
	"  if (dbg == 1) { oc = vec4(o, o, o, c.a); return; }\n"
	"  if (dbg == 5) { oc = vec4(vec3(sun), c.a); return; }\n"
	/*
	 * Bounce light (t6) on the surface's own color, mostly where the sun
	 * does not reach (gfx_hlsl.c)
	 */
	"  vec3 gl = u.gi.x > 0.0 ? gi_at(vuv, vz * u.hand.x) : vec3(0.0);\n"
	"  if (dbg == 6) { oc = vec4(gl * 3.0, c.a); return; }\n"
	"  if (dbg == 7 && px.x < u.vp.x + u.vp.z * 0.5) gl = vec3(0.0);\n"
	"  vec3 base = c.rgb;\n"
	"  c.rgb *= mix(1.0, o, u.ao.y) * sun;\n"
	"  c.rgb += base * gl * mix(1.0, o, u.ao.y) * (1.0 - 0.75 * mix(1.0, os.y, u.smap.x));\n"
	"  float f = 0.0;\n"
	"  if (u.fogc.a > 0.0) {\n"
	"    float z = vz;\n"
	"    if (z != 0.0) {\n"
	"      vec3 P = view_pos(px, z);\n"
	"      float d = length(P), bd = u.fogp.x * dot(P, u.up.xyz);\n"
	"      float k = abs(bd) > 1e-4 ? (1.0 - exp(-bd)) / bd : 1.0;\n"
	"      f = min(1.0 - exp(-u.fogc.a * d * k), u.fogp.y);\n"
	"      float g = u.fogp.w, cs = dot(P / max(d, 1e-5), u.sun.xyz);\n"
	"      float sunk = u.sun.w * u.fogp.z * pow((1.0 - g) * (1.0 - g) / max(1.0 + g * g - 2.0 * g * cs, 1e-5), 1.5);\n"
	"      c.rgb = mix(c.rgb, u.fogc.rgb + u.suncol.rgb * sunk, f);\n"
	"    }\n"
	"  }\n"
	"  if (dbg == 2) { oc = vec4(f, f, f, c.a); return; }\n"
	"  vec3 add = vec3(0.0);\n"
	"  if (u.bloom.y > 0.0) {\n"
	"    vec3 bl = texture(t3, vuv).rgb * 0.6 + texture(t4, vuv).rgb * 0.8;\n"
	"    if (dbg == 3) { oc = vec4(bl, c.a); return; }\n"
	"    add += bl * u.bloom.y;\n"
	"  }\n"
	"  if (u.rays.x > 0.0 && u.sunuv.z > 0.0) {\n"
	"    vec3 r = texture(t5, vuv).rgb * u.suncol.rgb * u.sunuv.z;\n"
	"    if (dbg == 4) { oc = vec4(r, c.a); return; }\n"
	"    add += r * u.rays.x;\n"
	"  }\n"
	"  c.rgb = screen(c.rgb, add);\n"
	"  vec3 x = mix(vec3(dot(c.rgb, LUMA)), c.rgb, u.grade.y);\n"
	"  x = clamp(x, 0.0, 1.0);\n"
	/*
	 * The contrast curve skips pixels with no depth (nothing drawn). The
	 * game's sky dome has depth, no farther than the walls, so the curve
	 * still darkens it.
	 */
	"  x = mix(x, x * x * (3.0 - 2.0 * x), u.grade.z * (vz != 0.0 ? 1.0 : 0.0));\n"
	"  c.rgb = mix(c.rgb, x, u.grade.x);\n"
	"  oc = c;\n"
	"}\n"
	"#endif\n"
	"#endif\n";

#define GI_MAP 1024 /* the bounce light's map's texels across */
#define GI_FORMAT VK_FORMAT_R8G8B8A8_UNORM

static struct {
	int tried;
	VkShaderModule vs;
	VkPipeline ao_pipe, blur_pipe, bright_pipe, down_pipe, gauss_pipe,
		raymask_pipe, rays_pipe, comp_pipe, temporal_pipe, aa_pipe,
		linz_pipe, zmip_pipe, gi_pipe, gitemp_pipe, mip_pipe;
	GfxTex *lz; /* AO depth: view z, its size plus three levels */
	GfxTex *aa_src; /* the scene before anti-aliasing (scene_aa) */
	GfxTex *src, *ao0, *ao1, *b1a, *b1b, *b2a, *b2b, *ra,
		*rb; /* src: the composite's spare (or the scene copied) */
	GfxTex *hist[2]; /* AO and shadows after the temporal pass, 2 frames */
	int hist_at; /* which of hist[] the frame before wrote */
	uint64_t hist_serial; /* the frame it was written (0: none) */
	float prev_view[16], prev_proj[16], prev_cam[3];
	float last_cam[3]; /* camera at the last scene (a jump: a new place) */
	GfxTex *smap, *smapn,
		*sdummy; /* the sun's shadow maps (far, near), a stand-in */
	/*
	 * Bounce light: the casters near the camera as the sun sees them, depth
	 * and color (with three levels below). The gather at half the
	 * occlusion's size. After the temporal pass, this frame's and the
	 * previous one. The sampler that reads the color's levels (samp reads
	 * level 0 only).
	 */
	GfxTex *gimap, *gicol, *gi0, *gi1,
		*gih[2]; /* (gi1: the traced bounce light's smoothing, rt_giblur) */
	int gih_at;
	uint64_t gih_serial,
		prev_serial; /* frames the GI history and prev_view were kept */
	VkSampler mipsamp;
	uint32_t mip_in; /* fx_pass inputs read through mipsamp, a bit each */
	float focus[3]; /* the player's place in the world (gfx_set_focus) */
	int has_focus;
	/* What the fog and rays follow, eased from frame to frame (fx_ease) */
	int eased;
	uint64_t eased_serial;
	float fog_on, fogc[3], up[3], sun[3], suncol[3];
	/*
	 * World direction to the sun from the last lit draw, and the frame it
	 * was seen
	 */
	float sunw[3];
	float sun0[3], sunt[3],
		sunp; /* sun glide from sun0 to the game's sunt, sunp done */
	float direct; /* how much of the game's light is the sun's, eased */
	uint64_t sunw_seen;
	/* The shadows' profile (FFXI_PROFILE) */
	uint32_t st_frames, st_own, st_map, st_cmin, st_cmax, st_drawn_this,
		st_cached;
	float st_across;
	uint64_t st_last;
	/* The trace (gfx_trace_dump), per scene done */
	uint32_t tr_live, tr_cached, tr_skipped, tr_depth;
	float tr_strength, tr_day, tr_dl, tr_al, tr_fog[3];
	int fogc_set;
	struct {
		uint64_t serial;
		uint32_t live, cached, skipped, own, depth;
		float fog[3], dl, al, strength, day, sun[3], cam[3], across;
	} trace[1200];
	uint32_t ntrace;
	/*
	 * Water (water_mode): the scene's camera and light for its draws, set
	 * by gfx_scene_done for that frame, and copies of the target it draws
	 * over.
	 */
	struct WaterU {
		float iv[16], view[16], zp[4], hand[4], size[4], sun[4],
			suncol[4], sky[4], p[4], p2[4];
	} wu;
	uint64_t wu_serial;
	GfxTex *wcol, *wdep;
	const GfxTex
		*w_from; /* the target they were copied from, and the frame */
	uint64_t w_serial;
	VkBuffer ub; /* uniforms of the passes being recorded */
	VkDeviceSize uoff;
	/* Deferred color grade fused into FXAA or present without FX_COMP */
	int grade_on;
	uint64_t grade_serial;
	float grade_k[3];
} g_fx;

static VkDescriptorSetLayout g_fx_dsl;
static VkPipelineLayout g_fx_layout;

/* Moves a toward b by k. The first time, a becomes b. */
static void fx_ease(float *a, const float *b, int n, float k)
{
	for (int i = 0; i < n; ++i)
		a[i] = g_fx.eased ? a[i] + (b[i] - a[i]) * k : b[i];
}

/*
 * In a Mog House (host64.c, from the zone-in packet) the ceiling stands between
 * the sun and the room, so the sun's shadows would black it out. They are
 * scaled by the moghouse setting there. The default, 0, means no sun shadow:
 * the room as the game lights it.
 */
static volatile int g_moghouse;
void gfx_set_moghouse(int in)
{
	g_moghouse = in;
}

/*
 * The last frame the sun's shadows were drawn at a quarter or more of a day's
 * strength (scene_fx)
 */
static _Atomic uint64_t g_sun_shown;
int gfx_sun_shadows_shown(void)
{
	uint64_t sh = atomic_load_explicit(&g_sun_shown, memory_order_relaxed);
	uint64_t ser =
		atomic_load_explicit(&g_serial_pub, memory_order_relaxed);

	return sh && ser >= sh && ser - sh <= 30;
}
float gfx_sun_prime(float *center)
{
	(void)center;
	return 0.0f;
} /* the zone out of view: Metal's only */

void gfx_set_focus(const float *pos)
{
	g_fx.has_focus = pos != NULL;
	if (pos)
		memcpy(g_fx.focus, pos, sizeof g_fx.focus);
}

/* Compiles defines then text as one module (stage as in compile_glsl). */
static VkShaderModule compile_with(const char *defines, const char *text,
				   int stage)
{
	size_t n = strlen(defines) + strlen(text) + 1;
	char *src = (char *)malloc(n);
	snprintf(src, n, "%s%s", defines, text);
	VkShaderModule m = compile_glsl(src, stage);
	free(src);
	return m;
}

/*
 * Blend for a full-screen pass: 0 none, 1 add, 2 screen (src (1 - dst) + dst),
 * 3 over by source alpha, 4 over premultiplied. The target's alpha is kept
 * where blended.
 */
static VkPipelineColorBlendAttachmentState fs_blend(int blend)
{
	VkPipelineColorBlendAttachmentState b = { 0 };
	b.colorWriteMask = 0xF;
	if (blend) {
		b.blendEnable = VK_TRUE;
		b.colorBlendOp = b.alphaBlendOp = VK_BLEND_OP_ADD;
		b.srcColorBlendFactor =
			blend == 1 || blend == 4 ? VK_BLEND_FACTOR_ONE :
			blend == 2 ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR :
				     VK_BLEND_FACTOR_SRC_ALPHA;
		b.dstColorBlendFactor =
			blend >= 3 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA :
				     VK_BLEND_FACTOR_ONE;
		b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
		b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	}
	return b;
}

/*
 * A pass's pipeline into one color target of format fmt, with only viewport and
 * scissor dynamic. vs is the vertex module. The fragment function is defines +
 * text, compiled here. Blend as fs_blend.
 */
static VkPipeline fs_pipeline(VkShaderModule vs, const char *defines,
			      const char *text, VkPipelineLayout layout,
			      VkFormat fmt, int blend, VkPrimitiveTopology topo)
{
	VkShaderModule fs = compile_with(defines, text, 1);
	VkPipeline p = VK_NULL_HANDLE;
	if (fs && vs) {
		static const VkDynamicState dyn[] = {
			VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR
		};
		VkPipelineColorBlendAttachmentState b = fs_blend(blend);
		p = make_pipeline(vs, fs, layout, &b, fmt, VK_FORMAT_UNDEFINED,
				  VK_FORMAT_UNDEFINED, topo,
				  VK_POLYGON_MODE_FILL, dyn, 2, 0);
	}
	if (fs)
		vkDestroyShaderModule(g_dev, fs, NULL);
	return p;
}

/* A compute pipeline from defines + text on layout */
static VkPipeline compute_pipeline(const char *defines, const char *text,
				   VkPipelineLayout layout)
{
	VkShaderModule cs = compile_with(defines, text, 2);
	VkPipeline p = VK_NULL_HANDLE;
	if (cs) {
		VkComputePipelineCreateInfo ci = {
			VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO
		};
		ci.stage = (VkPipelineShaderStageCreateInfo){
			VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO
		};
		ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT,
		ci.stage.module = cs, ci.stage.pName = "main";
		ci.layout = layout;
		if (vkCreateComputePipelines(g_dev, g_vkcache, 1, &ci, NULL,
					     &p) != VK_SUCCESS)
			p = VK_NULL_HANDLE;
		vkDestroyShaderModule(g_dev, cs, NULL);
	}
	return p;
}

/*
 * A push-descriptor set layout of n bindings, and a pipeline layout with it and
 * pcr (NULL: no push constants).
 */
static void push_layout(const VkDescriptorSetLayoutBinding *b, uint32_t n,
			const VkPushConstantRange *pcr,
			VkDescriptorSetLayout *dsl, VkPipelineLayout *layout)
{
	VkDescriptorSetLayoutCreateInfo dl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};
	dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	dl.bindingCount = n;
	dl.pBindings = b;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, dsl));
	VkPipelineLayoutCreateInfo pl = {
		VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
	};
	pl.setLayoutCount = 1;
	pl.pSetLayouts = dsl;
	pl.pushConstantRangeCount = pcr ? 1 : 0;
	pl.pPushConstantRanges = pcr;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, layout));
}

/*
 * The full-screen passes' layout and vertex function, shared by the effects,
 * the scene renderer's occlusion and the post effects. The layout holds the
 * uniforms, six textures, the two sun maps with a compare sampler, a seventh
 * texture, the lamps' list and tiles (the modern fog's halos), and a push
 * constant.
 */
static int fs_init(void)
{
	static int tried;
	if (!tried) {
		tried = 1;
		VkDescriptorSetLayoutBinding b[12];
		b[0] = (VkDescriptorSetLayoutBinding){
			0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
			VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
		for (uint32_t i = 1; i < 12; ++i)
			b[i] = (VkDescriptorSetLayoutBinding){
				i,
				i < 10 ?
					VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER :
					VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL
			};
		VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0,
					    8 };
		push_layout(b, 12, &pcr, &g_fx_dsl, &g_fx_layout);
		g_fx.vs = compile_glsl(FX_GLSL, 0);
	}
	return g_fx_layout && g_fx.vs;
}

/*
 * One pass's pipeline: the shared vertex function and FX_<name>, into a target
 * of format fmt
 */
static VkPipeline fx_pipeline(const char *name, VkFormat fmt)
{
	char d[64];
	snprintf(d, sizeof d, "#define FX_%s\n", name);
	VkPipeline p = fs_pipeline(g_fx.vs, d, FX_GLSL, g_fx_layout, fmt, 0,
				   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
	if (!p)
		fprintf(stderr, "[recomp] gfx: scene effect %s failed\n", name);
	return p;
}

static int fx_init(void)
{
	if (g_fx.tried)
		return g_fx.ao_pipe != VK_NULL_HANDLE;
	g_fx.tried = 1;
	if (!fs_init())
		return 0;
	const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT,
		       F32 = VK_FORMAT_R32_SFLOAT;
	g_fx.ao_pipe = fx_pipeline("AO", F16);
	g_fx.blur_pipe = fx_pipeline("BLUR", F16);
	g_fx.bright_pipe = fx_pipeline("BRIGHT", F16);
	g_fx.down_pipe = fx_pipeline("DOWN", F16);
	g_fx.gauss_pipe = fx_pipeline("GAUSS", F16);
	g_fx.raymask_pipe = fx_pipeline("RAYMASK", F16);
	g_fx.rays_pipe = fx_pipeline("RAYS", F16);
	g_fx.temporal_pipe = fx_pipeline("TEMPORAL", F16);
	g_fx.linz_pipe = fx_pipeline("LINZ", F32);
	g_fx.zmip_pipe = fx_pipeline("ZMIP", F32);
	g_fx.gi_pipe = fx_pipeline("GI", F16);
	g_fx.gitemp_pipe = fx_pipeline("GITEMP", F16);
	g_fx.mip_pipe = fx_pipeline("MIP", GI_FORMAT);
	VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	si.addressModeU = si.addressModeV = si.addressModeW =
		VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	si.maxLod = VK_LOD_CLAMP_NONE;
	VK_CHECK(vkCreateSampler(g_dev, &si, NULL, &g_fx.mipsamp));
	g_fx.sdummy = tex_create(GFX_TEX_2D, F_D16, 1, 1, 1, GFX_USE_DEPTH,
				 VK_FORMAT_D32_SFLOAT, 1);
	if (!g_fx.ao_pipe || !g_fx.blur_pipe || !g_fx.bright_pipe ||
	    !g_fx.down_pipe || !g_fx.gauss_pipe || !g_fx.raymask_pipe ||
	    !g_fx.rays_pipe || !g_fx.temporal_pipe || !g_fx.linz_pipe ||
	    !g_fx.zmip_pipe || !g_fx.gi_pipe || !g_fx.gitemp_pipe ||
	    !g_fx.mip_pipe || !g_fx.sdummy) {
		g_fx.ao_pipe = VK_NULL_HANDLE;
		return 0;
	}
	fprintf(stderr, "[recomp] gfx: scene effects ready\n");
	return 1;
}

/*
 * A texture of this size and format in *t, made again when either changes. A
 * render target, or a depth surface (use).
 */
static GfxTex *fx_tex(GfxTex **t, VkFormat fmt, uint32_t w, uint32_t h, int use,
		      uint32_t levels)
{
	if (*t && (*t)->w == w && (*t)->h == h && (*t)->vf == fmt &&
	    (*t)->levels == levels)
		return *t;
	gfx_tex_destroy(*t);
	*t = tex_create(GFX_TEX_2D, use == GFX_USE_DEPTH ? F_D16 : F_A8R8G8B8,
			w, h, levels, use, fmt, 1);
	return *t;
}

/*
 * Makes *t like `like`, with the same mip chain, so the two can trade images
 * (swap_images). NULL if that is not possible.
 */
static GfxTex *fx_tex_like(GfxTex **t, const GfxTex *like)
{
	if (!*t || (*t)->w != like->w || (*t)->h != like->h ||
	    (*t)->vf != like->vf || (*t)->mips != like->mips ||
	    (*t)->fmt != like->fmt) {
		gfx_tex_destroy(*t);
		*t = tex_create(GFX_TEX_2D, like->fmt, like->w, like->h,
				like->levels, GFX_USE_RT, like->vf, 0);
	}
	return *t && (*t)->mips == like->mips && (*t)->vf == like->vf ? *t :
									NULL;
}

/*
 * a and b (made alike by fx_tex_like) trade their images and views. Each keeps
 * its role for everything else: the game's render target, its depths, its
 * readbacks.
 */
static void swap_images(GfxTex *a, GfxTex *b)
{
	VkImage img;
	VmaAllocation mem;
	VkImageView view, mipview, *rtv, *levelv;
	VkImageLayout layout;
	VkPipelineStageFlags2 ls;
	VkAccessFlags2 la;
	uint64_t used, rec;

	bindless_drop(a);
	bindless_drop(b);
	img = a->img;
	mem = a->mem;
	view = a->view;
	mipview = a->mipview;
	rtv = a->rtv;
	levelv = a->levelv;
	layout = a->layout;
	ls = a->last_stage;
	la = a->last_access;
	a->img = b->img;
	a->mem = b->mem;
	a->view = b->view;
	a->mipview = b->mipview;
	a->rtv = b->rtv;
	a->levelv = b->levelv;
	a->layout = b->layout;
	a->last_stage = b->last_stage;
	a->last_access = b->last_access;
	b->img = img;
	b->mem = mem;
	b->view = view;
	b->mipview = mipview;
	b->rtv = rtv;
	b->levelv = levelv;
	b->layout = layout;
	b->last_stage = ls;
	b->last_access = la;
	used = a->used > b->used ? a->used : b->used;
	rec = a->rec > b->rec ? a->rec : b->rec;
	a->used = b->used = used;
	a->rec = b->rec = rec;
	a->scene = b->scene = 0;
}

/* A view of one level of t, to read it while another level is drawn */
static VkImageView level_view(GfxTex *t, uint32_t level)
{
	if (!t->levelv)
		t->levelv = (VkImageView *)calloc(t->mips, sizeof(VkImageView));
	if (!t->levelv[level])
		t->levelv[level] = make_view(t, VK_IMAGE_VIEW_TYPE_2D, level, 1,
					     0, 1, NULL,
					     VK_IMAGE_ASPECT_COLOR_BIT);
	return t->levelv[level];
}

/* The uniforms that passes recorded next will read */
static void fx_uniforms(const FxU *u)
{
	void *p = ring(sizeof *u, RING_ALIGN, &g_fx.ub, &g_fx.uoff);
	memcpy(p, u, sizeof *u);
}

static void image_copy(GfxTex *src, GfxTex *dst, VkImageAspectFlags aspect)
{
	VkCommandBuffer cb = cmd();
	VkImageCopy c = { 0 };

	tex_transition(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		       VK_ACCESS_2_TRANSFER_READ_BIT);
	tex_transition(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		       VK_ACCESS_2_TRANSFER_WRITE_BIT);
	c.srcSubresource.aspectMask = aspect;
	c.srcSubresource.layerCount = 1;
	c.dstSubresource = c.srcSubresource;
	c.extent.width = src->w;
	c.extent.height = src->h;
	c.extent.depth = 1;
	vkCmdCopyImage(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		       dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
	src->used = dst->used = g_serial;
	src->rec = dst->rec = g_cb_index;
}

/*
 * Opens one of the effects' own passes after what came before, into one layer
 * and level of t, and t2 if not NULL (a second color target of the same size).
 * Writes color, or depth for a depth texture. load is LOAD, CLEAR (depth 1,
 * color 0) or DONT_CARE. v limits it (NULL: all). Timed as pass. Returns the
 * timestamp index for pass_close.
 */
static int pass_open_ex(GfxTex *t, GfxTex *t2, uint32_t layer, uint32_t level,
			VkAttachmentLoadOp load, const VkViewport *v, int pass,
			int disjoint)
{
	VkCommandBuffer cb;
	uint32_t tw, th;
	VkRenderingAttachmentInfo a[2] = {
		{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO }
	};
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	int ts;
	VkViewport all;
	VkRect2D sc;

	end_pass();
	gpu_sync();
	cb = g_cb;
	if (t->use == GFX_USE_DEPTH) {
		VkImageLayout dl =
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		VkPipelineStageFlags2 ds =
			VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
			VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
		VkAccessFlags2 da =
			VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
			VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		if (!disjoint || t->layout != dl)
			tex_transition(cb, t, dl, ds, da);
	} else {
		tex_transition(cb, t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
				       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	}
	if (t2)
		tex_transition(cb, t2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
				       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	level_size(t, level, &tw, &th);
	a[0].imageView = attachment_view(t, layer, level);
	a[0].imageLayout = t->layout;
	a[0].loadOp = load;
	a[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	a[1] = a[0];
	ri.renderArea.extent.width = tw;
	ri.renderArea.extent.height = th;
	ri.layerCount = 1;
	if (t2) {
		a[1].imageView = attachment_view(t2, layer, level);
		a[1].imageLayout = t2->layout;
		t2->used = g_serial;
		t2->rec = g_cb_index;
	}
	if (t->use == GFX_USE_DEPTH) {
		a[0].clearValue.depthStencil.depth = 1.0f;
		ri.pDepthAttachment = &a[0];
	} else {
		ri.colorAttachmentCount = t2 ? 2 : 1;
		ri.pColorAttachments = a;
	}
	ts = ts_begin(cb, pass);
	vkCmdBeginRendering(cb, &ri);
	all = (VkViewport){ 0, 0, (float)tw, (float)th, 0, 1 };
	sc = (VkRect2D){ { 0, 0 }, { tw, th } };
	vkCmdSetViewport(cb, 0, 1, v ? v : &all);
	vkCmdSetScissor(cb, 0, 1, &sc);
	g_dyn.valid = 0;
	t->used = g_serial;
	t->rec = g_cb_index;
	return ts;
}

static int pass_open2(GfxTex *t, GfxTex *t2, uint32_t layer, uint32_t level,
		      VkAttachmentLoadOp load, const VkViewport *v, int pass)
{
	return pass_open_ex(t, t2, layer, level, load, v, pass, 0);
}

static int pass_open(GfxTex *t, uint32_t layer, uint32_t level,
		     VkAttachmentLoadOp load, const VkViewport *v, int pass)
{
	return pass_open2(t, NULL, layer, level, load, v, pass);
}

static void pass_close(int ts)
{
	vkCmdEndRendering(g_cb);
	ts_end(g_cb, ts);
}

/*
 * One full-screen triangle into a level of target, within vp (x y w h; NULL:
 * all). Reads in[0..n) as t0.. (up to seven), and the sun maps sh[0..2) through
 * the compare sampler. load keeps what is there.
 */
static void fx_pass(GfxTex *target, uint32_t level, int load, VkPipeline p,
		    const float *vp, GfxTex *const *in, int n,
		    GfxTex *const *sh, const int32_t *dir)
{
	if (g_gt_on > 0) {
		/*
		 * Each kind of pass gets its own tag: GT_FXP + its index here.
		 */
		const VkPipeline k[] = {
			g_fx.linz_pipe,	  g_fx.zmip_pipe,     g_fx.ao_pipe,
			g_fx.blur_pipe,	  g_fx.temporal_pipe, g_fx.gi_pipe,
			g_fx.gitemp_pipe, g_fx.bright_pipe,   g_fx.gauss_pipe,
			g_fx.down_pipe,	  g_fx.raymask_pipe,  g_fx.rays_pipe,
			g_fx.comp_pipe,	  g_fx.aa_pipe,	      g_fx.mip_pipe
		};
		uint32_t i = 0;
		while (i < sizeof k / sizeof k[0] && k[i] != p)
			++i;
		gt_mark(GT_FXP + i);
	}
	end_pass();
	{
		VkCommandBuffer cb = cmd();
		VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		VkPipelineStageFlags2 fs =
			VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		VkAccessFlags2 rd = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;

		for (int i = 0; i < n; ++i)
			if (in && in[i]) {
				tex_transition(cb, in[i], ro, fs, rd);
				in[i]->used = g_serial;
				in[i]->rec = g_cb_index;
			}
		if (sh)
			for (int i = 0; i < 2; ++i)
				if (sh[i]) {
					tex_transition(cb, sh[i], ro, fs, rd);
					sh[i]->used = g_serial;
					sh[i]->rec = g_cb_index;
				}
	}
	{
		VkViewport v =
			vp ? (VkViewport){ vp[0], vp[1], vp[2], vp[3], 0, 1 } :
			     (VkViewport){ 0 };
		int ts = pass_open(target, 0, level,
				   load ? VK_ATTACHMENT_LOAD_OP_LOAD :
					  VK_ATTACHMENT_LOAD_OP_DONT_CARE,
				   vp ? &v : NULL, g_pass);
		VkCommandBuffer cb = g_cb;
		VkWriteDescriptorSet w[10];
		VkDescriptorBufferInfo bi = { g_fx.ub, g_fx.uoff, sizeof(FxU) };
		VkDescriptorImageInfo ii[9];
		int32_t d2[2] = { dir ? dir[0] : 0, dir ? dir[1] : 0 };

		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
		w[0] = (VkWriteDescriptorSet){
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w[0].dstBinding = 0;
		w[0].descriptorCount = 1;
		w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		w[0].pBufferInfo = &bi;
		for (int i = 0; i < 9; ++i) {
			/* 1..6 are t0..t5, 9 t6, 7 and 8 the sun maps */
			int t = i < 6 ? i : i == 8 ? 6 : -1;

			if (t >= 0)
				ii[i] = (VkDescriptorImageInfo){
					(g_fx.mip_in >> t) & 1 ? g_fx.mipsamp :
								 g_lin_samp,
					t < n && in && in[t] ? in[t]->view :
							       g_dummy2d->view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				};
			else
				ii[i] = (VkDescriptorImageInfo){
					g_cmp_samp,
					sh && sh[i - 6] ? sh[i - 6]->view :
							  g_fx.sdummy->view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				};
			w[1 + i] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			w[1 + i].dstBinding = 1 + (uint32_t)i;
			w[1 + i].descriptorCount = 1;
			w[1 + i].descriptorType =
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			w[1 + i].pImageInfo = &ii[i];
		}
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fx_layout, 0, 10,
		       w);
		vkCmdPushConstants(cb, g_fx_layout,
				   VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, d2);
		vkCmdDraw(cb, 3, 1, 0, 0);
		pass_close(ts);
	}
}

/*
 * Builds levels 1..mips-1 of t by reading level l-1 into level l with p,
 * transitioning each level individually and leaving the whole chain in
 * SHADER_READ_ONLY_OPTIMAL. Level 0 must be in COLOR_ATTACHMENT_OPTIMAL.
 */
static void desc_write(VkWriteDescriptorSet *w, uint32_t binding,
		       VkDescriptorType type, const VkDescriptorBufferInfo *b,
		       const VkDescriptorImageInfo *im);

static void fx_build_mips(GfxTex *t, VkPipeline p)
{
	VkCommandBuffer cb;

	end_pass();
	cb = cmd();
	tex_transition_range(
		cb, t, t->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		t->last_stage,
		(t->last_access & WRITE_ACCESS_BITS) ? t->last_access : 0,
		VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0, 1);
	for (uint32_t l = 1; l < t->mips; ++l) {
		uint32_t tw, th;
		VkRenderingAttachmentInfo ca = {
			VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
		};
		VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
		VkViewport v;
		VkRect2D sc;
		VkDescriptorBufferInfo bi = { g_fx.ub, g_fx.uoff, sizeof(FxU) };
		VkDescriptorImageInfo ii = {
			g_lin_samp, level_view(t, l - 1),
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkWriteDescriptorSet w[2];
		int32_t d2[2] = { 0, 0 };
		int ts;

		tex_transition_range(
			cb, t, VK_IMAGE_LAYOUT_UNDEFINED,
			VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
			VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, l, 1);
		level_size(t, l, &tw, &th);
		ca.imageView = attachment_view(t, 0, l);
		ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ri.renderArea.extent.width = tw;
		ri.renderArea.extent.height = th;
		ri.layerCount = 1;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachments = &ca;
		ts = ts_begin(cb, g_pass);
		vkCmdBeginRendering(cb, &ri);
		v = (VkViewport){ 0, 0, (float)tw, (float)th, 0, 1 };
		sc = (VkRect2D){ { 0, 0 }, { tw, th } };
		vkCmdSetViewport(cb, 0, 1, &v);
		vkCmdSetScissor(cb, 0, 1, &sc);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
		desc_write(&w[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi,
			   NULL);
		desc_write(&w[1], 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			   NULL, &ii);
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fx_layout, 0, 2,
		       w);
		vkCmdPushConstants(cb, g_fx_layout,
				   VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, d2);
		vkCmdDraw(cb, 3, 1, 0, 0);
		vkCmdEndRendering(cb);
		ts_end(cb, ts);
		tex_transition_range(
			cb, t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
			VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, l, 1);
	}
	t->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	t->last_stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
	t->last_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
	t->used = g_serial;
	t->rec = g_cb_index;
	g_dyn.valid = 0;
}

/*
 * The occlusion's depth texture at w x h, four levels, made again when the size
 * changes
 */
static GfxTex *fx_lz(uint32_t w, uint32_t h)
{
	if (w < 8 || h < 8)
		return NULL;
	return fx_tex(&g_fx.lz, VK_FORMAT_R32_SFLOAT, w, h, GFX_USE_RT, 4);
}

enum { SUN_CACHE_FRAMES = 60 * 30, SUN_CACHE_MAX = 8192 };
#define SUN_CACHE_NEAR \
	40.0f /* seen this near the camera: outlives SUN_CACHE_FRAMES */
/*
 * kept within this many times the far map's reach (sun_distance, 100 at least),
 * plus 200
 */
#define SUN_CACHE_FAR 4.0f
#define SUN_COPY_BYTES \
	(48u * 1024 * 1024) /* the copies' vertices and indices, all told */

/*
 * The zone's casters, kept after they leave the view (see gfx_metal.m). A
 * caster drawn from buffers the game keeps is stored with a copy of its
 * uniforms and that frame's camera, and drawn into the map from there while out
 * of view. One drawn from buffers the game rewrites is stored as a copy of its
 * vertices and indices as last drawn.
 */
typedef struct CacheKey {
	uint64_t vb[GFX_NSTREAMS];
	VkDeviceSize voff[GFX_NSTREAMS];
	uint64_t ib;
	VkDeviceSize ioff;
	uint32_t n, vstart, copy;
	LibKey lib;
} CacheKey;

typedef struct Cached {
	/*
	 * c.ub is the entry's own copy of the uniforms (ubuf). A copy's c.vb[]
	 * and c.ib are its own too.
	 */
	Caster c;
	float clip_world[16];
	float pos[3], cam[3]; /* its place, and the camera's, when last seen */
	uint64_t seen, replayed;
	int32_t next; /* the next entry with its key, -1 none */
	uint32_t copy_bytes; /* a copy's vertices and indices */
	/* a buffer or texture it draws from was freed (a zone left behind) */
	int dead;
	VkBuffer own, ubuf;
	VmaAllocation own_mem, ubuf_mem;
	void *own_p, *ubuf_p;
} Cached;

static Cached *g_cache;
static uint32_t g_ncache, g_cache_cap, g_copy_bytes;
/*
 * Where a trim left the cache past SUN_CACHE_MAX (else 0). The next trim waits
 * for a quarter more.
 */
static uint32_t g_ncache_over;
static Map g_cache_map; /* CacheKey -> the first entry's index + 1 */
static float g_cache_cam[3];

static void cache_key(CacheKey *k, const Caster *c, int copy)
{
	memset(k, 0, sizeof *k);
	if (!copy) {
		for (int s = 0; s < GFX_NSTREAMS; ++s)
			k->vb[s] = (uint64_t)(uintptr_t)c->vb[s],
			k->voff[s] = c->voff[s];
		k->ib = (uint64_t)(uintptr_t)c->ib, k->ioff = c->ioff;
	}
	k->n = c->n, k->vstart = copy ? 0 : c->vstart,
	k->copy = (uint32_t)copy | (uint32_t)c->itype << 8 |
		  (uint32_t)c->prim << 16;
	k->lib = c->lib;
}

static void cache_map_free(void)
{
	for (uint32_t i = 0; i < g_cache_map.cap; ++i)
		if (g_cache_map.e[i].hash)
			free(g_cache_map.e[i].key);
	free(g_cache_map.e);
	memset(&g_cache_map, 0, sizeof g_cache_map);
}

static void cached_release(Cached *ce)
{
	trash(2, (uint64_t)(uintptr_t)ce->own, ce->own_mem);
	trash(2, (uint64_t)(uintptr_t)ce->ubuf, ce->ubuf_mem);
	ce->own = ce->ubuf = VK_NULL_HANDLE, ce->own_p = ce->ubuf_p = NULL;
	Caster *c = &ce->c;
	for (int s = 0; s < GFX_NSTREAMS; ++s)
		c->vb[s] = VK_NULL_HANDLE, c->vbp[s] = NULL;
	c->ub = c->ib = VK_NULL_HANDLE, c->ibp = NULL, c->up = NULL;
	memset(c->tex, 0, sizeof c->tex);
	g_copy_bytes -= ce->copy_bytes, ce->copy_bytes = 0;
}

/* A buffer the game destroyed or rewrote: drop what the cache draws from it. */
static void sun_cache_forget(VkBuffer buf)
{
	if (!buf)
		return;
	for (uint32_t i = 0; i < g_ncache; ++i) {
		Caster *c = &g_cache[i].c;
		if (g_cache[i].copy_bytes)
			continue; /* its own buffers */
		int hit = c->ib == buf;
		for (int s = 0; s < GFX_NSTREAMS; ++s)
			hit |= c->vb[s] == buf;
		if (hit)
			g_cache[i].dead = 1;
	}
	/*
	 * This frame's casters from it still draw: the buffer they read goes to
	 * the trash until the frame is done, and gfx_buf_upload renames it. But
	 * none may enter the cache as drawn from the game's buffer, whose
	 * handle would outlive it. They are kept as copies instead.
	 */
	for (uint32_t i = 0; i < g_ncasters; ++i) {
		Caster *c = &g_casters[i];
		int hit = c->ib == buf;
		for (int s = 0; s < GFX_NSTREAMS; ++s)
			hit |= c->vb[s] == buf;
		if (hit)
			c->fixed = 0;
	}
}

/* Whether caster c draws with texture t (either of its views) */
static int reads_tex(const Caster *c, const GfxTex *t)
{
	for (int k = 0; k < 8; ++k)
		if (c->tex[k] &&
		    (c->tex[k] == t->view || c->tex[k] == t->mipview))
			return 1;
	return 0;
}

/*
 * A texture the game destroyed: drop what the cache draws with it (an alpha
 * test's). This frame's alpha tests that read it still draw, because its views
 * stay in the trash until the frame is done. But none enters the cache, whose
 * handle would outlive the view. gfx_d3d12.c's casters hold the GfxTex, now
 * freed, so it drops their draw instead.
 */
static void sun_cache_forget_tex(const GfxTex *t)
{
	for (uint32_t i = 0; i < g_ncache; ++i)
		if (reads_tex(&g_cache[i].c, t))
			g_cache[i].dead = 1;
	for (uint32_t i = 0; i < g_ncasters; ++i)
		if (alpha_tested(&g_casters[i].lib.fs) &&
		    reads_tex(&g_casters[i], t))
			g_casters[i].lost_tex = 1;
}

/*
 * Gone from the cache's view: not seen for SUN_CACHE_FRAMES, and the camera has
 * moved on from where it was
 */
static int cached_expired(const Cached *ce)
{
	if (ce->seen + SUN_CACHE_FRAMES >= g_serial)
		return 0;
	float dx = g_cache_cam[0] - ce->cam[0],
	      dy = g_cache_cam[1] - ce->cam[1],
	      dz = g_cache_cam[2] - ce->cam[2];
	return dx * dx + dy * dy + dz * dz > SUN_CACHE_NEAR * SUN_CACHE_NEAR;
}

/* qsort order for frames seen: latest first */
static int seen_later(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? 1 : x > y ? -1 : 0;
}

/*
 * Drops what is dead or expired (everything when all is true) and rebuilds the
 * map and its chains. Past SUN_CACHE_MAX it trims to three quarters, oldest
 * seen first. Everything the latest frame drew stays, so it can end above that.
 */
static void sun_cache_trim(int all)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < g_ncache; ++i) {
		if (all || g_cache[i].dead || cached_expired(&g_cache[i]))
			cached_release(&g_cache[i]);
		else
			g_cache[n++] = g_cache[i];
	}
	uint64_t *seen =
		n > SUN_CACHE_MAX ? (uint64_t *)malloc(n * sizeof *seen) : NULL;
	if (seen) {
		for (uint32_t i = 0; i < n; ++i)
			seen[i] = g_cache[i].seen;
		qsort(seen, n, sizeof *seen, seen_later);
		uint64_t oldest = seen[SUN_CACHE_MAX * 3 / 4 - 1];
		free(seen);
		uint32_t kept = 0;
		for (uint32_t i = 0; i < n; ++i) {
			if (g_cache[i].seen < oldest)
				cached_release(&g_cache[i]);
			else
				g_cache[kept++] = g_cache[i];
		}
		n = kept;
	}
	g_ncache = n, g_ncache_over = n > SUN_CACHE_MAX ? n : 0;
	cache_map_free();
	for (uint32_t i = 0; i < n; ++i) {
		CacheKey k;
		cache_key(&k, &g_cache[i].c, g_cache[i].copy_bytes != 0);
		uintptr_t at = (uintptr_t)map_get(&g_cache_map, &k, sizeof k);
		g_cache[i].next = -1;
		if (!at)
			map_put(&g_cache_map, &k, sizeof k,
				(void *)(uintptr_t)(i + 1));
		else /* after the first */
			g_cache[i].next = g_cache[at - 1].next,
			g_cache[at - 1].next = (int32_t)i;
	}
}

/*
 * The entry for caster c (key k) this frame: the nearest one with that key
 * within a unit and not yet updated this frame, else one at the same place (the
 * same thing drawn twice), else a new one.
 */
static Cached *cache_slot(const CacheKey *k, const Caster *c, const float *pos,
			  int *fresh)
{
	uintptr_t head = (uintptr_t)map_get(&g_cache_map, k, sizeof *k);
	int32_t best = -1, same = -1;
	float bd = 1.0f;
	for (int32_t i = head ? (int32_t)head - 1 : -1; i >= 0;
	     i = g_cache[i].next) {
		Cached *ce = &g_cache[i];
		if (ce->dead)
			continue;
		if (!c->has_pos ||
		    !ce->c.has_pos) /* nowhere to tell copies apart: one entry for the key */
		{
			best = i;
			break;
		}
		float dx = pos[0] - ce->pos[0], dy = pos[1] - ce->pos[1],
		      dz = pos[2] - ce->pos[2],
		      d2 = dx * dx + dy * dy + dz * dz;
		if (ce->seen != g_serial && d2 < bd)
			bd = d2, best = i;
		if (d2 < 1e-6f)
			same = i;
	}
	*fresh = 0;
	if (best >= 0 || same >= 0)
		return &g_cache[best >= 0 ? best : same];
	if (g_ncache == g_cache_cap) {
		g_cache_cap = g_cache_cap ? g_cache_cap * 2 : 1024;
		g_cache = (Cached *)realloc(g_cache,
					    g_cache_cap * sizeof(Cached));
	}
	int32_t at = (int32_t)g_ncache++;
	Cached *ce = &g_cache[at];
	memset(ce, 0, sizeof *ce);
	ce->next = -1;
	if (!head)
		map_put(&g_cache_map, k, sizeof *k,
			(void *)(uintptr_t)(at + 1));
	else
		ce->next = g_cache[head - 1].next, g_cache[head - 1].next = at;
	*fresh = 1;
	return ce;
}

/*
 * Makes room for a copy of `need` bytes by dropping the oldest seen copies,
 * never `keep`'s.
 */
static int copy_room(uint32_t need, const Cached *keep)
{
	if (need > SUN_COPY_BYTES / 4)
		return 0;
	while (g_copy_bytes + need > SUN_COPY_BYTES) {
		Cached *old = NULL;
		for (uint32_t i = 0; i < g_ncache; ++i)
			if (&g_cache[i] != keep && g_cache[i].copy_bytes &&
			    !g_cache[i].dead && g_cache[i].seen != g_serial &&
			    (!old || g_cache[i].seen < old->seen))
				old = &g_cache[i];
		if (!old)
			return 0;
		old->dead = 1;
		cached_release(old);
	}
	return 1;
}

/*
 * Copies the vertices and indices caster c draws into ce's own buffer: only the
 * vertices its indices reach. The uniforms' vertex offset (ub, the cache's
 * copy) moves to match. 0 if it cannot.
 */
static int cache_copy(Cached *ce, const Caster *c, GfxU *ub)
{
	long lo = c->vstart, hi = (long)c->vstart + (long)c->n - 1;
	if (c->ib) {
		if (!c->ibp ||
		    (size_t)c->ioff + (size_t)c->n * c->itype > c->iblen)
			return 0;
		const uint8_t *ip = c->ibp + c->ioff;
		lo = LONG_MAX, hi = -1;
		for (uint32_t i = 0; i < c->n; ++i) {
			long x = c->itype == 2 ?
					 ((const uint16_t *)ip)[i] :
					 (long)((const uint32_t *)ip)[i];
			lo = x < lo ? x : lo, hi = x > hi ? x : hi;
		}
	}
	lo += ub->vofs, hi += ub->vofs;
	if (lo < 0 || hi < lo)
		return 0;
	/*
	 * Each stream at a storage-buffer offset. Past its last vertex come the
	 * bytes its binding's aligned offset moved its registers by
	 * (draw_encode).
	 */
	uint32_t off[GFX_NSTREAMS], len[GFX_NSTREAMS], total = 0;
	for (int s = 0; s < GFX_NSTREAMS; ++s) {
		off[s] = total, len[s] = 0;
		if (!c->vb[s] || c->vb[s] == g_dummy || !c->vbp[s])
			continue;
		long stride = ub->stride[s], from = lo * stride,
		     n = (hi - lo + 1) * stride + RING_ALIGN;
		if (!stride)
			from = 0, n = 64 + RING_ALIGN;
		long have = (long)c->vblen[s] - (long)c->voff[s] - from;
		if (have <= 0)
			return 0;
		len[s] = (uint32_t)(n < have ? n : have);
		total += (len[s] + RING_ALIGN - 1) &
			 ~(uint32_t)(RING_ALIGN - 1);
	}
	uint32_t ioff = total, ilen = c->ib ? c->n * c->itype : 0;
	total += (ilen + 15) & ~15u;
	if (!total)
		return 0;
	/*
	 * Reuse the copy's buffer if it fits and no frame in flight reads it.
	 */
	if (!(ce->own && ce->copy_bytes == total &&
	      ce->replayed + FRAMES < g_serial)) {
		if (!copy_room(total, ce))
			return 0;
		VkBuffer b;
		VmaAllocation m;
		void *p;
		if (!host_buffer(total, STATIC_USAGE, 0, &b, &m, &p))
			return 0;
		trash(2, (uint64_t)(uintptr_t)ce->own, ce->own_mem);
		ce->own = b, ce->own_mem = m, ce->own_p = p;
	}
	uint8_t *dst = (uint8_t *)ce->own_p;
	for (int s = 0; s < GFX_NSTREAMS; ++s)
		if (len[s])
			memcpy(dst + off[s],
			       c->vbp[s] + c->voff[s] +
				       (ub->stride[s] ? lo * ub->stride[s] : 0),
			       len[s]);
	if (ilen)
		memcpy(dst + ioff, c->ibp + c->ioff, ilen);
	/* The copy's own buffer in place of the caster's */
	g_copy_bytes -= ce->copy_bytes;
	for (int s = 0; s < GFX_NSTREAMS; ++s) {
		ce->c.vb[s] = len[s] ? ce->own : g_dummy;
		ce->c.voff[s] = len[s] ? off[s] : 0;
		ce->c.vbp[s] = len[s] ? dst : NULL,
		ce->c.vblen[s] = len[s] ? total : 0;
	}
	ce->c.ib = ilen ? ce->own : VK_NULL_HANDLE, ce->c.ioff = ioff,
	ce->c.ibp = ilen ? dst : NULL, ce->c.iblen = total;
	ce->copy_bytes = total, g_copy_bytes += total;
	ub->vofs -= (int32_t)lo;
	return 1;
}

/*
 * Whether a world point is in plain view of this frame's camera (w >= 1, within
 * 90% of the frustum)
 */
static int in_plain_view(const float *p, const float *vp)
{
	float q[4] = { p[0], p[1], p[2], 1.0f }, c[4];
	gfx_xform4(c, q, vp);
	return c[3] >= 1.0f && fabsf(c[0]) <= 0.9f * c[3] &&
	       fabsf(c[1]) <= 0.9f * c[3];
}

/*
 * Adds this frame's casters to the cache (new ones added, seen ones updated),
 * then drops those in plain view that the game did not draw (gfx_metal.m's
 * sun_cache_update).
 */
static void sun_cache_update(const float *clip_world, const float *view,
			     const float *vp, const float *cam)
{
	float dx = cam[0] - g_cache_cam[0], dy = cam[1] - g_cache_cam[1],
	      dz = cam[2] - g_cache_cam[2];
	if (dx * dx + dy * dy + dz * dz > 50.0f * 50.0f) {
		if (gfx_profiling)
			fprintf(stderr,
				"[recomp] gfx: shadows: the camera jumped %.0f units (frame %llu): cache cleared\n",
				sqrtf(dx * dx + dy * dy + dz * dz),
				(unsigned long long)g_serial);
		sun_cache_trim(1);
		g_fx.fogc_set = 0;
	}
	memcpy(g_cache_cam, cam, 12);
	if (!(g_serial & 255) || (g_ncache > SUN_CACHE_MAX &&
				  g_ncache > g_ncache_over + SUN_CACHE_MAX / 4))
		sun_cache_trim(0);
	/*
	 * What is not drawn from the zone's own buffers: a placed object (kept)
	 * or a character (not kept)
	 */
	float invView[16];
	int have_iv = gfx_mat_inverse(invView, view);
	for (uint32_t i = 0; i < g_ncasters; ++i) {
		Caster *c = &g_casters[i];
		if (c->fixed)
			continue;
		c->keep = (uint8_t)(c->lib.vs.prog != 0);
		if (!c->lib.vs.prog && have_iv) {
			float w[16], off = 0.0f;
			gfx_mat_mul(w, c->up->wv, invView);
			for (int j = 0; j < 16; ++j)
				off = fmaxf(off, fabsf(w[j] - ((j % 5) == 0 ?
								       1.0f :
								       0.0f)));
			c->keep = off > 1e-3f;
		}
	}
	if (g_fxs.sun_casters ==
	    1.0f) /* characters alone cast: the cache is not drawn */
		return;
	/*
	 * Nothing further out casts into the map, whose casters stand up to 200
	 * units sunward of it (gfx_sun_fit). What moves out there, such as an
	 * airship's view at the longest draw distance, would leave a new entry
	 * each frame that never expires while the camera stays aboard.
	 */
	float keep_within =
		SUN_CACHE_FAR * fmaxf(g_fxs.sun_distance, 100.0f) + 200.0f;
	for (uint32_t i = 0; i < g_ncasters; ++i) {
		Caster *c = &g_casters[i];
		const GfxU *src = c->up;
		if (c->lost_tex || (!c->fixed && (!c->keep || !c->has_pos)))
			continue;
		float pos[3] = { 0, 0, 0 };
		if (c->has_pos) {
			float h[4];
			gfx_xform4(h, c->clip0, clip_world);
			if (fabsf(h[3]) < 1e-6f)
				continue;
			pos[0] = h[0] / h[3], pos[1] = h[1] / h[3],
			pos[2] = h[2] / h[3];
			float ox = pos[0] - cam[0], oy = pos[1] - cam[1],
			      oz = pos[2] - cam[2];
			if (ox * ox + oy * oy + oz * oz >
			    keep_within * keep_within)
				continue;
		}
		CacheKey k;
		int copy = !c->fixed, fresh;
		cache_key(&k, c, copy);
		Cached *ce = cache_slot(&k, c, pos, &fresh);
		if (fresh) {
			ce->c = *c;
			if (copy) {
				for (int s = 0; s < GFX_NSTREAMS; ++s)
					ce->c.vb[s] = VK_NULL_HANDLE,
					ce->c.vbp[s] = NULL;
				ce->c.ib = VK_NULL_HANDLE, ce->c.ibp = NULL;
			}
			ce->c.ub = VK_NULL_HANDLE, ce->c.up = NULL;
		} else if (copy) {
			/* The textures as of this frame (an alpha test's) */
			memcpy(ce->c.tex, c->tex, sizeof c->tex);
			memcpy(ce->c.samp, c->samp, sizeof c->samp);
			ce->c.n = c->n, ce->c.vstart = c->vstart,
			ce->c.prim = c->prim, ce->c.itype = c->itype;
		}
		/*
		 * its textures are the bounce light's, which draws this frame's
		 * casters only
		 */
		if (!alpha_tested(&c->lib.fs))
			memset(ce->c.tex, 0, sizeof ce->c.tex);
		/*
		 * The uniforms as of this frame: in place, unless a frame the
		 * GPU may still be drawing reads them.
		 */
		if (!(ce->ubuf && ce->replayed + FRAMES < g_serial)) {
			trash(2, (uint64_t)(uintptr_t)ce->ubuf, ce->ubuf_mem);
			ce->ubuf = VK_NULL_HANDLE;
			if (!host_buffer(sizeof(GfxU),
					 VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 0,
					 &ce->ubuf, &ce->ubuf_mem,
					 &ce->ubuf_p)) {
				ce->dead = 1;
				continue;
			}
		}
		/*
		 * A copy's vertex offset moves to its own vertices (cache_copy)
		 * before ubuf is written. Like the ring, ubuf is write-combined
		 * and not read back.
		 */
		GfxU moved;
		if (copy) {
			memcpy(&moved, src, sizeof moved);
			if (!cache_copy(ce, c, &moved)) {
				ce->dead = 1;
				continue;
			}
			src = &moved;
		}
		memcpy(ce->ubuf_p, src, sizeof(GfxU));
		ce->c.ub = ce->ubuf, ce->c.uoff = 0,
		ce->c.up = (const GfxU *)ce->ubuf_p;
		ce->c.has_pos = c->has_pos;
		memcpy(ce->c.clip0, c->clip0, 16);
		memcpy(ce->pos, pos, 12);
		memcpy(ce->cam, cam, 12);
		memcpy(ce->clip_world, clip_world, 64);
		ce->seen = g_serial;
	}
	/* In plain view and not drawn by the game: it has gone. */
	for (uint32_t i = 0; i < g_ncache; ++i) {
		Cached *ce = &g_cache[i];
		if (!ce->dead && ce->seen != g_serial && ce->c.has_pos &&
		    in_plain_view(ce->pos, vp)) {
			ce->dead = 1;
			if (ce->copy_bytes)
				cached_release(ce);
		}
	}
}

static GfxTex *sun_target(GfxTex **t, int size)
{
	return fx_tex(t, VK_FORMAT_D32_SFLOAT, (uint32_t)size, (uint32_t)size,
		      GFX_USE_DEPTH, 1);
}

/*
 * Draws the casters into one cascade's map: this frame's, and the zone's kept
 * in the cache. With col, it is the bounce light's map: every caster, whoever
 * casts, also in its own color through its own pixel function, unfogged (as in
 * gfx_d3d12.c).
 */
static uint32_t sun_draw(GfxTex *target, GfxTex *col, const float *invP,
			 const float *invV, const SunCascade *k, int cache)
{
	float clip_world[16], M[16];
	gfx_mat_mul(clip_world, invP, invV);
	gfx_mat_mul(M, clip_world,
		    k->S); /* the camera's clip space -> the map */
	VkCommandBuffer cb;

	end_pass();
	gpu_sync();
	cb = g_cb;
	tex_transition(cb, target,
		       VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		       VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
			       VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
		       VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
			       VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
	VkRenderingAttachmentInfo da = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	da.imageView = attachment_view(target, 0, 0);
	da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	da.clearValue.depthStencil.depth = 1.0f;
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	ri.renderArea.extent =
		(VkExtent2D){ (uint32_t)k->size, (uint32_t)k->size };
	ri.layerCount = 1;
	ri.pDepthAttachment = &da;
	VkRenderingAttachmentInfo ca = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	if (col) {
		tex_transition(cb, col,
			       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
			       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
				       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
		ca.imageView = attachment_view(col, 0, 0);
		ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachments = &ca;
	}
	int ts = ts_begin(cb, GFX_PASS_SUN);
	vkCmdBeginRendering(cb, &ri);
	/*
	 * y up, as the draws' (set_viewport): the map's rows as sun_look reads
	 * them
	 */
	VkViewport v = { 0, (float)k->size, (float)k->size, -(float)k->size, 0,
			 1 };
	VkRect2D sc = { { 0, 0 }, { (uint32_t)k->size, (uint32_t)k->size } };
	vkCmdSetViewport(cb, 0, 1, &v);
	vkCmdSetScissor(cb, 0, 1, &sc);
	VkBuffer mb = VK_NULL_HANDLE;
	VkDeviceSize moff = 0;
	uint32_t drawn = 0, total = g_ncasters + (cache ? g_ncache : 0);
	VkPipeline bound = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < total; ++i) {
		const Caster *cs;
		if (i < g_ncasters) {
			cs = &g_casters[i];
			if (!mb)
				memcpy(ring(64, RING_ALIGN, &mb, &moff), M, 64);
			/*
			 * sun_casters 1: characters alone cast. 2: the zone
			 * alone. The bounce light's map has them all.
			 */
			if (!col && ((g_fxs.sun_casters == 1.0f &&
				      (cs->fixed || cs->keep)) ||
				     (g_fxs.sun_casters == 2.0f && !cs->fixed &&
				      !cs->keep)))
				continue;
			/*
			 * More than 96 units outside the map's sides (16 for
			 * the bounce light's): its shadow cannot fall in the
			 * map.
			 */
			if (cs->has_pos) {
				float h[4];
				gfx_xform4(h, cs->clip0, clip_world);
				if (fabsf(h[3]) > 1e-6f) {
					float q[3] = { h[0] / h[3], h[1] / h[3],
						       h[2] / h[3] };
					float mx = q[0] * k->S[0] +
						   q[1] * k->S[4] +
						   q[2] * k->S[8] + k->S[12];
					float my = q[0] * k->S[1] +
						   q[1] * k->S[5] +
						   q[2] * k->S[9] + k->S[13];
					float edge =
						1.0f + (col ? 16.0f : 96.0f) *
							       2.0f / k->across;
					if (fabsf(mx) > edge ||
					    fabsf(my) > edge)
						continue;
				}
			}
		} else {
			if (g_fxs.sun_casters == 1.0f)
				break;
			/*
			 * The zone out of view: as it was drawn when last seen,
			 * through that frame's camera
			 */
			Cached *ce = &g_cache[i - g_ncasters];
			if (ce->dead || ce->seen == g_serial ||
			    cached_expired(ce) || !ce->c.ub)
				continue;
			/*
			 * More than 96 units outside the map's sides: its
			 * shadow cannot fall in the map.
			 */
			if (ce->c.has_pos) {
				const float *q = ce->pos;
				float mx = q[0] * k->S[0] + q[1] * k->S[4] +
					   q[2] * k->S[8] + k->S[12];
				float my = q[0] * k->S[1] + q[1] * k->S[5] +
					   q[2] * k->S[9] + k->S[13];
				float edge = 1.0f + 96.0f * 2.0f / k->across;
				if (fabsf(mx) > edge || fabsf(my) > edge)
					continue;
			}
			float m[16];
			gfx_mat_mul(m, ce->clip_world, k->S);
			memcpy(ring(64, RING_ALIGN, &mb, &moff), m, 64);
			ce->replayed = g_serial;
			cs = &ce->c;
		}
		PipeKey pk;
		memset(&pk, 0, sizeof pk);
		pk.lib = cs->lib;
		pk.lib.vs.shadow = 1, pk.lib.vs.pixel = 0, pk.lib.vs.water = 0,
		pk.lib.fs.water = 0;
		int at = alpha_tested(&cs->lib.fs), tex = at || col;
		if (col)
			pk.lib.fs.fog = 0,
			pk.pipe.write_mask =
				15; /* color as the sun sees it: no fog */
		else if (!at) {
			/*
			 * Position alone, so one pipeline serves every draw
			 * with the same vertex layout.
			 */
			GfxVsKey *vk = &pk.lib.vs;
			vk->lighting = vk->normalize = vk->localviewer =
				vk->specular = 0;
			vk->src_diffuse = vk->src_specular = vk->src_ambient =
				vk->src_emissive = 0;
			vk->nlights = 0,
			memset(vk->light_type, 0, sizeof vk->light_type);
			vk->fog_vertex = vk->range_fog = 0, vk->ntex = 0,
			vk->flat = 0;
			memset(vk->tci, 0, sizeof vk->tci),
				memset(vk->ttf, 0, sizeof vk->ttf);
			memset(&pk.lib.fs, 0, sizeof pk.lib.fs);
		}
		pk.color = col ? (uint32_t)col->vf : VK_FORMAT_UNDEFINED,
		pk.depth = VK_FORMAT_D32_SFLOAT;
		pk.topo =
			cs->prim == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0 :
			cs->prim == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
					cs->prim ==
						VK_PRIMITIVE_TOPOLOGY_LINE_STRIP ?
								       1 :
								       2;
		VkPipeline ps = pipeline_for(&pk, cs->vs, cs->ps);
		if (!ps) {
			g_fx.tr_skipped++;
			continue;
		}
		if (i < g_ncasters)
			g_fx.tr_live++;
		else
			g_fx.tr_cached++;
		if (ps != bound) {
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					  ps),
				bound = ps;
			vkCmdSetDepthTestEnable(cb, VK_TRUE);
			vkCmdSetDepthWriteEnable(cb, VK_TRUE);
			vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_LESS);
			vkCmdSetStencilTestEnable(cb, VK_FALSE);
			vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
					  VK_STENCIL_OP_KEEP,
					  VK_STENCIL_OP_KEEP,
					  VK_STENCIL_OP_KEEP,
					  VK_COMPARE_OP_ALWAYS);
			vkCmdSetStencilCompareMask(
				cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
			vkCmdSetStencilWriteMask(
				cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			vkCmdSetStencilReference(
				cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
			vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
			vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
			vkCmdSetDepthBiasEnable(cb, VK_TRUE);
			vkCmdSetDepthBias(cb, 0.0f, 0.0f, 1.5f);
		}
		vkCmdSetPrimitiveTopology(cb, cs->prim);
		VkWriteDescriptorSet w[B_COUNT];
		VkDescriptorBufferInfo bi[GFX_NSTREAMS + 2];
		VkDescriptorImageInfo ii[8];
		uint32_t nw = 0;
		bi[0] = (VkDescriptorBufferInfo){ cs->ub, cs->uoff,
						  sizeof(GfxU) };
		bi[1] = (VkDescriptorBufferInfo){ mb, moff, 64 };
		uint32_t ubind[2] = { B_U, B_SHADOW };
		for (int j = 0; j < 2; ++j) {
			w[nw] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			w[nw].dstBinding = ubind[j];
			w[nw].descriptorCount = 1;
			w[nw].descriptorType =
				VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			w[nw++].pBufferInfo = &bi[j];
		}
		for (int st = 0; st < GFX_NSTREAMS; ++st) {
			bi[2 + st] = cs->vb[st] ?
					     (VkDescriptorBufferInfo){
						     cs->vb[st], cs->voff[st],
						     VK_WHOLE_SIZE
					     } :
					     (VkDescriptorBufferInfo){
						     g_dummy, 0, VK_WHOLE_SIZE
					     };
			w[nw] = (VkWriteDescriptorSet){
				VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
			};
			w[nw].dstBinding = B_STREAM0 + (uint32_t)st;
			w[nw].descriptorCount = 1;
			w[nw].descriptorType =
				VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			w[nw++].pBufferInfo = &bi[2 + st];
		}
		if (tex)
			for (int t = 0; t < 8; ++t) {
				int wanted =
					cs->lib.fs.prog ||
							t < cs->lib.fs.nstages ?
						cs->lib.fs.st[t].tex :
						0;
				if (!wanted)
					continue;
				GfxSampler sk = cs->samp[t];
				VkImageView view =
					cs->tex[t]  ? cs->tex[t] :
					wanted == 2 ? g_dummycube->view :
						      g_dummy2d->view;
				ii[t] = (VkDescriptorImageInfo){
					sampler(&sk), view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				};
				w[nw] = (VkWriteDescriptorSet){
					VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
				};
				w[nw].dstBinding = B_TEX0 + (uint32_t)t;
				w[nw].descriptorCount = 1;
				w[nw].descriptorType =
					VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				w[nw++].pImageInfo = &ii[t];
			}
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, nw, w);
		if (cs->itype) {
			vkCmdBindIndexBuffer(cb, cs->ib, cs->ioff,
					     cs->itype == 2 ?
						     VK_INDEX_TYPE_UINT16 :
						     VK_INDEX_TYPE_UINT32);
			vkCmdDrawIndexed(cb, cs->n, 1, 0, 0, 0);
		} else
			vkCmdDraw(cb, cs->n, 1, cs->vstart, 0);
		drawn++;
	}
	vkCmdEndRendering(cb);
	ts_end(cb, ts);
	g_bound = VK_NULL_HANDLE, g_dyn.valid = 0;
	target->used = g_serial, target->rec = g_cb_index;
	if (col)
		col->used = g_serial, col->rec = g_cb_index;
	return drawn;
}

/*
 * The sun's maps for the scene: a near cascade out to sun_near units past the
 * player and a far one out to sun_distance (gfx_metal.m's sun_map). Fills the
 * effects' uniforms for both. 0 when nothing was drawn.
 */
static int sun_map(const GfxScene *s, const float *L, FxU *u)
{
	if (!g_ncasters && !g_ncache)
		return 0;
	float invP[16], invV[16];
	if (!gfx_mat_inverse(invP, s->proj) || !gfx_mat_inverse(invV, s->view))
		return 0;
	float clip_world[16], vp[16];
	gfx_mat_mul(clip_world, invP, invV);
	gfx_mat_mul(vp, s->view, s->proj);
	sun_cache_update(clip_world, s->view, vp, invV + 12);
	/*
	 * sun_near is 3 to 80 (0 or less: no near map), capped at the far map's
	 * reach.
	 */
	float dfar = fmaxf(g_fxs.sun_distance, 4.0f),
	      dnear = g_fxs.sun_near > 0.0f ?
			      fminf(fmaxf(g_fxs.sun_near, 3.0f), 80.0f) :
			      0.0f;
	SunCascade far, near;
	gfx_sun_fit(s, invV, L, 0.5f, dfar, GFX_SUN_MAP, &far);
	if (!sun_target(&g_fx.smap, GFX_SUN_MAP))
		return 0;
	uint32_t drawn = sun_draw(g_fx.smap, NULL, invP, invV, &far, 1);
	memcpy(u->lmat, far.lmat, 64);
	u->smap[1] = far.texel, u->smap[2] = far.bias, u->smap[3] = far.soft;
	u->smap2[0] = far.slope, u->smap2[3] = far.range;
	u->smapn2[1] = 0.0f;
	/* The near map reaches sun_near past the player, not the camera. */
	float lead = 0.0f;
	if (g_fx.has_focus) {
		float dx = g_fx.focus[0] - invV[12],
		      dy = g_fx.focus[1] - invV[13],
		      dz = g_fx.focus[2] - invV[14];
		float d = sqrtf(dx * dx + dy * dy + dz * dz);
		lead = d < 40.0f ? d : 0.0f;
	}
	float tnear = fminf(dnear + lead, dfar);
	int nsize = gfx_sun_near_size();
	if (dnear > 0.0f && sun_target(&g_fx.smapn, nsize)) {
		gfx_sun_fit(s, invV, L, 0.5f, tnear, nsize, &near);
		sun_draw(g_fx.smapn, NULL, invP, invV, &near, 1);
		memcpy(u->lmatn, near.lmat, 64);
		u->smapn[0] = near.texel, u->smapn[1] = near.bias,
		u->smapn[2] = near.soft, u->smapn[3] = near.slope;
		u->smapn2[0] = near.range, u->smapn2[1] = 1.0f;
	}
	/*
	 * The bounce light's map: this frame's casters over the first
	 * gi_distance units the camera sees, in color, 1024 across, with its
	 * levels below (as in gfx_d3d12.c).
	 */
	u->gi[0] = 0.0f;
	float gd = fminf(fmaxf(g_fxs.gi_distance, 8.0f), dfar);
	if (g_fxs.gi > 0.0f && sun_target(&g_fx.gimap, GI_MAP) &&
	    fx_tex(&g_fx.gicol, GI_FORMAT, GI_MAP, GI_MAP, GFX_USE_RT, 4)) {
		SunCascade gk;
		float inv[16];
		gfx_sun_fit(s, invV, L, 0.5f, gd, GI_MAP, &gk);
		if (sun_draw(g_fx.gimap, g_fx.gicol, invP, invV, &gk, 0) &&
		    gfx_mat_inverse(inv, gk.lmat)) {
			fx_uniforms(u); /* unread, but the pass binds them */
			g_pass = GFX_PASS_SUN;
			fx_build_mips(g_fx.gicol, g_fx.mip_pipe);
			float r = fmaxf(g_fxs.gi_radius, 0.5f);
			memcpy(u->gimat, gk.lmat, 64),
				memcpy(u->giinv, inv, 64);
			u->gi[0] = 1.0f, u->gi[1] = r / gk.across, u->gi[2] = r;
			u->gi[3] =
				fminf(fmaxf(log2f(r / (4.0f * gk.texel)), 0.0f),
				      3.0f);
			u->gip[3] = gd;
		}
	}
	g_fx.st_across = far.across;
	g_fx.st_cached = g_ncache;
	return drawn != 0;
}

/*
 * --- ray tracing (rt) ---
 *
 * The world for rays, as in gfx_d3d12.c (which says more) and gfx_metal.m. It
 * is built every frame from the frame's casters, like the sun's maps:
 * - Each caster is drawn once more through its own vertex function with the
 *   capture key (GfxVsKey.shadow 2). Rasterization is off. The function runs
 *   once per triangle corner and writes the corner's point in this frame's view
 *   space into one buffer (gfx_msl.c emit_rt_index).
 * - One structure is built over the solid triangles, one over the alpha-tested
 *   ones, and one over both on top.
 * - Casters out of view come from the sun's cache, through the camera they were
 *   drawn with.
 *
 * Rays are traced inline (ray queries) from the scene effects' passes
 * (RT_GLSL). None are traced where the device cannot (g_has_rt).
 */
#define RT_REACH 150.0f /* cached casters further than this are left out */
/* alpha tests' textures a frame (set 1): those past it trace as solid */
#define RT_TEXS 1024
#define RT_TEXS_S "1024"

/*
 * Ray tracing's passes as GLSL ray queries (gfx_rt.hlsl, gfx_metal.m RT_MSL).
 * rt_fx_pipeline puts this inside FX_GLSL's fragment part, with FX_RT and
 * FX_RT_<NAME> defined.
 *
 * Set 0 is the passes' layout (FxU at 0, t0..t6) plus the world:
 * - 10: the structure. Two instances: custom index 0 is the solid triangles
 *   (mask 1), 1 the alpha-tested (mask 2).
 * - 11: the corners, two vec4s each: the point, then the first texture
 *   coordinates and the diffuse alpha.
 * - 12: the corners' smooth normals.
 * - 13: the alpha tests' table. Each entry: its first triangle; its texture in
 *   set 1, stage 0's alpha op << 2, and its arguments << 8 and << 16; its test,
 *   D3DCMPFUNC << 8 | reference | texture factor alpha << 16.
 *
 * Set 1 holds the alpha tests' textures, each with its own sampler. pc.rtp is
 * the solid triangle count, then the alpha test count.
 */
static const char RT_GLSL[] =
	"#ifdef FX_RT\n"
	"layout(set = 0, binding = 10) uniform accelerationStructureEXT world;\n"
	"layout(std430, set = 0, binding = 11) readonly buffer RtTri { vec4 tri[]; };\n"
	"layout(std430, set = 0, binding = 12) readonly buffer RtNrm { vec4 nrm[]; };\n"
	"layout(std430, set = 0, binding = 13) readonly buffer RtTab { uvec4 tab[]; };\n"
	"layout(set = 1, binding = 0) uniform sampler2D texs[" RT_TEXS_S "];\n"
	"vec3 rt_view_dir(vec2 px) { return normalize(view_pos(px, u.hand.x)); }\n"
	"vec3 rt_corner(uint prim, uint k) { return tri[(prim * 3u + k) * 2u].xyz; }\n"
	"vec3 rt_tri_normal(uint prim, vec3 dir) {\n"
	"  vec3 a = rt_corner(prim, 0u), b = rt_corner(prim, 1u), c = rt_corner(prim, 2u);\n"
	"  vec3 n = cross(b - a, c - a);\n"
	"  n = dot(n, n) > 1e-20 ? normalize(n) : -dir;\n"
	"  return dot(n, dir) > 0.0 ? -n : n;\n"
	"}\n"
	"vec3 rt_smooth_normal(uint prim, vec2 bary, vec3 geo) {\n"
	"  vec3 n = nrm[prim * 3u].xyz * (1.0 - bary.x - bary.y) + nrm[prim * 3u + 1u].xyz * bary.x + nrm[prim * 3u + 2u].xyz * bary.y;\n"
	"  if (dot(n, n) < 1e-8) return geo;\n"
	"  n = normalize(n);\n"
	"  return dot(n, geo) < 0.0 ? -n : n;\n"
	"}\n"
	/*
	 * Whether an alpha-tested triangle (prim, of all of them) lets a ray
	 * through at bary
	 */
	"bool rt_alpha_holds(uint prim, vec2 bary) {\n"
	"  uint lo = 0u, hi = pc.rtp.y;\n"
	"  while (hi - lo > 1u) { uint mid = (lo + hi) / 2u; if (tab[mid].x <= prim) lo = mid; else hi = mid; }\n"
	"  uvec4 e = tab[lo];\n"
	"  vec3 uv = tri[prim * 6u + 1u].xyz * (1.0 - bary.x - bary.y) + tri[prim * 6u + 3u].xyz * bary.x + tri[prim * 6u + 5u].xyz * bary.y;\n"
	"  float ta = textureLod(texs[nonuniformEXT(e.y)], uv.xy, 0.0).a;\n"
	"  float tf = float((e.w >> 16) & 255u) / 255.0, ar[2];\n"
	"  for (int i = 0; i < 2; ++i) {\n"
	"    uint x = (e.z >> (8 + 8 * i)) & 255u, w = x & 15u;\n"
	"    float v = w == 2u ? ta : w == 3u ? tf : w <= 1u ? uv.z : 1.0;\n"
	"    ar[i] = (x & 16u) != 0u ? 1.0 - v : v;\n"
	"  }\n"
	"  uint op = (e.z >> 2) & 63u;\n"
	"  float a = op == 1u ? uv.z : op == 2u ? ar[0] : op == 3u ? ar[1] : op == 4u ? ar[0] * ar[1] : op == 5u ? ar[0] * ar[1] * 2.0 :\n"
	"    op == 6u ? ar[0] * ar[1] * 4.0 : op == 7u ? ar[0] + ar[1] : ta;\n"
	"  a = clamp(a, 0.0, 1.0) * 255.0;\n"
	"  float ref = float(e.w & 255u);\n"
	"  switch ((e.w >> 8) & 255u) {\n"
	"  case 1u: return false;\n"
	"  case 2u: return a < ref;\n"
	"  case 3u: return abs(a - ref) < 0.5;\n"
	"  case 4u: return a <= ref;\n"
	"  case 5u: return a > ref;\n"
	"  case 6u: return abs(a - ref) >= 0.5;\n"
	"  case 7u: return a >= ref;\n"
	"  default: return true;\n"
	"  }\n"
	"}\n"
	/*
	 * The nearest hit along a ray, t in [tmin, tmax]. prim is the triangle
	 * (of all of them; -1 none), bary where it was hit.
	 */
	"float rt_trace(vec3 o, vec3 d, float tmin, float tmax, out int prim, out vec2 bary) {\n"
	"  rayQueryEXT q;\n"
	"  rayQueryInitializeEXT(q, world, gl_RayFlagsNoneEXT, 0xFFu, o, tmin, d, tmax);\n"
	"  while (rayQueryProceedEXT(q))\n"
	"    if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&\n"
	"        rt_alpha_holds(pc.rtp.x + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)), rayQueryGetIntersectionBarycentricsEXT(q, false)))\n"
	"      rayQueryConfirmIntersectionEXT(q);\n"
	"  prim = -1, bary = vec2(0.0);\n"
	"  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) return tmax;\n"
	"  prim = rayQueryGetIntersectionPrimitiveIndexEXT(q, true) + (rayQueryGetIntersectionInstanceCustomIndexEXT(q, true) != 0 ? int(pc.rtp.x) : 0);\n"
	"  bary = rayQueryGetIntersectionBarycentricsEXT(q, true);\n"
	"  return rayQueryGetIntersectionTEXT(q, true);\n"
	"}\n"
	/*
	 * The nearest hit among the solid triangles only. Bounce light and
	 * occlusion rays pass through leaves.
	 */
	"float rt_trace_solid(vec3 o, vec3 d, float tmin, float tmax, out int prim) {\n"
	"  rayQueryEXT q;\n"
	"  rayQueryInitializeEXT(q, world, gl_RayFlagsOpaqueEXT, 0x01u, o, tmin, d, tmax);\n"
	"  while (rayQueryProceedEXT(q)) {}\n"
	"  prim = -1;\n"
	"  if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) return tmax;\n"
	"  prim = rayQueryGetIntersectionPrimitiveIndexEXT(q, true);\n"
	"  return rayQueryGetIntersectionTEXT(q, true);\n"
	"}\n"
	"bool rt_blocked(vec3 o, vec3 d, float tmin, float tmax) {\n"
	"  rayQueryEXT q;\n"
	"  rayQueryInitializeEXT(q, world, gl_RayFlagsTerminateOnFirstHitEXT, 0xFFu, o, tmin, d, tmax);\n"
	"  while (rayQueryProceedEXT(q))\n"
	"    if (rayQueryGetIntersectionTypeEXT(q, false) == gl_RayQueryCandidateIntersectionTriangleEXT &&\n"
	"        rt_alpha_holds(pc.rtp.x + uint(rayQueryGetIntersectionPrimitiveIndexEXT(q, false)), rayQueryGetIntersectionBarycentricsEXT(q, false)))\n"
	"      rayQueryConfirmIntersectionEXT(q);\n"
	"  return rayQueryGetIntersectionTypeEXT(q, true) == gl_RayQueryCommittedIntersectionTriangleEXT;\n"
	"}\n"
	"const uint RT_BAYER[16] = uint[16](0u, 8u, 2u, 10u, 12u, 4u, 14u, 6u, 3u, 11u, 1u, 9u, 15u, 7u, 13u, 5u);\n"
	"vec2 rt_pattern(vec2 pos, int i) {\n"
	"  ivec2 cell = ivec2(pos) & 3;\n"
	"  float k = fract((float(RT_BAYER[cell.y * 4 + cell.x]) + 0.5) / 16.0 + u.hist.y + float(i) * 0.6180340);\n"
	"  uint h = (uint(pos.x) * 73856093u) ^ (uint(pos.y) * 19349663u);\n"
	"  float j = fract(float(h & 1023u) / 1024.0 + u.hist.y * 1.3247180 + float(i) * 0.7548777);\n"
	"  return vec2(k, j);\n"
	"}\n"
	"void rt_basis(vec3 N, out vec3 t, out vec3 s) {\n"
	"  t = abs(N.y) < 0.99 ? normalize(cross(N, vec3(0, 1, 0))) : normalize(cross(N, vec3(1, 0, 0)));\n"
	"  s = cross(N, t);\n"
	"}\n"
	"vec3 rt_hemi(vec3 N, float a, float b) {\n"
	"  vec3 t, s;\n"
	"  rt_basis(N, t, s);\n"
	"  float r = sqrt(a), phi = 6.2831853 * b;\n"
	"  return normalize(t * (r * cos(phi)) + s * (r * sin(phi)) + N * sqrt(max(1.0 - a, 0.0)));\n"
	"}\n"
	"vec3 rt_normal_at(vec2 px, vec3 P) {\n"
	"  vec3 r = pos_at(t0, px + vec2(1, 0)) - P, l = P - pos_at(t0, px - vec2(1, 0));\n"
	"  vec3 d = pos_at(t0, px + vec2(0, 1)) - P, t = P - pos_at(t0, px - vec2(0, 1));\n"
	"  vec3 dx = (abs(r.z) < abs(l.z) && dot(r, r) > 0.0) || dot(l, l) == 0.0 ? r : l;\n"
	"  vec3 dy = (abs(d.z) < abs(t.z) && dot(d, d) > 0.0) || dot(t, t) == 0.0 ? d : t;\n"
	"  vec3 nc = cross(dx, dy);\n"
	"  vec3 N = dot(nc, nc) > 1e-24 ? normalize(nc) : -normalize(P);\n"
	"  return dot(N, P) > 0.0 ? -N : N;\n"
	"}\n"
	"#ifdef FX_RT_CLAY\n"
	/* debug=clay (8): the world as the rays see it. Depth at t0. */
	"float rt_sun_seen(vec3 p, vec3 n, vec3 g, vec2 pos, int rays) {\n"
	"  float nl = dot(n, u.sun.xyz);\n"
	"  if (nl <= 0.0) return 0.0;\n"
	"  vec3 t, s;\n"
	"  rt_basis(u.sun.xyz, t, s);\n"
	"  vec3 o = p + g * 0.02 + n * 0.03;\n"
	"  float spread = 0.035, tmin = max(u.smap2.z, 0.05), lit = 0.0;\n"
	"  for (int i = 0; i < rays; ++i) {\n"
	"    vec2 rn = rt_pattern(pos, i + 3);\n"
	"    float rr = sqrt(rn.x) * spread, phi = 6.2831853 * rn.y;\n"
	"    vec3 d = normalize(u.sun.xyz + t * (rr * cos(phi)) + s * (rr * sin(phi)));\n"
	"    lit += rt_blocked(o, d, tmin, 500.0) ? 0.0 : 1.0;\n"
	"  }\n"
	"  return smoothstep(0.0, 0.2, nl) * lit / float(rays);\n"
	"}\n"
	"void main() {\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  float z = view_z(depth_at(t0, px));\n"
	"  float drawn = z != 0.0 ? length(view_pos(px, z)) : 0.0;\n"
	"  vec3 d = rt_view_dir(px);\n"
	"  int prim;\n"
	"  vec2 bary;\n"
	"  float t = rt_trace(vec3(0.0), d, 0.05, 2000.0, prim, bary);\n"
	"  if (prim < 0) { oc = drawn > 0.0 ? vec4(0.1, 0.2, 0.9, 1) : vec4(0.35, 0.45, 0.6, 1); return; }\n"
	"  vec3 g = rt_tri_normal(uint(prim), d), n = rt_smooth_normal(uint(prim), bary, g), p = d * t;\n"
	"  float sky = 0.25 + 0.15 * dot(n, u.up.xyz);\n"
	"  float lit = sky + (u.sun.w > 0.0 ? 0.7 * clamp(dot(n, u.sun.xyz), 0.0, 1.0) * rt_sun_seen(p, n, g, gl_FragCoord.xy, 8) : 0.0);\n"
	"  vec3 c = vec3(lit);\n"
	"  if (drawn <= 0.0) c *= vec3(1.0, 0.85, 0.2);\n"
	"  else if (abs(t - drawn) > max(0.05 * drawn, 0.3)) c *= t < drawn ? vec3(1.0, 0.3, 0.3) : vec3(0.3, 0.4, 1.0);\n"
	"  oc = vec4(c, 1);\n"
	"}\n"
	"#endif\n"
	"#ifdef FX_RT_GI\n"
	/*
	 * Bounce light, traced. t0 depth, t1 the scene as drawn, t2 occlusion
	 * and sun (z), t3 and t4 the bounce map's depth and color.
	 */
	"vec3 rt_radiance(vec3 Q) {\n"
	"  float qd = Q.z * u.hand.x;\n"
	"  if (qd > 0.05) {\n"
	"    vec2 ndc = vec2(Q.x * u.proj.x + Q.z * u.proj.z, Q.y * u.proj.y + Q.z * u.proj.w) / qd;\n"
	"    vec2 q = u.vp.xy + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * u.vp.zw;\n"
	"    if (all(greaterThanEqual(q, u.vp.xy)) && all(lessThan(q, u.vp.xy + u.vp.zw - 1.0))) {\n"
	"      float sd = view_z(depth_at(t0, q + 0.5)) * u.hand.x;\n"
	"      if (sd > 0.0 && abs(sd - qd) < 0.03 * qd + 0.1) {\n"
	"        vec3 c = texelFetch(t1, ivec2(q + 0.5), 0).rgb;\n"
	"        float sun = textureLod(t2, (q - u.vp.xy) / u.vp.zw, 0.0).z;\n"
	"        return c * mix(1.0, sun, u.smap.x);\n"
	"      }\n"
	"    }\n"
	"  }\n"
	"  if (u.gi.x > 0.0) {\n"
	"    vec4 lc = u.gimat * vec4(Q, 1.0);\n"
	"    if (all(lessThan(abs(lc.xy), vec2(0.98))) && lc.z < 1.0) {\n"
	"      vec2 uv = vec2(lc.x * 0.5 + 0.5, 0.5 - lc.y * 0.5);\n"
	"      float z = texelFetch(t3, ivec2(uv * vec2(textureSize(t3, 0))), 0).r;\n"
	"      if (lc.z - z < 0.002) return textureLod(t4, uv, 0.0).rgb;\n"
	"    }\n"
	"  }\n"
	"  return vec3(0.0);\n"
	"}\n"
	"void main() {\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  vec3 P = pos_at(t0, px);\n"
	"  float dist = P.z * u.hand.x;\n"
	"  if (dist <= 0.0) { oc = vec4(0.0); return; }\n"
	"  float fade = 1.0 - smoothstep(0.7 * u.gip.w, u.gip.w, dist);\n"
	"  if (fade <= 0.0) { oc = vec4(0.0, 0.0, 0.0, dist); return; }\n"
	"  vec3 N = rt_normal_at(px, P);\n"
	"  vec3 o = P + N * (0.02 + 0.002 * dist);\n"
	"  int NS = max(int(u.gip.z), 1);\n"
	"  vec3 sum = vec3(0.0);\n"
	"  for (int i = 0; i < NS; ++i) {\n"
	"    vec2 rn = rt_pattern(gl_FragCoord.xy, i);\n"
	"    vec3 d = rt_hemi(N, rn.x, rn.y);\n"
	"    int prim;\n"
	"    float t = rt_trace_solid(o, d, 0.0, u.gi.z, prim);\n"
	"    if (prim < 0) continue;\n"
	"    vec3 Q = o + d * t, nq = rt_tri_normal(uint(prim), d);\n"
	"    sum += rt_radiance(Q + nq * 0.02);\n"
	"  }\n"
	"  oc = vec4(sum * (u.gi.x * fade / float(NS)), dist);\n"
	"}\n"
	"#endif\n"
	"#ifdef FX_RT_AO\n"
	/* Occlusion, traced: fx_ao's result (t0) with x traced. Depth at t1. */
	"void main() {\n"
	"  vec4 c = texelFetch(t0, ivec2(gl_FragCoord.xy), 0);\n"
	"  if (c.y <= 0.0) { oc = c; return; }\n"
	"  vec2 px = floor(u.vp.xy + vuv * u.vp.zw) + 0.5;\n"
	"  vec3 P = pos_at(t1, px);\n"
	"  vec3 r = pos_at(t1, px + vec2(1, 0)) - P, l = P - pos_at(t1, px - vec2(1, 0));\n"
	"  vec3 d = pos_at(t1, px + vec2(0, 1)) - P, t = P - pos_at(t1, px - vec2(0, 1));\n"
	"  vec3 dx = (abs(r.z) < abs(l.z) && dot(r, r) > 0.0) || dot(l, l) == 0.0 ? r : l;\n"
	"  vec3 dy = (abs(d.z) < abs(t.z) && dot(d, d) > 0.0) || dot(t, t) == 0.0 ? d : t;\n"
	"  vec3 nc = cross(dx, dy);\n"
	"  vec3 N = dot(nc, nc) > 1e-24 ? normalize(nc) : -normalize(P);\n"
	"  if (dot(N, P) > 0.0) N = -N;\n"
	"  vec3 o = P + N * (0.01 + 0.002 * c.y);\n"
	"  float R = u.ao.x, occl = 0.0;\n"
	"  const int NS = 6;\n"
	"  for (int i = 0; i < NS; ++i) {\n"
	"    vec2 rn = rt_pattern(gl_FragCoord.xy, i + 7);\n"
	"    vec3 dd = rt_hemi(N, rn.x, rn.y);\n"
	"    int prim;\n"
	"    float th = rt_trace_solid(o, dd, 0.0, R, prim);\n"
	"    if (prim >= 0) { float f = 1.0 - th / R; occl += f * f; }\n"
	"  }\n"
	"  c.x = clamp(1.0 - occl / float(NS), 0.0, 1.0);\n"
	"  oc = c;\n"
	"}\n"
	"#endif\n"
	"#endif\n"
	"#ifdef FX_RT_GIBLUR\n"
	/*
	 * Bounce light smoothed: a 5x5 at step pc.dir, weighted by how close
	 * each distance is. Needs no world.
	 */
	"void main() {\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = textureSize(t0, 0) - 1;\n"
	"  vec4 c = texelFetch(t0, p, 0);\n"
	"  if (c.a <= 0.0) { oc = c; return; }\n"
	"  const float K[3] = float[3](0.375, 0.25, 0.0625);\n"
	"  vec3 s = vec3(0.0);\n"
	"  float sw = 0.0;\n"
	"  for (int y = -2; y <= 2; ++y)\n"
	"    for (int x = -2; x <= 2; ++x) {\n"
	"      vec4 t = texelFetch(t0, clamp(p + ivec2(x, y) * pc.dir, ivec2(0), hi), 0);\n"
	"      float k = K[abs(x)] * K[abs(y)] * (t.a > 0.0 ? clamp(1.0 - abs(t.a - c.a) / (0.04 * c.a), 0.0, 1.0) : 0.0);\n"
	"      s += t.rgb * k, sw += k;\n"
	"    }\n"
	"  oc = vec4(sw > 0.0 ? s / sw : c.rgb, c.a);\n"
	"}\n"
	"#endif\n";

/*
 * The world's smooth normals, in compute (gfx_rt.hlsl rt_nclear, rt_nsum,
 * rt_nresolve). Corners that share a place (to 1/256 of a unit) are found
 * through a hash table. Each place sums its faces' normals in 1/4096ths. Each
 * corner takes its place's average, unless that turns more than 60 degrees from
 * its own face.
 *
 * Pushed bindings: 0 the table (four words a slot: tag, then the sum), 1 the
 * corners, 2 the normals. NC push constants: triangle count, table mask (slots
 * - 1), corner count. RT_NCLEAR, RT_NSUM or RT_NRESOLVE picks the pass.
 */
static const char RT_NORMALS_GLSL[] =
	"layout(local_size_x = 256) in;\n"
	"layout(push_constant) uniform NC { uint tris, mask, verts, pad; } n;\n"
	"layout(std430, set = 0, binding = 0) buffer Table { uint table[]; };\n"
	"layout(std430, set = 0, binding = 1) readonly buffer Tri { vec4 tri[]; };\n"
	"layout(std430, set = 0, binding = 2) writeonly buffer Nrm { vec4 nrm[]; };\n"
	"uvec3 rt_key(vec3 p) { return uvec3(ivec3(floor(p * 256.0 + 0.5))); }\n"
	"uint rt_hash(uvec3 k) { return (k.x * 73856093u) ^ (k.y * 19349663u) ^ (k.z * 83492791u); }\n"
	"uint rt_tag(uvec3 k) { return ((k.x * 2654435761u) ^ (k.y * 2246822519u) ^ (k.z * 3266489917u)) | 1u; }\n"
	"uint rt_slot(vec3 p, bool make) {\n"
	"  uvec3 k = rt_key(p);\n"
	"  uint h = rt_hash(k) & n.mask, tag = rt_tag(k);\n"
	"  for (uint i = 0u; i < 64u; ++i) {\n"
	"    uint slot = (h + i) & n.mask;\n"
	"    uint was = make ? atomicCompSwap(table[slot * 4u], 0u, tag) : table[slot * 4u];\n"
	"    if (was == tag || (make && was == 0u)) return slot;\n"
	"    if (!make && was == 0u) break;\n"
	"  }\n"
	"  return n.mask + 1u;\n"
	"}\n"
	"vec3 rt_corner(uint t, uint k) { return tri[(t * 3u + k) * 2u].xyz; }\n"
	"void main() {\n"
	"  uint id = gl_GlobalInvocationID.x;\n"
	"#if defined(RT_NCLEAR)\n"
	"  if (id <= n.mask) table[id * 4u] = table[id * 4u + 1u] = table[id * 4u + 2u] = table[id * 4u + 3u] = 0u;\n"
	"#elif defined(RT_NSUM)\n"
	"  if (id >= n.tris) return;\n"
	"  vec3 v[3] = vec3[3](rt_corner(id, 0u), rt_corner(id, 1u), rt_corner(id, 2u));\n"
	"  vec3 f = cross(v[1] - v[0], v[2] - v[0]);\n"
	"  if (!(dot(f, f) > 1e-14)) return;\n"
	"  ivec3 q = ivec3(normalize(f) * 4096.0);\n"
	"  for (int k = 0; k < 3; ++k) {\n"
	"    uint slot = rt_slot(v[k], true);\n"
	"    if (slot > n.mask) continue;\n"
	"    atomicAdd(table[slot * 4u + 1u], uint(q.x));\n"
	"    atomicAdd(table[slot * 4u + 2u], uint(q.y));\n"
	"    atomicAdd(table[slot * 4u + 3u], uint(q.z));\n"
	"  }\n"
	"#else\n"
	"  if (id >= n.verts) return;\n"
	"  uint t0 = id - id % 3u;\n"
	"  vec3 a = tri[t0 * 2u].xyz, b = tri[(t0 + 1u) * 2u].xyz, c = tri[(t0 + 2u) * 2u].xyz;\n"
	"  vec3 f = cross(b - a, c - a);\n"
	"  if (!(dot(f, f) > 1e-14)) { nrm[id] = vec4(0.0); return; }\n"
	"  f = normalize(f);\n"
	"  vec3 nn = f;\n"
	"  uint slot = rt_slot(tri[id * 2u].xyz, false);\n"
	"  if (slot <= n.mask) {\n"
	"    vec3 sum = vec3(ivec3(int(table[slot * 4u + 1u]), int(table[slot * 4u + 2u]), int(table[slot * 4u + 3u])));\n"
	"    if (dot(sum, sum) > 1.0) { sum = normalize(sum); nn = dot(sum, f) > 0.5 ? sum : f; }\n"
	"  }\n"
	"  nrm[id] = vec4(nn, 0.0);\n"
	"#endif\n"
	"}\n";

typedef struct RtBuf {
	VkBuffer b;
	VmaAllocation m;
	VkDeviceSize size;
	VkDeviceAddress addr;
	void *p; /* host-visible ones' */
} RtBuf;

static struct {
	int tried, ok;
	VkPipeline gi, ao, giblur, clay;
	VkFormat clay_fmt;
	VkPipeline nclear, nsum, nresolve;
	VkDescriptorSetLayout dsl, tex_dsl, cdsl;
	VkPipelineLayout layout, clayout;
	VkDescriptorPool
		pool[FRAMES]; /* the alpha tests' textures' sets, a frame's */
	uint64_t pool_serial[FRAMES];
	VkDescriptorSet texset; /* this frame's */
	RtBuf tri, nrm, table, scratch, tlas_buf, blas_buf[2], inst[FRAMES],
		tab[FRAMES];
	VkAccelerationStructureKHR tlas,
		blas[2]; /* (blas[1]: the alpha-tested) */
	uint32_t rtp[4]; /* RT_GLSL pc.rtp: solid triangles, alpha tests */
	uint32_t verts;
	VkDeviceSize scratch_align;
	/*
	 * Profile: casters captured, from the cache, skipped (no pipeline yet),
	 * triangles
	 */
	uint32_t st_live, st_cached, st_skipped, st_frames;
	uint64_t st_tris;
} g_ray;

/* One of RT_GLSL's passes (FX_RT_<name>) into fmt */
static VkPipeline rt_fx_pipeline(const char *name, VkFormat fmt)
{
	size_t fl = strlen(FX_GLSL), rl = strlen(RT_GLSL), n = fl + rl + 256;
	char *src = (char *)malloc(n);
	/*
	 * RT_GLSL goes inside FX_GLSL's fragment part, before its last #endif.
	 */
	int at = (int)(fl - strlen("#endif\n"));
	snprintf(
		src, n,
		"#extension GL_EXT_ray_query : require\n#extension GL_EXT_nonuniform_qualifier : require\n"
		"#define FX_RT\n#define FX_RT_%s\n%.*s%s#endif\n",
		name, at, FX_GLSL, RT_GLSL);
	VkShaderModule fs = compile_glsl(src, 1);
	free(src);
	VkPipeline p = VK_NULL_HANDLE;
	if (fs && g_fx.vs) {
		VkPipelineColorBlendAttachmentState b = { 0 };
		b.colorWriteMask = 0xF;
		static const VkDynamicState dyn[] = {
			VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR
		};
		p = make_pipeline(g_fx.vs, fs, g_ray.layout, &b, fmt,
				  VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
				  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
				  VK_POLYGON_MODE_FILL, dyn, 2, 0);
	}
	if (fs)
		vkDestroyShaderModule(g_dev, fs, NULL);
	if (!p)
		fprintf(stderr, "[recomp] gfx: ray tracing pass %s failed\n",
			name);
	return p;
}

static VkPipeline rt_compute(const char *pass)
{
	char d[64];
	snprintf(d, sizeof d, "#define %s\n", pass);
	return compute_pipeline(d, RT_NORMALS_GLSL, g_ray.clayout);
}

/* Whether rays can be traced here. Asks once, after fx_init. */
static int rt_init(void)
{
	if (g_ray.tried)
		return g_ray.ok;
	g_ray.tried = 1;
	if (!g_has_rt || !fx_init()) {
		fprintf(stderr,
			"[recomp] gfx: ray tracing: not on this device\n");
		return 0;
	}
	VkPhysicalDeviceAccelerationStructurePropertiesKHR asp = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR
	};
	VkPhysicalDeviceProperties2 p2 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2
	};
	p2.pNext = &asp;
	vkGetPhysicalDeviceProperties2(g_phys, &p2);
	g_ray.scratch_align =
		asp.minAccelerationStructureScratchOffsetAlignment ?
			asp.minAccelerationStructureScratchOffsetAlignment :
			256;
	/*
	 * The passes' bindings: FX_GLSL's ten (fx_init) and the world (10-13),
	 * pushed. The textures are set 1.
	 */
	VkDescriptorSetLayoutBinding b[14];
	b[0] = (VkDescriptorSetLayoutBinding){
		0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	for (uint32_t i = 1; i < 10; ++i)
		b[i] = (VkDescriptorSetLayoutBinding){
			i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
			VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
	b[10] = (VkDescriptorSetLayoutBinding){
		10, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	for (uint32_t i = 11; i < 14; ++i)
		b[i] = (VkDescriptorSetLayoutBinding){
			i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
			VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
	VkDescriptorSetLayoutCreateInfo dl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};
	dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	dl.bindingCount = 14;
	dl.pBindings = b;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_ray.dsl));
	VkDescriptorSetLayoutBinding tb = {
		0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RT_TEXS,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	VkDescriptorBindingFlags tf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
	VkDescriptorSetLayoutBindingFlagsCreateInfo tfi = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO
	};
	tfi.bindingCount = 1, tfi.pBindingFlags = &tf;
	VkDescriptorSetLayoutCreateInfo tl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};
	tl.pNext = &tfi;
	tl.bindingCount = 1, tl.pBindings = &tb;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &tl, NULL, &g_ray.tex_dsl));
	VkDescriptorSetLayout sets[2] = { g_ray.dsl, g_ray.tex_dsl };
	VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
	VkPipelineLayoutCreateInfo pl = {
		VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
	};
	pl.setLayoutCount = 2, pl.pSetLayouts = sets;
	pl.pushConstantRangeCount = 1, pl.pPushConstantRanges = &pcr;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &g_ray.layout));
	for (int i = 0; i < FRAMES; ++i) {
		VkDescriptorPoolSize ps = {
			VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RT_TEXS * 4
		};
		VkDescriptorPoolCreateInfo pi = {
			VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO
		};
		pi.maxSets = 4, pi.poolSizeCount = 1, pi.pPoolSizes = &ps;
		VK_CHECK(vkCreateDescriptorPool(g_dev, &pi, NULL,
						&g_ray.pool[i]));
	}
	/*
	 * The normals' compute passes: three pushed storage buffers, NC as push
	 * constants
	 */
	VkDescriptorSetLayoutBinding cb[3];
	for (uint32_t i = 0; i < 3; ++i)
		cb[i] = (VkDescriptorSetLayoutBinding){
			i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
			VK_SHADER_STAGE_COMPUTE_BIT, NULL
		};
	dl.bindingCount = 3, dl.pBindings = cb;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_ray.cdsl));
	VkPushConstantRange cpr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 };
	pl.setLayoutCount = 1, pl.pSetLayouts = &g_ray.cdsl;
	pl.pPushConstantRanges = &cpr;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &g_ray.clayout));
	const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
	g_ray.gi = rt_fx_pipeline("GI", F16);
	g_ray.ao = rt_fx_pipeline("AO", F16);
	g_ray.giblur = rt_fx_pipeline("GIBLUR", F16);
	g_ray.nclear = rt_compute("RT_NCLEAR");
	g_ray.nsum = rt_compute("RT_NSUM");
	g_ray.nresolve = rt_compute("RT_NRESOLVE");
	g_ray.ok = g_ray.gi && g_ray.ao && g_ray.giblur && g_ray.nclear &&
		   g_ray.nsum && g_ray.nresolve;
	fprintf(stderr,
		g_ray.ok ? "[recomp] gfx: ray tracing ready\n" :
			   "[recomp] gfx: ray tracing: its pipelines failed\n");
	return g_ray.ok;
}

int gfx_rt_supported(void)
{
	return rt_init();
}

/*
 * The soft shadows' disc (sun and moon in SHADOW_GLSL, lamps in LAMP_GLSL):
 * sixteen points on a Vogel spiral, n of them turned by r. sh_turn is a turn
 * hashed from the place, so neighboring pixels' taps differ.
 */
#define SHDISC_GLSL                                                                                                                     \
	"#ifdef GFX_FS\n"                                                                                                               \
	"vec2 sh_turn(vec3 p) {\n"                                                                                                      \
	"  float a = 6.2831853 * fract(52.9829189 * fract(dot(floor(p * 40.0), vec3(0.06711056, 0.00583715, 0.1234567))));\n"           \
	"  return vec2(cos(a), sin(a));\n"                                                                                              \
	"}\n"                                                                                                                           \
	"const vec2 sh_disc[16] = vec2[16](vec2(0.1768, 0.0000), vec2(-0.2258, 0.2068), vec2(0.0346, -0.3938), vec2(0.2846, 0.3712),\n" \
	"  vec2(-0.5222, -0.0924), vec2(0.4947, -0.3147), vec2(-0.1655, 0.6155), vec2(-0.3156, -0.6076),\n"                             \
	"  vec2(0.6846, 0.2500), vec2(-0.7123, 0.2940), vec2(0.3434, -0.7337), vec2(0.2537, 0.8089),\n"                                 \
	"  vec2(-0.7647, -0.4432), vec2(0.8971, -0.1972), vec2(-0.5475, 0.7788), vec2(-0.1265, -0.9761));\n"                            \
	"vec2 sh_vogel(int i, int n, vec2 r) {\n"                                                                                       \
	"  vec2 q = sh_disc[i * (16 / n) + (16 / n - 1)];\n"                                                                            \
	"  return vec2(q.x * r.x - q.y * r.y, q.x * r.y + q.y * r.x);\n"                                                                \
	"}\n"                                                                                                                           \
	"#endif\n"

/*
 * --- scene renderer sun and moon shadows, receiver side (SHADOW_MSL) ---
 *
 * SH is ShU: the cascades' matrices and ranges, the characters' layers (last
 * frame's), the light, the camera and the filters. The maps are depth arrays
 * with one cascade per layer. They are compared through cs (LESS_OR_EQUAL,
 * linear) and gathered through ps (nearest). Their rows run down from the map's
 * +y, as the casters' viewport draws them.
 */
#define SHADOW_GLSL                                                                                                                                                      \
	"layout(std140, set = 0, binding = 6) uniform SHB { mat4 m[4]; vec4 cas[4]; vec4 cbox[4]; vec4 dir; vec4 cam; vec4 info;\n"                                      \
	"  mat4 cm[4]; vec4 ctx; vec4 pk; vec4 sdir; } S;\n"                                                                                                             \
	"#ifdef GFX_FS\n"                                                                                                                                                \
	"layout(set = 0, binding = 7) uniform texture2DArray zm;\n"                                                                                                      \
	"layout(set = 0, binding = 8) uniform texture2DArray cm;\n"                                                                                                      \
	"layout(set = 0, binding = 9) uniform texture2DArray ct;\n"                                                                                                      \
	"layout(set = 0, binding = 10) uniform samplerShadow cs;\n"                                                                                                      \
	"layout(set = 0, binding = 11) uniform sampler ps;\n"                                                                                                            \
	"float sh_cmp(texture2DArray t, vec2 uv, uint l, float z) { return texture(sampler2DArrayShadow(t, cs), vec4(uv, float(l), z)); }\n"                             \
	"#if W_SHADOW_SOFT >= 1\n"                                                                                                                                       \
	"float sh_pcf(texture2DArray t, vec2 uv, uint c, float z, float tx) {\n"                                                                                         \
	"  if (c >= 2u) return sh_cmp(t, uv, c, z);\n" /* far: the hardware's 2x2 alone */                                                                               \
	"  return 0.25 * (sh_cmp(t, uv + vec2(-0.5, -0.5) * tx, c, z) + sh_cmp(t, uv + vec2(0.5, -0.5) * tx, c, z) +\n"                                                  \
	"                 sh_cmp(t, uv + vec2(-0.5, 0.5) * tx, c, z) + sh_cmp(t, uv + vec2(0.5, 0.5) * tx, c, z));\n"                                                    \
	"}\n" /* the characters' layers: nine of the hardware's 2x2 compares a texel apart (a 4x4 footprint, smooth edges) */                                            \
	"float sh_cpcf(texture2DArray t, vec2 uv, uint l, float z, float tx) {\n"                                                                                        \
	"  float v = 0.0;\n"                                                                                                                                             \
	"  for (int y = -1; y <= 1; ++y)\n"                                                                                                                              \
	"    for (int x = -1; x <= 1; ++x) v += sh_cmp(t, uv + vec2(x, y) * tx, l, z);\n"                                                                                \
	"  return v * (1.0 / 9.0);\n"                                                                                                                                    \
	"}\n"                                                                                                                                                            \
	"#endif\n"                                                                                                                                                       \
	"#if W_SHADOW_SOFT >= 2\n" /* contact-hardening soft shadows (shadow_softness), as gfx_metal.m's sh_pcss */                                                      \
	"float sh_pcss(texture2DArray t, mat4 M, uint l, vec2 uv, float z, float tx, float tl, int nb, int nf, vec2 rot, float nl) {\n"                                  \
	"  float wpt = 2.0 * tx / length(vec3(M[0][0], M[1][0], M[2][0]));\n"                                                                                            \
	"  float wpd = 1.0 / length(vec3(M[0][2], M[1][2], M[2][2]));\n"                                                                                                 \
	"  float rs = clamp(tl * 6.0 / wpt, 1.0, 12.0);\n"                                                                                                               \
	"  float sl = sqrt(1.0 - nl * nl) / max(nl, 0.2), zs = z - min(rs * wpt * sl, 1.0) / wpd;\n"                                                                     \
	"  float sum = 0.0, n = 0.0;\n"                                                                                                                                  \
	"  for (int i = 0; i < nb; ++i) {\n"                                                                                                                             \
	"    vec4 d = textureGather(sampler2DArray(t, ps), vec3(uv + sh_vogel(i, 4, rot) * (rs * tx), float(l)));\n"                                                     \
	"    vec4 b = vec4(lessThan(d, vec4(zs)));\n"                                                                                                                    \
	"    sum += dot(d, b), n += b.x + b.y + b.z + b.w;\n"                                                                                                            \
	"  }\n"                                                                                                                                                          \
	"  if (n == 0.0) return 1.0;\n"                                                                                                                                  \
	"  float pen = clamp((z - sum / n) * wpd * tl / wpt, 0.5, 12.0);\n"                                                                                              \
	"  float zb = z - min(pen * wpt * sl, 0.5) / wpd;\n"                                                                                                             \
	"  if (n == 4.0 * float(nb) && pen < 1.5) return sh_cmp(t, uv, l, zb);\n"                                                                                        \
	"  float v = 0.0;\n"                                                                                                                                             \
	"  for (int i = 0; i < nf; ++i) v += sh_cmp(t, uv + sh_vogel(i, nf, rot) * (pen * tx), l, zb);\n"                                                                \
	"  return v / float(nf);\n"                                                                                                                                      \
	"}\n"                                                                                                                                                            \
	"#endif\n"                                                                                                                                                       \
	"#if W_SHADOW_CHARS\n"                                                                                                                                           \
	"float sh_char(uint c, vec3 wp, vec3 n, float nl, bool soft) {\n"                                                                                                \
	"  float off = 1.0 + 4.0 * sqrt(1.0 - nl * nl);\n"                                                                                                               \
	"  float t = S.ctx.x;\n" /* the fitted layer, when there is one and the point is in it */                                                                        \
	"  if (t > 0.0) {\n"                                                                                                                                             \
	"    vec4 h = S.cm[0] * vec4(wp + n * (t * off) + S.sdir.xyz * t, 1.0);\n"                                                                                       \
	"    vec2 u0 = vec2(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5);\n"                                                                                                        \
	"    if (all(lessThan(abs(h.xy), vec2(0.995))))\n"                                                                                                               \
	"#if W_SHADOW_SOFT == 0\n"                                                                                                                                       \
	"      return sh_cmp(ct, u0, 0u, h.z);\n"                                                                                                                        \
	"#elif W_SHADOW_SOFT == 1\n"                                                                                                                                     \
	"      return sh_cpcf(ct, u0, 0u, h.z, S.ctx.y * (soft ? max(S.ctx.z, 1.0) : 1.0));\n"                                                                           \
	"#else\n"                                                                                                                                                        \
	"      return soft && S.pk.x > 0.0 ? sh_pcss(ct, S.cm[0], 0u, u0, h.z, S.ctx.y, S.pk.x, max(int(S.pk.y) / 2, 1), int(S.pk.z) / 2, sh_turn(wp), nl)\n"            \
	"                                  : sh_cpcf(ct, u0, 0u, h.z, S.ctx.y * (soft ? max(S.ctx.z, 1.0) : 1.0));\n"                                                    \
	"#endif\n"                                                                                                                                                       \
	"  }\n"                                                                                                                                                          \
	"  if (c >= uint(S.info.y)) return 1.0;\n" /* the cascade's characters' layer, half size, only round them */                                                     \
	"  t = 2.0 * S.cas[c].y;\n"                                                                                                                                      \
	"  vec4 h = S.cm[1u + c] * vec4(wp + n * (t * off) + S.sdir.xyz * t, 1.0);\n"                                                                                    \
	"  vec4 b = S.cbox[c];\n"                                                                                                                                        \
	"  if (any(greaterThan(abs(h.xy), vec2(0.995))) || any(lessThan(h.xy, b.xy)) || any(greaterThan(h.xy, b.zw))) return 1.0;\n"                                     \
	"  vec2 u1 = vec2(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5);\n"                                                                                                          \
	"#if W_SHADOW_SOFT == 0\n"                                                                                                                                       \
	"  return sh_cmp(cm, u1, c, h.z);\n"                                                                                                                             \
	"#elif W_SHADOW_SOFT == 1\n"                                                                                                                                     \
	"  return sh_cpcf(cm, u1, c, h.z, 2.0 * S.info.w * (soft ? max(S.ctx.z, 1.0) : 1.0));\n"                                                                         \
	"#else\n"                                                                                                                                                        \
	"  if (soft && S.pk.x > 0.0) return sh_pcss(cm, S.cm[1u + c], c, u1, h.z, 2.0 * S.info.w, S.pk.x, max(int(S.pk.y) / 2, 1), int(S.pk.z) / 2, sh_turn(wp), nl);\n" \
	"  return sh_cpcf(cm, u1, c, h.z, 2.0 * S.info.w * (soft ? max(S.ctx.z, 1.0) : 1.0));\n"                                                                         \
	"#endif\n"                                                                                                                                                       \
	"}\n"                                                                                                                                                            \
	"#endif\n"                                                                                                                                                       \
	"float sh_at(uint c, vec3 wp, vec3 n, bool soft) {\n"                                                                                                            \
	"  float nl = sat(dot(n, S.sdir.xyz)), t = S.cas[c].y;\n" /* more the more the surface turns from it */                                                          \
	"  vec4 h = S.m[c] * vec4(wp + n * (t * (1.0 + 4.0 * sqrt(1.0 - nl * nl))) + S.sdir.xyz * t, 1.0);\n"                                                            \
	"  if (abs(h.x) > 0.995 || abs(h.y) > 0.995) return -1.0;\n"                                                                                                     \
	"  vec2 uv = vec2(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5);\n"                                                                                                          \
	"  float v;\n"                                                                                                                                                   \
	"#if W_SHADOW_SOFT == 0\n"                                                                                                                                       \
	"  v = sh_cmp(zm, uv, c, h.z);\n"                                                                                                                                \
	"#elif W_SHADOW_SOFT == 1\n"                                                                                                                                     \
	"  v = soft && S.ctx.z > 1.01 && c < 2u ? sh_cpcf(zm, uv, c, h.z, S.info.w * S.ctx.z) : sh_pcf(zm, uv, c, h.z, S.info.w);\n"                                     \
	"#else\n"                                                                                                                                                        \
	"  if (soft && S.pk.x > 0.0) {\n" /* soft: all the taps in the nearest cascade, half in the next, a quarter beyond */                                            \
	"    int k = c == 0u ? 1 : c == 1u ? 2 : 4;\n"                                                                                                                   \
	"    v = sh_pcss(zm, S.m[c], c, uv, h.z, S.info.w, S.pk.x, max(int(S.pk.y) / k, 1), max(int(S.pk.z) / k, 4), sh_turn(wp), nl);\n"                                \
	"  } else\n"                                                                                                                                                     \
	"    v = soft && S.ctx.z > 1.01 && c < 2u ? sh_cpcf(zm, uv, c, h.z, S.info.w * S.ctx.z) : sh_pcf(zm, uv, c, h.z, S.info.w);\n" /* the moon's wider */            \
	"#endif\n"                                                                                                                                                       \
	"  if (nl < 0.15 && abs(n.y) < 0.5) {\n" /* a wall edge-on to the light, as gfx_metal.m's */                                                                     \
	"    vec2 e = vec2(2.0 * S.info.w, -2.0 * S.info.w);\n"                                                                                                          \
	"    float w = 0.25 * (sh_cmp(zm, uv + e.xx, c, h.z) + sh_cmp(zm, uv + e.xy, c, h.z) +\n"                                                                        \
	"                      sh_cmp(zm, uv + e.yx, c, h.z) + sh_cmp(zm, uv + e.yy, c, h.z));\n"                                                                        \
	"    v = mix(v, 1.0, (1.0 - nl / 0.15) * (1.0 - abs(2.0 * w - 1.0)));\n"                                                                                         \
	"  }\n"                                                                                                                                                          \
	"#if W_SHADOW_CHARS\n"                                                                                                                                           \
	"  if (v > 0.0 && S.info.y > 0.0) v = min(v, sh_char(c, wp, n, nl, soft));\n"                                                                                    \
	"#endif\n"                                                                                                                                                       \
	"  return v;\n"                                                                                                                                                  \
	"}\n"                                                                                                                                                            \
	"float shadow(vec3 wp, vec3 n, bool soft) {\n" /* soft: PCSS (the zone); a character's own the fixed filter */                                                   \
	"  float d = length(wp - S.cam.xyz);\n"                                                                                                                          \
	"  uint nc = uint(S.info.x);\n"                                                                                                                                  \
	"  for (uint c = 0u; c < nc; ++c) {\n"                                                                                                                           \
	"    if (S.cas[c].w == 0.0 || d > S.cas[c].x) continue;\n"                                                                                                       \
	"    float v = sh_at(c, wp, n, soft);\n"                                                                                                                         \
	"    if (v < 0.0) continue;\n"                                                                                                                                   \
	"    float r = S.cas[c].x, f = sat((d - 0.9 * r) / (0.1 * r));\n"                                                                                                \
	"    if (f > 0.0) {\n"                                                                                                                                           \
	"      float w = c + 1u < nc && S.cas[c + 1u].w != 0.0 ? sh_at(c + 1u, wp, n, soft) : 1.0;\n"                                                                    \
	"      v = mix(v, w < 0.0 ? 1.0 : w, f);\n"                                                                                                                      \
	"    }\n"                                                                                                                                                        \
	"    return mix(1.0, v, S.info.z);\n"                                                                                                                            \
	"  }\n"                                                                                                                                                          \
	"  return 1.0;\n"                                                                                                                                                \
	"}\n"                                                                                                                                                            \
	"#endif\n"

/*
 * A character's vertex in the game's skinned space (CHARS_GLSL, CAST_GLSL): two
 * bones, or their mirror bones mirrored. GfxCharVertex is 18 words.
 */
#define SKIN_GLSL                                                                                                      \
	"layout(std430, set = 0, binding = 3) readonly buffer VB { uint vb[]; };\n"                                    \
	"layout(std430, set = 0, binding = 5) readonly buffer UB { vec2 uvs[]; };\n"                                   \
	"const vec3 SIGN[4] = vec3[4](vec3(1.0), vec3(-1.0, 1.0, 1.0), vec3(1.0, -1.0, 1.0), vec3(1.0, 1.0, -1.0));\n" \
	"vec4 word4(uint b) { return uintBitsToFloat(uvec4(vb[b], vb[b + 1u], vb[b + 2u], vb[b + 3u])); }\n"           \
	"vec3 skin(out vec3 n) {\n"                                                                                    \
	"  uint b = uint(gl_VertexIndex) * 18u;\n"                                                                     \
	"  vec4 va = word4(b), vb4 = word4(b + 4u);\n"                                                                 \
	"  vec3 na = word4(b + 8u).xyz, nb = word4(b + 12u).xyz;\n"                                                    \
	"  uint bones = vb[b + 16u], mir = vb[b + 17u];\n"                                                             \
	"  uint ba = bones & 0xffu, bb = (bones >> 8) & 0xffu;\n"                                                      \
	"  if ((D.mirror != 0u) != (gl_InstanceIndex != 0)) {\n"                                                       \
	"    ba = (bones >> 16) & 0xffu, bb = bones >> 24;\n"                                                          \
	"    vec3 sa = SIGN[mir & 3u], sb = SIGN[(mir >> 2) & 3u];\n"                                                  \
	"    va.xyz *= sa; vb4.xyz *= sb; na *= sa; nb *= sb;\n"                                                       \
	"  }\n"                                                                                                        \
	"  mat4 MA = P[D.palette + ba], MB = P[D.palette + bb];\n"                                                     \
	"  n = (MA * vec4(na, 0.0)).xyz + (MB * vec4(nb, 0.0)).xyz;\n"                                                 \
	"  return (MA * va + MB * vb4).xyz;\n"                                                                         \
	"}\n"

/*
 * The scene renderer's occlusion, shading side (gfx_ao_msl.h's AO_MSL; it is
 * made by SAO_GLSL).
 *
 * AU holds the last result's view and projection (pvp); its viewport size and
 * the share of the texture it fills (vp); and in k the zone's strength, the
 * characters', debug, and the depth test's tolerance.
 *
 * ao_at is a bilinear gather of the half-size result (x the occlusion, y the
 * distance it was made at). Each tap is weighted by how close its distance is
 * to the point's. It returns 1 where nothing matches.
 */
#define AO_GLSL                                                                                                              \
	"layout(std140, set = 0, binding = 12) uniform AUB { mat4 pvp; vec4 vp; vec4 k; } A;\n"                              \
	"#ifdef GFX_FS\n"                                                                                                    \
	"layout(set = 0, binding = 13) uniform sampler2D aot;\n"                                                             \
	"float ao_at(vec4 pc) {\n"                                                                                           \
	"  if (pc.w <= 1e-4) return 1.0;\n"                                                                                  \
	"  vec2 uv = vec2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);\n"                                              \
	"  if (any(lessThanEqual(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0)))) return 1.0;\n"                     \
	"  vec2 tc = uv * A.vp.zw;\n"                                                                                        \
	"  vec2 sz = vec2(textureSize(aot, 0)), t = tc * sz - 0.5, f = fract(t);\n"                                          \
	"  vec2 g = (floor(t) + 1.0) / sz;\n"                                                                                \
	"  vec4 o = textureGather(aot, g, 0), d = textureGather(aot, g, 1);\n" /* gather's order: (0,1) (1,1) (1,0) (0,0) */ \
	"  vec4 w = vec4((1.0 - f.x) * f.y, f.x * f.y, f.x * (1.0 - f.y), (1.0 - f.x) * (1.0 - f.y));\n"                     \
	"  w *= sat(1.0 - abs(d - pc.w) / (A.k.w * pc.w));\n"                                                                \
	"  float ws = w.x + w.y + w.z + w.w;\n"                                                                              \
	"  return ws > 1e-3 ? dot(o, w) / ws : 1.0;\n"                                                                       \
	"}\n"                                                                                                                \
	"#endif\n"

/*
 * Highlights (scene_spec; see gfx_metal.m's SPEC_MSL): GGX with Schlick's
 * Fresnel and Smith-Schlick visibility. Roughness widens with how fast the
 * normal turns across the pixel. SP.k: strength, the lamps' share, wetness,
 * anti-aliasing. pad.x is 1 on an HDR target.
 */
#define SPEC_GLSL                                                                                             \
	"layout(std140, set = 0, binding = 14) uniform SPB { vec4 k; vec4 pad; } SPc;\n"                      \
	"#ifdef GFX_FS\n"                                                                                     \
	"float spec_ggx(vec3 N, vec3 V, vec3 L, float a2, float f0) {\n"                                      \
	"  vec3 H = normalize(V + L);\n"                                                                      \
	"  float nl = sat(dot(N, L)), nv = max(dot(N, V), 1e-3), nh = sat(dot(N, H)), vh = sat(dot(V, H));\n" \
	"  float d = nh * nh * (a2 - 1.0) + 1.0;\n"                                                           \
	"  float D = a2 / (3.14159265 * d * d);\n"                                                            \
	"  float k = 0.5 * sqrt(a2);\n"                                                                       \
	"  float vis = 0.25 / ((nl * (1.0 - k) + k) * (nv * (1.0 - k) + k));\n"                               \
	"  float F = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);\n"                                                 \
	"  return min(D * vis * F * nl, 16.0);\n"                                                             \
	"}\n"                                                                                                 \
	"float spec_a2(float rough, vec3 N, float aa) {\n"                                                    \
	"  vec3 dx = dFdx(N), dy = dFdy(N);\n"                                                                \
	"  float var = 0.5 * (dot(dx, dx) + dot(dy, dy)) * aa;\n"                                             \
	"  float a = rough * rough;\n"                                                                        \
	"  return clamp(a * a + min(2.0 * var, 0.18), 0.002, 1.0);\n"                                         \
	"}\n"                                                                                                 \
	"#endif\n"

/*
 * Lamps (scene_lamps; see gfx_metal.m's LAMP_MSL). Every lit point light of the
 * pool is binned into 64-pixel tiles once a frame (lamps_bin). A pixel takes
 * its tile's lamps, each faded to nothing at its range.
 *
 * - LS: the lamps.
 * - TL: the tiles, 32 16-bit words each: the count, then the lamps.
 * - LU: the viewport (vp); tiles across and down, shadows on, debug (t); the
 *   zone's cubes, lamp size and taps (k).
 * - lsm: the characters' shadows from the nearest lamps, as cubes of six layers
 *   per lamp. LM holds their faces' matrices.
 * - zlsm: the zone's cubes. Both are compared through lcs.
 */
#define LAMP_GLSL                                                                                                                                                                                                                                             \
	"struct LL { vec4 pos, col, att, amb; };\n"                                                                                                                                                                                                           \
	"#ifdef GFX_FS\n"                                                                                                                                                                                                                                     \
	"layout(std430, set = 0, binding = 15) readonly buffer LLB { LL LS[]; };\n"                                                                                                                                                                           \
	"layout(std430, set = 0, binding = 16) readonly buffer TLB { uint TL[]; };\n"                                                                                                                                                                         \
	"layout(std140, set = 0, binding = 17) uniform LUB { vec4 vp; vec4 t; vec4 k; } LU;\n"                                                                                                                                                                \
	"layout(set = 0, binding = 18) uniform texture2DArray lsm;\n"                                                                                                                                                                                         \
	"layout(set = 0, binding = 19) uniform texture2DArray zlsm;\n"                                                                                                                                                                                        \
	"layout(std430, set = 0, binding = 20) readonly buffer LMB { mat4 LM[]; };\n"                                                                                                                                                                         \
	"layout(set = 0, binding = 21) uniform samplerShadow lcs;\n"                                                                                                                                                                                          \
	"uint tl_at(uint i) { uint w = TL[i >> 1]; return (i & 1u) != 0u ? w >> 16 : w & 0xffffu; }\n"                                                                                                                                                        \
	"float lamp_cmp(texture2DArray t, vec2 uv, uint l, float z) { return texture(sampler2DArrayShadow(t, lcs), vec4(uv, float(l), z)); }\n" /* the lamp's shadow at P: the cube face its direction falls in, the point pushed toward the lamp a little */ \
	"float lamp_shadow(uint s, vec3 P, vec3 Lp, vec3 N, bool zone, float ls, int nt) {\n"                                                                                                                                                                 \
	"  vec3 d = P - Lp, a = abs(d);\n"                                                                                                                                                                                                                    \
	"  uint f = a.x >= a.y && a.x >= a.z ? (d.x > 0.0 ? 0u : 1u) : a.y >= a.z ? (d.y > 0.0 ? 2u : 3u) : (d.z > 0.0 ? 4u : 5u);\n"                                                                                                                         \
	"  float dl = length(d);\n"                                                                                                                                                                                                                           \
	"  uint l = s * 6u + f;\n"                                                                                                                                                                                                                            \
	"  vec4 h = LM[l] * vec4(P - d * (0.08 / max(dl, 0.5)) * min(dl, 2.0) + N * 0.06, 1.0);\n"                                                                                                                                                            \
	"  if (h.w <= 1e-4) return 1.0;\n"                                                                                                                                                                                                                    \
	"  vec2 uv = vec2(h.x / h.w * 0.5 + 0.5, 0.5 - h.y / h.w * 0.5);\n"                                                                                                                                                                                   \
	"  float z = h.z / h.w;\n"                                                                                                                                                                                                                            \
	"  if (ls <= 0.0) {\n"                                                                                                                                                                                                                                \
	"    float v = lamp_cmp(lsm, uv, l, z);\n"                                                                                                                                                                                                            \
	"    return zone ? min(v, lamp_cmp(zlsm, uv, l, z)) : v;\n"                                                                                                                                                                                           \
	"  }\n" /* soft (lamp_size): a disc as wide as the lamp seen from here, a face spanning twice the distance, one to six    \
     * texels */                                                                                                                           \
	"  float tx = 1.0 / float(textureSize(sampler2DArrayShadow(lsm, lcs), 0).x), r = clamp(ls / (4.0 * max(dl, 0.3)), tx, 6.0 * tx);\n"                                                                                                                   \
	"  vec2 a0 = sh_turn(P);\n"                                                                                                                                                                                                                           \
	"  float v = 0.0;\n"                                                                                                                                                                                                                                  \
	"  for (int i = 0; i < nt; ++i) {\n"                                                                                                                                                                                                                  \
	"    vec2 q = uv + sh_vogel(i, nt, a0) * r;\n"                                                                                                                                                                                                        \
	"    float w = lamp_cmp(lsm, q, l, z);\n"                                                                                                                                                                                                             \
	"    v += zone ? min(w, lamp_cmp(zlsm, q, l, z)) : w;\n"                                                                                                                                                                                              \
	"  }\n"                                                                                                                                                                                                                                               \
	"  return v / float(nt);\n"                                                                                                                                                                                                                           \
	"}\n"                                                                                                                                                                                                                                                 \
	"void lamp_light(vec2 fp, vec3 P, vec3 N, inout vec3 dif, inout vec3 amb, vec3 Ps, bool soft) {\n"                                                                                                                                                    \
	"  ivec2 t = ivec2((fp - LU.vp.xy) / 64.0);\n"                                                                                                                                                                                                        \
	"  if (any(lessThan(t, ivec2(0))) || t.x >= int(LU.t.x) || t.y >= int(LU.t.y)) return;\n"                                                                                                                                                             \
	"  uint b = (uint(t.y) * uint(LU.t.x) + uint(t.x)) * 32u;\n"                                                                                                                                                                                          \
	"  uint n = tl_at(b);\n"                                                                                                                                                                                                                              \
	"  for (uint k = 0u; k < n; ++k) {\n"                                                                                                                                                                                                                 \
	"    LL l = LS[tl_at(b + 1u + k)];\n"                                                                                                                                                                                                                 \
	"    vec3 v = l.pos.xyz - P;\n"                                                                                                                                                                                                                       \
	"    float d = length(v), q = d / l.pos.w;\n"                                                                                                                                                                                                         \
	"    if (q >= 1.0) continue;\n"                                                                                                                                                                                                                       \
	"    float w = sat(1.0 - q * q * q * q);\n"                                                                                                                                                                                                           \
	"    float at = w * w / max(l.att.x + l.att.y * d + l.att.z * d * d, 1e-3);\n"                                                                                                                                                                        \
	"    amb += l.amb.rgb * at;\n"                                                                                                                                                                                                                        \
	"    uint ls_idx = uint(l.att.w) - 1u;\n"                                                                                                                                                                                                             \
	"    float sh = l.att.w > 0.5 && LU.t.z > 0.5 ? lamp_shadow(ls_idx, Ps, l.pos.xyz, N, (uint(LU.k.x) & (1u << ls_idx)) != 0u, soft ? LU.k.y : 0.0, int(LU.k.z)) : 1.0;\n"                                                                              \
	"    dif += l.col.rgb * at * sh * max(dot(N, v / max(d, 1e-4)), 0.0);\n"                                                                                                                                                                              \
	"    if (LU.t.w > 0.5 && l.att.w > 0.5) amb += vec3(1.0 - sh, sh, 0.0) * 4.0 * w;\n" /* scene_lamp_debug: red shadowed, green lit */                                                                                                                  \
	"  }\n"                                                                                                                                                                                                                                               \
	"}\n"                                                                                                                                                                                                                                                 \
	"#endif\n"

/*
 * Bounce light, shading side (gfx_gi_msl.h's GI_MSL; GI_KERNELS_GLSL makes the
 * probes). Used in the zone's and characters' functions and in the probes' own
 * kernels, which say where it is bound (GI_B_*) and whether PS is written
 * (GI_PS_Q).
 *
 * gi_at gives the probes at P with normal N: rgb is the bounce light (not
 * scaled by strength), a is what the ambient is multiplied by (1 outside the
 * grid). GLSL's % is undefined for negative operands, so gi_slot wraps with
 * floor.
 */
#define GI_OCT_GLSL                                                                          \
	"float gi_sgn(float v) { return v >= 0.0 ? 1.0 : -1.0; }\n"                          \
	"vec2 gi_oct(vec3 n) {\n"                                                            \
	"  n /= abs(n.x) + abs(n.y) + abs(n.z);\n"                                           \
	"  return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(gi_sgn(n.x), gi_sgn(n.y));\n" \
	"}\n"                                                                                \
	"vec3 gi_unoct(vec2 e) {\n"                                                          \
	"  vec3 v = vec3(e, 1.0 - abs(e.x) - abs(e.y));\n"                                   \
	"  if (v.z < 0.0) v.xy = (1.0 - abs(v.yx)) * vec2(gi_sgn(v.x), gi_sgn(v.y));\n"      \
	"  return normalize(v);\n"                                                           \
	"}\n"
#define GI_GLSL                                                                                                                                                                      \
	"layout(std140, set = 0, binding = GI_B_GU) uniform GUB { vec4 org; ivec4 base; ivec4 dims; vec4 k; vec4 inv; vec4 tr; uvec4 n;\n"                                           \
	"  vec4 sun_dir, sun_col, sun2_dir, sun2_col, amb; mat4 rot; } G;\n"                                                                                                         \
	"layout(std430, set = 0, binding = GI_B_PS) GI_PS_Q buffer GPSB { uint PS[]; };\n"                                                                                           \
	"layout(set = 0, binding = GI_B_IR) uniform sampler2D gir;\n"                                                                                                                \
	"layout(set = 0, binding = GI_B_DS) uniform sampler2D gid;\n" GI_OCT_GLSL                                                                                                    \
	"ivec3 gi_slot(ivec3 c) { return c - G.dims.xyz * ivec3(floor(vec3(c) / vec3(G.dims.xyz))); }\n"                                                                             \
	"uint gi_index(ivec3 s) { return uint(s.x + G.dims.x * (s.y + G.dims.y * s.z)); }\n" /* a probe's map (n texels inside a border of one) at direction d, in the atlas's uv */ \
	"vec2 gi_uv(ivec3 s, vec3 d, float n, vec2 inv) {\n"                                                                                                                         \
	"  vec2 t = vec2(float(s.x + G.dims.x * s.y), float(s.z)) * (n + 2.0) + 1.0 + (gi_oct(d) * 0.5 + 0.5) * n;\n"                                                                \
	"  return t * inv;\n"                                                                                                                                                        \
	"}\n"                                                                                                                                                                        \
	"vec4 gi_at(vec3 P, vec3 N) {\n"                                                                                                                                             \
	"  float sp = G.org.w;\n"                                                                                                                                                    \
	"  vec3 Pb = P + N * G.k.w;\n" /* off the surface, so its own probes' near hits don't shade it */                                                                            \
	"  vec3 g = Pb / sp, fl = floor(g), f = g - fl;\n"                                                                                                                           \
	"  ivec3 i0 = ivec3(fl);\n"                                                                                                                                                  \
	"  vec3 sum = vec3(0.0);\n"                                                                                                                                                  \
	"  float sky = 0.0, ws = 0.0;\n"                                                                                                                                             \
	"  for (int c = 0; c < 8; ++c) {\n"                                                                                                                                          \
	"    ivec3 o = ivec3(c & 1, (c >> 1) & 1, c >> 2), pc = i0 + o, rel = pc - G.base.xyz;\n"                                                                                    \
	"    if (any(lessThan(rel, ivec3(0))) || any(greaterThanEqual(rel, G.dims.xyz))) continue;\n"                                                                                \
	"    ivec3 s = gi_slot(pc);\n"                                                                                                                                               \
	"    if ((PS[gi_index(s)] & 3u) != 1u) continue;\n" /* traced, and not inside something */                                                                                   \
	"    vec3 tw = mix(1.0 - f, f, vec3(o));\n"                                                                                                                                  \
	"    float w = tw.x * tw.y * tw.z;\n"                                                                                                                                        \
	"    vec3 dv = vec3(pc) * sp - Pb;\n"                                                                                                                                        \
	"    float dl = length(dv);\n"                                                                                                                                               \
	"    vec3 dn = dl > 1e-4 ? dv / dl : N;\n"                                                                                                                                   \
	"    float wb = (dot(dn, N) + 1.0) * 0.5;\n" /* probes behind the surface count less */                                                                                      \
	"    w *= wb * wb + 0.2;\n"                                                                                                                                                  \
	"    vec2 m = textureLod(gid, gi_uv(s, -dn, 14.0, G.inv.zw), 0.0).rg;\n"                                                                                                     \
	"    if (dl > m.x) {\n" /* the probe sees something nearer than this point that way: treat it as hidden */                                                                   \
	"      float v = abs(m.y - m.x * m.x), t = dl - m.x, ch = v / (v + t * t);\n"                                                                                                \
	"      w *= max(ch * ch * ch, 0.05);\n"                                                                                                                                      \
	"    }\n"                                                                                                                                                                    \
	"    if (w < 0.2) w *= w * w * 25.0;\n"                                                                                                                                      \
	"    vec4 e = textureLod(gir, gi_uv(s, N, 6.0, G.inv.xy), 0.0);\n"                                                                                                           \
	"    sum += e.rgb * w;\n"                                                                                                                                                    \
	"    sky += e.a * w;\n"                                                                                                                                                      \
	"    ws += w;\n"                                                                                                                                                             \
	"  }\n"                                                                                                                                                                      \
	"  if (ws <= 1e-5) return vec4(0.0, 0.0, 0.0, 1.0);\n"                                                                                                                       \
	"  vec3 r = g - vec3(G.base.xyz), e3 = min(r, vec3(G.dims.xyz - 1) - r);\n"                                                                                                  \
	"  float fade = clamp(min(e3.x, min(e3.y, e3.z)) * 0.5, 0.0, 1.0);\n" /* the grid's last two cells fade out */                                                               \
	"  return vec4(sum / ws * fade, mix(1.0, mix(1.0, sky / ws, G.k.y), fade));\n"                                                                                               \
	"}\n"

/*
 * Where the zone's and characters' functions take the bounce light
 * (W_GU..W_GID)
 */
#define GI_SHADE_GLSL \
	"#define GI_B_GU 22\n#define GI_B_PS 23\n#define GI_B_IR 24\n#define GI_B_DS 25\n#define GI_PS_Q readonly\n" GI_GLSL

/*
 * The effect functions the zone's and characters' draws take, as their W_*
 * defines say
 */
#define W_BINDLESS_DECL                                                \
	"#if W_BINDLESS\n"                                             \
	"layout(set = 1, binding = 0) uniform texture2D b_tex[];\n"    \
	"layout(set = 1, binding = 1) uniform textureCube b_cube[];\n" \
	"layout(set = 1, binding = 2) uniform sampler b_samp[];\n"     \
	"#define SAMPLE_2D(id, sid, uv) "                              \
	"texture(sampler2D(b_tex[id], b_samp[sid]), uv)\n"             \
	"#define SAMPLE_CUBE(id, sid, uvw) "                           \
	"texture(samplerCube(b_cube[id], b_samp[sid]), uvw)\n"         \
	"#else\n"                                                      \
	"layout(set = 0, binding = 4) uniform sampler2D t;\n"          \
	"#define SAMPLE_2D(id, sid, uv) texture(t, uv)\n"              \
	"#endif\n"

#define WFX_GLSL                                                        \
	"#if (W_SHADOW && W_SHADOW_SOFT >= 2) || W_LAMPS\n" SHDISC_GLSL \
	"#endif\n"                                                      \
	"#if W_SHADOW\n" SHADOW_GLSL "#endif\n"                         \
	"#if W_AO\n" AO_GLSL "#endif\n"                                 \
	"#if W_SPEC\n" SPEC_GLSL "#endif\n"                             \
	"#if W_LAMPS\n" LAMP_GLSL "#endif\n"                            \
	"#if W_GI\n" GI_SHADE_GLSL "#endif\n"

/*
 * --- the scene renderer's zone (gfx_world_draw, gfx.h) ---
 *
 * gfx_metal.m's WORLD_MSL. It is D3D's fixed function as the game lights its
 * zone: COLORVERTEX with the vertex color as diffuse and ambient reflectance,
 * the sun (and moon) and the instance's four point lights, then MODULATE2X,
 * MODULATE4X and table fog. The vertices are the game's own buffers, fetched as
 * the generated functions fetch theirs (36 bytes: position, normal, D3DCOLOR,
 * uv). The instance (inst) and its flags are push constants.
 *
 * - W_PIXEL lights per pixel (scene 2).
 * - W_ATEST alpha tests GREATER than the reference.
 * - W_SHADOW shades the directional light along the shadows' direction (sun or
 *   moon) with them.
 * - W_AO takes the occlusion from the ambient.
 * - W_SPEC adds the highlights (with W_SHADOW).
 * - W_LAMPS lights every lamp per pixel in place of the instance's four point
 *   lights (with W_PIXEL).
 * - W_GI adds the bounce light to the ambient, per vertex, or per pixel at
 *   quality 3 in scene 2.
 */
static const char WORLD_GLSL[] =
	"#define sat(x) clamp(x, 0.0, 1.0)\n"
	"layout(std140, set = 0, binding = 0) uniform WF { mat4 vp; vec4 params; } F;\n" /* params: alpha reference 0..255, the pixel-centre fixup */
	"struct WL { vec4 pos, diffuse, ambient, att; };\n"
	"struct WI { mat4 wvp, world, world_inv; vec4 sun_dir, sun_col, sun2_dir, sun2_col, ambient, fog, fog_col; ivec4 light; };\n"
	"layout(std430, set = 0, binding = 1) readonly buffer WIB { WI I[]; };\n"
	"layout(std430, set = 0, binding = 2) readonly buffer WLB { WL L[]; };\n"
	"layout(push_constant) uniform WD { uint inst, flags, tex_id, samp_id; } D;\n" WFX_GLSL
	/*
	 * D3D's saturate(vc * (ambient + each light's ambient) + vc * sum of
	 * N.L x diffuse), but unsaturated and without the directional light
	 * along sd, which goes into sun. saturate of the two's sum is D3D's.
	 * - lmp: the point lights' share, which fills the sun's (moon's) shadow
	 *   (shadow_fill). With W_LAMPS these are every lamp, per pixel
	 *   (lamp_light).
	 * - amb: the ambient's share, which the occlusion scales.
	 * - g: the bounce light, added to the ambient, and what the ambient is
	 *   multiplied by ((0, 0, 0, 1) without it).
	 */
	"vec3 lit(vec3 P, vec3 N, vec3 vc, vec3 sd, vec4 g, out vec3 sun, out vec3 amb, out vec3 lmp) {\n"
	"  vec3 a = I[D.inst].ambient.rgb * g.a + g.rgb, d = vec3(0.0), s = vec3(0.0), pl = vec3(0.0);\n"
	"  if (I[D.inst].sun_dir.w > 0.0) {\n"
	"    vec3 t = I[D.inst].sun_col.rgb * max(dot(N, I[D.inst].sun_dir.xyz), 0.0);\n"
	"    if (dot(I[D.inst].sun_dir.xyz, sd) > 0.98) s += t; else d += t;\n"
	"  }\n"
	"  if (I[D.inst].sun2_dir.w > 0.0) {\n"
	"    vec3 t = I[D.inst].sun2_col.rgb * max(dot(N, I[D.inst].sun2_dir.xyz), 0.0);\n"
	"    if (dot(I[D.inst].sun2_dir.xyz, sd) > 0.98) s += t; else d += t;\n"
	"  }\n"
	"#if !W_LAMPS\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    int li = I[D.inst].light[k];\n"
	"    if (li < 0) continue;\n"
	"    vec3 v = L[li].pos.xyz - P;\n"
	"    float dist = length(v);\n"
	"    if (dist > L[li].pos.w) continue;\n"
	"    float at = 1.0 / max(L[li].att.x + L[li].att.y * dist + L[li].att.z * dist * dist, 1e-6);\n"
	"    vec3 t = L[li].ambient.rgb * at + L[li].diffuse.rgb * at * max(dot(N, v / max(dist, 1e-6)), 0.0);\n"
	"    d += t, pl += t;\n"
	"  }\n"
	"#endif\n"
	"  lmp = vc * pl;\n"
	"  sun = vc * s;\n"
	"  amb = vc * a;\n"
	"  return vc * a + vc * d;\n"
	"}\n"
	"#if W_SHADOW\n"
	"#define SD S.dir.xyz\n"
	"#else\n"
	"#define SD vec3(0.0)\n"
	"#endif\n"
	"#ifdef GFX_VS\n"
	"layout(std430, set = 0, binding = 3) readonly buffer VB { uint vb[]; };\n"
	"layout(location = 0) out vec2 o_uv;\n"
	"layout(location = 1) out vec4 o_col;\n"
	"#if W_PIXEL || W_SHADOW\n"
	"layout(location = 2) out vec3 o_wpos;\n"
	"layout(location = 3) out vec3 o_nrm;\n"
	"#endif\n"
	"layout(location = 4) out float o_z;\n"
	"#if !W_PIXEL && (W_SHADOW || W_AO)\n"
	"layout(location = 5) out vec3 o_sun;\n"
	"#endif\n"
	"#if !W_PIXEL && W_SHADOW\n"
	"layout(location = 6) out vec3 o_lmp;\n"
	"#endif\n"
	"#if !W_PIXEL && W_AO\n"
	"layout(location = 7) out vec3 o_amb;\n"
	"#endif\n"
	"#if W_AO\n"
	"layout(location = 8) out vec4 o_aop;\n" /* where the occlusion was made: this point through last frame's camera */
	"#endif\n"
	"#if W_GI\n"
	"layout(location = 9) out vec4 o_gi;\n"
	"#endif\n"
	"void main() {\n"
	"  uint b = uint(gl_VertexIndex) * 9u;\n"
	"  vec3 pos = uintBitsToFloat(uvec3(vb[b], vb[b + 1u], vb[b + 2u]));\n"
	"  vec3 nrm = uintBitsToFloat(uvec3(vb[b + 3u], vb[b + 4u], vb[b + 5u]));\n"
	"  vec4 col = unpackUnorm4x8(vb[b + 6u]).zyxw;\n" /* D3DCOLOR's bytes are B, G, R, A */
	"  o_uv = uintBitsToFloat(uvec2(vb[b + 7u], vb[b + 8u]));\n"
	"  vec4 wp = I[D.inst].world * vec4(pos, 1.0);\n"
	"  vec3 n = (vec4(nrm, 0.0) * I[D.inst].world_inv).xyz;\n"
	"  if ((D.flags & 32u) != 0u) n = normalize(n);\n"
	"  gl_Position = I[D.inst].wvp * vec4(pos, 1.0);\n"
	"  o_z = gl_Position.w;\n"
	"  gl_Position.x += gl_Position.w * F.params.y;\n" /* D3D's pixel centres, as the generated functions' fixup */
	"  gl_Position.y -= gl_Position.w * F.params.z;\n"
	"#if W_PIXEL || W_SHADOW\n"
	"  o_wpos = wp.xyz;\n"
	"  o_nrm = n;\n"
	"#endif\n"
	"  o_col = col;\n"
	"#if W_AO\n"
	"  o_aop = A.pvp * wp;\n"
	"#endif\n"
	"  vec4 gi_v = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"#if W_GI\n"
	"  if (!(W_PIXEL != 0 && G.org.x > 0.5)) { gi_v = gi_at(wp.xyz, normalize(n)); gi_v.rgb *= G.k.x; }\n"
	"  o_gi = gi_v;\n"
	"#endif\n"
	"#if !W_PIXEL\n"
	"  vec3 v_sun, v_amb, v_lmp;\n"
	"  vec3 rest = lit(wp.xyz, n, col.rgb, SD, gi_v, v_sun, v_amb, v_lmp);\n"
	"  o_col.rgb = W_SHADOW != 0 || W_AO != 0 ? rest : sat(rest + v_sun);\n"
	"#if W_SHADOW || W_AO\n"
	"  o_sun = v_sun;\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"  o_lmp = v_lmp;\n"
	"#endif\n"
	"#if W_AO\n"
	"  o_amb = v_amb;\n"
	"#endif\n"
	"#endif\n"
	"}\n"
	"#endif\n"
	"#ifdef GFX_FS\n" W_BINDLESS_DECL "layout(location = 0) in vec2 i_uv;\n"
	"layout(location = 1) in vec4 i_col;\n"
	"#if W_PIXEL || W_SHADOW\n"
	"layout(location = 2) in vec3 i_wpos;\n"
	"layout(location = 3) in vec3 i_nrm;\n"
	"#endif\n"
	"layout(location = 4) in float i_z;\n"
	"#if !W_PIXEL && (W_SHADOW || W_AO)\n"
	"layout(location = 5) in vec3 i_sun;\n"
	"#endif\n"
	"#if !W_PIXEL && W_SHADOW\n"
	"layout(location = 6) in vec3 i_lmp;\n"
	"#endif\n"
	"#if !W_PIXEL && W_AO\n"
	"layout(location = 7) in vec3 i_amb;\n"
	"#endif\n"
	"#if W_AO\n"
	"layout(location = 8) in vec4 i_aop;\n"
	"#endif\n"
	"#if W_GI\n"
	"layout(location = 9) in vec4 i_gi;\n"
	"#endif\n"
	"layout(location = 0) out vec4 oc;\n"
	"void main() {\n"
	"  vec4 tx = SAMPLE_2D(D.tex_id, D.samp_id, i_uv);\n"
	"  float oa = sat(4.0 * tx.a * i_col.a);\n"
	"#if W_ATEST\n"
	"  if (!(oa * 255.0 > F.params.x)) discard;\n"
	"#endif\n"
	"  vec3 c = i_col.rgb;\n"
	"#if W_PIXEL || W_SHADOW || W_AO\n"
	"  vec3 sun = vec3(0.0), lmp = vec3(0.0), amb = vec3(0.0);\n"
	"#if !W_PIXEL && (W_SHADOW || W_AO)\n"
	"  sun = i_sun;\n"
	"#endif\n"
	"#if !W_PIXEL && W_SHADOW\n"
	"  lmp = i_lmp;\n"
	"#endif\n"
	"#if !W_PIXEL && W_AO\n"
	"  amb = i_amb;\n"
	"#endif\n"
	"#endif\n"
	"#if W_PIXEL || W_SHADOW\n"
	"  vec3 N = (D.flags & 32u) != 0u ? normalize(i_nrm) : i_nrm;\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"  float shv = 1.0;\n"
	"#endif\n"
	"#if W_GI\n"
	"  vec4 g = i_gi;\n"
	"#if W_PIXEL\n"
	"  if (G.org.x > 0.5) { g = gi_at(i_wpos, normalize(N)); g.rgb *= G.k.x; }\n"
	"#endif\n"
	"#else\n"
	"  vec4 g = vec4(0.0, 0.0, 0.0, 1.0);\n"
	"#endif\n"
	"#if W_PIXEL\n"
	"  c = lit(i_wpos, N, i_col.rgb, SD, g, sun, amb, lmp);\n"
	"#endif\n"
	"#if W_LAMPS && W_PIXEL\n"
	"  {\n"
	"    vec3 ld = vec3(0.0), la = vec3(0.0);\n"
	"    lamp_light(gl_FragCoord.xy, i_wpos, normalize(N), ld, la, i_wpos, true);\n"
	"    c += i_col.rgb * (ld + la);\n" /* (on the vertex colour, as lit() lights) */
	"    lmp += i_col.rgb * (ld + la);\n"
	"    amb += i_col.rgb * la;\n"
	"  }\n"
	"#endif\n"
	"#if W_AO\n" /* the occlusion takes from the ambient alone; scene_ao_debug 1 shows it */
	"  {\n"
	"    float ao = pow(ao_at(i_aop), A.k.x);\n"
	"    if (A.k.z > 0.5) { oc = vec4(vec3(ao), 1.0); return; }\n"
	"    c -= amb * (1.0 - ao);\n"
	"  }\n"
	"#endif\n"
	"#if W_GI\n" /* scene_gi_debug: 1 the bounce light on the vertex colour, 2 the ambient's factor, 3 the bounce x 8 */
	"  if (G.k.z > 0.5) { oc = vec4(sat(G.k.z > 2.5 ? 8.0 * g.rgb : G.k.z > 1.5 ? vec3(g.a) : 2.0 * i_col.rgb * g.rgb), 1.0); return; }\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"#if W_SHADOW_BAND\n"
	"  if (S.cam.w > 1.5) {\n" /* scene_shadow_debug: the shadow, tinted by its cascade; dark facing away */
	"    float d = length(i_wpos - S.cam.xyz);\n"
	"    uint k = 0u;\n"
	"    while (k < 3u && d > S.cas[k].x) ++k;\n"
	"    vec3 tint = k == 0u ? vec3(1.0, 0.55, 0.55) : k == 1u ? vec3(0.55, 1.0, 0.55) : k == 2u ? vec3(0.55, 0.55, 1.0) : vec3(1.0, 1.0, 0.55);\n"
	"    float nl = dot(normalize(N), S.dir.xyz);\n"
	"    oc = vec4(nl > 0.0 ? tint * (0.2 + 0.8 * shadow(i_wpos, normalize(N), true)) : vec3(0.05), 1.0);\n"
	"    return;\n"
	"  }\n"
	"#endif\n"
	"  if (any(greaterThan(sun, vec3(0.0)))) {\n"
	"    shv = shadow(i_wpos, normalize(N), true);\n"
	"    vec3 Y = vec3(0.2126, 0.7152, 0.0722);\n" /* where the lamps outshine the sun or moon, its shadow fades out */
	"    shv = mix(shv, 1.0, sat(S.ctx.w * dot(lmp, Y) / max(dot(sun, Y), 1e-4)));\n"
	"    sun *= shv;\n"
	"  }\n"
	"  c = sat(c + sun);\n"
	"#elif W_PIXEL || W_AO\n"
	"  c = sat(c + sun);\n"
	"#endif\n"
	"  vec4 o = vec4(sat(2.0 * tx.rgb * c), oa);\n" /* MODULATE2X, MODULATE4X */
	"#if W_SPEC && W_SHADOW\n" /* the sun's (or moon's) highlight, where it reaches, and the lamps' */
	"  {\n"
	"    vec3 Nn = normalize(N), V = normalize(S.cam.xyz - i_wpos);\n"
	"    float wet = SPc.k.z, lum = dot(tx.rgb, vec3(0.299, 0.587, 0.114));\n"
	"    float a2 = spec_a2(mix(0.8, 0.5, wet), Nn, SPc.k.w);\n"
	"    float f0 = mix(0.03, 0.05, wet) * (0.5 + lum);\n"
	"    float occ = sat(2.0 * dot(i_col.rgb, vec3(0.333)));\n" /* the vertex colour's darkness: corners and crevices */
	"    vec3 sp = vec3(0.0);\n"
	"    vec4 s1 = I[D.inst].sun_dir, s2 = I[D.inst].sun2_dir;\n"
	"    vec3 scol = s2.w > 0.0 && dot(s2.xyz, S.dir.xyz) > dot(s1.xyz, S.dir.xyz) ? I[D.inst].sun2_col.rgb : I[D.inst].sun_col.rgb;\n"
	"    if (s1.w > 0.0 || s2.w > 0.0) sp += scol * spec_ggx(Nn, V, S.dir.xyz, a2, f0) * shv;\n" /* (the light the shadows are drawn from) */
	"    for (int k = 0; k < 4 && SPc.k.y > 0.0; ++k) {\n"
	"      int li = I[D.inst].light[k];\n"
	"      if (li < 0) continue;\n"
	"      vec3 v = L[li].pos.xyz - i_wpos;\n"
	"      float dist = length(v);\n"
	"      if (dist > L[li].pos.w) continue;\n"
	"      float at = 1.0 / max(L[li].att.x + L[li].att.y * dist + L[li].att.z * dist * dist, 1e-6);\n"
	"      sp += L[li].diffuse.rgb * at * SPc.k.y * spec_ggx(Nn, V, v / max(dist, 1e-6), a2, f0);\n"
	"    }\n"
	"    if (SPc.pad.x > 0.0) o.rgb += sp * (SPc.k.x * occ);\n" /* an HDR scene: past white, the tonemap's to roll off */
	"    else o.rgb = 1.0 - (1.0 - o.rgb) * exp(-sp * (SPc.k.x * occ));\n" /* (a soft shoulder: toward white, never flat white) */
	"  }\n"
	"#endif\n"
	"  vec4 fog = I[D.inst].fog;\n"
	"  if (fog.z > 0.0) o.rgb = mix(I[D.inst].fog_col.rgb, o.rgb, sat((fog.y - i_z) / max(fog.y - fog.x, 1e-6)));\n"
	"  oc = o;\n"
	"}\n"
	"#endif\n";

/*
 * --- the scene renderer's characters (gfx_chars_draw, gfx.h) ---
 *
 * gfx_metal.m's CHARS_MSL. Skinned from the frame's bone palettes: each vertex
 * has its bone-space position and normal for two bones, weights applied, and
 * their mirror bones. Lit per vertex with D3D's fixed function as the game sets
 * it for a character, then its two texture stages. Alpha tested, no culling.
 *
 * - W_SHADOW shades the sun's (moon's) light with the shadows, looked up where
 *   the character stood when last frame's layers were drawn (lag).
 * - W_AO, W_SPEC, W_LAMPS and W_GI work as for the zone. Lamps are per pixel,
 *   in place of the state's point lights. Bounce light is per vertex.
 *
 * The vertices (GfxCharVertex) and uvs are storage buffers, the indices are the
 * game's own. The palette, state, mirror, lag and frame parameters are push
 * constants.
 */
static const char CHARS_GLSL[] =
	"#define sat(x) clamp(x, 0.0, 1.0)\n"
	"struct CL { vec4 pos, dir, diffuse, ambient, att; };\n"
	"struct CS { mat4 wvp, world; CL light[4]; vec4 ambient, md, ma, me, tf, fog, fog_col; };\n"
	"layout(std430, set = 0, binding = 1) readonly buffer PB { mat4 P[]; };\n"
	"layout(std430, set = 0, binding = 2) readonly buffer SB { CS St[]; };\n"
	"layout(push_constant) uniform CD { vec4 params; uint palette, state, mirror, tex; vec4 lag; uint env, env_tex, pad0, pad1; } D;\n" /* params as WF's */
	WFX_GLSL "#ifdef GFX_VS\n" SKIN_GLSL "#if W_ENV\n"
	"struct CE { mat4 wv, tm; vec4 kind; };\n"
	"layout(std430, set = 0, binding = 26) readonly buffer EB { CE Env[]; };\n"
	"#endif\n"
	"layout(location = 0) out vec2 o_uv;\n"
	"layout(location = 1) out vec4 o_col;\n"
	"layout(location = 2) out float o_z;\n"
	"#if W_SHADOW\n"
	"layout(location = 3) out vec3 o_sun;\n"
	"#endif\n"
	"#if W_SHADOW || W_LAMPS\n"
	"layout(location = 4) out vec3 o_wp;\n"
	"layout(location = 5) out vec3 o_wn;\n"
	"#endif\n"
	"#if W_AO\n"
	"layout(location = 6) out vec3 o_camb;\n" /* the ambient's share, which the occlusion scales */
	"layout(location = 7) out vec4 o_aop;\n"
	"#endif\n"
	"#if W_LAMPS\n"
	"layout(location = 8) flat out vec3 o_lmd;\n" /* a lamp's light as the game's would be: the material's scale and colours */
	"layout(location = 9) flat out vec3 o_lma;\n"
	"#endif\n"
	"#if W_ENV\n"
	"layout(location = 10) out vec3 o_env;\n"
	"#endif\n"
	"void main() {\n"
	"  vec3 n, p = skin(n);\n"
	"  vec3 wp = (St[D.state].world * vec4(p, 1.0)).xyz;\n"
	"  vec3 wn = normalize((St[D.state].world * vec4(n, 0.0)).xyz);\n" /* NORMALIZENORMALS */
	"  gl_Position = St[D.state].wvp * vec4(p, 1.0);\n"
	"  o_z = gl_Position.w;\n"
	"  gl_Position.x += gl_Position.w * D.params.y;\n"
	"  gl_Position.y -= gl_Position.w * D.params.z;\n"
	"  o_uv = uvs[gl_VertexIndex];\n"
	"#if W_ENV\n"
	"  {\n"
	"    CE ev = Env[(D.env & 0x7fffffffu) - 1u];\n"
	"    vec3 ne = normalize(mat3(ev.wv) * n);\n"
	"    vec3 ec = ev.kind.x > 1.5 ? reflect(normalize((ev.wv * vec4(p, 1.0)).xyz), ne) : ne;\n"
	"    o_env = (ev.tm * vec4(ec, 1.0)).xyz;\n"
	"  }\n"
	"#endif\n"
	"  vec3 amb = St[D.state].ambient.rgb, dif = vec3(0.0), sun = vec3(0.0);\n"
	"#if W_GI\n" /* the bounce light */
	"  { vec4 g = gi_at(wp, wn); amb = amb * g.a + g.rgb * G.k.x; }\n"
	"#endif\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    CL l = St[D.state].light[k];\n"
	"    if (l.dir.w == 0.0) continue;\n"
	"#if W_LAMPS\n"
	"    if (l.dir.w > 1.5) continue;\n" /* (point lights: the lamps, per pixel) */
	"#endif\n"
	"    float at = 1.0;\n"
	"    vec3 Ld = l.dir.xyz;\n"
	"    if (l.dir.w > 1.5) {\n"
	"      vec3 d = l.pos.xyz - wp;\n"
	"      float dist = length(d);\n"
	"      if (dist > l.pos.w) continue;\n"
	"      Ld = d / max(dist, 1e-6);\n"
	"      at = 1.0 / max(l.att.x + l.att.y * dist + l.att.z * dist * dist, 1e-6);\n"
	"    }\n"
	"    amb += l.ambient.rgb * at;\n"
	"    vec3 t = l.diffuse.rgb * at * max(dot(wn, Ld), 0.0);\n"
	"#if W_SHADOW\n"
	"    if (l.dir.w < 1.5 && dot(Ld, S.dir.xyz) > 0.98) { sun += t; continue; }\n" /* the sun or moon */
	"#endif\n"
	"    dif += t;\n"
	"  }\n"
	"  vec3 rest = St[D.state].ma.rgb * amb + St[D.state].md.rgb * dif + St[D.state].me.rgb;\n"
	"  o_col = vec4(W_SHADOW != 0 || W_AO != 0 ? rest : sat(rest), St[D.state].md.a);\n"
	"#if W_AO\n"
	"  o_camb = St[D.state].ma.rgb * amb;\n"
	"  o_aop = A.pvp * vec4(wp, 1.0);\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"  o_sun = St[D.state].md.rgb * sun;\n"
	"#endif\n"
	"#if W_SHADOW || W_LAMPS\n"
	"  o_wp = wp, o_wn = wn;\n"
	"#endif\n"
	"#if W_LAMPS\n"
	"  o_lmd = St[D.state].md.rgb * St[D.state].fog_col.a, o_lma = St[D.state].ma.rgb;\n"
	"#endif\n"
	"}\n"
	"#endif\n"
	"#ifdef GFX_FS\n" W_BINDLESS_DECL "#if W_ENV && !W_BINDLESS\n"
	"layout(set = 0, binding = 27) uniform sampler2D te;\n"
	"layout(set = 0, binding = 28) uniform samplerCube tc;\n"
	"#endif\n"
	"layout(location = 0) in vec2 i_uv;\n"
	"layout(location = 1) in vec4 i_col;\n"
	"layout(location = 2) in float i_z;\n"
	"#if W_SHADOW\n"
	"layout(location = 3) in vec3 i_sun;\n"
	"#endif\n"
	"#if W_SHADOW || W_LAMPS\n"
	"layout(location = 4) in vec3 i_wp;\n"
	"layout(location = 5) in vec3 i_wn;\n"
	"#endif\n"
	"#if W_AO\n"
	"layout(location = 6) in vec3 i_camb;\n"
	"layout(location = 7) in vec4 i_aop;\n"
	"#endif\n"
	"#if W_LAMPS\n"
	"layout(location = 8) flat in vec3 i_lmd;\n"
	"layout(location = 9) flat in vec3 i_lma;\n"
	"#endif\n"
	"#if W_ENV\n"
	"layout(location = 10) in vec3 i_env;\n"
	"#endif\n"
	"layout(location = 0) out vec4 oc;\n"
	"void main() {\n"
	"  vec4 tx = SAMPLE_2D(D.tex & 0xffffu, D.tex >> 16, i_uv), tf = St[D.state].tf;\n"
	"#if W_ENV\n"
	"  float a0 = sat(2.0 * tx.a * tf.a);\n"
	"#if W_BINDLESS\n"
	"  vec4 evc = (D.env & 0x80000000u) != 0u ? SAMPLE_CUBE(D.env_tex & 0xffffu, D.env_tex >> 16, i_env)\n"
	"                                         : SAMPLE_2D(D.env_tex & 0xffffu, D.env_tex >> 16, i_env.xy);\n"
	"#else\n"
	"  vec4 evc = (D.env & 0x80000000u) != 0u ? texture(tc, i_env) : texture(te, i_env.xy);\n"
	"#endif\n"
	"  float a = sat(a0 + evc.a);\n"
	"#else\n"
	"  float a = sat(4.0 * sat(2.0 * tx.a * tf.a) * tf.a);\n" /* MODULATE2X, then MODULATE4X */
	"#endif\n"
	"  if (!(a * 255.0 > D.params.x)) discard;\n"
	"  vec3 col = i_col.rgb;\n"
	"#if W_LAMPS || W_SHADOW\n"
	"  vec3 lmp = vec3(0.0);\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"  float shv = 1.0;\n"
	"#endif\n"
	"#if W_LAMPS\n"
	"  {\n"
	"    vec3 ld = vec3(0.0), la = vec3(0.0);\n"
	"    lamp_light(gl_FragCoord.xy, i_wp, normalize(i_wn), ld, la, W_SHADOW != 0 ? i_wp + D.lag.xyz : i_wp, false);\n"
	"    lmp = i_lmd * ld + i_lma * la;\n"
	"    col += lmp;\n"
	"  }\n"
	"#endif\n"
	"#if W_AO\n"
	"  {\n"
	"    float ao = pow(ao_at(i_aop), A.k.y);\n"
	"    if (A.k.z > 0.5) { oc = vec4(vec3(ao), 1.0); return; }\n"
	"    col -= i_camb * (1.0 - ao);\n"
	"    if (W_SHADOW == 0) col = sat(col);\n"
	"  }\n"
	"#endif\n"
	"#if W_SHADOW\n"
	"  vec3 sun = i_sun;\n"
	"  if (any(greaterThan(sun, vec3(0.0)))) {\n"
	"    shv = shadow(i_wp + D.lag.xyz, normalize(i_wn), false);\n" /* (PCSS speckles curved, close self-shadow) */
	"    vec3 Y = vec3(0.2126, 0.7152, 0.0722);\n" /* the lamps fill it, as the zone's (shadow_fill) */
	"    shv = mix(shv, 1.0, sat(S.ctx.w * dot(lmp, Y) / max(dot(sun, Y), 1e-4)));\n"
	"    sun *= shv;\n"
	"  }\n"
	"  col = sat(col + sun);\n"
	"#endif\n"
	"#if W_ENV\n"
	"  vec3 c = sat(sat(2.0 * tx.rgb * col) + a0 * evc.rgb);\n"
	"#else\n"
	"  vec3 c = sat(2.0 * sat(2.0 * tx.rgb * col) * tf.rgb);\n" /* MODULATE2X, then MODULATE2X by the factor */
	"#endif\n"
	"#if W_SPEC && W_SHADOW\n" /* the sun's highlight: its colour from what it lit here (its diffuse over N.L) */
	"  {\n"
	"    vec3 Nn = normalize(i_wn), V = normalize(S.cam.xyz - i_wp), Ls = S.dir.xyz;\n"
	"    vec3 tc = sat(2.0 * tx.rgb * tf.rgb);\n"
	"    float lum = dot(tc, vec3(0.299, 0.587, 0.114));\n"
	"    float sa = max(tc.r, max(tc.g, tc.b)) - min(tc.r, min(tc.g, tc.b));\n"
	"    float m = smoothstep(0.25, 0.6, lum) * (1.0 - smoothstep(0.08, 0.3, sa));\n" /* bright and grey: metal */
	"    float a2 = spec_a2(mix(0.7, 0.3, m), Nn, SPc.k.w);\n"
	"    vec3 sc = i_sun / max(sat(dot(Nn, Ls)), 0.2);\n"
	"    vec3 f = mix(vec3(0.03), tc * 0.6, m);\n"
	"    float g = spec_ggx(Nn, V, Ls, a2, 1.0);\n" /* (Fresnel's own, tinted below) */
	"    vec3 Hh = normalize(V + Ls);\n"
	"    float fr = pow(1.0 - sat(dot(V, Hh)), 5.0);\n"
	"    vec3 Fr = f + (1.0 - f) * fr;\n"
	"    if (SPc.pad.x > 0.0) c += sc * g * Fr * (SPc.k.x * shv);\n"
	"    else c = 1.0 - (1.0 - c) * exp(-sc * g * Fr * (SPc.k.x * shv));\n"
	"  }\n"
	"#endif\n"
	"  vec4 fog = St[D.state].fog;\n"
	"  if (fog.z > 0.0) c = mix(St[D.state].fog_col.rgb, c, sat((fog.y - i_z) / max(fog.y - fog.x, 1e-6)));\n"
	"  oc = vec4(c, a);\n"
	"}\n"
	"#endif\n";

/*
 * --- shadow casters ---
 *
 * The zone goes into a cascade of its layer (C_CHARS 0): depth alone, or alpha
 * tested as the walk tests it (MODULATE4X GREATER 0x60). Characters go into a
 * layer of theirs (C_CHARS 1), alpha tested as they are drawn. F.M is the
 * layer's matrix. The zone's world matrices are a storage buffer, inst a push
 * constant.
 */
static const char CAST_GLSL[] =
	"#define sat(x) clamp(x, 0.0, 1.0)\n"
	"layout(std140, set = 0, binding = 0) uniform CF { mat4 M; vec4 params; } F;\n" /* params.x: the alpha reference */
	"#if C_CHARS\n"
	"struct CL { vec4 pos, dir, diffuse, ambient, att; };\n"
	"struct CS { mat4 wvp, world; CL light[4]; vec4 ambient, md, ma, me, tf, fog, fog_col; };\n"
	"layout(std430, set = 0, binding = 1) readonly buffer PB { mat4 P[]; };\n"
	"layout(std430, set = 0, binding = 2) readonly buffer SB { CS St[]; };\n"
	"layout(push_constant) uniform CD { vec4 params; uint palette, state, mirror, tex; } D;\n"
	"#else\n"
	"layout(std430, set = 0, binding = 1) readonly buffer WB { mat4 W[]; };\n"
	"layout(push_constant) uniform ZD { uint inst, tex_id, samp_id, pad; } D;\n"
	"#endif\n"
	"#ifdef GFX_VS\n"
	"layout(location = 0) out vec2 o_uv;\n"
	"layout(location = 1) out float o_a;\n"
	"#if C_CHARS\n" SKIN_GLSL "void main() {\n"
	"  vec3 n, p = skin(n);\n"
	"  gl_Position = F.M * (St[D.state].world * vec4(p, 1.0));\n"
	"  CLAMP_Z;\n"
	"  o_uv = uvs[gl_VertexIndex];\n"
	"  o_a = St[D.state].tf.a;\n"
	"}\n"
	"#else\n"
	"layout(std430, set = 0, binding = 3) readonly buffer VB { uint vb[]; };\n"
	"void main() {\n"
	"  uint b = uint(gl_VertexIndex) * 9u;\n"
	"  vec3 pos = uintBitsToFloat(uvec3(vb[b], vb[b + 1u], vb[b + 2u]));\n"
	"  gl_Position = F.M * (W[D.inst] * vec4(pos, 1.0));\n"
	"  CLAMP_Z;\n"
	"  o_uv = uintBitsToFloat(uvec2(vb[b + 7u], vb[b + 8u]));\n"
	"  o_a = unpackUnorm4x8(vb[b + 6u]).w;\n"
	"}\n"
	"#endif\n"
	"#endif\n"
	"#ifdef GFX_FS\n" W_BINDLESS_DECL "layout(location = 0) in vec2 i_uv;\n"
	"layout(location = 1) in float i_a;\n"
	"void main() {\n"
	"#if C_CHARS\n"
	"  float a = sat(4.0 * sat(2.0 * SAMPLE_2D(D.tex & 0xffffu, D.tex >> 16, i_uv).a * i_a) * i_a);\n"
	"  if (!(a * 255.0 > F.params.x)) discard;\n"
	"#else\n"
	"  if (!(sat(4.0 * SAMPLE_2D(D.tex_id, D.samp_id, i_uv).a * i_a) * 255.0 > 96.0)) discard;\n"
	"#endif\n"
	"}\n"
	"#endif\n";

/*
 * The zone's and characters' push-descriptor bindings:
 * - 0: the frame's uniforms (WF; a caster's CF).
 * - 1: the instances, or the bone palettes (a zone caster's world matrices).
 * - 2: the lights, or the characters' states.
 * - 3: vertices. 4: texture. 5: the characters' uvs.
 * - Shadows: 6 uniforms (SH); 7-9 the zone's, characters' and fitted maps; 10
 *   the comparing sampler; 11 the gathering one.
 * - Occlusion: 12 uniforms (AU), 13 the result.
 * - Highlights: 14 uniforms (SP).
 * - Lamps: 15 lamps, 16 tiles, 17 uniforms (LU), 18-19 the characters' and
 *   zone's cubes, 20 the cube faces, 21 their comparing sampler.
 */
enum {
	W_FRAME = 0,
	W_INST = 1,
	W_LIGHTS = 2,
	W_VB = 3,
	W_TEX = 4,
	W_UV = 5,
	W_SH = 6,
	W_ZM = 7,
	W_CM = 8,
	W_CT = 9,
	W_CS = 10,
	W_PS = 11,
	W_AU = 12,
	W_AOT = 13,
	W_SP = 14,
	W_LL = 15,
	W_TL = 16,
	W_LU = 17,
	W_LSM = 18,
	W_ZLSM = 19,
	W_LSMM = 20,
	W_LCS = 21,
	W_GU = 22, /* GI (GI_SHADE_GLSL): uniforms, probe states, atlases */
	W_GPS = 23,
	W_GIR = 24,
	W_GID = 25,
	W_ENV = 26, /* character env-map structs (GfxCharEnv) */
	W_ENV_TEX = 27, /* fallback 2D env map when bindless is off */
	W_ENV_CUBE = 28, /* fallback cube env map when bindless is off */
	W_COUNT = 29,
};

static struct {
	int tried, ok;
	VkDescriptorSetLayout dsl;
	VkPipelineLayout layout;
	struct {
		uint32_t key;
		VkShaderModule m;
	} *mods;
	uint32_t nmod, capmod;
	VkShaderModule cast[2][2]; /* the casters': [stage][C_CHARS] */
	struct {
		uint32_t key[3];
		VkPipeline p;
	} *pipe; /* (grown: each setting's combination is another) */
	uint32_t npipe, cappipe;
} g_world;

static const VkDynamicState WORLD_DYNAMIC[] = {
	VK_DYNAMIC_STATE_VIEWPORT,	     VK_DYNAMIC_STATE_SCISSOR,
	VK_DYNAMIC_STATE_DEPTH_BIAS,	     VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
	VK_DYNAMIC_STATE_CULL_MODE,	     VK_DYNAMIC_STATE_FRONT_FACE,
	VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
	VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
};

static int world_init(void)
{
	if (g_world.tried)
		return g_world.ok;
	g_world.tried = 1;
	VkDescriptorSetLayoutBinding b[W_COUNT];
	const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT |
					VK_SHADER_STAGE_FRAGMENT_BIT;
	b[W_FRAME] = (VkDescriptorSetLayoutBinding){
		W_FRAME, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL
	};
	b[W_INST] = (VkDescriptorSetLayoutBinding){
		W_INST, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, NULL
	};
	b[W_LIGHTS] = (VkDescriptorSetLayoutBinding){
		W_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, NULL
	};
	b[W_VB] = (VkDescriptorSetLayoutBinding){
		W_VB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[W_TEX] = (VkDescriptorSetLayoutBinding){
		W_TEX, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_UV] = (VkDescriptorSetLayoutBinding){
		W_UV, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[W_SH] = (VkDescriptorSetLayoutBinding){
		W_SH, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL
	};
	for (uint32_t i = W_ZM; i <= W_CT; ++i)
		b[i] = (VkDescriptorSetLayoutBinding){
			i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
			VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
	b[W_CS] = (VkDescriptorSetLayoutBinding){ W_CS,
						  VK_DESCRIPTOR_TYPE_SAMPLER, 1,
						  VK_SHADER_STAGE_FRAGMENT_BIT,
						  NULL };
	b[W_PS] = (VkDescriptorSetLayoutBinding){ W_PS,
						  VK_DESCRIPTOR_TYPE_SAMPLER, 1,
						  VK_SHADER_STAGE_FRAGMENT_BIT,
						  NULL };
	b[W_AU] = (VkDescriptorSetLayoutBinding){
		W_AU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL
	};
	b[W_AOT] = (VkDescriptorSetLayoutBinding){
		W_AOT, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_SP] = (VkDescriptorSetLayoutBinding){
		W_SP, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_LL] = (VkDescriptorSetLayoutBinding){
		W_LL, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, NULL
	}; /* (the glows' too) */
	b[W_TL] = (VkDescriptorSetLayoutBinding){
		W_TL, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_LU] = (VkDescriptorSetLayoutBinding){
		W_LU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_LSM] = (VkDescriptorSetLayoutBinding){
		W_LSM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_ZLSM] = (VkDescriptorSetLayoutBinding){
		W_ZLSM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_LSMM] = (VkDescriptorSetLayoutBinding){
		W_LSMM, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_LCS] = (VkDescriptorSetLayoutBinding){
		W_LCS, VK_DESCRIPTOR_TYPE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_GU] = (VkDescriptorSetLayoutBinding){
		W_GU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL
	};
	b[W_GPS] = (VkDescriptorSetLayoutBinding){
		W_GPS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, both, NULL
	};
	b[W_GIR] = (VkDescriptorSetLayoutBinding){
		W_GIR, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, both, NULL
	};
	b[W_GID] = (VkDescriptorSetLayoutBinding){
		W_GID, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, both, NULL
	};
	b[W_ENV] = (VkDescriptorSetLayoutBinding){
		W_ENV, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[W_ENV_TEX] = (VkDescriptorSetLayoutBinding){
		W_ENV_TEX, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[W_ENV_CUBE] = (VkDescriptorSetLayoutBinding){
		W_ENV_CUBE, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	VkDescriptorSetLayoutCreateInfo dl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};
	dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	dl.bindingCount = W_COUNT;
	dl.pBindings = b;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_world.dsl));
	VkDescriptorSetLayout sets[2] = { g_world.dsl, g_bindless.dsl };
	VkPushConstantRange pcr = { both, 0, 64 };
	VkPipelineLayoutCreateInfo pl = {
		VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
	};

	pl.setLayoutCount = g_has_bindless && g_bindless.dsl ? 2 : 1;
	pl.pSetLayouts = sets;
	pl.pushConstantRangeCount = 1;
	pl.pPushConstantRanges = &pcr;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &g_world.layout));
	g_world.ok = g_world.dsl && g_world.layout;
	return g_world.ok;
}

/* The effects a zone or character pipeline has (the GLSL's defines) */
enum {
	WK_PIXEL = 1,
	WK_ATEST = 2,
	WK_SHADOW = 4,
	WK_AO = 8,
	WK_SPEC = 16,
	WK_LAMPS = 32,
	WK_GI = 64,
	WK_ENV = 128,
};

/*
 * One stage of the zone's (chars 0) or characters' (1) functions, compiled on
 * first use. k is WK_*, sv is sh_variant (bits 0..1 soft, 2 chars, 3 band).
 */
static VkShaderModule world_module(int chars, uint32_t k, uint32_t sv,
				   int fragment)
{
	uint32_t mk;
	int bl;
	char d[448];
	VkShaderModule m;

	if (chars)
		k &= ~(uint32_t)(WK_PIXEL | WK_ATEST);
	else
		k &= ~(uint32_t)WK_ENV;
	if (!(k & WK_SHADOW))
		sv = 0;
	mk = (uint32_t)fragment | ((uint32_t)chars << 1) | (k << 2) |
	     (sv << 10);
	for (uint32_t i = 0; i < g_world.nmod; ++i)
		if (g_world.mods[i].key == mk)
			return g_world.mods[i].m;
	if (g_world.nmod == g_world.capmod) {
		g_world.capmod = g_world.capmod ? 2 * g_world.capmod : 64;
		g_world.mods = realloc(g_world.mods,
				       g_world.capmod * sizeof(*g_world.mods));
	}
	bl = g_has_bindless && g_bindless.dsl != VK_NULL_HANDLE;
	snprintf(
		d, sizeof(d),
		"%s#define W_BINDLESS %d\n#define W_PIXEL %d\n#define W_ATEST %d\n"
		"#define W_SHADOW %d\n#define W_SHADOW_SOFT %u\n"
		"#define W_SHADOW_CHARS %u\n#define W_SHADOW_BAND %u\n"
		"#define W_AO %d\n#define W_SPEC %d\n#define W_LAMPS %d\n"
		"#define W_GI %d\n#define W_ENV %d\n",
		bl && fragment ?
			"#extension GL_EXT_nonuniform_qualifier : require\n" :
			"",
		bl, !!(k & WK_PIXEL), !!(k & WK_ATEST), !!(k & WK_SHADOW),
		sv & 3u, (sv >> 2) & 1u, (sv >> 3) & 1u, !!(k & WK_AO),
		!!(k & WK_SPEC), !!(k & WK_LAMPS), !!(k & WK_GI),
		!!(k & WK_ENV));
	m = compile_with(d, chars ? CHARS_GLSL : WORLD_GLSL, fragment);
	if (!m)
		fprintf(stderr,
			"[recomp] gfx: scene renderer %s functions failed\n",
			chars ? "characters'" : "zone's");
	g_world.mods[g_world.nmod].key = mk;
	g_world.mods[g_world.nmod++].m = m;
	return m;
}

/*
 * A pipeline into the current targets: the zone's or the characters', with
 * effects k (WK_*), shadow specialization sv, blended or not.
 */
static VkPipeline world_pipeline(int chars, uint32_t k, uint32_t sv, int blend,
				 GfxTex *depth)
{
	uint32_t df, sf, key[3];
	VkShaderModule vs, fs;
	VkPipeline p = VK_NULL_HANDLE;

	if (!(k & WK_SHADOW))
		sv = 0;
	df = depth ? (uint32_t)depth->vf : 0;
	sf = depth && depth->has_stencil ? df : 0;
	key[0] = (uint32_t)chars | (uint32_t)blend << 1 |
		 (uint32_t)(sf != 0) << 2 | k << 3 | (uint32_t)g_rt->vf << 12;
	key[1] = df;
	key[2] = sv;
	for (uint32_t i = 0; i < g_world.npipe; ++i)
		if (g_world.pipe[i].key[0] == key[0] &&
		    g_world.pipe[i].key[1] == key[1] &&
		    g_world.pipe[i].key[2] == key[2])
			return g_world.pipe[i].p;
	if (g_world.npipe == g_world.cappipe) {
		g_world.cappipe = g_world.cappipe ? 2 * g_world.cappipe : 64;
		g_world.pipe = realloc(g_world.pipe,
				       g_world.cappipe * sizeof(*g_world.pipe));
	}
	vs = world_module(chars, k, sv, 0);
	fs = world_module(chars, k, sv, 1);
	if (vs && fs) {
		VkPipelineColorBlendAttachmentState bs = { 0 };
		bs.colorWriteMask = 0xF;
		if (blend) {
			bs.blendEnable = VK_TRUE;
			bs.srcColorBlendFactor = bs.srcAlphaBlendFactor =
				VK_BLEND_FACTOR_SRC_ALPHA;
			bs.dstColorBlendFactor = bs.dstAlphaBlendFactor =
				VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		}
		p = make_pipeline(
			vs, fs, g_world.layout, &bs, g_rt->vf, (VkFormat)df,
			(VkFormat)sf, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
			VK_POLYGON_MODE_FILL, WORLD_DYNAMIC,
			sizeof WORLD_DYNAMIC / sizeof WORLD_DYNAMIC[0], 0);
	}
	/* A failure is kept too, so it is not retried every draw. */
	g_world.pipe[g_world.npipe].key[0] = key[0],
	g_world.pipe[g_world.npipe].key[1] = key[1],
	g_world.pipe[g_world.npipe].key[2] = key[2];
	g_world.pipe[g_world.npipe++].p = p;
	return p;
}

static void desc_write(VkWriteDescriptorSet *w, uint32_t binding,
		       VkDescriptorType type, const VkDescriptorBufferInfo *bi,
		       const VkDescriptorImageInfo *ii)
{
	*w = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	w->dstBinding = binding;
	w->descriptorCount = 1;
	w->descriptorType = type;
	w->pBufferInfo = bi;
	w->pImageInfo = ii;
}

/* An acceleration structure's write. wa holds it until the push. */
static void as_write(VkWriteDescriptorSet *w, uint32_t binding,
		     VkWriteDescriptorSetAccelerationStructureKHR *wa,
		     const VkAccelerationStructureKHR *as)
{
	*wa = (VkWriteDescriptorSetAccelerationStructureKHR){
		VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR
	};
	wa->accelerationStructureCount = 1, wa->pAccelerationStructures = as;
	desc_write(w, binding, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
		   NULL, NULL);
	w->pNext = wa;
}

/*
 * State shared by the zone's and characters' draws: no stencil, clockwise front
 * faces (D3D's), depth tested as the game tests its zone (LESSEQUAL) when there
 * is depth, no scissor.
 */
static void world_state(GfxTex *depth)
{
	VkCommandBuffer cb = g_cb;
	int32_t none[4] = { 0, 0, 0, 0 };
	set_scissor(none);
	vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
	vkCmdSetDepthTestEnable(cb, depth ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_LESS_OR_EQUAL);
	vkCmdSetDepthBiasEnable(cb, VK_TRUE);
}

/* No distance-field glyphs here: texture packs' _sdf entries are not used. */
int gfx_sdf_supported(void)
{
	return 0;
}

int gfx_world_supported(void)
{
	return atomic_load_explicit(&g_dev_ready, memory_order_acquire) != 0;
}

void gfx_world_time(int pass)
{
	if (!g_dev || !gfx_pass_timing_on())
		return;
	end_pass();
	g_pass_next = pass == 1 ? GFX_PASS_WORLD :
		      pass == 2 ? GFX_PASS_CHARS :
				  -1;
}

/*
 * --- lamps (scene_lamps) ---
 *
 * gfx_lamps hands over the frame's lamps. They are binned into 64-pixel tiles
 * of the scene's viewport at the frame's first zone batch (its camera). The
 * list and tiles live in the frame's ring. See gfx_metal.m.
 */

/*
 * A zone item kept for the lamps' zone cubes at frame end. Its buffer, texture
 * and sampler are held as handles, since the game may destroy the GfxBuf first.
 * The handles live until the frame is done.
 */
typedef struct LampZoneItem {
	VkBuffer vb;
	VkImageView tex; /* alpha tested with it; VK_NULL_HANDLE: depth alone */
	VkSampler samp;
	uint32_t tex_id, samp_id;
	uint32_t first, count, prim, inst;
} LampZoneItem;

static struct {
	GfxWorldLight l[256];
	uint32_t n;
	uint64_t set, binned; /* the frames they were set, binned */
	VkBuffer lb,
		tb; /* lamps (LL), tiles (32 16-bit words: count, indices) */
	VkDeviceSize lo, to, lsz, tsz;
	float lu[12]; /* LU: viewport, tiles, shadows, debug, cubes, taps */
	float vp[16]; /* the camera's view x projection, for the glows */
	float cam[3];
	/*
	 * The characters' shadows from the nearest lamps (scene_lamp_shadows).
	 * Drawn at frame end into one cube per lamp (six layers of lsm) and
	 * read by the next frame. Each keeps its lamp's place to find it again.
	 */
	GfxTex *lsm, *dummy;
	uint32_t lsize, nsh;
	uint32_t lsm_dirty; /* bitmask of lsm layers holding drawn shadows */
	float shpos[4][4]; /* the shadowed lamps' places (w: range) */
	float shm[24][16]; /* their faces' matrices */
	uint64_t sh_serial; /* the frame they were drawn */
	/*
	 * The zone in the same lamps' cubes (zlsm, Depth32F), kept per slot.
	 * At most one slot rebuilds per frame when lamps change or after 600
	 * frames for doors and lifts.
	 */
	GfxTex *zlsm;
	float zpos[4][4];
	uint64_t z_slot_serial[4];
	uint32_t zlsm_dirty; /* bitmask of zlsm layers holding drawn shadows */
	/*
	 * The frame's opaque zone items from every batch, with their world
	 * matrices, for the cubes at frame end
	 */
	LampZoneItem *zi;
	float (*zw)[16];
	uint32_t nzi, czi, nzw, czw;
	uint64_t zc_serial;
} g_lamps;

void gfx_lamps(const GfxWorldLight *l, uint32_t n)
{
	g_lamps.n = n > 256 ? 256 : n;
	if (g_lamps.n)
		memcpy(g_lamps.l, l, g_lamps.n * sizeof *l);
	g_lamps.set = g_serial;
}

/* fixed zone light (scene.c, weather record): the modern fog is a light dust */
static int g_fixed_light;
void gfx_set_fixed_light(int fixed)
{
	g_fixed_light = fixed != 0;
}
static int g_weather =
	-1; /* weather (host64, from packets): ground mist, drift */
void gfx_set_weather(int weather)
{
	g_weather = weather;
}

static void lamp_shadows_draw(const GfxCharFrame *cf,
			      VkDescriptorBufferInfo pal,
			      VkDescriptorBufferInfo st);
static void lamp_zone_cubes(void);

/*
 * --- the scene renderer's sun and moon shadows (gfx_shadow_begin) ---
 *
 * gfx_metal.m's, on Vulkan. Two depth arrays, one cascade per layer:
 * - The zone's: 32-bit and kept. A layer is redrawn only when host/scene.c
 *   says.
 * - The characters': 16-bit, drawn at each frame's end into the first cascades
 *   plus a fitted layer round those near the camera, and read by the next
 *   frame.
 *
 * Casters draw with no culling and a slope bias. Depth is clamped rather than
 * clipped where the device can, so what stands nearer the light than the
 * cascade's box still casts. The receiver side (SHADOW_GLSL) adds a normal
 * offset. The passes go in the frame's command buffer, between the game's.
 */

/* The shadows' uniforms for the draws: SHADOW_GLSL's SH */
typedef struct ShU {
	float m[GFX_SHADOW_CASCADES][16];
	/* reach from the camera, texel, depth range (world units), valid */
	float cas[GFX_SHADOW_CASCADES][4];
	float cbox[GFX_SHADOW_CASCADES]
		  [4]; /* the characters in the map, with a margin */
	float dir[4], cam[4];
	/* cascades, how many are the characters', strength, 1 / size */
	float info[4];
	/*
	 * The characters' layers (last frame's): 0 is fitted round those near
	 * the camera, 1 and on are the first cascades'.
	 */
	float cm[GFX_SHADOW_CASCADES][16];
	/*
	 * World units a texel in the fitted layer (0: none), 1 / its size, the
	 * penumbra's width (1 the sun's), how much the lamps fill the shadow
	 */
	float ctx[4];
	/*
	 * Soft shadows: the light's tan(angular radius) (0: off), the blocker
	 * search's taps, the filter's
	 */
	float pk[4];
	/* toward the light the maps are drawn from (dir: the light itself) */
	float sdir[4];
} ShU;

/*
 * A character's draw as the frame-end shadow passes take it, with its buffers'
 * and texture's handles as they were. The game may free or refill them first;
 * both wait for the frame.
 */
typedef struct ShItem {
	VkBuffer vb, uv, ib;
	VkImageView tex;
	VkSampler samp;
	uint32_t tex_id, samp_id, inst_count;
	uint32_t index_size, first, count, prim, palette, state, mirror;
	float at[3]; /* place in world: first bone through WORLD */
	uintptr_t key;
} ShItem;

static struct {
	int on; /* this batch's draws are shadowed */
	ShU u;
	GfxTex *zmap, *cmap,
		*cmt; /* the zone's layers (kept); the characters' in the first cascades, half size; the fitted one */
	uint32_t size, fsize;
	uint32_t cmap_dirty, cmt_dirty;
	VkPipeline zone[2],
		chars; /* depth alone, alpha tested; the characters' */
	int tried;
	float freach; /* the fitted layer's reach from the camera */
	uint64_t cframe; /* the frame of the last batch */
	uint32_t cdone; /* frame's characters, and those taken so far */
	float near_lo[2],
		near_hi[2]; /* the frame's near characters in cascade 0's map */
	float cbox[GFX_SHADOW_CASCADES]
		  [4]; /* the frame's characters in each cascade's map */
	/*
	 * The frame's characters for the layers drawn at its end: its last
	 * batch (the host's palette and states hold until the next frame) and
	 * every batch's items
	 */
	GfxShadowFrame lf;
	GfxCharFrame lc;
	ShItem *items;
	uint32_t nitems, capitems;
	uint32_t lnch;
	uint64_t lserial;
	/*
	 * Frame-ring palette and state slices kept across batches until
	 * shadow_frame_end runs at frame end.
	 */
	uint64_t lc_serial;
	VkDescriptorBufferInfo lc_pal_bi, lc_st_bi;
	/* Last palette and state upload from gfx_shadow_begin for reuse */
	uint64_t saved_serial;
	const float *saved_pal_ptr;
	const GfxCharState *saved_st_ptr;
	uint32_t saved_nbones, saved_nstate;
	VkDescriptorBufferInfo saved_pal_bi, saved_st_bi;
	/* The layers drawn at a frame's end, read by the next frame */
	struct {
		uint64_t serial; /* the frame they hold */
		uint32_t n; /* cascade layers */
		float cm[2][16]; /* their matrices */
		float cbox[2][4]; /* their characters' boxes, with a margin */
		/* fitted layer's matrix, texel (0 none), half size */
		float tm[16], ttx, chs;
		/*
		 * Where each character's part (vertex buffer and mirror) was.
		 * Open addressing; cap is a power of two.
		 */
		uintptr_t *key;
		float (*at)[3];
		uint32_t cap;
	} lag;
} g_shd;
static uint32_t g_shd_drawn[2]; /* character draws into layers since last log */

static uint32_t sh_variant(int chars)
{
	int hard;
	uint32_t soft, ch, band;

	if (!g_shd.on)
		return 0;
	hard = g_fxs.shadow_soft_q < 0.5f;
	soft = hard ? 0u : (!chars && g_shd.u.pk[0] > 0.0f) ? 2u : 1u;
	ch = (g_shd.u.info[1] > 0.0f || g_shd.u.ctx[0] > 0.0f) ? 1u : 0u;
	band = !chars && g_shd.u.cam[3] > 1.5f ? 1u : 0u;
	return soft | (ch << 2) | (band << 3);
}

static int chars_can_pair(const GfxCharItem *a, const GfxCharItem *b)
{
	return a->vb == b->vb && a->uv == b->uv && a->ib == b->ib &&
	       a->index_size == b->index_size && a->first == b->first &&
	       a->count == b->count && a->prim == b->prim &&
	       a->palette == b->palette && a->state == b->state &&
	       a->tex == b->tex && a->env == b->env &&
	       a->env_tex == b->env_tex &&
	       (a->mirror != 0) != (b->mirror != 0) &&
	       sampler_pack_key(&a->samp) == sampler_pack_key(&b->samp) &&
	       (!a->env || sampler_pack_key(&a->env_samp) ==
				   sampler_pack_key(&b->env_samp));
}

static void char_at(const GfxCharFrame *cf, const GfxCharItem *it, float at[3])
{
	const float *r = cf->palette + 16 * (size_t)it->palette + 12;
	const float *W = cf->state[it->state].world;
	for (int a = 0; a < 3; ++a)
		at[a] = r[0] * W[a] + r[1] * W[4 + a] + r[2] * W[8 + a] +
			W[12 + a];
}

static uint32_t char_hash(uintptr_t k)
{
	return (uint32_t)((k >> 4) * 0x9E3779B97F4A7C15ull >> 32);
}
static uintptr_t char_key(const GfxCharItem *it)
{
	return (uintptr_t)it->vb ^ (uintptr_t)(it->mirror != 0);
}

/*
 * How far a character's part moved since last frame's layers were drawn (where
 * it was, less where it is). Its shadow lookups go back by this, so it is
 * shadowed as it stood then. 0 if it was not there or jumped.
 */
static void char_lag(const GfxCharFrame *cf, const GfxCharItem *it, float d[4])
{
	d[0] = d[1] = d[2] = d[3] = 0.0f;
	if (!g_shd.lag.cap || g_shd.lag.serial + 1 != g_serial)
		return;
	uintptr_t k = char_key(it);
	for (uint32_t h = char_hash(k) & (g_shd.lag.cap - 1);;
	     h = (h + 1) & (g_shd.lag.cap - 1)) {
		if (!g_shd.lag.key[h])
			return;
		if (g_shd.lag.key[h] == k) {
			float now[3];
			char_at(cf, it, now);
			float dx = g_shd.lag.at[h][0] - now[0],
			      dy = g_shd.lag.at[h][1] - now[1],
			      dz = g_shd.lag.at[h][2] - now[2];
			if (dx * dx + dy * dy + dz * dz < 1.0f)
				d[0] = dx, d[1] = dy, d[2] = dz;
			return;
		}
	}
}

/*
 * Takes the host's items [from, nitem) and marks them used this frame, so a
 * later update renames rather than overwrites.
 */
static void shadow_items_add(const GfxCharFrame *cf, uint32_t from)
{
	uint64_t last_pk = 0;
	VkSampler last_sp = VK_NULL_HANDLE;
	uint32_t last_sid = 0;

	if (g_shd.nitems + (cf->nitem - from) > g_shd.capitems)
		g_shd.capitems = (g_shd.nitems + (cf->nitem - from)) * 2,
		g_shd.items = (ShItem *)realloc(
			g_shd.items, g_shd.capitems * sizeof *g_shd.items);
	for (uint32_t i = from; i < cf->nitem; ++i) {
		const GfxCharItem *it = &cf->item[i];
		uint32_t ic = 1;
		uint64_t pk;
		ShItem *o;

		if (!it->vb || !it->uv || !it->ib || !it->tex || !it->count ||
		    it->tex->type != GFX_TEX_2D)
			continue;
		if (i + 1 < cf->nitem && chars_can_pair(it, &cf->item[i + 1])) {
			ic = 2;
			++i;
		}
		it->vb->used = it->uv->used = it->ib->used = it->tex->used =
			g_serial;
		it->tex->rec = g_cb_index;
		o = &g_shd.items[g_shd.nitems++];
		o->vb = it->vb->b, o->uv = it->uv->b, o->ib = it->ib->b,
		o->tex = it->tex->view;
		o->tex_id = bindless_tex_fast(it->tex);
		pk = sampler_pack_key(&it->samp);
		if (pk != last_pk) {
			last_sp = sampler_by_key(&it->samp, pk, &last_sid);
			last_pk = pk;
		}
		o->samp = last_sp;
		o->samp_id = last_sid;
		o->inst_count = ic;
		o->index_size = it->index_size, o->first = it->first,
		o->count = it->count, o->prim = it->prim;
		o->palette = it->palette, o->state = it->state,
		o->mirror = it->mirror;
		char_at(cf, it, o->at);
		o->key = char_key(it);
	}
}

/*
 * A depth array of n layers, size across, cleared to 1. Each layer has an
 * attachment view (attachment_view's face).
 */
static GfxTex *tex_array(VkFormat vf, uint32_t size, uint32_t n)
{
	return tex_make(GFX_TEX_2D, F_D16, size, size, 1, GFX_USE_DEPTH, vf, 1,
			n, 0);
}

/*
 * A caster pipeline: the zone's (chars 0) into Depth32F, with its fragment
 * function if atest; the characters' into Depth16.
 */
static VkPipeline cast_pipeline(int chars, int atest)
{
	VkShaderModule m[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	for (int s = 0; s < 2; ++s) {
		if (s && !atest)
			break;
		VkShaderModule *p = &g_world.cast[s][chars];
		/*
		 * Without depth clamp, a caster nearer the light than the
		 * cascade is flattened onto its near plane instead of clipped.
		 * The cascades are orthographic, so z is the depth.
		 */
		int bl = g_has_bindless && g_bindless.dsl != VK_NULL_HANDLE;
		char d[192];

		snprintf(
			d, sizeof(d),
			"%s#define W_BINDLESS %d\n#define C_CHARS %d\n"
			"#define CLAMP_Z %s\n",
			bl && s ?
				"#extension GL_EXT_nonuniform_qualifier : require\n" :
				"",
			bl, chars,
			g_has_clamp ?
				"" :
				"gl_Position.z = max(gl_Position.z, 0.0)");
		if (!*p)
			*p = compile_with(d, CAST_GLSL, s);
		m[s] = *p;
	}
	if (!m[0] || (atest && !m[1]))
		return VK_NULL_HANDLE;
	return make_pipeline(m[0], m[1], g_world.layout, NULL,
			     VK_FORMAT_UNDEFINED,
			     chars ? VK_FORMAT_D16_UNORM : VK_FORMAT_D32_SFLOAT,
			     VK_FORMAT_UNDEFINED,
			     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
			     VK_POLYGON_MODE_FILL, WORLD_DYNAMIC,
			     sizeof WORLD_DYNAMIC / sizeof WORLD_DYNAMIC[0], 2);
}

static int shadow_init(uint32_t size)
{
	if (!world_init())
		return 0;
	if (!g_shd.tried) {
		g_shd.tried = 1;
		g_shd.zone[0] = cast_pipeline(0, 0);
		g_shd.zone[1] = cast_pipeline(0, 1);
		g_shd.chars = cast_pipeline(1, 1);
		if (!g_has_clamp)
			fprintf(stderr,
				"[recomp] gfx: no depth clamp: the scene renderer's casters nearer the light than a cascade are flattened onto it\n");
	}
	if (!g_shd.zone[0] || !g_shd.zone[1] || !g_shd.chars)
		return 0;
	uint32_t fsz = (uint32_t)g_fxs.scene_shadow_fit_size;
	fsz = fsz < 256 ? 256 : fsz > 4096 ? 4096 : fsz;
	if (g_shd.size != size || g_shd.fsize != fsz || !g_shd.zmap ||
	    !g_shd.cmap || !g_shd.cmt) {
		end_pass(); /* (a pass of the game's may hold them) */
		/* the zone's layers are kept: only a new size redraws them */
		if (g_shd.size != size || !g_shd.zmap)
			gfx_tex_destroy(g_shd.zmap),
				g_shd.zmap = tex_array(VK_FORMAT_D32_SFLOAT,
						       size,
						       GFX_SHADOW_CASCADES);
		gfx_tex_destroy(g_shd.cmap), gfx_tex_destroy(g_shd.cmt);
		g_shd.cmap = tex_array(VK_FORMAT_D16_UNORM, size / 2,
				       GFX_SHADOW_CASCADES);
		g_shd.cmt = tex_array(VK_FORMAT_D16_UNORM, fsz, 1);
		g_shd.cmap_dirty = 0;
		g_shd.cmt_dirty = 0;
		g_shd.size = size;
		g_shd.fsize = fsz;
		g_shd.cframe = 0;
		g_shd.lag.serial = 0;
		g_shd.lserial = 0;
	}
	return g_shd.zmap && g_shd.cmap && g_shd.cmt;
}

/*
 * Opens a depth pass into one layer of a shadow map, cleared, with the casters'
 * state set. y is up, as in set_viewport, so the map's rows match how
 * SHADOW_GLSL reads them. Returns the timestamp index for ts_end. next: a layer
 * after another of the same group, which wrote apart from it and read nothing
 * since, so no barrier is needed.
 */
static int shadow_pass_begin(GfxTex *t, uint32_t layer, int pass, int next)
{
	VkViewport v = { 0, (float)t->h, (float)t->w, -(float)t->h, 0, 1 };
	int ts = pass_open_ex(t, NULL, layer, 0, VK_ATTACHMENT_LOAD_OP_CLEAR,
			      &v, pass, next);
	VkCommandBuffer cb = g_cb;
	vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
	vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
	vkCmdSetDepthTestEnable(cb, VK_TRUE);
	vkCmdSetDepthWriteEnable(cb, VK_TRUE);
	vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_LESS_OR_EQUAL);
	vkCmdSetDepthBiasEnable(cb, VK_TRUE);
	vkCmdSetDepthBias(cb, 0.0f, 0.0f, 2.0f);
	return ts;
}

/*
 * A caster layer's draws (cascades, lamp cubes): its uniforms (W_FRAME: the
 * layer's matrix and alpha reference), the zone instances' matrices or the
 * characters' palette (W_INST) and states (W_LIGHTS), and what the last draw
 * left bound
 */
typedef struct Cast {
	VkDescriptorBufferInfo bi[3];
	float alpha_ref;
	int pipe, topo;
	VkBuffer vb, uv, ib;
	VkIndexType itype;
	VkImageView tex;
	VkSampler samp;
	uint32_t drawn;
} Cast;

/*
 * The layer's uniforms and batch descriptors pushed once per layer. p is bound
 * for every draw (characters), or VK_NULL_HANDLE (zone: chosen per draw).
 */
static void cast_begin(Cast *c, const float *m, float alpha_ref,
		       VkDescriptorBufferInfo inst,
		       VkDescriptorBufferInfo states, VkPipeline p)
{
	VkCommandBuffer cb = g_cb;
	float cu[20];
	VkWriteDescriptorSet w[3];
	uint32_t nw = 0;

	memcpy(cu, m, 64);
	cu[16] = alpha_ref;
	cu[17] = cu[18] = cu[19] = 0.0f;
	c->bi[0] = ring_put(cu, sizeof(cu));
	c->bi[1] = inst;
	c->bi[2] = states;
	c->alpha_ref = alpha_ref;
	c->pipe = c->topo = -1;
	c->drawn = 0;
	c->vb = c->uv = c->ib = VK_NULL_HANDLE;
	c->itype = VK_INDEX_TYPE_MAX_ENUM;
	c->tex = VK_NULL_HANDLE;
	c->samp = VK_NULL_HANDLE;
	if (p)
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	desc_write(&w[nw++], W_FRAME, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
		   &c->bi[0], NULL);
	desc_write(&w[nw++], W_INST, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		   &c->bi[1], NULL);
	if (states.buffer)
		desc_write(&w[nw++], W_LIGHTS,
			   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &c->bi[2], NULL);
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0, nw, w);
	if (g_has_bindless && g_bindless.set)
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					g_world.layout, 1, 1, &g_bindless.set,
					0, NULL);
}

static void cast_topo(Cast *c, uint32_t prim)
{
	int strip = prim == GFX_TRIANGLESTRIP;

	if (strip != c->topo) {
		vkCmdSetPrimitiveTopology(
			g_cb, strip ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP :
				      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		c->topo = strip;
	}
}

/*
 * A zone caster: alpha tested with tex (and samp) if it has one, else depth
 * alone. Only changed per-item descriptors are pushed.
 */
static void cast_zone(Cast *c, VkBuffer vb, VkImageView tex, VkSampler samp,
		      uint32_t tex_id, uint32_t samp_id, uint32_t inst,
		      uint32_t first, uint32_t count, uint32_t prim)
{
	VkCommandBuffer cb = g_cb;
	int at = tex != VK_NULL_HANDLE;
	VkDescriptorBufferInfo vbi = { vb, 0, VK_WHOLE_SIZE };
	VkDescriptorImageInfo ii = { samp, tex,
				     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w[2];
	uint32_t nw = 0;
	uint32_t pc[4] = { inst, tex_id, samp_id, 0 };

	if (at != c->pipe) {
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
				  g_shd.zone[at]);
		c->pipe = at;
	}
	cast_topo(c, prim);
	if (vb != c->vb) {
		desc_write(&w[nw++], W_VB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &vbi, NULL);
		c->vb = vb;
	}
	if (at && !g_has_bindless && (tex != c->tex || samp != c->samp)) {
		desc_write(&w[nw++], W_TEX,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &ii);
		c->tex = tex;
		c->samp = samp;
	}
	if (nw)
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0,
		       nw, w);
	vkCmdPushConstants(cb, g_world.layout,
			   VK_SHADER_STAGE_VERTEX_BIT |
				   VK_SHADER_STAGE_FRAGMENT_BIT,
			   0, sizeof(pc), pc);
	vkCmdDraw(cb, vertex_count(prim, count), 1, first, 0);
	++c->drawn;
}

/* A character caster (g_shd.chars bound by cast_begin) */
static void cast_char(Cast *c, const ShItem *it)
{
	VkCommandBuffer cb = g_cb;
	VkDescriptorBufferInfo vbi = { it->vb, 0, VK_WHOLE_SIZE },
			       ubi = { it->uv, 0, VK_WHOLE_SIZE };
	VkDescriptorImageInfo ii = { it->samp, it->tex,
				     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w[3];
	uint32_t nw = 0;
	struct {
		float params[4];
		uint32_t palette, state, mirror, tex;
	} pc = { { c->alpha_ref, 0.0f, 0.0f, 0.0f },
		 it->palette,
		 it->state,
		 it->mirror,
		 (it->samp_id << 16) | (it->tex_id & 0xffffu) };
	VkIndexType itype = it->index_size == 4 ? VK_INDEX_TYPE_UINT32 :
						  VK_INDEX_TYPE_UINT16;

	cast_topo(c, it->prim);
	if (it->vb != c->vb) {
		desc_write(&w[nw++], W_VB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &vbi, NULL);
		c->vb = it->vb;
	}
	if (it->uv != c->uv) {
		desc_write(&w[nw++], W_UV, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &ubi, NULL);
		c->uv = it->uv;
	}
	if (!g_has_bindless && (it->tex != c->tex || it->samp != c->samp)) {
		desc_write(&w[nw++], W_TEX,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &ii);
		c->tex = it->tex;
		c->samp = it->samp;
	}
	if (nw)
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0,
		       nw, w);
	vkCmdPushConstants(cb, g_world.layout,
			   VK_SHADER_STAGE_VERTEX_BIT |
				   VK_SHADER_STAGE_FRAGMENT_BIT,
			   0, sizeof(pc), &pc);
	if (it->ib != c->ib || itype != c->itype) {
		vkCmdBindIndexBuffer(cb, it->ib, 0, itype);
		c->ib = it->ib;
		c->itype = itype;
	}
	vkCmdDrawIndexed(cb, vertex_count(it->prim, it->count), it->inst_count,
			 it->first, 0, 0);
	++c->drawn;
}

struct sort_key {
	uint64_t key;
	uint32_t idx;
};

static void sort_keys(struct sort_key *a, uint32_t n)
{
	uint32_t lo_s[64], hi_s[64];
	int sp = 0;

	if (n < 2)
		return;
	lo_s[sp] = 0;
	hi_s[sp++] = n;
	while (sp) {
		uint32_t lo = lo_s[--sp], hi = hi_s[sp];

		while (hi - lo > 16) {
			uint32_t mid = lo + ((hi - lo) >> 1);
			uint64_t piv;
			uint32_t i, j, left, right;

			if (a[mid].key < a[lo].key) {
				struct sort_key t = a[lo];

				a[lo] = a[mid];
				a[mid] = t;
			}
			if (a[hi - 1].key < a[lo].key) {
				struct sort_key t = a[lo];

				a[lo] = a[hi - 1];
				a[hi - 1] = t;
			}
			if (a[hi - 1].key < a[mid].key) {
				struct sort_key t = a[mid];

				a[mid] = a[hi - 1];
				a[hi - 1] = t;
			}
			piv = a[mid].key;
			i = lo;
			j = hi - 1;
			for (;;) {
				struct sort_key t;

				while (a[++i].key < piv)
					;
				while (a[--j].key > piv)
					;
				if (i >= j)
					break;
				t = a[i];
				a[i] = a[j];
				a[j] = t;
			}
			left = j + 1 - lo;
			right = hi - (j + 1);
			if (left > right) {
				lo_s[sp] = lo;
				hi_s[sp++] = j + 1;
				lo = j + 1;
			} else {
				lo_s[sp] = j + 1;
				hi_s[sp++] = hi;
				hi = j + 1;
			}
		}
		for (uint32_t i = lo + 1; i < hi; ++i) {
			struct sort_key v = a[i];
			uint32_t j = i;

			while (j > lo && a[j - 1].key > v.key) {
				a[j] = a[j - 1];
				--j;
			}
			a[j] = v;
		}
	}
}

/* Redraws one cascade of the zone's layer. */
static uint32_t shadow_zone(const GfxShadowFrame *f)
{
	int ts = shadow_pass_begin(g_shd.zmap, (uint32_t)f->redraw,
				   GFX_PASS_SHADOW_ZONE, 0);
	Cast c = { { { 0 } } };

	if (f->nitem && f->nworld) {
		static struct sort_key *ord;
		static uint32_t ocap;
		uint32_t no = 0;
		VkDescriptorBufferInfo none = { 0 };

		uint64_t last_pk = 0;
		VkSampler last_sp = VK_NULL_HANDLE;
		uint32_t last_sid = 0;

		if (f->nitem > ocap) {
			ocap = f->nitem < 1024 ? 1024 : f->nitem * 2;
			ord = (struct sort_key *)realloc(ord,
							 ocap * sizeof(*ord));
		}
		for (uint32_t i = 0; i < f->nitem; ++i) {
			const GfxWorldItem *it = &f->item[i];
			GfxTex *tex = it->tex ? it->tex : g_white2d;
			int at;
			uint64_t vb_h, tid;

			if (!it->vb || !it->count || it->inst >= f->nworld)
				continue;
			at = (it->flags & GFX_WORLD_ATEST) && tex &&
			     tex->type == GFX_TEX_2D;
			vb_h = ((uintptr_t)it->vb->b >> 4) & 0xffffffffull;
			tid = at ? (uint64_t)bindless_tex_fast(tex) : 0;
			ord[no].key = ((uint64_t)at << 62) |
				      ((uint64_t)(it->prim == GFX_TRIANGLESTRIP)
				       << 61) |
				      (vb_h << 20) | (tid & 0xfffffull);
			ord[no++].idx = i;
		}
		sort_keys(ord, no);
		cast_begin(&c, f->c[f->redraw].lmat, 0.0f,
			   ring_put(f->world, (size_t)f->nworld * 64), none,
			   VK_NULL_HANDLE);
		for (uint32_t k = 0; k < no; ++k) {
			const GfxWorldItem *it = &f->item[ord[k].idx];
			GfxTex *tex = it->tex ? it->tex : g_white2d;
			int at = (it->flags & GFX_WORLD_ATEST) && tex &&
				 tex->type == GFX_TEX_2D;
			uint32_t tid = 0, sid = 0;
			VkSampler sp = VK_NULL_HANDLE;

			if (at) {
				uint64_t pk = sampler_pack_key(&it->samp);

				tex->used = g_serial;
				tex->rec = g_cb_index;
				tid = bindless_tex_fast(tex);
				if (pk != last_pk) {
					last_sp = sampler_by_key(&it->samp, pk,
								 &last_sid);
					last_pk = pk;
				}
				sp = last_sp;
				sid = last_sid;
			}
			it->vb->used = g_serial;
			cast_zone(&c, it->vb->b,
				  at ? tex->view : VK_NULL_HANDLE, sp, tid, sid,
				  it->inst, it->first, it->count, it->prim);
		}
	}
	pass_close(ts);
	return c.drawn;
}

/*
 * Draws the frame's taken characters into a characters' map (tex), into the
 * layers of mats. Skips empty layers whose dirty bit is already clear.
 */
static void shadow_chars_pass(const GfxCharFrame *cf,
			      VkDescriptorBufferInfo pal,
			      VkDescriptorBufferInfo st, const float *cam,
			      GfxTex *tex, uint32_t *dirty_mask,
			      const float (*mats)[16], uint32_t nmat,
			      const float *reach)
{
	const float *M = mats[0];
	float lim = 1.0f +
		    2.0f * sqrtf(M[0] * M[0] + M[4] * M[4] +
				 M[8] * M[8]); /* the square plus two units */
	float far2 = g_fxs.scene_shadow_char_far * g_fxs.scene_shadow_char_far;
	static uint32_t *list;
	static uint32_t lcap;
	int opened = 0;

	if (g_shd.nitems > lcap) {
		lcap = g_shd.nitems < 512 ? 512 : g_shd.nitems * 2;
		list = (uint32_t *)realloc(list, lcap * sizeof(*list));
	}
	for (uint32_t layer = 0; layer < nmat; ++layer) {
		uint32_t nl = 0;
		int ts;
		Cast c;

		for (uint32_t i = 0; i < g_shd.nitems; ++i) {
			const float *r = g_shd.items[i].at;

			if (!reach) {
				if (fabsf(r[0] * M[0] + r[1] * M[4] +
					  r[2] * M[8] + M[12]) > lim ||
				    fabsf(r[0] * M[1] + r[1] * M[5] +
					  r[2] * M[9] + M[13]) > lim)
					continue;
			} else {
				float dx = r[0] - cam[0], dy = r[1] - cam[1],
				      dz = r[2] - cam[2],
				      d2 = dx * dx + dy * dy + dz * dz;
				uint32_t base = 0;

				if (d2 > far2)
					continue;
				while (base < nmat &&
				       d2 > (reach[base] + 3.0f) *
						       (reach[base] + 3.0f))
					++base;
				if (base >= nmat || layer < base ||
				    layer > base + 1)
					continue;
			}
			list[nl++] = i;
		}
		if (!nl) {
			if (!((*dirty_mask >> layer) & 1u))
				continue;
			ts = shadow_pass_begin(tex, layer,
					       GFX_PASS_SHADOW_CHARS, opened);
			pass_close(ts);
			opened = 1;
			*dirty_mask &= ~(1u << layer);
			continue;
		}
		ts = shadow_pass_begin(tex, layer, GFX_PASS_SHADOW_CHARS,
				       opened);
		opened = 1;
		cast_begin(&c, mats[layer], cf->alpha_ref, pal, st,
			   g_shd.chars);
		for (uint32_t k = 0; k < nl; ++k)
			cast_char(&c, &g_shd.items[list[k]]);
		pass_close(ts);
		*dirty_mask |= 1u << layer;
		g_shd_drawn[!reach] += c.drawn;
	}
}

/*
 * A fitted layer round the near characters (extent lo..hi in cascade 0's map,
 * M). Its square is rounded up to a power of two and kept in *hs until they
 * outgrow it or fit in a third of it. Its center sits on whole texels, so it
 * holds still while the characters do. 0 when there are none.
 */
static int shadow_fit(const float *M, const float lo[2], const float hi[2],
		      float *hs_kept, float tm[16], float *ttx)
{
	if (!(lo[0] <= hi[0] && lo[1] <= hi[1]))
		return 0;
	float half0 =
		1.0f / sqrtf(M[0] * M[0] + M[4] * M[4] +
			     M[8] * M[8]); /* cascade 0's half size, world */
	/* a 1.5 unit margin (the places are hips and feet), 2 at least */
	float m = 1.5f / half0, minhs = 2.0f / half0;
	float e = 0.5f * fmaxf(hi[0] - lo[0], hi[1] - lo[1]) + m;
	float hs = *hs_kept > 0.0f ? *hs_kept : 1.0f;
	if (e > hs || e < hs * (1.0f / 3.0f))
		hs = exp2f(ceilf(log2f(fmaxf(e, minhs))));
	hs = hs > 1.0f ? 1.0f : hs < minhs ? minhs : hs;
	*hs_kept = hs;
	float tq = 2.0f * hs /
		   (float)g_shd.fsize; /* a texel, in cascade 0's map */
	float cx = roundf(0.5f * (lo[0] + hi[0]) / tq) * tq,
	      cy = roundf(0.5f * (lo[1] + hi[1]) / tq) * tq;
	memcpy(tm, M, 64);
	for (int r = 0; r < 4; ++r)
		tm[4 * r] = M[4 * r] / hs, tm[4 * r + 1] = M[4 * r + 1] / hs;
	tm[12] = (M[12] - cx) / hs, tm[13] = (M[13] - cy) / hs;
	*ttx = 2.0f * hs * half0 / (float)g_shd.fsize;
	return 1;
}

/*
 * Draws the characters' layers at frame end, after all its draws, from all of
 * the frame's characters: the first cascades (half size) and a fitted one round
 * those near the camera. The next frame's zone reads them, since its draws come
 * before any character is known. So do its characters beyond the near ones, a
 * frame late.
 */
static void shadow_frame_end(void)
{
	if (g_shd.lserial != g_serial || !g_shd.cmap || !g_shd.lnch)
		return;
	const GfxShadowFrame *f = &g_shd.lf;
	uint32_t n = g_shd.lnch < 2 ? g_shd.lnch : 2;
	float reach[2];
	for (uint32_t i = 0; i < n; ++i) {
		const float *C = f->c[i].lmat;
		memcpy(g_shd.lag.cm[i], C, 64);
		reach[i] = f->c[i].radius;
		float mi = 2.5f * sqrtf(C[0] * C[0] + C[4] * C[4] +
					C[8] * C[8]); /* two and a half units */
		g_shd.lag.cbox[i][0] = g_shd.cbox[i][0] - mi,
		g_shd.lag.cbox[i][1] = g_shd.cbox[i][1] - mi;
		g_shd.lag.cbox[i][2] = g_shd.cbox[i][2] + mi,
		g_shd.lag.cbox[i][3] = g_shd.cbox[i][3] + mi;
	}
	g_shd.lag.n = n, g_shd.lag.ttx = 0.0f;
	if (g_fxs.scene_shadow_fit > 0.0f)
		shadow_fit(f->c[0].lmat, g_shd.near_lo, g_shd.near_hi,
			   &g_shd.lag.chs, g_shd.lag.tm, &g_shd.lag.ttx);
	/* Where each part is, for the next frame's lookups */
	{
		uint32_t cap = 64;

		while (cap < 4 * g_shd.nitems)
			cap *= 2;
		if (cap > g_shd.lag.cap) {
			free(g_shd.lag.key);
			free(g_shd.lag.at);
			g_shd.lag.key = (uintptr_t *)malloc(
				cap * sizeof(*g_shd.lag.key));
			g_shd.lag.at = (float (*)[3])malloc(
				cap * sizeof(*g_shd.lag.at));
			g_shd.lag.cap = cap;
		}
	}
	memset(g_shd.lag.key, 0, g_shd.lag.cap * sizeof(*g_shd.lag.key));
	for (uint32_t i = 0; i < g_shd.nitems; ++i) {
		for (uint32_t p = 0; p < g_shd.items[i].inst_count; ++p) {
			uintptr_t k = g_shd.items[i].key ^ (uintptr_t)p;
			uint32_t h = char_hash(k) & (g_shd.lag.cap - 1);

			while (g_shd.lag.key[h] && g_shd.lag.key[h] != k)
				h = (h + 1) & (g_shd.lag.cap - 1);
			g_shd.lag.key[h] = k;
			memcpy(g_shd.lag.at[h], g_shd.items[i].at, 12);
		}
	}
	/*
	 * Sort character casters once by topology, buffers, and texture so
	 * every cascade layer and lamp cube face reuses bindings across actors.
	 */
	if (g_shd.nitems > 1) {
		static struct sort_key *sord;
		static ShItem *stmp;
		static uint32_t scap;

		if (g_shd.nitems > scap) {
			scap = g_shd.nitems < 512 ? 512 : g_shd.nitems * 2;
			sord = (struct sort_key *)realloc(sord,
							  scap * sizeof(*sord));
			stmp = (ShItem *)realloc(stmp, scap * sizeof(*stmp));
		}
		for (uint32_t i = 0; i < g_shd.nitems; ++i) {
			const ShItem *it = &g_shd.items[i];
			uint64_t vbh = ((uintptr_t)it->vb >> 4) & 0xffffffull;
			uint64_t uvh = ((uintptr_t)it->uv >> 4) & 0xfffull;
			uint64_t ibh = ((uintptr_t)it->ib >> 4) & 0x3fffull;

			sord[i].key = ((uint64_t)(it->prim == GFX_TRIANGLESTRIP)
				       << 63) |
				      (vbh << 39) | (uvh << 27) | (ibh << 13) |
				      (it->tex_id & 0x1fffull);
			sord[i].idx = i;
		}
		sort_keys(sord, g_shd.nitems);
		for (uint32_t i = 0; i < g_shd.nitems; ++i)
			stmp[i] = g_shd.items[sord[i].idx];
		memcpy(g_shd.items, stmp, g_shd.nitems * sizeof(*stmp));
	}
	cmd();
	if (g_shd.lc_serial == g_serial && g_shd.lc_pal_bi.buffer &&
	    g_shd.lc_st_bi.buffer) {
		const GfxCharFrame *cf = &g_shd.lc;
		VkDescriptorBufferInfo pal = g_shd.lc_pal_bi;
		VkDescriptorBufferInfo st = g_shd.lc_st_bi;

		shadow_chars_pass(cf, pal, st, f->cam, g_shd.cmap,
				  &g_shd.cmap_dirty,
				  (const float (*)[16])g_shd.lag.cm, n, reach);
		if (g_shd.lag.ttx > 0.0f)
			shadow_chars_pass(cf, pal, st, f->cam, g_shd.cmt,
					  &g_shd.cmt_dirty,
					  (const float (*)[16])g_shd.lag.tm, 1,
					  NULL);
		lamp_shadows_draw(cf, pal, st);
	}
	lamp_zone_cubes();
	g_shd.lag.serial = g_serial;
	g_shd.lserial = 0;
	g_shd.nitems =
		0; /* (the handles were the frame's: the next takes its own) */
}

void gfx_shadow_begin(const GfxShadowFrame *f)
{
	g_shd.on = 0;
	if (!g_dev || !f || f->dir[3] <= 0.0f || !f->size || !f->ncascades)
		return;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	if (!shadow_init(f->size))
		return;
	ShU *u = &g_shd.u;
	memset(u, 0, sizeof *u);
	uint32_t nc = f->ncascades < GFX_SHADOW_CASCADES ? f->ncascades :
							   GFX_SHADOW_CASCADES;
	for (uint32_t i = 0; i < nc; ++i) {
		memcpy(u->m[i], f->c[i].lmat, 64);
		u->cas[i][0] = f->c[i].radius, u->cas[i][1] = f->c[i].texel,
		u->cas[i][2] = f->c[i].depth;
		u->cas[i][3] = f->c[i].valid ? 1.0f : 0.0f;
	}
	memcpy(u->dir, f->dir, 16), memcpy(u->cam, f->cam, 16);
	memcpy(u->sdir, f->sdir, 16);
	uint32_t nch = f->chars && f->chars->nitem && f->chars->nbones &&
				       f->c[0].valid ?
			       (f->nchar < nc ? f->nchar : nc) :
			       0;
	/*
	 * Characters' shadows. A frame has a batch for each run of the game's
	 * draws between the scene renderer's (several in a crowd), and the
	 * zone's come before any character is known. So the characters' layers
	 * are drawn at frame end from all batches (shadow_frame_end) and read
	 * by the next frame: the zone a frame late, each character as it stood
	 * then (char_lag). Here each batch's new characters are taken.
	 */
	int first = g_shd.cframe != g_serial;
	if (first || (f->chars && f->chars->nitem < g_shd.cdone)) {
		g_shd.near_lo[0] = g_shd.near_lo[1] = 1e30f,
		g_shd.near_hi[0] = g_shd.near_hi[1] = -1e30f;
		for (int i = 0; i < GFX_SHADOW_CASCADES; ++i)
			g_shd.cbox[i][0] = g_shd.cbox[i][1] = 1e30f,
			g_shd.cbox[i][2] = g_shd.cbox[i][3] = -1e30f;
		g_shd.cdone = 0;
		g_shd.nitems = 0;
	}
	g_shd.cframe = g_serial;
	g_shd.freach = fminf(f->c[0].radius,
			     fmaxf(g_fxs.scene_shadow_fit_reach, 0.0f));
	uint32_t from = g_shd.nitems;
	if (nch) {
		float reach2 = g_shd.freach * g_shd.freach;
		/*
		 * This batch's characters into the boxes: the near ones'
		 * extent, and each cascade's box by their places. The margins
		 * take the rest.
		 */
		shadow_items_add(f->chars, g_shd.cdone);
		for (uint32_t k = from; k < g_shd.nitems; ++k) {
			const float *p = g_shd.items[k].at;
			float dx = p[0] - f->cam[0], dy = p[1] - f->cam[1],
			      dz = p[2] - f->cam[2];
			int near = dx * dx + dy * dy + dz * dz <= reach2;
			for (uint32_t i = 0; i < nch; ++i) {
				const float *C = f->c[i].lmat;
				for (int a = 0; a < 2; ++a) {
					float q = p[0] * C[a] +
						  p[1] * C[4 + a] +
						  p[2] * C[8 + a] + C[12 + a];
					g_shd.cbox[i][a] =
						q < g_shd.cbox[i][a] ?
							q :
							g_shd.cbox[i][a];
					g_shd.cbox[i][2 + a] =
						q > g_shd.cbox[i][2 + a] ?
							q :
							g_shd.cbox[i][2 + a];
					if (i == 0 && near)
						g_shd.near_lo[a] =
							q < g_shd.near_lo[a] ?
								q :
								g_shd.near_lo[a],
						g_shd.near_hi[a] =
							q > g_shd.near_hi[a] ?
								q :
								g_shd.near_hi[a];
				}
			}
		}
		g_shd.cdone = f->chars->nitem;
		g_shd.lf = *f;
		g_shd.lf.world = NULL;
		g_shd.lf.item = NULL;
		g_shd.lc = *f->chars;
		g_shd.lc.palette = NULL;
		g_shd.lc.state = NULL;
		g_shd.lc.item = NULL;
		g_shd.lc.env = NULL;
		g_shd.lf.chars = &g_shd.lc;
		g_shd.lnch = nch;
		g_shd.lserial = g_serial;
		if (f->chars->nbones && f->chars->nstate && f->chars->palette &&
		    f->chars->state) {
			g_shd.lc_pal_bi =
				ring_put(f->chars->palette,
					 (size_t)f->chars->nbones * 64);
			g_shd.lc_st_bi = ring_put(f->chars->state,
						  (size_t)f->chars->nstate *
							  sizeof(GfxCharState));
			g_shd.lc_serial = g_serial;
			g_shd.saved_serial = g_serial;
			g_shd.saved_pal_ptr = f->chars->palette;
			g_shd.saved_st_ptr = f->chars->state;
			g_shd.saved_nbones = f->chars->nbones;
			g_shd.saved_nstate = f->chars->nstate;
			g_shd.saved_pal_bi = g_shd.lc_pal_bi;
			g_shd.saved_st_bi = g_shd.lc_st_bi;
		}
	} else if (f->chars && g_shd.lserial == g_serial) {
		g_shd.lc = *f->chars;
		g_shd.lc.palette = NULL;
		g_shd.lc.state = NULL;
		g_shd.lc.item = NULL;
		g_shd.lc.env = NULL;
		if (f->chars->nbones && f->chars->nstate && f->chars->palette &&
		    f->chars->state) {
			g_shd.lc_pal_bi =
				ring_put(f->chars->palette,
					 (size_t)f->chars->nbones * 64);
			g_shd.lc_st_bi = ring_put(f->chars->state,
						  (size_t)f->chars->nstate *
							  sizeof(GfxCharState));
			g_shd.lc_serial = g_serial;
			g_shd.saved_serial = g_serial;
			g_shd.saved_pal_ptr = f->chars->palette;
			g_shd.saved_st_ptr = f->chars->state;
			g_shd.saved_nbones = f->chars->nbones;
			g_shd.saved_nstate = f->chars->nstate;
			g_shd.saved_pal_bi = g_shd.lc_pal_bi;
			g_shd.saved_st_bi = g_shd.lc_st_bi;
		}
	}
	if (f->redraw >= 0 && f->redraw < (int32_t)nc)
		shadow_zone(f); /* between the game's draws; resumed after */
	/* The characters' layers they read: last frame's, if it drew them */
	if (g_shd.lag.serial && g_shd.lag.serial + 1 == g_serial) {
		memcpy(u->cm[0], g_shd.lag.tm, 64);
		for (uint32_t i = 0; i < g_shd.lag.n; ++i)
			memcpy(u->cm[1 + i], g_shd.lag.cm[i], 64),
				memcpy(u->cbox[i], g_shd.lag.cbox[i], 16);
		u->info[1] = (float)g_shd.lag.n, u->ctx[0] = g_shd.lag.ttx;
	}
	u->ctx[1] = 1.0f / (float)g_shd.fsize,
	u->ctx[2] = f->soft > 1.0f ? f->soft : 1.0f;
	u->ctx[3] = fmaxf(g_fxs.shadow_fill, 0.0f);
	{
		int hard = g_fxs.shadow_soft_q < 0.5f;
		int hq = g_fxs.shadow_soft_q >= 1.5f;

		u->pk[0] = hard ? 0.0f : f->soft_tan;
		u->pk[1] = hq ? 4.0f : 2.0f;
		u->pk[2] = hq ? 16.0f : 8.0f;
		u->pk[3] = 0.0f; /* gathers, compares */
	}
	u->info[0] = (float)nc, u->info[2] = f->strength,
	u->info[3] = 1.0f / (float)f->size;
	g_shd.on = 1;
	if (gfx_profiling) {
		g_prof.draw_ns += gfx_now_ns() - t0;
		static uint64_t last;
		static uint32_t calls;
		++calls;
		uint64_t now = gfx_now_ns();
		if (!last)
			last = now;
		if (now - last > 2000000000ull) {
			fprintf(stderr,
				"[recomp] gfx: scene shadows: %u batches, %.1f/%.1f character draws a batch into the cascades/fitted layer\n",
				calls,
				calls ? (double)g_shd_drawn[0] / calls : 0.0,
				calls ? (double)g_shd_drawn[1] / calls : 0.0);
			last = now, calls = 0,
			g_shd_drawn[0] = g_shd_drawn[1] = 0;
		}
	}
}

/*
 * The shadows' bindings for a draw (6-11), with their uniforms in bi. Returns
 * the number of writes.
 */
static uint32_t shadow_writes(VkWriteDescriptorSet *w,
			      const VkDescriptorBufferInfo *bi,
			      VkDescriptorImageInfo ii[5])
{
	ii[0] = (VkDescriptorImageInfo){
		VK_NULL_HANDLE, g_shd.zmap->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	ii[1] = (VkDescriptorImageInfo){
		VK_NULL_HANDLE, g_shd.cmap->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	ii[2] = (VkDescriptorImageInfo){
		VK_NULL_HANDLE, g_shd.cmt->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	ii[3] = (VkDescriptorImageInfo){ g_cmp_samp, VK_NULL_HANDLE,
					 VK_IMAGE_LAYOUT_UNDEFINED };
	ii[4] = (VkDescriptorImageInfo){ g_near_samp, VK_NULL_HANDLE,
					 VK_IMAGE_LAYOUT_UNDEFINED };
	desc_write(&w[0], W_SH, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bi, NULL);
	desc_write(&w[1], W_ZM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NULL, &ii[0]);
	desc_write(&w[2], W_CM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NULL, &ii[1]);
	desc_write(&w[3], W_CT, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NULL, &ii[2]);
	desc_write(&w[4], W_CS, VK_DESCRIPTOR_TYPE_SAMPLER, NULL, &ii[3]);
	desc_write(&w[5], W_PS, VK_DESCRIPTOR_TYPE_SAMPLER, NULL, &ii[4]);
	g_shd.zmap->used = g_shd.cmap->used = g_shd.cmt->used = g_serial;
	return 6;
}

/* Puts the shadows' uniforms into the ring if the batch is shadowed. */
static int shadow_uniforms(VkDescriptorBufferInfo *bi)
{
	if (!g_shd.on)
		return 0;
	static RingSame k;
	*bi = ring_same(&k, &g_shd.u, sizeof g_shd.u);
	return 1;
}

/*
 * A camera cut (see gfx_metal.m's cam_cut_note): the view jumped (first person
 * and back, a cutscene, a warp). The camera moved more than two units or turned
 * more than 25 degrees since the last frame with a view. The scene renderer's
 * occlusion starts afresh rather than show the last view's for a frame.
 */
static uint64_t g_cam_cut; /* the last frame found to be a cut */
static uint64_t g_cam_seen; /* the last frame that noted a view */
static float g_cam_last[16];
static void cam_cut_note(const float *view)
{
	if (g_cam_seen == g_serial)
		return;
	int cut = !g_cam_seen || g_cam_seen + 1 < g_serial;
	if (!cut) {
		float a[16], b[16];
		if (gfx_mat_inverse(a, view) &&
		    gfx_mat_inverse(b, g_cam_last)) {
			float dx = a[12] - b[12], dy = a[13] - b[13],
			      dz = a[14] - b[14];
			float f = a[8] * b[8] + a[9] * b[9] +
				  a[10] * b[10]; /* the view's z axes' cosine */
			cut = dx * dx + dy * dy + dz * dz > 4.0f || f < 0.906f;
		}
	}
	if (cut)
		g_cam_cut = g_serial;
	memcpy(g_cam_last, view, 64);
	g_cam_seen = g_serial;
}
static int cam_cut(void)
{
	return g_cam_cut == g_serial;
}

/*
 * --- the scene renderer's bounce light ---
 *
 * Its state (gfx_gi_zone, gfx_gi_frame, and the kernels further on, near the
 * ray tracing helpers), and what the zone's and characters' draws bind of it.
 */
#define GI_IRR 6 /* texels across a probe's irradiance map, inside its border */
#define GI_DIS 14 /* its distance map's */

/* GI_GLSL's GU */
typedef struct GiU {
	/*
	 * x 1: looked up per pixel (scene 2). y 1: the shadows' zone layer is
	 * there. w: world units between probes.
	 */
	float org[4];
	int32_t base[4]; /* the grid's lowest cell; w 1 if the grid exists */
	int32_t dims[4]; /* cells each way; w all of them */
	/*
	 * Strength, the sky share's hold on the ambient, debug, the shading's
	 * normal offset
	 */
	float k[4];
	float inv[4]; /* 1 / atlas sizes: irradiance w h, distance w h */
	/*
	 * Ray reach, hysteresis, the earlier bounces' weight, the ambient's
	 * weight at a hit
	 */
	float tr[4];
	/* rays a probe, 1 in N probes traced an update, phase, lamps */
	uint32_t n[4];
	float sun_dir[4], sun_col[4], sun2_dir[4], sun2_col[4], amb[4];
	float rot[16]; /* this update's rays' rotation (columns) */
} GiU;

static struct {
	int tried, ok;
	VkDescriptorSetLayout dsl;
	VkPipelineLayout layout;
	VkPipeline flatten, scroll, trace, birr, bdis;
	VkQueryPool csize; /* the zone's structure's compacted size */
	VkSampler rep; /* zone textures for flattening (repeat, mips) */
	GfxTex *nozm; /* bound for the shadows' zone layer when there is none */
	/*
	 * The zone: its triangles' colors and normals, one structure over them,
	 * and one instance of it at the top
	 */
	RtBuf attr, blas_buf, tlas_buf, inst;
	VkAccelerationStructureKHR blas, tlas;
	uint32_t ntri;
	/*
	 * The probes: the irradiance and distance atlases, their states, cells,
	 * and an update's rays
	 */
	GfxTex *irr, *dis;
	RtBuf ps, pc, rb;
	int clear; /* ps and pc zeroed before the next update */
	int scrolled; /* last_base holds the grid origin already scrolled */
	int32_t last_base[3];
	uint32_t quality;
	uint32_t failed; /* qualities that failed, a bit each: not retried */
	uint64_t updated; /* the frame they were last traced */
	uint32_t phase;
	uint32_t seed;
	int on; /* this batch's zone and characters take the bounce light */
	GiU u;
} g_gi;

/*
 * Puts the bounce light's uniforms for a batch into the ring (*bi). 0 when off.
 */
static int gi_uniforms(VkDescriptorBufferInfo *bi)
{
	if (!g_gi.on)
		return 0;
	static RingSame k;
	*bi = ring_same(&k, &g_gi.u, sizeof g_gi.u);
	return 1;
}

/*
 * Its bindings (W_GU..W_GID). bi[0] holds its uniforms; bi[1] is set here (the
 * probes' states). Returns the number of writes.
 */
static uint32_t gi_writes(VkWriteDescriptorSet *w, VkDescriptorBufferInfo bi[2],
			  VkDescriptorImageInfo ii[2])
{
	bi[1] = (VkDescriptorBufferInfo){ g_gi.ps.b, 0, VK_WHOLE_SIZE };
	ii[0] = (VkDescriptorImageInfo){
		g_lin_samp, g_gi.irr->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	ii[1] = (VkDescriptorImageInfo){
		g_lin_samp, g_gi.dis->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	desc_write(&w[0], W_GU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi[0],
		   NULL);
	desc_write(&w[1], W_GPS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[1],
		   NULL);
	desc_write(&w[2], W_GIR, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		   NULL, &ii[0]);
	desc_write(&w[3], W_GID, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		   NULL, &ii[1]);
	g_gi.irr->used = g_gi.dis->used = g_serial;
	return 4;
}

/*
 * --- the scene renderer's ambient occlusion (scene_ao) ---
 *
 * gfx_ao_metal.inc's, on Vulkan (see its notes). Made once a frame at half size
 * when the scene is done (gfx_scene_done, before the effects), from the depth
 * the zone and characters were drawn with:
 * - SAO_PREP: the nearest of each 2x2 as distance along the view (0 for sky).
 * - SAO_GTAO: ground-truth occlusion.
 * - SAO_RESOLVE: a 3x3 blur that keeps to its own depth, blended over frames
 *   with the last result reprojected. The result keeps its distance and count
 *   beside it.
 *
 * These are full-screen passes into float targets like the effects' (fx_pass),
 * where Metal uses compute kernels. The zone and characters read the last
 * frame's result (AO_GLSL). The rays (scene_ao_q 3, 4: SAO_RAYS) trace the
 * bounce light's structure, built while scene_gi or the rays are on. Without
 * it, or without ray queries, GTAO high is used, as on Metal.
 */
static const char SAO_GLSL[] =
	/*
	 * - vp: the viewport in the target (x, y, w, h).
	 * - hs: the half size and its inverse.
	 * - pr: P00, P11, P20, P21 (D3D's projection, row-major).
	 * - pz: P22, P32, P23 (+-1), the depth's far end.
	 * - prm: the reach, steps, slices, and the reach's largest size in half
	 *   pixels.
	 * - tp: the blend's least weight, whether there is a last result, the
	 *   frame, and the most frames it counts.
	 */
	"layout(std140, set = 0, binding = 0) uniform AoUB { vec4 vp, hs, pr, pz, prm, tp; mat4 iv, pvp; } U;\n"
	"layout(set = 0, binding = 1) uniform sampler2D t0;\n"
	"layout(set = 0, binding = 2) uniform sampler2D t1;\n"
	"layout(set = 0, binding = 3) uniform sampler2D t2;\n"
	"#ifdef SAO_RAYS\n" /* the bounce light's structure and its triangles' colours and normals (GI_KERNELS_GLSL) */
	"layout(set = 0, binding = 4) uniform accelerationStructureEXT gas;\n"
	"layout(std430, set = 0, binding = 5) readonly buffer ATB { uvec2 gattr[]; };\n" GI_OCT_GLSL
	"#endif\n"
	"layout(location = 0) out vec4 oc;\n"
	"float ao_ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
	"float ao_acos(float x) {\n" /* XeGTAO's, within some 0.001 */
	"  float r = (-0.156583 * abs(x) + 1.5707963) * sqrt(clamp(1.0 - abs(x), 0.0, 1.0));\n"
	"  return x >= 0.0 ? r : 3.14159265 - r;\n"
	"}\n"
	/*
	 * Half pixel h (its corner) at distance z, in view space: x right, y
	 * up, z the distance
	 */
	"vec3 ao_vpos(vec2 h, float z) {\n"
	"  vec2 ndc = vec2((h.x + 0.5) * 2.0 * U.hs.z - 1.0, 1.0 - (h.y + 0.5) * 2.0 * U.hs.w);\n"
	"  float vz = z * U.pz.z;\n"
	"  return vec3((ndc.x * z - vz * U.pr.z) / U.pr.x, (ndc.y * z - vz * U.pr.w) / U.pr.y, z);\n"
	"}\n"
	"vec3 ao_world(vec3 P) { return (U.iv * vec4(P.x, P.y, P.z * U.pz.z, 1.0)).xyz; }\n"
	"float hz(ivec2 q) { return texelFetch(t0, q, 0).x; }\n"
	/*
	 * The normal from the neighbors, facing the eye. Each way it takes the
	 * side whose depth is closer to this one's, so edges stay sharp.
	 */
	"vec3 ao_normal(ivec2 p, vec3 P) {\n"
	"  ivec2 hi = ivec2(U.hs.xy) - 1;\n"
	"  float zl = hz(clamp(p - ivec2(1, 0), ivec2(0), hi)), zr = hz(clamp(p + ivec2(1, 0), ivec2(0), hi));\n"
	"  float zu = hz(clamp(p - ivec2(0, 1), ivec2(0), hi)), zd = hz(clamp(p + ivec2(0, 1), ivec2(0), hi));\n"
	"  bool r = zr > 0.0 && (zl <= 0.0 || abs(zr - P.z) < abs(zl - P.z));\n"
	"  bool d = zd > 0.0 && (zu <= 0.0 || abs(zd - P.z) < abs(zu - P.z));\n"
	"  vec2 h = vec2(p);\n"
	"  vec3 dx = r ? ao_vpos(h + vec2(1, 0), zr) - P : (zl > 0.0 ? P - ao_vpos(h - vec2(1, 0), zl) : vec3(1, 0, 0));\n"
	"  vec3 dy = d ? ao_vpos(h + vec2(0, 1), zd) - P : (zu > 0.0 ? P - ao_vpos(h - vec2(0, 1), zu) : vec3(0, 1, 0));\n"
	"  vec3 n = normalize(cross(dx, dy));\n"
	"  return dot(n, P) > 0.0 ? -n : n;\n"
	"}\n"
	"void main() {\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy);\n"
	"#if defined(SAO_PREP)\n" /* t0: the depth */
	"  ivec2 b = ivec2(U.vp.xy + floor(vec2(p) * U.vp.zw * U.hs.zw)), hi = textureSize(t0, 0) - 1;\n"
	"  float z = 1e30;\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    float d = texelFetch(t0, min(b + ivec2(k & 1, k >> 1), hi), 0).x;\n"
	"    if (d >= U.pz.w) continue;\n" /* the sky, or nothing drawn */
	"    float vz = U.pz.y / (d * U.pz.z - U.pz.x);\n"
	"    z = min(z, vz * U.pz.z);\n"
	"  }\n"
	"  oc = vec4(z < 1e29 && z > 0.0 ? z : 0.0);\n"
	"#elif defined(SAO_GTAO)\n" /* t0: the half-size distances */
	"  float z = hz(p);\n"
	/*
	 * The reach in texels each way (texels need not be square on screen),
	 * held to prm.w texels near the eye
	 */
	"  float R = U.prm.x;\n"
	"  vec2 rpx = R / max(z, 1e-3) * vec2(U.pr.x, U.pr.y) * 0.5 * U.hs.xy;\n"
	"  float big = max(rpx.x, rpx.y);\n"
	"  if (z <= 0.0 || big < 1.0) { oc = vec4(1.0); return; }\n"
	"  if (big > U.prm.w) { float k = U.prm.w / big; rpx *= k, R *= k; }\n"
	"  vec2 px1 = rpx / max(rpx.x, rpx.y);\n" /* a texel's step, the long way */
	"  vec3 P = ao_vpos(vec2(p), z), N = ao_normal(p, P), V = normalize(-P);\n"
	"  int steps = int(U.prm.y), slices = int(U.prm.z);\n"
	"  float fr = U.tp.z, n0 = ao_ign(vec2(p) + 5.588238 * fr), n1 = ao_ign(vec2(p) + vec2(37.0, 17.0) + 5.588238 * fr);\n"
	"  vec2 hi = U.hs.xy - 1.0;\n"
	"  float vis = 0.0;\n"
	"  for (int s = 0; s < slices; ++s) {\n"
	"    float phi = (float(s) + n0) * (3.14159265 / float(slices));\n"
	"    vec2 om = vec2(cos(phi), -sin(phi));\n"
	"    vec3 dv = vec3(cos(phi), sin(phi), 0.0), od = dv - dot(dv, V) * V, ax = normalize(cross(od, V));\n"
	"    vec3 pn = N - ax * dot(N, ax);\n"
	"    float pl = length(pn);\n"
	"    float cn = clamp(dot(pn, V) / max(pl, 1e-4), 0.0, 1.0), n = (dot(od, pn) >= 0.0 ? 1.0 : -1.0) * ao_acos(cn);\n"
	"    float lo0 = cos(n + 1.5707963), lo1 = cos(n - 1.5707963), h0c = lo0, h1c = lo1;\n"
	"    for (int j = 0; j < steps; ++j) {\n"
	"      float t = (float(j) + fract(n1 + float(j) * 0.618034)) / float(steps);\n"
	"      vec2 off = om * (t * t * rpx + px1);\n"
	"      for (int side = 0; side < 2; ++side) {\n"
	"        vec2 q = vec2(p) + (side == 0 ? off : -off);\n"
	"        if (any(lessThan(q, vec2(0.0))) || any(greaterThan(q, hi))) continue;\n"
	"        float zq = hz(ivec2(q + 0.5));\n"
	"        if (zq <= 0.0) continue;\n"
	"        vec3 dd = ao_vpos(floor(q + 0.5), zq) - P;\n"
	"        float l = length(dd);\n"
	"        if (l < 1e-4) continue;\n"
	"        float w = clamp((R - l) / (0.4 * R), 0.0, 1.0);\n"
	"        float c = dot(dd, V) / l;\n"
	"        if (side == 0) h0c = max(h0c, mix(lo0, c, w)); else h1c = max(h1c, mix(lo1, c, w));\n"
	"      }\n"
	"    }\n"
	"    float h0 = -ao_acos(clamp(h1c, -1.0, 1.0)), h1 = ao_acos(clamp(h0c, -1.0, 1.0));\n"
	"    h0 = n + clamp(h0 - n, -1.5707963, 1.5707963), h1 = n + clamp(h1 - n, -1.5707963, 1.5707963);\n"
	"    float sn = sin(n);\n"
	"    vis += pl * ((cn + 2.0 * h0 * sn - cos(2.0 * h0 - n)) + (cn + 2.0 * h1 * sn - cos(2.0 * h1 - n))) * 0.25;\n"
	"  }\n"
	"  oc = vec4(clamp(vis / float(slices), 0.0, 1.0));\n"
	"#elif defined(SAO_RAYS)\n" /* t0: the half-size distances; rays against the bounce light's structure */
	"  float z = hz(p);\n"
	"  if (z <= 0.0) { oc = vec4(1.0); return; }\n"
	"  vec3 P = ao_vpos(vec2(p), z), N = ao_normal(p, P);\n"
	"  vec3 W = ao_world(P), Nw = normalize((U.iv * vec4(N.x, N.y, N.z * U.pz.z, 0.0)).xyz);\n"
	"  vec3 T = normalize(abs(Nw.y) < 0.99 ? cross(Nw, vec3(0.0, 1.0, 0.0)) : cross(Nw, vec3(1.0, 0.0, 0.0))), B = cross(Nw, T);\n"
	"  vec3 o = W + Nw * (0.03 + 0.002 * z);\n"
	"  float R = U.prm.x, fr = U.tp.z;\n"
	"  float n0 = ao_ign(vec2(p) + 5.588238 * fr), n1 = ao_ign(vec2(p) + vec2(37.0, 17.0) + 5.588238 * fr);\n"
	"  int nr = int(U.prm.z);\n"
	"  float occ = 0.0;\n"
	"  for (int r = 0; r < nr; ++r) {\n"
	"    float u1 = fract(n0 + float(r) / float(nr)), u2 = fract(n1 + float(r) * 0.618034);\n" /* cosine-weighted */
	"    float sr = sqrt(u1), ph = 6.2831853 * u2;\n"
	"    vec3 d = T * (sr * cos(ph)) + B * (sr * sin(ph)) + Nw * sqrt(max(1.0 - u1, 0.0));\n"
	"    rayQueryEXT q;\n"
	"    rayQueryInitializeEXT(q, gas, gl_RayFlagsOpaqueEXT, 0xFFu, o, 0.0, d, R);\n"
	"    while (rayQueryProceedEXT(q)) {}\n"
	"    if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) continue;\n"
	"    uvec2 at = gattr[rayQueryGetIntersectionPrimitiveIndexEXT(q, true)];\n"
	"    vec3 hn = gi_unoct(unpackUnorm2x16(at.y) * 2.0 - 1.0);\n"
	"    if (dot(hn, d) > 0.0 && (at.x >> 24) == 0u) continue;\n" /* a backface: the coarse model under the drawn one */
	"    occ += 1.0 - rayQueryGetIntersectionTEXT(q, true) / R;\n"
	"  }\n"
	"  oc = vec4(clamp(1.0 - occ / float(nr), 0.0, 1.0));\n"
	"#else\n" /* SAO_RESOLVE; t0 the distances, t1 this frame's occlusion, t2 the last result */
	"  float z = hz(p);\n"
	"  if (z <= 0.0) { oc = vec4(1.0, 0.0, 0.0, 0.0); return; }\n"
	"  ivec2 hi = ivec2(U.hs.xy) - 1;\n"
	"  float s = 0.0, ws = 0.0;\n"
	"  for (int y = -1; y <= 1; ++y)\n"
	"    for (int x = -1; x <= 1; ++x) {\n"
	"      ivec2 q = clamp(p + ivec2(x, y), ivec2(0), hi);\n"
	"      float zq = hz(q);\n"
	"      float w = (x == 0 ? 2.0 : 1.0) * (y == 0 ? 2.0 : 1.0) * clamp(1.0 - abs(zq - z) / (0.03 * z), 0.0, 1.0);\n"
	"      s += texelFetch(t1, q, 0).x * w, ws += w;\n"
	"    }\n"
	"  s = ws > 0.0 ? s / ws : texelFetch(t1, p, 0).x;\n"
	"  float a = s, cnt = 1.0;\n"
	"  if (U.tp.y > 0.5) {\n"
	"    vec4 pc = U.pvp * vec4(ao_world(ao_vpos(vec2(p), z)), 1.0);\n"
	"    if (pc.w > 1e-4) {\n"
	"      vec2 uv = vec2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);\n"
	"      vec2 t = uv * U.hs.xy - 0.5, f = fract(t);\n"
	"      ivec2 b = ivec2(floor(t));\n"
	"      vec4 hv = vec4(0.0);\n"
	"      float hw = 0.0;\n"
	"      for (int k = 0; k < 4; ++k) {\n"
	"        ivec2 o = b + ivec2(k & 1, k >> 1);\n"
	"        if (any(lessThan(o, ivec2(0))) || any(greaterThan(o, hi))) continue;\n"
	"        vec4 h = texelFetch(t2, o, 0);\n"
	"        float w = ((k & 1) != 0 ? f.x : 1.0 - f.x) * ((k >> 1) != 0 ? f.y : 1.0 - f.y) * clamp(1.0 - abs(h.y - pc.w) / (0.05 * pc.w), 0.0, 1.0);\n"
	"        hv += h * w, hw += w;\n"
	"      }\n"
	"      if (hw > 0.05) {\n"
	"        hv /= hw;\n"
	"        cnt = min(hv.z + 1.0, U.tp.w);\n"
	"        a = mix(hv.x, s, max(1.0 / cnt, U.tp.x));\n"
	"      }\n"
	"    }\n"
	"  }\n"
	"  oc = vec4(a, z, cnt, 0.0);\n"
	"#endif\n"
	"}\n";

/* SAO_GLSL's AoUB */
typedef struct AoU {
	float vp[4], hs[4], pr[4], pz[4], prm[4], tp[4];
	float iv[16], pvp[16];
} AoU;

/* AO_GLSL's AUB */
typedef struct AoShadeU {
	float pvp[16];
	float vp[4];
	float k[4];
} AoShadeU;

static struct {
	int tried, ok;
	VkPipeline prep, gtao, resolve;
	/*
	 * The rays (SAO_RAYS): their layout (the effects' four, the structure
	 * and the triangles), made on first use
	 */
	int rtried;
	VkDescriptorSetLayout rdsl;
	VkPipelineLayout rlayout;
	VkPipeline rays;
	GfxTex *hz, *raw, *hist[2];
	int cur; /* hist[cur] is the last result */
	uint32_t hw, hh;
	uint32_t frame;
	/*
	 * The zone's draw this frame: its depth, target, camera and viewport
	 * (ao_note)
	 */
	GfxTex *depth, *rt;
	uint64_t noted;
	float view[16], proj[16];
	uint32_t vp[4];
	/*
	 * The last result's camera (row-major view x projection) and viewport.
	 * made is its frame.
	 */
	float made_vp[16];
	uint32_t made_view[4];
	uint64_t made;
	AoShadeU su;
} g_sao;

static void sao_forget(const GfxTex *t)
{
	if (g_sao.depth == t || g_sao.rt == t)
		g_sao.depth = g_sao.rt = NULL, g_sao.noted = 0, g_sao.made = 0;
}

/*
 * One of SAO_GLSL's passes on the effects' layout (uniforms, then samplers; the
 * rays have their own) and full-screen triangle
 */
static VkPipeline sao_pipeline(const char *name, VkFormat fmt)
{
	int rays = !strcmp(name, "SAO_RAYS");
	char d[96];
	snprintf(d, sizeof d, "%s#define %s\n",
		 rays ? "#extension GL_EXT_ray_query : require\n" : "", name);
	return fs_pipeline(g_fx.vs, d, SAO_GLSL,
			   rays ? g_sao.rlayout : g_fx_layout, fmt, 0,
			   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
}

static int sao_init(void)
{
	if (g_sao.tried)
		return g_sao.ok;
	g_sao.tried = 1;
	if (!fs_init())
		return 0;
	g_sao.prep = sao_pipeline("SAO_PREP", VK_FORMAT_R32_SFLOAT);
	g_sao.gtao = sao_pipeline("SAO_GTAO", VK_FORMAT_R16_SFLOAT);
	g_sao.resolve =
		sao_pipeline("SAO_RESOLVE", VK_FORMAT_R16G16B16A16_SFLOAT);
	g_sao.ok = g_sao.prep && g_sao.gtao && g_sao.resolve;
	if (!g_sao.ok) {
		atomic_fetch_add(&g_failures, 1);
		fprintf(stderr,
			"[recomp] gfx: scene occlusion: its passes failed\n");
	}
	return g_sao.ok;
}

/*
 * The rays' pass (SAO_RAYS), made on first use where ray queries exist. Returns
 * 1 if it is available.
 */
static int sao_rays_init(void)
{
	if (g_sao.rtried)
		return g_sao.rays != VK_NULL_HANDLE;
	g_sao.rtried = 1;
	if (!g_has_rt)
		return 0;
	VkDescriptorSetLayoutBinding b[6];
	b[0] = (VkDescriptorSetLayoutBinding){
		0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	for (uint32_t i = 1; i < 4; ++i)
		b[i] = (VkDescriptorSetLayoutBinding){
			i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
			VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
	b[4] = (VkDescriptorSetLayoutBinding){
		4, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[5] = (VkDescriptorSetLayoutBinding){
		5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	push_layout(b, 6, NULL, &g_sao.rdsl, &g_sao.rlayout);
	g_sao.rays = g_sao.rlayout ?
			     sao_pipeline("SAO_RAYS", VK_FORMAT_R16_SFLOAT) :
			     VK_NULL_HANDLE;
	if (!g_sao.rays) {
		atomic_fetch_add(&g_failures, 1);
		fprintf(stderr,
			"[recomp] gfx: scene occlusion: its rays' pass failed\n");
	}
	return g_sao.rays != VK_NULL_HANDLE;
}

/*
 * One full-screen triangle into all of target, reading in[0..n) as t0.. through
 * the nearest sampler, timed as pass. The rays' pass (p is g_sao.rays) also
 * takes the bounce light's structure and triangles.
 */
static void sao_pass(GfxTex *target, VkPipeline p,
		     const VkDescriptorBufferInfo *ub, GfxTex *const *in, int n,
		     int pass)
{
	VkCommandBuffer cb;

	end_pass();
	cb = cmd();
	for (int i = 0; i < n; ++i)
		tex_transition(cb, in[i],
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	int ts = pass_open(target, 0, 0, VK_ATTACHMENT_LOAD_OP_DONT_CARE, NULL,
			   pass);
	cb = g_cb;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	VkWriteDescriptorSet w[6];
	VkDescriptorImageInfo ii[3];
	desc_write(&w[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, ub, NULL);
	for (int i = 0; i < n; ++i) {
		ii[i] = (VkDescriptorImageInfo){
			g_near_samp, in[i]->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		desc_write(&w[1 + i], 1 + (uint32_t)i,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &ii[i]);
		in[i]->used = g_serial, in[i]->rec = g_cb_index;
	}
	uint32_t nw = 1 + (uint32_t)n;
	int rays = p == g_sao.rays;
	VkWriteDescriptorSetAccelerationStructureKHR wa;
	VkDescriptorBufferInfo abi = { g_gi.attr.b, 0, VK_WHOLE_SIZE };
	if (rays) {
		as_write(&w[nw++], 4, &wa, &g_gi.tlas);
		desc_write(&w[nw++], 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &abi,
			   NULL);
	}
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
	       rays ? g_sao.rlayout : g_fx_layout, 0, nw, w);
	vkCmdDraw(cb, 3, 1, 0, 0);
	pass_close(ts);
}

/*
 * Notes the zone's draw (gfx_world_draw): its depth and camera, the first this
 * frame into the main target.
 */
static void ao_note(const GfxWorldFrame *f, GfxTex *depth)
{
	if (g_fxs.scene_ao <= 0.0f || !depth || !g_rt || g_rt_face ||
	    g_rt_level || g_sao.noted == g_serial)
		return;
	g_sao.depth = depth, g_sao.rt = g_rt;
	memcpy(g_sao.view, f->view, 64), memcpy(g_sao.proj, f->proj, 64);
	uint32_t w = g_rt->w, h = g_rt->h;
	uint32_t x = f->vp[0] < w ? f->vp[0] : 0,
		 y = f->vp[1] < h ? f->vp[1] : 0;
	uint32_t vw = f->vp[2] && x + f->vp[2] <= w ? f->vp[2] : w - x,
		 vh = f->vp[3] && y + f->vp[3] <= h ? f->vp[3] : h - y;
	g_sao.vp[0] = x, g_sao.vp[1] = y, g_sao.vp[2] = vw, g_sao.vp[3] = vh;
	g_sao.noted = g_serial;
}

/*
 * When the scene is done (gfx_scene_done), makes this frame's occlusion from
 * the zone's depth, before the effects. Quality picks the method:
 * - 1: GTAO low (2 slices of 4 steps each way).
 * - 2: GTAO high (3 of 6).
 * - 3: rays low (1 a pixel).
 * - 4: rays high (2).
 * The rays fall back to GTAO high while the bounce light's structure is
 * missing.
 */
static void ao_make(GfxTex *color)
{
	if (g_fxs.scene_ao <= 0.0f || g_sao.noted != g_serial || !color ||
	    color != g_sao.rt || !g_sao.depth || !sao_init())
		return;
	flush_pass();
	/*
	 * Half the viewport across, and as many down as keep the texels square
	 * on screen. The scene's target can be a square stretched to the
	 * window, and its projection gives the window's shape.
	 */
	const float *P = g_sao.proj;
	uint32_t hw = (g_sao.vp[2] + 1) / 2;
	float sq = P[5] != 0.0f ? fabsf(P[0] / P[5]) : 1.0f;
	uint32_t hh = (uint32_t)((float)hw * sq + 0.5f);
	if (hh > g_sao.vp[3])
		hh = g_sao.vp[3];
	if (hw < 8 || hh < 8)
		return;
	int fresh = !g_sao.hist[0] || g_sao.hw != hw || g_sao.hh != hh;
	if (!fx_tex(&g_sao.hz, VK_FORMAT_R32_SFLOAT, hw, hh, GFX_USE_RT, 1) ||
	    !fx_tex(&g_sao.raw, VK_FORMAT_R16_SFLOAT, hw, hh, GFX_USE_RT, 1) ||
	    !fx_tex(&g_sao.hist[0], VK_FORMAT_R16G16B16A16_SFLOAT, hw, hh,
		    GFX_USE_RT, 1) ||
	    !fx_tex(&g_sao.hist[1], VK_FORMAT_R16G16B16A16_SFLOAT, hw, hh,
		    GFX_USE_RT, 1))
		return;
	g_sao.hw = hw, g_sao.hh = hh;
	float vpm[16], iv[16];
	gfx_mat_mul(vpm, g_sao.view, g_sao.proj);
	if (!gfx_mat_inverse(iv, g_sao.view))
		return;
	AoU u;
	memset(&u, 0, sizeof u);
	u.vp[0] = (float)g_sao.vp[0], u.vp[1] = (float)g_sao.vp[1],
	u.vp[2] = (float)g_sao.vp[2], u.vp[3] = (float)g_sao.vp[3];
	u.hs[0] = (float)hw, u.hs[1] = (float)hh, u.hs[2] = 1.0f / (float)hw,
	u.hs[3] = 1.0f / (float)hh;
	u.pr[0] = P[0], u.pr[1] = P[5], u.pr[2] = P[8], u.pr[3] = P[9];
	u.pz[0] = P[10], u.pz[1] = P[14], u.pz[2] = P[11] < 0.0f ? -1.0f : 1.0f,
	u.pz[3] = 0.99999f;
	int q = g_fxs.scene_ao_q >= 3.5f ? 4 :
		g_fxs.scene_ao_q >= 2.5f ? 3 :
		g_fxs.scene_ao_q >= 1.5f ? 2 :
					   1;
	if (q >= 3 && !(g_gi.tlas && g_gi.attr.b && sao_rays_init()))
		q = 2;
	u.prm[0] = g_fxs.scene_ao_radius > 0.05f ? g_fxs.scene_ao_radius :
						   0.05f;
	u.prm[1] = q == 1 ? 4.0f : 6.0f;
	u.prm[2] = q == 1 ? 2.0f : q == 2 ? 3.0f : q == 3 ? 1.0f : 2.0f;
	u.prm[3] = 0.06f * (float)hw;
	cam_cut_note(g_sao.view);
	int same = !fresh && g_sao.made + 1 >= g_serial &&
		   !memcmp(g_sao.made_view, g_sao.vp, sizeof g_sao.vp) &&
		   !cam_cut();
	u.tp[0] = 0.08f, u.tp[1] = same ? 1.0f : 0.0f,
	u.tp[2] = (float)(g_sao.frame++ & 63), u.tp[3] = 16.0f;
	memcpy(u.iv, iv, 64);
	memcpy(u.pvp, g_sao.made_vp, 64);
	VkDescriptorBufferInfo ub = ring_put(&u, sizeof u);
	GfxTex *in[3] = { g_sao.depth, NULL, NULL };
	sao_pass(g_sao.hz, g_sao.prep, &ub, in, 1, GFX_PASS_SCENE_AO);
	in[0] = g_sao.hz;
	sao_pass(g_sao.raw, q >= 3 ? g_sao.rays : g_sao.gtao, &ub, in, 1,
		 GFX_PASS_SCENE_AO_TRACE);
	int nx = g_sao.cur ^ 1;
	in[1] = g_sao.raw, in[2] = g_sao.hist[g_sao.cur];
	sao_pass(g_sao.hist[nx], g_sao.resolve, &ub, in, 3, GFX_PASS_SCENE_AO);
	g_sao.cur = nx;
	memcpy(g_sao.made_vp, vpm, 64);
	memcpy(g_sao.made_view, g_sao.vp, sizeof g_sao.vp);
	g_sao.made = g_serial;
	/* What the next frame's shading reads */
	AoShadeU *s = &g_sao.su;
	memcpy(s->pvp, vpm, 64);
	s->vp[0] = (float)g_sao.vp[2], s->vp[1] = (float)g_sao.vp[3];
	s->vp[2] = s->vp[3] = 1.0f; /* the texture is the viewport */
	static uint32_t told;
	if (++told % 3000 == 1)
		fprintf(stderr,
			"[recomp] gfx: scene occlusion: %s, %ux%u of a %ux%u viewport (projection %.3f %.3f), reach %.2f\n",
			q >= 3 ? (q == 4 ? "rays high" : "rays low") :
				 (q == 2 ? "GTAO high" : "GTAO low"),
			hw, hh, g_sao.vp[2], g_sao.vp[3], (double)P[0],
			(double)P[5], (double)u.prm[0]);
}

/* Puts the occlusion's uniforms for a batch into the ring (*bi). 0 when off. */
static int ao_uniforms(VkDescriptorBufferInfo *bi)
{
	if (g_fxs.scene_ao <= 0.0f || !g_sao.made ||
	    g_sao.made + 2 < g_serial || !g_sao.hist[g_sao.cur] || !g_rt ||
	    g_rt != g_sao.rt || g_rt_face || g_rt_level)
		return 0;
	AoShadeU *s = &g_sao.su;
	s->k[0] = g_fxs.scene_ao,
	s->k[1] = g_fxs.scene_ao * g_fxs.scene_ao_chars,
	s->k[2] = g_fxs.scene_ao_debug, s->k[3] = 0.08f;
	static RingSame k;
	*bi = ring_same(&k, s, sizeof *s);
	return 1;
}

static uint32_t ao_writes(VkWriteDescriptorSet *w,
			  const VkDescriptorBufferInfo *bi,
			  VkDescriptorImageInfo *ii)
{
	GfxTex *t = g_sao.hist[g_sao.cur];
	*ii = (VkDescriptorImageInfo){
		g_near_samp, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	desc_write(&w[0], W_AU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bi, NULL);
	desc_write(&w[1], W_AOT, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		   NULL, ii);
	t->used = g_serial, t->rec = g_cb_index;
	return 2;
}

/*
 * The highlights' settings for a batch (*bi). 0 when off: scene_spec 0, or no
 * sun shadows to place them by.
 */
static int spec_uniforms(int can, VkDescriptorBufferInfo *bi)
{
	if (!can || g_fxs.scene_spec <= 0.0f)
		return 0;
	float k[8] = { g_fxs.scene_spec,
		       fmaxf(g_fxs.scene_spec_lamps, 0.0f),
		       fminf(fmaxf(g_fxs.scene_spec_wet, 0.0f), 1.0f),
		       fmaxf(g_fxs.scene_spec_aa, 0.0f),
		       g_rt && g_rt->vf == VK_FORMAT_R16G16B16A16_SFLOAT ?
			       1.0f :
			       0.0f,
		       0,
		       0,
		       0 };
	static RingSame keep;
	*bi = ring_same(&keep, k, sizeof k);
	return 1;
}

static void lamps_bin(const float *view, const float *proj,
		      const uint32_t vp[6])
{
	float VP[16], iv[16];
	gfx_mat_mul(VP, view, proj);
	memcpy(g_lamps.vp, VP, 64);
	if (gfx_mat_inverse(iv, view))
		memcpy(g_lamps.cam, iv + 12, 12);
	float x0 = (float)vp[0], y0 = (float)vp[1], w = (float)vp[2],
	      h = (float)vp[3];
	uint32_t tx = ((uint32_t)w + 63) / 64, ty = ((uint32_t)h + 63) / 64;
	if (!tx || !ty || tx * ty > 4096)
		return;
	float k = fmaxf(g_fxs.scene_lamps, 0.0f),
	      far2 = g_fxs.scene_lamp_far * g_fxs.scene_lamp_far;
	g_lamps.lsz = (VkDeviceSize)g_lamps.n * 64 + 64,
	g_lamps.tsz = (VkDeviceSize)tx * ty * 64;
	float *L = (float *)ring(g_lamps.lsz, RING_ALIGN, &g_lamps.lb,
				 &g_lamps.lo);
	static uint16_t
		T[4096 * 32]; /* binned here, then copied to the ring once */
	memset(T, 0, g_lamps.tsz);
	for (uint32_t i = 0; i < g_lamps.n; ++i) {
		const GfxWorldLight *l = &g_lamps.l[i];
		float *o = L + 16 * i;
		memcpy(o, l->pos, 16);
		for (int c = 0; c < 3; ++c)
			o[4 + c] = l->diffuse[c] * k,
			      o[12 + c] = l->ambient[c] * k;
		o[7] = o[15] = 0.0f;
		memcpy(o + 8, l->att, 16);
		o[11] = 0.0f;
		if (g_lamps.sh_serial && g_lamps.sh_serial + 1 == g_serial)
			for (uint32_t s = 0; s < g_lamps.nsh; ++s) {
				float ex = l->pos[0] - g_lamps.shpos[s][0],
				      ey = l->pos[1] - g_lamps.shpos[s][1],
				      ez = l->pos[2] - g_lamps.shpos[s][2];
				if (ex * ex + ey * ey + ez * ez < 0.01f)
					o[11] = (float)(s + 1);
			}
		float r = l->pos[3];
		float dx = l->pos[0] - g_lamps.cam[0],
		      dy = l->pos[1] - g_lamps.cam[1],
		      dz = l->pos[2] - g_lamps.cam[2];
		if (dx * dx + dy * dy + dz * dz >
		    far2 + r * r + 2.0f * r * sqrtf(far2))
			continue;
		/* The lamp's sphere is wholly behind the camera: none. */
		{
			float vz = l->pos[0] * view[2] + l->pos[1] * view[6] +
				   l->pos[2] * view[10] + view[14];
			/* along the view, toward what is seen */
			float depth = proj[11] < 0.0f ? -vz : vz;
			if (depth < -r)
				continue;
		}
		/*
		 * Its box's corners on screen give the rectangle it can light.
		 * All of it if a corner is behind the camera.
		 */
		float sx0 = 1e30f, sy0 = 1e30f, sx1 = -1e30f, sy1 = -1e30f;
		int behind = 0;
		for (int c = 0; c < 8; ++c) {
			float p[3] = { l->pos[0] + ((c & 1) ? r : -r),
				       l->pos[1] + ((c & 2) ? r : -r),
				       l->pos[2] + ((c & 4) ? r : -r) };
			float q[4];
			for (int j = 0; j < 4; ++j)
				q[j] = p[0] * VP[j] + p[1] * VP[4 + j] +
				       p[2] * VP[8 + j] + VP[12 + j];
			if (q[3] <= 0.05f) {
				behind = 1;
				continue;
			}
			float sx = x0 + (q[0] / q[3] * 0.5f + 0.5f) * w,
			      sy = y0 + (0.5f - q[1] / q[3] * 0.5f) * h;
			sx0 = fminf(sx0, sx), sy0 = fminf(sy0, sy),
			sx1 = fmaxf(sx1, sx), sy1 = fmaxf(sy1, sy);
		}
		int ax = 0, ay = 0, bx = (int)tx - 1, by = (int)ty - 1;
		if (!behind) {
			if (sx1 < x0 || sy1 < y0 || sx0 > x0 + w ||
			    sy0 > y0 + h)
				continue;
			ax = (int)fmaxf((sx0 - x0) / 64.0f, 0.0f),
			ay = (int)fmaxf((sy0 - y0) / 64.0f, 0.0f);
			bx = (int)fminf((sx1 - x0) / 64.0f, (float)(tx - 1)),
			by = (int)fminf((sy1 - y0) / 64.0f, (float)(ty - 1));
		}
		for (int y = ay; y <= by; ++y)
			for (int x = ax; x <= bx; ++x) {
				uint16_t *t = T + 32 * ((size_t)y * tx + x);
				if (t[0] < 31)
					t[1 + t[0]++] = (uint16_t)i;
			}
	}
	memcpy(ring(g_lamps.tsz, RING_ALIGN, &g_lamps.tb, &g_lamps.to), T,
	       g_lamps.tsz);
	float lu[12] = { x0, y0, w, h, (float)tx, (float)ty, 0, 0, 0, 0, 0, 0 };
	memcpy(g_lamps.lu, lu, sizeof lu);
	g_lamps.binned = g_serial;
}

/* A batch's lamps: what its draws bind (lamps_writes) */
typedef struct LampBind {
	VkDescriptorBufferInfo
		bi[4]; /* the lamps, the tiles, LU, the cubes' faces */
	VkDescriptorImageInfo
		ii[3]; /* characters' cubes, zone's, compare sampler */
} LampBind;

/*
 * The lamps for a batch's draws, binned at the frame's first zone batch (view
 * etc. given), then bound. 0 when none.
 */
static int lamps_bind(LampBind *b, const float *view, const float *proj,
		      const uint32_t *vp)
{
	if (g_fxs.scene_lamps <= 0.0f || !g_lamps.n || g_lamps.set != g_serial)
		return 0;
	if (g_lamps.binned != g_serial) {
		if (!view)
			return 0;
		lamps_bin(view, proj, vp);
		if (g_lamps.binned != g_serial)
			return 0;
	}
	if (!g_lamps.dummy &&
	    !(g_lamps.dummy = tex_array(VK_FORMAT_D16_UNORM, 1, 1)))
		return 0;
	int sh = g_lamps.lsm && g_lamps.nsh &&
		 g_lamps.sh_serial + 1 == g_serial;
	g_lamps.lu[6] = sh ? 1.0f : 0.0f;
	g_lamps.lu[7] = g_fxs.scene_lamp_debug;
	{
		uint32_t zmask = 0;
		int hard = g_fxs.shadow_soft_q < 0.5f;
		static RingSame klu, kshm;
		size_t msz = sh ? (size_t)64 * 6 * g_lamps.nsh : 64;
		GfxTex *cm, *zm;

		if (sh && g_lamps.zlsm)
			for (uint32_t s = 0; s < g_lamps.nsh; ++s)
				if (g_lamps.z_slot_serial[s] &&
				    !memcmp(g_lamps.zpos[s], g_lamps.shpos[s],
					    16))
					zmask |= 1u << s;
		g_lamps.lu[8] = (float)zmask;
		g_lamps.lu[9] =
			hard ? 0.0f :
			       fmaxf(g_fxs.lamp_size, 0.0f) *
					fmaxf(g_fxs.shadow_softness, 0.0f);
		g_lamps.lu[10] = g_fxs.shadow_soft_q >= 1.5f ? 8.0f : 4.0f;
		b->bi[0] = (VkDescriptorBufferInfo){ g_lamps.lb, g_lamps.lo,
						     g_lamps.lsz };
		b->bi[1] = (VkDescriptorBufferInfo){ g_lamps.tb, g_lamps.to,
						     g_lamps.tsz };
		b->bi[2] = ring_same(&klu, g_lamps.lu, sizeof(g_lamps.lu));
		b->bi[3] = ring_same(&kshm, g_lamps.shm, msz);
		cm = sh ? g_lamps.lsm : g_lamps.dummy;
		zm = zmask ? g_lamps.zlsm : g_lamps.dummy;
		b->ii[0] = (VkDescriptorImageInfo){
			VK_NULL_HANDLE, cm->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		b->ii[1] = (VkDescriptorImageInfo){
			VK_NULL_HANDLE, zm->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		b->ii[2] = (VkDescriptorImageInfo){ g_cmp_samp, VK_NULL_HANDLE,
						    VK_IMAGE_LAYOUT_UNDEFINED };
		cm->used = zm->used = g_serial;
		cm->rec = zm->rec = g_cb_index;
	}
	return 1;
}

static uint32_t lamps_writes(VkWriteDescriptorSet *w, const LampBind *b)
{
	desc_write(&w[0], W_LL, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &b->bi[0],
		   NULL);
	desc_write(&w[1], W_TL, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &b->bi[1],
		   NULL);
	desc_write(&w[2], W_LU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &b->bi[2],
		   NULL);
	desc_write(&w[3], W_LSMM, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &b->bi[3],
		   NULL);
	desc_write(&w[4], W_LSM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NULL,
		   &b->ii[0]);
	desc_write(&w[5], W_ZLSM, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, NULL,
		   &b->ii[1]);
	desc_write(&w[6], W_LCS, VK_DESCRIPTOR_TYPE_SAMPLER, NULL, &b->ii[2]);
	return 7;
}

/*
 * Keeps a zone batch's opaque items and world matrices for lamp_zone_cubes at
 * frame end. A frame draws the zone in several batches.
 */
static void lamp_zone_collect(const GfxWorldFrame *f)
{
	if (g_fxs.scene_lamp_zone <= 0.0f || g_fxs.scene_lamp_shadows <= 0.0f ||
	    !f->nitem || !f->ninst)
		return;
	if (g_lamps.zc_serial != g_serial)
		g_lamps.nzi = g_lamps.nzw = 0, g_lamps.zc_serial = g_serial;
	if (g_lamps.nzw + f->ninst > g_lamps.czw) {
		uint32_t c = g_lamps.czw ? g_lamps.czw : 256;
		while (c < g_lamps.nzw + f->ninst)
			c *= 2;
		float (*w)[16] = (float (*)[16])realloc(g_lamps.zw,
							(size_t)c * sizeof *w);
		if (!w)
			return;
		g_lamps.zw = w, g_lamps.czw = c;
	}
	if (g_lamps.nzi + f->nitem > g_lamps.czi) {
		uint32_t c = g_lamps.czi ? g_lamps.czi : 1024;
		while (c < g_lamps.nzi + f->nitem)
			c *= 2;
		LampZoneItem *v = (LampZoneItem *)realloc(
			g_lamps.zi, (size_t)c * sizeof *v);
		if (!v)
			return;
		g_lamps.zi = v, g_lamps.czi = c;
	}
	uint32_t base = g_lamps.nzw;
	for (uint32_t i = 0; i < f->ninst; ++i)
		memcpy(g_lamps.zw[base + i], f->inst[i].world, 64);
	g_lamps.nzw += f->ninst;
	uint64_t last_pk = 0;
	VkSampler last_sp = VK_NULL_HANDLE;
	uint32_t last_sid = 0;

	for (uint32_t i = 0; i < f->nitem; ++i) {
		const GfxWorldItem *it = &f->item[i];
		GfxTex *tex;
		LampZoneItem *o;
		int at;

		if (!it->vb || !it->count || it->inst >= f->ninst ||
		    (it->flags & GFX_WORLD_BLEND))
			continue;
		tex = it->tex ? it->tex : g_white2d;
		o = &g_lamps.zi[g_lamps.nzi++];
		at = (it->flags & GFX_WORLD_ATEST) && tex &&
		     tex->type == GFX_TEX_2D;
		o->vb = it->vb->b;
		o->tex = at ? tex->view : VK_NULL_HANDLE;
		o->tex_id = at ? bindless_tex_fast(tex) : 0;
		o->samp_id = 0;
		if (at) {
			uint64_t pk = sampler_pack_key(&it->samp);

			if (pk != last_pk) {
				last_sp = sampler_by_key(&it->samp, pk,
							 &last_sid);
				last_pk = pk;
			}
			o->samp = last_sp;
			o->samp_id = last_sid;
		} else {
			o->samp = VK_NULL_HANDLE;
		}
		o->first = it->first, o->count = it->count, o->prim = it->prim,
		o->inst = base + it->inst;
		it->vb->used = g_serial;
		if (at)
			tex->used = g_serial;
	}
}

/*
 * The characters' shadows from the nearest lamps (scene_lamp_shadows): one cube
 * per lamp (six layers of lsm) at frame end, of the frame's characters within
 * its reach. As gfx_metal.m, but one pass per layer as with the cascades here.
 * Each face draws only the characters toward it. pal and st are the frame's
 * palette and states in the ring.
 */
static void lamp_shadows_draw(const GfxCharFrame *cf,
			      VkDescriptorBufferInfo pal,
			      VkDescriptorBufferInfo st)
{
	uint32_t prev_nsh = g_lamps.nsh;
	float prev_pos[4][4];
	int want;

	memcpy(prev_pos, g_lamps.shpos, sizeof(prev_pos));
	g_lamps.nsh = 0;
	want = (int)g_fxs.scene_lamp_shadows;
	want = want < 0 ? 0 : want > 4 ? 4 : want;
	if (g_fxs.scene_lamps <= 0.0f || !want || g_lamps.set != g_serial ||
	    !g_lamps.n || !g_shd.nitems || !g_shd.chars || !cf->nbones)
		return;
	uint32_t size = (uint32_t)g_fxs.scene_lamp_shadow_size;
	size = size < 64 ? 64 : size > 1024 ? 1024 : size;
	if (!g_lamps.lsm || g_lamps.lsize != size) {
		end_pass();
		gfx_tex_destroy(g_lamps.lsm);
		g_lamps.lsm = tex_array(VK_FORMAT_D16_UNORM, size, 24);
		g_lamps.lsize = size;
		g_lamps.lsm_dirty = 0;
		if (!g_lamps.lsm)
			return;
	}
	/*
	 * Nearest lamps to the camera with a character in reach. Keep
	 * still-active lamps in their previous slots so zlsm zone cubes stay
	 * valid when lamp distances swap.
	 */
	float dist[256];
	uint32_t order[256];
	for (uint32_t i = 0; i < g_lamps.n; ++i) {
		const float *p = g_lamps.l[i].pos;
		float cx = p[0] - g_lamps.cam[0], cy = p[1] - g_lamps.cam[1],
		      cz = p[2] - g_lamps.cam[2];
		dist[i] = cx * cx + cy * cy + cz * cz;
		uint32_t j = i;
		for (; j > 0 && dist[order[j - 1]] > dist[i]; --j)
			order[j] = order[j - 1];
		order[j] = i;
	}
	int raw[4] = { -1, -1, -1, -1 };
	uint32_t np = 0;

	for (uint32_t o = 0; o < g_lamps.n && np < (uint32_t)want; ++o) {
		const GfxWorldLight *l = &g_lamps.l[order[o]];
		float r = l->pos[3] + 1.5f;
		int near = 0;
		for (uint32_t k = 0; k < g_shd.nitems && !near; ++k) {
			const float *a = g_shd.items[k].at;
			if (k && !memcmp(a, g_shd.items[k - 1].at, 12))
				continue;
			float dx = a[0] - l->pos[0], dy = a[1] - l->pos[1],
			      dz = a[2] - l->pos[2];
			near = dx * dx + dy * dy + dz * dz < r * r;
		}
		if (near)
			raw[np++] = (int)order[o];
	}
	if (!np)
		return;
	{
		int pick[4] = { -1, -1, -1, -1 };
		int used[4] = { 0, 0, 0, 0 };
		static const float AX[6][3][3] = {
			/* Each face: right, up, forward */
			{ { 0, 0, -1 }, { 0, -1, 0 }, { 1, 0, 0 } },
			{ { 0, 0, 1 }, { 0, -1, 0 }, { -1, 0, 0 } },
			{ { 1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 } },
			{ { 1, 0, 0 }, { 0, 0, -1 }, { 0, -1, 0 } },
			{ { 1, 0, 0 }, { 0, -1, 0 }, { 0, 0, 1 } },
			{ { -1, 0, 0 }, { 0, -1, 0 }, { 0, 0, -1 } }
		};
		static uint32_t *list;
		static uint32_t lcap;
		int opened = 0;

		for (uint32_t s = 0; s < prev_nsh && s < np; ++s) {
			for (uint32_t j = 0; j < np; ++j) {
				const float *p;
				float ex, ey, ez;

				if (used[j])
					continue;
				p = g_lamps.l[raw[j]].pos;
				ex = p[0] - prev_pos[s][0];
				ey = p[1] - prev_pos[s][1];
				ez = p[2] - prev_pos[s][2];
				if (ex * ex + ey * ey + ez * ez < 0.01f) {
					pick[s] = raw[j];
					used[j] = 1;
					break;
				}
			}
		}
		for (uint32_t s = 0, j = 0; s < np; ++s) {
			if (pick[s] >= 0)
				continue;
			while (j < np && used[j])
				++j;
			pick[s] = raw[j++];
			used[j - 1] = 1;
		}
		for (uint32_t ns = 0; ns < np; ++ns) {
			const GfxWorldLight *l = &g_lamps.l[pick[ns]];
			float n = 0.05f, f = fmaxf(l->pos[3], 0.5f),
			      A = f / (f - n), B = -n * f / (f - n);

			memcpy(g_lamps.shpos[ns], l->pos, 16);
			for (int fc = 0; fc < 6; ++fc) {
				const float *R = AX[fc][0];
				const float *U = AX[fc][1];
				const float *F = AX[fc][2];
				float *M = g_lamps.shm[ns * 6 + fc];
				float lr, lu, lf;

				memset(M, 0, 64);
				lr = R[0] * l->pos[0] + R[1] * l->pos[1] +
				     R[2] * l->pos[2];
				lu = U[0] * l->pos[0] + U[1] * l->pos[1] +
				     U[2] * l->pos[2];
				lf = F[0] * l->pos[0] + F[1] * l->pos[1] +
				     F[2] * l->pos[2];
				for (int a = 0; a < 3; ++a) {
					M[4 * a + 0] = R[a];
					M[4 * a + 1] = U[a];
					M[4 * a + 2] = F[a] * A;
					M[4 * a + 3] = F[a];
				}
				M[12] = -lr;
				M[13] = -lu;
				M[14] = -lf * A + B;
				M[15] = -lf;
			}
		}
		if (g_shd.nitems > lcap) {
			lcap = g_shd.nitems < 512 ? 512 : g_shd.nitems * 2;
			list = (uint32_t *)realloc(list, lcap * sizeof(*list));
		}
		for (uint32_t layer = 0; layer < 6 * np; ++layer) {
			const float *Lp = g_lamps.shpos[layer / 6];
			const float *R = AX[layer % 6][0],
				    *U = AX[layer % 6][1],
				    *F = AX[layer % 6][2];
			float r = Lp[3] + 1.5f;
			uint32_t nl = 0;
			int ts;
			Cast c;

			for (uint32_t i = 0; i < g_shd.nitems; ++i) {
				const ShItem *it = &g_shd.items[i];
				float d[3] = { it->at[0] - Lp[0],
					       it->at[1] - Lp[1],
					       it->at[2] - Lp[2] };
				float f;

				if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] >
				    r * r)
					continue;
				f = F[0] * d[0] + F[1] * d[1] + F[2] * d[2] +
				    3.0f * 1.41421356f;
				if (fabsf(R[0] * d[0] + R[1] * d[1] +
					  R[2] * d[2]) > f ||
				    fabsf(U[0] * d[0] + U[1] * d[1] +
					  U[2] * d[2]) > f)
					continue;
				list[nl++] = i;
			}
			if (!nl) {
				if (!((g_lamps.lsm_dirty >> layer) & 1u))
					continue;
				ts = shadow_pass_begin(g_lamps.lsm, layer,
						       GFX_PASS_LAMPS, opened);
				pass_close(ts);
				opened = 1;
				g_lamps.lsm_dirty &= ~(1u << layer);
				continue;
			}
			ts = shadow_pass_begin(g_lamps.lsm, layer,
					       GFX_PASS_LAMPS, opened);
			opened = 1;
			vkCmdSetDepthBias(g_cb, 2.0f, 0.0f, 2.0f);
			cast_begin(&c, g_lamps.shm[layer], cf->alpha_ref, pal,
				   st, g_shd.chars);
			for (uint32_t k = 0; k < nl; ++k)
				cast_char(&c, &g_shd.items[list[k]]);
			pass_close(ts);
			g_lamps.lsm_dirty |= 1u << layer;
		}
	}
	g_lamps.nsh = np;
	g_lamps.sh_serial = g_serial;
}

/*
 * Draws the frame's zone into at most one lamp's cube per frame when its slot
 * changed or aged past 600 frames. Other valid slots keep their baked cubes.
 */
static void lamp_zone_cubes(void)
{
	uint32_t size, no = 0;
	int pick_s = -1, stale_s = -1, s, opened = 0;
	const float *L;
	float reach, reach2;
	static struct sort_key *ord;
	static uint32_t ocap;
	VkDescriptorBufferInfo wbi = { 0 }, none = { 0 };

	if (!g_lamps.nsh || g_lamps.sh_serial != g_serial ||
	    g_lamps.zc_serial != g_serial || !g_lamps.nzi || !g_shd.zone[0] ||
	    !g_shd.zone[1])
		return;
	size = g_lamps.lsize;
	if (!g_lamps.zlsm || g_lamps.zlsm->w != size) {
		end_pass();
		gfx_tex_destroy(g_lamps.zlsm);
		g_lamps.zlsm = tex_array(VK_FORMAT_D32_SFLOAT, size, 24);
		memset(g_lamps.z_slot_serial, 0, sizeof(g_lamps.z_slot_serial));
		g_lamps.zlsm_dirty = 0;
		if (!g_lamps.zlsm)
			return;
	}
	for (uint32_t i = 0; i < g_lamps.nsh; ++i) {
		int valid = g_lamps.z_slot_serial[i] &&
			    !memcmp(g_lamps.zpos[i], g_lamps.shpos[i], 16);

		if (!valid) {
			g_lamps.z_slot_serial[i] = 0;
			if (pick_s < 0)
				pick_s = (int)i;
		} else if (stale_s < 0 &&
			   g_serial - g_lamps.z_slot_serial[i] >= 600)
			stale_s = (int)i;
	}
	s = pick_s >= 0 ? pick_s : stale_s;
	if (s < 0)
		return;
	L = g_lamps.shpos[s];
	reach = L[3] + 40.0f;
	reach2 = reach * reach;
	if (g_lamps.nzi > ocap) {
		ocap = g_lamps.nzi < 1024 ? 1024 : g_lamps.nzi * 2;
		ord = (struct sort_key *)realloc(ord, ocap * sizeof(*ord));
	}
	for (uint32_t i = 0; i < g_lamps.nzi; ++i) {
		const LampZoneItem *it = &g_lamps.zi[i];
		const float *w = g_lamps.zw[it->inst];
		float dx = w[12] - L[0], dy = w[13] - L[1], dz = w[14] - L[2];
		uint64_t at, vb_h;

		if (dx * dx + dy * dy + dz * dz > reach2)
			continue;
		at = it->tex != VK_NULL_HANDLE ? 1ull : 0ull;
		vb_h = ((uintptr_t)it->vb >> 4) & 0xffffffffull;
		ord[no].key =
			(at << 62) |
			((uint64_t)(it->prim == GFX_TRIANGLESTRIP) << 61) |
			(vb_h << 20) | (it->tex_id & 0xfffffull);
		ord[no++].idx = i;
	}
	sort_keys(ord, no);
	if (no)
		wbi = ring_put(g_lamps.zw, (size_t)g_lamps.nzw * 64);
	for (uint32_t fc = 0; fc < 6; ++fc) {
		uint32_t layer = (uint32_t)s * 6u + fc;
		int ts;
		Cast c;

		if (!no) {
			if (!((g_lamps.zlsm_dirty >> layer) & 1u))
				continue;
			ts = shadow_pass_begin(g_lamps.zlsm, layer,
					       GFX_PASS_LAMPS, opened);
			pass_close(ts);
			opened = 1;
			g_lamps.zlsm_dirty &= ~(1u << layer);
			continue;
		}
		ts = shadow_pass_begin(g_lamps.zlsm, layer, GFX_PASS_LAMPS,
				       opened);
		opened = 1;
		cast_begin(&c, g_lamps.shm[layer], 0.0f, wbi, none,
			   VK_NULL_HANDLE);
		for (uint32_t k = 0; k < no; ++k) {
			const LampZoneItem *it = &g_lamps.zi[ord[k].idx];

			cast_zone(&c, it->vb, it->tex, it->samp, it->tex_id,
				  it->samp_id, it->inst, it->first, it->count,
				  it->prim);
		}
		pass_close(ts);
		g_lamps.zlsm_dirty |= 1u << layer;
	}
	memcpy(g_lamps.zpos[s], g_lamps.shpos[s], 16);
	g_lamps.z_slot_serial[s] = g_serial;
}

/*
 * Lamp glows (scene_lamp_glow; gfx_metal.m's lamp_glow_vs/fs): a soft sprite at
 * each lamp in its own color, softly hidden by what stands in front (the
 * scene's depth), faded with distance, and added to the scene. GLU is in
 * W_FRAME, the lamps in W_LL, the depth in W_TEX.
 */
static const char GLOW_GLSL[] =
	"struct GLL { vec4 pos, col, att, amb; };\n"
	"layout(std140, set = 0, binding = 0) uniform GLU { mat4 vp; vec4 p; vec4 cam; vec4 zp; vec4 vpr; vec4 pr; } G;\n"
	"#ifdef GFX_VS\n"
	"layout(std430, set = 0, binding = 15) readonly buffer LLB { GLL LS[]; };\n"
	"layout(location = 0) out vec2 o_c;\n"
	"layout(location = 1) flat out vec3 o_col;\n"
	"layout(location = 2) flat out float o_lz;\n"
	"void main() {\n"
	"  GLL l = LS[gl_InstanceIndex];\n"
	"  vec2 c = vec2((gl_VertexIndex & 1) != 0 ? 1.0 : -1.0, (gl_VertexIndex & 2) != 0 ? 1.0 : -1.0);\n"
	"  vec4 q = G.vp * vec4(l.pos.xyz, 1.0);\n"
	"  float dist = length(l.pos.xyz - G.cam.xyz);\n"
	"  float fade = clamp(1.0 - dist / G.p.z, 0.0, 1.0) * step(0.3, q.w);\n"
	"  float size = G.p.x * clamp(l.pos.w / 8.0, 0.5, 2.0);\n"
	"  gl_Position = q + vec4(c * size * G.pr.xy, 0.0, 0.0);\n"
	"  if (fade <= 0.0) gl_Position = vec4(2.0, 2.0, 2.0, 1.0);\n" /* (off screen) */
	"  o_c = c;\n"
	"  o_col = l.col.rgb * (G.p.y * fade);\n"
	"  o_lz = q.w;\n"
	"}\n"
	"#else\n"
	"layout(set = 0, binding = 4) uniform sampler2D dt;\n"
	"layout(location = 0) in vec2 i_c;\n"
	"layout(location = 1) flat in vec3 i_col;\n"
	"layout(location = 2) flat in float i_lz;\n"
	"layout(location = 0) out vec4 oc;\n"
	"void main() {\n"
	"  float r2 = dot(i_c, i_c);\n"
	"  if (r2 >= 1.0) discard;\n"
	"  float d = texelFetch(dt, ivec2(gl_FragCoord.xy), 0).x;\n"
	"  float dn = (d - G.zp.z) / max(G.zp.w - G.zp.z, 1e-6);\n"
	"  float sz = dn >= 0.999999 ? 1e6 : abs(G.zp.y / (dn * G.pr.z - G.zp.x));\n" /* the scene's view depth here */
	"  float vis = clamp((sz - i_lz) / max(G.p.x, 0.1) + 1.0, 0.0, 1.0);\n"
	"  float f = exp(-r2 * 5.0) - 0.0067;\n"
	"  oc = vec4(i_col * (f * vis), 1.0);\n"
	"}\n"
	"#endif\n";

/*
 * Draws the lamp glows onto the finished scene (color, its depth) within the
 * viewport, before what takes the scene from here (the effects' bloom, as
 * Metal's post effects do).
 */
static void post_lamp_glows(GfxTex *color, const GfxScene *s, GfxTex *depth,
			    float vx, float vy, float vw, float vh)
{
	if (g_fxs.scene_lamps <= 0.0f || g_fxs.scene_lamp_glow <= 0.0f ||
	    g_lamps.binned != g_serial || !g_lamps.n || !g_lamps.lb ||
	    !world_init())
		return;
	VkPipeline glow = fmt_pipe(color->vf, FP_GLOW);
	if (!glow)
		return;
	float minz, maxz;
	memcpy(&minz, &s->vp[4], 4);
	memcpy(&maxz, &s->vp[5], 4);
	if (maxz <= minz)
		minz = 0, maxz = 1;
	struct {
		float vp[16], p[4], cam[4], zp[4], vpr[4], pr[4];
	} u = { { 0 } };
	memcpy(u.vp, g_lamps.vp, 64);
	u.p[0] = fmaxf(g_fxs.scene_lamp_glow_size, 0.05f),
	u.p[1] = g_fxs.scene_lamp_glow,
	u.p[2] = fmaxf(g_fxs.scene_lamp_far, 1.0f);
	memcpy(u.cam, g_lamps.cam, 12);
	u.zp[0] = s->proj[10], u.zp[1] = s->proj[14], u.zp[2] = minz,
	u.zp[3] = maxz;
	u.vpr[0] = vx, u.vpr[1] = vy, u.vpr[2] = vw, u.vpr[3] = vh;
	u.pr[0] = s->proj[0], u.pr[1] = s->proj[5],
	u.pr[2] = s->proj[11] < 0.0f ? -1.0f : 1.0f;
	VkViewport v = {
		vx, vy + vh, vw, -vh, 0, 1
	}; /* y up, as the game's draws (set_viewport) */
	int ts;
	VkCommandBuffer cb;

	end_pass();
	tex_transition(cmd(), depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	ts = pass_open(color, 0, 0, VK_ATTACHMENT_LOAD_OP_LOAD, &v,
		       GFX_PASS_LAMPS);
	cb = g_cb;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, glow);
	VkDescriptorBufferInfo bi[2] = {
		ring_put(&u, sizeof u), { g_lamps.lb, g_lamps.lo, g_lamps.lsz }
	};
	VkDescriptorImageInfo ii = { g_near_samp, depth->view,
				     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w[3];
	desc_write(&w[0], W_FRAME, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi[0],
		   NULL);
	desc_write(&w[1], W_LL, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[1],
		   NULL);
	desc_write(&w[2], W_TEX, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		   NULL, &ii);
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0, 3, w);
	vkCmdDraw(cb, 4, g_lamps.n, 0, 0);
	pass_close(ts);
	depth->used = g_serial, depth->rec = g_cb_index;
}

/*
 * The effects a batch's draws take (shadows, occlusion, highlights, lamps,
 * bounce light). Their uniforms and writes are made once a batch, and every
 * draw pushes them after its own.
 */
typedef struct WorldFx {
	uint32_t wk; /* WK_SHADOW, WK_AO, WK_SPEC, WK_LAMPS, WK_GI */
	VkDescriptorBufferInfo sbi, abi, pbi, gbi[2];
	VkDescriptorImageInfo si[5], aii, gii[2];
	LampBind lb;
} WorldFx;

/*
 * Builds the effects' writes into w (x holds what they point at) and returns
 * how many. f is the zone's batch (its occlusion noted, lamps binned, items
 * kept for the cubes, per pixel only), or NULL for the characters'.
 */
static uint32_t world_fx(WorldFx *x, const GfxWorldFrame *f, GfxTex *depth,
			 VkWriteDescriptorSet *w)
{
	int pixel = !f || f->mode == 2;
	int shadow = shadow_uniforms(&x->sbi);
	if (f)
		ao_note(f, depth);
	int ao = ao_uniforms(&x->abi);
	int spec = spec_uniforms(shadow && pixel, &x->pbi);
	int lamps = pixel && lamps_bind(&x->lb, f ? f->view : NULL,
					f ? f->proj : NULL, f ? f->vp : NULL);
	if (lamps && f)
		lamp_zone_collect(f);
	int gi = gi_uniforms(&x->gbi[0]);
	x->wk = (shadow ? WK_SHADOW : 0) | (ao ? WK_AO : 0) |
		(spec ? WK_SPEC : 0) | (lamps ? WK_LAMPS : 0) |
		(gi ? WK_GI : 0);
	uint32_t nw = shadow ? shadow_writes(w, &x->sbi, x->si) : 0;
	if (ao)
		nw += ao_writes(&w[nw], &x->abi, &x->aii);
	if (spec)
		desc_write(&w[nw++], W_SP, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &x->pbi, NULL);
	if (lamps)
		nw += lamps_writes(&w[nw], &x->lb);
	if (gi)
		nw += gi_writes(&w[nw], x->gbi, x->gii);
	return nw;
}

int gfx_world_draw(const GfxWorldFrame *f)
{
	if (!g_dev || !f->nitem || !world_init())
		return 0;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	/*
	 * When timed, it gets its own render pass. That costs an extra load and
	 * store of the target, only while timing.
	 */
	int timed = gfx_pass_timing_on();
	if (timed)
		end_pass(), g_pass_next = GFX_PASS_WORLD;
	if (g_shd.on)
		tex_sample(g_shd.zmap), tex_sample(g_shd.cmap),
			tex_sample(g_shd.cmt);
	if (g_gi.on)
		tex_sample(g_gi.irr), tex_sample(g_gi.dis);
	if (g_fxs.scene_ao > 0.0f && g_sao.made && g_sao.made + 2 >= g_serial &&
	    g_sao.hist[g_sao.cur])
		tex_sample(g_sao.hist[g_sao.cur]);
	if (g_fxs.scene_lamps > 0.0f && g_lamps.n && g_lamps.set == g_serial) {
		tex_sample(g_lamps.lsm);
		tex_sample(g_lamps.zlsm);
		tex_sample(g_lamps.dummy);
	}
	{
		GfxTex *prev = NULL;

		for (uint32_t i = 0; i < f->nitem; ++i) {
			GfxTex *t = f->item[i].tex;

			if (t && t != prev) {
				prev = t;
				if (t->type == GFX_TEX_2D)
					tex_sample_fast(t);
			}
		}
	}
	if (!begin_pass()) {
		g_pass_next = -1;
		return 0;
	}
	GfxTex *depth = depth_attachment();
	int drew = 0;
	if (!set_viewport(f->vp))
		goto done;
	VkCommandBuffer cb = g_cb;
	struct {
		float vp[16];
		float params[4];
	} fu;
	gfx_mat_mul(fu.vp, f->view, f->proj);
	fu.params[0] = f->alpha_ref, fu.params[1] = f->pixel[0],
	fu.params[2] = f->pixel[1], fu.params[3] = 0.0f;
	VkDescriptorBufferInfo bi[4];
	bi[0] = ring_put(&fu, sizeof fu);
	size_t isz = (size_t)f->ninst * sizeof(GfxWorldInst);
	bi[1] = ring_put(f->inst, isz);
	GfxWorldLight none;
	memset(&none, 0, sizeof none);
	uint32_t nl = f->nlight ? f->nlight : 1;
	bi[2] = ring_put(f->nlight ? f->light : &none,
			 (size_t)nl * sizeof none);
	world_state(depth);
	/*
	 * Batch-invariant Set 0 bindings pushed once; Set 1 bindless table
	 * bound once. Per-item loop only pushes changed W_VB (and W_TEX when
	 * bindless is unavailable).
	 */
	{
		VkWriteDescriptorSet w[W_COUNT];
		WorldFx x;
		uint32_t nw, wk, sv, no = 0, found = 0;
		static struct sort_key *ord;
		static uint32_t ocap;
		VkPipeline pipes[4], cur = VK_NULL_HANDLE;
		int cull = -1, bias = INT_MIN, write = -1, topo = -1;
		VkBuffer last_vb = VK_NULL_HANDLE;
		VkImageView last_tex = VK_NULL_HANDLE;
		VkSampler last_samp = VK_NULL_HANDLE;
		uint64_t last_pk = 0;
		VkSampler last_sp = VK_NULL_HANDLE;
		uint32_t last_sid = 0;

		desc_write(&w[0], W_FRAME, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &bi[0], NULL);
		desc_write(&w[1], W_INST, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &bi[1], NULL);
		desc_write(&w[2], W_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &bi[2], NULL);
		nw = 3 + world_fx(&x, f, depth, &w[3]);
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0,
		       nw, w);
		if (g_has_bindless && g_bindless.set)
			vkCmdBindDescriptorSets(cb,
						VK_PIPELINE_BIND_POINT_GRAPHICS,
						g_world.layout, 1, 1,
						&g_bindless.set, 0, NULL);
		wk = (f->mode == 2 ? WK_PIXEL : 0) | x.wk;
		sv = sh_variant(0);
		/*
		 * Build draw order: sort contiguous opaque runs by state/VB/
		 * texture while preserving exact order for blended items.
		 */
		if (f->nitem > ocap) {
			ocap = f->nitem < 1024 ? 1024 : f->nitem * 2;
			ord = (struct sort_key *)realloc(ord,
							 ocap * sizeof(*ord));
		}
		for (uint32_t i = 0; i < f->nitem; ++i) {
			const GfxWorldItem *it = &f->item[i];
			GfxTex *tex = it->tex ? it->tex : g_white2d;
			uint32_t run_start;

			if (!it->vb || !tex || !it->count ||
			    tex->type != GFX_TEX_2D)
				continue;
			if (it->flags & GFX_WORLD_BLEND) {
				ord[no].key = 0;
				ord[no++].idx = i;
				continue;
			}
			run_start = no;
			while (i < f->nitem) {
				const GfxWorldItem *q = &f->item[i];
				GfxTex *qt = q->tex ? q->tex : g_white2d;
				uint64_t at, c, stp, vbh, tid;

				if (!q->vb || !qt || !q->count ||
				    qt->type != GFX_TEX_2D) {
					++i;
					continue;
				}
				if (q->flags & GFX_WORLD_BLEND) {
					--i;
					break;
				}
				at = (q->flags & GFX_WORLD_ATEST) != 0;
				c = (q->flags & GFX_WORLD_TWOSIDED) ? 0 :
				    (q->flags & GFX_WORLD_MIRRORED) ? 1 :
								      2;
				stp = q->prim == GFX_TRIANGLESTRIP;
				vbh = ((uintptr_t)q->vb->b >> 4) &
				      0xffffffffull;
				tid = g_has_bindless ?
					      (uint64_t)bindless_tex_fast(qt) :
					      (((uintptr_t)qt >> 4) &
					       0xfffffull);
				ord[no].key = (at << 62) | (c << 60) |
					      (stp << 59) | (vbh << 20) |
					      (tid & 0xfffffull);
				ord[no++].idx = i++;
			}
			if (no - run_start > 1)
				sort_keys(&ord[run_start], no - run_start);
		}
		for (uint32_t k = 0; k < no; ++k) {
			const GfxWorldItem *it = &f->item[ord[k].idx];
			GfxTex *tex = it->tex ? it->tex : g_white2d;
			int blend = (it->flags & GFX_WORLD_BLEND) != 0;
			int at = (it->flags & GFX_WORLD_ATEST) != 0;
			int pk_idx = blend << 1 | at;
			VkPipeline p;
			int c, zb, strip;
			GfxSampler sk;
			uint64_t spk;
			uint32_t sid, tid, inw = 0;
			VkSampler sp;
			VkWriteDescriptorSet iw[2];
			VkDescriptorImageInfo ii;
			uint32_t dc[4];

			if (!(found >> pk_idx & 1)) {
				pipes[pk_idx] = world_pipeline(
					0, wk | (at ? WK_ATEST : 0), sv, blend,
					depth);
				found |= 1u << pk_idx;
			}
			p = pipes[pk_idx];
			if (!p)
				continue;
			if (p != cur) {
				vkCmdBindPipeline(
					cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
				cur = p;
			}
			if ((!blend) != write) {
				vkCmdSetDepthWriteEnable(cb, depth && !blend ?
								     VK_TRUE :
								     VK_FALSE);
				write = !blend;
			}
			c = (it->flags & GFX_WORLD_TWOSIDED) ? 0 :
			    (it->flags & GFX_WORLD_MIRRORED) ? 1 :
							       2;
			if (c != cull) {
				vkCmdSetCullMode(
					cb, c == 2 ? VK_CULL_MODE_BACK_BIT :
					    c == 1 ? VK_CULL_MODE_FRONT_BIT :
						     VK_CULL_MODE_NONE);
				cull = c;
			}
			zb = blend ? f->zbias_blend : f->zbias_opaque;
			if (zb != bias) {
				vkCmdSetDepthBias(cb, -(float)zb, 0.0f,
						  -(float)zb * 0.5f);
				bias = zb;
			}
			strip = it->prim == GFX_TRIANGLESTRIP;
			if (strip != topo) {
				vkCmdSetPrimitiveTopology(cb,
							  vk_prim(it->prim));
				topo = strip;
			}
			sk = it->samp;
			sk.addr_u = sk.addr_v = sk.addr_w =
				(it->flags & GFX_WORLD_CLAMP) ? 3 : 1;
			if (g_fxs.fx != 0.0f && g_fxs.aniso > 1.0f &&
			    tex->levels > 1 && tex->levels < 32 &&
			    sk.min >= 2 &&
			    tex->filled == (1u << tex->levels) - 1) {
				sk.min = 3;
				sk.mip = 2;
				sk.max_aniso = (uint8_t)(g_fxs.aniso > 16.0f ?
								 16.0f :
								 g_fxs.aniso);
			}
			spk = sampler_pack_key(&sk);
			if (spk != last_pk) {
				last_sp = sampler_by_key(&sk, spk, &last_sid);
				last_pk = spk;
			}
			sp = last_sp;
			sid = last_sid;
			tid = bindless_tex_fast(tex);
			if (it->vb->b != last_vb) {
				bi[3] = (VkDescriptorBufferInfo){
					it->vb->b, 0, VK_WHOLE_SIZE
				};
				desc_write(&iw[inw++], W_VB,
					   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
					   &bi[3], NULL);
				last_vb = it->vb->b;
			}
			if (!g_has_bindless &&
			    (tex->view != last_tex || sp != last_samp)) {
				ii = (VkDescriptorImageInfo){
					sp, tex->view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				};
				desc_write(&iw[inw++], W_TEX, COMB_SAMP_TYPE,
					   NULL, &ii);
				last_tex = tex->view;
				last_samp = sp;
			}
			if (inw)
				p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
				       g_world.layout, 0, inw, iw);
			dc[0] = it->inst;
			dc[1] = it->flags;
			dc[2] = tid;
			dc[3] = sid;
			vkCmdPushConstants(cb, g_world.layout,
					   VK_SHADER_STAGE_VERTEX_BIT |
						   VK_SHADER_STAGE_FRAGMENT_BIT,
					   0, sizeof(dc), dc);
			it->vb->used = g_serial;
			tex->used = g_serial;
			tex->rec = g_cb_index;
			vkCmdDraw(cb, vertex_count(it->prim, it->count), 1,
				  it->first, 0);
			++drew;
		}
	}
	g_bound = VK_NULL_HANDLE,
	g_dyn.valid = 0; /* the game's next draw binds its own */
done:
	if (timed)
		end_pass();
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0, g_prof.draws += drew;
	return drew > 0;
}

int gfx_chars_env(void)
{
	return 1;
}

int gfx_chars_draw(const GfxCharFrame *f)
{
	if (!g_dev || !f->nitem || !f->nbones || !world_init())
		return 0;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	int timed = gfx_pass_timing_on();
	if (timed)
		end_pass(), g_pass_next = GFX_PASS_CHARS;
	if (g_shd.on)
		tex_sample(g_shd.zmap), tex_sample(g_shd.cmap),
			tex_sample(g_shd.cmt);
	if (g_gi.on)
		tex_sample(g_gi.irr), tex_sample(g_gi.dis);
	if (g_fxs.scene_ao > 0.0f && g_sao.made && g_sao.made + 2 >= g_serial &&
	    g_sao.hist[g_sao.cur])
		tex_sample(g_sao.hist[g_sao.cur]);
	if (g_fxs.scene_lamps > 0.0f && g_lamps.n && g_lamps.set == g_serial) {
		tex_sample(g_lamps.lsm);
		tex_sample(g_lamps.zlsm);
		tex_sample(g_lamps.dummy);
	}
	{
		GfxTex *prev = NULL, *prev_e = NULL;

		for (uint32_t i = 0; i < f->nitem; ++i) {
			GfxTex *t = f->item[i].tex;
			GfxTex *et = f->item[i].env ? f->item[i].env_tex : NULL;

			if (t && t != prev) {
				prev = t;
				if (t->type == GFX_TEX_2D)
					tex_sample_fast(t);
			}
			if (et && et != prev_e) {
				prev_e = et;
				if (et != g_rt && (et->type == GFX_TEX_2D ||
						   et->type == GFX_TEX_CUBE))
					tex_sample_fast(et);
			}
		}
	}
	if (!begin_pass()) {
		g_pass_next = -1;
		return 0;
	}
	GfxTex *depth = depth_attachment();
	int drew = 0;
	VkDescriptorBufferInfo bi[5];
	VkDescriptorImageInfo di[2];
	VkWriteDescriptorSet w[W_COUNT];
	uint32_t nw = 0;
	WorldFx x;
	VkCommandBuffer cb = g_cb;
	size_t psz = (size_t)f->nbones * 64,
	       ssz = (size_t)f->nstate * sizeof(GfxCharState);
	int shadow;
	uint32_t sv;
	VkPipeline p_plain, p_env = VK_NULL_HANDLE;
	VkPipeline cur_pipe = VK_NULL_HANDLE;
	int topo = -1;
	VkBuffer last_vb = VK_NULL_HANDLE, last_uv = VK_NULL_HANDLE,
		 last_ib = VK_NULL_HANDLE;
	VkIndexType last_itype = VK_INDEX_TYPE_MAX_ENUM;
	VkImageView last_tex = VK_NULL_HANDLE, last_etex = VK_NULL_HANDLE,
		    last_ecube = VK_NULL_HANDLE;
	VkSampler last_samp = VK_NULL_HANDLE, last_esamp = VK_NULL_HANDLE,
		  last_ecsamp = VK_NULL_HANDLE;
	struct {
		float params[4];
		uint32_t palette, state, mirror, tex;
		float lag[4];
		uint32_t env, env_tex, pad0, pad1;
	} pc = { { f->alpha_ref, f->pixel[0], f->pixel[1], 0.0f },
		 0,
		 0,
		 0,
		 0,
		 { 0.0f, 0.0f, 0.0f, 0.0f },
		 0,
		 0,
		 0,
		 0 };

#if !defined(GFX_QUEUE)
	if (g_shd.saved_serial == g_serial &&
	    g_shd.saved_pal_ptr == f->palette &&
	    g_shd.saved_nbones == f->nbones && g_shd.saved_st_ptr == f->state &&
	    g_shd.saved_nstate == f->nstate) {
		bi[0] = g_shd.saved_pal_bi;
		bi[1] = g_shd.saved_st_bi;
	} else
#endif
	{
		bi[0] = ring_put(f->palette, psz);
		bi[1] = ring_put(f->state, ssz);
	}
	desc_write(&w[nw++], W_INST, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[0],
		   NULL);
	desc_write(&w[nw++], W_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		   &bi[1], NULL);
	if (f->nenv && f->env) {
		bi[4] = ring_put(f->env, (size_t)f->nenv * sizeof(GfxCharEnv));
		desc_write(&w[nw++], W_ENV, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &bi[4], NULL);
		if (!g_has_bindless) {
			di[0] = (VkDescriptorImageInfo){
				g_lin_samp, g_dummy2d->view,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			};
			di[1] = (VkDescriptorImageInfo){
				g_lin_samp, g_dummycube->view,
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			};
			desc_write(&w[nw++], W_ENV_TEX,
				   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				   NULL, &di[0]);
			desc_write(&w[nw++], W_ENV_CUBE,
				   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
				   NULL, &di[1]);
		}
	}
	nw += world_fx(&x, NULL, depth, &w[nw]);
	shadow = (x.wk & WK_SHADOW) != 0;
	sv = sh_variant(1);
	p_plain = world_pipeline(1, x.wk, sv, 0, depth);
	if (!p_plain || !set_viewport(f->vp))
		goto done;
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_world.layout, 0, nw, w);
	if (g_has_bindless && g_bindless.set)
		vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					g_world.layout, 1, 1, &g_bindless.set,
					0, NULL);
	world_state(depth);
	vkCmdSetDepthWriteEnable(cb, depth ? VK_TRUE : VK_FALSE);
	vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
	vkCmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f);
	{
		static struct sort_key *ord;
		static uint32_t ocap;
		uint32_t no = 0;
		uint64_t last_pk = 0, last_epk = 0;
		VkSampler last_sp = VK_NULL_HANDLE, last_esp = VK_NULL_HANDLE;
		uint32_t last_sid = 0, last_esid = 0;
		const VkImageLayout ro =
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		const VkPrimitiveTopology t_strip =
			VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
		const VkPrimitiveTopology t_list =
			VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

		if (f->nitem > ocap) {
			ocap = f->nitem < 1024 ? 1024 : f->nitem * 2;
			ord = (struct sort_key *)realloc(ord,
							 ocap * sizeof(*ord));
		}
		for (uint32_t i = 0; i < f->nitem; ++i) {
			const GfxCharItem *it = &f->item[i];
			GfxTex *et;
			int use_env;
			uint32_t first_idx = i, ic = 1;
			uint64_t vbh, uvh, ibh, tid;

			if (!it->vb || !it->uv || !it->ib || !it->tex ||
			    !it->count || it->tex->type != GFX_TEX_2D ||
			    it->state >= f->nstate || it->palette >= f->nbones)
				continue;
			et = it->env && it->env - 1 < f->nenv && f->env ?
				     it->env_tex :
				     NULL;
			use_env = et && et != g_rt &&
				  (et->type == GFX_TEX_2D ||
				   et->type == GFX_TEX_CUBE);
			if (use_env && !p_env)
				p_env = world_pipeline(1, x.wk | WK_ENV, sv, 0,
						       depth);
			if (use_env && !p_env)
				use_env = 0;
			if (i + 1 < f->nitem &&
			    chars_can_pair(it, &f->item[i + 1])) {
				ic = 2;
				++i;
			}
			vbh = ((uintptr_t)it->vb->b >> 4) & 0xffffffull;
			uvh = ((uintptr_t)it->uv->b >> 4) & 0xfffull;
			ibh = ((uintptr_t)it->ib->b >> 4) & 0x3fffull;
			tid = g_has_bindless ?
				      (uint64_t)bindless_tex_fast(it->tex) :
				      (((uintptr_t)it->tex >> 4) & 0xfffull);
			ord[no].key = ((uint64_t)(use_env != 0) << 63) |
				      ((uint64_t)(it->prim == GFX_TRIANGLESTRIP)
				       << 62) |
				      (vbh << 38) | (uvh << 26) | (ibh << 12) |
				      (tid & 0xfffull);
			ord[no++].idx = first_idx |
					(ic == 2 ? 0x80000000u : 0u);
		}
		if (depth && no > 1)
			sort_keys(ord, no);
		for (uint32_t k = 0; k < no; ++k) {
			uint32_t idx = ord[k].idx & 0x7fffffffu;
			uint32_t ic = (ord[k].idx >> 31) + 1u;
			const GfxCharItem *it = &f->item[idx];
			GfxTex *et;
			int use_env, strip, ecube = 0;
			VkPipeline p = p_plain;
			uint32_t sid, tid, esid = 0, etid = 0, inw = 0;
			uint64_t pk;
			VkSampler sp, esp = VK_NULL_HANDLE;
			VkWriteDescriptorSet iw[4];
			VkDescriptorImageInfo ii[2];
			VkIndexType itype;

			et = it->env && it->env - 1 < f->nenv && f->env ?
				     it->env_tex :
				     NULL;
			use_env = et && et != g_rt && p_env &&
				  (et->type == GFX_TEX_2D ||
				   et->type == GFX_TEX_CUBE);
			if (use_env)
				p = p_env;
			if (p != cur_pipe) {
				vkCmdBindPipeline(
					cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
				cur_pipe = p;
			}
			strip = it->prim == GFX_TRIANGLESTRIP;
			if (strip != topo) {
				vkCmdSetPrimitiveTopology(cb, strip ? t_strip :
								      t_list);
				topo = strip;
			}
			tid = bindless_tex_fast(it->tex);
			pk = sampler_pack_key(&it->samp);
			if (pk != last_pk) {
				last_sp = sampler_by_key(&it->samp, pk,
							 &last_sid);
				last_pk = pk;
			}
			sp = last_sp;
			sid = last_sid;
			if (use_env) {
				uint64_t epk = sampler_pack_key(&it->env_samp);

				ecube = et->type == GFX_TEX_CUBE;
				etid = bindless_tex_fast(et);
				if (epk != last_epk) {
					last_esp = sampler_by_key(
						&it->env_samp, epk, &last_esid);
					last_epk = epk;
				}
				esp = last_esp;
				esid = last_esid;
				et->used = g_serial;
				et->rec = g_cb_index;
			}
			if (it->vb->b != last_vb) {
				bi[2] = (VkDescriptorBufferInfo){
					it->vb->b, 0, VK_WHOLE_SIZE
				};
				desc_write(&iw[inw++], W_VB,
					   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
					   &bi[2], NULL);
				last_vb = it->vb->b;
			}
			if (it->uv->b != last_uv) {
				bi[3] = (VkDescriptorBufferInfo){
					it->uv->b, 0, VK_WHOLE_SIZE
				};
				desc_write(&iw[inw++], W_UV,
					   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
					   &bi[3], NULL);
				last_uv = it->uv->b;
			}
			if (!g_has_bindless) {
				VkDescriptorType dt = COMB_SAMP_TYPE;

				if (it->tex->view != last_tex ||
				    sp != last_samp) {
					ii[0] = (VkDescriptorImageInfo){
						sp, it->tex->view, ro
					};
					desc_write(&iw[inw++], W_TEX, dt, NULL,
						   &ii[0]);
					last_tex = it->tex->view;
					last_samp = sp;
				}
				if (use_env) {
					if (ecube && (et->view != last_ecube ||
						      esp != last_ecsamp)) {
						ii[1] = (VkDescriptorImageInfo){
							esp, et->view, ro
						};
						desc_write(&iw[inw++],
							   W_ENV_CUBE, dt, NULL,
							   &ii[1]);
						last_ecube = et->view;
						last_ecsamp = esp;
					} else if (!ecube &&
						   (et->view != last_etex ||
						    esp != last_esamp)) {
						ii[1] = (VkDescriptorImageInfo){
							esp, et->view, ro
						};
						desc_write(&iw[inw++],
							   W_ENV_TEX, dt, NULL,
							   &ii[1]);
						last_etex = et->view;
						last_esamp = esp;
					}
				}
			}
			if (inw)
				p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
				       g_world.layout, 0, inw, iw);
			pc.palette = it->palette;
			pc.state = it->state;
			pc.mirror = it->mirror;
			pc.tex = (sid << 16) | (tid & 0xffffu);
			pc.env = use_env ? ((ecube ? 0x80000000u : 0u) |
					    it->env) :
					   0u;
			pc.env_tex = 0u;
			if (use_env)
				pc.env_tex = (esid << 16) | (etid & 0xffffu);
			if (shadow)
				char_lag(f, it, pc.lag);
			vkCmdPushConstants(cb, g_world.layout,
					   VK_SHADER_STAGE_VERTEX_BIT |
						   VK_SHADER_STAGE_FRAGMENT_BIT,
					   0, sizeof(pc), &pc);
			itype = it->index_size == 4 ? VK_INDEX_TYPE_UINT32 :
						      VK_INDEX_TYPE_UINT16;
			if (it->ib->b != last_ib || itype != last_itype) {
				vkCmdBindIndexBuffer(cb, it->ib->b, 0, itype);
				last_ib = it->ib->b;
				last_itype = itype;
			}
			it->vb->used = it->uv->used = it->ib->used = g_serial;
			it->tex->used = g_serial;
			it->tex->rec = g_cb_index;
			vkCmdDrawIndexed(cb, vertex_count(it->prim, it->count),
					 ic, it->first, 0, 0);
			++drew;
		}
	}
	g_bound = VK_NULL_HANDLE, g_dyn.valid = 0;
done:
	if (timed)
		end_pass();
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0, g_prof.draws += drew;
	return drew > 0;
}

/*
 * A buffer of at least need bytes in *b: GPU-only, or CPU-written (host). When
 * too small it is remade 1.5 times as large, or exactly need bytes if exact
 * (for one made once, like the bounce light's zone). The old one goes once the
 * GPU is past it.
 */
static int rt_buffer_ex(RtBuf *b, VkDeviceSize need, VkBufferUsageFlags usage,
			int host, int exact)
{
	if (b->b && b->size >= need)
		return 0;
	if (b->b)
		trash(2, (uint64_t)(uintptr_t)b->b, b->m),
			b->b = VK_NULL_HANDLE;
	need = (need + (exact ? 0 : need / 2) + 65535) & ~(VkDeviceSize)65535;
	VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = need;
	bi.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
	VmaAllocationCreateInfo ai = { 0 };
	ai.usage = VMA_MEMORY_USAGE_AUTO;
	if (host)
		ai.flags =
			VMA_ALLOCATION_CREATE_MAPPED_BIT |
			VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
	VmaAllocationInfo info;
	if (vmaCreateBuffer(g_vma, &bi, &ai, &b->b, &b->m, &info) !=
	    VK_SUCCESS) {
		fprintf(stderr,
			"[recomp] gfx: ray tracing: a buffer of %llu bytes failed\n",
			(unsigned long long)need);
		b->b = VK_NULL_HANDLE, b->size = 0;
		return -1;
	}
	b->size = need, b->p = info.pMappedData;
	VkBufferDeviceAddressInfo ad = {
		VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO
	};
	ad.buffer = b->b;
	b->addr = vkGetBufferDeviceAddress(g_dev, &ad);
	return 1;
}

static int rt_buffer(RtBuf *b, VkDeviceSize need, VkBufferUsageFlags usage,
		     int host)
{
	return rt_buffer_ex(b, need, usage, host, 0);
}

/*
 * An acceleration structure of at least need bytes in *s, over its own buffer
 * (exact as in rt_buffer_ex)
 */
static int rt_structure_ex(VkAccelerationStructureKHR *s, RtBuf *buf,
			   VkDeviceSize need,
			   VkAccelerationStructureTypeKHR type, int exact)
{
	int grown = rt_buffer_ex(
		buf, need,
		VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, 0,
		exact);
	if (grown < 0)
		return 0;
	if (*s && !grown)
		return 1;
	if (*s)
		trash(3, (uint64_t)(uintptr_t)*s, VK_NULL_HANDLE),
			*s = VK_NULL_HANDLE;
	VkAccelerationStructureCreateInfoKHR ci = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR
	};
	ci.buffer = buf->b, ci.size = buf->size, ci.type = type;
	return vkCreateAccelerationStructureKHR(g_dev, &ci, NULL, s) ==
	       VK_SUCCESS;
}

static int rt_structure(VkAccelerationStructureKHR *s, RtBuf *buf,
			VkDeviceSize need, VkAccelerationStructureTypeKHR type)
{
	return rt_structure_ex(s, buf, need, type, 0);
}

static void rt_free(RtBuf *b)
{
	if (b->b)
		trash(2, (uint64_t)(uintptr_t)b->b, b->m);
	memset(b, 0, sizeof *b);
}

/*
 * --- the scene renderer's bounce light (gfx_gi_zone, gfx_gi_frame) ---
 *
 * gfx_gi_metal.inc's, on Vulkan (see its notes). The shading side is GI_GLSL,
 * the state g_gi. The same kernels run as compute passes with ray queries:
 * - The zone is flattened into world-space triangles (GI_FLATTEN) and built
 *   into one bottom-level structure, with one instance of it at the top.
 * - Each frame's share of the probes is traced (GI_SCROLL, GI_TRACE) and
 *   blended into the two atlases (GI_BLEND, distances first). The zone's and
 *   characters' functions sample these storage images (W_GI).
 *
 * The work is recorded into the frame's command buffer outside a pass, where
 * Metal commits its own command buffer ahead of the frame's. The zone's
 * structure is built and waited for once, as it loads. Without ray queries
 * (g_has_rt) both calls do nothing. Both atlases are RGBA16F. Metal's distance
 * atlas is RG16F, an extended storage format here.
 */
static const char GI_KERNELS_GLSL[] =
	"#if defined(GI_TRACE)\n"
	"#extension GL_EXT_ray_query : require\n"
	"#endif\n"
	"#define sat(x) clamp(x, 0.0, 1.0)\n"
	"#if defined(GI_FLATTEN)\n" GI_OCT_GLSL
	/*
	 * The zone flattened: triangle t of an item into world space, with its
	 * albedo and normal (facing as its vertex normals do, corners turned to
	 * match). Flags: 1 textured, 2 two-sided. I holds the item's world
	 * matrix and its inverse, a (first vertex, triangles, primitive, its
	 * first triangle in the list) and b (flags, the texture's level).
	 */
	"layout(local_size_x = 64) in;\n"
	"layout(std430, set = 0, binding = 10) readonly buffer VBB { uint vb[]; };\n"
	"layout(set = 0, binding = 11) uniform sampler2D tx;\n"
	"layout(std430, set = 0, binding = 12) writeonly buffer POSB { float pos[]; };\n"
	"layout(std430, set = 0, binding = 3) writeonly buffer ATB { uvec2 attr[]; };\n"
	"layout(std140, set = 0, binding = 13) uniform FIB { mat4 world, inv; uvec4 a; uvec4 b; } I;\n"
	"void main() {\n"
	"  uint t = gl_GlobalInvocationID.x;\n"
	"  if (t >= I.a.y) return;\n"
	"  uint v0 = I.a.x + (I.a.z == 5u ? t : 3u * t);\n"
	"  uint vi[3] = uint[3](v0, v0 + 1u, v0 + 2u);\n"
	"  if (I.a.z == 5u && (t & 1u) != 0u) { vi[0] = v0 + 1u; vi[1] = v0; }\n" /* a strip's odd triangles wind the other way */
	"  vec3 p[3];\n"
	"  vec3 n = vec3(0.0);\n"
	"  vec4 vc = vec4(0.0), tc = vec4(0.0);\n"
	"  vec2 uvc = vec2(0.0);\n"
	"  bool tex = (I.b.x & 1u) != 0u;\n"
	"  float lv = float(I.b.y);\n"
	"  for (int k = 0; k < 3; ++k) {\n"
	"    uint b = vi[k] * 9u;\n" /* 36-byte vertices: position, normal, D3DCOLOR, uv */
	"    p[k] = (I.world * vec4(uintBitsToFloat(uvec3(vb[b], vb[b + 1u], vb[b + 2u])), 1.0)).xyz;\n"
	"    n += (vec4(uintBitsToFloat(uvec3(vb[b + 3u], vb[b + 4u], vb[b + 5u])), 0.0) * I.inv).xyz;\n"
	"    vc += unpackUnorm4x8(vb[b + 6u]).zyxw;\n"
	"    vec2 uv = uintBitsToFloat(uvec2(vb[b + 7u], vb[b + 8u]));\n"
	"    uvc += uv;\n"
	"    if (tex) tc += textureLod(tx, uv, lv);\n"
	"  }\n"
	"  uvc /= 3.0;\n"
	"  tc = tex ? (tc + textureLod(tx, uvc, lv)) * 0.25 : vec4(0.5);\n"
	"  vc /= 3.0;\n"
	"  vec3 fn = cross(p[1] - p[0], p[2] - p[0]);\n"
	"  if (dot(fn, n) < 0.0) { vec3 x = p[1]; p[1] = p[2]; p[2] = x; fn = -fn; }\n"
	"  float fl = length(fn);\n"
	"  if (!(fl > 1e-12)) { p[1] = p[0]; p[2] = p[0]; }\n" /* nothing: a degenerate triangle no ray hits */
	"  fn = fl > 1e-12 ? fn / fl : vec3(0.0, -1.0, 0.0);\n"
	"  uint o = I.a.w + t;\n"
	"  for (int k = 0; k < 3; ++k) {\n"
	"    uint q = 9u * o + 3u * uint(k);\n"
	"    pos[q] = p[k].x; pos[q + 1u] = p[k].y; pos[q + 2u] = p[k].z;\n"
	"  }\n"
	"  vec3 alb = min(2.0 * tc.rgb * vc.rgb, vec3(0.9));\n"
	"  attr[o] = uvec2(packUnorm4x8(vec4(alb, float(I.b.x & 2u) / 255.0)), packUnorm2x16(gi_oct(fn) * 0.5 + 0.5));\n"
	"}\n"
	"#else\n"
	"#define GI_B_GU 0\n#define GI_B_PS 1\n#define GI_B_IR 8\n#define GI_B_DS 9\n#define GI_PS_Q\n" GI_GLSL
	/* Probe l's world cell */
	"ivec3 gi_cell(uint l) {\n"
	"  ivec3 s = ivec3(int(l) % G.dims.x, (int(l) / G.dims.x) % G.dims.y, int(l) / (G.dims.x * G.dims.y));\n"
	"  return G.base.xyz + gi_slot(s - G.base.xyz);\n"
	"}\n"
	/*
	 * Ray r of n: a spherical Fibonacci direction, turned by this update's
	 * rotation
	 */
	"vec3 gi_ray(uint r) {\n"
	"  float n = float(G.n.x), z = 1.0 - (2.0 * float(r) + 1.0) / n, s = sqrt(sat(1.0 - z * z));\n"
	"  float ph = 6.2831853 * fract(float(r) * 0.6180340);\n"
	"  return normalize((G.rot * vec4(cos(ph) * s, sin(ph) * s, z, 0.0)).xyz);\n"
	"}\n"
	"#if defined(GI_SCROLL)\n" /* the cells new to the grid: cleared, not used till traced */
	"layout(local_size_x = 64) in;\n"
	"layout(std430, set = 0, binding = 2) buffer PCB { ivec4 PC[]; };\n"
	"void main() {\n"
	"  uint l = gl_GlobalInvocationID.x;\n"
	"  if (l >= uint(G.dims.w)) return;\n"
	"  ivec3 c = gi_cell(l);\n"
	"  if (any(notEqual(PC[l].xyz, c)) || PC[l].w == 0) { PC[l] = ivec4(c, 1); PS[l] = 0u; }\n"
	"}\n"
	"#elif defined(GI_TRACE)\n"
	/*
	 * Ray x of this update's probe y: what it brings back (rgb) and how far
	 * it went (a; < 0 a backface, 1e4 the sky)
	 */
	"layout(local_size_x = 64) in;\n"
	"struct GL { vec4 pos, diffuse, ambient, att; };\n" /* GfxWorldLight */
	"layout(std430, set = 0, binding = 3) readonly buffer ATB { uvec2 attr[]; };\n"
	"layout(std430, set = 0, binding = 4) readonly buffer LTB { GL LT[]; };\n"
	"layout(std430, set = 0, binding = 5) writeonly buffer RBB { vec4 RB[]; };\n"
	"layout(set = 0, binding = 6) uniform accelerationStructureEXT gas;\n"
	/* The shadows' uniforms (SHADOW_GLSL's SH) and their zone layer */
	"layout(std140, set = 0, binding = 7) uniform SHB { mat4 m[4]; vec4 cas[4]; vec4 cbox[4]; vec4 dir; vec4 cam; vec4 info;\n"
	"  mat4 cm[4]; vec4 ctx; vec4 pk; vec4 sdir; } S;\n"
	"layout(set = 0, binding = 14) uniform sampler2DArray zm;\n"
	/*
	 * The sun's or moon's shadow at X (normal n) from the zone's cascades,
	 * in one texel read. 1 lit, 0 shadowed, -1 outside them (then a ray is
	 * used).
	 */
	"float gi_cascade(vec3 X, vec3 n) {\n"
	"  float d = length(X - S.cam.xyz), w = float(textureSize(zm, 0).x);\n"
	"  for (uint c = 0u; c < uint(S.info.x); ++c) {\n"
	"    if (S.cas[c].w == 0.0 || d > S.cas[c].x) continue;\n"
	"    float t = S.cas[c].y;\n"
	"    vec4 h = S.m[c] * vec4(X + n * (2.0 * t) + S.sdir.xyz * t, 1.0);\n"
	"    if (abs(h.x) > 0.99 || abs(h.y) > 0.99) continue;\n"
	"    ivec2 px = ivec2(clamp(vec2(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5) * w, 0.0, w - 1.0));\n"
	"    return h.z <= texelFetch(zm, ivec3(px, int(c)), 0).r ? 1.0 : 0.0;\n"
	"  }\n"
	"  return -1.0;\n"
	"}\n"
	"void main() {\n"
	"  uint idx = gl_GlobalInvocationID.x, u = idx / G.n.x, r = idx - u * G.n.x, l = u * G.n.y + G.n.z;\n"
	"  if (l >= uint(G.dims.w)) return;\n"
	"  vec3 o = vec3(gi_cell(l)) * G.org.w, d = gi_ray(r);\n"
	"  vec4 res = vec4(0.0, 0.0, 0.0, 1e4);\n"
	"  rayQueryEXT q;\n"
	"  rayQueryInitializeEXT(q, gas, gl_RayFlagsOpaqueEXT, 0xFFu, o, 0.0, d, G.tr.x);\n"
	"  while (rayQueryProceedEXT(q)) {}\n"
	"  if (rayQueryGetIntersectionTypeEXT(q, true) == gl_RayQueryCommittedIntersectionTriangleEXT) {\n"
	"    uvec2 at = attr[rayQueryGetIntersectionPrimitiveIndexEXT(q, true)];\n"
	"    vec4 alb = unpackUnorm4x8(at.x);\n"
	"    vec3 n = gi_unoct(unpackUnorm2x16(at.y) * 2.0 - 1.0);\n"
	"    float t = rayQueryGetIntersectionTEXT(q, true);\n"
	"    res = vec4(0.0, 0.0, 0.0, -t);\n"
	"    if (dot(n, d) > 0.0 && alb.a > 0.0) n = -n;\n" /* two-sided: lit from the side the ray came */
	"    if (dot(n, d) <= 0.0) {\n"
	"      vec3 X = o + d * t + n * 0.05;\n"
	"      vec3 E = G.amb.rgb * G.tr.w;\n"
	"      for (int k = 0; k < 2; ++k) {\n"
	"        vec4 L = k != 0 ? G.sun2_dir : G.sun_dir;\n"
	"        float nl = dot(n, L.xyz);\n"
	"        if (L.w <= 0.0 || nl <= 0.0) continue;\n"
	"        float v = G.org.y > 0.5 && dot(L.xyz, S.dir.xyz) > 0.98 ? gi_cascade(X, n) : -1.0;\n"
	"        if (v < 0.0) {\n"
	"          rayQueryEXT sq;\n"
	"          rayQueryInitializeEXT(sq, gas, gl_RayFlagsOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT, 0xFFu, X, 0.0, L.xyz, 2000.0);\n"
	"          while (rayQueryProceedEXT(sq)) {}\n"
	"          v = rayQueryGetIntersectionTypeEXT(sq, true) == gl_RayQueryCommittedIntersectionNoneEXT ? 1.0 : 0.0;\n"
	"        }\n"
	"        E += (k != 0 ? G.sun2_col.rgb : G.sun_col.rgb) * (nl * v);\n"
	"      }\n"
	"      for (uint i = 0u; i < G.n.w; ++i) {\n"
	"        GL lt = LT[i];\n"
	"        vec3 v = lt.pos.xyz - X;\n"
	"        float d2 = dot(v, v), r2 = lt.pos.w * lt.pos.w;\n"
	"        if (d2 >= r2) continue;\n"
	"        float dist = sqrt(d2), q2 = d2 / r2, win = sat(1.0 - q2 * q2);\n" /* the range's edge, smoothed */
	"        float a = win * win / max(lt.att.x + lt.att.y * dist + lt.att.z * d2, 1e-6);\n"
	"        E += lt.ambient.rgb * a + lt.diffuse.rgb * a * max(dot(n, v / max(dist, 1e-6)), 0.0);\n"
	"      }\n"
	"      if (G.tr.z > 0.0) E += gi_at(X, n).rgb * G.tr.z;\n" /* the bounces before */
	"      res = vec4(alb.rgb * E, t);\n"
	"    }\n"
	"  }\n"
	"  RB[idx] = res;\n"
	"}\n"
	"#else\n"
	/*
	 * GI_BLEND: a probe's map from its rays. The map is GI_TS texels a
	 * side, with a one-texel border round N inside. Thread tid is the
	 * texel, gid the update slot. The border is copied from the inside as
	 * the octahedron folds, so bilinear lookups wrap across its edges. With
	 * GI_DIS 1 it makes the distance map (mean and square, sharp weights),
	 * else the irradiance (cosine-weighted, plus the sky's share). The
	 * irradiance pass also marks the probe traced, and marks it inside
	 * something when a quarter of its rays hit backfaces.
	 */
	"layout(local_size_x = GI_TS, local_size_y = GI_TS) in;\n"
	"layout(std430, set = 0, binding = 5) readonly buffer RBB { vec4 RB[]; };\n"
	"layout(set = 0, binding = 15, rgba16f) uniform image2D m;\n"
	"shared vec4 tg[GI_TS * GI_TS];\n"
	"shared vec4 s_rb[64];\n"
	"shared vec3 s_rd[64];\n"
	"void main() {\n"
	"  const int N = GI_TS - 2;\n"
	"  uvec2 tid = gl_LocalInvocationID.xy;\n"
	"  uint u = gl_WorkGroupID.x, l = u * G.n.y + G.n.z;\n"
	"  if (l >= uint(G.dims.w)) return;\n" /* (the whole group) */
	"  uint li = tid.y * uint(GI_TS) + tid.x, nr = min(G.n.x, 64u);\n"
	"  for (uint r = li; r < nr; r += uint(GI_TS * GI_TS)) {\n"
	"    s_rb[r] = RB[u * G.n.x + r];\n"
	"    s_rd[r] = gi_ray(r);\n"
	"  }\n"
	"  barrier();\n"
	"  ivec3 s = ivec3(int(l) % G.dims.x, (int(l) / G.dims.x) % G.dims.y, int(l) / (G.dims.x * G.dims.y));\n"
	"  ivec2 org = ivec2(s.x + G.dims.x * s.y, s.z) * GI_TS;\n"
	"  bool fresh = (PS[l] & 1u) == 0u;\n"
	"  if (tid.x >= 1u && tid.y >= 1u && tid.x <= uint(N) && tid.y <= uint(N)) {\n"
	"    vec3 dir = gi_unoct(((vec2(tid) - 0.5) / float(N)) * 2.0 - 1.0);\n"
	"    vec4 sum = vec4(0.0);\n"
	"    float ws = 0.0;\n"
	"    for (uint r = 0u; r < nr; ++r) {\n"
	"      vec4 R = s_rb[r];\n"
	"#if GI_DIS\n"
	"      float c = max(dot(dir, s_rd[r]), 0.0);\n"
	"      float c2 = c * c, c4 = c2 * c2, c8 = c4 * c4, c16 = c8 * c8, c32 = c16 * c16;\n"
	"      float w = c32 * c16 * c2, dd = min(abs(R.w), G.tr.x);\n"
	"      sum += vec4(dd, dd * dd, 0.0, 0.0) * w;\n"
	"      ws += w;\n"
	"#else\n"
	"      if (R.w < 0.0) continue;\n" /* backfaces bring nothing */
	"      float c = max(dot(dir, s_rd[r]), 0.0);\n"
	"      sum += vec4(R.rgb, R.w >= 1e3 ? 1.0 : 0.0) * c;\n"
	"      ws += c;\n"
	"#endif\n"
	"    }\n"
	"    vec4 nv = ws > 1e-6 ? sum / ws : vec4(0.0);\n"
	"    vec4 old = imageLoad(m, org + ivec2(tid));\n"
	"    tg[li] = fresh ? nv : mix(nv, old, G.tr.y);\n"
	"  }\n"
	"  barrier();\n"
	"  uint x = tid.x, y = tid.y, e = uint(GI_TS - 1), sx = x, sy = y;\n"
	"  if ((x == 0u || x == e) && (y == 0u || y == e)) { sx = x == 0u ? uint(N) : 1u; sy = y == 0u ? uint(N) : 1u; }\n"
	"  else if (y == 0u || y == e) { sx = e - x; sy = y == 0u ? 1u : uint(N); }\n"
	"  else if (x == 0u || x == e) { sx = x == 0u ? 1u : uint(N); sy = e - y; }\n"
	"  imageStore(m, org + ivec2(tid), tg[sy * uint(GI_TS) + sx]);\n"
	"#if !GI_DIS\n"
	"  if (x == 0u && y == 0u) {\n"
	"    uint bf = 0u;\n"
	"    for (uint r = 0u; r < nr; ++r) bf += s_rb[r].w < 0.0 ? 1u : 0u;\n"
	"    PS[l] = 1u | (bf * 4u > nr ? 2u : 0u);\n"
	"  }\n"
	"#endif\n"
	"}\n"
	"#endif\n"
	"#endif\n";

/* The kernels' bindings (GI_KERNELS_GLSL), pushed */
enum {
	GB_GU = 0,
	GB_PS = 1,
	GB_PC = 2,
	GB_ATTR = 3,
	GB_LT = 4,
	GB_RB = 5,
	GB_AS = 6,
	GB_SH = 7,
	GB_IR = 8,
	GB_DS = 9,
	GB_VB = 10,
	GB_TX = 11,
	GB_POS = 12,
	GB_FI = 13,
	GB_ZM = 14,
	GB_IMG = 15,
	GB_COUNT = 16,
};

static VkPipeline gi_kernel(const char *defines)
{
	VkPipeline p = compute_pipeline(defines, GI_KERNELS_GLSL, g_gi.layout);
	if (!p)
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: its kernel (%s) failed\n",
			defines);
	return p;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from,
			  VkImageLayout to, VkPipelineStageFlags src_stage,
			  VkAccessFlags src, VkPipelineStageFlags dst_stage,
			  VkAccessFlags dst);

/*
 * An atlas, or the stand-in for the shadows' zone layer (array 1): RGBA16F,
 * sampled and stored, zeroed
 */
static GfxTex *gi_image(uint32_t w, uint32_t h, int array)
{
	return tex_make(GFX_TEX_2D, F_A8R8G8B8, w, h, 1, GFX_USE_SAMPLE,
			VK_FORMAT_R16G16B16A16_SFLOAT, 1, array ? 1 : 0,
			VK_IMAGE_USAGE_STORAGE_BIT);
}

static int gi_init(void)
{
	if (g_gi.tried)
		return g_gi.ok;
	g_gi.tried = 1;
	if (!g_has_rt || !rt_init()) {
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: this GPU has no ray queries\n");
		return 0;
	}
	static const VkDescriptorType types[GB_COUNT] = {
		VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
		VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
		VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
		VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
	};
	VkDescriptorSetLayoutBinding b[GB_COUNT];
	for (uint32_t i = 0; i < GB_COUNT; ++i)
		b[i] = (VkDescriptorSetLayoutBinding){
			i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL
		};
	push_layout(b, GB_COUNT, NULL, &g_gi.dsl, &g_gi.layout);
	if (!g_gi.layout)
		return 0;
	VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	si.addressModeU = si.addressModeV = si.addressModeW =
		VK_SAMPLER_ADDRESS_MODE_REPEAT;
	si.maxLod = VK_LOD_CLAMP_NONE;
	VK_CHECK(vkCreateSampler(g_dev, &si, NULL, &g_gi.rep));
	g_gi.flatten = gi_kernel("#define GI_FLATTEN\n");
	g_gi.scroll = gi_kernel("#define GI_SCROLL\n");
	g_gi.trace = gi_kernel("#define GI_TRACE\n");
	g_gi.bdis = gi_kernel(
		"#define GI_BLEND\n#define GI_DIS 1\n#define GI_TS 16\n");
	g_gi.birr = gi_kernel(
		"#define GI_BLEND\n#define GI_DIS 0\n#define GI_TS 8\n");
	g_gi.nozm = gi_image(1, 1, 1);
	VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
	qi.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
	qi.queryCount = 1;
	VK_CHECK(vkCreateQueryPool(g_dev, &qi, NULL, &g_gi.csize));
	g_gi.ok = g_gi.flatten && g_gi.scroll && g_gi.trace && g_gi.bdis &&
		  g_gi.birr && g_gi.rep && g_gi.nozm;
	if (!g_gi.ok)
		atomic_fetch_add(&g_failures, 1);
	return g_gi.ok;
}

static void gi_push(VkCommandBuffer cb, const VkWriteDescriptorSet *w,
		    uint32_t n)
{
	p_push(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gi.layout, 0, n, w);
}

/* One instance of blas into d: unmoved, both faces */
static void tlas_instance(VkAccelerationStructureInstanceKHR *d,
			  VkAccelerationStructureKHR blas, uint32_t custom,
			  uint32_t mask)
{
	memset(d, 0, sizeof *d);
	d->transform.matrix[0][0] = d->transform.matrix[1][1] =
		d->transform.matrix[2][2] = 1.0f;
	d->instanceCustomIndex = custom, d->mask = mask;
	d->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
	VkAccelerationStructureDeviceAddressInfoKHR ai = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
	};
	ai.accelerationStructure = blas;
	d->accelerationStructureReference =
		vkGetAccelerationStructureDeviceAddressKHR(g_dev, &ai);
}

/*
 * A top-level structure's build over the instances at addr: its geometry (tg)
 * and what tl builds of it (for fast tracing)
 */
static void tlas_info(VkAccelerationStructureGeometryKHR *tg,
		      VkAccelerationStructureBuildGeometryInfoKHR *tl,
		      VkDeviceAddress addr)
{
	*tg = (VkAccelerationStructureGeometryKHR){
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
	};
	tg->geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
	tg->geometry.instances.sType =
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
	tg->geometry.instances.data.deviceAddress = addr;
	*tl = (VkAccelerationStructureBuildGeometryInfoKHR){
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
	};
	tl->type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
	tl->flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
	tl->mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	tl->geometryCount = 1, tl->pGeometries = tg;
}

/* Lets go of the zone's structure once the GPU is past it. */
static void gi_drop(void)
{
	if (g_gi.blas)
		trash(3, (uint64_t)(uintptr_t)g_gi.blas, VK_NULL_HANDLE),
			g_gi.blas = VK_NULL_HANDLE;
	if (g_gi.tlas)
		trash(3, (uint64_t)(uintptr_t)g_gi.tlas, VK_NULL_HANDLE),
			g_gi.tlas = VK_NULL_HANDLE;
	rt_free(&g_gi.blas_buf), rt_free(&g_gi.tlas_buf), rt_free(&g_gi.attr),
		rt_free(&g_gi.inst);
	g_gi.ntri = 0;
}

void gfx_gi_zone(const GfxGiZone *z)
{
	if (!g_dev)
		return;
	gi_drop();
	g_gi.updated = 0;
	g_gi.clear = 1; /* every probe afresh */
	g_gi.scrolled = 0;
	if (!z || !z->nitem || !gi_init())
		return;
	uint64_t t0 = gfx_now_ns();
	uint32_t ntri = 0;
	for (uint32_t i = 0; i < z->nitem; ++i)
		if (z->item[i].vb && z->item[i].inst < z->nworld)
			ntri += z->item[i].count;
	if (!ntri)
		return;
	const VkBufferUsageFlags SB = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	RtBuf pos, scratch;
	memset(&pos, 0, sizeof pos), memset(&scratch, 0, sizeof scratch);
	if (rt_buffer_ex(
		    &pos, (VkDeviceSize)ntri * 36,
		    SB | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
		    0, 1) < 0 ||
	    rt_buffer_ex(&g_gi.attr, (VkDeviceSize)ntri * 8, SB, 0, 1) < 0) {
		rt_free(&pos), gi_drop();
		return;
	}
	flush_pass();
	gpu_sync();
	VkCommandBuffer cb = g_cb;
	/* The triangles, one item at a time */
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g_gi.flatten);
	VkDescriptorBufferInfo pbi = { pos.b, 0, VK_WHOLE_SIZE },
			       abi = { g_gi.attr.b, 0, VK_WHOLE_SIZE };
	struct {
		float world[16], inv[16];
		uint32_t first, count, prim, tri, flags, level, pad[2];
	} fi;
	uint32_t at = 0;
	for (uint32_t i = 0; i < z->nitem; ++i) {
		const GfxWorldItem *it = &z->item[i];
		if (!it->vb || it->inst >= z->nworld)
			continue;
		memcpy(fi.world, z->world + 16 * (size_t)it->inst, 64);
		memcpy(fi.inv, z->world_inv + 16 * (size_t)it->inst, 64);
		fi.first = it->first, fi.count = it->count, fi.prim = it->prim,
		fi.tri = at;
		fi.flags = (it->flags & GFX_WORLD_TWOSIDED) ? 2u : 0u,
		fi.level = 0, fi.pad[0] = fi.pad[1] = 0;
		GfxTex *t = it->tex && it->tex->view &&
					    it->tex->type == GFX_TEX_2D ?
				    it->tex :
				    NULL;
		if (t) {
			fi.flags |= 1u;
			/*
			 * A level about 8 texels across, when the whole chain
			 * is there
			 */
			uint32_t lv = 0, w = t->w < t->h ? t->w : t->h;
			while (w > 8 && lv + 1 < t->levels)
				w >>= 1, ++lv;
			fi.level =
				t->levels > 1 && t->levels < 32 &&
						t->filled ==
							(1u << t->levels) - 1 ?
					lv :
					0;
			t->used = g_serial, t->rec = g_cb_index;
		}
		VkDescriptorBufferInfo fbi = ring_put(&fi, sizeof fi),
				       vbi = { it->vb->b, 0, VK_WHOLE_SIZE };
		VkDescriptorImageInfo ti = {
			g_gi.rep, t ? t->view : g_dummy2d->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkWriteDescriptorSet w[5];
		desc_write(&w[0], GB_VB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &vbi, NULL);
		desc_write(&w[1], GB_TX,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &ti);
		desc_write(&w[2], GB_POS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &pbi, NULL);
		desc_write(&w[3], GB_ATTR, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &abi, NULL);
		desc_write(&w[4], GB_FI, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &fbi, NULL);
		gi_push(cb, w, 5);
		vkCmdDispatch(cb, (it->count + 63) / 64, 1, 1);
		it->vb->used = g_serial;
		at += it->count;
	}
	mem_barrier2(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR |
			     VK_ACCESS_2_SHADER_READ_BIT);
	VkAccelerationStructureGeometryKHR g = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
	};
	g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
	g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
	VkAccelerationStructureGeometryTrianglesDataKHR *td =
		&g.geometry.triangles;
	td->sType =
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
	td->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
	td->vertexData.deviceAddress = pos.addr;
	td->vertexStride = 12;
	td->maxVertex = 3 * ntri - 1;
	td->indexType = VK_INDEX_TYPE_NONE_KHR;
	VkAccelerationStructureBuildGeometryInfoKHR bl = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
	};
	bl.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
	bl.flags =
		VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
		(g_gi.csize ?
			 VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR :
			 0);
	bl.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
	bl.geometryCount = 1, bl.pGeometries = &g;
	VkAccelerationStructureBuildSizesInfoKHR sz = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
	};
	vkGetAccelerationStructureBuildSizesKHR(
		g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bl,
		&ntri, &sz);
	VkDeviceSize al = g_ray.scratch_align;
	if (!rt_structure_ex(
		    &g_gi.blas, &g_gi.blas_buf, sz.accelerationStructureSize,
		    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, 1) ||
	    rt_buffer_ex(&scratch, sz.buildScratchSize + al, SB, 0, 1) < 0) {
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: no room for the zone's structure (%u triangles)\n",
			ntri);
		rt_free(&pos), rt_free(&scratch), gi_drop();
		return;
	}
	bl.dstAccelerationStructure = g_gi.blas;
	bl.scratchData.deviceAddress = (scratch.addr + al - 1) / al * al;
	{
		VkAccelerationStructureBuildRangeInfoKHR br = { ntri, 0, 0, 0 };
		const VkAccelerationStructureBuildRangeInfoKHR *brp = &br;

		vkCmdBuildAccelerationStructuresKHR(cb, 1, &bl, &brp);
	}
	mem_barrier2(cb,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
	if (g_gi.csize) {
		vkCmdResetQueryPool(cb, g_gi.csize, 0, 1);
		vkCmdWriteAccelerationStructuresPropertiesKHR(
			cb, 1, &g_gi.blas,
			VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
			g_gi.csize, 0);
	}
	uint64_t t1 = gfx_now_ns();
	/*
	 * Once a zone, while it loads. The corners and scratch are freed after,
	 * and the compacted size is read.
	 */
	submit(1);
	uint64_t t2 = gfx_now_ns();
	rt_free(&pos), rt_free(&scratch);
	VkDeviceSize full = g_gi.blas_buf.size, csize = 0;
	if (g_gi.csize)
		vkGetQueryPoolResults(g_dev, g_gi.csize, 0, 1, sizeof csize,
				      &csize, sizeof csize,
				      VK_QUERY_RESULT_64_BIT |
					      VK_QUERY_RESULT_WAIT_BIT);
	cb = cmd();
	gpu_sync();
	if (csize && csize < full) {
		VkAccelerationStructureKHR small = VK_NULL_HANDLE;
		RtBuf sbuf;
		memset(&sbuf, 0, sizeof sbuf);
		if (rt_structure_ex(
			    &small, &sbuf, csize,
			    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
			    1)) {
			VkCopyAccelerationStructureInfoKHR ci = {
				AS_COPY_STYPE
			};

			ci.src = g_gi.blas;
			ci.dst = small;
			ci.mode =
				VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
			vkCmdCopyAccelerationStructureKHR(cb, &ci);
			mem_barrier2(cb, AS_COPY_ST, AS_WR_AC, AS_BUILD_ST,
				     AS_RD_AC);
			trash(3, (uint64_t)(uintptr_t)g_gi.blas,
			      VK_NULL_HANDLE);
			rt_free(&g_gi.blas_buf);
			g_gi.blas = small;
			g_gi.blas_buf = sbuf;
		} else
			rt_free(&sbuf);
	}
	if (rt_buffer_ex(
		    &g_gi.inst, sizeof(VkAccelerationStructureInstanceKHR),
		    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
		    1, 1) < 0) {
		gi_drop();
		return;
	}
	tlas_instance((VkAccelerationStructureInstanceKHR *)g_gi.inst.p,
		      g_gi.blas, 0, 0xFF);
	VkAccelerationStructureGeometryKHR tg;
	VkAccelerationStructureBuildGeometryInfoKHR tl;
	tlas_info(&tg, &tl, g_gi.inst.addr);
	uint32_t one = 1;
	VkAccelerationStructureBuildSizesInfoKHR tsz = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
	};
	vkGetAccelerationStructureBuildSizesKHR(
		g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tl,
		&one, &tsz);
	if (!rt_structure_ex(&g_gi.tlas, &g_gi.tlas_buf,
			     tsz.accelerationStructureSize,
			     VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, 1) ||
	    rt_buffer_ex(&scratch, tsz.buildScratchSize + al, SB, 0, 1) < 0) {
		rt_free(&scratch), gi_drop();
		return;
	}
	tl.dstAccelerationStructure = g_gi.tlas;
	tl.scratchData.deviceAddress = (scratch.addr + al - 1) / al * al;
	{
		VkAccelerationStructureBuildRangeInfoKHR tr = { 1, 0, 0, 0 };
		const VkAccelerationStructureBuildRangeInfoKHR *trp = &tr;

		vkCmdBuildAccelerationStructuresKHR(cb, 1, &tl, &trp);
	}
	mem_barrier2(cb,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
		     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
			     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
	rt_free(&scratch); /* (let go once the GPU is past this frame) */
	g_gi.ntri = ntri;
	fprintf(stderr,
		"[recomp] gfx: scene bounce light: the zone's structure: %u items, %u triangles, %.1f MB (%.1f MB before "
		"compaction) + %.1f MB the triangles' colours and normals, %.1f ms recorded, %.1f ms to the build's end (with the "
		"frame's work before it), %.1f ms in all\n",
		z->nitem, ntri, (double)g_gi.blas_buf.size / 1048576.0,
		(double)full / 1048576.0, (double)ntri * 8.0 / 1048576.0,
		(double)(t1 - t0) / 1e6, (double)(t2 - t0) / 1e6,
		(double)(gfx_now_ns() - t0) / 1e6);
}

/*
 * The grid at each quality (1 low, 2 high): cells each way, world units between
 * them, rays per probe, 1 in how many traced a frame, hysteresis
 */
typedef struct GiPreset {
	int32_t d[3];
	float sp;
	uint32_t rays, stride;
	float hyst;
} GiPreset;
static const GiPreset GI_PRESETS[2] = { { { 24, 8, 24 }, 4.0f, 32, 16, 0.85f },
					{ { 32, 12, 32 }, 3.0f, 64, 12, 0.9f } };

static void gi_probes_free(void)
{
	gfx_tex_destroy(g_gi.irr), gfx_tex_destroy(g_gi.dis);
	g_gi.irr = g_gi.dis = NULL;
	rt_free(&g_gi.ps), rt_free(&g_gi.pc), rt_free(&g_gi.rb);
}

static int gi_probes_make(uint32_t q);

/*
 * Makes the probes at quality q, or the next lower one that works. High's
 * distance atlas is 6144 across, past some GPUs' limit. A quality that failed
 * is not tried again. Returns g_gi.quality.
 */
static int gi_probes(uint32_t q)
{
	for (; q >= 1; --q) {
		if (g_gi.irr && g_gi.quality == q)
			return 1;
		int over = q >= 2 &&
			   (uint32_t)(GI_PRESETS[1].d[0] * GI_PRESETS[1].d[1]) *
					   (GI_DIS + 2) >
				   g_props.limits.maxImageDimension2D;
		if (!over && !(g_gi.failed & (1u << q)) && gi_probes_make(q))
			return 1;
	}
	return 0;
}

/*
 * Makes the probes at quality q in place of the old ones. 0 if they could not
 * be made (remembered in g_gi.failed).
 */
static int gi_probes_make(uint32_t q)
{
	gi_probes_free();
	const int32_t *d = GI_PRESETS[q >= 2].d;
	uint32_t rays = GI_PRESETS[q >= 2].rays,
		 stride = GI_PRESETS[q >= 2].stride;
	float sp = GI_PRESETS[q >= 2].sp;
	uint32_t np = (uint32_t)(d[0] * d[1] * d[2]),
		 slots = (np + stride - 1) / stride;
	g_gi.irr = gi_image((uint32_t)(d[0] * d[1]) * (GI_IRR + 2),
			    (uint32_t)d[2] * (GI_IRR + 2), 0);
	g_gi.dis = gi_image((uint32_t)(d[0] * d[1]) * (GI_DIS + 2),
			    (uint32_t)d[2] * (GI_DIS + 2), 0);
	const VkBufferUsageFlags SB = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
				      VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	if (!g_gi.irr || !g_gi.dis || rt_buffer(&g_gi.ps, np * 4, SB, 0) < 0 ||
	    rt_buffer(&g_gi.pc, np * 16, SB, 0) < 0 ||
	    rt_buffer(&g_gi.rb, (VkDeviceSize)slots * rays * 16, SB, 0) < 0) {
		gi_probes_free();
		g_gi.failed |= 1u << q;
		fprintf(stderr,
			"[recomp] gfx: scene bounce light: its probes at quality %u could not be made\n",
			q);
		return 0;
	}
	g_gi.quality = q, g_gi.updated = 0, g_gi.phase = 0, g_gi.clear = 1,
	g_gi.scrolled = 0;
	fprintf(stderr,
		"[recomp] gfx: scene bounce light: %dx%dx%d probes %.1f apart, %u rays, 1 in %u a frame, %.1f MB\n",
		d[0], d[1], d[2], (double)sp, rays, stride,
		(double)((d[0] * d[1] * (GI_IRR + 2)) * (d[2] * (GI_IRR + 2)) *
				 8 +
			 (d[0] * d[1] * (GI_DIS + 2)) * (d[2] * (GI_DIS + 2)) *
				 8 +
			 np * 20 + slots * rays * 16) /
			1048576.0);
	return 1;
}

static uint32_t gi_rand(void)
{
	g_gi.seed = g_gi.seed * 1664525u + 1013904223u;
	return g_gi.seed;
}

/* A random rotation (from a random unit quaternion) into m, as columns */
static void gi_rotation(float *m)
{
	float r[3];
	for (int i = 0; i < 3; ++i)
		r[i] = (float)(gi_rand() >> 8) / 16777216.0f;
	float a = sqrtf(1.0f - r[0]), b = sqrtf(r[0]), t1 = 6.2831853f * r[1],
	      t2 = 6.2831853f * r[2];
	float x = a * sinf(t1), y = a * cosf(t1), z = b * sinf(t2),
	      w = b * cosf(t2);
	float R[9] = { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w),
		       2 * (x * z + y * w),	2 * (x * y + z * w),
		       1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
		       2 * (x * z - y * w),	2 * (y * z + x * w),
		       1 - 2 * (x * x + y * y) };
	memset(m, 0, 64);
	for (int c = 0; c < 3; ++c)
		for (int rr = 0; rr < 3; ++rr)
			m[c * 4 + rr] = R[rr * 3 + c];
	m[15] = 1.0f;
}

void gfx_gi_frame(const GfxGiFrame *f)
{
	g_gi.on = 0;
	if (!g_dev || !f || f->strength <= 0.0f || !g_gi.tlas || !gi_init())
		return;
	uint32_t q = f->quality >= 2 ? 2 : 1;
	g_gi.u.org[0] = f->quality >= 3 ? 1.0f : 0.0f;
	if (!gi_probes(q))
		return;
	GiU *u = &g_gi.u;
	const GiPreset *gp =
		&GI_PRESETS[g_gi.quality >= 2]; /* (what gi_probes made) */
	const int32_t *d = gp->d;
	float sp = gp->sp, hyst = gp->hyst;
	uint32_t rays = gp->rays, stride = gp->stride;
	u->org[3] = sp;
	for (int a = 0; a < 3; ++a)
		u->dims[a] = d[a],
		u->base[a] = (int32_t)floorf(f->cam[a] / sp + 0.5f) - d[a] / 2;
	u->base[3] = 1, u->dims[3] = d[0] * d[1] * d[2];
	u->k[0] = f->strength, u->k[1] = f->sky, u->k[2] = f->debug,
	u->k[3] = 0.25f * sp;
	u->inv[0] = 1.0f / (float)(d[0] * d[1] * (GI_IRR + 2)),
	u->inv[1] = 1.0f / (float)(d[2] * (GI_IRR + 2));
	u->inv[2] = 1.0f / (float)(d[0] * d[1] * (GI_DIS + 2)),
	u->inv[3] = 1.0f / (float)(d[2] * (GI_DIS + 2));
	if (g_gi.updated !=
	    g_serial) /* the probes traced once a frame, at its first batch */
	{
		u->tr[0] = 16.0f * sp, u->tr[1] = hyst, u->tr[2] = f->bounce,
		u->tr[3] = f->ambient_bounce;
		/*
		 * The sun's visibility at a hit: from the shadows' zone layer
		 * if present (one read), else a ray
		 */
		int zl = g_shd.on && g_shd.zmap;
		u->org[1] = zl ? 1.0f : 0.0f;
		uint32_t nl = f->nlight < 64 ? f->nlight : 64;
		u->n[0] = rays, u->n[1] = stride, u->n[2] = g_gi.phase,
		u->n[3] = nl;
		memcpy(u->sun_dir, f->sun_dir, 16),
			memcpy(u->sun_col, f->sun_col, 16);
		memcpy(u->sun2_dir, f->sun2_dir, 16),
			memcpy(u->sun2_col, f->sun2_col, 16),
			memcpy(u->amb, f->ambient, 16);
		gi_rotation(u->rot);
		g_gi.phase = (g_gi.phase + 1) % stride;
		g_gi.updated = g_serial;
		static uint32_t told;
		if (++told % 2000 == 1)
			fprintf(stderr,
				"[recomp] gfx: scene bounce light: grid at (%d, %d, %d), %u lamps, sun %.2f %.2f %.2f, second %.2f %.2f %.2f, "
				"ambient %.2f %.2f %.2f, zone layer %s\n",
				u->base[0], u->base[1], u->base[2], nl,
				u->sun_col[0] * u->sun_dir[3],
				u->sun_col[1] * u->sun_dir[3],
				u->sun_col[2] * u->sun_dir[3],
				u->sun2_col[0] * u->sun2_dir[3],
				u->sun2_col[1] * u->sun2_dir[3],
				u->sun2_col[2] * u->sun2_dir[3], u->amb[0],
				u->amb[1], u->amb[2],
				zl ? "read" : "not there");
		uint32_t np = (uint32_t)u->dims[3],
			 slots = (np + stride - 1) / stride;
		VkBuffer buf;
		VkDeviceSize off;
		GfxWorldLight none;
		memset(&none, 0, sizeof none);
		size_t lsz = (nl ? nl : 1) * sizeof(GfxWorldLight);
		VkDescriptorBufferInfo lbi =
			ring_put(nl ? f->light : &none, lsz);
		VkDescriptorBufferInfo ubi = ring_put(u, sizeof *u);
		VkDescriptorBufferInfo sbi;
		if (!shadow_uniforms(&sbi)) {
			memset(ring(sizeof g_shd.u, RING_ALIGN, &buf, &off), 0,
			       sizeof g_shd.u);
			sbi = (VkDescriptorBufferInfo){ buf, off,
							sizeof g_shd.u };
		}
		flush_pass();
		gpu_sync();
		VkCommandBuffer cb = g_cb;
		int need_scroll =
			g_gi.clear || !g_gi.scrolled ||
			memcmp(g_gi.last_base, u->base, sizeof(g_gi.last_base));

		if (g_gi.clear) {
			vkCmdFillBuffer(cb, g_gi.ps.b, 0, VK_WHOLE_SIZE, 0);
			vkCmdFillBuffer(cb, g_gi.pc.b, 0, VK_WHOLE_SIZE, 0);
			mem_barrier2(
				cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
				VK_ACCESS_2_TRANSFER_WRITE_BIT,
				VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
				VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
					VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
			g_gi.clear = 0;
		}
		GfxTex *zm = zl ? g_shd.zmap : g_gi.nozm;

		tex_transition(cb, g_gi.irr,
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		tex_transition(cb, g_gi.dis,
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		tex_transition(cb, zm, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		int ts = ts_begin(cb, GFX_PASS_GI);
		VkDescriptorBufferInfo psbi = { g_gi.ps.b, 0, VK_WHOLE_SIZE },
				       pcbi = { g_gi.pc.b, 0, VK_WHOLE_SIZE };
		VkDescriptorBufferInfo abi = { g_gi.attr.b, 0, VK_WHOLE_SIZE },
				       rbi = { g_gi.rb.b, 0, VK_WHOLE_SIZE };
		VkDescriptorImageInfo iri = {
			g_lin_samp, g_gi.irr->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkDescriptorImageInfo dsi = {
			g_lin_samp, g_gi.dis->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkDescriptorImageInfo zmi = {
			g_near_samp, zm->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkWriteDescriptorSetAccelerationStructureKHR wa;
		VkWriteDescriptorSet w[GB_COUNT];
		/* The cells new to the grid, skipped while the origin holds */
		desc_write(&w[0], GB_GU, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &ubi, NULL);
		desc_write(&w[1], GB_PS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &psbi, NULL);
		if (need_scroll) {
			VkPipelineStageFlags2 cs =
				VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			VkAccessFlags2 rw =
				VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
				VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;

			desc_write(&w[2], GB_PC,
				   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &pcbi,
				   NULL);
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
					  g_gi.scroll);
			gi_push(cb, w, 3);
			vkCmdDispatch(cb, (np + 63) / 64, 1, 1);
			mem_barrier2(cb, cs,
				     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, cs,
				     rw);
			memcpy(g_gi.last_base, u->base, sizeof(g_gi.last_base));
			g_gi.scrolled = 1;
		}
		/* The rays */
		desc_write(&w[2], GB_ATTR, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &abi, NULL);
		desc_write(&w[3], GB_LT, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &lbi, NULL);
		desc_write(&w[4], GB_RB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &rbi, NULL);
		as_write(&w[5], GB_AS, &wa, &g_gi.tlas);
		desc_write(&w[6], GB_SH, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &sbi, NULL);
		desc_write(&w[7], GB_IR,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &iri);
		desc_write(&w[8], GB_DS,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &dsi);
		desc_write(&w[9], GB_ZM,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &zmi);
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
				  g_gi.trace);
		gi_push(cb, w, 10);
		vkCmdDispatch(cb, (slots * rays + 63) / 64, 1, 1);
		{
			VkPipelineStageFlags2 cs =
				VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			VkAccessFlags2 rw =
				VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
				VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			VkMemoryBarrier2 mb = {
				VK_STRUCTURE_TYPE_MEMORY_BARRIER_2
			};
			VkImageMemoryBarrier2 ib[2] = {
				{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 },
				{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 },
			};
			GfxTex *imgs[2] = { g_gi.dis, g_gi.irr };
			VkDependencyInfo di = {
				VK_STRUCTURE_TYPE_DEPENDENCY_INFO
			};

			VkPipelineStageFlags2 top =
				VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;

			mb.srcStageMask = cs;
			mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			mb.dstStageMask = cs;
			mb.dstAccessMask = rw;
			for (int k = 0; k < 2; ++k) {
				GfxTex *t = imgs[k];

				ib[k].srcStageMask =
					t->last_stage ? t->last_stage : top;
				ib[k].srcAccessMask =
					(t->last_access & WRITE_ACCESS_BITS) ?
						t->last_access :
						0;
				ib[k].dstStageMask = cs;
				ib[k].dstAccessMask = rw;
				ib[k].oldLayout = t->layout;
				ib[k].newLayout = VK_IMAGE_LAYOUT_GENERAL;
				ib[k].srcQueueFamilyIndex =
					VK_QUEUE_FAMILY_IGNORED;
				ib[k].dstQueueFamilyIndex =
					VK_QUEUE_FAMILY_IGNORED;
				ib[k].image = t->img;
				ib[k].subresourceRange =
					(VkImageSubresourceRange){ t->aspect, 0,
								   t->mips, 0,
								   layers(t) };
				t->layout = VK_IMAGE_LAYOUT_GENERAL;
				t->last_stage = cs;
				t->last_access = rw;
			}
			di.memoryBarrierCount = 1;
			di.pMemoryBarriers = &mb;
			di.imageMemoryBarrierCount = 2;
			di.pImageMemoryBarriers = ib;
			vkCmdPipelineBarrier2(cb, &di);
		}
		/*
		 * The maps, distances first, because the irradiance pass marks
		 * the probes traced
		 */
		VkDescriptorImageInfo mi[2] = {
			{ VK_NULL_HANDLE, g_gi.dis->view,
			  VK_IMAGE_LAYOUT_GENERAL },
			{ VK_NULL_HANDLE, g_gi.irr->view,
			  VK_IMAGE_LAYOUT_GENERAL }
		};
		VkPipeline bp[2] = { g_gi.bdis, g_gi.birr };
		desc_write(&w[2], GB_RB, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &rbi, NULL);
		for (int k = 0; k < 2; ++k) {
			desc_write(&w[3], GB_IMG,
				   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, NULL,
				   &mi[k]);
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
					  bp[k]);
			gi_push(cb, w, 4);
			vkCmdDispatch(cb, slots, 1, 1);
			if (k == 0)
				/* Execution barrier: birr writes PS after. */
				mem_barrier2(
					cb,
					VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
					0,
					VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
					0);
		}
		{
			VkPipelineStageFlags2 cs =
				VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
			VkPipelineStageFlags2 dst_st =
				VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
				VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | cs;
			VkMemoryBarrier2 mb = {
				VK_STRUCTURE_TYPE_MEMORY_BARRIER_2
			};
			VkImageMemoryBarrier2 ib[2] = {
				{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 },
				{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 },
			};
			GfxTex *imgs[2] = { g_gi.dis, g_gi.irr };
			VkDependencyInfo di = {
				VK_STRUCTURE_TYPE_DEPENDENCY_INFO
			};

			VkImageLayout ro =
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

			mb.srcStageMask = cs;
			mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
			mb.dstStageMask = dst_st;
			mb.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
			for (int k = 0; k < 2; ++k) {
				GfxTex *t = imgs[k];

				ib[k].srcStageMask = cs;
				ib[k].srcAccessMask =
					VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
				ib[k].dstStageMask = dst_st;
				ib[k].dstAccessMask =
					VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
				ib[k].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
				ib[k].newLayout = ro;
				ib[k].srcQueueFamilyIndex =
					VK_QUEUE_FAMILY_IGNORED;
				ib[k].dstQueueFamilyIndex =
					VK_QUEUE_FAMILY_IGNORED;
				ib[k].image = t->img;
				ib[k].subresourceRange =
					(VkImageSubresourceRange){ t->aspect, 0,
								   t->mips, 0,
								   layers(t) };
				t->layout = ro;
				t->last_stage = dst_st;
				t->last_access =
					VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
			}
			di.memoryBarrierCount = 1;
			di.pMemoryBarriers = &mb;
			di.imageMemoryBarrierCount = 2;
			di.pImageMemoryBarriers = ib;
			vkCmdPipelineBarrier2(cb, &di);
		}
		ts_end(cb, ts);
		g_gi.irr->used = g_gi.dis->used = zm->used = g_serial;
		g_gi.irr->rec = g_gi.dis->rec = zm->rec = g_cb_index;
	}
	g_gi.on = 1;
}

/*
 * One caster to capture: what it draws, and the matrix from clip space to this
 * frame's view space
 */
typedef struct RtItem {
	const Caster *c;
	float m[16];
	uint32_t tris;
	uint8_t alpha; /* traced through its alpha test (rt_alpha) */
} RtItem;

/*
 * Traced through its alpha test: the zone's and its placed objects' (leaves,
 * grass), whose vertex function gives texture coordinates and whose first
 * stage's texture is present (gfx_d3d12.c rt_alpha)
 */
static int rt_alpha(const Caster *c)
{
	return (c->fixed || c->keep) && alpha_tested(&c->lib.fs) &&
	       c->lib.vs.ntex >= 1 && c->tex[0] && c->up &&
	       c->lib.fs.st[0].tex == 1 && !c->lib.fs.st[0].projected;
}

static uint32_t rt_tris(const Caster *c)
{
	if (c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
		return c->n / 3;
	if (c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
		return c->n >= 3 ? c->n - 2 : 0;
	return 0;
}

static VkPipeline rt_pipeline(const Caster *c, int alpha)
{
	PipeKey pk;
	memset(&pk, 0, sizeof pk);
	pk.lib = c->lib;
	GfxVsKey *vk = &pk.lib.vs;
	vk->shadow = 2, vk->pixel = 0, vk->water = 0;
	/*
	 * Position alone, plus an alpha test's texture coordinates and diffuse
	 * alpha (gfx_metal.m rt_pipeline)
	 */
	vk->normalize = vk->localviewer = vk->specular = 0;
	vk->nlights = 0, memset(vk->light_type, 0, sizeof vk->light_type);
	vk->fog_vertex = vk->range_fog = 0, vk->flat = 0;
	if (!alpha) {
		vk->lighting = 0, vk->src_diffuse = vk->src_specular =
					  vk->src_ambient = vk->src_emissive =
						  0;
		vk->ntex = 0, memset(vk->tci, 0, sizeof vk->tci),
		memset(vk->ttf, 0, sizeof vk->ttf);
	}
	memset(&pk.lib.fs, 0, sizeof pk.lib.fs);
	pk.color = VK_FORMAT_UNDEFINED, pk.depth = VK_FORMAT_UNDEFINED,
	pk.topo = 0; /* (points: one a corner) */
	return pipeline_for(&pk, c->vs, c->ps);
}

/*
 * Builds the world for this frame's rays. invP is the projection's inverse,
 * view the camera, cam its position. Returns 1 if made.
 */
static int rt_capture(const float *invP, const float *view, const float *cam)
{
	static RtItem *items;
	static uint32_t cap;
	uint32_t n = 0, total = g_ncasters + g_ncache;
	if (!rt_init() || !total)
		return 0;
	if (cap < total)
		cap = total + total / 2,
		items = (RtItem *)realloc(items, cap * sizeof *items);
	uint64_t verts = 0;
	uint32_t ntex = 0;
	for (uint32_t i = 0; i < total; ++i) {
		RtItem *it = &items[n];
		if (i < g_ncasters) {
			it->c = &g_casters[i];
			memcpy(it->m, invP, 64);
		} else {
			Cached *ce = &g_cache[i - g_ncasters];
			if (ce->dead || cached_expired(ce) || !ce->c.n ||
			    !ce->c.ub || ce->seen == g_serial)
				continue;
			if (ce->c.has_pos) {
				float dx = ce->pos[0] - cam[0],
				      dy = ce->pos[1] - cam[1],
				      dz = ce->pos[2] - cam[2];
				if (dx * dx + dy * dy + dz * dz >
				    RT_REACH * RT_REACH)
					continue;
			}
			it->c = &ce->c;
			gfx_mat_mul(it->m, ce->clip_world, view);
		}
		if (!it->c->n || !(it->tris = rt_tris(it->c)))
			continue;
		it->alpha = (uint8_t)(rt_alpha(it->c) && ntex < RT_TEXS);
		ntex += it->alpha;
		if (!rt_pipeline(it->c, it->alpha)) {
			g_ray.st_skipped++;
			continue;
		}
		verts += (uint64_t)it->tris * 3;
		n++;
	}
	if (!n || verts > (1u << 26))
		return 0;
	/* Solid first, then alpha-tested: the two structures */
	{
		static RtItem *tmp;
		static uint32_t tcap;
		if (tcap < n)
			tcap = cap,
			tmp = (RtItem *)realloc(tmp, tcap * sizeof *tmp);
		uint32_t k = 0;
		for (int pass = 0; pass < 2; ++pass)
			for (uint32_t i = 0; i < n; ++i)
				if (items[i].alpha == pass)
					tmp[k++] = items[i];
		memcpy(items, tmp, n * sizeof *items);
	}
	const VkBufferUsageFlags SB = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	if (rt_buffer(
		    &g_ray.tri, verts * 32,
		    SB | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
		    0) < 0)
		return 0;
	/*
	 * The capture: a pass with no attachments. Each caster's function
	 * writes its corners.
	 */
	end_pass();
	gpu_sync();
	VkCommandBuffer cb = g_cb;
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	ri.renderArea.extent = (VkExtent2D){ 1, 1 };
	ri.layerCount = 1;
	vkCmdBeginRendering(cb, &ri);
	VkViewport v = { 0, 0, 1, 1, 0, 1 };
	VkRect2D sc = { { 0, 0 }, { 1, 1 } };
	vkCmdSetViewport(cb, 0, 1, &v);
	vkCmdSetScissor(cb, 0, 1, &sc);
	VkBuffer mb = VK_NULL_HANDLE, live_mb = VK_NULL_HANDLE;
	VkDeviceSize moff = 0, live_moff = 0;
	VkPipeline bound = VK_NULL_HANDLE;
	uint64_t vsolid = 0, valpha = 0;
	uint32_t first = 0;
	VkDeviceSize ialign = g_props.limits.minStorageBufferOffsetAlignment;
	for (uint32_t i = 0; i < n; ++i) {
		const RtItem *it = &items[i];
		const Caster *cs = it->c;
		int live = cs >= g_casters && cs < g_casters + g_ncasters;
		if (live && !live_mb)
			memcpy(ring(64, RING_ALIGN, &live_mb, &live_moff),
			       it->m, 64);
		if (live)
			mb = live_mb, moff = live_moff;
		else
			memcpy(ring(64, RING_ALIGN, &mb, &moff), it->m, 64);
		VkPipeline ps = rt_pipeline(cs, it->alpha);
		if (ps != bound) {
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					  ps),
				bound = ps;
			/*
			 * Rasterization is off, so the depth and stencil states
			 * are not the pipeline's.
			 */
			vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
			vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
			vkCmdSetDepthBiasEnable(cb, VK_FALSE);
			vkCmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f);
			vkCmdSetPrimitiveTopology(
				cb, VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
		}
		/*
		 * Where and how (emit_rt_index): the first corner written, the
		 * index size, a strip, and the first vertex or index. The
		 * indices are bound from an aligned offset, and the rest is
		 * counted here.
		 */
		VkDeviceSize iat = 0;
		uint32_t skip = 0;
		if (cs->itype)
			iat = cs->ioff / ialign * ialign,
			skip = (uint32_t)((cs->ioff - iat) / cs->itype);
		uint32_t rtc[4] = {
			first, cs->itype,
			cs->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
			cs->itype ? skip : cs->vstart
		};
		VkBuffer cbuf;
		VkDeviceSize coff;
		memcpy(ring(16, RING_ALIGN, &cbuf, &coff), rtc, 16);
		VkWriteDescriptorSet w[GFX_NSTREAMS + 5];
		VkDescriptorBufferInfo bi[GFX_NSTREAMS + 5];
		uint32_t nw = 0;
		bi[0] = (VkDescriptorBufferInfo){ cs->ub, cs->uoff,
						  sizeof(GfxU) };
		bi[1] = (VkDescriptorBufferInfo){ mb, moff, 64 };
		bi[2] = (VkDescriptorBufferInfo){ g_ray.tri.b, 0,
						  VK_WHOLE_SIZE };
		bi[3] = (VkDescriptorBufferInfo){ cbuf, coff, 16 };
		bi[4] = cs->itype ? (VkDescriptorBufferInfo){ cs->ib, iat,
							      VK_WHOLE_SIZE } :
				    (VkDescriptorBufferInfo){ g_dummy, 0,
							      VK_WHOLE_SIZE };
		desc_write(&w[nw++], B_U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &bi[0], NULL);
		desc_write(&w[nw++], B_SHADOW,
			   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi[1], NULL);
		desc_write(&w[nw++], B_RT_OUT,
			   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[2], NULL);
		desc_write(&w[nw++], B_RT_C, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			   &bi[3], NULL);
		desc_write(&w[nw++], B_RT_IDX,
			   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[4], NULL);
		for (int st = 0; st < GFX_NSTREAMS; ++st) {
			bi[5 + st] = cs->vb[st] ?
					     (VkDescriptorBufferInfo){
						     cs->vb[st], cs->voff[st],
						     VK_WHOLE_SIZE
					     } :
					     (VkDescriptorBufferInfo){
						     g_dummy, 0, VK_WHOLE_SIZE
					     };
			desc_write(&w[nw++], B_STREAM0 + (uint32_t)st,
				   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				   &bi[5 + st], NULL);
		}
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, nw, w);
		vkCmdDraw(cb, it->tris * 3, 1, 0, 0);
		first += it->tris * 3;
		*(it->alpha ? &valpha : &vsolid) += (uint64_t)it->tris * 3;
		if (live)
			g_ray.st_live++;
		else
			g_ray.st_cached++;
	}
	vkCmdEndRendering(cb);
	g_bound = VK_NULL_HANDLE;
	g_dyn.valid = 0;
	mem_barrier2(cb, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
		     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
		     AS_BUILD_ST | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
		     AS_RD_AC | VK_ACCESS_2_SHADER_READ_BIT);
	if (!vsolid) /* GI and AO rays trace the solid ones */
		return 0;
	/*
	 * The alpha tests' table and textures. Each entry: its first triangle,
	 * its texture (index in set 1), stage 0's alpha op and arguments, and
	 * its test with the texture factor's alpha.
	 */
	uint32_t nalpha = 0, at = (uint32_t)(vsolid / 3);
	for (uint32_t i = 0; i < n; ++i)
		nalpha += items[i].alpha;
	RtBuf *tab = &g_ray.tab[g_frame];
	if (rt_buffer(tab, (VkDeviceSize)(nalpha ? nalpha : 1) * 16, SB, 1) < 0)
		return 0;
	if (g_ray.pool_serial[g_frame] != g_serial)
		vkResetDescriptorPool(g_dev, g_ray.pool[g_frame], 0),
			g_ray.pool_serial[g_frame] = g_serial;
	VkDescriptorSetAllocateInfo dai = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO
	};
	dai.descriptorPool = g_ray.pool[g_frame], dai.descriptorSetCount = 1,
	dai.pSetLayouts = &g_ray.tex_dsl;
	if (vkAllocateDescriptorSets(g_dev, &dai, &g_ray.texset) != VK_SUCCESS)
		return 0;
	if (nalpha) {
		static VkDescriptorImageInfo *ii;
		static uint32_t icap;
		if (icap < nalpha)
			icap = nalpha, ii = (VkDescriptorImageInfo *)realloc(
					       ii, icap * sizeof *ii);
		uint32_t *t = (uint32_t *)tab->p, k = 0;
		for (uint32_t i = 0; i < n; ++i) {
			const RtItem *it = &items[i];
			if (!it->alpha)
				continue;
			const Caster *c = it->c;
			const GfxStage *st = &c->lib.fs.st[0];
			uint32_t ops = c->lib.fs.prog ?
					       0 :
					       (uint32_t)(st->aop & 63) << 2 |
						       (uint32_t)st->aa1 << 8 |
						       (uint32_t)st->aa2 << 16;
			GfxSampler sk = c->samp[0];

			ii[k] = (VkDescriptorImageInfo){
				sampler(&sk), c->tex[0],
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
			};
			t[0] = at, t[1] = k, t[2] = ops;
			t[3] = (uint32_t)c->lib.fs.alpha_func << 8 |
			       (uint32_t)fminf(fmaxf(c->up->params[1], 0.0f),
					       255.0f) |
			       (uint32_t)(fminf(fmaxf(c->up->tfactor[3], 0.0f),
						1.0f) *
						  255.0f +
					  0.5f)
				       << 16;
			t += 4, at += it->tris, k++;
		}
		VkWriteDescriptorSet w = {
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w.dstSet = g_ray.texset, w.dstBinding = 0,
		w.descriptorCount = nalpha;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		w.pImageInfo = ii;
		vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
	}
	/*
	 * One structure over the solid triangles, one over the alpha-tested,
	 * and one over both with two instances, masks 1 and 2. Bounce light and
	 * occlusion rays use mask 1 and skip the leaves entirely.
	 */
	VkAccelerationStructureGeometryKHR g[2];
	VkAccelerationStructureBuildGeometryInfoKHR bl[2], tl;
	VkAccelerationStructureBuildRangeInfoKHR br[2], tr;
	VkDeviceSize scratch = 0, soff[2] = { 0, 0 };
	memset(g, 0, sizeof g), memset(bl, 0, sizeof bl),
		memset(&tl, 0, sizeof tl), memset(br, 0, sizeof br);
	uint32_t ninst = 0, nbl = 0;
	VkAccelerationStructureBuildGeometryInfoKHR bl_go[2];
	const VkAccelerationStructureBuildRangeInfoKHR *br_go[2];
	for (int k = 0; k < 2; ++k) {
		uint64_t from = k ? vsolid : 0, count = k ? valpha : vsolid;
		if (!count)
			continue;
		g[k].sType =
			VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
		g[k].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
		g[k].flags = k ? 0 : VK_GEOMETRY_OPAQUE_BIT_KHR;
		VkAccelerationStructureGeometryTrianglesDataKHR *td =
			&g[k].geometry.triangles;
		td->sType =
			VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
		td->vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
		td->vertexData.deviceAddress = g_ray.tri.addr + from * 32;
		td->vertexStride = 32;
		td->maxVertex = (uint32_t)count - 1;
		td->indexType = VK_INDEX_TYPE_NONE_KHR;
		bl[k].sType =
			VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
		bl[k].type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
		bl[k].flags =
			VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
		bl[k].mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
		bl[k].geometryCount = 1, bl[k].pGeometries = &g[k];
		uint32_t prims = (uint32_t)(count / 3);
		VkAccelerationStructureBuildSizesInfoKHR sz = {
			VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
		};
		vkGetAccelerationStructureBuildSizesKHR(
			g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
			&bl[k], &prims, &sz);
		if (!rt_structure(
			    &g_ray.blas[k], &g_ray.blas_buf[k],
			    sz.accelerationStructureSize,
			    VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR))
			return 0;
		bl[k].dstAccelerationStructure = g_ray.blas[k];
		soff[k] = scratch,
		scratch += (sz.buildScratchSize + g_ray.scratch_align - 1) /
			   g_ray.scratch_align * g_ray.scratch_align;
		br[k].primitiveCount = prims;
		bl_go[nbl] = bl[k], br_go[nbl] = &br[k], nbl++;
	}
	/*
	 * The instances: solid (custom index 0, mask 1), alpha-tested (1, mask
	 * 2)
	 */
	RtBuf *ib = &g_ray.inst[g_frame];
	if (rt_buffer(
		    ib, 2 * sizeof(VkAccelerationStructureInstanceKHR),
		    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
		    1) < 0)
		return 0;
	VkAccelerationStructureInstanceKHR *inst =
		(VkAccelerationStructureInstanceKHR *)ib->p;
	memset(inst, 0, 2 * sizeof *inst);
	for (int k = 0; k < 2; ++k)
		if (bl[k].geometryCount)
			tlas_instance(&inst[ninst++], g_ray.blas[k],
				      (uint32_t)k, k ? 2 : 1);
	VkAccelerationStructureGeometryKHR tg;
	tlas_info(&tg, &tl, ib->addr);
	VkAccelerationStructureBuildSizesInfoKHR tsz = {
		VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
	};
	vkGetAccelerationStructureBuildSizesKHR(
		g_dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tl,
		&ninst, &tsz);
	if (!rt_structure(&g_ray.tlas, &g_ray.tlas_buf,
			  tsz.accelerationStructureSize,
			  VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR))
		return 0;
	tl.dstAccelerationStructure = g_ray.tlas;
	VkDeviceSize tscratch = scratch;
	scratch += tsz.buildScratchSize + g_ray.scratch_align;
	if (rt_buffer(&g_ray.scratch, scratch, SB, 0) < 0)
		return 0;
	VkDeviceAddress sbase = (g_ray.scratch.addr + g_ray.scratch_align - 1) /
				g_ray.scratch_align * g_ray.scratch_align;
	for (uint32_t k = 0, j = 0; k < 2; ++k)
		if (bl[k].geometryCount)
			bl_go[j++].scratchData.deviceAddress = sbase + soff[k];
	vkCmdBuildAccelerationStructuresKHR(cb, nbl, bl_go, br_go);
	mem_barrier2(cb,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
		     VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
		     VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
	tl.scratchData.deviceAddress = sbase + tscratch;
	tr = (VkAccelerationStructureBuildRangeInfoKHR){ ninst, 0, 0, 0 };
	{
		const VkAccelerationStructureBuildRangeInfoKHR *trp = &tr;

		vkCmdBuildAccelerationStructuresKHR(cb, 1, &tl, &trp);
	}
	/* The corners' smooth normals (RT_NORMALS_GLSL) */
	{
		uint32_t slots = 1024;
		VkDescriptorBufferInfo cbi[3];
		VkWriteDescriptorSet cw[3];
		uint32_t nc[4];
		VkPipeline passes[3] = { g_ray.nclear, g_ray.nsum,
					 g_ray.nresolve };
		uint32_t counts[3];

		while (slots < verts * 2u && slots < (1u << 26))
			slots *= 2;
		if (rt_buffer(&g_ray.nrm, verts * 16, SB, 0) < 0 ||
		    rt_buffer(&g_ray.table, (VkDeviceSize)slots * 16, SB, 0) <
			    0)
			return 0;
		mem_barrier2(cb, AS_BUILD_ST, AS_WR_AC,
			     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, AS_RD_AC);
		cbi[0] = (VkDescriptorBufferInfo){ g_ray.table.b, 0,
						   VK_WHOLE_SIZE };
		cbi[1] = (VkDescriptorBufferInfo){ g_ray.tri.b, 0,
						   VK_WHOLE_SIZE };
		cbi[2] = (VkDescriptorBufferInfo){ g_ray.nrm.b, 0,
						   VK_WHOLE_SIZE };
		for (uint32_t i = 0; i < 3; ++i)
			desc_write(&cw[i], i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
				   &cbi[i], NULL);
		nc[0] = (uint32_t)(verts / 3);
		nc[1] = slots - 1;
		nc[2] = (uint32_t)verts;
		nc[3] = 0;
		counts[0] = slots;
		counts[1] = (uint32_t)(verts / 3);
		counts[2] = (uint32_t)verts;
		for (int i = 0; i < 3; ++i) {
			VkPipelineStageFlags2 dst_st =
				i < 2 ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT :
					VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
			VkAccessFlags2 dst_ac =
				VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
				(i < 2 ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT :
					 0);

			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
					  passes[i]);
			p_push(cb, VK_PIPELINE_BIND_POINT_COMPUTE,
			       g_ray.clayout, 0, 3, cw);
			vkCmdPushConstants(cb, g_ray.clayout,
					   VK_SHADER_STAGE_COMPUTE_BIT, 0, 16,
					   nc);
			vkCmdDispatch(cb, (counts[i] + 255) / 256, 1, 1);
			mem_barrier2(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
				     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
				     dst_st, dst_ac);
		}
	}
	g_ray.rtp[0] = (uint32_t)(vsolid / 3), g_ray.rtp[1] = nalpha,
	g_ray.rtp[2] = g_ray.rtp[3] = 0;
	g_ray.verts = (uint32_t)verts;
	g_ray.st_tris += verts / 3, g_ray.st_frames++;
	return 1;
}

/*
 * One of ray tracing's passes: fx_pass with the world bound (RT_GLSL's 10-13
 * and set 1)
 */
static void rt_pass(GfxTex *target, int load, VkPipeline p, const float *vp,
		    GfxTex *const *in, int n, const int32_t *dir)
{
	VkCommandBuffer cb;
	uint32_t tw, th;

	end_pass();
	gpu_sync();
	cb = g_cb;
	for (int i = 0; i < n; ++i)
		if (in[i])
			tex_transition(cb, in[i],
				       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	tex_transition(cb, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
			       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	level_size(target, 0, &tw, &th);
	VkRenderingAttachmentInfo ca = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	ca.imageView = attachment_view(target, 0, 0);
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD :
			   VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	ri.renderArea.extent = (VkExtent2D){ tw, th };
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &ca;
	int ts = ts_begin(cb, g_pass);
	vkCmdBeginRendering(cb, &ri);
	VkViewport v = vp ? (VkViewport){ vp[0], vp[1], vp[2], vp[3], 0, 1 } :
			    (VkViewport){ 0, 0, (float)tw, (float)th, 0, 1 };
	VkRect2D sc = { { 0, 0 }, { tw, th } };
	vkCmdSetViewport(cb, 0, 1, &v);
	vkCmdSetScissor(cb, 0, 1, &sc);
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	VkWriteDescriptorSet w[14];
	VkDescriptorBufferInfo bi[4] = { { g_fx.ub, g_fx.uoff, sizeof(FxU) },
					 { g_ray.tri.b, 0, VK_WHOLE_SIZE },
					 { g_ray.nrm.b, 0, VK_WHOLE_SIZE },
					 { g_ray.tab[g_frame].b, 0,
					   VK_WHOLE_SIZE } };
	VkDescriptorImageInfo ii[9];
	desc_write(&w[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi[0], NULL);
	for (int i = 0; i < 9; ++i) {
		int t = i < 6 ? i : i == 8 ? 6 : -1;
		ii[i] = t >= 0 ?
				(VkDescriptorImageInfo){
					g_lin_samp,
					t < n && in[t] ? in[t]->view :
							 g_dummy2d->view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				} :
				(VkDescriptorImageInfo){
					g_cmp_samp, g_fx.sdummy->view,
					VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				};
		if (t >= 0 && t < n && in[t])
			in[t]->used = g_serial, in[t]->rec = g_cb_index;
		w[1 + i] = (VkWriteDescriptorSet){
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w[1 + i].dstBinding = 1 + (uint32_t)i,
		      w[1 + i].descriptorCount = 1;
		w[1 + i].descriptorType =
			VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
		      w[1 + i].pImageInfo = &ii[i];
	}
	VkWriteDescriptorSetAccelerationStructureKHR wa;
	as_write(&w[10], 10, &wa, &g_ray.tlas);
	for (uint32_t i = 0; i < 3; ++i)
		desc_write(&w[11 + i], 11 + i,
			   VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[1 + i], NULL);
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ray.layout, 0, 14, w);
	vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
				g_ray.layout, 1, 1, &g_ray.texset, 0, NULL);
	uint32_t pc[8] = { dir ? (uint32_t)dir[0] : 0,
			   dir ? (uint32_t)dir[1] : 0,
			   0,
			   0,
			   g_ray.rtp[0],
			   g_ray.rtp[1],
			   g_ray.rtp[2],
			   g_ray.rtp[3] };
	vkCmdPushConstants(cb, g_ray.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
			   32, pc);
	vkCmdDraw(cb, 3, 1, 0, 0);
	vkCmdEndRendering(cb);
	ts_end(cb, ts);
	g_bound = VK_NULL_HANDLE, g_dyn.valid = 0;
	target->used = g_serial, target->rec = g_cb_index;
}

void gfx_trace_dump(const char *path)
{
	FILE *f = fopen(path, "w");
	if (!f)
		return;
	fprintf(f,
		"frame own-sun strength day live cached no-pipeline map-across sun(x y z) camera(x y z) depth(1 as drawn, 2 another since) sun-light ambient fog(r g b)\n");
	uint32_t n = g_fx.ntrace < 1200 ? g_fx.ntrace : 1200;
	for (uint32_t k = g_fx.ntrace - n; k < g_fx.ntrace; ++k) {
		__typeof__(g_fx.trace[0]) *t = &g_fx.trace[k % 1200];
		fprintf(f,
			"%llu %u %.2f %.2f %u %u %u %.0f %.3f %.3f %.3f %.1f %.1f %.1f %u %.3f %.3f %.3f %.3f %.3f\n",
			(unsigned long long)t->serial, t->own, t->strength,
			t->day, t->live, t->cached, t->skipped, t->across,
			t->sun[0], t->sun[1], t->sun[2], t->cam[0], t->cam[1],
			t->cam[2], t->depth, t->dl, t->al, t->fog[0], t->fog[1],
			t->fog[2]);
	}
	fclose(f);
}

/*
 * --- water ---
 *
 * The game's water draws come after the scene is done. So they have its camera
 * and light (water_scene), and can be drawn over a copy of what is behind them
 * (water_capture, once a frame at the first water draw), as on Metal.
 */
static void water_scene(const GfxScene *s, const float *vinv, const FxU *u,
			const GfxTex *ct)
{
	struct WaterU *w = &g_fx.wu;
	memcpy(w->iv, vinv, 64), memcpy(w->view, s->view, 64);
	memcpy(w->zp, u->zp, 16);
	w->hand[0] = u->hand[0],
	w->hand[1] = (float)fmod((double)gfx_now_ns() * 1e-9, 3600.0);
	w->hand[2] = g_fxs.water_refract, w->hand[3] = g_fxs.water_foam;
	w->size[0] = (float)ct->w, w->size[1] = (float)ct->h,
	w->size[2] = 1.0f / (float)ct->w, w->size[3] = 1.0f / (float)ct->h;
	memcpy(w->sun, g_fx.sunw, 12);
	w->sun[3] = u->sun[3];
	memcpy(w->suncol, u->suncol, 12);
	w->suncol[3] = g_fxs.water_spec;
	if (g_fxs.fog > 0.0f && g_fx.fogc_set)
		memcpy(w->sky, g_fx.fogc, 12);
	else
		memcpy(w->sky, s->fogcolor, 12);
	w->sky[3] = g_fxs.water_reflect;
	w->p[0] = g_fxs.water_clarity, w->p[1] = fmaxf(g_fxs.water_soft, 1e-3f),
	w->p[2] = g_fxs.water_ripple, w->p[3] = g_fxs.water_scale;
	/* World up: the view's up, back in world space */
	for (int j = 0; j < 3; ++j)
		w->p2[j] = g_fx.up[0] * vinv[j] + g_fx.up[1] * vinv[4 + j] +
			   g_fx.up[2] * vinv[8 + j];
	gfx_normalize3(w->p2);
	w->p2[3] = fmaxf(g_fxs.water_foam_width, 1e-3f);
	g_fx.wu_serial = g_serial;
}

/*
 * How a draw is drawn as water (GfxFsKey.water). 0 means as the game drew it.
 */
static int water_mode(const GfxDraw *d)
{
	if (!d->water || g_fxs.fx == 0.0f || g_fxs.water <= 0.0f ||
	    g_fx.wu_serial != g_serial || d->vs.rhw || d->vs.prog ||
	    d->fs.prog || !d->pipe.blend || g_rt_face || g_rt_level)
		return 0;
	if (d->pipe.src == 5 && d->pipe.dst == 6 &&
	    d->pipe.op == 1) /* SRCALPHA, INVSRCALPHA, ADD */
		return 1;
	return d->pipe.src == 2 ? 3 : 2; /* ONE: the color fades as well */
}

/*
 * Copies the target and its depth before the frame's first water draw into it.
 * 0 if that is not possible.
 */
static int water_capture(void)
{
	GfxTex *ct = g_rt, *depth = depth_attachment();
	if (!depth || depth->w != ct->w || depth->h != ct->h ||
	    ct->w != (uint32_t)g_fx.wu.size[0] ||
	    ct->h != (uint32_t)g_fx.wu.size[1])
		return 0;
	if (g_fx.w_serial == g_serial && g_fx.w_from == ct)
		return 1;
	if (!fx_tex(&g_fx.wcol, ct->vf, ct->w, ct->h, GFX_USE_RT, 1) ||
	    !fx_tex(&g_fx.wdep, depth->vf, ct->w, ct->h, GFX_USE_DEPTH, 1))
		return 0;
	flush_pass();
	gpu_sync();
	image_copy(ct, g_fx.wcol, VK_IMAGE_ASPECT_COLOR_BIT);
	image_copy(depth, g_fx.wdep, VK_IMAGE_ASPECT_DEPTH_BIT);
	tex_transition(g_cb, g_fx.wcol,
		       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	tex_transition(g_cb, g_fx.wdep,
		       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	g_fx.w_from = ct, g_fx.w_serial = g_serial;
	return 1;
}

/*
 * The water's bindings for a draw (gfx_msl.h: 16-18) into w. Returns how many.
 */
static uint32_t water_bind(VkWriteDescriptorSet *w, VkDescriptorBufferInfo *bi,
			   VkDescriptorImageInfo *ii)
{
	*bi = ring_put(&g_fx.wu, sizeof(g_fx.wu));
	ii[0] = (VkDescriptorImageInfo){
		g_lin_samp, g_fx.wcol->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	ii[1] = (VkDescriptorImageInfo){
		g_lin_samp, g_fx.wdep->view,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
	};
	for (int i = 0; i < 3; ++i) {
		w[i] = (VkWriteDescriptorSet){
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w[i].dstBinding = B_WATER_U + (uint32_t)i;
		w[i].descriptorCount = 1;
		w[i].descriptorType =
			i ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER :
			    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		if (i)
			w[i].pImageInfo = &ii[i - 1];
		else
			w[i].pBufferInfo = bi;
	}
	g_fx.wcol->used = g_fx.wdep->used = g_serial;
	return 3;
}

static void water_forget(const GfxTex *t)
{
	if (g_fx.w_from == t)
		g_fx.w_from = NULL, g_fx.w_serial = 0;
}

/*
 * Anti-aliases the finished scene within its viewport (g_fxs.aa: FXAA), before
 * the interface goes on. When pre_src is provided (from hdr_tone), reads it
 * directly with no copy; otherwise swaps into a like spare on full-target
 * viewports to avoid copying. Also fuses any pending grade from scene_fx.
 */
static void scene_aa(GfxTex *color, const GfxScene *s, GfxTex *pre_src)
{
	if (g_fxs.aa < 0.5f || !fx_init())
		return;
	flush_pass();
	float vp[4] = { (float)s->vp[0], (float)s->vp[1], (float)s->vp[2],
			(float)s->vp[3] };
	if (vp[2] < 16 || vp[3] < 16 || vp[0] + vp[2] > color->w ||
	    vp[1] + vp[3] > color->h)
		vp[0] = vp[1] = 0, vp[2] = (float)color->w,
		vp[3] = (float)color->h;
	g_fx.aa_pipe = fmt_pipe(color->vf, FP_FX_AA);
	if (!g_fx.aa_pipe)
		return;
	int whole = vp[0] == 0.0f && vp[1] == 0.0f &&
		    (uint32_t)vp[2] == color->w && (uint32_t)vp[3] == color->h;
	FxU u;

	memset(&u, 0, sizeof(u));
	memcpy(u.vp, vp, sizeof(vp));
	u.size[0] = (float)color->w;
	u.size[1] = (float)color->h;
	if (g_fx.grade_on && g_fx.grade_serial == g_serial) {
		u.grade[0] = g_fx.grade_k[0];
		u.grade[1] = g_fx.grade_k[1];
		u.grade[2] = g_fx.grade_k[2];
		g_fx.grade_on = 0;
	}
	fx_uniforms(&u);
	g_pass = GFX_PASS_FXAA;
	if (pre_src) {
		fx_pass(color, 0, !whole, g_fx.aa_pipe, vp, &pre_src, 1, NULL,
			NULL);
	} else if (whole && !color->conv && !color->x8 &&
		   fx_tex_like(&g_fx.aa_src, color)) {
		fx_pass(g_fx.aa_src, 0, 0, g_fx.aa_pipe, vp, &color, 1, NULL,
			NULL);
		swap_images(color, g_fx.aa_src);
	} else {
		if (!fx_tex(&g_fx.aa_src, color->vf, color->w, color->h,
			    GFX_USE_RT, 1))
			return;
		gpu_sync();
		image_copy(color, g_fx.aa_src, VK_IMAGE_ASPECT_COLOR_BIT);
		fx_pass(color, 0, 1, g_fx.aa_pipe, vp, &g_fx.aa_src, 1, NULL,
			NULL);
	}
	color->scene = 0; /* its mips are behind (scene_mips) */
}

/*
 * --- post effects: bloom, depth of field, sun shafts, the HDR scene ---
 *
 * gfx_metal.m's POST_MSL and post_effects, on Vulkan (see its notes). They run
 * on the finished scene before the interface and nameplates go over it, with or
 * without the effects (FFXI_FX) and the scene renderer. In order:
 * - The lamps' glows.
 * - The sun shafts (post_shafts).
 * - Depth of field (post_dof): circles of confusion at half size, a disc
 *   gather, blended back by each pixel's own circle.
 * - Bloom (post_bloom): its source is the glow (the scene's additive draws
 *   drawn again, glow_new) plus the sky over a soft threshold. Five levels
 *   down, a tent filter back up, screen-blended onto the scene.
 *
 * Each pass is its own full-screen triangle on the effects' layout (fs_init):
 * the uniforms, then three textures. Timed as on Metal.
 */
static const char POST_GLSL[] =
	"layout(std140, set = 0, binding = 0) uniform PU {\n"
	"  vec4 vp;    // the scene's viewport in its target, pixels\n"
	"  vec4 src;   // the texture read: width, height, 1 / width, 1 / height\n"
	"  vec4 bloom; // threshold, knee, glow weight, strength\n"
	"  vec4 dof;   // focus (view z), sharp range behind it, ramp, largest radius (half-size pixels)\n"
	"  vec4 dof2;  // near strength, hand, levels, radius scale (up)\n"
	"  vec4 zp;    // projection [10], [14], viewport min z, max z\n"
	"  vec4 aux;   // x: a texel step down the target per step across; y: the sky's emissive weight; w: an HDR scene\n"
	"} u;\n"
	"layout(location = 0) in vec2 vuv;\n"
	"#ifndef POST_DEPTH_HALF\n"
	"layout(location = 0) out vec4 oc;\n"
	"#endif\n"
	"layout(set = 0, binding = 1) uniform sampler2D t0;\n"
	"layout(set = 0, binding = 2) uniform sampler2D t1;\n"
	"layout(set = 0, binding = 3) uniform sampler2D t2;\n"
	"float luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }\n"
	"vec3 finite3(vec3 v) { return vec3(isnan(v.x) || isinf(v.x) ? 0.0 : v.x, isnan(v.y) || isinf(v.y) ? 0.0 : v.y,\n"
	"                                   isnan(v.z) || isinf(v.z) ? 0.0 : v.z); }\n"
	"#if defined(POST_BLOOM_PRE)\n"
	"// the bloom's source at a point of the scene: the glow, and where nothing was drawn with depth (the sky, the sun)\n"
	"// what is over the threshold (a soft knee) - lit ground and walls, however bright, do not glow\n"
	"vec3 bright(vec2 uv) {\n"
	"  vec3 c = texture(t0, uv).rgb;\n"
	"  ivec2 q = ivec2(clamp(uv * u.src.xy, vec2(0.0), u.src.xy - 1.0));\n"
	"  float sky = texelFetch(t2, q, 0).r >= u.zp.w - 1e-6 ? 1.0 : 0.0;\n"
	"  float br = max(c.r, max(c.g, c.b)), k = max(u.bloom.y, 1e-4);\n"
	"  float soft = clamp(br - u.bloom.x + k, 0.0, 2.0 * k);\n"
	"  soft = soft * soft / (4.0 * k);\n"
	"  float w = max(soft, br - u.bloom.x) / max(br, 1e-4);\n"
	"  // the glow past a little (faint, wide additive layers - a sea's shimmer - stay as they are)\n"
	"  vec3 g = texture(t1, uv).rgb;\n"
	"  float gb = max(g.r, max(g.g, g.b)), gs = clamp(gb - 0.1, 0.0, 0.2);\n"
	"  gs = gs * gs / 0.4;\n"
	"  float gw = max(gs, gb - 0.2) / max(gb, 1e-4);\n"
	"  vec3 r = c * (w * sky * u.aux.y) + g * (gw * u.bloom.z); // each by its emissive weight: past 1, the chain is float\n"
	"  return finite3(clamp(r, 0.0, 64.0)); // (no NaN or infinity into the chain: it would spread)\n"
	"}\n"
	"// the first level: four bilinear taps, each weighted by 1 / (1 + its luma) - a Karis average, so a lone bright texel\n"
	"// cannot flicker as the camera moves\n"
	"void main() {\n"
	"  vec2 uv = (u.vp.xy + vuv * u.vp.zw) * u.src.zw, t = u.src.zw * vec2(1.0, u.aux.x);\n"
	"  vec3 a = bright(uv + t * vec2(-1, -1)), b = bright(uv + t * vec2(1, -1));\n"
	"  vec3 c = bright(uv + t * vec2(-1, 1)), d = bright(uv + t * vec2(1, 1));\n"
	"  float wa = 1.0 / (1.0 + luma(a)), wb = 1.0 / (1.0 + luma(b)), wc = 1.0 / (1.0 + luma(c)), wd = 1.0 / (1.0 + luma(d));\n"
	"  oc = vec4((a * wa + b * wb + c * wc + d * wd) / (wa + wb + wc + wd), 1.0);\n"
	"}\n"
	"#elif defined(POST_BLOOM_DOWN)\n"
	"// the 13 taps a texel apart (Jimenez): a centre box and four corner boxes, weighted half and an eighth each\n"
	"void main() {\n"
	"  vec2 uv = vuv, t = u.src.zw * vec2(1.0, u.aux.x);\n"
	"  vec3 a = texture(t0, uv + t * vec2(-2, -2)).rgb, b = texture(t0, uv + t * vec2(0, -2)).rgb;\n"
	"  vec3 c = texture(t0, uv + t * vec2(2, -2)).rgb, d = texture(t0, uv + t * vec2(-1, -1)).rgb;\n"
	"  vec3 e = texture(t0, uv + t * vec2(1, -1)).rgb, f = texture(t0, uv + t * vec2(-2, 0)).rgb;\n"
	"  vec3 g = texture(t0, uv).rgb, h = texture(t0, uv + t * vec2(2, 0)).rgb;\n"
	"  vec3 i = texture(t0, uv + t * vec2(-1, 1)).rgb, j = texture(t0, uv + t * vec2(1, 1)).rgb;\n"
	"  vec3 k = texture(t0, uv + t * vec2(-2, 2)).rgb, l = texture(t0, uv + t * vec2(0, 2)).rgb;\n"
	"  vec3 m = texture(t0, uv + t * vec2(2, 2)).rgb;\n"
	"  oc = vec4((d + e + i + j) * 0.125 + (a + c + k + m) * 0.03125 + (b + f + h + l) * 0.0625 + g * 0.125, 1.0);\n"
	"}\n"
	"#elif defined(POST_BLOOM_UP)\n"
	"// a 3x3 tent of the level below, added onto this one (blended): each level the sum of those under it\n"
	"void main() {\n"
	"  vec2 uv = vuv, t = u.src.zw * vec2(1.0, u.aux.x) * u.dof2.w;\n"
	"  vec3 o = texture(t0, uv).rgb * 4.0;\n"
	"  o += (texture(t0, uv + t * vec2(-1, 0)).rgb + texture(t0, uv + t * vec2(1, 0)).rgb +\n"
	"        texture(t0, uv + t * vec2(0, -1)).rgb + texture(t0, uv + t * vec2(0, 1)).rgb) * 2.0;\n"
	"  o += texture(t0, uv + t * vec2(-1, -1)).rgb + texture(t0, uv + t * vec2(1, -1)).rgb +\n"
	"       texture(t0, uv + t * vec2(-1, 1)).rgb + texture(t0, uv + t * vec2(1, 1)).rgb;\n"
	"  oc = vec4(o * (1.0 / 16.0), 1.0);\n"
	"}\n"
	"#elif defined(POST_BLOOM_COMP)\n"
	"// onto the scene, screen-blended by the pipeline (src x (1 - dst) + dst); the sum's highlights eased toward 1\n"
	"void main() {\n"
	"  vec3 b = texture(t0, vuv).rgb * (u.bloom.w * 1.5 / u.dof2.z);\n"
	"  oc = u.aux.w > 0.0 ? vec4(max(b, 0.0), 1.0) : vec4(1.0 - exp(-max(b, 0.0)), 1.0); // an HDR scene: added as it is\n"
	"}\n"
	"#elif defined(POST_DOF_COC) || defined(POST_DOF_GATHER) || defined(POST_DOF_COMP)\n"
	"float view_z(float d) {\n"
	"  d = (d - u.zp.z) / max(u.zp.w - u.zp.z, 1e-6);\n"
	"  float z = u.zp.y / (d * u.dof2.y - u.zp.x);\n"
	"  return d >= 0.999999 || !(z * u.dof2.y > 0.0) ? 1e6 : abs(z); // the sky: as far as can be\n"
	"}\n"
	"// the circle of confusion, 0 sharp to 1 the largest: behind the focus past its range, and (dof_near) well before it;\n"
	"// always sharp within 4 units of the focus (the player, whatever the settings)\n"
	"float coc(float z) {\n"
	"  float far = clamp((z - u.dof.x - max(u.dof.y, 4.0)) / max(u.dof.z, 1e-3), 0.0, 1.0);\n"
	"  float nr = min(u.dof.x * 0.5, u.dof.x - 4.0);\n"
	"  float near = nr > 0.0 ? u.dof2.x * clamp((nr - z) / max(nr, 1e-3), 0.0, 1.0) : 0.0;\n"
	"  return max(far, near);\n"
	"}\n"
	"#if defined(POST_DOF_COC)\n"
	"// half size: each texel the 2x2 under it, their colours weighted toward the blurred ones, and the largest circle\n"
	"void main() {\n"
	"  vec2 p = floor(u.vp.xy + gl_FragCoord.xy * 2.0 - 1.0);\n"
	"  vec3 c = vec3(0.0); float w = 0.0, m = 0.0;\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    ivec2 q = ivec2(clamp(p + vec2(k & 1, k >> 1), u.vp.xy, u.vp.xy + u.vp.zw - 1.0));\n"
	"    float r = coc(view_z(texelFetch(t1, q, 0).r));\n"
	"    float wk = r + 0.02;\n"
	"    c += texelFetch(t0, q, 0).rgb * wk, w += wk, m = max(m, r);\n"
	"  }\n"
	"  oc = vec4(c / w, m);\n"
	"}\n"
	"#elif defined(POST_DOF_GATHER)\n"
	"// the gather: a disc of taps as wide as this texel's circle; a tap counts where its own circle (no wider than this\n"
	"// one's) reaches here; bright taps count a little more, for bokeh\n"
	"void main() {\n"
	"  vec4 c0 = texture(t0, vuv);\n"
	"  float R = c0.a * u.dof.w;\n"
	"  if (R < 0.5) { oc = c0; return; }\n"
	"  int n = R < 2.5 ? 8 : 16; // (the composite's tent fills between the taps)\n"
	"  vec3 acc = vec3(0.0); float wsum = 0.0;\n"
	"  for (int i = 0; i < n; ++i) {\n"
	"    float r = sqrt((float(i) + 0.5) / float(n)) * R, a = float(i) * 2.39996323;\n"
	"    vec2 o = vec2(cos(a), sin(a)) * r;\n"
	"    vec4 t = texture(t0, vuv + o * vec2(1.0, u.aux.x) * u.src.zw);\n"
	"    float w = clamp(min(t.a, c0.a) * u.dof.w - r + 1.0, 0.0, 1.0);\n"
	"    w *= 1.0 + 3.0 * clamp(luma(t.rgb) - 0.75, 0.0, 1.0);\n"
	"    acc += t.rgb * w, wsum += w;\n"
	"  }\n"
	"  oc = vec4(wsum > 0.0 ? acc / wsum : c0.rgb, c0.a);\n"
	"}\n"
	"#else\n"
	"// onto the scene by its own circle at full size (alpha-blended by the pipeline): sharp where it is in focus\n"
	"void main() {\n"
	"  vec2 px = gl_FragCoord.xy;\n"
	"  float r = coc(view_z(texelFetch(t1, ivec2(px), 0).r)) * u.dof.w;\n"
	"  float a = smoothstep(0.25, 1.5, r);\n"
	"  if (a <= 0.0) { oc = vec4(0.0); return; }\n"
	"  vec2 uv = (px - u.vp.xy) / u.vp.zw, t = u.src.zw * vec2(0.75, 0.75 * u.aux.x);\n"
	"  vec3 b = (texture(t0, uv + vec2(-t.x, -t.y)).rgb + texture(t0, uv + vec2(t.x, -t.y)).rgb +\n"
	"            texture(t0, uv + vec2(-t.x, t.y)).rgb + texture(t0, uv + vec2(t.x, t.y)).rgb) * 0.25;\n"
	"  oc = vec4(b, a);\n"
	"}\n"
	"#endif\n"
	"#elif defined(POST_HDR_COPY)\n"
	"// the HDR scene (scene_hdr): a target's first level copied into its float replacement, texel for texel\n"
	"void main() { oc = texelFetch(t0, ivec2(gl_FragCoord.xy), 0); }\n"
	"#elif defined(POST_HDR_TONE)\n"
	"// the tonemap (the pixel as it was, from a copy): 0 neutral (clamped), 1 a highlight shoulder, 2 ACES, normalised to\n"
	"// the white point; u.bloom: mode, exposure, white point, knee; u.aux.x: fused bloom scale (t1)\n"
	"vec3 aces(vec3 x) { return (x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14); }\n"
	"void main() {\n"
	"  vec4 c = texelFetch(t0, ivec2(gl_FragCoord.xy), 0);\n"
	"  vec3 v = c.rgb;\n"
	"  if (u.aux.x > 0.0) v += max(texture(t1, vuv).rgb * u.aux.x, 0.0);\n"
	"  v = max(v, 0.0);\n"
	"  if (u.bloom.x < 0.5) v = min(v, 1.0);\n"
	"  else if (u.bloom.x < 1.5) {\n"
	"    v *= u.bloom.y;\n"
	"    float m = max(v.r, max(v.g, v.b)), kn = u.bloom.w;\n"
	"    if (m > kn) {\n"
	"      float r = kn + (1.0 - kn) * (1.0 - exp(-(m - kn) / (1.0 - kn)));\n"
	"      vec3 h = v * (r / m);\n"
	"      v = mix(h, vec3(r), clamp((m - 1.0) / (u.bloom.z - 1.0), 0.0, 1.0) * 0.5); // the brightest toward white\n"
	"    }\n"
	"    v = clamp(v, 0.0, 1.0);\n"
	"  } else {\n"
	"    vec3 t = aces(pow(v, vec3(2.2)) * u.bloom.y) / aces(vec3(u.bloom.z));\n"
	"    v = pow(clamp(t, 0.0, 1.0), vec3(1.0 / 2.2));\n"
	"  }\n"
	"  // then the colour grade (u.dof: strength, saturation, contrast; scene_fx's without HDR), on the picture as shown\n"
	"  vec3 x = clamp(mix(vec3(dot(v, vec3(0.2126, 0.7152, 0.0722))), v, u.dof.y), 0.0, 1.0);\n"
	"  x = mix(x, x * x * (3.0 - 2.0 * x), u.dof.z);\n"
	"  oc = vec4(mix(v, x, u.dof.x), c.a);\n"
	"}\n"
	"#elif defined(POST_DEPTH_HALF)\n"
	"void main() {\n"
	"  ivec2 hi = textureSize(t0, 0) - 1;\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy) * 2;\n"
	"  float d00 = texelFetch(t0, clamp(p, ivec2(0), hi), 0).r;\n"
	"  float d10 = texelFetch(t0, clamp(p + ivec2(1, 0), ivec2(0), hi), 0).r;\n"
	"  float d01 = texelFetch(t0, clamp(p + ivec2(0, 1), ivec2(0), hi), 0).r;\n"
	"  float d11 = texelFetch(t0, clamp(p + ivec2(1, 1), ivec2(0), hi), 0).r;\n"
	"  gl_FragDepth = max(max(d00, d10), max(d01, d11));\n"
	"}\n"
	"#endif\n";

/*
 * Air shared by the modern fog (fog_modern) and its volume (gfx_metal.m's
 * fog_tau/su_tau, fog_lamp/su_lamp). The lamps' list and tiles (from lamps_bin)
 * are at 10 and 11 of the post layout. Gives the air's optical depth along a
 * ray in closed form, and the lamp light it scatters toward the eye.
 */
#define AIR_GLSL                                                                                                                                                                                                         \
	"struct LL { vec4 pos, col, att, amb; };\n"                                                                                                                                                                      \
	"layout(std430, set = 0, binding = 10) readonly buffer LLB { LL LS[]; };\n"                                                                                                                                      \
	"layout(std430, set = 0, binding = 11) readonly buffer TLB { uint TL[]; };\n"                                                                                                                                    \
	"uint tl_at(uint i) { uint w = TL[i >> 1]; return (i & 1u) != 0u ? w >> 16 : w & 0xffffu; }\n" /* along [0, d] of dir from the camera: density rho at the camera's height, falling as exp(-k * rise) (y down) */ \
	"float air_tau(float rho, float k, vec3 dir, float d) {\n"                                                                                                                                                       \
	"  float rise = -dir.y * d * k;\n"                                                                                                                                                                               \
	"  float f = abs(rise) < 1e-3 ? 1.0 - 0.5 * rise : (1.0 - exp(-rise)) / rise;\n"                                                                                                                                 \
	"  return rho * d * f;\n"                                                                                                                                                                                        \
	"}\n" /* a point light's light scattered toward the eye along the ray inside its reach: the integral of 1 / r^2 */                                                                                               \
	"float air_lamp(vec3 Lp, float range, vec3 dir, float d) {\n"                                                                                                                                                    \
	"  float tc = dot(Lp, dir), h2 = max(dot(Lp, Lp) - tc * tc, 0.0), r2 = range * range;\n"                                                                                                                         \
	"  if (h2 >= r2) return 0.0;\n"                                                                                                                                                                                  \
	"  float w = sqrt(r2 - h2), a = max(tc - w, 0.0), b = min(tc + w, d);\n"                                                                                                                                         \
	"  if (b <= a) return 0.0;\n"                                                                                                                                                                                    \
	"  float h = sqrt(max(h2, 0.09));\n"                                                                                                                                                                             \
	"  return (atan((b - tc) / h) - atan((a - tc) / h)) / h;\n"                                                                                                                                                      \
	"}\n" /* the lamps of fp's tile (lt: the tiles' origin, across, down) along dir to d from cam: halos of strength s round \
     * a point lift above each light, dimmed by the air (rho, k) between */                                                                                       \
	"vec3 air_lamps(vec4 lt, vec2 fp, vec3 cam, vec3 dir, float d, float s, float lift, float rho, float k) {\n"                                                                                                     \
	"  ivec2 tq = ivec2((fp - lt.xy) / 64.0);\n"                                                                                                                                                                     \
	"  if (any(lessThan(tq, ivec2(0))) || tq.x >= int(lt.z) || tq.y >= int(lt.w)) return vec3(0.0);\n"                                                                                                               \
	"  uint b = (uint(tq.y) * uint(lt.z) + uint(tq.x)) * 32u, n = tl_at(b);\n"                                                                                                                                       \
	"  vec3 I = vec3(0.0);\n"                                                                                                                                                                                        \
	"  for (uint i = 0u; i < n; ++i) {\n"                                                                                                                                                                            \
	"    LL l = LS[tl_at(b + 1u + i)];\n"                                                                                                                                                                            \
	"    vec3 Lp = l.pos.xyz - cam - vec3(0.0, lift, 0.0);\n"                                                                                                                                                        \
	"    I += l.col.rgb * (s * air_lamp(Lp, l.pos.w, dir, d) * exp(-air_tau(rho, k, dir, max(dot(Lp, dir), 0.0))));\n"                                                                                               \
	"  }\n"                                                                                                                                                                                                          \
	"  return I;\n"                                                                                                                                                                                                  \
	"}\n"                                                                                                                                                                                                            \
	"float air_dither(vec2 fp) { return fract(sin(dot(fp, vec2(12.9898, 78.233))) * 43758.5453) - 0.5; }\n"

/*
 * The modern fog (fog_modern; see gfx_metal.m's fog_comp). Light scattered by
 * the air between the eye and each point, and the point's light dimmed by it,
 * rather than a fade to gray. Drawn over the scene by its own alpha: the color
 * times what gets through, plus what is scattered in. t0 is the scene's depth.
 */
static const char FOG_GLSL[] =
	"layout(std140, set = 0, binding = 0) uniform FU {\n"
	"  mat4 ivp;  // the scene's clip space to the world round the camera (the view's turn alone)\n"
	"  vec4 cam;  // the camera, world; w: how far the fog goes (beyond: the sky)\n"
	"  vec4 sun;  // toward the sun (or moon), world; w: the forward lobe's g\n"
	"  vec4 sunc; // its scattered colour (0 with the shafts on: theirs)\n"
	"  vec4 airc; // the air's own colour (the game's fog colour, cooled)\n"
	"  vec4 p;    // density at the camera's height, its falloff with height, the lamps' halo strength, the 8-bit dither\n"
	"  vec4 vp;   // the scene's viewport in its target\n"
	"  vec4 lt;   // the lamps' tiles: origin x, y, tiles across, down (0: no lamps)\n"
	"  vec4 dbg;  // x: fog_debug; y: how far above the game's light its lantern hangs (the halo's centre)\n"
	"} u;\n"
	"layout(location = 0) in vec2 vuv;\n"
	"layout(location = 0) out vec4 oc;\n"
	"layout(set = 0, binding = 1) uniform sampler2D t0;\n" AIR_GLSL
	"void main() {\n"
	"  vec2 fp = gl_FragCoord.xy;\n"
	"  float d0 = texelFetch(t0, ivec2(fp), 0).r;\n"
	"  if (d0 >= 0.99999) { oc = vec4(0.0); return; } // the sky: the game's own, with its own haze\n"
	"  vec2 n = vec2((fp.x - u.vp.x) / u.vp.z * 2.0 - 1.0, 1.0 - (fp.y - u.vp.y) / u.vp.w * 2.0);\n"
	"  vec4 w = u.ivp * vec4(n, d0, 1.0);\n"
	"  vec3 v = w.xyz / w.w;\n"
	"  float l = length(v), d = min(l, u.cam.w);\n"
	"  vec3 dir = v / max(l, 1e-4);\n"
	"  float T = exp(-air_tau(u.p.x, u.p.y, dir, d));\n"
	"  float g = u.sun.w, mu = dot(dir, u.sun.xyz);\n"
	"  float mie = min(0.25 * (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * mu, 1e-4), 1.5), 1.0); /* (held to 1, as the shafts) */\n"
	"  float ray = 0.75 * (1.0 + mu * mu); // (Rayleigh: a little more toward and away from the sun than across)\n"
	"  vec3 I = (u.airc.rgb * ray + u.sunc.rgb * mie) * (1.0 - T);\n"
	"  if (u.lt.z > 0.0 && u.p.z > 0.0) I += air_lamps(u.lt, fp, u.cam.xyz, dir, d, u.p.z, u.dbg.y, u.p.x, u.p.y);\n"
	"  if (u.dbg.x > 0.5) { oc = vec4(u.dbg.x > 1.5 ? I : vec3(1.0 - T), 1.0); return; } // fog_debug: 1 how much it takes, 2 what it adds\n"
	"  float a = 1.0 - T;\n"
	"  if (a < 1e-4 && all(lessThan(I, vec3(1e-4)))) { oc = vec4(0.0); return; }\n"
	"  oc = vec4(max(I / max(a, 1e-4) + air_dither(fp) * u.p.w / max(a, 1e-4), 0.0), a); // over: I / a * a + scene * T; dithered at 8 bits\n"
	"}\n";

/*
 * The sun shafts' passes (gfx_metal.m's shaft_march, shaft_resolve,
 * shaft_comp), on the same layout with SU for PU
 */
static const char SHAFT_GLSL[] =
	"layout(std140, set = 0, binding = 0) uniform SU {\n"
	"  mat4 ivp;    // the scene's clip space to the world round the camera (the view's turn alone: no translation)\n"
	"  mat4 pvp;    // the world round last frame's camera to last frame's clip space\n"
	"  mat4 m[4];   // the zone's shadow cascades (world to the light's clip space)\n"
	"  vec4 cas[4]; // their reach from the camera, texel, depth range, valid\n"
	"  vec4 cam;    // the camera, world; w: how far the rays go\n"
	"  vec4 sun;    // toward the light, world; w: the shadows' strength (0..1)\n"
	"  vec4 sunc;   // its colour times the shafts' strength; w: the phase's g\n"
	"  vec4 p;      // density at the camera's height, its falloff with height, steps, this frame's jitter\n"
	"  vec4 vp;     // the scene's viewport in its target\n"
	"  vec4 lo;     // the small textures' size, 1 / size\n"
	"  vec4 hist;   // x: last frame's history is there and lines up; y: its weight; z: shafts_debug; w: an HDR scene\n"
	"  vec4 pcam;   // last frame's camera, world\n"
	"  // the fog volume (fog_modern with fog_volume): the air's own colour; x the lamps' halo density, y how far above the\n"
	"  // game's light its lantern hangs, z the ground fog's strength, w its noise's scale; the noise's drift (xyz) and w 1\n"
	"  // in the volume; the lamps' tiles (origin x, y, across, down; 0 none)\n"
	"  vec4 airc;\n"
	"  vec4 fv;\n"
	"  vec4 wind;\n"
	"  vec4 lt;\n"
	"  vec4 fs;   // x: how much of the air's sky light a sun shadow takes away (fog_shade)\n"
	"} u;\n"
	"layout(location = 0) in vec2 vuv;\n"
	"layout(location = 0) out vec4 oc;\n"
	"layout(set = 0, binding = 1) uniform sampler2D t0;\n"
	"#ifdef SHAFT_MARCH\n"
	"layout(location = 1) out float ot; // what gets through (the fog volume's)\n"
	"layout(set = 0, binding = 2) uniform sampler2DArrayShadow t1;\n" AIR_GLSL
	"#else\n"
	"layout(set = 0, binding = 2) uniform sampler2D t1;\n"
	"#endif\n"
	"layout(set = 0, binding = 3) uniform sampler2D t2;\n"
	"vec3 su_dir(vec2 fp, float d, out float dist) {\n"
	"  vec2 n = vec2((fp.x - u.vp.x) / u.vp.z * 2.0 - 1.0, 1.0 - (fp.y - u.vp.y) / u.vp.w * 2.0);\n"
	"  bool sky = d >= 0.99999;\n"
	"  vec4 w = u.ivp * vec4(n, sky ? 0.5 : d, 1.0);\n"
	"  vec3 v = w.xyz / w.w;\n"
	"  float l = length(v);\n"
	"  dist = sky ? u.cam.w : min(l, u.cam.w);\n"
	"  return v / max(l, 1e-4);\n"
	"}\n"
	"#if defined(SHAFT_MARCH)\n"
	"// low, smooth noise for the ground fog: value noise, two octaves, 0..1\n"
	"float su_hash(vec3 p) { return fract(sin(dot(p, vec3(127.1, 311.7, 74.7))) * 43758.5453); }\n"
	"float su_vnoise(vec3 x) {\n"
	"  vec3 i = floor(x), f = x - i; f = f * f * (3.0 - 2.0 * f);\n"
	"  return mix(mix(mix(su_hash(i), su_hash(i + vec3(1, 0, 0)), f.x), mix(su_hash(i + vec3(0, 1, 0)), su_hash(i + vec3(1, 1, 0)), f.x), f.y),\n"
	"             mix(mix(su_hash(i + vec3(0, 0, 1)), su_hash(i + vec3(1, 0, 1)), f.x), mix(su_hash(i + vec3(0, 1, 1)), su_hash(i + vec3(1, 1, 1)), f.x), f.y), f.z);\n"
	"}\n"
	"float su_ground(vec3 x) {\n"
	"  vec3 q = (x + u.wind.xyz) * u.fv.w;\n"
	"  return 0.65 * su_vnoise(q) + 0.35 * su_vnoise(q * 2.7 + 13.1);\n"
	"}\n"
	"float su_depth(vec2 fp) { return texelFetch(t0, ivec2(clamp(fp, u.vp.xy, u.vp.xy + u.vp.zw - 1.0)), 0).r; }\n"
	"// the ray to the surface (or as far as the rays go): steps spread as the square of their order, the first by this\n"
	"// pixel's jitter; the light in-scattered, each step lit where the cascades see the sun. In the fog volume the air's\n"
	"// own light too, the ground mist over the surface the ray ends on and the lamps' halos; ot what gets through\n"
	"void main() {\n"
	"  vec2 lp = floor(gl_FragCoord.xy);\n"
	"  vec2 fp = u.vp.xy + (lp + 0.5) * (u.vp.zw * u.lo.zw);\n"
	"  float dist, d0 = su_depth(fp);\n"
	"  vec3 dir = su_dir(fp, d0, dist);\n"
	"  bool vol = u.wind.w > 0.5, sky = d0 >= 0.99999;\n"
	"  // this texel's jitter: interleaved gradient noise (near blue), turned a golden ratio each frame\n"
	"  float j = fract(fract(52.9829189 * fract(dot(lp, vec2(0.06711056, 0.00583715)))) + u.p.w);\n"
	"  int n = int(u.p.z);\n"
	"  float g = u.sunc.w, mu = dot(dir, u.sun.xyz);\n"
	"  // the forward lobe held to 1 (at g 0.6 it is 2.5 looking into the sun: the low sun washed the whole view out)\n"
	"  float ph = min(0.25 * (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * mu, 1e-4), 1.5), 1.0);\n"
	"  float ray = 0.75 * (1.0 + mu * mu);\n"
	"  float T = 1.0, L = 0.0, ls = 0.0, lin = 0.0, llast = 1.0, A = 0.0;\n"
	"  int cur_c = 0, mat_c = -1;\n"
	"  vec3 cam_c = vec3(0.0), dir_c = vec3(0.0);\n"
	"  float inv_n = 1.0 / float(n), seg_k = 2.0 * dist * inv_n;\n"
	"  for (int i = 0; i < n; ++i) {\n"
	"    float f = (float(i) + j) * inv_n, t = dist * f * f, seg = seg_k * f;\n"
	"    float rho = u.p.x * exp(clamp(u.p.y * (dir.y * t), -10.0, 3.0)); // y down: above the camera thinner\n"
	"    float lit = 1.0, inr = 0.0;\n"
	"    while (cur_c < 4 && (u.cas[cur_c].w == 0.0 || t > u.cas[cur_c].x)) ++cur_c;\n"
	"    if (cur_c < 4) {\n"
	"      if (cur_c != mat_c) {\n"
	"        cam_c = (u.m[cur_c] * vec4(u.cam.xyz, 1.0)).xyz;\n"
	"        dir_c = mat3(u.m[cur_c]) * dir;\n"
	"        mat_c = cur_c;\n"
	"      }\n"
	"      vec3 h = cam_c + dir_c * t;\n"
	"      if (all(lessThan(abs(h.xy), vec2(0.995))) && h.z > 0.0 && h.z < 1.0)\n"
	"        lit = texture(t1, vec4(h.x * 0.5 + 0.5, 0.5 - h.y * 0.5, float(cur_c), h.z - 2e-4)), inr = 1.0;\n"
	"    }\n"
	"    ls += lit, lin += inr, llast = lit;\n"
	"    float a = rho * seg;\n"
	"    L += T * a * lit;\n"
	"    if (vol && !sky) A += T * a * (1.0 - u.fs.x * (1.0 - lit)); // the air's own light: the sky's, less in the sun's shadow\n"
	"    T *= exp(-a);\n"
	"  }\n"
	"  ot = sky ? 1.0 : T;\n"
	"  if (u.hist.z < 0.0) { oc = vec4(ls / float(n), lin / float(n), 0.0, dist); return; } // shafts_debug < 0\n"
	"  vec3 o = u.sunc.rgb * (L * ph);\n"
	"  if (vol && !sky) {\n"
	"    o += u.airc.rgb * (A * ray);\n"
	"    if (u.fv.z > 0.0) {\n"
	"      // the ground mist: a layer some 1.5 units deep over the surface this ray ends on (the ground taken as level\n"
	"      // there), in drifting patches; its depth along the ray in closed form, lit as the surface is - only over\n"
	"      // ground (the surface's facing from the depths beside it; up, y down: -y), not characters or walls\n"
	"      float sl = max(abs(dir.y), 0.2), H = 1.5;\n"
	"      vec3 P = u.cam.xyz + dir * dist;\n"
	"      vec2 fx = fp + vec2(u.vp.z * u.lo.z, 0.0), fy = fp + vec2(0.0, u.vp.w * u.lo.w);\n"
	"      float d1, d2;\n"
	"      vec3 r1 = su_dir(fx, su_depth(fx), d1), r2 = su_dir(fy, su_depth(fy), d2);\n"
	"      vec3 nn = cross(r1 * d1 - dir * dist, r2 * d2 - dir * dist);\n"
	"      float up = length(nn) > 1e-6 ? abs(normalize(nn).y) : 0.0;\n"
	"      float edge = clamp(1.0 - max(abs(d1 - dist), abs(d2 - dist)) / (0.05 * dist + 0.3), 0.0, 1.0); // (a silhouette's edge: no facing to trust)\n"
	"      float tm = u.fv.z * 0.12 * smoothstep(0.75, 0.95, up) * edge * smoothstep(0.3, 0.65, su_ground(P)) * (H / sl) * (1.0 - exp(-dist * sl / H));\n"
	"      float am = 1.0 - exp(-tm);\n"
	"      float sky_k = mix(1.0, 0.35 + 0.65 * llast, clamp(u.sun.w, 0.0, 1.0));\n"
	"      o += (u.airc.rgb * (ray * sky_k) + u.sunc.rgb * (ph * llast)) * (T * am);\n"
	"      T *= 1.0 - am;\n"
	"      ot = T;\n"
	"    }\n"
	"    if (u.lt.z > 0.0 && u.fv.x > 0.0) o += air_lamps(u.lt, fp, u.cam.xyz, dir, dist, u.fv.x, u.fv.y, u.p.x, u.p.y);\n"
	"  }\n"
	"  oc = vec4(any(isnan(o)) || any(isinf(o)) ? vec3(0.0) : o, dist);\n"
	"}\n"
	"#elif defined(SHAFT_RESOLVE)\n"
	"// over frames: this frame's march and last frame's result where this texel's point was then, clamped to this frame's\n"
	"// neighbours (no trails where the scene moved); t0 the scene's depth, t1 this frame's march, t2 last frame's\n"
	"void main() {\n"
	"  ivec2 p = ivec2(gl_FragCoord.xy), hi = ivec2(u.lo.xy) - 1;\n"
	"  vec4 c = texelFetch(t1, p, 0);\n"
	"  if (u.hist.x <= 0.0) { oc = c; return; }\n"
	"  vec3 mn = c.rgb, mx = c.rgb;\n"
	"  for (int k = 0; k < 9; ++k) {\n"
	"    if (k == 4) continue;\n"
	"    vec3 v = texelFetch(t1, clamp(p + ivec2(k % 3 - 1, k / 3 - 1), ivec2(0), hi), 0).rgb;\n"
	"    mn = min(mn, v), mx = max(mx, v);\n"
	"  }\n"
	"  vec2 fp = u.vp.xy + (vec2(p) + 0.5) * (u.vp.zw * u.lo.zw);\n"
	"  float dist;\n"
	"  vec3 dir = su_dir(fp, texelFetch(t0, ivec2(clamp(fp, u.vp.xy, u.vp.xy + u.vp.zw - 1.0)), 0).r, dist);\n"
	"  vec4 pc = u.pvp * vec4(u.cam.xyz + dir * c.a - u.pcam.xyz, 1.0);\n"
	"  if (pc.w <= 1e-4) { oc = c; return; }\n"
	"  vec2 uv = vec2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5);\n"
	"  if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) { oc = c; return; }\n"
	"  vec3 h = clamp(texture(t2, uv).rgb, mn, mx);\n"
	"  oc = vec4(mix(c.rgb, h, u.hist.y), c.a);\n"
	"}\n"
	"#else\n"
	"// onto the scene (screen-blended): the four small texels round each pixel, weighted by how near they are and how\n"
	"// alike in distance; t0 the scene's depth, t1 the resolved shafts, t2 what got through (the fog volume's)\n"
	"void main() {\n"
	"  vec2 fp = gl_FragCoord.xy;\n"
	"  float d0 = texelFetch(t0, ivec2(fp), 0).r, dist;\n"
	"  bool sky = d0 >= 0.99999;\n"
	"  if (sky) {\n"
	"    dist = u.cam.w;\n"
	"  } else {\n"
	"    vec2 n = vec2((fp.x - u.vp.x) / u.vp.z * 2.0 - 1.0, 1.0 - (fp.y - u.vp.y) / u.vp.w * 2.0);\n"
	"    vec4 w = u.ivp * vec4(n, d0, 1.0);\n"
	"    dist = min(length(w.xyz / w.w), u.cam.w);\n"
	"  }\n"
	"  vec2 h = (fp - u.vp.xy) * (u.lo.xy / u.vp.zw) - 0.5;\n"
	"  ivec2 b = ivec2(floor(h)), hi = ivec2(u.lo.xy) - 1;\n"
	"  vec2 fr = h - vec2(b);\n"
	"  vec3 sum = vec3(0.0); float ws = 0.0, tsum = 0.0;\n"
	"  for (int k = 0; k < 4; ++k) {\n"
	"    ivec2 o = ivec2(k & 1, k >> 1), q = clamp(b + o, ivec2(0), hi);\n"
	"    vec4 t = texelFetch(t1, q, 0);\n"
	"    float w = (o.x != 0 ? fr.x : 1.0 - fr.x) * (o.y != 0 ? fr.y : 1.0 - fr.y) + 1e-3;\n"
	"    w *= exp(-abs(t.a - dist) / (0.05 * dist + 0.5));\n"
	"    sum += t.rgb * w, ws += w;\n"
	"    if (u.wind.w > 0.5) tsum += texelFetch(t2, q, 0).r * w;\n"
	"  }\n"
	"  vec3 c = ws > 1e-6 ? sum / ws : vec3(0.0);\n"
	"  if (u.hist.z != 0.0) { oc = vec4(clamp(c * abs(u.hist.z), 0.0, 1.0), 1.0); return; } // shafts_debug: the term alone\n"
	"  if (u.wind.w > 0.5) { // the fog volume: the scene dimmed by the air, what it scatters added (premultiplied over)\n"
	"    float a = sky ? 0.0 : clamp(1.0 - (ws > 1e-6 ? tsum / ws : 1.0), 0.0, 1.0);\n"
	"    float r = u.hist.w > 0.0 ? 0.0 : (fract(sin(dot(fp, vec2(12.9898, 78.233))) * 43758.5453) - 0.5) / 255.0;\n"
	"    oc = vec4(max(c + r, 0.0), a);\n"
	"    return;\n"
	"  }\n"
	"  oc = u.hist.w > 0.0 ? vec4(max(c, 0.0), 1.0) : vec4(1.0 - exp(-max(c, 0.0)), 1.0); // an HDR scene: added as it is\n"
	"}\n"
	"#endif\n";

typedef struct PostU {
	float vp[4], src[4], bloom[4], dof[4], dof2[4], zp[4], aux[4];
} PostU;

/* The sun shafts' uniforms: SHAFT_GLSL's SU */
typedef struct ShaftU {
	float ivp[16], pvp[16], m[4][16], cas[4][4], cam[4], sun[4], sunc[4],
		p[4], vp[4], lo[4], hist[4], pcam[4];
	float airc[4], fv[4], wind[4], lt[4], fs[4];
} ShaftU;

/* The modern fog's uniforms: FOG_GLSL's FU */
typedef struct FogU {
	float ivp[16];
	float cam[4], sun[4], sunc[4], airc[4], p[4], vp[4], lt[4], dbg[4];
} FogU;

enum { POST_LEVELS = 6 };
static struct {
	int tried, ok;
	/* bloom levels: R11G11B10F if blendable, else RGBA16F */
	VkFormat lvl_fmt;
	VkPipeline pre, down, up, coc,
		gather; /* into the post's own textures */
	VkPipeline smarch,
		sresolve; /* sun shafts' march and temporal resolve */
	GfxTex *lvl[POST_LEVELS]; /* bloom levels, from half scene size */
	GfxTex *glow; /* the glow's draws at half scene size */
	GfxTex *glow_depth; /* half-res depth downsampled for post_glow */
	VkPipeline depth_half;
	VkFormat depth_half_fmt;
	int depth_half_stencil;
	GfxTex *h0,
		*h1; /* the depth of field at half size: colour and circle; gathered */
	GfxTex *sh,
		*shist[2]; /* the shafts at a third or a fifth of the size: this frame's march, the resolved two */
	GfxTex *sht; /* what gets through, as marched (the fog volume's) */
	int shist_at; /* which of shist[] the last frame wrote */
	uint64_t sh_serial; /* that frame (0: none) */
	float sh_pvp[16],
		sh_pcam[3]; /* its view's turn times projection, its camera */
	float focus; /* the focus distance (view z), eased */
	uint64_t focus_ns;
	/* Deferred HDR bloom fused into hdr_tone to skip a full-res F16 pass */
	GfxTex *bloom_tex;
	float bloom_scale;
	uint64_t bloom_serial;
} g_post;

/*
 * One pass's pipeline into fmt: the post's vertex function and POST_<name> (or
 * SHAFT_<name> from SHAFT_GLSL, FOG from FOG_GLSL), blended as fs_blend says
 */
static VkPipeline post_pipeline(const char *name, VkFormat fmt, int blend)
{
	int shaft = !strncmp(name, "SHAFT_", 6), fog = !strcmp(name, "FOG");
	char d[64];
	snprintf(d, sizeof d, "#define %s%s\n", shaft || fog ? "" : "POST_",
		 name);
	VkPipeline p = fs_pipeline(g_fx.vs, d,
				   shaft ? SHAFT_GLSL :
				   fog	 ? FOG_GLSL :
					   POST_GLSL,
				   g_fx_layout, fmt, blend,
				   VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
	if (!p)
		atomic_fetch_add(&g_failures, 1),
			fprintf(stderr, "[recomp] gfx: post effect %s failed\n",
				name);
	return p;
}

static int post_init(VkFormat scene_fmt)
{
	if (!g_post.tried) {
		g_post.tried = 1;
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(
			g_phys, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &fp);
		g_post.lvl_fmt =
			(fp.optimalTilingFeatures &
			 (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
			  VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) ==
					(VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
					 VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ?
				VK_FORMAT_B10G11R11_UFLOAT_PACK32 :
				VK_FORMAT_R16G16B16A16_SFLOAT;
		const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
		if (fs_init()) {
			g_post.pre =
				post_pipeline("BLOOM_PRE", g_post.lvl_fmt, 0);
			g_post.down =
				post_pipeline("BLOOM_DOWN", g_post.lvl_fmt, 0);
			g_post.up =
				post_pipeline("BLOOM_UP", g_post.lvl_fmt, 1);
			g_post.coc = post_pipeline("DOF_COC", F16, 0);
			g_post.gather = post_pipeline("DOF_GATHER", F16, 0);
			/*
			 * The march: two targets, the in-scatter and distance,
			 * and what gets through
			 */
			VkShaderModule fs = compile_with(
				"#define SHAFT_MARCH\n", SHAFT_GLSL, 1);
			if (fs) {
				static const VkDynamicState dyn[] = {
					VK_DYNAMIC_STATE_VIEWPORT,
					VK_DYNAMIC_STATE_SCISSOR
				};
				const VkFormat mf[2] = { F16,
							 VK_FORMAT_R16_SFLOAT };
				VkPipelineColorBlendAttachmentState b[2] = {
					fs_blend(0), fs_blend(0)
				};
				g_post.smarch = make_pipeline_n(
					g_fx.vs, fs, g_fx_layout, b, mf, 2,
					VK_FORMAT_UNDEFINED,
					VK_FORMAT_UNDEFINED,
					VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
					VK_POLYGON_MODE_FILL, dyn, 2, 0);
				vkDestroyShaderModule(g_dev, fs, NULL);
			}
			if (!g_post.smarch)
				atomic_fetch_add(&g_failures, 1),
					fprintf(stderr,
						"[recomp] gfx: post effect SHAFT_MARCH failed\n");
			g_post.sresolve =
				post_pipeline("SHAFT_RESOLVE", F16, 0);
		}
		g_post.ok = g_post.pre && g_post.down && g_post.up &&
			    g_post.coc && g_post.gather && g_post.smarch &&
			    g_post.sresolve;
	}
	if (!g_post.ok)
		return 0;
	for (int k = FP_BLOOM_COMP; k <= FP_SHAFT_DBG;
	     ++k) /* (onto the scene) */
		if (!fmt_pipe(scene_fmt, k))
			return 0;
	return 1;
}

static VkPipeline fmt_build(VkFormat f, int which)
{
	switch (which) {
	case FP_FX_COMP:
		return fx_pipeline("COMP", f);
	case FP_FX_AA:
		return fx_pipeline("FXAA", f);
	case FP_BLOOM_COMP:
		return post_pipeline("BLOOM_COMP", f, 2);
	case FP_BLOOM_ADD:
		return post_pipeline("BLOOM_COMP", f, 1);
	case FP_DOF_COMP:
		return post_pipeline("DOF_COMP", f, 3);
	case FP_SHAFT_COMP:
		return post_pipeline("SHAFT_COMP", f, 2);
	case FP_SHAFT_ADD:
		return post_pipeline("SHAFT_COMP", f, 1);
	case FP_SHAFT_DBG:
		return post_pipeline("SHAFT_COMP", f, 0);
	case FP_SHAFT_VOL:
		return post_pipeline("SHAFT_COMP", f, 4);
	case FP_FOG:
		return post_pipeline("FOG", f, 3);
	case FP_HDR_COPY:
		return post_pipeline("HDR_COPY", f, 0);
	case FP_GLOW: {
		static VkShaderModule vs;
		if (!vs)
			vs = compile_glsl(GLOW_GLSL, 0);
		VkPipeline p =
			fs_pipeline(vs, "", GLOW_GLSL, g_world.layout, f, 1,
				    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
		if (!p)
			fprintf(stderr, "[recomp] gfx: lamp glows failed\n");
		return p;
	}
	}
	return VK_NULL_HANDLE;
}

/*
 * One full-screen triangle into the first level of target (and target2 if not
 * NULL) within vp (x y w h). u is its uniforms (un bytes). t0..t2 (NULL: none)
 * each go through their sampler (VK_NULL_HANDLE: the linear one). lamps binds
 * AIR_GLSL's buffers: this frame's binned lamps, or an empty list. load keeps
 * what is there. Timed as pass.
 */
static void post_pass_x(GfxTex *target, GfxTex *target2, int load, VkPipeline p,
			const float *vp, const void *u, size_t un,
			GfxTex *const *in, const VkSampler *samp, int lamps,
			int pass)
{
	VkCommandBuffer tcb;
	VkViewport v = { vp[0], vp[1], vp[2], vp[3], 0, 1 };
	int ts;
	VkCommandBuffer cb;
	VkDescriptorBufferInfo bi[3];
	VkDescriptorImageInfo ii[3];
	VkWriteDescriptorSet w[6];
	uint32_t nw = 4;

	end_pass();
	tcb = cmd();
	for (int i = 0; i < 3; ++i)
		if (in[i])
			tex_transition(tcb, in[i],
				       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	ts = pass_open2(target, target2, 0, 0,
			load ? VK_ATTACHMENT_LOAD_OP_LOAD :
			       VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			&v, pass);
	cb = g_cb;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
	bi[0] = ring_put(u, un);
	desc_write(&w[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bi[0], NULL);
	for (int i = 0; i < 3; ++i) {
		GfxTex *t = in[i] ? in[i] : g_dummy2d;
		VkSampler s = samp && samp[i] ? samp[i] : g_lin_samp;

		ii[i] = (VkDescriptorImageInfo){
			s, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		desc_write(&w[1 + i], 1 + (uint32_t)i,
			   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, NULL,
			   &ii[i]);
		t->used = g_serial;
		t->rec = g_cb_index;
	}
	if (lamps) {
		int have = g_lamps.binned == g_serial && g_lamps.lb &&
			   g_lamps.tb;
		static const uint32_t none[16];
		bi[1] = have ? (VkDescriptorBufferInfo){ g_lamps.lb, g_lamps.lo,
							 g_lamps.lsz } :
			       ring_put(none, sizeof none);
		bi[2] = have ? (VkDescriptorBufferInfo){ g_lamps.tb, g_lamps.to,
							 g_lamps.tsz } :
			       bi[1];
		desc_write(&w[nw++], 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &bi[1], NULL);
		desc_write(&w[nw++], 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			   &bi[2], NULL);
	}
	p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fx_layout, 0, nw, w);
	vkCmdDraw(cb, 3, 1, 0, 0);
	pass_close(ts);
}

static void post_pass(GfxTex *target, int load, VkPipeline p, const float *vp,
		      const void *u, size_t un, GfxTex *const *in,
		      const VkSampler *samp, int pass)
{
	post_pass_x(target, NULL, load, p, vp, u, un, in, samp, 0, pass);
}

/*
 * The modern fog (fog_modern; FOG_GLSL, see gfx_metal.m's scene_fog), over the
 * finished scene before the shafts, depth of field and bloom. Density comes
 * from the game's fog end (about 4% of a point's light left there) times
 * fog_density, thinning with height by fog_thin. Indoors (a zone's fixed light)
 * it is a light dust. With the sun's cascades (fog_volume) the shafts' march
 * draws it instead, as one shadowed volume.
 */

/*
 * The fog's fixed height in the world (y down): the player's feet on arrival in
 * a zone, kept until they jump far (zone change, teleport). So the haze and
 * ground mist stay put as the player climbs or descends.
 */
static float fog_ref(void)
{
	static float ref, last[3];
	static int set;
	if (g_fx.has_focus) {
		float dx = g_fx.focus[0] - last[0],
		      dy = g_fx.focus[1] - last[1],
		      dz = g_fx.focus[2] - last[2];
		if (!set || dx * dx + dy * dy + dz * dz > 60.0f * 60.0f)
			ref = g_fx.focus[1], set = 1;
		memcpy(last, g_fx.focus, sizeof last);
	}
	return set ? ref : 0.0f;
}

/*
 * The haze's density at the camera's height, from its density at the fixed
 * height and its thinning upward
 */
static float fog_at_cam(float sigma, float cam_y)
{
	float e =
		fminf(fmaxf(g_fxs.fog_thin * (cam_y - fog_ref()), -3.0f), 3.0f);
	return sigma * expf(e);
}

/* The haze's density at the fixed height */
static float fog_sigma(const GfxScene *s)
{
	float fog_end = s->fog[2] != 0.0f && s->fog[1] > 1.0f ? s->fog[1] :
								600.0f;
	fog_end = fminf(fmaxf(fog_end, 20.0f), 3000.0f);
	float k = fmaxf(g_fxs.fog_density, 0.0f) * 3.2f /
		  fog_end; /* exp(-3.2): 4% */
	return k * (g_fixed_light ? 0.15f : 1.0f);
}

/*
 * The air's own color: the game's fog color, a little cooler and brighter where
 * the sky lights it
 */
static void fog_air(const GfxScene *s, float *airc)
{
	const float *fc = s->fogcolor;
	float lum = 0.2126f * fc[0] + 0.7152f * fc[1] + 0.0722f * fc[2];
	static const float cool[3] = { 0.88f, 0.97f, 1.18f };
	for (int c = 0; c < 3; ++c)
		airc[c] = fmaxf(fc[c] * 0.7f + lum * cool[c] * 0.3f, 0.0f);
}

/*
 * The lamps' tiles for the fog's halos (origin x, y, across, down). 0 when
 * none.
 */
static int fog_lamp_tiles(float *lt)
{
	if (g_fxs.scene_lamps <= 0.0f || g_lamps.binned != g_serial ||
	    !g_lamps.lb || !g_lamps.tb)
		return 0;
	lt[0] = g_lamps.lu[0], lt[1] = g_lamps.lu[1], lt[2] = g_lamps.lu[4],
	lt[3] = g_lamps.lu[5];
	return 1;
}

/* The sun's cascades this frame, to shade the shafts and the fog volume */
static int sun_cascades(void)
{
	return g_shd.zmap && g_shd.cframe == g_serial &&
	       g_shd.u.dir[3] > 0.0f && g_shd.u.info[0] > 0.0f &&
	       g_shd.u.info[2] > 0.0f;
}

/*
 * Whether the fog is the shafts' volume this frame (fog_modern, fog_volume and
 * the cascades), else scene_fog's pass
 */
static int fog_volume_on(void)
{
	return g_fxs.fog_modern > 0.0f && g_fxs.fog_volume > 0.0f &&
	       sun_cascades();
}

static void scene_fog(GfxTex *color, const GfxScene *s)
{
	if (g_fxs.fog_modern <= 0.0f || s->proj[11] == 0.0f || fog_volume_on())
		return;
	GfxTex *ct = color, *depth = color->depth_world ? color->depth_world :
							  color->depth_seen;
	if (!depth || depth->w != ct->w || depth->h != ct->h ||
	    !post_init(ct->vf))
		return;
	VkPipeline pipe = fmt_pipe(ct->vf, FP_FOG);
	if (!pipe)
		return;
	int hdr = ct->vf == VK_FORMAT_R16G16B16A16_SFLOAT;
	float Vr[16], VP[16], iv[16];
	memcpy(Vr, s->view, 64);
	Vr[12] = Vr[13] = Vr[14] = 0.0f;
	gfx_mat_mul(VP, Vr, s->proj);
	FogU u;
	memset(&u, 0, sizeof u);
	if (!gfx_mat_inverse(u.ivp, VP) || !gfx_mat_inverse(iv, s->view))
		return;
	float vx = (float)s->vp[0], vy = (float)s->vp[1], vw = (float)s->vp[2],
	      vh = (float)s->vp[3];
	if (vw < 16 || vh < 16 || vx + vw > ct->w || vy + vh > ct->h)
		vx = vy = 0, vw = (float)ct->w, vh = (float)ct->h;
	float fog_end = s->fog[2] != 0.0f && s->fog[1] > 1.0f ? s->fog[1] :
								600.0f;
	u.cam[0] = iv[12], u.cam[1] = iv[13], u.cam[2] = iv[14],
	u.cam[3] = fminf(fmaxf(fog_end, 20.0f), 3000.0f) * 1.5f;
	/*
	 * Toward the sun (or moon) in world space. The scene's is in camera
	 * space.
	 */
	float sd[3] = { 0, -1, 0 };
	if (s->sun_dir[3] != 0.0f)
		for (int j = 0; j < 3; ++j)
			sd[j] = s->sun_dir[0] * iv[j] +
				s->sun_dir[1] * iv[4 + j] +
				s->sun_dir[2] * iv[8 + j];
	float sl = sqrtf(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
	for (int j = 0; j < 3; ++j)
		u.sun[j] = sl > 1e-4f ? sd[j] / sl : 0.0f;
	u.sun[3] = 0.6f;
	/*
	 * The sun's forward scattering in its own color. None with the shafts
	 * on, since theirs is shadowed.
	 */
	fog_air(s, u.airc);
	int shafts = g_fxs.post_shafts > 0.0f && g_shd.zmap &&
		     g_shd.cframe == g_serial && g_shd.u.dir[3] > 0.0f;
	float up = fmaxf(-u.sun[1], 0.0f), low = 1.0f - up;
	for (int c = 0; c < 3; ++c)
		u.sunc[c] = shafts || s->sun_dir[3] == 0.0f ?
				    0.0f :
				    fmaxf(s->sun_color[c], 0.0f) *
					    (0.15f + 0.6f * low * low);
	/* The mist round a lamp uses its own density, not the haze's. */
	u.p[0] = fog_at_cam(fog_sigma(s), u.cam[1]),
	u.p[1] = fmaxf(g_fxs.fog_thin, 0.0f),
	u.p[2] = fmaxf(g_fxs.fog_lamps, 0.0f) * 0.05f;
	u.p[3] = hdr ? 0.0f : 1.0f / 255.0f;
	u.vp[0] = vx, u.vp[1] = vy, u.vp[2] = vw, u.vp[3] = vh;
	fog_lamp_tiles(u.lt);
	u.dbg[0] = g_fxs.fog_debug, u.dbg[1] = g_fxs.fog_lamp_lift;
	flush_pass();
	GfxTex *in[3] = { depth, NULL, NULL };
	VkSampler ns[3] = { g_near_samp, VK_NULL_HANDLE, VK_NULL_HANDLE };
	float fv[4] = { vx, vy, vw, vh };
	post_pass_x(ct, NULL, 1, pipe, fv, &u, sizeof u, in, ns, 1,
		    GFX_PASS_POST_SHAFTS);
}

/*
 * The sun shafts (post_shafts; see gfx_metal.m). The sun's or moon's light
 * scattered toward the eye along each pixel's ray, through haze as thick as the
 * game's fog says, where the scene renderer's zone shadow cascades see the
 * light. With the modern fog's volume (fog_volume_on) it is the fog itself,
 * marched the same way. It needs the scene renderer's shadows (scene 1 or 2,
 * scene_shadows). Without them, or indoors, it stays off.
 */
static void post_shafts(GfxTex *color, const GfxScene *s, GfxTex *depth,
			float vx, float vy, float vw, float vh)
{
	if (!sun_cascades()) {
		g_post.sh_serial = 0;
		return;
	}
	float Vr[16], VP[16];
	memcpy(Vr, s->view, 64);
	Vr[12] = Vr[13] = Vr[14] = 0.0f;
	gfx_mat_mul(VP, Vr, s->proj);
	ShaftU u;
	memset(&u, 0, sizeof u);
	if (!gfx_mat_inverse(u.ivp, VP))
		return;
	int q = g_fxs.shafts_q >= 1.5f ? 2 : 1, div = q == 2 ? 3 : 5;
	uint32_t lw = (uint32_t)(vw / div), lh = (uint32_t)(vh / div);
	lw = lw ? lw : 1, lh = lh ? lh : 1;
	const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
	if (!fx_tex(&g_post.sh, F16, lw, lh, GFX_USE_RT, 1) ||
	    !fx_tex(&g_post.sht, VK_FORMAT_R16_SFLOAT, lw, lh, GFX_USE_RT, 1) ||
	    !fx_tex(&g_post.shist[0], F16, lw, lh, GFX_USE_RT, 1) ||
	    !fx_tex(&g_post.shist[1], F16, lw, lh, GFX_USE_RT, 1))
		return;
	memcpy(u.m, g_shd.u.m, sizeof u.m),
		memcpy(u.cas, g_shd.u.cas, sizeof u.cas);
	/* The haze: as thick as the game's fog, thicker the nearer its end */
	float fog_end = s->fog[2] != 0.0f && s->fog[1] > 1.0f ? s->fog[1] :
								1000.0f;
	fog_end = fminf(fmaxf(fog_end, 30.0f), 3000.0f);
	memcpy(u.cam, g_shd.u.cam, 12);
	u.cam[3] = fminf(fmaxf(g_fxs.shafts_dist, 10.0f), fog_end * 1.5f);
	memcpy(u.sun, g_shd.u.dir, 12),
		u.sun[3] = fminf(fmaxf(g_shd.u.info[2], 0.0f),
				 1.0f); /* (the ground mist's shade) */
	/*
	 * The light: this frame's sun (or moon) color, as strong as the shadows
	 * are drawn, strongest with the light low
	 */
	float sc[3] = { 1.0f, 0.95f, 0.85f };
	if (s->sun_dir[3] != 0.0f)
		sc[0] = s->sun_color[0], sc[1] = s->sun_color[1],
		sc[2] = s->sun_color[2];
	float up = fmaxf(-u.sun[1], 0.0f), low = 1.0f - up;
	float k =
		g_fxs.post_shafts * g_shd.u.info[2] *
		(0.35f +
		 0.65f * low *
			 low); /* at most 1: 1.5 is too strong at dawn, dusk */
	for (int c = 0; c < 3; ++c)
		u.sunc[c] = fmaxf(sc[c], 0.0f) * k;
	u.sunc[3] = fminf(fmaxf(g_fxs.shafts_g, 0.0f), 0.95f);
	u.p[0] = fmaxf(g_fxs.shafts_density, 0.0f) * 2.0f / fog_end,
	u.p[1] = 0.02f, u.p[2] = q == 2 ? 16.0f : 10.0f;
	if (g_fxs.fog_modern >
	    0.0f) /* one air: the modern fog's density and falloff */
		u.p[0] = fog_at_cam(fog_sigma(s), u.cam[1]) *
			 fmaxf(g_fxs.shafts_density, 0.0f),
		u.p[1] = fmaxf(g_fxs.fog_thin, 0.0f);
	int vol = fog_volume_on();
	if (vol) {
		/*
		 * The fog volume: the air's own light, the ground fog's drift,
		 * the lamps. The sun's in-scatter is the fog's when the shafts
		 * are off. It reaches the fog's far limit, not the shafts'
		 * reach.
		 */
		fog_air(s, u.airc);
		if (g_fxs.post_shafts <= 0.0f)
			for (int c = 0; c < 3; ++c)
				u.sunc[c] = fmaxf(sc[c], 0.0f) *
					    g_shd.u.info[2] *
					    (0.15f + 0.6f * low * low);
		u.p[0] = fog_at_cam(fog_sigma(s), u.cam[1]);
		u.cam[3] = fog_end * 1.5f;
		u.fv[0] = fmaxf(g_fxs.fog_lamps, 0.0f) * 0.05f,
		u.fv[1] = g_fxs.fog_lamp_lift;
		/*
		 * Weather: fog lies thick on the ground, rain and snow raise
		 * some, wind and gales thin it and blow it along.
		 */
		float wm = g_weather == 3 ? 2.0f :
			   g_weather == 6 || g_weather == 7 || g_weather == 12 ?
					    1.8f :
			   g_weather == 10		      ? 0.6f :
			   g_weather == 11 || g_weather == 13 ? 0.35f :
								1.0f;
		float ws = g_weather == 10 ? 3.0f :
			   g_weather == 11 || g_weather == 13 ||
					   g_weather == 7 ?
					     6.0f :
					     1.0f;
		u.fv[2] = fmaxf(g_fxs.fog_ground, 0.0f) * wm,
		u.fv[3] = 1.0f / fmaxf(g_fxs.fog_ground_size, 1.0f);
		/* noise offset, kept so speed changes don't jump */
		static double drift, last_t;
		double t = (double)gfx_now_ns() * 1e-9,
		       dt = last_t > 0.0 ? fmin(t - last_t, 0.25) : 0.0;
		last_t = t,
		drift = fmod(drift + dt * fmaxf(g_fxs.fog_drift, 0.0f) * ws,
			     4096.0);
		u.wind[0] = (float)drift, u.wind[1] = 0.0f,
		u.wind[2] = (float)(drift * 0.6), u.wind[3] = 1.0f;
		u.fs[0] = fminf(fmaxf(g_fxs.fog_shade, 0.0f), 1.0f) *
			  fminf(fmaxf(g_shd.u.info[2], 0.0f),
				1.0f); /* (as strong as the shadows) */
		fog_lamp_tiles(u.lt);
	}
	u.p[3] = (float)fmod((double)g_serial * 0.6180339887, 1.0);
	u.vp[0] = vx, u.vp[1] = vy, u.vp[2] = vw, u.vp[3] = vh;
	u.lo[0] = (float)lw, u.lo[1] = (float)lh, u.lo[2] = 1.0f / (float)lw,
	u.lo[3] = 1.0f / (float)lh;
	/*
	 * Last frame's, if it was the frame before at this size and the camera
	 * did not jump
	 */
	float jx = u.cam[0] - g_post.sh_pcam[0],
	      jy = u.cam[1] - g_post.sh_pcam[1],
	      jz = u.cam[2] - g_post.sh_pcam[2];
	int have = g_post.sh_serial && g_post.sh_serial + 1 == g_serial &&
		   jx * jx + jy * jy + jz * jz < 25.0f && !cam_cut();
	memcpy(u.pvp, g_post.sh_pvp, 64), memcpy(u.pcam, g_post.sh_pcam, 12);
	u.hist[0] = have && g_fxs.shafts_debug >= 0.0f ? 1.0f : 0.0f,
	u.hist[1] = fminf(fmaxf(g_fxs.shafts_temporal, 0.0f), 0.97f),
	u.hist[2] = g_fxs.shafts_debug;
	u.hist[3] = color->vf == VK_FORMAT_R16G16B16A16_SFLOAT ? 1.0f : 0.0f;
	GfxTex *prev = g_post.shist[g_post.shist_at],
	       *out = g_post.shist[g_post.shist_at ^ 1];
	float lv[4] = { 0, 0, (float)lw, (float)lh };
	GfxTex *march_in[3] = { depth, g_shd.zmap, NULL };
	VkSampler march_s[3] = { g_near_samp, g_cmp_samp, VK_NULL_HANDLE };
	post_pass_x(g_post.sh, g_post.sht, 0, g_post.smarch, lv, &u, sizeof u,
		    march_in, march_s, 1, GFX_PASS_POST_SHAFTS);
	GfxTex *res_in[3] = { depth, g_post.sh, prev };
	VkSampler res_s[3] = { g_near_samp, g_near_samp, VK_NULL_HANDLE };
	post_pass(out, 0, g_post.sresolve, lv, &u, sizeof u, res_in, res_s,
		  GFX_PASS_POST_SHAFTS);
	GfxTex *comp_in[3] = { depth, out, g_post.sht };
	VkSampler comp_s[3] = { g_near_samp, g_near_samp, g_near_samp };
	float fv[4] = { vx, vy, vw, vh };
	VkPipeline comp = fmt_pipe(color->vf, u.hist[2] != 0.0f ? FP_SHAFT_DBG :
					      vol		? FP_SHAFT_VOL :
					      u.hist[3] > 0.0f ? FP_SHAFT_ADD :
								 FP_SHAFT_COMP);
	if (comp)
		post_pass(color, 1, comp, fv, &u, sizeof u, comp_in, comp_s,
			  GFX_PASS_POST_SHAFTS);
	g_post.shist_at ^= 1, g_post.sh_serial = g_serial;
	memcpy(g_post.sh_pvp, VP, 64), memcpy(g_post.sh_pcam, u.cam, 12);
}

static VkPipeline glow_depth_pipeline(VkFormat df, int stencil)
{
	VkShaderModule fs;
	VkPipeline p = VK_NULL_HANDLE;

	if (g_post.depth_half && g_post.depth_half_fmt == df &&
	    g_post.depth_half_stencil == stencil)
		return g_post.depth_half;
	fs = compile_with("#define POST_DEPTH_HALF\n", POST_GLSL, 1);
	if (fs && g_fx.vs) {
		static const VkDynamicState dyn[] = {
			VK_DYNAMIC_STATE_VIEWPORT,
			VK_DYNAMIC_STATE_SCISSOR,
			VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
			VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
			VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
		};

		p = make_pipeline(g_fx.vs, fs, g_fx_layout, NULL,
				  VK_FORMAT_UNDEFINED, df,
				  stencil ? df : VK_FORMAT_UNDEFINED,
				  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
				  VK_POLYGON_MODE_FILL, dyn, 5, 0);
	}
	if (fs)
		vkDestroyShaderModule(g_dev, fs, NULL);
	if (p) {
		g_post.depth_half = p;
		g_post.depth_half_fmt = df;
		g_post.depth_half_stencil = stencil;
	}
	return p;
}

/*
 * Draws the glow's records (glow_new) again onto black at half resolution over
 * a downsampled copy of the scene's depth. 0 when there were none.
 */
static int post_glow(GfxTex *color)
{
	GfxTex *dtex = NULL;
	VkImageView depth = VK_NULL_HANDLE;
	int stencil = 0;
	uint32_t n = 0;
	uint32_t gw, gh;
	VkCommandBuffer cb;
	GfxTex *use_dtex = NULL;
	VkImageView use_depth = VK_NULL_HANDLE;
	VkRenderingAttachmentInfo ca = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	VkRenderingAttachmentInfo da = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	int ts;
	float sx, sy;
	VkPipeline bound = VK_NULL_HANDLE;
	VkViewport cur_vp = { 0 };
	VkRect2D cur_sc = { { 0, 0 }, { 0, 0 } };
	VkCompareOp cur_zfunc = VK_COMPARE_OP_MAX_ENUM;
	VkCullModeFlags cur_cull = (VkCullModeFlags)~0u;
	VkPrimitiveTopology cur_topo = VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
	VkBuffer cur_ib = VK_NULL_HANDLE;
	VkDeviceSize cur_ioff = 0;
	VkIndexType cur_itype = VK_INDEX_TYPE_MAX_ENUM;
	int cur_ztest = -1, cur_zbias = INT_MIN;
	int cur_vp_set = 0, cur_sc_set = 0;

	for (uint32_t i = 0; i < g_nglows; ++i) {
		if (g_glows[i].rt == color && g_glows[i].fmt == color->vf) {
			if (!n++) {
				dtex = g_glows[i].depth_tex;
				depth = g_glows[i].depth;
				stencil = g_glows[i].stencil;
			}
		}
	}
	gw = (color->w + 1) / 2;
	gh = (color->h + 1) / 2;
	if (!n || !fx_tex(&g_post.glow, color->vf, gw, gh, GFX_USE_RT, 1))
		return 0;
	end_pass();
	gpu_sync();
	cb = g_cb;
	if (dtex &&
	    fx_tex(&g_post.glow_depth, dtex->vf, gw, gh, GFX_USE_DEPTH, 1)) {
		VkPipeline dp = glow_depth_pipeline(dtex->vf, stencil);

		if (dp) {
			VkImageLayout dl;
			VkPipelineStageFlags2 ds =
				VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
				VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
			VkAccessFlags2 dac =
				VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
				VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			VkRenderingAttachmentInfo dda = {
				VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
			};
			VkRenderingInfo dri = {
				VK_STRUCTURE_TYPE_RENDERING_INFO
			};
			VkViewport dv = { 0, 0, (float)gw, (float)gh, 0, 1 };
			VkRect2D dsc = { { 0, 0 }, { gw, gh } };
			PostU pu;
			VkDescriptorBufferInfo pbi;
			VkImageLayout ro =
				VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			VkDescriptorImageInfo pii[3] = {
				{ g_near_samp, dtex->view, ro },
				{ g_lin_samp, g_dummy2d->view, ro },
				{ g_lin_samp, g_dummy2d->view, ro },
			};
			VkWriteDescriptorSet pw[4];
			VkDescriptorType dt =
				VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			int dts;

			dl = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			tex_transition(cb, dtex, ro,
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
			tex_transition(cb, g_post.glow_depth, dl, ds, dac);
			dda.imageView =
				attachment_view(g_post.glow_depth, 0, 0);
			dda.imageLayout = dl;
			dda.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			dda.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			dri.renderArea.extent.width = gw;
			dri.renderArea.extent.height = gh;
			dri.layerCount = 1;
			dri.pDepthAttachment = &dda;
			if (stencil)
				dri.pStencilAttachment = &dda;
			dts = ts_begin(cb, GFX_PASS_POST_BLOOM);
			vkCmdBeginRendering(cb, &dri);
			vkCmdSetViewport(cb, 0, 1, &dv);
			vkCmdSetScissor(cb, 0, 1, &dsc);
			vkCmdSetDepthTestEnable(cb, VK_TRUE);
			vkCmdSetDepthWriteEnable(cb, VK_TRUE);
			vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					  dp);
			memset(&pu, 0, sizeof(pu));
			pbi = ring_put(&pu, sizeof(pu));
			desc_write(&pw[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
				   &pbi, NULL);
			for (int k = 0; k < 3; ++k)
				desc_write(&pw[1 + k], 1 + (uint32_t)k, dt,
					   NULL, &pii[k]);
			p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_fx_layout,
			       0, 4, pw);
			vkCmdDraw(cb, 3, 1, 0, 0);
			vkCmdEndRendering(cb);
			ts_end(cb, dts);
			dtex->used = g_serial;
			dtex->rec = g_cb_index;
			use_dtex = g_post.glow_depth;
			use_depth = attachment_view(use_dtex, 0, 0);
		}
	}
	tex_transition(cb, g_post.glow,
		       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		       VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		       VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
			       VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	if (use_dtex) {
		VkImageLayout dl =
			VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		VkPipelineStageFlags2 ds =
			VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
			VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
		VkAccessFlags2 dac =
			VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
			VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		tex_transition(cb, use_dtex, dl, ds, dac);
	}
	ca.imageView = attachment_view(g_post.glow, 0, 0);
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	da.imageView = use_depth;
	da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	ri.renderArea.extent.width = gw;
	ri.renderArea.extent.height = gh;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &ca;
	if (use_depth) {
		ri.pDepthAttachment = &da;
		if (stencil)
			ri.pStencilAttachment = &da;
	}
	ts = ts_begin(cb, GFX_PASS_POST_BLOOM);
	vkCmdBeginRendering(cb, &ri);
	vkCmdSetStencilTestEnable(cb, VK_FALSE);
	vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
			  VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
			  VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
	vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
	vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
	vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
	vkCmdSetFrontFace(cb, VK_FRONT_FACE_CLOCKWISE);
	vkCmdSetDepthWriteEnable(cb, VK_FALSE);
	sx = (float)gw / (float)color->w;
	sy = (float)gh / (float)color->h;
	for (uint32_t i = 0; i < g_nglows; ++i) {
		Glow *g = &g_glows[i];
		VkViewport vp;
		VkRect2D sc;
		int zt;
		VkWriteDescriptorSet w[B_COUNT];

		if (g->rt != color || g->depth != depth ||
		    g->fmt != color->vf || g->stale)
			continue;
		if (g->pipe != bound) {
			vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
					  g->pipe);
			bound = g->pipe;
		}
		vp = g->vp;
		vp.x *= sx;
		vp.y *= sy;
		vp.width *= sx;
		vp.height *= sy;
		if (!cur_vp_set || memcmp(&vp, &cur_vp, sizeof(vp)) != 0) {
			vkCmdSetViewport(cb, 0, 1, &vp);
			cur_vp = vp;
			cur_vp_set = 1;
		}
		sc.offset.x = (int32_t)floorf((float)g->sc.offset.x * sx);
		sc.offset.y = (int32_t)floorf((float)g->sc.offset.y * sy);
		sc.extent.width =
			(uint32_t)ceilf((float)g->sc.extent.width * sx);
		sc.extent.height =
			(uint32_t)ceilf((float)g->sc.extent.height * sy);
		if (sc.offset.x < 0)
			sc.offset.x = 0;
		if (sc.offset.y < 0)
			sc.offset.y = 0;
		if ((uint32_t)sc.offset.x + sc.extent.width > gw)
			sc.extent.width = (uint32_t)sc.offset.x < gw ?
						  gw - (uint32_t)sc.offset.x :
						  0;
		if ((uint32_t)sc.offset.y + sc.extent.height > gh)
			sc.extent.height = (uint32_t)sc.offset.y < gh ?
						   gh - (uint32_t)sc.offset.y :
						   0;
		if (!cur_sc_set || memcmp(&sc, &cur_sc, sizeof(sc)) != 0) {
			vkCmdSetScissor(cb, 0, 1, &sc);
			cur_sc = sc;
			cur_sc_set = 1;
		}
		zt = use_depth && g->ztest;
		if (zt != cur_ztest) {
			vkCmdSetDepthTestEnable(cb, zt ? VK_TRUE : VK_FALSE);
			cur_ztest = zt;
		}
		if (g->zfunc != cur_zfunc) {
			vkCmdSetDepthCompareOp(cb, g->zfunc);
			cur_zfunc = g->zfunc;
		}
		if (g->cull != cur_cull) {
			vkCmdSetCullMode(cb, g->cull);
			cur_cull = g->cull;
		}
		if (g->zbias != cur_zbias) {
			vkCmdSetDepthBiasEnable(cb,
						g->zbias ? VK_TRUE : VK_FALSE);
			vkCmdSetDepthBias(cb, -(float)g->zbias, 0.0f,
					  -(float)g->zbias * 0.5f);
			cur_zbias = g->zbias;
		}
		if (g->topo != cur_topo) {
			vkCmdSetPrimitiveTopology(cb, g->topo);
			cur_topo = g->topo;
		}
		for (uint32_t k = 0; k < g->nw; ++k) {
			const GlowBind *b = &g_glow_binds[g->bind + k];
			int buf = b->type ==
					  VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
				  b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;

			desc_write(&w[k], b->binding, b->type,
				   buf ? &b->b : NULL, buf ? NULL : &b->i);
		}
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, g->nw,
		       w);
		if (g->indexed) {
			if (g->ib != cur_ib || g->ioff != cur_ioff ||
			    g->itype != cur_itype) {
				vkCmdBindIndexBuffer(cb, g->ib, g->ioff,
						     g->itype);
				cur_ib = g->ib;
				cur_ioff = g->ioff;
				cur_itype = g->itype;
			}
			vkCmdDrawIndexed(cb, g->n, 1, 0, 0, 0);
		} else {
			vkCmdDraw(cb, g->n, 1, g->vstart, 0);
		}
	}
	vkCmdEndRendering(cb);
	ts_end(cb, ts);
	g_bound = VK_NULL_HANDLE;
	g_dyn.valid = 0;
	g_post.glow->used = g_serial;
	g_post.glow->rec = g_cb_index;
	if (use_dtex) {
		use_dtex->used = g_serial;
		use_dtex->rec = g_cb_index;
	}
	return 1;
}

/*
 * Lets go of the textures of effects turned off, once the frames that drew with
 * them are done.
 */
static void post_release(int bloom, int dof, int shafts)
{
	if (!bloom) {
		for (int i = 0; i < POST_LEVELS; ++i)
			gfx_tex_destroy(g_post.lvl[i]), g_post.lvl[i] = NULL;
		gfx_tex_destroy(g_post.glow);
		g_post.glow = NULL;
		gfx_tex_destroy(g_post.glow_depth);
		g_post.glow_depth = NULL;
	}
	if (!dof)
		gfx_tex_destroy(g_post.h0), gfx_tex_destroy(g_post.h1),
			g_post.h0 = g_post.h1 = NULL;
	if (!shafts)
		gfx_tex_destroy(g_post.sh), gfx_tex_destroy(g_post.sht),
			gfx_tex_destroy(g_post.shist[0]),
			gfx_tex_destroy(g_post.shist[1]),
			g_post.sh = g_post.sht = g_post.shist[0] =
				g_post.shist[1] = NULL;
}

static int hdr_active(const GfxTex *color);

static void post_effects(GfxTex *color, const GfxScene *s)
{
	int bloom = g_fxs.post_bloom > 0.0f, dof = g_fxs.post_dof > 0.0f,
	    shafts = g_fxs.post_shafts > 0.0f;
	int glows = g_fxs.scene_lamps > 0.0f && g_fxs.scene_lamp_glow > 0.0f &&
		    g_lamps.binned == g_serial;
	int vol = fog_volume_on();

	g_post.bloom_serial = 0;
	g_post.bloom_tex = NULL;
	post_release(
		bloom, dof,
		shafts ||
			(g_fxs.fog_modern > 0.0f &&
			 g_fxs.fog_volume >
				 0.0f)); /* the volume: the shafts' textures */
	if (!bloom && !dof && !shafts && !glows && !vol) {
		g_post.sh_serial = 0;
		return;
	}
	flush_pass();
	cam_cut_note(s->view);
	GfxTex *ct = color, *depth = color->depth_world ? color->depth_world :
							  color->depth_seen;
	if (!post_init(ct->vf))
		return;
	float vx = (float)s->vp[0], vy = (float)s->vp[1], vw = (float)s->vp[2],
	      vh = (float)s->vp[3];
	if (vw < 16 || vh < 16 || vx + vw > ct->w || vy + vh > ct->h)
		vx = vy = 0, vw = (float)ct->w, vh = (float)ct->h;
	float minz, maxz;
	memcpy(&minz, &s->vp[4], 4);
	memcpy(&maxz, &s->vp[5], 4);
	if (maxz <= minz)
		minz = 0, maxz = 1;
	int full_depth = depth && depth->w == ct->w && depth->h == ct->h;
	/*
	 * Texel step down per step across: the scene's square stretched to the
	 * screen's shape (the projection's aspect), so a blur is round on
	 * screen
	 */
	float aspect = s->proj[0] != 0.0f ? fabsf(s->proj[5] / s->proj[0]) :
					    1.0f;
	PostU u = { { vx, vy, vw, vh },
		    { 0 },
		    { 0 },
		    { 0 },
		    { 0 },
		    { s->proj[10], s->proj[14], minz, maxz },
		    { aspect * vh / vw, 0, 0, 0 } };
	u.dof2[1] = s->proj[11] < 0.0f ? -1.0f : 1.0f, u.dof2[2] = POST_LEVELS,
	u.dof2[3] = fmaxf(g_fxs.bloom_radius, 0.0f);
	uint32_t hw = (uint32_t)(vw + 1) / 2, hh = (uint32_t)(vh + 1) / 2;
	float fv[4] = { vx, vy, vw, vh };
	if (glows && full_depth && s->proj[11] != 0.0f)
		post_lamp_glows(color, s, depth, vx, vy, vw, vh);
	if ((shafts || vol) && full_depth && s->proj[11] != 0.0f)
		post_shafts(color, s, depth, vx, vy, vw,
			    vh); /* before DOF, bloom and the fog volume */
	else
		g_post.sh_serial = 0;
	const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
	if (dof && full_depth && s->proj[11] != 0.0f) {
		/*
		 * The focus: the player's distance along the view (or
		 * dof_focus), eased over about 0.2 s. A jump (new place, camera
		 * cut) is taken at once.
		 */
		float want = g_fxs.dof_focus > 0.0f ? g_fxs.dof_focus : 0.0f;
		if (want <= 0.0f && g_fx.has_focus) {
			const float *V = s->view;
			const float *p = g_fx.focus;
			want = fabsf(p[0] * V[2] + p[1] * V[6] + p[2] * V[10] +
				     V[14]);
		}
		if (!(want > 0.5f) ||
		    !isfinite(want)) /* no player, or first person */
			want = g_post.focus > 0.5f && isfinite(g_post.focus) ?
				       g_post.focus :
				       10.0f;
		uint64_t now = gfx_now_ns();
		double dt = g_post.focus_ns ?
				    (double)(now - g_post.focus_ns) * 1e-9 :
				    1.0;
		g_post.focus_ns = now;
		if (!(g_post.focus > 0.0f) || !isfinite(g_post.focus) ||
		    dt > 0.5 || cam_cut() ||
		    fabsf(want - g_post.focus) >
			    0.5f * fmaxf(want, g_post.focus))
			g_post.focus = want;
		else
			g_post.focus += (want - g_post.focus) *
					(float)(1.0 - exp(-dt / 0.2));
		u.dof[0] = g_post.focus,
		u.dof[1] = fmaxf(g_fxs.dof_range, 0.0f),
		u.dof[2] = fmaxf(g_fxs.dof_ramp, 1e-3f);
		u.dof[3] = g_fxs.post_dof * 4.0f * vw /
			   2048.0f; /* at 1: some 8 pixels of a 2048 scene */
		u.dof2[0] = fminf(fmaxf(g_fxs.dof_near, 0.0f), 1.0f);
		if (fx_tex(&g_post.h0, F16, hw, hh, GFX_USE_RT, 1) &&
		    fx_tex(&g_post.h1, F16, hw, hh, GFX_USE_RT, 1)) {
			float hv[4] = { 0, 0, (float)hw, (float)hh };
			u.src[0] = (float)hw, u.src[1] = (float)hh,
			u.src[2] = 1.0f / (float)hw,
			u.src[3] = 1.0f / (float)hh;
			GfxTex *coc_in[3] = { ct, depth, NULL };
			VkSampler coc_s[3] = { g_near_samp, g_near_samp,
					       VK_NULL_HANDLE };
			post_pass(g_post.h0, 0, g_post.coc, hv, &u, sizeof u,
				  coc_in, coc_s, GFX_PASS_POST_DOF);
			GfxTex *gat_in[3] = { g_post.h0, NULL, NULL };
			post_pass(g_post.h1, 0, g_post.gather, hv, &u, sizeof u,
				  gat_in, NULL, GFX_PASS_POST_DOF);
			GfxTex *cmp_in[3] = { g_post.h1, depth, NULL };
			VkSampler cmp_s[3] = { VK_NULL_HANDLE, g_near_samp,
					       VK_NULL_HANDLE };
			post_pass(ct, 1, fmt_pipe(ct->vf, FP_DOF_COMP), fv, &u,
				  sizeof u, cmp_in, cmp_s, GFX_PASS_POST_DOF);
		}
	}
	if (bloom && full_depth) {
		u.bloom[0] = g_fxs.bloom_threshold,
		u.bloom[1] = g_fxs.bloom_knee,
		u.bloom[2] = g_fxs.bloom_emissive_fx;
		u.aux[1] = fmaxf(g_fxs.bloom_emissive_lights, 0.0f);
		u.bloom[3] = g_fxs.post_bloom;
		GfxTex *glow = post_glow(color) ?
				       g_post.glow :
				       NULL; /* (none: the dummy, black) */
		uint32_t w[POST_LEVELS], h[POST_LEVELS];
		int ok = 1;
		for (int i = 0; i < POST_LEVELS; ++i) {
			w[i] = (uint32_t)(vw / (float)(2 << i)),
			h[i] = (uint32_t)(vh / (float)(2 << i));
			w[i] = w[i] ? w[i] : 1, h[i] = h[i] ? h[i] : 1;
			ok = ok && fx_tex(&g_post.lvl[i], g_post.lvl_fmt, w[i],
					  h[i], GFX_USE_RT, 1);
		}
		if (ok) {
			u.src[0] = (float)ct->w, u.src[1] = (float)ct->h,
			u.src[2] = 1.0f / (float)ct->w,
			u.src[3] = 1.0f / (float)ct->h;
			GfxTex *pre_in[3] = { ct, glow, depth };
			VkSampler pre_s[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE,
					       g_near_samp };
			float lv[4] = { 0, 0, (float)w[0], (float)h[0] };
			post_pass(g_post.lvl[0], 0, g_post.pre, lv, &u,
				  sizeof u, pre_in, pre_s, GFX_PASS_POST_BLOOM);
			for (int i = 1; i < POST_LEVELS; ++i) {
				u.src[0] = (float)w[i - 1],
				u.src[1] = (float)h[i - 1],
				u.src[2] = 1.0f / (float)w[i - 1],
				u.src[3] = 1.0f / (float)h[i - 1];
				GfxTex *in[3] = { g_post.lvl[i - 1], NULL,
						  NULL };
				float l[4] = { 0, 0, (float)w[i], (float)h[i] };
				post_pass(g_post.lvl[i], 0, g_post.down, l, &u,
					  sizeof u, in, NULL,
					  GFX_PASS_POST_BLOOM);
			}
			for (int i = POST_LEVELS - 2; i >= 0; --i) {
				u.src[0] = (float)w[i + 1],
				u.src[1] = (float)h[i + 1],
				u.src[2] = 1.0f / (float)w[i + 1],
				u.src[3] = 1.0f / (float)h[i + 1];
				GfxTex *in[3] = { g_post.lvl[i + 1], NULL,
						  NULL };
				float l[4] = { 0, 0, (float)w[i], (float)h[i] };
				post_pass(g_post.lvl[i], 1, g_post.up, l, &u,
					  sizeof u, in, NULL,
					  GFX_PASS_POST_BLOOM);
			}
			int f16 = ct->vf == VK_FORMAT_R16G16B16A16_SFLOAT;

			if (hdr_active(color) && f16) {
				g_post.bloom_tex = g_post.lvl[0];
				g_post.bloom_scale = g_fxs.post_bloom * 1.5f /
						     (float)POST_LEVELS;
				g_post.bloom_serial = g_serial;
			} else {
				GfxTex *in[3] = { g_post.lvl[0], NULL, NULL };

				u.aux[3] = f16 ? 1.0f : 0.0f;
				post_pass(ct, 1,
					  fmt_pipe(ct->vf, f16 ? FP_BLOOM_ADD :
								 FP_BLOOM_COMP),
					  fv, &u, sizeof(u), in, NULL,
					  GFX_PASS_POST_BLOOM);
			}
		}
	}
	color->scene = 0; /* its mips are behind (scene_mips) */
	color->used = g_serial, color->rec = g_cb_index;
}

/*
 * --- the HDR scene (scene_hdr; see gfx_metal.m) ---
 *
 * The game's world target (its large background) is made RGBA16F in place: a
 * new image of the same size and levels, with the old first level drawn into
 * it, so the frame goes on with what was drawn. Its draws build their pipelines
 * for the float target as for any other. One tonemap pass at the scene's end
 * (hdr_tone) brings it back to the display's range before the nameplates and
 * interface go over it. It reads from a copy of the scene, since Vulkan cannot
 * read the pixel being shaded. The game's copies between targets of other
 * formats are skipped (gfx_copy), as on Metal.
 */
static struct {
	GfxTex *t; /* the target made float */
	VkPipeline tone, tone_ldr;
	GfxTex *src; /* spare for HDR tonemap without FXAA */
} g_hdr;

static int hdr_active(const GfxTex *color)
{
	return g_hdr.t == color;
}

static void hdr_swap(GfxTex *t, VkFormat vf)
{
	if (t->vf == vf || !fs_init())
		return;
	VkPipeline cp = fmt_pipe(vf, FP_HDR_COPY);
	if (!cp)
		return;
	/*
	 * The new image as gfx_tex_create would make it in this format (same
	 * levels and views), taken into t
	 */
	GfxTex *n = tex_create(GFX_TEX_2D, t->fmt, t->w, t->h, t->levels,
			       GFX_USE_RT, vf, 0);
	if (!n)
		return;
	end_pass();
	flush_pass();
	if (n->mips != t->mips) {
		gfx_tex_destroy(n);
		return;
	}
	PostU u;
	memset(&u, 0, sizeof u);
	GfxTex *in[3] = { t, NULL, NULL };
	VkSampler ns[3] = { g_near_samp, VK_NULL_HANDLE, VK_NULL_HANDLE };
	float vp[4] = { 0, 0, (float)t->w, (float)t->h };
	post_pass(n, 0, cp, vp, &u, sizeof u, in, ns, GFX_PASS_HDR);
	/*
	 * n's image, views and format (texel size and conversion, as in
	 * tex_make) become t's. t's old ones go with n once the frame is done.
	 */
#define SWAP(f) (k.f = t->f, t->f = n->f, n->f = k.f)
	{
		GfxTex k;

		bindless_drop(t);
		bindless_drop(n);
		SWAP(img), SWAP(mem), SWAP(view), SWAP(mipview), SWAP(rtv),
			SWAP(levelv), SWAP(vf), SWAP(texel), SWAP(conv),
			SWAP(layout), SWAP(last_stage), SWAP(last_access);
	}
#undef SWAP
	for (int i = 0; i < GFX_READBACKS;
	     ++i) /* (sized for the old texel; made again on the next read) */
		if (t->rb[i])
			trash(2, (uint64_t)(uintptr_t)t->rb[i], t->rbm[i]),
				t->rb[i] = VK_NULL_HANDLE, t->rbsize[i] = 0,
				t->rb_serial[i] = 0;
	gfx_tex_destroy(n);
	tex_forget(t);
	t->scene = 0, t->used = g_serial, t->rec = g_cb_index;
}

/*
 * Makes the scene's target float while scene_hdr is on, and back once it is
 * off.
 */
static void hdr_update(GfxTex *color)
{
	int want = g_fxs.scene_hdr > 0.0f && color->use == GFX_USE_RT &&
		   color->mips > 1 && !color->block;
	if (g_hdr.t && g_hdr.t != color)
		hdr_swap(g_hdr.t, VK_FORMAT_B8G8R8A8_UNORM),
			g_hdr.t = NULL; /* another target is the world */
	if (want && color->vf == VK_FORMAT_B8G8R8A8_UNORM)
		hdr_swap(color, VK_FORMAT_R16G16B16A16_SFLOAT),
			g_hdr.t = color->vf == VK_FORMAT_R16G16B16A16_SFLOAT ?
					  color :
					  NULL;
	else if (!want && g_hdr.t == color &&
		 color->vf == VK_FORMAT_R16G16B16A16_SFLOAT)
		hdr_swap(color, VK_FORMAT_B8G8R8A8_UNORM),
			g_hdr.t = color->vf == VK_FORMAT_R16G16B16A16_SFLOAT ?
					  color :
					  NULL;
	if (!g_hdr.t &&
	    g_hdr.src) /* (the tonemap's copy, once no target is float) */
		gfx_tex_destroy(g_hdr.src), g_hdr.src = NULL;
}

/*
 * Tonemaps the HDR scene over its viewport. When with_aa is non-zero, writes
 * tonemapped LDR directly into g_fx.aa_src (BGRA8) and returns it for scene_aa,
 * avoiding both RGBA16F copies and halving FXAA read bandwidth. Otherwise swaps
 * into a like spare on full-target viewports to avoid copying.
 */
static GfxTex *hdr_tone(GfxTex *color, const GfxScene *s, int with_aa)
{
	float vx, vy, vw, vh;
	int whole;
	PostU u;
	VkSampler ns[3] = { g_near_samp, VK_NULL_HANDLE, VK_NULL_HANDLE };
	GfxTex *bloom = g_post.bloom_serial == g_serial ? g_post.bloom_tex :
							  NULL;
	float bloom_scale = bloom ? g_post.bloom_scale : 0.0f;
	float fv[4];

	g_post.bloom_serial = 0;
	g_post.bloom_tex = NULL;
	if (g_hdr.t != color)
		return NULL;
	flush_pass();
	vx = (float)s->vp[0];
	vy = (float)s->vp[1];
	vw = (float)s->vp[2];
	vh = (float)s->vp[3];
	if (vw < 16 || vh < 16 || vx + vw > color->w || vy + vh > color->h) {
		vx = vy = 0;
		vw = (float)color->w;
		vh = (float)color->h;
	}
	whole = vx == 0.0f && vy == 0.0f && (uint32_t)vw == color->w &&
		(uint32_t)vh == color->h;
	memset(&u, 0, sizeof(u));
	u.bloom[0] = g_fxs.tonemap;
	u.bloom[1] = fmaxf(g_fxs.exposure, 0.01f);
	u.bloom[2] = fmaxf(g_fxs.tone_white, 1.01f);
	u.bloom[3] = fminf(fmaxf(g_fxs.tone_knee, 0.3f), 0.95f);
	u.dof[0] = g_fxs.fx != 0.0f ? g_fxs.grade : 0.0f;
	u.dof[1] = g_fxs.sat;
	u.dof[2] = g_fxs.contrast;
	u.aux[0] = bloom_scale;
	fv[0] = vx;
	fv[1] = vy;
	fv[2] = vw;
	fv[3] = vh;
	if (with_aa) {
		if (!g_hdr.tone_ldr)
			g_hdr.tone_ldr = post_pipeline(
				"HDR_TONE", VK_FORMAT_B8G8R8A8_UNORM, 0);
		if (g_hdr.tone_ldr &&
		    fx_tex(&g_fx.aa_src, VK_FORMAT_B8G8R8A8_UNORM, color->w,
			   color->h, GFX_USE_RT, 1)) {
			GfxTex *in[3] = { color, bloom, NULL };

			post_pass(g_fx.aa_src, 0, g_hdr.tone_ldr, fv, &u,
				  sizeof(u), in, ns, GFX_PASS_HDR);
			g_fx.grade_on = 0;
			color->scene = 0;
			return g_fx.aa_src;
		}
	}
	if (!g_hdr.tone)
		g_hdr.tone = post_pipeline("HDR_TONE",
					   VK_FORMAT_R16G16B16A16_SFLOAT, 0);
	if (!g_hdr.tone)
		return NULL;
	if (whole && !color->conv && !color->x8 &&
	    fx_tex_like(&g_hdr.src, color)) {
		GfxTex *in[3] = { color, bloom, NULL };

		post_pass(g_hdr.src, 0, g_hdr.tone, fv, &u, sizeof(u), in, ns,
			  GFX_PASS_HDR);
		swap_images(color, g_hdr.src);
	} else {
		VkImageCopy c = { 0 };
		GfxTex *in[3] = { NULL, bloom, NULL };
		int ts;

		if (!fx_tex(&g_hdr.src, VK_FORMAT_R16G16B16A16_SFLOAT, color->w,
			    color->h, GFX_USE_RT, 1))
			return NULL;
		gpu_sync();
		tex_transition(g_cb, color,
			       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_READ_BIT);
		tex_transition(g_cb, g_hdr.src,
			       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_WRITE_BIT);
		c.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		c.srcSubresource.layerCount = 1;
		c.dstSubresource = c.srcSubresource;
		c.srcOffset.x = (int32_t)vx;
		c.srcOffset.y = (int32_t)vy;
		c.dstOffset = c.srcOffset;
		c.extent.width = (uint32_t)vw;
		c.extent.height = (uint32_t)vh;
		c.extent.depth = 1;
		ts = ts_begin(g_cb, GFX_PASS_HDR);
		vkCmdCopyImage(g_cb, color->img,
			       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			       g_hdr.src->img,
			       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
		ts_end(g_cb, ts);
		in[0] = g_hdr.src;
		post_pass(color, 1, g_hdr.tone, fv, &u, sizeof(u), in, ns,
			  GFX_PASS_HDR);
	}
	g_fx.grade_on = 0;
	color->scene = 0;
	return NULL;
}

static void hdr_forget(const GfxTex *t)
{
	if (g_hdr.t == t)
		g_hdr.t = NULL;
}

static void scene_fx(GfxTex *color, const GfxScene *s);

/*
 * FSR 1 (upscale). The host draws its background smaller than the screen
 * (upscale_background). Where the game puts it on screen (fsr_view, from
 * draw_encode), it is scaled up: EASU into a, RCAS from a into b.
 *
 * world is the target, and the viewport is where the scene was last done
 * (gfx_scene_done). The game's target can be larger than the background it
 * draws (a padded size), and the quad that puts it on screen reads that corner.
 * So the replacement has the same corner, scaled up, in a target the same
 * factor larger.
 */
static struct {
	GfxTex *world;
	uint32_t vw, vh; /* the scene's viewport within it, from its corner */
	VkPipeline easu, rcas;
	VkFormat fmt;
	GfxTex *a, *b;
	int said;
} g_fsr;

static void fsr_forget(const GfxTex *t)
{
	if (g_fsr.world == t)
		g_fsr.world = NULL;
}

static VkImageView fsr_view(GfxTex *t, const uint32_t vp[6])
{
	uint32_t ow = vp[2], oh = vp[3], rw, rh;
	color_size(&rw, &rh);
	/*
	 * The world: the scene's target (with its viewport), or a target the
	 * quad covers fully, of its shape. That is FFXI's background onto the
	 * back buffer, when the front end did not name the scene.
	 */
	uint32_t cw = t == g_fsr.world ? g_fsr.vw : t->w,
		 ch = t == g_fsr.world ? g_fsr.vh : t->h;
	if (t->use != GFX_USE_RT || t->type != GFX_TEX_2D || !cw || !ch ||
	    (t != g_fsr.world &&
	     (vp[0] || vp[1] || ow != rw || oh != rh ||
	      fabsf((float)cw * oh - (float)ch * ow) > 0.02f * (float)cw * oh)))
		return VK_NULL_HANDLE;
	if (!g_fsr.said)
		g_fsr.said = 1,
		fprintf(stderr,
			"[recomp] gfx: FSR 1: the world %ux%u of a %ux%u target, put at %ux%u\n",
			cw, ch, t->w, t->h, ow, oh);
	if ((ow <= cw + cw / 16 && oh <= ch + ch / 16) || ow > 8192 ||
	    oh > 8192 || !fx_init())
		return VK_NULL_HANDLE; /* not made larger */
	/* The whole target at the factor the corner is scaled by */
	uint32_t tw = (uint32_t)((uint64_t)t->w * ow / cw),
		 th = (uint32_t)((uint64_t)t->h * oh / ch);
	if (tw > 16384 || th > 16384)
		return VK_NULL_HANDLE;
	if (!g_fsr.easu || g_fsr.fmt != t->vf) {
		g_fsr.easu = fx_pipeline("EASU", t->vf);
		g_fsr.rcas = fx_pipeline("RCAS", t->vf);
		g_fsr.fmt = t->vf;
		fprintf(stderr,
			"[recomp] gfx: upscaling the world from %ux%u to %ux%u (FSR 1)\n",
			cw, ch, ow, oh);
	}
	float sharpen = fminf(g_fxs.upscale_sharpen, 1.0f);
	int rcas = sharpen > 0.0f && g_fsr.rcas;
	if (!g_fsr.easu || !fx_tex(&g_fsr.a, t->vf, tw, th, GFX_USE_RT, 1) ||
	    (rcas && !fx_tex(&g_fsr.b, t->vf, tw, th, GFX_USE_RT, 1)))
		return VK_NULL_HANDLE;
	flush_pass();
	FxU u;
	memset(&u, 0, sizeof u);
	u.vp[0] = (float)cw, u.vp[1] = (float)ch, u.vp[2] = (float)ow,
	u.vp[3] = (float)oh;
	/*
	 * RCAS strength: upscale_sharpen 1 is the most. Each quarter less is
	 * half a stop less.
	 */
	u.size[0] = (float)t->w, u.size[1] = (float)t->h,
	u.size[2] = exp2f(-2.0f * (1.0f - sharpen));
	fx_uniforms(&u);
	uint32_t mip_in = g_fx.mip_in;
	g_fx.mip_in = 0;
	g_pass = GFX_PASS_COMP;
	{
		float ov[4] = { 0, 0, (float)ow, (float)oh };

		fx_pass(g_fsr.a, 0, 0, g_fsr.easu, ov, &t, 1, NULL, NULL);
		if (rcas)
			fx_pass(g_fsr.b, 0, 0, g_fsr.rcas, ov, &g_fsr.a, 1,
				NULL, NULL);
	}
	g_fx.mip_in = mip_in;
	{
		GfxTex *out = rcas ? g_fsr.b : g_fsr.a;

		tex_transition(cmd(), out,
			       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		return out->view;
	}
}

static int sun_map_timed(const GfxScene *s, const float *L, FxU *u)
{
	if (g_gt_on > 0)
		gt_mark(GT_SUN);
	int r = sun_map(s, L, u);
	if (g_gt_on > 0)
		gt_mark(GT_FX);
	return r;
}

void gfx_scene_done(GfxTex *color, const GfxScene *s)
{
	if (!g_dev || !color || color->type != GFX_TEX_2D ||
	    color->use != GFX_USE_RT)
		return;
	g_fsr.world = color;
	g_fsr.vw = s->vp[0] == 0 && s->vp[1] == 0 && s->vp[2] &&
				   s->vp[2] <= color->w ?
			   s->vp[2] :
			   color->w;
	g_fsr.vh = s->vp[0] == 0 && s->vp[1] == 0 && s->vp[3] &&
				   s->vp[3] <= color->h ?
			   s->vp[3] :
			   color->h;
	hdr_update(color);
	ao_make(color); /* scene AO for the next frame's zone and characters */
	g_fx.grade_on = 0;
	if (g_fxs.fx != 0.0f)
		scene_fx(color, s);
	scene_fog(color, s);
	post_effects(color,
		     s); /* (the lamps' glows among them, ahead of the bloom) */
	{
		int aa_on = g_fxs.aa >= 0.5f && fx_init() &&
			    fmt_pipe(color->vf, FP_FX_AA) != VK_NULL_HANDLE;
		GfxTex *aa_in = hdr_tone(color, s, aa_on);

		if (aa_on)
			scene_aa(color, s, aa_in);
	}
}

/*
 * The effects on the finished scene, in place (see gfx_metal.m's scene_fx):
 * occlusion and sun shadows (with the sun's maps), height fog, bloom, god rays
 * and a color grade.
 */
static void scene_fx(GfxTex *color, const GfxScene *s)
{
	flush_pass();
	if (g_gt_on > 0)
		gt_mark(GT_FX);
	GfxTex *ct = color, *depth = color->depth_world ? color->depth_world :
							  color->depth_seen;
	g_fx.tr_depth = color->depth_world && color->depth_world !=
						      color->depth_seen ?
				2 :
			depth ? 1 :
				0;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	if (depth && depth->w == ct->w && depth->h == ct->h &&
	    s->proj[11] != 0.0f && fx_init()) {
		/* The scene's viewport within the target */
		float vx = (float)s->vp[0], vy = (float)s->vp[1],
		      vw = (float)s->vp[2], vh = (float)s->vp[3];
		if (vw < 16 || vh < 16 || vx + vw > ct->w || vy + vh > ct->h)
			vx = vy = 0, vw = (float)ct->w, vh = (float)ct->h;
		float minz, maxz;
		memcpy(&minz, &s->vp[4], 4);
		memcpy(&maxz, &s->vp[5], 4);
		if (maxz <= minz)
			minz = 0, maxz = 1;
		/*
		 * Occlusion at 2048 pixels across or fewer, halved until it
		 * fits (the background can be 4096, 6144 or 8192). Bloom and
		 * rays, soft anyway, at about 1000.
		 */
		uint32_t div = 1, bdiv = vw > 2048 ? 4 : vw > 1024 ? 2 : 1;
		while (vw > 2048.0f * (float)div)
			div *= 2;
		uint32_t aw = (uint32_t)((vw + div - 1) / div),
			 ah = (uint32_t)((vh + div - 1) / div);
		uint32_t bw = (uint32_t)((vw + bdiv - 1) / bdiv),
			 bh = (uint32_t)((vh + bdiv - 1) / bdiv);
		float hand = s->proj[11] < 0.0f ? -1.0f : 1.0f;
		FxU u = {
			{ s->proj[0], s->proj[5], s->proj[8], s->proj[9] },
			{ s->proj[10], s->proj[14], minz, maxz },
			{ vx, vy, vw, vh },
			{ (float)ct->w, (float)ct->h, (float)aw, (float)ah },
			{ g_fxs.radius, g_fxs.ao, 0.15f, vh * 0.1f },
			{ g_fxs.grade, g_fxs.sat, g_fxs.contrast, g_fxs.debug },
			{ hand, 0, 0, 0 },
		};
		/*
		 * An HDR scene: the grade comes after its tonemap (hdr_tone),
		 * on the picture as shown, not on the light here.
		 */
		if (g_hdr.t == color && ct->vf == VK_FORMAT_R16G16B16A16_SFLOAT)
			u.grade[0] = 0.0f;
		u.aop[0] = g_fxs.ao_quality >= 1.5f ? 16.0f :
			   g_fxs.ao_quality >= 0.5f ? 10.0f :
						      6.0f;
		u.aop[1] = gfx_contact_steps();
		u.smapn2[2] = g_fxs.sun_soft <= 0.0f ? 1.0f : 0.0f;
		/*
		 * World up in view space: the world's y axis through the
		 * inverse view matrix, pointing the way the camera's up does
		 * (FFXI's world y points down)
		 */
		/* 0.5 s with no scene: a fade or load screen */
		int gap = g_fx.eased_serial &&
			  g_serial - g_fx.eased_serial > 30;
		g_fx.eased = g_fx.eased_serial &&
			     g_fx.eased_serial + 1 == g_serial;
		g_fx.eased_serial = g_serial;
		float inv[16], up[3];
		if (gfx_mat_inverse(inv, s->view)) {
			/*
			 * A new place (a camera jump, or a gap: logging in, a
			 * zone change, a Mog House). Eased values and the held
			 * sun take this frame's at once (as in gfx_metal.m).
			 */
			float jx = inv[12] - g_fx.last_cam[0],
			      jy = inv[13] - g_fx.last_cam[1],
			      jz = inv[14] - g_fx.last_cam[2];
			if (gap || jx * jx + jy * jy + jz * jz > 50.0f * 50.0f)
				g_fx.eased = 0, g_fx.fogc_set = 0,
				g_fx.sunw_seen = 0;
			memcpy(g_fx.last_cam, inv + 12, 12);
			float sign = inv[5] < 0.0f ? -1.0f : 1.0f;
			up[0] = inv[1] * sign, up[1] = inv[5] * sign,
			up[2] = inv[9] * sign;
			gfx_normalize3(up);
			/*
			 * Fog where the game fogs its world, fading in and out
			 */
			float on = s->fog[2] != 0.0f ? 1.0f : 0.0f;
			fx_ease(&g_fx.fog_on, &on, 1, 0.1f);
			/*
			 * Fog color eased over about a second. A new zone or a
			 * camera jump takes it at once.
			 */
			if (g_fxs.fog <= 0.0f)
				g_fx.fogc_set = 0;
			else if (!g_fx.fogc_set)
				memcpy(g_fx.fogc, s->fogcolor, 12),
					g_fx.fogc_set = 1;
			else
				for (int j = 0; j < 3; ++j)
					g_fx.fogc[j] += (s->fogcolor[j] -
							 g_fx.fogc[j]) *
							0.04f;
			memcpy(g_fx.tr_fog, s->fogcolor, 12);
			fx_ease(g_fx.up, up, 3, 0.2f);
			gfx_normalize3(g_fx.up);
			memcpy(u.up, g_fx.up, 12);
			memcpy(u.fogc, g_fx.fogc, 12);
			u.fogc[3] = g_fxs.fog * g_fx.fog_on *
				    expf(-g_fxs.fog_falloff * g_fxs.fog_height);
			u.fogp[0] = g_fxs.fog_falloff,
			u.fogp[1] = g_fxs.fog_max, u.fogp[2] = g_fxs.fog_sun;
			u.fogp[3] = fminf(fmaxf(g_fxs.fog_g, 0.0f), 0.95f);
		}
		/*
		 * The sun, kept in world space. A frame gives one only when a
		 * lit draw is in view.
		 */
		float vinv[16];
		int have_v = gfx_mat_inverse(vinv, s->view),
		    own = s->sun_dir[3] != 0.0f && have_v;
		if (own) {
			float w[3];
			for (int j = 0; j < 3; ++j)
				w[j] = s->sun_dir[0] * vinv[j] +
				       s->sun_dir[1] * vinv[4 + j] +
				       s->sun_dir[2] * vinv[8 + j];
			gfx_normalize3(w);
			/*
			 * The game moves the sun in steps: a quarter degree
			 * each game minute, every 2.4 s. The shadows glide from
			 * one to the next over 150 frames rather than jump,
			 * which at dawn and dusk would move their whole edge. A
			 * step past a few degrees (a new hour or place) is
			 * taken at once.
			 */
			float dot = w[0] * g_fx.sunt[0] + w[1] * g_fx.sunt[1] +
				    w[2] * g_fx.sunt[2];
			if (!g_fx.sunw_seen || dot < 0.995f)
				memcpy(g_fx.sunw, w, 12),
					memcpy(g_fx.sun0, w, 12),
					memcpy(g_fx.sunt, w, 12),
					g_fx.sunp = 1.0f;
			/*
			 * past the game's own noise, short of its
			 * quarter-degree step
			 */
			else if (dot < 0.999995f)
				memcpy(g_fx.sun0, g_fx.sunw, 12),
					memcpy(g_fx.sunt, w, 12),
					g_fx.sunp = 0.0f;
			if (g_fx.sunp < 1.0f) {
				g_fx.sunp =
					fminf(g_fx.sunp + 1.0f / 150.0f, 1.0f);
				for (int j = 0; j < 3; ++j)
					g_fx.sunw[j] =
						g_fx.sun0[j] +
						(g_fx.sunt[j] - g_fx.sun0[j]) *
							g_fx.sunp;
				gfx_normalize3(g_fx.sunw);
			}
			g_fx.sunw_seen = g_serial;
			fx_ease(g_fx.suncol, s->sun_color, 3, 0.1f);
		}
		/*
		 * Keep the sun for whatever wants it: its shadows, the god rays
		 * and the fog's glow toward it. Low has no shadows, and its
		 * rays would go out with no lit draw in view, which is the sky,
		 * where they show.
		 */
		int wanted = g_fxs.sun > 0.0f || g_fxs.shadow > 0.0f ||
			     g_fxs.rays > 0.0f ||
			     (g_fxs.fog > 0.0f && g_fxs.fog_sun > 0.0f);
		if (have_v && (own || (wanted && g_fx.sunw_seen &&
				       g_fx.sunw_seen + 600 > g_serial))) {
			for (int j = 0; j < 3; ++j)
				g_fx.sun[j] = g_fx.sunw[0] * s->view[j] +
					      g_fx.sunw[1] * s->view[4 + j] +
					      g_fx.sunw[2] * s->view[8 + j];
			gfx_normalize3(g_fx.sun);
			memcpy(u.sun, g_fx.sun, 12);
			u.sun[3] = 1.0f;
			memcpy(u.suncol, g_fx.suncol, 12);
			/*
			 * Shadows while the sun (or moon) is up, fading as it
			 * nears the horizon
			 */
			float e = g_fx.sun[0] * g_fx.up[0] +
				  g_fx.sun[1] * g_fx.up[1] +
				  g_fx.sun[2] * g_fx.up[2];
			float day =
				g_fxs.sun_dusk != 0.0f ?
					fminf(fmaxf(e / 0.05f, 0.0f), 1.0f) :
					fminf(fmaxf((e - 0.05f) / 0.15f, 0.0f),
					      1.0f);
			if (own) {
				float dl = 0.2126f * s->sun_color[0] +
					   0.7152f * s->sun_color[1] +
					   0.0722f * s->sun_color[2];
				float al = 0.2126f * s->ambient[0] +
					   0.7152f * s->ambient[1] +
					   0.0722f * s->ambient[2];
				float r = dl / fmaxf(dl + al, 1e-3f);
				float want = fminf(
					fmaxf((r - g_fxs.sun_direct) / 0.3f,
					      0.0f),
					1.0f);
				g_fx.direct =
					g_fx.eased && g_fx.direct >= 0.0f ?
						g_fx.direct +
							(want - g_fx.direct) *
								0.05f :
						want;
				g_fx.tr_dl = dl, g_fx.tr_al = al;
			}
			day *= g_fxs.sun_direct > 0.0f ? g_fx.direct : 1.0f;
			/*
			 * In a Mog House, or under a zone's fixed light
			 * (GfxScene.indoors, easing out once the sun moves)
			 */
			float room = fminf(fmaxf(g_fxs.moghouse, 0.0f), 1.0f);
			day *= g_moghouse ?
				       room :
				       1.0f - fminf(fmaxf(s->indoors, 0.0f),
						    1.0f) *
						       (1.0f - room);
			u.shadow[0] = g_fxs.shadow * day;
			u.shadow[1] = g_fxs.shadow_length, u.shadow[2] = 0.3f,
			u.shadow[3] = 40.0f;
			if (g_fxs.sun > 0.0f && day > 0.0f &&
			    sun_map_timed(s, g_fx.sunw, &u)) {
				u.smap[0] = g_fxs.sun * day,
				g_fx.st_drawn_this = 1;
				u.gi[0] *= g_fxs.gi * day;
				if (day >= 0.25f)
					atomic_store_explicit(
						&g_sun_shown, g_serial,
						memory_order_relaxed);
			} else
				u.gi[0] = 0.0f;
			g_fx.tr_strength = u.smap[0], g_fx.tr_day = day;
			u.smap2[1] = fminf(fmaxf(g_fxs.sun_face, 0.0f), 1.0f),
			u.smap2[2] = fmaxf(g_fxs.sun_min, 0.0f);
			/*
			 * The sun's place on screen: far along its direction,
			 * through the projection
			 */
			const float *sd = g_fx.sun;
			float cw = sd[2] * s->proj[11];
			if (cw > 0.05f) {
				float nx = (sd[0] * s->proj[0] +
					    sd[2] * s->proj[8]) /
					   cw;
				float ny = (sd[1] * s->proj[5] +
					    sd[2] * s->proj[9]) /
					   cw;
				u.sunuv[0] = nx * 0.5f + 0.5f,
				u.sunuv[1] = 0.5f - ny * 0.5f;
				float out = fmaxf(fabsf(u.sunuv[0] - 0.5f),
						  fabsf(u.sunuv[1] - 0.5f)) -
					    0.5f; /* past the edge */
				u.sunuv[2] =
					fminf(fmaxf(1.0f - out / 0.5f, 0.0f),
					      1.0f) *
					fminf(cw / 0.3f, 1.0f);
			}
		}
		/*
		 * The previous frame for the temporal pass: its camera, if it
		 * was the frame just before, at this size, and not a jump away
		 */
		{
			float vinv2[16], m[16];
			int cam = g_fx.prev_serial &&
				  g_fx.prev_serial + 1 == g_serial &&
				  gfx_mat_inverse(vinv2, s->view);
			if (cam) {
				float dx = vinv2[12] - g_fx.prev_cam[0],
				      dy = vinv2[13] - g_fx.prev_cam[1],
				      dz = vinv2[14] - g_fx.prev_cam[2];
				cam = dx * dx + dy * dy + dz * dz < 25.0f;
			}
			if (cam) {
				gfx_mat_mul(m, vinv2, g_fx.prev_view);
				gfx_mat_mul(u.reproj, m, g_fx.prev_proj);
				u.hist[0] =
					g_fx.hist_serial &&
							g_fx.hist_serial + 1 ==
								g_serial &&
							g_fx.hist[0] &&
							g_fx.hist[0]->w == aw &&
							g_fx.hist[0]->h == ah ?
						1.0f :
						0.0f;
				/* The bounce light's too, at its own size */
				u.gip[0] =
					g_fx.gih_serial &&
							g_fx.gih_serial + 1 ==
								g_serial &&
							g_fx.gih[0] &&
							g_fx.gih[0]->w ==
								(aw + 1) / 2 &&
							g_fx.gih[0]->h ==
								(ah + 1) / 2 ?
						1.0f :
						0.0f;
			}
			g_fx.prev_serial = g_serial;
			/* The pattern's turn: a golden-ratio step each frame */
			u.hist[1] = (float)fmod((double)g_serial * 0.6180339887,
						1.0);
			u.hist[2] = fminf(fmaxf(g_fxs.temporal, 0.0f), 0.95f);
			memcpy(g_fx.prev_view, s->view, 64),
				memcpy(g_fx.prev_proj, s->proj, 64);
			if (gfx_mat_inverse(vinv2, s->view))
				memcpy(g_fx.prev_cam, vinv2 + 12, 12);
		}
		u.bloom[0] = g_fxs.threshold, u.bloom[1] = g_fxs.bloom,
		u.bloom[2] = 0.25f;
		u.rays[0] = u.sunuv[2] > 0.0f ? g_fxs.rays : 0.0f,
		u.rays[1] = g_fxs.rays_decay, u.rays[2] = g_fxs.rays_length;
		if (g_fxs.water > 0.0f && have_v) {
			if (g_gt_on > 0)
				gt_mark(GT_WATER);
			water_scene(s, vinv, &u, ct);
			if (g_gt_on > 0)
				gt_mark(GT_FX);
		}
		const VkFormat F16 = VK_FORMAT_R16G16B16A16_SFLOAT;
		/* The world for rays, before the passes that trace them */
		int rt = 0;
		if ((g_fxs.rt > 0.0f || (int)g_fxs.debug == 8) && have_v) {
			float invP[16];
			rt = gfx_mat_inverse(invP, s->proj) &&
			     rt_capture(invP, s->view, vinv + 12);
		}
		uint32_t gw = (aw + 1) / 2, gh = (ah + 1) / 2;
		int gi = u.gi[0] > 0.0f &&
			 fx_tex(&g_fx.gi0, F16, gw, gh, GFX_USE_RT, 1) &&
			 fx_tex(&g_fx.gih[0], F16, gw, gh, GFX_USE_RT, 1) &&
			 fx_tex(&g_fx.gih[1], F16, gw, gh, GFX_USE_RT, 1) &&
			 (!rt || fx_tex(&g_fx.gi1, F16, gw, gh, GFX_USE_RT, 1));
		if (!gi)
			u.gi[0] = 0.0f;
		u.gip[1] = fminf(fmaxf(g_fxs.temporal, 0.0f), 0.95f),
		u.gip[2] =
			12.0f; /* the history's share; the gather's samples */
		if (rt) /* traced: further, 2 rays a texel, longer history */
			u.gi[2] = fmaxf(g_fxs.gi_radius * 2.5f, 4.0f),
			u.gip[2] = 2.0f,
			u.gip[1] = u.gip[1] > 0.0f ? fmaxf(u.gip[1], 0.95f) :
						     0.0f;
		int need_ao = u.ao[1] > 0.0f || u.shadow[0] > 0.0f ||
			      u.smap[0] > 0.0f;
		int need_bloom = u.bloom[1] > 0.0f;
		int need_rays = u.rays[0] > 0.0f;
		int need_fog = u.fogc[3] > 0.0f;
		int need_dbg = (int)u.grade[3] != 0;
		int need_comp_fx = need_ao || gi || need_bloom || need_rays ||
				   need_fog || need_dbg ||
				   (rt && (int)g_fxs.debug == 8) ||
				   (!g_surface && u.grade[0] > 0.0f &&
				    g_fxs.aa < 0.5f && g_hdr.t != ct);
		int whole;

		if (!need_comp_fx) {
			if (u.grade[0] > 0.0f) {
				g_fx.grade_on = 1;
				g_fx.grade_serial = g_serial;
				g_fx.grade_k[0] = u.grade[0];
				g_fx.grade_k[1] = u.grade[1];
				g_fx.grade_k[2] = u.grade[2];
			}
			goto fx_done;
		}
		/*
		 * Where the composite covers the whole target, it is drawn into
		 * a spare image made alike, which then takes the target's place
		 * (swap_images). The passes read the scene as it is, with no
		 * copy. Elsewhere the scene is copied and composited over
		 * itself. Allocate only intermediate textures for active
		 * effects.
		 */
		whole = s->vp[0] == 0 && s->vp[1] == 0 && s->vp[2] == ct->w &&
			s->vp[3] == ct->h && !ct->conv && !ct->x8 &&
			!(rt && (int)g_fxs.debug == 8) &&
			fx_tex_like(&g_fx.src, ct);
		if ((whole ||
		     fx_tex(&g_fx.src, ct->vf, ct->w, ct->h, GFX_USE_RT, 1)) &&
		    (!need_ao ||
		     (fx_tex(&g_fx.ao0, F16, aw, ah, GFX_USE_RT, 1) &&
		      fx_tex(&g_fx.ao1, F16, aw, ah, GFX_USE_RT, 1))) &&
		    (!need_bloom ||
		     (fx_tex(&g_fx.b1a, F16, bw, bh, GFX_USE_RT, 1) &&
		      fx_tex(&g_fx.b1b, F16, bw, bh, GFX_USE_RT, 1) &&
		      fx_tex(&g_fx.b2a, F16, (bw + 1) / 2, (bh + 1) / 2,
			     GFX_USE_RT, 1) &&
		      fx_tex(&g_fx.b2b, F16, (bw + 1) / 2, (bh + 1) / 2,
			     GFX_USE_RT, 1))) &&
		    (!need_rays ||
		     (fx_tex(&g_fx.ra, F16, bw, bh, GFX_USE_RT, 1) &&
		      fx_tex(&g_fx.rb, F16, bw, bh, GFX_USE_RT, 1)))) {
			g_fx.comp_pipe = fmt_pipe(ct->vf, FP_FX_COMP);
			if (g_fx.comp_pipe) {
				/* what the passes read */
				GfxTex *scene = whole ? ct : g_fx.src;
				if (!whole) {
					if (g_gt_on > 0)
						gt_mark(GT_COPY);
					gpu_sync();
					image_copy(ct, g_fx.src,
						   VK_IMAGE_ASPECT_COLOR_BIT);
				}
				static const int32_t across[2] = { 1, 0 },
						     down[2] = { 0, 1 },
						     across2[2] = { 2, 0 },
						     down2[2] = { 0, 2 };
				GfxTex *ao_out = need_ao ? g_fx.ao0 : NULL;
				GfxTex *gi_out = NULL;
				GfxTex *comp_in[7];
				float vp[4] = { vx, vy, vw, vh };

				if (need_ao) {
					GfxTex *lz = fx_lz(aw, ah);
					int far_on, near_on;
					GfxTex *ao_in[4];
					GfxTex *sh[2];
					GfxTex *a = g_fx.ao0, *bt = g_fx.ao1;

					if (!lz)
						u.ao[1] = 0.0f;
					fx_uniforms(&u);
					g_pass = GFX_PASS_LINZ;
					if (lz) {
						fx_pass(lz, 0, 0,
							g_fx.linz_pipe, NULL,
							&depth, 1, NULL, NULL);
						fx_build_mips(lz,
							      g_fx.zmip_pipe);
					}
					far_on = u.smap[0] > 0.0f;
					near_on = far_on && u.smapn2[1] > 0.0f;
					ao_in[0] = depth;
					ao_in[1] = far_on ? g_fx.smap :
							    g_fx.sdummy;
					ao_in[2] = near_on ? g_fx.smapn :
							     g_fx.sdummy;
					ao_in[3] = lz;
					sh[0] = ao_in[1];
					sh[1] = ao_in[2];
					g_pass = GFX_PASS_AO;
					fx_pass(g_fx.ao0, 0, 0, g_fx.ao_pipe,
						NULL, ao_in, 4, sh, NULL);
					/*
					 * Traced (rt): occlusion from rays in
					 * the world, with the sun's as fx_ao
					 * found it. ao1 then holds it.
					 */
					if (rt && u.ao[1] > 0.0f) {
						GfxTex *r_in[2] = { g_fx.ao0,
								    depth };

						g_pass = GFX_PASS_AO_RT;
						rt_pass(g_fx.ao1, 0, g_ray.ao,
							NULL, r_in, 2, NULL);
						a = g_fx.ao1;
						bt = g_fx.ao0;
					}
					g_pass = GFX_PASS_BLUR;
					fx_pass(bt, 0, 0, g_fx.blur_pipe, NULL,
						&a, 1, NULL, across);
					fx_pass(a, 0, 0, g_fx.blur_pipe, NULL,
						&bt, 1, NULL, down);
					ao_out = a;
					if (g_fxs.temporal > 0.0f &&
					    fx_tex(&g_fx.hist[0], F16, aw, ah,
						   GFX_USE_RT, 1) &&
					    fx_tex(&g_fx.hist[1], F16, aw, ah,
						   GFX_USE_RT, 1)) {
						int to = g_fx.hist_at ^ 1;
						GfxTex *t_in[2] = {
							a,
							g_fx.hist[g_fx.hist_at]
						};

						g_pass = GFX_PASS_TEMPORAL;
						fx_pass(g_fx.hist[to], 0, 0,
							g_fx.temporal_pipe,
							NULL, t_in, 2, NULL,
							NULL);
						ao_out = g_fx.hist[to];
						g_fx.hist_at = to;
						g_fx.hist_serial = g_serial;
					}
				} else {
					fx_uniforms(&u);
				}
				/*
				 * Bounce light: gathered from its map at half
				 * the occlusion's size, then over frames
				 */
				if (gi) {
					g_pass = GFX_PASS_GI;
					if (rt) {
						/*
						 * Traced (rt): rays from each
						 * texel into the world, taking
						 * the light they meet as the
						 * frame or the sun saw it.
						 * Smoothed four times (one
						 * texel apart, two, four, one)
						 * before the temporal pass.
						 */
						static const int32_t
							s1[2] = { 1, 1 },
							s2[2] = { 2, 2 },
							s4[2] = { 4, 4 };
						GfxTex *r_in[5] = {
							depth, scene, ao_out,
							g_fx.gimap, g_fx.gicol
						};

						rt_pass(g_fx.gi0, 0, g_ray.gi,
							NULL, r_in, 5, NULL);
						rt_pass(g_fx.gi1, 0,
							g_ray.giblur, NULL,
							&g_fx.gi0, 1, s1);
						rt_pass(g_fx.gi0, 0,
							g_ray.giblur, NULL,
							&g_fx.gi1, 1, s2);
						rt_pass(g_fx.gi1, 0,
							g_ray.giblur, NULL,
							&g_fx.gi0, 1, s4);
						rt_pass(g_fx.gi0, 0,
							g_ray.giblur, NULL,
							&g_fx.gi1, 1, s1);
					} else {
						GfxTex *gi_in[3] = {
							depth, g_fx.gimap,
							g_fx.gicol
						};

						g_fx.mip_in = 1u << 2;
						fx_pass(g_fx.gi0, 0, 0,
							g_fx.gi_pipe, NULL,
							gi_in, 3, NULL, NULL);
						g_fx.mip_in = 0;
					}
					gi_out = g_fx.gi0;
					if (u.gip[1] > 0.0f) {
						int to = g_fx.gih_at ^ 1;
						GfxTex *t_in[2] = {
							g_fx.gi0,
							g_fx.gih[g_fx.gih_at]
						};

						fx_pass(g_fx.gih[to], 0, 0,
							g_fx.gitemp_pipe, NULL,
							t_in, 2, NULL, NULL);
						gi_out = g_fx.gih[to];
						g_fx.gih_at = to;
						g_fx.gih_serial = g_serial;
					}
				}
				if (u.bloom[1] > 0.0f) {
					GfxTex *b_in[2] = {
						scene, ao_out
					}; /* shaded as the composite shades */

					g_pass = GFX_PASS_BLOOM;
					fx_pass(g_fx.b1a, 0, 0,
						g_fx.bright_pipe, NULL, b_in, 2,
						NULL, NULL);
					fx_pass(g_fx.b1b, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.b1a, 1, NULL,
						across2);
					fx_pass(g_fx.b1a, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.b1b, 1, NULL,
						down2);
					fx_pass(g_fx.b2a, 0, 0, g_fx.down_pipe,
						NULL, &g_fx.b1a, 1, NULL, NULL);
					fx_pass(g_fx.b2b, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.b2a, 1, NULL,
						across2);
					fx_pass(g_fx.b2a, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.b2b, 1, NULL,
						down2);
				}
				if (u.rays[0] > 0.0f) {
					GfxTex *mask_in[2] = { scene, depth };

					g_pass = GFX_PASS_RAYS;
					fx_pass(g_fx.ra, 0, 0,
						g_fx.raymask_pipe, NULL,
						mask_in, 2, NULL, NULL);
					fx_pass(g_fx.rb, 0, 0, g_fx.rays_pipe,
						NULL, &g_fx.ra, 1, NULL, NULL);
					fx_pass(g_fx.ra, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.rb, 1, NULL,
						across);
					fx_pass(g_fx.rb, 0, 0, g_fx.gauss_pipe,
						NULL, &g_fx.ra, 1, NULL, down);
				}
				comp_in[0] = scene;
				comp_in[1] = ao_out;
				comp_in[2] = depth;
				comp_in[3] = need_bloom ? g_fx.b1a : NULL;
				comp_in[4] = need_bloom ? g_fx.b2a : NULL;
				comp_in[5] = need_rays ? g_fx.rb : NULL;
				comp_in[6] = gi_out;
				g_pass = GFX_PASS_COMP;
				fx_pass(whole ? g_fx.src : ct, 0, 1,
					g_fx.comp_pipe, vp, comp_in, 7, NULL,
					NULL);
				if (whole)
					swap_images(ct, g_fx.src);
				if (rt && (int)g_fxs.debug == 8) {
					if (!g_ray.clay ||
					    g_ray.clay_fmt != ct->vf)
						g_ray.clay = rt_fx_pipeline(
							"CLAY", ct->vf),
						g_ray.clay_fmt = ct->vf;
					if (g_ray.clay)
						rt_pass(ct, 1, g_ray.clay, vp,
							&depth, 1, NULL);
				}
				depth->used = g_serial, depth->rec = g_cb_index;
			}
		}
	}
fx_done:
	color->scene = 0; /* effects changed it: mips are behind */
	color->used = g_serial;
	if (gfx_profiling) {
		g_fx.st_frames++;
		g_fx.st_own += s->sun_dir[3] != 0.0f;
		g_fx.st_map += g_fx.st_drawn_this;
		g_fx.st_cmin = g_fx.st_frames == 1 ||
					       g_ncasters < g_fx.st_cmin ?
				       g_ncasters :
				       g_fx.st_cmin;
		g_fx.st_cmax = g_ncasters > g_fx.st_cmax ? g_ncasters :
							   g_fx.st_cmax;
		uint64_t now = gfx_now_ns();
		if (now - g_fx.st_last > 2000000000ull) {
			fprintf(stderr,
				"[recomp] gfx: shadows: %u frames, %u with the sun's own light, %u with a map; casters %u..%u; "
				"%u cached; map %.0f units across; sun %.2f %.2f %.2f\n",
				g_fx.st_frames, g_fx.st_own, g_fx.st_map,
				g_fx.st_cmin, g_fx.st_cmax, g_fx.st_cached,
				g_fx.st_across, g_fx.sunw[0], g_fx.sunw[1],
				g_fx.sunw[2]);
			g_fx.st_last = now, g_fx.st_frames = g_fx.st_own =
						    g_fx.st_map = g_fx.st_cmax =
							    0;
			if (g_ray.st_frames)
				fprintf(stderr,
					"[recomp] gfx: ray tracing: %u frames; casters %u live, %u from the cache, %u waiting for pipelines; "
					"%llu triangles a frame\n",
					g_ray.st_frames, g_ray.st_live,
					g_ray.st_cached, g_ray.st_skipped,
					(unsigned long long)(g_ray.st_tris /
							     g_ray.st_frames));
			g_ray.st_frames = g_ray.st_live = g_ray.st_cached =
				g_ray.st_skipped = 0,
			g_ray.st_tris = 0;
		}
	}
	{
		__typeof__(g_fx.trace[0]) *t =
			&g_fx.trace[g_fx.ntrace++ % 1200];
		float inv[16];
		t->serial = g_serial, t->live = g_fx.tr_live,
		t->cached = g_fx.tr_cached, t->skipped = g_fx.tr_skipped;
		memcpy(t->fog, g_fx.tr_fog, 12);
		t->own = s->sun_dir[3] != 0.0f, t->depth = g_fx.tr_depth,
		t->dl = g_fx.tr_dl, t->al = g_fx.tr_al,
		t->strength = g_fx.tr_strength, t->day = g_fx.tr_day;
		memcpy(t->sun, g_fx.sunw, 12);
		if (gfx_mat_inverse(inv, s->view))
			memcpy(t->cam, inv + 12, 12);
		t->across = g_fx.st_across;
		g_fx.tr_live = g_fx.tr_cached = g_fx.tr_skipped = 0,
		g_fx.tr_strength = g_fx.tr_day = 0;
	}
	g_fx.st_drawn_this = 0;
	casters_clear();
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0;
}

/* --- the window: swapchain, present --- */
static const char UTIL_GLSL[] =
	"#ifdef GFX_VS\n"
	"layout(location = 0) out vec2 uv;\n"
	"layout(push_constant) uniform PC { vec4 rect; vec2 size; float scale; uint n; uvec4 text[2]; } pc;\n"
	"void main() {\n"
	"#ifdef OVERLAY\n"
	"  vec2 c = pc.rect.xy + vec2((gl_VertexIndex & 1) != 0 ? pc.rect.z : 0.0, (gl_VertexIndex & 2) != 0 ? pc.rect.w : 0.0);\n"
	"  gl_Position = vec4(c / pc.size * 2.0 - 1.0, 0.0, 1.0);\n"
	"  uv = c;\n"
	"#else\n"
	"  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
	"  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"  uv = p;\n"
	"#endif\n"
	"}\n"
	"#else\n"
	"layout(location = 0) in vec2 uv;\n"
	"layout(location = 0) out vec4 oc;\n"
	"layout(set = 0, binding = 0) uniform sampler2D t;\n"
	"layout(push_constant) uniform PC { vec4 rect; vec2 size; float scale; uint n; uvec4 text[2]; } pc;\n"
	"#ifdef OVERLAY\n"
	/*
	 * Frame-rate overlay: a 5x7 bitmap font drawn per pixel with no texture
	 * (as in gfx_metal.m)
	 */
	"const uint FONT[17 * 7] = uint[17 * 7](\n"
	"  0x0E,0x11,0x13,0x15,0x19,0x11,0x0E, 0x04,0x0C,0x04,0x04,0x04,0x04,0x0E, 0x0E,0x11,0x01,0x02,0x04,0x08,0x1F,\n"
	"  0x1F,0x02,0x04,0x02,0x01,0x11,0x0E, 0x02,0x06,0x0A,0x12,0x1F,0x02,0x02, 0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E,\n"
	"  0x06,0x08,0x10,0x1E,0x11,0x11,0x0E, 0x1F,0x01,0x02,0x04,0x08,0x08,0x08, 0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E,\n"
	"  0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C, 0x1F,0x10,0x10,0x1E,0x10,0x10,0x10, 0x1E,0x11,0x11,0x1E,0x10,0x10,0x10,\n"
	"  0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E, 0x00,0x00,0x1A,0x15,0x15,0x11,0x11, 0x00,0x00,0x0E,0x10,0x0E,0x01,0x1E,\n"
	"  0x00,0x00,0x00,0x00,0x00,0x0C,0x0C, 0x00,0x00,0x00,0x00,0x00,0x00,0x00);\n"
	"void main() {\n"
	"  vec2 p = (gl_FragCoord.xy - pc.rect.xy) / pc.scale - 2.0;\n"
	"  int cell = int(floor(p.x / 6.0)), gx = int(floor(p.x)) - cell * 6, gy = int(floor(p.y));\n"
	"  oc = vec4(0, 0, 0, 0.55);\n"
	"  if (p.x >= 0.0 && cell < int(pc.n) && gx < 5 && gy >= 0 && gy < 7) {\n"
	"    uint ch = (pc.text[cell >> 4][(cell >> 2) & 3] >> (8 * (cell & 3))) & 0xFFu;\n"
	"    if (((FONT[ch * 7u + uint(gy)] >> (4 - gx)) & 1u) != 0u) oc = vec4(1.0, 0.85, 0.2, 1.0);\n"
	"  }\n"
	"}\n"
	"#elif defined(CAS)\n"
	/*
	 * Contrast-adaptive sharpening by k (0..1), as gfx_metal.m's
	 * present_cas_fs, with optional deferred color grade in pc.rect.yzw.
	 */
	"void main() {\n"
	"  float k = pc.rect.x;\n"
	"  vec2 tx = 1.0 / vec2(textureSize(t, 0));\n"
	"  vec3 c = texture(t, uv).rgb;\n"
	"  vec3 n = texture(t, uv - vec2(0, tx.y)).rgb, so = texture(t, uv + vec2(0, tx.y)).rgb;\n"
	"  vec3 w = texture(t, uv - vec2(tx.x, 0)).rgb, e = texture(t, uv + vec2(tx.x, 0)).rgb;\n"
	"  vec3 mn = min(c, min(min(n, so), min(w, e))), mx = max(c, max(max(n, so), max(w, e)));\n"
	"  vec3 amp = sqrt(clamp(min(mn, 2.0 - mx) / max(mx, 1e-4), 0.0, 1.0));\n"
	"  vec3 lobe = -amp * mix(0.125, 0.2, clamp(k, 0.0, 1.0));\n"
	"  vec3 r = clamp((c + (n + so + w + e) * lobe) / (1.0 + 4.0 * lobe), 0.0, 1.0);\n"
	"  if (pc.rect.y > 0.0) {\n"
	"    vec3 gx = clamp(mix(vec3(dot(r, vec3(0.2126, 0.7152, 0.0722))), r, pc.rect.z), 0.0, 1.0);\n"
	"    gx = mix(gx, gx * gx * (3.0 - 2.0 * gx), pc.rect.w);\n"
	"    r = mix(r, gx, pc.rect.y);\n"
	"  }\n"
	"  oc = vec4(r, 1.0);\n"
	"}\n"
	"#else\n"
	"void main() {\n"
	"  vec3 r = texture(t, uv).rgb;\n"
	"  if (pc.rect.y > 0.0) {\n"
	"    vec3 gx = clamp(mix(vec3(dot(r, vec3(0.2126, 0.7152, 0.0722))), r, pc.rect.z), 0.0, 1.0);\n"
	"    gx = mix(gx, gx * gx * (3.0 - 2.0 * gx), pc.rect.w);\n"
	"    r = mix(r, gx, pc.rect.y);\n"
	"  }\n"
	"  oc = vec4(r, 1.0);\n"
	"}\n"
	"#endif\n"
	"#endif\n";

typedef struct UtilPC {
	float rect[4], size[2], scale;
	uint32_t n, text[8];
} UtilPC;

static VkPipeline util_pipeline(const char *define, VkFormat fmt, int blend)
{
	size_t n = sizeof(UTIL_GLSL) + 64;
	char *src = (char *)malloc(n);
	VkShaderModule vs, fs;
	VkPipeline p = VK_NULL_HANDLE;

	snprintf(src, n, "#define %s\n%s", define, UTIL_GLSL);
	vs = compile_glsl(src, 0);
	fs = compile_glsl(src, 1);
	free(src);
	if (vs && fs) {
		VkPipelineColorBlendAttachmentState b = { 0 };
		b.colorWriteMask = 0xF;
		if (blend) {
			b.blendEnable = VK_TRUE;
			b.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
			b.dstColorBlendFactor =
				VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			b.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
			b.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
		}
		static const VkDynamicState dyn[] = {
			VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR
		};
		p = make_pipeline(vs, fs, g_util_layout, &b, fmt,
				  VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
				  blend ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP :
					  VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
				  VK_POLYGON_MODE_FILL, dyn, 2, 0);
	}
	if (vs)
		vkDestroyShaderModule(g_dev, vs, NULL);
	if (fs)
		vkDestroyShaderModule(g_dev, fs, NULL);
	return p;
}

static void swap_destroy(void)
{
	for (uint32_t i = 0; i < g_swap_count; ++i) {
		vkDestroyImageView(g_dev, g_swap_views[i], NULL);
		vkDestroySemaphore(g_dev, g_swap_done[i], NULL);
	}
	free(g_swap_images), free(g_swap_views), free(g_swap_done);
	g_swap_images = NULL, g_swap_views = NULL, g_swap_done = NULL,
	g_swap_count = 0;
}

static int swap_create(void)
{
	if (!g_surface)
		return 0;
	vkDeviceWaitIdle(g_dev);
	VkSurfaceCapabilitiesKHR caps;
	VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface,
							   &caps));
	int pw = 0, ph = 0;
	if (g_window)
		SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
	VkExtent2D ext = caps.currentExtent;
	if (ext.width == 0xFFFFFFFFu)
		ext = (VkExtent2D){ (uint32_t)(pw > 0 ? pw : 1280),
				    (uint32_t)(ph > 0 ? ph : 720) };
	if (!ext.width || !ext.height)
		return 0; /* minimized */
	uint32_t nf = 0;
	vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, NULL);
	VkSurfaceFormatKHR *fs =
		(VkSurfaceFormatKHR *)calloc(nf ? nf : 1, sizeof *fs);
	vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, fs);
	VkSurfaceFormatKHR sf =
		nf ? fs[0] :
		     (VkSurfaceFormatKHR){ VK_FORMAT_B8G8R8A8_UNORM,
					   VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
	for (uint32_t i = 0; i < nf;
	     ++i) /* UNORM: the game's colors go out as they are, as on Metal */
		if ((fs[i].format == VK_FORMAT_B8G8R8A8_UNORM ||
		     fs[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
		    fs[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
			sf = fs[i];
			break;
		}
	free(fs);
	uint32_t nm = 0;
	vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, NULL);
	VkPresentModeKHR *ms =
		(VkPresentModeKHR *)calloc(nm ? nm : 1, sizeof *ms);
	vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, ms);
	VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
	if (!g_vsync)
		for (uint32_t i = 0; i < nm; ++i)
			if (ms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR ||
			    (ms[i] == VK_PRESENT_MODE_MAILBOX_KHR &&
			     mode == VK_PRESENT_MODE_FIFO_KHR))
				mode = ms[i];
	free(ms);
	uint32_t count = caps.minImageCount + 1;
	if (caps.maxImageCount && count > caps.maxImageCount)
		count = caps.maxImageCount;
	VkSwapchainCreateInfoKHR ci = {
		VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR
	};
	ci.surface = g_surface;
	ci.minImageCount = count;
	ci.imageFormat = sf.format;
	ci.imageColorSpace = sf.colorSpace;
	ci.imageExtent = ext;
	ci.imageArrayLayers = 1;
	ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.currentTransform;
	ci.compositeAlpha = (caps.supportedCompositeAlpha &
			     VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ?
				    VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR :
				    VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
	ci.presentMode = mode;
	ci.clipped = VK_TRUE;
	ci.oldSwapchain = g_swap;
	VkSwapchainKHR sc = VK_NULL_HANDLE;
	VkResult r = vkCreateSwapchainKHR(g_dev, &ci, NULL, &sc);
	swap_destroy();
	if (g_swap)
		vkDestroySwapchainKHR(g_dev, g_swap, NULL);
	g_swap = sc;
	if (r != VK_SUCCESS) {
		fprintf(stderr, "[recomp] gfx: swapchain failed: %d\n", (int)r);
		g_swap = VK_NULL_HANDLE;
		return 0;
	}
	g_swap_format = sf.format, g_swap_extent = ext;
	vkGetSwapchainImagesKHR(g_dev, g_swap, &g_swap_count, NULL);
	g_swap_images = (VkImage *)calloc(g_swap_count, sizeof(VkImage));
	g_swap_views = (VkImageView *)calloc(g_swap_count, sizeof(VkImageView));
	g_swap_done = (VkSemaphore *)calloc(g_swap_count, sizeof(VkSemaphore));
	vkGetSwapchainImagesKHR(g_dev, g_swap, &g_swap_count, g_swap_images);
	for (uint32_t i = 0; i < g_swap_count; ++i) {
		VkImageViewCreateInfo vi = {
			VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO
		};
		vi.image = g_swap_images[i];
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = g_swap_format;
		vi.subresourceRange =
			(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0,
						   1, 0, 1 };
		VK_CHECK(vkCreateImageView(g_dev, &vi, NULL, &g_swap_views[i]));
		VkSemaphoreCreateInfo si = {
			VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO
		};
		VK_CHECK(vkCreateSemaphore(g_dev, &si, NULL, &g_swap_done[i]));
	}
	if (g_present_pipe_format != g_swap_format) {
		g_present_pipe = util_pipeline("PRESENT", g_swap_format, 0);
		g_present_cas_pipe = util_pipeline("CAS", g_swap_format, 0);
		g_overlay_pipe = util_pipeline("OVERLAY", g_swap_format, 1);
		g_present_pipe_format = g_swap_format;
	}
	g_swap_stale = 0;
	fprintf(stderr, "[recomp] gfx: swapchain %ux%u, %u images, %s\n",
		ext.width, ext.height, g_swap_count,
		mode == VK_PRESENT_MODE_FIFO_KHR    ? "vsync" :
		mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" :
						      "immediate");
	return 1;
}

/*
 * Builds the overlay's text ("60 FPS 16.7ms") from the last half second's
 * presents.
 */
static void fps_tick(void)
{
	uint64_t now = gfx_now_ns();
	if (!g_fps_since)
		g_fps_since = now;
	g_fps_frames++;
	double dt = (double)(now - g_fps_since) * 1e-9;
	if (dt >= 0.5) {
		double fps = g_fps_frames / dt;
		snprintf(g_fps_text, sizeof g_fps_text, "%.0f FPS %.1fms", fps,
			 dt * 1000.0 / g_fps_frames);
		g_fps_since = now, g_fps_frames = 0;
	}
}

static void draw_overlay(VkCommandBuffer cb, uint32_t w, uint32_t h)
{
	UtilPC u;
	memset(&u, 0, sizeof u);
	for (const char *c = g_fps_text; *c && u.n < 32; ++c, ++u.n) {
		uint32_t k = *c >= '0' && *c <= '9' ? (uint32_t)(*c - '0') :
			     *c == 'F'		    ? 10 :
			     *c == 'P'		    ? 11 :
			     *c == 'S'		    ? 12 :
			     *c == 'm'		    ? 13 :
			     *c == 's'		    ? 14 :
			     *c == '.'		    ? 15 :
						      16;
		u.text[u.n >> 2] |= k << (8 * (u.n & 3));
	}
	u.scale = (float)(h >= 1400 ? 3 : 2);
	u.rect[0] = u.rect[1] = 4 * u.scale;
	u.rect[2] = (float)(u.n * 6 + 3) * u.scale, u.rect[3] = 11 * u.scale;
	u.size[0] = (float)w, u.size[1] = (float)h;
	vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_overlay_pipe);
	vkCmdPushConstants(cb, g_util_layout,
			   VK_SHADER_STAGE_VERTEX_BIT |
				   VK_SHADER_STAGE_FRAGMENT_BIT,
			   0, sizeof u, &u);
	vkCmdDraw(cb, 4, 1, 0, 0);
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from,
			  VkImageLayout to, VkPipelineStageFlags src_stage,
			  VkAccessFlags src, VkPipelineStageFlags dst_stage,
			  VkAccessFlags dst)
{
	VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	b.srcAccessMask = src, b.dstAccessMask = dst;
	b.oldLayout = from, b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img;
	b.subresourceRange =
		(VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0,
					   1 };
	vkCmdPipelineBarrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1,
			     &b);
}

/*
 * How long a frame waits for the window's next image. Some window systems never
 * hand one back (#75, KDE on Wayland at /shutdown). Then frames go unshown but
 * the game keeps running, rather than hanging in vkAcquireNextImageKHR.
 * gfx_metal.m's nextDrawable gives up after a second.
 */
#define ACQUIRE_TIMEOUT_NS 100000000ull
static uint32_t g_timeouts; /* timeouts since 60 images in a row arrived */
static uint32_t g_steady; /* images in a row since one timed out */
static VkResult g_acquire_failed =
	VK_SUCCESS; /* last acquire error logged, until an image comes */

/*
 * For a frame trace: the presents the display has shown since the last call.
 * actualPresentTime is on CLOCK_MONOTONIC, rt_monotonic_ns's clock here.
 */
static void trace_shown(void)
{
	VkPastPresentationTimingGOOGLE past[8];
	uint32_t n = 8;

	if (vkGetPastPresentationTimingGOOGLE(g_dev, g_swap, &n, past) < 0)
		return;
	for (uint32_t i = 0; i < n; ++i)
		gfx_trace_shown(past[i].actualPresentTime, 0);
}

/*
 * Draws the back buffer onto the window's next image. 0 when there is none to
 * draw to now.
 */
static int present_to_window(GfxTex *bb)
{
	if (g_swap_stale || !g_swap)
		if (!swap_create())
			return 0;
	Frame *f = &g_frames[g_frame];
	uint32_t idx = 0;
	uint64_t t0 = gfx_profiling || gfx_tracing ? gfx_now_ns() : 0;
	VkResult r = vkAcquireNextImageKHR(g_dev, g_swap, ACQUIRE_TIMEOUT_NS,
					   f->acquired, VK_NULL_HANDLE, &idx);
	if (gfx_profiling)
		g_prof.acquire_ns += gfx_now_ns() - t0;
	if (gfx_tracing)
		gfx_trace.acquire_ns += gfx_now_ns() - t0;
	if (r == VK_ERROR_OUT_OF_DATE_KHR) {
		g_swap_stale = 1;
		return 0;
	}
	if (r == VK_TIMEOUT || r == VK_NOT_READY) {
		if (!g_timeouts++)
			fprintf(stderr,
				"[recomp] gfx: no image from the window in %llu ms: frames go unshown until it gives one\n",
				ACQUIRE_TIMEOUT_NS / 1000000);
		g_steady = 0;
		return 0;
	}
	if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
		/*
		 * A lost surface or device, out of memory, and so on. The frame
		 * goes unshown, and often every one after it. Log it once per
		 * kind, so a window that stops updating shows up in the log
		 * (#107).
		 */
		if (r != g_acquire_failed) {
			fprintf(stderr,
				"[recomp] gfx: vkAcquireNextImageKHR failed (VkResult %d): frames go unshown\n",
				(int)r);
			g_acquire_failed = r;
		}
		g_steady = 0;
		return 0;
	}
	if (g_acquire_failed != VK_SUCCESS) {
		fprintf(stderr,
			"[recomp] gfx: images from the window again, after vkAcquireNextImageKHR failed (VkResult %d)\n",
			(int)g_acquire_failed);
		g_acquire_failed = VK_SUCCESS;
	}
	if (g_timeouts &&
	    ++g_steady == 60) /* one that recovers now and then logs once */
		fprintf(stderr,
			"[recomp] gfx: images from the window again, after %u acquires timed out\n",
			g_timeouts),
			g_timeouts = 0;
	gpu_sync();
	{
		VkCommandBuffer cb = g_cb;

		tex_transition(cb, bb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		image_barrier(cb, g_swap_images[idx], VK_IMAGE_LAYOUT_UNDEFINED,
			      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
			      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	}
	VkCommandBuffer cb = g_cb;
	VkRenderingAttachmentInfo ca = {
		VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO
	};
	ca.imageView = g_swap_views[idx];
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
	ri.renderArea.extent = g_swap_extent;
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &ca;
	int ts = ts_begin(cb, GFX_PASS_PRESENT);
	vkCmdBeginRendering(cb, &ri);
	VkViewport vp = {
		0, 0, (float)g_swap_extent.width, (float)g_swap_extent.height,
		0, 1
	};
	VkRect2D sc = { { 0, 0 }, g_swap_extent };
	vkCmdSetViewport(cb, 0, 1, &vp);
	vkCmdSetScissor(cb, 0, 1, &sc);
	float sharpen = g_fxs.fx != 0.0f ? g_fxs.sharpen : 0.0f;
	VkPipeline p = sharpen > 0.0f && g_present_cas_pipe ?
			       g_present_cas_pipe :
			       g_present_pipe;
	if (p) {
		vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
		UtilPC u;
		memset(&u, 0, sizeof u);
		u.rect[0] = sharpen;
		if (g_fx.grade_on && g_fx.grade_serial == g_serial) {
			u.rect[1] = g_fx.grade_k[0];
			u.rect[2] = g_fx.grade_k[1];
			u.rect[3] = g_fx.grade_k[2];
			g_fx.grade_on = 0;
		}
		vkCmdPushConstants(cb, g_util_layout,
				   VK_SHADER_STAGE_VERTEX_BIT |
					   VK_SHADER_STAGE_FRAGMENT_BIT,
				   0, sizeof u, &u);
		VkDescriptorImageInfo ii = {
			g_lin_samp, bb->view,
			VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
		};
		VkWriteDescriptorSet w = {
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
		};
		w.dstBinding = 0;
		w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w.pImageInfo = &ii;
		p_push(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_util_layout, 0, 1,
		       &w);
		vkCmdDraw(cb, 3, 1, 0, 0);
	}
	if (g_fxs.fps != 0.0f && g_overlay_pipe)
		draw_overlay(cb, g_swap_extent.width, g_swap_extent.height);
	vkCmdEndRendering(cb);
	ts_end(cb, ts);
	if (g_ts_state[g_frame] == 1)
		vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
				    g_ts_pool[g_frame], TS_FRAME + 1),
			g_ts_state[g_frame] = 2;
	image_barrier(cb, g_swap_images[idx],
		      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
	bb->used = g_serial, bb->rec = g_cb_index;
	if (g_gt_on > 0)
		gt_mark(GT_END);
	submit_ex(0, f->acquired, g_swap_done[idx]);
	VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	pi.waitSemaphoreCount = 1;
	pi.pWaitSemaphores = &g_swap_done[idx];
	pi.swapchainCount = 1;
	pi.pSwapchains = &g_swap;
	pi.pImageIndices = &idx;
	static uint32_t present_id;
	VkPresentTimeGOOGLE when = { ++present_id, 0 };
	VkPresentTimesInfoGOOGLE times = {
		VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, NULL, 1, &when
	};
	if (g_has_timing && gfx_tracing)
		pi.pNext = &times;
	r = vkQueuePresentKHR(g_queue, &pi);
	if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
		g_swap_stale = 1;
	if (g_has_timing && gfx_tracing)
		trace_shown();
	return 1;
}

static void frame_end(void)
{
	casters_clear();
	glows_clear();
	if (g_gt_on > 0 && g_cb && g_gt[g_frame].n)
		gt_mark(GT_END);
	submit(0);
	Frame *f = &g_frames[g_frame];
	/* nothing of its own: done with what went before */
	if (!f->value)
		f->value = g_submits;
	g_frame_open = 0;
	g_frame = (g_frame + 1) % FRAMES;
	g_serial++;
	atomic_store_explicit(&g_serial_pub, g_serial, memory_order_relaxed);
}

void gfx_present(GfxTex *bb)
{
	if (!g_dev)
		return;
	uint64_t present_start = gfx_profiling || gfx_tracing ? gfx_now_ns() :
								0;
	uint64_t acquired = gfx_trace.acquire_ns;
	g_present_thread = pthread_self();
	flush_pass();
	if (g_gt_on > 0)
		gt_mark(GT_SUN);
	/*
	 * The scene renderer's characters' shadows for the next frame, timed
	 * with the frame's passes. Submit all offscreen work before acquiring
	 * the swapchain image so the GPU executes while vkAcquireNextImageKHR
	 * runs.
	 */
	shadow_frame_end();
	if (g_gt_on > 0)
		gt_mark(GT_PRESENT);
	if (g_surface && bb && bb->use != GFX_USE_DEPTH) {
		if (g_cb || g_upcb) {
			tex_transition(cmd(), bb,
				       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
				       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
			submit(0);
		}
		int pw = 0, ph = 0;
		if (g_window)
			SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
		if (g_swap && pw > 0 && ph > 0 &&
		    ((uint32_t)pw != g_swap_extent.width ||
		     (uint32_t)ph != g_swap_extent.height))
			g_swap_stale = 1;
		present_to_window(bb);
	}
	fps_tick();
	fx_reload();
	frame_end();
	vk_cache_save();
	gfx_pass_tick();
	if (gfx_tracing)
		gfx_trace.present_ns += gfx_now_ns() - present_start -
					(gfx_trace.acquire_ns - acquired);
	if (gfx_profiling)
		prof_frame(present_start);
}

void gfx_finish(void)
{
	if (!g_dev)
		return;
	submit(1);
}

void gfx_resize(uint32_t w, uint32_t h)
{
	(void)w, (void)h;
	g_swap_stale = 1;
}

/* --- bring-up --- */
static void vk_pick_loader(void);

/* Called before each window is made: SDL's loader is chosen here. */
uint64_t gfx_window_flags(void)
{
	vk_pick_loader();
	return SDL_WINDOW_VULKAN;
}

static int pick_device(void)
{
	uint32_t n = 0;
	vkEnumeratePhysicalDevices(g_inst, &n, NULL);
	if (!n)
		return 0;
	VkPhysicalDevice *ds = (VkPhysicalDevice *)calloc(n, sizeof *ds);
	vkEnumeratePhysicalDevices(g_inst, &n, ds);
	const char *want =
		getenv("FFXI_GPU"); /* a name to prefer, part of it */
	int best = -1, best_score = -1;
	uint32_t best_q = 0;
	for (uint32_t i = 0; i < n; ++i) {
		VkPhysicalDeviceProperties p;
		vkGetPhysicalDeviceProperties(ds[i], &p);
		if (p.apiVersion < VK_API_VERSION_1_3)
			continue;
		uint32_t nq = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(ds[i], &nq, NULL);
		VkQueueFamilyProperties *qs =
			(VkQueueFamilyProperties *)calloc(nq, sizeof *qs);
		vkGetPhysicalDeviceQueueFamilyProperties(ds[i], &nq, qs);
		int q = -1;
		for (uint32_t j = 0; j < nq && q < 0; ++j) {
			VkBool32 present = VK_TRUE;
			if (g_surface)
				vkGetPhysicalDeviceSurfaceSupportKHR(
					ds[i], j, g_surface, &present);
			if ((qs[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
			    present)
				q = (int)j;
		}
		free(qs);
		uint32_t ne = 0;
		vkEnumerateDeviceExtensionProperties(ds[i], NULL, &ne, NULL);
		VkExtensionProperties *es = (VkExtensionProperties *)calloc(
			ne ? ne : 1, sizeof *es);
		vkEnumerateDeviceExtensionProperties(ds[i], NULL, &ne, es);
		int push = 0, swap = 0;
		for (uint32_t j = 0; j < ne; ++j)
			push |= !strcmp(es[j].extensionName,
					VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
				swap |=
				!strcmp(es[j].extensionName,
					VK_KHR_SWAPCHAIN_EXTENSION_NAME);
		free(es);
		if (q < 0 || !push || (g_surface && !swap))
			continue;
		int score =
			p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ?
				4 :
			p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ?
				3 :
			p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 1 :
								      2;
		if (want && *want && strstr(p.deviceName, want))
			score += 100;
		if (score > best_score)
			best = (int)i, best_score = score, best_q = (uint32_t)q;
	}
	if (best >= 0)
		g_phys = ds[best], g_qfam = best_q;
	free(ds);
	return best >= 0;
}

/* Whether the device lists extension name. */
static int dev_has(VkPhysicalDevice d, const char *name)
{
	uint32_t n = 0;
	int has = 0;

	vkEnumerateDeviceExtensionProperties(d, NULL, &n, NULL);
	VkExtensionProperties *es =
		(VkExtensionProperties *)calloc(n ? n : 1, sizeof(*es));
	vkEnumerateDeviceExtensionProperties(d, NULL, &n, es);
	for (uint32_t i = 0; i < n; ++i)
		has |= !strcmp(es[i].extensionName, name);
	free(es);
	return has;
}

/* Whether the loader lists instance extension name. */
static int inst_has(const char *name)
{
	uint32_t n = 0;
	int has = 0;

	vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
	VkExtensionProperties *es =
		(VkExtensionProperties *)calloc(n ? n : 1, sizeof(*es));
	vkEnumerateInstanceExtensionProperties(NULL, &n, es);
	for (uint32_t i = 0; i < n; ++i)
		has |= !strcmp(es[i].extensionName, name);
	free(es);
	return has;
}

static const char *g_loader; /* the loader asked of SDL; NULL: not yet */

/*
 * The one Vulkan loader for SDL and volk: FFXI_VK_LOADER's path, else (on
 * the Mac) Homebrew's, else SDL's own search. SDL loads it before the first
 * window; volk then takes its functions from SDL.
 */
static void vk_pick_loader(void)
{
	const char *tries[2] = { getenv("FFXI_VK_LOADER"), NULL };

	if (g_loader)
		return;
#ifdef __APPLE__
	tries[1] = "/opt/homebrew/lib/libvulkan.1.dylib";
#endif
	for (int i = 0; i < 2; ++i) {
		if (!tries[i] || !*tries[i])
			continue;
		if (SDL_Vulkan_LoadLibrary(tries[i])) {
			g_loader = tries[i];
			return;
		}
		if (i == 0)
			fprintf(stderr, "[recomp] gfx: FFXI_VK_LOADER %s: %s\n",
				tries[0], SDL_GetError());
	}
	if (SDL_Vulkan_LoadLibrary(NULL)) /* else tried again next time */
		g_loader = "SDL's default";
}

/* The path of the loader SDL holds, for the log. */
static const char *vk_loader_path(void *gipa)
{
#ifdef __APPLE__
	Dl_info di;

	if (dladdr(gipa, &di) && di.dli_fname)
		return di.dli_fname;
#endif
	(void)gipa;
	return g_loader ? g_loader : "SDL's default";
}

static GfxTex *dummy_texture(int type)
{
	GfxTex *t = tex_create(type, F_A8R8G8B8, 1, 1, 1, GFX_USE_SAMPLE,
			       VK_FORMAT_UNDEFINED, 1);
	return t; /* cleared to zeros at creation */
}

static GfxTex *white_texture(void)
{
	GfxTex *t = tex_create(GFX_TEX_2D, F_A8R8G8B8, 1, 1, 1, GFX_USE_SAMPLE,
			       VK_FORMAT_UNDEFINED, 1);

	if (t) {
		VkCommandBuffer cb = upcmd();
		VkClearColorValue c = { { 1.0f, 1.0f, 1.0f, 1.0f } };
		VkImageSubresourceRange rng = { t->aspect, 0, 1, 0, 1 };

		tex_transition(cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			       VK_PIPELINE_STAGE_2_TRANSFER_BIT,
			       VK_ACCESS_2_TRANSFER_WRITE_BIT);
		vkCmdClearColorImage(cb, t->img,
				     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c,
				     1, &rng);
		tex_transition(cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
				       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
			       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		t->filled = 1u;
	}
	return t;
}

int gfx_init(void *window, int vsync)
{
	if (g_dev) {
		/*
		 * Already up (host64's sign-in screen, on this same window):
		 * apply the game's present interval.
		 */
		if (g_vsync != vsync)
			g_vsync = vsync, g_swap_stale = 1;
		return 1;
	}
	g_window = (SDL_Window *)window;
	g_vsync = vsync;
	if (!SDL_Vulkan_GetVkGetInstanceProcAddr())
		vk_pick_loader();
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)
		SDL_Vulkan_GetVkGetInstanceProcAddr();

	if (!gipa) {
		fprintf(stderr, "[recomp] gfx: no Vulkan loader: %s\n",
			SDL_GetError());
		return 0;
	}
	volkInitializeCustom(gipa);
	const char *loader = vk_loader_path((void *)gipa);
	glslang_initialize_process();

	/* The instance: what SDL needs for the window's surface */
	uint32_t nsdl = 0;
	const char *const *sdl_ext =
		g_window ? SDL_Vulkan_GetInstanceExtensions(&nsdl) : NULL;
	const char *ext[16];
	uint32_t next = 0;
	for (uint32_t i = 0; i < nsdl && next < 15; ++i)
		ext[next++] = sdl_ext[i];
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	app.pApplicationName = "FINAL FANTASY XI";
	app.pEngineName = "XI on Anything";
	app.apiVersion = VK_API_VERSION_1_3;
	const char *layers[1] = { "VK_LAYER_KHRONOS_validation" };
	const char *val = getenv("FFXI_VK_VALIDATION");
	VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	/* drivers over Metal (MoltenVK, KosmicKrisp) are listed only so */
	if (inst_has(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
		ext[next++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
		ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
	}
	ici.pApplicationInfo = &app;
	ici.enabledExtensionCount = next;
	ici.ppEnabledExtensionNames = ext;
	ici.enabledLayerCount = val && val[0] == '1' ? 1 : 0;
	ici.ppEnabledLayerNames = layers;
	VkResult r = vkCreateInstance(&ici, NULL, &g_inst);
	if (r != VK_SUCCESS && ici.enabledLayerCount)
		ici.enabledLayerCount = 0,
		r = vkCreateInstance(&ici, NULL, &g_inst);
	if (r != VK_SUCCESS) {
		fprintf(stderr, "[recomp] gfx: no Vulkan instance (%d)\n",
			(int)r);
		return 0;
	}
	volkLoadInstance(g_inst);
	if (g_window &&
	    !SDL_Vulkan_CreateSurface(g_window, g_inst, NULL, &g_surface)) {
		fprintf(stderr,
			"[recomp] gfx: no Vulkan surface for the window: %s\n",
			SDL_GetError());
		g_surface = VK_NULL_HANDLE;
	}
	if (!pick_device()) {
		fprintf(stderr,
			"[recomp] gfx: no Vulkan 1.3 device with push descriptors%s\n",
			g_surface ? " that can present" : "");
		return 0;
	}
	vkGetPhysicalDeviceProperties(g_phys, &g_props);
	g_ubo_align = g_props.limits.minUniformBufferOffsetAlignment;
	if (g_ubo_align < 16)
		g_ubo_align = 16;
	g_ssbo_align = g_props.limits.minStorageBufferOffsetAlignment;
	if (g_ssbo_align < 16)
		g_ssbo_align = 16;
	VkPhysicalDeviceVulkan12Properties p12 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES
	};
	VkPhysicalDevicePushDescriptorPropertiesKHR pdp = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR
	};
	{
		VkPhysicalDeviceProperties2 p2 = {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2
		};

		p2.pNext = &p12;
		p12.pNext = &pdp;
		vkGetPhysicalDeviceProperties2(g_phys, &p2);
		g_max_push_desc =
			pdp.maxPushDescriptors ? pdp.maxPushDescriptors : 32;
		fprintf(stderr,
			"[recomp] gfx: Vulkan %u.%u.%u on %s, driver %s %s, loader %s\n",
			VK_API_VERSION_MAJOR(g_props.apiVersion),
			VK_API_VERSION_MINOR(g_props.apiVersion),
			VK_API_VERSION_PATCH(g_props.apiVersion),
			g_props.deviceName, p12.driverName, p12.driverInfo,
			loader);
	}

	/*
	 * The device: Vulkan 1.3's dynamic rendering and state, 1.2's timeline
	 * semaphores
	 */
	VkPhysicalDeviceFeatures have;
	vkGetPhysicalDeviceFeatures(g_phys, &have);
	VkPhysicalDeviceVulkan12Features have12 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
	};
	VkPhysicalDeviceAccelerationStructureFeaturesKHR have_as = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR
	};
	VkPhysicalDeviceRayQueryFeaturesKHR have_rq = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR
	};
	VkPhysicalDeviceFeatures2 have2 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
	};
	have2.pNext = &have12;
	have12.pNext = &have_as, have_as.pNext = &have_rq;
	vkGetPhysicalDeviceFeatures2(g_phys, &have2);
	/*
	 * Ray tracing (rt_capture): ray queries over acceleration structures,
	 * buffers by address, vertex functions that write (the capture), and
	 * the alpha tests' textures indexed per ray
	 */
	{
		uint32_t ne = 0;
		vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ne, NULL);
		VkExtensionProperties *es = (VkExtensionProperties *)calloc(
			ne ? ne : 1, sizeof *es);
		vkEnumerateDeviceExtensionProperties(g_phys, NULL, &ne, es);
		for (uint32_t j = 0; j < ne; ++j)
			g_has_timing |= !strcmp(
				es[j].extensionName,
				VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
		int found = 0;
		for (uint32_t j = 0; j < ne; ++j)
			found +=
				!strcmp(es[j].extensionName,
					VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) ||
				!strcmp(es[j].extensionName,
					VK_KHR_RAY_QUERY_EXTENSION_NAME) ||
				!strcmp(es[j].extensionName,
					VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
		free(es);
		/*
		 * FFXI_RT_OFF=1 turns it off, for a driver whose builds
		 * misbehave. lavapipe on aarch64 (Mesa 25.2), the Linux test
		 * box on an ARM Mac, faults in its own structure builder, so
		 * that CPU device gets none.
		 */
		const char *no = getenv("FFXI_RT_OFF");
		int cpu_arm = 0;
#if defined(__aarch64__)
		cpu_arm = g_props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
#endif
		g_has_rt = found == 3 && have_as.accelerationStructure &&
			   have_rq.rayQuery && have12.bufferDeviceAddress &&
			   have.vertexPipelineStoresAndAtomics &&
			   have12.shaderSampledImageArrayNonUniformIndexing &&
			   have12.descriptorBindingPartiallyBound &&
			   !(no && no[0] == '1') && !cpu_arm;
	}
	g_has_bc = have.textureCompressionBC,
	g_has_aniso = have.samplerAnisotropy,
	g_has_lines = have.fillModeNonSolid;
	g_has_large_points = have.largePoints,
	g_has_mirror_once = have12.samplerMirrorClampToEdge;
	g_max_aniso = g_props.limits.maxSamplerAnisotropy;
	{
		uint32_t max_si =
			p12.maxPerStageDescriptorUpdateAfterBindSampledImages;
		uint32_t set_si =
			p12.maxDescriptorSetUpdateAfterBindSampledImages;
		uint32_t max_sp =
			p12.maxPerStageDescriptorUpdateAfterBindSamplers;
		uint32_t set_sp = p12.maxDescriptorSetUpdateAfterBindSamplers;
		const char *nb_env = getenv("FFXI_BINDLESS_OFF");
		int bindless_ok;

		if (set_si < max_si)
			max_si = set_si;
		if (set_sp < max_sp)
			max_sp = set_sp;
		bindless_ok =
			!(nb_env && nb_env[0] == '1') &&
			have12.descriptorBindingSampledImageUpdateAfterBind &&
			have12.descriptorBindingPartiallyBound &&
			have12.runtimeDescriptorArray &&
			have12.shaderSampledImageArrayNonUniformIndexing &&
			max_si >= 1024 + BINDLESS_CUBE_MAX + 16 &&
			max_sp >= 64 + 8;
		if (bindless_ok) {
			uint32_t si_avail = max_si - BINDLESS_CUBE_MAX - 16;
			uint32_t sp_avail = max_sp - 8;

			g_bindless.tex_cap = si_avail < BINDLESS_TEX_MAX ?
						     si_avail :
						     BINDLESS_TEX_MAX;
			g_bindless.cube_cap = BINDLESS_CUBE_MAX;
			g_bindless.samp_cap = sp_avail < BINDLESS_SAMP_MAX ?
						      sp_avail :
						      BINDLESS_SAMP_MAX;
			g_has_bindless = 1;
		}
	}
	VkPhysicalDeviceFeatures en = { 0 };
	en.textureCompressionBC = have.textureCompressionBC;
	en.samplerAnisotropy = have.samplerAnisotropy;
	en.fillModeNonSolid = have.fillModeNonSolid;
	en.largePoints = have.largePoints;
	en.depthClamp = have.depthClamp;
	g_has_clamp = have.depthClamp;
	en.vertexPipelineStoresAndAtomics = g_has_rt ? VK_TRUE : VK_FALSE;
	VkPhysicalDeviceRayQueryFeaturesKHR en_rq = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR
	};
	en_rq.rayQuery = VK_TRUE;
	VkPhysicalDeviceAccelerationStructureFeaturesKHR en_as = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR
	};
	en_as.accelerationStructure = VK_TRUE;
	en_as.pNext = &en_rq;
	VkPhysicalDeviceVulkan13Features en13 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES
	};
	en13.dynamicRendering = VK_TRUE;
	en13.synchronization2 = VK_TRUE;
	en13.pNext = g_has_rt ? &en_as : NULL;
	VkPhysicalDeviceVulkan12Features en12 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
	};
	en12.pNext = &en13;
	en12.timelineSemaphore = VK_TRUE;
	if (gt_enabled() && !(en12.hostQueryReset = have12.hostQueryReset))
		g_gt_on = 0;
	en12.samplerMirrorClampToEdge = have12.samplerMirrorClampToEdge;
	if (g_has_rt)
		en12.bufferDeviceAddress =
			en12.shaderSampledImageArrayNonUniformIndexing =
				en12.descriptorBindingPartiallyBound = VK_TRUE;
	if (g_has_bindless) {
		en12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
		en12.descriptorBindingPartiallyBound = VK_TRUE;
		en12.runtimeDescriptorArray = VK_TRUE;
		en12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
	}
	VkPhysicalDeviceFeatures2 en2 = {
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
	};
	en2.pNext = &en12;
	en2.features = en;
	float prio = 1.0f;
	VkDeviceQueueCreateInfo qi = {
		VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO
	};
	qi.queueFamilyIndex = g_qfam;
	qi.queueCount = 1;
	qi.pQueuePriorities = &prio;
	const char *dext[8] = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
	uint32_t ndext = 1;
	/* a driver over another API must have its limits enabled */
	if (dev_has(g_phys, "VK_KHR_portability_subset"))
		dext[ndext++] = "VK_KHR_portability_subset";
	if (g_surface)
		dext[ndext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
	g_has_timing &= g_surface != VK_NULL_HANDLE;
	if (g_has_timing)
		dext[ndext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
	if (g_has_rt)
		dext[ndext++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
		dext[ndext++] = VK_KHR_RAY_QUERY_EXTENSION_NAME,
		dext[ndext++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
	VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	dci.pNext = &en2;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qi;
	dci.enabledExtensionCount = ndext;
	dci.ppEnabledExtensionNames = dext;
	r = vkCreateDevice(g_phys, &dci, NULL, &g_dev);
	if (r != VK_SUCCESS) {
		fprintf(stderr, "[recomp] gfx: no Vulkan device (%d)\n",
			(int)r);
		g_dev = VK_NULL_HANDLE;
		return 0;
	}
	volkLoadDevice(g_dev);
	vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);
	p_push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(
		g_dev, "vkCmdPushDescriptorSetKHR");

	VmaVulkanFunctions vf = { 0 };
	vf.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
	vf.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
	VmaAllocatorCreateInfo ai = { 0 };
	ai.flags = g_has_rt ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT :
			      0;
	ai.pVulkanFunctions = &vf;
	ai.vulkanApiVersion = VK_API_VERSION_1_3;
	ai.physicalDevice = g_phys;
	ai.device = g_dev;
	ai.instance = g_inst;
	VK_CHECK(vmaCreateAllocator(&ai, &g_vma));

	/* D24S8: D32_SFLOAT_S8_UINT (Metal's choice), else D24_UNORM_S8_UINT */
	VkFormatProperties fp;
	vkGetPhysicalDeviceFormatProperties(g_phys,
					    VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
	g_depth_format = (fp.optimalTilingFeatures &
			  VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ?
				 VK_FORMAT_D32_SFLOAT_S8_UINT :
				 VK_FORMAT_D24_UNORM_S8_UINT;

	VkSemaphoreTypeCreateInfo st = {
		VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO
	};
	st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	sci.pNext = &st;
	VK_CHECK(vkCreateSemaphore(g_dev, &sci, NULL, &g_tl));
	for (int i = 0; i < FRAMES; ++i) {
		VkCommandPoolCreateInfo pci = {
			VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO
		};
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		pci.queueFamilyIndex = g_qfam;
		VK_CHECK(vkCreateCommandPool(g_dev, &pci, NULL,
					     &g_frames[i].pool));
		VkSemaphoreCreateInfo bsi = {
			VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO
		};
		VK_CHECK(vkCreateSemaphore(g_dev, &bsi, NULL,
					   &g_frames[i].acquired));
	}
	/*
	 * Per-pass timestamps (gfx_pass_timing), where the queue supports them
	 */
	{
		uint32_t nq = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &nq, NULL);
		VkQueueFamilyProperties *qp = (VkQueueFamilyProperties *)calloc(
			nq ? nq : 1, sizeof *qp);
		vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &nq, qp);
		uint32_t bits = g_qfam < nq ? qp[g_qfam].timestampValidBits : 0;
		free(qp);
		VkQueryPoolCreateInfo qi = {
			VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO
		};
		qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
		qi.queryCount = TS_QUERIES;
		int ok = bits > 0 && g_props.limits.timestampPeriod > 0.0f;
		for (int i = 0; ok && i < FRAMES; ++i)
			ok = vkCreateQueryPool(g_dev, &qi, NULL,
					       &g_ts_pool[i]) == VK_SUCCESS;
		if (ok)
			g_ts_mask = bits >= 64 ? ~0ull : (1ull << bits) - 1,
			g_ts_period = (double)g_props.limits.timestampPeriod;
	}

	/* The draw functions' bindings (gfx_msl.h), pushed per draw */
	VkDescriptorSetLayoutBinding b[B_COUNT];
	uint32_t nb = 0;
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	for (uint32_t s = 0; s < GFX_NSTREAMS; ++s)
		b[nb++] = (VkDescriptorSetLayoutBinding){
			B_STREAM0 + s, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
			VK_SHADER_STAGE_VERTEX_BIT, NULL
		};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_SHADOW, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_RT_OUT, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_RT_C, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_RT_IDX, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
		VK_SHADER_STAGE_VERTEX_BIT, NULL
	};
	for (uint32_t i = 0; i < 8; ++i)
		b[nb++] = (VkDescriptorSetLayoutBinding){
			B_TEX0 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
			1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL
		};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_WATER_U, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_WATER_COL, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	b[nb++] = (VkDescriptorSetLayoutBinding){
		B_WATER_DEPTH, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	VkDescriptorSetLayoutCreateInfo dl = {
		VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
	};
	dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	dl.bindingCount = nb;
	dl.pBindings = b;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_dsl));
	VkPipelineLayoutCreateInfo pl = {
		VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO
	};
	pl.setLayoutCount = 1;
	pl.pSetLayouts = &g_dsl;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &g_layout));
	/* The present's and overlay's: one texture, and push constants */
	VkDescriptorSetLayoutBinding ub = {
		0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
		VK_SHADER_STAGE_FRAGMENT_BIT, NULL
	};
	dl.bindingCount = 1;
	dl.pBindings = &ub;
	VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &dl, NULL, &g_util_dsl));
	VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT |
					    VK_SHADER_STAGE_FRAGMENT_BIT,
				    0, sizeof(UtilPC) };
	pl.pSetLayouts = &g_util_dsl;
	pl.pushConstantRangeCount = 1;
	pl.pPushConstantRanges = &pcr;
	VK_CHECK(vkCreatePipelineLayout(g_dev, &pl, NULL, &g_util_layout));

	void *p;
	host_buffer(256, STATIC_USAGE, 0, &g_dummy, &g_dummy_mem, &p);
	memset(p, 0, 256);
	g_dummy2d = dummy_texture(GFX_TEX_2D);
	g_white2d = white_texture();
	g_dummycube = dummy_texture(GFX_TEX_CUBE);
	/*
	 * The fixed samplers, clamped: linear (present, effects), nearest, and
	 * the depth maps' comparing one (LESSEQUAL), filtered where the device
	 * filters both of the maps' depth formats
	 */
	VkSamplerCreateInfo ps = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	ps.magFilter = ps.minFilter = VK_FILTER_LINEAR;
	ps.addressModeU = ps.addressModeV = ps.addressModeW =
		VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	ps.maxLod = 0.25f;
	VK_CHECK(vkCreateSampler(g_dev, &ps, NULL, &g_lin_samp));
	ps.magFilter = ps.minFilter = VK_FILTER_NEAREST;
	VK_CHECK(vkCreateSampler(g_dev, &ps, NULL, &g_near_samp));
	VkFilter zf = VK_FILTER_LINEAR;
	for (int i = 0; i < 2; ++i) {
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(
			g_phys, i ? VK_FORMAT_D16_UNORM : VK_FORMAT_D32_SFLOAT,
			&fp);
		if (!(fp.optimalTilingFeatures &
		      VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
			zf = VK_FILTER_NEAREST;
	}
	ps.magFilter = ps.minFilter = zf;
	ps.compareEnable = VK_TRUE;
	ps.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	VK_CHECK(vkCreateSampler(g_dev, &ps, NULL, &g_cmp_samp));
	bindless_init();

	const char *prof = getenv("FFXI_PROFILE");
	gfx_profiling = prof && prof[0] && prof[0] != '0';
	atomic_store_explicit(&g_dev_ready, 1, memory_order_release);
	fx_config();
	const char *show = getenv("FFXI_FPS");
	if (show && show[0] == '0')
		g_fxs.fps = 0.0f;

	vk_cache_load();
	if (!g_sync_pipelines) {
		long cores = sysconf(_SC_NPROCESSORS_ONLN);
		g_workers = cores > 4 ? 3 : cores > 2 ? 2 : 1;
		for (int i = 0; i < g_workers; ++i) {
			pthread_t t;
			pthread_create(&t, NULL, worker, NULL);
			pthread_detach(t);
		}
		prewarm_pipelines();
	}
	if (g_surface)
		swap_create();
	fprintf(stderr, "[recomp] gfx: Vulkan %u.%u on %s%s%s\n",
		VK_API_VERSION_MAJOR(g_props.apiVersion),
		VK_API_VERSION_MINOR(g_props.apiVersion), g_props.deviceName,
		g_has_bc ? "" : " (no BC textures)",
		g_has_rt ? " (ray queries)" : "");
	return 1;
}

#if defined(GFX_QUEUE)
void gfx_tex_read_then(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		       uint32_t pitch, GfxqCall *call)
{
	gfx_tex_read(t, face, level, dst, pitch);
	gfxq_call_done(call);
}
#endif
