// SPDX-License-Identifier: MIT
// The log's writer engine (wl/platform/log_writer.h) on a slow fake card: a writer thread empties
// the file's ring and runs the jobs, while one thread logs at a busy run's rate and another streams
// a large file (the press captures of card 30: 1 GB through the writer, 17109 lines dropped).
// Lossless: every line reaches the file, in order, and the count reads "0 dropped"; the stream's
// bytes arrive whole and in order; it held at most WL_LOG_STREAM_CHUNKS chunks and its producer
// waited at that cap. A run of identical lines is counted, not written each time. A card that
// stalls inside one job (card 31: 58 s in one dump, 686 lines dropped, the script's last among
// them) while 10000 lines are logged: the ring of WL_LOG_RING_BYTES_OLD holds them all, and a ring
// too small for them keeps the newest and marks the gap. Byte-order independent: also runs on the
// big-endian build. The writer's processor time (card 32: a dump of 154 KB 61 s, a job 128 s, the
// writer at LWP 8 under a busy game): with a busy "game" thread on the writer's processor and the
// writer at the lowest share (nice 19), a job's own time, the card's and its time away are measured
// against the thread's own clock, and raised and paced the job ends in a fraction of the time while
// the game keeps most of the processor.
#define _GNU_SOURCE // (sched_setaffinity, sched_getcpu, pthread_getcpuclockid)
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/host/fs_host.h"
#include "wl/platform/log_writer.h"
#include "wl/platform/platform.h"

// ---- the fake card ----

#define LOG_CAP (8u * 1024u * 1024u)
#define PATTERN 262147u // (a prime: a chunk never lines up with it)

static struct {
    WlPlatformMutex lock, io;
    WlPlatformCond cond;
    char *log; // what reached the log file
    uint32_t log_len;
    uint32_t log_writes, syncs;
    uint8_t *pattern;
    uint64_t file_at;  // the stream's bytes that reached its file
    bool file_bad;     // a byte out of order
    uint32_t pieces;
    atomic_bool in_job; // a stream's write in progress
    atomic_uint lines_during_jobs; // log writes made while a stream was mid-file
    uint32_t stall_piece;   // the stream's piece that stalls (0: none)
    uint32_t stall_ms;      // for at least this long, and until the logging is done
    atomic_bool stalled;    // the stalled piece's write has begun
    // the pace's model of a console's scheduler: the game thread gives the processor up while the
    // writer is raised and ready (not before ready_at: waiting, asleep or in a call to the card)
    atomic_bool raised;
    uint64_t t0;              // the test's start: ready_at counts from it (32 bits: ppc32's atomics)
    atomic_uint ready_at;     // microseconds after t0 (UINT32_MAX: until a signal)
    atomic_bool game_stop, game_clock_ok;
    clockid_t game_clock;
} g;

// the writer blocked for `us` (UINT64_MAX: until a signal); when it is ready again
static uint64_t blocked_for(uint64_t us) {
    uint64_t at = us == UINT64_MAX ? UINT64_MAX : wl_platform_time_us() + us;
    atomic_store(&g.ready_at, at == UINT64_MAX ? UINT32_MAX : (unsigned)(at - g.t0));
    return at;
}

// the writer ready (not waiting, asleep or in a call to the card)
static bool writer_ready(void) {
    unsigned at = atomic_load(&g.ready_at);
    return at != UINT32_MAX && wl_platform_time_us() - g.t0 >= at;
}

static void op_lock(void *u) {
    (void)u;
    wl_platform_mutex_lock(g.lock);
}
static void op_unlock(void *u) {
    (void)u;
    wl_platform_mutex_unlock(g.lock);
}
static void op_io_lock(void *u) {
    (void)u;
    wl_platform_mutex_lock(g.io);
}
static void op_io_unlock(void *u) {
    (void)u;
    wl_platform_mutex_unlock(g.io);
}
static void op_wait(void *u, uint32_t ms) {
    (void)u;
    (void)blocked_for(ms == WL_LOG_WAIT_FOREVER ? UINT64_MAX : (uint64_t)ms * 1000u);
    if (ms == WL_LOG_WAIT_FOREVER) {
        wl_platform_cond_wait(g.cond, g.lock);
    } else {
        (void)wl_platform_cond_wait_timeout(g.cond, g.lock, ms);
    }
}
static void op_signal(void *u) {
    (void)u;
    atomic_store(&g.ready_at, 0); // (the writer ready: raised, it would run now)
    wl_platform_cond_signal(g.cond);
}
// the log file: 300 us a write (one fwrite into libfat, its sectors to the card)
static bool op_write(void *u, const char *bytes, uint32_t n) {
    (void)u;
    uint64_t answer = blocked_for(300);
    wl_platform_thread_sleep_us(300);
    wl_platform_log_pace_card(answer);
    if (g.log_len + n > LOG_CAP) {
        return false;
    }
    memcpy(g.log + g.log_len, bytes, n);
    g.log_len += n;
    g.log_writes++;
    if (atomic_load(&g.in_job)) {
        atomic_fetch_add(&g.lines_during_jobs, 1u);
    }
    return true;
}
static void op_sync(void *u) {
    (void)u;
    uint64_t answer = blocked_for(10000);
    wl_platform_thread_sleep_ms(10);
    wl_platform_log_pace_card(answer);
    g.syncs++;
}
static void stall(void);
// a stream's chunk: 2 ms (32 MB/s), and every 32nd stalls 60 ms (an SD card's own housekeeping)
static WlResult op_file_write(void *u, struct WlPlatformFile *file, const void *bytes, uint32_t n) {
    (void)u;
    (void)file;
    atomic_store(&g.in_job, true);
    wl_platform_thread_sleep_ms(++g.pieces % 32u == 0u ? 60u : 2u);
    wl_platform_log_pace_card(wl_platform_time_us()); // (the card's answer)
    if (g.pieces == g.stall_piece) {
        stall();
    }
    const uint8_t *b = bytes;
    for (uint32_t done = 0; done < n;) {
        uint32_t at = (uint32_t)((g.file_at + done) % PATTERN);
        uint32_t k = PATTERN - at < n - done ? PATTERN - at : n - done;
        if (memcmp(b + done, g.pattern + at, k) != 0) {
            g.file_bad = true;
        }
        done += k;
    }
    g.file_at += n;
    return WL_OK;
}

static WlLogWriter g_w;
static char g_ring[64u * 1024u]; // the console's size

static void sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    static const char letters[] = "EWID";
    char text[600];
    int n = snprintf(text, sizeof text, "[%c][%s] %s", letters[(unsigned)level & 3u], tag, line);
    if (n <= 0) {
        return;
    }
    wl_platform_mutex_lock(g.lock);
    bool wake = wl_log_writer_put_locked(&g_w, text, (uint32_t)n);
    wl_platform_mutex_unlock(g.lock);
    if (wake) {
        wl_platform_cond_signal(g.cond);
    }
}

static void *writer_thread(void *arg) {
    wl_log_writer_main(arg);
    return NULL;
}

// ---- the logging thread: a busy run's lines, in bursts ----

#define LINES 6000u
static atomic_bool g_logging_done;

static void *logger_thread(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < LINES; i++) {
        WL_LOG_I("t", "line %u: textures seen, 24 draws, 3 stood in, the frame 264.47 ms (worst 272.20 ms)", i);
        if (i % 20u == 19u) {
            wl_platform_thread_sleep_ms(5); // (about 4000 lines a second in bursts of 20)
        }
    }
    atomic_store(&g_logging_done, true);
    return NULL;
}

// card 31's lines while the card stalls: `g_stall_lines` lines spread over the stall, then the
// script's last line
static uint32_t g_stall_lines;

static void *stall_logger_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g.stalled)) {
        wl_platform_thread_sleep_ms(1);
    }
    uint32_t bursts = g_stall_lines / 20u, pause = bursts != 0u ? g.stall_ms / bursts : 0u;
    for (unsigned i = 0; i < g_stall_lines; i++) {
        WL_LOG_I("t", "line %u: textures seen, 24 draws, 3 stood in, the frame 264.47 ms (worst 272.20 ms)", i);
        if (i % 20u == 19u && pause != 0u) {
            wl_platform_thread_sleep_ms(pause);
        }
    }
    WL_LOG_I("play", "script finished at line 42 (the last line)");
    atomic_store(&g_logging_done, true);
    return NULL;
}

static void stall(void) {
    atomic_store(&g.stalled, true);
    uint64_t t0 = wl_platform_time_us();
    while (!atomic_load(&g_logging_done) || wl_platform_time_us() - t0 < (uint64_t)g.stall_ms * 1000u) {
        wl_platform_thread_sleep_ms(5);
    }
}

static uint64_t g_stack_w[2048] __attribute__((aligned(32)));
static uint64_t g_stack_l[2048] __attribute__((aligned(32)));
static char g_dir[512];

static bool setup(void) {
    memset(&g, 0, sizeof g);
    g.t0 = wl_platform_time_us();
    const char *base = getenv("TMPDIR");
    snprintf(g_dir, sizeof g_dir, "%s/wllogw_XXXXXX", base != NULL ? base : "/tmp");
    if (mkdtemp(g_dir) == NULL) {
        return false;
    }
    wl_host_fs_set_root(WL_DEVICE_SD, g_dir);
    if (wl_platform_fs_mount(WL_DEVICE_SD) != WL_OK || wl_platform_mutex_create(&g.lock) != WL_OK ||
        wl_platform_mutex_create_recursive(&g.io) != WL_OK || wl_platform_cond_create(&g.cond) != WL_OK) {
        return false;
    }
    g.log = malloc(LOG_CAP);
    g.pattern = malloc(PATTERN);
    if (g.log == NULL || g.pattern == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < PATTERN; i++) {
        g.pattern[i] = (uint8_t)((i * 2654435761u) >> 24);
    }
    WlLogWriterOps ops = {NULL,      op_lock,  op_unlock, op_io_lock, op_io_unlock, op_wait,
                          op_signal, op_write, op_sync,   op_file_write, NULL,     NULL};
    if (wl_log_writer_init(&g_w, &ops, g_ring, sizeof g_ring) != WL_OK) {
        return false;
    }
    g_w.active = true;
    wl_log_writer_install(&g_w);
    wl_log_set_sink(sink, NULL);
    return true;
}

static void teardown(void) {
    wl_log_set_sink(NULL, NULL);
    wl_log_writer_install(NULL);
    wl_platform_cond_destroy(g.cond);
    wl_platform_mutex_destroy(g.io);
    wl_platform_mutex_destroy(g.lock);
    char path[600];
    snprintf(path, sizeof path, "%s/press.cap", g_dir);
    remove(path);
    remove(g_dir);
    wl_host_fs_set_root(WL_DEVICE_SD, NULL);
    free(g.log);
    free(g.pattern);
}

// the file's text holds "[I][t] line i" for every i, once each and in order
static unsigned lines_in_order(void) {
    unsigned next = 0;
    g.log[g.log_len < LOG_CAP ? g.log_len : LOG_CAP - 1u] = '\0';
    for (char *p = g.log; (p = strstr(p, "[I][t] line ")) != NULL; p++) {
        unsigned i = (unsigned)strtoul(p + 12, NULL, 10);
        if (i != next) {
            return next;
        }
        next++;
    }
    return next;
}

// 48 MB streamed through the slow card while a thread logs 6000 lines: none dropped (the way before
// 2026-10-27, its jobs run back to back before the lines, dropped 5288 of them here)
TEST a_stream_and_the_log_through_a_slow_card(void) {
    ASSERT(setup());
    WlPlatformThread writer, logger;
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&writer, writer_thread, &g_w, g_stack_w, sizeof g_stack_w,
                                               WL_THREAD_PRIO_IO));
    WlLogStream *s = wl_platform_log_stream_open("sd:/press.cap");
    ASSERT(s != NULL);
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&logger, logger_thread, NULL, g_stack_l, sizeof g_stack_l,
                                               WL_THREAD_PRIO_MAIN));
    const uint64_t total = 48ull * 1024u * 1024u + 4321u;
    uint64_t at = 0;
    for (uint32_t step = 1; at < total; step = step * 7919u % 300007u + 1u) {
        uint32_t n = total - at < step ? (uint32_t)(total - at) : step;
        uint32_t from = (uint32_t)(at % PATTERN);
        uint32_t k = PATTERN - from < n ? PATTERN - from : n;
        ASSERT_EQ(WL_OK, wl_platform_log_stream_write(s, g.pattern + from, k));
        at += k;
    }
    wl_platform_log_stream_close(s);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(logger, NULL));
    wl_log_writer_final(&g_w);
    wl_log_writer_stop(&g_w);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(writer, NULL));

    ASSERT_EQ(total, g.file_at);
    ASSERT(!g.file_bad);
    ASSERT_EQ(0u, g_w.ring.dropped);
    ASSERT_EQ(LINES, lines_in_order());
    // the writer's count, the stream's line: at most its pool of chunks, and it waited at that cap
    ASSERT(strstr(g.log, ", 0 dropped, ") != NULL);
    char want[96];
    snprintf(want, sizeof want, "%u chunks of %u KB, ", WL_LOG_STREAM_CHUNKS, WL_LOG_STREAM_CHUNK / 1024u);
    char *line = strstr(g.log, "sd:/press.cap written by the writer thread");
    ASSERT(line != NULL);
    ASSERT(strstr(line, want) != NULL);
    char *waits = strstr(line, " KB, ");
    ASSERT(waits != NULL && strtoul(waits + 5, NULL, 10) > 0u);
    ASSERT(atomic_load(&g.lines_during_jobs) > 0u); // (the log was written while the stream ran)
    char *count = strstr(g.log, "[I][log] log: ");
    for (char *p = count; p != NULL; p = strstr(p + 1, "[I][log] log: ")) {
        count = p;
    }
    ASSERT(count != NULL);
    char *eol = strchr(count, '\n');
    printf("  %.*s\n", eol != NULL ? (int)(eol - count) : 160, count);
    eol = strchr(line, '\n');
    printf("  %.*s\n", eol != NULL ? (int)(eol - line) : 160, line);
    teardown();
    PASS();
}

// a run of identical lines: the first WL_LOG_REPEATS_SHOWN, then the count when the run ends
TEST identical_lines_are_counted(void) {
    ASSERT(setup());
    g_w.active = false; // (no thread: the flush writes it)
    for (int i = 0; i < 1000; i++) {
        WL_LOG_E("heap", "malloc(65544) failed: the primary heap is full");
    }
    WL_LOG_I("t", "after");
    for (int i = 0; i < 2; i++) {
        WL_LOG_W("t", "twice");
    }
    wl_log_writer_flush(&g_w);
    g.log[g.log_len] = '\0';
    unsigned n = 0;
    for (char *p = g.log; (p = strstr(p, "malloc(65544) failed")) != NULL; p++) {
        n++;
    }
    ASSERT_EQ(WL_LOG_REPEATS_SHOWN, n);
    char want[128];
    snprintf(want, sizeof want, "the line above %u more times", 1000u - WL_LOG_REPEATS_SHOWN);
    ASSERT(strstr(g.log, want) != NULL);
    ASSERT(strstr(g.log, "more times (identical lines counted, not written)\n[I][t] after\n[W][t] twice\n[W][t] twice\n") !=
           NULL);
    ASSERT_EQ(1000u - WL_LOG_REPEATS_SHOWN, g_w.folded);
    ASSERT_EQ(0u, g_w.ring.dropped);
    // off: every line written
    wl_platform_log_lossless_set(false);
    for (int i = 0; i < 10; i++) {
        WL_LOG_E("heap", "again");
    }
    wl_log_writer_flush(&g_w);
    wl_platform_log_lossless_set(true);
    g.log[g.log_len] = '\0';
    n = 0;
    for (char *p = g.log; (p = strstr(p, "[E][heap] again")) != NULL; p++) {
        n++;
    }
    ASSERT_EQ(10u, n);
    teardown();
    PASS();
}

// the way before 2026-10-27 (logwriterold): a chunk from the heap for each piece; the bytes the same
TEST the_old_stream_still_writes_every_byte(void) {
    ASSERT(setup());
    g_w.active = false; // (the jobs run on the caller)
    wl_platform_log_lossless_set(false);
    WlLogStream *s = wl_platform_log_stream_open("sd:/press.cap");
    ASSERT(s != NULL);
    const uint32_t total = 3u * WL_LOG_STREAM_CHUNK + 777u; // (inside the pattern)
    for (uint32_t at = 0; at < total;) {
        uint32_t n = total - at < 50000u ? total - at : 50000u;
        ASSERT_EQ(WL_OK, wl_platform_log_stream_write(s, g.pattern + at, n));
        at += n;
    }
    wl_platform_log_stream_close(s);
    wl_platform_log_lossless_set(true);
    ASSERT_EQ((uint64_t)total, g.file_at);
    ASSERT(!g.file_bad);
    teardown();
    PASS();
}

// A stream whose third chunk stalls the card for `stall_ms` while `lines` lines are logged, then
// the exit (wl_log_writer_final, which waits for the stalled job) with the ring of `bytes` (grown
// into `storage`, keeping the newest, as wl_platform_log_ring_set does; or the 64 KB that drops
// the newest). The stream's bytes always arrive whole.
static char g_big[WL_LOG_RING_BYTES_OLD];
static char g_grown[64u * 1024u];

static enum greatest_test_res stall_run(void *storage, uint32_t bytes, uint32_t stall_ms, uint32_t lines) {
    ASSERT(setup());
    if (storage != NULL) {
        ASSERT_EQ(WL_OK, wl_log_writer_ring_grow(&g_w, storage, bytes));
    }
    g.stall_piece = 3;
    g.stall_ms = stall_ms;
    g_stall_lines = lines;
    atomic_store(&g_logging_done, false);
    WlPlatformThread writer, logger;
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&writer, writer_thread, &g_w, g_stack_w, sizeof g_stack_w,
                                               WL_THREAD_PRIO_IO));
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&logger, stall_logger_thread, NULL, g_stack_l, sizeof g_stack_l,
                                               WL_THREAD_PRIO_MAIN));
    WlLogStream *s = wl_platform_log_stream_open("sd:/press.cap");
    ASSERT(s != NULL);
    const uint32_t total = 3u * WL_LOG_STREAM_CHUNK + 5000u; // (its pool's 4 chunks: no wait for one)
    ASSERT_EQ(WL_OK, wl_platform_log_stream_write(s, g.pattern, total));
    wl_platform_log_stream_close(s);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(logger, NULL));
    uint64_t t0 = wl_platform_time_us();
    wl_log_writer_final(&g_w); // (the title leaves: the card still stalled)
    printf("  the exit waited %u ms for the stalled job\n", (unsigned)((wl_platform_time_us() - t0) / 1000u));
    wl_log_writer_stop(&g_w);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(writer, NULL));
    ASSERT_EQ((uint64_t)total, g.file_at);
    ASSERT(!g.file_bad);
    g.log[g.log_len < LOG_CAP ? g.log_len : LOG_CAP - 1u] = '\0';
    char *count = strstr(g.log, "[I][log] log: ");
    for (char *p = count; p != NULL; p = strstr(p + 1, "[I][log] log: ")) {
        count = p;
    }
    ASSERT(count != NULL);
    char *eol = strchr(count, '\n');
    printf("  %.*s\n", eol != NULL ? (int)(eol - count) : 200, count);
    PASS();
}

// the line i of the stall's lines, from `from` on, each once and in order up to the last; the
// script's line after them
static unsigned stall_lines_from(const char *text, unsigned from) {
    unsigned next = from;
    for (const char *p = text; (p = strstr(p, "[I][t] line ")) != NULL; p++) {
        if ((unsigned)strtoul(p + 12, NULL, 10) != next) {
            return 0;
        }
        next++;
    }
    return next;
}

static const char k_last[] = "[I][play] script finished at line 42 (the last line)\n";

// card 31: the card stalls (75 s there; WL_TEST_STALL_MS, 7.5 s by default: the ring's backlog is
// the same) inside one job while 10000 lines are logged: none dropped, every line in order, the
// script's last line written before the exit's count, and the backlog's wait counted
TEST a_stalled_card_loses_no_line(void) {
    const char *env = getenv("WL_TEST_STALL_MS");
    uint32_t stall_ms = env != NULL && env[0] != '\0' ? (uint32_t)strtoul(env, NULL, 10) : 7500u;
    CHECK_CALL(stall_run(g_big, sizeof g_big, stall_ms, 10000u));
    ASSERT_EQ(0u, g_w.ring.dropped);
    ASSERT_EQ(10000u, stall_lines_from(g.log, 0));
    char *last = strstr(g.log, k_last);
    ASSERT(last != NULL);
    ASSERT(strstr(g.log, "[I][t] line 9999: ") < last);
    ASSERT(strstr(last, ", 0 dropped, ") != NULL); // (the exit's count after it)
    ASSERT(strstr(g.log, "lines lost here") == NULL);
    ASSERT(g_w.stat.wait_ms_max >= stall_ms * 9u / 10u); // (the backlog lasted the stall)
    ASSERT(g_w.stat.ring_max > 64u * 1024u);
    teardown();
    PASS();
}

// the ring of 64 KB, the way before 2026-10-28 (logringold): the stall drops the newest lines, the
// script's last one with them (card 31's 686)
TEST the_old_ring_drops_the_last_line(void) {
    CHECK_CALL(stall_run(NULL, 0, 500u, 10000u));
    ASSERT(g_w.ring.dropped > 0u);
    ASSERT(strstr(g.log, k_last) == NULL);
    teardown();
    PASS();
}

// a ring too small for the stall's lines, keeping the newest: the oldest gave way, the file says how
// many and where, and what it holds from there on is every line up to the last, in order
TEST a_full_ring_keeps_the_newest(void) {
    CHECK_CALL(stall_run(g_grown, sizeof g_grown, 500u, 10000u));
    uint32_t dropped = g_w.ring.dropped;
    ASSERT(dropped > 0u);
    char want[96];
    snprintf(want, sizeof want, "[W][log] %u lines lost here: the file's ring of 64 KB", (unsigned)dropped);
    char *gap = strstr(g.log, want);
    ASSERT(gap != NULL);
    // before the gap: lines 0..k-1; after it: lines k+dropped..9999, then the script's last line
    char *after = strchr(gap, '\n');
    ASSERT(after != NULL);
    *gap = '\0';
    unsigned k = stall_lines_from(g.log, 0);
    *gap = '[';
    ASSERT_EQ(10000u, stall_lines_from(after, k + dropped));
    ASSERT(strstr(after, k_last) != NULL);
    teardown();
    PASS();
}

// ---- the writer's processor time ----

static void op_raise(void *u, bool on) {
    (void)u;
    atomic_store(&g.raised, on);
}

static void op_sleep(void *u, uint32_t ms) {
    (void)u;
    (void)blocked_for((uint64_t)ms * 1000u);
    wl_platform_thread_sleep_ms(ms);
}

static int g_cpu = -1; // the processor the writer and the game share

static bool pin_here(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET((size_t)g_cpu, &set);
    return sched_setaffinity(0, sizeof set, &set) == 0;
}

static uint64_t clock_us(clockid_t c) {
    struct timespec t;
    if (clock_gettime(c, &t) != 0) {
        return 0;
    }
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

// the game: busy on the writer's processor, except while the writer is raised and ready
static void *game_thread(void *arg) {
    (void)arg;
    if (!pin_here() || pthread_getcpuclockid(pthread_self(), &g.game_clock) != 0) {
        return NULL;
    }
    atomic_store(&g.game_clock_ok, true);
    volatile uint32_t work = 0;
    while (!atomic_load(&g.game_stop)) {
        if (atomic_load(&g.raised) && writer_ready()) {
            wl_platform_thread_sleep_us(50); // (preempted by the raised writer)
            continue;
        }
        for (uint32_t i = 0; i < 20000u; i++) {
            work = work * 1664525u + 1013904223u;
        }
    }
    return NULL;
}

static atomic_bool g_writer_pinned;

// the writer at the lowest share of the game's processor (the console's LWP 8 under the game's 64)
static void *starved_writer_thread(void *arg) {
    atomic_store(&g_writer_pinned, pin_here() && setpriority(PRIO_PROCESS, 0, 19) == 0);
    wl_log_writer_main(arg);
    return NULL;
}

// a dump's job: lines formatted until the thread's own clock has run `cpu_ms`, written in pieces of
// 16 KB to a card of 2 ms a piece, a pace point after each line
typedef struct {
    uint32_t cpu_ms;
    uint64_t wall_us, cpu_us, game_us;
    uint32_t lines;
    WlLogPace pace;
    atomic_bool done;
} CpuJob;

static void cpu_job(void *user) {
    CpuJob *j = user;
    static char out[16384];
    uint32_t used = 0;
    uint64_t w0 = wl_platform_time_us(), c0 = clock_us(CLOCK_THREAD_CPUTIME_ID), g0 = clock_us(g.game_clock);
    while (clock_us(CLOCK_THREAD_CPUTIME_ID) - c0 < (uint64_t)j->cpu_ms * 1000u) {
        if (sizeof out - used < 128u) {
            uint64_t answer = blocked_for(2000);
            wl_platform_thread_sleep_ms(2); // (the card's)
            wl_platform_log_pace_card(answer);
            wl_platform_log_pace_io();
            used = 0;
        }
        used += (uint32_t)snprintf(out + used, sizeof out - used, "%u %u %u BIND %x %x %x %x\n", j->lines,
                                   j->lines / 1500u, j->lines % 500u, j->lines & 7u, j->lines * 2654435761u,
                                   j->lines ^ 0x5a5a5a5au, j->lines * 40503u);
        j->lines++;
        wl_platform_log_pace_point();
    }
    j->wall_us = wl_platform_time_us() - w0;
    j->cpu_us = clock_us(CLOCK_THREAD_CPUTIME_ID) - c0;
    j->game_us = clock_us(g.game_clock) - g0;
    j->pace = wl_platform_log_pace_job();
    atomic_store(&j->done, true);
}

static void job_run(CpuJob *j) {
    wl_platform_log_job(cpu_job, j);
    while (!atomic_load(&j->done)) {
        wl_platform_thread_sleep_ms(5);
    }
}

static void job_print(const char *how, const CpuJob *j) {
    printf("  %s: %u lines, wall %llu ms, the thread's clock %llu ms; measured: own %llu ms, the card's %llu ms, "
           "away %llu ms, %u sleeps %llu ms, charged %llu ms; the game %llu ms (%u%%)\n",
           how, (unsigned)j->lines, (unsigned long long)(j->wall_us / 1000u), (unsigned long long)(j->cpu_us / 1000u),
           (unsigned long long)(j->pace.own_us / 1000u), (unsigned long long)(j->pace.card_us / 1000u),
           (unsigned long long)(j->pace.away_us / 1000u), (unsigned)j->pace.sleeps,
           (unsigned long long)(j->pace.slept_us / 1000u), (unsigned long long)(j->pace.charged_us / 1000u),
           (unsigned long long)(j->game_us / 1000u), (unsigned)(j->wall_us != 0u ? j->game_us * 100u / j->wall_us : 0u));
}

// The measured own time is the thread's clock (within a third, give or take 2 ms of the clock's
// steps). At its own priority the job waits on the game (most of its wall time away); raised and paced
// it ends sooner and the game keeps at least 60% of the processor (the pace's 80%, less the model's
// slack), the writer's own time charged.
TEST a_starved_writer_is_measured_and_raised(void) {
    g_cpu = sched_getcpu();
    if (g_cpu < 0) {
        SKIPm("no sched_getcpu");
    }
    ASSERT(setup());
    g_w.ops.raise = op_raise;
    g_w.ops.sleep = op_sleep;
    WlPlatformThread writer, game;
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&game, game_thread, NULL, g_stack_l, sizeof g_stack_l,
                                               WL_THREAD_PRIO_MAIN));
    wl_platform_log_pace_set(false);
    ASSERT_EQ(WL_OK, wl_platform_thread_create(&writer, starved_writer_thread, &g_w, g_stack_w, sizeof g_stack_w,
                                               WL_THREAD_PRIO_IO));
    for (int i = 0; i < 400 && !atomic_load(&g.game_clock_ok); i++) {
        wl_platform_thread_sleep_ms(5);
    }
    bool pinned = atomic_load(&g.game_clock_ok);
    static CpuJob old, paced;
    old.cpu_ms = 20;
    paced.cpu_ms = 20;
    if (pinned) {
        job_run(&old);
        wl_platform_log_pace_set(true);
        WL_LOG_I("t", "paced from here"); // (wakes the writer: raised from its next wait on)
        wl_platform_thread_sleep_ms(50);
        job_run(&paced);
    }
    atomic_store(&g.game_stop, true);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(game, NULL));
    wl_log_writer_final(&g_w);
    wl_log_writer_stop(&g_w);
    ASSERT_EQ(WL_OK, wl_platform_thread_join(writer, NULL));
    wl_platform_log_pace_set(true);
    if (!pinned || !atomic_load(&g_writer_pinned)) {
        teardown();
        SKIPm("no affinity or nice for the threads");
    }
    job_print("at its own priority", &old);
    job_print("raised and paced", &paced);
    g.log[g.log_len] = '\0';
    char *line = strstr(g.log, "[I][log] log writer: ");
    for (char *p = line; p != NULL; p = strstr(p + 1, "[I][log] log writer: ")) {
        line = p;
    }
    ASSERT(line != NULL);
    char *eol = strchr(line, '\n');
    printf("  %.*s\n", eol != NULL ? (int)(eol - line) : 200, line);
    ASSERT(strstr(line, "raised, it took at most ") != NULL);
    for (int k = 0; k < 2; k++) {
        const CpuJob *j = k == 0 ? &old : &paced;
        ASSERT(j->pace.own_us * 3u + 6000u >= j->cpu_us * 2u); // (own >= 2/3 of the clock, less 2 ms)
        ASSERT(j->pace.own_us * 3u <= j->cpu_us * 4u + 6000u); // (own <= 4/3 of the clock, plus 2 ms)
        ASSERT(j->pace.card_us > 0u);
    }
    ASSERT(old.pace.away_us > old.wall_us / 2u); // (the game's processor, most of the time)
    ASSERT_EQ(0u, old.pace.sleeps);
    ASSERT_EQ(0u, (unsigned)old.pace.charged_us);
    ASSERT(paced.wall_us * 2u < old.wall_us);
    ASSERT(paced.pace.sleeps > 0u);
    ASSERT(paced.game_us * 10u >= paced.wall_us * 6u);
    ASSERT(paced.pace.charged_us >= paced.pace.own_us);
    teardown();
    PASS();
}

// wl_platform_log_job_try's engine: a full queue refuses the job and runs nothing on the caller (the stream of
// pictures drops a frame rather than wait, xbox/runtime/shotstream.h); with room it is queued, not run
static int g_try_runs;
static void try_job(void *user) {
    (void)user;
    g_try_runs++;
}
static void try_nop(void *user) {
    (void)user;
}

TEST a_full_queue_refuses_a_try(void) {
    static WlLogWriter w;
    memset(&w, 0, sizeof w);
    w.ops.lock = try_nop;
    w.ops.unlock = try_nop;
    w.ops.io_lock = try_nop;
    w.ops.io_unlock = try_nop;
    w.ops.signal = try_nop;
    w.active = true;
    g_try_runs = 0;
    for (uint32_t i = 0; i < WL_LOG_JOBS; i++) {
        ASSERT(wl_log_writer_job_try(&w, try_job, NULL));
    }
    ASSERT_FALSE(wl_log_writer_job_try(&w, try_job, NULL));
    ASSERT_EQ(0, g_try_runs);
    ASSERT_EQ(WL_LOG_JOBS, w.job_tail - w.job_head);
    w.job_head = 1; // (the writer took one)
    ASSERT(wl_log_writer_job_try(&w, try_job, NULL));
    ASSERT_EQ(0, g_try_runs);
    PASS();
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_TEST(a_full_queue_refuses_a_try);
    RUN_TEST(identical_lines_are_counted);
    RUN_TEST(the_old_stream_still_writes_every_byte);
    RUN_TEST(a_stream_and_the_log_through_a_slow_card);
    RUN_TEST(a_stalled_card_loses_no_line);
    RUN_TEST(the_old_ring_drops_the_last_line);
    RUN_TEST(a_full_ring_keeps_the_newest);
    RUN_TEST(a_starved_writer_is_measured_and_raised);
    GREATEST_MAIN_END();
}
