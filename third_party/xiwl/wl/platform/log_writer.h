// SPDX-License-Identifier: MIT
// The log's writer thread (wii/log_wii.c): every write to the SD card a diagnostic makes, off the
// thread that asked. A write to the card costs tens to hundreds of milliseconds (IOS does the
// transfer; the processor idles meanwhile), and the thread that logs or takes a picture is usually
// the game's, holding the guest lock: card 28's logs had it blocked a second and more at each
// picture, with the guest's interrupts held off all that time, and for a sync of the log every 2 s.
// The writer is an LWP thread of the lowest priority but one, raised just above the game's and paced
// while it works ("The writer's processor time" below): the log's lines go into a ring it empties (log_ring.h: a
// line that does not fit is dropped and counted, the logging thread never waits), and the files of
// pictures, captures and dumps are handed to it as jobs and buffers. Only the writer syncs the log
// to the card (every 2 s); wl_platform_log_flush (the stop screens, wl_platform_exit, a guest
// crash) still writes everything, the queued jobs too, on the calling thread, before it returns.
// A CPU exception's report still writes nothing to the card (platform.h).
//
// The host has no writer: a job runs on the caller, at once. The console's writer off
// (wl_platform_log_writer_set(false); the title folder's "syncwriteold") is the old way: the
// logging thread writes the log, and a job runs on the thread that hands it.
#pragma once

#include <stdatomic.h>

#include "wl/base/base.h"
#include "wl/platform/log_ring.h"

struct WlPlatformFile;

typedef void (*WlLogJobFn)(void *user);
// Runs fn(user) on the writer thread after the jobs handed before it, in order. The host, the
// writer off, or its queue full (the jobs before it are run first, here): on the caller, now.
void wl_platform_log_job(WlLogJobFn fn, void *user);
// The same, but never on the caller while the writer runs: false, and nothing run, when its queue is full (a stream of
// pictures that drops a frame rather than wait for the card: xbox/runtime/shotstream.h). The host or the writer off:
// run now, true.
bool wl_platform_log_job_try(WlLogJobFn fn, void *user);
// The writer on (the default) or off. Console only; set it once, early (boot.c).
void wl_platform_log_writer_set(bool on);
// The writer runs the jobs (false on the host).
bool wl_platform_log_writer_active(void);

// A file written in pieces off the calling thread (a GPU capture, a RAM dump): the bytes are
// copied on the caller (a guest page without a frame faults in there, not inside the card's
// driver) into chunks of WL_LOG_STREAM_CHUNK bytes, each handed to the writer as a job when full.
// A stream owns at most WL_LOG_STREAM_CHUNKS chunks (256 KB), taken from the heap as it needs
// them and used again as the writer gives them back: a write that finds them all with the writer
// waits there for one (counted, and said at the close), so a stream never holds more of the heap,
// and when the heap has no chunk for it, it goes on with those it has (one failed request, not one
// every 2 ms). The way before 2026-10-27 (wl_platform_log_lossless_set(false)): a new chunk from
// the heap for each piece, up to WL_LOG_STREAM_QUEUED bytes waiting, and a chunk the heap refuses
// asked for again every 2 ms (card 30: 6248 "malloc(65544) failed" lines).
#define WL_LOG_STREAM_CHUNK (64u * 1024u)
#define WL_LOG_STREAM_CHUNKS 4u
#define WL_LOG_STREAM_QUEUED (2u * 1024u * 1024u)
typedef struct WlLogStream WlLogStream;
// Makes the file (WL_FILE_WRITE_NEW, on the caller). NULL: it cannot be made, or no memory.
WlLogStream *wl_platform_log_stream_open(const char *path);
// WL_ERR_NOMEM (no chunk), or the first failed write's error: the stream writes nothing more.
WlResult wl_platform_log_stream_write(WlLogStream *stream, const void *data, uint32_t bytes);
// Hands the last chunk and the close to the writer and lets go of the stream (NULL: nothing).
// The writer logs "<path> written by the writer thread" with its size and time, or what failed.
void wl_platform_log_stream_close(WlLogStream *stream);

// From inside a long job (one that writes a file in several calls): the log's lines waiting are
// written out first (the writer's job holds the file's lock already). Elsewhere it waits for the
// writer's job in progress, so only a job calls it. Nothing on the host or with no writer.
void wl_platform_log_yield(void);

// The lossless log (the default): the writer writes the log's lines before each job, a stream's
// chunks are bounded (above), a run of identical lines and a repeated heap failure are counted
// instead of written each time (the first WL_LOG_REPEATS_SHOWN, then a count). Off (the title
// folder's "logwriterold"): as before 2026-10-27. Set it once, early (boot.c).
#define WL_LOG_REPEATS_SHOWN 3u
void wl_platform_log_lossless_set(bool on);
bool wl_platform_log_lossless(void);

// The log's ring for a stalled card. Card 31 dropped 686 lines, the script's "finished" among them:
// the writer sat 58 s in one textrace dump and 56 s in one sync of the log (the card's own stall),
// and the file's ring of 64 KB, about 25 s of the run's lines, filled. No other path reaches a card
// that is not answering, so the lines wait in memory: wl_platform_log_ring_set moves the ring into
// `bytes` of its own (a power of two; the heap's, had once at the start, before the guest's frames
// take the rest: the frames come out that much smaller), WL_LOG_RING_BYTES holding ~2800 of card
// 31's lines (92 bytes on average), ~2 minutes at its 2.2 KB/s and a 20 s stall at 13 KB/s (cards 32-39,
// with the 1 MB ring: at most 44 KB used, the longest backlog 2.1 s; WL_LOG_RING_BYTES_OLD, the 1 MB of
// 2026-10-28 that holds ~11000 lines and a 75 s stall at 13 KB/s: the title folder's "logring1m"). A ring
// the heap cannot give is asked for at half the size, down to 128 KB; none: the ring stays. From
// then on the ring keeps the newest lines: a line that finds it full makes the oldest give way
// (counted as dropped), never itself, so a run's last lines (the script's end, the census, the
// exit's) are always there for the final flush, which waits for the writer's job in progress, and
// the file says where lines were lost ("N lines lost here ..."). Its census row is "log ring".
// The host (no writer): nothing. Off (the title folder's "logringold"): not called, the ring of 64
// KB that drops the newest lines, as before 2026-10-28. Call it once, after wl_platform_log_init.
#define WL_LOG_RING_BYTES (256u * 1024u)
#define WL_LOG_RING_BYTES_OLD (1024u * 1024u)
void wl_platform_log_ring_set(uint32_t bytes);

// ---- The writer's processor time --------------------------------------------------------------
// Card 32: a textrace dump of 154 KB took 61 s after 28 s in the queue, one sync of the log 52 s and
// one job 128 s, while the card's own commands were fast (writes of 1 sector 5.4 ms) and raised
// above the game (fs.h, "The card's calls raised"). The writer ran at LWP priority 8, under the
// game's 64, on a console the game keeps busy: the work between the card's calls (the dump's
// formatting, libfat's and newlib's copies, the loop itself) waited for a gap in the game's, and
// even a wake waited for one. So the writer measures its own time: between two pace points
// (wl_platform_log_pace_point, after each piece of work; _io, after each call to the card) a gap
// under WL_LOG_PACE_GAP_US is its own processor time; a longer gap that ended a call to the card is
// the card's up to the card's last answer (wl_platform_log_pace_card: fs_wii.c's transfer, raised,
// stamps it), and after it its own or, a long while, away; any other long gap is time away
// (preempted: the processor was the game's). Each
// job's own, card and away times are said by the job (a dump's line, a stream's), and the totals
// and the longest job's every WL_LOG_STATUS_MS, after the status line ("log writer: ...").
// Paced (the default): the writer thread runs just above the game (ops.raise; the console: LWP 65,
// the card's calls' priority), asleep while it has nothing to do, and after each
// WL_LOG_PACE_RUN_US of work it sleeps WL_LOG_PACE_SLEEP_MS, so while it works the game keeps at
// least 80% of the processor (what a gap charges: its own time, a long gap away whole, a call to
// the card WL_LOG_PACE_GAP_US at most: the card's wait is the game's time). What the raised writer
// took from the game, at most, is said as "took at most N ms from the game". A job run on another
// thread (the host, a flush, a full queue) is not paced. Off (the title folder's "writercpuold",
// WL_XB_WRITERCPUOLD on the host): the writer at its own priority (8) and never asleep in a job,
// as before 2026-10-28; the times are still measured and said.
#define WL_LOG_PACE_GAP_US 1000u   // a gap between points under this: the writer ran the while
#define WL_LOG_PACE_RUN_US 2000u   // raised: this much charged, then
#define WL_LOG_PACE_SLEEP_MS 8u    // a sleep this long (the game's 8 ms of every 10)
typedef struct WlLogPace {
    uint64_t own_us;     // the gaps under WL_LOG_PACE_GAP_US: the writer's own processor time
    uint64_t card_us;    // the long gaps that ended a call to the card
    uint64_t away_us;    // the other long gaps: off the processor (preempted)
    uint64_t slept_us;   // the pace's sleeps
    uint64_t charged_us; // raised: what the game gave up at most (the pace's charge)
    uint32_t sleeps;
} WlLogPace;
void wl_platform_log_pace_set(bool on);
bool wl_platform_log_paced(void);
// The writer's job between two pieces of its own work (an event formatted); _io just after a call
// to the card returned. Raised and past WL_LOG_PACE_RUN_US: sleeps here. Nothing on another thread.
void wl_platform_log_pace_point(void);
void wl_platform_log_pace_io(void);
// The card answered the writer's transfer at `end_us` (wl_platform_time_us; fs_wii.c, on the
// transfer's thread, raised: before it can wait for the processor). Nothing on another thread.
void wl_platform_log_pace_card(uint64_t end_us);
// The writer's job in progress so far (zeros on another thread: the job is not the writer's).
WlLogPace wl_platform_log_pace_job(void);

// ---- The writer's engine ---------------------------------------------------------------------
// The part of the console's writer (wii/log_wii.c) that needs no libogc, so that the host and the
// big-endian build test it against a slow fake card (tests/platform/test_platform_log_writer.c):
// the file's ring (log_ring.h), the queue of jobs and the writer thread's loop. The platform gives
// it its locks, its wait and the file (WlLogWriterOps) and the thread that runs
// wl_log_writer_main. Card 30: 17109 of 45.8k lines dropped while the writer ran queues of capture
// pieces back to back (the longest job 31.5 s) and the heap's failures flooded the ring; the
// writer now empties the ring before each job, so a line waits for one job's write at most.
typedef struct WlLogWriterOps {
    void *user;
    void (*lock)(void *user); // the ring and the queue: only copies run under it
    void (*unlock)(void *user);
    void (*io_lock)(void *user); // recursive: the file and the job being run; taken before `lock`
    void (*io_unlock)(void *user);
    // `lock` held: sleeps until signal() or `ms` (WL_LOG_WAIT_FOREVER), and holds it again
    void (*wait)(void *user, uint32_t ms);
    void (*signal)(void *user);
    // the file's bytes (io held); false: the file is gone (the card out or full), nothing more is
    // written to it
    bool (*write)(void *user, const char *bytes, uint32_t n);
    void (*sync)(void *user); // the file to the card (io held)
    // a stream's chunk into its file (the writer, io held); NULL: wl_platform_fs_write (a test's
    // slow card puts its own here)
    WlResult (*file_write)(void *user, struct WlPlatformFile *file, const void *bytes, uint32_t n);
    // the writer thread (it calls it on itself) just above the game's threads, or at its own
    // priority again; NULL: never raised, never paced
    void (*raise)(void *user, bool on);
    // the pace's sleep on the writer thread; NULL: wl_platform_thread_sleep_ms
    void (*sleep)(void *user, uint32_t ms);
} WlLogWriterOps;

#define WL_LOG_WAIT_FOREVER 0xFFFFFFFFu
#define WL_LOG_JOBS 64u
#define WL_LOG_WRITE_BYTES 4096u          // what one write to the file takes out of the ring
#define WL_LOG_WAKE_BYTES (16u * 1024u)   // a line that leaves this much waiting wakes the writer
#define WL_LOG_SYNC_MS 2000u              // the file synced at least this often
#define WL_LOG_STATUS_MS 10000u           // the writer's status line

typedef struct WlLogWriter {
    WlLogWriterOps ops;
    WlLogRing ring; // (lock)
    struct {
        WlLogJobFn fn;
        void *user;
    } jobs[WL_LOG_JOBS];
    uint32_t job_head, job_tail; // (lock)
    bool woken;                  // a wake sent and not yet seen (lock)
    bool active;                 // a writer thread runs wl_log_writer_main (set before it starts)
    bool stop;                   // (lock) wl_log_writer_main returns
    bool newest_kept;            // the oldest lines give way (wl_log_writer_ring_grow) (lock)
    bool file_gone;              // (io)
    bool dirty;                  // written since the last sync (io)
    uint64_t synced_us;          // (io)
    // a run of identical lines (lock)
    uint64_t last_hash;
    uint32_t last_len;
    uint32_t repeats;  // the last line's copies after the first
    uint32_t folded;   // lines counted and not written
    uint32_t gap_said; // ring.dropped at the file's last "lines lost here" (lock)
    uint64_t waiting_us; // when the oldest line waiting went in (lock; 0: none waits)
    char out[WL_LOG_WRITE_BYTES]; // (io)
    struct {
        uint64_t bytes;       // of the log written
        uint32_t jobs;        // jobs run
        uint32_t job_ms_max;  // the longest
        uint32_t sync_ms_max; // the longest sync
        uint32_t syncs;
        uint32_t ring_max;    // the most bytes the ring held
        uint32_t wait_ms_max; // the longest a line waited in the ring for the file
    } stat; // (io; ring_max, wait_ms_max: lock)
    uint64_t status_us;
    uint32_t lines_said, dropped_said, jobs_said;
    // the writer's processor time (log_writer.h, "The writer's processor time"; the writer's alone)
    _Atomic uint32_t writer_id; // wl_platform_thread_self_id of the thread in wl_log_writer_main
    _Atomic bool writer_known;  // (read on every thread: a point there is not the writer's)
    bool raised;             // ops.raise(true) in force
    uint64_t pace_last_us;   // the last point (0: the writer is waiting)
    uint64_t pace_slice_us;  // charged since the last sleep
    uint64_t pace_idle_us;   // when it last went to wait
    uint64_t pace_card_end_us; // the card's last answer since the last point (0: none)
    WlLogPace pace_job;      // the job in progress
    WlLogPace pace_total;    // since the start
    WlLogPace pace_said;     // pace_total at the last "log writer:" line
    WlLogPace pace_longest;  // the longest job's (stat.job_ms_max)
    uint64_t pace_said_us;   // when
} WlLogWriter;

// `ring` holds `ring_bytes` (a power of two, wl_log_ring_init). WL_ERR_ARG otherwise.
WlResult wl_log_writer_init(WlLogWriter *w, const WlLogWriterOps *ops, void *ring, uint32_t ring_bytes);
// The ring moved into `ring` (`ring_bytes`, a power of two holding what waits), and from then on
// the oldest lines give way to a new one (log_ring.h put_newest). WL_ERR_ARG: the ring unchanged.
// The old storage is the caller's again once this returns. Takes `lock`.
WlResult wl_log_writer_ring_grow(WlLogWriter *w, void *ring, uint32_t ring_bytes);
// One line into the ring (`lock` held by the caller): true when the caller should signal() the
// writer once it has let go of the lock. A run of identical lines is folded here (lossless on).
bool wl_log_writer_put_locked(WlLogWriter *w, const char *text, uint32_t len);
// The ring into the file (io held); `sync`: then to the card.
void wl_log_writer_drain(WlLogWriter *w, bool sync);
// The sync is due (io held).
bool wl_log_writer_sync_due(const WlLogWriter *w);
// Runs fn(user) after the jobs before it: queued for the writer when it is active and the queue
// has room, else here (the queued jobs first, under io).
void wl_log_writer_job(WlLogWriter *w, WlLogJobFn fn, void *user);
// wl_platform_log_job_try's: false, nothing run, when the queue is full
bool wl_log_writer_job_try(WlLogWriter *w, WlLogJobFn fn, void *user);
// The writer thread's loop: sleeps until a job, a full ring or the sync's time; then the log's
// lines, the jobs (each after the lines waiting), the sync; every WL_LOG_STATUS_MS the line
// "log: N lines, M dropped, ...". Returns after wl_log_writer_stop. The lines written after some
// gave way are led by "[W][log] N lines lost here ..." in the file.
void wl_log_writer_main(WlLogWriter *w);
void wl_log_writer_stop(WlLogWriter *w);
// Everything written and synced, the queued jobs too, on the calling thread.
void wl_log_writer_flush(WlLogWriter *w);
// The flush, the status line "log: N lines, M dropped, ..." and its flush (the program's end).
void wl_log_writer_final(WlLogWriter *w);
// The engine that wl_platform_log_job, _writer_active and _yield use (NULL: none, jobs run on
// the caller). The console's log_wii.c installs its own; a test installs one with a fake card.
void wl_log_writer_install(WlLogWriter *w);
