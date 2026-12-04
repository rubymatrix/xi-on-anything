/*
 * The scene renderer on Direct3D 12 (gfx.h's gfx_world_draw, gfx_chars_draw
 * and gfx_shadow_begin), included by gfx_d3d12.c. It follows gfx_metal.m: the
 * zone and the characters lit as the game lights them, with the sun's and
 * moon's cascaded shadows. The lamps, occlusion, bounce light and highlights
 * are Metal's alone for now.
 *
 * It has a root signature of its own (SR_*), set for its draws and the
 * back end's put back after them. The shaders are gfx_scene_hlsl.h's.
 *
 * Shadow maps: the zone's (32-bit, a layer per cascade, kept), the
 * characters' in the first two cascades (16-bit, half size) and the one
 * fitted round the near characters (16-bit). The characters' are drawn at a
 * frame's end and read by the next (gfx_scene_shadow.h). Their buffers and
 * textures are pinned until then: an upload moves a pinned buffer to new
 * storage, and a pinned buffer's or texture's destroy waits for the frame's
 * end (scn_late).
 */
#include "gfx_scene_hlsl.h"
#include "gfx_scene_shadow.h"

enum {
	SR_WF, /* CBV b0 */
	SR_WD, /* b1: 16 constants */
	SR_SH, /* CBV b2 */
	SR_T0, /* raw and structured SRVs t0..t3 */
	SR_T2D = SR_T0 + 4,
	SR_TARR,
	SR_SAMP,
	SR_COUNT,
};

/* The frame's constants (WF) and a draw's (WD) in gfx_scene_hlsl.h. */
struct scn_wf {
	float m[16];
	float params[4];
};
struct scn_wd {
	uint32_t inst, flags, palette, state;
	uint32_t mirror, tex, samp, zm;
	uint32_t cm, ct, pad[2];
	float lag[4];
};

/* A character taken for the layers drawn at the frame's end. */
struct scn_item {
	Slab *vs, *us, *is;
	D3D12_GPU_VIRTUAL_ADDRESS vb, uv, ib;
	uint32_t ibsize;
	GfxTex *tex;
	uint32_t samp;
	uint32_t index_size, first, count, prim, palette, state, mirror;
	float at[3];
	uintptr_t key;
	uint32_t base, n; /* the layers it goes into, in a pass */
};

struct scn_map {
	ID3D12Resource *res;
	D3D12_RESOURCE_STATES state;
	int32_t srv, dsv[GFX_SHADOW_CASCADES];
	uint32_t layers;
};

/* Storage freed at the frame's end: a slab block, or a resource's own. */
struct scn_late {
	Slab *slab;
	uint32_t off;
};

static struct {
	int tried;
	ID3D12RootSignature *root;
	Map shaders, pipes;
	int on; /* this batch's draws are shadowed */
	struct shu u;
	D3D12_GPU_VIRTUAL_ADDRESS ugpu; /* u in the ring */
	struct scn_map zmap, cmap, cmt;
	uint32_t size, fsize;
	struct sh_book bk;
	struct scn_item *items;
	uint32_t nitems, capitems;
	struct scn_late *late;
	uint32_t nlate, caplate;
	GfxTex **late_tex;
	uint32_t nlate_tex, caplate_tex;
} g_scn;

/* --- pinned storage --- */
static void scn_late(Slab *s, uint32_t off)
{
	if (g_scn.nlate == g_scn.caplate) {
		g_scn.caplate = g_scn.caplate ? g_scn.caplate * 2 : 64;
		g_scn.late = (struct scn_late *)realloc(
			g_scn.late, g_scn.caplate * sizeof *g_scn.late);
	}
	g_scn.late[g_scn.nlate++] = (struct scn_late){ s, off };
}

static void scn_late_tex(GfxTex *t)
{
	if (g_scn.nlate_tex == g_scn.caplate_tex) {
		g_scn.caplate_tex = g_scn.caplate_tex ? g_scn.caplate_tex * 2 :
							64;
		g_scn.late_tex = (GfxTex **)realloc(
			g_scn.late_tex,
			g_scn.caplate_tex * sizeof *g_scn.late_tex);
	}
	g_scn.late_tex[g_scn.nlate_tex++] = t;
}

/* After the frame's last use: what waited goes the usual way. */
static void scn_late_flush(void)
{
	for (uint32_t i = 0; i < g_scn.nlate; ++i)
		store_free(g_scn.late[i].slab, g_scn.late[i].off);
	g_scn.nlate = 0;
	for (uint32_t i = 0; i < g_scn.nlate_tex; ++i) {
		g_scn.late_tex[i]->pin = 0;
		gfx_tex_destroy(g_scn.late_tex[i]);
	}
	g_scn.nlate_tex = 0;
}

static void slab_state(Slab *s, D3D12_RESOURCE_STATES want)
{
	list();
	D3D12_RESOURCE_STATES cur =
		s->list == g_list_id ? s->state : D3D12_RESOURCE_STATE_COMMON;

	if (cur != want)
		barrier(s->res, cur, want);
	s->state = want, s->list = g_list_id;
}

/* --- shaders and pipelines --- */
struct scn_skey {
	uint8_t ps, prog, pixel, atest, shadow, sv;
};

struct scn_pkey {
	uint8_t prog, pixel, atest, blend, cull, shadow, sv, pad;
	int32_t zbias;
	uint32_t color, dsv;
};

static ID3DBlob *scn_shader(struct scn_skey k)
{
	void *o = map_get(&g_scn.shaders, &k, sizeof k);

	if (o)
		return o == PIPE_FAILED ? NULL : (ID3DBlob *)o;
	static const char *const VS[] = { "", "world_vs", "char_vs", "zcast_vs",
					  "ccast_vs" };
	static const char *const PS[] = { "", "world_ps", "char_ps", "zcast_ps",
					  "ccast_ps" };
	static const char *const NAME[8] = { "W_PROG",	 "W_PIXEL", "W_ATEST",
					     "W_SHADOW", "W_SOFT",  "W_PROBE",
					     "W_CHARSH", "W_BAND" };
	int val[8] = { k.prog,
		       k.pixel,
		       k.atest,
		       k.shadow,
		       k.sv & 3,
		       (k.sv >> 2) & 3,
		       (k.sv & SHB_CHARSH) != 0,
		       (k.sv & SHB_BAND) != 0 };
	char v[8][8];
	D3D_SHADER_MACRO m[11];

	for (int i = 0; i < 8; ++i) {
		snprintf(v[i], sizeof v[i], "%d", val[i]);
		m[i].Name = NAME[i], m[i].Definition = v[i];
	}
	m[8].Name = "GFX_D3D12", m[8].Definition = "1";
	m[9].Name = k.ps ? "GFX_PS" : "GFX_VS", m[9].Definition = "1";
	m[10].Name = NULL, m[10].Definition = NULL;
	const char *entry = k.ps ? PS[k.prog] : VS[k.prog];
	ID3DBlob *code = NULL, *err = NULL;

	if (FAILED(D3DCompile(SCENE_HLSL, sizeof SCENE_HLSL - 1, "scene", m,
			      NULL, entry, k.ps ? "ps_5_1" : "vs_5_1",
			      D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES |
				      D3DCOMPILE_OPTIMIZATION_LEVEL3,
			      0, &code, &err))) {
		InterlockedIncrement(&g_failures);
		fprintf(stderr, "[recomp] gfx: scene shader %s failed: %s\n",
			entry,
			err ? (const char *)ID3D10Blob_GetBufferPointer(err) :
			      "?");
		code = NULL;
	}
	if (err)
		ID3D10Blob_Release(err);
	map_put(&g_scn.shaders, &k, sizeof k,
		code ? (void *)code : PIPE_FAILED);
	return code;
}

static ID3D12PipelineState *scn_pipe(const struct scn_pkey *k)
{
	void *o = map_get(&g_scn.pipes, k, sizeof *k);

	if (o)
		return o == PIPE_FAILED ? NULL : (ID3D12PipelineState *)o;
	int cast = k->prog >= 3, nops = k->prog == 3 && !k->atest;
	struct scn_skey s = { .prog = k->prog, .pixel = k->pixel };

	s.atest = k->atest;
	s.shadow = k->shadow;
	s.sv = k->sv;
	ID3DBlob *vs = scn_shader(s), *ps = NULL;
	ID3D12PipelineState *p = NULL;

	if (!nops)
		s.ps = 1, ps = scn_shader(s);
	if (vs && (ps || nops)) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;

		memset(&pd, 0, sizeof pd);
		pd.pRootSignature = g_scn.root;
		pd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
		pd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
		if (ps)
			pd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps),
			pd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
		D3D12_RENDER_TARGET_BLEND_DESC *c =
			&pd.BlendState.RenderTarget[0];

		c->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		c->SrcBlend = c->SrcBlendAlpha = D3D12_BLEND_ONE;
		c->DestBlend = c->DestBlendAlpha = D3D12_BLEND_ZERO;
		c->BlendOp = c->BlendOpAlpha = D3D12_BLEND_OP_ADD;
		c->LogicOp = D3D12_LOGIC_OP_NOOP;
		if (k->blend) {
			c->BlendEnable = TRUE;
			c->SrcBlend = c->SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
			c->DestBlend = c->DestBlendAlpha =
				D3D12_BLEND_INV_SRC_ALPHA;
		}
		pd.SampleMask = UINT_MAX;
		D3D12_RASTERIZER_DESC *r = &pd.RasterizerState;

		r->FillMode = D3D12_FILL_MODE_SOLID;
		r->CullMode = k->cull == 2 ? D3D12_CULL_MODE_BACK :
			      k->cull == 1 ? D3D12_CULL_MODE_FRONT :
					     D3D12_CULL_MODE_NONE;
		/*
		 * Casters: depth clamped rather than clipped, so what is
		 * nearer the light than the cascade's box still casts.
		 */
		r->DepthBias = cast ? 0 : -k->zbias;
		r->SlopeScaledDepthBias = cast ? 2.0f : -(float)k->zbias * 0.5f;
		r->DepthClipEnable = cast ? FALSE : TRUE;
		if (k->dsv != DXGI_FORMAT_UNKNOWN) {
			pd.DepthStencilState.DepthEnable = TRUE;
			pd.DepthStencilState.DepthFunc =
				D3D12_COMPARISON_FUNC_LESS_EQUAL;
			pd.DepthStencilState.DepthWriteMask =
				cast || !k->blend ? D3D12_DEPTH_WRITE_MASK_ALL :
						    D3D12_DEPTH_WRITE_MASK_ZERO;
		}
		pd.PrimitiveTopologyType =
			D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		pd.NumRenderTargets = k->color != DXGI_FORMAT_UNKNOWN ? 1 : 0;
		pd.RTVFormats[0] = (DXGI_FORMAT)k->color;
		pd.DSVFormat = (DXGI_FORMAT)k->dsv;
		pd.SampleDesc.Count = 1;
		HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(
			g_dev, &pd, &IID_ID3D12PipelineState, (void **)&p);

		if (FAILED(hr)) {
			InterlockedIncrement(&g_failures);
			fprintf(stderr,
				"[recomp] gfx: scene pipeline %u failed (%08lx)\n",
				k->prog, (unsigned long)hr);
			p = NULL;
		}
	}
	map_put(&g_scn.pipes, k, sizeof *k, p ? (void *)p : PIPE_FAILED);
	return p;
}

static ID3D12RootSignature *scn_make_root(void)
{
	D3D12_DESCRIPTOR_RANGE r2d = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
				       UINT_MAX, 0, 1, 0 };
	D3D12_DESCRIPTOR_RANGE rarr = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
					UINT_MAX, 0, 2, 0 };
	D3D12_DESCRIPTOR_RANGE rs = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
				      UINT_MAX, 0, 1, 0 };
	D3D12_ROOT_PARAMETER p[SR_COUNT];

	memset(p, 0, sizeof p);
	for (int i = 0; i < SR_COUNT; ++i)
		p[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	p[SR_WF].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	p[SR_WF].Descriptor.ShaderRegister = 0;
	p[SR_WD].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	p[SR_WD].Constants.ShaderRegister = 1;
	p[SR_WD].Constants.Num32BitValues = 16;
	p[SR_SH].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	p[SR_SH].Descriptor.ShaderRegister = 2;
	for (int s = 0; s < 4; ++s)
		p[SR_T0 + s].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV,
			  p[SR_T0 + s].Descriptor.ShaderRegister = (UINT)s;
	D3D12_DESCRIPTOR_RANGE *rg[3] = { &r2d, &rarr, &rs };

	for (int t = 0; t < 3; ++t) {
		D3D12_ROOT_PARAMETER *q = &p[SR_T2D + t];

		q->ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		q->DescriptorTable.NumDescriptorRanges = 1;
		q->DescriptorTable.pDescriptorRanges = rg[t];
		q->ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}
	/* s0 compares (the maps' lookups), s1 gathers */
	D3D12_STATIC_SAMPLER_DESC ss[2];

	memset(ss, 0, sizeof ss);
	for (int i = 0; i < 2; ++i) {
		ss[i].AddressU = ss[i].AddressV = ss[i].AddressW =
			D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		ss[i].MaxAnisotropy = 1;
		ss[i].MaxLOD = D3D12_FLOAT32_MAX;
		ss[i].ShaderRegister = (UINT)i;
		ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}
	ss[0].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
	ss[0].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
	ss[1].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	ss[1].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	D3D12_ROOT_SIGNATURE_DESC rd = { SR_COUNT, p, 2, ss, 0 };

	rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
		   D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
		   D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
	ID3D12RootSignature *root = NULL;
	ID3DBlob *blob = NULL, *err = NULL;

	if (FAILED(D3D12SerializeRootSignature(
		    &rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
		fprintf(stderr, "[recomp] gfx: scene root signature: %s\n",
			err ? (const char *)ID3D10Blob_GetBufferPointer(err) :
			      "?");
	else if (FAILED(ID3D12Device_CreateRootSignature(
			 g_dev, 0, ID3D10Blob_GetBufferPointer(blob),
			 ID3D10Blob_GetBufferSize(blob),
			 &IID_ID3D12RootSignature, (void **)&root)))
		root = NULL;
	if (blob)
		ID3D10Blob_Release(blob);
	if (err)
		ID3D10Blob_Release(err);
	return root;
}

static int scn_init(void)
{
	if (!g_scn.tried) {
		g_scn.tried = 1;
		g_scn.root = scn_make_root();
	}
	return g_scn.root != NULL;
}

/* The scene's root signature and tables; the back end's go back after. */
static ID3D12GraphicsCommandList *scn_begin(void)
{
	ID3D12GraphicsCommandList *l = list();

	ID3D12GraphicsCommandList_SetGraphicsRootSignature(l, g_scn.root);
	ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, SR_T2D,
								 g_srv.gpu);
	ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, SR_TARR,
								 g_srv.gpu);
	ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, SR_SAMP,
								 g_samp.gpu);
	g_bound_pso = NULL, g_bound_topo = -1;
	unbind();
	return l;
}

static void scn_end(void)
{
	list_bind();
	g_bound_pso = NULL, g_bound_topo = -1;
	unbind();
}

static void scn_topo(ID3D12GraphicsCommandList *l, uint32_t prim, int *topo)
{
	int t = prim == GFX_TRIANGLESTRIP;

	if (t != *topo)
		ID3D12GraphicsCommandList_IASetPrimitiveTopology(
			l, t ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
			       D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	*topo = t;
}

static void scn_srv(ID3D12GraphicsCommandList *l, UINT slot,
		    D3D12_GPU_VIRTUAL_ADDRESS va)
{
	ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(
		l, SR_T0 + slot, va);
}

static D3D12_GPU_VIRTUAL_ADDRESS scn_ring(const void *p, size_t n)
{
	Alloc a = ring(n ? n : 16,
		       D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

	if (!a.cpu)
		return 0;
	if (n)
		memcpy(a.cpu, p, n);
	else
		memset(a.cpu, 0, 16);
	return a.gpu;
}

static void scn_wf(ID3D12GraphicsCommandList *l, const float *m,
		   const float params[4])
{
	struct scn_wf w;

	if (m)
		memcpy(w.m, m, 64);
	else
		memset(w.m, 0, 64);
	memcpy(w.params, params, 16);
	ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(
		l, SR_WF, scn_ring(&w, sizeof w));
}

/* The shadows for the draws after them, or nothing read (b2 still set). */
static void scn_shadow_bind(ID3D12GraphicsCommandList *l, struct scn_wd *wd)
{
	ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(
		l, SR_SH, g_scn.on ? g_scn.ugpu : scn_ring(NULL, 0));
	if (!g_scn.on) {
		wd->zm = wd->cm = wd->ct = SRV_NULL_2D;
		return;
	}
	struct scn_map *maps[3] = { &g_scn.zmap, &g_scn.cmap, &g_scn.cmt };

	for (int i = 0; i < 3; ++i)
		if (maps[i]->state !=
		    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) {
			barrier(maps[i]->res, maps[i]->state,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			maps[i]->state =
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
		}
	wd->zm = (uint32_t)g_scn.zmap.srv, wd->cm = (uint32_t)g_scn.cmap.srv;
	wd->ct = (uint32_t)g_scn.cmt.srv;
}

/* --- the zone --- */
int gfx_sdf_supported(void)
{
	return 0;
}

int gfx_world_supported(void)
{
	return g_dev != NULL;
}

static int world_draw(const GfxWorldFrame *f)
{
	if (!g_dev || !f->nitem || !scn_init() || !bind_targets())
		return 0;
	GfxTex *ds = depth_attachment();
	uint32_t color = (uint32_t)g_rt->dxfmt,
		 dsv = ds ? (uint32_t)ds->dxfmt : DXGI_FORMAT_UNKNOWN;
	ID3D12GraphicsCommandList *l = scn_begin();
	float vp[16],
		params[4] = { f->alpha_ref, f->pixel[0], f->pixel[1], 0.0f };

	for (int i = 0; i < 4; ++i)
		for (int j = 0; j < 4; ++j)
			vp[4 * i + j] = f->view[4 * i] * f->proj[j] +
					f->view[4 * i + 1] * f->proj[4 + j] +
					f->view[4 * i + 2] * f->proj[8 + j] +
					f->view[4 * i + 3] * f->proj[12 + j];
	scn_wf(l, vp, params);
	GfxWorldLight none;

	memset(&none, 0, sizeof none);
	D3D12_GPU_VIRTUAL_ADDRESS ib = scn_ring(f->inst,
						(size_t)f->ninst *
							sizeof(GfxWorldInst)),
				  lb = scn_ring(f->nlight ? f->light : &none,
						(size_t)(f->nlight ? f->nlight :
								     1) *
							sizeof(GfxWorldLight));

	if (!ib || !lb) {
		scn_end();
		return 0;
	}
	scn_srv(l, 1, ib);
	scn_srv(l, 2, lb);
	scn_srv(l, 3, ib);
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	scn_shadow_bind(l, &wd);
	set_viewport(f->vp);
	uint32_t w, h;

	color_size(&w, &h);
	D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };

	ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc);
	g_bound_sc = sc;
	int pixel = f->mode == 2, shadow = g_scn.on;
	uint8_t sv = shadow ? (uint8_t)shb_variant(0) : 0;
	float bias = g_fsrj.bias != 0.0f && fsr_jittered() ? g_fsrj.bias : 0.0f;
	ID3D12PipelineState *cur = NULL;
	int topo = -1, drew = 0;

	for (uint32_t i = 0; i < f->nitem; ++i) {
		const GfxWorldItem *it = &f->item[i];

		if (!it->vb || !it->tex || !it->count || it->tex->srv < 0)
			continue;
		int blend = (it->flags & GFX_WORLD_BLEND) != 0;
		struct scn_pkey k;

		memset(&k, 0, sizeof k);
		k.prog = 1, k.pixel = (uint8_t)pixel;
		k.atest = (it->flags & GFX_WORLD_ATEST) != 0;
		k.blend = (uint8_t)blend, k.shadow = (uint8_t)shadow, k.sv = sv;
		k.cull = (it->flags & GFX_WORLD_TWOSIDED) ? 0 :
			 (it->flags & GFX_WORLD_MIRRORED) ? 1 :
							    2;
		k.zbias = blend ? f->zbias_blend : f->zbias_opaque;
		k.color = color, k.dsv = dsv;
		ID3D12PipelineState *p = scn_pipe(&k);

		if (!p)
			continue;
		if (p != cur)
			ID3D12GraphicsCommandList_SetPipelineState(l, p),
				cur = p;
		scn_topo(l, it->prim, &topo);
		buf_state(it->vb, BUF_READ);
		scn_srv(l, 0, it->vb->gpu);
		tex_state(it->tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		GfxSampler sk = it->samp;

		sk.addr_u = sk.addr_v = sk.addr_w =
			(it->flags & GFX_WORLD_CLAMP) ? 3 : 1;
		if (g_fxs.fx != 0.0f && g_fxs.aniso > 1.0f &&
		    it->tex->levels > 1 && it->tex->levels < 32 &&
		    sk.min >= 2 &&
		    it->tex->filled == (1u << it->tex->levels) - 1)
			sk.min = 3, sk.mip = 2,
			sk.max_aniso = (uint8_t)(g_fxs.aniso > 16.0f ?
							 16.0f :
							 g_fxs.aniso);
		wd.inst = it->inst, wd.flags = it->flags;
		wd.tex = (uint32_t)it->tex->srv;
		wd.samp = it->tex->levels > 1 ? sampler_slot_bias(&sk, bias) :
						sampler_slot(&sk);
		ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(
			l, SR_WD, 16, &wd, 0);
		ID3D12GraphicsCommandList_DrawInstanced(
			l, vertex_count(it->prim, it->count), 1, it->first, 0);
		++drew;
	}
	g_cmd_draws += (uint32_t)drew;
	scn_end();
	return drew > 0;
}

int gfx_world_draw(const GfxWorldFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	int drew = world_draw(f);

	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0;
	gfx_cpu_leave(GFX_CPU_WORLD);
	return drew;
}

void gfx_world_time(int pass)
{
	(void)pass;
}

/* --- the characters --- */
static int chars_draw(const GfxCharFrame *f)
{
	if (!g_dev || !f->nitem || !f->nbones || !scn_init() || !bind_targets())
		return 0;
	GfxTex *ds = depth_attachment();
	struct scn_pkey k;

	memset(&k, 0, sizeof k);
	k.prog = 2, k.shadow = (uint8_t)g_scn.on;
	k.sv = g_scn.on ? (uint8_t)shb_variant(1) : 0;
	k.color = (uint32_t)g_rt->dxfmt;
	k.dsv = ds ? (uint32_t)ds->dxfmt : DXGI_FORMAT_UNKNOWN;
	ID3D12PipelineState *p = scn_pipe(&k);

	if (!p)
		return 0;
	ID3D12GraphicsCommandList *l = scn_begin();
	float params[4] = { f->alpha_ref, f->pixel[0], f->pixel[1], 0.0f };
	D3D12_GPU_VIRTUAL_ADDRESS pb = scn_ring(f->palette,
						(size_t)f->nbones * 64),
				  sb = scn_ring(f->state,
						(size_t)f->nstate *
							sizeof(GfxCharState));

	if (!pb || !sb) {
		scn_end();
		return 0;
	}
	scn_wf(l, NULL, params);
	scn_srv(l, 1, pb);
	scn_srv(l, 2, sb);
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	scn_shadow_bind(l, &wd);
	ID3D12GraphicsCommandList_SetPipelineState(l, p);
	set_viewport(f->vp);
	uint32_t w, h;

	color_size(&w, &h);
	D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };

	ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc);
	g_bound_sc = sc;
	int topo = -1, drew = 0, up = g_fsrj.bias != 0.0f && fsr_jittered();

	for (uint32_t i = 0; i < f->nitem; ++i) {
		const GfxCharItem *it = &f->item[i];

		if (!it->vb || !it->uv || !it->ib || !it->tex || !it->count ||
		    it->tex->srv < 0)
			continue;
		scn_topo(l, it->prim, &topo);
		buf_state(it->vb, BUF_READ);
		buf_state(it->uv, BUF_READ);
		buf_state(it->ib, BUF_READ);
		scn_srv(l, 0, it->vb->gpu);
		scn_srv(l, 3, it->uv->gpu);
		D3D12_INDEX_BUFFER_VIEW ibv = { it->ib->gpu, it->ib->size,
						it->index_size == 4 ?
							DXGI_FORMAT_R32_UINT :
							DXGI_FORMAT_R16_UINT };

		ID3D12GraphicsCommandList_IASetIndexBuffer(l, &ibv);
		tex_state(it->tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		wd.palette = it->palette, wd.state = it->state;
		wd.mirror = it->mirror;
		wd.tex = (uint32_t)it->tex->srv;
		wd.samp = it->tex->levels > 1 && up ?
				  sampler_slot_bias(&it->samp, g_fsrj.bias) :
				  sampler_slot(&it->samp);
		if (g_scn.on)
			shb_lag(&g_scn.bk, g_serial, f, it, wd.lag);
		ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(
			l, SR_WD, 16, &wd, 0);
		ID3D12GraphicsCommandList_DrawIndexedInstanced(
			l, vertex_count(it->prim, it->count), 1, it->first, 0,
			0);
		++drew;
	}
	g_cmd_draws += (uint32_t)drew;
	scn_end();
	return drew > 0;
}

int gfx_chars_draw(const GfxCharFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	int drew = chars_draw(f);

	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0;
	gfx_cpu_leave(GFX_CPU_WORLD);
	return drew;
}

int gfx_chars_env(void)
{
	return 0;
}

/* --- the sun's and moon's shadows --- */
static void map_free(struct scn_map *m)
{
	if (!m->res)
		return;
	defer((IUnknown *)m->res, NULL, -1);
	defer(NULL, &g_srv, m->srv);
	for (uint32_t i = 0; i < m->layers; ++i)
		defer(NULL, &g_dsv, m->dsv[i]);
	memset(m, 0, sizeof *m);
}

/* A depth array of layers, side texels across: 32-bit, or 16. */
static int map_make(struct scn_map *m, uint32_t side, uint32_t layers, int d32)
{
	D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT,
				     D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
				     D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
	D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D,
				   0,
				   side,
				   side,
				   (UINT16)layers,
				   1,
				   d32 ? DXGI_FORMAT_R32_TYPELESS :
					 DXGI_FORMAT_R16_TYPELESS,
				   { 1, 0 },
				   D3D12_TEXTURE_LAYOUT_UNKNOWN,
				   D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL };
	D3D12_CLEAR_VALUE cv;

	memset(m, 0, sizeof *m);
	memset(&cv, 0, sizeof cv);
	cv.Format = d32 ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D16_UNORM;
	cv.DepthStencil.Depth = 1.0f;
	m->state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	if (FAILED(ID3D12Device_CreateCommittedResource(
		    g_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, m->state, &cv,
		    &IID_ID3D12Resource, (void **)&m->res))) {
		fprintf(stderr, "[recomp] gfx: shadow map %ux%u failed\n", side,
			side);
		m->res = NULL;
		return 0;
	}
	m->layers = layers;
	m->srv = heap_alloc(&g_srv);
	for (uint32_t i = 0; i < layers; ++i)
		m->dsv[i] = heap_alloc(&g_dsv);
	if (m->srv < 0) {
		map_free(m);
		return 0;
	}
	D3D12_SHADER_RESOURCE_VIEW_DESC v;

	memset(&v, 0, sizeof v);
	v.Format = d32 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16_UNORM;
	v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
	v.Texture2DArray.MipLevels = 1;
	v.Texture2DArray.ArraySize = layers;
	ID3D12Device_CreateShaderResourceView(g_dev, m->res, &v,
					      heap_cpu(&g_srv, m->srv));
	for (uint32_t i = 0; i < layers; ++i) {
		D3D12_DEPTH_STENCIL_VIEW_DESC d;

		if (m->dsv[i] < 0) {
			map_free(m);
			return 0;
		}
		memset(&d, 0, sizeof d);
		d.Format = cv.Format;
		d.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
		d.Texture2DArray.FirstArraySlice = i;
		d.Texture2DArray.ArraySize = 1;
		ID3D12Device_CreateDepthStencilView(
			g_dev, m->res, &d, heap_cpu(&g_dsv, m->dsv[i]));
	}
	return 1;
}

static int shadow_init(uint32_t size)
{
	gfx_shadow_multi = 1;
	if (!scn_init())
		return 0;
	uint32_t fsz = (uint32_t)g_fxs.scene_shadow_fit_size;

	fsz = fsz < 256 ? 256 : fsz > 4096 ? 4096 : fsz;
	if (g_scn.size == size && g_scn.fsize == fsz && g_scn.zmap.res &&
	    g_scn.cmap.res && g_scn.cmt.res)
		return 1;
	/* the zone's layers are kept; only a new size redraws them */
	if (g_scn.size != size || !g_scn.zmap.res) {
		map_free(&g_scn.zmap);
		if (!map_make(&g_scn.zmap, size, GFX_SHADOW_CASCADES, 1))
			return 0;
	}
	map_free(&g_scn.cmap);
	map_free(&g_scn.cmt);
	if (!map_make(&g_scn.cmap, size / 2, GFX_SHADOW_CASCADES, 0) ||
	    !map_make(&g_scn.cmt, fsz, 1, 0))
		return 0;
	g_scn.size = size, g_scn.fsize = fsz;
	g_scn.bk.cframe = 0, g_scn.bk.lag.serial = 0, g_scn.bk.lserial = 0;
	return 1;
}

/* Draw into layer `layer` of m, side texels across, cleared first. */
static void map_target(ID3D12GraphicsCommandList *l, struct scn_map *m,
		       uint32_t layer, uint32_t side)
{
	if (m->state != D3D12_RESOURCE_STATE_DEPTH_WRITE) {
		barrier(m->res, m->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
		m->state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE d = heap_cpu(&g_dsv, m->dsv[layer]);

	ID3D12GraphicsCommandList_OMSetRenderTargets(l, 0, NULL, FALSE, &d);
	ID3D12GraphicsCommandList_ClearDepthStencilView(
		l, d, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);
	D3D12_VIEWPORT v = { 0, 0, (float)side, (float)side, 0, 1 };
	D3D12_RECT sc = { 0, 0, (LONG)side, (LONG)side };

	ID3D12GraphicsCommandList_RSSetViewports(l, 1, &v);
	ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc);
	g_targets_bound = 0;
}

/*
 * Redraw cascade c of the zone's layer, from items first to first + n (all of
 * them with n 0).
 */
static void shadow_zone(ID3D12GraphicsCommandList *l, const GfxShadowFrame *f,
			uint32_t c, uint32_t first, uint32_t n,
			D3D12_GPU_VIRTUAL_ADDRESS wb)
{
	map_target(l, &g_scn.zmap, c, f->size);
	if (!f->nitem || !wb)
		return;
	float params[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	scn_wf(l, f->c[c].lmat, params);
	scn_srv(l, 1, wb);
	scn_srv(l, 2, wb);
	scn_srv(l, 3, wb);
	struct scn_pkey k;

	memset(&k, 0, sizeof k);
	k.prog = 3, k.dsv = DXGI_FORMAT_D32_FLOAT;
	ID3D12PipelineState *pipe[2];

	pipe[0] = scn_pipe(&k);
	k.atest = 1;
	pipe[1] = scn_pipe(&k);
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	int cur = -1, topo = -1;
	uint32_t end = n ? first + n : f->nitem;

	if (end > f->nitem)
		end = f->nitem;
	for (uint32_t i = n ? first : 0; i < end; ++i) {
		const GfxWorldItem *it = &f->item[i];

		if (!it->vb || !it->count || it->inst >= f->nworld)
			continue;
		int at = (it->flags & GFX_WORLD_ATEST) && it->tex &&
			 it->tex->srv >= 0;

		if (!pipe[at])
			continue;
		if (at != cur)
			ID3D12GraphicsCommandList_SetPipelineState(l, pipe[at]),
				cur = at;
		scn_topo(l, it->prim, &topo);
		buf_state(it->vb, BUF_READ);
		scn_srv(l, 0, it->vb->gpu);
		wd.inst = it->inst;
		if (at) {
			tex_state(it->tex,
				  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			wd.tex = (uint32_t)it->tex->srv;
			wd.samp = sampler_slot(&it->samp);
		}
		ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(
			l, SR_WD, 16, &wd, 0);
		ID3D12GraphicsCommandList_DrawInstanced(
			l, vertex_count(it->prim, it->count), 1, it->first, 0);
	}
}

/* Take the host's characters [from, nitem), pinned until the frame's end. */
static void items_add(const GfxCharFrame *cf, uint32_t from)
{
	uint32_t want = g_scn.nitems + (cf->nitem - from);

	if (want > g_scn.capitems) {
		g_scn.capitems = want * 2;
		g_scn.items = (struct scn_item *)realloc(
			g_scn.items, g_scn.capitems * sizeof *g_scn.items);
	}
	for (uint32_t i = from; i < cf->nitem; ++i) {
		const GfxCharItem *it = &cf->item[i];

		if (!it->vb || !it->uv || !it->ib || !it->tex || !it->count ||
		    it->tex->srv < 0)
			continue;
		it->vb->pin = it->uv->pin = it->ib->pin = it->tex->pin =
			g_serial;
		struct scn_item *o = &g_scn.items[g_scn.nitems++];

		o->vs = it->vb->slab, o->vb = it->vb->gpu;
		o->us = it->uv->slab, o->uv = it->uv->gpu;
		o->is = it->ib->slab, o->ib = it->ib->gpu;
		o->ibsize = it->ib->size;
		o->tex = it->tex;
		o->samp = sampler_slot(&it->samp);
		o->index_size = it->index_size, o->first = it->first;
		o->count = it->count, o->prim = it->prim;
		o->palette = it->palette, o->state = it->state;
		o->mirror = it->mirror;
		shb_char_at(cf, it, o->at);
		o->key = shb_char_key(it);
	}
}

static void shadow_begin(const GfxShadowFrame *f)
{
	g_scn.on = 0;
	if (!g_dev || !f || f->dir[3] <= 0.0f || !f->size || !f->ncascades ||
	    !shadow_init(f->size))
		return;
	uint32_t nc = f->ncascades < GFX_SHADOW_CASCADES ? f->ncascades :
							   GFX_SHADOW_CASCADES;
	uint32_t nch;

	if (shb_batch(&g_scn.bk, f, nc, g_serial, &nch))
		g_scn.nitems = 0;
	if (nch) {
		uint32_t from = g_scn.nitems;

		items_add(f->chars, g_scn.bk.cdone);
		for (uint32_t k = from; k < g_scn.nitems; ++k)
			shb_box(&g_scn.bk, f, nch, g_scn.items[k].at);
		shb_took(&g_scn.bk, f, nch, g_serial);
	}
	uint32_t mask = shb_mask(f, nc);

	if (mask) {
		int several = (mask & (mask - 1)) != 0;
		ID3D12GraphicsCommandList *l = scn_begin();
		D3D12_GPU_VIRTUAL_ADDRESS wb =
			f->nworld ? scn_ring(f->world, (size_t)f->nworld * 64) :
				    0;

		for (uint32_t c = 0; c < nc; ++c)
			if (mask >> c & 1)
				shadow_zone(l, f, c,
					    several ? f->item_at[c] : 0,
					    several ? f->item_n[c] : 0, wb);
		scn_end();
	}
	shb_uniforms(&g_scn.u, &g_scn.bk, f, nc, g_serial, g_scn.fsize);
	g_scn.ugpu = scn_ring(&g_scn.u, sizeof g_scn.u);
	g_scn.on = g_scn.ugpu != 0;
}

void gfx_shadow_begin(const GfxShadowFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;

	shadow_begin(f);
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0;
	gfx_cpu_leave(GFX_CPU_WORLD);
}

/*
 * The frame's characters into a characters' map: each into the layers of mats
 * that shb_layers gives it (reach NULL: the one fitted layer).
 */
static void chars_pass(ID3D12GraphicsCommandList *l, const GfxCharFrame *cf,
		       const float *cam, struct scn_map *m, uint32_t side,
		       const float (*mats)[16], uint32_t nmat,
		       const float *reach, D3D12_GPU_VIRTUAL_ADDRESS pb,
		       D3D12_GPU_VIRTUAL_ADDRESS sb, ID3D12PipelineState *p)
{
	for (uint32_t i = 0; i < g_scn.nitems; ++i) {
		struct scn_item *it = &g_scn.items[i];

		it->n = shb_layers(it->at, cam, mats[0], reach, nmat,
				   &it->base);
	}
	float params[4] = { cf->alpha_ref, 0.0f, 0.0f, 0.0f };
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	for (uint32_t layer = 0; layer < nmat; ++layer) {
		map_target(l, m, layer, side);
		scn_wf(l, mats[layer], params);
		ID3D12GraphicsCommandList_SetPipelineState(l, p);
		scn_srv(l, 1, pb);
		scn_srv(l, 2, sb);
		int topo = -1;

		for (uint32_t i = 0; i < g_scn.nitems; ++i) {
			const struct scn_item *it = &g_scn.items[i];

			if (layer < it->base || layer >= it->base + it->n)
				continue;
			scn_topo(l, it->prim, &topo);
			slab_state(it->vs, BUF_READ);
			slab_state(it->us, BUF_READ);
			slab_state(it->is, BUF_READ);
			tex_state(it->tex,
				  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			scn_srv(l, 0, it->vb);
			scn_srv(l, 3, it->uv);
			D3D12_INDEX_BUFFER_VIEW ibv = {
				it->ib, it->ibsize,
				it->index_size == 4 ? DXGI_FORMAT_R32_UINT :
						      DXGI_FORMAT_R16_UINT
			};

			ID3D12GraphicsCommandList_IASetIndexBuffer(l, &ibv);
			wd.palette = it->palette, wd.state = it->state;
			wd.mirror = it->mirror;
			wd.tex = (uint32_t)it->tex->srv, wd.samp = it->samp;
			ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(
				l, SR_WD, 16, &wd, 0);
			ID3D12GraphicsCommandList_DrawIndexedInstanced(
				l, vertex_count(it->prim, it->count), 1,
				it->first, 0, 0);
		}
	}
}

/*
 * The frame's end: the characters' layers, from every batch's characters,
 * for the next frame. Then what was pinned for them is let go.
 */
static void scn_frame_end(void)
{
	float reach[2];
	uint32_t n = g_scn.cmap.res ? shb_end(&g_scn.bk, g_serial, g_scn.fsize,
					      g_scn.nitems, reach) :
				      0;

	if (n) {
		const GfxShadowFrame *f = &g_scn.bk.lf;
		const GfxCharFrame *cf = &g_scn.bk.lc;

		for (uint32_t i = 0; i < g_scn.nitems; ++i)
			shb_put(&g_scn.bk, g_scn.items[i].key,
				g_scn.items[i].at);
		struct scn_pkey k;

		memset(&k, 0, sizeof k);
		k.prog = 4, k.dsv = DXGI_FORMAT_D16_UNORM;
		ID3D12PipelineState *p = scn_pipe(&k);
		ID3D12GraphicsCommandList *l = scn_begin();
		D3D12_GPU_VIRTUAL_ADDRESS
		pb = scn_ring(cf->palette, (size_t)cf->nbones * 64),
		sb = scn_ring(cf->state,
			      (size_t)cf->nstate * sizeof(GfxCharState));

		if (p && pb && sb) {
			chars_pass(l, cf, f->cam, &g_scn.cmap, f->size / 2,
				   (const float (*)[16])g_scn.bk.lag.cm, n,
				   reach, pb, sb, p);
			if (g_scn.bk.lag.ttx > 0.0f)
				chars_pass(l, cf, f->cam, &g_scn.cmt,
					   g_scn.fsize,
					   (const float (*)[16])g_scn.bk.lag.tm,
					   1, NULL, pb, sb, p);
		} else
			g_scn.bk.lag.serial = 0;
		scn_end();
	}
	g_scn.nitems = 0;
	scn_late_flush();
}

/* --- not here yet: Metal's lamps, bounce light and weather --- */
void gfx_gi_zone(const GfxGiZone *z)
{
	(void)z;
}

void gfx_gi_frame(const GfxGiFrame *f)
{
	(void)f;
}

void gfx_lamps(const GfxWorldLight *l, uint32_t n)
{
	(void)l, (void)n;
}

void gfx_set_fixed_light(int fixed)
{
	(void)fixed;
}

void gfx_set_weather(int weather)
{
	(void)weather;
}
