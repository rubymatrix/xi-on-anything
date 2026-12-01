// SPDX-License-Identifier: MIT
// psqfetch (wave fps11): the console suite of the vertex types' conversions (suite_d3d8_psq.c) on the host and ppc-be,
// where C is the only way: d3d8psqold on and off give the same floats, and they are element()'s, for every type and
// every value. On the console the same suite (tests/console's runner, "WLT SUITE d3d8_psq") compares the quantized
// paired-single loads with C.
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>

#include "greatest.h"

void wlt_suite_d3d8_psq(void);
void wlt_check(const char *name, bool ok, const char *detail);
void wlt_report(const char *fmt, ...);

static unsigned g_checks, g_failures;

void wlt_check(const char *name, bool ok, const char *detail) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("  FAIL %s: %s\n", name, detail != NULL ? detail : "");
    }
}

void wlt_report(const char *fmt, ...) {
    va_list ap;

    va_start(ap, fmt);
    printf("  ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

TEST every_type_gives_cs_floats(void) {
    g_checks = g_failures = 0;
    wlt_suite_d3d8_psq();
    ASSERT_EQ(19u, g_checks); // (the 19 D3DVSDT types)
    ASSERT_EQ(0u, g_failures);
    PASS();
}

SUITE(d3d8_psqfetch_suite) {
    RUN_TEST(every_type_gives_cs_floats);
}

GREATEST_MAIN_DEFS();

int main(int argc, char **argv) {
    GREATEST_MAIN_BEGIN();
    RUN_SUITE(d3d8_psqfetch_suite);
    GREATEST_MAIN_END();
}
