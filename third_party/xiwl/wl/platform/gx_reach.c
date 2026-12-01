// SPDX-License-Identifier: MIT
// What the GPU reads and writes in main memory, by the console's rules (gx_reach.h).
#include "wl/platform/gx_reach.h"

#include <stdio.h>
#include <string.h>

#include "wl/base/base.h"

uint32_t wl_gx_reach_gx_address(uint32_t cpu, bool *in_view) {
    uint32_t top = cpu >> 28;

    if (in_view != NULL) {
        *in_view = top == 0x8u || top == 0x9u || top == 0xCu || top == 0xDu;
    }
    return cpu & 0x3FFFFFFFu; // (libogc's MEM_VIRTUAL_TO_PHYSICAL: the mirror bits dropped)
}

void wl_gx_reach_map_init(WlGxReachMap *map, uint32_t mem2_end) {
    memset(map, 0, sizeof *map);
    map->mem2_end = mem2_end != 0 ? mem2_end : WL_GX_REACH_MEM2_END;
}

bool wl_gx_reach_owner_add(WlGxReachMap *map, uint32_t start, uint32_t bytes, const char *what) {
    uint32_t s = start;

    if (bytes == 0 || map->owners == WL_GX_REACH_OWNERS || (uint64_t)s + bytes > 0x100000000ull) {
        return false;
    }
    map->owner[map->owners].start = s;
    map->owner[map->owners].end = s + bytes;
    map->owner[map->owners].what = what;
    map->owners++;
    return true;
}

void wl_gx_reach_owner_gone(WlGxReachMap *map, uint32_t start) {
    uint32_t s = start;
    unsigned i;

    for (i = map->owners; i-- > 0;) {
        if (map->owner[i].start == s) {
            map->owner[i] = map->owner[--map->owners];
            return;
        }
    }
}

const WlGxReachOwner *wl_gx_reach_owner_of(const WlGxReachMap *map, uint32_t at) {
    const WlGxReachOwner *best = NULL;
    uint32_t a = at;
    unsigned i;

    for (i = 0; i < map->owners; i++) {
        const WlGxReachOwner *o = &map->owner[i];

        if (a >= o->start && a < o->end && (best == NULL || o->end - o->start < best->end - best->start)) {
            best = o;
        }
    }
    return best;
}

unsigned wl_gx_reach_check(const WlGxReachMap *map, uint32_t base, uint64_t bytes, const WlGxReachOwner **owner) {
    uint64_t b = base, end = b + bytes; // (end: one past the last byte)
    uint32_t mem2_end = map->mem2_end != 0 ? map->mem2_end : WL_GX_REACH_MEM2_END;
    const WlGxReachOwner *o = wl_gx_reach_owner_of(map, base);
    unsigned broken = 0;

    if ((b & 31u) != 0 || (bytes & 31u) != 0) {
        broken |= WL_GX_REACH_UNALIGNED;
    }
    if (bytes == 0 || !(end <= WL_GX_REACH_MEM1_END || (b >= WL_GX_REACH_MEM2 && end <= mem2_end))) {
        broken |= WL_GX_REACH_OUTSIDE;
    }
    if (o != NULL && end > o->end) {
        broken |= WL_GX_REACH_PAST_OWNER;
    }
    if (owner != NULL) {
        *owner = o;
    }
    return broken;
}

uint64_t wl_gx_reach_texture_bytes(WlGxTexFormat fmt, uint32_t width, uint32_t height, uint32_t mips) {
    return (uint64_t)wl_gx_tex_bytes_mips(fmt, width, height, mips);
}

uint64_t wl_gx_reach_tlut_bytes(uint32_t region_entries) {
    // (a load moves 16 entries, 32 bytes, at a time: GX.pdf 8.6.3)
    return ((uint64_t)region_entries + 15u) / 16u * 32u;
}

uint64_t wl_gx_reach_copy_bytes(WlGxTexFormat fmt, uint32_t width, uint32_t height) {
    return (uint64_t)wl_gx_tex_bytes(fmt, width, height);
}

const char *wl_gx_reach_kind_name(WlGxReachKind kind) {
    static const char *const names[WL_GX_REACH_KINDS] = {"a texture", "a TLUT load", "an EFB copy"};
    return (unsigned)kind < WL_GX_REACH_KINDS ? names[kind] : "?";
}

size_t wl_gx_reach_lines_differ(const void *cached, const volatile void *memory, size_t bytes, size_t *first) {
    const uint32_t *c = (const uint32_t *)cached;
    const volatile uint32_t *m = (const volatile uint32_t *)memory;
    size_t line, lines = 0, at = bytes, words = bytes / 4u;

    for (line = 0; line * 8u < words; line++) {
        size_t w, end = line * 8u + 8u <= words ? line * 8u + 8u : words;
        bool differs = false;

        for (w = line * 8u; w < end; w++) {
            differs |= c[w] != m[w];
        }
        if (differs) {
            at = lines++ == 0 ? line * 32u : at;
        }
    }
    if (first != NULL) {
        *first = at;
    }
    return lines;
}

// ---- the console's tally -------------------------------------------------------------------------------

bool wl_gx_reach_armed;

static struct {
    bool made;
    WlGxReachMap map;
    WlGxReachTally tally;
} r;

static void made(void) {
    if (!r.made) {
        wl_gx_reach_map_init(&r.map, 0);
        r.made = true;
    }
}

static void log_owner(const WlGxReachOwner *o) {
    WL_LOG_I("FIFOVERIFY", "reach: %s named, GX %08x-%08x (%u KB)", o->what, (unsigned)o->start, (unsigned)o->end,
             (unsigned)((o->end - o->start) >> 10));
}

void wl_gx_reach_arm(bool on) {
    unsigned i;

    made();
    memset(&r.tally, 0, sizeof r.tally);
    r.tally.next_summary = 1;
    wl_gx_reach_armed = on;
    for (i = 0; on && i < r.map.owners; i++) {
        log_owner(&r.map.owner[i]);
    }
}

void wl_gx_reach_memory(const void *start, size_t bytes, const char *what) {
    uint32_t gx;

    made();
    if (start == NULL || bytes == 0 || bytes > 0xFFFFFFFFu) {
        return;
    }
    gx = wl_gx_reach_gx_address((uint32_t)(uintptr_t)start, NULL);
    wl_gx_reach_owner_gone(&r.map, gx); // (named again: its new size)
    if (r.map.owners == WL_GX_REACH_OWNERS) {
        r.map.owner[0] = r.map.owner[--r.map.owners]; // (full: one named long ago forgotten)
    }
    if (wl_gx_reach_owner_add(&r.map, gx, (uint32_t)bytes, what) && wl_gx_reach_armed) {
        log_owner(&r.map.owner[r.map.owners - 1u]);
    }
}

void wl_gx_reach_memory_gone(const void *start) {
    made();
    wl_gx_reach_owner_gone(&r.map, wl_gx_reach_gx_address((uint32_t)(uintptr_t)start, NULL));
}

// (`cpu`: the processor's pointer GX was handed, or ~0u when only GX's address is known)
static unsigned note(WlGxReachKind kind, uint32_t gx, uint32_t cpu, bool in_view, uint64_t bytes, uint32_t draw,
                     uint32_t detail) {
    const WlGxReachOwner *o;
    unsigned broken, k = (unsigned)kind < WL_GX_REACH_KINDS ? (unsigned)kind : 0u;
    uint32_t checked;

    made();
    broken = wl_gx_reach_check(&r.map, gx, bytes, &o) | (in_view ? 0u : (unsigned)WL_GX_REACH_NOT_VIEW);
    r.tally.checked[k]++;
    if (broken != 0) {
        char from[40] = "";

        r.tally.broken[k]++;
        r.tally.outside += (broken & WL_GX_REACH_OUTSIDE) != 0;
        r.tally.past_owner += (broken & WL_GX_REACH_PAST_OWNER) != 0;
        r.tally.unaligned += (broken & WL_GX_REACH_UNALIGNED) != 0;
        r.tally.not_view += (broken & WL_GX_REACH_NOT_VIEW) != 0;
        if (r.tally.logged++ < WL_GX_REACH_LOGGED) {
            if (cpu != ~0u) {
                (void)snprintf(from, sizeof from, " (the processor's %08x)", (unsigned)cpu);
            }
            WL_LOG_E("FIFOVERIFY", "draw %u: %s (%08x) of %u bytes at GX %08x-%08x%s:%s%s%s%s; in %s",
                     (unsigned)draw, wl_gx_reach_kind_name(kind), (unsigned)detail, (unsigned)bytes, (unsigned)gx,
                     (unsigned)((uint64_t)gx + bytes), from,
                     (broken & WL_GX_REACH_OUTSIDE) != 0 ? " outside MEM1 and MEM2 below IOS's part" : "",
                     (broken & WL_GX_REACH_PAST_OWNER) != 0 ? " past the end of its memory" : "",
                     (broken & WL_GX_REACH_UNALIGNED) != 0 ? " not whole 32-byte lines" : "",
                     (broken & WL_GX_REACH_NOT_VIEW) != 0 ? " a pointer outside the BAT views" : "",
                     o != NULL ? o->what : "no memory named");
            if (r.tally.logged == WL_GX_REACH_LOGGED) {
                WL_LOG_W("FIFOVERIFY", "reach: %u offenders printed, the rest counted in the summaries",
                         (unsigned)WL_GX_REACH_LOGGED);
            }
        }
    }
    checked = r.tally.checked[0] + r.tally.checked[1] + r.tally.checked[2];
    if (checked >= r.tally.next_summary) {
        r.tally.next_summary = r.tally.next_summary < 100000u ? r.tally.next_summary * 10u : r.tally.next_summary + 100000u;
        WL_LOG_I("FIFOVERIFY",
                 "reach: %u binds, %u TLUT loads, %u copies checked: %u broke a rule (%u printed): %u outside, %u past "
                 "their memory, %u unaligned, %u not a BAT view (%u memory named)",
                 (unsigned)r.tally.checked[WL_GX_REACH_TEXTURE], (unsigned)r.tally.checked[WL_GX_REACH_TLUT],
                 (unsigned)r.tally.checked[WL_GX_REACH_COPY], r.tally.logged,
                 r.tally.logged < WL_GX_REACH_LOGGED ? r.tally.logged : WL_GX_REACH_LOGGED,
                 (unsigned)r.tally.outside, (unsigned)r.tally.past_owner, (unsigned)r.tally.unaligned,
                 (unsigned)r.tally.not_view, r.map.owners);
    }
    return broken;
}

unsigned wl_gx_reach_note_gx(WlGxReachKind kind, uint32_t gx, uint64_t bytes, uint32_t draw, uint32_t detail) {
    return note(kind, gx, ~0u, true, bytes, draw, detail);
}

unsigned wl_gx_reach_note(WlGxReachKind kind, const void *base, uint64_t bytes, uint32_t draw, uint32_t detail) {
    uint32_t cpu = (uint32_t)(uintptr_t)base;
    bool in_view;
    uint32_t gx = wl_gx_reach_gx_address(cpu, &in_view);

    return note(kind, gx, cpu, in_view, bytes, draw, detail);
}

const WlGxReachTally *wl_gx_reach_tally(void) {
    return &r.tally;
}

const WlGxReachMap *wl_gx_reach_map(void) {
    made();
    return &r.map;
}
