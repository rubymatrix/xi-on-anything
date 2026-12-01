/*
 * The zone on GX, PS2-style.
 *
 * The PS2's DrawBGModel wrote one small packet per model and had the DMA call
 * each submesh's prebuilt VU1 packet by reference; the PC client's f_1017df90
 * sets every state and DrawPrimitives each submesh from a static vertex buffer,
 * whose vertices our device then reads from guest memory into its arrays (or
 * fetches and sends) at every frame: in the Markets' crowd about 18 of
 * DrawPrimitive's 35% of the samples are that per-vertex work, the arrays too
 * small for the view. Here:
 * - each such draw (d3d8.c's zone tag: FVF 0x152, stride 36, stream 0 alone, a
 *   vertex buffer neither dynamic nor a water model's, no indices, a list or a
 *   strip) is an entry of a cache of our own (gxzone_core.c), keyed by (the
 *   buffer, its memory, first vertex, primitive count, primitive), made at its
 *   first sight: its vertices' box and colour 0's range, read once from the
 *   guest's bytes;
 * - the game's draw goes on as ever (its states, its matrices, its lights: the
 *   same packet), and the back end (gfx_gx.c) draws it through the device's
 *   direct external draw (xiwl's wl_d3d8_external_begin with direct): its
 *   vertices recorded once inline into a display list under the device's layout
 *   (a slot per layout), then called; the device takes its own lighting
 *   decisions as for any draw, from the box and colour 0's range;
 * - an entry is dropped when its buffer is locked for writing (the buffer then
 *   marked dynamic: never cached again) or released, past the cap (the least
 *   recently drawn, never one drawn this frame or the last), its list given
 *   back to the back end (freed once the GPU is past the last frame that called
 *   it);
 * - builds and recordings are spread over frames (FFXI_GX_ZONE_BUILD_KB a frame
 *   of the guest's bytes read): a draw whose entry or list is not made yet goes
 *   the old way that frame, as does one the device would light on the
 *   processor; the vertices are read for a recording only once the device has
 *   taken the draw (one it refuses costs no read, no budget and gives up no
 *   entry), and an entry's first recording at the frame it was built is paid by
 *   its build;
 * - the lever's pause (host/levers.inc gxzone) drops every entry and list (the
 *   buffers' dynamic marks kept): paused, the cache holds nothing, so an A/B
 *   shows the lists' memory both ways. gxworld (the instance's DrawBGModel done
 *   from the host at lod_pick) is host/gxworld.c's, FFXI_GX_WORLD=1:
 *   FFXI_GX_ZONE=2 is 1.
 * FFXI_GX_ZONE_DRY=1: on any host, the entries made (no lists) and each zone
 * draw's vertices compared with what its entry was built from (a buffer written
 * without the lock the cache follows); the game draws as ever.
 * FFXI_GX_ZONE_LOG=1: a "[gxzone]" line every 2 s. FFXI_GX_ZONE_KB (2048): the
 * cache's cap (its lists and entries); FFXI_GX_ZONE_BUILD_KB (256): a frame's
 * builds.
 */
#include "gxzone.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8.h"
#include "gfx.h"
#include "gxroom.h"
#include "gxzone_core.h"
#include "runtime.h"

static int g_mode; /* FFXI_GX_ZONE: 0 off, 1 the tag */
static int g_dry; /* FFXI_GX_ZONE_DRY */
static int g_log; /* FFXI_GX_ZONE_LOG */
static int g_ready; /* the cache made, the hooks set */
static int g_paused;
static struct GxzCache g_cache;
static uint32_t g_frame;
/*
 * (a recording's staging: given back at the frame's end when past WORDS_KEEP)
 */
static uint32_t *g_words;
static uint32_t g_words_cap, g_words_peak;
enum {
	/* words (64 KB) */
	WORDS_KEEP = 16384
};
static struct GfxNative g_nat;

static struct {
	uint32_t floor_waits, asked, given, paused, recorded, recorded_kb,
		waiting, nolist, nolist_now, dry_draws, dry_stale, frames;
	uint32_t left[GXZ_WHY_COUNT];
	uint64_t since, words_ns;
} g_n;

static int env_int(const char *k, int def)
{
	const char *e = getenv(k);

	return e && e[0] ? atoi(e) : def;
}

static void release_list(void *list)
{
	const struct D3d8NativeBackend *be = d3d8_native_backend_get();

	if (be && be->release)
		be->release(list);
}

static void watch(uint32_t iface, int released)
{
	if (g_ready)
		gxz_buffer(&g_cache, iface, released);
}

/*
 * whether a recording of the entry would be taken now (its first at the frame
 * it was built: paid by the build), and room for its list may be found (a draw
 * past the cap in a still view: not begun by the device at every frame)
 */
static int can_record(void *owner)
{
	const struct GxzEntry *e = (const struct GxzEntry *)owner;

	if (gxroom_low())
		return ++g_n.floor_waits, 0;
	return (e->built_frame == g_frame ||
		gxz_can_take(&g_cache, e->n * GXZ_STRIDE)) &&
	       gxz_may_room(&g_cache, e->n * GXZ_STRIDE);
}

/*
 * the entry's vertices for a recording of list_bytes, the budget charged (not
 * at the frame it was built) and room sought for the list, as nine host words
 * each
 */
static const uint32_t *words(void *owner, uint32_t list_bytes)
{
	struct GxzEntry *e = (struct GxzEntry *)owner;
	uint32_t read = e->n * GXZ_STRIDE;

	if (!gxz_take(&g_cache, list_bytes > read ? list_bytes : read,
		      e->built_frame == g_frame ? 0u : read))
		return ++g_n.waiting, (const uint32_t *)NULL;
	if (e->n * GXZ_WORDS > g_words_cap) {
		uint32_t cap = e->n * GXZ_WORDS < 4096 ? 4096 :
							 e->n * GXZ_WORDS;
		uint32_t *w = (uint32_t *)realloc(g_words, (size_t)cap * 4);

		if (!w)
			return ++g_n.waiting, (const uint32_t *)NULL;
		g_words = w;
		g_words_cap = cap;
	}
	uint64_t t0 = rt_monotonic_ns();

	gxz_words(e, g_words);
	g_n.words_ns += rt_monotonic_ns() - t0;
	g_n.recorded++;
	g_n.recorded_kb += (e->n * GXZ_STRIDE + 1023) >> 10;
	g_words_peak = g_words_cap > g_words_peak ? g_words_cap : g_words_peak;
	return g_words;
}

static void never(void *owner)
{
	((struct GxzEntry *)owner)->nolist = 1;
	++g_n.nolist_now;
}

static void held(void *owner, int32_t bytes)
{
	gxz_held(&g_cache, (struct GxzEntry *)owner, bytes);
}

/*
 * (brightvtx) the entry's normals and colours for the device's vertices'
 * verdict: kept, or made when asked
 */
static const uint32_t *vtx(void *owner, uint32_t *n, int make)
{
	struct GxzEntry *e = (struct GxzEntry *)owner;
	const uint32_t *w = gxz_nc(&g_cache, e, make);
	*n = w ? e->n : 0;
	return w;
}

/*
 * (zpktfast 16) g_nat holds fill_native's fields that are no entry's own
 * (nothing else writes g_nat)
 */
static int g_nat_full;
static const struct GfxNative *fill_native(struct GxzEntry *e)
{
	g_nat_full = 1;
	memset(&g_nat, 0, sizeof(g_nat));
	g_nat.zone = 1;
	g_nat.nverts = e->n;
	g_nat.box = e->box;
	g_nat.crange = e->crange;
	g_nat.list = &e->list;
	g_nat.can_record = can_record;
	g_nat.words = words;
	g_nat.never = never;
	g_nat.held = held;
	g_nat.vtx = vtx;
	g_nat.vtx_key = e->hash;
	g_nat.owner = e;
	return &g_nat;
}

static const struct GfxNative *lookup(uint32_t vb, uint32_t mem, uint32_t size,
				      uint32_t first, uint32_t prim,
				      uint32_t count)
{
	if (!g_ready)
		return NULL;
	if (g_mode && !d3d8_native_backend_get()) {
		/*
		 * (asked at the first draw: the back end is made after the
		 * setup)
		 */
		rt_log("[gxzone] FFXI_GX_ZONE=1: this back end does not draw display lists of the zone (the Wii's GX alone): off; FFXI_GX_ZONE_DRY=1 checks the cache on any\n");
		g_mode = 0;
		g_ready = 0;
		d3d8_zone_hook(NULL, 0);
		d3d8_zone_native_hook(NULL);
		d3d8_zone_native_lean_hook(NULL);
		return NULL;
	}
	++g_n.asked;
	if (g_paused)
		return ++g_n.paused, (const struct GfxNative *)NULL;
	int why = 0;
	struct GxzEntry *e = gxz_get(&g_cache, vb, mem, size, first, prim,
				     count, g_frame, &why);
	if (!e)
		return ++g_n.left[why < GXZ_WHY_COUNT ? why : 0],
		       (const struct GfxNative *)NULL;
	if (e->nolist)
		/* (the device has no list for it: the old path) */
		return ++g_n.nolist, (const struct GfxNative *)NULL;
	if (g_dry) {
		/*
		 * the game draws; its vertices now against what the entry was
		 * built from
		 */
		++g_n.dry_draws;
		if (gxz_hash_now(e) != e->hash) {
			if (g_n.dry_stale++ < 4)
				rt_log("[gxzone] dry: buffer %08x first %u count %u prim %u: its vertices changed since its entry was built, and no lock for writing said so\n",
				       vb, first, count, prim);
			/* (made again from what it holds now) */
			gxz_buffer(&g_cache, vb, 1);
		}
		return NULL;
	}
	++g_n.given;
	return fill_native(e);
}

/*
 * the entry's struct GfxNative from the entry itself (what lookup returns for
 * it): the record of a way names its gxzone entry, so a hit asks no hash. The
 * record ends with the entry (gxz_drop_hook), so the entry is alive; stamped
 * once a frame (C5)
 */
static const struct GfxNative *native_of(const void *owner)
{
	struct GxzEntry *e = (struct GxzEntry *)owner;

	if (!g_ready || g_paused || g_dry || !e || e->nolist)
		return NULL;
	++g_n.asked;
	++g_n.given;
	gxz_touch(&g_cache, e, g_frame);
	return fill_native(e);
}

/*
 * native_of with the packet filled in the entry's own fields alone: the others
 * are fill_native's at every fill (zero, the zone's mark and the four
 * functions), and g_nat is written by fill_native alone
 */
static const struct GfxNative *native_of_lean(const void *owner)
{
	struct GxzEntry *e = (struct GxzEntry *)owner;

	if (!g_ready || g_paused || g_dry || !e || e->nolist)
		return NULL;
	if (!g_nat_full)
		return native_of(owner);
	++g_n.asked;
	++g_n.given;
	gxz_touch(&g_cache, e, g_frame);
	g_nat.nverts = e->n;
	g_nat.box = e->box;
	g_nat.crange = e->crange;
	g_nat.list = &e->list;
	g_nat.vtx_key = e->hash;
	g_nat.owner = e;
	return &g_nat;
}

void gxzone_setup(void)
{
	g_paused = 0;
	memset(&g_n, 0, sizeof(g_n));
#if defined(FFXI_WII)
	/* gxzone on by default on the Wii, as zone4's ground */
	g_mode = env_int("FFXI_GX_ZONE", 1);
#else
	g_mode = env_int("FFXI_GX_ZONE", 0);
#endif
	g_dry = env_int("FFXI_GX_ZONE_DRY", 0);
	g_log = env_int("FFXI_GX_ZONE_LOG", 0);
	if (g_mode > 1)
		rt_log("[gxzone] FFXI_GX_ZONE=%d: gxzone (1); gxworld is FFXI_GX_WORLD=1 (host/gxworld.c)\n",
		       g_mode),
			g_mode = 1;
	if (g_dry && g_mode)
		rt_log("[gxzone] FFXI_GX_ZONE_DRY=1 with FFXI_GX_ZONE=1: the dry check alone (the game draws)\n"),
			g_mode = 0;
	if (env_int("FFXI_GX_ZONE_PACK", 0))
		rt_log("[gxzone] FFXI_GX_ZONE_PACK=1: packed vertices are not made (the device records its own layout's floats)\n");
	if (!g_mode && !g_dry)
		return;
	uint32_t kb = (uint32_t)env_int("FFXI_GX_ZONE_KB", 2048),
		 build = (uint32_t)env_int("FFXI_GX_ZONE_BUILD_KB", 256);
	gxz_init(&g_cache, kb << 10, build << 10, release_list);
	if (!d3d8_add_buffer_watch(watch)) {
		rt_log("[gxzone] no room for its buffer watch: off\n");
		return;
	}
	d3d8_zone_hook(lookup, g_dry);
	d3d8_zone_native_hook(g_dry ? NULL : native_of);
	d3d8_zone_native_lean_hook(g_dry ? NULL : native_of_lean);
	g_ready = 1;
	g_n.since = rt_monotonic_ns();
	rt_log("[gxzone] %s: a cache of %u KB, builds of %u KB a frame\n",
	       g_mode ?
		       "the zone's draws kept as display lists of their vertices and called (gxzone, FFXI_GX_ZONE=1)" :
		       "the dry check: the game draws, its zone vertex buffers compared with the cache's (FFXI_GX_ZONE_DRY=1)",
	       kb, build);
}

int gxzone_on(void)
{
	return g_ready;
}

int gxzone_pause(int paused)
{
	if (!g_ready || !g_mode)
		return -1;
	if (g_paused != !!paused) {
		uint32_t kb = g_cache.bytes >> 10, n = g_cache.n;

		if (paused)
			/*
			 * (their lists given back: paused holds nothing, its
			 * memory shown in an A/B)
			 */
			gxz_drop_entries(&g_cache);
		rt_log("[gxzone] gxzone %s (a lever)\n",
		       paused ? "paused: every zone draw the old path" :
				"back");
		if (paused)
			rt_log("[gxzone] paused: %u entries and their lists given up (%u KB; the lists freed once the GPU is past them)\n",
			       n, kb);
	}
	if (g_paused != !!paused)
		g_cache.gen++;
	g_paused = !!paused;
	return 0;
}

int gxzone_paused(void)
{
	return g_paused;
}
/*
 * the zone cache's generation: another at every entry built or dropped, and at
 * a pause or a resume
 */
uint32_t gxzone_gen(void)
{
	return g_cache.gen;
}

int gxzone_box(uint32_t vb, uint32_t mem, uint32_t first, uint32_t prim,
	       uint32_t count, float out[6])
{
	if (!g_ready || g_paused)
		return 0;
	const struct GxzEntry *e =
		gxz_peek(&g_cache, vb, mem, first, prim, count);
	if (!e || !e->n)
		return 0;
	memcpy(out, e->box, 6 * sizeof(float));
	return 1;
}

void gxzone_frame(void)
{
	if (!g_ready)
		return;
	++g_frame;
	++g_n.frames;
	gxz_frame(&g_cache, g_frame);
	if (g_words_cap > WORDS_KEEP)
		/* (a large draw's staging not kept past its frame) */
		free(g_words), g_words = NULL, g_words_cap = 0;
	uint64_t now = rt_monotonic_ns();

	if (!g_log || now - g_n.since < 2000000000ull)
		return;
	double s = (double)(now - g_n.since) * 1e-9,
	       fr = g_n.frames ? (double)g_n.frames : 1.0;
	const struct GxzCache *c = &g_cache;

	rt_log("[gxzone] %.1f s, a frame: zone draws %.1f, given the back end %.1f, left: waiting %.1f, full %.1f, dynamic %.1f, range %.1f, memory %.1f, no list possible %.1f, paused %.1f; built %.1f (%.1f KB), recorded %.1f (%.1f KB, %.2f ms; staging at most %u KB), the budget or room spent at a recording %.1f, entries found to have no list %u; kept %u entries of %u buffers, %u KB (peak %u) of %u; their vertices %u KB (peak %u), a frame's set at most %u KB; dropped: written %u, released %u, evicted %u (lists %u); buffers marked dynamic %u",
	       s, g_n.asked / fr, g_n.given / fr, g_n.left[GXZ_WAIT] / fr,
	       g_n.left[GXZ_FULL] / fr, g_n.left[GXZ_DYNAMIC] / fr,
	       g_n.left[GXZ_RANGE] / fr, g_n.left[GXZ_MEMORY] / fr,
	       g_n.nolist / fr, g_n.paused / fr, c->built / fr,
	       c->built_kb / fr, g_n.recorded / fr, g_n.recorded_kb / fr,
	       (double)g_n.words_ns * 1e-6 / fr, g_words_peak >> 8,
	       g_n.waiting / fr, g_n.nolist_now, c->n, c->bufs_n,
	       c->bytes >> 10, c->peak_bytes >> 10, c->cap_bytes >> 10,
	       c->vbytes >> 10, c->peak_vbytes >> 10,
	       c->peak_frame_vbytes >> 10, c->dropped_written,
	       c->dropped_released, c->evicted, c->released_lists,
	       c->marked_dynamic);
	rt_log("; MEM2 floor %u KB: %.1f recordings a frame waited for room",
	       gxroom_floor_kb(), g_n.floor_waits / fr);
	if (c->nc_bytes || c->nc_made || c->nc_refused)
		rt_log("; brightvtx: normals and colours of %u KB held, %u made, %u refused",
		       c->nc_bytes >> 10, c->nc_made, c->nc_refused);
	if (g_dry)
		rt_log("; dry: %u draws compared, %u changed without a lock\n",
		       g_n.dry_draws, g_n.dry_stale);
	else
		rt_log("\n");
	memset(&g_n, 0, sizeof(g_n));
	gxz_counts_clear(&g_cache);
	g_n.since = now;
	g_words_peak = 0;
}
