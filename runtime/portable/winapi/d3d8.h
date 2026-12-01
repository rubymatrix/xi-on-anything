/* Direct3D 8 for 64-bit hosts (d3d8.c): the D3D8 front end the Metal renderer goes under. */
#pragma once
#include <stdint.h>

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
/* The back buffer's size (0x0 before the device exists). */
void d3d8_backbuffer_size(uint32_t *w, uint32_t *h);
/* The device's current transform (D3DTS_*) and render state as the game last set them (read only;
 * the addon host's Direct3D for addons): 0 before the device exists. */
int d3d8_get_transform(uint32_t ts, float m[16]);
int d3d8_get_render_state(uint32_t rs, uint32_t *v);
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
