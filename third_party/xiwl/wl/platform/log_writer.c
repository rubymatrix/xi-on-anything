// SPDX-License-Identifier: MIT
// The log's writer (log_writer.h): its engine (the ring, the jobs, the loop; the console's thread
// and locks are wii/log_wii.c's) and the streams over it. With no engine installed (the host), a
// job runs on the caller.
#include "wl/platform/log_writer.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/platform.h"

#define TAG "log"

static atomic_bool g_lossless = true;
static atomic_bool g_paced = true;
static WlLogWriter *_Atomic g_installed;

void wl_platform_log_pace_set(bool on) {
    atomic_store(&g_paced, on);
}

bool wl_platform_log_paced(void) {
    return atomic_load(&g_paced);
}

void wl_platform_log_lossless_set(bool on) {
    atomic_store(&g_lossless, on);
}

bool wl_platform_log_lossless(void) {
    return atomic_load(&g_lossless);
}

void wl_log_writer_install(WlLogWriter *w) {
    atomic_store(&g_installed, w);
}

void wl_platform_log_job(WlLogJobFn fn, void *user) {
    if (fn == NULL) {
        return;
    }
    WlLogWriter *w = atomic_load(&g_installed);
    if (w != NULL) {
        wl_log_writer_job(w, fn, user);
    } else {
        fn(user);
    }
}

bool wl_platform_log_job_try(WlLogJobFn fn, void *user) {
    if (fn == NULL) {
        return true;
    }
    WlLogWriter *w = atomic_load(&g_installed);
    if (w == NULL) {
        fn(user);
        return true;
    }
    return wl_log_writer_job_try(w, fn, user);
}

bool wl_platform_log_writer_active(void) {
    WlLogWriter *w = atomic_load(&g_installed);
    return w != NULL && w->active;
}

void wl_platform_log_yield(void) {
    WlLogWriter *w = atomic_load(&g_installed);
    if (w == NULL || !w->active || !atomic_load(&g_lossless)) {
        return;
    }
    w->ops.io_lock(w->ops.user);
    wl_log_writer_drain(w, wl_log_writer_sync_due(w));
    w->ops.io_unlock(w->ops.user);
}

#if !defined(__wii__)
void wl_platform_log_writer_set(bool on) {
    (void)on;
}

void wl_platform_log_ring_set(uint32_t bytes) {
    (void)bytes; // (the host has no ring: its sink writes each line)
}
#endif

// ---- the writer's processor time (log_writer.h) -----------------------------------------------

static void pace_add(WlLogPace *to, const WlLogPace *d) {
    to->own_us += d->own_us;
    to->card_us += d->card_us;
    to->away_us += d->away_us;
    to->slept_us += d->slept_us;
    to->charged_us += d->charged_us;
    to->sleeps += d->sleeps;
}

static bool on_writer(const WlLogWriter *w) {
    return w != NULL && atomic_load_explicit(&w->writer_known, memory_order_acquire) &&
           wl_platform_thread_self_id() == atomic_load_explicit(&w->writer_id, memory_order_relaxed);
}

// the gap since the last point counted (`io`: it ended a call to the card); raised and past its
// slice: the pace's sleep (the writer thread, io held, lock not)
static void pace_point(WlLogWriter *w, bool io, bool may_sleep) {
    uint64_t now = wl_platform_time_us();
    WlLogPace d = {0};
    if (w->pace_last_us != 0u && now > w->pace_last_us) {
        uint64_t gap = now - w->pace_last_us;
        uint64_t end = w->pace_card_end_us;
        if (gap < WL_LOG_PACE_GAP_US) {
            d.own_us = gap;
            d.charged_us = gap;
        } else if (io && end > w->pace_last_us && end <= now) {
            // the card's until its last answer; then its own, or away when it waited for the processor
            d.card_us = end - w->pace_last_us;
            uint64_t rest = now - end;
            if (rest < WL_LOG_PACE_GAP_US) {
                d.own_us = rest;
            } else {
                d.away_us = rest;
            }
            // (the card's wait is the game's; libfat's work around it not)
            d.charged_us = (d.card_us < WL_LOG_PACE_GAP_US ? d.card_us : WL_LOG_PACE_GAP_US) + rest;
        } else {
            d.away_us = gap; // (no answer of the card's in it: preempted, or a long stretch of work)
            d.charged_us = gap;
        }
        if (!w->raised) {
            d.charged_us = 0; // (below the game: it took nothing from it)
        }
    }
    w->pace_last_us = now;
    w->pace_card_end_us = 0;
    if (w->raised) {
        w->pace_slice_us += d.charged_us;
        if (may_sleep && w->pace_slice_us >= WL_LOG_PACE_RUN_US) {
            if (w->ops.sleep != NULL) {
                w->ops.sleep(w->ops.user, WL_LOG_PACE_SLEEP_MS);
            } else {
                wl_platform_thread_sleep_ms(WL_LOG_PACE_SLEEP_MS);
            }
            uint64_t after = wl_platform_time_us();
            d.slept_us = after - now;
            d.sleeps = 1;
            w->pace_slice_us = 0;
            w->pace_last_us = after;
        }
    }
    pace_add(&w->pace_job, &d);
    pace_add(&w->pace_total, &d);
}

void wl_platform_log_pace_point(void) {
    WlLogWriter *w = atomic_load(&g_installed);
    if (on_writer(w)) {
        pace_point(w, false, true);
    }
}

void wl_platform_log_pace_io(void) {
    WlLogWriter *w = atomic_load(&g_installed);
    if (on_writer(w)) {
        pace_point(w, true, true);
    }
}

void wl_platform_log_pace_card(uint64_t end_us) {
    WlLogWriter *w = atomic_load(&g_installed);
    if (on_writer(w)) {
        w->pace_card_end_us = end_us;
    }
}

WlLogPace wl_platform_log_pace_job(void) {
    WlLogWriter *w = atomic_load(&g_installed);
    WlLogPace none = {0};
    return on_writer(w) ? w->pace_job : none;
}

// the engine's own points: the writer's alone (a flush on another thread is not paced)
static void writer_point(WlLogWriter *w, bool io) {
    if (on_writer(w)) {
        pace_point(w, io, true);
    }
}

// ---- the engine -------------------------------------------------------------------------------

static uint32_t ms_since(uint64_t us) {
    return (uint32_t)((wl_platform_time_us() - us) / 1000u);
}

WlResult wl_log_writer_init(WlLogWriter *w, const WlLogWriterOps *ops, void *ring, uint32_t ring_bytes) {
    if (w == NULL || ops == NULL || ops->lock == NULL || ops->unlock == NULL || ops->io_lock == NULL ||
        ops->io_unlock == NULL || ops->wait == NULL || ops->signal == NULL || ops->write == NULL ||
        ops->sync == NULL) {
        return WL_ERR_ARG;
    }
    memset(w, 0, sizeof *w);
    WlResult r = wl_log_ring_init(&w->ring, ring, ring_bytes);
    if (r != WL_OK) {
        return r;
    }
    w->ops = *ops;
    w->synced_us = wl_platform_time_us(); // (the first lines wait their time too)
    w->status_us = w->synced_us;
    w->pace_said_us = w->synced_us;
    return WL_OK;
}

static uint64_t line_hash(const char *text, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325ull; // FNV-1a
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ (uint8_t)text[i]) * 0x100000001b3ull;
    }
    return h;
}

WlResult wl_log_writer_ring_grow(WlLogWriter *w, void *ring, uint32_t ring_bytes) {
    if (w == NULL) {
        return WL_ERR_ARG;
    }
    w->ops.lock(w->ops.user);
    WlResult r = wl_log_ring_move(&w->ring, ring, ring_bytes);
    if (r == WL_OK) {
        w->newest_kept = true;
    }
    w->ops.unlock(w->ops.user);
    return r;
}

static void ring_put(WlLogWriter *w, const char *text, uint32_t len) {
    if (w->waiting_us == 0u) {
        w->waiting_us = wl_platform_time_us(); // (the first line of a backlog)
    }
    if (w->newest_kept) {
        (void)wl_log_ring_put_newest(&w->ring, text, len);
    } else {
        (void)wl_log_ring_put(&w->ring, text, len);
    }
    uint32_t used = wl_log_ring_used(&w->ring);
    w->stat.ring_max = used > w->stat.ring_max ? used : w->stat.ring_max;
}

// the end of a run of identical lines: its count, when some were not written (lock held)
static void fold_end(WlLogWriter *w) {
    if (w->repeats + 1u > WL_LOG_REPEATS_SHOWN) {
        char line[96];
        int n = snprintf(line, sizeof line, "[I][log] the line above %u more times (identical lines counted, not written)",
                         (unsigned)(w->repeats + 1u - WL_LOG_REPEATS_SHOWN));
        if (n > 0) {
            ring_put(w, line, (uint32_t)n);
        }
    }
    w->repeats = 0;
    w->last_len = 0;
}

bool wl_log_writer_put_locked(WlLogWriter *w, const char *text, uint32_t len) {
    if (atomic_load(&g_lossless) && len > 0u) {
        uint64_t h = line_hash(text, len);
        if (len == w->last_len && h == w->last_hash) {
            w->repeats++;
            if (w->repeats + 1u > WL_LOG_REPEATS_SHOWN) {
                w->folded++;
                return false;
            }
        } else {
            fold_end(w);
            w->last_hash = h;
            w->last_len = len;
        }
    }
    ring_put(w, text, len);
    if (!w->active || w->woken) {
        return false;
    }
    // the first line into an empty ring (its sync is due in 2 s at most) or a full one
    uint32_t used = wl_log_ring_used(&w->ring);
    bool wake = used == len + 1u || used >= WL_LOG_WAKE_BYTES;
    w->woken = wake;
    return wake;
}

bool wl_log_writer_sync_due(const WlLogWriter *w) {
    return wl_platform_time_us() - w->synced_us >= (uint64_t)WL_LOG_SYNC_MS * 1000u;
}

// the file's bytes (io held)
static void file_write(WlLogWriter *w, const char *bytes, uint32_t n) {
    if (!w->file_gone && !w->ops.write(w->ops.user, bytes, n)) {
        w->file_gone = true; // card removed or full: stop logging to SD
    }
    w->stat.bytes += n;
    w->dirty = true;
}

void wl_log_writer_drain(WlLogWriter *w, bool sync) {
    for (;;) {
        w->ops.lock(w->ops.user);
        uint32_t n = wl_log_ring_take(&w->ring, w->out, sizeof w->out);
        // lines that gave way since the last take were older than these and newer than those
        // written: the place of the gap
        uint32_t lost = w->newest_kept && n != 0u ? w->ring.dropped - w->gap_said : 0u;
        w->gap_said += lost;
        uint64_t since = 0;
        if (n != 0u && wl_log_ring_used(&w->ring) == 0u) {
            since = w->waiting_us; // (the backlog ends with this write)
            w->waiting_us = 0;
        }
        uint32_t cap = w->ring.cap;
        w->ops.unlock(w->ops.user);
        if (n == 0u) {
            break;
        }
        if (lost != 0u) {
            char line[160];
            int k = snprintf(line, sizeof line,
                             "[W][log] %u lines lost here: the file's ring of %u KB was full (the oldest gave way)\n",
                             (unsigned)lost, (unsigned)(cap / 1024u));
            if (k > 0) {
                file_write(w, line, (uint32_t)k < sizeof line ? (uint32_t)k : (uint32_t)sizeof line - 1u);
            }
        }
        file_write(w, w->out, n);
        writer_point(w, true);
        if (since != 0u) {
            uint32_t ms = ms_since(since);
            w->ops.lock(w->ops.user);
            w->stat.wait_ms_max = ms > w->stat.wait_ms_max ? ms : w->stat.wait_ms_max;
            w->ops.unlock(w->ops.user);
        }
    }
    if (sync) {
        if (!w->file_gone && w->dirty) {
            writer_point(w, false);
            uint64_t t0 = wl_platform_time_us();
            w->ops.sync(w->ops.user);
            writer_point(w, true);
            uint32_t ms = ms_since(t0);
            w->stat.sync_ms_max = ms > w->stat.sync_ms_max ? ms : w->stat.sync_ms_max;
            w->stat.syncs++;
        }
        w->dirty = false;
        w->synced_us = wl_platform_time_us();
    }
}

// The queued jobs, in order; the lossless log writes the lines waiting before each (io held).
static void run_jobs(WlLogWriter *w) {
    bool lossless = atomic_load(&g_lossless);
    for (;;) {
        w->ops.lock(w->ops.user);
        if (w->job_head == w->job_tail) {
            w->ops.unlock(w->ops.user);
            return;
        }
        WlLogJobFn fn = w->jobs[w->job_head % WL_LOG_JOBS].fn;
        void *user = w->jobs[w->job_head % WL_LOG_JOBS].user;
        w->job_head++;
        w->ops.unlock(w->ops.user);
        if (lossless) {
            wl_log_writer_drain(w, wl_log_writer_sync_due(w));
        }
        bool mine = on_writer(w);
        if (mine) {
            pace_point(w, false, true);
            memset(&w->pace_job, 0, sizeof w->pace_job);
        }
        uint64_t t0 = wl_platform_time_us();
        fn(user);
        if (mine) {
            pace_point(w, false, true);
        }
        uint32_t ms = ms_since(t0);
        if (ms >= w->stat.job_ms_max) {
            w->stat.job_ms_max = ms;
            if (mine) {
                w->pace_longest = w->pace_job;
            }
        }
        w->stat.jobs++;
    }
}

// the job into the writer's queue, when it runs and has room
static bool job_queue(WlLogWriter *w, WlLogJobFn fn, void *user) {
    w->ops.lock(w->ops.user);
    bool queued = w->job_tail - w->job_head < WL_LOG_JOBS;
    if (queued) {
        w->jobs[w->job_tail % WL_LOG_JOBS].fn = fn;
        w->jobs[w->job_tail % WL_LOG_JOBS].user = user;
        w->job_tail++;
        w->woken = true;
    }
    w->ops.unlock(w->ops.user);
    if (queued) {
        w->ops.signal(w->ops.user);
    }
    return queued;
}

bool wl_log_writer_job_try(WlLogWriter *w, WlLogJobFn fn, void *user) {
    if (fn == NULL) {
        return true;
    }
    if (w->active) {
        return job_queue(w, fn, user);
    }
    wl_log_writer_job(w, fn, user); // (no writer: on the caller, as every job)
    return true;
}

void wl_log_writer_job(WlLogWriter *w, WlLogJobFn fn, void *user) {
    if (fn == NULL) {
        return;
    }
    if (w->active && job_queue(w, fn, user)) {
        return;
    }
    // here: the jobs before it first (a stream's chunks stay in order)
    w->ops.io_lock(w->ops.user);
    run_jobs(w);
    fn(user);
    w->ops.io_unlock(w->ops.user);
}

static unsigned ms_of(uint64_t us) {
    return (unsigned)((us + 500u) / 1000u);
}

// after the status line: the writer's processor time since the last (log_writer.h)
static void pace_status(WlLogWriter *w) {
    if (!atomic_load(&w->writer_known)) {
        return; // (no writer thread: the jobs ran on their callers)
    }
    w->ops.io_lock(w->ops.user); // (the writer's counters: the final status runs on another thread)
    uint64_t now = wl_platform_time_us();
    const WlLogPace *t = &w->pace_total, *p = &w->pace_said, *l = &w->pace_longest;
    uint64_t window = now - w->pace_said_us, charged = t->charged_us - p->charged_us;
    WL_LOG_I(TAG, "log writer: in %u ms, its own %u ms, the card's %u ms, away %u ms (preempted), %u sleeps %u ms; "
                  "%s, it took at most %u ms from the game (%u.%u%%); the longest job: own %u ms, card %u ms, away %u "
                  "ms, slept %u ms",
             ms_of(window), ms_of(t->own_us - p->own_us), ms_of(t->card_us - p->card_us),
             ms_of(t->away_us - p->away_us), (unsigned)(t->sleeps - p->sleeps), ms_of(t->slept_us - p->slept_us),
             w->raised ? "raised" : "at its own priority", ms_of(charged),
             (unsigned)(window != 0u ? charged * 100u / window : 0u),
             (unsigned)(window != 0u ? charged * 1000u / window % 10u : 0u), ms_of(l->own_us), ms_of(l->card_us),
             ms_of(l->away_us), ms_of(l->slept_us));
    w->pace_said = *t;
    w->pace_said_us = now;
    w->ops.io_unlock(w->ops.user);
}

// every WL_LOG_STATUS_MS (or `force`): the lines, the drops and the writer's own writes
static void status(WlLogWriter *w, bool force) {
    if (!force && wl_platform_time_us() - w->status_us < (uint64_t)WL_LOG_STATUS_MS * 1000u) {
        return;
    }
    w->status_us = wl_platform_time_us();
    if (w->file_gone) {
        return;
    }
    w->ops.lock(w->ops.user);
    uint32_t lines = w->ring.lines, dropped = w->ring.dropped, folded = w->folded, ring_max = w->stat.ring_max;
    uint32_t wait_ms = w->stat.wait_ms_max, cap = w->ring.cap;
    bool newest = w->newest_kept;
    w->ops.unlock(w->ops.user);
    uint32_t jobs = w->stat.jobs;
    if (!force && lines == w->lines_said && jobs == w->jobs_said) {
        return;
    }
    WL_LOG_I(TAG, "log: %u lines, %u dropped, %u folded, written by the writer thread (%u KB, %u syncs, the longest "
                  "%u ms; %u jobs, the longest %u ms; the ring at most %u of %u KB, its lines waited at most %u ms)",
             (unsigned)lines, (unsigned)dropped, (unsigned)folded, (unsigned)(w->stat.bytes / 1024u),
             (unsigned)w->stat.syncs, (unsigned)w->stat.sync_ms_max, (unsigned)jobs, (unsigned)w->stat.job_ms_max,
             (unsigned)((ring_max + 1023u) / 1024u), (unsigned)(cap / 1024u), (unsigned)wait_ms);
    if (dropped != w->dropped_said) {
        WL_LOG_W(TAG, "log: %u lines dropped since the last count (the file's ring of %u KB was full%s)",
                 (unsigned)(dropped - w->dropped_said), (unsigned)(cap / 1024u),
                 newest ? ": the oldest gave way" : "");
    }
    w->ops.lock(w->ops.user);
    w->lines_said = w->ring.lines; // (its own lines are not news)
    w->ops.unlock(w->ops.user);
    w->dropped_said = dropped;
    w->jobs_said = jobs;
    pace_status(w);
}

// raised (paced) or at its own priority as set (the writer thread): before it waits, since a writer
// below a busy game is not even woken (card 32: 28 s in the queue), and as it wakes
static void raise_as_set(WlLogWriter *w) {
    bool raise = atomic_load(&g_paced) && w->ops.raise != NULL;
    if (raise != w->raised) {
        w->ops.raise(w->ops.user, raise);
        w->raised = raise;
    }
}

void wl_log_writer_main(WlLogWriter *w) {
    atomic_store_explicit(&w->writer_id, wl_platform_thread_self_id(), memory_order_relaxed);
    atomic_store_explicit(&w->writer_known, true, memory_order_release);
    for (;;) {
        raise_as_set(w);
        // asleep until a job, a full ring or the sync's time: nothing runs while nothing is logged
        w->ops.lock(w->ops.user);
        for (;;) {
            if (w->stop) {
                w->ops.unlock(w->ops.user);
                return;
            }
            uint32_t used = wl_log_ring_used(&w->ring);
            if (w->active && (w->job_head != w->job_tail || used >= WL_LOG_WAKE_BYTES)) {
                break;
            }
            w->woken = false;
            if (!w->active || (used == 0u && !w->dirty)) {
                w->ops.wait(w->ops.user, WL_LOG_WAIT_FOREVER);
                continue;
            }
            uint64_t since = wl_platform_time_us() - w->synced_us, due = (uint64_t)WL_LOG_SYNC_MS * 1000u;
            if (since >= due) {
                break;
            }
            w->ops.wait(w->ops.user, (uint32_t)((due - since) / 1000u) + 1u);
        }
        w->woken = true; // (the lines logged while it writes need not wake it)
        w->ops.unlock(w->ops.user);
        raise_as_set(w);
        w->ops.io_lock(w->ops.user);
        w->pace_last_us = wl_platform_time_us(); // (awake: its time counted from here)
        if (w->pace_last_us - w->pace_idle_us >= (uint64_t)WL_LOG_PACE_SLEEP_MS * 1000u) {
            w->pace_slice_us = 0; // (it waited as long as a pace's sleep: the game had its time)
        }
        run_jobs(w);
        wl_log_writer_drain(w, wl_log_writer_sync_due(w));
        w->ops.lock(w->ops.user);
        w->woken = false;
        w->ops.unlock(w->ops.user);
        status(w, false);
        pace_point(w, false, false);
        w->pace_last_us = 0; // (its wait is not its time)
        w->pace_idle_us = wl_platform_time_us();
        w->ops.io_unlock(w->ops.user);
    }
}

void wl_log_writer_stop(WlLogWriter *w) {
    w->ops.lock(w->ops.user);
    w->stop = true;
    w->ops.unlock(w->ops.user);
    w->ops.signal(w->ops.user);
}

void wl_log_writer_flush(WlLogWriter *w) {
    w->ops.io_lock(w->ops.user);
    w->ops.lock(w->ops.user);
    fold_end(w);
    w->ops.unlock(w->ops.user);
    run_jobs(w);
    wl_log_writer_drain(w, true);
    w->ops.io_unlock(w->ops.user);
}

void wl_log_writer_final(WlLogWriter *w) {
    wl_log_writer_flush(w);
    status(w, true);
    wl_log_writer_flush(w);
}

// ---- the streams ------------------------------------------------------------------------------

struct WlLogStream {
    struct WlPlatformFile *file;
    uint8_t *chunk; // the piece being filled (after its header)
    uint32_t fill;
    atomic_uint queued; // bytes handed to the writer and not yet written
    atomic_uint busy;   // the pool's chunks with the writer (bit i: pool[i])
    atomic_bool failed;
    bool bounded;       // the pool (wl_platform_log_lossless at the open)
    bool pool_capped;   // the heap refused a chunk: the pool stays at its size
    uint32_t pooled;
    uint8_t *pool[WL_LOG_STREAM_CHUNKS];
    uint32_t waits;     // chunks waited for at the cap
    uint64_t wait_us;
    WlResult error;
    uint64_t bytes;
    uint64_t start_us;
    WlLogPace pace; // the writer's time in its pieces' jobs (log_writer.h, "The writer's processor time")
    char path[WL_FS_PATH_MAX];
};

// a chunk handed to the writer: this header, then its bytes
typedef struct {
    WlLogStream *stream;
    uint32_t bytes;
    int32_t slot; // pool[slot] (given back after its write), or -1: freed after its write
} StreamPiece;

static uint8_t *chunk_new(void) {
    StreamPiece *p = malloc(sizeof(StreamPiece) + WL_LOG_STREAM_CHUNK);
    if (p == NULL) {
        return NULL;
    }
    p->slot = -1;
    return (uint8_t *)(p + 1);
}

static StreamPiece *piece_of(uint8_t *chunk) {
    return (StreamPiece *)chunk - 1;
}

// (the writer) one chunk into the file
static void piece_write(void *user) {
    StreamPiece *p = user;
    WlLogStream *s = p->stream;
    if (!atomic_load(&s->failed)) {
        WlLogWriter *w = atomic_load(&g_installed);
        WlResult r = w != NULL && w->ops.file_write != NULL ? w->ops.file_write(w->ops.user, s->file, p + 1, p->bytes)
                                                            : wl_platform_fs_write(s->file, p + 1, p->bytes);
        wl_platform_log_pace_io();
        if (r != WL_OK) {
            s->error = r;
            atomic_store(&s->failed, true);
        }
    }
    WlLogPace d = wl_platform_log_pace_job();
    pace_add(&s->pace, &d);
    uint32_t bytes = p->bytes;
    if (p->slot >= 0) {
        atomic_fetch_and(&s->busy, ~(1u << (uint32_t)p->slot)); // (the chunk is the stream's again)
    } else {
        free(p);
    }
    atomic_fetch_sub(&s->queued, bytes);
}

// (the writer) the file closed, the stream let go
static void stream_end(void *user) {
    WlLogStream *s = user;
    wl_platform_fs_close(s->file);
    wl_platform_log_pace_io();
    WlLogPace d = wl_platform_log_pace_job();
    pace_add(&s->pace, &d);
    uint64_t ms = (wl_platform_time_us() - s->start_us) / 1000u;
    if (atomic_load(&s->failed)) {
        WL_LOG_E(TAG, "%s: a write failed (%s) after %u KB", s->path, wl_result_name(s->error),
                 (unsigned)(s->bytes / 1024u));
    } else if (s->bounded) {
        WL_LOG_I(TAG,
                 "%s written %s(%u KB, %u ms from its first byte; %u chunks of %u KB, %u waits for one, %u ms; the "
                 "writer's own %u ms, the card's %u ms, away %u ms, asleep %u ms)",
                 s->path, wl_platform_log_writer_active() ? "by the writer thread " : "", (unsigned)(s->bytes / 1024u),
                 (unsigned)ms, (unsigned)s->pooled, WL_LOG_STREAM_CHUNK / 1024u, (unsigned)s->waits,
                 (unsigned)(s->wait_us / 1000u), ms_of(s->pace.own_us), ms_of(s->pace.card_us),
                 ms_of(s->pace.away_us), ms_of(s->pace.slept_us));
    } else {
        WL_LOG_I(TAG, "%s written %s(%u KB, %u ms from its first byte)", s->path,
                 wl_platform_log_writer_active() ? "by the writer thread " : "", (unsigned)(s->bytes / 1024u),
                 (unsigned)ms);
    }
    for (uint32_t i = 0; i < s->pooled; i++) {
        free(piece_of(s->pool[i]));
    }
    free(s);
}

// a chunk of the pool the writer is not holding; one more from the heap while the pool is below
// its size; else a wait for the writer to give one back. NULL: the heap had none, and none is out.
static uint8_t *pool_take(WlLogStream *s) {
    uint64_t t0 = 0;
    for (;;) {
        uint32_t busy = atomic_load(&s->busy);
        for (uint32_t i = 0; i < s->pooled; i++) {
            if ((busy & (1u << i)) == 0u) {
                if (t0 != 0u) {
                    s->wait_us += wl_platform_time_us() - t0;
                }
                return s->pool[i];
            }
        }
        if (s->pooled < WL_LOG_STREAM_CHUNKS && !s->pool_capped) {
            uint8_t *c = chunk_new();
            if (c != NULL) {
                piece_of(c)->slot = (int32_t)s->pooled;
                s->pool[s->pooled++] = c;
                return c;
            }
            s->pool_capped = true; // (asked once: the heap's failure is not repeated every 2 ms)
            if (s->pooled == 0u) {
                return NULL;
            }
            continue;
        }
        if (t0 == 0u) {
            t0 = wl_platform_time_us();
            s->waits++;
        }
        wl_platform_thread_sleep_ms(1); // (the writer, below every thread, runs meanwhile)
    }
}

WlLogStream *wl_platform_log_stream_open(const char *path) {
    WlLogStream *s = calloc(1, sizeof *s);
    if (s == NULL || path == NULL || strlen(path) >= sizeof s->path) {
        free(s);
        return NULL;
    }
    s->bounded = wl_platform_log_lossless();
    s->chunk = s->bounded ? pool_take(s) : chunk_new();
    if (s->chunk == NULL || wl_platform_fs_open(path, WL_FILE_WRITE_NEW, &s->file) != WL_OK) {
        if (s->chunk != NULL) {
            free(piece_of(s->chunk));
        }
        free(s);
        return NULL;
    }
    memcpy(s->path, path, strlen(path) + 1u);
    s->start_us = wl_platform_time_us();
    atomic_init(&s->queued, 0u);
    atomic_init(&s->busy, 0u);
    atomic_init(&s->failed, false);
    return s;
}

// the full (or last) chunk to the writer
static void stream_hand(WlLogStream *s) {
    StreamPiece *p = piece_of(s->chunk);
    p->stream = s;
    p->bytes = s->fill;
    s->chunk = NULL;
    s->fill = 0;
    atomic_fetch_add(&s->queued, p->bytes);
    if (p->slot >= 0) {
        atomic_fetch_or(&s->busy, 1u << (uint32_t)p->slot);
    }
    wl_platform_log_job(piece_write, p);
}

// the way before 2026-10-27: a new chunk from the heap, the backlog bounded at
// WL_LOG_STREAM_QUEUED, a refused chunk asked for again every 2 ms
static uint8_t *chunk_old(WlLogStream *s) {
    while (atomic_load(&s->queued) > WL_LOG_STREAM_QUEUED) {
        wl_platform_thread_sleep_ms(2);
    }
    uint8_t *c = chunk_new();
    while (c == NULL && atomic_load(&s->queued) > 0u) {
        wl_platform_thread_sleep_ms(2); // (the queued chunks give their memory back)
        c = chunk_new();
    }
    return c;
}

WlResult wl_platform_log_stream_write(WlLogStream *stream, const void *data, uint32_t bytes) {
    WlLogStream *s = stream;
    const uint8_t *src = data;
    if (s == NULL || (data == NULL && bytes > 0u)) {
        return WL_ERR_ARG;
    }
    while (bytes > 0u) {
        if (atomic_load(&s->failed)) {
            return s->error != WL_OK ? s->error : WL_ERR_IO;
        }
        if (s->chunk == NULL) {
            s->chunk = s->bounded ? pool_take(s) : chunk_old(s);
            if (s->chunk == NULL) {
                s->error = WL_ERR_NOMEM;
                atomic_store(&s->failed, true);
                return WL_ERR_NOMEM;
            }
        }
        uint32_t n = WL_LOG_STREAM_CHUNK - s->fill < bytes ? WL_LOG_STREAM_CHUNK - s->fill : bytes;
        memcpy(s->chunk + s->fill, src, n); // (a guest page without a frame faults in here)
        s->fill += n;
        s->bytes += n;
        src += n;
        bytes -= n;
        if (s->fill == WL_LOG_STREAM_CHUNK) {
            stream_hand(s);
        }
    }
    return WL_OK;
}

void wl_platform_log_stream_close(WlLogStream *stream) {
    if (stream == NULL) {
        return;
    }
    if (stream->chunk != NULL && stream->fill > 0u) {
        stream_hand(stream);
    } else if (stream->chunk != NULL) {
        if (piece_of(stream->chunk)->slot < 0) {
            free(piece_of(stream->chunk));
        }
        stream->chunk = NULL;
    }
    wl_platform_log_job(stream_end, stream);
}
