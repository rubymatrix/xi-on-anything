// SPDX-License-Identifier: MIT
// libdvm's disc cache (wl/platform/wii/dvm_cache_wii.c, compiled here over stand-ins for <dvm.h> and <sys/lock.h>)
// on the host: dvm_cases.h's eight cases over a disc in memory. With the fix every case passes; with libdvm 2.1.0's
// logic (wl_platform_fs_dvm_fix off: "dvmcacheold") every case fails. And the host's fake card (fs_fake_card.inc),
// fed the same calls, must count the same commands of the disc as the cache's code sent, both ways: its model of
// libdvm, the bug included when the switch is off, is the code's. Each way with the transfers' buffer aligned to 32
// bytes (whole pages straight to the disc) and not (every page through the cache).
#include <dvm.h>
#include <stdio.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/fs.h"
#include "wl/platform/wii/dvm_cache_wii.h"

static struct {
    uint32_t n[2][WL_FS_CMD_CLASSES];
    uint32_t sectors[2];
} g_real;                                    // the disc's commands since the cache was made
static uint32_t g_mismatch;                  // closes where the fake card counted otherwise
static uint32_t g_passed, g_failed;          // the cases' checks
static uint32_t g_total[2][WL_FS_CMD_CLASSES]; // every command of a run (the model's), by direction

static void dc_on_open(uint32_t pages) {
    wl_platform_fs_sd_pages_set(pages);
    wl_fs_fake_card_reset();
    memset(&g_real, 0, sizeof g_real);
}

static void dc_on_disc(bool write, uint32_t n) {
    g_real.n[write][wl_fs_cmd_class(n)]++;
    g_real.sectors[write] += n;
}

static void dc_on_close(const char *name) {
    wl_fs_fake_card_dvm_flush();
    WlFsCmdCounts f;
    wl_platform_fs_sd_counts(&f);
    bool same = f.kib[0] == g_real.sectors[0] / 2u && f.kib[1] == g_real.sectors[1] / 2u;
    for (uint32_t w = 0; w < 2u; w++) {
        for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
            same = same && f.n[w][k] == g_real.n[w][k];
            g_total[w][k] += f.n[w][k];
        }
    }
    if (!same) {
        g_mismatch++;
        printf("  %s: the fake card's commands differ from the cache's: reads %u/%u/%u/%u/%u (%u KB) against "
               "%u/%u/%u/%u/%u (%u sectors), writes %u/%u/%u/%u/%u (%u KB) against %u/%u/%u/%u/%u (%u sectors)\n",
               name, f.n[0][0], f.n[0][1], f.n[0][2], f.n[0][3], f.n[0][4], f.kib[0], g_real.n[0][0],
               g_real.n[0][1], g_real.n[0][2], g_real.n[0][3], g_real.n[0][4], g_real.sectors[0], f.n[1][0],
               f.n[1][1], f.n[1][2], f.n[1][3], f.n[1][4], f.kib[1], g_real.n[1][0], g_real.n[1][1],
               g_real.n[1][2], g_real.n[1][3], g_real.n[1][4], g_real.sectors[1]);
    }
}

static void dc_check(const char *name, bool ok, const char *detail) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
    }
    printf("  %s %s: %s\n", ok ? "PASS" : "FAIL", name, detail);
}

#define DC_CHECK(name, ok, detail) dc_check((name), (ok), (detail))
#define DC_ON_OPEN(pages) dc_on_open(pages)
#define DC_ON_IO(write, s, n, aligned) wl_fs_fake_card_dvm((write), (s), (n), (aligned))
#define DC_ON_DISC(write, n) dc_on_disc((write), (n))
#define DC_ON_CLOSE(name) dc_on_close(name)
#include "tests/platform/dvm_cases.h"

#define DC_ALL ((1u << DC_CASES) - 1u)

// The eight cases with the switch `fix` and the buffer `misalign` bytes off: the mask of those that failed.
static uint32_t run_cases(bool fix, uint32_t misalign) {
    printf("dvm cache: %s, buffer %s\n", fix ? "fixed" : "libdvm 2.1.0's logic (dvmcacheold)",
           misalign != 0u ? "not aligned" : "aligned to 32 bytes");
    wl_platform_fs_dvm_fix_set(fix);
    g_dc_misalign = misalign;
    g_mismatch = g_passed = g_failed = 0;
    memset(g_total, 0, sizeof g_total);
    uint32_t failed = dc_run();
    wl_platform_fs_dvm_fix_set(true);
    g_dc_misalign = 0;
    wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES);
    wl_fs_fake_card_reset();
    printf("dvm cache: failed mask %02x, %u closes where the fake card differs\n", (unsigned)failed,
           (unsigned)g_mismatch);
    return failed;
}

TEST fixed_cache_passes(void) {
    ASSERT_EQ_FMT(0u, run_cases(true, 0), "%02x");
    ASSERT_EQ(0u, g_mismatch);
    ASSERT_EQ(DC_CASES, g_passed);
    ASSERT_EQ(0u, g_dc_no_cache);
    PASS();
}

// wl_dvm_cache_wii_is (fs_wii.c's mount line) knows this file's cache from the disc under it and from a disc left
// uncached (bad parameters: libdvm gives the disc back).
TEST cache_identified(void) {
    DvmDisc disc = {.vt = &g_dc_disc_vt, .sector_shift = 9, .num_sectors = DC_SECTORS};
    DvmDisc *c = dvmDiscCacheCreate(&disc, 4, 64);
    ASSERT(c != &disc);
    ASSERT(wl_dvm_cache_wii_is(c));
    ASSERT_FALSE(wl_dvm_cache_wii_is(&disc));
    ASSERT_FALSE(wl_dvm_cache_wii_is(NULL));
    ASSERT_EQ(&disc, dvmDiscCacheCreate(&disc, 4, 48)); // (48: not a power of two)
    c->vt->destroy(c); // (nothing written: no call of the disc's)
    PASS();
}

TEST fixed_cache_passes_unaligned(void) {
    ASSERT_EQ_FMT(0u, run_cases(true, 8), "%02x");
    ASSERT_EQ(0u, g_mismatch);
    PASS();
}

// libdvm 2.1.0's logic fails every case, and the fake card models it command for command; its commands differ
// from the fixed cache's (the model follows the switch).
TEST upstream_logic_fails(void) {
    run_cases(true, 0);
    uint32_t fixed[2][WL_FS_CMD_CLASSES];
    memcpy(fixed, g_total, sizeof fixed);
    ASSERT_EQ_FMT(DC_ALL, run_cases(false, 0), "%02x");
    ASSERT_EQ(0u, g_mismatch);
    ASSERT(memcmp(fixed, g_total, sizeof fixed) != 0);
    PASS();
}

TEST upstream_logic_unaligned_modelled(void) {
    uint32_t failed = run_cases(false, 8);
    ASSERT(failed != 0u); // (the part-page cases; whole pages no longer go straight to the disc)
    ASSERT_EQ(0u, g_mismatch);
    PASS();
}

// ---- xi (2026-11-23): wl_dvm_cache_wii_through, the swap file's fixed handle's transfers (fs.h) ----------------

static uint8_t *g_th_data;               // the disc: DC_SECTORS sectors
static uint32_t g_th_calls[2], g_th_sectors[2];

static bool th_read(DvmDisc *d, void *b, sec_t s, sec_t n) {
    (void)d;
    if (s >= DC_SECTORS || n > DC_SECTORS - s) {
        return false;
    }
    g_th_calls[0]++;
    g_th_sectors[0] += n;
    memcpy(b, g_th_data + (size_t)s * 512u, (size_t)n * 512u);
    return true;
}

static bool th_write(DvmDisc *d, const void *b, sec_t s, sec_t n) {
    (void)d;
    if (s >= DC_SECTORS || n > DC_SECTORS - s) {
        return false;
    }
    g_th_calls[1]++;
    g_th_sectors[1] += n;
    memcpy(g_th_data + (size_t)s * 512u, b, (size_t)n * 512u);
    return true;
}

static void th_flush(DvmDisc *d) {
    (void)d;
}

static void th_destroy(DvmDisc *d) {
    (void)d;
}

static const DvmDiscIface g_th_vt = {th_destroy, th_read, th_write, th_flush};

static void th_fill(uint8_t *p, uint32_t first, uint32_t n, uint32_t gen) {
    for (uint32_t i = 0; i < n; i++) {
        dc_fill(p + (size_t)i * 512u, first + i, gen);
    }
}

// sectors [first, first + n) of `p` are generation `gen`'s
static bool th_is(const uint8_t *p, uint32_t first, uint32_t n, uint32_t gen) {
    for (uint32_t i = 0; i < n; i++) {
        if (!dc_same(p + (size_t)i * 512u, first + i, gen)) {
            return false;
        }
    }
    return true;
}

// A page held dirty (a part page written through the cache), then a read and a write straight through it that
// straddle it: the read gives the page's newer sectors, the write's bytes land in the page as on the disc, nothing is
// loaded (each through transfer is exactly one call of the disc's), and the page's write-back leaves the disc right.
TEST through_is_coherent(void) {
    g_th_data = malloc((size_t)DC_SECTORS * 512u);
    uint8_t *buf = aligned_alloc(32, 128u * 512u);
    ASSERT(g_th_data != NULL && buf != NULL);
    th_fill(g_th_data, 0, DC_SECTORS, 0);
    DvmDisc disc = {.vt = &g_th_vt, .sector_shift = 9, .num_sectors = DC_SECTORS};
    DvmDisc *c = dvmDiscCacheCreate(&disc, 4, 64);
    ASSERT(c != &disc);
    ASSERT_FALSE(wl_dvm_cache_wii_through(&disc, buf, 0, 8, false)); // (not a cache)
    // sectors 70-73 written through the cache (a part of page 64: loaded, then dirty)
    th_fill(buf, 70, 4, 1);
    ASSERT(c->vt->write_sectors(c, buf, 70, 4));
    ASSERT_EQ(1u, g_th_calls[0]); // (the page's load)
    ASSERT_EQ(0u, g_th_calls[1]);
    // a read straight through, 60-79: the disc's, and the held page's newer 70-73
    memset(buf, 0, 20u * 512u);
    ASSERT(wl_dvm_cache_wii_through(c, buf, 60, 20, false));
    ASSERT_EQ(2u, g_th_calls[0]);
    ASSERT_EQ(64u + 20u, g_th_sectors[0]); // (no page loaded)
    ASSERT(th_is(buf, 60, 10, 0));
    ASSERT(th_is(buf + 10u * 512u, 70, 4, 1));
    ASSERT(th_is(buf + 14u * 512u, 74, 6, 0));
    // a write straight through, 72-90 (generation 2): the disc's, and the held page's
    th_fill(buf, 72, 19, 2);
    ASSERT(wl_dvm_cache_wii_through(c, buf, 72, 19, true));
    ASSERT_EQ(1u, g_th_calls[1]);
    ASSERT_EQ(19u, g_th_sectors[1]);
    ASSERT(th_is(g_th_data + 72u * 512u, 72, 19, 2));
    ASSERT(th_is(g_th_data + 70u * 512u, 70, 2, 0)); // (the page's dirty 70-71 not written back yet)
    // the page read through the cache (held: no call of the disc's) has every newest sector
    ASSERT(c->vt->read_sectors(c, buf, 64, 64));
    ASSERT_EQ(2u, g_th_calls[0]);
    ASSERT(th_is(buf, 64, 6, 0));
    ASSERT(th_is(buf + 6u * 512u, 70, 2, 1));
    ASSERT(th_is(buf + 8u * 512u, 72, 19, 2));
    ASSERT(th_is(buf + 27u * 512u, 91, 37, 0));
    // its write-back: the disc right
    c->vt->flush(c);
    ASSERT(th_is(g_th_data + 64u * 512u, 64, 6, 0));
    ASSERT(th_is(g_th_data + 70u * 512u, 70, 2, 1));
    ASSERT(th_is(g_th_data + 72u * 512u, 72, 19, 2));
    ASSERT(th_is(g_th_data + 91u * 512u, 91, 37, 0));
    // a transfer of pages the cache does not hold: the disc's alone, no page taken (a read of them after it is the
    // disc's too: one call of the disc's for the whole pages, aligned)
    th_fill(buf, 256, 128, 3);
    ASSERT(wl_dvm_cache_wii_through(c, buf, 256, 128, true));
    ASSERT(th_is(g_th_data + 256u * 512u, 256, 128, 3));
    ASSERT_FALSE(wl_dvm_cache_wii_through(c, buf, DC_SECTORS - 4u, 8, false)); // (past the disc)
    c->vt->destroy(c);
    free(buf);
    free(g_th_data);
    PASS();
}

SUITE(dvm_cache) {
    RUN_TEST(fixed_cache_passes);
    RUN_TEST(fixed_cache_passes_unaligned);
    RUN_TEST(upstream_logic_fails);
    RUN_TEST(upstream_logic_unaligned_modelled);
    RUN_TEST(cache_identified);
    RUN_TEST(through_is_coherent);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(dvm_cache);
    GREATEST_MAIN_END();
}
