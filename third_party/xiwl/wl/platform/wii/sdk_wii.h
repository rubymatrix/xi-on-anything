// SPDX-License-Identifier: MIT
// The Wii's SDK-faithful replacements for libogc calls (wl/platform/sdk_ogc.h; the audit is
// wl/platform/README.md's "libogc vs the SDK"). Each takes libogc's call when its area's switch is set.
#pragma once

#include <gctypes.h>
#include <ogc/gx_struct.h>
#include <stdbool.h>
#include <stdint.h>

#include "wl/platform/fpowner.h"
#include "wl/platform/sdk_ogc.h"

// GX_GetYScaleFactor + GX_SetDispCopyYScale as the SDK's GXGetYScaleFactor and GXSetDispCopyYScale: the scale
// of a display copy from `efb_height` EFB lines to an XFB of `xfb_height` lines, set; returns the XFB lines
// the copy makes (for GX_SetDispCopyDst). "ogcgx": libogc's pair.
u32 wl_sdk_gx_disp_copy_y_scale(u16 efb_height, u16 xfb_height);

// ---- OS (sdk_os.c) --------------------------------------------------------------------------------------------
// Interrupts off and back as the SDK's OSDisableInterrupts / OSRestoreInterrupts: MSR[EE] alone. libogc's
// IRQ_Disable (tuxedo's PPCIrqLockByMsr) clears MSR[FP] too and IRQ_Restore leaves it clear, so the next
// floating-point instruction takes the FP-unavailable exception. For critical sections that do not switch
// threads. "ogcos": libogc's pair. A level from either restores through either (both are MSR[EE]).
//
// The mfmsr and the mtmsr are two instructions with interrupts on between them. An interrupt there that
// switches threads and back, or whose handler runs FP, moves the FP unit's owner away (wl/platform/fpowner.h),
// and libogc's return then gives this thread MSR[FP] = 0 (tuxedo interrupt_asm.S:80-87); the mtmsr puts back
// the FP = 1 it read before (mtmsr and rfi set the MSR as given: BM 4.3.4 p.165), and the thread computes on
// in another thread's registers, which its next trap saves as that thread's. So with interrupts off the owner
// is looked at: when the FP read was on and this thread is not the owner (SPRG3 != SPRG2), MSR[FP] is cleared
// in the same asm (no FP instruction between: the next one traps and loads this thread's registers) and
// counted in wl_fpowner_stale_irq. "fpmsrold" (wl_fpowner_msr_old): counted, and left on as before.
static inline u32 wl_sdk_os_irq_off(void) {
    u32 msr, t, stale, self;
    if (wl_sdk_ogc_libogc_bits & WL_SDK_OGC_OS) {
        __asm__ __volatile__("mfmsr %0" : "=r"(msr));
        __asm__ __volatile__("mtmsr %0" ::"r"(msr & ~0xA000u) : "memory"); // EE and FP, as IRQ_Disable
        return msr & 0x8000u;
    }
    __asm__ __volatile__("mfmsr   %0\n\t"
                         "rlwinm  %1, %0, 0, 17, 15\n\t" // (EE off)
                         "mtmsr   %1\n\t"
                         "andi.   %2, %0, 0x2000\n\t" // (FP as read)
                         "beq     1f\n\t"
                         "mfspr   %2, 275\n\t" // (SPRG3: the owner)
                         "mfspr   %3, 274\n\t" // (SPRG2: this thread)
                         "cmplw   %2, %3\n\t"
                         "li      %2, 0\n\t"
                         "beq     1f\n\t"
                         "li      %2, 1\n\t"
                         "cmpwi   %4, 0\n\t"
                         "bne     1f\n\t"
                         "rlwinm  %1, %1, 0, 19, 17\n\t" // (FP off)
                         "mtmsr   %1\n"
                         "1:"
                         : "=&r"(msr), "=&r"(t), "=&r"(stale), "=&r"(self)
                         : "r"(wl_fpowner_msr_old)
                         : "cr0", "memory");
    if (stale != 0u) {
        wl_fpowner_stale_irq++; // (interrupts off)
    }
    return msr & 0x8000u;
}
static inline void wl_sdk_os_irq_restore(u32 level) {
    u32 msr;
    __asm__ __volatile__("mfmsr %0" : "=r"(msr));
    __asm__ __volatile__("mtmsr %0" ::"r"((msr & ~0x8000u) | (level & 0x8000u)) : "memory");
}

// Mutexes as the SDK's OSLockMutex / OSUnlockMutex / OSWaitCond use them, over libogc's (whose unlock or cond
// wait by a thread that does not own the mutex spins for ever with interrupts off: tuxedo/sync.c KMutexUnlock,
// KCondVarWait; the SDK's returns, Dolphin SDK os/OSMutex.c). Owners are kept per libogc mutex id (1..64); an
// unlock by a non-owner does nothing and is counted; a lock in interrupt context (where tuxedo's contended
// lock returns without the mutex) only tries, and counts. "ogcos": libogc's calls as they are.
typedef struct {
    u32 non_owner_unlocks; // unlocks (and cond waits) by a thread that did not hold the mutex: skipped
    u32 irq_locks;         // locks taken in interrupt context
    u32 irq_lock_misses;   // ...that found the mutex held (not taken; their unlock is skipped)
    u32 sem_posts_dropped; // posts beyond a semaphore's max (libogc ignores its max)
} WlSdkOsStats;
void wl_sdk_os_stats(WlSdkOsStats *out);
void wl_sdk_os_mutex_created(u32 id);
void wl_sdk_os_mutex_lock(u32 id);
bool wl_sdk_os_mutex_try_lock(u32 id);
void wl_sdk_os_mutex_unlock(u32 id);
// Around libogc's cond wait on mutex `id`: enter returns false (and counts) when the caller does not hold it
// (the SDK's OSWaitCond then returns at once); leave puts the owner back (libogc retakes the mutex inside).
bool wl_sdk_os_cond_enter(u32 id, u32 *depth);
void wl_sdk_os_cond_leave(u32 id, u32 depth);
// Semaphores with their max kept (libogc's LWP_SemPost counts past it)
void wl_sdk_os_sem_created(u32 id, u32 max);
void wl_sdk_os_sem_post(u32 id);

// ---- SD (sdk_sd.c) --------------------------------------------------------------------------------------------
// The SD card's disc interface (libogc's __io_wiisd) with every call under one lock, as the SDK's NAND and DVD
// libraries queue their requests: libogc's driver selects the card, sends the command and deselects it as
// separate IOS calls with no lock (libogc/wiisd.c), so a read straight from the card on one thread and libfat on
// another can deselect the card under each other. "ogcsd": the calls unlocked, as libogc's.
const struct DISC_INTERFACE_STRUCT *wl_sdk_sd_disc(void);

// ---- VI (sdk_vi.c) --------------------------------------------------------------------------------------------
// An XFB for `rmode`, 32-byte aligned, its lines dropped from the data cache before it is used through the
// uncached address (libogc's SYS_AllocateFramebuffer is a bare memalign: a dirty line of the heap's earlier
// use, written back later, lands on the picture as a 32-byte block). Returns the cached address, as libogc's.
// "ogcvi": libogc's.
void *wl_sdk_vi_alloc_framebuffer(GXRModeObj *rmode);
