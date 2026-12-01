// SPDX-License-Identifier: MIT
// What the GPU reads and writes in main memory besides the vertex arrays (gx_direct_wii.c's fv_bounds has
// those): a texture's image with its mip levels, a TLUT load and an EFB copy's destination, each a range of
// bytes from a base, in GX's own address space, by the console's rules:
//   - GX takes PHYSICAL addresses: the GP ignores a pointer's top bits (GX.pdf 1.3 p.2), GXInitTexObj and
//     libogc's GX_InitTexObj keep the address less its mirror bits (MEM_VIRTUAL_TO_PHYSICAL) and GXGetTexObjData
//     returns "a physical address" (its man page), as do a TLUT's and an EFB copy's registers (GXInitTlutObj,
//     GXCopyTex: & 0x3FFFFFFF); a processor pointer becomes GX's address by wl_gx_reach_gx_address (a pointer
//     outside the BAT views 0x8/0x9/0xC/0xD is handed to GX as if it were physical: the wrong memory);
//   - inside RAM: MEM1 (physical 0x00000000-0x017FFFFF) or MEM2 below IOS's part (physical 0x10000000 up to
//     0x133E0000 on a retail console: OS 3.1 Fig 3-2 p.19, the SDK's HTG 3 p.5; the rest of the 256 MB space is
//     nothing, or registers);
//   - 32-byte aligned and whole 32-byte lines (GX.pdf 8.3 for textures and TLUTs, man GXCopyTex for
//     a copy's destination);
//   - inside the memory the caller named for it (wl_gx_reach_memory: an arena, a pool) when its base is in
//     one, the innermost: a texture whose recorded size or levels pass the end of its arena reads, and a copy
//     whose rectangle passes it writes, the next block (another texture, a render target, the guest's frames,
//     the page table), all silent on the console, for the memory interface's watch covers MEM1 alone (OS 4.2
//     p.28).
// The checks are pure (a map of owners passed in) so that a host test plants overruns; the console's tally
// (wl_gx_reach_note) is armed with the switch fifoverify (wl_gx_direct_fifo_verify) and costs one branch a
// call until then. Also the line compare the switch targetverify uses (gx_target.h, wl_gx_target_verify).
#ifndef WL_PLATFORM_GX_REACH_H
#define WL_PLATFORM_GX_REACH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/platform/platform.h"

// (GX's addresses: physical)
#define WL_GX_REACH_MEM1_END 0x01800000u  // MEM1's 24 MB
#define WL_GX_REACH_MEM2 0x10000000u      // MEM2's start
#define WL_GX_REACH_MEM2_END 0x133E0000u  // IOS's part of MEM2 from here on a retail console (card 28's layout)
#define WL_GX_REACH_OWNERS 16u           // memory named at once (wl_gx_reach_owner_add)
#define WL_GX_REACH_LOGGED 4u            // offenders logged in full by the console's tally (then counted)

// What a range breaks (bits; 0: none)
enum {
    WL_GX_REACH_UNALIGNED = 1u << 0, // its base not 32-byte aligned, or its bytes not whole lines
    WL_GX_REACH_OUTSIDE = 1u << 1,   // not wholly inside MEM1 or MEM2 below its end (or empty, or wrapping)
    WL_GX_REACH_PAST_OWNER = 1u << 2, // its base inside memory named for it, its end past that memory's
    WL_GX_REACH_NOT_VIEW = 1u << 3    // a processor pointer outside the BAT views: GX takes it as physical
};

typedef struct {
    uint32_t start, end; // [start, end), GX's (physical) addresses
    const char *what;
} WlGxReachOwner;

typedef struct {
    uint32_t mem2_end; // MEM2's end for GX, physical (WL_GX_REACH_MEM2_END by wl_gx_reach_map_init with 0)
    WlGxReachOwner owner[WL_GX_REACH_OWNERS];
    unsigned owners;
} WlGxReachMap;

typedef enum { WL_GX_REACH_TEXTURE = 0, WL_GX_REACH_TLUT, WL_GX_REACH_COPY, WL_GX_REACH_KINDS } WlGxReachKind;

// The address GX takes for the processor's `cpu` (MEM_VIRTUAL_TO_PHYSICAL: the mirror bits dropped), and in
// *in_view (when not NULL) whether `cpu` lies in a BAT view (0x80000000-0x9FFFFFFF cached, 0xC0000000-0xDFFFFFFF
// uncached: the views whose address less its top bits is the physical one).
uint32_t wl_gx_reach_gx_address(uint32_t cpu, bool *in_view);

// (every address below is GX's: physical, as its registers hold it)
void wl_gx_reach_map_init(WlGxReachMap *map, uint32_t mem2_end);
// `bytes` from `start` named `what` (a string that outlives the map); false when the map is full or the range
// is empty. A range inside another is the innermost for the addresses it holds.
bool wl_gx_reach_owner_add(WlGxReachMap *map, uint32_t start, uint32_t bytes, const char *what);
void wl_gx_reach_owner_gone(WlGxReachMap *map, uint32_t start);
// The innermost owner holding `at`, or NULL.
const WlGxReachOwner *wl_gx_reach_owner_of(const WlGxReachMap *map, uint32_t at);
// What `bytes` from `base` break (WL_GX_REACH_* bits), and the owner its base lies in (NULL: none) in *owner
// when `owner` is not NULL.
unsigned wl_gx_reach_check(const WlGxReachMap *map, uint32_t base, uint64_t bytes, const WlGxReachOwner **owner);

// The bytes GX reads or writes for each: a texture of `mips` levels (each level's tiles: GX.pdf 8.3.1, the
// image size GXGetTexBufferSize returns), a TLUT load into a region of `region_entries` entries (the region's
// size, not the palette's: GXLoadTlut loads what the region holds, 2 bytes an entry, so 512 bytes for the
// 256-entry slots whatever the palette's count; GX.pdf 8.6.3 p76), an EFB copy of w x h as `fmt` (its tiles,
// GXCopyTex: whole tiles written).
uint64_t wl_gx_reach_texture_bytes(WlGxTexFormat fmt, uint32_t width, uint32_t height, uint32_t mips);
uint64_t wl_gx_reach_tlut_bytes(uint32_t region_entries);
uint64_t wl_gx_reach_copy_bytes(WlGxTexFormat fmt, uint32_t width, uint32_t height);
const char *wl_gx_reach_kind_name(WlGxReachKind kind);

// The 32-byte lines of `bytes` from `cached` (the processor's view) whose words differ from `memory` (the same
// bytes read through the uncached mirror: what the GPU wrote), and the offset of the first in *first (`bytes`
// when none). The switch targetverify's compare: a line that differs after an EFB copy's token passed was in the
// processor's cache across the copy (a stale line a read would return, or a modified one a cast-out writes over
// the picture: OS 5.3 p.36, a modified line is written back whenever it is cast out).
size_t wl_gx_reach_lines_differ(const void *cached, const volatile void *memory, size_t bytes, size_t *first);

// ---- the console's tally (armed with fifoverify) ----------------------------------------------------------
typedef struct {
    uint32_t checked[WL_GX_REACH_KINDS], broken[WL_GX_REACH_KINDS];
    uint32_t outside, past_owner, unaligned, not_view; // of the broken, by what they break (one can break several)
    uint32_t next_summary;
    unsigned logged;
} WlGxReachTally;

extern bool wl_gx_reach_armed; // (read by the call sites: one branch until armed)
// Armed (the switch fifoverify) or not; the tally is cleared at arming.
void wl_gx_reach_arm(bool on);
// Memory named for what GX reaches inside it (an arena, a pool), by the processor's pointer (kept as GX's
// address), on every platform (the host keeps the map too: a host test reads it), and its end. Logged
// ("FIFOVERIFY", its GX range) while armed, and the whole map at arming.
void wl_gx_reach_memory(const void *start, size_t bytes, const char *what);
void wl_gx_reach_memory_gone(const void *start);
// One texture bind, TLUT load or EFB copy counted, and checked: by GX's own address as its register holds it
// (wl_gx_reach_note_gx: GX_GetTexObjData's), or by the processor's pointer handed to GX (wl_gx_reach_note: a
// TLUT's entries, a copy's destination). The first WL_GX_REACH_LOGGED offenders logged ("FIFOVERIFY", with
// `draw` and `detail`: a map or slot, a size), the rest counted; a summary at 1, 10, 100... checked. Returns the
// bits broken.
unsigned wl_gx_reach_note_gx(WlGxReachKind kind, uint32_t gx, uint64_t bytes, uint32_t draw, uint32_t detail);
unsigned wl_gx_reach_note(WlGxReachKind kind, const void *base, uint64_t bytes, uint32_t draw, uint32_t detail);
static inline unsigned wl_gx_reach_note_if(WlGxReachKind kind, const void *base, uint64_t bytes, uint32_t draw,
                                           uint32_t detail) {
    return wl_gx_reach_armed ? wl_gx_reach_note(kind, base, bytes, draw, detail) : 0u;
}
static inline unsigned wl_gx_reach_note_gx_if(WlGxReachKind kind, uint32_t gx, uint64_t bytes, uint32_t draw,
                                              uint32_t detail) {
    return wl_gx_reach_armed ? wl_gx_reach_note_gx(kind, gx, bytes, draw, detail) : 0u;
}
const WlGxReachTally *wl_gx_reach_tally(void);
const WlGxReachMap *wl_gx_reach_map(void);

#endif
