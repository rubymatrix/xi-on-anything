/*
 * What fastsqrt_test.c and platforms/wii/fastsqrt.c share away from the Wii:
 * the linker's wraps of newlib's square roots, the estimate's model, the log
 * and the clock.
 */
#pragma once
#include <stdint.h>

float __wrap_sqrtf(float x);
double __wrap_sqrt(double x);
float __wrap___ieee754_sqrtf(float x);
double __wrap___ieee754_sqrt(double x);
float __real_sqrtf(float x);
double __real_sqrt(double x);
float __real___ieee754_sqrtf(float x);
double __real___ieee754_sqrt(double x);

double xs_rsqrte_model(double x);
void fastsqrt_log(const char *line);
uint64_t fastsqrt_ticks(void);
int *__errno(void);
