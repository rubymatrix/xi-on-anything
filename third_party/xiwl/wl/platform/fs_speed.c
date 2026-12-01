// SPDX-License-Identifier: MIT
// The card's read speed through libfat and straight from the card, on one big file, and its write speed by
// command size both ways (fs.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/fs.h"

#define SEQ_CHUNK (256u << 10)
#define SEQ_BYTES (16u << 20)
#define RND_BIG (64u << 10)
#define RND_BIG_COUNT 100u
#define RND_PAGE 4096u
#define RND_PAGE_COUNT 200u

static uint32_t lcg(uint32_t *s) {
    *s = *s * 1103515245u + 12345u;
    return *s >> 1;
}

static uint32_t fnv(uint32_t h, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

// One way's pass (`fast`: straight from the card) of `count` reads of `len` bytes: at `seq` steps from
// 0, else at offsets from `seed` (multiples of `align`), into `buf` at the offset's alignment (as the
// kernel reads). Its time in *us and a checksum of the bytes in *sum.
static WlResult pass(WlPlatformFile *f, bool fast, uint8_t *buf, uint32_t count, uint32_t len, bool seq, uint32_t seed,
                     uint32_t align, uint64_t *us, uint32_t *sum) {
    uint64_t size = wl_platform_fs_size(f);
    uint64_t span = size > len ? size - len : 0u;
    wl_platform_fs_fast_set(fast);
    *sum = 2166136261u;
    uint64_t t0 = wl_platform_fs_clock_us();
    for (uint32_t i = 0; i < count; i++) {
        uint64_t at = seq ? (uint64_t)i * len : (span != 0u ? (uint64_t)lcg(&seed) * align % span : 0u);
        at -= at % align;
        uint32_t n = at + len <= size ? len : (uint32_t)(size - at);
        uint8_t *to = buf + (at & 31u);
        WlResult r = wl_platform_fs_read_at(f, at, to, n);
        if (r != WL_OK) {
            return r;
        }
        *sum = fnv(*sum, to, n);
    }
    *us = wl_platform_fs_clock_us() - t0;
    return WL_OK;
}

static uint32_t kib_s(uint64_t bytes, uint64_t us) {
    return us != 0u ? (uint32_t)(bytes * 1000000u / (us * 1024u)) : 0u;
}

// Both ways of one kind of read, logged: MB/s and ms a read, and the transfers a read straight
// from the card made.
static WlResult compare(WlPlatformFile *f, const char *what, uint8_t *buf, uint32_t count, uint32_t len, bool seq,
                        uint32_t align, uint32_t *out, bool *same) {
    uint64_t us[2];
    uint32_t sum[2];
    WlPlatformFsReads a, b;
    WlResult r = pass(f, false, buf, count, len, seq, 77u, align, &us[0], &sum[0]);
    wl_platform_fs_reads(&a);
    if (r == WL_OK) {
        r = pass(f, true, buf, count, len, seq, 77u, align, &us[1], &sum[1]);
    }
    wl_platform_fs_reads(&b);
    if (r != WL_OK) {
        WL_LOG_E("FS", "speed test, %s: %s", what, wl_result_name(r));
        return r;
    }
    uint64_t bytes = (uint64_t)count * len;
    uint32_t fast_calls = b.fast_calls - a.fast_calls;
    for (int k = 0; k < 2; k++) {
        out[k] = kib_s(bytes, us[k]);
    }
    *same = *same && sum[0] == sum[1];
    WL_LOG_I("FS",
             "speed test, %s: libfat %u.%02u MB/s (%u.%u ms a read), straight from the card %u.%02u MB/s (%u.%u ms a "
             "read, %u of %u reads straight, %u transfers)%s",
             what, (unsigned)(out[0] / 1024u), (unsigned)(out[0] % 1024u * 100u / 1024u),
             (unsigned)(us[0] / count / 1000u), (unsigned)(us[0] / count / 100u % 10u), (unsigned)(out[1] / 1024u),
             (unsigned)(out[1] % 1024u * 100u / 1024u), (unsigned)(us[1] / count / 1000u),
             (unsigned)(us[1] / count / 100u % 10u), (unsigned)fast_calls, (unsigned)count,
             (unsigned)(b.transfers - a.transfers), sum[0] == sum[1] ? "" : "; THE BYTES DIFFER");
    return WL_OK;
}

WlResult wl_fs_speed_compare(const char *path, WlFsSpeedCompare *out) {
    if (path == NULL || out == NULL) {
        return WL_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    out->same = true;
    WlPlatformFile *f = NULL;
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ, &f);
    if (r != WL_OK) {
        WL_LOG_E("FS", "speed test: %s: %s", path, wl_result_name(r));
        return r;
    }
    bool was = wl_platform_fs_fast();
    uint8_t *buf = aligned_alloc(32, SEQ_CHUNK + 32u);
    if (buf == NULL) {
        wl_platform_fs_close(f);
        return WL_ERR_NOMEM;
    }
    uint64_t size = wl_platform_fs_size(f);
    WL_LOG_I("FS", "speed test of %s (%u KB)", path, (unsigned)(size >> 10));
    // the file's map made before the timing (the first read straight from the card makes it)
    wl_platform_fs_fast_set(true);
    uint64_t t0 = wl_platform_fs_clock_us();
    WlPlatformFsReads a, b;
    wl_platform_fs_reads(&a);
    r = wl_platform_fs_read_at(f, size > 2u * RND_BIG ? size - 2u * RND_BIG : 0u, buf,
                               size > 2u * RND_BIG ? RND_BIG : (uint32_t)size);
    wl_platform_fs_reads(&b);
    out->map_us = (uint32_t)(wl_platform_fs_clock_us() - t0);
    out->direct = b.fast_calls != a.fast_calls;
    WL_LOG_I("FS", "speed test: the first read %s in %u ms (the file's map made)",
             out->direct ? "straight from the card" : "through libfat (none straight from the card)",
             (unsigned)(out->map_us / 1000u));
    uint32_t seq_count = size >= SEQ_BYTES ? SEQ_BYTES / SEQ_CHUNK : (uint32_t)(size / SEQ_CHUNK);
    if (r == WL_OK && seq_count > 0u) {
        r = compare(f, "the first 16 MB (or all) in 256 KB reads", buf, seq_count, SEQ_CHUNK, true, 1u, out->seq_kib_s,
                    &out->same);
    }
    if (r == WL_OK && size > RND_BIG) {
        r = compare(f, "100 reads of 64 KB anywhere (the textures')", buf, RND_BIG_COUNT, RND_BIG, false, 1u,
                    out->big_kib_s, &out->same);
    }
    if (r == WL_OK && size > RND_PAGE) {
        r = compare(f, "200 reads of a 4 KB page anywhere (the paging's)", buf, RND_PAGE_COUNT, RND_PAGE, false,
                    RND_PAGE, out->page_kib_s, &out->same);
    }
    wl_platform_fs_fast_set(was);
    free(buf);
    wl_platform_fs_close(f);
    if (r == WL_OK) {
        WL_LOG_I("FS", "speed test: %s", out->same ? "the bytes read both ways are the same" : "THE BYTES DIFFER");
    }
    return r;
}

// ---- the write test (wl_fs_write_speed) ---------------------------------------------------------------------

#define WR_MAKE_CHUNK (256u << 10)
#define WR_GROW_CHUNK (64u << 10)
static const uint32_t k_write_sizes[WL_FS_WRITE_SIZES] = {32u << 10, 128u << 10, 512u << 10, 2u << 20};

// The bytes a pass writes at [at, at + n): a function of the offset and the pass, so that each pass writes
// other bytes than the one before it (a write that never reached the card reads back wrong).
static uint32_t wr_word(uint64_t at, uint32_t pass) {
    return (uint32_t)(at >> 2) * 2654435761u ^ (pass + 1u) * 0x9E3779B9u;
}

static void wr_fill(uint8_t *buf, uint64_t at, uint32_t n, uint32_t pass) {
    for (uint32_t i = 0; i + 4u <= n; i += 4u) {
        uint32_t w = wr_word(at + i, pass);
        memcpy(buf + i, &w, 4);
    }
}

// The pass's bytes read back from the start in WR_MAKE_CHUNK reads: whether they are the pass's.
static bool wr_check(WlPlatformFile *f, uint8_t *buf, uint64_t total, uint32_t pass) {
    for (uint64_t at = 0; at < total; at += WR_MAKE_CHUNK) {
        uint32_t n = total - at < WR_MAKE_CHUNK ? (uint32_t)(total - at) : WR_MAKE_CHUNK;
        if (wl_platform_fs_read_at(f, at, buf, n) != WL_OK) {
            return false;
        }
        for (uint32_t i = 0; i + 4u <= n; i += 4u) {
            uint32_t w;
            memcpy(&w, buf + i, 4);
            if (w != wr_word(at + i, pass)) {
                return false;
            }
        }
    }
    return true;
}

// One pass: the file's `total` bytes written from its start in writes of `len` (straight to the card or not),
// flushed; its rate in KiB/s (the writes and the flush timed, not the filling), its line logged with the card's
// commands it made, then its bytes read back.
static WlResult wr_pass(WlPlatformFile *f, const char *what, uint8_t *buf, uint64_t total, uint32_t len,
                        bool straight, uint32_t pass, uint32_t *rate, uint32_t *straight_calls, bool *same) {
    wl_platform_fs_straight_write_set(straight);
    WlFsCmdCounts c0, c1;
    WlPlatformFsWrites w0, w1;
    wl_platform_fs_sd_counts(&c0);
    wl_platform_fs_writes(&w0);
    uint64_t us = 0;
    uint32_t writes = 0;
    WlResult r = WL_OK;
    for (uint64_t at = 0; at < total && r == WL_OK; at += len) {
        uint32_t n = total - at < len ? (uint32_t)(total - at) : len;
        wr_fill(buf, at, n, pass);
        uint64_t t0 = wl_platform_fs_clock_us();
        r = wl_platform_fs_write_at(f, at, buf, n);
        us += wl_platform_fs_clock_us() - t0;
        writes++;
    }
    if (r == WL_OK) {
        uint64_t t0 = wl_platform_fs_clock_us();
        r = wl_platform_fs_flush(f);
        us += wl_platform_fs_clock_us() - t0;
    }
    wl_platform_fs_sd_counts(&c1);
    wl_platform_fs_writes(&w1);
    if (r != WL_OK) {
        WL_LOG_E("FS", "write test, %s: %s", what, wl_result_name(r));
        return r;
    }
    *rate = kib_s(total, us);
    uint32_t went = w1.calls - w0.calls;
    *straight_calls += went;
    uint32_t wn[WL_FS_CMD_CLASSES], rn = 0, rkib = c1.kib[0] - c0.kib[0];
    for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
        wn[k] = c1.n[1][k] - c0.n[1][k];
        rn += c1.n[0][k] - c0.n[0][k];
    }
    bool right = wr_check(f, buf, total, pass);
    *same = *same && right;
    WL_LOG_I("FS",
             "write test, %s: %u.%02u MB/s (%u.%u ms a write, %u of %u writes straight); the card: writes 1:%u 2-8:%u "
             "9-64:%u 65-255:%u 256+:%u sectors a command (%u KB), %u reads (%u KB); %s",
             what, (unsigned)(*rate / 1024u), (unsigned)(*rate % 1024u * 100u / 1024u),
             (unsigned)(us / writes / 1000u), (unsigned)(us / writes / 100u % 10u), (unsigned)went, (unsigned)writes,
             (unsigned)wn[0], (unsigned)wn[1], (unsigned)wn[2], (unsigned)wn[3], (unsigned)wn[4],
             (unsigned)(c1.kib[1] - c0.kib[1]), (unsigned)rn, (unsigned)rkib,
             right ? "the bytes read back right" : "THE BYTES READ BACK WRONG");
    return WL_OK;
}

// A new file of `total` bytes made in 64 KB writes from 8 bytes past an aligned buffer (a log stream's chunks),
// grown ahead or not (fs.h, "Growing files written ahead"), closed (its rate: the writes and the close), its
// line logged with the card's commands, then opened again and its bytes read back.
static WlResult wr_grow(const char *path, uint8_t *buf, uint64_t total, bool ahead, uint32_t pass, uint32_t *rate,
                        bool *same) {
    bool was = wl_platform_fs_grow_ahead();
    wl_platform_fs_grow_ahead_set(ahead);
    WlFsCmdCounts c0, c1;
    WlPlatformFsGrows g0, g1;
    wl_platform_fs_sd_counts(&c0);
    wl_platform_fs_grows(&g0);
    WlPlatformFile *f = NULL;
    uint64_t us = 0;
    WlResult r = wl_platform_fs_open(path, WL_FILE_WRITE_NEW, &f);
    if (r == WL_OK && ahead) {
        r = wl_platform_fs_expect(f, WL_FS_EXPECT_STREAM); // (a stream's way: fs.h, "Growing files written ahead")
    }
    for (uint64_t at = 0; at < total && r == WL_OK; at += WR_GROW_CHUNK) {
        uint32_t n = total - at < WR_GROW_CHUNK ? (uint32_t)(total - at) : WR_GROW_CHUNK;
        wr_fill(buf + 8u, at, n, pass);
        uint64_t t0 = wl_platform_fs_clock_us();
        r = wl_platform_fs_write(f, buf + 8u, n);
        us += wl_platform_fs_clock_us() - t0;
    }
    if (f != NULL) {
        uint64_t t0 = wl_platform_fs_clock_us();
        wl_platform_fs_close(f);
        us += wl_platform_fs_clock_us() - t0;
        f = NULL;
    }
    wl_platform_fs_grow_ahead_set(was);
    wl_platform_fs_sd_counts(&c1);
    wl_platform_fs_grows(&g1);
    if (r != WL_OK) {
        WL_LOG_E("FS", "write test, a new file %s: %s", ahead ? "grown ahead" : "through libfat", wl_result_name(r));
        return r;
    }
    *rate = kib_s(total, us);
    WlPlatformStat st;
    bool right = wl_platform_fs_stat(path, &st) == WL_OK && st.size == total &&
                 wl_platform_fs_open(path, WL_FILE_READ, &f) == WL_OK && wr_check(f, buf, total, pass);
    wl_platform_fs_close(f);
    *same = *same && right;
    uint32_t wn[WL_FS_CMD_CLASSES];
    for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
        wn[k] = c1.n[1][k] - c0.n[1][k];
    }
    WL_LOG_I("FS",
             "write test, a new file in 64 KB writes %s: %u.%02u MB/s, %u steps; the card: writes 1:%u 2-8:%u 9-64:%u "
             "65-255:%u 256+:%u sectors a command (%u KB); %s",
             ahead ? "grown ahead" : "through libfat (sdgrowold)", (unsigned)(*rate / 1024u),
             (unsigned)(*rate % 1024u * 100u / 1024u), (unsigned)(g1.steps - g0.steps), (unsigned)wn[0],
             (unsigned)wn[1], (unsigned)wn[2], (unsigned)wn[3], (unsigned)wn[4], (unsigned)(c1.kib[1] - c0.kib[1]),
             right ? "the bytes read back right" : "THE BYTES READ BACK WRONG");
    return WL_OK;
}

WlResult wl_fs_write_speed(const char *path, uint32_t mb, WlFsWriteSpeed *out) {
    if (path == NULL || out == NULL || mb == 0u || mb > 1024u) {
        return WL_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    out->same = true;
    uint64_t total = (uint64_t)mb << 20;
    uint32_t big = k_write_sizes[WL_FS_WRITE_SIZES - 1u];
    uint8_t *buf = aligned_alloc(32, big);
    if (buf == NULL) {
        return WL_ERR_NOMEM;
    }
    WlPlatformFile *f = NULL;
    wl_platform_fs_remove(path); // (a file left by a test cut short; read and written: its bytes are checked)
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ_WRITE, &f);
    if (r != WL_OK) {
        free(buf);
        WL_LOG_E("FS", "write test: %s: %s", path, wl_result_name(r));
        return r;
    }
    bool was = wl_platform_fs_straight_write();
    WL_LOG_I("FS", "write test of %s: %u MB, made through libfat, then written over in place", path, (unsigned)mb);
    uint32_t pass = 0;
    char grown[WL_FS_PATH_MAX];
    int gn = snprintf(grown, sizeof grown, "%s.new", path);
    for (uint32_t way = 0; way < 2u && r == WL_OK && gn > 0 && (size_t)gn < sizeof grown; way++) {
        r = wr_grow(grown, buf, total, way == 1u, pass++, &out->grown_kib_s[way], &out->same);
        wl_platform_fs_remove(grown);
    }
    r = wr_pass(f, "the file made in 256 KB writes through libfat (it grows)", buf, total, WR_MAKE_CHUNK, false, pass++,
                &out->made_kib_s, &out->straight_calls, &out->same);
    for (uint32_t k = 0; k < WL_FS_WRITE_SIZES && r == WL_OK; k++) {
        for (uint32_t way = 0; way < 2u && r == WL_OK; way++) {
            char what[64];
            snprintf(what, sizeof what, "%u KB writes %s", (unsigned)(k_write_sizes[k] >> 10),
                     way == 0u ? "through libfat" : "straight to the card");
            r = wr_pass(f, what, buf, total, k_write_sizes[k], way == 1u, pass++, &out->kib_s[k][way],
                        &out->straight_calls, &out->same);
        }
    }
    wl_platform_fs_straight_write_set(was);
    wl_platform_fs_close(f);
    wl_platform_fs_remove(path);
    free(buf);
    if (r == WL_OK) {
        WL_LOG_I("FS", "write test: %s; %u writes went straight to the card",
                 out->same ? "every pass read back right" : "A PASS READ BACK WRONG", (unsigned)out->straight_calls);
    }
    return r;
}
