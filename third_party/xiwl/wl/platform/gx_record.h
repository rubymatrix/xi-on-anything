// SPDX-License-Identifier: MIT
// The GX recording: exactly what the program sent to GX for a frame, its FIFO's bytes as the command processor reads
// them, and every range of main memory those commands make GX read (indexed vertex arrays, the TEV's textures, TLUT
// loads, display lists, indexed XF loads), as main memory held them; a host player (xbox/tools/gxfifo_play.c) draws
// it through wl/gxsoft and compares with the console's own picture of the same frame, which the recording carries.
// So a frame drawn wrong on the console is split in two: the host's picture of the same game frame against the
// player's says whether our processor side made other GX commands on the Wii; the player's against the console's
// says whether GX draws the same commands otherwise.
//
// This file is the part free of libogc (host-tested with synthetic bytes): a register file of GX's three units as
// the bytes set them (BP with its mask register 0xFE, CP, XF's memory and registers), a parser fed the FIFO's bytes
// in pieces as they come (a command cut between two pieces is kept until it is whole; a primitive's vertices are
// walked one at a time), and the recorder that writes the file. The console's side (wii/gx_record_wii.c) reads the
// FIFO's ring behind the PI's write pointer: in the "shadow" from GX_Init on (the state only: what was set before a
// recorded frame is in its snapshot), then for the recorded frame the bytes and the memory too.
//
// The file (all numbers little-endian; the FIFO's own bytes as GX reads them, big-endian): "WLGXFIFO", u32 version
// (1), then records of a tag byte, a u32 length and that many bytes:
//   'I' text: "key value" lines (the frame, the picture's set-up: fb_width, efb_height, narrow, pic_x, pillar_x,
//       pillar_w; the build)                  'S' the register file at the frame's start (WlGxRegs, as below)
//   'T' u32 TMEM offset, the TLUT bytes held there at the start (each slot a load wrote before the frame); since
//       2026-10-30 the offset's bit 31 (WL_GX_RECORD_TLUT_LOADED) says the bytes are those the load read, kept as it
//       was seen; without it they are its memory at the frame's start, which may hold something else by then (card
//       39: the test title's bump maps' one palette, loaded once and never again, its memory reused by a texture since)
//   'M' u32 GX (physical) address, then memory's bytes there: what the commands after it read
//   'C' FIFO bytes, in order (a command may be cut between two records)
//   'B' u32 count, u32 rows a band, u32 band addresses: the console picture's copies (gx_wii.c's end of the frame)
//   'P' u32 width, u32 rows, u32 frame: the console's picture of the frame follows, a 'Q' record a band: the band's
//       memory as GX's copy wrote it (GX's RGBA8 tiles; wl_gx_tex_bytes(RGBA8, width, rows a band) bytes, of which a
//       narrow copy writes its own columns' tiles: the EFB at the frame's end, its overlay drawn); since 2026-10-30
//       then u32 flags (WL_GX_PICTURE_*: what the recorder found), u32 the copy's EFB column, u32 its width, u32 the
//       column a widened band holds it from (an older 'P' is the first three alone). The bands are filled with
//       WL_GX_PICTURE_FILL before the copy: a line still holding it was never written
//   'E' u32 command bytes, u32 memory records, u32 memory bytes (low 32 bits), u32 ranges skipped as written by
//       the frame's own EFB copies, u32 ranges unreadable, u32 commands GX does not know (out of step)
// The 'S' payload: u32 count of BP words (256), the BP words, u32 count of CP words (256), the CP words, u32 count of
// XF words (0x1058: memory 0x0000-0x0FFF, registers 0x1000-0x1057), the XF words, then each part's known bits (BP's
// 8 words, CP's 8, XF's 0x1058 / 32 rounded up): a register the shadow never saw written is not known; then the TEV's
// colour registers and konst colours (WlGxRegs.tev_reg, tev_konst: 16 words).
#ifndef WL_PLATFORM_GX_RECORD_H
#define WL_PLATFORM_GX_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl/base/base.h"

#define WL_GX_RECORD_VERSION 1u
#define WL_GX_XF_WORDS 0x1058u
#define WL_GX_XF_KNOWN_WORDS ((WL_GX_XF_WORDS + 31u) / 32u)

// GX's registers as the commands set them
typedef struct WlGxRegs {
    uint32_t bp[256], cp[256], xf[WL_GX_XF_WORDS];
    uint32_t bp_known[8], cp_known[8], xf_known[WL_GX_XF_KNOWN_WORDS];
    uint32_t bp_mask; // BP 0xFE: the next BP write's mask (0xFFFFFF after any other)
    // BP 0xE0-0xE7 are two register sets, told apart by bit 23 of each write: the TEV's colour registers (PREV,
    // REG0-2: RA at 0xE0 + 2n, BG at 0xE1 + 2n) and the konst colours (bit 23 set); bp[] keeps the last write alone
    uint32_t tev_reg[8], tev_konst[8];
} WlGxRegs;

static inline bool wl_gx_regs_bp_known(const WlGxRegs *r, unsigned reg) {
    return (r->bp_known[(reg & 0xFFu) >> 5] >> (reg & 31u)) & 1u;
}
static inline bool wl_gx_regs_cp_known(const WlGxRegs *r, unsigned reg) {
    return (r->cp_known[(reg & 0xFFu) >> 5] >> (reg & 31u)) & 1u;
}
static inline bool wl_gx_regs_xf_known(const WlGxRegs *r, unsigned address) {
    return address < WL_GX_XF_WORDS && ((r->xf_known[address >> 5] >> (address & 31u)) & 1u);
}

void wl_gx_regs_init(WlGxRegs *r);
// A vertex's bytes in vertex format `format` by the CP's descriptor and formats (0: not known)
uint32_t wl_gx_regs_vertex_bytes(const WlGxRegs *r, unsigned format);

// An indexed attribute of a vertex: where its index lies in the vertex's bytes, its size (1 or 2), the CP array it
// reads (0 position, 1 normal, 2-3 colours, 4-11 coordinates) and the element's bytes there
typedef struct {
    uint8_t offset, size, array;
    uint16_t element;
} WlGxIndexField;
// The indexed attributes of format `format` (at most 16 fields: a normal of three indices has three); their count
unsigned wl_gx_regs_index_fields(const WlGxRegs *r, unsigned format, WlGxIndexField out[16]);

// a texture map's size in memory by its registers (the levels its filter and maximum LOD reach), 0 for none
uint32_t wl_gx_regs_texture_bytes(const WlGxRegs *r, unsigned map, uint32_t *address);
// a GX texture format's level of `w` x `h` texels, in bytes (its tiles)
uint32_t wl_gx_tex_level_bytes(unsigned gx_format, uint32_t w, uint32_t h);

// ---- the parser -----------------------------------------------------------------------------------------------

typedef struct WlGxParseHooks {
    void *user;
    // a BP register written (the mask applied; `old` its value before), after the register file took it
    void (*bp)(void *user, uint32_t reg, uint32_t old, uint32_t value);
    // XF written at `address` (a load's words one by one, an indexed load's from memory), after the file took it
    void (*xf)(void *user, uint32_t address, uint32_t value);
    // a CP register written, after the file took it
    void (*cp)(void *user, uint32_t reg, uint32_t value);
    // a primitive whole: its opcode (kind | format), its vertex count, its vertices' bytes (`count` x `size`).
    // NULL: the vertices are walked one at a time and never kept whole (the console)
    void (*primitive)(void *user, uint8_t opcode, uint32_t count, const uint8_t *vertices, uint32_t size);
    // a primitive's indexed attribute: array `array` read from index `lo` to `hi` (an index of all ones skipped)
    void (*indexed)(void *user, unsigned array, uint32_t lo, uint32_t hi, uint32_t element);
    // the vertex cache invalidated (0x48), a display list called (0x40: its bytes are parsed through `read` when
    // it gives them, else counted in `lists_unread`)
    void (*command)(void *user, uint8_t opcode, uint32_t a, uint32_t b);
    // memory GX reads (an indexed XF load's words, a display list's bytes): false when it cannot be read
    bool (*read)(void *user, uint32_t address, void *dst, uint32_t bytes);
} WlGxParseHooks;

typedef struct WlGxParser {
    WlGxRegs *regs;
    WlGxParseHooks hooks;
    // a command cut by the end of a piece: its bytes so far
    uint8_t part[96];
    uint32_t part_n, part_need;
    // a primitive under way: its opcode, vertices left, the vertex being filled
    bool in_primitive;
    uint8_t opcode;
    uint32_t count, left, vsize, vfill;
    uint8_t vertex[256];
    unsigned fields;
    WlGxIndexField field[16];
    uint32_t lo[16], hi[16];
    uint8_t *whole; // the primitive's vertices kept whole (hooks.primitive)
    uint32_t whole_cap, whole_n;
    unsigned depth; // display lists inside display lists
    // what was read
    uint64_t bytes, commands, primitives, vertices;
    uint32_t bad, unknown_size, lists, lists_unread, xf_indexed_unread, skipped_indices;
    bool lost; // a command GX does not know, or a primitive of an unknown size: what follows is not read
} WlGxParser;

void wl_gx_parser_init(WlGxParser *p, WlGxRegs *regs, const WlGxParseHooks *hooks);
void wl_gx_parser_free(WlGxParser *p); // (the whole primitives' buffer)
// Feeds `n` bytes; returns false once lost (nothing more is read until wl_gx_parser_resume)
bool wl_gx_parser_feed(WlGxParser *p, const uint8_t *b, uint32_t n);
// After a loss: reading starts again at the next byte fed, as a command's first (the state as it was)
void wl_gx_parser_resume(WlGxParser *p);

// ---- the recorder ---------------------------------------------------------------------------------------------

// 'T''s offset word: the bytes are the load's own (kept when it was seen), not its memory at the frame's start
#define WL_GX_RECORD_TLUT_LOADED 0x80000000u

typedef struct WlGxRecordSink {
    void *user;
    // the file's bytes in order (an error ends the recording)
    WlResult (*write)(void *user, const void *data, uint32_t bytes);
} WlGxRecordSink;

enum {
    WL_GX_RECORD_SEEN = 1024,  // memory ranges told apart within one recording (more: written again each time)
    WL_GX_RECORD_COPIES = 64,  // EFB copies' destinations kept within one recording
    WL_GX_RECORD_TLUTS = 64,   // TLUT loads the shadow keeps (their TMEM offsets and memory)
    WL_GX_RECORD_TLUT_BYTES = 512, // of a load, the bytes kept as it read them (256 entries; a larger one: memory)
    WL_GX_RECORD_RANGE_MAX = 4u << 20 // a range larger than this is not one GX reads (counted, not written)
};

typedef struct WlGxRecordStats {
    uint64_t command_bytes, memory_bytes;
    uint32_t memory_records, memory_again; // ranges written; of them, ranges written again (changed)
    uint32_t memory_same;                  // ranges found unchanged
    uint32_t copy_skipped, unreadable, too_large;
    uint32_t tluts;      // TLUT slots written at the start
    uint32_t tluts_kept; // ...of them, with the bytes their load read (WL_GX_RECORD_TLUT_LOADED); the rest from memory
} WlGxRecordStats;

typedef struct WlGxRecorder {
    WlGxRegs regs;
    WlGxParser parser;
    bool recording;
    WlResult error;
    WlGxRecordSink sink;
    // main memory as GX reads it (the console: its uncached mirror), [address, address + bytes) into dst; false
    // when it is not memory
    bool (*read)(void *user, uint32_t address, void *dst, uint32_t bytes);
    void *read_user;
    WlGxRecordStats stats;
    // the TLUT loads seen: TMEM offset (512-byte units), entries' bytes, memory address, and the bytes the load read
    // (kept: true) as the shadow saw it
    struct {
        uint16_t tmem;
        bool kept;
        uint32_t bytes, address;
        uint8_t data[WL_GX_RECORD_TLUT_BYTES];
    } tlut[WL_GX_RECORD_TLUTS];
    unsigned tluts;
    struct {
        uint32_t address, bytes, hash;
    } seen[WL_GX_RECORD_SEEN];
    unsigned seen_n;
    struct {
        uint32_t start, end;
    } copy[WL_GX_RECORD_COPIES];
    unsigned copies;
    uint8_t piece[4096];
} WlGxRecorder;

// The shadow from the first command on (the state only; GX's power-on values are not known), memory read through
// `read` (an indexed XF load's words, a display list's bytes, the recording's ranges)
void wl_gx_recorder_init(WlGxRecorder *rec, bool (*read)(void *user, uint32_t address, void *dst, uint32_t bytes),
                         void *user);
// The FIFO's bytes, in order: the state followed; while recording, the bytes written ('C') and the memory they read
// ('M' before them). False once the stream is out of step (wl_gx_recorder_lost).
bool wl_gx_recorder_feed(WlGxRecorder *rec, const uint8_t *b, uint32_t n);
bool wl_gx_recorder_lost(const WlGxRecorder *rec);
// A recording begun: the header, `info` ('I'), the register file ('S') and the TLUTs ('T') written to `sink`
WlResult wl_gx_recorder_begin(WlGxRecorder *rec, const WlGxRecordSink *sink, const char *info);
// A record of the caller's ('B', 'P'): its tag, then `a` (a_bytes) and `b` (b_bytes) as one record
WlResult wl_gx_recorder_put(WlGxRecorder *rec, char tag, const void *a, uint32_t a_bytes, const void *b,
                            uint32_t b_bytes);
// The recording ended ('E'); the shadow goes on
WlResult wl_gx_recorder_end(WlGxRecorder *rec);

// ---- the console's picture ('P', 'Q') ------------------------------------------------------------------------------
//
// The bands are the recorder's own (never a shot's: wl_gx_shot_done widens a narrow shot's bands in place to the
// framebuffer's width, and card 38's menu.gxf, its bands shared with a set's shot, came back so: 640-wide rows read
// as the 480 copied, garbled bands). What the recorder found in them goes in 'P'; a picture with any SUSPECT flag is
// not the frame's as GX copied it, and the player says so beside its compare.
enum {
    WL_GX_PICTURE_NOT_COPIED = 1u,   // a band the frame's end never copied the EFB to
    WL_GX_PICTURE_NOT_WRITTEN = 2u,  // lines of a band's copy still hold the fill (GX never wrote them)
    WL_GX_PICTURE_OVERWRITTEN = 4u,  // bytes past a band's copy changed after it (another writer)
    WL_GX_PICTURE_WIDTHS = 8u,       // the bands copied at unequal widths
    WL_GX_PICTURE_OTHER_FRAME = 16u, // the shot slot's picture taken in another frame (switch gxfifoshared)
    WL_GX_PICTURE_WIDENED = 32u,     // a narrow copy widened in place to the width, its bars black (a layout)
    WL_GX_PICTURE_SUSPECT = 0x1Fu
};
#define WL_GX_PICTURE_FILL "WGQC" // (a band's bytes before its copy, these four over and over)

// One band of a console picture (`bytes` of it, GX's RGBA8 tiles of `rows` rows) judged: its EFB copy `copy_w` wide
// writes the first tiles of copy_w x rows; widened in place (wl_gx_shot_done), the band holds `width` columns, the
// copy's from `left`, the others opaque black. `filled`: the band was filled with WL_GX_PICTURE_FILL before the copy
// (else only WIDENED is told: an older recording). Gives WL_GX_PICTURE_NOT_WRITTEN, _OVERWRITTEN and _WIDENED.
uint32_t wl_gx_picture_band_check(const uint8_t *band, uint32_t bytes, uint32_t rows, uint32_t copy_w, uint32_t width,
                                  uint32_t left, bool filled);
// the flags' names, comma-separated, into buf ("none" for 0)
const char *wl_gx_picture_flags_text(uint32_t flags, char *buf, size_t size);

// ---- the console's recording (wii/gx_record_wii.c; the host has no FIFO: WL_ERR_UNSUPPORTED, never busy) ----------
//
// Armed before wl_gx_init (a title folder's switch: xbox/runtime/gxfifo.h), the shadow reads every command from
// GX_Init's first on (one decode of the commands a frame: about what fifoverify's rules cost, vertex data skipped by
// its size). A request records the next frame begun, from its wl_gx_begin_frame to the next one's (its end_frame's
// overlay, picture copies and display copy inside), into `path` through the log's writer (log_writer.h), the console's
// picture of that frame with it (a shot of its EFB in bands, 'B' and 'P'); `info` is added to the 'I' text. While
// recording, the ring is read at each primitive's end, so memory is taken right after the draw that reads it; the
// frame runs slower (its memory read uncached and written to the card), and the frames after it until the picture is
// done and the file closed. Logs under "GXREC": the request, the recording's numbers, the file written.
void wl_gx_record_arm(void);
bool wl_gx_record_armed(void);
WlResult wl_gx_record_request(const char *path, const char *info);
// a request under way (asked, recording, or its picture not yet done)
bool wl_gx_record_busy(void);
// recordings written in all
uint32_t wl_gx_record_written(void);
// The picture's bands copied through the shot's request (wl_gx_shot_request_bands) as before 2026-10-30, shared with
// the program's shots and widened by them (the switch gxfifoshared: xbox/runtime/gxfifo.h); off, the default: the
// recorder's own copy at the frame's end (wl_gx_wii_record_copy)
void wl_gx_record_picture_shared(bool on);

// The picture's bands' memory (the Wii: the EFB of a recorded frame copied as RGBA8 tiles, 16 rows a band, 40 KB at
// 640 wide, 1.2 MB at 480 rows) lent by the title (since card 38, 2026-10-30, whose recorder asked the heap for its 30
// bands at each recording and found them for 2 of 42: the heap at 264 KB free, its largest piece 45 KB). `take`
// true: `count` bands of `band_bytes` (32-byte aligned) into `band`, WL_OK, or WL_ERR_AGAIN while the lender's
// memory is busy (the recording waits a frame and asks again, WL_GX_RECORD_LEND_WAIT frames at most), or another
// error: not lent (the heap asked, as before). `take` false: given back (the picture written or the recording
// ended). Called on the thread that begins GX's frames. NULL (the default): the heap's, band by band.
typedef WlResult (*WlGxRecordLendFn)(void *user, bool take, void **band, uint32_t count, uint32_t band_bytes);
void wl_gx_record_lender(WlGxRecordLendFn lend, void *user);
#define WL_GX_RECORD_LEND_WAIT 600u // frames a recording waits for the lender (10 s at 60)

#endif
