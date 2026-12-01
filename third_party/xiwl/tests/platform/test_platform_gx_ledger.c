// SPDX-License-Identifier: MIT
// The GX state ledger (wl/platform/gx_ledger.c) fed by hand, as the console's wrappers feed it: a helper's change
// read by the renderer's next primitive is a leak, once; one set again or put back is not; a slot the primitive does
// not read (a map no stage reads, a register a stage wrote first) is dormant until a primitive reads it; and a
// helper's primitive drawn through renderer's state that moved is counted.
#include "wl/platform/gx_ledger.h"

#include <string.h>

#include "greatest.h"

static void set1(unsigned slot, uint32_t v, uint32_t aux) {
    wl_gx_ledger_set(slot, wl_gx_ledger_hash(&v, 1), aux, &v, 1);
}

static WlGxLedgerStats stats(void) {
    WlGxLedgerStats st;

    wl_gx_ledger_stats(&st);
    return st;
}

// one TEV stage reading map `map` through swap table 0, its colour input d `cin_d` (a register, or ZERO), into PREV
static void one_stage(unsigned map, unsigned cin_d) {
    set1(WL_GX_LEDGER_NUM_TEV_STAGES, 1, 1);
    set1(WL_GX_LEDGER_TEV_ORDER, 0, 0u | map << 8 | 0xFFu << 20);
    set1(WL_GX_LEDGER_TEV_SWAP, 0, 0);
    set1(WL_GX_LEDGER_TEV_COLOR_IN, 0, 15u | 15u << 8 | 15u << 16 | cin_d << 24);
    set1(WL_GX_LEDGER_TEV_ALPHA_IN, 0, 7u | 7u << 8 | 7u << 16 | 7u << 24);
    set1(WL_GX_LEDGER_TEV_COLOR_OP, 0, 0);
    set1(WL_GX_LEDGER_TEV_ALPHA_OP, 0, 0);
}

static enum greatest_test_res start(void) {
    (void)wl_gx_ledger_enable(false);
    wl_gx_ledger_sync = NULL; // (the slots as this test sets them, not the host stubs')
    ASSERT(wl_gx_ledger_enable(true));
    ASSERT(wl_gx_ledger_active);
    PASS();
}

TEST a_helpers_viewport_read_by_the_next_primitive_is_a_leak(void) {
    char line[512];

    CHECK_CALL(start());
    set1(WL_GX_LEDGER_VIEWPORT, 160, 0);
    one_stage(0, 15);
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(0u, stats().leaks);
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_LIFT);
    set1(WL_GX_LEDGER_VIEWPORT, 0, 0);
    wl_gx_ledger_helper_end();
    wl_gx_ledger_primitive(7);
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(1u, stats().leaks); // (once per change)
    ASSERT_EQ(2u, stats().leaky_primitives);
    ASSERT_EQ(1u, stats().leaks_by_who[WL_GX_LEDGER_LIFT]);
    ASSERT_EQ(1u, stats().leaks_by_group[WL_GX_LEDGER_VIEWPORT]);
    ASSERT(wl_gx_ledger_summary(line, sizeof line) > 0);
    ASSERT(strstr(line, "viewport 1") != NULL);
    // set again by the renderer: no longer read through the helper's
    set1(WL_GX_LEDGER_VIEWPORT, 160, 0);
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(2u, stats().leaky_primitives);
    // a helper that puts it back, and one that sets what it held: no leak
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_CLEAR);
    set1(WL_GX_LEDGER_VIEWPORT, 0, 0);
    set1(WL_GX_LEDGER_VIEWPORT, 160, 0);
    wl_gx_ledger_helper_end();
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(1u, stats().leaks);
    ASSERT_EQ(2u, stats().helpers[WL_GX_LEDGER_LIFT] + stats().helpers[WL_GX_LEDGER_CLEAR]);
    (void)wl_gx_ledger_enable(false);
    PASS();
}

TEST what_the_primitive_does_not_read_is_dormant_until_read(void) {
    CHECK_CALL(start());
    one_stage(0, 15);
    set1(WL_GX_LEDGER_TEXMAP + 3, 1, 0);
    set1(WL_GX_LEDGER_TEV_REG + 1, 5, 0);
    wl_gx_ledger_primitive(7);
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_DEPTH_RESTORE);
    set1(WL_GX_LEDGER_TEXMAP + 3, 2, 0); // (map 3: no stage reads it)
    set1(WL_GX_LEDGER_TEV_REG + 1, 6, 0); // (REG0: the stage reads ZERO)
    wl_gx_ledger_helper_end();
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(0u, stats().leaks);
    ASSERT_EQ(2u, stats().dormant);
    // the stage now reads map 3 and C0 (REG0's rgb): both leaks
    one_stage(3, 2);
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(2u, stats().leaks);
    ASSERT_EQ(1u, stats().leaks_by_group[wl_gx_ledger_group(WL_GX_LEDGER_TEXMAP)]);
    ASSERT_EQ(1u, stats().leaks_by_group[wl_gx_ledger_group(WL_GX_LEDGER_TEV_REG)]);
    (void)wl_gx_ledger_enable(false);
    PASS();
}

TEST a_register_a_stage_writes_first_is_not_read(void) {
    CHECK_CALL(start());
    set1(WL_GX_LEDGER_TEV_REG + 1, 5, 0);
    wl_gx_ledger_primitive(7);
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_CLEAR);
    set1(WL_GX_LEDGER_TEV_REG + 1, 6, 0);
    wl_gx_ledger_helper_end();
    // stage 0 writes REG0, stage 1 reads C0
    set1(WL_GX_LEDGER_NUM_TEV_STAGES, 2, 2);
    set1(WL_GX_LEDGER_TEV_ORDER, 0, 0xFFu | 0xFFu << 8 | 0xFFu << 20);
    set1(WL_GX_LEDGER_TEV_ORDER + 1, 0, 0xFFu | 0xFFu << 8 | 0xFFu << 20);
    set1(WL_GX_LEDGER_TEV_COLOR_IN, 0, 15u | 15u << 8 | 15u << 16 | 12u << 24);
    set1(WL_GX_LEDGER_TEV_COLOR_IN + 1, 0, 15u | 15u << 8 | 15u << 16 | 2u << 24);
    set1(WL_GX_LEDGER_TEV_ALPHA_IN, 0, 0x07070707u);
    set1(WL_GX_LEDGER_TEV_ALPHA_IN + 1, 0, 0x07070707u);
    set1(WL_GX_LEDGER_TEV_COLOR_OP, 0, 1);
    set1(WL_GX_LEDGER_TEV_COLOR_OP + 1, 0, 0);
    set1(WL_GX_LEDGER_TEV_ALPHA_OP, 0, 0);
    set1(WL_GX_LEDGER_TEV_ALPHA_OP + 1, 0, 0);
    wl_gx_ledger_primitive(7);
    ASSERT_EQ(0u, stats().leaks);
    ASSERT_EQ(1u, stats().dormant);
    (void)wl_gx_ledger_enable(false);
    PASS();
}

TEST a_helper_drawn_through_state_that_moved_is_counted(void) {
    CHECK_CALL(start());
    set1(WL_GX_LEDGER_SWAP_TABLE, 0x0123, 0);
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_TARGET);
    one_stage(0, 15); // (the helper's own stage, reading map 0 through swap table 0, which it does not set)
    wl_gx_ledger_primitive(0);
    wl_gx_ledger_helper_end();
    ASSERT_EQ(0u, stats().inherited_varying);
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_TARGET);
    one_stage(0, 15);
    wl_gx_ledger_primitive(0);
    wl_gx_ledger_helper_end();
    ASSERT_EQ(0u, stats().inherited_varying);
    set1(WL_GX_LEDGER_SWAP_TABLE, 0x3210, 0); // (the renderer's swap table 0 another)
    wl_gx_ledger_helper_begin(WL_GX_LEDGER_TARGET);
    one_stage(0, 15);
    wl_gx_ledger_primitive(0);
    wl_gx_ledger_helper_end();
    ASSERT_EQ(1u, stats().inherited_varying);
    ASSERT_EQ(1u, stats().inherited_by_group[wl_gx_ledger_group(WL_GX_LEDGER_SWAP_TABLE)]);
    ASSERT_EQ(3u, stats().helper_primitives[WL_GX_LEDGER_TARGET]);
    ASSERT_EQ(0u, stats().primitives);
    (void)wl_gx_ledger_enable(false);
    PASS();
}

TEST the_slots_have_names(void) {
    char name[64];

    (void)wl_gx_ledger_slot_name(WL_GX_LEDGER_VIEWPORT, name, sizeof name);
    ASSERT_STR_EQ("viewport", name);
    (void)wl_gx_ledger_slot_name(WL_GX_LEDGER_TEV_COLOR_IN + 1, name, sizeof name);
    ASSERT_STR_EQ("TEV stage 1's colour inputs", name);
    (void)wl_gx_ledger_slot_name((unsigned)wl_gx_ledger_vat_slot(7, 13), name, sizeof name);
    ASSERT_STR_EQ("vertex format 7's TEX0", name);
    (void)wl_gx_ledger_slot_name(WL_GX_LEDGER_TEXMAP + 2, name, sizeof name);
    ASSERT_STR_EQ("texture map 2", name);
    ASSERT_STR_EQ("the lift", wl_gx_ledger_who_name(WL_GX_LEDGER_LIFT));
    PASS();
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_TEST(a_helpers_viewport_read_by_the_next_primitive_is_a_leak);
    RUN_TEST(what_the_primitive_does_not_read_is_dormant_until_read);
    RUN_TEST(a_register_a_stage_writes_first_is_not_read);
    RUN_TEST(a_helper_drawn_through_state_that_moved_is_counted);
    RUN_TEST(the_slots_have_names);
    GREATEST_MAIN_END();
}
