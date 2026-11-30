// SPDX-License-Identifier: MIT
// The libogc replacements' arithmetic (wl/platform/sdk_ogc.h) against the SDK's numbers, and against a model
// of libogc 3.1.0's own (gx.c, GX_GetYScaleFactor and __GX_GetNumXfbLines) where the two part.
#include "greatest.h"
#include "wl/platform/sdk_ogc.h"

// libogc 3.1.0's __GX_GetNumXfbLines and GX_GetYScaleFactor, transcribed
static uint32_t ogc_lines(uint16_t efb, uint32_t yscale) {
    uint32_t tmp = (((uint32_t)(efb - 1) << 8) / yscale) + 1;
    if (yscale > 128 && yscale < 256) {
        while (yscale & 1u) {
            yscale >>= 1;
        }
        uint32_t tmp1 = yscale * (efb / yscale);
        if (!(efb - tmp1)) {
            tmp++;
        }
    }
    return tmp > 1024 ? 1024 : tmp;
}

static float ogc_factor(uint16_t efb, uint16_t xfb) {
    float yscale = (float)efb / (float)xfb;
    uint32_t step = (uint32_t)(256.0f / yscale) & 0x1ff;
    uint32_t cnt = xfb;
    uint32_t lines = ogc_lines(efb, step);
    while (lines >= xfb) {
        yscale = (float)(cnt--) / (float)efb;
        step = (uint32_t)(256.0f / yscale) & 0x1ff;
        lines = ogc_lines(efb, step);
    }
    while (lines < xfb) {
        yscale = (float)(cnt++) / (float)efb;
        step = (uint32_t)(256.0f / yscale) & 0x1ff;
        lines = ogc_lines(efb, step);
    }
    return yscale;
}

TEST the_sdk_line_count_is_one_to_one_at_256(void) {
    ASSERT_EQ(480u, wl_sdk_gx_xfb_lines(480, 256));
    ASSERT_EQ(1u, wl_sdk_gx_xfb_lines(1, 256));
    ASSERT_EQ(0u, wl_sdk_gx_xfb_lines(0, 256));
    ASSERT_EQ(1024u, wl_sdk_gx_xfb_lines(1000, 128)); // at most 1024
    PASS();
}

TEST the_sdk_line_count_adds_a_line_when_the_odd_part_divides(void) {
    // 192 = 3 x 64: the SDK's odd part 3 divides 480 (one more line); libogc's loop leaves 192 (even) whole
    ASSERT_EQ(479u * 256u / 192u + 2u, wl_sdk_gx_xfb_lines(480, 192));
    ASSERT_EQ(479u * 256u / 192u + 1u, ogc_lines(480, 192));
    PASS();
}

TEST our_modes_get_the_same_step_from_both(void) {
    // NTSC, EURGB60, 480p: 480 on 480; PAL 50: 480 on 576 (video_mode.c)
    ASSERT_EQ(256u, wl_sdk_gx_y_step(wl_sdk_gx_y_scale_factor(480, 480)));
    ASSERT_EQ(256u, wl_sdk_gx_y_step(ogc_factor(480, 480)));
    ASSERT_EQ(480u, wl_sdk_gx_xfb_lines(480, 256));
    ASSERT_EQ(213u, wl_sdk_gx_y_step(wl_sdk_gx_y_scale_factor(480, 576)));
    ASSERT_EQ(213u, wl_sdk_gx_y_step(ogc_factor(480, 576)));
    ASSERT_EQ(576u, wl_sdk_gx_xfb_lines(480, 213));
    PASS();
}

TEST libogc_overruns_a_pal_528_xfb_by_a_line(void) {
    uint32_t sdk = wl_sdk_gx_y_step(wl_sdk_gx_y_scale_factor(528, 574));
    uint32_t ogc = wl_sdk_gx_y_step(ogc_factor(528, 574));
    ASSERT_EQ(236u, sdk);
    ASSERT_EQ(572u, wl_sdk_gx_xfb_lines(528, sdk));
    ASSERT_EQ(235u, ogc);
    ASSERT_EQ(575u, ogc_lines(528, ogc)); // past the 574-line XFB
    PASS();
}

TEST every_copy_fits_its_xfb(void) {
    for (uint32_t efb = 200; efb <= 528; efb += 8) {
        for (uint32_t xfb = efb; xfb <= 600 && xfb <= efb * 2u; xfb += 2) {
            uint32_t step = wl_sdk_gx_y_step(wl_sdk_gx_y_scale_factor((uint16_t)efb, (uint16_t)xfb));
            ASSERT_LTE(wl_sdk_gx_xfb_lines(efb, step), xfb);
        }
    }
    PASS();
}

TEST the_switches_give_libogc_back_per_area(void) {
    ASSERT_EQ(0u, wl_sdk_ogc_libogc());
    ASSERT(wl_sdk_ogc_on(WL_SDK_OGC_GX));
    wl_sdk_ogc_set_libogc(WL_SDK_OGC_GX | WL_SDK_OGC_SD);
    ASSERT_FALSE(wl_sdk_ogc_on(WL_SDK_OGC_GX));
    ASSERT_FALSE(wl_sdk_ogc_on(WL_SDK_OGC_SD));
    ASSERT(wl_sdk_ogc_on(WL_SDK_OGC_VI));
    wl_sdk_ogc_set_libogc(0);
    uint32_t all = 0;
    for (uint32_t i = 0; i < wl_sdk_ogc_switch_count; i++) {
        ASSERT_EQ(0u, all & (uint32_t)wl_sdk_ogc_switches[i].area);
        all |= (uint32_t)wl_sdk_ogc_switches[i].area;
        ASSERT_EQ('o', wl_sdk_ogc_switches[i].file[0]);
    }
    PASS();
}

SUITE(sdk_ogc_suite) {
    RUN_TEST(the_sdk_line_count_is_one_to_one_at_256);
    RUN_TEST(the_sdk_line_count_adds_a_line_when_the_odd_part_divides);
    RUN_TEST(our_modes_get_the_same_step_from_both);
    RUN_TEST(libogc_overruns_a_pal_528_xfb_by_a_line);
    RUN_TEST(every_copy_fits_its_xfb);
    RUN_TEST(the_switches_give_libogc_back_per_area);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(sdk_ogc_suite);
    GREATEST_MAIN_END();
}
