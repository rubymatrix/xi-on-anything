// SPDX-License-Identifier: MIT
// A benchmark of the fixed function's draws (d3d8_fetch_scene.h's grid, 256 vertices a draw): the fetch of the
// registers a draw reads (fetchlive, light.c d3d8_ff_live) and GX's lights for a vertex's colour as the material
// (vcolit, light.c gx_lights). Count instructions with tools/qemu_icount.py on a ppc-be build (Release), a draw's cost
// by two counts of them:
//
//     qemu_icount.py --per 20 --base "bench_d3d8_ff 4 dyn" bench_d3d8_ff 24 dyn
//
// Modes: "dyn" the two-stream declaration's list and the FVF's strip (XYZ | NORMAL | DIFFUSE | TEX1), unlit, no write
// watch (every vertex fetched at every draw: a buffer the title rewrites); "lit" the FVF's strip lit by a point light
// (the processor's lights) under a watch that sees no store (the converted inputs kept, fetchcache.c, copied at each
// draw); "vcol" the FVF's strip lit by a directional light, the vertex's colour the material's diffuse and ambient
// (COLORVERTEX, D3DMCS_COLOR1), under the watch (a buffer drawn before: GX's lights and the arrays); "vcoldyn" the same
// with no watch (fetched at every draw, GX's lights); "sun" as "vcol", the light xi-on-anything's sun (1.2, 0.835, 0.424:
// past 1), the vertices' colours halved (within 1/2: B 1.39 times them within 1, GX's at half exact, lightheadroom);
// "sunbright" the colours to 1 (a triangle's on both sides of 1: the processor's, the arrays made once and given up);
// "rewrite" (dynarrays) a title's skinned characters: a two-stream declaration (v0 and the normal FLOAT3 in stream 0,
// D3DCOLOR and a FLOAT2 set in stream 1) drawn as an indexed list and the FVF's strip, under a watch that finds stream 0
// and the FVF's buffer written at every frame (their arrays given up), the indices not; "rewritelit" the same lit by a
// directional light with the material's colours (GX's lights); "rewritesun" the same lit by xi-on-anything's sun with the
// vertex's colour as the material (COLORVERTEX: its characters'), the colours of both draws halved (within 1/2: GX's
// lights at half, chosen for the colours' range from the guest's bytes). A third argument turns switches on: "fetchliveold"
// (every register the fixed function may read fetched), "vcolitold" (the processor's lights for the vertex's colour),
// "old" both, "lightheadroomold" (a light past 1 the processor's), "dynarraysold" (a buffer written at every frame
// fetched, made and sent at each vertex), "dyncacheold" (its arrays made a column at a time, as before dyncache).
//
// Prints the draws, the vertices made as words or structures and those drawn from the arrays, so two builds can show
// they did the same work.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d8_fetch_scene.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/platform.h"

// (the write watch of a scene nothing stores into)
static uint32_t still_watch(void *ctx, uint32_t va, uint32_t bytes) {
    (void)ctx, (void)va, (void)bytes;
    return 1u;
}

static bool still_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    (void)ctx, (void)va, (void)bytes, (void)stamp;
    return false;
}

// (rewrite: the two-stream draw's stream 0, v0 and the normal FLOAT3, 24 bytes a vertex)
enum { BENCH_VB_PN = FS_BASE + 0x40000u };

// (rewrite: stream 0 and the FVF's buffer written at every frame, as a title's skinned characters')
static bool rewrite_written(void *ctx, uint32_t va, uint32_t bytes, uint32_t stamp) {
    const uint32_t end = va + bytes;

    (void)ctx, (void)stamp;
    return (va < BENCH_VB_PN + 24u * FS_VERTS && end > BENCH_VB_PN) || (va < FS_VB_FVF + 36u * FS_VERTS && end > FS_VB_FVF);
}

static void rewrite_fill(void) {
    int x, y;

    for (y = 0; y < FS_GRID; y++) {
        for (x = 0; x < FS_GRID; x++) {
            const uint32_t v = (uint32_t)(y * FS_GRID + x), va = BENCH_VB_PN + v * 24u;
            uint32_t argb, packed;
            int16_t st[2];
            float p[3];

            fs_grid(x, y, p, &argb, &packed, st);
            fs_putf(va, p[0]);
            fs_putf(va + 4u, p[1]);
            fs_putf(va + 8u, p[2]);
            fs_putf(va + 12u, 0.0f);
            fs_putf(va + 16u, 0.6f);
            fs_putf(va + 20u, -0.8f);
        }
    }
}

// the FVF's strip lit: by a point light (the processor's) or a directional one, the material's colours the vertex's
static void lit_setup(WlD3d8Device *dev, bool point, bool vcol, bool sun) {
    WlD3d8Material mat;
    WlD3d8Light l;

    memset(&mat, 0, sizeof mat);
    mat.diffuse[0] = mat.diffuse[1] = mat.diffuse[2] = mat.diffuse[3] = 1.0f;
    mat.ambient[0] = mat.ambient[1] = mat.ambient[2] = 0.3f;
    wl_d3d8_set_material(dev, &mat);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_LIGHTING, 1);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENT, 0xFF303030u);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_COLORVERTEX, vcol ? 1u : 0u);
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_DIFFUSEMATERIALSOURCE, 1);   // COLOR1
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_AMBIENTMATERIALSOURCE, 1);   // COLOR1
    wl_d3d8_set_render_state(dev, WL_D3D8_RS_EMISSIVEMATERIALSOURCE, 0); // MATERIAL (zero)
    memset(&l, 0, sizeof l);
    l.type = point ? 1u : 3u;
    l.diffuse[0] = sun ? 1.2f : 0.7f;
    l.diffuse[1] = sun ? 0.835f : 0.7f;
    l.diffuse[2] = sun ? 0.424f : 0.7f;
    l.direction[2] = 1.0f;
    l.position[2] = -2.0f;
    l.range = 1000.0f;
    l.attenuation0 = 1.0f;
    wl_d3d8_set_light(dev, 0, &l);
    wl_d3d8_light_enable(dev, 0, 1);
}

// (sun: the FVF's colours halved, as a title's whose white is 0x80)
static void colours_halved(void) {
    int x, y;

    for (y = 0; y < FS_GRID; y++) {
        for (x = 0; x < FS_GRID; x++) {
            const uint32_t v = (uint32_t)(y * FS_GRID + x);
            uint32_t argb, packed;
            int16_t st[2];
            float p[3];

            fs_grid(x, y, p, &argb, &packed, st);
            fs_put32(FS_VB_FVF + v * 36u + 24u, 0xFF000000u | ((argb ^ 0x00FFFFFFu) >> 1 & 0x007F7F7Fu));
            fs_put32(FS_VB_CT + v * 12u, 0xFF000000u | ((argb ^ 0x00FFFFFFu) >> 1 & 0x007F7F7Fu)); // (rewritesun)
        }
    }
}

int main(int argc, char **argv) {
    const uint32_t frames = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 0) : 100u;
    const char *mode = argc > 2 ? argv[2] : "dyn", *sw = argc > 3 ? argv[3] : "";
    const bool dyn = strcmp(mode, "dyn") == 0, lit = strcmp(mode, "lit") == 0, sun = strncmp(mode, "sun", 3) == 0;
    const bool halved = strcmp(mode, "sun") == 0, rewrite = strncmp(mode, "rewrite", 7) == 0;
    const bool rewritesun = strcmp(mode, "rewritesun") == 0, rewritelit = strcmp(mode, "rewritelit") == 0 || rewritesun;
    const bool vcol = strcmp(mode, "vcol") == 0 || strcmp(mode, "vcoldyn") == 0 || sun || rewritesun;
    const bool watch = lit || strcmp(mode, "vcol") == 0 || sun;
    // v0 and the normal FLOAT3 from stream 0; v3 D3DCOLOR and v9 FLOAT2 from stream 1
    static const uint32_t decl_pn[] = {0x20000000u, 0x40320000u | 0, 0x40320000u | 2, 0x20000001u, 0x40400000u | 3,
                                       0x40220000u | 9, 0xFFFFFFFFu};
    WlD3d8VertexShader *vs_pn = NULL;
    WlD3d8Device *dev = NULL;
    WlD3d8Config cfg;
    WlD3d8DrawStats ds;
    WlD3d8Stats st;
    uint32_t f;

    if (!dyn && !lit && !vcol && !rewrite) {
        fprintf(stderr, "bench_d3d8_ff: mode dyn, lit, vcol, vcoldyn, sun, sunbright, rewrite, rewritelit or rewritesun\n");
        return 2;
    }
    fs_arena = calloc(1, FS_ARENA);
    wl_gx_init();
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(true);
    memset(&cfg, 0, sizeof cfg);
    cfg.mem.ptr = fs_arena_ptr;
    if (watch || rewrite) {
        cfg.mem.watch = still_watch;
        cfg.mem.written = rewrite ? rewrite_written : still_written;
    }
    wl_d3d8_set_fetchlive_old(strcmp(sw, "fetchliveold") == 0 || strcmp(sw, "old") == 0);
    wl_d3d8_set_vcolit_old(strcmp(sw, "vcolitold") == 0 || strcmp(sw, "old") == 0);
    wl_d3d8_set_lightheadroom_old(strcmp(sw, "lightheadroomold") == 0);
    wl_d3d8_set_dynarrays_old(strcmp(sw, "dynarraysold") == 0);
    wl_d3d8_set_dyncache_old(strcmp(sw, "dyncacheold") == 0);
    if (fs_arena == NULL || wl_d3d8_create(&cfg, &dev) != WL_OK || fs_setup(dev) != 0) {
        fprintf(stderr, "bench_d3d8_ff: no device\n");
        return 2;
    }
    wl_d3d8_set_vbcache(dev, 256u);
    if (halved || rewritesun) {
        colours_halved();
    }
    if (rewrite) {
        wl_d3d8_keep_frames(dev, false); // (each frame presented: not read back, as the console's)
        rewrite_fill();
        if (wl_d3d8_create_vertex_shader(dev, decl_pn, 7, NULL, 0, &vs_pn) != WL_OK) {
            fprintf(stderr, "bench_d3d8_ff: no declaration\n");
            return 2;
        }
    }
    if (!dyn && (!rewrite || rewritelit)) {
        lit_setup(dev, lit, vcol, sun || rewritesun);
    }
    wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
    for (f = 0; f < frames; f++) {
        if (dyn) {
            wl_d3d8_set_vertex_shader(dev, fs_vs_ff);
            wl_d3d8_set_stream_source(dev, 0, FS_VB_POS, 12);
            wl_d3d8_set_stream_source(dev, 1, FS_VB_CT, 12);
            wl_d3d8_draw_indexed_vertices(dev, 5, FS_LIST, FS_IB_LIST);
            wl_d3d8_set_vertex_shader(dev, NULL);
        } else if (rewrite) {
            wl_d3d8_set_vertex_shader(dev, vs_pn);
            wl_d3d8_set_stream_source(dev, 0, BENCH_VB_PN, 24);
            wl_d3d8_set_stream_source(dev, 1, FS_VB_CT, 12);
            wl_d3d8_draw_indexed_vertices(dev, 5, FS_LIST, FS_IB_LIST);
            wl_d3d8_set_vertex_shader(dev, NULL);
        }
        wl_d3d8_set_fvf(dev, 0x002 | 0x010 | 0x040 | 0x100);
        wl_d3d8_set_stream_source(dev, 0, FS_VB_FVF, 36);
        wl_d3d8_draw_indexed_vertices(dev, 6, fs_strip_count, FS_IB_STRIP);
        if (rewrite) {
            wl_d3d8_present(dev); // (a title's frame: its buffers' watch asked again at the next)
            wl_d3d8_clear(dev, 0, NULL, 0xF1u, 0xFF000000u, 1.0f, 0);
        }
    }
    wl_d3d8_draw_stats(dev, &ds);
    wl_d3d8_stats(dev, &st); // (the unsupported: since the last present)
    wl_d3d8_present(dev);
    printf("frames %u (%s%s%s): vertices as words %u in %u draws, structures %u draws; from the arrays %u draws (%u "
           "vertices); refused %u (lit %u); at half %u, not for the colours %u; written at every frame %u draws (%u "
           "vertices, in one pass %u), refused %u, no room %u; unsupported %u\n",
           (unsigned)frames, mode, sw[0] != 0 ? ", " : "", sw, (unsigned)ds.emit_vertices,
           (unsigned)ds.emit_words, (unsigned)ds.emit_structs, (unsigned)ds.ffa_draws, (unsigned)ds.ffa_vertices,
           (unsigned)ds.ffa_refused, (unsigned)ds.ffa_refused_lit, (unsigned)ds.lh_draws, (unsigned)ds.lh_bright,
           (unsigned)ds.dyn_draws, (unsigned)ds.dyn_vertices, (unsigned)ds.dyn_rows, (unsigned)ds.dyn_refused,
           (unsigned)ds.dyn_nomem, (unsigned)st.unsupported);
    fs_teardown(dev);
    wl_d3d8_delete_vertex_shader(dev, vs_pn);
    wl_d3d8_destroy(dev);
    wl_gx_shutdown();
    free(fs_arena);
    wl_d3d8_set_fetchlive_old(false);
    wl_d3d8_set_vcolit_old(false);
    wl_d3d8_set_lightheadroom_old(false);
    wl_d3d8_set_dynarrays_old(false);
    wl_d3d8_set_dyncache_old(false);
    return 0;
}
