/* Watermarks for sizing other targets (the wasm port's gate 0): how deep the host stack gets under
 * translated code, how much guest stack the game uses, and how much of the guest window it commits.
 * Only built in with -DRT_WATERMARK (XI_CFLAGS=-DRT_WATERMARK); the stack probe sits on
 * rt_call_indirect, the hottest call in the game. host64 calls watermark_frame at every Present. */
#include "watermark.h"

#if defined(RT_WATERMARK)
#include <pthread.h>
#include <stdint.h>

#include "gwin.h"
#include "plat.h"

static _Thread_local uintptr_t t_top; /* this host thread's stack top */
static _Thread_local uint32_t
	t_esp_hi; /* the guest esp at this thread's first probe */
static volatile uint32_t g_host_max, g_guest_max, g_host_where, g_guest_where;

static uintptr_t stack_top(void)
{
#if defined(__APPLE__)
	return (uintptr_t)pthread_get_stackaddr_np(pthread_self());
#else
	pthread_attr_t a;
	void *lo = 0;
	size_t size = 0;
	if (pthread_getattr_np(pthread_self(), &a) == 0) {
		pthread_attr_getstack(&a, &lo, &size);
		pthread_attr_destroy(&a);
	}
	return (uintptr_t)lo + size;
#endif
}

static int raise_max(volatile uint32_t *max, uint32_t v)
{
	uint32_t old;
	while ((old = *max) < v)
		if (plat_atomic_cas32(max, old, v) == old)
			return 1;
	return 0;
}

void watermark_probe(Guest *g, uint32_t target)
{
	char here;
	if (!t_top)
		t_top = stack_top(), t_esp_hi = g->esp;
	if (raise_max(&g_host_max, (uint32_t)(t_top - (uintptr_t)&here)))
		g_host_where = target;
	if (t_esp_hi > g->esp && raise_max(&g_guest_max, t_esp_hi - g->esp))
		g_guest_where = target;
}

#ifdef FFXI_WII
#if defined(__linux__)
#include <sys/mman.h>
/*
 * Of the committed guest pages, those the game has touched: Linux gives an
 * untouched anonymous page no memory. On a console that backs a page only
 * at its first touch, this is the memory the game needs, where committed
 * is what it asked for.
 */
static uint64_t touched_bytes(uint32_t top)
{
	static unsigned char vec[256];
	uint64_t n = 0;

	for (uint32_t a = 0; a < top; a += sizeof(vec) * 4096u) {
		uint32_t len = top - a < sizeof(vec) * 4096u ?
				       top - a :
				       (uint32_t)sizeof(vec) * 4096u;

		/* A hole in the mapping. */
		if (mincore(GUEST_PTR(a), len, vec) != 0)
			continue;
		for (uint32_t i = 0; i < (len + 4095u) / 4096u; ++i)
			n += (vec[i] & 1) && gwin_is_committed(a + i * 4096u);
	}
	return n * 4096u;
}
#else
static uint64_t touched_bytes(uint32_t top)
{
	(void)top;
	return 0;
}
#endif

#endif
void watermark_frame(void)
{
	static uint64_t last;
	static uint32_t host_said, guest_said;
	static uint64_t peak_said;
	uint64_t now = rt_monotonic_ns();
	if (now - last < 10000000000ull)
		return;
	last = now;
	GwinStats s;
	gwin_stats(&s);
#ifdef FFXI_WII
	/* Measured every line: it moves while the committed figures stand. */
	static uint64_t touched_peak;
	uint64_t touched = touched_bytes(s.top);
	int new_touch = touched > touched_peak + (1u << 20);

	if (touched > touched_peak)
		touched_peak = touched;
	if (g_host_max == host_said && g_guest_max == guest_said &&
	    s.committed_peak == peak_said && !new_touch)
		return;
	host_said = g_host_max, guest_said = g_guest_max,
	peak_said = s.committed_peak;
	rt_log("[recomp] watermark: host stack %u KB (calling %08x), guest stack %u KB (calling %08x); "
	       "guest memory %llu MB committed, peak %llu MB, top %08x; touched %llu MB, peak %llu MB\n",
	       host_said >> 10, g_host_where, guest_said >> 10, g_guest_where,
	       (unsigned long long)(s.committed >> 20),
	       (unsigned long long)(s.committed_peak >> 20), s.top,
	       (unsigned long long)(touched >> 20),
	       (unsigned long long)(touched_peak >> 20));
#else
	if (g_host_max == host_said && g_guest_max == guest_said &&
	    s.committed_peak == peak_said)
		return;
	host_said = g_host_max, guest_said = g_guest_max,
	peak_said = s.committed_peak;
	rt_log("[recomp] watermark: host stack %u KB (calling %08x), guest stack %u KB (calling %08x); "
	       "guest memory %llu MB committed, peak %llu MB, top %08x\n",
	       host_said >> 10, g_host_where, guest_said >> 10, g_guest_where,
	       (unsigned long long)(s.committed >> 20),
	       (unsigned long long)(s.committed_peak >> 20), s.top);
#endif
}
#endif
