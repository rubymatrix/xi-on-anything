// SPDX-License-Identifier: MIT
// A benchmark of the device's draws as the test title makes them (d3d8_fetch_scene.h: indexed draws of a 256-vertex grid
// through a vertex program with a compressed declaration and through the fixed function, a pre-transformed strip):
// the vertices' fetch, their processing and GX's vertices, the host's GX counting what it is sent (no pictures).
// Count instructions with tools/qemu_icount.py on a ppc-be build (Release: as the Wii's), the cost of the scene's
// 6 draws by two counts of them (one clear and present in each run):
//
//     qemu_icount.py --per 20 --base "bench_d3d8_fetch 4" bench_d3d8_fetch 24
//     ... the same with "old" after the counts: the switch d3d8fetchold (the fetch and the structures of before),
//     with "drawold" the switch d3d8drawold (the indices and the integers' conversions of before), with "watch" a
//     write watch that sees no store (the vertex buffers' converted inputs kept: fetchcache.c), with "watchold" the
//     same watch and the switch d3d8fetchcacheold, with "watchdlistold" the same watch and the switch d3d8dlistold,
//     with "watchffarraysold" the same watch and the switch d3d8ffarraysold (the fixed function's draws fetched, not
//     drawn from the vertex buffers' arrays: ffarrays)
//
// Prints the draws, vertices and GX's vertices made as words, so two builds can show they did the same work.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"

// ("watch": the write watch of a scene nothing stores into)
static uint32_t still_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return 1u;
}

static bool still_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes, (void)stamp;
    return false;
}

int main(int argc, char **argv) {
    uint32_t frames = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 100u, f;
    bool old = argc > 2 && strcmp(argv[2], "old") == 0, draw_old = argc > 2 && strcmp(argv[2], "drawold") == 0;
    bool watch = argc > 2 && strncmp(argv[2], "watch", 5) == 0, watch_old = argc > 2 && strcmp(argv[2], "watchold") == 0;
    bool dlist_old = argc > 2 && strcmp(argv[2], "watchdlistold") == 0;
    WlD3d8Device *dev = NULL;
    WlD3d8Config cfg;
    WlD3d8DrawStats ds;
    WlD3d8Stats st;

    fs_arena = calloc(1, FS_ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    if (watch) {
        cfg.mem.watch = still_watch;
        cfg.mem.written = still_written;
    }
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &dev) != WL_OK || fs_setup(dev) != 0) {
        fprintf(stderr, "bench_d3d8_fetch: no device\n");
        return 2;
    }
    wl_d3d8_set_fetch_old(old);
    wl_d3d8_set_draw_old(draw_old);
    wl_d3d8_set_dlist_old(dlist_old); // (the switch d3d8dlistold)
    wl_d3d8_set_drawoh3_old(argc > 2 && strcmp(argv[2], "watchdrawoh3old") == 0); // (the switch d3d8drawoh3old)
    wl_d3d8_set_ffarrays_old(argc > 2 && strcmp(argv[2], "watchffarraysold") == 0); // (the switch d3d8ffarraysold)
    if (watch_old) {
        wl_d3d8_set_fetchcache(dev, 0); // (the switch d3d8fetchcacheold)
    }
    // (one frame: its clear and present, the host's picture read back, apart from the draws counted)
    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    for (f = 0; f < frames; f++) {
        fs_draws(dev);
    }
    wl_d3d8_present(dev);
    wl_d3d8_draw_stats(dev, &ds);
    wl_d3d8_stats(dev, &st);
    printf("scenes %u: fetched at once %u, vertex by vertex %u; GX vertices as words %u in %u draws, structures %u "
           "draws; unsupported %u; converted inputs kept %u draws (made %u); display lists called %u; fixed-function "
           "draws from the arrays %u\n",
           (unsigned)frames, (unsigned)ds.fetch_ranged, (unsigned)ds.fetch_each, (unsigned)ds.emit_vertices,
           (unsigned)ds.emit_words, (unsigned)ds.emit_structs, (unsigned)st.unsupported, (unsigned)ds.fc_draws,
           (unsigned)ds.fc_made, (unsigned)ds.dl_calls, (unsigned)ds.ffa_draws);
    fs_teardown(dev);
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(fs_arena);
    wl_d3d8_set_fetch_old(false);
    wl_d3d8_set_draw_old(false);
    wl_d3d8_set_ffarrays_old(false);
    return 0;
}
