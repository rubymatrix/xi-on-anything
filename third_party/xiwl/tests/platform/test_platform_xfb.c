// SPDX-License-Identifier: MIT
// The XFB (wl/platform/xfb.h): GX's display copy's 4:2:2 YCbCr as VI.txt 7.6 gives its formulas (black,
// white and the primaries' values, the ranges), the chroma's down-sampling with its edges clamped
// (GX.txt 12.5), the decoder's round trip; and the grab of one frame's XFB through a double-buffered
// display queue's sequence (marked at its copy, counted on the screen, copied when handed back, never
// while being drawn), a frame dropped, a destination too small, cancelled. Pure: also run big-endian.
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/xfb.h"

static void px(uint8_t *line, uint32_t x, uint8_t r, uint8_t g, uint8_t b) {
    line[x * 4u] = r;
    line[x * 4u + 1u] = g;
    line[x * 4u + 2u] = b;
    line[x * 4u + 3u] = 0x55;
}

// a solid line of two pixels encoded
static void solid(uint8_t r, uint8_t g, uint8_t b, uint8_t out[4]) {
    uint8_t line[8];
    px(line, 0, r, g, b);
    px(line, 1, r, g, b);
    wl_xfb_encode_line(line, 2, out);
}

TEST the_formulas_of_vi_7_6(void) {
    uint8_t o[4];
    solid(0, 0, 0, o); // (VI.txt 7.6: black is 16, 128, 16, 128)
    ASSERT_EQ(16, o[0]);
    ASSERT_EQ(128, o[1]);
    ASSERT_EQ(16, o[2]);
    ASSERT_EQ(128, o[3]);
    solid(255, 255, 255, o); // (white: Y 235, no chroma)
    ASSERT_EQ(235, o[0]);
    ASSERT_EQ(128, o[1]);
    ASSERT_EQ(128, o[3]);
    solid(255, 0, 0, o); // (red: Y 0.257 * 255 + 16 = 81.5, Cb -0.148 * 255 + 128 = 90.3, Cr 0.439 * 255 + 128 = 240)
    ASSERT_IN_RANGE(81, o[0], 1);
    ASSERT_IN_RANGE(90, o[1], 1);
    ASSERT_IN_RANGE(240, o[3], 0);
    solid(0, 0, 255, o); // (blue: Cb 240, Y 41)
    ASSERT_IN_RANGE(41, o[0], 1);
    ASSERT_IN_RANGE(240, o[1], 0);
    ASSERT_EQ_FMT(WL_XFB_BLACK, (uint32_t)0x10u << 24 | 0x80u << 16 | 0x10u << 8 | 0x80u, "%08x");
    PASS();
}

// U'(i) = U(i-1)/4 + U(i)/2 + U(i+1)/4 at the even pixels, the line's first pixel its own left
TEST the_chroma_down_sampled_with_its_edges_clamped(void) {
    uint8_t line[8 * 4], o[8 * 2], blue[4];
    solid(0, 0, 255, blue);
    int32_t full = (int32_t)blue[1] - 128; // (112: blue's Cb 240)
    memset(line, 0, sizeof line);
    px(line, 1, 0, 0, 255); // (pixel 1 blue: pair 0's chroma a quarter of it, as pair 1's: pixel 2's left)
    px(line, 7, 0, 0, 255); // (the last pixel: pair 3's right, a quarter; nothing beyond it read)
    wl_xfb_encode_line(line, 8, o);
    ASSERT_EQ(16, o[0]);
    ASSERT_IN_RANGE(41, o[2], 1); // (Y each pixel's own)
    ASSERT_IN_RANGE(128 + full / 4, o[1], 1);
    ASSERT_IN_RANGE(128 + full / 4, o[5], 1);
    ASSERT_EQ(128, o[9]);
    ASSERT_IN_RANGE(128 + full / 4, o[13], 1);
    // the first pixel blue: its left is itself (the edge clamped), three quarters
    memset(line, 0, sizeof line);
    px(line, 0, 0, 0, 255);
    wl_xfb_encode_line(line, 8, o);
    ASSERT_IN_RANGE(128 + full * 3 / 4, o[1], 1);
    ASSERT_EQ(128, o[5]);
    PASS();
}

TEST decoded_back_near_what_was_encoded(void) {
    static const uint8_t colours[][3] = {{0, 0, 0}, {255, 255, 255}, {128, 128, 128}, {200, 30, 90}, {10, 220, 40}, {60, 60, 250}};
    for (unsigned i = 0; i < sizeof colours / sizeof colours[0]; i++) {
        uint8_t line[4 * 4], o[8], back[4 * 3];
        for (uint32_t x = 0; x < 4u; x++) {
            px(line, x, colours[i][0], colours[i][1], colours[i][2]);
        }
        wl_xfb_encode_line(line, 4, o);
        wl_xfb_decode_line(o, 4, back, 3, false);
        for (uint32_t c = 0; c < 3u; c++) {
            ASSERT_IN_RANGE(colours[i][c], back[c], 3);
            ASSERT_IN_RANGE(colours[i][c], back[9u + c], 3);
        }
        uint8_t bgr[4 * 4];
        wl_xfb_decode_line(o, 4, bgr, 4, true);
        ASSERT_EQ(back[0], bgr[2]);
        ASSERT_EQ(back[2], bgr[0]);
        ASSERT_EQ(255, bgr[3]);
    }
    PASS();
}

// Two XFBs: frame N drawn into XFB 1 (marked), presented, scanned for three retraces; XFB 0 drawn and
// shown next; XFB 1 handed back: copied out then, not when it was the back buffer
TEST the_grab_through_a_double_buffered_queue(void) {
    WlXfbGrab g;
    WlXfbGrabInfo info;
    uint8_t dst[64];
    memset(&g, 0, sizeof g);
    ASSERT(!wl_xfb_grab_collect(&g, &info));
    wl_xfb_grab_mark(&g, 1, 5, 10); // (none armed: nothing)
    ASSERT_EQ(WL_XFB_GRAB_IDLE, g.state);
    ASSERT(wl_xfb_grab_arm(&g, dst, sizeof dst));
    ASSERT(!wl_xfb_grab_arm(&g, dst, sizeof dst)); // (one at a time)
    ASSERT_EQ(NULL, wl_xfb_grab_take(&g, 1, 32, 11)); // (not marked yet)
    wl_xfb_grab_retrace(&g, 1, 11);
    wl_xfb_grab_mark(&g, 1, 7, 12);
    ASSERT_EQ(WL_XFB_GRAB_MARKED, g.state);
    wl_xfb_grab_retrace(&g, 0, 13); // (the frame before still on the screen)
    wl_xfb_grab_retrace(&g, 1, 14);
    wl_xfb_grab_retrace(&g, 1, 15);
    wl_xfb_grab_retrace(&g, 1, 16);
    ASSERT_EQ(NULL, wl_xfb_grab_take(&g, 0, 32, 16)); // (the other XFB handed back)
    wl_xfb_grab_retrace(&g, 0, 17);
    void *to = wl_xfb_grab_take(&g, 1, 32, 18);
    ASSERT_EQ((void *)dst, to);
    ASSERT_EQ(WL_XFB_GRAB_COPYING, g.state);
    ASSERT(!wl_xfb_grab_cancel(&g)); // (not while it is being copied)
    wl_xfb_grab_retrace(&g, 1, 19);  // (not counted after it is handed back)
    wl_xfb_grab_take_end(&g);
    ASSERT(wl_xfb_grab_collect(&g, &info));
    ASSERT_EQ(1, info.xfb);
    ASSERT_EQ(7u, info.present);
    ASSERT_EQ(12u, info.marked_retrace);
    ASSERT_EQ(14u, info.first_retrace);
    ASSERT_EQ(3u, info.retraces);
    ASSERT_EQ(18u, info.taken_retrace);
    ASSERT_EQ(32u, info.bytes);
    ASSERT_EQ(WL_XFB_GRAB_IDLE, g.state);
    PASS();
}

TEST a_dropped_frame_a_small_destination_and_a_cancel(void) {
    WlXfbGrab g;
    WlXfbGrabInfo info;
    uint8_t dst[16];
    memset(&g, 0, sizeof g);
    // a frame the queue dropped (never scanned): copied when handed back, 0 retraces
    ASSERT(wl_xfb_grab_arm(&g, dst, sizeof dst));
    wl_xfb_grab_mark(&g, 0, 3, 4);
    ASSERT_EQ((void *)dst, wl_xfb_grab_take(&g, 0, 16, 9));
    wl_xfb_grab_take_end(&g);
    ASSERT(wl_xfb_grab_collect(&g, &info));
    ASSERT_EQ(0u, info.retraces);
    ASSERT_EQ(0u, info.first_retrace);
    // an XFB larger than the destination: done with nothing copied
    ASSERT(wl_xfb_grab_arm(&g, dst, sizeof dst));
    wl_xfb_grab_mark(&g, 1, 4, 5);
    ASSERT_EQ(NULL, wl_xfb_grab_take(&g, 1, 17, 6));
    ASSERT(wl_xfb_grab_collect(&g, &info));
    ASSERT_EQ(0u, info.bytes);
    // cancelled while marked: idle, armed again at once
    ASSERT(wl_xfb_grab_arm(&g, dst, sizeof dst));
    wl_xfb_grab_mark(&g, 1, 5, 6);
    ASSERT(wl_xfb_grab_cancel(&g));
    ASSERT_EQ(NULL, wl_xfb_grab_take(&g, 1, 16, 7));
    ASSERT(!wl_xfb_grab_collect(&g, &info));
    ASSERT(wl_xfb_grab_arm(&g, dst, sizeof dst));
    ASSERT(!wl_xfb_grab_arm(&g, NULL, 0)); // (busy)
    ASSERT(wl_xfb_grab_cancel(&g));
    ASSERT(!wl_xfb_grab_arm(&g, NULL, 0)); // (no destination: nothing armed)
    ASSERT_EQ(WL_XFB_GRAB_IDLE, g.state);
    PASS();
}

SUITE(xfb_suite) {
    RUN_TEST(the_formulas_of_vi_7_6);
    RUN_TEST(the_chroma_down_sampled_with_its_edges_clamped);
    RUN_TEST(decoded_back_near_what_was_encoded);
    RUN_TEST(the_grab_through_a_double_buffered_queue);
    RUN_TEST(a_dropped_frame_a_small_destination_and_a_cancel);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(xfb_suite);
    GREATEST_MAIN_END();
}
