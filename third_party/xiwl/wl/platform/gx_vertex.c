// SPDX-License-Identifier: MIT
// A vertex's bytes as GX_Begin sends it, and the descriptor GX misreads (gx_direct.h): no hardware,
// so the Wii's flush (wii/gx_flush_wii.c) and the tests share them.
#include <string.h>

#include "wl/platform/gx_direct.h"

uint8_t wl_gx_attribute_bytes(uint32_t attribute, uint32_t count, uint32_t type) {
    // (GX_U8, GX_S8, GX_U16, GX_S16, GX_F32; GX_RGB565 to GX_RGBA8)
    static const uint8_t component_bytes[5] = {1, 1, 2, 2, 4};
    static const uint8_t color_bytes[6] = {2, 3, 4, 2, 3, 4};

    if (attribute == WL_GX_VA_CLR0 || attribute == WL_GX_VA_CLR1) {
        return type < 6 ? color_bytes[type] : 0;
    }
    if (type >= 5) {
        return 0;
    }
    if (attribute == WL_GX_VA_POS) {
        return (uint8_t)((count == WL_GX_COUNT_POS_XY ? 2 : 3) * component_bytes[type]);
    }
    if (attribute == WL_GX_VA_NRM) {
        return count == WL_GX_COUNT_NRM_XYZ ? (uint8_t)(3 * component_bytes[type]) : 0;
    }
    if (attribute >= WL_GX_VA_TEX0 && attribute <= WL_GX_VA_TEX7) {
        return (uint8_t)((count == WL_GX_COUNT_TEX_S ? 1 : 2) * component_bytes[type]);
    }
    return 0;
}

uint32_t wl_gx_vertex_bytes(const WlGxVtxDesc *desc, unsigned count,
                            const uint8_t bytes[WL_GX_VA_ATTRIBUTES]) {
    uint32_t total = 0;
    unsigned i;

    for (i = 0; i < count && desc[i].attr != WL_GX_VA_END; i++) {
        uint8_t attribute = desc[i].attr, type = desc[i].type;

        if (type == WL_GX_IN_NONE) {
            continue;
        }
        // (a matrix index is a byte; an index one or two)
        if (attribute <= WL_GX_VA_TEX7MTXIDX || type == WL_GX_IN_INDEX8) {
            total += 1;
        } else if (type == WL_GX_IN_INDEX16) {
            total += 2;
        } else if (attribute < WL_GX_VA_ATTRIBUTES && bytes[attribute] != 0) {
            total += bytes[attribute];
        } else {
            return 0;
        }
    }
    return total;
}

bool wl_gx_vertex_shape_ok(const WlGxVtxDesc *desc, unsigned count) {
    unsigned i, others = 0;
    bool position = false, matrices = false;

    for (i = 0; i < count && desc[i].attr != WL_GX_VA_END; i++) {
        if (desc[i].type == WL_GX_IN_NONE) {
            continue;
        }
        if (desc[i].attr <= WL_GX_VA_TEX7MTXIDX) {
            matrices = true;
        } else if (desc[i].attr == WL_GX_VA_POS) {
            position = true;
        } else {
            others++;
        }
    }
    return !position || !matrices || others != 0;
}

// (a slot as gx_direct_wii.c's wl_gx_direct_layout sets it, in GX's order: an index, or its words after
// the words before it)
static void descriptor_slot(WlGxDirectDescriptor *out, const WlGxDirectLayout *layout, unsigned slot,
                            unsigned attribute, uint8_t words) {
    out->words[slot] = words;
    if (layout->indexed & (1u << attribute)) {
        out->input[slot] = WL_GX_IN_INDEX16;
        out->order[out->order_count++] = 0;
        return;
    }
    out->input[slot] = WL_GX_IN_DIRECT;
    if (out->order_count != 0 && out->order[out->order_count - 1u] != 0) {
        out->order[out->order_count - 1u] = (uint8_t)(out->order[out->order_count - 1u] + words);
    } else {
        out->order[out->order_count++] = words;
    }
}

void wl_gx_direct_descriptor(const WlGxDirectLayout *layout, bool gaps, WlGxDirectDescriptor *out) {
    unsigned n, projected = layout->lit ? 1u : 0u, inputs = 0;

    memset(out, 0, sizeof *out);
    out->matrix_index = layout->matrix_index != 0;
    out->texmatrix_index = layout->matrix_index != 0 && layout->texcoords_normal_sphere != 0;
    descriptor_slot(out, layout, WL_GX_DIRECT_ARRAY_POSITION, WL_GX_DIRECT_ARRAY_POSITION, 3);
    // (a lit layout's normal and the projected coordinates: the normal's three numbers, or the normal,
    // binormal and tangent's nine at one index)
    for (n = 0; n < 8; n++) {
        projected += (layout->texcoords_projected >> n) & 1u;
    }
    if (projected != 0) {
        descriptor_slot(out, layout, WL_GX_DIRECT_ARRAY_NORMAL, WL_GX_DIRECT_ARRAY_NORMAL, projected == 1u ? 3 : 9);
    }
    for (n = 0; n < 2u; n++) {
        if (layout->colors > n && !(layout->colors_register & (1u << n))) {
            descriptor_slot(out, layout, WL_GX_DIRECT_ARRAY_COLOR0 + n, WL_GX_DIRECT_ARRAY_COLOR0 + n, 1);
        }
    }
    // (a projected coordinate is made from the normal's group: no slot of its own)
    for (n = 0; n < 8; n++) {
        bool sent = (layout->texcoords & (1u << n)) != 0;

        out->tex_slot[n] = (uint8_t)(gaps || !sent ? n : inputs);
        inputs += sent ? 1u : 0u;
        if (sent && !(layout->texcoords_projected & (1u << n))) {
            descriptor_slot(out, layout, WL_GX_DIRECT_ARRAY_TEXCOORD0 + out->tex_slot[n],
                            WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, (layout->texcoord_s & (1u << n)) ? 1 : 2);
        }
    }
}

unsigned wl_gx_direct_array_slot(const WlGxDirectDescriptor *desc, unsigned attribute) {
    if (attribute >= WL_GX_DIRECT_ARRAY_TEXCOORD0 && attribute < WL_GX_DIRECT_ARRAY_TEXCOORD0 + 8u) {
        return WL_GX_DIRECT_ARRAY_TEXCOORD0 + desc->tex_slot[attribute - WL_GX_DIRECT_ARRAY_TEXCOORD0];
    }
    return attribute;
}
