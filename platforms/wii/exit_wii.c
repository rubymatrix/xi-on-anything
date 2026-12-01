/*
 * The hardened way out: the quiesce, the stages on the TV, the bounded steps
 * and the watchdog's jump. See exit_wii.h.
 *
 * The state here is shared between the exiting thread, the game's threads
 * and the watchdog, often with interrupts off and no lock, so it is accessed
 * with atomic builtins.
 */
#include "exit_wii.h"

#if defined(__wii__)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#include <tuxedo/thread.h>
#include <wiiuse/wpad.h>

#include "app_wii.h"
#include "ios_trace.h"
#include "plat.h" /* plat_wii_files_inside */

static int g_begun, g_exiting;
/*
 * Milliseconds of the timebase in 32 bits: one store, never torn, unlike a
 * 64-bit time read by the watchdog.
 */
static uint32_t g_t0, g_stage_at;
static int g_old = -1;

static uint32_t now_ms(void)
{
	return (uint32_t)ticks_to_millisecs(gettime());
}

int xi_wii_exit_old(void)
{
	if (g_old < 0) {
		const char *e = getenv("FFXI_WII_EXITOLD");

		g_old = e && *e == '1';
	}
	return g_old;
}

int xi_wii_exiting(void)
{
	return __atomic_load_n(&g_exiting, __ATOMIC_RELAXED);
}

static int irqs_on(void)
{
	uint32_t msr;

	__asm__ volatile("mfmsr %0" : "=r"(msr));
	return (msr & 0x8000u) != 0;
}

/* Hardware registers, uncached. Every access must reach the bus. */
static inline uint16_t mmio_read16(uintptr_t a)
{
	uint16_t v;

	__asm__ __volatile__("lhz %0,0(%1)" : "=r"(v) : "b"(a) : "memory");
	return v;
}

static inline void mmio_write16(uintptr_t a, uint16_t v)
{
	__asm__ __volatile__("sth %0,0(%1)" : : "r"(v), "b"(a) : "memory");
}

static inline uint32_t mmio_read32(uintptr_t a)
{
	uint32_t v;

	__asm__ __volatile__("lwz %0,0(%1)" : "=r"(v) : "b"(a) : "memory");
	return v;
}

static inline void mmio_write32(uintptr_t a, uint32_t v)
{
	__asm__ __volatile__("stw %0,0(%1)" : : "r"(v), "b"(a) : "memory");
}

/* Whose threads park. */
#define EXEMPT 16
static lwp_t g_exempt[EXEMPT];
static uint32_t g_nexempt;

int xi_wii_exit_is_exempt(lwp_t t)
{
	uint32_t n = __atomic_load_n(&g_nexempt, __ATOMIC_RELAXED);

	if (n > EXEMPT)
		n = EXEMPT;
	for (uint32_t i = 0; i < n; ++i)
		if (__atomic_load_n(&g_exempt[i], __ATOMIC_RELAXED) == t)
			return 1;
	return 0;
}

void xi_wii_exit_thread(void)
{
	lwp_t self = LWP_GetSelf();
	uint32_t level = IRQ_Disable();
	uint32_t n = __atomic_load_n(&g_nexempt, __ATOMIC_RELAXED);

	if (!xi_wii_exit_is_exempt(self) && n < EXEMPT) {
		__atomic_store_n(&g_exempt[n], self, __ATOMIC_RELAXED);
		__atomic_store_n(&g_nexempt, n + 1, __ATOMIC_RELAXED);
	}
	IRQ_Restore(level);
}

/*
 * A thread's LWP priority (127 is highest) from its handle, which is the
 * kernel thread's address inverted (LWP_GetSelf). libogc 3's kernel counts
 * the other way: LWP_SetThreadPriority's p is the kernel's 127 - p.
 */
static unsigned int lwp_prio(lwp_t t)
{
	const KThread *k = (const KThread *)(uintptr_t)~(uintptr_t)t;

	return 127u - (k->baseprio & 0x7Fu);
}

/* A game thread: below the stream's 70 and libogc's driver threads. */
static int parkable_thread(lwp_t t)
{
	return lwp_prio(t) < 70u && !xi_wii_exit_is_exempt(t);
}

int xi_wii_exit_parkable(void)
{
	return xi_wii_exiting() && parkable_thread(LWP_GetSelf());
}

#define PARKED 32
static lwp_t g_parked[PARKED];
static const char *g_parked_at[PARKED];
static uint32_t g_nparked;

void xi_wii_exit_park(const char *where)
{
	uint32_t level = IRQ_Disable();
	uint32_t n = __atomic_load_n(&g_nparked, __ATOMIC_RELAXED);

	if (n < PARKED) {
		__atomic_store_n(&g_parked[n], LWP_GetSelf(), __ATOMIC_RELAXED);
		__atomic_store_n(&g_parked_at[n], where, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&g_nparked, n + 1, __ATOMIC_RELAXED);
	IRQ_Restore(level);
	for (;;)
		usleep(1000000);
}

void xi_wii_exit_point(void)
{
	if (xi_wii_exit_parkable())
		xi_wii_exit_park("a file or the frame's pump");
}

uint32_t xi_wii_exit_parked_count(void)
{
	return __atomic_load_n(&g_nparked, __ATOMIC_RELAXED);
}

int xi_wii_exit_thread_parked(lwp_t t)
{
	uint32_t n = xi_wii_exit_parked_count();

	if (n > PARKED)
		n = PARKED;
	for (uint32_t i = 0; i < n; ++i)
		if (__atomic_load_n(&g_parked[i], __ATOMIC_RELAXED) == t)
			return 1;
	return 0;
}

static lwp_t g_game = LWP_THREAD_NULL;
void xi_wii_exit_set_game_thread(lwp_t t)
{
	__atomic_store_n(&g_game, t, __ATOMIC_RELAXED);
}

int xi_wii_exit_quiesce(uint32_t ms, char *note, uint32_t note_n)
{
	uint64_t t0 = gettime();
	int game_ok = 0, ios_ok = 0, stable = 0, busy = 0;
	uint32_t files = 0, logs = 0;
	const char *game_how = "none";

	for (;;) {
		lwp_t g = __atomic_load_n(&g_game, __ATOMIC_RELAXED);

		game_ok = 1;
		if (g == LWP_THREAD_NULL) {
			game_how = "none";
		} else if (g == LWP_GetSelf() || xi_wii_exit_is_exempt(g)) {
			game_how = "the way out's own (a fatal error on it?)";
		} else if (xi_wii_exit_thread_parked(g)) {
			game_how = "parked";
		} else if (((const KThread *)(uintptr_t)~(uintptr_t)g)->state ==
			   KTHR_STATE_FINISHED) {
			game_how = "finished";
		} else {
			game_ok = 0;
			game_how = "not parked";
		}
		busy = xi_ios_busy_others();
		files = plat_wii_files_inside();
		logs = (uint32_t)xi_wii_log_users();
		ios_ok = busy == 0 && files == 0 && logs == 0;
		stable = game_ok && ios_ok ? stable + 1 : 0;
		if (stable >= 3 || ticks_to_millisecs(gettime() - t0) >= ms)
			break;
		usleep(20000);
	}
	char ios[96];

	xi_ios_in_flight(ios, sizeof(ios));
	uint32_t n = xi_wii_exit_parked_count();
	const char *first =
		n ? __atomic_load_n(&g_parked_at[0], __ATOMIC_RELAXED) : "-";

	snprintf(
		note, note_n,
		"%u thread(s) parked (the first at %s), the game's thread %s, %d of theirs in IOS (%s), %u in libfat for a file, %u writing the log, %u ms",
		(unsigned int)n, first, game_how, busy, ios,
		(unsigned int)files, (unsigned int)logs,
		(unsigned int)ticks_to_millisecs(gettime() - t0));
	return game_ok && ios_ok;
}

int xi_wii_exit_thread_parkable(lwp_t t)
{
	return parkable_thread(t);
}

/* The stages on the TV. */
static int g_stage, g_red;
static uint8_t g_how[XI_EXIT_STAGES + 1];
static uint32_t g_fb_w, g_fb_h;

/* two pixels a word: Y U Y V */
#define C_GREY 0x50805080u
#define C_GREEN 0x91369122u
#define C_YELLOW 0xD210D292u
#define C_RED 0x515A51F0u
#define C_MAGENTA 0x6ACA6ADEu
#define C_CYAN 0xAAA6AA10u
#define C_WHITE 0xEB80EB80u
#define C_BLACK 0x10801080u

/* 3x5 digits, three bits a row (left one high), top row first */
static const uint16_t k_digits[10] = { 0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9,
				       0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF };

#define SQ_WORDS 16u /* 32 pixels */
#define SQ_ROWS 32u
#define SQ_STEP 20u /* 40 pixels a square */
#define ROW_X 16u /* in words: 32 pixels in */
#define ROW_Y 40u

/*
 * The framebuffer is read by the video interface through an uncached view.
 * Atomic stores keep each word a real store that GCC cannot merge or turn
 * into a memset call.
 */
static inline void fb_put(uint32_t *p, uint32_t v)
{
	__atomic_store_n(p, v, __ATOMIC_RELAXED);
}

static void digit(uint32_t *fb, uint32_t pitch, uint32_t xw, uint32_t y, int d,
		  uint32_t c)
{
	for (int r = 0; r < 5; ++r)
		for (int col = 0; col < 3; ++col)
			if (k_digits[d] >> (14 - (r * 3 + col)) & 1u)
				for (uint32_t yy = 0; yy < 4; ++yy) {
					uint32_t *p = fb +
						      (y + (uint32_t)r * 4u +
						       yy) * pitch +
						      xw + (uint32_t)col * 2u;

					fb_put(&p[0], c);
					fb_put(&p[1], c);
				}
}

static void square(uint32_t *fb, uint32_t pitch, uint32_t slot, uint32_t c,
		   int num, uint32_t ink)
{
	uint32_t xw = ROW_X + slot * SQ_STEP;

	for (uint32_t y = 0; y < SQ_ROWS; ++y)
		for (uint32_t x = 0; x < SQ_WORDS; ++x)
			fb_put(&fb[(ROW_Y + y) * pitch + xw + x], c);
	if (num < 0)
		return;
	if (num >= 10) {
		digit(fb, pitch, xw + 1u, ROW_Y + 6u, (num / 10) % 10, ink);
		digit(fb, pitch, xw + 9u, ROW_Y + 6u, num % 10, ink);
	} else {
		digit(fb, pitch, xw + 5u, ROW_Y + 6u, num, ink);
	}
}

static uint32_t *fb_view(void *p)
{
	uintptr_t a = (uintptr_t)p;

	if (!a || ((a & 0xC0000000u) != 0x80000000u &&
		   (a & 0xC0000000u) != 0xC0000000u))
		return NULL;
	/* The uncached view: what the video interface reads. */
	return (uint32_t *)((a & 0x3FFFFFFFu) | 0xC0000000u);
}

static void paint_one(uint32_t *fb)
{
	uint32_t pitch = g_fb_w / 2u;

	if (!fb || g_fb_w < 640u || g_fb_h < ROW_Y + SQ_ROWS + 8u)
		return;
	int beat = (int)(ticks_to_millisecs(gettime()) / 250u) & 1;
	int stage = __atomic_load_n(&g_stage, __ATOMIC_RELAXED);
	int red = __atomic_load_n(&g_red, __ATOMIC_RELAXED);

	square(fb, pitch, 0, beat ? C_WHITE : C_BLACK, -1, 0);
	for (int s = 1; s <= XI_EXIT_STAGES; ++s) {
		uint32_t c = C_GREY, ink = C_WHITE;

		if (s <= stage) {
			uint8_t how =
				__atomic_load_n(&g_how[s], __ATOMIC_RELAXED);

			c = how == XI_EXIT_WARN	       ? C_YELLOW :
			    how == XI_EXIT_RESTORED    ? C_MAGENTA :
			    how == XI_EXIT_STUBCHANGED ? C_CYAN :
							 C_GREEN;
			ink = C_BLACK;
		}
		square(fb, pitch, (uint32_t)s, c, s, ink);
	}
	if (red)
		square(fb, pitch, XI_EXIT_STAGES + 1u, C_RED, red > 0 ? red : 0,
		       C_WHITE);
}

void xi_wii_exit_paint(void)
{
	if (!__atomic_load_n(&g_begun, __ATOMIC_RELAXED))
		return;
	uint32_t *a = fb_view(VIDEO_GetCurrentFramebuffer());
	uint32_t *b = fb_view(VIDEO_GetNextFramebuffer());

	paint_one(a);
	if (b && b != a)
		paint_one(b);
}

static const char *const k_stage_name[XI_EXIT_STAGES + 1] = {
	"",
	"the way out started",
	"the other threads quiesced",
	"the card's log closed",
	"the log stream closed",
	"swap.bin closed and the card unmounted",
	"WPAD_Shutdown returned",
	"SYS_ResetSystem entered",
	"the reset functions' first pass started",
	"a first pass of the reset functions done",
	"the reset functions' final pass (STM and ES closed, interrupts off)",
	"SYS_ResetSystem returned",
	"jumping to the stub at 0x80001800",
};

static int stage_set(int stage, int how)
{
	if (!__atomic_load_n(&g_begun, __ATOMIC_RELAXED) || stage < 1 ||
	    stage > XI_EXIT_STAGES)
		return -1;
	int fresh = stage > __atomic_load_n(&g_stage, __ATOMIC_RELAXED);

	if (how > __atomic_load_n(&g_how[stage], __ATOMIC_RELAXED))
		__atomic_store_n(&g_how[stage], (uint8_t)how, __ATOMIC_RELAXED);
	if (fresh) {
		__atomic_store_n(&g_stage, stage, __ATOMIC_RELAXED);
		__atomic_store_n(&g_stage_at, now_ms(), __ATOMIC_RELAXED);
	}
	xi_wii_exit_paint();
	return fresh;
}

void xi_wii_exit_stage(int stage, int how, const char *note)
{
	int fresh = stage_set(stage, how);

	if (fresh < 0 || (!fresh && !note))
		return;
	/* No UART with interrupts off: its EXI lock could wait for ever. */
	if (!irqs_on())
		return;
	char line[320];

	snprintf(line, sizeof(line), "[exit] %d: %s%s%s%s (%u ms in)", stage,
		 k_stage_name[stage],
		 how == XI_EXIT_WARN ? " (late or with a step skipped)" : "",
		 note ? ": " : "", note ? note : "",
		 (unsigned int)(now_ms() -
				__atomic_load_n(&g_t0, __ATOMIC_RELAXED)));
	/*
	 * Before the stream closes, the line goes to the stream, the UART and
	 * app_wii.c's tail for the card's log.
	 */
	if (stage < XI_EXIT_STREAM)
		xi_logf("%s", line);
	else
		SYS_Report("%s\n", line);
}

int xi_wii_exit_stage_now(void)
{
	return __atomic_load_n(&g_stage, __ATOMIC_RELAXED);
}

uint32_t xi_wii_exit_since_ms(void)
{
	return now_ms() - __atomic_load_n(&g_stage_at, __ATOMIC_RELAXED);
}

void xi_wii_exit_touch(void)
{
	__atomic_store_n(&g_stage_at, now_ms(), __ATOMIC_RELAXED);
}

/*
 * SYS_ResetSystem runs its reset functions in priority order, lowest first,
 * each pass until all return non-zero. Then it runs them once more with
 * final=1, after STM and ES are closed and interrupts are off. libogc's own
 * (wpad, pad, mem, gx) are at 127.
 */
static s32 rf_first(s32 final)
{
	xi_wii_exit_stage(final ? XI_EXIT_RF_FINAL : XI_EXIT_RF_FIRST,
			  XI_EXIT_OK, NULL);
	return 1;
}
static s32 rf_last(s32 final)
{
	if (!final)
		xi_wii_exit_stage(XI_EXIT_RF_DONE, XI_EXIT_OK, NULL);
	return 1;
}
static sys_resetinfo g_rf_first = { { NULL, NULL }, rf_first, 126 };
static sys_resetinfo g_rf_last = { { NULL, NULL }, rf_last, 128 };
static int g_rf_on;

void xi_wii_exit_reset_marks(void)
{
	if (g_rf_on)
		return;
	g_rf_on = 1;
	SYS_RegisterResetFunc(&g_rf_first);
	SYS_RegisterResetFunc(&g_rf_last);
}

/*
 * No I/O and no lock but the interrupts'. The watchdog calls this as soon as
 * it has a reason, so the game's threads park and square 1 shows even when
 * leave's thread never runs. VIDEO_GetPreferredMode only reads settings
 * libogc read at its start.
 */
void xi_wii_exit_mark(void)
{
	if (__sync_lock_test_and_set(&g_begun, 1))
		return;
	GXRModeObj *mode = VIDEO_GetPreferredMode(NULL);

	if (mode) {
		g_fb_w = mode->fbWidth;
		g_fb_h = mode->xfbHeight;
	}
	uint32_t t = now_ms();

	__atomic_store_n(&g_stage_at, t, __ATOMIC_RELAXED);
	__atomic_store_n(&g_t0, t, __ATOMIC_RELAXED);
	__sync_synchronize();
	__atomic_store_n(&g_exiting, 1, __ATOMIC_RELAXED);
	xi_wii_exit_reset_marks();
	stage_set(XI_EXIT_LEAVE, XI_EXIT_OK);
}

void xi_wii_exit_begin(void)
{
	xi_wii_exit_thread();
	xi_wii_exit_mark();
	static int said;

	if (!__sync_lock_test_and_set(&said, 1))
		xi_wii_exit_stage(XI_EXIT_LEAVE, XI_EXIT_OK,
				  "on the way out's own thread");
}

/*
 * Bounded steps. Six of them: the log's close, the card's, WPAD_Shutdown,
 * Bluetooth's close twice, and STM's hook. Each stack is 12 KB in MEM1's bss,
 * because a job may log and newlib's vsnprintf takes a few KB.
 */
#define JOBS 6
struct Job {
	void (*fn)(void *arg);
	void *arg;
	int done;
};
static struct Job g_jobs[JOBS];
static uint8_t g_job_stack[JOBS][12288] __attribute__((aligned(32)));
static uint32_t g_njobs;

static void *job_main(void *p)
{
	struct Job *j = (struct Job *)p;

	xi_wii_exit_thread();
	j->fn(j->arg);
	__sync_synchronize();
	__atomic_store_n(&j->done, 1, __ATOMIC_RELAXED);
	return NULL;
}

int xi_wii_bounded(void (*fn)(void *), void *arg, uint32_t ms)
{
	uint32_t k = __sync_fetch_and_add(&g_njobs, 1u);

	/* None left: not run, as if it had not returned. */
	if (k >= JOBS)
		return 0;
	struct Job *j = &g_jobs[k];

	j->fn = fn;
	j->arg = arg;
	__atomic_store_n(&j->done, 0, __ATOMIC_RELAXED);
	lwp_t t;

	if (LWP_CreateThread(&t, job_main, j, g_job_stack[k],
			     sizeof(g_job_stack[k]), 74) < 0)
		return 0;
	for (uint64_t t0 = gettime();
	     !__atomic_load_n(&j->done, __ATOMIC_RELAXED) &&
	     ticks_to_millisecs(gettime() - t0) < ms;)
		usleep(2000);
	return __atomic_load_n(&j->done, __ATOMIC_RELAXED);
}

/* Bluetooth, STM, the GPU and IPC. */

/*
 * Finds libogc's __wpad_onreset (a local symbol in wpad.o) among the reset
 * functions by its code: a bl to WPAD_Shutdown in its first words (cmpwi
 * r3,0; beq; li r3,1; blr; then the call).
 */
static int calls_wpad_shutdown(resetfunction f)
{
	const uint32_t *w = (const uint32_t *)(uintptr_t)f;

	if (((uintptr_t)w & 0xF0000003u) != 0x80000000u)
		return 0;
	for (int i = 0; i < 12; ++i) {
		uint32_t ins = w[i];

		if ((ins & 0xFC000003u) == 0x48000001u) {
			int32_t li = (int32_t)(ins & 0x03FFFFFCu);

			if (li & 0x02000000)
				li -= 0x04000000;
			if ((uintptr_t)&w[i] + (uintptr_t)li ==
			    (uintptr_t)WPAD_Shutdown)
				return 1;
		}
	}
	return 0;
}

static int is_wpad_reset(lwp_node *n)
{
	sys_resetinfo *r = (sys_resetinfo *)n;

	return r->func && calls_wpad_shutdown(r->func);
}

static sys_resetinfo *find_wpad_reset(void)
{
	lwp_node *n;
	int guard = 0;

	/* Ours are in the queue, so the walk starts there. */
	xi_wii_exit_reset_marks();
	for (n = g_rf_first.node.next; n && n->next && guard < 64;
	     n = n->next, ++guard)
		if (is_wpad_reset(n))
			return (sys_resetinfo *)n;
	for (n = g_rf_first.node.prev; n && n->prev && guard < 128;
	     n = n->prev, ++guard)
		if (is_wpad_reset(n))
			return (sys_resetinfo *)n;
	return NULL;
}

static void wpad_body(void *arg)
{
	(void)arg;
	WPAD_Shutdown();
}

static void bt_body(void *arg)
{
	(void)arg;
	/* Open: marked closing. Otherwise nothing. */
	physbusif_close();
	/* Closing: USB_CloseDevice, which IOS answers by cancelling reads. */
	physbusif_shutdown();
}

void xi_wii_bt_close(uint32_t ms)
{
	xi_wii_bounded(bt_body, NULL, ms);
}

static int g_wpad_state; /* 0 not tried, 1 returned, 2 timed out */

int xi_wii_wpad_shutdown(uint32_t ms)
{
	int ok = xi_wii_bounded(wpad_body, NULL, ms);

	__atomic_store_n(&g_wpad_state, ok ? 1 : 2, __ATOMIC_RELAXED);
	sys_resetinfo *r = find_wpad_reset();

	if (r)
		SYS_UnregisterResetFunc(r);
	if (!ok)
		xi_wii_bt_close(300);
	char note[96];

	snprintf(note, sizeof(note),
		 "%s in %u ms; libogc's call of it at the reset %s",
		 ok ? "returned" : "did not return", (unsigned int)ms,
		 r ? "unregistered" : "not found (it will run again)");
	xi_wii_exit_stage(XI_EXIT_WPAD, ok && r ? XI_EXIT_OK : XI_EXIT_WARN,
			  note);
	return ok;
}

static void stm_body(void *arg)
{
	(void)arg;
	__STM_ReleaseEventHook();
}
void xi_wii_stm_release(uint32_t ms)
{
	xi_wii_bounded(stm_body, NULL, ms);
}

static void tb_wait(uint32_t ticks)
{
	for (uint64_t t0 = gettime(); gettime() - t0 < ticks;)
		;
}

#define CP_CTRL 0xCC000002u /* the command processor's control */
#define PI_FIFO_RESET 0xCC003018u

void xi_wii_cp_reset(void)
{
	/* The FIFO reads off. */
	mmio_write16(CP_CTRL, (uint16_t)(mmio_read16(CP_CTRL) & ~1u));
	/* PI's FIFO reset, as GX_AbortFrame writes it. */
	mmio_write32(PI_FIFO_RESET, 1u);
	tb_wait(200);
	mmio_write32(PI_FIFO_RESET, 0u);
	tb_wait(50);
	__asm__ volatile("sync" ::: "memory");
}

/* Hollywood's IPC registers, uncached */
#define IPC_PPCCTRL 0xCD000004u
#define IPC_ARMMSG 0xCD000008u
#define IPC_IRQ_FLAG 0xCD000030u

/*
 * Answers PPCCTRL's Y1 (0x04: IOS has a reply in ARMMSG) and Y2 (0x02: IOS
 * took our request) as libogc's __ipc_interrupthandler does: the enables
 * (0x30) are kept and the interrupt flag 0x40000000 at 0x30 is cleared. A
 * reply is read, dropped, and IOS is told to go on (X2). With interrupts off
 * nobody else answers, and a reply left pending is what the next IPC user,
 * the stub's IOS reload, would read.
 */
uint32_t xi_wii_ipc_drain(uint32_t us)
{
	uint32_t n = 0;

	for (uint64_t t0 = gettime();
	     ticks_to_microsecs(gettime() - t0) < us;) {
		uint32_t c = mmio_read32(IPC_PPCCTRL);

		if (c & 0x04u) {
			(void)mmio_read32(IPC_ARMMSG);
			mmio_write32(IPC_PPCCTRL, (c & 0x30u) | 0x04u);
			mmio_write32(IPC_IRQ_FLAG, 0x40000000u);
			mmio_write32(IPC_PPCCTRL,
				     (mmio_read32(IPC_PPCCTRL) & 0x30u) |
					     0x08u);
			++n;
		} else if (c & 0x02u) {
			mmio_write32(IPC_PPCCTRL, (c & 0x30u) | 0x02u);
			mmio_write32(IPC_IRQ_FLAG, 0x40000000u);
			++n;
		}
	}
	return n;
}

static int env_on(const char *name, int dflt)
{
	const char *e = getenv(name);

	return e && *e ? *e != '0' : dflt;
}

/* In sdl_wii.c, linked into the game only. */
void xi_audio_exit(void) __attribute__((weak));

void xi_wii_exit_hard(const char *why)
{
	int seen = __atomic_load_n(&g_begun, __ATOMIC_RELAXED) ?
			   xi_wii_exit_stage_now() :
			   0;
	/* Draw the squares even when nothing began the way out. */
	xi_wii_exit_mark();
	__atomic_store_n(&g_red, seen ? seen : -1, __ATOMIC_RELAXED);
	xi_wii_exit_paint();
	char ios[96];

	xi_ios_in_flight(ios, sizeof(ios));
	SYS_Report(
		"[exit] %s: the way out stood at stage %d (%s) for %u ms; %s; to the stub with the steps below\n",
		why, seen,
		seen > 0 && seen <= XI_EXIT_STAGES ? k_stage_name[seen] : "-",
		(unsigned int)xi_wii_exit_since_ms(), ios);
	/*
	 * Bounded, with interrupts on: each is an IOS call that may never be
	 * answered. FFXI_WII_EXITUNHOOK=0 skips both.
	 */
	if (irqs_on() && env_on("FFXI_WII_EXITUNHOOK", 1)) {
		if (seen < XI_EXIT_RF_FINAL)
			xi_wii_stm_release(300);
		if (seen < XI_EXIT_WPAD ||
		    __atomic_load_n(&g_wpad_state, __ATOMIC_RELAXED) == 2)
			xi_wii_bt_close(300);
	}
	/*
	 * Read these first: getenv takes newlib's lock, which cannot be waited
	 * for with interrupts off.
	 */
	int cp_reset = env_on("FFXI_WII_EXITCPRESET", 1);
	int drain = env_on("FFXI_WII_EXITDRAIN", 1);

	IRQ_Disable();
	/* Stops the audio DMA: a register write, no lock. */
	if (xi_audio_exit)
		xi_audio_exit();
	if (cp_reset)
		xi_wii_cp_reset();
	if (drain)
		xi_wii_ipc_drain(10000);
	if (xi_wii_has_loader())
		xi_wii_jump_to_loader();
	for (;;)
		;
}
#endif
