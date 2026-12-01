// SPDX-License-Identifier: MIT
// (xi, 2026-11-26) The hit clock (hitclock.h): the samples, the window's sums and the [hitclock] lines.
#include "wl/platform/hitclock.h"

#if defined(WL_HITCLOCK_BUILT)
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/platform/hwcount.h"
#include "wl/platform/timebase.h"

// The 750CL's supervisor SPRs (tuxedo/ppc/spr.h's numbers; Broadway manual section 11.2)
#define SPR_MMCR0 "952"
#define SPR_MMCR1 "956"
#define SPR_PMC1 "953"
#define SPR_PMC2 "954"
#define SPR_PMC3 "957"
#define SPR_PMC4 "958"
#define WINDOW_TICKS (2ull * WL_TIMEBASE_HZ)
#define CPU_MHZ 729u

WlHitclockHot wl_hitclock_hot;

// [0] cycles (PMC1), [1] L1 instruction misses (PMC2), [2] L1 data misses (PMC3), [3] instructions (PMC4)
static struct {
    uint32_t open[WL_HC_PARTS][4];
    uint32_t acc[WL_HC_PARTS][4];
    uint64_t mask; // the parts the sample ended
    uint64_t sum[WL_HC_PARTS][4];
    uint32_t n[WL_HC_PARTS];
    uint32_t min[WL_HC_PARTS];
    uint32_t max[WL_HC_PARTS];
    uint32_t kept[WL_HC_KINDS], thrown[WL_HC_KINDS], dropped[WL_HC_KINDS]; // by kind
    uint64_t t_log;
    void (*line)(const char *text);
    const WlHitclockText *text;
} g_hc;

static const char *const g_names[WL_HC_PARTS] = {
    "zone",  "zone.front", "zone.way", "zone.tail", "zone.tail.lights", "zone.run", "zone.run.lskey", "zone.dev",
    "zone.dev.light", "zone.note", "chars", "chars.front", "chars.front.lkey", "chars.run", "chars.dev", "chars.dev.light",
    "chars.note", "ui", "ui.in", "ui.recipe", "ui.out", "zgx", "zgx.make", "zgx.words", "zgx.zone", "zgx.box", "zgx.tex",
    "zgx.class", "zgx.set", "zgx.lmake", "zgx.recipe", "zgx.list", "zgx.apply", "zgx.bind", "zgx.xf", "zgx.lights", "zgx.fog",
    "zgx.call", "zgx.books", "zgx.lmake.set", "zgx.lmake.dev", "zgx.call.state", "zgx.call.gx", "zgx.inst", "zgx.inst.lamps", "zgx.inst.world", "zgx.inst.key", "zgx.inst.box", "zgx.in",
    "zgx.out", "zgx.tail", "zgx.tail.dev", "probe"};
_Static_assert(sizeof g_names / sizeof g_names[0] == WL_HC_PARTS, "a name a part");

// a kind's own entry part (its hit whole)
static uint32_t outer_of(uint32_t kind) {
    return kind == WL_HC_KIND_ZONE ? WL_HC_ZONE : kind == WL_HC_KIND_CHARS ? WL_HC_CHARS : kind == WL_HC_KIND_UI ? WL_HC_UI
           : kind == WL_HC_KIND_ZGX ? WL_HC_ZGX : kind == WL_HC_KIND_ZGXI ? WL_HC_ZGXI : kind == WL_HC_KIND_ZGXIN ? WL_HC_ZGXIN
           : kind == WL_HC_KIND_ZGXOUT ? WL_HC_ZGXOUT : kind == WL_HC_KIND_ZGXTAIL ? WL_HC_ZGXTAIL : WL_HC_UIOUT;
}

// (xi zonegx) the parts a kind's sample commits: a zgx kind's own alone (a lent instance's rest runs the old path's probes: not its);
// the older kinds every part they ended, as before
static void parts_of(uint32_t kind, uint32_t *lo, uint32_t *hi) {
    *lo = 0, *hi = WL_HC_PROBE;
    if (kind == WL_HC_KIND_ZGX) {
        *lo = WL_HC_ZGX, *hi = WL_HC_ZGXI;
    } else if (kind == WL_HC_KIND_ZGXI) {
        *lo = WL_HC_ZGXI, *hi = WL_HC_ZGXIN;
    } else if (kind == WL_HC_KIND_ZGXIN || kind == WL_HC_KIND_ZGXOUT) {
        *lo = outer_of(kind), *hi = *lo + 1u;
    } else if (kind == WL_HC_KIND_ZGXTAIL) {
        *lo = WL_HC_ZGXTAIL, *hi = WL_HC_PROBE;
    }
}

static inline void pmc_read(uint32_t v[4]) {
    uint32_t c, i, d, n;
    __asm__ __volatile__("mfspr %0," SPR_PMC1 "\n\t"
                         "mfspr %1," SPR_PMC2 "\n\t"
                         "mfspr %2," SPR_PMC3 "\n\t"
                         "mfspr %3," SPR_PMC4
                         : "=r"(c), "=r"(i), "=r"(d), "=r"(n));
    v[0] = c, v[1] = i, v[2] = d, v[3] = n;
}

static void pmc_program(void) {
    static const uint8_t sel[4] = {1, 5, 5, 2}; // hwcount.c's "icache" group
    const uint32_t dis = WL_HWCOUNT_MMCR0_DIS, zero = 0, m1 = wl_hwcount_mmcr1(sel), m0 = wl_hwcount_mmcr0(sel, 0);

    __asm__ __volatile__("mtspr " SPR_MMCR0 ",%0\n\t"
                         "mtspr " SPR_PMC1 ",%1\n\t"
                         "mtspr " SPR_PMC2 ",%1\n\t"
                         "mtspr " SPR_PMC3 ",%1\n\t"
                         "mtspr " SPR_PMC4 ",%1\n\t"
                         "mtspr " SPR_MMCR1 ",%2\n\t"
                         "mtspr " SPR_MMCR0 ",%3\n\t"
                         "isync"
                         :
                         : "r"(dis), "r"(zero), "r"(m1), "r"(m0)
                         : "memory");
}

__attribute__((noinline)) void wl_hitclock_begin_slow(uint32_t part) {
    if (part < WL_HC_PARTS) {
        pmc_read(g_hc.open[part]);
    }
}

__attribute__((noinline)) void wl_hitclock_end_slow(uint32_t part) {
    uint32_t now[4];

    pmc_read(now);
    if (part < WL_HC_PARTS) {
        for (unsigned k = 0; k < 4u; k++) {
            g_hc.acc[part][k] += now[k] - g_hc.open[part][k]; // (modulo 2^32: hwcount.h's wl_hwcount_delta)
        }
        g_hc.mask |= 1ull << part;
    }
}

__attribute__((noinline)) void wl_hitclock_hit_begin_slow(uint32_t kind) {
    wl_hitclock_hot.tick = 0;
    memset(g_hc.acc, 0, sizeof g_hc.acc);
    g_hc.mask = 0;
    wl_hitclock_hot.live = kind;
    wl_hitclock_begin_slow(outer_of(kind));
}

static void commit(uint32_t part) {
    const uint32_t c = g_hc.acc[part][0];

    for (unsigned k = 0; k < 4u; k++) {
        g_hc.sum[part][k] += g_hc.acc[part][k];
    }
    if (g_hc.n[part] == 0u || c < g_hc.min[part]) {
        g_hc.min[part] = c;
    }
    if (c > g_hc.max[part]) {
        g_hc.max[part] = c;
    }
    g_hc.n[part]++;
}

static void put(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void put(const char *fmt, ...) {
    char text[512];
    va_list ap;

    if (g_hc.line == NULL) {
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    g_hc.line(text);
}

static void put_part(const char *name, uint32_t n, const uint64_t s[4], uint32_t mn, uint32_t mx, const WlHitclockText *t) {
    const double dn = (double)n;
    const double c = (double)s[0] / dn, im = (double)s[1] / dn, dm = (double)s[2] / dn, in = (double)s[3] / dn;
    char text[80] = "";

    if (t != NULL && t->bytes != 0u) {
        (void)snprintf(text, sizeof text, " text %u B %u fn (near %u B %u fn)", (unsigned)t->bytes, (unsigned)t->functions,
                       (unsigned)t->near_bytes, (unsigned)t->near_functions);
    }
    put("%s n %u cyc %.0f (%.2f us) ins %.0f ipc %.2f imiss %.1f dmiss %.1f min %u max %u%s", name, (unsigned)n, c,
        c / (double)CPU_MHZ, in, c > 0.0 ? in / c : 0.0, im, dm, (unsigned)mn, (unsigned)mx, text);
}

// a part made at the log: a's sums less b's, over a's samples (both ended in every kept sample of their kind)
static void put_diff(const char *name, uint32_t a, uint32_t b) {
    uint64_t s[4];

    if (g_hc.n[a] == 0u || g_hc.n[a] != g_hc.n[b]) {
        return;
    }
    for (unsigned k = 0; k < 4u; k++) {
        s[k] = g_hc.sum[a][k] >= g_hc.sum[b][k] ? g_hc.sum[a][k] - g_hc.sum[b][k] : 0u;
    }
    put_part(name, g_hc.n[a], s, 0u, 0u, NULL);
}

// (xi zonegx) a part's own rest: its sums less its children's (siblings that do not nest), over its samples
static void put_rest(const char *name, uint32_t parent, uint32_t first, uint32_t end) {
    uint64_t s[4];

    if (g_hc.n[parent] == 0u) {
        return;
    }
    for (unsigned k = 0; k < 4u; k++) {
        uint64_t c = 0;

        for (uint32_t p = first; p < end; p++) {
            c += g_hc.sum[p][k];
        }
        s[k] = g_hc.sum[parent][k] >= c ? g_hc.sum[parent][k] - c : 0u;
    }
    put_part(name, g_hc.n[parent], s, 0u, 0u, NULL);
}

static void window_log(uint64_t now) {
    const double secs = (double)(now - g_hc.t_log) / (double)WL_TIMEBASE_HZ;

    put("%.1f s, one hit in %u: zone kept %u thrown %u dropped %u, chars kept %u thrown %u dropped %u, ui kept %u thrown %u "
        "dropped %u, ui.out kept %u thrown %u dropped %u, zgx kept %u thrown %u dropped %u, zgx.inst kept %u, zgx.in kept %u, "
        "zgx.out kept %u, zgx.tail kept %u dropped %u "
        "(cyc ins imiss dmiss: PMC1 PMC4 PMC2 PMC3 a sample's mean; a part includes its children and their probes)",
        secs, (unsigned)wl_hitclock_hot.every, (unsigned)g_hc.kept[1], (unsigned)g_hc.thrown[1], (unsigned)g_hc.dropped[1],
        (unsigned)g_hc.kept[2], (unsigned)g_hc.thrown[2], (unsigned)g_hc.dropped[2], (unsigned)g_hc.kept[3],
        (unsigned)g_hc.thrown[3], (unsigned)g_hc.dropped[3], (unsigned)g_hc.kept[4], (unsigned)g_hc.thrown[4],
        (unsigned)g_hc.dropped[4], (unsigned)g_hc.kept[5], (unsigned)g_hc.thrown[5], (unsigned)g_hc.dropped[5],
        (unsigned)g_hc.kept[6], (unsigned)g_hc.kept[7], (unsigned)g_hc.kept[8], (unsigned)g_hc.kept[9], (unsigned)g_hc.dropped[9]);
    for (uint32_t p = 0; p < WL_HC_PARTS; p++) {
        if (g_hc.n[p] != 0u) {
            put_part(g_names[p], g_hc.n[p], g_hc.sum[p], g_hc.min[p], g_hc.max[p], g_hc.text != NULL ? &g_hc.text[p] : NULL);
        }
        if (p == WL_HC_ZDEV) {
            put_diff("zone.glue (run less dev)", WL_HC_ZRUN, WL_HC_ZDEV);
        } else if (p == WL_HC_CDEV) {
            put_diff("chars.glue (run less dev)", WL_HC_CRUN, WL_HC_CDEV);
        } else if (p == WL_HC_ZGXBOOKS) {
            put_rest("zgx.rest (less its parts)", WL_HC_ZGX, WL_HC_ZGXMAKE, WL_HC_ZGXLMSET);
        } else if (p == WL_HC_ZGXIBOX) {
            put_rest("zgx.inst.rest (less its parts)", WL_HC_ZGXI, WL_HC_ZGXILAMPS, WL_HC_ZGXIN);
        }
    }
    memset(g_hc.sum, 0, sizeof g_hc.sum);
    memset(g_hc.n, 0, sizeof g_hc.n);
    memset(g_hc.min, 0, sizeof g_hc.min);
    memset(g_hc.max, 0, sizeof g_hc.max);
    memset(g_hc.kept, 0, sizeof g_hc.kept);
    memset(g_hc.thrown, 0, sizeof g_hc.thrown);
    memset(g_hc.dropped, 0, sizeof g_hc.dropped);
    g_hc.t_log = now;
}

__attribute__((noinline)) void wl_hitclock_hit_end_slow(uint32_t kind) {
    const uint32_t live = wl_hitclock_hot.live;
    const uint32_t outer = outer_of(kind);
    const uint32_t k = kind < WL_HC_KINDS ? kind : 0u;
    uint64_t now;

    if ((live & 0xFFu) != kind) {
        return; // (another kind's hit inside this one's: not sampled)
    }
    wl_hitclock_end_slow(outer);
    wl_hitclock_hot.live = 0;
    if ((live & 0x100u) == 0u) {
        g_hc.thrown[k]++;
    } else if (g_hc.acc[outer][0] > WL_HITCLOCK_DROP) {
        g_hc.dropped[k]++;
    } else {
        uint32_t lo, hi;

        parts_of(kind, &lo, &hi);
        g_hc.kept[k]++;
        for (uint32_t p = 0; p < WL_HC_PROBE; p++) {
            if ((g_hc.mask & (1ull << p)) && p >= lo && p < hi) {
                commit(p);
            }
        }
        // an empty pair, as a part's probes are made (the inline check, the calls): what each child adds to its parent
        g_hc.acc[WL_HC_PROBE][0] = g_hc.acc[WL_HC_PROBE][1] = g_hc.acc[WL_HC_PROBE][2] = g_hc.acc[WL_HC_PROBE][3] = 0;
        wl_hitclock_hot.live = kind;
        wl_hitclock_begin(WL_HC_PROBE);
        wl_hitclock_end(WL_HC_PROBE);
        wl_hitclock_hot.live = 0;
        commit(WL_HC_PROBE);
    }
    now = wl_timebase_read();
    if (g_hc.t_log == 0u) {
        g_hc.t_log = now;
    } else if (now - g_hc.t_log >= WINDOW_TICKS) {
        pmc_program(); // (again: nothing else should have moved them, hwcount being off)
        window_log(now);
    }
}

void wl_hitclock_init(void (*line)(const char *text), const WlHitclockText *text) {
    const char *e = getenv("FFXI_WII_HITCLOCK");
    const char *n = getenv("FFXI_WII_HITCLOCK_N");
    long every = n != NULL ? strtol(n, NULL, 10) : 64;

    g_hc.line = line, g_hc.text = text;
    if (e == NULL || *e != '1') {
        return;
    }
    if (wl_hwcount_armed()) {
        put("not armed: hwcount.txt has armed the counters (FFXI_WII_HWCOUNT=0 removes it)");
        return;
    }
    if (every < 1) {
        every = 1;
    } else if (every > 65536) {
        every = 65536;
    }
    pmc_program();
    wl_hitclock_hot.every = (uint32_t)every;
    wl_hitclock_hot.tick = 0, wl_hitclock_hot.live = 0;
    wl_hitclock_hot.on = 1;
    put("armed: one zone, character or native interface hit in %ld, its parts by the performance monitor (PMC1 cycles, PMC2 L1 "
        "instruction misses, PMC3 L1 data misses, PMC4 instructions completed), a line a part every 2 s%s",
        every, text != NULL && text[WL_HC_ZONE].bytes != 0u ? "" : " (no text sizes in this build)");
}
#else
typedef int wl_hitclock_unused; // (not the console: hitclock.h's probes are empty)
#endif
