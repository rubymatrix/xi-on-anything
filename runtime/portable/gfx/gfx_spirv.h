/*
 * Turns gfx_hlsl.c's HLSL into SPIR-V for the Android Vulkan back end
 * (gfx_vulkan.cpp). Rebinds resources to fixed bindings in one descriptor set
 * and compiles with glslang.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
	GFX_SPIRV_SET = 0,
	GFX_SPIRV_STREAM0 = 0, /* four storage buffers, bindings 0..3 */
	GFX_SPIRV_U = 4, /* GfxU or utility OU, uniform buffer */
	GFX_SPIRV_TEXTURE2D = 8, /* eight sampled images */
	GFX_SPIRV_TEXTURECUBE = 9, /* eight sampled images */
	GFX_SPIRV_SAMPLER = 10, /* eight samplers */
	GFX_SPIRV_TEXTURE_COUNT = 8,
};
/* Adapts the generated SM 5.1 HLSL. Returns a malloc'd result, or NULL. */
char *gfx_spirv_source(const char *source);
/*
 * Compiles one entry point; vertex != 0 means VS, else FS. *words is malloc'd;
 * the caller frees it. Returns 1 on success, or 0 after printing a diagnostic
 * to stderr. Does no Y flip, so use a negative-height viewport. Thread safe.
 */
int gfx_spirv_compile(const char *source, const char *entry, int vertex,
		      uint32_t **words, size_t *word_count);
#ifdef __cplusplus
}
#endif
