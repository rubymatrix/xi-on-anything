// SPDX-License-Identifier: MIT
// The texture event trace (the switch "textrace", WL_XB_TEXTRACE on the host): what happened to every texture
// a picture shows, on the console and on the host alike. Two rings of compact events, each with the frame and
// the draw it fell in: a life ring (textures made, made again, evicted, freed, stood in, put off, refused; the
// region table's changes) that keeps a long history, and a hot ring (the draws, the binds at the NV2A's stages
// and at GX's maps with their registers, the TLUT loads, the texture cache's invalidations, the EFB copies)
// that keeps the last few frames (a frame's first bind of each stage and map, and its first load of each map, are
// told whole; the same again in that frame is not: what is bound stays until the next such event). Dumped as text to <dir>/textrace-<N>.txt at a play step's shot (whole) and
// every 10 s (the life events since the last dump and the hot ring's last two frames); read with
// xbox/tools/tex_trace.py. Off, each hook is one load and a branch (WL_TEX_TRACE).
// A dump is copied on the thread that asks (the GPU's, the guest lock held: the events it keeps, a copy as big as the
// rings, taken at the start) and written by the log's writer thread (wl_platform_log_job), so that its caller never
// waits for the card: card 30's dumps, written on the GPU's thread, held the guest lock 25.4 s over 111 of them (one
// 2074 ms). One copy at a time: a dump due while the writer still has the last one waits for a later frame's end.
// The file's bytes are the same either way (the "us" values are times); WL_TEX_TRACE_SYNC is the way before. The events come from the GPU's
// model (one thread at a time, under its lock); wl_tex_trace_request may come from any thread.
#ifndef WL_PLATFORM_TEX_TRACE_H
#define WL_PLATFORM_TEX_TRACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/platform/platform.h"

#ifdef __cplusplus
extern "C" {
#endif

// whether the trace runs (set by wl_tex_trace_start)
extern bool wl_tex_trace_active;
#define WL_TEX_TRACE(call)                                                                                             \
    do {                                                                                                               \
        if (wl_tex_trace_active) {                                                                                     \
            call;                                                                                                      \
        }                                                                                                              \
    } while (0)

// The kinds (the dump names them; xbox/tools/tex_trace.py reads the words of each as listed). Addresses are
// wl_tex_trace_addr's (the low 29 bits: a Wii pointer's physical address, GX's image address << 5).
typedef enum {
    WL_TEX_TRACE_NONE = 0,
    // ---- the life ring ----
    // a texture's image made (or made again): a GX format (WlGxcFormat), w0 guest address, w1 NV2A format
    // word, w2 width | height << 16 (GX's), w3 image, w4 bytes | levels << 24, w5 the guest texels' hash (low
    // 32 bits), w6 the image's hash (0: not hashed)
    WL_TEX_TRACE_MADE = 1,
    // an entry evicted: a 1 when the GPU may still read its image (freed at a later frame), w0 guest address,
    // w1 format word, w3 image, w4 bytes
    WL_TEX_TRACE_EVICT,
    // an image's memory given back: w3 image
    WL_TEX_TRACE_FREE,
    // a texture put off to the frame's end (no image yet): w0 guest address, w1 format word, w2 w | h << 16
    WL_TEX_TRACE_PUT_OFF,
    // no memory for a texture: w0, w1, w2 as put off, w4 bytes
    WL_TEX_TRACE_REFUSED,
    // a stand-in's image written: a stage, w0 guest address, w1 format word, w3 image, w4 bytes, w5 its RGBA
    WL_TEX_TRACE_STANDIN,
    // the texture cache emptied (every image freed)
    WL_TEX_TRACE_CLEAR,
    // GX's texture memory regions laid out again: a the layout (WlGxTmemLayout), w0 1 for libogc's
    WL_TEX_TRACE_REGIONS,
    // a bound image whose bytes changed since it was made (option 2): w0 guest address, w3 image, w4 bytes,
    // w5 the hash it was made with, w6 the hash now
    WL_TEX_TRACE_CHANGED,
    WL_TEX_TRACE_LIFE_KINDS, // (the kinds below go to the hot ring)
    // ---- the hot ring ----
    // a draw (after its binds; the events after it have the next draw's number): a flags (1 hidden for a
    // texture, 2 approximated), w0 the pixel program's hash, w1 texcoords | colours << 8 | channels << 12,
    // w2..w5 stages 0-3's guest addresses (0: none bound), w6 the stages the program wants
    WL_TEX_TRACE_DRAW = 16,
    // an NV2A stage's texture bound: a stage, w0 guest address, w1 format word, w2 GX width | height << 16,
    // w3 image (0: none), w4 GX format | levels << 8 | min filter << 16 | mag filter << 24, w5 the causes
    // (textures seen's bits: made, made again, put off, stood in, hidden, ...), w6 the entry's serial (a
    // stand-in's RGBA)
    WL_TEX_TRACE_BIND,
    // GX map bound: a logical map | map << 3 | held << 6 (held: the map holds it, nothing loaded), w0..w6 the
    // map's registers as last loaded (mode 0, mode 1, image 0, even, odd, image 3, TLUT; held: what it reads)
    WL_TEX_TRACE_GX_MAP,
    // GX map loaded: a map | register count << 4, w0..w6 the registers (as WL_TEX_TRACE_GX_MAP's)
    WL_TEX_TRACE_GX_LOAD,
    // a TLUT loaded: a slot, w0 entries' address, w1 bytes, w2 format, w3 the entries' hash
    WL_TEX_TRACE_TLUT,
    // GX's texture cache invalidated: a 0 all (w0..w1 a region's address and bytes otherwise)
    WL_TEX_TRACE_INVALIDATE,
    // GX's maps forgotten by wl/platform's own loads: w0 the maps
    WL_TEX_TRACE_FORGET,
    // an EFB copy: a what (WlTexTraceCopy), w0 destination, w1 w | h << 16, w2 GX format, w3 bytes, w4 column x
    WL_TEX_TRACE_COPY,
    // a frame's end: w0 its draws, w1 GX's texture invalidations in it
    WL_TEX_TRACE_FRAME,
    WL_TEX_TRACE_KINDS
} WlTexTraceKind;

typedef enum {
    WL_TEX_TRACE_COPY_PARK = 1,   // the back buffer's colour parked for a target
    WL_TEX_TRACE_COPY_PARK_Z,     // its depth
    WL_TEX_TRACE_COPY_RESOLVE,    // a target's pixels into its memory
    WL_TEX_TRACE_COPY_KEPT,       // the finished frame kept at its address (a picture shown read back)
    WL_TEX_TRACE_COPY_RESTORE,    // the parked back buffer drawn back (a read of the parked blocks)
} WlTexTraceCopy;

enum {
    WL_TEX_TRACE_WORDS = 7,
    // options (the switch file's number): images not hashed at make; images hashed again at their first
    // bind of a frame (WL_TEX_TRACE_CHANGED); the dumps written on the GPU's thread as before 2026-10-27 (no
    // copy: the rings' size less memory, and the caller waits for the card)
    WL_TEX_TRACE_NO_HASH = 1u,
    WL_TEX_TRACE_VERIFY = 2u,
    WL_TEX_TRACE_SYNC = 4u,
};

typedef struct WlTexTraceEvent {
    uint32_t seq, frame;
    uint16_t draw;
    uint8_t kind, a;
    uint32_t w[WL_TEX_TRACE_WORDS];
} WlTexTraceEvent;

// The trace started afresh: its files in `dir`, `options` WL_TEX_TRACE_*; the rings' memory (about 330 KB) and the
// dumps' copy (as much again; none with WL_TEX_TRACE_SYNC, or the dumps written on the caller when the heap has none)
// taken now.
WlResult wl_tex_trace_start(const char *dir, uint32_t options);
// Before each dump's name, <dir>/<prefix>textrace-<N>.txt (a program run several times on one card, each run its own
// name, keeps every run's dumps); NULL or "": none. Kept across starts; set before or after one.
void wl_tex_trace_name(const char *prefix);
void wl_tex_trace_stop(void);
uint32_t wl_tex_trace_options(void);
// an address as the trace keeps it (the low 29 bits)
static inline uint32_t wl_tex_trace_addr(const void *p) {
    return (uint32_t)((uintptr_t)p & 0x1FFFFFFFu);
}
// FNV-1a over `bytes` (TLUTs, programs)
uint32_t wl_tex_trace_hash(const void *bytes, size_t count);

// an event of `kind` (words beyond `count` zero); a WL_TEX_TRACE_DRAW moves on to the next draw
void wl_tex_trace_event(WlTexTraceKind kind, uint8_t a, const uint32_t *w, unsigned count);
void wl_tex_trace_event1(WlTexTraceKind kind, uint8_t a, uint32_t w0);
// the hooks of the GX layer (gx_shadow.c, gx_direct_*.c, gx_target.c)
void wl_tex_trace_gx_map(uint32_t logical, uint32_t map, bool held);
void wl_tex_trace_gx_load(uint32_t map, const uint32_t *regs, unsigned count);
void wl_tex_trace_forget(uint32_t maps); // (none forgotten: nothing told)
void wl_tex_trace_tlut(uint32_t slot, const void *entries, uint32_t bytes, uint32_t format);
void wl_tex_trace_copy(WlTexTraceCopy what, const void *dst, uint32_t x, uint32_t w, uint32_t h, uint32_t format,
                       size_t bytes);
// The pixel program's words as the draws after it read them (the next WL_TEX_TRACE_DRAW's w0).
void wl_tex_trace_program(const uint32_t *words, unsigned count, uint32_t extra);
uint32_t wl_tex_trace_program_hash(void);
// A frame's end (the GPU model's): a dump asked for, or one every 10 s, copied now and written by the writer thread
// (the line "<path> (<label>, frame F): N us with the lock held ..." once it is written).
void wl_tex_trace_frame_end(void);
// A dump asked for (a play step's shot, `label` its name): written at the end of the frame after the next,
// so that the frame the picture shows and the one after are whole in it. Any thread.
void wl_tex_trace_request(const char *label);
// The dump now (tests; after the last one is written): `whole` the whole rings, else what came since the last,
// `label` in its header; the file's number, or -1 (a failure known when it returns: the host, the writer off).
int wl_tex_trace_dump(const char *label, bool whole);
// the trace's frame and the draw it is at (the next draw's number)
uint32_t wl_tex_trace_frame(void);
uint32_t wl_tex_trace_draw(void);

#ifdef __cplusplus
}
#endif

#endif
