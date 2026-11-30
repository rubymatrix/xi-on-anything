// SPDX-License-Identifier: MIT
// The file suite (suite_fs.c) on the host stub: sd:/ and usb:/ are
// temp directories. Run once with SD only (USB absent, as in Dolphin) and once with both
// devices; plus host-only checks of the stub's path rules.
#define _POSIX_C_SOURCE 200809L
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wl/platform/fs.h"
#include "wl/platform/host/fs_host.h"
#include "tests/platform/check.h"
#include "greatest.h"

static int g_fail;
static int g_pass;

void wlt_report(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

void wlt_check(const char *name, bool ok, const char *detail) {
    if (ok) {
        g_pass++;
    } else {
        g_fail++;
        printf("FAIL %s: %s\n", name, detail ? detail : "-");
    }
}

void wlt_suite_fs(void);

static char g_sd[256];
static char g_usb[256];

static void make_dirs(void) {
    // (fsync on a disk behind a busy machine takes minutes: the files go to a tmpfs when there is one)
    const char *base = getenv("TMPDIR");
    if (base == NULL && access("/dev/shm", W_OK | X_OK) == 0) {
        base = "/dev/shm";
    }
    snprintf(g_sd, sizeof g_sd, "%s/wlfs_sd_XXXXXX", base != NULL ? base : "/tmp");
    snprintf(g_usb, sizeof g_usb, "%s/wlfs_usb_XXXXXX", base != NULL ? base : "/tmp");
    if (mkdtemp(g_sd) == NULL || mkdtemp(g_usb) == NULL) {
        perror("mkdtemp");
        exit(2);
    }
}

TEST host_paths(void) {
    WlPlatformFile *f;
    wl_host_fs_set_root(WL_DEVICE_SD, NULL);
    wl_host_fs_set_root(WL_DEVICE_USB, NULL);
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_mount(WL_DEVICE_SD));
    ASSERT(!wl_platform_fs_mounted(WL_DEVICE_SD));
    ASSERT_EQ(WL_ERR_STATE, wl_platform_fs_open("sd:/x", WL_FILE_READ, &f));
    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    ASSERT_EQ(WL_OK, wl_platform_fs_mount(WL_DEVICE_SD));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_open("sd:/../escape", WL_FILE_READ, &f));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_open("SD:/x", WL_FILE_READ, &f));
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_open("sd:/nothing", WL_FILE_READ, &f));
    wl_platform_fs_unmount(WL_DEVICE_SD);
    ASSERT(!wl_platform_fs_mounted(WL_DEVICE_SD));
    ASSERT_EQ(WL_ERR_STATE, wl_platform_fs_open("sd:/x", WL_FILE_READ, &f));
    uint32_t ios = 0;
    ASSERT_EQ(WL_OK, wl_platform_fs_ios_init(&ios));
    ASSERT_EQ(58u, ios);
    PASS();
}

TEST fs_sd_only(void) {
    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    wl_host_fs_set_root(WL_DEVICE_USB, NULL);
    wlt_suite_fs();
    ASSERT(g_pass > 55);
    ASSERT_EQ(0, g_fail);
    PASS();
}

TEST fs_sd_and_usb(void) {
    g_pass = 0;
    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    wl_host_fs_set_root(WL_DEVICE_USB, g_usb);
    wlt_suite_fs();
    ASSERT(g_pass > 60);
    ASSERT_EQ(0, g_fail);
    PASS();
}

// Makes `rel` below `root` and every folder on the way, as mkdir -p would.
static void make_tree(const char *root, const char *rel) {
    char path[600];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    for (char *p = path + strlen(root) + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(path, 0777);
            *p = '/';
        }
    }
    mkdir(path, 0777);
}

static void touch(const char *root, const char *rel) {
    char path[600];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    int fd = open(path, O_WRONLY | O_CREAT, 0666);
    if (fd >= 0) {
        close(fd);
    }
}

TEST exists_finds_files_and_directories(void) {
    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    wl_host_fs_set_root(WL_DEVICE_USB, NULL);
    ASSERT(!wl_platform_fs_exists("sd:/exists_dir"));
    ASSERT_EQ(WL_OK, wl_platform_fs_mount(WL_DEVICE_SD));
    make_tree(g_sd, "exists_dir");
    touch(g_sd, "exists_dir/file");
    ASSERT(wl_platform_fs_exists("sd:/exists_dir"));
    ASSERT(wl_platform_fs_exists("sd:/exists_dir/file"));
    ASSERT(!wl_platform_fs_exists("sd:/exists_dir/missing"));
    ASSERT(!wl_platform_fs_exists("usb:/exists_dir"));
    ASSERT(!wl_platform_fs_exists("sd:/../etc"));
    ASSERT(!wl_platform_fs_exists("exists_dir"));
    ASSERT(!wl_platform_fs_exists(NULL));
    wl_platform_fs_unmount(WL_DEVICE_SD);
    ASSERT(!wl_platform_fs_exists("sd:/exists_dir"));
    PASS();
}

static void mount_both(void) {
    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    wl_host_fs_set_root(WL_DEVICE_USB, g_usb);
    wl_platform_fs_mount(WL_DEVICE_SD);
    wl_platform_fs_mount(WL_DEVICE_USB);
}

TEST app_dir_prefers_sd_and_falls_back_to_usb(void) {
    char out[64];
    mount_both();
    // nothing anywhere: the SD card's folder, where a first run would make it
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_find_app_dir("game", "maps", out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/game", out);
    // the SD card has the folder but not the marker (a stale or empty folder); USB has both
    make_tree(g_sd, "apps/game");
    make_tree(g_usb, "apps/game/maps");
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("game", "maps", out, sizeof out));
    ASSERT_STR_EQ("usb:/apps/game", out);
    // without a marker the SD card's folder is enough
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("game", NULL, out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/game", out);
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("game", "", out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/game", out);
    // both qualify: the SD card wins
    make_tree(g_sd, "apps/game/maps");
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("game", "maps", out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/game", out);
    // a marker below the folder, and a file as marker
    make_tree(g_usb, "apps/other/data");
    touch(g_usb, "apps/other/data/game.pak");
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("other", "data/game.pak", out, sizeof out));
    ASSERT_STR_EQ("usb:/apps/other", out);
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_find_app_dir("other", "data/missing.pak", out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/other", out);
    PASS();
}

TEST app_dir_skips_an_unmounted_device(void) {
    char out[64];
    mount_both();
    make_tree(g_sd, "apps/lonely/maps");
    make_tree(g_usb, "apps/lonely/maps");
    wl_platform_fs_unmount(WL_DEVICE_SD);
    ASSERT_EQ(WL_OK, wl_platform_fs_find_app_dir("lonely", "maps", out, sizeof out));
    ASSERT_STR_EQ("usb:/apps/lonely", out);
    wl_platform_fs_unmount(WL_DEVICE_USB);
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_find_app_dir("lonely", "maps", out, sizeof out));
    ASSERT_STR_EQ("sd:/apps/lonely", out);
    PASS();
}

TEST app_dir_rejects_bad_arguments(void) {
    char out[64] = "untouched";
    mount_both();
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir(NULL, "maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("", "maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("a/b", "maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("..", "maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir(".hidden", "maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "/maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "../maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "a/../maps", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "a\\b", out, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "maps", NULL, sizeof out));
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "maps", out, 0));
    // the answer does not fit: "sd:/apps/game" is 13 characters and its end
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir("game", "maps", out, 13));
    char name[WL_FS_PATH_MAX + 8];
    memset(name, 'n', sizeof name - 1);
    name[sizeof name - 1] = '\0';
    ASSERT_EQ(WL_ERR_ARG, wl_platform_fs_find_app_dir(name, "maps", out, sizeof out));
    ASSERT_STR_EQ("untouched", out);
    // exactly fitting
    ASSERT_EQ(WL_ERR_NOT_FOUND, wl_platform_fs_find_app_dir("nowhere", "maps", out, 17));
    ASSERT_STR_EQ("sd:/apps/nowhere", out);
    PASS();
}

// The BAT views of MEM1 (24 MB) and MEM2 up to the IPC buffer's end, cached and uncached, are DMA addresses;
// nothing else (MEM2's last 12 MB are IOS's).
TEST dma_ok_takes_the_bat_views_only(void) {
    ASSERT(wl_fs_dma_ok(0x80000000u, 512));
    ASSERT(wl_fs_dma_ok(0x817FFE00u, 512));
    ASSERT(!wl_fs_dma_ok(0x817FFF00u, 512)); // past MEM1's end
    ASSERT(wl_fs_dma_ok(0x90000000u, 131072));
    ASSERT(wl_fs_dma_ok(0x933E0000u, 0x20000u)); // libogc's IPC buffer: its heaps are DMA buffers
    ASSERT(wl_fs_dma_ok(0x933FFE00u, 512));
    ASSERT(!wl_fs_dma_ok(0x933FFF00u, 512)); // across the IPC buffer's end
    ASSERT(!wl_fs_dma_ok(0x93400000u, 512)); // IOS's work area
    ASSERT(!wl_fs_dma_ok(0x93FFFE00u, 512));
    ASSERT(!wl_fs_dma_ok(0x94000000u, 512));
    ASSERT(wl_fs_dma_ok(0xC0001000u, 512));  // uncached MEM1
    ASSERT(wl_fs_dma_ok(0xD0000000u, 512));  // uncached MEM2
    ASSERT(!wl_fs_dma_ok(0xD3400000u, 512)); // uncached IOS work area
    ASSERT(!wl_fs_dma_ok(0x8C000000u, 512)); // between MEM1 and MEM2
    ASSERT(!wl_fs_dma_ok(0x00010000u, 512)); // a guest page-table EA
    ASSERT(!wl_fs_dma_ok(0x1C000000u, 512));
    ASSERT(!wl_fs_dma_ok(0x40000000u, 512));
    ASSERT(!wl_fs_dma_ok(0xFFFFFE00u, 512));
    // another bound (what IPC_GetBufferHi says on the console), never past MEM2's 64 MB
    ASSERT(wl_fs_dma_ok_below(0x93FFFE00u, 512, 0x14000000u));
    ASSERT(!wl_fs_dma_ok_below(0x93FFFF00u, 512, 0x14000000u));
    ASSERT(!wl_fs_dma_ok_below(0x93300000u, 512, 0x13300000u));
    ASSERT(!wl_fs_dma_ok_below(0x90000000u, 512, 0x18000000u));
    ASSERT(wl_fs_dma_ok_below(0x80000000u, 512, 0x13300000u));
    PASS();
}

// A driver that fails its first `fail` calls (wl_fs_retry's fake device).
typedef struct {
    uint32_t fail, calls, pauses;
} FakeDrive;

static bool fake_op(void *user) {
    FakeDrive *d = user;
    return ++d->calls > d->fail;
}

static void fake_pause(void *user) {
    ((FakeDrive *)user)->pauses++;
}

TEST retry_tries_again_until_it_works_or_runs_out(void) {
    uint32_t tries = 0;
    FakeDrive d = {0};
    ASSERT(wl_fs_retry(fake_op, &d, WL_FS_RETRIES, fake_pause, &tries));
    ASSERT_EQ(1u, tries);
    ASSERT_EQ(0u, d.pauses);
    d = (FakeDrive){.fail = 2};
    ASSERT(wl_fs_retry(fake_op, &d, WL_FS_RETRIES, fake_pause, &tries)); // a transient failure, twice
    ASSERT_EQ(3u, tries);
    ASSERT_EQ(2u, d.pauses);
    d = (FakeDrive){.fail = 3};
    ASSERT(!wl_fs_retry(fake_op, &d, WL_FS_RETRIES, fake_pause, &tries)); // three: the error
    ASSERT_EQ(3u, tries);
    ASSERT_EQ(3u, d.calls);
    ASSERT_EQ(2u, d.pauses);
    d = (FakeDrive){.fail = 1};
    ASSERT(!wl_fs_retry(fake_op, &d, 0, NULL, &tries)); // sdretryold: no retry
    ASSERT_EQ(1u, tries);
    PASS();
}

TEST commands_are_counted_by_size_and_logged(void) {
    ASSERT_EQ(0u, wl_fs_cmd_class(1));
    ASSERT_EQ(1u, wl_fs_cmd_class(2));
    ASSERT_EQ(1u, wl_fs_cmd_class(8));
    ASSERT_EQ(2u, wl_fs_cmd_class(9));
    ASSERT_EQ(2u, wl_fs_cmd_class(64));
    ASSERT_EQ(3u, wl_fs_cmd_class(65));
    ASSERT_EQ(3u, wl_fs_cmd_class(255));
    ASSERT_EQ(4u, wl_fs_cmd_class(256));
    ASSERT_EQ(4u, wl_fs_cmd_class(100000));
    WlFsCmdCounts c = {0};
    c.n[0][1] = 44, c.us[0][1] = 52300; // 44 page-ins of 4 KB, 52 ms
    c.n[0][4] = 900, c.us[0][4] = 15000000;
    c.n[1][2] = 3, c.us[1][2] = 9999;
    c.kib[0] = 115376, c.kib[1] = 96;
    c.retried = 2, c.recovered = 1;
    char line[400];
    wl_fs_cmd_format(&c, line, sizeof line);
    ASSERT_STR_EQ("sd: commands: reads 2-8:44 52ms, 256+:900 15000ms; writes 9-64:3 9ms; 115376 KB read, 96 KB "
                  "written; 2 retried, 1 recovered",
                  line);
    WlFsCmdCounts z = {0};
    wl_fs_cmd_format(&z, line, sizeof line);
    ASSERT_STR_EQ("sd: commands: reads none; writes none; 0 KB read, 0 KB written; 0 retried, 0 recovered", line);
    char tiny[16];
    wl_fs_cmd_format(&c, tiny, sizeof tiny); // cut, terminated
    ASSERT_STR_EQ("sd: commands: r", tiny);
    WlFsCmdCounts host;
    wl_platform_fs_sd_counts(&host); // the host has no SD driver: zeros
    ASSERT_EQ(0, memcmp(&host, &z, sizeof z));
    PASS();
}

// A handle that writes reads straight from the card, synced first when it wrote since its last sync;
// "sdwriterold" through libdvm's cache.
// The transfers' lines by call (fs.h, "libfat's transfers by call"), and the host's count of each call with the
// folders its path walks: the fake card's folder pages at libdvm's default (4, LRU: "sdpagesold") miss every time
// on a path through 5 folders; WL_FS_SD_PAGES (16) keep a path through 9.
TEST libfat_calls_are_counted_by_kind(void) {
    WlFsCallCounts c = {0};
    c.calls[WL_FS_CALL_OPEN] = 230, c.folders[WL_FS_CALL_OPEN] = 2070;
    c.reads[WL_FS_CALL_OPEN] = 2290, c.read_kib[WL_FS_CALL_OPEN] = 73280, c.us[WL_FS_CALL_OPEN] = 6900400;
    c.calls[WL_FS_CALL_LIST] = 3, c.folders[WL_FS_CALL_LIST] = 9;
    c.calls[WL_FS_CALL_WRITE] = 12, c.writes[WL_FS_CALL_WRITE] = 2, c.write_kib[WL_FS_CALL_WRITE] = 1;
    c.reads[WL_FS_CALL_OTHER] = 7, c.read_kib[WL_FS_CALL_OTHER] = 224, c.us[WL_FS_CALL_OTHER] = 21000;
    c.fat_reads = 5;
    char line[512];
    wl_fs_calls_format(&c, true, line, sizeof line);
    ASSERT_STR_EQ("sd: libfat's transfers for paths: open 230 calls (2070 folders): 2290 reads 73280 KB, 6900 ms; list "
                  "3 calls (9 folders): 0 reads 0 KB, 0 ms",
                  line);
    wl_fs_calls_format(&c, false, line, sizeof line);
    ASSERT_STR_EQ("sd: libfat's transfers for files: write 12 calls: 0 reads 0 KB, 2 writes 1 KB, 0 ms; other 0 calls: "
                  "7 reads 224 KB, 21 ms; 5 of the reads in the FATs",
                  line);
    WlFsCallCounts z = {0};
    wl_fs_calls_format(&z, true, line, sizeof line);
    ASSERT_STR_EQ("sd: libfat's transfers for paths: none", line);

    wl_host_fs_set_root(WL_DEVICE_SD, g_sd);
    wl_host_fs_set_root(WL_DEVICE_USB, NULL);
    ASSERT_EQ(WL_OK, wl_platform_fs_mount(WL_DEVICE_SD));
    make_tree(g_sd, "calls/a/b/c");
    touch(g_sd, "calls/a/b/c/f");
    ASSERT_EQ(WL_FS_SD_PAGES, wl_platform_fs_sd_pages());
    wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES_OLD);
    wl_fs_fake_card_reset();
    WlFsCallCounts c0, c1, c2, c3;
    wl_platform_fs_calls(&c0);
    ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/f")); // the root, calls, a, b, c: 5 folders, 5 pages loaded
    wl_platform_fs_calls(&c1);
    ASSERT_EQ(1u, c1.calls[WL_FS_CALL_LOOK] - c0.calls[WL_FS_CALL_LOOK]);
    ASSERT_EQ(5u, c1.folders[WL_FS_CALL_LOOK] - c0.folders[WL_FS_CALL_LOOK]);
    ASSERT_EQ(5u, c1.reads[WL_FS_CALL_LOOK] - c0.reads[WL_FS_CALL_LOOK]);
    ASSERT_EQ(160u, c1.read_kib[WL_FS_CALL_LOOK] - c0.read_kib[WL_FS_CALL_LOOK]);
    ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/f")); // the same 5 again: each evicted before it is read again
    ASSERT(!wl_platform_fs_exists("sd:/calls/x"));
    wl_platform_fs_calls(&c2);
    ASSERT_EQ(5u + 2u, c2.reads[WL_FS_CALL_LOOK] - c1.reads[WL_FS_CALL_LOOK]);
    ASSERT(!wl_platform_fs_exists("sd:/calls/x")); // the root and calls held now
    WlFsCallCounts c2b;
    wl_platform_fs_calls(&c2b);
    ASSERT_EQ(c2.reads[WL_FS_CALL_LOOK], c2b.reads[WL_FS_CALL_LOOK]);
    WlPlatformFile *f = NULL;
    ASSERT_EQ(WL_OK, wl_platform_fs_open("sd:/calls/a/b/c/f", WL_FILE_READ, &f));
    wl_platform_fs_close(f);
    WlPlatformDir *d = NULL;
    ASSERT_EQ(WL_OK, wl_platform_fs_dir_open("sd:/calls/a", &d)); // the root, calls and a itself
    char name[64];
    WlPlatformStat st;
    ASSERT_EQ(WL_OK, wl_platform_fs_dir_next(d, name, sizeof name, &st)); // b's stat: 3 folders
    wl_platform_fs_dir_close(d);
    wl_platform_fs_calls(&c3);
    ASSERT_EQ(1u, c3.calls[WL_FS_CALL_OPEN] - c2b.calls[WL_FS_CALL_OPEN]);
    ASSERT_EQ(5u, c3.folders[WL_FS_CALL_OPEN] - c2b.folders[WL_FS_CALL_OPEN]);
    ASSERT_EQ(1u, c3.calls[WL_FS_CALL_SYNC] - c2b.calls[WL_FS_CALL_SYNC]);        // the close
    ASSERT(c3.calls[WL_FS_CALL_LIST] - c2b.calls[WL_FS_CALL_LIST] >= 3u);         // opendir, readdir(s), closedir
    ASSERT_EQ(3u, c3.folders[WL_FS_CALL_LIST] - c2b.folders[WL_FS_CALL_LIST]);
    ASSERT_EQ(2u, c3.calls[WL_FS_CALL_LOOK] - c2b.calls[WL_FS_CALL_LOOK]);        // the open's fstat, b's stat
    ASSERT_EQ(3u, c3.folders[WL_FS_CALL_LOOK] - c2b.folders[WL_FS_CALL_LOOK]);
    ASSERT_EQ(0u, c3.us[WL_FS_CALL_LOOK]); // (the host times nothing)
    // 16 pages: a path through 9 folders (the first title's playlists') loads them once
    make_tree(g_sd, "calls/a/b/c/d/e/f/g");
    touch(g_sd, "calls/a/b/c/d/e/f/g/h");
    wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES);
    WlFsCallCounts c4, c5, c6;
    wl_platform_fs_calls(&c4);
    ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/d/e/f/g/h")); // (the 4 pages' 4 kept: the rest loaded)
    wl_platform_fs_calls(&c5);
    ASSERT_EQ(9u, c5.folders[WL_FS_CALL_LOOK] - c4.folders[WL_FS_CALL_LOOK]);
    ASSERT(c5.reads[WL_FS_CALL_LOOK] - c4.reads[WL_FS_CALL_LOOK] <= 9u);
    for (int i = 0; i < 3; i++) {
        ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/d/e/f/g/h"));
    }
    wl_platform_fs_calls(&c6);
    ASSERT_EQ(27u, c6.folders[WL_FS_CALL_LOOK] - c5.folders[WL_FS_CALL_LOOK]);
    ASSERT_EQ(0u, c6.reads[WL_FS_CALL_LOOK] - c5.reads[WL_FS_CALL_LOOK]);
    // back to 4 at once (the fake card's pages past them let go): the 9 folders miss every time again
    wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES_OLD);
    ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/d/e/f/g/h")); // (what the 4 kept may still hit)
    wl_platform_fs_calls(&c4);
    ASSERT(wl_platform_fs_exists("sd:/calls/a/b/c/d/e/f/g/h"));
    wl_platform_fs_calls(&c5);
    ASSERT_EQ(9u, c5.reads[WL_FS_CALL_LOOK] - c4.reads[WL_FS_CALL_LOOK]);
    // the count clamped to 1..WL_FS_SD_PAGES_MAX
    wl_platform_fs_sd_pages_set(0);
    ASSERT_EQ(1u, wl_platform_fs_sd_pages());
    wl_platform_fs_sd_pages_set(1000);
    ASSERT_EQ(WL_FS_SD_PAGES_MAX, wl_platform_fs_sd_pages());
    wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES);
    wl_fs_fake_card_reset();
    wl_platform_fs_unmount(WL_DEVICE_SD);
    PASS();
}

TEST a_writer_reads_from_the_card_after_a_sync(void) {
    ASSERT_EQ(WL_FS_READ_CARD, wl_fs_read_path(false, false, false));
    ASSERT_EQ(WL_FS_READ_CARD, wl_fs_read_path(false, true, true)); // (a reader never writes)
    ASSERT_EQ(WL_FS_READ_CARD, wl_fs_read_path(true, false, false));
    ASSERT_EQ(WL_FS_READ_SYNC_CARD, wl_fs_read_path(true, true, false));
    ASSERT_EQ(WL_FS_READ_CACHED, wl_fs_read_path(true, false, true));
    ASSERT_EQ(WL_FS_READ_CACHED, wl_fs_read_path(true, true, true));
    ASSERT(wl_platform_fs_writer_direct());
    wl_platform_fs_writer_direct_set(false);
    ASSERT(!wl_platform_fs_writer_direct());
    wl_platform_fs_writer_direct_set(true);
    PASS();
}

SUITE(fs_suite) {
    RUN_TEST(dma_ok_takes_the_bat_views_only);
    RUN_TEST(retry_tries_again_until_it_works_or_runs_out);
    RUN_TEST(commands_are_counted_by_size_and_logged);
    RUN_TEST(libfat_calls_are_counted_by_kind);
    RUN_TEST(a_writer_reads_from_the_card_after_a_sync);
    RUN_TEST(host_paths);
    RUN_TEST(fs_sd_only);
    RUN_TEST(fs_sd_and_usb);
    RUN_TEST(exists_finds_files_and_directories);
    RUN_TEST(app_dir_prefers_sd_and_falls_back_to_usb);
    RUN_TEST(app_dir_skips_an_unmounted_device);
    RUN_TEST(app_dir_rejects_bad_arguments);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    make_dirs();
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(fs_suite);
    char cmd[600];
    snprintf(cmd, sizeof cmd, "rm -rf '%s' '%s'", g_sd, g_usb); // our own mkdtemp names
    int rc = system(cmd);
    (void)rc;
    GREATEST_MAIN_END();
}
