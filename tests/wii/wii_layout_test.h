/* What wii_layout_test_a.c and wii_layout_test_b.c call in each other. */
#pragma once

unsigned int lt_hot_mix(unsigned int x);
unsigned int lt_warm_walk(const unsigned int *v, int n);
unsigned int lt_cold_tail(unsigned int x);
unsigned int lt_dispatch(int op, unsigned int x);
double lt_scale(double x);
unsigned int lt_b_step(unsigned int x);
