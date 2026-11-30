// SPDX-License-Identifier: MIT
// (xi vbcroom, vbcdyn, dyntrans, 2026-11-23; written for the port: xi-on-anything's docs/wii.md "Room in the arrays for
// the crowd") A crowd-like frame for vbcache.c: 640 small meshes a frame, each its own vertex buffer (an FVF of
// XYZ | NORMAL | TEX1, textured), more than the 512 entries of before. Half are static (a character's rigid pieces:
// the arrays' own case), half rewritten at every frame (a skinned character's: the write watch finds them written),
// three in four lit by a directional light with the material's colours (GX's lights: the characters'), the others
// unlit. Each run's frames, drawn by wl/gxsoft, are those of every draw fetched (the arrays off: the fetched path) to
// the bit, and the device's counts a frame say how each asked draw was drawn:
//   - the way before (512 entries, d3d8vbcdynold, d3d8dyntransold): 128 a frame find no entry free ("slots full") and
//     are fetched, as the console's crowd was;
//   - now (2,048 entries, vbcdyn, dyntrans): none fetched: the static ones from their arrays from the second frame, the
//     rewritten ones (and the first frame's, first seen) from the frame's arrays;
//   - 512 entries with vbcdyn: the 128 without an entry from the frame's arrays, none fetched;
//   - 2,048 entries alone (d3d8vbcdynold): none without an entry from the second frame on, the first frame's fetched;
//   - the ring (512 KB, GX a frame behind, the console's overlap): with dyntrans the GX-lit blocks given back after
//     their draw (their words gathered into the FIFO), the ring never short; with d3d8dyntransold it runs out, the
//     draws without room fetched; the same frames either way;
//   - (the reviews) a budget too small for the crowd (48 and 128 KB): the draws whose arrays find no room from the
//     frame's arrays, none fetched (with d3d8vbcdynold: fetched); dynlit's gather refused (a GX-lit draw it cannot
//     take): every GX-lit block of the frame's arrays written back after all and read by index, none given back.
// The host's FIFO checker reads every run's vertices as the console's command processor would (no desync, no mismatch,
// GX's vertex cache never read stale, no array read from memory the processor has not committed, no block given back
// that GX read in a frame not yet retired), and every run's misses add up (asked = from their arrays + every miss;
// "slots" = slots full + none to give up; no room = its reasons below WL_D3D8_VBCNOMEM_SUMMED).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { W = 320, H = 240, FRAMES = 6, GX = 32, GY = 20, N = GX * GY, OLD_ENTRIES = 512 };
enum { MC = 6, MR = 4, MV = MC * MR, MI = (MC - 1) * (MR - 1) * 6, STRIDE = 32, VBYTES = MV * STRIDE };
enum { BASE = 0x10000u, VB = BASE + 0x1000u, IB = VB + N * VBYTES, TEX = IB + 0x400u, ARENA = TEX + 0x100u - BASE };
enum { FVF_XYZ = 0x002, FVF_NORMAL = 0x010, FVF_TEX1 = 0x100 };

static uint8_t *g_arena;
static uint8_t g_frame[W * H * 4];
static uint32_t g_gen; // the rewrites of the moving buffers the watch has seen
static WlD3d8Device *g_dev;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

static uint32_t arena_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_gen + 1u;
}

// buffer b rewritten at every frame: the odd ones (a skinned character's)
static bool moving(uint32_t b) {
    return (b & 1u) != 0;
}

static bool arena_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    uint32_t b;

    (void)ctx;
    if (va < VB || va >= VB + (uint32_t)N * VBYTES || bytes == 0) {
        return false;
    }
    for (b = (va - VB) / VBYTES; b < (uint32_t)N && VB + b * VBYTES < va + bytes; b++) {
        if (moving(b) && stamp != g_gen + 1u) {
            return true;
        }
    }
    return false;
}

static void putf(uint32_t va, float f) {
    uint32_t u;

    memcpy(&u, &f, sizeof u);
    wl_wr_le32(g_arena + (va - BASE), u);
}

static uint64_t hash(const void *p, size_t n) {
    const uint8_t *q = (const uint8_t *)p;
    uint64_t h = 1469598103934665603ull;
    size_t i;

    for (i = 0; i < n; i++) {
        h = (h ^ q[i]) * 1099511628211ull;
    }
    return h;
}

// buffer b at frame f: a small bumped grid in its cell of a 32 x 20 crowd, at z about 4, its normal toward the eye; the
// moving ones' bumps and normals the frame's (`all`: every buffer, and the indices, else the moving ones alone)
static void mesh(uint32_t b, uint32_t f, bool all) {
    const float cx = -2.6f + 5.2f * ((float)(b % GX) + 0.5f) / GX, cy = -1.95f + 3.9f * ((float)(b / GX) + 0.5f) / GY;
    const float ph = moving(b) ? 0.45f * (float)f + 0.3f * (float)b : 0.3f * (float)b;
    uint32_t r, c;

    if (!all && !moving(b)) {
        return;
    }
    for (r = 0; r < MR; r++) {
        for (c = 0; c < MC; c++) {
            const uint32_t va = VB + b * VBYTES + (r * MC + c) * STRIDE;
            const float u = (float)c / (MC - 1), v = (float)r / (MR - 1);
            const float nx = 0.35f * sinf(3.1f * u + ph), ny = 0.3f * cosf(2.3f * v + ph);
            const float l = sqrtf(nx * nx + ny * ny + 1.0f);

            putf(va, cx + (u - 0.5f) * 0.14f);
            putf(va + 4, cy + (v - 0.5f) * 0.16f);
            putf(va + 8, 4.0f + 0.03f * sinf(2.0f * u + ph) * cosf(1.7f * v));
            putf(va + 12, nx / l), putf(va + 16, ny / l), putf(va + 20, -1.0f / l);
            putf(va + 24, 2.0f * u), putf(va + 28, 1.5f * v);
        }
    }
    if (all && b == 0) {
        uint32_t k = 0;

        for (r = 0; r + 1u < MR; r++) {
            for (c = 0; c + 1u < MC; c++) {
                const uint16_t a = (uint16_t)(r * MC + c), e = (uint16_t)(a + 1u), d = (uint16_t)(a + MC);
                const uint16_t g = (uint16_t)(d + 1u), tri[6] = {a, e, d, e, g, d};

                for (unsigned j = 0; j < 6; j++, k++) {
                    wl_wr_le16(g_arena + (IB - BASE) + 2u * k, tri[j]);
                }
            }
        }
    }
}

// a run: the arrays' budget (0: off, every draw fetched), the entries (0: the default), the switches, the ring's KB
// (0: the default) and GX a frame behind
typedef struct Cfg {
    uint32_t kb, entries, ring_kb;
    bool vbcdyn_old, dyntrans_old, lag;
    bool refuse_gather; // (dynlit's gather refused: d3d8_dynlit_refuse_for_tests)
    uint32_t step_at, step_entries; // (the entries' number set to step_entries before frame step_at's draws; 0 none)
} Cfg;

// each frame's hash and lit pixels, the asked draws, those from their arrays, from the frame's arrays, without an entry
// free, and of the frame's arrays' those without room, a frame; the statistics at the end
typedef struct Run {
    uint64_t frame[FRAMES];
    uint32_t lit[FRAMES], asked[FRAMES], served[FRAMES], dyn[FRAMES], slots[FRAMES], noroom[FRAMES];
    WlD3d8DrawStats st;
} Run;

static uint32_t fetched(const Run *r, uint32_t f) {
    return r->asked[f] - r->served[f] - r->dyn[f];
}

static void frames(const Cfg *cfg, Run *out) {
    static const float ident[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    // (Direct3D's left-handed perspective: 60 degrees, 4:3, z 1..50)
    static const float proj[16] = {1.299f, 0, 0, 0, 0, 1.732f, 0, 0, 0, 0, 50.0f / 49.0f, 1, 0, 0, -50.0f / 49.0f, 0};
    WlGxSoftConfig soft;
    WlD3d8Config dc;
    WlD3d8Viewport vp = {0, 0, W, H, 0.0f, 1.0f};
    WlD3d8Material mat;
    WlD3d8Light l;
    WlD3d8Image im;
    WlD3d8DrawStats was;
    uint32_t f, b, i;

    memset(out, 0, sizeof *out);
    g_arena = calloc(1, ARENA);
    g_gen = 0;
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&dc, 0, sizeof dc);
    dc.width = W;
    dc.height = H;
    dc.mem.ptr = arena_ptr;
    dc.mem.watch = arena_watch;
    dc.mem.written = arena_written;
    wl_d3d8_set_vbcdyn_old(cfg->vbcdyn_old);
    wl_d3d8_set_dyntrans_old(cfg->dyntrans_old);
    wl_d3d8_set_dynarrays_kb(cfg->ring_kb);
    d3d8_dynlit_refuse_for_tests(cfg->refuse_gather);
    (void)wl_d3d8_create(&dc, &g_dev);
    wl_d3d8_set_vbcache_entries(g_dev, cfg->entries);
    wl_d3d8_set_vbcache(g_dev, cfg->kb);
    wl_d3d8_set_viewport(g_dev, &vp);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_ZENABLE, 1);
    // (the material's colours, a directional light: GX's lights, the characters')
    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = 0.9f, mat.diffuse[1] = 0.8f, mat.diffuse[2] = 0.6f, mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.3f;
    wl_d3d8_set_material(g_dev, &mat);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
    memset(&l, 0, sizeof l);
    l.type = 3u;
    l.diffuse[0] = l.diffuse[1] = l.diffuse[2] = 0.75f;
    l.direction[0] = 0.3f, l.direction[1] = -0.2f, l.direction[2] = 0.93f;
    l.range = 100.0f;
    l.attenuation0 = 1.0f;
    wl_d3d8_set_light(g_dev, 0, &l);
    wl_d3d8_light_enable(g_dev, 0, 1);
    for (i = 0; i < 16; i++) {
        wl_wr_le32(g_arena + (TEX - BASE) + 4u * i, 0xFF000000u | (i * 0x0F3355u & 0xFFFFFFu) | 0x303030u);
    }
    memset(&im, 0, sizeof im);
    im.key = 0x5000u;
    im.data_va = TEX;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 2u << 20 | 2u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLOROP, 4);   // MODULATE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG1, 2); // TEXTURE
    wl_d3d8_set_texture_stage_state(g_dev, 0, WL_D3D8_TSS_COLORARG2, 0); // DIFFUSE
    wl_d3d8_set_transform(g_dev, 0, ident);
    wl_d3d8_set_transform(g_dev, 1, proj);
    wl_d3d8_set_transform(g_dev, 6, ident);
    wl_d3d8_set_fvf(g_dev, FVF_XYZ | FVF_NORMAL | FVF_TEX1);
    for (b = 0; b < (uint32_t)N; b++) {
        mesh(b, 0, true);
    }
    wl_d3d8_draw_stats(g_dev, &was);
    for (f = 0; f < FRAMES; f++) {
        WlD3d8DrawStats st;

        if (f != 0) {
            for (b = 0; b < (uint32_t)N; b++) {
                mesh(b, f, false); // (the moving buffers rewritten: seen by the watch at this frame's draws)
            }
            g_gen++;
        }
        if (cfg->step_at != 0 && f == cfg->step_at) {
            wl_d3d8_set_vbcache_entries(g_dev, cfg->step_entries); // (the cache given up, asked again at the next draw)
        }
        wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        for (b = 0; b < (uint32_t)N; b++) {
            // (one in four of the moving ones unlit, the rest GX-lit)
            wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_LIGHTING, b % 4u != 3u ? 1u : 0u);
            wl_d3d8_set_stream_source(g_dev, 0, VB + b * VBYTES, STRIDE);
            wl_d3d8_draw_indexed_vertices(g_dev, 5, MI, IB);
        }
        if (cfg->lag) {
            // (GX a frame behind: this frame retired only once the next has ended, as the console's overlap)
            wl_host_gx_set_stalled(false);
            wl_host_gx_set_stalled(true);
        }
        wl_d3d8_present(g_dev);
        (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
        out->frame[f] = hash(g_frame, sizeof g_frame);
        for (i = 0; i < (uint32_t)W * H; i++) {
            out->lit[f] += (g_frame[4 * i] | g_frame[4 * i + 1] | g_frame[4 * i + 2]) != 0 ? 1u : 0u;
        }
        wl_d3d8_draw_stats(g_dev, &st);
        out->asked[f] = st.ffa_asked - was.ffa_asked;
        out->served[f] = st.ffa_draws - was.ffa_draws;
        out->dyn[f] = st.dyn_draws - was.dyn_draws;
        out->slots[f] = st.vbc_slots_full - was.vbc_slots_full;
        out->noroom[f] = st.dyn_nomem - was.dyn_nomem;
        was = st;
    }
    wl_host_gx_set_stalled(false);
    wl_d3d8_draw_stats(g_dev, &out->st);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_d3d8_set_vbcdyn_old(false);
    wl_d3d8_set_dyntrans_old(false);
    wl_d3d8_set_dynarrays_kb(0);
    d3d8_dynlit_refuse_for_tests(false);
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    g_arena = NULL;
}

static Run g_ref, g_run;

// the fetched path's frames (the arrays off), once
static void reference(void) {
    static bool made;
    Cfg c;

    if (!made) {
        memset(&c, 0, sizeof c);
        frames(&c, &g_ref);
        made = true;
    }
}

// a run of `cfg` into g_run: its frames those of the fetched path to the bit, every draw asked, the FIFO's vertices
// as the console reads them
static enum greatest_test_res run(const Cfg *cfg) {
    const WlGxFifoCheck *r;
    uint32_t f, misses = 0, nomem = 0;
    unsigned k;

    reference();
    wl_host_gx_fifo_check(true);
    wl_host_gx_fifo_check_reset();
    frames(cfg, &g_run);
    r = wl_host_gx_fifo_check_result();
    wl_host_gx_fifo_check(false);
    for (f = 0; f < FRAMES; f++) {
        ASSERT(g_ref.lit[f] > 30000u); // (the crowd drawn: ~640 meshes of ~70 pixels)
        ASSERT_EQ_FMT((unsigned long long)g_ref.frame[f], (unsigned long long)g_run.frame[f], "%llx");
        ASSERT_EQ((uint32_t)N, g_run.asked[f]);
        ASSERT_EQ(0u, g_ref.served[f] + g_ref.dyn[f]); // (the fetched path's: none from arrays)
    }
    ASSERT(r->primitives > 0u);
    ASSERT_EQ(0u, r->desyncs);
    ASSERT_EQ(0u, r->mismatches);
    ASSERT_EQ(0u, r->vc_stale);
    // (dyntrans: no array read from a block not written back, none given back that GX read)
    ASSERT_EQ(0u, r->arrays_unready);
    ASSERT_EQ(0u, r->arrays_given_back);
    ASSERT_EQ(0u, r->unready_lost);
    // (the counters add up)
    for (k = 0; k < (unsigned)WL_D3D8_VBCMISS_COUNT; k++) {
        misses += g_run.st.vbc_miss[k];
        ASSERT(g_run.st.dyn_why[k] <= g_run.st.vbc_miss[k]);
    }
    for (k = 0; k < (unsigned)WL_D3D8_VBCNOMEM_SUMMED; k++) {
        nomem += g_run.st.vbc_nomem_why[k];
    }
    ASSERT_EQ(g_run.st.vbc_asked, g_run.st.vbc_draws + misses);
    ASSERT_EQ(g_run.st.vbc_miss[WL_D3D8_VBCMISS_SLOTS], g_run.st.vbc_slots_full + g_run.st.vbc_slots_none);
    ASSERT_EQ(g_run.st.vbc_nomem, nomem);
    ASSERT_EQ(0u, g_run.st.vbc_unwatched); // (the test's watch follows every buffer)
    PASS();
}

static Cfg cfg_of(uint32_t entries, bool vbcdyn_old, bool dyntrans_old) {
    Cfg c;

    memset(&c, 0, sizeof c);
    c.kb = 1024u;
    c.entries = entries;
    c.vbcdyn_old = vbcdyn_old;
    c.dyntrans_old = dyntrans_old;
    return c;
}

// the way before: 512 entries, the first 512 buffers' (a frame's, then the one before's: none given up), the other 128
// "slots full" and fetched at every frame; of the 512, the static ones from their arrays from the second frame, the
// rewritten ones from the frame's arrays (dynarrays: found written)
TEST the_way_before_finds_no_slot_for_the_crowd_and_fetches_it(void) {
    const Cfg c = cfg_of(OLD_ENTRIES, true, true);
    uint32_t f;

    CHECK_CALL(run(&c));
    ASSERT_EQ((uint32_t)OLD_ENTRIES, g_run.st.vbc_entries);
    ASSERT_EQ((uint32_t)N, fetched(&g_run, 0)); // (the first frame: every buffer first seen or without an entry)
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ((uint32_t)(N - OLD_ENTRIES), g_run.slots[f]);
    }
    for (f = 1; f < FRAMES; f++) {
        ASSERT_EQ((uint32_t)(N - OLD_ENTRIES), fetched(&g_run, f));
        ASSERT_EQ((uint32_t)OLD_ENTRIES / 2u, g_run.served[f]);
        ASSERT_EQ((uint32_t)OLD_ENTRIES / 2u, g_run.dyn[f]);
    }
    ASSERT_EQ(g_run.st.dyn_draws, g_run.st.dyn_why[WL_D3D8_VBCMISS_WRITTEN]);
    ASSERT_EQ((uint32_t)(N - OLD_ENTRIES) * FRAMES, g_run.st.vbc_miss[WL_D3D8_VBCMISS_SLOTS]);
    ASSERT_EQ((uint32_t)OLD_ENTRIES, g_run.st.vbc_miss[WL_D3D8_VBCMISS_FIRST]);
    ASSERT_EQ(0u, g_run.st.dyn_back);
    PASS();
}

// now: 2,048 entries, every asked draw its buffer's arrays do not give from the frame's arrays: none fetched at any
// frame, none without an entry; the static ones from their arrays from the second frame, the rewritten ones from the
// frame's arrays (their GX-lit blocks given back after their draw), the first frame's from the frame's arrays
TEST now_every_asked_draw_of_the_crowd_is_from_arrays(void) {
    const Cfg c = cfg_of(0, false, false);
    uint32_t f;

    CHECK_CALL(run(&c));
    ASSERT_EQ((uint32_t)D3D8_VBC_ENTRIES, g_run.st.vbc_entries);
    ASSERT_EQ((uint32_t)N, g_run.st.vbc_live);
    ASSERT_EQ((uint32_t)N, g_run.dyn[0]);
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ(0u, fetched(&g_run, f));
        ASSERT_EQ(0u, g_run.slots[f]);
        ASSERT_EQ(0u, g_run.noroom[f]);
    }
    for (f = 1; f < FRAMES; f++) {
        ASSERT_EQ((uint32_t)N / 2u, g_run.served[f]);
        ASSERT_EQ((uint32_t)N / 2u, g_run.dyn[f]);
    }
    ASSERT_EQ((uint32_t)N, g_run.st.dyn_why[WL_D3D8_VBCMISS_FIRST]);
    ASSERT_EQ((uint32_t)N / 2u * (FRAMES - 1u), g_run.st.dyn_why[WL_D3D8_VBCMISS_WRITTEN]);
    ASSERT_EQ(0u, g_run.st.vbc_slots_full);
    // (dyntrans: every GX-lit draw of the frame's arrays gathered, its block given back; the unlit ones read by index)
    ASSERT_EQ(g_run.st.dyn_lit_gathered, g_run.st.dyn_back);
    ASSERT_EQ((uint32_t)N * 3u / 4u + (uint32_t)N / 4u * (FRAMES - 1u), g_run.st.dyn_back);
    PASS();
}

// vbcdyn alone (the 512 entries of before): the 128 without an entry from the frame's arrays, none fetched
TEST vbcdyn_alone_draws_the_buffers_without_an_entry_from_the_frames_arrays(void) {
    const Cfg c = cfg_of(OLD_ENTRIES, false, false);
    uint32_t f;

    CHECK_CALL(run(&c));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ((uint32_t)(N - OLD_ENTRIES), g_run.slots[f]);
        ASSERT_EQ(0u, fetched(&g_run, f));
    }
    ASSERT_EQ((uint32_t)(N - OLD_ENTRIES) * FRAMES, g_run.st.dyn_why[WL_D3D8_VBCMISS_SLOTS]);
    ASSERT_EQ(g_run.st.vbc_miss[WL_D3D8_VBCMISS_SLOTS], g_run.st.dyn_why[WL_D3D8_VBCMISS_SLOTS]);
    PASS();
}

// the entries alone (d3d8vbcdynold): every buffer an entry; the first frame's fetched (first seen), none after it
TEST the_entries_alone_hold_the_crowd(void) {
    const Cfg c = cfg_of(0, true, false);
    uint32_t f;

    CHECK_CALL(run(&c));
    ASSERT_EQ((uint32_t)N, fetched(&g_run, 0));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ(0u, g_run.slots[f]);
    }
    for (f = 1; f < FRAMES; f++) {
        ASSERT_EQ(0u, fetched(&g_run, f));
        ASSERT_EQ((uint32_t)N / 2u, g_run.served[f]);
    }
    PASS();
}

// the entries' number changed during the run (the adapter's FFXI_GX_STEP vbcentries): the cache given up, the next
// frame's draws first seen again in a cache of the new number, and the frames still the fetched path's
TEST the_entries_change_at_run_time(void) {
    Cfg c = cfg_of(OLD_ENTRIES, false, false);

    c.step_at = 3;
    c.step_entries = 4096u;
    CHECK_CALL(run(&c));
    ASSERT_EQ(4096u, g_run.st.vbc_entries);
    ASSERT_EQ((uint32_t)(N - OLD_ENTRIES), g_run.slots[2]);
    ASSERT_EQ(0u, g_run.slots[3]);
    ASSERT_EQ(0u, g_run.slots[4]);
    ASSERT_EQ((uint32_t)N, g_run.dyn[3]); // (every buffer first seen again: from the frame's arrays)
    ASSERT_EQ((uint32_t)N / 2u, g_run.served[4]);
    ASSERT_EQ((uint32_t)N, g_run.st.vbc_live);
    c.step_entries = 1u; // (at least 64)
    CHECK_CALL(run(&c));
    ASSERT_EQ(64u, g_run.st.vbc_entries);
    c.step_entries = 0u; // (the default)
    c.entries = 64u;
    CHECK_CALL(run(&c));
    ASSERT_EQ((uint32_t)D3D8_VBC_ENTRIES, g_run.st.vbc_entries);
    PASS();
}

// the ring of 512 KB with GX a frame behind: the rewritten draws' blocks of two frames do not fit it with every block
// kept (d3d8dyntransold: draws without room, fetched); with dyntrans the GX-lit ones' given back after their draw,
// the unlit ones' alone kept, and it never runs out
TEST dyntrans_keeps_the_ring_from_running_out_with_gx_a_frame_behind(void) {
    Cfg c = cfg_of(0, false, true);
    uint32_t f, noroom = 0, fetch = 0;

    c.ring_kb = 512u;
    c.lag = true;
    CHECK_CALL(run(&c));
    for (f = 0; f < FRAMES; f++) {
        noroom += g_run.noroom[f];
        fetch += fetched(&g_run, f);
    }
    ASSERT(noroom > 0u);
    ASSERT_EQ(noroom, fetch);
    ASSERT_EQ(0u, g_run.st.dyn_back);
    c.dyntrans_old = false;
    CHECK_CALL(run(&c));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ(0u, g_run.noroom[f]);
        ASSERT_EQ(0u, fetched(&g_run, f));
    }
    ASSERT(g_run.st.dyn_back > 0u);
    PASS();
}

// (the reviews) a budget too small for the crowd: the static buffers' arrays mostly find no room (the class the console's
// crowd had ~240 a frame of with the budget full); with vbcdyn those draws from the frame's arrays, none fetched, and
// with d3d8vbcdynold fetched as before
TEST a_budget_too_small_for_the_crowd_draws_the_rest_from_the_frames_arrays(void) {
    static const uint32_t kbs[] = {48u, 128u};
    unsigned i;
    uint32_t f, fetch;

    for (i = 0; i < sizeof kbs / sizeof kbs[0]; i++) {
        Cfg c = cfg_of(0, false, false);

        c.kb = kbs[i];
        CHECK_CALL(run(&c));
        ASSERT(g_run.st.vbc_miss[WL_D3D8_VBCMISS_NOMEM] > (uint32_t)N / 4u); // (most of the static ones, each frame)
        ASSERT_EQ(g_run.st.vbc_miss[WL_D3D8_VBCMISS_NOMEM], g_run.st.dyn_why[WL_D3D8_VBCMISS_NOMEM]);
        ASSERT(g_run.st.vbc_nomem > 0u);
        for (f = 0; f < FRAMES; f++) {
            ASSERT_EQ(0u, fetched(&g_run, f));
            ASSERT_EQ(0u, g_run.slots[f]);
        }
        c.vbcdyn_old = true;
        CHECK_CALL(run(&c));
        ASSERT(g_run.st.vbc_miss[WL_D3D8_VBCMISS_NOMEM] > (uint32_t)N / 4u);
        ASSERT_EQ(0u, g_run.st.dyn_why[WL_D3D8_VBCMISS_NOMEM]);
        for (f = 1, fetch = 0; f < FRAMES; f++) {
            fetch += fetched(&g_run, f);
        }
        ASSERT(fetch > 0u);
    }
    PASS();
}

// (the reviews) dynlit's gather refused for every draw (a GX-lit draw it cannot take, d3d8_dynlit_refuse_for_tests):
// each GX-lit block of the frame's arrays, made not written back (dyntrans), is written back after all
// (d3d8_vbcache_dyn_commit) and kept, GX reading it by index; none given back. The checker finds no array read from
// a block not written back (a missing d3d8_vbcache_dyn_commit would be), the frames the fetched path's
TEST a_gx_lit_block_dynlit_does_not_gather_is_written_back_and_kept(void) {
    Cfg c = cfg_of(0, false, false);
    uint32_t f;

    c.refuse_gather = true;
    CHECK_CALL(run(&c));
    for (f = 0; f < FRAMES; f++) {
        ASSERT_EQ(0u, fetched(&g_run, f));
    }
    ASSERT_EQ(0u, g_run.st.dyn_lit_gathered);
    ASSERT_EQ(0u, g_run.st.dyn_back);
    // (the GX-lit ones of the frame's arrays: three in four of the first frame's, of the rewritten ones after it)
    ASSERT_EQ((uint32_t)N * 3u / 4u + (uint32_t)N / 4u * (FRAMES - 1u), g_run.st.dyn_late_commits);
    c.refuse_gather = false; // (the gather: none written back late, every GX-lit block given back)
    CHECK_CALL(run(&c));
    ASSERT_EQ(0u, g_run.st.dyn_late_commits);
    ASSERT_EQ(g_run.st.dyn_lit_gathered, g_run.st.dyn_back);
    PASS();
}

SUITE(vbcroom) {
    RUN_TEST(the_way_before_finds_no_slot_for_the_crowd_and_fetches_it);
    RUN_TEST(now_every_asked_draw_of_the_crowd_is_from_arrays);
    RUN_TEST(vbcdyn_alone_draws_the_buffers_without_an_entry_from_the_frames_arrays);
    RUN_TEST(the_entries_alone_hold_the_crowd);
    RUN_TEST(the_entries_change_at_run_time);
    RUN_TEST(dyntrans_keeps_the_ring_from_running_out_with_gx_a_frame_behind);
    RUN_TEST(a_budget_too_small_for_the_crowd_draws_the_rest_from_the_frames_arrays);
    RUN_TEST(a_gx_lit_block_dynlit_does_not_gather_is_written_back_and_kept);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(vbcroom);
    GREATEST_MAIN_END();
}
