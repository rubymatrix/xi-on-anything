// SPDX-License-Identifier: MIT
// draw4 (wave fps13): a draw's own work less gives the pictures, the draw statistics and the kept inputs the way before
// gave (the switch d3d8draw4old, wl_d3d8_set_draw4_old). The processor's draws of every Xbox primitive with vertices
// behind the eye (one, several, every one: w negative, 0 and -0) and the workload-shaped scene of d3d8_fetch_scene.h drawn
// many times (its coordinates' counts past a thousand), by the host's software GX, compared byte for byte, with every
// draw statistic; and draws kept by fetchcache.c (more declarations than its plans, one made anew in place, the same
// range again and again, stores between frames) giving the same inputs and the same cache statistics both ways.
#define _POSIX_C_SOURCE 200809L // (fork, pipe: the kept-inputs runs apart, below)
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "d3d8_fetch_scene.h"
#include "greatest.h"
#include "wl/gxsoft/gxsoft.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"
#include "xbox/d3d8/device/d3d8_internal.h"

enum {
    W = 640,
    H = 480,
    VB_SCREEN = FS_BASE + 0x40000u, // XYZRHW | DIFFUSE | SPECULAR | TEX2: 40 bytes a vertex
    STRIDE = 40,
    COUNT = 24, // a primitive's vertices: two rows of 12 across the screen
    PRIMS = 10,
    BANDS = 4 // the ways vertices are behind the eye
};

static WlD3d8Device *g_dev;

// vertex i of a band at row `band`: its rhw 1 but behind the eye where `way` says (rhw -1, or rhw infinite: w 0, or
// -infinite: w -0)
static void band(uint32_t va, int row, int way) {
    uint32_t i;

    for (i = 0; i < COUNT; i++) {
        uint32_t at = va + i * STRIDE;
        float rhw = 1.0f;

        if ((way == 0 && i == 5u) || (way == 1 && i % 5u == 2u) || way == 3) {
            rhw = -1.0f;
        } else if (way == 1 && i % 7u == 3u) {
            rhw = INFINITY;
        } else if (way == 1 && i % 11u == 4u) {
            rhw = -INFINITY;
        } else if (way == 2) {
            rhw = 1.0f / (1.0f + 0.1f * (float)i); // (w that differ, none behind)
        }
        fs_putf(at, 16.0f + 50.0f * (float)(i / 2u) + ((i & 3u) == 3u ? 7.0f : 0.0f));
        fs_putf(at + 4, 20.0f + 42.0f * (float)row + ((i & 1u) ? 36.0f : 0.0f));
        fs_putf(at + 8, (0.2f + 0.02f * (float)i) * 16777215.0f);
        fs_putf(at + 12, rhw);
        fs_put32(at + 16, 0xFF102030u + i * 0x0A0703u);
        fs_put32(at + 20, 0x80FFFFFFu - i * 0x030507u);
        fs_putf(at + 24, (float)i / 6.0f);
        fs_putf(at + 28, (float)(i & 1u));
        fs_putf(at + 32, 3.0f - (float)i / 5.0f);
        fs_putf(at + 36, 0.5f);
    }
}

static int begin(void) {
    WlGxSoftConfig soft;
    WlD3d8Config cfg;
    int b;

    fs_arena = calloc(1, FS_ARENA);
    memset(&soft, 0, sizeof soft);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_gxsoft_attach(&soft);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &g_dev) != WL_OK) {
        return -1;
    }
    for (b = 0; b < BANDS; b++) {
        band(VB_SCREEN + (uint32_t)b * COUNT * STRIDE, b, b);
    }
    return fs_setup(g_dev);
}

static void end(void) {
    fs_teardown(g_dev);
    wl_d3d8_destroy(g_dev);
    g_dev = NULL;
    wl_gxsoft_detach();
    wl_gx_shutdown();
    free(fs_arena);
    fs_arena = NULL;
}

// every Xbox primitive (1 points .. 10 polygon) of every band, pre-transformed; then the scene, many times
static void draws(WlD3d8Device *dev) {
    uint32_t prim, b, k;

    wl_d3d8_set_vertex_shader(dev, NULL);
    wl_d3d8_set_fvf(dev, 0x004 | 0x040 | 0x080 | 0x200);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 0);
    for (b = 0; b < BANDS; b++) {
        for (prim = 1; prim <= PRIMS; prim++) {
            wl_d3d8_draw_vertices_up(dev, prim, COUNT - (prim + b) % 3u, VB_SCREEN + b * COUNT * STRIDE, STRIDE);
        }
    }
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_ZENABLE, 1);
    for (k = 0; k < 8u; k++) {
        fs_draws(dev);
    }
}

static int picture(bool old, uint8_t *rgba, WlD3d8Stats *st, WlD3d8DrawStats *ds) {
    wl_d3d8_set_draw4_old(old);
    if (begin() != 0) {
        wl_d3d8_set_draw4_old(false);
        return -1;
    }
    wl_d3d8_clear(g_dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    draws(g_dev);
    wl_d3d8_stats(g_dev, st);
    wl_d3d8_draw_stats(g_dev, ds);
    wl_d3d8_present(g_dev);
    (void)wl_d3d8_read_frame(g_dev, rgba, W, H);
    end();
    wl_d3d8_set_draw4_old(false);
    return 0;
}

TEST the_draws_are_drawn_and_counted_the_same_both_ways(void) {
    static uint8_t a[W * H * 4], b[W * H * 4];
    WlD3d8Stats sa, sb;
    WlD3d8DrawStats da, db;
    uint32_t lit = 0, d = 0;
    size_t i, first = sizeof a;

    memset(&da, 0, sizeof da);
    memset(&db, 0, sizeof db);
    ASSERT_EQ(0, picture(true, a, &sa, &da));
    ASSERT_EQ(0, picture(false, b, &sb, &db));
    for (i = 0; i < sizeof b; i += 4) {
        lit += (b[i] | b[i + 1] | b[i + 2]) != 0;
    }
    for (i = 0; i < sizeof a; i++) {
        if (a[i] != b[i]) {
            first = first == sizeof a ? i : first;
            d++;
        }
    }
    if (d != 0) {
        fprintf(stderr, "%u bytes differ, the first at pixel %zu (%zu, %zu)\n", (unsigned)d, first / 4,
                first / 4 % W, first / 4 / W);
    }
    ASSERT_EQ(0u, d);
    ASSERT(lit > W * H / 8);
    ASSERT_EQ(sa.draws, sb.draws);
    ASSERT_EQ(sa.vertices, sb.vertices);
    // (primitives behind the eye culled, lines and triangles; a vertex program's coordinates' counts, vsh2_*_kcoords,
    // were here too: no programs since the xi trim)
    ASSERT(db.culled > 20u);
    ASSERT_EQ(da.culled, db.culled);
    da.make_us = db.make_us = 0; // (xi texfirst S0: the makes' time, a clock's, not the draws')
    ASSERT_EQ(0, memcmp(&da, &db, sizeof da)); // (every draw statistic)
    PASS();
}

// ---- the kept inputs (fetchcache.c), with a watch ----
enum { BASE = 0x10000u, ARENA = 0x80000u, VB0 = BASE + 0x1000u, VB1 = BASE + 0x40000u, STRIDE0 = 64, STRIDE1 = 8,
       VERTS = 600, MAXM = 120, DECLS = 6, STEPS = 1500 };

static uint8_t *g_mem;
static uint32_t g_stores, g_seed;
static float g_got[MAXM][D3D8_REGS][4];

static void *mem_ptr(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx;
    if (va < BASE || va - BASE > ARENA || bytes > ARENA - (va - BASE)) {
        return NULL;
    }
    return g_mem + (va - BASE);
}

static uint32_t mem_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return g_stores + 1u;
}

static bool mem_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes;
    return stamp != g_stores + 1u;
}

static uint32_t rnd(void) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return g_seed >> 8 ^ g_seed << 13;
}

// both streams' bytes anew (the words of stream 0's first 16 bytes finite floats)
static void fill(void) {
    uint32_t i, k;

    for (i = 0; i < VERTS; i++) {
        for (k = 0; k < STRIDE0 / 4u; k++) {
            uint32_t u = rnd();

            if (k < 4u) {
                float f = (float)(int32_t)(u >> 8 & 0xFFFFu) * (8.0f / 65536.0f) - 4.0f;

                memcpy(&u, &f, sizeof u);
            }
            wl_wr_le32(g_mem + (VB0 - BASE) + i * STRIDE0 + 4u * k, u);
        }
        wl_wr_le32(g_mem + (VB1 - BASE) + i * STRIDE1, rnd());
        wl_wr_le32(g_mem + (VB1 - BASE) + i * STRIDE1 + 4u, rnd());
    }
    g_stores++;
}

static uint64_t digest(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    size_t i;

    for (i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001B3ull;
    }
    return h;
}

// a run of STEPS draws through the cache, the same both ways: the declarations in turn in one place (some steps the same
// range again, some a declaration parsed anew with other elements), the frame moved and the buffers stored into now and
// then; *out the digest of every draw's answer and inputs, *st the statistics at the end
static int kept_run(bool old, uint64_t *out, WlD3d8DrawStats *st) {
    static const uint32_t types[] = {D3D8_VSDT_NORMPACKED3, D3D8_VSDT_PBYTE3, D3D8_VSDT_NORMSHORT2, D3D8_VSDT_SHORT1,
                                     D3D8_VSDT_D3DCOLOR,    D3D8_VSDT_SHORT4, D3D8_VSDT_PBYTE2,     D3D8_VSDT_FLOAT2};
    WlD3d8Config cfg;
    WlD3d8Device *dev;
    D3d8Decl decls[DECLS + 1], decl;
    uint32_t d, k, step, lo = 0, m = 8, live;
    uint64_t h = 0xCBF29CE484222325ull;

    wl_d3d8_set_draw4_old(old);
    g_mem = calloc(1, ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = mem_ptr;
    cfg.mem.watch = mem_watch;
    cfg.mem.written = mem_written;
    if (g_mem == NULL || wl_d3d8_create(&cfg, &dev) != WL_OK) {
        return -1;
    }
    wl_d3d8_set_fetchcache(dev, 32); // (room for a few entries' floats: the least recently drawn given up)
    wl_d3d8_set_stream_source(dev, 0, VB0, STRIDE0);
    wl_d3d8_set_stream_source(dev, 1, VB1, STRIDE1);
    g_seed = 4242u;
    fill();
    for (d = 0; d <= DECLS; d++) {
        uint32_t tokens[16], n = 0;

        // (v0 FLOAT3, then 2 + d % 4 elements of types turned by d, one of stream 1)
        tokens[n++] = 0x20000000u;
        tokens[n++] = 0x40000000u | (uint32_t)D3D8_VSDT_FLOAT3 << 16 | 0u;
        for (k = 0; k < 2u + d % 4u; k++) {
            tokens[n++] = 0x40000000u | types[(d * 3u + k) % 8u] << 16 | (k + 2u);
        }
        tokens[n++] = 0x20000001u;
        tokens[n++] = 0x40000000u | (uint32_t)D3D8_VSDT_PBYTE4 << 16 | 8u;
        tokens[n++] = 0xFFFFFFFFu;
        if (!d3d8_decl_parse(dev, tokens, n, &decls[d])) {
            return -1;
        }
    }
    for (step = 0; step < STEPS; step++) {
        const uint32_t r = rnd();
        bool ok;

        d = r % 5u == 0 ? DECLS : (step / 3u) % DECLS; // (now and then the declaration of other elements in place)
        memcpy(&decl, &decls[d], sizeof decl);
        if (r % 3u != 0) {
            lo = (r >> 8) % 6u * 8u; // (else the same range again)
            m = 8u + (r >> 16) % 3u * 20u;
        }
        live = (r >> 4) % 8u == 0 ? 0x15Du : 0x1FDu;
        memset(g_got, 0xA5, sizeof g_got);
        ok = d3d8_fetchcache_draw(dev, &decl, lo, m, live, g_got);
        h = digest(h, &ok, sizeof ok);
        if (ok) {
            h = digest(h, g_got, sizeof g_got[0] * m);
        }
        if (r % 17u == 0) {
            dev->frame++;
        }
        if (r % 499u == 0) {
            fill(); // (stored into: the entries changed, seen again)
        }
    }
    memset(st, 0, sizeof *st);
    wl_d3d8_draw_stats(dev, st);
    wl_d3d8_destroy(dev);
    wl_host_gx_direct_count_only(false);
    wl_gx_shutdown();
    free(g_mem);
    g_mem = NULL;
    wl_d3d8_set_draw4_old(false);
    *out = h;
    return 0;
}

// kept_run in a child process of this one, its results through a pipe: each way's run starts from the same heap. (The
// cache's 32 KB block is malloc'd and its pieces are aligned within it, so how many fit depends on the block's address
// mod 32, and run one after the other the second run's block lands where the first left room. xi trim, 2026-11-23:
// under ppc-be the second block came 16 bytes off the first's, a few entries more or less, the runs' counts apart; most
// likely the device's own block, 90 KB now where it was 181 KB, no longer mapped and given back whole by malloc.)
static int kept_run_apart(bool old, uint64_t *out, WlD3d8DrawStats *st) {
    struct {
        int rc;
        uint64_t h;
        WlD3d8DrawStats st;
    } r;
    int fd[2], status = 0;
    pid_t pid;
    size_t got = 0;

    fflush(NULL);
    if (pipe(fd) != 0 || (pid = fork()) < 0) {
        return -1;
    }
    if (pid == 0) {
        memset(&r, 0, sizeof r);
        r.rc = kept_run(old, &r.h, &r.st);
        close(fd[0]);
        _exit(write(fd[1], &r, sizeof r) == (ssize_t)sizeof r ? 0 : 1);
    }
    close(fd[1]);
    while (got < sizeof r) {
        ssize_t n = read(fd[0], (char *)&r + got, sizeof r - got);

        if (n <= 0) {
            break;
        }
        got += (size_t)n;
    }
    close(fd[0]);
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || got != sizeof r) {
        return -1;
    }
    *out = r.h;
    *st = r.st;
    return r.rc;
}

TEST the_kept_inputs_are_the_same_both_ways(void) {
    WlD3d8DrawStats a, b;
    uint64_t ha = 0, hb = 0;

    ASSERT_EQ(0, kept_run_apart(true, &ha, &a));
    ASSERT_EQ(0, kept_run_apart(false, &hb, &b));
    fprintf(stderr, "kept draws %u, seen %u, made %u, changed %u, evicted %u\n", (unsigned)b.fc_draws,
            (unsigned)b.fc_seen, (unsigned)b.fc_made, (unsigned)b.fc_changed, (unsigned)b.fc_evicted);
    ASSERT(b.fc_draws > STEPS / 8u); // (kept draws copied, the cache's lists and plans used)
    ASSERT(b.fc_changed > 0u);
    ASSERT(b.fc_evicted > 0u); // (the lists' order chose them)
    ASSERT_EQ(a.fc_draws, b.fc_draws);
    ASSERT_EQ(a.fc_seen, b.fc_seen);
    ASSERT_EQ(a.fc_made, b.fc_made);
    ASSERT_EQ(a.fc_changed, b.fc_changed);
    ASSERT_EQ(a.fc_evicted, b.fc_evicted);
    ASSERT_EQ(0, memcmp(&a, &b, sizeof a));
    ASSERT_EQ(ha, hb);
    PASS();
}

SUITE(draw4) {
    RUN_TEST(the_draws_are_drawn_and_counted_the_same_both_ways);
    RUN_TEST(the_kept_inputs_are_the_same_both_ways);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(draw4);
    GREATEST_MAIN_END();
}
