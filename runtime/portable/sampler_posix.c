/*
 * A 1000 Hz sampling profiler for the calling thread on Linux and macOS:
 * FFXI_SAMPLE=<file>. Writes the same FXSAMPL1 format as sampler_win.c so
 * tools/debug/sample_report.py resolves RVAs directly against `nm` (--base 0
 * on Linux PIE, --base 0x100000000 on macOS).
 *
 * Linux uses a per-thread POSIX timer (CLOCK_THREAD_CPUTIME_ID, or
 * CLOCK_MONOTONIC when FFXI_SAMPLE_WALL=1) targeted at the calling thread via
 * SIGEV_THREAD_ID. macOS and non-glibc hosts fall back to ITIMER_PROF filtered
 * to the calling thread's stack bounds.
 *
 * The SIGPROF handler walks frame pointers strictly inside the active stack
 * and pushes records into a lock-free SPSC ring buffer. A writer thread drains
 * the ring to disk so the signal handler makes no unsafe calls.
 *
 * File: "FXSAMPL1", then records { u32 count; u32 rva[count]; }.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__linux__)
#include <link.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#endif

#include "sampler.h"

#define SAMPLE_DEPTH 24u
#define OUTSIDE 0xFFFFFFFFu
#define RING_WORDS (1u << 18) /* 1 MB: ~10 s of 1000 Hz samples */
#define RING_MASK (RING_WORDS - 1u)

#if defined(__aarch64__)
#define FP_ALIGN 16u
#else
#define FP_ALIGN 8u
#endif

static uintptr_t g_img_base;
static uintptr_t g_exec_lo;
static uintptr_t g_exec_hi;
static uintptr_t g_stack_lo;
static uintptr_t g_stack_hi;

static uint32_t g_ring[RING_WORDS];
static _Atomic uint32_t g_head;
static _Atomic uint32_t g_tail;
static _Atomic int g_stop;

static FILE *g_out;
static pthread_t g_writer;
static int g_started;
static int g_use_itimer;
#if defined(__linux__) && defined(__GLIBC__)
static timer_t g_timer;
static int g_timer_armed;
#endif

static uint32_t addr_rva(uintptr_t a)
{
	if (a >= g_exec_lo && a < g_exec_hi && a - g_img_base <= 0xFFFFFFFEu)
		return (uint32_t)(a - g_img_base);
	return OUTSIDE;
}

#if defined(__linux__)
static int find_exe_cb(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	(void)data;
	if (info->dlpi_name && info->dlpi_name[0] != '\0')
		return 0;
	g_img_base = (uintptr_t)info->dlpi_addr;
	for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
		uintptr_t lo, hi;

		if (info->dlpi_phdr[i].p_type != PT_LOAD ||
		    !(info->dlpi_phdr[i].p_flags & PF_X))
			continue;
		lo = g_img_base + (uintptr_t)info->dlpi_phdr[i].p_vaddr;
		hi = lo + (uintptr_t)info->dlpi_phdr[i].p_memsz;
		if (!g_exec_lo || lo < g_exec_lo)
			g_exec_lo = lo;
		if (hi > g_exec_hi)
			g_exec_hi = hi;
	}
	return 1;
}

static void find_image_bounds(void)
{
	dl_iterate_phdr(find_exe_cb, NULL);
}

static void find_stack_bounds(void)
{
	pthread_attr_t attr;
	void *addr = NULL;
	size_t size = 0;

	if (pthread_getattr_np(pthread_self(), &attr) == 0) {
		if (pthread_attr_getstack(&attr, &addr, &size) == 0 && size) {
			g_stack_lo = (uintptr_t)addr;
			g_stack_hi = g_stack_lo + size;
		}
		pthread_attr_destroy(&attr);
	}
}
#elif defined(__APPLE__)
static void find_image_bounds(void)
{
	const struct mach_header_64 *mh =
		(const struct mach_header_64 *)_dyld_get_image_header(0);
	unsigned long sz = 0;
	const uint8_t *sec;

	if (!mh)
		return;
	g_img_base = (uintptr_t)mh;
	sec = getsectiondata(mh, "__TEXT", "__text", &sz);
	if (sec && sz) {
		g_exec_lo = (uintptr_t)sec;
		g_exec_hi = g_exec_lo + (uintptr_t)sz;
	}
}

static void find_stack_bounds(void)
{
	pthread_t self = pthread_self();
	void *top = pthread_get_stackaddr_np(self);
	size_t size = pthread_get_stacksize_np(self);

	if (top && size) {
		g_stack_hi = (uintptr_t)top;
		g_stack_lo = g_stack_hi - size;
	}
}
#else
static void find_image_bounds(void)
{
}

static void find_stack_bounds(void)
{
}
#endif

static int extract_regs(const void *uc, uintptr_t *pc, uintptr_t *sp,
			uintptr_t *fp, uintptr_t *lr)
{
	const ucontext_t *u = (const ucontext_t *)uc;

	*lr = 0;
#if defined(__linux__) && defined(__x86_64__)
	*pc = (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
	*sp = (uintptr_t)u->uc_mcontext.gregs[REG_RSP];
	*fp = (uintptr_t)u->uc_mcontext.gregs[REG_RBP];
	return 1;
#elif defined(__linux__) && defined(__aarch64__)
	*pc = (uintptr_t)u->uc_mcontext.pc;
	*sp = (uintptr_t)u->uc_mcontext.sp;
	*fp = (uintptr_t)u->uc_mcontext.regs[29];
	*lr = (uintptr_t)u->uc_mcontext.regs[30];
	return 1;
#elif defined(__APPLE__) && defined(__aarch64__)
	*pc = (uintptr_t)u->uc_mcontext->__ss.__pc;
	*sp = (uintptr_t)u->uc_mcontext->__ss.__sp;
	*fp = (uintptr_t)u->uc_mcontext->__ss.__fp;
	*lr = (uintptr_t)u->uc_mcontext->__ss.__lr;
	return 1;
#elif defined(__APPLE__) && defined(__x86_64__)
	*pc = (uintptr_t)u->uc_mcontext->__ss.__rip;
	*sp = (uintptr_t)u->uc_mcontext->__ss.__rsp;
	*fp = (uintptr_t)u->uc_mcontext->__ss.__rbp;
	return 1;
#else
	(void)u;
	*pc = *sp = *fp = 0;
	return 0;
#endif
}

static void sampler_sigprof(int sig, siginfo_t *si, void *uc)
{
	uintptr_t pc = 0, sp = 0, fp = 0, lr = 0;
	uint32_t frames[SAMPLE_DEPTH];
	uint32_t n = 0;

	(void)sig;
	(void)si;
	if (!uc || !extract_regs(uc, &pc, &sp, &fp, &lr))
		return;
	if (g_stack_hi && (sp < g_stack_lo || sp >= g_stack_hi))
		return;

	frames[n++] = addr_rva(pc);
	if (lr && n < SAMPLE_DEPTH)
		frames[n++] = addr_rva(lr - 1u);

	while (n < SAMPLE_DEPTH && g_stack_hi && fp >= sp &&
	       fp + 2u * sizeof(uintptr_t) <= g_stack_hi &&
	       !(fp & (FP_ALIGN - 1u))) {
		const uintptr_t *rec = (const uintptr_t *)fp;
		uintptr_t next = rec[0];
		uintptr_t ret = rec[1];
		uint32_t a;

		if (!ret)
			break;
		a = addr_rva(ret - 1u);
		if (!(lr && n == 2 && a == frames[1]))
			frames[n++] = a;
		if (next <= fp)
			break;
		fp = next;
	}

	uint32_t need = 1u + n;
	uint32_t head = atomic_load_explicit(&g_head, memory_order_relaxed);
	uint32_t tail = atomic_load_explicit(&g_tail, memory_order_acquire);

	if ((uint32_t)(head - tail) + need > RING_WORDS)
		return;

	g_ring[head & RING_MASK] = n;
	for (uint32_t i = 0; i < n; ++i)
		g_ring[(head + 1u + i) & RING_MASK] = frames[i];
	atomic_store_explicit(&g_head, head + need, memory_order_release);
}

static size_t sampler_drain(void)
{
	uint32_t tail = atomic_load_explicit(&g_tail, memory_order_relaxed);
	uint32_t head = atomic_load_explicit(&g_head, memory_order_acquire);
	uint32_t avail = (uint32_t)(head - tail);
	uint32_t pos = tail & RING_MASK;
	uint32_t first;

	if (!avail)
		return 0;
	first = RING_WORDS - pos;
	if (first > avail)
		first = avail;
	fwrite(&g_ring[pos], sizeof(uint32_t), first, g_out);
	if (avail > first)
		fwrite(&g_ring[0], sizeof(uint32_t), avail - first, g_out);
	atomic_store_explicit(&g_tail, tail + avail, memory_order_release);
	return avail;
}

static void *sampler_writer(void *unused)
{
	unsigned int ticks = 0;
	size_t pending = 0;

	(void)unused;
	while (!atomic_load_explicit(&g_stop, memory_order_acquire)) {
		struct timespec ts = { 0, 50000000L }; /* 50 ms */

		while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
			;
		pending += sampler_drain();
		if (++ticks >= 4 && pending) {
			fflush(g_out);
			pending = 0;
			ticks = 0;
		}
	}
	sampler_drain();
	fflush(g_out);
	fclose(g_out);
	g_out = NULL;
	return NULL;
}

static void sampler_stop(void)
{
	struct sigaction sa;

	if (!g_started)
		return;
	g_started = 0;
#if defined(__linux__) && defined(__GLIBC__)
	if (g_timer_armed) {
		timer_delete(g_timer);
		g_timer_armed = 0;
	}
#endif
	if (g_use_itimer) {
		struct itimerval off;

		memset(&off, 0, sizeof(off));
		setitimer(ITIMER_PROF, &off, NULL);
		g_use_itimer = 0;
	}
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPROF, &sa, NULL);

	atomic_store_explicit(&g_stop, 1, memory_order_release);
	pthread_join(g_writer, NULL);
}

static int arm_timer(void)
{
#if defined(__linux__) && defined(__GLIBC__)
	struct sigevent sev;
	struct itimerspec its;
	const char *wall = getenv("FFXI_SAMPLE_WALL");
	clockid_t clk = (wall && *wall && *wall != '0') ?
				CLOCK_MONOTONIC :
				CLOCK_THREAD_CPUTIME_ID;

	memset(&sev, 0, sizeof(sev));
	sev.sigev_notify = SIGEV_THREAD_ID;
	sev.sigev_signo = SIGPROF;
	sev._sigev_un._tid = (pid_t)syscall(SYS_gettid);
	if (timer_create(clk, &sev, &g_timer) == 0) {
		its.it_interval.tv_sec = 0;
		its.it_interval.tv_nsec = 1000000L; /* 1 ms */
		its.it_value = its.it_interval;
		if (timer_settime(g_timer, 0, &its, NULL) == 0) {
			g_timer_armed = 1;
			return 1;
		}
		timer_delete(g_timer);
	}
#endif
	struct itimerval it;

	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = 1000;
	it.it_value = it.it_interval;
	if (setitimer(ITIMER_PROF, &it, NULL) != 0)
		return 0;
	g_use_itimer = 1;
	return 1;
}

int sampler_start(const char *path)
{
	struct sigaction sa;
	sigset_t mask, old;

	if (g_started)
		return 1;
	g_out = fopen(path, "wb");
	if (!g_out)
		return 0;
	if (fwrite("FXSAMPL1", 1, 8, g_out) != 8 || fflush(g_out) != 0) {
		fclose(g_out);
		g_out = NULL;
		return 0;
	}

	find_image_bounds();
	find_stack_bounds();
	atomic_store_explicit(&g_head, 0, memory_order_relaxed);
	atomic_store_explicit(&g_tail, 0, memory_order_relaxed);
	atomic_store_explicit(&g_stop, 0, memory_order_relaxed);

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = sampler_sigprof;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGPROF, &sa, NULL) != 0) {
		fclose(g_out);
		g_out = NULL;
		return 0;
	}

	/* Keep SIGPROF masked in the writer thread. */
	sigemptyset(&mask);
	sigaddset(&mask, SIGPROF);
	pthread_sigmask(SIG_BLOCK, &mask, &old);
	if (pthread_create(&g_writer, NULL, sampler_writer, NULL) != 0) {
		pthread_sigmask(SIG_SETMASK, &old, NULL);
		fclose(g_out);
		g_out = NULL;
		return 0;
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);

	if (!arm_timer()) {
		atomic_store_explicit(&g_stop, 1, memory_order_release);
		pthread_join(g_writer, NULL);
		return 0;
	}
	g_started = 1;
	atexit(sampler_stop);
	return 1;
}
