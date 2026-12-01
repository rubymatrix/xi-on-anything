/*
 * Included by d3d8.c on the Wii: the interface's quads as batches, and its
 * sprite and glyph writers.
 */

/*
 * --- the UI as batches, PS2-style ---
 * FFXI draws its interface one DrawPrimitiveUP quad at a time, 250-350 a
 * frame, flipping a few states between them. The PS2 sends the whole interface
 * as one packet.
 *
 * Here a quad whose state equals the pending batch's (render and stage states,
 * textures, viewport, texture matrices, targets, and the half of a tall
 * texture) is appended to it, joined by a zero-area triangle. Only consecutive
 * quads join, so the game's order holds. The batch goes out as one strip at
 * the next draw that cannot join, and before anything that could draw, read or
 * free what it uses (UI_FLUSH).
 *
 * A quad joins only where the per-quad path would not look at its vertices: no
 * render-target texture, followed target, aspect squeeze, pixel shader,
 * capture, GPU timing or occlusion probe. FFXI_UI_BATCH: 1 on the Wii, 0 for
 * the per-quad path. Counts go to the log every 600 frames.
 */
enum {
	/* (the longest runs in the console's traces: 50, 48, 36) */
	UB_QUADS = 128,
	UB_STRIDE = 28,
	UB_VERTS = 4 + 6 * (UB_QUADS - 1),
};
/*
 * the state a quad's draw is built from (build_draw, for pre-transformed
 * vertices with no shader)
 */
struct UbKey {
	uint32_t tex[8], vp[6];
	uint32_t tss[8][32];
	float texm[8][16]; /* D3DTS_TEXTURE0..7 */
	uint32_t rs[256];
};
static int g_ub_on = -1; /* the switch; -1 until read */
static struct {
	/*
	 * the batch's draw, built for its first quad (g_draw: no other is built
	 * while it waits)
	 */
	GfxDraw *d;
	uint32_t rt, ds,
		/*
		 * rhw: its vertices' (as the guest has it; one value for all)
		 */
		rhw;
	/* the half of its tall textures its v are in (0, 1), or 2: none */
	int half;
	uint32_t quads, verts;
	GfxTex *tc, *tz; /* the targets apply_targets gave its first quad */
	uint32_t tcf, tcl;
	struct UbKey key;
	/* (uipkt) g_ub_sgen when the state was last found to be the key's */
	uint32_t vgen;
	uint8_t v[UB_VERTS * UB_STRIDE];
} g_ub;
/* draw's quad, which may start a batch at its draw: its half; -1 none */
static int g_ub_cand = -1;
static struct D3d8UiBatchCounts g_ubc, g_ubc_logged;
static uint32_t g_ub_frames;
static int g_gpu_sites = -1; /* FFXI_GPU_TIMES */

static int gpu_sites(void)
{
	if (g_gpu_sites < 0)
		g_gpu_sites = getenv("FFXI_GPU_TIMES") &&
			      *getenv("FFXI_GPU_TIMES");
	return g_gpu_sites;
}

static int ub_on(void)
{
	if (g_ub_on < 0) {
		const char *e = getenv("FFXI_UI_BATCH");

		g_ub_on = !(e && e[0] == '0');
	}
	return g_ub_on;
}

void d3d8_ui_batch_counts(struct D3d8UiBatchCounts *out)
{
	*out = g_ubc;
	out->on = ub_on();
}

/*
 * render states build_draw reads only for 3D draws: RANGEFOGENABLE, LIGHTING,
 * FOGVERTEXMODE, COLORVERTEX, LOCALVIEWER, NORMALIZENORMALS, the material
 * sources
 */
static int ub_rs_unread(int i)
{
	return i == 48 || i == 137 || (i >= 140 && i <= 143) ||
	       (i >= 145 && i <= 148);
}

static void ub_key_fill(struct UbKey *k)
{
	const State *s = &g_dev.cur;

	memcpy(k->tex, s->tex, sizeof(k->tex));
	memcpy(k->vp, s->vp, sizeof(k->vp));
	memcpy(k->tss, s->tss, sizeof(k->tss));
	memcpy(k->texm, s->xf[16], sizeof(k->texm));
	memcpy(k->rs, s->rs, sizeof(k->rs));
}

/*
 * 0 when the current state is the key's, else why not (D3D8_UB_*): the stages
 * build_draw reads (up to the first disabled one, whose COLOROP is compared
 * too) and the render states it reads
 */
static int ub_key_differs(const struct UbKey *k)
{
	const State *s = &g_dev.cur;
	int n = 0;

	while (n < 8 && k->tss[n][1] != 1)
		n++;
	for (int i = 0; i < n; ++i)
		if (k->tex[i] != s->tex[i])
			return D3D8_UB_TEXTURE;
	if (memcmp(k->vp, s->vp, sizeof(k->vp)))
		return D3D8_UB_VIEWPORT;
	for (int i = 0; i < n; ++i)
		if (memcmp(k->tss[i], s->tss[i], sizeof(k->tss[i])) ||
		    memcmp(k->texm[i], s->xf[16 + i], sizeof(k->texm[i])))
			return D3D8_UB_STATE;
	if (n < 8 && s->tss[n][1] != 1)
		return D3D8_UB_STATE;
	if (memcmp(k->rs, s->rs, sizeof(k->rs)))
		for (int i = 0; i < 256; ++i)
			if (k->rs[i] != s->rs[i] && !ub_rs_unread(i))
				return D3D8_UB_STATE;
	return 0;
}

/*
 * --- uipkt: the interface's sprites and glyphs as native writers
 * -----------------------------------------------------------------------------
 * The native writers set the device's state as the COM setters do (the same
 * stores, through the same st_* helpers, the packet runtime's segment closed
 * first as the COM thunks' pre-hook closes it), but without moving g_ub_sgen,
 * and draw as DrawPrimitiveUP draws (draw_up: the glyph fix-ups, ub_quad's
 * refusals, ub_join, FFXI_UI_DIRECT's look). Their quad joins the pending batch
 * on an incremental key: if no other store was made since the state was last
 * found to be the key's (g_ub.vgen == g_ub_sgen) and the fields the native
 * setters store (UB_FAST_*) are the key's, the key's compare would find the
 * state the key's (the fields it reads that moved are those), so it is not
 * made; otherwise it is (ub_key_differs), and its answer is the join's.
 * g_uip.key: 0 the key's compare always (the game's quads and every native one
 * when off), 1 the incremental key for the native quads, 2 both, the compare's
 * answer taken and a disagreement counted (FFXI_UI_PKT=2).
 */
static int g_ub_native; /* inside d3d8_ui_draw */
static void zq_entry_hook(void);
static struct {
	int key, mut;
	struct D3d8UiPktStats st;
} g_uip;
static const uint8_t UB_FAST_RS[] = { 19, 20, 24, 27, 171 };
static const uint8_t UB_FAST_TSS0[] = { 1, 13, 14, 16, 17 };
static int ub_fast_rs(uint32_t i)
{
	for (unsigned int k = 0; k < sizeof(UB_FAST_RS); ++k)
		if (UB_FAST_RS[k] == i)
			return 1;
	return 0;
}
static int ub_fast_tss(uint32_t stage, uint32_t type)
{
	if (stage)
		return 0;
	for (unsigned int k = 0; k < sizeof(UB_FAST_TSS0); ++k)
		if (UB_FAST_TSS0[k] == type)
			return 1;
	return 0;
}
/*
 * 1: the state is the key's by the incremental rule (the key's compare would
 * answer 0); 0: not known
 */
static int ub_fast_same(void)
{
	const State *s = &g_dev.cur;
	const struct UbKey *k = &g_ub.key;

	if (g_ub.vgen != g_ub_sgen ||
	    (s->tex[0] != k->tex[0] && !(g_uip.mut & D3D8_UIP_MUT_KEY)))
		return 0;
	for (unsigned int i = 0; i < sizeof(UB_FAST_RS); ++i)
		if (s->rs[UB_FAST_RS[i]] != k->rs[UB_FAST_RS[i]])
			return 0;
	for (unsigned int i = 0; i < sizeof(UB_FAST_TSS0); ++i)
		if (s->tss[0][UB_FAST_TSS0[i]] != k->tss[0][UB_FAST_TSS0[i]])
			return 0;
	return 1;
}
/* the join's key: 0 the state is the batch's key's, else why not (D3D8_UB_*) */
static int ub_key_why(void)
{
	if (!g_ub_native || !g_uip.key)
		return ub_key_differs(&g_ub.key);
	const int fast = ub_fast_same();

	if (fast && g_uip.key == 1) {
		g_uip.st.fast++;
		return 0;
	}
	const int why = ub_key_differs(&g_ub.key);

	g_uip.st.full++;
	if (!why)
		g_ub.vgen = g_ub_sgen;
	if (fast && why)
		/*
		 * (FFXI_UI_PKT=2: the incremental key said the same where the
		 * compare did not)
		 */
		g_uip.st.key_wrong++;
	return why;
}

int d3d8_ui_pkt_ok(uint32_t dev)
{
	const Obj *o = obj(dev);

	return o && o->kind == O_DEVICE && !g_dev.rec && !g_cap &&
	       !gpu_sites() && !g_drawkinds && !g_call_trace && !g_up_trace &&
	       !g_ui_trace && !g_gpu_skip;
}
void d3d8_ui_pkt_key(int mode)
{
	g_uip.key = mode >= 0 && mode <= 2 ? mode : 0;
}
void d3d8_ui_pkt_stats(struct D3d8UiPktStats *out)
{
	*out = g_uip.st;
}
void d3d8_ui_test_mutation(uint32_t bits)
{
	g_uip.mut = (int)bits;
}
void d3d8_set_ui_trace(void (*fn)(int kind, uint32_t a, uint32_t b, uint32_t c,
				  uint32_t d))
{
	g_ui_trace = fn;
}

/*
 * the setters (d3d8_host_*'s stores, as the COM methods make them; the state
 * block case refused by d3d8_ui_pkt_ok); a store the incremental key does not
 * compare moves g_ub_sgen as any other store does
 */
static State *ui_target(void)
{
	zq_entry_hook();
	if (g_state_touch)
		g_state_touch();
	return &g_dev.cur;
}
void d3d8_ui_rs(uint32_t i, uint32_t v)
{
	if (i >= 256)
		return;
	State *s = ui_target();

	if (!ub_fast_rs(i))
		g_ub_sgen++;
	st_rs(s, i, v);
}
void d3d8_ui_tss(uint32_t stage, uint32_t type, uint32_t v)
{
	if (stage >= 8 || type >= 32)
		return;
	State *s = ui_target();

	if (!ub_fast_tss(stage, type))
		g_ub_sgen++;
	st_tss(s, stage, type, v);
}
void d3d8_ui_tex(uint32_t stage, uint32_t iface)
{
	if (stage >= 8)
		return;
	State *s = ui_target();

	if (stage)
		g_ub_sgen++;
	st_texture(s, stage, iface);
}
void d3d8_ui_vs(uint32_t handle)
{
	if (vs_of(handle)) {
		zq_entry_hook();
		/*
		 * (a declared shader's constants: d3d8_host_vs's loads; no
		 * interface quad has one)
		 */
		d3d8_host_vs(handle);
		return;
	}
	/* (the shader is not in the key: ub_quad reads it for each quad) */
	State *s = ui_target();

	s->vs = handle;
}
void d3d8_ui_draw(uint32_t data)
{
	zq_entry_hook();
	g_cap_esp = 0;
	g_ub_native = 1;
	draw_up(5 /* TRIANGLESTRIP */, 2, data, UB_STRIDE);
	g_ub_native = 0;
	g_uip.st.draws++;
}
void d3d8_ui_snap(struct D3d8UiSnap *out)
{
	const State *s = &g_dev.cur;

	memcpy(out->rs, s->rs, sizeof(out->rs));
	memcpy(out->tss, s->tss, sizeof(out->tss));
	memcpy(out->tex, s->tex, sizeof(out->tex));
	memcpy(out->vp, s->vp, sizeof(out->vp));
	memcpy(out->texm, s->xf[16], sizeof(out->texm));
	out->vs = s->vs;
	out->ps = s->ps;
}

/*
 * A DrawPrimitiveUP that may join a batch: an interface quad (a strip of two
 * triangles, XYZRHW DIFFUSE TEX1, one rhw for its four vertices: the back end
 * draws it flat, as it does a batch of them) that the per-quad path would draw
 * as it is. Returns the half of its tall textures its v are in (0, 1;
 * gfx_gx.c's rule, on the texture drawn: a texture pack's replacement, if it
 * has one), 2 for none, or -1: it cannot join.
 */
static int ub_quad(uint32_t prim, uint32_t count, uint32_t up_data,
		   uint32_t up_stride)
{
	const State *s = &g_dev.cur;

	if (prim != 5 || count != 2 || up_stride != UB_STRIDE ||
	    s->vs != 0x144 || s->ps || s->rs[8] != 3 /* SOLID */ || g_cap ||
	    gpu_sites() || g_gpu_skip || g_probe_sky)
		return -1;
	if (user32_ui_squeeze(g_dev.hwnd) < 1.0f ||
	    user32_ui_squeeze_y(g_dev.hwnd) < 1.0f || wr_target())
		return -1;
	uint32_t rhw = rd32(up_data + 12);

	if (rd32(up_data + UB_STRIDE + 12) != rhw ||
	    rd32(up_data + 2 * UB_STRIDE + 12) != rhw ||
	    rd32(up_data + 3 * UB_STRIDE + 12) != rhw)
		return -1;
	/* (read per quad by draw_packet even with stage 0 disabled) */
	const Obj *t0 = obj(s->tex[0]);

	if (t0 && (t0->usage & USAGE_RENDERTARGET))
		return -1;
	int half = 2;

	/* the stages up to the first disabled one */
	for (int i = 0; i < 8 && s->tss[i][1] != 1; ++i) {
		const Obj *t = obj(s->tex[i]);

		if (!t)
			continue;
		if ((t->usage & USAGE_RENDERTARGET) || t->width > 1024)
			return -1;
		/*
		 * the size of what is drawn: a replacement's own (a texture
		 * source's is not known here); one that may get a replacement
		 * at its upload, none
		 */
		uint32_t w = t->width, h = t->height;

		if (t->dirty && (g_npack || g_source))
			return -1;
		if (t->repl) {
			const PackEntry *e = (const PackEntry *)t->repl_entry;

			if (!e)
				return -1;
			w = e->rw;
			h = e->rh;
		}
		if (w > 1024)
			return -1;
		if (h > 1024 && half == 2 &&
		    !(g_ub_native && (g_uip.mut & D3D8_UIP_MUT_HALF))) {
			float lo = 1e30f, hi = -1e30f;

			for (uint32_t k = 0; k < 4; ++k) {
				float v =
					u2f(rd32(up_data + UB_STRIDE * k + 24));
				lo = v < lo ? v : lo, hi = v > hi ? v : hi;
			}
			half = hi <= 0.5f + 1e-4f ? 0 :
			       lo >= 0.5f - 1e-4f ? 1 :
						    -1;
			if (half < 0)
				/*
				 * (both halves: not drawn at all, as one quad)
				 */
				return -1;
		}
	}
	return half;
}

/* the quad drawn by d (built, its targets applied) starts a batch instead */
static void ub_begin(GfxDraw *d, uint32_t up_data, int half)
{
	g_ub.d = d;
	g_ub.rt = g_dev.rt, g_ub.ds = g_dev.ds, g_ub.half = half,
	g_ub.rhw = rd32(up_data + 12);
	g_ub.tc = g_targets.c, g_ub.tz = g_targets.z, g_ub.tcf = g_targets.cf,
	g_ub.tcl = g_targets.cl;
	ub_key_fill(&g_ub.key);
	g_ub.vgen = g_ub_sgen;
	memcpy(g_ub.v, GUEST_PTR(up_data), 4 * UB_STRIDE);
	g_ub.quads = 1;
	g_ub.verts = 4;
	g_ub_pending = 1;
}

static void ui_batch_flush(int why)
{
	if (!g_ub_pending)
		return;
	g_ub_pending = 0;
	zseg_forget(); /* (the back end's targets the batch's) */
	GfxDraw *d = g_ub.d;

	d->data[0] = g_ub.v;
	d->size[0] = g_ub.verts * UB_STRIDE;
	d->u.stride[0] = UB_STRIDE;
	d->prim = 5, d->count = g_ub.verts - 2;
	gfx_set_targets(g_ub.tc, g_ub.tcf, g_ub.tcl, g_ub.tz);
	g_targets.c = g_ub.tc, g_targets.z = g_ub.tz, g_targets.cf = g_ub.tcf,
	g_targets.cl = g_ub.tcl;
	g_z3c_serial++; /* (Z3's census: another draw) */
	gfx_draw(d);
	g_ubc.draws++;
	g_ubc.flushes[why]++;
	if (g_ub.quads > g_ubc.longest)
		g_ubc.longest = g_ub.quads;
}

static int ui_draw(GfxDraw *d, uint32_t prim, uint32_t count, uint32_t first,
		   uint32_t n, uint32_t up_data, uint32_t up_stride);

/*
 * The quad (ub_quad's half) joins the pending batch: 1 when it did (or
 * FFXI_UI_DIRECT does not draw it), 0 when it did not (the batch given to the
 * back end, if there was one)
 */
static int ub_join(uint32_t prim, uint32_t count, uint32_t up_data,
		   uint32_t up_stride, int half)
{
	if (!g_ub_pending)
		return 0;
	int why = 0;

	if (g_dev.rt != g_ub.rt || g_dev.ds != g_ub.ds)
		why = D3D8_UB_TARGET;
	else if (half != g_ub.half)
		why = D3D8_UB_TEXTURE;
	else if (rd32(up_data + 12) != g_ub.rhw)
		/*
		 * (another rhw: a batch of two would be drawn in perspective)
		 */
		why = D3D8_UB_STATE;
	else if (g_ub.quads >= UB_QUADS)
		why = D3D8_UB_FULL;
	else
		why = ub_key_why();
	if (why) {
		ui_batch_flush(why);
		return 0;
	}
	g_ubc.quads++;
	if (ui_direct() || ui_depth_off() || g_ui_frame_direct) {
		int kept = g_ui_depth_kept;

		if (!ui_draw(g_ub.d, prim, count, 0, 4, up_data, up_stride))
			/* (not drawn, as a quad on its own would not be) */
			return 1;
		if (g_ui_depth_kept != kept) {
			/*
			 * FFXI_UI_DEPTH's guard: the targets change from this
			 * quad on (apply_targets), so it starts a batch of its
			 * own with the same draw
			 */
			GfxDraw *d = g_ub.d;

			ui_batch_flush(D3D8_UB_GUARD);
			apply_targets();
			scene_note(d);
			ub_begin(d, up_data, half);
			return 1;
		}
	}
	scene_note(g_ub.d);
	uint8_t *o = g_ub.v + g_ub.verts * UB_STRIDE;

	memcpy(o, o - UB_STRIDE, UB_STRIDE); /* the batch's last vertex again */
	memcpy(o + UB_STRIDE, GUEST_PTR(up_data),
	       /* the quad's first: the join, two triangles of no area */
	       UB_STRIDE);
	memcpy(o + 2 * UB_STRIDE, GUEST_PTR(up_data), 4 * UB_STRIDE);
	g_ub.verts += 6, g_ub.quads++;
	g_ubc.joined++;
	return 1;
}

/* Present (after the flush): the counts to the log every 600 frames */
static void ui_batch_present(void)
{
	if (g_ub_on <= 0 || ++g_ub_frames % 600)
		return;
	struct D3d8UiBatchCounts c = g_ubc, p = g_ubc_logged;
	uint32_t f[D3D8_UB_REASONS];

	for (int k = 0; k < D3D8_UB_REASONS; ++k)
		f[k] = c.flushes[k] - p.flushes[k];
	rt_log("[recomp] d3d8: ui batch: 600 frames: quads %u (%.1f a frame), draws %u (%.1f a frame), joined %u, longest %u; flushes: draw %u, state %u, texture %u, viewport %u, target %u, full %u, present %u, clear %u, copy %u, lock %u, free %u, world %u, guard %u, other %u\n",
	       c.quads - p.quads, (double)(c.quads - p.quads) / 600.0,
	       c.draws - p.draws, (double)(c.draws - p.draws) / 600.0,
	       c.joined - p.joined, c.longest, f[D3D8_UB_DRAW],
	       f[D3D8_UB_STATE], f[D3D8_UB_TEXTURE], f[D3D8_UB_VIEWPORT],
	       f[D3D8_UB_TARGET], f[D3D8_UB_FULL], f[D3D8_UB_PRESENT],
	       f[D3D8_UB_CLEAR], f[D3D8_UB_COPY], f[D3D8_UB_LOCK],
	       f[D3D8_UB_FREE], f[D3D8_UB_WORLD], f[D3D8_UB_GUARD],
	       f[D3D8_UB_OTHER]);
	g_ubc_logged = c;
}
