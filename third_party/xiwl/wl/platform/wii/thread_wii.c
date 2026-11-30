// SPDX-License-Identifier: MIT
// Wii thread backend: LWP threads, counting semaphores and mutexes behind the
// handles of platform.h, plus the priority table of WlThreadPriority. Only this directory may
// include <ogc/*.h>. Handles are the 32-bit LWP ids by value.
#define _POSIX_C_SOURCE 200809L
#include <ogc/irq.h>
#include <ogc/lwp.h>
#include <ogc/mutex.h>
#include <ogc/cond.h>
#include <ogc/semaphore.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <tuxedo/thread.h>

#include "wl/platform/fpowner.h"
#include "wl/platform/hwcount.h"
#include "wl/platform/platform.h"
#include "wl/platform/posix.h"
#include "wl/platform/wii/sdk_wii.h"

#define MIN_STACK 4096u

// LWP priority numbers (0 idle .. 127 highest), indexed by WlThreadPriority.
static const uint8_t k_lwp_prio[] = {
    32,                 // WL_THREAD_PRIO_IO    below main
    WL_POSIX_PRIO_MIN - WL_POSIX_PRIO_MAIN, // WL_THREAD_PRIO_MAIN  64: the kernel's main (posix.h places pthreads around it)
    80,                 // WL_THREAD_PRIO_NET   above main
    100,                // WL_THREAD_PRIO_AUDIO high
};

// (an LWP number is 127 less the kernel's, which posix.h's numbers are)
_Static_assert(WL_POSIX_PRIO_MAIN == KTHR_MAIN_PRIO && WL_POSIX_PRIO_MIN == KTHR_MIN_PRIO,
               "posix.h's priorities are the kernel's");

static bool g_main_pinned;

// A new thread's start and end around its entry. The start writes its FPSCR when it is to be written
// (wl_fpscr_thread_start_needed): libogc gives every LWP thread FPSCR 0 (tuxedo's KThreadPrepare zeroes
// the thread, and its first FP instruction loads that context), so the default policy (FPSCR 0) needs no
// start of its own and a thread that never computes in floating point never takes the FP unit. "fpni"
// (NI 1) or the counters' per-thread lines (hwcount armed) do. The end gives the FP unit up when the
// thread owns it (wl/platform/fpowner.h: tuxedo's KThreadExit, where the entry returns to, leaves SPRG3
// naming the KThread the join frees; "fpownerold" counts it and leaves it).
typedef struct {
    WlPlatformThreadFn fn;
    void *arg;
    bool fpscr;
} WlThreadStart;
#define START_BYTES 32u
_Static_assert(sizeof(WlThreadStart) <= START_BYTES, "a thread's start fits the stack's top");

static void *thread_start(void *p) {
    const WlThreadStart *start = p;
    WlPlatformThreadFn fn = start->fn;
    void *arg = start->arg;
    if (start->fpscr) {
        (void)wl_fpscr_thread_start();
    }
    void *result = fn(arg);
    wl_fpowner_thread_end((uint32_t)(uintptr_t)fn);
    return result;
}

// The main thread's FPSCR by the policy before main(): libogc's PPCEarlyInit leaves NI 1 there and 0 on
// every other thread (hwcount.h). In this object, which -u wl_platform_wii_gqr_init keeps in every
// program (the GQRs' constructor below).
void wl_platform_wii_fpscr_init(void);
__attribute__((constructor)) void wl_platform_wii_fpscr_init(void) {
    wl_fpscr_main_start();
}

static void reap_detached(void);

bool wl_platform_thread_priorities_real(void) {
    return true;
}

WlResult wl_platform_thread_create(WlPlatformThread *out, WlPlatformThreadFn fn, void *arg,
                                   void *stack, size_t stack_size, WlThreadPriority priority) {
    if (out == NULL || fn == NULL || stack == NULL || ((uintptr_t)stack & 31u) != 0 ||
        stack_size < MIN_STACK || (stack_size & 31u) != 0 ||
        (unsigned)priority >= WL_ARRAY_COUNT(k_lwp_prio)) {
        return WL_ERR_ARG;
    }
    if (!g_main_pinned) {
        // The creating thread is the main thread: make the table authoritative for it.
        LWP_SetThreadPriority(LWP_GetSelf(), k_lwp_prio[WL_THREAD_PRIO_MAIN]);
        g_main_pinned = true;
    }
    reap_detached();
    lwp_t t = 0;
    if (stack_size >= MIN_STACK + START_BYTES) {
        // the thread's FPSCR by the policy before its own code (hwcount.h, wl_fpscr_set_policy) and the FP
        // unit given up after it: its entry and argument in the stack's top 32 bytes, which its frames
        // never reach
        stack_size -= START_BYTES;
        WlThreadStart *start = (WlThreadStart *)((uint8_t *)stack + stack_size);
        start->fn = fn;
        start->arg = arg;
        start->fpscr = wl_fpscr_thread_start_needed();
        fn = thread_start;
        arg = start;
    }
    if (LWP_CreateThread(&t, fn, arg, stack, (u32)stack_size, k_lwp_prio[priority]) < 0) {
        return WL_ERR_FAILED;
    }
    out->id = t;
    return WL_OK;
}

static KThread *kthread_of(lwp_t t);

WlResult wl_platform_thread_join(WlPlatformThread thread, void **out_result) {
    void *ret = NULL;
    if (thread.id != 0 && thread.id != LWP_THREAD_NULL) {
        // (finished first, then the FP unit's owner cleared if it still names the thread, then the join,
        // which returns at once and frees the block: fpowner.h)
        (void)KThreadJoin(kthread_of(thread.id));
        wl_fpowner_reap((uint32_t)(uintptr_t)kthread_of(thread.id));
    }
    if (LWP_JoinThread(thread.id, &ret) < 0) {
        return WL_ERR_STATE;
    }
    if (out_result != NULL) {
        *out_result = ret;
    }
    return WL_OK;
}

void wl_platform_thread_yield(void) {
    LWP_YieldThread();
}

// devkitPPC's sched_yield returns ENOSYS without yielding; the link's --wrap=sched_yield
// (wl_platform's CMake target) sends its callers here.
int __wrap_sched_yield(void);
int __wrap_sched_yield(void) {
    LWP_YieldThread();
    return 0;
}

// GQR6 u8 and GQR7 s16, the program's constants (platform.h, WL_GQR6_U8): set once, before main and
// after libogc's early init zeroed the eight. libogc switches no GQR with the thread and a new LWP
// thread inherits the registers as they are, so no thread needs them set again. The link's
// -u wl_platform_wii_gqr_init (wl_platform's CMake target) keeps this object in every program.
void wl_platform_wii_gqr_init(void);
__attribute__((constructor)) void wl_platform_wii_gqr_init(void) {
    __asm__ volatile("mtspr 918, %0\n\t"
                     "mtspr 919, %1\n\t"
                     "isync"
                     :
                     : "r"(WL_GQR6_U8), "r"(WL_GQR7_S16));
}

WlResult wl_platform_run_on_stack(WlPlatformThreadFn fn, void *arg, void *stack, size_t stack_size,
                                  void **out_result) {
    if (fn == NULL || stack == NULL) {
        return WL_ERR_ARG;
    }
    wl_platform_stack_fill(stack, stack_size);
    WlPlatformThread t;
    WlResult r = wl_platform_thread_create(&t, fn, arg, stack, stack_size, WL_THREAD_PRIO_MAIN);
    if (r != WL_OK) {
        return r;
    }
    return wl_platform_thread_join(t, out_result);
}

void wl_platform_thread_sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL); // libogc blocks only the calling thread (timed LWP sleep)
}

void wl_platform_thread_sleep_us(uint32_t us) {
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}

// ---- The object pools (platform.h) -------------------------------------------------------------
// libogc 3.1's mutexes, condition variables and semaphores come from three pools of 64 slots for the
// whole program (lwpcompat/lwpc_sync.c, lwpc_sem.c), libogc's own drivers' among them; a slot is the
// lowest free one (lwpc_common.h), its id the slot + 1, so an id handed out means every lower one is
// in use too. Each create here is counted and checked against the pool's limit, and the first that
// leaves WL_POOL_WARN or more in use says so before the pool runs out; a full pool's create fails
// with an error that names it.
typedef struct {
    uint32_t ours, peak, refused, limit;
    bool warned;
} PoolState;
static PoolState g_pools[WL_POOL_COUNT];
static const char *const k_pool_names[WL_POOL_COUNT] = {"mutexes", "condition variables", "semaphores"};

static uint32_t pool_limit(WlPlatformPoolKind kind) {
    uint32_t limit = g_pools[kind].limit;
    return limit != 0u && limit < WL_POOL_SLOTS ? limit : WL_POOL_SLOTS;
}

// A create that got no slot (libogc's pool full, or `id` past the limit: the caller gives it back).
static void pool_refused(WlPlatformPoolKind kind) {
    PoolState *p = &g_pools[kind];
    u32 level = IRQ_Disable();
    uint32_t n = ++p->refused;
    IRQ_Restore(level);
    if ((n & (n - 1u)) == 0u) { // (the 1st, 2nd, 4th, ...: a caller that retries does not flood the log)
        WL_LOG_E("os", "libogc's %s are all in use (%u, the limit, of %u; %u of them wl_platform's): a create failed (%u so far)",
                 k_pool_names[kind], (unsigned)pool_limit(kind), (unsigned)WL_POOL_SLOTS, (unsigned)p->ours,
                 (unsigned)n);
    }
}

// A create that got `id`: false (and counted as refused) when it is past the pool's limit.
static bool pool_took(WlPlatformPoolKind kind, uint32_t id) {
    PoolState *p = &g_pools[kind];
    if (id > pool_limit(kind)) {
        pool_refused(kind);
        return false;
    }
    u32 level = IRQ_Disable();
    p->ours++;
    if (id > p->peak) {
        p->peak = id; // (ids 1..id all in use)
    }
    bool warn = id >= WL_POOL_WARN && !p->warned;
    p->warned = p->warned || warn;
    IRQ_Restore(level);
    if (warn) {
        WL_LOG_W("os", "libogc's %s: %u of %u in use (%u of them wl_platform's); a create past %u fails",
                 k_pool_names[kind], (unsigned)id, (unsigned)WL_POOL_SLOTS, (unsigned)p->ours,
                 (unsigned)pool_limit(kind));
    }
    return true;
}

static void pool_gave(WlPlatformPoolKind kind) {
    u32 level = IRQ_Disable();
    if (g_pools[kind].ours != 0u) {
        g_pools[kind].ours--;
    }
    IRQ_Restore(level);
}

// The slots in use now: every free one taken and given back, interrupts off between (no other
// thread can take or give one meanwhile; 64 short calls at most, a few microseconds).
static uint32_t pool_probe(WlPlatformPoolKind kind) {
    u32 ids[WL_POOL_SLOTS];
    uint32_t n = 0;
    u32 level = IRQ_Disable();
    while (n < WL_POOL_SLOTS) {
        s32 r;
        if (kind == WL_POOL_MUTEX) {
            mutex_t m = 0;
            r = LWP_MutexInit(&m, false);
            ids[n] = m;
        } else if (kind == WL_POOL_COND) {
            cond_t c = 0;
            r = LWP_CondInit(&c);
            ids[n] = c;
        } else {
            sem_t s = 0;
            r = LWP_SemInit(&s, 0, 1);
            ids[n] = s;
        }
        if (r < 0) {
            break;
        }
        n++;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (kind == WL_POOL_MUTEX) {
            (void)LWP_MutexDestroy(ids[i]);
        } else if (kind == WL_POOL_COND) {
            (void)LWP_CondDestroy(ids[i]);
        } else {
            (void)LWP_SemDestroy(ids[i]);
        }
    }
    IRQ_Restore(level);
    return WL_POOL_SLOTS - n;
}

void wl_platform_os_pools(WlPlatformPool out[WL_POOL_COUNT]) {
    for (uint32_t k = 0; k < WL_POOL_COUNT; k++) {
        uint32_t used = pool_probe((WlPlatformPoolKind)k);
        PoolState *p = &g_pools[k];
        u32 level = IRQ_Disable();
        if (used > p->peak) {
            p->peak = used;
        }
        out[k].used = used;
        out[k].ours = p->ours;
        out[k].peak = p->peak;
        out[k].limit = pool_limit((WlPlatformPoolKind)k);
        out[k].refused = p->refused;
        IRQ_Restore(level);
    }
}

void wl_platform_os_pool_limit(WlPlatformPoolKind kind, uint32_t limit) {
    if ((unsigned)kind < WL_POOL_COUNT) {
        g_pools[kind].limit = limit <= WL_POOL_SLOTS ? limit : 0u;
    }
}

// libogc 3.1's semaphores (lwpc_sem.c) keep only a count: LWP_SemInit ignores `max` and
// LWP_SemPost counts on without a bound, as the SDK's OSSignalSemaphore does (OS man page
// OSSignalSemaphore: it increments the count). platform.h promises that a post beyond `max` is
// dropped, and its users size their queues by it (the retrace relay's 16, the audio thread's
// slots, the IO thread's queue), so the bound is kept here: each semaphore's `max` by its id
// (libogc hands out ids 1..64), and a post that finds the count at `max` does nothing, the look
// and the post together with interrupts off (a post may come from an interrupt: OS guide 9.7,
// p.57 lists the semaphore's wait, not its signal, among the calls a callback must not make).
// The switch "semnomax" (wl_platform_os_options) lets the count run past `max`, as before.
#define SEM_IDS 64u
static uint32_t g_sem_max[SEM_IDS + 1u];
static volatile uint32_t g_sem_dropped;
static bool g_sem_no_max;

WlResult wl_platform_sem_create(WlPlatformSemaphore *out, uint32_t initial, uint32_t max) {
    if (out == NULL || max == 0 || initial > max) {
        return WL_ERR_ARG;
    }
    sem_t s = 0;
    if (LWP_SemInit(&s, initial, max) < 0) {
        pool_refused(WL_POOL_SEM);
        return WL_ERR_LIMIT;
    }
    if (!pool_took(WL_POOL_SEM, s)) {
        (void)LWP_SemDestroy(s);
        return WL_ERR_LIMIT;
    }
    if (s <= SEM_IDS) {
        g_sem_max[s] = max;
    }
    out->id = s;
    return WL_OK;
}

void wl_platform_sem_post(WlPlatformSemaphore sem) {
    uint32_t max = sem.id <= SEM_IDS && !g_sem_no_max ? g_sem_max[sem.id] : 0u;
    u32 level = IRQ_Disable();
    u32 value = 0;
    if (max != 0u && LWP_SemGetValue(sem.id, &value) == 0 && value >= max) {
        g_sem_dropped = g_sem_dropped + 1u; // at max: dropped
    } else {
        (void)LWP_SemPost(sem.id);
    }
    IRQ_Restore(level);
}

uint32_t wl_platform_sem_dropped(void) {
    return g_sem_dropped;
}

void wl_platform_sem_wait(WlPlatformSemaphore sem) {
    s32 r = LWP_SemWait(sem.id);
    WL_ASSERT(r == 0);
    (void)r;
}

void wl_platform_sem_destroy(WlPlatformSemaphore sem) {
    if (sem.id <= SEM_IDS) {
        g_sem_max[sem.id] = 0u;
    }
    if (LWP_SemDestroy(sem.id) == 0) {
        pool_gave(WL_POOL_SEM);
    }
}

WlResult wl_platform_mutex_create(WlPlatformMutex *out) {
    if (out == NULL) {
        return WL_ERR_ARG;
    }
    mutex_t m = 0;
    if (LWP_MutexInit(&m, false) < 0) {
        pool_refused(WL_POOL_MUTEX);
        return WL_ERR_LIMIT;
    }
    if (!pool_took(WL_POOL_MUTEX, m)) {
        (void)LWP_MutexDestroy(m);
        return WL_ERR_LIMIT;
    }
    wl_sdk_os_mutex_created(m); // (its owner followed: wii/sdk_os.c)
    out->id = m;
    return WL_OK;
}

// (libogc's unlock by a thread that does not hold the mutex spins with interrupts off; the SDK's, and
// wii/sdk_os.c's, skip it: "ogcos" gives libogc's back)
void wl_platform_mutex_lock(WlPlatformMutex mutex) {
    wl_sdk_os_mutex_lock(mutex.id);
}

void wl_platform_mutex_unlock(WlPlatformMutex mutex) {
    wl_sdk_os_mutex_unlock(mutex.id);
}

void wl_platform_mutex_destroy(WlPlatformMutex mutex) {
    if (LWP_MutexDestroy(mutex.id) == 0) {
        pool_gave(WL_POOL_MUTEX);
    }
}

// ---- Detached threads, exit, ids, priorities ------------------------------------------------
// An lwp_t is the bitwise complement of its KThread's address (LWP_JoinThread does
// KThreadJoin((KThread *)~t)), not the address itself.
static KThread *kthread_of(lwp_t t) {
    return (KThread *)(uintptr_t)~t;
}

// An LWP thread's control block (a KThread, which LWP_CreateThread allocates; the lwp_t is its
// address) is freed by LWP_JoinThread. A detached thread is remembered here and joined once it
// has finished, at the next detach or create: no thread waits for it.
#define MAX_DETACHED 64u
static lwp_t g_detached[MAX_DETACHED];

static void reap_detached(void) {
    for (uint32_t i = 0; i < MAX_DETACHED; i++) {
        lwp_t t = g_detached[i];
        if (t != 0 && kthread_of(t)->state == KTHR_STATE_FINISHED) {
            g_detached[i] = 0;
            wl_fpowner_reap((uint32_t)(uintptr_t)kthread_of(t));
            (void)LWP_JoinThread(t, NULL); // finished: returns at once and frees the block
        }
    }
}

WlResult wl_platform_thread_detach(WlPlatformThread thread) {
    if (thread.id == 0 || thread.id == LWP_THREAD_NULL) {
        return WL_ERR_ARG;
    }
    reap_detached();
    for (uint32_t i = 0; i < MAX_DETACHED; i++) {
        if (g_detached[i] == 0) {
            g_detached[i] = thread.id;
            return WL_OK;
        }
    }
    return WL_ERR_LIMIT; // still joinable
}

// FINISHED is set by KThreadExit with interrupts off, after which the thread switches away and never
// runs again (tuxedo/thread.c): its stack is untouched from the moment this reads true.
bool wl_platform_thread_finished(WlPlatformThread thread) {
    if (thread.id == 0 || thread.id == LWP_THREAD_NULL) {
        return false;
    }
    KThread *k = kthread_of(thread.id);
    return *(volatile __typeof__(k->state) *)&k->state == KTHR_STATE_FINISHED;
}

void wl_platform_thread_exit(void *result) {
    wl_fpowner_thread_end(0); // (the FP unit given up: fpowner.h)
    KThreadExit((sptr)(uintptr_t)result);
    for (;;) {
    }
}

uint32_t wl_platform_thread_self_id(void) {
    return LWP_GetSelf();
}

void wl_platform_thread_set_own_priority(WlThreadPriority priority) {
    if ((unsigned)priority < WL_ARRAY_COUNT(k_lwp_prio)) {
        LWP_SetThreadPriority(LWP_GetSelf(), k_lwp_prio[priority]);
    }
}

WlResult wl_platform_thread_set_priority(WlPlatformThread thread, WlThreadPriority priority) {
    if (thread.id == 0 || (unsigned)priority >= WL_ARRAY_COUNT(k_lwp_prio)) {
        return WL_ERR_ARG;
    }
    LWP_SetThreadPriority(thread.id, k_lwp_prio[priority]);
    return WL_OK;
}

// libogc's semaphores have no timed wait (they block on a thread queue without a deadline), so a
// wait with a deadline tries, then sleeps a millisecond and tries again: up to a millisecond late,
// and it may lose a count to an untimed waiter that arrives meanwhile.
bool wl_platform_sem_wait_timeout(WlPlatformSemaphore sem, uint32_t timeout_ms) {
    if (timeout_ms == WL_WAIT_FOREVER) {
        wl_platform_sem_wait(sem);
        return true;
    }
    uint64_t start = wl_platform_time_ms();
    for (;;) {
        u32 value = 0;
        u32 level = IRQ_Disable();
        bool ready = LWP_SemGetValue(sem.id, &value) == 0 && value > 0;
        if (ready) {
            (void)LWP_SemWait(sem.id); // a count is there: does not block
        }
        IRQ_Restore(level);
        if (ready) {
            return true;
        }
        if (wl_platform_time_ms() - start >= timeout_ms) {
            return false;
        }
        wl_platform_thread_sleep_ms(1);
    }
}

WlResult wl_platform_mutex_create_recursive(WlPlatformMutex *out) {
    if (out == NULL) {
        return WL_ERR_ARG;
    }
    mutex_t m = 0;
    if (LWP_MutexInit(&m, true) < 0) {
        pool_refused(WL_POOL_MUTEX);
        return WL_ERR_LIMIT;
    }
    if (!pool_took(WL_POOL_MUTEX, m)) {
        (void)LWP_MutexDestroy(m);
        return WL_ERR_LIMIT;
    }
    wl_sdk_os_mutex_created(m);
    out->id = m;
    return WL_OK;
}

bool wl_platform_mutex_try_lock(WlPlatformMutex mutex) {
    return wl_sdk_os_mutex_try_lock(mutex.id);
}

WlResult wl_platform_cond_create(WlPlatformCond *out) {
    if (out == NULL) {
        return WL_ERR_ARG;
    }
    cond_t c = 0;
    if (LWP_CondInit(&c) < 0) {
        pool_refused(WL_POOL_COND);
        return WL_ERR_LIMIT;
    }
    if (!pool_took(WL_POOL_COND, c)) {
        (void)LWP_CondDestroy(c);
        return WL_ERR_LIMIT;
    }
    out->id = c;
    return WL_OK;
}

void wl_platform_cond_wait(WlPlatformCond cond, WlPlatformMutex mutex) {
    u32 depth;
    if (wl_sdk_os_cond_enter(mutex.id, &depth)) { // (not the owner: returns at once, as the SDK's OSWaitCond)
        (void)LWP_CondWait(cond.id, mutex.id);
        wl_sdk_os_cond_leave(mutex.id, depth);
    }
}

bool wl_platform_cond_wait_timeout(WlPlatformCond cond, WlPlatformMutex mutex, uint32_t timeout_ms) {
    if (timeout_ms == WL_WAIT_FOREVER) {
        wl_platform_cond_wait(cond, mutex);
        return true;
    }
    if (timeout_ms == 0) {
        wl_platform_mutex_unlock(mutex);
        LWP_YieldThread();
        wl_platform_mutex_lock(mutex);
        return false;
    }
    struct timespec rel = {(time_t)(timeout_ms / 1000u), (long)(timeout_ms % 1000u) * 1000000L};
    u32 depth;
    if (!wl_sdk_os_cond_enter(mutex.id, &depth)) {
        return false;
    }
    bool got = LWP_CondTimedWait(cond.id, mutex.id, &rel) == 0;
    wl_sdk_os_cond_leave(mutex.id, depth);
    return got;
}

void wl_platform_cond_signal(WlPlatformCond cond) {
    (void)LWP_CondSignal(cond.id);
}

void wl_platform_cond_broadcast(WlPlatformCond cond) {
    (void)LWP_CondBroadcast(cond.id);
}

void wl_platform_cond_destroy(WlPlatformCond cond) {
    if (LWP_CondDestroy(cond.id) == 0) {
        pool_gave(WL_POOL_COND);
    }
}

// A pthread_t is libogc's thread: the block devkitPPC's pthread_create allocates begins with the
// KThread. A thread that is not one (an id that is not a live thread's) shows as a priority past
// the lowest, or not at all.
WlResult wl_posix_thread_set_priority(pthread_t thread, uint32_t priority) {
    KThread *kernel_thread = (KThread *)(uintptr_t)thread;
    if (priority > WL_POSIX_PRIO_MIN) {
        return WL_ERR_ARG;
    }
    if (kernel_thread == NULL || kernel_thread->prio > KTHR_MIN_PRIO) {
        return WL_ERR_STATE;
    }
    KThreadSetPrio(kernel_thread, (u16)priority);
    return WL_OK;
}

// ---- This layer's switches ---------------------------------------------------------------------
// One empty file in the title's folder per behaviour change of the OS layer (platform.h). The
// memory map's are read here too (mem_wii.c).
void wl_platform_os_options(const char *dir) {
    char flag[WL_FS_PATH_MAX];
    snprintf(flag, sizeof flag, "%s/semnomax", dir != NULL ? dir : "");
    g_sem_no_max = dir != NULL && wl_platform_fs_exists(flag);
    if (g_sem_no_max) {
        WL_LOG_I("os", "semaphores: a post past the maximum counts on (semnomax)");
    }
    wl_platform_mem_options(dir); // (mem_wii.c: "noreserve2", "batwide", "nomiguard")
}
