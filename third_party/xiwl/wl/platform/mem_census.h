// SPDX-License-Identifier: MIT
// Who holds the host's heap: a census of a program's subsystems, cheap enough to keep on.
//
// The program's heap is malloc's (newlib's on the Wii, over libogc's sbrk; the C library's on the
// host). A subsystem that holds a lasting part of it registers a reporter, a function the census
// calls when it is taken: the bytes it holds now on that heap (and, if it likes, a short note such
// as a count or a high-water mark). Nothing is counted on the allocation paths: the census asks.
// Taking it reads the heap's own figures (wl_platform_heap_info) beside the reporters', and what
// no reporter claims is "other": libraries, small blocks, the allocator's overhead.
//
// The heap's figures need care on the Wii: newlib's mallinfo counts only what it has had from
// sbrk, and it gives memory back to the arena whenever more than 128 KB lies free at its top, so
// its free figure (fordblks) stays small however much the arena still holds. The free memory is
// that plus what is left above sbrk's top (WlPlatformHeapInfo.top): one contiguous piece, the
// largest allocation the heap can still make.
//
// Thread safety: the registry is filled at start-up (before other threads take the census) and
// read by one thread at a time; reporters are called on the thread taking the census.
#pragma once

#include "wl/base/base.h"

// The shape of the free memory inside the arena: newlib's bins walked (the Wii), so that a census
// and a failed allocation can tell a full heap from a fragmented one (card 30: malloc(65544)
// refused 6248 times with 3401 KB free inside). The size classes count free chunks by their bytes
// (headers included): under 1 KB, under 16 KB, under 64 KB, 64 KB and more.
#define WL_HEAP_SHAPE_CLASSES 4u
typedef struct {
    bool known;            // false: the platform cannot walk its allocator (the host)
    bool cut;              // the walk stopped early (a list longer than its limit, or a bad link)
    uint32_t blocks;       // free chunks in the bins (the top chunk not among them)
    size_t bytes;          // their bytes
    size_t largest;        // the largest of them
    size_t top_chunk;      // the free chunk at the arena's end (it grows into `top`, above)
    uint32_t count[WL_HEAP_SHAPE_CLASSES];
    size_t class_bytes[WL_HEAP_SHAPE_CLASSES];
} WlHeapShape;

// The heap's figures, from the platform (wii/mem_wii.c, host/heap_host.c).
typedef struct {
    bool known;         // false: the platform cannot say (all zero)
    size_t arena;       // bytes the allocator has taken from the system
    size_t in_use;      // of those, in live blocks (headers included)
    size_t free_inside; // of those, in free blocks
    // Bytes the allocator can still take from the system, contiguous above its top (the Wii: the
    // arena above sbrk's top). With a cap (the host's wl_platform_heap_cap): what the cap leaves.
    // SIZE_MAX: no limit the program can see (the host without a cap).
    size_t top;
    // The Wii while sbrk is still in MEM1: MEM2's arena, where it goes on when MEM1 is full (a piece
    // of its own: an allocation fits in the larger of `top` and this)
    size_t elsewhere;
    size_t free_total; // free_inside + top + elsewhere (SIZE_MAX when top is)
    // The Wii once sbrk has moved on to MEM2: the rest of MEM1's arena it left behind, which malloc
    // can no longer reach (libogc's sbrk does not go back while MEM2 holds anything). Neither in
    // use nor free: newlib counts it as in use, and in_use has it taken back out.
    size_t stranded;
    // the host's cap (0: none): the limit on what was allocated since it was set, and the requests
    // it refused
    size_t cap, cap_used, cap_peak;
    uint32_t cap_refused;
    size_t cap_largest_refused;
    // The high-water marks since wl_platform_heap_mark (else the program's start), kept as they
    // happen rather than sampled: what a census taken every few seconds misses is in them. No
    // cost but a compare where the allocator already counts: the host's malloc (here) on each
    // allocation, newlib's own sbrk high-water on the Wii (it keeps one; the mark resets it).
    bool peak_known;
    // The most the heap grew past what it held at the mark. The host: the live blocks' bytes (the
    // cap's exempt blocks left out). The Wii: newlib's arena (sbrk's reach), free blocks inside
    // it included: the most of the memory above the mark's top the heap ever took, which is what
    // a piece kept free for it (boot.c's keep_free_bytes) must hold.
    size_t peak;
    // The least `top` since the mark: peak's other side (SIZE_MAX where top is; the Wii before a mark)
    size_t low_top;
    // The free memory's shape (shape.known false where the platform cannot walk it), and from it
    // the largest piece an allocation can have: the largest free chunk, the top chunk with `top`
    // above it (one piece), or `elsewhere`, headers included (SIZE_MAX when top is; 0 unknown).
    WlHeapShape shape;
    size_t largest;
} WlPlatformHeapInfo;

void wl_platform_heap_info(WlPlatformHeapInfo *out);

// newlib's allocator (mallocr.c, dlmalloc 2.6: what devkitPPC's libc.a has; nano-malloc is not
// this) keeps its free chunks, coalesced on every free, in NAV (128) doubly linked bins whose
// heads are pairs in `av` (newlib's __malloc_av_, 2 * 128 + 2 pointers): bin i's head is the
// chunk at &av[2i] (its fd is av[2i + 2], its bk av[2i + 3]), and av[2] (bin 0's fd) is the top
// chunk, or &av[0] while there is none. A chunk is {prev_size, size, fd, bk} in size_t-sized
// words, the size's two low bits flags. Walks the bins (the caller holds malloc's lock), every
// chunk checked to lie in one of the `nranges` ranges {lo, hi} with its size; at most
// `max_chunks` chunks (past that, or at a bad link, the walk stops and `cut` is set). These are
// the allocator's own words in memory, not data read from outside: read in place.
#define WL_NEWLIB_NAV 128u
void wl_heap_shape_newlib(void *const *av, const uintptr_t (*ranges)[2], uint32_t nranges, uint32_t max_chunks,
                          WlHeapShape *out);
// Sets h->largest from h's figures (shape, top, elsewhere); the platforms' wl_platform_heap_info
// calls it last.
void wl_heap_info_finish(WlPlatformHeapInfo *h);
// The share of the free memory (free_total) outside the largest piece, in percent (0: one piece);
// 0 when the shape is not known.
uint32_t wl_heap_info_fragmented_pct(const WlPlatformHeapInfo *h);
// The free memory's line: "free: F KB, largest L KB (P% fragmented); N blocks: n <1K b KB, ...", or
// "free: not walked on this platform".
void wl_mem_census_free_text(const WlPlatformHeapInfo *h, char *buf, size_t size);
// Why `bytes` could not be had, from the heap as it is now: "fragmented: F KB free, largest L KB"
// (as much free as was asked, but no piece that large), "full: F KB free, largest L KB", or "full
// (its free memory not walked here)" where the platform cannot walk its heap.
void wl_heap_fail_text(size_t bytes, char *buf, size_t size);
// The same from figures already taken.
void wl_heap_fail_text_of(const WlPlatformHeapInfo *h, size_t bytes, char *buf, size_t size);
// Starts the high-water marks (peak, low_top) again from the heap as it is now: after a program
// has taken its large blocks for good (xboxrt's boot: the guest's frames, the textures' arena), so
// that the marks measure what comes after. One thread, with no other allocating meanwhile.
void wl_platform_heap_mark(void);

// Host only (a no-op returning WL_ERR_UNSUPPORTED elsewhere): from now on, malloc and its relatives
// refuse a request (NULL, errno ENOMEM) that would take the bytes allocated since this call (less
// those freed) beyond `bytes`; 0 lifts the cap. To imitate the Wii's heap on the host, for a test
// of what runs out first. Only the byte count is imitated, not newlib's fragmentation. On a host
// whose C library cannot be interposed (not glibc) it is WL_ERR_UNSUPPORTED.
WlResult wl_platform_heap_cap(size_t bytes);
// Host only (nothing elsewhere): while on (it nests, per thread), the blocks the calling thread
// allocates are not counted against the cap, nor is their free, wherever it happens: for the
// host's own stand-ins that the Wii has not (the software GX behind the host's GX stubs, the
// recorders), so that the cap imitates what the Wii's heap holds.
void wl_platform_heap_exempt(bool on);

// Host only (WL_ERR_UNSUPPORTED elsewhere, and where wl_platform_heap_cap is): the cap grows by
// `bytes`, its counts kept (memory a reclaimer gave the heap back, below, as the Wii's would).
WlResult wl_platform_heap_cap_add(size_t bytes);

// Host only (glibc, not a static link; WL_ERR_UNSUPPORTED elsewhere): who holds the heap from now
// on, by call site (heap_sites.h: the two callers above malloc, as offsets into the program for
// addr2line), in the caller's `storage`; blocks under `min_tracked` bytes counted by size only.
// The report (wl_platform_heap_log_sites) gives the sites holding the most now and at the peak.
WlResult wl_platform_heap_track_sites(void *storage, size_t bytes, uint32_t sites, size_t min_tracked);
void wl_platform_heap_log_sites(size_t count);
// The same on the Wii with the wrap linked in (heap_wrap_wii.c: the callers as addresses, for addr2line on
// the ELF); WL_ERR_UNSUPPORTED without it. And the short text of it for a status line (heap_sites.h,
// wl_heap_sites_text; "" when not tracking): the census's "census sites:" lines (wl_mem_census_log).
size_t wl_platform_heap_sites_text(bool at_peak, size_t count, char *buf, size_t size);

// ---- giving memory back on demand ------------------------------------------------------------
// A program that keeps memory of the heap's for itself while it is idle (xboxrt's guest frames
// lent by the heap) registers a reclaimer: when an allocation would fail (newlib's heap has no
// room on the Wii; the host's cap would be passed), the allocator calls it with the bytes wanted,
// and tries again while it gives something. It frees what it can (whole blocks or a block's tail)
// and returns the bytes it gave back, 0 when it has nothing more or cannot now. One call at a time:
// a failure while one runs (its own allocations, another thread's) is not reclaimed for.
// The allocators that call it: the host's (glibc, not a static link: heap_host.c) and the Wii's with
// the wrap linked in (wl_platform_heap_overflow in CMake: heap_wrap_wii.c).
typedef size_t (*WlHeapReclaimFn)(void *user, size_t want);
// NULL removes it. Returns whether this program's allocator calls it.
bool wl_platform_heap_set_reclaim(WlHeapReclaimFn fn, void *user);
// Whether this program's allocator calls a reclaimer (the platform's answer).
bool wl_platform_heap_reclaims(void);
// For the allocators: the reclaimer's answer for `want` bytes, 0 without one or while it runs.
size_t wl_platform_heap_reclaim(size_t want);
typedef struct {
    uint32_t calls;    // times an allocation asked
    uint32_t gave;     // of those, times it gave something
    uint32_t busy;     // asked while it ran (not called)
    size_t bytes;      // given back in all
    size_t largest_want;
} WlHeapReclaimStats;
void wl_platform_heap_reclaim_stats(WlHeapReclaimStats *out);

// ---- the heap's floor ------------------------------------------------------------------------
// A reclaimer asked only when an allocation fails gives too late, and only where it can: card 32
// (2026-10-27) fell to 358 KB free, its largest piece 148 KB, while xboxrt's loan still lent 3.3 MB,
// and the card's 256 KB buffer, asked on the log's writer (which holds no guest lock), failed four
// times. A floor has the reclaimer give ahead: the program calls wl_platform_heap_floor_check, a few
// times a second, where its reclaimer can give (xboxrt: a vertical blank's hook, the guest lock
// held), and while the heap's free memory is under `free_bytes`, or its largest piece under
// `largest` (where the platform walks its heap: the Wii), the reclaimer is asked for the difference.
// What a check costs: the heap's figures (wl_platform_heap_info: the Wii walks newlib's bins, tens
// of free chunks). 0, 0: no floor (the default; a check is then a load and a return).
#define WL_HEAP_FLOOR_FREE ((size_t)1024u << 10)
#define WL_HEAP_FLOOR_LARGEST ((size_t)256u << 10)
void wl_platform_heap_set_floor(size_t free_bytes, size_t largest);
// What the floor wants of the reclaimer for figures `h`: the free memory short of `free_bytes`,
// or `largest` itself while the largest piece is under it (a piece given back is contiguous), the
// larger of the two; 0 above the floor, without one, or for figures not known.
size_t wl_heap_floor_want(const WlPlatformHeapInfo *h, size_t free_bytes, size_t largest);
// One look (the floor's thread: one at a time): the heap's figures taken, and the reclaimer asked
// for what the floor wants. Returns the bytes it gave.
size_t wl_platform_heap_floor_check(void);
// The same for figures already taken (a test's model of a heap).
size_t wl_heap_floor_check_of(const WlPlatformHeapInfo *h);
typedef struct {
    size_t free_bytes, largest; // the floor (0, 0: none)
    uint32_t checks;            // looks
    uint32_t under;             // of those, under the floor
    uint32_t gives;             // of those, the reclaimer gave something
    uint32_t dry;               // of those, it gave nothing (nothing left to give, or not now)
    size_t given;               // bytes given back for the floor
    // the least free memory and the least largest piece a look saw (SIZE_MAX: no look yet): the
    // low points a census every 10 s misses, before the look gave back
    size_t least_free, least_largest;
} WlHeapFloorStats;
void wl_platform_heap_floor_stats(WlHeapFloorStats *out);
// The floor's line ("floor: ..."), for the census; "" without a floor.
void wl_heap_floor_text(char *buf, size_t size);

// ---- the floor's margin, the allocator's spare memory, the nudges (since 2026-10-27, card 33) --
// Card 33's floor fell under 1 MB at ten looks: at boot (two allocations failed before the first
// look, then its least, 170 KB free), at the first draws, and at each capture, automatic set and
// screenshot (their streams' chunks, the flight recorder's and the texture trace's copies: 200-750 KB
// taken between two looks), each time given back to the floor alone, mostly 256 KB at a time (13
// pieces in all; the heap carves a piece given back from its low end, which is the end next to the
// piece given after it, so the pieces stay apart: 59% fragmented at the end). And its looks counted
// as taken the overflow's kept large blocks (heap_overflow.h, WlOverflowKeep: up to 985 KB), which any
// request the heap refuses gets back first. So:
// - the looks keep a margin over the floor (the reserve for those dips: card 33's largest past boot
//   was at most 737 KB): under `free_bytes` + `margin` they ask for the difference, in fewer, larger
//   pieces; "under" and "dry" still count the floor itself;
// - the allocator's spare memory (a WlHeapSpareFn: the Wii's kept blocks) counts as free, its
//   largest block as a piece;
// - an allocation of WL_HEAP_FLOOR_NUDGE bytes or more (the allocator's call) nudges the floor: the
//   program's next chance to look (xboxrt: the next vertical blank, not the WL_XB_FLOOR_EVERY-th)
//   takes it.
// 0 and NULL (the defaults): the floor as card 33 had it.
#define WL_HEAP_FLOOR_MARGIN ((size_t)768u << 10)
#define WL_HEAP_FLOOR_NUDGE ((size_t)64u << 10)
void wl_platform_heap_set_floor_margin(size_t bytes);
// What a look asks of the reclaimer: wl_heap_floor_want with the floor raised by `margin`.
size_t wl_heap_floor_want_margin(const WlPlatformHeapInfo *h, size_t free_bytes, size_t largest, size_t margin);
// `bytes` held for later that a refused request gets back first, the largest block of them.
typedef void (*WlHeapSpareFn)(size_t *bytes, size_t *largest);
// The allocator's spare memory (heap_wrap_wii.c registers its kept blocks'), and whether the
// floor's looks count it (on unless set off: "floorold").
void wl_platform_heap_set_spare(WlHeapSpareFn fn);
void wl_platform_heap_floor_spare_counted(bool on);
// The figures a look judges: `h` with the spare memory added to its free memory and its pieces.
void wl_heap_floor_figures(WlPlatformHeapInfo *h);
// A large allocation's nudge (any thread: an atomic store), and the floor's program taking it
// (true once per nudge, cleared).
void wl_platform_heap_floor_nudge(void);
bool wl_platform_heap_floor_take_nudge(void);
// Since the last census's floor lines: its looks, the least free memory a look saw (as
// WlPlatformHeapInfo counts it, and with the spare memory), how many were under the floor.
typedef struct {
    size_t margin;
    bool spare_counted;
    size_t spare_bytes; // at the last look
    uint32_t nudges;    // nudges taken in all
    uint32_t checks, under;
    size_t least_free, least_counted; // (SIZE_MAX: no look in the window)
} WlHeapFloorWindow;
void wl_platform_heap_floor_window(WlHeapFloorWindow *out);
// The floor's second line ("floor window: ..."), and the window begun again (either way); "" without
// a floor or with neither a margin nor spare memory counted (card 33's floor: its one line alone).
void wl_heap_floor_window_text(char *buf, size_t size);

// ---- the registry ---------------------------------------------------------------------------

#define WL_MEM_CENSUS_MAX 24u
#define WL_MEM_CENSUS_NOTE 48u

typedef struct {
    size_t bytes;                 // held on the heap now
    char note[WL_MEM_CENSUS_NOTE]; // optional ("" for none): counts, high-water marks
} WlMemCensusReport;

// Fills `out` (zeroed before the call).
typedef void (*WlMemCensusFn)(void *user, WlMemCensusReport *out);

// Registers a reporter under `name` (a static string, short: it is printed in a list). A name
// already there is replaced (a subsystem that starts again). WL_ERR_LIMIT past WL_MEM_CENSUS_MAX.
WlResult wl_mem_census_add(const char *name, WlMemCensusFn fn, void *user);
// Removes the reporter of that name (nothing if there is none).
void wl_mem_census_remove(const char *name);

typedef struct {
    const char *name;
    WlMemCensusReport report;
} WlMemCensusRow;

typedef struct {
    WlPlatformHeapInfo heap;
    WlMemCensusRow rows[WL_MEM_CENSUS_MAX];
    uint32_t count;
    size_t claimed; // the rows' bytes
    size_t other;   // heap.in_use - claimed (0 when the reporters claim more, or the heap is unknown)
} WlMemCensus;

void wl_mem_census_take(WlMemCensus *out);

// The census through the log (INFO, `tag`): the heap's line, then the reporters (largest first)
// over as many lines as they need, each under 200 characters (Dolphin cuts a report at about 250).
// `heap_only`: the heap's line alone.
void wl_mem_census_log(const char *tag, bool heap_only);
// The heap's line into `buf` ("heap: ..."), for a status line of the caller's.
void wl_mem_census_heap_text(const WlPlatformHeapInfo *heap, char *buf, size_t size);
