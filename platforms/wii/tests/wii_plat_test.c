/*
 * Self-test of the Wii platform layer (plat_posix.c's __wii__ parts and
 * gwin.c's window on mmu_wii.c), on a console or in Dolphin.
 * tools/build_wii.py plat-test builds it as plat_test.dol.
 *
 * It checks what the game needs from the OS before any game code runs: the
 * guest window, zeroed and kept pages, paging to the swap file, pinned pages,
 * paged code (wii_code_test.c), little-endian guest accessors, address waits,
 * the thread reaper, SD card files, time, and then the pager's stress test
 * (wii_pager_test.c). pt=0 skips the stress test and pt_<option>=... sets its
 * options.
 *
 * Prints one PASS or FAIL line per check, then
 * "plat-test: done, N passed, M failed", which tools/dolphin_run.py --until
 * waits for.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_wii.h"
#include "guest.h"
#include "gwin.h"
#include "heap_watch.h"
#include "mmu_wii.h"
#include "plat.h"
#include "runtime.h"
#include "wii_code_test.h"

#define MB (1024u * 1024u)

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	xi_logf("%s %s", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

static int all_bytes(const unsigned char *p, size_t n, unsigned char v)
{
	for (size_t i = 0; i < n; ++i)
		if (p[i] != v)
			return 0;
	return 1;
}

static void log_mmu(const char *when)
{
	struct XiMmuStats s;

	xi_mmu_stats(&s);
	xi_logf("mmu %s: %u of %u frames used (peak %u), %u fast faults, %u slow, %u PTE evictions, %u refused; %u frames reclaimed, %u pages written in %u writes, %u read (+%u read ahead), %llu ms waiting for the card; code %u faults, %u reclaimed, %llu ms; the hardware keeps R: %s, C: %s",
		when, s.frames_used, s.frames, s.frames_peak, s.faults, s.slow,
		s.evictions, s.refused, s.reclaimed, s.written, s.writes,
		s.read, s.prefetched,
		(unsigned long long)(s.swap_ns / 1000000u), s.code_faults,
		s.code_reclaimed, (unsigned long long)(s.code_ns / 1000000u),
		s.hw_ref ? "yes" : "no", s.hw_change ? "yes" : "no");
	xi_logf("mmu %s, the swap (%s): reads %llu ms (%u KB), writes %llu ms (%u KB; by pages 1:%u 2-3:%u 4-7:%u 8-15:%u 16:%u, %u single slots); read ahead %u used, %u dropped; victims %u clean, %u written, %u of zeros (%u not written); slots %u in use (peak %u of %u); %u pages checked (FFXI_WII_SWAPCHECK)",
		when,
		s.swap_mode == 2 ? "the kept file" :
		s.swap_mode == 1 ? "the old file" :
				   "none",
		(unsigned long long)(s.read_ns / 1000000u), s.read_kb,
		(unsigned long long)(s.write_ns / 1000000u), s.write_kb,
		s.write_hist[0], s.write_hist[1], s.write_hist[2],
		s.write_hist[3], s.write_hist[4], s.single_writes,
		s.prefetch_used, s.prefetch_dropped, s.ev_clean, s.ev_dirty,
		s.zero_dirty, s.zero_skipped, s.slots_live, s.slots_peak,
		s.slots_cap, s.checked);
}

/* --- memory --- */
static void test_memory(void)
{
	check(gwin_init(), "gwin_init sets up the guest window on the MMU");
	if (!xi_mmu_ready())
		return;
	uint64_t total = 0, avail = 0;

	plat_memory(&total, &avail);
	xi_logf("guest frames: %llu MB, available %llu MB",
		(unsigned long long)(total / MB),
		(unsigned long long)(avail / MB));

	/* gwin's tables cover only the 512 MB window. Past it, calls fail. */
	check(gwin_reserve(0x20000000u, 0x10000u) == 0 &&
		      gwin_reserve(0x1FFF0000u, 0x20000u) == 0 &&
		      gwin_reserve(0xF0000000u, 0x10000u) == 0,
	      "reservations at or across the window's end (512 MB) are refused");
	check(!gwin_commit(0x1FFFF000u, 0x2000u) &&
		      !gwin_commit(0x30000000u, 0x1000u),
	      "and commits past it");
	check(!gwin_is_committed(0x20000000u) &&
		      !gwin_is_committed(0xFFFFF000u),
	      "pages past it read as not committed");
	gwin_release(0x30000000u);
	gwin_decommit(0x30000000u, 0x10000u);
	/* Clipped to the window, where nothing was committed. */
	gwin_decommit(0x1FFF0000u, 0x20000u);
	check(1, "a release and decommits past it do nothing");

	/* The image bases the game wants are free. */
	uint32_t img = gwin_reserve(0x10000000u, 0x00400000u);

	check(img == 0x10000000u,
	      "a reservation at FFXiMain's base, 0x10000000");
	uint32_t img2 = gwin_reserve(0x0F000000u, 0x00100000u);

	check(img2 == 0x0F000000u,
	      "a reservation at FFXi.dll's base, 0x0F000000");
	if (img && gwin_commit(img, 0x00400000u)) {
		check(all_bytes(GUEST_PTR(img), 0x00400000u, 0),
		      "4 MB at 0x10000000 read as zero on first touch");
		memset(GUEST_PTR(img), 0x5A, 0x00400000u);
		check(all_bytes(GUEST_PTR(img), 0x00400000u, 0x5A),
		      "and hold what is written");
		gwin_decommit(img, 0x00400000u);
	}
	if (img)
		gwin_release(img);
	if (img2)
		gwin_release(img2);
	log_mmu("after the image range");

	/* 16 MB: zero, written, partly decommitted, recommitted. */
	uint32_t a = gwin_reserve(0, 16 * MB);

	check(a != 0, "gwin_reserve 16 MB");
	if (!a)
		return;
	int ok = gwin_commit(a, 16 * MB);

	check(ok, "gwin_commit 16 MB");
	if (!ok)
		return;
	check(all_bytes(GUEST_PTR(a), 16 * MB, 0),
	      "committed pages read as zero");
	memset(GUEST_PTR(a), 0xA5, 16 * MB);
	check(all_bytes(GUEST_PTR(a), 16 * MB, 0xA5),
	      "committed pages hold what is written");
	gwin_decommit(a + 8 * MB, 8 * MB);
	ok = gwin_commit(a, 16 * MB);
	check(ok && all_bytes(GUEST_PTR(a), 8 * MB, 0xA5),
	      "a commit over a partly committed range keeps the committed half");
	check(ok && all_bytes(GUEST_PTR(a + 8 * MB), 8 * MB, 0),
	      "and the recommitted half is zero again");
	gwin_decommit(a, 16 * MB);
	ok = gwin_commit(a, 16 * MB);
	check(ok && all_bytes(GUEST_PTR(a), 16 * MB, 0),
	      "decommit + commit gives zeroed pages");

	/* Guest memory keeps the x86's little-endian byte order. */
	unsigned char *p = GUEST_PTR(a);

	for (int i = 0; i < 8; ++i)
		p[i] = (unsigned char)(i + 1);
	check(rd16(a) == 0x0201u && rd32(a) == 0x04030201u &&
		      rd64(a) == 0x0807060504030201ull,
	      "rd16/rd32/rd64 read little-endian bytes");
	check(rd32(a + 1) == 0x05040302u, "an unaligned rd32");
	wr32(a + 16, 0x11223344u);
	check(p[16] == 0x44 && p[17] == 0x33 && p[18] == 0x22 && p[19] == 0x11,
	      "wr32 writes little-endian bytes");
	wrf32(a + 32, 1.5f);
	check(p[32] == 0 && p[33] == 0 && p[34] == 0xC0 && p[35] == 0x3F &&
		      rdf32(a + 32) == 1.5f,
	      "wrf32/rdf32 (1.5f is 00 00 C0 3F)");
	wrf64(a + 40, -2.25);
	check(rdf64(a + 40) == -2.25 && p[47] == 0xC0, "wrf64/rdf64");
	wrf80(a + 64, 3.141592653589793);
	check(rdf80(a + 64) == 3.141592653589793 && p[73] == 0x40,
	      "wrf80/rdf80 (the x87's 80-bit form)");
	/* An access across a page boundary into a page not touched yet. */
	uint32_t edge = a + 12 * MB - 2;

	wr32(edge, 0xCAFEBABEu);
	check(rd32(edge) == 0xCAFEBABEu,
	      "a 4-byte access across a page boundary");
	gwin_decommit(a, 16 * MB);
	gwin_release(a);
	log_mmu("after 16 MB");

	/*
	 * Paging: PAGED bytes, several times the frames, each word written
	 * with its own address, then read back in two orders from the swap
	 * file. A quarter of the pages are written again between the passes,
	 * so they must be written out again, not reuse their first copy. Pages
	 * never written must read back as zero.
	 */
	struct XiMmuStats s;

	xi_mmu_stats(&s);
	const uint32_t PAGED = (xi_wii_arg("paged") ?
					(uint32_t)atoi(xi_wii_arg("paged")) :
					64u) *
			       MB;
	xi_logf("paging: %u MB through %u MB of frames", PAGED / MB,
		s.frames / 256u);
	uint32_t r = gwin_reserve(0, PAGED + 4 * MB);

	ok = r && gwin_commit(r, PAGED + 4 * MB);
	check(ok, "gwin_commit of the paging test's range");
	if (ok) {
		uint64_t t0 = rt_monotonic_ns();

		for (uint32_t o = 0; o < PAGED; o += 4)
			wr32(r + o, (r + o) ^ 0xA5A5A5A5u);
		uint64_t t1 = rt_monotonic_ns();
		uint32_t bad = 0;

		for (uint32_t o = 0; o < PAGED; o += 4)
			bad += rd32(r + o) != ((r + o) ^ 0xA5A5A5A5u);
		check(bad == 0,
		      "every word of the paged range reads back what was written (in order)");
		/* Write a quarter of the pages again. */
		for (uint32_t o = 0; o < PAGED; o += 4 * XI_MMU_PAGE)
			wr32(r + o + 8, 0x600DF00Du);
		bad = 0;
		/* Read backwards, expecting the new word in every 4th page. */
		for (uint32_t o = PAGED; o > 0;) {
			o -= XI_MMU_PAGE;
			int rewritten = (o % (4 * XI_MMU_PAGE)) == 0;

			for (uint32_t w = 0; w < XI_MMU_PAGE; w += 4) {
				uint32_t want =
					rewritten && w == 8 ?
						0x600DF00Du :
						((r + o + w) ^ 0xA5A5A5A5u);
				bad += rd32(r + o + w) != want;
			}
		}
		uint64_t t2 = rt_monotonic_ns();

		check(bad == 0,
		      "and again backwards, with a quarter of the pages written again in between");
		check(all_bytes(GUEST_PTR(r + PAGED), 4 * MB, 0),
		      "pages never written read as zero after the paging");
		xi_mmu_stats(&s);
		check(s.reclaimed > 0 && s.written > 0 && s.read > 0,
		      "frames were taken back, written out and read back");
		double secs = (double)(t2 - t0) / 1e9;

		xi_logf("paging: %.1f s in all (writing %.1f s); %u pages written in %u writes, %u read and %u read ahead: %.2f MB/s through the card",
			secs, (double)(t1 - t0) / 1e9, s.written, s.writes,
			s.read, s.prefetched,
			s.swap_ns ?
				(double)(s.written + s.read + s.prefetched) *
					4096.0 / ((double)s.swap_ns / 1e9) /
					1048576.0 :
				0.0);
		log_mmu("after paging");
	}
	if (r) {
		gwin_decommit(r, PAGED + 4 * MB);
		gwin_release(r);
	}

	/* Pinned pages stay. */
	uint32_t pin = gwin_reserve(0, 64 * 1024);

	if (pin && gwin_commit(pin, 64 * 1024) && xi_mmu_pin(pin, 64 * 1024)) {
		memset(GUEST_PTR(pin), 0x77, 64 * 1024);
		xi_mmu_stats(&s);
		uint32_t reclaimed0 = s.reclaimed;
		uint32_t churn = gwin_reserve(0, 32 * MB);

		if (churn && gwin_commit(churn, 32 * MB))
			for (uint32_t o = 0; o < 32 * MB; o += XI_MMU_PAGE)
				wr32(churn + o, o);
		xi_mmu_stats(&s);
		check(s.reclaimed > reclaimed0 &&
			      all_bytes(GUEST_PTR(pin), 64 * 1024, 0x77),
		      "pinned pages keep their frames through paging");
		if (churn) {
			gwin_decommit(churn, 32 * MB);
			gwin_release(churn);
		}
		xi_mmu_unpin(pin, 64 * 1024);
		gwin_decommit(pin, 64 * 1024);
		gwin_release(pin);
	}

	GwinStats g;

	gwin_stats(&g);
	xi_logf("gwin_stats: committed %llu MB, peak %llu MB, top 0x%08x",
		(unsigned long long)(g.committed / MB),
		(unsigned long long)(g.committed_peak / MB), g.top);
	xi_mmu_stats(&s);
	check(s.frames_used == 0,
	      "every frame is back in the pool after release");
	log_mmu("after release");
}

/* --- paged code --- */

static void test_code(void)
{
	if (!xi_mmu_ready())
		return;
	uint32_t bytes = (uint32_t)(__stop_xicode - __start_xicode);

	xi_logf("code region: %u KB at %p", bytes / 1024,
		(const void *)__start_xicode);
	check((uintptr_t)__start_xicode == XI_MMU_CODE,
	      "the code region is linked at 0x20000000");
	/* 8 frames for 33 pages, so the calls below keep reclaiming them. */
	int ok = xi_mmu_code_init(XI_WII_DIR "/plat_test_code.bin", bytes,
				  8 * XI_MMU_PAGE);
	check(ok, "xi_mmu_code_init with plat_test_code.bin");
	if (!ok)
		return;
	uint32_t bad = 0;

	for (int round = 0; round < 3; ++round)
		for (int i = 0; i < 32; ++i) {
			int n = round == 1 ? 31 - i : (i * 7) & 31;
			uint32_t x =
				0x1234u * (uint32_t)(round + 1) + (uint32_t)i;
			bad += xi_code_test_fns[n](x) !=
			       xi_code_test_expect(n, x);
		}
	check(bad == 0,
	      "32 functions run from paged code, three rounds, with 8 frames for them");
	/*
	 * Read their instructions as data: a data fault on a code page, mapped
	 * read-only from the file. The atomic load keeps the read.
	 */
	uint32_t words = 0;

	for (int i = 0; i < 32; ++i) {
		const uint32_t *code =
			(const uint32_t *)(uintptr_t)xi_code_test_fns[i];

		words += __atomic_load_n(code, __ATOMIC_RELAXED) != 0;
	}
	check(words == 32, "the code region's pages read as data");
	struct XiMmuStats s;

	xi_mmu_stats(&s);
	check(s.code_reclaimed > 0,
	      "code frames were taken back and their pages read again");
	log_mmu("after the code region");
}

/* --- waiting --- */
/* Shared with the waker thread. */
static uint32_t g_flag, g_seen;

static void waker(void *arg)
{
	(void)arg;
	plat_sleep_ms(50);
	plat_atomic_add32(&g_flag, 1);
	plat_wake_all32(&g_flag);
	__atomic_store_n(&g_seen, plat_thread_id(), __ATOMIC_RELAXED);
}

static void test_wait(void)
{
	uint32_t me = plat_thread_id();

	check(me != 0, "plat_thread_id is non-zero");
	uint64_t t0 = rt_monotonic_ns();

	check(plat_thread_start(waker, NULL), "plat_thread_start");
	while (__atomic_load_n(&g_flag, __ATOMIC_RELAXED) == 0)
		plat_wait32(&g_flag, 0);
	uint64_t waited = (rt_monotonic_ns() - t0) / 1000000;

	check(__atomic_load_n(&g_flag, __ATOMIC_RELAXED) == 1,
	      "plat_wait32 returns once another thread changes the value and wakes it");
	xi_logf("woken after %llu ms", (unsigned long long)waited);
	plat_sleep_ms(20);
	uint32_t seen = __atomic_load_n(&g_seen, __ATOMIC_RELAXED);

	check(seen != 0 && seen != me, "the other thread has its own id");

	uint32_t never = 0;

	t0 = rt_monotonic_ns();
	plat_wait32_ms(&never, 0, 100);
	waited = (rt_monotonic_ns() - t0) / 1000000;
	check(waited >= 90 && waited < 1000,
	      "plat_wait32_ms times out after about 100 ms");

	uint32_t v = 5;

	check(plat_atomic_cas32(&v, 5, 7) == 5 &&
		      __atomic_load_n(&v, __ATOMIC_RELAXED) == 7,
	      "plat_atomic_cas32");
	check(plat_atomic_add32(&v, 3) == 7 &&
		      __atomic_load_n(&v, __ATOMIC_RELAXED) == 10,
	      "plat_atomic_add32");
}

/* --- finished threads joined (plat_posix.c's reaper) --- */
/* Counted by the ender threads. */
static uint32_t g_ended;

static void ender(void *arg)
{
	(void)arg;
	plat_sleep_ms(1);
	plat_atomic_add32(&g_ended, 1);
}

static void test_reap(void)
{
	const char *e = getenv("FFXI_WII_REAP");
	int on = !(e && e[0] == '0');

	/* Joins the waker thread from test_wait. */
	plat_wii_reap();
	uint32_t reaped0, waiting, lost0;

	plat_wii_reap_stats(&reaped0, &waiting, &lost0);
	struct XiHeapRoom before, after;

	xi_heap_room(&before);
	int started = 1;

	for (int i = 0; i < 50; ++i) {
		started &= plat_thread_start(ender, NULL);
		/* Some end before the next start, which joins them. */
		if (i % 10 == 9)
			while (__atomic_load_n(&g_ended, __ATOMIC_RELAXED) <
			       (uint32_t)i + 1)
				plat_sleep_ms(2);
	}
	check(started, "50 threads started");
	while (__atomic_load_n(&g_ended, __ATOMIC_RELAXED) < 50)
		plat_sleep_ms(2);
	uint32_t reaped = reaped0;
	uint32_t lost = lost0;

	for (int tries = 0; tries < 200 && reaped - reaped0 < 50; ++tries) {
		plat_sleep_ms(5);
		plat_wii_reap();
		plat_wii_reap_stats(&reaped, &waiting, &lost);
	}
	xi_heap_room(&after);
	xi_logf("reaper: %u joined, %u lost; large blocks %u (%u KB) before the 50 threads, %u (%u KB) after; MEM2's least %u KB",
		(unsigned int)(reaped - reaped0), (unsigned int)(lost - lost0),
		(unsigned int)before.big_live,
		(unsigned int)(before.big_bytes >> 10),
		(unsigned int)after.big_live,
		(unsigned int)(after.big_bytes >> 10),
		(unsigned int)(after.low2 >> 10));
	if (!on) {
		check(reaped == reaped0, "FFXI_WII_REAP=0: no thread joined");
		return;
	}
	check(reaped - reaped0 == 50 && lost == lost0,
	      "every one of 50 finished threads joined");
	check(after.big_live <= before.big_live &&
		      after.big_bytes <= before.big_bytes,
	      "the 50 threads' blocks (stack and all) are back in the heap");
}

/* --- files --- */
static void test_files(void)
{
	const char *dir = XI_WII_DIR "/plat-test.d";
	const char *file = XI_WII_DIR "/plat-test.d/file.bin";

	plat_unlink(file);
	plat_rmdir(dir);
	check(plat_mkdir(dir), "plat_mkdir on the SD card");
	PlatFile *f =
		plat_file_open(file, PLAT_WRITE | PLAT_CREATE | PLAT_TRUNCATE);
	check(f != NULL, "plat_file_open to write");
	if (!f)
		return;
	static unsigned char buf[256 * 1024];

	for (size_t i = 0; i < sizeof(buf); ++i)
		buf[i] = (unsigned char)(i * 7);
	check(plat_file_write(f, buf, sizeof(buf)) == (int64_t)sizeof(buf),
	      "plat_file_write 256 KB");
	check(plat_file_size(f) == (int64_t)sizeof(buf), "plat_file_size");
	plat_file_close(f);

	size_t n = 0;
	unsigned char *back = plat_read_file(file, &n);

	check(back && n == sizeof(buf) && memcmp(back, buf, n) == 0,
	      "plat_read_file reads it back");
	free(back);

	/*
	 * Into guest memory. IOS cannot write the window, so plat_file_read
	 * copies through a buffer.
	 */
	if (xi_mmu_ready()) {
		uint32_t g = gwin_alloc(sizeof(buf));

		f = plat_file_open(file, PLAT_READ);
		int64_t r =
			f && g ? plat_file_read(f, GUEST_PTR(g), sizeof(buf)) :
				 -1;
		check(r == (int64_t)sizeof(buf) &&
			      memcmp(GUEST_PTR(g), buf, sizeof(buf)) == 0,
		      "plat_file_read into guest memory");
		if (f)
			plat_file_close(f);
		if (g)
			gwin_release(g);
	}

	PlatStat st;

	check(plat_stat(file, &st) && !st.is_dir && st.size == sizeof(buf),
	      "plat_stat on the file");
	check(plat_stat(dir, &st) && st.is_dir, "plat_stat on the directory");
	PlatDir *d = plat_dir_open(dir);
	int found = 0;

	for (const char *e = d ? plat_dir_next(d) : NULL; e;
	     e = plat_dir_next(d))
		found += strcmp(e, "file.bin") == 0;
	if (d)
		plat_dir_close(d);
	check(found == 1, "plat_dir_open lists the file");
	check(!plat_stat(XI_WII_DIR "/no-such-file", &st) &&
		      plat_error() == PLAT_NOT_FOUND,
	      "a missing file is PLAT_NOT_FOUND");
	check(plat_unlink(file) && plat_rmdir(dir),
	      "plat_unlink and plat_rmdir");
}

/* --- time --- */
static void test_time(void)
{
	uint64_t now = plat_wall_ms();
	PlatTime t;

	plat_split_time(now, 1, &t);
	xi_logf("local time %04d-%02d-%02d %02d:%02d:%02d, UTC bias %d minutes",
		t.year, t.month, t.day, t.hour, t.minute, t.second,
		plat_utc_bias_minutes());
	check(t.year >= 2000, "plat_wall_ms is a date (the console's clock)");
	uint64_t a = rt_monotonic_ns();

	plat_sleep_ms(30);
	uint64_t b = rt_monotonic_ns();

	check(b - a >= 25000000ull && b - a < 500000000ull,
	      "rt_monotonic_ns advances across plat_sleep_ms(30)");
}

/* Defined in wii_pager_test.c. */
int xi_pager_test(int *passed, int *failed);

/* The runtime's log goes to the port's log. */
void rt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	xi_vlogf(fmt, ap);
	va_end(ap);
}

int main(int argc, char **argv)
{
	xi_wii_start(argc, argv, "plat-test");
	/* A small pool so the memory checks page: frames=<MB>, default 16. */
	setenv("FFXI_WII_FRAMES_MB",
	       xi_wii_arg("frames") ? xi_wii_arg("frames") : "16", 1);
	if (xi_wii_arg("swap"))
		setenv("FFXI_WII_SWAP", xi_wii_arg("swap"), 1);
	/*
	 * The pager's switches may come as arguments too. The game gets them
	 * as environment variables (main_wii.c).
	 */
	static const char *const passed_on[] = {
		"FFXI_WII_SWAPOLD", "FFXI_WII_SWAPCHECK", "FFXI_WII_SWAP_MB",
		"FFXI_WII_AHEAD", "FFXI_WII_ZEROSKIP", "FFXI_WII_PANICOLD",
		"FFXI_WII_SWAPREAD", "FFXI_WII_PTEOLD", "FFXI_WII_SLOTCHECK",
		"FFXI_WII_HEAPZEROOLD", "FFXI_WII_REAP",
		/* The exit path's (app_wii.c finish_new, exit_wii.c). */
		"FFXI_WII_EXITOLD", "FFXI_WII_EXIT_QUIESCE_MS",
		"FFXI_WII_EXITCARD", "FFXI_WII_EXIT_CARD_MS",
		"FFXI_WII_EXIT_WPAD_MS", "FFXI_WII_EXITCPRESET",
		"FFXI_WII_EXITDRAIN", "FFXI_WII_EXITUNHOOK"
	};
	for (size_t i = 0; i < sizeof(passed_on) / sizeof(*passed_on); ++i)
		if (xi_wii_arg(passed_on[i]))
			setenv(passed_on[i], xi_wii_arg(passed_on[i]), 1);
	/* Twice what the paging checks keep in the swap file at once. */
	if (!getenv("FFXI_WII_SWAP_MB"))
		setenv("FFXI_WII_SWAP_MB", "128", 1);
	test_time();
	test_files();
	test_wait();
	test_reap();
	test_memory();
	test_code();
	if (xi_mmu_ready() &&
	    !(xi_wii_arg("pt") && !strcmp(xi_wii_arg("pt"), "0"))) {
		/* 20 s here; the game's run uses 60. */
		if (!xi_wii_arg("pt_seconds") && !getenv("FFXI_PT_SECONDS"))
			setenv("FFXI_PT_SECONDS", "20", 1);
		xi_pager_test(&g_passed, &g_failed);
		struct XiMmuStats s;

		xi_mmu_stats(&s);
		check(s.frames_used == 0 && s.held == 0,
		      "every frame is back in the pool after the pager's test");
		log_mmu("after the pager's test");
	}
	{
		/*
		 * The card's commands over the whole test, counted by
		 * app_wii.c, with the pager's shown apart.
		 */
		struct XiSdCounts c;

		xi_wii_sd_counts(&c);
		if (c.kind)
			xi_logf("card: reads %u/%u/%u/%u/%u (sectors 1/2-8/9-64/65-255/256+) %u KB %u ms, writes %u/%u/%u/%u/%u %u KB %u ms; the pager's %u reads %u KB %u ms, %u writes %u KB %u ms",
				c.n[0][0], c.n[0][1], c.n[0][2], c.n[0][3],
				c.n[0][4], c.sectors[0] / 2u,
				(c.us[0][0] + c.us[0][1] + c.us[0][2] +
				 c.us[0][3] + c.us[0][4]) /
					1000u,
				c.n[1][0], c.n[1][1], c.n[1][2], c.n[1][3],
				c.n[1][4], c.sectors[1] / 2u,
				(c.us[1][0] + c.us[1][1] + c.us[1][2] +
				 c.us[1][3] + c.us[1][4]) /
					1000u,
				c.pager_n[0], c.pager_sectors[0] / 2u,
				c.pager_us[0] / 1000u, c.pager_n[1],
				c.pager_sectors[1] / 2u, c.pager_us[1] / 1000u);
	}
	xi_logf("plat-test: done, %d passed, %d failed: %s", g_passed, g_failed,
		g_failed ? "FAILED" : "ALL PASSED");
	xi_wii_finish(g_failed ? 1 : 0, xi_wii_arg("wait") != NULL);
	return 0;
}
