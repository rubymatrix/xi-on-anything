// SPDX-License-Identifier: MIT
// The texture event trace (tex_trace.h): two rings of events, dumped as text.
#include "wl/platform/tex_trace.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/base.h"
#include "wl/platform/log_writer.h"

#define TAG "textrace"

enum {
    HOT_EVENTS = 6144u,  // (a10's ~500 draws a frame make ~1500 events: three or four frames)
    LIFE_EVENTS = 2048u, // (textures made, evicted and freed: minutes of them in a level's play)
    PERIOD_US = 10000000u,
    OUT_BYTES = 16384u,
};

static const char *const k_names[WL_TEX_TRACE_KINDS] = {
    [WL_TEX_TRACE_MADE] = "MADE",       [WL_TEX_TRACE_EVICT] = "EVICT",       [WL_TEX_TRACE_FREE] = "FREE",
    [WL_TEX_TRACE_PUT_OFF] = "PUTOFF",  [WL_TEX_TRACE_REFUSED] = "REFUSED",   [WL_TEX_TRACE_STANDIN] = "STANDIN",
    [WL_TEX_TRACE_CLEAR] = "CLEAR",     [WL_TEX_TRACE_REGIONS] = "REGIONS",   [WL_TEX_TRACE_CHANGED] = "CHANGED",
    [WL_TEX_TRACE_DRAW] = "DRAW",       [WL_TEX_TRACE_BIND] = "BIND",         [WL_TEX_TRACE_GX_MAP] = "GXMAP",
    [WL_TEX_TRACE_GX_LOAD] = "GXLOAD",  [WL_TEX_TRACE_TLUT] = "TLUT",         [WL_TEX_TRACE_INVALIDATE] = "INVAL",
    [WL_TEX_TRACE_FORGET] = "FORGET",   [WL_TEX_TRACE_COPY] = "COPY",         [WL_TEX_TRACE_FRAME] = "FRAME",
};

typedef struct {
    WlTexTraceEvent *events;
    uint32_t cap, count; // count: recorded in all (the ring holds the last min(count, cap))
} Ring;

// A dump's header: the trace's state when it was taken.
typedef struct {
    int number;
    bool whole;
    char label[64];
    uint32_t frame, draw, seq, asked_frame, options;
    uint32_t hot_held, hot_count, life_held, life_count;
    uint64_t t0;
} Head;

// A dump handed to the writer thread (wl_platform_log_job): its header and the events it keeps, in the order
// written, copied on the caller (the GPU's thread, the guest lock held: a copy, no card); the writer formats
// them and writes the file. One at a time: while the writer still has it, a dump due waits for a later frame's
// end (counted in the next one's line), never for the card.
typedef struct {
    atomic_bool busy; // with the writer (the caller sets it, the job's end clears it)
    Head head;
    char path[WL_FS_PATH_MAX + 64];
    uint32_t count;      // events in `events`
    uint32_t held_us;    // the copy on the caller
    uint32_t deferred;   // the frames' ends it waited for the last dump to be written
    uint32_t dumps;      // dumps handed in all, and the caller's time over them
    uint64_t held_total_us;
    int result;          // the file's number, or -1 (the job)
    uint32_t caller;     // the thread that handed it (wl_platform_thread_self_id)
    WlTexTraceEvent *events; // HOT_EVENTS + LIFE_EVENTS
} Snap;

bool wl_tex_trace_active;

static struct {
    void *memory;
    Ring hot, life;
    char dir[WL_FS_PATH_MAX];
    uint32_t options;
    uint32_t seq, frame, draw;
    uint32_t frame_invalidates;
    uint32_t program;
    // GX's maps as last loaded (WL_TEX_TRACE_GX_MAP's registers)
    uint32_t map_regs[8][WL_TEX_TRACE_WORDS];
    // what each frame told already (a frame's first bind of each logical map and its first load of each map are
    // traced whole, the same again in that frame not: a frame in the hot ring reads alone, and more of them fit):
    // the frame + 1 a map was last loaded in and its loads; each logical map's map, frame + 1 and that map's loads
    uint32_t map_frame[8], map_loads[8];
    uint32_t logical_map[8], logical_frame[8], logical_loads[8];
    // dumps
    uint32_t dumps, dumped_seq;
    uint64_t last_us;
    volatile uint32_t asked, asked_frame;
    char asked_label[48];
    // the dumps through the writer thread (NULL: written on the caller, WL_TEX_TRACE_SYNC or no memory)
    Snap *snap;
    uint32_t deferred;
    uint64_t held_total_us;
    char out[OUT_BYTES]; // (the dump's text: the writer's job, or the caller's with no snap)
} T;

// before each dump's name (wl_tex_trace_name): outside T, which the start clears
static char g_name_prefix[32];

void wl_tex_trace_name(const char *prefix) {
    snprintf(g_name_prefix, sizeof g_name_prefix, "%s", prefix != NULL ? prefix : "");
}

WlResult wl_tex_trace_start(const char *dir, uint32_t options) {
    size_t bytes = (size_t)(HOT_EVENTS + LIFE_EVENTS) * sizeof(WlTexTraceEvent);

    if (wl_tex_trace_active) {
        return WL_OK;
    }
    memset(&T, 0, sizeof T);
    T.memory = calloc(1, bytes);
    if (T.memory == NULL) {
        WL_LOG_W(TAG, "no memory for the texture trace's rings (%u KB): off", (unsigned)(bytes / 1024u));
        return WL_ERR_NOMEM;
    }
    if ((options & WL_TEX_TRACE_SYNC) == 0u) {
        T.snap = calloc(1, sizeof *T.snap + bytes);
        if (T.snap == NULL) {
            WL_LOG_W(TAG, "no memory for the dumps' copy (%u KB): they are written on the GPU's thread",
                     (unsigned)(bytes / 1024u));
        } else {
            T.snap->events = (WlTexTraceEvent *)(T.snap + 1);
            atomic_init(&T.snap->busy, false);
        }
    }
    T.hot.events = T.memory;
    T.hot.cap = HOT_EVENTS;
    T.life.events = T.hot.events + HOT_EVENTS;
    T.life.cap = LIFE_EVENTS;
    snprintf(T.dir, sizeof T.dir, "%s", dir != NULL ? dir : ".");
    T.options = options;
    T.last_us = wl_platform_time_us();
    wl_tex_trace_active = true;
    WL_LOG_I(TAG, "on: %u + %u events (%u KB), dumped to %s/%stextrace-<N>.txt at each shot and every 10 s%s%s%s",
             (unsigned)HOT_EVENTS, (unsigned)LIFE_EVENTS, (unsigned)(bytes / 1024u), T.dir, g_name_prefix,
             (options & WL_TEX_TRACE_NO_HASH) ? ", images not hashed" : "",
             (options & WL_TEX_TRACE_VERIFY) ? ", images hashed again at their first bind of a frame" : "",
             T.snap != NULL ? ", each copied (as many KB again) and written by the writer thread"
                            : ", each written on the GPU's thread");
    return WL_OK;
}

// (the caller) the writer thread's job on the last dump finished
static bool snap_busy(void) {
    return T.snap != NULL && atomic_load_explicit(&T.snap->busy, memory_order_acquire);
}

static void snap_wait(void) {
    while (snap_busy()) {
        wl_platform_thread_sleep_ms(1);
    }
}

void wl_tex_trace_stop(void) {
    wl_tex_trace_active = false;
    snap_wait(); // (the writer's job reads the copy)
    free(T.snap);
    T.snap = NULL;
    free(T.memory);
    memset(&T.hot, 0, sizeof T.hot);
    memset(&T.life, 0, sizeof T.life);
    T.memory = NULL;
}

uint32_t wl_tex_trace_options(void) {
    return T.options;
}

uint32_t wl_tex_trace_hash(const void *bytes, size_t count) {
    const uint8_t *p = bytes;
    uint32_t h = 2166136261u;
    size_t i;

    for (i = 0; i < count; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

uint32_t wl_tex_trace_frame(void) {
    return T.frame;
}

uint32_t wl_tex_trace_draw(void) {
    return T.draw;
}

static WlTexTraceEvent *record(WlTexTraceKind kind, uint8_t a) {
    Ring *r = kind < WL_TEX_TRACE_LIFE_KINDS ? &T.life : &T.hot;
    WlTexTraceEvent *e;

    if (r->events == NULL) {
        return NULL;
    }
    e = &r->events[r->count++ % r->cap];
    e->seq = ++T.seq;
    e->frame = T.frame;
    e->draw = (uint16_t)(T.draw < 0xFFFFu ? T.draw : 0xFFFFu);
    e->kind = (uint8_t)kind;
    e->a = a;
    return e;
}

void wl_tex_trace_event(WlTexTraceKind kind, uint8_t a, const uint32_t *w, unsigned count) {
    WlTexTraceEvent *e = record(kind, a);
    unsigned i;

    if (e == NULL) {
        return;
    }
    for (i = 0; i < WL_TEX_TRACE_WORDS; i++) {
        e->w[i] = i < count ? w[i] : 0u;
    }
    if (kind == WL_TEX_TRACE_DRAW) {
        T.draw++;
    } else if (kind == WL_TEX_TRACE_INVALIDATE) {
        T.frame_invalidates++;
    }
}

void wl_tex_trace_event1(WlTexTraceKind kind, uint8_t a, uint32_t w0) {
    wl_tex_trace_event(kind, a, &w0, 1);
}

void wl_tex_trace_gx_map(uint32_t logical, uint32_t map, bool held) {
    map &= 7u;
    logical &= 7u;
    if (held && T.logical_frame[logical] == T.frame + 1u && T.logical_map[logical] == map &&
        T.logical_loads[logical] == T.map_loads[map]) {
        return; // (the frame has it already)
    }
    T.logical_frame[logical] = T.frame + 1u;
    T.logical_map[logical] = map;
    T.logical_loads[logical] = T.map_loads[map];
    wl_tex_trace_event(WL_TEX_TRACE_GX_MAP, (uint8_t)((logical & 7u) | map << 3 | (held ? 1u : 0u) << 6),
                       T.map_regs[map], WL_TEX_TRACE_WORDS);
}

void wl_tex_trace_gx_load(uint32_t map, const uint32_t *regs, unsigned count) {
    unsigned i;

    count = count < WL_TEX_TRACE_WORDS ? count : WL_TEX_TRACE_WORDS;
    if (map < 8u) {
        bool same = T.map_frame[map] == T.frame + 1u;

        for (i = 0; i < WL_TEX_TRACE_WORDS; i++) {
            same = same && T.map_regs[map][i] == (i < count ? regs[i] : 0u);
            T.map_regs[map][i] = i < count ? regs[i] : 0u;
        }
        if (same) {
            return; // (loaded with the same registers already in the frame)
        }
        T.map_frame[map] = T.frame + 1u;
        T.map_loads[map]++;
    }
    wl_tex_trace_event(WL_TEX_TRACE_GX_LOAD, (uint8_t)((map & 15u) | count << 4), regs, count);
}

void wl_tex_trace_forget(uint32_t maps) {
    if ((maps & 0xFFu) != 0) {
        wl_tex_trace_event1(WL_TEX_TRACE_FORGET, 0, maps & 0xFFu);
    }
}

void wl_tex_trace_tlut(uint32_t slot, const void *entries, uint32_t bytes, uint32_t format) {
    const uint32_t w[4] = {wl_tex_trace_addr(entries), bytes, format, wl_tex_trace_hash(entries, bytes)};

    wl_tex_trace_event(WL_TEX_TRACE_TLUT, (uint8_t)slot, w, 4);
}

void wl_tex_trace_copy(WlTexTraceCopy what, const void *dst, uint32_t x, uint32_t w, uint32_t h, uint32_t format,
                       size_t bytes) {
    const uint32_t words[5] = {wl_tex_trace_addr(dst), (w & 0xFFFFu) | h << 16, format, (uint32_t)bytes, x};

    wl_tex_trace_event(WL_TEX_TRACE_COPY, (uint8_t)what, words, 5);
}

void wl_tex_trace_program(const uint32_t *words, unsigned count, uint32_t extra) {
    T.program = wl_tex_trace_hash(words, count * sizeof *words) ^ extra * 16777619u;
}

uint32_t wl_tex_trace_program_hash(void) {
    return T.program;
}

// ---- the dump ---------------------------------------------------------------------------------------

typedef struct {
    WlPlatformFile *f;
    size_t used;
    bool failed;
    bool yield; // the writer's job: the log's lines waiting go out after each write (wl_platform_log_yield)
    uint64_t bytes;
} Out;

static void out_flush(Out *o) {
    if (o->used != 0 && !o->failed && wl_platform_fs_write(o->f, T.out, (uint32_t)o->used) != WL_OK) {
        o->failed = true;
    }
    if (o->yield) {
        wl_platform_log_pace_io(); // (the writer's: the write was the card's time)
    }
    o->bytes += o->used;
    o->used = 0;
    if (o->yield) {
        wl_platform_log_yield();
    }
}

static void out_line(Out *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void out_line(Out *o, const char *fmt, ...) {
    va_list ap;
    int n;

    if (OUT_BYTES - o->used < 256u) {
        out_flush(o);
    }
    va_start(ap, fmt);
    n = vsnprintf(T.out + o->used, OUT_BYTES - o->used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        o->used += (size_t)n < OUT_BYTES - o->used ? (size_t)n : OUT_BYTES - o->used - 1u;
    }
}

static void out_event(Out *o, const WlTexTraceEvent *e) {
    unsigned n = WL_TEX_TRACE_WORDS, i;
    char words[WL_TEX_TRACE_WORDS * 9 + 1];
    size_t used = 0;

    while (n > 0 && e->w[n - 1u] == 0) {
        n--;
    }
    words[0] = '\0';
    for (i = 0; i < n; i++) {
        used += (size_t)snprintf(words + used, sizeof words - used, " %x", (unsigned)e->w[i]);
    }
    out_line(o, "%u %u %u %s %x%s\n", (unsigned)e->seq, (unsigned)e->frame, (unsigned)e->draw,
             e->kind < WL_TEX_TRACE_KINDS && k_names[e->kind] != NULL ? k_names[e->kind] : "?", (unsigned)e->a, words);
}

static void out_head(Out *o, const Head *h) {
#if defined(__wii__)
    const char *platform = "wii"; // (GX's registers as written)
#else
    const char *platform = "host"; // (GX's registers as gx_shadow.c models them: even/odd the region set + 1)
#endif
    out_line(o, "# textrace %d %s %s: %s\n", h->number, platform, h->whole ? "whole" : "since", h->label);
    out_line(o, "# frame %u draw %u seq %u asked %u us %llu hot %u/%u life %u/%u options %u\n", (unsigned)h->frame,
             (unsigned)h->draw, (unsigned)h->seq, (unsigned)h->asked_frame, (unsigned long long)h->t0,
             (unsigned)h->hot_held, (unsigned)h->hot_count, (unsigned)h->life_held, (unsigned)h->life_count,
             (unsigned)h->options);
}

// the ring's events in order from the first one `keep` takes
static uint32_t ring_first(const Ring *r) {
    return r->count > r->cap ? r->count - r->cap : 0u;
}

static bool keep_event(const WlTexTraceEvent *e, bool whole, bool life) {
    if (whole) {
        return true;
    }
    // (the life events since the last dump, the hot ring's last two frames)
    return life ? e->seq > T.dumped_seq : e->frame + 2u >= T.frame;
}

// the events a dump keeps, the two rings merged by sequence, to `emit` in the order written
static void walk(bool whole, void (*emit)(void *ctx, const WlTexTraceEvent *e), void *ctx) {
    uint32_t h = ring_first(&T.hot), l = ring_first(&T.life), he = T.hot.count, le = T.life.count;

    while (h < he || l < le) {
        const WlTexTraceEvent *eh = h < he ? &T.hot.events[h % T.hot.cap] : NULL;
        const WlTexTraceEvent *el = l < le ? &T.life.events[l % T.life.cap] : NULL;

        if (el != NULL && (eh == NULL || el->seq < eh->seq)) {
            if (keep_event(el, whole, true)) {
                emit(ctx, el);
            }
            l++;
        } else {
            if (keep_event(eh, whole, false)) {
                emit(ctx, eh);
            }
            h++;
        }
    }
}

static void emit_out(void *ctx, const WlTexTraceEvent *e) {
    out_event(ctx, e);
}

static void emit_copy(void *ctx, const WlTexTraceEvent *e) {
    Snap *s = ctx;
    s->events[s->count++] = *e; // (at most HOT_EVENTS + LIFE_EVENTS: each ring's events once)
}

// (the writer thread) a handed dump's file
static void dump_job(void *user) {
    Snap *s = user;
    Out o = {NULL, 0, false, true, 0};
    uint64_t t1 = wl_platform_time_us();
    uint32_t i;

    s->result = -1;
    if (wl_platform_fs_open(s->path, WL_FILE_WRITE_NEW, &o.f) != WL_OK) {
        WL_LOG_W(TAG, "cannot write %s", s->path);
    } else {
        out_head(&o, &s->head);
        for (i = 0; i < s->count; i++) {
            out_event(&o, &s->events[i]);
            wl_platform_log_pace_point(); // (its own time; raised and past its slice, the game's turn)
        }
        out_line(&o, "# end %u us\n", (unsigned)(wl_platform_time_us() - s->head.t0));
        out_flush(&o);
        wl_platform_fs_close(o.f);
        wl_platform_log_pace_io();
        if (o.failed) {
            WL_LOG_W(TAG, "%s: a write failed", s->path);
        } else {
            uint64_t now = wl_platform_time_us();
            WlLogPace pace = wl_platform_log_pace_job(); // (zeros on the caller)
            // (on the caller: the host, the writer off or its queue full; the caller held it the while)
            bool writer = wl_platform_thread_self_id() != s->caller;
            uint64_t here = writer ? 0u : now - t1;

            if (!writer) {
                T.held_total_us += here;
            }
            WL_LOG_I(TAG,
                     "%s (%s, frame %u): %u us with the lock held (%u events copied; %u frames' ends waited for the "
                     "last dump), %u KB written %s in %u ms after %u ms in its queue (its own %u ms, the card's %u "
                     "ms, away %u ms, asleep %u ms); %u dumps, %u ms held in all",
                     s->path, s->head.label, (unsigned)s->head.frame, (unsigned)(s->held_us + here),
                     (unsigned)s->count, (unsigned)s->deferred, (unsigned)(o.bytes / 1024u),
                     writer ? "by the writer thread" : "on the caller", (unsigned)((now - t1) / 1000u),
                     (unsigned)((t1 - s->head.t0 - s->held_us) / 1000u), (unsigned)((pace.own_us + 500u) / 1000u),
                     (unsigned)((pace.card_us + 500u) / 1000u), (unsigned)((pace.away_us + 500u) / 1000u),
                     (unsigned)((pace.slept_us + 500u) / 1000u), (unsigned)s->dumps,
                     (unsigned)((s->held_total_us + here) / 1000u));
            s->result = s->head.number;
        }
    }
    atomic_store_explicit(&s->busy, false, memory_order_release);
}

// the dump on the caller (WL_TEX_TRACE_SYNC, or no memory for a copy): as before 2026-10-27
static int dump_here(const Head *h, const char *path) {
    Out o = {NULL, 0, false, false, 0};

    if (wl_platform_fs_open(path, WL_FILE_WRITE_NEW, &o.f) != WL_OK) {
        WL_LOG_W(TAG, "cannot write %s", path);
        return -1;
    }
    out_head(&o, h);
    walk(h->whole, emit_out, &o);
    out_line(&o, "# end %u us\n", (unsigned)(wl_platform_time_us() - h->t0));
    out_flush(&o);
    wl_platform_fs_close(o.f);
    T.dumped_seq = T.seq;
    if (o.failed) {
        WL_LOG_W(TAG, "%s: a write failed", path);
        return -1;
    }
    WL_LOG_I(TAG, "%s (%s, frame %u): %u ms", path, h->label, (unsigned)h->frame,
             (unsigned)((wl_platform_time_us() - h->t0) / 1000u));
    return h->number;
}

// a dump now (the writer's copy free: snap_busy() false)
static int dump(const char *label, bool whole) {
    char path[WL_FS_PATH_MAX + 64];
    Head h;
    Snap *s = T.snap;

    if (T.memory == NULL) {
        return -1;
    }
    memset(&h, 0, sizeof h);
    h.t0 = wl_platform_time_us();
    h.number = (int)T.dumps++;
    h.whole = whole;
    snprintf(h.label, sizeof h.label, "%s", label != NULL ? label : "");
    h.frame = T.frame;
    h.draw = T.draw;
    h.seq = T.seq;
    h.asked_frame = T.asked_frame;
    h.options = T.options & ~(uint32_t)WL_TEX_TRACE_SYNC; // (how it is written, not what: the same file)
    h.hot_held = T.hot.count < T.hot.cap ? T.hot.count : T.hot.cap;
    h.hot_count = T.hot.count;
    h.life_held = T.life.count < T.life.cap ? T.life.count : T.life.cap;
    h.life_count = T.life.count;
    snprintf(path, sizeof path, "%s/%stextrace-%d.txt", T.dir, g_name_prefix, h.number);
    if (s == NULL) {
        return dump_here(&h, path);
    }
    s->head = h;
    memcpy(s->path, path, sizeof s->path);
    s->count = 0;
    walk(whole, emit_copy, s);
    T.dumped_seq = T.seq;
    s->held_us = (uint32_t)(wl_platform_time_us() - h.t0);
    T.held_total_us += s->held_us;
    s->deferred = T.deferred;
    s->dumps = (uint32_t)T.dumps;
    s->held_total_us = T.held_total_us;
    s->result = h.number;
    s->caller = wl_platform_thread_self_id();
    T.deferred = 0;
    atomic_store_explicit(&s->busy, true, memory_order_release);
    wl_platform_log_job(dump_job, s); // (the host, or the writer off: written here, now)
    return snap_busy() ? h.number : s->result;
}

int wl_tex_trace_dump(const char *label, bool whole) {
    snap_wait(); // (tests: the last dump written first)
    return dump(label, whole);
}

void wl_tex_trace_request(const char *label) {
    snprintf(T.asked_label, sizeof T.asked_label, "%s", label != NULL ? label : "");
    T.asked_frame = T.frame;
    T.asked = 1;
}

void wl_tex_trace_frame_end(void) {
    const uint32_t w[2] = {T.draw, T.frame_invalidates};
    uint64_t now;

    wl_tex_trace_event(WL_TEX_TRACE_FRAME, 0, w, 2);
    T.frame++;
    T.draw = 0;
    T.frame_invalidates = 0;
    now = wl_platform_time_us();
    if (T.asked != 0 && T.frame >= T.asked_frame + 2u) {
        char label[64];

        if (snap_busy()) {
            T.deferred++; // (the writer has the last dump still: a later frame's end, never a wait for the card)
            return;
        }
        snprintf(label, sizeof label, "shot %s", T.asked_label);
        T.asked = 0;
        (void)dump(label, true);
        T.last_us = now;
    } else if (now - T.last_us >= PERIOD_US) {
        if (snap_busy()) {
            T.deferred++;
            return;
        }
        (void)dump("10 s", false);
        T.last_us = now;
    }
}
