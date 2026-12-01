/*
 * Included by d3d8.c on the Wii: the menus' and the interface's native paths,
 * and the zone's packet runtime.
 */

/*
 * whether a native group's boxes would be read now: the current target is a
 * fading actor's scratch whose drawn rectangle is followed (fade_scissor's
 * wr_known). The palette skin's eligibility asks (palette-skin-design.md
 * section 7)
 */
int d3d8_native_needs_box(void)
{
	Obj *wt = g_fade_scissor ? wr_target() : NULL;

	return wt && wt->wr_known;
}

/*
 * (FFXI_UI_DEPTH, FFXI_UI_DIRECT) the address of vertex i's element r: the
 * bound stream's, or the...UP draw's memory; 0 when it cannot be read
 */
static uint32_t ui_vertex(const GfxDraw *d, int r, uint32_t i, uint32_t up_data,
			  uint32_t up_stride, uint32_t bytes)
{
	if (g_merge.on || !d->vs.el[r].used ||
	    type_size(d->vs.el[r].type) < bytes)
		return 0;
	uint32_t off = (uint32_t)d->u.offset[r];

	if (up_data)
		return up_data + i * up_stride + off;
	uint32_t st = d->vs.el[r].stream;
	Obj *b = obj(g_dev.cur.stream[st]);
	uint64_t at = (uint64_t)i * g_dev.cur.stride[st] + off;

	return b && b->mem && at + bytes <= b->size ? b->mem + (uint32_t)at : 0;
}

/*
 * A pre-transformed quad (four vertices, a strip or a fan of two triangles)
 * with a texture at stage 0: its corners' box in the game's pixels, its texture
 * coordinates' box, its first vertex's colour and stage 0's colour operation
 */
static int ui_quad(const GfxDraw *d, uint32_t prim, uint32_t count,
		   uint32_t first, uint32_t n, uint32_t up_data,
		   uint32_t up_stride, struct UiQuad *q)
{
	if (!d->vs.rhw || n != 4 || count != 2 || (prim != 5 && prim != 6) ||
	    !d->tex[0] || d->fs.prog)
		return 0;
	q->tex = d->tex[0];
	q->x0 = q->y0 = q->u0 = q->v0 = 1e30f,
	q->x1 = q->y1 = q->u1 = q->v1 = -1e30f;
	for (uint32_t i = 0; i < 4; ++i) {
		uint32_t p = ui_vertex(d, GFX_R_POSITION, first + i, up_data,
				       up_stride, 8);
		uint32_t t = ui_vertex(d, GFX_R_TEXCOORD0, first + i, up_data,
				       up_stride, 8);
		if (!p || !t)
			return 0;
		float x = u2f(rd32(p)), y = u2f(rd32(p + 4)), u = u2f(rd32(t)),
		      v = u2f(rd32(t + 4));
		q->x0 = x < q->x0 ? x : q->x0, q->x1 = x > q->x1 ? x : q->x1,
		q->y0 = y < q->y0 ? y : q->y0, q->y1 = y > q->y1 ? y : q->y1;
		q->u0 = u < q->u0 ? u : q->u0, q->u1 = u > q->u1 ? u : q->u1,
		q->v0 = v < q->v0 ? v : q->v0, q->v1 = v > q->v1 ? v : q->v1;
	}
	uint32_t c = ui_vertex(d, GFX_R_DIFFUSE, first, up_data, up_stride, 4);

	q->rgb = c ? rd32(c) & 0xFFFFFFu : 0xFFFFFFu;
	q->cop = d->fs.st[0].cop, q->ca1 = d->fs.st[0].ca1,
	q->ca2 = d->fs.st[0].ca2;
	return 1;
}

/*
 * the quad covers the whole of a surface of the game's w x h (half a pixel of
 * slack: the stretch starts at -0.5)
 */
static int ui_quad_covers(const struct UiQuad *q, const Obj *s)
{
	return s && q->x0 <= 0.5f && q->y0 <= 0.5f &&
	       q->x1 >= (float)s->width - 1.0f &&
	       q->y1 >= (float)s->height - 1.0f;
}

/*
 * the same picture as the back buffer's stretch: its texture, coordinates,
 * colour and stage 0's operation
 */
static int ui_quad_same(const struct UiQuad *a, const struct UiQuad *b)
{
	return a->tex && a->tex == b->tex && fabsf(a->u0 - b->u0) < 1e-4f &&
	       fabsf(a->u1 - b->u1) < 1e-4f && fabsf(a->v0 - b->v0) < 1e-4f &&
	       fabsf(a->v1 - b->v1) < 1e-4f && a->rgb == b->rgb &&
	       a->cop == b->cop && a->ca1 == b->ca1 && a->ca2 == b->ca2;
}

/*
 * FFXI_UI_DEPTH's guard: whether a draw into the menus' target could fail a
 * depth test (with Z on: a z other than 0, a 3D draw, a comparison other than
 * LESSEQUAL or ALWAYS) or uses the stencil (Z on or off), and the z that says
 * so
 */
static int ui_depth_used(const GfxDraw *d, uint32_t first, uint32_t n,
			 uint32_t up_data, uint32_t up_stride, float *z)
{
	const uint32_t *rs = g_dev.cur.rs;
	*z = 0.0f;
	if (rs[52]) /* STENCILENABLE, with or without Z */
		return *z = -1.0f, 1;
	if (!rs[7]) /* ZENABLE */
		return 0;
	if (!d->vs.rhw ||
	    (rs[23] != 4 && rs[23] != 8)) /* ZFUNC LESSEQUAL, ALWAYS */
		return *z = -1.0f, 1;
	for (uint32_t i = 0; i < n; ++i) {
		uint32_t p = ui_vertex(d, GFX_R_POSITION, first + i, up_data,
				       up_stride, 12);
		if (!p)
			return *z = -1.0f, 1;
		float v = u2f(rd32(p + 8));

		if (v != 0.0f)
			return *z = v, 1;
	}
	return 0;
}

/* a blend that reads the destination's alpha (DESTALPHA, INVDESTALPHA) */
static int ui_dest_alpha(const uint32_t *rs)
{
	return rs[27] &&
	       (rs[19] == 7 || rs[19] == 8 || rs[20] == 7 || rs[20] == 8);
}

/*
 * A draw into the menus whose pixels the composite dropped from their target,
 * and which change the back buffer. Over the world's quad their target's alpha
 * is 0, and the composite's alpha test drops a pixel whose alpha stays 0 there:
 * - one of alpha 0 that passes the draw's alpha test (off, or a comparison 0
 * passes); - any pixel, when the alpha is not written (COLORWRITEENABLE without
 * ALPHA) or the blend leaves it 0 over 0: a source factor ZERO or DESTCOLOR (0
 * for the alpha there), INVSRCALPHA, INVSRCCOLOR or BOTHINVSRCALPHA (0 at alpha
 * 1), the operation REVSUBTRACT or MIN (DESTALPHA has its own guard). Such a
 * pixel changes the back buffer unless no colour is written, or its blend gives
 * the destination: for any alpha a source factor ZERO with a destination ONE,
 * adding (or subtracting the source); for alpha 0 a source factor ZERO,
 * SRCALPHA, SRCALPHASAT or BOTHSRCALPHA with a destination ONE or INVSRCALPHA,
 * adding.
 */
static int ui_alpha0_shows(const uint32_t *rs)
{
	uint32_t mask = rs[168] & 0xFu;

	if (!(mask & 7u)) /* COLORWRITEENABLE: no colour written */
		return 0;
	int blend = rs[27] != 0;
	uint32_t src = rs[19], dst = rs[20], op = rs[171];

	if (blend &&
	    src == 12) /* BOTHSRCALPHA: the destination's INVSRCALPHA */
		dst = 6;
	if (blend &&
	    src == 13) /* BOTHINVSRCALPHA: the destination's SRCALPHA */
		dst = 5;
	if (blend && src == 1 && dst == 2 &&
	    (op == 1 || op == 0 ||
	     op == 3)) /* the destination, whatever the alpha */
		return 0;
	if (!(mask & 8u) ||
	    (blend && (src == 1 || src == 9 || src == 4 || src == 6 ||
		       src == 13 || op == 3 || op == 4)))
		return 1; /* their alpha stays 0 over 0 */
	if (rs[15]) { /* ALPHATESTENABLE: ALPHAFUNC, ALPHAREF */
		uint32_t f = rs[25], ref = rs[24] & 255u;

		if (!(f == 8 || f == 4 || (f == 7 && !ref) ||
		      (f == 3 && !ref) || (f == 2 && ref) || (f == 6 && ref)))
			return 0;
	}
	if (!blend)
		return 1;
	return !((src == 5 || src == 11 || src == 12) &&
		 (dst == 2 || dst == 6) && (op == 1 || op == 0));
}

/*
 * the composite: the menus' texture copied as it is (stage 0 SELECTARG1
 * TEXTURE, no blend), alpha test GREATER 0 (or GREATEREQUAL 1, NOTEQUAL 0),
 * over the whole back buffer
 */
static int ui_composite_plain(const GfxDraw *d, const struct UiQuad *q,
			      const uint32_t *rs)
{
	uint32_t f = rs[25], ref = rs[24] & 255u;

	return q && !rs[27] && rs[15] &&
	       ((f == 5 && !ref) || (f == 7 && ref == 1) || (f == 6 && !ref)) &&
	       q->cop == 2 && (q->ca1 & 0xFu) == 2 && d->fs.st[0].aop == 2 &&
	       (d->fs.st[0].aa1 & 0xFu) == 2 &&
	       ui_quad_covers(q, obj(g_dev.backbuffer));
}

/*
 * whether texture stage i's colour or alpha operation reads the stage's texture
 * (D3DTA_TEXTURE among the arguments its operation uses, or an operation that
 * reads it itself); with a pixel shader, any bound texture
 */
static int ui_stage_reads_texture(const GfxDraw *d, int i)
{
	if (d->fs.prog)
		return 1;
	if (i >= d->fs.nstages)
		return 0;
	const GfxStage *st = &d->fs.st[i];
	const uint8_t ops[2][4] = { { st->cop, st->ca0, st->ca1, st->ca2 },
				    { st->aop, st->aa0, st->aa1, st->aa2 } };
	for (int k = 0; k < 2; ++k) {
		uint8_t op = ops[k][0], a0 = ops[k][1] & 0xFu,
			a1 = ops[k][2] & 0xFu, a2 = ops[k][3] & 0xFu;
		if (op <= 1) /* DISABLE */
			continue;
		if (op == 13 || op == 15 || op == 17 || op == 22 ||
		    /* BLENDTEXTUREALPHA(PM), PREMODULATE, BUMPENVMAP* */
		    op == 23)
			return 1;
		if (op == 2 ? a1 == 2 :
		    op == 3 ? a2 == 2 :
			      (a1 == 2 || a2 == 2 ||
			       ((op == 25 || op == 26) && a0 == 2)))
			return 1;
	}
	return 0;
}

/*
 * FFXI_UI_DEPTH's and FFXI_UI_DIRECT's look at a draw (before its streams): 0
 * not to draw it
 */
static int ui_draw(GfxDraw *d, uint32_t prim, uint32_t count, uint32_t first,
		   uint32_t n, uint32_t up_data, uint32_t up_stride)
{
	const uint32_t *rs = g_dev.cur.rs;
	Obj *rt = obj(g_dev.rt);
	int into_ui = rt && surface_scaled(rt),
	    aliased = g_ui_alias && g_dev.rt == g_ui_alias_rt;
	float z;
	/*
	 * (bound without its depth: FFXI_UI_DEPTH, or drawn into the back
	 * buffer, which has none for them)
	 */
	if (into_ui && (ui_depth_off() || aliased) && (rs[7] || rs[52]) &&
	    ui_depth_used(d, first, n, up_data, up_stride, &z))
		ui_depth_guard(z < 0.0f ? "a draw that tests depth, with z" :
					  "a draw at z",
			       z);
	if (!ui_direct() &&
	    /*
	     * (a frame that began straight ends so: its composite is not drawn)
	     */
	    !g_ui_frame_direct)
		return 1;
	/*
	 * this frame's menus: drawn into the back buffer, or (a guard holding
	 * them) into their own target, where the guards look on, each trip
	 * holding them there 120 frames more
	 */
	int menus = aliased || (into_ui && g_ui_frame_guarded),
	    into_bb = g_dev.rt == g_dev.backbuffer;
	int after = into_bb && (g_ui_frame_direct || g_ui_frame_guarded);
	struct UiQuad q;
	int quad = ui_quad(d, prim, count, first, n, up_data, up_stride, &q);
	/*
	 * its texture sampled: the composite, or something the menus' texture
	 * has no picture for. A stage counts when it reads its texture: FFXI's
	 * fade (f_1000a700, straight after the composite) leaves the menus'
	 * texture bound at stage 0 and reads only the diffuse colour
	 */
	int samples = 0, at0 = 0;

	if (g_ui_tex && (g_ui_stale || g_ui_frame_guarded))
		for (int i = 0; i < 8; ++i)
			if (d->tex[i] && g_dev.cur.tex[i] == g_ui_tex &&
			    ui_stage_reads_texture(d, i))
				samples = 1, at0 |= i == 0;
	if (samples) {
		/*
		 * the composite's shape, a quad of their texture over the whole
		 * back buffer after them: only that is not drawn while they are
		 * in the back buffer (anything else that samples them is drawn,
		 * and trips a guard)
		 */
		if (after && at0 && quad &&
		    ui_quad_covers(&q, obj(g_dev.backbuffer))) {
			if (!ui_composite_plain(d, &q, rs))
				ui_guard(
					D3D8_UI_GUARD_COMPOSITE,
					"their composite is not a plain alpha-tested copy (not drawn)");
			/* (straight: the back buffer has them) */
			if (g_ui_stale) {
				g_uic.composites_skipped++;
				Obj *t0 = obj(g_ui_tex);

				if (t0 && ui_box_shape(t0->width, t0->height))
					g_ui_composited = 1;
				return 0;
			}
		} else
			ui_guard(
				D3D8_UI_GUARD_SAMPLE,
				"their target's texture sampled other than by the composite");
	}
	if ((menus || after) && ui_dest_alpha(rs))
		ui_guard(
			D3D8_UI_GUARD_DESTALPHA,
			"a DESTALPHA or INVDESTALPHA blend into them or after them");
	if (into_bb) {
		/*
		 * the back buffer's picture: its last full-screen quad of a
		 * render target's texture, else none
		 */
		Obj *t0 = obj(g_dev.cur.tex[0]);
		int stretch = quad && t0 && t0->kind == O_TEXTURE &&
			      (t0->usage & USAGE_RENDERTARGET) && !t0->pw &&
			      ui_quad_covers(&q, rt);
		if (stretch)
			g_bb_stretch = q;
		else
			g_bb_stretch.tex = NULL;
		return 1;
	}
	if (!menus) {
		uint32_t cf, cl;

		/*
		 * (the stretch's texture drawn into again: not the back
		 * buffer's picture now)
		 */
		if (rt && g_bb_stretch.tex &&
		    surface_gpu(rt, &cf, &cl) == g_bb_stretch.tex)
			g_bb_stretch.tex = NULL;
		return 1;
	}
	if (++g_ui_push_draws == 1 && quad && !rs[7] &&
	    ui_quad_covers(&q, rt)) {
		/*
		 * the menus' first quad: the world's picture under them, which
		 * the back buffer holds already
		 */
		Obj *t0 = obj(g_dev.cur.tex[0]);

		if (t0 && t0->kind == O_TEXTURE &&
		    (t0->usage & USAGE_RENDERTARGET)) {
			int same = ui_quad_same(&g_bb_stretch, &q);

			g_bb_stretch.tex = NULL;
			if (!same)
				ui_guard(
					D3D8_UI_GUARD_QUAD,
					"their first quad is not the back buffer's picture (not drawn)");
			if (!aliased) /* (into their own target) */
				return 1;
			/*
			 * not drawn either when it is not the back buffer's
			 * picture: the composite dropped it (alpha 0) and
			 * showed the back buffer there, whatever it held; it
			 * differs only under translucent menus
			 */
			if (ui_direct() == 1) {
				g_uic.quads_skipped++;
				return 0;
			}
			g_uic.quads_drawn++;
			return 1;
		}
	}
	g_bb_stretch.tex = NULL;
	if (ui_alpha0_shows(rs)) {
		/*
		 * (diagnostic: the states that trip it, the first 8 distinct
		 * ones)
		 */
		static uint32_t seen_keys[8];
		static unsigned int nseen;
		uint32_t key = (rs[27] ? 1u : 0u) | (rs[19] & 31u) << 1 |
			       (rs[20] & 31u) << 6 | (rs[171] & 7u) << 11 |
			       (rs[168] & 15u) << 14 |
			       (rs[15] ? 1u : 0u) << 18 | (rs[25] & 15u) << 19 |
			       (rs[24] & 255u) << 23;

		unsigned int k = 0;

		while (k < nseen && seen_keys[k] != key)
			++k;
		if (k == nseen && nseen < 8) {
			seen_keys[nseen++] = key;
			rt_log("[recomp] d3d8: menus' alpha-0 trip: blend %u src %u dst %u op %u writemask %x atest %u func %u ref %u; prim %u count %u; stage0 cop %u ca1 %u ca2 %u aop %u aa1 %u aa2 %u, tex %d",
			       rs[27] ? 1u : 0u, rs[19], rs[20], rs[171],
			       rs[168] & 15u, rs[15] ? 1u : 0u, rs[25],
			       rs[24] & 255u, prim, count, d->fs.st[0].cop,
			       d->fs.st[0].ca1 & 15u, d->fs.st[0].ca2 & 15u,
			       d->fs.st[0].aop, d->fs.st[0].aa1 & 15u,
			       d->fs.st[0].aa2 & 15u, d->tex[0] ? 1 : 0);
		}
		static unsigned int nrect;

		if (nrect < 24 && count <= 8) {
			float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;

			for (uint32_t i = 0;
			     i < prim_vertices(prim, count) && i < 16; ++i) {
				uint32_t p = ui_vertex(d, GFX_R_POSITION,
						       first + i, up_data,
						       up_stride, 12);
				if (!p)
					break;
				float x = u2f(rd32(p)), y = u2f(rd32(p + 4));

				x0 = x < x0 ? x : x0, y0 = y < y0 ? y : y0,
				x1 = x > x1 ? x : x1, y1 = y > y1 ? y : y1;
			}
			++nrect;
			rt_log("[recomp] d3d8: menus' alpha-0 trip %u at frame %u: rect %.0f,%.0f - %.0f,%.0f (op %u)",
			       nrect, g_uic.frames, x0, y0, x1, y1, rs[171]);
		}
		/*
		 * FFXI_UI_REVSUB=1 (experiment): a REVSUBTRACT SRCALPHA/ONE
		 * draw let through (darkens the world under it where the old
		 * composite dropped it)
		 */
		static int revsub = -1;

		if (revsub < 0)
			revsub = getenv("FFXI_UI_REVSUB") &&
				 getenv("FFXI_UI_REVSUB")[0] == '1';
		if (!(revsub && rs[27] && rs[171] == 3 && rs[19] == 5 &&
		      rs[20] == 2))
			ui_guard(
				D3D8_UI_GUARD_ALPHA0,
				"a draw of theirs whose alpha-0 pixels would show");
	}
	return 1;
}

/*
 * the game's draws and their vertices so far (host/levers.inc's windows:
 * d3d8_draw_counts)
 */
static uint64_t g_count_draws, g_count_verts;
static uint64_t g_count_acc_draws, g_count_acc_verts;
static inline void count_flush(void)
{
	g_count_draws += g_count_acc_draws;
	g_count_verts += g_count_acc_verts;
	g_count_acc_draws = g_count_acc_verts = 0;
}

void d3d8_draw_counts(uint64_t *draws, uint64_t *verts)
{
	count_flush();
	*draws = g_count_draws, *verts = g_count_verts;
}

/*
 * d3d8_host_draw's first lines: the draw classed a zone draw as
 * world_draw_begin classes one from its range, timed as one; no guest stack to
 * read a site from (g_cap_esp 0, the site d3d8_set_host_site's)
 */
static void host_draw_enter(void)
{
	g_cap_esp = 0;
	g_draw_zone = g_world_range[0][0] ? 1 : 0;
	if (g_world_timing && g_draw_zone != g_world_timing)
		gfx_world_time(0), g_world_timing = 0;
	if (g_draw_zone && g_world_time_on && !g_world_timing)
		gfx_world_time(g_draw_zone), g_world_timing = g_draw_zone;
}

enum {
	NUI_BASE_WORDS = 12 + 10 + 1
}; /* (nui_base_id's: the render states, stage 0's, the depth's binding) */
/*
 * --- the interface drawn natively into GX: d3d8.c's side of the crossings
 * -----------------------------------------------------------------------------
 * The native writers (host/uipkt.c's GX instance, FFXI_GX_NATIVE_UI=1) keep the
 * fields they set in their own struct NuiShadow and draw into GX through
 * gx_native.h; this file is crossed at a period's start (the fields loaded from
 * State once), at a segment's open (its books and targets, as the first draw's
 * draw_packet makes them), a texture change, a recipe's making and at the end:
 * any entry of this file's from elsewhere (the thunks' pre-hook and every host
 * draw: zq_entry_hook; every setter: target_q; a state's save, load or hold;
 * d3d8_ui_snap) settles the owed fields into State as the setters would have
 * stored them and closes the segment (nui_close). g_nui_live is 0 unless the
 * switch is on: the hooks' load and branch, nothing else, with it off.
 */
#if defined(NUI_BUILT)
static int zd_last_ref(uint32_t p);
static struct NuiShadow *g_nui_shp; /* the writers' fields (gx_nui.c's) */
/*
 * g_state_touch while a period or segment is open: the first store or host draw
 * from elsewhere settles and closes it
 */
static void nui_touch(void)
{
	nui_close();
}
static struct {
	int open;
	struct D3d8NuiSeg seg;
	uint32_t quads, alpha0,
		/* the segment's books (d3d8_nui_books), added at its close */
		destalpha;
	/*
	 * the inherited state's identities: what a recipe depends on besides
	 * the writers' fields, interned
	 */
	struct NuiBase {
		uint32_t id;
		uint32_t v[NUI_BASE_WORDS];
	} *base;
	uint32_t nbase, base_next, last_base;
	struct D3d8NuiStatsDc st;
} g_nuid;

/*
 * a field's value into State as the native setter for it stores it (d3d8_ui_rs,
 * _tss, _tex, _vs)
 */
static void nui_settle_field(State *s, unsigned int f, uint32_t v)
{
	static const uint8_t rsi[5] = { 19, 20, 24, 27, 171 },
			     tssi[5] = { 1, 13, 14, 16, 17 };
	if (f <= NUI_RS171)
		st_rs(s, rsi[f],
		      /*
		       * (the incremental key's fields: g_ub_sgen not moved, as
		       * d3d8_ui_rs)
		       */
		      v);
	else if (f <= NUI_MIN)
		st_tss(s, 0, tssi[f - NUI_COP0], v);
	else if (f == NUI_TEX0)
		st_texture(s, 0, v);
	/*
	 * (a declared shader's: d3d8_host_vs's loads; no interface quad has
	 * one)
	 */
	else if (vs_of(v))
		d3d8_host_vs(v);
	else
		s->vs = v;
}

/*
 * the owed fields into State, the segment's books, GX's state unknown above the
 * platform's shadows
 */
static __attribute__((cold, noinline)) void nui_close(void)
{
#if defined(XI_HITCLOCK_PROBES)
	/*
	 * (inside another hit, a native quad's fallback among them: not
	 * sampled, not kept)
	 */
	const int mine = wl_hitclock_hot.live == 0;
#endif
	HC_HIT_BEGIN(WL_HC_KIND_UIOUT);
	g_nui_live = 0;
	if (g_state_touch == nui_touch)
		g_state_touch = NULL;
	struct NuiShadow *sh = g_nui_shp;

	if (sh && sh->owed) {
		State *s = &g_dev.cur;

		for (unsigned int f = 0; f < NUI_FIELDS; ++f)
			if (sh->owed & (1u << f)) {
#if defined(NUI_MUTATE)
				extern int nui_mut_get(void);
				if (f == NUI_RS19 && nui_mut_get() == 1)
					/*
					 * (nui-test's mutation 1: a field not
					 * settled)
					 */
					continue;
#endif
				nui_settle_field(s, f, sh->v[f]),
					g_nuid.st.settled_fields++;
			}
		g_nuid.st.settles++;
	}
	if (sh)
		sh->owed = 0, sh->live = 0;
	if (g_nuid.open) {
		/* (gx_nui.c's books given here first: d3d8_nui_books) */
		nui_closed();
		g_nuid.open = 0;
		const uint32_t q = g_nuid.quads;

		if (q) {
			/*
			 * (the draws' books as the per-quad path keeps them:
			 * the game's draws and vertices, the census's serial,
			 * the menus' push count, the back buffer's stretch, the
			 * guards a quad of theirs trips)
			 */
			g_count_draws += q, g_count_verts += 4ull * q;
			g_z3c_serial++;
			if (g_nuid.seg.look && g_nuid.seg.menus)
				g_ui_push_draws += q;
			if (g_nuid.seg.look &&
			    (g_nuid.seg.menus || g_nuid.seg.into_bb))
				g_bb_stretch.tex = NULL;
			if (g_nuid.alpha0)
				ui_guard(
					D3D8_UI_GUARD_ALPHA0,
					"a draw of theirs whose alpha-0 pixels would show"),
					g_uic.guards[D3D8_UI_GUARD_ALPHA0] +=
					g_nuid.alpha0 - 1u;
			if (g_nuid.destalpha)
				ui_guard(
					D3D8_UI_GUARD_DESTALPHA,
					"a DESTALPHA or INVDESTALPHA blend into them or after them"),
					g_uic.guards[D3D8_UI_GUARD_DESTALPHA] +=
					g_nuid.destalpha - 1u;
		}
		g_nuid.quads = g_nuid.alpha0 = g_nuid.destalpha = 0;
		/*
		 * (the back end's and the device's beliefs of what GX holds:
		 * sent again at their next draw)
		 */
		gfx_gx_nui_leave();
	}
#if defined(XI_HITCLOCK_PROBES)
	if (mine)
		HC_DRAWN();
#endif
	HC_HIT_END(WL_HC_KIND_UIOUT);
}
void d3d8_nui_link(struct NuiShadow *sh)
{
	g_nui_shp = sh;
}

/*
 * the thunks' pre-hook once the switch was on: the native interface's period
 * closed first, then the packet runtime's exit hook
 */
static void nui_pre_hook(void)
{
	if (g_nui_live)
		nui_close();
	zq_entry_hook();
}
static const ShimDef D3D8[]; /* (the thunks' table, below) */
/* (zonegx's pre-hook once armed: it closes the interface's period too) */
static void (*g_zgx_pre)(void);
void d3d8_nui_arm(void)
{
	static int armed;

	if (!armed)
		armed = 1,
		thunk_register_pre(D3D8, g_zgx_pre ? g_zgx_pre : nui_pre_hook);
}
void d3d8_nui_close(void)
{
	if (g_nui_live)
		nui_close();
}

/*
 * a period's start: the writers' fields as State holds them; the packet
 * runtime's segment closed (the native setters' ui_target)
 */
int d3d8_nui_load(struct NuiShadow *sh)
{
	zq_entry_hook();
	if (g_state_touch && g_state_touch != nui_touch)
		/*
		 * (gxworld's dry check holds the touch: the writers' stores
		 * made as ever)
		 */
		return 0;
	const State *s = &g_dev.cur;

	sh->v[NUI_RS19] = s->rs[19], sh->v[NUI_RS20] = s->rs[20],
	sh->v[NUI_RS24] = s->rs[24], sh->v[NUI_RS27] = s->rs[27];
	sh->v[NUI_RS171] = s->rs[171], sh->v[NUI_COP0] = s->tss[0][1],
	sh->v[NUI_ADDRU] = s->tss[0][13];
	sh->v[NUI_ADDRV] = s->tss[0][14], sh->v[NUI_MAG] = s->tss[0][16],
	sh->v[NUI_MIN] = s->tss[0][17];
	sh->v[NUI_TEX0] = s->tex[0];
	sh->v[NUI_VS] = s->vs;
	sh->owed = 0;
	sh->live = 1;
	g_nui_live = 1;
	g_state_touch = nui_touch;
	return 1;
}

int d3d8_nui_tex_last_ref(void)
{
	return g_dev.cur.tex[0] && zd_last_ref(g_dev.cur.tex[0]);
}

/* the owed fields settled now (the period goes on: the fields stay loaded) */
static void nui_settle_now(void)
{
	struct NuiShadow *sh = g_nui_shp;

	if (!sh || !sh->owed)
		return;
	State *s = &g_dev.cur;

	for (unsigned int f = 0; f < NUI_FIELDS; ++f)
		if (sh->owed & (1u << f))
			nui_settle_field(s, f, sh->v[f]),
				g_nuid.st.settled_fields++;
	sh->owed = 0;
	g_nuid.st.settles++;
}

/*
 * the inherited state's identity: what a recipe of a one-stage pre-transformed
 * draw reads of State besides the writers' fields (build_draw's keys for it,
 * gfx_gx.c's set_stages, set_raster and set_lighting, the device's combine and
 * raster, d3d8.c's guards): the depth (ZENABLE, ZWRITEENABLE, ZFUNC, the
 * stencil's enable), the fill and shade modes, the alpha test's function,
 * SPECULARENABLE, CULLMODE, TEXTUREFACTOR (REG2's preload in every program),
 * COLORWRITEENABLE; stage 0's arguments, its alpha operation and arguments, its
 * result, its coordinates' index and transform flags; whether a depth surface
 * is bound and given the back end. Stage 1's COLOROP is DISABLE (a segment's
 * open refuses another), so no other stage is read; the vertex fog, the lights,
 * the material, the fog's values and colour, ZBIAS (the view's: the open's) and
 * the viewport are not a recipe's
 */
static const uint8_t k_nui_base_rs[] = { 7,  8,	 9,  14, 15, 22,
					 23, 25, 29, 52, 60, 168 };
static const uint8_t k_nui_base_tss0[] = { 2, 3, 4, 5, 6, 11, 24, 26, 27, 28 };
static uint32_t nui_base_id(int z)
{
	if (!g_nuid.base)
		g_nuid.base = (struct NuiBase *)calloc(8, sizeof(*g_nuid.base));
	if (!g_nuid.base)
		return 0;
	static struct NuiBase cur;
	const State *s = &g_dev.cur;

	unsigned int n = 0;

	for (unsigned int i = 0; i < sizeof(k_nui_base_rs); ++i)
		cur.v[n++] = s->rs[k_nui_base_rs[i]];
	for (unsigned int i = 0; i < sizeof(k_nui_base_tss0); ++i)
		cur.v[n++] = s->tss[0][k_nui_base_tss0[i]];
	cur.v[n++] = (uint32_t)z | (g_dev.ds ? 2u : 0u);
	if (g_nuid.last_base < g_nuid.nbase &&
	    !memcmp(g_nuid.base[g_nuid.last_base].v, cur.v, sizeof(cur.v)))
		return g_nuid.base[g_nuid.last_base].id;
	for (uint32_t i = 0; i < g_nuid.nbase; ++i)
		if (!memcmp(g_nuid.base[i].v, cur.v, sizeof(cur.v)))
			return g_nuid.last_base = i, g_nuid.base[i].id;
	const uint32_t i = g_nuid.nbase < 8 ? g_nuid.nbase++ :
					      (g_nuid.base_next++ & 7u);
	cur.id = ++g_nuid.st.base_new;
	g_nuid.base[i] = cur;
	g_nuid.last_base = i;
	return cur.id;
}

/*
 * A segment's open, at its first native quad: everything the per-quad path
 * reads that the segment's quads share is looked at once here, and what a draw
 * does before its own vertices is done once: the batch owed drawn, the world's
 * flush, the stream put back, the targets applied, the menus' look, the probes'
 * marks, the back end's and the device's view. 0: refused (today's way)
 */
int d3d8_nui_open(struct D3d8NuiSeg *seg)
{
	const State *s = &g_dev.cur;
	const uint32_t *rs = s->rs;
	Obj *rt = obj(g_dev.rt);
	Obj *rtt = rt && rt->container ? obj(rt->container) : NULL;

	if (!rt || s->ps || rs[8] != 3 || rs[52] || g_cap || gpu_sites() ||
	    g_gpu_skip || g_probe_sky || g_dev.rec || g_drawkinds ||
	    g_call_trace || g_up_trace || g_ui_trace ||
	    (g_state_touch && g_state_touch != nui_touch) ||
	    user32_ui_squeeze(g_dev.hwnd) < 1.0f ||
	    user32_ui_squeeze_y(g_dev.hwnd) < 1.0f || wr_target() ||
	    (rtt && rtt->shrunk) || (g_scene.draws && !g_scene.done) ||
	    s->tss[1][1] != 1)
		return g_nuid.st.refused++, 0;
	/*
	 * the menus' look (ui_draw's, for a quad with no render target's
	 * texture: the native way takes none)
	 */
	const int into_ui = rtt && rtt->pw && !rtt->shrunk,
		  aliased = g_ui_alias &&
			    g_dev.rt == g_ui_alias_rt; /* (surface_scaled's) */
	memset(seg, 0, sizeof(*seg));
	seg->zwatch = into_ui && (ui_depth_off() || aliased) && rs[7];
	if (seg->zwatch && rs[23] != 4 && rs[23] != 8)
		return g_nuid.st.refused++,
		       /* (the depth guard trips at every quad: today's way) */
		       0;
	seg->look = ui_direct() || g_ui_frame_direct;
	const int into_bb = g_dev.rt == g_dev.backbuffer;

	seg->into_bb = (uint8_t)into_bb;
	seg->menus = aliased || (into_ui && g_ui_frame_guarded);
	const int after = into_bb && (g_ui_frame_direct || g_ui_frame_guarded);

	seg->dest_guard = seg->look && (seg->menus || after);
	seg->alpha0_guard = seg->look && !into_bb && seg->menus;
	if (seg->look && !into_bb && !seg->menus) {
		uint32_t cf, cl;

		/* (the stretch's texture drawn into again) */
		if (g_bb_stretch.tex &&
		    surface_gpu(rt, &cf, &cl) == g_bb_stretch.tex)
			g_bb_stretch.tex = NULL;
	}
	seg->inset = rtt && rtt->pw && !rtt->shrunk;
	/* the draw's steps before its vertices, once */
	UI_FLUSH(
		D3D8_UB_DRAW); /* (the batch owed: drawn first, in its order) */
	WORLD_FLUSH();
	bind(&g_dev.cur.stream[0], 0); /* (draw_up's after its draw) */
	g_dev.cur.stride[0] = 0;
	/* (edge_note_draw: a draw not scissored in from its edges) */
	if (rtt && rtt->edge0)
		rtt->edge0 = 0;
	if (g_probe_wrapped && rtt)
		rtt->unread = 1;
	apply_targets();
	seg->base_id = nui_base_id(g_targets.z != NULL);
	if (!seg->base_id)
		return g_nuid.st.refused++, 0;
	for (int i = 0; i < 4; ++i)
		seg->u_vp[i] = (float)s->vp[i];
	memcpy(seg->vp, s->vp, sizeof(seg->vp));
	scale_to_target(seg->vp, NULL, 0);
	/*
	 * (build_draw's: given the device by the view as set_raster gives it)
	 */
	seg->zbias = (int32_t)rs[47];
	g_nuid.seg = *seg;
	g_nuid.open = 1, g_nuid.quads = g_nuid.alpha0 = g_nuid.destalpha = 0;
	g_nui_live = 1;
	g_state_touch = nui_touch;
	g_nuid.st.segments++;
	return 1;
}

/* the segment's books (its quads, the guards' trips), added at its close */
void d3d8_nui_books(uint32_t quads, uint32_t alpha0, uint32_t destalpha)
{
	g_nuid.quads += quads, g_nuid.alpha0 += alpha0,
		g_nuid.destalpha += destalpha;
}

/*
 * stage 0's texture as a draw takes it (texture_for_draw: uploaded where
 * dirty), the ones ub_quad and the native way refuse refused
 */
int d3d8_nui_texture(uint32_t iface, struct D3d8NuiTex *out)
{
	memset(out, 0, sizeof(*out));
	if (!iface)
		return 1; /* (none) */
	Obj *t = obj(iface);

	if (!t || t->kind != O_TEXTURE || !t->gpu ||
	    (t->usage & USAGE_RENDERTARGET) || t->width > 1024 || t->repl ||
	    (t->dirty && (g_npack || g_source)))
		return 0;
	int kind = 0;
	GfxTex *g = texture_for_draw(iface, &kind);

	if (!g || t->repl || kind != 1)
		/*
		 * (an upload that found it a pack's replacement: today's way)
		 */
		return 0;
	out->gpu = g, out->width = t->width, out->height = t->height;
	out->tall = t->height > 1024;
	return 1;
}

/*
 * inset_quad's (the menus' target drawn larger, point-sampled: u and v a 64th
 * of a texel in), its magnification the writers'
 */
uint32_t d3d8_nui_inset(uint32_t data, uint32_t width, uint32_t height)
{
	if (!width || !height)
		return data;
	float ex = (1.0f / 64.0f) / (float)width,
	      ey = (1.0f / 64.0f) / (float)height;
	float x[4], y[4], u[4], v[4];

	for (int i = 0; i < 4; ++i) {
		x[i] = u2f(rd32(data + 28u * (uint32_t)i));
		y[i] = u2f(rd32(data + 28u * (uint32_t)i + 4));
		u[i] = u2f(rd32(data + 28u * (uint32_t)i + 20));
		v[i] = u2f(rd32(data + 28u * (uint32_t)i + 24));
	}
	if (fabsf(y[0] - y[1]) > 0.01f || fabsf(y[2] - y[3]) > 0.01f ||
	    fabsf(x[0] - x[2]) > 0.01f || fabsf(x[1] - x[3]) > 0.01f ||
	    fabsf(v[0] - v[1]) > 1e-6f || fabsf(u[0] - u[2]) > 1e-6f)
		return data;
	static uint32_t buf;

	if (!buf)
		buf = gheap_alloc(4 * 28, 1);
	memcpy(GUEST_PTR(buf), GUEST_PTR(data), 4 * 28);
	float uc = (u[0] + u[1]) * 0.5f, vc = (v[0] + v[2]) * 0.5f;

	for (int i = 0; i < 4; ++i) {
		wr32(buf + 28u * (uint32_t)i + 20,
		     f2u(u[i] + (u[i] < uc ? ex :
				 u[i] > uc ? -ex :
					     0.0f)));
		wr32(buf + 28u * (uint32_t)i + 24,
		     f2u(v[i] + (v[i] < vc ? ey :
				 v[i] > vc ? -ey :
					     0.0f)));
	}
	g_nuid.st.inset++;
	return buf;
}

/*
 * ui_dest_alpha's and ui_alpha0_shows' predicates, the same lines (copies: the
 * native way's calls of those would move their inlining into ui_draw;
 * nui-test's pictures and the dry check follow the two)
 */
static __attribute__((noipa)) int nui_dest_alpha(
	const uint32_t *rs) /* (noipa: not folded into ui_dest_alpha by ICF) */
{
	return rs[27] &&
	       (rs[19] == 7 || rs[19] == 8 || rs[20] == 7 || rs[20] == 8);
}
/* (noipa: not folded into ui_alpha0_shows by ICF) */
static __attribute__((noipa)) int nui_alpha0_shows(const uint32_t *rs)
{
	uint32_t mask = rs[168] & 0xFu;

	if (!(mask & 7u))
		return 0;
	int blend = rs[27] != 0;
	uint32_t src = rs[19], dst = rs[20], op = rs[171];

	if (blend && src == 12)
		dst = 6;
	if (blend && src == 13)
		dst = 5;
	if (blend && src == 1 && dst == 2 && (op == 1 || op == 0 || op == 3))
		return 0;
	if (!(mask & 8u) ||
	    (blend && (src == 1 || src == 9 || src == 4 || src == 6 ||
		       src == 13 || op == 3 || op == 4)))
		return 1;
	if (rs[15]) {
		uint32_t f = rs[25], ref = rs[24] & 255u;

		if (!(f == 8 || f == 4 || (f == 7 && !ref) ||
		      (f == 3 && !ref) || (f == 2 && ref) || (f == 6 && ref)))
			return 0;
	}
	if (!blend)
		return 1;
	return !((src == 5 || src == 11 || src == 12) &&
		 (dst == 2 || dst == 6) && (op == 1 || op == 0));
}

/*
 * A recipe: the owed fields settled, the draw built from State as draw_packet
 * builds it, the back end and the device asked for the material's GX
 * configuration (gfx_gx.c gfx_gx_nui_recipe); the menus' guards this state
 * trips. 0: made
 */
unsigned int d3d8_nui_recipe(int half, struct D3d8NuiFlags *f, void *out)
{
	nui_settle_now();
	/* (no batch pending in a segment: its open drew the one owed) */
	GfxDraw *d = &g_draw;

	if (!build_draw(d))
		return 100;
	if (!d->vs.rhw || d->vs.prog || d->fs.prog || d->fs.nstages > 1 ||
	    (d->fs.nstages && d->tex[0] && d->fs.st[0].tex != 1))
		return 101;
	const uint32_t *rs = g_dev.cur.rs;

	f->destalpha = nui_dest_alpha(rs) != 0;
	f->alpha0 = nui_alpha0_shows(rs) != 0;
	if (f->alpha0) {
		/* (FFXI_UI_REVSUB, ui_draw's experiment, read as there) */
		static int revsub = -1;

		if (revsub < 0)
			revsub = getenv("FFXI_UI_REVSUB") &&
				 getenv("FFXI_UI_REVSUB")[0] == '1';
		f->alpha0_guard = !(revsub && rs[27] && rs[171] == 3 &&
				    rs[19] == 5 && rs[20] == 2);
		f->alpha0_key = (rs[27] ? 1u : 0u) | (rs[19] & 31u) << 1 |
				(rs[20] & 31u) << 6 | (rs[171] & 7u) << 11 |
				(rs[168] & 15u) << 14 |
				(rs[15] ? 1u : 0u) << 18 |
				(rs[25] & 15u) << 19 | (rs[24] & 255u) << 23;
	}
	d->prim = 5, d->count = 2;
	return gfx_gx_nui_recipe(d, half, out);
}

/*
 * a quad today's way: the owed fields settled, the segment closed, d3d8_ui_draw
 */
void d3d8_nui_fallback(uint32_t data)
{
	nui_close();
	d3d8_ui_draw(data);
}

void d3d8_nui_stats(struct D3d8NuiStatsDc *out)
{
	*out = g_nuid.st;
}
#endif

/*
 * --- bit 1, the hoist: a zone submesh draw whose Z4 record is known, drawn
 * before d3d8_host_draw ------------------------
 */
enum {
	/*
	 * a diagnostic, inside a probe's call, a state block being recorded:
	 * the whole path
	 */
	Z4H_GATE,
	Z4H_SHAPE, /* not a static zone buffer's FVF 0x152 strip or list */
	/* a fade's write rectangle, a shrunk or edge-noted target */
	Z4H_TARGET,
	Z4H_ZERO, /* a world-view of zeros */
	Z4H_NOZONE, /* no Z1 entry for it */
	Z4H_STAGES, /* more than four stages */
	Z4H_NOKEY, /* no record bound to its S-key (the whole path binds it) */
	Z4H_TEXTURE, /* the textures' signature moved since the binding */
	Z4H_SHADOW, /* the game's own shadow, hidden */
	Z4H_SCENE, /* the scene not in its steady state */
	/* the back end refused (the light set, the colour range, a texture) */
	Z4H_DEVICE,
	Z4H_DRY, /* a dry check's draw: the whole path, compared */
	/*
	 * the menus' modes: a draw ui_draw could do more for than forget the
	 * back buffer's stretch (z4h_menus_ok)
	 */
	Z4H_MENUS,
	/*
	 * no model record for the draw's model, or the submesh past its count:
	 * the whole path
	 */
	Z4H_NOMODEL,
	/*
	 * no way of the submesh holds this tag (first sight, or V, the read set
	 * or a handle moved): the whole path binds
	 */
	Z4H_NOWAY,
	/*
	 * the way's record was given up since (an eviction, a replace, its Z1
	 * entry dropped, a switch)
	 */
	Z4H_STALE,
	/*
	 * a stage's texture is another object, written, or sampled another way
	 * since the way was bound
	 */
	Z4H_TEXGEN,
	Z4H_WHY_COUNT
};
static const char *const Z4H_WHY[Z4H_WHY_COUNT] = { "gate",
						    "shape",
						    "target",
						    "zero world",
						    "no zone entry",
						    "stages",
						    "no S-key binding",
						    "texture signature",
						    "game shadow",
						    "scene",
						    "back end refused",
						    "dry check",
						    "menus",
						    "no model record",
						    "no way bound",
						    "record given up",
						    "texture generation" };

struct Z4hSnap;
static struct ZpTab
	g_zptab; /* the back end's records' handles: never freed (gfx_zpkt.h) */
static struct {
	const struct D3d8Z4Fns *fn;
	int on, timed;
	uint32_t dry_every, dry_tick;
	struct D3d8Z4Pend pend;
	int pend_valid;
	struct {
		int valid;
		const struct GfxNative *zone;
		/*
		 * the Z1 lookup the hoist made, for the whole path not to ask
		 * again
		 */
	} pre;
	struct {
		int ok;
		uint32_t gen;
		uint64_t h;
	} rh, ls;
	struct {
		int ok;
		uint32_t wg, vg, serial;
		float wv[16];
	} wvc;
	/*
	 * FFXI_GX_ZONE3_CENSUS set: the census sees every draw, so none is
	 * hoisted (-1 not read)
	 */
	int z3c;
	/* the dry check */
	int dry_now, reached;
	uint64_t dry_pkey, dry_real;
	int dry_have_real;
	/*
	 * the dry draw's: the read set fresh against the cached one, and the Z1
	 * entry the way's record names
	 */
	uint64_t dry_fresh;
	uint32_t dry_nst, dry_way;
	const void *dry_owner, *dry_list;
	uint32_t dry_nverts;
	struct Z4hSnap *snap[3];
	struct D3d8Z4HStats st;
} g_z4h = { .z3c = -1 };
/*
 * the hoist's partial packet: only what the back end's hit and the scene's
 * steady state read is ever written
 */
static GfxDraw g_hd;

const char *d3d8_zone4_hoist_why(unsigned int i)
{
	return i < Z4H_WHY_COUNT ? Z4H_WHY[i] : NULL;
}
const char *d3d8_zone4_hoist_gate_why(unsigned int i)
{
	static const char *const g[10] = { "state touch (the dry check's body)",
					   "a state block being recorded",
					   "gpu skip",
					   "call capture",
					   "GPU-time sites",
					   "profiling",
					   "inside a character mesh",
					   "the zone census",
					   "a batched interface draw",
					   "no zone hook" };
	return i < 10 ? g[i] : NULL;
}

void d3d8_zone4_hoist_hook(const struct D3d8Z4Fns *fns, uint32_t dry_every,
			   int timed)
{
	zseg_forget();
	g_z4h.fn = fns, g_z4h.dry_every = dry_every, g_z4h.timed = timed,
	g_z4h.dry_tick = 0;
	if (!fns)
		g_z4h.on = 0;
}
int d3d8_zone4_hoist_set(int on)
{
	zseg_forget();
	if (!g_z4h.fn)
		return -1;
	g_z4h.on = on != 0;
	return 0;
}
int d3d8_zone4_hoist_get(void)
{
	return g_z4h.fn && g_z4h.on;
}
const struct D3d8Z4Pend *d3d8_zone4_pending(void)
{
	return g_z4h.pend_valid ? &g_z4h.pend : NULL;
}
void d3d8_zone4_test_mutation(uint32_t bits)
{
	g_hoist_mut = bits;
	zseg_forget();
}
void d3d8_zone4_hoist_stats(struct D3d8Z4HStats *out)
{
	g_z4h.st.rgen_bumps = g_rgen_bumps;
	g_z4h.st.lgen_bumps = g_lgen;
	*out = g_z4h.st;
}

/*
 * R's hash: every field the packet reads of the device's state that is not V
 * (read by value), per-draw (the fog's, the texture factor, the ambient: the
 * run's) or W; made again only when g_rgen moved
 */
static uint64_t z4h_rhash(void)
{
	if (g_z4h.rh.ok && g_z4h.rh.gen == g_rgen)
		return g_z4h.rh.h;
	static const uint8_t skip[] = { 14, 15, 22, 27, 34,  36,
					37, 38, 47, 60, 139, 143 };
	const State *s = &g_dev.cur;
	uint32_t rs[256], tss[8][32];

	memcpy(rs, s->rs, sizeof(rs));
	memcpy(tss, s->tss, sizeof(tss));
	for (unsigned int i = 0; i < sizeof(skip); ++i)
		rs[skip[i]] = 0;
	tss[0][13] = tss[0][14] = 0;
	struct Z4Hash h = { 0x1B873593u, 0x811C9DC5u };

	z4h_put(&h, rs, sizeof(rs));
	z4h_put(&h, tss, sizeof(tss));
	z4h_put(&h, s->tex + 1, 7 * 4);
	z4h_put(&h, s->xf[16], 8 * 64); /* (the texture transforms) */
	z4h_put(&h, s->clip, sizeof(s->clip));
	z4h_put(&h, s->stream + 1, (NSTREAMS - 1) * 4);
	z4h_put(&h, s->stride + 1, (NSTREAMS - 1) * 4);
	z4h_u32(&h, s->ib), z4h_u32(&h, s->base_vertex), z4h_u32(&h, g_dev.rt),
		z4h_u32(&h, g_dev.ds);
	g_z4h.rh.h = z4h_done(&h), g_z4h.rh.gen = g_rgen, g_z4h.rh.ok = 1;
	g_z4h.st.rmade++;
	return g_z4h.rh.h;
}

/*
 * the lights' structure: each slot's kind (off, or its D3DLIGHT type), made
 * again when g_lgen moved
 */
static uint64_t z4h_lsig(void)
{
	if (g_z4h.ls.ok && g_z4h.ls.gen == g_lgen)
		return g_z4h.ls.h;
	const State *s = &g_dev.cur;
	struct Z4Hash h = { 0x3C6EF372u, 0xA54FF53Au };
	uint8_t kinds[MAX_LIGHTS];
	int n = 0;

	for (int i = 0; i < g_light_top && i < MAX_LIGHTS; ++i) {
		const Light *l = &s->light[i];

		kinds[n++] =
			(uint8_t)(l->enabled && l->v[0] >= 1 && l->v[0] <= 3 ?
					  l->v[0] :
					  0);
	}
	while (n && !kinds[n - 1])
		/*
		 * (trailing slots off: the same structure whatever the highest
		 * slot touched)
		 */
		--n;
	z4h_put(&h, kinds, (size_t)n);
	g_z4h.ls.h = z4h_done(&h), g_z4h.ls.gen = g_lgen, g_z4h.ls.ok = 1;
	return g_z4h.ls.h;
}
static uint64_t z4h_rhash_now(void)
{
	return z4h_rhash();
}
static uint64_t z4h_lsig_now(void)
{
	return z4h_lsig();
}
/*
 * the scene's books a zone draw's note moves (the draws, the tallies, the sun's
 * draw and votes), hashed; and the books and votes as at the start (the sky's
 * easing and the trace left as they are)
 */
uint64_t d3d8_zone4_test_scene_sig(void)
{
	struct Z4Hash h = { 0x510E527Fu, 0x9B05688Cu };

	z4h_u32(&h, g_scene.draws), z4h_u32(&h, g_scene.sun_draw),
		z4h_u32(&h, g_scene.cam_draw);
	for (int i = 0; i < 4; ++i) {
		z4h_ptr(&h, g_scene.tally[i].t);
		z4h_u32(&h, g_scene.tally[i].n);
	}
	z4h_put(&h, &g_sunv, sizeof(g_sunv));
	return z4h_done(&h);
}
void d3d8_zone4_test_scene_reset(void)
{
	memset(&g_scene, 0, sizeof(g_scene));
	memset(&g_sunv, 0, sizeof(g_sunv));
	g_sunv.cur = g_sunv.chal = -1;
}
void d3d8_zone4_test_state(uint32_t *rgen, uint64_t *rhash, uint64_t *lsig)
{
	*rgen = g_rgen, *rhash = z4h_rhash_now(), *lsig = z4h_lsig_now();
}

/*
 * the S-key: V by value, R's hash, the lights' structure, the Z1 entry, the
 * switches' epoch
 */
static uint64_t z4h_skey(const State *s, const struct GfxNative *zone)
{
	struct Z4Hash h = { 0x6A09E667u, 0xBB67AE85u };
	uint32_t v[16];

	v[0] = s->rs[14], v[1] = s->rs[15],
	v[2] = (g_hoist_mut & 1u) ? 0 : s->rs[22], v[3] = s->rs[27],
	v[4] = s->rs[47], v[5] = s->rs[143];
	v[6] = s->tss[0][13], v[7] = s->tss[0][14], v[8] = s->tex[0],
	v[9] = s->stream[0], v[10] = s->stride[0], v[11] = s->vs, v[12] = s->ps;
	z4h_put(&h, v, 13 * 4);
	const uint64_t r = z4h_rhash(), l = (g_hoist_mut & 8u) ? 0 : z4h_lsig();

	z4h_put(&h, &r, 8);
	z4h_put(&h, &l, 8);
	z4h_ptr(&h, zone->owner), z4h_ptr(&h, zone->list),
		z4h_u32(&h, zone->nverts);
	z4h_u32(&h, g_z4h.fn->epoch ? *g_z4h.fn->epoch : 0);
	g_z4h.st.skey_made++;
	const uint64_t k = z4h_done(&h);

	return k ? k : 1;
}

/*
 * the stages' textures (as build_draw gets them), and the signature of what the
 * packet's key does not hold by itself: the texture objects' LOD and
 * replacement (the sampler's), the kind. The back end adds the GfxTex's own
 * words (find)
 */
static uint64_t z4h_textures(const State *s, uint32_t nst, GfxDraw *hd)
{
	struct Z4Hash h = { 0x510E527Fu, 0x9B05688Cu };

	for (uint32_t i = 0; i < 8; ++i)
		hd->tex[i] = NULL;
	for (uint32_t i = 0; i < nst; ++i) {
		int kind = 0;
		GfxTex *t = texture_for_draw(s->tex[i], &kind);

		hd->tex[i] = t;
		if (t && i < 4) {
			const Obj *to = obj(s->tex[i]);
			uint32_t w[4] = { (uint32_t)kind,
					  (g_hoist_mut & 4u) ? 0 : to->lod,
					  to->repl ? 1u : 0u,
					  to->repl_mips ? 1u : 0u };
			z4h_put(&h, w, sizeof(w));
		} else
			z4h_u32(&h, 0xFFFFFFFFu);
	}
	const uint64_t k = z4h_done(&h);

	return k ? k : 1;
}

/*
 * --- the packet runtime ------------- The way's hit drawn by the packet
 * runtime (the back end's pkt_run: gfx_gx.c's zpkt_run, xiwl's
 * wl_d3d8_pkt_draw) inside a segment of such draws. The front numbers what the
 * runtime keys its loads by: the instance (another at every world-view made
 * again: z4h_wv's), the pass (another where the projection, the viewport, the
 * target or the switches' epoch is another than the last hit's: the device is
 * given them again at the segment's next entry), the lights' generation
 * (g_lval, VIEW's, lightcache's epoch: the light set's copy and key made again
 * where it moved). Its exit hook closes the segment at every entry of d3d8.c's
 * from elsewhere (the game's calls: thunk_register_pre; the whole path's
 * d3d8_host_draw), before anything else draws or reads. The gates, the way's
 * tag and its generations are the slice-1 front's, at every draw.
 */
static struct {
	int armed, mode, open, hook_out;
	/*
	 * the open segment's draws: 0 the zone's, 1 the characters' (the same
	 * protocol, never one segment)
	 */
	int kind;
	uint32_t ext; /* the lever zpktx's bits */
	uint32_t dry_every, dry_tick, dry_n;
	/* the pass: what the device's view and transforms are given from */
	int pass_ok;
	uint32_t pass, vp[6], rt, ds, epoch;
	float proj[16];
	/*
	 * the lever's bits (d3d8_zone4_pkt_fast: 1 the passes numbered by their
	 * content, 2 the lights' copy left in the partial packet where it holds
	 * it), a test's mutations (1 a content's projection not compared), the
	 * passes' numbers by their content (the heap's, made at the first use)
	 * and the last number given to a new content (every new content's,
	 * either way)
	 */
	uint32_t fast, pass_next, fast_mut;
	struct ZqPass {
		int ok;
		uint32_t id, used, vp[6], rt, ds, epoch;
		float proj[16];
	} *pt;
	uint32_t pt_clock;
	/*
	 * the lights as fill_lights last made them, under their generations
	 * (the heap's, made at the first use: not MEM1's statics)
	 */
	struct ZqLights {
		int ok;
		uint32_t lval, view, epoch, on;
		/* (zpktfast) another at every copy made again */
		uint32_t serial;

		/*
		 * (zpktfast) the partial packet whose lights are this copy's
		 * (serial in_serial), NULL none
		 */
		const GfxDraw *in_packet;
		uint32_t in_serial;
		uint8_t n, types[GFX_NLIGHTS];
		GfxLight light[GFX_NLIGHTS];
	} *lc;
	struct D3d8PktFront st;
} g_zq = { .mode = 2 };

void d3d8_zone4_pkt_arm(int armed, uint32_t dry_every)
{
	g_zq.armed = armed != 0, g_zq.dry_every = dry_every, g_zq.dry_tick = 0,
	zseg_forget();
}
int d3d8_zone4_pkt_set(int mode)
{
	zseg_forget();
	if (!g_zq.armed)
		return -1;
	g_zq.mode = mode >= 2 ? 2 : 1;
	return 0;
}
int d3d8_zone4_pkt_get(void)
{
	return g_zq.armed ? g_zq.mode : 0;
}
void d3d8_zone4_pktx_set(uint32_t bits)
{
	zseg_forget();
	if (!(bits & 16u))
		zd_settle();
	g_zq.ext = bits;
}
uint32_t d3d8_zone4_pktx_get(void)
{
	return g_zq.armed && g_zq.mode == 2 ? g_zq.ext : 0u;
}
void d3d8_zone4_pkt_stats(struct D3d8PktFront *out)
{
	*out = g_zq.st;
}
static void zq_fast_forget(void);
void d3d8_zone4_pkt_fast(uint32_t bits)
{
	/* (the next hit's content numbered again: the table's, or a new one) */
	if ((bits ^ g_zq.fast) & 1u)
		g_zq.pass_ok = 0;
	g_zq.fast = bits & 31u;
	/* (the next hit copies the lights in, whatever the packet holds) */
	if (g_zq.lc)
		g_zq.lc->in_packet = NULL;
	zseg_forget();
	zq_fast_forget();
}
uint32_t d3d8_zone4_pkt_fast_get(void)
{
	return g_zq.fast;
}
void d3d8_zone4_pkt_fast_mutation(uint32_t bits)
{
	g_zq.fast_mut = bits, g_zseg_mut = bits, zseg_forget(),
	zq_fast_forget();
}
void d3d8_zone4_pkt_test_hook_out(int out)
{
	g_zq.hook_out = out != 0;
}

static void (*g_cq_exit)(unsigned int cause);
/*
 * the segment closed (the back end's exit: the shadows the lists wrote behind
 * forgotten)
 */
static void zq_exit(unsigned int cause)
{
	/*
	 * (the note's accumulator: the hits' counts added before anything else
	 * reads them)
	 */
	count_flush();
	zd_settle();
	zseg_forget();
	if (!g_zq.open)
		return;
	g_zq.open = 0;
	g_zq.st.hook_exits++;
	if (g_z4h.fn && g_z4h.fn->pkt_exit)
		g_z4h.fn->pkt_exit(cause);
	else if (g_cq_exit)
		g_cq_exit(cause);
}
/*
 * every entry of d3d8.c's but the body's own setters and its way hook: the
 * game's calls (thunk_register_pre), the whole path's draw
 */
static void zq_entry_hook(void)
{
	/*
	 * (the gates held at a hit are not held past any entry from elsewhere,
	 * the segment open or not)
	 */
	zseg_forget();
	if (__builtin_expect(g_zq.open, 0) && !g_zq.hook_out)
		zq_exit(1); /* (WL_D3D8_PKT_EXIT_ENTRY) */
}

/*
 * --- Inside a segment the body's two setters of every submesh, stage 0's
 * texture and stream 0, store their value into State as it is (every reader in
 * the segment, the way's tag and the front's gates among them, sees the game's
 * sequence's value) while the references they owe are settled once, at the
 * segment's close: the value State held at the first such store keeps the
 * device's reference until then, the values between are never referenced, and
 * the last is referenced at the close (bind's order: the new one's first, then
 * the old one's released). The net of every reference is the sequence's: a
 * value between is referenced and released in the sequence, which moves
 * nothing, the game holding each (an object is destroyed at its last release
 * alone). A first store whose release would be the old value's last reference
 * is made as ever, so that a destruction happens where the sequence makes it.
 * Every entry of d3d8.c's from elsewhere closes the segment first (the exit
 * hook: the game's calls never see a reference owed), and a state's save, load
 * or hold and the dry check's body settle first. Off: the setters as before
 */
static int zd_last_ref(uint32_t p)
{
	if (g_hoist_mut & ZPM_DEFER_LASTREF)
		return 0;
	Obj *o = obj(p);

	while (o && o->container)
		o = obj(o->container);
	return o && o->refs <= 1 && !o->implicit && o->kind != O_DEVICE &&
	       o->kind != O_D3D;
}
static inline int zd_on(void)
{
	return g_zq.open && !g_zq.kind && (g_zq.ext & 16u) && !g_dev.rec &&
	       !g_state_touch;
}

/*
 * the deferral's dry check (FFXI_GX_ZPKT_DRY, the runtime's: g_zq.dry_every):
 * each kind's values since its first deferred store logged (the value State
 * held, then every store in turn; the heap's), and at the settlement the
 * setters made at once replayed on the objects' counts (by the object that
 * holds the count: a surface's texture): a release there that would have
 * destroyed an object the deferral holds, an object of the sequence no longer
 * alive at the close (the deferral let it go where the setters at once held
 * it), or the counts after the settlement not the replay's, each a difference.
 * A sequence past the log is counted, not compared
 */
enum { ZD_LOG = 256 };
struct ZdReplay {
	uint32_t n, top[ZD_LOG];
	int32_t c[ZD_LOG], d[ZD_LOG];
	int bad, on;
};
struct ZdLog {
	uint32_t n[2], over[2];
	uint32_t v[2][ZD_LOG];
	/*
	 * (the settlement's replay: one at a time, the settlement clearing what
	 * is owed before its releases)
	 */
	struct ZdReplay r;
};
static inline int zd_dry_on(void)
{
	return g_zq.dry_every != 0 &&
	       (g_zd.log ||
		(g_zd.log = (struct ZdLog *)calloc(1, sizeof(struct ZdLog))));
}
static void zd_log_start(int k, uint32_t was)
{
	if (!zd_dry_on())
		return;
	g_zd.log->n[k] = 1, g_zd.log->over[k] = 0, g_zd.log->v[k][0] = was;
}
static void zd_log(int k, uint32_t v)
{
	struct ZdLog *l = g_zd.log;

	if (!l || !l->n[k])
		return;
	if (l->n[k] >= ZD_LOG)
		l->over[k] = 1;
	else
		l->v[k][l->n[k]++] = v;
}
static uint32_t zd_top(uint32_t p)
{
	Obj *o = obj(p);

	while (o && o->container)
		o = obj(o->container);
	return o ? o->guest : 0;
}
static int32_t zd_count(uint32_t top)
{
	Obj *o = obj(top);

	return o ? o->refs : 0;
}
static int zd_at(struct ZdReplay *r, uint32_t top)
{
	for (uint32_t i = 0; i < r->n; ++i)
		if (r->top[i] == top)
			return (int)i;
	return -1;
}
/*
 * before the settlement: the replay of the setters made at once from the counts
 * as the deferral leaves them
 */
static struct ZdReplay *zd_replay(int k, uint32_t now)
{
	struct ZdLog *l = g_zd.log;

	if (!l || !l->n[k] || !g_zq.dry_every)
		return NULL;
	struct ZdReplay *r = &l->r;

	r->on = 0, r->n = 0, r->bad = 0;
	if (l->over[k]) {
		g_zd.dry_over++, l->n[k] = 0;
		return NULL;
	}
	const uint32_t n = l->n[k];

	for (uint32_t i = 0; i < n; ++i) {
		const uint32_t p = l->v[k][i];

		if (!p)
			continue;
		const uint32_t t = zd_top(p);

		if (!t) {
			/*
			 * (an object of the sequence gone before its close: the
			 * setters at once held it)
			 */
			r->bad = 1;
			continue;
		}
		if (zd_at(r, t) < 0)
			r->top[r->n] = t, r->c[r->n] = zd_count(t),
			r->d[r->n] = 0, r->n++;
	}
	uint32_t cur = l->v[k][0];

	for (uint32_t j = 1; j < n; ++j) {
		const uint32_t p = l->v[k][j];

		if (p == cur)
			/*
			 * (bind's own test: the same pointer changes nothing)
			 */
			continue;
		const int a = p ? zd_at(r, zd_top(p)) : -1,
			  b = cur ? zd_at(r, zd_top(cur)) : -1;
		if (a >= 0)
			r->d[a]++;
		if (b >= 0) {
			r->d[b]--;
			Obj *o = obj(r->top[b]);

			/*
			 * (the setters at once destroyed it here; the deferral
			 * holds it)
			 */
			if (r->c[b] + r->d[b] <= 0 && o && !o->implicit &&
			    o->kind != O_DEVICE && o->kind != O_D3D)
				r->bad = 1;
		}
		cur = p;
	}
	if (cur != now)
		r->bad = 1;
	l->n[k] = 0;
	r->on = 1;
	return r;
}
/* after it: the counts the settlement left against the replay's */
static void zd_replay_check(const struct ZdReplay *r)
{
	if (!r || !r->on)
		return;
	int bad = r->bad;

	for (uint32_t i = 0; i < r->n && !bad; ++i) {
		const int32_t want = r->c[i] + r->d[i];

		bad = zd_count(r->top[i]) != (want > 0 ? want : 0);
	}
	g_zd.dry++;
	g_zd.dry_different += bad != 0;
}

/*
 * one kind's references settled: the last value referenced, the first released
 * (bind's order)
 */
static void zd_settle_one(int k, uint32_t now, uint32_t was)
{
	const struct ZdReplay *r = zd_replay(k, now);

	if (now != was) {
		if (now && !(g_hoist_mut & ZPM_DEFER_SETTLE))
			obj_addref(now);
		if (was)
			obj_release(was);
	}
	g_zd.settled++;
	zd_replay_check(r);
}
/*
 * the references owed settled (the segment's close, a state's save, load or
 * hold, a release from elsewhere)
 */
static void zd_settle(void)
{
	State *s = &g_dev.cur;
	const int t = g_zd.tex_owed, v = g_zd.vb_owed;

	/*
	 * (both before either's release: a texture's release finds nothing
	 * owed)
	 */
	g_zd.tex_owed = g_zd.vb_owed = 0;
	if (t)
		zd_settle_one(0, s->tex[0], g_zd.tex0);
	if (v)
		zd_settle_one(1, s->stream[0], g_zd.vb0);
}
/*
 * a body's setter of stage 0's texture or stream 0, deferred (1), or to be made
 * as ever (0)
 */
static int zd_texture(uint32_t iface)
{
	State *s = &g_dev.cur;

	if (s->tex[0] == iface)
		return 1; /* (bind would change nothing) */
	if (!g_zd.tex_owed) {
		if (s->tex[0] && zd_last_ref(s->tex[0]))
			return g_zd.last_ref++, 0;
		g_zd.tex0 = s->tex[0];
		g_zd.tex_owed = 1;
		zd_log_start(0, s->tex[0]);
	}
	s->tex[0] = iface;
	g_ub_sgen++;
	zd_log(0, iface);
	g_zd.deferred++;
	return 1;
}
static int zd_stream(uint32_t vb, uint32_t stride)
{
	State *s = &g_dev.cur;

	if (s->stream[0] == vb) {
		s->stride[0] = stride;
		return 1;
	}
	if (!g_zd.vb_owed) {
		if (s->stream[0] && zd_last_ref(s->stream[0]))
			return g_zd.last_ref++, 0;
		g_zd.vb0 = s->stream[0];
		g_zd.vb_owed = 1;
		zd_log_start(1, s->stream[0]);
	}
	s->stream[0] = vb, s->stride[0] = stride;
	zd_log(1, vb);
	g_zd.deferred++;
	return 1;
}
void d3d8_zone4_deferred_stats(uint64_t out[3])
{
	out[0] = g_zd.deferred, out[1] = g_zd.settled, out[2] = g_zd.last_ref;
}
void d3d8_zone4_deferred_dry(uint64_t out[4])
{
	out[0] = g_zd.dry, out[1] = g_zd.dry_different, out[2] = g_zd.dry_over,
	out[3] = g_zd.early;
}

/*
 * (zpktfast) the number of the pass g_zq holds: with the lever, the number its
 * content (the projection, the viewport, the target, the depth surface, the
 * switches' epoch) had among the ZQ_PASSES contents seen last, else a new one.
 * Without it every content met again took a new number, so that whatever the
 * device keeps by the pass (an instance's light set, zpktx 1) was made again at
 * each frame where the zone is drawn under two passes or more; the numbers
 * stand for the content alone, as the compare that made them
 */
enum { ZQ_PASSES = 8 };
static uint32_t zq_pass_number(void)
{
	if ((g_zq.fast & 1u) && !g_zq.pt)
		g_zq.pt = (struct ZqPass *)calloc(ZQ_PASSES, sizeof(*g_zq.pt));
	if (!(g_zq.fast & 1u) || !g_zq.pt)
		return ++g_zq.pass_next;
	const uint32_t now = ++g_zq.pt_clock;
	struct ZqPass *old = &g_zq.pt[0];

	for (int i = 0; i < ZQ_PASSES; ++i) {
		struct ZqPass *p = &g_zq.pt[i];

		if (p->ok &&
		    ((g_zq.fast_mut & 1u) || !memcmp(p->proj, g_zq.proj, 64)) &&
		    !memcmp(p->vp, g_zq.vp, sizeof(p->vp)) &&
		    p->rt == g_zq.rt && p->ds == g_zq.ds &&
		    p->epoch == g_zq.epoch) {
			p->used = now;
			g_zq.st.pass_kept++;
			return p->id;
		}
		if (!p->ok)
			old = old->ok ? p : old;
		else if (old->ok && now - p->used > now - old->used)
			/*
			 * (the least recently met: the clock's wrap read as
			 * distances)
			 */
			old = p;
	}
	memcpy(old->proj, g_zq.proj, 64),
		memcpy(old->vp, g_zq.vp, sizeof(old->vp));
	old->rt = g_zq.rt, old->ds = g_zq.ds, old->epoch = g_zq.epoch,
	old->used = now, old->ok = 1;
	old->id = ++g_zq.pass_next;
	return old->id;
}

/*
 * the pass's number: another where the projection, the viewport, the target,
 * the depth surface or the switches' epoch moved
 */
static uint32_t zq_pass(void)
{
	const State *s = &g_dev.cur;
	const uint32_t ep = g_z4h.fn && g_z4h.fn->epoch ? *g_z4h.fn->epoch : 0;

	if (!g_zq.pass_ok || memcmp(g_zq.proj, s->xf[3], 64) ||
	    memcmp(g_zq.vp, s->vp, sizeof(g_zq.vp)) || g_zq.rt != g_dev.rt ||
	    g_zq.ds != g_dev.ds || g_zq.epoch != ep) {
		memcpy(g_zq.proj, s->xf[3], 64);
		memcpy(g_zq.vp, s->vp, sizeof(g_zq.vp));
		g_zq.rt = g_dev.rt, g_zq.ds = g_dev.ds, g_zq.epoch = ep,
		g_zq.pass_ok = 1;
		g_zq.pass = zq_pass_number();
	}
	return g_zq.pass;
}

/*
 * fill_lights' lights for the partial packet, made again only where their
 * generations moved (the same numbers: copied). The copy's lights (896 bytes)
 * are not copied into a packet that holds them already: the copy's serial the
 * one this packet was given, and nothing else has written the packet's lights
 * since (fill_lights into it forgets it: z4h_values); the count and the kinds
 * are given at every hit (the record's head, copied in at every hit, holds its
 * own)
 */
static void zq_lights(GfxDraw *hd, const State *s)
{
	struct ZqLights *c = g_zq.lc ? g_zq.lc :
				       (g_zq.lc = (struct ZqLights *)calloc(
						1, sizeof(*g_zq.lc)));
	if (!c) {
		fill_lights(hd, s);
		return;
	}
	if (!(c->ok && c->lval == g_lval && c->view == g_lc_view_gen &&
	      c->epoch == g_lc_epoch &&
	      c->on == (uint32_t)(g_lightcache | g_lightcache_dry << 1))) {
		fill_lights(hd, s);
		c->n = hd->vs.nlights;
		memcpy(c->types, hd->vs.light_type, sizeof(c->types));
		memcpy(c->light, hd->u.light, sizeof(c->light));
		c->lval = g_lval, c->view = g_lc_view_gen,
		c->epoch = g_lc_epoch;
		c->on = (uint32_t)(g_lightcache | g_lightcache_dry << 1),
		c->ok = 1;
		c->serial++;
		/* (the packet holds what the copy was made from) */
		c->in_packet = hd;
		c->in_serial = c->serial;
		g_zq.st.lights_made++;
		return;
	}
	hd->vs.nlights = c->n;
	memcpy(hd->vs.light_type, c->types, sizeof(c->types));
	if ((g_zq.fast & 2u) && c->in_packet == hd &&
	    c->in_serial == c->serial) {
		g_zq.st.lights_kept++;
		return;
	}
	memcpy(hd->u.light, c->light, sizeof(c->light));
	c->in_packet = hd;
	c->in_serial = c->serial;
}

/*
 * --- the hit's front with less work (FFXI_GX_ZPKT_FAST bits) ---
 * Each item is exact and off by default.
 * - 4: values that cost a conversion (colours, alpha reference, the viewport
 *   in target pixels) are kept by the words they came from and made again only
 *   when a word moves. The zone entry fills its packet in its own fields.
 * - 8: the scene step runs once a hit. The check's plan is kept for the note,
 *   since nothing it read can move in between. The sun's directions are kept
 *   by their words.
 * - 16: the front's gates are asked at the segment's first hit and held while
 *   g_zseg does not move. Every entry from elsewhere, and every writer of what
 *   the gates read, moves it.
 */
static struct {
	/* the packet holding the values these words made (NULL: none) */
	const GfxDraw *pkt;
	uint32_t amb, tf, fogc, aref;
	uint32_t vp[6],
		/*
		 * (the viewport's words, scaled to the target under g_zseg
		 * vp_seg)
		 */
		vp_seg;
	int vp_ok;
	uint32_t dry_tick;
} g_zv;
struct ZsTarget {
	GfxTex *c; /* the target's texture (NULL: none) */
	uint32_t face, level;
	int large, ds_ok,
		/*
		 * half the back buffer or more, a depth surface bound, the
		 * target the back buffer
		 */
		bb;
};
static struct {
	const GfxDraw *d;
	uint64_t hit; /* (the hit it was made at: g_z4h.st.tried) */
	int valid, kind,
		/*
		 * kind 0: the caster 0 alone; 2: the tally, then (other 0) the
		 * draw, the caster and the sun's votes
		 */
		other;
	GfxTex *c;
} g_zsp;
static struct {
	int ok, zero;
	uint32_t key[12]; /* the light's direction, VIEW's rotation */
	float w[3];
} g_zsun[GFX_NLIGHTS];
static struct {
	int ok;
	uint32_t seg;
	/* z4h_menus_pre's verdict: 1 passed, 2 the per-hit part asked */
	int menus;
	int st_ok, targets, mark_ok;
	struct ZsTarget st; /* the scene's target */
	Obj *mark; /* the probes' target mark (z4h_marked(8)) */
	/* (the world-view's zero check, held by the world-view's serial) */
	uint32_t wv_serial;
	int wv_ok, wv_zero;
	uint32_t dry_tick;
	int dry_due;
} g_zh;
static void zq_fast_forget(void)
{
	g_zv.pkt = NULL;
	g_zv.vp_ok = 0;
	g_zsp.valid = 0;
	for (int k = 0; k < GFX_NLIGHTS; ++k)
		g_zsun[k].ok = 0;
	g_zh.ok = 0, g_zh.wv_ok = 0, g_zh.dry_due = 0;
}
/* (16) the hold good now (made under this g_zseg) */
static inline int zh_now(void)
{
	return (g_zq.fast & 16u) && g_zh.ok && g_zh.seg == g_zseg;
}

/*
 * the scene's target, as scene_hoist reads it (its first lines and the depth
 * surface's)
 */
static void zs_target(struct ZsTarget *t)
{
	Obj *rt = obj(g_dev.rt);

	t->face = t->level = 0;
	t->c = rt ? surface_gpu(rt, &t->face, &t->level) : NULL;
	t->large = t->c && (uint64_t)rt->width * rt->height * 2 >=
				   (uint64_t)g_dev.pp[0] * g_dev.pp[1];
	t->ds_ok = obj(g_dev.ds) != NULL;
	t->bb = g_dev.rt == g_dev.backbuffer;
}
static const struct ZsTarget *zs_target_get(struct ZsTarget *tmp)
{
	if (zh_now()) {
		if (!g_zh.st_ok)
			zs_target(&g_zh.st), g_zh.st_ok = 1;
		return &g_zh.st;
	}
	zs_target(tmp);
	return tmp;
}

/*
 * (8) scene_hoist's check, its plan kept for the note of the same hit: 1
 * passed, 0 not (scene_note would do more than count)
 */
static int z4h_scene_check(GfxDraw *d)
{
	struct ZsTarget tmp;
	const struct ZsTarget *t = zs_target_get(&tmp);
	GfxTex *c = t->c;
	int kind = 0, other = 0;

	g_zsp.valid = 0;
	if (c) {
		const State *s = &g_dev.cur;
		const int moving = g_scene.draws && !g_scene.done;

		if (moving) {
			int sampled = 0;

			for (int i = 0; i < 8; ++i)
				sampled |= d->tex[i] == g_scene.rt;
			if (sampled && t->large)
				return 0;
			if (d->vs.rhw && c == g_scene.rt &&
			    (t->bb || d->pipe.blend))
				return 0;
			if (!d->vs.rhw && c == g_scene.rt && d->depth.zenable &&
			    !d->depth.zwrite && d->pipe.blend && !d->fs.fog &&
			    !d->vs.fog_vertex &&
			    (s->xf[2][12] != 0.0f || s->xf[2][13] != 0.0f ||
			     s->xf[2][14] != 0.0f))
				return 0;
			if (c == g_scene.rt && (d->vs.rhw || !d->depth.zenable))
				return 0;
		}
		if (!(d->vs.rhw || !d->depth.zenable || !t->ds_ok || t->face ||
		      t->level || !t->large)) {
			other = g_scene.world && c != g_scene.world;
			const uint32_t rank = d->fs.fog ? 2u : 1u;

			if (!other) {
				if (c != g_scene.rt)
					return 0;
				if (g_scene.done)
					return 0;
				const float *vt = s->xf[2] + 12;

				if (!d->vs.prog && s->xf[3][11] != 0.0f &&
				    d->depth.zwrite &&
				    rank > g_scene.cam_rank &&
				    (vt[0] != 0.0f || vt[1] != 0.0f ||
				     vt[2] != 0.0f))
					return 0;
			}
			kind = 2;
		}
	}
	g_zsp.d = d, g_zsp.hit = g_z4h.st.tried, g_zsp.kind = kind,
	g_zsp.other = other, g_zsp.c = c, g_zsp.valid = 1;
	return 1;
}
/*
 * (8) scene_hoist's effects from the plan the check of the same hit made (else
 * scene_hoist's own, which asks again)
 */
static int z4h_scene_note(GfxDraw *d)
{
	if (!(g_zsp.valid && g_zsp.d == d && g_zsp.hit == g_z4h.st.tried))
		return scene_hoist(d, 1);
	g_zsp.valid = 0;
	g_zq.st.scene_planned++;
	d->caster = 0;
	if (!g_zsp.kind)
		return 1;
	GfxTex *c = g_zsp.c;

	for (int i = 0; i < 4; ++i)
		if (g_scene.tally[i].t == c || !g_scene.tally[i].t || i == 3) {
			if (g_scene.tally[i].t != c)
				g_scene.tally[i].t = c, g_scene.tally[i].n = 0;
			g_scene.tally[i].n++;
			break;
		}
	if (g_zsp.other)
		return 1;
	g_scene.draws++;
	d->caster = d->depth.zwrite &&
		    (!d->pipe.blend ||
		     (d->fs.alpha_func && d->fs.alpha_func != 8)) &&
		    (d->vs.prog || d->fs.fog || d->vs.fog_vertex) &&
		    !g_scene.world_done;
	if (d->vs.nlights && d->depth.zwrite) {
		const State *s = &g_dev.cur;
		const float *v = s->xf[2];

		for (int k = 0; k < d->vs.nlights; ++k) {
			if (d->vs.light_type[k] != 3)
				continue;
			const float *cc = d->u.light[k].dir;
			float w[3];
			int zero;
			uint32_t key[12];

			memcpy(key, cc, 12);
			memcpy(key + 3, v, 12), memcpy(key + 6, v + 4, 12),
				memcpy(key + 9, v + 8, 12);
			if (k < GFX_NLIGHTS && g_zsun[k].ok &&
			    !memcmp(g_zsun[k].key, key, sizeof(key))) {
				memcpy(w, g_zsun[k].w, sizeof(w));
				zero = g_zsun[k].zero;
				g_zq.st.sun_kept++;
			} else {
				/* (scene_hoist's own steps) */
				for (int i = 0; i < 3; ++i)
					w[i] = cc[0] * v[i * 4] +
					       cc[1] * v[i * 4 + 1] +
					       cc[2] * v[i * 4 + 2];
				float l = sqrtf(w[0] * w[0] + w[1] * w[1] +
						w[2] * w[2]);
				zero = l <= 0.0f;
				if (!zero)
					w[0] /= l, w[1] /= l, w[2] /= l;
				if (k < GFX_NLIGHTS) {
					memcpy(g_zsun[k].key, key, sizeof(key));
					memcpy(g_zsun[k].w, w, sizeof(w));
					g_zsun[k].zero = zero;
					g_zsun[k].ok = 1;
				}
				g_zq.st.sun_made++;
			}
			if (zero)
				continue;
			sun_vote(w, d->u.light[k].diffuse,
				 k == 0 ? 1.0f : 0.5f);
			if (!g_scene.sun_draw)
				g_scene.sun_draw = g_scene.draws;
		}
	}
	return 1;
}
/* scene_hoist, or (8) its check's plan and the note from it */
static int z4h_scene(GfxDraw *d, int apply)
{
	if (!(g_zq.fast & 8u))
		return scene_hoist(d, apply);
	return apply ? z4h_scene_note(d) : z4h_scene_check(d);
}

/*
 * (16) apply_targets, not made again in a segment that made it (the back end
 * holds those targets: nothing else gave it others since)
 */
static void z4h_targets(void)
{
	if (zh_now()) {
		if (g_zh.targets)
			return;
		apply_targets();
		g_zh.targets = 1;
		return;
	}
	apply_targets();
}

/*
 * the draw's own values and lights into the partial packet: build_draw's, from
 * the same state
 */
/*
 * (4) the values that cost a conversion, held by their words (z4h_values' own
 * steps where one moved); the dry check (FFXI_GX_ZPKT_DRY=N, one hit in N)
 * makes them again from the words and compares
 */
static void z4h_values_held(GfxDraw *hd, const State *s)
{
	const uint32_t *rs = s->rs;
	const int had = g_zv.pkt == hd, cmp = !(g_zq.fast_mut & 2u);
	int held = had;
	const uint32_t aref = rs[24] & 255;

	if (!had || aref != g_zv.aref)
		hd->u.params[1] = (float)aref, g_zv.aref = aref, held = 0;
	if (!had || (cmp && rs[139] != g_zv.amb))
		color4(hd->u.ambient, rs[139]), g_zv.amb = rs[139], held = 0;
	if (!had || (cmp && rs[60] != g_zv.tf))
		color4(hd->u.tfactor, rs[60]), g_zv.tf = rs[60], held = 0;
	if (!had || (cmp && rs[34] != g_zv.fogc))
		color4(hd->u.fogcolor, rs[34]), g_zv.fogc = rs[34], held = 0;
	if (!(had && g_zv.vp_ok && g_zv.vp_seg == g_zseg &&
	      !memcmp(g_zv.vp, s->vp, sizeof(g_zv.vp)))) {
		/*
		 * (the viewport scaled to the target: the target is the one it
		 * was scaled to while g_zseg has not moved)
		 */
		memcpy(hd->vp, s->vp, sizeof(hd->vp));
		scale_to_target(hd->vp, NULL, 0);
		memcpy(g_zv.vp, s->vp, sizeof(g_zv.vp)), g_zv.vp_seg = g_zseg,
							 g_zv.vp_ok = 1;
		held = 0;
	}
	g_zv.pkt = hd;
	g_zq.st.vals_held += (uint64_t)held;
	if (held && g_zq.dry_every && ++g_zv.dry_tick >= g_zq.dry_every) {
		g_zv.dry_tick = 0;
		float a[4], t[4], f[4];
		uint32_t vp[6];

		color4(a, rs[139]), color4(t, rs[60]), color4(f, rs[34]);
		memcpy(vp, s->vp, sizeof(vp));
		scale_to_target(vp, NULL, 0);
		const float p1 = (float)aref;

		g_zq.st.vals_dry++;
		g_zq.st.vals_dry_different += memcmp(a, hd->u.ambient, 16) ||
					      memcmp(t, hd->u.tfactor, 16) ||
					      memcmp(f, hd->u.fogcolor, 16) ||
					      memcmp(vp, hd->vp, sizeof(vp)) ||
					      memcmp(&p1, &hd->u.params[1], 4);
	}
}

static void z4h_values(GfxDraw *hd, const State *s, const float wv[16])
{
	const uint32_t *rs = s->rs;

	memcpy(hd->u.wv, wv, 64);
	memcpy(hd->proj, s->xf[3], 64);
	memcpy(hd->u.mat_d, &s->mat[0], 16);
	memcpy(hd->u.mat_a, &s->mat[4], 16);
	memcpy(hd->u.mat_s, &s->mat[8], 16);
	memcpy(hd->u.mat_e, &s->mat[12], 16);
	hd->u.params[0] = u2f(s->mat[16]);
	hd->u.params[2] = u2f(rs[36]);
	hd->u.params[3] = u2f(rs[37]);
	hd->u.params2[0] = u2f(rs[38]);
	if (g_zq.fast & 4u)
		z4h_values_held(hd, s);
	else {
		hd->u.params[1] = (float)(rs[24] & 255);
		color4(hd->u.ambient, rs[139]);
		color4(hd->u.tfactor, rs[60]);
		color4(hd->u.fogcolor, rs[34]);
		memcpy(hd->vp, s->vp, sizeof(hd->vp));
		scale_to_target(hd->vp, NULL, 0);
		g_zv.pkt = NULL;
	}
	if (hd->vs.lighting) {
		HC_BEGIN(WL_HC_ZLIGHTS);
		if (g_zq.armed && g_zq.mode == 2)
			zq_lights(hd, s);
		else {
			fill_lights(hd, s);
			/* (zpktfast: the packet's lights another's) */
			if (g_zq.lc && g_zq.lc->in_packet == hd)
				g_zq.lc->in_packet = NULL;
		}
		HC_END(WL_HC_ZLIGHTS);
	}
}

/*
 * the world x view (an instance's submeshes have the same: made again only when
 * either moved)
 */
static const float *z4h_wv(void)
{
	if (!(g_z4h.wvc.ok && g_z4h.wvc.wg == g_world_gen &&
	      g_z4h.wvc.vg == g_lc_view_gen)) {
		mat_mul(g_z4h.wvc.wv, g_dev.cur.xf[24], g_dev.cur.xf[2]);
		g_z4h.wvc.wg = g_world_gen, g_z4h.wvc.vg = g_lc_view_gen,
		g_z4h.wvc.ok = 1;
		g_z4h.wvc.serial++;
	}
	return g_z4h.wvc.wv;
}

/*
 * the dry check's snapshots of what the note changes (g_scene, g_sunv and the
 * draw counts) and of what ui_draw may change (the back buffer's stretch, the
 * menus' counts and guards, the hold, the depth guard's), taken and put back
 */
struct Z4hSnap {
	__typeof__(g_scene) scene;
	__typeof__(g_sunv) sunv;
	uint64_t draws, verts;
	struct UiQuad stretch;
	struct D3d8UiCounts uic;
	uint32_t ui_hold, ui_push_draws;
	int ui_depth_kept, ui_direct_dead, ui_composited;

	/*
	 * the probes' marks (Obj.unread) of the stages' textures and the
	 * target's
	 */
	uint8_t unread[9];
};
/*
 * the objects whose probes' marks a zone draw may change: its stages' textures
 * and its target's texture (0: none)
 */
static Obj *z4h_marked(int i)
{
	if (i < 8)
		return obj(g_dev.cur.tex[i]);
	Obj *rt = obj(g_dev.rt);

	return rt && rt->container ? obj(rt->container) : NULL;
}
static void z4h_snap(struct Z4hSnap *o)
{
	memcpy(&o->scene, &g_scene, sizeof(g_scene));
	memcpy(&o->sunv, &g_sunv, sizeof(g_sunv));
	count_flush();
	o->draws = g_count_draws;
	o->verts = g_count_verts;
	memcpy(&o->stretch, &g_bb_stretch, sizeof(g_bb_stretch));
	memcpy(&o->uic, &g_uic, sizeof(g_uic));
	o->ui_hold = g_ui_hold;
	o->ui_push_draws = g_ui_push_draws;
	o->ui_depth_kept = g_ui_depth_kept,
	o->ui_direct_dead = g_ui_direct_dead,
	o->ui_composited = g_ui_composited;
	for (int i = 0; i < 9; ++i) {
		const Obj *t = z4h_marked(i);

		o->unread[i] = t ? t->unread : 0;
	}
}
static void z4h_unsnap(const struct Z4hSnap *o)
{
	memcpy(&g_scene, &o->scene, sizeof(g_scene));
	memcpy(&g_sunv, &o->sunv, sizeof(g_sunv));
	g_count_draws = o->draws;
	g_count_verts = o->verts;
	g_count_acc_draws = g_count_acc_verts = 0;
	memcpy(&g_bb_stretch, &o->stretch, sizeof(g_bb_stretch));
	memcpy(&g_uic, &o->uic, sizeof(g_uic));
	g_ui_hold = o->ui_hold;
	g_ui_push_draws = o->ui_push_draws;
	g_ui_depth_kept = o->ui_depth_kept,
	g_ui_direct_dead = o->ui_direct_dead,
	g_ui_composited = o->ui_composited;
	for (int i = 0; i < 9; ++i) {
		Obj *t = z4h_marked(i);

		if (t)
			t->unread = o->unread[i];
	}
}

/*
 * The menus' modes (FFXI_UI_DIRECT, FFXI_UI_DEPTH: both on by default on the
 * Wii), under which the whole path calls ui_draw for every draw. A zone draw is
 * 3D triangles (FVF 0x152, no XYZRHW: ui_quad never takes it), so ui_draw never
 * finds in one the composite, the menus' first quad or a stretch: what it does
 * for one is forget the back buffer's stretch (z4h_menus_note), and no more
 * unless the draw is one of these, each left to the whole path: into the menus'
 * target (the depth guard, the menus' own guards and counts), or while their
 * surface is drawn into the back buffer (g_ui_alias: set by the menus' push,
 * ended by the next push, the only way to another target); in a frame a guard
 * holds (the menus drawn into their target, watched); with the menus' texture
 * bound at a stage (the sample guard, when the stage reads it); into the back
 * buffer after the menus with a blend that reads the destination's alpha (its
 * guard). Asked after the UI's batch went out (its quads' ui_draw before this
 * draw's, as the whole path's draw sends it first).
 */
/*
 * (its part that reads no more than the target and the frame's menus' state,
 * held for the segment: 0 refused, 1 passed, 2 the per-hit part asked: the
 * stages' textures, the blend)
 */
static int z4h_menus_pre(void)
{
	if (!(ui_direct() || ui_depth_off() || g_ui_frame_direct))
		return 1; /* (ui_draw not called) */
	if (g_hoist_mut & 256u)
		return 1;
	Obj *rt = obj(g_dev.rt);

	if ((rt && surface_scaled(rt)) || g_ui_alias || g_ui_frame_guarded)
		return 0;
	if (!ui_direct() && !g_ui_frame_direct)
		/*
		 * (ui_draw: the depth guard alone, for a draw into the menus'
		 * target)
		 */
		return 1;
	return 2;
}
static int z4h_menus_hit(void)
{
	for (int i = 0; g_ui_tex && i < 8; ++i)
		if (g_dev.cur.tex[i] == g_ui_tex)
			return 0;
	if (g_dev.rt == g_dev.backbuffer && g_ui_frame_direct &&
	    ui_dest_alpha(g_dev.cur.rs))
		return 0;
	return 1;
}
static int z4h_menus_ok(void)
{
	const int v = z4h_menus_pre();
	return v == 2 ? z4h_menus_hit() : v;
}

/*
 * ui_draw's step for a zone draw z4h_menus_ok passed: into the back buffer, the
 * stretch forgotten (the draw is no stretch); into another target, forgotten
 * when that target's texture is the stretch's
 */
static void z4h_menus_note(void)
{
	if ((g_zq.fast & 16u) && !g_bb_stretch.tex)
		/* (no stretch to forget, whichever branch below) */
		return;
	if (!(ui_direct() || ui_depth_off() || g_ui_frame_direct) ||
	    (!ui_direct() && !g_ui_frame_direct) || (g_hoist_mut & 128u))
		return;
	Obj *rt = obj(g_dev.rt);
	uint32_t cf, cl;

	if (g_dev.rt == g_dev.backbuffer ||
	    (rt && g_bb_stretch.tex &&
	     surface_gpu(rt, &cf, &cl) == g_bb_stretch.tex))
		g_bb_stretch.tex = NULL;
}

/*
 * The occlusion probes' wrap: the whole path's draw ends by marking the
 * render-target textures its stages read as read and its target's texture as
 * unread, the mark a probe's draws ask of their scratch target. The hoist's hit
 * marks them so, from the record's fragment key (the dry check holds it to the
 * whole path's)
 */
static void z4h_probe_note(const GfxDraw *hd)
{
	if (!g_probe_wrapped || (g_hoist_mut & 512u))
		return;
	for (int i = 0; i < 8; ++i) {
		Obj *t = (hd->fs.prog || i < hd->fs.nstages) &&
					 hd->fs.st[i].tex ?
				 obj(g_dev.cur.tex[i]) :
				 NULL;
		if (t && (t->usage & USAGE_RENDERTARGET))
			t->unread = 0;
	}
	Obj *t;

	if (zh_now()) {
		/* (the target's texture held for the segment) */
		if (!g_zh.mark_ok)
			g_zh.mark = z4h_marked(8), g_zh.mark_ok = 1;
		t = g_zh.mark;
	} else
		t = z4h_marked(8);
	if (t)
		t->unread = 1;
}

static void z4h_note(GfxDraw *hd, uint32_t n)
{
	z4h_menus_note();
	z4h_probe_note(hd);
	g_count_draws++, g_count_verts += n;
	if (!(g_hoist_mut & 16u))
		z4h_scene(hd, 1);
}

static int z4h_refuse(unsigned int why)
{
	g_z4h.st.refused[why]++;
	return 0;
}

/*
 * --- the ways --------------------------- The record of a submesh draw found
 * by the game's own model: the body's model record (gfx_zpkt.h) holds, for each
 * submesh, a pair of ways; a way's tag is V (the fields the body sets by value,
 * packed), the read set's id, the stage-0 texture and the vertex buffer as the
 * game names them, the primitive count; it holds the handle of the Z4 record
 * and each stage's texture generation. A hit is the pair's pointer, those
 * compares, the handle's one compare and a generation compare a stage: no hash
 * is made a draw. The read set is what build_draw reads of the device's state
 * for a zone draw (FVF 0x152, no shader, stream 0 alone, at most four stages)
 * that V and the per-draw values are not, hashed once when g_zgen, the lights'
 * structure or the stage count moved, and interned to a 16-bit id; the id is
 * the hash's value, not a generation: the frame's restoring stores give the
 * same id back.
 */
static struct {
	int on;
	struct ZpModels models;
	int models_ok;
	/* the read set's id */
	struct {
		int ok;
		uint32_t zgen, lgen, nst;
		uint64_t h;
		uint16_t id;
	} rs;
	uint64_t tab_h[16];
	uint16_t tab_id[16];

	/*
	 * (the clock when each was last found: a new value takes the least
	 * recently found one's place)
	 */
	uint32_t tab_use[16];
	uint32_t tab_n, next_id, tab_clock;
	struct D3d8ZpStats st;
} g_zp = { .on = 1 };
static const struct GfxNative *(*g_zone_native)(const void *owner);
static const struct GfxNative *(*g_zone_native_lean)(const void *owner);
void d3d8_zone_native_hook(const struct GfxNative *(*fn)(const void *owner))
{
	g_zone_native = fn;
	zseg_forget();
}
void d3d8_zone_native_lean_hook(const struct GfxNative *(*fn)(const void *o))
{
	g_zone_native_lean = fn;
}

struct ZpTab *d3d8_zone4_handles(void)
{
	return &g_zptab;
}

static void zp_models_ensure(void)
{
	if (g_zp.models_ok)
		return;
	uint32_t kb = 128;
	const char *e = getenv("FFXI_GX_ZPKT_KB");

	if (e && *e && atoi(e) > 0)
		kb = (uint32_t)atoi(e);
	zp_models_init(&g_zp.models, kb << 10);
	g_zp.models_ok = 1;
}

static void zp_present(void)
{
	if (g_zp.models_ok)
		zp_models_frame(&g_zp.models);
}

int d3d8_zone4_ways_on(void)
{
	return g_zp.on && g_z4h.on && g_z4h.fn && g_z4h.fn->way_find &&
	       g_z4h.fn->way_run && g_zone_native;
}
void d3d8_zone4_ways_set(int on)
{
	g_zp.on = on != 0, zseg_forget();
}

struct ZpModel *d3d8_zone4_model_find(uint32_t model, uint32_t groups,
				      uint32_t ngroups)
{
	zp_models_ensure();
	struct ZpModel *m = zp_model_find(&g_zp.models, model, groups, ngroups);

	if (m && m->epoch != g_zp.models.epoch)
		zp_model_reset(&g_zp.models, m);
	return m;
}
struct ZpModel *d3d8_zone4_model_make(uint32_t model, uint32_t groups,
				      uint32_t ngroups, uint32_t nsub, int low)
{
	zp_models_ensure();
	return nsub ? zp_model_make(&g_zp.models, model, groups, ngroups, nsub,
				    low) :
		      NULL;
}

void d3d8_zone4_zp_stats(struct D3d8ZpStats *out)
{
	struct D3d8ZpStats *s = &g_zp.st;

	s->models = g_zp.models.count, s->model_bytes = g_zp.models.bytes,
	s->model_cap = g_zp.models.cap;
	s->handles = g_zptab.live, s->handles_peak = g_zptab.peak,
	s->handles_full = g_zptab.full;
	s->model_made = g_zp.models.made, s->model_remade = g_zp.models.remade,
	s->model_evicted = g_zp.models.evicted;
	s->model_refused_cap = g_zp.models.refused_cap;
	s->model_refused_floor = g_zp.models.refused_floor;
	s->model_refused_nomem = g_zp.models.refused_nomem;
	*out = *s;
}

/* the render states (see rs_in_zp) the read set holds, in a fixed order */
static const uint8_t ZP_RS[] = { 7,   8,   9,	19,  20,  23,  24,  25,
				 28,  29,  35,	48,  52,  53,  54,  55,
				 56,  57,  58,	59,  137, 140, 141, 142,
				 145, 146, 147, 148, 168, 171 };

/*
 * the lights' structure as fill_lights gives it a draw: the kinds of the first
 * GFX_NLIGHTS enabled lights of type 1 to 3
 */
static uint32_t zp_light_kinds(const State *s, uint8_t kinds[GFX_NLIGHTS])
{
	uint32_t n = 0;

	for (int i = 0; i < g_light_top && n < GFX_NLIGHTS; ++i) {
		const Light *l = &s->light[i];

		if (!l->enabled || l->v[0] < 1 || l->v[0] > 3)
			continue;
		kinds[n++] = (uint8_t)l->v[0];
	}
	return n;
}

/*
 * the read set's hash, made from the state: never cached (the dry check's fresh
 * one)
 */
static uint64_t zp_rhash(uint32_t nst)
{
	const State *s = &g_dev.cur;
	struct Z4Hash h = { 0x7F4A7C15u, 0x1B873593u };
	uint32_t w[40], n = 0;

	w[n++] = nst;
	for (unsigned int i = 0; i < sizeof(ZP_RS); ++i)
		w[n++] = (g_hoist_mut & ZPM_RS_OUT) && ZP_RS[i] == 19 ?
				 0 :
				 s->rs[ZP_RS[i]];
	z4h_put(&h, w, n * 4);
	const uint32_t nsh = (g_hoist_mut & ZPM_STAGES_PAST) ? 5 : nst;

	for (uint32_t st = 0; st < nsh && st < 8; ++st) {
		uint32_t t[32];

		memcpy(t, s->tss[st], sizeof(t));
		if (st == 0)
			t[13] = t[14] = 0; /* (V) */
		z4h_put(&h, t, sizeof(t));
	}
	for (uint32_t st = 1; st < nst; ++st)
		z4h_u32(&h, s->tex[st]);
	for (uint32_t st = 0; st < nst; ++st)
		if ((s->tss[st][24] & 0xFFu) ||
		    (g_hoist_mut & ZPM_TRANSFORM_UNGATED))
			z4h_put(&h, s->xf[16 + st], 64);
	if ((s->rs[137] || (g_hoist_mut & ZPM_LIGHT_UNGATED)) &&
	    !(g_hoist_mut & 8u)) {
		uint8_t kinds[GFX_NLIGHTS];
		const uint32_t nk = zp_light_kinds(s, kinds);

		z4h_put(&h, kinds, nk);
		z4h_u32(&h, nk);
	}
	if (!(g_hoist_mut & ZPM_RT_OUT)) {
		const Obj *rt = obj(g_dev.rt);
		const Obj *ds = obj(g_dev.ds);

		z4h_u32(&h, g_dev.rt);
		z4h_u32(&h, g_dev.ds);
		z4h_u32(&h, rt ? rt->gen : 0);
		z4h_u32(&h, rt ? rt->format : 0);
		z4h_u32(&h, ds ? ds->gen : 0);
		z4h_u32(&h, ds ? ds->format : 0);
	}
	const uint64_t k = z4h_done(&h);

	return k ? k : 1;
}

/*
 * the hash's id: the value's, from a table of the sixteen values found most
 * recently; a new value takes the next number, never one used before, in the
 * place of the least recently found (not in turn: the zone's own values, found
 * at every refresh, keep their numbers while the values of the draws between
 * its passes come and go). At the wrap (65,535) the numbers start again and
 * every way's tag is void: the models' epoch moves, their ways emptied at the
 * next find, or at the way's hook for a model found before it
 */
static uint16_t zp_intern(uint64_t h)
{
	const uint32_t now = ++g_zp.tab_clock;

	for (uint32_t i = 0; i < 16 && i < g_zp.tab_n; ++i)
		if (g_zp.tab_h[i] == h)
			return g_zp.tab_use[i] = now, g_zp.tab_id[i];
	if (g_zp.next_id >= 0xFFFEu) {
		g_zp.next_id = 0;
		g_zp.tab_n = 0;
		zp_models_ensure();
		g_zp.models.epoch++;
	}
	const uint16_t id = (uint16_t)(g_zp.next_id + 1);

	g_zp.next_id++;
	uint32_t at = 0;

	if (g_zp.tab_n < 16)
		at = g_zp.tab_n++;
	else
		for (uint32_t i = 1; i < 16; ++i)
			at = now - g_zp.tab_use[i] > now - g_zp.tab_use[at] ?
				     i :
				     /*
				      * (the oldest: the clock's wrap read as
				      * distances)
				      */
				     at;
	g_zp.tab_h[at] = h, g_zp.tab_id[at] = id, g_zp.tab_use[at] = now;
	g_zp.st.ids++;
	return id;
}

/*
 * the read set's id for a draw of `nst` stages: made again only when g_zgen,
 * the lights' structure or nst moved
 */
static uint16_t zp_rset(uint32_t nst)
{
	if (g_zp.rs.ok && g_zp.rs.zgen == g_zgen && g_zp.rs.lgen == g_lgen &&
	    g_zp.rs.nst == nst)
		return g_zp.rs.id;
	g_zp.rs.h = zp_rhash(nst);
	g_zp.rs.id = zp_intern(g_zp.rs.h);
	g_zp.rs.zgen = g_zgen, g_zp.rs.lgen = g_lgen, g_zp.rs.nst = nst,
	g_zp.rs.ok = 1;
	g_zp.st.refreshes++;
	g_z4h.st.rmade++;
	return g_zp.rs.id;
}

void d3d8_zone4_test_rset(uint32_t *zgen, uint32_t *id, uint64_t *hash)
{
	uint32_t nst = 0;

	while (nst < 8 && g_dev.cur.tss[nst][1] != 1)
		nst++;
	*id = zp_rset(nst > 4 ? 4 : nst), *zgen = g_zgen, *hash = g_zp.rs.h;
}
uint64_t d3d8_zone4_test_rset_fresh(void)
{
	uint32_t nst = 0;

	while (nst < 8 && g_dev.cur.tss[nst][1] != 1)
		nst++;
	return zp_rhash(nst > 4 ? 4 : nst);
}
uint32_t d3d8_zone4_test_texgen(uint32_t iface)
{
	const Obj *o = obj(iface);

	return o ? o->gen : 0;
}

/*
 * V: what the body sets by value for each submesh, and the primitive type,
 * packed (cull 8 bits, alpha test, blend, z write, normalize, stage 0's two
 * address modes 8 bits each as build_draw casts them, the primitive type) and
 * the z bias (32 bits)
 */
static inline void zp_vword(const State *s, uint32_t prim, uint32_t *v0,
			    uint32_t *v1)
{
	*v0 = ((g_hoist_mut & 1u) ? 0u : (s->rs[22] & 0xFFu)) |
	      (s->rs[15] != 0) << 8 | (s->rs[27] != 0) << 9 |
	      (s->rs[14] != 0) << 10 | (s->rs[143] != 0) << 11 |
	      (s->tss[0][13] & 0xFFu) << 12 | (s->tss[0][14] & 0xFFu) << 20 |
	      (prim & 15u) << 28;
	*v1 = s->rs[47];
}
void d3d8_zone4_test_vword(uint32_t prim, uint32_t *v0, uint32_t *v1)
{
	zp_vword(&g_dev.cur, prim, v0, v1);
}
static inline uint32_t zp_tgen(uint32_t iface);
int d3d8_zone4_test_tag(uint32_t prim, uint32_t count, struct ZpWay *out)
{
	const State *s = &g_dev.cur;
	uint32_t nst = 0;

	while (nst < 8 && s->tss[nst][1] != 1)
		nst++;
	memset(out, 0, sizeof(*out));
	if (nst > 4)
		return -1;
	zp_vword(s, prim, &out->v0, &out->v1);
	out->rset = zp_rset(nst), out->tex0 = s->tex[0], out->vb = s->stream[0],
	out->count = count;
	for (uint32_t i = 0; i < nst; ++i)
		out->tg[i] = zp_tgen(s->tex[i]);
	return (int)nst;
}

/* the stage's texture generation as the way holds it (0: no object) */
static inline uint32_t zp_tgen(uint32_t iface)
{
	const Obj *o = obj(iface);

	return o ? o->gen : 0;
}

/*
 * the front's gates: the first that holds (the [gxzone4h] line's index), -1
 * none
 */
static int z4h_gate(void)
{
	if (g_state_touch || g_dev.rec || g_gpu_skip || g_cap || gpu_sites() ||
	    gfx_profiling || g_chars_scope > 0 || g_z4h.z3c || g_ub_cand >= 0 ||
	    !g_zone_fn)
		return g_state_touch	 ? 0 :
		       g_dev.rec	 ? 1 :
		       g_gpu_skip	 ? 2 :
		       g_cap		 ? 3 :
		       gpu_sites()	 ? 4 :
		       gfx_profiling	 ? 5 :
		       g_chars_scope > 0 ? 6 :
		       g_z4h.z3c	 ? 7 :
		       g_ub_cand >= 0	 ? 8 :
					   9;
	return -1;
}
/*
 * the front's target: a target, no fade's write rectangle known, not a shrunk
 * or edge-noted one
 */
static int z4h_target_ok(void)
{
	Obj *rt = obj(g_dev.rt);
	Obj *tc = rt && rt->container ? obj(rt->container) : NULL;
	Obj *wt = g_fade_scissor ? wr_target() : NULL;

	return !(!rt || (tc && (tc->edge0 || tc->shrunk)) ||
		 (wt && wt->wr_known));
}
/*
 * the dry check of the hold (FFXI_GX_ZPKT_DRY=N, one hit in N that used it):
 * what it holds asked again and compared
 */
static void zh_dry(const GfxDraw *hd)
{
	(void)hd;
	int bad = z4h_gate() >= 0 || !z4h_target_ok() ||
		  z4h_menus_pre() != g_zh.menus;
	if (g_zh.st_ok) {
		struct ZsTarget t;

		zs_target(&t);
		bad |= t.c != g_zh.st.c || t.face != g_zh.st.face ||
		       t.level != g_zh.st.level || t.large != g_zh.st.large ||
		       t.ds_ok != g_zh.st.ds_ok || t.bb != g_zh.st.bb;
	}
	if (g_zh.targets) {
		GfxTex *c, *z;
		uint32_t cf, cl;

		targets_of(&c, &cf, &cl, &z);
		bad |= c != g_targets.c || cf != g_targets.cf ||
		       cl != g_targets.cl || z != g_targets.z;
	}
	if (g_zh.mark_ok)
		bad |= z4h_marked(8) != g_zh.mark;
	g_zq.st.hold_dry++;
	g_zq.st.hold_dry_different += (uint64_t)bad;
}

/*
 * --- the hoist's front, shared by both modes: the gates, the draw's shape, the
 * target, the world-view, the prelude (the draw entered as the whole path
 * enters one) and the menus. 1 passed; 0 refused (counted), `t0` the clock's
 * start (0 untimed)
 */
static int z4h_front(uint32_t prim, uint32_t count, uint32_t *n_out,
		     const float **wv_out, uint64_t *t0_out)
{
	g_z4h.pend_valid = 0, g_z4h.pre.valid = 0, g_z4h.dry_now = 0,
	g_z4h.pend.way = NULL;
	if (!g_z4h.on || !g_z4h.fn)
		return 0;
	*t0_out = g_z4h.timed ? gfx_now_ns() : 0;
	State *s = &g_dev.cur;

	g_z4h.st.tried++;
	if (g_z4h.z3c < 0) {
		const char *e = getenv("FFXI_GX_ZONE3_CENSUS");

		g_z4h.z3c = e && *e && *e != '0';
	}
	/*
	 * the gates, the target's and the menus' part held for the segment:
	 * asked at its first hit, held while nothing that writes what they read
	 * has come (g_zseg) and the segment is open
	 */
	const int hold = (g_zq.fast & 16u) != 0;
	const uint32_t seg0 = g_zseg;
	int held = hold && zh_now() && g_zq.open;
	/* (the gates and the target asked at this hit, under seg0) */
	const int checked = !held;

	g_zh.dry_due = held && g_zq.dry_every &&
		       ++g_zh.dry_tick >= g_zq.dry_every;
	if (g_zh.dry_due)
		g_zh.dry_tick = 0;
	if (!held) {
		const int gate = z4h_gate();

		if (gate >= 0) {
			/*
			 * (by gate: the first that holds, counted: the
			 * [gxzone4h] line names them)
			 */
			g_z4h.st.gates[gate]++;
			return z4h_refuse(Z4H_GATE);
		}
	}
	const uint32_t n = prim_vertices(prim, count);
	Obj *vb = obj(s->stream[0]);

	if (!n || (prim != 4 && prim != 5) || s->vs != 0x152u || s->ps ||
	    s->stride[0] != 36 || !vb || vb->kind != O_VB || !vb->mem ||
	    vb->water || (vb->usage & 0x200u /* D3DUSAGE_DYNAMIC */))
		return z4h_refuse(Z4H_SHAPE);
	if (!held && !z4h_target_ok())
		return z4h_refuse(Z4H_TARGET);
	const float *wv = z4h_wv();
	{
		int zero;

		if (hold && g_zh.wv_ok && g_zh.wv_serial == g_z4h.wvc.serial)
			/*
			 * (16: the world-view's zero check held by its serial:
			 * z4h_wv alone writes it, the serial moved)
			 */
			zero = g_zh.wv_zero;
		else {
			zero = 1;
			for (int k = 0; k < 16 && zero; ++k)
				zero = wv[k] == 0.0f;
			if (hold)
				g_zh.wv_zero = zero,
				g_zh.wv_serial = g_z4h.wvc.serial,
				g_zh.wv_ok = 1;
		}
		if (zero)
			return z4h_refuse(Z4H_ZERO);
	}
	host_draw_enter();
	WORLD_FLUSH();
	UI_FLUSH(D3D8_UB_DRAW);
	/*
	 * (a flush above wrote what the hold read: the menus' part asked again;
	 * the next hit asks every gate)
	 */
	if (held && !zh_now())
		held = 0, g_zh.dry_due = 0;
	const int menus = held ? g_zh.menus : z4h_menus_pre();

	if (!(menus == 2 ? z4h_menus_hit() : menus))
		return z4h_refuse(Z4H_MENUS);
	if (hold && checked && g_zseg == seg0) {
		/*
		 * (16) the hold made: the gates and the target passed under
		 * this g_zseg (no flush wrote since), the menus' part as asked;
		 * the scene's target, the targets and the probes' mark asked at
		 * their first use under it
		 */
		g_zh.ok = 1, g_zh.seg = g_zseg, g_zh.menus = menus,
		g_zh.st_ok = 0, g_zh.targets = 0, g_zh.mark_ok = 0;
	}
	g_zq.st.gates_held += (uint64_t)held;
	*n_out = n, *wv_out = wv;
	return 1;
}

/*
 * the hoist's back half, shared: the draw's own values and lights, the game's
 * hidden shadow, the scene's steady state, the dry check's draw, then the back
 * end's run (the S-key's mode runs the record named by its key, the way's mode
 * the record in hand) and the note a draw made owes d3d8.c
 */
static int z4h_tail(GfxDraw *hd, const struct GfxNative *zone, const float *wv,
		    uint32_t n, uint32_t prim, uint64_t pkey, void *rec,
		    uint64_t t0)
{
	const State *s = &g_dev.cur;

	z4h_values(hd, s, wv);
	if (game_shadow_hidden(hd))
		return z4h_refuse(Z4H_SHADOW);
	if (!z4h_scene(hd, 0))
		return z4h_refuse(Z4H_SCENE);
	if (g_z4h.dry_every && ++g_z4h.dry_tick >= g_z4h.dry_every) {
		/*
		 * a dry check's draw: the whole path draws; what the hoist
		 * would have noted is made first, kept, and taken back, to be
		 * compared with what the whole path's note did
		 * (d3d8_host_draw's end)
		 */
		g_z4h.dry_tick = 0;
		for (int k = 0; k < 3; ++k) {
			if (!g_z4h.snap[k])
				g_z4h.snap[k] = malloc(sizeof(struct Z4hSnap));
			if (!g_z4h.snap[k])
				return z4h_refuse(Z4H_DRY);
		}
		z4h_snap(g_z4h.snap[0]);
		z4h_note(hd, n);
		z4h_snap(g_z4h.snap[1]);
		z4h_unsnap(g_z4h.snap[0]);
		g_z4h.dry_now = 1, g_z4h.reached = 0, g_z4h.dry_have_real = 0,
		g_z4h.dry_pkey = pkey;
		g_z4h.pend.dry = 1;
		g_z4h.dry_way = rec != NULL;
		if (rec) {
			g_z4h.dry_nst = g_z4h.pend.nst;
			g_z4h.dry_fresh = zp_rhash(g_z4h.pend.nst);
			g_z4h.dry_owner = zone->owner,
			g_z4h.dry_list = zone->list,
			g_z4h.dry_nverts = zone->nverts;
		}
		return z4h_refuse(Z4H_DRY);
	}
	apply_targets();
	g_merge.on = 0;
	g_merge.stride = 0;
	if (!(rec ? g_z4h.fn->way_run(hd, zone, rec, prim, n) :
		    g_z4h.fn->run(hd, zone, pkey, prim, n))) {
		g_z4h.st.run_refused++;
		return z4h_refuse(Z4H_DEVICE);
	}
	z4h_note(hd, n);
	g_draw_zone = 0;
	g_z4h.pend_valid = 0;
	g_z4h.pre.valid = 0;
	g_z4h.st.hits++;
	if (t0)
		g_z4h.st.drawn_ns += gfx_now_ns() - t0;
	return 1;
}

/*
 * the hoist's back half for the runtime: z4h_tail's steps (the draw's own
 * values with the lights' copy, the game's hidden shadow, the scene's steady
 * state, the dry checks), then the runtime's hit (pkt_run) in place of the back
 * end's run; a record without lists runs the way's own run (way_run). The
 * runtime's dry check (FFXI_GX_ZPKT_DRY=N): its draw's state sent and compared
 * by the back end, the segment closed, then the hoist's dry draw (the whole
 * path, its books compared with the note's)
 */
static int z4h_tail_pkt(GfxDraw *hd, const struct GfxNative *zone,
			const float *wv, uint32_t n, uint32_t prim,
			uint64_t pkey, void *rec, uint64_t t0)
{
	HC_BEGIN(WL_HC_ZTAIL);
	const State *s = &g_dev.cur;

	g_zq.st.tried++;
	z4h_values(hd, s, wv);
	if (game_shadow_hidden(hd))
		return z4h_refuse(Z4H_SHADOW);
	if (!z4h_scene(hd, 0))
		return z4h_refuse(Z4H_SCENE);
	if (g_zh.dry_due && zh_now())
		/* (the dry check: the hold against its gates asked again) */
		zh_dry(hd);
	g_zh.dry_due = 0;
	struct D3d8PktIds ids = { g_z4h.wvc.serial, zq_pass(), s->rs[47],
				  g_lval + g_lc_view_gen + g_lc_epoch, 0 };
	const int zdry = g_zq.dry_every && ++g_zq.dry_tick >= g_zq.dry_every;

	if (zdry) {
		g_zq.dry_tick = 0;
		ids.dry = (++g_zq.dry_n & 1u) ? 1u : 2u;
		apply_targets();
		g_merge.on = 0;
		g_merge.stride = 0;
		(void)g_z4h.fn->pkt_run(hd, zone, rec, prim, n, &ids);
		g_zq.open = 0; /* (the back end closed it) */
		zseg_forget();
		zd_settle();
		g_zq.st.dry++;
	}
	if (zdry || (g_z4h.dry_every && ++g_z4h.dry_tick >= g_z4h.dry_every)) {
		g_z4h.dry_tick = 0;
		for (int k = 0; k < 3; ++k) {
			if (!g_z4h.snap[k])
				g_z4h.snap[k] = malloc(sizeof(struct Z4hSnap));
			if (!g_z4h.snap[k])
				return z4h_refuse(Z4H_DRY);
		}
		z4h_snap(g_z4h.snap[0]);
		z4h_note(hd, n);
		z4h_snap(g_z4h.snap[1]);
		z4h_unsnap(g_z4h.snap[0]);
		g_z4h.dry_now = 1, g_z4h.reached = 0, g_z4h.dry_have_real = 0,
		g_z4h.dry_pkey = pkey;
		g_z4h.pend.dry = 1;
		g_z4h.dry_way = 1;
		g_z4h.dry_nst = g_z4h.pend.nst;
		g_z4h.dry_fresh = zp_rhash(g_z4h.pend.nst);
		g_z4h.dry_owner = zone->owner, g_z4h.dry_list = zone->list,
		g_z4h.dry_nverts = zone->nverts;
		return z4h_refuse(Z4H_DRY);
	}
	z4h_targets();
	g_merge.on = 0;
	g_merge.stride = 0;
	HC_END(WL_HC_ZTAIL);
	HC_BEGIN(WL_HC_ZRUN);
	int r = g_z4h.fn->pkt_run(hd, zone, rec, prim, n, &ids);

	HC_END(WL_HC_ZRUN);
	if (r < 0) {
		g_zq.st.nolists++;
		g_zq.open = 0;
		zseg_forget();
		zd_settle();
		r = g_z4h.fn->way_run(hd, zone, rec, prim, n);
	} else if (r > 0)
		g_zq.open = 1, g_zq.kind = 0, g_zq.st.drawn++, HC_DRAWN();
	else
		g_zq.open = 0, g_zq.st.refused++, zseg_forget(), zd_settle();
	if (!r) {
		g_z4h.st.run_refused++;
		return z4h_refuse(Z4H_DEVICE);
	}
	HC_BEGIN(WL_HC_ZNOTE);
	if (g_zq.open && !(g_hoist_mut & 16u)) {
		/*
		 * (the note with its counts accumulated, added at the segment's
		 * exit or a reader: the menus', the probes' and the scene's
		 * steps per hit, as z4h_note's, their order with the floats of
		 * the sun's votes kept)
		 */
		z4h_menus_note();
		z4h_probe_note(hd);
		g_count_acc_draws++, g_count_acc_verts += n;
		z4h_scene(hd, 1);
	} else
		z4h_note(hd, n);
	g_draw_zone = 0;
	g_z4h.pend_valid = 0;
	g_z4h.pre.valid = 0;
	g_z4h.st.hits++;
	if (t0) {
		const uint64_t dt = gfx_now_ns() - t0;

		g_z4h.st.drawn_ns += dt;
		if (g_zq.open)
			g_zq.st.drawn_ns += dt, g_zq.st.timed++;
	}
	HC_END(WL_HC_ZNOTE);
	return 1;
}

/*
 * the body's hook: a hit drawn here (1), else the caller draws as ever (0) with
 * the S-key kept for the whole path to bind
 */
int d3d8_host_zone4_draw(uint32_t prim, uint32_t count)
{
	uint32_t n = 0;
	const float *wv = NULL;
	uint64_t t0 = 0;

	if (!z4h_front(prim, count, &n, &wv, &t0))
		return 0;
	State *s = &g_dev.cur;
	Obj *vb = obj(s->stream[0]);
	/*
	 * the Z1 lookup the whole path would make (past every return that draws
	 * nothing): once, for either path
	 */
	const struct GfxNative *zone =
		g_zone_fn(vb->guest, vb->mem, vb->size, 0, prim, count);
	g_z4h.pre.valid = 1;
	g_z4h.pre.zone = zone;
	if (!zone)
		return z4h_refuse(Z4H_NOZONE);
	uint32_t nst = 0;

	while (nst < 8 && s->tss[nst][1] != 1)
		nst++;
	if (nst > 4)
		return z4h_refuse(Z4H_STAGES);
	GfxDraw *hd = &g_hd;

	hd->native = zone, hd->prim = prim, hd->count = count;
	const uint64_t skey = z4h_skey(s, zone),
		       tsig = z4h_textures(s, nst, hd);
	g_z4h.pend.skey = skey, g_z4h.pend.tsig = tsig, g_z4h.pend.dry = 0,
	g_z4h.pend_valid = 1;
	uint64_t pkey = 0;
	const int found = g_z4h.fn->find(skey, tsig, hd, &pkey);

	if (found <= 0) {
		g_z4h.st.find_miss++;
		return z4h_refuse(found < 0 ? Z4H_TEXTURE : Z4H_NOKEY);
	}
	return z4h_tail(hd, zone, wv, n, prim, pkey, NULL, t0);
}

/*
 * the way's hook: the body's submesh k of the model m. A hit finds its record
 * with no hash: the pair's way under the tag, the handle's one compare, a
 * texture generation a stage. A miss leaves the way for the whole path to bind.
 * The whole path asks Z1 for itself (a hit does not: the record names its Z1
 * entry); the gates are the S-key mode's, at every draw
 */
#if defined(XI_HITCLOCK_PROBES)
static inline int zone4_way_body(uint32_t prim, uint32_t count,
				 struct ZpModel *m, uint32_t k)
#else
int d3d8_host_zone4_way(
	uint32_t prim, uint32_t count, struct ZpModel *m,
	uint32_t k) /* (no probes: the body is the function, as before) */
#endif
{
	if (!d3d8_zone4_ways_on())
		return d3d8_host_zone4_draw(prim, count);
	uint32_t n = 0;
	const float *wv = NULL;
	uint64_t t0 = 0;

	HC_BEGIN(WL_HC_ZFRONT);
	const int front = z4h_front(prim, count, &n, &wv, &t0);

	HC_END(WL_HC_ZFRONT);
	if (!front)
		return 0;
	HC_BEGIN(WL_HC_ZWAY);
	State *s = &g_dev.cur;
	uint32_t nst = 0;

	while (nst < 8 && s->tss[nst][1] != 1)
		nst++;
	if (nst > 4)
		return z4h_refuse(Z4H_STAGES);
	if (!m || k >= m->nsub)
		return z4h_refuse(Z4H_NOMODEL);
	uint32_t v0, v1;

	zp_vword(s, prim, &v0, &v1);
	const uint16_t rset = zp_rset(nst);
	/*
	 * (the ids wrapped at this refresh, after the body found the model
	 * under the epoch before: its ways' ids are the old numbering's, and a
	 * new value given an old number would match a way bound under another
	 * value. Emptied here, one compare a draw)
	 */
	if (m->epoch != g_zp.models.epoch && !(g_hoist_mut & ZPM_EPOCH_OUT))
		zp_model_reset(&g_zp.models, m);
	struct ZpWay *pair = zp_pair(m, k);
	const uint32_t tex0 = s->tex[0], vbh = s->stream[0];
	struct D3d8Z4Pend *p = &g_z4h.pend;

	p->skey = p->tsig = 0, p->dry = 0, p->way = NULL, p->nst = (uint8_t)nst;
	p->tag = (struct ZpWay){ .v0 = v0,
				 .v1 = v1,
				 .tex0 = tex0,
				 .vb = vbh,
				 .count = count,
				 .rset = rset };
	int sel = -1;

	for (int j = 0; j < 2; ++j) {
		const struct ZpWay *w = &pair[j];

		if (w->slot && w->v0 == v0 && w->v1 == v1 && w->rset == rset &&
		    w->tex0 == tex0 && w->vb == vbh && w->count == count) {
			sel = j;
			break;
		}
	}
	uint8_t *mru = zp_mru(m, k);

	p->mru = mru;
	if (sel < 0) {
		/*
		 * (first sight under this tag: the way a binding goes into is
		 * an empty or given-up one, else the one not used last)
		 */
		const int dead0 = !pair[0].slot ||
				  !zp_get(&g_zptab, pair[0].slot, pair[0].rgen);
		const int dead1 = !pair[1].slot ||
				  !zp_get(&g_zptab, pair[1].slot, pair[1].rgen);
		p->which = (uint8_t)(dead0 ? 0 : dead1 ? 1 : (*mru ^ 1u));
		p->way = &pair[p->which];
		g_z4h.pend_valid = 1;
		g_z4h.st.find_miss++;
		return z4h_refuse(Z4H_NOWAY);
	}
	p->which = (uint8_t)sel, p->way = &pair[sel];
	g_z4h.pend_valid = 1;
	struct ZpWay *w = &pair[sel];
	void *rec = zp_get(&g_zptab, w->slot, w->rgen);

	if (!rec) {
		g_z4h.st.find_miss++;
		return z4h_refuse(Z4H_STALE);
	}
	if (!(g_hoist_mut & ZPM_TEXGEN_OUT))
		for (uint32_t i = 0; i < nst; ++i)
			if (zp_tgen(s->tex[i]) != w->tg[i]) {
				g_z4h.st.find_miss++;
				return z4h_refuse(Z4H_TEXGEN);
			}
	GfxDraw *hd = &g_hd;
	uint64_t pkey = 0;
	const void *owner = NULL;

	if (g_z4h.fn->way_find(rec, hd, &pkey, &owner) <= 0 || !owner) {
		g_z4h.st.find_miss++;
		return z4h_refuse(Z4H_NOKEY);
	}
	const struct GfxNative *zone;

	if ((g_zq.fast & 4u) && g_zone_native_lean)
		zone = g_zone_native_lean(owner),
		/* (the packet in the entry's own fields) */
			g_zq.st.native_lean++;
	else
		zone = g_zone_native(owner);
	if (!zone)
		return z4h_refuse(Z4H_NOZONE);
	for (uint32_t i = 0; i < 8; ++i)
		hd->tex[i] = NULL;
	for (uint32_t i = 0; i < nst; ++i) {
		/*
		 * (what texture_for_draw returns for a texture with nothing to
		 * upload: a texture written since has another generation, and
		 * one still dirty is refused here for the whole path to upload)
		 */
		const Obj *t = obj(s->tex[i]);

		if (!t || !t->gpu ||
		    (t->kind != O_TEXTURE && t->kind != O_CUBE))
			continue;
		if (t->dirty)
			return g_z4h.st.find_miss++, z4h_refuse(Z4H_TEXGEN);
		hd->tex[i] = t->repl ? t->repl : t->gpu;
	}
	hd->native = zone, hd->prim = prim, hd->count = count;
	/*
	 * (a hit that is drawn ends the pending bind itself; a draw refused
	 * below goes the whole path, which binds this way again: the dry
	 * check's, where it finds the record it named, or a record the back
	 * end's refusal made again)
	 */
	p->way = w;
	*mru = (uint8_t)sel;
	HC_END(WL_HC_ZWAY);
	if (g_zq.armed && g_zq.mode == 2 && g_z4h.fn->pkt_run)
		return z4h_tail_pkt(hd, zone, wv, n, prim, pkey, rec, t0);
	return z4h_tail(hd, zone, wv, n, prim, pkey, rec, t0);
}
#if defined(XI_HITCLOCK_PROBES)
/*
 * (FFXI_WII_HITCLOCK=1) the hit's entry and exit around the body: one hit in N
 * sampled, kept where the runtime drew it
 */
int d3d8_host_zone4_way(uint32_t prim, uint32_t count, struct ZpModel *m,
			uint32_t k)
{
	HC_HIT_BEGIN(WL_HC_KIND_ZONE);
	const int r = zone4_way_body(prim, count, m, k);

	HC_HIT_END(WL_HC_KIND_ZONE);
	return r;
}
#endif

/*
 * the whole path's end for a draw a way was left for: the record it found,
 * bound. `old`: the record the way named under this very tag, if it is still
 * alive; `same_gens`: the stages' generations are those it was bound under
 * (else the textures moved: not a conflict)
 */
void *d3d8_zone4_way_old(const struct D3d8Z4Pend *p, int *same_gens)
{
	*same_gens = 0;
	if (!p->way || !p->way->slot)
		return NULL;
	const struct ZpWay *w = p->way;

	if (w->v0 != p->tag.v0 || w->v1 != p->tag.v1 ||
	    w->rset != p->tag.rset || w->tex0 != p->tag.tex0 ||
	    w->vb != p->tag.vb || w->count != p->tag.count)
		return NULL;
	void *rec = zp_get(&g_zptab, w->slot, w->rgen);

	if (!rec)
		return NULL;
	int same = 1;

	for (uint32_t i = 0; i < p->nst && i < 4; ++i)
		same &= w->tg[i] == zp_tgen(g_dev.cur.tex[i]);
	*same_gens = same;
	return rec;
}

void d3d8_zone4_way_bind(const struct D3d8Z4Pend *p, uint32_t slot)
{
	struct ZpWay *w = p->way;

	if (!w || !slot)
		return;
	if (w->slot) {
		const int same_tag =
			w->v0 == p->tag.v0 && w->v1 == p->tag.v1 &&
			w->rset == p->tag.rset && w->tex0 == p->tag.tex0 &&
			w->vb == p->tag.vb && w->count == p->tag.count;
		if (!same_tag && zp_get(&g_zptab, w->slot, w->rgen))
			/*
			 * (a live binding under another tag given up for this
			 * one)
			 */
			g_zp.st.evicted++;
		else if (same_tag)
			g_zp.st.rebound++;
	}
	w->v0 = p->tag.v0, w->v1 = p->tag.v1, w->tex0 = p->tag.tex0,
	w->vb = p->tag.vb, w->count = p->tag.count, w->rset = p->tag.rset;
	w->slot = (uint16_t)slot;
	w->rgen = g_zptab.gen[slot];
	for (uint32_t i = 0; i < 4; ++i)
		w->tg[i] = i < p->nst ? zp_tgen(g_dev.cur.tex[i]) : 0;
	if (p->mru)
		*p->mru = p->which;
	g_zp.st.bound++;
}

/*
 * the whole path's end (d3d8_host_draw): a dry check's draw compared with the
 * hoist's partial packet and note
 */
static void z4h_dry_finish(void)
{
	struct D3d8Z4HStats *st = &g_z4h.st;

	g_z4h.dry_now = 0;
	if (!g_z4h.reached || !g_z4h.dry_have_real || !g_z4h.snap[2]) {
		/*
		 * (the whole path did not reach the back end's key: refused
		 * before it)
		 */
		st->dry_unbound++;
		return;
	}
	const GfxDraw *r = &g_draw;
	const GfxDraw *h = &g_hd;
	char first[200] = "";
	unsigned int ndiff = 0;
#define Z4H_DIFF(cond, name)                                                \
	do {                                                                \
		if (cond) {                                                 \
			ndiff++;                                            \
			if (!first[0])                                      \
				snprintf(first, sizeof(first), "%s", name); \
		}                                                           \
	} while (0)
	Z4H_DIFF(g_z4h.dry_pkey != g_z4h.dry_real,
		 g_z4h.dry_way ?
			 "the packet key (the way's tag is incomplete)" :
			 "the packet key (the S-key is incomplete)");
	if (g_z4h.dry_way) {
		/*
		 * the read set made fresh against the cached id's, and the Z1
		 * entry the record names against the one the whole path's
		 * lookup gave
		 */
		const int stale = g_z4h.dry_fresh != g_zp.rs.h;
		const int z1 = !r->native ||
			       r->native->owner != g_z4h.dry_owner ||
			       r->native->list != g_z4h.dry_list ||
			       r->native->nverts != g_z4h.dry_nverts;
		Z4H_DIFF(
			stale,
			"the read set's cached id (a store it reads did not move g_zgen)");
		Z4H_DIFF(z1, "the Z1 entry the way's record names");
		st->dry_rset_stale += stale;
		st->dry_z1 += z1;
	}
	Z4H_DIFF(memcmp(&r->vs, &h->vs, sizeof(r->vs)), "the vertex key");
	Z4H_DIFF(memcmp(&r->fs, &h->fs, sizeof(r->fs)), "the fragment key");
	Z4H_DIFF(memcmp(&r->pipe, &h->pipe, sizeof(r->pipe)), "the blend key");
	Z4H_DIFF(memcmp(&r->depth, &h->depth, sizeof(r->depth)),
		 "the depth key");
	for (int i = 0; i < 8; ++i)
		Z4H_DIFF(r->tex[i] != h->tex[i], "a stage's texture");
	Z4H_DIFF(memcmp(r->u.wv, h->u.wv, 64) || memcmp(r->proj, h->proj, 64),
		 "the world-view or projection");
	Z4H_DIFF(memcmp(r->vp, h->vp, sizeof(r->vp)) ||
			 memcmp(r->scissor, h->scissor, sizeof(r->scissor)),
		 "the viewport or scissor");
	Z4H_DIFF(memcmp(r->u.params, h->u.params, 16) ||
			 memcmp(r->u.params2, h->u.params2, 4),
		 "the fog's or the alpha reference's values");
	Z4H_DIFF(memcmp(r->u.ambient, h->u.ambient, 16) ||
			 memcmp(r->u.tfactor, h->u.tfactor, 16) ||
			 memcmp(r->u.fogcolor, h->u.fogcolor, 16),
		 "the ambient, texture factor or fog colour");
	Z4H_DIFF(memcmp(r->u.mat_d, h->u.mat_d, 16) ||
			 memcmp(r->u.mat_a, h->u.mat_a, 16) ||
			 memcmp(r->u.mat_s, h->u.mat_s, 16) ||
			 memcmp(r->u.mat_e, h->u.mat_e, 16),
		 "the material");
	{
		const uint32_t nl = r->vs.nlights > GFX_NLIGHTS ? GFX_NLIGHTS :
								  r->vs.nlights;
		for (uint32_t i = 0; i < nl; ++i)
			Z4H_DIFF(memcmp(&r->u.light[i], &h->u.light[i],
					sizeof(r->u.light[i])),
				 "a light");
	}
	Z4H_DIFF(zone4_lskey(r) != zone4_lskey(h), "the light set's key");
	{
		z4h_snap(g_z4h.snap[2]);
		const struct Z4hSnap *a = g_z4h.snap[1];
		const struct Z4hSnap *b = g_z4h.snap[2];

		Z4H_DIFF(a->draws != b->draws || a->verts != b->verts,
			 "the draw and vertex counts");
		Z4H_DIFF(memcmp(&a->scene, &b->scene, sizeof(a->scene)),
			 "the scene's books (g_scene)");
		Z4H_DIFF(memcmp(&a->sunv, &b->sunv, sizeof(a->sunv)),
			 "the sun's votes (g_sunv)");
		Z4H_DIFF(memcmp(&a->stretch, &b->stretch, sizeof(a->stretch)),
			 "the back buffer's stretch (g_bb_stretch)");
		Z4H_DIFF(memcmp(&a->uic, &b->uic, sizeof(a->uic)) ||
				 a->ui_hold != b->ui_hold ||
				 a->ui_push_draws != b->ui_push_draws ||
				 a->ui_depth_kept != b->ui_depth_kept ||
				 a->ui_direct_dead != b->ui_direct_dead ||
				 a->ui_composited != b->ui_composited,
			 "the menus' counts, guards or hold (g_uic)");
		Z4H_DIFF(
			memcmp(a->unread, b->unread, sizeof(a->unread)),
			"the probes' marks (Obj.unread) of the stages' textures or the target's");
	}
#undef Z4H_DIFF
	st->dry_compared++;
	if (ndiff) {
		if (!st->dry_different)
			snprintf(st->dry_first, sizeof(st->dry_first), "%s",
				 first);
		st->dry_different++;
	}
}
void d3d8_zone4_dry_pkey(uint64_t pkey, uint64_t bound)
{
	if (!g_z4h.dry_now)
		return;
	g_z4h.dry_real = pkey, g_z4h.dry_pkey = bound ? bound : g_z4h.dry_pkey,
	g_z4h.dry_have_real = 1, g_z4h.reached = 1;
}
