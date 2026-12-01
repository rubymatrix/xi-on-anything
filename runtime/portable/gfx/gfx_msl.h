/*
 * Shader generation for the back ends (gfx_msl.c, gfx_msl_shaders.c). Writes
 * Metal Shading Language for gfx_metal.m and the same functions in other
 * dialects for the other back ends.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../gfx.h"

typedef struct Sb {
	char *s;
	size_t len, cap;
	int glsl; /* the dialect being written: 0 MSL, 1 Vulkan GLSL, 2 WGSL (WebGPU), 3 OpenGL GLSL, 4 deko3d GLSL */
} Sb;

#if defined(__GNUC__) || defined(__clang__)
void sb_printf(Sb *b, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
#else
void sb_printf(Sb *b, const char *fmt, ...);
#endif

/*
 * Source of one library with vs_main and fs_main for a key pair. NULL when a
 * shader uses something the translator does not know. Malloc'd; the caller
 * frees it.
 */
char *gfx_msl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		       const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/*
 * The same as GLSL 4.50 for Vulkan. One text holds both stages: the vertex
 * function under #ifdef GFX_VS, the fragment function under #ifdef GFX_FS. No
 * #version line; the back end adds it and the define.
 *
 * Bindings, all in set 0 (gfx_vulkan.c pushes them per draw):
 *   0      uniforms (U)
 *   1-4    vertex streams (storage buffers of words)
 *   5      shadow matrix
 *   8-15   texture stages 0-7 (combined image samplers)
 *   16     water uniforms
 *   17-18  water's copies of the color and depth targets
 * For ray tracing capture (GfxVsKey.shadow 2): 6 the corners written, 7 where
 * and how (a uvec4), 19 the indices (storage buffers).
 */
char *gfx_glsl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
			const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/*
 * The same as GLSL 4.30 core for OpenGL (gfx_gl.c). Differences from Vulkan:
 * - No descriptor sets. Binding numbers stay the same, since uniform
 *   blocks and texture units are separate name spaces in GL.
 * - Vertex streams are texture buffers of words (usamplerBuffer, units
 *   1-4), not storage buffers.
 * - The interface block matches by name, not location.
 * - Uses gl_VertexID.
 * - Clip space becomes GL's. y is negated so row 0 of every texture and
 *   target is D3D's top row. z maps from 0..1 to -1..1 unless the back end
 *   defines GFX_GL_CLIP01 (glClipControl).
 * No #version line; the back end adds it and GFX_VS or GFX_FS.
 */
char *gfx_gl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		      const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/*
 * The same for deko3d (gfx_deko3d.c, compiled by uam). Differences from OpenGL:
 * the interface block is at location 0, since uam compiles each stage alone and
 * cannot match blocks by name. Clip space stays as D3D's (y up, z 0..1,
 * upper-left origin), which are deko3d's defaults. No #version line; the back
 * end adds "#version 460" and GFX_VS or GFX_FS.
 */
char *gfx_dk_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		      const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/*
 * The same as WGSL for WebGPU (gfx_webgpu.c): one module with vs_main and
 * fs_main. Bindings, all in group 0: 0 uniforms, 1-4 vertex streams (read-only
 * storage), 5 shadow matrix, 8-15 stage textures, 24-31 their samplers. Water
 * and the sun shadow pass are not written yet; a key asking for water draws
 * without it.
 */
char *gfx_wgsl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
			const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/*
 * Pieces shared by the translators (gfx_msl.c): the vertex function's start
 * (signature, v# fetched from the streams), sampling a texture stage at coord,
 * and a per-component select that picks b where cond holds, else a (MSL select,
 * GLSL mix over a bvec4).
 */
void gfx_msl_vs_begin(Sb *b, const GfxVsKey *k);
void gfx_msl_sample(char *out, size_t n, const Sb *b, unsigned stage,
		    const char *coord);
void gfx_msl_select(char *out, size_t n, const Sb *b, const char *a,
		    const char *bv, const char *x, const char *op,
		    const char *y);

/*
 * Translate vs.1.0/1.1 and ps.1.0-1.4 token streams into function bodies (after
 * the signature, before the fragment tail that reads r0). Returns 0 when the
 * shader cannot be translated.
 */
int gfx_msl_vs1(Sb *b, const GfxVsKey *k, const uint32_t *tokens);
/* Vertex function parameters after the streams, and its end (shadow matrix). */
void gfx_msl_vs_params(Sb *b, const GfxVsKey *k);
void gfx_msl_vs_return(Sb *b, const GfxVsKey *k);
int gfx_msl_ps1(Sb *b, const GfxFsKey *k, const uint32_t *tokens);
