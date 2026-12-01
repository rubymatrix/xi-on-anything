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

static RT_TLS GThread *t_self;
static RT_TLS int t_held;
static RT_TLS int t_noyield;

/* --- the guest lock: a FIFO ticket lock with a quantum (bridge.c has the history) ----------- */
static volatile uint32_t g_next_ticket, g_now_serving;
static uint64_t g_acquired_at;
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

void gt_lock(void)
{
	plat_atomic_add32(&rt_lock_contended, 1);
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
		if (spin < 128)
			plat_yield();
		else
			plat_wait32(&g_now_serving, cur);
	}
	plat_atomic_add32(&rt_lock_contended, (uint32_t)-1);
	t_held = 1;
	g_acquired_at = rt_monotonic_ns();
	t_hold_in = NULL, t_hold_in_ns = 0;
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
	plat_atomic_add32(&g_now_serving, 1);
	if (rt_lock_contended)
		plat_wake_all32(&g_now_serving);
}

int gt_holds(void)
{
	return t_held;
}

#ifdef FFXI_WII
int gt_is_game(void)
{
	return t_quantum_ns == GAME_QUANTUM_NS;
}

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
	if (!t_held || t_noyield || !rt_lock_contended || (++t_skip & 3u) ||
	    rt_monotonic_ns() - g_acquired_at <
		    (t_quantum_ns ? t_quantum_ns : QUANTUM_NS))
		return;
	gt_unlock();
	gt_lock();
}

void gt_init(void)
{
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
