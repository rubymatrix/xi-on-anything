/* Two host threads allocate, check and free guest heap blocks. */
#include <stdarg.h>
#include <stdio.h>

#include "plat.h"
#include "runtime.h"
#include "gwin.h"

void rt_log(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	vfprintf(stderr, fmt, args);
	va_end(args);
}

static uint32_t start, done;
static int failed[2];

static void allocate(void *arg)
{
	int *bad = arg;

	while (!plat_atomic_add32(&start, 0))
		plat_yield();
	for (uint32_t i = 0; i < 200000; ++i) {
		uint32_t p = gheap_alloc(24, 0);

		if (!p) {
			*bad = 1;
			break;
		}
		wr32(p, i);
		if (gheap_size(p) != 24 || rd32(p) != i)
			*bad = 1;
		gheap_free(p);
	}
	plat_atomic_add32(&done, 1);
}

int main(void)
{
	if (!gwin_init())
		return 1;
	uint32_t p = gheap_alloc(24, 0);

	gheap_free(p);
	gheap_threaded();
	p = gheap_alloc(24, 0);
	if (!p)
		return 1;
	wr32(p, 42);
	if (rd32(p) != 42 || gheap_size(p) != 24)
		return 1;
	gheap_free(p);
	puts("ok: threaded heap mode preserves allocated data");

	for (int i = 0; i < 2; ++i)
		if (!plat_thread_start(allocate, &failed[i]))
			return 1;
	uint64_t until = rt_monotonic_ns() + 5000000000ull;

	plat_atomic_add32(&start, 1);
	while (plat_atomic_add32(&done, 0) != 2 && rt_monotonic_ns() < until)
		plat_sleep_ms(1);
	if (plat_atomic_add32(&done, 0) != 2 || failed[0] || failed[1]) {
		puts("FAIL: concurrent heap allocations did not finish intact");
		return 1;
	}
	puts("heap_lock_test: ok");
	return 0;
}
