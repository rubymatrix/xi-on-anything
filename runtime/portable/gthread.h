/*
 * Guest threads, the guest lock, and host calls into guest code (R3).
 *
 * The portable counterpart of runtime/win32/bridge.c. There, guest stacks and
 * TEBs are host memory and the host reaches guest code through patched entry
 * stubs. Here both live in the guest window, and the host calls a translation
 * directly (guest_call). The guest lock goes to a running waiter, the game
 * thread first (FFXI_LOCK_FIFO=1: in ticket order, as measured on Windows),
 * with a quantum, and is released around calls that may block. On arm64 the
 * hand-off also gives the guest x86's memory ordering.
 */
#pragma once

#include "runtime.h"

#define GT_TLS_SLOTS 64u
#define GT_STACK_SIZE (4u << 20)

typedef struct GThread {
	Guest g; /* first: a Guest* is a GThread* */
	uint32_t stack_lo, stack_hi, teb;
	uint32_t tid;
	uint32_t tls[GT_TLS_SLOTS];
} GThread;

/* This thread's guest state, created on first use (the caller holds the guest lock). */
GThread *gt_self(void);
/* Frees this thread's guest state; its host thread is about to end. */
void gt_exit_self(void);

/* The guest lock. gt_lock/gt_unlock bracket a shim's blocking section (Sleep, waits, I/O). */
void gt_init(void);
void gt_lock(void);
void gt_unlock(void);
int gt_holds(void);
#ifdef FFXI_WII
/* Whether this is the game's thread (the one that called gt_init). */
int gt_is_game(void);
/*
 * The game thread's Sleep calls since the start, in microseconds asleep and
 * waiting for the guest lock after. 32-bit: read differences. The loading
 * join polls Sleep(1), so this is where its time goes.
 */
void gt_game_sleep_note(uint64_t slept_ns, uint64_t lock_ns);
void gt_game_sleep_stats(uint32_t *calls, uint32_t *slept_us,
			 uint32_t *lock_us);
#endif
uint64_t
gt_wait_ns(void); /* the calling thread's time waiting in gt_lock, all along */
/* 1 when lock waits spin through the scheduler (FFXI_LOCK_YIELD, the Wii) */
int gt_spin_yields(void);
/* FFXI_GT_HOLD_LOG: on, shims are named to the lock as they start */
extern int gt_hold_log;
void gt_shim_in(const char *name);
/* Who kept the game thread waiting (FFXI_PROFILE's long frames, thunk.c): with a thread watched, the longest any other
 * thread held the lock since the last take, and the shim it spent longest in meanwhile (thunk_dispatch notes them) */
typedef struct GtHold {
	uint64_t ns, in_ns;
	uint32_t tid;
	const char *in;
} GtHold;
void gt_watch(uint32_t tid);
void gt_note_shim(const char *name, uint64_t ns);
void gt_take_long_hold(GtHold *h);
/* Nesting: while on, this thread keeps the lock at safepoints (translated loops don't hand it to
 * another guest thread). For host code that must not be re-entered from another thread while it
 * calls into the guest (the addon host's Lua states). Blocking shims still release the lock. */
void gt_noyield(int on);

/* This thread's guest registers, SEH chain head, lock and no-yield count, for a host guard around code
 * that calls into the guest (the addon host's): a fault inside a guest call jumps past that call's own
 * restore, and the guest code the host interrupted would resume with the abandoned callee's esp, ebx,
 * esi, edi, ebp and x87 stack, and fs:[0] naming an SEH frame on the stack it gave up. gt_restore puts
 * back what gt_save took. Other guest memory the callee wrote stays written. */
typedef struct GtSaved {
	GThread *t; /* none yet: nothing to restore */
	Guest g;
	uint32_t seh; /* the TEB's fs:[0] */
	int held, noyield;
} GtSaved;
void gt_save(GtSaved *s);
void gt_restore(const GtSaved *s);

/* Win32 last-error of the current guest thread (the TEB's LastErrorValue, fs:[0x34]). */
void gt_set_error(uint32_t e);
uint32_t gt_get_error(void);

/* Calls a guest function pointer (translated code, or a thunk to a shim) with 32-bit arguments (pushed right to left,
 * so args[0] is the first parameter), stdcall or cdecl alike; returns eax. Takes the guest lock
 * if this thread does not hold it. */
uint32_t guest_call(uint32_t fn, unsigned nargs, const uint32_t *args);
/* The same for a C++ method (thiscall): self in ecx. */
uint32_t guest_thiscall(uint32_t fn, uint32_t self, unsigned nargs,
			const uint32_t *args);
/* The general form: regs 0 (cdecl, stdcall), 1 (thiscall: ecx), 2 (fastcall: ecx, edx); what the
 * callee left in edx (64-bit results) and at the top of the x87 stack (float results) comes back
 * too when asked for. */
uint32_t guest_call_full(uint32_t fn, int regs, uint32_t ecx, uint32_t edx,
			 unsigned nargs, const uint32_t *args,
			 uint32_t *edx_out, double *st0_out);
