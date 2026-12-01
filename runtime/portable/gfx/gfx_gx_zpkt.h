/*
 * The zone's packet runtime, the back end's half. A zone submesh draw whose way
 * found its Z4 record is drawn inside a segment of such draws by xiwl's
 * wl_d3d8_pkt_draw: lists only where GX holds another record's, the instance's
 * matrices once an instance, then the light set, fog and texture factor where
 * they moved. A refusal closes the segment and the caller takes the whole
 * path. Included by gfx_gx.c and by its host test.
 */
#pragma once
#include <stdint.h>
#include <string.h>

#include "gfx_gx_zone4.h"
#include "hitclock_probe.h"

/*
 * whether the back end's 2-second Z4 lines are due: FFXI_GX_ZONE4_LOG,
 * _ZONE4RAW_LOG or the runtime's FFXI_GX_ZPKT_LOG, the [zpkt] line being one of
 * them. The console check's dry boot sets FFXI_GX_ZPKT_LOG alone.
 */
static inline int zpkt_lines_due(int z4_log, int z4r_log, int zpkt_log)
{
	return z4_log || z4r_log || zpkt_log;
}

struct GxZpktStats {
	uint64_t asked, drawn, nolist, refused, cont;
	uint64_t why[WL_D3D8_PKT_WHY_COUNT];
};

/*
 * the slot's vertex list of the record's layout (its tag the record's), and its
 * list node
 */
static inline const WlGxDirectList *
zpkt_glist(const struct GfxNative *x, uint32_t tag, struct NativeList **out)
{
	for (struct NativeList *k = x->list ? (struct NativeList *)*x->list :
					      NULL;
	     k; k = k->alt)
		if (k->gl.tag == tag && k->gl.bytes)
			return *out = k, &k->gl;
	return NULL;
}

/*
 * the direct external draw's fields the runtime reads of the entry
 * (zone_external's: direct, colour 0 given and its range)
 */
static inline void zpkt_external(const struct GfxNative *x, WlD3d8External *e)
{
	memset(e, 0, sizeof(*e));
	e->direct = true;
	e->has_color = true;
	memcpy(e->color_lo, x->crange, 12);
	memcpy(e->color_hi, x->crange + 3, 12);
}

/*
 * whether every stage the record reads with none bound has none in this draw:
 * `bound`, the stages the draw would give the device a texture at (gfx_gx.c's
 * set_stages rule, z4h_tex_bound; a way's tag names stage 0's texture and the
 * read set the others' by the game's handles, and a handle may come to name a
 * copy with the same generation)
 */
static inline int zpkt_nonebound_ok(const WlD3d8Z4Rec *r, uint32_t bound)
{
	return !(wl_d3d8_z4_rec_nonebound(r) & bound);
}

/*
 * what the device asks of the caller to make a light set at the run
 * (WlD3d8PktIn.give): the caller's lighting state given to the device
 * (`lights`, gfx_gx.c's set_lighting of the draw's packet; the tests' own) and
 * the entry's whole external draw (zone_external's: its box, colour range and
 * vertices)
 */
struct ZpktGive {
	void (*lights)(void *ctx);
	void *ctx;
	const struct GfxNative *x;
};
static bool zpkt_give(void *ctx, WlD3d8External *full)
{
	const struct ZpktGive *g = (const struct ZpktGive *)ctx;

	if (!g || !g->lights)
		return false;
	g->lights(g->ctx);
	zone_external(g->x, full);
	return true;
}

/*
 * a runtime hit: 1 drawn; 0 not (the segment closed, *why the device's reason:
 * the caller's whole path draws it). dry: 1 a dry check's draw from a full
 * reload, 2 one as the segment left GX: its state sent, its vertex list not
 * called, 1 returned; the caller reads GX's state, closes the segment and has
 * the whole path draw it. bound: the stages the draw gives a texture at (a
 * stage the record reads with none bound must have none: zpkt_nonebound_ok);
 * give: what the device asks to make a light set at the run (NULL: none given,
 * such a draw refused)
 */
static int zpkt_draw(struct Zone4 *z, WlD3d8Device *dev,
		     const struct GfxNative *x, struct Z4Entry *ze,
		     const WlD3d8PktIn *in_, uint32_t n, uint32_t gx_frame,
		     struct GxZoneStats *st, struct GxZpktStats *ps,
		     unsigned int dry, unsigned int *why, uint32_t bound,
		     const struct ZpktGive *give)
{
	ps->asked++;
	struct NativeList *l = NULL;
	const WlGxDirectList *g =
		zpkt_glist(x, wl_d3d8_z4_rec_tag(ze->rec), &l);
	if (!g) {
		ps->nolist++;
		*why = WL_D3D8_PKT_NOLIST;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	if (!zpkt_nonebound_ok(ze->rec, bound)) {
		ps->refused++;
		ps->why[WL_D3D8_PKT_TEXTURE]++;
		*why = WL_D3D8_PKT_TEXTURE;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	WlD3d8External e;

	zpkt_external(x, &e);
	WlD3d8PktIn in = *in_;
	struct ZpktGive gv;

	in.owner = x->owner;
	if (give && give->lights) {
		gv = *give;
		gv.x = x;
		in.give = zpkt_give;
		in.ctx = &gv;
	} else {
		in.give = NULL;
		in.ctx = NULL;
	}
	if (dry)
		wl_d3d8_pkt_dry_next(dry == 1);
	HC_BEGIN(WL_HC_ZDEV);
	const bool drawn = wl_d3d8_pkt_draw(dev, ze->rec, &e, &in, g, why);

	HC_END(WL_HC_ZDEV);
	if (!drawn) {
		ps->refused++,
			ps->why[*why < WL_D3D8_PKT_WHY_COUNT ? *why : 0]++;
		wl_d3d8_pkt_exit(dev, WL_D3D8_PKT_EXIT_MISS);
		return 0;
	}
	zone4_touch(z, ze);
	l->gx_frame = gx_frame;
	if (dry)
		return 1;
	st->list_calls++;
	st->draws++;
	st->verts += n;
	ps->drawn++;
	return 1;
}
