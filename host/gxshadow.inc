/*
 * The character ground shadow drawn natively. Included by host64.c after
 * ps2eng.inc; levers.inc drives it.
 *
 * The wrap of f_101865b0 (shadow_ground: the PC's KO_ShadowMapping, called
 * from KzObject::Draw for every actor) walks the map's parts and projects the
 * ground's triangles in gxshadow_core.h, sets the device from the host
 * (d3d8_host_*) and draws.
 * - FFXI_GX_SHADOWRX=1 installs the wrap.
 * - FFXI_GX_SHADOWRX_MERGE=1 (or the shadowrxmerge lever) draws an actor's
 *   meshes as one DrawPrimitiveUP in world space; 0 draws one per mesh as the
 *   game does. A device wrapper that draws twice goes through the game's
 *   f_1000cd00, a mesh at a time.
 * - FFXI_GX_SHADOWRX_DRY=1: the game draws; the walk runs first into a side
 *   buffer and is compared at each draw and at the end. It is bit exact only
 *   where the translation is (XI_WII_FP_EXACT=1's DOL on the Wii).
 * - FFXI_GX_SHADOWRX_LOG=1 logs a "[gxshadow]" line every 2 s.
 */
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#if defined(FFXI_WRAP_SHADOW_GROUND) && defined(FFXI_SCENE_DEV) && \
	defined(FFXI_SHADOW_GROUND_NEAR) &&                        \
	defined(FFXI_SHADOW_GROUND_DPUP) &&                        \
	defined(FFXI_SHADOW_GROUND_ZBIAS) &&                       \
	defined(FFXI_SHADOW_GROUND_ZBIAS_END) &&                   \
	defined(FFXI_SHADOW_GROUND_VERTS) &&                       \
	defined(FFXI_SHADOW_GROUND_K_ZERO) &&                      \
	defined(FFXI_SHADOW_GROUND_K_ONE) &&                       \
	defined(FFXI_SHADOW_GROUND_K_OFF) &&                       \
	defined(FFXI_SHADOW_GROUND_K_GRID) &&                      \
	defined(FFXI_SHADOW_GROUND_K_FADE) && defined(FFXI_CHARS_B_DOUBLE)
#define HAVE_GXSHADOW 1
#include "gxshadow_core.h"
/*
 * (the dry check's lines on a DOL whose translation contracts floats: its
 * differences in the last bits are expected)
 */
#if defined(FFXI_WII) && !defined(XI_WII_FP_EXACT)
#define GS_FP_NOTE \
	" (this DOL fuses multiply-adds: under 24-bit precision its translation is not the x86's in the last bits; the exact check is on XI_WII_FP_EXACT=1's DOL)"
#else
#define GS_FP_NOTE ""
#endif
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * (the back end's counters of the packet, gfx_gx.c; a weak reference: the other
 * back ends have none)
 */
extern void gfx_gx_shadow_stats(uint64_t out[7], uint32_t why[8])
	__attribute__((weak));
#endif
extern GuestFn rt_wrap_shadow_ground;
extern const GuestFn rt_orig_shadow_ground;

enum {
	/*
	 * an actor's batch (1536 triangles; a mesh's most is 1501): flushed
	 * when the next mesh would not fit
	 */
	GS_MERGE_VERTS = 4608,
	GS_BUF_BYTES = (GS_TRIS_CAP + 2) * GS_TRI_BYTES,
	/*
	 * a chain's records at most, and its vertices to start with (grown for
	 * a larger mesh)
	 */
	GS_Z1_RECS = 128,
	GS_Z1_VERTS = 2048,
	/* (a mesh's most, and room for the rest of a chain) */
	GS_Z1_MAX_VERTS = 3 * (GS_TRIS_CAP + 1) + 6 * 1024,
};
static int g_gs_mode, g_gs_merge, g_gs_dry, g_gs_log, g_gs_armed, g_gs_bad,
	g_gs_checked;
/* the lever shadowbox (0 1 2 3); FFXI_GX_SHADOWBOX_DRY */
static int g_gs_box, g_gs_boxdry;
/* the lever shadowz1: an actor's meshes one chain (1), or a draw a mesh */
static int g_gs_z1;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/* the chain's records, and its vertices as GX's words (six a vertex) */
static struct GfxShadowRec *g_gs_recs;
static uint32_t *g_gs_stage;
static uint32_t g_gs_stage_cap; /* (vertices) */
#endif
/* the footprint gate's last answer (gs_foot) and its reason */
static int g_gs_foot = -1;
static char g_gs_foot_why[64];
/* the box dry check's records (the walk without the box, with it) */
static struct GsBoxRec g_gs_rec[2];
/* the batch; the dry check's buffer; f_1000ca00's two outputs */
static uint32_t g_gs_mbuf, g_gs_side, g_gs_ask;
static struct {
	struct GsStats st;
	uint32_t dev_draws, merged_draws, merged_tris, flushes, alone,
		double_draws, refused;
	uint32_t dry_calls, dry_draws, dry_bad, dry_first_frame, dry_lost;
	char dry_first[256];
	uint32_t bdry_calls, bdry_bad[2], bdry_lost, bdry_draws, bdry_kept,
		bdry_rej[2];
	char bdry_first[200];
	uint64_t ns;
	/*
	 * shadowz1: chains submitted, their records and triangles, those the
	 * device would not take (drawn a mesh at a time), the meshes drawn a
	 * mesh at a time for want of room, and the back end's draws begun again
	 * within a packet
	 */
	uint32_t z1_chains, z1_recs, z1_tris, z1_refused, z1_nomem, z1_rebegun,
		z1_dropped, z1_flush_full;
	/*
	 * the x87 control word the game called with last (precision bits 0x300:
	 * 0x023f or 0x027f 53-bit, this port's; 0x007f 24-bit)
	 */
	uint32_t fcw;
} g_gs;
/* (the line's window; since the start) */
static uint32_t g_gs_frame, g_gs_frames;

/*
 * the guest's constants the core has as literals (0, 1, the offsets 0.5 0 0.5,
 * the cell 0.25, the fade 48): this build's
 */
static int gs_consts_ok(void)
{
	static const uint32_t want[][2] = {
		{ FFXI_SHADOW_GROUND_K_ZERO, 0x00000000u },
		{ FFXI_SHADOW_GROUND_K_ONE, 0x3f800000u },
		{ FFXI_SHADOW_GROUND_K_OFF, 0x3f000000u },
		{ FFXI_SHADOW_GROUND_K_OFF + 4, 0x00000000u },
		{ FFXI_SHADOW_GROUND_K_OFF + 8, 0x3f000000u },
		{ FFXI_SHADOW_GROUND_K_GRID, 0x3e800000u },
		{ FFXI_SHADOW_GROUND_K_FADE, 0x42400000u },
	};
	for (size_t i = 0; i < ARRAY_SIZE(want); ++i)
		if (rd32(want[i][0] + RD) != want[i][1])
			return 0;
	return 1;
}

/*
 * the constants checked before the walk first runs in place of the game's (the
 * image's .rdata, there from the start): not this build's, the wrap is taken
 * out and the game's runs; 0 then
 */
static void gs_install(int on);
static int gs_check(void)
{
	if (!g_gs_checked) {
		g_gs_checked = 1;
		if (!gs_consts_ok()) {
			g_gs_bad = 1;
			gs_install(0);
			rt_log("[gxshadow] this build's constants are not the ones the walk has (recomp/meta/wii.json shadow_ground_k_*): off, the game's own\n");
		}
	}
	return !g_gs_bad;
}

/* the device's calls from the host */
struct GsRun {
	uint32_t wrapper, esp;
	int merge, twice;
	uint32_t mn; /* the batch's vertices */
	uint32_t last_inst; /* the world the game would leave (0: none set) */
	uint32_t cull; /* D3DRS_CULLMODE as the game set it last */
	/*
	 * shadowz1: the meshes' vertices and worlds kept for one draw of the
	 * device (gs_chain_draw)
	 */
	int chain;
	uint32_t nrec, nvert; /* the chain's records, and its vertices */
};

static void gs_rs(void *u, uint32_t s, uint32_t v)
{
	if (s == 22)
		((struct GsRun *)u)->cull = v;
	d3d8_host_rs(s, v);
}
static void gs_tss(void *u, uint32_t st, uint32_t t, uint32_t v)
{
	(void)u;
	d3d8_host_tss(st, t, v);
}
static void gs_tex(void *u, uint32_t st, uint32_t iface)
{
	(void)u;
	d3d8_host_texture(st, iface);
}
static void gs_vs(void *u, uint32_t fvf)
{
	(void)u;
	d3d8_host_vs(fvf);
}
static void gs_proj_get(void *u, uint32_t w[16])
{
	(void)u;
	d3d8_host_get_transform(3, w);
}
static void gs_proj_set(void *u, const uint32_t w[16])
{
	(void)u;
	d3d8_host_transform(3, w);
}
static void gs_near(void *u, uint32_t mgr)
{
	(void)u;
	guest_thiscall(FFXI_SHADOW_GROUND_NEAR + RD, mgr, 0, NULL);
}

static void gs_matrix(uint32_t a, uint32_t w[16])
{
	for (uint32_t k = 0; k < 16; ++k)
		w[k] = rd32(a + 4 * k);
}

/*
 * f_1000bd50(D3DTS_WORLD, inst): the wrapper's copy of the world, and
 * SetTransform (merged: the copy and the world set at the end, the last
 * instance's, as the game leaves them)
 */
static void gs_world(void *u, uint32_t inst)
{
	struct GsRun *r = (struct GsRun *)u;
	r->last_inst = inst;
	if (r->merge)
		return;
	memmove(GUEST_PTR(r->wrapper + 0x93cu), GUEST_PTR(inst), 64);
	if (r->chain)
		/*
		 * (the device's world is the chain's: each record has its own;
		 * the game's last at the end)
		 */
		return;
	uint32_t w[16];
	gs_matrix(inst, w);
	d3d8_host_transform(256, w);
}

static void gs_flush(struct GsRun *r)
{
	if (!r->mn)
		return;
	static const uint32_t ident[16] = { 0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u, 0, 0, 0, 0,
					    0x3f800000u };
	d3d8_host_transform(256, ident);
	d3d8_host_rs(22, 3);
	d3d8_host_draw_up(4, r->mn / 3, g_gs_mbuf, GS_VERT_BYTES, r->esp);
	d3d8_host_rs(22, r->cull);
	g_gs.dev_draws++;
	g_gs.merged_draws++;
	g_gs.merged_tris += r->mn / 3;
	r->mn = 0;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * shadowz1: the walk's meshes kept as records and drawn as one external
 * draw of the device. The vertices are GX's words (the game's x, y, z, the
 * colour as 0xRRGGBBAA, u and v: the UP writer's arithmetic), the record the
 * instance's world, the culling and the vertices' place; d3d8_native_shadow
 * hands them to the back end, which begins the draw once and gives each record
 * its world and culling within it. Refused (no back end for it, a state it
 * cannot take): each record a DrawPrimitiveUP of its own, from the game's words
 * back in the buffer, as the walk draws without it.
 */
static int gs_z1_alloc(void)
{
	if (!g_gs_recs)
		g_gs_recs = (struct GfxShadowRec *)calloc(GS_Z1_RECS,
							  sizeof(*g_gs_recs));
	if (!g_gs_stage)
		g_gs_stage = (uint32_t *)malloc((size_t)GS_Z1_VERTS * 24),
		g_gs_stage_cap = g_gs_stage ? GS_Z1_VERTS : 0;
	return g_gs_recs && g_gs_stage;
}

/*
 * the chain's records drawn a mesh at a time (the old path's draws: the world
 * and culling set, the game's own words in the buffer, DrawPrimitiveUP), the
 * device's state left as the walk's calls would have
 */
static void gs_chain_fallback(struct GsRun *r)
{
	const uint32_t verts = FFXI_SHADOW_GROUND_VERTS + RD;
	for (uint32_t k = 0; k < r->nrec; ++k) {
		const struct GfxShadowRec *c = &g_gs_recs[k];
		uint32_t w[16];
		memcpy(w, c->world, sizeof(w));
		d3d8_host_transform(256, w);
		d3d8_host_rs(22, c->cull);
		const uint32_t *s = g_gs_stage + 6u * c->first;
		for (uint32_t i = 0; i < c->tris * 3u; ++i, s += 6) {
			/* (0xRRGGBBAA back to 0xAARRGGBB) */
			const uint32_t a = verts + GS_VERT_BYTES * i,
				       col = s[3] >> 8 | s[3] << 24;
			wr32(a, s[0]), wr32(a + 4u, s[1]), wr32(a + 8u, s[2]),
				wr32(a + 12u, col), wr32(a + 16u, s[4]),
				wr32(a + 20u, s[5]);
		}
		g_gs.dev_draws++;
		d3d8_host_draw_up(4, c->tris, verts, GS_VERT_BYTES, r->esp);
	}
	d3d8_host_rs(22, r->cull);
}

/* the chain so far submitted */
static void gs_chain_flush(struct GsRun *r)
{
	if (!r->nrec)
		return;
	uint32_t res[4] = { 0 };
	struct GfxNative x;
	memset(&x, 0, sizeof(x));
	x.shadow = 1, x.srec = g_gs_recs, x.nsrec = r->nrec,
	x.sverts = g_gs_stage, x.nverts = r->nvert, x.result = res;
	uint32_t tris = 0;
	for (uint32_t k = 0; k < r->nrec; ++k)
		tris += g_gs_recs[k].tris;
	if (d3d8_native_shadow(&x))
		g_gs.z1_chains++, g_gs.z1_recs += r->nrec, g_gs.z1_tris += tris,
			g_gs.dev_draws++;
	else {
		g_gs.z1_refused++;
		gs_chain_fallback(r);
	}
	g_gs.z1_rebegun += res[2];
	g_gs.z1_dropped += res[3];
	r->nrec = r->nvert = 0;
}

/*
 * a mesh's draw (the walk's count triangles in the game's buffer): kept as a
 * record, its words staged
 */
static void gs_chain_draw(struct GsRun *r, uint32_t count, uint32_t inst,
			  int cw)
{
	const uint32_t nv = 3u * count, verts = FFXI_SHADOW_GROUND_VERTS + RD;
	if (r->nrec == GS_Z1_RECS || r->nvert + nv > g_gs_stage_cap) {
		if (r->nrec)
			g_gs.z1_flush_full++;
		gs_chain_flush(r);
	}
	if (nv > g_gs_stage_cap) {
		/*
		 * (one mesh larger than the room: grown, up to a mesh's most)
		 */
		uint32_t c = g_gs_stage_cap;
		while (c < nv)
			c *= 2;
		uint32_t *p = c <= GS_Z1_MAX_VERTS * 2u ?
				      (uint32_t *)realloc(g_gs_stage,
							  (size_t)c * 24) :
				      NULL;
		if (!p) {
			/*
			 * (no room: this mesh the CPU path, from the game's
			 * buffer as it is)
			 */
			g_gs.z1_nomem++;
			g_gs.dev_draws++;
			uint32_t w[16];
			gs_matrix(inst, w);
			d3d8_host_transform(256, w);
			d3d8_host_rs(22, cw ? 2 : 3);
			d3d8_host_draw_up(4, count, verts, GS_VERT_BYTES,
					  r->esp);
			d3d8_host_rs(22, r->cull);
			return;
		}
		g_gs_stage = p;
		g_gs_stage_cap = c;
	}
	struct GfxShadowRec *c = &g_gs_recs[r->nrec++];
	uint32_t w[16];
	gs_matrix(inst, w);
	memcpy(c->world, w, sizeof(c->world));
	c->cull = cw ? 2u : 3u;
	c->first = r->nvert;
	c->tris = count;
	uint32_t *s = g_gs_stage + 6u * r->nvert;
	for (uint32_t i = 0; i < nv; ++i, s += 6) {
		const uint32_t a = verts + GS_VERT_BYTES * i,
			       col = rd32(a + 12u);
		s[0] = rd32(a);
		s[1] = rd32(a + 4u);
		s[2] = rd32(a + 8u);
		/* (D3DCOLOR 0xAARRGGBB as 0xRRGGBBAA, as the UP writer) */
		s[3] = col << 8 | col >> 24;
		s[4] = rd32(a + 16u);
		s[5] = rd32(a + 20u);
	}
	r->nvert += nv;
}
#endif

/*
 * f_1000cd00(D3DPT_TRIANGLELIST, count, verts, 24); merged: the mesh's
 * triangles into the actor's batch, in world space (row vectors: (x y z 1)
 * inst, in float as the device would), a mirrored instance's (CW culling)
 * turned for CCW
 */
static void gs_draw(void *u, uint32_t count, uint32_t inst, int cw)
{
	struct GsRun *r = (struct GsRun *)u;
	const uint32_t verts = FFXI_SHADOW_GROUND_VERTS + RD;
	if (r->twice) {
		g_gs.double_draws++;
		g_gs.dev_draws++;
		guest_thiscall(FFXI_SHADOW_GROUND_DPUP + RD, r->wrapper, 4,
			       (const uint32_t[]){ 4, count, verts,
						   GS_VERT_BYTES });
		return;
	}
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (r->chain) {
		gs_chain_draw(r, count, inst, cw);
		return;
	}
#endif
	if (!r->merge) {
		g_gs.dev_draws++;
		d3d8_host_draw_up(4, count, verts, GS_VERT_BYTES, r->esp);
		return;
	}
	if (!gs_affine(inst)) {
		/*
		 * (not affine: the batch's world space would lose its w; the
		 * batch so far drawn, then this mesh alone as the game draws
		 * it, under its own world and the game's culling; the next
		 * flush sets the identity again)
		 */
		gs_flush(r);
		memmove(GUEST_PTR(r->wrapper + 0x93cu), GUEST_PTR(inst), 64);
		uint32_t w[16];
		gs_matrix(inst, w);
		d3d8_host_transform(256, w);
		g_gs.dev_draws++;
		g_gs.alone++;
		d3d8_host_draw_up(4, count, verts, GS_VERT_BYTES, r->esp);
		return;
	}
	if (r->mn + 3 * count > GS_MERGE_VERTS) {
		gs_flush(r);
		g_gs.flushes++;
	}
	gs_merge(g_gs_mbuf + r->mn * GS_VERT_BYTES, verts, count, inst, cw);
	r->mn += 3 * count;
}

static void gs_end(void *u)
{
	struct GsRun *r = (struct GsRun *)u;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (r->chain) {
		gs_chain_flush(r);
		if (r->last_inst) {
			uint32_t w[16];
			gs_matrix(r->last_inst, w);
			d3d8_host_transform(
				256, w); /* (the world the game leaves) */
		}
		return;
	}
#endif
	if (!r->merge)
		return;
	gs_flush(r);
	if (r->last_inst) {
		memmove(GUEST_PTR(r->wrapper + 0x93cu), GUEST_PTR(r->last_inst),
			64);
		uint32_t w[16];
		gs_matrix(r->last_inst, w);
		d3d8_host_transform(256, w);
	}
}

/* D3DTOP_ and D3DTA_ values by name for the log */
static const char *gs_top_name(uint32_t op)
{
	static const char *const n[] = { "?0",
					 "DISABLE",
					 "SELECTARG1",
					 "SELECTARG2",
					 "MODULATE",
					 "MODULATE2X",
					 "MODULATE4X",
					 "ADD",
					 "ADDSIGNED",
					 "ADDSIGNED2X",
					 "SUBTRACT",
					 "ADDSMOOTH",
					 "BLENDDIFFUSEALPHA",
					 "BLENDTEXTUREALPHA",
					 "BLENDFACTORALPHA",
					 "BLENDTEXTUREALPHAPM",
					 "BLENDCURRENTALPHA",
					 "PREMODULATE",
					 "MODULATEALPHA_ADDCOLOR",
					 "MODULATECOLOR_ADDALPHA",
					 "MODULATEINVALPHA_ADDCOLOR",
					 "MODULATEINVCOLOR_ADDALPHA",
					 "BUMPENVMAP",
					 "BUMPENVMAPLUMINANCE",
					 "DOTPRODUCT3",
					 "MULTIPLYADD",
					 "LERP" };
	return op < ARRAY_SIZE(n) ? n[op] : "?";
}
static const char *gs_arg_name(uint32_t a, int slot)
{
	static const char *const n[] = { "DIFFUSE", "CURRENT",	"TEXTURE",
					 "TFACTOR", "SPECULAR", "TEMP",
					 "CONSTANT" };
	static char buf[2][40];
	snprintf(buf[slot], sizeof(buf[slot]), "%s%s%s",
		 (a & 15u) < ARRAY_SIZE(n) ? n[a & 15u] : "?",
		 a & 0x10u ? "|COMPLEMENT" : "",
		 a & 0x20u ? "|ALPHAREPLICATE" : "");
	return buf[slot];
}

/*
 * shadowbox 2: whether the footprint cull is exact under the state the walk set
 * (d3d8_shadow_cull_exact); logged when the answer or its reason changes:
 * "[gxshadow] footprint cull exact: clamp, edges 0, alpha 0"
 */
static int gs_foot(void *u)
{
	(void)u;
	const char *why = "";
	const int ok = d3d8_shadow_cull_exact(&why);
	if (ok != g_gs_foot ||
	    strncmp(why, g_gs_foot_why, sizeof(g_gs_foot_why) - 1)) {
		g_gs_foot = ok;
		snprintf(g_gs_foot_why, sizeof(g_gs_foot_why), "%s", why);
		rt_log("[gxshadow] footprint cull %s: %s\n",
		       ok ? "exact" : "not exact (level 1)", why);
		if (!ok && !strncmp(why, "stage 0's colour", 16)) {
			uint32_t c[3];
			d3d8_shadow_cull_cop_last(c);
			rt_log("[gxshadow] footprint gate, stage 0 at the refusal: COLOROP %s, COLORARG1 %s, COLORARG2 %s (W7-2's count)\n",
			       gs_top_name(c[0]), gs_arg_name(c[1], 0),
			       gs_arg_name(c[2], 1));
		}
	}
	return ok;
}

/*
 * the dry check: the walk recorded without drawing, then the game's draw
 * traced
 */
struct GsRec {
	uint32_t n, cap;
	uint8_t *st; /* the device's state at each draw */
	uint32_t *draw; /* prim, count, stride, the vertices' offset in bytes */
	uint8_t *bytes; /* every draw's vertices */
	uint32_t nbytes, capbytes;
	/* a draw not recorded (out of memory): the call not compared */
	int lost;
};
static struct GsRec g_gs_walk, g_gs_game;
static struct GsRec *g_gs_to;

static void gs_rec(uint32_t prim, uint32_t count, uint32_t data,
		   uint32_t stride)
{
	struct GsRec *r = g_gs_to;
	if (!r)
		return;
	const uint32_t sb = d3d8_state_bytes();
	if (r->n == r->cap) {
		uint32_t c = r->cap ? 2 * r->cap : 32;
		uint8_t *st = (uint8_t *)realloc(r->st, (size_t)c * sb);
		if (st)
			r->st = st;
		uint32_t *d =
			st ? (uint32_t *)realloc(r->draw, (size_t)c * 16) :
			     NULL;
		if (!st || !d) {
			r->lost = 1;
			return;
		}
		r->draw = d;
		r->cap = c;
	}
	const uint32_t nb = count * 3 * stride;
	if (r->nbytes + nb > r->capbytes) {
		uint32_t c = r->capbytes ? r->capbytes : 1u << 16;
		while (c < r->nbytes + nb)
			c *= 2;
		uint8_t *b = (uint8_t *)realloc(r->bytes, c);
		if (!b) {
			r->lost = 1;
			return;
		}
		r->bytes = b;
		r->capbytes = c;
	}
	d3d8_state_save(r->st + (size_t)r->n * sb);
	uint32_t *d = r->draw + 4 * r->n;
	d[0] = prim;
	d[1] = count;
	d[2] = stride;
	d[3] = r->nbytes;
	memcpy(r->bytes + r->nbytes, GUEST_PTR(data), nb);
	r->nbytes += nb;
	r->n++;
}

static void gs_dry_world(void *u, uint32_t inst)
{
	((struct GsRun *)u)->last_inst = inst;
	uint32_t w[16];
	gs_matrix(inst, w);
	d3d8_host_transform(256, w);
}
static void gs_dry_draw(void *u, uint32_t count, uint32_t inst, int cw)
{
	(void)u;
	(void)inst;
	(void)cw;
	gs_rec(4, count, g_gs_side, GS_VERT_BYTES);
	d3d8_host_stream(0, 0, 0); /* (as DrawPrimitiveUP leaves stream 0) */
}

static void gs_dry(Guest *g)
{
	const uint32_t mgr = g->ecx, pos = rt_arg(g, 0), size = rt_arg(g, 1),
		       verts = FFXI_SHADOW_GROUND_VERTS + RD;
	const uint32_t wrapper = rd32(FFXI_SCENE_DEV + RD),
		       sb = d3d8_state_bytes();
	uint8_t *s0 = (uint8_t *)malloc(2 * (size_t)sb);
	if (!s0 || !g_gs_side || !wrapper) {
		free(s0);
		rt_orig_shadow_ground(g);
		return;
	}
	uint8_t *fin = s0 + sb;
	/* (the walk's untouched bytes the game's too) */
	memcpy(GUEST_PTR(g_gs_side), GUEST_PTR(verts), GS_BUF_BYTES);
	d3d8_state_save(s0);
	d3d8_state_hold(s0, 1);
	struct GsRun run = { .wrapper = wrapper, .esp = g->esp };
	const struct GsOps ops = { &run,	gs_rs,	 gs_tss,
				   gs_tex,	gs_vs,	 gs_proj_get,
				   gs_proj_set, gs_near, gs_dry_world,
				   gs_dry_draw, NULL,	 NULL };
	const struct GsAddr ad = { FFXI_SHADOW_GROUND_ZBIAS + RD,
				   FFXI_SHADOW_GROUND_ZBIAS_END + RD, g_gs_side,
				   0 };
	struct GsStats st = { 0 };
	g_gs_walk.n = g_gs_walk.nbytes = 0, g_gs_walk.lost = 0,
	g_gs_to = &g_gs_walk;
	const int walked = gs_ground(&ad, mgr, pos, size, g->fcw, &ops, &st);
	g_gs_to = NULL;
	d3d8_state_save(fin);
	d3d8_state_load(s0);
	d3d8_state_hold(s0, 0);
	uint8_t copy0[64];
	memcpy(copy0, GUEST_PTR(wrapper + 0x93cu), 64);
	g_gs_game.n = g_gs_game.nbytes = 0, g_gs_game.lost = 0,
	g_gs_to = &g_gs_game;
	d3d8_set_up_trace(gs_rec);
	rt_orig_shadow_ground(g);
	d3d8_set_up_trace(NULL);
	g_gs_to = NULL;
	char what[256] = "";
	int bad = 0;
	if (g_gs_walk.lost || g_gs_game.lost) {
		g_gs.dry_lost++; /* (not compared: not a difference) */
		free(s0);
		return;
	}
	if (g_gs_walk.n != g_gs_game.n)
		snprintf(what, sizeof(what), "draws %u, the game's %u",
			 g_gs_walk.n, g_gs_game.n),
			bad = 1;
	for (uint32_t i = 0; !bad && i < g_gs_walk.n; ++i) {
		const uint32_t *a = g_gs_walk.draw + 4 * i,
			       *b = g_gs_game.draw + 4 * i;
		char d[120];
		if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2])
			snprintf(
				what, sizeof(what),
				"draw %u: (%u, %u, %u), the game's (%u, %u, %u)",
				i, a[0], a[1], a[2], b[0], b[1], b[2]),
				bad = 1;
		else if (memcmp(g_gs_walk.bytes + a[3], g_gs_game.bytes + b[3],
				(size_t)a[1] * 3 * a[2])) {
			uint32_t k = 0;
			while (g_gs_walk.bytes[a[3] + k] ==
			       g_gs_game.bytes[b[3] + k])
				k++;
			snprintf(
				what, sizeof(what),
				"draw %u (%u triangles): the vertices' byte %u",
				i, a[1], k),
				bad = 1;
		} else if (d3d8_state_diff(g_gs_walk.st + (size_t)i * sb,
					   g_gs_game.st + (size_t)i * sb, d,
					   sizeof(d)))
			snprintf(what, sizeof(what),
				 "draw %u's state: %s (the walk's/the game's)",
				 i, d),
				bad = 1;
	}
	if (!bad) {
		char d[120];
		d3d8_state_save(s0);
		if (d3d8_state_diff(fin, s0, d, sizeof(d)))
			snprintf(what, sizeof(what),
				 "the end's state: %s (the walk's/the game's)",
				 d),
				bad = 1;
	}
	if (!bad && st.hi &&
	    memcmp(GUEST_PTR(g_gs_side), GUEST_PTR(verts), st.hi))
		snprintf(what, sizeof(what), "the buffer's bytes (%u written)",
			 st.hi),
			bad = 1;
	if (!bad &&
	    memcmp(GUEST_PTR(wrapper + 0x93cu),
		   run.last_inst ? GUEST_PTR(run.last_inst) : copy0, 64))
		snprintf(what, sizeof(what), "the wrapper's world copy"),
			bad = 1;
	if (!bad && !walked && g_gs_game.n)
		snprintf(what, sizeof(what),
			 "the walk did nothing, the game drew"),
			bad = 1;
	g_gs.dry_calls++;
	g_gs.dry_draws += g_gs_game.n;
	g_gs.st.calls += st.calls, g_gs.st.models += st.models,
		g_gs.st.tested += st.tested, g_gs.st.tris += st.tris;
	g_gs.st.draws += st.draws;
	g_gs.st.capped += st.capped;
	if (bad && !g_gs.dry_bad++)
		snprintf(g_gs.dry_first, sizeof(g_gs.dry_first),
			 "frame %u, actor at (%.2f, %.2f, %.2f): %s",
			 g_gs_frames, rdf32(pos), rdf32(pos + 4),
			 rdf32(pos + 8), what);
	free(s0);
}

/*
 * the box's dry check (FFXI_GX_SHADOWBOX_DRY=1, under shadowrx): the walk
 * with the box at level 1 and at level 2 against the walk without it, into the
 * side buffer, no device: gs_box_dry; "[gxshadow] boxdry: ... different N"
 */
static void gs_box_check(Guest *g)
{
	const struct GsAddr ad = { FFXI_SHADOW_GROUND_ZBIAS + RD,
				   FFXI_SHADOW_GROUND_ZBIAS_END + RD, g_gs_side,
				   0 };
	const uint32_t mgr = g->ecx, pos = rt_arg(g, 0), size = rt_arg(g, 1);
	uint32_t drawn_off = 0;
	g_gs.bdry_calls++;
	for (int lv = 1; lv <= 2; ++lv) {
		struct GsStats st;
		const int r = gs_box_dry(&ad, mgr, pos, size, g->fcw, lv,
					 &g_gs_rec[0], &g_gs_rec[1], &st);
		if (r == 4) {
			g_gs.bdry_lost++;
			return;
		}
		drawn_off = g_gs_rec[0].n;
		g_gs.bdry_rej[lv - 1] += st.rejected;
		if (lv == 2)
			g_gs.bdry_kept += g_gs_rec[1].n;
		if (r && !g_gs.bdry_bad[lv - 1]++ && !g_gs.bdry_first[0])
			snprintf(
				g_gs.bdry_first, sizeof(g_gs.bdry_first),
				"level %d, frame %u, actor at (%.2f, %.2f, %.2f): code %d",
				lv, g_gs_frames, rdf32(pos), rdf32(pos + 4),
				rdf32(pos + 8), r);
	}
	g_gs.bdry_draws += drawn_off;
}

/* the wrap */
static void gs_wrap(Guest *g)
{
	g_gs.fcw = g->fcw;
	if (!gs_check()) {
		g_gs.refused++;
		rt_orig_shadow_ground(g);
		return;
	}
	if (g_gs_dry) {
		gs_dry(g);
		return;
	}
#if !defined(FFXI_WII) && !defined(XI_WII_HOST_TEST)
	if (gfx_fx_get("scene_shadows") > 0.0f) {
		rt_orig_shadow_ground(g);
		return;
	}
#endif
	const uint32_t wrapper = rd32(FFXI_SCENE_DEV + RD);
	if (!wrapper || g_gs_bad) {
		g_gs.refused++;
		rt_orig_shadow_ground(g);
		return;
	}
	const uint64_t t0 = g_gs_log ? rt_monotonic_ns() : 0;
	struct GsRun run = { .wrapper = wrapper,
			     .esp = g->esp,
			     .merge = g_gs_merge && g_gs_mbuf };
	if (rd8(wrapper + 0x828u)) {
		/*
		 * (the game's f_1000cd00 asks f_1000ca00 at each draw whether
		 * the wrapper draws twice: +0x828, the feature, and the target
		 * one of the second-target pair's; asked here once a call, the
		 * call's draws all into one target. The desktop has +0x828 and
		 * draws once)
		 */
		if (!g_gs_ask)
			g_gs_ask = gheap_alloc(8, 1);
		run.twice =
			!g_gs_ask ||
			(guest_thiscall(FFXI_CHARS_B_DOUBLE + RD, wrapper, 2,
					(const uint32_t[]){ g_gs_ask,
							    g_gs_ask + 4 }) &
			 0xff);
		if (run.twice)
			run.merge = 0;
	}
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	run.chain = g_gs_z1 && g_gs_recs && g_gs_stage && !run.twice;
	if (run.chain)
		/*
		 * (the chain keeps each mesh's own world: exact; the merge's
		 * world-space batch is the other form)
		 */
		run.merge = 0;
#endif
	const struct GsOps ops = {
		&run,	     gs_rs,   gs_tss,	gs_tex,	 gs_vs,	 gs_proj_get,
		gs_proj_set, gs_near, gs_world, gs_draw, gs_end, gs_foot
	};
	const struct GsAddr ad = { FFXI_SHADOW_GROUND_ZBIAS + RD,
				   FFXI_SHADOW_GROUND_ZBIAS_END + RD,
				   FFXI_SHADOW_GROUND_VERTS + RD, g_gs_box };
	if (g_gs_boxdry && g_gs_side && rd32(g->ecx + 0x343e4u))
		gs_box_check(g);
	gs_ground(&ad, g->ecx, rt_arg(g, 0), rt_arg(g, 1), g->fcw, &ops,
		  &g_gs.st);
	rt_return(g, 0, 8);
	if (g_gs_log)
		g_gs.ns += rt_monotonic_ns() - t0;
}

static void gs_install(int on)
{
	/*
	 * (the dry check's wrap stays in for any lever: it is how the game's
	 * draws are compared)
	 */
	rt_wrap_shadow_ground =
		(on || g_gs_z1 || g_gs_dry) && !g_gs_bad ? gs_wrap : NULL;
}

static int gs_batch(void)
{
	if (!g_gs_mbuf)
		g_gs_mbuf = gheap_alloc(GS_MERGE_VERTS * GS_VERT_BYTES, 0);
	return g_gs_mbuf != 0;
}
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * the lever shadowrx: 1 the wrap installed, 0 the game's (-1 not armed at boot)
 */
static int gxshadow_set(int on)
{
	if (!g_gs_armed)
		return -1;
	g_gs_mode = on != 0;
	gs_install(g_gs_mode && !g_gs_bad);
	return 0;
}
/*
 * the lever shadowrxmerge: 0 set, -1 not armed at boot, -2 no memory for the
 * batch
 */
static int gxshadow_merge_set(int on)
{
	if (!g_gs_armed)
		return -1;
	if (on && !gs_batch())
		return -2;
	g_gs_merge = on != 0;
	return 0;
}
/*
 * the lever shadowbox: 0 every mesh walked, 1 the y test (exact), 2 the
 * footprint too where exact, 3 always (-1 not armed at boot)
 */
static int gxshadow_box_set(int level)
{
	if (!g_gs_armed)
		return -1;
	g_gs_box = level < 0 ? 0 : level > 3 ? 3 : level;
	gs_box_flush();
	return 0;
}
static int gxshadow_box_get(void)
{
	return g_gs_box;
}
static int gxshadow_on(void)
{
	return g_gs_mode && rt_wrap_shadow_ground != NULL && !g_gs_dry;
}
/*
 * the lever shadowz1: 1 an actor's meshes one chain of the device's, 0 a draw a
 * mesh (or the game's, with shadowrx off): 0 set, -1 not armed at boot, -2 no
 * memory for the chain
 */
static int gxshadow_z1_set(int on)
{
	if (!g_gs_armed)
		return -1;
	if (on && !gs_z1_alloc())
		return -2;
	g_gs_z1 = on != 0;
	gs_install(g_gs_mode && !g_gs_bad);
	return 0;
}
static int gxshadow_z1_on(void)
{
	return g_gs_z1 && rt_wrap_shadow_ground != NULL && !g_gs_dry;
}
static int gxshadow_merge_on(void)
{
	return g_gs_merge && g_gs_mbuf;
}
#endif

static void gxshadow_setup(void)
{
#if defined(FFXI_WII)
	/* shadowbox 3: the PS2's CheckShadowAreaBBX rule */
	const char *const rx_def = "1", *const z1_def = "1",
			  *const merge_def = "0", *const box_def = "3";
#elif !defined(XI_WII_HOST_TEST)
	const char *const rx_def = "1", *const z1_def = "0",
			  *const merge_def = "1", *const box_def = "3";
#else
	const char *const rx_def = "0", *const z1_def = "0",
			  *const merge_def = "0", *const box_def = "0";
#endif
	const char *e = getenv("FFXI_SHADOWRX");
	if (!e || !*e)
		e = getenv("FFXI_GX_SHADOWRX");
	g_gs_mode = atoi(e && *e ? e : rx_def) > 0;
	e = getenv("FFXI_GX_SHADOWRX_MERGE");
	g_gs_merge = atoi(e && *e ? e : merge_def) > 0;
	e = getenv("FFXI_GX_SHADOWRX_DRY");
	g_gs_dry = e && atoi(e) > 0;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	e = getenv("FFXI_GX_SHADOWZ1");
	g_gs_z1 = atoi(e && *e ? e : z1_def) > 0;
#else
	(void)z1_def;
	g_gs_z1 = 0;
#endif
	e = getenv("FFXI_GX_SHADOWBOX");
	e = e && *e ? e : box_def;
	g_gs_box = atoi(e) < 0 ? 0 : atoi(e) > 3 ? 3 : atoi(e);
	e = getenv("FFXI_GX_SHADOWBOX_DRY");
	g_gs_boxdry = e && atoi(e) > 0;
	e = getenv("FFXI_GX_SHADOWRX_LOG");
	g_gs_log = (e && atoi(e) > 0) || g_gs_dry || g_gs_boxdry;
	e = getenv("FFXI_SHADOWRX_LOG");
	g_gs_log |= e && atoi(e) > 0;
	e = getenv("FFXI_GX_SHADOWZ1_LOG");
	g_gs_log |= e && atoi(e) > 0;
#if !defined(FFXI_WII) && !defined(XI_WII_HOST_TEST)
	e = getenv("FFXI_PROFILE");
	g_gs_log |= e && e[0] == '1';
#endif
	if (g_gs_dry && g_gs_mode)
		rt_log("[gxshadow] FFXI_GX_SHADOWRX_DRY=1 with FFXI_GX_SHADOWRX=1: the dry check alone (the game draws)\n"),
			g_gs_mode = 0;
	if (g_gs_dry && g_gs_z1)
		rt_log("[gxshadow] FFXI_GX_SHADOWRX_DRY=1 with FFXI_GX_SHADOWZ1=1: the dry check alone (the game draws)\n"),
			g_gs_z1 = 0;
	if (!g_gs_mode && !g_gs_dry && !g_gs_z1)
		return;
	g_gs_armed = 1;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_gs_z1 && !gs_z1_alloc())
		g_gs_z1 = 0,
		rt_log("[gxshadow] no memory for the shadow's chain: a draw a mesh\n");
#endif
	if (g_gs_merge && !gs_batch())
		g_gs_merge = 0,
		rt_log("[gxshadow] no guest memory for the merge's batch: a draw a mesh\n");
	if ((g_gs_dry || g_gs_boxdry) && !g_gs_side)
		g_gs_side = gheap_alloc(GS_BUF_BYTES, 1);
	gs_install(1);
	rt_log("[gxshadow] the ground shadow (f_101865b0) walked natively: %s\n",
	       g_gs_dry ?
		       "the dry check: the game draws, the walk compared with it (FFXI_GX_SHADOWRX_DRY=1)" GS_FP_NOTE :
	       g_gs_z1 ?
		       "on, an actor's meshes one chain of the device's (FFXI_GX_SHADOWZ1=1)" :
	       g_gs_merge && g_gs_mbuf ?
		       "on, an actor's meshes one draw (FFXI_GX_SHADOWRX=1, FFXI_GX_SHADOWRX_MERGE=1)" :
		       "on, a draw a mesh (FFXI_GX_SHADOWRX=1; FFXI_GX_SHADOWRX_MERGE=1 or the lever shadowrxmerge: an actor's meshes one draw)");
}

/* the frame's end (present): the line every 2 s */
static void gxshadow_frame(void)
{
	if (!g_gs_armed)
		return;
	g_gs_frame++;
	g_gs_frames++;
	if (!(g_gs_frames & 2047u))
		/* (a mesh's box not kept past a zone's memory reuse) */
		gs_box_flush();
	if (!g_gs_log)
		return;
	static uint64_t last;
	uint64_t now = rt_monotonic_ns();
	if (!last)
		last = now;
	if (now - last < 2000000000ull)
		return;
	last = now;
	if (g_gs_dry)
		rt_log("[gxshadow] dry: calls %u, the game's draws %u, different %u%s%s; unrecorded %u; walked %u, models %u, triangles %u of %u, capped %u; fcw %04x" GS_FP_NOTE
		       "\n",
		       g_gs.dry_calls, g_gs.dry_draws, g_gs.dry_bad,
		       g_gs.dry_bad ? " (first: " : "",
		       g_gs.dry_bad ? g_gs.dry_first : "", g_gs.dry_lost,
		       g_gs.st.calls, g_gs.st.models, g_gs.st.tris,
		       g_gs.st.tested, g_gs.st.capped, g_gs.fcw);
	else
		rt_log("[gxshadow] %s: calls %u, models %u, triangles %u of %u tested, meshes drawn %u, the device's draws %u (merged %u, flushed full %u, not affine %u, through the game's wrapper %u), capped %u, refused %u, %.2f ms a frame, fcw %04x; box %d: %u meshes tested, %u rejected (%u triangles not walked), footprint exact %u calls, not %u\n",
		       rt_wrap_shadow_ground ?
			       (g_gs_merge && g_gs_mbuf ? "on, merged" :
							  "on, a draw a mesh") :
			       "off",
		       g_gs.st.calls, g_gs.st.models, g_gs.st.tris,
		       g_gs.st.tested, g_gs.st.draws, g_gs.dev_draws,
		       g_gs.merged_draws, g_gs.flushes, g_gs.alone,
		       g_gs.double_draws, g_gs.st.capped, g_gs.refused,
		       g_gs_frame ? (double)g_gs.ns / 1e6 / g_gs_frame : 0.0,
		       g_gs.fcw, g_gs_box, g_gs.st.boxed, g_gs.st.rejected,
		       g_gs.st.rej_tris, g_gs.st.foot_yes, g_gs.st.foot_no);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_gs_z1) {
		uint64_t st[7] = { 0 };
		uint32_t why[8] = { 0 };
		if (gfx_gx_shadow_stats)
			gfx_gx_shadow_stats(st, why);
		rt_log("[gxshadowz1] chains %u (%.1f meshes, %.1f triangles each), refused %u (drawn a mesh), flushed full %u, no room %u, begun again %u, dropped %u; the device's begins refused %llu (nothing %llu), packets since the start %llu; footprint %s\n",
		       g_gs.z1_chains,
		       g_gs.z1_chains ? (double)g_gs.z1_recs / g_gs.z1_chains :
					0.0,
		       g_gs.z1_chains ? (double)g_gs.z1_tris / g_gs.z1_chains :
					0.0,
		       g_gs.z1_refused, g_gs.z1_flush_full, g_gs.z1_nomem,
		       g_gs.z1_rebegun, g_gs.z1_dropped,
		       (unsigned long long)st[5], (unsigned long long)st[6],
		       (unsigned long long)st[0],
		       g_gs_box < 2   ? "off (shadowbox < 2)" :
		       g_gs_foot > 0  ? "exact (shadowbox 2: level 2)" :
		       g_gs_foot == 0 ? "not exact (level 1)" :
		       g_gs_box == 3  ? "level 2 always" :
					"not asked yet");
	}
#endif
	{
		/*
		 * the calls the footprint gate refused at stage 0's colour, by
		 * operation and arguments, since the last line
		 */
		char b[400];
		int at = 0;
		uint32_t other = 0, c[4];
		for (uint32_t i = 0; i < D3D8_SHADOW_COP_SLOTS; ++i)
			if (d3d8_shadow_cull_cop(i, c, i ? NULL : &other, 1) &&
			    at >= 0 && at < (int)sizeof(b))
				at += snprintf(b + at, sizeof(b) - (size_t)at,
					       "%s%s %s %s x%u", at ? ", " : "",
					       gs_top_name(c[0]),
					       gs_arg_name(c[1], 0),
					       gs_arg_name(c[2], 1), c[3]);
		if (at > 0 || other)
			rt_log("[gxshadow] footprint gate refused at stage 0's colour: %s%s (COLOROP ARG1 ARG2 xcalls; wave 7, W7-2's count)\n",
			       b, other ? ", more tuples than slots" : "");
	}
	if (g_gs_boxdry)
		rt_log("[gxshadow] boxdry: calls %u, the unboxed walk's draws %u, level 1 rejected %u, level 2 %u, level 2 kept draws %u, different %u (level 1), %u (level 2)%s%s; unrecorded %u\n",
		       g_gs.bdry_calls, g_gs.bdry_draws, g_gs.bdry_rej[0],
		       g_gs.bdry_rej[1], g_gs.bdry_kept, g_gs.bdry_bad[0],
		       g_gs.bdry_bad[1], g_gs.bdry_first[0] ? " (first: " : "",
		       g_gs.bdry_first[0] ? g_gs.bdry_first : "",
		       g_gs.bdry_lost);
	g_gs.st.calls = g_gs.st.models = g_gs.st.tested = g_gs.st.tris =
		g_gs.st.draws = g_gs.st.capped = 0;
	g_gs.st.boxed = g_gs.st.rejected = g_gs.st.rej_tris = g_gs.st.foot_yes =
		g_gs.st.foot_no = 0;
	g_gs.dev_draws = g_gs.merged_draws = g_gs.merged_tris = g_gs.flushes =
		g_gs.alone = g_gs.double_draws = g_gs.refused = 0;
	g_gs.z1_chains = g_gs.z1_recs = g_gs.z1_tris = g_gs.z1_refused =
		g_gs.z1_nomem = g_gs.z1_rebegun = g_gs.z1_dropped =
			g_gs.z1_flush_full = 0;
	g_gs.ns = 0;
	g_gs_frame = 0;
}
#else
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
static int gxshadow_set(int on)
{
	return (void)on, -1;
}
static int gxshadow_merge_set(int on)
{
	return (void)on, -1;
}
static int gxshadow_box_set(int level)
{
	return (void)level, -1;
}
static int gxshadow_z1_set(int on)
{
	return (void)on, -1;
}
#endif
static void gxshadow_setup(void)
{
	const char *e = getenv("FFXI_GX_SHADOWRX");
	const char *d = getenv("FFXI_GX_SHADOWRX_DRY");
	if ((e && atoi(e) > 0) || (d && atoi(d) > 0))
		rt_log("[gxshadow] build %s has no shadow_ground wrap (recomp/meta/wii.json): FFXI_GX_SHADOWRX does nothing\n",
		       FFXI_BUILD);
}
static inline void gxshadow_frame(void)
{
}
#endif
