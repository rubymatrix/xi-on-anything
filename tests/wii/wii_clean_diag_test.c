/*
 * The cleaner's scan, snapshot and pass as mmu_wii.c has them, cut out by
 * wii_clean_diag_test.py, with the platform calls supplied here. The fake lock
 * keeps its own wait and hold times, apart from the diagnostics' timestamps.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "mmu_wii.h"
#include "clean_ahead.h"
#include "swap_slots.h"

typedef uint64_t u64;
static struct XiMmuCleanDiag g_clean_diag;
static struct XiMmuStats g_st;
static int g_clean_diag_on, g_hw_ref, g_zeroskip, g_clean_stop, g_clean_dead,
	g_clean_batch, g_clean_io;
static int g_slow_lock, irq, locked, calls, lookups, race_after, writes,
	commits;
static uint32_t g_clean_n, g_nframes, g_nheld, g_hand;
static uint32_t g_page_of[128], g_frame_of[128], g_flags[128], ptes[128][2],
	*g_slot_hash;
static uint8_t frames[128][XI_MMU_PAGE], g_clean_stage[32 * XI_MMU_PAGE],
	live[4];
static uint32_t bits[1];
static struct SwapSlots g_slots;
static uint64_t now, lock_at, expected_wait, expected_held;

static uint32_t IRQ_Disable(void)
{
	uint32_t old = (uint32_t)irq;

	irq = 1;
	return old;
}
static void IRQ_Restore(uint32_t old)
{
	irq = (int)old;
	if (!irq && race_after && lookups >= race_after) {
		for (unsigned int p = 0; p < 128; ++p)
			g_flags[p] |= CLEAN_F_BUSY;
		race_after = 0;
	}
}
static struct XiMmuCleanDiag *diag_checked(void)
{
	assert(irq);
	return &g_clean_diag;
}
static uint64_t gettime(void)
{
	return now;
}
static uint64_t ticks_to_microsecs(uint64_t t)
{
	return t;
}
static uint64_t ns_since(uint64_t t)
{
	return (now - t) * 1000u;
}
static void LWP_MutexLock(int m)
{
	(void)m;
	assert(!locked && !irq);
	uint64_t wait = ++calls == 1 ? 7000u : 11000u;

	now += wait;
	expected_wait += wait;
	locked = 1;
	lock_at = now;
}
static void LWP_MutexUnlock(int m)
{
	(void)m;
	assert(locked && !irq);
	expected_held += now - lock_at;
	locked = 0;
}
static int xi_wii_exiting(void)
{
	return 0;
}
static uint32_t *pte_find(uint32_t ea)
{
	assert(irq);
	++lookups;
	now += 10;
	return ptes[ea / XI_MMU_PAGE][0] ? ptes[ea / XI_MMU_PAGE] : NULL;
}
static uint8_t *frame_ptr(uint32_t f)
{
	assert(f && f <= 128);
	return frames[f - 1u];
}
static int page_is_zero(const uint8_t *p)
{
	now += 20;
	for (unsigned int i = 0; i < XI_MMU_PAGE; ++i)
		if (p[i])
			return 0;
	return 1;
}
static void tlb_flush(uint32_t ea)
{
	(void)ea;
	assert(irq);
}
static int rd_int(const int *p)
{
	return *p;
}
static void wr_int(int *p, int v)
{
	*p = v;
}
static uint32_t pte_rd(const uint32_t *p)
{
	return *p;
}
static void pte_wr(uint32_t *p, uint32_t v)
{
	*p = v;
}
static void stat_inc(uint32_t *p)
{
	++*p;
}
static void stat_add64(uint64_t *p, uint64_t n)
{
	*p += n;
}
static uint32_t page_hash(const uint8_t *p, uint32_t page)
{
	return p[0] ^ page;
}
struct CleanBatch;
static int clean_write(struct CleanBatch *b);
static void clean_commit(struct CleanBatch *b);
#include "clean_diag_under_test.h"
static int clean_write(struct CleanBatch *b)
{
	assert(b->n && !locked && !irq);
	++writes;
	now += 1000000u;
	return 1;
}
static void clean_commit(struct CleanBatch *b)
{
	assert(b->n && locked && !irq);
	++commits;
	now += 900u;
}

static void reset(unsigned int dirty)
{
	memset(&g_clean_diag, 0, sizeof(g_clean_diag));
	memset(&g_st, 0, sizeof(g_st));
	memset(g_page_of, 0, sizeof(g_page_of));
	memset(g_frame_of, 0, sizeof(g_frame_of));
	memset(g_flags, 0, sizeof(g_flags));
	memset(ptes, 0, sizeof(ptes));
	memset(frames, 0, sizeof(frames));
	memset(g_clean_stage, 0, sizeof(g_clean_stage));
	swap_slots_init(&g_slots, 4, live, bits);
	g_clean_diag_on = g_hw_ref = g_zeroskip = 1;
	g_clean_stop = g_clean_dead = g_clean_batch = g_clean_io = 0;
	irq = locked = calls = lookups = race_after = writes = commits = 0;
	g_nframes = g_clean_n = 128;
	g_nheld = g_hand = 0;
	now = lock_at = expected_wait = expected_held = 0;
	for (unsigned int i = 0; i < dirty; ++i) {
		g_page_of[i] = i + 1, g_frame_of[i] = i + 1,
		g_flags[i] = F_DIRTY;
		ptes[i][0] = 1;
		frames[i][0] = (uint8_t)(i + 1);
	}
}

static void scan_counts(void)
{
	uint32_t out[64];

	reset(12);
	g_clean_n = 12;
	g_page_of[0] = 0;
	g_frame_of[1] = 0;
	g_flags[2] |= F_PIN | F_BUSY;
	ptes[2][1] = PTE_R;
	g_flags[3] |= F_BUSY;
	g_flags[4] |= F_FREED;
	g_flags[5] |= F_CLEANING;
	ptes[6][1] = PTE_R | PTE_C;
	g_flags[7] = 0;
	frames[8][0] = 0;
	ptes[9][0] = 0;
	g_flags[10] = 0;
	ptes[10][1] = PTE_C;
	g_flags[11] = 0, ptes[11][0] = 0,
	ptes[11][1] = PTE_C; /* stale bits without a PTE */
	assert(clean_scan(out, 64) == 2 && out[0] == 9 && out[1] == 10);
	assert(g_clean_diag.scans == 1 && g_clean_diag.scanned == 12 &&
	       g_clean_diag.no_frame == 2);
	assert(g_clean_diag.blocked == 4 && g_clean_diag.referenced == 1 &&
	       g_clean_diag.unchanged == 2);
	assert(g_clean_diag.zero == 1 && g_clean_diag.candidates == 2);
	g_hw_ref = g_zeroskip = 0;
	assert(clean_scan(out, 64) == 4 && out[0] == 6 && out[1] == 8 &&
	       out[2] == 9 && out[3] == 10);
	reset(128);
	g_hand = 120;
	assert(clean_scan(out, 64) == 64 && g_clean_diag.scanned == 64);
	for (unsigned int i = 0; i < 64; ++i)
		/* wrapped hand, still sorted, stop at max */
		assert(out[i] == (i < 56 ? i : i + 64));
	puts("PASS production scan: mutually exclusive outcomes, absent PTE, switches, wrapping and candidate cap");
}

static void check_timing(unsigned int n, unsigned int scans)
{
	assert(clean_pass() == n && !irq && !locked);
	assert(g_clean_diag.passes == 1 && g_clean_diag.scans == scans &&
	       g_clean_diag.no_batch == !n);
	assert(g_clean_diag.taken == n && g_clean_diag.locks == (n ? 2u : 1u));
	assert(g_clean_diag.wait_ns == expected_wait * 1000u &&
	       g_clean_diag.held_ns == expected_held * 1000u);
	assert(writes == !!n && commits == !!n && g_st.clean_batches == !!n);
	assert(g_st.clean_lock_ns ==
	       (n ? (expected_wait + expected_held) * 1000u : 0));
}

static void test_passes(void)
{
	reset(0);
	check_timing(0, 1);
	assert(g_clean_diag.scanned == 128 && g_clean_diag.no_frame == 128);
	reset(7);
	check_timing(0, 1);
	assert(g_clean_diag.candidates == 7 && !g_clean_diag.slot_short);
	reset(32);
	g_nheld = 127; /* cap rounds to zero, no slot request */
	check_timing(0, 1);
	assert(!g_clean_diag.slot_short);
	reset(32);
	for (unsigned int i = 0; i < 4; ++i)
		swap_slot_use(&g_slots, i * SWAP_GROUP);
	check_timing(0, 1);
	assert(g_clean_diag.slot_short == 1 && g_clean_diag.slot_missing == 32);
	reset(32);
	for (unsigned int i = 0; i < 3; ++i)
		swap_slot_use(&g_slots, i * SWAP_GROUP);
	check_timing(8, 1);
	assert(g_clean_diag.slot_short == 1 && g_clean_diag.slot_missing == 24);
	reset(16);
	g_clean_n = 16;
	race_after = 16;
	check_timing(0, 1);
	assert(g_clean_diag.recheck == 16 && g_clean_diag.candidates == 16 &&
	       !g_clean_diag.slot_short);
	reset(32);
	check_timing(32, 1);
	assert(!g_clean_diag.slot_short && !g_clean_diag.recheck);
	reset(32);
	g_clean_stop = 1;
	check_timing(0, 0);
	assert(!g_clean_diag.scanned);
	puts("PASS production passes: empty, short group, cap, exhausted/partial slots, recheck, full and stopped");
	puts("PASS WAIT/HELD against independent lock clock; card time excluded; legacy nonempty-only totals retained");
}

static void off_and_publication(void)
{
	struct CleanBatch on, off;
	uint8_t stage[sizeof(g_clean_stage)], flags[128];

	reset(32);
	assert(clean_snapshot(&on) == 32);
	memcpy(stage, g_clean_stage, sizeof(stage));
	for (unsigned int i = 0; i < 128; ++i)
		flags[i] = (uint8_t)g_flags[i];
	reset(32);
	g_clean_diag_on = 0;
	assert(clean_snapshot(&off) == 32);
	assert(!memcmp(&on, &off, sizeof(on)) &&
	       !memcmp(stage, g_clean_stage, sizeof(stage)));
	for (unsigned int i = 0; i < 128; ++i)
		assert(flags[i] == g_flags[i]);
	reset(32);
	g_clean_diag_on = 0;
	assert(clean_pass() == 32 && calls == 2 && writes == 1 && commits == 1);
	struct XiMmuCleanDiag zero = { 0 }, copy;

	assert(!memcmp(&g_clean_diag, &zero, sizeof(zero)));
	memset(&copy, 0xa5, sizeof(copy));
	struct XiMmuCleanDiag untouched = copy;

	assert(!xi_mmu_clean_diag(&copy) &&
	       !memcmp(&copy, &untouched, sizeof(copy)));
	char line[2560] = "untouched";

	assert(!clean_diag_text(line, sizeof(line), 5) &&
	       !strcmp(line, "untouched"));
	g_clean_diag_on = 1;
	g_clean_diag.wait_ns = UINT32_MAX - 5u,
	g_clean_diag.held_ns = UINT32_MAX - 3u;
	now = 118;
	clean_diag_lock(100, 107);
	assert(xi_mmu_clean_diag(&copy) && !irq);
	assert(copy.wait_ns == (uint64_t)UINT32_MAX + 6995u &&
	       copy.held_ns == (uint64_t)UINT32_MAX + 10997u);
	assert(clean_diag_text(line, sizeof(line), 10));
	assert(strstr(
		line,
		"locks 1 WAIT 4294.974 ms HELD 4294.978 ms (all passes, released locks)"));
	assert(clean_diag_text(line, sizeof(line), 15));
	assert(strstr(
		line,
		"locks 0 WAIT 0.000 ms HELD 0.000 ms (all passes, released locks)"));
	puts("PASS disabled snapshot bytes/flags/batch unchanged; counters and log untouched; IRQ-guarded 64-bit carry and deltas");
}

int main(void)
{
	scan_counts();
	test_passes();
	off_and_publication();
	return 0;
}
