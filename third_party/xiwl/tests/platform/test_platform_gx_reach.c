// SPDX-License-Identifier: MIT
// The GPU's reach in memory (gx_reach.h, the switch fifoverify's): a texture's image with its levels, a TLUT
// load and an EFB copy, each inside MEM1 or MEM2 below IOS's part and inside the memory named for it, with
// overruns planted at every edge, in GX's physical addresses (the last tile, the mip chain, odd sizes,
// 0x133E0000, MEM1's end, the uncached mirrors' pointers, card 30's binds, a TLUT region loading past a short
// palette); and the switch targetverify's compare (wii/gx_target_wii.c against the recording stand-in for
// libogc's GX, a memory view of the test's own for the uncached mirror): a line the processor's cache kept across a copy not invalidated is found, counted and dropped.
#include <ogc/gx.h>
#include <stdio.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/dabr.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_reach.h"
#include "wl/platform/gx_target_internal.h"
#include "wl/platform/wii/gx_wii_internal.h"

// ---- what gx_target_wii.c and gx_target.c call in the rest of the platform layer --------------------------

void wl_platform_video_info(WlVideoInfo *out) {
    memset(out, 0, sizeof *out);
    out->fb_width = 640;
    out->efb_height = 480;
    out->xfb_height = 480;
}

void wl_gpu_buffer_invalidate(void *ptr, size_t size) {
    gx_stub_logf("wl_gpu_buffer_invalidate %s %u", gx_stub_name(ptr), (unsigned)size);
}

void wl_gpu_buffer_commit(void *ptr, size_t size) {
    (void)ptr;
    (void)size;
}

void wl_gx_invalidate_shadow(void) {}
void wl_gx_wii_copy_filter(bool display) {
    (void)display;
}
void wl_gx_wii_note_commands(void) {}
void wl_gx_wii_note_efb_copy(void) {}
void wl_gx_wii_note_tex_invalidate(void) {}
void wl_gx_wii_hang_event(char kind, uint32_t a, uint32_t b) {
    (void)kind;
    (void)a;
    (void)b;
}
void wl_gx_wii_texmaps_loaded(uint32_t maps) {
    (void)maps;
}

static WlGxBisect g_bisect;
const WlGxBisect *wl_gx_bisect(void) {
    return &g_bisect;
}

static unsigned g_syncs;
static bool g_sync_ok = true;
// (a GPU write that lands late: at sync number g_late_sync, memory's byte g_late_at becomes g_late_value)
static unsigned g_late_sync;
static size_t g_late_at;
static uint8_t g_late_value;
static uint8_t g_memory[64 * 64 * 4] __attribute__((aligned(32)));
bool wl_gx_sync(void) {
    g_syncs++;
    if (g_late_sync != 0 && g_syncs == g_late_sync) {
        g_memory[g_late_at] = g_late_value;
    }
    return g_sync_ok;
}

// the processor's view of a target's memory, and memory itself (what the GPU wrote) behind the uncached mirror
static uint8_t g_cached[64 * 64 * 4] __attribute__((aligned(32)));

const volatile void *wl_gx_wii_memory_view(const void *p); // (gx_target_wii.c's weak hook)
const volatile void *wl_gx_wii_memory_view(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return b >= g_cached && b < g_cached + sizeof g_cached ? (const volatile void *)(g_memory + (b - g_cached)) : NULL;
}

// the processor's lines a store modified (by offset / 32): a dcbst writes such a line to memory (gx_target_wii.c's weak
// hook), a clean one stays where it is
static bool g_modified[64 * 64 * 4 / 32];
static unsigned g_line_stores;
void wl_gx_wii_line_store(const void *line);
void wl_gx_wii_line_store(const void *line) {
    const uint8_t *b = (const uint8_t *)line;
    g_line_stores++;
    if (b >= g_cached && b < g_cached + sizeof g_cached && g_modified[(size_t)(b - g_cached) / 32u]) {
        memcpy(g_memory + (b - g_cached), b, 32);
        g_modified[(size_t)(b - g_cached) / 32u] = false;
    }
}

// the log's error and info lines (WL_LOG), for the findings' text
static char g_lines[16][512];
static unsigned g_line_count;
static void sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    (void)level;
    (void)tag;
    if (g_line_count < 16u) {
        snprintf(g_lines[g_line_count++], sizeof g_lines[0], "%s", line);
    }
}
static bool logged(const char *part) {
    for (unsigned i = 0; i < g_line_count; i++) {
        if (strstr(g_lines[i], part) != NULL) {
            return true;
        }
    }
    return false;
}

// ---- the reach --------------------------------------------------------------------------------------------
// Every address the checks take is GX's: physical, as its registers hold it (GX.pdf 1.3 p.2; man GXGetTexObjData:
// "The returned pointer is a physical address"). MEM1 is physical 0x00000000-0x017FFFFF, MEM2 0x10000000 up to
// IOS's part at 0x133E0000; the processor reaches them at 0x8/0xC and 0x9/0xD (OS 3.1 Fig 3-2 p.19).

#define ARENA 0x11000000u     // (GX's address of a MEM2 arena: the processor's 0x91000000)
#define ARENA_CPU 0x91000000u // (the same arena as the processor's pointer to it)
#define ARENA_BYTES 0x10000u

static WlGxReachMap map_with_arena(void) {
    WlGxReachMap m;
    wl_gx_reach_map_init(&m, 0);
    wl_gx_reach_owner_add(&m, ARENA, ARENA_BYTES, "arena");
    return m;
}

TEST gx_addresses_of_pointers(void) {
    bool in_view = false;

    // (libogc's MEM_VIRTUAL_TO_PHYSICAL: either mirror of either memory, its top two bits dropped)
    ASSERT_EQ(0x11ae8040u, wl_gx_reach_gx_address(0x91ae8040u, &in_view));
    ASSERT(in_view);
    ASSERT_EQ(0x11ae8040u, wl_gx_reach_gx_address(0xD1ae8040u, &in_view));
    ASSERT(in_view);
    ASSERT_EQ(0x00123400u, wl_gx_reach_gx_address(0x80123400u, &in_view));
    ASSERT(in_view);
    ASSERT_EQ(0x00123400u, wl_gx_reach_gx_address(0xC0123400u, &in_view));
    ASSERT(in_view);
    // (a page-table address is no BAT view: GX would read physical 0x01000000, whatever lies there)
    ASSERT_EQ(0x01000000u, wl_gx_reach_gx_address(0x01000000u, &in_view));
    ASSERT_FALSE(in_view);
    ASSERT_EQ(0x21000000u, wl_gx_reach_gx_address(0x61000000u, &in_view));
    ASSERT_FALSE(in_view);
    PASS();
}

TEST sizes_by_the_hardware(void) {
    // (whole tiles: RGBA8 4x4 of 64 bytes, I8 8x4 of 32, C4 8x8 of 32)
    ASSERT_EQ(16384u, (unsigned)wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 64, 64, 1));
    ASSERT_EQ(128u, (unsigned)wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 5, 3, 1));
    ASSERT_EQ(128u, (unsigned)wl_gx_reach_texture_bytes(WL_GX_TEX_I8, 10, 5, 1));
    ASSERT_EQ(128u, (unsigned)wl_gx_reach_texture_bytes(WL_GX_TEX_C4, 9, 9, 1));
    // 64 down to 1: 16384 + 4096 + 1024 + 256 + 64 (4x4) + 64 (2x2, one tile) + 64 (1x1, one tile)
    ASSERT_EQ(21952u, (unsigned)wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 64, 64, 7));
    // a TLUT load: its region's entries, 16 (32 bytes) at a time
    ASSERT_EQ(512u, (unsigned)wl_gx_reach_tlut_bytes(256));
    ASSERT_EQ(2048u, (unsigned)wl_gx_reach_tlut_bytes(1024));
    ASSERT_EQ(32u, (unsigned)wl_gx_reach_tlut_bytes(16));
    ASSERT_EQ(64u, (unsigned)wl_gx_reach_tlut_bytes(17));
    ASSERT_EQ(1228800u, (unsigned)wl_gx_reach_copy_bytes(WL_GX_TEX_RGBA8, 640, 480));
    ASSERT_EQ(8192u, (unsigned)wl_gx_reach_copy_bytes(WL_GX_TEX_RGB565, 64, 64));
    PASS();
}

TEST the_last_tile_fits_one_more_does_not(void) {
    WlGxReachMap m = map_with_arena();
    const WlGxReachOwner *o = NULL;
    uint64_t tex = wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 64, 64, 1);

    ASSERT_EQ(0u, wl_gx_reach_check(&m, ARENA + ARENA_BYTES - (uint32_t)tex, tex, &o));
    ASSERT(o != NULL);
    ASSERT_STR_EQ("arena", o->what);
    // (a recorded size one tile row larger: its last 32 bytes in the next block)
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER, wl_gx_reach_check(&m, ARENA + ARENA_BYTES - (uint32_t)tex + 32u, tex, &o));
    // (outside every owner: RAM's bounds alone)
    ASSERT_EQ(0u, wl_gx_reach_check(&m, ARENA + ARENA_BYTES, tex, &o));
    ASSERT(o == NULL);
    PASS();
}

TEST the_mip_chain_counts(void) {
    WlGxReachMap m = map_with_arena();
    uint32_t base = ARENA + ARENA_BYTES - 16384u; // (level 0 fits exactly)
    uint64_t one = wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 64, 64, 1);
    uint64_t all = wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 64, 64, 7);

    ASSERT_EQ(0u, wl_gx_reach_check(&m, base, one, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER, wl_gx_reach_check(&m, base, all, NULL));
    ASSERT_EQ(0u, wl_gx_reach_check(&m, ARENA + ARENA_BYTES - (uint32_t)all, all, NULL));
    // (odd sizes: a 5x3 RGBA8's two tiles at the very end, and one byte of rounding less)
    ASSERT_EQ(0u, wl_gx_reach_check(&m, ARENA + ARENA_BYTES - 128u, wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 5, 3, 1),
                                    NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER,
              wl_gx_reach_check(&m, ARENA + ARENA_BYTES - 96u, wl_gx_reach_texture_bytes(WL_GX_TEX_RGBA8, 5, 3, 1),
                                NULL));
    PASS();
}

TEST ram_edges(void) {
    WlGxReachMap m;

    wl_gx_reach_map_init(&m, 0);
    ASSERT_EQ(WL_GX_REACH_MEM2_END, m.mem2_end);
    ASSERT_EQ(0x133E0000u, m.mem2_end);
    // MEM2 up to IOS's part
    ASSERT_EQ(0u, wl_gx_reach_check(&m, 0x10000000u, 32u, NULL));
    ASSERT_EQ(0u, wl_gx_reach_check(&m, 0x133DC000u, 0x4000u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x133DC000u, 0x4020u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x133E0000u, 32u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x0FFFFFE0u, 64u, NULL));
    // MEM1's 24 MB from physical 0, and the hole after it
    ASSERT_EQ(0u, wl_gx_reach_check(&m, 0u, 32u, NULL));
    ASSERT_EQ(0u, wl_gx_reach_check(&m, 0x017FF000u, 0x1000u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x017FF000u, 0x1020u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x01800000u, 32u, NULL));
    // (the registers at 0x0C000000/0x0D000000: no memory)
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x0C003000u, 32u, NULL));
    // a processor's address is not GX's: 0x9xxxxxxx and 0x8xxxxxxx are past the 256 MB GX reaches
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x91ae8040u, 32u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x80100000u, 32u, NULL));
    // nothing, a wrap
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x10000000u, 0u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0xFFFFFFE0u, 64u, NULL));
    // a MEM2 end of a console that reports less (wl_gx_reach_map_init's)
    wl_gx_reach_map_init(&m, 0x13000000u);
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_check(&m, 0x12FFFFE0u, 64u, NULL));
    PASS();
}

TEST alignment(void) {
    WlGxReachMap m;

    wl_gx_reach_map_init(&m, 0);
    ASSERT_EQ((unsigned)WL_GX_REACH_UNALIGNED, wl_gx_reach_check(&m, 0x10000010u, 64u, NULL));
    ASSERT_EQ((unsigned)WL_GX_REACH_UNALIGNED, wl_gx_reach_check(&m, 0x10000000u, 48u, NULL));
    ASSERT_EQ((unsigned)(WL_GX_REACH_UNALIGNED | WL_GX_REACH_OUTSIDE), wl_gx_reach_check(&m, 0x01800010u, 32u, NULL));
    PASS();
}

TEST a_short_palette_loads_its_whole_region(void) {
    WlGxReachMap m = map_with_arena();
    uint32_t palette = ARENA + ARENA_BYTES - 32u; // (16 entries, the arena's last 32 bytes)

    ASSERT_EQ(0u, wl_gx_reach_check(&m, palette, wl_gx_reach_tlut_bytes(16), NULL));
    // (a 256-entry slot loads 512 bytes from it whatever the palette's count: 480 past the arena)
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER, wl_gx_reach_check(&m, palette, wl_gx_reach_tlut_bytes(256), NULL));
    PASS();
}

TEST a_copy_larger_than_its_target(void) {
    WlGxReachMap m;
    uint32_t target = 0x10200000u;

    wl_gx_reach_map_init(&m, 0);
    ASSERT(wl_gx_reach_owner_add(&m, 0x10000000u, 0x00400000u, "the textures' arena"));
    ASSERT(wl_gx_reach_owner_add(&m, target, 16384u, "a 64x64 target"));
    ASSERT_EQ(0u, wl_gx_reach_check(&m, target, wl_gx_reach_copy_bytes(WL_GX_TEX_RGBA8, 64, 64), NULL));
    // (the innermost owner: a rectangle of 64x68 writes a tile row into the arena's next piece)
    const WlGxReachOwner *o = NULL;
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER,
              wl_gx_reach_check(&m, target, wl_gx_reach_copy_bytes(WL_GX_TEX_RGBA8, 64, 68), &o));
    ASSERT_STR_EQ("a 64x64 target", o->what);
    // (gone: the arena's bounds again)
    wl_gx_reach_owner_gone(&m, target);
    ASSERT_EQ(0u, wl_gx_reach_check(&m, target, wl_gx_reach_copy_bytes(WL_GX_TEX_RGBA8, 64, 68), &o));
    ASSERT_STR_EQ("the textures' arena", o->what);
    PASS();
}

TEST the_map_fills(void) {
    WlGxReachMap m;
    unsigned i;

    wl_gx_reach_map_init(&m, 0);
    for (i = 0; i < WL_GX_REACH_OWNERS; i++) {
        ASSERT(wl_gx_reach_owner_add(&m, 0x10000000u + i * 0x1000u, 0x1000u, "piece"));
    }
    ASSERT_FALSE(wl_gx_reach_owner_add(&m, 0x11000000u, 0x1000u, "one more"));
    ASSERT_FALSE(wl_gx_reach_owner_add(&m, 0x11000000u, 0u, "empty"));
    PASS();
}

// (the log lines the tally writes)
static unsigned g_reach_errors, g_reach_warnings;
static char g_reach_last_error[512], g_reach_last_info[512], g_reach_named[512];

static void reach_sink(void *user, WlLogLevel level, const char *tag, const char *line) {
    (void)user;
    if (strcmp(tag, "FIFOVERIFY") != 0) {
        return;
    }
    if (level == WL_LOG_LEVEL_ERROR) {
        g_reach_errors++;
        snprintf(g_reach_last_error, sizeof g_reach_last_error, "%s", line);
    } else if (level == WL_LOG_LEVEL_WARN) {
        g_reach_warnings++;
    } else if (strstr(line, " named, GX ") != NULL) {
        snprintf(g_reach_named, sizeof g_reach_named, "%s", line);
    } else {
        snprintf(g_reach_last_info, sizeof g_reach_last_info, "%s", line);
    }
}

static void reach_log_start(void) {
    g_reach_errors = g_reach_warnings = 0;
    g_reach_last_error[0] = g_reach_last_info[0] = g_reach_named[0] = '\0';
    wl_log_set_sink(reach_sink, NULL);
}

// Card 30 (logs30/log-01.log): the textures' arena named by the processor's MEM2 pointer, then binds by
// GX_GetTexObjData's physical addresses (11ae8040...). The checker that took processor ranges called every one
// of 1358616 binds "outside MEM1 and MEM2" and its arenas 00000000-00000000; GX's addresses are inside them.
TEST the_binds_card_30_saw(void) {
    static const struct {
        uint32_t cpu, bytes;
    } bind[] = {{0x91ae8040u, 2752u}, {0x91ae8b20u, 174848u}, {0x91b13640u, 174784u}, {0x91b3e100u, 174784u}};
    const WlGxReachOwner *o;
    const WlGxReachTally *t;
    unsigned i;

    reach_log_start();
    wl_gx_reach_memory((const void *)(uintptr_t)0x90a00000u, 0x01800000u, "the textures' arena");
    wl_gx_reach_arm(true);
    // (named, at arming, by GX's address)
    ASSERT(strstr(g_reach_named, "the textures' arena named, GX 10a00000-12200000") != NULL);
    o = wl_gx_reach_owner_of(wl_gx_reach_map(), 0x11ae8040u);
    ASSERT(o != NULL);
    ASSERT_STR_EQ("the textures' arena", o->what);
    ASSERT_EQ(0x10a00000u, o->start);
    ASSERT_EQ(0x12200000u, o->end);
    for (i = 0; i < sizeof bind / sizeof bind[0]; i++) {
        GXTexObj obj;

        // (the console's path: the object holds the pointer less its mirror bits; GX_GetTexObjData returns that)
        GX_InitTexObj(&obj, (void *)(uintptr_t)bind[i].cpu, 64, 64, GX_TF_RGBA8, 0, 0, 0);
        ASSERT_EQ(bind[i].cpu & 0x3FFFFFFFu, (uint32_t)(uintptr_t)GX_GetTexObjData(&obj));
        ASSERT_EQ(0u, wl_gx_reach_note_gx_if(WL_GX_REACH_TEXTURE, (uint32_t)(uintptr_t)GX_GetTexObjData(&obj),
                                             bind[i].bytes, i, 0));
    }
    // (an EFB copy and a TLUT load by the processor's pointers, cached and uncached: the same memory)
    ASSERT_EQ(0u, wl_gx_reach_note_if(WL_GX_REACH_COPY, (const void *)(uintptr_t)0x91c00000u, 16384u, 5, 0));
    ASSERT_EQ(0u, wl_gx_reach_note_if(WL_GX_REACH_TLUT, (const void *)(uintptr_t)0xD1c10000u, 512u, 6, 0));
    t = wl_gx_reach_tally();
    ASSERT_EQ(4u, t->checked[WL_GX_REACH_TEXTURE]);
    ASSERT_EQ(0u, t->broken[WL_GX_REACH_TEXTURE] + t->broken[WL_GX_REACH_COPY] + t->broken[WL_GX_REACH_TLUT]);
    ASSERT_EQ(0u, t->outside);
    ASSERT_EQ(0u, g_reach_errors);
    // (a bind its arena does not hold: past its end, named with its range)
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER, wl_gx_reach_note_gx_if(WL_GX_REACH_TEXTURE, 0x121FFF00u, 512u, 7, 0));
    ASSERT_EQ(1u, g_reach_errors);
    ASSERT(strstr(g_reach_last_error, "at GX 121fff00-12200100: past the end of its memory; in the textures' arena") !=
           NULL);
    wl_gx_reach_memory_gone((const void *)(uintptr_t)0x90a00000u);
    wl_gx_reach_arm(false);
    wl_log_set_sink(NULL, NULL);
    PASS();
}

TEST the_tally_counts_only_when_armed(void) {
    const WlGxReachTally *t;

    reach_log_start();
    wl_gx_reach_arm(false);
    ASSERT_EQ(0u, wl_gx_reach_note_gx_if(WL_GX_REACH_TEXTURE, 0x01800000u, 64u, 1, 0));
    t = wl_gx_reach_tally();
    ASSERT_EQ(0u, t->checked[WL_GX_REACH_TEXTURE]);
    wl_gx_reach_arm(true);
    // (GX's address past MEM1's end)
    ASSERT_EQ((unsigned)WL_GX_REACH_OUTSIDE, wl_gx_reach_note_gx_if(WL_GX_REACH_TEXTURE, 0x01800000u, 64u, 1, 0));
    ASSERT_EQ(0u, wl_gx_reach_note_if(WL_GX_REACH_TLUT, (const void *)(uintptr_t)0x90000000u, 512u, 2, 0));
    wl_gx_reach_memory((const void *)(uintptr_t)0x90100000u, 0x1000u, "a block");
    ASSERT(strstr(g_reach_named, "a block named, GX 10100000-10101000 (4 KB)") != NULL);
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER,
              wl_gx_reach_note_if(WL_GX_REACH_COPY, (const void *)(uintptr_t)0x90100800u, 0x1000u, 3, 0));
    // (the uncached mirror's pointer is the same block)
    ASSERT_EQ((unsigned)WL_GX_REACH_PAST_OWNER,
              wl_gx_reach_note_if(WL_GX_REACH_COPY, (const void *)(uintptr_t)0xD0100800u, 0x1000u, 3, 0));
    wl_gx_reach_memory_gone((const void *)(uintptr_t)0xD0100000u);
    ASSERT_EQ(0u, wl_gx_reach_note_if(WL_GX_REACH_COPY, (const void *)(uintptr_t)0x90100800u, 0x1000u, 4, 0));
    // (a page-table pointer handed to GX: not a BAT view, though its address reads as MEM1's)
    ASSERT_EQ((unsigned)WL_GX_REACH_NOT_VIEW,
              wl_gx_reach_note_if(WL_GX_REACH_TLUT, (const void *)(uintptr_t)0x01000000u, 512u, 5, 0));
    t = wl_gx_reach_tally();
    ASSERT_EQ(1u, t->checked[WL_GX_REACH_TEXTURE]);
    ASSERT_EQ(2u, t->checked[WL_GX_REACH_TLUT]);
    ASSERT_EQ(3u, t->checked[WL_GX_REACH_COPY]);
    ASSERT_EQ(1u, t->broken[WL_GX_REACH_TEXTURE]);
    ASSERT_EQ(2u, t->broken[WL_GX_REACH_COPY]);
    ASSERT_EQ(1u, t->broken[WL_GX_REACH_TLUT]);
    ASSERT_EQ(1u, t->outside);
    ASSERT_EQ(2u, t->past_owner);
    ASSERT_EQ(0u, t->unaligned);
    ASSERT_EQ(1u, t->not_view);
    ASSERT(strstr(g_reach_last_error, "(the processor's 01000000): a pointer outside the BAT views; in no memory named") !=
           NULL);
    // (the first WL_GX_REACH_LOGGED offenders printed, one line says so, the rest counted)
    ASSERT_EQ(WL_GX_REACH_LOGGED, g_reach_errors);
    ASSERT_EQ(1u, g_reach_warnings);
    for (unsigned i = 0; i < 100u; i++) {
        (void)wl_gx_reach_note_gx_if(WL_GX_REACH_TEXTURE, 0x14000000u, 64u, 10 + i, 0);
    }
    ASSERT_EQ(WL_GX_REACH_LOGGED, g_reach_errors);
    ASSERT_EQ(1u, g_reach_warnings);
    ASSERT_EQ(101u, t->outside);
    // (the summary at 100 checked: 98 broke a rule, 4 of them printed)
    ASSERT_STR_EQ("reach: 95 binds, 2 TLUT loads, 3 copies checked: 98 broke a rule (4 printed): 95 outside, 2 past "
                  "their memory, 0 unaligned, 1 not a BAT view (0 memory named)",
                  g_reach_last_info);
    wl_gx_reach_arm(false);
    wl_log_set_sink(NULL, NULL);
    PASS();
}

TEST lines_that_differ(void) {
    static uint32_t a[24] __attribute__((aligned(32))), b[24] __attribute__((aligned(32)));
    size_t first = 0;

    memset(a, 0x5A, sizeof a);
    memset(b, 0x5A, sizeof b);
    ASSERT_EQ(0u, (unsigned)wl_gx_reach_lines_differ(a, b, sizeof a, &first));
    ASSERT_EQ((unsigned)sizeof a, (unsigned)first);
    b[9] ^= 1u;  // line 1
    b[15] ^= 1u; // line 1 again: one line
    b[23] ^= 1u; // line 2's last word
    ASSERT_EQ(2u, (unsigned)wl_gx_reach_lines_differ(a, b, sizeof a, &first));
    ASSERT_EQ(32u, (unsigned)first);
    // (a range ending inside a line: its words alone)
    ASSERT_EQ(1u, (unsigned)wl_gx_reach_lines_differ(a, b, 40u, &first));
    ASSERT_EQ(0u, (unsigned)wl_gx_reach_lines_differ(a, b, 32u, NULL));
    PASS();
}

// ---- the switch targetverify ------------------------------------------------------------------------------

static unsigned count_log(unsigned from, const char *prefix) {
    unsigned n = 0;
    for (unsigned i = from; i < g_gx_stub_log_count; i++) {
        n += strncmp(g_gx_stub_log[i], prefix, strlen(prefix)) == 0;
    }
    return n;
}

static void tv_start(uint32_t every) {
    gx_stub_reset();
    gx_stub_clear_names();
    gx_stub_name_memory(g_cached, "T");
    memset(g_cached, 0x11, sizeof g_cached);
    memset(g_memory, 0x11, sizeof g_memory);
    g_syncs = 0;
    g_sync_ok = true;
    memset(&g_bisect, 0, sizeof g_bisect);
    memset(g_modified, 0, sizeof g_modified);
    g_late_sync = 0;
    g_line_stores = 0;
    g_line_count = 0;
    wl_log_set_sink(sink, NULL);
    wl_dabr_set_handler(true);
    wl_dabr_disarm();
    wl_gx_target_set_describer(NULL, NULL);
    wl_gx_target_verify(every);
}

TEST off_costs_nothing(void) {
    WlGxTargetVerifyStats st;

    tv_start(0);
    g_memory[100] ^= 1u;
    unsigned from = g_gx_stub_log_count;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(0u, st.copies);
    ASSERT_EQ(0u, g_syncs);
    ASSERT_EQ(0u, count_log(from, "wl_gpu_buffer_invalidate"));
    PASS();
}

TEST a_line_kept_across_a_resident_copy_is_found(void) {
    WlGxTargetVerifyStats st;
    unsigned from;

    tv_start(1);
    // (a copy that invalidates first: not sampled; its invalidate the backend's own, before the copy)
    from = g_gx_stub_log_count;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, true);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.copies);
    ASSERT_EQ(0u, st.resident);
    ASSERT_EQ(0u, g_syncs);
    ASSERT_EQ(1u, count_log(from, "wl_gpu_buffer_invalidate T 16384"));
    // (resident, the cache clean: compared, nothing found, the range invalidated after the wait)
    from = g_gx_stub_log_count;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.resident);
    ASSERT_EQ(1u, st.sampled);
    ASSERT_EQ(0u, st.with_lines);
    ASSERT_EQ(1u, g_syncs);
    ASSERT_EQ(1u, count_log(from, "wl_gpu_buffer_invalidate T 16384"));
    // (planted: the GPU wrote two lines the processor's view still holds old: line 3 and the last)
    g_memory[100] ^= 1u;
    g_memory[sizeof g_memory - 1u] ^= 0x80u;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(2u, st.sampled);
    ASSERT_EQ(1u, st.with_lines);
    ASSERT_EQ(2u, st.lines);
    // (a squeeze into the park's block, not invalidated: sampled too)
    wl_gx_target_be_squeeze(g_cached, 64, 64, 0, 64, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(3u, st.sampled);
    ASSERT_EQ(2u, st.with_lines);
    PASS();
}

TEST one_in_every_and_timeouts(void) {
    WlGxTargetVerifyStats st;
    unsigned i;

    tv_start(3);
    for (i = 0; i < 9u; i++) {
        wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    }
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(9u, st.resident);
    ASSERT_EQ(3u, st.sampled);
    ASSERT_EQ(3u, g_syncs);
    // (the GPU not done in time: nothing compared)
    g_sync_ok = false;
    for (i = 0; i < 3u; i++) {
        wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    }
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(3u, st.sampled);
    ASSERT_EQ(1u, st.timeouts);
    PASS();
}


// card 32's finding: a resident target's copy, its last line in the processor's cache. Planted here as a stray store
// (the line modified): it is named (the line's words, the copy's owner, the allocator's words around the block, the
// runtime's describer), the GPU's bytes put back in memory, and the breakpoint armed on the first word that differs,
// for stores; the DSI that catches the next store logs its instruction at the next copy.
static size_t describe(void *user, uintptr_t addr, char *out, size_t size) {
    (void)user;
    return (size_t)snprintf(out, size, "the test's region at +%u", (unsigned)(addr - (uintptr_t)g_cached));
}

TEST a_modified_line_is_named_put_back_and_watched(void) {
    WlGxTargetVerifyStats st;
    const size_t last = sizeof g_cached - 32u;

    tv_start(1);
    wl_gx_target_set_describer(describe, NULL);
    // (the stray store: the processor's view of the last line's third word changed, the line modified)
    memset(g_cached + last + 8, 0xAB, 4);
    g_modified[last / 32u] = true;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.with_lines);
    ASSERT_EQ(1u, st.lines);
    ASSERT_EQ(1u, st.modified);
    ASSERT_EQ(0u, st.clean);
    ASSERT_EQ(0u, st.late);
    ASSERT_EQ(1u, st.armed);
    ASSERT_EQ(1u, g_line_stores);
    // (memory holds the GPU's bytes again, not the stray store's that the dcbst wrote)
    ASSERT_EQ(0x11u, g_memory[last + 8]);
    ASSERT(logged("the first at +16352"));
    ASSERT(logged("words 04 differ"));
    ASSERT(logged("abababab"));
    ASSERT(logged("modified in the cache"));
    ASSERT(logged("the test's region at +16352"));
    ASSERT(logged("armed on"));
    // (the watch: the doubleword of the word that differed, stores only, BT set)
    ASSERT(wl_dabr_armed());
    ASSERT_EQ(wl_dabr_value((uintptr_t)(g_cached + last + 8), true, false), wl_dabr_register());
    ASSERT_EQ(((uint32_t)(uintptr_t)(g_cached + last + 8) & ~7u) | WL_DABR_BT | WL_DABR_DW, wl_dabr_register());
    // (the next store to it: the DSI handler's call, the watch off, the access run again)
    ASSERT(wl_dabr_dsi((uint32_t)(uintptr_t)(g_cached + last + 8), WL_DABR_DSISR_MATCH | WL_DABR_DSISR_STORE,
                       0x80123456u));
    ASSERT_EQ(0u, wl_dabr_register());
    g_line_count = 0;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.caught);
    ASSERT(logged("a store by the instruction at 80123456"));
    PASS();
}

// A clean line (a load brought it in): watched for loads too; and the GPU's write landing after the token: not the
// cache's, nothing armed.
TEST a_clean_line_is_watched_for_loads_and_a_late_write_is_not_the_cache(void) {
    WlGxTargetVerifyStats st;

    tv_start(1);
    g_memory[64] ^= 0x40u; // (the GPU wrote line 2 anew, the processor still holds it old, clean)
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.clean);
    ASSERT_EQ(0u, st.modified);
    ASSERT(logged("clean in the cache"));
    ASSERT_EQ(wl_dabr_value((uintptr_t)(g_cached + 64), true, true), wl_dabr_register());
    // (the compare paused the watch: its own loads are not the stray access)
    ASSERT_EQ(0u, st.caught);

    tv_start(1);
    memcpy(g_cached, g_memory, sizeof g_cached);
    g_memory[200] ^= 1u;
    g_late_sync = 2; // (the second wait: the GPU's last bytes land then)
    g_late_at = 200;
    g_late_value = g_cached[200];
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.late);
    ASSERT_EQ(0u, st.armed);
    ASSERT_FALSE(wl_dabr_armed());
    ASSERT(logged("the GPU's write late"));
    PASS();
}

// Without a DSI handler that takes the breakpoint (libogc's would take it as a crash), nothing is armed.
TEST no_watch_without_a_handler(void) {
    WlGxTargetVerifyStats st;

    tv_start(1);
    wl_dabr_set_handler(false);
    g_memory[100] ^= 1u;
    wl_gx_target_be_copy(g_cached, 0, 64, 64, WL_GX_TARGET_COPY_RGBA8, false);
    wl_gx_target_verify_stats(&st);
    ASSERT_EQ(1u, st.with_lines);
    ASSERT_EQ(0u, st.armed);
    ASSERT_EQ(0u, wl_dabr_register());
    ASSERT(logged("no data address breakpoint"));
    PASS();
}

// The owner of a resolve's memory named: the target's surface, size and format.
TEST a_resolve_names_its_target(void) {
    static const int id = 7;
    WlGxTarget a = {&id, g_cached, 64, 64, WL_GX_TEX_RGBA8, 0x02c4a000u, true};

    tv_start(1);
    wl_gx_target_set_back_buffer_size(640, 480);
    wl_gx_target_frame_begun(0x000000FFu);
    g_memory[sizeof g_memory - 1u] ^= 0x80u;
    (void)wl_gx_target_use(&a);
    (void)wl_gx_target_use(NULL); // (resolved: resident, not invalidated, sampled)
    ASSERT(logged("a render target's image (surface 02c4a000, 64x64 RGBA8, 16384 bytes, resident)"));
    PASS();
}

SUITE(gx_reach_suite) {
    RUN_TEST(gx_addresses_of_pointers);
    RUN_TEST(sizes_by_the_hardware);
    RUN_TEST(the_last_tile_fits_one_more_does_not);
    RUN_TEST(the_mip_chain_counts);
    RUN_TEST(ram_edges);
    RUN_TEST(alignment);
    RUN_TEST(a_short_palette_loads_its_whole_region);
    RUN_TEST(a_copy_larger_than_its_target);
    RUN_TEST(the_map_fills);
    RUN_TEST(the_binds_card_30_saw);
    RUN_TEST(the_tally_counts_only_when_armed);
    RUN_TEST(lines_that_differ);
    RUN_TEST(off_costs_nothing);
    RUN_TEST(a_line_kept_across_a_resident_copy_is_found);
    RUN_TEST(one_in_every_and_timeouts);
    RUN_TEST(a_modified_line_is_named_put_back_and_watched);
    RUN_TEST(a_clean_line_is_watched_for_loads_and_a_late_write_is_not_the_cache);
    RUN_TEST(no_watch_without_a_handler);
    RUN_TEST(a_resolve_names_its_target);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(gx_reach_suite);
    GREATEST_MAIN_END();
}
