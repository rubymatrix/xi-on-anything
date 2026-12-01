// SPDX-License-Identifier: MIT
// The GX state last sent by the direct layer and the TEV (gx_shadow.h).
#include "wl/platform/gx_shadow.h"
#include "wl/platform/tex_trace.h"

#include <stddef.h>
#include <string.h>

#include "wl/platform/gx_direct.h"
#include "wl/platform/platform.h"

// (stages compared as bytes: no padding in them)
_Static_assert(sizeof(WlTevHalf) == 9u && sizeof(WlTevStage) == 7u + 2u * sizeof(WlTevHalf), "WlTevStage has padding");

// the GX calls each key's setter makes, and the bytes they put in the FIFO (the projection and the
// viewport XF loads of 7 and 6 words, the scissor two BP writes, the colour and alpha updates two, the
// cull mode its share of the generator mode at the next primitive, the others one BP write)
static const uint8_t k_calls[WL_GX_SHADOW_KEYS] = {1, 1, 1, 1, 1, 1, 1, 2, 1};
static const uint8_t k_bytes[WL_GX_SHADOW_KEYS] = {33, 29, 10, 5, 5, 5, 5, 10, 5};

#define BP_BYTES 5u
#define CP_BYTES 6u
#define XF_BYTES(words) (5u + 4u * (words))

// (the keys' values: wl_gx_shadow_keys, where the setters' test in place reads them)
WlGxShadowKeys wl_gx_shadow_keys;
static bool g_inline_off; // (d3d8glue4old: wl_gx_shadow_set_inline(false))
static bool g_texbind_old; // (d3d8texbindold: wl_gx_shadow_texbind_old(true))

static struct {
    uint16_t known; // bit per key
    // the TEV as the last apply left it: each stage's fields (bit per stage of stages_known), the
    // konst colours, preloads and swap tables (bit per slot), the stage count
    // (a stage as its first 24 bytes in six words, in their order in WlTevStage, and the alpha's dest:
    // aligned, compared and stored a word at a time)
    struct {
        uint32_t w[6];
        uint32_t dest;
    } stages[WL_TEV_MAX_STAGES];
    uint16_t stages_known;
    uint32_t konst[WL_TEV_KONST_SLOTS];
    uint32_t preload[WL_TEV_REG_COUNT];
    uint8_t swap[WL_TEV_SWAP_TABLES][4];
    uint8_t konst_known, preload_known, swaps_known;
    uint8_t stage_count;
    bool stage_count_known;
    uint32_t calls, sent;
    // the TLUT slots' palettes as loaded (bit per slot of tluts_known)
    uint8_t tlut[WL_GX_SHADOW_TLUT_SLOTS][WL_GX_SHADOW_TLUT_BYTES];
    uint16_t tlut_bytes[WL_GX_SHADOW_TLUT_SLOTS];
    uint8_t tlut_format[WL_GX_SHADOW_TLUT_SLOTS];
    uint16_t tluts_known;
    uint32_t tlut_calls, tlut_sent;
    // texbind: each slot's palette's key (wl_gx_shadow_tlut_differs_key; 0: none), with its bit of tluts_known
    uint32_t tlut_key[WL_GX_SHADOW_TLUT_SLOTS];
    uint32_t tlut_keyed; // (the asks answered by the key)
    // each map's texture registers as the last bind wrote them (bit per map of texmaps_known), with
    // the TLUT's when it had one (texmap_count 7)
    uint32_t texmap[WL_GX_SHADOW_TEXMAPS][WL_GX_TEXREGS];
    uint8_t texmap_count[WL_GX_SHADOW_TEXMAPS];
    uint8_t texmaps_known;
    uint32_t tex_binds, tex_changed, tex_loads, tex_writes;
    // the arrays' bases and strides as sent (bit per attribute of arrays_known)
    const void *array[WL_GX_SHADOW_ARRAYS];
    uint32_t array_stride[WL_GX_SHADOW_ARRAYS];
    uint16_t arrays_known;
    uint32_t array_calls, array_sent;
    uint64_t fifo[WL_GX_FIFO_KINDS];
    // Dolphin's batches, a model: a primitive after a write that changed GX's state (any kind but the
    // arrays') starts a new one (Dolphin flushes its vertices into a draw of the host's GPU there); the
    // kinds written since the last primitive (bit per kind), the batches, and for each kind the batches
    // it started and those it started alone
    uint32_t dirty;
    uint32_t primitives, batches;
    uint32_t breaks[WL_GX_FIFO_KINDS], alone[WL_GX_FIFO_KINDS];
    // the tokens (a batch's start too: TOKEN_DIRTY in dirty), whether a command reached the FIFO since the last
    uint32_t tokens, tokens_idle, token_breaks, token_alone, tex_invalidates;
    bool written;
    // a fence's token put off (wl_gx_shadow_token_defer), and the primitives since
    bool token_deferred;
    uint32_t token_late;
    // texture maps as a cache (gx_shadow.h): the map each logical map reads, as map ^ logical (zero: itself),
    // each map's texture (its key, bit per map of keys_known), when it was last bound (a count of binds),
    // the logical maps bound since all were forgotten, whether one moved since the TEV followed, the switch
    uint8_t map_x[WL_GX_SHADOW_TEXMAPS];
    uint32_t map_key[WL_GX_SHADOW_TEXMAPS][WL_GX_MAP_KEY_WORDS];
    uint32_t map_stamp[WL_GX_SHADOW_TEXMAPS], stamp;
    uint8_t keys_known, bound;
    bool maps_moved, maps_fixed;
    uint32_t map_hits, map_orders;
    // wl_gx_shadow_map_generation's counts, by logical map; wl_tev_shadow_generation's
    uint32_t map_gen[WL_GX_SHADOW_TEXMAPS], tev_gen;
} s;

// every logical map's binding may have gone
static void maps_gen_all(void) {
    for (unsigned l = 0; l < WL_GX_SHADOW_TEXMAPS; l++) {
        s.map_gen[l]++;
    }
}

#define TOKEN_DIRTY (1u << WL_GX_FIFO_KINDS)

// (the host's FIFO checker, told of every command: NULL on the console)
static WlGxShadowFifoWatch fifo_watch;

void wl_gx_shadow_fifo_watch(WlGxShadowFifoWatch watch) {
    fifo_watch = watch;
}

// (xi zone Z3, 2026-11-24) the epoch (gx_shadow.h wl_gx_shadow_epoch): moved by every state command counted and every
// forget
static uint32_t g_epoch;

uint32_t wl_gx_shadow_epoch(void) {
    return g_epoch;
}

void wl_gx_shadow_epoch_move(void) {
    g_epoch++;
}

static void fifo_add(WlGxFifoKind kind, uint32_t bytes) {
    if (fifo_watch != NULL) {
        fifo_watch(kind, bytes);
    }
    g_epoch += kind != WL_GX_FIFO_VERTEX ? 1u : 0u;
    s.fifo[kind] += bytes;
    s.written = s.written || bytes != 0;
    if (kind == WL_GX_FIFO_VERTEX) {
        s.primitives++;
        if (s.dirty != 0) {
            unsigned k;

            s.batches++;
            for (k = 0; k < WL_GX_FIFO_KINDS; k++) {
                if (s.dirty & (1u << k)) {
                    s.breaks[k]++;
                    s.alone[k] += s.dirty == (1u << k) ? 1u : 0u;
                }
            }
            s.token_breaks += (s.dirty & TOKEN_DIRTY) != 0 ? 1u : 0u;
            s.token_alone += s.dirty == TOKEN_DIRTY ? 1u : 0u;
            s.dirty = 0;
        }
    } else if (kind != WL_GX_FIFO_ARRAY && bytes != 0) {
        s.dirty |= 1u << kind;
    }
}

bool wl_gx_shadow_compare_old;

// the keys the setters' test in place may answer: those known, unless a switch sends every call here
static void quick_follow(void) {
    wl_gx_shadow_keys.quick = wl_gx_shadow_compare_old || g_inline_off ? 0u : s.known;
}

void wl_gx_shadow_set_old(bool old) {
    wl_gx_shadow_compare_old = old;
    quick_follow();
}

void wl_gx_shadow_set_inline(bool on) {
    g_inline_off = !on;
    quick_follow();
}

bool wl_gx_shadow_differs_call(WlGxShadowKey key, const void *value, size_t bytes) {
    uint16_t bit = (uint16_t)(1u << key);
    uint8_t *held = (uint8_t *)wl_gx_shadow_keys.values[key];

    s.calls += k_calls[key];
    if ((s.known & bit) != 0 && wl_gx_shadow_same(held, value, bytes)) {
        return false;
    }
    memcpy(held, value, bytes);
    s.known |= bit;
    quick_follow();
    s.sent += k_calls[key];
    fifo_add(WL_GX_FIFO_STATE, k_bytes[key]);
    return true;
}

// gxmat (gx_shadow.h): the projection's test and keep where m is (wl_gx_shadow_differs_call's for its 68-byte value)
bool wl_gx_shadow_gxmat_old;

void wl_gx_shadow_set_gxmat_old(bool old) {
    wl_gx_shadow_gxmat_old = old;
}

bool wl_gx_shadow_projection_call(const float m[4][4], bool orthographic) {
    const uint16_t bit = (uint16_t)(1u << WL_GX_SHADOW_PROJECTION);
    uint32_t *held = wl_gx_shadow_keys.values[WL_GX_SHADOW_PROJECTION];
    const uint32_t ortho = WL_GX_SHADOW_ORTHO_WORD(orthographic);

    s.calls += k_calls[WL_GX_SHADOW_PROJECTION];
    if ((s.known & bit) != 0 && held[16] == ortho && wl_gx_shadow_same(held, m, 16u * sizeof(float))) {
        return false;
    }
    wl_gx_shadow_copy(held, m, 16u * sizeof(float));
    held[16] = ortho;
    s.known |= bit;
    quick_follow();
    s.sent += k_calls[WL_GX_SHADOW_PROJECTION];
    fifo_add(WL_GX_FIFO_STATE, k_bytes[WL_GX_SHADOW_PROJECTION]);
    return true;
}

// A stage's 25 bytes compared as six words and a byte (WlTevStage has no padding): the bytes of each of the
// stage's calls in them (BYTES_AT(first, n): n bytes of a word from its byte `first` on, as the processor
// loads the word), the fields GX holds compared at once, no call to memcmp
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define BYTES_AT(first, n) ((uint32_t)(0xFFFFFFFFu >> (32u - 8u * (n))) << (8u * (4u - (first) - (n))))
#else
#define BYTES_AT(first, n) ((uint32_t)(0xFFFFFFFFu >> (32u - 8u * (n))) << (8u * (first)))
#endif
_Static_assert(offsetof(WlTevStage, texmap) == 1u && offsetof(WlTevStage, ras_swap) == 3u &&
                   offsetof(WlTevStage, tex_swap) == 4u && offsetof(WlTevStage, kcsel) == 5u &&
                   offsetof(WlTevStage, kasel) == 6u && offsetof(WlTevStage, color) == 7u &&
                   offsetof(WlTevStage, alpha) == 16u && offsetof(WlTevHalf, op) == 4u,
               "a stage's bytes as stage_calls reads them");

static inline uint32_t stage_word(const WlTevStage *stage, unsigned word) {
    uint32_t v;

    memcpy(&v, (const uint8_t *)stage + 4u * word, sizeof v);
    return v;
}

// the calls a stage's fields need from the differences of its words (d0: its first word with the texture map
// moved, against the stage GX holds; d6 the alpha's dest), at least one of them not 0
static inline uint8_t stage_calls(uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3, uint32_t d4, uint32_t d5,
                                  uint32_t d6) {
    uint8_t send = 0;

    send |= (d0 & BYTES_AT(0u, 3u)) != 0 ? WL_TEV_SEND_ORDER : 0u;
    send |= ((d0 & BYTES_AT(3u, 1u)) | (d1 & BYTES_AT(0u, 1u))) != 0 ? WL_TEV_SEND_SWAP : 0u;
    send |= (d1 & BYTES_AT(1u, 1u)) != 0 ? WL_TEV_SEND_KCSEL : 0u;
    send |= (d1 & BYTES_AT(2u, 1u)) != 0 ? WL_TEV_SEND_KASEL : 0u;
    send |= ((d1 & BYTES_AT(3u, 1u)) | (d2 & BYTES_AT(0u, 3u))) != 0 ? WL_TEV_SEND_COLOR_IN : 0u;
    send |= ((d2 & BYTES_AT(3u, 1u)) | d3) != 0 ? WL_TEV_SEND_COLOR_OP : 0u;
    send |= d4 != 0 ? WL_TEV_SEND_ALPHA_IN : 0u;
    send |= (d5 | d6) != 0 ? WL_TEV_SEND_ALPHA_OP : 0u;
    return send;
}

// (in place: the Wii's processor has no instruction for it, and __builtin_popcount is libgcc's call)
static unsigned bits(uint32_t v) {
    v -= (v >> 1) & 0x55555555u;
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    return (unsigned)((((v + (v >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24);
}

// (a byte's bits: two nibbles looked up, cheaper than bits' arithmetic for the TEV's masks)
static inline unsigned bits8(uint32_t v) {
    static const uint8_t nibble[16] = {0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};

    return (unsigned)nibble[v & 15u] + nibble[(v >> 4) & 15u];
}

void wl_tev_shadow_plan(const WlTevProgram *p, uint32_t flags, WlTevSend *out) {
    bool changes = (flags & WL_TEV_APPLY_CHANGES) != 0;
    uint32_t swaps_used = 0;
    unsigned i, calls = 0, sent = 0, swaps = 0, konst = 0, preload = 0;

    memset(out, 0, sizeof *out);
    s.tev_gen++;
    for (i = 0; i < WL_TEV_KONST_SLOTS; i++) {
        if ((p->konst_mask & (1u << i)) == 0) {
            continue;
        }
        calls++;
        if (!changes || (s.konst_known & (1u << i)) == 0 || s.konst[i] != p->konst[i]) {
            out->konst |= (uint8_t)(1u << i);
            s.konst[i] = p->konst[i];
            s.konst_known |= (uint8_t)(1u << i);
            konst++;
        }
    }
    for (i = 0; i < WL_TEV_REG_COUNT; i++) {
        if ((p->preload_mask & (1u << i)) == 0) {
            continue;
        }
        calls++;
        if (!changes || (s.preload_known & (1u << i)) == 0 || s.preload[i] != p->preload[i]) {
            out->preload |= (uint8_t)(1u << i);
            s.preload[i] = p->preload[i];
            s.preload_known |= (uint8_t)(1u << i);
            preload++;
        }
    }
    calls++;
    if (!changes || !s.stage_count_known || s.stage_count != p->stage_count) {
        out->stage_count = true;
        s.stage_count = p->stage_count;
        s.stage_count_known = true;
        sent++;
    }
    for (i = 0; i < p->stage_count; i++) {
        const WlTevStage *now = &p->stages[i];
        uint32_t w0 = stage_word(now, 0), w1 = stage_word(now, 1), w2 = stage_word(now, 2), w3 = stage_word(now, 3),
                 w4 = stage_word(now, 4), w5 = stage_word(now, 5), dest = now->alpha.dest;
        uint32_t *held = s.stages[i].w;
        uint8_t send = WL_TEV_SEND_STAGE;

        swaps_used |= (1u << now->ras_swap) | (1u << now->tex_swap);
        if (now->texmap < WL_GX_SHADOW_TEXMAPS) {
            // (the map its texture went to: gx_shadow.h's cache; map_x 0 where it did not move)
            w0 ^= BYTES_AT(1u, 1u) & (s.map_x[now->texmap] * 0x01010101u);
        }
        if (changes && (s.stages_known & (1u << i)) != 0) {
            uint32_t d0 = w0 ^ held[0], d1 = w1 ^ held[1], d2 = w2 ^ held[2], d3 = w3 ^ held[3], d4 = w4 ^ held[4],
                     d5 = w5 ^ held[5], d6 = dest ^ s.stages[i].dest;

            // (no call: the stage held is this one, every byte compared; the common case first)
            if ((d0 | d1 | d2 | d3 | d4 | d5 | d6) == 0) {
                out->stages[i] = 0;
                continue;
            }
            send = stage_calls(d0, d1, d2, d3, d4, d5, d6);
        }
        out->stages[i] = send;
        held[0] = w0;
        held[1] = w1;
        held[2] = w2;
        held[3] = w3;
        held[4] = w4;
        held[5] = w5;
        s.stages[i].dest = dest;
        s.stages_known |= (uint16_t)(1u << i);
        sent += bits8(send);
    }
    calls += 8u * p->stage_count;
    s.maps_moved = false; // (the stages read the maps their textures are on)
    // (the swap tables the stages read)
    if ((flags & WL_TEV_APPLY_SKIP_SWAPS) != 0) {
        s.swaps_known = 0; // (the caller's: set behind the shadow)
    } else {
        for (i = 0; i < WL_TEV_SWAP_TABLES; i++) {
            uint32_t held, now;

            if ((swaps_used & (1u << i)) == 0) {
                continue;
            }
            calls++;
            memcpy(&held, s.swap[i], sizeof held);
            memcpy(&now, p->swap[i], sizeof now);
            if (!changes || (s.swaps_known & (1u << i)) == 0 || held != now) {
                out->swaps |= (uint8_t)(1u << i);
                memcpy(s.swap[i], p->swap[i], 4);
                s.swaps_known |= (uint8_t)(1u << i);
                swaps++;
            }
        }
    }
    sent += swaps + konst + preload;
    s.calls += calls;
    s.sent += sent;
    // (a stage's call one BP write; a swap table and a konst colour two, a preloaded register four:
    // GX_SetTevColor writes its second half three times)
    fifo_add(WL_GX_FIFO_TEV, BP_BYTES * (sent + swaps + konst + 3u * preload));
}

// the slots' regions as wl_gx_shadow_tlut_layout set them (layout C, not packed, until it is called)
static struct {
    WlGxTmemLayout layout;
    bool packed;
} g_tlut_layout = {WL_GX_TMEM_C, false};

void wl_gx_shadow_tlut_tmem(uint32_t slot, WlGxTmemLayout layout, bool packed, uint32_t out[2]) {
    slot = slot < WL_GX_TLUT_REGIONS ? slot : 0u;
    if (packed) {
        out[0] = slot < 16u ? 0xF8000u + slot * 0x200u : 0xFA000u + (slot - 16u) * 0x800u;
        out[1] = slot < 16u ? 0x200u : 0x800u;
        return;
    }
    // (8K a slot, 8K aligned: 0xF0000..0x100000 is free in layouts C, B and apart; gxtmemshare's maps 5 and 7
    // take its first half)
    out[0] = layout == WL_GX_TMEM_SHARED ? 0xF8000u + (slot % 4u) * 0x2000u : 0xF0000u + (slot % 8u) * 0x2000u;
    out[1] = 0x2000u;
}

void wl_gx_shadow_tlut_layout(WlGxTmemLayout layout, bool packed) {
    g_epoch++;
    g_tlut_layout.layout = layout;
    g_tlut_layout.packed = packed;
    s.tluts_known = 0;
}

uint32_t wl_gx_shadow_tlut_sharing(uint32_t slot) {
    uint32_t own[2], other[2], mask = 0;
    unsigned k;

    wl_gx_shadow_tlut_tmem(slot, g_tlut_layout.layout, g_tlut_layout.packed, own);
    for (k = 0; k < WL_GX_SHADOW_TLUT_SLOTS; k++) {
        wl_gx_shadow_tlut_tmem(k, g_tlut_layout.layout, g_tlut_layout.packed, other);
        mask |= other[0] < own[0] + own[1] && own[0] < other[0] + other[1] ? 1u << k : 0u;
    }
    return mask;
}

// (the slot's bytes compared; `key` the palette's from now on, whether it was loaded or found there)
static bool tlut_differs(uint32_t slot, uint32_t key, const void *entries, uint32_t bytes, uint8_t format) {
    s.tlut_calls++;
    if (slot >= WL_GX_SHADOW_TLUT_SLOTS || bytes > WL_GX_SHADOW_TLUT_BYTES) {
        // (sent: what it overwrites forgotten)
        s.tluts_known &= (uint16_t)~wl_gx_shadow_tlut_sharing(slot);
        s.tlut_sent++;
        return true;
    }
    uint16_t bit = (uint16_t)(1u << slot);
    s.tlut_key[slot] = key;
    if ((s.tluts_known & bit) != 0 && s.tlut_bytes[slot] == bytes && s.tlut_format[slot] == format &&
        memcmp(s.tlut[slot], entries, bytes) == 0) {
        return false;
    }
    // (the slots whose memory this load overwrites hold other bytes from now on)
    s.tluts_known &= (uint16_t)~wl_gx_shadow_tlut_sharing(slot);
    memcpy(s.tlut[slot], entries, bytes);
    s.tlut_bytes[slot] = (uint16_t)bytes;
    s.tlut_format[slot] = format;
    s.tluts_known |= bit;
    s.tlut_sent++;
    WL_TEX_TRACE(wl_tex_trace_tlut(slot, entries, bytes, format));
    fifo_add(WL_GX_FIFO_TLUT, 4u * BP_BYTES); // (GX_LoadTlut's BP writes, around two texture-state flushes)
    return true;
}

bool wl_gx_shadow_tlut_differs(uint32_t slot, const void *entries, uint32_t bytes, uint8_t format) {
    return tlut_differs(slot, 0u, entries, bytes, format);
}

// texbind: a palette's key (wl_gx_shadow_tlut_key_new) where its slot's says the same, else its bytes
bool wl_gx_shadow_tlut_differs_key(uint32_t slot, uint32_t key, const void *entries, uint32_t bytes, uint8_t format) {
    if (g_texbind_old) {
        key = 0u;
    } else if (key != 0u && wl_gx_shadow_tlut_holds(slot, key)) {
        s.tlut_calls++;
        s.tlut_keyed++;
        return false;
    }
    return tlut_differs(slot, key, entries, bytes, format);
}

bool wl_gx_shadow_tlut_holds(uint32_t slot, uint32_t key) {
    return key != 0u && slot < WL_GX_SHADOW_TLUT_SLOTS && (s.tluts_known & (1u << slot)) != 0 &&
           s.tlut_key[slot] == key && !g_texbind_old;
}

uint32_t wl_gx_shadow_tlut_key_new(void) {
    static uint32_t last;

    last = last + 1u != 0u ? last + 1u : 1u;
    return last;
}

void wl_gx_shadow_texbind_old(bool old) {
    g_texbind_old = old;
}

void wl_gx_shadow_tlut_forget(uint32_t slot) {
    g_epoch++;
    s.tluts_known &= slot >= WL_GX_SHADOW_TLUT_SLOTS ? (uint16_t)0 : (uint16_t)~wl_gx_shadow_tlut_sharing(slot);
}

// (the switch tlutkeep: the slots kept from frame to frame, as before)
static bool g_tlut_keep;

void wl_gx_shadow_tlut_keep(bool keep) {
    g_tlut_keep = keep;
}

bool wl_gx_shadow_tlut_kept(void) {
    return g_tlut_keep;
}

bool wl_gx_shadow_tlut_frame(void) {
    if (g_tlut_keep) {
        return false;
    }
    s.tluts_known = 0;
    return true;
}

void wl_gx_shadow_tlut_counts(uint32_t *calls, uint32_t *sent) {
    *calls = s.tlut_calls;
    *sent = s.tlut_sent;
}

uint32_t wl_gx_shadow_texture(uint32_t map, const uint32_t *regs, unsigned count, bool whole) {
    uint32_t answer = 0, *held;
    unsigned i;

    s.tex_binds++;
    WL_TEX_TRACE(wl_tex_trace_gx_load(map, regs, count)); // (tex_trace.h: the registers a map is given)
    if (map >= WL_GX_SHADOW_TEXMAPS || count > WL_GX_TEXREGS) {
        s.tex_changed++;
        s.tex_loads++;
        s.tex_writes += count;
        return WL_GX_TEXREG_LOAD | ((1u << count) - 1u);
    }
    held = s.texmap[map];
    if ((s.texmaps_known & (1u << map)) == 0 || s.texmap_count[map] != count) {
        answer = WL_GX_TEXREG_LOAD | ((1u << count) - 1u);
    } else {
        for (i = 0; i < count; i++) {
            answer |= held[i] != regs[i] ? 1u << i : 0u;
        }
        if (answer == 0 && !whole) {
            return 0;
        }
        if (whole || (answer & (1u << WL_GX_TEXREG_MODE0 | 1u << WL_GX_TEXREG_IMAGE0)) != 0) {
            answer = WL_GX_TEXREG_LOAD | ((1u << count) - 1u);
        }
    }
    memcpy(held, regs, count * sizeof *regs);
    s.texmap_count[map] = (uint8_t)count;
    s.texmaps_known |= (uint8_t)(1u << map);
    s.tex_changed++;
    s.tex_writes += bits(answer & 0xFFu);
    // (a whole load: libogc sends the coordinates' scale again at the next primitive, two BP writes for
    // the coordinate that reads the map, as a rule one)
    fifo_add(WL_GX_FIFO_TEXTURE,
             BP_BYTES * bits(answer & 0xFFu) + ((answer & WL_GX_TEXREG_LOAD) != 0 ? 2u * BP_BYTES : 0u));
    if ((answer & WL_GX_TEXREG_LOAD) != 0) {
        s.tex_loads++;
    }
    return answer;
}

void wl_gx_shadow_texture_kept(void) {
    s.tex_binds++;
}

bool wl_gx_shadow_texture_forget(uint32_t maps) {
    bool moved = false;
    unsigned m;

    WL_TEX_TRACE(wl_tex_trace_forget(maps));
    g_epoch++;
    s.texmaps_known &= (uint8_t)~maps;
    s.keys_known &= (uint8_t)~maps;
    if ((maps & 0xFFu) != 0) {
        maps_gen_all();
    }
    if ((maps & 0xFFu) == 0xFFu) {
        s.bound = 0;
    }
    for (m = 0; m < WL_GX_SHADOW_TEXMAPS; m++) {
        if ((maps & (1u << m)) != 0 && s.map_x[m] != 0) {
            s.map_x[m] = 0; // (wl/platform's own draws read the map they loaded)
            moved = true;
        }
    }
    s.maps_moved = s.maps_moved || moved;
    return moved;
}

// ---- texture maps as a cache --------------------------------------------------------------------

void wl_gx_shadow_maps_cache(bool on) {
    if (s.maps_fixed != !on) {
        s.maps_fixed = !on;
        maps_gen_all();
        (void)wl_gx_shadow_texture_forget(0xFFu);
    }
}

bool wl_gx_shadow_maps_cache_on(void) {
    return !s.maps_fixed;
}

void wl_gx_shadow_maps_begin(void) {
    g_epoch++;
    s.bound = 0;
    maps_gen_all();
}

// the maps a logical map's texture may go to: maps 0-5, and its own (maps 6 and 7's regions overlapped maps 4
// and 5's in the console's texture memory, as they still do with the switch gxtmemshare: wl_gx_shadow_tmem)
#define CACHE_MAPS 0x3Fu

static bool g_maps_search_old; // wl_gx_shadow_maps_search_old

void wl_gx_shadow_maps_search_old(bool old) {
    g_maps_search_old = old;
}

// (the key's image word: image 3, the texture's address, where two textures' keys differ first)
#define MAP_KEY_IMAGE 3u
_Static_assert(MAP_KEY_IMAGE < WL_GX_MAP_KEY_WORDS, "the key's image word is one of its words");

static inline bool map_holds(unsigned m, const uint32_t *key) {
    if ((s.keys_known & (1u << m)) == 0) {
        return false;
    }
    if (s.map_key[m][MAP_KEY_IMAGE] != key[MAP_KEY_IMAGE] && !g_maps_search_old) {
        return false; // (another texture: the rest not looked at)
    }
    return wl_gx_shadow_same(s.map_key[m], key, WL_GX_MAP_KEY_WORDS * sizeof *key);
}

uint32_t wl_gx_shadow_map_bind(uint32_t logical, const uint32_t key[WL_GX_MAP_KEY_WORDS], bool *held) {
    unsigned here, m, best = WL_GX_SHADOW_TEXMAPS, l;
    uint32_t pinned = 0, best_age = 0;

    *held = false;
    if (logical < WL_GX_SHADOW_TEXMAPS) {
        s.map_gen[logical]++;
    }
    if (s.maps_fixed || logical >= WL_GX_SHADOW_TEXMAPS) {
        return logical;
    }
    here = logical ^ s.map_x[logical];
    s.stamp++;
    s.bound |= (uint8_t)(1u << logical);
    if (map_holds(here, key)) {
        s.map_stamp[here] = s.stamp;
        *held = true;
        return here;
    }
    for (m = 0; m < WL_GX_SHADOW_TEXMAPS; m++) {
        if (m != here && ((CACHE_MAPS | 1u << logical) & (1u << m)) != 0 && map_holds(m, key)) {
            // (another map holds it: read there, nothing loaded)
            best = m;
            s.map_hits++;
            *held = true;
            break;
        }
    }
    if (best == WL_GX_SHADOW_TEXMAPS) {
        // (the maps the other logical maps read are kept; of the others the one never given a texture or
        // forgotten, else the one bound longest ago, `here` first among equals)
        pinned = ~(CACHE_MAPS | 1u << logical);
        for (l = 0; l < WL_GX_SHADOW_TEXMAPS; l++) {
            if (l != logical && (s.bound & (1u << l)) != 0) {
                pinned |= 1u << (l ^ s.map_x[l]);
            }
        }
        for (m = 0; m < WL_GX_SHADOW_TEXMAPS; m++) {
            // (binds since its last; one holding nothing the oldest)
            uint32_t age = (s.keys_known & (1u << m)) == 0 ? UINT32_MAX : s.stamp - s.map_stamp[m];

            if ((pinned & (1u << m)) != 0) {
                continue;
            }
            if (best == WL_GX_SHADOW_TEXMAPS || age > best_age || (age == best_age && m == here)) {
                best = m;
                best_age = age;
            }
        }
        if (best == WL_GX_SHADOW_TEXMAPS) {
            // (every map another logical map reads: seven of them bound and their separate alphas: its own
            // map, the logical maps that read it to be bound again)
            best = here;
            for (l = 0; l < WL_GX_SHADOW_TEXMAPS; l++) {
                if (l != logical && (l ^ s.map_x[l]) == best) {
                    s.bound &= (uint8_t)~(1u << l);
                    s.map_gen[l]++;
                }
            }
        }
        memcpy(s.map_key[best], key, WL_GX_MAP_KEY_WORDS * sizeof *key);
        s.keys_known |= (uint8_t)(1u << best);
    }
    s.map_stamp[best] = s.stamp;
    if (best != here) {
        s.map_x[logical] = (uint8_t)(best ^ logical);
        s.maps_moved = true;
    }
    return best;
}

uint32_t wl_gx_shadow_map_of(uint32_t logical) {
    return logical < WL_GX_SHADOW_TEXMAPS ? logical ^ s.map_x[logical] : logical;
}

bool wl_gx_shadow_maps_moved(void) {
    return s.maps_moved;
}

void wl_gx_shadow_maps_followed(void) {
    s.maps_moved = false;
}

uint32_t wl_gx_shadow_map_generation(uint32_t logical) {
    return logical < WL_GX_SHADOW_TEXMAPS ? s.map_gen[logical] : 0u;
}

uint32_t wl_tev_shadow_generation(void) {
    return s.tev_gen;
}

bool wl_tev_shadow_order_moved(unsigned stage, uint8_t texcoord, uint8_t texmap, uint8_t channel) {
    uint8_t *was; // (the stage's first bytes: texcoord, texmap, channel)
    bool known;

    if (stage >= WL_TEV_MAX_STAGES) {
        return false;
    }
    was = (uint8_t *)s.stages[stage].w;
    known = (s.stages_known & (1u << stage)) != 0;
    if (known && was[1] == texmap && was[0] == texcoord && was[2] == channel) {
        return false;
    }
    if (known) {
        was[0] = texcoord;
        was[1] = texmap;
        was[2] = channel;
    }
    s.map_orders++;
    s.calls++;
    s.sent++;
    fifo_add(WL_GX_FIFO_TEV, BP_BYTES);
    return true;
}

void wl_gx_shadow_texture_counts(uint32_t *binds, uint32_t *changed, uint32_t *loads, uint32_t *writes) {
    *binds = s.tex_binds;
    *changed = s.tex_changed;
    *loads = s.tex_loads;
    *writes = s.tex_writes;
}

void wl_gx_shadow_texture_model(uint32_t regs[WL_GX_TEXREGS], uintptr_t address, uint32_t format, uint32_t width,
                                uint32_t height, uint32_t mips, uint32_t wrap_s, uint32_t wrap_t, uint32_t min_filter,
                                uint32_t mag_filter, float lod_bias, uint32_t tlut_slot, uint32_t region) {
    int32_t bias;

    // (GX_InitTexObjLODBias's: clamped to -4 .. 3.99, in 32nds, eight bits)
    if (!(lod_bias == lod_bias)) {
        lod_bias = 0.0f;
    }
    lod_bias = lod_bias < -4.0f ? -4.0f : lod_bias >= 4.0f ? 3.99f : lod_bias;
    bias = (int32_t)(32.0f * lod_bias);
    regs[WL_GX_TEXREG_MODE0] = (wrap_s & 3u) | (wrap_t & 3u) << 2 | (mag_filter & 1u) << 4 | (min_filter & 7u) << 5 |
                               ((uint32_t)bias & 0xFFu) << 9;
    regs[WL_GX_TEXREG_MODE1] = mips;
    regs[WL_GX_TEXREG_IMAGE0] = (width - 1u) | (height - 1u) << 10 | format << 20;
    regs[WL_GX_TEXREG_EVEN] = region + 1u;
    regs[WL_GX_TEXREG_ODD] = region + 1u;
    regs[WL_GX_TEXREG_IMAGE3] = (uint32_t)(address >> 5);
    regs[WL_GX_TEXREG_TLUT] = tlut_slot;
}

uint32_t wl_gx_shadow_texture_region(uint32_t format, uint32_t mips, bool regions_libogc) {
    bool ci = format == WL_GX_TEX_C4 || format == WL_GX_TEX_C8, cmpr = format == WL_GX_TEX_CMPR;

    if (!regions_libogc) {
        // (the even bank alone for colour-indexed textures and CMPR without mipmaps)
        return ci || (cmpr && mips <= 1u) ? 1u : 0u;
    }
    // (libogc's three sets: colour-indexed and CMPR without mipmaps, the others without, mipmapped)
    return ci ? 0u : mips > 1u ? 2u : cmpr ? 0u : 1u;
}

void wl_gx_shadow_tmem(uint32_t map, uint32_t set, WlGxTmemLayout layout, uint32_t out[4]) {
    // even bank 0..512K, odd bank 512K..1M (the TLUTs at 0xF0000..0x100000: wl_gx_shadow_tlut_tmem). Maps 0-2
    // have 128K even halves (their even-bank-only set inside); maps 3 and 4 32K + 32K even, maps 5-7 the same in
    // the odd bank
    // (a bank is GX's speed, not its rules: libogc's own sets cross them); every odd half 32K.
    static const uint32_t k_maps[8][3] = {
        // even, its bytes, odd
        {0x00000u, 0x20000u, 0x80000u}, {0x20000u, 0x20000u, 0x88000u}, {0x40000u, 0x20000u, 0x90000u},
        {0x60000u, 0x08000u, 0x98000u}, {0x70000u, 0x08000u, 0xA0000u}, {0xA8000u, 0x08000u, 0xB8000u},
        {0xC0000u, 0x08000u, 0xD0000u}, {0xD8000u, 0x08000u, 0xE8000u},
    };
    // (before: maps 0-2 128K + 128K, 3-7 32K + 32K, 6 and 7 on 4 and 5's halves, the even-bank-only sets of
    // maps 3-7 on the next map's even half)
    static const uint32_t k_shared[8][2] = {
        {0x00000u, 0x80000u}, {0x20000u, 0xA0000u}, {0x40000u, 0xC0000u}, {0x60000u, 0xE0000u},
        {0x68000u, 0xE8000u}, {0x70000u, 0xF0000u}, {0x78000u, 0xE8000u}, {0x78000u, 0xF0000u},
    };
    static const uint32_t k_shared_even[8] = {0x00000u, 0x20000u, 0x40000u, 0x60000u,
                                              0x68000u, 0x70000u, 0x70000u, 0x70000u};
    // (layout B, the switch gxtmemb, as libogc's GX_Init lays its sets: a map's own halves in opposite banks and
    // of one size, map 0 128K + 128K, maps 1-7 32K + 32K; the even-bank-only set (colour-indexed textures, a
    // mipmapped one's odd levels too) in the even bank: map 0's in its 128K, maps 1-5's on their even half and
    // the 32K beside it. The even bank is then full: maps 6 and 7 (the separate alphas of stages 2 and 3: I4,
    // never colour-indexed) have their own halves for both sets. Two maps of 128K cannot be: 2 x 128K + 4 x 64K
    // for maps 2-5's two even halves leaves maps 6 and 7 none)
    static const uint32_t k_b[8][2] = {
        // even, odd
        {0x00000u, 0x80000u}, {0x20000u, 0xA0000u}, {0x30000u, 0xA8000u}, {0x40000u, 0xB0000u},
        {0x50000u, 0xB8000u}, {0x60000u, 0xC0000u}, {0x70000u, 0xC8000u}, {0x78000u, 0xD0000u},
    };

    map &= 7u;
    if (layout == WL_GX_TMEM_C) {
        out[0] = map * 0x10000u;
        out[1] = out[3] = 0x8000u;
        out[2] = set == 1u ? out[0] + 0x8000u : map < 6u ? 0x80000u + map * 0x10000u : 0xE0000u + (map - 6u) * 0x8000u;
        return;
    }
    if (layout == WL_GX_TMEM_B) {
        out[0] = k_b[map][0];
        out[1] = out[3] = map == 0u && set != 1u ? 0x20000u : 0x8000u;
        out[2] = set == 1u && map < 6u ? k_b[map][0] + 0x8000u : k_b[map][1];
        return;
    }
    if (layout == WL_GX_TMEM_SHARED) {
        if (set == 1u) {
            out[0] = k_shared_even[map];
            out[2] = k_shared_even[map] + 0x8000u;
            out[1] = out[3] = 0x8000u;
        } else {
            out[0] = k_shared[map][0];
            out[2] = k_shared[map][1];
            out[1] = out[3] = map < 3u ? 0x20000u : 0x8000u;
        }
        return;
    }
    out[0] = k_maps[map][0];
    out[1] = set == 1u ? 0x8000u : k_maps[map][1];
    out[2] = set == 1u ? k_maps[map][0] + 0x8000u : k_maps[map][2];
    out[3] = 0x8000u;
}

// a texture level's bytes in GX's tiles (32 bytes a tile; RGBA8's 64), as wl_gx_tex_bytes, which not every
// program this file is linked into has
static uint32_t tmem_level_bytes(uint32_t format, uint32_t w, uint32_t h) {
    // (each format's tile, width and height as shifts: I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, CMPR, C4, C8)
    static const uint8_t k_tile[WL_GX_TEX_FORMAT_COUNT][2] = {{3, 3}, {3, 2}, {3, 2}, {2, 2}, {2, 2},
                                                              {2, 2}, {2, 2}, {3, 3}, {3, 3}, {3, 2}};
    uint32_t tw, th;

    if (format >= WL_GX_TEX_FORMAT_COUNT) {
        return 0;
    }
    tw = (w + (1u << k_tile[format][0]) - 1u) >> k_tile[format][0];
    th = (h + (1u << k_tile[format][1]) - 1u) >> k_tile[format][1];
    return tw * th * (format == WL_GX_TEX_RGBA8 ? 64u : 32u);
}

uint32_t wl_gx_shadow_tmem_unlike(uint32_t format, uint32_t width, uint32_t height, uint32_t mips,
                                  const uint32_t tmem[4]) {
    bool wide = format == WL_GX_TEX_RGBA8, ci = format == WL_GX_TEX_C4 || format == WL_GX_TEX_C8;
    uint32_t why = 0;
    uint32_t level0, level1;

    if (wide && (tmem[0] < 0x80000u) == (tmem[2] < 0x80000u)) {
        why |= WL_GX_TMEM_ONE_BANK;
    }
    if (wide && tmem[1] != tmem[3]) {
        why |= WL_GX_TMEM_TWO_SIZES;
    }
    if (ci && (tmem[0] >= 0x80000u || (mips > 1u && tmem[2] >= 0x80000u))) {
        why |= WL_GX_TMEM_CI_TLUT_BANK;
    }
    // (the strict ones: a 32-bit texture's half in each bank)
    level0 = tmem_level_bytes(format, width, height) / (wide ? 2u : 1u);
    level1 = mips > 1u ? tmem_level_bytes(format, width > 1u ? width / 2u : 1u, height > 1u ? height / 2u : 1u) /
                             (wide ? 2u : 1u)
                       : 0u;
    if (level0 > tmem[1]) {
        why |= WL_GX_TMEM_EVEN_SHORT;
    }
    if ((wide && level0 > tmem[3]) || (mips > 1u && (tmem[3] == 0u || level1 > tmem[3]))) {
        why |= WL_GX_TMEM_ODD_SHORT;
    }
    return why;
}

bool wl_gx_shadow_array(unsigned attribute, const void *data, uint32_t stride, bool always) {
    s.array_calls++;
    if (attribute < WL_GX_SHADOW_ARRAYS) {
        uint16_t bit = (uint16_t)(1u << attribute);

        if (!always && (s.arrays_known & bit) != 0 && s.array[attribute] == data && s.array_stride[attribute] == stride) {
            return false;
        }
        s.array[attribute] = data;
        s.array_stride[attribute] = stride;
        s.arrays_known |= bit;
    }
    s.array_sent++;
    fifo_add(WL_GX_FIFO_ARRAY, 2u * CP_BYTES);
    return true;
}

void wl_gx_shadow_array_forget(void) {
    g_epoch++;
    s.arrays_known = 0;
}

void wl_gx_shadow_array_counts(uint32_t *calls, uint32_t *sent) {
    *calls = s.array_calls;
    *sent = s.array_sent;
}

void wl_gx_shadow_fifo(WlGxFifoKind kind, uint32_t bytes) {
    fifo_add(kind, bytes);
}

void wl_gx_shadow_fifo_counts(uint64_t *out) {
    memcpy(out, s.fifo, sizeof s.fifo);
}

uint32_t wl_gx_shadow_layout_bytes(unsigned texgens, unsigned chans, bool lit) {
    // (the descriptor's two CP writes and the transform unit's vertex spec, the format's three CP
    // writes, each generator's two XF registers, the counts' XF writes and the generator mode, the
    // channels' controls: two, or four when lit)
    (void)chans;
    return 2u * CP_BYTES + XF_BYTES(1u) + 3u * CP_BYTES + texgens * 2u * XF_BYTES(1u) + 2u * XF_BYTES(1u) + BP_BYTES +
           (lit ? 4u : 2u) * XF_BYTES(1u);
}

uint32_t wl_gx_shadow_layout_vertex_bytes(const WlGxDirectLayout *layout) {
    // (the attributes the vertex sends, as the Wii's layout lists them, with their words: the position,
    // the normal of a lit layout, the projected coordinates' normal (or normal, binormal and tangent), the
    // colours not taken from the register, each coordinate sent that is not projected; an indexed one sends two bytes)
    uint32_t words[16] = {0}, bytes = 0, projected = bits(layout->texcoords_projected), n;

    words[WL_GX_DIRECT_ARRAY_POSITION] = 3;
    words[WL_GX_DIRECT_ARRAY_NORMAL] = layout->lit && projected == 0 ? 3u : 0u;
    // (a lit layout's normal with projected coordinates: the first of the normal, binormal and tangent)
    projected += layout->lit && projected != 0 ? 1u : 0u;
    words[WL_GX_DIRECT_ARRAY_COLOR0] = layout->colors >= 1 && !(layout->colors_register & 1u) ? 1u : 0u;
    words[WL_GX_DIRECT_ARRAY_COLOR0 + 1] = layout->colors >= 2 && !(layout->colors_register & 2u) ? 1u : 0u;
    for (n = 0; n < 8; n++) {
        if ((layout->texcoords & (uint8_t)~layout->texcoords_projected) & (1u << n)) {
            words[WL_GX_DIRECT_ARRAY_TEXCOORD0 + n] = (layout->texcoord_s & (1u << n)) ? 1u : 2u;
        }
    }
    for (n = 0; n < 16; n++) {
        bytes += words[n] == 0 ? 0u : (layout->indexed & (1u << n)) ? 2u : 4u * words[n];
    }
    // (the normal, binormal and tangent that carry them: three or nine floats, or one index for all)
    bytes += layout->matrix_index ? 1u : 0u; // (the position matrix's index: one byte)
    bytes += layout->matrix_index && layout->texcoords_normal_sphere ? 1u : 0u; // (approxskin: a texture matrix's)
    if (projected != 0 && (layout->indexed & (1u << WL_GX_DIRECT_ARRAY_NORMAL))) {
        return bytes + 2u;
    }
    return bytes + 4u * (projected == 0 ? 0u : projected == 1u ? 3u : 9u);
}

void wl_gx_shadow_token(void) {
    s.token_deferred = false;
    s.tokens++;
    s.tokens_idle += s.written ? 0u : 1u;
    s.written = false;
    s.dirty |= TOKEN_DIRTY;
}

void wl_gx_shadow_token_defer(void) {
    if (!s.token_deferred) {
        s.token_deferred = true;
        s.token_late = 0;
    }
}

bool wl_gx_shadow_token_deferred(void) {
    return s.token_deferred;
}

bool wl_gx_shadow_token_due(void) {
    // (its batch cut by the state given since the last primitive already, or put off long enough)
    return s.token_deferred && (s.dirty != 0 || ++s.token_late >= WL_GX_SHADOW_TOKEN_LATE);
}

bool wl_gx_shadow_raster_written(void) {
    return (s.dirty & (1u << WL_GX_FIFO_STATE | 1u << WL_GX_FIFO_TEV | 1u << WL_GX_FIFO_TEXTURE | 1u << WL_GX_FIFO_TLUT |
                       1u << WL_GX_FIFO_LAYOUT | TOKEN_DIRTY)) != 0;
}

void wl_gx_shadow_texture_invalidate(void) {
    s.tex_invalidates++;
    WL_TEX_TRACE(wl_tex_trace_event1(WL_TEX_TRACE_INVALIDATE, 0, 0));
    fifo_add(WL_GX_FIFO_TEXTURE, 4u * BP_BYTES);
}

void wl_gx_shadow_lighting(const WlGxDirectLighting *l) {
    unsigned extra = bits((uint32_t)(l->extra[0] | l->extra[1] | l->extra[2] | l->extra[3]) & 0x0Fu);

    fifo_add(WL_GX_FIFO_MATRIX, XF_BYTES(9u) + (4u + extra) * XF_BYTES(16u) + 4u * XF_BYTES(1u));
}

void wl_gx_shadow_forget(void) {
    g_epoch++;
    s.tev_gen++;
    s.known = 0;
    wl_gx_shadow_keys.quick = 0;
    s.arrays_known = 0;
    s.stages_known = 0;
    s.konst_known = s.preload_known = s.swaps_known = 0;
    s.stage_count_known = false;
}

void wl_gx_shadow_counts(uint32_t *calls, uint32_t *sent) {
    *calls = s.calls + wl_gx_shadow_keys.hits;
    *sent = s.sent;
}

_Static_assert(WL_GX_FIFO_KINDS == sizeof(((WlGxDirectStats *)0)->fifo) / sizeof(uint64_t),
               "WlGxDirectStats.fifo holds each kind");

void wl_gx_shadow_stats(WlGxDirectStats *out) {
    wl_gx_shadow_counts(&out->state_calls, &out->state_sent);
    wl_gx_shadow_tlut_counts(&out->tlut_calls, &out->tlut_sent);
    wl_gx_shadow_texture_counts(&out->tex_binds, &out->tex_changed, &out->tex_loads, &out->tex_writes);
    wl_gx_shadow_array_counts(&out->array_calls, &out->array_sent);
    wl_gx_shadow_fifo_counts(out->fifo);
    out->tokens = s.tokens;
    out->tokens_idle = s.tokens_idle;
    out->token_breaks = s.token_breaks;
    out->token_alone = s.token_alone;
    out->tex_invalidates = s.tex_invalidates;
    out->tex_map_hits = s.map_hits;
    out->tex_map_orders = s.map_orders;
    out->tlut_keyed = s.tlut_keyed;
    out->primitives = s.primitives;
    out->batches = s.batches;
    memcpy(out->batch_breaks, s.breaks, sizeof s.breaks);
    memcpy(out->batch_alone, s.alone, sizeof s.alone);
}
