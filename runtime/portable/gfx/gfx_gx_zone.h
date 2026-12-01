/*
 * The zone's own display lists, the device's half. The includer defines struct
 * NativeList (a slot's list, its memory and the other layout's list) and
 * native_release. For a zone draw (GfxDraw.native, zone 1): zone_ready before
 * any state is set, then the state, then zone_device_draw, which calls the
 * entry's list or records one from the cache's words. Vertices are read only
 * once the device has taken the draw and no kept list fits its layout, so a
 * refused draw costs nothing. Included by gfx_gx.c and by its host test.
 */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/device.h"

#if defined(__wii__) || defined(GEKKO)
#include <malloc.h>
#define ZONE_MEMALIGN(bytes) memalign(32, (bytes))
#else
static inline void *zone_memalign(size_t bytes)
{
	void *p = NULL;

	return posix_memalign(&p, 32, bytes) == 0 ? p : NULL;
}
#define ZONE_MEMALIGN(bytes) zone_memalign(bytes)
#endif

/* counted (gfx_gx.c's "[gx] zone:" line; the test's checks) */
struct GxZoneStats {
	uint64_t draws, verts; /* drawn so (from a list, or sent at once) */
	/* lists recorded; of them, for a slot that kept another layout's */
	uint64_t lists_made, again;
	uint64_t list_calls, list_bytes, list_kb, sent;
	uint64_t fallback; /* the old path, every reason */
	/* the old path: the frame's build budget or the cache's room spent */
	uint64_t waiting;
	uint64_t refused; /* the old path: the device refused it (why below) */
	/* nothing to draw (the device's WL_D3D8_EXT_NOTHING) */
	uint64_t nothing;
	uint64_t no_memory; /* no memory for a list: sent at once, not kept */
	/*
	 * the device has no list for it (its room 0): the old path from now on
	 */
	uint64_t no_room;
	uint64_t why[WL_D3D8_EXT_WHY_COUNT];
};

static void native_release(void *list);

static struct NativeList *zone_list_new(uint32_t room)
{
	struct NativeList *nl =
		room ? (struct NativeList *)calloc(1, sizeof(*nl)) : NULL;

	if (nl)
		nl->mem = ZONE_MEMALIGN(room);
	if (nl && !nl->mem) {
		free(nl);
		nl = NULL;
	}
	if (nl)
		nl->zone = 1;
	return nl;
}

static void zone_list_keep(const struct GfxNative *x, struct NativeList *nl,
			   uint32_t room, struct GxZoneStats *st)
{
	struct NativeList *prev = (struct NativeList *)*x->list;
	int32_t delta = (int32_t)(room + sizeof(*nl));

	nl->bytes = room;
	st->list_bytes += room, st->list_kb += (room + 1023) >> 10,
		st->lists_made++;
	if (prev) {
		st->again++;
		for (struct NativeList *k = prev->alt; k; k = k->alt)
			delta -= (int32_t)(k->bytes + sizeof(*k));
		native_release(prev->alt);
		prev->alt = NULL;
	}
	nl->alt = prev;
	*x->list = nl;
	if (x->held)
		x->held(x->owner, delta);
}

/*
 * The old processor-lit draw cannot warm a GX-lit layout. Build the original Z1
 * strip under the same budget and lifetime as any other Z1 list, without a
 * device Begin or a GX submission.
 */
static inline struct NativeList *zone_market_list(WlD3d8Device *dev,
						  const struct GfxNative *x,
						  uint32_t tag,
						  struct GxZoneStats *st)
{
	if (!x->list || !x->words || !x->can_record || !x->can_record(x->owner))
		return st->waiting++, (struct NativeList *)NULL;
	const uint32_t room = wl_d3d8_zgx_strip_room(dev, tag, x->nverts);

	if (!room)
		return st->no_room++, (struct NativeList *)NULL;
	const uint32_t *w =
		x->words(x->owner, room + (uint32_t)sizeof(struct NativeList));
	if (!w)
		return st->waiting++, (struct NativeList *)NULL;
	struct NativeList *nl = zone_list_new(room);

	if (!nl)
		return st->no_memory++, (struct NativeList *)NULL;
	if (!wl_d3d8_zgx_strip_record(dev, tag, w, x->nverts, nl->mem, room,
				      &nl->gl)) {
		free(nl->mem);
		free(nl);
		return st->no_room++, (struct NativeList *)NULL;
	}
	zone_list_keep(x, nl, room, st);
	return nl;
}

/*
 * before the draw's state is set: 1 when it may be drawn so (a list of it kept,
 * or a recording the frame's budget would take), else 0 (the old path; counted)
 */
static int zone_ready(const struct GfxNative *x, uint32_t n, uint32_t fvf,
		      struct GxZoneStats *st)
{
	if (fvf != 0x152u || n != x->nverts || !x->list || !x->words ||
	    !x->can_record)
		return 0;
	if (!*x->list && !x->can_record(x->owner))
		/* (built at a later frame: the old path now, nothing read) */
		return st->waiting++, 0;
	return 1;
}

_Static_assert(sizeof(WlD3d8VtxNc) == 16,
	       "brightvtx: struct GfxNative.vtx's four words a vertex");

/*
 * the direct external draw of the entry: its box and colour 0's range;
 * (brightvtx) its vertices' normals and colours where the entry keeps them
 */
static void zone_external(const struct GfxNative *x, WlD3d8External *e)
{
	memset(e, 0, sizeof(*e));
	e->direct = true;
	e->has_color = true;
	e->box_known = true;
	memcpy(e->box_lo, x->box, 12);
	memcpy(e->box_hi, x->box + 3, 12);
	memcpy(e->color_lo, x->crange, 12);
	memcpy(e->color_hi, x->crange + 3, 12);
	if (x->vtx && wl_d3d8_get_brightvtx()) {
		uint32_t n = 0;
		const uint32_t *w = x->vtx(x->owner, &n, 0);

		e->vtx = w && n == x->nverts ?
				 (const WlD3d8VtxNc *)(const void *)w :
				 NULL;
		e->vtx_n = e->vtx ? n : 0;
		e->vtx_key = x->vtx_key;
	}
}

/*
 * (brightvtx) a begin the device refused for its lights past the bound of
 * colour 0's range (bright-inexact), with no vertices given: the entry's
 * normals and colours made, given from the next draw of it on
 */
static void zone_bright_ask(WlD3d8Device *dev, const struct GfxNative *x,
			    const WlD3d8External *e, unsigned int why)
{
	if (why == WL_D3D8_EXT_LIGHT && !e->vtx && x->vtx &&
	    wl_d3d8_get_brightvtx() &&
	    wl_d3d8_ff_last_why(dev) == WL_D3D8_FFWHY_BRIGHT_INEXACT) {
		uint32_t n = 0;
		(void)x->vtx(x->owner, &n, 1);
	}
}

/*
 * the device's refusal of a begin counted: 1 nothing to draw (done), 0 the old
 * path
 */
static int zone_refused(unsigned int why, struct GxZoneStats *st)
{
	st->why[why < WL_D3D8_EXT_WHY_COUNT ? why : 0]++;
	if (why == WL_D3D8_EXT_NOTHING)
		return st->nothing++, 1;
	return st->refused++, 0;
}

static int zone_device_lists(WlD3d8Device *dev, const struct GfxNative *x,
			     uint32_t prim, uint32_t n, uint32_t gx_frame,
			     struct GxZoneStats *st, const WlD3d8External *ep);

/*
 * the draw's state set: the device's direct external draw, the slot's list
 * called or one recorded and called. 1 drawn (or nothing to draw), 0 the old
 * path (the device's state is every draw's: the old path sets its own as ever).
 */
static int zone_device_draw(WlD3d8Device *dev, const struct GfxNative *x,
			    uint32_t prim, uint32_t n, uint32_t gx_frame,
			    struct GxZoneStats *st)
{
	WlD3d8External e;

	zone_external(x, &e);
	unsigned int why = 0;

	if (!wl_d3d8_external_begin(dev, &e, &why))
		return zone_bright_ask(dev, x, &e, why), zone_refused(why, st);
	return zone_device_lists(dev, x, prim, n, gx_frame, st, &e);
}

/*
 * A new list of the zone draw recorded and called. 0 when the frame's budget
 * or room is spent: the old path draws it this frame.
 */
static int zone_list_make(WlD3d8Device *dev, const struct GfxNative *x,
			  const WlD3d8External *e, uint32_t prim, uint32_t n,
			  uint32_t room, uint32_t gx_frame,
			  struct GxZoneStats *st)
{
	const uint32_t *w =
		x->words(x->owner, room + (uint32_t)sizeof(struct NativeList));
	WlD3d8External a = *e;
	struct NativeList *nl;

	if (!w) {
		st->waiting++;
		return 0;
	}
	a.position = w;
	a.normal = w + 3;
	a.color = w + 6;
	a.texcoord = w + 7;
	a.position_stride = a.normal_stride = a.color_stride =
		a.texcoord_stride = 4u * GFX_ZONE_WORDS;
	nl = zone_list_new(room);
	if (nl &&
	    wl_d3d8_external_record_direct(dev, &a, prim, n, nl->mem, room,
					   &nl->gl) &&
	    wl_d3d8_external_call(dev, &nl->gl)) {
		nl->gx_frame = gx_frame;
		st->list_calls++;
		zone_list_keep(x, nl, room, st);
		return 1;
	}
	if (nl) {
		free(nl->mem);
		free(nl);
	}
	st->no_memory += !nl;
	/* drawn, not kept */
	wl_d3d8_external_send_direct(dev, &a, prim, n);
	st->sent++;
	return 1;
}

/*
 * the draw begun (or run again: Z3): the slot's list called, or one recorded
 * and called; the draw ended. 1 drawn, 0 the old path (nothing drawn)
 */
static int zone_device_lists(WlD3d8Device *dev, const struct GfxNative *x,
			     uint32_t prim, uint32_t n, uint32_t gx_frame,
			     struct GxZoneStats *st, const WlD3d8External *ep)
{
	struct NativeList *l = (struct NativeList *)*x->list;
	const WlD3d8External e = *ep;
	int done = 0;

	for (struct NativeList *k = l; k && !done; k = k->alt)
		if (wl_d3d8_external_call(dev, &k->gl)) {
			k->gx_frame = gx_frame;
			st->list_calls++;
			done = 1;
		}
	if (!done) {
		/*
		 * recorded under this layout and called; the slot keeps it and
		 * the one before (another layout's)
		 */
		uint32_t room = wl_d3d8_external_room_direct(dev, prim, n);

		if (room)
			done = zone_list_make(dev, x, &e, prim, n, room,
					      gx_frame, st);
		/* no list of it under this device: the old path from now on */
		else if (x->never)
			x->never(x->owner);
		if (!room)
			st->no_room++;
	}
	wl_d3d8_external_end(dev);
	if (!done)
		return 0;
	st->draws++;
	st->verts += n;
	return 1;
}

/*
 * ---- stage Z3: the PS2's DMA CALL of a group's packet with only its matrix
 * changed. A zone draw whose state matches the last one's but for its world is
 * run again by the device (wl_d3d8_external_again) and its list called.
 * Refused (0), the caller sets the world and begins as usual.
 * FFXI_GX_ZONE3_DRY=N checks one run in N against a full begin: GX must send
 * nothing more, and what the run sent must match bit for bit.
 */
struct GxZone3Stats {
	uint64_t asked, runs, runs_tex, no_list, drawn_old;
	uint64_t refused[WL_D3D8_Z3_WHY_COUNT];
	/*
	 * the dry check: runs compared with begin's draw of the same, different
	 * (and what: the first one's), begin's refusal of a draw the run took
	 */
	uint64_t compared, different, begin_refused;
	/* (the runs since the last checked, FFXI_GX_ZONE3_DRY=N) */
	uint32_t dry_tick;
	uint64_t diff_fifo[WL_GX_FIFO_KINDS];
	uint64_t diff_field;
	char first[160];
};

static inline int zone3_same(const void *a, const void *b, size_t n)
{
	return memcmp(a, b, n) == 0;
}

/*
 * the dry check's comparison of a run's sends (a) with begin's (b), and the
 * FIFO's bytes begin sent after the run
 */
static inline int zone3_compare(const WlD3d8ExtSent *a, const WlD3d8ExtSent *b,
				const uint64_t *f0, const uint64_t *f1,
				struct GxZone3Stats *z)
{
	const char *what = NULL;
	int diff = 0;

	for (unsigned int k = 0; k < WL_GX_FIFO_KINDS; ++k)
		if (k != WL_GX_FIFO_VERTEX && f1[k] != f0[k]) {
			z->diff_fifo[k]++;
			if (!diff)
				what = k == WL_GX_FIFO_STATE ?
					       "begin sent state bytes" :
				       k == WL_GX_FIFO_TEV ?
					       "begin sent TEV bytes" :
				       k == WL_GX_FIFO_TEXTURE ?
					       "begin sent texture bytes" :
				       k == WL_GX_FIFO_TLUT ?
					       "begin sent TLUT bytes" :
				       k == WL_GX_FIFO_ARRAY ?
					       "begin sent array bytes" :
				       k == WL_GX_FIFO_MATRIX ?
					       "begin sent matrix bytes" :
					       "begin sent layout bytes";
			diff = 1;
		}
	if (!diff) {
		if (!zone3_same(a->pos, b->pos, sizeof(a->pos)))
			what = "the position matrix";
		else if (!zone3_same(a->proj, b->proj, sizeof(a->proj)) ||
			 a->ortho != b->ortho)
			what = "the projection";
		else if (a->fog != b->fog ||
			 (a->fog &&
			  (!zone3_same(&a->fog_near, &b->fog_near, 4) ||
			   !zone3_same(&a->fog_far, &b->fog_far, 4))))
			what = "the fog's planes";
		else if (a->fog_type_held != b->fog_type_held ||
			 !zone3_same(a->fog_held, b->fog_held,
				     sizeof(a->fog_held)))
			what = "the fog GX holds";
		else if (a->lit != b->lit || a->eye != b->eye ||
			 (a->lit && !zone3_same(&a->lighting, &b->lighting,
						sizeof(a->lighting))))
			what = "the lights";
		else if (a->lit && !a->vtx_material &&
			 a->material != b->material)
			what = "the material";
		else if (a->program != b->program)
			what = "the program";
		else if (a->tag != b->tag)
			what = "the layout";
		else if (!zone3_same(a->textures, b->textures,
				     sizeof(a->textures)))
			what = "the textures";
		if (what) {
			z->diff_field++;
			diff = 1;
		}
	}
	if (diff) {
		if (!z->different && what) {
			char line[160];
			int m = snprintf(line, sizeof(line), "%s", what);
			unsigned long long fd[WL_GX_FIFO_KINDS];

			for (int k = 0; k < WL_GX_FIFO_KINDS; ++k)
				fd[k] = f1[k] - f0[k];

			if (m > 0 && (size_t)m < sizeof(line))
				snprintf(
					line + m, sizeof(line) - (size_t)m,
					" (FIFO bytes after the run: state %llu tev %llu tex %llu matrix %llu layout %llu)",
					fd[WL_GX_FIFO_STATE],
					fd[WL_GX_FIFO_TEV],
					fd[WL_GX_FIFO_TEXTURE],
					fd[WL_GX_FIFO_MATRIX],
					fd[WL_GX_FIFO_LAYOUT]);
			memcpy(z->first, line, sizeof(z->first));
		}
		z->different++;
	}
	z->compared++;
	return diff;
}

/*
 * a zone draw (its state set as ever, its world not): run again by the device
 * and its list called (1, drawn), not run (0: nothing sent; the caller sets the
 * world and begins it, zone_device_draw), or run and then drawn by neither (-1:
 * no list of its layout and none recorded, or, dry, begin refused it: the old
 * path; the device's world is the draw's). dry: the dry check above for one run
 * in `dry` (0 none; begin's draw of the same draws it; the comparison counted).
 */
static inline int zone3_device_draw(WlD3d8Device *dev,
				    const struct GfxNative *x, uint32_t prim,
				    uint32_t n, uint32_t gx_frame,
				    struct GxZoneStats *st,
				    struct GxZone3Stats *z,
				    const float world[16], unsigned int dry)
{
	WlD3d8External e;
	unsigned int why = 0;

	z->asked++;
	if (!*x->list)
		/* (no list kept yet: begin's, which records one) */
		return z->no_list++, 0;
	zone_external(x, &e);
	if (!wl_d3d8_external_again(dev, &e, world, &why)) {
		z->refused[why < WL_D3D8_Z3_WHY_COUNT ? why : 0]++;
		return 0;
	}
	z->runs++;
	/* (run with its textures bound: the device's answer) */
	z->runs_tex += why == WL_D3D8_Z3_TEXTURE;
	if (dry && ++z->dry_tick >= dry) {
		z->dry_tick = 0;
		WlD3d8ExtSent a, b;
		uint64_t f0[WL_GX_FIFO_KINDS], f1[WL_GX_FIFO_KINDS];
		(void)wl_d3d8_external_sent(dev, &a);
		wl_d3d8_external_end(
			dev); /* (nothing drawn: no draw counted) */
		wl_gx_shadow_fifo_counts(f0);
		if (!wl_d3d8_external_begin(dev, &e, &why)) {
			z->begin_refused++;
			z->different++;
			z->compared++;
			if (z->different == 1)
				snprintf(
					z->first, sizeof(z->first),
					"begin refused a draw the run took (%s)",
					wl_d3d8_ext_why_name(why));
			return zone_refused(why, st) ? 1 : -1;
		}
		wl_gx_shadow_fifo_counts(f1);
		(void)wl_d3d8_external_sent(dev, &b);
		(void)zone3_compare(&a, &b, f0, f1, z);
	}
	if (!zone_device_lists(dev, x, prim, n, gx_frame, st, &e))
		/*
		 * (no list of its layout, none recorded: the old path; its
		 * world set already)
		 */
		return z->drawn_old++, -1;
	return 1;
}

/*
 * gfx_gx.c's zone_draw after its state set (set_stages, set_raster,
 * set_lighting, the viewport and the declaration): the world and the projection
 * given to the device where they changed (`valid`, `lwv`, `lproj`: what the
 * device holds, as gfx_gx.c's L keeps it for every path; IDENTITY the view),
 * and the draw made. z3: the run first (the world given to it, not set here
 * unless the projection changed too or no list is kept yet); not run, the world
 * set and the draw begun as Z1's. dry: zone3_device_draw's. 1 drawn, 0 the old
 * path.
 */
static inline int zone3_world_draw(WlD3d8Device *dev, const struct GfxNative *x,
				   uint32_t prim, uint32_t n, uint32_t gx_frame,
				   struct GxZoneStats *st,
				   struct GxZone3Stats *z, int z3,
				   unsigned int dry, const float wv[16],
				   const float proj[16], int *valid,
				   float lwv[16], float lproj[16])
{
	static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0,
					 0, 0, 1, 0, 0, 0, 0, 1 };
	int world_left = 0;

	if (!*valid || memcmp(lwv, wv, 64) || memcmp(lproj, proj, 64)) {
		if (z3 && *valid && !memcmp(lproj, proj, 64) && *x->list)
			/*
			 * (Z3: the world the run's to give the device; set
			 * below when it is not run)
			 */
			world_left = 1;
		else {
			wl_d3d8_set_transform(dev, 6, wv);
			wl_d3d8_set_transform(dev, 0, ident);
			wl_d3d8_set_transform(dev, 1, proj);
			memcpy(lwv, wv, 64);
			memcpy(lproj, proj, 64);
		}
	}
	*valid = 1;
	if (z3) {
		const int r = zone3_device_draw(dev, x, prim, n, gx_frame, st,
						z, wv, dry);
		if (r != 0) {
			memcpy(lwv, wv,
			       /* (the device's world now: the run set it) */
			       64);
			return r > 0;
		}
		if (world_left) {
			wl_d3d8_set_transform(dev, 6, wv);
			memcpy(lwv, wv, 64);
		}
	}
	return zone_device_draw(dev, x, prim, n, gx_frame, st);
}

/*
 * the [gxzone3] clock: zone_draw's draws, the runs among them, their time (when
 * timed) and the frames, by the lever's state at each ([0] paused: every zone
 * draw begun as Z1's; [1] on), so that an A/B's windows of either state read
 * alike
 */
struct GxZone3Clock {
	uint64_t ns[2], draws[2], runs[2], frames[2];
};

/*
 * gfx_gx.c's zone_draw once Z3 is armed: the draw made by draw(ctx, on) and
 * counted by the lever's state `on`, timed by now when given
 * (FFXI_GX_ZONE3_LOG: the clock's reads paid only then)
 */
static inline int zone3_clocked(struct GxZone3Clock *c,
				const struct GxZone3Stats *z, int on,
				uint64_t (*now)(void),
				int (*draw)(void *ctx, int on), void *ctx)
{
	on = on != 0;
	const uint64_t runs = z->runs, t0 = now ? now() : 0;
	const int r = draw(ctx, on);

	c->ns[on] += now ? now() - t0 : 0;
	c->draws[on]++;
	c->runs[on] += z->runs != runs;
	return r;
}

static inline void zone3_clock_frame(struct GxZone3Clock *c, int on)
{
	c->frames[on != 0]++;
}

/*
 * the clock from `then` to `now`, a part for each state that had frames: "on: F
 * frames, zone draws D a frame (runs R), zone_draw M ms a frame, U us a draw"
 * (timed: else "untimed"); the characters written
 */
static inline int zone3_clock_text(char *out, size_t size,
				   const struct GxZone3Clock *now,
				   const struct GxZone3Clock *then, int timed)
{
	int at = 0;

	if (size)
		out[0] = 0;
	for (int k = 1; k >= 0; --k) {
		const uint64_t f = now->frames[k] - then->frames[k],
			       d = now->draws[k] - then->draws[k];
		const uint64_t ns = now->ns[k] - then->ns[k],
			       r = now->runs[k] - then->runs[k];
		if (!f || at < 0 || (size_t)at >= size)
			continue;
		if (timed)
			at += snprintf(
				out + at, size - (size_t)at,
				"%s%s: %llu frames, zone draws %.1f a frame (runs %.1f), zone_draw %.2f ms a frame, %.1f us a draw",
				at ? "; " : "", k ? "on" : "paused",
				(unsigned long long)f, (double)d / (double)f,
				(double)r / (double)f,
				(double)ns / (double)f / 1e6,
				d ? (double)ns / (double)d / 1e3 : 0.0);
		else
			at += snprintf(
				out + at, size - (size_t)at,
				"%s%s: %llu frames, zone draws %.1f a frame (runs %.1f), untimed",
				at ? "; " : "", k ? "on" : "paused",
				(unsigned long long)f, (double)d / (double)f,
				(double)r / (double)f);
	}
	if (!at && size)
		at = snprintf(out, size, "no frames");
	return at;
}
