/*
 * Thread-local storage on the Wii. GCC reaches a _Thread_local through r2,
 * the thread pointer of PowerPC's TLS ABI (r2 + offset - 0x7000). libogc has
 * no TLS and keeps r2 as the EABI base for .sdata2 (_SDA2_BASE_, .sdata2's
 * start + 0x8000) in every thread. Its context switch saves r2, so each
 * thread can carry its own.
 *
 * Both uses must work at once: libogc still reads constants from .sdata2
 * through r2 (GX register tables, cull and filter modes, the console). So
 * each thread's block starts with a copy of .sdata2 (up to 4 KB), and the TLS
 * image (.tdata, then .tbss zeroed) follows 0x1000 later. r2 is the block +
 * 0x8000: 0x7000 past the TLS image as the ABI wants, and 0x8000 past the
 * .sdata2 copy as libogc wants.
 */
#include "tls_wii.h"

#include <malloc.h>
#include <stdint.h>
#include <string.h>

#define SDATA2_ROOM 0x1000u

/* This thread's block, freed at its exit. */
static __thread void *t_block;

int xi_tls_thread_init(void)
{
	size_t data = (size_t)(__xi_tdata_end - __xi_tdata_start);
	size_t size = (size_t)(__xi_tbss_end - __xi_tdata_start);

	if (__xi_tbss_end < __xi_tbss_start ||
	    __xi_tbss_start < __xi_tdata_start)
		size = data + (size_t)(__xi_tbss_end - __xi_tbss_start);
	size_t small = (size_t)(__xi_sdata2_end - __SDATA2_START__);

	/* tls.ld asserts this fits; clamp anyway. */
	if (small > SDATA2_ROOM)
		small = SDATA2_ROOM;
	char *b = (char *)memalign(64, SDATA2_ROOM + (size ? size : 4));

	if (!b)
		return 0;
	memset(b, 0, SDATA2_ROOM);
	memcpy(b, __SDATA2_START__, small);
	memcpy(b + SDATA2_ROOM, __xi_tdata_start, data);
	memset(b + SDATA2_ROOM + data, 0, (size ? size : 4) - data);
	uintptr_t tp = (uintptr_t)b + 0x8000;

	__asm__ volatile("mr 2,%0" : : "r"(tp) : "memory");
	t_block = b;
	return 1;
}

void xi_tls_thread_exit(void)
{
	void *b = t_block;
	/* No thread-local is read after this point. */
	__asm__ volatile("" : : : "memory");
	free(b);
}
