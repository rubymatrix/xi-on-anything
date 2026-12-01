// SPDX-License-Identifier: MIT
// The GX state ledger (gx_ledger.h): the slots, who wrote them, and the checks at each primitive.
#include "wl/platform/gx_ledger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wl/base/base.h"

#define TAG "gxstate"

bool wl_gx_ledger_active;

enum {
    F_KNOWN = 1u << 0,      // the slot's value is known (a call set it since the ledger began or forgot)
    F_PRE_KNOWN = 1u << 1,  // ...and the value before the helper that holds it
    F_LEAK = 1u << 2,       // this change counted as a leak
    F_DORMANT = 1u << 3,    // ...as dormant
    F_UNKNOWN = 1u << 4,    // ...as a helper's change of a slot not known before
    F_LISTED = 1u << 5,     // in the list of the slots a helper holds
};

// (the logs: so many of each kind, then the counts alone)
enum { LEAKS_LOGGED = 16, VARYING_LOGGED = 12, UNKNOWN_LOGGED = 6 };

typedef struct {
    uint32_t value, aux, pre_value, pre_aux;
    uint32_t episode; // the helper's episode that wrote it last (0: the renderer)
    uint8_t who, flags;
} Slot;

typedef struct {
    Slot slots[WL_GX_LEDGER_SLOTS];
    uint32_t raw[WL_GX_LEDGER_SINGLES][4], pre_raw[WL_GX_LEDGER_SINGLES][4];
    uint8_t raw_words[WL_GX_LEDGER_SINGLES], pre_raw_words[WL_GX_LEDGER_SINGLES];
    uint16_t list[WL_GX_LEDGER_SLOTS]; // the slots whose writer is (or was, until the next primitive) a helper
    unsigned list_count;
    // what each helper's primitives read of the state it did not set: the value, and whether one was seen
    uint32_t inherited[WL_GX_LEDGER_WHO][WL_GX_LEDGER_SLOTS];
    uint8_t inherited_seen[WL_GX_LEDGER_WHO][(WL_GX_LEDGER_SLOTS + 7) / 8];
    unsigned depth;
    uint8_t who;
    uint32_t episode;
    uint32_t frame, frame_primitives;
    WlGxLedgerStats stats;
    unsigned leaks_logged, varying_logged, unknown_logged, unowned_logged, dormant_logged;
} Ledger;

static Ledger *L;

static const char *const k_who[WL_GX_LEDGER_WHO] = {
    "the renderer", "a clear", "a clear of some channels", "the depth's save", "the depth's put-back", "the lift",
    "a target's park, resolve or put-back", "the frame's start", "the frame's end", "the cull test", "a helper"};

static const char *const k_singles[WL_GX_LEDGER_SINGLES] = {
    "projection",   "viewport",     "scissor",      "blend",           "depth mode",       "depth compare place",
    "alpha compare", "colour update", "alpha update", "cull mode",       "dither",           "Z texture",
    "fog",          "pixel format", "field mode",   "current matrix",  "texgen count",     "channel count",
    "TEV stage count", "indirect stage count", "copy clear", "copy filter", "texture copy", "display copy"};

static const struct {
    uint16_t first, count;
    const char *name;
} k_families[WL_GX_LEDGER_GROUPS - WL_GX_LEDGER_SINGLES] = {
    {WL_GX_LEDGER_XF_MTX, 21, "transform matrix"},
    {WL_GX_LEDGER_NRM_MTX, 10, "normal matrix"},
    {WL_GX_LEDGER_POST_MTX, 20, "post-transform matrix"},
    {WL_GX_LEDGER_VTXDESC, 26, "vertex descriptor"},
    {WL_GX_LEDGER_VAT, 8 * 13, "vertex format"},
    {WL_GX_LEDGER_ARRAY, 26, "array"},
    {WL_GX_LEDGER_TEXGEN, 8, "texgen"},
    {WL_GX_LEDGER_CHAN_CTRL, 4, "channel control"},
    {WL_GX_LEDGER_AMB_COLOR, 2, "ambient colour"},
    {WL_GX_LEDGER_MAT_COLOR, 2, "material colour"},
    {WL_GX_LEDGER_LIGHT, 8, "light"},
    {WL_GX_LEDGER_TEV_ORDER, 16, "TEV order"},
    {WL_GX_LEDGER_TEV_SWAP, 16, "TEV swap mode"},
    {WL_GX_LEDGER_TEV_KCSEL, 16, "TEV konst colour selection"},
    {WL_GX_LEDGER_TEV_KASEL, 16, "TEV konst alpha selection"},
    {WL_GX_LEDGER_TEV_COLOR_IN, 16, "TEV colour inputs"},
    {WL_GX_LEDGER_TEV_COLOR_OP, 16, "TEV colour op"},
    {WL_GX_LEDGER_TEV_ALPHA_IN, 16, "TEV alpha inputs"},
    {WL_GX_LEDGER_TEV_ALPHA_OP, 16, "TEV alpha op"},
    {WL_GX_LEDGER_TEV_IND, 16, "TEV indirect"},
    {WL_GX_LEDGER_SWAP_TABLE, 4, "swap table"},
    {WL_GX_LEDGER_KCOLOR, 4, "konst colour"},
    {WL_GX_LEDGER_TEV_REG, 4, "TEV register"},
    {WL_GX_LEDGER_TEXMAP, 8, "texture map"},
    {WL_GX_LEDGER_TLUT, 20, "TLUT"},
};

_Static_assert(WL_GX_LEDGER_TLUT + 20 == WL_GX_LEDGER_SLOTS, "the families cover the slots");

const char *wl_gx_ledger_who_name(unsigned who) {
    return who < WL_GX_LEDGER_WHO ? k_who[who] : "?";
}

unsigned wl_gx_ledger_group(unsigned slot) {
    unsigned f;

    if (slot < WL_GX_LEDGER_SINGLES) {
        return slot;
    }
    for (f = 0; f < WL_GX_LEDGER_GROUPS - WL_GX_LEDGER_SINGLES; f++) {
        if (slot >= k_families[f].first && slot < k_families[f].first + k_families[f].count) {
            return WL_GX_LEDGER_SINGLES + f;
        }
    }
    return WL_GX_LEDGER_GROUPS - 1u;
}

const char *wl_gx_ledger_group_name(unsigned group) {
    if (group < WL_GX_LEDGER_SINGLES) {
        return k_singles[group];
    }
    return group < WL_GX_LEDGER_GROUPS ? k_families[group - WL_GX_LEDGER_SINGLES].name : "?";
}

size_t wl_gx_ledger_slot_name(unsigned slot, char *out, size_t size) {
    static const char *const attrs[13] = {"POS",  "NRM",  "CLR0", "CLR1", "TEX0", "TEX1", "TEX2",
                                          "TEX3", "TEX4", "TEX5", "TEX6", "TEX7", "NBT"};
    unsigned g = wl_gx_ledger_group(slot), i;
    int n;

    if (size == 0) {
        return 0;
    }
    if (slot < WL_GX_LEDGER_SINGLES) {
        n = snprintf(out, size, "%s", k_singles[slot]);
    } else if (g >= WL_GX_LEDGER_GROUPS) {
        n = snprintf(out, size, "slot %u", slot);
    } else {
        i = slot - k_families[g - WL_GX_LEDGER_SINGLES].first;
        if (slot >= WL_GX_LEDGER_VAT && slot < WL_GX_LEDGER_ARRAY) {
            n = snprintf(out, size, "vertex format %u's %s", i / 13u, attrs[i % 13u]);
        } else if (slot >= WL_GX_LEDGER_XF_MTX && slot < WL_GX_LEDGER_NRM_MTX) {
            n = snprintf(out, size, "transform matrix %u", i * 3u);
        } else if (slot >= WL_GX_LEDGER_TEV_ORDER && slot < WL_GX_LEDGER_SWAP_TABLE) {
            n = snprintf(out, size, "TEV stage %u's %s", i, k_families[g - WL_GX_LEDGER_SINGLES].name + 4);
        } else {
            n = snprintf(out, size, "%s %u", k_families[g - WL_GX_LEDGER_SINGLES].name, i);
        }
    }
    return n < 0 ? 0u : (size_t)n < size ? (size_t)n : size - 1u;
}

uint32_t wl_gx_ledger_hash(const uint32_t *words, unsigned count) {
    uint32_t h = 2166136261u;
    unsigned i, b;

    for (i = 0; i < count; i++) {
        for (b = 0; b < 4; b++) {
            h ^= (words[i] >> (8u * b)) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

bool wl_gx_ledger_enable(bool on) {
    if (!on) {
        wl_gx_ledger_active = false;
        free(L);
        L = NULL;
        return true;
    }
    if (L == NULL) {
        L = calloc(1, sizeof *L);
        if (L == NULL) {
            WL_LOG_W(TAG, "no memory for the GX state ledger (%u bytes): not checked", (unsigned)sizeof *L);
            return false;
        }
    }
    wl_gx_ledger_active = true;
    return true;
}

#if defined(__wii__)
void (*wl_gx_ledger_sync)(void);
#else
void (*wl_gx_ledger_sync)(void) = wl_gx_ledger_host_sync;
#endif

static void sync(void) {
    if (wl_gx_ledger_sync != NULL) {
        wl_gx_ledger_sync();
    }
}

void wl_gx_ledger_helper_begin(WlGxLedgerWho who) {
    if (L == NULL) {
        return;
    }
    if (L->depth == 0) {
        sync(); // (the host: the renderer's state before the helper)
        L->who = (uint8_t)(who < WL_GX_LEDGER_WHO ? who : WL_GX_LEDGER_OTHER);
        L->episode++;
        L->episode = L->episode != 0 ? L->episode : 1u;
        L->stats.helpers[L->who]++;
    }
    L->depth++;
}

void wl_gx_ledger_helper_end(void) {
    if (L == NULL || L->depth == 0) {
        return;
    }
    if (L->depth == 1) {
        sync(); // (the host: what the helper left)
    }
    L->depth--;
}

void wl_gx_ledger_frame(uint32_t frame) {
    if (L != NULL) {
        L->frame = frame;
        L->frame_primitives = 0;
    }
}

void wl_gx_ledger_set(unsigned slot, uint32_t value, uint32_t aux, const uint32_t *raw, unsigned raw_words) {
    Slot *s;

    if (L == NULL || slot >= WL_GX_LEDGER_SLOTS) {
        return;
    }
    L->stats.calls++;
    s = &L->slots[slot];
    raw_words = raw != NULL ? (raw_words < 4u ? raw_words : 4u) : 0u;
    if (L->depth == 0) {
        s->who = WL_GX_LEDGER_RENDERER;
        s->episode = 0;
        s->flags = (uint8_t)(F_KNOWN | (s->flags & F_LISTED));
    } else {
        if (s->who == WL_GX_LEDGER_RENDERER) {
            // (taken from the renderer: what it held kept)
            s->pre_value = s->value;
            s->pre_aux = s->aux;
            s->flags = (uint8_t)((s->flags & (F_KNOWN | F_LISTED)) | ((s->flags & F_KNOWN) ? F_PRE_KNOWN : 0u));
            if (slot < WL_GX_LEDGER_SINGLES) {
                memcpy(L->pre_raw[slot], L->raw[slot], sizeof L->pre_raw[slot]);
                L->pre_raw_words[slot] = L->raw_words[slot];
            }
            if (!(s->flags & F_LISTED) && L->list_count < WL_GX_LEDGER_SLOTS) {
                L->list[L->list_count++] = (uint16_t)slot;
                s->flags |= F_LISTED;
            }
        }
        s->who = L->who;
        s->episode = L->episode;
        s->flags |= F_KNOWN;
    }
    s->value = value;
    s->aux = aux;
    if (slot < WL_GX_LEDGER_SINGLES) {
        memset(L->raw[slot], 0, sizeof L->raw[slot]);
        if (raw_words != 0) {
            memcpy(L->raw[slot], raw, raw_words * sizeof *raw);
        }
        L->raw_words[slot] = (uint8_t)raw_words;
    }
}

void wl_gx_ledger_set_changed(unsigned slot, uint32_t value, uint32_t aux, const uint32_t *raw, unsigned raw_words) {
    if (L == NULL || slot >= WL_GX_LEDGER_SLOTS ||
        ((L->slots[slot].flags & F_KNOWN) && L->slots[slot].value == value && L->slots[slot].aux == aux)) {
        return;
    }
    wl_gx_ledger_set(slot, value, aux, raw, raw_words);
}

void wl_gx_ledger_forget(void) {
    unsigned i;

    if (L == NULL) {
        return;
    }
    for (i = 0; i < WL_GX_LEDGER_SLOTS; i++) {
        L->slots[i].flags &= (uint8_t)F_LISTED;
        L->slots[i].who = L->depth == 0 ? WL_GX_LEDGER_RENDERER : L->who;
    }
    L->stats.forgets++;
}

// ---- what a primitive reads -----------------------------------------------------------------------

typedef struct {
    unsigned format, texgens, chans, stages;
    unsigned cur;          // the position matrix's slot (id / 3)
    bool normals;
    uint32_t xf_mtx;       // transform matrix slots read by the generators (bit per id / 3)
    uint32_t post_mtx;     // post-transform matrix slots
    uint8_t lights, swaps, konst, regs, maps;
    uint16_t kcsel, kasel; // stages whose konst selections are read
    uint32_t desc_any;     // attributes the descriptor sends (bit per GX_VA_*)
    uint32_t desc_index;   // ...by index
} Reads;

static uint32_t aux_of(unsigned slot) {
    return (L->slots[slot].flags & F_KNOWN) ? L->slots[slot].aux : 0u;
}

static void reads_make(Reads *r, unsigned format) {
    unsigned i, written_c = 0, written_a = 0;

    memset(r, 0, sizeof *r);
    r->format = format;
    r->texgens = aux_of(WL_GX_LEDGER_NUM_TEXGENS);
    r->chans = aux_of(WL_GX_LEDGER_NUM_CHANS);
    r->stages = aux_of(WL_GX_LEDGER_NUM_TEV_STAGES);
    r->texgens = r->texgens <= 8u ? r->texgens : 8u;
    r->chans = r->chans <= 2u ? r->chans : 2u;
    r->stages = r->stages <= 16u ? r->stages : 16u;
    r->cur = (aux_of(WL_GX_LEDGER_CURRENT_MTX) & 0xFFu) / 3u;
    for (i = 0; i < 26; i++) {
        uint32_t type = aux_of(WL_GX_LEDGER_VTXDESC + i);

        if (type != 0) {
            r->desc_any |= 1u << i;
        }
        if (type == 2u || type == 3u) {
            r->desc_index |= 1u << i;
        }
    }
    r->normals = (r->desc_any & (1u << WL_GX_LEDGER_VA_NRM | 1u << WL_GX_LEDGER_VA_NBT)) != 0;
    for (i = 0; i < r->texgens; i++) {
        uint32_t aux = aux_of(WL_GX_LEDGER_TEXGEN + i), mtx = aux & 0xFFu, post = (aux >> 8) & 0xFFu;

        if (mtx <= 62u) {
            r->xf_mtx |= 1u << (mtx / 3u);
        }
        if (post >= 64u && post < 125u) {
            r->post_mtx |= 1u << ((post - 64u) / 3u);
        }
    }
    for (i = 0; i < 4; i++) {
        uint32_t aux = aux_of(WL_GX_LEDGER_CHAN_CTRL + i);

        if ((i & 1u) < r->chans && (aux & 1u)) {
            r->lights |= (uint8_t)(aux >> 8);
            r->normals = true;
        }
    }
    for (i = 0; i < r->stages; i++) {
        uint32_t order = aux_of(WL_GX_LEDGER_TEV_ORDER + i), swap = aux_of(WL_GX_LEDGER_TEV_SWAP + i);
        uint32_t cin = aux_of(WL_GX_LEDGER_TEV_COLOR_IN + i), ain = aux_of(WL_GX_LEDGER_TEV_ALPHA_IN + i);
        uint32_t map = (order >> 8) & 0x1FFu, channel = (order >> 20) & 0xFFu;
        unsigned k, reads_c = 0, reads_a = 0;

        if ((map & 0x100u) == 0 && map < 8u && (order & 0xFFu) != 0xFFu) {
            r->maps |= (uint8_t)(1u << map);
            r->swaps |= (uint8_t)(1u << ((swap >> 8) & 3u));
        }
        if (channel == 4u || channel == 5u) {
            r->swaps |= (uint8_t)(1u << (swap & 3u));
        }
        for (k = 0; k < 4; k++) {
            unsigned c = (cin >> (8u * k)) & 0xFFu, a = (ain >> (8u * k)) & 0xFFu;

            if (c == 14u) { // (GX_CC_KONST)
                r->kcsel |= (uint16_t)(1u << i);
            } else if (c < 8u) {
                if (c & 1u) {
                    reads_a |= 1u << (c / 2u);
                } else {
                    reads_c |= 1u << (c / 2u);
                }
            }
            if (a == 6u) { // (GX_CA_KONST)
                r->kasel |= (uint16_t)(1u << i);
            } else if (a < 4u) {
                reads_a |= 1u << a;
            }
        }
        r->regs |= (uint8_t)((reads_c & ~written_c) | (reads_a & ~written_a));
        if (r->kcsel & (1u << i)) {
            uint32_t sel = aux_of(WL_GX_LEDGER_TEV_KCSEL + i);

            r->konst |= sel >= 0x0Cu ? (uint8_t)(1u << (sel & 3u)) : 0u;
        }
        if (r->kasel & (1u << i)) {
            uint32_t sel = aux_of(WL_GX_LEDGER_TEV_KASEL + i);

            r->konst |= sel >= 0x10u ? (uint8_t)(1u << (sel & 3u)) : 0u;
        }
        written_c |= 1u << (aux_of(WL_GX_LEDGER_TEV_COLOR_OP + i) & 3u);
        written_a |= 1u << (aux_of(WL_GX_LEDGER_TEV_ALPHA_OP + i) & 3u);
    }
}

static bool reads(const Reads *r, unsigned slot) {
    unsigned i;

    if (slot < WL_GX_LEDGER_SINGLES) {
        return slot < WL_GX_LEDGER_COPY_CLEAR;
    }
    if (slot < WL_GX_LEDGER_NRM_MTX) {
        i = slot - WL_GX_LEDGER_XF_MTX;
        return i == r->cur || (r->xf_mtx & (1u << i)) != 0;
    }
    if (slot < WL_GX_LEDGER_POST_MTX) {
        return r->normals && slot - WL_GX_LEDGER_NRM_MTX == r->cur;
    }
    if (slot < WL_GX_LEDGER_VTXDESC) {
        return (r->post_mtx & (1u << (slot - WL_GX_LEDGER_POST_MTX))) != 0;
    }
    if (slot < WL_GX_LEDGER_VAT) {
        return true;
    }
    if (slot < WL_GX_LEDGER_ARRAY) {
        unsigned f = (slot - WL_GX_LEDGER_VAT) / 13u, a = (slot - WL_GX_LEDGER_VAT) % 13u;

        return f == r->format && (r->desc_any & (1u << (a == 12u ? WL_GX_LEDGER_VA_NBT : a + WL_GX_LEDGER_VA_POS))) != 0;
    }
    if (slot < WL_GX_LEDGER_TEXGEN) {
        return (r->desc_index & (1u << (slot - WL_GX_LEDGER_ARRAY))) != 0;
    }
    if (slot < WL_GX_LEDGER_CHAN_CTRL) {
        return slot - WL_GX_LEDGER_TEXGEN < r->texgens;
    }
    if (slot < WL_GX_LEDGER_AMB_COLOR) {
        return ((slot - WL_GX_LEDGER_CHAN_CTRL) & 1u) < r->chans;
    }
    if (slot < WL_GX_LEDGER_MAT_COLOR) {
        return slot - WL_GX_LEDGER_AMB_COLOR < r->chans;
    }
    if (slot < WL_GX_LEDGER_LIGHT) {
        return slot - WL_GX_LEDGER_MAT_COLOR < r->chans;
    }
    if (slot < WL_GX_LEDGER_TEV_ORDER) {
        return (r->lights & (1u << (slot - WL_GX_LEDGER_LIGHT))) != 0;
    }
    if (slot < WL_GX_LEDGER_SWAP_TABLE) {
        unsigned family = (slot - WL_GX_LEDGER_TEV_ORDER) / 16u, stage = (slot - WL_GX_LEDGER_TEV_ORDER) % 16u;

        if (stage >= r->stages) {
            return false;
        }
        if (family == 2u) {
            return (r->kcsel & (1u << stage)) != 0;
        }
        if (family == 3u) {
            return (r->kasel & (1u << stage)) != 0;
        }
        return true;
    }
    if (slot < WL_GX_LEDGER_KCOLOR) {
        return (r->swaps & (1u << (slot - WL_GX_LEDGER_SWAP_TABLE))) != 0;
    }
    if (slot < WL_GX_LEDGER_TEV_REG) {
        return (r->konst & (1u << (slot - WL_GX_LEDGER_KCOLOR))) != 0;
    }
    if (slot < WL_GX_LEDGER_TEXMAP) {
        return (r->regs & (1u << (slot - WL_GX_LEDGER_TEV_REG))) != 0;
    }
    if (slot < WL_GX_LEDGER_TLUT) {
        return (r->maps & (1u << (slot - WL_GX_LEDGER_TEXMAP))) != 0;
    }
    return false; // (a TLUT: which a map reads is not known here)
}

// ---- the checks -------------------------------------------------------------------------------------

// a slot's value for a log: a single's words as it kept them (the viewport's as numbers), else the hash and aux
static void value_text(unsigned slot, bool before, char *out, size_t size) {
    const Slot *s = &L->slots[slot];
    uint32_t value = before ? s->pre_value : s->value, aux = before ? s->pre_aux : s->aux;

    if (slot < WL_GX_LEDGER_SINGLES && (before ? L->pre_raw_words[slot] : L->raw_words[slot]) != 0) {
        const uint32_t *w = before ? L->pre_raw[slot] : L->raw[slot];

        if (slot == WL_GX_LEDGER_VIEWPORT) {
            float f[4];

            memcpy(f, w, sizeof f);
            snprintf(out, size, "%g %g %g %g", (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
        } else {
            snprintf(out, size, "%u %u %u %u", (unsigned)w[0], (unsigned)w[1], (unsigned)w[2], (unsigned)w[3]);
        }
        return;
    }
    snprintf(out, size, "%08x (%x)", (unsigned)value, (unsigned)aux);
}

static void leak_log(unsigned slot, unsigned format) {
    const Slot *s = &L->slots[slot];
    char name[64], was[64], now[64];

    (void)wl_gx_ledger_slot_name(slot, name, sizeof name);
    value_text(slot, true, was, sizeof was);
    value_text(slot, false, now, sizeof now);
    WL_LOG_I(TAG, "leak %u: frame %u, the renderer's primitive %u of it (format %u) read the %s as %s left it: %s, "
                  "was %s",
             L->leaks_logged, (unsigned)L->frame, (unsigned)L->frame_primitives, format, name,
             wl_gx_ledger_who_name(s->who), now, was);
}

static void renderer_primitive(const Reads *r) {
    unsigned i = 0;
    bool leaky = false;

    L->stats.primitives++;
    L->frame_primitives++;
    while (i < L->list_count) {
        unsigned slot = L->list[i];
        Slot *s = &L->slots[slot];

        if (s->who == WL_GX_LEDGER_RENDERER) {
            // (set again since: no longer a helper's)
            s->flags &= (uint8_t)~(F_LISTED | F_PRE_KNOWN | F_LEAK | F_DORMANT | F_UNKNOWN);
            L->list[i] = L->list[--L->list_count];
            continue;
        }
        i++;
        if (!reads(r, slot)) {
            if (!(s->flags & (F_DORMANT | F_LEAK)) && (!(s->flags & F_PRE_KNOWN) || s->value != s->pre_value)) {
                s->flags |= F_DORMANT;
                L->stats.dormant++;
                if (L->dormant_logged < UNKNOWN_LOGGED) {
                    char name[64];

                    L->dormant_logged++;
                    (void)wl_gx_ledger_slot_name(slot, name, sizeof name);
                    WL_LOG_I(TAG, "dormant: frame %u, the renderer's primitive %u does not read the %s %s changed",
                             (unsigned)L->frame, (unsigned)L->frame_primitives, name, wl_gx_ledger_who_name(s->who));
                }
            }
            continue;
        }
        if (!(s->flags & F_PRE_KNOWN)) {
            if (!(s->flags & F_UNKNOWN)) {
                s->flags |= F_UNKNOWN;
                L->stats.unknown_before++;
                if (L->unknown_logged < UNKNOWN_LOGGED) {
                    char name[64];

                    L->unknown_logged++;
                    (void)wl_gx_ledger_slot_name(slot, name, sizeof name);
                    WL_LOG_I(TAG, "unknown before: frame %u, the renderer's primitive %u read the %s as %s left it, "
                                  "the renderer never having set it",
                             (unsigned)L->frame, (unsigned)L->frame_primitives, name, wl_gx_ledger_who_name(s->who));
                }
            }
            continue;
        }
        if (s->value == s->pre_value) {
            continue; // (the helper put it back)
        }
        leaky = true;
        if (!(s->flags & F_LEAK)) {
            unsigned g = wl_gx_ledger_group(slot);

            s->flags |= F_LEAK;
            L->stats.leaks++;
            L->stats.leaks_by_who[s->who]++;
            L->stats.leaks_by_group[g < WL_GX_LEDGER_GROUPS ? g : 0]++;
            if (L->leaks_logged < LEAKS_LOGGED) {
                L->leaks_logged++;
                leak_log(slot, r->format);
            }
        }
    }
    if (leaky) {
        L->stats.leaky_primitives++;
    }
}

static void helper_primitive(const Reads *r) {
    unsigned slot, who = L->who;

    L->stats.helper_primitives[who]++;
    for (slot = 0; slot < WL_GX_LEDGER_SLOTS; slot++) {
        const Slot *s = &L->slots[slot];
        uint8_t bit = (uint8_t)(1u << (slot & 7u));

        if (!(s->flags & F_KNOWN) || s->episode == L->episode || !reads(r, slot)) {
            continue;
        }
        // (read as the renderer, or another helper, left it)
        if ((L->inherited_seen[who][slot / 8u] & bit) && L->inherited[who][slot] != s->value) {
            unsigned g = wl_gx_ledger_group(slot);

            L->stats.inherited_varying++;
            L->stats.inherited_by_group[g < WL_GX_LEDGER_GROUPS ? g : 0]++;
            if (L->varying_logged < VARYING_LOGGED) {
                char name[64], now[64];

                L->varying_logged++;
                (void)wl_gx_ledger_slot_name(slot, name, sizeof name);
                value_text(slot, false, now, sizeof now);
                WL_LOG_I(TAG, "inherited: frame %u, %s drew through the %s as %s left it (%s), another value than at "
                              "its last primitive",
                         (unsigned)L->frame, wl_gx_ledger_who_name(who), name, wl_gx_ledger_who_name(s->who), now);
            }
        }
        L->inherited[who][slot] = s->value;
        L->inherited_seen[who][slot / 8u] |= bit;
    }
}

void wl_gx_ledger_primitive(unsigned format) {
    Reads r;

    if (L == NULL) {
        return;
    }
    sync();
    reads_make(&r, format & 7u);
    if (L->depth == 0) {
        renderer_primitive(&r);
    } else {
        helper_primitive(&r);
    }
}

void wl_gx_ledger_note_unowned(uint32_t regs) {
    if (L == NULL || L->depth != 0 || (regs & 0xEu) == 0) {
        return;
    }
    L->stats.tev_unowned_reads++;
    if (L->unowned_logged < UNKNOWN_LOGGED) {
        L->unowned_logged++;
        WL_LOG_I(TAG, "unowned: frame %u, the renderer's primitive %u's TEV program reads registers %x (REG0 bit 1) it "
                      "neither preloads nor writes first",
                 (unsigned)L->frame, (unsigned)L->frame_primitives, (unsigned)regs);
    }
}

void wl_gx_ledger_stats(WlGxLedgerStats *out) {
    if (L == NULL) {
        memset(out, 0, sizeof *out);
        return;
    }
    *out = L->stats;
}

size_t wl_gx_ledger_summary(char *out, size_t size) {
    const WlGxLedgerStats *st;
    size_t at = 0;
    unsigned i, helpers = 0;
    int n;

    if (size == 0) {
        return 0;
    }
    out[0] = '\0';
    if (L == NULL) {
        return 0;
    }
    st = &L->stats;
    for (i = 1; i < WL_GX_LEDGER_WHO; i++) {
        helpers += st->helpers[i];
    }
#define PUT(...)                                                                                                   \
    do {                                                                                                           \
        n = snprintf(out + at, size - at, __VA_ARGS__);                                                            \
        at = n < 0 ? at : at + (size_t)n < size ? at + (size_t)n : size - 1u;                                       \
    } while (0)
    PUT("%u helpers, %u primitives checked: %u leaks (%u primitives drawn through one), %u dormant, %u unknown "
        "before, %u inherited values that moved, %u TEV programs reading registers they do not own",
        helpers, (unsigned)st->primitives, (unsigned)st->leaks, (unsigned)st->leaky_primitives, (unsigned)st->dormant,
        (unsigned)st->unknown_before, (unsigned)st->inherited_varying, (unsigned)st->tev_unowned_reads);
    for (i = 0; i < WL_GX_LEDGER_GROUPS; i++) {
        if (st->leaks_by_group[i] != 0) {
            PUT("; %s %u", wl_gx_ledger_group_name(i), (unsigned)st->leaks_by_group[i]);
        }
    }
    for (i = 1; i < WL_GX_LEDGER_WHO; i++) {
        if (st->leaks_by_who[i] != 0) {
            PUT("; by %s %u", wl_gx_ledger_who_name(i), (unsigned)st->leaks_by_who[i]);
        }
    }
    for (i = 0; i < WL_GX_LEDGER_GROUPS; i++) {
        if (st->inherited_by_group[i] != 0) {
            PUT("; inherited %s %u", wl_gx_ledger_group_name(i), (unsigned)st->inherited_by_group[i]);
        }
    }
#undef PUT
    return at;
}
