// SPDX-License-Identifier: MIT
// The GPU's half of the render targets (gx_target.h): copies out of the EFB, and the quads that put
// the back buffer back and clear. Raw GX, in the order the calls matter; every function that
// leaves state behind calls wl_gx_invalidate_shadow.
#include <ogc/gu.h>
#include <ogc/gx.h>
#include <stdio.h>
#include <string.h>

#include "wl/platform/fault_note.h"
#include "wl/platform/dabr.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_reach.h"
#include "wl/platform/gx_target_internal.h"
#include "wl/platform/wii/gx_wii_internal.h"
#include "wl/platform/tex_trace.h"

void wl_gx_target_be_default_size(uint32_t *w, uint32_t *h) {
    WlVideoInfo vi;
    wl_platform_video_info(&vi);
    *w = vi.fb_width;
    *h = vi.efb_height;
}

// ---- the switch targetverify (gx_target.h) ---------------------------------------------------------------

#define TV_LOGGED 4u // findings logged in full (then counted)

static struct {
    uint32_t every, countdown, next_summary;
    unsigned logged;
    WlGxTargetVerifyStats st;
} tv;

// The memory under `p` as the GPU sees it: the uncached mirror (MEM1's 0xC0000000, MEM2's 0xD0000000). Weak: this
// file's host test gives its own view.
const volatile void *wl_gx_wii_memory_view(const void *p) __attribute__((weak));

static const volatile void *memory_view(const void *p) {
    uintptr_t a = (uintptr_t)p;

    if (wl_gx_wii_memory_view != NULL) {
        return wl_gx_wii_memory_view(p);
    }
    return (a & 0xE0000000u) == 0x80000000u ? (const volatile void *)((a & 0x1FFFFFFFu) | 0xC0000000u) : NULL;
}

void wl_gx_target_verify(uint32_t every) {
    memset(&tv, 0, sizeof tv);
    tv.every = every;
    tv.countdown = every;
    tv.next_summary = 1;
    if (every != 0) {
        WL_LOG_I("TARGETVERIFY", "on: 1 copy in %u into memory not invalidated again compared cached and uncached",
                 (unsigned)every);
    }
}

void wl_gx_target_verify_stats(WlGxTargetVerifyStats *out) {
    *out = tv.st;
}

// The processor's copy of the line at `line` written to memory (dcbst, then sync: Broadway user's manual 3.4.2.3:
// a modified block is written to memory, a clean one is left as it is). Weak: this file's host test gives its own.
void wl_gx_wii_line_store(const void *line) __attribute__((weak));

static void line_store(const void *line) {
    if (wl_gx_wii_line_store != NULL) {
        wl_gx_wii_line_store(line);
        return;
    }
#if defined(__wii__)
    __asm__ volatile("dcbst 0,%0\n\tsync" : : "r"(line) : "memory");
#endif
}

// two words of RAM's cached view at `p`, as text ("-" when `p` is not RAM's: the allocator's headers around a block
// are read where they are, the block's neighbours named by them)
static void words_at(const uint8_t *p, char *out, size_t size) {
    if (memory_view(p) == NULL || memory_view(p + 7) == NULL) {
        snprintf(out, size, "-");
        return;
    }
    snprintf(out, size, "%08x %08x", (unsigned)*(const volatile uint32_t *)(const void *)p,
             (unsigned)*(const volatile uint32_t *)(const void *)(p + 4));
}

// A finding's first line looked at again (the first TV_LOGGED findings): memory read again after a second wait (a
// change: the GPU's write landed late, not a line of the cache); else the line written back (dcbst): its bytes in
// memory then mean it was modified (a store since its last invalidate), the GPU's bytes put back through the mirror
// at once; unchanged, clean (a load brought it in). Its owner and what is known of its memory logged, then the data
// address breakpoint armed on its first differing doubleword (dabr.h: stores, and loads for a clean line) so that the
// next access logs its instruction. The range is invalidated after by the caller.
static void tv_finding(uint8_t *dst, const volatile void *memory, size_t bytes, size_t first, unsigned lines,
                       const char *what) {
    const volatile uint32_t *c = (const volatile uint32_t *)(const void *)(dst + first);
    volatile uint32_t *m = (volatile uint32_t *)(uintptr_t)((const volatile uint8_t *)memory + first);
    uint32_t cw[8], mw[8], mask = 0;
    unsigned i, at = 8;
    bool late = false, modified = true;
    char owner[160], known[200], before[24], after[24];

    for (i = 0; i < 8u && first + i * 4u + 4u <= bytes; i++) {
        cw[i] = c[i];
        mw[i] = m[i];
        if (cw[i] != mw[i]) {
            mask |= 1u << i;
            at = at < 8u ? at : i;
        }
    }
    for (; i < 8u; i++) {
        cw[i] = mw[i] = 0;
    }
    if (wl_gx_sync()) {
        for (i = 0; i < 8u; i++) {
            late = late || m[i] != mw[i];
        }
    }
    if (late) {
        tv.st.late++;
    } else {
        line_store((const void *)c);
        for (i = 0; i < 8u; i++) {
            modified = modified && (((mask >> i) & 1u) == 0 || m[i] == cw[i]);
        }
        if (modified) {
            for (i = 0; i < 8u; i++) {
                m[i] = mw[i]; // (the GPU's bytes back: the stray store's went to memory with the dcbst)
            }
            wl_gpu_buffer_commit(dst + first, 32u); // (a sync: the mirror's stores out before the range's invalidate)
            tv.st.modified++;
        } else {
            tv.st.clean++;
        }
    }
    (void)wl_gx_target_copy_owner(owner, sizeof owner);
    (void)wl_gx_target_describe((uintptr_t)(dst + first), known, sizeof known);
    words_at(dst - 8, before, sizeof before);
    words_at(dst + bytes, after, sizeof after);
    wl_fault_note(WL_FAULT_COHERENCY, 0u, 0u, "a target's copy in the processor's cache"); // (fault_note.h)
    WL_LOG_E("TARGETVERIFY", "%s to %08x (%u bytes), not invalidated: %u lines in the processor's cache differ from what "
             "the GPU wrote, the first at +%u",
             what, (unsigned)(uintptr_t)dst, (unsigned)bytes, lines, (unsigned)first);
    WL_LOG_E("TARGETVERIFY", "its line %08x, words %02x differ: cached %08x %08x %08x %08x %08x %08x %08x %08x; memory "
             "%08x %08x %08x %08x %08x %08x %08x %08x; %s",
             (unsigned)(uintptr_t)(dst + first), (unsigned)mask, (unsigned)cw[0], (unsigned)cw[1], (unsigned)cw[2],
             (unsigned)cw[3], (unsigned)cw[4], (unsigned)cw[5], (unsigned)cw[6], (unsigned)cw[7], (unsigned)mw[0],
             (unsigned)mw[1], (unsigned)mw[2], (unsigned)mw[3], (unsigned)mw[4], (unsigned)mw[5], (unsigned)mw[6],
             (unsigned)mw[7],
             late ? "memory changed after a second wait (the GPU's write late, not the cache)"
             : modified ? "modified in the cache (a store since its last invalidate; the GPU's bytes put back)"
                        : "clean in the cache (a load since its last invalidate)");
    WL_LOG_E("TARGETVERIFY", "its memory: %s; the words before the block %s, after it %s; %s", owner[0] != '\0' ? owner : what,
             before, after, known[0] != '\0' ? known : "nothing else known of it");
    if (!late && at < 8u && !wl_dabr_armed()) {
        uint8_t *dw = dst + first + at * 4u;

        if (wl_dabr_arm(dw, true, !modified, tv.st.sampled)) {
            tv.st.armed++;
            WL_LOG_I("TARGETVERIFY", "the data address breakpoint armed on %08x (%s): the next one logs its instruction",
                     (unsigned)((uintptr_t)dw & ~(uintptr_t)7u), modified ? "stores" : "loads and stores");
        } else {
            WL_LOG_I("TARGETVERIFY", "no data address breakpoint (the program's DSI handler does not take one)");
        }
    }
}

// a hit of the breakpoint a finding armed, logged once
static void tv_caught(void) {
    WlDabrHit hit;

    if (!wl_dabr_take_hit(&hit)) {
        return;
    }
    tv.st.caught++;
    WL_LOG_E("TARGETVERIFY", "the watched doubleword %08x (armed at sample %u): a %s by the instruction at %08x, to %08x "
             "(DSISR %08x): the stray access (addr2line on the ELF)",
             (unsigned)hit.watched, (unsigned)hit.tag, hit.store ? "store" : "load", (unsigned)hit.pc,
             (unsigned)hit.dar, (unsigned)hit.dsisr);
}

void wl_gx_target_verify_copy(void *dst, size_t bytes, bool resident, const char *what) {
    const volatile void *memory;
    size_t lines, first;

    if (tv.every == 0) {
        return;
    }
    tv_caught();
    tv.st.copies++;
    if (!resident) {
        return;
    }
    tv.st.resident++;
    if (--tv.countdown != 0) {
        return;
    }
    tv.countdown = tv.every;
    memory = memory_view(dst);
    if (memory == NULL) {
        return; // (not RAM's cached view: the reach check's, fifoverify)
    }
    // (the copy done: nothing sent after it yet, so the memory holds still while it is read)
    if (!wl_gx_sync()) {
        tv.st.timeouts++;
        return;
    }
    wl_dabr_pause(); // (the compare's own loads not the watch's)
    lines = wl_gx_reach_lines_differ(dst, memory, bytes, &first);
    if (lines != 0) {
        tv.st.with_lines++;
        tv.st.lines += (uint32_t)lines;
        if (tv.logged++ < TV_LOGGED) {
            tv_finding((uint8_t *)dst, memory, bytes, first, (unsigned)lines, what);
        }
    }
    // (the compare's own lines, and any stale one, dropped: the GPU's picture kept; whole lines, 32-byte aligned)
    wl_gpu_buffer_invalidate(dst, bytes);
    wl_dabr_resume();
    tv.st.sampled++;
    if (tv.st.sampled >= tv.next_summary) {
        tv.next_summary = tv.next_summary < 100000u ? tv.next_summary * 10u : tv.next_summary + 100000u;
        WL_LOG_I("TARGETVERIFY", "target coherency: %u of %u resident copies sampled with a cached line (%u lines; %u "
                 "copies seen, %u resident, %u waits timed out; findings: %u late, %u modified, %u clean; breakpoint "
                 "armed %u, caught %u)",
                 (unsigned)tv.st.with_lines, (unsigned)tv.st.sampled, (unsigned)tv.st.lines, (unsigned)tv.st.copies,
                 (unsigned)tv.st.resident, (unsigned)tv.st.timeouts, (unsigned)tv.st.late, (unsigned)tv.st.modified,
                 (unsigned)tv.st.clean, (unsigned)tv.st.armed, (unsigned)tv.st.caught);
    }
}

void wl_gx_target_be_copy_begin(void) {
    wl_gx_wii_copy_filter(false);
}

void wl_gx_target_be_copy(void *dst, uint32_t x, uint32_t w, uint32_t h, WlGxTargetCopy what, bool invalidate) {
    // (the depth copy is a texture of RGBA8's size)
    static const u8 format[] = {GX_TF_RGBA8, GX_TF_RGB565, GX_TF_Z24X8};
    static const WlGxTexFormat size_of[] = {WL_GX_TEX_RGBA8, WL_GX_TEX_RGB565, WL_GX_TEX_RGBA8};
    if (wl_gx_bisect()->no_copies) {
        return; // (the bisection: the destination keeps what it held)
    }
    if (invalidate) {
        wl_gpu_buffer_invalidate(dst, wl_gx_tex_bytes(size_of[what], w, h));
    }
    GX_SetTexCopySrc((u16)x, 0, (u16)w, (u16)h);
    GX_SetTexCopyDst((u16)w, (u16)h, format[what], GX_FALSE);
    GX_CopyTex(dst, GX_FALSE);
    GX_PixModeSync();
    wl_gx_wii_hang_event('C', (uint32_t)(uintptr_t)dst, w << 16 | h);
    wl_gx_wii_note_efb_copy();
    // (the switch fifoverify: the tiles inside RAM and the memory named for them; targetverify: gx_target.h)
    (void)wl_gx_reach_note_if(WL_GX_REACH_COPY, dst, wl_gx_reach_copy_bytes(size_of[what], w, h), 0u, w << 16 | h);
    wl_gx_target_verify_copy(dst, wl_gx_tex_bytes(size_of[what], w, h), !invalidate, "a target's copy");
}

void wl_gx_target_be_copy_end(void) {
    wl_gx_wii_copy_filter(true);
    // (GX's texture cache may hold what was in the destinations)
    GX_InvalidateTexAll();
    wl_gx_wii_note_tex_invalidate();
    WL_TEX_TRACE(wl_tex_trace_event1(WL_TEX_TRACE_INVALIDATE, 1, 0));
    if (wl_gx_bisect()->copy_tex_sync) {
        GX_TexModeSync(); // (the switch copytexsync: the texture pipeline drained after the copies, man GXTexModeSync)
    }
    wl_gx_wii_note_commands();
}

// (gx_wii.c's; weak: this file's test links its own wl_gx_invalidate_shadow alone)
void wl_gx_wii_invalidate_shadow_own(void) __attribute__((weak));

// the shadow forgotten after the GX set here, the maps this file loaded forgotten already (wl_gx_wii_texmaps_loaded)
static void invalidate_own(void) {
    if (wl_gx_wii_invalidate_shadow_own != NULL) {
        wl_gx_wii_invalidate_shadow_own();
    } else {
        wl_gx_invalidate_shadow();
    }
}

void wl_gx_target_be_scissor(uint32_t x, uint32_t w, uint32_t h) {
    GX_SetScissor(x, 0, w, h);
    invalidate_own();
}

// A quad over a rectangle of the back buffer's pixels: its colour and alpha from texture map 0 or a
// constant colour, its depth from texture map 1 (a Z texture, when `z_texture`) or a constant depth.
static void quad(float x0, float y0, float x1, float y1, const GXColor *colour, float depth, bool textured,
                 bool z_texture, uint32_t back_w, uint32_t back_h) {
    Mtx44 matrix;
    Mtx identity;
    static const float corners[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};

    if (wl_gx_bisect()->no_quads) {
        invalidate_own(); // (the bisection: no quad; the state its callers set stays)
        return;
    }
    memset(matrix, 0, sizeof matrix);
    matrix[0][0] = 2.0f / (float)back_w;
    matrix[0][3] = -1.0f;
    matrix[1][1] = -2.0f / (float)back_h;
    matrix[1][3] = 1.0f;
    matrix[2][2] = 1.0f;
    matrix[3][3] = 1.0f;
    GX_LoadProjectionMtx(matrix, GX_ORTHOGRAPHIC);
    // (the depth by the viewport's range, near = far = depth: GX writes depth * 0xFFFFFF whatever the vertices' z,
    // and the vertices sit at clip z -0.5, inside the clip volume. At depth - 1 a depth of 1 put the quad on GX's
    // far clip plane, clip z 0, which a console discards (Dolphin draws it): a colour-and-depth clear at depth 1
    // never drew, and the rows no display copy clears (a target taller than the back buffer's, owning the EFB) kept
    // stale depth that failed every draw after. The switch quadfarold: as before)
    const bool far_old = wl_gx_bisect()->quad_far_old;
    if (far_old) {
        GX_SetViewport(0.0f, 0.0f, (f32)back_w, (f32)back_h, 0.0f, 1.0f);
    } else {
        GX_SetViewport(0.0f, 0.0f, (f32)back_w, (f32)back_h, depth, depth);
    }
    // (fog left as the device set it: the device sends its fog only when the game's states change, so a quad that
    // turned it off left the draws after it unfogged until then: xi-on-anything run c29's floor flashed bright)
    GX_SetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_CLEAR);
    GX_SetAlphaCompare(GX_ALWAYS, 0, GX_AOP_AND, GX_ALWAYS, 0);
    GX_SetCullMode(GX_CULL_NONE);
    // (no dither: an RGBA6 EFB dithers what is written to it (GX man GXSetDither: valid for RGBA6 and RGB565),
    // so a parked colour drawn back came back up to a step brighter at each restore, and a clear's colour as a
    // 4x4 pattern; GXInit's dither is put back after the quad. The switch quadditherold: left on)
    bool undither = !wl_gx_bisect()->quad_dither_old;
    if (undither) {
        GX_SetDither(GX_DISABLE);
    }
    // (no stage reads an indirect texture)
    GX_SetNumIndStages(0);
    GX_SetTevDirect(GX_TEVSTAGE0);
    GX_SetTevDirect(GX_TEVSTAGE1);
    // (no stage reads a channel; an untextured quad still has one, from the registers: GX never has
    // no channel and no coordinate at once, gx_direct_wii.c)
    GX_SetNumChans(textured ? 0 : 1);
    if (!textured) {
        GX_SetChanCtrl(GX_COLOR0A0, GX_DISABLE, GX_SRC_REG, GX_SRC_REG, GX_LIGHTNULL, GX_DF_NONE, GX_AF_NONE);
    }
    GX_SetNumTevStages(textured && z_texture ? 2 : 1);
    if (textured) {
        GX_SetNumTexGens(1);
        GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORD0, GX_TEXMAP0, GX_COLORNULL);
        GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
        GX_SetTevOp(GX_TEVSTAGE0, GX_REPLACE);
        if (z_texture) {
            // (the Z texture is the last stage's texture; the colour passes)
            GX_SetTevOrder(GX_TEVSTAGE1, GX_TEXCOORD0, GX_TEXMAP1, GX_COLORNULL);
            GX_SetTevSwapMode(GX_TEVSTAGE1, GX_TEV_SWAP0, GX_TEV_SWAP0);
            GX_SetTevColorIn(GX_TEVSTAGE1, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_CPREV);
            GX_SetTevAlphaIn(GX_TEVSTAGE1, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_APREV);
            GX_SetTevColorOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
            GX_SetTevAlphaOp(GX_TEVSTAGE1, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
            GX_SetZTexture(GX_ZT_REPLACE, GX_TF_Z24X8, 0);
            GX_SetZCompLoc(GX_FALSE);
        }
    } else {
        GX_SetNumTexGens(0);
        GX_SetTevColor(GX_TEVREG0, *colour);
        GX_SetTevOrder(GX_TEVSTAGE0, GX_TEXCOORDNULL, GX_TEXMAP_NULL, GX_COLORNULL);
        GX_SetTevSwapMode(GX_TEVSTAGE0, GX_TEV_SWAP0, GX_TEV_SWAP0);
        GX_SetTevColorIn(GX_TEVSTAGE0, GX_CC_ZERO, GX_CC_ZERO, GX_CC_ZERO, GX_CC_C0);
        GX_SetTevAlphaIn(GX_TEVSTAGE0, GX_CA_ZERO, GX_CA_ZERO, GX_CA_ZERO, GX_CA_A0);
        GX_SetTevColorOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
        GX_SetTevAlphaOp(GX_TEVSTAGE0, GX_TEV_ADD, GX_TB_ZERO, GX_CS_SCALE_1, GX_TRUE, GX_TEVPREV);
    }
    // the vertices: positions in pixels (the depth as z - 1, GX's clip-space depth running from -1,
    // near, to 0, far), and the texture coordinate when a texture is read
    guMtxIdentity(identity);
    GX_LoadPosMtxImm(identity, GX_PNMTX0);
    GX_SetCurrentMtx(GX_PNMTX0);
    GX_ClearVtxDesc();
    GX_SetVtxDesc(GX_VA_POS, GX_DIRECT);
    GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_POS, GX_POS_XYZ, GX_F32, 0);
    if (textured) {
        GX_SetVtxDesc(GX_VA_TEX0, GX_DIRECT);
        GX_SetVtxAttrFmt(GX_VTXFMT0, GX_VA_TEX0, GX_TEX_ST, GX_F32, 0);
        GX_SetTexCoordGen(GX_TEXCOORD0, GX_TG_MTX2x4, GX_TG_TEX0, GX_IDENTITY);
    }

    // (the maps just loaded in effect for the quad: gx_direct_wii.c's texture state flush, man GXTexModeSync;
    // the switch texflushold none)
    if (textured && !wl_gx_bisect()->tex_flush_old) {
        GX_TexModeSync();
    }
    wl_gx_wii_hang_event('Q', (textured ? 1u : 0u) | (z_texture ? 2u : 0u), back_w << 16 | back_h);
    GX_Begin(GX_QUADS, GX_VTXFMT0, 4);
    for (int corner = 0; corner < 4; corner++) {
        GX_Position3f32(x0 + (x1 - x0) * corners[corner][0], y0 + (y1 - y0) * corners[corner][1],
                        far_old ? depth - 1.0f : -0.5f);
        if (textured) {
            GX_TexCoord2f32(corners[corner][0], corners[corner][1]);
        }
    }
    GX_End();
    if (textured && z_texture) {
        GX_SetZTexture(GX_ZT_DISABLE, GX_TF_Z8, 0);
        GX_SetZCompLoc(GX_TRUE);
    }
    if (undither) {
        GX_SetDither(GX_ENABLE);
    }
    invalidate_own();
    wl_gx_wii_note_commands();
}

void wl_gx_target_be_restore(const void *colour, const void *depth, uint32_t x, uint32_t w, uint32_t h,
                             uint32_t back_w, uint32_t back_h) {
    GXTexObj colour_map, depth_map;

    GX_InvalidateTexAll();
    wl_gx_wii_note_tex_invalidate();
    WL_TEX_TRACE(wl_tex_trace_event1(WL_TEX_TRACE_INVALIDATE, 2, 0));
    GX_InitTexObj(&colour_map, (void *)colour, (u16)w, (u16)h, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&colour_map, GX_NEAR, GX_NEAR);
    GX_LoadTexObj(&colour_map, GX_TEXMAP0);
    wl_gx_wii_texmaps_loaded(1u << GX_TEXMAP0);
    if (depth == NULL || wl_gx_bisect()->no_z_restore) {
        // (the colour alone: the depth there is the back buffer's still)
        GX_SetColorUpdate(GX_TRUE);
        GX_SetAlphaUpdate(GX_TRUE);
        GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
        GX_SetZCompLoc(GX_TRUE);
        quad((float)x, 0.0f, (float)(x + w), (float)h, NULL, 0.0f, true, false, back_w, back_h);
        return;
    }
    GX_InitTexObj(&depth_map, (void *)depth, (u16)w, (u16)h, GX_TF_Z24X8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&depth_map, GX_NEAR, GX_NEAR);
    GX_LoadTexObj(&depth_map, GX_TEXMAP1);
    wl_gx_wii_texmaps_loaded(1u << GX_TEXMAP1);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_TRUE);
    GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    quad((float)x, 0.0f, (float)(x + w), (float)h, NULL, 0.0f, true, true, back_w, back_h);
}

void wl_gx_target_be_restore_depth(const void *depth, uint32_t x, uint32_t w, uint32_t h, uint32_t back_w,
                                   uint32_t back_h) {
    GXTexObj colour_map, depth_map;

    GX_InvalidateTexAll();
    wl_gx_wii_note_tex_invalidate();
    WL_TEX_TRACE(wl_tex_trace_event1(WL_TEX_TRACE_INVALIDATE, 2, 0));
    // (the quad's colour stage reads the same block as RGBA8, a texture of its size: nothing of it is written, the
    // colour and alpha updates off; the Z texture is the last stage's: GX man GXSetZTexture)
    GX_InitTexObj(&colour_map, (void *)depth, (u16)w, (u16)h, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&colour_map, GX_NEAR, GX_NEAR);
    GX_LoadTexObj(&colour_map, GX_TEXMAP0);
    GX_InitTexObj(&depth_map, (void *)depth, (u16)w, (u16)h, GX_TF_Z24X8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&depth_map, GX_NEAR, GX_NEAR);
    GX_LoadTexObj(&depth_map, GX_TEXMAP1);
    wl_gx_wii_texmaps_loaded(1u << GX_TEXMAP0 | 1u << GX_TEXMAP1);
    GX_SetColorUpdate(GX_FALSE);
    GX_SetAlphaUpdate(GX_FALSE);
    GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    quad((float)x, 0.0f, (float)(x + w), (float)h, NULL, 0.0f, true, true, back_w, back_h);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_TRUE);
}

void wl_gx_target_be_clear(bool colour, bool depth, uint32_t rgba, float z, int x, int y, int rw, int rh,
                           uint32_t back_w, uint32_t back_h) {
    GXColor c = {(u8)(rgba >> 24), (u8)(rgba >> 16), (u8)(rgba >> 8), (u8)rgba};
    float x0 = (float)x, y0 = (float)y;

    GX_SetColorUpdate(colour ? GX_TRUE : GX_FALSE);
    GX_SetAlphaUpdate(colour ? GX_TRUE : GX_FALSE);
    GX_SetZMode(depth ? GX_TRUE : GX_FALSE, GX_ALWAYS, depth ? GX_TRUE : GX_FALSE);
    GX_SetZCompLoc(GX_TRUE);
    quad(x0, y0, x0 + (float)rw, y0 + (float)rh, &c, z, false, false, back_w, back_h);
}

void wl_gx_target_be_squeeze(void *colour, uint32_t back_w, uint32_t back_h, uint32_t x, uint32_t w,
                             bool invalidate) {
    GXTexObj map;

    // The finished picture out of the EFB, which the same copy clears to black for the bars. The
    // clear writes colour, alpha and depth only where their updates are on.
    GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_TRUE);
    GX_SetCopyClear((GXColor){0, 0, 0, 255}, 0x00FFFFFFu);
    wl_gx_wii_copy_filter(false);
    if (invalidate) {
        wl_gpu_buffer_invalidate(colour, wl_gx_tex_bytes(WL_GX_TEX_RGBA8, back_w, back_h));
    }
    GX_SetTexCopySrc(0, 0, (u16)back_w, (u16)back_h);
    GX_SetTexCopyDst((u16)back_w, (u16)back_h, GX_TF_RGBA8, GX_FALSE);
    GX_CopyTex(colour, GX_TRUE);
    GX_PixModeSync();
    wl_gx_wii_hang_event('C', (uint32_t)(uintptr_t)colour, back_w << 16 | back_h);
    wl_gx_wii_note_efb_copy();
    (void)wl_gx_reach_note_if(WL_GX_REACH_COPY, colour, wl_gx_reach_copy_bytes(WL_GX_TEX_RGBA8, back_w, back_h), 0u,
                              back_w << 16 | back_h);
    wl_gx_target_verify_copy(colour, wl_gx_tex_bytes(WL_GX_TEX_RGBA8, back_w, back_h), !invalidate, "a squeeze");
    wl_gx_wii_copy_filter(true);
    GX_InvalidateTexAll();
    wl_gx_wii_note_tex_invalidate();
    // ...and drawn back narrower, filtered, over the bars
    GX_InitTexObj(&map, colour, (u16)back_w, (u16)back_h, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GX_InitTexObjFilterMode(&map, GX_LINEAR, GX_LINEAR);
    GX_LoadTexObj(&map, GX_TEXMAP0);
    wl_gx_wii_texmaps_loaded(1u << GX_TEXMAP0);
    GX_SetScissor(0, 0, (u32)back_w, (u32)back_h);
    GX_SetZMode(GX_FALSE, GX_ALWAYS, GX_FALSE);
    quad((float)x, 0.0f, (float)(x + w), (float)back_h, NULL, 0.0f, true, false, back_w, back_h);
}
