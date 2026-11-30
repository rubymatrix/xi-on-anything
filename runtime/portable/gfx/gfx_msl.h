/* Shader generation for the back ends (gfx_msl.c, gfx_msl_shaders.c): Metal Shading Language for
 * Metal (gfx_metal.m), and the same functions as Vulkan GLSL for Vulkan (gfx_vulkan.c). */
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

/* The source of one library holding vs_main and fs_main for a key pair, or NULL when a shader
 * uses something the translator does not know (malloc'd; the caller frees). */
char *gfx_msl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		       const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/* The same as GLSL 4.50 for Vulkan: one text with both stages, the vertex function under
 * #ifdef GFX_VS and the fragment function under #ifdef GFX_FS, with no #version line (the back end
 * adds it and the define). The bindings, all in set 0 (gfx_vulkan.c pushes them per draw):
 *   0 the uniforms (U), 1-4 the vertex streams (storage buffers of words), 5 the shadow matrix,
 *   8-15 texture stages 0-7 (combined image samplers), 16 the water's uniforms, 17 and 18 its
 *   copies of the color and depth targets; captured for ray tracing (GfxVsKey.shadow 2), 6 the corners
 *   written, 7 where and how (a uvec4), 19 the indices (storage buffers). */
char *gfx_glsl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
			const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/* The same as GLSL 4.30 core for OpenGL (gfx_gl.c): Vulkan's text with GL's differences - no
 * descriptor sets (the same binding numbers: uniform blocks and texture units are separate name spaces
 * in GL), the vertex streams as texture buffers of words (usamplerBuffer, texture units 1-4) rather than
 * storage buffers, the interface block matched by name rather than location,
 * gl_VertexID, and clip space turned into GL's: y negated, so that row 0 of every texture and target
 * is D3D's top row, and z from D3D's 0..1 to GL's -1..1 unless the back end defines GFX_GL_CLIP01
 * (glClipControl). No #version line; the back end adds it and GFX_VS or GFX_FS. */
char *gfx_gl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		      const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/* The same for deko3d (gfx_deko3d.c, compiled by uam): OpenGL's text with its differences - the interface block
 * at location 0 (uam compiles each stage alone, nothing matches blocks by name), and clip space left as D3D's (y
 * up, z 0..1, the upper-left origin: deko3d's defaults). No #version line; the back end adds "#version 460" and
 * GFX_VS or GFX_FS, and compiles each stage on its own. */
char *gfx_dk_generate(const GfxVsKey *vk, const GfxFsKey *fk,
		      const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/* The same as WGSL for WebGPU (gfx_webgpu.c): one module with vs_main and fs_main. Bindings, all
 * in group 0: 0 the uniforms, 1-4 the vertex streams (storage, read), 5 the shadow matrix, 8-15 the
 * stages' textures and 24-31 their samplers. The water and the sun's shadow pass are not written yet
 * (a key asking for water is drawn without it). */
char *gfx_wgsl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
			const uint32_t *vs_tokens, const uint32_t *ps_tokens);

/* The pieces both translators share (gfx_msl.c): the vertex function's start (signature, v#
 * fetched from the streams), a texture stage sampled at coord, and a per-component compare that
 * picks b where cond holds else a (MSL select, GLSL mix over a bvec4). */
void gfx_msl_vs_begin(Sb *b, const GfxVsKey *k);
void gfx_msl_sample(char *out, size_t n, const Sb *b, unsigned stage,
		    const char *coord);
void gfx_msl_select(char *out, size_t n, const Sb *b, const char *a,
		    const char *bv, const char *x, const char *op,
		    const char *y);

/* vs.1.0/1.1 and ps.1.0-1.4 token streams: the function bodies (after the signature, before the
 * fragment tail, which reads r0). 0 when the shader cannot be translated. */
int gfx_msl_vs1(Sb *b, const GfxVsKey *k, const uint32_t *tokens);
/* The vertex function's parameters after the streams, and its end (the shadow pass's matrix). */
void gfx_msl_vs_params(Sb *b, const GfxVsKey *k);
void gfx_msl_vs_return(Sb *b, const GfxVsKey *k);
int gfx_msl_ps1(Sb *b, const GfxFsKey *k, const uint32_t *tokens);
