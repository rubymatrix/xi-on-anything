// SPDX-License-Identifier: MIT
// Who holds the host's heap (mem_census.h).
#include "wl/platform/mem_census.h"

#include <stdio.h>
#include <string.h>

static struct {
    const char *name;
    WlMemCensusFn fn;
    void *user;
} g_reporters[WL_MEM_CENSUS_MAX];
static uint32_t g_count;

WlResult wl_mem_census_add(const char *name, WlMemCensusFn fn, void *user) {
    if (name == NULL || fn == NULL) {
        return WL_ERR_ARG;
    }
    uint32_t i = 0;
    while (i < g_count && strcmp(g_reporters[i].name, name) != 0) {
        i++;
    }
    if (i == g_count) {
        if (g_count == WL_MEM_CENSUS_MAX) {
            return WL_ERR_LIMIT;
        }
        g_count++;
    }
    g_reporters[i].name = name;
    g_reporters[i].fn = fn;
    g_reporters[i].user = user;
    return WL_OK;
}

void wl_mem_census_remove(const char *name) {
    for (uint32_t i = 0; name != NULL && i < g_count; i++) {
        if (strcmp(g_reporters[i].name, name) == 0) {
            memmove(&g_reporters[i], &g_reporters[i + 1], (g_count - i - 1u) * sizeof g_reporters[0]);
            g_count--;
            return;
        }
    }
}

void wl_mem_census_take(WlMemCensus *out) {
    memset(out, 0, sizeof *out);
    wl_platform_heap_info(&out->heap);
    for (uint32_t i = 0; i < g_count; i++) {
        WlMemCensusRow *row = &out->rows[out->count++];
        row->name = g_reporters[i].name;
        g_reporters[i].fn(g_reporters[i].user, &row->report);
        row->report.note[WL_MEM_CENSUS_NOTE - 1u] = '\0';
        out->claimed += row->report.bytes;
    }
    // largest first (a handful of rows: insertion sort)
    for (uint32_t i = 1; i < out->count; i++) {
        WlMemCensusRow r = out->rows[i];
        uint32_t j = i;
        while (j > 0 && out->rows[j - 1].report.bytes < r.report.bytes) {
            out->rows[j] = out->rows[j - 1];
            j--;
        }
        out->rows[j] = r;
    }
    out->other = out->heap.known && out->heap.in_use > out->claimed ? out->heap.in_use - out->claimed : 0;
}

static unsigned kb(size_t bytes) {
    return (unsigned)((bytes + 512u) >> 10);
}

void wl_mem_census_heap_text(const WlPlatformHeapInfo *h, char *buf, size_t size) {
    if (!h->known) {
        snprintf(buf, size, "heap: not known on this platform");
        return;
    }
    int n;
    if (h->top == SIZE_MAX) {
        n = snprintf(buf, size, "heap: %u KB in use, %u KB free inside (no limit above)", kb(h->in_use),
                     kb(h->free_inside));
    } else {
        n = snprintf(buf, size, "heap: %u KB in use, %u KB free (%u inside, %u above the top", kb(h->in_use),
                     kb(h->free_total), kb(h->free_inside), kb(h->top));
        if (n > 0 && (size_t)n < size) {
            n += snprintf(buf + n, size - (size_t)n, h->elsewhere != 0 ? ", %u in MEM2)" : ")", kb(h->elsewhere));
        }
    }
    if (h->stranded != 0 && n > 0 && (size_t)n < size) {
        n += snprintf(buf + n, size - (size_t)n, "; %u KB of MEM1 out of malloc's reach", kb(h->stranded));
    }
    if (h->cap != 0 && n > 0 && (size_t)n < size) {
        n += snprintf(buf + n, size - (size_t)n, "; cap %u KB: %u used, %u at most, %u refused (largest %u B)",
                      kb(h->cap), kb(h->cap_used), kb(h->cap_peak), (unsigned)h->cap_refused,
                      (unsigned)h->cap_largest_refused);
    }
    // the high-water marks: grown past the mark at most, and the least `top` (kept short: the Wii
    // cuts a log line at 160 characters)
    if (h->peak_known && n > 0 && (size_t)n < size) {
        if (h->low_top == SIZE_MAX) {
            snprintf(buf + n, size - (size_t)n, "; peak +%u KB", kb(h->peak));
        } else {
            snprintf(buf + n, size - (size_t)n, "; peak +%u KB, least top %u KB", kb(h->peak),
                     kb(h->low_top));
        }
    }
}

// ---- the free memory's shape ---------------------------------------------------------------

// newlib's chunk (mallocr.c's struct malloc_chunk; INTERNAL_SIZE_T is size_t)
typedef struct NlChunk {
    size_t prev_size;
    size_t size; // the two low bits: PREV_INUSE, IS_MMAPPED
    struct NlChunk *fd;
    struct NlChunk *bk;
} NlChunk;

#define NL_SIZE_BITS ((size_t)3u)
#define NL_MINSIZE (sizeof(NlChunk))

static bool in_ranges(uintptr_t a, size_t bytes, const uintptr_t (*ranges)[2], uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        if (a >= ranges[i][0] && a < ranges[i][1] && bytes <= ranges[i][1] - a) {
            return true;
        }
    }
    return false;
}

static uint32_t shape_class(size_t bytes) {
    return bytes < 1024u ? 0u : bytes < (16u << 10) ? 1u : bytes < (64u << 10) ? 2u : 3u;
}

void wl_heap_shape_newlib(void *const *av, const uintptr_t (*ranges)[2], uint32_t nranges, uint32_t max_chunks,
                          WlHeapShape *out) {
    memset(out, 0, sizeof *out);
    out->known = true;
    // the top chunk (bin 0's fd; the bin's own head while there is none)
    const NlChunk *top = (const NlChunk *)av[2];
    if (top != NULL && (const void *)top != (const void *)&av[0]) {
        uintptr_t a = (uintptr_t)top;
        if ((a % sizeof(size_t)) != 0u || !in_ranges(a, sizeof *top, ranges, nranges)) {
            out->cut = true;
            return;
        }
        size_t s = top->size & ~NL_SIZE_BITS;
        if (!in_ranges(a, s, ranges, nranges)) {
            out->cut = true;
            return;
        }
        out->top_chunk = s;
    }
    uint32_t left = max_chunks;
    for (uint32_t i = 1; i < WL_NEWLIB_NAV; i++) { // (bin 1: the last split's remainder; 2..: by size)
        const void *head = &av[2u * i];
        const NlChunk *p = (const NlChunk *)av[2u * i + 2u];
        while ((const void *)p != head) {
            uintptr_t a = (uintptr_t)p;
            if (left == 0u || (a % sizeof(size_t)) != 0u || !in_ranges(a, sizeof *p, ranges, nranges)) {
                out->cut = true;
                return;
            }
            left--;
            size_t s = p->size & ~NL_SIZE_BITS;
            if (s < NL_MINSIZE || !in_ranges(a, s, ranges, nranges)) {
                out->cut = true;
                return;
            }
            out->blocks++;
            out->bytes += s;
            if (s > out->largest) {
                out->largest = s;
            }
            uint32_t c = shape_class(s);
            out->count[c]++;
            out->class_bytes[c] += s;
            p = p->fd;
        }
    }
}

void wl_heap_info_finish(WlPlatformHeapInfo *h) {
    h->largest = 0;
    if (!h->known || !h->shape.known) {
        return;
    }
    if (h->top == SIZE_MAX) {
        h->largest = SIZE_MAX;
        return;
    }
    size_t big = h->shape.largest;
    size_t tail = h->shape.top_chunk + h->top; // (the top chunk grows into what sbrk has left)
    big = tail > big ? tail : big;
    h->largest = h->elsewhere > big ? h->elsewhere : big;
}

uint32_t wl_heap_info_fragmented_pct(const WlPlatformHeapInfo *h) {
    if (!h->known || !h->shape.known || h->largest == SIZE_MAX || h->free_total == 0u ||
        h->free_total == SIZE_MAX) {
        return 0;
    }
    size_t big = h->largest < h->free_total ? h->largest : h->free_total;
    return (uint32_t)((uint64_t)(h->free_total - big) * 100u / h->free_total);
}

void wl_mem_census_free_text(const WlPlatformHeapInfo *h, char *buf, size_t size) {
    static const char *const k_class[WL_HEAP_SHAPE_CLASSES] = {"<1K", "<16K", "<64K", "64K+"};
    if (!h->known || !h->shape.known) {
        snprintf(buf, size, "free: not walked on this platform");
        return;
    }
    const WlHeapShape *s = &h->shape;
    int n = snprintf(buf, size, "free: %u KB, largest %u KB (%u%% fragmented); %u blocks:", kb(h->free_total),
                     kb(h->largest), (unsigned)wl_heap_info_fragmented_pct(h), (unsigned)s->blocks);
    for (uint32_t c = 0; c < WL_HEAP_SHAPE_CLASSES && n > 0 && (size_t)n < size; c++) {
        n += snprintf(buf + n, size - (size_t)n, " %u %s %u KB%s", (unsigned)s->count[c], k_class[c],
                      kb(s->class_bytes[c]), c + 1u < WL_HEAP_SHAPE_CLASSES ? "," : "");
    }
    if (n > 0 && (size_t)n < size) {
        n += snprintf(buf + n, size - (size_t)n, "; largest block %u KB, top %u KB%s", kb(s->largest),
                      kb(s->top_chunk), s->cut ? " (walk cut)" : "");
    }
}

void wl_heap_fail_text_of(const WlPlatformHeapInfo *h, size_t bytes, char *buf, size_t size) {
    if (!h->known || !h->shape.known) {
        snprintf(buf, size, "full (its free memory not walked here)");
        return;
    }
    snprintf(buf, size, "%s: %u KB free, largest %u KB", h->free_total >= bytes ? "fragmented" : "full",
             kb(h->free_total), kb(h->largest));
}

void wl_heap_fail_text(size_t bytes, char *buf, size_t size) {
    WlPlatformHeapInfo h;
    wl_platform_heap_info(&h);
    wl_heap_fail_text_of(&h, bytes, buf, size);
}

// (a row's line is cut before the Wii's log does it: log_wii.c keeps 160 characters of a line,
// the level and tag included)
#define LINE 128u

// the floor's line, when there is one (each census: its low points are what a census misses)
static void floor_log(const char *tag, char *line, size_t size) {
    wl_heap_floor_text(line, size);
    if (line[0] != '\0') {
        WL_LOG_I(tag, "census: %s", line);
    }
    wl_heap_floor_window_text(line, size);
    if (line[0] != '\0') {
        WL_LOG_I(tag, "census: %s", line);
    }
}

#define CENSUS_SITES 7u // (a line each under 250 characters)

void wl_mem_census_log(const char *tag, bool heap_only) {
    static WlMemCensus c; // (large for a stack; one thread at a time takes the census)
    char line[LINE + 64];
    if (heap_only) {
        WlPlatformHeapInfo h;
        wl_platform_heap_info(&h);
        wl_mem_census_heap_text(&h, line, sizeof line);
        WL_LOG_I(tag, "census: %s", line);
        if (h.shape.known) {
            wl_mem_census_free_text(&h, line, sizeof line);
            WL_LOG_I(tag, "census: %s", line);
        }
        floor_log(tag, line, sizeof line);
        return;
    }
    wl_mem_census_take(&c);
    wl_mem_census_heap_text(&c.heap, line, sizeof line);
    WL_LOG_I(tag, "census: %s", line);
    if (c.heap.shape.known) {
        wl_mem_census_free_text(&c.heap, line, sizeof line);
        WL_LOG_I(tag, "census: %s", line);
    }
    floor_log(tag, line, sizeof line);
    size_t used = 0;
    line[0] = '\0';
    for (uint32_t i = 0; i <= c.count; i++) {
        char item[32 + WL_MEM_CENSUS_NOTE + 8];
        if (i < c.count) {
            const WlMemCensusRow *r = &c.rows[i];
            if (r->report.bytes == 0 && r->report.note[0] == '\0') {
                continue; // (nothing held: not listed)
            }
            if (r->report.note[0] != '\0') {
                snprintf(item, sizeof item, "%s %u (%s)", r->name, kb(r->report.bytes), r->report.note);
            } else {
                snprintf(item, sizeof item, "%s %u", r->name, kb(r->report.bytes));
            }
        } else {
            snprintf(item, sizeof item, "other %u", kb(c.other));
        }
        size_t n = strlen(item);
        if (used != 0 && used + 2u + n > LINE) {
            WL_LOG_I(tag, "census KB: %s", line);
            used = 0;
            line[0] = '\0';
        }
        used += (size_t)snprintf(line + used, sizeof line - used, "%s%s", used != 0 ? ", " : "", item);
    }
    WL_LOG_I(tag, "census KB: %s", line);
    // who holds it by call site, when the platform tracks it (KB@caller/its caller, for addr2line): now, and
    // at the peak of the bytes live (since 2026-10-30: card 39's "other" was 3.8 MB no reporter claimed)
    char sites[256];
    if (wl_platform_heap_sites_text(false, CENSUS_SITES, sites, sizeof sites) != 0) {
        WL_LOG_I(tag, "census sites: %s", sites);
        (void)wl_platform_heap_sites_text(true, CENSUS_SITES, sites, sizeof sites);
        WL_LOG_I(tag, "census sites: %s", sites);
    }
}

// ---- the reclaimer --------------------------------------------------------------------------

static WlHeapReclaimFn g_reclaim_fn;
static void *g_reclaim_user;
static uint32_t g_reclaim_busy; // 1 while it runs
static WlHeapReclaimStats g_reclaim_st; // (written by the one caller at a time; busy atomically)

bool wl_platform_heap_set_reclaim(WlHeapReclaimFn fn, void *user) {
    __atomic_store_n(&g_reclaim_fn, NULL, __ATOMIC_RELEASE);
    g_reclaim_user = user;
    __atomic_store_n(&g_reclaim_fn, fn, __ATOMIC_RELEASE); // last: a caller sees its user too
    return wl_platform_heap_reclaims();
}

size_t wl_platform_heap_reclaim(size_t want) {
    WlHeapReclaimFn fn = __atomic_load_n(&g_reclaim_fn, __ATOMIC_ACQUIRE);
    if (fn == NULL) {
        return 0;
    }
    if (__atomic_exchange_n(&g_reclaim_busy, 1u, __ATOMIC_ACQUIRE) != 0) {
        __atomic_add_fetch(&g_reclaim_st.busy, 1u, __ATOMIC_RELAXED);
        return 0;
    }
    size_t got = fn(g_reclaim_user, want);
    g_reclaim_st.calls++;
    g_reclaim_st.gave += got != 0;
    g_reclaim_st.bytes += got;
    if (want > g_reclaim_st.largest_want) {
        g_reclaim_st.largest_want = want;
    }
    __atomic_store_n(&g_reclaim_busy, 0u, __ATOMIC_RELEASE);
    return got;
}

void wl_platform_heap_reclaim_stats(WlHeapReclaimStats *out) {
    *out = g_reclaim_st;
    out->busy = __atomic_load_n(&g_reclaim_st.busy, __ATOMIC_RELAXED);
}

// ---- the heap's floor (mem_census.h) ---------------------------------------------------------

static size_t g_floor_free, g_floor_largest;
static WlHeapFloorStats g_floor_st = {.least_free = SIZE_MAX, .least_largest = SIZE_MAX}; // (the floor's thread's)

void wl_platform_heap_set_floor(size_t free_bytes, size_t largest) {
    g_floor_free = free_bytes;
    g_floor_largest = largest;
}

size_t wl_heap_floor_want(const WlPlatformHeapInfo *h, size_t free_bytes, size_t largest) {
    if (!h->known || h->free_total == SIZE_MAX) {
        return 0;
    }
    size_t want = h->free_total < free_bytes ? free_bytes - h->free_total : 0u;
    // (the largest piece where the heap is walked: 0 is not known, SIZE_MAX no limit)
    if (h->shape.known && h->largest != 0u && h->largest != SIZE_MAX && h->largest < largest && largest > want) {
        want = largest;
    }
    return want;
}

// the margin, the spare memory, the window (mem_census.h, card 33)
static size_t g_floor_margin;
static WlHeapSpareFn g_spare_fn;
static bool g_spare_off;
static uint32_t g_nudge; // (any thread's store; the floor's thread takes it)
static WlHeapFloorWindow g_window = {.least_free = SIZE_MAX, .least_counted = SIZE_MAX};

void wl_platform_heap_set_floor_margin(size_t bytes) {
    g_floor_margin = bytes;
}

void wl_platform_heap_set_spare(WlHeapSpareFn fn) {
    __atomic_store_n(&g_spare_fn, fn, __ATOMIC_RELEASE);
}

void wl_platform_heap_floor_spare_counted(bool on) {
    g_spare_off = !on;
}

void wl_heap_floor_figures(WlPlatformHeapInfo *h) {
    WlHeapSpareFn fn = __atomic_load_n(&g_spare_fn, __ATOMIC_ACQUIRE);
    g_window.spare_bytes = 0;
    if (fn == NULL || g_spare_off || !h->known || h->free_total == SIZE_MAX) {
        return;
    }
    size_t bytes = 0, largest = 0;
    fn(&bytes, &largest);
    g_window.spare_bytes = bytes;
    h->free_total += bytes;
    if (h->shape.known && h->largest != SIZE_MAX && largest > h->largest) {
        h->largest = largest;
    }
}

size_t wl_heap_floor_want_margin(const WlPlatformHeapInfo *h, size_t free_bytes, size_t largest, size_t margin) {
    return wl_heap_floor_want(h, free_bytes + margin, largest);
}

void wl_platform_heap_floor_nudge(void) {
    __atomic_store_n(&g_nudge, 1u, __ATOMIC_RELAXED);
}

bool wl_platform_heap_floor_take_nudge(void) {
    if (__atomic_load_n(&g_nudge, __ATOMIC_RELAXED) == 0u || __atomic_exchange_n(&g_nudge, 0u, __ATOMIC_RELAXED) == 0u) {
        return false;
    }
    g_window.nudges++;
    return true;
}

size_t wl_heap_floor_check_of(const WlPlatformHeapInfo *h) {
    if (g_floor_free == 0u && g_floor_largest == 0u) {
        return 0;
    }
    g_floor_st.checks++;
    g_window.checks++;
    if (h->known && h->free_total < g_floor_st.least_free) {
        g_floor_st.least_free = h->free_total;
    }
    if (h->known && h->shape.known && h->largest != 0u && h->largest < g_floor_st.least_largest) {
        g_floor_st.least_largest = h->largest;
    }
    if (h->known && h->free_total < g_window.least_counted) {
        g_window.least_counted = h->free_total;
    }
    size_t raw = h->known && h->free_total >= g_window.spare_bytes ? h->free_total - g_window.spare_bytes : 0u;
    if (h->known && raw < g_window.least_free) {
        g_window.least_free = raw;
    }
    size_t want = wl_heap_floor_want_margin(h, g_floor_free, g_floor_largest, g_floor_margin);
    if (want == 0u) {
        return 0;
    }
    // under the floor itself (not only its margin): what the counts judge
    bool under = wl_heap_floor_want(h, g_floor_free, g_floor_largest) != 0u;
    g_floor_st.under += under;
    g_window.under += under;
    size_t got = wl_platform_heap_reclaim(want);
    g_floor_st.gives += got != 0u;
    g_floor_st.dry += got == 0u && under; // (in the margin with nothing left: not a dry look)
    g_floor_st.given += got;
    return got;
}

size_t wl_platform_heap_floor_check(void) {
    if (g_floor_free == 0u && g_floor_largest == 0u) {
        return 0;
    }
    WlPlatformHeapInfo h;
    wl_platform_heap_info(&h);
    wl_heap_floor_figures(&h);
    return wl_heap_floor_check_of(&h);
}

void wl_platform_heap_floor_stats(WlHeapFloorStats *out) {
    *out = g_floor_st;
    out->free_bytes = g_floor_free;
    out->largest = g_floor_largest;
}

void wl_heap_floor_text(char *buf, size_t size) {
    WlHeapFloorStats s;
    wl_platform_heap_floor_stats(&s);
    if (s.free_bytes == 0u && s.largest == 0u) {
        snprintf(buf, size, "%s", "");
        return;
    }
    char least[48] = "no look yet";
    if (s.least_free != SIZE_MAX && s.least_largest != SIZE_MAX) {
        snprintf(least, sizeof least, "least %u KB free, largest %u KB", kb(s.least_free), kb(s.least_largest));
    } else if (s.least_free != SIZE_MAX) {
        snprintf(least, sizeof least, "least %u KB free", kb(s.least_free));
    }
    snprintf(buf, size, "floor %u KB free, largest %u KB: %s in %u looks; under it %u (%u KB given back in %u, %u dry)",
             kb(s.free_bytes), kb(s.largest), least, (unsigned)s.checks, (unsigned)s.under, kb(s.given),
             (unsigned)s.gives, (unsigned)s.dry);
}

void wl_platform_heap_floor_window(WlHeapFloorWindow *out) {
    *out = g_window;
    out->margin = g_floor_margin;
    out->spare_counted = !g_spare_off && __atomic_load_n(&g_spare_fn, __ATOMIC_ACQUIRE) != NULL;
}

void wl_heap_floor_window_text(char *buf, size_t size) {
    WlHeapFloorWindow w;
    wl_platform_heap_floor_window(&w);
    // (the window begun again whatever is printed; the nudges count on)
    g_window.checks = g_window.under = 0;
    g_window.least_free = g_window.least_counted = SIZE_MAX;
    if ((g_floor_free == 0u && g_floor_largest == 0u) || (w.margin == 0u && !w.spare_counted)) {
        snprintf(buf, size, "%s", "");
        return;
    }
    char least[64] = "no look";
    if (w.least_free != SIZE_MAX) {
        snprintf(least, sizeof least, "least %u KB free (%u with the kept)", kb(w.least_free), kb(w.least_counted));
    }
    snprintf(buf, size, "floor window: margin %u KB, kept %s (%u KB); %s in %u looks, %u under; %u nudges",
             kb(w.margin), w.spare_counted ? "counted" : "not counted", kb(w.spare_bytes), least,
             (unsigned)w.checks, (unsigned)w.under, (unsigned)w.nudges);
}
