// SPDX-License-Identifier: MIT
// The file suite: SD (and USB when present) mount, path and error rules,
// create/write/read-back/rename/remove, async reads through the IO thread, queue limits, and the
// read-speed measurement. Platform-independent: test_platform_fs.c runs it against the host stub
// (sd:/ mapped to a temp directory); an on-console runner can run the same file. USB absent
// (Dolphin) is reported, never a failure. Speed lines (`INFO fs_speed ...`) are what to read on
// hardware; an extra file at <dev>:/wltest/speed.bin (any size, put there by hand) is measured too.
#include <stdio.h>
#include <string.h>

#include "wl/platform/fs.h"
#include "wl/platform/mem.h"
#include "wl/platform/platform.h"
#include "tests/platform/check.h"

#define DIR_NAME "wltest"
#define BIG_BYTES (4u * 1024u * 1024u)
#define WRITE_CHUNK (32u * 1024u)
#define SCRATCH (64u * 1024u)
#define VERIFY_CHUNK (128u * 1024u)

static const char *dev_prefix(WlDevice d) {
    return d == WL_DEVICE_SD ? "sd:/" : "usb:/";
}

static uint8_t pat(uint32_t i) {
    return (uint8_t)((i * 2654435761u) >> 24);
}

static void fill(uint8_t *p, uint32_t first, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        p[i] = pat(first + i);
    }
}

static bool matches(const uint8_t *p, uint32_t first, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] != pat(first + i)) {
            return false;
        }
    }
    return true;
}

static void sleep_poll(void) {
    wl_platform_thread_sleep_ms(1);
}

// Polls until `want` completions arrived (1 minute cap); fills `out` in completion order.
static uint32_t collect(WlFsDone *out, uint32_t want) {
    uint32_t got = 0;
    for (uint32_t spins = 0; got < want && spins < 60000u; spins++) {
        if (wl_fs_poll(&out[got])) {
            got++;
        } else {
            sleep_poll();
        }
    }
    return got;
}

static void check_paths(void) {
    WlPlatformFile *f = NULL;
    wlt_check("fs_open_no_prefix", wl_platform_fs_open("nodevice.bin", WL_FILE_READ, &f) == WL_ERR_ARG,
              "path without sd:/ or usb:/ refused");
    wlt_check("fs_open_null", wl_platform_fs_open(NULL, WL_FILE_READ, &f) == WL_ERR_ARG, "NULL path");
    char longp[WL_FS_PATH_MAX + 32];
    memset(longp, 'a', sizeof longp);
    memcpy(longp, "sd:/", 4);
    longp[sizeof longp - 1] = '\0';
    wlt_check("fs_open_too_long", wl_platform_fs_open(longp, WL_FILE_READ, &f) == WL_ERR_ARG,
              "over-long path refused");
    wlt_check("fs_open_missing",
              wl_platform_fs_open("sd:/" DIR_NAME "/does_not_exist.bin", WL_FILE_READ, &f) ==
                  WL_ERR_NOT_FOUND,
              "missing file is WL_ERR_NOT_FOUND");
    wlt_check("fs_open_missing_dir",
              wl_platform_fs_open("sd:/no_such_dir_wl/x.bin", WL_FILE_READ, &f) == WL_ERR_NOT_FOUND,
              "missing directory is WL_ERR_NOT_FOUND");
    wlt_check("fs_remove_missing",
              wl_platform_fs_remove("sd:/" DIR_NAME "/does_not_exist.bin") == WL_ERR_NOT_FOUND,
              "remove of a missing file");
    uint64_t sz;
    wlt_check("fs_size_missing",
              wl_fs_file_size("sd:/" DIR_NAME "/does_not_exist.bin", &sz) == WL_ERR_NOT_FOUND,
              "wl_fs_file_size of a missing file");
    WlDevice d;
    wlt_check("fs_path_device", wl_fs_path_device("usb:/a", &d) && d == WL_DEVICE_USB &&
                                    wl_fs_path_device("sd:/a", &d) && d == WL_DEVICE_SD &&
                                    !wl_fs_path_device("a:/a", &d) && !wl_fs_path_device(NULL, &d),
              "prefix parsing");
}

static void check_basic(void) {
    wlt_check("fs_mkdir", wl_platform_fs_mkdir("sd:/" DIR_NAME) == WL_OK, "create or reuse sd:/wltest");
    wlt_check("fs_mkdir_again", wl_platform_fs_mkdir("sd:/" DIR_NAME) == WL_OK,
              "existing directory is WL_OK");
    wlt_check("fs_mkdir_sub", wl_platform_fs_mkdir("sd:/" DIR_NAME "/fs") == WL_OK, "subdirectory");

    enum { N = 100003 }; // not a multiple of any sector size
    static uint8_t buf[N];
    fill(buf, 0, N);
    const char *p = "sd:/" DIR_NAME "/fs/a.tmp";
    WlPlatformFile *f = NULL;
    WlResult r = wl_platform_fs_open(p, WL_FILE_WRITE_NEW, &f);
    wlt_check("fs_create", r == WL_OK && f != NULL, "open for writing");
    if (f == NULL) {
        return;
    }
    bool wok = wl_platform_fs_write(f, buf, 1000) == WL_OK && wl_platform_fs_write(f, buf + 1000, N - 1000) == WL_OK;
    wlt_check("fs_write", wok, "two writes");
    wlt_check("fs_write_size", wl_platform_fs_size(f) == N, "size tracks writes");
    wlt_check("fs_flush", wl_platform_fs_flush(f) == WL_OK, "flush");
    wl_platform_fs_close(f);

    f = NULL;
    r = wl_platform_fs_open(p, WL_FILE_READ, &f);
    wlt_check("fs_reopen", r == WL_OK && f != NULL && wl_platform_fs_size(f) == N, "size after reopen");
    if (f == NULL) {
        return;
    }
    static uint8_t rd[N];
    memset(rd, 0xEE, sizeof rd);
    wlt_check("fs_read_all", wl_platform_fs_read_at(f, 0, rd, N) == WL_OK && memcmp(rd, buf, N) == 0,
              "whole file");
    memset(rd, 0xEE, 4096);
    wlt_check("fs_read_unaligned",
              wl_platform_fs_read_at(f, 12345, rd, 777) == WL_OK && matches(rd, 12345, 777),
              "unaligned offset and length");
    wlt_check("fs_read_tail", wl_platform_fs_read_at(f, N - 5, rd, 5) == WL_OK && matches(rd, N - 5, 5),
              "last bytes");
    wlt_check("fs_read_past_end", wl_platform_fs_read_at(f, N - 5, rd, 6) == WL_ERR_RANGE,
              "read crossing the end is WL_ERR_RANGE");
    wlt_check("fs_read_zero", wl_platform_fs_read_at(f, 0, rd, 0) == WL_OK, "zero-byte read");
    wlt_check("fs_read_back_forth",
              wl_platform_fs_read_at(f, 50000, rd, 100) == WL_OK && matches(rd, 50000, 100) &&
                  wl_platform_fs_read_at(f, 10, rd, 100) == WL_OK && matches(rd, 10, 100),
              "random access, both directions");
    wl_platform_fs_close(f);

    // Rename replaces an existing target.
    const char *q = "sd:/" DIR_NAME "/fs/b.tmp";
    WlPlatformFile *g = NULL;
    if (wl_platform_fs_open(q, WL_FILE_WRITE_NEW, &g) == WL_OK) {
        wl_platform_fs_write(g, "old", 3);
        wl_platform_fs_close(g);
    }
    wlt_check("fs_rename_replace", wl_platform_fs_rename(p, q) == WL_OK, "rename over an existing file");
    uint64_t sz = 0;
    wlt_check("fs_rename_result", wl_fs_file_size(q, &sz) == WL_OK && sz == N &&
                                      wl_fs_file_size(p, &sz) == WL_ERR_NOT_FOUND,
              "target has the new content, source is gone");
    wlt_check("fs_rename_missing", wl_platform_fs_rename(p, q) == WL_ERR_NOT_FOUND, "missing source");

    // READ_WRITE keeps the contents and allows read-after-write.
    f = NULL;
    r = wl_platform_fs_open(q, WL_FILE_READ_WRITE, &f);
    wlt_check("fs_read_write_open", r == WL_OK && f != NULL && wl_platform_fs_size(f) == N, "keeps contents");
    if (f != NULL) {
        wl_platform_fs_close(f);
    }
    wlt_check("fs_remove", wl_platform_fs_remove(q) == WL_OK && wl_fs_file_size(q, &sz) == WL_ERR_NOT_FOUND,
              "remove");

    // The handle pool: exhaustion is WL_ERR_LIMIT, and closing frees a slot.
    WlPlatformFile *h[WL_FS_MAX_FILES + 1];
    uint32_t opened = 0;
    WlResult last = WL_OK;
    for (uint32_t i = 0; i < WL_FS_MAX_FILES + 1u; i++) {
        last = wl_platform_fs_open("sd:/" DIR_NAME "/fs/pool.tmp", WL_FILE_READ_WRITE, &h[i]);
        if (last != WL_OK) {
            break;
        }
        opened++;
    }
    wlt_check("fs_pool_limit", opened == WL_FS_MAX_FILES && last == WL_ERR_LIMIT, "handle pool is fixed");
    for (uint32_t i = 0; i < opened; i++) {
        wl_platform_fs_close(h[i]);
    }
    wlt_check("fs_pool_reuse", wl_platform_fs_open("sd:/" DIR_NAME "/fs/pool.tmp", WL_FILE_READ, &h[0]) == WL_OK,
              "slot free again");
    wl_platform_fs_close(h[0]);
    wl_platform_fs_remove("sd:/" DIR_NAME "/fs/pool.tmp");
}

// The tests' fault hook (fs.h): fails the next `left` reads or writes of files whose path holds "faulty".
typedef struct {
    uint32_t left;
    bool write;
    uint32_t hits;
} Fault;

static bool fault_fn(void *user, const char *path, bool write) {
    Fault *ft = user;
    if (ft->left == 0u || write != ft->write || strstr(path, "faulty") == NULL) {
        return false;
    }
    ft->left--;
    ft->hits++;
    return true;
}

// A read or write that fails with an I/O error is made again on the file reopened (FatFs keeps a disk error on
// the open file until then): once, never truncating it; "sdretryold" fails at once, as before.
static void check_reopen(void) {
    const char *p = "sd:/" DIR_NAME "/fs/faulty.bin";
    enum { N = 3000 };
    static uint8_t buf[2 * N], rd[2 * N];
    fill(buf, 0, 2 * N);
    Fault ft = {0};
    uint32_t re0, fail0, re1, fail1;
    wl_platform_fs_reopens(&re0, &fail0);
    WlPlatformFile *f = NULL;
    bool ok = wl_platform_fs_open(p, WL_FILE_WRITE_NEW, &f) == WL_OK && wl_platform_fs_write(f, buf, N) == WL_OK;
    wl_platform_fs_fault_set(fault_fn, &ft);
    ft = (Fault){.left = 1, .write = true};
    ok = ok && wl_platform_fs_write(f, buf + N, N) == WL_OK; // fails once: reopened, written again
    wl_platform_fs_reopens(&re1, &fail1);
    wlt_check("fs_reopen_write", ok && ft.hits == 1u && re1 == re0 + 1u && fail1 == fail0 && wl_platform_fs_size(f) == 2u * N,
              "a write that failed once is written again on the file reopened");
    ft = (Fault){.left = 1, .write = true};
    ok = wl_platform_fs_write_at(f, 100, buf + 100, 200) == WL_OK; // in place
    wlt_check("fs_reopen_write_at", ok && ft.hits == 1u, "a write at an offset that failed once");
    wlt_check("fs_reopen_flush", wl_platform_fs_flush(f) == WL_OK, "flush after a reopen");
    wl_platform_fs_close(f);
    f = NULL;
    ok = wl_platform_fs_open(p, WL_FILE_READ, &f) == WL_OK && wl_platform_fs_size(f) == 2u * N;
    ft = (Fault){.left = 1, .write = false};
    ok = ok && wl_platform_fs_read_at(f, 0, rd, 2 * N) == WL_OK && memcmp(rd, buf, 2 * N) == 0;
    wlt_check("fs_reopen_bytes", ok && ft.hits == 1u,
              "the file whole and nothing truncated (WRITE_NEW reopened without truncating), a read that failed once");
    uint32_t got = 0;
    ft = (Fault){.left = 1, .write = false};
    ok = wl_platform_fs_read_some_at(f, N, rd, 2 * N, &got) == WL_OK && got == N && matches(rd, N, N);
    wlt_check("fs_reopen_read_some", ok && ft.hits == 1u, "a short read that failed once");
    ft = (Fault){.left = 2, .write = false}; // fails again on the reopened file: an error
    wlt_check("fs_reopen_twice", wl_platform_fs_read_at(f, 0, rd, 512) == WL_ERR_IO && ft.hits == 2u,
              "a read that fails twice fails (one reopen)");
    wlt_check("fs_reopen_after", wl_platform_fs_read_at(f, 0, rd, 512) == WL_OK && matches(rd, 0, 512),
              "the handle works once the device does");
    wl_platform_fs_retry_set(false);
    wl_platform_fs_reopens(&re0, NULL);
    ft = (Fault){.left = 1, .write = false};
    WlResult r = wl_platform_fs_read_at(f, 0, rd, 512);
    wl_platform_fs_reopens(&re1, NULL);
    wlt_check("fs_reopen_off", r == WL_ERR_IO && re1 == re0, "sdretryold: the error returned, no reopen");
    wl_platform_fs_retry_set(true);
    wl_platform_fs_fault_set(NULL, NULL);
    wl_platform_fs_close(f);
    wl_platform_fs_remove(p);
}

static void check_async(void) {
    enum { N = 70001 };
    static uint8_t src[N];
    fill(src, 7, N);
    const char *p = "sd:/" DIR_NAME "/fs/async.tmp";
    WlPlatformFile *f = NULL;
    bool made = wl_platform_fs_open(p, WL_FILE_WRITE_NEW, &f) == WL_OK && f != NULL &&
                wl_platform_fs_write(f, src, N) == WL_OK;
    if (f != NULL) {
        wl_platform_fs_close(f);
    }
    wlt_check("fs_async_fixture", made, "test file written");
    if (!made) {
        return;
    }

    wlt_check("fs_async_not_started", wl_fs_read_async(p, 0, src, 1, NULL, NULL) == WL_ERR_STATE,
              "needs the IO thread");
    wlt_check("fs_start", wl_fs_start() == WL_OK && wl_fs_running(), "IO thread started");

    static uint8_t a[4096];
    static uint8_t b[N];
    static uint8_t c[512];
    int tag_a = 1, tag_b = 2, tag_c = 3, tag_m = 4;
    uint32_t ida = 0, idb = 0, idc = 0, idm = 0;
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    WlResult ra = wl_fs_read_async(p, 1000, a, sizeof a, &tag_a, &ida);
    WlResult rb = wl_fs_read_async(p, 0, b, N, &tag_b, &idb);
    WlResult rc = wl_fs_read_async(p, 3, c, sizeof c, &tag_c, &idc); // fine
    WlResult rm = wl_fs_read_async("sd:/" DIR_NAME "/fs/missing.tmp", 0, c, 16, &tag_m, &idm);
    wlt_check("fs_async_submit", ra == WL_OK && rb == WL_OK && rc == WL_OK && rm == WL_OK &&
                                     ida != 0 && idb == ida + 1u && idc == idb + 1u,
              "four jobs queued with increasing ids");
    wlt_check("fs_async_bad_args",
              wl_fs_read_async(NULL, 0, a, 4, NULL, NULL) == WL_ERR_ARG &&
                  wl_fs_read_async("bad.bin", 0, a, 4, NULL, NULL) == WL_ERR_ARG &&
                  wl_fs_read_async(p, 0, NULL, 4, NULL, NULL) == WL_ERR_ARG,
              "NULL path, no device prefix, NULL buffer");

    WlFsDone d[4];
    uint32_t got = collect(d, 4);
    wlt_check("fs_async_complete", got == 4, "all four completions arrived");
    if (got == 4) {
        wlt_check("fs_async_order", d[0].id == ida && d[1].id == idb && d[2].id == idc && d[3].id == idm,
                  "completions in submission order");
        wlt_check("fs_async_user", d[0].user == &tag_a && d[1].user == &tag_b && d[3].user == &tag_m,
                  "user pointers come back");
        wlt_check("fs_async_data_a", d[0].result == WL_OK && d[0].bytes == sizeof a && matches(a, 7 + 1000, sizeof a),
                  "offset read");
        wlt_check("fs_async_data_b", d[1].result == WL_OK && d[1].bytes == N && memcmp(b, src, N) == 0,
                  "whole-file read");
        wlt_check("fs_async_data_c", d[2].result == WL_OK && matches(c, 7 + 3, sizeof c), "unaligned offset");
        wlt_check("fs_async_missing", d[3].result == WL_ERR_NOT_FOUND && d[3].bytes == 0,
                  "missing file errors cleanly");
    }
    WlFsDone none;
    wlt_check("fs_async_poll_empty", !wl_fs_poll(&none), "nothing left");

    // A read past the end fails whole.
    uint32_t id = 0;
    wl_fs_read_async(p, N - 10, c, 11, NULL, &id);
    wlt_check("fs_async_past_end", collect(d, 1) == 1 && d[0].result == WL_ERR_RANGE && d[0].bytes == 0,
              "range error");

    // Queue limit: WL_FS_QUEUE_DEPTH jobs fit, one more is WL_ERR_LIMIT, polling frees room.
    static uint8_t small[WL_FS_QUEUE_DEPTH][16];
    uint32_t queued = 0;
    for (uint32_t i = 0; i < WL_FS_QUEUE_DEPTH; i++) {
        if (wl_fs_read_async(p, i, small[i], 16, &small[i], NULL) == WL_OK) {
            queued++;
        }
    }
    WlResult over = wl_fs_read_async(p, 0, small[0], 16, NULL, NULL);
    wlt_check("fs_async_queue_limit", queued == WL_FS_QUEUE_DEPTH && over == WL_ERR_LIMIT,
              "bounded queue");
    static WlFsDone many[WL_FS_QUEUE_DEPTH];
    got = collect(many, WL_FS_QUEUE_DEPTH);
    bool all_ok = got == WL_FS_QUEUE_DEPTH;
    for (uint32_t i = 0; all_ok && i < got; i++) {
        uint8_t *dst = many[i].user;
        all_ok = many[i].result == WL_OK && matches(dst, 7 + i, 16);
    }
    wlt_check("fs_async_queue_drain", all_ok, "every queued read completed with the right data");
    wlt_check("fs_async_after_drain", wl_fs_read_async(p, 0, small[0], 16, NULL, NULL) == WL_OK &&
                                          collect(d, 1) == 1,
              "usable again after polling");

    // The IO thread must not stop the caller: submit does not wait for the device.
    WlFsStats st;
    wl_fs_stats(&st);
    wlt_check("fs_stats", st.reads >= 70 && st.errors >= 2 && st.bytes > 0, "counters moved");
    wl_fs_stop();
    wlt_check("fs_stop", !wl_fs_running(), "IO thread stopped");
    wl_platform_fs_remove(p);
}

// Writes BIG_BYTES, then measures the read speed three ways (sync, async, async with a different
// chunk size) and verifies the data.
static void check_speed(WlDevice dev) {
    const char *name = dev == WL_DEVICE_SD ? "sd" : "usb";
    char path[64];
    char label[48];
    snprintf(path, sizeof path, "%s" DIR_NAME "/speed_tmp.bin", dev_prefix(dev));
    snprintf(label, sizeof label, "fs_%s_", name);
    char nm[64];

    char dir[48];
    snprintf(dir, sizeof dir, "%s" DIR_NAME, dev_prefix(dev));
    wl_platform_fs_mkdir(dir);

    uint8_t *scratch = WL_MEM_ALLOC_GPU(WL_TAG_IO, SCRATCH);
    uint8_t *vbuf = WL_MEM_ALLOC_GPU(WL_TAG_IO, VERIFY_CHUNK);
    snprintf(nm, sizeof nm, "%smem", label);
    wlt_check(nm, scratch != NULL && vbuf != NULL, "IO buffers allocated");
    if (scratch == NULL || vbuf == NULL) {
        wl_mem_free(scratch);
        wl_mem_free(vbuf);
        return;
    }

    WlPlatformFile *f = NULL;
    uint64_t t0 = wl_platform_fs_clock_us();
    bool wrote = wl_platform_fs_open(path, WL_FILE_WRITE_NEW, &f) == WL_OK && f != NULL;
    for (uint32_t off = 0; wrote && off < BIG_BYTES; off += WRITE_CHUNK) {
        fill(scratch, off, WRITE_CHUNK);
        wrote = wl_platform_fs_write(f, scratch, WRITE_CHUNK) == WL_OK;
    }
    if (f != NULL) {
        wrote = wrote && wl_platform_fs_flush(f) == WL_OK;
        wl_platform_fs_close(f);
    }
    uint64_t wus = wl_platform_fs_clock_us() - t0;
    snprintf(nm, sizeof nm, "%swrite_big", label);
    wlt_check(nm, wrote, "4 MiB written");
    if (!wrote) {
        goto out;
    }
    wlt_report("INFO fs_speed %s write %u KiB/s (%u bytes in %u ms)", name,
               (unsigned)(((uint64_t)BIG_BYTES * 1000000ull) / ((wus ? wus : 1u) * 1024ull)),
               (unsigned)BIG_BYTES, (unsigned)(wus / 1000u));

    WlFsSpeed s;
    WlResult r = wl_fs_measure_read(path, scratch, SCRATCH, 0, &s);
    snprintf(nm, sizeof nm, "%smeasure_sync", label);
    wlt_check(nm, r == WL_OK && s.bytes == BIG_BYTES && s.kib_per_s > 0 && s.device == dev,
              "sync measurement covers the whole file");
    wlt_report("INFO fs_speed %s read_sync %u KiB/s (%u bytes in %u ms, %u byte chunks)", name,
               (unsigned)s.kib_per_s, (unsigned)s.bytes, (unsigned)(s.elapsed_us / 1000u),
               (unsigned)s.chunk);
    WlFsSpeed last;
    snprintf(nm, sizeof nm, "%slast_speed", label);
    wlt_check(nm, wl_fs_last_speed(dev, &last) && last.kib_per_s == s.kib_per_s && last.bytes == s.bytes,
              "last speed exposed for the overlay");

    // Through the IO thread: a measurement plus a verifying read run while this thread polls.
    snprintf(nm, sizeof nm, "%sstart", label);
    wlt_check(nm, wl_fs_start() == WL_OK, "IO thread started");
    uint32_t idm = 0;
    WlResult rm = wl_fs_measure_async(path, scratch, SCRATCH, 1024u * 1024u, NULL, &idm);
    WlFsDone d;
    uint32_t polls = 0;
    bool done = false;
    for (uint32_t spins = 0; !done && spins < 120000u; spins++) {
        done = wl_fs_poll(&d);
        if (!done) {
            polls++; // the main thread stays free while the card works
            sleep_poll();
        }
    }
    snprintf(nm, sizeof nm, "%smeasure_async", label);
    wlt_check(nm, rm == WL_OK && done && d.id == idm && d.result == WL_OK && d.bytes == 1024u * 1024u &&
                      d.op == WL_FS_OP_MEASURE,
              "async measurement of the first MiB");
    if (done) {
        WlFsSpeed a;
        if (wl_fs_last_speed(dev, &a)) {
            wlt_report("INFO fs_speed %s read_async %u KiB/s (%u bytes in %u ms, main polled %u times)",
                       name, (unsigned)a.kib_per_s, (unsigned)a.bytes, (unsigned)(a.elapsed_us / 1000u),
                       (unsigned)polls);
        }
    }

    bool verified = true;
    uint32_t nreads = 0;
    for (uint32_t off = 0; verified && off < BIG_BYTES; off += VERIFY_CHUNK) {
        uint32_t id2 = 0;
        verified = wl_fs_read_async(path, off, vbuf, VERIFY_CHUNK, NULL, &id2) == WL_OK &&
                   collect(&d, 1) == 1 && d.result == WL_OK && d.id == id2 &&
                   matches(vbuf, off, VERIFY_CHUNK);
        nreads++;
    }
    snprintf(nm, sizeof nm, "%sverify_big", label);
    wlt_check(nm, verified && nreads == BIG_BYTES / VERIFY_CHUNK, "4 MiB read back through the IO thread, byte-exact");
    wl_fs_stop();

    // The hand-placed file, when there is one.
    char hand[64];
    snprintf(hand, sizeof hand, "%s" DIR_NAME "/speed.bin", dev_prefix(dev));
    WlFsSpeed hs;
    if (wl_fs_measure_read(hand, scratch, SCRATCH, 16u * 1024u * 1024u, &hs) == WL_OK) {
        wlt_report("INFO fs_speed %s speed.bin %u KiB/s (%u bytes in %u ms)", name,
                   (unsigned)hs.kib_per_s, (unsigned)hs.bytes, (unsigned)(hs.elapsed_us / 1000u));
    }
out:
    wl_platform_fs_remove(path);
    wl_mem_free(scratch);
    wl_mem_free(vbuf);
}

// Writes at offsets (with a gap), short reads at the end, truncation both ways, stat and fstat,
// directory listing and rmdir.
static void check_offsets(void) {
    const char *dir = "sd:/" DIR_NAME "/off";
    const char *p = "sd:/" DIR_NAME "/off/b.tmp";
    wl_platform_fs_mkdir(dir);
    wl_platform_fs_remove(p); // a run cut short may have left it
    WlPlatformFile *f = NULL;
    if (wl_platform_fs_open(p, WL_FILE_READ_WRITE, &f) != WL_OK) {
        wlt_check("fs_off_open", false, "create");
        return;
    }
    static uint8_t a[3000], b[3000];
    fill(a, 0, sizeof a);
    bool ok = wl_platform_fs_write_at(f, 5000, a, 1000) == WL_OK; // a gap of 5000 bytes first
    ok &= wl_platform_fs_write_at(f, 100, a + 100, 200) == WL_OK;  // into the gap
    ok &= wl_platform_fs_size(f) == 6000;
    wlt_check("fs_write_at", ok, "writes at offsets grow the file to the last byte written");
    uint32_t got = 0;
    memset(b, 0xEE, sizeof b);
    ok = wl_platform_fs_read_some_at(f, 4900, b, 3000, &got) == WL_OK && got == 1100;
    bool zeros = true;
    for (uint32_t i = 0; i < 100; i++) {
        zeros &= b[i] == 0;
    }
    ok &= zeros && memcmp(b + 100, a, 1000) == 0;
    wlt_check("fs_read_some_at", ok, "short read at the end; the gap reads as zeros");
    ok = wl_platform_fs_read_some_at(f, 6000, b, 10, &got) == WL_OK && got == 0;
    ok &= wl_platform_fs_read_some_at(f, 100, b, 200, &got) == WL_OK && got == 200 && memcmp(b, a + 100, 200) == 0;
    wlt_check("fs_read_some_edges", ok, "past the end reads 0 bytes; inside reads all");
    ok = wl_platform_fs_truncate(f, 300) == WL_OK && wl_platform_fs_size(f) == 300;
    ok &= wl_platform_fs_truncate(f, 8192) == WL_OK && wl_platform_fs_size(f) == 8192;
    ok &= wl_platform_fs_read_some_at(f, 250, b, 100, &got) == WL_OK && got == 100 && memcmp(b, a + 250, 50) == 0;
    zeros = true;
    for (uint32_t i = 50; i < 100; i++) {
        zeros &= b[i] == 0;
    }
    wlt_check("fs_truncate", ok && zeros, "cut, then grown with zeros");
    WlPlatformStat st;
    ok = wl_platform_fs_fstat(f, &st) == WL_OK && st.size == 8192 && !st.is_dir;
    wlt_check("fs_fstat", ok, "size of an open file");
    wl_platform_fs_close(f);

    ok = wl_platform_fs_stat(p, &st) == WL_OK && st.size == 8192 && !st.is_dir;
    wlt_check("fs_stat_file", ok, "a file's size");
    ok = wl_platform_fs_stat(dir, &st) == WL_OK && st.is_dir;
    wlt_check("fs_stat_dir", ok, "a directory");
    wlt_check("fs_stat_missing", wl_platform_fs_stat("sd:/" DIR_NAME "/off/none", &st) == WL_ERR_NOT_FOUND,
              "a missing path");

    wl_platform_fs_mkdir("sd:/" DIR_NAME "/off/sub");
    WlPlatformDir *d = NULL;
    ok = wl_platform_fs_dir_open(dir, &d) == WL_OK;
    bool saw_file = false, saw_sub = false;
    uint32_t entries = 0;
    char name[64];
    while (ok && wl_platform_fs_dir_next(d, name, sizeof name, &st) == WL_OK) {
        entries++;
        saw_file |= strcmp(name, "b.tmp") == 0 && !st.is_dir && st.size == 8192;
        saw_sub |= strcmp(name, "sub") == 0 && st.is_dir;
    }
    if (ok) {
        wl_platform_fs_dir_rewind(d);
        uint32_t again = 0;
        while (wl_platform_fs_dir_next(d, name, sizeof name, NULL) == WL_OK) {
            again++;
        }
        ok &= again == entries;
        wl_platform_fs_dir_close(d);
    }
    wlt_check("fs_dir_list", ok && entries == 2 && saw_file && saw_sub, "two entries with their kinds, and a rewind");
    wlt_check("fs_rmdir_full", wl_platform_fs_rmdir(dir) == WL_ERR_DENIED, "a directory with entries stays");
    ok = wl_platform_fs_rmdir("sd:/" DIR_NAME "/off/sub") == WL_OK && wl_platform_fs_remove(p) == WL_OK &&
         wl_platform_fs_rmdir(dir) == WL_OK && !wl_platform_fs_exists(dir);
    wlt_check("fs_rmdir", ok, "empty directories are removed");
}

// The reads straight from the card (platform.h, wl_platform_fs_fast_set) give libfat's bytes: at every
// alignment of offset, length and buffer, from a handle that writes the file (a part sector it wrote
// included), from one while another writes it, and after that one closed; the speed comparison too.
// (The host reads through the C library both ways; the Wii's straight reads are counted.)
static void check_fast(void) {
    const char *p = "sd:/" DIR_NAME "/fs/fast.bin";
    const uint32_t n = 3u * 1024u * 1024u + 1000u;
    static uint8_t buf[WRITE_CHUNK + 64u] __attribute__((aligned(32)));
    WlPlatformFile *w = NULL, *r = NULL;
    bool ok = wl_platform_fs_open(p, WL_FILE_WRITE_NEW, &w) == WL_OK;
    for (uint32_t at = 0; ok && at < n; at += WRITE_CHUNK) {
        uint32_t k = n - at < WRITE_CHUNK ? n - at : WRITE_CHUNK;
        fill(buf, at, k);
        ok = wl_platform_fs_write(w, buf, k) == WL_OK;
    }
    wl_platform_fs_close(w);
    wlt_check("fs_fast_fixture", ok, "3 MB file written");
    WlPlatformFsReads before, after;
    wl_platform_fs_reads(&before);
    bool same = ok && wl_platform_fs_open(p, WL_FILE_READ, &r) == WL_OK;
    uint32_t seed = 99;
    for (int i = 0; same && i < 120; i++) {
        seed = seed * 1103515245u + 12345u;
        uint32_t at = (seed >> 4) % n, len = (seed >> 7) % WRITE_CHUNK + 1u, shift = (seed >> 11) % 32u;
        if (i % 3 == 0) {
            at &= ~511u;
            shift = at & 31u; // (as the kernel gives it)
        }
        len = at + len > n ? n - at : len;
        wl_platform_fs_fast_set(i % 2 == 0);
        memset(buf, 0xEE, sizeof buf);
        same = wl_platform_fs_read_at(r, at, buf + shift, len) == WL_OK && matches(buf + shift, at, len) &&
               buf[shift + len] == 0xEE && (shift == 0u || buf[shift - 1u] == 0xEE);
    }
    wl_platform_fs_fast_set(true);
    wl_platform_fs_reads(&after);
    wlt_check("fs_fast_reads", same, "reads at every alignment, both ways, give the file's bytes");
    wlt_report("INFO fs_fast %u of %u reads straight from the card, %u transfers",
               (unsigned)(after.fast_calls - before.fast_calls), (unsigned)(after.calls - before.calls),
               (unsigned)(after.transfers - before.transfers));
    // a handle that writes it: a part sector in the middle, read back through it, then through the
    // reader while the writer is open, and after it closed
    static const uint8_t mark[7] = {1, 2, 3, 4, 5, 6, 7};
    bool wrote = wl_platform_fs_open(p, WL_FILE_READ_WRITE, &w) == WL_OK &&
                 wl_platform_fs_write_at(w, 1000003u, mark, sizeof mark) == WL_OK &&
                 wl_platform_fs_read_at(w, 1000000u - 300u, buf, 8192u) == WL_OK &&
                 memcmp(buf + 303, mark, sizeof mark) == 0 && matches(buf, 1000000u - 300u, 303u);
    wlt_check("fs_fast_own_write", wrote, "a handle reads back the part sector it wrote");
    bool other = r != NULL && wl_platform_fs_read_at(r, 1000000u - 300u, buf, 8192u) == WL_OK &&
                 memcmp(buf + 303, mark, sizeof mark) == 0;
    wlt_check("fs_fast_other_writer", other, "a reader sees what another open handle wrote");
    // the file grown by the writer, then closed: the reader's next read sees it all
    fill(buf, n, 5000u);
    bool grown = w != NULL && wl_platform_fs_write_at(w, n, buf, 5000u) == WL_OK;
    wl_platform_fs_close(w);
    wl_platform_fs_close(r);
    grown = grown && wl_platform_fs_open(p, WL_FILE_READ, &r) == WL_OK && wl_platform_fs_size(r) == n + 5000u &&
            wl_platform_fs_read_at(r, n - 100u, buf, 5100u) == WL_OK && matches(buf, n - 100u, 5100u) &&
            wl_platform_fs_read_at(r, 1000000u, buf, 4096u) == WL_OK && memcmp(buf + 3, mark, sizeof mark) == 0;
    wl_platform_fs_close(r);
    wlt_check("fs_fast_after_writer", grown, "the file as written and grown, read after the writer closed");
    WlFsSpeedCompare c;
    wlt_check("fs_fast_speed_compare", wl_fs_speed_compare(p, &c) == WL_OK && c.same,
              "the speed comparison reads the same bytes both ways");
    wlt_report("INFO fs_fast_speed seq %u/%u KiB/s, 64 KB anywhere %u/%u, 4 KB pages %u/%u (libfat/straight)",
               (unsigned)c.seq_kib_s[0], (unsigned)c.seq_kib_s[1], (unsigned)c.big_kib_s[0], (unsigned)c.big_kib_s[1],
               (unsigned)c.page_kib_s[0], (unsigned)c.page_kib_s[1]);
    wl_platform_fs_remove(p);
}

// Writes over a file in place (straight to the card on the Wii: fs.h, "Writes straight to the SD card") read back
// right through the same handle, a reader's, part sectors and whole: after a part-sector write through libfat
// (FatFs's window then holds that sector) a write over it goes through libfat, and reads back right too.
static void check_write_straight(void) {
    const char *p = "sd:/" DIR_NAME "/fs/straight.bin";
    const uint32_t n = 1024u * 1024u, big = 256u * 1024u;
    static uint8_t buf[256u * 1024u] __attribute__((aligned(32)));
    WlPlatformFile *w = NULL, *r = NULL;
    WlPlatformFsWrites w0, w1;
    wl_platform_fs_writes(&w0);
    wl_platform_fs_remove(p);
    bool ok = wl_platform_fs_open(p, WL_FILE_READ_WRITE, &w) == WL_OK;
    for (uint32_t at = 0; ok && at < n; at += big) {
        fill(buf, at, big);
        ok = wl_platform_fs_write_at(w, at, buf, big) == WL_OK; // (it grows: through libfat)
    }
    // in place, whole sectors: straight to the card (each byte now pat(at + 1))
    for (uint32_t i = 0; ok && i < big; i++) {
        buf[i] = pat(65536u + i + 1u);
    }
    ok = ok && wl_platform_fs_write_at(w, 65536u, buf, big) == WL_OK;
    uint8_t small[600] __attribute__((aligned(32)));
    bool right = ok && wl_platform_fs_read_at(w, 65536u + 7u, small, 100u) == WL_OK;
    for (uint32_t i = 0; right && i < 100u; i++) {
        right = small[i] == pat(65536u + 7u + i + 1u);
    }
    right = right && wl_platform_fs_open(p, WL_FILE_READ, &r) == WL_OK &&
            wl_platform_fs_read_at(r, 65536u - 300u, small, 600u) == WL_OK && matches(small, 65536u - 300u, 300u);
    for (uint32_t i = 300u; right && i < 600u; i++) {
        right = small[i] == pat(65536u - 300u + i + 1u);
    }
    wl_platform_fs_close(r);
    r = NULL;
    wlt_check("fs_write_in_place", right, "a write in place read back right, part sectors and whole, both handles");
    // a part-sector write (FatFs's window holds its sector), then a write over it: libfat's, read back right
    fill(small, 70000u, 10u);
    ok = right && wl_platform_fs_write_at(w, 70000u, small, 10u) == WL_OK;
    fill(buf, 0u, big);
    ok = ok && wl_platform_fs_write_at(w, 0u, buf, big) == WL_OK && wl_platform_fs_flush(w) == WL_OK;
    bool back = ok && wl_platform_fs_open(p, WL_FILE_READ, &r) == WL_OK;
    for (uint32_t at = 0; back && at < n; at += big) {
        back = wl_platform_fs_read_at(r, at, buf, big) == WL_OK;
        for (uint32_t i = 0; back && i < big; i++) {
            uint32_t o = at + i;
            back = buf[i] == (o >= 65536u + big || o < big ? pat(o) : pat(o + 1u));
        }
    }
    wl_platform_fs_close(r);
    wl_platform_fs_close(w);
    wl_platform_fs_writes(&w1);
    wlt_check("fs_write_after_part", back, "a write over a part sector libfat wrote: the whole file as written");
    wlt_report("INFO fs_write_straight %u writes straight, refused: grows %u, window %u, small %u",
               (unsigned)(w1.calls - w0.calls), (unsigned)(w1.refused[WL_FS_WRITE_GROWS] - w0.refused[WL_FS_WRITE_GROWS]),
               (unsigned)(w1.refused[WL_FS_WRITE_WINDOW] - w0.refused[WL_FS_WRITE_WINDOW]),
               (unsigned)(w1.refused[WL_FS_WRITE_SMALL] - w0.refused[WL_FS_WRITE_SMALL]));
    wl_platform_fs_remove(p);
    WlFsWriteSpeed ws;
    WlPlatformFsGrows g0, g1;
    wl_platform_fs_grows(&g0);
    wlt_check("fs_write_speed", wl_fs_write_speed("sd:/" DIR_NAME "/fs/write.bin", 2u, &ws) == WL_OK && ws.same,
              "the write test's passes read back as written");
    wl_platform_fs_grows(&g1);
    // (its new file made both ways, read back as written: fs_write_speed's `same`)
    wlt_check("fs_grow_ahead", g1.files == g0.files + 1u && g1.refused[WL_FS_GROW_FAILED] == g0.refused[WL_FS_GROW_FAILED],
              "the write test's new file grew ahead once, no straight write failed");
    wlt_report("INFO fs_write_speed new file %u/%u (libfat/grown ahead), made %u, 32 KB %u/%u, 128 KB %u/%u, 512 KB "
               "%u/%u, 2 MB %u/%u KiB/s (libfat/straight), %u straight",
               (unsigned)ws.grown_kib_s[0], (unsigned)ws.grown_kib_s[1], (unsigned)ws.made_kib_s, (unsigned)ws.kib_s[0][0], (unsigned)ws.kib_s[0][1], (unsigned)ws.kib_s[1][0],
               (unsigned)ws.kib_s[1][1], (unsigned)ws.kib_s[2][0], (unsigned)ws.kib_s[2][1], (unsigned)ws.kib_s[3][0],
               (unsigned)ws.kib_s[3][1], (unsigned)ws.straight_calls);
}

void wlt_suite_fs(void);

void wlt_suite_fs(void) {
    if (!wl_mem_ready()) {
        wlt_check("mem_init", wl_mem_init(NULL) == WL_OK, "wl_mem_init");
    }
    uint32_t ios = 0;
    WlResult ir = wl_platform_fs_ios_init(&ios);
    wlt_report("INFO fs_ios version=%u usb2=%d", (unsigned)ios, ir == WL_OK);

    wlt_check("fs_sd_mount",
              wl_platform_fs_mounted(WL_DEVICE_SD) || wl_platform_fs_mount(WL_DEVICE_SD) == WL_OK,
              "SD mounted");
    if (!wl_platform_fs_mounted(WL_DEVICE_SD)) {
        return;
    }
    wlt_check("fs_mount_idempotent", wl_platform_fs_mount(WL_DEVICE_SD) == WL_OK && wl_platform_fs_mounted(WL_DEVICE_SD),
              "second mount is a no-op");

    WlResult ur = wl_platform_fs_mount(WL_DEVICE_USB);
    bool usb = ur == WL_OK && wl_platform_fs_mounted(WL_DEVICE_USB);
    wlt_report("INFO fs_usb %s", usb ? "mounted" : "not mounted");
    wlt_check("fs_usb_clean", usb || (ur == WL_ERR_NOT_FOUND && !wl_platform_fs_mounted(WL_DEVICE_USB)),
              "USB absent is reported as not mounted, not as an error");
    if (!usb) {
        WlPlatformFile *f = NULL;
        wlt_check("fs_usb_open_unmounted",
                  wl_platform_fs_open("usb:/" DIR_NAME "/x.bin", WL_FILE_READ, &f) == WL_ERR_STATE,
                  "usb:/ paths fail with WL_ERR_STATE while unmounted");
    }

    check_paths();
    wl_platform_fs_mkdir("sd:/" DIR_NAME);
    check_basic();
    check_offsets();
    check_reopen();
    check_async();
    check_fast();
    check_write_straight();
    check_speed(WL_DEVICE_SD);
    if (usb) {
        check_speed(WL_DEVICE_USB);
    }
}
