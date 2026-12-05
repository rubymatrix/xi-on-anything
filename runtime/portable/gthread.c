/* Guest threads, the guest lock, host->guest calls. See gthread.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gthread.h"
#include "gwin.h"
#ifdef FFXI_WII
#include "memsites.h"
#endif
#include "plat.h"
#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#endif

static RT_TLS GThread *t_self;
static RT_TLS int t_held;
static RT_TLS int t_noyield;

/* --- the guest lock, with a quantum (bridge.c has the history) --- */
#if defined(_MSC_VER)
#define GT_ALIGN64 __declspec(align(64))
#else
#define GT_ALIGN64 __attribute__((aligned(64)))
#endif

static GT_ALIGN64 volatile uint32_t g_next_ticket;
static GT_ALIGN64 volatile uint32_t g_now_serving;
/*
 * Unless lock_fifo, a free lock goes to whichever waiter is running, not to
 * the next ticket. With tickets, one sleeping waiter whose turn came held up
 * every thread behind it, the game's too, until the scheduler woke it. g_word
 * is 1 while held. g_seq counts contended releases and acquires, for waiters
 * to sleep on. Each hot word sits on its own cache line to avoid false
 * sharing.
 */
static GT_ALIGN64 uint32_t g_word;
static GT_ALIGN64 uint32_t g_seq;
static GT_ALIGN64 uint32_t g_game_wants;
static GT_ALIGN64 uint32_t g_hungry;
static GT_ALIGN64 uint64_t g_acquired_at;

static inline uint32_t load32_sc(const volatile uint32_t *p)
{
#ifdef _MSC_VER
#if defined(_M_ARM64)
	return (uint32_t)__ldar32((const volatile unsigned __int32 *)p);
#else
	_ReadWriteBarrier();
	return (uint32_t)__iso_volatile_load32((const volatile int *)p);
#endif
#else
	return __atomic_load_n(p, __ATOMIC_SEQ_CST);
#endif
}
/*
 * How long a thread keeps the lock while others wait. The game thread (the one
 * that called gt_init, which runs GameStart) keeps it longest. Each time it
 * yields it waits out every other waiting thread's turn. On slow cores (an Xbox
 * One's), equal turns cost it 15% of its time.
 */
#define QUANTUM_NS 1000000ull
#define GAME_QUANTUM_NS 8000000ull
static RT_TLS uint64_t t_quantum_ns;

static RT_TLS uint64_t t_wait_ns; /* gt_wait_ns */
static RT_TLS const char *
	t_hold_in; /* this thread's longest shim since it took the lock (gt_note_shim) */
static RT_TLS uint64_t t_hold_in_ns;
static GtHold g_long_hold; /* gt_take_long_hold */
static uint32_t g_watch_tid;

void gt_watch(uint32_t tid)
{
	g_watch_tid = tid;
}

uint64_t gt_wait_ns(void)
{
	return t_wait_ns;
}

/*
 * FFXI_LOCK_FIFO=1 keeps strict ticket order. The Wii and the Switch keep it
 * always: their schedulers run a thread until it waits, and the order was
 * tuned there.
 */
static int lock_fifo(void)
{
#if defined(FFXI_WII) || defined(__SWITCH__)
	return 1;
#else
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_LOCK_FIFO");

		on = e && *e && strcmp(e, "0");
	}
	return on;
#endif
}

/*
 * A waiter spins a little before it sleeps on the lock, since the handover is
 * often quick and a sleeper wakes late. It spins on the CPU, not through the
 * scheduler: a yield can give the core away for a whole time slice. On the
 * Wii's one core only a yield lets the holder run. FFXI_LOCK_YIELD=1 yields
 * everywhere, as before.
 */
int gt_spin_yields(void)
{
#ifdef FFXI_WII
	return 1;
#else
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("FFXI_LOCK_YIELD");

		on = e && *e && strcmp(e, "0");
	}
	return on;
#endif
}

/*
 * FFXI_GT_HOLD_LOG=1: when the game thread waits over 5 ms for the lock, log
 * the longest hold by another thread meanwhile: who, how long, the shim it was
 * last in and the caller of gt_lock and gt_unlock as it took and let go.
 */
int gt_hold_log;
#ifdef _MSC_VER
#define GT_CALLER() _ReturnAddress()
#else
#define GT_CALLER() __builtin_return_address(0)
#endif
static RT_TLS const char *t_shim; /* the last shim this thread entered */
static uint32_t g_hold_tid; /* the holder's, under the lock */
static const char *g_hold_shim;
static void *g_hold_ra;
static uint32_t g_game_waits; /* 1 while it waits (plat_atomic_*) */
static struct {
	uint64_t ns, all;
	uint32_t tid, n;
	const char *shim_take, *shim_drop;
	void *ra_take, *ra_drop;
} g_worst; /* under the lock */

void gt_shim_in(const char *name)
{
	t_shim = name;
}

/* A code address as name+offset, or the image's name and offset. */
static void hold_where(void *ra, char *out, size_t n)
{
#if defined(__APPLE__) || defined(__linux__)
	Dl_info d;

	if (ra && dladdr(ra, &d) && d.dli_sname)
		snprintf(out, n, "%s+0x%lx", d.dli_sname,
			 (unsigned long)((char *)ra - (char *)d.dli_saddr));
	else if (ra && dladdr(ra, &d) && d.dli_fname)
		snprintf(out, n, "%s+0x%lx",
			 strrchr(d.dli_fname, '/') ?
				 strrchr(d.dli_fname, '/') + 1 :
				 d.dli_fname,
			 (unsigned long)((char *)ra - (char *)d.dli_fbase));
	else
#endif
		snprintf(out, n, "%p", ra);
}

static void hold_log(uint64_t waited)
{
	char take[160], drop[160];

	hold_where(g_worst.ra_take, take, sizeof(take));
	hold_where(g_worst.ra_drop, drop, sizeof(drop));
	if (!g_worst.n) {
		rt_log("[gthold] game thread waited %.1f ms for the guest lock; no other thread's hold ended meanwhile\n",
		       (double)waited * 1e-6);
		return;
	}
	rt_log("[gthold] game thread waited %.1f ms for the guest lock; %u holds by other threads, %.1f ms in all; longest: thread %u held %.1f ms, took it in shim %s from %s, let go in shim %s from %s\n",
	       (double)waited * 1e-6, g_worst.n, (double)g_worst.all * 1e-6,
	       g_worst.tid, (double)g_worst.ns * 1e-6,
	       g_worst.shim_take ? g_worst.shim_take : "-", take,
	       g_worst.shim_drop ? g_worst.shim_drop : "-", drop);
}

static void fifo_lock(void)
{
	uint32_t t = plat_atomic_add32(&g_next_ticket, 1);
	uint64_t w0 = 0;
	for (unsigned spin = 0;; ++spin) {
		uint32_t cur = g_now_serving;
		if (cur == t) {
			if (w0)
				t_wait_ns += rt_monotonic_ns() - w0;
			break;
		}
		if (!w0)
			w0 = rt_monotonic_ns();
		if (spin < 128 && gt_spin_yields())
			plat_yield();
		else if (spin < 256 && !gt_spin_yields())
			plat_pause();
		else
			plat_wait32(&g_now_serving, cur);
	}
}

/*
 * A waiter that has waited this long is hungry. While any thread is, only
 * hungry ones take the lock, so the game thread's priority cannot shut the
 * others out.
 */
#define HUNGRY_NS 2000000ull

static void bar_lock(int game)
{
	uint64_t w0 = 0;
	int hungry = 0;

	if (game)
		plat_atomic_add32(&g_game_wants, 1);
	for (unsigned int spin = 0;; ++spin) {
		uint32_t seq = load32_sc(&g_seq);
		int may;

		/* The game thread first, unless a thread is hungry. */
		if (hungry)
			may = 1;
		else if (plat_load32(&g_hungry))
			may = 0;
		else
			may = game || !plat_load32(&g_game_wants);
		if (may && !load32_sc(&g_word) &&
		    !plat_atomic_cas32(&g_word, 0, 1))
			break;
		uint64_t now = rt_monotonic_ns();

		if (!w0)
			w0 = now;
		if (!hungry && now - w0 > HUNGRY_NS) {
			hungry = 1;
			plat_atomic_add32(&g_hungry, 1);
		}
		if (spin < 128 && gt_spin_yields())
			plat_yield();
		else if (spin < 256 && !gt_spin_yields())
			plat_pause();
		else
			plat_wait32_ms(&g_seq, seq, 1);
	}
	plat_atomic_add32(&g_seq, 1);
	if (hungry)
		plat_atomic_add32(&g_hungry, (uint32_t)-1);
	if (game)
		plat_atomic_add32(&g_game_wants, (uint32_t)-1);
	if (w0)
		t_wait_ns += rt_monotonic_ns() - w0;
}

void gt_lock(void)
{
	const int is_game = t_quantum_ns == GAME_QUANTUM_NS;
	const int fifo = lock_fifo();

	/*
	 * Uncontended fast path: when no thread is in bar_lock, g_hungry and
	 * g_game_wants are both zero, so a single CAS takes the lock without
	 * dirtying rt_lock_contended or g_seq.
	 */
	if (!fifo && !gt_hold_log && !load32_sc(&rt_lock_contended) &&
	    !plat_load32(&g_word) && !plat_atomic_cas32(&g_word, 0, 1)) {
		t_held = 1;
		g_acquired_at = rt_monotonic_ns();
		t_hold_in = NULL;
		t_hold_in_ns = 0;
		return;
	}

	int game = gt_hold_log && is_game;
	uint64_t g0 = game ? rt_monotonic_ns() : 0;

	if (game)
		plat_atomic_add32(&g_game_waits, 1);
	plat_atomic_add32(&rt_lock_contended, 1);
	if (fifo)
		fifo_lock();
	else
		bar_lock(is_game);
	plat_atomic_add32(&rt_lock_contended, (uint32_t)-1);
	t_held = 1;
	g_acquired_at = rt_monotonic_ns();
	t_hold_in = NULL;
	t_hold_in_ns = 0;
	if (!gt_hold_log)
		return;
	g_hold_tid = plat_thread_id();
	g_hold_shim = t_shim;
	g_hold_ra = GT_CALLER();
	if (game) {
		plat_atomic_add32(&g_game_waits, (uint32_t)-1);
		if (g_acquired_at - g0 > 5000000ull)
			hold_log(g_acquired_at - g0);
		memset(&g_worst, 0, sizeof(g_worst));
	}
}

void gt_note_shim(const char *name, uint64_t ns)
{
	if (t_held && ns > t_hold_in_ns)
		t_hold_in_ns = ns, t_hold_in = name;
}

void gt_take_long_hold(GtHold *h)
{
	*h = g_long_hold;
	g_long_hold.ns = 0;
}

void gt_unlock(void)
{
	if (gt_hold_log && plat_atomic_add32(&g_game_waits, 0) &&
	    t_quantum_ns != GAME_QUANTUM_NS) {
		uint64_t held = rt_monotonic_ns() - g_acquired_at;

		g_worst.n++;
		g_worst.all += held;
		if (g_worst.n == 1 || held > g_worst.ns) {
			g_worst.ns = held;
			g_worst.tid = g_hold_tid;
			g_worst.shim_take = g_hold_shim;
			g_worst.ra_take = g_hold_ra;
			g_worst.shim_drop = t_shim;
			g_worst.ra_drop = GT_CALLER();
		}
	}
	if (g_watch_tid) {
		/* the longest hold by a thread other than the watched one (the game's), and the shim it spent longest in */
		uint64_t held = rt_monotonic_ns() - g_acquired_at;
		if (held > g_long_hold.ns && plat_thread_id() != g_watch_tid)
			g_long_hold.ns = held,
			g_long_hold.tid = plat_thread_id(),
			g_long_hold.in = t_hold_in,
			g_long_hold.in_ns = t_hold_in_ns;
	}
	t_held = 0;
	if (!lock_fifo()) {
		plat_atomic_cas32(&g_word, 1, 0);
		if (load32_sc(&rt_lock_contended)) {
			plat_atomic_add32(&g_seq, 1);
			plat_wake_all32(&g_seq);
		}
		return;
	}
	plat_atomic_add32(&g_now_serving, 1);
	if (load32_sc(&rt_lock_contended))
		plat_wake_all32(&g_now_serving);
}

int gt_holds(void)
{
	return t_held;
}

int gt_is_game(void)
{
	return t_quantum_ns == GAME_QUANTUM_NS;
}

#ifdef FFXI_WII

/* Only the game thread writes these. 32-bit, so a reader sees whole values. */
static uint32_t g_game_sleeps, g_game_slept_us, g_game_lock_us;

void gt_game_sleep_note(uint64_t slept_ns, uint64_t lock_ns)
{
	__atomic_add_fetch(&g_game_sleeps, 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_game_slept_us, (uint32_t)(slept_ns / 1000u),
			   __ATOMIC_RELAXED);
	__atomic_add_fetch(&g_game_lock_us, (uint32_t)(lock_ns / 1000u),
			   __ATOMIC_RELAXED);
}

void gt_game_sleep_stats(uint32_t *calls, uint32_t *slept_us, uint32_t *lock_us)
{
	*calls = __atomic_load_n(&g_game_sleeps, __ATOMIC_RELAXED);
	*slept_us = __atomic_load_n(&g_game_slept_us, __ATOMIC_RELAXED);
	*lock_us = __atomic_load_n(&g_game_lock_us, __ATOMIC_RELAXED);
}

#endif
void gt_noyield(int on)
{
	t_noyield += on ? 1 : -1;
}

void gt_save(GtSaved *s)
{
	s->t = t_self;
	if (t_self)
		s->g = t_self->g, s->seh = rd32(t_self->teb);
	s->held = t_held;
	s->noyield = t_noyield;
}

void gt_restore(const GtSaved *s)
{
	if (s->t && s->t == t_self)
		t_self->g = s->g, wr32(t_self->teb, s->seh);
	t_noyield = s->noyield;
	if (t_held && !s->held)
		gt_unlock();
	else if (!t_held && s->held)
		gt_lock();
}

/*
 * Called from loop back edges while another thread waits, one in
 * RT_SAFEPOINT_EVERY of a function's. The clock is read only every 4th call.
 * Reading it every time cost 8% of the game thread where the clock is slow (a
 * virtual machine's QueryPerformanceCounter), and 256 back edges are far
 * shorter than the quantum.
 */
static void yield_if_due(void)
{
	static RT_TLS unsigned t_skip;
	if (!t_held || t_noyield || !load32_sc(&rt_lock_contended) ||
	    (++t_skip & 3u) ||
	    rt_monotonic_ns() - g_acquired_at <
		    (t_quantum_ns ? t_quantum_ns : QUANTUM_NS))
		return;
	uint32_t seq = load32_sc(&g_seq);

	gt_unlock();
	/*
	 * Without tickets this thread would take the lock straight back. Wait
	 * until a waiter takes it, or a millisecond goes by.
	 */
	if (!lock_fifo()) {
		uint64_t t0 = rt_monotonic_ns();

		for (unsigned int spin = 0; load32_sc(&rt_lock_contended) &&
					    load32_sc(&g_seq) - seq < 2;
		     ++spin) {
			if (rt_monotonic_ns() - t0 > 1000000ull)
				break;
			if (spin < 256)
				plat_pause();
			else
				plat_wait32_ms(&g_seq, load32_sc(&g_seq), 1);
		}
	}
	gt_lock();
}

void gt_init(void)
{
	const char *e = getenv("FFXI_GT_HOLD_LOG");

	gt_hold_log = e && *e && strcmp(e, "0");
	(void)lock_fifo();
	(void)gt_spin_yields();
	t_quantum_ns = GAME_QUANTUM_NS;
	rt_set_yield(yield_if_due);
}

/* --- threads ----------------------------------------------------------------------------------- */

GThread *gt_self(void)
{
	if (t_self)
		return t_self;
	GThread *t = (GThread *)calloc(1, sizeof *t);
#ifdef FFXI_WII
	memsites_label("guest thread stacks and TEBs");
#endif
	uint32_t stack = gwin_alloc(GT_STACK_SIZE);
	uint32_t teb = gheap_alloc(0x1000, 1);
#ifdef FFXI_WII
	memsites_label(NULL);
#endif
	if (!t || !stack || !teb) {
		rt_log("[recomp] out of memory creating a guest thread\n");
		fflush(NULL);
		abort();
	}
	t->stack_lo = stack;
	t->stack_hi = stack + GT_STACK_SIZE;
	t->teb = teb;
	t->tid = plat_thread_id();
	wr32(teb + 0x00, 0xFFFFFFFFu); /* SEH chain: empty */
	wr32(teb + 0x04, t->stack_hi); /* stack base */
	wr32(teb + 0x08, t->stack_lo); /* stack limit */
	wr32(teb + 0x18, teb); /* self */
	wr32(teb + 0x20, 0x1000); /* process id, as the guest sees it */
	wr32(teb + 0x24, t->tid); /* thread id */
	t->g.esp = t->stack_hi - 64;
	t->g.fs_base = teb;
	t->g.fcw =
		0x027F; /* the Win32 default: 53-bit precision, round to nearest, all masked */
	t_self = t;
	return t;
}

void gt_exit_self(void)
{
	GThread *t = t_self;
	if (!t)
		return;
	int took = !t_held;
	if (took)
		gt_lock();
	gwin_release(t->stack_lo);
	gheap_free(t->teb);
	t_self = NULL;
	free(t);
	if (took)
		gt_unlock();
}

void gt_set_error(uint32_t e)
{
	wr32(gt_self()->teb + 0x34, e);
}

uint32_t gt_get_error(void)
{
	return rd32(gt_self()->teb + 0x34);
}

/* --- host -> guest ----------------------------------------------------------------------------- */

static uint32_t call(uint32_t fn, int regs, uint32_t ecx, uint32_t edx,
		     unsigned nargs, const uint32_t *args, uint32_t *edx_out,
		     double *st0_out);

uint32_t guest_call(uint32_t fn, unsigned nargs, const uint32_t *args)
{
	return call(fn, 0, 0, 0, nargs, args, NULL, NULL);
}

uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned nargs,
			const uint32_t *args)
{
	return call(fn, 1, self, 0, nargs, args, NULL, NULL);
}

uint32_t guest_call_full(uint32_t fn, int regs, uint32_t ecx, uint32_t edx,
			 unsigned nargs, const uint32_t *args,
			 uint32_t *edx_out, double *st0_out)
{
	return call(fn, regs, ecx, edx, nargs, args, edx_out, st0_out);
}

static uint32_t call(uint32_t fn, int regs, uint32_t ecx, uint32_t edx,
		     unsigned nargs, const uint32_t *args, uint32_t *edx_out,
		     double *st0_out)
{
	int took = !t_held;
	if (took)
		gt_lock();
	GThread *t = gt_self();
	Guest *g = &t->g;
	/* A call nested inside a shim (a window procedure, say) builds below the suspended call's
     * stack pointer; the whole Guest is restored afterwards except the x87 control word, which
     * is per-thread state the callee may legitimately change. */
	Guest saved = *g;
	uint32_t sp = g->esp - 4u * nargs;
	for (unsigned i = 0; i < nargs; ++i)
		wr32(sp + 4u * i, args[i]);
	sp -= 4;
	wr32(sp,
	     0xFEEDF00Du); /* return address: never used, the translation returns to us */
	g->esp = sp;
	g->df = 0;
	if (regs >= 1)
		g->ecx = ecx;
	if (regs >= 2)
		g->edx = edx;
	/* any guest function pointer: a translation, or a thunk to a shim (a method of our own gamecore
     * object, say) - exactly as guest code's own indirect calls resolve */
	rt_call_indirect(g, fn);
	uint32_t eax = g->eax;
	if (edx_out)
		*edx_out = g->edx;
	if (st0_out)
		*st0_out = g->st[g->top & 7u];
	uint16_t fcw = g->fcw;
	*g = saved;
	g->fcw = fcw;
	if (took)
		gt_unlock();
	return eax;
}
