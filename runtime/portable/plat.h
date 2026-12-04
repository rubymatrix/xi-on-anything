/*
 * The platform layer (R3): everything the portable runtime needs from the host
 * OS, and nothing else. plat_win.c implements it on Windows x64, and
 * plat_posix.c on macOS, Linux, the browser and the Switch.
 *
 * Shims for Win32 imports (k32.c and the rest) are written against this, never
 * against a host OS API, so the same shim code runs everywhere.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif

#if defined(_MSC_VER)
#define RT_TLS __declspec(thread)
#else
#define RT_TLS _Thread_local
#endif

/* The host's path separator. */
extern const char plat_path_sep;

/* Address space: reserve (no access), commit (read/write) and decommit, page granular.
 * Without RT_GUEST_WINDOW (the browser) guest addresses are host addresses: the host's own memory
 * (malloc, stacks, static data) stays below PLAT_HOST_TOP, under FFXi.dll's image at 0x0F000000,
 * and gwin hands the guest everything above it. */
#define PLAT_HOST_TOP 0x0F000000u
#ifdef FFXI_FLAT_GUEST
/*
 * The Wii's flat guest window on a 32-bit Linux host, for the runtime on a
 * big-endian host away from the console (qemu-ppc). Returns 1 on success.
 */
int plat_window(uint32_t size);
#endif
#ifdef FFXI_WII
/*
 * The Wii. The guest window is the MMU's addresses from 0 (mmu_wii.h), and
 * this sets it up. Returns 1 on success.
 */
int plat_window(uint32_t size);

/*
 * The game's file calls: opens, reads, and their time on the card in
 * microseconds since the start (32-bit, so read differences). copy_us is the
 * copy out of the host buffer into guest memory, page faults included. The
 * direct_ counts are the DATs read sector-direct (dat_direct.h), and
 * direct_failed the reads that fell back to libfat. The libfat_ counts are
 * every other read, fallbacks included.
 */
struct PlatWiiFileStats {
	uint32_t opens, open_us;
	uint32_t reads, read_bytes, read_us, copy_us;
	uint32_t direct_opens, direct_reads, direct_bytes, direct_us,
		direct_copy_us, direct_failed;
	uint32_t libfat_reads, libfat_bytes, libfat_us;
};

void plat_wii_file_stats(struct PlatWiiFileStats *out);

/*
 * Sector-direct DAT reads, set by the game's program. Unset, or with
 * FFXI_WII_DATDIRECT=0, every file is read through libfat.
 *
 * open: a read-only file's handle, with its C library descriptor and size,
 * or NULL to open it the old way. The handle owns the descriptor.
 * read: with sectors set, whole sectors (offset and size multiples of 512,
 * dst aligned to 32); else any span into host memory. Returns 1 when done.
 * close: closes the handle and its descriptor.
 *
 * Reads into guest memory go through a pool of `bounces` host buffers of
 * bounce_kb each, made on first use.
 */
struct PlatWiiDirect {
	void *(*open)(const char *path, int *fd, uint64_t *size);
	int (*read)(void *h, uint64_t offset, void *dst, uint32_t size,
		    int sectors);
	void (*close)(void *h);
};

void plat_wii_direct_set(const struct PlatWiiDirect *ops, uint32_t bounce_kb,
			 uint32_t bounces);

/* For the way out: threads inside libfat now, and files open for writing. */
uint32_t plat_wii_files_inside(void);
uint32_t plat_wii_files_writing(void);

/*
 * Join threads that have finished, and return how many. libogc frees a
 * thread's block, stack included, only in pthread_join. plat_thread_start
 * does this before each new thread. Never call it from the watchdog: the
 * free takes the heap's lock. FFXI_WII_REAP=0 turns it off.
 */
uint32_t plat_wii_reap(void);
/* Threads joined so far, waiting to be joined, and lost to a full list. */
void plat_wii_reap_stats(uint32_t *reaped, uint32_t *waiting, uint32_t *lost);
/* Game thread stacks (FFXI_WII_STACK_CACHE): reused, made, and kept now. */
void plat_wii_stack_stats(uint32_t *reused, uint32_t *made, uint32_t *kept);
/*
 * File call buffers: thread buffers freed at thread end, the shared pool's
 * size, and calls that found the pool busy and made their own.
 */
void plat_wii_bounce_stats(uint32_t *freed, uint32_t *pool, uint32_t *spills);
#endif
void *plat_reserve(size_t size);
int plat_commit(void *p, size_t size);
void plat_decommit(void *p, size_t size);

/* Threads. */
uint32_t plat_thread_id(void);
/*
 * Raise this thread to the game's scheduling class where the system has one
 * (Apple's QoS). For guest threads, which take the guest lock. Returns 1 if
 * it changed.
 */
int plat_thread_raise(void);
int plat_thread_start(void (*fn)(void *), void *arg);
int plat_thread_start_core(
	void (*fn)(void *), void *arg,
	int core); /* one that never ends, on that core where it can */
int plat_thread_start_render(
	void (*fn)(void *),
	void *arg); /* the render thread (the Switch: core 1, alone) */
#if defined(__SWITCH__)
void plat_thread_counts(
	uint32_t *made,
	uint32_t *idle); /* the thread pool: threads made, those waiting for a job */
/*
 * (the Switch) the jobs given to threads so far, as text (each one's .nro
 * offset, core, priority); returns how many
 */
uint32_t plat_thread_list(char *out, size_t n);
int plat_read_report(
	char *out,
	size_t n); /* FFXI_PROFILE: file reads since the last report, by size; 0 when off */
/* FFXI_FILE_TRACE=1 (with FFXI_PROFILE, the Switch): the next traced file call as a log line; 0 when none is waiting */
int plat_file_trace_next(char *out, size_t n);
#endif
void plat_sleep_ms(uint32_t ms);
void plat_sleep_us(
	uint32_t us); /* at least us microseconds, where the system allows less than a millisecond */
void plat_yield(void);

/* A hint to the CPU inside a spin loop: another core is about to write. */
static inline void plat_pause(void)
{
#if defined(__aarch64__) || defined(__arm__)
	__asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(_M_X64) || defined(_M_IX86)
	_mm_pause();
#elif defined(_M_ARM64)
	__yield();
#endif
}

/* Futex-style waiting: plat_wait32 returns once *addr != expected (or spuriously);
 * plat_wake_all32 wakes every waiter on addr. The guest lock and guest synchronisation objects
 * are built on these two. */
void plat_wait32(volatile uint32_t *addr, uint32_t expected);
void plat_wake_all32(volatile uint32_t *addr);

/* Atomics on 32-bit values. */
uint32_t plat_atomic_add32(volatile uint32_t *p,
			   uint32_t v); /* returns the old value */
uint32_t plat_atomic_cas32(volatile uint32_t *p, uint32_t expected,
			   uint32_t desired); /* returns the old value */

/* A fresh read of a value other threads write, as in a spin loop. */
static inline uint32_t plat_load32(const uint32_t *p)
{
#ifdef _MSC_VER
	return (uint32_t)__iso_volatile_load32((const int *)p);
#else
	return __atomic_load_n(p, __ATOMIC_RELAXED);
#endif
}

/* Time. rt_monotonic_ns (runtime.h) is also implemented here. */
uint64_t plat_wall_ms(void); /* milliseconds since 1970 */

/* plat_wait32 with a timeout in milliseconds (~0u: none). */
void plat_wait32_ms(volatile uint32_t *addr, uint32_t expected, uint32_t ms);

/* Files: the whole file into a malloc'd buffer (NULL if unreadable). */
unsigned char *plat_read_file(const char *path, size_t *size);

/* Files and directories, by host path (UTF-8). Failures set plat_error(). */
typedef enum PlatError {
	PLAT_OK,
	PLAT_NOT_FOUND, /* the file */
	PLAT_PATH_NOT_FOUND, /* a directory on the way */
	PLAT_ACCESS,
	PLAT_EXISTS,
	PLAT_NOT_EMPTY,
	PLAT_FAILED,
} PlatError;
PlatError plat_error(void);

typedef struct PlatFile PlatFile;
#define PLAT_READ 1
#define PLAT_WRITE 2
#define PLAT_CREATE 4 /* create if missing */
#define PLAT_EXCL 8 /* fail if it exists */
#define PLAT_TRUNCATE 16
#define PLAT_CACHED \
	32 /* with PLAT_READ alone: a file not written while open (the game's DATs), which the Switch reads through a block cache */
PlatFile *plat_file_open(const char *path, int flags);
int64_t plat_file_read(PlatFile *f, void *buf, uint32_t n); /* bytes, or -1 */
int64_t plat_file_write(PlatFile *f, const void *buf, uint32_t n);
int64_t
plat_file_seek(PlatFile *f, int64_t offset,
	       int whence); /* 0 set, 1 current, 2 end; new position or -1 */
int64_t plat_file_size(PlatFile *f);
int plat_file_truncate(PlatFile *f); /* at the current position */
int plat_file_flush(PlatFile *f);
void plat_file_close(PlatFile *f);

typedef struct PlatStat {
	int is_dir, readonly;
	uint64_t size;
	uint64_t ctime_ms, atime_ms, mtime_ms; /* since 1970 */
} PlatStat;
int plat_stat(const char *path, PlatStat *st);
int plat_mkdir(const char *path);
int plat_rmdir(const char *path);
int plat_unlink(const char *path);
int plat_rename(const char *from, const char *to);

/* Directory listing: entry names only ("." and ".." excluded). */
typedef struct PlatDir PlatDir;
PlatDir *plat_dir_open(const char *path);
const char *plat_dir_next(PlatDir *d); /* NULL at the end */
void plat_dir_close(PlatDir *d);

/* Local time. */
typedef struct PlatTime {
	int year, month, day_of_week, day, hour, minute, second,
		ms; /* month 1-12, day_of_week 0 = Sunday */
} PlatTime;
void plat_split_time(uint64_t ms_since_1970, int local, PlatTime *t);
int32_t
plat_utc_bias_minutes(void); /* UTC = local + bias, as Win32 counts it */

/* Memory, as a 32-bit guest may be told. */
void plat_memory(uint64_t *total, uint64_t *avail);

/* Diagnostics output (stderr and the log). */
void plat_debug(const char *text);
