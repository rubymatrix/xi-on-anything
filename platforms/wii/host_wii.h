/*
 * What the Wii game's own files take from the rest of the program that no
 * other header declares.
 */
#pragma once

#include <pthread.h>
#include <stddef.h>

/* net_stream.c: one IOS call at a time, the log stream's and the game's. */
extern pthread_mutex_t xi_ios_lock;

/* host/host64.c, built with -Dmain=xi_host_main. */
int xi_host_main(int argc, char **argv);

/*
 * host/levers: the boot levers of FFXI_LEVERS into the environment. Once;
 * later calls do nothing.
 */
void xi_levers_boot(void);

/* tests/wii_pager_test.c: the pager's stress test (FFXI_WII_PAGERTEST=1). */
int xi_pager_test(int *passed, int *failed);

/* xiwl's memfast, when the link wraps memcpy. */
void *__wrap_memcpy(void *dst, const void *src, size_t n) __attribute__((weak));

/* host/addons_none.c: frames presented. */
extern unsigned long xi_addons_frames;

/* xiwl's wii/thread_wii.c: a thread's paired-single quantisation. */
void wl_platform_wii_gqr_init(void);

/* libogc: the crash screen reloads after t seconds. */
void __exception_setreload(int t);
