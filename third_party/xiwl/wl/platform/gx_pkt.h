// SPDX-License-Identifier: MIT
// The packet runtime's GX level (xi, slice 2: docs/wii/packet-runtime-design.md sections 3.1, 3.5, 3.6 and 6, with the critique's
// C1 and C6). The PS2's DrawBGModel CALLs a model group's prebuilt packet; here a zone record's state is a few display lists
// called from a draw's runtime hit:
//   - P, the program (the TEV, the raster, the layout's registers, the static texture matrices), and M, one list a texture map
//     (its mode and image registers, the texture flush around them): split from the record's raw list (gx_raw.h's
//     wl_gx_raw_split) and kept in a store by their bytes, so that the records with the same program share one P and those with
//     the same texture copy, sampler and map one M (c216's whole lists were 353-413 KB; deduped they are some 15-40 KB);
//   - the store's lists are 32-byte aligned and written back from the data cache once, at their making (the sync is paid by the
//     next wl_gpu_buffer_sync, a segment's entry); a list given up waits for GX to retire the later of the frame that last called
//     it and the frame current when it was given up (C1: a runtime that CALLs it without stamping it cannot leave GX reading freed
//     memory), in its own memory (no allocation to fail near the MEM2 floor);
//   - the store's bytes are capped (FFXI_GX_ZPKT_LIST_KB): a list over the cap is not made, and its record keeps its whole list.
// wl_pkt_call writes a list's CALL to GX's pipe (the console: wii/gx_pkt_wii.c, no libogc and no shadow touched; the host:
// host/gx_pkt_host.c, a model that keeps the calls for a test to read and decode). The segment's protocol around such calls is
// the direct layer's (gx_direct.h: wl_gx_direct_pkt_*) and the device's (xbox/d3d8/device: wl_d3d8_pkt_*).
#ifndef WL_PLATFORM_GX_PKT_H
#define WL_PLATFORM_GX_PKT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct WlPktList {
    uint64_t hash;
    uint8_t *data;  // 32-byte aligned, written back (the store's)
    uint32_t bytes; // a multiple of 32
    uint32_t refs;  // the records naming it
    uint32_t frame; // the GX frame that last called it (wl_pkt_list_stamp), then the frame it is freed after (given up)
    uint8_t kind;   // 0 P, 1 M (counted apart)
    struct WlPktList *next;   // the bucket's chain; given up: the retire list's
} WlPktList;

enum { WL_PKT_BUCKETS = 256 };

typedef struct WlPktStoreStats {
    uint64_t made[2], shared[2], given_up, freed, refused_cap, refused_memory;
    uint32_t lists[2], bytes[2]; // the lists held and their bytes, P and M
    uint32_t peak_bytes, retiring, retiring_bytes;
} WlPktStoreStats;

typedef struct WlPktStore {
    WlPktList *bucket[WL_PKT_BUCKETS];
    WlPktList *retire; // given up, waiting for GX
    uint32_t bytes, cap;
    WlPktStoreStats st;
} WlPktStore;

void wl_pkt_store_init(WlPktStore *s, uint32_t cap_bytes);
// the list of these bytes (n a multiple of 32): one held already (its count of records one more) or a new one; NULL when it would
// pass the cap or memory is short (counted)
WlPktList *wl_pkt_list_intern(WlPktStore *s, const uint8_t *bytes, uint32_t n, unsigned kind);
// a record's list given back: at its last, it waits for GX to retire max(its stamp, `now`) and is freed then (wl_pkt_store_drain)
void wl_pkt_list_unref(WlPktStore *s, WlPktList *l, uint32_t now);
// the lists GX has retired freed (`all`: every list given up, the store's end or a test's)
void wl_pkt_store_drain(WlPktStore *s, bool all);
// the store's counts, with what it holds and what waits for GX
void wl_pkt_store_stats(const WlPktStore *s, WlPktStoreStats *out);
uint64_t wl_pkt_hash(const uint8_t *b, uint32_t n);
static inline void wl_pkt_list_stamp(WlPktList *l, uint32_t frame) {
    l->frame = frame;
}

// ---- GX's pipe (wii/gx_pkt_wii.c; host/gx_pkt_host.c) -----------------------------------------------------------------
// A list called: GX's CALL_DL (0x40, the list's physical address, its bytes) written to the pipe, nothing of libogc's (its lazy
// state is not flushed: a list writes no register libogc keeps a lazy copy of that the runtime has not accounted for) and no
// shadow forgotten (the segment's exit does it once). The caller has paid the list's write-back (wl_gpu_buffer_sync) since its
// making
void wl_pkt_call(const void *data, uint32_t bytes);
// libogc's dirty word (gx_raw_wii.c's: its lazy bits owed), 0 where it is not known (or on the host)
uint32_t wl_pkt_lazy(void);
// the bits owed written now (GX_Flush), before a segment's first list: the counted case of the design's entry
void wl_pkt_lazy_flush(void);

// the host's model of the pipe (host/gx_pkt_host.c): the calls made since the last reset, in order (a test reads the lists' bytes
// through them and decodes them with WlGxParser)
typedef struct WlPktHostCall {
    const void *data;
    uint32_t bytes;
} WlPktHostCall;
void wl_pkt_host_reset(void);
uint32_t wl_pkt_host_calls(const WlPktHostCall **out);
void wl_pkt_host_set_lazy(uint32_t word); // (a test's: the dirty word the host reports)

#endif
