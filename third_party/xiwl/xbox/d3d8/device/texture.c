// SPDX-License-Identifier: MIT
// xbox/d3d8/device: textures. A texture's resource header (WlD3d8Image: its Data, Format and Size words) read as
// the NV2A reads it (XDK 3911 D3D8Types.h D3DFORMAT_*: the dimension in bits 4..7, the format in 8..15, the mip
// levels in 16..19, log2 width and height in 20..23 and 24..27, a cube map's bit 2; a linear format's Size:
// width - 1, height - 1 and pitch / 64 - 1), converted by xbox/gpu/xbox_tex.h (swizzled and linear texels, DXT1
// to CMPR, DXT3/5 to CMPR and an I4 of their alpha, P8 to C8 with an RGB5A3 palette), every mip level, and kept:
// keyed by the header's address, checked at every draw that uses it (through the write watch where the guest is
// paged; else against a hash of its bytes and palette at its first use in each frame, and at every draw for a while
// after they changed) and after an invalidate of its memory, made again when they changed.
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_shadow.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/gpu/xbox_tex.h"

// a format field's Xbox format and layout, false for one the device does not draw
static bool format_of(uint32_t f, WlXboxFormat *fmt, bool *swizzled, bool *x1) {
    *x1 = false;
    *swizzled = true;
    switch (f) {
    case 0x00: *fmt = WL_XBOX_L8; return true;
    case 0x01: *fmt = WL_XBOX_AL8; return true;
    case 0x02: *fmt = WL_XBOX_A1R5G5B5; return true;
    case 0x03: *fmt = WL_XBOX_A1R5G5B5; *x1 = true; return true; // X1R5G5B5
    case 0x04: *fmt = WL_XBOX_A4R4G4B4; return true;
    case 0x05: *fmt = WL_XBOX_R5G6B5; return true;
    case 0x06: *fmt = WL_XBOX_A8R8G8B8; return true;
    case 0x07: *fmt = WL_XBOX_X8R8G8B8; return true;
    case 0x0B: *fmt = WL_XBOX_P8; return true;
    case 0x0C: *fmt = WL_XBOX_DXT1; *swizzled = false; return true;
    case 0x0E: *fmt = WL_XBOX_DXT3; *swizzled = false; return true;
    case 0x0F: *fmt = WL_XBOX_DXT5; *swizzled = false; return true;
    case 0x19: *fmt = WL_XBOX_A8; return true;
    case 0x1A: *fmt = WL_XBOX_A8L8; return true;
    default: break;
    }
    *swizzled = false;
    switch (f) {
    case 0x10: *fmt = WL_XBOX_A1R5G5B5; return true;
    case 0x11: *fmt = WL_XBOX_R5G6B5; return true;
    case 0x12: *fmt = WL_XBOX_A8R8G8B8; return true;
    case 0x13: *fmt = WL_XBOX_L8; return true;
    case 0x1B: *fmt = WL_XBOX_AL8; return true;
    case 0x1C: *fmt = WL_XBOX_A1R5G5B5; *x1 = true; return true; // LIN_X1R5G5B5
    case 0x1D: *fmt = WL_XBOX_A4R4G4B4; return true;
    case 0x1E: *fmt = WL_XBOX_X8R8G8B8; return true;
    case 0x1F: *fmt = WL_XBOX_A8; return true;
    case 0x20: *fmt = WL_XBOX_A8L8; return true;
    default: return false;
    }
}

static bool is_dxt(WlXboxFormat f) {
    return f == WL_XBOX_DXT1 || f == WL_XBOX_DXT3 || f == WL_XBOX_DXT5;
}

static uint32_t hash(const uint8_t *p, uint32_t n) {
    uint32_t h = 2166136261u, i, w;

    for (i = 0; i + 4u <= n; i += 4u) {
        memcpy(&w, p + i, 4);
        h = (h ^ w) * 16777619u;
    }
    for (; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

// (its copies retired until GX is past the frame that last drew from them, or the draws sent so far: memory.c)
static void entry_free(WlD3d8Device *dev, D3d8Texture *t) {
    if (t->held != 0) {
        dev->memory.held_n--;
        dev->memory.held_bytes -= t->held;
    }
    if (t->recheck_until != 0) {
        // (one made again before, given back for room: its next copy is kept from its copies' addresses too)
        d3d8_mem_old_copy(dev, t->image, t->data_va);
        d3d8_mem_old_copy(dev, t->alpha_image, t->data_va);
        d3d8_mem_old_copy(dev, t->tlut_entries, t->data_va);
    }
    d3d8_mem_retire(dev, t->image, t->gx_frame);
    d3d8_mem_retire(dev, t->alpha_image, t->gx_frame);
    d3d8_mem_retire(dev, t->tlut_entries, t->gx_frame);
    memset(t, 0, sizeof *t);
}

// texbind: the key of t's palette (WlGxTlut.key: gx_shadow.h wl_gx_shadow_tlut_key_new), another texture's where its
// palette holds the same entries (the test title's bump maps each hold a copy of one palette: their binds then find the TLUT slot
// holding theirs by the key alone), else a new one. A make's, so rare: every texture looked at
uint32_t d3d8_palette_key(WlD3d8Device *dev, const D3d8Texture *t) {
    uint32_t i, bytes = (uint32_t)t->tlut.count * 2u;

    for (i = 0; i < dev->tex_cache_n && t->tlut_entries != NULL; i++) {
        const D3d8Texture *o = &dev->cache[i];

        if (o != t && o->valid && o->tlut.key != 0u && o->tlut_entries != NULL && o->tlut.count == t->tlut.count &&
            o->tlut.format == t->tlut.format && memcmp(o->tlut_entries, t->tlut_entries, bytes) == 0) {
            return o->tlut.key;
        }
    }
    return wl_gx_shadow_tlut_key_new();
}

// The switch d3d8texmemold (wl_d3d8_set_texmem_old, every device's): each header's texture a copy of its own, as before
static bool g_texmem_old;
void wl_d3d8_set_texmem_old(bool on) {
    g_texmem_old = on;
}

// ---- xi texfirst (2026-11-23, docs/wii.md "Textures, first steps") ---------------------------------------------
// S0: A8R8G8B8 textures measured at their make (wl_d3d8_set_texcensus). S2: a DXT3/5 whose alpha is one value drawn
// without an alpha plane of its own (wl_d3d8_set_dxtalpha_old: as before). S7a: the reserve given back at a present
// (wl_d3d8_set_texreserve_kb, KB; 0: none).
static bool g_texcensus, g_dxtalpha_old;
static uint32_t g_texreserve_kb = 256u;

void wl_d3d8_set_texcensus(bool on) {
    g_texcensus = on;
}

void wl_d3d8_set_dxtalpha_old(bool on) {
    if (on != g_dxtalpha_old) {
        WL_LOG_I(D3D8_TAG, "DXT3/5 textures of one alpha value %s (d3d8dxtalphaold %d): from their next make",
                 on ? "made with an alpha plane each, as before" : "made without a plane of their own", on ? 1 : 0);
    }
    g_dxtalpha_old = on;
}

void wl_d3d8_set_texreserve_kb(uint32_t kb) {
    g_texreserve_kb = kb > 65536u ? 65536u : kb;
}

// S2: the device's sixteen 8x8 I4 tiles, tile v all texels v (a constant texture reads the same at any coordinate,
// wrapped or filtered), from the heap: never given back for room, made before any texture
void d3d8_alpha_tiles_init(WlD3d8Device *dev) {
    unsigned v;

    dev->alpha_tiles = aligned_alloc(D3D8_MEM_ALIGN, 16u * 32u);
    if (dev->alpha_tiles == NULL) {
        return; // (each such texture an alpha plane of its own, as before)
    }
    for (v = 0; v < 16u; v++) {
        WlGxTexDesc desc;

        memset(dev->alpha_tiles + v * 32u, (int)(v << 4 | v), 32u);
        memset(&desc, 0, sizeof desc);
        desc.image = dev->alpha_tiles + v * 32u;
        desc.width = 8;
        desc.height = 8;
        desc.format = WL_GX_TEX_I4;
        desc.mips = 1;
        if (wl_gx_tex_init_ex(&dev->alpha_tile_obj[v], &desc) != WL_OK) {
            free(dev->alpha_tiles);
            dev->alpha_tiles = NULL;
            return;
        }
    }
    wl_gpu_buffer_commit(dev->alpha_tiles, 16u * 32u);
}

void d3d8_alpha_tiles_fini(WlD3d8Device *dev) {
    free(dev->alpha_tiles); // (GX was waited for: wl_d3d8_destroy)
    dev->alpha_tiles = NULL;
}

// S2: the value (0..15) the I4 plane of a DXT3/5's levels would hold at every texel (wl_xbox_dxt_alpha_i4: the decoded
// 8-bit alpha's high nibble; DXT5's six-alpha blocks' indices 6 and 7 are 0 and 255), -1 when it would hold more than one
static int dxt_alpha_const(WlXboxFormat fmt, const uint8_t *src, uint32_t w, uint32_t h, uint32_t levels) {
    uint32_t i, lw = w, lh = h;
    int v = -1;

    for (i = 0; i < levels; i++) {
        uint32_t cols = (lw + 3u) / 4u, rows = (lh + 3u) / 4u, bx, by;
        bool whole = (lw & 3u) == 0 && (lh & 3u) == 0;

        for (by = 0; by < rows; by++) {
            for (bx = 0; bx < cols; bx++) {
                const uint8_t *b = src + ((size_t)by * cols + bx) * 16u;
                uint8_t a[16];
                unsigned k;

                if (fmt == WL_XBOX_DXT3 && whole && v >= 0) {
                    // (DXT3's alpha is the nibbles themselves: the block's eight bytes all v v)
                    uint32_t lo, hi, want = (uint32_t)v * 0x11111111u;

                    memcpy(&lo, b, 4);
                    memcpy(&hi, b + 4, 4);
                    if (lo != want || hi != want) {
                        return -1;
                    }
                    continue;
                }
                wl_xbox_dxt_alpha_block(fmt, b, a);
                for (k = 0; k < 16u; k++) {
                    if (bx * 4u + (k & 3u) >= lw || by * 4u + (k >> 2) >= lh) {
                        continue; // (a block's texels past the level's edge: not in the plane)
                    }
                    if (v < 0) {
                        v = a[k] >> 4;
                    } else if ((a[k] >> 4) != (unsigned)v) {
                        return -1;
                    }
                }
            }
        }
        src += wl_xbox_level_bytes(fmt, lw, lh, 0);
        lw = lw > 1u ? lw / 2u : 1u;
        lh = lh > 1u ? lh / 2u : 1u;
    }
    return v;
}

// S0 (wl_d3d8_set_texcensus): an A8R8G8B8 level's classes (D3d8Texture.census): its colours (ARGB, up to 257 counted),
// its alpha (all 0xFF, each one of RGB5A3's values (0xFF, or 0x00, 0x24, 0x49, 0x6D, 0x92, 0xB6, 0xDB), other) and,
// apart, whether every texel is grey (R = G = B: I8 holds it exactly with alpha 0xFF, IA8 with another). X8R8G8B8's
// alpha read as 0xFF.
static uint8_t rgba8_census(const uint8_t *src, uint32_t w, uint32_t h, uint32_t pitch, bool x8) {
    enum { SLOTS = 512 };
    uint32_t keys[SLOTS], colours = 0, x, y;
    uint8_t used[SLOTS];
    bool all_ff = true, a5a3 = true, grey = true;

    memset(used, 0, sizeof used);
    for (y = 0; y < h; y++) {
        const uint8_t *row = src + (size_t)y * pitch;

        for (x = 0; x < w; x++) {
            const uint8_t *p = row + (size_t)x * 4u; // (B, G, R, A)
            uint32_t a = x8 ? 0xFFu : p[3], c = a << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];

            all_ff = all_ff && a == 0xFFu;
            a5a3 = a5a3 && (a == 0xFFu || a == 0x00u || a == 0x24u || a == 0x49u || a == 0x6Du || a == 0x92u ||
                            a == 0xB6u || a == 0xDBu);
            grey = grey && p[0] == p[1] && p[1] == p[2];
            if (colours <= 256u) {
                uint32_t i = (c * 2654435761u) >> 23; // (SLOTS: 9 bits)

                while (used[i] && keys[i] != c) {
                    i = (i + 1u) & (SLOTS - 1u);
                }
                if (!used[i]) {
                    used[i] = 1;
                    keys[i] = c;
                    colours++;
                }
            }
        }
    }
    return (uint8_t)(D3D8_CENSUS_MEASURED |
                     (colours <= 16u ? D3D8_CENSUS_COLOURS_16 : colours <= 256u ? D3D8_CENSUS_COLOURS_256
                                                                                : D3D8_CENSUS_COLOURS_MORE) |
                     (all_ff ? D3D8_CENSUS_ALPHA_FF : a5a3 ? D3D8_CENSUS_ALPHA_5A3 : D3D8_CENSUS_ALPHA_OTHER) << 2 |
                     (grey ? D3D8_CENSUS_GREY : 0));
}

// The texture drawn longest ago given back for room (memory.c d3d8_mem_get; its copies retired until GX is past them):
// first those this frame has not drawn, then those of its earlier draws, never one the draw being made uses
// (xi crowdtex, wl_d3d8_set_texevict) a texture this frame or the one before drew: not given back for a texture's copy
// (tex_piece's first ask) nor for the reserve (memory.keep_frames); for any other ask, or once the overflow refused the
// copy, as before
static bool kept_for_frames(const WlD3d8Device *dev, const D3d8Texture *c) {
    return dev->memory.keep_frames && c->used_frame + 1u >= dev->frame;
}

bool d3d8_textures_evict(WlD3d8Device *dev) {
    D3d8Texture *victim = NULL;
    unsigned i;

    for (i = 0; i < dev->tex_cache_n; i++) {
        D3d8Texture *c = &dev->cache[i];

        if (c->image == NULL && c->alpha_image == NULL && c->tlut_entries == NULL) {
            continue;
        }
        if (c->used_draw == dev->draw || kept_for_frames(dev, c) || c->held != 0) {
            continue;
        }
        if (c->in_overflow) {
            continue; // (an overflow copy: giving it back makes no room in the arena)
        }
        if (victim == NULL || c->used_draw < victim->used_draw) {
            victim = c;
        }
    }
    if (victim == NULL) {
        return false;
    }
    dev->dstats.textures_evicted++;
    if (victim->used_frame == dev->frame) {
        if (dev->memory.evicted_live++ == 0) {
            WL_LOG_W(D3D8_TAG, "memory: a frame's textures do not all fit (%u KB given out, the largest piece free %u KB):"
                     " ones it drew given back; logged once", (unsigned)(dev->memory.arena.used >> 10),
                     (unsigned)(d3d8_arena_largest(&dev->memory.arena) >> 10));
        }
    }
    entry_free(dev, victim);
    return true;
}

// The switch d3d8evictroomold (wl_d3d8_set_evictroom_old): textures given back for room the least recently used first
// alone, as before. Given back in that order, each leaves a hole where it was: with pieces of many sizes the arena's
// free bytes come apart, and an ask for a large piece gave back texture after texture, the frame's own among them
// (JSRF's intro: 6181 KB of 17 MB given out and no free piece of 1952 KB, 13,236 textures given back and made again
// in 2,400 frames). So the pieces given back are those around one place that make the piece asked for at the least
// cost: a piece free or GX's until it is past it costs nothing, a texture its kilobytes, one the frame has drawn more
// than any it has not (2^24 more), and one the draw being made uses, or any other piece (a target, the park,
// scratch, the vertex arrays'), cannot go.
static bool g_evictroom_old;
void wl_d3d8_set_evictroom_old(bool on) {
    if (on && !g_evictroom_old) {
        WL_LOG_I(D3D8_TAG, "textures given back for room the least recently used first, as before (d3d8evictroomold)");
    }
    g_evictroom_old = on;
}

enum { ROOM_FIXED = 0xFFFFFFFFu, ROOM_LIVE = 1u << 24 };

// (xi texfirst S7a: `spare`, the reserve at a present: the frame's own textures and the pieces GX has yet to pass cannot
// go, so that the room made is free at once and none of the frame's is made again for it)
static bool evict_room(WlD3d8Device *dev, uint32_t bytes, bool spare) {
    // (each piece's cost and texture: the device's alone, as its arena is; made at each ask that found no room)
    static uint32_t cost[D3D8_ARENA_BLOCKS];
    static uint16_t owner[D3D8_ARENA_BLOCKS];
    const D3d8Arena *a = &dev->memory.arena;
    const D3d8Memory *m = &dev->memory;
    uint32_t n = (bytes + (D3D8_MEM_ALIGN - 1u)) & ~(uint32_t)(D3D8_MEM_ALIGN - 1u), i, j, k;
    uint64_t best = UINT64_MAX;
    uint32_t bi = 0, bj = 0, gone = 0;

    if (g_evictroom_old || a->base == NULL || bytes == 0 || n < bytes || n > a->bytes || a->count > D3D8_ARENA_BLOCKS) {
        return false;
    }
    for (i = 0; i < a->count; i++) {
        cost[i] = ROOM_FIXED;
        owner[i] = 0xFFFFu;
    }
    for (k = 0; k < m->retired_count; k++) {
        i = d3d8_arena_piece(a, m->retired[(m->retired_head + k) % D3D8_RETIRE_CAP].p);
        if (i < a->count) {
            cost[i] = spare ? ROOM_FIXED : 0u; // (given back once GX is past it: the ask waits for that first)
        }
    }
    for (k = 0; k < dev->tex_cache_n; k++) {
        const D3d8Texture *c = &dev->cache[k];
        const void *pieces[3] = {c->image, c->alpha_image, c->tlut_entries};
        unsigned q;

        if (c->used_draw == dev->draw || (spare && c->used_frame == dev->frame) || kept_for_frames(dev, c) ||
            c->held != 0) {
            continue; // (a held copy is the only one: it stays, its pieces fixed)
        }
        for (q = 0; q < 3u; q++) {
            i = d3d8_arena_piece(a, pieces[q]);
            if (i < a->count) {
                cost[i] = (a->blocks[i].bytes >> 10) + 1u + (c->used_frame == dev->frame ? ROOM_LIVE : 0u);
                owner[i] = (uint16_t)k;
            }
        }
    }
    // the free piece from the gap before piece i to the gap after piece j - 1: its pieces i..j-1 given back
    for (i = 0; i <= a->count; i++) {
        uint64_t sum = 0;
        uint32_t start = d3d8_arena_gap_start(a, i);

        for (j = i; j <= a->count; j++) {
            if (d3d8_arena_gap_end(a, j) - start >= n) {
                if (sum < best) {
                    best = sum;
                    bi = i;
                    bj = j;
                }
                break;
            }
            if (j == a->count || cost[j] == ROOM_FIXED || sum + cost[j] >= best) {
                break;
            }
            sum += cost[j];
        }
    }
    if (best == UINT64_MAX || best == 0) {
        return false; // (none, or only pieces GX has yet to pass: the least recently used then)
    }
    for (i = bi; i < bj; i++) {
        D3d8Texture *c;

        if (owner[i] == 0xFFFFu) {
            continue;
        }
        c = &dev->cache[owner[i]];
        if (c->image == NULL && c->alpha_image == NULL && c->tlut_entries == NULL) {
            continue; // (given back with another of its pieces)
        }
        dev->dstats.textures_evicted++;
        if (spare) {
            dev->dstats.textures_reserved++;
        } else {
            dev->dstats.textures_evicted_room++;
        }
        if (c->used_frame == dev->frame && dev->memory.evicted_live++ == 0) {
            WL_LOG_W(D3D8_TAG, "memory: a frame's textures do not all fit (%u KB given out, the largest piece free %u KB):"
                     " ones it drew given back; logged once", (unsigned)(dev->memory.arena.used >> 10),
                     (unsigned)(d3d8_arena_largest(&dev->memory.arena) >> 10));
        }
        entry_free(dev, c);
        gone++;
    }
    return gone != 0;
}

bool d3d8_textures_evict_room(WlD3d8Device *dev, uint32_t bytes) {
    return evict_room(dev, bytes, false);
}

// xi texfirst S7a: in the crowd every make gave back a texture for room mid-frame, and when only pieces GX had yet to
// pass were left it waited for GX ("GX waits ... room": 554-791 ms each 300 frames, run c48). At a present, the frame
// sent, GX past the frames before it: the textures this frame did not draw given back (at once: GX is past them) until
// the largest free piece holds the reserve, so the next frame's makes find room without a wait. Pieces GX has yet to
// pass and the frame's own textures are left (evict_room's `spare`).
void d3d8_textures_reserve(WlD3d8Device *dev) {
    const uint32_t want = g_texreserve_kb << 10;
    uint32_t largest;
    unsigned k;

    if (want == 0 || dev->memory.arena.base == NULL || want > dev->memory.arena.bytes) {
        return;
    }
    largest = d3d8_arena_largest(&dev->memory.arena);
    dev->memory.keep_frames = wl_d3d8_texevict(); // ((xi crowdtex) the last frame's textures kept from the reserve too)
    for (k = 0; k < 4u && largest < want; k++) {
        uint32_t was = largest;

        if (!evict_room(dev, want, true)) {
            break;
        }
        // (the copies given back retired, not freed: the frame's end did not find GX past the frames before, its wait
        // failed. Giving back more would free nothing now and make them all again: stopped here)
        if ((largest = d3d8_arena_largest(&dev->memory.arena)) <= was) {
            break;
        }
    }
    dev->memory.keep_frames = false;
}

// ---- the arena compacted (the PS2 2004 client's YmMcb::SysIdle) -----------------------------------------------
// Held copies are never given back, so the gaps between them stay. At a present the textures' pieces slide down into
// the gap below them, bottom first, so the free bytes gather into one piece at the top. As on the PS2, a pass runs
// only while the largest free piece is at most compact_kb (1.5 MB), and stops at its time budget. Under the alert
// (the largest free piece under alert_kb, 1 MB) GX is waited for and the whole arena is done at once. Only a cache
// entry's colour and alpha pieces move (no palette ones); targets, scratch and the vertex arrays' pieces stay.
static uint32_t g_compact_kb = 1536u, g_alert_kb = 1024u, g_compact_us = 500u;

void wl_d3d8_set_compact(uint32_t compact_kb, uint32_t alert_kb, uint32_t budget_us) {
    g_compact_kb = compact_kb;
    g_alert_kb = alert_kb;
    g_compact_us = budget_us;
}

bool wl_d3d8_memory_alert(const WlD3d8Device *dev) {
    return dev != NULL && dev->memory.alert;
}

static bool piece_move(WlD3d8Device *dev, D3d8Texture *t, uint32_t i, unsigned q) {
    D3d8Arena *a = &dev->memory.arena;
    uint32_t to = d3d8_arena_gap_start(a, i), n = a->blocks[i].bytes;
    uint8_t *dst = a->base + to, *src = a->base + a->blocks[i].off;
    WlGxTexDesc desc;

    if (t->recheck_until != 0) {
        // (one made again: its next copy is kept from this address too, as entry_free keeps it)
        d3d8_mem_old_copy(dev, src, t->data_va);
    }
    memmove(dst, src, n);
    wl_gpu_buffer_commit(dst, n);
    a->blocks[i].off = to;
    memset(&desc, 0, sizeof desc);
    desc.width = t->width;
    desc.height = t->height;
    desc.mips = t->levels;
    if (q == 0u) {
        t->image = dst;
        desc.image = dst;
        desc.format = t->gx_format;
        return wl_gx_tex_init_ex(&t->obj, &desc) == WL_OK;
    }
    t->alpha_image = dst;
    desc.image = dst;
    desc.format = WL_GX_TEX_I4;
    return wl_gx_tex_init_ex(&t->alpha_obj, &desc) == WL_OK;
}

void d3d8_textures_compact(WlD3d8Device *dev) {
    static uint16_t owner[D3D8_ARENA_BLOCKS];
    static uint8_t which[D3D8_ARENA_BLOCKS];
    D3d8Memory *m = &dev->memory;
    D3d8Arena *a = &m->arena;
    uint32_t largest, i, k, moved = 0, bytes = 0;
    uint64_t t0;
    bool all;

    if (g_compact_kb == 0u || a->base == NULL || a->count > D3D8_ARENA_BLOCKS) {
        m->alert = false;
        return;
    }
    largest = d3d8_arena_largest(a);
    m->alert = largest < (g_alert_kb << 10);
    if (largest > (g_compact_kb << 10) || a->bytes - a->used < largest + (64u << 10)) {
        return; // (room enough, or so little apart from the largest piece that moving gains nothing)
    }
    all = m->alert;
    t0 = wl_platform_time_us();
    if (all) {
        (void)d3d8_sync(dev, WL_D3D8_WAIT_ROOM); // (GX done with every piece: all of them may move)
        (void)d3d8_retired_release(dev, false);
    }
    for (i = 0; i < a->count; i++) {
        owner[i] = 0xFFFFu;
    }
    for (k = 0; k < dev->tex_cache_n; k++) {
        const D3d8Texture *c = &dev->cache[k];

        if (!c->valid || c->in_overflow || c->tlut_entries != NULL || c->image == NULL ||
            (!all && !wl_gx_frame_retired(c->gx_frame))) {
            continue;
        }
        i = d3d8_arena_piece(a, c->image);
        if (i < a->count) {
            owner[i] = (uint16_t)k;
            which[i] = 0u;
        }
        i = d3d8_arena_piece(a, c->alpha_image);
        if (i < a->count) {
            owner[i] = (uint16_t)k;
            which[i] = 1u;
        }
    }
    for (i = 0; i < a->count; i++) {
        if (owner[i] == 0xFFFFu || a->blocks[i].off == d3d8_arena_gap_start(a, i) ||
            d3d8_mem_is_old_copy(dev, a->base + d3d8_arena_gap_start(a, i))) {
            continue; // (an emulator could take a copy made again at that address for this one: memory.c)
        }
        bytes += a->blocks[i].bytes;
        if (!piece_move(dev, &dev->cache[owner[i]], i, which[i])) {
            entry_free(dev, &dev->cache[owner[i]]); // (no object for its new place: made again at its next use)
        }
        moved++;
        if (!all && wl_platform_time_us() - t0 >= g_compact_us) {
            break;
        }
    }
    if (moved != 0) {
        // (GX's texture cache and the maps' shadow may hold the old addresses)
        wl_gx_direct_texture_invalidate();
        m->reused = true;
        dev->dstats.compact_moves += moved;
        dev->dstats.compact_kb += bytes >> 10;
        dev->dstats.compact_us += (uint32_t)(wl_platform_time_us() - t0);
        dev->dstats.compact_full += all;
    }
}

// xi crowdtex (wl_d3d8_set_texevict): at a present, the overflow's textures not drawn in this frame or the one before
// given back (retired until GX is past them), so that the overflow holds the frames' own and the arena takes them again
// when they come back. With texevict turned off, all of them (the old path the old path again at once, its next makes
// in the arena); past a bound made smaller, the least recently drawn until the rest are within it (bytes still retired
// count until GX is past them)
void d3d8_textures_overflow_trim(WlD3d8Device *dev) {
    const bool all = !wl_d3d8_texevict();
    const uint32_t bound = wl_d3d8_texevict_bound();
    uint32_t live = 0; // (the bytes of the overflow's textures kept: those given back here may stay retired a while)
    unsigned k;

    if (dev->memory.over_count == 0) {
        return;
    }
    for (k = 0; k < dev->tex_cache_n; k++) {
        D3d8Texture *c = &dev->cache[k];

        if (!c->in_overflow) {
            continue;
        }
        if (all || c->used_frame + 1u < dev->frame) {
            dev->dstats.tex_overflow_freed++;
            entry_free(dev, c);
            continue;
        }
        live += d3d8_mem_overflow_size(dev, c->image) + d3d8_mem_overflow_size(dev, c->alpha_image) +
                d3d8_mem_overflow_size(dev, c->tlut_entries);
    }
    while (!all && live > bound) {
        D3d8Texture *victim = NULL;

        for (k = 0; k < dev->tex_cache_n; k++) {
            D3d8Texture *c = &dev->cache[k];

            if (c->in_overflow && (victim == NULL || c->used_draw < victim->used_draw)) {
                victim = c;
            }
        }
        if (victim == NULL) {
            break;
        }
        live -= d3d8_mem_overflow_size(dev, victim->image) + d3d8_mem_overflow_size(dev, victim->alpha_image) +
                d3d8_mem_overflow_size(dev, victim->tlut_entries);
        dev->dstats.tex_overflow_freed++;
        entry_free(dev, victim);
    }
}

// xi texfirst S3: the cache's size, the switch texcache (wl_d3d8_set_texcache, FFXI_GX_TEXCACHE): its entries in use and
// the hint buckets of them (512 entries and 1024 buckets; 256 and 512 as before). Every device's, applied by each at its
// making and at its next present (the frame sent: no draw holds an entry), entries past a smaller size given back.
static uint32_t g_tex_cache_n = D3D8_TEX_CACHE;

void wl_d3d8_set_texcache(uint32_t entries) {
    uint32_t n = entries == 0u || entries > D3D8_TEX_CACHE ? D3D8_TEX_CACHE : entries < 16u ? 16u : entries;

    if (n != g_tex_cache_n) {
        WL_LOG_I(D3D8_TAG, "the texture cache %u entries (texcache; %u by default, 256 before), from the next present",
                 (unsigned)n, (unsigned)D3D8_TEX_CACHE);
    }
    g_tex_cache_n = n;
}

void d3d8_textures_cache_size(WlD3d8Device *dev) {
    uint32_t n = g_tex_cache_n, mask = 1u, i;
    bool freed = false;

    if (n == dev->tex_cache_n) {
        return;
    }
    while (mask < 2u * n && mask < D3D8_TEX_HINTS) {
        mask <<= 1;
    }
    for (i = n; i < dev->tex_cache_n; i++) {
        D3d8Texture *t = &dev->cache[i];

        if (t->data_va != 0 || t->image != NULL || t->alpha_image != NULL || t->tlut_entries != NULL) {
            if (!freed && !d3d8_retiring(dev)) {
                (void)d3d8_sync(dev, WL_D3D8_WAIT_TEXTURE); // (the way before the retire: GX done with the copies first)
            }
            entry_free(dev, t);
            freed = true;
        }
    }
    if (freed) {
        wl_gx_direct_texture_invalidate(); // (a freed copy's address may be given to a new one: d3d8_textures_forget)
    }
    // (every hint back to entry 0: each is checked against its key before it is used, so none can point past the size)
    memset(dev->tex_hint, 0, sizeof dev->tex_hint);
    memset(dev->tex_hint2, 0, sizeof dev->tex_hint2);
    dev->tex_cache_n = n;
    dev->tex_hint_mask = mask - 1u;
}

void wl_d3d8_clear_textures(WlD3d8Device *dev) {
    if (dev != NULL) {
        d3d8_batch_change(dev, true); // (immediate mode's pending draws drawn first: batch.c)
        d3d8_textures_clear(dev);
        // (GX's texture cache and the maps' shadow must not take a new copy at a freed one's address for the old)
        wl_gx_direct_texture_invalidate();
    }
}

void d3d8_textures_clear(WlD3d8Device *dev) {
    unsigned i;

    (void)d3d8_sync(dev, WL_D3D8_WAIT_TEXTURE);
    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        entry_free(dev, &dev->cache[i]);
    }
}

void d3d8_textures_forget(WlD3d8Device *dev, uint32_t key) {
    unsigned i;

    for (i = 0; i < dev->tex_cache_n; i++) {
        if (dev->cache[i].key == key && dev->cache[i].data_va != 0) {
            if (!d3d8_retiring(dev)) {
                (void)d3d8_sync(dev, WL_D3D8_WAIT_TEXTURE); // (the way before the retire: GX done with the copies before they go)
            }
            entry_free(dev, &dev->cache[i]);
            // (the next texture made may be given the freed copy's memory: GX's texture cache and the maps'
            // shadow must not take it for this one, as when an entry is made again below)
            wl_gx_direct_texture_invalidate();
        }
    }
}

void d3d8_textures_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    unsigned i;

    for (i = 0; i < dev->tex_cache_n; i++) {
        D3d8Texture *t = &dev->cache[i];
        uint32_t pal = t->palette_size * 4u;

        if (t->data_va == 0) {
            continue;
        }
        if ((va < t->data_va + t->data_bytes && t->data_va < va + bytes) ||
            (pal != 0 && va < t->palette_va + pal && t->palette_va < va + bytes)) {
            t->dirty = true;
        }
    }
}

// A texture whose bytes may change between two uses in one frame (the test title's font cache writes its glyphs with the
// processor, no Lock, as each string is drawn; a texture is used again in the frame by the next string) is checked
// at each draw that uses it: through the write watch where there is one, which says whether its pages were stored to
// without reading them; without one (the host without a frame limit) by its hash, at its first use in each frame and,
// for D3D8_TEX_RECHECK_FRAMES frames after its bytes were found changed, at every draw.
enum { D3D8_TEX_RECHECK_FRAMES = 120 };

// The watch armed over t's bytes and palette: its stamp, 0 when there is none
static uint32_t watch_arm(WlD3d8Device *dev, const D3d8Texture *t) {
    const WlD3d8Memory *m = &dev->cfg.mem;
    uint32_t stamp;

    if (m->watch == NULL || m->written == NULL || t->data_bytes == 0) {
        return 0;
    }
    stamp = m->watch(m->ctx, t->data_va, t->data_bytes);
    if (stamp != 0 && t->palette_size != 0 && m->watch(m->ctx, t->palette_va, t->palette_size * 4u) == 0) {
        stamp = 0; // (the palette's stores cannot be seen: hashed)
    }
    return stamp;
}

// Whether t's bytes are read and hashed at this use (its header the same as when it was made)
static bool needs_check(WlD3d8Device *dev, D3d8Texture *t) {
    if (t->held != 0) {
        // (its bytes are gone from the guest: only a new upload, which the watch sees, makes it again)
        return t->used_draw != dev->draw && dev->cfg.mem.written(dev->cfg.mem.ctx, t->data_va, t->data_bytes, t->stamp);
    }
    if (t->dirty) {
        return true; // (an invalidate of its memory: Lock, a copy into it)
    }
    if (t->used_draw == dev->draw) {
        return false; // (looked at in this draw already: another stage's)
    }
    if (t->stamp != 0) {
        D3d8WatchKept acc;

        dev->dstats.textures_watched++;
        if (d3d8_watch_kept(dev, &t->kept)) {
            return false; // (watchask: its "not written" kept while the watch's generation stays for its pages)
        }
        acc = d3d8_watch_first(dev);
        if (d3d8_watch_ask(dev, t->data_va, t->data_bytes, t->stamp, &acc) ||
            (t->palette_size != 0 && d3d8_watch_ask(dev, t->palette_va, t->palette_size * 4u, t->stamp, &acc))) {
            return true;
        }
        d3d8_watch_keep(&t->kept, acc);
        return false;
    }
    return t->checked_frame != dev->frame || (int32_t)(t->recheck_until - dev->frame) > 0;
}

// (xi crowdtex) a piece for a texture's copy: the arena's; with texevict, when it has no room left (the frame's textures
// kept), the overflow's; with that full too, the arena's again with the frame's own textures free to go, as before,
// rather than none (a draw without its texture)
static void *tex_piece(WlD3d8Device *dev, size_t bytes) {
    void *p;

    if (!wl_d3d8_texevict() || dev->memory.arena.base == NULL) {
        return d3d8_mem_get(dev, bytes, false);
    }
    dev->memory.keep_frames = true; // (the frames' textures and the vertex arrays' region kept for this ask alone)
    p = d3d8_mem_get(dev, bytes, false);
    dev->memory.keep_frames = false;
    if (p != NULL || (p = d3d8_mem_overflow_get(dev, bytes)) != NULL) {
        return p;
    }
    return d3d8_mem_get(dev, bytes, false); // (the overflow full or the heap short: as before)
}

// ---- (xi colourinst, 2026-11-24) texverify: device.h wl_d3d8_set_texverify ----------------------------------------
static bool g_texverify;
static uint32_t g_tv_hashed, g_tv_differ, g_tv_twins, g_tv_copies, g_tv_lines;
enum { TEXVERIFY_LINES = 16 };

void wl_d3d8_set_texverify(bool on) {
    g_texverify = on;
}

void wl_d3d8_texverify_counts(uint32_t *hashed, uint32_t *differ, uint32_t *twins, uint32_t *copies) {
    if (hashed != NULL) {
        *hashed = g_tv_hashed;
    }
    if (differ != NULL) {
        *differ = g_tv_differ;
    }
    if (twins != NULL) {
        *twins = g_tv_twins;
    }
    if (copies != NULL) {
        *copies = g_tv_copies;
    }
}

// (after review) the copy's hash: the colour map's bytes and the alpha plane's, as the processor's view holds them (a
// conversion or another make writing over them is seen; a GPU write only where those lines are not in the cache)
static uint32_t copy_hash(const D3d8Texture *t) {
    uint32_t h = t->image != NULL ? hash((const uint8_t *)t->image, t->copy_bytes) : 0u;

    if (t->alpha_image != NULL && t->alpha_bytes != 0) {
        h = h * 31u + hash((const uint8_t *)t->alpha_image, t->alpha_bytes);
    }
    return h;
}

// at a make: the copy's hash taken while the switch is on (else at its first verify)
static void texverify_made(D3d8Texture *t) {
    if (g_texverify && t->image != NULL) {
        t->copy_hash = copy_hash(t);
        t->copy_hashed = true;
    }
}

// a cache hit the watch let through, once a frame a texture (after review: c126 answered ~2,400 lookups a frame so):
// its guest bytes hashed and compared with the hash its copy was made from, and its copy's bytes with their hash at
// the make (or the first verify); a difference logged, nothing else changed
static void texverify_hit(WlD3d8Device *dev, D3d8Texture *t, const WlD3d8Image *im) {
    const uint8_t *p;
    uint32_t h;

    if (t->verified_frame == dev->frame) {
        return;
    }
    t->verified_frame = dev->frame;
    p = t->data_bytes != 0 ? d3d8_guest(dev, im->data_va, t->data_bytes) : NULL;
    if (p != NULL) {
        g_tv_hashed++;
        h = hash(p, t->data_bytes);
        if (h != t->data_hash) {
            g_tv_differ++;
            if (g_tv_lines < TEXVERIFY_LINES) {
                g_tv_lines++;
                WL_LOG_W(D3D8_TAG,
                         "texverify: texture key %08X at %08X (%ux%u, format %08X, %u bytes) differs from its copy at "
                         "frame %u, draw %u, the watch saying not written: hash %08X, the copy's %08X (%u differ of %u "
                         "hashed)",
                         (unsigned)t->key, (unsigned)im->data_va, (unsigned)t->width, (unsigned)t->height,
                         (unsigned)im->format, (unsigned)t->data_bytes, (unsigned)dev->frame, (unsigned)dev->stats.draws,
                         (unsigned)h, (unsigned)t->data_hash, (unsigned)g_tv_differ, (unsigned)g_tv_hashed);
            }
        }
    }
    if (t->image == NULL) {
        return;
    }
    h = copy_hash(t);
    if (!t->copy_hashed) {
        t->copy_hash = h;
        t->copy_hashed = true;
        return;
    }
    if (h != t->copy_hash) {
        g_tv_copies++;
        t->copy_hash = h; // (counted once a change)
        if (g_tv_lines < TEXVERIFY_LINES) {
            g_tv_lines++;
            WL_LOG_W(D3D8_TAG,
                     "texverify: texture key %08X at %08X (%ux%u, format %08X): its GX copy at %p (%u bytes, plane %p %u "
                     "bytes) changed since its make at frame %u, draw %u (%u copies changed)",
                     (unsigned)t->key, (unsigned)im->data_va, (unsigned)t->width, (unsigned)t->height,
                     (unsigned)im->format, t->image, (unsigned)t->copy_bytes, t->alpha_image, (unsigned)t->alpha_bytes,
                     (unsigned)dev->frame, (unsigned)dev->stats.draws, (unsigned)g_tv_copies);
        }
    }
}

// The header's texture made for GX into t (its fields set; false: not drawn, counted)
static bool make(WlD3d8Device *dev, const WlD3d8Image *im, D3d8Texture *t, const uint8_t *src) {
    uint32_t format = im->format, f = (format >> 8) & 0xFFu, levels = (format >> 16) & 0xFu, i;
    uint32_t w, h, pitch = 0, lw, lh, off = 0, goff = 0, aoff = 0;
    WlXboxFormat fmt;
    WlGxcFormat gxf;
    bool swizzled, x1;
    size_t gx_bytes, a_bytes = 0;
    uint8_t *img, *aimg = NULL, *scratch = NULL;
    WlGxTexDesc desc;
    uint8_t form = D3D8_ALPHA_PLANE;
    int av = -1;

    if (!format_of(f, &fmt, &swizzled, &x1)) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_FORMAT, f);
        return false;
    }
    if ((format & 4u) != 0 || ((format >> 4) & 0xFu) == 3u) {
        // (a cube map or a volume: texture_cube.c's, its bytes hashed here as a 2D texture's)
        const uint8_t *p, *pal;

        if (!d3d8_texture_make_3d(dev, im, t, fmt, swizzled, x1)) {
            return false;
        }
        p = d3d8_guest(dev, im->data_va, t->data_bytes);
        pal = t->palette_size != 0 ? d3d8_guest(dev, im->palette_va, t->palette_size * 4u) : NULL;
        t->data_hash = p != NULL ? hash(p, t->data_bytes) : 0;
        t->palette_hash = pal != NULL ? hash(pal, t->palette_size * 4u) : 0;
        return true;
    }
    if (swizzled || is_dxt(fmt)) {
        w = 1u << ((format >> 20) & 0xFu);
        h = 1u << ((format >> 24) & 0xFu);
        levels = levels == 0 ? 1u : levels;
    } else {
        w = (im->size & 0xFFFu) + 1u;
        h = ((im->size >> 12) & 0xFFFu) + 1u;
        pitch = ((im->size >> 24) + 1u) * 64u;
        levels = 1;
    }
    for (i = 1; i < levels; i++) {
        // (GX's levels: down to 1 x 1, at most 11)
        if ((w >> i) == 0 && (h >> i) == 0) {
            levels = i;
            break;
        }
    }
    levels = levels > 11u ? 11u : levels;
    gxf = wl_xbox_gx_format(fmt);
    t->data_bytes = 0;
    for (i = 0, lw = w, lh = h; i < levels; i++) {
        t->data_bytes += (uint32_t)wl_xbox_level_bytes(fmt, lw, lh, pitch);
        lw = lw > 1u ? lw / 2u : 1u;
        lh = lh > 1u ? lh / 2u : 1u;
    }
    if (src == NULL) {
        src = d3d8_guest(dev, im->data_va, t->data_bytes);
    }
    if (src == NULL || t->data_bytes == 0) {
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, im->data_va);
        return false;
    }
    t->data_hash = hash(src, t->data_bytes);
    // GX's largest is 1024 a side: a bigger texture's largest levels are left out while it has smaller ones
    // (xbox/gpu's nv2a_texture.c does the same); one with none is not drawn
    while ((w > 1024u || h > 1024u) && levels > 1u) {
        off += (uint32_t)wl_xbox_level_bytes(fmt, w, h, pitch);
        w = w > 1u ? w / 2u : 1u;
        h = h > 1u ? h / 2u : 1u;
        levels--;
    }
    if (w > 1024u || h > 1024u) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, w << 16 | h);
        return false;
    }
    gx_bytes = wl_gx_tex_bytes_mips((WlGxTexFormat)gxf, w, h, levels);
    if (fmt == WL_XBOX_DXT3 || fmt == WL_XBOX_DXT5) {
        // (xi texfirst S2) its alpha looked at before a plane is asked for (the census's count either way): one value
        // 0xF needs none (CMPR's DXT3/5 blocks are four-colour ones, alpha 255: xbox_tex.c wl_xbox_dxt_to_cmpr), another
        // one value the device's shared tile of it (one level: the tile has none of its own)
        // (with the switch back the scan only for the census, FFXI_GX_TEXCENSUS: the make costs what it did before)
        av = !g_dxtalpha_old || g_texcensus ? dxt_alpha_const(fmt, src + off, w, h, levels) : -1;
        if (!g_dxtalpha_old && av == 15) {
            form = D3D8_ALPHA_NONE;
        } else if (!g_dxtalpha_old && av >= 0 && levels == 1u && dev->alpha_tiles != NULL) {
            form = D3D8_ALPHA_TILE;
        }
    }
    if (g_texcensus && (fmt == WL_XBOX_A8R8G8B8 || fmt == WL_XBOX_X8R8G8B8)) {
        t->census = rgba8_census(src + off, w, h, swizzled ? w * 4u : pitch, fmt == WL_XBOX_X8R8G8B8); // (S0)
    }
    img = tex_piece(dev, gx_bytes);
    if ((fmt == WL_XBOX_DXT3 || fmt == WL_XBOX_DXT5) && form == D3D8_ALPHA_PLANE) {
        a_bytes = wl_gx_tex_bytes_mips(WL_GX_TEX_I4, w, h, levels);
        aimg = img != NULL ? tex_piece(dev, a_bytes) : NULL;
    }
    if (x1 && img != NULL) {
        scratch = d3d8_mem_get(dev, t->data_bytes, true);
    }
    if (img == NULL || (a_bytes != 0 && aimg == NULL) || (x1 && scratch == NULL)) {
        d3d8_mem_put(dev, img);
        d3d8_mem_put(dev, aimg);
        d3d8_mem_put(dev, scratch);
        d3d8_unsupported(dev, D3D8_UNS_MEMORY, (uint32_t)gx_bytes);
        return false;
    }
    if (x1) {
        // X1R5G5B5: the unused bit read as opaque
        for (i = 0; i + 1u < t->data_bytes; i += 2u) {
            scratch[i] = src[i];
            scratch[i + 1u] = (uint8_t)(src[i + 1u] | 0x80u);
        }
        src = scratch;
    }
    for (i = 0, lw = w, lh = h; i < levels; i++) {
        size_t in = wl_xbox_level_bytes(fmt, lw, lh, pitch), out = wl_gx_tex_bytes((WlGxTexFormat)gxf, lw, lh), done;

        if (is_dxt(fmt)) {
            done = wl_xbox_dxt_to_cmpr(fmt, src + off, in, lw, lh, img + goff, out);
            if (aimg != NULL) {
                size_t aout = wl_gx_tex_bytes(WL_GX_TEX_I4, lw, lh);

                (void)wl_xbox_dxt_alpha_i4(fmt, src + off, in, lw, lh, aimg + aoff, aout);
                aoff += (uint32_t)aout;
            }
        } else {
            done = wl_xbox_to_gx(fmt, swizzled, pitch, src + off, in, lw, lh, img + goff, out);
        }
        if (done == 0) {
            memset(img + goff, 0, out);
            d3d8_unsupported(dev, D3D8_UNS_TEXTURE_FORMAT, 0x10000u | f); // (a level the conversion refused: black)
        }
        off += (uint32_t)in;
        goff += (uint32_t)out;
        lw = lw > 1u ? lw / 2u : 1u;
        lh = lh > 1u ? lh / 2u : 1u;
    }
    d3d8_mem_put(dev, scratch);
    t->palette_hash = 0;
    if (fmt == WL_XBOX_P8) {
        uint32_t count = im->palette_size == 0 || im->palette_size > 256u ? 256u : im->palette_size;
        const uint8_t *pal = d3d8_guest(dev, im->palette_va, count * 4u);

        t->tlut_entries = tex_piece(dev, count * 2u);
        d3d8_mem_set_owner(dev, t->tlut_entries, WL_D3D8_OWNER_TLUT); // (xi texfirst S0: the census's owners)
        if (pal == NULL || t->tlut_entries == NULL) {
            d3d8_mem_put(dev, img);
            d3d8_mem_put(dev, t->tlut_entries);
            t->tlut_entries = NULL;
            d3d8_unsupported(dev, D3D8_UNS_MEMORY, im->palette_va);
            return false;
        }
        wl_xbox_palette_to_tlut(WL_GXC_TLUT_RGB5A3, pal, count, t->tlut_entries);
        wl_gpu_buffer_commit(t->tlut_entries, count * 2u);
        (void)wl_gx_tlut_init(&t->tlut, t->tlut_entries, WL_GX_TLUT_RGB5A3, (uint16_t)count);
        t->tlut.key = d3d8_palette_key(dev, t); // (texbind: these entries are never written again)
        t->palette_hash = hash(pal, count * 4u);
        t->palette_size = count;
    }
    wl_gpu_buffer_commit(img, gx_bytes);
    if (aimg != NULL) {
        wl_gpu_buffer_commit(aimg, a_bytes);
    }
    t->in_overflow = dev->memory.over_count != 0 && (d3d8_mem_overflowed(dev, img) || d3d8_mem_overflowed(dev, aimg) ||
                                                     d3d8_mem_overflowed(dev, t->tlut_entries));
    dev->dstats.tex_overflow_made += t->in_overflow;
    t->image = img;
    t->alpha_image = aimg;
    t->copy_bytes = (uint32_t)gx_bytes; // ((xi colourinst) texverify's copy hash, taken now while it is on)
    t->alpha_bytes = (uint32_t)a_bytes;
    t->verified_frame = ~0u;
    t->copy_hashed = false;
    texverify_made(t);
    t->alpha_const = av >= 0;
    t->alpha_v = (uint8_t)(av >= 0 ? av : 0);
    t->alpha_form = form;
    t->has_alpha_map = aimg != NULL || form == D3D8_ALPHA_TILE;
    t->width = (uint16_t)w;
    t->height = (uint16_t)h;
    t->levels = (uint8_t)levels;
    t->gx_format = (uint8_t)gxf;
    t->linear = !swizzled && !is_dxt(fmt);
    t->pow2 = (w & (w - 1u)) == 0 && (h & (h - 1u)) == 0;
    t->contents = fmt == WL_XBOX_L8 ? D3D8_CONTENTS_COLOR
                  : fmt == WL_XBOX_A8 ? D3D8_CONTENTS_ALPHA
                                      : D3D8_CONTENTS_ALL;
    memset(&desc, 0, sizeof desc);
    desc.image = img;
    desc.width = (uint16_t)w;
    desc.height = (uint16_t)h;
    desc.format = (uint8_t)gxf;
    desc.mips = (uint8_t)levels;
    if (wl_gx_tex_init_ex(&t->obj, &desc) != WL_OK) {
        d3d8_unsupported(dev, D3D8_UNS_TEXTURE_KIND, format);
        return false;
    }
    if (aimg != NULL) {
        desc.image = aimg;
        desc.format = WL_GX_TEX_I4;
        (void)wl_gx_tex_init_ex(&t->alpha_obj, &desc);
    } else if (form == D3D8_ALPHA_TILE) {
        t->alpha_obj = dev->alpha_tile_obj[t->alpha_v]; // (S2: the shared tile; nothing of it the texture's to give back)
    }
    dev->dstats.textures_made++;
    dev->made_bytes += gx_bytes + a_bytes + (t->tlut_entries != NULL ? t->palette_size * 2u : 0u);
    dev->dstats.textures_made_kb = (uint32_t)(dev->made_bytes >> 10);
    return true;
}

// The bucket of two hints of a key (psh3: the entry it was last found in first, the one before second)
static uint16_t *hint_bucket(WlD3d8Device *dev, uint32_t key) {
    return dev->tex_hint2[(key ^ (key >> 9) ^ (key >> 18)) & dev->tex_hint_mask];
}

// the entry `index` the key's now: its bucket's first hint (the first before it its second)
static void hint_note(WlD3d8Device *dev, uint32_t key, uint16_t *hint, uint32_t index) {
    if (dev->psh3_off) {
        *hint = (uint16_t)index;
    } else {
        uint16_t *b = hint_bucket(dev, key);

        if (b[0] != index) {
            b[1] = b[0];
            b[0] = (uint16_t)index;
        }
    }
}

// ---- held copies (WlD3d8Memory.hold) ----------------------------------------------------------------------------
// The PS2 keeps one copy of a texture in main memory and treats video memory as a cache. GX draws straight from
// MEM2, so here the device's copy can be that one copy: the runtime frees its own and the device keeps this one
// until the texture is forgotten or written again. Held copies are bounded so the textures not held still find room.
enum { D3D8_HOLD_FREE_ENTRIES = 64 };
static uint32_t g_hold_pct = 60u;

void wl_d3d8_set_hold_pct(uint32_t pct) {
    g_hold_pct = pct > 90u ? 90u : pct;
}

static uint32_t piece_bytes(const WlD3d8Device *dev, const void *p, size_t asked);

static void hold_offer(WlD3d8Device *dev, D3d8Texture *t) {
    D3d8Memory *m = &dev->memory;
    const D3d8Arena *a = &m->arena;
    uint32_t bytes;

    if (dev->cfg.mem.hold == NULL || g_hold_pct == 0u || m->alert || t->stamp == 0 || t->palette_size != 0 || t->in_overflow ||
        a->base == NULL || !d3d8_arena_owns(a, t->image) ||
        (t->alpha_image != NULL && !d3d8_arena_owns(a, t->alpha_image)) ||
        m->held_n + 1u + D3D8_HOLD_FREE_ENTRIES > dev->tex_cache_n) {
        return;
    }
    bytes = piece_bytes(dev, t->image, 0) + piece_bytes(dev, t->alpha_image, 0);
    if (bytes == 0 || (uint64_t)(m->held_bytes + bytes) * 100u > (uint64_t)a->bytes * g_hold_pct) {
        return;
    }
    if (!dev->cfg.mem.hold(dev->cfg.mem.ctx, t->data_va, t->data_bytes)) {
        return;
    }
    t->held = bytes;
    m->held_n++;
    m->held_bytes += bytes;
}

bool d3d8_textures_rekey(WlD3d8Device *dev, uint32_t key, uint32_t new_key, uint32_t new_va) {
    unsigned i;

    for (i = 0; i < dev->tex_cache_n; i++) {
        D3d8Texture *t = &dev->cache[i];

        if (t->key == key && t->data_va != 0) {
            uint32_t was_va = t->data_va, stamp;

            t->data_va = new_va;
            stamp = watch_arm(dev, t);
            if (stamp == 0) {
                t->data_va = was_va; // (no watch there: its next use would read nothing)
                return false;
            }
            t->key = new_key;
            t->stamp = stamp;
            t->kept.gen = 0;
            return true;
        }
    }
    return false;
}

D3d8Texture *d3d8_texture(WlD3d8Device *dev, uint32_t stage) {
    const WlD3d8Image *im = &dev->tex[stage];
    uint32_t key = im->key != 0 ? im->key : im->data_va, i, oldest = 0;
    D3d8Texture *t = NULL, *twin = NULL;
    uint16_t *hint = NULL;
    void *old_image = NULL, *old_alpha = NULL, *old_tlut = NULL;
    uint32_t old_frame = D3D8_USED_NOW;
    bool made;
    uint32_t fails = dev->memory.failed;
    uint8_t streak;

    dev->tex_null_room = false;
    if (!dev->tex_bound[stage]) {
        return NULL;
    }
    if ((t = d3d8_target_texture(dev, im)) != NULL) {
        return t; // (a render target's picture: target.c's)
    }
    // (where the key was last found: checked first, the whole cache looked through when it is not there)
    if (dev->psh3_off) {
        hint = &dev->tex_hint[(key ^ (key >> 9)) % dev->tex_cache_n];
        if (dev->cache[*hint].data_va != 0 && dev->cache[*hint].key == key) {
            t = &dev->cache[*hint];
        }
    } else {
        // (two keys of one bucket drawn in turn both found: a font's pages, a model's maps)
        uint16_t *b = hint_bucket(dev, key);
        D3d8Texture *c = &dev->cache[b[0]];

        if (c->data_va != 0 && c->key == key) {
            t = c;
        } else if (c = &dev->cache[b[1]], c->data_va != 0 && c->key == key) {
            t = c;
            b[1] = b[0];
            b[0] = (uint16_t)(t - dev->cache);
        }
    }
    if (t == NULL) {
        dev->dstats.tex_scans++;
    }
    for (i = 0; t == NULL && i < dev->tex_cache_n; i++) {
        D3d8Texture *c = &dev->cache[i];
        const D3d8Texture *o = &dev->cache[oldest];

        if (c->data_va != 0 && c->key == key) {
            t = c;
            break;
        }
        if (twin == NULL && c->valid && !c->dirty && c->data_va == im->data_va && c->format == im->format &&
            c->size == im->size && c->palette_va == im->palette_va && !g_texmem_old) {
            twin = c; // (texmem: another header's copy of the same bytes, format and size)
        }
        // (the entry for a new one: an empty one, else the one drawn longest ago that this draw does not use)
        if (c->held == 0 &&
            (o->held != 0 || (o->data_va != 0 && (c->data_va == 0 || o->used_draw == dev->draw ||
                                                  (c->used_draw != dev->draw && c->used_draw < o->used_draw))))) {
            oldest = i;
        }
    }
    if (t == NULL && twin != NULL) {
        // texmem: two headers of one texture (the test title's d40: two of a 640 x 480 picture's, drawn in turn a frame
        // each) share its copy, now the key's; each had its own, of which the arena held one, so each frame made
        // the one it drew again (1.2 MB converted) and gave the other back for it
        t = twin;
        if (g_texverify) {
            g_tv_twins++;
            if (g_tv_lines < TEXVERIFY_LINES) {
                g_tv_lines++;
                WL_LOG_W(D3D8_TAG,
                         "texverify: texture at %08X (%ux%u, format %08X) re-keyed from %08X to %08X (texmem's twin) at "
                         "frame %u, draw %u (%u so far)",
                         (unsigned)im->data_va, (unsigned)t->width, (unsigned)t->height, (unsigned)im->format,
                         (unsigned)t->key, (unsigned)key, (unsigned)dev->frame, (unsigned)dev->stats.draws,
                         (unsigned)g_tv_twins);
            }
        }
        t->key = key;
        dev->dstats.textures_shared++;
    }
    if (t != NULL) {
        hint_note(dev, key, hint, (uint32_t)(t - dev->cache));
    }
    if (t != NULL && t->valid) {
        bool same = t->data_va == im->data_va && t->format == im->format && t->size == im->size &&
                    t->palette_va == im->palette_va;

        bool checked = false;

        if (same && needs_check(dev, t)) {
            const uint8_t *p, *pal;

            checked = true;

            // (the watch armed again before the bytes are read: a store from here on is seen at the next use)
            t->stamp = watch_arm(dev, t);
            t->kept.gen = 0;
            p = d3d8_guest(dev, im->data_va, t->data_bytes);
            pal = t->palette_size != 0 ? d3d8_guest(dev, im->palette_va, t->palette_size * 4u) : NULL;
            dev->dstats.textures_checked++;
            dev->dstats.textures_checked_kb += (t->data_bytes + t->palette_size * 4u) >> 10;
            same = p != NULL && hash(p, t->data_bytes) == t->data_hash &&
                   (t->palette_size == 0 || (pal != NULL && hash(pal, t->palette_size * 4u) == t->palette_hash));
            if (!same && t->used_frame == dev->frame) {
                // (changed after the frame's first use of it: the test title's font cache, a glyph written between two strings)
                dev->dstats.textures_remade_in_frame++;
                if (dev->dstats.textures_remade_in_frame <= 4u || dev->dstats.textures_remade_in_frame % 256u == 0) {
                    // (the first four, then every 256th: whether a change is still seen later in a run)
                    WL_LOG_I(D3D8_TAG, "texture %08X (%ux%u) changed within frame %u, at draw %u: made again (%u so far)",
                             (unsigned)im->data_va, (unsigned)t->width, (unsigned)t->height, (unsigned)dev->frame,
                             (unsigned)dev->stats.draws, (unsigned)dev->dstats.textures_remade_in_frame);
                }
            }
            t->checked_frame = dev->frame;
            t->dirty = false;
        }
        if (same && g_texverify && !checked) {
            texverify_hit(dev, t, im);
        }
        if (same) {
            t->used_frame = dev->frame;
            t->used_draw = dev->draw;
            t->gx_frame = wl_gx_frame_index();
            return t;
        }
    } else if (t != NULL && !t->dirty && t->data_va == im->data_va && t->format == im->format && t->size == im->size &&
               t->palette_va == im->palette_va && (t->retry_frame == 0 || dev->frame < t->retry_frame)) {
        // (one that could not be made: not tried again until it changes; (xi arrayskeep) one refused the room the
        // vertex arrays' region holds, at the next frame: once a frame, the keep's bound ends it if it lasts)
        dev->tex_null_room = t->no_room;
        return NULL;
    }
    // ((xi crowdtex) a texture tried again after it found no room: its count of tries kept across the entry's reuse)
    streak = t != NULL && !t->valid && t->retry_frame != 0 && t->data_va == im->data_va ? t->retry_streak : 0u;
    if (t == NULL) {
        t = &dev->cache[oldest];
        if (t->held != 0) {
            return NULL; // (every entry held: the hold's bound keeps this from happening)
        }
        if (t->image != NULL || t->alpha_image != NULL || t->tlut_entries != NULL) {
            dev->dstats.textures_slot_reused++; // (xi texfirst S3: a texture given back for its entry, not for room)
        }
    } else if (t->valid && t->data_va == im->data_va) {
        // The same texture with other bytes (the test title's font cache, its glyphs written as they are first shown): made
        // again into new memory, the old copy retired after (kept until GX is past the draws that read it: memory.c),
        // so that it never comes back at the address it had while those draws are queued, nor at an address one of
        // its copies had in the last frames (memory.c d3d8_mem_old_copy). GX's texture cache is invalidated either
        // way; an emulator's that knows a texture by its address and a sample of its texels (Dolphin's by default)
        // took a copy back at the address of the one two glyphs before for that one ("Re ei e" for "Reveille").
        old_image = t->image;
        old_alpha = t->alpha_image;
        old_tlut = t->tlut_entries;
        old_frame = t->gx_frame;
        t->image = t->alpha_image = t->tlut_entries = NULL;
        dev->dstats.textures_remade++;
    }
    hint_note(dev, key, hint, (uint32_t)(t - dev->cache));
    if (t->data_va != 0) {
        // (the old copy retired, not waited for; the way before the retire: the GPU done with it before it goes)
        if (!d3d8_retiring(dev)) {
            (void)d3d8_sync(dev, WL_D3D8_WAIT_TEXTURE);
        }
        wl_gx_direct_texture_invalidate();
    }
    entry_free(dev, t);
    t->key = key;
    t->data_va = im->data_va;
    t->format = im->format;
    t->size = im->size;
    t->palette_va = im->palette_va;
    t->checked_frame = t->used_frame = dev->frame;
    t->used_draw = dev->draw;
    t->gx_frame = wl_gx_frame_index();
    // (a copy made again: not at an address its earlier copies had, which an emulator would take for theirs: memory.c)
    d3d8_mem_old_copy(dev, old_image, im->data_va);
    d3d8_mem_old_copy(dev, old_alpha, im->data_va);
    d3d8_mem_old_copy(dev, old_tlut, im->data_va);
    dev->memory.again = old_image != NULL || d3d8_mem_had_copies(dev, im->data_va);
    {
        // (xi texfirst S0: the make's time, its guest faults among it: dstats.make_us)
        uint64_t t0 = wl_platform_time_us();

        made = make(dev, im, t, NULL);
        dev->memory.again = false;
        d3d8_mem_retire(dev, old_image, old_frame);
        d3d8_mem_retire(dev, old_alpha, old_frame);
        d3d8_mem_retire(dev, old_tlut, old_frame);
        if (!made && old_image != NULL) {
            // (no room beside the old copy: made where it was)
            made = make(dev, im, t, NULL);
        }
        dev->dstats.make_us += (uint32_t)(wl_platform_time_us() - t0);
    }
    if (!made) {
        // (kept as a failed entry so it is not tried again each draw; its texture reads as none. One that found no
        // room only because GX was behind and its wait failed is tried again at its next use. (xi crowdtex) With
        // texevict, one that found no room is tried again at the next frame, not left without its texture until it
        // changes; again after 2, 4 ... 32 frames while it finds none, so that one that never fits does not ask for room,
        // and wait for GX, at every frame)
        t->valid = false;
        t->dirty = dev->memory.behind;
        t->no_room = dev->memory.failed != fails || dev->memory.keep_refused || dev->memory.behind;
        dev->tex_null_room = t->no_room;
        if (dev->memory.keep_refused) {
            t->retry_frame = dev->frame + 1u;
        } else if (wl_d3d8_texevict() && dev->memory.failed != fails) {
            t->retry_streak = (uint8_t)(streak < 6u ? streak + 1u : 6u);
            t->retry_frame = dev->frame + (1u << (t->retry_streak - 1u));
        } else {
            t->retry_frame = 0u;
        }
        return NULL;
    }
    t->valid = true;
    // The watch armed over the bytes just read (the device runs under the guest lock and gives it up nowhere
    // between, so no store came in between); without one, a texture made again (its bytes changed: written as it
    // is drawn) is checked at every use for a while
    t->stamp = watch_arm(dev, t);
    t->kept.gen = 0;
    if (t->stamp != 0 && dev->cfg.mem.converted != NULL) {
        // (its guest pages go first where the guest is paged: read again only if this copy goes or they change)
        dev->cfg.mem.converted(dev->cfg.mem.ctx, t->data_va, t->data_bytes);
    }
    hold_offer(dev, t);
    if (old_image != NULL) {
        t->recheck_until = dev->frame + D3D8_TEX_RECHECK_FRAMES;
    }
    return t;
}

static void sampler_of(WlD3d8Device *dev, uint32_t stage, const D3d8Texture *t, WlGxSampler *s) {
    const uint32_t *ts = dev->tss[stage];
    uint32_t mag = ts[WL_D3D8_TSS_MAGFILTER], min = ts[WL_D3D8_TSS_MINFILTER], mip = ts[WL_D3D8_TSS_MIPFILTER];
    uint32_t addr[2] = {ts[WL_D3D8_TSS_ADDRESSU], ts[WL_D3D8_TSS_ADDRESSV]}, k;
    uint8_t wrap[2];
    bool lin = min >= D3D8_TEXF_LINEAR;

    for (k = 0; k < 2; k++) {
        switch (addr[k]) {
        case D3D8_TADDRESS_WRAP: wrap[k] = WL_GX_WRAP_REPEAT; break;
        case D3D8_TADDRESS_MIRROR: wrap[k] = WL_GX_WRAP_MIRROR; break;
        case D3D8_TADDRESS_CLAMP: case D3D8_TADDRESS_CLAMPTOEDGE: wrap[k] = WL_GX_WRAP_CLAMP; break;
        default:
            d3d8_unsupported(dev, D3D8_UNS_TEXTURE_ADDRESS, addr[k]);
            wrap[k] = WL_GX_WRAP_CLAMP;
            break;
        }
        if (!t->pow2) {
            // (GX repeats and mirrors powers of two only)
            wrap[k] = WL_GX_WRAP_CLAMP;
        }
    }
    memset(s, 0, sizeof *s);
    s->wrap_s = wrap[0];
    s->wrap_t = wrap[1];
    s->mag_filter = mag >= D3D8_TEXF_LINEAR ? WL_GX_FILTER_LINEAR : WL_GX_FILTER_NEAREST;
    if (t->levels <= 1u || mip == D3D8_TEXF_NONE) {
        s->min_filter = lin ? WL_GX_FILTER_LINEAR : WL_GX_FILTER_NEAREST;
    } else if (mip == D3D8_TEXF_POINT) {
        s->min_filter = lin ? WL_GX_FILTER_LINEAR_MIP_NEAREST : WL_GX_FILTER_NEAREST_MIP_NEAREST;
    } else {
        s->min_filter = lin ? WL_GX_FILTER_LINEAR_MIP_LINEAR : WL_GX_FILTER_NEAREST_MIP_LINEAR;
    }
    s->pinned = true;
    s->lod_bias = d3d8_f(ts[WL_D3D8_TSS_MIPMAPLODBIAS]);
    if (!(s->lod_bias == s->lod_bias) || s->lod_bias > 4.0f || s->lod_bias < -4.0f) {
        s->lod_bias = 0.0f;
    }
}

// combine3: the stage's sampler made and, from `known` states (sampler_of counts nothing for them), kept with them and
// the texture's shape
static __attribute__((noinline)) void sampler_make(WlD3d8Device *dev, uint32_t stage, const D3d8Texture *t,
                                                   const uint32_t tss[6], bool known, uint8_t shape, WlGxSampler *s) {
    sampler_of(dev, stage, t, s);
    if (!dev->combine3_off && known && stage < D3D8_STAGES) {
        memcpy(dev->sampler_memo[stage].tss, tss, sizeof dev->sampler_memo[stage].tss);
        dev->sampler_memo[stage].shape = shape;
        memcpy(&dev->sampler_memo[stage].s, s, sizeof *s);
        dev->sampler_memo[stage].valid = true;
    }
}

// combine3: the stage's sampler from its memo where the states and the texture's shape are those it was made from,
// else made (sampler_make)
static inline void sampler_kept(WlD3d8Device *dev, uint32_t stage, const D3d8Texture *t, const uint32_t tss[6],
                                bool known, WlGxSampler *s) {
    uint8_t shape = (uint8_t)((t->pow2 ? 1u : 0u) | (t->levels > 1u ? 2u : 0u));

    if (!dev->combine3_off && known && stage < D3D8_STAGES && dev->sampler_memo[stage].valid &&
        dev->sampler_memo[stage].shape == shape) {
        const uint32_t *m = dev->sampler_memo[stage].tss;

        if (((m[0] ^ tss[0]) | (m[1] ^ tss[1]) | (m[2] ^ tss[2]) | (m[3] ^ tss[3]) | (m[4] ^ tss[4]) |
             (m[5] ^ tss[5])) == 0) {
            memcpy(s, &dev->sampler_memo[stage].s, sizeof *s); // (its padding sampler_of's too)
            return;
        }
    }
    sampler_make(dev, stage, t, tss, known, shape, s);
}

static bool address_known(uint32_t a) {
    return a == D3D8_TADDRESS_WRAP || a == D3D8_TADDRESS_MIRROR || a == D3D8_TADDRESS_CLAMP ||
           a == D3D8_TADDRESS_CLAMPTOEDGE;
}

// The stage's texture states the sampler is made from (sampler_of's), and whether they make one without a count
static bool sampler_states(const WlD3d8Device *dev, uint32_t stage, uint32_t out[6]) {
    const uint32_t *ts = dev->tss[stage];

    out[0] = ts[WL_D3D8_TSS_MAGFILTER];
    out[1] = ts[WL_D3D8_TSS_MINFILTER];
    out[2] = ts[WL_D3D8_TSS_MIPFILTER];
    out[3] = ts[WL_D3D8_TSS_ADDRESSU];
    out[4] = ts[WL_D3D8_TSS_ADDRESSV];
    out[5] = ts[WL_D3D8_TSS_MIPMAPLODBIAS];
    return address_known(out[3]) && address_known(out[4]);
}

// Whether map `map` holds `obj` bound with these states since its last bind here, nothing else having touched it
// (gx_shadow.h wl_gx_shadow_map_generation): a bind of it again would change nothing GX holds. `known`: the states
// make a sampler without a count (sampler_states). texbind: a colour-indexed one's palette `tlut_key` (0: none) in TLUT
// slot `slot` too, the slot still holding it (gx_shadow.h wl_gx_shadow_tlut_holds); the memo's palette and slot read for
// those alone (the object's format tells a colour-indexed one's memo from the others')
static inline __attribute__((always_inline)) bool bind_held(WlD3d8Device *dev, uint32_t map, const WlGxTexObj *obj,
                                                            const uint32_t tss[6], bool known, uint32_t tlut_key,
                                                            uint8_t slot) {
    const D3d8BindMemo *m;
    uint32_t d = 0, i;

    if (!known || dev->combine2_off || map >= 8u) {
        return false;
    }
    m = &dev->bind_memo[map];
    if (!dev->combine3_off && (m->obj.opaque[0] != obj->opaque[0] || m->obj.opaque[3] != obj->opaque[3])) {
        // combine3: another texture (its image's address: the console's object's word 3, the host's word 0), the map's
        // last bind being another texture's in nearly every bind not held (the test title's a30: 783k of 848k)
        return false;
    }
    if (!m->valid || m->gen != wl_gx_shadow_map_generation(map)) {
        return false;
    }
    // (the object's words and description; its own sampler not read: the bind gives the stage's)
    for (i = 0; i < 8u; i++) {
        d |= m->obj.opaque[i] ^ obj->opaque[i];
    }
    for (i = 0; i < 6u; i++) {
        d |= m->tss[i] ^ tss[i];
    }
    d |= (uint32_t)(m->obj.width ^ obj->width) | (uint32_t)(m->obj.height ^ obj->height) |
         (uint32_t)(m->obj.format ^ obj->format) | (uint32_t)(m->obj.mips ^ obj->mips) |
         (uint32_t)(m->obj.tlut ^ obj->tlut);
    if (tlut_key != 0u) {
        d |= (m->tlut_key ^ tlut_key) | (uint32_t)(m->tlut_slot ^ slot);
    }
    return d == 0 && (tlut_key == 0u || wl_gx_shadow_tlut_holds(slot, tlut_key));
}

static inline __attribute__((always_inline)) void bind_note(WlD3d8Device *dev, uint32_t map, const WlGxTexObj *obj,
                                                            const uint32_t tss[6], bool known, uint32_t tlut_key,
                                                            uint8_t slot) {
    if (map < 8u) {
        D3d8BindMemo *m = &dev->bind_memo[map];

        m->valid = known && !dev->combine2_off;
        if (m->valid) {
            m->obj = *obj;
            memcpy(m->tss, tss, sizeof m->tss);
            m->gen = wl_gx_shadow_map_generation(map);
            if (tlut_key != 0u) {
                m->tlut_key = tlut_key;
                m->tlut_slot = slot;
            }
        }
    }
}

// The switch d3d8texbindold (wl_d3d8_set_texbind_old): a colour-indexed texture bound whole at every bind, its
// palette's bytes compared, as before
bool d3d8_texbind_off;

void wl_d3d8_set_texbind_old(bool on) {
    if (on && !d3d8_texbind_off) {
        WL_LOG_I(D3D8_TAG, "colour-indexed textures' binds and their palettes compared as before (d3d8texbindold)");
    }
    d3d8_texbind_off = on;
    wl_gx_direct_texbind_old(on); // (wl/platform's half: the palettes' keys and the objects' compare)
}

// A colour-indexed texture's object for stage `stage`: its palette in TLUT slot `stage`, the stage's sampler
static void c8_object(const D3d8Texture *t, uint32_t stage, const WlGxSampler *s, WlGxTexObj *obj) {
    WlGxTexDesc desc;

    *obj = t->obj;
    memset(&desc, 0, sizeof desc);
    desc.image = t->image;
    desc.width = t->width;
    desc.height = t->height;
    desc.format = t->gx_format;
    desc.mips = t->levels;
    desc.tlut = (uint8_t)stage;
    desc.sampler = *s;
    (void)wl_gx_tex_init_ex(obj, &desc);
}

_Static_assert(sizeof(WlGxSampler) == 3u * sizeof(uint32_t), "a sampler is three words");

// texbind: c8_object's object from the device's memo where it was made for the same palette's key, image, shape, stage
// and sampler: the same words (c8_object reads nothing else; t->obj, read where the make fails, is made from the same;
// a key is its palette's bytes' and may be another texture's, the image and shape tell textures apart), else made and kept
static void c8_object_kept(WlD3d8Device *dev, const D3d8Texture *t, uint32_t stage, const WlGxSampler *s,
                           WlGxTexObj *obj) {
    struct D3d8C8Memo *m = &dev->c8_memo[(t->tlut.key * 4u + stage) & (D3D8_C8_MEMO - 1u)];
    uint32_t a[3], b[3], shape = (uint32_t)t->width | (uint32_t)t->height << 11 | (uint32_t)t->levels << 22;

    memcpy(a, s, sizeof a); // (its padding sampler_of's zeros, as the memo's)
    memcpy(b, &m->s, sizeof b);
    if (m->tlut_key == t->tlut.key && m->image == t->image && m->shape == shape && m->stage == stage &&
        ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2])) == 0) {
        *obj = m->obj;
        return;
    }
    c8_object(t, stage, s, obj);
    m->tlut_key = t->tlut.key;
    m->image = t->image;
    m->shape = shape;
    m->s = *s;
    m->stage = (uint8_t)stage;
    m->obj = *obj;
}

// A colour-indexed texture's bind: its palette in TLUT slot `stage`
static __attribute__((noinline)) void bind_c8(WlD3d8Device *dev, uint32_t stage, uint32_t map, const D3d8Texture *t) {
    WlGxSampler s;
    WlGxTexObj obj;
    uint32_t tss[6];
    bool known;

    dev->dstats.tb_c8_binds++;
    if (d3d8_texbind_off || t->tlut.key == 0u || stage >= WL_GX_SHADOW_TLUT_SLOTS) {
        // (its entries looked at at every bind, as before)
        sampler_of(dev, stage, t, &s);
        c8_object(t, stage, &s, &obj);
        wl_gx_direct_texture(map, &obj, &s, &t->tlut);
        if (map < 8u) {
            dev->bind_memo[map].valid = false;
        }
        return;
    }
    // texbind: held as the others are while the map holds its object (the memo's the texture's own, its slot and
    // palette beside) and the slot its palette; else its sampler from the stage's memo (sampler_of's same words) and
    // its object from the device's (c8_object_kept)
    known = sampler_states(dev, stage, tss);
    if (bind_held(dev, map, &t->obj, tss, known, t->tlut.key, (uint8_t)stage)) {
        dev->dstats.binds_held++;
        dev->dstats.tb_c8_held++;
        return;
    }
    sampler_kept(dev, stage, t, tss, known, &s);
    c8_object_kept(dev, t, stage, &s, &obj);
    wl_gx_direct_texture(map, &obj, &s, &t->tlut);
    bind_note(dev, map, &t->obj, tss, known, t->tlut.key, (uint8_t)stage);
}

void d3d8_texture_bind(WlD3d8Device *dev, uint32_t stage, uint32_t map, const D3d8Texture *t) {
    WlGxSampler s;
    uint32_t tss[6];
    bool known;

    if (t->gx_format == WL_GX_TEX_C8) {
        bind_c8(dev, stage, map, t);
        return;
    }
    known = sampler_states(dev, stage, tss);
    if (bind_held(dev, map, &t->obj, tss, known, 0u, 0u)) {
        dev->dstats.binds_held++;
        return;
    }
    sampler_kept(dev, stage, t, tss, known, &s);
    wl_gx_direct_texture(map, &t->obj, &s, NULL); // (the object as made: not copied)
    bind_note(dev, map, &t->obj, tss, known, 0u, 0u);
}

void d3d8_texture_bind_alpha(WlD3d8Device *dev, uint32_t stage, uint32_t map, const D3d8Texture *t) {
    WlGxSampler s;
    uint32_t tss[6];
    bool known = sampler_states(dev, stage, tss);

    if (bind_held(dev, map, &t->alpha_obj, tss, known, 0u, 0u)) {
        dev->dstats.binds_held++;
        return;
    }
    sampler_kept(dev, stage, t, tss, known, &s);
    wl_gx_direct_texture(map, &t->alpha_obj, &s, NULL);
    bind_note(dev, map, &t->alpha_obj, tss, known, 0u, 0u);
}

// (xi zonegx 3, 2026-11-27) a bind kept by its caller (draw_zgx.inc's wl_d3d8_zgx_bind_*): stage `stage`'s six sampler states
// and the sampler d3d8_texture_bind makes of them for t (sampler_states, sampler_kept: its calls, made once), then that bind's
// steps after its sampler with them given (bind_held, the object sent, bind_note): the stage's states not read again
void d3d8_texture_sampler_of_stage(WlD3d8Device *dev, uint32_t stage, const D3d8Texture *t, uint32_t tss[6], bool *known,
                                   WlGxSampler *s) {
    *known = sampler_states(dev, stage, tss);
    sampler_kept(dev, stage, t, tss, *known, s);
}

void d3d8_texture_bind_given(WlD3d8Device *dev, uint32_t map, const WlGxTexObj *obj, const uint32_t tss[6], bool known,
                             const WlGxSampler *s) {
    if (bind_held(dev, map, obj, tss, known, 0u, 0u)) {
        dev->dstats.binds_held++;
        return;
    }
    wl_gx_direct_texture(map, obj, s, NULL);
    bind_note(dev, map, obj, tss, known, 0u, 0u);
}

// ---- xi texfirst S0: the census (wl_d3d8_texture_census) ----------------------------------------------------------

// a piece's bytes: the arena's record of it, else (the heap's) what its maker asked for
static uint32_t piece_bytes(const WlD3d8Device *dev, const void *p, size_t asked) {
    uint32_t n;

    if (p == NULL) {
        return 0;
    }
    n = d3d8_arena_size(&dev->memory.arena, p);
    return n != 0 ? n : (uint32_t)asked;
}

// (a live entry's bytes' identity and its KB, for the duplicates: gathered, then sorted, so the census reads each entry
// once; a scan of the cache for each would read it 512 times over)
typedef struct CensusKey {
    uint32_t hash, format, size, palette_hash, bytes;
} CensusKey;

static int census_key_cmp(const void *a, const void *b) {
    const CensusKey *x = a, *y = b;

    if (x->hash != y->hash) {
        return x->hash < y->hash ? -1 : 1;
    }
    if (x->format != y->format) {
        return x->format < y->format ? -1 : 1;
    }
    if (x->size != y->size) {
        return x->size < y->size ? -1 : 1;
    }
    return x->palette_hash < y->palette_hash ? -1 : x->palette_hash > y->palette_hash ? 1 : 0;
}

static unsigned census_class(const D3d8Texture *t) {
    switch (t->gx_format) {
    case WL_GX_TEX_RGBA8: return WL_D3D8_TC_RGBA8;
    case WL_GX_TEX_RGB565: return WL_D3D8_TC_RGB565;
    case WL_GX_TEX_RGB5A3: return WL_D3D8_TC_RGB5A3;
    case WL_GX_TEX_I8: return WL_D3D8_TC_I8;
    case WL_GX_TEX_IA8: return WL_D3D8_TC_IA8;
    case WL_GX_TEX_I4: return WL_D3D8_TC_I4;
    case WL_GX_TEX_IA4: return WL_D3D8_TC_IA4;
    case WL_GX_TEX_CMPR: return t->alpha_image != NULL ? WL_D3D8_TC_CMPR_I4 : WL_D3D8_TC_CMPR;
    case WL_GX_TEX_C8: return WL_D3D8_TC_C8;
    default: return WL_D3D8_TC_OTHER;
    }
}

void wl_d3d8_texture_census(const WlD3d8Device *dev, WlD3d8TexCensus *out) {
    // (the duplicates' keys, 10 KB from the heap for the call alone: the log's every 2 s, none held between; without
    // them no duplicates are counted)
    CensusKey *keys;
    uint64_t kb[WL_D3D8_TC_COUNT], own[WL_D3D8_OWNER_COUNT], live = 0, i4 = 0, const_i4 = 0, dup = 0;
    const D3d8Arena *a;
    uint32_t i, n = 0;

    memset(out, 0, sizeof *out);
    if (dev == NULL) {
        return;
    }
    memset(kb, 0, sizeof kb);
    memset(own, 0, sizeof own);
    keys = malloc(D3D8_TEX_CACHE * sizeof *keys);
    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        const D3d8Texture *t = &dev->cache[i];
        uint32_t main, alpha, tlut, all;
        unsigned c;

        if (!t->valid || t->image == NULL) {
            continue;
        }
        main = piece_bytes(dev, t->image, wl_gx_tex_bytes_mips((WlGxTexFormat)t->gx_format, t->width, t->height,
                                                               t->levels));
        alpha = piece_bytes(dev, t->alpha_image, wl_gx_tex_bytes_mips(WL_GX_TEX_I4, t->width, t->height, t->levels));
        tlut = piece_bytes(dev, t->tlut_entries, (size_t)t->tlut.count * 2u);
        all = main + alpha + tlut;
        c = census_class(t);
        out->live++;
        live += all;
        out->count[c]++;
        kb[c] += main + tlut;
        i4 += alpha;
        if (t->alpha_const) {
            out->alpha_const++;
            const_i4 += alpha;
            out->alpha_none += t->alpha_form == D3D8_ALPHA_NONE;
            out->alpha_tile += t->alpha_form == D3D8_ALPHA_TILE;
        }
        if ((t->census & D3D8_CENSUS_MEASURED) != 0) {
            unsigned ac = (t->census >> 2) & 3u;

            out->rgba8_measured++;
            out->rgba8_colours[t->census & 3u]++;
            out->rgba8_alpha[ac < 3u ? ac : D3D8_CENSUS_ALPHA_OTHER]++;
            if ((t->census & D3D8_CENSUS_GREY) != 0) {
                out->rgba8_grey++;
                out->rgba8_grey_ff += ac == D3D8_CENSUS_ALPHA_FF;
            }
        }
        if (keys != NULL) {
            keys[n].hash = t->data_hash;
            keys[n].format = t->format;
            keys[n].size = t->size;
            keys[n].palette_hash = t->palette_hash;
            keys[n].bytes = all;
            n++;
        }
    }
    // duplicates: every entry after the first of its bytes' hash, format, size and palette
    if (keys != NULL) {
        qsort(keys, n, sizeof *keys, census_key_cmp);
        for (i = 1; i < n; i++) {
            if (census_key_cmp(&keys[i - 1u], &keys[i]) == 0) {
                out->dup++;
                dup += keys[i].bytes;
            }
        }
        free(keys);
    }
    for (i = 0; i < WL_D3D8_TC_COUNT; i++) {
        out->kb[i] = (uint32_t)(kb[i] >> 10);
    }
    out->live_kb = (uint32_t)(live >> 10);
    out->i4_kb = (uint32_t)(i4 >> 10);
    out->alpha_const_i4_kb = (uint32_t)(const_i4 >> 10);
    out->dup_kb = (uint32_t)(dup >> 10);
    a = &dev->memory.arena;
    for (i = 0; i < a->count && a->owners != NULL; i++) {
        own[a->owners[i] < WL_D3D8_OWNER_COUNT ? a->owners[i] : WL_D3D8_OWNER_SCRATCH] += a->blocks[i].bytes;
    }
    for (i = 0; i < WL_D3D8_OWNER_COUNT; i++) {
        out->owner_kb[i] = (uint32_t)(own[i] >> 10);
    }
    out->retired_kb = dev->memory.retired_bytes >> 10;
}

// (xi zone Z4, 2026-11-24) a texture a record kept looked at again without the stage lookup (d3d8_texture's): the same copy
// (the entry holds the key, its valid copy's three memories the record's) and its bytes not written since (needs_check:
// the write watch asked, as a lookup asks it), its use stamped as a lookup stamps it; false: nothing stamped but the watch's
// kept answers, the draw takes the old path, which reads the bytes if they changed and makes the copy again
bool d3d8_texture_touch(WlD3d8Device *dev, D3d8Texture *t, uint32_t key, const void *const img[3]) {
    if (t == NULL || t->data_va == 0 || !t->valid || t->key != key || t->image != img[0] || t->alpha_image != img[1] ||
        t->tlut_entries != img[2] || needs_check(dev, t)) {
        return false;
    }
    t->used_frame = dev->frame;
    t->used_draw = dev->draw;
    t->gx_frame = wl_gx_frame_index();
    return true;
}
