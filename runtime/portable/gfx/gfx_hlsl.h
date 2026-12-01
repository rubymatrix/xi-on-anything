/*
 * HLSL generation for the Direct3D 12 and 11 back ends (gfx_hlsl.c,
 * gfx_hlsl_shaders.c). Same keys and token streams as gfx_msl.h, emitted as
 * Shader Model 5.1 or 5.0.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../gfx.h"

typedef struct Sb {
	char *s;
	size_t len, cap;
} Sb;

/* gfx_msl.c has an sb_printf of its own, and the Windows host links both. */
#define sb_printf gfx_hlsl_sb_printf
void sb_printf(Sb *b, const char *fmt, ...);

/*
 * Source with vs_main and fs_main for a key pair. NULL when a shader uses
 * something the translator does not know. Malloc'd; the caller frees it.
 * slots 0: Shader Model 5.1 with heap indices (Direct3D 12). 1: Shader Model
 * 5.0 with a slot per stage (Direct3D 11, gfx_d3d11.c).
 */
char *gfx_hlsl_generate(const GfxVsKey *vk, const GfxFsKey *fk,
			const uint32_t *vs_tokens, const uint32_t *ps_tokens,
			int slots);

/*
 * Translate vs.1.0/1.1 and ps.1.0-1.3 token streams into function bodies (after
 * the signature, before the fragment tail that reads r0). Returns 0 when the
 * shader cannot be translated.
 */
int gfx_hlsl_vs1(Sb *b, const GfxVsKey *k, const uint32_t *tokens);
int gfx_hlsl_ps1(Sb *b, const GfxFsKey *k, const uint32_t *tokens);

/* Utility shaders every device needs: present, and the frame-rate overlay. */
extern const char gfx_hlsl_util[];
extern const char gfx_hlsl_overlay[];
/* Scene effect passes: fx_vs and one function per pass. */
extern const char gfx_hlsl_fx[];
