/*
 * The scene renderer on Direct3D 11 (gfx.h's gfx_world_draw, gfx_chars_draw
 * and gfx_shadow_begin), included by gfx_d3d11.c. The same design as
 * gfx_scene_d3d12.inc, with gfx_scene_hlsl.h's shaders in Shader Model 5.0:
 * the zone and the characters, with the sun's and moon's cascaded shadows.
 *
 * The frame's instances, lights, bone palettes and character states go to
 * dynamic structured buffers, rewritten per batch (DISCARD). The
 * characters' layers are drawn at the frame's end from the frame's
 * characters, whose buffers and views are held (AddRef) until then. An
 * upload to a held buffer gives it a new one (gfx_buf_upload).
 */
#include "gfx_scene_hlsl.h"
#include "gfx_scene_shadow.h"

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
	ID3D11Buffer *ib;
	ID3D11ShaderResourceView *vb, *uv, *tex;
	ID3D11SamplerState *samp;
	uint32_t index_size, first, count, prim, palette, state, mirror;
	float at[3];
	uintptr_t key;
	uint32_t base, n; /* the layers it goes into, in a pass */
};

struct scn_map {
	ID3D11Texture2D *res;
	ID3D11ShaderResourceView *srv;
	ID3D11DepthStencilView *dsv[GFX_SHADOW_CASCADES];
	uint32_t layers;
};

/* A dynamic structured buffer, rewritten whole. */
struct scn_sb {
	ID3D11Buffer *buf;
	ID3D11ShaderResourceView *srv;
	uint32_t cap, stride;
};

static struct {
	int tried, ok;
	struct map vs, ps;
	ID3D11Buffer *wf, *wd, *sh;
	struct scn_sb inst, light, mat, state;
	ID3D11SamplerState *cmp, *point;
	ID3D11DepthStencilState *ds[2]; /* depth written, or not */
	ID3D11BlendState *alpha;
	struct map rs;
	int on; /* this batch's draws are shadowed */
	struct shu u;
	struct scn_map zmap, cmap, cmt;
	uint32_t size, fsize;
	struct sh_book bk;
	struct scn_item *items;
	uint32_t nitems, capitems;
} g_scn;

static void scn_cb(ID3D11Buffer **b, uint32_t size)
{
	*b = make_buffer(size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER,
			 0);
}

static int scn_init(void)
{
	if (g_scn.tried)
		return g_scn.ok;
	g_scn.tried = 1;
	scn_cb(&g_scn.wf, sizeof(struct scn_wf));
	scn_cb(&g_scn.wd, sizeof(struct scn_wd));
	scn_cb(&g_scn.sh, sizeof(struct shu));
	D3D11_SAMPLER_DESC sd;

	memset(&sd, 0, sizeof sd);
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxAnisotropy = 1;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
	sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sd, &g_scn.cmp)))
		g_scn.cmp = NULL;
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
	if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sd, &g_scn.point)))
		g_scn.point = NULL;
	D3D11_DEPTH_STENCIL_DESC dd;

	memset(&dd, 0, sizeof dd);
	dd.DepthEnable = TRUE;
	dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
	for (int i = 0; i < 2; ++i) {
		dd.DepthWriteMask = i ? D3D11_DEPTH_WRITE_MASK_ZERO :
					D3D11_DEPTH_WRITE_MASK_ALL;
		if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &dd,
								&g_scn.ds[i])))
			g_scn.ds[i] = NULL;
	}
	D3D11_BLEND_DESC bd;

	memset(&bd, 0, sizeof bd);
	D3D11_RENDER_TARGET_BLEND_DESC *c = &bd.RenderTarget[0];

	c->BlendEnable = TRUE;
	c->SrcBlend = c->SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
	c->DestBlend = c->DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
	c->BlendOp = c->BlendOpAlpha = D3D11_BLEND_OP_ADD;
	c->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bd, &g_scn.alpha)))
		g_scn.alpha = NULL;
	g_scn.inst.stride = sizeof(GfxWorldInst);
	g_scn.light.stride = sizeof(GfxWorldLight);
	g_scn.mat.stride = 64;
	g_scn.state.stride = sizeof(GfxCharState);
	g_scn.ok = g_scn.wf && g_scn.wd && g_scn.sh && g_scn.cmp &&
		   g_scn.point && g_scn.ds[0] && g_scn.ds[1] && g_scn.alpha;
	return g_scn.ok;
}

/* n elements of data into s, grown when it is too small. */
static ID3D11ShaderResourceView *sb_fill(struct scn_sb *s, const void *data,
					 uint32_t n)
{
	if (!n)
		n = 1, data = NULL;
	if (n > s->cap) {
		release(s->srv), release(s->buf);
		s->srv = NULL, s->buf = NULL, s->cap = 0;
		uint32_t cap = n + n / 2 + 16;
		D3D11_BUFFER_DESC bd = { cap * s->stride,
					 D3D11_USAGE_DYNAMIC,
					 D3D11_BIND_SHADER_RESOURCE,
					 D3D11_CPU_ACCESS_WRITE,
					 D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
					 s->stride };

		if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL,
						     &s->buf)))
			return NULL;
		D3D11_SHADER_RESOURCE_VIEW_DESC v;

		memset(&v, 0, sizeof v);
		v.Format = DXGI_FORMAT_UNKNOWN;
		v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		v.Buffer.NumElements = cap;
		if (FAILED(ID3D11Device_CreateShaderResourceView(
			    g_dev, (ID3D11Resource *)s->buf, &v, &s->srv))) {
			release(s->buf);
			s->buf = NULL;
			return NULL;
		}
		s->cap = cap;
	}
	D3D11_MAPPED_SUBRESOURCE m;

	if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)s->buf, 0,
					   D3D11_MAP_WRITE_DISCARD, 0, &m)))
		return NULL;
	if (data)
		memcpy(m.pData, data, (size_t)n * s->stride);
	else
		memset(m.pData, 0, s->stride);
	ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)s->buf, 0);
	return s->srv;
}

/* --- shaders and states --- */
struct scn_skey {
	uint8_t ps, prog, pixel, atest, shadow, sv;
};

static void *scn_shader(struct scn_skey k)
{
	struct map *mp = k.ps ? &g_scn.ps : &g_scn.vs;
	void *o = map_get(mp, &k, sizeof k);

	if (o)
		return o == (void *)1 ? NULL : o;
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
	m[8].Name = "GFX_D3D12", m[8].Definition = "0";
	m[9].Name = k.ps ? "GFX_PS" : "GFX_VS", m[9].Definition = "1";
	m[10].Name = NULL, m[10].Definition = NULL;
	const char *entry = k.ps ? PS[k.prog] : VS[k.prog];
	ID3DBlob *code = NULL, *err = NULL;

	if (FAILED(D3DCompile(SCENE_HLSL, sizeof SCENE_HLSL - 1, "scene", m,
			      NULL, entry, k.ps ? "ps_5_0" : "vs_5_0",
			      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code,
			      &err))) {
		InterlockedIncrement(&g_failures);
		fprintf(stderr, "[recomp] gfx: scene shader %s failed: %s\n",
			entry,
			err ? (const char *)ID3D10Blob_GetBufferPointer(err) :
			      "?");
		code = NULL;
	}
	release(err);
	o = NULL;
	if (code) {
		const void *p = ID3D10Blob_GetBufferPointer(code);
		SIZE_T n = ID3D10Blob_GetBufferSize(code);
		HRESULT hr = k.ps ? ID3D11Device_CreatePixelShader(
					    g_dev, p, n, NULL,
					    (ID3D11PixelShader **)&o) :
				    ID3D11Device_CreateVertexShader(
					    g_dev, p, n, NULL,
					    (ID3D11VertexShader **)&o);

		if (FAILED(hr))
			o = NULL;
		release(code);
	}
	map_put(mp, &k, sizeof k, o ? o : (void *)1);
	return o;
}

/* cull: 0 none, 1 front, 2 back. cast: clamped depth and a slope bias. */
static ID3D11RasterizerState *scn_raster(int cull, int32_t zbias, int cast)
{
	int32_t k[3] = { cull, zbias, cast };
	ID3D11RasterizerState *s =
		(ID3D11RasterizerState *)map_get(&g_scn.rs, k, sizeof k);

	if (s)
		return s;
	D3D11_RASTERIZER_DESC rd;

	memset(&rd, 0, sizeof rd);
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = cull == 2 ? D3D11_CULL_BACK :
		      cull == 1 ? D3D11_CULL_FRONT :
				  D3D11_CULL_NONE;
	rd.DepthBias = cast ? 0 : -zbias;
	rd.SlopeScaledDepthBias = cast ? 2.0f : -(float)zbias * 0.5f;
	rd.DepthClipEnable = cast ? FALSE : TRUE;
	if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &s)))
		return NULL;
	map_put(&g_scn.rs, k, sizeof k, s);
	return s;
}

/* The constant buffers and samplers every scene draw reads. */
static void scn_begin(void)
{
	ID3D11DeviceContext *x = g_ctx;
	ID3D11Buffer *cb[3] = { g_scn.wf, g_scn.wd, g_scn.sh };
	ID3D11SamplerState *ss[2] = { g_scn.cmp, g_scn.point };

	ID3D11DeviceContext_VSSetConstantBuffers(x, 0, 3, cb);
	ID3D11DeviceContext_PSSetConstantBuffers(x, 0, 3, cb);
	ID3D11DeviceContext_PSSetSamplers(x, 0, 2, ss);
	ID3D11DeviceContext_IASetInputLayout(x, NULL);
	g_b.valid = 0;
}

/* The game's draws after these set everything again. */
static void scn_end(void)
{
	g_b.valid = 0;
}

static void scn_topo(uint32_t prim, int *topo)
{
	int t = prim == GFX_TRIANGLESTRIP;

	if (t != *topo)
		ID3D11DeviceContext_IASetPrimitiveTopology(
			g_ctx, t ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP :
				   D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	*topo = t;
}

static void scn_wf(const float *m, const float params[4])
{
	struct scn_wf w;

	if (m)
		memcpy(w.m, m, 64);
	else
		memset(w.m, 0, 64);
	memcpy(w.params, params, 16);
	cb_write(g_scn.wf, &w, sizeof w);
}

static void scn_srv(int vs, int ps, UINT slot, ID3D11ShaderResourceView *v)
{
	if (vs)
		ID3D11DeviceContext_VSSetShaderResources(g_ctx, slot, 1, &v);
	if (ps)
		ID3D11DeviceContext_PSSetShaderResources(g_ctx, slot, 1, &v);
}

/* The maps at t5..t7, or none (they are about to be drawn to). */
static void scn_maps(int on)
{
	ID3D11ShaderResourceView *v[3] = { NULL, NULL, NULL };

	if (on)
		v[0] = g_scn.zmap.srv, v[1] = g_scn.cmap.srv,
		v[2] = g_scn.cmt.srv;
	ID3D11DeviceContext_PSSetShaderResources(g_ctx, 5, 3, v);
}

/* --- the zone --- */
int gfx_world_supported(void)
{
	return g_dev != NULL;
}

static int world_draw(const GfxWorldFrame *f)
{
	if (!g_dev || !f->nitem || !scn_init() || !bind_targets())
		return 0;
	GfxTex *ds = depth_attachment();
	ID3D11ShaderResourceView *ib = sb_fill(&g_scn.inst, f->inst, f->ninst),
				 *lb = sb_fill(&g_scn.light, f->light,
					       f->nlight);

	if (!ib || !lb)
		return 0;
	scn_begin();
	ID3D11DeviceContext *x = g_ctx;
	float params[4] = { f->alpha_ref, f->pixel[0], f->pixel[1], 0.0f };

	scn_wf(NULL, params);
	scn_srv(1, 1, 1, ib);
	scn_srv(1, 1, 2, lb);
	int pixel = f->mode == 2, shadow = g_scn.on;
	uint8_t sv = shadow ? (uint8_t)shb_variant(0) : 0;

	if (shadow)
		cb_write(g_scn.sh, &g_scn.u, sizeof g_scn.u);
	scn_maps(shadow);
	set_viewport(f->vp);
	ID3D11DeviceContext_IASetPrimitiveTopology(
		x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11VertexShader *cvs = NULL;
	ID3D11PixelShader *cps = NULL;
	int topo = 0, drew = 0;
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	for (uint32_t i = 0; i < f->nitem; ++i) {
		const GfxWorldItem *it = &f->item[i];

		if (!it->vb || !it->tex || !it->count || !it->tex->srv)
			continue;
		int blend = (it->flags & GFX_WORLD_BLEND) != 0;
		struct scn_skey k = { 0,
				      1,
				      (uint8_t)pixel,
				      (it->flags & GFX_WORLD_ATEST) != 0,
				      (uint8_t)shadow,
				      sv };
		ID3D11VertexShader *vs = (ID3D11VertexShader *)scn_shader(k);

		k.ps = 1;
		ID3D11PixelShader *ps = (ID3D11PixelShader *)scn_shader(k);
		int cull = (it->flags & GFX_WORLD_TWOSIDED) ? 0 :
			   (it->flags & GFX_WORLD_MIRRORED) ? 1 :
							      2;
		ID3D11RasterizerState *rs = scn_raster(
			cull,
			ds ? (blend ? f->zbias_blend : f->zbias_opaque) : 0, 0);

		if (!vs || !ps || !rs)
			continue;
		if (vs != cvs)
			ID3D11DeviceContext_VSSetShader(x, vs, NULL, 0),
				cvs = vs;
		if (ps != cps)
			ID3D11DeviceContext_PSSetShader(x, ps, NULL, 0),
				cps = ps;
		ID3D11DeviceContext_RSSetState(x, rs);
		ID3D11DeviceContext_OMSetDepthStencilState(x, g_scn.ds[blend],
							   0);
		ID3D11DeviceContext_OMSetBlendState(
			x, blend ? g_scn.alpha : NULL, NULL, 0xFFFFFFFFu);
		scn_topo(it->prim, &topo);
		scn_srv(1, 0, 0, it->vb->srv);
		scn_srv(0, 1, 4, it->tex->srv);
		GfxSampler sk = it->samp;

		sk.addr_u = sk.addr_v = sk.addr_w =
			(it->flags & GFX_WORLD_CLAMP) ? 3 : 1;
		ID3D11SamplerState *smp = sampler(&sk);

		ID3D11DeviceContext_PSSetSamplers(x, 2, 1, &smp);
		wd.inst = it->inst, wd.flags = it->flags;
		cb_write(g_scn.wd, &wd, sizeof wd);
		ID3D11DeviceContext_Draw(x, vertex_count(it->prim, it->count),
					 it->first);
		++drew;
	}
	g_cmd_draws += (uint32_t)drew;
	scn_end();
	return drew > 0;
}

int gfx_world_draw(const GfxWorldFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	int drew = world_draw(f);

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
	struct scn_skey k = { 0,
			      2,
			      0,
			      0,
			      (uint8_t)g_scn.on,
			      g_scn.on ? (uint8_t)shb_variant(1) : 0 };
	ID3D11VertexShader *vs = (ID3D11VertexShader *)scn_shader(k);

	k.ps = 1;
	ID3D11PixelShader *ps = (ID3D11PixelShader *)scn_shader(k);
	ID3D11RasterizerState *rs = scn_raster(0, 0, 0);
	ID3D11ShaderResourceView *pb = sb_fill(&g_scn.mat, f->palette,
					       f->nbones),
				 *sb = sb_fill(&g_scn.state, f->state,
					       f->nstate);

	if (!vs || !ps || !rs || !pb || !sb)
		return 0;
	scn_begin();
	ID3D11DeviceContext *x = g_ctx;
	float params[4] = { f->alpha_ref, f->pixel[0], f->pixel[1], 0.0f };

	scn_wf(NULL, params);
	scn_srv(1, 1, 1, pb);
	scn_srv(1, 1, 2, sb);
	if (g_scn.on)
		cb_write(g_scn.sh, &g_scn.u, sizeof g_scn.u);
	scn_maps(g_scn.on);
	ID3D11DeviceContext_VSSetShader(x, vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(x, ps, NULL, 0);
	ID3D11DeviceContext_RSSetState(x, rs);
	ID3D11DeviceContext_OMSetDepthStencilState(x, g_scn.ds[0], 0);
	ID3D11DeviceContext_OMSetBlendState(x, NULL, NULL, 0xFFFFFFFFu);
	set_viewport(f->vp);
	ID3D11DeviceContext_IASetPrimitiveTopology(
		x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	int topo = 0, drew = 0;
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	for (uint32_t i = 0; i < f->nitem; ++i) {
		const GfxCharItem *it = &f->item[i];

		if (!it->vb || !it->uv || !it->ib || !it->tex || !it->count ||
		    !it->tex->srv)
			continue;
		scn_topo(it->prim, &topo);
		scn_srv(1, 0, 0, it->vb->srv);
		scn_srv(1, 0, 3, it->uv->srv);
		scn_srv(0, 1, 4, it->tex->srv);
		ID3D11SamplerState *smp = sampler(&it->samp);

		ID3D11DeviceContext_PSSetSamplers(x, 2, 1, &smp);
		ID3D11DeviceContext_IASetIndexBuffer(
			x, it->ib->buf,
			it->index_size == 4 ? DXGI_FORMAT_R32_UINT :
					      DXGI_FORMAT_R16_UINT,
			0);
		wd.palette = it->palette, wd.state = it->state;
		wd.mirror = it->mirror;
		if (g_scn.on)
			shb_lag(&g_scn.bk, g_serial, f, it, wd.lag);
		cb_write(g_scn.wd, &wd, sizeof wd);
		ID3D11DeviceContext_DrawIndexed(
			x, vertex_count(it->prim, it->count), it->first, 0);
		++drew;
	}
	g_cmd_draws += (uint32_t)drew;
	scn_end();
	return drew > 0;
}

int gfx_chars_draw(const GfxCharFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	int drew = chars_draw(f);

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
	release(m->srv);
	for (uint32_t i = 0; i < m->layers; ++i)
		release(m->dsv[i]);
	release(m->res);
	memset(m, 0, sizeof *m);
}

/* A depth array of layers, side texels across: 32-bit, or 16. */
static int map_make(struct scn_map *m, uint32_t side, uint32_t layers, int d32)
{
	D3D11_TEXTURE2D_DESC td;

	memset(m, 0, sizeof *m);
	memset(&td, 0, sizeof td);
	td.Width = td.Height = side;
	td.MipLevels = 1;
	td.ArraySize = layers;
	td.Format = d32 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R16_TYPELESS;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &m->res))) {
		fprintf(stderr, "[recomp] gfx: shadow map %ux%u failed\n", side,
			side);
		m->res = NULL;
		return 0;
	}
	m->layers = layers;
	D3D11_SHADER_RESOURCE_VIEW_DESC v;

	memset(&v, 0, sizeof v);
	v.Format = d32 ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16_UNORM;
	v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	v.Texture2DArray.MipLevels = 1;
	v.Texture2DArray.ArraySize = layers;
	if (FAILED(ID3D11Device_CreateShaderResourceView(
		    g_dev, (ID3D11Resource *)m->res, &v, &m->srv))) {
		m->srv = NULL;
		map_free(m);
		return 0;
	}
	for (uint32_t i = 0; i < layers; ++i) {
		D3D11_DEPTH_STENCIL_VIEW_DESC d;

		memset(&d, 0, sizeof d);
		d.Format = d32 ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D16_UNORM;
		d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
		d.Texture2DArray.FirstArraySlice = i;
		d.Texture2DArray.ArraySize = 1;
		if (FAILED(ID3D11Device_CreateDepthStencilView(
			    g_dev, (ID3D11Resource *)m->res, &d, &m->dsv[i]))) {
			m->dsv[i] = NULL;
			map_free(m);
			return 0;
		}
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
static void map_target(struct scn_map *m, uint32_t layer, uint32_t side)
{
	ID3D11DeviceContext *x = g_ctx;

	ID3D11DeviceContext_OMSetRenderTargets(x, 0, NULL, m->dsv[layer]);
	ID3D11DeviceContext_ClearDepthStencilView(x, m->dsv[layer],
						  D3D11_CLEAR_DEPTH, 1.0f, 0);
	D3D11_VIEWPORT v = { 0, 0, (float)side, (float)side, 0, 1 };

	ID3D11DeviceContext_RSSetViewports(x, 1, &v);
	g_targets_bound = 0;
}

/*
 * Redraw cascade c of the zone's layer, from items first to first + n (all of
 * them with n 0).
 */
static void shadow_zone(const GfxShadowFrame *f, uint32_t c, uint32_t first,
			uint32_t n)
{
	ID3D11DeviceContext *x = g_ctx;

	map_target(&g_scn.zmap, c, f->size);
	if (!f->nitem || !f->nworld)
		return;
	float params[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	scn_wf(f->c[c].lmat, params);
	struct scn_skey k = { 0, 3, 0, 0, 0, 0 };
	ID3D11VertexShader *vs = (ID3D11VertexShader *)scn_shader(k);

	k.ps = 1, k.atest = 1;
	ID3D11PixelShader *ps = (ID3D11PixelShader *)scn_shader(k);

	if (!vs)
		return;
	ID3D11DeviceContext_VSSetShader(x, vs, NULL, 0);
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
			 it->tex->srv && ps;

		if (at != cur)
			ID3D11DeviceContext_PSSetShader(x, at ? ps : NULL, NULL,
							0),
				cur = at;
		scn_topo(it->prim, &topo);
		scn_srv(1, 0, 0, it->vb->srv);
		if (at) {
			ID3D11SamplerState *smp = sampler(&it->samp);

			scn_srv(0, 1, 4, it->tex->srv);
			ID3D11DeviceContext_PSSetSamplers(x, 2, 1, &smp);
		}
		wd.inst = it->inst;
		cb_write(g_scn.wd, &wd, sizeof wd);
		ID3D11DeviceContext_Draw(x, vertex_count(it->prim, it->count),
					 it->first);
	}
}

static void items_clear(void)
{
	for (uint32_t i = 0; i < g_scn.nitems; ++i) {
		struct scn_item *o = &g_scn.items[i];

		release(o->ib), release(o->vb), release(o->uv);
		release(o->tex);
	}
	g_scn.nitems = 0;
}

/* Take the host's characters [from, nitem), held until the frame's end. */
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
		    !it->tex->srv)
			continue;
		it->vb->pin = it->uv->pin = it->ib->pin = g_serial;
		struct scn_item *o = &g_scn.items[g_scn.nitems++];

		o->ib = it->ib->buf, ID3D11Buffer_AddRef(o->ib);
		o->vb = it->vb->srv, ID3D11ShaderResourceView_AddRef(o->vb);
		o->uv = it->uv->srv, ID3D11ShaderResourceView_AddRef(o->uv);
		o->tex = it->tex->srv, ID3D11ShaderResourceView_AddRef(o->tex);
		o->samp = sampler(&it->samp);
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
		items_clear();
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
		ID3D11ShaderResourceView *wb =
			f->nworld ? sb_fill(&g_scn.mat, f->world, f->nworld) :
				    NULL;

		scn_begin();
		scn_maps(0);
		ID3D11DeviceContext_RSSetState(g_ctx, scn_raster(0, 0, 1));
		ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, g_scn.ds[0],
							   0);
		ID3D11DeviceContext_OMSetBlendState(g_ctx, NULL, NULL,
						    0xFFFFFFFFu);
		scn_srv(1, 0, 1, wb);
		for (uint32_t c = 0; c < nc; ++c)
			if (mask >> c & 1)
				shadow_zone(f, c, several ? f->item_at[c] : 0,
					    several ? f->item_n[c] : 0);
		ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
		scn_end();
	}
	shb_uniforms(&g_scn.u, &g_scn.bk, f, nc, g_serial, g_scn.fsize);
	g_scn.on = 1;
}

void gfx_shadow_begin(const GfxShadowFrame *f)
{
	gfx_cpu_enter(GFX_CPU_WORLD);
	shadow_begin(f);
	gfx_cpu_leave(GFX_CPU_WORLD);
}

/*
 * The frame's characters into a characters' map: each into the layers of mats
 * that shb_layers gives it (reach NULL: the one fitted layer).
 */
static void chars_pass(const GfxCharFrame *cf, const float *cam,
		       struct scn_map *m, uint32_t side,
		       const float (*mats)[16], uint32_t nmat,
		       const float *reach)
{
	ID3D11DeviceContext *x = g_ctx;

	for (uint32_t i = 0; i < g_scn.nitems; ++i) {
		struct scn_item *it = &g_scn.items[i];

		it->n = shb_layers(it->at, cam, mats[0], reach, nmat,
				   &it->base);
	}
	float params[4] = { cf->alpha_ref, 0.0f, 0.0f, 0.0f };
	struct scn_wd wd;

	memset(&wd, 0, sizeof wd);
	for (uint32_t layer = 0; layer < nmat; ++layer) {
		map_target(m, layer, side);
		scn_wf(mats[layer], params);
		int topo = -1;

		for (uint32_t i = 0; i < g_scn.nitems; ++i) {
			const struct scn_item *it = &g_scn.items[i];

			if (layer < it->base || layer >= it->base + it->n)
				continue;
			scn_topo(it->prim, &topo);
			scn_srv(1, 0, 0, it->vb);
			scn_srv(1, 0, 3, it->uv);
			scn_srv(0, 1, 4, it->tex);
			ID3D11DeviceContext_PSSetSamplers(x, 2, 1, &it->samp);
			ID3D11DeviceContext_IASetIndexBuffer(
				x, it->ib,
				it->index_size == 4 ? DXGI_FORMAT_R32_UINT :
						      DXGI_FORMAT_R16_UINT,
				0);
			wd.palette = it->palette, wd.state = it->state;
			wd.mirror = it->mirror;
			cb_write(g_scn.wd, &wd, sizeof wd);
			ID3D11DeviceContext_DrawIndexed(
				x, vertex_count(it->prim, it->count), it->first,
				0);
		}
	}
}

/*
 * The frame's end: the characters' layers, from every batch's characters,
 * for the next frame. Then what was held for them is let go.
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
		struct scn_skey k = { 0, 4, 0, 0, 0, 0 };
		ID3D11VertexShader *vs = (ID3D11VertexShader *)scn_shader(k);

		k.ps = 1;
		ID3D11PixelShader *ps = (ID3D11PixelShader *)scn_shader(k);
		ID3D11ShaderResourceView *pb = sb_fill(&g_scn.mat, cf->palette,
						       cf->nbones),
					 *sb = sb_fill(&g_scn.state, cf->state,
						       cf->nstate);
		ID3D11RasterizerState *rs = scn_raster(0, 0, 1);

		if (vs && ps && pb && sb && rs) {
			ID3D11DeviceContext *x = g_ctx;

			scn_begin();
			scn_maps(0);
			ID3D11DeviceContext_VSSetShader(x, vs, NULL, 0);
			ID3D11DeviceContext_PSSetShader(x, ps, NULL, 0);
			ID3D11DeviceContext_RSSetState(x, rs);
			ID3D11DeviceContext_OMSetDepthStencilState(
				x, g_scn.ds[0], 0);
			ID3D11DeviceContext_OMSetBlendState(x, NULL, NULL,
							    0xFFFFFFFFu);
			scn_srv(1, 0, 1, pb);
			scn_srv(1, 0, 2, sb);
			chars_pass(cf, f->cam, &g_scn.cmap, f->size / 2,
				   (const float (*)[16])g_scn.bk.lag.cm, n,
				   reach);
			if (g_scn.bk.lag.ttx > 0.0f)
				chars_pass(cf, f->cam, &g_scn.cmt, g_scn.fsize,
					   (const float (*)[16])g_scn.bk.lag.tm,
					   1, NULL);
			ID3D11DeviceContext_OMSetRenderTargets(x, 0, NULL,
							       NULL);
			scn_end();
		} else
			g_scn.bk.lag.serial = 0;
	}
	items_clear();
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
