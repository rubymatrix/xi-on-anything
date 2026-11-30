// SPDX-License-Identifier: MIT
// The GX state gx_direct.h's setters and wl_tev_apply last sent, so that a setter given the value GX
// holds already sends nothing (the TEV's only with WL_TEV_APPLY_CHANGES). The same bookkeeping on
// the console and the host, where nothing is skipped but the calls are counted alike
// (WlGxDirectStats.state_calls / state_sent). Forgotten wherever GX may have been set behind it:
// wl_gx_invalidate_shadow (and so wl_gx_direct_begin), and wl_gx's own shadowed setters.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "wl/platform/tev.h"

typedef enum {
    WL_GX_SHADOW_PROJECTION = 0,
    WL_GX_SHADOW_VIEWPORT,
    WL_GX_SHADOW_SCISSOR,
    WL_GX_SHADOW_BLEND,
    WL_GX_SHADOW_ZMODE,
    WL_GX_SHADOW_ZEARLY,
    WL_GX_SHADOW_ALPHA_COMPARE,
    WL_GX_SHADOW_COLOR_UPDATE, // (two calls: the colour's and the alpha's)
    WL_GX_SHADOW_CULL,
    WL_GX_SHADOW_KEYS
} WlGxShadowKey;

// the largest value a key keeps (a projection: 4 x 4 floats and its kind)
#define WL_GX_SHADOW_VALUE_MAX 68u

// Whether `value` (`bytes` <= WL_GX_SHADOW_VALUE_MAX, no padding in it) is not what `key` last sent,
// or nothing is known: then remembered, and the setter sends it. false: GX holds it already.
// (wl_gx_shadow_differs, below: the same answer, the value GX holds found in place first)
bool wl_gx_shadow_differs_call(WlGxShadowKey key, const void *value, size_t bytes);

// ---- the shadows' compares ----------------------------------------------------------------------
// Whether `bytes` bytes at `a` and `b` are the same (memcmp(a, b, bytes) == 0, bit for bit, floats
// included), compared a word at a time in place (no call; a constant `bytes` unrolled) and the words'
// differences gathered, not a branch a word: the setters' values, the maps' keys, the matrices of
// gx_direct's loads. The switch gxshadowold (WL_XB_GXSHADOWOLD; wl_gx_shadow_set_old) compares them with
// memcmp as before: the same answers, the same commands sent.
extern bool wl_gx_shadow_compare_old;
void wl_gx_shadow_set_old(bool old);
static inline bool wl_gx_shadow_same(const void *a, const void *b, size_t bytes) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    uint32_t diff = 0;
    size_t i;

    if (wl_gx_shadow_compare_old) {
        return memcmp(a, b, bytes) == 0;
    }
    for (i = 0; i + 4u <= bytes; i += 4u) {
        uint32_t x, y;

        memcpy(&x, p + i, sizeof x);
        memcpy(&y, q + i, sizeof y);
        diff |= x ^ y;
    }
    for (; i < bytes; i++) {
        diff |= (uint32_t)(p[i] ^ q[i]);
    }
    return diff == 0;
}

// The setters' test in place (wave fps12 glue4: a call of wl_gx_shadow_differs_call compared a key's value with
// a loop of any length before every write, ~10 setters a draw): the keys' values where an inline test reads them,
// compared a word at a time at the setter's constant length (no call, no loop), and the calls it answered, counted
// with gx_shadow.c's (wl_gx_shadow_counts). `quick` holds a bit per key known (gx_shadow.c's `known`) while the test
// in place is on; 0 with the switch gxshadowold (memcmp, as before) or d3d8glue4old (wl_gx_shadow_set_inline(false):
// every call by wl_gx_shadow_differs_call, as before). A value that differs is compared again there and sent.
typedef struct {
    uint32_t quick; // bit per key: its value below is what GX holds, and the test in place may answer
    uint32_t hits;  // the setter calls it answered (a key's calls: a colour update's two)
    uint32_t values[WL_GX_SHADOW_KEYS][WL_GX_SHADOW_VALUE_MAX / 4u]; // (each key's, as the last send left it)
} WlGxShadowKeys;
extern WlGxShadowKeys wl_gx_shadow_keys;
void wl_gx_shadow_set_inline(bool on);
static inline bool wl_gx_shadow_differs(WlGxShadowKey key, const void *value, size_t bytes) {
    if ((wl_gx_shadow_keys.quick >> key & 1u) != 0) {
        const uint8_t *p = (const uint8_t *)wl_gx_shadow_keys.values[key], *q = (const uint8_t *)value;
        uint32_t diff = 0;
        size_t i;

        // (a constant length: no loop left; a key's values are at most 17 words)
#pragma GCC unroll 17
        for (i = 0; i + 4u <= bytes; i += 4u) {
            uint32_t x, y;

            memcpy(&x, p + i, sizeof x);
            memcpy(&y, q + i, sizeof y);
            diff |= x ^ y;
        }
#pragma GCC unroll 3
        for (; i < bytes; i++) {
            diff |= (uint32_t)(p[i] ^ q[i]);
        }
        if (diff == 0) {
            wl_gx_shadow_keys.hits += key == WL_GX_SHADOW_COLOR_UPDATE ? 2u : 1u; // (gx_shadow.c's k_calls)
            return false;
        }
    }
    return wl_gx_shadow_differs_call(key, value, bytes);
}

// What wl_tev_apply_unchecked_ex sends of a program: per stage, the calls (WL_TEV_SEND_*); the
// konst colours, preloaded registers and swap tables by mask; the stage count.
enum {
    WL_TEV_SEND_ORDER = 1u << 0,
    WL_TEV_SEND_SWAP = 1u << 1,
    WL_TEV_SEND_KCSEL = 1u << 2,
    WL_TEV_SEND_KASEL = 1u << 3,
    WL_TEV_SEND_COLOR_IN = 1u << 4,
    WL_TEV_SEND_COLOR_OP = 1u << 5,
    WL_TEV_SEND_ALPHA_IN = 1u << 6,
    WL_TEV_SEND_ALPHA_OP = 1u << 7,
    WL_TEV_SEND_STAGE = 0xFFu
};
typedef struct {
    uint8_t stages[WL_TEV_MAX_STAGES];
    uint8_t konst, preload, swaps;
    bool stage_count;
} WlTevSend;
// The calls for `p` (flags: wl_tev_apply's; with WL_TEV_APPLY_CHANGES only those GX does not hold
// already), the shadow then holding `p`. `p` is valid (wl_tev_validate).
void wl_tev_shadow_plan(const WlTevProgram *p, uint32_t flags, WlTevSend *out);
// A count that changes at every plan (every apply, whoever applies) and every forget: unchanged since a
// caller's own apply, GX's TEV still holds what that apply left (a caller that would apply the same program
// again need not).
uint32_t wl_tev_shadow_generation(void);

// The TLUT slots (palettes in GX's texture memory, 256 entries each), compared by their bytes: whether
// `bytes` (<= WL_GX_SHADOW_TLUT_BYTES) of `entries` in `format` are not what `slot` holds, or nothing
// is known (then remembered, and the load is sent); false: the slot holds that palette already, whatever
// memory it was loaded from. A slot >= WL_GX_SHADOW_TLUT_SLOTS is always sent. A slot's bytes stay valid only
// while no later load overlapped its region (wl_gx_shadow_tlut_tmem): a load sent forgets every other slot
// whose region shares texture memory with its own. Forgotten by wl_gx_shadow_tlut_forget (not by
// wl_gx_shadow_forget: GX's setters leave the slots as they are) wherever a slot may be loaded behind it:
// wl_gx_tlut_load, wl_gx_tlut_invalidate, wl_gx_init and a change of the texture memory's regions
// (wl_gx_shadow_tlut_layout; the quads of the targets load no TLUT, so wl_gx_invalidate_shadow keeps them).
#define WL_GX_SHADOW_TLUT_SLOTS 16u
#define WL_GX_SHADOW_TLUT_BYTES 512u
bool wl_gx_shadow_tlut_differs(uint32_t slot, const void *entries, uint32_t bytes, uint8_t format);
// texbind: wl_gx_shadow_tlut_differs with the palette's key (WlGxTlut.key, from wl_gx_shadow_tlut_key_new; 0: none, the
// bytes compared): false at once where the slot is known to hold the palette of that key, else the bytes compared as
// above and the slot's key that one from now on (a key stands for its palette's bytes, count and format, never for
// others: two keys may name the same bytes, the test title's bump maps' copies of one palette). A slot forgotten forgets its key.
bool wl_gx_shadow_tlut_differs_key(uint32_t slot, uint32_t key, const void *entries, uint32_t bytes, uint8_t format);
// Whether slot `slot` is known to hold the palette of key `key` (never for key 0): a texture that reads it bound
// again finds it there (wl_gx_shadow_tlut_differs_key would say false, and count the call).
bool wl_gx_shadow_tlut_holds(uint32_t slot, uint32_t key);
// A key no palette had (never 0): the caller's for a palette whose bytes it never writes again.
uint32_t wl_gx_shadow_tlut_key_new(void);
// texbind's switch (d3d8texbindold: wl_gx_direct_texbind_old): true, the keys not used (every load's bytes compared,
// as before); false (the default): the same answers.
void wl_gx_shadow_texbind_old(bool old);
// Slot `slot` forgotten, and every slot sharing texture memory with it (WL_GX_SHADOW_TLUT_SLOTS or more: all).
void wl_gx_shadow_tlut_forget(uint32_t slot);
// The TLUT loads asked for since the start, and of those the ones sent.
void wl_gx_shadow_tlut_counts(uint32_t *calls, uint32_t *sent);
// A frame's start (wl_gx_begin_frame): every slot forgotten, so each palette a frame reads is loaded again in it
// (true), unless the slots are kept from frame to frame (the switch tlutkeep, as before: false). Nothing reads
// TMEM back, so a belief kept for a whole run (card 39: 2 TLUT loads in 1.4 million binds, the test title's bump maps sharing
// one palette loaded once) rests on everything that could write the TLUTs' memory being known: a load that read
// other bytes than the shadow's (memory rewritten before the GP read it), a texture cache reaching past its region
// (a 32-bit mipmapped texture's halves taken twice), a GX reset; reloaded once a frame, such a fault lasts that frame.
// The few loads it costs (one per slot read a frame, with its texture's object: man GXLoadTlut, restriction 2) also
// put every palette a frame reads into its GX recording (gx_record.h).
bool wl_gx_shadow_tlut_frame(void);
// The switch tlutkeep (wl_gx_shadow_tlut_frame), and whether it is on. wl_gx_tlut_load (gx_wii.c) then also knows a
// slot by its table's address, as before, instead of by its bytes.
void wl_gx_shadow_tlut_keep(bool keep);
bool wl_gx_shadow_tlut_kept(void);

// ---- texture maps: the registers a bind writes ----------------------------------------------------
// GX_LoadTexObj writes six BP registers for a map (its mode 0 and 1, image 0: the size and format, the
// cache region's even and odd halves, image 3: the address) and a seventh for a colour-indexed texture
// (its TLUT's), whatever the map held; libogc then sets the texture coordinates' scale again at the next
// primitive (two more a coordinate). Here each map's last registers are kept: a bind writes only those
// that differ, unless the mode or the size and format do (libogc keeps those two for the coordinates'
// scale: then the whole load, GX_LoadTexObj's), or nothing is known of the map.
enum {
    WL_GX_TEXREG_MODE0 = 0,
    WL_GX_TEXREG_MODE1,
    WL_GX_TEXREG_IMAGE0,
    WL_GX_TEXREG_EVEN,
    WL_GX_TEXREG_ODD,
    WL_GX_TEXREG_IMAGE3,
    WL_GX_TEXREG_TLUT,
    WL_GX_TEXREGS
};
#define WL_GX_TEXREG_LOAD 0x100u // (in wl_gx_shadow_texture's answer: the whole load)
#define WL_GX_SHADOW_TEXMAPS 8u
// Map `map`'s bind of `regs` (`count`: 6, or 7 with the TLUT's): 0 when the map holds them all already;
// WL_GX_TEXREG_LOAD | the registers when the whole load is needed (nothing known, the mode or image 0
// changed, or `whole`: the switch gxtexload, every bind loaded whole as before); else bit n for each
// register n to write. The shadow then holds `regs`. Counted (binds, writes).
uint32_t wl_gx_shadow_texture(uint32_t map, const uint32_t *regs, unsigned count, bool whole);
// A bind counted that its caller found the map holding already (the same object as its last bind).
void wl_gx_shadow_texture_kept(void);
// The maps of the mask `maps` forgotten (set behind the shadow: wl/platform's quads, the ramp, ...): with
// the cache, those maps are their own logical maps again (wl/platform's own draws read the map they load),
// and all of them (0xFF) frees every map. Whether a logical map moved (the TEV to follow it at once:
// wl/platform's quads may have applied it before their load).
bool wl_gx_shadow_texture_forget(uint32_t maps);
// The binds asked for since the start, the ones that wrote something, of those the whole loads, and
// the BP writes they made.
void wl_gx_shadow_texture_counts(uint32_t *binds, uint32_t *changed, uint32_t *loads, uint32_t *writes);
// A host's stand-in for a bind's registers (the host has no libogc): numbers that are equal exactly where
// the console's registers are: `address` the image's, `format` WlGxTexFormat, `mips` its levels, the
// wraps and filters as bound (after the clamps of a size not a power of two and of no mipmaps), the LOD
// bias the object holds, `tlut_slot` a colour-indexed texture's, `region` wl_gx_shadow_texture_region's.
void wl_gx_shadow_texture_model(uint32_t regs[WL_GX_TEXREGS], uintptr_t address, uint32_t format, uint32_t width,
                                uint32_t height, uint32_t mips, uint32_t wrap_s, uint32_t wrap_t, uint32_t min_filter,
                                uint32_t mag_filter, float lod_bias, uint32_t tlut_slot, uint32_t region);
// The region set the console's callback (wl_gx_wii_regions_apply) picks for a texture: 0, 1 or 2.
uint32_t wl_gx_shadow_texture_region(uint32_t format, uint32_t mips, bool regions_libogc);
// The texture memory a map's region set (0: its own, 1: the even-bank-only one of colour-indexed textures and
// CMPR without mipmaps) takes on the console (wl_gx_wii_regions_apply): out[0] and out[1] the even half's
// address and bytes, out[2] and out[3] the odd half's. The rules (the RVL SDK's GX.pdf 8.6.1-8.6.3, p74-76; man
// GXInitTexCacheRegion): sizes 32K, 128K or 512K at 2K boundaries; a 32-bit texture's halves in opposite banks
// (0..512K, 512K..1M), a mipmapped one using even + odd bytes at each; a mipmapped one's odd levels in the bank
// opposite its even ones; colour-indexed ones in the even (low) bank, the TLUTs' the odd. Caches are tagged by
// main-memory address, so maps sharing a cache is legal, only slower (GX.pdf 8.6.1-8.6.2, p75), but a cache over
// TLUT memory corrupts both. Here no two maps' regions overlap (a map's two sets may: one texture at a time),
// and none reaches the TLUTs for the textures drawn (maps 6 and 7 hold only the separate I4 alphas). `layout`:
typedef enum {
    // (the switch gxtmemapart) maps 0-2 128K even halves, every odd half 32K, maps 5-7 in the odd bank
    WL_GX_TMEM_APART = 0,
    // (the switch gxtmemshare) the layout before, whose maps 3-7 overlapped their neighbours'
    WL_GX_TMEM_SHARED = 1,
    // (the switch gxtmemb) layout B, as libogc's: a map's own halves in opposite banks and of one size (a 32-bit
    // texel is two 16-bit ones, one in each bank), map 0 128K + 128K, maps 1-7 32K + 32K; the even-bank-only set
    // of maps 0-5 (the maps a colour-indexed texture goes to) both halves in the even bank (0..512K, out of the
    // TLUTs' bank), maps 6 and 7's (separate alphas only) their own halves
    WL_GX_TMEM_B = 2,
    // (the default) layout C: only kinds of region libogc gives a texture (wl_gx_shadow_tmem_unlike: every map's
    // halves 32K, in opposite banks; colour-indexed textures in the even bank) and room for the levels Dolphin
    // reads a mipmapped texture to take (TMEM.cpp: its even half twice, a 32-bit one's odd half twice), no two
    // maps' so read sharing texture memory: map n's even half at n * 64K, its odd half at 512K + n * 64K (maps 6
    // and 7, the separate alphas, never 32-bit: 896K and 928K); the even-bank-only set inside the map's own 64K
    // of the even bank. No 128K region: a large texture thrashes its 32K, as in libogc's.
    WL_GX_TMEM_C = 3,
} WlGxTmemLayout;
void wl_gx_shadow_tmem(uint32_t map, uint32_t set, WlGxTmemLayout layout, uint32_t out[4]);
// What of a map's region (`tmem`, wl_gx_shadow_tmem's out) the console has never been given for a texture of
// `format` (WlGxTexFormat), `width` x `height` and `mips` levels (1: none), as a mask:
// - the kinds libogc's regions (GX_Init's) never lay out, which Dolphin (no texture cache) cannot show wrong:
//   a 32-bit texture's halves in one bank (0..512K, 512K..1M: a 32-bit texel is two 16-bit ones, one in each
//   bank) or of two sizes, a colour-indexed texture in the odd bank (the TLUTs');
// - the Wii-strict ones (WL_GX_TMEM_STRICT): a half that cannot hold what it is given (Dolphin's TMEM.cpp: the
//   even half level 0, a 32-bit texture's 16 bits a texel; the odd half a 32-bit texture's other 16 or a
//   mipmapped one's level 1), or a mipmapped texture with no odd half: the cache thrashes or reads past
// 0: none.
enum {
    WL_GX_TMEM_ONE_BANK = 1u << 0,
    WL_GX_TMEM_TWO_SIZES = 1u << 1,
    WL_GX_TMEM_CI_TLUT_BANK = 1u << 2,
    WL_GX_TMEM_UNLIKE_LIBOGC = 7u,
    WL_GX_TMEM_EVEN_SHORT = 1u << 3,
    WL_GX_TMEM_ODD_SHORT = 1u << 4,
    WL_GX_TMEM_STRICT = 3u << 3,
};
uint32_t wl_gx_shadow_tmem_unlike(uint32_t format, uint32_t width, uint32_t height, uint32_t mips,
                                  const uint32_t tmem[4]);
// the layout the switches pick (gxtmemshare first, then gxtmemb, then gxtmemapart; layout C without them)
static inline WlGxTmemLayout wl_gx_shadow_tmem_layout(bool shared, bool b, bool apart) {
    return shared ? WL_GX_TMEM_SHARED : b ? WL_GX_TMEM_B : apart ? WL_GX_TMEM_APART : WL_GX_TMEM_C;
}

// The TLUT slots' texture memory (wl_gx_wii_regions_apply's GX_InitTlutRegion). GX copies each 16-bit entry 16
// times into texture memory as it loads a TLUT, and ORs the texel's index (times 32 bytes) into the slot's
// address (the SDK's GX.pdf 8.6.3, p76; Dolphin and the host keep one copy and add the index): a 256-entry
// table takes 8K and starts on an 8K boundary, a 16-entry one 512 bytes. By default every slot is 8K and 8K
// aligned at the top of the odd bank, out of every map's region: 8 slots at 0xF0000 (layouts C, B and apart:
// slot n's memory is slot n % 8's), 4 at 0xF8000 with the switch gxtmemshare (whose maps 5 and 7 take
// 0xF0000..0xF8000: slot n % 4's). the test title's draws read at most four (its stages'). `packed` (the switch tlut512,
// as since wave 2 until card 20): slots 0-15 512 bytes apart from 0xF8000, 16-19 2K apart from 0xFA000 (a
// load into slot n then overwrites slots n+1..n+15 on the console, and slots 1-3 read other entries even
// alone). out[0] the slot's address, out[1] its region's bytes (as the shadow believes it: 8K, or 512 bytes
// and 2K packed). Slots past 19 are slot 0 (libogc's callback's names).
#define WL_GX_TLUT_REGIONS 20u
void wl_gx_shadow_tlut_tmem(uint32_t slot, WlGxTmemLayout layout, bool packed, uint32_t out[2]);
// The layout the slots' regions follow from now on (wl_gx_shadow_tlut_tmem's; the default layout C, not packed):
// every slot forgotten.
void wl_gx_shadow_tlut_layout(WlGxTmemLayout layout, bool packed);
// The slots below WL_GX_SHADOW_TLUT_SLOTS whose regions share texture memory with slot `slot`'s (its own
// bit among them), as a mask, under the layout set.
uint32_t wl_gx_shadow_tlut_sharing(uint32_t slot);

// ---- texture maps as a cache ------------------------------------------------------------------------
// A bind (wl_gx_direct_texture) names the map its TEV stages read (the logical map). With the cache on (the
// default; the switch gxmapsfixed turns it off), GX's eight maps keep their last textures: the bind goes to
// whichever map holds that texture already, or else to the map bound longest ago (one never given a texture,
// or forgotten, first) that no other logical map reads, and the TEV's stages read the map it went to
// (wl_tev_shadow_plan's orders, and tev_wii.c's at the next primitive when only the binds moved). A texture
// is known by `key`: its registers that do not depend on the map (mode 0 and 1, image 0 and 3, its TLUT and
// region set), equal exactly where the registers are. Off, every map is its logical map, as before.
#define WL_GX_MAP_KEY_WORDS 5u
void wl_gx_shadow_maps_cache(bool on);
bool wl_gx_shadow_maps_cache_on(void);
// wl_gx_direct_begin's: the maps keep their textures (wl/platform's own loads forget the maps they load), and
// no logical map is read until it is bound again (its map free for the others').
void wl_gx_shadow_maps_begin(void);
// Logical map `logical`'s bind of the texture `key`: the map it goes to; *held: that map holds it already
// (nothing to load: counted kept), else the caller loads it there (the key is remembered). Off: `logical`,
// *held false.
uint32_t wl_gx_shadow_map_bind(uint32_t logical, const uint32_t key[WL_GX_MAP_KEY_WORDS], bool *held);
// The maps looked through for a key by its image word (image 3: the texture's address) first, each other word only
// where that one is the same (the same answers). true: every word of every map's key compared, as before (the d3d8
// switch d3d8combine3old's, xbox/d3d8/device/device.h wl_d3d8_set_combine3_old).
void wl_gx_shadow_maps_search_old(bool old);
// The map logical map `logical` (< 8) reads (itself when the cache is off).
uint32_t wl_gx_shadow_map_of(uint32_t logical);
// Whether a logical map has moved to another map since the TEV last followed (wl_gx_shadow_maps_followed).
bool wl_gx_shadow_maps_moved(void);
void wl_gx_shadow_maps_followed(void);
// A count for logical map `logical` (< 8) that changes at each of its binds and whenever what it reads may
// have gone (a forget, wl_gx_shadow_maps_begin, the cache switched, another bind taking its map): unchanged
// since a caller's bind of it, the map it reads still holds that texture as bound (a bind of the same object
// and sampler again would change nothing).
uint32_t wl_gx_shadow_map_generation(uint32_t logical);
// TEV stage `stage`'s order moved to map `texmap` (its coordinate and channel as applied): whether it is to
// be sent (the stage's map not known to be `texmap`); the shadow then holds it. Counted as a TEV write.
bool wl_tev_shadow_order_moved(unsigned stage, uint8_t texcoord, uint8_t texmap, uint8_t channel);
// (each backend's tev_*.c) The last program applied made to read the maps its logical maps read now, where
// one moved since (wl_gx_shadow_maps_moved): the direct layer's primitives call it, and a forget that moved one.
void wl_tev_maps_follow(void);

// ---- the vertex arrays: GX_SetArray's base and stride (two CP writes) ------------------------------
// Whether attribute `attribute`'s (< WL_GX_SHADOW_ARRAYS) array is not what GX holds, or nothing is known:
// then remembered (sent); false: GX holds it (`always`, the switch gxarrayall: sent all the same).
// Forgotten by wl_gx_shadow_forget and wl_gx_shadow_array_forget (GX_SetArray called behind it).
// Counted (calls, sent). (GX's vertex cache is not emptied by a new base: wl_gx_direct_arrays_changed.)
#define WL_GX_SHADOW_ARRAYS 12u
bool wl_gx_shadow_array(unsigned attribute, const void *data, uint32_t stride, bool always);
void wl_gx_shadow_array_forget(void);
void wl_gx_shadow_array_counts(uint32_t *calls, uint32_t *sent);

// ---- the FIFO's bytes, as the console's calls write them (a model counted alike on the host) -------
// BP and CP writes 5 and 6 bytes, an XF load of n words 5 + 4n; libogc's lazy state (the vertex
// descriptor, the formats, the generators) as its next primitive sends it.
typedef enum {
    WL_GX_FIFO_STATE = 0, // the setters' (wl_gx_shadow_differs)
    WL_GX_FIFO_TEV,       // wl_tev_apply's
    WL_GX_FIFO_TEXTURE,   // the binds' (and the coordinates' scale a whole load sends again)
    WL_GX_FIFO_TLUT,      // the TLUT loads'
    WL_GX_FIFO_ARRAY,     // the arrays'
    WL_GX_FIFO_MATRIX,    // the position and texture matrices' and the generators'
    WL_GX_FIFO_LAYOUT,    // the vertex layouts' (descriptor, format, generators, channels)
    WL_GX_FIFO_VERTEX,    // the primitives' (their command, vertices, the transform unit's flush)
    WL_GX_FIFO_KINDS
} WlGxFifoKind;
void wl_gx_shadow_fifo(WlGxFifoKind kind, uint32_t bytes);
// Each command counted above told to `watch` as it is counted (NULL: none, the default): the host's FIFO
// checker (host/gx_fifo_check_host.h) finds the state written while a primitive still owes vertices.
typedef void (*WlGxShadowFifoWatch)(WlGxFifoKind kind, uint32_t bytes);
void wl_gx_shadow_fifo_watch(WlGxShadowFifoWatch watch);
// The bytes of each kind since the start (`out` WL_GX_FIFO_KINDS of them).
void wl_gx_shadow_fifo_counts(uint64_t *out);
// (xi zone Z3, 2026-11-24) The epoch: a number moved by every command counted above but a primitive's
// (WL_GX_FIFO_VERTEX: its vertices, a display list's call, the transform unit's flush) and by every forget of
// what GX holds (wl_gx_shadow_forget, the texture maps', the arrays', the TLUT slots', wl_gx_direct_begin's
// maps_begin, wl_gx_direct_forget_lighting's _move). Unmoved between two points, GX's state (every register the
// layers here write) is what it was at the first, but for the primitives sent between: the device's run of
// draws that differ in their world alone (wl_d3d8_external_again) asks it.
uint32_t wl_gx_shadow_epoch(void);
void wl_gx_shadow_epoch_move(void);
// The bytes a layout change sends: `texgens` coordinates generated, `chans` colour channels, `lit`
// channels lit (four controls, not two).
uint32_t wl_gx_shadow_layout_bytes(unsigned texgens, unsigned chans, bool lit);
// the position matrix's XF load (12 words), a texture matrix's (8), a generator's two XF registers
#define WL_GX_FIFO_POSITION_BYTES 53u
#define WL_GX_FIFO_TEXMTX_BYTES 37u
#define WL_GX_FIFO_TEXGEN_BYTES 18u
// a normal matrix's XF load (9 words: the matrix palette's, wl_gx_direct_normal_matrices)
#define WL_GX_FIFO_NORMAL_BYTES 41u
// a channel's material colour (one XF register)
#define WL_GX_FIFO_MATERIAL_BYTES 9u
// The bytes a vertex of `layout` sends: an index for each attribute read from an array, the others' words
// (counted once a primitive: begin's 3 bytes and its vertices, not at each vertex).
struct WlGxDirectLayout;
uint32_t wl_gx_shadow_layout_vertex_bytes(const struct WlGxDirectLayout *layout);

// ---- the lighting's loads ------------------------------------------------------------------------
// wl_gx_direct_lighting's loads of a changed lighting counted (WL_GX_FIFO_MATRIX): the normal matrix (an XF load
// of 9 words), lights 0-3 and the extra ones a channel adds (16 words each), the channels' ambient colours and
// their materials made white (an XF register each). (the test title's change all at once: its lights' directions are the
// model's, its ambients each draw's, so they are not shadowed part by part.)
struct WlGxDirectLighting;
void wl_gx_shadow_lighting(const struct WlGxDirectLighting *lighting);

// ---- the tokens and the texture cache's invalidations ----------------------------------------------
// A draw-sync token sent (wl_gx_fence, wl_gx_sync, a frame's end: two BP writes): counted, and whether anything
// reached the FIFO since the token before it. GX's texture cache invalidated (GX_InvalidateTexAll: four BP
// writes). Dolphin flushes its batch at both, whatever their values: a batch of draws of the same state is cut
// in two by a token between them.
void wl_gx_shadow_token(void);
void wl_gx_shadow_texture_invalidate(void);
// A fence's token put off (wl_gx_fence; not the switch gxfenceeager): sent where Dolphin cuts its batch anyway,
// before the next primitive after a change of GX's state, or before the WL_GX_SHADOW_TOKEN_LATE'th primitive
// at the latest (wl_gx_shadow_token_due), or when the fence is asked about or a token is sent for another
// reason. The fence is the next token's number: GX past it is past everything given before the fence.
#define WL_GX_SHADOW_TOKEN_LATE 8u
void wl_gx_shadow_token_defer(void);
// Whether a token is put off.
bool wl_gx_shadow_token_deferred(void);
// Before a primitive (its state given, its command not): whether the token put off is to be sent now.
bool wl_gx_shadow_token_due(void);
// Whether raster state (the BP registers: the setters', the TEV's, a texture's or TLUT's load, a layout's
// generator mode, a token) has gone into the FIFO since the last primitive, as the shadow counts it: the
// transform unit's flush before the next one in its safe mode (gx_direct.h, wl_gx_direct_set_xf_flush_safe)
bool wl_gx_shadow_raster_written(void);

// Everything forgotten: the next value of each key is sent.
void wl_gx_shadow_forget(void);
// The GX calls asked for since the start, and of those the ones sent.
void wl_gx_shadow_counts(uint32_t *calls, uint32_t *sent);
// The counts above into the direct layer's stats (wl_gx_direct_stats).
struct WlGxDirectStats;
void wl_gx_shadow_stats(struct WlGxDirectStats *out);

// ---- gxmat: the matrices' and the projection's shadows in place ---------------------------------------------------
// (wave fps13 gxmat) The direct layer's matrix loads (gx_direct.h wl_gx_direct_position_matrix, _matrices,
// _normal_matrices, _sphere_matrices, _sphere_frame, _texgen) keep the matrix they load with wl_gx_shadow_copy (a word
// at a time, no call of memcpy), compare the next with wl_gx_shadow_same (no call of memcmp) and load GX from the copy
// kept; the projection (wl_gx_direct_projection) is compared with what GX holds where it is given
// (wl_gx_shadow_projection_differs: no 68-byte value made and copied before the test) and kept from there. The same
// answers, the same matrices sent, the same words in the FIFO. wl_gx_shadow_set_gxmat_old(true) (the switch
// d3d8gxmatold, WL_XB_D3D8GXMATOLD=1): as before (memcpy, memcmp, the projection's value made first).
extern bool wl_gx_shadow_gxmat_old;
void wl_gx_shadow_set_gxmat_old(bool old);

// `bytes` (a constant, a multiple of 4, at most 64) bytes from src to dst (apart), a word at a time: no call, unrolled
// whole
static inline __attribute__((always_inline)) void wl_gx_shadow_copy(void *dst, const void *src, size_t bytes) {
    uint8_t *p = (uint8_t *)dst;
    const uint8_t *q = (const uint8_t *)src;
    size_t i;

#pragma GCC unroll 16
    for (i = 0; i + 4u <= bytes; i += 4u) {
        uint32_t x;

        memcpy(&x, q + i, sizeof x);
        memcpy(p + i, &x, sizeof x);
    }
}

// Whether the projection (m, orthographic) is not what GX holds (wl_gx_shadow_differs(WL_GX_SHADOW_PROJECTION, value,
// 68)'s answer and bookkeeping for the value m's 16 words then 1.0f, orthographic, or 0.0f), compared where m is and
// kept from there by the call
bool wl_gx_shadow_projection_call(const float m[4][4], bool orthographic);
#define WL_GX_SHADOW_ORTHO_WORD(orthographic) ((orthographic) ? 0x3F800000u : 0u) // (1.0f, 0.0f)
static inline bool wl_gx_shadow_projection_differs(const float m[4][4], bool orthographic) {
    if ((wl_gx_shadow_keys.quick >> WL_GX_SHADOW_PROJECTION & 1u) != 0) {
        const uint32_t *held = wl_gx_shadow_keys.values[WL_GX_SHADOW_PROJECTION];
        const uint8_t *q = (const uint8_t *)m;
        uint32_t diff = held[16] ^ WL_GX_SHADOW_ORTHO_WORD(orthographic);
        unsigned i;

#pragma GCC unroll 16
        for (i = 0; i < 16u; i++) {
            uint32_t y;

            memcpy(&y, q + 4u * i, sizeof y);
            diff |= held[i] ^ y;
        }
        if (diff == 0) {
            wl_gx_shadow_keys.hits++; // (gx_shadow.c's k_calls: one)
            return false;
        }
    }
    return wl_gx_shadow_projection_call(m, orthographic);
}
