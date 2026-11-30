// SPDX-License-Identifier: MIT
// Async file reads over the IO thread and the read-speed measurement. See fs.h.
#include "wl/platform/fs.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define MEASURE_MIN_CHUNK 512u // one SD sector

typedef struct {
    bool used;           // main thread only
    char path[WL_FS_PATH_MAX];
    uint64_t offset;
    uint32_t max_bytes;  // measure: byte limit (0 = whole file)
    void *user;
    uint32_t bytes;      // written by the IO thread before the completion is pushed
    uint32_t elapsed_us;
} FsSlot;

static struct {
    FsSlot slots[WL_FS_QUEUE_DEPTH];
    WlIoHandler fallback;
    void *fallback_user;
    // Last speed per device: a seqlock (odd generation = being written) so the main thread can
    // read what the IO thread measured without a mutex.
    atomic_uint gen[2];
    WlFsSpeed speed[2];
    atomic_uint reads;
    atomic_uint errors;
    atomic_uint bytes_lo; // 64-bit atomics do not exist on the 750: carry into bytes_hi by hand
    atomic_uint bytes_hi;
} g;

bool wl_fs_path_device(const char *path, WlDevice *out) {
    if (path == NULL) {
        return false;
    }
    if (strncmp(path, "sd:/", 4) == 0) {
        *out = WL_DEVICE_SD;
        return true;
    }
    if (strncmp(path, "usb:/", 5) == 0) {
        *out = WL_DEVICE_USB;
        return true;
    }
    return false;
}

// True for a relative path with no ".." component and no backslash.
static bool path_is_plain(const char *path) {
    const char *part = path;
    for (;;) {
        size_t n = strcspn(part, "/");
        if ((n == 2 && part[0] == '.' && part[1] == '.') || memchr(part, '\\', n) != NULL) {
            return false;
        }
        if (part[n] == '\0') {
            return true;
        }
        part += n + 1u;
    }
}

static WlResult copy_out(char *out, size_t size, const char *dir, WlResult result) {
    size_t n = strlen(dir);
    if (n >= size) {
        return WL_ERR_ARG;
    }
    memcpy(out, dir, n + 1u);
    return result;
}

WlResult wl_platform_fs_find_app_dir(const char *app_name, const char *marker, char *out, size_t size) {
    static const char *const prefix[2] = {"sd:/apps/", "usb:/apps/"};
    char dir[2][WL_FS_PATH_MAX];

    if (app_name == NULL || out == NULL || size == 0 || app_name[0] == '\0' || app_name[0] == '.' ||
        strchr(app_name, '/') != NULL || !path_is_plain(app_name)) {
        return WL_ERR_ARG;
    }
    if (marker == NULL) {
        marker = "";
    }
    if (marker[0] == '/' || !path_is_plain(marker)) {
        return WL_ERR_ARG;
    }
    for (int device = 0; device < 2; device++) {
        int n = snprintf(dir[device], sizeof dir[device], "%s%s", prefix[device], app_name);
        if (n < 0 || (size_t)n >= sizeof dir[device]) {
            return WL_ERR_ARG;
        }
    }
    for (int device = 0; device < 2; device++) {
        char full[WL_FS_PATH_MAX + 64];
        int n = marker[0] != '\0' ? snprintf(full, sizeof full, "%s/%s", dir[device], marker)
                                  : snprintf(full, sizeof full, "%s", dir[device]);
        if (n < 0 || (size_t)n >= WL_FS_PATH_MAX) {
            return WL_ERR_ARG;
        }
        if (wl_platform_fs_exists(full)) {
            return copy_out(out, size, dir[device], WL_OK);
        }
    }
    return copy_out(out, size, dir[WL_DEVICE_SD], WL_ERR_NOT_FOUND);
}

static void count_read(WlResult r, uint32_t bytes) {
    atomic_fetch_add(&g.reads, 1u);
    if (r != WL_OK) {
        atomic_fetch_add(&g.errors, 1u);
    } else {
        unsigned old = atomic_fetch_add(&g.bytes_lo, bytes);
        if (old + bytes < old) {
            atomic_fetch_add(&g.bytes_hi, 1u);
        }
    }
}

void wl_fs_stats(WlFsStats *out) {
    out->reads = atomic_load(&g.reads);
    out->errors = atomic_load(&g.errors);
    uint32_t hi = atomic_load(&g.bytes_hi);
    out->bytes = ((uint64_t)hi << 32) | atomic_load(&g.bytes_lo);
}

WlResult wl_fs_file_size(const char *path, uint64_t *out_size) {
    WlPlatformFile *f;
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ, &f);
    if (r != WL_OK) {
        return r;
    }
    *out_size = wl_platform_fs_size(f);
    wl_platform_fs_close(f);
    return WL_OK;
}

static WlResult read_whole(const char *path, uint64_t offset, void *dst, uint32_t size) {
    WlPlatformFile *f;
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ, &f);
    if (r != WL_OK) {
        return r;
    }
    r = wl_platform_fs_read_at(f, offset, dst, size);
    wl_platform_fs_close(f);
    return r;
}

WlResult wl_fs_read_sync(const char *path, uint64_t offset, void *dst, uint32_t size) {
    WlResult r = read_whole(path, offset, dst, size);
    count_read(r, size);
    return r;
}

static void speed_store(WlDevice dev, const WlFsSpeed *s) {
    unsigned n = atomic_load_explicit(&g.gen[dev], memory_order_relaxed);
    atomic_store_explicit(&g.gen[dev], n + 1u, memory_order_release); // odd: writing
    g.speed[dev] = *s;
    atomic_store_explicit(&g.gen[dev], n + 2u, memory_order_release);
}

bool wl_fs_last_speed(WlDevice device, WlFsSpeed *out) {
    if ((unsigned)device > 1u || out == NULL) {
        return false;
    }
    for (;;) {
        unsigned a = atomic_load_explicit(&g.gen[device], memory_order_acquire);
        if (a == 0) {
            return false;
        }
        if ((a & 1u) != 0) {
            wl_platform_thread_yield();
            continue;
        }
        WlFsSpeed copy = g.speed[device];
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&g.gen[device], memory_order_relaxed) == a) {
            *out = copy;
            return true;
        }
    }
}

WlResult wl_fs_measure_read(const char *path, void *scratch, uint32_t scratch_size,
                            uint32_t max_bytes, WlFsSpeed *out) {
    WlDevice dev;
    if (scratch == NULL || scratch_size < MEASURE_MIN_CHUNK || !wl_fs_path_device(path, &dev)) {
        return WL_ERR_ARG;
    }
    WlPlatformFile *f;
    WlResult r = wl_platform_fs_open(path, WL_FILE_READ, &f);
    if (r != WL_OK) {
        return r;
    }
    uint32_t chunk = scratch_size & ~(MEASURE_MIN_CHUNK - 1u);
    uint64_t total = wl_platform_fs_size(f);
    if (max_bytes != 0 && total > max_bytes) {
        total = max_bytes;
    }
    if (total > 0xFFFFFFFFull) {
        total = 0xFFFFFFFFull;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    uint32_t done = 0;
    while (done < total) {
        uint32_t n = (uint64_t)chunk < total - done ? chunk : (uint32_t)(total - done);
        r = wl_platform_fs_read_at(f, done, scratch, n);
        if (r != WL_OK) {
            break;
        }
        done += n;
    }
    uint64_t dt = wl_platform_fs_clock_us() - t0;
    wl_platform_fs_close(f);
    count_read(r, done);
    if (r != WL_OK) {
        return r;
    }
    if (dt == 0) {
        dt = 1;
    }
    if (dt > 0xFFFFFFFFull) {
        dt = 0xFFFFFFFFull;
    }
    WlFsSpeed s;
    s.device = dev;
    s.bytes = done;
    s.elapsed_us = (uint32_t)dt;
    s.chunk = chunk;
    // done / 1024 / (dt / 1e6), in 64-bit integers so a 4 GiB read cannot overflow.
    s.kib_per_s = (uint32_t)(((uint64_t)done * 1000000ull) / (dt * 1024ull));
    speed_store(dev, &s);
    WL_LOG_I("FS", "read speed %s: %u KiB/s (%u bytes in %u ms, %u byte chunks)",
             dev == WL_DEVICE_SD ? "sd" : "usb", (unsigned)s.kib_per_s, (unsigned)s.bytes,
             (unsigned)(s.elapsed_us / 1000u), (unsigned)s.chunk);
    if (out != NULL) {
        *out = s;
    }
    return WL_OK;
}

// Runs on the IO thread.
static void fs_handler(void *user, WlIoJob *job) {
    (void)user;
    FsSlot *slot = job->ptr;
    if (job->op == WL_FS_OP_READ) {
        uint64_t t0 = wl_platform_fs_clock_us();
        job->result = read_whole(slot->path, slot->offset, job->ptr2, job->size);
        slot->elapsed_us = (uint32_t)(wl_platform_fs_clock_us() - t0);
        slot->bytes = job->result == WL_OK ? job->size : 0;
        count_read(job->result, slot->bytes);
    } else if (job->op == WL_FS_OP_MEASURE) {
        WlFsSpeed s;
        job->result = wl_fs_measure_read(slot->path, job->ptr2, job->size, slot->max_bytes, &s);
        slot->bytes = job->result == WL_OK ? s.bytes : 0;
        slot->elapsed_us = job->result == WL_OK ? s.elapsed_us : 0;
    } else if (job->op >= WL_FS_OP_USER && g.fallback != NULL) {
        g.fallback(g.fallback_user, job);
    } else {
        job->result = WL_ERR_UNSUPPORTED;
    }
}

WlResult wl_fs_start(void) {
    memset(g.slots, 0, sizeof g.slots);
    return wl_io_start(fs_handler, NULL);
}

void wl_fs_stop(void) {
    wl_io_stop();
}

bool wl_fs_running(void) {
    return wl_io_running();
}

void wl_fs_set_fallback_handler(WlIoHandler handler, void *user) {
    g.fallback_user = user;
    g.fallback = handler;
}

static FsSlot *slot_alloc(const char *path) {
    if (strlen(path) >= WL_FS_PATH_MAX) {
        return NULL;
    }
    for (uint32_t i = 0; i < WL_FS_QUEUE_DEPTH; i++) {
        if (!g.slots[i].used) {
            g.slots[i].used = true;
            strcpy(g.slots[i].path, path);
            g.slots[i].bytes = 0;
            g.slots[i].elapsed_us = 0;
            return &g.slots[i];
        }
    }
    return NULL;
}

static WlResult submit(uint32_t op, const char *path, uint64_t offset, uint32_t max_bytes,
                       void *buf, uint32_t size, void *user, uint32_t *out_id) {
    if (path == NULL || buf == NULL || size == 0) {
        return WL_ERR_ARG;
    }
    if (!wl_io_running()) {
        return WL_ERR_STATE;
    }
    WlDevice dev;
    if (!wl_fs_path_device(path, &dev) || strlen(path) >= WL_FS_PATH_MAX) {
        return WL_ERR_ARG;
    }
    FsSlot *slot = slot_alloc(path);
    if (slot == NULL) {
        return WL_ERR_LIMIT;
    }
    slot->offset = offset;
    slot->max_bytes = max_bytes;
    slot->user = user;
    WlIoJob job;
    memset(&job, 0, sizeof job);
    job.op = op;
    job.ptr = slot;
    job.ptr2 = buf;
    job.size = size;
    WlResult r = wl_io_submit(&job);
    if (r != WL_OK) {
        slot->used = false;
        return r;
    }
    if (out_id != NULL) {
        *out_id = job.id;
    }
    return WL_OK;
}

WlResult wl_fs_read_async(const char *path, uint64_t offset, void *dst, uint32_t size, void *user,
                          uint32_t *out_id) {
    return submit(WL_FS_OP_READ, path, offset, 0, dst, size, user, out_id);
}

WlResult wl_fs_measure_async(const char *path, void *scratch, uint32_t scratch_size,
                             uint32_t max_bytes, void *user, uint32_t *out_id) {
    return submit(WL_FS_OP_MEASURE, path, 0, max_bytes, scratch, scratch_size, user, out_id);
}

bool wl_fs_poll(WlFsDone *out) {
    WlIoJob job;
    if (!wl_io_poll(&job)) {
        return false;
    }
    out->id = job.id;
    out->op = job.op;
    out->result = job.result;
    out->raw = job;
    FsSlot *slot = job.ptr;
    if (job.op < WL_FS_OP_USER && slot != NULL) {
        out->bytes = slot->bytes;
        out->elapsed_us = slot->elapsed_us;
        out->user = slot->user;
        slot->used = false;
    } else {
        out->bytes = 0;
        out->elapsed_us = 0;
        out->user = NULL;
    }
    return true;
}

// ---- the card's commands (fs.h): the retry loop and the commands line, pure -----------------------------------

bool wl_fs_retry(bool (*op)(void *user), void *user, uint32_t retries, void (*pause)(void *user), uint32_t *tries) {
    uint32_t n = 0;
    bool ok = false;
    for (;;) {
        n++;
        ok = op(user);
        if (ok || n > retries) {
            break;
        }
        if (pause != NULL) {
            pause(user);
        }
    }
    if (tries != NULL) {
        *tries = n;
    }
    return ok;
}

// Appends to out[*at..cap) what fits (out stays terminated).
__attribute__((format(printf, 4, 5))) static void put(char *out, size_t cap, size_t *at, const char *fmt, ...) {
    if (*at + 1u >= cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *at, cap - *at, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *at += (size_t)n < cap - *at ? (size_t)n : cap - *at - 1u;
    }
}

void wl_fs_cmd_format(const WlFsCmdCounts *c, char *out, size_t cap) {
    static const char *const names[WL_FS_CMD_CLASSES] = {"1", "2-8", "9-64", "65-255", "256+"};
    if (out == NULL || cap == 0u) {
        return;
    }
    size_t at = 0;
    out[0] = '\0';
    put(out, cap, &at, "sd: commands:");
    for (uint32_t w = 0; w < 2u; w++) {
        put(out, cap, &at, "%s", w == 0u ? " reads" : "; writes");
        bool any = false;
        for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
            if (c->n[w][k] != 0u) {
                put(out, cap, &at, "%s %s:%u %ums", any ? "," : "", names[k], (unsigned)c->n[w][k],
                    (unsigned)(c->us[w][k] / 1000u));
                any = true;
            }
        }
        if (!any) {
            put(out, cap, &at, " none");
        }
    }
    put(out, cap, &at, "; %u KB read, %u KB written; %u retried, %u recovered", (unsigned)c->kib[0],
        (unsigned)c->kib[1], (unsigned)c->retried, (unsigned)c->recovered);
}

void wl_fs_calls_format(const WlFsCallCounts *c, bool paths, char *out, size_t cap) {
    static const char *const names[WL_FS_CALLS] = {"other", "open", "look", "list", "change",
                                                   "seek",  "read", "write", "sync", "ours"};
    static const uint8_t path_kinds[] = {WL_FS_CALL_OPEN, WL_FS_CALL_LOOK, WL_FS_CALL_LIST, WL_FS_CALL_CHANGE};
    static const uint8_t file_kinds[] = {WL_FS_CALL_SEEK, WL_FS_CALL_READ, WL_FS_CALL_WRITE,
                                         WL_FS_CALL_SYNC, WL_FS_CALL_OURS, WL_FS_CALL_OTHER};
    if (out == NULL || cap == 0u) {
        return;
    }
    size_t at = 0;
    out[0] = '\0';
    put(out, cap, &at, "sd: libfat's transfers for %s:", paths ? "paths" : "files");
    const uint8_t *kinds = paths ? path_kinds : file_kinds;
    uint32_t count = paths ? (uint32_t)sizeof path_kinds : (uint32_t)sizeof file_kinds;
    bool any = false;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t k = kinds[i];
        if (c->calls[k] == 0u && c->reads[k] == 0u && c->writes[k] == 0u) {
            continue;
        }
        put(out, cap, &at, "%s %s %u calls", any ? ";" : "", names[k], (unsigned)c->calls[k]);
        if (paths) {
            put(out, cap, &at, " (%u folders)", (unsigned)c->folders[k]);
        }
        put(out, cap, &at, ": %u reads %u KB", (unsigned)c->reads[k], (unsigned)c->read_kib[k]);
        if (c->writes[k] != 0u) {
            put(out, cap, &at, ", %u writes %u KB", (unsigned)c->writes[k], (unsigned)c->write_kib[k]);
        }
        put(out, cap, &at, ", %u ms", (unsigned)(c->us[k] / 1000u));
        any = true;
    }
    if (!any) {
        put(out, cap, &at, " none");
    }
    if (!paths) {
        put(out, cap, &at, "; %u of the reads in the FATs", (unsigned)c->fat_reads);
    }
}

// ---- writes straight to the SD card (fs.h): the switch, the counts, the runs ----------------------------------

static atomic_bool g_straight_write = true; // off: "sdwriteold"
static atomic_uint g_sw_calls, g_sw_kib, g_sw_us, g_sw_commands, g_sw_refused[WL_FS_WRITE_WAYS];

void wl_platform_fs_straight_write_set(bool on) {
    atomic_store(&g_straight_write, on);
}

bool wl_platform_fs_straight_write(void) {
    return atomic_load(&g_straight_write);
}

void wl_fs_note_write(WlFsWriteWay way, uint32_t bytes, uint32_t us, uint32_t commands) {
    if ((unsigned)way >= WL_FS_WRITE_WAYS) {
        return;
    }
    if (way != WL_FS_WRITE_STRAIGHT) {
        atomic_fetch_add(&g_sw_refused[way], 1u);
        return;
    }
    atomic_fetch_add(&g_sw_calls, 1u);
    atomic_fetch_add(&g_sw_kib, (bytes + 512u) >> 10); // (whole sectors: within half a KB a call)
    atomic_fetch_add(&g_sw_us, us);
    atomic_fetch_add(&g_sw_commands, commands);
}

void wl_platform_fs_writes(WlPlatformFsWrites *out) {
    if (out == NULL) {
        return;
    }
    out->calls = atomic_load(&g_sw_calls);
    out->kib = atomic_load(&g_sw_kib);
    out->us = atomic_load(&g_sw_us);
    out->commands = atomic_load(&g_sw_commands);
    for (uint32_t i = 0; i < WL_FS_WRITE_WAYS; i++) {
        out->refused[i] = atomic_load(&g_sw_refused[i]);
    }
}

WlResult wl_fs_write_runs(const WlFatVolume *v, const WlFatMap *m, uint64_t offset, const void *src, uint32_t len,
                          uint32_t max_sectors, WlFsSectorWriteFn write, void *user, uint32_t *commands) {
    if (v == NULL || m == NULL || write == NULL || (src == NULL && len > 0u) || v->sector_bytes == 0u ||
        max_sectors == 0u || offset % v->sector_bytes != 0u || len % v->sector_bytes != 0u) {
        return WL_ERR_ARG;
    }
    const uint8_t *p = src;
    for (uint32_t done = 0; done < len;) {
        uint32_t sector;
        uint64_t run;
        if (!wl_fat_map_find(v, m, offset + done, &sector, &run)) {
            return WL_ERR_RANGE;
        }
        uint64_t n = len - done;
        n = n < run ? n : run;
        n = n < (uint64_t)max_sectors * v->sector_bytes ? n : (uint64_t)max_sectors * v->sector_bytes;
        if (commands != NULL) {
            (*commands)++;
        }
        if (!write(user, sector, (uint32_t)(n / v->sector_bytes), p + done)) {
            return WL_ERR_IO;
        }
        done += (uint32_t)n;
    }
    return WL_OK;
}

void wl_fs_writes_format(const WlPlatformFsWrites *w, char *out, size_t cap) {
    if (out == NULL || cap == 0u) {
        return;
    }
    size_t at = 0;
    out[0] = '\0';
    uint32_t kib_s = w->us != 0u ? (uint32_t)((uint64_t)w->kib * 1000000u / w->us) : 0u;
    put(out, cap, &at, "sd: writes straight to the card: %u (%u KB in %u ms, %u.%02u MB/s, %u commands)",
        (unsigned)w->calls, (unsigned)w->kib, (unsigned)(w->us / 1000u), (unsigned)(kib_s / 1024u),
        (unsigned)(kib_s % 1024u * 100u / 1024u), (unsigned)w->commands);
    put(out, cap, &at,
        "; through libfat instead: small %u, part sectors %u, growing %u, shared %u, window %u, after a failure %u",
        (unsigned)w->refused[WL_FS_WRITE_SMALL], (unsigned)w->refused[WL_FS_WRITE_PART],
        (unsigned)w->refused[WL_FS_WRITE_GROWS], (unsigned)w->refused[WL_FS_WRITE_SHARED],
        (unsigned)w->refused[WL_FS_WRITE_WINDOW], (unsigned)w->refused[WL_FS_WRITE_FAILED]);
}

// ---- growing files written ahead (fs.h): the switch, the counts ------------------------------------------------

static atomic_bool g_grow_ahead = true; // off: "sdgrowold"
static atomic_uint g_gr_files, g_gr_kib, g_gr_us, g_gr_commands, g_gr_steps, g_gr_trimmed_kib, g_gr_early;
static atomic_uint g_gr_refused[WL_FS_GROW_REFUSALS];

void wl_platform_fs_grow_ahead_set(bool on) {
    atomic_store(&g_grow_ahead, on);
}

bool wl_platform_fs_grow_ahead(void) {
    return atomic_load(&g_grow_ahead);
}

static atomic_bool g_fs_boost = true; // off: "sdboostold" (fs.h, "The card's calls raised")

void wl_platform_fs_boost_set(bool on) {
    atomic_store(&g_fs_boost, on);
}

bool wl_platform_fs_boost(void) {
    return atomic_load(&g_fs_boost);
}

static atomic_bool g_grow_all = true; // off: "sdgrowexpected" (only a file that gives its length grows ahead)

void wl_platform_fs_grow_all_set(bool on) {
    atomic_store(&g_grow_all, on);
}

bool wl_platform_fs_grow_all(void) {
    return atomic_load(&g_grow_all);
}

void wl_fs_note_grow_file(void) {
    atomic_fetch_add(&g_gr_files, 1u);
}

void wl_fs_note_grow_write(uint32_t bytes, uint32_t us, uint32_t commands) {
    atomic_fetch_add(&g_gr_kib, (bytes + 512u) >> 10);
    atomic_fetch_add(&g_gr_us, us);
    atomic_fetch_add(&g_gr_commands, commands);
}

void wl_fs_note_grow_step(void) {
    atomic_fetch_add(&g_gr_steps, 1u);
}

void wl_fs_note_grow_trim(uint64_t bytes, bool early) {
    atomic_fetch_add(&g_gr_trimmed_kib, (unsigned)((bytes + 512u) >> 10));
    if (early) {
        atomic_fetch_add(&g_gr_early, 1u);
    }
}

void wl_fs_note_grow_refused(WlFsGrowRefusal why) {
    if ((unsigned)why < WL_FS_GROW_REFUSALS) {
        atomic_fetch_add(&g_gr_refused[why], 1u);
    }
}

void wl_platform_fs_grows(WlPlatformFsGrows *out) {
    if (out == NULL) {
        return;
    }
    out->files = atomic_load(&g_gr_files);
    out->kib = atomic_load(&g_gr_kib);
    out->us = atomic_load(&g_gr_us);
    out->commands = atomic_load(&g_gr_commands);
    out->steps = atomic_load(&g_gr_steps);
    out->trimmed_kib = atomic_load(&g_gr_trimmed_kib);
    out->early = atomic_load(&g_gr_early);
    for (uint32_t i = 0; i < WL_FS_GROW_REFUSALS; i++) {
        out->refused[i] = atomic_load(&g_gr_refused[i]);
    }
}

void wl_fs_grows_format(const WlPlatformFsGrows *gs, char *out, size_t cap) {
    if (out == NULL || cap == 0u) {
        return;
    }
    size_t at = 0;
    out[0] = '\0';
    uint32_t kib_s = gs->us != 0u ? (uint32_t)((uint64_t)gs->kib * 1000000u / gs->us) : 0u;
    put(out, cap, &at,
        "sd: growing files written ahead: %u (%u KB in %u ms, %u.%02u MB/s, %u commands, %u steps, %u KB trimmed, "
        "%u trimmed early)",
        (unsigned)gs->files, (unsigned)gs->kib, (unsigned)(gs->us / 1000u), (unsigned)(kib_s / 1024u),
        (unsigned)(kib_s % 1024u * 100u / 1024u), (unsigned)gs->commands, (unsigned)gs->steps,
        (unsigned)gs->trimmed_kib, (unsigned)gs->early);
    put(out, cap, &at, "; through libfat instead: no memory %u, busy %u, card full %u, after a failure %u",
        (unsigned)gs->refused[WL_FS_GROW_NOMEM], (unsigned)gs->refused[WL_FS_GROW_BUSY],
        (unsigned)gs->refused[WL_FS_GROW_FULL], (unsigned)gs->refused[WL_FS_GROW_FAILED]);
}
