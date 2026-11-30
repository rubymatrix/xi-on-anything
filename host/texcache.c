/* D3DX's surface loads, kept on disk: a zone the player has been to before skips building its mip chains.
 *
 * FFXiMain fills a zone texture's surfaces with D3DXLoadSurfaceFromMemory (f_102d3e98 in 2026-11-02, which
 * D3DXLoadSurfaceFromSurface calls too): decode, filter, and for DXT1 and DXT3 the block encoder again
 * (host/texload.c). With the native encoder that is still about 110 ms of a zone change, over 70 to 110
 * calls. The output is a function of the input, so the wrap here (recomp/meta/builds.json
 * "d3dx_load_surface") keys each call on a hash of its source bytes and everything else that decides the
 * result (formats, rectangles, sizes, filter, colour key, the x87 control word) and keeps the surface's
 * bytes in <data dir>/texcache.pack. A later call with the same key writes them through the surface's
 * LockRect and UnlockRect, as D3DX would, and puts back the d3dx_fpu_cw global D3DX would leave.
 *
 * Only whole surfaces of known formats that the game owns (no render target, depth or D3DPOOL_DEFAULT
 * surface, no palette out) are kept; every other call runs D3DX as before.
 *
 * The pack: a 16-byte header (magic and a hash of the FFXiMain build and texload's TEXLOAD_VERSION; another
 * build or encoder starts it over), then batches, each the misses of one burst of loads (a zone change),
 * written when the next burst starts or the game ends: a batch header (count, payload bytes, the index's
 * hash), count index records (key, payload hash, size, d3dx_fpu_cw), then the payloads. Opening reads the
 * headers and indexes only. A batch cut short or damaged ends the pack there: the file is cut at its start,
 * and its loads run D3DX again and are written again. A payload whose hash does not match is a miss,
 * written again in the next batch. The pack holds at most FFXI_TEXCACHE_MB (1024) megabytes: a batch that
 * would pass it starts the pack over.
 *
 * FFXI_TEXCACHE=0 runs D3DX alone. FFXI_TEXCACHE=check runs D3DX on every hit too and logs each
 * difference from the pack's bytes. Each burst logs its hits, misses and time. */
#include "texcache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "cachedir.h"
#include "gthread.h"
#include "gwin.h"
#include "plat.h"
#include "runtime.h"
#include "texload.h"

#if defined(FFXI_WRAP_D3DX_LOAD_SURFACE) && defined(FFXI_D3DX_FPU_CW)
#define HAVE_TEXCACHE 1
extern GuestFn rt_wrap_d3dx_load_surface;
extern const GuestFn rt_orig_d3dx_load_surface;

/* --- the hash: four xxHash64 lanes over 32-byte stripes, 128 bits out ------------------------------------- */
#define P1 0x9E3779B185EBCA87ull
#define P2 0xC2B2AE3D27D4EB4Full
#define P3 0x165667B19E3779F9ull

typedef struct
{
    uint64_t v[4], total;
    uint8_t buf[32];
    size_t n;
} Hash;

static uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

static void stripe(Hash* h, const uint8_t* p)
{
    for (int i = 0; i < 4; i++)
    {
        uint64_t w;
        memcpy(&w, p + 8 * i, 8);
        h->v[i] = rotl(h->v[i] + w * P2, 31) * P1;
    }
}

static void hash_init(Hash* h)
{
    h->v[0] = P1 + P2, h->v[1] = P2, h->v[2] = 0, h->v[3] = 0 - P1;
    h->total = 0, h->n = 0;
}

static void hash_add(Hash* h, const void* data, size_t n)
{
    const uint8_t* p = data;
    h->total += n;
    if (h->n)
    {
        size_t k = n < 32 - h->n ? n : 32 - h->n;
        memcpy(h->buf + h->n, p, k);
        h->n += k, p += k, n -= k;
        if (h->n < 32)
            return;
        stripe(h, h->buf);
        h->n = 0;
    }
    for (; n >= 32; p += 32, n -= 32)
        stripe(h, p);
    memcpy(h->buf, p, n);
    h->n = n;
}

static uint64_t avalanche(uint64_t x)
{
    x ^= x >> 33, x *= P2;
    x ^= x >> 29, x *= P3;
    return x ^ (x >> 32);
}

static void hash_end(Hash* h, uint64_t out[2])
{
    memset(h->buf + h->n, 0, 32 - h->n);
    stripe(h, h->buf);
    uint64_t a = rotl(h->v[0], 1) + rotl(h->v[1], 7) + rotl(h->v[2], 12) + rotl(h->v[3], 18);
    uint64_t b = rotl(h->v[0], 29) ^ rotl(h->v[1], 37) ^ rotl(h->v[2], 43) ^ rotl(h->v[3], 53);
    out[0] = avalanche(a ^ h->total);
    out[1] = avalanche(b + h->total * P1);
}

static uint64_t hash64(const void* p, size_t n)
{
    Hash h;
    uint64_t out[2];
    hash_init(&h);
    hash_add(&h, p, n);
    hash_end(&h, out);
    return out[0];
}

/* --- the index ---------------------------------------------------------------------------------------------- */
typedef struct
{
    uint64_t k0, k1, sum;
    uint32_t size, cw, flags, pad;
} Rec; /* an index record in the pack, 40 bytes */

enum
{
    REC_CW = 1,       /* the call left cw in d3dx_fpu_cw */
    ENT_PENDING = 2,  /* the payload is in g_pend, at `at`, not yet written */
    ENT_DEAD = 4,     /* dropped: a miss */
};

typedef struct
{
    Rec r;
    uint64_t at; /* the payload's offset in the pack, or in g_pend */
} Entry;

typedef struct
{
    char magic[8];
    uint64_t build;
} PackHeader;

typedef struct
{
    uint32_t magic, count;
    uint64_t bytes, sum;
} BatchHeader;

#define BATCH_MAGIC 0x42435458u /* "XTCB" */

static int g_mode;                  /* 0 off, 1 on, 2 check */
static char g_path[1100];
static PlatFile* g_f;
static uint64_t g_end, g_cap;       /* where the next batch goes; the pack's limit */
static Entry* g_e;
static uint32_t g_ne, g_cape;
static uint32_t* g_slot; /* open addressing over g_e: index + 1, 0 empty */
static uint32_t g_nslot;
static uint8_t* g_pend; /* the burst's misses */
static size_t g_npend, g_cappend;
static uint8_t* g_buf; /* a payload read from the pack, or a surface's bytes */
static size_t g_capbuf;
static uint32_t g_scratch; /* guest bytes: a D3DSURFACE_DESC and a D3DLOCKED_RECT */

static struct
{
    unsigned hits, misses, damaged, passed, differ, cw_differ;
    uint64_t start_ns, ns;
} g_burst;
static uint64_t g_last_ns;

static void* got(void* p)
{
    if (!p)
    {
        rt_log("[texcache] out of memory\n");
        abort();
    }
    return p;
}

static void* grow(void* p, size_t* cap, size_t need, size_t unit)
{
    if (need <= *cap)
        return p;
    size_t n = *cap ? *cap : 64;
    while (n < need)
        n *= 2;
    p = got(realloc(p, n * unit));
    *cap = n;
    return p;
}

static Entry* find(uint64_t k0, uint64_t k1)
{
    if (!g_nslot)
        return NULL;
    for (uint32_t i = (uint32_t)k0 & (g_nslot - 1);; i = (i + 1) & (g_nslot - 1))
    {
        uint32_t s = g_slot[i];
        if (!s)
            return NULL;
        Entry* e = &g_e[s - 1];
        if (e->r.k0 == k0 && e->r.k1 == k1)
            return e;
    }
}

static void slot_put(uint32_t index)
{
    uint32_t i = (uint32_t)g_e[index].r.k0 & (g_nslot - 1);
    while (g_slot[i])
        i = (i + 1) & (g_nslot - 1);
    g_slot[i] = index + 1;
}

static void rehash(void)
{
    uint32_t n = 1024;
    while (n < g_ne * 2u)
        n *= 2;
    free(g_slot);
    g_slot = got(calloc(n, sizeof *g_slot));
    g_nslot = n;
    for (uint32_t i = 0; i < g_ne; i++)
        slot_put(i);
}

/* adds the entry, or replaces the one with its key */
static Entry* put(const Rec* r, uint64_t at, uint32_t flags)
{
    Entry* e = find(r->k0, r->k1);
    if (!e)
    {
        size_t cap = g_cape;
        g_e = grow(g_e, &cap, (size_t)g_ne + 1, sizeof *g_e);
        g_cape = (uint32_t)cap;
        e = &g_e[g_ne++];
        e->r = *r; /* its key, for the slot */
        if (g_ne * 2u > g_nslot)
            rehash();
        else
            slot_put(g_ne - 1);
    }
    e->r = *r;
    e->r.flags = (r->flags & REC_CW) | flags;
    e->at = at;
    return e;
}

/* --- the pack ------------------------------------------------------------------------------------------------ */
uint64_t texcache_id(int version)
{
    char id[96];
    int n = snprintf(id, sizeof id, "%s texload %d", FFXI_SHA256, version);
    return hash64(id, (size_t)n);
}

static uint64_t build_id(void) { return texcache_id(TEXLOAD_VERSION); }

static int at(uint64_t pos) { return plat_file_seek(g_f, (int64_t)pos, 0) == (int64_t)pos; }
static int get(void* p, size_t n) { return plat_file_read(g_f, p, (uint32_t)n) == (int64_t)n; }
static int set(const void* p, size_t n) { return plat_file_write(g_f, p, (uint32_t)n) == (int64_t)n; }

static void cut(uint64_t pos)
{
    if (!at(pos) || !plat_file_truncate(g_f))
        rt_log("[texcache] %s: cannot cut it at %llu\n", g_path, (unsigned long long)pos);
    g_end = pos;
}

/* an empty pack: the header alone, no entries but the burst's */
static void start_over(void)
{
    PackHeader h = { "XTCPACK", build_id() };
    cut(0);
    if (!at(0) || !set(&h, sizeof h))
        rt_log("[texcache] %s: cannot write it\n", g_path);
    g_end = sizeof h;
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_ne; i++)
        if (g_e[i].r.flags & ENT_PENDING)
            g_e[n++] = g_e[i];
    g_ne = n;
    rehash();
}

static int batch_load(uint64_t pos, uint64_t size, uint64_t* next)
{
    BatchHeader b;
    if (size - pos < sizeof b || !at(pos) || !get(&b, sizeof b) || b.magic != BATCH_MAGIC || !b.count ||
        b.count > (1u << 20))
        return 0;
    uint64_t index = (uint64_t)b.count * sizeof(Rec);
    if (size - pos - sizeof b < index || size - pos - sizeof b - index < b.bytes)
        return 0;
    Rec* r = malloc((size_t)index);
    int ok = r && get(r, (size_t)index) && hash64(r, (size_t)index) == b.sum;
    uint64_t off = pos + sizeof b + index, total = 0;
    for (uint32_t i = 0; ok && i < b.count; i++)
        total += r[i].size;
    ok = ok && total == b.bytes;
    for (uint32_t i = 0; ok && i < b.count; i++)
    {
        put(&r[i], off, 0);
        off += r[i].size;
    }
    free(r);
    *next = off;
    return ok;
}

static void pack_open(void)
{
    g_f = plat_file_open(g_path, PLAT_READ | PLAT_WRITE | PLAT_CREATE);
    if (!g_f)
    {
        rt_log("[texcache] cannot open %s: off\n", g_path);
        g_mode = 0;
        return;
    }
    int64_t size = plat_file_size(g_f);
    PackHeader h;
    if (size < (int64_t)sizeof h || !at(0) || !get(&h, sizeof h) || memcmp(h.magic, "XTCPACK", 8) ||
        h.build != build_id())
    {
        if (size > 0)
            rt_log("[texcache] %s is not this build's: started over\n", g_path);
        start_over();
        return;
    }
    uint64_t pos = sizeof h, next;
    while (pos < (uint64_t)size)
    {
        if (!batch_load(pos, (uint64_t)size, &next))
        {
            rt_log("[texcache] %s: a damaged or partial batch at %llu of %lld bytes: cut there\n", g_path,
                (unsigned long long)pos, (long long)size);
            cut(pos);
            break;
        }
        pos = next;
    }
    g_end = pos;
    rt_log("[texcache] %s: %u surfaces, %llu bytes\n", g_path, g_ne, (unsigned long long)g_end);
}

/* writes the burst's misses as one batch */
static void flush(void)
{
    uint32_t n = 0;
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < g_ne; i++)
        if (g_e[i].r.flags & ENT_PENDING)
            n++, bytes += g_e[i].r.size;
    if (!n)
        return;
    uint64_t need = sizeof(BatchHeader) + (uint64_t)n * sizeof(Rec) + bytes;
    if (g_end + need > g_cap)
    {
        rt_log("[texcache] %s: %llu bytes and %llu more pass %llu: started over\n", g_path,
            (unsigned long long)g_end, (unsigned long long)need, (unsigned long long)g_cap);
        start_over();
    }
    Rec* index = got(malloc((size_t)n * sizeof(Rec)));
    uint32_t k = 0;
    bytes = 0;
    for (uint32_t i = 0; i < g_ne; i++)
    {
        Entry* e = &g_e[i];
        if (!(e->r.flags & ENT_PENDING))
            continue;
        /* a batch bigger than the whole pack: the rest is dropped */
        if (g_end + sizeof(BatchHeader) + (uint64_t)(k + 1) * sizeof(Rec) + bytes + e->r.size > g_cap)
        {
            e->r.flags = ENT_DEAD;
            continue;
        }
        index[k] = e->r;
        index[k].flags &= REC_CW;
        index[k].pad = 0;
        k++, bytes += e->r.size;
    }
    BatchHeader b = { BATCH_MAGIC, k, bytes, hash64(index, (size_t)k * sizeof(Rec)) };
    int ok = k && at(g_end) && set(&b, sizeof b) && set(index, (size_t)k * sizeof(Rec));
    uint64_t off = g_end + sizeof b + (uint64_t)k * sizeof(Rec);
    for (uint32_t i = 0; i < g_ne; i++)
    {
        Entry* e = &g_e[i];
        if (!(e->r.flags & ENT_PENDING))
            continue;
        ok = ok && set(g_pend + e->at, e->r.size);
        e->r.flags &= ~ENT_PENDING;
        e->at = off;
        off += e->r.size;
    }
    free(index);
    g_npend = 0;
    if (!k)
        return;
    if (!ok)
    {
        for (uint32_t i = 0; i < g_ne; i++)
            if (g_e[i].at >= g_end)
                g_e[i].r.flags |= ENT_DEAD;
        rt_log("[texcache] %s: cannot write a batch at %llu\n", g_path, (unsigned long long)g_end);
        cut(g_end);
        return;
    }
    g_end = off;
    rt_log("[texcache] wrote %u surfaces, %llu bytes; the pack is %llu bytes\n", k, (unsigned long long)bytes,
        (unsigned long long)g_end);
}

static void burst_end(void)
{
    if (g_burst.hits + g_burst.misses + g_burst.passed)
    {
        char check[64] = "";
        if (g_mode == 2)
            snprintf(check, sizeof check, "; check: %u differ, %u another d3dx_fpu_cw", g_burst.differ,
                g_burst.cw_differ);
        rt_log("[texcache] at %.3f s: %u hits, %u misses, %u damaged, %u passed%s; %.1f ms\n", g_burst.start_ns / 1e9,
            g_burst.hits, g_burst.misses, g_burst.damaged, g_burst.passed, check, g_burst.ns / 1e6);
    }
    memset(&g_burst, 0, sizeof g_burst);
    flush();
}

/* --- the wrap ------------------------------------------------------------------------------------------------ */
/* a 4x4 block's bytes (DXT) or a pixel's; 0 for a format not kept */
static unsigned fmt_unit(uint32_t f, int* block)
{
    *block = 0;
    switch (f)
    {
    case 0x31545844: /* DXT1 */
        *block = 1;
        return 8;
    case 0x32545844: case 0x33545844: case 0x34545844: case 0x35545844: /* DXT2-5 */
        *block = 1;
        return 16;
    case 20: /* R8G8B8 */
        return 3;
    case 21: case 22: /* A8R8G8B8, X8R8G8B8 */
        return 4;
    case 23: case 24: case 25: case 26: case 29: case 30: case 51: /* 16-bit RGB, A8R3G3B2, A8L8 */
        return 2;
    case 27: case 28: case 41: case 50: case 52: /* R3G3B2, A8, P8, L8, A4L4 */
        return 1;
    default:
        return 0;
    }
}

/* the rows of a rectangle of an image: the first byte, bytes per row, rows */
typedef struct
{
    uint32_t first, row, rows;
} Rows;

static int rect_rows(uint32_t fmt, uint32_t l, uint32_t t, uint32_t r, uint32_t b, uint32_t pitch, Rows* out)
{
    int block;
    unsigned unit = fmt_unit(fmt, &block);
    if (!unit || r <= l || b <= t || r > 0x4000 || b > 0x4000)
        return 0;
    if (block)
        out->first = (t / 4) * pitch + (l / 4) * unit, out->row = ((r + 3) / 4 - l / 4) * unit,
        out->rows = (b + 3) / 4 - t / 4;
    else
        out->first = t * pitch + l * unit, out->row = (r - l) * unit, out->rows = b - t;
    return out->row <= pitch || out->rows == 1;
}

static uint32_t com(uint32_t obj, unsigned slot, unsigned nargs, const uint32_t* args)
{
    uint32_t all[5] = { obj };
    for (unsigned i = 0; i < nargs; i++)
        all[i + 1] = args[i];
    return guest_call(rd32(rd32(obj) + 4u * slot), nargs + 1, all);
}
#define SURFACE_GETDESC 8
#define SURFACE_LOCKRECT 9
#define SURFACE_UNLOCKRECT 10
#define LOCK_READONLY 0x10u

/* the surface's bytes to or from buf (packed rows); 0 if it would not lock */
static int surface_io(uint32_t surf, const Rows* rows, uint8_t* buf, int write)
{
    uint32_t locked = g_scratch + 32, a[3] = { locked, 0, write ? 0 : LOCK_READONLY };
    if (com(surf, SURFACE_LOCKRECT, 3, a))
        return 0;
    uint32_t pitch = rd32(locked), bits = rd32(locked + 4);
    for (uint32_t y = 0; y < rows->rows; y++)
    {
        uint8_t* p = GUEST_PTR(bits + y * pitch);
        if (write)
            memcpy(p, buf + (size_t)y * rows->row, rows->row);
        else
            memcpy(buf + (size_t)y * rows->row, p, rows->row);
    }
    com(surf, SURFACE_UNLOCKRECT, 0, NULL);
    return 1;
}

/* what decides a load's result */
typedef struct
{
    uint64_t key[2];
    uint32_t fmt, w, h;
    Rows dst;
    size_t size;
} Load;

/* D3DXLoadSurfaceFromMemory's arguments: pDestSurface, pDestPalette, pDestRect, pSrcMemory, SrcFormat, SrcPitch,
 * pSrcPalette, pSrcRect, Filter, ColorKey. 0 for a load not kept: part of a surface, one the game doesn't own, a
 * format not kept. */
static int load_key(const Guest* g, const uint32_t a[10], Load* l)
{
    uint32_t desc = g_scratch;
    if (!a[0] || !a[3] || !a[7] || com(a[0], SURFACE_GETDESC, 1, &desc))
        return 0;
    uint32_t usage = rd32(desc + 8), pool = rd32(desc + 12);
    l->fmt = rd32(desc), l->w = rd32(desc + 24), l->h = rd32(desc + 28);
    int whole = !a[2] || (!rd32(a[2]) && !rd32(a[2] + 4) && rd32(a[2] + 8) == l->w && rd32(a[2] + 12) == l->h);
    uint32_t sl = rd32(a[7]), st = rd32(a[7] + 4), sr = rd32(a[7] + 8), sb = rd32(a[7] + 12);
    Rows src;
    if (!whole || (usage & 3) || !pool || l->fmt == 40 || l->fmt == 41 ||
        !rect_rows(l->fmt, 0, 0, l->w, l->h, 0xffffffffu, &l->dst) || !rect_rows(a[4], sl, st, sr, sb, a[5], &src))
        return 0;
    uint32_t params[13] = { 1, l->fmt, l->w, l->h, a[4], sl, st, sr, sb, a[8], a[9], g->fcw, a[6] != 0 };
    Hash hs;
    hash_init(&hs);
    hash_add(&hs, params, sizeof params);
    if (a[6])
        hash_add(&hs, GUEST_PTR(a[6]), 1024); /* 256 PALETTEENTRYs */
    for (uint32_t y = 0; y < src.rows; y++)
        hash_add(&hs, GUEST_PTR(a[3] + src.first + y * a[5]), src.row);
    hash_end(&hs, l->key);
    l->size = (size_t)l->dst.row * l->dst.rows;
    return 1;
}

/* the pack's bytes for the load, or NULL */
static const uint8_t* lookup(const Load* l, Entry** out)
{
    Entry* e = *out = find(l->key[0], l->key[1]);
    if (!e || (e->r.flags & ENT_DEAD) || e->r.size != l->size)
        return NULL;
    if (e->r.flags & ENT_PENDING)
        return g_pend + e->at;
    g_buf = grow(g_buf, &g_capbuf, l->size, 1);
    if (at(e->at) && get(g_buf, l->size) && hash64(g_buf, l->size) == e->r.sum)
        return g_buf;
    g_burst.damaged++;
    return NULL;
}

/* FFXI_TEXCACHE=check: D3DX's bytes against the pack's, and the d3dx_fpu_cw it left against the one the hit puts
 * back. That global is dead between D3DX calls (each reader in the encoder runs after f_102f38ff writes it), and its
 * high half is ecx at that call, which can differ from one session to the next: counted apart. */
static void check(uint32_t surf, const Load* l, const uint8_t* bytes, uint32_t cw, uint32_t after)
{
    uint8_t* fresh = got(malloc(l->size));
    if (surface_io(surf, &l->dst, fresh, 0))
    {
        if (memcmp(fresh, bytes, l->size) && g_burst.differ++ < 20)
        {
            size_t i = 0;
            while (fresh[i] == bytes[i])
                i++;
            rt_log("[texcache] check: %08x %ux%u differs at byte %u of %u\n", l->fmt, l->w, l->h, (unsigned)i,
                (unsigned)l->size);
        }
        if (cw != after && g_burst.cw_differ++ < 20)
            rt_log("[texcache] check: %08x %ux%u: d3dx_fpu_cw %08x, the pack's %08x\n", l->fmt, l->w, l->h, after, cw);
    }
    free(fresh);
}

/* a miss: the surface's bytes for the next batch */
static void keep(uint32_t surf, const Load* l, uint32_t before, uint32_t after)
{
    g_pend = grow(g_pend, &g_cappend, g_npend + l->size, 1);
    if (!surface_io(surf, &l->dst, g_pend + g_npend, 0))
        return;
    Rec r = { l->key[0], l->key[1], hash64(g_pend + g_npend, l->size), (uint32_t)l->size, after,
        after != before ? REC_CW : 0, 0 };
    put(&r, g_npend, ENT_PENDING);
    g_npend += l->size;
}

static void d3dx_load_surface(Guest* g)
{
    uint64_t t0 = rt_monotonic_ns();
    if (t0 - g_last_ns > 500000000ull)
    {
        burst_end();
        g_burst.start_ns = t0;
    }
    if (!g_scratch)
        g_scratch = gheap_alloc(64, 1);
    uint32_t a[10];
    for (unsigned i = 0; i < 10; i++)
        a[i] = rt_arg(g, i);
    Load l;
    Entry* e = NULL;
    int kept = load_key(g, a, &l);
    const uint8_t* bytes = kept ? lookup(&l, &e) : NULL;
    if (bytes && g_mode == 1 && surface_io(a[0], &l.dst, (uint8_t*)bytes, 1))
    {
        if (e->r.flags & REC_CW)
            wr32(FFXI_D3DX_FPU_CW + RD, e->r.cw);
        rt_return(g, 0, 0x28);
        g_burst.hits++;
    }
    else
    {
        uint32_t before = rd32(FFXI_D3DX_FPU_CW + RD);
        rt_orig_d3dx_load_surface(g);
        uint32_t after = rd32(FFXI_D3DX_FPU_CW + RD);
        if (!kept || g->eax)
            g_burst.passed++;
        else if (bytes)
            check(a[0], &l, bytes, e->r.flags & REC_CW ? e->r.cw : before, after), g_burst.hits++;
        else
            keep(a[0], &l, before, after), g_burst.misses++;
    }
    g_last_ns = rt_monotonic_ns();
    g_burst.ns += g_last_ns - t0;
}

static void texcache_end(void)
{
    burst_end();
    if (g_f)
        plat_file_close(g_f);
    g_f = NULL;
}
#endif

void texcache_setup(const char* data_dir)
{
    const char* s = getenv("FFXI_TEXCACHE");
    int mode = !s ? 1 : !strcmp(s, "check") ? 2 : strcmp(s, "0") != 0;
#if HAVE_TEXCACHE
    if (!mode)
        return;
    char dir[1000];
    if (!data_dir && !cache_dir(dir, sizeof dir))
        return;
    snprintf(g_path, sizeof g_path, "%s%ctexcache.pack", data_dir ? data_dir : dir, plat_path_sep);
    const char* mb = getenv("FFXI_TEXCACHE_MB");
    g_cap = (mb && atoi(mb) > 0 ? (uint64_t)atoi(mb) : 1024) << 20;
    g_mode = mode;
    pack_open();
    if (!g_mode)
        return;
    rt_wrap_d3dx_load_surface = d3dx_load_surface;
    atexit(texcache_end);
    if (g_mode == 2)
        rt_log("[texcache] check: D3DX runs on every hit and is compared with the pack\n");
#else
    if (mode)
        rt_log("[texcache] build %s has no D3DX surface load wrap; D3DX runs alone\n", FFXI_BUILD);
#endif
}
