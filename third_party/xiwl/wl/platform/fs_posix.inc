// SPDX-License-Identifier: MIT
// The file half of platform.h on POSIX file descriptors, shared by the Wii backend (libfat's
// devoptab: "sd:/..." paths are opened as they are) and the host stub (the same logic against a
// directory, so host tests exercise what the console runs). Included by exactly one .c file that
// first defines
//   static WlResult fs_resolve(const char *path, char *out, size_t cap);
// which checks the device prefix and mount state and writes the path to hand to the C library.
// Unbuffered fds are used on purpose: stdio's 1 KiB default buffer would split large reads into
// many small SD transfers. The including file also defines
//   static WlResult fs_fast_read(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size);
//   static void fs_fast_forget(WlPlatformFile *file);
//   static WlResult fs_fast_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size);
// the device's own read of a file's bytes, past the C library (WL_ERR_UNSUPPORTED: read through
// it), the end of what it keeps for a handle (its `fast`), and its own write of a file's bytes in place
// (WL_ERR_UNSUPPORTED: written through the C library; fs.h, "Writes straight to the SD card"). A backend with an SD card driver of its own
// defines WL_FS_SD_DRIVER and wl_platform_fs_sd_counts / _sd_report (fs.h), and
//   static bool fs_bulk_ok(const WlPlatformFile *file);
//   static uint32_t fs_bulk_cluster(void);
//   static WlResult fs_bulk_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool tail);
// whether a growing file can be written straight to the card now, the volume's cluster size, and the write of
// whole sectors (from a buffer aligned to 32 bytes) inside the file's length on the card straight to it, its last
// sector (`tail`) through the C library (fs.h, "Growing files written ahead"; WL_ERR_IO or WL_ERR_UNSUPPORTED: the caller writes
// it through the C library). The others get the fake card here (fs.h): the same bytes through pwrite, the
// commands a card would see counted. Likewise (xi, 2026-11-23: fs.h, "A fixed-size file") such a backend defines
//   static WlResult fs_fixed_open(WlPlatformFile *file);
//   static WlResult fs_fixed_io(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size);
// a WL_FILE_FIXED handle's set-up just opened (WL_ERR_UNSUPPORTED: not had here) and its transfer of whole sectors
// inside the file straight to or from the card (*commands counted in WlPlatformFsFixed by the caller); and
//   static WlResult fs_fixed_read_open(WlPlatformFile *file, bool check);
// a WL_FILE_FIXED_READ handle's (fs.h, "A fixed-size file, read only"; its map checked against libfat's bytes when
// `check`), whose reads fs_fixed_io makes too: any offset and size into any buffer, up to the file's size rounded up to
// a whole sector.
//
// A call that fails with an I/O error is made once more on the handle reopened (fs_reopen: the same path and
// mode, nothing truncated, the position the call's): FatFs keeps a disk error on its open file until the file is
// reopened (ff.c, f_read/f_write/f_lseek/f_sync: fp->err), so one transient failure of the card would otherwise
// fail every later call on a file kept open all session (an Xbox title's Z: cache slots, the swap file). Off:
// wl_platform_fs_retry_set(false), the title folder's "sdretryold".
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wl/platform/fs.h"
#include "wl/platform/mem_census.h"
#include "wl/platform/platform.h"

struct WlPlatformFile {
    atomic_bool busy;
    int fd;
    uint64_t size;
    const uint8_t *virt;        // a virtual file's bytes (fd is -1): read-only, see wl_platform_fs_virtual_set
    bool dirty;                 // something was written through this handle
    char wpath[WL_FS_PATH_MAX]; // the path of a file opened for writing while a written hook is set
    char path[WL_FS_PATH_MAX];  // as opened (the device's own reads: who else writes it)
    bool writer;                // opened for writing
    WlPlatformFileMode mode;    // as opened (fs_reopen)
    bool unsynced;              // written since its last sync (a read straight from the card syncs it first)
    bool partial;               // written in part of a sector since its last flush
    atomic_bool stale;          // its clusters may have changed: the device's own reads map it again
    atomic_bool remap;          // ... and some freed (a trim, a truncate): its map made again from its first cluster
    void *fast;                 // the backend's (fs_fast_read)
    void *grow;                 // growing ahead (FsGrow; fs.h, "Growing files written ahead")
    bool grow_off;              // refused once: the C library writes it
    uint64_t expect;            // the length it expects (wl_platform_fs_expect; 0 none)
};

static WlPlatformFile g_files[WL_FS_MAX_FILES];
static atomic_bool g_fast_on = true;
static atomic_uint g_fs_read_max = WL_FS_READ_MAX_SECTORS; // (fs.h, wl_platform_fs_read_max_set)
static atomic_bool g_fs_retry = true;         // off: "sdretryold"
static atomic_bool g_fs_writer_direct = true; // off: "sdwriterold"
static atomic_uint g_fs_sd_pages = WL_FS_SD_PAGES; // libdvm's pages (fs.h; off: switch=sdpagesold)
static atomic_bool g_fs_dvm_fix = true;            // libdvm's cache fixed (fs.h; off: "dvmcacheold")
static atomic_uint g_fs_reopened, g_fs_reopen_failed;
// (xi, 2026-11-23) the WL_FILE_FIXED_READ handles (fs.h, "A fixed-size file, read only"): the opens checked at most,
// tried, had, refused and checked; their reads
static atomic_uint g_fxr_check = 8u, g_fxr_tried, g_fxr_opens, g_fxr_refused, g_fxr_checked;
static atomic_uint g_fxr_reads, g_fxr_read_bytes, g_fxr_read_cmds, g_fxr_read_us, g_fxr_failed;
static atomic_uint g_fxr_read_max = WL_FS_READ_MAX_SECTORS_RO; // (fs.h, wl_platform_fs_fixed_read_max_set)
static WlFsFaultFn _Atomic g_fault_fn;
static void *_Atomic g_fault_user;

void wl_platform_fs_retry_set(bool on) {
    atomic_store(&g_fs_retry, on);
}

bool wl_platform_fs_retry(void) {
    return atomic_load(&g_fs_retry);
}

void wl_platform_fs_reopens(uint32_t *reopened, uint32_t *failed) {
    if (reopened != NULL) {
        *reopened = atomic_load(&g_fs_reopened);
    }
    if (failed != NULL) {
        *failed = atomic_load(&g_fs_reopen_failed);
    }
}

#ifndef WL_FS_SD_DRIVER
static void fk_pages_set(uint32_t pages);
#endif

void wl_platform_fs_sd_pages_set(uint32_t pages) {
    pages = pages < 1u ? 1u : pages > WL_FS_SD_PAGES_MAX ? WL_FS_SD_PAGES_MAX : pages;
    atomic_store(&g_fs_sd_pages, pages);
#ifndef WL_FS_SD_DRIVER
    fk_pages_set(pages); // (the fake card's cache at once)
#endif
}

uint32_t wl_platform_fs_sd_pages(void) {
    return atomic_load(&g_fs_sd_pages);
}

void wl_platform_fs_dvm_fix_set(bool on) {
    atomic_store(&g_fs_dvm_fix, on);
}

bool wl_platform_fs_dvm_fix(void) {
    return atomic_load(&g_fs_dvm_fix);
}

void wl_platform_fs_writer_direct_set(bool on) {
    atomic_store(&g_fs_writer_direct, on);
}

bool wl_platform_fs_writer_direct(void) {
    return atomic_load(&g_fs_writer_direct);
}

void wl_platform_fs_fault_set(WlFsFaultFn fn, void *user) {
    atomic_store(&g_fault_user, user);
    atomic_store(&g_fault_fn, fn);
}

static bool fs_bulk_ok(const WlPlatformFile *file);
static uint32_t fs_bulk_cluster(void);
static WlResult fs_bulk_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool tail);
static WlResult fs_fixed_open(WlPlatformFile *file);
static WlResult fs_fixed_io(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size,
                            uint32_t *commands);
static WlResult fs_fixed_read_open(WlPlatformFile *file, bool check);
static uint32_t fs_path_hash(const char *path);
static WlResult fs_grow_settle(WlPlatformFile *file);
// A call on the card from a thread below the program's run above them (fs.h, "The card's calls raised"): a token
// for fs_boost_end (0: nothing raised).
static uint32_t fs_boost_begin(const WlPlatformFile *file);
static void fs_boost_end(uint32_t token);
// The calls counted by kind (fs.h, "libfat's transfers by call"): a call begins and ends on its thread, and a
// transfer libdvm makes is given to the calling thread's call.
static uint32_t fs_call_begin(WlFsCall kind, const char *path, bool itself);
static void fs_call_end(uint32_t token);
static void fs_call_transfer(bool write, uint32_t sectors, uint32_t us, bool fat);

#ifndef WL_FS_SD_DRIVER
// ---- the fake card (fs.h): the commands a card would see for this backend's writes to "sd:/" ----------------
#include "wl/platform/fs_fake_card.inc"

void wl_fs_fake_card_reset(void) {
    fk_lock();
    g_fk.card = FK_CARD_MAX;
    fk_clear();
    fk_unlock();
}

void wl_fs_fake_card_size(uint32_t clusters) {
    fk_lock();
    g_fk.card = clusters >= 2u * (2u + FK_DIRS) && clusters <= FK_CARD_MAX ? clusters : FK_CARD_MAX;
    fk_clear();
    fk_unlock();
}

void wl_fs_fake_card_dvm(bool write, uint32_t sector, uint32_t count, bool aligned) {
    fk_lock();
    fk_disc(write, sector, count, aligned);
    fk_unlock();
}

void wl_fs_fake_card_dvm_flush(void) {
    fk_lock();
    for (uint32_t i = 0; i < g_fk.pages; i++) {
        fk_page_flush(&g_fk.page[i]);
    }
    fk_unlock();
}

void wl_fs_fake_card_faults(WlFsFakeCardFaults *out) {
    if (out != NULL) {
        fk_lock();
        *out = g_fk.faults;
        fk_unlock();
    }
}

void wl_fs_fake_card_syncs(uint32_t *syncs, uint32_t *page_loads) {
    fk_lock();
    if (syncs != NULL) {
        *syncs = g_fk.syncs;
    }
    if (page_loads != NULL) {
        *page_loads = g_fk.page_loads;
    }
    fk_unlock();
}

static inline bool fake_card(const WlPlatformFile *file);

WlResult wl_platform_fs_runs(WlPlatformFile *file, WlPlatformFsRuns *out) {
    if (file == NULL || out == NULL || !atomic_load(&file->busy)) {
        return WL_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    if (file->fd < 0 || !fake_card(file)) {
        return WL_ERR_UNSUPPORTED;
    }
    fk_lock(); // (the model's chain is FatFs's, synced or not)
    const FkChain *c = &fk_file(file)->c;
    out->clusters = c->clusters;
    out->runs = c->runs;
    for (uint32_t r = 0; r < c->runs; r++) {
        out->longest = c->count[r] > out->longest ? c->count[r] : out->longest;
    }
    out->more = c->runs >= FK_RUNS;
    fk_unlock();
    out->cluster_bytes = WL_FS_FAKE_CLUSTER;
    return WL_OK;
}

void wl_platform_fs_sd_counts(WlFsCmdCounts *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
        fk_lock();
        for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
            out->n[0][k] = g_fk.n[0][k];
            out->n[1][k] = g_fk.n[1][k];
        }
        out->kib[0] = g_fk.sectors[0] / 2u;
        out->kib[1] = g_fk.sectors[1] / 2u;
        fk_unlock();
    }
}

// The lines of libfat's transfers by call (fs.h) when they changed: the fake card's folder pages (fake_walk)
void wl_platform_fs_sd_report(void) {
    static WlFsCallCounts logged;
    static atomic_flag busy = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set(&busy)) {
        return;
    }
    WlFsCallCounts calls;
    wl_platform_fs_calls(&calls);
    if (memcmp(&calls, &logged, sizeof calls) != 0) {
        char line[512];
        wl_fs_calls_format(&calls, true, line, sizeof line);
        WL_LOG_I("FS", "%s", line);
        wl_fs_calls_format(&calls, false, line, sizeof line);
        WL_LOG_I("FS", "%s", line);
        logged = calls;
    }
    atomic_flag_clear(&busy);
}

static inline bool fake_card(const WlPlatformFile *file) {
    return strncmp(file->path, "sd:/", 4) == 0;
}

static bool fs_bulk_ok(const WlPlatformFile *file) {
    return wl_platform_fs_straight_write() && file->fd >= 0 && fake_card(file);
}

static uint32_t fs_bulk_cluster(void) {
    return WL_FS_FAKE_CLUSTER;
}

static uint32_t fs_boost_begin(const WlPlatformFile *file) {
    (void)file; // (the host's threads are not raised)
    return 0;
}

static void fs_boost_end(uint32_t token) {
    (void)token;
}

// A read through the C library, counted as the Wii's reads straight from the card would send it (fake_read).
static void fs_card_read(const WlPlatformFile *file, uint64_t offset, uint32_t bytes) {
    if (fake_card(file)) {
        fake_read(file, offset, bytes);
    }
}
#else
static inline void fs_card_read(const WlPlatformFile *file, uint64_t offset, uint32_t bytes) {
    (void)file, (void)offset, (void)bytes; // (the Wii's driver counts its own)
}

void wl_fs_fake_card_reset(void) {
}

void wl_fs_fake_card_size(uint32_t clusters) {
    (void)clusters;
}

void wl_fs_fake_card_dvm(bool write, uint32_t sector, uint32_t count, bool aligned) {
    (void)write, (void)sector, (void)count, (void)aligned;
}

void wl_fs_fake_card_dvm_flush(void) {
}

void wl_fs_fake_card_faults(WlFsFakeCardFaults *out) {
    if (out != NULL) {
        memset(out, 0, sizeof *out);
    }
}

void wl_fs_fake_card_syncs(uint32_t *syncs, uint32_t *page_loads) {
    if (syncs != NULL) {
        *syncs = 0;
    }
    if (page_loads != NULL) {
        *page_loads = 0;
    }
}
#endif

// The descriptor's read and write, failing as EIO when the tests' fault hook says so.
static ssize_t fs_sys_read(const WlPlatformFile *file, void *p, size_t n) {
    WlFsFaultFn fault = atomic_load(&g_fault_fn);
    if (fault != NULL && fault(atomic_load(&g_fault_user), file->path, false)) {
        errno = EIO;
        return -1;
    }
    uint32_t t = fs_call_begin(WL_FS_CALL_READ, NULL, false);
    ssize_t got = read(file->fd, p, n);
    fs_call_end(t);
    return got;
}

static ssize_t fs_sys_write(const WlPlatformFile *file, const void *p, size_t n) {
    WlFsFaultFn fault = atomic_load(&g_fault_fn);
    if (fault != NULL && fault(atomic_load(&g_fault_user), file->path, true)) {
        errno = EIO;
        return -1;
    }
    uint32_t t = fs_call_begin(WL_FS_CALL_WRITE, NULL, false);
#ifndef WL_FS_SD_DRIVER
    if (fake_card(file)) {
        off_t pos = lseek(file->fd, 0, SEEK_CUR);
        fake_libfat(file, pos >= 0 ? (uint64_t)pos : 0u, n, p);
    }
#endif
    ssize_t put = write(file->fd, p, n);
    fs_call_end(t);
    return put;
}

// The reads' counters (wl_platform_fs_reads): 32-bit atomics, modulo 2^32
static atomic_uint g_rd_calls, g_rd_bytes, g_rd_us, g_rd_fast_calls, g_rd_fast_bytes, g_rd_fast_us, g_rd_transfers;

void wl_platform_fs_fast_set(bool on) {
    atomic_store(&g_fast_on, on);
}

bool wl_platform_fs_fast(void) {
    return atomic_load(&g_fast_on);
}

void wl_platform_fs_read_max_set(uint32_t sectors) {
    sectors = sectors < 8u ? 8u : sectors > WL_FS_READ_MAX_SECTORS_TOP ? WL_FS_READ_MAX_SECTORS_TOP : sectors;
    atomic_store(&g_fs_read_max, sectors);
}

uint32_t wl_platform_fs_read_max(void) {
    return atomic_load(&g_fs_read_max);
}

void wl_platform_fs_reads(WlPlatformFsReads *out) {
    if (out != NULL) {
        out->calls = atomic_load(&g_rd_calls);
        out->bytes = atomic_load(&g_rd_bytes);
        out->us = atomic_load(&g_rd_us);
        out->fast_calls = atomic_load(&g_rd_fast_calls);
        out->fast_bytes = atomic_load(&g_rd_fast_bytes);
        out->fast_us = atomic_load(&g_rd_fast_us);
        out->transfers = atomic_load(&g_rd_transfers);
    }
}

static inline void fs_count_transfers(uint32_t n) {
    atomic_fetch_add(&g_rd_transfers, n);
}

static void fs_count_read(bool fast, uint32_t bytes, uint64_t us) {
    atomic_fetch_add(&g_rd_calls, 1u);
    atomic_fetch_add(&g_rd_bytes, bytes);
    atomic_fetch_add(&g_rd_us, (unsigned)us);
    if (fast) {
        atomic_fetch_add(&g_rd_fast_calls, 1u);
        atomic_fetch_add(&g_rd_fast_bytes, bytes);
        atomic_fetch_add(&g_rd_fast_us, (unsigned)us);
    }
}

// ---- libfat's transfers by call (fs.h) ----------------------------------------------------------------------

// The call each thread is in (a slot a thread holds from its outermost call's start to its end; a nested call
// keeps the outer's slot and puts the outer's kind back at its end). A thread that finds no free slot is counted,
// its transfers "other".
#define FS_CALL_SLOTS 16u
#define FS_CALL_NONE WL_FS_CALLS // (a token's: the thread held no slot before)
static struct {
    atomic_uint thread; // wl_platform_thread_self_id's, 0 free
    atomic_uint kind;
} g_call_slot[FS_CALL_SLOTS];
static atomic_uint g_call_n[WL_FS_CALLS], g_call_folders[WL_FS_CALLS], g_call_rd[WL_FS_CALLS],
    g_call_rd_sectors[WL_FS_CALLS], g_call_wr[WL_FS_CALLS], g_call_wr_sectors[WL_FS_CALLS], g_call_us[WL_FS_CALLS];
static atomic_uint g_call_fat_rd;

static uint32_t fs_call_self(void) {
    uint32_t id = wl_platform_thread_self_id();
    return id != 0u ? id : 0xFFFFFFFFu;
}

// The folders FatFs reads to find `path` ("sd:/a/b/c": the root, a, b): one for each of its components
static uint32_t fs_folders(const char *path) {
    const char *p = strstr(path, ":/");
    p = p != NULL ? p + 2 : path;
    uint32_t n = 0;
    bool in = false;
    for (; *p != '\0'; p++) {
        if (*p == '/') {
            in = false;
        } else if (!in) {
            in = true;
            n++;
        }
    }
    return n;
}

// The folders a call of `kind` walks to find `path` (`itself`: and the path's last folder, read through)
static void fs_call_walk(WlFsCall kind, const char *path, bool itself) {
    atomic_fetch_add(&g_call_folders[kind], fs_folders(path) + (itself ? 1u : 0u));
#ifndef WL_FS_SD_DRIVER
    if (strncmp(path, "sd:/", 4) == 0) {
        fake_walk(path, itself);
    }
#endif
}

// A call of `kind` begins on this thread (`path`: the one it looks up, NULL none; `itself`: the path's last
// folder read too, as a listing reads it); the token for fs_call_end.
static uint32_t fs_call_begin(WlFsCall kind, const char *path, bool itself) {
    atomic_fetch_add(&g_call_n[kind], 1u);
    uint32_t self = fs_call_self(), token = FS_CALL_SLOTS;
    for (uint32_t i = 0; i < FS_CALL_SLOTS && token == FS_CALL_SLOTS; i++) {
        if (atomic_load(&g_call_slot[i].thread) == self) {
            token = i | atomic_exchange(&g_call_slot[i].kind, (unsigned)kind) << 8;
        }
    }
    for (uint32_t i = 0; i < FS_CALL_SLOTS && token == FS_CALL_SLOTS; i++) {
        unsigned free_slot = 0;
        if (atomic_compare_exchange_strong(&g_call_slot[i].thread, &free_slot, self)) {
            atomic_store(&g_call_slot[i].kind, (unsigned)kind);
            token = i | FS_CALL_NONE << 8;
        }
    }
    if (path != NULL) {
        fs_call_walk(kind, path, itself);
    }
    return token;
}

static void fs_call_end(uint32_t token) {
    uint32_t slot = token & 0xFFu, prev = token >> 8;
    if (slot >= FS_CALL_SLOTS) {
        return;
    }
    if (prev == FS_CALL_NONE) {
        atomic_store(&g_call_slot[slot].thread, 0u);
    } else {
        atomic_store(&g_call_slot[slot].kind, prev);
    }
}

// A transfer libdvm made for the calling thread (fs_wii.c, the fake card): given to the call it is in
static void fs_call_transfer(bool write, uint32_t sectors, uint32_t us, bool fat) {
    uint32_t self = fs_call_self(), kind = WL_FS_CALL_OTHER;
    for (uint32_t i = 0; i < FS_CALL_SLOTS; i++) {
        if (atomic_load(&g_call_slot[i].thread) == self) {
            kind = atomic_load(&g_call_slot[i].kind);
            break;
        }
    }
    kind = kind < WL_FS_CALLS ? kind : WL_FS_CALL_OTHER;
    atomic_fetch_add(write ? &g_call_wr[kind] : &g_call_rd[kind], 1u);
    atomic_fetch_add(write ? &g_call_wr_sectors[kind] : &g_call_rd_sectors[kind], sectors);
    atomic_fetch_add(&g_call_us[kind], us);
    if (fat && !write) {
        atomic_fetch_add(&g_call_fat_rd, 1u);
    }
}

void wl_platform_fs_calls(WlFsCallCounts *out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof *out);
    for (uint32_t k = 0; k < WL_FS_CALLS; k++) {
        out->calls[k] = atomic_load(&g_call_n[k]);
        out->folders[k] = atomic_load(&g_call_folders[k]);
        out->reads[k] = atomic_load(&g_call_rd[k]);
        out->read_kib[k] = atomic_load(&g_call_rd_sectors[k]) / 2u;
        out->writes[k] = atomic_load(&g_call_wr[k]);
        out->write_kib[k] = atomic_load(&g_call_wr_sectors[k]) / 2u;
        out->us[k] = atomic_load(&g_call_us[k]);
    }
    out->fat_reads = atomic_load(&g_call_fat_rd);
}

// The C library's calls, each counted by kind (fs.h)
static int fs_c_open(const char *path, const char *real, int flags) {
    uint32_t t = fs_call_begin(WL_FS_CALL_OPEN, path, false);
    int fd = open(real, flags, 0666);
    fs_call_end(t);
    return fd;
}

static int fs_c_stat(const char *path, const char *real, struct stat *st) {
    uint32_t t = fs_call_begin(WL_FS_CALL_LOOK, path, false);
    int r = stat(real, st);
    fs_call_end(t);
    return r;
}

static int fs_c_fstat(int fd, struct stat *st) {
    uint32_t t = fs_call_begin(WL_FS_CALL_LOOK, NULL, false);
    int r = fstat(fd, st);
    fs_call_end(t);
    return r;
}

static off_t fs_c_lseek(int fd, off_t offset, int whence) {
    uint32_t t = fs_call_begin(WL_FS_CALL_SEEK, NULL, false);
    off_t r = lseek(fd, offset, whence);
    fs_call_end(t);
    return r;
}

static int fs_c_rename(const char *from, const char *a, const char *to, const char *b) {
    uint32_t t = fs_call_begin(WL_FS_CALL_CHANGE, from, false);
    fs_call_walk(WL_FS_CALL_CHANGE, to, false);
    int r = rename(a, b);
    fs_call_end(t);
    return r;
}

static int fs_c_unlink(const char *path, const char *real) {
    uint32_t t = fs_call_begin(WL_FS_CALL_CHANGE, path, false);
    int r = unlink(real);
    fs_call_end(t);
    return r;
}

static int fs_c_mkdir(const char *path, const char *real) {
    uint32_t t = fs_call_begin(WL_FS_CALL_CHANGE, path, false);
    int r = mkdir(real, 0777);
    fs_call_end(t);
    return r;
}

static int fs_c_rmdir(const char *path, const char *real) {
    uint32_t t = fs_call_begin(WL_FS_CALL_CHANGE, path, false);
    int r = rmdir(real);
    fs_call_end(t);
    return r;
}

static int fs_c_fsync(int fd) {
    uint32_t t = fs_call_begin(WL_FS_CALL_SYNC, NULL, false);
    int r = fsync(fd);
    fs_call_end(t);
    return r;
}

static int fs_c_close(int fd) {
    uint32_t t = fs_call_begin(WL_FS_CALL_SYNC, NULL, false);
    int r = close(fd);
    fs_call_end(t);
    return r;
}

static int fs_c_ftruncate(int fd, off_t size) {
    uint32_t t = fs_call_begin(WL_FS_CALL_SYNC, NULL, false);
    int r = ftruncate(fd, size);
    fs_call_end(t);
    return r;
}

// Every open handle of `path` (FAT folds case) told its clusters may have changed, but `except`.
static void fs_path_changed(const char *path, const WlPlatformFile *except) {
    for (uint32_t i = 0; i < WL_FS_MAX_FILES; i++) {
        WlPlatformFile *o = &g_files[i];
        if (o != except && atomic_load(&o->busy) && o->fd >= 0 && strcasecmp(o->path, path) == 0) {
            atomic_store(&o->stale, true);
        }
    }
}

// Every open handle of `path` told its clusters may have been freed and taken again (a trim, a truncate, a
// truncating open), but `except`: its map is made again from the file's first cluster. A map is otherwise kept and
// extended from its last cluster (fat_map.h wl_fat_map_make), which is right only while the file just grew: FatFs
// stretches a chain trimmed by a flush wherever it finds free clusters (ff.c create_chain), and another file may
// have taken those after its end meanwhile. Card 40 (2026-10-31): tev.bin trimmed at each case's flush, the case's
// own file in the clusters freed (f_open's truncate reuses the hole: last_clst), the map of the clusters before
// the trim extended: its bytes from 0x280000 on went straight to clusters it no longer held, some of them another
// file's, and its FAT named clusters still holding an older tev.bin's.
static void fs_path_shrunk(const char *path, const WlPlatformFile *except) {
    for (uint32_t i = 0; i < WL_FS_MAX_FILES; i++) {
        WlPlatformFile *o = &g_files[i];
        if (o != except && atomic_load(&o->busy) && o->fd >= 0 && strcasecmp(o->path, path) == 0) {
            atomic_store(&o->remap, true);
            atomic_store(&o->stale, true);
        }
    }
}

// Whether another open handle writes `file`'s file: its bytes may be in libfat's buffers only.
static bool fs_other_writer(const WlPlatformFile *file) {
    for (uint32_t i = 0; i < WL_FS_MAX_FILES; i++) {
        const WlPlatformFile *o = &g_files[i];
        if (o != file && atomic_load(&o->busy) && o->writer && o->fd >= 0 && strcasecmp(o->path, file->path) == 0) {
            return true;
        }
    }
    return false;
}

// The last access through the C library of part of a sector: its path's hash (0: none). devkitPro's FatFs keeps
// such a sector in its volume's one-sector window (FF_FS_TINY), where a write straight to the card past it would
// leave it stale: fs_wii.c writes such a file through libfat until another file's part-sector access moves the
// window on (fs.h, WL_FS_WRITE_WINDOW).
static atomic_uint g_fs_part_hash;

static uint32_t fs_path_hash(const char *path) {
    uint32_t h = 2166136261u;
    for (const char *c = path; *c != '\0'; c++) {
        unsigned char ch = (unsigned char)*c;
        h = (h ^ (ch >= 'A' && ch <= 'Z' ? ch + 32u : ch)) * 16777619u; // (FAT folds case)
    }
    return h | 1u;
}

static inline void fs_note_part(const WlPlatformFile *file, uint64_t offset, uint32_t size) {
    if (((offset | size) & 511u) != 0u) {
        atomic_store(&g_fs_part_hash, fs_path_hash(file->path));
    }
}

// A write of [offset, offset + size) through `file`: a part sector waits in libfat's buffer until a
// flush, and clusters added past the end change the file's chain (every handle's map, its own too).
static void fs_note_write(WlPlatformFile *file, uint64_t offset, uint32_t size, uint64_t old_size) {
    if ((offset | size) % 512u != 0u) {
        file->partial = true;
    }
    if (offset + size > old_size) {
        fs_path_changed(file->path, NULL);
    }
}

// The device's own read of the whole request, when it can: WL_ERR_UNSUPPORTED else.
static WlResult fs_read_fast(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size) {
    if (!atomic_load(&g_fast_on) || file->fd < 0 || fs_other_writer(file)) {
        return WL_ERR_UNSUPPORTED;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    WlResult r = fs_fast_read(file, offset, dst, size);
    if (r != WL_ERR_UNSUPPORTED) {
        fs_count_read(true, r == WL_OK ? size : 0u, wl_platform_fs_clock_us() - t0);
    }
    return r;
}

// ---- virtual files and the written hook (platform.h) ---------------------------------------------

typedef struct {
    char path[WL_FS_PATH_MAX];
    uint8_t *data;
    uint32_t size;
    atomic_uint asked; // (the lookups of its path: wl_platform_fs_virtual_asked)
} FsVirtual;

static FsVirtual g_virtual[WL_FS_VIRTUAL_MAX];
static atomic_uint g_virtual_count;
static WlFsWrittenFn g_written_fn;
static void *g_written_user;

WlResult wl_platform_fs_virtual_set(const char *path, const void *data, uint32_t size) {
    if (path == NULL || (data == NULL && size > 0u) || strlen(path) >= WL_FS_PATH_MAX ||
        (strncmp(path, "sd:/", 4) != 0 && strncmp(path, "usb:/", 5) != 0)) {
        return WL_ERR_ARG;
    }
    unsigned n = atomic_load(&g_virtual_count);
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(g_virtual[i].path, path) == 0) {
            return WL_ERR_STATE; // (set once: a reader may hold its bytes)
        }
    }
    if (n >= WL_FS_VIRTUAL_MAX) {
        return WL_ERR_LIMIT;
    }
    uint8_t *copy = malloc(size > 0u ? size : 1u);
    if (copy == NULL) {
        return WL_ERR_NOMEM;
    }
    if (size > 0u) {
        memcpy(copy, data, size);
    }
    strcpy(g_virtual[n].path, path);
    g_virtual[n].data = copy;
    g_virtual[n].size = size;
    atomic_store(&g_virtual[n].asked, 0u);
    atomic_store(&g_virtual_count, n + 1u); // (set from one thread, before the readers look)
    return WL_OK;
}

bool wl_platform_fs_virtual_get(const char *path, const void **data, uint32_t *size) {
    if (path == NULL) {
        return false;
    }
    unsigned n = atomic_load(&g_virtual_count);
    for (unsigned i = 0; i < n; i++) {
        if (strcmp(g_virtual[i].path, path) == 0) {
            atomic_fetch_add(&g_virtual[i].asked, 1u);
            if (data != NULL) {
                *data = g_virtual[i].data;
            }
            if (size != NULL) {
                *size = g_virtual[i].size;
            }
            return true;
        }
    }
    return false;
}

bool wl_platform_fs_virtual_at(uint32_t index, const char **path, const void **data, uint32_t *size) {
    if (index >= atomic_load(&g_virtual_count)) {
        return false;
    }
    if (path != NULL) {
        *path = g_virtual[index].path;
    }
    if (data != NULL) {
        *data = g_virtual[index].data;
    }
    if (size != NULL) {
        *size = g_virtual[index].size;
    }
    return true;
}

uint32_t wl_platform_fs_virtual_asked(const char *path) {
    unsigned n = atomic_load(&g_virtual_count);
    for (unsigned i = 0; path != NULL && i < n; i++) {
        if (strcmp(g_virtual[i].path, path) == 0) {
            return atomic_load(&g_virtual[i].asked);
        }
    }
    return 0;
}

void wl_platform_fs_set_written_hook(WlFsWrittenFn fn, void *user) {
    g_written_user = user;
    g_written_fn = fn; // (user first: set from the main thread before the files it watches)
}

void wl_platform_fs_notify_written(const char *path) {
    WlFsWrittenFn fn = g_written_fn;
    if (fn != NULL && path != NULL) {
        fn(g_written_user, path);
    }
}

static WlResult fs_errno_result(int e) {
    return (e == ENOENT || e == ENOTDIR) ? WL_ERR_NOT_FOUND : WL_ERR_IO;
}

// A free slot among the first `below` (WL_FS_MAX_FILES: any; a WL_FILE_FIXED_READ open: fs.h WL_FS_RO_RESERVE)
static WlPlatformFile *fs_slot_claim_below(uint32_t below) {
    for (uint32_t i = 0; i < below && i < WL_FS_MAX_FILES; i++) {
        bool expected = false;
        // Lock-free: no mutex, so a preempted low-priority thread can never stall a higher one.
        if (atomic_compare_exchange_strong(&g_files[i].busy, &expected, true)) {
            return &g_files[i];
        }
    }
    return NULL;
}

static WlPlatformFile *fs_slot_claim(void) {
    return fs_slot_claim_below(WL_FS_MAX_FILES);
}

WlResult wl_platform_fs_open(const char *path, WlPlatformFileMode mode, WlPlatformFile **out) {
    if (path == NULL || out == NULL) {
        return WL_ERR_ARG;
    }
    if (mode == WL_FILE_READ) {
        const void *bytes;
        uint32_t vsize;
        if (wl_platform_fs_virtual_get(path, &bytes, &vsize)) {
            WlPlatformFile *vf = fs_slot_claim();
            if (vf == NULL) {
                return WL_ERR_LIMIT;
            }
            vf->fd = -1;
            vf->size = vsize;
            vf->virt = bytes;
            vf->dirty = false;
            vf->wpath[0] = '\0';
            vf->path[0] = '\0';
            vf->writer = false;
            vf->mode = WL_FILE_READ;
            vf->unsynced = false;
            vf->partial = false;
            vf->fast = NULL;
            vf->grow = NULL;
            vf->grow_off = false;
            vf->expect = 0;
            *out = vf;
            return WL_OK;
        }
    }
    char real[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    int flags = O_RDONLY;
    if (mode == WL_FILE_WRITE_NEW) {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (mode == WL_FILE_READ_WRITE) {
        flags = O_RDWR | O_CREAT;
    } else if (mode == WL_FILE_FIXED) {
        flags = O_RDWR; // (an existing file, its size kept)
    } else if (mode != WL_FILE_READ && mode != WL_FILE_FIXED_READ) {
        return WL_ERR_ARG;
    }
    WlPlatformFile *f = mode == WL_FILE_FIXED_READ ? fs_slot_claim_below(WL_FS_MAX_FILES - WL_FS_RO_RESERVE)
                                                   : fs_slot_claim();
    if (f == NULL) {
        if (mode == WL_FILE_FIXED_READ) {
            atomic_fetch_add(&g_fxr_refused, 1u); // (fs.h WL_FS_RO_RESERVE: the caller's old way)
            return WL_ERR_UNSUPPORTED;
        }
        return WL_ERR_LIMIT;
    }
    int fd = fs_c_open(path, real, flags);
    if (fd < 0) {
        int e = errno;
        atomic_store(&f->busy, false);
        return fs_errno_result(e);
    }
    struct stat st;
    if (fs_c_fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
        fs_c_close(fd);
        atomic_store(&f->busy, false);
        return WL_ERR_IO;
    }
    f->fd = fd;
    f->size = (uint64_t)st.st_size;
    f->virt = NULL;
    f->dirty = false;
    f->wpath[0] = '\0';
    snprintf(f->path, sizeof f->path, "%s", path);
    f->writer = mode != WL_FILE_READ && mode != WL_FILE_FIXED_READ;
    f->mode = mode;
    f->unsynced = false;
    f->partial = false;
    f->fast = NULL;
    f->grow = NULL;
    f->grow_off = false;
    f->expect = 0;
    atomic_store(&f->stale, true);
    atomic_store(&f->remap, false);
    if (f->writer) {
        if (mode == WL_FILE_WRITE_NEW) {
            fs_path_shrunk(path, f); // (WRITE_NEW truncated it: the others' maps are old)
        } else {
            fs_path_changed(path, f);
        }
#ifndef WL_FS_SD_DRIVER
        if (fake_card(f)) {
            fake_open(f, mode == WL_FILE_WRITE_NEW, f->size);
        }
#endif
    }
    if (mode == WL_FILE_FIXED) {
        // (fs.h, "A fixed-size file": its map made now; where none can be had, the caller's old way)
        WlResult fr = fs_fixed_open(f);
        if (fr != WL_OK) {
            wl_platform_fs_close(f);
            return fr;
        }
    }
    if (mode == WL_FILE_FIXED_READ) {
        // (fs.h, "A fixed-size file, read only": its map made now, checked for the first opens only)
        bool check = atomic_fetch_add(&g_fxr_tried, 1u) < atomic_load(&g_fxr_check);
        WlResult fr = fs_fixed_read_open(f, check);
        if (fr != WL_OK) {
            atomic_fetch_add(&g_fxr_refused, 1u);
            wl_platform_fs_close(f);
            return fr;
        }
        atomic_fetch_add(&g_fxr_opens, 1u);
        if (check) {
            atomic_fetch_add(&g_fxr_checked, 1u);
        }
    }
    if (mode != WL_FILE_READ && mode != WL_FILE_FIXED && mode != WL_FILE_FIXED_READ && g_written_fn != NULL) {
        snprintf(f->wpath, sizeof f->wpath, "%s", path);
    }
    *out = f;
    return WL_OK;
}

// ---- the fixed-size handles (fs.h, "A fixed-size file") ---------------------------------------------------------

static atomic_uint g_fx_reads, g_fx_read_kib, g_fx_read_cmds, g_fx_read_us;
static atomic_uint g_fx_writes, g_fx_write_kib, g_fx_write_cmds, g_fx_write_us, g_fx_failed;

bool wl_platform_fs_unsynced(const WlPlatformFile *file) {
    return file != NULL && file->unsynced;
}

void wl_platform_fs_fixed(WlPlatformFsFixed *out) {
    if (out == NULL) {
        return;
    }
    out->reads = atomic_load(&g_fx_reads);
    out->read_kib = atomic_load(&g_fx_read_kib);
    out->read_commands = atomic_load(&g_fx_read_cmds);
    out->read_us = atomic_load(&g_fx_read_us);
    out->writes = atomic_load(&g_fx_writes);
    out->write_kib = atomic_load(&g_fx_write_kib);
    out->write_commands = atomic_load(&g_fx_write_cmds);
    out->write_us = atomic_load(&g_fx_write_us);
    out->failed = atomic_load(&g_fx_failed);
    out->ro_opens = atomic_load(&g_fxr_opens);
    out->ro_refused = atomic_load(&g_fxr_refused);
    out->ro_checked = atomic_load(&g_fxr_checked);
    out->ro_reads = atomic_load(&g_fxr_reads);
    out->ro_read_bytes = atomic_load(&g_fxr_read_bytes);
    out->ro_read_commands = atomic_load(&g_fxr_read_cmds);
    out->ro_read_us = atomic_load(&g_fxr_read_us);
    out->ro_failed = atomic_load(&g_fxr_failed);
}

static WlResult fs_fixed_call(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size);

void wl_platform_fs_fixed_check_set(uint32_t opens) {
    atomic_store(&g_fxr_check, opens);
}

void wl_platform_fs_fixed_read_max_set(uint32_t sectors) {
    sectors = sectors < 8u ? 8u : sectors > WL_FS_READ_MAX_SECTORS_TOP ? WL_FS_READ_MAX_SECTORS_TOP : sectors;
    atomic_store(&g_fxr_read_max, sectors);
}

int wl_platform_fs_fd(const WlPlatformFile *file) {
    return file != NULL && file->virt == NULL ? file->fd : -1;
}

// A WL_FILE_FIXED_READ handle's read (fs.h, "A fixed-size file, read only"): `sectors`, whole sectors into a buffer
// aligned to 32 bytes up to the file's size rounded up to a sector (wl_platform_fs_read_sectors); else any offset and
// size inside the file into any buffer (wl_platform_fs_read_at). Straight from the card: the backend's fs_fixed_io.
static WlResult fs_fixed_read_call(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size, bool sectors) {
    if (dst == NULL && size > 0u) {
        return WL_ERR_ARG;
    }
    uint64_t end = sectors ? (file->size + 511u) & ~(uint64_t)511u : file->size;
    if (sectors && (((offset | size) & 511u) != 0u || ((uintptr_t)dst & 31u) != 0u)) {
        return WL_ERR_ARG;
    }
    if (offset > end || size > end - offset) {
        return WL_ERR_RANGE;
    }
    if (size == 0u) {
        return WL_OK;
    }
    if (file->fd < 0) {
        return WL_ERR_IO;
    }
    uint32_t commands = 0;
    uint64_t t0 = wl_platform_fs_clock_us();
    WlResult r = fs_fixed_io(file, false, offset, dst, size, &commands);
    uint32_t us = (uint32_t)(wl_platform_fs_clock_us() - t0);
    if (r != WL_OK) {
        atomic_fetch_add(&g_fxr_failed, 1u);
        return r;
    }
    atomic_fetch_add(&g_fxr_reads, 1u);
    atomic_fetch_add(&g_fxr_read_bytes, size);
    atomic_fetch_add(&g_fxr_read_cmds, commands);
    atomic_fetch_add(&g_fxr_read_us, us);
    return WL_OK;
}

WlResult wl_platform_fs_read_sectors(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size) {
    if (file == NULL) {
        return WL_ERR_ARG;
    }
    if (file->mode == WL_FILE_FIXED) {
        return fs_fixed_call(file, false, offset, dst, size);
    }
    if (file->mode == WL_FILE_FIXED_READ) {
        return fs_fixed_read_call(file, offset, dst, size, true);
    }
    return WL_ERR_UNSUPPORTED;
}

// A WL_FILE_FIXED handle's read or write: whole sectors inside the file from a buffer aligned to 32 bytes, straight
// to or from the card (the backend's fs_fixed_io), the handle never marked dirty or unsynced
static WlResult fs_fixed_call(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size) {
    if (buf == NULL || ((offset | size) & 511u) != 0u || ((uintptr_t)buf & 31u) != 0u) {
        return WL_ERR_ARG;
    }
    if (offset > file->size || size > file->size - offset) {
        return WL_ERR_RANGE;
    }
    if (size == 0u) {
        return WL_OK;
    }
    if (file->fd < 0) {
        return WL_ERR_IO;
    }
    uint32_t commands = 0;
    uint64_t t0 = wl_platform_fs_clock_us();
    WlResult r = fs_fixed_io(file, write, offset, buf, size, &commands);
    uint32_t us = (uint32_t)(wl_platform_fs_clock_us() - t0);
    if (r != WL_OK) {
        atomic_fetch_add(&g_fx_failed, 1u);
        return r;
    }
    atomic_fetch_add(write ? &g_fx_writes : &g_fx_reads, 1u);
    atomic_fetch_add(write ? &g_fx_write_kib : &g_fx_read_kib, size >> 10);
    atomic_fetch_add(write ? &g_fx_write_cmds : &g_fx_read_cmds, commands);
    atomic_fetch_add(write ? &g_fx_write_us : &g_fx_read_us, us);
    return WL_OK;
}

// The handle's file closed and opened again as it was opened, but never created or truncated (FatFs forgets
// the disk error it kept on the old open file: ff.c f_open), after a call failed with an I/O error. Closing
// syncs what the old one still held (FatFs's f_close syncs whatever its error), so the new one reads the
// file's directory entry as the old one left it. False: off ("sdretryold"), a virtual file, or the open
// failed (the handle then has no descriptor, and its calls fail as before). *synced_out (may be NULL): the
// old one's close (its sync) succeeded.
static bool fs_reopen(WlPlatformFile *file, bool *synced_out) {
    if (!atomic_load(&g_fs_retry) || file->fd < 0 || file->path[0] == '\0') {
        return false;
    }
    char real[WL_FS_PATH_MAX + 64];
    if (fs_resolve(file->path, real, sizeof real) != WL_OK) {
        return false;
    }
    int flags = file->mode == WL_FILE_WRITE_NEW                                      ? O_WRONLY
                : file->mode == WL_FILE_READ_WRITE || file->mode == WL_FILE_FIXED ? O_RDWR
                                                                                  : O_RDONLY;
    fs_fast_forget(file);
    bool synced = fs_c_close(file->fd) == 0;
    if (synced_out != NULL) {
        *synced_out = synced;
    }
    file->fd = fs_c_open(file->path, real, flags);
    struct stat st;
    bool ok = file->fd >= 0 && fs_c_fstat(file->fd, &st) == 0;
    unsigned n = ok ? atomic_fetch_add(&g_fs_reopened, 1u) + 1u : atomic_fetch_add(&g_fs_reopen_failed, 1u) + 1u;
    if (ok) {
        uint64_t size = (uint64_t)st.st_size;
        if (n <= 8u) {
            WL_LOG_W("FS", "%s: an I/O error: the file reopened (%u so far)%s%s", file->path, n,
                     synced ? "" : "; its last sync failed: what it held unwritten may be lost",
                     size < file->size ? "; it is shorter than written" : "");
        }
        file->size = size;
        file->partial = false;
        file->unsynced = false;
        atomic_store(&file->stale, true);
        atomic_store(&file->remap, true); // (its map forgotten: fs_fast_forget)
        if (file->writer) {
            fs_path_changed(file->path, file);
        }
        return true;
    }
    if (file->fd >= 0) {
        fs_c_close(file->fd);
        file->fd = -1;
    }
    if (n <= 8u) {
        WL_LOG_W("FS", "%s: an I/O error, and the file could not be reopened (%u so far)", file->path, n);
    }
    return false;
}

static WlResult fs_read_c(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size);

WlResult wl_platform_fs_read_at(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size) {
    if (file == NULL || (dst == NULL && size > 0)) {
        return WL_ERR_ARG;
    }
    if (offset > 0xFFFFFFFFull) {
        return WL_ERR_RANGE;
    }
    if (offset + size > file->size) {
        return WL_ERR_RANGE;
    }
    if (size == 0) {
        return WL_OK;
    }
    if (file->virt != NULL) {
        memcpy(dst, file->virt + offset, size);
        return WL_OK;
    }
    if (file->mode == WL_FILE_FIXED) {
        return fs_fixed_call(file, false, offset, dst, size);
    }
    if (file->mode == WL_FILE_FIXED_READ) {
        return fs_fixed_read_call(file, offset, dst, size, false);
    }
    WlResult gr = fs_grow_settle(file);
    if (gr != WL_OK) {
        return gr;
    }
    WlResult fr = fs_read_fast(file, offset, dst, size);
    if (fr != WL_ERR_UNSUPPORTED) {
        return fr;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    WlResult r = fs_read_c(file, offset, dst, size);
    if (r == WL_ERR_IO && fs_reopen(file, NULL)) {
        r = offset + size <= file->size ? fs_read_c(file, offset, dst, size) : WL_ERR_RANGE;
    }
    fs_count_read(false, r == WL_OK ? size : 0u, wl_platform_fs_clock_us() - t0);
    if (r == WL_OK) {
        fs_card_read(file, offset, size);
    }
    return r;
}

// The C library's read of all `size` bytes at `offset`.
static WlResult fs_read_c(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size) {
    fs_note_part(file, offset, size);
    if (fs_c_lseek(file->fd, (off_t)offset, SEEK_SET) != (off_t)offset) {
        return WL_ERR_IO;
    }
    uint8_t *p = dst;
    uint32_t left = size;
    while (left > 0) {
        ssize_t n = fs_sys_read(file, p, left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return WL_ERR_IO;
        }
        if (n == 0) {
            return WL_ERR_RANGE; // the file shrank under us
        }
        p += n;
        left -= (uint32_t)n;
    }
    return WL_OK;
}

static WlResult fs_write_all(const WlPlatformFile *file, const uint8_t *p, uint32_t left, bool *full);
static WlResult fs_write_at_c(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool *full);

// ---- growing files written ahead (fs.h) -------------------------------------------------------------------------

// A handle growing ahead: the file's bytes [at, at + fill) wait in buf (at + fill is its size), the bytes before at
// are on the card, and its length on the card is `reserved`.
typedef struct {
    uint8_t *buf; // WL_FS_GROW_STAGE bytes, aligned to 32: g_grow_buf[slot]'s
    uint32_t slot;
    uint64_t at;  // a sector's start
    uint32_t fill;
    uint64_t reserved;
    uint32_t head; // bytes of buf's first sector already in the file (not in buf): its rest through the C library
} FsGrow;

static atomic_uint g_grow_open;                     // handles growing ahead now
static atomic_uint g_grow_slots;                    // bit i: g_grow_buf[i] in use
static uint8_t *_Atomic g_grow_buf[WL_FS_GROW_FILES]; // taken once, at the first file that needs it, and kept

// A free buffer of WL_FS_GROW_STAGE bytes (*slot its index), taken from the heap the first time; NULL: all in use
// or no memory.
static uint8_t *fs_grow_buf_claim(uint32_t *slot) {
    for (uint32_t i = 0; i < WL_FS_GROW_FILES; i++) {
        if ((atomic_fetch_or(&g_grow_slots, 1u << i) & (1u << i)) != 0u) {
            continue;
        }
        uint8_t *b = atomic_load(&g_grow_buf[i]);
        if (b == NULL) {
            b = aligned_alloc(32, WL_FS_GROW_STAGE);
            atomic_store(&g_grow_buf[i], b);
        }
        if (b == NULL) {
            atomic_fetch_and(&g_grow_slots, ~(1u << i));
            return NULL;
        }
        *slot = i;
        return b;
    }
    return NULL;
}

// (the census's row: the buffers held)
static void fs_grow_census(void *user, WlMemCensusReport *out) {
    (void)user;
    for (uint32_t i = 0; i < WL_FS_GROW_FILES; i++) {
        out->bytes += atomic_load(&g_grow_buf[i]) != NULL ? WL_FS_GROW_STAGE : 0u;
    }
}

WlResult wl_platform_fs_grow_reserve(void) {
    WlResult r = WL_OK;
    for (uint32_t i = 0; i < WL_FS_GROW_FILES; i++) {
        uint8_t *b = NULL;
        if (atomic_load(&g_grow_buf[i]) == NULL && (b = aligned_alloc(32, WL_FS_GROW_STAGE)) == NULL) {
            r = WL_ERR_NOMEM;
            continue;
        }
        uint8_t *none = NULL;
        if (b != NULL && !atomic_compare_exchange_strong(&g_grow_buf[i], &none, b)) {
            free(b); // (a file took one first)
        }
    }
    (void)wl_mem_census_add("card grow", fs_grow_census, NULL);
    return r;
}

WlResult wl_platform_fs_expect(WlPlatformFile *file, uint64_t bytes) {
    if (file == NULL || !atomic_load(&file->busy)) {
        return WL_ERR_ARG;
    }
    if (file->dirty || file->grow != NULL) {
        return WL_ERR_STATE;
    }
    file->expect = bytes;
    return WL_OK;
}

#ifndef WL_FS_SD_DRIVER
// The fake card's straight write (fs_posix.inc's contract above): the bytes through pwrite, its commands counted.
static WlResult fs_bulk_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool tail) {
    const uint8_t *p = src;
    uint32_t commands = 0;
    bool full = false;
    if (atomic_exchange(&file->stale, false)) {
        fake_sync(file); // (the Wii syncs before it maps the file again, and checks its first map)
        if (!fake_map(file, !fk_file(file)->checked, atomic_exchange(&file->remap, false))) {
            return WL_ERR_UNSUPPORTED; // (its clusters not mapped: libfat writes it)
        }
        fk_file(file)->checked = true;
    }
    if (fk_file(file)->off) {
        return WL_ERR_UNSUPPORTED;
    }
    uint32_t body = tail && size >= 512u ? size - 512u : size;
    WlFsFaultFn fault = atomic_load(&g_fault_fn);
    if (body > 0u && fault != NULL && fault(atomic_load(&g_fault_user), file->path, true)) {
        return WL_ERR_IO;
    }
    for (uint32_t done = 0; done < body;) {
        ssize_t n = pwrite(file->fd, p + done, body - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return WL_ERR_IO;
        }
        done += (uint32_t)n;
    }
    commands += fake_straight(file, offset, body, ((uintptr_t)src & 31u) == 0u);
    if (body < size) {
        if (fs_write_at_c(file, offset + body, p + body, 512u, &full) != WL_OK) {
            return WL_ERR_IO;
        }
        commands++;
    }
    wl_fs_note_grow_write(body, 0u, commands);
    return WL_OK;
}

// (xi, 2026-11-23) The fake card's fixed-size handle (fs.h, "A fixed-size file"): an SD file of whole sectors with
// the straight writes on, its map made (and checked) now as the Wii's open makes it
static WlResult fs_fixed_open(WlPlatformFile *file) {
    if (!wl_platform_fs_straight_write() || !fake_card(file) || file->size == 0u || (file->size & 511u) != 0u) {
        return WL_ERR_UNSUPPORTED;
    }
    atomic_store(&file->stale, false);
    if (!fake_map(file, !fk_file(file)->checked, atomic_exchange(&file->remap, false)) || fk_file(file)->off) {
        return WL_ERR_UNSUPPORTED;
    }
    fk_file(file)->checked = true;
    return WL_OK;
}

// ... and its transfers: the bytes through pread/pwrite (the fault hook's failure an I/O error), the commands counted
static WlResult fs_fixed_io(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size,
                            uint32_t *commands) {
    WlFsFaultFn fault = atomic_load(&g_fault_fn);
    if (fault != NULL && fault(atomic_load(&g_fault_user), file->path, write)) {
        return WL_ERR_IO;
    }
    uint8_t *p = buf;
    for (uint32_t done = 0; done < size;) {
        ssize_t n = write ? pwrite(file->fd, p + done, size - done, (off_t)(offset + done))
                          : pread(file->fd, p + done, size - done, (off_t)(offset + done));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n == 0 && !write && file->mode == WL_FILE_FIXED_READ) {
            // (wl_platform_fs_read_sectors: the last sector past the file's size, which the card's cluster holds;
            // the fake card's are zeros)
            memset(p + done, 0, size - done);
            break;
        }
        if (n <= 0) {
            return WL_ERR_IO;
        }
        done += (uint32_t)n;
    }
    *commands = file->mode == WL_FILE_FIXED_READ ? fake_fixed_read(file, offset, size, (uintptr_t)buf)
                                                 : fake_fixed(file, write, offset, size);
    return WL_OK;
}

// (xi, 2026-11-23) The fake card's read-only fixed handle (fs.h, "A fixed-size file, read only"): an SD file with
// bytes, mapped now as the Wii's open maps it; `check`, its map checked as the Wii checks it (a sector of the last
// cluster read through libfat, then straight from the card)
static WlResult fs_fixed_read_open(WlPlatformFile *file, bool check) {
    if (!fake_card(file) || file->size == 0u) {
        return WL_ERR_UNSUPPORTED;
    }
    WlFsFaultFn fault = atomic_load(&g_fault_fn);
    if (fault != NULL && fault(atomic_load(&g_fault_user), file->path, false)) {
        return WL_ERR_UNSUPPORTED; // (the Wii's map or its check read failed: the caller's old way)
    }
    fake_fixed_read_map(file, check);
    return WL_OK;
}
#endif

// Whether a write of `size` bytes at `start` makes `file` grow ahead (fs.h).
// A file that expects to be large from its first write; every new file past WL_FS_GROW_AFTER with "sdgrowall".
static bool fs_grow_wanted(const WlPlatformFile *file, uint64_t start, uint32_t size) {
    bool large = file->expect >= WL_FS_GROW_EXPECT_MIN ||
                 (wl_platform_fs_grow_all() && (size >= WL_FS_WRITE_MIN || file->size + size >= WL_FS_GROW_AFTER));
    return large && file->grow == NULL && !file->grow_off && file->mode == WL_FILE_WRITE_NEW && file->fd >= 0 &&
           file->virt == NULL && start == file->size && wl_platform_fs_grow_ahead() && fs_bulk_ok(file);
}

static void fs_grow_free(WlPlatformFile *file) {
    FsGrow *g = file->grow;
    if (g != NULL) {
        atomic_fetch_and(&g_grow_slots, ~(1u << g->slot)); // (the buffer kept for the next)
        free(g);
        file->grow = NULL;
        atomic_fetch_sub(&g_grow_open, 1u);
    }
}

// The handle made to grow ahead from its size (a part sector at its end stays FatFs's: the buffer's head). False:
// refused.
static bool fs_grow_begin(WlPlatformFile *file) {
    if (atomic_fetch_add(&g_grow_open, 1u) >= WL_FS_GROW_FILES) {
        atomic_fetch_sub(&g_grow_open, 1u);
        file->grow_off = true;
        wl_fs_note_grow_refused(WL_FS_GROW_BUSY);
        return false;
    }
    FsGrow *g = calloc(1, sizeof *g);
    uint32_t slot = 0;
    uint8_t *buf = g != NULL ? fs_grow_buf_claim(&slot) : NULL;
    if (g == NULL || buf == NULL) {
        free(g);
        atomic_fetch_sub(&g_grow_open, 1u);
        file->grow_off = true;
        wl_fs_note_grow_refused(WL_FS_GROW_NOMEM);
        return false;
    }
    g->buf = buf;
    g->slot = slot;
    g->at = file->size / 512u * 512u;
    g->fill = (uint32_t)(file->size - g->at);
    g->reserved = file->size;
    g->head = g->fill;
    file->grow = g;
    wl_fs_note_grow_file();
    return true;
}

// The file's length on the card made at least `end`: WL_ERR_LIMIT when the card could not (full).
static WlResult fs_grow_room(WlPlatformFile *file, FsGrow *g, uint64_t end) {
    if (end <= g->reserved) {
        return WL_OK;
    }
    uint64_t want = file->expect != 0u ? wl_fs_grow_reserve_for(file->expect, end, fs_bulk_cluster())
                                       : wl_fs_grow_reserve(end, fs_bulk_cluster());
    if (want < end) {
        return WL_ERR_LIMIT;
    }
    struct stat st;
    int ok = fs_c_ftruncate(file->fd, (off_t)want);
    uint64_t got = fs_c_fstat(file->fd, &st) == 0 ? (uint64_t)st.st_size : g->reserved;
#ifndef WL_FS_SD_DRIVER
    if (fake_card(file)) {
        fake_resize(file, g->reserved, got);
    }
#endif
    if (got != g->reserved) {
        g->reserved = got;
        fs_path_changed(file->path, NULL); // (its clusters: every map made again, its own too)
        wl_fs_note_grow_step();
    }
    return ok == 0 && got >= end ? WL_OK : WL_ERR_LIMIT; // (FatFs clips an f_lseek the card cannot hold)
}

// What the buffer holds to the card (whole sectors; but `last`, its fill reaches a multiple of the buffer), room
// made first. A head sector's new bytes go through the C library (FatFs's window holds that sector: it is never
// written straight), the rest straight to the card (its last sector through the C library when `last`).
static WlResult fs_grow_drain(WlPlatformFile *file, FsGrow *g, bool last) {
    uint32_t bytes = (g->fill + 511u) / 512u * 512u;
    if (g->fill == g->head) {
        return WL_OK; // (nothing new)
    }
    memset(g->buf + g->fill, 0, bytes - g->fill); // (past the file's end: trimmed off)
    WlResult r = fs_grow_room(file, g, g->at + bytes);
    uint32_t skip = 0;
    if (r == WL_OK && g->head != 0u) {
        bool full = false;
        uint32_t end = g->fill < 512u ? g->fill : 512u;
        r = fs_write_at_c(file, g->at + g->head, g->buf + g->head, end - g->head, &full);
        skip = 512u;
    }
    if (r == WL_OK && bytes > skip) {
        r = fs_bulk_write(file, g->at + skip, g->buf + skip, bytes - skip, last);
    }
    if (r == WL_OK) {
        g->head = 0;
        g->at += g->fill;
        g->fill = 0;
    }
    return r;
}

// The handle reopened after an I/O error (FatFs keeps it on the open file: R20), its size kept (the card's is the
// length grown ahead).
static bool fs_grow_reopen(WlPlatformFile *file) {
    uint64_t size = file->size;
    bool ok = fs_reopen(file, NULL);
    file->size = size;
    return ok;
}

// The handle let go of growing ahead: what its buffer holds written, the file trimmed to its size, the descriptor
// at its end. `early`: before its close. `r`: how the growing went (anything but WL_OK: the buffer written through
// the C library, the handle refused from now on).
static WlResult fs_grow_end(WlPlatformFile *file, WlResult r, bool early) {
    FsGrow *g = file->grow;
    if (g == NULL) {
        return r;
    }
    if (r == WL_OK) {
        r = fs_grow_drain(file, g, true);
    }
    WlResult out = WL_OK;
    if (r != WL_OK) {
        // (the C library writes the bytes the buffer holds, in place: the file's length on the card covers them)
        wl_fs_note_grow_refused(r == WL_ERR_LIMIT ? WL_FS_GROW_FULL : WL_FS_GROW_FAILED);
        file->grow_off = true;
        bool full = false;
        uint32_t n = g->fill - g->head;
        out = n > 0u ? fs_write_at_c(file, g->at + g->head, g->buf + g->head, n, &full) : WL_OK;
        if (out == WL_ERR_IO && !full && fs_grow_reopen(file)) {
            out = fs_write_at_c(file, g->at + g->head, g->buf + g->head, n, &full);
        }
        if (out == WL_OK) {
            g->at += g->fill;
            g->fill = 0;
        }
    }
    if (g->reserved != file->size) {
        bool cut = fs_c_ftruncate(file->fd, (off_t)file->size) == 0 ||
                   (fs_grow_reopen(file) && fs_c_ftruncate(file->fd, (off_t)file->size) == 0);
        if (!cut) {
            out = WL_ERR_IO;
        } else {
#ifndef WL_FS_SD_DRIVER
            if (fake_card(file)) {
                fake_resize(file, g->reserved, file->size);
            }
#endif
            wl_fs_note_grow_trim(g->reserved > file->size ? g->reserved - file->size : 0u, early);
            fs_path_shrunk(file->path, NULL); // (the clusters past its size freed: FatFs may grow it elsewhere)
        }
    }
    if (fs_c_lseek(file->fd, (off_t)file->size, SEEK_SET) != (off_t)file->size) {
        out = WL_ERR_IO;
    }
    fs_grow_free(file);
    return out;
}

// `size` bytes from `src` at the end of a handle growing ahead (fs_grow_begin first).
static WlResult fs_grow_append(WlPlatformFile *file, const void *src, uint32_t size) {
    FsGrow *g = file->grow;
    const uint8_t *p = src;
    file->dirty = true;
    file->unsynced = true;
    WlResult r = WL_OK;
    while (size > 0u && r == WL_OK) {
        uint32_t limit = WL_FS_GROW_STAGE - (uint32_t)(g->at % WL_FS_GROW_STAGE); // (drained at the buffer's multiples)
        if (g->fill == 0u && limit == WL_FS_GROW_STAGE && ((uintptr_t)p & 31u) == 0u && size >= WL_FS_GROW_STAGE) {
            // the caller's buffer straight to the card: its whole buffers
            uint32_t n = size / WL_FS_GROW_STAGE * WL_FS_GROW_STAGE;
            r = fs_grow_room(file, g, g->at + n);
            if (r == WL_OK) {
                r = fs_bulk_write(file, g->at, p, n, false);
            }
            if (r == WL_OK) {
                g->at += n;
                file->size += n;
                p += n;
                size -= n;
            }
            continue;
        }
        uint32_t c = limit - g->fill < size ? limit - g->fill : size;
        memcpy(g->buf + g->fill, p, c);
        g->fill += c;
        file->size += c;
        p += c;
        size -= c;
        if (g->fill == limit) {
            r = fs_grow_drain(file, g, false);
        }
    }
    if (r != WL_OK) {
        // the buffer through the C library and the file trimmed, then the rest of the call after it
        r = fs_grow_end(file, r, true);
        bool full = false;
        if (r == WL_OK && size > 0u) {
            r = fs_write_at_c(file, file->size, p, size, &full);
            if (r == WL_OK) {
                file->size += size;
            }
        }
    }
    return r;
}

// Before any other use of the handle than an append: what it holds written and the file trimmed (fs_grow_end).
static WlResult fs_grow_settle(WlPlatformFile *file) {
    return file->grow != NULL ? fs_grow_end(file, WL_OK, true) : WL_OK;
}

static WlResult fs_write_call(WlPlatformFile *file, const void *src, uint32_t size) {
    if (file == NULL || (src == NULL && size > 0)) {
        return WL_ERR_ARG;
    }
    if (file->virt != NULL || file->mode == WL_FILE_FIXED || file->mode == WL_FILE_FIXED_READ) {
        return WL_ERR_DENIED; // (fs.h, "A fixed-size file": no append)
    }
    if (file->grow != NULL) {
        return fs_grow_append(file, src, size);
    }
    off_t start = fs_c_lseek(file->fd, 0, SEEK_CUR);
    if (start >= 0 && fs_grow_wanted(file, (uint64_t)start, size) && fs_grow_begin(file)) {
        return fs_grow_append(file, src, size);
    }
    file->dirty = true;
    file->unsynced = true;
    fs_note_write(file, start >= 0 ? (uint64_t)start : 0u, size, start >= 0 ? file->size : 0u);
    fs_note_part(file, start >= 0 ? (uint64_t)start : 1u, size);
    bool full = false;
    WlResult r = fs_write_all(file, src, size, &full);
    if (r == WL_ERR_IO && !full && start >= 0 && fs_reopen(file, NULL)) {
        // (the whole call again from where it began: what it wrote before failing, written again)
        file->unsynced = true;
        r = fs_c_lseek(file->fd, start, SEEK_SET) == start ? fs_write_all(file, src, size, &full) : WL_ERR_IO;
    }
    off_t pos = fs_c_lseek(file->fd, 0, SEEK_CUR);
    if (pos >= 0 && (uint64_t)pos > file->size) {
        file->size = (uint64_t)pos;
    }
    return r;
}

WlResult wl_platform_fs_write(WlPlatformFile *file, const void *src, uint32_t size) {
    uint32_t b = file != NULL ? fs_boost_begin(file) : 0u;
    WlResult r = fs_write_call(file, src, size);
    fs_boost_end(b);
    return r;
}

static WlResult fs_flush_call(WlPlatformFile *file) {
    if (file == NULL) {
        return WL_ERR_ARG;
    }
    if (file->virt != NULL || file->mode == WL_FILE_FIXED || file->mode == WL_FILE_FIXED_READ) {
        return WL_OK; // (a fixed handle's bytes are on the card already: fs.h)
    }
    WlResult gr = fs_grow_settle(file);
    if (gr != WL_OK) {
        return gr;
    }
#ifndef WL_FS_SD_DRIVER
    if (fake_card(file)) {
        fake_sync(file);
    }
#endif
    if (fs_c_fsync(file->fd) != 0) {
        // (closing the old open file in the reopen syncs it once more: its result is the flush's)
        bool synced = false;
        if (!fs_reopen(file, &synced) || !synced) {
            return WL_ERR_IO;
        }
    }
    file->partial = false;
    file->unsynced = false;
    return WL_OK;
}

WlResult wl_platform_fs_flush(WlPlatformFile *file) {
    uint32_t b = file != NULL ? fs_boost_begin(file) : 0u;
    WlResult r = fs_flush_call(file);
    fs_boost_end(b);
    return r;
}

uint64_t wl_platform_fs_size(const WlPlatformFile *file) {
    return file != NULL ? file->size : 0;
}

static void fs_close_call(WlPlatformFile *file) {
    if (file == NULL || !atomic_load(&file->busy)) {
        return;
    }
    char written[WL_FS_PATH_MAX];
    bool notify = file->dirty && file->wpath[0] != '\0';
    if (notify) {
        memcpy(written, file->wpath, sizeof written);
    }
    if (file->grow != NULL && fs_grow_end(file, WL_OK, false) != WL_OK) {
        WL_LOG_W("FS", "%s: its last bytes or its trim to %u bytes failed at its close", file->path,
                 (unsigned)file->size);
    }
    fs_fast_forget(file);
    if (file->fd >= 0) {
#ifndef WL_FS_SD_DRIVER
        if (file->writer && fake_card(file)) {
            fake_sync(file); // (FatFs's close syncs)
            fake_close(file);
        }
#endif
        fs_c_close(file->fd);
        if (file->writer) {
            fs_path_changed(file->path, file); // (closed: what it wrote is on the device)
        }
    }
    file->fd = -1;
    file->virt = NULL;
    file->dirty = false;
    file->wpath[0] = '\0';
    file->path[0] = '\0';
    file->writer = false;
    file->unsynced = false;
    file->grow_off = false;
    file->expect = 0;
    atomic_store(&file->busy, false);
    if (notify) {
        wl_platform_fs_notify_written(written);
    }
}

void wl_platform_fs_close(WlPlatformFile *file) {
    uint32_t b = file != NULL && atomic_load(&file->busy) ? fs_boost_begin(file) : 0u;
    fs_close_call(file);
    fs_boost_end(b);
}

WlResult wl_platform_fs_rename(const char *from, const char *to) {
    char a[WL_FS_PATH_MAX + 64];
    char b[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(from, a, sizeof a);
    if (r == WL_OK) {
        r = fs_resolve(to, b, sizeof b);
    }
    if (r != WL_OK) {
        return r;
    }
    if (fs_c_rename(from, a, to, b) == 0) {
#ifndef WL_FS_SD_DRIVER
        if (strncmp(from, "sd:/", 4) == 0) {
            fake_rename(from, to);
        }
#endif
        wl_platform_fs_notify_written(to);
        return WL_OK;
    }
    int e = errno;
    struct stat st;
    if (fs_c_stat(from, a, &st) != 0) {
        return WL_ERR_NOT_FOUND; // the source is missing
    }
    // FAT cannot rename over an existing file: remove the target and try once more.
    if (fs_c_stat(to, b, &st) == 0 && !S_ISDIR(st.st_mode) && fs_c_unlink(to, b) == 0 &&
        fs_c_rename(from, a, to, b) == 0) {
#ifndef WL_FS_SD_DRIVER
        if (strncmp(from, "sd:/", 4) == 0) {
            fake_rename(from, to);
        }
#endif
        wl_platform_fs_notify_written(to);
        return WL_OK;
    }
    return fs_errno_result(e);
}

WlResult wl_platform_fs_remove(const char *path) {
    char real[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    if (fs_c_unlink(path, real) != 0) {
        return fs_errno_result(errno);
    }
#ifndef WL_FS_SD_DRIVER
    if (strncmp(path, "sd:/", 4) == 0) {
        fake_remove(path);
    }
#endif
    return WL_OK;
}

WlResult wl_platform_fs_mkdir(const char *path) {
    char real[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    if (fs_c_mkdir(path, real) == 0) {
        return WL_OK;
    }
    int e = errno;
    struct stat st;
    if (e == EEXIST && fs_c_stat(path, real, &st) == 0 && S_ISDIR(st.st_mode)) {
        return WL_OK;
    }
    return fs_errno_result(e);
}

bool wl_platform_fs_exists(const char *path) {
    char real[WL_FS_PATH_MAX + 64];
    struct stat st;
    if (wl_platform_fs_virtual_get(path, NULL, NULL)) {
        return true;
    }
    return fs_resolve(path, real, sizeof real) == WL_OK && fs_c_stat(path, real, &st) == 0;
}

// ---- Files at offsets, sizes, directories ------------------------------------------------------

// All `left` bytes written at the descriptor's position. *full: the card is full (a write of nothing).
static WlResult fs_write_all(const WlPlatformFile *file, const uint8_t *p, uint32_t left, bool *full) {
    *full = false;
    while (left > 0) {
        ssize_t n = fs_sys_write(file, p, left);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return WL_ERR_IO;
        }
        if (n == 0) {
            *full = true;
            return WL_ERR_IO; // card full
        }
        p += n;
        left -= (uint32_t)n;
    }
    return WL_OK;
}

static WlResult fs_write_at_c(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool *full) {
    *full = false;
    fs_note_part(file, offset, size);
    if (fs_c_lseek(file->fd, (off_t)offset, SEEK_SET) != (off_t)offset) {
        return WL_ERR_IO;
    }
    return fs_write_all(file, src, size, full);
}

static WlResult fs_write_at_call(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size) {
    if (file == NULL || (src == NULL && size > 0)) {
        return WL_ERR_ARG;
    }
    if (offset > 0xFFFFFFFFull) {
        return WL_ERR_RANGE;
    }
    if (file->virt != NULL || file->mode == WL_FILE_FIXED_READ) {
        return WL_ERR_DENIED;
    }
    if (file->mode == WL_FILE_FIXED) {
        return fs_fixed_call(file, true, offset, (void *)src, size);
    }
    if (offset == file->size && (file->grow != NULL || (fs_grow_wanted(file, offset, size) && fs_grow_begin(file)))) {
        return fs_grow_append(file, src, size); // (an append to a file growing ahead)
    }
    WlResult gr = fs_grow_settle(file);
    if (gr != WL_OK) {
        return gr;
    }
    file->dirty = true;
    file->unsynced = true;
    WlResult fr = fs_fast_write(file, offset, src, size); // (straight to the card, else WL_ERR_UNSUPPORTED)
    if (fr != WL_ERR_UNSUPPORTED) {
        return fr;
    }
    fs_note_write(file, offset, size, file->size);
    bool full = false;
    WlResult r = fs_write_at_c(file, offset, src, size, &full);
    if (r == WL_ERR_IO && !full && fs_reopen(file, NULL)) {
        file->unsynced = true;
        fs_note_write(file, offset, size, file->size);
        r = fs_write_at_c(file, offset, src, size, &full);
    }
    if (r == WL_OK && offset + size > file->size) {
        file->size = offset + size;
    }
    return r;
}

WlResult wl_platform_fs_write_at(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size) {
    uint32_t b = file != NULL ? fs_boost_begin(file) : 0u;
    WlResult r = fs_write_at_call(file, offset, src, size);
    fs_boost_end(b);
    return r;
}

// The C library's read of up to `size` bytes at `offset` (*got: how many; fewer at the file's end).
static WlResult fs_read_some_c(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size, uint32_t *got) {
    *got = 0;
    fs_note_part(file, offset, size);
    if (fs_c_lseek(file->fd, (off_t)offset, SEEK_SET) != (off_t)offset) {
        return WL_ERR_IO;
    }
    uint8_t *p = dst;
    while (*got < size) {
        ssize_t n = fs_sys_read(file, p + *got, size - *got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return WL_ERR_IO;
        }
        if (n == 0) {
            break; // the file shrank under us: what was there
        }
        *got += (uint32_t)n;
    }
    return WL_OK;
}

WlResult wl_platform_fs_read_some_at(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size,
                                     uint32_t *got) {
    if (file == NULL || got == NULL || (dst == NULL && size > 0)) {
        return WL_ERR_ARG;
    }
    *got = 0;
    if (offset >= file->size || size == 0) {
        return WL_OK;
    }
    if (offset + size > file->size) {
        size = (uint32_t)(file->size - offset);
    }
    if (file->virt != NULL) {
        memcpy(dst, file->virt + offset, size);
        *got = size;
        return WL_OK;
    }
    if (file->mode == WL_FILE_FIXED || file->mode == WL_FILE_FIXED_READ) {
        WlResult xr = file->mode == WL_FILE_FIXED ? fs_fixed_call(file, false, offset, dst, size)
                                                  : fs_fixed_read_call(file, offset, dst, size, false);
        *got = xr == WL_OK ? size : 0u;
        return xr;
    }
    WlResult gr = fs_grow_settle(file);
    if (gr != WL_OK) {
        return gr;
    }
    WlResult fr = fs_read_fast(file, offset, dst, size);
    if (fr != WL_ERR_UNSUPPORTED) {
        *got = fr == WL_OK ? size : 0u;
        return fr;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    WlResult r = fs_read_some_c(file, offset, dst, size, got);
    if (r == WL_ERR_IO && fs_reopen(file, NULL)) {
        r = fs_read_some_c(file, offset, dst, size, got);
    }
    if (r != WL_OK) {
        *got = 0;
        return r;
    }
    fs_count_read(false, *got, wl_platform_fs_clock_us() - t0);
    fs_card_read(file, offset, *got);
    return WL_OK;
}

WlResult wl_platform_fs_truncate(WlPlatformFile *file, uint64_t size) {
    if (file == NULL) {
        return WL_ERR_ARG;
    }
    if (size > 0xFFFFFFFFull) {
        return WL_ERR_RANGE;
    }
    if (file->virt != NULL || file->mode == WL_FILE_FIXED || file->mode == WL_FILE_FIXED_READ) {
        return WL_ERR_DENIED;
    }
    WlResult gr = fs_grow_settle(file);
    if (gr != WL_OK) {
        return gr;
    }
    file->dirty = true;
    file->unsynced = true;
    fs_path_shrunk(file->path, NULL); // (clusters freed or added)
#ifndef WL_FS_SD_DRIVER
    if (fake_card(file)) {
        fake_resize(file, file->size, size);
    }
#endif
    if (fs_c_ftruncate(file->fd, (off_t)size) != 0) {
        if (!fs_reopen(file, NULL) || fs_c_ftruncate(file->fd, (off_t)size) != 0) {
            return WL_ERR_IO;
        }
        file->unsynced = true;
    }
    file->size = size;
    return WL_OK;
}

static void fs_stat_from(const struct stat *st, WlPlatformStat *out) {
    out->is_dir = S_ISDIR(st->st_mode);
    out->size = out->is_dir ? 0 : (uint64_t)st->st_size;
    out->mtime_us = st->st_mtime > 0 ? (uint64_t)st->st_mtime * 1000000ull : 0;
    out->read_only = (st->st_mode & S_IWUSR) == 0;
}

WlResult wl_platform_fs_stat(const char *path, WlPlatformStat *out) {
    if (out == NULL) {
        return WL_ERR_ARG;
    }
    char real[WL_FS_PATH_MAX + 64];
    const void *vbytes;
    uint32_t vsize;
    if (wl_platform_fs_virtual_get(path, &vbytes, &vsize)) {
        memset(out, 0, sizeof *out);
        out->size = vsize;
        out->read_only = true;
        return WL_OK;
    }
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    struct stat st;
    if (fs_c_stat(path, real, &st) != 0) {
        return fs_errno_result(errno);
    }
    fs_stat_from(&st, out);
    return WL_OK;
}

WlResult wl_platform_fs_fstat(WlPlatformFile *file, WlPlatformStat *out) {
    if (file == NULL || out == NULL) {
        return WL_ERR_ARG;
    }
    if (file->virt != NULL) {
        memset(out, 0, sizeof *out);
        out->size = file->size;
        out->read_only = true;
        return WL_OK;
    }
    struct stat st;
    if (fs_c_fstat(file->fd, &st) != 0) {
        return WL_ERR_IO;
    }
    fs_stat_from(&st, out);
    out->size = file->size; // what this handle wrote, even before the device has it
    return WL_OK;
}

WlResult wl_platform_fs_rmdir(const char *path) {
    char real[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    if (fs_c_rmdir(path, real) == 0) {
        return WL_OK;
    }
    int e = errno;
    // (libfat answers a directory with entries in it with EPERM, not ENOTEMPTY; FAT has no other
    // permission than the read-only attribute, which also means the directory stays)
    return (e == ENOTEMPTY || e == EEXIST || e == EBUSY || e == EPERM || e == EACCES) ? WL_ERR_DENIED
                                                                                    : fs_errno_result(e);
}

struct WlPlatformDir {
    atomic_bool busy;
    DIR *stream;
    char path[WL_FS_PATH_MAX + 64]; // the C library's path of the directory, for each entry's stat
    char given[WL_FS_PATH_MAX];     // ... and ours (each entry's stat counted: fs.h, "libfat's transfers by call")
};

static WlPlatformDir g_dirs[WL_FS_MAX_DIRS];

WlResult wl_platform_fs_dir_open(const char *path, WlPlatformDir **out) {
    if (out == NULL) {
        return WL_ERR_ARG;
    }
    char real[WL_FS_PATH_MAX + 64];
    WlResult r = fs_resolve(path, real, sizeof real);
    if (r != WL_OK) {
        return r;
    }
    WlPlatformDir *d = NULL;
    for (uint32_t i = 0; i < WL_FS_MAX_DIRS && d == NULL; i++) {
        bool expected = false;
        if (atomic_compare_exchange_strong(&g_dirs[i].busy, &expected, true)) {
            d = &g_dirs[i];
        }
    }
    if (d == NULL) {
        return WL_ERR_LIMIT;
    }
    uint32_t t = fs_call_begin(WL_FS_CALL_LIST, path, true);
    d->stream = opendir(real);
    fs_call_end(t);
    if (d->stream == NULL) {
        int e = errno;
        atomic_store(&d->busy, false);
        return fs_errno_result(e);
    }
    size_t n = strlen(real);
    while (n > 1 && real[n - 1] == '/') {
        real[--n] = '\0';
    }
    memcpy(d->path, real, n + 1);
    snprintf(d->given, sizeof d->given, "%s", path);
    *out = d;
    return WL_OK;
}

WlResult wl_platform_fs_dir_next(WlPlatformDir *dir, char *name, size_t name_cap, WlPlatformStat *st) {
    if (dir == NULL || name == NULL || name_cap == 0) {
        return WL_ERR_ARG;
    }
    for (;;) {
        uint32_t t = fs_call_begin(WL_FS_CALL_LIST, NULL, false);
        struct dirent *e = readdir(dir->stream);
        fs_call_end(t);
        if (e == NULL) {
            return WL_ERR_NOT_FOUND;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        size_t len = strlen(e->d_name);
        size_t keep = len < name_cap - 1 ? len : name_cap - 1;
        memcpy(name, e->d_name, keep);
        name[keep] = '\0';
        if (st != NULL) {
            char full[2 * (WL_FS_PATH_MAX + 64)], ours[2 * WL_FS_PATH_MAX];
            struct stat s;
            memset(st, 0, sizeof *st);
            int n = snprintf(full, sizeof full, "%s/%s", dir->path, e->d_name);
            int m = snprintf(ours, sizeof ours, "%s/%s", dir->given, e->d_name);
            const char *given = m > 0 && (size_t)m < sizeof ours ? ours : NULL; // (NULL: its folders not counted)
            if (n > 0 && (size_t)n < sizeof full && fs_c_stat(given, full, &s) == 0) {
                fs_stat_from(&s, st);
            }
        }
        return WL_OK;
    }
}

void wl_platform_fs_dir_rewind(WlPlatformDir *dir) {
    if (dir != NULL) {
        uint32_t t = fs_call_begin(WL_FS_CALL_LIST, NULL, false);
        rewinddir(dir->stream);
        fs_call_end(t);
    }
}

void wl_platform_fs_dir_close(WlPlatformDir *dir) {
    if (dir == NULL || !atomic_load(&dir->busy)) {
        return;
    }
    uint32_t t = fs_call_begin(WL_FS_CALL_LIST, NULL, false);
    closedir(dir->stream);
    fs_call_end(t);
    dir->stream = NULL;
    atomic_store(&dir->busy, false);
}
