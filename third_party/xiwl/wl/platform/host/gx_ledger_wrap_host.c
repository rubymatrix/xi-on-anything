// SPDX-License-Identifier: MIT
// The GX state ledger's host feed, its calls (gx_ledger.h, host/gx_ledger_host.c): the direct layer's setters and the
// TEV's apply wrapped (the linker's --wrap, wl/platform's CMakeLists.txt), each telling the ledger the slots it set as
// set by whoever runs then, whatever their value. Apart from gx_ledger_host.c so that a program linked without the
// wraps (a test's own link) pulls in none of them.
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_ledger.h"
#include "wl/platform/host/gx_ledger_host.h"
#include "wl/platform/tev.h"

#define ON wl_gx_ledger_active

void __real_wl_gx_direct_begin(void);
void __wrap_wl_gx_direct_begin(void);
void __wrap_wl_gx_direct_begin(void) {
    __real_wl_gx_direct_begin();
    if (ON) {
        wl_gx_ledger_host_matrix_read(true);
        wl_gx_ledger_host_texgens_read(true, 8);
    }
}

void __real_wl_gx_direct_layout(const WlGxDirectLayout *layout);
void __wrap_wl_gx_direct_layout(const WlGxDirectLayout *layout);
void __wrap_wl_gx_direct_layout(const WlGxDirectLayout *layout) {
    __real_wl_gx_direct_layout(layout);
    if (ON) {
        wl_gx_ledger_host_layout_read(true);
    }
}

void __real_wl_gx_direct_array(unsigned attribute, const void *data, uint32_t stride);
void __wrap_wl_gx_direct_array(unsigned attribute, const void *data, uint32_t stride);
void __wrap_wl_gx_direct_array(unsigned attribute, const void *data, uint32_t stride) {
    __real_wl_gx_direct_array(attribute, data, stride);
    if (ON) {
        wl_gx_ledger_host_arrays_read(true);
    }
}

void __real_wl_gx_direct_array_words(unsigned attribute, const void *data, uint32_t stride);
void __wrap_wl_gx_direct_array_words(unsigned attribute, const void *data, uint32_t stride);
void __wrap_wl_gx_direct_array_words(unsigned attribute, const void *data, uint32_t stride) {
    __real_wl_gx_direct_array_words(attribute, data, stride);
    if (ON) {
        wl_gx_ledger_host_arrays_read(true);
    }
}

void __real_wl_gx_direct_lighting(const WlGxDirectLighting *lighting);
void __wrap_wl_gx_direct_lighting(const WlGxDirectLighting *lighting);
void __wrap_wl_gx_direct_lighting(const WlGxDirectLighting *lighting) {
    __real_wl_gx_direct_lighting(lighting);
    if (ON) {
        wl_gx_ledger_host_lighting_read(true);
    }
}

void __real_wl_gx_direct_position_matrix(const float m[3][4]);
void __wrap_wl_gx_direct_position_matrix(const float m[3][4]);
void __wrap_wl_gx_direct_position_matrix(const float m[3][4]) {
    __real_wl_gx_direct_position_matrix(m);
    if (ON) {
        wl_gx_ledger_host_matrix_read(true);
    }
}

void __real_wl_gx_direct_texgen(unsigned n, WlGxDirectTexSource source, const float m[2][4]);
void __wrap_wl_gx_direct_texgen(unsigned n, WlGxDirectTexSource source, const float m[2][4]);
void __wrap_wl_gx_direct_texgen(unsigned n, WlGxDirectTexSource source, const float m[2][4]) {
    __real_wl_gx_direct_texgen(n, source, m);
    if (ON) {
        wl_gx_ledger_host_texgens_read(true, n);
    }
}

void __real_wl_gx_direct_projection(const float m[4][4], bool orthographic);
void __wrap_wl_gx_direct_projection(const float m[4][4], bool orthographic);
void __wrap_wl_gx_direct_projection(const float m[4][4], bool orthographic) {
    __real_wl_gx_direct_projection(m, orthographic);
    if (ON) {
        wl_gx_ledger_host_projection_read(true);
    }
}

void __real_wl_gx_direct_viewport(float x, float y, float w, float h);
void __wrap_wl_gx_direct_viewport(float x, float y, float w, float h);
void __wrap_wl_gx_direct_viewport(float x, float y, float w, float h) {
    __real_wl_gx_direct_viewport(x, y, w, h);
    if (ON) {
        wl_gx_ledger_host_viewport_read(true);
    }
}

void __real_wl_gx_direct_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void __wrap_wl_gx_direct_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void __wrap_wl_gx_direct_scissor(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    __real_wl_gx_direct_scissor(x, y, w, h);
    if (ON) {
        wl_gx_ledger_host_scissor_read(true);
    }
}

void __real_wl_gx_direct_blend(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination);
void __wrap_wl_gx_direct_blend(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination);
void __wrap_wl_gx_direct_blend(WlGxBlendMode mode, WlGxBlendFactor source, WlGxBlendFactor destination) {
    __real_wl_gx_direct_blend(mode, source, destination);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 1u);
    }
}

void __real_wl_gx_direct_zmode(bool test, WlGxCompare func, bool write);
void __wrap_wl_gx_direct_zmode(bool test, WlGxCompare func, bool write);
void __wrap_wl_gx_direct_zmode(bool test, WlGxCompare func, bool write) {
    __real_wl_gx_direct_zmode(test, func, write);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 2u);
    }
}

void __real_wl_gx_direct_zcompare_early(bool early);
void __wrap_wl_gx_direct_zcompare_early(bool early);
void __wrap_wl_gx_direct_zcompare_early(bool early) {
    __real_wl_gx_direct_zcompare_early(early);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 4u);
    }
}

void __real_wl_gx_direct_alpha_compare(WlGxCompare func, uint8_t ref);
void __wrap_wl_gx_direct_alpha_compare(WlGxCompare func, uint8_t ref);
void __wrap_wl_gx_direct_alpha_compare(WlGxCompare func, uint8_t ref) {
    __real_wl_gx_direct_alpha_compare(func, ref);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 8u);
    }
}

void __real_wl_gx_direct_color_update(bool color, bool alpha);
void __wrap_wl_gx_direct_color_update(bool color, bool alpha);
void __wrap_wl_gx_direct_color_update(bool color, bool alpha) {
    __real_wl_gx_direct_color_update(color, alpha);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 16u);
    }
}

void __real_wl_gx_direct_cull(WlGxCull cull);
void __wrap_wl_gx_direct_cull(WlGxCull cull);
void __wrap_wl_gx_direct_cull(WlGxCull cull) {
    __real_wl_gx_direct_cull(cull);
    if (ON) {
        wl_gx_ledger_host_raster_read(true, 32u);
    }
}

void __real_wl_gx_direct_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler,
                                 const WlGxTlut *tlut);
void __wrap_wl_gx_direct_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler,
                                 const WlGxTlut *tlut);
void __wrap_wl_gx_direct_texture(uint32_t map, const WlGxTexObj *tex, const WlGxSampler *sampler,
                                 const WlGxTlut *tlut) {
    __real_wl_gx_direct_texture(map, tex, sampler, tlut);
    if (ON) {
        wl_gx_ledger_host_maps_read(true, 8); // (a map's texture may move to another: gx_shadow.h's maps as a cache)
    }
}

void __real_wl_tev_apply_unchecked_ex(const WlTevProgram *p, uint32_t flags);
void __wrap_wl_tev_apply_unchecked_ex(const WlTevProgram *p, uint32_t flags);
void __wrap_wl_tev_apply_unchecked_ex(const WlTevProgram *p, uint32_t flags) {
    __real_wl_tev_apply_unchecked_ex(p, flags);
    if (ON) {
        wl_gx_ledger_host_tev_read(true);
    }
}
