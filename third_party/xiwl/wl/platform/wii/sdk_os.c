// SPDX-License-Identifier: MIT
// OS calls whose libogc version differs from the SDK's in what the console does (sdk_wii.h).
//
// libogc 3.1.0's mutexes are tuxedo's KMutex behind 64 numbered slots (libogc/lwpcompat/lwpc_sync.c). Its
// KMutexUnlock and KCondVarWait, called by a thread that does not hold the mutex, loop for ever with interrupts
// off (tuxedo/sync.c): no retrace, no audio, no alarm, no log: a silent freeze. A contended KMutexLock in
// interrupt context queues the interrupted thread and returns without the mutex (KThreadSwitchTo only notes the
// next thread there), so that lock's unlock is such an unlock. The SDK's OSUnlockMutex and OSWaitCond do nothing
// for a caller that is not the owner (Dolphin SDK os/OSMutex.c; RVL SDK man os/Mutex), and an interrupt handler
// takes no mutex. Here every mutex of wl_platform's is followed by its owner, so such an unlock is skipped and
// counted instead, and a lock in interrupt context only tries.
//
// libogc's LWP_SemPost also ignores the semaphore's max (libogc/lwpcompat/lwpc_sem.c); wl_platform promises
// posts beyond it are dropped (the host's are), so the max is kept here.
#include <ogc/mutex.h>
#include <ogc/semaphore.h>
#include <tuxedo/ppc/intrinsics.h>
#include <tuxedo/thread.h>

#include "wl/base/base.h"
#include "wl/platform/wii/sdk_wii.h"

#define SLOTS 65u // libogc's ids are 1..64

static struct {
    KThread *owner;
    u32 depth;
} g_mx[SLOTS];
static u32 g_sem_max[SLOTS];
static WlSdkOsStats g_st;
static bool g_warned;

static bool on(u32 id) {
    return id != 0 && id < SLOTS && wl_sdk_ogc_on(WL_SDK_OGC_OS);
}

void wl_sdk_os_stats(WlSdkOsStats *out) {
    *out = g_st;
}

static void non_owner(u32 id) {
    g_st.non_owner_unlocks++;
    if (!g_warned && !PPCIsInExcpt()) {
        g_warned = true;
        WL_LOG_W("sdk_os", "mutex %u released by a thread that does not hold it: skipped, as the SDK's (libogc's "
                           "would spin with interrupts off)", (unsigned)id);
    }
}

void wl_sdk_os_mutex_created(u32 id) {
    if (id != 0 && id < SLOTS) {
        g_mx[id].owner = NULL;
        g_mx[id].depth = 0;
    }
}

static void took(u32 id, KThread *self) {
    if (g_mx[id].owner == self) {
        g_mx[id].depth++;
    } else {
        g_mx[id].owner = self;
        g_mx[id].depth = 1;
    }
}

void wl_sdk_os_mutex_lock(u32 id) {
    if (!on(id)) {
        (void)LWP_MutexLock(id);
        return;
    }
    KThread *self = KThreadGetSelf();
    if (PPCIsInExcpt()) {
        g_st.irq_locks++;
        if (LWP_MutexTryLock(id) == 0) {
            took(id, self);
        } else {
            g_st.irq_lock_misses++;
        }
        return;
    }
    (void)LWP_MutexLock(id);
    took(id, self);
}

bool wl_sdk_os_mutex_try_lock(u32 id) {
    if (LWP_MutexTryLock(id) != 0) {
        return false;
    }
    if (on(id)) {
        took(id, KThreadGetSelf());
    }
    return true;
}

void wl_sdk_os_mutex_unlock(u32 id) {
    if (!on(id)) {
        (void)LWP_MutexUnlock(id);
        return;
    }
    if (g_mx[id].owner != KThreadGetSelf() || g_mx[id].depth == 0) {
        non_owner(id);
        return;
    }
    if (--g_mx[id].depth == 0) {
        g_mx[id].owner = NULL;
    }
    (void)LWP_MutexUnlock(id);
}

bool wl_sdk_os_cond_enter(u32 id, u32 *depth) {
    *depth = 0;
    if (!on(id)) {
        return true;
    }
    if (g_mx[id].owner != KThreadGetSelf() || g_mx[id].depth == 0) {
        non_owner(id);
        return false;
    }
    *depth = g_mx[id].depth;
    g_mx[id].owner = NULL; // (libogc releases it inside the wait: others take it through mutex_lock)
    g_mx[id].depth = 0;
    return true;
}

void wl_sdk_os_cond_leave(u32 id, u32 depth) {
    if (on(id) && depth != 0) {
        g_mx[id].owner = KThreadGetSelf();
        g_mx[id].depth = depth;
    }
}

void wl_sdk_os_sem_created(u32 id, u32 max) {
    if (id != 0 && id < SLOTS) {
        g_sem_max[id] = max;
    }
}

void wl_sdk_os_sem_post(u32 id) {
    if (on(id) && g_sem_max[id] != 0) {
        u32 level = wl_sdk_os_irq_off(); // (the value and the post as one: a post from an interrupt waits)
        u32 value = 0;
        bool full = LWP_SemGetValue(id, &value) == 0 && value >= g_sem_max[id];
        if (!full) {
            (void)LWP_SemPost(id);
        } else {
            g_st.sem_posts_dropped++;
        }
        wl_sdk_os_irq_restore(level);
        return;
    }
    (void)LWP_SemPost(id);
}
