// SPDX-License-Identifier: MIT
// The GX state ledger: a verifier that a renderer's helper draws (a clear's quad, a depth kept and written
// back, a target's park, resolve and put-back, a quad of its own) leave GX as the next draw of the renderer
// expects it. GX's state as the calls sent it is kept in slots (the viewport, the scissor, each matrix,
// each vertex attribute's descriptor and format, each texture coordinate generator, colour channel, TEV
// stage, swap table, konst colour, TEV register, texture map ...), each with its value (a hash of the call's
// arguments), who wrote it last (the renderer, or the helper running then) and, for a slot a helper took
// from the renderer, the value it held before. At each primitive of the renderer, each slot the primitive
// reads (the counts it is drawn with decide: the generators below their count, the stages below theirs, the
// maps and swap tables and registers those stages read, the arrays its descriptor indexes ...) that a helper
// wrote, that no renderer's call set again since and whose value is not the one it held before the helper is
// a leak: the draw is drawn through the helper's state. Each is counted once per helper's change, by the
// slot's family and by the helper, and the first logged. A slot the primitive does not read is counted as
// dormant (it is a leak only for a later primitive that reads it before it is set). And at a helper's own
// primitives, each slot it reads that it did not set (its state as the renderer left it) is kept, and
// counted when it differs from what that helper's last primitive was drawn with: a helper drawn through
// state that moves (inherited_varying).
//
// Fed on the console by wrappers of libogc's GX calls (wii/gx_ledger_wii.c, the linker's --wrap: every
// caller of GX in the program, libogc's own calls between its functions aside); on the host by the state
// the host's GX stubs keep (host/gx_ledger_host.c, read at each boundary: what a call set to the value the
// slot held already is not seen there). Off by default (no memory, a load and a branch per GX call on the
// console); on with wl_gx_ledger_enable (the title's switch "gxstate", WL_XB_GXSTATE on the host).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ---- the slots ------------------------------------------------------------------------------------

enum {
    // one slot each
    WL_GX_LEDGER_PROJECTION = 0,
    WL_GX_LEDGER_VIEWPORT,
    WL_GX_LEDGER_SCISSOR,
    WL_GX_LEDGER_BLEND,
    WL_GX_LEDGER_ZMODE,
    WL_GX_LEDGER_ZCOMPLOC,
    WL_GX_LEDGER_ALPHA_COMPARE,
    WL_GX_LEDGER_COLOR_UPDATE,
    WL_GX_LEDGER_ALPHA_UPDATE,
    WL_GX_LEDGER_CULL,
    WL_GX_LEDGER_DITHER,
    WL_GX_LEDGER_ZTEXTURE,
    WL_GX_LEDGER_FOG,
    WL_GX_LEDGER_PIXEL_FORMAT,
    WL_GX_LEDGER_FIELD_MODE,
    WL_GX_LEDGER_CURRENT_MTX, // aux: the position matrix's id
    WL_GX_LEDGER_NUM_TEXGENS, // aux: the count
    WL_GX_LEDGER_NUM_CHANS,
    WL_GX_LEDGER_NUM_TEV_STAGES,
    WL_GX_LEDGER_NUM_IND_STAGES,
    // (not read by a primitive: the copies' and the display's)
    WL_GX_LEDGER_COPY_CLEAR,
    WL_GX_LEDGER_COPY_FILTER,
    WL_GX_LEDGER_TEX_COPY,
    WL_GX_LEDGER_DISP_COPY,
    WL_GX_LEDGER_SINGLES,
    // families: the first slot of each, then its count
    WL_GX_LEDGER_XF_MTX = WL_GX_LEDGER_SINGLES, // the transform unit's matrix memory by id / 3 (positions,
                                                // texture matrices, the identity at 60)
    WL_GX_LEDGER_NRM_MTX = WL_GX_LEDGER_XF_MTX + 21,         // the normal matrices by id / 3
    WL_GX_LEDGER_POST_MTX = WL_GX_LEDGER_NRM_MTX + 10,       // the post-transform matrices by (id - 64) / 3
    WL_GX_LEDGER_VTXDESC = WL_GX_LEDGER_POST_MTX + 20,       // by attribute (GX_VA_*, 0..25); aux: the type
    WL_GX_LEDGER_VAT = WL_GX_LEDGER_VTXDESC + 26,            // by format * 13 + attribute (POS..TEX7, NBT)
    WL_GX_LEDGER_ARRAY = WL_GX_LEDGER_VAT + 8 * 13,          // by attribute
    WL_GX_LEDGER_TEXGEN = WL_GX_LEDGER_ARRAY + 26,           // aux: matrix | post matrix << 8
    WL_GX_LEDGER_CHAN_CTRL = WL_GX_LEDGER_TEXGEN + 8,        // COLOR0, COLOR1, ALPHA0, ALPHA1; aux: on | lights << 8
    WL_GX_LEDGER_AMB_COLOR = WL_GX_LEDGER_CHAN_CTRL + 4,     // by channel pair
    WL_GX_LEDGER_MAT_COLOR = WL_GX_LEDGER_AMB_COLOR + 2,
    WL_GX_LEDGER_LIGHT = WL_GX_LEDGER_MAT_COLOR + 2,
    WL_GX_LEDGER_TEV_ORDER = WL_GX_LEDGER_LIGHT + 8,         // by stage; aux: coord | map << 8 (9 bits) | channel << 20
    WL_GX_LEDGER_TEV_SWAP = WL_GX_LEDGER_TEV_ORDER + 16,     // aux: ras | tex << 8
    WL_GX_LEDGER_TEV_KCSEL = WL_GX_LEDGER_TEV_SWAP + 16,     // aux: the selection
    WL_GX_LEDGER_TEV_KASEL = WL_GX_LEDGER_TEV_KCSEL + 16,
    WL_GX_LEDGER_TEV_COLOR_IN = WL_GX_LEDGER_TEV_KASEL + 16, // aux: a | b << 8 | c << 16 | d << 24
    WL_GX_LEDGER_TEV_COLOR_OP = WL_GX_LEDGER_TEV_COLOR_IN + 16, // aux: the destination register
    WL_GX_LEDGER_TEV_ALPHA_IN = WL_GX_LEDGER_TEV_COLOR_OP + 16,
    WL_GX_LEDGER_TEV_ALPHA_OP = WL_GX_LEDGER_TEV_ALPHA_IN + 16,
    WL_GX_LEDGER_TEV_IND = WL_GX_LEDGER_TEV_ALPHA_OP + 16,
    WL_GX_LEDGER_SWAP_TABLE = WL_GX_LEDGER_TEV_IND + 16,
    WL_GX_LEDGER_KCOLOR = WL_GX_LEDGER_SWAP_TABLE + 4,
    WL_GX_LEDGER_TEV_REG = WL_GX_LEDGER_KCOLOR + 4,          // PREV, REG0..2 (GX_SetTevColor)
    WL_GX_LEDGER_TEXMAP = WL_GX_LEDGER_TEV_REG + 4,
    WL_GX_LEDGER_TLUT = WL_GX_LEDGER_TEXMAP + 8,
    WL_GX_LEDGER_SLOTS = WL_GX_LEDGER_TLUT + 20
};

// the families a leak is counted by: the singles each, then one per family above
enum { WL_GX_LEDGER_GROUPS = WL_GX_LEDGER_SINGLES + 25 };

// GX_VA_* the descriptor and format slots are kept by
enum { WL_GX_LEDGER_VA_POS = 9, WL_GX_LEDGER_VA_NRM = 10, WL_GX_LEDGER_VA_TEX7 = 20, WL_GX_LEDGER_VA_NBT = 25 };

// a format's attribute slot (attribute POS..TEX7 or NBT; -1: none)
static inline int wl_gx_ledger_vat_slot(unsigned format, unsigned attribute) {
    unsigned a = attribute == WL_GX_LEDGER_VA_NBT ? 12u : attribute - WL_GX_LEDGER_VA_POS;

    if (format > 7u || (attribute != WL_GX_LEDGER_VA_NBT && (attribute < WL_GX_LEDGER_VA_POS ||
                                                             attribute > WL_GX_LEDGER_VA_TEX7))) {
        return -1;
    }
    return (int)(WL_GX_LEDGER_VAT + format * 13u + a);
}

// ---- who writes -----------------------------------------------------------------------------------

typedef enum {
    WL_GX_LEDGER_RENDERER = 0,   // the renderer's own calls (anything outside a helper)
    WL_GX_LEDGER_CLEAR,          // a clear's quad (wl_gx_target_clear)
    WL_GX_LEDGER_CLEAR_CHANNELS, // a clear of some channels, the renderer's own quad
    WL_GX_LEDGER_DEPTH_SAVE,     // the back buffer's depth copied out (wl_gx_target_depth_save)
    WL_GX_LEDGER_DEPTH_RESTORE,  // ...and written back (wl_gx_target_depth_restore)
    WL_GX_LEDGER_LIFT,           // a quad of the renderer's over the depth (the stencil's lift)
    WL_GX_LEDGER_TARGET,         // a target taking or giving back the EFB (park, resolve, put back)
    WL_GX_LEDGER_FRAME_BEGIN,    // the frame's start
    WL_GX_LEDGER_PRESENT,        // the frame's end (the display copy, the picture narrowed, kept, streamed)
    WL_GX_LEDGER_MEASURE,        // a measuring draw (the renderer's cull test)
    WL_GX_LEDGER_OTHER,
    WL_GX_LEDGER_WHO
} WlGxLedgerWho;

const char *wl_gx_ledger_who_name(unsigned who);
// A slot's name ("viewport", "TEV stage 1's colour inputs", "vertex format 7's TEX0", ...); its length.
size_t wl_gx_ledger_slot_name(unsigned slot, char *out, size_t size);
// The family a slot is counted by (< WL_GX_LEDGER_GROUPS) and its name.
unsigned wl_gx_ledger_group(unsigned slot);
const char *wl_gx_ledger_group_name(unsigned group);

// ---- use --------------------------------------------------------------------------------------------

// (read by the wrappers before anything else: false costs a load and a branch)
extern bool wl_gx_ledger_active;

// On (the ledger's memory asked for, every slot unknown, the counts zero) or off (given back). false when on
// asked and there is no memory.
bool wl_gx_ledger_enable(bool on);

// A helper's calls begin and end (nested: the outermost names them); the frame's number for the logs.
void wl_gx_ledger_helper_begin(WlGxLedgerWho who);
void wl_gx_ledger_helper_end(void);
void wl_gx_ledger_frame(uint32_t frame);

// A call set `slot` to `value` (a hash of what it sent; wl_gx_ledger_hash), with `aux` decoded for the
// slots that say so; `raw` (up to 4 words, NULL: none) kept for the logs of a single slot.
void wl_gx_ledger_set(unsigned slot, uint32_t value, uint32_t aux, const uint32_t *raw, unsigned raw_words);
// ...only when `value` is not what the slot holds (or it is not known): the host's feed, which reads values
void wl_gx_ledger_set_changed(unsigned slot, uint32_t value, uint32_t aux, const uint32_t *raw, unsigned raw_words);
// Every slot unknown (a display list called, or GX set up again: what GX holds is not known from here on).
void wl_gx_ledger_forget(void);
// A primitive begun in vertex format `format`: checked as the renderer's, or a helper's.
void wl_gx_ledger_primitive(unsigned format);

// (the host's feed) the renderer's primitive about to be checked reads TEV registers `regs` (bit per PREV, REG0..2)
// that its program neither preloads nor writes first
void wl_gx_ledger_note_unowned(uint32_t regs);

// FNV-1a of `words` 32-bit words
uint32_t wl_gx_ledger_hash(const uint32_t *words, unsigned count);

typedef struct {
    uint32_t calls;                            // slot sets seen
    uint32_t helpers[WL_GX_LEDGER_WHO];        // helper episodes by who
    uint32_t helper_primitives[WL_GX_LEDGER_WHO];
    uint32_t primitives;                       // the renderer's primitives checked
    uint32_t leaky_primitives;                 // ...drawn through at least one leak
    uint32_t leaks;                            // slots read through a helper's value (once per change)
    uint32_t leaks_by_who[WL_GX_LEDGER_WHO];
    uint32_t leaks_by_group[WL_GX_LEDGER_GROUPS];
    uint32_t dormant;                          // slots a helper changed that the primitive did not read
    uint32_t unknown_before;                   // slots a helper set whose value before it is not known
    uint32_t inherited_varying;                // a helper's primitive drawn through renderer's state that moved
    uint32_t inherited_by_group[WL_GX_LEDGER_GROUPS];
    uint32_t forgets;
    // (the host's) primitives whose TEV program reads REG0..2 before a stage writes it without preloading it: drawn
    // with what an earlier program, or a helper's quad (a clear's colour is REG0 on the console), left there
    uint32_t tev_unowned_reads;
} WlGxLedgerStats;

void wl_gx_ledger_stats(WlGxLedgerStats *out);
// A status line of the counts so far ("gxstate: ..."); its length.
size_t wl_gx_ledger_summary(char *out, size_t size);

// (the host's: its stubs' state read into the slots at each boundary, host/gx_ledger_host.c; called through
// wl_gx_ledger_sync, which a test of the ledger alone sets NULL; NULL on the console, whose wrappers feed it)
void wl_gx_ledger_host_sync(void);
// (the host's primitive: the check, then the TEV program's registers read and not owned; host/gx_direct_host.c)
void wl_gx_ledger_host_primitive(void);
extern void (*wl_gx_ledger_sync)(void);
