// SPDX-License-Identifier: MIT
// tev2 (wave fps13, combine.c): the selections a stage does not read made one value in every program the combiner
// makes. (xi trim: the TEV programs' key kept from lookup to lookup, a pixel shader's words a setter changed brought in,
// went with xbox/gpu's pixel shaders, and with it this suite's case of pixel-shader draws drawn both ways; the fixed
// function's key is made whole as before.)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "greatest.h"
#include "wl/platform/tev.h"
#include "xbox/d3d8/device/d3d8_internal.h"

// A program's selections a stage does not read: KSEL_1 and swap table 0 where no input reads them, the others as made
TEST the_selections_not_read_are_made_one_value(void) {
    WlTevProgram p;
    WlTevStage *s;

    wl_tev_program_init(&p);
    s = wl_tev_add_stage(&p); // (reads KONST in its colour half, the texel, not the rasterised colour)
    wl_tev_stage_order(s, 0, 0, WL_TEV_CH_COLOR0A0);
    s->kcsel = 0x0C;
    s->kasel = 0x1C;
    s->ras_swap = 2;
    s->tex_swap = 1;
    wl_tev_stage_color(s, WL_TEV_CC_TEXC, WL_TEV_CC_KONST, WL_TEV_CC_HALF, WL_TEV_CC_ZERO, WL_TEV_ADD, WL_TEV_BIAS_ZERO,
                       WL_TEV_SCALE_1, true, WL_TEV_PREV);
    wl_tev_stage_alpha(s, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_ZERO, WL_TEV_CA_APREV, WL_TEV_ADD, WL_TEV_BIAS_ZERO,
                       WL_TEV_SCALE_1, true, WL_TEV_PREV);
    d3d8_tev2_canon(&p);
    ASSERT_EQ(0x0C, p.stages[0].kcsel);
    ASSERT_EQ(WL_TEV_KSEL_1, p.stages[0].kasel);
    ASSERT_EQ(0, p.stages[0].ras_swap);
    ASSERT_EQ(1, p.stages[0].tex_swap);
    PASS();
}

SUITE(d3d8_tev2) {
    RUN_TEST(the_selections_not_read_are_made_one_value);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_tev2);
    GREATEST_MAIN_END();
}
