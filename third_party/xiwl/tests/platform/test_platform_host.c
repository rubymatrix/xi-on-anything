// SPDX-License-Identifier: MIT
// The host stubs of platform.h (system events, log ring, input, video, GX recording, audio
// output) and the hardware-free GX helpers (texture sizes, filter resolution).
#include <stdint.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/gx_shadow.h"
#include "wl/platform/host/audio_host.h"
#include "wl/platform/host/gx_direct_host.h"
#include "wl/platform/host/gx_fifo_check_host.h"
#include "wl/platform/host/gx_host.h"
#include "wl/platform/host/input_host.h"
#include "wl/platform/host/system_host.h"
#include "wl/platform/platform.h"

TEST system_events_latch_and_clear(void) {
    wl_platform_system_init();
    ASSERT_EQ(0u, wl_platform_system_events());
    wl_host_system_raise(WL_SYS_RESET);
    wl_host_system_raise(WL_SYS_POWER);
    ASSERT_EQ((uint32_t)(WL_SYS_RESET | WL_SYS_POWER), wl_platform_system_events());
    ASSERT_EQ(0u, wl_platform_system_events());
    uint64_t t0 = wl_platform_time_us();
    wl_platform_thread_sleep_ms(2);
    ASSERT(wl_platform_time_us() >= t0 + 1000u);
    PASS();
}

TEST log_ring_keeps_the_last_lines(void) {
    wl_platform_log_init(NULL);
    wl_log_set_level(WL_LOG_LEVEL_DEBUG);
    for (int i = 0; i < 40; i++) {
        WL_LOG_D("test", "line %d", i);
    }
    const char *lines[4];
    ASSERT_EQ(4u, wl_platform_log_tail(lines, 4));
    ASSERT_STR_EQ("[D][test] line 39", lines[3]);
    ASSERT_STR_EQ("[D][test] line 36", lines[0]);
    wl_platform_log_flush();
    wl_log_set_sink(NULL, NULL);
    PASS();
}

TEST input_returns_the_preloaded_state(void) {
    WlRawInput in;
    wl_platform_input_poll(&in);
    ASSERT(!in.remotes[0].connected && !in.pads[0].connected && !in.keyboard.connected);
    WlRawInput want;
    memset(&want, 0, sizeof want);
    want.remotes[1].connected = true;
    want.remotes[1].buttons = WL_WM_A | WL_NC_Z;
    want.remotes[1].extension = WL_EXT_NUNCHUK;
    want.pads[0].connected = true;
    want.pads[0].buttons = WL_PAD_START;
    wl_host_input_set(&want);
    wl_platform_input_poll(&in);
    ASSERT(in.remotes[1].connected);
    ASSERT_EQ(WL_WM_A | WL_NC_Z, in.remotes[1].buttons);
    ASSERT_EQ(WL_PAD_START, in.pads[0].buttons);
    wl_platform_rumble(2, true);
    wl_platform_pad_rumble(3, true);
    ASSERT(wl_host_remote_rumble(2) && !wl_host_remote_rumble(1));
    ASSERT(wl_host_pad_rumble(3));
    wl_platform_rumble(9, true); // out of range: ignored
    ASSERT_EQ(WL_SOUND_STEREO, wl_platform_sound_mode());
    wl_host_sound_mode(WL_SOUND_MONO);
    ASSERT_EQ(WL_SOUND_MONO, wl_platform_sound_mode());
    wl_host_sound_mode(WL_SOUND_STEREO);
    wl_platform_input_shutdown();
    PASS();
}

TEST tex_bytes_follow_the_tile_sizes(void) {
    ASSERT_EQ((size_t)32, wl_gx_tex_bytes(WL_GX_TEX_I4, 8, 8));     // one 8x8 tile of 4 bpp
    ASSERT_EQ((size_t)64, wl_gx_tex_bytes(WL_GX_TEX_I4, 9, 8));     // rounds up to two tiles
    ASSERT_EQ((size_t)32, wl_gx_tex_bytes(WL_GX_TEX_I8, 8, 4));
    ASSERT_EQ((size_t)64, wl_gx_tex_bytes(WL_GX_TEX_RGBA8, 4, 4));  // RGBA8 tiles are 64 bytes
    ASSERT_EQ((size_t)(64 * 64 * 2), wl_gx_tex_bytes(WL_GX_TEX_RGB5A3, 64, 64));
    ASSERT_EQ((size_t)(64 * 64 / 2), wl_gx_tex_bytes(WL_GX_TEX_CMPR, 64, 64));
    ASSERT_EQ((size_t)0, wl_gx_tex_bytes(WL_GX_TEX_FORMAT_COUNT, 8, 8));
    // 16x16 RGB565 with 5 levels: 512 + 128 + 32 + 32 (2x2 rounds up to a 4x4 tile) + 32
    ASSERT_EQ((size_t)736, wl_gx_tex_bytes_mips(WL_GX_TEX_RGB565, 16, 16, 5));
    ASSERT_EQ(wl_gx_tex_bytes(WL_GX_TEX_I8, 32, 32), wl_gx_tex_bytes_mips(WL_GX_TEX_I8, 32, 32, 0));
    PASS();
}

TEST filter_override_resolution(void) {
    uint8_t mn, mg;
    WlGxSampler s;
    memset(&s, 0, sizeof s);
    s.min_filter = WL_GX_FILTER_LINEAR_MIP_LINEAR;
    s.mag_filter = WL_GX_FILTER_LINEAR;
    wl_gx_resolve_filters(&s, 4, WL_GX_FILTER_OVERRIDE_NONE, &mn, &mg);
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_LINEAR, mn);
    wl_gx_resolve_filters(&s, 1, WL_GX_FILTER_OVERRIDE_NONE, &mn, &mg); // no mips: mip filter dropped
    ASSERT_EQ(WL_GX_FILTER_LINEAR, mn);
    wl_gx_resolve_filters(&s, 4, WL_GX_FILTER_OVERRIDE_NEAREST, &mn, &mg);
    ASSERT_EQ(WL_GX_FILTER_NEAREST_MIP_LINEAR, mn); // keeps the mip blend
    ASSERT_EQ(WL_GX_FILTER_NEAREST, mg);
    s.pinned = true;
    wl_gx_resolve_filters(&s, 4, WL_GX_FILTER_OVERRIDE_NEAREST, &mn, &mg);
    ASSERT_EQ(WL_GX_FILTER_LINEAR_MIP_LINEAR, mn); // pinned samplers ignore the override
    ASSERT_EQ(WL_GX_FILTER_LINEAR, mg);
    PASS();
}

TEST gx_stub_records_frames_and_draws(void) {
    WlVideoInfo vi;
    ASSERT_EQ(WL_OK, wl_platform_video_init());
    wl_platform_video_info(&vi);
    ASSERT_EQ(640, vi.fb_width);
    ASSERT_EQ(WL_OK, wl_gx_init());
    WlHostGxDraw rec[4];
    wl_host_gx_record(rec, 4);
    wl_gx_begin_frame(0x102030FFu);
    wl_gx_set_recipe(WL_GX_RECIPE_KONST);
    wl_gx_set_konst(0x11223344u);
    const WlGxVertex quad[4] = {{10, 20, 0, 0xFFFFFFFFu, 0, 0},
                                {30, 20, 0, 0xFFFFFFFFu, 1, 0},
                                {30, 60, 0, 0xFFFFFFFFu, 1, 1},
                                {10, 60, 0, 0xFFFFFFFFu, 0, 1}};
    wl_gx_draw(WL_GX_QUADS, quad, 4);
    wl_gx_end_frame();
    ASSERT_EQ(1u, wl_host_gx_recorded());
    ASSERT_EQ(WL_GX_RECIPE_KONST, rec[0].recipe);
    ASSERT_EQ(0x11223344u, rec[0].konst);
    ASSERT(rec[0].x0 == 10.0f && rec[0].y1 == 60.0f);
    WlGxStats st;
    wl_gx_stats(&st);
    ASSERT_EQ(1u, st.frames);
    ASSERT_EQ(1u, st.draw_calls);
    ASSERT_EQ(4u, st.vertices);
    ASSERT_EQ(0u, st.validation_errors);
    ASSERT_EQ(0x102030FFu, wl_host_gx_state()->clear_rgba);
    wl_host_gx_record(NULL, 0);
    wl_gx_shutdown();
    PASS();
}

static uint32_t g_fill_calls;

static void fill_ramp(void *user, int16_t *stereo, uint32_t frames) {
    uint32_t *next = user;
    for (uint32_t i = 0; i < frames; i++) {
        stereo[2 * i] = (int16_t)(*next & 0x7FFF);
        stereo[2 * i + 1] = (int16_t)-(int16_t)(*next & 0x7FFF);
        (*next)++;
    }
    g_fill_calls++;
}

// the direct layer's flush for a renderer's own vertex formats, as the host records it: sized by the
// descriptor a test gives and the formats set, sent once after wl_gx_direct_flush_after
TEST gx_direct_stub_flushes_a_renderers_own_format(void) {
    static const WlGxVtxDesc desc[] = {{WL_GX_VA_PNMTXIDX, WL_GX_IN_DIRECT},
                                       {WL_GX_VA_POS, WL_GX_IN_INDEX16},
                                       {WL_GX_VA_CLR0, WL_GX_IN_DIRECT},
                                       {WL_GX_VA_END, 0}};

    wl_host_gx_direct_reset();
    wl_gx_direct_set_xf_flush(true);
    wl_host_gx_direct_descriptor(desc, 4);
    ASSERT_EQ(0, wl_gx_direct_vertex_bytes(6));
    wl_gx_direct_vertex_format(6, WL_GX_VA_CLR0, 1, 5 /* GX_RGBA8 */, 0);
    ASSERT_EQ(7, wl_gx_direct_vertex_bytes(6));
    ASSERT(wl_gx_direct_vertex_shape_ok());
    wl_gx_direct_flush_after();
    wl_gx_direct_begin_format(0x90, 6, 3);
    ASSERT_EQ(1, wl_gx_direct_flushes());
    ASSERT_EQ(56, wl_host_gx_direct()->flush_bytes);
    ASSERT_EQ(1, wl_host_gx_direct()->format_begins);
    ASSERT_EQ(0x90, wl_host_gx_direct()->format_primitive);
    ASSERT_EQ(3, wl_host_gx_direct()->format_count);
    wl_gx_direct_begin_format(0x90, 6, 3);
    ASSERT_EQ(1, wl_gx_direct_flushes());
    wl_host_gx_direct_reset();
    PASS();
}

// the transform unit's flush in its safe mode (gx_direct.h): before every primitive that follows raster state
// (here a blend, then a depth mode), not before one that follows none; off, only after wl_gx_direct_begin
TEST gx_direct_stub_flushes_after_raster_state_in_safe_mode(void) {
    static const WlGxDirectVertex v[3];
    WlGxDirectLayout layout;
    uint32_t before;

    memset(&layout, 0, sizeof layout);
    for (int safe = 0; safe < 2; safe++) {
        wl_host_gx_direct_reset();
        wl_gx_direct_set_xf_flush(true);
        wl_gx_direct_set_xf_flush_safe(safe != 0);
        wl_gx_direct_begin();
        wl_gx_direct_layout(&layout);
        wl_gx_direct_draw(WL_GX_DIRECT_TRIANGLES, v, 3); // (the flush after the begin)
        before = wl_gx_direct_flushes();
        wl_gx_direct_draw(WL_GX_DIRECT_TRIANGLES, v, 3);
        ASSERT_EQ(before, wl_gx_direct_flushes());
        wl_gx_direct_blend(WL_GX_BM_BLEND, WL_GX_BL_SRCALPHA, WL_GX_BL_INVSRCALPHA);
        wl_gx_direct_draw(WL_GX_DIRECT_TRIANGLES, v, 3);
        ASSERT_EQ(before + (uint32_t)safe, wl_gx_direct_flushes());
        wl_gx_direct_draw(WL_GX_DIRECT_TRIANGLES, v, 3);
        ASSERT_EQ(before + (uint32_t)safe, wl_gx_direct_flushes());
        wl_gx_direct_zmode(true, WL_GX_LEQUAL, false);
        wl_gx_direct_draw(WL_GX_DIRECT_TRIANGLES, v, 3);
        ASSERT_EQ(before + 2u * (uint32_t)safe, wl_gx_direct_flushes());
    }
    wl_gx_direct_set_xf_flush_safe(false);
    wl_host_gx_direct_reset();
    PASS();
}

// two projected coordinates through the FIFO's words, as the host records them: (s, t, q) for each
// after the position (nine words, the third zero), then the colour and the plain coordinate
TEST gx_direct_stub_takes_projected_coordinates_after_the_position(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    const float f[15] = {1, 2, 3, 0.5f, 0.25f, 2, 4, 8, 16, 0, 0, 0, 0, 7, 9};
    uint32_t words[15];

    memcpy(words, f, sizeof words);
    words[12] = 0x11223344u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.texcoords = 1u << 1;
    layout.texcoords_projected = (1u << 0) | (1u << 2);
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words, 15);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(1u, d->count);
    ASSERT_EQ(5u, d->layout.texcoords_projected);
    ASSERT(d->vertices[0].position[2] == 3.0f);
    ASSERT(d->vertices[0].texcoord[0][0] == 0.5f && d->vertices[0].texcoord[0][1] == 0.25f);
    ASSERT(d->vertices[0].texcoord_q[0] == 2.0f);
    ASSERT(d->vertices[0].texcoord[2][0] == 4.0f && d->vertices[0].texcoord[2][1] == 8.0f);
    ASSERT(d->vertices[0].texcoord_q[2] == 16.0f);
    ASSERT_EQ(0x11, d->vertices[0].color[0][0]);
    ASSERT_EQ(0x44, d->vertices[0].color[0][3]);
    ASSERT(d->vertices[0].texcoord[1][0] == 7.0f && d->vertices[0].texcoord[1][1] == 9.0f);
    wl_host_gx_direct_reset();
    PASS();
}

// a matrix_index layout's vertex (the matrix palette): its first word the index (one byte on the wire), then the
// position and colour; the palette's matrices kept, each loaded where it differs
TEST gx_direct_stub_takes_a_matrix_index_first(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    const float m[3][3][4] = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}},
                              {{2, 0, 0, 1}, {0, 2, 0, 0}, {0, 0, 2, 0}},
                              {{1, 0, 0, 5}, {0, 1, 0, 6}, {0, 0, 1, 7}}};
    const float f[3] = {1, 2, 3};
    uint32_t words[2][5];

    words[0][0] = 6u; // (matrix 2: GX_PNMTX0 + 6)
    words[1][0] = 3u;
    memcpy(&words[0][1], f, sizeof f);
    memcpy(&words[1][1], f, sizeof f);
    words[0][4] = words[1][4] = 0x11223344u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.matrix_index = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_position_matrices(m, 3);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertex_words(words[0], 5);
    wl_gx_direct_vertex_words(words[1], 5);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(2u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches); // (17 bytes a vertex: the index, three floats, the colour)
    ASSERT_EQ(6u, d->vertices[0].matrix);
    ASSERT_EQ(3u, d->vertices[1].matrix);
    ASSERT(d->vertices[0].position[2] == 3.0f);
    ASSERT_EQ(0x44, d->vertices[1].color[0][3]);
    ASSERT_EQ(6u, d->palette_set); // (matrices 1 and 2; 0 the position matrix)
    ASSERT(d->position_matrix_set && d->position_matrix[0][0] == 1.0f);
    ASSERT(d->palette[1][0][3] == 1.0f && d->palette[2][2][3] == 7.0f);
    wl_host_gx_direct_reset();
    PASS();
}

// a lit matrix_index layout (skinlight): each vertex lit through its matrix's normal matrix (matrix 0's the
// lighting's), its normal sent after the position, its colour's alpha the vertex's; the normal matrices each loaded
// where they differ
TEST gx_direct_stub_lights_through_the_palette_normals(void) {
    WlGxDirectLayout layout;
    WlGxDirectLighting l;
    const WlHostGxDirect *d;
    const float m[2][3][4] = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}, {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    // (matrix 1's normal matrix a quarter turn about z: (1, 0, 0) to (0, 1, 0), and twice as long, which the
    // lighting's unit length undoes; matrix 0's the lighting's, then that turn: a piece's of a draw sent in pieces)
    const float nm[2][3][3] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {{0, -2, 0}, {2, 0, 0}, {0, 0, 2}}};
    const float turn[1][3][3] = {{{0, -1, 0}, {1, 0, 0}, {0, 0, 1}}};
    const float f[6] = {1, 2, 3, 1, 0, 0};
    uint32_t words[2][8];
    uint64_t before[WL_GX_FIFO_KINDS], after[WL_GX_FIFO_KINDS];

    words[0][0] = 0u; // (matrix 0: the lighting's normal matrix, the identity)
    words[1][0] = 3u; // (matrix 1)
    memcpy(&words[0][1], f, sizeof f);
    memcpy(&words[1][1], f, sizeof f);
    words[0][7] = words[1][7] = 0x11223344u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.matrix_index = 1;
    memset(&l, 0, sizeof l);
    l.normal_matrix[0][0] = l.normal_matrix[1][1] = l.normal_matrix[2][2] = 1.0f;
    l.direction[0][1] = 1.0f; // (toward +y)
    l.color[0][0] = l.color[0][1] = l.color[0][2] = 200;
    l.ambient[0][0] = l.ambient[0][1] = l.ambient[0][2] = 10;
    l.clamped = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_position_matrices(m, 2);
    wl_gx_direct_lighting(&l);
    wl_gx_shadow_fifo_counts(before);
    wl_gx_direct_normal_matrices(nm, 2);
    wl_gx_direct_normal_matrices(nm, 2); // (held: not loaded again)
    wl_gx_shadow_fifo_counts(after);
    ASSERT_EQ((uint64_t)WL_GX_FIFO_NORMAL_BYTES, after[WL_GX_FIFO_MATRIX] - before[WL_GX_FIFO_MATRIX]);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertex_words(words[0], 8);
    wl_gx_direct_vertex_words(words[1], 8);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(2u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches); // (29 bytes a vertex: the index, the position, the normal, the colour)
    ASSERT_EQ(2u, d->normals_set);
    ASSERT_EQ(9, d->vertices[0].color[0][0]); // ((1, 0, 0) across the light: the ambient, 10 times the white material)
    ASSERT_EQ(210, d->vertices[1].color[0][0]); // ((0, 1, 0) toward it: the ambient and the light)
    ASSERT_EQ(0x44, d->vertices[1].color[0][3]); // (the alpha channel unlit: the vertex's)
    // (matrix 0's loaded where it differs from the lighting's, and the lighting's from then on)
    wl_gx_shadow_fifo_counts(before);
    wl_gx_direct_normal_matrices(turn, 1);
    wl_gx_direct_normal_matrices(turn, 1);
    wl_gx_shadow_fifo_counts(after);
    ASSERT_EQ((uint64_t)WL_GX_FIFO_NORMAL_BYTES, after[WL_GX_FIFO_MATRIX] - before[WL_GX_FIFO_MATRIX]);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words[0], 8);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(1u, d->count);
    ASSERT_EQ(210, d->vertices[0].color[0][0]); // ((1, 0, 0) turned toward the light by matrix 0's)
    wl_host_gx_direct_reset();
    PASS();
}

// vcolit: a lit channel whose material is the vertex's colour (lit_vertex: GX_SRC_VTX), its light's sum times the
// vertex's component as (m (i + (i >> 7))) >> 8, its alpha channel unlit (the vertex's); lights 1 and 2 shared by
// COLOR0 (shared[0]) added to its own
TEST gx_direct_stub_lights_a_vertex_material_with_shared_lights(void) {
    WlGxDirectLayout layout;
    WlGxDirectLighting l;
    const WlHostGxDirect *d;
    const float f[3][6] = {{0, 0, 0, 0, 1, 0}, {0, 0, 0, 1, 0, 0}, {0, 0, 0, 0, 0.6f, 0.8f}};
    uint32_t words[3][7], i;

    for (i = 0; i < 3; i++) {
        memcpy(words[i], f[i], sizeof f[i]);
        words[i][6] = 0x80402011u;
    }
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.lit_vertex = 1;
    memset(&l, 0, sizeof l);
    l.normal_matrix[0][0] = l.normal_matrix[1][1] = l.normal_matrix[2][2] = 1.0f;
    l.direction[0][1] = 1.0f; // (COLOR0's own: toward +y, 200)
    l.color[0][0] = l.color[0][1] = l.color[0][2] = 200;
    l.direction[1][0] = 1.0f; // (shared: +x, 40; +z, 30)
    l.color[1][0] = l.color[1][1] = l.color[1][2] = 40;
    l.direction[2][2] = 1.0f;
    l.color[2][0] = l.color[2][1] = l.color[2][2] = 30;
    l.shared[0] = 6u;
    l.ambient[0][0] = l.ambient[0][1] = l.ambient[0][2] = 10;
    l.clamped = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_lighting(&l);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 3);
    for (i = 0; i < 3; i++) {
        wl_gx_direct_vertex_words(words[i], 7);
    }
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(3u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches); // (28 bytes a vertex: the position, the normal, the colour sent)
    // (toward +y: 10 + 200 = 210, the vertex's 0x80, 0x40, 0x20 times it)
    ASSERT_EQ(105, d->vertices[0].color[0][0]);
    ASSERT_EQ(52, d->vertices[0].color[0][1]);
    ASSERT_EQ(26, d->vertices[0].color[0][2]);
    ASSERT_EQ(0x11, d->vertices[0].color[0][3]); // (the alpha channel unlit: the vertex's)
    // (toward +x: the shared light 1's 40, 50 in all)
    ASSERT_EQ(25, d->vertices[1].color[0][0]);
    ASSERT_EQ(12, d->vertices[1].color[0][1]);
    // ((0, 0.6, 0.8): 10 + 120 + light 2's 24)
    ASSERT_EQ(77, d->vertices[2].color[0][0]);
    // (shared[0] 0: light 2 not COLOR0's)
    l.shared[0] = 0;
    wl_gx_direct_lighting(&l);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words[2], 7);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(65, d->vertices[0].color[0][0]); // (10 + 120 = 130: 0x80 times it)
    wl_host_gx_direct_reset();
    PASS();
}

// a lit layout's normal, then a sphere map's direction (a projected coordinate's three numbers), as the
// normal, binormal and tangent (nine words, the third zero), then the colour
TEST gx_direct_stub_takes_a_normal_beside_a_sphere_map(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    const float f[13] = {1, 2, 3, 0, 0, 1, 0.6f, 0.8f, 0, 0, 0, 0, 0};
    uint32_t words[13];

    memcpy(words, f, sizeof words);
    words[12] = 0x11223344u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.texcoords_projected = 1u << 3;
    layout.texcoords_sphere = 1u << 3;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertex_words(words, 13);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(1u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches);
    ASSERT(d->vertices[0].normal[2] == 1.0f);
    ASSERT(d->vertices[0].texcoord[3][0] == 0.6f && d->vertices[0].texcoord[3][1] == 0.8f);
    ASSERT(d->vertices[0].texcoord_q[3] == 0.0f);
    ASSERT_EQ(0x44, d->vertices[0].color[0][3]);
    wl_host_gx_direct_reset();
    PASS();
}

// the same vertex made once and read back by index from arrays of the processor's words (a renderer's
// made vertices: wl_gx_direct_array_words), the normal, binormal and tangent at one index
TEST gx_direct_stub_reads_word_arrays_by_index(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    const float f[13] = {1, 2, 3, 0, 0, 1, 0.6f, 0.8f, 0, 0, 0, 0, 0};
    uint32_t words[2][16];
    const uint32_t slots[3] = {1, 0, 1};
    unsigned v;

    memset(words, 0, sizeof words);
    memcpy(words[1], f, sizeof f);
    words[1][12] = 0x11223344u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.texcoords_projected = 1u << 3;
    layout.texcoords_sphere = 1u << 3;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION | 1u << WL_GX_DIRECT_ARRAY_NORMAL | 1u << WL_GX_DIRECT_ARRAY_COLOR0;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, words[0], sizeof words[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, &words[0][3], sizeof words[0]);
    wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_COLOR0, &words[0][12], sizeof words[0]);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 3);
    wl_gx_direct_vertices_index(slots, 0, 3, NULL, 0);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(3u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches);
    for (v = 0; v < 3; v += 2) {
        ASSERT(d->vertices[v].position[2] == 3.0f && d->vertices[v].normal[2] == 1.0f);
        ASSERT(d->vertices[v].texcoord[3][0] == 0.6f && d->vertices[v].texcoord[3][1] == 0.8f);
        // (the colour's alpha: its lit channel's red, green and blue are the lighting's)
        ASSERT_EQ(0x44, d->vertices[v].color[0][3]);
    }
    ASSERT(d->vertices[1].position[0] == 0.0f);
    wl_host_gx_direct_reset();
    PASS();
}

// a batch of vertices in one call, as the FIFO's words or as indices into arrays: recorded as the same
// vertices one call each would make
TEST gx_direct_stub_takes_batches_of_vertices(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    const float f0[3] = {1, 2, 3}, f1[3] = {4, 5, 6};
    uint32_t w0[4], w1[4];
    const uint32_t *batch[2] = {w0, w1};
    static const uint32_t indices[3] = {12, 10, 11};
    uint8_t positions[3 * 12];
    unsigned i;

    memcpy(w0, f0, sizeof f0);
    memcpy(w1, f1, sizeof f1);
    w0[3] = 0x11223344u;
    w1[3] = 0x55667788u;
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_words(batch, 2, 4);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(2u, d->count);
    ASSERT(d->vertices[1].position[1] == 5.0f);
    ASSERT_EQ(0x55, d->vertices[1].color[0][0]);
    // the position from an array (big-endian floats), the index less the base
    for (i = 0; i < 3; i++) {
        float v[3] = {(float)i, (float)i * 2.0f, 7.0f};
        uint32_t bits;
        unsigned c;

        for (c = 0; c < 3; c++) {
            memcpy(&bits, &v[c], sizeof bits);
            positions[i * 12 + c * 4] = (uint8_t)(bits >> 24);
            positions[i * 12 + c * 4 + 1] = (uint8_t)(bits >> 16);
            positions[i * 12 + c * 4 + 2] = (uint8_t)(bits >> 8);
            positions[i * 12 + c * 4 + 3] = (uint8_t)bits;
        }
    }
    memset(&layout, 0, sizeof layout);
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array(WL_GX_DIRECT_ARRAY_POSITION, positions, 12);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 3);
    wl_gx_direct_vertices_index(indices, 10, 3, NULL, 0);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(3u, d->count);
    ASSERT(d->vertices[0].position[0] == 2.0f && d->vertices[0].position[1] == 4.0f);
    ASSERT(d->vertices[1].position[0] == 0.0f && d->vertices[1].position[2] == 7.0f);
    ASSERT(d->vertices[2].position[1] == 2.0f);
    wl_host_gx_direct_reset();
    PASS();
}

// a colour from the channel's register (not sent: every vertex has it), and vertices whose position
// alone is indexed, each with words of its own
TEST gx_direct_stub_takes_register_colours_and_position_indices(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    uint8_t positions[24] __attribute__((aligned(32))) = {0};
    uint32_t w0[5] = {0, 0, 0, 0x01020304u, 0}, w1[5] = {0, 0, 0, 0x05060708u, 0};
    const uint32_t *batch[2] = {w0, w1};
    float s0 = 0.25f, s1 = 0.75f, x = 3.0f;
    uint32_t bits;
    unsigned c;

    memcpy(&w0[4], &s0, sizeof s0);
    memcpy(&w1[4], &s1, sizeof s1);
    memcpy(&bits, &x, sizeof bits);
    for (c = 0; c < 4; c++) {
        positions[12 + c] = (uint8_t)(bits >> (24 - 8 * c)); // (element 1's x)
    }
    // colour 0 each vertex's, colour 1 the register's, one coordinate (s): two words after the position's index
    memset(&layout, 0, sizeof layout);
    layout.colors = 2;
    layout.colors_register = 2;
    layout.texcoords = 1;
    layout.texcoord_s = 1;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_material(1, 0xAABBCCDDu);
    wl_gx_direct_array(WL_GX_DIRECT_ARRAY_POSITION, positions, 12);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_position_index(NULL, 0, 1, 2, batch, 3, 2);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(2u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches);
    ASSERT(d->vertices[0].position[0] == 3.0f); // (index first + 0 = 1)
    ASSERT_EQ(0xAA, d->vertices[0].color[1][0]);
    ASSERT_EQ(0xDD, d->vertices[1].color[1][3]);
    ASSERT_EQ(0x05, d->vertices[1].color[0][0]);
    ASSERT_EQ(0x08, d->vertices[1].color[0][3]);
    ASSERT(d->vertices[1].texcoord[0][0] == 0.75f);
    ASSERT_EQ(2u + 8u, wl_gx_shadow_layout_vertex_bytes(&layout));
    ASSERT_EQ(0u, d->color1_unsent);
    wl_host_gx_direct_reset();
    PASS();
}

// the colours as the console's transform unit takes them, by count and not by name (as the texture
// coordinates): colour 1 sent without colour 0 (colour 0 the register's) is the vertex's colour 0, which
// channel 0 does not read, and channel 1 reads a colour no vertex sends: 0, where Dolphin files colour 1 by
// its name and draws it (the SDK's GXSetChanCtrl and GXSetVtxDesc pages, the verifier's warning 070)
TEST gx_direct_stub_takes_colours_by_count(void) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    uint32_t w0[4] = {0, 0, 0, 0x05060708u};
    const uint32_t *batch[1] = {w0};
    float x = 1.0f;

    memcpy(&w0[0], &x, sizeof x);
    memset(&layout, 0, sizeof layout);
    layout.colors = 2;
    layout.colors_register = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_material(0, 0xAABBCCDDu);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertices_words(batch, 1, 4);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(1u, d->count);
    ASSERT_EQ(0u, d->wire_mismatches);
    ASSERT_EQ(0xAA, d->vertices[0].color[0][0]); // (channel 0: its register)
    ASSERT_EQ(0x00, d->vertices[0].color[1][0]); // (channel 1: no vertex sends its colour)
    ASSERT_EQ(0x00, d->vertices[0].color[1][3]);
    ASSERT_EQ(1u, d->color1_unsent);
    // both sent: each channel its own
    layout.colors_register = 0;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    {
        uint32_t w1[5] = {0, 0, 0, 0x01020304u, 0x05060708u};
        const uint32_t *b1[1] = {w1};

        memcpy(&w1[0], &x, sizeof x);
        wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
        wl_gx_direct_vertices_words(b1, 1, 5);
        wl_gx_direct_primitive_end();
    }
    d = wl_host_gx_direct();
    ASSERT_EQ(0x01, d->vertices[0].color[0][0]);
    ASSERT_EQ(0x05, d->vertices[0].color[1][0]);
    ASSERT_EQ(0u, d->color1_unsent);
    wl_host_gx_direct_reset();
    PASS();
}

// the commits' syncs (platform.h, the switch syncbatch): a commit without its sync owes one, paid once
// before the next command that makes the GPU read memory (a primitive, a batch's indices inside one),
// and nothing is paid where nothing is owed; a commit with its sync owes nothing
TEST gx_direct_stub_pays_a_nosync_commits_sync_before_the_gpu_reads(void) {
    static _Alignas(32) uint8_t buffer[64];
    WlGxDirectLayout layout;
    WlGpuCommitStats before, after;
    uint32_t words[2] = {0};

    memset(&layout, 0, sizeof layout);
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gpu_buffer_sync(); // (whatever an earlier test left owed)
    wl_gpu_buffer_commit_stats(&before);
    // two ranges, one sync at the primitive; the next primitive pays none
    wl_gpu_buffer_commit_nosync(buffer, 32);
    wl_gpu_buffer_commit_nosync(buffer + 32, 32);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 0);
    // a batch made inside the open primitive: paid before its indices
    wl_gpu_buffer_commit_nosync(buffer, 64);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 0);
    wl_gx_direct_primitive_end();
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 0);
    wl_gx_direct_primitive_end();
    // a synced commit owes nothing
    wl_gpu_buffer_commit(buffer, 64);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 1);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 0);
    wl_gx_direct_primitive_end();
    wl_gpu_buffer_commit_stats(&after);
    ASSERT_EQ(3u, after.nosync - before.nosync);
    ASSERT_EQ(2u, after.paid - before.paid);
    ASSERT_EQ(1u, after.commits - before.commits);
    PASS();
}

// what the console's GPU would be handed: vertices of the size the layout makes it read, and the
// state's findings (wl_gx_check_draw) in the channels and coordinates the Wii's layer gives GX
TEST gx_direct_stub_checks_what_the_console_reads(void) {
    WlGxDirectLayout layout;
    WlTevProgram tev;
    const WlHostGxDirect *d;
    uint32_t words[8] = {0}, chans, texgens;
    const uint32_t *batch[1] = {words};

    // a colour and a coordinate (s, t): six words; four are a vertex of the wrong size
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.texcoords = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_words(batch, 1, 6);
    wl_gx_direct_vertices_words(batch, 1, 4);
    wl_gx_direct_primitive_end();
    d = wl_host_gx_direct();
    ASSERT_EQ(1u, d->wire_mismatches);
    ASSERT_EQ(16u, d->wire_first_sent);
    ASSERT_EQ(24u, d->wire_first_read);
    // indexed: the position's index and the colour's word
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    layout.texcoords = 0;
    wl_host_gx_direct_reset();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 1);
    wl_gx_direct_vertices_index(NULL, 0, 1, words, 0);
    wl_gx_direct_primitive_end();
    ASSERT_EQ(1u, wl_host_gx_direct()->wire_mismatches);
    ASSERT_EQ(2u, wl_host_gx_direct()->wire_first_sent);

    // neither colours nor coordinates: GX is given one channel
    memset(&layout, 0, sizeof layout);
    wl_gx_direct_layout_outputs(&layout, &chans, &texgens);
    ASSERT_EQ(1u, chans);
    ASSERT_EQ(0u, texgens);
    layout.texcoords_generated = 1u << 2;
    wl_gx_direct_layout_outputs(&layout, &chans, &texgens);
    ASSERT_EQ(0u, chans);
    ASSERT_EQ(3u, texgens);

    // a stage of konst alone: only "neither"; one reading channel 1 and coordinate 1, the texel
    // and the rasterised colour of maps and channels not ordered or not loaded
    wl_tev_program_init(&tev);
    wl_tev_add_stage(&tev);
    ASSERT_EQ(WL_GX_CHECK_NO_OUTPUT, wl_gx_check_draw(0, 0, 0, &tev));
    ASSERT_EQ(0u, wl_gx_check_draw(1, 0, 0, &tev));
    tev.stages[0].channel = WL_TEV_CH_COLOR1A1;
    tev.stages[0].texcoord = 1;
    tev.stages[0].texmap = 3;
    ASSERT_EQ(WL_GX_CHECK_CHANNEL | WL_GX_CHECK_TEXCOORD | WL_GX_CHECK_TEXMAP, wl_gx_check_draw(1, 1, 0, &tev));
    ASSERT_EQ(0u, wl_gx_check_draw(2, 2, 1u << 3, &tev));
    tev.stages[0].channel = WL_TEV_NONE;
    tev.stages[0].texcoord = WL_TEV_NONE;
    tev.stages[0].texmap = WL_TEV_NONE;
    tev.stages[0].color.in[0] = WL_TEV_CC_RASC;
    tev.stages[0].alpha.in[0] = WL_TEV_CA_TEXA;
    ASSERT_EQ(WL_GX_CHECK_RAS_NULL | WL_GX_CHECK_TEX_NULL, wl_gx_check_draw(1, 0, 0, &tev));
    tev.stage_count = 0;
    ASSERT_EQ(WL_GX_CHECK_STAGES, wl_gx_check_draw(1, 0, 0, &tev));
    ASSERT_STR_EQ("no colour channel and no texture coordinate", wl_gx_check_name(0));
    wl_host_gx_direct_reset();
    PASS();
}

// skinarrays: a lit matrix_index layout whose position, normal and coordinate are read from arrays at each vertex's
// index, its matrix byte (two with approxskin's texture matrix) and its colour's word sent with it
// (wl_gx_direct_vertices_matrix_index): the vertices GX takes are those of the same words sent whole, to the bit,
// the wire as the console's, the FIFO's bytes as GX reads them (the checker) and the count-only mode's alike
typedef struct MixedRun {
    WlGxDirectVertex v[4];
    uint64_t wire_bytes;
    uint32_t mismatches, checked, fifo_bad;
} MixedRun;

static MixedRun mixed_draw(bool mixed, bool two, bool count_only) {
    enum { ROW = 8 };
    static uint32_t rows[4][ROW];
    static uint8_t matrix[8];
    static const uint32_t order[4] = {2, 0, 1, 3};
    const float m[3][3][4] = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}},
                              {{0, -1, 0, 5}, {1, 0, 0, 6}, {0, 0, 1, 7}},
                              {{2, 0, 0, 1}, {0, 2, 0, 2}, {0, 0, 2, 3}}};
    const float nm[3][3][3] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
                               {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    const uint32_t color = 0x80FF40C0u;
    uint32_t words[4][10], v, k;
    WlGxDirectLayout layout;
    WlGxDirectLighting l;
    MixedRun r;

    memset(&r, 0, sizeof r);
    for (v = 0; v < 4; v++) {
        const float f[ROW] = {(float)v + 0.25f, 2.0f * (float)v - 1.0f, 0.5f, v & 1u ? 0.6f : 0.0f,
                              v & 1u ? 0.8f : 1.0f, 0.0f, 0.125f * (float)v, 1.0f - 0.25f * (float)v};

        memcpy(rows[v], f, sizeof f);
        matrix[two ? 2u * v : v] = (uint8_t)(3u * (v % 3u));
        if (two) {
            matrix[2u * v + 1u] = (uint8_t)(30u + 3u * v);
        }
        // (the same vertex as words: its matrix byte(s) in the first word, then the FIFO's order)
        words[v][0] = two ? (uint32_t)matrix[2u * v] | (uint32_t)matrix[2u * v + 1u] << 8 : matrix[v];
        memcpy(&words[v][1], rows[v], 6u * sizeof(uint32_t));
        words[v][7] = color;
        memcpy(&words[v][8], &rows[v][6], 2u * sizeof(uint32_t));
    }
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.texcoords = 1;
    layout.matrix_index = 1;
    layout.texcoords_normal_sphere = two ? (uint8_t)(1u << 1) : 0u;
    if (mixed) {
        layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION | 1u << WL_GX_DIRECT_ARRAY_NORMAL |
                         1u << WL_GX_DIRECT_ARRAY_TEXCOORD0;
    }
    memset(&l, 0, sizeof l);
    l.normal_matrix[0][0] = l.normal_matrix[1][1] = l.normal_matrix[2][2] = 1.0f;
    l.direction[0][1] = 1.0f;
    l.color[0][0] = l.color[0][1] = l.color[0][2] = 200;
    l.ambient[0][0] = l.ambient[0][1] = l.ambient[0][2] = 10;
    l.clamped = 1;
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(count_only);
    wl_host_gx_fifo_check(!count_only);
    wl_host_gx_fifo_check_reset();
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_position_matrices(m, 3);
    wl_gx_direct_lighting(&l);
    wl_gx_direct_normal_matrices(nm, 3);
    if (mixed) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, rows[0], sizeof rows[0]);
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, &rows[0][3], sizeof rows[0]);
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0, &rows[0][6], sizeof rows[0]);
    }
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 4);
    if (mixed) {
        wl_gx_direct_vertices_matrix_index(matrix, order, 0, 3, &color, 1);
        wl_gx_direct_vertices_matrix_index(matrix, order + 3, 0, 1, &color, 1);
    } else {
        for (k = 0; k < 4; k++) {
            wl_gx_direct_vertex_words(words[order[k]], 10);
        }
    }
    wl_gx_direct_primitive_end();
    memcpy(r.v, wl_host_gx_direct()->vertices, sizeof r.v);
    r.wire_bytes = wl_host_gx_direct()->wire_bytes;
    r.mismatches = wl_host_gx_direct()->wire_mismatches;
    r.checked = (uint32_t)wl_host_gx_fifo_check_result()->vertices;
    r.fifo_bad = wl_host_gx_fifo_check_result()->desyncs + wl_host_gx_fifo_check_result()->mismatches;
    wl_host_gx_fifo_check(false);
    wl_host_gx_direct_count_only(false);
    wl_host_gx_direct_reset();
    return r;
}

TEST gx_direct_stub_takes_matrix_bytes_beside_indexed_attributes(void) {
    unsigned two;

    for (two = 0; two < 2u; two++) {
        const MixedRun direct = mixed_draw(false, two != 0, false), mixed = mixed_draw(true, two != 0, false);
        const MixedRun counted = mixed_draw(true, two != 0, true);

        ASSERT_EQ(0, memcmp(direct.v, mixed.v, sizeof direct.v));
        ASSERT_EQ(0u, direct.mismatches);
        ASSERT_EQ(0u, mixed.mismatches);
        ASSERT_EQ(0u, counted.mismatches);
        // (a vertex: its byte(s), three indices and the colour's word; sent whole, 37 or 38 bytes)
        ASSERT_EQ(4u * (1u + two + 3u * 2u + 4u), (unsigned)mixed.wire_bytes);
        ASSERT_EQ(4u * (1u + two + 9u * 4u), (unsigned)direct.wire_bytes);
        ASSERT_EQ(mixed.wire_bytes, counted.wire_bytes);
        ASSERT_EQ(4u, mixed.checked);
        ASSERT_EQ(0u, mixed.fifo_bad + direct.fifo_bad);
        ASSERT_EQ(two ? 6u + 36u : 6u, (unsigned)mixed.v[0].matrix + mixed.v[0].texmatrix); // (vertex 2: matrix 2)
    }
    PASS();
}

TEST audio_stub_renders_through_the_fill_callback(void) {
    uint32_t next = 0;
    ASSERT_EQ(WL_ERR_ARG, wl_platform_audio_start(32000, 256, NULL, NULL));
    ASSERT_EQ(WL_OK, wl_platform_audio_start(32000, 256, fill_ramp, &next));
    ASSERT_EQ(WL_ERR_STATE, wl_platform_audio_start(32000, 256, fill_ramp, &next));
    ASSERT(!wl_platform_audio_threaded());
    static int16_t out[2 * 512];
    ASSERT_EQ(512u, wl_host_audio_render(out, 300)); // rounded up to whole blocks
    ASSERT_EQ(2u, g_fill_calls);
    ASSERT_EQ(511, out[2 * 511]);
    ASSERT_EQ(-511, out[2 * 511 + 1]);
    wl_host_audio_inject_underruns(3);
    WlPlatformAudioStats st;
    wl_platform_audio_stats(&st);
    ASSERT_EQ(3u, st.backend);
    ASSERT_EQ(256u, st.hw_block_frames);
    ASSERT_EQ(2u, st.blocks_filled);
    ASSERT_EQ(3u, wl_platform_audio_underruns());
    wl_platform_audio_stop();
    ASSERT_EQ(0u, wl_host_audio_render(out, 256));
    PASS();
}

// the count-only mode (wl_host_gx_direct_count_only): the same counts and the same findings as the
// decoding, vertex by vertex or in batches, sent as words or through indices, a vertex of the wrong size
// and a short primitive among them; no vertex made, so no hook called
typedef struct {
    uint64_t wire_bytes;
    uint32_t mismatches, first_draw, first_sent, first_read, indexed, short_draws, draws, vertices, hooked;
} StubCounts;

static uint32_t g_hooked;

static void count_hook(void *user, WlGxDirectPrim prim, const WlGxDirectVertex *vertices, uint32_t count) {
    (void)user;
    (void)prim;
    (void)vertices;
    g_hooked += count;
}

static StubCounts stub_draws(bool count_only) {
    WlGxDirectLayout layout;
    const WlHostGxDirect *d;
    WlGxDirectVertex made[2];
    uint32_t w0[4] = {0, 0, 0, 0x11223344u}, w1[4] = {0, 0, 0, 0x55667788u};
    const uint32_t *batch[2] = {w0, w1};
    static const uint32_t indices[3] = {12, 10, 11};
    static const uint8_t positions[3 * 12];
    const uint32_t color = 0x01020304u, texcoords[2][2] = {{1, 2}, {3, 4}};
    const uint32_t *tex_batch[2] = {texcoords[0], texcoords[1]};
    StubCounts c;

    memset(made, 0, sizeof made);
    wl_host_gx_direct_reset();
    wl_host_gx_direct_count_only(count_only);
    g_hooked = 0;
    wl_host_gx_direct_hook(count_hook, NULL);
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_words(batch, 2, 4);
    wl_gx_direct_primitive_end();
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 3); // (a vertex short of its colour, one missing)
    wl_gx_direct_vertex_words(w0, 4);
    wl_gx_direct_vertex_words(w1, 3);
    wl_gx_direct_primitive_end();
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_gx_direct_layout(&layout);
    wl_gx_direct_array(WL_GX_DIRECT_ARRAY_POSITION, positions, 12);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 4);
    wl_gx_direct_vertices_index(indices, 10, 3, &color, 1);
    wl_gx_direct_vertex_index(1, &color, 1);
    wl_gx_direct_primitive_end();
    memset(&layout, 0, sizeof layout);
    layout.texcoords = 1;
    layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION;
    wl_gx_direct_layout(&layout);
    wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 2);
    wl_gx_direct_vertices_position_index(indices, 10, 1, 2, tex_batch, 0, 2);
    wl_gx_direct_primitive_end();
    wl_gx_direct_draw(WL_GX_DIRECT_POINTS, made, 2);
    d = wl_host_gx_direct();
    c.wire_bytes = d->wire_bytes;
    c.mismatches = d->wire_mismatches;
    c.first_draw = d->wire_first_draw;
    c.first_sent = d->wire_first_sent;
    c.first_read = d->wire_first_read;
    c.indexed = d->indexed_vertices;
    c.short_draws = d->short_draws;
    c.draws = d->stats.draws;
    c.vertices = d->stats.vertices;
    c.hooked = g_hooked;
    wl_host_gx_direct_hook(NULL, NULL);
    wl_host_gx_direct_count_only(false);
    wl_host_gx_direct_reset();
    return c;
}

TEST gx_direct_stub_counts_without_decoding(void) {
    StubCounts decoded = stub_draws(false), counted = stub_draws(true);

    ASSERT_EQ(2u * 16u + 16u + 12u + 4u * 6u + 2u * 10u, decoded.wire_bytes);
    ASSERT_EQ(1u, decoded.mismatches);
    ASSERT_EQ(2u, decoded.first_draw);
    ASSERT_EQ(12u, decoded.first_sent);
    ASSERT_EQ(16u, decoded.first_read);
    ASSERT_EQ(1u, decoded.short_draws);
    ASSERT_EQ(6u, decoded.indexed);
    ASSERT_EQ(2u + 2u + 4u + 2u + 2u, decoded.hooked);
    ASSERT_EQ(decoded.wire_bytes, counted.wire_bytes);
    ASSERT_EQ(decoded.mismatches, counted.mismatches);
    ASSERT_EQ(decoded.first_draw, counted.first_draw);
    ASSERT_EQ(decoded.first_sent, counted.first_sent);
    ASSERT_EQ(decoded.first_read, counted.first_read);
    ASSERT_EQ(decoded.indexed, counted.indexed);
    ASSERT_EQ(decoded.short_draws, counted.short_draws);
    ASSERT_EQ(decoded.draws, counted.draws);
    ASSERT_EQ(decoded.vertices, counted.vertices);
    ASSERT_EQ(0u, counted.hooked);
    PASS();
}

// dlist: a display list of a lit matrix_index layout's vertices (wl_gx_direct_list_begin to _end, then _call): the
// list holds the bytes GX reads (GX.pdf Appendix C, Tables C-1 and C-2: the opcode with the vertex format, the count
// big-endian, each vertex's matrix byte(s), then its position's and normal's 16-bit indices, the colour's word and
// the coordinate's index in GX's order; GX_NOP to a multiple of 32 bytes) and is played as the vertices sent draw; a
// list made by hand whose position, normal and coordinate indices differ at each vertex (which the direct layer never
// records) is played as GX reads it, each attribute from its own array at its own index
typedef struct ListRun {
    WlGxDirectVertex v[4];
    WlGxDirectList list;
    bool begun, ended, called;
} ListRun;

static uint8_t g_list_mem[128] __attribute__((aligned(32)));

// the four vertices' rows (position, normal, coordinate) and matrix bytes, as mixed_draw's
static void list_rows(uint32_t rows[4][8], uint8_t matrix[8], bool two) {
    uint32_t v;

    for (v = 0; v < 4; v++) {
        const float f[8] = {(float)v + 0.25f, 2.0f * (float)v - 1.0f, 0.5f, v & 1u ? 0.6f : 0.0f,
                            v & 1u ? 0.8f : 1.0f, 0.0f, 0.125f * (float)v, 1.0f - 0.25f * (float)v};

        memcpy(rows[v], f, sizeof f);
        matrix[two ? 2u * v : v] = (uint8_t)(3u * (v % 3u));
        if (two) {
            matrix[2u * v + 1u] = (uint8_t)(30u + 3u * v);
        }
    }
}

// the list GX reads for vertices order[0..3], vertex v's position, normal and coordinate at rows (v + turn[a]) % 4
static uint32_t list_bytes(uint8_t *out, bool two, const unsigned turn[3], uint32_t color) {
    static const uint32_t order[4] = {2, 0, 1, 3};
    uint32_t rows[4][8], n = 0, k;
    uint8_t matrix[8];

    list_rows(rows, matrix, two);
    out[n++] = 0xB8u | 7u; // (GX_DRAW_POINTS, GX_VTXFMT7)
    out[n++] = 0;
    out[n++] = 4;
    for (k = 0; k < 4; k++) {
        const uint32_t v = order[k];
        unsigned a;

        out[n++] = matrix[two ? 2u * v : v];
        if (two) {
            out[n++] = matrix[2u * v + 1u];
        }
        for (a = 0; a < 3; a++) {
            if (a == 2) {
                out[n++] = (uint8_t)(color >> 24);
                out[n++] = (uint8_t)(color >> 16);
                out[n++] = (uint8_t)(color >> 8);
                out[n++] = (uint8_t)color;
            }
            out[n++] = 0;
            out[n++] = (uint8_t)((v + turn[a]) % 4u);
        }
    }
    while (n % 32u != 0) {
        out[n++] = 0; // (GX_NOP)
    }
    return n;
}

// mode 0: the vertices sent whole (vertex v's position, normal and coordinate the words of rows (v + turn[a]) % 4);
// 1: sent by index (wl_gx_direct_vertices_matrix_index) into a list, then the list called; 2: g_list_mem's called
static ListRun list_draw(unsigned mode, bool two, const unsigned turn[3], uint32_t color) {
    static const uint32_t order[4] = {2, 0, 1, 3};
    static uint32_t rows[4][8];
    static uint8_t matrix[8];
    const float m[3][3][4] = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}},
                              {{0, -1, 0, 5}, {1, 0, 0, 6}, {0, 0, 1, 7}},
                              {{2, 0, 0, 1}, {0, 2, 0, 2}, {0, 0, 2, 3}}};
    const float nm[3][3][3] = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
                               {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    WlGxDirectLayout layout;
    WlGxDirectLighting l;
    ListRun r;
    uint32_t k;

    memset(&r, 0, sizeof r);
    list_rows(rows, matrix, two);
    memset(&layout, 0, sizeof layout);
    layout.colors = 1;
    layout.lit = 1;
    layout.texcoords = 1;
    layout.matrix_index = 1;
    layout.texcoords_normal_sphere = two ? (uint8_t)(1u << 1) : 0u;
    if (mode != 0) {
        layout.indexed = 1u << WL_GX_DIRECT_ARRAY_POSITION | 1u << WL_GX_DIRECT_ARRAY_NORMAL |
                         1u << WL_GX_DIRECT_ARRAY_TEXCOORD0;
    }
    memset(&l, 0, sizeof l);
    l.normal_matrix[0][0] = l.normal_matrix[1][1] = l.normal_matrix[2][2] = 1.0f;
    l.direction[0][1] = 1.0f;
    l.color[0][0] = l.color[0][1] = l.color[0][2] = 200;
    l.ambient[0][0] = l.ambient[0][1] = l.ambient[0][2] = 10;
    l.clamped = 1;
    wl_host_gx_direct_reset();
    wl_gx_direct_begin();
    wl_gx_direct_layout(&layout);
    wl_gx_direct_position_matrices(m, 3);
    wl_gx_direct_lighting(&l);
    wl_gx_direct_normal_matrices(nm, 3);
    if (mode != 0) {
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_POSITION, rows[0], sizeof rows[0]);
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_NORMAL, &rows[0][3], sizeof rows[0]);
        wl_gx_direct_array_words(WL_GX_DIRECT_ARRAY_TEXCOORD0, &rows[0][6], sizeof rows[0]);
    }
    if (mode == 0) {
        wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 4);
        for (k = 0; k < 4; k++) {
            const uint32_t v = order[k];
            uint32_t words[10];

            // (its matrix byte(s) in the first word, then the FIFO's order)
            words[0] = two ? (uint32_t)matrix[2u * v] | (uint32_t)matrix[2u * v + 1u] << 8 : matrix[v];
            memcpy(&words[1], rows[(v + turn[0]) % 4u], 3u * sizeof(uint32_t));
            memcpy(&words[4], &rows[(v + turn[1]) % 4u][3], 3u * sizeof(uint32_t));
            words[7] = color;
            memcpy(&words[8], &rows[(v + turn[2]) % 4u][6], 2u * sizeof(uint32_t));
            wl_gx_direct_vertex_words(words, 10);
        }
        wl_gx_direct_primitive_end();
    } else if (mode == 1) {
        r.begun = wl_gx_direct_list_begin(g_list_mem, sizeof g_list_mem);
        wl_gx_direct_primitive_begin(WL_GX_DIRECT_POINTS, 4);
        wl_gx_direct_vertices_matrix_index(matrix, order, 0, 3, &color, 1);
        wl_gx_direct_vertices_matrix_index(matrix, order + 3, 0, 1, &color, 1);
        wl_gx_direct_primitive_end();
        r.ended = wl_gx_direct_list_end(&r.list);
        r.called = wl_gx_direct_list_call(&r.list);
    } else {
        r.list.data = g_list_mem;
        r.list.bytes = 64u;
        r.list.primitives = 1;
        r.list.vertices = 4;
        r.list.shape = wl_gx_direct_list_shape();
        r.called = wl_gx_direct_list_call(&r.list);
    }
    memcpy(r.v, wl_host_gx_direct()->vertices, sizeof r.v);
    wl_host_gx_direct_reset();
    return r;
}

TEST gx_direct_stub_plays_a_display_list_as_gx_reads_it(void) {
    static const unsigned same[3] = {0, 0, 0}, apart[3] = {0, 1, 2};
    const uint32_t color = 0x80FF40C0u;
    uint8_t want[128];
    unsigned two;

    for (two = 0; two < 2u; two++) {
        const ListRun sent = list_draw(0, two != 0, same, color), listed = list_draw(1, two != 0, same, color);
        const uint32_t bytes = list_bytes(want, two != 0, same, color);
        ListRun hand, sent_apart;

        ASSERT(listed.begun && listed.ended && listed.called);
        ASSERT_EQ(64u, bytes); // (3 + 4 x (1 or 2 + 10) bytes, padded)
        ASSERT_EQ(bytes, listed.list.bytes);
        ASSERT_EQ(1u, listed.list.primitives);
        ASSERT_EQ(4u, listed.list.vertices);
        ASSERT_EQ(0, memcmp(want, g_list_mem, bytes));
        ASSERT_EQ(0, memcmp(sent.v, listed.v, sizeof sent.v));
        // (each attribute at its own index)
        (void)list_bytes(g_list_mem, two != 0, apart, color);
        hand = list_draw(2, two != 0, apart, color);
        sent_apart = list_draw(0, two != 0, apart, color);
        ASSERT(hand.called);
        ASSERT_EQ(0, memcmp(sent_apart.v, hand.v, sizeof hand.v));
        ASSERT(memcmp(sent.v, hand.v, sizeof hand.v) != 0);
    }
    PASS();
}

SUITE(host_suite) {
    RUN_TEST(system_events_latch_and_clear);
    RUN_TEST(gx_direct_stub_takes_a_matrix_index_first);
    RUN_TEST(log_ring_keeps_the_last_lines);
    RUN_TEST(input_returns_the_preloaded_state);
    RUN_TEST(tex_bytes_follow_the_tile_sizes);
    RUN_TEST(filter_override_resolution);
    RUN_TEST(gx_stub_records_frames_and_draws);
    RUN_TEST(gx_direct_stub_flushes_a_renderers_own_format);
    RUN_TEST(gx_direct_stub_flushes_after_raster_state_in_safe_mode);
    RUN_TEST(gx_direct_stub_takes_projected_coordinates_after_the_position);
    RUN_TEST(gx_direct_stub_takes_a_normal_beside_a_sphere_map);
    RUN_TEST(gx_direct_stub_lights_through_the_palette_normals);
    RUN_TEST(gx_direct_stub_lights_a_vertex_material_with_shared_lights);
    RUN_TEST(gx_direct_stub_reads_word_arrays_by_index);
    RUN_TEST(gx_direct_stub_takes_batches_of_vertices);
    RUN_TEST(gx_direct_stub_counts_without_decoding);
    RUN_TEST(gx_direct_stub_takes_register_colours_and_position_indices);
    RUN_TEST(gx_direct_stub_takes_colours_by_count);
    RUN_TEST(gx_direct_stub_takes_matrix_bytes_beside_indexed_attributes);
    RUN_TEST(gx_direct_stub_checks_what_the_console_reads);
    RUN_TEST(gx_direct_stub_pays_a_nosync_commits_sync_before_the_gpu_reads);
    RUN_TEST(audio_stub_renders_through_the_fill_callback);
    RUN_TEST(gx_direct_stub_plays_a_display_list_as_gx_reads_it);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(host_suite);
    GREATEST_MAIN_END();
}
