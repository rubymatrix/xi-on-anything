/*
 * What every Wii program of this port starts with: the screen (a text
 * console until GX takes over), the SD card, the arguments, the log and,
 * when asked for, the network stream (net_stream.h).
 *
 * Arguments come from argv (wiiload, or the Homebrew Channel's meta.xml),
 * or from the lines of sd:/apps/xi-on-anything/run.args when argv has none.
 * The stream takes net=listen:<port> or net=<host>:<port>, and run=<name>.
 *
 * The log goes to the card (sd:/apps/xi-on-anything/<name>.log), the stream
 * and the screen, and to the EXI UART when FFXI_WII_UART=1.
 */
#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define XI_WII_DIR "sd:/apps/xi-on-anything"

void xi_wii_start(int argc, char **argv, const char *log_name);
int xi_wii_argc(void);
char **xi_wii_argv(void);
const char *xi_wii_arg(const char *key); /* the value of key=value, or NULL */

void xi_logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void xi_vlogf(const char *fmt, va_list ap);
/* The log's settings read again from the environment (FFXI_WII_UART) */
void xi_wii_log_env(void);

/* Sends a file the run wrote over the stream (no-op without one). */
void xi_wii_send_file(const char *path, const char *name);
/*
 * Gives up the text console once gfx_gx.c owns the TV. Log lines are no
 * longer drawn, because scrolling the console cost about 7% of a frame.
 * xi_wii_screen says whether the console is still drawn.
 */
void xi_wii_screen_release(void);
int xi_wii_screen(void);

/*
 * The end of a run: the log flushed and closed, the stream sent END. With
 * `wait_button`, the screen keeps the result until a button (A, HOME, a
 * GameCube pad's Start) is pressed. Then back to the loader.
 */
void xi_wii_finish(int code, int wait_button);

/*
 * A fatal error of the port's own, such as the pager's (mmu_wii.c). Call it
 * from a thread, not an exception or with interrupts off. The line goes to
 * the EXI UART first (no IOS), then the screen, the card's log (synced) and
 * the stream. Then the run leaves through the hook (main_wii.c's watchdog),
 * or xi_wii_finish(3) when there is none. Never returns: the calling thread
 * waits until the way out ends the program.
 *
 * The hook is called twice: at once (logged 0), and once the line is on the
 * card (logged 1). A stuck card then cannot keep the run from leaving.
 */
void xi_wii_fatal(const char *line) __attribute__((noreturn));
void xi_wii_set_fatal_hook(void (*fn)(const char *line, int logged));

/*
 * The SD card's commands since the mount, reads [0] and writes [1], with
 * their time on the card. Sizes are bucketed as xiwl does: 1, 2-8, 9-64,
 * 65-255 and 256+ sectors. On libfat's own mount (FFXI_WII_SDMOUNTOLD=1, and
 * the plat-test) a counting disc also counts the pager's commands apart
 * (xi_wii_sd_pager).
 *
 * kind: 0 none (FFXI_WII_SDMOUNTOLD=2, plain fatInitDefault), 1 the counting
 * disc, 2 xiwl's mount (no pager share).
 */
struct XiSdCounts {
	uint32_t kind;
	uint32_t n[2][5], us[2][5], sectors[2];
	uint32_t pager_n[2], pager_us[2], pager_sectors[2];
};
void xi_wii_sd_counts(struct XiSdCounts *out);
/*
 * Counts the calling thread's card commands as the pager's (on 1) or stops
 * (0). One thread at a time: the pager's slow path, under its lock.
 */
void xi_wii_sd_pager(int on);
/* How the card was mounted, for the log. */
const char *xi_wii_sd_mount_text(void);
/*
 * The card's layout from its first FAT partition's boot sector, read once at
 * the mount: sectors per cluster, the data area's first absolute sector, and
 * a libdvm cache page in sectors. A field is 0 when unknown (no card, no FAT
 * boot sector, exFAT). mmu_wii.c uses it to check that the swap file's 32 KB
 * groups are whole cache pages.
 */
struct XiSdLayout {
	uint32_t cluster_sectors, data_sector, page_sectors;
};
void xi_wii_sd_layout(struct XiSdLayout *out);

#if defined(__wii__)
/*
 * Whether the loader that started the program (the Homebrew Channel,
 * wiiload) left its stub. xi_wii_jump_to_loader jumps back to it with no IOS
 * call, for when the orderly way out is stuck in one.
 */
int xi_wii_has_loader(void);
/* A line for the card's log only, and a flush and sync of that log now. */
void xi_wii_card_note(const char *line);
void xi_wii_card_sync(void);
/* The log-behind ring's counts (log_behind.h), as one line. */
void xi_wii_logbehind_text(char *out, size_t n);
/*
 * The LWP priority of the game's threads (127 is highest), below the
 * watchdog's 120. Set it explicitly: a pthread starts at the lowest.
 */
#define XI_WII_GAME_PRIORITY 64
void xi_wii_jump_to_loader(void);
/*
 * Keeps the resident loader's MEM2 area (loader/return_area.h) out of the
 * arena when it holds a loader. Call it on main's first line.
 */
void xi_wii_keep_return_area(void);
/*
 * A line on where an exit goes: the stub at 0x80001800, the return area and
 * the end of MEM2's arena.
 */
void xi_wii_way_back_text(char *out, size_t n);
/* Threads writing the card's log now. The exit's quiesce waits for 0. */
int xi_wii_log_users(void);
#endif
