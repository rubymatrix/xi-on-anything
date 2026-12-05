/*
 * The graphics back end under the D3D8 front end (d3d8.c): Metal on macOS
 * (gfx_metal.m), nothing elsewhere yet (gfx_null.c).
 *
 * d3d8.c keeps every D3D8 semantic (objects, state, state blocks, what a lock
 * returns). It hands this layer resolved work: textures to create and fill,
 * render targets, clears and draw packets. A draw packet is the fixed-function
 * (or shader) state reduced to keys that select the generated shaders and
 * pipeline (GfxVsKey, GfxFsKey, GfxPipeKey), the values those shaders read
 * (GfxU), and the vertex and index bytes the draw touches.
 *
 * Formats are D3DFORMAT values; the back end maps them. Matrices are D3D's: row
 * vectors, row-major storage, v * M.
 */
#pragma once

#include <stdint.h>

typedef struct GfxTex GfxTex;
typedef struct GfxBuf GfxBuf;

enum {
	GFX_TEX_2D,
	GFX_TEX_CUBE,
};

enum {
	GFX_USE_SAMPLE,
	GFX_USE_RT, /* a render target that can also be sampled */
	GFX_USE_DEPTH, /* a depth-stencil surface */
};

/* D3DPRIMITIVETYPE */
enum {
	GFX_POINTLIST = 1,
	GFX_LINELIST,
	GFX_LINESTRIP,
	GFX_TRIANGLELIST,
	GFX_TRIANGLESTRIP,
	GFX_TRIANGLEFAN,
};

/* vertex element types: D3DVSDT */
enum {
	GFX_FLOAT1,
	GFX_FLOAT2,
	GFX_FLOAT3,
	GFX_FLOAT4,
	GFX_D3DCOLOR,
	GFX_UBYTE4,
	GFX_SHORT2,
	GFX_SHORT4,
};

/* the fixed-function input registers (D3DVSDE), also the v# of a vertex shader */
enum {
	GFX_R_POSITION,
	GFX_R_BLENDWEIGHT,
	GFX_R_BLENDINDICES,
	GFX_R_NORMAL,
	GFX_R_PSIZE,
	GFX_R_DIFFUSE,
	GFX_R_SPECULAR,
	GFX_R_TEXCOORD0, /* .. 14 */
	GFX_R_POSITION2 = 15,
	GFX_R_NORMAL2,
	GFX_NREGS,
};

#define GFX_NSTREAMS 4
#define GFX_NLIGHTS 8
#define GFX_NVSC 96
#define GFX_NPSC 8

typedef struct GfxElem {
	uint8_t used, stream, type, pad;
} GfxElem;

/* What selects a vertex function. Zeroed, then filled: the bytes are hashed and compared. */
typedef struct GfxVsKey {
	uint32_t prog; /* 0: fixed function; else a vertex shader (GfxDraw.vs_tokens), this is its hash */
	GfxElem el[GFX_NREGS];
	uint8_t rhw; /* XYZRHW positions: already transformed */
	uint8_t lighting, normalize, localviewer, specular;
	uint8_t src_diffuse, src_specular, src_ambient,
		src_emissive; /* D3DMCS: 0 material, 1 color1, 2 color2 */
	uint8_t nlights,
		light_type[GFX_NLIGHTS]; /* D3DLIGHTTYPE of each enabled light */
	uint8_t fog_vertex; /* D3DFOGMODE computed per vertex (FOGVERTEXMODE with no table fog), 0 none */
	uint8_t range_fog;
	uint8_t ntex; /* texture coordinate outputs */
	uint8_t tci[8]; /* D3DTSS_TEXCOORDINDEX: index | generation mode << 4 */
	uint8_t ttf[8]; /* D3DTSS_TEXTURETRANSFORMFLAGS: count | 0x80 projected */
	uint8_t flat;
	uint8_t pixel; /* the lighting per pixel rather than per vertex (the back end sets it: the
                         * scene effects' light setting); the vertex function passes the normal on */
	uint8_t shadow; /* drawn again from the sun (the back end's shadow map): the position the
                         * function makes goes through the matrix in buffer 5; 2: captured for ray
                         * tracing, that point streamed out in view space (the back ends' rt_capture) */
	uint8_t water; /* the back end's water (GfxFsKey.water): the view-space position is passed on */
} GfxVsKey;

typedef struct GfxStage {
	uint8_t cop, ca1, ca2, ca0, aop, aa1, aa2, aa0, result;
	/*
	 * 0 none bound, 1 2D, 2 cube, 3 2D distance-field glyphs
	 * (gfx_sdf_supported), 4 the same premultiplied
	 */
	uint8_t tex;
	uint8_t projected; /* divide the coordinates by their last component */
	uint8_t ncoord; /* components the vertex function writes for this stage: 2, 3 or 4 */
} GfxStage;

typedef struct GfxFsKey {
	uint32_t prog; /* 0: the texture stages; else a pixel shader (GfxDraw.ps_tokens), this is its hash */
	GfxStage st[8];
	uint8_t nstages;
	uint8_t alpha_func; /* D3DCMPFUNC, 0 or 8 when the test is off */
	uint8_t fog; /* D3DFOGMODE: pixel (table) fog; 4 = the vertex function's fog factor */
	uint8_t specular_add;
	uint8_t flat;
	uint8_t water; /* the back end's water (GfxDraw.water, the scene effects' water setting): 1 drawn
                    * over the scene behind it (an alpha-blended draw), 2 only its edges softened */
	uint8_t pad[2];
} GfxFsKey;

/* The render pipeline beyond the functions: blending and the color write mask. */
typedef struct GfxPipeKey {
	uint8_t blend, src, dst, op; /* D3DBLEND, D3DBLENDOP */
	uint8_t write_mask; /* D3DCOLORWRITEENABLE */
	uint8_t pad[3];
} GfxPipeKey;

typedef struct GfxDepthKey {
	uint8_t zenable, zwrite, zfunc, stencil;
	uint8_t sfail, szfail, spass, sfunc;
	uint8_t sread, swrite, pad[2];
} GfxDepthKey;

typedef struct GfxLight {
	float diffuse[4], specular[4], ambient[4];
	float pos[4]; /* camera space; w = range */
	float dir[4]; /* camera space, toward the light for directional lights; w = falloff */
	float att[4]; /* attenuation 0, 1, 2 */
	float spot[4]; /* cos(theta / 2), cos(phi / 2) */
} GfxLight;

enum {
	GFX_UV_TEXM,
	GFX_UV_VSC,
	GFX_UV_PSC,
	GFX_NUV
}; /* GfxDraw.u_ver's blocks of GfxU */

/* The values the generated functions read: one buffer for both stages. Layout is mirrored in
 * gfx_msl.c's MSL struct; keep them together. */
typedef struct GfxU {
	float wvp[16], wv[16], wvit[16];
	float texm[8][16];
	float mat_d[4], mat_a[4], mat_s[4], mat_e[4];
	float params[4]; /* material power, alpha ref (0..255), fog start, fog end */
	float ambient[4]; /* D3DRS_AMBIENT */
	float tfactor[4];
	float fogcolor[4];
	float params2[4]; /* fog density */
	float vp[4]; /* viewport x, y, width, height: the XYZRHW mapping */
	int32_t vofs, pad0[3];
	int32_t stride[GFX_NSTREAMS];
	int32_t offset[20]; /* per input register */
	GfxLight light[GFX_NLIGHTS];
	float vsc[GFX_NVSC][4];
	float psc[GFX_NPSC][4];
} GfxU;

typedef struct GfxSampler {
	uint8_t addr_u, addr_v, addr_w; /* D3DTEXTUREADDRESS */
	uint8_t mag, min, mip; /* D3DTEXTUREFILTERTYPE */
	uint8_t max_aniso, max_level;
	uint8_t lod_cap,
		pad[3]; /* 0, or the coarsest mip sampled + 1 (texture packs: glyph sheets whose
                              * small mips blend neighbouring glyphs into each one's edges) */
	uint32_t border;
} GfxSampler;

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * Draws whose vertices are the host's own arrays (the Wii's GX back end only;
 * NULL in every other packet). The packet's state is the game's as ever.
 */
enum {
	GFX_ZONE_WORDS = 9 /* a zone vertex: x y z nx ny nz rgba u v */
};

/*
 * A character mesh skinned by GX's matrix palette instead of the CPU. pos and
 * nrm are the bind columns. The back end asks the owner for each segment's
 * display list in a shape (0 lit, 1 unlit with texture coordinates, 2
 * position only), for the palette blocks of the draw's position and normal
 * matrices, and for CPU-skinned arrays of both halves when the palette cannot
 * draw a group. Lists and blocks are 32-byte aligned and written back.
 */
struct GfxNative;
struct GfxPalStats {
	uint64_t groups, halves, calls, refs;
	uint64_t fell[8]; /* groups left to the CPU path, by GFX_PAL_FELL_* */
	uint64_t nothing, skin_failed;
};

enum {
	GFX_PAL_FELL_POINT = 0, /* a point light */
	GFX_PAL_FELL_DECL, /* no declaration */
	GFX_PAL_FELL_ORDER, /* a blended group drawn op by op */
	GFX_PAL_FELL_BEGIN, /* the device refused the draw */
	GFX_PAL_FELL_LIST, /* no list in that shape */
	GFX_PAL_FELL_BLOCK, /* no palette block */
	GFX_PAL_FELL_CALL, /* the list call refused */
	GFX_PAL_FELL_COUNT
};

struct GfxPalSkin {
	const uint32_t *pos; /* 12-byte rows */
	const uint32_t *nrm;
	void *owner;
	const void *(*list)(void *owner, uint32_t seg, uint32_t shape,
			    uint32_t *bytes, uint32_t *prims, uint32_t *refs);
	int (*blocks)(void *owner, const float P[12], const float N[9], int lit,
		      const float *out[2]);
	int (*skin)(void *owner, struct GfxNative *h0, struct GfxNative *h1);
	struct GfxPalStats *st;
};

/* One mesh of an actor's ground shadow. */
struct GfxShadowRec {
	float world[16], wv[16];
	uint32_t cull, first, tris;
};

/* One primitive of a group: idx[first .. first + count), D3DPT 4 or 5. */
struct GfxNativeOp {
	uint32_t prim, first, count, lo, hi;
};

/*
 * The packet's indices index these arrays, not its streams. Arrays are three
 * floats a vertex (two for tex), 32-byte aligned. *committed is 0 until the
 * back end writes pos and nrm back from the CPU cache.
 */
struct GfxNative {
	const uint32_t *pos;
	const uint32_t *nrm;
	const uint32_t *tex;
	uint32_t nverts;
	const float *box; /* lo[3], hi[3] */
	void **list; /* where the back end keeps this draw's display list */
	uint8_t *committed;
	/*
	 * zone 1: a static zone vertex buffer (FVF 0x152, 36 bytes a vertex)
	 * the back end records once as a display list per layout. The
	 * callbacks ask the owner whether the frame's budget allows a
	 * recording, for the vertices as GFX_ZONE_WORDS host words, to give
	 * up on lists, and report bytes held. crange is colour 0's least and
	 * most r, g, b (0..1).
	 */
	uint8_t zone;
	const float *crange;
	int (*can_record)(void *owner);
	const uint32_t *(*words)(void *owner, uint32_t list_bytes);
	void (*never)(void *owner);
	void (*held)(void *owner, int32_t bytes);
	/* normals and colour 0 as four words each; make: build them now */
	const uint32_t *(*vtx)(void *owner, uint32_t *n, int make);
	uint32_t vtx_key; /* a hash of the vertices; the device caches by it */
	void *owner;
	/*
	 * A group: nops primitives of the host's own indices, each drawn from
	 * these arrays and then from half's (a mirrored copy), or op by op
	 * from both when interleave is set (a blended draw keeps the game's
	 * order). nops 0: the packet's own indices.
	 */
	uint32_t nops;
	const struct GfxNativeOp *ops;
	const uint32_t *idx;
	const struct GfxNative *half;
	uint8_t interleave;
	/* the group's state is new: the back end may send all of it */
	uint8_t resend;
	/*
	 * shadow 1: an actor's ground shadow as one packet of nsrec records
	 * over sverts (six GX words a vertex: x y z rgba u v). result[0] is
	 * set to 1 when drawn; otherwise the caller draws each record.
	 * result[1] the device's begin refusal + 1, [2] draws begun again,
	 * [3] records dropped.
	 */
	uint8_t shadow;
	const struct GfxShadowRec *srec;
	uint32_t nsrec;
	const uint32_t *sverts;
	uint32_t *result;
	/* a group skinned by GX's matrix palette, and its segment */
	const struct GfxPalSkin *pal;
	uint32_t pal_seg;
};

/* What the game is drawing, from its stack (GfxDraw.kind). */
enum {
	GFX_KIND_NONE = 0,
	GFX_KIND_ZONE,
	GFX_KIND_NAMES,
	GFX_KIND_EFFECTS,
	GFX_KIND_SKY,
	GFX_KIND_UI
};

#endif
typedef struct GfxDraw {
	GfxVsKey vs;
	GfxFsKey fs;
	GfxPipeKey pipe;
	GfxDepthKey depth;
	const uint32_t *vs_tokens; /* the shader behind vs.prog / fs.prog */
	const uint32_t *ps_tokens;
	uint32_t vs_token_count,
		ps_token_count; /* their lengths in words, END included; 0 unknown (the
                                              * render worker then draws directly) */
	/* the version of what u's texture matrices, vertex and pixel shader constants hold (GFX_UV_*): d3d8.c gives
     * each content of them a number of its own, 0 for one not known; the queue then compares and copies a block
     * only when its version isn't the one the render thread already has */
	uint32_t u_ver[GFX_NUV];
	/*
	 * Monotonic generations from the D3D8 front end (0 when unversioned).
	 * u_gen bumps on any GfxU change; pipe_gen bumps on vs, fs, or pipe.
	 */
	uint64_t u_gen;
	uint64_t pipe_gen;
	GfxU u;
	GfxTex *tex[8];
	GfxSampler samp[8];
	uint8_t cull; /* D3DCULL */
	uint8_t caster; /* an opaque draw of the frame's 3D scene: it casts the sun's shadow */
	uint8_t water; /* a draw of the game's water: its vertices came from a water model (d3d8.c) */
	uint8_t fill; /* D3DFILLMODE */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	/*
	 * Drawn inside a character mesh (d3d8_chars_scope): the back end may
	 * send its whole state. 2: a group to be sent whole.
	 */
	uint8_t chars;
	uint8_t kind; /* GFX_KIND_*, with FFXI_GX_DRAWKINDS; 0 not known */
#endif
	int32_t zbias; /* D3DRS_ZBIAS */
	uint32_t stencil_ref;
	uint32_t vp[6]; /* D3DVIEWPORT8 (MinZ, MaxZ as float bits) */
	int32_t scissor
		[4]; /* x, y, width, height in the target's pixels; width 0: none (the addon
                         * overlay's clip rectangles; D3D8 itself has no scissor) */
	/* vertices: stream s holds vertex (first + i) at data[s] + i * stride - copied per draw - or,
     * for a static buffer, at buf_off[s] + i * stride in buf[s] */
	const void *data[GFX_NSTREAMS];
	GfxBuf *buf[GFX_NSTREAMS];
	uint32_t buf_off[GFX_NSTREAMS];
	uint32_t size[GFX_NSTREAMS];
	/* the primitive: indices (16 or 32 bit) or vertices from vertex_start */
	uint32_t prim, count; /* D3D primitive type and primitive count */
	const void *indices;
	uint32_t index_size;
	GfxBuf *ibuf; /* the indices are also in this static buffer, at ibuf_off (4-byte aligned) */
	uint32_t ibuf_off;
	uint32_t vertex_start;
	uint64_t site; /* the game's return addresses, the innermost two (FFXI_GPU_TIMES only; 0 otherwise) */
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
	/*
	 * D3DTS_PROJECTION as the game set it. The GX back end gives its
	 * device the transforms apart (u.wvp has it multiplied in).
	 */
	float proj[16];
	const struct GfxNative *native; /* the host's arrays; NULL: streams */
#endif
} GfxDraw;

/* The SDL_WindowFlags a window the back end draws into must be created with (SDL_WINDOW_VULKAN for
 * Vulkan; SDL_WINDOW_HIGH_PIXEL_DENSITY for Metal on iOS, drawn at the screen's pixels; 0 for the
 * others). */
uint64_t gfx_window_flags(void);
/* Brings the device up on an SDL window. 0 on failure (nothing is drawn, nothing fails). */
int gfx_init(void *sdl_window, int vsync);
/* A window of this many pixels: the back buffer's new size after Reset. */
void gfx_resize(uint32_t w, uint32_t h);

/* A vertex or index buffer the game fills once and draws many times: kept on the GPU, uploaded
 * whole when it changes (into a fresh buffer when the GPU may still read the old contents). */
GfxBuf *gfx_buf_create(uint32_t size);
void gfx_buf_destroy(GfxBuf *b);
/*
 * data stays readable until the next upload or the destroy, holding what was
 * uploaded or newer. A back end may read it again on the CPU (Direct3D 12's sun
 * shadows). d3d8.c passes the buffer's own memory.
 */
void gfx_buf_upload(GfxBuf *b, const void *data, uint32_t size);

GfxTex *gfx_tex_create(int type, uint32_t d3dfmt, uint32_t w, uint32_t h,
		       uint32_t levels, int use);
void gfx_tex_destroy(GfxTex *t);
/* A whole level from D3D's layout (pitch bytes per row, or per block row for DXT). */
void gfx_tex_upload(GfxTex *t, uint32_t face, uint32_t level, const void *src,
		    uint32_t pitch);
/* A rectangle of a level (4x4 aligned for DXT); src points at its first texel. */
void gfx_tex_upload_rect(GfxTex *t, uint32_t face, uint32_t level, uint32_t x,
			 uint32_t y, uint32_t w, uint32_t h, const void *src,
			 uint32_t pitch);
/* A whole level back into D3D's layout (waits for the GPU). */
void gfx_tex_read(GfxTex *t, uint32_t face, uint32_t level, void *dst,
		  uint32_t pitch);
/* The same without waiting: the newest copy of the level the GPU has finished (1-3 frames old),
 * and a new copy queued behind this frame's work. Only the first read of a level waits. For
 * read-only locks the game polls every frame (FFXI's occlusion probe). */
void gfx_tex_read_async(GfxTex *t, uint32_t face, uint32_t level, void *dst,
			uint32_t pitch);
#if defined(FFXI_ANDROID_VULKAN)
/* gfx_tex_read_async with a history per key (one object's lifetime, chosen by the caller): the newest
 * finished copy from an earlier frame at most max_age frames old, or the current pixels when there is
 * none, and a new copy queued. Key 0, max_age 0, a second read of a key in one frame, and a read with
 * no room for its history read the current pixels, as gfx_tex_read. */
void gfx_tex_read_async_keyed(GfxTex *t, uint32_t face, uint32_t level,
			      void *dst, uint32_t pitch, uint64_t key,
			      uint32_t max_age);
/* Counts one occlusion-probe read in the frame statistics: whether its key was known, and whether
 * asynchronous reads were on. */
void gfx_android_probe_read(int known_key, int async_enabled);
#endif
/* A rectangle between textures of one format. */
void gfx_copy(GfxTex *src, uint32_t sface, uint32_t slevel, uint32_t sx,
	      uint32_t sy, uint32_t w, uint32_t h, GfxTex *dst, uint32_t dface,
	      uint32_t dlevel, uint32_t dx, uint32_t dy);

/* The render target (a level of a texture, or a cube face) and depth-stencil surface draws go to. */
void gfx_set_targets(GfxTex *color, uint32_t face, uint32_t level,
		     GfxTex *depth);
/* Clear(Count, pRects, Flags, Color, Z, Stencil) within the viewport (D3DVIEWPORT8). */
void gfx_clear(uint32_t nrects, const int32_t *rects, uint32_t flags,
	       uint32_t color, float z, uint32_t stencil, const uint32_t vp[6]);
void gfx_draw(const GfxDraw *d);
/* The camera and light of a frame's 3D scene, as the scene effects need them. */
typedef struct GfxScene {
	float proj[16]; /* D3DTS_PROJECTION: a perspective one */
	float view[16]; /* D3DTS_VIEW */
	float sun_dir[4]; /* camera space, toward the light; w = 1 when the scene had a directional light */
	float sun_color[4]; /* its diffuse color */
	float ambient[4]; /* D3DRS_AMBIENT */
	float fogcolor[4];
	float fog[4]; /* fog start, end; z = 1 when fog was on */
	uint32_t vp[6]; /* the viewport the 3D draws used (D3DVIEWPORT8) */
	/*
	 * 1 until the sun moves with the clock here (d3d8.c sun_sky): a zone's
	 * fixed light, its shadows scaled like a Mog House's. Eases to 0 once
	 * it moves.
	 */
	float indoors;
} GfxScene;

/*
 * The frame's 3D scene is finished in color (a render target's first level,
 * drawn with depth testing), before anything samples it or draws the interface
 * over it. The back end's scene effects (ambient occlusion from its depth,
 * color grading) run on it in place (FFXI_FX=1). Back ends without them do
 * nothing.
 */
void gfx_scene_done(GfxTex *color, const GfxScene *s);
/* One scene-effect setting by its key in the settings file (fx, ao, fog, bloom, rays, ...). */
void gfx_fx_set(const char *key, float v);
/*
 * Its current value (the settings file reloads while the game runs); 0 for an
 * unknown key.
 */
float gfx_fx_get(const char *key);
/* World pixels across over window pixels (render_scale, 0.33 to 2). */
float gfx_render_scale(void);
/* A back end's own default for key, unless the environment or fx file has it */
void gfx_fx_default(const char *key, float v);
/* The scene effects' last frames (what the shadows were drawn from), one line each, to a file. */
void gfx_trace_dump(const char *path);
/* The local player's place in the world (world units, as the game's entity holds it), for effects
 * that centre on the character: the sun's near shadow map. NULL when there is none (the lobby, a
 * zone change). */
void gfx_set_focus(const float *pos);
/* Whether the player is in a Mog House, where the sun's shadows are scaled by the moghouse setting
 * (0 by default: none - the room's ceiling would shade all of it). */
void gfx_set_moghouse(int in);
/*
 * Whether the sun's shadows were drawn, at least a quarter as dark as at full
 * day, within the last 30 frames. Only then do the game's own character shadows
 * stand aside (d3d8.c game_shadow_hidden).
 */
int gfx_sun_shadows_shown(void);
int gfx_sun_shadows_on(
	void); /* the setting: effects, sun > 0, characters cast (gfx_fx.c) */
/*
 * Characters' sun shadows can't be seen: the scene renderer skips them in this
 * zone (no light direction, or the zone's fixed light), or the light is near
 * the horizon (host/scene.c sun_unseen). gfx_sun_shadows_on is then 0, so the
 * game's own character shadows come back.
 */
void gfx_set_sun_shadows_unseen(int unseen);
/*
 * Whether the sun's shadows want the zone around the camera drawn this frame,
 * including out of view (the map renderer's culling set aside: host64's
 * cull_test). Gives the radius in world units and the center, or 0 for the
 * game's own culling. Set a frame or two after the kept casters are released (a
 * zone-in) and as the camera moves on, so what stands behind it casts.
 */
float gfx_sun_prime(float *center);

/*
 * The scene renderer (host/scene.c, the scene setting) draws the zone from the
 * game's own data instead of its D3D8 draws. It draws into the current targets
 * (the game's world target and depth) with the game's lighting equation: 2 x
 * texture x vertex colour x (ambient + sun + points), table fog. Per vertex in
 * mode 1 (as the game's fixed function lights it), per pixel in mode 2.
 * Positions, normals and directions are in world space. Matrices are D3D's (row
 * vectors, row-major).
 */
enum {
	GFX_WORLD_BLEND =
		1, /* alpha blended (SRCALPHA, INVSRCALPHA), no depth write */
	GFX_WORLD_TWOSIDED = 2, /* no culling */
	GFX_WORLD_MIRRORED =
		4, /* placed mirrored: the other faces culled (D3D's CULL_CW) */
	GFX_WORLD_ATEST =
		8, /* alpha test, GREATER the frame's alpha reference */
	GFX_WORLD_CLAMP = 16, /* texture addressing clamped (else wrapped) */
	GFX_WORLD_NORMALIZE =
		32 /* the instance's normals renormalised after the transform (NORMALIZENORMALS) */
};
#define GFX_WORLD_LIGHTS 4
typedef struct GfxWorldLight {
	float pos[4]; /* world; w = range */
	float diffuse[4];
	float ambient[4];
	float att[4]; /* attenuation 0, 1, 2 */
} GfxWorldLight;
typedef struct GfxWorldInst {
	float wvp[16]; /* world x view x projection, multiplied as d3d8.c does for the game's draws */
	float world[16];
	float world_inv[16];
	float sun_dir[4]; /* toward the light; w = 1 when there is one */
	float sun_col[4];
	float sun2_dir[4]; /* a second directional, w = 1 when there is one */
	float sun2_col[4];
	float ambient[4]; /* D3DRS_AMBIENT */
	float fog[4]; /* start, end, on */
	float fog_col[4];
	int32_t light[GFX_WORLD_LIGHTS]; /* into GfxWorldFrame.light; -1 none */
} GfxWorldInst;
typedef struct GfxWorldItem {
	GfxBuf *vb; /* 36-byte vertices: position, normal, D3DCOLOR, uv (FVF 0x152) */
	GfxTex *tex;
	uint32_t first, count,
		prim; /* first vertex, primitive count, GFX_TRIANGLELIST or GFX_TRIANGLESTRIP */
	uint32_t inst; /* into GfxWorldFrame.inst */
	uint32_t flags; /* GFX_WORLD_* */
	GfxSampler samp; /* as the game set stage 0 (its addressing from flags) */
} GfxWorldItem;
typedef struct GfxWorldFrame {
	float view[16], proj[16];
	uint32_t vp[6]; /* D3DVIEWPORT8 */
	float pixel[2]; /* 1 / the viewport's width and height in the game's pixels: D3D's pixel centres (the
                            * generated functions' position fixup, gfx_msl.c) */
	uint32_t mode; /* 1 per vertex, 2 per pixel */
	float alpha_ref; /* 0..255 */
	int32_t zbias_opaque, zbias_blend;
	const GfxWorldInst *inst;
	uint32_t ninst;
	const GfxWorldItem *
		item; /* drawn in order: the caller puts the opaque ones first */
	uint32_t nitem;
	const GfxWorldLight *light;
	uint32_t nlight;
} GfxWorldFrame;
/* Whether this back end has the scene renderer (asked once, before the game's draws are dropped). */
int gfx_world_supported(void);
/*
 * Whether its fixed-function shader draws GfxStage.tex 3 and 4: a texture
 * pack's distance-field glyphs.
 */
int gfx_sdf_supported(void);
/* Draws one batch into the current targets; 0 when it drew nothing (no target). */
int gfx_world_draw(const GfxWorldFrame *f);
/*
 * Characters (scene renderer, host/scene.c). Skinned on the GPU from the game's
 * bone palettes and its meshes' bone-space vertices (Os2). Lit with the game's
 * fixed function per vertex (per-actor directional lights, ambient and
 * material). Then its two texture stages: 2 x texture x light, then 2 x that x
 * the texture factor. Alpha is 4 x 2 x texture alpha x factor alpha twice,
 * alpha tested GREATER the reference. No culling, table fog.
 */
typedef struct GfxCharVertex {
	float a[4],
		b[4]; /* position x, y, z, weight for the first and second bone (the weight pre-applied) */
	float na[4], nb[4]; /* normal, likewise */
	uint32_t bones; /* first bone, second, first's mirror bone, second's mirror bone: a byte each */
	uint32_t mirror; /* the mirror's axis for each (0 none, 1 x, 2 y, 3 z): bits 0-1 and 2-3 */
} GfxCharVertex;
typedef struct GfxCharLight {
	float pos[4]; /* point lights: world, w = range */
	float dir[4]; /* toward the light (directional); w = 1 directional, 2 point, 0 off */
	float diffuse[4];
	float ambient[4];
	float att[4];
} GfxCharLight;
typedef struct GfxCharState /* per mesh and material */
{
	float wvp[16]; /* (the game's WORLD, identity but in its cached-skin frames) x view x projection */
	float world[16];
	GfxCharLight light[4];
	float ambient[4]; /* D3DRS_AMBIENT */
	float mat_diffuse[4], mat_ambient[4], mat_emissive[4];
	float tfactor[4]; /* D3DRS_TEXTUREFACTOR */
	float fog[4]; /* start, end, on */
	float fog_col[4];
} GfxCharState;
typedef struct GfxCharItem {
	GfxBuf *vb; /* GfxCharVertex, the order of the game's skinned buffers */
	GfxBuf *uv; /* float2 per vertex (the game's own buffer) */
	GfxBuf *ib; /* the game's index buffer */
	uint32_t index_size;
	uint32_t first, count,
		prim; /* first index, primitive count, GFX_TRIANGLELIST or GFX_TRIANGLESTRIP */
	uint32_t palette; /* first bone in GfxCharFrame.palette */
	uint32_t state; /* into GfxCharFrame.state */
	uint32_t mirror; /* the mirrored copy: mirror bones and axes */
	GfxTex *tex;
	GfxSampler samp;
	uint32_t env; /* the environment-mapped layer (gfx_chars_env): 1 + its GfxCharFrame.env, 0 none */
	GfxTex *env_tex; /* ... stage 1's texture (2D or cube) */
	GfxSampler env_samp;
} GfxCharItem;
/* An environment-mapped material's stage 1, as the game sets it: the camera-space normal (kind 1) or reflection
 * vector (kind 2) through D3DTS_TEXTURE1 (three coordinates), MODULATEALPHA_ADDCOLOR over stage 0 (the colour plus
 * its alpha times the texture's), the alphas added; the texture factor is the state's (no MODULATE2X by it here) */
typedef struct GfxCharEnv {
	float wv[16]; /* world x view (D3D row-major) */
	float tex[16]; /* D3DTS_TEXTURE1 */
	float kind[4]; /* 1 normal, 2 reflection */
} GfxCharEnv;
typedef struct GfxCharFrame {
	uint32_t vp[6];
	float pixel[2];
	float alpha_ref; /* 0..255 */
	const float *palette; /* 16 floats a bone (D3D row-major, world space) */
	uint32_t nbones;
	const GfxCharState *state;
	uint32_t nstate;
	const GfxCharItem *item;
	uint32_t nitem;
	const GfxCharEnv *
		env; /* items' env - 1 (an index past nenv: the item drawn without it) */
	uint32_t nenv;
	uint32_t mask; /* flat 0x80ffffff, no depth: an actor's shadow picture (gfx_deko3d.c alone) */
} GfxCharFrame;
/* Draws a batch of characters into the current targets; 0 when it drew nothing. */
int gfx_chars_draw(const GfxCharFrame *f);
/* 1 when gfx_chars_draw draws the items' environment-mapped layer (GfxCharItem.env); 0 and the game draws those. */
int gfx_chars_env(void);
/* The lamps lit this frame (the light pool's point lights, world space), for the clustered lamps (scene_lamps): set
 * once a frame before its batches; n 0 none. */
void gfx_lamps(const GfxWorldLight *l, uint32_t n);
/*
 * Whether the zone's light is fixed (its weather record says no sky: a dungeon
 * or a room). Set by the scene renderer each batch, for the modern fog's indoor
 * dust.
 */
void gfx_set_fixed_light(int fixed);
/* The zone's weather as the server last sent it (0x00A, 0x057: 0 none, 3 fog, 6 rain, 10 wind, 11 gales, ...; -1 not
 * known), for the modern fog's ground mist and its drift. */
void gfx_set_weather(int weather);

/* While the GPU's passes are timed: the draws from here on are a timed pass of their own, 1 as the scene renderer's
 * zone (GFX_PASS_WORLD), 2 its characters (GFX_PASS_CHARS); 0 that pass ends here (the game's own draws, timed for
 * comparison). */
void gfx_world_time(int pass);

/* The scene renderer's sun and moon shadows (host/scene.c, the scene_shadows setting): stabilised cascades, each a
 * square of the same size round a centre that moves only in whole texels and only when the camera has gone a margin
 * from it, in a light space that turns only in the light's steps. The zone's layer is kept from frame to frame and
 * drawn again a cascade at a time (redraw); the characters' layer is drawn every frame from the batch's characters,
 * into the first nchar cascades. gfx_world_draw and gfx_chars_draw then shade the directional light that points
 * along dir (the sun's or the moon's term, nothing else) with it, until the next gfx_shadow_begin. */
#define GFX_SHADOW_CASCADES 4
typedef struct GfxShadowCascade {
	float lmat[16]; /* world -> map: x, y -1..1 across it, z 0 (toward the light) .. 1 (D3D row vectors) */
	float radius; /* the camera's distance it serves (the next one's beyond) */
	float texel; /* world units a texel */
	float depth; /* world units over z 0..1 */
	uint32_t valid; /* drawn at least once */
	float sdir[4]; /* the light it was drawn from; w 0: the frame's sdir */
} GfxShadowCascade;
typedef struct GfxShadowFrame {
	uint32_t size; /* texels across each map */
	uint32_t ncascades,
		nchar; /* cascades in use; how many of the first take the characters */
	float dir[4]; /* toward the light, world; w = 1 when shadows are on this frame */
	float sdir[4]; /* the light the maps are drawn from, world */
	float cam[4]; /* the camera, world (the cascades are chosen by the distance from it) */
	float strength; /* 0..1: how much of the light the shadow takes */
	float soft; /* the penumbra's width, times the day's (1; the moon's wider) */
	float soft_tan; /* contact-hardening soft shadows: tan of the light's angular radius (0: off, the fixed filter) */
	GfxShadowCascade c[GFX_SHADOW_CASCADES];
	int32_t redraw; /* the zone's layer of this cascade drawn again from the items below; -1 none */
	/*
	 * With gfx_shadow_multi: every cascade drawn again (redraw is the
	 * lowest), each from its own run of the items, item_at[c] on for
	 * item_n[c]. 0 or one bit: redraw alone, from all the items.
	 */
	uint32_t redraw_mask;
	uint32_t item_at[GFX_SHADOW_CASCADES], item_n[GFX_SHADOW_CASCADES];
	const float
		*world; /* 16 floats an instance (the items' inst indexes it) */
	uint32_t nworld;
	const GfxWorldItem *
		item; /* GFX_WORLD_ATEST: alpha tested with tex; GFX_WORLD_BLEND ones are not given */
	uint32_t nitem;
	const GfxCharFrame *chars; /* this batch's characters, NULL none */
} GfxShadowFrame;
/* Before the batch's gfx_world_draw: the shadows' layers drawn as the frame says; f NULL or dir.w 0 ends them. */
void gfx_shadow_begin(const GfxShadowFrame *f);
/*
 * The back end draws several cascades in one gfx_shadow_begin (redraw_mask).
 * Set by it at start.
 */
extern int gfx_shadow_multi;

/*
 * FFXI_FRAME_DUMP (Metal): one frame in gfx_dump_every is dumped (0 off).
 * Frames written and dropped (the writers fell behind) so far.
 * gfx_dump_flush waits up to ms for the queue to empty; NULL when off.
 */
extern int gfx_dump_every;
extern uint64_t gfx_dump_written, gfx_dump_dropped;
extern void (*gfx_dump_flush)(int ms);

/* The scene renderer's bounce light (host/scene.c, the scene_gi setting; gfx_gi_metal.inc): a grid of light probes
 * round the camera, traced against the zone's static geometry. gfx_gi_zone gives the zone once it is loaded (NULL
 * drops it): every static instance's world matrix and its inverse (D3D row-major, 16 floats each) and the submeshes to
 * trace (GfxWorldItem, opaque ones, tex for their colour). gfx_gi_frame, before each batch's gfx_world_draw, traces a
 * share of the probes (once a frame) and has the batch's zone and characters lit by them; NULL or strength 0 ends it. */
typedef struct GfxGiZone {
	const float *world;
	const float *world_inv;
	uint32_t nworld;
	const GfxWorldItem *item;
	uint32_t nitem;
} GfxGiZone;
typedef struct GfxGiFrame {
	float cam[4]; /* world */
	float sun_dir[4],
		sun_col[4]; /* toward the light, w = 1 when there is one (as GfxWorldInst) */
	float sun2_dir[4], sun2_col[4];
	float ambient[4];
	const GfxWorldLight *light; /* lamps lit this frame (light pool) */
	uint32_t nlight;
	float strength; /* how much of the bounce light the surfaces take */
	float sky; /* how far the share of the sky a probe sees darkens the ambient (0 not) */
	float bounce; /* the earlier bounces' weight in a ray's hit (0 one bounce) */
	float ambient_bounce; /* the ambient's weight at a ray's hit */
	float debug; /* 1 the bounce light alone, 2 the ambient's factor */
	uint32_t quality; /* 1 low, 2 high (both sampled per vertex), 3 high sampled per pixel in scene 2 */
} GfxGiFrame;
void gfx_gi_zone(const GfxGiZone *z);
void gfx_gi_frame(const GfxGiFrame *f);

/* Whether the scene effects can trace rays here (the rt setting: the GPU's ray queries, and on
 * Direct3D 12 the shaders built with dxc); the first call asks the device. */
int gfx_rt_supported(void);

/* The frame is done: the back buffer goes to the window. */
void gfx_present(GfxTex *backbuffer);
#if defined(__SWITCH__)
void gfx_nx_swap_interval(
	int n); /* gfx_gl.c: vblanks per frame, 1 or 2 (the render thread's) */
#endif
/* Metal and Android's C++ Vulkan (the screen's safe area, host/display_fit.c): the rectangle of the
 * drawable, in its pixels, the back buffer is presented into, the rest black; w 0 for all of it
 * (Android: the letterbox present_rect.h makes). */
void gfx_set_present_rect(int x, int y, int w, int h);
/* iOS's Metal (platforms/ios/ios_main.c) and Android's overlay (platforms/android/android_overlay.c): a picture (RGBA8,
 * w x h, copied) drawn behind the present rectangle, filling the drawable; NULL for none (black). */
void gfx_set_wallpaper(const uint8_t *rgba, int w, int h);
/* iOS's Metal and Android's overlay (host/touch.c): the touch controls drawn over every frame, in the
 * drawable's pixels; copied, so the caller's array may change after. n 0 for none. */
enum {
	GFX_TOUCH_BACK, /* round, a chevron pointing left */
	GFX_TOUCH_BUTTON, /* round, a symbol (sym) or a label */
	GFX_TOUCH_PILL, /* rounded, hw by hh, a label */
	GFX_TOUCH_RING, /* a stick's base */
	GFX_TOUCH_KNOB, /* a stick's knob */
};
enum {
	GFX_SYM_NONE,
	GFX_SYM_CROSS,
	GFX_SYM_CIRCLE,
	GFX_SYM_SQUARE,
	GFX_SYM_TRIANGLE, /* the face buttons */
	GFX_SYM_UP,
	GFX_SYM_DOWN,
	GFX_SYM_LEFT,
	GFX_SYM_RIGHT, /* the D-pad's */
	GFX_SYM_PAD, /* a gamepad: the controls' toggle */
	GFX_SYM_LOCK,
	GFX_SYM_UNLOCK, /* the layout locked, or being moved */
};
typedef struct GfxTouchShape {
	float x, y, hw,
		hh; /* the centre, and half the width and height (round: hw) */
	int kind, sym, pressed;
	float alpha; /* 0..1: the whole shape's */
	char label[8]; /* PILL and BUTTON without a symbol */
} GfxTouchShape;
#define GFX_TOUCH_MAX 24
void gfx_set_touch_shapes(const GfxTouchShape *shapes, int n);
/* Waits for the GPU (tests). */
void gfx_finish(void);
/* Tests: build each pipeline in place, before its first draw, and keep no pipeline cache file. */
void gfx_set_sync_pipelines(int on);
/* Shaders or pipelines that failed to build so far (tests). */
uint32_t gfx_failures(void);

/* Frame profile (FFXI_PROFILE=1): the front end adds the time it spends turning a D3D call into
 * back-end work; the back end logs the breakdown every two seconds from Present. */
extern int gfx_profiling;
/*
 * Present timing for frame traces (host/frametrace.c). While gfx_tracing is
 * set, each back end adds to these totals as it presents; the host takes the
 * difference each frame. A render thread may write while the game's thread
 * reads: a torn read costs one row its value. Times are durations, but for
 * shown_ns, which is on rt_monotonic_ns's clock.
 */
#define GFX_TRACE_RING 16
/*
 * One frame's GPU time, written by the back end when the frame finished
 * on the GPU, from another thread. seq is its serial + 1 once whole, 0
 * while it is written: read seq, the rest, then seq again.
 */
#define GFX_TRACE_GPU 4
#define GFX_TRACE_PASSES 40
struct gfx_trace_gpu {
	uint32_t seq;
	uint32_t untagged; /* passes with no timestamps */
	uint32_t dropped; /* timed passes past the sample buffer */
	uint64_t busy_ns; /* the frame's command buffers' GPU time, once */
	uint64_t overlap_ns; /* what a plain sum would have counted twice */
	uint64_t span_ns; /* from the first one's start to the last one's end */
	uint64_t own_ns; /* of busy_ns, buffers committed apart (shadows, GI) */
	uint64_t gap_ns; /* of busy_ns, the time inside no timed pass */
	float luma; /* the lit world's mean luminance before the veil, or NAN */
	uint64_t pass_ns[GFX_TRACE_PASSES]; /* by GFX_PASS_*, when timed */
	uint64_t sh_ns[GFX_SHADOW_CASCADES]; /* shadow zone, by cascade */
};
struct gfx_trace {
	uint64_t gpu_wait_ns; /* waiting for the GPU to free a frame */
	uint64_t acquire_ns; /* waiting for a window image (drawable) */
	uint32_t presented; /* window images asked for (bench: 0 offscreen) */
	uint64_t present_ns; /* submitting and presenting the frame */
	uint64_t queue_ns; /* the game's thread waiting for the render thread */
	/* frames the display showed, where the system says when */
	uint32_t shown;
	uint32_t vblank; /* the refresh count the last one went up at, or 0 */
	uint64_t shown_ns; /* when it went up */
	/* when the last few went up, frame n at n % GFX_TRACE_RING */
	uint64_t shown_at[GFX_TRACE_RING];
	/* textures the game made, and time spent making and filling them */
	uint32_t tex_made;
	uint64_t tex_ns;
	/*
	 * Set by the host while it traces: gfx_cpu_enter and gfx_cpu_leave
	 * call it on the game's thread (part GFX_CPU_*, enter 1 or 0).
	 */
	void (*scope)(int part, int enter);
	/*
	 * The scene renderer's light this frame, from host/scene.c and the
	 * bounce light's back end. NAN when not known; the trace resets them
	 * after each row.
	 */
	struct {
		float gi_cold, gi_young; /* probes in the grid's inner half */
		float sh_invalid; /* sun cascades not valid */
		float sh_redraw; /* mask of cascades drawn */
		float veil; /* 0 black to 1 clear */
		float sun_step, sun_lag, game_step; /* degrees */
		float amb_step; /* largest change of a colour channel, 0-1 */
		float sky_hour; /* the emulation's clock (sky_clock_scale) */
		float sun_fade; /* the main light's strength as it swaps */
		/* scene AO made this frame; bound for the zone (1 or 0) */
		float ao_ran, ao_bound;
	} scene;
	/* the game's thread's work, counted as it happens */
	uint32_t draws, passes, splits, cmdbufs, blits, syncs;
	uint64_t up_bytes;
	/* frames the back end ended; the next one's serial */
	uint32_t serial;
	/* the GPU's finished frames, frame n at n % GFX_TRACE_GPU */
	struct gfx_trace_gpu gpu[GFX_TRACE_GPU];
	/* what the back end draws with, for the trace's header */
	char gpu_name[64];
	uint32_t world_w, world_h, out_w, out_h;
	/* the size the world is drawn at, and its scaler (0, NULL: none) */
	uint32_t drawn_w, drawn_h;
	const char *scaler;
	int pass_timed; /* the passes carry timestamps (gfx_pass_timing) */
	const char *const *pass_names; /* GFX_PASS_*'s, npasses of them */
	int npasses;
	const char *fx; /* the fx settings off their defaults, "key=v ..." */
};
extern int gfx_tracing;
extern struct gfx_trace gfx_trace;

/*
 * A frame trace splits the game's thread's time into these parts. Each
 * moment counts to the innermost part open then, so the parts add up to
 * the frame. GFX_CPU_CODE is what is left: the game's own code.
 */
enum {
	GFX_CPU_CODE,
	GFX_CPU_API, /* the host's Windows calls, d3d8's aside */
	GFX_CPU_D3D, /* d3d8: the game's draws and state into back-end work */
	GFX_CPU_TEX, /* making and filling the game's textures */
	GFX_CPU_ENCODE, /* the back end recording the game's own draws */
	GFX_CPU_SCENE, /* the scene renderer (host/scene.c) */
	GFX_CPU_WORLD, /* the back end recording the scene renderer's draws */
	GFX_CPU_FX, /* the back end recording the effects (gfx_scene_done) */
	GFX_CPU_HOOK, /* the host's per-frame work, the next three aside */
	GFX_CPU_HOOK_SCENE,
	GFX_CPU_HOOK_MODERN,
	GFX_CPU_HOOK_ADDONS,
	GFX_CPU_PACE, /* the frame limiter's sleeps and the game's own */
	GFX_CPU_GPU_WAIT, /* waiting for the GPU to free a frame */
	GFX_CPU_SYNC, /* waiting for the GPU in the middle of a frame */
	GFX_CPU_ACQUIRE, /* waiting for a window image */
	GFX_CPU_PRESENT, /* the back end's present, the waits aside */
	GFX_CPU_TRACE, /* the frame trace's own work */
	GFX_NCPU,
	/* not a part: the game's first BeginScene of the frame */
	GFX_CPU_MARK_SCENE = -1,
};

/* The pointer is read once: another thread can clear it at any time. */
static inline void gfx_cpu_enter(int part)
{
	void (*scope)(int, int) = gfx_trace.scope;

	if (gfx_tracing && scope)
		scope(part, 1);
}

static inline void gfx_cpu_leave(int part)
{
	void (*scope)(int, int) = gfx_trace.scope;

	if (gfx_tracing && scope)
		scope(part, 0);
}
/*
 * Frame pacing against the display (host/pace.h, host/frame.c).
 *
 * Before each present the host sets gfx_present_tag, the frame's number (0
 * for none), and gfx_present_at_ns: the frame goes up on the first refresh
 * at or after that time on rt_monotonic_ns's clock (0 for as soon as it
 * can). A back end that can hold a frame until then without making the
 * caller wait (Metal's presentDrawable:atTime:) does, and sets
 * gfx_present_holds.
 *
 * A back end that learns when a frame went up calls gfx_shown_report, from
 * any thread. Without the reports and the hold the host does not pace to
 * the display.
 */
extern uint32_t gfx_present_tag;
extern uint64_t gfx_present_at_ns;
extern int gfx_present_holds;

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define GFX_SHOWN_ADD(p) ((uint32_t)_InterlockedExchangeAdd((long *)(p), 1))
#define GFX_SHOWN_SET(p, v) ((void)_InterlockedExchange((long *)(p), (long)(v)))
#define GFX_SHOWN_GET(p) ((uint32_t)_InterlockedOr((long *)(p), 0))
#else
#define GFX_SHOWN_ADD(p) __atomic_fetch_add((p), 1u, __ATOMIC_SEQ_CST)
#define GFX_SHOWN_SET(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#define GFX_SHOWN_GET(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#endif

/* The last reports, number n at n % GFX_SHOWN_RING. */
#define GFX_SHOWN_RING 32
struct gfx_shown {
	uint32_t seq; /* its number + 1 once whole, 0 while it is written */
	uint32_t tag;
	uint64_t called_ns, wait_ns, shown_ns;
};
extern struct gfx_shown gfx_shown[GFX_SHOWN_RING];
extern uint32_t gfx_shown_made;

/*
 * The frame presented as tag went up at shown_ns. called_ns is when the back
 * end handed it to the system, after it waited wait_ns for a window image.
 * Both times are on rt_monotonic_ns's clock.
 */
static inline void gfx_shown_report(uint32_t tag, uint64_t called_ns,
				    uint64_t wait_ns, uint64_t shown_ns)
{
	uint32_t n = GFX_SHOWN_ADD(&gfx_shown_made);
	struct gfx_shown *s = &gfx_shown[n % GFX_SHOWN_RING];

	GFX_SHOWN_SET(&s->seq, 0);
	s->tag = tag;
	s->called_ns = called_ns;
	s->wait_ns = wait_ns;
	s->shown_ns = shown_ns;
	GFX_SHOWN_SET(&s->seq, n + 1);
}

/*
 * The next report, for one reader. *next is its place, 0 to start. Returns
 * 0 when there is none yet. A reader that falls a ring behind loses the
 * oldest.
 */
static inline int gfx_shown_take(uint32_t *next, struct gfx_shown *out)
{
	for (;;) {
		uint32_t made = GFX_SHOWN_GET(&gfx_shown_made), n = *next;
		struct gfx_shown *s = &gfx_shown[n % GFX_SHOWN_RING];

		if (n == made)
			return 0;
		if (made - n > GFX_SHOWN_RING) {
			*next = made - GFX_SHOWN_RING;
			continue;
		}
		if (GFX_SHOWN_GET(&s->seq) != n + 1)
			return 0;
		out->tag = s->tag;
		out->called_ns = s->called_ns;
		out->wait_ns = s->wait_ns;
		out->shown_ns = s->shown_ns;
		/* written over while it was read: the ring went round */
		if (GFX_SHOWN_GET(&s->seq) != n + 1)
			continue;
		*next = n + 1;
		return 1;
	}
}

/* A frame went up on the display at ns, refresh number vblank (0 unknown). */
static inline void gfx_trace_shown(uint64_t ns, uint32_t vblank)
{
	gfx_trace.shown_at[(gfx_trace.shown + 1) % GFX_TRACE_RING] = ns;
	gfx_trace.shown_ns = ns;
	gfx_trace.vblank = vblank;
	gfx_trace.shown++;
}
/*
 * GPU time per scene-effects pass (sun maps, linz/zmip, ao, blur, temporal, gi,
 * bloom, rays, comp, fxaa, present), from timestamps at each pass's start and
 * end. On with FFXI_PROFILE=1 (logged every two seconds) or gfx_pass_timing(1)
 * (/fx prof). Back ends without timestamps time nothing. gfx_pass_report writes
 * the last two seconds' averages, ms per frame, one line each into out (at most
 * max lines). Returns the line count, 0 while nothing was timed.
 */
void gfx_pass_timing(int on);
int gfx_pass_report(char (*out)[96], int max);
uint64_t gfx_now_ns(void);
void gfx_prof_front(uint64_t ns);
/* The render thread's time by kind of recorded call (gfx_queue.c, FFXI_PROFILE on the Switch; gfx_gl.c alone has it
 * and logs it under its frame line). The present is timed by the back end itself. */
enum {
	GFX_RT_DRAW,
	GFX_RT_CHARS,
	GFX_RT_CLEAR,
	GFX_RT_UPLOAD,
	GFX_RT_COPY,
	GFX_RT_READ,
	GFX_RT_CALL,
	GFX_RT_OTHER,
	GFX_RT_N
};
void gfx_prof_rt(int kind, uint64_t ns);
/* A draw dropped, and why (the profile line counts each reason). */
enum {
	GFX_SKIP_NO_SHADER,
	GFX_SKIP_STREAM,
	GFX_SKIP_NO_POSITION,
	GFX_SKIP_NO_BUFFER,
	GFX_SKIP_RANGE,
	GFX_SKIP_NO_INDICES,
	GFX_SKIP_PIPELINE,
	GFX_SKIP_NO_TARGET,
	GFX_NSKIPS,
};
void gfx_prof_skip(int reason);
/* Time in a shim call (thunk_timer): counted for the thread that presents, the game's. */
void gfx_prof_shim(uint64_t ns);
