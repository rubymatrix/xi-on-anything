/*
 * libdvm's disc cache on the host: platforms/wii/tests/wii_dvm_cases.h's cases
 * against
 *  - platforms/wii/dvm_cache_fix.c (the Wii programs' cache): every case must
 *    pass;
 *  - the same file built with DVM_CACHE_UPSTREAM_BUG (libdvm 2.1.0's logic, the
 *    fix undone): every case must fail;
 *  - with XI_DVM_LIBFAT, libfat.a's own dvm_cache.o (devkitPro libogc 3.1.0's,
 *    PowerPC: under qemu-ppc, linked with powerpc-linux-gnu-gcc): every case
 *    must fail.
 * Arguments: "fail" (every case must fail: the run's exit is 0 then), else
 * every case must pass.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wii_dvm_cache_test.h"

/* libdvm's dvm_disc.c, and newlib's locks as one thread needs them */
void dvmDiscAddUser(DvmDisc *disc)
{
	disc->num_users++;
}
void dvmDiscRemoveUser(DvmDisc *disc)
{
	if (!--disc->num_users)
		disc->vt->destroy(disc);
}
void __libc_lock_acquire(_LOCK_T *lock)
{
	(void)lock;
}
void __libc_lock_release(_LOCK_T *lock)
{
	(void)lock;
}
void __libc_lock_close(_LOCK_T *lock)
{
	(void)lock;
}

#if !defined(XI_DVM_LIBFAT)
static inline bool dvmDiscReadSectors(DvmDisc *disc, void *buffer,
				      sec_t sectors, sec_t num_sectors)
{
	return disc->vt->read_sectors(disc, buffer, sectors, num_sectors);
}
static inline bool dvmDiscWriteSectors(DvmDisc *disc, const void *buffer,
				       sec_t sectors, sec_t num_sectors)
{
	return disc->vt->write_sectors(disc, buffer, sectors, num_sectors);
}
#define __lock_init(NAME) ((NAME) = 0)
#define __lock_acquire(NAME) __libc_lock_acquire(&(NAME))
#define __lock_release(NAME) __libc_lock_release(&(NAME))
#define __lock_close(NAME) __libc_lock_close(&(NAME))
#define DVM_CACHE_NO_HEADERS 1
#include "../../platforms/wii/dvm_cache_fix.c"
#endif

static int g_passed, g_failed;

static void dc_check(int ok, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void dc_check(int ok, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("%s ", ok ? "PASS" : "FAIL");
	vprintf(fmt, ap);
	putchar('\n');
	va_end(ap);
	++*(ok ? &g_passed : &g_failed);
}

#define DC_CHECK dc_check
#define DC_ALLOC_ALIGNED(bytes) aligned_alloc(32, (bytes))
#include "../../platforms/wii/tests/wii_dvm_cases.h"

int main(int argc, char **argv)
{
	int want_fail = argc > 1 && !strcmp(argv[1], "fail");
#if defined(XI_DVM_LIBFAT)
	const char *what = "libfat.a's dvm_cache.o (libdvm 2.1.0)";
#elif defined(DVM_CACHE_UPSTREAM_BUG)
	const char *what =
		"dvm_cache_fix.c with the fix undone (DVM_CACHE_UPSTREAM_BUG: libdvm 2.1.0's logic)";
#else
	const char *what = "dvm_cache_fix.c";
#endif
	printf("dvm-test: %s, every case to %s\n", what,
	       want_fail ? "FAIL" : "pass");
	uint32_t failed = dc_run();
	uint32_t all = (1u << DC_CASES) - 1u;
	int ok = want_fail ? failed == all : failed == 0;

	printf("dvm-test: %s: %d passed, %d failed (mask %02x): %s\n", what,
	       g_passed, g_failed, (unsigned int)failed,
	       ok ? "as expected" : "NOT as expected");
	return ok ? 0 : 1;
}
