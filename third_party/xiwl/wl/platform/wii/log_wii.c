// SPDX-License-Identifier: MIT
// Wii log sinks: installed as the wl/base log sink. One formatted line goes to
//   1. the in-memory ring (crash screen, overlay),
//   2. the EXI UART via SYS_Report (Dolphin OSREPORT log; always on, harmless on hardware),
//   3. the on-screen console via printf (debug builds only; needs CON_Init by the caller),
//   3b. the remote log of net_stream.h when a program opened it (one flag test otherwise),
//   4. <sd_dir>/log-NN.log when wl_platform_log_init was given a directory: the line is copied into
//      the file's ring (log_ring.h) and the logging thread goes on; the writer thread (log_writer.h)
//      empties the ring into the file and syncs it to the card every 2 s (WL_LOG_SYNC_MS), and runs
//      the jobs handed to it (the files of pictures and captures), each after the lines waiting
//      (the engine is log_writer.c's, tested on the host with a slow fake card). A line the ring
//      has no room for is dropped and counted; once wl_platform_log_ring_set has moved the ring
//      into the heap's (1 MB: a stalled card's minutes), the oldest lines give way to it instead
//      and the file marks the gap ("N lines lost here"); every 10 s the writer logs the lines, the drops
//      and its own writes, and once more at the end. wl_platform_log_flush (the stop screens, the profiler, wl_platform_exit)
//      and the shutdown write it all, the queued jobs too, on the calling thread.
//      Without an SD card the file sink silently stays off.
//      A crash (a CPU exception) does not write the file: the report runs in the crashed thread,
//      which may be inside libfat holding its lock, and waiting for that would hang the report
//      itself. What is lost is the lines of the last 2 s; the report goes to
//      the debug port and the screen.
//      The writer off (wl_platform_log_writer_set(false), "syncwriteold") is the way before
//      2026-10-27: the logging thread writes the ring out and syncs it when 4 KB wait or
//      2 s have passed, and a job runs on the thread that hands it.
// Two locks: g_mutex for the rings and the job queue (only copies run under it, so a logging
// thread waits for no card), g_io (recursive) for the file and the jobs being run, held by the
// writer while it writes and by a flush, which so waits for the writer's write in progress and
// then does the rest itself. g_io is taken before g_mutex, never after. Both are LWP mutexes:
// libogc 3 raises the writer to the priority of a thread waiting for one (the OS guide, 9.4.5.2).
// NN is a run counter: the first free number in 00..99 (all taken: 00 is overwritten).
// Only this directory may include <ogc/*.h>.
#define _POSIX_C_SOURCE 200809L // (fileno)
#include <ogc/lwp.h>
#include <ogc/mutex.h>
#include <ogc/cond.h> // (after mutex.h: it uses mutex_t)
#include <ogc/system.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "wl/platform/log_ring.h"
#include "wl/platform/log_writer.h"
#include "wl/platform/mem_census.h"
#include "wl/platform/net_internal.h"
#include "wl/platform/platform.h"

#define RING_LINES 32u
#define RING_LINE_LEN 160u
#define LINE_MAX_LEN 560u // a tag and wl_log_write's 512 bytes
// The file's ring until wl_platform_log_ring_set moves it into the heap's (log_writer.h): about 25 s
// of a busy run's lines (card 28: 2.5 KB/s, bursts of 4 KB)
#define FILE_RING_BYTES (64u * 1024u)
#define RING_SET_LEAST (128u * 1024u) // (the least a ring set asks the heap for)
#define WRITER_STACK (16u * 1024u)
// The lowest priority but one (LWP 0 is the idle thread's and pthread_create's): below every
// thread of the program (the I/O thread is 32, the main and the guest threads 64)
#define WRITER_PRIO 8
// Paced (log_writer.h, "The writer's processor time"): just above the program's threads, the card's calls'
// priority (fs_wii.c's SD_BOOST_PRIO), below the network's 80 and the audio's 100
#define WRITER_RAISED_PRIO 65

static char g_ring[RING_LINES][RING_LINE_LEN];
static uint32_t g_ring_count; // total lines ever written
static char g_file_store[FILE_RING_BYTES];
static char *g_ring_heap; // the ring's storage from wl_platform_log_ring_set (NULL: g_file_store)
static WlLogWriter g_w; // the file's ring, the jobs and the writer's loop (log_writer.h)
static FILE *g_file;
static bool g_file_tried; // open_sd_file has run once (a failed or closed file is not opened again)
static mutex_t g_mutex;
static mutex_t g_io;
static cond_t g_cond;
static bool g_inited;
static bool g_atexit;

static lwp_t g_writer;
static bool g_writer_started;
static atomic_bool g_writer_on = true;
static uint8_t g_writer_stack[WRITER_STACK] __attribute__((aligned(32)));

// ---- the engine's locks, wait and file ----

static void op_lock(void *user) {
    (void)user;
    LWP_MutexLock(g_mutex);
}

static void op_unlock(void *user) {
    (void)user;
    LWP_MutexUnlock(g_mutex);
}

static void op_io_lock(void *user) {
    (void)user;
    LWP_MutexLock(g_io);
}

static void op_io_unlock(void *user) {
    (void)user;
    LWP_MutexUnlock(g_io);
}

static void op_wait(void *user, uint32_t ms) {
    (void)user;
    if (ms == WL_LOG_WAIT_FOREVER) {
        LWP_CondWait(g_cond, g_mutex);
        return;
    }
    struct timespec t = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    LWP_CondTimedWait(g_cond, g_mutex, &t);
}

static void op_signal(void *user) {
    (void)user;
    LWP_CondSignal(g_cond);
}

static bool op_write(void *user, const char *bytes, uint32_t n) {
    (void)user;
    if (g_file == NULL) {
        return false;
    }
    if (fwrite(bytes, 1, n, g_file) != n) {
        fclose(g_file); // card removed or full: stop logging to SD
        g_file = NULL;
        return false;
    }
    return true;
}

static void op_sync(void *user) {
    (void)user;
    if (g_file != NULL) {
        fflush(g_file);
        fsync(fileno(g_file)); // (to the card, not to libfat's cache of its sectors)
    }
}

// (the writer thread, on itself)
static void op_raise(void *user, bool on) {
    (void)user;
    LWP_SetThreadPriority(LWP_GetSelf(), on ? WRITER_RAISED_PRIO : WRITER_PRIO);
}

static const WlLogWriterOps k_ops = {NULL,      op_lock,  op_unlock, op_io_lock, op_io_unlock, op_wait,
                                     op_signal, op_write, op_sync,   NULL,       op_raise,     NULL};

static void *writer_main(void *arg) {
    (void)arg;
    wl_log_writer_main(&g_w);
    return NULL;
}

static void writer_start(void) {
    if (g_writer_started || !atomic_load(&g_writer_on)) {
        return;
    }
    if (LWP_CondInit(&g_cond) < 0) {
        return;
    }
    LWP_MutexLock(g_mutex);
    g_w.active = true; // (before the thread: the jobs handed from here on are queued)
    LWP_MutexUnlock(g_mutex);
    if (LWP_CreateThread(&g_writer, writer_main, NULL, g_writer_stack, WRITER_STACK, WRITER_PRIO) < 0) {
        LWP_MutexLock(g_mutex);
        g_w.active = false;
        LWP_MutexUnlock(g_mutex);
        return;
    }
    g_writer_started = true;
}

void wl_platform_log_writer_set(bool on) {
    atomic_store(&g_writer_on, on);
    if (!g_inited) {
        return;
    }
    if (on) {
        writer_start();
        on = g_writer_started;
    }
    LWP_MutexLock(g_mutex);
    g_w.active = on; // (off: the writer sleeps, the logging thread writes, a job runs on its caller)
    LWP_MutexUnlock(g_mutex);
    if (on) {
        LWP_CondSignal(g_cond);
    }
}

void wl_platform_log_sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    static const char letters[] = "EWID";
    // (the whole line, as wl_log_write formats it (512 bytes), for the file, the debug port and the remote
    // log: the ring's 160 cut the status lines' tails off until 2026-10-24; one buffer, under the lock)
    static char text[LINE_MAX_LEN];
    (void)user;

    if (g_inited) {
        LWP_MutexLock(g_mutex);
    }
    int n = snprintf(text, sizeof text, "[%c][%s] %s", letters[(unsigned)level & 3u], tag, line);
    if (n < 0) {
        if (g_inited) {
            LWP_MutexUnlock(g_mutex);
        }
        return;
    }
    size_t len = (size_t)n < sizeof text - 1 ? (size_t)n : sizeof text - 2;
    char *slot = g_ring[g_ring_count % RING_LINES];
    size_t keep = len < RING_LINE_LEN - 1u ? len : RING_LINE_LEN - 1u;
    memcpy(slot, text, keep);
    slot[keep] = '\0';
    g_ring_count++;

    wl_net_stream_tee(text, len); // the remote log (net_stream.h), when it is on
    SYS_Report("%s\n", text); // EXI UART -> Dolphin OSREPORT
#ifndef NDEBUG
    printf("%s\n", text); // on-screen console
#endif
    bool wake = false, write_here = false;
    if (g_file != NULL && g_inited) {
        wake = wl_log_writer_put_locked(&g_w, text, (uint32_t)len);
        if (!g_w.active) {
            write_here = wl_log_ring_used(&g_w.ring) >= WL_LOG_WRITE_BYTES || wl_log_writer_sync_due(&g_w);
        }
    }
    if (g_inited) {
        LWP_MutexUnlock(g_mutex);
    }
    if (wake) {
        LWP_CondSignal(g_cond);
    }
    if (write_here) {
        // the writer off: the logging thread writes and syncs, as before 2026-10-27
        LWP_MutexLock(g_io);
        wl_log_writer_drain(&g_w, true);
        LWP_MutexUnlock(g_io);
    }
}

// the ring's storage on the heap (mem_census.h)
static void census_ring(void *user, WlMemCensusReport *out) {
    (void)user;
    if (g_ring_heap == NULL) {
        return;
    }
    out->bytes = g_w.ring.cap;
    snprintf(out->note, sizeof out->note, "at most %u KB used", (unsigned)((g_w.stat.ring_max + 1023u) / 1024u));
}

void wl_platform_log_ring_set(uint32_t bytes) {
    if (!g_inited || g_ring_heap != NULL || bytes <= FILE_RING_BYTES || (bytes & (bytes - 1u)) != 0u) {
        return;
    }
    char *store = NULL;
    for (; bytes >= RING_SET_LEAST && store == NULL; bytes /= 2u) {
        store = memalign(32, bytes);
    }
    bytes *= 2u; // (the size that was had, or the last asked for)
    if (store == NULL) {
        WL_LOG_W("log", "log: no %u KB for the file's ring: it stays at %u KB", (unsigned)(bytes / 1024u),
                 (unsigned)(FILE_RING_BYTES / 1024u));
        return;
    }
    if (wl_log_writer_ring_grow(&g_w, store, bytes) != WL_OK) {
        free(store);
        return;
    }
    g_ring_heap = store; // (g_file_store is static: nothing to give back)
    (void)wl_mem_census_add("log ring", census_ring, NULL);
    WL_LOG_I("log", "log: the file's ring %u KB at %p (was %u KB); when full, the oldest lines give way (logringold: off)",
             (unsigned)(bytes / 1024u), (void *)store, (unsigned)(FILE_RING_BYTES / 1024u));
}

uint32_t wl_platform_log_tail(const char **lines, uint32_t max) {
    uint32_t have = g_ring_count < RING_LINES ? g_ring_count : RING_LINES;
    uint32_t n = have < max ? have : max;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t idx = (g_ring_count - n + i) % RING_LINES;
        lines[i] = g_ring[idx];
    }
    return n;
}

// Creates every directory level of `dir` ("sd:/a/b/c"); existing levels are fine.
static void make_dirs(const char *dir) {
    char tmp[WL_FS_PATH_MAX];
    size_t len = strlen(dir);
    if (len >= sizeof tmp) {
        return;
    }
    memcpy(tmp, dir, len + 1u);
    const char *root = strstr(tmp, ":/");
    size_t start = root != NULL ? (size_t)(root - tmp) + 2u : 0u;
    for (size_t i = start; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char c = tmp[i];
            tmp[i] = '\0';
            if (i > start) {
                mkdir(tmp, 0777);
            }
            tmp[i] = c;
        }
    }
}

static void open_sd_file(const char *dir) {
    if (dir != NULL) {
        g_file_tried = true;
    }
    if (dir == NULL || strncmp(dir, "sd:/", 4) != 0 || strlen(dir) + 16u > WL_FS_PATH_MAX) {
        return;
    }
    if (wl_platform_fs_mount(WL_DEVICE_SD) != WL_OK) {
        return; // no SD card (fs_wii.c owns the mount)
    }
    make_dirs(dir);
    char path[WL_FS_PATH_MAX];
    unsigned pick = 0;
    for (unsigned i = 0; i < 100; i++) {
        snprintf(path, sizeof path, "%s/log-%02u.log", dir, i);
        struct stat st;
        if (stat(path, &st) != 0) {
            pick = i;
            break;
        }
    }
    snprintf(path, sizeof path, "%s/log-%02u.log", dir, pick);
    g_file = fopen(path, "wb");
    g_w.file_gone = g_file == NULL;
}

void wl_platform_log_init(const char *sd_dir) {
    if (g_inited) {
        // a program that must reload IOS (for USB 2.0) mounts the card after its first call, which
        // had no directory to give: the file sink is opened by the call that has one
        if (sd_dir != NULL && g_file == NULL && !g_file_tried) {
            open_sd_file(sd_dir);
        }
        return;
    }
    LWP_MutexInit(&g_mutex, false);
    LWP_MutexInit(&g_io, true);
    (void)wl_log_writer_init(&g_w, &k_ops, g_file_store, sizeof g_file_store);
    g_inited = true;
    open_sd_file(sd_dir);
    writer_start();
    wl_log_writer_install(&g_w);
    wl_log_set_sink(wl_platform_log_sink, NULL);
    if (!g_atexit) {
        g_atexit = true;
        atexit(wl_platform_log_shutdown);
    }
}

void wl_platform_log_flush(void) {
    if (!g_inited) {
        return;
    }
    wl_log_writer_flush(&g_w);
}

void wl_platform_log_shutdown(void) {
    if (!g_inited) {
        return;
    }
    LWP_MutexLock(g_io);
    if (g_file != NULL) {
        wl_log_writer_final(&g_w); // (the last count: "log: N lines, M dropped, ...")
        fclose(g_file);
        g_file = NULL;
    } else {
        wl_log_writer_flush(&g_w);
    }
    LWP_MutexUnlock(g_io);
}
