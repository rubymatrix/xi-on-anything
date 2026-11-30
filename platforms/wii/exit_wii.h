/*
 * The hardened way out. The other threads are quiesced before the
 * shutdown, every step is bounded, a numbered square on the TV marks each
 * step reached, a watchdog jumps only when the steps stop moving, and the
 * jump leaves no IOS request half answered. FFXI_WII_EXITOLD=1 uses the old
 * way out (app_wii.c xi_wii_finish, main_wii.c's leave and watchdog).
 *
 * The quiesce: once xi_wii_exit_begin has run, a game thread parks for ever
 * at its next point that holds none of the card's or the pager's locks. Game
 * threads have an LWP priority under 70 (the game's 64, the beat writer's 40,
 * the profiler's 66). libogc's drivers (80 and up), the stream (70) and
 * threads marked with xi_wii_exit_thread are exempt. The park points are:
 *
 * - a new IOS call that is not the card's (ios_trace.c). Card calls come
 *   from inside libfat, which holds its locks between calls, so they finish
 *   and the quiesce waits for them;
 * - a new pager fault, before its lock (mmu_wii.c);
 * - a game file call, and between its 64 KB chunks (plat_posix.c, which
 *   counts threads inside libfat: plat_wii_files_inside);
 * - the SDL event pump (sdl_wii.c) and gfx_gx.c's present.
 *
 * Once the way out has begun, its own threads' log lines no longer go to the
 * card directly, since a game thread may be inside libfat or the log's FILE.
 * They are kept in memory and written by the log's close, on a bounded
 * thread, just before its fclose. The stream and the UART get them at once.
 */
#pragma once

#include <stdint.h>

#if defined(__wii__)
#include <gctypes.h>
#include <ogc/lwp.h>

int xi_wii_exit_old(void); /* FFXI_WII_EXITOLD=1 */
int xi_wii_exiting(void); /* xi_wii_exit_begin has run */
/*
 * Marks the exit as under way (stage 1 on the TV) with no I/O and no lock.
 * The watchdog calls it as soon as it has a reason.
 */
void xi_wii_exit_mark(void);
/* xi_wii_exit_mark, the calling thread the exit's own, stage 1's line; once */
void xi_wii_exit_begin(void);
/* the calling thread is the exit's: never parked */
void xi_wii_exit_thread(void);
int xi_wii_exit_is_exempt(lwp_t t);
int xi_wii_exit_parkable(void); /* the calling thread would be parked now */
/* parks the calling thread for ever when it is parkable */
void xi_wii_exit_point(void);
void xi_wii_exit_park(const char *where) __attribute__((noreturn));
uint32_t xi_wii_exit_parked_count(void);
int xi_wii_exit_thread_parked(lwp_t t);
/* that thread is of the game's band and not the exit's (ios_trace.c) */
int xi_wii_exit_thread_parkable(lwp_t t);
/* the host thread (main_wii.c): the quiesce waits for it to park */
void xi_wii_exit_set_game_thread(lwp_t t);

/*
 * Waits up to `ms` for the game's thread to park, and for no other game
 * thread to be in an IOS call, in libfat for a file call, or writing the
 * card's log. Returns 1 when all of that holds.
 */
int xi_wii_exit_quiesce(uint32_t ms, char *note, uint32_t note_n);

/*
 * The stages, on the TV: a row of numbered squares near the top of the
 * picture. The CPU paints them into the framebuffers the video interface
 * scans, with no GX and no IOS, so it works with interrupts off.
 *
 * - Square k is grey before stage k, green once reached, yellow when reached
 *   late or with a step skipped.
 * - A square on the left blinks while the scheduler runs (the watchdog
 *   repaints every 100 ms).
 * - A red square on the right, with the stage number, means the watchdog
 *   jumped.
 * - Square 12 is magenta when the stub area was restored before the jump,
 *   cyan when the copy of the stub kept at the start had changed.
 */
enum {
	/* the way out started (leave, or xi_wii_finish on its own thread) */
	XI_EXIT_LEAVE = 1,
	/*
	 * the game's threads parked, no IOS call of theirs in flight, the
	 * pager's lock held
	 */
	XI_EXIT_QUIESCE,
	XI_EXIT_LOG, /* the card's log closed */
	XI_EXIT_STREAM, /* the log stream closed */
	XI_EXIT_CARD, /* swap.bin synced and closed, the card unmounted */
	/*
	 * WPAD_Shutdown returned (Bluetooth down); libogc's own call of it at
	 * the reset dropped
	 */
	XI_EXIT_WPAD,
	XI_EXIT_RESET, /* SYS_ResetSystem entered */
	/* its reset functions' first pass started (ours at priority 126) */
	XI_EXIT_RF_FIRST,
	/* ... a first pass done (ours at 128: the GX and pad ones have run) */
	XI_EXIT_RF_DONE,
	/* the final pass: STM and ES closed, interrupts off */
	XI_EXIT_RF_FINAL,
	/*
	 * SYS_ResetSystem returned; the GPU's command processor reset, IPC
	 * drained
	 */
	XI_EXIT_RETURNED,
	XI_EXIT_JUMP, /* jumping to the stub at 0x80001800 */
	XI_EXIT_STAGES = XI_EXIT_JUMP
};
#define XI_EXIT_OK 0
/* reached, but past a time limit or with something skipped */
#define XI_EXIT_WARN 1
/* the jump: the stub area put back from the copy */
#define XI_EXIT_RESTORED 2
/* the jump: the copy itself changed since the start */
#define XI_EXIT_STUBCHANGED 3
void xi_wii_exit_stage(int stage, int how, const char *note);
int xi_wii_exit_stage_now(void);
/* since the last stage (or since xi_wii_exit_begin) */
uint32_t xi_wii_exit_since_ms(void);
/* progress without a new stage (FFXI_WII_HOLD's wait for a button) */
void xi_wii_exit_touch(void);
/* the row again (the watchdog's, every 100 ms) */
void xi_wii_exit_paint(void);
/* our reset functions at 126 and 128 registered (stages 8-10) */
void xi_wii_exit_reset_marks(void);

/*
 * Runs fn(arg) on an exit thread (LWP priority 74, under the watchdog) for at
 * most `ms`. Returns 1 when it returned in time. One that did not is left
 * where it waits. There are six slots; with none left, fn is not run and
 * this returns 0.
 */
int xi_wii_bounded(void (*fn)(void *), void *arg, uint32_t ms);

/*
 * WPAD_Shutdown, bounded. libogc's own call of it in SYS_ResetSystem
 * (__wpad_onreset) is unregistered either way: a second WPAD_Shutdown frees
 * its alarms again, because libogc 3.1's SYS_RemoveAlarm does not forget
 * them. When it does not return, Bluetooth's USB device is closed under it.
 * Returns 1 when it returned.
 */
int xi_wii_wpad_shutdown(uint32_t ms);
/* libbte's USB device closed (physbusif_close, physbusif_shutdown), bounded */
void xi_wii_bt_close(uint32_t ms);
/* STM's event hook given back (__STM_ReleaseEventHook), bounded */
void xi_wii_stm_release(uint32_t ms);
/* the GPU's FIFO reads off and its command processor reset (GX_AbortFrame's) */
void xi_wii_cp_reset(void);
/*
 * With interrupts off, answers IOS's replies and acks for `us`. Returns how
 * many.
 */
uint32_t xi_wii_ipc_drain(uint32_t us);

/*
 * The watchdog's way out when the stages stop moving: a red mark, STM's hook
 * given back and Bluetooth closed (bounded, interrupts on), then interrupts
 * off, the command processor reset, IPC drained, and the jump to the stub.
 * Never returns; without a stub it waits for ever.
 */
void xi_wii_exit_hard(const char *why) __attribute__((noreturn));

/* libogc's and libbte's own, with no header (libogc 3.1: stm.o, physbusif.o) */
s32 __STM_ReleaseEventHook(void);
void physbusif_close(void);
void physbusif_shutdown(void);
#endif
