// SPDX-License-Identifier: MIT
// Wii file backend: the one owner of the SD and USB mounts, plus the IOS 58 reload
// for USB 2.0. libfat (dvm) mounts a block device under a name; "sd:/..." and "usb:/..." then
// work through the newlib file API, which the shared implementation (fs_posix.inc) uses. Only
// this directory may include <ogc/*.h>.
// A file's bytes on the SD card are read straight from the card (wl_platform_fs_fast_set): the SD
// is mounted as fatMountSimple mounts it, keeping its disc (libfat's cache over the card), whose
// FAT the file's map is made from (fat_map.h); the file's first cluster comes from libfat's open
// file (FatFs's FFFIL: its first 16 bytes, checked against a read through libfat).
//
// The SD card's driver is called one transfer at a time (sd_iface below): libfat's disc is made over
// a DISC_INTERFACE of this file's whose calls take one mutex around libogc's driver, and the reads
// straight from the card take the same mutex. libogc's driver (wiisd.c) is not reentrant: a transfer
// is three IOS calls (select the card, the command, deselect it), and its path for a buffer not
// aligned to 32 bytes shares one static bounce. libfat serialises its own calls (libdvm's cache
// lock), but the reads straight from the card do not go through libfat; without the mutex a read on
// one thread and a libfat write on another (the log, a save) interleave, and one of them fails with
// the card deselected under it (card 27: "a read straight from the card failed", amid the log's
// status lines). The wrapper also refuses to let IOS DMA into an address the OS's BATs do not map
// (the guest's page-table EAs: IPC passes a buffer's address with the top bits cleared as its
// physical address, which for those is another place altogether): such a buffer is read through a
// bounce of its own. Off (as before 2026-10-26): wl_platform_fs_sd_serial_set(false), the title
// folder's "sdlockold". wl/platform/README.md, "Files", has the rules by citation.
//
// A failed transfer is tried again twice, 2 ms apart (libogc's wiisd.c retries nothing; FatFs would keep the
// error on the open file: fs_posix.inc then reopens it), and every command is counted by size with its time on
// the card (the `sd: commands` line). Off: wl_platform_fs_retry_set(false), "sdretryold". The volume's line
// (cluster size, data on libdvm's pages or not) is logged again once the log is open (sd_report). IOS may DMA
// only below libogc's IPC buffer's end in MEM2 (IPC_GetBufferHi): above it is IOS's own work area (fs.h).
#define _POSIX_C_SOURCE 200809L
#include <dvm.h>
#include <fat.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/iosupport.h>
#include <unistd.h>
#include <ogc/ios.h>
#include <ogc/ipc.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/mutex.h>
#include <ogc/usbstorage.h>
#include <sdcard/wiisd_io.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <tuxedo/thread.h>

#include "wl/platform/fat_map.h"
#include "wl/platform/fs.h"
#include "wl/platform/log_writer.h"
#include "wl/platform/platform.h"
#include "wl/platform/timebase.h"
#include "wl/platform/wii/sdk_wii.h"
#ifndef WL_DVM_CACHE_LIBFAT
#include "wl/platform/wii/dvm_cache_wii.h"
#endif

#define WL_USB_IOS 58

static bool g_mounted[2];
static bool g_ios_done;

// libfat's cache over the SD card as fatMountSimple makes it, but of wl_platform_fs_sd_pages pages of 64 sectors
// (fs.h: 16; libdvm's default, 4, with "sdpagesold"), its pages one block of the heap (libdvm's aligned_alloc).
// dvmDiscCacheCreate is wii/dvm_cache_wii.c's, libdvm's with its straddle bug fixed (fs.h, wl_platform_fs_dvm_fix;
// "dvmcacheold": libdvm 2.1.0's logic), unless the build has WL_DVM_CACHE_LIBFAT.
#define SD_PAGE_SECTORS 64u
// A transfer straight from the card: at most wl_platform_fs_read_max sectors (fs.h; 256 by default: 128 KB)
// Reads below FAST_MIN bytes of a file of at most FAST_SMALL_FILE bytes stay libfat's (its cache's
// pages serve a small file read in small pieces; its FAT walks are short)
#define FAST_MIN 4096u
#define FAST_SMALL_FILE (1u << 20)

// The cache's logic, for the mount's line: what made the disc (wii/dvm_cache_wii.h), not the build's intent. The call
// of wl_dvm_cache_wii_is also pulls dvm_cache_wii.o into the link, so a link that took libfat.a's dvm_cache.o (libfat
// listed before wl_platform) fails instead of mounting libdvm 2.1.0's cache unseen.
static const char *sd_dvm_cache_name(const DvmDisc *disc, const DvmDisc *raw) {
    if (disc == raw) {
        return "uncached";
    }
#ifdef WL_DVM_CACHE_LIBFAT
    return "libfat's libdvm 2.1.0 cache";
#else
    if (!wl_dvm_cache_wii_is(disc)) {
        return "NOT wii/dvm_cache_wii.c's cache: libdvm 2.1.0's straddle bug";
    }
    return wl_platform_fs_dvm_fix() ? "the cache fixed" : "dvmcacheold: libdvm 2.1.0's cache logic";
#endif
}

// The SD card's driver one call at a time, and DMA only into memory the BATs map (the file's header)
static mutex_t g_sd_mutex = LWP_MUTEX_NULL;
static atomic_bool g_sd_serial = true; // off: "sdlockold"
// (never logged where they happen: the log sink writes the card through libfat, whose locks the
// caller may hold; sd_report logs them from outside)
static atomic_uint g_sd_errors;        // the driver's failed transfers
static atomic_uint g_sd_errors_seen;   // ... as sd_report last logged them
static atomic_uint g_sd_err_sector, g_sd_err_count;
static atomic_bool g_sd_err_write;
static atomic_uint g_sd_bounced;       // transfers into memory IOS cannot DMA to, bounced
static atomic_uint g_sd_bounce_at;     // the first one's buffer
static atomic_bool g_sd_bounce_logged;
#define SD_BOUNCE_SECTORS 64u          // the wrapper's bounce: 32 KB
static uint8_t *g_sd_bounce;           // made at the first mount (aligned to 32 bytes)

// The commands by size, and the retries (wl_platform_fs_sd_counts)
static atomic_uint g_cmd_n[2][WL_FS_CMD_CLASSES], g_cmd_us[2][WL_FS_CMD_CLASSES], g_cmd_sectors[2];
static atomic_uint g_sd_retried, g_sd_recovered;
static atomic_uint g_boost_calls, g_boost_transfers; // raised (fs.h, "The card's calls raised")
static unsigned g_boost_logged[2];
static atomic_uint g_sd_retried_seen;
static atomic_uint g_mem2_end = WL_FS_MEM2_DMA_END; // MEM2's end for IOS's DMA (physical): the IPC buffer's
static char g_sd_vol_line[200];                     // the volume's line, logged once more by sd_report
static atomic_bool g_sd_vol_logged;
static uint64_t g_cmd_logged_us;                    // the commands line's last time (sd_report)
static WlFsCmdCounts g_cmd_logged;                  // ... and what it said
static atomic_bool g_cmd_logging;                   // (one thread at a time logs it)

static DvmDisc *g_sd_disc;      // libfat's disc of the SD card (its cache), while mounted
static WlFatVolume g_sd_vol;    // the SD's FAT volume
static atomic_bool g_sd_fast;   // the volume was read and the reads straight from the card are good
static atomic_bool g_sd_failed; // a read straight from the card failed once (logged once)
static atomic_bool g_sd_write_failed; // a write straight to the card failed once: libfat writes from then on
static WlPlatformFsWrites g_writes_logged; // what sd_report's writes line last said
static WlPlatformFsGrows g_grows_logged;   // ... and its growing files' line
static WlFsCallCounts g_calls_logged;      // ... and its lines of libfat's transfers by call

// libfat's transfers by call (fs.h; fs_posix.inc defines them)
static uint32_t fs_call_begin(WlFsCall kind, const char *path, bool itself);
static void fs_call_end(uint32_t token);
static void fs_call_transfer(bool write, uint32_t sectors, uint32_t us, bool fat);

WlResult wl_platform_fs_ios_init(uint32_t *out_ios_version) {
    WlResult r = WL_OK;
    if (!g_ios_done) {
        g_ios_done = true;
        s32 v = IOS_GetVersion();
        if (v != WL_USB_IOS && (g_mounted[WL_DEVICE_SD] || g_mounted[WL_DEVICE_USB])) {
            // a reload closes every IOS handle, the drivers' open devices with them (libogc's
            // wiisd and usbstorage keep theirs): never under a mounted device
            WL_LOG_W("FS", "IOS %d running and a device mounted: no reload to IOS %d", (int)v, WL_USB_IOS);
            r = WL_ERR_STATE;
        } else if (v != WL_USB_IOS) {
            WL_LOG_I("FS", "IOS %d running, reloading IOS %d for USB 2.0", (int)v, WL_USB_IOS);
            if (IOS_ReloadIOS(WL_USB_IOS) < 0) {
                WL_LOG_W("FS", "IOS %d reload failed, staying on IOS %d", WL_USB_IOS, (int)v);
                r = WL_ERR_FAILED;
            }
        }
    } else if (IOS_GetVersion() != WL_USB_IOS) {
        r = WL_ERR_FAILED;
    }
    s32 now = IOS_GetVersion();
    WL_LOG_I("FS", "IOS version %d rev %d", (int)now, (int)IOS_GetRevision());
    if (out_ios_version != NULL) {
        *out_ios_version = (uint32_t)now;
    }
    return r;
}

static const char *device_name(WlDevice device) {
    return device == WL_DEVICE_SD ? "sd" : "usb";
}

static void sd_note_error(bool write, sec_t sector, sec_t count) {
    atomic_store(&g_sd_err_sector, (unsigned)sector);
    atomic_store(&g_sd_err_count, (unsigned)count);
    atomic_store(&g_sd_err_write, write);
    atomic_fetch_add(&g_sd_errors, 1u);
}

void wl_platform_fs_sd_counts(WlFsCmdCounts *out) {
    if (out == NULL) {
        return;
    }
    for (uint32_t w = 0; w < 2u; w++) {
        for (uint32_t k = 0; k < WL_FS_CMD_CLASSES; k++) {
            out->n[w][k] = atomic_load(&g_cmd_n[w][k]);
            out->us[w][k] = atomic_load(&g_cmd_us[w][k]);
        }
        out->kib[w] = atomic_load(&g_cmd_sectors[w]) / 2u;
    }
    out->retried = atomic_load(&g_sd_retried);
    out->recovered = atomic_load(&g_sd_recovered);
}

// The driver's failures, retries and bounces since the last report, logged (at most eight reports of failures),
// the volume's line once and the commands line (`force`, or at most once a minute) when it changed: from
// outside libfat only.
static void sd_report_at(bool force) {
    unsigned n = atomic_load(&g_sd_errors), seen = atomic_load(&g_sd_errors_seen);
    if (n != seen && atomic_compare_exchange_strong(&g_sd_errors_seen, &seen, n) && seen < 8u) {
        WL_LOG_W("FS", "sd: the card's driver failed %u times so far, the last a %s of %u sectors at %u", n,
                 atomic_load(&g_sd_err_write) ? "write" : "read", atomic_load(&g_sd_err_count),
                 atomic_load(&g_sd_err_sector));
    }
    unsigned rt = atomic_load(&g_sd_retried), rt_seen = atomic_load(&g_sd_retried_seen);
    if (rt != rt_seen && atomic_compare_exchange_strong(&g_sd_retried_seen, &rt_seen, rt) && rt_seen < 8u) {
        WL_LOG_W("FS", "sd: %u transfers failed and were tried again so far, %u of them then succeeded", rt,
                 atomic_load(&g_sd_recovered));
    }
    if (atomic_load(&g_sd_bounced) != 0u && !atomic_exchange(&g_sd_bounce_logged, true)) {
        WL_LOG_W("FS", "sd: a transfer into %08x, which IOS cannot DMA to, went through a bounce (%u so far)",
                 atomic_load(&g_sd_bounce_at), atomic_load(&g_sd_bounced));
    }
    if (g_sd_vol_line[0] != '\0' && !atomic_exchange(&g_sd_vol_logged, true)) {
        WL_LOG_I("FS", "%s", g_sd_vol_line);
    }
    uint64_t now = wl_platform_fs_clock_us();
    if ((force || now - g_cmd_logged_us >= 60u * 1000000u) && !atomic_exchange(&g_cmd_logging, true)) {
        WlFsCmdCounts c;
        wl_platform_fs_sd_counts(&c);
        if (memcmp(&c, &g_cmd_logged, sizeof c) != 0) {
            char line[400];
            wl_fs_cmd_format(&c, line, sizeof line);
            WL_LOG_I("FS", "%s", line);
            g_cmd_logged = c;
        }
        WlPlatformFsWrites w;
        wl_platform_fs_writes(&w);
        if (memcmp(&w, &g_writes_logged, sizeof w) != 0) {
            char line[300];
            wl_fs_writes_format(&w, line, sizeof line);
            WL_LOG_I("FS", "%s", line);
            g_writes_logged = w;
        }
        WlFsCallCounts calls;
        wl_platform_fs_calls(&calls);
        if (memcmp(&calls, &g_calls_logged, sizeof calls) != 0) {
            char line[512];
            wl_fs_calls_format(&calls, true, line, sizeof line);
            WL_LOG_I("FS", "%s", line);
            wl_fs_calls_format(&calls, false, line, sizeof line);
            WL_LOG_I("FS", "%s", line);
            g_calls_logged = calls;
        }
        WlPlatformFsGrows g;
        wl_platform_fs_grows(&g);
        if (memcmp(&g, &g_grows_logged, sizeof g) != 0) {
            char line[300];
            wl_fs_grows_format(&g, line, sizeof line);
            WL_LOG_I("FS", "%s", line);
            g_grows_logged = g;
        }
        unsigned bc = atomic_load(&g_boost_calls), bt = atomic_load(&g_boost_transfers);
        if (bc != g_boost_logged[0] || bt != g_boost_logged[1]) {
            WL_LOG_I("FS", "sd: raised above the program's threads (from a thread below them): %u file calls, %u "
                     "transfers", bc, bt);
            g_boost_logged[0] = bc;
            g_boost_logged[1] = bt;
        }
        g_cmd_logged_us = now;
        atomic_store(&g_cmd_logging, false);
    }
}

static void sd_report(void) {
    sd_report_at(false);
}

void wl_platform_fs_sd_report(void) {
    if (g_mounted[WL_DEVICE_SD]) {
        sd_report_at(true);
    }
}

static bool sd_lock(void) {
    bool on = atomic_load(&g_sd_serial) && g_sd_mutex != LWP_MUTEX_NULL;
    if (on) {
        LWP_MutexLock(g_sd_mutex);
    }
    return on;
}

static void sd_unlock(bool locked) {
    if (locked) {
        LWP_MutexUnlock(g_sd_mutex);
    }
}

// ---- the card's calls raised (fs.h) ----------------------------------------------------------------------------

// The kernel's numbers (tuxedo: 0 the highest, KTHR_MAIN_PRIO the program's threads, LWP 64): just above them.
#define SD_BOOST_PRIO (KTHR_MAIN_PRIO - 1u)

// The calling thread raised to SD_BOOST_PRIO when it is below the program's threads: its own priority + 1 (0: not
// raised). Its base priority only: a thread waiting for a mutex it holds still lends it its own (KThreadSetPrio).
static uint32_t sd_boost(atomic_uint *count) {
    if (!wl_platform_fs_boost()) {
        return 0;
    }
    KThread *self = KThreadGetSelf();
    uint32_t own = self->baseprio;
    if (own <= KTHR_MAIN_PRIO) {
        return 0; // (the program's own threads and those above them as they are)
    }
    KThreadSetPrio(self, SD_BOOST_PRIO);
    atomic_fetch_add(count, 1u);
    return own + 1u;
}

static void sd_unboost(uint32_t token) {
    if (token != 0u) {
        KThreadSetPrio(KThreadGetSelf(), (u16)(token - 1u));
    }
}

static uint32_t fs_boost_begin(const WlPlatformFile *file);
static void fs_boost_end(uint32_t token);

// One transfer of the driver's; a buffer IOS cannot DMA to goes through the bounce.
static bool sd_transfer_once(sec_t sector, sec_t count, void *buf, bool write, bool bounce) {
    if (!bounce) {
        return write ? __io_wiisd.writeSectors(sector, count, buf) : __io_wiisd.readSectors(sector, count, buf);
    }
    bool ok = true;
    uint8_t *p = buf;
    for (sec_t left = count; ok && left > 0u;) {
        sec_t n = left < SD_BOUNCE_SECTORS ? left : SD_BOUNCE_SECTORS;
        if (write) {
            memcpy(g_sd_bounce, p, n * 512u);
            ok = __io_wiisd.writeSectors(sector, n, g_sd_bounce);
        } else {
            ok = __io_wiisd.readSectors(sector, n, g_sd_bounce);
            if (ok) {
                memcpy(p, g_sd_bounce, n * 512u);
            }
        }
        p += n * 512u;
        sector += n;
        left -= n;
    }
    return ok;
}

typedef struct {
    sec_t sector, count;
    void *buf;
    bool write, bounce;
} SdTransfer;

static bool sd_transfer_op(void *user) {
    const SdTransfer *t = user;
    return sd_transfer_once(t->sector, t->count, t->buf, t->write, t->bounce);
}

static void sd_transfer_pause(void *user) {
    (void)user;
    wl_platform_thread_sleep_us(WL_FS_RETRY_PAUSE_US);
}

// One transfer, the mutex held (the retries under it), tried again WL_FS_RETRIES times after a failure (libogc's
// wiisd.c retries nothing: storage-io R17), counted by size with its time on the card.
static bool sd_transfer(sec_t sector, sec_t count, void *buf, bool write) {
    uint32_t boost = sd_boost(&g_boost_transfers); // (before the mutex: never held at the thread's own priority)
    bool locked = sd_lock();
    SdTransfer t = {.sector = sector, .count = count, .buf = buf, .write = write};
    t.bounce = locked && g_sd_bounce != NULL &&
               !wl_fs_dma_ok_below((uintptr_t)buf, (uint32_t)count * 512u, atomic_load(&g_mem2_end));
    if (t.bounce && atomic_fetch_add(&g_sd_bounced, 1u) == 0u) {
        atomic_store(&g_sd_bounce_at, (unsigned)(uintptr_t)buf);
    }
    uint32_t tries = 1;
    uint64_t t0 = wl_platform_fs_clock_us();
    bool ok = wl_fs_retry(sd_transfer_op, &t, wl_platform_fs_retry() ? WL_FS_RETRIES : 0u, sd_transfer_pause, &tries);
    uint32_t us = (uint32_t)(wl_platform_fs_clock_us() - t0);
    wl_platform_log_pace_card(wl_platform_time_us()); // (the log's writer: the card's answer, log_writer.h)
    sd_unlock(locked);
    sd_unboost(boost);
    uint32_t k = wl_fs_cmd_class((uint32_t)count);
    atomic_fetch_add(&g_cmd_n[write][k], 1u);
    atomic_fetch_add(&g_cmd_us[write][k], us);
    atomic_fetch_add(&g_cmd_sectors[write], (unsigned)count);
    if (tries > 1u) {
        atomic_fetch_add(&g_sd_retried, 1u);
        if (ok) {
            atomic_fetch_add(&g_sd_recovered, 1u);
        }
    }
    if (!ok) {
        sd_note_error(write, sector, count);
    }
    return ok;
}

static bool sd_if_startup(void) {
    bool locked = sd_lock();
    bool ok = __io_wiisd.startup();
    sd_unlock(locked);
    return ok;
}

static bool sd_if_inserted(void) {
    bool locked = sd_lock();
    bool ok = __io_wiisd.isInserted();
    sd_unlock(locked);
    return ok;
}

// A transfer libdvm makes (its page loads and write-backs, FatFs's whole pages), given to the calling thread's
// call (fs.h, "libfat's transfers by call"); a read before the volume's data is in its FATs.
static bool sd_if_transfer(sec_t sector, sec_t count, void *buf, bool write) {
    uint64_t t0 = wl_platform_fs_clock_us();
    bool ok = sd_transfer(sector, count, buf, write);
    fs_call_transfer(write, (uint32_t)count, (uint32_t)(wl_platform_fs_clock_us() - t0),
                     g_sd_vol.data != 0u && sector < g_sd_vol.data);
    return ok;
}

static bool sd_if_read(sec_t sector, sec_t count, void *buf) {
    return sd_if_transfer(sector, count, buf, false);
}

static bool sd_if_write(sec_t sector, sec_t count, const void *buf) {
    return sd_if_transfer(sector, count, (void *)buf, true);
}

static bool sd_if_clear(void) {
    bool locked = sd_lock();
    bool ok = __io_wiisd.clearStatus();
    sd_unlock(locked);
    return ok;
}

static bool sd_if_shutdown(void) {
    bool locked = sd_lock();
    bool ok = __io_wiisd.shutdown();
    sd_unlock(locked);
    return ok;
}

// libfat's disc of the SD card is made over this, not over __io_wiisd itself
static DISC_INTERFACE g_sd_iface = {
    .ioType = DEVICE_TYPE_WII_SD,
    .features = FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE | FEATURE_WII_SD,
    .startup = sd_if_startup,
    .isInserted = sd_if_inserted,
    .readSectors = sd_if_read,
    .writeSectors = sd_if_write,
    .clearStatus = sd_if_clear,
    .shutdown = sd_if_shutdown,
};

void wl_platform_fs_sd_serial_set(bool on) {
    atomic_store(&g_sd_serial, on);
}

bool wl_platform_fs_sd_serial(void) {
    return atomic_load(&g_sd_serial);
}

uint32_t wl_platform_fs_sd_errors(void) {
    return atomic_load(&g_sd_errors);
}

// Sectors of the SD card: through libfat's cache (what libfat itself reads: coherent with what it
// has not written back yet), or straight from the card into `dst` (aligned to 32 bytes).
static bool sd_cached_read(void *user, uint32_t sector, uint32_t count, void *dst) {
    (void)user;
    uint32_t t = fs_call_begin(WL_FS_CALL_OURS, NULL, false);
    bool ok = dvmDiscReadSectors(g_sd_disc, dst, sector, count);
    fs_call_end(t);
    return ok;
}

static bool sd_card_read(void *user, uint32_t sector, uint32_t count, void *dst) {
    (void)user;
    return sd_transfer(sector, count, dst, false);
}

// The SD mounted as fatMountSimple mounts it (fatMount: a disc, its cache, the volume), its disc
// kept; its FAT volume read for the reads straight from the card.
static WlResult sd_mount(void) {
    if (g_sd_mutex == LWP_MUTEX_NULL && LWP_MutexInit(&g_sd_mutex, false) < 0) {
        g_sd_mutex = LWP_MUTEX_NULL; // (the driver's calls unserialised: logged)
        WL_LOG_W("FS", "sd: no mutex for the card's driver");
    }
    if (g_sd_bounce == NULL) {
        g_sd_bounce = memalign(WL_FAT_ALIGN, SD_BOUNCE_SECTORS * 512u);
    }
    // MEM2's end for IOS's DMA: libogc's IPC buffer's end (fs.h), when it lies in MEM2's upper half
    uint32_t ipc_hi = (uint32_t)(uintptr_t)IPC_GetBufferHi() & 0x3FFFFFFFu;
    if (ipc_hi > 0x12000000u && ipc_hi <= 0x14000000u) {
        atomic_store(&g_mem2_end, ipc_hi);
    }
    DvmDisc *raw = dvmDiscCreate(&g_sd_iface), *disc = raw;
    uint32_t pages = wl_platform_fs_sd_pages();
    if (raw != NULL) {
        // (with no memory for its pages libdvm gives the disc back uncached: dvm_cache.c; then libdvm's 4)
        disc = dvmDiscCacheCreate(raw, pages, SD_PAGE_SECTORS);
        if (disc == raw && pages > WL_FS_SD_PAGES_OLD) {
            pages = WL_FS_SD_PAGES_OLD;
            disc = dvmDiscCacheCreate(raw, pages, SD_PAGE_SECTORS);
        }
        pages = disc != raw ? pages : 0u;
    }
    if (disc == NULL || !dvmMountVolume("sd", disc, 0, "vfat")) {
        if (disc != NULL) {
            disc->vt->destroy(disc);
        }
        WL_LOG_I("FS", "sd: not present");
        return WL_ERR_NOT_FOUND;
    }
    g_sd_disc = disc;
    g_mounted[WL_DEVICE_SD] = true;
    uint8_t *scratch = memalign(WL_FAT_ALIGN, WL_FAT_SECTOR_MAX);
    WlResult r = scratch != NULL ? wl_fat_volume_probe(sd_cached_read, NULL, scratch, &g_sd_vol) : WL_ERR_NOMEM;
    free(scratch);
    if (r == WL_OK && g_sd_vol.sector_bytes != 512u) {
        r = WL_ERR_UNSUPPORTED; // (the card's sectors are 512 bytes)
    }
    atomic_store(&g_sd_fast, r == WL_OK);
    atomic_store(&g_sd_failed, false);
    if (r == WL_OK) {
        snprintf(g_sd_vol_line, sizeof g_sd_vol_line,
                 "sd: mounted, FAT%u, %u KB clusters, data at sector %u (%s libfat's %u KB cache pages, %u of them, "
                 "%s), DMA below %08x",
                 (unsigned)g_sd_vol.bits, (unsigned)(g_sd_vol.cluster_sectors / 2u), (unsigned)g_sd_vol.data,
                 g_sd_vol.data % SD_PAGE_SECTORS == 0u ? "aligned to" : "not aligned to",
                 (unsigned)(SD_PAGE_SECTORS / 2u), (unsigned)pages, sd_dvm_cache_name(disc, raw),
                 (unsigned)atomic_load(&g_mem2_end) | 0x80000000u);
    } else {
        snprintf(g_sd_vol_line, sizeof g_sd_vol_line,
                 "sd: mounted (libfat's %u cache pages); its volume not read (%s): files read through libfat alone",
                 (unsigned)pages, wl_result_name(r));
    }
    atomic_store(&g_sd_vol_logged, false);
    WL_LOG_I("FS", "%s", g_sd_vol_line); // (before the log file opens: sd_report logs it again)
    return WL_OK;
}

WlResult wl_platform_fs_mount(WlDevice device) {
    if ((unsigned)device > 1u) {
        return WL_ERR_ARG;
    }
    if (g_mounted[device]) {
        return WL_OK;
    }
    if (device == WL_DEVICE_SD) {
        return sd_mount();
    }
    if (!fatMountSimple(device_name(device), &__io_usbstorage)) {
        WL_LOG_I("FS", "%s: not present", device_name(device));
        return WL_ERR_NOT_FOUND;
    }
    g_mounted[device] = true;
    WL_LOG_I("FS", "%s: mounted", device_name(device));
    return WL_OK;
}

bool wl_platform_fs_mounted(WlDevice device) {
    return (unsigned)device <= 1u && g_mounted[device];
}

void wl_platform_fs_unmount(WlDevice device) {
    if ((unsigned)device <= 1u && g_mounted[device]) {
        if (device == WL_DEVICE_SD) {
            atomic_store(&g_sd_fast, false);
        }
        fatUnmount(device_name(device));
        g_mounted[device] = false;
        if (device == WL_DEVICE_SD) {
            g_sd_disc = NULL; // (the volume let it go)
        }
    }
}

uint64_t wl_platform_time_us(void) {
    return wl_platform_fs_clock_us();
}

uint64_t wl_platform_time_ms(void) {
    return wl_timebase_ms(wl_timebase_read());
}

// The console's clock (the RTC with the settings' bias: local time), read once through the C
// library's time() and then advanced by the time base.
uint64_t wl_platform_wall_time_us(void) {
    static uint64_t anchor_wall, anchor_mono;
    static bool anchored;
    if (!anchored) {
        time_t now = time(NULL);
        anchor_wall = now > 0 ? (uint64_t)now * 1000000ull : 0;
        anchor_mono = wl_platform_fs_clock_us();
        anchored = true;
    }
    return anchor_wall + (wl_platform_fs_clock_us() - anchor_mono);
}

uint64_t wl_platform_fs_clock_us(void) {
    return wl_timebase_us(wl_timebase_read());
}

static WlResult fs_resolve(const char *path, char *out, size_t cap) {
    if (path == NULL) {
        return WL_ERR_ARG;
    }
    WlDevice dev;
    if (strncmp(path, "sd:/", 4) == 0) {
        dev = WL_DEVICE_SD;
    } else if (strncmp(path, "usb:/", 5) == 0) {
        dev = WL_DEVICE_USB;
    } else {
        return WL_ERR_ARG;
    }
    size_t len = strlen(path);
    if (len >= WL_FS_PATH_MAX || len >= cap) {
        return WL_ERR_ARG;
    }
    if (!g_mounted[dev]) {
        return WL_ERR_STATE;
    }
    memcpy(out, path, len + 1u);
    return WL_OK;
}

static WlResult fs_fast_read(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size);
static void fs_fast_forget(WlPlatformFile *file);
static WlResult fs_fast_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size);
static WlResult fs_fixed_open(WlPlatformFile *file);
static WlResult fs_fixed_io(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size,
                            uint32_t *commands);
static WlResult fs_fixed_read_open(WlPlatformFile *file, bool check);

#define WL_FS_SD_DRIVER 1 // (wl_platform_fs_sd_counts and _sd_report are ours)
#include "wl/platform/fs_posix.inc"

// A handle's map and its sector's bounce.
typedef struct {
    uint8_t bounce[512] __attribute__((aligned(WL_FAT_ALIGN)));
    WlFatMap map;
    bool checked; // its bytes compared once with libfat's
    bool off;     // libfat's reads for this handle
} FastFile;

static void fs_fast_forget(WlPlatformFile *file) {
    FastFile *ff = file->fast;
    if (ff != NULL) {
        wl_fat_map_free(&ff->map);
        free(ff);
        file->fast = NULL;
    }
}

// libfat's open file (FatFs's FFFIL): its first cluster and size, at bytes 8 and 12 of the object
// that begins it (FFOBJID: FATFS *fs, WORD id, BYTE attr, BYTE stat, DWORD sclust, FSIZE_t objsize,
// with FatFs's 32-bit sizes).
static bool fs_fffil(const WlPlatformFile *file, uint32_t *first, uint32_t *size) {
    __handle *h = __get_handle(file->fd);
    const uint8_t *fp = h != NULL ? h->fileStruct : NULL;
    if (fp == NULL) {
        return false;
    }
    void *fs;
    memcpy(&fs, fp, sizeof fs);
    memcpy(first, fp + 8, 4);
    memcpy(size, fp + 12, 4);
    return fs != NULL && (*size == 0u || (*first >= 2u && *first < g_sd_vol.entries));
}

// The handle's map made (again; from the file's first cluster after some were freed): its writes flushed first
// (FatFs keeps a FAT sector it changed in its window), then the bytes at its last cluster compared with libfat's
// once. False: libfat reads.
static bool fs_fast_map(WlPlatformFile *file, FastFile *ff, uint64_t end) {
    if (atomic_exchange(&file->remap, false)) {
        // some of its clusters were freed (fs_posix.inc fs_path_shrunk): the map made from the first cluster, not
        // extended from its old last one (wl_fat_map_make)
        ff->map.count = 0;
        ff->map.clusters = 0;
    }
    if (file->writer && file->dirty) {
        if (fsync(file->fd) != 0) {
            return false;
        }
        file->partial = false;
        file->unsynced = false;
    }
    uint32_t first, size;
    if (!fs_fffil(file, &first, &size) || (!file->writer && size != file->size)) {
        ff->off = true;
        WL_LOG_W("FS", "%s: libfat's open file not as expected: read through libfat", file->path);
        return false;
    }
    if (size < end) {
        return false; // (another handle's writes: mapped again at the next read)
    }
    uint8_t *scratch = memalign(WL_FAT_ALIGN, WL_FAT_SCRATCH);
    WlResult r = scratch != NULL ? wl_fat_map_make(&g_sd_vol, sd_cached_read, NULL, first, size, scratch, &ff->map)
                                 : WL_ERR_NOMEM;
    free(scratch);
    if (r != WL_OK) {
        ff->off = r != WL_ERR_NOMEM;
        WL_LOG_W("FS", "%s: its clusters not mapped (%s): read through libfat", file->path, wl_result_name(r));
        return false;
    }
    if (!ff->checked && size > 0u) {
        uint64_t cluster_bytes = (uint64_t)g_sd_vol.cluster_sectors * 512u;
        uint64_t at = (uint64_t)(ff->map.clusters - 1u) * cluster_bytes;
        uint32_t n = size - at < 512u ? (uint32_t)(size - at) : 512u;
        uint8_t *a = memalign(WL_FAT_ALIGN, 1024);
        WlFatReader rd = {.whole = sd_card_read, .part = sd_cached_read, .bounce = ff->bounce, .max_sectors = 1};
        bool same;
        if (file->mode == WL_FILE_WRITE_NEW) {
            // libfat cannot read a file opened write-only (FatFs: FR_DENIED): a sector of the last cluster, past
            // the file's bytes (a file growing ahead: its length on the card reaches a step past them), written
            // through libfat, synced (libdvm's cache flushed), then read straight from the card
            if (at < file->size || n != 512u || a == NULL) {
                free(a);
                return false; // (libfat writes it)
            }
            uint32_t mark = fs_path_hash(file->path) ^ (uint32_t)at;
            for (uint32_t i = 0; i < 512u; i += 4u) {
                uint32_t w = mark ^ i * 2654435761u;
                memcpy(a + i, &w, 4);
            }
            bool full = false;
            same = fs_write_at_c(file, at, a, 512u, &full) == WL_OK && fsync(file->fd) == 0 &&
                   wl_fat_read(&g_sd_vol, &ff->map, &rd, at, a + 512, 512u) == WL_OK && memcmp(a, a + 512, 512u) == 0;
        } else {
            same = a != NULL && fs_read_c(file, at, a, n) == WL_OK &&
                   wl_fat_read(&g_sd_vol, &ff->map, &rd, at, a + 512, n) == WL_OK && memcmp(a, a + 512, n) == 0;
        }
        free(a);
        if (!same) {
            atomic_store(&g_sd_fast, false);
            WL_LOG_E("FS", "%s: the card's bytes at %u differ from libfat's: every file read through libfat",
                     file->path, (unsigned)at);
            return false;
        }
        ff->checked = true;
    }
    return true;
}

WlResult wl_platform_fs_runs(WlPlatformFile *file, WlPlatformFsRuns *out) {
    if (file == NULL || out == NULL || !atomic_load(&file->busy)) {
        return WL_ERR_ARG;
    }
    memset(out, 0, sizeof *out);
    if (!atomic_load(&g_sd_fast) || file->fd < 0 || strncmp(file->path, "sd:/", 4) != 0) {
        return WL_ERR_UNSUPPORTED;
    }
    if (file->unsynced) {
        return WL_ERR_STATE;
    }
    uint32_t first, size;
    if (!fs_fffil(file, &first, &size)) {
        return WL_ERR_UNSUPPORTED;
    }
    out->cluster_bytes = g_sd_vol.cluster_sectors * 512u;
    if (size == 0u) {
        return WL_OK;
    }
    // (a map of its own, not the handle's: that one is the reads' and is made again only when they find it stale)
    WlFatMap m;
    memset(&m, 0, sizeof m);
    uint8_t *scratch = memalign(WL_FAT_ALIGN, WL_FAT_SCRATCH);
    WlResult r = scratch != NULL ? wl_fat_map_make(&g_sd_vol, sd_cached_read, NULL, first, size, scratch, &m)
                                 : WL_ERR_NOMEM;
    free(scratch);
    if (r == WL_OK) {
        out->clusters = m.clusters;
        out->runs = m.count;
        for (uint32_t i = 0; i < m.count; i++) {
            out->longest = m.runs[i].count > out->longest ? m.runs[i].count : out->longest;
        }
    }
    wl_fat_map_free(&m);
    return r;
}

static WlResult fs_fast_read(WlPlatformFile *file, uint64_t offset, void *dst, uint32_t size) {
    if (!atomic_load(&g_sd_fast) || strncmp(file->path, "sd:/", 4) != 0 ||
        (size < FAST_MIN && file->size <= FAST_SMALL_FILE)) {
        return WL_ERR_UNSUPPORTED;
    }
    FastFile *ff = file->fast;
    if (ff == NULL) {
        ff = memalign(WL_FAT_ALIGN, sizeof *ff);
        if (ff == NULL) {
            return WL_ERR_UNSUPPORTED;
        }
        memset(ff, 0, sizeof *ff);
        file->fast = ff;
    }
    if (ff->off) {
        return WL_ERR_UNSUPPORTED;
    }
    if (atomic_exchange(&file->stale, false) && !fs_fast_map(file, ff, offset + size)) {
        if (!ff->off) {
            atomic_store(&file->stale, true);
        }
        return WL_ERR_UNSUPPORTED;
    }
    // A handle that writes: synced first when it wrote since its last sync, then straight from the card, its
    // sectors alone (fs.h, wl_fs_read_path); "sdwriterold": through libdvm's cache, which loads a 32 KB page for
    // any part of one (libdvm 2.1.0 dvm_cache.c; storage-io R21), a part sector it wrote flushed first. libdvm
    // reports no failed write-back (CTRL_SYNC returns RES_OK whatever happened: fat_driver.c), so a sync during
    // which the driver failed a transfer leaves the read to libdvm's cache, which still holds those bytes.
    WlFsReadPath path = wl_fs_read_path(file->writer, file->unsynced, !atomic_load(&g_fs_writer_direct));
    if (path == WL_FS_READ_SYNC_CARD) {
        unsigned errors = atomic_load(&g_sd_errors);
        if (fsync(file->fd) == 0 && atomic_load(&g_sd_errors) == errors) {
            file->partial = false;
            file->unsynced = false;
            path = WL_FS_READ_CARD;
        } else {
            path = WL_FS_READ_CACHED;
        }
    } else if (path == WL_FS_READ_CACHED && file->partial) {
        // a part sector it wrote is still in FatFs's window
        if (fsync(file->fd) != 0) {
            return WL_ERR_UNSUPPORTED;
        }
        file->partial = false;
        file->unsynced = false;
    }
    WlFatReadFn read = path == WL_FS_READ_CARD ? sd_card_read : sd_cached_read;
    WlFatReader rd = {.whole = read, .part = read, .bounce = ff->bounce, .max_sectors = atomic_load(&g_fs_read_max)};
    WlResult r = wl_fat_read(&g_sd_vol, &ff->map, &rd, offset, dst, size);
    fs_count_transfers(rd.transfers);
    sd_report();
    if (r == WL_ERR_RANGE) {
        atomic_store(&file->stale, true); // (it grew past its map)
        return WL_ERR_UNSUPPORTED;
    }
    if (r != WL_OK) {
        if (!atomic_exchange(&g_sd_failed, true)) {
            WL_LOG_W("FS", "%s: a read straight from the card failed at %u (%u bytes): read through libfat%s",
                     file->path, (unsigned)offset, (unsigned)size,
                     atomic_load(&g_sd_serial) ? "" : " (sdlockold: the card's driver shared unserialised)");
        }
        return WL_ERR_UNSUPPORTED;
    }
    return WL_OK;
}

// One command of a write straight to the card, through libdvm's cache disc: a page it holds over these sectors takes
// the bytes (written back with it), a part of a page it does not hold is loaded first, and whole pages it does not
// hold go to the card in one transfer (libdvm 2.1.0 dvm_cache.c, _dvmDiscCacheReadWrite: storage-io R21): so libfat
// reads these sectors right afterwards whatever it held.
static bool sd_dvm_write(void *user, uint32_t sector, uint32_t count, const void *src) {
    (void)user;
    uint32_t t = fs_call_begin(WL_FS_CALL_OURS, NULL, false);
    bool ok = dvmDiscWriteSectors(g_sd_disc, src, sector, count);
    fs_call_end(t);
    return ok;
}

// The handle's map, made (again) when its clusters may have changed, covering [0, end). NULL: libfat writes.
static FastFile *fs_fast_mapped(WlPlatformFile *file, uint64_t end) {
    FastFile *ff = file->fast;
    if (ff == NULL) {
        ff = memalign(WL_FAT_ALIGN, sizeof *ff);
        if (ff == NULL) {
            return NULL;
        }
        memset(ff, 0, sizeof *ff);
        file->fast = ff;
    }
    if (ff->off) {
        return NULL;
    }
    if (atomic_exchange(&file->stale, false) && !fs_fast_map(file, ff, end)) {
        if (!ff->off) {
            atomic_store(&file->stale, true);
        }
        return NULL;
    }
    return ff;
}

// A write of whole sectors inside the file's clusters straight to the card (fs.h, "Writes straight to the SD
// card"): its runs through sd_dvm_write, the last sector through libfat. FatFs caps its commands at one cluster
// (ff.c f_write: storage-io R19); these go up to WL_FS_WRITE_MAX_SECTORS. WL_ERR_UNSUPPORTED: libfat writes it all.
static WlResult fs_fast_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size) {
    // (a write-only handle in place through libfat: libfat cannot read it, so its map is not checked by a read;
    // one growing ahead checks it by a sector past its bytes: fs_fast_map)
    bool on = wl_platform_fs_straight_write() && atomic_load(&g_sd_fast) && atomic_load(&g_fast_on) && file->fd >= 0 &&
              g_sd_disc != NULL && strncmp(file->path, "sd:/", 4) == 0 && file->mode != WL_FILE_WRITE_NEW;
    WlFsWriteWay way = wl_fs_write_way(on, offset, size, (uintptr_t)src, file->size, on && fs_other_writer(file),
                                       on && atomic_load(&g_fs_part_hash) == fs_path_hash(file->path));
    if (way == WL_FS_WRITE_STRAIGHT && atomic_load(&g_sd_write_failed)) {
        way = WL_FS_WRITE_FAILED;
    }
    if (way != WL_FS_WRITE_STRAIGHT) {
        if (on) {
            wl_fs_note_write(way, size, 0u, 0u);
        }
        return WL_ERR_UNSUPPORTED;
    }
    FastFile *ff = fs_fast_mapped(file, offset + size);
    if (ff == NULL) {
        return WL_ERR_UNSUPPORTED;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    uint32_t commands = 0, last = size - 512u;
    WlResult r = wl_fs_write_runs(&g_sd_vol, &ff->map, offset, src, last, WL_FS_WRITE_MAX_SECTORS, sd_dvm_write, NULL,
                                  &commands);
    if (r == WL_ERR_RANGE) {
        atomic_store(&file->stale, true); // (its map ends short of its size: mapped again at the next call)
        return WL_ERR_UNSUPPORTED;
    }
    if (r == WL_OK) {
        // the last sector through libfat: FatFs marks the file modified (its time written at the next sync) and
        // keeps its position as a write of its own would leave it
        bool full = false;
        r = fs_write_at_c(file, offset + last, (const uint8_t *)src + last, 512u, &full);
        commands++;
    }
    sd_report();
    if (r != WL_OK) {
        // (libfat writes the whole call again, as if it had never gone straight)
        if (!atomic_exchange(&g_sd_write_failed, true)) {
            WL_LOG_W("FS", "%s: a write straight to the card failed at %u (%u bytes, %s): libfat writes from now on",
                     file->path, (unsigned)offset, (unsigned)size, wl_result_name(r));
        }
        return WL_ERR_UNSUPPORTED;
    }
    wl_fs_note_write(WL_FS_WRITE_STRAIGHT, size, (uint32_t)(wl_platform_fs_clock_us() - t0), commands);
    return WL_OK;
}

// ---- the fixed-size handle (xi, 2026-11-23: fs.h, "A fixed-size file") ------------------------------------------

// Sectors straight between the card and the caller, libdvm's pages over them kept coherent and none loaded
// (dvm_cache_wii.h wl_dvm_cache_wii_through; the card's lock held for the transfer, sd_transfer)
static bool sd_through_read(void *user, uint32_t sector, uint32_t count, void *dst) {
    (void)user;
    uint32_t t = fs_call_begin(WL_FS_CALL_OURS, NULL, false);
    bool ok = wl_dvm_cache_wii_through(g_sd_disc, dst, sector, count, false);
    fs_call_end(t);
    return ok;
}

static bool sd_through_write(void *user, uint32_t sector, uint32_t count, const void *src) {
    (void)user;
    uint32_t t = fs_call_begin(WL_FS_CALL_OURS, NULL, false);
    bool ok = wl_dvm_cache_wii_through(g_sd_disc, (void *)src, sector, count, true);
    fs_call_end(t);
    return ok;
}

// The handle just opened (O_RDWR through libfat, which it never reads or writes through again): the card's volume
// read, the straight writes on and none failed, this file's libdvm cache (wl_dvm_cache_wii_through needs it), and the
// file's map made over its whole size (fs_fast_map: no sync, the handle has written nothing; its check reads a sector
// of the last cluster through libfat once).
static WlResult fs_fixed_open(WlPlatformFile *file) {
    if (!wl_platform_fs_straight_write() || !atomic_load(&g_sd_fast) || atomic_load(&g_sd_write_failed) ||
        g_sd_disc == NULL || !wl_dvm_cache_wii_is(g_sd_disc) || strncmp(file->path, "sd:/", 4) != 0 ||
        file->size == 0u || (file->size & 511u) != 0u) {
        return WL_ERR_UNSUPPORTED;
    }
    FastFile *ff = fs_fast_mapped(file, file->size);
    if (ff == NULL || (uint64_t)ff->map.clusters * g_sd_vol.cluster_sectors * 512u < file->size) {
        WL_LOG_W("FS", "%s: no map of its clusters: not opened fixed", file->path);
        return WL_ERR_UNSUPPORTED;
    }
    WL_LOG_I("FS", "%s: opened fixed, %u KB in %u runs of clusters, straight to and from the card", file->path,
             (unsigned)(file->size >> 10), (unsigned)ff->map.count);
    return WL_OK;
}

// (xi, 2026-11-23) A read-only fixed handle just opened (O_RDONLY through libfat, which only the check below reads it
// through: fs.h, "A fixed-size file, read only"): the card's volume read, this file's libdvm cache
// (wl_dvm_cache_wii_through needs it), and the file's map made over its whole size; checked against libfat's bytes
// when `check` (fs_fast_map: a sector of the last cluster), else taken as made. No line logged: the game opens hundreds.
static WlResult fs_fixed_read_open(WlPlatformFile *file, bool check) {
    if (!atomic_load(&g_sd_fast) || g_sd_disc == NULL || !wl_dvm_cache_wii_is(g_sd_disc) ||
        strncmp(file->path, "sd:/", 4) != 0 || file->size == 0u) {
        return WL_ERR_UNSUPPORTED;
    }
    FastFile *ff = memalign(WL_FAT_ALIGN, sizeof *ff);
    if (ff == NULL) {
        return WL_ERR_UNSUPPORTED;
    }
    memset(ff, 0, sizeof *ff);
    ff->checked = !check;
    file->fast = ff;
    ff = fs_fast_mapped(file, file->size);
    if (ff == NULL || (uint64_t)ff->map.clusters * g_sd_vol.cluster_sectors * 512u < file->size) {
        return WL_ERR_UNSUPPORTED; // (the caller closes the handle: fs_fast_forget frees the map)
    }
    return WL_OK;
}

static WlResult fs_fixed_io(WlPlatformFile *file, bool write, uint64_t offset, void *buf, uint32_t size,
                            uint32_t *commands) {
    FastFile *ff = file->fast;
    if (ff == NULL || ff->off) {
        return WL_ERR_STATE;
    }
    if (file->mode == WL_FILE_FIXED_READ && !atomic_load(&g_sd_fast)) {
        return WL_ERR_UNSUPPORTED; // (a map found wrong since its open: fs.h, the caller's libfat way)
    }
    WlResult r;
    if (write) {
        r = wl_fs_write_runs(&g_sd_vol, &ff->map, offset, buf, size, WL_FS_WRITE_MAX_SECTORS, sd_through_write, NULL,
                             commands);
    } else {
        WlFatReader rd = {.whole = sd_through_read, .part = sd_through_read, .bounce = ff->bounce,
                          .max_sectors = file->mode == WL_FILE_FIXED_READ ? atomic_load(&g_fxr_read_max)
                                                                          : WL_FS_READ_MAX_SECTORS_TOP};
        r = wl_fat_read(&g_sd_vol, &ff->map, &rd, offset, buf, size);
        *commands = rd.transfers;
        fs_count_transfers(rd.transfers);
    }
    return r == WL_ERR_RANGE || r == WL_OK ? r : WL_ERR_IO;
}

// A write, flush or close of a file on the SD card raised for the call (fs.h, "The card's calls raised").
static uint32_t fs_boost_begin(const WlPlatformFile *file) {
    return file->fd >= 0 && strncmp(file->path, "sd:/", 4) == 0 ? sd_boost(&g_boost_calls) : 0u;
}

static void fs_boost_end(uint32_t token) {
    sd_unboost(token);
}

// ---- growing files written ahead (fs.h; fs_posix.inc's fs_bulk_ok, fs_bulk_cluster, fs_bulk_write) -------------

static bool fs_bulk_ok(const WlPlatformFile *file) {
    return wl_platform_fs_straight_write() && atomic_load(&g_sd_fast) && atomic_load(&g_fast_on) && file->fd >= 0 &&
           g_sd_disc != NULL && g_sd_vol.cluster_sectors != 0u && strncmp(file->path, "sd:/", 4) == 0 &&
           !atomic_load(&g_sd_write_failed) && !fs_other_writer(file);
}

static uint32_t fs_bulk_cluster(void) {
    return g_sd_vol.cluster_sectors * 512u;
}

// The whole sectors of a file growing ahead, inside its length on the card (its clusters allocated: R25), along its
// runs through libdvm's cache disc (R24), the last through libfat when `tail` (FatFs marks the file modified and
// refreshes its window should it hold the sector: R23). Its map is made again after each step (the step changed
// its clusters: fs_grow_room marks it stale), a sync first (fs_fast_map).
static WlResult fs_bulk_write(WlPlatformFile *file, uint64_t offset, const void *src, uint32_t size, bool tail) {
    if (!fs_bulk_ok(file) || ((uintptr_t)src & 31u) != 0u || ((offset | size) & 511u) != 0u || size == 0u) {
        return WL_ERR_UNSUPPORTED;
    }
    FastFile *ff = fs_fast_mapped(file, offset + size);
    if (ff == NULL) {
        return WL_ERR_UNSUPPORTED;
    }
    uint64_t t0 = wl_platform_fs_clock_us();
    uint32_t commands = 0, body = tail ? size - 512u : size;
    WlResult r = wl_fs_write_runs(&g_sd_vol, &ff->map, offset, src, body, WL_FS_WRITE_MAX_SECTORS, sd_dvm_write, NULL,
                                  &commands);
    if (r == WL_ERR_RANGE) {
        atomic_store(&file->stale, true);
        return WL_ERR_UNSUPPORTED;
    }
    if (r == WL_OK && body < size) {
        bool full = false;
        r = fs_write_at_c(file, offset + body, (const uint8_t *)src + body, 512u, &full);
        commands++;
    }
    // (no sd_report here: this runs on the log's writer thread for a stream, and the lines come at the next read)
    if (r != WL_OK) {
        if (!atomic_exchange(&g_sd_write_failed, true)) {
            WL_LOG_W("FS", "%s: a write straight to the card of a growing file failed at %u (%u bytes, %s): libfat "
                     "writes from now on", file->path, (unsigned)offset, (unsigned)size, wl_result_name(r));
        }
        return WL_ERR_IO;
    }
    wl_fs_note_grow_write(body, (uint32_t)(wl_platform_fs_clock_us() - t0), commands);
    return WL_OK;
}
