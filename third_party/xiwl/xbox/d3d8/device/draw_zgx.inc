// ======================================================================================================================
// (xi zonegx, 2026-11-27; written for the port: the zone natively into GX, the PS2 way's DrawBGModel) The device's half of the
// zone drawn by one native path (the port's host/zonegx.inc, gfx_gx.c's gfx_gx_zgx_*). Nothing here is per draw: a material's
// derivation (wl_d3d8_zgx_make: wl_d3d8_external_begin's steps for a direct draw, made and not sent, as wl_d3d8_nui_recipe makes the
// interface's), an instance's class (wl_d3d8_zgx_class: begin's transform unit for a world and a z bias, pkt_class's bodies), the
// segment's view (wl_d3d8_zgx_view) and its end (wl_d3d8_zgx_leave). The caller sends GX itself through the platform's shadowed
// setters (its recipes by runtime/portable/gx_native.c, the lights, matrices, fog and texture binds by the device's own setters).
// ======================================================================================================================

bool wl_d3d8_zgx_view(WlD3d8Device *dev, float vp[4], uint32_t sc[4]) {
    if (dev == NULL || dev->in_begin || dev->trace_draws != 0 || d3d8_pkt_is_open || dev->rs[WL_D3D8_RS_STENCILENABLE] != 0) {
        return false;
    }
    d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first, as any draw does)
    d3d8_frame_open(dev);
    (void)d3d8_target_draw(dev); // (the surface drawn into takes the EFB: target.c)
    if (dev->gx_dirty) {
        wl_gx_direct_begin();
        dev->gx_dirty = false;
    }
    d3d8_view_of(dev, false, vp, sc);
    // (the coordinates a texgen was loaded for put back to their own, as d3d8_ff_words_layout puts back those its draw does not make)
    for (unsigned n = 0; dev->tg_loaded != 0 && n < D3D8_STAGES; n++) {
        if (dev->tg_loaded & (1u << n)) {
            wl_gx_direct_texgen(n, WL_GX_DIRECT_TG_TEXCOORD, NULL);
        }
    }
    dev->tg_loaded = 0;
    g_z3.armed = false; // (Z3's run: GX's state is ours from here)
    g_xw.ok = false;
    return true;
}

unsigned wl_d3d8_zgx_make(WlD3d8Device *dev, const WlD3d8External *x, WlD3d8ZgxMat *m, bool market) {
    const D3d8Decl *decl = d3d8_decl_current(dev);
    const bool rhw = dev->vs != NULL ? dev->vs->rhw : (dev->fvf & D3D8_FVF_POSITION_MASK) == D3D8_FVF_XYZRHW;
    const bool lit = dev->rs[WL_D3D8_RS_LIGHTING] != 0;
    float mat[16], alpha = 0.0f, beta = 0.0f;
    bool ortho = false, used_range = false, half_fast = false;
    uint8_t xf_why, bind = 0, bind_alpha = 0;
    unsigned n, k;
    D3d8Combine comb;
    D3d8StencilDraw sten;
    D3d8FfDraw ffd;
    D3d8CachedDraw cd;
    WlGxDirectLayout layout;
    const D3d8ProgramWords *pw = &dev->words;

    memset(m, 0, sizeof *m);
    if (x == NULL || !x->direct || x->palette || dev->in_begin || rhw || decl == NULL || dev->vs != NULL ||
        dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0) {
        return WL_D3D8_ZGX_SHAPE;
    }
    if (dev->rs[WL_D3D8_RS_STENCILENABLE] != 0 || d3d8_fog_vertex(dev)) {
        return WL_D3D8_ZGX_STATE;
    }
    dev->draw++; // (begin's: the textures this draw takes kept for it; d3d8_ff_cached's words are this draw's)
    if (!d3d8_stencil_begin(dev, &sten) || sten.remap || sten.zset) {
        return WL_D3D8_ZGX_STATE;
    }
    composite(dev, mat);
    if (!depth_of_w(mat, &alpha, &beta, &ortho)) {
        return WL_D3D8_ZGX_DEPTH;
    }
    // ---- begin's order: the program with the half last drawn, the lights, the half settled, the program again where it moved
    dev->lit_half = lit && dev->lit_half_last;
    d3d8_combine_nui(dev, &comb, &bind, &bind_alpha);
    if (comb.x.volume != 0 || comb.x.sphere != 0) {
        return WL_D3D8_ZGX_COMBINE;
    }
    xf_why = comb.colors != 1u ? (uint8_t)WL_D3D8_FFWHY_COLORS : 0u;
    d3d8_ff_begin(dev, 0u, decl, xf_why, &ffd);
    if (lit && ffd.gx_lit && ffd.half_pending) {
        D3d8FfRange rg;
        const bool vrange = x->has_color && ffd.vtx_material;
        const bool pt_pending = ffd.pt_pending;

        used_range = vrange;
        memcpy(m->lh_a, ffd.lh_a, sizeof m->lh_a);
        memcpy(m->lh_b, ffd.lh_b, sizeof m->lh_b);
        for (k = 0; k < 3u; k++) {
            rg.c_lo[k] = vrange ? x->color_lo[k] : 0.0f;
            rg.c_hi[k] = vrange ? x->color_hi[k] : 1.0f;
            rg.p_lo[k] = x->box_lo[k];
            rg.p_hi[k] = x->box_hi[k];
        }
        rg.p_known = x->box_known;
        rg.vpos = NULL, rg.vstep = rg.vcount = 0;
        half_fast = !pt_pending && d3d8_ff_half_holds(rg.c_lo, rg.c_hi, m->lh_b, m->lh_a);
        dev->x.bv_vtx = vrange && x->vtx != NULL && x->vtx_n != 0u ? x->vtx : NULL;
        dev->x.bv_n = dev->x.bv_vtx != NULL ? x->vtx_n : 0u;
        dev->x.bv_key = x->vtx_key;
        if (!d3d8_ff_known(dev, decl, &rg, &ffd) && market && vrange && !ortho) {
            const uint8_t why = ffd.why;

            if (d3d8_ff_zone_market(dev, decl, &rg, &ffd)) {
                m->market_why = why;
            }
        }
        dev->x.bv_vtx = NULL;
        dev->x.bv_n = 0u;
    }
    if (lit && !ffd.gx_lit) {
        return WL_D3D8_ZGX_CPULIT; // (the processor's lights: a point light GX cannot give, a light too bright to be exact)
    }
    if (lit && ffd.vtx_material && !x->has_color) {
        return WL_D3D8_ZGX_COLORS;
    }
    if (lit && !m->market_why) {
        dev->lit_half_last = ffd.half;
    }
    if (ffd.half != dev->lit_half) {
        dev->lit_half = ffd.half;
        d3d8_combine_nui(dev, &comb, &bind, &bind_alpha);
        if (comb.x.volume != 0 || comb.x.sphere != 0) {
            return WL_D3D8_ZGX_COMBINE;
        }
    }
    if ((comb.looked & ~1u) != 0u || (comb.textures[0] != NULL && (comb.textures[0]->linear || comb.textures[0]->x.kind != D3D8_KIND_2D ||
                                                                   comb.textures[0]->gx_format == WL_GX_TEX_C8))) {
        return WL_D3D8_ZGX_TEXTURE; // (one stage, a 2D texture neither linear nor paletted: the binds and the map's tag the caller's)
    }
    if (!d3d8_ff_cached(dev, &comb, decl, &ffd, &cd) || cd.count > D3D8_DL_WORDS) {
        return WL_D3D8_ZGX_COORDS;
    }
    if (cd.count != 0 || (cd.derived.colors & ~1u) != 0 || ((cd.derived.colors & 1u) && !x->has_color)) {
        return WL_D3D8_ZGX_COLORS;
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        if ((pw->sent & (1u << n)) && (dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX] & 3u) != 0) {
            return WL_D3D8_ZGX_COORDS;
        }
    }
    // ---- the layout (begin's, then d3d8_ff_words_layout's fields)
    memset(&layout, 0, sizeof layout);
    layout.colors = comb.colors;
    layout.texcoords = comb.texcoords;
    d3d8_ff_layout(&ffd, &layout);
    if (pw->draw != dev->draw || pw->sphere != 0 || pw->generated != 0 || layout.matrix_index || (layout.texcoord_s & pw->sent) != 0 ||
        pw->texgen != 0) {
        return WL_D3D8_ZGX_COORDS; // (no texgen: a texture transform or a linear texture's scale is today's way)
    }
    {
        bool d_normal = layout.lit != 0, d_color = false;
        uint32_t d_words, c;

        for (c = 0; c < 2u; c++) {
            if (layout.colors <= c || (layout.colors_register & (1u << c))) {
                continue;
            }
            if (c != 0 || !x->has_color) {
                return WL_D3D8_ZGX_COLORS;
            }
            d_color = true;
        }
        d_words = 3u + (d_normal ? 3u : 0u) + (d_color ? 1u : 0u);
        for (n = 0; n < D3D8_STAGES; n++) {
            d_words += (pw->sent >> n & 1u) * 2u;
        }
        m->tag = 0x80000000u | (d_normal ? 1u : 0u) | (d_color ? 2u : 0u) | (uint32_t)pw->sent << 2 | (d_words & 0xFFFFu) << 12;
    }
    layout.matrix_index = 0u;
    layout.texcoords = pw->sent;
    layout.texcoords_generated = pw->generated;
    layout.texcoords_projected = pw->sphere;
    layout.texcoords_sphere = pw->sphere;
    m->layout = layout;
    // ---- the raster (d3d8_raster_apply's values) and the fog's type (fog_apply's; its planes and values the draw's)
    if (!d3d8_raster_of_zgx(dev, !ortho, &m->r, &m->fog_type)) {
        return WL_D3D8_ZGX_STATE;
    }
    m->tev = comb.tev;
    m->bind = bind, m->bind_alpha = bind_alpha;
    m->has_tex = comb.textures[0] != NULL;
    m->tex0 = comb.textures[0];
    m->tex_kind = comb.textures[0] != NULL ? (uint8_t)(1u | (uint32_t)comb.textures[0]->contents << 1 |
                                                       (uint32_t)comb.textures[0]->has_alpha_map << 3)
                                           : 0u;
    m->sampler[0] = dev->tss[0][WL_D3D8_TSS_ADDRESSU];
    m->sampler[1] = dev->tss[0][WL_D3D8_TSS_ADDRESSV];
    m->sampler[2] = dev->tss[0][WL_D3D8_TSS_MAGFILTER];
    m->sampler[3] = dev->tss[0][WL_D3D8_TSS_MINFILTER];
    m->sampler[4] = dev->tss[0][WL_D3D8_TSS_MIPFILTER];
    m->ortho = ortho;
    // ---- the light set (the instance's lights, made for this draw's colour range and box)
    m->lit = lit;
    if (lit) {
        m->lighting = ffd.lighting;
        m->material = ffd.material;
        m->vtx_material = ffd.vtx_material;
        m->eye = ffd.eye;
        m->half = ffd.half;
        m->used_range = used_range;
        m->half_fast = used_range && half_fast;
        m->inst = ffd.pl_kept != 0 || ffd.pl_dropped != 0 || ffd.point || ffd.by_vtx || m->market_why;
        memcpy(m->c_lo, x->color_lo, sizeof m->c_lo);
        memcpy(m->c_hi, x->color_hi, sizeof m->c_hi);
    }
    dev->tev_last = NULL; // (the program GX holds is no longer the device's last)
    return WL_D3D8_ZGX_OK;
}

// The derived layout must have direct XYZ, normal and vertex material, plus optional UV0.
static uint8_t zgx_strip_words(uint32_t tag) {
    if (tag == (0x80000007u | (9u << 12))) {
        return 9;
    }
    return tag == (0x80000003u | (7u << 12)) ? 7 : 0;
}

uint32_t wl_d3d8_zgx_strip_room(WlD3d8Device *dev, uint32_t tag, uint32_t n) {
    const uint8_t order = zgx_strip_words(tag);
    uint32_t chunks, refs;
    Prims p;

    if (!order || !prims_shape(dev, 6u, n, &p)) {
        return 0;
    }
    chunks_of(&p, &chunks, &refs);
    return wl_gx_direct_list_room(wl_gx_list_shape_of(0, &order, 1), order, chunks, refs);
}

bool wl_d3d8_zgx_strip_record(WlD3d8Device *dev, uint32_t tag, const uint32_t *words, uint32_t n,
                              void *memory, uint32_t bytes, WlGxDirectList *out) {
    const uint8_t order = zgx_strip_words(tag);
    WlGxListRec rec;
    Prims p;

    memset(out, 0, sizeof *out);
    if (!order || !words || !prims_shape(dev, 6u, n, &p) || !wl_gx_list_rec_begin(&rec, memory, bytes)) {
        return false;
    }
    for (uint32_t from = 0; ; ) {
        const uint32_t take = p.n - from < EMIT_CHUNK ? p.n - from : EMIT_CHUNK;
        const WlGxDirectGather gather = {words + (size_t)from * 9u, 9u, order};

        wl_gx_list_rec_primitive(&rec, p.gx, take);
        wl_gx_list_rec_gather(&rec, &order, 1, NULL, 0, take, &gather, 1);
        wl_gx_list_rec_close(&rec);
        if (from + take == p.n) {
            break;
        }
        from += take - 2u;
    }
    const uint32_t written = wl_gx_list_rec_end(&rec);
    if (!written) {
        return false;
    }
    wl_gpu_buffer_commit_nosync(memory, written);
    *out = (WlGxDirectList){.data = memory, .bytes = written, .primitives = rec.primitives,
                            .vertices = rec.vertices, .shape = wl_gx_list_shape_of(0, &order, 1), .tag = tag};
    return true;
}

void wl_d3d8_zgx_market_committed(WlD3d8Device *dev) {
    dev->lit_half_last = false;
}

// (zonegx 2) a light set made alone: the light step of wl_d3d8_zgx_make (begin's step with no vertices, then d3d8_ff_known with the
// entry's range where begin leaves the choice pending), for the device's lights now (the caller's: gfx_gx.c set_lighting of State's)
// and the instance's world-view wv. The runtime's pkt_light_made_as made for the native way: where d3d8_ff_lamp_ok takes the draw,
// d3d8_ff_lamp (begin's step and d3d8_ff_known's in one, light.c's proof, the runtime's C8 dry check), else the two steps as the make
// takes them. Only m's light set's fields are written (lit .. material, as wl_d3d8_zgx_make writes them); the device's light
// counters and its brightvtx and last-why notes put back (a set made counts no draw). The make's refusals before its light step
// (the shape, the stencil, the depth, the combine) are the recipe's: the caller makes a set alone only under a kept recipe of the
// same key, which a make that passed them made; the colours' count (begin's xf_why) the same. WL_D3D8_ZGX_OK, CPULIT, COLORS or SHAPE
unsigned wl_d3d8_zgx_lmake(WlD3d8Device *dev, const WlD3d8External *x, const float wv[16], WlD3d8ZgxMat *m) {
    const D3d8Decl *decl = d3d8_decl_current(dev);
    D3d8FfDraw ffd;
    bool used_range = false, half_fast = false;
    float lh_a[3] = {0.0f, 0.0f, 0.0f}, lh_b[3] = {0.0f, 0.0f, 0.0f};
    const __typeof__(dev->x.bv_pend) bv_pend = dev->x.bv_pend;
    const __typeof__(dev->x.bv_pend_n) bv_pend_n = dev->x.bv_pend_n;
    WlD3d8DrawStats *ds = &dev->dstats;
    const uint32_t keep[] = {ds->lh_draws, ds->lh_split, ds->lh_bright, ds->lh_bound_draws, ds->lh_tol_draws, ds->pl_draws,
                             ds->pl_lights, ds->pl_dropped, ds->pl_straddle, ds->pl_eye, ds->pv_draws, ds->ff_unnormal,
                             ds->bv_draws, ds->bv_vertices, ds->bv_kept};
    const __typeof__(dev->x.ff_last_why) last_why = dev->x.ff_last_why;
    unsigned k;

    if (x == NULL || !x->direct || x->palette || dev->in_begin || decl == NULL || dev->vs != NULL ||
        dev->rs[WL_D3D8_RS_LIGHTING] == 0 || dev->rs[WL_D3D8_RS_VERTEXBLEND] != 0 ||
        (dev->fvf & D3D8_FVF_POSITION_MASK) == D3D8_FVF_XYZRHW) {
        return WL_D3D8_ZGX_SHAPE;
    }
    // (the device's world and world-view the instance's, as wl_d3d8_zgx_class and begin's d3d8_ff_world_view leave them)
    memcpy(dev->transform[6], wv, sizeof dev->transform[6]);
    d3d8_ff_world_view(dev, wv, dev->x.wv, dev->x.nwv);
    dev->x.wv_ok = true;
    dev->x.bv_pend = 0;
    if (d3d8_ff_lamp_ok(dev)) {
        bool vrange = false, pend = false, pt = false;

        if (d3d8_ff_lamp(dev, decl, x, false, &vrange, &pend, &pt, &ffd) && pend) {
            used_range = vrange;
            if (!pt) {
                float c_lo[3], c_hi[3];

                memcpy(lh_a, ffd.ch_a, sizeof lh_a);
                memcpy(lh_b, ffd.ch_b, sizeof lh_b);
                for (k = 0; k < 3u; k++) {
                    c_lo[k] = vrange ? x->color_lo[k] : 0.0f;
                    c_hi[k] = vrange ? x->color_hi[k] : 1.0f;
                }
                half_fast = d3d8_ff_half_holds(c_lo, c_hi, lh_b, lh_a);
            }
        }
    } else if ((d3d8_ff_begin(dev, 0u, decl, 0u, &ffd), ffd.gx_lit && ffd.half_pending)) {
        D3d8FfRange rg;
        const bool vrange = x->has_color && ffd.vtx_material;
        const bool pt_pending = ffd.pt_pending;

        used_range = vrange;
        memcpy(lh_a, ffd.lh_a, sizeof lh_a);
        memcpy(lh_b, ffd.lh_b, sizeof lh_b);
        for (k = 0; k < 3u; k++) {
            rg.c_lo[k] = vrange ? x->color_lo[k] : 0.0f;
            rg.c_hi[k] = vrange ? x->color_hi[k] : 1.0f;
            rg.p_lo[k] = x->box_lo[k];
            rg.p_hi[k] = x->box_hi[k];
        }
        rg.p_known = x->box_known;
        rg.vpos = NULL, rg.vstep = rg.vcount = 0;
        half_fast = !pt_pending && d3d8_ff_half_holds(rg.c_lo, rg.c_hi, lh_b, lh_a);
        dev->x.bv_vtx = vrange && x->vtx != NULL && x->vtx_n != 0u ? x->vtx : NULL;
        dev->x.bv_n = dev->x.bv_vtx != NULL ? x->vtx_n : 0u;
        dev->x.bv_key = x->vtx_key;
        if (!d3d8_ff_known(dev, decl, &rg, &ffd)) {
            ffd.gx_lit = false;
        }
        dev->x.bv_vtx = NULL;
        dev->x.bv_n = 0u;
    }
    dev->x.bv_pend = bv_pend, dev->x.bv_pend_n = bv_pend_n, dev->x.ff_last_why = last_why;
    ds->lh_draws = keep[0], ds->lh_split = keep[1], ds->lh_bright = keep[2], ds->lh_bound_draws = keep[3];
    ds->lh_tol_draws = keep[4], ds->pl_draws = keep[5], ds->pl_lights = keep[6], ds->pl_dropped = keep[7];
    ds->pl_straddle = keep[8], ds->pl_eye = keep[9], ds->pv_draws = keep[10], ds->ff_unnormal = keep[11];
    ds->bv_draws = keep[12], ds->bv_vertices = keep[13], ds->bv_kept = keep[14];
    if (!ffd.gx_lit) {
        m->market_why = ffd.why;
        return WL_D3D8_ZGX_CPULIT;
    }
    if (ffd.vtx_material && !x->has_color) {
        return WL_D3D8_ZGX_COLORS;
    }
    m->lit = true;
    m->lighting = ffd.lighting;
    m->material = ffd.material;
    m->vtx_material = ffd.vtx_material;
    m->eye = ffd.eye;
    m->half = ffd.half;
    m->used_range = used_range;
    m->half_fast = used_range && half_fast;
    m->inst = ffd.pl_kept != 0 || ffd.pl_dropped != 0 || ffd.point || ffd.by_vtx;
    memcpy(m->lh_a, lh_a, sizeof m->lh_a);
    memcpy(m->lh_b, lh_b, sizeof m->lh_b);
    memcpy(m->c_lo, x->color_lo, sizeof m->c_lo);
    memcpy(m->c_hi, x->color_hi, sizeof m->c_hi);
    return WL_D3D8_ZGX_OK;
}

bool wl_d3d8_zgx_class(WlD3d8Device *dev, const float wv[16], uint32_t zbias, bool lit_eye, WlD3d8ZgxClass *c) {
    float mat[16], alpha = 0.0f, beta = 0.0f, bias;

    memset(c, 0, sizeof *c);
    composite_world(dev, wv, mat);
    if (!depth_of_w(mat, &alpha, &beta, &c->ortho)) {
        return false;
    }
    d3d8_ff_world_view(dev, wv, c->wvm, c->nwv);
    // (the device's world and world-view the instance's, as begin and pkt_class leave them: d3d8_ff_eye and the next begin read them)
    memcpy(dev->transform[6], wv, sizeof dev->transform[6]);
    memcpy(dev->x.wv, c->wvm, sizeof dev->x.wv);
    memcpy(dev->x.nwv, c->nwv, sizeof dev->x.nwv);
    dev->x.wv_ok = true;
    c->eye = d3d8_ff_eye_of(dev, c->wvm);
    bias = d3d8_depth_bias_of(dev, zbias);
    ext_xf(dev, mat, c->ortho, alpha, beta, bias, c->pos, c->proj, &c->fn, &c->ffar);
    memcpy(c->pos_e, c->pos, sizeof c->pos_e);
    memcpy(c->proj_e, c->proj, sizeof c->proj_e);
    if (lit_eye && !c->ortho) { // (begin's: a lit draw in eye mode, its light set's eye - a point light's too - the caller's)
        d3d8_ff_eye(dev, c->pos_e, c->proj_e);
    }
    c->flip = d3d8_ff_eye_flip(dev);
    return true;
}

void wl_d3d8_zgx_lights(const WlD3d8ZgxMat *m, const WlD3d8ZgxClass *c, bool eye) {
    WlGxDirectLighting l = m->lighting;

    d3d8_ff_normal_rows(c->nwv, eye && c->flip, l.normal_matrix);
    if (!wl_gx_direct_lighting_normal(&l)) {
        wl_gx_direct_lighting(&l);
    }
}

void wl_d3d8_zgx_fog(const WlD3d8ZgxMat *m, const WlD3d8ZgxClass *c, float start, float end, float density, uint32_t color,
                     WlGxDirectFog *out) {
    memset(out, 0, sizeof *out);
    out->type = m->fog_type;
    d3d8_raster_fog_shape(out, start, end, density);
    out->near = c->fn;
    out->far = c->ffar;
    out->rgba = d3d8_gx_rgba(color);
}

bool wl_d3d8_zgx_touch(WlD3d8Device *dev, void *texture) {
    D3d8Texture *t = (D3d8Texture *)texture;
    const void *img[3];

    if (t == NULL) {
        return true;
    }
    img[0] = t->image, img[1] = t->alpha_image, img[2] = t->tlut_entries;
    return d3d8_texture_touch(dev, t, t->key, img);
}

// (zonegx 3) a submesh's bind kept in the port's plan, made right after wl_d3d8_nui_texture and wl_d3d8_nui_bind bound it with
// the recipe's states (the device's stage 0 holding them): the entry, its copy's memories and key (the touch's test), its shape,
// stage 0's six sampler states and the sampler d3d8_texture_bind made of them (made once here). false: not kept (a paletted one)
bool wl_d3d8_zgx_bind_keep(WlD3d8Device *dev, void *texture, uint8_t bind, uint8_t bind_alpha, WlD3d8ZgxBind *b) {
    D3d8Texture *t = (D3d8Texture *)texture;
    bool known = false;

    memset(b, 0, sizeof *b);
    if (t == NULL || !t->valid || t->gx_format == WL_GX_TEX_C8) {
        return false;
    }
    d3d8_texture_sampler_of_stage(dev, 0, t, b->tss, &known, &b->s);
    b->t = t;
    b->key = t->key;
    b->img[0] = t->image, b->img[1] = t->alpha_image, b->img[2] = t->tlut_entries;
    b->shape = (uint8_t)((t->pow2 ? 1u : 0u) | (t->levels > 1u ? 2u : 0u));
    b->bind = bind, b->bind_alpha = bind_alpha;
    b->known = known;
    b->ok = true;
    return true;
}

// (zonegx 3) the kept bind sent: the touch (the copy the same, the write watch asked, its use stamped, as a lookup stamps it),
// stage 0's LOD bias the one the sampler was made under (of the six states the only one the recipe's words do not hold), then
// wl_d3d8_nui_bind's binds (the alpha map, then the colour map) with the kept states and sampler: GX given what the lookup and
// that bind would give it. false: nothing sent (the caller's lookup and bind)
bool wl_d3d8_zgx_bind_send(WlD3d8Device *dev, const WlD3d8ZgxBind *b) {
    D3d8Texture *t = (D3d8Texture *)b->t;

    if (!b->ok || t == NULL || dev->tss[0][WL_D3D8_TSS_MIPMAPLODBIAS] != b->tss[5] || t->gx_format == WL_GX_TEX_C8 ||
        (uint8_t)((t->pow2 ? 1u : 0u) | (t->levels > 1u ? 2u : 0u)) != b->shape || !d3d8_texture_touch(dev, t, b->key, b->img)) {
        return false;
    }
    if (b->bind_alpha & 1u) {
        d3d8_texture_bind_given(dev, 4, &t->alpha_obj, b->tss, b->known, &b->s);
    }
    if (b->bind & 1u) {
        d3d8_texture_bind_given(dev, 0, &t->obj, b->tss, b->known, &b->s);
    }
    return true;
}

// (zonegx 3) the class's normal rows as wl_d3d8_zgx_lights sends them (its call: d3d8_ff_normal_rows of the class's normals'
// matrix, GX's eye z negated where eye and the projection flips it)
void wl_d3d8_zgx_normal_rows(const WlD3d8ZgxClass *c, bool eye, float out[3][3]) {
    d3d8_ff_normal_rows(c->nwv, eye && c->flip, out);
}

// (zonegx 3) a class the caller kept for the same world-view, z bias and eye form under the same device inputs (its
// wl_d3d8_zgx_class_env): the device's world and world-view left as wl_d3d8_zgx_class leaves them (the instance's)
void wl_d3d8_zgx_class_again(WlD3d8Device *dev, const float wv[16], const WlD3d8ZgxClass *c) {
    memcpy(dev->transform[6], wv, sizeof dev->transform[6]);
    memcpy(dev->x.wv, c->wvm, sizeof dev->x.wv);
    memcpy(dev->x.nwv, c->nwv, sizeof dev->x.nwv);
    dev->x.wv_ok = true;
}

// (zonegx 3) every input of wl_d3d8_zgx_class but the world-view, z bias and eye form, as WL_D3D8_ZGX_ENV_WORDS words: the
// device's view and projection (composite_world, the eye's tests and form), the viewport's depth (ext_xf), the depth bias states
// and scale (d3d8_depth_bias_of), the eye's switches
void wl_d3d8_zgx_class_env(const WlD3d8Device *dev, uint32_t out[WL_D3D8_ZGX_ENV_WORDS]) {
    uint32_t n = 0;

    memcpy(out + n, dev->transform[0], 64), n += 16;
    memcpy(out + n, dev->transform[1], 64), n += 16;
    memcpy(out + n, &dev->vp.min_z, 4), n++;
    memcpy(out + n, &dev->vp.max_z, 4), n++;
    memcpy(out + n, &dev->zscale, 4), n++;
    out[n++] = dev->rs[WL_D3D8_RS_SOLIDOFFSETENABLE];
    out[n++] = dev->rs[WL_D3D8_RS_POLYGONOFFSETZSLOPESCALE];
    out[n++] = dev->rs[WL_D3D8_RS_POLYGONOFFSETZOFFSET];
    out[n++] = d3d8_ff_eye_switches();
    _Static_assert(16 + 16 + 3 + 3 + 1 == WL_D3D8_ZGX_ENV_WORDS, "the class's inputs' words");
}

void wl_d3d8_zgx_counts(WlD3d8Device *dev, uint32_t draws, uint32_t vertices) {
    dev->draw += draws;
    dev->stats.draws += draws;
    dev->stats.vertices += vertices;
    dev->dstats.ext_draws += draws;
    dev->dstats.ext_direct += draws;
    dev->dstats.ext_list_calls += draws;
    dev->dstats.ext_indices += vertices;
    dev->dstats.vbc_refs += vertices;
    dev->dstats.xf_draws += draws;
}

void wl_d3d8_zgx_leave(WlD3d8Device *dev, bool lit_half) {
    if (dev == NULL) {
        return;
    }
    dev->tev_last = NULL; // (the program GX holds is the native way's)
    dev->lit_half = lit_half;
    g_z3.armed = false;
    g_xw.ok = false;
}

void wl_d3d8_zgx_fog_set(const WlGxDirectFog *fog) {
    d3d8_raster_fog_set(fog);
}

bool wl_d3d8_zgx_half_holds(const float lo[3], const float hi[3], const float b[3], const float a[3]) {
    return d3d8_ff_half_holds(lo, hi, b, a);
}
