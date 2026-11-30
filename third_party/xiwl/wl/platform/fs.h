// SPDX-License-Identifier: MIT
// Asynchronous file reads and the read-speed measurement platform-independent, on
// top of the blocking file API in platform.h and the IO thread in io.h. The main thread submits
// reads and polls completions without ever waiting for the card; the data lands directly in the
// caller's buffer (which must stay valid until the completion is polled).
//
// Threading: wl_fs_start / _stop / _read_async / _measure_async / wl_fs_poll are main-thread
// only (they wrap the IO thread's single-producer queues). wl_fs_read_sync, wl_fs_measure_read,
// wl_fs_file_size and wl_fs_last_speed may be called from any thread.
// The IO thread owns the handler; other jobs (an archive reader, a decompressor) register through
// wl_fs_set_fallback_handler and come back from wl_fs_poll with their raw job.
#pragma once

#include "wl/platform/fat_map.h"
#include "wl/platform/io.h"
#include "wl/platform/platform.h"

#define WL_FS_QUEUE_DEPTH WL_IO_QUEUE_DEPTH

// Starts the IO thread with the file handler (wl_mem_init first). WL_ERR_STATE if running.
WlResult wl_fs_start(void);
// Finishes the queued jobs and stops the thread. Unpolled completions are discarded.
void wl_fs_stop(void);
bool wl_fs_running(void);

// Jobs whose op is not a file op (>= WL_FS_OP_USER) go to `handler` on the IO thread. Set it
// before submitting such jobs; NULL removes it (such jobs then complete with WL_ERR_UNSUPPORTED).
#define WL_FS_OP_USER 0x100u
void wl_fs_set_fallback_handler(WlIoHandler handler, void *user);

// "sd:/..." or "usb:/..." -> device; false when the prefix is neither.
bool wl_fs_path_device(const char *path, WlDevice *out);

typedef enum { WL_FS_OP_READ = 1, WL_FS_OP_MEASURE = 2 } WlFsOp;

typedef struct {
    uint32_t id;         // returned by the submit call
    uint32_t op;         // WlFsOp, or the fallback handler's op
    int32_t result;      // WL_OK or a WL_ERR_* (WL_ERR_NOT_FOUND for a missing file)
    uint32_t bytes;      // bytes read (the whole `size` on success, 0 on error)
    uint32_t elapsed_us; // time spent on the device, open and close included for reads
    void *user;          // the pointer given at submit
    WlIoJob raw;         // the finished job (for fallback ops)
} WlFsDone;

// Reads exactly `size` bytes at `offset` of `path` into `dst`. WL_ERR_LIMIT when the queue is
// full (poll first); the path is copied, `dst` is not.
WlResult wl_fs_read_async(const char *path, uint64_t offset, void *dst, uint32_t size, void *user,
                          uint32_t *out_id);
// Sequentially reads up to `max_bytes` (0 = the whole file) of `path` in `scratch_size` chunks
// into `scratch`, timing only the reads; the result is recorded as the device's last speed.
WlResult wl_fs_measure_async(const char *path, void *scratch, uint32_t scratch_size,
                             uint32_t max_bytes, void *user, uint32_t *out_id);
// Next finished job in submission order; false when none is ready.
bool wl_fs_poll(WlFsDone *out);

// Blocking forms for boot code and tests (same semantics, on the calling thread).
WlResult wl_fs_read_sync(const char *path, uint64_t offset, void *dst, uint32_t size);
WlResult wl_fs_file_size(const char *path, uint64_t *out_size);

typedef struct {
    WlDevice device;
    uint32_t bytes;      // bytes read in the measurement
    uint32_t elapsed_us;
    uint32_t kib_per_s;  // bytes / 1024 per second; 0 = never measured
    uint32_t chunk;      // chunk size used
} WlFsSpeed;

WlResult wl_fs_measure_read(const char *path, void *scratch, uint32_t scratch_size,
                            uint32_t max_bytes, WlFsSpeed *out);
// The most recent measurement of `device` (what the debug overlay prints). False when none yet.
bool wl_fs_last_speed(WlDevice device, WlFsSpeed *out);

// The SD card's reads through libfat against reads straight from the card (wl_platform_fs_fast_set)
// on one big file, each logged: 16 MB from its start in 256 KB reads, 100 reads of 64 KB at offsets
// anywhere, 200 reads of a 4 KB page anywhere (the same offsets both ways, the bytes compared). KiB/s
// [0] through libfat, [1] straight from the card (on the host both read through the C library). The
// setting is as it was afterwards. About half a minute on a slow card.
typedef struct {
    uint32_t seq_kib_s[2], big_kib_s[2], page_kib_s[2];
    uint32_t map_us; // the first read straight from the card, which maps the file
    bool direct;     // reads went straight to the card
    bool same;       // the bytes read both ways were the same
} WlFsSpeedCompare;
WlResult wl_fs_speed_compare(const char *path, WlFsSpeedCompare *out);

// The end of MEM2 that IOS may DMA into, as a physical address: libogc's IPC buffer's end (rvl.ld: the buffer
// 0x933E0000-0x93400000). Above it the last 12 MB of MEM2 are IOS's own work area, which OSGetMEM2ArenaHi already
// deducts ("more than 12MB of the last half of MEM2 is reserved as a system work area": the OSGetMEM2ArenaHi
// reference); a DMA there writes over IOS or fails. fs_wii.c takes the running value from IPC_GetBufferHi.
#define WL_FS_MEM2_DMA_END 0x13400000u

// Whether IOS can DMA into [addr, addr + n) on the Wii: the cached (0x8..., 0x9...) or uncached
// (0xC..., 0xD...) BAT views of MEM1's 24 MB and of MEM2 up to `mem2_end` (a physical address; Operating
// System, RVL-06-0042-001-D, 3.1 p.18). libogc's IPC passes a buffer's address with its top two bits cleared
// as its physical address, so any other address (a page-table EA) is a transfer to somewhere else. fs_wii.c
// bounces an SD transfer that fails this. Pure, so the host tests it.
static inline bool wl_fs_dma_ok_below(uintptr_t addr, uint32_t n, uint32_t mem2_end) {
    uint64_t a = (uint64_t)addr, top = a & 0xC0000000u, phys = a & 0x3FFFFFFFu, end = phys + n;
    if (a > 0xFFFFFFFFu || (top != 0x80000000u && top != 0xC0000000u)) {
        return false;
    }
    return end <= 0x01800000u || (phys >= 0x10000000u && end <= mem2_end && mem2_end <= 0x14000000u);
}
static inline bool wl_fs_dma_ok(uintptr_t addr, uint32_t n) {
    return wl_fs_dma_ok_below(addr, n, WL_FS_MEM2_DMA_END);
}

// ---- The card's commands: retries, counts, and how a handle that writes reads (fs_wii.c, fs_posix.inc) ----

// A failed transfer of the SD card's driver is tried again this many times, WL_FS_RETRY_PAUSE_US apart: libogc's
// driver (wiisd.c) retries nothing, and a transient failure (a CRC error, a busy timeout) would otherwise reach
// FatFs, which keeps a disk error on the open file until it is reopened (ff.c: fp->err). A handle whose call
// still fails with WL_ERR_IO is then reopened once (same path and mode, nothing truncated) and the call made
// again. Off (as before 2026-10-27): wl_platform_fs_retry_set(false), the title folder's "sdretryold".
#define WL_FS_RETRIES 2u
#define WL_FS_RETRY_PAUSE_US 2000u
void wl_platform_fs_retry_set(bool on);
bool wl_platform_fs_retry(void);
// Handles reopened after an I/O error, and the reopens that failed (the handle then fails as before)
void wl_platform_fs_reopens(uint32_t *reopened, uint32_t *failed);

// libfat's cache over the SD card (fs_wii.c; the host's fake card models it): libdvm's pages of 64 sectors (32 KB),
// LRU. FatFs reads every folder of a path from the volume's root down at each open, stat, listing or change (ff.c
// follow_path), each folder's first cluster one page on a card whose data is aligned to them, so at libdvm's
// default of 4 pages (fatMountSimple's) a path through 5 or more folders misses on every folder every time: the
// first title's playlists (9 folders deep) made ~7000 page loads, ~20 s of the card, in each run's first minute
// (cards 30-43; wave 19 dvmreads, its walk replayed through 4 pages 6651 loads, 16 pages 76). WL_FS_SD_PAGES since
// 2026-11-01: their 512 KB (384 KB more) from the heap at the mount (libdvm's aligned_alloc, 32-byte aligned; a
// page IOS cannot DMA to goes through fs_wii.c's bounce, logged). Off: wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES_OLD)
// before the mount (the Xbox runtime: the app's argument switch=sdpagesold, as the mount precedes the title folder's
// files; WL_XB_SDPAGESOLD on the host). The count is had at the next mount (the fake card's: at once).
#define WL_FS_SD_PAGES 16u
#define WL_FS_SD_PAGES_OLD 4u
#define WL_FS_SD_PAGES_MAX 32u
void wl_platform_fs_sd_pages_set(uint32_t pages); // (1..WL_FS_SD_PAGES_MAX: clamped)
uint32_t wl_platform_fs_sd_pages(void);
// libdvm's cache with its straddle bug fixed (wl/platform/wii/dvm_cache_wii.c; wl/platform/README.md, "libdvm's
// cache"): libdvm 2.1.0 (libfat.a's dvm_cache.o) does not search again for the next page after a miss on a part
// page, so a call over two pages whose second is cached reloads that page from the card into a second entry (stale
// reads; a write the first entry's write-back later undoes) or, for whole pages, goes around it to the card. Every
// Wii program that links wl_platform has the fixed cache (a link that lists libfat before wl_platform fails: two
// dvmDiscCacheCreate); the mount's line names the cache the disc has. Off (as before 2026-11-22):
// wl_platform_fs_dvm_fix_set(false), "dvmcacheold": the same code with libdvm 2.1.0's logic, bug and all; the
// host's fake card models the bug then. Had at once, call by call (the cache keeps no state of it between calls). The CMake option
// WL_DVM_CACHE_LIBFAT links libfat's own object instead (this switch then does nothing on the Wii).
void wl_platform_fs_dvm_fix_set(bool on);
bool wl_platform_fs_dvm_fix(void);

// Runs `op` until it succeeds, at most 1 + `retries` times, `pause` (may be NULL) between: whether it succeeded.
// *tries (may be NULL): the calls made. Pure (the host's tests drive it with a driver that fails N times).
bool wl_fs_retry(bool (*op)(void *user), void *user, uint32_t retries, void (*pause)(void *user), uint32_t *tries);

// For tests: called before each read or write of a file's descriptor; true makes that call fail as an I/O error
// would (EIO). NULL (the default) turns it off; it costs a pointer test per call.
typedef bool (*WlFsFaultFn)(void *user, const char *path, bool write);
void wl_platform_fs_fault_set(WlFsFaultFn fn, void *user);

// How a read straight from the SD card is made for a handle (fs_wii.c): a handle that only reads goes to the
// card; one that writes goes to the card after a sync when it wrote since its last (FatFs's file buffer and FAT
// window, then libdvm's cache flushed: everything it wrote is on the card, and libdvm's pages of it are clean),
// so its reads cost their own sectors and not libdvm's 32 KB pages (libdvm 2.1.0 dvm_cache.c: a transfer that is
// not a whole aligned page loads the page first). `writer_old` ("sdwriterold"): a handle that writes reads
// through libdvm's cache, as before 2026-10-27. Pure.
typedef enum { WL_FS_READ_CARD, WL_FS_READ_SYNC_CARD, WL_FS_READ_CACHED } WlFsReadPath;
static inline WlFsReadPath wl_fs_read_path(bool writer, bool unsynced, bool writer_old) {
    if (!writer) {
        return WL_FS_READ_CARD;
    }
    if (writer_old) {
        return WL_FS_READ_CACHED;
    }
    return unsynced ? WL_FS_READ_SYNC_CARD : WL_FS_READ_CARD;
}
// Off: wl_platform_fs_writer_direct_set(false), the title folder's "sdwriterold" (the Wii only: the host reads
// through the C library).
void wl_platform_fs_writer_direct_set(bool on);
bool wl_platform_fs_writer_direct(void);

// The most sectors a command of a read straight from the SD card moves (fs_wii.c, along the file's runs): 256 by
// default (128 KB, as before 2026-11-01); a program whose reads are larger may raise it, up to
// WL_FS_READ_MAX_SECTORS_TOP (libogc's wiisd.c sends an aligned buffer's sectors as one command whatever their
// count, as the writes' 2 MB commands do). Clamped to [8, top]; the host's fake card counts with it.
#define WL_FS_READ_MAX_SECTORS 256u
#define WL_FS_READ_MAX_SECTORS_TOP 4096u
void wl_platform_fs_read_max_set(uint32_t sectors);
uint32_t wl_platform_fs_read_max(void);

// The SD card's commands counted by size (sectors: 1, 2-8, 9-64, 65-255, 256 and more), reads [0] and writes
// [1], with the time each class took on the card, and the transfers retried: the lever on the card's speed is
// a command's size (each costs a fixed time of milliseconds), so this says where the time went.
#define WL_FS_CMD_CLASSES 5u
typedef struct {
    uint32_t n[2][WL_FS_CMD_CLASSES];
    uint32_t us[2][WL_FS_CMD_CLASSES];
    uint32_t kib[2];     // KB moved
    uint32_t retried;    // transfers that failed once and were tried again
    uint32_t recovered;  // ... that then succeeded
} WlFsCmdCounts;
static inline uint32_t wl_fs_cmd_class(uint32_t sectors) {
    return sectors <= 1u ? 0u : sectors <= 8u ? 1u : sectors <= 64u ? 2u : sectors < 256u ? 3u : 4u;
}
// "sd: commands: reads 1:<n> <ms>ms, 2-8:..., ...; writes ...; <KB> KB read, <KB> KB written; <r> retried, <k>
// recovered" into out (cut to cap). Pure.
void wl_fs_cmd_format(const WlFsCmdCounts *c, char *out, size_t cap);
// The SD card's counts since the mount (zeros on the host). wl_platform_fs_sd_report logs, from outside libfat,
// the SD volume's line (FAT type, cluster size, data on libdvm's pages or not) once and the commands line when
// the counts changed: the mount comes before the log file opens, so its own line never reaches the card's log.
// fs_wii.c reports at each read straight from the card (the commands line at most once a minute); a program
// may call it once its log is open and before it leaves (the commands line then whenever the counts changed).
void wl_platform_fs_sd_counts(WlFsCmdCounts *out);
void wl_platform_fs_sd_report(void);

// ---- libfat's transfers by call (fs_posix.inc, fs_wii.c, fs_fake_card.inc) -------------------------------------

// Every call this file layer makes into the C library is counted by kind, with the folders its path walks (FatFs
// looks a path up from the volume's root, one folder at a time: ff.c follow_path, each folder's entries read from
// its first sector on; a folder's first cluster is one of libdvm's 32 KB pages on a card whose data is aligned to
// them), and the card's transfers libdvm makes while it runs (its page loads and write-backs, FatFs's whole
// pages: fs_wii.c sd_if_read / sd_if_write), each given to the call of the thread that made it. Our own reads and
// writes through libdvm's cache (a file's map, the volume's probe, a write straight to the card) are "ours"; a
// transfer outside any counted call (the mount, the C library's stdio) "other". Card 42 counted ~7000 reads of
// 9-64 sectors (~21 s of the card, ~210 MB) in each run's first minute that no read of a file explains: these say
// which calls made them (fs_wii.c logs the two lines with the commands line, at most once a minute). The kinds:
// open, look (stat, fstat, an entry's stat in a listing), list (opendir, readdir, rewinddir, closedir), change
// (mkdir, unlink, rename, rmdir), seek (lseek: FatFs follows the file's chain in the FAT), read, write, sync
// (fsync, close, ftruncate), ours, other. On the host the fake card loads a page of its own for each folder a
// path walks (fs_fake_card.inc: wl_platform_fs_sd_pages pages, LRU, apart from the files' pages), given to the
// call, and wl_platform_fs_sd_report logs the two lines when they changed (the Xbox kernel's status calls it).
typedef enum {
    WL_FS_CALL_OTHER,
    WL_FS_CALL_OPEN,
    WL_FS_CALL_LOOK,
    WL_FS_CALL_LIST,
    WL_FS_CALL_CHANGE,
    WL_FS_CALL_SEEK,
    WL_FS_CALL_READ,
    WL_FS_CALL_WRITE,
    WL_FS_CALL_SYNC,
    WL_FS_CALL_OURS,
    WL_FS_CALLS
} WlFsCall;
typedef struct {
    uint32_t calls[WL_FS_CALLS];
    uint32_t folders[WL_FS_CALLS];   // the folders their paths walk
    uint32_t reads[WL_FS_CALLS];     // libdvm's transfers from the card while they ran
    uint32_t read_kib[WL_FS_CALLS];
    uint32_t writes[WL_FS_CALLS];    // ... to it
    uint32_t write_kib[WL_FS_CALLS];
    uint32_t us[WL_FS_CALLS];        // their time, a wait for the card's lock included (0 on the host)
    uint32_t fat_reads;              // the reads of sectors before the volume's data (its FATs)
} WlFsCallCounts;
// The counts since the start (32-bit, modulo 2^32).
void wl_platform_fs_calls(WlFsCallCounts *out);
// One of the two lines into out (cut to cap): `paths` "sd: libfat's transfers for paths: open <n> calls (<f>
// folders): <r> reads <KB> KB, <w> writes <KB> KB, <ms> ms; look ...; list ...; change ...", else "sd: libfat's
// transfers for files: seek ...; read ...; write ...; sync ...; ours ...; other ...; <n> of the reads in the FATs".
// A kind with no calls and no transfers is left out ("none" when all are), its writes when it made none. Pure.
void wl_fs_calls_format(const WlFsCallCounts *c, bool paths, char *out, size_t cap);

// ---- The card's calls raised (fs_wii.c, fs_posix.inc) ---------------------------------------------------------

// A thread below the program's own (LWP priority 64: the log's writer at 8, the I/O thread at 32) that writes,
// flushes or closes a file on "sd:/", or makes any transfer on the card (libogc's driver, under its mutex), runs
// the call at priority 65 (just above the program's threads, below the network's and the audio's), then at its
// own again. Each IOS command blocks the thread until IOS answers; a thread that the program's threads keep from
// the processor then sat for the next gap in their work after each answer, with the card's mutex held: card 31's
// per-command times grew to 60-270 ms whatever the size (in one minute: writes of 1 sector 268 ms, of 9-64 sectors
// 245 ms, reads of 9-64 242 ms; its first minute 2.9 ms), the guest's own reads waiting for the mutex meanwhile.
// The raised call takes the processor only for FatFs's and libdvm's work between the commands (copies of at most
// a page). Off (as before 2026-10-27): wl_platform_fs_boost_set(false), the title folder's "sdboostold"
// (WL_XB_SDBOOSTOLD on the host, whose threads are never raised).
void wl_platform_fs_boost_set(bool on);
bool wl_platform_fs_boost(void);

// ---- A fixed-size file (xi, 2026-11-23: WL_FILE_FIXED; fs_wii.c, fs_posix.inc) -------------------------------

// A file made at its full size beforehand (the Wii port's swap file) opened with WL_FILE_FIXED is read and written in
// place, every sector straight between the card and the caller along the file's clusters (its FAT map, made once at
// the open): a call's contiguous run of clusters one command (of up to WL_FS_WRITE_MAX_SECTORS written, up to
// WL_FS_READ_MAX_SECTORS_TOP read), the SD card's lock held for each as for any transfer, and libdvm's cache kept
// coherent without a page loaded (dvm_cache_wii.h, wl_dvm_cache_wii_through: a page it holds over the sectors takes a
// write's bytes and gives a read its own). Nothing goes through libfat: FatFs never marks the file modified, so the
// handle is never unsynced and no read waits for a sync (the directory entry, every dirty page of libdvm's cache), and
// its close writes nothing. The calls take whole sectors inside the file, from or into a buffer aligned to 32 bytes
// (WL_ERR_ARG otherwise; WL_ERR_RANGE past its size); wl_platform_fs_write (an append) and wl_platform_fs_truncate are
// refused (WL_ERR_DENIED), wl_platform_fs_flush does nothing. The file must not be written through another handle
// while this one is open. The open fails with WL_ERR_UNSUPPORTED where this cannot be had (not an SD file, the card's
// volume not read, the straight writes off ("sdwriteold"), libfat's own libdvm cache linked, a file of no whole
// sectors, or its clusters not mapped): the caller opens it its old way. A failed transfer is WL_ERR_IO (no libfat
// retry: the caller's data is the caller's). The host's fake card (fs.h) does the same with pread/pwrite, its commands
// counted: none of libdvm's pages loaded and no sync.
// Whether `file` was written since its last sync (a read of it straight from the card would sync first); a
// WL_FILE_FIXED handle never is.
bool wl_platform_fs_unsynced(const WlPlatformFile *file);
// The WL_FILE_FIXED handles' calls since the start: reads and writes, their KB, commands and time (zeros where none);
// then the WL_FILE_FIXED_READ handles' (below): opens had, refused (WL_ERR_UNSUPPORTED: the caller's old way) and
// checked against libfat's bytes, and their reads (bytes modulo 4 GB), commands and time.
typedef struct {
    uint32_t reads, read_kib, read_commands, read_us;
    uint32_t writes, write_kib, write_commands, write_us;
    uint32_t failed;
    uint32_t ro_opens, ro_refused, ro_checked;
    uint32_t ro_reads, ro_read_bytes, ro_read_commands, ro_read_us, ro_failed;
} WlPlatformFsFixed;
void wl_platform_fs_fixed(WlPlatformFsFixed *out);

// ---- A fixed-size file, read only (xi, 2026-11-23: WL_FILE_FIXED_READ; fs_wii.c, fs_posix.inc) -------------------

// A file only read (the port's game data: FFXI's DAT files, which nothing writes while the game runs) opened with
// WL_FILE_FIXED_READ is read as the fixed-size handle is: its clusters mapped at the open (FAT map, fat_map.h), every
// read straight from the card along them, a run of contiguous clusters one command (up to WL_FS_READ_MAX_SECTORS_TOP),
// through wl_dvm_cache_wii_through (libdvm's pages over the sectors give theirs: coherent, none loaded). Nothing goes
// through libfat after the open, so a read never syncs, never loads a 32 KB page of libdvm's for part of one, and is
// not cut at a cluster (FatFs's f_read reads a cluster a command: storage-io R19). Unlike WL_FILE_FIXED it takes any
// size of file and wl_platform_fs_read_at and _read_some_at take any offset, size and buffer (a part sector at either
// end one command more, through the handle's sector bounce; whole sectors into a buffer not aligned to 32 bytes read
// a little above and moved down: fat_map.h wl_fat_read). wl_platform_fs_read_sectors below reads whole sectors with
// no part one. Writes, appends and truncates are refused (WL_ERR_DENIED); a flush does nothing. The file must not be
// written through another handle while this one is open (its map would be stale). The open fails with
// WL_ERR_UNSUPPORTED where this cannot be had (not an SD file, the card's volume not read, libfat's own libdvm cache
// linked, an empty file, its clusters not mapped, or the check below failed): the caller opens it its old way. The
// first opens' maps are checked (a sector of the last cluster read through libfat and straight from the card, as for
// the other straight reads: fs_wii.c fs_fast_map); after wl_platform_fs_fixed_check_set's count (8 by default) they
// are not (each check costs a libfat read of a 32 KB page; a map wrong once turns every straight read off: new opens
// are refused, and the reads of the WL_FILE_FIXED_READ handles already open fail with WL_ERR_UNSUPPORTED, for the
// caller's libfat way; the WL_FILE_FIXED handles, the swap's, keep reading straight). The
// host's fake card does the same with pread, its commands counted as the Wii sends them.
void wl_platform_fs_fixed_check_set(uint32_t opens);
// The most sectors a command of a WL_FILE_FIXED_READ handle's read moves: WL_FS_READ_MAX_SECTORS_RO (512, 256 KB) by
// default, clamped to [8, WL_FS_READ_MAX_SECTORS_TOP]. libdvm's cache lock is held across each command
// (wl_dvm_cache_wii_through), so every other card call (libfat's, the swap's fixed handle's) waits behind one: 256 KB
// is about 27 ms at 9.6 MB/s, against 2 MB's 210 ms; the top is the cap before 2026-11-23's review.
#define WL_FS_READ_MAX_SECTORS_RO 512u
void wl_platform_fs_fixed_read_max_set(uint32_t sectors);
// The handles a WL_FILE_FIXED_READ open leaves to the other modes: such an open takes a slot only below
// WL_FS_MAX_FILES - WL_FS_RO_RESERVE (WL_ERR_UNSUPPORTED past it, counted as refused: the caller's old way), so the
// port's game data never takes the last slots from its logs, traces and streams.
#define WL_FS_RO_RESERVE 32u
// Whole sectors of a WL_FILE_FIXED or WL_FILE_FIXED_READ handle straight from the card: `offset` and `size` multiples
// of 512, `dst` aligned to 32 bytes (WL_ERR_ARG otherwise), up to the file's size rounded up to a whole sector
// (WL_ERR_RANGE past it): the last sector's bytes past the file's size are whatever its cluster holds. One command a
// run of contiguous clusters. WL_ERR_UNSUPPORTED for any other handle.
WlResult wl_platform_fs_read_sectors(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size);
// The C library's descriptor of a handle's file (-1 for a virtual file), for a caller that keeps a WL_FILE_FIXED_READ
// handle beside its own calls on the file (fstat; a read through libfat where the straight one failed). The handle
// owns it: wl_platform_fs_close closes it.
int wl_platform_fs_fd(const WlPlatformFile *file);

// ---- Writes straight to the SD card (fs_wii.c, fs_posix.inc) ------------------------------------------------

// FatFs writes at most one cluster a command (ff.c f_write: storage-io R19), and libdvm loads a 32 KB page for any
// part of one (dvm_cache.c: R21), so libfat writes a large file at 3.5 MB/s where the card reads 7-17 MB/s. A write
// of whole sectors inside a file's clusters (its size not growing) goes straight to the card instead: the file's
// runs (its FAT map, fat_map.h) in commands of up to WL_FS_WRITE_MAX_SECTORS through libdvm's cache disc (whose
// pages over those sectors take the bytes: coherent with libfat), the last sector through libfat (FatFs then marks
// the file modified, so its next sync writes its time). Refused (libfat writes it, counted by reason): a write
// that grows the file, one not in whole aligned sectors or from a buffer not aligned to 32 bytes, a file another
// handle writes, and a file whose sector FatFs's one-sector window may hold (devkitPro's FatFs is built
// FF_FS_TINY: libfat's devoptab has a 40-byte file object; a part-sector access of the file through libfat
// loads it there, and a write past it would leave the window stale). Off (as before 2026-10-27):
// wl_platform_fs_straight_write_set(false), the title folder's "sdwriteold" (WL_XB_SDWRITEOLD on the host,
// which writes through the C library either way).
#define WL_FS_WRITE_MIN (32u << 10)
#define WL_FS_WRITE_MAX_SECTORS 4096u
void wl_platform_fs_straight_write_set(bool on);
bool wl_platform_fs_straight_write(void);

typedef enum {
    WL_FS_WRITE_STRAIGHT,
    WL_FS_WRITE_OFF,     // off ("sdwriteold"), or not an SD file read straight from the card
    WL_FS_WRITE_SMALL,   // under WL_FS_WRITE_MIN
    WL_FS_WRITE_PART,    // not whole aligned sectors, or a buffer not aligned to 32 bytes
    WL_FS_WRITE_GROWS,   // past the file's size: FatFs adds the clusters
    WL_FS_WRITE_SHARED,  // another handle writes the file
    WL_FS_WRITE_WINDOW,  // the last part-sector access through libfat was this file's
    WL_FS_WRITE_FAILED,  // a straight write failed once this session (libfat wrote it again)
    WL_FS_WRITE_WAYS
} WlFsWriteWay;
// How a write of [offset, offset + size) from `src` is made. Pure.
static inline WlFsWriteWay wl_fs_write_way(bool on, uint64_t offset, uint32_t size, uintptr_t src, uint64_t file_size,
                                           bool shared, bool window) {
    if (!on) {
        return WL_FS_WRITE_OFF;
    }
    if (size < WL_FS_WRITE_MIN) {
        return WL_FS_WRITE_SMALL;
    }
    if (((offset | size) & 511u) != 0u || (src & 31u) != 0u) {
        return WL_FS_WRITE_PART;
    }
    if (offset + size > file_size) {
        return WL_FS_WRITE_GROWS;
    }
    return shared ? WL_FS_WRITE_SHARED : window ? WL_FS_WRITE_WINDOW : WL_FS_WRITE_STRAIGHT;
}

// Writes `count` whole sectors from `src` at `sector`.
typedef bool (*WlFsSectorWriteFn)(void *user, uint32_t sector, uint32_t count, const void *src);
// [offset, offset + len) of a file (whole sectors) from `src` along its map's runs, a command of at most
// `max_sectors` each (*commands counted up). WL_ERR_RANGE past the map, WL_ERR_IO when `write` fails, WL_ERR_ARG
// for a part sector. Pure.
WlResult wl_fs_write_runs(const WlFatVolume *v, const WlFatMap *m, uint64_t offset, const void *src, uint32_t len,
                          uint32_t max_sectors, WlFsSectorWriteFn write, void *user, uint32_t *commands);

// The writes straight to the card since the start (fs_wii.c counts them; zeros on the host): calls, KB, their
// time and commands, and the writes libfat made instead by reason (WlFsWriteWay, [STRAIGHT] unused).
typedef struct {
    uint32_t calls, kib, us, commands;
    uint32_t refused[WL_FS_WRITE_WAYS];
} WlPlatformFsWrites;
void wl_platform_fs_writes(WlPlatformFsWrites *out);
// "sd: writes straight to the card: <n> (<KB> KB in <ms> ms, <MB/s>, <c> commands); through libfat instead: small
// <a>, part sectors <b>, growing <g>, shared <s>, window <w>, after a failure <f>" into out (cut to cap). Pure.
void wl_fs_writes_format(const WlPlatformFsWrites *w, char *out, size_t cap);
// (the backends' counts)
void wl_fs_note_write(WlFsWriteWay way, uint32_t bytes, uint32_t us, uint32_t commands);

// ---- Growing files written ahead (fs_posix.inc, fs_wii.c) ----------------------------------------------------

// A new file (WL_FILE_WRITE_NEW on "sd:/") that grows, by a write of at least WL_FS_WRITE_MIN or once it holds
// WL_FS_GROW_AFTER bytes, or from its first write when it gave its length (wl_platform_fs_expect: at least
// WL_FS_GROW_EXPECT_MIN, or WL_FS_EXPECT_STREAM), is written in large commands: FatFs would add its clusters one
// cluster a command (ff.c f_write: storage-io R19; card 30: 31384 writes of 9-64 sectors for 1 GB, 215 s), and
// the straight writes apply only inside a file's size. So its length on the card is extended ahead in steps of WL_FS_GROW_STEP_MIN to
// WL_FS_GROW_STEP_MAX (half its size, whole clusters): ftruncate past the end, which FatFs makes an f_lseek that
// allocates the clusters and writes no data (R25), then a sync before its map is made again (the FAT sectors
// FatFs changed sit in its window). Its bytes gather in a 32-byte-aligned buffer of WL_FS_GROW_STAGE bytes and
// go straight to the card along its runs a buffer at a time, at offsets aligned to the buffer (whole libdvm
// pages when the clusters are), through libdvm's cache disc (coherent with libfat: R24); a caller's aligned
// buffer of whole buffers goes straight without the copy. FatFs's one-sector window (R23) keeps the one data
// sector of the file it may hold: a file that begins to grow ahead in the middle of a sector leaves that sector
// to libfat (its new bytes written through it, never straight), and the last sector goes through libfat whole
// (FatFs then marks the file modified and refreshes its window if it held it). Its close, flush, a read, a
// write elsewhere or a truncate first writes what the buffer holds and trims the file to its real length
// (ftruncate: f_truncate frees the clusters past it). What the handle reports (its size, fstat) is the real
// length throughout; another handle opened meanwhile, or a crash, sees the extended length (its tail not
// written). A file that gave its length is extended to it in one step (its FAT written once, mapped and checked
// once, no trim when it ends there); the others in steps. The buffers are taken once, at the first file that needs
// one, and kept (card 31: a buffer per file failed to allocate 4 times in a fragmented heap). The host's fake card
// (test_platform_fs_write.c, card_31s_files_by_way, the log's lines among the writes as on a card): a 900 KB shot
// 124 writes + 113 reads through libfat, 62 + 47 grown, 30 + 11 grown with its length; a 500 KB dump 69 + 63
// against 52 + 48; a 64 MB stream 4470 + 2421 against 563 + 54. Only a file that gave its length grows with
// wl_platform_fs_grow_all_set(false), the title folder's "sdgrowexpected" (WL_XB_SDGROWEXPECTED on the host).
// Refused (the C library writes it, counted): no memory for the buffer, WL_FS_GROW_FILES files
// already growing, an extension the card could not make (full: FatFs clips the f_lseek), a write straight to
// the card that failed (the buffer then written through the C library and the file trimmed). Off (as before
// 2026-10-27): wl_platform_fs_grow_ahead_set(false), the title folder's "sdgrowold" (WL_XB_SDGROWOLD on the
// host); "sdwriteold" turns it off too. The host writes the same bytes with pwrite and counts the commands a
// card would see (wl_platform_fs_sd_counts: the fake card, below).
#define WL_FS_GROW_STAGE (256u << 10)
#define WL_FS_GROW_AFTER (256u << 10)
#define WL_FS_GROW_STEP_MIN (4u << 20)
#define WL_FS_GROW_STEP_MAX (32u << 20)
#define WL_FS_GROW_FILES 2u
#define WL_FS_GROW_EXPECT_MIN (512u << 10)
#define WL_FS_EXPECT_STREAM UINT64_MAX
void wl_platform_fs_grow_ahead_set(bool on);
bool wl_platform_fs_grow_ahead(void);
void wl_platform_fs_grow_all_set(bool on);
bool wl_platform_fs_grow_all(void);
// The buffers taken now, all WL_FS_GROW_FILES of them (a program's start, before its large blocks: card 32's second
// failed 4 times mid-run in a heap with 419 KB free, largest 148 KB), and counted in the census ("card grow").
// WL_ERR_NOMEM for one the heap could not give (it is then taken at its first file, as before). Every backend.
WlResult wl_platform_fs_grow_reserve(void);
// The length a file just opened WL_FILE_WRITE_NEW expects to reach (bytes), or WL_FS_EXPECT_STREAM for a stream
// of unknown length that may be large; before its first write. A hint: the file may end shorter or longer.
// WL_ERR_ARG for no file, WL_ERR_STATE after its first write. Every backend.
WlResult wl_platform_fs_expect(WlPlatformFile *file, uint64_t bytes);
// The length to extend a file that expects `expect` bytes to, for bytes up to `need` (clusters of `cluster`
// bytes): the expected length in whole clusters while `need` fits in it, else wl_fs_grow_reserve's step.
// Pure.

// The file's length on the card to extend to, for bytes up to `need` with clusters of `cluster` bytes (a power
// of two): `need` plus a step of half of it, kept within [WL_FS_GROW_STEP_MIN, WL_FS_GROW_STEP_MAX], rounded up to
// whole clusters; never past 0xFFFFFFFF (FAT's largest file), and `need` itself when that cannot hold a step.
// Pure.
static inline uint64_t wl_fs_grow_reserve(uint64_t need, uint32_t cluster) {
    uint64_t step = need / 2u;
    step = step < WL_FS_GROW_STEP_MIN ? WL_FS_GROW_STEP_MIN : step > WL_FS_GROW_STEP_MAX ? WL_FS_GROW_STEP_MAX : step;
    uint64_t c = cluster != 0u ? cluster : 512u;
    uint64_t want = (need + step + c - 1u) / c * c;
    uint64_t top = 0xFFFFFFFFull / c * c;
    return want <= top ? want : need;
}
static inline uint64_t wl_fs_grow_reserve_for(uint64_t expect, uint64_t need, uint32_t cluster) {
    uint64_t c = cluster != 0u ? cluster : 512u;
    if (expect != WL_FS_EXPECT_STREAM && need <= expect && expect <= 0xFFFFFFFFull / c * c) {
        return (expect + c - 1u) / c * c;
    }
    return wl_fs_grow_reserve(need, cluster);
}

typedef enum {
    WL_FS_GROW_NOMEM, // no memory for the buffer
    WL_FS_GROW_BUSY,  // WL_FS_GROW_FILES files already growing
    WL_FS_GROW_FULL,  // the card could not extend the file
    WL_FS_GROW_FAILED, // a write straight to the card failed (the C library wrote the buffer)
    WL_FS_GROW_REFUSALS
} WlFsGrowRefusal;
// The growing files since the start: files that began to grow ahead (again after a trim before the close), the KB written straight, their time and commands
// (the steps' syncs and the libfat sectors not counted), the steps, the KB trimmed at the end, the trims made
// before the close (a flush, a read, ...), and the files refused by reason.
typedef struct {
    uint32_t files, kib, us, commands, steps, trimmed_kib, early;
    uint32_t refused[WL_FS_GROW_REFUSALS];
} WlPlatformFsGrows;
void wl_platform_fs_grows(WlPlatformFsGrows *out);
// "sd: growing files written ahead: <n> (<KB> KB in <ms> ms, <MB/s>, <c> commands, <s> steps, <t> KB trimmed, <e>
// trimmed early); through libfat instead: no memory <a>, busy <b>, card full <c>, after a failure <d>" into out
// (cut to cap). Pure.
void wl_fs_grows_format(const WlPlatformFsGrows *gs, char *out, size_t cap);
// (the backends' counts: a file entered, a straight write of `bytes`, a step, a trim of `bytes`, a refusal)
void wl_fs_note_grow_file(void);
void wl_fs_note_grow_write(uint32_t bytes, uint32_t us, uint32_t commands);
void wl_fs_note_grow_step(void);
void wl_fs_note_grow_trim(uint64_t bytes, bool early);
void wl_fs_note_grow_refused(WlFsGrowRefusal why);

// The host's fake card (fs_posix.inc, a backend without an SD driver of its own): every write through the C
// library counted as libfat would send it to a card with clusters of WL_FS_FAKE_CLUSTER bytes, one command for
// FatFs's one-sector window, its clusters added one at a time (two FAT entries each), a sync's directory entry and
// FSInfo, and libdvm's cache of wl_platform_fs_sd_pages pages of 64 sectors (page loads, write-backs of a page's
// dirty sectors as one command); a write straight to the card, commands of up to WL_FS_WRITE_MAX_SECTORS along
// its clusters; a change of the file's clusters (ftruncate) its FAT entries; the Wii's map of a growing file (its
// FAT sectors read, its first map checked); since 2026-11-01 every read too, as the Wii's reads straight from the
// card would send it (a part sector a command, whole sectors in commands of up to wl_platform_fs_read_max along
// its clusters; a small read of a small file through libdvm's cache). fs_fake_card.inc has the model. Commands,
// not their time (zero). wl_platform_fs_sd_counts reads it, wl_fs_fake_card_reset zeroes it.
#define WL_FS_FAKE_CLUSTER (32u << 10)
void wl_fs_fake_card_reset(void);
// The fake card models where the clusters are too: FatFs's create_chain (a stretched chain takes the cluster
// after its end when free, else the first free one after the last taken, wrapping at the card's end), the
// clusters a truncate, a truncating open or a remove frees, and the Wii's map of a file (made from its first
// cluster, or extended from its last along the FAT as it is now). What went wrong (zeros on a backend with an SD
// driver), in sectors written straight to the card: along a map that named other clusters than the file's own
// (misdirected; into_files: of those, into clusters a file holds, its own elsewhere included), past its map; and
// maps that failed (an end or a free cluster inside the file: WL_ERR_FORMAT, libfat writes the handle then),
// clusters the card could not give (full), chains of more runs than the model keeps (inexact).
typedef struct {
    uint32_t misdirected, into_files, past_map;
    uint32_t unmapped, full, inexact;
} WlFsFakeCardFaults;
void wl_fs_fake_card_faults(WlFsFakeCardFaults *out);
// (xi, 2026-11-23) The fake card's syncs (FatFs's f_sync, CTRL_SYNC) and libdvm page loads since its reset.
void wl_fs_fake_card_syncs(uint32_t *syncs, uint32_t *page_loads);
// A new fake card (as wl_fs_fake_card_reset) of `clusters` clusters (0, under 12 or past the model's 8 GB: 8 GB).
void wl_fs_fake_card_size(uint32_t clusters);
// For a test of the model against libdvm's code (tests/platform/test_platform_dvm_cache.c): one call of libdvm's
// cache as the fake card models it, `count` sectors at `sector` read or written from a buffer aligned to 32 bytes
// or not, its commands counted (wl_platform_fs_sd_counts); _flush writes every page's dirty sectors back.
void wl_fs_fake_card_dvm(bool write, uint32_t sector, uint32_t count, bool aligned);
void wl_fs_fake_card_dvm_flush(void);

// A file's clusters on the SD card as runs of contiguous clusters: the clusters, the runs, the longest run's
// clusters and the cluster's bytes (a file in one run is read in transfers of up to 256 sectors; one in runs of a
// cluster in a cluster's transfers). The Wii: its FAT chain from its first cluster read off the card (a few FAT
// sectors through libdvm's cache: about 4 bytes a cluster), WL_ERR_LIMIT past WL_FAT_MAX_RUNS runs; the host: the
// fake card's model of it (`more`: the model's runs are full, the file may be in more). WL_ERR_ARG for no file,
// WL_ERR_UNSUPPORTED off the card (not "sd:/", the Wii's reads straight from the card off), on the Wii WL_ERR_STATE
// for a file written since its last sync (FatFs may keep a changed FAT sector in its window). Every backend.
typedef struct {
    uint32_t clusters, runs, longest, cluster_bytes;
    bool more;
} WlPlatformFsRuns;
WlResult wl_platform_fs_runs(WlPlatformFile *file, WlPlatformFsRuns *out);

// The SD card's write speed by command size ("sdwrite:<MB>" in a play setting): a file of `mb` MB in the folder
// of `path` made through libfat in 256 KB writes (it grows: FatFs adds the clusters), then written over in place
// with commands of 32 KB, 128 KB, 512 KB and 2 MB, each size through libfat and then straight to the card, each
// pass flushed, read back and its bytes checked, each logged with the card's commands it made; first a new file
// of `mb` MB beside it made in 64 KB writes through libfat and then grown ahead, each read back; the file is
// removed. KiB/s: made, [size][0] libfat, [size][1] straight. About a minute for 16 MB on a slow card.
#define WL_FS_WRITE_SIZES 4u
typedef struct {
    uint32_t made_kib_s;
    uint32_t kib_s[WL_FS_WRITE_SIZES][2];
    uint32_t grown_kib_s[2]; // a new file made in 64 KB writes: [0] through libfat ("sdgrowold"), [1] grown ahead
    uint32_t straight_calls; // writes that went straight to the card (0 on the host)
    bool same;               // every pass read back as written
} WlFsWriteSpeed;
WlResult wl_fs_write_speed(const char *path, uint32_t mb, WlFsWriteSpeed *out);

typedef struct {
    uint32_t reads;  // completed read jobs (async or sync)
    uint32_t errors; // ...that failed
    uint64_t bytes;  // total bytes delivered
} WlFsStats;
void wl_fs_stats(WlFsStats *out);
