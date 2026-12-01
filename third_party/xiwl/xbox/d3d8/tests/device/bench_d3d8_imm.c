// SPDX-License-Identifier: MIT
// A benchmark of immediate mode as the test title draws its text, HUD and effects (d3d8_imm_scene.h: triangle fans of 4
// vertices through a vertex program, w 1, the same texture and states set again before each): the device's cost of
// a draw, from Begin to End, the host's GX counting what it is sent (no pictures). Count instructions with
// tools/qemu_icount.py on a ppc-be build (Release: as the Wii's), a draw's cost by two counts of them (one clear and
// present in each run):
//
//     qemu_icount.py --per 1000 --base "bench_d3d8_imm 100" bench_d3d8_imm 1100
//     ... the same with "old" after the counts: the switch d3d8batchold (each draw drawn at its End)
//
// Prints the draws, the merged draws and GX's vertices, so two builds can show they did the same work.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_imm_scene.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"

int main(int argc, char **argv) {
    uint32_t draws = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 1000u;
    bool old = argc > 2 && strcmp(argv[2], "old") == 0;
    WlD3d8Device *dev = NULL;
    WlD3d8Config cfg;
    WlD3d8DrawStats ds;
    WlD3d8Stats st;

    is_arena = calloc(1, IS_ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = is_arena_ptr;
    if (is_arena == NULL || wl_d3d8_create(&cfg, &dev) != WL_OK || is_setup(dev) != 0) {
        fprintf(stderr, "bench_d3d8_imm: no device\n");
        return 2;
    }
    wl_d3d8_set_batch_old(old);
    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    is_string(dev, draws, 4.0f, 8.0f, 0xFFE0C080u);
    wl_d3d8_batch_flush(dev);
    wl_d3d8_stats(dev, &st); // (the frame's, before its present)
    wl_d3d8_present(dev);
    wl_d3d8_draw_stats(dev, &ds);
    printf("draws %u (vertices %u): merged into others %u in %u merged draws, split %u; GX vertices as words %u; "
           "unsupported %u\n",
           (unsigned)st.draws, (unsigned)st.vertices, (unsigned)ds.batch_merged, (unsigned)ds.batch_draws,
           (unsigned)ds.batch_split, (unsigned)ds.emit_vertices, (unsigned)st.unsupported);
    wl_d3d8_set_batch_old(false);
    is_teardown(dev);
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(is_arena);
    return 0;
}
