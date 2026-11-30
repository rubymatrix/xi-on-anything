// SPDX-License-Identifier: MIT
// The host's fake card (fs.h, "The host's fake card"): a model of the commands devkitPro's libfat
// sends a card, included by fs_posix.inc on a backend without an SD driver of its own. It models
// what decides them:
// - FatFs built FF_FS_TINY (storage-io R23): one sector window `win` for the FAT, the directory and
// part
//   sectors of data; moving it off a changed sector writes that sector (a FAT sector to both FATs);
// - FatFs's f_write: the whole sectors of a cluster one disk_write from the caller's buffer (R19),
// clusters
//   added one at a time (create_chain: two FAT entries through the window), as FatFs takes them
//   (ff.c create_chain: a chain stretched takes the cluster after its last when it is free, else,
//   like a new chain, the first free one after the last cluster taken on the volume, last_clst,
//   wrapping at the card's end); a truncate, a file truncated by its open and a removed file free
//   theirs (remove_chain; f_open truncating a file moves last_clst to before its first cluster, to
//   reuse the hole), and a closed file keeps its clusters on the card by its path;
// - f_sync / f_close: the window, the directory entry, FSInfo (after a FAT change), then CTRL_SYNC,
// which
//   flushes libdvm's cache;
// - libdvm's cache (dvm_cache.c, R21/R24; since 2026-11-22 its control flow step for step, fk_disc):
//   wl_platform_fs_sd_pages (16; 4 before 2026-11-01) pages of 64 sectors, LRU (a part page's access
//   makes it the most recent; a whole page's does not); a transfer of a whole page from a
//   32-byte-aligned buffer that is not cached goes to the card itself, with what follows up to the
//   next cached page, anything else loads the page (but a whole-page write), copies and marks the
//   sectors dirty; an evicted or flushed page writes its dirty sectors as one command. With
//   wl_platform_fs_dvm_fix off ("dvmcacheold") it models libdvm 2.1.0's straddle bug as well
//   (wl/platform/wii/dvm_cache_wii.c): after a miss on a part page the next page is not searched;
// - the Wii's map of a file (fs_wii.c fs_fast_map, fat_map.c wl_fat_map_make): made from the file's
//   first cluster, or, when the file's map was made before and the file is longer now, kept and
//   extended from its last cluster along the FAT as it is now (an end or a free cluster inside the
//   file: WL_ERR_FORMAT, the handle's writes through libfat from then on); a write straight to the
//   card goes along the map, and the sectors it sends elsewhere than the file's own clusters are
//   counted (wl_fs_fake_card_faults).
// A card of 32 KB clusters (wl_fs_fake_card_size of them), two FATs of 8192 sectors, FSInfo at
// sector 1, each folder's entries in one sector. Commands are counted, not timed.
#define FK_PAGE 64u                          // sectors a libdvm page
#define FK_PAGES WL_FS_SD_PAGES_MAX          // libdvm's pages at most (g_fk.pages of them used: fs.h)
#define FK_CSECT (WL_FS_FAKE_CLUSTER / 512u) // sectors a cluster
#define FK_FSINFO 1u
#define FK_FAT 64u
#define FK_FSIZE 8192u
#define FK_DATA (FK_FAT + 2u * FK_FSIZE) // cluster 2's first sector (aligned to the pages)
#define FK_DIRS 4u                       // clusters 2..5: the folders' entries
#define FK_RUNS 128u
#define FK_CARD_MAX (1u << 18) // the card's clusters at most (8 GB)
#define FK_DISK 32u            // closed files whose clusters the model keeps by path

typedef struct {
    uint32_t page; // its first sector; UINT32_MAX empty
    uint32_t dirty_lo, dirty_hi;
} FkPage;

// A chain of clusters as runs.
typedef struct {
    uint32_t first[FK_RUNS], count[FK_RUNS];
    uint32_t runs, clusters;
} FkChain;

typedef struct {
    FkChain c;    // the file's clusters
    FkChain map;  // the Wii's map of them (fs_wii.c FastFile's)
    uint32_t dir; // its directory entry's sector
    bool checked; // its first map checked (fs_wii.c fs_fast_map)
    bool off;     // its map failed (WL_ERR_FORMAT): libfat writes it
} FkFile;

typedef struct {
    uint32_t hash; // fs_path_hash of its path; 0 free
    FkChain c;
} FkDisk;

static struct {
    atomic_flag lock;
    FkPage page[FK_PAGES];
    uint8_t order[FK_PAGES]; // libdvm's list: the pages by index, the most recent first (the empty ones last)
    uint32_t pages;          // those used (wl_platform_fs_sd_pages; 0 until the first use)
    uint32_t tick;
    uint32_t win; // the window's sector; UINT32_MAX none
    bool win_dirty, fsi_dirty;
    uint32_t card; // FatFs's n_fatent: clusters 2..card-1
    uint32_t last; // FatFs's last_clst
    uint8_t used[FK_CARD_MAX / 8u];
    FkFile file[WL_FS_MAX_FILES];
    FkDisk disk[FK_DISK];
    uint32_t n[2][WL_FS_CMD_CLASSES], sectors[2], syncs, fat_writes, page_loads;
    uint32_t walk[FK_PAGES], walk_used[FK_PAGES]; // the folders' pages a path walks (fake_walk): its hash, 0 none
    WlFsFakeCardFaults faults;
    bool ready;
} g_fk = {.lock = ATOMIC_FLAG_INIT, .card = FK_CARD_MAX};

static void fk_clear(void);

static void fk_lock(void) {
    while (atomic_flag_test_and_set(&g_fk.lock)) {
    }
    if (!g_fk.ready) {
        fk_clear(); // (the first use: an empty card)
    }
}

static void fk_unlock(void) {
    atomic_flag_clear(&g_fk.lock);
}

static void fk_cmd(int write, uint32_t sectors) {
    if (sectors > 0u) {
        g_fk.n[write][wl_fs_cmd_class(sectors)]++;
        g_fk.sectors[write] += sectors;
    }
}

static bool fk_used(uint32_t c) {
    return (g_fk.used[c / 8u] >> (c % 8u) & 1u) != 0u;
}

static void fk_mark(uint32_t c, bool on) {
    if (on) {
        g_fk.used[c / 8u] |= (uint8_t)(1u << (c % 8u));
    } else {
        g_fk.used[c / 8u] &= (uint8_t)~(1u << (c % 8u));
    }
}

static void fk_clear(void) {
    g_fk.pages = wl_platform_fs_sd_pages();
    for (uint32_t i = 0; i < FK_PAGES; i++) {
        g_fk.page[i] = (FkPage){.page = UINT32_MAX};
        g_fk.order[i] = (uint8_t)i;
    }
    g_fk.tick = 0;
    g_fk.win = UINT32_MAX;
    g_fk.win_dirty = g_fk.fsi_dirty = false;
    memset(g_fk.used, 0, sizeof g_fk.used);
    for (uint32_t c = 0; c < 2u + FK_DIRS; c++) {
        fk_mark(c, true); // (0 and 1 are not clusters; then the folders')
    }
    g_fk.last = 1u + FK_DIRS;
    memset(g_fk.file, 0, sizeof g_fk.file);
    memset(g_fk.disk, 0, sizeof g_fk.disk);
    memset(g_fk.n, 0, sizeof g_fk.n);
    g_fk.sectors[0] = g_fk.sectors[1] = 0;
    g_fk.syncs = g_fk.fat_writes = g_fk.page_loads = 0;
    memset(g_fk.walk, 0, sizeof g_fk.walk);
    memset(g_fk.walk_used, 0, sizeof g_fk.walk_used);
    memset(&g_fk.faults, 0, sizeof g_fk.faults);
    g_fk.ready = true;
}

static void fk_page_flush(FkPage *p) {
    if (p->page != UINT32_MAX && p->dirty_hi > p->dirty_lo) {
        fk_cmd(1, p->dirty_hi - p->dirty_lo);
        p->dirty_lo = p->dirty_hi = 0;
    }
}

// The card's sectors (libdvm's disc's num_sectors)
static uint32_t fk_sectors(void) {
    return FK_DATA + (g_fk.card - 2u) * FK_CSECT;
}

// libdvm's _dvmDiscCacheSearch: the page's entry, else the cached page nearest above it; NULL: neither.
static FkPage *fk_page_search(uint32_t page) {
    FkPage *ret = NULL;
    uint32_t min = UINT32_MAX;
    for (uint32_t i = 0; i < g_fk.pages; i++) {
        FkPage *p = &g_fk.page[g_fk.order[i]];
        if (p->page == UINT32_MAX) {
            break;
        }
        if (p->page == page) {
            return p;
        }
        if (p->page > page && p->page < min) {
            min = p->page;
            ret = p;
        }
    }
    return ret;
}

// The page made the most recent in libdvm's list.
static void fk_page_mru(FkPage *p) {
    uint8_t idx = (uint8_t)(p - g_fk.page);
    uint32_t at = 0;
    while (at < g_fk.pages && g_fk.order[at] != idx) {
        at++;
    }
    for (; at > 0u && at < g_fk.pages; at--) {
        g_fk.order[at] = g_fk.order[at - 1u];
    }
    g_fk.order[0] = idx;
}

// The page libdvm takes for a miss: its list's last, or the first of the empty pages at the list's end.
static FkPage *fk_page_victim(void) {
    uint32_t at = g_fk.pages - 1u;
    while (g_fk.page[g_fk.order[at]].page == UINT32_MAX && at > 0u &&
           g_fk.page[g_fk.order[at - 1u]].page == UINT32_MAX) {
        at--;
    }
    return &g_fk.page[g_fk.order[at]];
}

// libdvm's cache disc (_dvmDiscCacheReadWrite): `count` sectors at `sector`, read or written, from a buffer
// aligned to 32 bytes or not.
static void fk_disc(bool write, uint32_t sector, uint32_t count, bool aligned) {
    FkPage *p = NULL;
    uint32_t search_base = 0;
    bool fix = wl_platform_fs_dvm_fix();
    while (count > 0u) {
        uint32_t page = sector / FK_PAGE * FK_PAGE, off = sector - page;
        uint32_t n = FK_PAGE - off < count ? FK_PAGE - off : count;
        bool whole = off == 0u && n == FK_PAGE;
        if (page >= search_base) {
            p = fk_page_search(page);
            search_base = p != NULL ? p->page + 1u : UINT32_MAX;
        }
        if (p == NULL || p->page != page) {
            if (whole && aligned) {
                // whole uncached pages straight to the card, as one command up to the next cached page (the search's;
                // libdvm 2.1.0 after a miss: the page just taken, below, so the length wraps: the transfer's rest)
                uint32_t room = (p != NULL ? p->page : fk_sectors()) - sector;
                n = count < room ? count : room;
                fk_cmd(write ? 1 : 0, n);
                sector += n;
                count -= n;
                continue;
            }
            p = fk_page_victim();
            fk_page_flush(p);
            *p = (FkPage){.page = page};
            if (fix) {
                search_base = page + 1u; // (dvm_cache_wii.c's fix: the next page searched again)
            }
            if (!write || !whole) {
                uint32_t rest = fk_sectors() - page;
                fk_cmd(0, FK_PAGE < rest ? FK_PAGE : rest);
                g_fk.page_loads++;
            }
        }
        if (write) {
            if (p->dirty_hi <= p->dirty_lo) {
                p->dirty_lo = off;
                p->dirty_hi = off + n;
            } else {
                p->dirty_lo = off < p->dirty_lo ? off : p->dirty_lo;
                p->dirty_hi = off + n > p->dirty_hi ? off + n : p->dirty_hi;
            }
        }
        if (!whole) {
            fk_page_mru(p);
        }
        sector += n;
        count -= n;
    }
}

// FatFs's window moved to `sector` (UINT32_MAX: written back only); a changed FAT sector goes to
// both FATs.
static void fk_window(uint32_t sector, bool read) {
    if (g_fk.win == sector) {
        return;
    }
    if (g_fk.win != UINT32_MAX && g_fk.win_dirty) {
        fk_disc(true, g_fk.win, 1u, true);
        if (g_fk.win >= FK_FAT && g_fk.win < FK_FAT + FK_FSIZE) {
            fk_disc(true, g_fk.win + FK_FSIZE, 1u, true);
            g_fk.fat_writes++;
        }
        g_fk.win_dirty = false;
    }
    g_fk.win = sector;
    if (sector != UINT32_MAX && read) {
        fk_disc(false, sector, 1u, true);
    }
}

static void fk_fat_entry(uint32_t cluster) {
    fk_window(FK_FAT + cluster * 4u / 512u, true);
    g_fk.win_dirty = true;
    g_fk.fsi_dirty = true;
}

static FkFile *fk_file(const WlPlatformFile *file) {
    return &g_fk.file[(size_t)(file - g_files) % WL_FS_MAX_FILES];
}

// The chain's cluster at `index`; 0 past its end.
static uint32_t fk_at(const FkChain *c, uint32_t index) {
    for (uint32_t r = 0; r < c->runs; r++) {
        if (index < c->count[r]) {
            return c->first[r] + index;
        }
        index -= c->count[r];
    }
    return 0;
}

static uint32_t fk_last(const FkChain *c) {
    return c->runs > 0u ? c->first[c->runs - 1u] + c->count[c->runs - 1u] - 1u : 0u;
}

// The index of `cluster` in the chain; UINT32_MAX not in it.
static uint32_t fk_index(const FkChain *c, uint32_t cluster) {
    uint32_t at = 0;
    for (uint32_t r = 0; r < c->runs; r++) {
        if (cluster >= c->first[r] && cluster - c->first[r] < c->count[r]) {
            return at + cluster - c->first[r];
        }
        at += c->count[r];
    }
    return UINT32_MAX;
}

static void fk_append(FkChain *c, uint32_t cluster) {
    if (c->runs > 0u && c->first[c->runs - 1u] + c->count[c->runs - 1u] == cluster) {
        c->count[c->runs - 1u]++;
    } else if (c->runs < FK_RUNS) {
        c->first[c->runs] = cluster;
        c->count[c->runs] = 1u;
        c->runs++;
    } else {
        c->count[c->runs - 1u]++; // (the model's runs are full: counted as the last's)
        g_fk.faults.inexact++;
    }
    c->clusters++;
}

// FatFs's create_chain (R0.14b ff.c): a cluster after `prev` (0: a new chain's first), marked taken; 0: the card
// is full.
static uint32_t fk_take(uint32_t prev) {
    uint32_t n = g_fk.card, scl, ncl = 0;
    if (prev == 0u) {
        scl = g_fk.last >= 2u && g_fk.last < n ? g_fk.last : 1u;
    } else {
        scl = prev;
        ncl = prev + 1u >= n ? 2u : prev + 1u; // (the next one, when it is free)
        if (fk_used(ncl)) {
            ncl = 0;
            if (g_fk.last >= 2u && g_fk.last < n) {
                scl = g_fk.last;
            }
        }
    }
    if (ncl == 0u) {
        for (ncl = scl;;) {
            ncl++;
            if (ncl >= n) {
                ncl = 2u;
                if (ncl > scl) {
                    return 0;
                }
            }
            if (!fk_used(ncl)) {
                break;
            }
            if (ncl == scl) {
                return 0;
            }
        }
    }
    fk_mark(ncl, true);
    g_fk.last = ncl;
    return ncl;
}

// The chain's clusters freed (remove_chain), its FAT entries through the window when `fat`.
static void fk_free(FkChain *c, bool fat) {
    for (uint32_t r = 0; r < c->runs; r++) {
        for (uint32_t k = 0; k < c->count[r]; k++) {
            if (fat) {
                fk_fat_entry(c->first[r] + k);
            }
            fk_mark(c->first[r] + k, false);
        }
    }
    memset(c, 0, sizeof *c);
}

// The file's clusters made `want` (added as FatFs takes them, or the last freed); `fat`: their FAT entries
// through the window.
static void fk_clusters(FkFile *f, uint32_t want, bool fat) {
    while (f->c.clusters < want) {
        uint32_t prev = fk_last(&f->c);
        uint32_t c = fk_take(prev);
        if (c == 0u) {
            g_fk.faults.full++;
            return; // (FatFs clips: the card is full)
        }
        if (fat) {
            if (prev != 0u) {
                fk_fat_entry(prev); // (the link to it)
            }
            fk_fat_entry(c);
        }
        fk_append(&f->c, c);
    }
    while (f->c.clusters > want) {
        uint32_t last = fk_last(&f->c);
        fk_fat_entry(last);
        fk_mark(last, false);
        if (--f->c.count[f->c.runs - 1u] == 0u) {
            f->c.runs--;
        }
        f->c.clusters--;
        if (f->c.clusters > 0u) {
            fk_fat_entry(fk_last(&f->c)); // (its new end)
        }
    }
}

// The sector of byte `pos` along the chain; FK_DATA past its end.
static uint32_t fk_sector_of(const FkChain *c, uint64_t pos) {
    uint32_t cl = fk_at(c, (uint32_t)(pos / WL_FS_FAKE_CLUSTER));
    if (cl == 0u) {
        return FK_DATA; // (past the chain)
    }
    return FK_DATA + (cl - 2u) * FK_CSECT + (uint32_t)(pos % WL_FS_FAKE_CLUSTER / 512u);
}

static uint32_t fk_dir_sector(const char *path) {
    const char *slash = strrchr(path, '/');
    uint32_t h = 2166136261u;
    for (const char *p = path; p < (slash != NULL ? slash : path); p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    return FK_DATA + h % FK_DIRS * FK_CSECT;
}

static FkDisk *fk_disk_find(uint32_t hash) {
    for (uint32_t i = 0; i < FK_DISK; i++) {
        if (g_fk.disk[i].hash == hash) {
            return &g_fk.disk[i];
        }
    }
    return NULL;
}

// The chain that holds `cluster` (an open file's, a closed file's) and its index there; NULL: it is free, or
// taken by a file the model forgot.
static const FkChain *fk_owner(uint32_t cluster, uint32_t *index) {
    for (uint32_t i = 0; i < WL_FS_MAX_FILES; i++) {
        uint32_t k = fk_index(&g_fk.file[i].c, cluster);
        if (k != UINT32_MAX) {
            *index = k;
            return &g_fk.file[i].c;
        }
    }
    for (uint32_t i = 0; i < FK_DISK; i++) {
        uint32_t k = g_fk.disk[i].hash != 0u ? fk_index(&g_fk.disk[i].c, cluster) : UINT32_MAX;
        if (k != UINT32_MAX) {
            *index = k;
            return &g_fk.disk[i].c;
        }
    }
    return NULL;
}

// f_open for writing: a new file's folder entry made (the window on its sector), the clusters the path held
// freed (FatFs then takes clusters again from the first of them: ff.c f_open sets last_clst to it less one); an
// old file's clusters as the model kept them (else taken past the others', unwritten).
static void fake_open(const WlPlatformFile *file, bool truncate, uint64_t size) {
    fk_lock();
    FkFile *f = fk_file(file);
    memset(f, 0, sizeof *f);
    f->dir = fk_dir_sector(file->path);
    FkDisk *d = fk_disk_find(fs_path_hash(file->path));
    uint32_t have = (uint32_t)((size + WL_FS_FAKE_CLUSTER - 1u) / WL_FS_FAKE_CLUSTER);
    if (d != NULL) {
        if (truncate) {
            uint32_t first = d->c.clusters > 0u ? d->c.first[0] : 0u;
            fk_free(&d->c, true);
            if (first != 0u) {
                g_fk.last = first - 1u; // (f_open's FA_CREATE_ALWAYS: "Reuse the cluster hole")
            }
        } else {
            f->c = d->c;
        }
        d->hash = 0;
    }
    if (!truncate && f->c.clusters < have) {
        fk_clusters(f, have, false);
    }
    if (truncate) {
        fk_window(f->dir, true);
        g_fk.win_dirty = true;
    }
    fk_unlock();
}

// f_close of a writer: its clusters kept on the card by its path (a full table forgets them: still taken).
static void fake_close(const WlPlatformFile *file) {
    fk_lock();
    FkFile *f = fk_file(file);
    uint32_t hash = fs_path_hash(file->path);
    FkDisk *d = fk_disk_find(hash);
    if (d != NULL) {
        fk_free(&d->c, false); // (another handle's: this one's open truncated it or took them)
    } else {
        d = fk_disk_find(0u);
    }
    if (d != NULL) {
        d->hash = hash;
        d->c = f->c;
    }
    memset(f, 0, sizeof *f);
    fk_unlock();
}

// f_unlink: the file's clusters freed.
static void fake_remove(const char *path) {
    fk_lock();
    FkDisk *d = fk_disk_find(fs_path_hash(path));
    if (d != NULL) {
        fk_free(&d->c, true);
        d->hash = 0;
    }
    fk_unlock();
}

// f_rename: the target's clusters freed (FAT renames over no file: fs_posix.inc removes it first), the source's
// kept under the new path.
static void fake_rename(const char *from, const char *to) {
    fk_lock();
    uint32_t hf = fs_path_hash(from), ht = fs_path_hash(to);
    FkDisk *t = hf != ht ? fk_disk_find(ht) : NULL;
    if (t != NULL) {
        fk_free(&t->c, true);
        t->hash = 0;
    }
    FkDisk *d = fk_disk_find(hf);
    if (d != NULL) {
        d->hash = ht;
    }
    fk_unlock();
}

// f_write of [pos, pos + n) from `src`: clusters added as it reaches them, whole sectors a
// disk_write a cluster, part sectors through the window.
static void fake_libfat(const WlPlatformFile *file, uint64_t pos, uint64_t n, const void *src) {
    fk_lock();
    FkFile *f = fk_file(file);
    const uint8_t *p = src;
    while (n > 0u) {
        uint32_t need = (uint32_t)(pos / WL_FS_FAKE_CLUSTER) + 1u;
        if (f->c.clusters < need) {
            fk_clusters(f, need, true);
        }
        uint64_t end = (pos / WL_FS_FAKE_CLUSTER + 1u) * WL_FS_FAKE_CLUSTER;
        uint64_t piece = n < end - pos ? n : end - pos;
        if (pos % 512u != 0u || piece < 512u) {
            uint64_t s_end = (pos / 512u + 1u) * 512u;
            uint64_t k = piece < s_end - pos ? piece : s_end - pos;
            fk_window(fk_sector_of(&f->c, pos), (pos % 512u != 0u) || k < 512u);
            g_fk.win_dirty = true;
            pos += k;
            n -= k;
            p += k;
            continue;
        }
        uint32_t whole = (uint32_t)(piece / 512u);
        uint32_t s = fk_sector_of(&f->c, pos);
        if (g_fk.win >= s && g_fk.win < s + whole) {
            g_fk.win_dirty = false; // (FatFs takes the window's copy from the caller's bytes)
        }
        fk_disc(true, s, whole, ((uintptr_t)p & 31u) == 0u);
        pos += whole * 512u;
        n -= whole * 512u;
        p += whole * 512u;
    }
    fk_unlock();
}

// f_lseek past the end (clusters added) or f_truncate (freed): the file's length on the card made
// `to`.
static void fake_resize(const WlPlatformFile *file, uint64_t from, uint64_t to) {
    (void)from;
    fk_lock();
    fk_clusters(fk_file(file), (uint32_t)((to + WL_FS_FAKE_CLUSTER - 1u) / WL_FS_FAKE_CLUSTER), true);
    fk_unlock();
}

// f_sync (and f_close's): the window, the directory entry, FSInfo after a FAT change, libdvm's
// cache flushed.
static void fake_sync(const WlPlatformFile *file) {
    fk_lock();
    FkFile *f = fk_file(file);
    fk_window(f->dir != 0u ? f->dir : fk_dir_sector(file->path), true);
    g_fk.win_dirty = true;
    fk_window(UINT32_MAX, false);
    if (g_fk.fsi_dirty) {
        g_fk.win = FK_FSINFO; // (sync_fs writes FSInfo from the window, unread)
        fk_disc(true, FK_FSINFO, 1u, true);
        g_fk.fsi_dirty = false;
    }
    for (uint32_t i = 0; i < g_fk.pages; i++) {
        fk_page_flush(&g_fk.page[i]);
    }
    g_fk.syncs++;
    fk_unlock();
}

// The Wii's map of a file made again (fs_wii.c fs_fast_map: wl_fat_map_make through the cache): from its first
// cluster when `fresh`, when it had none, when it begins elsewhere or when the file is shorter than it; else kept
// and extended from its last cluster along the FAT as it is now. The chain's FAT sectors read; an end or a free
// cluster inside the file fails it (WL_ERR_FORMAT: false, libfat writes the handle from then on). `check` (its
// first map, a write-only file): a sector written through libfat, a sync, the sector read straight from the card.
static bool fake_map(const WlPlatformFile *file, bool check, bool fresh) {
    fk_lock();
    FkFile *f = fk_file(file);
    uint32_t need = f->c.clusters;
    if (fresh || f->map.clusters > need || (f->map.clusters > 0u && f->map.first[0] != f->c.first[0])) {
        memset(&f->map, 0, sizeof f->map);
    }
    const FkChain *along = &f->c; // (the chain the FAT leads along from the map's end)
    uint32_t at = 0;
    if (f->map.clusters > 0u && f->map.clusters < need) {
        along = fk_owner(fk_last(&f->map), &at);
        at++;
    }
    uint32_t last = UINT32_MAX;
    while (along != NULL && f->map.clusters < need) {
        uint32_t c = fk_at(along, at++);
        if (c == 0u) {
            along = NULL;
            break;
        }
        uint32_t s = FK_FAT + c * 4u / 512u;
        if (s != last) {
            fk_disc(false, s, 1u, true);
            last = s;
        }
        fk_append(&f->map, c);
    }
    if (along == NULL) {
        memset(&f->map, 0, sizeof f->map);
        f->off = true;
        g_fk.faults.unmapped++;
        fk_unlock();
        return false;
    }
    fk_unlock();
    if (check && f->c.clusters > 0u) {
        fake_libfat(file, (uint64_t)(f->c.clusters - 1u) * WL_FS_FAKE_CLUSTER, 512u, NULL);
        fake_sync(file);
        fk_lock();
        fk_cmd(0, 1u);
        fk_unlock();
    }
    return true;
}

// A write straight to the card along the file's map (fs_wii.c sd_dvm_write: libdvm's cache disc),
// commands of at most WL_FS_WRITE_MAX_SECTORS; its sectors the map sends elsewhere than the file's
// clusters counted.
static uint32_t fake_straight(const WlPlatformFile *file, uint64_t offset, uint32_t bytes,
                              bool aligned) {
    fk_lock();
    FkFile *f = fk_file(file);
    uint32_t commands = 0;
    while (bytes > 0u) {
        uint32_t s = fk_sector_of(&f->map, offset);
        uint32_t room = (uint32_t)(WL_FS_FAKE_CLUSTER - offset % WL_FS_FAKE_CLUSTER);
        uint32_t n = room; // (the run's contiguous clusters)
        while (n < bytes && fk_sector_of(&f->map, offset + n) == s + n / 512u) {
            n += WL_FS_FAKE_CLUSTER;
        }
        n = n < bytes ? n : bytes;
        n = n < WL_FS_WRITE_MAX_SECTORS * 512u ? n : WL_FS_WRITE_MAX_SECTORS * 512u;
        for (uint32_t k = 0; k < n;) {
            uint32_t piece = (uint32_t)(WL_FS_FAKE_CLUSTER - (offset + k) % WL_FS_FAKE_CLUSTER);
            piece = piece < n - k ? piece : n - k;
            uint32_t to = fk_at(&f->map, (uint32_t)((offset + k) / WL_FS_FAKE_CLUSTER));
            uint32_t mine = fk_at(&f->c, (uint32_t)((offset + k) / WL_FS_FAKE_CLUSTER));
            if (to == 0u) {
                g_fk.faults.past_map += piece / 512u;
            } else if (to != mine) {
                uint32_t index = 0;
                g_fk.faults.misdirected += piece / 512u;
                if (fk_owner(to, &index) != NULL) {
                    g_fk.faults.into_files += piece / 512u;
                }
            }
            k += piece;
        }
        fk_disc(true, s, n / 512u, aligned);
        commands++;
        offset += n;
        bytes -= n;
    }
    fk_unlock();
    return commands;
}

// (xi, 2026-11-23) A read-only fixed handle (fs.h, "A fixed-size file, read only"): its clusters are those the model
// kept for its path (a file written and closed), or, for a file the model never saw written, one run. The open maps
// them along the FAT (its sectors through libdvm's cache, as fake_map) and, when `check`, reads a sector of the last
// cluster through libfat and then straight from the card (fs_wii.c fs_fast_map's check).
static void fake_read(const WlPlatformFile *file, uint64_t offset, uint32_t bytes);

static void fake_fixed_read_map(const WlPlatformFile *file, bool check) {
    uint32_t clusters = (uint32_t)((file->size + WL_FS_FAKE_CLUSTER - 1u) / WL_FS_FAKE_CLUSTER);
    fk_lock();
    const FkDisk *d = fk_disk_find(fs_path_hash(file->path));
    uint32_t last = UINT32_MAX;
    for (uint32_t i = 0; d != NULL && i < clusters; i++) {
        uint32_t c = fk_at(&d->c, i);
        if (c == 0u) {
            break;
        }
        uint32_t s = FK_FAT + c * 4u / 512u;
        if (s != last) {
            fk_disc(false, s, 1u, true);
            last = s;
        }
    }
    fk_unlock();
    if (check && clusters > 0u) {
        fake_read(file, (uint64_t)(clusters - 1u) * WL_FS_FAKE_CLUSTER, 512u);
        fk_lock();
        fk_cmd(0, 1u);
        fk_unlock();
    }
}

// ... and its read as fs_wii.c's makes it (fat_map.c wl_fat_read with wl_platform_fs_fixed_read_max_set's cap): a part sector at
// either end one command of a sector, whole sectors a command a run of contiguous clusters; into a buffer not aligned
// to 32 bytes, whole sectors read a little above leave room for the shift (fewer sectors a command, and one whole
// sector with no room through the bounce). Returns the commands.
static uint32_t fake_fixed_read(const WlPlatformFile *file, uint64_t offset, uint32_t bytes, uintptr_t dst) {
    fk_lock();
    const FkDisk *d = fk_disk_find(fs_path_hash(file->path));
    const FkChain *c = d != NULL && d->c.clusters > 0u ? &d->c : NULL;
    uint32_t commands = 0;
    while (bytes > 0u) {
        uint32_t in = (uint32_t)(offset % 512u), n;
        if (in != 0u || bytes < 512u) {
            n = 512u - in < bytes ? 512u - in : bytes;
            fk_cmd(0, 1u);
        } else {
            n = bytes / 512u * 512u;
            uint32_t s = c != NULL ? fk_sector_of(c, offset) : FK_DATA + (uint32_t)(offset / 512u);
            uint32_t room = (uint32_t)(WL_FS_FAKE_CLUSTER - offset % WL_FS_FAKE_CLUSTER);
            while (c != NULL && room < n && fk_sector_of(c, offset + room) == s + room / 512u) {
                room += WL_FS_FAKE_CLUSTER;
            }
            n = c != NULL && room < n ? room : n;
            uint32_t most = atomic_load(&g_fxr_read_max) * 512u; // (fs.h wl_platform_fs_fixed_read_max_set)
            n = n < most ? n : most;
            uint32_t shift = (uint32_t)((32u - (dst & 31u)) & 31u);
            if (shift != 0u) {
                uint32_t fit = (bytes - shift) / 512u * 512u;
                n = n < fit ? n : fit;
                n = n > 0u ? n : 512u; // (one sector through the bounce)
            }
            fk_cmd(0, n / 512u);
        }
        commands++;
        offset += n;
        bytes -= n;
        dst += n;
    }
    fk_unlock();
    return commands;
}

// (xi, 2026-11-23) A fixed-size handle's transfer (fs_wii.c fs_fixed_io: fs.h, "A fixed-size file"): whole sectors
// along the file's map, a command each run of contiguous clusters (at most WL_FS_WRITE_MAX_SECTORS written,
// WL_FS_READ_MAX_SECTORS_TOP read), straight to the card: libdvm's pages over them take a write's bytes and give a
// read theirs (dvm_cache_wii.c wl_dvm_cache_wii_through), so none is loaded, written back or moved. A write's
// sectors sent elsewhere than the file's own clusters are counted as fake_straight counts them. Returns the commands.
static uint32_t fake_fixed(const WlPlatformFile *file, bool write, uint64_t offset, uint32_t bytes) {
    fk_lock();
    FkFile *f = fk_file(file);
    uint32_t commands = 0, most = write ? WL_FS_WRITE_MAX_SECTORS : WL_FS_READ_MAX_SECTORS_TOP;
    while (bytes > 0u) {
        uint32_t s = fk_sector_of(&f->map, offset);
        uint32_t n = (uint32_t)(WL_FS_FAKE_CLUSTER - offset % WL_FS_FAKE_CLUSTER);
        while (n < bytes && fk_sector_of(&f->map, offset + n) == s + n / 512u) {
            n += WL_FS_FAKE_CLUSTER;
        }
        n = n < bytes ? n : bytes;
        n = n < most * 512u ? n : most * 512u;
        for (uint32_t k = 0; write && k < n;) {
            uint32_t piece = (uint32_t)(WL_FS_FAKE_CLUSTER - (offset + k) % WL_FS_FAKE_CLUSTER);
            piece = piece < n - k ? piece : n - k;
            uint32_t to = fk_at(&f->map, (uint32_t)((offset + k) / WL_FS_FAKE_CLUSTER));
            uint32_t mine = fk_at(&f->c, (uint32_t)((offset + k) / WL_FS_FAKE_CLUSTER));
            if (to == 0u) {
                g_fk.faults.past_map += piece / 512u;
            } else if (to != mine) {
                uint32_t index = 0;
                g_fk.faults.misdirected += piece / 512u;
                if (fk_owner(to, &index) != NULL) {
                    g_fk.faults.into_files += piece / 512u;
                }
            }
            k += piece;
        }
        fk_cmd(write ? 1 : 0, n / 512u);
        commands++;
        offset += n;
        bytes -= n;
    }
    fk_unlock();
    return commands;
}

// A read the Wii makes straight from the card (fs_wii.c fs_fast_read: wl_fat_read along the file's map, into a
// buffer at the offset's alignment): a part sector at either end a command of one sector (the bounce), the whole
// sectors between in commands of at most wl_platform_fs_read_max sectors, cut where the clusters are not
// contiguous: a writer's chain as the model has it; a file opened only to read is one run (card 42's cache slots
// were: 8538 clusters in 1). A read below FK_READ_MIN bytes of a file of at most FK_READ_SMALL bytes stays
// libfat's: through libdvm's cache.
#define FK_READ_MIN 4096u        // fs_wii.c FAST_MIN
#define FK_READ_SMALL (1u << 20) // fs_wii.c FAST_SMALL_FILE
static void fake_read(const WlPlatformFile *file, uint64_t offset, uint32_t bytes) {
    if (bytes == 0u) {
        return;
    }
    fk_lock();
    FkFile *f = fk_file(file);
    const FkChain *c = file->writer && f->c.clusters > 0u ? &f->c : NULL;
    if (bytes < FK_READ_MIN && file->size <= FK_READ_SMALL) {
        uint32_t s = c != NULL ? fk_sector_of(c, offset) : FK_DATA + (uint32_t)(offset / 512u);
        uint32_t e = (uint32_t)((offset % 512u + bytes + 511u) / 512u);
        fk_disc(false, s, e, false);
        fk_unlock();
        return;
    }
    while (bytes > 0u) {
        uint32_t in = (uint32_t)(offset % 512u), n;
        if (in != 0u || bytes < 512u) {
            n = 512u - in < bytes ? 512u - in : bytes;
            fk_cmd(0, 1u);
        } else {
            n = bytes / 512u * 512u;
            if (c != NULL) {
                // to the end of the run of contiguous clusters
                uint32_t s = fk_sector_of(c, offset);
                uint32_t room = (uint32_t)(WL_FS_FAKE_CLUSTER - offset % WL_FS_FAKE_CLUSTER);
                while (room < n && fk_sector_of(c, offset + room) == s + room / 512u) {
                    room += WL_FS_FAKE_CLUSTER;
                }
                n = room < n ? room : n;
            }
            uint32_t most = atomic_load(&g_fs_read_max) * 512u;
            n = n < most ? n : most;
            fk_cmd(0, n / 512u);
        }
        offset += n;
        bytes -= n;
    }
    fk_unlock();
}

// A path looked up (fs.h, "libfat's transfers by call"): FatFs reads each folder on it from the root (ff.c
// follow_path), each folder's first cluster one of libdvm's pages. The model keeps the folders' pages apart from
// the files' (a cache of g_fk.pages pages of their own, LRU), so the commands stay the files'; a folder's page it
// does not hold is a load given to the call (fs_call_transfer), not to the commands. `itself`: the path's last
// component is a folder read too (a listing).
static void fake_walk(const char *path, bool itself) {
    char prefix[WL_FS_PATH_MAX];
    size_t at = 4, end = strlen(path); // (after "sd:/": the root's)
    while (at < end && path[at] == '/') {
        at++;
    }
    if (at >= end && !itself) {
        return; // (the root itself: nothing looked up)
    }
    at = 4;
    fk_lock();
    for (;;) {
        size_t n = at < sizeof prefix ? at : sizeof prefix - 1u;
        memcpy(prefix, path, n);
        prefix[n] = '\0';
        uint32_t h = fs_path_hash(prefix), lru = 0;
        bool held = false;
        g_fk.tick++;
        for (uint32_t i = 0; i < g_fk.pages && !held; i++) {
            if (g_fk.walk[i] == h) {
                g_fk.walk_used[i] = g_fk.tick;
                held = true;
            } else if (g_fk.walk_used[i] < g_fk.walk_used[lru]) {
                lru = i;
            }
        }
        if (!held) {
            g_fk.walk[lru] = h;
            g_fk.walk_used[lru] = g_fk.tick;
            fs_call_transfer(false, FK_PAGE, 0, false);
        }
        // the next folder: the next component, while another follows it (or it is the path's own, `itself`)
        while (at < end && path[at] == '/') {
            at++;
        }
        size_t next = at;
        while (next < end && path[next] != '/') {
            next++;
        }
        size_t after = next;
        while (after < end && path[after] == '/') {
            after++;
        }
        if (next == at || (after >= end && !itself)) {
            break;
        }
        at = next;
    }
    fk_unlock();
}

// libdvm's cache of `pages` pages from now on (wl_platform_fs_sd_pages_set): the pages past them written back
// (their dirty sectors) and let go, the folders' too.
static void fk_pages_set(uint32_t pages) {
    fk_lock();
    for (uint32_t i = pages; i < g_fk.pages; i++) {
        fk_page_flush(&g_fk.page[i]);
        g_fk.page[i] = (FkPage){.page = UINT32_MAX};
        g_fk.walk[i] = g_fk.walk_used[i] = 0;
    }
    // (libdvm's list: the pages kept in their order, then the empty ones, then those past `pages`)
    uint8_t order[FK_PAGES];
    uint32_t k = 0;
    for (uint32_t pass = 0; pass < 3u; pass++) {
        for (uint32_t i = 0; i < FK_PAGES; i++) {
            uint8_t idx = g_fk.order[i];
            uint32_t kind = idx >= pages ? 2u : g_fk.page[idx].page == UINT32_MAX ? 1u : 0u;
            if (kind == pass) {
                order[k++] = idx;
            }
        }
    }
    memcpy(g_fk.order, order, sizeof order);
    g_fk.pages = pages;
    fk_unlock();
}
