/*
 * Included by d3d8.c: host-side state setters, ground shadow and zone draw
 * helpers, state save/diff, and (on the Wii) native draw groups.
 */

/*
 * --- stage B: the characters' walk's state and draws from the host
 * -----------------------------------------------------------------------------
 * The setters store what the COM setters store (into a state block being
 * recorded too), the values the host's words.
 */
void d3d8_host_rs(uint32_t i, uint32_t v)
{
	if (i >= 256)
		return;
	host_sync_worker();
	if (state_fast_ok() && g_dev.cur.rs[i] == v)
		return;
	Mask *m;
	State *s = target_q(&m);

	st_rs(s, i, v);
	if (m)
		m->rs[i] = 1;
}

void d3d8_host_material(const uint32_t words[17])
{
	host_sync_worker();
	if (state_fast_ok() && eq_68(g_dev.cur.mat, words))
		return;
	Mask *m;
	/* (the material is the light set's: not in the hoisted key) */
	State *s = target_q(&m);

	if (s == &g_dev.cur && !eq_68(s->mat, words)) {
		g_pb_lit_gen++;
		g_u_gen++;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
		g_lval++;
#endif
	}
	memcpy(s->mat, words, 68);
	if (m)
		m->mat = 1;
}

void d3d8_set_call_trace(void (*fn)(int kind, uint32_t a, uint32_t b,
				    uint32_t c, uint32_t esp))
{
	g_call_trace = fn;
}

void d3d8_host_tss(uint32_t stage, uint32_t type, uint32_t v)
{
	if (stage >= 8 || type >= 32)
		return;
	host_sync_worker();
	if (state_fast_ok() && g_dev.cur.tss[stage][type] == v)
		return;
	Mask *m;
	State *s = target_q(&m);

	st_tss(s, stage, type, v);
	if (m)
		m->tss[stage][type] = 1;
}

void d3d8_host_texture(uint32_t stage, uint32_t iface)
{
	if (stage >= 8)
		return;
	host_sync_worker();
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (stage == 0 && zd_on() && zd_texture(iface))
		return;
	if (stage == 0 && g_zd.tex_owed)
		zd_settle();
#endif
	if (state_fast_ok() && g_dev.cur.tex[stage] == iface)
		return;
	Mask *m;
	State *s = target_q(&m);

	st_texture(s, stage, iface);
	if (m)
		m->tex[stage] = 1;
}

/*
 * the device's light i holds these words (and the store would change nothing:
 * no state block recording, no dry check's body, the slots' top past it): the
 * body's store of the same sun again left out
 */
int d3d8_host_light_held(uint32_t i, const uint32_t words[26])
{
	host_sync_worker();
	return i < MAX_LIGHTS && !g_dev.rec && !g_state_touch &&
	       g_light_top > (int)i && eq_104(g_dev.cur.light[i].v, words);
}

void d3d8_host_light(uint32_t i, const uint32_t words[26])
{
	if (i >= MAX_LIGHTS)
		return;
	host_sync_worker();
	if (state_fast_ok() && (int)i < g_light_top &&
	    eq_104(g_dev.cur.light[i].v, words))
		return;
	Mask *m;
	State *s = target_q(&m);

	lc_light_store(s, i, s->light[i].v, words);
	raise_top(&g_light_top, i + 1);
	if (m)
		m->light[i] = 1;
}

void d3d8_host_transform(uint32_t ts, const uint32_t words[16])
{
	int i = xf_index(ts);

	if (i < 0)
		return;
	host_sync_worker();
	if (state_fast_ok() && i < g_xf_top && eq_64(g_dev.cur.xf[i], words))
		return;
	Mask *m;
	State *s = target_q(&m);
	int changed = lc_xf_store(s, i, s->xf[i], words);

	if (i >= 16 && i < 24 && (changed || s != &g_dev.cur))
		s->ver_texm = state_ver();
	raise_top(&g_xf_top, (uint32_t)i + 1);
	if (m)
		m->xf[i] = 1;
}

void d3d8_host_stream(uint32_t st, uint32_t vb, uint32_t stride)
{
	if (st >= NSTREAMS)
		return;
	host_sync_worker();
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (st == 0 && zd_on() && zd_stream(vb, stride))
		return;
	if (st == 0 && g_zd.vb_owed)
		zd_settle();
#endif
	if (state_fast_ok() && g_dev.cur.stream[st] == vb &&
	    g_dev.cur.stride[st] == stride)
		return;
	Mask *m;
	State *s = target_q(&m);

	st_stream(s, st, vb, stride);
	if (m)
		m->stream[st] = 1;
	host_sync_fs();
}

void d3d8_host_indices(uint32_t ib, uint32_t base)
{
	host_sync_worker();
	if (state_fast_ok() && g_dev.cur.ib == ib &&
	    g_dev.cur.base_vertex == base)
		return;
	Mask *m;
	State *s = target_q(&m);

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (s == &g_dev.cur)
		/*
		 * (target's, but the characters' read set's: the index buffer
		 * and base vertex are not in it, the walk's segment list stands
		 * for them. Each stage B group sets them: the read set made
		 * again at every group, 146 a frame)
		 */
		R_BUMP();
#endif
	bind(&s->ib, ib);
	s->base_vertex = base;
	if (m)
		m->ib = 1;
	host_sync_fs();
}

/* --- the ground shadow's walk from the host ----- */
void d3d8_host_get_transform(uint32_t ts, uint32_t words[16])
{
	int i = xf_index(ts);

	if (i < 0)
		return;
	host_sync_worker();
	/* GetTransform reads the device's own, never a state block's */
	memcpy(words, g_dev.cur.xf[i], 64);
}

uint32_t d3d8_host_zone_vb(uint32_t iface)
{
	Obj *vb = obj(iface);

	return vb && vb->kind == O_VB && vb->mem && !vb->water &&
			       !(vb->usage & 0x200u /* D3DUSAGE_DYNAMIC */) ?
		       vb->mem :
		       0;
}

void d3d8_host_draw_up(uint32_t prim, uint32_t count, uint32_t data,
		       uint32_t stride, uint32_t esp)
{
	host_sync_worker();
	zq_entry_hook();
	if (esp)
		g_cap_esp = esp;
	draw_up(prim, count, data, stride);
	host_sync_fs();
}

void d3d8_set_up_trace(void (*fn)(uint32_t prim, uint32_t count, uint32_t data,
				  uint32_t stride))
{
	g_up_trace = fn;
}

void d3d8_host_vs(uint32_t handle)
{
	host_sync_worker();
	Shader *sh = vs_of(handle);

	if (state_fast_ok() && g_dev.cur.vs == handle &&
	    (!sh || !sh->has_const))
		return;
	Mask *m;
	State *s = target_q(&m); /* (V, by value) */

	if (s == &g_dev.cur && s->vs != handle) {
		g_pb_sgen++;
		g_u_gen++;
		g_pipe_gen++;
	}
	s->vs = handle;

	if (m)
		m->vs = 1;
	host_sync_fs();
	if (!sh || !sh->has_const)
		return;
	/*
	 * D3DVSD_CONST in the declaration: constants loaded with the shader (as
	 * IDirect3DDevice8_SetVertexShader)
	 */
	for (uint32_t i = 0; i < sh->ndecl && sh->decl[i] != 0xFFFFFFFFu; ++i) {
		uint32_t tok = sh->decl[i];

		if (tok >> 29 == 4) {
			uint32_t count = (tok >> 25) & 0xF, reg = tok & 0x7F;

			for (uint32_t k = 0; k < count && reg + k < NVSC &&
					     i + 1 + 4 * k + 3 < sh->ndecl;
			     ++k) {
				memcpy(s->vsc[reg + k],
				       &sh->decl[i + 1 + 4 * k], 16);
				s->ver_vsc = state_ver();
				if (s == &g_dev.cur)
					g_u_gen++;
				raise_top(&g_vsc_top, reg + k + 1);
				if (m)
					m->vsc[reg + k] = 1;
			}
			i += 4 * count;
		} else if (tok >> 29 == 5)
			i += (tok >> 24) & 0x1F;
	}
}

/*
 * LightEnable, SetPixelShader and DrawPrimitive from the host, as the COM
 * methods do them
 */
void d3d8_host_light_enable(uint32_t i, int on)
{
	if (i >= MAX_LIGHTS)
		return;
	host_sync_worker();
	if (state_fast_ok() && (int)i < g_light_top &&
	    g_dev.cur.light[i].v[0] &&
	    g_dev.cur.light[i].enabled == (uint32_t)(on != 0))
		return;
	Mask *m;
	State *s = target_q(&m);

	if (!s->light[i]
		     /*
		      * never set: D3D enables a default light
		      * (IDirect3DDevice8_LightEnable)
		      */
		     .v[0]) {
		default_light(&s->light[i]);
		if (s == &g_dev.cur) {
			g_lc_light_gen[i]++;
			g_pb_lit_gen++;
			g_u_gen++;
			g_pipe_gen++;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
			g_lgen++, g_lval++;
#endif
		}
		if (m)
			m->light[i] = 1;
	}
	if (s == &g_dev.cur && s->light[i].enabled != (uint32_t)(on != 0)) {
		g_pb_lit_gen++;
		g_u_gen++;
		g_pipe_gen++;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
		if (!(g_hoist_mut & 64u))
			g_lgen++, g_lval++;
#endif
	}
	s->light[i].enabled = on != 0;
	raise_top(&g_light_top, i + 1);
	if (m)
		m->lighten[i] = 1;
}

void d3d8_host_ps(uint32_t handle)
{
	host_sync_worker();
	if (state_fast_ok() && g_dev.cur.ps == handle)
		return;
	Mask *m;
	State *s = target_q(&m); /* (V, by value) */

	if (s == &g_dev.cur && s->ps != handle) {
		g_pb_sgen++;
		g_u_gen++;
		g_pipe_gen++;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
		CG_BUMP();
#endif
	}
	s->ps = handle;
	if (m)
		m->ps = 1;
}

void d3d8_host_draw(uint32_t prim, uint32_t start, uint32_t count)
{
	/*
	 * (IDirect3DDevice8_DrawPrimitive's steps from the game's DrawBGModel:
	 * classed a zone draw as world_draw_begin classes one from its range,
	 * timed as one; no guest stack to read a site from: g_cap_esp 0, the
	 * site d3d8_set_host_site's)
	 */
	host_sync_worker();
	zq_entry_hook();
	host_draw_enter();
	if (g_state_touch)
		g_state_touch();
	draw(prim, count, start, 0, 0, 0, 0);
	g_draw_zone = 0;
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	if (g_z4h.dry_now)
		z4h_dry_finish();
	g_z4h.pend_valid = 0;
	g_z4h.pre.valid = 0;
#endif
}

#if defined(NUI_BUILT)
/*
 * --- the zone natively into GX: d3d8.c's side of the crossings (d3d8.h
 * d3d8_zgx_*, host/zonegx.inc) ----------- The segment holds the state's touch
 * and the thunks' pre-hook (as the interface's period does): any entry of this
 * file's from elsewhere (a COM call, a setter, a host draw) closes it first.
 * Inside, State is owed the body's per-submesh and per-instance values (g_zgo,
 * settled through the host setters wherever State is read), the books are owed
 * (g_zgb, made as one batch under State's lights), and GX is the native path's
 * (gx_native.c's shadow and the platform's): the close tells the back end and
 * the device GX's state is unknown above the platform's shadows.
 */
static int g_zgx_live, g_zgx_selfn;
static struct D3d8ZgxOwe g_zgo;
static int g_zgo_owed;
static struct {
	uint32_t n, verts, lit, lit_verts;
	uint8_t cls[512];
} g_zgb;
static struct D3d8ZgxStats g_zgst;
static GfxDraw g_zghd; /* the books' template: build_draw's of State settled */
enum { ZGX_PASSES = 16, ZGX_PASS_WORDS = 256 + 8 * 32 + 17 + 6 };
/*
 * a pass's identity a block, made as passes are met: the 16 at once took 34 KB
 * of MEM2 for the crowd's few
 */
struct ZgxPass {
	uint32_t id;
	uint32_t w[ZGX_PASS_WORDS];
};
static struct {
	uint32_t n, next;
	struct ZgxPass *p[ZGX_PASSES];
	int (*room)(uint32_t bytes);
	uint64_t refused;
} g_zgp;
static uint32_t g_zgp_ids;

static void zgx_close_now(void);
static void zgx_touch(void)
{
	if (!g_zgx_selfn)
		zgx_close_now();
}
void d3d8_zgx_self(int on)
{
	g_zgx_selfn += on ? 1 : -1;
}

/*
 * what State is owed, made (the body's setters' last values: d3d8_host_*, the
 * segment's own stores)
 */
static void zgx_settle(void)
{
	if (!g_zgo_owed)
		return;
	g_zgo_owed = 0;
	g_zgx_selfn++;
	const State *s = &g_dev.cur;
	const struct D3d8ZgxOwe *o = &g_zgo;

	if (s->rs[15] != o->rs15)
		d3d8_host_rs(15, o->rs15);
	if (s->tss[0][13] != o->addru)
		d3d8_host_tss(0, 13, o->addru);
	if (s->tss[0][14] != o->addrv)
		d3d8_host_tss(0, 14, o->addrv);
	if (s->rs[27] != o->rs27)
		d3d8_host_rs(27, o->rs27);
	if (s->rs[14] != o->rs14)
		d3d8_host_rs(14, o->rs14);
	if (s->rs[47] != o->rs47)
		d3d8_host_rs(47, o->rs47);
	if (s->rs[22] != o->rs22)
		d3d8_host_rs(22, o->rs22);
	if (o->has_world && memcmp(s->xf[24], o->world, 64))
		d3d8_host_transform(0x100, o->world);
	if (o->has_sun && (o->sun_slot >= MAX_LIGHTS ||
			   memcmp(s->light[o->sun_slot].v, o->sun, 104) ||
			   g_light_top <= (int)o->sun_slot))
		d3d8_host_light(o->sun_slot, o->sun);
	if (o->has_tex && s->tex[0] != o->tex0)
		d3d8_host_texture(0, o->tex0);
	if (o->has_vb && (s->stream[0] != o->vb || s->stride[0] != 36))
		d3d8_host_stream(0, o->vb, 36);
	g_zgx_selfn--;
	g_zgst.settles++;
}

void d3d8_zgx_owe(const struct D3d8ZgxOwe *o)
{
	g_zgo = *o;
	g_zgo_owed = 1;
	if (!g_zgx_live)
		zgx_settle();
}
/*
 * the owed block itself (the native path writes the sequence's values into it
 * in place, then marks it owed: no copy a draw)
 */
struct D3d8ZgxOwe *d3d8_zgx_owed_block(void)
{
	if (!g_zgo_owed)
		d3d8_zgx_owed(&g_zgo);
	return &g_zgo;
}
void d3d8_zgx_owe_mark(void)
{
	g_zgo_owed = 1;
	if (!g_zgx_live)
		zgx_settle();
}

/*
 * scene_note's apply of the sun's vote, its own copy (sun_vote, port/wii's,
 * left as it is: xi-ps2zone's pw_sun_vote)
 */
static int zgx_sun_vote(const float *w, const float *color, float weight)
{
	int at = -1, low = -1, found = 1;

	for (int i = 0; i < 8; ++i) {
		const float *d = g_sunv.c[i].dir;

		if (g_sunv.c[i].score > 0.0f &&
		    d[0] * w[0] + d[1] * w[1] + d[2] * w[2] > 0.9995f) {
			at = i;
			break;
		}
		if (i != g_sunv.cur &&
		    (low < 0 || g_sunv.c[i].score < g_sunv.c[low].score))
			low = i;
	}
	if (at < 0) {
		if (low < 0)
			return -9;
		found = 0;
		at = low, g_sunv.c[at].score = g_sunv.c[at].fresh = 0.0f;
		if (g_sunv.chal == at)
			g_sunv.chal = -1;
	}
	memcpy(g_sunv.c[at].dir, w, 12);
	memcpy(g_sunv.c[at].color, color, 16);
	g_sunv.c[at].score += weight;
	g_sunv.c[at].fresh += weight;
	return found ? at : -1 - at;
}
static void zgx_books_each(GfxDraw *d, const uint8_t *cls, uint32_t n)
{
	for (uint32_t i = 0; i < n; ++i) {
		d->pipe.blend = (uint8_t)(cls[i] & 1u),
		d->depth.zwrite = (uint8_t)(d->depth.zenable && !(cls[i] & 1u));
		scene_note(d);
	}
}
/*
 * n draws' scene_note as one batch (xi-ps2zone's pw_books_batch: its check
 * against scene_note draw by draw read 0 different on the console, c348):
 * scene_hoist_x's check for every class among them (times n), then its apply's
 * effects in the draws' order; the votes found by zgx_sun_vote until two lit
 * draws in a row found the same slots, then their adds in order. Refused,
 * scene_note draw by draw
 */
static void zgx_books_batch(GfxDraw *d, const uint8_t *cls, uint32_t n)
{
	int has[2] = { 0, 0 };

	for (uint32_t i = 0; i < n; ++i)
		has[cls[i] & 1u] = 1;
	for (int k = 0; k < 2; ++k) {
		if (!has[k])
			continue;
		d->pipe.blend = (uint8_t)k,
		d->depth.zwrite = (uint8_t)(d->depth.zenable && !k);
		if (!scene_hoist_x(d, 0, NULL, 0, n, NULL)) {
			g_zgst.batch_slow++;
			zgx_books_each(d, cls, n);
			return;
		}
	}
	g_zgst.batches++;
	uint32_t face = 0, level = 0;
	Obj *rt = obj(g_dev.rt);
	GfxTex *c = rt ? surface_gpu(rt, &face, &level) : NULL;

	if (!c || d->vs.rhw || !d->depth.zenable || !obj(g_dev.ds) || face ||
	    level ||
	    (uint64_t)rt->width * rt->height * 2 <
		    (uint64_t)g_dev.pp[0] * g_dev.pp[1]) {
		d->caster = 0;
		return;
	}
	for (int i = 0; i < 4; ++i)
		if (g_scene.tally[i].t == c || !g_scene.tally[i].t || i == 3) {
			if (g_scene.tally[i].t != c)
				g_scene.tally[i].t = c, g_scene.tally[i].n = 0;
			g_scene.tally[i].n += n;
			break;
		}
	if (g_scene.world && c != g_scene.world) {
		d->caster = 0;
		return;
	}
	const State *s = &g_dev.cur;
	const float *v = s->xf[2];
	float w[GFX_NLIGHTS][3];
	int use[GFX_NLIGHTS], nv = 0;
	const int nl = d->vs.nlights < GFX_NLIGHTS ? d->vs.nlights :
						     GFX_NLIGHTS;
	for (int k = 0; k < nl; ++k) {
		use[k] = 0;
		if (d->vs.light_type[k] != 3)
			continue;
		const float *cc = d->u.light[k].dir;

		for (int i = 0; i < 3; ++i)
			w[k][i] = cc[0] * v[i * 4] + cc[1] * v[i * 4 + 1] +
				  cc[2] * v[i * 4 + 2];
		float l = sqrtf(w[k][0] * w[k][0] + w[k][1] * w[k][1] +
				w[k][2] * w[k][2]);
		if (l <= 0.0f)
			continue;
		w[k][0] /= l, w[k][1] /= l, w[k][2] /= l;
		use[k] = 1, ++nv;
	}
	int at[GFX_NLIGHTS], prev[GFX_NLIGHTS], have_prev = 0, steady = 0;

	for (uint32_t j = 0; j < n; ++j) {
		const int blend = cls[j] & 1u,
			  zwrite = d->depth.zenable && !blend;
		g_scene.draws++;
		d->pipe.blend = (uint8_t)blend;
		d->depth.zwrite = (uint8_t)zwrite;
		d->caster = zwrite &&
			    (!blend ||
			     (d->fs.alpha_func && d->fs.alpha_func != 8)) &&
			    (d->vs.prog || d->fs.fog || d->vs.fog_vertex) &&
			    !g_scene.world_done;
		if (!(nl && zwrite) || !nv)
			continue;
		if (steady) {
			for (int k = 0; k < nl; ++k)
				if (use[k]) {
					const float wt = k == 0 ? 1.0f : 0.5f;

					g_sunv.c[at[k]].score += wt;
					g_sunv.c[at[k]].fresh += wt;
				}
			continue;
		}
		int found = 1, same = have_prev;

		for (int k = 0; k < nl; ++k) {
			if (!use[k])
				continue;
			at[k] = zgx_sun_vote(w[k], d->u.light[k].diffuse,
					     k == 0 ? 1.0f : 0.5f);
			if (at[k] < 0)
				found = 0;
			else if (have_prev && prev[k] != at[k])
				same = 0;
			if (!g_scene.sun_draw)
				g_scene.sun_draw = g_scene.draws;
		}
		steady = found && same;
		have_prev = found;
		memcpy(prev, at, sizeof(at));
	}
}

/*
 * the books owed made: State settled (its lights the draws'), the template
 * built of it, the batch; the counts added
 */
static __attribute__((noinline)) void zgx_books_flush_now(void)
{
	const uint32_t n = g_zgb.n;

	if (!n)
		return;
	zgx_settle();
	g_zgx_selfn++;
	GfxDraw *d = &g_zghd;
	const int ok = build_draw(d);

	g_zgx_selfn--;
	if (ok)
		zgx_books_batch(d, g_zgb.cls, n);
	g_count_draws += n;
	g_count_verts += g_zgb.verts;
	gfx_gx_zgx_books(ok ? d : NULL, n, g_zgb.verts, g_zgb.lit_verts);
	g_zgb.n = g_zgb.verts = g_zgb.lit = g_zgb.lit_verts = 0;
	g_zgst.flushes++;
}
void d3d8_zgx_books_flush(void)
{
	zgx_books_flush_now();
}
void d3d8_zgx_book(uint8_t cls, uint32_t verts, int lit)
{
	if (g_zgb.n >= sizeof(g_zgb.cls))
		zgx_books_flush_now();
	g_zgb.cls[g_zgb.n++] = cls;
	g_zgb.verts += verts;
	g_zgb.lit += lit != 0, g_zgb.lit_verts += lit ? verts : 0;
	g_zgst.books++;
}

/*
 * the segment closed: the books under State's lights, State settled, the back
 * end's and the device's beliefs above the platform's shadows forgotten
 * (gx_native.c's shadow by the caller: gxn_unknown at its next open)
 */
static int g_zgx_half;
static void zgx_close_now(void)
{
	if (!g_zgx_live)
		return;
	zgx_books_flush_now();
	zgx_settle();
	g_zgx_live = 0;
	if (g_state_touch == zgx_touch)
		g_state_touch = NULL;
	gfx_gx_zgx_leave(g_zgx_half);
	zseg_forget();
	g_zgst.closes++;
}
void d3d8_zgx_close(void)
{
	zgx_close_now();
}
int d3d8_zgx_live(void)
{
	return g_zgx_live;
}
static void zgx_pre_hook(void)
{
	if (g_zgx_live)
		zgx_close_now(), g_zgst.closes_entry++;
	if (g_nui_live)
		nui_close();
	zq_entry_hook();
}
void d3d8_zgx_arm(void)
{
	static int armed;

	if (!armed)
		armed = 1, g_zgx_pre = zgx_pre_hook,
		thunk_register_pre(D3D8, zgx_pre_hook);
}

/*
 * the pass's identity: every State field a material or a light set reads but
 * those the body sets, interned (a table of 16; full, a new number each, the
 * recipes of the old ones never found again)
 */
static const uint8_t k_zgx_body_rs[] = { 14, 15, 22, 27,  34,
					 36, 37, 47, 139, 143 };
void d3d8_zgx_room_hook(int (*ok)(uint32_t bytes))
{
	g_zgp.room = ok;
}
uint32_t d3d8_zgx_pass_bytes(uint32_t *passes, uint64_t *refused)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < ZGX_PASSES; ++i)
		n += g_zgp.p[i] != NULL;
	if (passes)
		*passes = n;
	if (refused)
		*refused = g_zgp.refused;
	return n * (uint32_t)sizeof(struct ZgxPass);
}
static uint32_t zgx_pass_id(void)
{
	static uint32_t w[ZGX_PASS_WORDS];
	const State *s = &g_dev.cur;

	memcpy(w, s->rs, 256 * 4);
	for (unsigned int i = 0; i < sizeof(k_zgx_body_rs); ++i)
		w[k_zgx_body_rs[i]] = 0;
	memcpy(w + 256, s->tss, 8 * 32 * 4);
	w[256 + 13] = w[256 + 14] =
		0; /* (stage 0's addressing: the instance's) */
	memcpy(w + 256 + 256, s->mat, 68);
	w[256 + 256 + 17] = s->vs;
	w[256 + 256 + 18] = s->ps;
	w[256 + 256 + 19] = g_targets.z != NULL, w[256 + 256 + 20] = s->vp[4],
		      w[256 + 256 + 21] = s->vp[5];
	for (uint32_t i = 0; i < g_zgp.n; ++i)
		if (!memcmp(g_zgp.p[i]->w, w, sizeof(w)))
			return g_zgp.p[i]->id;
	uint32_t i;

	if (g_zgp.n < ZGX_PASSES) {
		i = g_zgp.n;
		if (g_zgp.room && !g_zgp.room((uint32_t)sizeof(struct ZgxPass)))
			return g_zgp.refused++, 0u;
		g_zgp.p[i] = malloc(sizeof(struct ZgxPass));
		if (!g_zgp.p[i])
			return g_zgp.refused++, 0u;
		g_zgp.n++;
	} else
		i = g_zgp.next++ % ZGX_PASSES;
	memcpy(g_zgp.p[i]->w, w, sizeof(w));
	g_zgp.p[i]->id = ++g_zgp_ids;
	return g_zgp.p[i]->id;
}

int d3d8_zgx_open(struct D3d8ZgxSeg *seg)
{
	if (g_zgx_live)
		return D3D8_ZGXE_OK;
	if (g_nui_live)
		/*
		 * (the interface's period: settled and closed before the
		 * zone's)
		 */
		nui_close();
	zq_entry_hook(); /* (the runtime's segment closed) */
	if (g_z4h.z3c < 0) {
		const char *e = getenv("FFXI_GX_ZONE3_CENSUS");

		g_z4h.z3c = e && *e && *e != '0';
	}
	if (z4h_gate() >= 0 || g_ui_trace || g_call_trace || g_drawkinds ||
	    g_probe_sky)
		return g_zgst.refused[D3D8_ZGXE_GATES]++, D3D8_ZGXE_GATES;
	if (!z4h_target_ok())
		return g_zgst.refused[D3D8_ZGXE_TARGET]++, D3D8_ZGXE_TARGET;
	const State *s = &g_dev.cur;

	if (s->tss[1][1] != 1)
		return g_zgst.refused[D3D8_ZGXE_STAGES]++, D3D8_ZGXE_STAGES;
	/*
	 * the draws' steps before their own, once (draw_packet's for the
	 * segment's first draw)
	 */
	host_draw_enter();
	WORLD_FLUSH();
	UI_FLUSH(D3D8_UB_DRAW);
	PB_FLUSH();
	g_draw_zone = 0;
	{
		const int menus = z4h_menus_pre();
		int ok = menus != 0;

		if (menus == 2) {
			/*
			 * (stage 0's: the plan refuses the menus' texture
			 * there)
			 */
			for (int i = 0; g_ui_tex && i < 8 && ok; ++i)
				ok = s->tex[i] != g_ui_tex || i == 0;
			uint32_t rs[256];

			memcpy(rs, s->rs, sizeof(rs));
			rs[27] = 1;
			ok = ok && !(g_dev.rt == g_dev.backbuffer &&
				     g_ui_frame_direct && ui_dest_alpha(rs));
		}
		if (!ok)
			return g_zgst.refused[D3D8_ZGXE_MENUS]++,
			       D3D8_ZGXE_MENUS;
	}
	g_merge.on = 0, g_merge.stride = 0;
	apply_targets();
	memset(seg, 0, sizeof(*seg));
	seg->pass = zgx_pass_id();
	if (!seg->pass)
		return g_zgst.refused[D3D8_ZGXE_PASS]++, D3D8_ZGXE_PASS;
	seg->fog = s->rs[28] != 0;
	seg->lit = s->rs[137] != 0;
	memcpy(seg->view, s->xf[2], 64);
	memcpy(seg->proj, s->xf[3], 64);
	/*
	 * the back end's view: build_draw's of State (its viewport, scissor;
	 * nothing of its stages read)
	 */
	GfxDraw *d = &g_zghd;

	if (!build_draw(d) || !gfx_gx_zgx_view(d, seg->vp, seg->sc))
		return zseg_forget(), g_zgst.refused[D3D8_ZGXE_BACKEND]++,
		       D3D8_ZGXE_BACKEND;
	z4h_menus_note();
	if (g_probe_wrapped) {
		Obj *rt = obj(g_dev.rt);
		Obj *t = rt && rt->container ? obj(rt->container) : NULL;

		if (t)
			t->unread = 1;
	}
	{
		Obj *rt = obj(g_dev.rt);
		Obj *tc = rt && rt->container ? obj(rt->container) : NULL;
		(void)tc;
	}
	g_zgx_live = 1;
	g_state_touch = zgx_touch;
	g_zgst.opens++;
	return D3D8_ZGXE_OK;
}

unsigned int d3d8_zgx_make(const struct D3d8ZgxOwe *at, uint32_t prim,
			   uint32_t count, void *mat, int market)
{
	/*
	 * (the books under the lights they were drawn with, before State moves)
	 */
	zgx_books_flush_now();
	if (at != &g_zgo)
		g_zgo = *at;
	g_zgo_owed = 1;
	zgx_settle();
	g_zgx_selfn++;
	GfxDraw *d = &g_draw;

	unsigned int w = 0;

	if (!build_draw(d))
		w = 100;
	else if (d->vs.rhw || d->vs.prog || d->fs.prog || d->fs.nstages > 1)
		w = 101;
	else {
		const struct GfxNative *x = d3d8_zgx_zone(at->vb, prim, count);

		if (!x)
			w = 102;
		else {
			for (int r = 0; r < GFX_NREGS; ++r)
				if (d->vs.el[r].used)
					d->u.stride[d->vs.el[r].stream] =
						(int32_t)g_dev.cur.stride
							[d->vs.el[r].stream];
			d->prim = prim, d->count = count, d->native = x;
			const int market_strip =
				market && prim == 5 && g_dev.cur.vs == 0x152u &&
				g_dev.cur.stride[0] == 36 &&
				g_dev.cur.stream[0] == at->vb &&
				!d3d8_zgx_market_locked(at->vb);
			w = gfx_gx_zgx_make(d, x, mat, market_strip);
		}
	}
	g_zgx_selfn--;
	g_zgst.makes++, g_zgst.made_refused += w != 0;
	return w;
}

/*
 * (zonegx 2) a light set made alone: State's sun the owed one (else the books
 * made and State settled first, as a make does: rare, the sun's store once a
 * frame), the light fields of a draw of State as build_draw makes them (the
 * materials, the ambient, the lighting flags and sources, fill_lights'
 * camera-space lights), the back end's and the device's light step for the
 * entry and the instance's world-view wv. Nothing of the draw built; State
 * otherwise as it is. 0 made, else why not (the device's, or 100+ d3d8.c's)
 */
static GfxDraw g_zgld;
unsigned int d3d8_zgx_lmake(const struct D3d8ZgxOwe *at, uint32_t prim,
			    uint32_t count, const float wv[16], void *mat)
{
	const State *s = &g_dev.cur;

	if (at->has_sun &&
	    (at->sun_slot >= MAX_LIGHTS || (int)at->sun_slot >= g_light_top ||
	     memcmp(s->light[at->sun_slot].v, at->sun, 104))) {
		/*
		 * (the books under the lights they were drawn with, before
		 * State moves)
		 */
		zgx_books_flush_now();
		if (at != &g_zgo)
			g_zgo = *at;
		g_zgo_owed = 1;
		zgx_settle();
	}
	const uint32_t *rs = s->rs;

	if (s->vs != 0x152u || !rs[137])
		return 103;
	const struct GfxNative *x = d3d8_zgx_zone(at->vb, prim, count);

	if (!x)
		return 102;
	GfxDraw *d = &g_zgld;

	memset(&d->vs, 0, sizeof(d->vs));
	memcpy(d->u.mat_d, &s->mat[0], 16);
	memcpy(d->u.mat_a, &s->mat[4], 16);
	memcpy(d->u.mat_s, &s->mat[8], 16);
	memcpy(d->u.mat_e, &s->mat[12], 16);
	d->u.params[0] = u2f(s->mat[16]);
	color4(d->u.ambient, rs[139]);
	d->vs.lighting = 1;
	d->vs.normalize = rs[143] != 0;
	d->vs.localviewer = rs[142] != 0;
	d->vs.specular = rs[29] != 0;
	if (rs[141]) { /* COLORVERTEX: the material sources */
		d->vs.src_diffuse = (uint8_t)rs[145];
		d->vs.src_specular = (uint8_t)rs[146];
		d->vs.src_ambient = (uint8_t)rs[147];
		d->vs.src_emissive = (uint8_t)rs[148];
	}
	fill_lights(d, s);
	g_zgx_selfn++;
	const unsigned int w = gfx_gx_zgx_lmake(d, x, wv, mat);

	g_zgx_selfn--;
	g_zgst.lmakes++, g_zgst.lmade_refused += w != 0;
	return w;
}

/*
 * (zonegx 2) the Z1 entry's packet from the entry itself (the plan's: the zone
 * cache's generation unchanged since its lookup, so the lookup would find the
 * same entry): the ways' native_of (lean where it is hooked), no hash
 */
const struct GfxNative *d3d8_zgx_zone_of(const void *owner)
{
	if (!owner)
		return NULL;
	return g_zone_native_lean ? g_zone_native_lean(owner) :
	       g_zone_native	  ? g_zone_native(owner) :
				    NULL;
}

const struct GfxNative *d3d8_zgx_zone(uint32_t vb, uint32_t prim,
				      uint32_t count)
{
	Obj *o = obj(vb);

	if (!g_zone_fn || !o || o->kind != O_VB || !o->mem || o->water ||
	    (o->usage & 0x200u))
		return NULL;
	return g_zone_fn(o->guest, o->mem, o->size, 0, prim, count);
}

void d3d8_zgx_market_enable(int on)
{
	g_zgx_market = on;
}
int d3d8_zgx_market_locked(uint32_t vb)
{
	const Obj *o = obj(vb);

	return o && o->vb_locks;
}

void *d3d8_zgx_tex(uint32_t iface, int *refused)
{
	*refused = 0;
	if (!iface)
		return NULL;
	Obj *t = obj(iface);

	if (!t || t->kind != O_TEXTURE || !t->gpu ||
	    (t->usage & USAGE_RENDERTARGET) || t->width > 1024 ||
	    t->height > 1024 || t->repl ||
	    (t->dirty && (g_npack || g_source)) ||
	    (g_ui_tex && iface == g_ui_tex))
		return *refused = 1, NULL;
	int kind = 0;
	GfxTex *g = texture_for_draw(iface, &kind);

	if (!g || t->repl || kind != 1)
		return *refused = 1, NULL;
	return g;
}

void d3d8_zgx_tuple(struct D3d8ZgxTuple *t, uint32_t sun_slot,
		    uint32_t sun2_slot)
{
	const State *s = &g_dev.cur;

	t->rs27 = s->rs[27], t->rs14 = s->rs[14], t->rs47 = s->rs[47],
	t->rs22 = s->rs[22], t->rs15 = s->rs[15], t->rs143 = s->rs[143];
	t->addru = s->tss[0][13], t->addrv = s->tss[0][14], t->vs = s->vs,
	t->ps = s->ps, t->tex0 = s->tex[0];
	t->vb = s->stream[0];
	t->stride = s->stride[0];
	t->on = 0;
	for (uint32_t i = 0; i < 8 && i < MAX_LIGHTS; ++i)
		t->on |= (uint32_t)(s->light[i].enabled != 0) << i;
	memset(t->sun, 0, sizeof(t->sun));
	memset(t->sun2, 0, sizeof(t->sun2));
	if (sun_slot < MAX_LIGHTS)
		memcpy(t->sun, s->light[sun_slot].v, 104);
	if (sun2_slot < MAX_LIGHTS)
		memcpy(t->sun2, s->light[sun2_slot].v, 104);
	t->ambient = s->rs[139], t->fogcol = s->rs[34], t->fogstart = s->rs[36],
	t->fogend = s->rs[37];
	memcpy(t->world, s->xf[24], 64);
}
uint32_t d3d8_zgx_snap_bytes(void)
{
	return (uint32_t)sizeof(struct Z4hSnap);
}
void d3d8_zgx_snap(void *out)
{
	z4h_snap((struct Z4hSnap *)out);
}
void d3d8_zgx_unsnap(const void *in)
{
	z4h_unsnap((const struct Z4hSnap *)in);
}
int d3d8_zgx_snap_diff(const void *a_, const void *b_, char *what, size_t n)
{
	const struct Z4hSnap *a = (const struct Z4hSnap *)a_,
			     *b = (const struct Z4hSnap *)b_;
	const char *w = a->draws != b->draws || a->verts != b->verts ?
				"the draw and vertex counts" :
			memcmp(&a->scene, &b->scene, sizeof(a->scene)) ?
				"the scene's books (g_scene)" :
			memcmp(&a->sunv, &b->sunv, sizeof(a->sunv)) ?
				"the sun's votes (g_sunv)" :
			memcmp(&a->stretch, &b->stretch, sizeof(a->stretch)) ?
				"the back buffer's stretch (g_bb_stretch)" :
			memcmp(a->unread, b->unread, sizeof(a->unread)) ?
				"the probes' marks (Obj.unread)" :
				NULL;
	if (w && n)
		snprintf(what, n, "%s", w);
	return w != NULL;
}
void d3d8_zgx_stats(struct D3d8ZgxStats *out)
{
	*out = g_zgst;
}
/*
 * the instance's helpers: what State holds or is owed, read; the world-view as
 * build_draw makes it; the lights' key
 */
int d3d8_zgx_shaders_held(uint32_t vs, int ps)
{
	return g_dev.cur.vs == vs && (!ps || g_dev.cur.ps == 0);
}
void d3d8_zgx_owed(struct D3d8ZgxOwe *o)
{
	if (g_zgo_owed) {
		if (o != &g_zgo)
			*o = g_zgo;
		return;
	}
	const State *s = &g_dev.cur;

	memset(o, 0, sizeof(*o));
	o->rs27 = s->rs[27], o->rs14 = s->rs[14], o->rs47 = s->rs[47],
	o->rs22 = s->rs[22], o->rs15 = s->rs[15];
	o->addru = s->tss[0][13];
	o->addrv = s->tss[0][14];
}
void d3d8_zgx_fog_values(float v[3])
{
	const uint32_t *rs = g_dev.cur.rs;

	v[0] = u2f(rs[36]), v[1] = u2f(rs[37]), v[2] = u2f(rs[38]);
}
uint32_t d3d8_zgx_fog_color(void)
{
	return g_dev.cur.rs[34];
}
void d3d8_zgx_wv(const uint32_t world[16], float wv[16])
{
	float w[16];

	memcpy(w, world, 64);
	mat_mul(wv, w, g_dev.cur.xf[2]);
}
uint64_t d3d8_zgx_lights_key(uint32_t sun_slot, const uint32_t *sun,
			     uint32_t pass)
{
	const State *s = &g_dev.cur;
	uint64_t h = 1469598103934665603ull;
#define ZGX_H(p, n)                                          \
	do {                                                 \
		const uint8_t *b_ = (const uint8_t *)(p);    \
		for (size_t i_ = 0; i_ < (n); ++i_)          \
			h = (h ^ b_[i_]) * 1099511628211ull; \
	} while (0)
	for (int i = 0; i < g_light_top; ++i) {
		const Light *l = &s->light[i];

		if (!l->enabled)
			continue;
		ZGX_H(&i, sizeof(i));
		if ((uint32_t)i == sun_slot && sun)
			ZGX_H(sun, 104);
		else
			ZGX_H(l->v, 104);
	}
	if (sun && (sun_slot >= MAX_LIGHTS || (int)sun_slot >= g_light_top ||
		    !s->light[sun_slot].enabled)) {
		ZGX_H(sun,
		      /*
		       * (the sun's store into a slot not enabled: its words
		       * still the draw's State)
		       */
		      104);
		h ^= 0x5bd1e995u;
	}
	ZGX_H(&s->rs[139], 4);
	ZGX_H(&s->rs[143], 4);
	/*
	 * (zonegx 2) a light set's lights are the camera's (fill_lights through
	 * VIEW; lamps_of's eye flip and shift by the projection): VIEW and
	 * PROJECTION are its key's; and the pass's identity itself (its
	 * material, sources, LOCALVIEWER, SPECULAR), not the count of
	 * identities made
	 */
	ZGX_H(s->xf[2], 64);
	ZGX_H(s->xf[3], 64);
	ZGX_H(&pass, 4);
#undef ZGX_H
	return h ? h : 1;
}
/*
 * (zonegx 3) the key by words: lane a FNV-1a's step a word, lane b a
 * multiply-add with a shift (two 32-bit multiplies a word, where the byte-wise
 * 64-bit FNV above takes about nine instructions a byte); the same words as
 * d3d8_zgx_lights_key's, VIEW, PROJECTION and the pass's identity in the seed
 */
#define ZGX_LANES(a, b, w)                  \
	do {                                \
		const uint32_t w_ = (w);    \
		a = (a ^ w_) * 16777619u;   \
		b = (b + w_) * 2654435761u; \
		b ^= b >> 15;               \
	} while (0)
uint64_t d3d8_zgx_view_seed(uint32_t pass)
{
	const State *s = &g_dev.cur;
	uint32_t a = 2166136261u, b = 0x9e3779b9u, w[16];

	memcpy(w, s->xf[2], 64);
	for (int i = 0; i < 16; ++i)
		ZGX_LANES(a, b, w[i]);
	memcpy(w, s->xf[3], 64);
	for (int i = 0; i < 16; ++i)
		ZGX_LANES(a, b, w[i]);
	ZGX_LANES(a, b, pass);
	return (uint64_t)a << 32 | b;
}
uint64_t d3d8_zgx_lights_key_seeded(uint32_t sun_slot, const uint32_t *sun,
				    uint64_t seed)
{
	const State *s = &g_dev.cur;
	uint32_t a = (uint32_t)(seed >> 32), b = (uint32_t)seed;

	for (int i = 0; i < g_light_top; ++i) {
		const Light *l = &s->light[i];

		if (!l->enabled)
			continue;
		ZGX_LANES(a, b, (uint32_t)i + 0x51u);
		const uint32_t *v = (uint32_t)i == sun_slot && sun ? sun : l->v;

		for (int k = 0; k < 26; ++k)
			ZGX_LANES(a, b, v[k]);
	}
	if (sun && (sun_slot >= MAX_LIGHTS || (int)sun_slot >= g_light_top ||
		    !s->light[sun_slot].enabled)) {
		ZGX_LANES(a, b,
			  /*
			   * (the sun's store into a slot not enabled: its words
			   * still the draw's State)
			   */
			  0x5bd1e995u);
		for (int k = 0; k < 26; ++k)
			ZGX_LANES(a, b, sun[k]);
	}
	ZGX_LANES(a, b, s->rs[139]);
	ZGX_LANES(a, b, s->rs[143]);
	const uint64_t h = (uint64_t)a << 32 | b;

	return h ? h : 1;
}
#undef ZGX_LANES
void d3d8_zgx_half(int half)
{
	g_zgx_half = half;
}
#endif

int d3d8_native_shape_ok(uint32_t vs)
{
	if (vs & 1) {
		Shader *sh = vs_of(vs);

		return sh && !sh->func && !sh->lay.rhw &&
		       sh->lay.el[GFX_R_POSITION].used;
	}
	Layout l;

	fvf_layout(vs, &l);
	return !l.rhw && l.el[GFX_R_POSITION].used;
}

/*
 * Whether the ground shadow's footprint cull (host/gxshadow_core.h, shadowbox
 * level 2: a mesh wholly outside the shadow texture's [0,1] x [0,1] not drawn)
 * changes no pixel under the device's state now. Such a mesh draws its
 * triangles with the texture sampled outside its range: no pixel changes when
 * stage 0 clamps (or has a border of 0) onto edge texels of RGB 0 (the target's
 * whole clear, drawn into only inside its edges), the result of the blend ZERO
 * / INVSRCCOLOR is then the destination, and nothing else the draw writes could
 * show: its alpha, a stencil operation, the depth. 1 exact; else 0 and why
 * names the first test that failed.
 */
/*
 * what stage 0's colour is at the gate's refusal "stage 0's colour is not the
 * texture's": each distinct (COLOROP, COLORARG1, COLORARG2) with the number of
 * calls that met it, so that the gate can be judged (MODULATE2X or 4X with the
 * texture would be exact too). Counted only; the gate's answer is unchanged.
 */
static struct {
	uint32_t op, a1, a2, n, seen;
} g_shadow_cop[D3D8_SHADOW_COP_SLOTS];
static uint32_t g_shadow_cop_other,
	g_shadow_cop_last[3]; /* (a tuple past the table's slots) */

static void shadow_cop_note(uint32_t op, uint32_t a1, uint32_t a2)
{
	g_shadow_cop_last[0] = op, g_shadow_cop_last[1] = a1,
	g_shadow_cop_last[2] = a2;
	for (int i = 0; i < D3D8_SHADOW_COP_SLOTS; ++i) {
		if (g_shadow_cop[i].seen && g_shadow_cop[i].op == op &&
		    g_shadow_cop[i].a1 == a1 && g_shadow_cop[i].a2 == a2) {
			g_shadow_cop[i].n++;
			return;
		}
		if (!g_shadow_cop[i].seen) {
			g_shadow_cop[i].op = op, g_shadow_cop[i].a1 = a1,
			g_shadow_cop[i].a2 = a2, g_shadow_cop[i].n = 1,
			g_shadow_cop[i].seen = 1;
			return;
		}
	}
	g_shadow_cop_other++;
}

/* the last refusal's tuple */
void d3d8_shadow_cull_cop_last(uint32_t out[3])
{
	memcpy(out, g_shadow_cop_last, sizeof(g_shadow_cop_last));
}

/*
 * slot i's tuple with calls since the last take (0: none in that slot), its
 * count cleared by take != 0; *other the calls of tuples past the table's slots
 * (cleared by take with i 0)
 */
int d3d8_shadow_cull_cop(uint32_t i, uint32_t out[4], uint32_t *other, int take)
{
	if (other) {
		*other = g_shadow_cop_other;
		if (take && !i)
			g_shadow_cop_other = 0;
	}
	if (i >= D3D8_SHADOW_COP_SLOTS || !g_shadow_cop[i].n)
		return 0;
	out[0] = g_shadow_cop[i].op, out[1] = g_shadow_cop[i].a1,
	out[2] = g_shadow_cop[i].a2, out[3] = g_shadow_cop[i].n;
	if (take)
		g_shadow_cop[i].n = 0;
	return 1;
}

int d3d8_shadow_cull_exact(const char **why)
{
	const uint32_t *rs = g_dev.cur.rs;
	const uint32_t *t0 = g_dev.cur.tss[0];
	const char *w = NULL;
	Obj *tx = cur_tex(0);
	int edge = 0, clamps = 0;

	do {
		if (!tx || tx->kind != O_TEXTURE)
			w = "no texture", edge = 0;
		else if (g_dev.cur.ps || g_dev.cur.vs != 0x142u)
			w = "a shader";
		else if (t0[24] != 0 || (t0[11] & 0xFFFFu) != 0)
			w = "a texture transform or coordinate index";
		else if (!rs[27] || rs[19] != 1 || rs[20] != 4)
			w = "the blend is not ZERO, INVSRCCOLOR";
		else if (rs[14] || rs[28] || rs[29] || rs[137])
			w = "depth write, fog, specular or lighting on";
		else if (g_dev.cur.tss[1][1] > 1)
			w = "stage 1 on";
		else if (tx->levels > 1 && t0[18] != 0)
			w = "mipmaps sampled";
		else if (rs[52] && (rs[53] != 1 || rs[54] != 1 || rs[55] != 1))
			w = "a stencil write";
		else {
			/*
			 * the colour: tex x diffuse, or the texture alone, is 0
			 * where the texture's RGB is
			 */
			const uint32_t cop = t0[1], ca1 = t0[2] & 0xFFu,
				       ca2 = t0[3] & 0xFFu;
			if (!((cop == 2 && ca1 == 2) ||
			      (cop == 4 && (ca1 == 2 || ca2 == 2)))) {
				w = "stage 0's colour is not the texture's";
				shadow_cop_note(cop, ca1, ca2);
				break;
			}
			for (int a = 0; a < 2; ++a) {
				/*
				 * ADDRESSU, ADDRESSV: WRAP 1, MIRROR 2, CLAMP
				 * 3, BORDER 4
				 */
				const uint32_t ad = t0[13 + a];

				if (ad == 3)
					clamps = 1;
				else if (!(ad == 4 && t0[15] == 0)) {
					w = "stage 0 does not clamp";
					break;
				}
			}
			if (w)
				break;
			if (clamps) {
				if (!(tx->usage & USAGE_RENDERTARGET) ||
				    !tx->edge0) {
					w = "the edge texels are not known";
					break;
				}
				edge = tx->edge0;
			} else
				edge = 2;
			if ((rs[168] & 8u) &&
			    !(edge == 2 &&
			      ((t0[4] == 2 && (t0[5] & 0xFFu) == 2) ||
			       (t0[4] == 4 && ((t0[5] & 0xFFu) == 2 ||
					       (t0[6] & 0xFFu) == 2)))))
				w = "alpha is written";
		}
	} while (0);
	if (why)
		*why = w      ? w :
		       clamps ? (edge == 2 ? "clamp, edges 0, alpha 0" :
					     "clamp, edges rgb 0") :
				"border 0";
	return w == NULL;
}

uint32_t d3d8_world_index_size(uint32_t iface)
{
	Obj *b = obj(iface);

	return b && b->kind == O_IB && b->mem ?
		       (b->format == FMT_INDEX32 ? 4u : 2u) :
		       0u;
}

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * a stage B group marked to be sent whole (struct GfxNative.resend) that gave
 * no packet (a game shadow hidden, a shape refused, the target skipped): its
 * mark carried to the next group's packet (GfxDraw.chars 2), whose state the
 * back end's charsresend then sends whole
 */
static int g_native_resend_carry;

int d3d8_native_group(const struct GfxNative *gr, uint32_t draws,
		      uint32_t verts)
{
	zseg_forget(); /* (the host's own draw) */
	if (!g_native_be || !gr || !gr->nops)
		return 0;
	g_native_resend_carry |= gr->resend;
	/*
	 * (the game's DIP: its draw classed a character's when the ranges are
	 * known, world_draw_begin's)
	 */
	g_draw_zone = g_world_range[1][0] ? 2 : 0;
	if (g_world_timing && g_draw_zone != g_world_timing)
		gfx_world_time(0), g_world_timing = 0;
	if (g_draw_zone && g_world_time_on && !g_world_timing)
		gfx_world_time(g_draw_zone), g_world_timing = g_draw_zone;
	WORLD_FLUSH();
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;

	UI_FLUSH(D3D8_UB_DRAW);
	PB_FLUSH();
	g_ub_cand = -1;
	int drawn = 0;

	g_count_draws += draws;
	g_count_verts += verts;
	do {
		if (g_gpu_skip) {
			Obj *rt = obj(g_dev.rt);
			Obj *t = rt && rt->container ? obj(rt->container) :
						       NULL;
			if (!g_gpu_skip_seen && t && t->unread)
				g_gpu_skip = 0;
			g_gpu_skip_seen = 1;
			if (g_gpu_skip)
				break;
		}
		GfxDraw *d = &g_draw;

		if (!build_draw(d))
			break;
		if (d->vs.rhw || d->vs.prog || !g_dev.cur.stream[0])
			/* (d3d8_native_shape_ok's: the walk asks first) */
			break;
		if (gpu_sites())
			d->site = 0;
		if (game_shadow_hidden(d)) {
			g_scene.st_game_shadows++;
			break;
		}
		d->u.vofs = 0;
		d->indices = NULL;
		d->index_size = 0;
		const struct GfxNativeOp *op0 = &gr->ops[0];

		if ((ui_direct() || ui_depth_off() || g_ui_frame_direct) &&
		    !ui_draw(d, op0->prim,
			     op0->prim == 4 ? op0->count / 3 : op0->count - 2,
			     0, gr->nverts, 0, 0))
			break;
		for (int r = 0; r < GFX_NREGS; ++r)
			if (d->vs.el[r].used)
				d->u.stride[d->vs.el[r].stream] =
					(int32_t)g_dev.cur
						.stride[d->vs.el[r].stream];
		/*
		 * (once for each of the game's draws it stands for: the scene's
		 * counts, votes and tallies as stage A's; the draws share this
		 * state)
		 */
		for (uint32_t i = 0; i < (draws ? draws : 1u); ++i)
			scene_note(d);
		/* (the ops are the group's: gfx.h struct GfxNative.nops) */
		d->prim = 4;
		d->count = 1;
		Obj *wt = g_fade_scissor ? wr_target() : NULL;

		if (wt && wt->wr_known) {
			/*
			 * (the fading actor's rectangle: both halves' boxes, as
			 * each of the game's draws added its pass's)
			 */
			for (int h = 0; h < 2 && wt->wr_known; ++h) {
				const struct GfxNative *x = h ? gr->half : gr;
				int32_t r[4];

				if (!x)
					break;
				if (box_rect(d, x->box, r)) {
					if (wt->wr[2] <= wt->wr[0] ||
					    wt->wr[3] <= wt->wr[1])
						memcpy(wt->wr, r, sizeof(r));
					else
						wt->wr[0] = r[0] < wt->wr[0] ?
								    r[0] :
								    wt->wr[0],
						wt->wr[1] = r[1] < wt->wr[1] ?
								    r[1] :
								    wt->wr[1],
						wt->wr[2] = r[2] > wt->wr[2] ?
								    r[2] :
								    wt->wr[2],
						wt->wr[3] = r[3] > wt->wr[3] ?
								    r[3] :
								    wt->wr[3];
				} else
					wt->wr_known = 0;
			}
		}
		if (!d->scissor[2]) {
			Obj *rt = obj(g_dev.rt);
			Obj *st = rt && rt->container ? obj(rt->container) :
							NULL;
			if (st && st->shrunk && st->pw > 2 && st->ph > 2 &&
			    d3d8_shadow_inset())
				d->scissor[0] = 1, d->scissor[1] = 1,
				d->scissor[2] = (int32_t)st->pw - 2,
				d->scissor[3] = (int32_t)st->ph - 2;
		}
		edge_note_draw(d);
		apply_targets();
		d->native = gr;
		/*
		 * (a mark carried from a group that gave no packet, or this
		 * one's own)
		 */
		if (g_native_resend_carry && d->chars)
			d->chars = 2;
		g_native_resend_carry = 0;
		g_z3c_serial++; /* (Z3's census: another draw) */
		gfx_draw(d);
		drawn = 1;
		if (g_probe_wrapped) {
			for (int i = 0; i < 8; ++i) {
				Obj *t = (d->fs.prog || i < d->fs.nstages) &&
							 d->fs.st[i].tex ?
						 obj(g_dev.cur.tex[i]) :
						 NULL;
				if (t && (t->usage & USAGE_RENDERTARGET))
					t->unread = 0;
			}
			Obj *rt = obj(g_dev.rt);
			Obj *t = rt && rt->container ? obj(rt->container) :
						       NULL;
			if (t)
				t->unread = 1;
		}
		if (g_cap)
			cap_dump_target(g_cap_n - 1);
	} while (0);
	if (gfx_profiling)
		gfx_prof_front(gfx_now_ns() - t0);
	g_draw_zone = 0;
	return drawn;
}

/*
 * --- the characters' groups on the packet runtime
 * ------------------------------------------------------------------- A stage B
 * group whose way (on the mesh's segment) holds the group's tag and a live
 * record is drawn by the back end's run inside a segment of the zone's protocol
 * (g_zq.open, kind 1; the exit hook closes it at every entry of d3d8.c's from
 * elsewhere); its books and the scene's steady state are noted as
 * d3d8_native_group's are (the counts accumulated, the menus' and the probes'
 * steps, the scene's once for each game draw it stands for, the sun's votes in
 * the whole path's order). Every gate of the whole path that can draw the group
 * another way is asked at each group (a few loads: R1's "made once a mesh" is
 * the generations' compares); a gate that holds sends the group the whole path.
 * The tag: V (cq_vword), the read set's id (cq_rset: made again only when
 * g_cgen or the stage count moved), the stage 0 and 1 textures, each stage's
 * texture generation, the half of the light set (the back end's table, by
 * cq_lkey's key), the halves. A miss goes the whole path with a capture armed
 * (the back end's budget), the way bound to the record it made or found.
 */
enum {
	/*
	 * (tests) SRCBLEND (19) left out of the read set's hash (the fuzz finds
	 * it)
	 */
	CQM_RS_OUT = 2,
	CQM_TEX1_OUT = 4, /* stage 1's texture left out of the tag */
	CQM_V_TCI_OUT = 8, /* stage 1's coordinate index left out of V */
	CQM_HALF_OUT = 16, /* the light set's half left out of the tag */
	CQM_NOTE_OUT = 32, /* the scene's replay left out of a hit's notes */
	CQM_LKEY_MAT = 64, /* the material left out of the light set's key */
	CQM_TG_OUT = 128, /* the stages' texture generations not compared */
	/*
	 * a hit after the scene's end not counted late (scene_note's st_late,
	 * tr_late)
	 */
	CQM_LATE_OUT = 256,
};
enum {
	CQ_G_NONE = 0,
	CQ_G_SKIP,
	CQ_G_CAP,
	CQ_G_SITES,
	CQ_G_INTERLEAVE,
	CQ_G_OPS,
	CQ_G_FADE,
	CQ_G_INSET,
	CQ_G_STREAM,
	CQ_G_STAGES,
	CQ_G_TOUCH,
	CQ_G_MEMORY,
	CQ_G_PALETTE,
	CQ_G_LIGHTS,
	CQ_G_COUNT
};
static const char *const CQ_GATE[CQ_G_COUNT] = {
	"none",	       "probe skip",   "capture",      "GPU sites",
	"interleaved", "ops",	       "fading actor", "shadow inset",
	"no stream",   "stages",       "state touch",  "memory",
	"palette off", "light past 14"
};
enum {
	CQ_M_NOWAY = 0,
	CQ_M_STALE,
	CQ_M_SET,
	CQ_M_TEXDIRTY,
	CQ_M_HEAD,
	CQ_M_SHADOW,
	CQ_M_MENUS,
	CQ_M_SCENE,
	CQ_M_COUNT
};
static const char *const CQ_MISS[CQ_M_COUNT] = { "no way",	"stale",
						 "set unknown", "texture dirty",
						 "no head",	"game shadow",
						 "menus",	"scene" };
_Static_assert((int)CQ_G_PALETTE == (int)D3D8_CPKT_GATE_PALETTE &&
		       (int)CQ_G_LIGHTS == (int)D3D8_CPKT_GATE_LIGHTS &&
		       CQ_G_COUNT <= 16,
	       "d3d8.h's gate numbers");
const char *d3d8_cpkt_gate_name(unsigned int i)
{
	return i < CQ_G_COUNT ? CQ_GATE[i] : NULL;
}
const char *d3d8_cpkt_miss_name(unsigned int i)
{
	return i < CQ_M_COUNT ? CQ_MISS[i] : NULL;
}

static struct {
	const struct D3d8CpktFns *fn;
	int on, timed, log;
	int pal_off;
	uint32_t dry_every, dry_tick, dry_n, frame;
	/*
	 * the read set's id: its hash made again when g_cgen or the stage count
	 * moved, interned (sixteen values, as zp_intern's)
	 */
	struct {
		int ok;
		uint32_t gen, nst, id;
		uint64_t h;
	} rs;
	uint64_t tab_h[16];
	uint32_t tab_id[16], tab_use[16], tab_n, next_id, tab_clock;
	/* the light set's key, made again where an input's generation moved */
	struct {
		int ok;
		uint32_t lval, lgen, view, epoch, cgen, pass, lc;
		uint8_t wvz;
		uint64_t key;
	} lk;
	/* the per-run values, made again where their render state moved */
	uint32_t tf_rs, fc_rs;
	int tf_ok, fc_ok;
	float tf[4], fc[4];
	uint32_t vp[6];
	/*
	 * the hit's packet: the record's head, the textures, the values the dry
	 * check compares (cq_alloc's)
	 */
	GfxDraw *hd;
	struct Z4hSnap *snap[3]; /* (the dry check's, cq_alloc's) */
	/*
	 * the ways' pool (chunks of cq_alloc's, given back one by one:
	 * d3d8_cpkt_ways_free); a negative way's marks in a row carried to its
	 * re-arm (cq_whole); the hook's clock start (the misses' front)
	 */
	union CqWaysNode *wfree;
	uint8_t nneg_carry;
	uint64_t t_front;
	struct D3d8CpktFront st;
} g_cq;
/* the ways of a segment, or a free one's link */
union CqWaysNode {
	struct D3d8CpktWays w;
	union CqWaysNode *next;
};
enum {
	CQ_WAYS_CHUNK = 32, /* (ways a chunk of the pool: about 8 KB) */
	/*
	 * (a negative mark's wait for the group's own state, frames: z4neg's
	 * rule)
	 */
	CQ_NEG_OWN = 32,
	CQ_NEG_ROOM = 8
};
/*
 * the front's tables: the back end's allocator (MEM1's idle arena first,
 * gfx_gx.c cpkt_mem), else the heap's; zeroed, never given back
 */
static void *cq_alloc(size_t n)
{
	void *p = g_cq.fn && g_cq.fn->alloc ? g_cq.fn->alloc(n) : NULL;

	if (!p)
		p = calloc(1, n);
	if (p)
		g_cq.st.front_bytes += n;
	return p;
}
static struct D3d8CpktWays *cq_ways_new(void)
{
	if (!g_cq.wfree) {
		union CqWaysNode *ch = (union CqWaysNode *)cq_alloc(
			CQ_WAYS_CHUNK * sizeof(*ch));
		if (!ch)
			return NULL;
		for (int k = CQ_WAYS_CHUNK - 1; k >= 0; --k) {
			ch[k].next = g_cq.wfree;
			g_cq.wfree = &ch[k];
		}
		g_cq.st.ways_pool_bytes += CQ_WAYS_CHUNK * sizeof(*ch);
	}
	union CqWaysNode *n = g_cq.wfree;

	g_cq.wfree = n->next;
	memset(n, 0, sizeof(*n));
	g_cq.st.ways_live++;
	return &n->w;
}
void d3d8_cpkt_ways_free(void *ways)
{
	if (!ways)
		return;
	union CqWaysNode *n = (union CqWaysNode *)ways;

	n->next = g_cq.wfree;
	g_cq.wfree = n;
	g_cq.st.ways_live--, g_cq.st.ways_freed++;
}

void d3d8_cpkt_test_mutation(uint32_t bits)
{
	g_cq_mut = bits;
}
void d3d8_cpkt_test_next_frame(void)
{
	g_cq.frame++;
}
uint32_t d3d8_test_tss(uint32_t stage, uint32_t type)
{
	return stage < 8 && type < 32 ? g_dev.cur.tss[stage][type] : 0;
}
static void cq_present(void)
{
	g_cq.frame++;
}

void d3d8_cpkt_hook(const struct D3d8CpktFns *fns, uint32_t dry_every,
		    int timed, int log)
{
	g_cq.fn = fns, g_cq.dry_every = dry_every, g_cq.dry_tick = 0,
	g_cq.timed = timed, g_cq.log = log;
	g_cq_exit = fns ? fns->exit : NULL;
	if (fns && !g_cq.hd)
		g_cq.hd = (GfxDraw *)cq_alloc(sizeof(*g_cq.hd));
	g_cq.on = fns && g_cq.hd;
}
int d3d8_cpkt_set(int on)
{
	if (!g_cq.fn || !g_cq.hd)
		return -1;
	if (g_zq.open && g_zq.kind == 1)
		zq_exit(1);
	g_cq.on = on != 0;
	return 0;
}
int d3d8_cpkt_get(void)
{
	return g_cq.fn && g_cq.hd && g_cq.on;
}
void d3d8_cpkt_palette(int on)
{
	if (g_zq.open && g_zq.kind == 1)
		zq_exit(1);
	g_cq.pal_off = !on;
}
void d3d8_cpkt_stats(struct D3d8CpktFront *out)
{
	g_cq.st.rset_ids = g_cq.next_id;
	*out = g_cq.st;
}

/*
 * V: the walk's own stores that reach the group's lists (gxchars.c's b_walk),
 * read from the state as the whole path reads them. 1 where a light is on at a
 * slot past 14 (fill_lights reads every slot below the top, V's structure word
 * holds slots 0..14: the group is the whole path's, the gate "light past 14"),
 * else 0
 */
static int cq_vword(const State *s, uint32_t v[5])
{
	v[0] = (s->tss[0][2] & 0xFFu) | (s->tss[0][5] & 0xFFu) << 8 |
	       (s->tss[1][1] & 0xFFu) << 16 | (s->tss[1][3] & 0xFFu) << 24;
	v[1] = (s->tss[1][4] & 0xFFu) | (s->tss[1][6] & 0xFFu) << 8 |
	       (s->tss[1][24] & 0xFFFFu) << 16;
	v[2] = (g_cq_mut & CQM_V_TCI_OUT) ? 0 : s->tss[1][11];
	/*
	 * the vertex shader: an FVF by its code; a declaration (an odd handle,
	 * the characters' streams) by its serial, its handle another
	 * declaration's once deleted and its slot made again (odd either way:
	 * never an FVF's)
	 */
	const Shader *sh = (s->vs & 1) ? vs_of(s->vs) : NULL;

	v[3] = sh ? sh->serial << 1 | 1u : s->vs;
	/*
	 * the lights' structure fill_lights reads (each slot below the top: on
	 * and of a type it takes) and stage 1's texture transform where its
	 * flags read it (a hash: 0 otherwise)
	 */
	uint32_t l = 0;

	for (int i = 0; i < g_light_top && i < 15; ++i)
		l |= (s->light[i].enabled && s->light[i].v[0] >= 1 &&
				      s->light[i].v[0] <= 3 ?
			      s->light[i].v[0] :
			      0u)
		     << (2 * i);
	v[4] = l ^ (uint32_t)g_light_top << 30;
	if (s->tss[1][24] & 0xFFu) {
		struct Z4Hash h = { 0x6A09E667u, 0xBB67AE85u };

		z4h_put(&h, s->xf[17], 64);
		v[4] ^= (uint32_t)(z4h_done(&h) >> 1) | 1u;
	}
	for (int i = 15; i < g_light_top && i < MAX_LIGHTS; ++i)
		if (s->light[i].enabled && s->light[i].v[0] >= 1 &&
		    s->light[i].v[0] <= 3)
			return 1;
	return 0;
}

/*
 * the read set's hash, made from the state (never cached: the dry check's fresh
 * one): the render states but the per-run values; the stage count; each stage
 * below it (its states but V's); the textures of stages 2 and on; the texture
 * transforms the stages' flags read but stage 1's (V); the pixel shader; the
 * target and the depth surface
 */
static uint64_t cq_rhash(uint32_t nst)
{
	const State *s = &g_dev.cur;
	struct Z4Hash h = { 0x510E527Fu, 0x9B05688Cu };
	uint32_t rs[256];

	memcpy(rs, s->rs, sizeof(rs));
	rs[34] = rs[36] = rs[37] = rs[38] = rs[60] = rs[139] = 0;
	if (g_cq_mut & CQM_RS_OUT)
		rs[19] = 0;
	z4h_put(&h, rs, sizeof(rs));
	z4h_u32(&h, nst);
	for (uint32_t st = 0; st < nst && st < 8; ++st) {
		uint32_t t[32];

		memcpy(t, s->tss[st], sizeof(t));
		for (uint32_t k = 0; k < 32; ++k)
			if (cq_tss_v(st, k))
				t[k] = 0;
		z4h_put(&h, t, sizeof(t));
		if (st >= 2)
			z4h_u32(&h, s->tex[st]);
		if (st != 1 && (s->tss[st][24] & 0xFFu))
			z4h_put(&h, s->xf[16 + st], 64);
	}
	z4h_u32(&h, s->ps);
	{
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
 * the hash's id: the value's (sixteen values found most recently kept; a new
 * value the next number, 32 bits: never one before)
 */
static uint32_t cq_intern(uint64_t h)
{
	const uint32_t now = ++g_cq.tab_clock;

	for (uint32_t i = 0; i < 16 && i < g_cq.tab_n; ++i)
		if (g_cq.tab_h[i] == h)
			return g_cq.tab_use[i] = now, g_cq.tab_id[i];
	const uint32_t id = ++g_cq.next_id ? g_cq.next_id : ++g_cq.next_id;
	uint32_t at = 0;

	if (g_cq.tab_n < 16)
		at = g_cq.tab_n++;
	else
		for (uint32_t i = 1; i < 16; ++i)
			at = now - g_cq.tab_use[i] > now - g_cq.tab_use[at] ?
				     i :
				     at;
	g_cq.tab_h[at] = h, g_cq.tab_id[at] = id, g_cq.tab_use[at] = now;
	return id;
}
static uint32_t cq_rset(uint32_t nst)
{
	if (g_cq.rs.ok && g_cq.rs.gen == g_cgen && g_cq.rs.nst == nst)
		return g_cq.rs.id;
	const uint32_t id = cq_intern(g_cq.rs.h = cq_rhash(nst));

	g_cq.st.rset_made++;
	g_cq.st.rset_moves += g_cq.rs.ok && id != g_cq.rs.id;
	g_cq.rs.id = id, g_cq.rs.gen = g_cgen, g_cq.rs.nst = nst,
	g_cq.rs.ok = 1;
	return id;
}
void d3d8_cpkt_test_rset(uint32_t *gen, uint32_t *id, uint64_t *fresh,
			 uint64_t *cached)
{
	uint32_t nst = 0;

	while (nst < 8 && g_dev.cur.tss[nst][1] != 1)
		nst++;
	*id = cq_rset(nst), *gen = g_cgen, *cached = g_cq.rs.h,
	*fresh = cq_rhash(nst);
}

/*
 * the light set's key from the state: the lights fill_lights gives a draw
 * (their numbers in the camera's space: fill_lights' own, the zone's copy of
 * them), their kinds, the material, AMBIENT, the lighting states, the
 * projection (the eye's fit and form), whether the world-view's z column is all
 * 0 (the eye's fit), lightcache's switch; 0 for a group not lit. Made again
 * where any input's generation moved (g_lval: a light's words, an enable, the
 * material, AMBIENT; g_lgen; VIEW's; the state's loads; g_cgen: the lighting
 * states; the pass: the projection)
 */
static uint64_t cq_lkey_make(const State *s, const float *wv, uint8_t wvz,
			     GfxDraw *scratch)
{
	const uint32_t *rs = s->rs;

	scratch->vs.lighting = 1;
	zq_lights(scratch, s);
	struct Z4Hash h = { 0x1F83D9ABu, 0x5BE0CD19u };
	const uint32_t flags[12] = { rs[137],
				     rs[143],
				     rs[142],
				     rs[29],
				     rs[141],
				     rs[145],
				     rs[146],
				     rs[147],
				     rs[148],
				     rs[151],
				     (uint32_t)(g_lightcache | g_lightcache_dry
								       << 1),
				     wvz };
	z4h_put(&h, flags, sizeof(flags));
	z4h_u32(&h, rs[139]);
	if (!(g_cq_mut & CQM_LKEY_MAT))
		z4h_put(&h, s->mat, 68);
	z4h_put(&h, s->xf[3], 64);
	const uint32_t nl = scratch->vs.nlights > GFX_NLIGHTS ?
				    GFX_NLIGHTS :
				    scratch->vs.nlights;
	z4h_u32(&h, nl);
	z4h_put(&h, scratch->vs.light_type, nl);
	for (uint32_t i = 0; i < nl; ++i)
		z4h_put(&h, &scratch->u.light[i], sizeof(scratch->u.light[i]));
	(void)wv;
	const uint64_t k = z4h_done(&h);

	return k ? k : 1;
}
static uint64_t cq_lkey(const State *s, uint32_t pass, const float *wv)
{
	const uint32_t *rs = s->rs;

	if (!rs[137])
		/*
		 * (not lit. A vertex shader's odd handle is lit as an FVF's:
		 * the walk takes a declaration for the fixed function alone,
		 * d3d8_native_shape_ok. c265: the game's characters' groups are
		 * all under one, and the zone's "no shader's handle" here keyed
		 * none of them)
		 */
		return 0;
	const uint8_t wvz = wv[2] == 0.0f && wv[6] == 0.0f && wv[10] == 0.0f;
	const uint32_t lc = (uint32_t)(g_lightcache | g_lightcache_dry << 1);

	if (g_cq.lk.ok && g_cq.lk.lval == g_lval && g_cq.lk.lgen == g_lgen &&
	    g_cq.lk.view == g_lc_view_gen && g_cq.lk.epoch == g_lc_epoch &&
	    g_cq.lk.cgen == g_cgen && g_cq.lk.pass == pass &&
	    g_cq.lk.wvz == wvz && g_cq.lk.lc == lc)
		return g_cq.lk.key;
	g_cq.lk.key = cq_lkey_make(s, wv, wvz, g_cq.hd);
	g_cq.lk.lval = g_lval, g_cq.lk.lgen = g_lgen,
	g_cq.lk.view = g_lc_view_gen, g_cq.lk.epoch = g_lc_epoch,
	g_cq.lk.cgen = g_cgen;
	g_cq.lk.pass = pass, g_cq.lk.wvz = wvz, g_cq.lk.lc = lc, g_cq.lk.ok = 1;
	g_cq.st.lkey_made++;
	return g_cq.lk.key;
}

/*
 * the gates: what of d3d8_native_group's path would draw the group another way
 * (or not at all), asked at each group
 */
static unsigned int cq_gate(const struct GfxNative *gr)
{
	if (g_gpu_skip)
		return CQ_G_SKIP;
	if (g_cap)
		return CQ_G_CAP;
	if (gpu_sites())
		return CQ_G_SITES;
	if (gr->interleave)
		return CQ_G_INTERLEAVE;
	if (gr->nops > 64)
		/* (no list: the back end's native_group_list's) */
		return CQ_G_OPS;
	if (!g_dev.cur.stream[0])
		return CQ_G_STREAM;
	if (g_state_touch)
		return CQ_G_TOUCH;
	if (g_fade_scissor) {
		const Obj *wt = wr_target();

		if (wt && wt->wr_known)
			/*
			 * (the fading actor's rectangle follows each group's
			 * boxes)
			 */
			return CQ_G_FADE;
	}
	{
		Obj *rt = obj(g_dev.rt);
		Obj *st = rt && rt->container ? obj(rt->container) : NULL;

		if (st && st->shrunk && st->pw > 2 && st->ph > 2 &&
		    d3d8_shadow_inset())
			return CQ_G_INSET;
	}
	return CQ_G_NONE;
}

/*
 * the hit's notes: d3d8_native_group's for the group, in its order (the counts,
 * the menus' step, the scene once for each game draw the group stands for, the
 * target's edge, the resend mark, Z3's census, the probes' marks)
 */
static void cq_note(GfxDraw *hd, const GfxLight *lights, uint32_t draws,
		    uint32_t verts)
{
	g_count_acc_draws += draws;
	g_count_acc_verts += verts;
	z4h_menus_note();
	g_cq.st.late_hits += g_scene.done != 0;
	if (!(g_cq_mut & CQM_NOTE_OUT))
		for (uint32_t i = 0; i < (draws ? draws : 1u); ++i)
			scene_hoist_x(hd, 1, lights, 1, 1, NULL);
	edge_note_draw(hd);
	g_native_resend_carry = 0;
	g_z3c_serial++;
	z4h_probe_note(hd);
}

/*
 * the stored lights' copy (zq_lights'), by pointer: made again where their
 * generations moved
 */
static const GfxLight *cq_lights(const State *s)
{
	if (!g_zq.lc ||
	    !(g_zq.lc->ok && g_zq.lc->lval == g_lval &&
	      g_zq.lc->view == g_lc_view_gen && g_zq.lc->epoch == g_lc_epoch &&
	      g_zq.lc->on ==
		      (uint32_t)(g_lightcache | g_lightcache_dry << 1))) {
		static GfxLight none[GFX_NLIGHTS];
		GfxDraw *hd = g_cq.hd;
		const GfxVsKey keep = hd->vs;

		zq_lights(hd, s);
		hd->vs = keep;
		if (!g_zq.lc)
			return none;
	}
	return g_zq.lc->light;
}

/*
 * the whole path for the group: a capture armed where a way is to be bound (the
 * back end's budget, the way's negative mark), the way bound to the record it
 * made or found. at: the way to bind (-1 none), tag its tag; old the record the
 * way named under the tag
 */
static int cq_whole(const struct GfxNative *gr, uint32_t draws, uint32_t verts,
		    struct D3d8CpktWays *ws, int at, struct D3d8CpktWay *tag,
		    uint64_t lkey, void *old)
{
	struct D3d8CpktFront *st = &g_cq.st;
	const uint64_t t0 = g_cq.timed ? gfx_now_ns() : 0;

	if (t0 && g_cq.t_front)
		st->miss_ns += t0 - g_cq.t_front, st->miss_n++;
	g_cq.t_front = 0;
	const uint8_t nn = g_cq.nneg_carry;

	g_cq.nneg_carry = 0;
	if (g_zq.open)
		zq_exit(0); /* (WL_D3D8_PKT_EXIT_MISS: the whole path next) */
	const int cap = at >= 0;

	st->cap_armed += cap;
	g_cq.fn->arm(lkey, cap, 0, old);
	const int r = d3d8_native_group(gr, draws, verts);
	uint32_t gen = 0;
	unsigned int why = 0;
	const uint32_t slot = g_cq.fn->taken(&gen, &why);

	if (at >= 0 && tag) {
		if (lkey && tag->half == 0xFF) {
			/* (the whole path kept it, its begin's step's) */
			const int h = g_cq.fn->set_half(lkey);

			tag->half = h >= 0 ? (uint8_t)h : 0xFF;
		}
		struct D3d8CpktWay *w = &ws->w[at];

		if (slot && tag->half != 0xFF) {
			st->rebound += w->slot != 0 && w->slot == slot;
			*w = *tag;
			w->slot = (uint16_t)slot, w->rgen = gen,
			w->frame = g_cq.frame, w->nneg = 0;
			ws->mru = (uint8_t)at;
			st->bound++;
		} else if (cap &&
			   (why == D3D8_CPKT_TOOK_OWN ||
			    why == D3D8_CPKT_TOOK_ROOM) &&
			   tag->half != 0xFF) {
			const unsigned int base = why == D3D8_CPKT_TOOK_OWN ?
							  CQ_NEG_OWN :
							  CQ_NEG_ROOM;
			*w = *tag;
			w->slot = 0, w->rgen = 0,
			w->frame = g_cq.frame + (base << (nn < 4u ? nn : 4u)),
			w->nneg = (uint8_t)(nn < 255u ? nn + 1u : 255u);
			st->neg_made++,
				st->neg_room += why == D3D8_CPKT_TOOK_ROOM;
		}
	}
	if (t0)
		st->whole_ns += gfx_now_ns() - t0, st->whole_n++;
	return r;
}

/*
 * the dry check's compare of the whole path's packet (g_draw) with the hit's
 * (hd), field by field (z4h_dry_finish's)
 */
static void cq_dry_compare(const GfxDraw *hd, uint64_t fresh_rs, uint64_t lkey,
			   uint64_t lkey_fresh)
{
	struct D3d8CpktFront *st = &g_cq.st;
	const GfxDraw *r = &g_draw;
	char first[200] = "";
	unsigned int n = 0;
#define CQ_DIFF(cond, name)                                                 \
	do {                                                                \
		if (cond) {                                                 \
			n++;                                                \
			if (!first[0])                                      \
				snprintf(first, sizeof(first), "%s", name); \
		}                                                           \
	} while (0)
	CQ_DIFF(fresh_rs != g_cq.rs.h,
		"the read set's cached id (a store it reads did not move g_cgen)");
	CQ_DIFF(lkey != lkey_fresh,
		"the light set's cached key (an input's generation did not move)");
	st->dry_rset_stale += fresh_rs != g_cq.rs.h,
		st->dry_lkey += lkey != lkey_fresh;
	CQ_DIFF(memcmp(&r->vs, &hd->vs, sizeof(r->vs)),
		"the vertex key (the tag is incomplete)");
	CQ_DIFF(memcmp(&r->fs, &hd->fs, sizeof(r->fs)),
		"the fragment key (the tag is incomplete)");
	CQ_DIFF(memcmp(&r->pipe, &hd->pipe, sizeof(r->pipe)),
		"the blend key (the tag is incomplete)");
	CQ_DIFF(memcmp(&r->depth, &hd->depth, sizeof(r->depth)),
		"the depth key (the tag is incomplete)");
	for (int i = 0; i < 8; ++i)
		CQ_DIFF(r->tex[i] != hd->tex[i], "a stage's texture");
	CQ_DIFF(memcmp(r->u.wv, hd->u.wv, 64) || memcmp(r->proj, hd->proj, 64),
		"the world-view or projection");
	CQ_DIFF(memcmp(r->vp, hd->vp, sizeof(r->vp)) ||
			memcmp(r->scissor, hd->scissor, sizeof(r->scissor)),
		"the viewport or scissor");
	CQ_DIFF(memcmp(r->u.params, hd->u.params, 16) ||
			memcmp(r->u.params2, hd->u.params2, 4),
		"the fog's or the alpha reference's values");
	CQ_DIFF(memcmp(r->u.ambient, hd->u.ambient, 16) ||
			memcmp(r->u.tfactor, hd->u.tfactor, 16) ||
			memcmp(r->u.fogcolor, hd->u.fogcolor, 16),
		"the ambient, texture factor or fog colour");
	CQ_DIFF(memcmp(r->u.mat_d, hd->u.mat_d, 16) ||
			memcmp(r->u.mat_a, hd->u.mat_a, 16) ||
			memcmp(r->u.mat_s, hd->u.mat_s, 16) ||
			memcmp(r->u.mat_e, hd->u.mat_e, 16),
		"the material");
	{
		const uint32_t nl = r->vs.nlights > GFX_NLIGHTS ? GFX_NLIGHTS :
								  r->vs.nlights;
		for (uint32_t i = 0; i < nl; ++i)
			CQ_DIFF(memcmp(&r->u.light[i], &hd->u.light[i],
				       sizeof(r->u.light[i])),
				"a light");
	}
	{
		z4h_snap(g_cq.snap[2]);
		const struct Z4hSnap *a = g_cq.snap[1];
		const struct Z4hSnap *b = g_cq.snap[2];

		CQ_DIFF(a->draws != b->draws || a->verts != b->verts,
			"the draw and vertex counts");
		CQ_DIFF(memcmp(&a->scene, &b->scene, sizeof(a->scene)),
			"the scene's books (g_scene)");
		CQ_DIFF(memcmp(&a->sunv, &b->sunv, sizeof(a->sunv)),
			"the sun's votes (g_sunv)");
		CQ_DIFF(memcmp(&a->stretch, &b->stretch, sizeof(a->stretch)),
			"the back buffer's stretch (g_bb_stretch)");
		CQ_DIFF(memcmp(&a->uic, &b->uic, sizeof(a->uic)) ||
				a->ui_hold != b->ui_hold ||
				a->ui_push_draws != b->ui_push_draws ||
				a->ui_depth_kept != b->ui_depth_kept ||
				a->ui_direct_dead != b->ui_direct_dead ||
				a->ui_composited != b->ui_composited,
			"the menus' counts, guards or hold (g_uic)");
		CQ_DIFF(memcmp(a->unread, b->unread, sizeof(a->unread)),
			"the probes' marks (Obj.unread)");
	}
#undef CQ_DIFF
	st->dry_compared++;
	if (n) {
		if (!st->dry_different)
			snprintf(st->dry_first, sizeof(st->dry_first), "%s",
				 first);
		st->dry_different++;
	}
}

#if defined(XI_HITCLOCK_PROBES)
static inline int chars_group_body(const struct GfxNative *gr, uint32_t draws,
				   uint32_t verts, void **ways_pp)
#else
int d3d8_chars_group(const struct GfxNative *gr, uint32_t draws, uint32_t verts,
		     void **ways_pp) /* (no probes: the body is the function) */
#endif
{
	if (!g_cq.on || !g_cq.fn || !ways_pp || !gr || !gr->nops ||
	    !g_native_be)
		return d3d8_native_group(gr, draws, verts);
	HC_BEGIN(WL_HC_CFRONT);
	const uint64_t t0 = g_cq.timed ? gfx_now_ns() : 0;
	struct D3d8CpktFront *st = &g_cq.st;

	st->groups++;
	g_cq.t_front = t0;
	/*
	 * d3d8_native_group's prelude, in its order, before anything reads the
	 * state or the scene: the group classed a character's (the world's
	 * clock), its world's batch (for a group not so classed) and the menus'
	 * batch out first (their draws may move the scene, the target, GX: the
	 * gates below are asked after them, as the whole path asks its own)
	 */
	g_draw_zone = g_world_range[1][0] ? 2 : 0;
	if (g_world_timing && g_draw_zone != g_world_timing)
		gfx_world_time(0), g_world_timing = 0;
	if (g_draw_zone && g_world_time_on && !g_world_timing)
		gfx_world_time(g_draw_zone), g_world_timing = g_draw_zone;
	WORLD_FLUSH();
	UI_FLUSH(D3D8_UB_DRAW);
	PB_FLUSH();
	g_ub_cand = -1;
	struct D3d8CpktWays *ws = (struct D3d8CpktWays *)*ways_pp;

	if (!ws) {
		ws = cq_ways_new();
		if (!ws)
			return st->gate[CQ_G_MEMORY]++,
			       cq_whole(gr, draws, verts, NULL, -1, NULL, 0,
					NULL);
		*ways_pp = ws;
		st->ways_made++, st->ways_bytes += sizeof(*ws);
	}
	unsigned int gate = cq_gate(gr);

	if (!gate && gr->pal && g_cq.pal_off)
		gate = CQ_G_PALETTE;
	st->pal_groups += gr->pal != NULL;
	if (gate)
		return st->gate[gate]++,
		       cq_whole(gr, draws, verts, NULL, -1, NULL, 0, NULL);
	State *s = &g_dev.cur;
	uint32_t nst = 0;

	while (nst < 8 && s->tss[nst][1] != 1)
		nst++;
	if (nst > 4)
		return st->gate[CQ_G_STAGES]++,
		       cq_whole(gr, draws, verts, NULL, -1, NULL, 0, NULL);
	/* the tag */
	struct D3d8CpktWay tag;

	memset(&tag, 0, sizeof(tag));
	if (cq_vword(s, tag.v))
		return st->gate[CQ_G_LIGHTS]++,
		       cq_whole(gr, draws, verts, NULL, -1, NULL, 0, NULL);
	tag.tex0 = s->tex[0],
	tag.tex1 = (g_cq_mut & CQM_TEX1_OUT) ? 0 : s->tex[1];
	for (uint32_t i = 0; i < nst; ++i)
		tag.tg[i] = (g_cq_mut & CQM_TG_OUT) ? 0 : zp_tgen(s->tex[i]);
	tag.crset = cq_rset(nst), tag.nst = (uint8_t)nst,
	tag.halves = gr->half ? 2u : 1u;
	tag.pal = gr->pal != NULL;
	const uint64_t ta = t0 ? gfx_now_ns() : 0;
	const uint32_t pass = zq_pass();
	const float *wv = z4h_wv();

	HC_BEGIN(WL_HC_CLKEY);
	const uint64_t lkey = cq_lkey(s, pass, wv);

	tag.half = 0;
	if (lkey) {
		const int h = g_cq.fn->set_half(lkey);

		tag.half = h >= 0 ? (uint8_t)h : 0xFF;
	}
	HC_END(WL_HC_CLKEY);
	if (g_cq_mut & CQM_HALF_OUT)
		tag.half = tag.half == 0xFF ? 0xFF : 0;
	/* the way */
	int sel = -1;

	for (int j = 0; j < D3D8_CPKT_WAYS; ++j) {
		const struct D3d8CpktWay *w = &ws->w[j];

		if ((w->slot || w->frame) && w->tex0 == tag.tex0 &&
		    w->crset == tag.crset && w->half == tag.half &&
		    w->v[4] == tag.v[4] && w->v[0] == tag.v[0] &&
		    w->v[1] == tag.v[1] && w->v[2] == tag.v[2] &&
		    w->v[3] == tag.v[3] && w->tex1 == tag.tex1 &&
		    w->nst == tag.nst && w->halves == tag.halves &&
		    w->pal == tag.pal && w->tg[0] == tag.tg[0] &&
		    w->tg[1] == tag.tg[1] && w->tg[2] == tag.tg[2] &&
		    w->tg[3] == tag.tg[3]) {
			sel = j;
			break;
		}
	}
	const uint64_t tb = t0 ? gfx_now_ns() : 0;

	if (sel >= 0 && !ws->w[sel].slot) {
		st->misses++, st->pal_misses += gr->pal != NULL,
			st->miss[CQ_M_NOWAY]++;
		if (ws->w[sel].frame > g_cq.frame)
			return st->neg_skipped++,
			       cq_whole(gr, draws, verts, NULL, -1, NULL, 0,
					NULL);
		g_cq.nneg_carry = ws->w[sel].nneg;
		return cq_whole(gr, draws, verts, ws, sel, &tag, lkey, NULL);
	}
	if (sel < 0) {
		int at = -1;

		for (int j = 0; j < D3D8_CPKT_WAYS && at < 0; ++j)
			if ((!ws->w[j].slot && ws->w[j].frame <= g_cq.frame) ||
			    (ws->w[j].slot &&
			     !zp_get(g_cq.fn->tab, ws->w[j].slot,
				     ws->w[j].rgen)))
				at = j;
		if (at < 0) {
			for (int j = 0; j < D3D8_CPKT_WAYS; ++j)
				if (ws->w[j].slot &&
				    ws->w[j].frame < g_cq.frame &&
				    (at < 0 ||
				     ws->w[j].frame < ws->w[at].frame))
					at = j;
			if (at >= 0)
				st->way_full++;
			else
				st->way_kept++;
		}
		st->misses++, st->pal_misses += gr->pal != NULL,
			st->miss[tag.half == 0xFF ? CQ_M_SET : CQ_M_NOWAY]++;
		st->sets_unknown += tag.half == 0xFF;
		return cq_whole(gr, draws, verts, ws, at, &tag, lkey, NULL);
	}
	struct D3d8CpktWay *w = &ws->w[sel];
	void *rec = zp_get(g_cq.fn->tab, w->slot, w->rgen);

	unsigned int miss = CQ_M_COUNT;

	if (!rec)
		miss = CQ_M_STALE;
	else
		for (uint32_t i = 0; i < nst; ++i) {
			const Obj *t = obj(s->tex[i]);

			if (t && t->gpu &&
			    (t->kind == O_TEXTURE || t->kind == O_CUBE) &&
			    t->dirty) {
				/*
				 * (the whole path uploads it: texture_for_draw)
				 */
				miss = CQ_M_TEXDIRTY;
				break;
			}
		}
	GfxDraw *hd = g_cq.hd;
	const GfxLight *lights = NULL;

	if (miss == CQ_M_COUNT) {
		if (hd->vs.lighting || lkey)
			lights = cq_lights(s);
		if (!g_cq.fn->head(rec, hd))
			miss = CQ_M_HEAD;
	}
	if (miss == CQ_M_COUNT) {
		for (int i = 0; i < 8; ++i)
			hd->tex[i] = NULL;
		for (uint32_t i = 0; i < nst; ++i) {
			const Obj *t = obj(s->tex[i]);

			if (t && t->gpu &&
			    (t->kind == O_TEXTURE || t->kind == O_CUBE))
				hd->tex[i] = t->repl ? t->repl : t->gpu;
		}
		unsigned int sw = 0;

		if (game_shadow_hidden(hd))
			miss = CQ_M_SHADOW;
		else if (!z4h_menus_ok())
			miss = CQ_M_MENUS;
		else if (!scene_hoist_x(hd, 0, lights, 1, draws ? draws : 1u,
					&sw))
			miss = CQ_M_SCENE, st->scene_why[sw < 8u ? sw : 7u]++;
	}
	if (miss != CQ_M_COUNT) {
		st->misses++, st->pal_misses += gr->pal != NULL,
			st->miss[miss]++;
		if (miss != CQ_M_STALE && miss != CQ_M_HEAD)
			w->frame = g_cq.frame;
		return cq_whole(gr, draws, verts, ws,
				miss == CQ_M_STALE || miss == CQ_M_HEAD ? sel :
									  -1,
				&tag, lkey, NULL);
	}
	/*
	 * the hit's values: build_draw's (the fog's and texture factor's made
	 * again where their state moved)
	 */
	const uint32_t *rs = s->rs;

	if (!g_cq.tf_ok || g_cq.tf_rs != rs[60])
		color4(g_cq.tf, rs[60]), g_cq.tf_rs = rs[60], g_cq.tf_ok = 1;
	if (!g_cq.fc_ok || g_cq.fc_rs != rs[34])
		color4(g_cq.fc, rs[34]), g_cq.fc_rs = rs[34], g_cq.fc_ok = 1;
	memcpy(g_cq.vp, s->vp, sizeof(g_cq.vp));
	scale_to_target(g_cq.vp, NULL, 0);
	struct D3d8CpktIn in;

	in.wv = wv, in.proj = s->xf[3], in.vp = g_cq.vp,
	in.inst = g_z4h.wvc.serial | 0x80000000u, in.pass = pass,
	in.zbias = rs[47];
	in.dry = 0, in.lkey = lkey, in.hd = hd;
	in.fog[0] = u2f(rs[36]), in.fog[1] = u2f(rs[37]),
	in.fog[2] = u2f(rs[38]);
	memcpy(in.fogcolor, g_cq.fc, 16);
	memcpy(in.tfactor, g_cq.tf, 16);
	if (g_zq.open && g_zq.kind != 1)
		/*
		 * (a zone segment: closed by its own exit, the zone's deferral
		 * settled)
		 */
		zq_exit(1);
	if (g_cq.dry_every && ++g_cq.dry_tick >= g_cq.dry_every) {
		g_cq.dry_tick = 0;
		for (int k = 0; k < 3; ++k) {
			if (!g_cq.snap[k])
				g_cq.snap[k] = cq_alloc(sizeof(struct Z4hSnap));
			if (!g_cq.snap[k]) {
				g_draw_zone = 0;
				return cq_whole(gr, draws, verts, NULL, -1,
						NULL, 0, NULL);
			}
		}
		st->dry++;
		const uint64_t fresh = cq_rhash(nst);

		z4h_values(hd, s,
			   /*
			    * (the hit's values as build_draw makes them: the
			    * dry check's compare)
			    */
			   wv);
		memset(hd->scissor, 0, sizeof(hd->scissor));
		g_cq.lk.ok = 0;
		const uint64_t lkey_fresh = cq_lkey(s, pass, wv);
		(void)g_cq.fn->head(rec, hd);
		in.dry = (++g_cq.dry_n & 1u) ? 1u : 2u;
		apply_targets();
		g_merge.on = 0;
		g_merge.stride = 0;
		(void)g_cq.fn->run(gr, rec, &in);
		g_zq.open = 0;
		z4h_snap(g_cq.snap[0]);
		cq_note(hd, lights, draws, verts);
		z4h_snap(g_cq.snap[1]);
		z4h_unsnap(g_cq.snap[0]);
		g_draw_zone = 0;
		g_cq.fn->arm(lkey, 0, 1, rec);
		const int r = d3d8_native_group(gr, draws, verts);
		uint32_t gen;
		unsigned int why;
		(void)g_cq.fn->taken(&gen, &why);
		cq_dry_compare(hd, fresh, lkey, lkey_fresh);
		return r;
	}
	const uint64_t t1 = t0 ? gfx_now_ns() : 0;

	g_cq.t_front = 0;
	apply_targets();
	g_merge.on = 0;
	g_merge.stride = 0;
	HC_END(WL_HC_CFRONT);
	HC_BEGIN(WL_HC_CRUN);
	const int r = g_cq.fn->run(gr, rec, &in);

	HC_END(WL_HC_CRUN);
	const uint64_t t2 = t0 ? gfx_now_ns() : 0;

	if (!r) {
		/*
		 * (refused by the back end or the device: a texture's copy
		 * moved, the set, the eye, the list; the segment closed. The
		 * whole path draws it, a capture armed: a record of another key
		 * under the same tag is "tag incomplete", the same record's
		 * again a refusal of the run's)
		 */
		g_zq.open = 0;
		g_draw_zone = 0;
		st->refused[0]++;
		return cq_whole(gr, draws, verts, ws, sel, &tag, lkey, rec);
	}
	HC_DRAWN();
	HC_BEGIN(WL_HC_CNOTE);
	g_zq.open = 1;
	g_zq.kind = 1;
	cq_note(hd, lights, draws, verts);
	g_draw_zone = 0;
	ws->mru = (uint8_t)sel;
	w->frame = g_cq.frame;
	st->hits++, st->pal_hits += gr->pal != NULL;
	if (t0) {
		const uint64_t t3 = gfx_now_ns();

		st->hit_ns += t3 - t0, st->hit_n++;
		st->hook_ns += t1 - t0, st->run_ns += t2 - t1,
			st->note_ns += t3 - t2;
		st->hook_gate_ns += ta - t0, st->hook_tag_ns += tb - ta,
			st->hook_rec_ns += t1 - tb;
	}
	HC_END(WL_HC_CNOTE);
	return 1;
}
#if defined(XI_HITCLOCK_PROBES)
/*
 * (FFXI_WII_HITCLOCK=1) the group's entry and exit around the body: one group
 * in N sampled, kept where the runtime drew it
 */
int d3d8_chars_group(const struct GfxNative *gr, uint32_t draws, uint32_t verts,
		     void **ways_pp)
{
	HC_HIT_BEGIN(WL_HC_KIND_CHARS);
	const int r = chars_group_body(gr, draws, verts, ways_pp);

	HC_HIT_END(WL_HC_KIND_CHARS);
	return r;
}
#endif

/*
 * an actor's ground shadow as one packet: the draw_packet steps once for its
 * records, the back end told each record's world (times the view, as build_draw
 * makes the draw's) and culling
 */
int d3d8_native_shadow(struct GfxNative *gr)
{
	zseg_forget(); /* (the host's own draw) */
	if (!g_native_be || !gr || !gr->shadow || !gr->nsrec || !gr->srec ||
	    !gr->sverts || !gr->result)
		return 0;
	gr->result[0] = gr->result[1] = gr->result[2] = gr->result[3] = 0;
	if (g_gpu_skip || g_dev.cur.vs != 0x142u || g_ub_cand >= 0)
		/*
		 * (the old path's: the draws it would skip or join are its own)
		 */
		return 0;
	Obj *wt0 = g_fade_scissor ? wr_target() : NULL;

	if (wt0 && wt0->wr_known)
		/*
		 * (the fading actor's rectangle follows each draw's box: the
		 * old path)
		 */
		return 0;
	WORLD_FLUSH();
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;

	UI_FLUSH(D3D8_UB_DRAW);
	PB_FLUSH();
	g_ub_cand = -1;
	struct GfxShadowRec *rec = (struct GfxShadowRec *)(uintptr_t)gr->srec;
	uint32_t tris = 0;

	for (uint32_t k = 0; k < gr->nsrec; ++k) {
		mat_mul(rec[k].wv, rec[k].world,
			/* (build_draw's: the world's, then the view's) */
			g_dev.cur.xf[2]);
		tris += rec[k].tris;
	}
	int handled = 1;

	do {
		GfxDraw *d = &g_draw;

		if (!build_draw(d))
			break;
		if (d->vs.rhw || d->vs.prog || d->fs.prog) {
			handled = 0;
			break;
		}
		if (gpu_sites())
			d->site = 0;
		if (game_shadow_hidden(d)) {
			g_scene.st_game_shadows += gr->nsrec;
			break;
		}
		d->u.vofs = 0;
		d->indices = NULL;
		d->index_size = 0;
		d->prim = 4;
		d->count = tris;
		if ((ui_direct() || ui_depth_off() || g_ui_frame_direct) &&
		    !ui_draw(d, 4, tris, 0, tris * 3u, 0, 0))
			break;
		for (int r = 0; r < GFX_NREGS; ++r)
			if (d->vs.el[r].used)
				d->u.stride[d->vs.el[r].stream] = 24;
		for (uint32_t i = 0; i < gr->nsrec; ++i)
			scene_note(d);
		/* (the first record's world and culling: the packet's) */
		memcpy(d->u.wv, rec[0].wv, 64);
		mat_mul(d->u.wvp, rec[0].wv, g_dev.cur.xf[3]);
		d->cull = (uint8_t)rec[0].cull;
		if (!d->scissor[2]) {
			Obj *rt = obj(g_dev.rt);
			Obj *st = rt && rt->container ? obj(rt->container) :
							NULL;
			if (st && st->shrunk && st->pw > 2 && st->ph > 2 &&
			    d3d8_shadow_inset())
				d->scissor[0] = 1, d->scissor[1] = 1,
				d->scissor[2] = (int32_t)st->pw - 2,
				d->scissor[3] = (int32_t)st->ph - 2;
		}
		edge_note_draw(d);
		apply_targets();
		d->native = gr;
		g_count_draws += gr->nsrec, g_count_verts += tris * 3u;
		g_z3c_serial++;
		gfx_draw(d);
		if (!gr->result[0])
			handled = 0, g_count_draws -= gr->nsrec,
			g_count_verts -=
				tris * 3u; /* (the caller's draws count them) */
		else if (g_probe_wrapped) {
			Obj *rt = obj(g_dev.rt);
			Obj *t = rt && rt->container ? obj(rt->container) :
						       NULL;
			if (t)
				t->unread = 1;
		}
	} while (0);
	if (gfx_profiling)
		gfx_prof_front(gfx_now_ns() - t0);
	return handled;
}
#endif

/*
 * (the B dry check) what of the device's state a draw is made from, saved and
 * compared
 */
struct D3d8Saved {
	uint32_t rs[256], tss[8][32], tex[8];
	float xf[25][16]; /* D3DTS 0..23, the world (256) */
	uint32_t vp[6], mat[17];
	Light light[8];
	uint32_t clip[6][4], stream[4], stride[4], ib, base_vertex, vs, ps;
};

uint32_t d3d8_state_bytes(void)
{
	return (uint32_t)sizeof(struct D3d8Saved);
}

void d3d8_state_save(void *out)
{
	host_sync_worker();
	zd_settle();
	struct D3d8Saved *v = (struct D3d8Saved *)out;
	const State *s = &g_dev.cur;

	memcpy(v->rs, s->rs, sizeof(v->rs));
	memcpy(v->tss, s->tss, sizeof(v->tss));
	memcpy(v->tex, s->tex, sizeof(v->tex));
	memcpy(v->xf, s->xf, sizeof(v->xf));
	memcpy(v->vp, s->vp, sizeof(v->vp));
	memcpy(v->mat, s->mat, sizeof(v->mat));
	memcpy(v->light, s->light, sizeof(v->light));
	memcpy(v->clip, s->clip, sizeof(v->clip));
	memcpy(v->stream, s->stream, sizeof(v->stream));
	memcpy(v->stride, s->stride, sizeof(v->stride));
	v->ib = s->ib, v->base_vertex = s->base_vertex, v->vs = s->vs,
	v->ps = s->ps;
}

void d3d8_state_load(const void *in)
{
	host_sync_worker();
	UI_FLUSH(D3D8_UB_OTHER);
	PB_FLUSH();
	zseg_forget();
	zd_settle();
	const struct D3d8Saved *v = (const struct D3d8Saved *)in;
	State *s = &g_dev.cur;

	g_ub_sgen++;
	g_pb_sgen++;
	g_xf_world_gen++;
	g_xf_vp_gen++;
	g_pb_lit_gen++;
	g_u_gen++;
	g_pipe_gen++;
	g_build_u_gen = 0;
	memcpy(s->rs, v->rs, sizeof(v->rs));
	memcpy(s->tss, v->tss, sizeof(v->tss));
	for (int i = 0; i < 8; ++i)
		bind(&s->tex[i], v->tex[i]);
	memcpy(s->xf, v->xf, sizeof(v->xf));
	s->ver_texm = state_ver();
	memcpy(s->vp, v->vp, sizeof(v->vp));
	memcpy(s->mat, v->mat, sizeof(v->mat));
	memcpy(s->light, v->light, sizeof(v->light));
	g_lc_epoch++; /* (d3d8_state_load: the whole of it at once) */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	R_BUMP(), g_lgen++, g_world_gen++, g_lval++, CG_BUMP();
#endif
	memcpy(s->clip, v->clip, sizeof(v->clip));
	for (int i = 0; i < 4; ++i) {
		bind(&s->stream[i], v->stream[i]);
		s->stride[i] = v->stride[i];
	}
	bind(&s->ib, v->ib);
	s->base_vertex = v->base_vertex, s->vs = v->vs, s->ps = v->ps;
	host_sync_fs();
}

void d3d8_state_hold(const void *in, int hold)
{
	host_sync_worker();
	zseg_forget();
	zd_settle();
	const struct D3d8Saved *v = (const struct D3d8Saved *)in;
	uint32_t objs[13], n = 0;

	for (int i = 0; i < 8; ++i)
		objs[n++] = v->tex[i];
	for (int i = 0; i < 4; ++i)
		objs[n++] = v->stream[i];
	objs[n++] = v->ib;
	for (uint32_t i = 0; i < n; ++i)
		if (objs[i]) {
			if (hold)
				obj_addref(objs[i]);
			else
				obj_release(objs[i]);
		}
}

int d3d8_state_diff(const void *pa, const void *pb, char *what, size_t n)
{
	const struct D3d8Saved *a = (const struct D3d8Saved *)pa,
			       *b = (const struct D3d8Saved *)pb;
	for (int i = 0; i < 256; ++i)
		if (a->rs[i] != b->rs[i])
			return snprintf(what, n, "rs[%d] %08x/%08x", i,
					a->rs[i], b->rs[i]),
			       1;
	for (int t = 0; t < 8; ++t)
		for (int i = 0; i < 32; ++i)
			if (a->tss[t][i] != b->tss[t][i])
				return snprintf(what, n,
						"tss[%d][%d] %08x/%08x", t, i,
						a->tss[t][i], b->tss[t][i]),
				       1;
	for (int i = 0; i < 8; ++i)
		if (a->tex[i] != b->tex[i])
			return snprintf(what, n, "tex[%d] %08x/%08x", i,
					a->tex[i], b->tex[i]),
			       1;
	for (int i = 0; i < 25; ++i)
		if (memcmp(a->xf[i], b->xf[i], 64))
			return snprintf(what, n, "xf[%d]", i < 24 ? i : 256), 1;
	if (memcmp(a->vp, b->vp, sizeof(a->vp)))
		return snprintf(what, n, "viewport"), 1;
	if (memcmp(a->mat, b->mat, sizeof(a->mat)))
		return snprintf(what, n, "material"), 1;
	for (int i = 0; i < 8; ++i)
		for (int k = 0; k < 26; ++k)
			if (a->light[i].v[k] != b->light[i].v[k] ||
			    a->light[i].enabled != b->light[i].enabled)
				return snprintf(
					       what, n,
					       "light[%d] word %d %08x/%08x (enabled %u/%u)",
					       i, k, a->light[i].v[k],
					       b->light[i].v[k],
					       a->light[i].enabled,
					       b->light[i].enabled),
				       1;
	if (memcmp(a->clip, b->clip, sizeof(a->clip)))
		return snprintf(what, n, "clip"), 1;
	for (int i = 0; i < 4; ++i)
		if (a->stream[i] != b->stream[i] ||
		    a->stride[i] != b->stride[i])
			return snprintf(what, n,
					"stream[%d] %08x/%08x stride %u/%u", i,
					a->stream[i], b->stream[i],
					a->stride[i], b->stride[i]),
			       1;
	if (a->ib != b->ib || a->base_vertex != b->base_vertex)
		return snprintf(what, n, "indices %08x/%08x", a->ib, b->ib), 1;
	if (a->vs != b->vs || a->ps != b->ps)
		return snprintf(what, n, "shader %08x/%08x", a->vs, b->vs), 1;
	if (n)
		what[0] = 0;
	return 0;
}

/*
 * d3d8_state_diff for two states of an unlit draw of one constant colour and no
 * texture (the silhouette pass, host/gxchars.c charssil: stage 0 the factor
 * alone through both its arguments' selection, stage 1 off, no lighting): what
 * such a draw cannot show is not compared: the AMBIENT colour, the lights, the
 * material, the textures, the texture transforms, stage 0's first arguments and
 * stage 1's but for its operations
 */
int d3d8_state_diff_unlit(const void *pa, const void *pb, char *what, size_t n)
{
	const struct D3d8Saved *a = (const struct D3d8Saved *)pa,
			       *b = (const struct D3d8Saved *)pb;
	for (int i = 0; i < 256; ++i)
		if (i != 139 && a->rs[i] != b->rs[i])
			return snprintf(what, n, "rs[%d] %08x/%08x", i,
					a->rs[i], b->rs[i]),
			       1;
	for (int t = 0; t < 8; ++t)
		for (int i = 0; i < 32; ++i) {
			if ((t == 0 && (i == 2 || i == 5)) ||
			    (t == 1 && i != 1 && i != 4))
				continue;
			if (a->tss[t][i] != b->tss[t][i])
				return snprintf(what, n,
						"tss[%d][%d] %08x/%08x", t, i,
						a->tss[t][i], b->tss[t][i]),
				       1;
		}
	for (int i = 0; i < 25; ++i)
		if ((i < 16 || i > 23) && memcmp(a->xf[i], b->xf[i], 64))
			return snprintf(what, n, "xf[%d]", i < 24 ? i : 256), 1;
	if (memcmp(a->vp, b->vp, sizeof(a->vp)))
		return snprintf(what, n, "viewport"), 1;
	if (memcmp(a->clip, b->clip, sizeof(a->clip)))
		return snprintf(what, n, "clip"), 1;
	for (int i = 0; i < 4; ++i)
		if (a->stream[i] != b->stream[i] ||
		    a->stride[i] != b->stride[i])
			return snprintf(what, n,
					"stream[%d] %08x/%08x stride %u/%u", i,
					a->stream[i], b->stream[i],
					a->stride[i], b->stride[i]),
			       1;
	if (a->ib != b->ib || a->base_vertex != b->base_vertex)
		return snprintf(what, n, "indices %08x/%08x", a->ib, b->ib), 1;
	if (a->vs != b->vs || a->ps != b->ps)
		return snprintf(what, n, "shader %08x/%08x", a->vs, b->vs), 1;
	if (n)
		what[0] = 0;
	return 0;
}

void d3d8_set_draw_trace(void (*fn)(uint32_t prim, uint32_t start,
				    uint32_t count))
{
	g_draw_trace = fn;
}
void d3d8_set_dp_trace(void (*fn)(uint32_t prim, uint32_t start, uint32_t count,
				  int site),
		       uint32_t lo, uint32_t hi)
{
	g_dp_trace = fn, g_dp_trace_range[0] = lo, g_dp_trace_range[1] = hi;
}
void d3d8_set_state_touch(void (*fn)(void))
{
#if defined(NUI_BUILT)
	if (g_nui_live)
		/*
		 * (nui: the native writers' period holds the touch: settled and
		 * closed before another takes it)
		 */
		nui_close();
#endif
	g_state_touch = fn, zseg_forget();
}
void d3d8_set_host_site(uint64_t site)
{
	g_host_site = site;
}
void d3d8_test_gpu_sites(int on)
{
	g_gpu_sites = on;
}
