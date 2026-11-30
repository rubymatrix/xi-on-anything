// SPDX-License-Identifier: MIT
// xbox/d3d8/device: a draw from the vertex buffers' arrays as a GX display list (dlist, wave fps11; d3d8_internal.h).
// A draw that GX reads from arrays (vbcache.c: a rigid draw's v0 and coordinates, a skinned draw's kept words) still
// had the processor read its 16-bit indices from the guest (draw.c index_read) and write each vertex's bytes into the
// FIFO: an index for each indexed attribute, a skinned vertex's matrix byte(s), the words every vertex sends
// (emit_index, emit_matrix_index; a30's skinned arrays alone ~25k references a frame). Those bytes are the same at every
// draw while the indices, the layout's stores and those words are, so they are recorded once into a display list
// (gx_direct.h: the FIFO writer's loops into memory) and the list is called after: GX reads it by DMA, the processor
// writes the call's nine bytes and reads none of the indices.
//
// An entry is kept by the draw's indices (their address and count, the base vertex, the primitive), made at an array
// draw that read them, under the runtime's write watch (WlD3d8Memory.watch, as vbcache.c's streams) and a Lock
// (d3d8_dlist_invalidate). A later draw that finds it unchanged takes its range (the smallest and largest index) and
// does not read the indices (draw.c reads them only where its references are needed after all); found written, its
// lists are given up and it is noted again from that draw's read, and one written DL_STALE_MAX times is left alone
// for DL_RETRY_FRAMES. An array draw that found its indices unchanged calls its list of the same bytes, the key: the
// layout's shape (its vertex stores), the references' base, the words every vertex sends, a skinned draw's matrix
// bytes' version (vbcache.c: another at every write of them); without one it records one (the indices read then) and
// calls it. An entry keeps DL_VARIANTS lists (a buffer drawn in passes of other layouts or words), one made again in
// the least recently called one's place; lists made DL_REMADE_MAX times with none called between are not made again
// for a while (words that change at every frame).
//
// Memory: a region of D3D8_DL_DEFAULT_KB from the heap, had at the first draw that looks (the boot's menu: a block
// made once, early, not carved from the heap during a level), the lists a heap inside it (wl/platform/mem_heap.h:
// 32-byte aligned, GX.pdf 4.6.1 p28 and Appendix C); the least recently called lists that GX is past given up for room,
// none called this frame or the one before (a frame that draws more than the region holds draws the rest as before
// rather than make lists each in another's place); a frame that found no room for a list looks for none as large
// again. A list given up is freed once GX has finished the last frame that called it (wl_gx_frame_retired: the GP
// reads a list while it executes the call, GX.pdf 4.6.2 p30; the frames overlap: device.c), never written in place.
// The switch "d3d8dlistold" (WL_XB_D3D8DLISTOLD=1): every draw's indices read and its primitives sent, as before.
#include <stdlib.h>
#include <string.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/mem_heap.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    DL_ENTRIES = 512,
    DL_BUCKETS = 256,
    DL_NONE = 0xFFFFu,
    DL_VARIANTS = 2,
    DL_PENDING = 512,     // lists given up that GX may still read
    DL_STALE_MAX = 3,     // indices found written this many times: left alone for a while
    DL_REMADE_MAX = 4,    // lists made in a row with none of the entry's called between: none made for a while
    DL_RETRY_FRAMES = 120,
};

typedef struct DlList {
    WlGxDirectList gl;               // (gl.bytes 0: none)
    uint32_t words[D3D8_DL_WORDS];   // the key: the words every vertex sends, the references' base, the matrix
    uint32_t base, version;          // bytes' version (0: a rigid draw's)
    uint32_t used_frame, gx_frame;   // the device's frame and GX's at its last call
    uint8_t nwords;
} DlList;

typedef struct DlEntry {
    uint32_t va, count, base, prim; // the key
    uint32_t hash;
    uint32_t stamp;    // the watch's over the indices' bytes
    D3d8WatchKept kept; // watchask: its "not written" kept (d3d8_watch_kept; gen 0: none)
    uint32_t l16, h16; // the indices' smallest and largest
    uint32_t seen;     // the device's frame at its last look
    uint32_t retry;    // (stale, remade) the frame it is taken again
    uint16_t next;     // its bucket's next
    bool live;
    bool dirty;        // a Lock of its indices since the watch was armed
    bool renote;       // its range to be noted from the next draw's read (the watch armed again before it)
    uint8_t stale;     // times found written
    uint8_t remade;    // lists made since one of its own was last called
    uint64_t sum;      // its indices' bytes' sum when they were read (indices_sum)
    DlList list[DL_VARIANTS];
} DlEntry;

typedef struct D3d8Dlist D3d8Dlist;

struct D3d8Dlist {
    DlEntry e[DL_ENTRIES];
    uint16_t bucket[DL_BUCKETS];
    uint32_t live_n;
    void *block;    // the region's memory (NULL: none had)
    uint32_t budget;
    WlHeap heap;
    struct {
        void *p;
        uint32_t gx_frame;
    } pending[DL_PENDING]; // a ring, oldest first
    uint32_t pending_head, pending_count;
    uint32_t full_frame, full_need; // the device's frame a list of full_need bytes found no room in
    uint32_t called_bytes;          // (dl_call_kb's remainder)
    uint32_t made_bytes;            // (dl_made_kb's)
    bool called;                    // a list called since the region was had (GX waited for before it is freed)
};

static bool g_dlist_old; // (the switch d3d8dlistold: wl_d3d8_set_dlist_old)
static uint32_t g_dlist_kb = D3D8_DL_DEFAULT_KB; // (the region's size: d3d8_dlist_set_kb)

void wl_d3d8_set_dlist_old(bool on) {
    if (on && !g_dlist_old) {
        WL_LOG_I(D3D8_TAG, "draws from the arrays: every draw's indices read and its primitives sent (d3d8dlistold)");
    }
    g_dlist_old = on;
}

void d3d8_dlist_set_kb(uint32_t kb) {
    g_dlist_kb = kb != 0 ? kb : (uint32_t)D3D8_DL_DEFAULT_KB;
}

bool d3d8_dlist_old(void) {
    return g_dlist_old;
}

bool d3d8_dlist_on(const WlD3d8Device *dev) {
    return !g_dlist_old && d3d8_vbcache_on(dev);
}

static D3d8Dlist *cache_get(WlD3d8Device *dev) {
    if (dev->dl == NULL) {
        D3d8Dlist *c = calloc(1, sizeof *c);
        uint32_t i;

        if (c == NULL) {
            return NULL;
        }
        for (i = 0; i < DL_BUCKETS; i++) {
            c->bucket[i] = DL_NONE;
        }
        c->budget = g_dlist_kb << 10;
        c->full_need = 0xFFFFFFFFu; // (no frame has found no room yet)
        c->block = malloc(c->budget + 32u); // (the heap trims it to 32-byte alignment)
        if (c->block != NULL) {
            wl_heap_init(&c->heap, c->block, c->budget + 32u, "d3d8 display lists");
        } else {
            dev->dstats.dl_nomem++;
        }
        dev->dl = c;
    }
    return dev->dl;
}

static uint32_t key_hash(uint32_t va, uint32_t count, uint32_t base, uint32_t prim) {
    uint32_t h = va * 0x9E3779B1u ^ count * 0x85EBCA77u ^ base * 0xC2B2AE3Du ^ prim * 0x27D4EB2Fu;

    return h ^ (h >> 15);
}

// the lists given up that GX has finished with freed (all: GX waited for)
static void pending_release(D3d8Dlist *c, bool all) {
    while (c->pending_count != 0 && (all || wl_gx_frame_retired(c->pending[c->pending_head].gx_frame))) {
        (void)wl_heap_free(&c->heap, c->pending[c->pending_head].p);
        c->pending_head = (c->pending_head + 1u) % DL_PENDING;
        c->pending_count--;
    }
}

// a list given up: freed once GX is past the last frame that called it
static void list_drop(WlD3d8Device *dev, D3d8Dlist *c, DlList *l) {
    if (l->gl.bytes == 0) {
        return;
    }
    if (c->pending_count == DL_PENDING) {
        (void)d3d8_sync(dev, WL_D3D8_WAIT_VBCACHE); // (the ring full: GX waited for, every list given up freed)
        pending_release(c, true);
    }
    c->pending[(c->pending_head + c->pending_count) % DL_PENDING].p = (void *)(uintptr_t)l->gl.data;
    c->pending[(c->pending_head + c->pending_count) % DL_PENDING].gx_frame = l->gx_frame;
    c->pending_count++;
    memset(l, 0, sizeof *l);
}

static void lists_drop(WlD3d8Device *dev, D3d8Dlist *c, DlEntry *e) {
    unsigned v;

    for (v = 0; v < DL_VARIANTS; v++) {
        list_drop(dev, c, &e->list[v]);
    }
}

static void entry_drop(WlD3d8Device *dev, D3d8Dlist *c, DlEntry *e) {
    uint16_t *link = &c->bucket[e->hash % DL_BUCKETS], self = (uint16_t)(e - c->e);

    lists_drop(dev, c, e);
    while (*link != DL_NONE && *link != self) {
        link = &c->e[*link].next;
    }
    if (*link == self) {
        *link = e->next;
    }
    e->live = false;
    c->live_n--;
}

static bool written(WlD3d8Device *dev, DlEntry *e) {
    uint32_t bytes = 2u * e->count;

    // (watchask: not asked again while its "not written" is kept)
    return e->dirty || d3d8_watch_spans(dev, 1u, &e->va, &bytes, &e->stamp, &e->kept);
}

// The sum of the indices' bytes (64-bit FNV-1a over 32-bit words, the last few bytes alone): a store the write watch
// sees in their pages, or a Lock, that leaves them as they were keeps their lists (the test title's world draws: their index
// buffers' pages are stored into at every frame, their bytes the same)
static uint64_t indices_sum(const uint8_t *b, uint32_t bytes) {
    uint64_t h = 0xCBF29CE484222325ull;
    uint32_t i, w;

    for (i = 0; i + 4u <= bytes; i += 4u) {
        memcpy(&w, b + i, sizeof w);
        h = (h ^ w) * 0x100000001B3ull;
    }
    for (; i < bytes; i++) {
        h = (h ^ b[i]) * 0x100000001B3ull;
    }
    return h;
}

// the watch armed over the entry's indices: false when they cannot be watched
static bool watch_arm(WlD3d8Device *dev, DlEntry *e) {
    const WlD3d8Memory *m = &dev->cfg.mem;

    e->dirty = false;
    e->kept.gen = 0;
    e->stamp = m->watch(m->ctx, e->va, 2u * e->count);
    return e->stamp != 0;
}

bool d3d8_dlist_indices(WlD3d8Device *dev, const D3d8DrawSource *src, uint32_t prim, uint32_t count, uint32_t *l16,
                        uint32_t *h16, D3d8DlHit *hit) {
    D3d8Dlist *c;
    DlEntry *e = NULL;
    uint32_t h;
    uint16_t at;
    bool w;

    memset(hit, 0, sizeof *hit);
    // (a line loop's or quad strip's references are moved by prims_order: those read at once, as their count's)
    if (!d3d8_dlist_on(dev) || src->idx_va == 0 || src->up_va != 0 || src->imm != NULL || prim == 3u || prim == 9u ||
        count == 0 || count > 0x7FFFFFFFu || src->idx16 == NULL || (c = cache_get(dev)) == NULL || c->block == NULL) {
        return false;
    }
    hit->keyed = true;
    hit->idx = src->idx16;
    hit->va = src->idx_va;
    hit->count = count;
    hit->base = src->idx_base;
    hit->prim = prim;
    h = key_hash(hit->va, count, hit->base, prim);
    for (at = c->bucket[h % DL_BUCKETS]; at != DL_NONE; at = c->e[at].next) {
        const DlEntry *x = &c->e[at];

        if (x->hash == h && x->va == hit->va && x->count == count && x->base == hit->base && x->prim == prim) {
            e = &c->e[at];
            break;
        }
    }
    if (e == NULL) {
        return false; // (an entry is made at its emit if it is an array draw: d3d8_dlist_noted)
    }
    e->seen = dev->frame;
    if (e->stale >= DL_STALE_MAX) {
        if ((int32_t)(dev->frame - e->retry) < 0) {
            hit->keyed = false; // (left alone a while)
            return false;
        }
        e->stale = 0;
        e->renote = true;
    }
    w = !e->renote && written(dev, e);
    if (w && indices_sum(src->idx16, 2u * count) == e->sum) {
        // (stored into or locked, their bytes as they were: kept, watched again)
        dev->dstats.dl_same++;
        if (!watch_arm(dev, e)) {
            entry_drop(dev, c, e);
            hit->keyed = false;
            return false;
        }
    } else if (e->renote || w) {
        // (written since: its lists given up, the watch armed again before this draw reads them, its range noted
        // from that read)
        if (!e->renote) {
            lists_drop(dev, c, e);
            e->stale++;
            e->retry = dev->frame + DL_RETRY_FRAMES;
            dev->dstats.dl_written++;
        }
        e->renote = true;
        if (!watch_arm(dev, e)) {
            entry_drop(dev, c, e);
            hit->keyed = false;
            return false;
        }
        hit->entry = e;
        return false;
    }
    hit->entry = e;
    hit->unread = true;
    *l16 = e->l16;
    *h16 = e->h16;
    dev->dstats.dl_known++;
    return true;
}

// the least recently looked at entry not this frame's or the last's: NULL when none
static DlEntry *entry_least(const WlD3d8Device *dev, D3d8Dlist *c) {
    DlEntry *best = NULL;
    uint32_t i;

    for (i = 0; i < DL_ENTRIES; i++) {
        DlEntry *e = &c->e[i];

        if (e->live && dev->frame - e->seen >= 2u && (best == NULL || (int32_t)(e->seen - best->seen) < 0)) {
            best = e;
        }
    }
    return best;
}

void d3d8_dlist_noted(WlD3d8Device *dev, D3d8DlHit *hit) {
    D3d8Dlist *c = dev->dl;
    DlEntry *e = (DlEntry *)hit->entry;
    uint32_t i;

    if (!hit->keyed || c == NULL || c->block == NULL) {
        return;
    }
    if (e != NULL) {
        if (e->renote) {
            e->l16 = hit->l16; // (read after the watch was armed again: d3d8_dlist_indices)
            e->sum = indices_sum(hit->idx, 2u * e->count);
            e->h16 = hit->h16;
            e->renote = false;
        }
        return;
    }
    // (a new entry: its indices were read in this draw, and the guest does not run before the watch is armed: the
    // draw is one of its calls)
    for (i = c->live_n < DL_ENTRIES ? 0u : DL_ENTRIES; i < DL_ENTRIES && c->e[i].live; i++) {
    }
    e = i < DL_ENTRIES ? &c->e[i] : entry_least(dev, c);
    if (e == NULL) {
        dev->dstats.dl_refused++;
        return;
    }
    if (e->live) {
        entry_drop(dev, c, e);
    }
    memset(e, 0, sizeof *e);
    e->va = hit->va;
    e->count = hit->count;
    e->base = hit->base;
    e->prim = hit->prim;
    e->hash = key_hash(e->va, e->count, e->base, e->prim);
    e->l16 = hit->l16;
    e->h16 = hit->h16;
    e->sum = indices_sum(hit->idx, 2u * e->count);
    e->seen = dev->frame;
    if (!watch_arm(dev, e)) {
        return; // (not watched: not kept)
    }
    e->live = true;
    e->next = c->bucket[e->hash % DL_BUCKETS];
    c->bucket[e->hash % DL_BUCKETS] = (uint16_t)(e - c->e);
    c->live_n++;
    dev->dstats.dl_entries++;
}

static void called(WlD3d8Device *dev, D3d8Dlist *c, DlList *l) {
    l->used_frame = dev->frame;
    l->gx_frame = wl_gx_frame_index();
    c->called = true;
    c->called_bytes += l->gl.bytes;
    dev->dstats.dl_call_kb += c->called_bytes >> 10;
    c->called_bytes &= 1023u;
    dev->dstats.dl_calls++;
    dev->dstats.dl_call_vertices += l->gl.vertices;
}

bool d3d8_dlist_call(WlD3d8Device *dev, D3d8DlHit *hit, uint64_t shape, uint32_t base, const uint32_t *words,
                     uint32_t n, uint32_t version) {
    DlEntry *e = (DlEntry *)hit->entry;
    unsigned v;

    if (e == NULL || !hit->unread || n > D3D8_DL_WORDS) {
        return false;
    }
    for (v = 0; v < DL_VARIANTS; v++) {
        DlList *l = &e->list[v];

        if (l->gl.bytes != 0 && l->gl.shape == shape && l->base == base && l->version == version && l->nwords == n &&
            (n == 0 || memcmp(l->words, words, n * sizeof *words) == 0)) {
            if (!wl_gx_direct_list_call(&l->gl)) {
                return false;
            }
            called(dev, dev->dl, l);
            e->remade = 0;
            return true;
        }
    }
    return false;
}

// the least recently called list not this frame's or the last's whose last frame GX has finished (given up for room,
// its memory freed at once): NULL when none
static DlList *list_least(const WlD3d8Device *dev, D3d8Dlist *c) {
    DlList *best = NULL;
    uint32_t i;
    unsigned v;

    for (i = 0; i < DL_ENTRIES; i++) {
        for (v = 0; c->e[i].live && v < DL_VARIANTS; v++) {
            DlList *l = &c->e[i].list[v];

            if (l->gl.bytes != 0 && dev->frame - l->used_frame >= 2u && wl_gx_frame_retired(l->gx_frame) &&
                (best == NULL || (int32_t)(l->used_frame - best->used_frame) < 0)) {
                best = l;
            }
        }
    }
    return best;
}

void *d3d8_dlist_room(WlD3d8Device *dev, D3d8DlHit *hit, uint32_t bytes) {
    D3d8Dlist *c = dev->dl;
    DlEntry *e = (DlEntry *)hit->entry;
    void *p;

    if (e == NULL || !hit->unread || c == NULL || c->block == NULL) {
        return NULL;
    }
    if (e->remade >= DL_REMADE_MAX) {
        if ((int32_t)(dev->frame - e->retry) < 0) {
            dev->dstats.dl_refused++;
            return NULL;
        }
        e->remade = 0;
    }
    if (bytes == 0 || bytes > c->budget / 8u) {
        dev->dstats.dl_refused++; // (a list of more than an eighth of the room: the draw sent as before)
        return NULL;
    }
    if (c->full_frame == dev->frame && bytes >= c->full_need) {
        dev->dstats.dl_nomem++;
        return NULL;
    }
    pending_release(c, false);
    p = wl_heap_alloc(&c->heap, bytes, 32u, __FILE__, __LINE__, 0);
    while (p == NULL) {
        DlList *l = list_least(dev, c);

        if (l == NULL) {
            c->full_frame = dev->frame;
            c->full_need = bytes;
            dev->dstats.dl_nomem++;
            return NULL;
        }
        list_drop(dev, c, l);
        pending_release(c, false);
        p = wl_heap_alloc(&c->heap, bytes, 32u, __FILE__, __LINE__, 0);
    }
    return p;
}

bool d3d8_dlist_made(WlD3d8Device *dev, D3d8DlHit *hit, void *room, const WlGxDirectList *list, uint32_t base,
                     const uint32_t *words, uint32_t n, uint32_t version) {
    D3d8Dlist *c = dev->dl;
    DlEntry *e = (DlEntry *)hit->entry;
    DlList *l = NULL;
    unsigned v;

    if (c == NULL || e == NULL || room == NULL) {
        return false;
    }
    if (list == NULL || list->bytes == 0 || list->data != room || n > D3D8_DL_WORDS) {
        (void)wl_heap_free(&c->heap, room); // (never called: free at once)
        dev->dstats.dl_failed++;
        return false;
    }
    // (its place: a free one, else the least recently called of the entry's)
    for (v = 0; v < DL_VARIANTS; v++) {
        if (e->list[v].gl.bytes == 0) {
            l = &e->list[v];
            break;
        }
        if (l == NULL || (int32_t)(e->list[v].used_frame - l->used_frame) < 0) {
            l = &e->list[v];
        }
    }
    if (l->gl.bytes != 0) {
        list_drop(dev, c, l);
        dev->dstats.dl_remade++;
    }
    l->gl = *list;
    memcpy(l->words, words, n * sizeof *words);
    l->nwords = (uint8_t)n;
    l->base = base;
    l->version = version;
    l->used_frame = dev->frame;
    l->gx_frame = wl_gx_frame_index();
    // (makes with none of the entry's lists found again between them: words that change at every draw, more passes
    // than its lists: none made for a while)
    if (++e->remade >= DL_REMADE_MAX) {
        e->retry = dev->frame + DL_RETRY_FRAMES;
    }
    c->made_bytes += list->bytes;
    dev->dstats.dl_made_kb += c->made_bytes >> 10;
    c->made_bytes &= 1023u;
    dev->dstats.dl_made++;
    if (!wl_gx_direct_list_call(&l->gl)) {
        return false; // (kept: the draw sends its primitives itself)
    }
    called(dev, c, l);
    return true;
}

void d3d8_dlist_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    D3d8Dlist *c = dev->dl;
    uint32_t i;

    if (c == NULL || bytes == 0) {
        return;
    }
    for (i = 0; i < DL_ENTRIES; i++) {
        DlEntry *e = &c->e[i];

        if (e->live && (va - e->va < 2u * e->count || e->va - va < bytes)) {
            e->dirty = true;
        }
    }
}

void d3d8_dlist_free(WlD3d8Device *dev) {
    D3d8Dlist *c = dev->dl;

    if (c == NULL) {
        return;
    }
    if (c->called) {
        (void)d3d8_sync(dev, WL_D3D8_WAIT_VBCACHE); // (GX past every list called)
    }
    free(c->block);
    free(c);
    dev->dl = NULL;
}
