// SPDX-License-Identifier: MIT
// libdvm's disc cache (dvmDiscCacheCreate: wl/platform/wii/dvm_cache_wii.c in every Wii program, libfat.a's
// dvm_cache.o before it) over a disc in memory, no card: eight cases of transfers that libdvm 2.1.0's cache gets
// wrong, deterministically (wl/platform/README.md, "libdvm's cache"). Each passes against the fixed cache and fails
// against libdvm 2.1.0's logic (wl_platform_fs_dvm_fix off, or libfat.a's own object). Run on the host
// (test_platform_dvm_cache.c: both ways, and the fake card's model against the cache's commands) and on the console
// (suite_dvm_cache.c, the console runner's suite dvm_cache).
//
// The bug: one transfer that misses on a part page and then reaches the next page, which the cache holds, takes
// that page as not cached: reloads it from the card into a second entry (a part page) or goes around it to the card
// (whole pages). FatFs sends a cluster at most a call, so on a card whose clusters are not on libdvm's 64-sector
// pages some clusters are such a transfer; fs_wii.c's own calls through the cache are many pages long.
//
// The includer gives DvmDisc, DvmDiscIface, sec_t and dvmDiscCacheCreate (<dvm.h>, or the host's stand-in) and may
// define, before including it:
//   DC_CHECK(name, ok, detail)       one case's result (default: wlt_check, tests/platform/check.h);
//   DC_ON_OPEN(pages)                a cache of `pages` pages was made over a fresh disc;
//   DC_ON_IO(write, s, n, aligned)   the test called the cache: `n` sectors at `s`;
//   DC_ON_DISC(write, n)             the cache called the disc: `n` sectors;
//   DC_ON_CLOSE(name)                the cache was flushed, at the end of the case's part `name`.
// g_dc_misalign (0 by default): the transfers' buffer that many bytes past a 32-byte boundary (whole pages then go
// through the cache, never straight to the disc). dc_run() returns a mask of the cases that failed (bit i: case
// i + 1); a case whose cache could not be made fails too (g_dc_no_cache counts them).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DC_CHECK
#include "tests/platform/check.h"
#define DC_CHECK(name, ok, detail) wlt_check((name), (ok), (detail))
#endif
#ifndef DC_ON_OPEN
#define DC_ON_OPEN(pages) ((void)(pages))
#endif
#ifndef DC_ON_IO
#define DC_ON_IO(write, s, n, aligned) ((void)(write), (void)(s), (void)(n), (void)(aligned))
#endif
#ifndef DC_ON_DISC
#define DC_ON_DISC(write, n) ((void)(write), (void)(n))
#endif
#ifndef DC_ON_CLOSE
#define DC_ON_CLOSE(name) ((void)(name))
#endif

#define DC_SECTORS 3072u    // the disc: 1.5 MB
#define DC_BUF_SECTORS 256u // a transfer's buffer: 128 KB
#define DC_CASES 8u

typedef struct {
    DvmDisc base;
    uint8_t *data;
} DcDisc;

static DcDisc g_dc_disc;
static uint32_t *g_dc_gen; // [sector] the generation the disc should read (the model)
static uint8_t *g_dc_mem;  // the transfers' buffer (32-byte aligned), g_dc_misalign bytes in
static uint32_t g_dc_misalign;
static uint32_t g_dc_next_gen, g_dc_first_bad;
// dc_open's calls that got no cache (dvmDiscCacheCreate gave the disc back): each one's case fails
static uint32_t g_dc_no_cache;

static bool dc_disc_read(DvmDisc *d, void *b, sec_t s, sec_t n) {
    DcDisc *m = (DcDisc *)d;
    if (s >= DC_SECTORS || n > DC_SECTORS - s) {
        return false;
    }
    DC_ON_DISC(false, (uint32_t)n);
    memcpy(b, m->data + (size_t)s * 512u, (size_t)n * 512u);
    return true;
}

static bool dc_disc_write(DvmDisc *d, const void *b, sec_t s, sec_t n) {
    DcDisc *m = (DcDisc *)d;
    if (s >= DC_SECTORS || n > DC_SECTORS - s) {
        return false;
    }
    DC_ON_DISC(true, (uint32_t)n);
    memcpy(m->data + (size_t)s * 512u, b, (size_t)n * 512u);
    return true;
}

static void dc_disc_flush(DvmDisc *d) {
    (void)d;
}

static void dc_disc_destroy(DvmDisc *d) {
    (void)d; // (the cache's destroy drops its user: the disc stays)
}

static const DvmDiscIface g_dc_disc_vt = {dc_disc_destroy, dc_disc_read, dc_disc_write, dc_disc_flush};

// A sector's bytes: its number, its generation, then words of both.
static uint32_t dc_word(uint32_t sector, uint32_t gen, uint32_t k) {
    return k == 0u   ? sector
           : k == 1u ? gen
                     : (sector * 0x9E3779B1u) ^ (gen * 0x85EBCA77u) ^ (k * 0xC2B2AE3Du);
}

static void dc_fill(uint8_t *p, uint32_t sector, uint32_t gen) {
    for (uint32_t k = 0; k < 128u; ++k) {
        uint32_t w = dc_word(sector, gen, k);
        memcpy(p + 4u * k, &w, 4u);
    }
}

static bool dc_same(const uint8_t *p, uint32_t sector, uint32_t gen) {
    for (uint32_t k = 0; k < 128u; ++k) {
        uint32_t w;
        memcpy(&w, p + 4u * k, 4u);
        if (w != dc_word(sector, gen, k)) {
            return false;
        }
    }
    return true;
}

// A fresh disc (every sector generation 0) and a cache of `pages` pages of 64 sectors over it; NULL: none.
static DvmDisc *dc_open(uint32_t pages) {
    for (uint32_t s = 0; s < DC_SECTORS; ++s) {
        dc_fill(g_dc_disc.data + (size_t)s * 512u, s, 0);
        g_dc_gen[s] = 0;
    }
    g_dc_disc.base.vt = &g_dc_disc_vt;
    g_dc_disc.base.io_type = 0x44434D44u; // (DCMD: no driver of libdvm's)
    g_dc_disc.base.features = 3u;
    g_dc_disc.base.num_users = 0;
    g_dc_disc.base.sector_shift = 9;
    g_dc_disc.base.num_sectors = DC_SECTORS;
    g_dc_next_gen = 1;
    g_dc_first_bad = UINT32_MAX;
    DvmDisc *c = dvmDiscCacheCreate(&g_dc_disc.base, pages, 64);
    if (c == &g_dc_disc.base) {
        g_dc_no_cache++;
        return NULL;
    }
    DC_ON_OPEN(pages);
    return c;
}

// One call of the cache: a write of fresh generations (the model follows), or a read checked against the model.
// Returns the sectors that read wrong.
static uint32_t dc_io(DvmDisc *c, uint32_t s, uint32_t n, bool write) {
    if (n == 0u || n > DC_BUF_SECTORS) {
        return 0;
    }
    uint8_t *buf = g_dc_mem + g_dc_misalign;
    bool aligned = ((uintptr_t)buf & 31u) == 0u;
    if (write) {
        uint32_t gen = g_dc_next_gen++;
        for (uint32_t i = 0; i < n; ++i) {
            dc_fill(buf + i * 512u, s + i, gen);
            g_dc_gen[s + i] = gen;
        }
        DC_ON_IO(true, s, n, aligned);
        return c->vt->write_sectors(c, buf, s, n) ? 0u : n;
    }
    memset(buf, 0, (size_t)n * 512u);
    DC_ON_IO(false, s, n, aligned);
    if (!c->vt->read_sectors(c, buf, s, n)) {
        return n;
    }
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (!dc_same(buf + i * 512u, s + i, g_dc_gen[s + i])) {
            if (bad == 0u && g_dc_first_bad == UINT32_MAX) {
                g_dc_first_bad = s + i;
            }
            ++bad;
        }
    }
    return bad;
}

// The cache flushed and closed: the disc's sectors that do not hold their last write.
static uint32_t dc_close(DvmDisc *c, const char *name) {
    c->vt->flush(c);
    DC_ON_CLOSE(name);
    c->vt->destroy(c);
    uint32_t bad = 0;
    for (uint32_t s = 0; s < DC_SECTORS; ++s) {
        if (!dc_same(g_dc_disc.data + (size_t)s * 512u, s, g_dc_gen[s])) {
            ++bad;
        }
    }
    return bad;
}

// A file on a FAT card as FatFs moves it: `cs`-sector clusters from the data area's sector `data0`, the file's
// from cluster `c0` on, contiguous; a transfer split at clusters, one call each (FatFs: a cluster at most a disk
// call). Returns the sectors that read wrong.
typedef struct {
    uint32_t data0, cs, c0;
} DcFile;

static uint32_t dc_file_io(DvmDisc *c, const DcFile *f, uint32_t fs, uint32_t n, bool write) {
    uint32_t bad = 0;
    while (n > 0u) {
        uint32_t in = fs % f->cs, m = f->cs - in < n ? f->cs - in : n;
        bad += dc_io(c, f->data0 + (f->c0 + fs / f->cs) * f->cs + in, m, write);
        fs += m, n -= m;
    }
    return bad;
}

// `count` part-page reads (a sector each) of the pages from `page` on: other traffic (the FAT's, a folder's) that
// ages the cache's pages.
static void dc_touch(DvmDisc *c, uint32_t page, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        dc_io(c, (page + i) * 64u + 1u, 1, false);
    }
}

static uint32_t g_dc_rng;
static uint32_t dc_rnd(void) {
    g_dc_rng ^= g_dc_rng << 13;
    g_dc_rng ^= g_dc_rng >> 17;
    g_dc_rng ^= g_dc_rng << 5;
    return g_dc_rng;
}

// A swap file's traffic on a card laid out as `f`: groups of 8 slots of 4 KB (64 sectors); runs of 1-4 whole groups
// written at once (a batch), single slots written alone, reads of one or two groups from a group's start (a fault
// and its read-ahead), reads of 1-16 slots from any slot (a file's reads), and other traffic (the FAT, folders,
// other files) as 1-8 sector transfers before the data area; `groups` groups (a hot file: pages come back). Returns
// the stale sectors read and adds the disc's wrong sectors after a flush to *lost.
static uint32_t dc_swap_traffic(DvmDisc *c, const DcFile *f, uint32_t groups, uint32_t ops, uint32_t seed,
                                uint32_t *lost, const char *name) {
    uint32_t bad = 0;
    g_dc_rng = seed;
    for (uint32_t op = 0; op < ops; ++op) {
        uint32_t r = dc_rnd() % 16u, g = dc_rnd() % groups;
        if (r < 4u) { // a batch into a run of groups
            uint32_t n = 1u + dc_rnd() % 4u;
            if (g + n > groups) {
                g = groups - n;
            }
            bad += dc_file_io(c, f, g * 64u, n * 64u, true);
        } else if (r < 6u) { // a single slot
            bad += dc_file_io(c, f, (g * 8u + dc_rnd() % 8u) * 8u, 8u, true);
        } else if (r < 9u) { // a fault: its group, and the next
            bad += dc_file_io(c, f, g * 64u, (g + 1u < groups && (dc_rnd() & 1u) != 0u ? 2u : 1u) * 64u, false);
        } else if (r < 11u) { // a read from any slot on
            uint32_t s = g * 8u + dc_rnd() % 8u, n = 1u + dc_rnd() % 16u;
            if (s + n > groups * 8u) {
                n = groups * 8u - s;
            }
            bad += dc_file_io(c, f, s * 8u, n * 8u, false);
        } else { // the rest of the card's traffic
            uint32_t s = dc_rnd() % (f->data0 - 8u), n = 1u + dc_rnd() % 8u;
            bad += dc_io(c, s, n, r < 13u);
        }
    }
    *lost += dc_close(c, name);
    return bad;
}

static uint32_t dc_run(void) {
    uint32_t failed = 0, lost = 0, bad = 0;
    char detail[240];
    g_dc_disc.data = (uint8_t *)malloc((size_t)DC_SECTORS * 512u);
    g_dc_gen = (uint32_t *)malloc(DC_SECTORS * sizeof *g_dc_gen);
    g_dc_mem = (uint8_t *)aligned_alloc(32u, DC_BUF_SECTORS * 512u + 32u);
    if (g_dc_disc.data == NULL || g_dc_gen == NULL || g_dc_mem == NULL) {
        DC_CHECK("dvm_memory", false, "the disc in memory (1.5 MB) and a buffer");
        free(g_dc_disc.data), free(g_dc_gen), free(g_dc_mem);
        return (1u << DC_CASES) - 1u;
    }
    g_dc_no_cache = 0;
    DvmDisc *c;
#define DC_CASE(i, name, ok, ...)                                                                                     \
    do {                                                                                                              \
        bool ok_ = (ok);                                                                                              \
        snprintf(detail, sizeof detail, __VA_ARGS__);                                                                 \
        DC_CHECK(name, ok_, detail);                                                                                  \
        if (!ok_) {                                                                                                   \
            failed |= 1u << ((i) - 1u);                                                                               \
        }                                                                                                             \
    } while (0)
#define DC_NO_CACHE(i, name, pages)                                                                                   \
    DC_CASE(i, name, false, "no cache: dvmDiscCacheCreate gave the disc back (no memory for %u pages?)", (pages))

    // 1. A read across a page the cache lacks into the next page, cached and changed (4 pages, libdvm's default):
    // sectors 64..71 written, then 56..71 read in one call (FatFs's read of a cluster at sector 56), then 64..71.
    if ((c = dc_open(4)) != NULL) {
        dc_io(c, 64, 8, true);
        bad = dc_io(c, 56, 16, false);
        bad += dc_io(c, 64, 8, false);
        lost = dc_close(c, "dvm_1");
        DC_CASE(1, "dvm_straddle_read", bad == 0u && lost == 0u,
                "a read of 56..71 (64..71 cached, changed) reads the change: %u sectors stale, %u wrong on the "
                "disc after a flush",
                (unsigned)bad, (unsigned)lost);
    } else {
        DC_NO_CACHE(1, "dvm_straddle_read", 4u);
    }
    // 2. A write across a page the cache lacks into the next page, cached and changed: 64..79 written, then 56..71
    // in one call; read back, then flushed (libdvm 2.1.0: the second write went into a copy, and the first entry's
    // write-back put the older 64..71 on the disc after it).
    if ((c = dc_open(4)) != NULL) {
        dc_io(c, 64, 16, true);
        dc_io(c, 56, 16, true);
        bad = dc_io(c, 56, 24, false);
        lost = dc_close(c, "dvm_2");
        DC_CASE(2, "dvm_straddle_write", bad == 0u && lost == 0u,
                "a write of 56..71 over 64..79 (cached, changed) is kept: %u sectors stale, %u wrong on the disc "
                "after a flush (a lost write)",
                (unsigned)bad, (unsigned)lost);
    } else {
        DC_NO_CACHE(2, "dvm_straddle_write", 4u);
    }
    // 3. Whole pages past a cached page, aligned (straight to the disc): 130..131 written (page 128 cached,
    // changed), then 40..199 read in one call: a part page (40..63, a miss), whole pages 64 and 128, a part page 192.
    if ((c = dc_open(4)) != NULL) {
        dc_io(c, 130, 2, true);
        bad = dc_io(c, 40, 160, false);
        lost = dc_close(c, "dvm_3");
        DC_CASE(3, "dvm_whole_read", bad == 0u && lost == 0u,
                "a read of 40..199 past page 128 (cached, changed) reads its change: %u sectors stale, %u wrong on "
                "the disc",
                (unsigned)bad, (unsigned)lost);
    } else {
        DC_NO_CACHE(3, "dvm_whole_read", 4u);
    }
    // 4. The same as a write: 40..199 written in one call over 130..131 (cached, changed), then 128..135 read and
    // the disc flushed (libdvm 2.1.0: the disc got the new 128..191 around the cached page, whose write-back then
    // put the older 130..131 over them, and reads kept the cached page's older bytes).
    if ((c = dc_open(4)) != NULL) {
        dc_io(c, 130, 2, true);
        dc_io(c, 40, 160, true);
        bad = dc_io(c, 128, 8, false);
        lost = dc_close(c, "dvm_4");
        DC_CASE(4, "dvm_whole_write", bad == 0u && lost == 0u,
                "a write of 40..199 past page 128 (cached, changed) is kept: %u sectors stale, %u wrong on the disc",
                (unsigned)bad, (unsigned)lost);
    } else {
        DC_NO_CACHE(4, "dvm_whole_write", 4u);
    }
    // 5. A swap file whose groups start at a page's sector 56 (the corruption of 2026-11-22: a page read back as
    // zeros while the card held its bytes): 8 KB clusters from sector 1032 (8 past a page), the file from cluster 3,
    // so its 32 KB groups lie at Q+56..Q+1+55; 16 pages (xiwl's mount). Group 4 written (pages Q and Q+1
    // changed), other traffic, group 5 written (Q+1 again, and Q+2), more traffic (Q out of the cache, Q+1 still
    // in), then a fault's read of groups 4 and 5: its first cluster, Q+56..Q+1+7, is the straddling call, and
    // libdvm 2.1.0 loads Q+1 again from the card: slots 1-7 of group 4 read the card's older bytes.
    if ((c = dc_open(16)) != NULL) {
        const DcFile swap = {1032u, 16u, 3u};
        dc_file_io(c, &swap, 4u * 64u, 64u, true);
        dc_touch(c, 0, 13);
        dc_file_io(c, &swap, 5u * 64u, 64u, true);
        dc_touch(c, 13, 2);
        bad = dc_file_io(c, &swap, 4u * 64u, 128u, false);
        bad += dc_file_io(c, &swap, 4u * 64u, 64u, false); // (and the fault after it: the stale copy stays first)
        lost = dc_close(c, "dvm_5");
        DC_CASE(5, "dvm_swap_groups", bad == 0u && lost == 0u,
                "a swap file's group read (data at 1032, groups at a page's 56) reads the batch written: %u sectors "
                "stale (first %d), %u wrong on the disc",
                (unsigned)bad, g_dc_first_bad == UINT32_MAX ? -1 : (int)g_dc_first_bad, (unsigned)lost);
    } else {
        DC_NO_CACHE(5, "dvm_swap_groups", 16u);
    }
    // 6. A card of 8 KB clusters from sector 545 (33 past a page): a file of 4 clusters written (its cluster at
    // 561..576 is 15 sectors of page 512 and 1 of page 576, the slot at 569..576 7 and 1), other traffic, its third
    // cluster written again (page 576 changed again), more traffic (page 512 out of the cache, 576 in), then the
    // straddling cluster read whole, or (a fresh disc) the straddling slot alone: libdvm 2.1.0 reads sector 576
    // from the card.
    {
        static const uint32_t reads[2][2] = {{16u, 16u}, {24u, 8u}}; // (the file's sector, sectors)
        const DcFile rf = {545u, 16u, 0u};
        uint32_t first = UINT32_MAX;
        bad = 0, lost = 0;
        c = NULL;
        for (uint32_t k = 0; k < 2u; ++k) {
            if ((c = dc_open(16)) == NULL) {
                break;
            }
            dc_file_io(c, &rf, 0, 64u, true);
            dc_touch(c, 32, 13);
            dc_file_io(c, &rf, 32u, 16u, true);
            dc_touch(c, 45, 2);
            bad += dc_file_io(c, &rf, reads[k][0], reads[k][1], false);
            if (first == UINT32_MAX) {
                first = g_dc_first_bad;
            }
            lost += dc_close(c, k == 0u ? "dvm_6a" : "dvm_6b");
        }
        DC_CASE(6, "dvm_file_straddle", c != NULL && bad == 0u && lost == 0u,
                "a file's straddling cluster and slot (data at 545) read their last writes: %u sectors stale "
                "(first %d), %u wrong on the disc",
                (unsigned)bad, first == UINT32_MAX ? -1 : (int)first, (unsigned)lost);
    }
    // 7, 8. A swap file's traffic, random (a fixed seed: the same transfers each run), on both cards.
    {
        static const DcFile cards[2] = {{1032u, 16u, 3u}, {545u, 16u, 0u}};
        for (uint32_t k = 0; k < 2u; ++k) {
            lost = 0, bad = 0;
            if ((c = dc_open(16)) != NULL) {
                bad = dc_swap_traffic(c, &cards[k], 24u, 3000u, 0x5EED0001u + k, &lost, k == 0u ? "dvm_7" : "dvm_8");
            }
            DC_CASE(7u + k, k == 0u ? "dvm_swap_traffic_1032" : "dvm_swap_traffic_545", c != NULL && bad == 0u &&
                    lost == 0u,
                    "a swap file's traffic (3000 transfers, data at %u, the file from cluster %u) reads every write: "
                    "%u sectors stale (first %d), %u wrong on the disc after a flush",
                    (unsigned)cards[k].data0, (unsigned)cards[k].c0, (unsigned)bad,
                    g_dc_first_bad == UINT32_MAX ? -1 : (int)g_dc_first_bad, (unsigned)lost);
        }
    }
#undef DC_NO_CACHE
#undef DC_CASE
    free(g_dc_disc.data), free(g_dc_gen), free(g_dc_mem);
    g_dc_disc.data = NULL, g_dc_gen = NULL, g_dc_mem = NULL;
    return failed;
}
