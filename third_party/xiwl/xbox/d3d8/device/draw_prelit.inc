// SPDX-License-Identifier: MIT
// Part of draw.c. The normal-less creator passes arrive as three *separate*, already expanded streams.
// Replace only the fetch/light/word conversion; both arms use the ordinary state and emit_refs' chunks.
static bool prelit_streams(WlD3d8Device *dev, const D3d8Decl *decl, const D3d8Combine *comb,
                           uint32_t m, const uint8_t *data[3]) {
    static const uint8_t reg[] = {D3D8_VSDE_POSITION, D3D8_VSDE_TEXCOORD0, D3D8_VSDE_DIFFUSE};
    static const uint8_t type[] = {D3D8_VSDT_FLOAT3, D3D8_VSDT_FLOAT2, D3D8_VSDT_D3DCOLOR};
    static const uint8_t stride[] = {12, 8, 4};
    const uint32_t *rs = dev->rs;
    const uint32_t tci = dev->tss[0][WL_D3D8_TSS_TEXCOORDINDEX];
    const uint32_t flags = dev->tss[0][WL_D3D8_TSS_TEXTURETRANSFORMFLAGS];

    // ffarrays' first light decision already requires an XF draw, lighting on, one colour, no blend
    // weights/specular, and rejects GX lighting for the actual emissive source. No pending second
    // combine or generated GX layout, other coordinate sets, volume accumulators or trace reads.
    if (dev->lit_half || dev->words.draw == dev->draw || dev->trace_draws || dev->x.bv_pend ||
        !d3d8_ff_lamp_ok(dev) || dev->x.current == 0 || dev->x.back_w != 640 || dev->x.back_h != 480 ||
        dev->anamorphic || dev->cfg.width != 512 || dev->cfg.height != 512 ||
        decl->count != 3 || decl->streams != 7 || m > 1002 || comb->texcoords != 1 ||
        comb->x.sphere || comb->x.volume || tci != 0 || (flags != 0 && flags != 2) ||
        rs[WL_D3D8_RS_STENCILENABLE] || rs[WL_D3D8_RS_TWOSIDEDLIGHTING] || rs[WL_D3D8_RS_LOCALVIEWER] ||
        rs[WL_D3D8_RS_NORMALIZENORMALS] || rs[WL_D3D8_RS_COLORVERTEX] != 1 ||
        rs[WL_D3D8_RS_DIFFUSEMATERIALSOURCE] != 0 || rs[WL_D3D8_RS_AMBIENTMATERIALSOURCE] != 1 ||
        rs[WL_D3D8_RS_EMISSIVEMATERIALSOURCE] != 1 || rs[WL_D3D8_RS_SPECULARMATERIALSOURCE] != 2 ||
        dev->material.diffuse[3] != 1.0f || (dev->lights_on != 0 && dev->lights_on != 15u)) {
        return false;
    }
    for (unsigned c = 0; c < 3; ++c) {
        if (!isfinite(dev->material.diffuse[c])) { // light_vertex adds Md * 0, including for zero lamps
            return false;
        }
    }
    for (unsigned i = 0; (dev->lights_on >> i) != 0; ++i) {
        const WlD3d8Light *l = &dev->lights[i];
        if (l->type != 3u || l->ambient[0] != 0 || l->ambient[1] != 0 || l->ambient[2] != 0) {
            return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        const D3d8Element *el = &decl->el[i];
        const uint32_t va = dev->stream[i].va, bytes = m * stride[i];
        if (el->stream != i || el->reg != reg[i] || el->type != type[i] || el->offset != 0 ||
            dev->stream[i].stride != stride[i] || va == 0 || (uint64_t)va + bytes > 0x100000000ull ||
            !(data[i] = d3d8_guest(dev, va, bytes))) {
            return false;
        }
    }
    return true;
}

// Without a normal all N.L vanish. Me = Ma = COLOR1, all La = 0: for each byte b, round and
// saturate b + b*Ga/255 *at the vertex*. Md.a is 1 even when COLOR1.a is zero. Only the global
// ambient goes into this table; the stream bytes are read anew on every submission.
static uint8_t prelit_rgb[3][256];
static uint32_t prelit_ambient = UINT32_MAX;

static void prelit_table(uint32_t ambient) {
    ambient &= 0xffffffu;
    if (ambient != prelit_ambient) {
        for (unsigned c = 0; c < 3; ++c) {
            unsigned g = (ambient >> (16 - 8 * c)) & 255u;
            for (unsigned b = 0; b <= 255; ++b) {
                unsigned v = b + (b * g + 127) / 255;
                prelit_rgb[c][b] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
        prelit_ambient = ambient;
    }
}

// Build the entire draw before skipping the ordinary fetch. Nothing has been emitted if a span,
// scratch allocation or vertex fails. Both writers use dev->gx, which lives through this draw.
static uint32_t *prelit_words(WlD3d8Device *dev, const Emit *e, uint32_t m) {
    const uint8_t *data[3];
    uint32_t *words;
    float in[D3D8_REGS][4] = {{0}};
    // Let the ordinary draw grow (or refuse) its scratch in its usual order. Even without
    // fetching, account for the input scratch so the same pieces survive the next Present.
    if (!dev->inputs || dev->inputs_cap < m || !dev->verts || dev->verts_cap < m ||
        !dev->gx || dev->gx_cap < words_need(m, 6) ||
        !prelit_streams(dev, e->decl, e->comb, m, data) || !d3d8_draw_scratch(dev, m)) {
        return NULL;
    }
    words = d3d8_words_room(dev, m, 6);
    prelit_table(dev->rs[WL_D3D8_RS_AMBIENT]);
    for (uint32_t i = 0; i < m; ++i) {
        uint32_t *w = words + 6u * i;
        const uint8_t *bgra = data[2] + 4u * i;
        float uv[2];
        for (unsigned c = 0; c < 3; ++c) {
            w[c] = wl_rd_le32(data[0] + 12u * i + 4u * c);
            if ((w[c] & 0x7f800000u) == 0x7f800000u) {
                return NULL;
            }
        }
        for (unsigned c = 0; c < 2; ++c) {
            uint32_t u = wl_rd_le32(data[1] + 8u * i + 4u * c);
            memcpy(&in[D3D8_VSDE_TEXCOORD0][c], &u, sizeof u);
        }
        w[3] = (uint32_t)prelit_rgb[0][bgra[2]] << 24 | (uint32_t)prelit_rgb[1][bgra[1]] << 16 |
               (uint32_t)prelit_rgb[2][bgra[0]] << 8 | 255u;
        // In particular a linear texture may have a size transform followed by its reciprocal scale.
        // Do both ordinary operations, even when they appear to cancel.
        d3d8_ff_texcoord(dev, 0, e->decl, (const float (*)[4])in, e->comb, uv);
        if (!isfinite(uv[0]) || !isfinite(uv[1])) {
            return NULL;
        }
        w[4] = f_word(uv[0]);
        w[5] = f_word(uv[1]);
    }
    return words;
}

static void prelit_emit(WlD3d8Device *dev, const Emit *e, const Prims *p, uint32_t m, uint32_t *words, bool dry) {
    if (dry) {
        for (uint32_t i = 0; i < m; ++i) {
            uint32_t *w = words + 6u * i;
            uint32_t ref[6];
            vertex_words(dev, e, i, 1, false, ref);
            dev->dstats.prelit_bad_vertices += memcmp(ref, w, sizeof ref) != 0;
            memcpy(w, ref, sizeof ref);
        }
    }
    dev->dstats.prelit_draws++;
    dev->dstats.prelit_vertices += m;
    dev->dstats.prelit_dry_draws += dry;
    dev->dstats.emit_words++;
    dev->dstats.emit_vertices += m;
    emit_refs(dev, p, words, 6);
}
