// SPDX-License-Identifier: MIT
// The texture event trace (tex_trace.h): its rings, a shot's dump two frames after it is asked for, the
// dump's lines; a dump copied on the caller and written by the log's writer thread (a real one here) is the
// same file as one written on the caller (WL_TEX_TRACE_SYNC), and its caller does not wait for the writer.
#define _POSIX_C_SOURCE 200809L // (mkdtemp)
#include "wl/platform/tex_trace.h"
#include "wl/platform/host/fs_host.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "greatest.h"
#include "wl/platform/log_writer.h"

static char g_dir[256];

static size_t read_file(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    size_t n;

    if (f == NULL) {
        return 0;
    }
    n = fread(out, 1, cap - 1u, f);
    fclose(f);
    out[n] = '\0';
    return n;
}

TEST off_records_nothing(void) {
    ASSERT(!wl_tex_trace_active);
    ASSERT_EQ(-1, wl_tex_trace_dump("x", true));
    PASS();
}

TEST a_shot_is_dumped_two_frames_after(void) {
    static char text[1u << 20];
    char path[300];
    const uint32_t regs[7] = {0x10, 0x20, 0x6000ff, 0x8003, 0x8403, 0x123456, 0};
    const uint32_t made[7] = {0x00400000u, 0x20201u, 256u | 256u << 16, 0x10000000u, 262144u | 9u << 24, 1, 2};
    unsigned i;

    ASSERT_EQ(WL_OK, wl_tex_trace_start("sd:/", 0));
    ASSERT(wl_tex_trace_active);
    wl_tex_trace_event(WL_TEX_TRACE_MADE, 6, made, 7);
    wl_tex_trace_gx_map(0, 2, false);
    wl_tex_trace_gx_load(2, regs, 6);
    wl_tex_trace_event(WL_TEX_TRACE_DRAW, 0, NULL, 0);
    ASSERT_EQ(1u, wl_tex_trace_draw());
    wl_tex_trace_request("d40_00");
    wl_tex_trace_frame_end();
    snprintf(path, sizeof path, "%s/textrace-0.txt", g_dir);
    ASSERT_EQ(0u, (unsigned)read_file(path, text, sizeof text)); // (not yet: the frame after the picture's)
    // (the hot ring wraps: the life event stays)
    for (i = 0; i < 7000u; i++) {
        wl_tex_trace_event(WL_TEX_TRACE_DRAW, 0, NULL, 0);
    }
    // (a map bound again in the frame as it was is not told again)
    wl_tex_trace_gx_load(2, regs, 6);
    wl_tex_trace_gx_load(2, regs, 6);
    wl_tex_trace_gx_map(0, 2, true);
    wl_tex_trace_gx_map(0, 2, true);
    wl_tex_trace_frame_end();
    ASSERT(read_file(path, text, sizeof text) > 0u);
    ASSERT(strstr(text, "# textrace 0 ") != NULL);
    ASSERT(strstr(text, "whole: shot d40_00") != NULL);
    ASSERT(strstr(text, " MADE 6 400000 20201 1000100 10000000 9040000 1 2\n") != NULL);
    // (the first frame's load wrapped out; the second frame's told once)
    ASSERT(strstr(text, " GXLOAD ") != NULL && strstr(strstr(text, " GXLOAD ") + 1, " GXLOAD ") == NULL);
    ASSERT(strstr(text, " GXMAP ") != NULL && strstr(strstr(text, " GXMAP ") + 1, " GXMAP ") == NULL);
    ASSERT(strstr(text, " FRAME ") != NULL);
    ASSERT(strstr(text, "# end ") != NULL);
    // a GX map holds the registers it was last given
    wl_tex_trace_gx_load(3, regs, 6);
    wl_tex_trace_gx_map(1, 3, true);
    ASSERT_EQ(1, wl_tex_trace_dump("now", false));
    snprintf(path, sizeof path, "%s/textrace-1.txt", g_dir);
    ASSERT(read_file(path, text, sizeof text) > 0u);
    ASSERT(strstr(text, " GXMAP 59 10 20 6000ff 8003 8403 123456\n") != NULL);
    ASSERT(strstr(text, " MADE ") == NULL); // (a dump of what came since the last: no life event since)
    wl_tex_trace_stop();
    ASSERT(!wl_tex_trace_active);
    PASS();
}


// ---- the writer thread (log_writer.h's engine; the log's own file discarded) ----

static struct {
    WlPlatformMutex lock, io, lines_lock;
    WlPlatformCond cond;
    WlLogWriter w;
    char ring[64u * 1024u];
    WlPlatformThread thread;
    atomic_bool gate; // a job holds the writer until it is cleared
    char lines[1u << 16];
    size_t lines_len;
} g;
static uint64_t g_stack[2048] __attribute__((aligned(32)));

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
    if (ms == WL_LOG_WAIT_FOREVER) {
        wl_platform_cond_wait(g.cond, g.lock);
    } else {
        (void)wl_platform_cond_wait_timeout(g.cond, g.lock, ms);
    }
}
static void op_signal(void *u) {
    (void)u;
    wl_platform_cond_signal(g.cond);
}
static bool op_write(void *u, const char *bytes, uint32_t n) {
    (void)u;
    (void)bytes;
    (void)n;
    return true;
}
static void op_sync(void *u) {
    (void)u;
}

// the trace's lines kept (what the log would say)
static void sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    (void)level;
    wl_platform_mutex_lock(g.lines_lock);
    int n = snprintf(g.lines + g.lines_len, sizeof g.lines - g.lines_len, "[%s] %s\n", tag, line);
    if (n > 0 && (size_t)n < sizeof g.lines - g.lines_len) {
        g.lines_len += (size_t)n;
    }
    wl_platform_mutex_unlock(g.lines_lock);
}

static void *writer_main(void *arg) {
    wl_log_writer_main(arg);
    return NULL;
}

static bool writer_start(void) {
    WlLogWriterOps ops = {NULL,      op_lock,  op_unlock, op_io_lock, op_io_unlock, op_wait,
                          op_signal, op_write, op_sync,   NULL,       NULL,         NULL};

    if (wl_platform_mutex_create(&g.lock) != WL_OK || wl_platform_mutex_create_recursive(&g.io) != WL_OK ||
        wl_platform_mutex_create(&g.lines_lock) != WL_OK || wl_platform_cond_create(&g.cond) != WL_OK ||
        wl_log_writer_init(&g.w, &ops, g.ring, sizeof g.ring) != WL_OK) {
        return false;
    }
    g.lines_len = 0;
    g.lines[0] = '\0';
    g.w.active = true;
    wl_log_writer_install(&g.w);
    wl_log_set_sink(sink, NULL);
    return wl_platform_thread_create(&g.thread, writer_main, &g.w, g_stack, sizeof g_stack, WL_THREAD_PRIO_IO) ==
           WL_OK;
}

static void writer_end(void) {
    wl_log_writer_flush(&g.w);
    wl_log_writer_stop(&g.w);
    (void)wl_platform_thread_join(g.thread, NULL);
    wl_log_set_sink(NULL, NULL);
    wl_log_writer_install(NULL);
    wl_platform_cond_destroy(g.cond);
    wl_platform_mutex_destroy(g.lines_lock);
    wl_platform_mutex_destroy(g.io);
    wl_platform_mutex_destroy(g.lock);
}

static void gate_job(void *user) {
    (void)user;
    while (atomic_load(&g.gate)) {
        wl_platform_thread_sleep_ms(1);
    }
}

// a few frames of a level's events: textures made and evicted, binds, draws; the hot ring wraps
static void play_frames(uint32_t frames, uint32_t salt) {
    for (uint32_t f = 0; f < frames; f++) {
        for (uint32_t d = 0; d < 700u; d++) {
            const uint32_t bind[7] = {0x00400000u + d * 0x1000u, 0x20201u + salt, 256u | 256u << 16,
                                      0x10000000u + d * 64u, 3u | 9u << 8, d & 7u, d + f};
            const uint32_t regs[7] = {0x10 + d, 0x20, 0x6000ff, 0x8003, 0x8403, 0x123456 + f, 0};

            if (d % 97u == 0u) {
                const uint32_t made[7] = {0x00400000u + d, 0x20201u, 64u | 64u << 16, 0x10000000u + d, 4096u, f, d};
                wl_tex_trace_event(WL_TEX_TRACE_MADE, 6, made, 7);
                wl_tex_trace_event1(WL_TEX_TRACE_FREE, 0, 0x10000000u + d * 3u);
            }
            wl_tex_trace_event(WL_TEX_TRACE_BIND, (uint8_t)(d & 3u), bind, 7);
            wl_tex_trace_gx_load(d & 7u, regs, 6);
            wl_tex_trace_gx_map(d & 7u, d & 7u, false);
            wl_tex_trace_event(WL_TEX_TRACE_DRAW, 0, NULL, 0);
        }
        wl_tex_trace_frame_end();
    }
}

// the same game's dumps: a shot's (whole), then one of what came since
static int play_script(void) {
    play_frames(3, 0);
    wl_tex_trace_request("press_01");
    play_frames(3, 1);
    return wl_tex_trace_dump("now", false);
}

// two dumps the same but for their times (the header's "us", the end line's)
static bool same_but_times(const char *a, const char *b) {
    static char ta[1u << 20], tb[1u << 20];
    char *pa, *pb;

    if (read_file(a, ta, sizeof ta) == 0u || read_file(b, tb, sizeof tb) == 0u) {
        return false;
    }
    for (char *t = ta; t != NULL; t = t == ta ? tb : NULL) {
        char *us = strstr(t, " us ");
        char *end = strstr(t, "\n# end ");
        if (us == NULL || end == NULL) {
            return false;
        }
        for (us += 4; *us >= '0' && *us <= '9'; us++) {
            *us = 'x';
        }
        end[1] = '\0';
    }
    pa = ta;
    pb = tb;
    return strcmp(pa, pb) == 0 && strlen(pa) > 100000u;
}

TEST the_writer_writes_the_same_files(void) {
    char a[400], b[400];

    snprintf(a, sizeof a, "%s/sync", g_dir);
    snprintf(b, sizeof b, "%s/writer", g_dir);
    ASSERT_EQ(0, mkdir(a, 0700));
    ASSERT_EQ(0, mkdir(b, 0700));
    // the way before (no writer: the host's own)
    ASSERT_EQ(WL_OK, wl_tex_trace_start("sd:/sync", WL_TEX_TRACE_SYNC));
    ASSERT_EQ(1, play_script());
    wl_tex_trace_stop();
    // through a writer thread
    ASSERT(writer_start());
    ASSERT_EQ(WL_OK, wl_tex_trace_start("sd:/writer", 0));
    int n = play_script();
    ASSERT(n == 1);
    wl_tex_trace_stop(); // (waits for the last one)
    writer_end();
    for (int i = 0; i <= n; i++) {
        char pa[440], pb[440];
        snprintf(pa, sizeof pa, "%s/textrace-%d.txt", a, i);
        snprintf(pb, sizeof pb, "%s/textrace-%d.txt", b, i);
        ASSERT(same_but_times(pa, pb));
    }
    ASSERT(strstr(g.lines, "sd:/writer/textrace-0.txt (shot press_01, frame 5): ") != NULL);
    ASSERT(strstr(g.lines, " us with the lock held (6224 events copied; 0 frames' ends waited for the last dump)") !=
           NULL); // (the hot ring whole, the life ring's 80)
    ASSERT(strstr(g.lines, "written by the writer thread in ") != NULL);
    ASSERT(strstr(g.lines, "on the caller") == NULL);
    // the writer's own time over the dump's events (a point after each), measured: some of it its own
    const char *own = strstr(g.lines, " in its queue (its own ");
    ASSERT(own != NULL && strstr(own, " ms, the card's ") != NULL);
    PASS();
}

// the writer held up (the card's write of a capture before it): the frames go on, the dump waits for it
TEST the_caller_does_not_wait_for_the_writer(void) {
    char dir[400], path[440];
    struct stat st;

    snprintf(dir, sizeof dir, "%s/held", g_dir);
    ASSERT_EQ(0, mkdir(dir, 0700));
    snprintf(path, sizeof path, "%s/textrace-0.txt", dir);
    ASSERT(writer_start());
    ASSERT_EQ(WL_OK, wl_tex_trace_start("sd:/held", 0));
    atomic_store(&g.gate, true);
    wl_platform_log_job(gate_job, NULL);
    play_frames(2, 0);
    wl_tex_trace_request("press_02");
    play_frames(2, 0); // (the dump copied at the second frame's end)
    ASSERT(stat(path, &st) != 0);
    wl_tex_trace_request("press_03");
    play_frames(5, 0); // (due after two: four frames' ends wait, the writer still has the last)
    ASSERT(stat(path, &st) != 0);
    atomic_store(&g.gate, false);
    wl_log_writer_flush(&g.w);
    ASSERT(stat(path, &st) == 0);
    snprintf(path, sizeof path, "%s/textrace-1.txt", dir);
    ASSERT(stat(path, &st) != 0);
    play_frames(1, 0);
    wl_tex_trace_stop();
    writer_end();
    ASSERT(stat(path, &st) == 0);
    ASSERT(strstr(g.lines, "textrace-1.txt (shot press_03, frame 10): ") != NULL);
    ASSERT(strstr(g.lines, "; 4 frames' ends waited for the last dump)") != NULL);
    ASSERT(strstr(g.lines, "; 2 dumps, ") != NULL);
    PASS();
}

SUITE(tex_trace_suite) {
    RUN_TEST(off_records_nothing);
    RUN_TEST(a_shot_is_dumped_two_frames_after);
    RUN_TEST(the_writer_writes_the_same_files);
    RUN_TEST(the_caller_does_not_wait_for_the_writer);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    const char *base = getenv("TMPDIR");

    snprintf(g_dir, sizeof g_dir, "%s/wl_textrace_XXXXXX", base != NULL ? base : "/tmp");
    if (mkdtemp(g_dir) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    wl_host_fs_set_root(WL_DEVICE_SD, g_dir); // (the trace's folder sd:/)
    if (wl_platform_fs_mount(WL_DEVICE_SD) != WL_OK) {
        return 2;
    }
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(tex_trace_suite);
    // (the dumps let go of)
    static const char *const subdirs[] = {"/sync", "/writer", "/held", ""}; // (the folder itself last)
    for (unsigned d = 0; d < 4u; d++) {
        char path[400];
        for (int i = 0; i < 4; i++) {
            snprintf(path, sizeof path, "%s%s/textrace-%d.txt", g_dir, subdirs[d], i);
            remove(path);
        }
        snprintf(path, sizeof path, "%s%s", g_dir, subdirs[d]);
        remove(path);
    }
    GREATEST_MAIN_END();
}
