/* Direct3D 8 for 64-bit hosts (d3d8.c): the D3D8 front end the Metal renderer goes under. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
#include "gfx_zpkt.h"
#endif

/* Registers the shims (before the images are mapped). */
void d3d8_init(void);
/* Builds the COM vtables in guest memory (once the guest heap is up). */
void d3d8_setup(void);
/* Called at every Present, on the game's thread with the guest lock held, before the frame goes
 * out: where the host adjusts per-frame game state (host64: the frame-rate divisor). */
void d3d8_set_present_hook(void (*fn)(void));
/* fn(copy of data): on the d3d8 worker in order with the draws when it is on (FFXI_D3D_WORKER=1), else at once */
void d3d8_host_call(void (*fn)(const void *data), const void *data,
		    uint32_t bytes);
/* the same with the data written where it goes: room for `bytes` of it, filled before d3d8_host_call_end and before any
 * other call; NULL when it wouldn't go to the worker (d3d8_host_call then) */
void *d3d8_host_call_begin(void (*fn)(const void *data), uint32_t bytes);
void d3d8_host_call_end(void);
/* Called at every Present just after the frame went out, on the game's thread: between frames, where
 * the host changes the display (modern.c). */
void d3d8_set_after_present(void (*fn)(void));
/* The back buffer and its depth at a new size, the game's objects kept (the game's own copies of the
 * size are the caller's); 0 before the device exists. */
int d3d8_resize(uint32_t w, uint32_t h);
/* The device's window (0 before the device exists) */
uint32_t d3d8_window(void);
/* The size the frame is shown at: the device window's client area, else the back buffer's; 0x0
 * before the device exists. */
void d3d8_screen_size(uint32_t *w, uint32_t *h);
/*
 * the game's draw calls and the vertices they asked for since the start
 * (host/levers.inc counts its windows' with them)
 */
void d3d8_draw_counts(uint64_t *draws, uint64_t *verts);
/* The back buffer's size (0x0 before the device exists). */
void d3d8_backbuffer_size(uint32_t *w, uint32_t *h);
/* The device's current transform (D3DTS_*) and render state as the game last set them (read only;
 * the addon host's Direct3D for addons): 0 before the device exists. */
int d3d8_get_transform(uint32_t ts, float m[16]);
int d3d8_get_render_state(uint32_t rs, uint32_t *v);
/*
 * The player's place in the world for the grass (d3d8_grass.inc), or NULL for
 * none. Called in order with the draws (d3d8_host_call). Not on the Wii.
 */
void d3d8_grass_focus(const float *pos);
/* Draws whose state is logged next (counted down; only the draws on the game's thread: FFXI_D3D_WORKER=0). */
extern int d3d8_probe_draws;
/* Called at every Present after the present hook, with the back buffer the frame is in: where the
 * addon host draws its overlay (gfx_draw into it; d3d8 binds its own targets again at its next
 * draw). */
typedef struct GfxTex GfxTex;
void d3d8_set_overlay(void (*fn)(GfxTex *backbuffer, uint32_t w, uint32_t h));
/* The next frame as shown (overlay included), written to path at its Present: "XIF1", then the
 * width, height and D3DFORMAT as uint32s, then the rows, top first, in that format. A serial that
 * goes up once the file is written; d3d8_capture_result says what came of the last request. */
void d3d8_capture(const char *path);
uint32_t d3d8_capture_result(uint32_t *w, uint32_t *h, uint32_t *format,
			     int *ok);
/* Adds a texture pack: <dir>/<hash>_<w>x<h>.dds replacements for the game's textures (see d3d8.c,
 * tools/make_texpack.py). Before the device is created. */
void d3d8_texture_pack(const char *dir);
/* A texture source: replacements drawn at run time. fn sees the first level of each texture of 64x64
 * or less as the game uploads it (w x h, D3DFORMAT format, rows pitch bytes apart) and returns a
 * malloc'd A8R8G8B8 image *size x *size (a power of two) to draw with instead, or NULL. It is asked
 * once per distinct upload. NULL for none. */
typedef uint8_t *(*D3d8TextureSource)(uint32_t w, uint32_t h, uint32_t format,
				      const uint8_t *level0, uint32_t pitch,
				      uint32_t *size);
void d3d8_set_texture_source(D3d8TextureSource fn);
/* The game is loading one of its water models (host64's hook on the model loader): 1 before, 0 after.
 * The vertex buffers made meanwhile are the model's, and draws from them are drawn as water. */
void d3d8_water_loading(int on);

/* The PS2 fixes' settings as read this frame (fix_shine, fix_disintegrate), for host/ps2fix.c's hooks into the
 * game. */
enum {
	D3D8_FIX_SHINE = 1,
	D3D8_FIX_DISINTEGRATE = 2,
	D3D8_FIX_HALO_MAX =
		4, /* summon halos capped (fix_halo_max): d3d8_skinned_at wanted */
};
unsigned d3d8_fixes(void);
/* the first bone of the part being skinned (host/ps2fix.c), in the world: where a summon's halo is, for its cap */
void d3d8_skinned_at(const float at[3]);
/*
 * Disintegrate (host/ps2fix.c, d3d8.c). d3d8_disint_sphere: a sphere an
 * effect's op 0x65 marked this frame for the actor whose bone palette is
 * `bones`. d3d8_disint_part: the part just skinned (its palette and vertex
 * buffers: positions, mirrored positions, normals, mirrored normals, 0 for
 * none). d3d8_disint_smoke: the smoke due this frame, how many (0-4) and where.
 * Each smoke is also a haze element.
 */
void d3d8_disint_sphere(uint32_t bones, const float c[3], float r);
void d3d8_disint_part(uint32_t palette, const uint32_t vb[4]);
int d3d8_disint_smoke(float at[4][3]);
/* 1 while the actor with this bone palette is breaking up: the scene renderer leaves its meshes to the game's draws */
int d3d8_disint_capturing(uint32_t palette);
/*
 * How the game's occlusion probe is answered (no menu sets it; FFXI_PROBE=gpu
 * reads exactly): 0 fully visible, 1 the newest copy the GPU has finished
 * (Android only; elsewhere it reads as 0), 2 exactly, waiting for the GPU. 0
 * until set.
 */
void d3d8_set_occlusion(int mode);
/*
 * High Res Glyphs: the texture pack's glyph entries (distance-field fonts,
 * _hr.dds) drawn, or the game's own font images. On unless
 * FFXI_HIRES_GLYPHS=0; takes at each texture's next draw.
 */
void d3d8_set_hires_glyphs(int on);
int d3d8_hires_glyphs(void);
/* the game's occlusion test of a character's rectangle (character != 0) or the sun's, run as orig: with occlusion 0
 * a character's draws nothing reads are dropped (host64.c's wrap, d3d8.c's note); d3d8_probe_wrapped: installed */
struct Guest;
void d3d8_probe_test(struct Guest *g, void (*orig)(struct Guest *),
		     int character);
void d3d8_probe_wrapped(void);
int d3d8_occlusion(void);

/*
 * The scene renderer (host/scene.c, gfx_world_draw).
 * - fn runs before the next work that would follow its batch: a draw, a clear,
 *   a target change, a copy or lock of one, or Present.
 * - A game texture (IDirect3DTexture8*) and static vertex buffer as the back
 *   end holds them, uploaded if written since (NULL for others).
 * - Stage 0's sampler as the game has set it, for that texture.
 * - The game's current target bound for drawing, with its viewport in the
 *   target's pixels and in the game's (0 when there is none).
 */
typedef struct GfxBuf GfxBuf;
void d3d8_set_world_flush(void (*fn)(void));
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * a character mesh's draw entered (1) or left (0): host/scene.c's mesh_draw
 * wrap around the game's draw or gxchars'; the draws between tagged
 * GfxDraw.chars
 */
void d3d8_chars_scope(int enter);
/*
 * FFXI_GX_DRAWKINDS: each game draw's GfxDraw.kind from the guest stack (the
 * zone's, names', effects', sky's and interface's code its return addresses
 * fall in); log only, 0 off
 */
void d3d8_set_drawkinds(int on);
int d3d8_creator_prelit_site(void);
#endif
/* The game's zone and character draws (DrawPrimitive and DrawIndexedPrimitive returning into these code ranges): they
 * don't send the scene renderer's batch out, and with time each run of them is timed as a pass of its own (for
 * comparison). 0 ranges: none. */
void d3d8_world_ranges(uint32_t zone_lo, uint32_t zone_hi, uint32_t char_lo,
		       uint32_t char_hi, int time);
GfxTex *d3d8_world_texture(uint32_t iface);
GfxTex *d3d8_world_texture_any(uint32_t iface); /* the same, a cube's too */
typedef struct GfxSampler GfxSampler;
int d3d8_world_sampler(uint32_t iface, GfxSampler *out);
GfxBuf *d3d8_world_vbuf(uint32_t iface, uint32_t *size);
GfxBuf *d3d8_world_ibuf(uint32_t iface, uint32_t *size, uint32_t *index_size);
/* a vertex or index buffer's guest memory (what the game wrote into it), 0 before its first lock */
uint32_t d3d8_world_vmem(uint32_t iface, uint32_t *size);
int d3d8_world_begin(uint32_t vp[6], uint32_t game_vp[6]);
/*
 * With the worker on (FFXI_D3D_WORKER=1), the work after a batch belongs to the
 * worker, so the game's thread sends the batch instead. fn runs there before
 * the call that would follow it (the same calls, except a character draw
 * returning into the ranges above), once d3d8_world_front_mark says one is
 * pending. d3d8_world_front says whether this path is in use (the worker runs
 * and fn was given); otherwise the world flush above applies.
 *
 * fn sends the batch with d3d8_host_call. On the worker it resolves what only
 * the worker may: index buffers and textures (d3d8_world_ibuf, _texture) and
 * the texture's part of the sampler (d3d8_world_sampler_fix). On the game's
 * thread: an index buffer's size (d3d8_world_ibuf_info) and stage 0's sampler
 * state (d3d8_world_sampler_front, as the game's thread knows it; it waits for
 * the worker when unknown). d3d8_get_transform and _render_state also answer
 * from what the game's thread knows.
 */
void d3d8_set_world_front_flush(void (*fn)(void));
int d3d8_world_front(void);
void d3d8_world_front_mark(void);
int d3d8_world_ibuf_info(uint32_t iface, uint32_t *size, uint32_t *index_size);
int d3d8_world_sampler_front(GfxSampler *out);
void d3d8_world_sampler_fix(uint32_t iface, GfxSampler *s);
/* the scene renderer drew the world into the current target with this camera: a scene for the effects (scene.c) */
void d3d8_world_scene(const float view[16], const float proj[16],
		      const uint32_t vp[6]);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)

/*
 * The menus' target on the Wii: FFXI_UI_DIRECT's and FFXI_UI_DEPTH's counts
 * since the start, for the back end's log (gfx_gx.c's "[gx] ui direct:" line).
 * frames: presents; direct_frames: frames whose menus were drawn straight into
 * the back buffer; guarded_frames: frames whose menus went through their own
 * target for a guard; quads_skipped and quads_drawn: the menus' first quad (the
 * world's picture again) not drawn, or drawn; composites_skipped: the menus'
 * target not laid over the back buffer; guards: each guard's trips
 * (D3D8_UI_GUARD_*); direct and depth_off: the switches as they stand
 * (depth_off 0 once its guard turned the depth back on, direct 0 once that
 * guard turned it off). All 0 where the switches are off.
 */
enum {
	/* the menus' target cleared while drawn into the back buffer */
	D3D8_UI_GUARD_CLEAR,
	/*
	 * a DESTALPHA or INVDESTALPHA blend into it, or into the back buffer
	 * after it
	 */
	D3D8_UI_GUARD_DESTALPHA,
	D3D8_UI_GUARD_READ, /* a lock or a copy of it */
	/* its texture sampled other than by the composite */
	D3D8_UI_GUARD_SAMPLE,
	/* a draw into it whose alpha-0 pixels would show */
	D3D8_UI_GUARD_ALPHA0,
	D3D8_UI_GUARD_QUAD, /* its first quad not the back buffer's picture */
	/* its composite not a plain alpha-tested copy */
	D3D8_UI_GUARD_COMPOSITE,
	D3D8_UI_GUARD_DEPTH, /* FFXI_UI_DEPTH's guard: its depth is used */
	D3D8_UI_GUARDS
};
struct D3d8UiCounts {
	uint32_t frames, direct_frames, guarded_frames, quads_skipped,
		quads_drawn, composites_skipped;
	uint32_t guards[D3D8_UI_GUARDS];
	int direct, depth_off;
};
void d3d8_ui_counts(struct D3d8UiCounts *out);
#endif

/*
 * The UI as batches: a DrawPrimitiveUP quad of the interface whose state equals
 * the pending batch's is added to it, and the batch goes to the back end as one
 * strip. Counts since the start: quads: quads that could join (each starts a
 * batch or joins one); joined: those added to a pending batch; draws: batches
 * given to the back end; longest: the most quads in one; flushes: why each
 * batch ended (D3D8_UB_*); on: the switch. All 0 where it is off.
 */
enum {
	/* a draw that cannot join (another kind, or a quad that cannot) */
	D3D8_UB_DRAW,
	D3D8_UB_STATE, /* a quad with other render or stage state */
	D3D8_UB_TEXTURE, /* ... with another texture */
	D3D8_UB_VIEWPORT, /* ... with another viewport */
	D3D8_UB_TARGET, /* ... into another target, or a target set */
	D3D8_UB_FULL, /* the batch full */
	D3D8_UB_PRESENT, /* Present */
	D3D8_UB_CLEAR, /* Clear */
	D3D8_UB_COPY, /* CopyRects */
	D3D8_UB_LOCK, /* a lock, unlock or write of a surface */
	D3D8_UB_FREE, /* a texture or surface freed */
	D3D8_UB_WORLD, /* the scene renderer's batch (d3d8_world_begin) */
	/*
	 * FFXI_UI_DEPTH's guard tripped by a quad that joined (the targets
	 * change)
	 */
	D3D8_UB_GUARD,
	D3D8_UB_OTHER, /* Reset, a resize */
	D3D8_UB_REASONS
};
struct D3d8UiBatchCounts {
	uint32_t quads, joined, draws, longest;
	uint32_t flushes[D3D8_UB_REASONS];
	int on;
};
void d3d8_ui_batch_counts(struct D3d8UiBatchCounts *out);
/*
 * uipkt: the interface's sprite and glyph writers natively.
 * d3d8_ui_pkt_ok(dev): 1 when `dev` is the device and a native writer's calls
 * would be seen as the game's are (no state block being recorded, no
 * FFXI_DRAWLOG capture, no FFXI_GPU_TIMES sites, no FFXI_GX_DRAWKINDS, no call
 * or draw trace, not inside an occlusion probe); 0: the game's function. The
 * setters store what the COM setters store (the packet runtime's segment closed
 * first, as the COM thunks' pre-hook closes it); d3d8_ui_draw(data) is
 * DrawPrimitiveUP (TRIANGLESTRIP, 2, data, 28) as the COM method draws it, its
 * quad joining a pending FFXI_UI_BATCH batch on the incremental key when
 * d3d8_ui_pkt_key is 1 (2: both keys, the compare's answer taken, disagreements
 * counted).
 */
int d3d8_ui_pkt_ok(uint32_t dev);
void d3d8_ui_rs(uint32_t state, uint32_t value);
void d3d8_ui_tss(uint32_t stage, uint32_t type, uint32_t value);
void d3d8_ui_tex(uint32_t stage, uint32_t iface);
void d3d8_ui_vs(uint32_t handle);
void d3d8_ui_draw(uint32_t data);
void d3d8_ui_pkt_key(int mode);
struct D3d8UiPktStats {
	uint32_t draws; /* d3d8_ui_draw's */
	/* joins the incremental key found the key's, the compare not made */
	uint32_t fast;
	uint32_t full; /* the native quads' compares made */
	/*
	 * (key mode 2) the incremental key said the key's where the compare did
	 * not
	 */
	uint32_t key_wrong;
};
void d3d8_ui_pkt_stats(struct D3d8UiPktStats *out);
enum {
	D3D8_UIP_MUT_HALF = 1,
	D3D8_UIP_MUT_KEY = 2
}; /* tests/wii_uipkt_test.c's mutations: the half rule off, tex[0] not keyed */
void d3d8_ui_test_mutation(uint32_t bits);
/*
 * the dry check's view: fn(kind,...) at each of the game's SetRenderState (a
 * state, b value), SetTextureStageState (a stage, b type, c value), SetTexture
 * (a stage, b iface), SetVertexShader (a handle), DrawPrimitiveUP (a prim, b
 * count, c data, d stride), any other draw (OTHER), and every store into the
 * state through a setter (TOUCH, the COM setters' and the host's); and the
 * state build_draw reads for a pretransformed draw, copied
 */
enum {
	D3D8_UIT_TOUCH = 1,
	D3D8_UIT_RS,
	D3D8_UIT_TSS,
	D3D8_UIT_TEX,
	D3D8_UIT_VS,
	D3D8_UIT_DRAW_UP,
	D3D8_UIT_OTHER
};
void d3d8_set_ui_trace(void (*fn)(int kind, uint32_t a, uint32_t b, uint32_t c,
				  uint32_t d));
struct D3d8UiSnap {
	uint32_t rs[256], tss[8][32], tex[8], vp[6];
	float texm[8][16];
	uint32_t vs, ps;
};
void d3d8_ui_snap(struct D3d8UiSnap *out);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * The character shadow's render target: the one the game makes from the
 * shadow's constructor (f_10033520: the CreateTexture whose caller's caller
 * returns to 0x10033551, a 512x512 target shared by every caster), drawn at
 * FFXI_GX_SHADOWSIZE pixels on a side instead (the PS2's 128x128: 128 on the
 * Wii by default; 0 or the game's 512 as before; elsewhere 0 unless the switch
 * is set). Read when the game makes the target: d3d8_set_shadow_size
 * (FFXI_GX_STEP shadowsize=<n>) takes effect at its next make (a zone's). The
 * game still sees its own size (viewports, clears, locks); its draws land on
 * the smaller texture through a viewport scaled to match, as the menus'
 * target's do larger. d3d8_shadow_size: the size now (0: off).
 * d3d8_test_next_site: for a host test, the return address and the one up the
 * stack that the next CreateTexture is taken to come from (0: the guest's own).
 * FFXI_GX_SHADOWSITE=<hex> names another caller (another build of the game).
 */
void d3d8_set_shadow_size(uint32_t size);
uint32_t d3d8_shadow_size(void);
void d3d8_test_next_site(uint64_t site);
/*
 * The shadow's draws (not its clears) scissored one texel in from the edges of
 * its smaller target, as the PS2's SCISSOR_2 1..126 (on by default;
 * FFXI_GX_SHADOWINSET=0, FFXI_GX_STEP shadowinset=0: the whole target, as
 * before)
 */
void d3d8_set_shadow_inset(int on);
int d3d8_shadow_inset(void);
#endif
/*
 * whether the ground shadow's footprint cull changes no pixel under the
 * device's state now (shadowbox level 2); *why a reason: the first test failed,
 * or what made it exact. See d3d8.c
 */
int d3d8_shadow_cull_exact(const char **why);
/*
 * the tuples (COLOROP, COLORARG1, COLORARG2, calls) the gate met at "stage 0's
 * colour is not the texture's"
 */
enum { D3D8_SHADOW_COP_SLOTS = 8 };
int d3d8_shadow_cull_cop(uint32_t i, uint32_t out[4], uint32_t *other,
			 int take); /* (slot i, 0: none in it) */
void d3d8_shadow_cull_cop_last(uint32_t out[3]);

#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * Draws whose vertices are the caller's: while a tag is set, an indexed draw of
 * 16-bit indices from its index buffer whose stream 0 is one of its passes'
 * vertex buffers is given to the back end with that pass's arrays
 * (GfxDraw.native) in place of its streams, its index range not read. slot
 * gives the back end a place to keep a display list of each (first index, index
 * count, D3DPT) the owner draws. NULL: none (the default). Only while a back
 * end has said it draws them (d3d8_native_backend).
 */
struct GfxNative;
struct D3d8NativeTag {
	uint32_t ib; /* the index buffer (IDirect3DIndexBuffer8*) */
	uint32_t vb[2]; /* stream 0's vertex buffer for each pass (0: none) */
	const struct GfxNative *pass[2];
	void *owner;
	void **(*slot)(void *owner, uint32_t first, uint32_t count,
		       uint32_t prim);
	uint32_t draws; /* (counted) the draws given so */
	/*
	 * (counted) draws of its index buffer from another stream 0 or a pass
	 * it has no arrays for: left to the streams (what the game's skinned
	 * buffers hold, which it may not have written)
	 */
	uint32_t missed;
};
void d3d8_native_tag(struct D3d8NativeTag *t);
/*
 * The back end that draws them (gfx_gx.c, at its gfx_init): release a display
 * list it kept for a slot (freed once the GPU is past it); written: memory the
 * processor wrote that the GPU reads (its cache written back); gpu_frame: the
 * GPU's frame the draws now made go into, gpu_retired(f): the GPU is past frame
 * f (memory it read then may be used again). NULL (every other back end): no
 * native draws.
 */
struct D3d8NativeBackend {
	void (*release)(void *list);
	void (*written)(const void *p, uint32_t bytes);
	uint32_t (*gpu_frame)(void);
	int (*gpu_retired)(uint32_t frame);
	/*
	 * (the LOD's count, host/gxworld.c under FFXI_LODLOG) the draws and
	 * vertices the back end has lit on the processor since the start; NULL:
	 * none such
	 */
	void (*cpu_lit)(uint32_t *draws, uint32_t *vertices);
};
void d3d8_native_backend(const struct D3d8NativeBackend *b);
const struct D3d8NativeBackend *d3d8_native_backend_get(void);
#endif
/*
 * Stage B: the device's state set from the host as the COM setters set it (the
 * same stores, state blocks included), values in the host's words:
 */
void d3d8_host_rs(uint32_t state, uint32_t value); /* SetRenderState */
void d3d8_host_tss(uint32_t stage, uint32_t type,
		   uint32_t value); /* SetTextureStageState */
void d3d8_host_texture(uint32_t stage, uint32_t iface); /* SetTexture */
void d3d8_host_light(
	uint32_t index,
	const uint32_t words[26]); /* SetLight: a D3DLIGHT8's 26 words */
/*
 * whether the device's light i holds these 26 words, a store of them changing
 * nothing (host/gxworld.c's sun once a body: its store of the same sun at every
 * submesh left out)
 */
int d3d8_host_light_held(uint32_t i, const uint32_t words[26]);
void d3d8_host_material(
	const uint32_t words[17]); /* SetMaterial: a D3DMATERIAL8's 17 words */
void d3d8_host_transform(
	uint32_t d3dts,
	const uint32_t words[16]); /* SetTransform: 16 floats' bits */
void d3d8_host_stream(uint32_t stream, uint32_t vb,
		      uint32_t stride); /* SetStreamSource */
void d3d8_host_indices(uint32_t ib, uint32_t base_vertex); /* SetIndices */
void d3d8_host_vs(uint32_t handle); /* SetVertexShader */
void d3d8_host_light_enable(uint32_t index, int on); /* LightEnable */
void d3d8_host_ps(uint32_t handle); /* SetPixelShader */
/*
 * a static zone vertex buffer's guest memory (as the zone hook is asked), else
 * 0
 */
uint32_t d3d8_host_zone_vb(uint32_t iface);
void d3d8_host_draw(
	uint32_t prim, uint32_t start,
	uint32_t count); /* DrawPrimitive (a zone draw, as DrawBGModel's) */
/*
 * fn(kind, a, b, c, esp) at each of the game's COM state setters
 * (host/kzdraw.c's dry check; d3d8_host_* do not report), before it takes
 * effect; NULL (the default) none, one pointer test in each setter. esp: the
 * guest's stack at the call ([esp] the return address, the arguments above it).
 * kind D3D8_TR_RS: a state, b its value; D3D8_TR_TSS: a stage, b type, c value;
 * D3D8_TR_MATERIAL: a the D3DMATERIAL8's guest address; D3D8_TR_LIGHT: a the
 * index, b the D3DLIGHT8's guest address; D3D8_TR_LIGHT_ENABLE: a the index, b
 * on; D3D8_TR_TRANSFORM: a the state, b the matrix's guest address.
 */
enum {
	D3D8_TR_RS = 1,
	D3D8_TR_TSS,
	D3D8_TR_MATERIAL,
	D3D8_TR_LIGHT,
	D3D8_TR_LIGHT_ENABLE,
	D3D8_TR_TRANSFORM
};
void d3d8_set_call_trace(void (*fn)(int kind, uint32_t a, uint32_t b,
				    uint32_t c, uint32_t esp));
/*
 * The ground shadow's walk: GetTransform from the host (the device's own, as
 * the COM method reads it: never a state block's; 16 floats' bits), and a
 * DrawPrimitiveUP of guest memory from the host as the COM method draws it
 * (esp: the guest's stack for the draw's site under FFXI_GPU_TIMES, 0 the last
 * one's)
 */
void d3d8_host_get_transform(uint32_t d3dts, uint32_t words[16]);
void d3d8_host_draw_up(uint32_t prim, uint32_t count, uint32_t data,
		       uint32_t stride, uint32_t esp);
/*
 * fn(prim, primitive count, the vertices' guest address, stride) at each of the
 * game's DrawPrimitiveUP calls, before it is drawn (the ground shadow's dry
 * check); NULL none
 */
void d3d8_set_up_trace(void (*fn)(uint32_t prim, uint32_t count, uint32_t data,
				  uint32_t stride));
/*
 * whether a draw under vertex shader (or FVF) `vs` can be a native one: not
 * pretransformed, no shader program, a position (d3d8_native_group refuses the
 * rest)
 */
int d3d8_native_shape_ok(uint32_t vs);
/*
 * an index buffer's index size in bytes (2 or 4), 0 none (no GPU buffer made
 * for it)
 */
uint32_t d3d8_world_index_size(uint32_t iface);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * A group of native draws (gfx.h struct GfxNative.nops: a segment of a
 * character mesh, both its halves) given to the back end as one packet under
 * the device's state now, as the game's draws of it would each have been
 * (draw_packet's steps once: the packet built, the fading actor's rectangle
 * from both halves' boxes, the shadow's inset, the targets). draws, verts: the
 * game's draws it stands for and their indices (counted as the game's:
 * d3d8_draw_counts). 1 given to the back end, 0 not drawn (as such a draw of
 * the game's would not have been: the game's shadow hidden, nothing bound).
 */
int d3d8_native_group(const struct GfxNative *g, uint32_t draws,
		      uint32_t verts);
#endif
/*
 * 1 when a native group's boxes would be read now (the current target's drawn
 * rectangle is followed for a fading actor)
 */
int d3d8_native_needs_box(void);
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * An actor's ground shadow as one packet (gfx.h struct GfxNative.shadow;
 * host/gxshadow.inc, FFXI_GX_SHADOWZ1=1): the records' draws (struct
 * GfxShadowRec: a mesh's world, culling and triangles) under the device's state
 * now, as the game's DrawPrimitiveUPs of them would each have been, one packet
 * to the back end, each record's world times the view in its own wv. 1 handled:
 * drawn, or dropped where the game's draws would be (a hidden game shadow); 0
 * not (no back end for them, a state it cannot take, the back end's refusal):
 * nothing drawn, the caller draws the records one by one.
 */
int d3d8_native_shadow(struct GfxNative *g);
#endif
/*
 * The device's state, saved and compared (the B dry check: the game's draws
 * against the walk's): its size, a copy of it (render and stage states,
 * textures, transforms 0..23 and the world, the viewport, material, lights 0..7
 * with their enables, clip planes, streams 0..3, indices, shaders), put back
 * (references as SetTexture and SetStreamSource keep them), and the first
 * difference between two copies named in what ("rs[60]"...; 0: none).
 */
uint32_t d3d8_state_bytes(void);
void d3d8_state_save(void *out);
/*
 * Lights derived once: build_draw keeps each light's camera-space position,
 * direction and cone cosines under the light's and the VIEW's generations.
 * set(on): 1 kept; FFXI_LIGHTCACHE_DRY=1 (read here) computes both ways every
 * light and compares the GfxLight bytes (the uncached kept). stats: lights,
 * kept, bytes that differed. extra: a back end's own count (the device's
 * lamps), logged beside. Off by default.
 */
int d3d8_lightcache_set(int on);
int d3d8_lightcache_get(void);
int d3d8_lightcache_dry_get(void);
void d3d8_lightcache_stats(uint64_t out[3]);
void d3d8_lightcache_reset(void);
extern void (*d3d8_lightcache_extra)(uint64_t out[3]);
void d3d8_state_load(const void *in);
/*
 * a saved state's textures, streams and indices held (1: their references
 * taken, so that what it names outlives the device's dropping them; 0: given
 * back)
 */
void d3d8_state_hold(const void *in, int hold);
int d3d8_state_diff(const void *a, const void *b, char *what, size_t n);
/*
 * the same for two states of an unlit constant-colour draw (the silhouette
 * pass): what such a draw cannot show not compared
 */
int d3d8_state_diff_unlit(const void *a, const void *b, char *what, size_t n);
/*
 * fn(prim, start index, primitive count) at each of the game's
 * DrawIndexedPrimitive calls, before it is drawn (the B dry check); NULL none
 */
void d3d8_set_draw_trace(void (*fn)(uint32_t prim, uint32_t start,
				    uint32_t count));
/*
 * fn(prim, start vertex, primitive count, site) at each of the game's
 * DrawPrimitive calls, before it is drawn; site 1 when its caller (the
 * DrawPrimitive wrapper's, as world_site reads it) is in [lo, hi) (the Z2 dry
 * check: DrawBGModel's); NULL none
 */
void d3d8_set_dp_trace(void (*fn)(uint32_t prim, uint32_t start, uint32_t count,
				  int site),
		       uint32_t lo, uint32_t hi);
/*
 * fn at every state set (the COM setters' and d3d8_host_*'s) and every
 * DrawPrimitive and DrawIndexedPrimitive call (the Z2 dry check: whether
 * anything but the game's DrawBGModel touched the device since); NULL none
 */
void d3d8_set_state_touch(void (*fn)(void));
/*
 * the site (FFXI_GPU_TIMES: the return address low, the one up high, as the
 * guest's draws report theirs) that d3d8_host_draw's draws report: they have no
 * guest stack (host/gxworld.c: its hook in DrawBGModel, DrawBGModel);
 * d3d8_test_gpu_sites: FFXI_GPU_TIMES's sites on or off, for a host test
 */
void d3d8_set_host_site(uint64_t site);
void d3d8_test_gpu_sites(int on);
/*
 * fn(iface) when a vertex or index buffer is released for good or locked for
 * writing (host/gxchars.c: the meshes read from it given up); NULL none
 */
void d3d8_set_buffer_hook(void (*fn)(uint32_t iface));
/*
 * another such (host/gxzone.c), told which: released 1 for good, 0 locked for
 * writing; called after the hook above (four at most: 1 set, 0 none left)
 */
int d3d8_add_buffer_watch(void (*fn)(uint32_t iface, int released));
#if defined(FFXI_WII) || defined(XI_WII_HOST_TEST)
/*
 * The zone's draws: a DrawPrimitive (no indices, D3DPT_TRIANGLELIST or
 * TRIANGLESTRIP) of a fixed-function vertex buffer of the game's static zone
 * buffers' shape (FVF 0x152 as the vertex shader, stream 0 alone, stride 36; a
 * vertex buffer not D3DUSAGE_DYNAMIC, not a water model's: d3d8_water_loading),
 * not pretransformed, asked of fn with the buffer's interface, its guest memory
 * and size, the first vertex, the D3DPT and the primitives: a struct GfxNative
 * it returns (zone 1) goes to the back end with the packet (GfxDraw.native),
 * its streams set as ever; NULL, the draw as ever. Asked for any back end (fn
 * returns NULL where the back end keeps no lists, and turns itself off:
 * host/gxzone.c), past the draw's returns that draw nothing, never for a
 * world-view of zeros; any: the dry check's (fn then returns NULL), noted only.
 * NULL fn: none.
 */
void d3d8_zone_hook(const struct GfxNative *(*fn)(uint32_t vb, uint32_t mem,
						  uint32_t size, uint32_t first,
						  uint32_t prim,
						  uint32_t count),
		    int any);

/*
 * A zone submesh draw whose Z4 record is known is drawn from host/gxworld.c's
 * submesh loop before d3d8_host_draw: d3d8_host_zone4_draw makes a key of the
 * device's state without building the packet (the S-key: the fields the body
 * sets by value, a hash of every other state field made again only when a store
 * into one moved, the Z1 entry, the switch epoch), asks the back end's `find`
 * for the record bound to it (the packet key it named when a whole draw last
 * ran, and that draw's textures' signature), fills a partial packet (the keys
 * of the record's, the lights, the matrices, the fog's and the texture factor's
 * values: the fields the back end's hit reads) and hands it to `run`; a draw it
 * drew is noted as the whole path would have (the counts, the scene), one
 * refused goes the whole path, which binds the S-key to the packet key it
 * finds. Off by default (the lever gxzone4raw, value 2). find: the S-key's
 * binding (0: none; else fills the partial packet's vertex, fragment, blend and
 * depth keys and *pkey); run: 1 drawn, 0 refused (nothing of the draw's noted);
 * epoch: the switches' count the back end keeps.
 */
struct GfxDraw;
struct D3d8PktIds;
struct D3d8Z4Fns {
	const uint32_t *epoch;
	int (*find)(uint64_t skey, uint64_t tsig, struct GfxDraw *hd,
		    uint64_t *pkey);
	int (*run)(struct GfxDraw *hd, const struct GfxNative *zone,
		   uint64_t pkey, uint32_t prim, uint32_t n);
	/*
	 * way_find: the record `rec` (what a way's handle named: the back end's
	 * own, opaque here) as the partial packet's keys (the same four as
	 * find), its packet key and the Z1 entry it is of (`owner`); 0: none
	 * (not armed, paused, no head); way_run: the run of `rec` for the draw
	 * (find's run, with the record in hand: no lookup by key), 1 drawn, 0
	 * refused
	 */
	int (*way_find)(void *rec, struct GfxDraw *hd, uint64_t *pkey,
			const void **owner);
	int (*way_run)(struct GfxDraw *hd, const struct GfxNative *zone,
		       void *rec, uint32_t prim, uint32_t n);
	/*
	 * pkt_run: the way's record `rec` drawn by the packet runtime inside a
	 * segment of such draws, its instance and pass numbered by the front
	 * (struct D3d8PktIds); 1 drawn, 0 refused (the segment closed: the
	 * whole path draws it), -1 the record has no lists (way_run's slice-1
	 * run instead). A dry check's (`ids->dry` 1 or 2): the draw's state
	 * sent and compared, the segment closed, 0 returned (the whole path
	 * draws it). pkt_exit: the segment closed (an entry of d3d8.c's from
	 * elsewhere: the whole path's, the game's calls); NULL when the back
	 * end has no runtime
	 */
	int (*pkt_run)(struct GfxDraw *hd, const struct GfxNative *zone,
		       void *rec, uint32_t prim, uint32_t n,
		       const struct D3d8PktIds *ids);
	void (*pkt_exit)(unsigned int cause);
};
/*
 * a runtime hit's numbers from the front: the instance (another whenever the
 * world, VIEW or PROJECTION moved: the instance slot's matrices are made
 * again), the pass (another whenever the projection, the viewport, the target
 * or a switch moved: the device's view and transforms given again, the segment
 * opened again), the draw's ZBIAS, the lights' generation (the light set's key
 * made again when it moved) and the dry check's (0 none, 1 from a full reload,
 * 2 as the segment left GX)
 */
struct D3d8PktIds {
	uint32_t inst, pass, zbias, lgen, dry;
};
/*
 * the Z1 entry's struct GfxNative from the entry's owner (host/gxzone.c: what
 * its lookup returns for the entry, the entry made the most recent once a
 * frame), NULL when it cannot be drawn so (Z1 paused); set where Z1's lookup is
 * (d3d8_zone_hook)
 */
void d3d8_zone_native_hook(const struct GfxNative *(*fn)(const void *owner));
/*
 * the same with the packet filled in the entry's own fields alone (its others
 * as the last full fill left them); the front asks it under the lever's bit,
 * else d3d8_zone_native_hook's
 */
void d3d8_zone_native_lean_hook(
	const struct GfxNative *(*fn)(const void *owner));
void d3d8_zone4_hoist_hook(const struct D3d8Z4Fns *fns, uint32_t dry_every,
			   /*
			    * NULL: none; dry_every: one hit in N goes the whole
			    * path and is compared (0: none); timed: the hits'
			    * time kept
			    */
			   int timed);
int d3d8_zone4_hoist_set(int on); /* the lever: -1 no hook */
int d3d8_zone4_hoist_get(void);
int d3d8_host_zone4_draw(
	uint32_t prim,
	/* 1 drawn (a hit); 0 the caller draws as ever (d3d8_host_draw) */
	uint32_t count);
/*
 * the whole path's: the draw being made went past a hoist attempt that kept its
 * S-key (NULL: none; valid until d3d8_host_draw returns)
 */
struct D3d8Z4Pend {
	uint64_t skey, tsig;
	/*
	 * this draw is a dry check's: its packet is compared with the hoist's
	 * partial one after it is drawn
	 */
	int dry;
	/*
	 * the way left for the whole path to bind: the pair's way it takes
	 * (NULL: none; the S-key's mode), the tag it was looked for under
	 * (struct ZpWay's v0, v1, tex0, vb, count, rset), the draw's stage
	 * count and the pair's index in its model
	 */
	struct ZpWay *way;
	uint8_t *mru;
	struct ZpWay tag;
	uint8_t nst, which;
};
const struct D3d8Z4Pend *d3d8_zone4_pending(void);
/*
 * the model's slots: a record for the game's model (its guest address, the
 * groups array's address and count: a model whose groups moved is another),
 * made by the body once an instance and found again; NULL when there is none
 * (the cap, the floor `low`, or the ways are off)
 */
int d3d8_zone4_ways_on(void);
void d3d8_zone4_ways_set(int on);
struct ZpModel *d3d8_zone4_model_find(uint32_t model, uint32_t groups,
				      uint32_t ngroups);
struct ZpModel *d3d8_zone4_model_make(uint32_t model, uint32_t groups,
				      uint32_t ngroups, uint32_t nsub, int low);
/*
 * a hit drawn from the submesh k of the model m (the body's running index over
 * its groups' submeshes), as d3d8_host_zone4_draw; the whole path draws a miss
 * and the back end binds the way (d3d8_zone4_way_bind)
 */
int d3d8_host_zone4_way(uint32_t prim, uint32_t count, struct ZpModel *m,
			uint32_t k);
/*
 * the whole path's end for a draw a way was left for: the record the whole path
 * found, by its slot (the handle table d3d8_zone4_handles), bound to the way
 * under the tag; *old: the record the way named under the same tag before
 * (NULL: none, or given up), *same_gens: its stages' generations are those now
 * (a record that differs under a complete tag is "tag incomplete")
 */
struct ZpTab *d3d8_zone4_handles(void);
void *d3d8_zone4_way_old(const struct D3d8Z4Pend *p, int *same_gens);
void d3d8_zone4_way_bind(const struct D3d8Z4Pend *p, uint32_t slot);
/*
 * the whole path's packet key of the draw (called by the back end at the draw's
 * end when pending: the dry check's compare)
 */
void d3d8_zone4_dry_pkey(uint64_t pkey, uint64_t bound_pkey);
struct D3d8ZpStats {
	uint64_t ids, refreshes, bound, evicted,
		/*
		 * the read set's ids made and its refreshes; ways bound, a live
		 * way given up, a way rebound
		 */
		rebound;
	uint32_t models, model_bytes, model_cap, handles, handles_peak;
	uint64_t model_made, model_remade, model_evicted, model_refused_cap,
		model_refused_floor, model_refused_nomem, handles_full;
};
void d3d8_zone4_zp_stats(struct D3d8ZpStats *out);
struct D3d8Z4HStats {
	uint64_t tried, hits, drawn_ns, find_miss, run_refused, rmade,
		rgen_bumps, lgen_bumps, skey_made;
	uint64_t refused[24];

	/*
	 * (of the refusals for the gate: which gate held,
	 * d3d8_zone4_hoist_gate_why)
	 */
	uint64_t gates[10];
	uint64_t dry_compared, dry_different, dry_unbound, dry_scene_skipped;
	uint64_t dry_rset_stale, dry_z1;
	char dry_first[200];
};
void d3d8_zone4_hoist_stats(struct D3d8Z4HStats *out);
/*
 * the runtime under the ways: armed by the back end (FFXI_GX_ZPKT=2), the lever
 * zpkt 1 or 2 (the runtime); the front's counts for the [zpkt] line: the
 * runtime's hits, those refused by the back end and by reason, the records
 * without lists, the segments the front closed (by its exit hook), the dry
 * check's draws, and the clock (hook to return, runtime hits alone)
 */
void d3d8_zone4_pkt_arm(int armed, uint32_t dry_every);
int d3d8_zone4_pkt_set(int mode); /* 1 or 2; -1 not armed */
int d3d8_zone4_pkt_get(void);
struct D3d8PktFront {
	uint64_t tried, drawn, refused, nolists, hook_exits, dry, drawn_ns,
		timed, lights_made, lskeys_made;
	/*
	 * (zpktfast) a pass's content found among the last ones (its number
	 * given again), the lights' copy left in the packet
	 */
	uint64_t pass_kept, lights_kept;
	/*
	 * 4: the hits whose converted values were all held, the Z1 packets
	 * filled in their own fields; 8: the notes made from the check's plan,
	 * the sun's directions kept and made; 16: the hits whose gates were
	 * held for the segment; the dry checks (FFXI_GX_ZPKT_DRY=N, one hit in
	 * N): the held values against their words made again, the held gates
	 * against the gates asked again
	 */
	uint64_t vals_held, native_lean, scene_planned, sun_kept, sun_made,
		gates_held;
	uint64_t vals_dry, vals_dry_different, hold_dry, hold_dry_different;
};
void d3d8_zone4_pkt_stats(struct D3d8PktFront *out);
/*
 * the front's part of the lever zpktfast, a bit each: 1 the passes numbered by
 * their content (the projection, the viewport, the target, the depth surface,
 * the switches' epoch: a content met again among the last eight takes its
 * number again, so that what the device keeps by the pass, an instance's light
 * set, outlives a frame drawn under two passes); 2 the lights' copy not copied
 * into the partial packet where it holds it already. 4 the draw's own values
 * that cost a conversion held by the words they are made of (the colours, the
 * alpha reference, the viewport scaled to the target within the segment), the
 * Z1 entry's packet filled in its own fields; 8 the scene's step once a hit
 * (the check's plan kept for the note), the sun's directions held by their
 * words; 16 the front's gates held for the segment (asked at its first hit;
 * every entry of d3d8.c's from elsewhere, and each writer of what they read,
 * forgets them). 0 as before. The mutations (tests): 1 a content's projection
 * not compared; 2 the held colours' words not compared; 4 the hold not
 * forgotten by d3d8_chars_scope
 */
void d3d8_zone4_pkt_fast(uint32_t bits);
uint32_t d3d8_zone4_pkt_fast_get(void);
void d3d8_zone4_pkt_fast_mutation(uint32_t bits);
/*
 * the lever zpktx's bits as the front and the body read them (the back end's
 * gfx_gx_zpktx_set gives them): 1 the lamps kept, 2 none bound, 4 the
 * processor-lit draws as records, 8 the light sets made at the run, 16 the
 * body's setters deferred
 */
void d3d8_zone4_pktx_set(uint32_t bits);
uint32_t d3d8_zone4_pktx_get(void);
/*
 * the body's setters deferred: stores deferred, settlements made, first stores
 * made at once (the old value's last reference)
 */
void d3d8_zone4_deferred_stats(uint64_t out[3]);
/*
 * the deferral's dry check (FFXI_GX_ZPKT_DRY: the setters made at once replayed
 * on the objects' counts at each settlement): settlements compared, different,
 * sequences past its log (not compared); and the settlements a release from
 * elsewhere made first (another stage's or stream's bind inside a segment)
 */
void d3d8_zone4_deferred_dry(uint64_t out[4]);
/*
 * (tests) the front's exit hook mutation: the hook left out of the COM entries
 * (d3d8.c's thunk pre-call)
 */
void d3d8_zone4_pkt_test_hook_out(int out);

/*
 * --- the characters' groups on the packet runtime. A stage B group
 * (host/gxchars.c's walk, at a segment's end) is given to d3d8_chars_group with
 * the ways the walk keeps on the mesh's segment (GxcSeg.cpkt: made here at the
 * first group, freed with the mesh's program). Its way's tag is the group's V
 * (the walk's own stores: stage 0's arguments, stage 1's operation, arguments,
 * coordinate index and transform flags and, where those read it, its texture
 * transform; the vertex shader; the lights' structure), the characters' read
 * set's id (every other field of the state the whole path reads, but the values
 * a group loads at each run: the lights', the ambient, the material, the
 * texture factor, the fog's), the stage 0 and 1 textures and each stage's
 * texture generation, the half the light set takes, the halves; it names a
 * record of the back end's by a handle. A hit is drawn by the back end's run
 * (xiwl's wl_d3d8_cpkt_draw) inside a segment of the zone's protocol (its exit
 * hook as the zone's), the group's books and the scene's steps noted as the
 * whole path's are; a miss goes the whole path (d3d8_native_group) with a
 * capture armed (the back end's build budget), the way bound to the record it
 * made or found.
 */
struct D3d8CpktWay {
	uint32_t v[5]; /* V, packed (d3d8.c's cq_vword) */
	uint32_t tex0,
		tex1; /* the stage 0 and 1 textures, as the game names them */
	uint32_t tg[4]; /* the stages' texture generations (0 none) */
	uint32_t rgen; /* the record's handle: its generation, */
	uint32_t crset; /* the read set's id */
	/*
	 * slot 0: a negative way (the tag's capture refused or given up), not
	 * armed again before this frame; slot set: the frame the way was last
	 * bound or hit
	 */
	uint32_t frame;
	uint16_t slot; /* its slot (0: nothing bound) */
	uint8_t half, nst, halves;
	uint8_t pal; /* 1 a palette group's, its record a palette draw's */
	/*
	 * the negative marks in a row: each one's wait twice the last's (the
	 * backoff), 0 once bound
	 */
	uint8_t nneg;
	uint8_t pad;
};
enum { D3D8_CPKT_WAYS = 4 };
struct D3d8CpktWays {
	struct D3d8CpktWay w[D3D8_CPKT_WAYS];
	uint8_t mru, pad[3];
};
/*
 * a hit's values from the front: the instance's world-view and projection, the
 * viewport (the target's pixels), the instance, the pass, the ZBIAS, the light
 * set's key, the fog's values and colour and the texture factor (as build_draw
 * makes them), the dry check's draw (0 none, 1 from a full reload, 2 as the
 * segment left GX), and the record's head the front filled hd from
 */
struct D3d8CpktIn {
	const float *wv;
	const float *proj;
	const uint32_t *vp;
	uint32_t inst, pass, zbias, dry;
	uint64_t lkey;
	float fog[3], fogcolor[4], tfactor[4];
	const struct GfxDraw *hd;
};
struct D3d8CpktFns {
	struct ZpTab *tab; /* the records' handles */
	/* the back end's switches' count (in the pass) */
	const uint32_t *epoch;
	/* the light set kept under lkey: its half, 0 or 1; -1 none */
	int (*set_half)(uint64_t lkey);
	int (*head)(void *rec,
		    /*
		     * the record's head (the packet's vertex, fragment, blend
		     * and depth keys) into hd; 0 none
		     */
		    struct GfxDraw *hd);
	/*
	 * the hit drawn; 1 drawn, 0 refused (the segment closed: the whole path
	 * draws it); a dry check's (in->dry): its state sent and read, the
	 * segment closed, 0 returned
	 */
	int (*run)(const struct GfxNative *g, void *rec,
		   const struct D3d8CpktIn *in);
	/*
	 * the whole path's next group: a capture armed (cap), its light set
	 * kept under lkey (or, cmp, compared), old the record the way named
	 * under the tag (the bind's conflict test); taken: after it, the
	 * record's handle (slot 0: none, *why the reason)
	 */
	void (*arm)(uint64_t lkey, int cap, int cmp, void *old);
	uint32_t (*taken)(uint32_t *gen, unsigned int *why);
	void (*exit)(unsigned int cause);
	/*
	 * the front's tables (the ways, the hit's packet, the dry check's
	 * copies): bytes zeroed, never given back (NULL: the heap's calloc).
	 * The back end's takes them from MEM1's arena where it lies idle
	 * (gfx_gx.c cpkt_mem)
	 */
	void *(*alloc)(size_t bytes);
};
/*
 * taken's why: none taken for the budget (armed again at the next miss), for
 * the group's own state (the device did not capture it, its list refused, the
 * palette gave it up: not armed again for 32 frames, z4neg's rule, twice that
 * at each refusal in a row), or for room: MEM2's floor, the store's cap or the
 * handles (not armed again for 8 frames, twice that at each in a row)
 */
enum {
	D3D8_CPKT_TOOK_NONE = 0,
	D3D8_CPKT_TOOK_LATER = 1,
	D3D8_CPKT_TOOK_OWN = 2,
	D3D8_CPKT_TOOK_ROOM = 3
};
void d3d8_cpkt_hook(const struct D3d8CpktFns *fns, uint32_t dry_every,
		    int timed, int log);
/* the lever cpkt: 1 the runtime, 0 the whole path; -1 not armed */
int d3d8_cpkt_set(int on);
int d3d8_cpkt_get(void);
/*
 * the palette groups (struct GfxNative.pal) on the runtime too (1, the
 * default), or the whole path for them (0: FFXI_GX_CPKT_PAL=0, the lever
 * cpktpal; counted as the gate "palette off")
 */
void d3d8_cpkt_palette(int on);
enum {
	/* (struct D3d8CpktFront.gate's "palette off") */
	/*
	 * ("light past 14": a light on at a slot V's structure word does not
	 * hold)
	 */
	D3D8_CPKT_GATE_PALETTE = 12,
	D3D8_CPKT_GATE_LIGHTS = 13
};
/*
 * a stage B group (d3d8_native_group's arguments) and the ways of its mesh's
 * segment; 1 given to the back end, 0 not drawn
 */
int d3d8_chars_group(const struct GfxNative *g, uint32_t draws, uint32_t verts,
		     void **ways);
struct D3d8CpktFront {
	uint64_t groups, hits, misses, ways_made, ways_bytes, bound, rebound,
		way_full;
	uint64_t gate[16]; /* the whole path by gate (d3d8_cpkt_gate_name) */
	uint64_t miss[8]; /* misses by reason (d3d8_cpkt_miss_name) */
	/* the back end refused a hit: [0] all, [1] of them a recapture armed */
	uint64_t refused[2];
	uint64_t rset_made, rset_moves, lkey_made, sets_unknown, inst_made;
	uint64_t neg_made, neg_skipped, cap_armed;
	uint64_t hit_ns, hit_n, whole_ns,
		/* the clock: hits (hook to return), the whole path's groups */
		whole_n;
	uint64_t hook_ns, run_ns,
		/*
		 * a hit's parts: the hook (to the run), the back end's run, the
		 * notes
		 */
		note_ns;
	uint64_t dry, dry_compared, dry_different, dry_rset_stale, dry_lkey;
	uint64_t pal_groups, pal_hits,
		/*
		 * the palette groups (struct GfxNative.pal): given, hits,
		 * misses
		 */
		pal_misses;
	/*
	 * a first sight with every way used this frame (no way taken from
	 * another group, no capture: "kept"); negative marks for room (MEM2's
	 * floor, the cap); the "scene" misses by what scene_note would do
	 * (d3d8_cpkt_scene_name); the hits whose notes counted draws after the
	 * scene's end ("late", scene_note's own count); the misses' front
	 * (gates to the whole path) clock; the hook's parts (the prelude and
	 * gates, the tag and its way, the record's checks and the scene's); the
	 * ways' memory (made, given back, bytes)
	 */
	uint64_t way_kept, neg_room, scene_why[8], late_hits;
	uint64_t miss_ns, miss_n, hook_gate_ns, hook_tag_ns, hook_rec_ns;
	uint64_t ways_live, ways_freed, ways_pool_bytes, front_bytes;
	char dry_first[200];
	uint32_t rset_ids;
};
/*
 * the "scene" misses' reasons (struct D3d8CpktFront.scene_why), NULL past the
 * last
 */
const char *d3d8_cpkt_scene_name(unsigned int i);
/*
 * a mesh's segment's ways given back (host/gxchars_core.c gxc_prog_free: they
 * come from the front's pool)
 */
void d3d8_cpkt_ways_free(void *ways);
void d3d8_cpkt_stats(struct D3d8CpktFront *out);
const char *d3d8_cpkt_gate_name(unsigned int i);
const char *d3d8_cpkt_miss_name(unsigned int i);
/*
 * (tests) the read set: its id now (made again where its generation moved), its
 * hash made fresh, the generation; mutations (a bit each: d3d8.c's CQM_*)
 */
void d3d8_cpkt_test_rset(uint32_t *gen, uint32_t *id, uint64_t *fresh,
			 uint64_t *cached);
void d3d8_cpkt_test_mutation(uint32_t bits);
/*
 * the front's frame moved on (the ways used this frame, the negative marks'
 * clock)
 */
void d3d8_cpkt_test_next_frame(void);
uint32_t d3d8_test_tss(uint32_t stage,
		       uint32_t type); /* (tests) the device's stage state */
const char *d3d8_zone4_hoist_why(
	unsigned int i); /* a refusal's name (i from 0), NULL past the last */
const char *d3d8_zone4_hoist_gate_why(
	unsigned int
		i); /* the gate behind a "gate" refusal, NULL past the last */
/*
 * for a host test: mutations (a bit each; see d3d8.c), and the device's
 * generations and hashes
 */
void d3d8_zone4_test_mutation(uint32_t bits);
void d3d8_zone4_test_state(uint32_t *rgen, uint64_t *rhash, uint64_t *lsig);
uint64_t d3d8_zone4_test_scene_sig(void);
void d3d8_zone4_test_scene_reset(
	void); /* (the same: the books and the sun's votes as at the start) */
/*
 * for a host test: the read set's generation, its id and hash now (made again
 * where it moved), and a texture object's generation; and the way's tag fields
 * of the draw now (V's two words)
 */
void d3d8_zone4_test_rset(uint32_t *zgen, uint32_t *id, uint64_t *hash);
uint64_t d3d8_zone4_test_rset_fresh(void);
uint32_t d3d8_zone4_test_texgen(uint32_t iface);
void d3d8_zone4_test_vword(uint32_t prim, uint32_t *v0, uint32_t *v1);
/*
 * the way's tag of the draw now, as d3d8_host_zone4_way makes it (V, the read
 * set's id, the stage-0 texture and buffer, the count, the stages' texture
 * generations; slot and rgen 0): the stage count, -1 past four stages (refused)
 */
int d3d8_zone4_test_tag(uint32_t prim, uint32_t count, struct ZpWay *out);

/*
 * --- the interface drawn natively into GX: d3d8.c's side of its crossings.
 * Built where the native way is (gx_nui.h NUI_BUILT: the Wii and its host
 * tests)
 */
struct D3d8NuiSeg {
	float u_vp[4]; /* the game's viewport (the vertices' mapping from) */
	uint32_t vp[6]; /* the target's (scale_to_target's: the mapping to) */
	/* the inherited state's identity (a recipe's key's) */
	uint32_t base_id;
	/*
	 * the depth guard watches: a z other than 0 goes today's way (it trips
	 * the guard)
	 */
	uint8_t zwatch;
	/* FFXI_UI_DIRECT's look applies (ui_draw past its first test) */
	uint8_t look;
	uint8_t menus,
		/*
		 * drawn into the menus (their surface, or their target held by
		 * a guard), into the back buffer
		 */
		into_bb;
	uint8_t dest_guard,
		/*
		 * the DESTALPHA guard and the menus' alpha-0 guard apply to
		 * this segment's quads
		 */
		alpha0_guard;
	/*
	 * the target is drawn larger (a render target's native size):
	 * point-sampled quads inset (inset_quad)
	 */
	uint8_t inset;
	int32_t zbias; /* ZBIAS (the depth's pull, d3d8_depth_bias's) */
};
struct D3d8NuiTex {
	void *gpu; /* gfx_gx.c's texture (NULL: none) */
	uint32_t width, height;
	uint8_t tall; /* taller than 1024: its v in one half (ub_quad's rule) */
	/*
	 * (gx_nui.c's) drawn in halves by the back end (gfx_gx.c's tall: a
	 * DXT's)
	 */
	uint8_t halves;
};
struct D3d8NuiFlags {
	uint8_t destalpha, alpha0,
		/*
		 * the state trips the DESTALPHA guard, the alpha-0 guard (not
		 * FFXI_UI_REVSUB's case)
		 */
		alpha0_guard;
	uint32_t alpha0_key; /* ui_draw's diagnostic key */
};
struct D3d8NuiStatsDc {
	uint64_t refused, segments, settles, settled_fields, base_new, inset;
};
struct NuiShadow;
void d3d8_nui_link(struct NuiShadow *sh);
/*
 * 0: the writers' stores made as ever this time (another holds the state's
 * touch)
 */
int d3d8_nui_load(struct NuiShadow *sh);
/*
 * the switch on: the thunks' pre-hook closes the native interface's period
 * first (registered once)
 */
void d3d8_nui_arm(void);
void d3d8_nui_close(
	void); /* the period and segment settled and closed now, if open */
int d3d8_nui_tex_last_ref(void);
int d3d8_nui_open(struct D3d8NuiSeg *seg);
void d3d8_nui_books(uint32_t quads, uint32_t alpha0, uint32_t destalpha);
int d3d8_nui_texture(uint32_t iface, struct D3d8NuiTex *out);
uint32_t d3d8_nui_inset(uint32_t data, uint32_t width, uint32_t height);
unsigned int d3d8_nui_recipe(int half, struct D3d8NuiFlags *f, void *out);
void d3d8_nui_fallback(uint32_t data);
void d3d8_nui_stats(struct D3d8NuiStatsDc *out);

/*
 * --- the zone natively into GX (host/zonegx.inc, FFXI_GX_ZONEGX=1): d3d8.c's
 * side of the crossings. The zone's body draws natively from the zone's start
 * to its end: a segment opened once (the gates, the target, the flushes, the
 * menus' and the probes' notes, the runtime's segment and the interface's
 * period closed, the pass interned, the back end's view), State owed the values
 * the body's per-submesh setters leave and the instances' world (settled once,
 * at the segment's close or wherever State is read: a cold make, the thunks'
 * pre-hook, the state's touch), the books (the counts, the scene's steady state
 * per draw in order) batched. Built where the native way is (NUI_BUILT: the Wii
 * and its host tests).
 */
struct D3d8ZgxOwe {
	uint32_t rs27, rs14, rs47, rs22, rs15, addru,
		addrv; /* the per-submesh and per-instance raster states */
	uint32_t tex0, vb; /* stage 0's texture, stream 0 (stride 36) */
	uint32_t world[16]; /* WORLD */
	uint32_t sun_slot,
		/* the sun's slot and its words (each submesh's SetLight) */
		sun[26];
	uint8_t has_world, has_tex, has_vb, has_sun;
};
struct D3d8ZgxSeg {
	/*
	 * the pass's identity: the State a material reads that the body does
	 * not set, interned
	 */
	uint32_t pass;
	uint8_t fog; /* FOGENABLE */
	uint8_t lit; /* LIGHTING */
	float view[16], proj[16];
	float vp[4];
	uint32_t sc[4];
};
enum {
	D3D8_ZGXE_OK = 0,
	/*
	 * the front's gates (a capture, a state block recording, the profile,
	 * another's touch...)
	 */
	D3D8_ZGXE_GATES,
	/* the target (a fade's rectangle, a shrunk or edge-noted target) */
	D3D8_ZGXE_TARGET,
	/* the menus' modes: a draw ui_draw could do more for */
	D3D8_ZGXE_MENUS,
	D3D8_ZGXE_STAGES, /* more than one stage enabled by the pass */
	/* the back end's view (not up, a diagnostic, the target not drawn) */
	D3D8_ZGXE_BACKEND,
	D3D8_ZGXE_PASS, /* no room for the pass's identity */
	D3D8_ZGXE_N
};
/* D3D8_ZGXE_OK opened, else why not (nothing changed but the closes above) */
int d3d8_zgx_open(struct D3d8ZgxSeg *seg);
int d3d8_zgx_live(
	void); /* the segment is open (no entry from elsewhere closed it) */
/*
 * closed here: State settled, the books made, GX's state unknown to the old
 * path
 */
void d3d8_zgx_close(void);
/*
 * the thunks' pre-hook (the segment closed at every entry of the game's), once
 */
void d3d8_zgx_arm(void);
void d3d8_zgx_owe(
	const struct D3d8ZgxOwe
		*o); /* what State is owed now (the sequence's values so far) */
/* the owed block (filled from State where nothing is owed), written in place */
struct D3d8ZgxOwe *d3d8_zgx_owed_block(void);
void d3d8_zgx_owe_mark(void); /* ... and marked owed */
/*
 * a store of the body's own made into State at once (the environment's and the
 * lamps': rare), the segment kept
 */
void d3d8_zgx_self(int on);
/*
 * a material made: State settled to the draw's values (`at`, the body's
 * sequence at this draw), the draw built, the back end's and the device's
 * derivation into `mat` (a WlD3d8ZgxMat); 0 made, else why not (the device's
 * WL_D3D8_ZGX_*, or 100+ d3d8.c's)
 */
unsigned int d3d8_zgx_make(const struct D3d8ZgxOwe *at, uint32_t prim,
			   uint32_t count, void *mat, int market);
void d3d8_zgx_market_enable(int on);
int d3d8_zgx_market_locked(uint32_t vb);
/*
 * the Z1 entry of a draw of buffer vb (its packet: valid until the next call),
 * NULL none (water, dynamic, not built)
 */
const struct GfxNative *d3d8_zgx_zone(uint32_t vb, uint32_t prim,
				      uint32_t count);
/*
 * stage 0's texture as a draw takes it (uploaded where written), NULL none or
 * one the native way does not take (*refused)
 */
void *d3d8_zgx_tex(uint32_t iface, int *refused);
/*
 * a draw's books owed: its class (bit 0 blended), its vertices, lit (the lit
 * vertices' count)
 */
void d3d8_zgx_book(uint8_t cls, uint32_t verts, int lit);
/*
 * the books owed made under State's lights now (before the body's lights move)
 */
void d3d8_zgx_books_flush(void);
/*
 * the oracle (FFXI_GX_ZONEGX_DRY=N): a draw's tuple from State (body's side,
 * after its stream's store), the books' snapshot
 */
struct D3d8ZgxTuple {
	uint32_t rs27, rs14, rs47, rs22, rs15, rs143, addru, addrv, vs, ps,
		tex0, vb, stride;
	uint32_t on; /* the eight lights' enables */
	uint32_t sun[26], sun2[26], ambient, fogcol, fogstart, fogend;
	uint32_t world[16];
};
void d3d8_zgx_tuple(struct D3d8ZgxTuple *t, uint32_t sun_slot,
		    uint32_t sun2_slot);
uint32_t d3d8_zgx_snap_bytes(void);
void d3d8_zgx_snap(void *out);
void d3d8_zgx_unsnap(const void *in);
int d3d8_zgx_snap_diff(const void *a, const void *b, char *what, size_t n);
struct D3d8ZgxStats {
	uint64_t opens, refused[D3D8_ZGXE_N], closes, closes_entry, settles,
		makes, made_refused, books, batches, batch_slow, flushes;
	uint64_t lmakes, lmade_refused;
};
void d3d8_zgx_stats(struct D3d8ZgxStats *out);
/*
 * the passes' identities kept a pass each, made as passes are met (16 at most):
 * ok (or NULL) asked before one is allocated, 0 refusing it (the segment
 * refused: the old way); the bytes they hold, how many, the refusals for room
 */
void d3d8_zgx_room_hook(int (*ok)(uint32_t bytes));
uint32_t d3d8_zgx_pass_bytes(uint32_t *passes, uint64_t *refused);
void d3d8_zgx_half(int half);
int d3d8_zgx_shaders_held(
	uint32_t vs,
	int ps); /* State holds the vertex shader and (ps) the pixel shader 0 */
/* what State is owed (or holds) of the body's per-submesh states */
void d3d8_zgx_owed(struct D3d8ZgxOwe *o);
void d3d8_zgx_fog_values(
	float v[3]); /* FOGSTART, FOGEND, FOGDENSITY as State holds them */
uint32_t d3d8_zgx_fog_color(void); /* FOGCOLOR */
void d3d8_zgx_wv(
	const uint32_t world[16],
	/* the world-view build_draw makes of a world and State's VIEW */
	float wv[16]);
/*
 * a light set's key: State's enabled lights (the sun's slot the words given),
 * AMBIENT, NORMALIZENORMALS, VIEW and PROJECTION (the set's lights are the
 * camera's), the pass's identity
 */
uint64_t d3d8_zgx_lights_key(uint32_t sun_slot, const uint32_t *sun,
			     uint32_t pass);
/*
 * (zonegx 3) the same inputs by words in two 32-bit lanes: VIEW, PROJECTION and
 * the pass's identity hashed once a segment (its seed: neither moves inside
 * one), each enabled light's slot and words after it
 */
uint64_t d3d8_zgx_view_seed(uint32_t pass);
uint64_t d3d8_zgx_lights_key_seeded(uint32_t sun_slot, const uint32_t *sun,
				    uint64_t seed);
/*
 * (zonegx 2) a light set made alone (the light step of d3d8_zgx_make for the
 * instance's world-view, State's lights): the mat's light set's fields; 0 made,
 * else why not. The Z1 entry's packet of a kept entry (the plan's, under an
 * unchanged zone cache generation)
 */
unsigned int d3d8_zgx_lmake(const struct D3d8ZgxOwe *at, uint32_t prim,
			    uint32_t count, const float wv[16], void *mat);
/* the last native draw's lit half (the device's belief at the close) */
const struct GfxNative *d3d8_zgx_zone_of(const void *owner);
#endif
