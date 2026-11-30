// SPDX-License-Identifier: MIT
// The transform unit's flush over libogc (gx_direct.h): its state, and the flush for a renderer's
// own vertex formats. Adapted from CC0 code (xf_flush_after, vertex_format,
// vertex_bytes, gx_flush_pending, gx_begin). It calls libogc's GX alone, so a renderer's host
// harness over a stand-in of GX links it as it is.
#include <ogc/gx.h>
#include <stddef.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/wii/gx_flush_wii.h"

#define XF_FLUSH_VERTICES 8
#define FORMAT_SET 0x80u

_Static_assert(WL_GX_VA_TEX7MTXIDX == GX_VA_TEX7MTXIDX && WL_GX_VA_POS == GX_VA_POS &&
                   WL_GX_VA_NRM == GX_VA_NRM && WL_GX_VA_CLR0 == GX_VA_CLR0 &&
                   WL_GX_VA_CLR1 == GX_VA_CLR1 && WL_GX_VA_TEX0 == GX_VA_TEX0 &&
                   WL_GX_VA_TEX7 == GX_VA_TEX7 && WL_GX_VA_ATTRIBUTES == GX_VA_MAXATTR &&
                   WL_GX_VA_END == GX_VA_NULL,
               "vertex attributes are GX's");
_Static_assert(WL_GX_IN_NONE == GX_NONE && WL_GX_IN_DIRECT == GX_DIRECT &&
                   WL_GX_IN_INDEX8 == GX_INDEX8 && WL_GX_IN_INDEX16 == GX_INDEX16,
               "vertex inputs are GX's");
_Static_assert(WL_GX_TYPE_U8 == GX_U8 && WL_GX_TYPE_S16 == GX_S16 && WL_GX_TYPE_F32 == GX_F32 &&
                   WL_GX_COUNT_POS_XY == GX_POS_XY && WL_GX_COUNT_POS_XYZ == GX_POS_XYZ &&
                   WL_GX_COUNT_NRM_XYZ == GX_NRM_XYZ && WL_GX_COUNT_TEX_S == GX_TEX_S,
               "vertex formats are GX's");
_Static_assert(sizeof(GXVtxDesc) == sizeof(WlGxVtxDesc) &&
                   offsetof(GXVtxDesc, attr) == offsetof(WlGxVtxDesc, attr) &&
                   offsetof(GXVtxDesc, type) == offsetof(WlGxVtxDesc, type),
               "a descriptor entry is its attribute and input, a byte each");

static struct {
    bool due, off, safe;
    uint32_t flushes;
    // each attribute's format, by vertex format, as wl_gx_direct_vertex_format set it: its count
    // and type as they are (FORMAT_SET | count << 4 | type; 0: not set through it), sized only for
    // a flush, which is rare, where a format may be set before every draw
    uint8_t formats[8][WL_GX_VA_ATTRIBUTES];
} f;

void wl_gx_direct_flush_after(void) {
    f.due = true;
}

void wl_gx_direct_set_xf_flush(bool on) {
    f.off = !on;
}

void wl_gx_direct_set_xf_flush_safe(bool on) {
    f.safe = on;
}

bool wl_gx_flush_wii_safe(void) {
    return f.safe;
}

bool wl_gx_flush_wii_pending(void) {
    return f.due && !f.off;
}

bool wl_gx_flush_wii_off(void) {
    return f.off;
}

// (mem_wii.c's, platform.h; weak: a renderer's harness over a stand-in of GX links no wl/platform memory)
void wl_gpu_buffer_sync(void) __attribute__((weak));

bool wl_gx_flush_wii_take(void) {
    bool send = f.due && !f.off;

    // (every primitive passes here before its commands, the flush's strip and GX_Begin: the sync owed
    // by the buffers committed without one is paid before the GPU may read them, platform.h)
    if (wl_gpu_buffer_sync != NULL) {
        wl_gpu_buffer_sync();
    }

    f.due = false;
    return send;
}

void wl_gx_flush_wii_count(void) {
    f.flushes++;
}

uint32_t wl_gx_direct_flushes(void) {
    return f.flushes;
}

void wl_gx_direct_vertex_format(uint8_t format, uint32_t attribute, uint32_t count, uint32_t type,
                                uint32_t frac) {
    GX_SetVtxAttrFmt(format, attribute, count, type, frac);
    if (attribute < WL_GX_VA_ATTRIBUTES) {
        f.formats[format & 7u][attribute] =
            (uint8_t)(FORMAT_SET | (count & 7u) << 4 | (type & 15u));
    }
}

// the bytes of each attribute of a vertex format, as set
static void format_bytes(uint8_t format, uint8_t bytes[WL_GX_VA_ATTRIBUTES]) {
    unsigned attribute;

    for (attribute = 0; attribute < WL_GX_VA_ATTRIBUTES; attribute++) {
        uint8_t set = f.formats[format & 7u][attribute];

        bytes[attribute] =
            set != 0 ? wl_gx_attribute_bytes(attribute, (set >> 4) & 7u, set & 15u) : 0;
    }
}

// the descriptor as GX_Begin will send it, libogc's own record of it (read in place: an entry of
// either is its attribute and input, a byte each; this is before every primitive of a renderer that
// checks its descriptors)
typedef union {
    GXVtxDesc gx[GX_MAX_VTXDESC_LISTSIZE];
    WlGxVtxDesc wl[GX_MAX_VTXDESC_LISTSIZE];
} Descriptor;

uint32_t wl_gx_direct_vertex_bytes(uint8_t format) {
    Descriptor list;
    uint8_t bytes[WL_GX_VA_ATTRIBUTES];

    GX_GetVtxDescv(list.gx);
    format_bytes(format, bytes);
    return wl_gx_vertex_bytes(list.wl, GX_MAX_VTXDESC_LISTSIZE, bytes);
}

bool wl_gx_direct_vertex_shape_ok(void) {
    Descriptor list;

    GX_GetVtxDescv(list.gx);
    return wl_gx_vertex_shape_ok(list.wl, GX_MAX_VTXDESC_LISTSIZE);
}

WlGxFlushResult wl_gx_direct_flush_pending(uint8_t format) {
    unsigned long bytes;

    if (!wl_gx_flush_wii_take()) {
        return WL_GX_FLUSH_NOT_DUE;
    }
    bytes = (unsigned long)wl_gx_direct_vertex_bytes(format) * XF_FLUSH_VERTICES;
    if (bytes == 0) {
        return WL_GX_FLUSH_SIZE_UNKNOWN;
    }
    // (zeros, a word at a time and then bytes: all one point, which draws nothing)
    GX_Begin(GX_TRIANGLESTRIP, format, XF_FLUSH_VERTICES);
    for (; bytes >= 4; bytes -= 4) {
        GX_Color1u32(0);
    }
    for (; bytes != 0; bytes--) {
        GX_Position1x8(0);
    }
    GX_End();
    f.flushes++;
    return WL_GX_FLUSH_SENT;
}

// (tev_wii.c's, gx_shadow.h; weak: this file's test links no TEV)
void wl_tev_maps_follow(void) __attribute__((weak));

void wl_gx_direct_begin_format(uint8_t gx_primitive, uint8_t format, uint16_t count) {
    if (count == 0) {
        return; // (GX's command of no vertices: never sent)
    }
    if (wl_tev_maps_follow != NULL) {
        wl_tev_maps_follow(); // (the stages read the maps their textures went to: gx_shadow.h)
    }
    wl_gx_direct_flush_pending(format);
    GX_Begin(gx_primitive, format, count);
}
