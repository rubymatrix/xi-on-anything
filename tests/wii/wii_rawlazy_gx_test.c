/* SPDX-License-Identifier: MIT */
/*
 * The zone's raw list call against libogc's lazy state, on the host:
 * gx_raw_wii.c, tev_wii.c and gx_shadow.c (the TEV's and the maps' shadows, the
 * maps as a cache) compiled against third_party/xiwl/tests/platform/gx_stub,
 * whose libogc models gx.o's dirty word, its copies of the texture coordinates'
 * scales, TEV orders, genMode and PE control, the lazy flush at GX_Begin,
 * GX_CallDispList and GX_Flush, and the BP registers the FIFO and a display
 * list's commands set.
 * - A raw hit after the draw of another texture whose map the cache had moved
 *   (the maps' forget after the list then followed that draw's TEV orders:
 *   GX_SetTevOrder, libogc's scales owed) leaves the record's scales, TEV order
 *   and texture, as begin's own draw of the same record leaves them (the host's
 *   form of the dry check);
 * - the texture factor's register load after a list (tevregsync's
 *   GX_PixModeSync) leaves the list's PE control (its z compare location), not
 *   libogc's copy of the draw before's;
 * - the close: a lazy bit raised after the list but the channels' is dropped
 *   before the vertex list's flush (the scales and genMode stay the list's),
 *   the channels' kept;
 * - the draw after a raw hit of the same layout (the dry check's begin; a
 *   level-1 run, a miss): the direct layer holds the list's layout by its host
 *   side alone (gx_direct_wii.c's layout_host), libogc's copies of the layout's
 *   registers are another draw's; left out, the layout's coordinate and colour
 *   counts in genMode came from libogc's copy at the next genMode flush (its
 *   TEV stage count's, its cull mode's): "the run left 004811, begin 004810";
 * - likewise the matrix indices (CP 0x30, XF 0x1018), written whole from
 *   libogc's copies at a generator's set; the vertex descriptor, the formats,
 *   the XF counts and the channels' controls compared too (their bits raised by
 *   the layout's own setters alone);
 * - the draw after a raw hit of the same layout but another record (a
 *   coordinate back to the identity): its own generators, not the list's (which
 *   the dry check, drawing the same record twice, cannot see);
 * - the check right before the raw hit's vertex list: a lazy bit raised after
 *   the close dropped and named. Built and run by tools/build_wii.py xiwl-test
 *   (tests/xiwl_tests.json), on the host and under qemu-ppc (--be).
 */
#include <ogc/gx.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_pkt.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/platform.h"
#include "wl/platform/tev.h"
#include "wl/platform/wii/gx_wii_internal.h"

/* stand-ins for gx_wii.c */

/* a lit draw's material: a channel's lazy bit */
static const GXColor k_mat = { 1, 2, 3, 4 };
static unsigned int g_invalidates;

/*
 * gx_wii.c's wl_gx_invalidate_shadow (wl_gx_wii_invalidate_shadow_maps(0xFF))
 * as far as the TEV and the maps go: the shadows forgotten
 * (wl_gx_shadow_forget), then gx_direct_wii.c's wl_gx_wii_texmaps_forget: the
 * maps' cache forgotten and, when a logical map had moved, the TEV's applied
 * orders followed to the maps they now read (wl_tev_maps_follow)
 */
void wl_gx_invalidate_shadow(void)
{
	g_invalidates++;
	wl_gx_shadow_forget();
	if (wl_gx_shadow_texture_forget(0xFFu))
		wl_tev_maps_follow();
}

void wl_gx_wii_note_commands(void)
{
}

/*
 * the layout (gx_direct_wii.c's wl_gx_direct_layout, and the raw run's
 * layout_host, as far as libogc's copies go)
 */

struct Lay {
	bool on; /* the draw sets a layout */
	/*
	 * texture coordinates sent, TEX0 on in order, each generated from its
	 * own input through the identity
	 */
	uint8_t coords;
	uint8_t chans; /* colour channels */
};

static struct Lay g_held; /* the layout the direct layer holds (d.layout) */
static bool g_held_known; /* (d.layout_known) */

/*
 * the channels' controls of an unlit layout (wl_gx_direct_layout's and
 * layout_host's: the draw's own, not in a list)
 */
static void layout_channels(void)
{
	GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_VTX,
		       GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
	GX_SetChanCtrl(GX_COLOR1A1, GX_DISABLE, GX_SRC_REG, GX_SRC_REG,
		       GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
}

/*
 * wl_gx_direct_layout: left out when the direct layer holds the same layout and
 * libogc's copies hold it too (wl_gx_wii_layout_held); else the descriptor, the
 * formats, the generators, the counts and the channels' controls, and libogc's
 * copies are the layout's (wl_gx_wii_layout_sent)
 */
static void layout_send(const struct Lay *l)
{
	if (g_held_known && memcmp(&g_held, l, sizeof(*l)) == 0 &&
	    wl_gx_wii_layout_held()) {
		return;
	}
	g_held = *l;
	g_held_known = true;
	GX_ClearVtxDesc();
	GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
	GX_SetVtxAttrFmt(GX_VTXFMT7, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
	for (unsigned int n = 0; n < l->coords; n++) {
		GX_SetVtxDesc((u8)(GX_VA_TEX0 + n), GX_DIRECT);
		GX_SetVtxAttrFmt(GX_VTXFMT7, GX_VA_TEX0 + n, GX_TEX_ST, GX_F32,
				 0);
		GX_SetTexCoordGen((u16)(GX_TEXCOORD0 + n), GX_TG_MTX2x4,
				  GX_TG_TEX0 + n, GX_IDENTITY);
	}
	GX_SetNumTexGens(l->coords);
	GX_SetNumChans(l->chans);
	layout_channels();
	wl_gx_wii_layout_sent();
}

/*
 * the raw run's layout_host: the layout the direct layer holds set by its host
 * side, the channels' controls sent (no command of the descriptor, the formats,
 * the generators or the counts: the list's)
 */
static void layout_host(const struct Lay *l)
{
	g_held = *l;
	g_held_known = true;
	layout_channels();
}

/* the direct layer's draw, as far as the maps, the TEV and the PE control go */

#define L g_gx_stub_lazy

struct Draw {
	GXTexObj tex;
	uint32_t id; /* the texture's identity (its map key's image word) */
	bool early; /* z compared before texturing (GX_SetZCompLoc) */
	/*
	 * the texture factor in REG2, loaded after the TEV's apply with
	 * tevregsync's sync
	 */
	bool tfp;
	uint32_t factor; /* its value */
	uint8_t logical; /* the logical map stage 0 reads */
	/* */
	struct Lay lay; /* its layout (lay.on: set by its begin) */
	bool untextured; /* a vertex colour's program, no map */
	/*
	 * the program's stages (0, 1: the recipe's one; more: passes after it)
	 */
	uint8_t stages;
	/*
	 * its cull mode (with a layout: wl_gx_direct_cull's, through its
	 * shadow)
	 */
	uint8_t cull;
	/*
	 * a coordinate's generator through its texture matrix
	 * (wl_gx_direct_texgen's: coordinate n's
	 */
	bool tg;
	/*
	 * GX_TEXMTX0 + 3 n), else each coordinate through the identity (the
	 * layout's own)
	 */
	uint8_t tg_coord;
};

static uint8_t g_vlist[32] __attribute__((aligned(
	32))); /* a vertex list: NOPs (its primitives are not modelled) */

static void draw_init(struct Draw *d, uint32_t id, u16 w, u16 h, bool early,
		      uint8_t logical)
{
	memset(d, 0, sizeof(*d));
	GX_InitTexObj(&d->tex, (void *)(uintptr_t)(0x1000u * id), w, h,
		      GX_TF_I8, GX_REPEAT, GX_REPEAT, 0);
	d->id = id;
	d->early = early;
	d->logical = logical;
}

/*
 * the draw's map: its texture bound to its logical map through the maps' cache
 * (gx_direct_wii.c's map_for) and loaded where the cache put it unless that map
 * holds it already (load_texture's whole load)
 */
static uint8_t draw_map(const struct Draw *d)
{
	uint32_t key[WL_GX_MAP_KEY_WORDS] = { d->tex.w, d->tex.h, 0, d->id, 0 };
	bool held = false;
	const uint8_t m =
		(uint8_t)wl_gx_shadow_map_bind(d->logical, key, &held);

	if (!held) {
		GXTexObj t = d->tex;

		GX_LoadTexObj(&t, m);
	}
	return m;
}

/*
 * a draw's begin and its vertex list: the map, the program (stage 0 its
 * texture, the draw's logical map: the TEV reads the map the cache put it in,
 * tev_wii.c's map_read), the z compare location, the texture factor; the list's
 * call as gx_direct_wii.c's wl_gx_direct_list_call makes it (the TEV's orders
 * following the maps first: primitive_state)
 */
static void draw_begin(const struct Draw *d)
{
	WlTevProgram p;

	if (d->lay.on)
		layout_send(&d->lay);
	if (d->tg) {
		/*
		 * (wl_gx_direct_texgen: its shadow, d.texgen_set, forgotten by
		 * a list and by a layout's send. A coordinate back to the
		 * identity is set only where d.texgen_set says a matrix was:
		 * after a list, never, so none is modelled here)
		 */
		GX_SetTexCoordGen((u16)(GX_TEXCOORD0 + d->tg_coord),
				  GX_TG_MTX2x4, GX_TG_TEX0 + d->tg_coord,
				  GX_TEXMTX0 + 3u * d->tg_coord);
	}
	if (!d->untextured)
		(void)draw_map(d);
	wl_tev_recipe(&p, d->untextured ? WL_GX_RECIPE_VERTEX_COLOR :
					  WL_GX_RECIPE_TEX_MODULATE);
	if (!d->untextured)
		p.stages[0].texmap = d->logical;
	for (unsigned int s = 1; s < d->stages; s++)
		(void)wl_tev_add_stage(&p);
	wl_tev_apply_unchecked_ex(&p, WL_TEV_APPLY_CHANGES);
	if (d->lay.on) {
		/*
		 * (wl_gx_direct_cull: through its shadow, forgotten with the
		 * raster's by a list)
		 */
		const uint8_t mode = d->cull;

		if (wl_gx_shadow_differs(WL_GX_SHADOW_CULL, &mode,
					 sizeof(mode))) {
			GX_SetCullMode(mode);
		}
	}
	GX_SetZCompLoc(d->early ? GX_TRUE : GX_FALSE);
	if (d->tfp)
		wl_tev_preload_one(WL_TEV_REG2, d->factor);
}

static void vertex_list(void)
{
	wl_tev_maps_follow();
	GX_CallDispList(g_vlist, sizeof(g_vlist));
}

/*
 * the whole state forgotten (a capture's, or the dry check's begin: the
 * device's beliefs and every shadow)
 */
static void forget_all(void)
{
	wl_tev_raw_forget();
	wl_gx_invalidate_shadow();
}

/*
 * the capture's forget (wl_gx_direct_raw_forget_all): every shadow and the
 * direct layer's layout
 */
static void capture_forget(void)
{
	forget_all();
	g_held_known = false;
}

static void reset(void)
{
	gx_stub_reset();
	g_held_known = false; /* (wl_gx_direct_begin's: a frame's start) */
	wl_gx_wii_raw_disarm();
	wl_tev_set_regsync(1); /* */
	wl_gx_shadow_maps_cache(true);
	wl_gx_shadow_maps_begin();
	forget_all();
	memset(g_vlist, 0, sizeof(g_vlist));
}

/*
 * a raw list: the registers a record's capture left (gx_raw.c's kept commands,
 * as BP writes)
 */

enum { REGS = 8 };
static const uint8_t k_regs[REGS] = { 0x28, 0x30, 0x31, 0x43,
				      0x80, 0x88, 0x00, 0x63 };

struct RawList {
	uint8_t bytes[1024] __attribute__((aligned(32)));
	/* (reg: the values the list writes, k_regs' order) */
	uint32_t n, pe, reg[REGS];
};

static void put_bp(struct RawList *r, uint32_t word)
{
	r->bytes[r->n++] = 0x61;
	r->bytes[r->n++] = (uint8_t)(word >> 24);
	r->bytes[r->n++] = (uint8_t)(word >> 16);
	r->bytes[r->n++] = (uint8_t)(word >> 8);
	r->bytes[r->n++] = (uint8_t)word;
}

static void put_word(struct RawList *r, uint32_t v)
{
	r->bytes[r->n++] = (uint8_t)(v >> 24);
	r->bytes[r->n++] = (uint8_t)(v >> 16);
	r->bytes[r->n++] = (uint8_t)(v >> 8);
	r->bytes[r->n++] = (uint8_t)v;
}

static bool cp_known(unsigned int reg)
{
	return (L.cp_known[reg >> 5] >> (reg & 31u)) & 1u;
}

static bool xf_known(unsigned int address)
{
	const unsigned int a = address - 0x1000u;

	return a < GX_STUB_XF_REGS && ((L.xf_known[a >> 5] >> (a & 31u)) & 1u);
}

/*
 * the XF registers a list keeps (gx_raw.c's classes): the vertex spec and
 * colour count, the matrix indices, the coordinate count and the generators
 * (not the channels' controls 0x100E-0x1011: the draw's own)
 */
static bool xf_kept(unsigned int address)
{
	return address == 0x1008u || address == 0x1009u || address == 0x1018u ||
	       address == 0x1019u || (address >= 0x103Fu && address < 0x1060u);
}

/*
 * the record of draw `b` as a capture makes it: everything forgotten, its begin
 * and its vertex list, the registers its span wrote read (BP: k_regs; CP: every
 * one; XF: the kept ones)
 */
static void capture(const struct Draw *b, struct RawList *r)
{
	reset();
	capture_forget();
	draw_begin(b);
	vertex_list();
	memset(r, 0, sizeof(*r));
	for (unsigned int i = 0; i < REGS; i++) {
		r->reg[i] = k_regs[i] == 0x63 ? 0u : L.bp[k_regs[i]];
		put_bp(r, (uint32_t)k_regs[i] << 24 | r->reg[i]);
	}
	for (unsigned int c = 0; c < 256u; c++) {
		if (cp_known(c)) {
			r->bytes[r->n++] = 0x08;
			r->bytes[r->n++] = (uint8_t)c;
			put_word(r, L.cp[c]);
		}
	}
	for (unsigned int a = 0x1000u; a < 0x1000u + GX_STUB_XF_REGS; a++) {
		if (xf_kept(a) && xf_known(a)) {
			r->bytes[r->n++] = 0x10;
			/*
			 * (one word: its count less one, 0, then the
			 * address)
			 */
			put_word(r, a);
			put_word(r, L.xf[a - 0x1000u]);
		}
	}
	r->pe = L.bp[0x43];
	r->n = (r->n + 31u) & ~31u; /* (NOP-padded) */
}

/*
 * the draws before the hit: Y (texture C, 512 x 512, logical map 0: map 0), Z
 * (texture A, 512 x 256, logical map 2: map 2), then A (texture A again,
 * logical map 0: the cache finds it in map 2 and moves logical map 0 there; z
 * early)
 */
static void draws_before(void)
{
	struct Draw y, z, a;

	reset();
	draw_init(&y, 1, 512, 512, false, 0);
	draw_init(&z, 2, 512, 256, false, 2);
	draw_init(&a, 2, 512, 256, true, 0);
	draw_begin(&y);
	vertex_list();
	draw_begin(&z);
	vertex_list();
	draw_begin(&a);
	vertex_list();
}

static uint32_t g_late; /* (the last raw hit's check before its vertex list) */

/*
 * a raw hit of record `r` (draw `b`'s): gx_direct_wii.c's
 * wl_gx_direct_raw_state (the layout's host side, the list's call), the
 * device's per-draw loads (the texture factor's: z4raw_run), its close
 * (wl_d3d8_z4_run), then the vertex list, the check before it first
 * (primitive_state's), the draw's end (wl_d3d8_external_end:
 * wl_gx_direct_raw_end)
 */
static void raw_hit(const struct Draw *b, const struct RawList *r)
{
	if (b->lay.on)
		layout_host(&b->lay);
	wl_gx_wii_raw_call(r->bytes, r->n);
	if (b->tfp)
		(void)wl_gx_wii_raw_preload(WL_TEV_REG2, b->factor, r->pe);
	/* (a lit draw's material: a channel's lazy bit) */
	GX_SetChanMatColor(GX_COLOR0A0, k_mat);
	(void)wl_gx_wii_raw_close();
	g_late = wl_gx_wii_raw_armed ? wl_gx_wii_raw_late() : 0u;
	vertex_list();
	wl_gx_wii_raw_disarm();
}

/* the registers a draw's state leaves, compared */

struct Regs {
	uint32_t bp[256], cp[256], xf[GX_STUB_XF_REGS];
};

static struct Regs g_run, g_begin;

static void regs_read(struct Regs *o)
{
	memcpy(o->bp, L.bp, sizeof(o->bp));
	memcpy(o->cp, L.cp, sizeof(o->cp));
	memcpy(o->xf, L.xf, sizeof(o->xf));
}

/*
 * the packed registers libogc writes from its copies (BP k_regs but the sync;
 * CP's matrix indices, descriptor and format 7; XF's vertex spec, colour count,
 * matrix indices, coordinate count and generators, and the channels' controls
 * 0x100E-0x1011, which are the draw's own loads, layout_host's): the first that
 * differs ("<an> left .., <bn> ..."), or NULL
 */
static const char *regs_differ(const struct Regs *a, const struct Regs *b,
			       const char *an, const char *bn, char *text,
			       size_t size)
{
	static const u8 cp[] = { 0x30, 0x40, 0x50, 0x60, 0x77, 0x87, 0x97 };

	for (unsigned int i = 0; i < REGS; i++) {
		if (k_regs[i] != 0x63 && a->bp[k_regs[i]] != b->bp[k_regs[i]]) {
			snprintf(text, size, "BP %02x: %s left %06x, %s %06x",
				 k_regs[i], an, (unsigned int)a->bp[k_regs[i]],
				 bn, (unsigned int)b->bp[k_regs[i]]);
			return text;
		}
	}
	for (unsigned int i = 0; i < sizeof(cp); i++) {
		if (a->cp[cp[i]] != b->cp[cp[i]]) {
			snprintf(text, size, "CP %02x: %s left %08x, %s %08x",
				 cp[i], an, (unsigned int)a->cp[cp[i]], bn,
				 (unsigned int)b->cp[cp[i]]);
			return text;
		}
	}
	for (unsigned int w = 0x1000u; w < 0x1000u + GX_STUB_XF_REGS; w++) {
		if ((xf_kept(w) || (w >= 0x100Eu && w <= 0x1011u)) &&
		    a->xf[w - 0x1000u] != b->xf[w - 0x1000u]) {
			snprintf(text, size, "XF %04x: %s left %08x, %s %08x",
				 w, an, (unsigned int)a->xf[w - 0x1000u], bn,
				 (unsigned int)b->xf[w - 0x1000u]);
			return text;
		}
	}
	return NULL;
}

static unsigned int log_count_from(unsigned int from, const char *prefix)
{
	unsigned int n = 0;

	for (unsigned int i = from; i < g_gx_stub_log_count; i++)
		n += strncmp(g_gx_stub_log[i], prefix, strlen(prefix)) == 0;
	return n;
}

static uint32_t g_r1[256], g_r2[256];

/* the tests */

TEST raw_hit_after_another_texture(void)
{
	struct Draw b;
	struct RawList r;
	unsigned int from;

	draw_init(&b, 3, 256, 256, false, 0);
	capture(&b, &r);
	ASSERT_EQ_FMT(0x0100FFu, r.reg[1],
		      "%06x"); /* (the record's scale: 256 wide, repeat) */
	draws_before();
	ASSERT_EQ_FMT(
		2u, L.tev_tex_map[0],
		"%u"); /* (libogc's copy: stage 0 reads map 2, the cache's) */
	from = g_gx_stub_log_count;
	raw_hit(&b, &r);
	memcpy(g_r1, L.bp, sizeof(g_r1));
	ASSERT_EQ_FMT(0x0100FFu, g_r1[0x30], "%06x"); /* */
	ASSERT_EQ_FMT(0x0100FFu, g_r1[0x31], "%06x");
	/* (nothing of the forget sent after the list: no TEV order followed) */
	ASSERT_EQ_FMT(0u, log_count_from(from, "GX_SetTevOrder"), "%u");
	/*
	 * begin's own draw of the same record, everything forgotten first (the
	 * dry check's): the same registers
	 */
	forget_all();
	draw_begin(&b);
	vertex_list();
	memcpy(g_r2, L.bp, sizeof(g_r2));
	for (unsigned int i = 0; i < REGS; i++) {
		const unsigned int reg = k_regs[i];

		if (reg != 0x63) {
			ASSERT_EQ_FMTm(
				"a register the raw hit left is not begin's",
				g_r2[reg], g_r1[reg], "%06x");
		}
	}
	PASS();
}

TEST raw_preload_keeps_the_lists_pe(void)
{
	struct Draw b;
	struct RawList r;

	draw_init(&b, 3, 256, 256, false, 0);
	b.tfp = true;
	b.factor = 0x80402010u;
	capture(&b, &r);
	ASSERT_EQ_FMT(0u, (r.pe >> 6) & 1u,
		      "%u"); /* (the record: z compared after texturing) */
	/* (the draw before: z compared before texturing, libogc's copy) */
	draws_before();
	ASSERT_EQ_FMT(1u, (L.pe_cntrl >> 6) & 1u, "%u");
	raw_hit(&b, &r);
	ASSERT_EQ_FMT(r.pe, L.bp[0x43], "%06x");
	PASS();
}

TEST raw_close_drops_stale_lazy_bits(void)
{
	struct Draw b;
	struct RawList r;

	draw_init(&b, 3, 256, 256, false, 0);
	capture(&b, &r);
	draws_before();
	wl_gx_wii_raw_call(r.bytes, r.n);
	/*
	 * (lazy setters after the list: the scales owed (a TEV order's or a
	 * map's load), genMode's stage count; a channel's material)
	 */
	*gx_stub_lazy_word() |= 0x0001u;
	GX_SetNumTevStages(2);
	GX_SetChanMatColor(GX_COLOR0A0, k_mat);
	ASSERT(wl_gx_wii_lazy_known());
	ASSERT_EQ_FMT(0x0005u, wl_gx_wii_raw_close(), "%04x");
	ASSERT_EQ_FMT(0x0400u, *gx_stub_lazy_word(),
		      "%04x"); /* (the channel's kept: the draw's own) */
	vertex_list();
	ASSERT_EQ_FMT(0x0100FFu, L.bp[0x30], "%06x");
	ASSERT_EQ_FMT(r.reg[6], L.bp[0x00], "%06x"); /* (genMode: the list's) */
	ASSERT_EQ_FMT(0u, wl_gx_wii_raw_close(),
		      "%04x"); /* (nothing owed now) */
	PASS();
}

/*
 * the draw after a raw hit of the same layout: its own counts in genMode. The
 * record (3 stages, one coordinate, one colour, cull back: genMode 004811) and
 * the draw before (vertex colour, no coordinate: libogc's copy of the count 0)
 */
static void c217_draws(struct Draw *b, struct Draw *x)
{
	draw_init(b, 3, 256, 256, false, 0);
	b->lay = (struct Lay){ true, 1, 1 };
	b->stages = 3;
	b->cull = GX_CULL_BACK;
	draw_init(x, 1, 64, 64, false, 0);
	x->lay = (struct Lay){ true, 0, 1 };
	x->untextured = true;
	x->stages = 3;
	x->cull = GX_CULL_BACK;
}

TEST raw_next_draw_keeps_its_counts(void)
{
	struct Draw b, x;
	struct RawList r;

	static char
		/* (greatest prints a message after the test returns) */
		text[120];
	const char *diff;

	c217_draws(&b, &x);
	capture(&b, &r);
	ASSERT_EQ_FMT(0x004811u, r.reg[6], "%06x"); /* */
	reset();
	draw_begin(&x);
	vertex_list();
	ASSERT_EQ_FMT(0x004810u, L.bp[0x00],
		      "%06x"); /* (libogc's copy: no coordinate) */
	raw_hit(&b, &r);
	regs_read(&g_run);
	ASSERT_EQ_FMT(
		0x004811u, g_run.bp[0x00],
		"%06x"); /* (the run: the list's genMode, the record's own) */
	/* (nothing raised between the close and the vertex list) */
	ASSERT_EQ_FMT(0u, g_late, "%08x");
	/*
	 * the next draw of the same layout: begin's own of the same record, as
	 * the dry check makes it (the device's beliefs and every shadow
	 * forgotten, not the direct layer's layout: z4_forget_beliefs), as a
	 * level-1 run or a miss after a raw hit; its TEV stage count and cull
	 * mode raise genMode's bit
	 */
	forget_all();
	draw_begin(&b);
	vertex_list();
	regs_read(&g_begin);
	ASSERT_EQ_FMTm(
		"genMode: begin's coordinate count (not 004810, libogc's copy of the draw before's)",
		0x004811u, g_begin.bp[0x00], "%06x");
	ASSERT_EQ_FMT(1u, g_begin.xf[0x3F],
		      "%u"); /* (XF 0x103F, the coordinate count) */
	ASSERT_EQ_FMT(1u, g_begin.xf[0x09],
		      "%u"); /* (XF 0x1009, the colour count) */
	diff = regs_differ(&g_run, &g_begin, "the run", "begin", text,
			   sizeof(text));
	ASSERTm(diff != NULL ? diff : "", diff == NULL);
	PASS();
}

/*
 * the matrix indices (CP 0x30, XF 0x1018: the position's and coordinates 0-3's,
 * written whole from libogc's copies at any generator's set): the record's
 * coordinate 1 through its texture matrix, coordinate 0 the identity; the draw
 * before, the same layout, its coordinate 0 through its matrix (libogc's copy
 * of coordinate 0's: GX_TEXMTX0, a coordinate the draw reads)
 */
TEST raw_next_draw_keeps_its_matrix_indices(void)
{
	struct Draw b, x;
	struct RawList r;

	static char
		/* (greatest prints a message after the test returns) */
		text[120];
	const char *diff;

	draw_init(&b, 3, 256, 256, false, 0);
	b.lay = (struct Lay){ true, 2, 1 };
	b.cull = GX_CULL_BACK;
	b.tg = true;
	b.tg_coord = 1;
	x = b;
	x.id = 1;
	x.tg_coord = 0;
	capture(&b, &r);
	ASSERT_EQ_FMT((u32)GX_IDENTITY << 6 | (u32)GX_TEXMTX1 << 12 |
			      (u32)GX_IDENTITY << 18 | (u32)GX_IDENTITY << 24,
		      L.cp[0x30], "%08x");
	reset();
	draw_begin(&x);
	vertex_list();
	raw_hit(&b, &r);
	regs_read(&g_run);
	ASSERT_EQ_FMT(r.reg[6], g_run.bp[0x00], "%06x");
	forget_all();
	draw_begin(&b);
	vertex_list();
	regs_read(&g_begin);
	diff = regs_differ(&g_run, &g_begin, "the run", "begin", text,
			   sizeof(text));
	ASSERTm(diff != NULL ? diff : "", diff == NULL);
	PASS();
}

/*
 * the draw after a raw hit of the same layout but another record, its
 * coordinates through the identity where the record's coordinate 0 went through
 * its matrix (a scrolling texture's record, then a still one): its registers as
 * its own draw from nothing leaves them. Left out, its layout sent no
 * generator, and d3d8's coordinate back to the identity (wl_gx_direct_texgen
 * with no matrix) is sent only where d.texgen_set says a matrix was, which a
 * list clears: the list's matrix index stayed. The dry check cannot see it (its
 * begin draws the same record as the run). Then the same draw again: the layout
 * held, nothing sent (the layout is sent again once after a list, not at every
 * draw)
 */
TEST raw_next_draw_resets_its_generators(void)
{
	struct Draw b, y;
	struct RawList r;

	static char
		/* (greatest prints a message after the test returns) */
		text[120];
	const char *diff;
	static struct Regs fresh;
	unsigned int from;

	draw_init(&b, 3, 256, 256, false, 0);
	b.lay = (struct Lay){ true, 2, 1 };
	b.cull = GX_CULL_BACK;
	b.tg = true;
	b.tg_coord = 0;
	y = b;
	y.tg = false;
	capture(&b, &r);
	ASSERT_EQ_FMT((u32)GX_TEXMTX0 << 6 | (u32)GX_IDENTITY << 12 |
			      (u32)GX_IDENTITY << 18 | (u32)GX_IDENTITY << 24,
		      L.cp[0x30], "%08x");
	/*
	 * (y's own draw from nothing: GX_Init's copies, everything forgotten)
	 */
	reset();
	capture_forget();
	draw_begin(&y);
	vertex_list();
	regs_read(&fresh);
	ASSERT_EQ_FMT((u32)GX_IDENTITY << 6 | (u32)GX_IDENTITY << 12 |
			      (u32)GX_IDENTITY << 18 | (u32)GX_IDENTITY << 24,
		      fresh.cp[0x30], "%08x");
	/*
	 * y, the raw hit of b's record, then y (its shadows as the list left
	 * them: no forget but the list's own)
	 */
	reset();
	draw_begin(&y);
	vertex_list();
	raw_hit(&b, &r);
	draw_begin(&y);
	vertex_list();
	regs_read(&g_begin);
	diff = regs_differ(&fresh, &g_begin, "y's own draw",
			   "y after the raw hit", text, sizeof(text));
	ASSERTm(diff != NULL ? diff : "", diff == NULL);
	from = g_gx_stub_log_count;
	draw_begin(&y);
	vertex_list();
	ASSERT_EQ_FMT(0u, log_count_from(from, "GX_ClearVtxDesc"), "%u");
	ASSERT_EQ_FMT(0u, log_count_from(from, "GX_SetTexCoordGen"), "%u");
	PASS();
}

/*
 * the check right before the raw hit's vertex list: a lazy bit raised after the
 * close (a layout's coordinate count here) dropped and named, once; none owed
 * without a close, or after the draw's end
 */
TEST raw_late_bits_named(void)
{
	struct Draw b, x;
	struct RawList r;
	uint32_t late;

	c217_draws(&b, &x);
	capture(&b, &r);
	reset();
	draw_begin(&x);
	vertex_list();
	layout_host(&b.lay);
	wl_gx_wii_raw_call(r.bytes, r.n);
	ASSERT_FALSE(wl_gx_wii_raw_armed);
	ASSERT_EQ_FMT(0u, wl_gx_wii_raw_close(), "%08x");
	ASSERT(wl_gx_wii_raw_armed);
	/*
	 * (a setter after the close: libogc's copy of the count, the
	 * list's then rewritten)
	 */
	GX_SetNumTexGens(0);
	late = wl_gx_wii_raw_late();
	ASSERT_EQ_FMT(0x02000004u, late, "%08x");
	ASSERT_FALSE(wl_gx_wii_raw_armed);
	GX_SetNumTexGens(0);
	late = wl_gx_wii_raw_late();
	ASSERT_EQ_FMT(0u, late,
		      "%08x"); /* (once: the second set is not dropped) */
	*gx_stub_lazy_word() &= ~0x02000004u;
	vertex_list();
	ASSERT_EQ_FMT(0x004811u, L.bp[0x00],
		      "%06x"); /* (the list's genMode kept) */
	ASSERT_EQ_FMT(1u, L.xf[0x3F], "%u");
	/*
	 * a close, then the draw ended with no vertex list (the dry check's
	 * run, a draw given back): nothing dropped after it
	 */
	(void)wl_gx_wii_raw_close();
	wl_gx_wii_raw_disarm();
	GX_SetNumTexGens(1);
	late = wl_gx_wii_raw_late();
	ASSERT_EQ_FMT(0u, late, "%08x");
	ASSERT_EQ_FMT(0x02000004u, *gx_stub_lazy_word() & 0x02000004u,
		      "%08x"); /* (the next draw's own, kept) */
	PASS();
}

/*
 * a segment of runtime hits The runtime's hit calls a record's lists with
 * wl_pkt_call (gx_pkt_wii.c: GX's CALL written to the pipe, no lazy flush, no
 * shadow forgotten), loads its own (a channel's: the material), closes (the
 * bits but the channels' dropped) and calls its vertex list; the shadows the
 * lists wrote behind are forgotten once, at the segment's exit; the bits begin
 * owed are written at the segment's entry, before the first list
 */
static void pkt_hit(const struct Draw *b, const struct RawList *r)
{
	if (b->lay.on)
		layout_host(&b->lay);
	wl_pkt_call(r->bytes, r->n);
	if (b->tfp)
		(void)wl_gx_wii_raw_preload(WL_TEV_REG2, b->factor, r->pe);
	GX_SetChanMatColor(GX_COLOR0A0, k_mat);
	(void)wl_gx_wii_raw_close();
	g_late = wl_gx_wii_raw_armed ? wl_gx_wii_raw_late() : 0u;
	vertex_list();
	wl_gx_wii_raw_disarm();
}

static void pkt_enter(void)
{
	if (wl_pkt_lazy() != 0u)
		wl_pkt_lazy_flush();
}

static void pkt_exit(void)
{
	wl_tev_raw_forget();
	wl_gx_invalidate_shadow();
	wl_gx_shadow_epoch_move();
}

TEST pkt_segment_two_records(void)
{
	struct Draw b1, b2;
	static struct RawList r1, r2;
	unsigned int from;

	draw_init(&b1, 3, 256, 256, false, 0);
	draw_init(&b2, 4, 128, 64, true, 0);
	capture(&b1, &r1);
	capture(&b2, &r2);
	ASSERT(r1.reg[1] != r2.reg[1]); /* (the two records' scales differ) */
	draws_before();
	from = g_gx_stub_log_count;
	pkt_enter();
	/*
	 * (nothing owed at the entry: begin's vertex list flushed it)
	 */
	ASSERT_EQ_FMT(0u, *gx_stub_lazy_word() & ~0xFF00u, "%08x");
	pkt_hit(&b1, &r1);
	ASSERT_EQ_FMT(r1.reg[1], L.bp[0x30], "%06x");
	pkt_hit(&b2, &r2);
	/*
	 * (the second record's scale: no copy of another's written over
	 * it)
	 */
	ASSERT_EQ_FMT(r2.reg[1], L.bp[0x30], "%06x");
	ASSERT_EQ_FMT(r2.reg[0], L.bp[0x28], "%06x");
	ASSERT_EQ_FMT(r2.pe, L.bp[0x43], "%06x");
	pkt_hit(&b1, &r1); /* (back to the first: its list called again) */
	ASSERT_EQ_FMT(r1.reg[1], L.bp[0x30], "%06x");
	ASSERT_EQ_FMT(0u, log_count_from(from, "GX_SetTevOrder"),
		      "%u"); /* (inside the segment nothing set the TEV) */
	regs_read(&g_run);
	/*
	 * the exit: the shadows forgotten once; begin's own draw of the same
	 * (the dry check's) leaves the same registers
	 */
	pkt_exit();
	draw_begin(&b1);
	vertex_list();
	regs_read(&g_begin);
	{
		char text[160];
		const char *d = regs_differ(&g_run, &g_begin, "the segment",
					    "begin", text, sizeof(text));
		ASSERTm(d != NULL ? d : "", d == NULL);
	}
	PASS();
}

TEST pkt_entry_writes_owed_bits_first(void)
{
	struct Draw b, other;
	static struct RawList r;

	draw_init(&b, 3, 256, 256, false, 0);
	draw_init(&other, 5, 512, 512, false, 0);
	capture(&b, &r);
	draws_before();
	/*
	 * (a setter of the draw before raised a scale's bit and left it owed:
	 * another texture's size in libogc's copy)
	 */
	draw_begin(&other);
	ASSERT((*gx_stub_lazy_word() & 0x0001u) != 0u);
	pkt_enter(); /* (the entry writes it now, before the list) */
	ASSERT_EQ_FMT(0u, *gx_stub_lazy_word(), "%08x");
	pkt_hit(&b, &r);
	/*
	 * (the list's scale kept: the bit was not owed at its vertex
	 * list)
	 */
	ASSERT_EQ_FMT(r.reg[1], L.bp[0x30], "%06x");
	/*
	 * (without the entry's write the bit is still owed at the hit's close,
	 * which drops it (the list's scale kept, the draw before's lost: the
	 * runtime counts such an entry), and none is late)
	 */
	draws_before();
	draw_begin(&other);
	ASSERT((*gx_stub_lazy_word() & 0x0001u) != 0u);
	wl_pkt_call(r.bytes, r.n);
	ASSERT_EQ_FMT(0x0001u, wl_gx_wii_raw_close() & 0x0001u, "%08x");
	g_late = wl_gx_wii_raw_late();
	vertex_list();
	wl_gx_wii_raw_disarm();
	ASSERT_EQ_FMT(r.reg[1], L.bp[0x30], "%06x");
	ASSERT_EQ_FMT(0u, g_late, "%08x");
	PASS();
}

SUITE(rawlazy_suite)
{
	RUN_TEST(raw_hit_after_another_texture);
	RUN_TEST(raw_preload_keeps_the_lists_pe);
	RUN_TEST(raw_close_drops_stale_lazy_bits);
	RUN_TEST(raw_next_draw_keeps_its_counts);
	RUN_TEST(raw_next_draw_keeps_its_matrix_indices);
	RUN_TEST(raw_next_draw_resets_its_generators);
	RUN_TEST(raw_late_bits_named);
	RUN_TEST(pkt_segment_two_records);
	RUN_TEST(pkt_entry_writes_owed_bits_first);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv)
{
	GREATEST_MAIN_BEGIN();
	RUN_SUITE(rawlazy_suite);
	GREATEST_MAIN_END();
}
