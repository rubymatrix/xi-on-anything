/*
 * The Direct3D 11 graphics back end (Windows). It is for adapters whose
 * Direct3D 12 gfx_d3d12.c cannot use, such as a Parallels VM's (resource
 * binding tier 1). It draws the game as gfx_d3d12.c does, from the same
 * generated HLSL in Shader Model 5.0, without the scene effects.
 *
 *   - Bytes copied per draw (vertices, indices) go to dynamic ring buffers,
 *     written behind what the GPU may still read (NO_OVERWRITE) and renamed
 *     (DISCARD) when full. Where the driver cannot do NO_OVERWRITE on a
 *     buffer a shader reads, each draw's vertices take a fresh copy.
 *   - Vertex streams are raw views t0..t3, as on Direct3D 12. A stream's
 *     start in its buffer is a constant (b1), so one view serves the ring.
 *   - Textures and samplers bind by stage: Texture2D t4..t11, TextureCube
 *     t12..t19, samplers s0..s7. The uniforms are b0 in both stages.
 *   - Shaders compile on the thread pool and are cached by key, also in a
 *     file that the next session builds from at start-up. A draw whose
 *     shaders are not ready is skipped. Blend, depth and rasterizer states
 *     are cached by key.
 *   - Direct3D 11 views cannot swizzle, so formats that need it are widened
 *     to BGRA8 on upload: the 16-bit colors, L8 and A8L8.
 *   - Clears of the whole target use the device's clears. A clear of part
 *     of it is a quad drawn per rectangle.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <SDL3/SDL.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GFX_BACKEND d3d11
#include "gfx_select.h"

#include "../cachedir.h"
#include "../gfx.h"
#include "gfx_fx.h"
#include "gfx_hlsl.h"
#include "gfx_key.h"

#define PROBES \
	8 /* reads of one surface per frame that keep their own history */
#define READBACKS (4 * PROBES)
#define VRING (8u << 20)
#define IRING (2u << 20)
#define CHUNK_DRAWS 96 /* draws pending when the targets change: flush */
#define TEX2D_SLOT 4
#define TEXCUBE_SLOT 12

/* D3DFORMAT values the back end maps */
enum {
	F_A8R8G8B8 = 21,
	F_X8R8G8B8 = 22,
	F_R5G6B5 = 23,
	F_X1R5G5B5 = 24,
	F_A1R5G5B5 = 25,
	F_A4R4G4B4 = 26,
	F_A8 = 28,
	F_L8 = 50,
	F_A8L8 = 51,
	F_V8U8 = 60,
	F_D16 = 80,
};
#define FOURCC(a, b, c, d)                                              \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
	 ((uint32_t)(d) << 24))

/* how a format's texels are widened to BGRA8 */
enum {
	CONV_NONE,
	CONV_565,
	CONV_X555,
	CONV_1555,
	CONV_4444,
	CONV_L8,
	CONV_A8L8,
};

struct GfxTex {
	ID3D11Texture2D *res;
	ID3D11ShaderResourceView *srv; /* NULL for depth */

	ID3D11View **views; /* RTV or DSV per subresource, made on first use */
	DXGI_FORMAT dxfmt;
	int type, use, conv;
	uint32_t fmt, w, h, levels; /* D3D's sizes */
	/* the resource's: DXT top levels round up to whole blocks */
	uint32_t rw, rh;
	uint32_t faces;
	uint32_t block; /* bytes per 4x4 block if compressed, else 0 */
	uint32_t texel; /* bytes per texel in the resource */
	int has_stencil, x8;
	/* gfx_tex_read's staging copy, the size of the level last read */
	ID3D11Texture2D *sync_rb;
	uint32_t sync_w, sync_h;
	/* gfx_tex_read_async's copies, each with the frame and read it holds */
	ID3D11Texture2D *rb[READBACKS];
	uint64_t rb_serial[READBACKS];
	uint32_t rb_face[READBACKS], rb_level[READBACKS], rb_index[READBACKS];
	uint32_t rb_w[READBACKS], rb_h[READBACKS];
	uint64_t rb_frame; /* frame the reads below were counted in */
	uint32_t rb_count; /* reads of this surface so far that frame */
};

struct GfxBuf {
	ID3D11Buffer *buf;
	ID3D11ShaderResourceView *srv; /* raw, the whole buffer */
	uint32_t size;
	uint64_t pin; /* the frame whose end draws from it (scn_frame_end) */
};

static void scn_frame_end(void);

struct ring {
	ID3D11Buffer *buf;
	ID3D11ShaderResourceView *srv; /* raw, for the vertex ring */
	uint32_t size, used;
	UINT bind;
	int overwrite; /* NO_OVERWRITE allowed */
};

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11Query *g_finish_query;
static struct ring g_vring, g_iring;
static ID3D11Buffer *g_ucb, *g_bcb, *g_ocb, *g_ccb;
static uint64_t g_serial = 1; /* frame being recorded */
static uint32_t g_cmd_draws; /* draws since the last flush */
static DXGI_FORMAT g_x8_format = DXGI_FORMAT_B8G8R8X8_UNORM;

static GfxTex *g_rt;
static uint32_t g_rt_face, g_rt_level;
static GfxTex *g_ds;
static GfxTex *g_scratch_depth;
static int g_targets_bound;

/*
 * What the context has bound, so a draw sets only what changed. valid 0 sets
 * everything on the next draw: after a present or a clear drawn as a quad.
 */
static struct bound {
	int valid;
	ID3D11VertexShader *vs;
	ID3D11PixelShader *ps;
	ID3D11BlendState *blend;
	ID3D11DepthStencilState *depth;
	UINT sref;
	ID3D11RasterizerState *rs;
	struct ID3D11SamplerState *sampler[8];
	D3D11_PRIMITIVE_TOPOLOGY topo;
	/* t4..t19 */
	ID3D11ShaderResourceView *tex[16];
	ID3D11ShaderResourceView *stream[GFX_NSTREAMS];
	int32_t vb[4];
	D3D11_VIEWPORT vp;
	D3D11_RECT sc;
} g_b;

/*
 * The last draw's uniforms. The next draw with the same bytes leaves the
 * constant buffer as it is.
 */
static GfxU g_last_u;
static size_t g_last_u_need;

/* the window */
static SDL_Window *g_window;
static IDXGIFactory2 *g_factory;
static IDXGISwapChain1 *g_swap;
static ID3D11RenderTargetView *g_swap_rtv;
static uint32_t g_swap_w, g_swap_h, g_want_w, g_want_h;
static int g_vsync, g_tearing, g_flip;

/* the device's own shaders and states: present, overlay, clears */
static ID3D11VertexShader *g_present_vs, *g_overlay_vs, *g_clear_vs;
static ID3D11PixelShader *g_present_ps, *g_overlay_ps, *g_clear_ps;
static ID3D11SamplerState *g_linear;
static ID3D11BlendState *g_blend_over, *g_blend_none;
static ID3D11RasterizerState *g_rs_util;
static ID3D11DepthStencilState *g_clear_depth[4]; /* by flags 2 and 4 */

/* Frame-rate overlay (g_fxs.fps): presents counted over half-second windows. */
static double g_fps_since;
static uint32_t g_fps_frames;
static char g_fps_text[32] = "-- FPS";

/* --- small hash maps (key bytes -> pointer) --- */
struct map_ent {
	uint64_t hash;
	void *key;
	size_t klen;
	void *obj;
};

struct map {
	struct map_ent *e;
	uint32_t cap, n;
};

static struct map_ent *map_find(struct map *m, const void *key, size_t klen,
				uint64_t h)
{
	if (!m->cap)
		return NULL;
	uint32_t i = (uint32_t)h & (m->cap - 1);

	while (m->e[i].hash) {
		struct map_ent *e = &m->e[i];

		if (e->hash == h && e->klen == klen &&
		    gfx_key_eq(e->key, key, klen))
			return e;
		i = (i + 1) & (m->cap - 1);
	}
	return NULL;
}

static void *map_get(struct map *m, const void *key, size_t klen)
{
	struct map_ent *e = map_find(m, key, klen, gfx_key_hash(key, klen));

	return e ? e->obj : NULL;
}

static void map_put(struct map *m, const void *key, size_t klen, void *obj)
{
	if ((m->n + 1) * 2 > m->cap) {
		struct map old = *m;

		m->cap = m->cap ? m->cap * 2 : 256;
		m->e = (struct map_ent *)calloc(m->cap, sizeof(*m->e));
		m->n = 0;
		for (uint32_t i = 0; i < old.cap; ++i)
			if (old.e[i].hash) {
				uint32_t j = (uint32_t)old.e[i].hash &
					     (m->cap - 1);
				while (m->e[j].hash)
					j = (j + 1) & (m->cap - 1);
				m->e[j] = old.e[i];
				m->n++;
			}
		free(old.e);
	}
	uint64_t h = gfx_key_hash(key, klen);
	uint32_t j = (uint32_t)h & (m->cap - 1);

	while (m->e[j].hash)
		j = (j + 1) & (m->cap - 1);
	m->e[j].hash = h;
	m->e[j].key = malloc(klen);
	memcpy(m->e[j].key, key, klen);
	m->e[j].klen = klen;
	m->e[j].obj = obj;
	m->n++;
}

static struct map g_libs, g_blends, g_depths, g_rasters, g_samplers;

/* --- frame profile --- */
int gfx_profiling;

struct prof {
	uint64_t frames, draws, bytes, shaders, front_ns, draw_ns, present_ns,
		swap_ns, since_ns, shim_ns, probe_ns;
	uint64_t skips[GFX_NSKIPS];
};

static struct prof g_prof;
static LONG g_shaders_building;
static DWORD g_present_thread;

uint64_t gfx_now_ns(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER t;

	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&t);
	return (uint64_t)((double)t.QuadPart * 1e9 / (double)freq.QuadPart);
}

void gfx_prof_front(uint64_t ns)
{
	g_prof.front_ns += ns;
}

void gfx_prof_skip(int reason)
{
	if (reason >= 0 && reason < GFX_NSKIPS)
		g_prof.skips[reason]++;
}

void gfx_prof_shim(uint64_t ns)
{
	if (GetCurrentThreadId() == g_present_thread)
		g_prof.shim_ns += ns;
}

/*
 * At each Present, every two seconds: the average frame and where the time
 * went (gfx_d3d12.c's format, with no GPU time).
 */
static void prof_frame(uint64_t present_start)
{
	uint64_t now = gfx_now_ns();

	g_prof.present_ns += now - present_start;
	g_prof.frames++;
	if (!g_prof.since_ns)
		g_prof.since_ns = now;
	if (now - g_prof.since_ns < 2000000000ull)
		return;
	double f = (double)g_prof.frames, ms = 1e-6 / f;
	double frame = (double)(now - g_prof.since_ns) * ms;
	double front = (double)g_prof.front_ns * ms,
	       enc = (double)g_prof.draw_ns * ms;
	double pres = (double)g_prof.present_ns * ms,
	       swap = (double)g_prof.swap_ns * ms;
	double shims = (double)g_prof.shim_ns * ms,
	       probe = (double)g_prof.probe_ns * ms;
	if (shims > 0)
		fprintf(stderr,
			"[gfx] %.1f fps: frame %.2f ms = game code %.2f + API calls %.2f (draws %.2f [encode %.2f], probe wait %.2f, present %.2f [swap chain %.2f], other %.2f) | GPU 0.00 ms | %.0f draws, %.0f KB up, %llu new pipelines\n",
			f / ((double)(now - g_prof.since_ns) * 1e-9), frame,
			frame - shims, shims, front, enc, probe, pres, swap,
			shims - front - probe - pres, (double)g_prof.draws / f,
			(double)g_prof.bytes / f / 1024.0,
			(unsigned long long)g_prof.shaders);
	else
		fprintf(stderr,
			"[gfx] %.1f fps: frame %.2f ms = game %.2f + d3d %.2f (encode %.2f) + present %.2f (gpu wait 0.00, swap chain %.2f) | GPU 0.00 ms | %.0f draws, %.0f KB up, %llu new pipelines\n",
			f / ((double)(now - g_prof.since_ns) * 1e-9), frame,
			frame - front - pres, front, enc, pres, swap,
			(double)g_prof.draws / f,
			(double)g_prof.bytes / f / 1024.0,
			(unsigned long long)g_prof.shaders);
	static const char *const WHY[GFX_NSKIPS] = {
		"no shader",	      "stream>=4",	   "no position",
		"no buffer data",     "range past buffer", "no indices",
		"pipeline not ready", "no target"
	};
	int any = 0;

	for (int i = 0; i < GFX_NSKIPS; ++i)
		if (g_prof.skips[i])
			fprintf(stderr, "%s%s %llu",
				any++ ? ", " : "[gfx]   skipped draws (2 s): ",
				WHY[i], (unsigned long long)g_prof.skips[i]);
	if (any)
		fprintf(stderr, "\n");
	if (g_shaders_building)
		fprintf(stderr, "[gfx]   %ld shaders building\n",
			(long)g_shaders_building);
	memset(&g_prof, 0, sizeof(g_prof));
	g_prof.since_ns = now;
}

static LONG g_failures;

uint32_t gfx_failures(void)
{
	return (uint32_t)g_failures;
}

/* --- buffers --- */
static ID3D11Buffer *make_buffer(uint32_t size, D3D11_USAGE usage, UINT bind,
				 UINT misc)
{
	D3D11_BUFFER_DESC bd;

	memset(&bd, 0, sizeof(bd));
	bd.ByteWidth = size;
	bd.Usage = usage;
	bd.BindFlags = bind;
	bd.CPUAccessFlags =
		usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
	bd.MiscFlags = misc;
	ID3D11Buffer *b = NULL;

	if (FAILED(ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &b))) {
		fprintf(stderr, "[recomp] gfx: buffer of %u bytes failed\n",
			size);
		return NULL;
	}
	return b;
}

static ID3D11ShaderResourceView *raw_view(ID3D11Buffer *b, uint32_t size)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC v;

	memset(&v, 0, sizeof(v));
	v.Format = DXGI_FORMAT_R32_TYPELESS;
	v.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
	v.BufferEx.NumElements = size / 4;
	v.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
	ID3D11ShaderResourceView *srv = NULL;

	if (FAILED(ID3D11Device_CreateShaderResourceView(
		    g_dev, (ID3D11Resource *)b, &v, &srv)))
		srv = NULL;
	return srv;
}

static int ring_make(struct ring *r, uint32_t size)
{
	if (r->srv)
		ID3D11ShaderResourceView_Release(r->srv);
	if (r->buf)
		ID3D11Buffer_Release(r->buf);
	r->srv = NULL;
	int raw = (r->bind & D3D11_BIND_SHADER_RESOURCE) != 0;

	r->buf = make_buffer(size, D3D11_USAGE_DYNAMIC, r->bind,
			     raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS :
				   0);
	if (r->buf && raw)
		r->srv = raw_view(r->buf, size);
	r->size = r->buf ? size : 0;
	r->used = r->size; /* the first map discards */
	g_b.valid = 0;
	return r->buf && (!raw || r->srv);
}

/*
 * Room for n bytes in a ring, mapped; *off is where they start in the buffer.
 * The caller unmaps it (ring_done) before drawing.
 */
static uint8_t *ring_map(struct ring *r, uint32_t n, uint32_t *off)
{
	n = (n + 15) & ~15u;
	if (n > r->size && !ring_make(r, n > 2 * r->size ? n : 2 * r->size))
		return NULL;
	D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;

	if (!r->overwrite || r->used + n > r->size)
		how = D3D11_MAP_WRITE_DISCARD, r->used = 0;
	D3D11_MAPPED_SUBRESOURCE m;

	if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)r->buf, 0,
					   how, 0, &m)))
		return NULL;
	*off = r->used;
	r->used += n;
	g_prof.bytes += n;
	return (uint8_t *)m.pData + *off;
}

static void ring_done(struct ring *r)
{
	ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)r->buf, 0);
}

/* A whole constant buffer's new contents. */
static void cb_write(ID3D11Buffer *b, const void *data, size_t n)
{
	D3D11_MAPPED_SUBRESOURCE m;

	if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)b, 0,
					      D3D11_MAP_WRITE_DISCARD, 0,
					      &m))) {
		memcpy(m.pData, data, n);
		ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)b, 0);
	}
}

GfxBuf *gfx_buf_create(uint32_t size)
{
	if (!g_dev || !size)
		return NULL;
	uint32_t need = (size + 15) & ~15u;
	GfxBuf *b = (GfxBuf *)calloc(1, sizeof(*b));

	b->size = size;
	b->buf = make_buffer(need, D3D11_USAGE_DEFAULT,
			     D3D11_BIND_SHADER_RESOURCE |
				     D3D11_BIND_INDEX_BUFFER,
			     D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
	if (b->buf)
		b->srv = raw_view(b->buf, need);
	if (!b->srv) {
		if (b->buf)
			ID3D11Buffer_Release(b->buf);
		free(b);
		return NULL;
	}
	return b;
}

void gfx_buf_destroy(GfxBuf *b)
{
	if (!b)
		return;
	for (int s = 0; s < GFX_NSTREAMS; ++s)
		if (g_b.stream[s] == b->srv)
			g_b.valid = 0;
	ID3D11ShaderResourceView_Release(b->srv);
	ID3D11Buffer_Release(b->buf);
	free(b);
}

/*
 * In command order: draws issued before this read the old contents, draws
 * after it the new.
 */
void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size)
{
	if (!b)
		return;
	if (size > b->size)
		size = b->size;
	if (!size)
		return;
	/*
	 * Drawn from at the frame's end, which holds the old buffer: a new
	 * one, when this fills it whole.
	 */
	if (b->pin == g_serial && size == b->size) {
		uint32_t need = (size + 15) & ~15u;
		ID3D11Buffer *nb = make_buffer(
			need, D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_INDEX_BUFFER,
			D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
		ID3D11ShaderResourceView *nv = nb ? raw_view(nb, need) : NULL;

		if (nv) {
			for (int s = 0; s < GFX_NSTREAMS; ++s)
				if (g_b.stream[s] == b->srv)
					g_b.valid = 0;
			ID3D11ShaderResourceView_Release(b->srv);
			ID3D11Buffer_Release(b->buf);
			b->buf = nb, b->srv = nv, b->pin = 0;
		} else if (nb)
			ID3D11Buffer_Release(nb);
	}
	D3D11_BOX box = { 0, 0, 0, size, 1, 1 };

	ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)b->buf,
					      0, &box, data, 0, 0);
	g_prof.bytes += size;
}

/* --- formats --- */
static DXGI_FORMAT dx_format(uint32_t fmt, int use, int *conv, uint32_t *block,
			     uint32_t *texel)
{
	*conv = CONV_NONE, *block = 0, *texel = 4;
	if (use == GFX_USE_DEPTH)
		return fmt == F_D16 ? DXGI_FORMAT_D16_UNORM :
				      DXGI_FORMAT_D24_UNORM_S8_UINT;
	switch (fmt) {
	case F_A8R8G8B8:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_X8R8G8B8:
		return g_x8_format;
	case F_R5G6B5:
		*conv = CONV_565;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_X1R5G5B5:
		*conv = CONV_X555;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_A1R5G5B5:
		*conv = CONV_1555;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_A4R4G4B4:
		*conv = CONV_4444;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_A8:
		*texel = 1;
		return DXGI_FORMAT_A8_UNORM;
	case F_L8:
		*conv = CONV_L8;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_A8L8:
		*conv = CONV_A8L8;
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case F_V8U8:
		*texel = 2;
		return DXGI_FORMAT_R8G8_SNORM;
	}
	if (fmt == FOURCC('D', 'X', 'T', '1'))
		return *block = 8, DXGI_FORMAT_BC1_UNORM;
	if (fmt == FOURCC('D', 'X', 'T', '2') ||
	    fmt == FOURCC('D', 'X', 'T', '3'))
		return *block = 16, DXGI_FORMAT_BC2_UNORM;
	if (fmt == FOURCC('D', 'X', 'T', '4') ||
	    fmt == FOURCC('D', 'X', 'T', '5'))
		return *block = 16, DXGI_FORMAT_BC3_UNORM;
	return DXGI_FORMAT_B8G8R8A8_UNORM;
}

static uint32_t d3d_bpp(uint32_t fmt)
{
	switch (fmt) {
	case F_A8:
	case F_L8:
		return 1;
	case F_R5G6B5:
	case F_X1R5G5B5:
	case F_A1R5G5B5:
	case F_A4R4G4B4:
	case F_A8L8:
	case F_V8U8:
		return 2;
	default:
		return 4;
	}
}

static uint32_t expand(uint32_t v, int bits)
{
	return bits == 1 ? (v ? 255u : 0u) :
			   (v << (8 - bits)) |
				   (v >> (2 * bits - 8 > 0 ? 2 * bits - 8 : 0));
}

/* One row of a widened format, from D3D's texels to BGRA8. */
static void convert_row(int conv, const uint8_t *src, uint8_t *dst, uint32_t w)
{
	for (uint32_t x = 0; x < w; ++x) {
		uint32_t p = (uint32_t)src[2 * x] |
			     ((uint32_t)src[2 * x + 1] << 8),
			 r, g, b, a;
		switch (conv) {
		case CONV_L8:
			r = g = b = src[x], a = 255;
			break;
		case CONV_A8L8:
			r = g = b = p & 255, a = p >> 8;
			break;
		case CONV_565:
			r = expand(p >> 11, 5), g = expand((p >> 5) & 63, 6),
			b = expand(p & 31, 5), a = 255;
			break;
		case CONV_X555:
			r = expand((p >> 10) & 31, 5),
			g = expand((p >> 5) & 31, 5), b = expand(p & 31, 5),
			a = 255;
			break;
		case CONV_1555:
			r = expand((p >> 10) & 31, 5),
			g = expand((p >> 5) & 31, 5), b = expand(p & 31, 5),
			a = (p & 0x8000) ? 255 : 0;
			break;
		default:
			r = (p >> 8 & 15) * 17, g = (p >> 4 & 15) * 17,
			b = (p & 15) * 17, a = (p >> 12) * 17;
			break;
		}
		dst[4 * x] = (uint8_t)b, dst[4 * x + 1] = (uint8_t)g,
			dst[4 * x + 2] = (uint8_t)r,
			dst[4 * x + 3] = (uint8_t)a;
	}
}

/* --- textures --- */
static uint32_t subresource(const GfxTex *t, uint32_t face, uint32_t level)
{
	return level + face * t->levels;
}

GfxTex *gfx_tex_create(int type, uint32_t fmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use)
{
	if (!g_dev)
		return NULL;
	GfxTex *t = (GfxTex *)calloc(1, sizeof(*t));

	t->dxfmt = dx_format(fmt, use, &t->conv, &t->block, &t->texel);
	t->type = type, t->use = use, t->fmt = fmt, t->w = w ? w : 1,
	t->h = h ? h : 1, t->levels = levels ? levels : 1;
	if (type == GFX_TEX_CUBE)
		t->h = t->w;
	t->faces = type == GFX_TEX_CUBE ? 6 : 1;
	t->rw = t->w;
	t->rh = t->h;
	if (t->block) /* a compressed top level in whole blocks */
		t->rw = (t->rw + 3) & ~3u, t->rh = (t->rh + 3) & ~3u;
	uint32_t most = 1;

	for (uint32_t s = t->rw > t->rh ? t->rw : t->rh; s > 1; s >>= 1)
		most++;
	if (t->levels > most)
		t->levels = most;
	t->has_stencil = t->dxfmt == DXGI_FORMAT_D24_UNORM_S8_UINT;
	t->x8 = fmt == F_X8R8G8B8;
	D3D11_TEXTURE2D_DESC td;

	memset(&td, 0, sizeof(td));
	td.Width = t->rw;
	td.Height = t->rh;
	td.MipLevels = t->levels;
	td.ArraySize = t->faces;
	td.Format = t->dxfmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = use == GFX_USE_DEPTH ? D3D11_BIND_DEPTH_STENCIL :
		       use == GFX_USE_RT    ? D3D11_BIND_SHADER_RESOURCE |
						      D3D11_BIND_RENDER_TARGET :
					      D3D11_BIND_SHADER_RESOURCE;
	td.MiscFlags = type == GFX_TEX_CUBE ? D3D11_RESOURCE_MISC_TEXTURECUBE :
					      0;
	if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &t->res))) {
		fprintf(stderr,
			"[recomp] gfx: texture %ux%u format %u failed\n", w, h,
			fmt);
		free(t);
		return NULL;
	}
	if (use != GFX_USE_DEPTH) {
		D3D11_SHADER_RESOURCE_VIEW_DESC v;

		memset(&v, 0, sizeof(v));
		v.Format = t->dxfmt;
		if (type == GFX_TEX_CUBE)
			v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE,
			v.TextureCube.MipLevels = t->levels;
		else
			v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			v.Texture2D.MipLevels = t->levels;
		if (FAILED(ID3D11Device_CreateShaderResourceView(
			    g_dev, (ID3D11Resource *)t->res, &v, &t->srv)))
			t->srv = NULL;
	}
	if (use != GFX_USE_SAMPLE)
		t->views = (ID3D11View **)calloc(t->faces * t->levels,
						 sizeof(*t->views));
	return t;
}

static void release(void *unknown)
{
	if (unknown)
		IUnknown_Release((IUnknown *)unknown);
}

/* Forgets a view the context may still have bound. */
static void forget_view(ID3D11ShaderResourceView *v)
{
	for (int i = 0; i < 16; ++i)
		if (g_b.tex[i] == v)
			g_b.valid = 0;
}

void gfx_tex_destroy(GfxTex *t)
{
	if (!t)
		return;
	if (g_rt == t)
		g_rt = NULL, g_targets_bound = 0;
	if (g_ds == t)
		g_ds = NULL, g_targets_bound = 0;
	if (t->srv)
		forget_view(t->srv);
	if (t->views) {
		/* a view of it may be bound as a target */
		ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
		g_targets_bound = 0;
		for (uint32_t i = 0; i < t->faces * t->levels; ++i)
			release(t->views[i]);
		free(t->views);
	}
	release(t->srv);
	release(t->sync_rb);
	for (int i = 0; i < READBACKS; ++i)
		release(t->rb[i]);
	release(t->res);
	free(t);
}

static void level_size(const GfxTex *t, uint32_t level, uint32_t *w,
		       uint32_t *h)
{
	*w = t->w >> level ? t->w >> level : 1;
	*h = t->h >> level ? t->h >> level : 1;
}

/*
 * A level's size in the resource. Differs from D3D's only for rounded-up DXT.
 */
static void phys_size(const GfxTex *t, uint32_t level, uint32_t *w, uint32_t *h)
{
	*w = t->rw >> level ? t->rw >> level : 1;
	*h = t->rh >> level ? t->rh >> level : 1;
}

void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch)
{
	if (!t || level >= t->levels || face >= t->faces || !w || !h ||
	    t->use == GFX_USE_DEPTH)
		return;
	uint32_t lw, lh;

	level_size(t, level, &lw, &lh);
	if (x >= lw || y >= lh)
		return;
	if (x + w > lw)
		w = lw - x;
	if (y + h > lh)
		h = lh - y;
	uint32_t rows = t->block ? (h + 3) / 4 : h;
	uint32_t cols = t->block ? (w + 3) / 4 :
				   w; /* blocks or texels per row */
	if (t->block) {
		uint32_t pw, ph;

		phys_size(t, level, &pw, &ph);
		uint32_t most_c = (pw + 3) / 4 - x / 4,
			 most_r = (ph + 3) / 4 - y / 4;
		cols = cols < most_c ? cols : most_c;
		rows = rows < most_r ? rows : most_r;
	}
	const uint8_t *data = (const uint8_t *)src;
	uint8_t *wide = NULL;
	uint32_t row_pitch = pitch;

	if (t->conv) {
		row_pitch = cols * 4;
		wide = (uint8_t *)malloc((size_t)row_pitch * rows);
		if (!wide)
			return;
		for (uint32_t r = 0; r < rows; ++r)
			convert_row(t->conv, data + (size_t)r * pitch,
				    wide + (size_t)r * row_pitch, cols);
		data = wide;
	}
	D3D11_BOX box = { x,
			  y,
			  0,
			  x + (t->block ? cols * 4 : cols),
			  y + (t->block ? rows * 4 : rows),
			  1 };
	ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)t->res,
					      subresource(t, face, level), &box,
					      data, row_pitch, 0);
	g_prof.bytes += (uint64_t)row_pitch * rows;
	free(wide);
}

void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch)
{
	if (!t || level >= t->levels)
		return;
	uint32_t w, h;

	level_size(t, level, &w, &h);
	gfx_tex_upload_rect(t, face, level, 0, 0, w, h, src, pitch);
}

/* Copies a level's rows from a mapped copy to D3D's layout. */
static void copy_out(const GfxTex *t, const uint8_t *s, uint32_t w, uint32_t h,
		     uint32_t row, void *dst, uint32_t pitch)
{
	uint32_t bpp = d3d_bpp(t->fmt);

	for (uint32_t y = 0; y < h; ++y) {
		uint8_t *d = (uint8_t *)dst + (size_t)y * pitch;
		const uint8_t *p = s + (size_t)y * row;

		if (!t->conv) {
			memcpy(d, p, (size_t)w * bpp);
			continue;
		}
		for (uint32_t x = 0; x < w; ++x, p += 4) {
			uint32_t b = p[0], g = p[1], r = p[2], a = p[3], v;

			switch (t->conv) {
			case CONV_L8:
				d[x] = (uint8_t)r;
				continue;
			case CONV_A8L8:
				v = a << 8 | r;
				break;
			case CONV_565:
				v = (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
				break;
			case CONV_4444:
				v = (a >> 4) << 12 | (r >> 4) << 8 |
				    (g >> 4) << 4 | b >> 4;
				break;
			default:
				v = (a >= 128 ? 0x8000u : 0) | (r >> 3) << 10 |
				    (g >> 3) << 5 | b >> 3;
				break;
			}
			d[2 * x] = (uint8_t)v, d[2 * x + 1] = (uint8_t)(v >> 8);
		}
	}
}

static ID3D11Texture2D *staging(const GfxTex *t, uint32_t w, uint32_t h)
{
	D3D11_TEXTURE2D_DESC td;

	memset(&td, 0, sizeof(td));
	td.Width = w, td.Height = h, td.MipLevels = 1, td.ArraySize = 1;
	td.Format = t->dxfmt;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D *s = NULL;

	if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &s)))
		s = NULL;
	return s;
}

static void copy_to_staging(GfxTex *t, uint32_t face, uint32_t level,
			    ID3D11Texture2D *s)
{
	ID3D11DeviceContext_CopySubresourceRegion(
		g_ctx, (ID3D11Resource *)s, 0, 0, 0, 0,
		(ID3D11Resource *)t->res, subresource(t, face, level), NULL);
}

void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch)
{
	if (!t || level >= t->levels || face >= t->faces ||
	    t->use == GFX_USE_DEPTH || t->block)
		return;
	uint32_t w, h;

	level_size(t, level, &w, &h);
	if (!t->sync_rb || t->sync_w != w || t->sync_h != h) {
		release(t->sync_rb);
		t->sync_rb = staging(t, w, h);
		t->sync_w = w;
		t->sync_h = h;
		if (!t->sync_rb)
			return;
	}
	copy_to_staging(t, face, level, t->sync_rb);
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;
	D3D11_MAPPED_SUBRESOURCE m;

	if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx,
					      (ID3D11Resource *)t->sync_rb, 0,
					      D3D11_MAP_READ, 0, &m))) {
		copy_out(t, (const uint8_t *)m.pData, w, h, m.RowPitch, dst,
			 pitch);
		ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)t->sync_rb,
					  0);
	}
	if (gfx_profiling)
		g_prof.probe_ns += gfx_now_ns() - t0;
}

/*
 * As gfx_d3d12.c: the game reuses one small target for several probes in a
 * frame, so the k-th read this frame gets the k-th read of the newest frame
 * the GPU has finished. A copy is finished when it maps without waiting.
 */
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch)
{
	if (!t || level >= t->levels || face >= t->faces ||
	    t->use == GFX_USE_DEPTH || t->block)
		return;
	uint32_t w, h;

	level_size(t, level, &w, &h);
	if (t->rb_frame != g_serial)
		t->rb_frame = g_serial, t->rb_count = 0;
	uint32_t index = t->rb_count++;

	if (index >= PROBES) {
		gfx_tex_read(t, face, level, dst, pitch);
		return;
	}
	uint32_t tried = 0;
	int best = -1;

	for (;;) {
		int pick = -1;

		for (int i = 0; i < READBACKS; ++i)
			if (t->rb[i] && !(tried >> i & 1) &&
			    t->rb_serial[i] < g_serial &&
			    t->rb_index[i] == index && t->rb_face[i] == face &&
			    t->rb_level[i] == level && t->rb_w[i] == w &&
			    t->rb_h[i] == h &&
			    (pick < 0 || t->rb_serial[i] > t->rb_serial[pick]))
				pick = i;
		if (pick < 0)
			break;
		tried |= 1u << pick;
		D3D11_MAPPED_SUBRESOURCE m;

		if (ID3D11DeviceContext_Map(
			    g_ctx, (ID3D11Resource *)t->rb[pick], 0,
			    D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT,
			    &m) != S_OK)
			continue;
		copy_out(t, (const uint8_t *)m.pData, w, h, m.RowPitch, dst,
			 pitch);
		ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)t->rb[pick],
					  0);
		best = pick;
		break;
	}
	if (best < 0) /* nothing finished for this read yet: wait, once */
		gfx_tex_read(t, face, level, dst, pitch);
	/* A copy for a later frame, into the oldest slot but the one read. */
	int slot = -1;

	for (int i = 0; i < READBACKS; ++i)
		if (i != best &&
		    (slot < 0 || t->rb_serial[i] < t->rb_serial[slot]))
			slot = i;
	if (!t->rb[slot] || t->rb_w[slot] != w || t->rb_h[slot] != h) {
		release(t->rb[slot]);
		t->rb[slot] = staging(t, w, h);
		t->rb_serial[slot] = 0;
		if (!t->rb[slot])
			return;
	}
	copy_to_staging(t, face, level, t->rb[slot]);
	t->rb_serial[slot] = g_serial, t->rb_face[slot] = face,
	t->rb_level[slot] = level, t->rb_index[slot] = index;
	t->rb_w[slot] = w;
	t->rb_h[slot] = h;
}

void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy)
{
	if (!src || !dst || src == dst || src->dxfmt != dst->dxfmt ||
	    src->conv != dst->conv || !w || !h)
		return;
	if (slevel >= src->levels || dlevel >= dst->levels ||
	    sface >= src->faces || dface >= dst->faces)
		return;
	D3D11_BOX box = { sx, sy, 0, sx + w, sy + h, 1 };
	const D3D11_BOX *pbox = &box;

	/* depth copies whole levels only */
	if (src->use == GFX_USE_DEPTH) {
		uint32_t sw, sh, dw, dh;

		level_size(src, slevel, &sw, &sh);
		level_size(dst, dlevel, &dw, &dh);
		if (sx || sy || dx || dy || w != sw || h != sh || sw != dw ||
		    sh != dh)
			return;
		pbox = NULL;
	}
	ID3D11DeviceContext_CopySubresourceRegion(
		g_ctx, (ID3D11Resource *)dst->res,
		subresource(dst, dface, dlevel), dx, dy, 0,
		(ID3D11Resource *)src->res, subresource(src, sface, slevel),
		pbox);
}

/* --- render targets --- */
static ID3D11View *target_view(GfxTex *t, uint32_t face, uint32_t level)
{
	uint32_t i = subresource(t, face, level);

	if (t->views[i])
		return t->views[i];
	HRESULT hr;

	if (t->use == GFX_USE_DEPTH) {
		D3D11_DEPTH_STENCIL_VIEW_DESC v;

		memset(&v, 0, sizeof(v));
		v.Format = t->dxfmt;
		v.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
		v.Texture2D.MipSlice = level;
		hr = ID3D11Device_CreateDepthStencilView(
			g_dev, (ID3D11Resource *)t->res, &v,
			(ID3D11DepthStencilView **)&t->views[i]);
	} else {
		D3D11_RENDER_TARGET_VIEW_DESC v;

		memset(&v, 0, sizeof(v));
		v.Format = t->dxfmt;
		if (t->type == GFX_TEX_CUBE) {
			v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			v.Texture2DArray.MipSlice = level,
			v.Texture2DArray.FirstArraySlice = face,
			v.Texture2DArray.ArraySize = 1;
		} else
			v.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
			v.Texture2D.MipSlice = level;
		hr = ID3D11Device_CreateRenderTargetView(
			g_dev, (ID3D11Resource *)t->res, &v,
			(ID3D11RenderTargetView **)&t->views[i]);
	}
	if (FAILED(hr)) {
		fprintf(stderr, "[recomp] gfx: target view failed (%08lx)\n",
			(unsigned long)hr);
		t->views[i] = NULL;
	}
	return t->views[i];
}

static void color_size(uint32_t *w, uint32_t *h)
{
	level_size(g_rt, g_rt_level, w, h);
}

/*
 * The depth surface for the current color target: the bound one, or a scratch
 * one of the color target's size when they differ. D3D8 lets depth be larger;
 * Direct3D 11 wants them equal.
 */
static GfxTex *depth_attachment(void)
{
	if (!g_ds || !g_rt)
		return NULL;
	uint32_t w, h;

	color_size(&w, &h);
	if (g_ds->w == w && g_ds->h == h)
		return g_ds;
	if (!g_scratch_depth || g_scratch_depth->w != w ||
	    g_scratch_depth->h != h || g_scratch_depth->dxfmt != g_ds->dxfmt) {
		gfx_tex_destroy(g_scratch_depth);
		g_scratch_depth = gfx_tex_create(GFX_TEX_2D, g_ds->fmt, w, h, 1,
						 GFX_USE_DEPTH);
	}
	return g_scratch_depth;
}

static int bind_targets(void)
{
	if (!g_rt)
		return 0;
	if (g_targets_bound)
		return 1;
	ID3D11RenderTargetView *rtv = (ID3D11RenderTargetView *)target_view(
		g_rt, g_rt_face, g_rt_level);
	if (!rtv)
		return 0;
	GfxTex *ds = depth_attachment();
	ID3D11DepthStencilView *dsv =
		ds ? (ID3D11DepthStencilView *)target_view(ds, 0, 0) : NULL;
	ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &rtv, dsv);
	/* The runtime unbinds the target's own view if a stage had it. */
	for (int i = 0; i < 16; ++i)
		if (g_rt->srv && g_b.tex[i] == g_rt->srv)
			g_b.tex[i] = NULL;
	g_targets_bound = 1;
	return 1;
}

void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth)
{
	if (color == g_rt && face == g_rt_face && level == g_rt_level &&
	    depth == g_ds)
		return;
	/* Send a long run of draws to the GPU so it starts early. */
	if (g_cmd_draws >= CHUNK_DRAWS) {
		ID3D11DeviceContext_Flush(g_ctx);
		g_cmd_draws = 0;
	}
	g_rt = color, g_rt_face = face, g_rt_level = level, g_ds = depth;
	g_targets_bound = 0;
}

/*
 * --- shaders, compiled off the game thread ---
 *
 * The shaders for a new key compile on the thread pool. Draws that need them
 * are skipped until they are ready, so the game never waits for the
 * compiler. Every key built is recorded in a cache file, and the recorded
 * keys compile in the background at the next start-up.
 * gfx_set_sync_pipelines(1) (the tests) compiles in place and records
 * nothing.
 */
struct lib_key {
	GfxVsKey vs;
	GfxFsKey fs;
};

struct shaders {
	ID3D11VertexShader *vs;
	ID3D11PixelShader *ps;
};

#define LIB_FAILED ((void *)1)
#define LIB_MAGIC 0x31314433u /* "3D11" */

struct lib_entry {
	void *state; /* NULL while building, LIB_FAILED, or the shaders */
};

struct job {
	struct lib_key k;
	/* copies of the shader tokens behind k.vs.prog / k.fs.prog */
	uint32_t *vs, *ps;
	uint32_t nvs, nps;
	struct lib_entry *e;
	int record;
};

static int g_sync_pipelines;
static char g_lib_cache[1024];
static CRITICAL_SECTION g_lib_file_lock;

void gfx_set_sync_pipelines(int on)
{
	g_sync_pipelines = on;
}

static uint32_t *copy_tok(const uint32_t *t, uint32_t *n)
{
	*n = 0;
	if (!t)
		return NULL;
	uint32_t k = 0;

	while (k < 65536 && t[k] != 0x0000FFFFu)
		k++;
	k++;
	uint32_t *c = (uint32_t *)malloc(4u * k);

	memcpy(c, t, 4u * k);
	*n = k;
	return c;
}

static ID3DBlob *compile(const char *src, const char *entry, const char *target)
{
	ID3DBlob *code = NULL, *err = NULL;
	HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry,
				target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
				&code, &err);
	if (FAILED(hr)) {
		InterlockedIncrement(&g_failures);
		fprintf(stderr, "[recomp] gfx: HLSL error (%s): %s\n%s\n",
			entry,
			err ? (const char *)ID3D10Blob_GetBufferPointer(err) :
			      "?",
			src);
		code = NULL;
	}
	if (err)
		ID3D10Blob_Release(err);
	return code;
}

static ID3D11VertexShader *make_vs(ID3DBlob *b)
{
	ID3D11VertexShader *s = NULL;

	if (b && FAILED(ID3D11Device_CreateVertexShader(
			 g_dev, ID3D10Blob_GetBufferPointer(b),
			 ID3D10Blob_GetBufferSize(b), NULL, &s)))
		s = NULL;
	release(b);
	return s;
}

static ID3D11PixelShader *make_ps(ID3DBlob *b)
{
	ID3D11PixelShader *s = NULL;

	if (b && FAILED(ID3D11Device_CreatePixelShader(
			 g_dev, ID3D10Blob_GetBufferPointer(b),
			 ID3D10Blob_GetBufferSize(b), NULL, &s)))
		s = NULL;
	release(b);
	return s;
}

/* Device objects are free-threaded, so the pool's threads make them. */
static struct shaders *build_shaders(const struct lib_key *k,
				     const uint32_t *vs, const uint32_t *ps)
{
	char *src = gfx_hlsl_generate(&k->vs, &k->fs, vs, ps, 1);

	if (!src) {
		InterlockedIncrement(&g_failures);
		return NULL;
	}
	struct shaders *s = (struct shaders *)calloc(1, sizeof(*s));

	s->vs = make_vs(compile(src, "vs_main", "vs_5_0"));
	s->ps = s->vs ? make_ps(compile(src, "fs_main", "ps_5_0")) : NULL;
	free(src);
	if (!s->vs || !s->ps) {
		release(s->vs);
		release(s->ps);
		free(s);
		return NULL;
	}
	return s;
}

/*
 * Writes one cache file record: magic, the key, then each shader's tokens
 * (count first).
 */
static void record_job(const struct job *j)
{
	if (!g_lib_cache[0])
		return;
	uint32_t hdr[2] = { LIB_MAGIC, (uint32_t)sizeof(struct lib_key) };

	EnterCriticalSection(&g_lib_file_lock);
	FILE *f = fopen(g_lib_cache, "ab");

	if (f) {
		fwrite(hdr, 4, 2, f);
		fwrite(&j->k, sizeof(j->k), 1, f);
		fwrite(&j->nvs, 4, 1, f);
		if (j->nvs)
			fwrite(j->vs, 4, j->nvs, f);
		fwrite(&j->nps, 4, 1, f);
		if (j->nps)
			fwrite(j->ps, 4, j->nps, f);
		fclose(f);
	}
	LeaveCriticalSection(&g_lib_file_lock);
}

static void run_job(struct job *j)
{
	struct shaders *s = build_shaders(&j->k, j->vs, j->ps);

	InterlockedExchangePointer(&j->e->state, s ? (void *)s : LIB_FAILED);
	if (s && j->record)
		record_job(j);
	free(j->vs);
	free(j->ps);
	free(j);
	InterlockedDecrement(&g_shaders_building);
}

static void CALLBACK job_callback(PTP_CALLBACK_INSTANCE inst, void *ctx)
{
	(void)inst;
	run_job((struct job *)ctx);
}

static void queue_job(const struct lib_key *k, const uint32_t *vs, uint32_t nvs,
		      const uint32_t *ps, uint32_t nps, int record)
{
	if (map_get(&g_libs, k, sizeof(*k)))
		return;
	struct lib_entry *e = (struct lib_entry *)calloc(1, sizeof(*e));

	map_put(&g_libs, k, sizeof(*k), e);
	struct job *j = (struct job *)calloc(1, sizeof(*j));

	j->k = *k, j->e = e, j->record = record;
	if (nvs)
		j->vs = (uint32_t *)malloc(4u * nvs),
		memcpy(j->vs, vs, 4u * nvs), j->nvs = nvs;
	if (nps)
		j->ps = (uint32_t *)malloc(4u * nps),
		memcpy(j->ps, ps, 4u * nps), j->nps = nps;
	g_prof.shaders++;
	InterlockedIncrement(&g_shaders_building);
	if (g_sync_pipelines ||
	    !TrySubmitThreadpoolCallback(job_callback, j, NULL))
		run_job(j);
}

/* At start-up, compiles in the background the keys earlier sessions built. */
static void prewarm_shaders(void)
{
	char path[900];

	if (!cache_dir(path, sizeof(path)))
		return;
	snprintf(g_lib_cache, sizeof(g_lib_cache), "%s\\pipelines.d3d11.v1",
		 path);
	FILE *f = fopen(g_lib_cache, "rb");

	if (!f)
		return;
	uint32_t n = 0, hdr[2];

	while (fread(hdr, 4, 2, f) == 2 && hdr[0] == LIB_MAGIC &&
	       hdr[1] == sizeof(struct lib_key)) {
		struct lib_key k;
		uint32_t nvs = 0, nps = 0, *vs = NULL, *ps = NULL;
		int ok = fread(&k, sizeof(k), 1, f) == 1 &&
			 fread(&nvs, 4, 1, f) == 1 && nvs <= 65536;
		if (ok && nvs)
			vs = (uint32_t *)malloc(4u * nvs),
			ok = fread(vs, 4, nvs, f) == nvs;
		ok = ok && fread(&nps, 4, 1, f) == 1 && nps <= 65536;
		if (ok && nps)
			ps = (uint32_t *)malloc(4u * nps),
			ok = fread(ps, 4, nps, f) == nps;
		if (ok)
			queue_job(&k, vs, nvs, ps, nps, 0), n++;
		free(vs);
		free(ps);
		if (!ok)
			break;
	}
	fclose(f);
	fprintf(stderr,
		"[recomp] gfx: building %u shader pairs from %s in the background\n",
		n, g_lib_cache);
}

/* The shaders for a draw's keys, queued the first time. NULL until built. */
static const struct shaders *shaders(const GfxDraw *d)
{
	struct lib_key k;

	memset(&k, 0, sizeof(k));
	k.vs = d->vs;
	k.fs = d->fs;
	/* the scene effects' keys, which this back end does not have */
	k.vs.pixel = k.vs.shadow = k.vs.water = 0;
	k.fs.water = 0;
	static struct lib_key last_key;
	static const struct shaders *last;

	if (last && !memcmp(&k, &last_key, sizeof(k)))
		return last;
	struct lib_entry *e =
		(struct lib_entry *)map_get(&g_libs, &k, sizeof(k));

	if (!e) {
		uint32_t nvs = 0, nps = 0;
		uint32_t *vs = k.vs.prog ? copy_tok(d->vs_tokens, &nvs) : NULL;
		uint32_t *ps = k.fs.prog ? copy_tok(d->ps_tokens, &nps) : NULL;

		queue_job(&k, vs, nvs, ps, nps, !g_sync_pipelines);
		free(vs);
		free(ps);
		e = (struct lib_entry *)map_get(&g_libs, &k, sizeof(k));
	}
	void *st = InterlockedCompareExchangePointer(&e->state, NULL, NULL);

	if (!st || st == LIB_FAILED)
		return NULL;
	last_key = k, last = (const struct shaders *)st;
	return last;
}

/* --- fixed state, cached by key --- */
static D3D11_BLEND blend_factor(uint32_t f, int x8, int alpha)
{
	switch (f) {
	case 1:
		return D3D11_BLEND_ZERO;
	case 2:
		return D3D11_BLEND_ONE;
	case 3: /* the alpha factors take no colors */
		return alpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
	case 4:
		return alpha ? D3D11_BLEND_INV_SRC_ALPHA :
			       D3D11_BLEND_INV_SRC_COLOR;
	case 5:
		return D3D11_BLEND_SRC_ALPHA;
	case 6:
		return D3D11_BLEND_INV_SRC_ALPHA;
	case 7:
		return x8 ? D3D11_BLEND_ONE : D3D11_BLEND_DEST_ALPHA;
	case 8:
		return x8 ? D3D11_BLEND_ZERO : D3D11_BLEND_INV_DEST_ALPHA;
	case 9:
		return alpha ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
	case 10:
		return alpha ? D3D11_BLEND_INV_DEST_ALPHA :
			       D3D11_BLEND_INV_DEST_COLOR;
	case 11:
		return D3D11_BLEND_SRC_ALPHA_SAT;
	default:
		return D3D11_BLEND_ONE;
	}
}

static D3D11_BLEND_OP blend_op(uint32_t op)
{
	switch (op) {
	case 2:
		return D3D11_BLEND_OP_SUBTRACT;
	case 3:
		return D3D11_BLEND_OP_REV_SUBTRACT;
	case 4:
		return D3D11_BLEND_OP_MIN;
	case 5:
		return D3D11_BLEND_OP_MAX;
	default:
		return D3D11_BLEND_OP_ADD;
	}
}

static D3D11_COMPARISON_FUNC compare(uint32_t f)
{
	switch (f) {
	case 1:
		return D3D11_COMPARISON_NEVER;
	case 2:
		return D3D11_COMPARISON_LESS;
	case 3:
		return D3D11_COMPARISON_EQUAL;
	case 4:
		return D3D11_COMPARISON_LESS_EQUAL;
	case 5:
		return D3D11_COMPARISON_GREATER;
	case 6:
		return D3D11_COMPARISON_NOT_EQUAL;
	case 7:
		return D3D11_COMPARISON_GREATER_EQUAL;
	default:
		return D3D11_COMPARISON_ALWAYS;
	}
}

static D3D11_STENCIL_OP stencil_op(uint32_t op)
{
	switch (op) {
	case 2:
		return D3D11_STENCIL_OP_ZERO;
	case 3:
		return D3D11_STENCIL_OP_REPLACE;
	case 4:
		return D3D11_STENCIL_OP_INCR_SAT;
	case 5:
		return D3D11_STENCIL_OP_DECR_SAT;
	case 6:
		return D3D11_STENCIL_OP_INVERT;
	case 7:
		return D3D11_STENCIL_OP_INCR;
	case 8:
		return D3D11_STENCIL_OP_DECR;
	default:
		return D3D11_STENCIL_OP_KEEP;
	}
}

struct blend_key {
	GfxPipeKey pipe;
	uint8_t x8, pad[3];
};

static ID3D11BlendState *blend_state(const GfxPipeKey *p, int x8)
{
	struct blend_key k;

	memset(&k, 0, sizeof(k));
	k.pipe = *p;
	k.x8 = (uint8_t)x8;
	if (!k.pipe.blend)
		k.pipe.src = k.pipe.dst = k.pipe.op = 0;
	ID3D11BlendState *s =
		(ID3D11BlendState *)map_get(&g_blends, &k, sizeof(k));
	if (s)
		return s;
	D3D11_BLEND_DESC bd;

	memset(&bd, 0, sizeof(bd));
	D3D11_RENDER_TARGET_BLEND_DESC *c = &bd.RenderTarget[0];
	uint32_t wm = k.pipe.write_mask;

	c->RenderTargetWriteMask =
		(UINT8)(((wm & 1) ? D3D11_COLOR_WRITE_ENABLE_RED : 0) |
			((wm & 2) ? D3D11_COLOR_WRITE_ENABLE_GREEN : 0) |
			((wm & 4) ? D3D11_COLOR_WRITE_ENABLE_BLUE : 0) |
			((wm & 8) ? D3D11_COLOR_WRITE_ENABLE_ALPHA : 0));
	c->SrcBlend = c->SrcBlendAlpha = D3D11_BLEND_ONE;
	c->DestBlend = c->DestBlendAlpha = D3D11_BLEND_ZERO;
	c->BlendOp = c->BlendOpAlpha = D3D11_BLEND_OP_ADD;
	if (k.pipe.blend) {
		uint32_t sf = k.pipe.src, df = k.pipe.dst;

		if (sf == 12) /* BOTHSRCALPHA */
			sf = 5, df = 6;
		else if (sf == 13) /* BOTHINVSRCALPHA */
			sf = 6, df = 5;
		c->BlendEnable = TRUE;
		c->SrcBlend = blend_factor(sf, x8, 0);
		c->SrcBlendAlpha = blend_factor(sf, x8, 1);
		c->DestBlend = blend_factor(df, x8, 0);
		c->DestBlendAlpha = blend_factor(df, x8, 1);
		c->BlendOp = c->BlendOpAlpha = blend_op(k.pipe.op);
	}
	if (FAILED(ID3D11Device_CreateBlendState(g_dev, &bd, &s)))
		return NULL;
	map_put(&g_blends, &k, sizeof(k), s);
	return s;
}

static ID3D11DepthStencilState *depth_state(const GfxDepthKey *dk)
{
	ID3D11DepthStencilState *s =
		(ID3D11DepthStencilState *)map_get(&g_depths, dk, sizeof(*dk));
	if (s)
		return s;
	D3D11_DEPTH_STENCIL_DESC dd;

	memset(&dd, 0, sizeof(dd));
	dd.DepthEnable = dk->zenable ? TRUE : FALSE;
	dd.DepthWriteMask = dk->zenable && dk->zwrite ?
				    D3D11_DEPTH_WRITE_MASK_ALL :
				    D3D11_DEPTH_WRITE_MASK_ZERO;
	dd.DepthFunc = dk->zenable ? compare(dk->zfunc) :
				     D3D11_COMPARISON_ALWAYS;
	D3D11_DEPTH_STENCILOP_DESC keep = { D3D11_STENCIL_OP_KEEP,
					    D3D11_STENCIL_OP_KEEP,
					    D3D11_STENCIL_OP_KEEP,
					    D3D11_COMPARISON_ALWAYS };
	dd.FrontFace = dd.BackFace = keep;
	if (dk->stencil) {
		D3D11_DEPTH_STENCILOP_DESC st = { stencil_op(dk->sfail),
						  stencil_op(dk->szfail),
						  stencil_op(dk->spass),
						  compare(dk->sfunc) };
		dd.StencilEnable = TRUE;
		dd.StencilReadMask = dk->sread;
		dd.StencilWriteMask = dk->swrite;
		dd.FrontFace = dd.BackFace = st;
	}
	if (FAILED(ID3D11Device_CreateDepthStencilState(g_dev, &dd, &s)))
		return NULL;
	map_put(&g_depths, dk, sizeof(*dk), s);
	return s;
}

struct raster_key {
	uint8_t cull, fill, pad[2];
	int32_t zbias;
};

/*
 * D3D's front faces are clockwise on screen. CULL_CCW (the default) culls the
 * back faces.
 */
static ID3D11RasterizerState *raster_state(uint8_t cull, uint8_t fill,
					   int32_t zbias)
{
	struct raster_key k = { cull, fill, { 0, 0 }, zbias };
	ID3D11RasterizerState *s =
		(ID3D11RasterizerState *)map_get(&g_rasters, &k, sizeof(k));
	if (s)
		return s;
	D3D11_RASTERIZER_DESC rd;

	memset(&rd, 0, sizeof(rd));
	rd.FillMode = fill == 2 ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
	rd.CullMode = cull == 3 ? D3D11_CULL_BACK :
		      cull == 2 ? D3D11_CULL_FRONT :
				  D3D11_CULL_NONE;
	rd.DepthBias = -zbias;
	rd.SlopeScaledDepthBias = -(float)zbias * 0.5f;
	rd.DepthClipEnable = TRUE;
	rd.ScissorEnable = TRUE;
	if (FAILED(ID3D11Device_CreateRasterizerState(g_dev, &rd, &s)))
		return NULL;
	map_put(&g_rasters, &k, sizeof(k), s);
	return s;
}

static D3D11_TEXTURE_ADDRESS_MODE address(uint32_t a)
{
	switch (a) {
	case 2:
		return D3D11_TEXTURE_ADDRESS_MIRROR;
	case 3:
		return D3D11_TEXTURE_ADDRESS_CLAMP;
	case 4:
		return D3D11_TEXTURE_ADDRESS_BORDER;
	case 5:
		return D3D11_TEXTURE_ADDRESS_MIRROR_ONCE;
	default:
		return D3D11_TEXTURE_ADDRESS_WRAP;
	}
}

static ID3D11SamplerState *sampler(const GfxSampler *k)
{
	ID3D11SamplerState *s =
		(ID3D11SamplerState *)map_get(&g_samplers, k, sizeof(*k));
	if (s)
		return s;
	D3D11_SAMPLER_DESC sd;

	memset(&sd, 0, sizeof(sd));
	sd.Filter = (D3D11_FILTER)((k->min >= 2 ? 0x10 : 0) |
				   (k->mag >= 2 ? 0x4 : 0) |
				   (k->mip >= 2 ? 0x1 : 0));
	sd.MaxAnisotropy = 1;
	if ((k->min == 3 || k->mag == 3) && k->max_aniso > 1)
		sd.Filter = D3D11_FILTER_ANISOTROPIC,
		sd.MaxAnisotropy = k->max_aniso > 16 ? 16 : k->max_aniso;
	sd.AddressU = address(k->addr_u);
	sd.AddressV = address(k->addr_v);
	sd.AddressW = address(k->addr_w);
	sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sd.BorderColor[0] = ((k->border >> 16) & 255) / 255.0f;
	sd.BorderColor[1] = ((k->border >> 8) & 255) / 255.0f;
	sd.BorderColor[2] = (k->border & 255) / 255.0f;
	sd.BorderColor[3] = (k->border >> 24) / 255.0f;
	sd.MinLOD = k->max_level;
	/* no mipmapping: that one level */
	sd.MaxLOD = k->mip == 0 ? (float)k->max_level : D3D11_FLOAT32_MAX;
	/* a texture pack's glyph sheet: not its smallest mips */
	if (k->lod_cap && sd.MaxLOD > (float)(k->lod_cap - 1))
		sd.MaxLOD = (float)(k->lod_cap - 1);
	if (FAILED(ID3D11Device_CreateSamplerState(g_dev, &sd, &s)))
		return g_linear; /* any sampler beats none */
	map_put(&g_samplers, k, sizeof(*k), s);
	return s;
}

/* --- drawing --- */
static void set_viewport(const uint32_t vp[6])
{
	float zmin, zmax;

	memcpy(&zmin, &vp[4], 4);
	memcpy(&zmax, &vp[5], 4);
	uint32_t w, h;

	color_size(&w, &h);
	float x = (float)vp[0], y = (float)vp[1], vw = (float)vp[2],
	      vh = (float)vp[3];
	if (x > w)
		x = (float)w;
	if (y > h)
		y = (float)h;
	if (x + vw > w)
		vw = w - x;
	if (y + vh > h)
		vh = h - y;
	D3D11_VIEWPORT v = { x, y, vw, vh, zmin, zmax };

	if (g_b.valid && !memcmp(&v, &g_b.vp, sizeof(v)))
		return;
	ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &v);
	g_b.vp = v;
}

/* GfxDraw.scissor, clamped to the target; all of it when none. */
static void set_scissor(const int32_t sc[4])
{
	uint32_t w, h;

	color_size(&w, &h);
	LONG x0 = 0, y0 = 0, x1 = (LONG)w, y1 = (LONG)h;

	if (sc[2] > 0) {
		x0 = sc[0] < 0 ? 0 : sc[0];
		y0 = sc[1] < 0 ? 0 : sc[1];
		x1 = sc[0] + sc[2];
		y1 = sc[1] + sc[3];
		if (x1 > (LONG)w)
			x1 = (LONG)w;
		if (y1 > (LONG)h)
			y1 = (LONG)h;
		if (x1 < x0)
			x1 = x0;
		if (y1 < y0)
			y1 = y0;
	}
	D3D11_RECT r = { x0, y0, x1, y1 };

	if (g_b.valid && !memcmp(&r, &g_b.sc, sizeof(r)))
		return;
	ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &r);
	g_b.sc = r;
}

/* Index count for a D3D primitive count. */
static uint32_t vertex_count(uint32_t prim, uint32_t n)
{
	switch (prim) {
	case GFX_POINTLIST:
		return n;
	case GFX_LINELIST:
		return n * 2;
	case GFX_LINESTRIP:
		return n + 1;
	case GFX_TRIANGLELIST:
		return n * 3;
	case GFX_TRIANGLESTRIP:
		return n + 2;
	case GFX_TRIANGLEFAN:
		return n * 3; /* as a list */
	default:
		return 0;
	}
}

static D3D11_PRIMITIVE_TOPOLOGY topology(uint32_t prim)
{
	switch (prim) {
	case GFX_POINTLIST:
		return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
	case GFX_LINELIST:
		return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
	case GFX_LINESTRIP:
		return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
	case GFX_TRIANGLESTRIP:
		return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
	default:
		return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	}
}

/* The context's constant buffers and the shaders' own state after a reset. */
static void bind_defaults(void)
{
	ID3D11Buffer *vsb[2] = { g_ucb, g_bcb };

	ID3D11DeviceContext_VSSetConstantBuffers(g_ctx, 0, 2, vsb);
	ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_ucb);
	ID3D11DeviceContext_IASetInputLayout(g_ctx, NULL);
}

static void draw_encode(const GfxDraw *d)
{
	if (!bind_targets()) {
		gfx_prof_skip(GFX_SKIP_NO_TARGET);
		return;
	}
	const struct shaders *sh = shaders(d);

	if (!sh) {
		gfx_prof_skip(
			GFX_SKIP_PIPELINE); /* still building (or failed) */
		return;
	}
	GfxTex *ds = depth_attachment();
	GfxDepthKey dk;

	memset(&dk, 0, sizeof(dk));
	if (ds) {
		dk = d->depth;
		if (!ds->has_stencil)
			dk.stencil = 0;
		if (!dk.stencil)
			dk.sfail = dk.szfail = dk.spass = dk.sfunc = dk.sread =
				dk.swrite = 0;
	}
	ID3D11BlendState *bs = blend_state(&d->pipe, g_rt->x8);
	ID3D11DepthStencilState *dss = depth_state(&dk);
	ID3D11RasterizerState *rs =
		raster_state(d->cull, d->fill == 2 ? 2 : 3, ds ? d->zbias : 0);
	if (!bs || !dss || !rs) {
		InterlockedIncrement(&g_failures);
		return;
	}

	/* Texture views and samplers by stage. */
	ID3D11ShaderResourceView *tex[16] = { 0 };
	ID3D11SamplerState *samp[8];

	for (int i = 0; i < 8; ++i) {
		samp[i] = g_b.valid && g_b.sampler[i] ? g_b.sampler[i] :
							g_linear;
		GfxTex *t = d->tex[i];
		int wanted = d->fs.prog || i < d->fs.nstages ? d->fs.st[i].tex :
							       0;
		if (!wanted)
			continue;
		samp[i] = sampler(&d->samp[i]);
		if (!t || !t->srv || t == g_rt ||
		    (wanted == 2) != (t->type == GFX_TEX_CUBE))
			continue; /* unbound or the current target: none */
		tex[wanted == 2 ? 8 + i : i] = t->srv;
	}

	/* Vertex streams: a static buffer's view, or a copy in the ring. */
	ID3D11ShaderResourceView *stream[GFX_NSTREAMS] = { 0 };
	int32_t vb[4] = { 0 };
	uint32_t copy_bytes = 0;

	for (int s = 0; s < GFX_NSTREAMS; ++s)
		if (!d->buf[s] && d->data[s] && d->size[s])
			copy_bytes +=
				(d->size[s] + 16 + 15) &
				~15u; /* the slack: a last element read whole */
	if (copy_bytes) {
		uint32_t at;
		uint8_t *p = ring_map(&g_vring, copy_bytes, &at);

		if (!p)
			return;
		for (int s = 0; s < GFX_NSTREAMS; ++s)
			if (!d->buf[s] && d->data[s] && d->size[s]) {
				memcpy(p, d->data[s], d->size[s]);
				stream[s] = g_vring.srv;
				vb[s] = (int32_t)at;
				uint32_t n = (d->size[s] + 16 + 15) & ~15u;

				p += n;
				at += n;
			}
		ring_done(&g_vring);
	}
	for (int s = 0; s < GFX_NSTREAMS; ++s)
		if (d->buf[s])
			stream[s] = d->buf[s]->srv,
			vb[s] = (int32_t)d->buf_off[s];

	uint32_t n = vertex_count(d->prim, d->count);
	uint32_t ioff = 0;
	DXGI_FORMAT ifmt = d->index_size == 2 ? DXGI_FORMAT_R16_UINT :
						DXGI_FORMAT_R32_UINT;
	ID3D11Buffer *ib = NULL;

	if (d->prim == GFX_TRIANGLEFAN) {
		/* No fans in Direct3D 11: a list with the same vertices. */
		uint32_t *idx = (uint32_t *)ring_map(&g_iring, n * 4, &ioff);

		if (!idx)
			return;
		for (uint32_t i = 0; i < d->count; ++i) {
			uint32_t k[3] = { 0, i + 1, i + 2 };

			for (int j = 0; j < 3; ++j) {
				if (!d->indices)
					idx[3 * i + j] = d->vertex_start + k[j];
				else if (d->index_size == 2)
					idx[3 * i + j] =
						((const uint16_t *)
							 d->indices)[k[j]];
				else
					idx[3 * i + j] =
						((const uint32_t *)
							 d->indices)[k[j]];
			}
		}
		ring_done(&g_iring);
		ib = g_iring.buf;
		ifmt = DXGI_FORMAT_R32_UINT;
	} else if (d->ibuf) {
		ib = d->ibuf->buf;
		ioff = d->ibuf_off;
	} else if (d->indices) {
		uint8_t *p = ring_map(&g_iring, n * d->index_size, &ioff);

		if (!p)
			return;
		memcpy(p, d->indices, (size_t)n * d->index_size);
		ring_done(&g_iring);
		ib = g_iring.buf;
	}

	/*
	 * The uniforms the shaders read: lights only when lit, vertex shader
	 * constants only with a vertex shader, pixel shader constants only with
	 * a pixel shader.
	 */
	size_t need = offsetof(GfxU, light) +
		      (size_t)d->vs.nlights * sizeof(GfxLight);
	if (d->vs.prog)
		need = offsetof(GfxU, psc);
	if (d->fs.prog)
		need = sizeof(GfxU);
	if (!g_b.valid || need > g_last_u_need ||
	    memcmp(&d->u, &g_last_u, need)) {
		cb_write(g_ucb, &d->u, need);
		memcpy(&g_last_u, &d->u, need);
		g_last_u_need = need;
	}

	ID3D11DeviceContext *c = g_ctx;
	int all = !g_b.valid;

	if (all)
		bind_defaults();
	if (all || memcmp(vb, g_b.vb, sizeof(vb))) {
		int32_t v4[4] = { vb[0], vb[1], vb[2], vb[3] };

		cb_write(g_bcb, v4, sizeof(v4));
		memcpy(g_b.vb, vb, sizeof(vb));
	}
	if (all || memcmp(stream, g_b.stream, sizeof(stream))) {
		ID3D11DeviceContext_VSSetShaderResources(c, 0, GFX_NSTREAMS,
							 stream);
		memcpy(g_b.stream, stream, sizeof(stream));
	}
	if (all || memcmp(tex, g_b.tex, sizeof(tex))) {
		ID3D11DeviceContext_PSSetShaderResources(c, TEX2D_SLOT, 16,
							 tex);
		memcpy(g_b.tex, tex, sizeof(tex));
	}
	if (all || memcmp(samp, g_b.sampler, sizeof(samp))) {
		ID3D11DeviceContext_PSSetSamplers(c, 0, 8, samp);
		memcpy(g_b.sampler, samp, sizeof(samp));
	}
	if (all || sh->vs != g_b.vs)
		ID3D11DeviceContext_VSSetShader(c, sh->vs, NULL, 0),
			g_b.vs = sh->vs;
	if (all || sh->ps != g_b.ps)
		ID3D11DeviceContext_PSSetShader(c, sh->ps, NULL, 0),
			g_b.ps = sh->ps;
	if (all || bs != g_b.blend)
		ID3D11DeviceContext_OMSetBlendState(c, bs, NULL, 0xFFFFFFFFu),
			g_b.blend = bs;
	if (all || dss != g_b.depth || d->stencil_ref != g_b.sref)
		ID3D11DeviceContext_OMSetDepthStencilState(c, dss,
							   d->stencil_ref),
			g_b.depth = dss, g_b.sref = d->stencil_ref;
	if (all || rs != g_b.rs)
		ID3D11DeviceContext_RSSetState(c, rs), g_b.rs = rs;
	D3D11_PRIMITIVE_TOPOLOGY topo = topology(d->prim);

	if (all || topo != g_b.topo)
		ID3D11DeviceContext_IASetPrimitiveTopology(c, topo),
			g_b.topo = topo;
	set_viewport(d->vp);
	set_scissor(d->scissor);
	g_b.valid = 1;

	if (ib) {
		ID3D11DeviceContext_IASetIndexBuffer(c, ib, ifmt, ioff);
		ID3D11DeviceContext_DrawIndexed(c, n, 0, 0);
	} else
		ID3D11DeviceContext_Draw(c, n, d->vertex_start);
	g_cmd_draws++;
}

void gfx_draw(const GfxDraw *d)
{
	if (!g_dev || !d->count)
		return;
	uint64_t t0 = gfx_profiling ? gfx_now_ns() : 0;

	draw_encode(d);
	if (gfx_profiling)
		g_prof.draw_ns += gfx_now_ns() - t0, g_prof.draws++;
}

/* --- clears --- */
/* Part of the target: a quad per rectangle, writing what flags say. */
static void clear_drawn(const D3D11_RECT *r, uint32_t n, uint32_t flags,
			const float c[4], float z, uint32_t stencil)
{
	struct {
		float color[4];
		float z, pad[3];
	} u = { { c[0], c[1], c[2], c[3] }, z, { 0, 0, 0 } };
	cb_write(g_ccb, &u, sizeof(u));
	ID3D11DeviceContext *x = g_ctx;
	uint32_t w, h;

	color_size(&w, &h);
	D3D11_VIEWPORT v = { 0, 0, (float)w, (float)h, 0, 1 };

	ID3D11DeviceContext_RSSetViewports(x, 1, &v);
	ID3D11DeviceContext_RSSetState(x, raster_state(1, 3, 0));
	ID3D11DeviceContext_VSSetShader(x, g_clear_vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(x, g_clear_ps, NULL, 0);
	ID3D11DeviceContext_VSSetConstantBuffers(x, 0, 1, &g_ccb);
	ID3D11DeviceContext_PSSetConstantBuffers(x, 0, 1, &g_ccb);
	GfxPipeKey no_color; /* write mask 0 */

	memset(&no_color, 0, sizeof(no_color));
	ID3D11DeviceContext_OMSetBlendState(
		x, (flags & 1) ? g_blend_none : blend_state(&no_color, 0), NULL,
		0xFFFFFFFFu);
	ID3D11DeviceContext_OMSetDepthStencilState(
		x, g_clear_depth[(flags >> 1) & 3], stencil);
	ID3D11DeviceContext_IASetPrimitiveTopology(
		x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	for (uint32_t i = 0; i < n; ++i) {
		ID3D11DeviceContext_RSSetScissorRects(x, 1, &r[i]);
		ID3D11DeviceContext_Draw(x, 3, 0);
	}
	g_b.valid = 0;
}

void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6])
{
	if (!g_dev || !g_rt)
		return;
	if (!g_ds)
		flags &= 1;
	if (!flags || !bind_targets())
		return;
	GfxTex *ds = depth_attachment();

	if (!ds || !ds->has_stencil)
		flags &= ~4u;
	if (!ds)
		flags &= 1;
	float c[4] = { ((color >> 16) & 255) / 255.0f,
		       ((color >> 8) & 255) / 255.0f, (color & 255) / 255.0f,
		       (color >> 24) / 255.0f };
	uint32_t w, h;

	color_size(&w, &h);
	int whole = !nrects && vp[0] == 0 && vp[1] == 0 && vp[2] >= w &&
		    vp[3] >= h;
	if (whole) {
		if (flags & 1)
			ID3D11DeviceContext_ClearRenderTargetView(
				g_ctx,
				(ID3D11RenderTargetView *)target_view(
					g_rt, g_rt_face, g_rt_level),
				c);
		UINT f = ((flags & 2) ? D3D11_CLEAR_DEPTH : 0) |
			 ((flags & 4) ? D3D11_CLEAR_STENCIL : 0);
		if (f)
			ID3D11DeviceContext_ClearDepthStencilView(
				g_ctx,
				(ID3D11DepthStencilView *)target_view(ds, 0, 0),
				f, z, (UINT8)stencil);
		return;
	}
	/* The viewport, intersected with each rectangle. */
	D3D11_RECT stack[16], *r = stack;
	uint32_t n = 0;
	int32_t vx0 = (int32_t)vp[0], vy0 = (int32_t)vp[1],
		vx1 = vx0 + (int32_t)vp[2], vy1 = vy0 + (int32_t)vp[3];
	int32_t whole_rect[4] = { vx0, vy0, vx1, vy1 };

	if (!nrects)
		rects = whole_rect, nrects = 1;
	if (nrects > 16)
		r = (D3D11_RECT *)malloc(sizeof(D3D11_RECT) * nrects);
	for (uint32_t i = 0; i < nrects; ++i) {
		int32_t x0 = rects[4 * i] > vx0 ? rects[4 * i] : vx0,
			y0 = rects[4 * i + 1] > vy0 ? rects[4 * i + 1] : vy0;
		int32_t x1 = rects[4 * i + 2] < vx1 ? rects[4 * i + 2] : vx1,
			y1 = rects[4 * i + 3] < vy1 ? rects[4 * i + 3] : vy1;
		x1 = x1 < (int32_t)w ? x1 : (int32_t)w,
		y1 = y1 < (int32_t)h ? y1 : (int32_t)h;
		x0 = x0 > 0 ? x0 : 0, y0 = y0 > 0 ? y0 : 0;
		if (x1 > x0 && y1 > y0)
			r[n++] = (D3D11_RECT){ x0, y0, x1, y1 };
	}
	if (n)
		clear_drawn(r, n, flags, c, z, stencil);
	if (r != stack)
		free(r);
}

/* --- window --- */
static void swap_view(void)
{
	ID3D11Texture2D *bb = NULL;

	if (SUCCEEDED(IDXGISwapChain1_GetBuffer(g_swap, 0, &IID_ID3D11Texture2D,
						(void **)&bb))) {
		if (FAILED(ID3D11Device_CreateRenderTargetView(
			    g_dev, (ID3D11Resource *)bb, NULL, &g_swap_rtv)))
			g_swap_rtv = NULL;
		ID3D11Texture2D_Release(bb);
	}
}

/* Fits the swap chain to the window's size in pixels. */
static void swap_fit(void)
{
	int pw = 0, ph = 0;

	if (g_window)
		SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
	if (pw <= 0 || ph <= 0)
		pw = (int)g_want_w, ph = (int)g_want_h;
	if (pw <= 0 || ph <= 0 ||
	    ((uint32_t)pw == g_swap_w && (uint32_t)ph == g_swap_h))
		return;
	ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
	g_targets_bound = 0;
	release(g_swap_rtv);
	g_swap_rtv = NULL;
	HRESULT hr = IDXGISwapChain1_ResizeBuffers(
		g_swap, 0, (UINT)pw, (UINT)ph, DXGI_FORMAT_UNKNOWN,
		g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
	if (FAILED(hr))
		fprintf(stderr,
			"[recomp] gfx: swap chain resize to %dx%d failed (%08lx)\n",
			pw, ph, (unsigned long)hr);
	else
		g_swap_w = (uint32_t)pw, g_swap_h = (uint32_t)ph;
	swap_view();
}

/*
 * The overlay text ("60 FPS 16.7ms") from the presents of the last half second.
 */
static void fps_tick(void)
{
	double now = (double)gfx_now_ns() * 1e-9;

	if (!g_fps_since)
		g_fps_since = now;
	g_fps_frames++;
	double dt = now - g_fps_since;

	if (dt >= 0.5) {
		double fps = g_fps_frames / dt;

		snprintf(g_fps_text, sizeof(g_fps_text), "%.0f FPS %.1fms", fps,
			 dt * 1000.0 / g_fps_frames);
		g_fps_since = now;
		g_fps_frames = 0;
	}
}

static void draw_overlay(uint32_t w, uint32_t h)
{
	struct {
		float rect[4], scale;
		uint32_t n;
		float size[2];
		uint32_t text[32];
	} u;
	memset(&u, 0, sizeof(u));
	for (const char *c = g_fps_text; *c && u.n < 32; ++c) {
		uint32_t k = *c >= '0' && *c <= '9' ? (uint32_t)(*c - '0') :
			     *c == 'F'		    ? 10 :
			     *c == 'P'		    ? 11 :
			     *c == 'S'		    ? 12 :
			     *c == 'm'		    ? 13 :
			     *c == 's'		    ? 14 :
			     *c == '.'		    ? 15 :
						      16;
		u.text[u.n++] = k;
	}
	u.scale = (float)(h >= 1400 ? 3 : 2);
	u.rect[0] = u.rect[1] = 4 * u.scale;
	u.rect[2] = (float)(u.n * 6 + 3) * u.scale, u.rect[3] = 11 * u.scale;
	u.size[0] = (float)w;
	u.size[1] = (float)h;
	cb_write(g_ocb, &u, sizeof(u));
	ID3D11DeviceContext *x = g_ctx;

	ID3D11DeviceContext_VSSetShader(x, g_overlay_vs, NULL, 0);
	ID3D11DeviceContext_PSSetShader(x, g_overlay_ps, NULL, 0);
	ID3D11DeviceContext_VSSetConstantBuffers(x, 0, 1, &g_ocb);
	ID3D11DeviceContext_PSSetConstantBuffers(x, 0, 1, &g_ocb);
	ID3D11DeviceContext_OMSetBlendState(x, g_blend_over, NULL, 0xFFFFFFFFu);
	ID3D11DeviceContext_IASetPrimitiveTopology(
		x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ID3D11DeviceContext_Draw(x, 4, 0);
}

/*
 * For a frame trace: how long Present took, and which refresh the display
 * last showed a frame at (gfx_d3d12.c's twin).
 */
static void trace_present(uint64_t t0)
{
	DXGI_FRAME_STATISTICS st;
	LARGE_INTEGER freq;

	gfx_trace.present_ns += gfx_now_ns() - t0;
	if (FAILED(IDXGISwapChain1_GetFrameStatistics(g_swap, &st)) ||
	    !QueryPerformanceFrequency(&freq) ||
	    st.PresentCount == gfx_trace.shown)
		return;
	gfx_trace.shown_ns = (uint64_t)((double)st.SyncQPCTime.QuadPart * 1e9 /
					(double)freq.QuadPart);
	gfx_trace.vblank = st.SyncRefreshCount;
	gfx_trace.shown =
		st.PresentCount; /* counts presents, not shown frames */
}

void gfx_present(GfxTex *bb)
{
	if (!g_dev)
		return;
	uint64_t present_start = gfx_profiling ? gfx_now_ns() : 0;

	g_present_thread = GetCurrentThreadId();
	scn_frame_end();
	int presented = 0;

	if (g_swap && bb && bb->srv && g_present_ps) {
		swap_fit();
		if (g_swap_rtv) {
			ID3D11DeviceContext *x = g_ctx;

			ID3D11DeviceContext_OMSetRenderTargets(
				x, 1, &g_swap_rtv, NULL);
			g_targets_bound = 0;
			D3D11_VIEWPORT v = {
				0, 0, (float)g_swap_w, (float)g_swap_h, 0, 1
			};
			ID3D11DeviceContext_RSSetViewports(x, 1, &v);
			ID3D11DeviceContext_RSSetState(x, g_rs_util);
			ID3D11DeviceContext_OMSetBlendState(x, g_blend_none,
							    NULL, 0xFFFFFFFFu);
			ID3D11DeviceContext_OMSetDepthStencilState(x, NULL, 0);
			ID3D11DeviceContext_VSSetShader(x, g_present_vs, NULL,
							0);
			ID3D11DeviceContext_PSSetShader(x, g_present_ps, NULL,
							0);
			ID3D11DeviceContext_PSSetShaderResources(x, TEX2D_SLOT,
								 1, &bb->srv);
			ID3D11DeviceContext_PSSetSamplers(x, 0, 1, &g_linear);
			ID3D11DeviceContext_IASetPrimitiveTopology(
				x, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ID3D11DeviceContext_Draw(x, 3, 0);
			if (g_fxs.fps != 0.0f)
				draw_overlay(g_swap_w, g_swap_h);
			ID3D11ShaderResourceView *none = NULL;

			ID3D11DeviceContext_PSSetShaderResources(x, TEX2D_SLOT,
								 1, &none);
			g_b.valid = 0;
			presented = 1;
		}
	}
	fps_tick();
	fx_reload();
	g_serial++;
	g_cmd_draws = 0;
	if (presented) {
		uint64_t t0 = gfx_profiling || gfx_tracing ? gfx_now_ns() : 0;
		HRESULT hr = IDXGISwapChain1_Present(
			g_swap, g_vsync ? 1 : 0,
			!g_vsync && g_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
		if (gfx_profiling)
			g_prof.swap_ns += gfx_now_ns() - t0;
		if (gfx_tracing)
			trace_present(t0);
		if (hr == DXGI_ERROR_DEVICE_REMOVED ||
		    hr == DXGI_ERROR_DEVICE_RESET) {
			static int told;
			HRESULT why;

			if (!told++) {
				why = ID3D11Device_GetDeviceRemovedReason(
					g_dev);
				fprintf(stderr,
					"[recomp] gfx: device removed (%08lx)\n",
					(unsigned long)why);
			}
		}
	} else
		ID3D11DeviceContext_Flush(g_ctx);
	if (gfx_profiling)
		prof_frame(present_start);
}

void gfx_finish(void)
{
	if (!g_dev || !g_finish_query)
		return;
	ID3D11DeviceContext_End(g_ctx, (ID3D11Asynchronous *)g_finish_query);
	while (ID3D11DeviceContext_GetData(g_ctx,
					   (ID3D11Asynchronous *)g_finish_query,
					   NULL, 0, 0) == S_FALSE)
		SwitchToThread();
}

void gfx_resize(uint32_t w, uint32_t h)
{
	g_want_w = w;
	g_want_h = h;
}

/* --- what this back end leaves out: the scene effects and renderer --- */
void gfx_scene_done(GfxTex *color, const GfxScene *s)
{
	(void)color;
	(void)s;
}
void gfx_trace_dump(const char *path)
{
	(void)path;
}
void gfx_set_focus(const float *pos)
{
	(void)pos;
}
void gfx_set_moghouse(int in)
{
	(void)in;
}
int gfx_sun_shadows_shown(void)
{
	return 0;
}
float gfx_sun_prime(float *center)
{
	(void)center;
	return 0.0f;
}
int gfx_rt_supported(void)
{
	return 0;
}
/* No distance-field glyphs here: texture packs' _sdf entries are not used. */
int gfx_sdf_supported(void)
{
	return 0;
}

#include "gfx_scene_d3d11.inc"

/* --- start-up --- */
/* The device's own functions: present, frame-rate overlay, clears. */
static const char UTIL_HLSL[] =
	"Texture2D tex : register(t4);\n"
	"SamplerState smp : register(s0);\n"
	"struct PO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
	"PO present_vs(uint vid : SV_VertexID) {\n"
	"  float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"  PO o; o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = p; return o;\n"
	"}\n"
	"float4 present_fs(PO i) : SV_Target {\n"
	"  return float4(tex.Sample(smp, i.uv).rgb, 1.0);\n"
	"}\n"
	"cbuffer CL : register(b0) { float4 ccolor; float cz; };\n"
	"float4 clear_vs(uint vid : SV_VertexID) : SV_Position {\n"
	"  float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"  return float4(p * float2(2, -2) + float2(-1, 1), cz, 1);\n"
	"}\n"
	"float4 clear_fs() : SV_Target { return ccolor; }\n";

static int make_util(void)
{
	g_present_vs = make_vs(compile(UTIL_HLSL, "present_vs", "vs_5_0"));
	g_present_ps = make_ps(compile(UTIL_HLSL, "present_fs", "ps_5_0"));
	g_clear_vs = make_vs(compile(UTIL_HLSL, "clear_vs", "vs_5_0"));
	g_clear_ps = make_ps(compile(UTIL_HLSL, "clear_fs", "ps_5_0"));
	g_overlay_vs =
		make_vs(compile(gfx_hlsl_overlay, "overlay_vs", "vs_5_0"));
	g_overlay_ps =
		make_ps(compile(gfx_hlsl_overlay, "overlay_fs", "ps_5_0"));
	D3D11_BLEND_DESC bd;

	memset(&bd, 0, sizeof(bd));
	D3D11_RENDER_TARGET_BLEND_DESC *c = &bd.RenderTarget[0];

	c->RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	c->SrcBlend = c->SrcBlendAlpha = D3D11_BLEND_ONE;
	c->DestBlend = c->DestBlendAlpha = D3D11_BLEND_ZERO;
	c->BlendOp = c->BlendOpAlpha = D3D11_BLEND_OP_ADD;
	ID3D11Device_CreateBlendState(g_dev, &bd, &g_blend_none);
	c->BlendEnable = TRUE;
	c->SrcBlend = D3D11_BLEND_SRC_ALPHA;
	c->DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
	ID3D11Device_CreateBlendState(g_dev, &bd, &g_blend_over);
	D3D11_RASTERIZER_DESC rd;

	memset(&rd, 0, sizeof(rd));
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = TRUE;
	ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs_util);
	/* a clear's depth and stencil writes, by flags 2 (depth) and 4 */
	for (int i = 0; i < 4; ++i) {
		D3D11_DEPTH_STENCIL_DESC dd;

		memset(&dd, 0, sizeof(dd));
		dd.DepthEnable = (i & 1) ? TRUE : FALSE;
		dd.DepthWriteMask = (i & 1) ? D3D11_DEPTH_WRITE_MASK_ALL :
					      D3D11_DEPTH_WRITE_MASK_ZERO;
		dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
		D3D11_DEPTH_STENCILOP_DESC st = { D3D11_STENCIL_OP_REPLACE,
						  D3D11_STENCIL_OP_REPLACE,
						  D3D11_STENCIL_OP_REPLACE,
						  D3D11_COMPARISON_ALWAYS };
		dd.StencilEnable = (i & 2) ? TRUE : FALSE;
		dd.StencilReadMask = dd.StencilWriteMask = 0xFF;
		dd.FrontFace = dd.BackFace = st;
		ID3D11Device_CreateDepthStencilState(g_dev, &dd,
						     &g_clear_depth[i]);
	}
	GfxSampler linear;

	memset(&linear, 0, sizeof(linear));
	linear.addr_u = linear.addr_v = linear.addr_w = 3,
	linear.mag = linear.min = 2;
	g_linear = sampler(&linear);
	return g_present_vs && g_present_ps && g_clear_vs && g_clear_ps &&
	       g_blend_none && g_blend_over && g_rs_util && g_linear;
}

/*
 * Creates the device on the high-performance adapter, else the default one.
 * FFXI_D3D11_WARP=1 draws with Windows' software rasterizer instead.
 */
static int make_device(void)
{
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	const char *dbg = getenv("FFXI_D3D11_DEBUG");

	if (dbg && dbg[0] == '1')
		flags |= D3D11_CREATE_DEVICE_DEBUG;
	const char *warp = getenv("FFXI_D3D11_WARP");
	int use_warp = warp && warp[0] == '1';

	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&g_factory)))
		g_factory = NULL;
	IDXGIFactory6 *f6 = NULL;
	IDXGIAdapter1 *adapter = NULL;

	if (g_factory && !use_warp &&
	    SUCCEEDED(IDXGIFactory2_QueryInterface(
		    g_factory, &IID_IDXGIFactory6, (void **)&f6))) {
		IDXGIFactory6_EnumAdapterByGpuPreference(
			f6, 0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
			&IID_IDXGIAdapter1, (void **)&adapter);
		IDXGIFactory6_Release(f6);
	}
	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1,
						    D3D_FEATURE_LEVEL_11_0 };
	D3D_DRIVER_TYPE type = use_warp ? D3D_DRIVER_TYPE_WARP :
			       adapter	? D3D_DRIVER_TYPE_UNKNOWN :
					  D3D_DRIVER_TYPE_HARDWARE;
	D3D_FEATURE_LEVEL got = 0;
	HRESULT hr = E_FAIL;
	/* Windows 7's runtime does not know 11_1 and refuses the list. */
	for (int first = 0; first < 2 && FAILED(hr); ++first)
		hr = D3D11CreateDevice((IDXGIAdapter *)adapter, type, NULL,
				       flags, levels + first, 2 - first,
				       D3D11_SDK_VERSION, &g_dev, &got, &g_ctx);
	if (FAILED(hr) && adapter)
		hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
				       flags, levels + 1, 1, D3D11_SDK_VERSION,
				       &g_dev, &got, &g_ctx);
	char name[128] = "?";

	if (adapter) {
		DXGI_ADAPTER_DESC1 ad;

		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, &ad)))
			WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1,
					    name, sizeof(name), NULL, NULL);
		IDXGIAdapter1_Release(adapter);
	} else if (use_warp)
		snprintf(name, sizeof(name), "WARP");
	if (FAILED(hr)) {
		fprintf(stderr,
			"[recomp] gfx: no Direct3D 11 device at feature level 11_0 (%08lx)\n",
			(unsigned long)hr);
		g_dev = NULL;
		g_ctx = NULL;
		return 0;
	}
	D3D11_FEATURE_DATA_D3D11_OPTIONS o;

	memset(&o, 0, sizeof(o));
	ID3D11Device_CheckFeatureSupport(g_dev, D3D11_FEATURE_D3D11_OPTIONS, &o,
					 sizeof(o));
	g_vring.overwrite = o.MapNoOverwriteOnDynamicBufferSRV != 0;
	UINT support = 0;

	if (FAILED(ID3D11Device_CheckFormatSupport(
		    g_dev, DXGI_FORMAT_B8G8R8X8_UNORM, &support)) ||
	    !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
		g_x8_format = DXGI_FORMAT_B8G8R8A8_UNORM;
	fprintf(stderr,
		"[recomp] gfx: Direct3D 11 on %s (feature level %s%s)\n", name,
		got == D3D_FEATURE_LEVEL_11_1 ? "11_1" : "11_0",
		g_vring.overwrite ? "" : ", vertices copied per draw");
	return 1;
}

static void make_swap_chain(SDL_Window *win)
{
	IDXGIFactory5 *f5 = NULL;
	HWND hwnd = (HWND)SDL_GetPointerProperty(
		SDL_GetWindowProperties(win),
		SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
	if (!hwnd || !g_factory) {
		fprintf(stderr,
			"[recomp] gfx: no window handle for the swap chain: %s\n",
			SDL_GetError());
		return;
	}
	if (SUCCEEDED(IDXGIFactory2_QueryInterface(
		    g_factory, &IID_IDXGIFactory5, (void **)&f5))) {
		BOOL allow = FALSE;

		if (SUCCEEDED(IDXGIFactory5_CheckFeatureSupport(
			    f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow,
			    sizeof(allow))))
			g_tearing = allow != FALSE;
		IDXGIFactory5_Release(f5);
	}
	int pw = 0, ph = 0;

	SDL_GetWindowSizeInPixels(win, &pw, &ph);
	DXGI_SWAP_CHAIN_DESC1 sd;

	memset(&sd, 0, sizeof(sd));
	sd.Width = pw > 0 ? (UINT)pw : 640, sd.Height = ph > 0 ? (UINT)ph : 480;
	sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	sd.SampleDesc.Count = 1;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.BufferCount = 3;
	sd.Scaling = DXGI_SCALING_STRETCH;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	sd.Flags = g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
	HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(
		g_factory, (IUnknown *)g_dev, hwnd, &sd, NULL, NULL, &g_swap);
	g_flip = SUCCEEDED(hr);
	if (FAILED(hr)) {
		/* before Windows 10: the old blit model */
		g_tearing = 0;
		sd.Flags = 0;
		sd.BufferCount = 1;
		sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		hr = IDXGIFactory2_CreateSwapChainForHwnd(g_factory,
							  (IUnknown *)g_dev,
							  hwnd, &sd, NULL, NULL,
							  &g_swap);
	}
	if (FAILED(hr)) {
		fprintf(stderr, "[recomp] gfx: swap chain failed (%08lx)\n",
			(unsigned long)hr);
		g_swap = NULL;
		return;
	}
	IDXGIFactory2_MakeWindowAssociation(
		g_factory, hwnd,
		DXGI_MWA_NO_ALT_ENTER); /* full screen is the window's (SDL) */
	g_swap_w = sd.Width;
	g_swap_h = sd.Height;
	swap_view();
}

uint64_t gfx_window_flags(void)
{
	return 0;
}

static void teardown(void)
{
	release(g_ctx);
	release(g_dev);
	release(g_factory);
	g_ctx = NULL, g_dev = NULL, g_factory = NULL;
}

int gfx_init(void *window, int vsync)
{
	if (g_dev)
		return 1;
	if (!make_device())
		return 0;
	InitializeCriticalSection(&g_lib_file_lock);
	g_vring.bind = D3D11_BIND_SHADER_RESOURCE;
	g_iring.bind = D3D11_BIND_INDEX_BUFFER;
	g_iring.overwrite = 1;
	D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };

	if (FAILED(ID3D11Device_CreateQuery(g_dev, &qd, &g_finish_query)))
		g_finish_query = NULL;
	g_ucb = make_buffer(sizeof(GfxU), D3D11_USAGE_DYNAMIC,
			    D3D11_BIND_CONSTANT_BUFFER, 0);
	g_bcb = make_buffer(16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER,
			    0);
	g_ocb = make_buffer(160, D3D11_USAGE_DYNAMIC,
			    D3D11_BIND_CONSTANT_BUFFER, 0);
	g_ccb = make_buffer(32, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER,
			    0);
	if (!ring_make(&g_vring, VRING) || !ring_make(&g_iring, IRING) ||
	    !g_ucb || !g_bcb || !g_ocb || !g_ccb || !make_util()) {
		fprintf(stderr, "[recomp] gfx: Direct3D 11 set-up failed\n");
		teardown();
		return 0;
	}
	const char *prof = getenv("FFXI_PROFILE");

	gfx_profiling = prof && prof[0] && prof[0] != '0';
	/*
	 * FFXI_FPS=0 hides the overlay. The settings file's fps (from Config >
	 * Modern) has the last word.
	 */
	fx_config();
	/* Every cascade can be drawn in one frame here, so roll 3. */
	gfx_shadow_multi = 1;
	gfx_fx_default("scene_shadow_roll", 3.0f);
	const char *show = getenv("FFXI_FPS");

	if (show && show[0] == '0')
		g_fxs.fps = 0.0f;
	if (!g_sync_pipelines)
		prewarm_shaders();
	g_vsync = vsync;
	if (window) {
		g_window = (SDL_Window *)window;
		make_swap_chain(g_window);
	}
	return 1;
}

#if defined(GFX_MULTI)
/* gfx_select.c's way in (gfx_select.h) */
const struct gfx_backend gfx_backend_d3d11 = {
	.info = { "d3d11", "Direct3D 11" },
	.profiling = &gfx_profiling,
	.window_flags = gfx_window_flags,
	.init = gfx_init,
	.resize = gfx_resize,
	.buf_create = gfx_buf_create,
	.buf_destroy = gfx_buf_destroy,
	.buf_upload = gfx_buf_upload,
	.tex_create = gfx_tex_create,
	.tex_destroy = gfx_tex_destroy,
	.tex_upload = gfx_tex_upload,
	.tex_upload_rect = gfx_tex_upload_rect,
	.tex_read = gfx_tex_read,
	.tex_read_async = gfx_tex_read_async,
	.copy = gfx_copy,
	.set_targets = gfx_set_targets,
	.clear = gfx_clear,
	.draw = gfx_draw,
	.scene_done = gfx_scene_done,
	.trace_dump = gfx_trace_dump,
	.set_focus = gfx_set_focus,
	.set_moghouse = gfx_set_moghouse,
	.sun_shadows_shown = gfx_sun_shadows_shown,
	.sun_prime = gfx_sun_prime,
	.world_supported = gfx_world_supported,
	.sdf_supported = gfx_sdf_supported,
	.world_draw = gfx_world_draw,
	.world_time = gfx_world_time,
	.chars_draw = gfx_chars_draw,
	.chars_env = gfx_chars_env,
	.lamps = gfx_lamps,
	.set_fixed_light = gfx_set_fixed_light,
	.set_weather = gfx_set_weather,
	.shadow_begin = gfx_shadow_begin,
	.gi_zone = gfx_gi_zone,
	.gi_frame = gfx_gi_frame,
	.rt_supported = gfx_rt_supported,
	.present = gfx_present,
	.finish = gfx_finish,
	.set_sync_pipelines = gfx_set_sync_pipelines,
	.failures = gfx_failures,
	.now_ns = gfx_now_ns,
	.prof_front = gfx_prof_front,
	.prof_skip = gfx_prof_skip,
	.prof_shim = gfx_prof_shim,
};
#endif
