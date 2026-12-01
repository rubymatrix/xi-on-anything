// SPDX-License-Identifier: MIT
// Between the Wii backend's files (not part of the platform API): wii/dvm_cache_wii.c, libdvm's disc cache with its
// straddle bug fixed.
#pragma once
#include <stdbool.h>
#include <dvm.h>

// Whether `disc` is a cache this file's dvmDiscCacheCreate made (its interface), not libfat.a's dvm_cache.o's or a
// disc left uncached. fs_wii.c's mount line names the cache by it, and its call pulls dvm_cache_wii.o into every link
// that has fs_wii.o: a link that took libfat.a's dvm_cache.o first (libfat listed before wl_platform) then fails with
// two definitions of dvmDiscCacheCreate instead of keeping libdvm 2.1.0's cache unseen.
bool wl_dvm_cache_wii_is(const DvmDisc *disc);

// xi (wii/xiwl, 2026-11-23): `num_sectors` sectors at `first_sector` moved straight between the disc under the cache
// and `buffer` (the swap file's fixed-size handle, fs_wii.c), coherent with the cache without loading a page: a write
// goes to the disc and every page the cache holds over those sectors takes the same bytes; a read comes from the disc
// and every page held over them gives its own (they may be newer: not yet written back). No page is loaded, evicted
// or moved in the LRU order, so a 4 KB transfer costs its 8 sectors, never a 32 KB page. Under the cache's lock, as
// its own transfers are. False: not this file's cache, out of range, or the disc's transfer failed (the pages are
// then as they were).
bool wl_dvm_cache_wii_through(DvmDisc *disc, void *buffer, sec_t first_sector, sec_t num_sectors, bool is_write);
