// SPDX-License-Identifier: MIT
// The log file's ring (wl/platform/log_ring.h): lines kept whole and in order across the end of
// its storage, a line that does not fit dropped and counted (never half kept), or the oldest giving
// way to it (put_newest), whole lines taken, its move into larger storage, and the streams of
// the log's writer (wl/platform/log_writer.h; on the host its jobs run on the caller): a file
// written in chunks has every byte in order.
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/host/fs_host.h"
#include "wl/platform/log_ring.h"
#include "wl/platform/log_writer.h"
#include "wl/platform/platform.h"

TEST init_validates_arguments(void) {
    static char store[256];
    WlLogRing r;
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_init(NULL, store, 256));
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_init(&r, NULL, 256));
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_init(&r, store, 32));
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_init(&r, store, 200));
    ASSERT_EQ(WL_OK, wl_log_ring_init(&r, store, 256));
    ASSERT_EQ(0u, wl_log_ring_used(&r));
    PASS();
}

// lines put while the writer takes in pieces of odd sizes: the bytes out are the lines in order
TEST lines_in_order_across_the_end(void) {
    static char store[1024];
    static char out[16384], want[16384];
    WlLogRing r;
    ASSERT_EQ(WL_OK, wl_log_ring_init(&r, store, sizeof store));
    size_t have = 0, wanted = 0;
    for (unsigned i = 0; i < 300u; i++) {
        char line[48];
        int n = snprintf(line, sizeof line, "[I][t] line %u%.*s", i, (int)(i % 17u), "................");
        ASSERT(wl_log_ring_put(&r, line, (uint32_t)n));
        memcpy(want + wanted, line, (size_t)n);
        want[wanted + (size_t)n] = '\n';
        wanted += (size_t)n + 1u;
        if (i % 2u == 1u) {
            have += wl_log_ring_take(&r, out + have, 1u + i % 61u); // (the writer behind, in pieces)
            have += wl_log_ring_take(&r, out + have, 1u + i % 61u);
        }
    }
    have += wl_log_ring_take(&r, out + have, (uint32_t)(sizeof out - have));
    ASSERT_EQ(wanted, have);
    ASSERT_EQ(0, memcmp(want, out, have));
    ASSERT_EQ(300u, r.lines);
    ASSERT_EQ(0u, r.dropped);
    ASSERT_EQ(0u, wl_log_ring_take(&r, out, 16));
    PASS();
}

// the ring full: a line that does not fit is dropped whole and counted; the next that fits goes in
TEST a_full_ring_drops_and_counts(void) {
    static char store[64];
    char out[128];
    WlLogRing r;
    ASSERT_EQ(WL_OK, wl_log_ring_init(&r, store, sizeof store));
    ASSERT(wl_log_ring_put(&r, "0123456789012345678901234567890", 31)); // 32 bytes
    ASSERT(wl_log_ring_put(&r, "abcdefghijklmnopqrstuvwxyz", 26));      // 27: 59 used
    ASSERT(!wl_log_ring_put(&r, "12345", 5));                           // 6 more: no room
    ASSERT(!wl_log_ring_put(&r, "this line is longer than the ring itself and never fits, whatever is free", 73));
    ASSERT(wl_log_ring_put(&r, "xyz", 3)); // 4: fits (63 used)
    ASSERT_EQ(2u, r.dropped);
    ASSERT_EQ(6u + 74u, r.dropped_bytes);
    ASSERT_EQ(3u, r.lines);
    uint32_t n = wl_log_ring_take(&r, out, sizeof out);
    ASSERT_EQ(63u, n);
    ASSERT_EQ(0, memcmp(out, "0123456789012345678901234567890\nabcdefghijklmnopqrstuvwxyz\nxyz\n", 63));
    // emptied, it takes lines again, across its end
    ASSERT(wl_log_ring_put(&r, "after", 5));
    ASSERT_EQ(6u, wl_log_ring_take(&r, out, sizeof out));
    ASSERT_EQ(0, memcmp(out, "after\n", 6));
    PASS();
}

// put_newest on a full ring: the oldest whole lines give way (counted), the newest is always kept
TEST the_oldest_lines_give_way(void) {
    static char store[64];
    char out[128];
    WlLogRing r;
    ASSERT_EQ(WL_OK, wl_log_ring_init(&r, store, sizeof store));
    ASSERT(wl_log_ring_put_newest(&r, "0123456789012345678901234567890", 31)); // 32 bytes
    ASSERT(wl_log_ring_put_newest(&r, "abcdefghijklmnopqrstuvwxyz", 26));      // 27: 59 used
    ASSERT(wl_log_ring_put_newest(&r, "12345", 5));                            // the first gives way
    ASSERT_EQ(1u, r.dropped);
    ASSERT_EQ(32u, r.dropped_bytes);
    ASSERT(!wl_log_ring_put_newest(&r, "this line is longer than the ring itself and never fits, whatever is free", 73));
    ASSERT_EQ(2u, r.dropped);
    ASSERT_EQ(33u, wl_log_ring_used(&r)); // (the long line took nothing away)
    // the writer took part of a line's worth: whole lines only, the rest stays the next take's
    ASSERT_EQ(27u, wl_log_ring_take(&r, out, 30));
    ASSERT_EQ(0, memcmp(out, "abcdefghijklmnopqrstuvwxyz\n", 27));
    // across the end: the newest kept, in order, many times over the ring's size
    for (unsigned i = 0; i < 200u; i++) {
        char line[24];
        int n = snprintf(line, sizeof line, "line %u", i);
        ASSERT(wl_log_ring_put_newest(&r, line, (uint32_t)n));
    }
    uint32_t n = wl_log_ring_take(&r, out, sizeof out);
    out[n] = '\0';
    ASSERT(n >= 9u && strcmp(out + n - 9u, "line 199\n") == 0);
    unsigned first = (unsigned)strtoul(out + 5, NULL, 10), next = first;
    for (char *p = out; (p = strstr(p, "line ")) != NULL; p++) {
        ASSERT_EQ(next, (unsigned)strtoul(p + 5, NULL, 10));
        next++;
    }
    ASSERT_EQ(200u, next);
    ASSERT_EQ(2u + 1u + first, r.dropped); // "12345" and lines 0..first-1 gave way
    PASS();
}

// the ring moved into larger storage while it holds lines across its end: the same lines, in order
TEST a_move_keeps_the_lines(void) {
    static char small[64], large[256], tiny[32];
    char out[256];
    WlLogRing r;
    ASSERT_EQ(WL_OK, wl_log_ring_init(&r, small, sizeof small));
    ASSERT(wl_log_ring_put(&r, "0123456789012345678901234567890", 31));
    ASSERT_EQ(32u, wl_log_ring_take(&r, out, sizeof out));
    ASSERT(wl_log_ring_put(&r, "abcdefghijklmnopqrstuvwxyz", 26));
    ASSERT(wl_log_ring_put(&r, "0123456789012345678901234567", 28)); // across the end
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_move(&r, tiny, sizeof tiny));  // (smaller than what waits)
    ASSERT_EQ(WL_ERR_ARG, wl_log_ring_move(&r, large, 200));
    ASSERT_EQ(WL_OK, wl_log_ring_move(&r, large, sizeof large));
    ASSERT_EQ(256u, r.cap);
    ASSERT_EQ(56u, wl_log_ring_used(&r));
    ASSERT_EQ(3u, r.lines);
    ASSERT(wl_log_ring_put(&r, "after", 5));
    ASSERT_EQ(62u, wl_log_ring_take(&r, out, sizeof out));
    ASSERT_EQ(0, memcmp(out, "abcdefghijklmnopqrstuvwxyz\n0123456789012345678901234567\nafter\n", 62));
    PASS();
}

// a stream of many pieces of odd sizes, past several chunks: the file holds every byte in order
TEST a_stream_writes_every_byte(void) {
    const char *base = getenv("TMPDIR");
    char dir[256], path[300];
    snprintf(dir, sizeof dir, "%s/wllog_XXXXXX", base != NULL ? base : "/tmp");
    ASSERT(mkdtemp(dir) != NULL);
    wl_host_fs_set_root(WL_DEVICE_SD, dir);
    ASSERT_EQ(WL_OK, wl_platform_fs_mount(WL_DEVICE_SD));
    snprintf(path, sizeof path, "%s/stream.bin", dir);
    const uint32_t total = 3u * WL_LOG_STREAM_CHUNK + 12345u;
    uint8_t *data = malloc(total);
    ASSERT(data != NULL);
    for (uint32_t i = 0; i < total; i++) {
        data[i] = (uint8_t)(i * 2654435761u >> 24);
    }
    WlLogStream *s = wl_platform_log_stream_open("sd:/stream.bin");
    ASSERT(s != NULL);
    for (uint32_t at = 0, step = 1; at < total; step = step * 7u % 9973u + 1u) {
        uint32_t n = total - at < step ? total - at : step;
        ASSERT_EQ(WL_OK, wl_platform_log_stream_write(s, data + at, n));
        at += n;
    }
    wl_platform_log_stream_close(s);
    ASSERT(wl_platform_log_stream_open(NULL) == NULL);
    wl_platform_log_stream_close(NULL);
    FILE *f = fopen(path, "rb");
    ASSERT(f != NULL);
    uint8_t *back = malloc(total + 1u);
    ASSERT(back != NULL);
    size_t got = fread(back, 1, total + 1u, f);
    fclose(f);
    ASSERT_EQ((size_t)total, got);
    ASSERT_EQ(0, memcmp(data, back, total));
    free(back);
    free(data);
    remove(path);
    remove(dir);
    PASS();
}

static int g_job_runs;
static void count_job(void *user) {
    g_job_runs += *(int *)user;
}

TEST a_job_runs(void) {
    int two = 2;
    wl_platform_log_job(count_job, &two);
    wl_platform_log_job(NULL, NULL); // (nothing)
    ASSERT_EQ(2, g_job_runs);
    ASSERT(!wl_platform_log_writer_active()); // (the host has no writer)
    PASS();
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_TEST(init_validates_arguments);
    RUN_TEST(lines_in_order_across_the_end);
    RUN_TEST(a_full_ring_drops_and_counts);
    RUN_TEST(the_oldest_lines_give_way);
    RUN_TEST(a_move_keeps_the_lines);
    RUN_TEST(a_stream_writes_every_byte);
    RUN_TEST(a_job_runs);
    GREATEST_MAIN_END();
}
