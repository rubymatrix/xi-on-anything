// SPDX-License-Identifier: MIT
// xbox/d3d8/device: vertex buffers converted once into GX's arrays. A draw nothing of whose vertices the processor
// makes (ffarrays: light.c d3d8_ff_cached's fixed-function draw, its coordinate sets the registers; a vertex program's,
// program.c's d3d8_program_cached, before the xi trim) has GX read v0 and those registers from
// arrays in memory at the draw's 16-bit indices (gx_direct.h, indexed attributes): its vertices are not fetched,
// converted or sent each frame, only its indices. The arrays are the registers as the fetch makes them (vertex.c
// d3d8_fetch_draw), as words in the processor's order (wl_gx_direct_array_words): what the FIFO would have been sent,
// to the bit.
//
// An entry is kept by the draw's vertex count and each register's element (the address of its first vertex, the
// stream's stride, the type): a draw of the same vertices of the same buffer finds it. Its streams' bytes are under
// the runtime's write watch (WlD3d8Memory.watch, as the textures are: texture.c), and a Lock of them (wl_d3d8_invalidate)
// marks it: either at its next draw has its arrays given up and the draw made as before. An entry is first only seen
// (the watch armed, no memory): its arrays are made at its next draw if its bytes did not change in between, so a
// buffer written every frame (a particle system's) costs a watch and no copy; one found changed three times is left
// alone for VBC_RETRY_FRAMES. Without a watch (the guest not paged: the host without a frame limit, tests without
// one) nothing is kept.
//
// Memory: a region of the budget's size (wl_d3d8_set_vbcache, KB), the arrays a heap inside it (wl/platform/mem_heap.h),
// the least recently drawn given up for room: the runtime's vertex arena (WlD3d8Config.vertex_arena, MEM1's 1 MB that
// xbox/gpu's model draws from when it draws, which the textures' arena was made smaller for), else a piece of the
// device's arena taken from its top at the first array when one is free. The textures' arena has no room to spare:
// the test title's a10 fills 15 of its 17 MB, and a 1.5 MB piece kept among the textures had them made 12 times as often;
// sharing its free memory piece by piece instead had every texture that wanted room take the arrays first (4.7k
// arrays made for 49k draws), and a piece at its top was seldom free (918 draws of 49k).
// An array given up is freed into the heap once GX has finished the last frame that drew from it
// (wl_gx_frame_retired: "All the indexed data ... must remain available until the GP has read it", RVL SDK GX.pdf
// 13.6 p145); a new one is written back from the processor's data cache (wl_gpu_buffer_commit_nosync, GX.pdf E.3.2
// p184) and GX's vertex cache invalidated (wl_gx_direct_arrays_changed: its lines are tagged by address). When the
// arena has no room for a texture with every other texture given back (memory.c), the piece itself is given back
// (d3d8_vbcache_evict: retired) and taken again after VBC_RETRY_FRAMES.
// The switch "d3d8vbcacheold" (WL_XB_D3D8VBCACHEOLD=1) keeps the way before; "d3d8vbcachekb" (WL_XB_D3D8VBCACHEKB)
// sets the budget.
//
// vbmem (wave fps9): the test title's d20 and c40 draw more arrays a frame than the 1 MB budget holds (c40 ~1.15 MB, d20 ~1.4 MB
// with approxenv's derived words), and the least recently drawn was found by a scan of every entry at each ask that
// found no room (1.5% of a d20 frame on the Wii). The entries are now in lists, the most recently drawn first (every
// live entry's, and the arrays' of each kind: d3d8_vbcache_find's own order), so the least recently drawn of each is
// its list's last; a frame that found no room for an array with nothing it could give up looks for no larger one of
// its kind again (what can be given up only shrinks as the frame draws). Room beyond the vertex arena (MEM1's, which
// has none to spare) is lent by the device's arena when its textures leave enough free (d20 ~4.9 MB of 17, c40 ~4.2;
// a10 fills it): one piece of D3D8_VBC_LEND_KB taken at a frame short of room when the arena's largest free piece
// holds it and D3D8_LEND_MARGIN_KB more, the arrays a second heap inside it, and given back before any texture is
// (memory.c d3d8_lent_back: its arrays given up, the piece retired until GX is past their last frame), taken again
// only after D3D8_LEND_RETRY_FRAMES (doubled at each give back). "d3d8vbmemold" (WL_XB_D3D8VBMEMOLD=1): the budget
// alone and the scans, as before.
//
// vbroom (wave fps12): the test title draws a buffer in passes of other programs (another register's coordinates, other derived
// words), each pass an entry of its own that kept v0 and the coordinates again: of the register words made, 50-65% were
// a copy of words another entry held (d20 642 of 1121 KB, c40 637 of 981, a30 ~1.1 of 2.1 MB), and the arrays found no
// room (d20 49k draws, a30 27k) for words most of which were there. A rigid entry's register words are now columns
// (v0's x, y, z; a coordinate register's x, y), each GX's array of its own (GX reads every attribute from its own base
// and stride: GX_SetArray), kept once by its element (the first vertex's address, the stride, the type, the vertex
// count) and shared by every entry whose fetch made the same words: a column is taken only when the words the draw
// fetched (after its watch was armed) are its words to the bit, else made anew; the derived normal (the fetched
// register's x, y, z, approxenv's lit walls and spheremap's reflections of one buffer both) a column too, the other
// derived words the entry's own block. A column is freed once no entry reads it and GX is past the last frame that
// drew from it. A narrower GX format for the arrays (s16, u8 with a shift) would give back the same floats for none of
// the test title's columns (NORMSHORT2 is s / 32767, the floats have no common exponent), so the words stay F32.
// Where a frame still wants more than the room (a30's fights), the arrays kept are those that spare the most work for
// their bytes (value_of: vertices times draws a frame times the work a vertex spared, the derived words' 3.5 times the
// registers'), not those drawn first: arrays drawn in this frame or the last are given up for an ask of more than twice
// their value (and not made again for VBC_VALUE_WAIT frames), and arrays with derived words no longer wait for the
// others (approxenv's starvation; with columns they spare the most a byte). The arrays' lent piece is
// D3D8_VBC_LEND_ROOM_KB (d20 and c40 hold theirs in MEM1's 1 MB now, 2 MB of the textures' arena left to them).
// "d3d8vbroomold" (WL_XB_D3D8VBROOMOLD=1): every entry's words its own block, the room as before.
//
// xi vbcroom, vbcdyn, dyntrans (2026-11-23, xi-on-anything's docs/wii.md "Room in the arrays for the crowd"): the
// entries' number set at run time (wl_d3d8_set_vbcache_entries: 2,048 by default, 512 as before), every asked draw
// its buffer's arrays do not give (no entry, first seen, left alone, no room) drawn from the frame's arrays and not
// only one found written (wl_d3d8_set_vbcdyn_old), a gathered draw's block of the frame's arrays given back after its
// draw (wl_d3d8_set_dyntrans_old), and every miss counted by why (WlD3d8DrawStats.vbc_miss, vbc_nomem_why): below.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/endian.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/mem_heap.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    VBC_ENTRIES = 512, // (vbcroom: the entries before; their number now wl_d3d8_set_vbcache_entries's, D3D8_VBC_ENTRIES)
    VBC_BUCKETS = 256, // (... for VBC_ENTRIES: half as many buckets as entries, a power of two)
    VBC_REGS = 12, // v0, a register for each coordinate, those the derived words read (approxenv)
    VBC_NONE = 0xFFFFu,
    VBC_STALE_MAX = 3,      // found changed this many times: left alone for a while
    VBC_RETRY_FRAMES = 120,
    VBC_SKA_REFUSALS = 4,   // (skinarrays2) a skinned buffer's makes refused in a row: left alone for a while
    VBC_PENDING = 256,      // arrays given up that GX may still read (d3d8vbroomold: the ring's size)
    VBC_PENDING_MAX = 512,  // (vbroom) ... the ring's size with columns: more pieces given up, each its own
    // (vbmem) the lists: every live entry's, the arrays' without derived words (or a sphere map's), with them
    VBC_LIST_ALL = 0,
    VBC_LIST_PLAIN,
    VBC_LIST_DERIVED,
    VBC_LISTS,
    VBC_LEND_LOOK = 30, // frames before the arena is looked at again for a piece it had no room for
    VBC_COLS = 1024,      // (vbroom) the columns kept (none free: an entry's words its own block, as before); vbcroom:
                          // at least, twice the entries past VBC_ENTRIES
    VBC_COL_BUCKETS = 256, // (vbcroom: a quarter of the columns)
    VBC_SLOTS = VBC_REGS + 1, // (vbroom) an entry's columns: one a key element's register, and the derived normal
    VBC_VALUE_SCANS = 8,      // (vbroom) scans for arrays of less value a frame
    VBC_VALUE_DROPS = 8,      // (vbroom) ... and arrays given up an ask
    VBC_VALUE_WAIT = 60,      // (vbroom) frames arrays given up for more value are not made again
};

// (vbroom) a register's words of m vertices from one element, an array of GX's of its own (comps words a vertex)
typedef struct VbcCol {
    uint32_t va;       // the key: the element's first vertex ...
    uint16_t m;        // ... the vertex count (below 65536)
    uint16_t stride;   // ... the stream's stride
    uint8_t type;      // ... the element's type
    uint8_t comps;     // ... 3 (v0's x, y, z) or 2 (a coordinate register's x, y)
    uint32_t *words;   // (NULL: the slot free)
    uint32_t gx_frame; // wl_gx_frame_index at the last draw that read it
    uint16_t refs;     // the entries that read it
    uint16_t next;     // its bucket's next (hashed)
    bool hashed;       // found by its key (false: newer words of its key made, kept for the entries that read it)
} VbcCol;

typedef struct VbcKey {
    uint32_t m;
    uint32_t regs;
    struct {
        uint32_t va;     // the element's first vertex
        uint16_t stride;
        uint8_t type, reg;
    } el[VBC_REGS];      // in the registers' order
    D3d8Derived derived; // approxenv: the words made from the vertices too (all 0: none)
    uint32_t skin;       // skinarrays: a palette draw's entry, its program's serial (0: a rigid draw's)
} VbcKey;

typedef struct VbcEntry {
    VbcKey key;
    uint32_t span_va[VBC_REGS], span_bytes[VBC_REGS], stamp[VBC_REGS]; // each stream's bytes under the watch
    D3d8WatchKept kept; // watchask: its "not written" kept (d3d8_watch_kept; gen 0: none)
    uint8_t spans;
    bool live;        // the slot holds an entry
    bool dirty;       // a Lock of its bytes since it was looked at
    uint8_t stale;    // times found changed
    uint16_t next;    // its bucket's next
    uint32_t hash;
    uint32_t *words;  // the arrays (NULL: only seen)
    uint32_t bytes, count;
    uint8_t at[D3D8_REGS];
    uint8_t at_tex[D3D8_STAGES], at_normal, at_color[2]; // approxenv: the derived words' places (0: none)
    uint32_t used;      // the cache's tick at its last draw (the least recently drawn given back first)
    uint32_t used_draw; // WlD3d8Device.draw at its last draw (a draw's own arrays never given back)
    uint32_t used_frame; // WlD3d8Device.frame at its last draw (a frame's arrays not given up for another's room)
    uint32_t gx_frame;  // wl_gx_frame_index at its last draw (retired until GX is past it)
    uint32_t retry;     // (stale) the frame it is looked at again
    uint16_t lprev[2], lnext[2]; // (vbmem) its place in VBC_LIST_ALL [0] and, with arrays, in its kind's list [1]
    uint32_t seen_frame;       // (vbmem) WlD3d8Device.frame at its last look (a frame's entries not given up for another)
    uint8_t refusals;          // (skinarrays2) its skinned makes refused in a row
    // (vbroom) its registers' words as columns (cols: col[i] key.el[i]'s, VBC_NONE none: a register the derived words
    // alone read; col[VBC_REGS] the derived normal's); words then its other derived words' block (own) or v0's column
    bool cols, own;
    uint8_t has; // D3D8_VBC_HAS_*: the derived words it holds
    uint16_t col[VBC_SLOTS];
    uint16_t dr_cur, dr_prev; // (vbroom) its looks (draws) in the frame dr_frame and in the frame before it
    uint32_t dr_frame;
    uint32_t value_wait;      // (vbroom) given up for more value: the frame its arrays may be made again
    uint32_t made_frame;      // (vbroom) the frame its arrays were made (not given up for value in it)
    float c0_lo[3], c0_hi[3]; // (lightheadroom) colour 0's least and most, a fixed-function lit entry's (c0_range)
    float p_lo[3], p_hi[3];   // (xi crowdlit, pointlit) ... and its positions' box (c0_range; p_known: had)
    bool p_known;
    bool changing;            // (dynarrays) found written since its arrays were last made (or since it was seen)
} VbcEntry;

struct D3d8VbCache {
    // (vbcroom) the entries and their buckets (n of them, nb buckets, a power of two: VBC_ENTRIES and VBC_BUCKETS before)
    VbcEntry *e;
    uint16_t *bucket;
    uint32_t n, bmask;
    // (vbcroom) the entries ever live are below n_hi (the scans over every entry stop there); read_draw:
    // WlD3d8Device.draw at the last find that gave an entry's arrays (no entry's used_draw is a later draw's, so the
    // scans for one the draw being made reads skip a draw that read none)
    uint32_t n_hi, read_draw;
    uint32_t tick, budget;
    void *region;           // the vertex arena, or the arena's piece (NULL: none had yet, or given back)
    bool region_arena;      // ... the arena's
    uint32_t region_frame;  // wl_gx_frame_index at the last draw from it
    uint32_t region_retry;  // (none) the device's frame it is asked for again
    WlHeap heap;
    struct VbcPending {
        void *p;
        uint32_t gx_frame;
    } *pending; // a ring, oldest first (pending_cap of it; vbcroom: VBC_PENDING_MAX, or the columns past it)
    uint32_t pending_head, pending_count, pending_cap;
    // approxenv: the device's frame at which arrays without derived words last found no room (starved: one did)
    uint32_t starved_frame;
    bool starved;
    // vbmem: the lists' first (the most recently drawn) and last; the live entries; the frame an array of each kind
    // (0 plain, 1 derived_low) of full_need bytes found no room with nothing to give up; the arena's piece lent (NULL:
    // none), the last GX frame that drew from it, the device's frame it is asked for again and the wait after a give back
    uint16_t head[VBC_LISTS], tail[VBC_LISTS];
    uint32_t live_n;
    uint32_t full_frame[2], full_need[2];
    void *lend;
    uint32_t lend_bytes, lend_frame, lend_retry, lend_wait;
    WlHeap lend_heap;
    // (xi arrayskeep) the share of the finds the arrays served over the last D3D8_SERVE_FRAMES frames (percent), the
    // window's start (the device's frame, its vbc_asked and vbc_draws then); (xi scratch2) an array's make taking the
    // draw's scratch (the region and the lent piece not given back meanwhile)
    uint32_t serve_pct, serve_frame, serve_asked0, serve_draws0, serve_dyn0;
    bool making;
    // (xi arrayskeep's bound) the asks for room refused in this window, the last frame one was, and how many frames in a
    // row have had one (the region and the lent piece given back past D3D8_KEEP_REFUSALS or D3D8_KEEP_REFUSE_RUN)
    uint32_t refused, refused_frame, refused_run, refused_ask;
    // vbroom: the columns, their buckets, and where a free slot was last found
    VbcCol *col;          // (vbcroom: ncol of them, ncb buckets: VBC_COLS and VBC_COL_BUCKETS for VBC_ENTRIES)
    uint16_t *col_bucket;
    uint32_t ncol, cbmask;
    uint32_t col_free, col_live_bytes;
    // vbroom: the bytes the make asking for room takes in all (0: the ask's), the frame's scans for arrays of less
    // value, and the value of the ask that found no room at full_frame (with nothing of less value to give up)
    uint32_t ask_bytes, vscan_frame, vscans;
    uint64_t full_value[2];
    // dynarrays: whether the entry the last look found (entry_look) is one found written, the frame's arrays' ring (NULL:
    // none had yet), its pieces (how many, the bytes of each), their room taken and the last GX frame that drew from
    // each, the piece taken from now, and the GX frame GX's vertex cache was last invalidated at for them; whether no
    // ring could be had (not asked again)
    bool look_changing;
    unsigned look_why; // (vbcroom) why the last look found no entry to draw from (WL_D3D8_VBCMISS_*)
    uint8_t *dyn_block;
    void *dyn_alloc;
    uint32_t dyn_pieces, dyn_piece;
    uint32_t dyn_used[D3D8_DYN_PIECES_MAX], dyn_gx_frame[D3D8_DYN_PIECES_MAX];
    uint32_t dyn_cur, dyn_inval_frame, dyn_bytes;
    bool dyn_inval, dyn_none;
    uint32_t dyn_back_bytes; // (dyntrans: the bytes given back below a KB, WlD3d8DrawStats.dyn_back_kb's)
};

static bool g_vbmem_old; // (the switch d3d8vbmemold: wl_d3d8_set_vbmem_old)

void wl_d3d8_set_vbmem_old(bool on) {
    if (on && !g_vbmem_old) {
        WL_LOG_I(D3D8_TAG, "vertex caches: their budgets alone, the least recently drawn found by a scan (d3d8vbmemold)");
    }
    g_vbmem_old = on;
}

bool d3d8_vbmem_old(void) {
    return g_vbmem_old;
}

// xi (2026-11-23) arrayskeep (device.h wl_d3d8_set_arrays_keep): the region and the lent piece kept for a texture's
// room while the arrays serve at least g_keep_pct percent of the finds they could serve (the last window's, or the one
// under way's once it has D3D8_SERVE_MIN_ASKS: the finds that went to the frame's own arrays, dynarrays' dyn_draws, not
// counted, those are not in the region), but not for a draw's scratch (d3d8_grow: a fetched draw without it is not drawn
// at all) and only a while (keep_refuse's bound: a frame whose textures do not fit with the region keeps asking, and
// then it goes, as before); 0: given back first, as before
static uint32_t g_keep_pct = 30;

void wl_d3d8_set_arrays_keep(uint32_t pct) {
    pct = pct > 100u ? 100u : pct;
    if (pct != g_keep_pct) {
        WL_LOG_I(D3D8_TAG, pct != 0 ? "vertex buffers' arrays kept for a texture's room while they serve %u%% of their draws"
                                    : "vertex buffers' arrays given back first for a texture's room (d3d8arrayskeepold)",
                 (unsigned)pct);
    }
    g_keep_pct = pct;
}

// the window's finds the region could serve: all but those the frame's own arrays drew (dynarrays)
static uint32_t serve_asks(const WlD3d8Device *dev, const D3d8VbCache *c) {
    // (vbcdyn: the frame's arrays of buffers found written alone, as before: the others the region could serve)
    const uint32_t asks = dev->dstats.vbc_asked - c->serve_asked0,
                   dyn = dev->dstats.dyn_why[WL_D3D8_VBCMISS_WRITTEN] - c->serve_dyn0;

    return asks > dyn ? asks - dyn : 0u;
}

static void serve_roll(WlD3d8Device *dev, D3d8VbCache *c) {
    if (dev->frame - c->serve_frame >= (uint32_t)D3D8_SERVE_FRAMES) {
        const uint32_t asks = serve_asks(dev, c), hits = dev->dstats.vbc_draws - c->serve_draws0;

        c->serve_pct = asks >= (uint32_t)D3D8_SERVE_MIN_ASKS && hits <= asks ? (uint32_t)((uint64_t)hits * 100u / asks) : 0u;
        c->serve_frame = dev->frame;
        c->serve_asked0 = dev->dstats.vbc_asked;
        c->serve_draws0 = dev->dstats.vbc_draws;
        c->serve_dyn0 = dev->dstats.dyn_why[WL_D3D8_VBCMISS_WRITTEN];
        c->refused = 0;
    }
}

static bool arrays_serving(WlD3d8Device *dev, D3d8VbCache *c) {
    uint32_t asks, hits;

    if (g_keep_pct == 0) {
        return false;
    }
    serve_roll(dev, c);
    asks = serve_asks(dev, c);
    hits = dev->dstats.vbc_draws - c->serve_draws0;
    return c->serve_pct >= g_keep_pct ||
           (asks >= (uint32_t)D3D8_SERVE_MIN_ASKS && hits <= asks && (uint64_t)hits * 100u >= (uint64_t)g_keep_pct * asks);
}

// whether this ask for room is refused the region (or the lent piece): the arrays serving, the ask not a draw's scratch,
// and the bound not reached (at most D3D8_KEEP_REFUSALS refused a window, and in at most D3D8_KEEP_REFUSE_RUN frames in
// a row; past it the region goes, counted vbc_keep_ended, the run begun again)
static bool keep_refuse(WlD3d8Device *dev, D3d8VbCache *c) {
    bool counted;

    if (dev->memory.asking_scratch || !arrays_serving(dev, c)) {
        return false;
    }
    counted = c->refused != 0 && c->refused_ask == dev->memory.ask_serial; // (the region refused this ask already)
    if (c->refused_frame != dev->frame || c->refused_run == 0) {
        c->refused_run = c->refused_run != 0 && c->refused_frame + 1u == dev->frame ? c->refused_run + 1u : 1u;
        c->refused_frame = dev->frame;
    }
    if (c->refused - (counted ? 1u : 0u) >= (uint32_t)D3D8_KEEP_REFUSALS || c->refused_run > (uint32_t)D3D8_KEEP_REFUSE_RUN) {
        if (dev->dstats.vbc_keep_ended++ == 0) {
            WL_LOG_I(D3D8_TAG, "vertex buffers' arrays: kept for %u asks for room in %u frames, given back after all "
                               "(arrayskeep's bound; logged once)", (unsigned)c->refused, (unsigned)c->refused_run - 1u);
        }
        c->refused_run = 0;
        return false;
    }
    if (!counted) {
        c->refused++;
        c->refused_ask = dev->memory.ask_serial;
    }
    dev->memory.keep_refused = true; // (a texture not made for it is tried again at the next frame: texture.c)
    return true;
}

// glue4 (wave fps12): two keys of one hash compared in place, a word at a time (no call of memcmp, twice a draw), and
// the derived words not compared where neither key has any: entry_look copies them into a key only when their serial is
// not 0 (else all 0, as the memset left them), so two keys of serial 0 hold the same derived words. The same answer as
// the memcmp of the same bytes. The switch d3d8glue4old (wl_d3d8_set_glue4_old): by memcmp, as before.
static bool g_glue4_old;

void wl_d3d8_set_glue4_old(bool on) {
    g_glue4_old = on;
}

_Static_assert(offsetof(VbcKey, el) % 4u == 0 && sizeof(((VbcKey *)0)->el[0]) % 4u == 0 &&
                   offsetof(VbcKey, derived) % 4u == 0 && sizeof(VbcKey) % 4u == 0 &&
                   offsetof(VbcKey, skin) + sizeof(uint32_t) == sizeof(VbcKey),
               "a key compared as words");

static inline uint32_t words_xor(const void *a, const void *b, size_t bytes) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    uint32_t diff = 0;

    for (size_t i = 0; i < bytes; i += 4u) {
        uint32_t x, y;

        memcpy(&x, p + i, sizeof x);
        memcpy(&y, q + i, sizeof y);
        diff |= x ^ y;
    }
    return diff;
}

// (entry_look's one-pass compare: the head and the n elements, then the derived words and the skin)
static inline bool key_same_n(const VbcKey *a, const VbcKey *b, uint32_t n) {
    if (g_glue4_old) {
        return memcmp(a, b, offsetof(VbcKey, el) + n * sizeof a->el[0]) == 0 &&
               memcmp(&a->derived, &b->derived, sizeof *a - offsetof(VbcKey, derived)) == 0;
    }
    if (words_xor(a, b, offsetof(VbcKey, el) + n * sizeof a->el[0]) != 0 || a->skin != b->skin) {
        return false;
    }
    return (a->derived.serial | b->derived.serial) == 0 ||
           words_xor(&a->derived, &b->derived, sizeof a->derived) == 0;
}

static bool g_vbroom_old; // (the switch d3d8vbroomold: wl_d3d8_set_vbroom_old)

void wl_d3d8_set_vbroom_old(bool on) {
    if (on && !g_vbroom_old) {
        WL_LOG_I(D3D8_TAG, "vertex buffers' arrays: every entry's words its own (d3d8vbroomold)");
    }
    g_vbroom_old = on;
}

bool d3d8_vbroom_old(void) {
    return g_vbroom_old;
}

bool d3d8_lend_ok(WlD3d8Device *dev, uint32_t bytes) {
    const uint32_t made = dev->dstats.textures_made - dev->dstats.textures_remade; // (a font cache's copies: no more room)

    if (g_vbmem_old || dev->memory.arena.base == NULL) {
        return false;
    }
    if (made != dev->lend_tex_made) {
        dev->lend_tex_made = made; // (looked at every VBC_LEND_LOOK frames or so: close enough)
        dev->lend_tex_frame = dev->frame;
        return false;
    }
    return dev->frame - dev->lend_tex_frame >= D3D8_LEND_SETTLE_FRAMES &&
           d3d8_arena_largest(&dev->memory.arena) >= bytes + ((uint32_t)D3D8_LEND_MARGIN_KB << 10);
}

bool d3d8_lent_back(WlD3d8Device *dev) {
    return d3d8_fetchcache_lend_back(dev) || d3d8_vbcache_lend_back(dev); // (the inputs' freed at once: first)
}

void wl_d3d8_set_vbcache(WlD3d8Device *dev, uint32_t kb) {
    if (dev == NULL) {
        return;
    }
    if (kb != dev->vbc_kb) {
        WL_LOG_I(D3D8_TAG, kb != 0 ? "vertex buffers kept as GX's arrays: %u KB" : "vertex buffers not kept (d3d8vbcacheold)",
                 (unsigned)kb);
    }
    d3d8_vbcache_free(dev); // (the arrays GX may read retired)
    dev->vbc_kb = kb;
}

bool d3d8_vbcache_on(const WlD3d8Device *dev) {
    return dev->vbc_kb != 0 && dev->cfg.mem.watch != NULL && dev->cfg.mem.written != NULL;
}

// ---- vbcroom (xi, 2026-11-23): the entries' number at run time ----
// The Markets with a crowd of 30 (console c64, c65) draw ~1,200-1,300 asked draws a frame of more distinct buffers than
// the 512 entries hold. vbmem's rule (an entry looked at in this frame or the one before is not given up for a new
// one: entry_look) keeps the entries the frame drew first, the zone's, and every later buffer, the characters', found
// no slot ("slots full", 265-584 a frame) and was fetched. Without an entry nothing finds a character's buffer
// written either, so the frame's arrays (dynarrays) never took one (0 a frame). The entries, their buckets (half as
// many, a power of two), the columns (twice the entries past VBC_ENTRIES, a quarter as many buckets) and the ring of
// pieces given up (half the columns) are now had at the cache's make for wl_d3d8_set_vbcache_entries's number
// (D3D8_VBC_ENTRIES by default): VBC_ENTRIES (512) has the tables of before, to the entry.
static void cache_release(D3d8VbCache *c) {
    free(c->e);
    free(c->bucket);
    free(c->col);
    free(c->col_bucket);
    free(c->pending);
    free(c);
}

static uint32_t entries_of(const WlD3d8Device *dev) {
    return dev->vbc_entries != 0 ? dev->vbc_entries : (uint32_t)D3D8_VBC_ENTRIES;
}

void wl_d3d8_set_vbcache_entries(WlD3d8Device *dev, uint32_t n) {
    if (dev == NULL) {
        return;
    }
    n = n == 0 ? (uint32_t)D3D8_VBC_ENTRIES : n < 64u ? 64u : n > (uint32_t)D3D8_VBC_ENTRIES_MAX ? (uint32_t)D3D8_VBC_ENTRIES_MAX : n;
    if (n != entries_of(dev)) {
        WL_LOG_I(D3D8_TAG, "vertex buffers kept as GX's arrays: %u entries%s", (unsigned)n,
                 n == (uint32_t)VBC_ENTRIES ? " (as before)" : "");
        d3d8_vbcache_free(dev); // (the arrays GX may read retired; made again at the next ask with n entries)
    }
    dev->vbc_entries = n;
    dev->dstats.vbc_entries = dev->vbc != NULL ? dev->vbc->n : n; // (the gauge: the entries had, or to be had)
}

static D3d8VbCache *cache_make(uint32_t n) {
    D3d8VbCache *c = calloc(1, sizeof *c);
    uint32_t nb = 1, ncb = 1, ncol = n <= (uint32_t)VBC_ENTRIES ? (uint32_t)VBC_COLS : 2u * n, pend;

    if (c == NULL) {
        return NULL;
    }
    while (nb < n / 2u) {
        nb <<= 1;
    }
    while (ncb < ncol / 4u) {
        ncb <<= 1;
    }
    pend = ncol / 2u > (uint32_t)VBC_PENDING_MAX ? ncol / 2u : (uint32_t)VBC_PENDING_MAX;
    c->e = calloc(n, sizeof *c->e);
    c->bucket = malloc(nb * sizeof *c->bucket);
    c->col = calloc(ncol, sizeof *c->col);
    c->col_bucket = malloc(ncb * sizeof *c->col_bucket);
    c->pending = calloc(pend, sizeof *c->pending);
    if (c->e == NULL || c->bucket == NULL || c->col == NULL || c->col_bucket == NULL || c->pending == NULL) {
        cache_release(c);
        return NULL;
    }
    c->n = n;
    c->bmask = nb - 1u;
    c->ncol = ncol;
    c->cbmask = ncb - 1u;
    c->pending_cap = g_vbroom_old ? (uint32_t)VBC_PENDING : pend;
    memset(c->bucket, 0xFF, nb * sizeof *c->bucket);
    memset(c->col_bucket, 0xFF, ncb * sizeof *c->col_bucket);
    return c;
}

static D3d8VbCache *cache_get(WlD3d8Device *dev) {
    if (dev->vbc == NULL) {
        D3d8VbCache *c = cache_make(entries_of(dev));

        if (c == NULL && entries_of(dev) > (uint32_t)VBC_ENTRIES) {
            // (vbcroom: no memory for so many entries: as many as before)
            WL_LOG_W(D3D8_TAG, "vertex buffers kept as GX's arrays: no memory for %u entries, %u instead",
                     (unsigned)entries_of(dev), (unsigned)VBC_ENTRIES);
            dev->vbc_entries = VBC_ENTRIES;
            c = cache_make(VBC_ENTRIES);
        }
        if (c == NULL) {
            dev->vbc_kb = 0;
            return NULL;
        }
        dev->dstats.vbc_entries = c->n;
        memset(c->head, 0xFF, sizeof c->head);
        memset(c->tail, 0xFF, sizeof c->tail);
        c->budget = dev->vbc_kb << 10;
        c->region_retry = dev->frame;
        c->full_frame[0] = c->full_frame[1] = dev->frame - 1u;
        c->lend_retry = dev->frame;
        c->lend_wait = D3D8_LEND_RETRY_FRAMES;
        c->serve_frame = dev->frame; // (arrayskeep: the first window from here)
        c->serve_dyn0 = dev->dstats.dyn_why[WL_D3D8_VBCMISS_WRITTEN];
        dev->vbc = c;
    }
    return dev->vbc;
}

static inline bool in_lend(const D3d8VbCache *c, const void *p) {
    return c->lend != NULL && (const uint8_t *)p >= (const uint8_t *)c->lend &&
           (const uint8_t *)p < (const uint8_t *)c->lend + c->lend_bytes;
}

// an array's room: the region's heap, else the lent piece's
static uint32_t *heaps_alloc(D3d8VbCache *c, uint32_t need) {
    uint32_t *w = wl_heap_alloc(&c->heap, need, 32, "vbcache", 0, 0);

    return w != NULL || c->lend == NULL ? w : wl_heap_alloc(&c->lend_heap, need, 32, "vbcache", 0, 0);
}

static void heaps_free(D3d8VbCache *c, void *p) {
    (void)wl_heap_free(in_lend(c, p) ? &c->lend_heap : &c->heap, p);
}

// the arrays given up that GX has finished with freed into the heap (all: GX waited for)
static void pending_release(D3d8VbCache *c, bool all) {
    while (c->pending_count != 0 && (all || wl_gx_frame_retired(c->pending[c->pending_head].gx_frame))) {
        heaps_free(c, c->pending[c->pending_head].p);
        c->pending_head = (c->pending_head + 1u) % c->pending_cap;
        c->pending_count--;
    }
}

// the region had from the arena
static bool region_get(WlD3d8Device *dev, D3d8VbCache *c) {
    if (c->region != NULL) {
        return true;
    }
    if ((int32_t)(dev->frame - c->region_retry) < 0) {
        return false;
    }
    if (dev->cfg.vertex_arena != NULL && dev->cfg.vertex_arena_bytes >= 4096u) {
        c->region = dev->cfg.vertex_arena;
        c->budget = c->budget < dev->cfg.vertex_arena_bytes ? c->budget : dev->cfg.vertex_arena_bytes;
        c->region_arena = false;
    } else {
        // (from the arena's top, above the textures, which are had from its bottom; free memory alone)
        c->region = d3d8_mem_get_free(dev, c->budget, true);
        c->region_arena = true;
        d3d8_mem_set_owner(dev, c->region, WL_D3D8_OWNER_ARRAYS); // (xi texfirst S0: the census's owners)
    }
    if (c->region == NULL) {
        c->region_retry = dev->frame + VBC_RETRY_FRAMES;
        dev->dstats.vbc_nomem++;
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_REGION]++; // (vbcroom: counted where vbc_nomem is)
        return false;
    }
    wl_heap_init(&c->heap, c->region, c->budget, "d3d8 vertex arrays");
    c->region_frame = wl_gx_frame_index();
    return true;
}

static uint32_t key_hash(const VbcKey *k) {
    uint32_t h = 2166136261u, i;

    h = (h ^ k->m) * 16777619u;
    h = (h ^ k->regs) * 16777619u;
    h = (h ^ k->derived.serial ^ (uint32_t)k->derived.stages << 8 ^ (uint32_t)k->derived.colors << 12 ^
         k->derived.ckey[0]) * 16777619u; // (sphere2: the constants' key, 0 for none)
    h = (h ^ k->skin) * 16777619u;
    for (i = 0; i < VBC_REGS; i++) {
        h = (h ^ k->el[i].va) * 16777619u;
        h = (h ^ ((uint32_t)k->el[i].stride << 8 | k->el[i].type)) * 16777619u;
    }
    return h;
}

// (drawoh3) key_hash of a key whose elements from n on are 0, as entry_look makes it: the same hash, each element
// left 0 two of FNV's steps of a 0 word (the hash times the prime twice)
static uint32_t key_hash_n(const VbcKey *k, uint32_t n) {
    uint32_t h = 2166136261u, i;

    h = (h ^ k->m) * 16777619u;
    h = (h ^ k->regs) * 16777619u;
    h = (h ^ k->derived.serial ^ (uint32_t)k->derived.stages << 8 ^ (uint32_t)k->derived.colors << 12 ^
         k->derived.ckey[0]) * 16777619u; // (sphere2: the constants' key, 0 for none)
    h = (h ^ k->skin) * 16777619u;
    for (i = 0; i < n; i++) {
        h = (h ^ k->el[i].va) * 16777619u;
        h = (h ^ ((uint32_t)k->el[i].stride << 8 | k->el[i].type)) * 16777619u;
    }
    for (; i < VBC_REGS; i++) {
        h *= 16777619u * 16777619u;
    }
    return h;
}

static inline bool derived_low(const D3d8Derived *d);

// ---- vbmem: the entries' lists, the most recently drawn first ----
static inline unsigned arrays_list(const VbcEntry *e) {
    return derived_low(&e->key.derived) ? VBC_LIST_DERIVED : VBC_LIST_PLAIN;
}

static void list_unlink(D3d8VbCache *c, VbcEntry *e, unsigned list) {
    const unsigned k = list != VBC_LIST_ALL;
    const uint16_t p = e->lprev[k], n = e->lnext[k];

    if (p != VBC_NONE) {
        c->e[p].lnext[k] = n;
    } else {
        c->head[list] = n;
    }
    if (n != VBC_NONE) {
        c->e[n].lprev[k] = p;
    } else {
        c->tail[list] = p;
    }
}

static void list_push(D3d8VbCache *c, VbcEntry *e, unsigned list) {
    const unsigned k = list != VBC_LIST_ALL;
    const uint16_t self = (uint16_t)(e - c->e), h = c->head[list];

    e->lprev[k] = VBC_NONE;
    e->lnext[k] = h;
    if (h != VBC_NONE) {
        c->e[h].lprev[k] = self;
    } else {
        c->tail[list] = self;
    }
    c->head[list] = self;
}

// the entry looked at by a draw: the most recently drawn of its lists
static void draws_count(const WlD3d8Device *dev, VbcEntry *e);

static void touch(const WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e) {
    draws_count(dev, e);
    e->used = ++c->tick;
    e->seen_frame = dev->frame;
    list_unlink(c, e, VBC_LIST_ALL);
    list_push(c, e, VBC_LIST_ALL);
    if (e->words != NULL) {
        list_unlink(c, e, arrays_list(e));
        list_push(c, e, arrays_list(e));
    }
}

// the least recently drawn of a list not this draw's (with arrays: none this frame or the one before drew from unless
// recent): its last such; an entry with arrays is drawn from at each look (its used_frame in the list's order too)
static VbcEntry *list_least(const WlD3d8Device *dev, D3d8VbCache *c, unsigned list, bool recent) {
    const unsigned k = list != VBC_LIST_ALL;
    uint16_t at;

    for (at = c->tail[list]; at != VBC_NONE; at = c->e[at].lprev[k]) {
        VbcEntry *e = &c->e[at];

        if (e->used_draw != dev->draw) {
            return list == VBC_LIST_ALL || recent || dev->frame - e->used_frame >= 2u ? e : NULL;
        }
    }
    return NULL;
}

// memory given up that GX may read until it is past gx_frame: freed then
static void pending_push(WlD3d8Device *dev, D3d8VbCache *c, void *p, uint32_t gx_frame) {
    if (c->pending_count == c->pending_cap) {
        // (the ring full: GX waited for, every array given up freed)
        (void)d3d8_sync(dev, WL_D3D8_WAIT_VBCACHE);
        pending_release(c, true);
    }
    c->pending[(c->pending_head + c->pending_count) % c->pending_cap].p = p;
    c->pending[(c->pending_head + c->pending_count) % c->pending_cap].gx_frame = gx_frame;
    c->pending_count++;
}

// ---- vbroom: the columns ----
static uint32_t col_hash(uint32_t va, uint32_t m, uint32_t stride, uint32_t type, uint32_t comps) {
    uint32_t h = 2166136261u;

    h = (h ^ va) * 16777619u;
    h = (h ^ (m << 8 | comps)) * 16777619u;
    h = (h ^ (stride << 8 | type)) * 16777619u;
    return h ^ h >> 15;
}

static inline uint32_t col_bytes(const VbcCol *k) {
    return ((uint32_t)k->m * k->comps * (uint32_t)sizeof(uint32_t) + 31u) & ~31u;
}

static void col_unhash(D3d8VbCache *c, uint16_t at) {
    VbcCol *k = &c->col[at];
    uint16_t *link = &c->col_bucket[col_hash(k->va, k->m, k->stride, k->type, k->comps) & c->cbmask];

    while (*link != VBC_NONE && *link != at) {
        link = &c->col[*link].next;
    }
    if (*link == at) {
        *link = k->next;
    }
    k->hashed = false;
}

// the column of the element found by its key (VBC_NONE: none)
static uint16_t col_find(const D3d8VbCache *c, uint32_t va, uint32_t m, uint32_t stride, uint32_t type,
                         uint32_t comps) {
    uint16_t at;

    for (at = c->col_bucket[col_hash(va, m, stride, type, comps) & c->cbmask]; at != VBC_NONE;
         at = c->col[at].next) {
        const VbcCol *k = &c->col[at];

        if (k->va == va && k->m == m && k->stride == stride && k->type == type && k->comps == comps) {
            return at;
        }
    }
    return VBC_NONE;
}

// a free slot for a column's words (VBC_NONE: none), taken by one entry, not yet found by its key
static uint16_t col_take(D3d8VbCache *c, uint32_t *words, const VbcKey *key, uint32_t el, uint32_t comps) {
    uint32_t i;

    for (i = 0; i < c->ncol; i++) {
        const uint32_t at = (c->col_free + i) % c->ncol;
        VbcCol *k = &c->col[at];

        if (k->words == NULL) {
            k->va = key->el[el].va;
            k->m = (uint16_t)key->m;
            k->stride = key->el[el].stride;
            k->type = key->el[el].type;
            k->comps = (uint8_t)comps;
            k->words = words;
            k->gx_frame = 0;
            k->refs = 1;
            k->next = VBC_NONE;
            k->hashed = false;
            c->col_free = (at + 1u) % c->ncol;
            return (uint16_t)at;
        }
    }
    return VBC_NONE;
}

static void col_hash_in(D3d8VbCache *c, uint16_t at) {
    VbcCol *k = &c->col[at];
    uint16_t *b = &c->col_bucket[col_hash(k->va, k->m, k->stride, k->type, k->comps) & c->cbmask];

    k->next = *b;
    *b = at;
    k->hashed = true;
}

// an entry's reference to a column given up: its words freed once no entry reads them and GX is past them
static void col_unref(WlD3d8Device *dev, D3d8VbCache *c, uint16_t at) {
    VbcCol *k = &c->col[at];

    if (k->refs != 0 && --k->refs == 0) {
        if (k->hashed) {
            col_unhash(c, at);
        }
        pending_push(dev, c, k->words, k->gx_frame);
        k->words = NULL;
        c->col_live_bytes -= col_bytes(k);
        dev->dstats.vbr_col_kb = c->col_live_bytes >> 10;
    }
}

// the entry's arrays given up (freed once GX is past the last frame that drew from them), the entry kept (only seen)
static void arrays_drop(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e) {
    if (e->words != NULL) {
        list_unlink(c, e, arrays_list(e));
        if (!e->cols || e->own) {
            pending_push(dev, c, e->words, e->gx_frame);
        }
        if (e->cols) {
            uint32_t i;

            for (i = 0; i < VBC_SLOTS; i++) {
                if (e->col[i] != VBC_NONE) {
                    col_unref(dev, c, e->col[i]);
                    e->col[i] = VBC_NONE;
                }
            }
            e->cols = e->own = false;
        }
        e->words = NULL;
        e->bytes = 0;
        dev->dstats.vbc_dropped++;
    }
}

// whether the entry's arrays are in the lent piece (vbroom: its block or one of its columns)
static bool entry_in_lend(const D3d8VbCache *c, const VbcEntry *e) {
    uint32_t i;

    if (c->lend == NULL || e->words == NULL) {
        return false;
    }
    if (!e->cols || e->own) {
        if (in_lend(c, e->words)) {
            return true;
        }
    }
    for (i = 0; e->cols && i < VBC_SLOTS; i++) {
        if (e->col[i] != VBC_NONE && in_lend(c, c->col[e->col[i]].words)) {
            return true;
        }
    }
    return false;
}

static void entry_drop(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e) {
    uint16_t *link = &c->bucket[e->hash & c->bmask], self = (uint16_t)(e - c->e);

    arrays_drop(dev, c, e);
    while (*link != VBC_NONE && *link != self) {
        link = &c->e[*link].next;
    }
    if (*link == self) {
        *link = e->next;
    }
    list_unlink(c, e, VBC_LIST_ALL);
    c->live_n--;
    e->live = false;
}

// the least recently drawn entry not this draw's (with arrays: those alone, and none this frame or the one before drew
// from: frames that draw more than the budget holds draw the rest as before rather than make arrays at each draw, each
// for another's room, the least recently drawn being the next frame's first; with a 256 KB budget the test title's a10 and d40
// made 23k arrays (159 MB) for 49k draws, 9k (34 MB) sparing this frame's alone), NULL: none
// approxenv: arrays with derived words take only the room the others leave; spheremap: not those of a reflection GX
// makes from the normal (D3d8Derived.spheremap), which spare the processor the most a vertex: as the others
static inline bool derived_low(const D3d8Derived *d) {
    return d->serial != 0 && d->spheremap == 0;
}

// (approxenv, derived: of the entries with derived words alone; recent: arrays this frame or the one before drew too)
static VbcEntry *least_used(WlD3d8Device *dev, D3d8VbCache *c, bool arrays, bool derived, bool recent) {
    VbcEntry *v = NULL;
    uint32_t i;

    if (!g_vbmem_old) {
        // (vbmem: the lists' last, the same entry the scan finds)
        VbcEntry *d, *p;

        if (!arrays) {
            return list_least(dev, c, VBC_LIST_ALL, true);
        }
        d = list_least(dev, c, VBC_LIST_DERIVED, recent);
        if (derived) {
            return d;
        }
        p = list_least(dev, c, VBC_LIST_PLAIN, recent);
        return p == NULL || (d != NULL && d->used < p->used) ? d : p;
    }
    for (i = 0; i < c->n_hi; i++) {
        VbcEntry *e = &c->e[i];

        if (e->live && e->used_draw != dev->draw &&
            (!arrays || (e->words != NULL && (recent || dev->frame - e->used_frame >= 2u))) &&
            (!derived || derived_low(&e->key.derived)) && (v == NULL || e->used < v->used)) {
            v = e;
        }
    }
    return v;
}

// the least recently drawn arrays given up for room in the heap: false when none is. approxenv: arrays with derived
// words (D3d8Derived: more bytes a vertex) take only the room the others leave: for them only another's with derived
// words is given up, and for the others those first
static bool lru_drop(WlD3d8Device *dev, D3d8VbCache *c, bool derived) {
    VbcEntry *e = !g_vbroom_old ? least_used(dev, c, true, false, false) // (vbroom: of either kind, the least recent)
                                : least_used(dev, c, true, true, false);

    e = e == NULL && !derived && g_vbroom_old ? least_used(dev, c, true, false, false) : e;

    if (e == NULL) {
        return false;
    }
    arrays_drop(dev, c, e);
    dev->dstats.vbc_evicted++;
    return true;
}

// every array given up and the region given back to the arena (retired: GX may still read it)
static void region_drop(WlD3d8Device *dev, D3d8VbCache *c) {
    uint32_t i;

    for (i = 0; i < c->n_hi; i++) {
        arrays_drop(dev, c, &c->e[i]);
    }
    c->pending_head = c->pending_count = 0;
    if (c->lend != NULL) {
        d3d8_mem_retire(dev, c->lend, c->lend_frame); // (vbmem: the lent piece, GX may still read it)
        c->lend = NULL;
        dev->dstats.vbc_lent_kb = 0;
    }
    if (c->region != NULL && c->region_arena) {
        d3d8_mem_retire(dev, c->region, c->region_frame);
    } else if (c->region != NULL && !wl_gx_frame_retired(c->region_frame)) {
        (void)d3d8_sync(dev, WL_D3D8_WAIT_VBCACHE); // (the vertex arena written again from its start: GX past every array first)
    }
    c->region = NULL;
}

bool d3d8_vbcache_evict(WlD3d8Device *dev) {
    D3d8VbCache *c = dev->vbc;
    uint32_t i;

    if (c == NULL || c->region == NULL || !c->region_arena || c->making) {
        return false;
    }
    // (vbcroom: only where this draw read an entry's arrays, and only the entries ever live: 2,048 of ~0.5 KB, a data
    // cache miss each, at every ask for a texture's room that reaches here)
    for (i = 0; c->read_draw == dev->draw && i < c->n_hi; i++) {
        if (c->e[i].live && c->e[i].words != NULL && c->e[i].used_draw == dev->draw) {
            return false; // (the draw being made reads from it)
        }
    }
    if (keep_refuse(dev, c)) {
        // (arrayskeep: kept, as a region of their own would be; the ask for room fails)
        if (dev->dstats.vbc_region_kept++ == 0) {
            WL_LOG_I(D3D8_TAG, "vertex buffers' arrays: their region kept for a texture's room, the arrays serving %u%% "
                               "of their draws (arrayskeep; logged once)", (unsigned)c->serve_pct);
        }
        return false;
    }
    region_drop(dev, c);
    c->region_retry = dev->frame + VBC_RETRY_FRAMES;
    c->refused_run = 0;
    dev->dstats.vbc_region_given++;
    return true;
}

static void dyn_free(WlD3d8Device *dev, D3d8VbCache *c);

void d3d8_vbcache_free(WlD3d8Device *dev) {
    d3d8_dlist_free(dev); // (dlist: the draws' display lists, the arrays' draws)
    if (dev->vbc == NULL) {
        return;
    }
    region_drop(dev, dev->vbc);
    dyn_free(dev, dev->vbc); // (dynarrays: the frames' arrays, GX past them)
    cache_release(dev->vbc);
    dev->vbc = NULL;
    dev->dstats.vbc_live = 0; // (vbcroom: the gauge, none live until the cache is made again)
}

void d3d8_vbcache_invalidate(WlD3d8Device *dev, uint32_t va, uint32_t bytes) {
    uint32_t i, s;

    d3d8_dlist_invalidate(dev, va, bytes); // (dlist: a Lock of a draw's indices)
    if (dev->vbc == NULL || bytes == 0) {
        return;
    }
    for (i = 0; i < dev->vbc->n_hi; i++) {
        VbcEntry *e = &dev->vbc->e[i];

        for (s = 0; e->live && s < e->spans; s++) {
            if (va - e->span_va[s] < e->span_bytes[s] || e->span_va[s] - va < bytes) {
                e->dirty = true;
            }
        }
    }
}

// the watch armed over the entry's bytes: false when part of them cannot be watched
static bool watch_arm(WlD3d8Device *dev, VbcEntry *e) {
    const WlD3d8Memory *m = &dev->cfg.mem;
    uint32_t s;

    e->dirty = false;
    e->kept.gen = 0;
    for (s = 0; s < e->spans; s++) {
        e->stamp[s] = m->watch(m->ctx, e->span_va[s], e->span_bytes[s]);
        if (e->stamp[s] == 0) {
            return false;
        }
    }
    return true;
}

static bool written(WlD3d8Device *dev, VbcEntry *e) {
    // (watchask: not asked again while its "not written" is kept)
    return e->dirty || d3d8_watch_spans(dev, e->spans, e->span_va, e->span_bytes, e->stamp, &e->kept);
}

static inline uint32_t f_word(float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    return u;
}

// vbmem: a piece of the arena's free memory lent to the arrays (none while the textures leave too little, looked at
// again after VBC_LEND_LOOK frames; after a give back, after lend_wait): false when none was had now
static bool lend_get(WlD3d8Device *dev, D3d8VbCache *c) {
    const uint32_t bytes = (uint32_t)(g_vbroom_old ? D3D8_VBC_LEND_KB : D3D8_VBC_LEND_ROOM_KB) << 10;

    if (g_vbmem_old || c->lend != NULL || c->region_arena || (int32_t)(dev->frame - c->lend_retry) < 0) {
        return false;
    }
    c->lend_retry = dev->frame + VBC_LEND_LOOK;
    if (!d3d8_lend_ok(dev, bytes) || (c->lend = d3d8_mem_get_free(dev, bytes, true)) == NULL) {
        return false;
    }
    d3d8_mem_set_owner(dev, c->lend, WL_D3D8_OWNER_LENT); // (xi texfirst S0: the census's owners)
    wl_heap_init(&c->lend_heap, c->lend, bytes, "d3d8 vertex arrays (lent)");
    c->lend_bytes = bytes;
    c->lend_frame = wl_gx_frame_index();
    dev->dstats.vbc_lends++;
    dev->dstats.vbc_lent_kb = bytes >> 10;
    return true;
}

bool d3d8_vbcache_lend_back(WlD3d8Device *dev) {
    D3d8VbCache *c = dev->vbc;
    uint32_t i, kept;

    if (c == NULL || c->lend == NULL || c->making) {
        return false;
    }
    for (i = 0; c->read_draw == dev->draw && i < c->n_hi; i++) { // (vbcroom: as d3d8_vbcache_evict's)
        if (c->e[i].live && entry_in_lend(c, &c->e[i]) && c->e[i].used_draw == dev->draw) {
            return false; // (the draw being made reads from it)
        }
    }
    // (arrayskeep: the textures give room first; once none is left (memory.c's last ask, asking_last) the piece is kept
    // as the region is, keep_refuse, and only that refusal counted: the ask then fails)
    if (!dev->memory.asking_last ? arrays_serving(dev, c) : keep_refuse(dev, c)) {
        dev->dstats.vbc_lend_kept += dev->memory.asking_last ? 1u : 0u;
        return false;
    }
    for (i = 0; i < c->n_hi; i++) {
        VbcEntry *e = &c->e[i];

        if (e->live && e->cols && entry_in_lend(c, e)) {
            arrays_drop(dev, c, e); // (vbroom: its columns given up, those in the piece taken off the ring below)
        } else if (e->live && in_lend(c, e->words)) {
            // (given up with the piece, retired whole below)
            list_unlink(c, e, arrays_list(e));
            e->words = NULL;
            e->bytes = 0;
            dev->dstats.vbc_dropped++;
        }
    }
    for (i = 0, kept = 0; i < c->pending_count; i++) {
        const uint32_t from = (c->pending_head + i) % c->pending_cap;

        if (!in_lend(c, c->pending[from].p)) {
            c->pending[(c->pending_head + kept++) % c->pending_cap] = c->pending[from];
        }
    }
    c->pending_count = kept;
    d3d8_mem_retire(dev, c->lend, c->lend_frame);
    c->lend = NULL;
    c->lend_retry = dev->frame + c->lend_wait;
    c->lend_wait = c->lend_wait * 2u < D3D8_LEND_RETRY_MAX ? c->lend_wait * 2u : D3D8_LEND_RETRY_MAX;
    dev->dstats.vbc_lent_back++;
    dev->dstats.vbc_lent_kb = 0;
    return true;
}

// ---- vbroom: the arrays' value ----
// The work an entry's arrays spare the processor a frame for each byte they alone hold: their vertices times the draws
// of the frame before (looks: draws_count) times the work a vertex spared, over the bytes given back if they were
// given up (its own block and the columns no other entry reads). The work a vertex (the vsh bench on ppc-be under the
// still watch, a 432-vertex draw, the processor's against the arrays'): a rigid draw's words 77.2k against 10.0k
// instructions (155 a vertex), a lit wall's with a sphere map's direction (derived words) 250.0k against 14.1k (546),
// a skinned draw's 107.8k against 30.0k (180): weights 2, 7, 2. Arrays drawn every frame are given up for those of
// more than twice their value (not those made in this frame); a buffer not drawn in the frame before has none to give.
static void draws_count(const WlD3d8Device *dev, VbcEntry *e) {
    if (e->dr_frame != dev->frame) {
        e->dr_prev = e->dr_frame + 1u == dev->frame ? e->dr_cur : 0u;
        e->dr_cur = 0;
        e->dr_frame = dev->frame;
    }
    e->dr_cur = (uint16_t)(e->dr_cur + (e->dr_cur != 0xFFFFu ? 1u : 0u));
}

static uint32_t own_bytes(const D3d8VbCache *c, const VbcEntry *e) {
    uint32_t b, s;

    if (!e->cols) {
        return e->bytes;
    }
    b = e->own ? (e->key.m * e->count * (uint32_t)sizeof(uint32_t) + 31u) & ~31u : 0u;
    for (s = 0; s < VBC_SLOTS; s++) {
        b += e->col[s] != VBC_NONE && c->col[e->col[s]].refs == 1u ? col_bytes(&c->col[e->col[s]]) : 0u;
    }
    return b;
}

// (value_of's numerator: the value before its division by the bytes)
static uint64_t value_num(const WlD3d8Device *dev, const VbcEntry *e) {
    const uint32_t prev = e->dr_frame == dev->frame ? e->dr_prev : e->dr_frame + 1u == dev->frame ? e->dr_cur : 0u;
    const uint32_t draws = e->dr_frame == dev->frame && e->dr_cur > prev ? e->dr_cur : prev;

    // (ffarrays: a fixed-function draw's 5, its vertices' fetch, coordinates and words spared, ~358 instructions a vertex:
    // bench_d3d8_fetch's two static draws on ppc-be, Release, against d3d8ffarraysold)
    return (uint64_t)e->key.m * draws * (e->key.derived.ff ? 5u : e->key.derived.serial != 0 ? 7u : 2u) << 12;
}

static uint64_t value_of(const WlD3d8Device *dev, const VbcEntry *e, uint32_t bytes) {
    return bytes == 0 ? UINT64_MAX : value_num(dev, e) / bytes;
}

// gxmat (wave fps13): whether value_of(dev, e, bytes) (bytes not 0) is below `bound`, and then *v the value, with no
// 64-bit division (__udivdi3, a loop of ~100 instructions on the 32-bit PowerPC) for an entry that is not: for whole
// numbers floor(N / b) < B exactly when N < B b, a product that fits in 64 bits while B < 2^32 (the bounds value_room
// scans with: half an asking entry's value). The same answer and value; the switch d3d8gxmatold (gx_shadow.h
// wl_gx_shadow_gxmat_old) divides each, as before.

static inline bool value_below(const WlD3d8Device *dev, const VbcEntry *e, uint32_t bytes, uint64_t bound, uint64_t *v) {
    if (!wl_gx_shadow_gxmat_old && bound >> 32 == 0) {
        const uint64_t num = value_num(dev, e);

        if (num >= bound * bytes) {
            return false;
        }
        *v = num / bytes;
        return true;
    }
    *v = value_of(dev, e, bytes);
    return *v < bound;
}

// arrays of less than half the asking entry's value given up (recent ones: freed once GX is past them, the room had
// at a later frame), the least valued first; the room had now, NULL when none is
static uint32_t *value_room(WlD3d8Device *dev, D3d8VbCache *c, const VbcEntry *e, uint32_t need, uint64_t ev) {
    uint32_t given = 0, n = 0, l;
    uint16_t at;

    if (c->vscan_frame != dev->frame) {
        c->vscan_frame = dev->frame;
        c->vscans = 0;
    }
    while (given < need && n < VBC_VALUE_DROPS && c->vscans < VBC_VALUE_SCANS) {
        VbcEntry *best = NULL;
        uint64_t bv = ev / 2u;
        uint32_t bx = 0;

        c->vscans++;
        for (l = VBC_LIST_PLAIN; l <= VBC_LIST_DERIVED; l++) {
            for (at = c->tail[l]; at != VBC_NONE; at = c->e[at].lprev[1]) {
                VbcEntry *d = &c->e[at];
                const uint32_t x =
                    d != e && d->used_draw != dev->draw && d->made_frame != dev->frame ? own_bytes(c, d) : 0u;
                uint64_t v;

                if (x != 0 && value_below(dev, d, x, bv, &v)) {
                    best = d;
                    bv = v;
                    bx = x;
                }
            }
        }
        if (best == NULL) {
            break;
        }
        given += bx;
        best->value_wait = dev->frame + VBC_VALUE_WAIT; // (not made again in the room it gave: no back and forth)
        arrays_drop(dev, c, best);
        dev->dstats.vbc_evicted++;
        dev->dstats.vbr_value_drops++;
        n++;
    }
    if (n == 0) {
        return NULL;
    }
    pending_release(c, false);
    return heaps_alloc(c, need);
}

// room of `need` bytes for the entry's arrays: the region's heap, the arena's piece lent, the least recently drawn
// arrays given up; NULL (counted, the frame's and the entry's waits noted) when none is had
static uint32_t *arrays_room(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, uint32_t need) {
    const D3d8Derived *dv = &e->key.derived;
    const unsigned kind = derived_low(dv) && g_vbroom_old ? 1u : 0u; // (vbroom: one kind)
    const uint64_t ev = g_vbroom_old ? 0u : value_of(dev, e, c->ask_bytes != 0 ? c->ask_bytes : need);
    uint32_t *w;

    if (need + WL_HEAP_GRANULE > c->budget) {
        e->stale = VBC_STALE_MAX; // (more than the budget: looked at again after a while)
        e->retry = dev->frame + VBC_RETRY_FRAMES;
        dev->dstats.vbc_nomem++;
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_BIG]++;
        return NULL;
    }
    if (c->region == NULL && (int32_t)(dev->frame - c->region_retry) < 0) {
        // (vbcroom: the region asked again only later, given back for a texture's room or none had: not vbc_nomem's)
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_LATER]++;
        return NULL;
    }
    if (!region_get(dev, c)) {
        return NULL; // (vbc_nomem and its why counted there)
    }
    if (!g_vbroom_old && (int32_t)(dev->frame - e->value_wait) < 0) {
        dev->dstats.vbc_nomem++; // (vbroom: given up for arrays of more value a while ago)
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_WAIT]++;
        return NULL;
    }
    if (g_vbroom_old && derived_low(dv) && c->starved && dev->frame - c->starved_frame < VBC_RETRY_FRAMES) {
        // (approxenv: no arrays with derived words while others lately found no room)
        dev->dstats.vbc_nomem++;
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_STARVED]++;
        return NULL;
    }
    if (!g_vbmem_old && c->full_frame[kind] == dev->frame && need >= c->full_need[kind] &&
        (g_vbroom_old || ev <= c->full_value[kind])) {
        // (vbmem: this frame found no room for as much with nothing to give up; vbroom: for as much of as much value)
        dev->dstats.vbc_nomem++;
        dev->dstats.vbc_full_skips++;
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_SKIP]++;
        return NULL;
    }
    pending_release(c, false);
    // (the least recently drawn given up until it fits: freed once GX is past them, a frame or two on; vbmem: the
    // arena's piece lent first when it has one to spare)
    w = heaps_alloc(c, need);
    if (w == NULL && lend_get(dev, c)) {
        w = heaps_alloc(c, need);
    }
    while (w == NULL && lru_drop(dev, c, derived_low(dv))) {
        pending_release(c, false);
        w = heaps_alloc(c, need);
    }
    if (w == NULL && !g_vbroom_old) {
        w = value_room(dev, c, e, need, ev); // (vbroom: arrays of less value given up, no kind put first)
    } else if (w == NULL && !derived_low(dv)) {
        // (approxenv: arrays without derived words not made for want of room give up those with them, recent ones
        // too, as many bytes as they need: freed once GX is past them, made at a later draw; and none with derived
        // words made for VBC_RETRY_FRAMES)
        uint32_t given = 0;
        VbcEntry *d;

        c->starved = true;
        c->starved_frame = dev->frame;
        while (given < need && (d = least_used(dev, c, true, true, true)) != NULL) {
            given += d->bytes;
            arrays_drop(dev, c, d);
            dev->dstats.vbc_evicted++;
        }
        pending_release(c, false);
        w = heaps_alloc(c, need);
    }
    if (w == NULL) {
        if (c->full_frame[kind] != dev->frame || need < c->full_need[kind]) {
            c->full_frame[kind] = dev->frame;
            c->full_need[kind] = need;
            c->full_value[kind] = ev;
        } else if (need == c->full_need[kind] && ev > c->full_value[kind]) {
            c->full_value[kind] = ev;
        }
        dev->dstats.vbc_nomem++;
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_ROOM]++;
        return NULL;
    }
    return w;
}

// (vbroom) what a columns' make holds until it is done: each column's (held: a reference taken), the blocks made and
// not yet GX's (made[s] a new column's, own the derived words')
typedef struct VbrMake {
    uint16_t col[VBC_SLOTS];
    uint32_t *made[VBC_SLOTS];
    uint32_t *own;
} VbrMake;

static void make_undo(WlD3d8Device *dev, D3d8VbCache *c, VbrMake *mk) {
    uint32_t s;

    for (s = 0; s < VBC_SLOTS; s++) {
        if (mk->made[s] != NULL) {
            heaps_free(c, mk->made[s]); // (never GX's; its slot free again)
            c->col[mk->col[s]].words = NULL;
            c->col[mk->col[s]].refs = 0;
            mk->made[s] = NULL;
        } else if (mk->col[s] != VBC_NONE) {
            col_unref(dev, c, mk->col[s]); // (the reference held given up: GX's, freed once GX is past it)
        }
        mk->col[s] = VBC_NONE;
    }
    if (mk->own != NULL) {
        heaps_free(c, mk->own);
        mk->own = NULL;
    }
}

// (vbroom) room for column s, of element el's words, and a slot for it, taken by the make (false: none: mk undone)
static bool make_col(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, VbrMake *mk, uint32_t s, uint32_t el,
                     uint32_t comps) {
    const uint32_t bytes = (e->key.m * comps * (uint32_t)sizeof(uint32_t) + 31u) & ~31u;
    uint32_t *w = arrays_room(dev, c, e, bytes);

    if (w == NULL) {
        make_undo(dev, c, mk);
        return false;
    }
    mk->col[s] = col_take(c, w, &e->key, el, comps);
    if (mk->col[s] == VBC_NONE) {
        dev->dstats.vbc_nomem_why[WL_D3D8_VBCNOMEM_COLS]++; // (vbcroom: every column's slot taken; not vbc_nomem's)
        heaps_free(c, w);
        make_undo(dev, c, mk);
        return false;
    }
    mk->made[s] = w;
    return true;
}

// lightheadroom: a fixed-function lit entry's colour 0 (vcolit's material: the DIFFUSE register its derived words hold)
// least and most in each component over its m vertices fetched (light.c d3d8_ff_known: GX's lights at half exact for
// them or not); 0 and 1 for any other entry
static void c0_range(VbcEntry *e, const float (*in)[D3D8_REGS][4]) {
    const D3d8Derived *dv = &e->key.derived;
    uint32_t v, j;

    for (j = 0; j < 3u; j++) {
        e->c0_lo[j] = 0.0f;
        e->c0_hi[j] = 1.0f;
    }
    e->p_known = false;
    if (dv->ff && dv->lit && e->key.m != 0) {
        // (xi crowdlit, pointlit: the positions' box of a lit entry, a point light's distance from the draw: light.c)
        for (j = 0; j < 3u; j++) {
            e->p_lo[j] = e->p_hi[j] = in[0][D3D8_VSDE_POSITION][j];
        }
        for (v = 1; v < e->key.m; v++) {
            for (j = 0; j < 3u; j++) {
                const float x = in[v][D3D8_VSDE_POSITION][j];

                e->p_lo[j] = x < e->p_lo[j] ? x : e->p_lo[j];
                e->p_hi[j] = x > e->p_hi[j] ? x : e->p_hi[j];
            }
        }
        e->p_known = true;
    }
    if (!dv->ff || !dv->lit || (dv->colors & 1u) == 0 || e->key.m == 0) {
        return;
    }
    for (j = 0; j < 3u; j++) {
        e->c0_lo[j] = in[0][D3D8_VSDE_DIFFUSE][j];
        e->c0_hi[j] = in[0][D3D8_VSDE_DIFFUSE][j];
    }
    for (v = 1; v < e->key.m; v++) {
        for (j = 0; j < 3u; j++) {
            const float x = in[v][D3D8_VSDE_DIFFUSE][j];

            e->c0_lo[j] = x < e->c0_lo[j] ? x : e->c0_lo[j];
            e->c0_hi[j] = x > e->c0_hi[j] ? x : e->c0_hi[j];
        }
    }
}

// (vbroom) the entry's arrays as columns: each register's words (v0's x, y, z, a coordinate register's x, y) and the
// derived normal (the fetched register's x, y, z: d3d8_ff_derive's, GX reads the column) the column of
// its element another entry made of the same words, or a new one; the other derived words its own block. false: not
// made (no room, a column's slot, the fetch, a derived word refused), nothing held
static bool make_cols(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, const D3d8Decl *decl, uint32_t lo) {
    static uint32_t none[4]; // (derive's words with none of its own: the normal checked alone)
    const VbcKey *k = &e->key;
    const D3d8Derived *dv = &k->derived;
    const float (*in)[D3D8_REGS][4] = (const float (*)[D3D8_REGS][4])dev->inputs;
    const bool normal = dv->lit || (dv->spheremap & 1u);
    uint32_t count = 0, need = 0, made = 0, s, v, j, n;
    uint8_t comps[VBC_SLOTS], el[VBC_SLOTS], reg[VBC_SLOTS];
    VbrMake mk;

    for (n = 0; n < VBC_REGS && k->el[n].stride != 0; n++) {
    }
    // (the derived words' places in the entry's own block, as arrays_make's after the registers', the normal aside)
    memset(e->at, 0, sizeof e->at);
    memset(e->at_tex, 0, sizeof e->at_tex);
    memset(e->at_color, 0, sizeof e->at_color);
    e->at_normal = 0;
    for (s = 0; s < 2u; s++) {
        if (dv->colors >> s & 1u) {
            e->at_color[s] = (uint8_t)count++;
        }
    }
    for (s = 0; s < D3D8_STAGES; s++) {
        if (dv->stages >> s & 1u) {
            e->at_tex[s] = (uint8_t)count;
            count += 2u;
        }
    }
    // (the columns: slot s < n element s's register, slot VBC_REGS the normal's; each found by its element's key with
    // a reference held, the derived words' block and the columns not found made room for)
    memset(&mk, 0, sizeof mk);
    memset(mk.col, 0xFF, sizeof mk.col);
    memset(comps, 0, sizeof comps);
    memset(el, 0, sizeof el);
    memset(reg, 0, sizeof reg);
    for (s = 0; s < n; s++) {
        el[s] = (uint8_t)s;
        reg[s] = k->el[s].reg;
        comps[s] = reg[s] == 0 ? 3u : (k->regs >> reg[s] & 1u) ? 2u : 0u; // (0: a register the derived words alone read)
        if (normal && reg[s] == dv->normal) {
            el[VBC_REGS] = (uint8_t)s;
            reg[VBC_REGS] = reg[s];
            comps[VBC_REGS] = 3u;
        }
    }
    if (normal && comps[VBC_REGS] == 0) {
        return false; // (the normal's register not among the key's elements: never so, the key's are those fetched)
    }
    c->ask_bytes = count != 0 ? (k->m * count * (uint32_t)sizeof(uint32_t) + 31u) & ~31u : 0u;
    for (s = 0; s < VBC_SLOTS; s++) {
        if (comps[s] != 0) {
            mk.col[s] = col_find(c, k->el[el[s]].va, k->m, k->el[el[s]].stride, k->el[el[s]].type, comps[s]);
            if (mk.col[s] != VBC_NONE) {
                c->col[mk.col[s]].refs++;
            } else {
                c->ask_bytes += (k->m * comps[s] * (uint32_t)sizeof(uint32_t) + 31u) & ~31u; // (the asking value's)
            }
        }
    }
    if (count != 0) {
        need = (k->m * count * (uint32_t)sizeof(uint32_t) + 31u) & ~31u;
        mk.own = arrays_room(dev, c, e, need);
        if (mk.own == NULL) {
            make_undo(dev, c, &mk);
            return false;
        }
    }
    for (s = 0; s < VBC_SLOTS; s++) {
        if (comps[s] != 0 && mk.col[s] == VBC_NONE && !make_col(dev, c, e, &mk, s, el[s], comps[s])) {
            return false;
        }
    }
    if (!watch_arm(dev, e) ||
        !d3d8_fetch_draw(dev, decl, lo, k->m, NULL, k->m, 0, 0, k->regs | dv->regs, dev->inputs)) {
        make_undo(dev, c, &mk);
        return false;
    }
    // (a column found is taken only when its words are this fetch's, the watch armed before it: else newer words of
    // its element, made into a column of their own, the old one kept for those that read it)
    for (s = 0; s < VBC_SLOTS; s++) {
        const unsigned r = reg[s];

        if (comps[s] != 0 && mk.made[s] == NULL) {
            const uint32_t *w = c->col[mk.col[s]].words;
            bool same = true;

            for (v = 0; v < k->m && same; v++, w += comps[s]) {
                for (j = 0; j < comps[s]; j++) {
                    same = same && w[j] == f_word(in[v][r][j]);
                }
            }
            if (same) {
                dev->dstats.vbr_col_shared++;
                continue;
            }
            dev->dstats.vbr_col_newer++;
            if (c->col[mk.col[s]].hashed) {
                col_unhash(c, mk.col[s]);
            }
            col_unref(dev, c, mk.col[s]);
            mk.col[s] = VBC_NONE;
            if (!make_col(dev, c, e, &mk, s, el[s], comps[s])) {
                return false;
            }
        }
        if (mk.made[s] != NULL) {
            uint32_t *w = mk.made[s];

            for (v = 0; v < k->m; v++, w += comps[s]) {
                for (j = 0; j < comps[s]; j++) {
                    w[j] = f_word(in[v][r][j]);
                }
            }
        }
    }
    if (dv->serial != 0 && !d3d8_ff_derive(dev, dv, k->m, mk.own != NULL ? mk.own : none, count,
                                                 normal ? (uint8_t)D3D8_AT_NONE : 0u, e->at_color)) {
        // (a normal not of unit length, or no room: the draw made as before, looked at again after a while)
        make_undo(dev, c, &mk);
        e->stale = VBC_STALE_MAX;
        e->retry = dev->frame + VBC_RETRY_FRAMES;
        return false;
    }
    c0_range(e, in);
    // (in memory before GX reads it; its address may be in GX's vertex cache from arrays given up)
    if (mk.own != NULL) {
        wl_gpu_buffer_commit_nosync(mk.own, need);
    }
    for (s = 0; s < VBC_SLOTS; s++) {
        e->col[s] = mk.col[s];
        if (mk.made[s] != NULL) {
            const uint32_t bytes = col_bytes(&c->col[mk.col[s]]);

            wl_gpu_buffer_commit_nosync(mk.made[s], bytes);
            col_hash_in(c, mk.col[s]);
            made += bytes;
            c->col_live_bytes += bytes;
            dev->dstats.vbr_col_made++;
        }
    }
    dev->dstats.vbr_col_kb = c->col_live_bytes >> 10;
    wl_gx_direct_arrays_changed();
    e->has = (uint8_t)((normal ? D3D8_VBC_HAS_NORMAL : 0u) | (dv->colors & 3u) * D3D8_VBC_HAS_COLOR0 |
                       (dv->stages & 15u) * D3D8_VBC_HAS_TEX0);
    e->cols = true;
    e->own = mk.own != NULL;
    e->words = mk.own != NULL ? mk.own : c->col[e->col[0]].words;
    e->bytes = need + made;
    e->count = count;
    list_push(c, e, arrays_list(e)); // (looked at by this draw: the most recently drawn)
    e->made_frame = dev->frame;
    dev->dstats.vbc_made++;
    dev->dstats.vbc_made_kb += (need + made) >> 10;
    dev->dstats.vbc_used_kb = (uint32_t)((c->heap.used + (c->lend != NULL ? c->lend_heap.used : 0u)) >> 10);
    dev->dstats.vbc_peak_kb = dev->dstats.vbc_used_kb > dev->dstats.vbc_peak_kb ? dev->dstats.vbc_used_kb
                                                                                : dev->dstats.vbc_peak_kb;
    return true;
}

static bool arrays_make_cols(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, const D3d8Decl *decl, uint32_t lo) {
    const bool ok = make_cols(dev, c, e, decl, lo);

    c->ask_bytes = 0;
    return ok;
}

static bool arrays_make_now(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, const D3d8Decl *decl, uint32_t lo);

// the entry's arrays made from the m vertices fetched (the watch armed first: a store from here on is seen); (xi
// scratch2) the fetch's scratch had first where the draw did not take it (draw.c), the region and the lent piece not
// given back for it meanwhile (c->making)
static bool arrays_make(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, const D3d8Decl *decl, uint32_t lo) {
    if (dev->inputs == NULL || dev->verts == NULL || dev->inputs_cap < e->key.m || dev->verts_cap < e->key.m) {
        bool ok;

        c->making = true;
        ok = d3d8_draw_scratch(dev, e->key.m);
        c->making = false;
        if (!ok) {
            return false;
        }
    }
    return arrays_make_now(dev, c, e, decl, lo);
}

static bool arrays_make_now(WlD3d8Device *dev, D3d8VbCache *c, VbcEntry *e, const D3d8Decl *decl, uint32_t lo) {
    const VbcKey *k = &e->key;
    const D3d8Derived *dv = &k->derived;
    uint32_t count = 3, r, i, need, *w;
    const float (*in)[D3D8_REGS][4] = (const float (*)[D3D8_REGS][4])dev->inputs;

    if (!g_vbroom_old && k->m < 65536u && k->el[0].reg == 0 && (k->regs & 1u) != 0) {
        return arrays_make_cols(dev, c, e, decl, lo); // (vbroom)
    }
    memset(e->at, 0, sizeof e->at);
    for (r = 1; r < D3D8_REGS; r++) {
        if (k->regs >> r & 1u) {
            e->at[r] = (uint8_t)count;
            count += 2u;
        }
    }
    // (approxenv: the derived words after the registers': the normal, the colours, the coordinates)
    memset(e->at_tex, 0, sizeof e->at_tex);
    memset(e->at_color, 0, sizeof e->at_color);
    e->at_normal = 0;
    if (dv->lit || (dv->spheremap & 1u)) { // (spheremap: the normal GX's texgen reads too)
        e->at_normal = (uint8_t)count;
        count += 3u;
    }
    for (i = 0; i < 2u; i++) {
        if (dv->colors >> i & 1u) {
            e->at_color[i] = (uint8_t)count++;
        }
    }
    for (i = 0; i < D3D8_STAGES; i++) {
        if (dv->stages >> i & 1u) {
            e->at_tex[i] = (uint8_t)count;
            count += 2u;
        }
    }
    need = (k->m * count * (uint32_t)sizeof(uint32_t) + 31u) & ~31u;
    w = arrays_room(dev, c, e, need);
    if (w == NULL) {
        return false;
    }
    if (!watch_arm(dev, e) ||
        !d3d8_fetch_draw(dev, decl, lo, k->m, NULL, k->m, 0, 0, k->regs | dv->regs, dev->inputs)) {
        heaps_free(c, w); // (never GX's)
        return false;
    }
    for (i = 0; i < k->m; i++) {
        uint32_t *v = w + (size_t)i * count;

        v[0] = f_word(in[i][D3D8_VSDE_POSITION][0]);
        v[1] = f_word(in[i][D3D8_VSDE_POSITION][1]);
        v[2] = f_word(in[i][D3D8_VSDE_POSITION][2]);
    }
    for (r = 1; r < D3D8_REGS; r++) {
        if (e->at[r] != 0) {
            uint32_t *v = w + e->at[r];

            for (i = 0; i < k->m; i++, v += count) {
                v[0] = f_word(in[i][r][0]);
                v[1] = f_word(in[i][r][1]);
            }
        }
    }
    if (dv->serial != 0 && !d3d8_ff_derive(dev, dv, k->m, w, count, e->at_normal, e->at_color)) {
        // (a normal not of unit length, or no room: the draw made as before, looked at again after a while)
        heaps_free(c, w); // (never GX's)
        e->stale = VBC_STALE_MAX;
        e->retry = dev->frame + VBC_RETRY_FRAMES;
        return false;
    }
    c0_range(e, in);
    // (in memory before GX reads it; its address may be in GX's vertex cache from arrays given up)
    wl_gpu_buffer_commit_nosync(w, need);
    wl_gx_direct_arrays_changed();
    e->words = w;
    e->bytes = need;
    e->count = count;
    e->has = (uint8_t)(e->at_normal != 0 ? D3D8_VBC_HAS_NORMAL : 0u);
    for (i = 0; i < 2u; i++) {
        e->has |= e->at_color[i] != 0 ? (uint8_t)(D3D8_VBC_HAS_COLOR0 << i) : 0u;
    }
    for (i = 0; i < D3D8_STAGES; i++) {
        e->has |= e->at_tex[i] != 0 ? (uint8_t)(D3D8_VBC_HAS_TEX0 << i) : 0u;
    }
    list_push(c, e, arrays_list(e)); // (looked at by this draw: the most recently drawn)
    e->made_frame = dev->frame;
    dev->dstats.vbc_made++;
    dev->dstats.vbc_made_kb += need >> 10;
    dev->dstats.vbc_used_kb = (uint32_t)((c->heap.used + (c->lend != NULL ? c->lend_heap.used : 0u)) >> 10);
    dev->dstats.vbc_peak_kb = dev->dstats.vbc_used_kb > dev->dstats.vbc_peak_kb ? dev->dstats.vbc_used_kb
                                                                                : dev->dstats.vbc_peak_kb;
    return true;
}

// The entry of the draw's key looked at (a rigid draw's, or skinarrays' with its program's serial `skin`): NULL when
// the draw is made as before (first seen, changed, left alone a while, no entry for it); else its entry, unchanged
// since it was seen or made, its arrays made or not (words NULL)
static VbcEntry *entry_look(WlD3d8Device *dev, D3d8VbCache *c, const D3d8Decl *decl, uint32_t lo, uint32_t m,
                            uint32_t regs, const D3d8Derived *derived, uint32_t skin) {
    VbcKey key;
    VbcEntry *e = NULL;
    uint32_t span_va[VBC_REGS], span_bytes[VBC_REGS], streams[VBC_REGS], spans = 0, n = 0, r, i, h, want, given = 0;
    uint8_t el_of[D3D8_REGS];
    const bool one_pass = !d3d8_drawoh3_old();
    uint16_t at;

    memset(&key, 0, sizeof key);
    key.m = m;
    key.regs = regs;
    key.skin = skin;
    if (derived != NULL && derived->serial != 0) {
        key.derived = *derived;
    }
    want = (regs | key.derived.regs) & ((1u << D3D8_REGS) - 1u);
    if (one_pass) {
        // (drawoh3: each register's element found in one pass over the declaration, the later of two as below)
        for (i = 0; i < decl->count && i < D3D8_DECL_MAX; i++) {
            const unsigned reg = decl->el[i].reg;

            if (reg < D3D8_REGS) {
                el_of[reg] = (uint8_t)i;
                given |= 1u << reg;
            }
        }
    }
    for (r = 0; want >> r != 0; r++) {
        int el = -1;
        uint32_t s, va, stride;
        uint64_t first;

        if (!(want >> r & 1u)) {
            continue;
        }
        if (one_pass) {
            el = (given >> r & 1u) ? (int)el_of[r] : -1;
        } else {
            for (i = 0; i < decl->count; i++) {
                el = decl->el[i].reg == r ? (int)i : el; // (a register given twice: the later one's, as the fetch's)
            }
        }
        if (el < 0 || n == VBC_REGS) {
            return NULL;
        }
        s = decl->el[el].stream;
        va = dev->stream[s].va;
        stride = dev->stream[s].stride;
        first = (uint64_t)va + (uint64_t)lo * stride;
        if (va == 0 || stride == 0 || stride > 0xFFFFu || first + (uint64_t)m * stride > 0x100000000ull) {
            return NULL;
        }
        key.el[n].va = (uint32_t)first + decl->el[el].offset;
        key.el[n].stride = (uint16_t)stride;
        key.el[n].type = decl->el[el].type;
        key.el[n].reg = (uint8_t)r;
        n++;
        // (each stream's vertices once under the watch)
        for (i = 0; i < spans && streams[i] != s; i++) {
        }
        if (i == spans) {
            streams[spans] = s;
            span_va[spans] = (uint32_t)first;
            span_bytes[spans] = m * stride;
            spans++;
        }
    }
    h = one_pass ? key_hash_n(&key, n) : key_hash(&key);
    for (at = c->bucket[h & c->bmask]; at != VBC_NONE; at = c->e[at].next) {
        // (drawoh3: the bytes that may differ alone: two keys of the same registers have their n elements, those after
        // 0 in both)
        if (c->e[at].hash == h &&
            (one_pass ? key_same_n(&c->e[at].key, &key, n) : memcmp(&c->e[at].key, &key, sizeof key) == 0)) {
            e = &c->e[at];
            break;
        }
    }
    if (e == NULL) {
        // (first seen: the watch armed, nothing made; vbcroom: the live entries are always the first live_n, an entry
        // given up only for another at once, so the first free one is live_n's: not looked for from 0 past every live
        // one, 2,048 entries ~0.5 KB apart, a data cache miss each, at every new buffer while they fill)
        for (i = !g_vbmem_old ? c->live_n : 0u; i < c->n && c->e[i].live; i++) {
        }
        e = i < c->n ? &c->e[i] : least_used(dev, c, false, false, false);
        if (e == NULL) {
            dev->dstats.vbc_slots_none++; // (vbcroom: none to give up, every one the draw's: not vbc_slots_full's)
            c->look_why = WL_D3D8_VBCMISS_SLOTS;
            return NULL;
        }
        if (!g_vbmem_old && e->live && dev->frame - e->seen_frame < 2u) {
            // (vbmem: every entry looked at this frame or the one before: none given up for this one, which is drawn
            // as before; a frame of more buffers than entries kept the same ones rather than each for another's)
            // (vbcroom: counted by whether the least recently looked at was this frame's: more buffers in one frame
            // than entries, or the frame before's: in two)
            dev->dstats.vbc_slots_full++;
            dev->dstats.vbc_slots_now += e->seen_frame == dev->frame ? 1u : 0u;
            c->look_why = WL_D3D8_VBCMISS_SLOTS;
            return NULL;
        }
        if (e->live) {
            entry_drop(dev, c, e);
            dev->dstats.vbc_replaced++; // (vbcroom: an entry given up for a new buffer's)
        }
        memset(e, 0, sizeof *e);
        e->key = key;
        e->hash = h;
        e->spans = (uint8_t)spans;
        memcpy(e->span_va, span_va, spans * sizeof *span_va);
        memcpy(e->span_bytes, span_bytes, spans * sizeof *span_bytes);
        e->live = true;
        e->next = c->bucket[h & c->bmask];
        c->bucket[h & c->bmask] = (uint16_t)(e - c->e);
        e->used = ++c->tick;
        e->seen_frame = dev->frame;
        draws_count(dev, e);
        list_push(c, e, VBC_LIST_ALL);
        c->live_n++;
        c->n_hi = (uint32_t)(e - c->e) >= c->n_hi ? (uint32_t)(e - c->e) + 1u : c->n_hi;
        if (!watch_arm(dev, e)) {
            e->stale = VBC_STALE_MAX; // (not watched: looked at again after a while)
            e->retry = dev->frame + VBC_RETRY_FRAMES;
            dev->dstats.vbc_unwatched++; // (vbcroom: a buffer the watch does not follow, a dynamic one)
        }
        dev->dstats.vbc_seen += skin == 0 ? 1u : 0u;
        dev->dstats.ska_seen += skin != 0 ? 1u : 0u;
        dev->dstats.vbc_live = c->live_n;
        c->look_why = WL_D3D8_VBCMISS_FIRST;
        return NULL;
    }
    touch(dev, c, e);
    c->look_changing = e->changing; // (dynarrays: a buffer found written, left alone or looked at again)
    if (e->stale >= VBC_STALE_MAX) {
        // (vbcroom: a buffer found written, else one left alone for another cause: not watched, its arrays refused)
        c->look_why = e->changing ? WL_D3D8_VBCMISS_WRITTEN : WL_D3D8_VBCMISS_STALE;
        if ((int32_t)(dev->frame - e->retry) < 0) {
            dev->dstats.vbc_stale_skips++;
            return NULL;
        }
        e->stale = 0;
        dev->dstats.vbc_unwatched += watch_arm(dev, e) ? 0u : 1u; // (vbcroom: counted; found written at its next look)
        return NULL;
    }
    if (written(dev, e)) {
        // (changed since it was seen or made: its arrays given up, seen again from now)
        arrays_drop(dev, c, e);
        e->stale++;
        e->retry = dev->frame + VBC_RETRY_FRAMES;
        dev->dstats.vbc_changed++;
        e->changing = true;
        c->look_changing = true;
        c->look_why = WL_D3D8_VBCMISS_WRITTEN;
        if (!watch_arm(dev, e)) {
            e->stale = VBC_STALE_MAX;
            dev->dstats.vbc_unwatched++;
        }
        return NULL;
    }
    return e;
}

// ---- vbcdyn (xi, 2026-11-23): every asked draw the buffer's arrays do not give drawn from the frame's arrays ----
// dynarrays took only a draw whose buffer the watch found written (a character's, skinned by the game every frame).
// A draw whose buffer has no entry (slots full), was first seen in this frame, was left alone a while for another
// cause, or whose arrays found no room (the budget's 1.5 MB full in the crowd) was fetched and sent as before, every
// frame it was so. Such a draw is now drawn from arrays made for the frame as well (d3d8_vbcache_dynamic, from the
// guest's bytes as they are now: the same words its own arrays would hold, so the same picture as the fetched one).
// "d3d8vbcdynold" (wl_d3d8_set_vbcdyn_old): a buffer found written alone, as before. Every asked draw not drawn from
// its buffer's arrays is counted by why (WlD3d8DrawStats.vbc_miss, WL_D3D8_VBCMISS_*), and those of them the frame's
// arrays drew (dyn_why).
static bool g_vbcdyn_old;

void wl_d3d8_set_vbcdyn_old(bool on) {
    if (on != g_vbcdyn_old) {
        WL_LOG_I(D3D8_TAG, on ? "the frame's arrays for buffers found written alone, as before (d3d8vbcdynold)"
                              : "the frame's arrays for every asked draw the buffer's arrays do not give (vbcdyn)");
    }
    g_vbcdyn_old = on;
}

const char *wl_d3d8_vbc_miss_name(unsigned why) {
    static const char *const names[WL_D3D8_VBCMISS_COUNT] = {"written", "first", "slots", "stale", "unmade", "other"};

    return why < (unsigned)WL_D3D8_VBCMISS_COUNT ? names[why] : "?";
}

const char *wl_d3d8_vbc_nomem_name(unsigned why) {
    static const char *const names[WL_D3D8_VBCNOMEM_COUNT] = {"big",     "region", "wait",  "skip",
                                                               "room",    "starved", "later", "cols"};

    return why < (unsigned)WL_D3D8_VBCNOMEM_COUNT ? names[why] : "?";
}

// (a find that gave no arrays: counted by why; the draw's arrays may be made for the frame where it was a buffer found
// written, or (vbcdyn) for any cause; false, d3d8_vbcache_find's)
static bool vbc_missed(WlD3d8Device *dev, unsigned why, D3d8VbcArrays *out) {
    dev->dstats.vbc_miss[why]++;
    out->miss = (uint8_t)why;
    out->changing = why == WL_D3D8_VBCMISS_WRITTEN || !g_vbcdyn_old;
    return false;
}

bool d3d8_vbcache_find(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t regs,
                       const D3d8Derived *derived, D3d8VbcArrays *out) {
    D3d8VbCache *c;
    VbcEntry *e;

    out->changing = false;
    out->dyn_defer = false;
    out->miss = WL_D3D8_VBCMISS_NONE;
    out->col_color[0] = out->col_color[1] = NULL; // (dyncolour: the frame's arrays' alone)
    if (!d3d8_vbcache_on(dev) || m == 0 || m > 65536u || (c = cache_get(dev)) == NULL) {
        return false;
    }
    serve_roll(dev, c); // (arrayskeep: the window's share, before this find is counted)
    dev->dstats.vbc_asked++;
    c->look_changing = false;
    c->look_why = WL_D3D8_VBCMISS_OTHER; // (vbcroom: a key not had, entry_look's first returns)
    e = entry_look(dev, c, decl, lo, m, regs, derived, 0);
    if (e == NULL) {
        // (dynarrays: written at its frames, the draw's arrays made for the frame; vbcdyn: or not, for any cause)
        return vbc_missed(dev, c->look_changing ? WL_D3D8_VBCMISS_WRITTEN : c->look_why, out);
    }
    if (e->words == NULL && !arrays_make(dev, c, e, decl, lo)) {
        return vbc_missed(dev, WL_D3D8_VBCMISS_NOMEM, out);
    }
    e->changing = false; // (dynarrays: its arrays made, from vertices unchanged since the last draw)
    e->used_draw = dev->draw;
    c->read_draw = dev->draw; // (vbcroom: evict's and lend_back's scans)
    e->used_frame = dev->frame;
    e->gx_frame = wl_gx_frame_index();
    c->region_frame = e->gx_frame;
    if (!e->cols) {
        if (in_lend(c, e->words)) {
            c->lend_frame = e->gx_frame;
        }
        memset(out->cols, 0, sizeof out->cols);
        out->col_normal = NULL;
    } else {
        // (vbroom: each column read by this draw's frame; register r's its own array)
        uint32_t i;

        if (entry_in_lend(c, e)) {
            c->lend_frame = e->gx_frame;
        }
        memset(out->cols, 0, sizeof out->cols);
        for (i = 0; i < VBC_REGS; i++) {
            if (e->col[i] != VBC_NONE) {
                VbcCol *k = &c->col[e->col[i]];
                const unsigned r = e->key.el[i].reg;

                k->gx_frame = e->gx_frame;
                out->cols[r] = k->words;
                out->col_stride[r] = (uint8_t)(k->comps * sizeof(uint32_t));
            }
        }
        out->col_normal = NULL;
        if (e->col[VBC_REGS] != VBC_NONE) {
            c->col[e->col[VBC_REGS]].gx_frame = e->gx_frame;
            out->col_normal = c->col[e->col[VBC_REGS]].words;
        }
    }
    out->words = e->words;
    out->count = e->count;
    out->has = e->has;
    memcpy(out->at, e->at, sizeof out->at);
    memcpy(out->at_tex, e->at_tex, sizeof out->at_tex);
    memcpy(out->at_color, e->at_color, sizeof out->at_color);
    out->at_normal = e->at_normal;
    memcpy(out->c0_lo, e->c0_lo, sizeof out->c0_lo);
    memcpy(out->c0_hi, e->c0_hi, sizeof out->c0_hi);
    memcpy(out->p_lo, e->p_lo, sizeof out->p_lo);
    memcpy(out->p_hi, e->p_hi, sizeof out->p_hi);
    out->p_known = e->p_known;
    out->slot = (uint16_t)(e - c->e);
    if (e->key.derived.serial != 0 && !e->key.derived.ff) { // (ffarrays: counted as the fixed function's, draw.c)
        dev->dstats.env_draws++;
        dev->dstats.env_vertices += m;
        dev->dstats.env_lit += e->key.derived.lit;
        dev->dstats.sm_draws += e->key.derived.spheremap != 0 ? 1u : 0u; // (spheremap: program.c)
        dev->dstats.sm_vertices += e->key.derived.spheremap != 0 ? m : 0u;
    }
    dev->dstats.vbc_draws++;
    dev->dstats.vbc_vertices += m;
    dev->dstats.vbc_live = c->live_n;
    return true;
}

void d3d8_vbcache_give_up(WlD3d8Device *dev, const D3d8VbcArrays *a, uint32_t m) {
    D3d8VbCache *c = dev->vbc;
    VbcEntry *e;

    if (c == NULL || a->slot >= c->n || !(e = &c->e[a->slot])->live) {
        return;
    }
    // (GX never drew from them: given back once past the frame find marked; the entry looked at again after a while,
    // when the lights may be others)
    arrays_drop(dev, c, e);
    e->stale = VBC_STALE_MAX;
    e->retry = dev->frame + VBC_RETRY_FRAMES;
    dev->dstats.vbc_draws--;
    dev->dstats.vbc_vertices -= m;
}

void d3d8_vbcache_arrays(WlD3d8Device *dev, const D3d8VbcArrays *a) {
    const D3d8ProgramWords *pw = &dev->words;
    uint32_t stride = a->count * (uint32_t)sizeof(uint32_t), n;

    if (a->cols[0] != NULL) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, a->cols[0], a->col_stride[0]); // (vbroom: v0's column)
    } else {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, a->words, stride);
    }
    for (n = 0; n < D3D8_STAGES; n++) {
        if (pw->sent & (1u << n)) {
            // (a coordinate made into the arrays at its own place, approxenv's, a program's: none now; else its texgen's
            // register, a fixed-function stage's its coordinate set's: light.c d3d8_ff_cached)
            const unsigned r = D3D8_VSDE_TEXCOORD0 + (dev->tss[n][WL_D3D8_TSS_TEXCOORDINDEX] & 3u);

            if (!(a->has & (D3D8_VBC_HAS_TEX0 << n)) && r < D3D8_REGS && a->cols[r] != NULL) {
                wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, a->cols[r], a->col_stride[r]);
            } else {
                const uint32_t at = (a->has & (D3D8_VBC_HAS_TEX0 << n)) ? a->at_tex[n] : a->at[r];

                wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0 + n, a->words + at, stride);
            }
        }
    }
    if (a->col_normal != NULL) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, a->col_normal, 3u * (uint32_t)sizeof(uint32_t)); // (vbroom)
    } else if (a->has & D3D8_VBC_HAS_NORMAL) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, a->words + a->at_normal, stride);
    }
    for (n = 0; n < 2u; n++) {
        if ((a->has & (D3D8_VBC_HAS_COLOR0 << n)) && a->col_color[n] != NULL) {
            wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_COLOR0 + n, a->col_color[n], (uint32_t)sizeof(uint32_t));
        } else if (a->has & (D3D8_VBC_HAS_COLOR0 << n)) {
            wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_COLOR0 + n, a->words + a->at_color[n], stride);
        }
    }
}

// (skinarrays, wave fps10: a skinned vertex program's buffer's arrays, drawn beside each vertex's matrix byte, were
// here: xi trim, no vertex programs; the switch d3d8skinarraysold with them)

// gxmat (wave fps13): the switch d3d8gxmatold (device.h): GX's matrices and projection, the display lists' stores and
// the divisions above (value_below, program.c d3d8_skin_sample) as before
void wl_d3d8_set_gxmat_old(bool on) {
    wl_gx_shadow_set_gxmat_old(on);
}

// ---- dynarrays: a buffer written at every frame drawn from arrays made for the frame --------------------------------
// A fixed-function draw ffarrays would draw from its buffer's arrays (light.c d3d8_ff_cached) whose buffer the write
// watch finds written at every frame (a title's skinned characters: xi-on-anything's, their positions and normals
// rewritten by the processor, the indices not) had its arrays given up (entry_look: changed, then left alone), and each
// of its references made into a GX vertex and sent: a lit draw's from a structure (draw.c gx_vertex, the texture
// coordinates by d3d8_ff_texcoord), an unlit one's words copied at every reference. Such a draw's m vertices, fetched as
// before, are now converted once into the words the buffer's arrays would hold (v0, each coordinate register, the
// normal GX lights by, each colour's word: make_cols's and d3d8_ff_derive's, to the bit) in a block of a ring GX
// reads, and drawn as an array draw: its indices sent (emit_index), or its indices' display list called when they did
// not change (dlist.c), the arrays' addresses set before (gx_direct.h: a coordinate's array sent before the call).
// Memory: a ring of D3D8_DYN_KB (malloc'd at the first such draw, as dlist.c's region; a title without one has none),
// in D3D8_DYN_PIECES pieces taken in turn: a frame's blocks laid one after another, a piece taken again only once GX is
// past the last frame that drew from it (wl_gx_frame_retired: the frames overlap, device.c; GX.pdf 13.6 p145), never
// waited for: a draw that finds no piece free is made as before. Its words are written back from the data cache
// (wl_gpu_buffer_commit_nosync, the sync paid before the indices or the call: gx_direct_wii.c) and GX's vertex cache
// invalidated once a GX frame (its lines tagged by address: a piece's addresses were an earlier frame's).
// "d3d8dynarraysold" (WL_XB_D3D8DYNARRAYSOLD=1): every such vertex fetched, made and sent, as before.
static bool g_dynarrays_old; // (the switch d3d8dynarraysold: wl_d3d8_set_dynarrays_old)
static bool g_dyntrans_old;  // (dyntrans, below: wl_d3d8_set_dyntrans_old)
static uint32_t g_dyn_kb = D3D8_DYN_KB; // (the ring's KB: wl_d3d8_set_dynarrays_kb)

void wl_d3d8_set_dynarrays_old(bool on) {
    if (on && !g_dynarrays_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws of buffers written at every frame: every vertex fetched, made and sent "
                           "(d3d8dynarraysold)");
    }
    g_dynarrays_old = on;
}

bool d3d8_dynarrays_old(void) {
    return g_dynarrays_old;
}

void wl_d3d8_set_dynarrays_kb(uint32_t kb) {
    kb = kb == 0 ? (uint32_t)D3D8_DYN_KB : kb < 64u ? 64u : kb > 65536u ? 65536u : kb;
    if (kb != g_dyn_kb) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws of buffers written at every frame: a ring of %u KB for their arrays "
                           "(d3d8dynkb)", (unsigned)kb);
    }
    g_dyn_kb = kb;
}

// ---- dyncolour: switches that look into the frame's arrays' wrong colours on the console (device.h) ---------------
// xi-on-anything's characters and props from the frame's arrays bright yellow, or purple and pink, on a real Wii alone
// (their shapes right, Dolphin right, d3d8dynarraysold right; the static arrays, whose colours and normal are columns,
// right). Each switch separates one cause: colour 0 or the normal marked as made (dyn_probe, dyn_normal_probe: what GX
// reads of them, and from where), the colours, normal or coordinates as columns as the static arrays have them
// (dyn_columns: the interleaved rows' attributes past v0; its bit 3 the rows padded to whole 32-byte lines, no
// attribute moved: a row's stride itself), no vertex-cache invalidate of dyn_room's (dyn_noinval), no display list
// (dyn_nolist). Off: a load and a branch a draw.
static bool g_dyn_probe, g_dyn_nprobe, g_dyn_noinval, g_dyn_nolist;
// (bit 0 the colours, bit 1 the normal, bit 2 the coordinate sets: columns; bit 3 the rows padded to 32 bytes)
static unsigned g_dyn_cols;

void wl_d3d8_set_dyn_probe(bool on) {
    if (on != g_dyn_probe) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: colour 0 marked (green at even GX frames, blue at odd; red never), the "
                           "material register red for their draws lit by the vertex's colour: %s (dynprobe)",
                 on ? "on" : "off");
    }
    g_dyn_probe = on;
}

void wl_d3d8_set_dyn_normal_probe(bool on) {
    if (on != g_dyn_nprobe) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: the normal (0, 1, 0) at even GX frames, (0, -1, 0) at odd: %s (dynnprobe)",
                 on ? "on" : "off");
    }
    g_dyn_nprobe = on;
}

void wl_d3d8_set_dyn_columns(unsigned mask) {
    mask &= 15u;
    if (mask != g_dyn_cols) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: as columns%s%s%s%s%s (dyncols=%u)", mask & 1u ? " colours" : "",
                 mask & 2u ? " normal" : "", mask & 4u ? " coordinates" : "", (mask & 7u) == 0 ? " none" : "",
                 mask & 8u ? ", the rows padded to 32 bytes" : "", (unsigned)mask);
    }
    g_dyn_cols = mask;
}

void wl_d3d8_set_dyn_noinval(bool on) {
    if (on != g_dyn_noinval) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: GX's vertex cache not invalidated at the frame's first: %s (dynnoinval)",
                 on ? "on" : "off");
    }
    g_dyn_noinval = on;
}

void wl_d3d8_set_dyn_nolist(bool on) {
    if (on != g_dyn_nolist) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: their draws' indices sent, no display list: %s (dynnolist)",
                 on ? "on" : "off");
    }
    g_dyn_nolist = on;
}

// ---- dynlit: the GX-lit draws of the frame's arrays sent as direct vertices (device.h) -------------------------------
// Console run c36 (2026-11-22): with the classes rotated by frame, the chick right in every frame whose GX-lit draws
// were sent at each vertex (classes neither and unlit, 280 of 280 each) and wrong in nearly every frame whose GX-lit
// draws read the frame's arrays by index (lit 0 of 280, both 1, both with no list 19), Dolphin right throughout; the
// same state logged for both ways (dyndlog), the arrays' sole difference GX's indexed reads of the position, the
// coordinates and the normal. Such a draw's vertices are now its arrays' words gathered by the processor at each index
// and sent as words (wl_gx_direct_vertices_gather: what GX took from the arrays, to the bit), no array read by GX, no
// display list; the conversion into the ring kept. Off: a load and a branch a GX-lit draw from the frame's arrays.
static bool g_dynlit_old, g_dynlit_normal;

void wl_d3d8_set_dynlit_old(bool on) {
    if (on != g_dynlit_old) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: their GX-lit draws read by GX by index%s (dynlitold)",
                 on ? ", as before" : " no more: their words sent at each vertex");
    }
    g_dynlit_old = on;
}

void wl_d3d8_set_dynlit_normal(bool on) {
    if (on != g_dynlit_normal) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: their GX-lit draws' normal sent at each vertex, the rest by index: %s "
                           "(dynlitnrm)", on ? "on" : "off");
    }
    g_dynlit_normal = on;
}

unsigned d3d8_dynlit(void) {
    return g_dynlit_old ? D3D8_DYNLIT_OLD : g_dynlit_normal ? D3D8_DYNLIT_NORMAL : D3D8_DYNLIT_DIRECT;
}

// ---- dynarms: arms rotated by GX frame for the frame's arrays' draws, and their lighting's log (device.h) -------------
// The colour fault's corrected run (2026-11-22): the NPC models' lit colours wrong on the console alone, the player's
// right. Each arm changes how a draw from the frame's arrays is sent (draw.c), the GX frame's arm one of a rotation (the
// base, nothing changed, first unless WL_D3D8_DYN_ARM_NOBASE; then each arm asked for, lowest bit first), so that one
// console run shows each beside the base. Off: a load and a branch a draw from the frame's arrays.
static unsigned g_dyn_arms;
static uint8_t g_dyn_arm_list[6], g_dyn_arm_n;
static bool g_dyn_log;
// (the log's frame: the device's frame being logged, and the first that may be logged next)
static uint32_t g_dyn_log_this = UINT32_MAX, g_dyn_log_next;

void wl_d3d8_set_dyn_arms(unsigned mask) {
    static const char *const names[] = {"resend", "presync", "xfflush", "nprobe", "lights0"};
    char line[160];
    int n = 0;
    unsigned k;

    mask &= WL_D3D8_DYN_ARM_ALL | WL_D3D8_DYN_ARM_NOBASE;
    g_dyn_arm_n = 0;
    if (!(mask & WL_D3D8_DYN_ARM_NOBASE)) {
        g_dyn_arm_list[g_dyn_arm_n++] = 0;
    }
    line[0] = '\0';
    for (k = 0; k < 5u; k++) {
        if (mask & (1u << k)) {
            g_dyn_arm_list[g_dyn_arm_n++] = (uint8_t)(1u << k);
            n += snprintf(line + n, sizeof line - (size_t)n, " %u:%s", (unsigned)(1u << k), names[k]);
        }
    }
    if ((mask & WL_D3D8_DYN_ARM_ALL) == 0) {
        g_dyn_arm_n = 0; // (no arm asked for: off, NOBASE or not)
        mask = 0;
    }
    if (mask != g_dyn_arms) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: arms%s%s, the GX frame g's arm the rotation's (g %% %u)th, GX frame now %u "
                           "(dynarms=%u)",
                 mask == 0 ? " off" : line, (mask & WL_D3D8_DYN_ARM_NOBASE) || mask == 0 ? "" : " after the base (0)",
                 (unsigned)g_dyn_arm_n, (unsigned)wl_gx_frame_index(), (unsigned)mask);
    }
    g_dyn_arms = mask;
}

unsigned wl_d3d8_dyn_arm(void) {
    return g_dyn_arm_n == 0 ? 0u : g_dyn_arm_list[wl_gx_frame_index() % g_dyn_arm_n];
}

bool d3d8_dyn_arms_on(void) {
    return g_dyn_arm_n != 0;
}

void wl_d3d8_set_dyn_log(bool on) {
    if (on != g_dyn_log) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: their draws' lighting logged every 30 frames (the arms' base frames): %s, "
                           "GX frame now %u (dynlog)",
                 on ? "on" : "off", (unsigned)wl_gx_frame_index());
        g_dyn_log_this = UINT32_MAX;
        g_dyn_log_next = 0;
    }
    g_dyn_log = on;
}

bool d3d8_dyn_log_on(void) {
    return g_dyn_log;
}

// whether the device's frame `frame` is logged: the first frame with a draw from the frame's arrays 30 or more frames
// past the last logged, one of the arms' base frames when the rotation has them (each logged frame the same arm else:
// 30 frames apart)
bool d3d8_dyn_log_frame(uint32_t frame) {
    if (!g_dyn_log || frame == g_dyn_log_this) {
        return g_dyn_log;
    }
    if (frame < g_dyn_log_next || (g_dyn_arm_n != 0 && g_dyn_arm_list[0] == 0 && wl_d3d8_dyn_arm() != 0)) {
        return false;
    }
    g_dyn_log_this = frame;
    g_dyn_log_next = frame + 30u;
    return true;
}

bool d3d8_dyn_probe(void) {
    return g_dyn_probe;
}

bool d3d8_dyn_nolist(void) {
    return g_dyn_nolist;
}

// ---- dynclass: the classes of draws taken from the frame's arrays, and their focused log (device.h) ----------------
// The chick (xi-on-anything's chocobo NPC) wrong on the console in nearly every frame with dynarrays on, right with
// d3d8dynarraysold; light- and normal-independent, so its unlit passes as suspect as its lit ones. Each draw asks for
// its class (draw.c, a load and a branch where a draw would be made from the frame's arrays), so a run can rotate it.
static unsigned g_dyn_class = WL_D3D8_DYN_CLASS_DEFAULT;
static const uint8_t g_dyn_class_rot[WL_D3D8_DYN_CLASS_ROTATION] = {
    WL_D3D8_DYN_CLASS_DEFAULT, WL_D3D8_DYN_CLASS_LIT, WL_D3D8_DYN_CLASS_UNLIT, 0u,
    WL_D3D8_DYN_CLASS_DEFAULT | WL_D3D8_DYN_CLASS_NOLIST};
// (the focused log: one frame in g_dd_every, 0 off; the device's frame being logged, the first that may be logged next)
static uint32_t g_dd_every, g_dd_this = UINT32_MAX, g_dd_next;

void wl_d3d8_set_dyn_class(unsigned mask) {
    mask &= 15u;
    if (mask != g_dyn_class) {
        if (mask & WL_D3D8_DYN_CLASS_ROTATE) {
            WL_LOG_I(D3D8_TAG, "frame's arrays: the classes taken rotated by GX frame (g %% %u: 3 both, 1 lit, 2 "
                               "unlit, 0 neither, 7 both with no list), GX frame now %u (dynclass=%u)",
                     (unsigned)WL_D3D8_DYN_CLASS_ROTATION, (unsigned)wl_gx_frame_index(), mask);
        } else {
            WL_LOG_I(D3D8_TAG, "frame's arrays: taken for%s%s%s%s, the others fetched and sent at each vertex, GX "
                               "frame now %u (dynclass=%u)",
                     mask & WL_D3D8_DYN_CLASS_LIT ? " GX-lit draws" : "",
                     mask & WL_D3D8_DYN_CLASS_UNLIT ? " unlit draws" : "",
                     (mask & 3u) == 0 ? " no draw" : "", mask & WL_D3D8_DYN_CLASS_NOLIST ? ", no display list" : "",
                     (unsigned)wl_gx_frame_index(), mask);
        }
    }
    g_dyn_class = mask;
}

unsigned wl_d3d8_dyn_class(void) {
    return (g_dyn_class & WL_D3D8_DYN_CLASS_ROTATE) ? g_dyn_class_rot[wl_gx_frame_index() % WL_D3D8_DYN_CLASS_ROTATION]
                                                    : g_dyn_class;
}

bool d3d8_dyn_class_takes(bool gx_lit) {
    return g_dyn_class == WL_D3D8_DYN_CLASS_DEFAULT ||
           (wl_d3d8_dyn_class() & (gx_lit ? WL_D3D8_DYN_CLASS_LIT : WL_D3D8_DYN_CLASS_UNLIT)) != 0;
}

void wl_d3d8_set_dyn_dlog(uint32_t every) {
    // (the lines held so far written first: a step that turns it off at a logged frame's present loses none)
    d3d8_dyn_dlog_end(NULL);
    if (every != 0 && !d3d8_dyn_dlog_hold(true)) {
        WL_LOG_W(D3D8_TAG, "frame's arrays: no memory for the focused log (dyndlog=%u): off", (unsigned)every);
        every = 0;
    }
    if (every != 0 || g_dd_every != 0) {
        WL_LOG_I(D3D8_TAG, "frame's arrays: each of their draws logged (dyndlog) %s%u frames, from the next frame with "
                           "one; GX frame now %u",
                 every == 0 ? "off, was every " : "every ", (unsigned)(every == 0 ? g_dd_every : every),
                 (unsigned)wl_gx_frame_index());
    }
    g_dd_every = every;
    g_dd_this = UINT32_MAX;
    g_dd_next = 0;
    if (every == 0) {
        (void)d3d8_dyn_dlog_hold(false);
    }
}

bool d3d8_dyn_dlog_on(void) {
    return g_dd_every != 0;
}

bool d3d8_dyn_dlog_frame(uint32_t frame) {
    if (g_dd_every == 0 || frame == g_dd_this) {
        return g_dd_every != 0;
    }
    if (frame < g_dd_next) {
        return false;
    }
    g_dd_this = frame;
    g_dd_next = frame + g_dd_every < frame ? UINT32_MAX : frame + g_dd_every;
    return true;
}

static void dyn_free(WlD3d8Device *dev, D3d8VbCache *c) {
    uint32_t k;

    if (c->dyn_alloc == NULL) {
        return;
    }
    for (k = 0; k < c->dyn_pieces; k++) {
        if (c->dyn_used[k] != 0 && !wl_gx_frame_retired(c->dyn_gx_frame[k])) {
            (void)d3d8_sync(dev, WL_D3D8_WAIT_VBCACHE); // (GX past every frame that drew from the ring)
            break;
        }
    }
    // (dyntrans: a given-back block's lines are left dirty in the data cache; dropped before the heap has the ring
    // again, so that none is cast out later over memory a DMA or GX wrote since)
    wl_gpu_buffer_invalidate(c->dyn_block, (size_t)c->dyn_pieces * c->dyn_piece);
    free(c->dyn_alloc);
    c->dyn_alloc = NULL;
    c->dyn_block = NULL;
    memset(c->dyn_used, 0, sizeof c->dyn_used);
    c->dyn_cur = 0;
    c->dyn_inval = false;
}

// the ring for the frames' arrays: g_dyn_kb in pieces of D3D8_DYN_PIECE_KB (2 to D3D8_DYN_PIECES_MAX of them: more,
// larger pieces past 4 MB), malloc'd at the first such draw; where that is not had, half as much down to 256 KB (logged),
// else none (not asked again: every such draw made as before, counted no room)
static bool dyn_ring(WlD3d8Device *dev, D3d8VbCache *c) {
    uint32_t kb = g_dyn_kb;

    while (c->dyn_block == NULL && !c->dyn_none) {
        uint32_t pieces = kb / D3D8_DYN_PIECE_KB;

        pieces = pieces < 2u ? 2u : pieces > D3D8_DYN_PIECES_MAX ? D3D8_DYN_PIECES_MAX : pieces;
        c->dyn_alloc = malloc(((size_t)kb << 10) + 32u);
        if (c->dyn_alloc != NULL) {
            c->dyn_block = (uint8_t *)(((uintptr_t)c->dyn_alloc + 31u) & ~(uintptr_t)31u);
            c->dyn_pieces = pieces;
            c->dyn_piece = ((kb << 10) / pieces) & ~31u;
            c->dyn_cur = 0;
            memset(c->dyn_used, 0, sizeof c->dyn_used);
            WL_LOG_I(D3D8_TAG, "fixed-function draws of buffers written at every frame: their arrays in a ring of %u KB "
                               "(%u pieces)", (unsigned)kb, (unsigned)pieces);
        } else if (kb > 256u) {
            kb /= 2u;
        } else {
            c->dyn_none = true;
            WL_LOG_W(D3D8_TAG, "fixed-function draws of buffers written at every frame: no memory for their arrays' ring "
                               "(%u KB asked): made as before", (unsigned)g_dyn_kb);
        }
    }
    (void)dev;
    return c->dyn_block != NULL;
}

// a block of the ring for this frame's arrays (32-byte aligned, `bytes` a multiple of 32): NULL when none is free now
static uint32_t *dyn_room(WlD3d8Device *dev, D3d8VbCache *c, uint32_t bytes) {
    const uint32_t now = wl_gx_frame_index();
    uint32_t k;
    uint8_t *p;

    if (!dyn_ring(dev, c)) {
        dev->dstats.dyn_nomem++;
        dev->dstats.dyn_noring++; // (vbcroom: no ring had)
        return NULL;
    }
    if (bytes > c->dyn_piece) {
        dev->dstats.dyn_refused++; // (a draw of more vertices than a piece holds: made as before)
        return NULL;
    }
    k = c->dyn_cur;
    if (c->dyn_used[k] + bytes > c->dyn_piece) {
        // (the next piece, once GX is past every frame that drew from it: the frame being built and the one GX draws
        // may hold the others)
        k = (k + 1u) % c->dyn_pieces;
        if (c->dyn_used[k] != 0 && !wl_gx_frame_retired(c->dyn_gx_frame[k])) {
            dev->dstats.dyn_nomem++;
            return NULL;
        }
        c->dyn_used[k] = 0;
        c->dyn_cur = k;
    }
    p = c->dyn_block + (size_t)k * c->dyn_piece + c->dyn_used[k];
    c->dyn_used[k] += bytes;
    c->dyn_gx_frame[k] = now;
    if (!c->dyn_inval || c->dyn_inval_frame != now) {
        // (GX's vertex cache, its lines tagged by address: a piece's were an earlier frame's words; the frame's own
        // blocks GX reads never share one; dyncolour's dyn_noinval: not. dyntrans gives a block back at the end of its
        // draw and the next block of the frame takes its address: safe only while GX reads no line of a block given
        // back (d3d8_vbcache_dyn_back: draw.c gives back a block only when its draw reads no array of it). A draw that
        // gives back a block GX read would need GX's vertex cache invalidated before the next block's reads.)
        if (!g_dyn_noinval) {
            wl_gx_direct_arrays_changed();
        }
        c->dyn_inval = true;
        c->dyn_inval_frame = now;
    }
    return (uint32_t *)(void *)p;
}

// (direct) the element giving register reg (the later of two, as the fetch's) if it is of type `type`: its guest bytes
// for the draw's m vertices from lo (NULL: none, another type, not guest memory), its stream's stride and the stream
static const uint8_t *dyn_element(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t reg,
                                  uint32_t type, uint32_t bytes, uint32_t *stride, uint8_t *stream) {
    const D3d8Element *e = NULL;
    uint64_t at;
    uint32_t i, va;

    for (i = 0; i < decl->count && i < D3D8_DECL_MAX; i++) {
        e = decl->el[i].reg == reg ? &decl->el[i] : e;
    }
    if (e == NULL || e->type != type) {
        return NULL;
    }
    va = dev->stream[e->stream].va;
    *stride = dev->stream[e->stream].stride;
    *stream = (uint8_t)e->stream;
    at = (uint64_t)va + (uint64_t)lo * *stride + e->offset;
    if (va == 0 || *stride == 0 || at + (uint64_t)(m - 1u) * *stride + bytes > 0x100000000ull) {
        return NULL;
    }
    return d3d8_guest(dev, (uint32_t)at, (m - 1u) * *stride + bytes);
}

// (direct) n floats of each vertex's element into its words at w (count words a vertex): the guest's bits, as the
// fetch's FLOAT2 and FLOAT3 give them and make_cols's f_word keeps them
static void dyn_floats(uint32_t *w, uint32_t count, const uint8_t *p, uint32_t stride, uint32_t m, uint32_t n) {
    uint32_t v;

    if (n == 3u) {
        for (v = 0; v < m; v++, w += count, p += stride) {
            const uint32_t x = wl_rd_le32(p), y = wl_rd_le32(p + 4), z = wl_rd_le32(p + 8);

            w[0] = x;
            w[1] = y;
            w[2] = z;
        }
    } else {
        for (v = 0; v < m; v++, w += count, p += stride) {
            const uint32_t x = wl_rd_le32(p), y = wl_rd_le32(p + 4);

            w[0] = x;
            w[1] = y;
        }
    }
}

// ---- dyncache: the frame's arrays from the guest's bytes in one pass, each line of the block had unfetched -----
// The direct path above wrote a block a column at a time (dyn_floats: v0, then each coordinate set, then the normal,
// then each colour), each pass over every vertex. xi-on-anything's characters (c22: ~22,000 vertices, ~620 KB a frame
// in blocks of up to 128 KB) put 15% of the console's frame in it, about 180 cycles a 32-byte line: a block larger than
// the data cache (32 KB) had each of its lines filled at each pass (write-allocate: a store that misses fills its line
// first, from memory at the first pass, 52 cycles from MEM1 against 25 for dcbz, xbox/docs/console-cycle-budget.md;
// from the L2 at best after) and cast out again, and the guest's bytes (written by the title's skinning earlier in the frame, long out of the cache) missed at
// every line as they were read. Now (dyn_rows) the block is written in one pass, a vertex at a time and each vertex's
// words in order (v0, each coordinate set, the normal, each colour: the same words in the same places, to the bit), so
// each of its lines is written once, from its first word to its last, and is zeroed in the cache (dcbz) before its
// first store instead of fetched (by a vertex before: dyn_rows_of): no read of memory for the block at all. The block
// is 32-byte aligned and its bytes a multiple of 32 (dyn_room), so every line zeroed is the block's own (a line or two
// ahead of the vertex being written, none past the block; its padding words zeroed with their line), and
// wl_gpu_buffer_commit_nosync writes back every one of them as before. The guest's bytes are asked for ahead (dcbt) in
// two streams (v0's, and the first other stream an element is read from: xi-on-anything's characters have two), each
// line once, DYN_AHEAD_VERTICES vertices ahead of its read and never past the last byte dyn_element checked of the
// element the stream is followed by (a line a device may be writing must not be brought into the cache: memfast.h). On
// the Wii and the big-endian test build (PowerPC: dcbz and dcbt are qemu's too, so the tests prove the lines zeroed are
// the block's and tools/qemu_icount.py counts what the console runs); elsewhere the same pass without them.
// "d3d8dyncacheold" (WL_XB_D3D8DYNCACHEOLD=1): the column passes, as before.
static bool g_dyncache_old; // (the switch d3d8dyncacheold: wl_d3d8_set_dyncache_old)

void wl_d3d8_set_dyncache_old(bool on) {
    if (on && !g_dyncache_old) {
        WL_LOG_I(D3D8_TAG, "fixed-function draws of buffers written at every frame: their arrays made a column at a "
                           "time (d3d8dyncacheold)");
    }
    g_dyncache_old = on;
}

// The distance (dcbt): Broadway's data cache has one load miss to memory at a time (BroadwayUserManual 8.2.3 p.277;
// a touch that misses holds up the next miss, nv2a_kelvin.h), the L2's 64-byte fetch (wl_platform_cpu_tune, which
// xi-on-anything sets) making the second line of a pair an L2 hit, and a line costs 49 cycles from MEM1, 153 from MEM2
// (console-cycle-budget.md). The conversion runs ~30-40 cycles a vertex and reads about a line of the guest's a
// vertex in the two streams, so it is bound by the misses, one at a time: a touch only lets them run behind the work
// instead of in front of it, and it must be in flight before the read, by a miss's time. A line asked for 8 vertices
// before its first read (~250-300 cycles of work) has come even from MEM2; further ahead gives nothing (the misses are
// still one at a time) and leaves more of the draw's last vertices untouched (no line past the element's last byte is
// asked for). In bytes: 8 strides, at least two lines (a stride of 4 or 8) and at most 32 (a stride past 128: fewer
// vertices, as many as fit, one past 1024).
// Each line once (a touch of a line already on its way may wait for it): a lane asks for its next line when its
// element has come within the distance of it.
enum { DYN_LINE = 32, DYN_WIDE = 2 * DYN_LINE, DYN_AHEAD_VERTICES = 8, DYN_AHEAD_MIN = 2 * DYN_LINE,
       DYN_AHEAD_MAX = 32 * DYN_LINE };

#if defined(__powerpc__) || defined(__PPC__)
// (the line holding a + k zeroed in the cache, nothing read from memory: dcbz, a store to the compiler; the line
// holding a asked for, dcbt: a hint, a no-op for an address no translation answers (the architecture's dcbt never
// faults) and loaded only where a TLB entry or BAT says cacheable, BroadwayUserManual 3.4.2.1 p.138; in asm, as
// nv2a_kelvin.h's: GCC drops a loop of __builtin_prefetch alone)
#define DYN_ZERO(a, k) __asm__ volatile("dcbz %0,%1" : : "b"((void *)(a)), "r"((uintptr_t)(k)) : "memory")
#define DYN_TOUCH(a, k) __asm__ volatile("dcbt %0,%1" : : "b"((const void *)(a)), "r"((uintptr_t)(k)))
typedef uint32_t DynWord __attribute__((aligned(1), may_alias));
// (a little-endian word at p + off: lwbrx, which has no displacement, the offset in a register GCC keeps for the loop
// rather than an addi at each load)
static inline __attribute__((always_inline)) uint32_t dyn_rd(const uint8_t *p, const uint32_t off) {
    uint32_t r;

    if (__builtin_constant_p(off) && off == 0) {
        return wl_rd_le32(p);
    }
    __asm__("lwbrx %0,%1,%2" : "=r"(r) : "b"(p), "r"(off), "m"(*(const DynWord *)(const void *)(p + off)));
    return r;
}
#else
// (elsewhere the same pass without them; a test may watch where they would be, d3d8_dyn_set_hooks: each one's address
// a + k given to its hook, the zeroing then the test's own to do, as dcbz would)
static void (*g_dyn_zero)(uintptr_t at), (*g_dyn_touch)(uintptr_t at);
#define DYN_ZERO(a, k) (g_dyn_zero != NULL ? g_dyn_zero((uintptr_t)(a) + (uintptr_t)(k)) : (void)0)
#define DYN_TOUCH(a, k) (g_dyn_touch != NULL ? g_dyn_touch((uintptr_t)(a) + (uintptr_t)(k)) : (void)0)
static inline uint32_t dyn_rd(const uint8_t *p, const uint32_t off) {
    return wl_rd_le32(p + off);
}

void d3d8_dyn_set_hooks(void (*on_zero)(uintptr_t at), void (*on_touch)(uintptr_t at)) {
    g_dyn_zero = on_zero;
    g_dyn_touch = on_touch;
}
#endif

// (dyncache) a stream asked for ahead: the address its element's bytes call for the next touch at (the line holding at +
// ahead; UINTPTR_MAX: none), the step from one touch's at to the next's, the distance, and the vertices before which no
// line it asks for is past the element's last byte
typedef struct DynLane {
    uintptr_t at;
    uint32_t step, ahead, vt;
} DynLane;

// (the element's guest bytes p at the draw's first vertex, its stride s, its own bytes: the lane follows it; a draw
// whose element spans less than the distance asks for none). A stride of two lines or less: the lane walks the stream's
// lines in turn (at most two a vertex, so it keeps up), each once, from the line after the first read's. A wider one
// would fall behind its element that way and ask for the lines between the elements no read reaches: the lane steps
// from one element to the next instead (step s), a touch a vertex, of the line holding the element's first byte
// DYN_AHEAD_VERTICES vertices on (fewer where that is past DYN_AHEAD_MAX bytes, one at the least); only dyn_rows'
// generic loop follows such a lane.
static void dyn_lane(DynLane *l, const uint8_t *p, uint32_t s, uint32_t m, uint32_t bytes) {
    const uint32_t span = (m - 1u) * s + bytes - 1u; // (span: the last byte's offset)
    uint32_t ahead;
    uintptr_t next;

    l->at = UINTPTR_MAX;
    l->step = DYN_LINE;
    l->vt = UINT32_MAX;
    if (s > DYN_WIDE) {
        const uint32_t n = DYN_AHEAD_MAX / s;

        ahead = (n > DYN_AHEAD_VERTICES ? DYN_AHEAD_VERTICES : n < 1u ? 1u : n) * s;
        next = (uintptr_t)p + ahead; // (the first touch: the element's first byte at vertex ahead / s)
        l->step = s;
    } else {
        const uint32_t by = DYN_AHEAD_VERTICES * s;

        ahead = by < DYN_AHEAD_MIN ? DYN_AHEAD_MIN : by > DYN_AHEAD_MAX ? DYN_AHEAD_MAX : by;
        next = ((uintptr_t)p & ~(uintptr_t)(DYN_LINE - 1)) + DYN_LINE; // (line 0: the first read's miss)
    }
    l->ahead = ahead;
    if (span >= ahead && next >= ahead) {
        // (vertex v's element at p + v s asks for lines to p + v s + ahead: the last byte's from v = (span - ahead) / s
        // on, so the draw's vertices from vt on ask for none)
        l->at = next - ahead;
        l->vt = (span - ahead) / s + 1u;
    }
}

// (dyncache) the two streams asked for ahead: 0 v0's, followed by v0; 1 the first other stream an element is read
// from (in the words' order), followed by that element (lane1, NULL: none). The streams by their index, not their
// bytes: two bound to one buffer ask for its lines twice (the second touch a hit), and a third is not asked for.
typedef struct DynLanes {
    DynLane lane[2];
    const uint8_t *lane1;
    uint32_t s_lane1;
} DynLanes;

// (the cursors of dyn_rows_of: each element's bytes at the vertex being written, and the strides, in registers)
typedef struct DynAt {
    const uint8_t *p, *q[D3D8_STAGES], *n, *c0, *c1;
    uint32_t sp, sq[D3D8_STAGES], sn, sc0, sc1;
} DynAt;

// one vertex's words at w, in order, the cursors moved on to the next vertex's: every word read before any is stored
// (the guest's bytes and the block may alias as far as the compiler knows, so a store between two reads would hold the
// second back: each read then waited for, on an in-order core)
static inline __attribute__((always_inline)) uint32_t *dyn_row(uint32_t *w, DynAt *a, uint32_t nreg, bool lit,
                                                                uint32_t colors) {
    const uint32_t x = dyn_rd(a->p, 0), y = dyn_rd(a->p, 4), z = dyn_rd(a->p, 8);
    uint32_t st[D3D8_STAGES][2], nx = 0, ny = 0, nz = 0, k0 = 0, k1 = 0, j;

    for (j = 0; j < nreg; j++) {
        st[j][0] = dyn_rd(a->q[j], 0);
        st[j][1] = dyn_rd(a->q[j], 4);
    }
    if (lit) {
        nx = dyn_rd(a->n, 0);
        ny = dyn_rd(a->n, 4);
        nz = dyn_rd(a->n, 8);
    }
    if (colors & 1u) {
        k0 = dyn_rd(a->c0, 0);
    }
    if (colors & 2u) {
        k1 = dyn_rd(a->c1, 0);
    }
    w[0] = x;
    w[1] = y;
    w[2] = z;
    w += 3;
    a->p += a->sp;
    for (j = 0; j < nreg; j++) {
        w[0] = st[j][0];
        w[1] = st[j][1];
        w += 2;
        a->q[j] += a->sq[j];
    }
    if (lit) {
        w[0] = nx;
        w[1] = ny;
        w[2] = nz;
        w += 3;
        a->n += a->sn;
    }
    if (colors & 1u) {
        *w++ = k0 << 8 | k0 >> 24; // (ARGB as the colour's RGBA word)
        a->c0 += a->sc0;
    }
    if (colors & 2u) {
        *w++ = k1 << 8 | k1 >> 24;
        a->c1 += a->sc1;
    }
    return w;
}

// The m vertices' words (a vertex's `size` bytes) into the block at w, a vertex at a time; the shape a constant where
// `any` is false (dyn_rows' shapes), else e's; the lanes' steps a line each unless `wide` (dyn_rows_wide: d's). The
// lines: vertex v writes from w_v to w_v + size (size at most two lines, k = 32 or 64 its bound), and zeroes the lines
// holding w_v + 32 (and w_v + 64 where k is 64) before its words. Those lie past every word written before it (all
// below w_v), so no word is ever zeroed after its store; and as the vertices start at most k apart, every line of the
// block is zeroed by the vertex before its own first word (line 0 first of all). Vertex v zeroes up to the line holding
// w_v + k, inside the block while w_v < end - k (vz); the last vertices (from min(vz, the lanes' vt)) zero what they
// write into themselves, from the first line not yet zeroed, and ask for none of the guest's lines.
static inline __attribute__((always_inline)) void dyn_rows_of(const D3d8DynEls *e, const DynLanes *d, uint32_t *w,
                                                              uint32_t m,
                                                              const uint32_t nreg_k, const bool lit_k,
                                                              const uint32_t colors_k, const bool any,
                                                              const bool wide) {
    const uint32_t nreg = any ? e->nreg : nreg_k, colors = any ? e->colors : colors_k;
    const bool lit = any ? e->lit : lit_k;
    const uint32_t count = 3u + 2u * nreg + (lit ? 3u : 0u) + (colors & 1u) + (colors >> 1 & 1u), size = 4u * count;
    const uint32_t k = size > DYN_LINE ? 2u * DYN_LINE : DYN_LINE;
    const uint32_t bytes = (m * size + DYN_LINE - 1u) & ~(DYN_LINE - 1u);
    const uint32_t vz = bytes > k ? (bytes - k + size - 1u) / size : 0u, s1 = d->s_lane1;
    const uint32_t vt = d->lane[0].vt < d->lane[1].vt ? d->lane[0].vt : d->lane[1].vt;
    const uint32_t vmain = vz < vt ? (vz < m ? vz : m) : (vt < m ? vt : m);
    const uint32_t ahead0 = d->lane[0].ahead, ahead1 = d->lane[1].ahead;
    uintptr_t at0 = d->lane[0].at, at1 = d->lane[1].at;
    uintptr_t t1 = (uintptr_t)d->lane1, z = (uintptr_t)(void *)w; // (lane 1's element; the next line to zero)
    DynAt a;
    uint32_t v, j;

    a.p = e->pos;
    a.n = e->normal;
    a.c0 = e->color[0];
    a.c1 = e->color[1];
    a.sp = e->s_pos;
    a.sn = e->s_normal;
    a.sc0 = e->s_color[0];
    a.sc1 = e->s_color[1];
    for (j = 0; j < nreg; j++) {
        a.q[j] = e->coord[j];
        a.sq[j] = e->s_coord[j];
    }
    if (vmain != 0) {
        DYN_ZERO(w, 0);
    }
    for (v = 0; v < vmain; v++) {
        DYN_ZERO(w, DYN_LINE);
        if (k > DYN_LINE) {
            DYN_ZERO(w, 2 * DYN_LINE);
        }
        // (a line a vertex, two for a stride past 32: a lane of a stride to 64 bytes keeps up with its stream; a wider
        // one, dyn_rows_wide's alone, steps an element a vertex and asks once, dyn_lane)
        if ((uintptr_t)a.p >= at0) {
            DYN_TOUCH(at0, ahead0);
            at0 += wide ? d->lane[0].step : (uint32_t)DYN_LINE;
            if ((uintptr_t)a.p >= at0) {
                DYN_TOUCH(at0, ahead0);
                at0 += wide ? d->lane[0].step : (uint32_t)DYN_LINE;
            }
        }
        if (t1 >= at1) {
            DYN_TOUCH(at1, ahead1);
            at1 += wide ? d->lane[1].step : (uint32_t)DYN_LINE;
            if (t1 >= at1) {
                DYN_TOUCH(at1, ahead1);
                at1 += wide ? d->lane[1].step : (uint32_t)DYN_LINE;
            }
        }
        t1 += s1;
        w = dyn_row(w, &a, nreg, lit, colors);
    }
    if (vmain != 0) {
        z = (((uintptr_t)(void *)(w - count)) & ~(uintptr_t)(DYN_LINE - 1)) + k + DYN_LINE;
    }
    for (; v < m; v++) {
        while (z < (uintptr_t)(void *)(w + count)) {
            DYN_ZERO(z, 0);
            z += DYN_LINE;
        }
        w = dyn_row(w, &a, nreg, lit, colors);
    }
}

// (a lane of a stride past two lines, dyn_lane: any shape, its lanes' steps read at each vertex; a function of its own,
// so that the shapes' loops' code and registers are as they were without it)
static __attribute__((noinline)) void dyn_rows_wide(const D3d8DynEls *e, const DynLanes *d, uint32_t *w, uint32_t m) {
    dyn_rows_of(e, d, w, m, 0u, false, 0u, true, true);
}

// (one loop per shape: no coordinate set or one, unlit or lit, no colour or colour 0 alone, as xi-on-anything's
// characters and the benches draw; any other the shape read at each vertex; a stride past two lines dyn_rows_wide's)
static __attribute__((noinline)) void dyn_rows(const D3d8DynEls *e, const DynLanes *d, uint32_t *w, uint32_t m) {
    if (d->lane[0].step != DYN_LINE || d->lane[1].step != DYN_LINE) {
        dyn_rows_wide(e, d, w, m);
        return;
    }
#define DYN_ROWS_SHAPE(nr, li, co) dyn_rows_of(e, d, w, m, nr, li, co, false, false)
    switch (e->nreg > 1u || e->colors > 1u ? 8u : e->nreg << 2 | (e->lit ? 2u : 0u) | e->colors) {
    case 0: DYN_ROWS_SHAPE(0u, false, 0u); break;
    case 1: DYN_ROWS_SHAPE(0u, false, 1u); break;
    case 2: DYN_ROWS_SHAPE(0u, true, 0u); break;
    case 3: DYN_ROWS_SHAPE(0u, true, 1u); break;
    case 4: DYN_ROWS_SHAPE(1u, false, 0u); break;
    case 5: DYN_ROWS_SHAPE(1u, false, 1u); break;
    case 6: DYN_ROWS_SHAPE(1u, true, 0u); break;
    case 7: DYN_ROWS_SHAPE(1u, true, 1u); break;
    default: dyn_rows_of(e, d, w, m, 0u, false, 0u, true, false); break;
    }
#undef DYN_ROWS_SHAPE
}

// (lane 1: the first element of another stream than v0's, followed; `bytes` the element's own)
static void dyn_lane1(DynLanes *d, const uint8_t *p, uint32_t s, bool other, uint32_t m, uint32_t bytes) {
    if (other && d->lane1 == NULL) {
        d->lane1 = p;
        d->s_lane1 = s;
        dyn_lane(&d->lane[1], p, s, m, bytes);
    }
}

bool d3d8_dyn_make(const D3d8DynEls *e, uint32_t m, uint32_t *block, uint32_t bytes, bool columns) {
    const uint32_t count = 3u + 2u * e->nreg + (e->lit ? 3u : 0u) + (e->colors & 1u) + (e->colors >> 1 & 1u);
    // (the zeroing's ground: a block of whole lines, as many as the words take, dyn_rows_of's own count; and no more
    // coordinate sets than D3d8DynEls holds, as d3d8_vbcache_dynamic's gate gives. Neither is reached; were one, the
    // draw not made rather than a line zeroed outside the block)
    const bool fits = e->nreg <= D3D8_STAGES && e->colors <= 3u && ((uintptr_t)(void *)block & (DYN_LINE - 1u)) == 0 &&
                      bytes == ((m * 4u * count + DYN_LINE - 1u) & ~(DYN_LINE - 1u));
    uint32_t j, v, *w;

    WL_ASSERT(fits);
    if (m == 0 || !fits) {
        return false;
    }
    if (!columns) {
        DynLanes d;

        memset(&d, 0, sizeof d);
        dyn_lane(&d.lane[0], e->pos, e->s_pos, m, 12u);
        d.lane[1].at = UINTPTR_MAX;
        d.lane[1].vt = UINT32_MAX;
        d.lane[1].step = DYN_LINE; // (no lane 1: the shapes' own loops still)
        for (j = 0; j < e->nreg; j++) {
            dyn_lane1(&d, e->coord[j], e->s_coord[j], e->st_coord[j] != e->st_pos, m, 8u);
        }
        if (e->lit) {
            dyn_lane1(&d, e->normal, e->s_normal, e->st_normal != e->st_pos, m, 12u);
        }
        for (j = 0; j < 2u; j++) {
            if (e->colors >> j & 1u) {
                dyn_lane1(&d, e->color[j], e->s_color[j], e->st_color[j] != e->st_pos, m, 4u);
            }
        }
        dyn_rows(e, &d, block, m);
        return true;
    }
    // (d3d8dyncacheold: each element's bytes a column of the words, as before)
    dyn_floats(block, count, e->pos, e->s_pos, m, 3u);
    for (j = 0; j < e->nreg; j++) {
        dyn_floats(block + 3u + 2u * j, count, e->coord[j], e->s_coord[j], m, 2u);
    }
    if (e->lit) {
        dyn_floats(block + 3u + 2u * e->nreg, count, e->normal, e->s_normal, m, 3u);
    }
    for (j = 0; j < 2u; j++) {
        if (e->colors >> j & 1u) {
            const uint32_t s = e->s_color[j];
            const uint32_t at = 3u + 2u * e->nreg + (e->lit ? 3u : 0u) + (j == 1u ? (e->colors & 1u) : 0u);
            const uint8_t *p = e->color[j];

            for (v = 0, w = block + at; v < m; v++, w += count, p += s) {
                const uint32_t argb = wl_rd_le32(p);

                *w = argb << 8 | argb >> 24;
            }
        }
    }
    return true;
}

// (lightheadroom) colour 0's least and most in each component over the draw's m vertices, as c0_range gives them: from
// the D3DCOLOR's bytes at p (stride s: the fetch's k * (1 / 255) of the least and most byte, the same floats), else from
// the fetched (dev->inputs' DIFFUSE register); 0 and 1 where the arrays hold no colour 0
static void dyn_c0(const WlD3d8Device *dev, const D3d8Derived *derived, uint32_t m, const uint8_t *p, uint32_t s,
                   float lo[3], float hi[3]) {
    uint32_t v, j;

    for (j = 0; j < 3u; j++) {
        lo[j] = 0.0f;
        hi[j] = 1.0f;
    }
    if ((derived->colors & 1u) == 0 || m == 0) {
        return;
    }
    if (p != NULL) {
        // (ARGB's R, G, B: bits 16, 8 and 0, the fetch's components 0, 1 and 2)
        uint32_t least = 0xFFFFFFu, most = 0;

        for (v = 0; v < m; v++, p += s) {
            const uint32_t argb = wl_rd_le32(p);

            for (j = 0; j < 3u; j++) {
                const uint32_t sh = 16u - 8u * j, k = argb >> sh & 0xFFu;

                least = k < (least >> sh & 0xFFu) ? (least & ~(0xFFu << sh)) | k << sh : least;
                most = k > (most >> sh & 0xFFu) ? (most & ~(0xFFu << sh)) | k << sh : most;
            }
        }
        for (j = 0; j < 3u; j++) {
            const uint32_t sh = 16u - 8u * j;

            lo[j] = (float)(least >> sh & 0xFFu) * (1.0f / 255.0f);
            hi[j] = (float)(most >> sh & 0xFFu) * (1.0f / 255.0f);
        }
        return;
    }
    for (j = 0; j < 3u; j++) {
        lo[j] = hi[j] = dev->inputs[0][D3D8_VSDE_DIFFUSE][j];
    }
    for (v = 1; v < m; v++) {
        for (j = 0; j < 3u; j++) {
            const float x = dev->inputs[v][D3D8_VSDE_DIFFUSE][j];

            lo[j] = x < lo[j] ? x : lo[j];
            hi[j] = x > hi[j] ? x : hi[j];
        }
    }
}

// (xi crowdlit, pointlit) the positions' box over the draw's m vertices: from the FLOAT3 positions at p (stride s, the
// guest's little-endian floats), else from the fetched (dev->inputs' position)
static void dyn_p0(const WlD3d8Device *dev, uint32_t m, const uint8_t *p, uint32_t s, D3d8FfRange *r) {
    uint32_t v, j;

    r->p_known = m != 0;
    for (v = 0; v < m; v++, p += s) {
        float x[3];

        for (j = 0; j < 3u; j++) {
            if (p != NULL) {
                const uint32_t w = wl_rd_le32(p + 4u * j);

                memcpy(&x[j], &w, sizeof x[j]);
            } else {
                x[j] = dev->inputs[v][D3D8_VSDE_POSITION][j];
            }
            r->p_lo[j] = v == 0 || x[j] < r->p_lo[j] ? x[j] : r->p_lo[j];
            r->p_hi[j] = v == 0 || x[j] > r->p_hi[j] ? x[j] : r->p_hi[j];
        }
    }
}

int d3d8_vbcache_dynamic(WlD3d8Device *dev, const D3d8Decl *decl, uint32_t lo, uint32_t m, uint32_t regs,
                         const D3d8Derived *derived, bool fetched, D3d8FfDraw *ff, D3d8VbcArrays *out) {
    const float (*in)[D3D8_REGS][4] = (const float (*)[D3D8_REGS][4])dev->inputs;
    D3d8VbCache *c = dev->vbc;
    const uint8_t *src[D3D8_REGS];
    uint8_t reg[D3D8_REGS], sid[D3D8_REGS] = {0};
    uint32_t nreg = 0, count = 3, at_normal = 0, bytes, r, v, j, stride[D3D8_REGS] = {0}, *block, *w;
    // (dyncolour's dyn_columns: the mask, the block's bytes in all, and each column's first word in it; the row's words
    // before its padding to 32 bytes, bit 3)
    const unsigned cols = g_dyn_cols;
    uint32_t total, col_tex[D3D8_STAGES] = {0}, col_n = 0, col_c[2] = {0}, used;
    const bool lit = derived->lit != 0;
    const unsigned why = out->miss < WL_D3D8_VBCMISS_COUNT ? out->miss : WL_D3D8_VBCMISS_OTHER; // (vbcroom: kept)

    // (regs: a register a stage at most, light.c d3d8_ff_cached; D3d8DynEls holds that many)
    if (g_dynarrays_old || c == NULL || m == 0 || m > 65536u || derived->ff == 0 || (fetched && dev->inputs == NULL) ||
        (uint32_t)__builtin_popcount(regs & 0xFFFEu) > D3D8_STAGES) {
        return D3D8_DYN_NOT;
    }
    if (!fetched) {
        // (direct: every register the arrays hold a FLOAT3 (v0, the normal), FLOAT2 (a coordinate set) or D3DCOLOR (a
        // colour) element, converted from the guest's bytes into the words, no fetch; else fetched first, then made)
        src[0] = dyn_element(dev, decl, lo, m, D3D8_VSDE_POSITION, D3D8_VSDT_FLOAT3, 12u, &stride[0], &sid[0]);
        for (r = 1; r < D3D8_REGS && src[0] != NULL; r++) {
            const bool color = (r == D3D8_VSDE_DIFFUSE && (derived->colors & 1u)) ||
                               (r == D3D8_VSDE_SPECULAR && (derived->colors & 2u));
            const bool normal = lit && r == derived->normal;

            src[r] = NULL;
            if (color || normal || (regs >> r & 1u)) {
                src[r] = color    ? dyn_element(dev, decl, lo, m, r, D3D8_VSDT_D3DCOLOR, 4u, &stride[r], &sid[r])
                         : normal ? dyn_element(dev, decl, lo, m, r, D3D8_VSDT_FLOAT3, 12u, &stride[r], &sid[r])
                                  : dyn_element(dev, decl, lo, m, r, D3D8_VSDT_FLOAT2, 8u, &stride[r], &sid[r]);
                if (src[r] == NULL) {
                    return D3D8_DYN_FETCH;
                }
            }
        }
        if (src[0] == NULL) {
            return D3D8_DYN_FETCH;
        }
    }
    if (ff != NULL && ff->half_pending) {
        // (lightheadroom: GX's lights at half, programmed before the vertices were known, chosen for colour 0's range
        // before the arrays and the layout: at half where exact, else GX's at full or the processor's, as the static
        // arrays' c0_lo, c0_hi choose them)
        D3d8FfRange rg;

        dyn_c0(dev, derived, m, fetched ? NULL : src[D3D8_VSDE_DIFFUSE], fetched ? 0u : stride[D3D8_VSDE_DIFFUSE],
               rg.c_lo, rg.c_hi);
        rg.p_known = false;
        rg.vpos = NULL, rg.vstep = rg.vcount = 0; // (xi W7-1, pointvtx: the vertices not in hand)
        if (ff->pt_pending) {
            dyn_p0(dev, m, fetched ? NULL : src[0], fetched ? 0u : stride[0], &rg); // (xi crowdlit: pointlit's box)
        }
        if (!d3d8_ff_known(dev, decl, &rg, ff)) {
            dev->dstats.dyn_refused++;
            return D3D8_DYN_CPU;
        }
    }
    memset(out, 0, sizeof *out);
    for (r = 1; r < D3D8_REGS; r++) {
        if (regs >> r & 1u) {
            reg[nreg++] = (uint8_t)r;
        }
    }
    // (the rows: v0, each coordinate set, the normal, each colour; dyncolour's dyn_columns: those of its mask each a
    // column of their own after the rows instead, 32-byte aligned, in that order, the rows' words in the same order)
    for (j = 0; j < nreg; j++) {
        if (!(cols & 4u)) {
            out->at[reg[j]] = (uint8_t)count; // (a coordinate register's (s, t): d3d8_vbcache_arrays reads words + at[r])
            count += 2u;
        }
    }
    if (lit) {
        out->has |= D3D8_VBC_HAS_NORMAL;
        if (!(cols & 2u)) {
            at_normal = count; // (the normal as fetched, GX's lights: d3d8_ff_derive's)
            out->at_normal = (uint8_t)count;
            count += 3u;
        }
    }
    for (j = 0; j < 2u; j++) {
        if (derived->colors >> j & 1u) {
            out->has |= (uint8_t)(D3D8_VBC_HAS_COLOR0 << j);
            if (!(cols & 1u)) {
                out->at_color[j] = (uint8_t)count++;
            }
        }
    }
    used = count;
    if (cols & 8u) {
        // (dyn_columns' bit 3: each row whole 32-byte lines, its attributes where they were, the words past them 0: no
        // vertex across two lines; 9 words a row 16, 3 words 8)
        count = (count + 7u) & ~7u;
    }
    bytes = (m * count * (uint32_t)sizeof(uint32_t) + 31u) & ~31u;
    total = bytes;
    for (j = 0; j < nreg && (cols & 4u); j++) {
        col_tex[j] = total >> 2;
        total += (m * 8u + 31u) & ~31u;
    }
    if (lit && (cols & 2u)) {
        col_n = total >> 2;
        total += (m * 12u + 31u) & ~31u;
    }
    for (j = 0; j < 2u && (cols & 1u); j++) {
        if (derived->colors >> j & 1u) {
            col_c[j] = total >> 2;
            total += (m * 4u + 31u) & ~31u;
        }
    }
    block = dyn_room(dev, c, total);
    if (block == NULL) {
        return D3D8_DYN_NOT;
    }
    if (!fetched) {
        // (each element's bytes into its words: a FLOAT's bits as they are; a D3DCOLOR's ARGB as the colour's RGBA
        // word, byte01 of the fetch's k / 255 giving k back for every byte; in one pass, each line zeroed first,
        // d3d8_dyn_make: dyncache, or a column at a time, d3d8dyncacheold; dyn_columns: the rows so, the columns after)
        D3d8DynEls e;

        memset(&e, 0, sizeof e);
        e.pos = src[0];
        e.s_pos = stride[0];
        e.st_pos = sid[0];
        e.nreg = (cols & 4u) ? 0u : nreg;
        for (j = 0; j < nreg; j++) {
            e.coord[j] = src[reg[j]];
            e.s_coord[j] = stride[reg[j]];
            e.st_coord[j] = sid[reg[j]];
        }
        e.lit = lit && !(cols & 2u);
        if (lit) {
            e.normal = src[derived->normal];
            e.s_normal = stride[derived->normal];
            e.st_normal = sid[derived->normal];
        }
        e.colors = (cols & 1u) ? 0u : derived->colors & 3u;
        for (j = 0; j < 2u; j++) {
            const uint32_t k = j == 0 ? D3D8_VSDE_DIFFUSE : D3D8_VSDE_SPECULAR;

            if (derived->colors >> j & 1u) {
                e.color[j] = src[k];
                e.s_color[j] = stride[k];
                e.st_color[j] = sid[k];
            }
        }
        if (count != used) {
            // (dyn_columns' bit 3: the padded rows a column at a time, as d3d8dyncacheold makes them, the padding 0)
            dyn_floats(block, count, e.pos, e.s_pos, m, 3u);
            for (j = 0; j < e.nreg; j++) {
                dyn_floats(block + out->at[reg[j]], count, e.coord[j], e.s_coord[j], m, 2u);
            }
            if (e.lit) {
                dyn_floats(block + at_normal, count, e.normal, e.s_normal, m, 3u);
            }
            for (j = 0; j < 2u; j++) {
                if (e.colors >> j & 1u) {
                    const uint8_t *p = e.color[j];

                    for (v = 0, w = block + out->at_color[j]; v < m; v++, w += count, p += e.s_color[j]) {
                        const uint32_t argb = wl_rd_le32(p);

                        *w = argb << 8 | argb >> 24;
                    }
                }
            }
            for (v = 0, w = block; v < m; v++, w += count) {
                memset(w + used, 0, (count - used) * sizeof *w);
            }
        } else if (!d3d8_dyn_make(&e, m, block, bytes, g_dyncache_old)) {
            return D3D8_DYN_NOT; // (not reached: the gate above; the ring's bytes left unused)
        }
        for (j = 0; j < nreg && (cols & 4u); j++) {
            dyn_floats(block + col_tex[j], 2u, e.coord[j], e.s_coord[j], m, 2u);
        }
        if (lit && (cols & 2u)) {
            dyn_floats(block + col_n, 3u, e.normal, e.s_normal, m, 3u);
        }
        for (j = 0; j < 2u && (cols & 1u); j++) {
            if (derived->colors >> j & 1u) {
                const uint8_t *p = e.color[j];

                for (v = 0, w = block + col_c[j]; v < m; v++, w++, p += e.s_color[j]) {
                    const uint32_t argb = wl_rd_le32(p);

                    *w = argb << 8 | argb >> 24;
                }
            }
        }
        dev->dstats.dyn_direct++;
        dev->dstats.dyn_rows += g_dyncache_old || count != used ? 0u : 1u;
    } else {
        // (one pass over the fetched registers, each vertex's words together: make_cols's f_word of each, to the bit)
        for (v = 0, w = block; v < m; v++, w += count) {
            memcpy(w, in[v][D3D8_VSDE_POSITION], 3u * sizeof *w);
            for (j = 0; j < nreg && !(cols & 4u); j++) {
                memcpy(w + 3u + 2u * j, in[v][reg[j]], 2u * sizeof *w);
            }
            if (lit && !(cols & 2u)) {
                memcpy(w + at_normal, in[v][derived->normal], 3u * sizeof *w);
            }
            if (count != used) {
                memset(w + used, 0, (count - used) * sizeof *w); // (dyn_columns' bit 3: the padding)
            }
        }
        for (j = 0; j < nreg && (cols & 4u); j++) {
            for (v = 0, w = block + col_tex[j]; v < m; v++, w += 2) {
                memcpy(w, in[v][reg[j]], 2u * sizeof *w);
            }
        }
        if (lit && (cols & 2u)) {
            for (v = 0, w = block + col_n; v < m; v++, w += 3) {
                memcpy(w, in[v][derived->normal], 3u * sizeof *w);
            }
        }
        if (derived->colors != 0 && !(cols & 1u)) {
            // (each colour's word as fetched: d3d8_ff_derive's for a fixed-function entry, the normal above)
            (void)d3d8_ff_derive(dev, derived, m, block, count, (uint8_t)D3D8_AT_NONE, out->at_color);
        }
        for (j = 0; j < 2u && (cols & 1u); j++) {
            if (derived->colors >> j & 1u) {
                // (dyn_columns: colour j alone, its column's word 0 of 1 a vertex)
                static const uint8_t at0[2];
                D3d8Derived one = *derived;

                one.colors = 1u << j;
                (void)d3d8_ff_derive(dev, &one, m, block + col_c[j], 1u, (uint8_t)D3D8_AT_NONE, at0);
            }
        }
    }
    if (g_dyn_probe && (derived->colors & 1u)) {
        // (dyncolour: colour 0 marked, its alpha kept: green alone at even GX frames, blue alone at odd ones; a
        // component zeroed keeps GX's lights at half exact, chosen above from the real colours)
        const uint32_t keep = (wl_gx_frame_index() & 1u) ? 0x0000FFFFu : 0x00FF00FFu;
        const uint32_t step = (cols & 1u) ? 1u : count;

        for (v = 0, w = block + ((cols & 1u) ? col_c[0] : out->at_color[0]); v < m; v++, w += step) {
            *w &= keep;
        }
    }
    if ((g_dyn_nprobe || (g_dyn_arm_n != 0 && wl_d3d8_dyn_arm() == WL_D3D8_DYN_ARM_NPROBE)) && lit) {
        // (dyncolour: the normal (0, +-1, 0), of unit length: 1.0f's bits, its sign the GX frame's; dynarms' NPROBE
        // alone (0, 1, 0) at every frame, whatever the rotation's length)
        const uint32_t y = g_dyn_nprobe && (wl_gx_frame_index() & 1u) ? 0xBF800000u : 0x3F800000u;
        const uint32_t step = (cols & 2u) ? 3u : count;

        for (v = 0, w = block + ((cols & 2u) ? col_n : at_normal); v < m; v++, w += step) {
            w[0] = 0;
            w[1] = y;
            w[2] = 0;
        }
    }
    for (j = 0; j < nreg && (cols & 4u); j++) {
        out->cols[reg[j]] = block + col_tex[j];
        out->col_stride[reg[j]] = (uint8_t)(2u * sizeof(uint32_t));
    }
    out->col_normal = lit && (cols & 2u) ? block + col_n : NULL;
    for (j = 0; j < 2u && (cols & 1u); j++) {
        out->col_color[j] = (derived->colors >> j & 1u) ? block + col_c[j] : NULL;
    }
    bytes = total;
    out->dyn_bytes = bytes;
    // (dyntrans: a GX-lit draw dynlit will gather: written back only if GX reads it after all, draw.c)
    out->dyn_defer = !g_dyntrans_old && lit && d3d8_dynlit() == D3D8_DYNLIT_DIRECT;
    if (!out->dyn_defer) {
        wl_gpu_buffer_commit_nosync(block, bytes); // (in memory before GX reads it: the sync paid at the indices or call)
    } else {
        wl_gpu_buffer_unready(block, bytes, false); // (the host's FIFO checker: GX may not read it uncommitted)
    }
    out->words = block;
    out->count = count;
    out->slot = VBC_NONE; // (no entry's: d3d8_vbcache_give_up does nothing)
    out->changing = true;
    out->miss = (uint8_t)why;
    c->dyn_bytes += bytes;
    dev->dstats.dyn_kb += c->dyn_bytes >> 10;
    c->dyn_bytes &= 1023u;
    dev->dstats.dyn_draws++;
    dev->dstats.dyn_vertices += m;
    dev->dstats.dyn_why[why]++;
    return D3D8_DYN_MADE;
}

// ---- dyntrans (xi, 2026-11-23): a gathered draw's block of the ring its own only while it is drawn ----
// dynlit sends a GX-lit draw of the frame's arrays as words the processor gathers from its block at each index (draw.c:
// wl_gx_direct_vertices_gather, into the FIFO at once): GX reads no array of it, so the block is not needed past the
// draw. It took the ring's room until GX was past its frame all the same, and was written back from the data cache
// for GX. The crowd's characters are such draws (GX-lit by the material's colours), ~1,000 of them a frame: two
// frames of their words would not fit a ring of any size the Wii has to spare. Such a block is now not written back
// (d3d8_vbcache_dynamic: dyn_defer), and given back to the ring at the end of its draw (d3d8_vbcache_dyn_back), the
// next draw's block the same lines, still in the cache; a draw the gather does not take after all (no gather made:
// the layout) has its block written back first (d3d8_vbcache_dyn_commit) and kept, as before. "d3d8dyntransold"
// (wl_d3d8_set_dyntrans_old): every block written back and kept until GX is past its frame, as before.
void wl_d3d8_set_dyntrans_old(bool on) {
    if (on != g_dyntrans_old) {
        WL_LOG_I(D3D8_TAG, on ? "the frame's arrays' gathered blocks kept in the ring until GX is past them, as before "
                                "(d3d8dyntransold)"
                              : "the frame's arrays' gathered blocks given back after their draw (dyntrans)");
    }
    g_dyntrans_old = on;
}

void d3d8_vbcache_dyn_commit(WlD3d8Device *dev, D3d8VbcArrays *a) {
    if (a->dyn_defer) {
        wl_gpu_buffer_commit_nosync((void *)(uintptr_t)a->words, a->dyn_bytes); // (the ring's block: its own)
        a->dyn_defer = false;
        dev->dstats.dyn_late_commits++;
    }
}

void d3d8_vbcache_dyn_back(WlD3d8Device *dev, D3d8VbcArrays *a) {
    D3d8VbCache *c = dev->vbc;
    uint8_t *piece;
    uint32_t k;

    if (c == NULL || !a->dyn_defer || c->dyn_block == NULL) {
        return;
    }
    a->dyn_defer = false;
    k = c->dyn_cur;
    piece = c->dyn_block + (size_t)k * c->dyn_piece;
    // (the piece's last block: no block was taken after it)
    if ((const uint8_t *)a->words >= piece && c->dyn_used[k] >= a->dyn_bytes &&
        (const uint8_t *)a->words + a->dyn_bytes == piece + c->dyn_used[k]) {
        c->dyn_used[k] -= a->dyn_bytes;
        wl_gpu_buffer_unready((void *)(uintptr_t)a->words, a->dyn_bytes, true); // (the host's FIFO checker: GX read none)
        c->dyn_back_bytes += a->dyn_bytes;
        dev->dstats.dyn_back_kb += c->dyn_back_bytes >> 10;
        c->dyn_back_bytes &= 1023u;
        dev->dstats.dyn_back++;
    }
}
