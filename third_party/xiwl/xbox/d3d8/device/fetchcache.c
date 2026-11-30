// SPDX-License-Identifier: MIT
// xbox/d3d8/device: a vertex buffer's converted inputs kept across draws. Most of the vertices the processor transforms
// are of buffers nothing writes: the test title's characters and objects, drawn every frame (and several times a frame) with new
// constants, so the same bytes were converted again at each draw (vertex.c d3d8_fetch_draw: 99% of the 220M
// element-vertices fetched in a play of the menu, a10's fight and d40 were of an unchanged buffer drawn before, 23% in
// the same frame). The conversions that cost (a packed normal, a normalized short, a byte's or a colour's components:
// a table's load or an integer's float for each) are kept as the floats they make, only the components the type gives
// (a NORMPACKED3's x, y and z: its w is 1), and copied into the draw's input registers at its next draw; the floats
// (FLOAT1..4, FLOAT2H) are converted as before: their bytes are the floats already, and a copy costs what their
// conversion does.
//
// An entry is kept by the draw's vertex count and each kept register's element (the address of its first vertex, the
// stream's stride, the type), as vbcache.c's: a draw of the same vertices of the same buffer finds it whichever
// program reads them. Its streams' bytes are under the runtime's write watch (WlD3d8Memory.watch, as the textures'
// and vbcache.c's), and a Lock of them (wl_d3d8_invalidate) marks it: either at its next draw has its floats given up
// and the draw fetched as before. An entry is first only seen (the watch armed, no memory): its floats are made at its
// next draw if its bytes did not change in between, so a buffer written every frame costs a watch and no copy; one
// found changed three times is left alone for FC_RETRY_FRAMES. Without a watch (the guest not paged: the host without
// a frame limit, tests without one) nothing is kept. The inputs a draw reads are the fetch's to the bit: the floats
// are the fetch's own, copied.
//
// Memory: one block of the budget's size (wl_d3d8_set_fetchcache, KB) from the heap at the first entry made (on the
// Wii the heap takes it back from the frames it lent the guest), the floats a heap inside it (wl/platform/mem_heap.h),
// the least recently drawn given up for room, never one this frame or the one before drew (a frame that draws more
// than the budget holds draws the rest as before rather than make floats at each draw, each for another's room). Only
// the processor reads it (nothing for GX to finish first). An entry larger than the budget is never made.
// The switch "d3d8fetchcacheold" (WL_XB_D3D8FETCHCACHEOLD=1) keeps the way before; "d3d8fetchcachekb"
// (WL_XB_D3D8FETCHCACHEKB) sets the budget.
//
// vbmem (wave fps9): the entries are in lists, the most recently drawn first (every live entry's, and those with
// floats), so the least recently drawn is a list's last, no scan; and room beyond the budget (the heap has none to
// spare on the Wii: its least free a few hundred KB over its floor) is lent by the device's arena while its textures
// leave enough free, as vbcache.c's arrays' (d3d8_internal.h, D3D8_FC_LEND_KB): a second heap in the piece, given back
// before any texture (memory.c d3d8_lent_back: its floats given up, the piece free at once: only the processor reads
// it). "d3d8vbmemold" (WL_XB_D3D8VBMEMOLD=1): the budget alone and the scans, as before.
#include <stdlib.h>
#include <string.h>

#include "wl/platform/mem_heap.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    FC_ENTRIES = 512,   // (vbmem; d3d8vbmemold: FC_OLD_ENTRIES of them, as before)
    FC_OLD_ENTRIES = 256,
    FC_BUCKETS = 256,
    FC_BUCKET_BITS3 = 10, // (fetch3) 1024 buckets, a hash's high bits
    FC_PLANS = 4,         // (fetch3) declarations' plans kept
    FC_ELS = 8,         // kept elements an entry (more: the rest converted as before)
    FC_SPANS = 4,       // streams an entry's kept elements read (more: not kept)
    FC_NONE = 0xFFFFu,
    FC_STALE_MAX = 3,   // found changed this many times: left alone for a while
    FC_RETRY_FRAMES = 120,
    FC_LIST_ALL = 0,    // (vbmem) every live entry's list, and those with floats
    FC_LIST_FLOATS,
    FC_LISTS,
    FC_LEND_LOOK = 30,  // frames before the arena is looked at again for a piece it had no room for
};

typedef struct FcKey {
    uint32_t m;
    uint32_t regs; // the kept registers
    struct {
        uint32_t va;     // the element's first vertex
        uint16_t stride;
        uint8_t type, reg;
    } el[FC_ELS];        // in the declaration's order
} FcKey;

typedef struct FcEntry {
    FcKey key;
    uint32_t span_va[FC_SPANS], span_bytes[FC_SPANS], stamp[FC_SPANS]; // each stream's bytes under the watch
    D3d8WatchKept kept; // watchask: its "not written" kept (d3d8_watch_kept; gen 0: none)
    uint8_t spans, els;
    bool live;       // the slot holds an entry
    bool dirty;      // a Lock of its bytes since it was looked at
    uint8_t stale;   // times found changed
    uint16_t next;   // its bucket's next
    uint32_t hash;
    float *floats;   // the kept components (NULL: only seen), element k's m vertices from at[k]
    uint32_t at[FC_ELS];
    uint32_t bytes;
    uint32_t used;       // the cache's tick at its last draw (the least recently drawn given up first)
    uint32_t used_frame; // WlD3d8Device.frame at its last draw (a frame's floats not given up for another's room)
    uint32_t retry;      // (stale) the frame it is looked at again
    uint16_t lprev[FC_LISTS], lnext[FC_LISTS]; // (vbmem) its place in each list it is in
} FcEntry;

// (fetch3) a declaration's plan for the registers a draw reads: the elements kept (at most FC_ELS, in the declaration's
// order), each one's span (its stream's vertices) and place in the vertex, made again only when the declaration's
// elements or the registers read are not those planned; keep false: no draw of it kept (a register given twice, no
// element kept, more streams than FC_SPANS)
typedef struct FcPlan {
    const D3d8Decl *decl; // (NULL: none)
    uint32_t live, count;
    D3d8Element el[D3D8_DECL_MAX]; // the declaration's elements planned (its unused bytes zero: d3d8_decl_parse's)
    bool keep;
    uint8_t n, spans;
    uint32_t regs;
    uint8_t span_of[FC_ELS], type[FC_ELS], reg[FC_ELS], stream[FC_SPANS];
    uint16_t offset[FC_ELS];
    uint8_t rest[D3D8_DECL_MAX], nrest; // (fetchexp) the elements of the registers not kept, in the declaration's order
} FcPlan;

struct D3d8FetchCache {
    FcEntry e[FC_ENTRIES];
    uint16_t bucket[1u << FC_BUCKET_BITS3]; // (d3d8fetch3old: the first FC_BUCKETS, by the hash's low bits, as before)
    uint32_t tick, budget;
    void *block;          // the heap's block (NULL: none had yet)
    uint32_t block_retry; // (none) the device's frame it is asked for again
    uint32_t full_frame;  // the frame an entry of full_need floats found no room with nothing to give up: a larger
    uint32_t full_need;   // one not looked for in it (what can be given up only shrinks as the frame draws)
    WlHeap heap;
    // vbmem: the lists' first (the most recently drawn) and last; the live entries; the arena's piece lent (NULL: none),
    // the device's frame it is asked for again and the wait after a give back
    uint16_t head[FC_LISTS], tail[FC_LISTS];
    uint32_t live_n;
    void *lend;
    uint32_t lend_bytes, lend_retry, lend_wait;
    WlHeap lend_heap;
    bool old3; // (fetch3) d3d8fetch3old when it was made: the keys and buckets as before
    FcPlan plan[FC_PLANS]; // (fetch3) the declarations' plans, the oldest made replaced
    uint32_t plan_next;
    uint32_t plan_last; // (draw4) the plan the last draw had: looked at first
};

void wl_d3d8_set_fetchcache(WlD3d8Device *dev, uint32_t kb) {
    if (dev == NULL) {
        return;
    }
    if (kb != dev->fc_kb) {
        WL_LOG_I(D3D8_TAG, kb != 0 ? "vertex buffers' converted inputs kept: %u KB"
                                   : "vertex buffers' inputs converted at every draw (d3d8fetchcacheold)",
                 (unsigned)kb);
    }
    d3d8_fetchcache_free(dev);
    dev->fc_kb = kb;
    d3d8_fetchcache_init(dev); // (fetch3: made now)
}

static bool cache_on(const WlD3d8Device *dev) {
    return dev->fc_kb != 0 && dev->cfg.mem.watch != NULL && dev->cfg.mem.written != NULL;
}

static D3d8FetchCache *cache_get(WlD3d8Device *dev) {
    if (dev->fc == NULL) {
        D3d8FetchCache *c = calloc(1, sizeof *c);

        if (c == NULL) {
            dev->fc_kb = 0;
            return NULL;
        }
        memset(c->bucket, 0xFF, sizeof c->bucket);
        memset(c->head, 0xFF, sizeof c->head);
        memset(c->tail, 0xFF, sizeof c->tail);
        c->budget = dev->fc_kb << 10;
        c->block_retry = dev->frame;
        c->full_frame = dev->frame - 1u;
        c->lend_retry = dev->frame;
        c->lend_wait = D3D8_LEND_RETRY_FRAMES;
        c->old3 = d3d8_fetch3_old();
        dev->fc = c;
    }
    return dev->fc;
}

void d3d8_fetchcache_free(WlD3d8Device *dev) {
    if (dev->fc != NULL) {
        d3d8_mem_put(dev, dev->fc->lend); // (vbmem: the lent piece)
        dev->dstats.fc_lent_kb = 0;
        free(dev->fc->block);
        free(dev->fc);
        dev->fc = NULL;
    }
}

// the components a kept type gives (the others: 0 and w 1, as vertex.c's element makes them); 0: not kept (a float's
// bytes are its value already: converted as before)
static uint32_t kept_comps(uint32_t type) {
    switch (type) {
    case D3D8_VSDT_D3DCOLOR: return 4;
    case D3D8_VSDT_NORMPACKED3: return 3;
    case D3D8_VSDT_SHORT1: case D3D8_VSDT_SHORT2: case D3D8_VSDT_SHORT3: case D3D8_VSDT_SHORT4:
    case D3D8_VSDT_NORMSHORT1: case D3D8_VSDT_NORMSHORT2: case D3D8_VSDT_NORMSHORT3: case D3D8_VSDT_NORMSHORT4:
    case D3D8_VSDT_PBYTE1: case D3D8_VSDT_PBYTE2: case D3D8_VSDT_PBYTE3: case D3D8_VSDT_PBYTE4:
        return (type >> 4) & 0xFu;
    default:
        return 0;
    }
}

static uint32_t key_hash(const FcKey *k) {
    uint32_t h = 2166136261u, i;

    h = (h ^ k->m) * 16777619u;
    h = (h ^ k->regs) * 16777619u;
    for (i = 0; i < FC_ELS; i++) {
        h = (h ^ k->el[i].va) * 16777619u;
        h = (h ^ ((uint32_t)k->el[i].stride << 8 | k->el[i].type)) * 16777619u;
    }
    return h;
}

// fetch3: the key's n elements alone (the rest of it not made), mixed so that its high bits are the bucket's: FNV's
// product keeps a bit only from the bits below it, so its low eight (the buckets of before) were the addresses' low
// eight alone, and a buffer's ranges a stride apart fell in a few buckets (32 entries looked at a draw in the bench)
static inline uint32_t key_hash3(const FcKey *k, uint32_t n) {
    uint32_t h = (2166136261u ^ k->m) * 16777619u, i;

    h = (h ^ k->regs) * 16777619u;
    for (i = 0; i < n; i++) {
        h = (h ^ k->el[i].va) * 16777619u;
        h = (h ^ ((uint32_t)k->el[i].stride << 8 | k->el[i].type)) * 16777619u;
    }
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    return h;
}

static inline uint32_t bucket_of(const D3d8FetchCache *c, uint32_t h) {
    return c->old3 ? h % FC_BUCKETS : h >> (32 - FC_BUCKET_BITS3);
}

// (fetch3) the same key: the same draw size and kept registers (so as many elements), each element the same (its
// address, and its stride, type and register as one word)
static inline uint32_t el_word(const FcKey *k, uint32_t i) {
    uint32_t w;

    memcpy(&w, (const uint8_t *)&k->el[i] + sizeof k->el[i].va, sizeof w);
    return w;
}

static inline bool key_same3(const FcKey *a, const FcKey *b, uint32_t n) {
    uint32_t i;

    if (a->m != b->m || a->regs != b->regs) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (a->el[i].va != b->el[i].va || el_word(a, i) != el_word(b, i)) {
            return false;
        }
    }
    return true;
}

// (fetch3) the components a kept type gives (kept_comps's), a load
#define FC_K1(t) [D3D8_VSDT_##t] = (uint8_t)(((D3D8_VSDT_##t) >> 4) & 0xFu)
static const uint8_t g_kept3[256] = {
    [D3D8_VSDT_D3DCOLOR] = 4, [D3D8_VSDT_NORMPACKED3] = 3, FC_K1(SHORT1), FC_K1(SHORT2), FC_K1(SHORT3), FC_K1(SHORT4),
    FC_K1(NORMSHORT1), FC_K1(NORMSHORT2), FC_K1(NORMSHORT3), FC_K1(NORMSHORT4), FC_K1(PBYTE1), FC_K1(PBYTE2),
    FC_K1(PBYTE3), FC_K1(PBYTE4),
};
#undef FC_K1

// ---- vbmem: the entries' lists, the most recently drawn first ----
static void list_unlink(D3d8FetchCache *c, FcEntry *e, unsigned list) {
    const uint16_t p = e->lprev[list], n = e->lnext[list];

    if (p != FC_NONE) {
        c->e[p].lnext[list] = n;
    } else {
        c->head[list] = n;
    }
    if (n != FC_NONE) {
        c->e[n].lprev[list] = p;
    } else {
        c->tail[list] = p;
    }
}

static void list_push(D3d8FetchCache *c, FcEntry *e, unsigned list) {
    const uint16_t self = (uint16_t)(e - c->e), h = c->head[list];

    e->lprev[list] = FC_NONE;
    e->lnext[list] = h;
    if (h != FC_NONE) {
        c->e[h].lprev[list] = self;
    } else {
        c->tail[list] = self;
    }
    c->head[list] = self;
}

// the entry looked at by a draw: the most recently drawn of its lists
static void touch(const WlD3d8Device *dev, D3d8FetchCache *c, FcEntry *e) {
    e->used = ++c->tick;
    e->used_frame = dev->frame;
    if (!d3d8_draw4_old()) {
        // (draw4: a list's first already where it goes: taken out and put first, it would be as it is)
        const uint16_t self = (uint16_t)(e - c->e);

        if (c->head[FC_LIST_ALL] != self) {
            list_unlink(c, e, FC_LIST_ALL);
            list_push(c, e, FC_LIST_ALL);
        }
        if (e->floats != NULL && c->head[FC_LIST_FLOATS] != self) {
            list_unlink(c, e, FC_LIST_FLOATS);
            list_push(c, e, FC_LIST_FLOATS);
        }
        return;
    }
    list_unlink(c, e, FC_LIST_ALL);
    list_push(c, e, FC_LIST_ALL);
    if (e->floats != NULL) {
        list_unlink(c, e, FC_LIST_FLOATS);
        list_push(c, e, FC_LIST_FLOATS);
    }
}

static inline bool in_lend(const D3d8FetchCache *c, const void *p) {
    return c->lend != NULL && (const uint8_t *)p >= (const uint8_t *)c->lend &&
           (const uint8_t *)p < (const uint8_t *)c->lend + c->lend_bytes;
}

static void floats_drop(D3d8FetchCache *c, FcEntry *e) {
    if (e->floats != NULL) {
        list_unlink(c, e, FC_LIST_FLOATS);
        (void)wl_heap_free(in_lend(c, e->floats) ? &c->lend_heap : &c->heap, e->floats);
        e->floats = NULL;
        e->bytes = 0;
    }
}

static void entry_drop(D3d8FetchCache *c, FcEntry *e) {
    uint16_t *link = &c->bucket[bucket_of(c, e->hash)], self = (uint16_t)(e - c->e);

    floats_drop(c, e);
    while (*link != FC_NONE && *link != self) {
        link = &c->e[*link].next;
    }
    if (*link == self) {
        *link = e->next;
    }
    list_unlink(c, e, FC_LIST_ALL);
    c->live_n--;
    e->live = false;
}

// the least recently drawn entry (with floats: those alone, and none this frame or the one before drew), NULL: none
static FcEntry *least_used(const WlD3d8Device *dev, D3d8FetchCache *c, bool floats) {
    FcEntry *v = NULL;
    uint32_t i;

    if (!d3d8_vbmem_old()) {
        // (vbmem: the list's last, the entry the scan finds: each look sets used and used_frame, in the lists' order)
        const uint16_t t = c->tail[floats ? FC_LIST_FLOATS : FC_LIST_ALL];

        v = t != FC_NONE ? &c->e[t] : NULL;
        return v != NULL && (!floats || dev->frame - v->used_frame >= 2u) ? v : NULL;
    }
    for (i = 0; i < FC_OLD_ENTRIES; i++) {
        FcEntry *e = &c->e[i];

        if (e->live && (!floats || (e->floats != NULL && dev->frame - e->used_frame >= 2u)) &&
            (v == NULL || e->used < v->used)) {
            v = e;
        }
    }
    return v;
}

void d3d8_fetchcache_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    uint32_t i, s;

    if (dev->fc == NULL || bytes == 0) {
        return;
    }
    for (i = 0; i < FC_ENTRIES; i++) {
        FcEntry *e = &dev->fc->e[i];

        for (s = 0; e->live && s < e->spans; s++) {
            if (va - e->span_va[s] < e->span_bytes[s] || e->span_va[s] - va < bytes) {
                e->dirty = true;
            }
        }
    }
}

// the watch armed over the entry's bytes: false when part of them cannot be watched
static bool watch_arm(WlD3d8Device *dev, FcEntry *e) {
    const WlD3d8Memory *m = &dev->cfg.mem;
    uint32_t s;

    e->dirty = false;
    e->kept.gen = 0;
    for (s = 0; s < e->spans; s++) {
        e->stamp[s] = m->watch(m->ctx, e->span_va[s], e->span_bytes[s]);
        if (e->stamp[s] == 0) {
            return false;
        }
    }
    return true;
}

static bool written(WlD3d8Device *dev, FcEntry *e) {
    // (watchask: not asked again while its "not written" is kept)
    return e->dirty || d3d8_watch_spans(dev, e->spans, e->span_va, e->span_bytes, e->stamp, &e->kept);
}

// the heap's block for the floats
static bool block_get(WlD3d8Device *dev, D3d8FetchCache *c) {
    if (c->block != NULL) {
        return true;
    }
    if ((int32_t)(dev->frame - c->block_retry) < 0) {
        return false;
    }
    c->block = malloc(c->budget);
    if (c->block == NULL) {
        c->block_retry = dev->frame + FC_RETRY_FRAMES;
        dev->dstats.fc_nomem++;
        return false;
    }
    wl_heap_init(&c->heap, c->block, c->budget, "d3d8 fetch cache");
    return true;
}

// vbmem: a piece of the arena's free memory lent to the floats (as vbcache.c's lend_get): false when none was had now
static bool lend_get(WlD3d8Device *dev, D3d8FetchCache *c) {
    const uint32_t bytes = (uint32_t)D3D8_FC_LEND_KB << 10;

    if (d3d8_vbmem_old() || c->lend != NULL || (int32_t)(dev->frame - c->lend_retry) < 0) {
        return false;
    }
    c->lend_retry = dev->frame + FC_LEND_LOOK;
    if (!d3d8_lend_ok(dev, bytes) || (c->lend = d3d8_mem_get_free(dev, bytes, true)) == NULL) {
        return false;
    }
    d3d8_mem_set_owner(dev, c->lend, WL_D3D8_OWNER_LENT); // (xi texfirst S0: the census's owners)
    wl_heap_init(&c->lend_heap, c->lend, bytes, "d3d8 fetch cache (lent)");
    c->lend_bytes = bytes;
    dev->dstats.fc_lends++;
    dev->dstats.fc_lent_kb = bytes >> 10;
    return true;
}

bool d3d8_fetchcache_lend_back(WlD3d8Device *dev) {
    D3d8FetchCache *c = dev->fc;
    uint32_t i;

    if (c == NULL || c->lend == NULL) {
        return false;
    }
    for (i = 0; i < FC_ENTRIES; i++) {
        if (c->e[i].live && in_lend(c, c->e[i].floats)) {
            floats_drop(c, &c->e[i]); // (only the processor read them: nothing to wait for)
        }
    }
    d3d8_mem_put(dev, c->lend);
    c->lend = NULL;
    c->lend_retry = dev->frame + c->lend_wait;
    c->lend_wait = c->lend_wait * 2u < D3D8_LEND_RETRY_MAX ? c->lend_wait * 2u : D3D8_LEND_RETRY_MAX;
    dev->dstats.fc_lent_back++;
    dev->dstats.fc_lent_kb = 0;
    return true;
}

static float *heaps_alloc(D3d8FetchCache *c, uint32_t bytes) {
    float *f = wl_heap_alloc(&c->heap, bytes, 32, "fetchcache", 0, 0);

    return f != NULL || c->lend == NULL ? f : wl_heap_alloc(&c->lend_heap, bytes, 32, "fetchcache", 0, 0);
}

// room for the entry's floats (the least recently drawn given up until it fits): false when there is none
static bool floats_get(WlD3d8Device *dev, D3d8FetchCache *c, FcEntry *e) {
    const FcKey *k = &e->key;
    uint32_t n = 0, i;
    float *f;

    for (i = 0; i < e->els; i++) {
        e->at[i] = n;
        n += (kept_comps(k->el[i].type) * k->m + 1u) & ~1u; // (each element's from an even place: pair_move)
    }
    if ((uint64_t)n * sizeof(float) + WL_HEAP_GRANULE > c->budget) {
        e->stale = FC_STALE_MAX; // (more than the budget: looked at again after a while)
        e->retry = dev->frame + FC_RETRY_FRAMES;
        dev->dstats.fc_nomem++;
        return false;
    }
    if (!block_get(dev, c)) {
        return false;
    }
    if (c->full_frame == dev->frame && n >= c->full_need) {
        dev->dstats.fc_nomem++;
        dev->dstats.fc_full_skips++;
        return false;
    }
    f = heaps_alloc(c, n * (uint32_t)sizeof(float));
    if (f == NULL && lend_get(dev, c)) {
        f = heaps_alloc(c, n * (uint32_t)sizeof(float)); // (vbmem: the arena's piece first when it has one to spare)
    }
    while (f == NULL) {
        FcEntry *v = least_used(dev, c, true);

        if (v == NULL || v == e) {
            c->full_need = c->full_frame == dev->frame && c->full_need < n ? c->full_need : n;
            c->full_frame = dev->frame;
            dev->dstats.fc_nomem++;
            return false;
        }
        floats_drop(c, v);
        dev->dstats.fc_evicted++;
        f = heaps_alloc(c, n * (uint32_t)sizeof(float));
    }
    e->floats = f;
    e->bytes = n * (uint32_t)sizeof(float);
    list_push(c, e, FC_LIST_FLOATS); // (looked at by this draw: the most recently drawn)
    dev->dstats.fc_made++;
    dev->dstats.fc_made_kb += e->bytes >> 10;
    dev->dstats.fc_used_kb = (uint32_t)((c->heap.used + (c->lend != NULL ? c->lend_heap.used : 0u)) >> 10);
    dev->dstats.fc_peak_kb = dev->dstats.fc_used_kb > dev->dstats.fc_peak_kb ? dev->dstats.fc_used_kb
                                                                              : dev->dstats.fc_peak_kb;
    return true;
}

// Two floats moved as one 8-byte load and store (the processor's lfd and stfd: the bits as they are), from and to
// 8-byte aligned addresses: a vertex's kept pairs are (an element's floats from an even place in the block, each
// vertex's an even count of floats; a NORMPACKED3's x and y apart from its z), the input registers 16-byte
typedef double __attribute__((may_alias, aligned(8))) FcPair;
static inline void pair_move(void *dst, const void *src) {
    *(FcPair *)dst = *(const FcPair *)src;
}

// the kept components of the m vertices' register `reg` from the draw's inputs (made: the fetch's); three components
// as m pairs (x, y) then m z
static void keep(float *d, uint32_t comps, uint32_t m, const float (*v)[D3D8_REGS][4], uint32_t reg) {
    uint32_t i, j;

    if (comps == 3) {
        for (i = 0; i < m; i++) {
            d[2u * i] = v[i][reg][0];
            d[2u * i + 1u] = v[i][reg][1];
            d[2u * m + i] = v[i][reg][2];
        }
        return;
    }
    for (i = 0; i < m; i++, d += comps) {
        for (j = 0; j < comps; j++) {
            d[j] = v[i][reg][j];
        }
    }
}

// the m vertices' register `reg` from the kept components (the others 0, w 1, as the fetch's)
static void expand(const float *d, uint32_t comps, uint32_t m, float (*v)[D3D8_REGS][4], uint32_t reg) {
    static const float zero_one[2] __attribute__((aligned(8))) = {0.0f, 1.0f};
    const float *z = d + 2u * m;
    uint32_t i;

    switch (comps) {
    case 1:
        for (i = 0; i < m; i++) {
            v[i][reg][0] = d[i];
            v[i][reg][1] = 0.0f;
            pair_move(&v[i][reg][2], zero_one);
        }
        break;
    case 2:
        for (i = 0; i < m; i++) {
            pair_move(&v[i][reg][0], d + 2u * i);
            pair_move(&v[i][reg][2], zero_one);
        }
        break;
    case 3:
        for (i = 0; i < m; i++) {
            pair_move(&v[i][reg][0], d + 2u * i);
            v[i][reg][2] = z[i];
            v[i][reg][3] = 1.0f;
        }
        break;
    default:
        for (i = 0; i < m; i++) {
            pair_move(&v[i][reg][0], d + 4u * i);
            pair_move(&v[i][reg][2], d + 4u * i + 2u);
        }
        break;
    }
}

// (fetchexp) expand's copies two vertices a turn: the same stores, a loop's step and branch for every two (the console's
// -O2 build unrolls none of them); d3d8fetchexpold: expand
static void expand2(const float *d, uint32_t comps, uint32_t m, float (*v)[D3D8_REGS][4], uint32_t reg) {
    enum { VF = D3D8_REGS * 4 }; // (one vertex's registers, in floats)
    static const float zero_one[2] __attribute__((aligned(8))) = {0.0f, 1.0f};
    const float *z = d + 2u * m;
    float *o = v[0][reg];
    uint32_t i;

    switch (comps) {
    case 1:
        for (i = 0; i + 2u <= m; i += 2u, o += 2 * VF) {
            const float a = d[i], b = d[i + 1u];

            o[0] = a;
            o[1] = 0.0f;
            pair_move(o + 2, zero_one);
            o[VF] = b;
            o[VF + 1] = 0.0f;
            pair_move(o + VF + 2, zero_one);
        }
        if (i < m) {
            o[0] = d[i];
            o[1] = 0.0f;
            pair_move(o + 2, zero_one);
        }
        break;
    case 2:
        for (i = 0; i + 2u <= m; i += 2u, o += 2 * VF) {
            pair_move(o, d + 2u * i);
            pair_move(o + 2, zero_one);
            pair_move(o + VF, d + 2u * i + 2u);
            pair_move(o + VF + 2, zero_one);
        }
        if (i < m) {
            pair_move(o, d + 2u * i);
            pair_move(o + 2, zero_one);
        }
        break;
    case 3: {
        const float *x = d - 4, *zz = z - 2;

        for (i = m >> 1; i != 0u; i--, o += 2 * VF) {
            x += 4;
            zz += 2;
            pair_move(o, x);
            o[2] = zz[0];
            o[3] = 1.0f;
            pair_move(o + VF, x + 2);
            o[VF + 2] = zz[1];
            o[VF + 3] = 1.0f;
        }
        if (m & 1u) {
            pair_move(o, x + 4);
            o[2] = zz[2];
            o[3] = 1.0f;
        }
        break;
    }
    default:
        for (i = 0; i + 2u <= m; i += 2u, o += 2 * VF) {
            pair_move(o, d + 4u * i);
            pair_move(o + 2, d + 4u * i + 2u);
            pair_move(o + VF, d + 4u * i + 4u);
            pair_move(o + VF + 2, d + 4u * i + 6u);
        }
        if (i < m) {
            pair_move(o, d + 4u * i);
            pair_move(o + 2, d + 4u * i + 2u);
        }
        break;
    }
}

// (the way before fetch3: d3d8fetch3old)
static bool draw_old(WlD3d8Device *dev, D3d8FetchCache *c, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                     float (*v)[D3D8_REGS][4]) {
    FcKey key;
    FcEntry *e = NULL;
    uint32_t span_va[FC_SPANS], span_bytes[FC_SPANS], streams[FC_SPANS], spans = 0, n = 0, seen = 0, i, s, h;
    uint16_t at;

    memset(&key, 0, sizeof key);
    key.m = m;
    for (i = 0; i < decl->count; i++) {
        const D3d8Element *el = &decl->el[i];
        uint32_t va, stride;
        uint64_t first;

        if (seen & (1u << el->reg)) {
            return false; // (a register given twice: the fetch's, the later one's, as before)
        }
        seen |= 1u << el->reg;
        if (!(live & (1u << el->reg)) || kept_comps(el->type) == 0 || n == FC_ELS) {
            continue;
        }
        va = dev->stream[el->stream].va;
        stride = dev->stream[el->stream].stride;
        first = (uint64_t)va + (uint64_t)lo * stride;
        if (va == 0 || stride == 0 || stride > 0xFFFFu || first + (uint64_t)m * stride > 0x100000000ull) {
            return false;
        }
        key.regs |= 1u << el->reg;
        key.el[n].va = (uint32_t)first + el->offset;
        key.el[n].stride = (uint16_t)stride;
        key.el[n].type = el->type;
        key.el[n].reg = el->reg;
        n++;
        // (each stream's vertices once under the watch)
        for (s = 0; s < spans && streams[s] != el->stream; s++) {
        }
        if (s == spans) {
            if (spans == FC_SPANS) {
                return false;
            }
            streams[spans] = el->stream;
            span_va[spans] = (uint32_t)first;
            span_bytes[spans] = m * stride;
            spans++;
        }
    }
    if (n == 0) {
        return false;
    }
    dev->dstats.fc_asked++;
    dev->dstats.fc_asked_vertices += m;
    h = key_hash(&key);
    for (at = c->bucket[h % FC_BUCKETS]; at != FC_NONE; at = c->e[at].next) {
        if (c->e[at].hash == h && memcmp(&c->e[at].key, &key, sizeof key) == 0) {
            e = &c->e[at];
            break;
        }
    }
    if (e == NULL) {
        // (first seen: the watch armed, nothing made)
        const uint32_t entries = d3d8_vbmem_old() ? (uint32_t)FC_OLD_ENTRIES : (uint32_t)FC_ENTRIES;

        for (i = !d3d8_vbmem_old() && c->live_n == entries ? entries : 0u; i < entries && c->e[i].live; i++) {
        }
        e = i < entries ? &c->e[i] : least_used(dev, c, false);
        if (e == NULL) {
            return false;
        }
        if (!d3d8_vbmem_old() && e->live && dev->frame - e->used_frame < 2u) {
            // (vbmem: every entry looked at this frame or the one before: none given up for this one, fetched as
            // before; the test title's d20 draws more buffers a frame than there are entries, and each given up for the next
            // had 80% of the asks first sights and floats made 66k times for 87k draws from them)
            dev->dstats.fc_slots_full++;
            return false;
        }
        if (e->live) {
            entry_drop(c, e);
        }
        memset(e, 0, sizeof *e);
        e->key = key;
        e->hash = h;
        e->spans = (uint8_t)spans;
        e->els = (uint8_t)n;
        memcpy(e->span_va, span_va, spans * sizeof *span_va);
        memcpy(e->span_bytes, span_bytes, spans * sizeof *span_bytes);
        e->live = true;
        e->next = c->bucket[h % FC_BUCKETS];
        c->bucket[h % FC_BUCKETS] = (uint16_t)(e - c->e);
        e->used = ++c->tick;
        e->used_frame = dev->frame;
        list_push(c, e, FC_LIST_ALL);
        c->live_n++;
        if (!watch_arm(dev, e)) {
            e->stale = FC_STALE_MAX; // (not watched: looked at again after a while)
            e->retry = dev->frame + FC_RETRY_FRAMES;
        }
        dev->dstats.fc_seen++;
        return false;
    }
    touch(dev, c, e);
    if (e->stale >= FC_STALE_MAX) {
        if ((int32_t)(dev->frame - e->retry) < 0) {
            return false;
        }
        e->stale = 0;
        (void)watch_arm(dev, e);
        return false;
    }
    if (written(dev, e)) {
        // (changed since it was seen or made: its floats given up, seen again from now)
        floats_drop(c, e);
        e->stale++;
        e->retry = dev->frame + FC_RETRY_FRAMES;
        dev->dstats.fc_changed++;
        if (!watch_arm(dev, e)) {
            e->stale = FC_STALE_MAX;
        }
        return false;
    }
    if (e->floats == NULL) {
        // (seen unchanged: the draw fetched whole, its kept components kept from it)
        if (!floats_get(dev, c, e)) {
            return false;
        }
        if (!d3d8_fetch_draw(dev, decl, lo, m, NULL, m, 0, 0, live, v)) {
            floats_drop(c, e);
            return false;
        }
        for (i = 0; i < e->els; i++) {
            keep(e->floats + e->at[i], kept_comps(key.el[i].type), m, (const float (*)[D3D8_REGS][4])v, key.el[i].reg);
        }
        return true;
    }
    // the registers not kept fetched (the floats' elements, the current values), the kept ones copied
    if (!d3d8_fetch_draw(dev, decl, lo, m, NULL, m, 0, 0, live & ~key.regs, v)) {
        return false;
    }
    for (i = 0; i < e->els; i++) {
        expand(e->floats + e->at[i], kept_comps(key.el[i].type), m, v, key.el[i].reg);
    }
    dev->dstats.fc_draws++;
    dev->dstats.fc_vertices += m;
    return true;
}

// (fetch3) a declaration's elements as planned: their bytes compared by words (a call to memcmp cost twice the
// compare's instructions)
static inline bool els_same(const D3d8Element *a, const D3d8Element *b, uint32_t count) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    uint32_t bytes = count * (uint32_t)sizeof *a, i, u, w;

    for (i = 0; i + 4u <= bytes; i += 4u) {
        memcpy(&u, x + i, sizeof u);
        memcpy(&w, y + i, sizeof w);
        if (u != w) {
            return false;
        }
    }
    for (; i < bytes; i++) {
        if (x[i] != y[i]) {
            return false;
        }
    }
    return true;
}

// (fetch3) the plan of the declaration for the registers `live`: draw_old's walk of the declaration, its results kept
static const FcPlan *plan_get(D3d8FetchCache *c, const D3d8Decl *decl, uint32_t live) {
    FcPlan *p;
    uint32_t i, s, seen = 0;

    if (!d3d8_draw4_old()) {
        // (draw4: the last draw's plan looked at first; no two plans are of the same declaration, registers and
        // elements, one being made only when none is: the same plan found)
        p = &c->plan[c->plan_last % FC_PLANS];
        if (p->decl == decl && p->live == live && p->count == decl->count && els_same(p->el, decl->el, p->count)) {
            return p;
        }
    }
    for (i = 0; i < FC_PLANS; i++) {
        p = &c->plan[i];
        if (p->decl == decl && p->live == live && p->count == decl->count && els_same(p->el, decl->el, p->count)) {
            c->plan_last = i;
            return p;
        }
    }
    c->plan_last = c->plan_next % FC_PLANS;
    p = &c->plan[c->plan_next++ % FC_PLANS];
    memset(p, 0, sizeof *p);
    p->decl = decl;
    p->live = live;
    p->count = decl->count < D3D8_DECL_MAX ? decl->count : D3D8_DECL_MAX;
    memcpy(p->el, decl->el, p->count * sizeof *decl->el);
    p->keep = true;
    for (i = 0; i < p->count; i++) {
        const D3d8Element *el = &decl->el[i];
        const uint32_t bit = 1u << el->reg;

        if (seen & bit) {
            p->keep = false; // (a register given twice: the fetch's, the later one's, as before)
            break;
        }
        seen |= bit;
        if (!(live & bit) || g_kept3[el->type] == 0 || p->n == FC_ELS) {
            continue;
        }
        for (s = 0; s < p->spans && p->stream[s] != el->stream; s++) {
        }
        if (s == p->spans) {
            if (p->spans == FC_SPANS) {
                p->keep = false;
                break;
            }
            p->stream[p->spans++] = el->stream;
        }
        p->regs |= bit;
        p->span_of[p->n] = (uint8_t)s;
        p->type[p->n] = el->type;
        p->reg[p->n] = el->reg;
        p->offset[p->n] = el->offset;
        p->n++;
    }
    p->keep = p->keep && p->n != 0;
    for (i = 0; p->keep && i < p->count; i++) {
        if (!(p->regs & (1u << p->el[i].reg))) {
            p->rest[p->nrest++] = (uint8_t)i; // (fetchexp: the fetch's, d3d8_fetch_draw_els)
        }
    }
    return p;
}

// The entry of a draw (seen, made or copied), as draw_old's, with less work a draw (fetch3): its key's elements alone
// made, hashed and compared, the bucket by the hash's high bits, and the other registers fetched without looking at the
// kept elements' ranges again (d3d8_fetch_draw_rest)
static bool draw_new(WlD3d8Device *dev, D3d8FetchCache *c, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                     float (*v)[D3D8_REGS][4]) {
    const FcPlan *plan;
    FcKey key;
    FcEntry *e = NULL;
    uint32_t span_va[FC_SPANS], span_bytes[FC_SPANS], strides[FC_SPANS], spans, n, i, s, h, b;
    uint16_t at;

    plan = plan_get(c, decl, live);
    if (!plan->keep) {
        return false;
    }
    // each span's stream as draw_old looks at each kept element's (the same stream: the same look)
    for (s = 0; s < plan->spans; s++) {
        const uint32_t va = dev->stream[plan->stream[s]].va, stride = dev->stream[plan->stream[s]].stride;
        const uint64_t first = (uint64_t)va + (uint64_t)lo * stride;

        if (va == 0 || stride == 0 || stride > 0xFFFFu || first + (uint64_t)m * stride > 0x100000000ull) {
            return false;
        }
        span_va[s] = (uint32_t)first;
        span_bytes[s] = m * stride;
        strides[s] = stride;
    }
    n = plan->n;
    spans = plan->spans;
    key.m = m;
    key.regs = plan->regs;
    for (i = 0; i < n; i++) {
        key.el[i].va = span_va[plan->span_of[i]] + plan->offset[i];
        key.el[i].stride = (uint16_t)strides[plan->span_of[i]];
        key.el[i].type = plan->type[i];
        key.el[i].reg = plan->reg[i];
    }
    dev->dstats.fc_asked++;
    dev->dstats.fc_asked_vertices += m;
    h = key_hash3(&key, n);
    b = bucket_of(c, h);
    for (at = c->bucket[b]; at != FC_NONE; at = c->e[at].next) {
        if (c->e[at].hash == h && key_same3(&c->e[at].key, &key, n)) {
            e = &c->e[at];
            break;
        }
    }
    if (e == NULL) {
        // (first seen: the watch armed, nothing made)
        const uint32_t entries = d3d8_vbmem_old() ? (uint32_t)FC_OLD_ENTRIES : (uint32_t)FC_ENTRIES;

        for (i = !d3d8_vbmem_old() && c->live_n == entries ? entries : 0u; i < entries && c->e[i].live; i++) {
        }
        e = i < entries ? &c->e[i] : least_used(dev, c, false);
        if (e == NULL) {
            return false;
        }
        if (!d3d8_vbmem_old() && e->live && dev->frame - e->used_frame < 2u) {
            dev->dstats.fc_slots_full++; // (vbmem's: none given up for this one, fetched as before)
            return false;
        }
        if (e->live) {
            entry_drop(c, e);
        }
        memset(e, 0, sizeof *e);
        e->key = key;
        e->hash = h;
        e->spans = (uint8_t)spans;
        e->els = (uint8_t)n;
        memcpy(e->span_va, span_va, spans * sizeof *span_va);
        memcpy(e->span_bytes, span_bytes, spans * sizeof *span_bytes);
        e->live = true;
        e->next = c->bucket[b];
        c->bucket[b] = (uint16_t)(e - c->e);
        e->used = ++c->tick;
        e->used_frame = dev->frame;
        list_push(c, e, FC_LIST_ALL);
        c->live_n++;
        if (!watch_arm(dev, e)) {
            e->stale = FC_STALE_MAX; // (not watched: looked at again after a while)
            e->retry = dev->frame + FC_RETRY_FRAMES;
        }
        dev->dstats.fc_seen++;
        return false;
    }
    touch(dev, c, e);
    if (e->stale >= FC_STALE_MAX) {
        if ((int32_t)(dev->frame - e->retry) < 0) {
            return false;
        }
        e->stale = 0;
        (void)watch_arm(dev, e);
        return false;
    }
    if (written(dev, e)) {
        // (changed since it was seen or made: its floats given up, seen again from now)
        floats_drop(c, e);
        e->stale++;
        e->retry = dev->frame + FC_RETRY_FRAMES;
        dev->dstats.fc_changed++;
        if (!watch_arm(dev, e)) {
            e->stale = FC_STALE_MAX;
        }
        return false;
    }
    if (e->floats == NULL) {
        // (seen unchanged: the draw fetched whole, its kept components kept from it)
        if (!floats_get(dev, c, e)) {
            return false;
        }
        if (!d3d8_fetch_draw(dev, decl, lo, m, NULL, m, 0, 0, live, v)) {
            floats_drop(c, e);
            return false;
        }
        for (i = 0; i < n; i++) {
            keep(e->floats + e->at[i], g_kept3[key.el[i].type], m, (const float (*)[D3D8_REGS][4])v, key.el[i].reg);
        }
        return true;
    }
    // the registers not kept fetched (the floats' elements, the current values), the kept ones copied
    const bool exp_old = d3d8_fetchexp_old();

    if (!(exp_old ? d3d8_fetch_draw_rest(dev, decl, lo, m, live, key.regs, v)
                  : d3d8_fetch_draw_els(dev, decl, lo, m, live, plan->rest, plan->nrest, v))) {
        return false;
    }
    if (exp_old) {
        for (i = 0; i < n; i++) {
            expand(e->floats + e->at[i], g_kept3[key.el[i].type], m, v, key.el[i].reg);
        }
    } else {
        for (i = 0; i < n; i++) {
            expand2(e->floats + e->at[i], g_kept3[key.el[i].type], m, v, key.el[i].reg);
        }
    }
    dev->dstats.fc_draws++;
    dev->dstats.fc_vertices += m;
    return true;
}

bool d3d8_fetchcache_draw(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t live,
                          float (*v)[D3D8_REGS][4]) {
    D3d8FetchCache *c;

    if (!cache_on(dev) || m == 0 || d3d8_draw_old() ||
        (c = !d3d8_draw4_off && dev->fc != NULL ? dev->fc : cache_get(dev)) == NULL) { // (draw4: no call once made)
        return false;
    }
    if (c->old3 != d3d8_fetch3_old()) {
        // (the switch d3d8fetch3old set after the device was made: a test's, a bench's) the cache made again its way
        d3d8_fetchcache_free(dev);
        d3d8_fetchcache_init(dev);
        if ((c = cache_get(dev)) == NULL) {
            return false;
        }
    }
    return c->old3 ? draw_old(dev, c, decl, lo, m, live, v) : draw_new(dev, c, decl, lo, m, live, v);
}

// (fetch3, at the device's creation and a new budget) the cache and its block made now, from a heap a level's loads
// have not cut into yet (before, at the first entry made: mid-level, a 512 KB piece of the heap's largest holes); a
// block not had now is asked for at the first entry made, as before
void d3d8_fetchcache_init(WlD3d8Device *dev) {
    D3d8FetchCache *c;

    if (d3d8_fetch3_old() || !cache_on(dev) || dev->fc != NULL) {
        return;
    }
    c = calloc(1, sizeof *c);
    if (c == NULL) {
        return; // (asked for again at the first draw, as before)
    }
    memset(c->bucket, 0xFF, sizeof c->bucket);
    memset(c->head, 0xFF, sizeof c->head);
    memset(c->tail, 0xFF, sizeof c->tail);
    c->budget = dev->fc_kb << 10;
    c->block_retry = dev->frame;
    c->full_frame = dev->frame - 1u;
    c->lend_retry = dev->frame;
    c->lend_wait = D3D8_LEND_RETRY_FRAMES;
    c->old3 = false;
    dev->fc = c;
    (void)block_get(dev, c);
}
