// SPDX-License-Identifier: MIT
// The device's memory GX may still read (xbox/d3d8/device/memory.c, d3d8_mem_retire): GX draws from its FIFO behind
// the processor (RVL SDK GX.pdf 13.6 p145), so a texture's copy made again within a frame (the test title's font cache, its
// glyphs written between two strings), a texture given back for room and a target's picture are kept until GX is past
// the draws sent before them, and only then handed out again. The host's GX is told to stall (wl_host_gx_set_stalled:
// no fence passes, no frame ends) to stand for a GX behind the processor; its waits are counted (sync_calls).
// Synthetic scenes, drawn by wl/gxsoft.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/base/endian.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/d3d8.h"
#include "xbox/d3d8/device/d3d8_internal.h"
#include "xbox/d3d8/device/device.h"

enum { BASE = 0x10000u, ARENA = 0x100000u, PAGES = ARENA / 4096u, W = 640, H = 480 };
// three 128 x 128 A8R8G8B8 textures (64 KB each) and the vertices
enum { VB = BASE + 0x1000u, TEX = BASE + 0x10000u, TEX_BYTES = 128u * 128u * 4u };

static uint8_t *g_arena;
static uint8_t *g_gpu;
static uint8_t g_frame[W * H * 4];
static WlD3d8Device *g_dev;
static uint32_t g_page_epoch[PAGES], g_now;

static void *arena_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_arena + (va - BASE);
}

// the write watch (a page-granular fake of the runtime's, as test_d3d8_glyph.c's)
static uint32_t fake_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    return arena_ptr(NULL, va, bytes) != NULL ? g_now : 0u;
}

static bool fake_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    uint32_t p;

    (void)ctx;
    if (stamp == 0 || arena_ptr(NULL, va, bytes) == NULL) {
        return true;
    }
    for (p = (va - BASE) / 4096u; p <= (va - BASE + bytes - 1u) / 4096u; p++) {
        if (g_page_epoch[p] > stamp) {
            return true;
        }
    }
    return false;
}

static void put32(uint32_t va, uint32_t v) {
    wl_wr_le32(g_arena + (va - BASE), v);
}

static void putf(uint32_t va, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put32(va, u);
}

// a device given `gpu_bytes` of memory of its own, under the watch
static void begin(uint32_t gpu_bytes) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;

    g_arena = calloc(1, ARENA);
    g_gpu = aligned_alloc(32, gpu_bytes);
    memset(g_page_epoch, 0, sizeof g_page_epoch);
    g_now = 1;
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_set_stalled(false);
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = arena_ptr;
    cfg.mem.watch = fake_watch;
    cfg.mem.written = fake_written;
    cfg.arena = g_gpu;
    cfg.arena_bytes = gpu_bytes;
    (void)wl_d3d8_create(&cfg, &g_dev);
    wl_d3d8_set_render_state(g_dev, WL_D3D8_RS_CULLMODE, 0);
}

static void end(void) {
    wl_host_gx_set_stalled(false);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(g_arena);
    free(g_gpu);
    g_arena = NULL;
    g_gpu = NULL;
}

static void present(void) {
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, g_frame, W, H);
}

static uint32_t px(int x, int y) {
    const uint8_t *p = g_frame + ((size_t)y * W + (size_t)x) * 4u;
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

#define ASSERT_PX(x, y, want)                                                                                 \
    do {                                                                                                      \
        uint32_t got_ = px((x), (y));                                                                         \
        if (got_ != (uint32_t)(want)) {                                                                       \
            fprintf(stderr, "line %d: pixel %06X, want %06X\n", __LINE__, (unsigned)got_, (unsigned)(want)); \
            FAIL();                                                                                           \
        }                                                                                                     \
    } while (0)

enum { FVF_RHW = 0x004 | 0x040 | 0x100 }; // XYZRHW, DIFFUSE, TEX1: 28 bytes

// a white quad (x0, y0)-(x1, y1), the whole texture on it (its vertices at VB + 0x200 * slot)
static void draw_at(unsigned slot, float x0, float y0, float x1, float y1) {
    const float v[4][4] = {{x0, y0, 0, 0}, {x1, y0, 1, 0}, {x0, y1, 0, 1}, {x1, y1, 1, 1}};
    uint32_t va = VB + 0x200u * slot, at = va;
    unsigned k;

    for (k = 0; k < 4; k++, at += 28u) {
        putf(at, v[k][0]);
        putf(at + 4, v[k][1]);
        putf(at + 8, 0.5f * 16777215.0f);
        putf(at + 12, 1.0f);
        put32(at + 16, 0xFFFFFFFFu);
        putf(at + 20, v[k][2]);
        putf(at + 24, v[k][3]);
    }
    wl_d3d8_set_fvf(g_dev, FVF_RHW);
    wl_d3d8_draw_vertices_up(g_dev, 6, 4, va, 28);
}

// texture n (0..2): 128 x 128 swizzled A8R8G8B8 at TEX + n * TEX_BYTES, set on stage 0
static void use_texture(unsigned n) {
    WlD3d8Image im;

    memset(&im, 0, sizeof im);
    im.key = 0x1000u + n;
    im.data_va = TEX + n * TEX_BYTES;
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 7u << 20 | 7u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
}

// texture n's texels all `argb`, stored as the guest does (the watch sees it)
static void fill(unsigned n, uint32_t argb) {
    uint32_t va = TEX + n * TEX_BYTES, i;

    for (i = 0; i < TEX_BYTES; i += 4u) {
        put32(va + i, argb);
    }
    for (i = 0; i < TEX_BYTES; i += 4096u) {
        g_page_epoch[(va + i - BASE) / 4096u] = ++g_now;
    }
}

static const D3d8Texture *cached(unsigned n) {
    unsigned i;

    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        if (g_dev->cache[i].valid && g_dev->cache[i].key == 0x1000u + n) {
            return &g_dev->cache[i];
        }
    }
    return NULL;
}

static bool overlaps(const void *a, const void *b, size_t bytes) {
    const uint8_t *x = a, *y = b;
    return x < y + bytes && y < x + bytes;
}

static uint32_t syncs(void) {
    return wl_host_gx_state()->sync_calls;
}

// A texture made again between two draws of a frame waits for nothing: its old copy is retired, not waited for
TEST a_texture_made_again_within_a_frame_waits_for_nothing(void) {
    WlD3d8MemoryStats ms;
    uint32_t before;

    begin(512u << 10);
    fill(0, 0xFFFF0000u);
    use_texture(0);
    draw_at(0, 10, 10, 50, 50);
    before = syncs();
    fill(0, 0xFF00FF00u);
    draw_at(1, 60, 10, 100, 50);
    ASSERT_EQ(before, syncs());
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(1u, ms.retired_now);
    ASSERT_EQ(TEX_BYTES, ms.retired_bytes);
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    ASSERT_PX(80, 30, 0x00FF00);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.retired_now); // (GX past the frame at its present: given back)
    ASSERT_EQ(1u, ms.retired);
    end();
    PASS();
}

// The way before (the switch d3d8retireold): GX waited for before the old copy goes, nothing retired
TEST with_the_retire_off_gx_is_waited_for(void) {
    WlD3d8MemoryStats ms;
    uint32_t before;

    begin(512u << 10);
    wl_d3d8_set_retire(g_dev, false);
    fill(0, 0xFFFF0000u);
    use_texture(0);
    draw_at(0, 10, 10, 50, 50);
    before = syncs();
    fill(0, 0xFF00FF00u);
    draw_at(1, 60, 10, 100, 50);
    ASSERT_EQ(before + 1u, syncs());
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    ASSERT_PX(80, 30, 0x00FF00);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.retired);
    end();
    PASS();
}

// Memory freed in a frame GX has not finished is not handed out again until GX is past it; then it is, and GX's
// texture cache is invalidated before it is drawn from (GX.pdf 8.7 p83)
TEST memory_freed_in_a_frame_is_not_handed_out_before_gx_is_past_it(void) {
    WlD3d8MemoryStats ms;
    WlGxStats gs;
    const D3d8Texture *t;
    void *old, *p;
    uint32_t inval;
    unsigned k;

    begin(512u << 10);
    fill(0, 0xFFFF0000u);
    use_texture(0);
    draw_at(0, 10, 10, 50, 50);
    present();
    wl_host_gx_set_stalled(true); // (GX behind: the frame below not done)
    draw_at(0, 10, 10, 50, 50);
    t = cached(0);
    ASSERT(t != NULL);
    old = t->image;
    fill(0, 0xFF00FF00u);
    draw_at(1, 60, 10, 100, 50);
    t = cached(0);
    ASSERT(t != NULL && t->image != old);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(1u, ms.retired_now);
    for (k = 0; k < 4; k++) {
        // (asks of every size, from both ends: never the retired copy)
        p = d3d8_mem_get(g_dev, TEX_BYTES >> k, k & 1u);
        ASSERT(p != NULL);
        ASSERT_FALSE(overlaps(p, old, TEX_BYTES));
        d3d8_mem_put(g_dev, p);
    }
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(1u, ms.retired_now);
    ASSERT_EQ(0u, ms.retire_waits); // (room elsewhere: GX not waited for)
    wl_host_gx_set_stalled(false); // (GX catches up)
    wl_gx_stats(&gs);
    inval = gs.tex_invalidates;
    p = d3d8_mem_get(g_dev, TEX_BYTES, false);
    ASSERT_EQ(old, p); // (the lowest room again, now that GX is past it)
    wl_gx_stats(&gs);
    ASSERT_EQ(inval + 1u, gs.tex_invalidates);
    d3d8_mem_put(g_dev, p);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.retired_now);
    present();
    ASSERT_PX(30, 30, 0xFF0000);
    ASSERT_PX(80, 30, 0x00FF00);
    end();
    PASS();
}

// With no room while GX is behind (its wait fails, as a hang's 250 ms on the console): a texture is not drawn rather
// than given memory GX may read; the textures given back for room are retired too. Once GX is past them, it is drawn.
TEST no_room_while_gx_is_behind_is_no_texture_not_reused_memory(void) {
    WlD3d8MemoryStats ms;
    const D3d8Retired *r;
    const D3d8Texture *t;
    void *kept[8];
    uint32_t n, i;

    begin(256u << 10); // (three textures' copies and the scratch do not all fit)
    fill(0, 0xFFFF0000u);
    fill(1, 0xFF00FF00u);
    fill(2, 0xFF0000FFu);
    use_texture(0);
    draw_at(0, 10, 10, 50, 50);
    present();
    wl_host_gx_set_stalled(true);
    use_texture(0);
    draw_at(0, 10, 10, 50, 50);
    fill(0, 0xFFFFFF00u);
    draw_at(1, 60, 10, 100, 50); // (made again: the old copy retired)
    use_texture(1);
    draw_at(2, 110, 10, 150, 50);
    use_texture(2);
    draw_at(3, 160, 10, 200, 50); // (no room: GX's wait fails, 0 and 1 given back are retired, 2 not drawn)
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT(ms.failed >= 1u);
    ASSERT(ms.retired_now >= 3u);
    ASSERT_EQ(NULL, cached(2));
    n = ms.retired_now < 8u ? ms.retired_now : 8u;
    for (i = 0; i < n; i++) {
        r = &g_dev->memory.retired[(g_dev->memory.retired_head + i) % D3D8_RETIRE_CAP];
        kept[i] = r->p;
    }
    for (i = 0; i < D3D8_TEX_CACHE; i++) {
        unsigned j;

        t = &g_dev->cache[i];
        for (j = 0; t->image != NULL && j < n; j++) {
            ASSERT_FALSE(overlaps(t->image, kept[j], TEX_BYTES));
        }
    }
    wl_host_gx_set_stalled(false);
    draw_at(3, 160, 10, 200, 50);
    ASSERT(cached(2) != NULL);
    present();
    ASSERT_PX(180, 30, 0x0000FF);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.retired_now);
    end();
    PASS();
}

// The ring full while GX is behind: its oldest waited for, the wait failing (a hang), kept for good (never reused
// early); counted
TEST the_ring_full_waits_for_its_oldest(void) {
    WlD3d8MemoryStats ms;
    WlD3d8Image im;
    uint32_t i, va = TEX + 3u * TEX_BYTES;

    begin(512u << 10);
    memset(&im, 0, sizeof im);
    im.key = 0x1003u;
    im.data_va = va; // (8 x 8: 256 bytes a copy)
    im.format = 0x2u << 4 | 0x06u << 8 | 1u << 16 | 3u << 20 | 3u << 24;
    wl_d3d8_set_texture(g_dev, 0, &im);
    wl_host_gx_set_stalled(true);
    for (i = 0; i < D3D8_RETIRE_CAP + 8u; i++) {
        uint32_t k;

        for (k = 0; k < 256u; k += 4u) {
            put32(va + k, i & 1u ? 0xFF0000FFu : 0xFF00FF00u);
        }
        g_page_epoch[(va - BASE) / 4096u] = ++g_now;
        draw_at(0, 10, 10, 50, 50); // (made again at each draw after the first)
    }
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(D3D8_RETIRE_CAP, ms.retired_peak);
    ASSERT_EQ(D3D8_RETIRE_CAP, ms.retired_now);
    ASSERT_EQ(7u, ms.retire_waits);
    ASSERT_EQ(7u, ms.retire_kept);
    wl_host_gx_set_stalled(false);
    present();
    ASSERT_PX(30, 30, 0x0000FF);
    wl_d3d8_memory_stats(g_dev, &ms);
    ASSERT_EQ(0u, ms.retired_now);
    end();
    PASS();
}

SUITE(d3d8_retire) {
    RUN_TEST(a_texture_made_again_within_a_frame_waits_for_nothing);
    RUN_TEST(with_the_retire_off_gx_is_waited_for);
    RUN_TEST(memory_freed_in_a_frame_is_not_handed_out_before_gx_is_past_it);
    RUN_TEST(no_room_while_gx_is_behind_is_no_texture_not_reused_memory);
    RUN_TEST(the_ring_full_waits_for_its_oldest);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_retire);
    GREATEST_MAIN_END();
}
