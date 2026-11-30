/*
 * Stress test of the pager (mmu_wii.c), on a console or in Dolphin. The
 * plat-test runs it after its own checks, with the pool cut to a few frames
 * (xi_mmu_test_hold). The game's program runs it instead of the game when
 * FFXI_WII_PAGERTEST=1 is among its arguments (main_wii.c), so it runs with
 * the game's build, pool and swap file.
 *
 * A tiny pool (frames=64: 256 KB) sits under several MB of pages, so nearly
 * every touch reclaims a frame. Each page holds its page number (word 0), a
 * generation (1), the number's complement (2), the writer's tag (3) and a hash
 * of the three. A page that comes back with another page's bytes, an old
 * generation or zeros shows which. A "zeros" generation means all zeros: a
 * changed page of zeros the pager may skip writing (FFXI_WII_ZEROSKIP), or a
 * page decommitted and committed again.
 *
 * The threads stay below the watchdog's priority (FFXI_WII_WD_PRIO, 75), so
 * its time limit, HOME and fatal-error exit still work while they spin.
 *
 * Phases:
 *  0. dvm, card: libdvm's disc cache without the pager. wii_dvm_cases.h over
 *     a disc in memory, then straddling clusters through the card's mount and
 *     FatFs. pt_dvm=0 and pt_card=0 skip them.
 *  1. fill: every page written once and read back, one thread.
 *  2. race: thread X faults page P from the swap file and waits for the card.
 *     Thread Y touches P meanwhile and waits for the slow path's lock. X maps
 *     and writes P, then Y maps P again. P must keep one PTE. A churn of reads
 *     then reuses every frame and P is read: a second PTE would still map P's
 *     old frame, now another page's. FFXI_WII_PTEOLD=1 should fail this.
 *  3. zeros: pages read from the swap file and zeroed are reclaimed without a
 *     write (copy freed, F_SWAP cleared). Other pages then reuse the slots,
 *     and the zeroed pages must still read as zeros.
 *  3b. discard (FFXI_WII_DISCARD, xi_mmu_freed): a freed heap block's whole
 *     pages, some in frames, some in the swap file, one pinned, are discarded
 *     as host64.c's hooks do. They read back as zeros (or keep their bytes
 *     with count or check), and the pages around stay intact. A free merged
 *     into a larger block discards only the pages it gave back.
 *  4. stress: workers A, B, C (66, 64, 62) verify and rewrite their own pages
 *     under a "guest lock". R (64) reads files into guest memory as ReadFile
 *     does, without the lock, every other time from a read-only .dat at an
 *     odd offset. D (63) decommits and recommits, or discards, a chunk of its
 *     own as VirtualFree and VirtualAlloc do. M (72) reads others' pages every
 *     2 ms as the sound mixer does. Half the reads go to a page a writer is
 *     at, so two threads often fault one page at once.
 *  4b. clean: the stress again with the write-behind cleaner on
 *     (FFXI_WII_CLEAN, clean_ahead.h). No page may stay marked, and the
 *     cleaner must not give up. pt_clean=0 skips it.
 *  5. final: every page checked against its last generation, and the page
 *     table audited: one PTE per page, each to its own frame.
 *  6. straddle: a 4-byte lwbrx across a page boundary, with the second page
 *     never touched, then in the swap file. Checks that the access completes
 *     by itself and which page the DSI names.
 *
 * Options are pt_<key>=value arguments or FFXI_PT_<KEY> variables: frames
 * (64), pages (2048, the stress range), rounds (48, the race), churn (4 x
 * frames, at least 256), seconds (60, the stress), swapmb (64: the stress
 * stops once this much went to the swap file), guestlock (1), seed (1),
 * straddle (1), stop (0; 1 stops the stress at the first mismatch), audit (5:
 * seconds between page table audits, each with interrupts off for a few ms),
 * swap (the game's run only: the swap file). The pager's own FFXI_WII_*
 * switches apply as in the game.
 *
 * Prints one PASS or FAIL line per check, MISMATCH lines for the first
 * mismatches, then a "pager-test: done, ..." line.
 */
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dvm.h>
#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "app_wii.h"
#include "mmu_wii.h"
#include "plat.h"
#include "tls_wii.h"

#define PAGE XI_MMU_PAGE
/* The test's pages start here: churn, race, stress, then the others. */
#define BASE 0x01000000u
#define CHUNK 8u /* pages a stress writer owns in a row */
#define WORKERS 5u /* A, B, C, R, D own chunks in turn */
#define DECOMMITTER 4u /* D's index */
#define LOGGED 8u /* mismatches logged in full, each phase */
#define ZPAGES 32u /* the zeros phase's pages */
#define DPAGES 40u /* the discard phase's pages */
/* Set in a page's generation: the page is all zeros. */
#define GEN_ZERO 0x80000000u

#define TAG_FILL 0xF111u
#define TAG_X 0x0E0Au
#define TAG_A 0x000Au
#define TAG_R 0x000Fu
#define TAG_D 0x000Du

static inline uint32_t *page_ptr(uint32_t page)
{
	return (uint32_t *)(uintptr_t)(page * PAGE);
}

/*
 * Guest pages are read and written only through these, so every access
 * really happens and can fault, even when another thread changes the page.
 */
static inline uint32_t rd(const uint32_t *w, uint32_t k)
{
	return __atomic_load_n(&w[k], __ATOMIC_RELAXED);
}

static inline void wr(uint32_t *w, uint32_t k, uint32_t v)
{
	__atomic_store_n(&w[k], v, __ATOMIC_RELAXED);
}

static inline uint32_t rd8(uint32_t ea)
{
	return __atomic_load_n((const uint8_t *)(uintptr_t)ea,
			       __ATOMIC_RELAXED);
}

/* --- options --- */
static const char *opt_s(const char *key)
{
	char arg[48];

	snprintf(arg, sizeof(arg), "pt_%s", key);
	const char *v = xi_wii_arg(arg);

	if (v)
		return v;
	char env[64] = "FFXI_PT_";
	size_t n = strlen(env);

	for (const char *k = key; *k && n + 1 < sizeof(env); ++k)
		env[n++] = (char)(*k >= 'a' && *k <= 'z' ? *k - 32 : *k);
	env[n] = 0;
	return getenv(env);
}

static uint32_t opt_u(const char *key, uint32_t def)
{
	const char *v = opt_s(key);

	return v && *v ? (uint32_t)strtoul(v, NULL, 0) : def;
}

/* --- the log, one line at a time from any thread --- */
static mutex_t g_log_lock;

static void pt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void pt_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	LWP_MutexLock(g_log_lock);
	xi_vlogf(fmt, ap);
	LWP_MutexUnlock(g_log_lock);
	va_end(ap);
}

static int g_passed, g_failed;

static void check(int ok, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...)
{
	char what[400];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(what, sizeof(what), fmt, ap);
	va_end(ap);
	pt_log("%s %s", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

static uint32_t ms_now(void)
{
	return (uint32_t)ticks_to_millisecs(gettime());
}

/*
 * --- 0. the card's cache, without the pager ---
 *
 * libdvm 2.1.0's disc cache reloads a page it holds when one transfer misses
 * on the page before it. That caused stale swap pages that looked like pager
 * bugs. Our programs link dvm_cache_fix.c instead. "dvm" runs
 * wii_dvm_cases.h over a disc in memory. "card" does the same through the
 * card's own mount and FatFs.
 */
#define DC_CHECK check
#define DC_ALLOC_ALIGNED(bytes) memalign(32, (bytes))
#include "wii_dvm_cases.h"

/*
 * For each cluster k of a written and synced file: empty the cache by reading
 * another file, write k's last sector (its page cached and changed), then read
 * cluster k whole in one FatFs call, and that sector alone. On a card whose
 * clusters straddle libdvm's pages (Dolphin's images have 8 KB clusters from
 * sector 545 or 1032), one cluster in four is the bug's transfer. Elsewhere
 * this cannot fail, and the log says so.
 */
#define CC_CLUSTERS 32u
/* Pages read from the other file: xiwl's mount caches 16, libdvm's own 4. */
#define CC_EVICT 24u

static void cc_fill(uint32_t *w, uint32_t sector, uint32_t gen)
{
	for (uint32_t k = 0; k < 128u; ++k)
		w[k] = k == 0 ? sector :
		       k == 1 ? gen :
				(sector * 0x9E3779B1u) ^ (gen * 0x85EBCA77u) ^
					k;
}

static int cc_same(const uint32_t *w, uint32_t sector, uint32_t gen)
{
	for (uint32_t k = 0; k < 128u; ++k) {
		uint32_t want = k == 0 ? sector :
				k == 1 ? gen :
					 (sector * 0x9E3779B1u) ^
						 (gen * 0x85EBCA77u) ^ k;
		if (w[k] != want)
			return 0;
	}
	return 1;
}

static void card_check(void)
{
	struct XiSdLayout ly;

	xi_wii_sd_layout(&ly);
	uint32_t cs = ly.cluster_sectors >= 1u && ly.cluster_sectors <= 128u ?
			      ly.cluster_sectors :
			      16u;
	uint32_t cl = cs * 512u;
	uint32_t ps = ly.page_sectors ? ly.page_sectors : 64u;
	uint32_t straddles = 0;

	/* Count clusters that start in a page and end past it. */
	for (uint32_t k = 0; ly.cluster_sectors && k < ps; ++k) {
		uint32_t off = (ly.data_sector + k * cs) % ps;

		straddles += off != 0 && off + cs > ps;
	}
	uint32_t stale = 0, again = 0, lost = 0, first = ~0u;
	uint8_t *buf = (uint8_t *)memalign(32, cl > 32768u ? cl : 32768u);
	uint32_t *gen = (uint32_t *)calloc(CC_CLUSTERS * cs, sizeof(*gen));
	int fd = open(XI_WII_DIR "/pager_card.bin", O_RDWR | O_CREAT | O_TRUNC,
		      0644);
	int ev = open(XI_WII_DIR "/pager_evict.bin", O_RDWR | O_CREAT | O_TRUNC,
		      0644);
	int ok = buf && gen && fd >= 0 && ev >= 0;

	/* Generation 0 everywhere, one cluster per write. */
	for (uint32_t k = 0; ok && k < CC_CLUSTERS; ++k) {
		for (uint32_t s = 0; s < cs; ++s)
			cc_fill((uint32_t *)(buf + s * 512u), k * cs + s, 0);
		ok = write(fd, buf, cl) == (ssize_t)cl;
	}
	memset(buf, 0, 32768u);
	for (uint32_t e = 0; ok && e < CC_EVICT; ++e)
		ok = write(ev, buf, 32768u) == 32768;
	ok = ok && fsync(fd) == 0 && fsync(ev) == 0;
	for (uint32_t k = 0; ok && k + 1u < CC_CLUSTERS; ++k) {
		/* Push the test file's pages out of the cache. */
		for (uint32_t e = 0; ok && e < CC_EVICT; ++e)
			ok = lseek(ev, (off_t)e * 32768, SEEK_SET) >= 0 &&
			     read(ev, buf, 4096) == 4096;
		uint32_t last = k * cs + cs - 1u;

		gen[last] = k + 1u;
		cc_fill((uint32_t *)buf, last, gen[last]);
		ok = ok && lseek(fd, (off_t)last * 512, SEEK_SET) >= 0 &&
		     write(fd, buf, 512) == 512;
		ok = ok && lseek(fd, (off_t)k * cl, SEEK_SET) >= 0 &&
		     read(fd, buf, cl) == (ssize_t)cl;
		if (ok && !cc_same((const uint32_t *)(buf + (cs - 1u) * 512u),
				   last, gen[last])) {
			if (first == ~0u)
				first = k;
			const uint32_t *got =
				(const uint32_t *)(buf + (cs - 1u) * 512u);

			if (++stale <= 4u)
				pt_log("card: cluster %u read whole: its last sector (%u) holds gen %u (sector %u), want gen %u",
				       (unsigned int)k, (unsigned int)last,
				       (unsigned int)got[1],
				       (unsigned int)got[0],
				       (unsigned int)gen[last]);
		}
		ok = ok && lseek(fd, (off_t)last * 512, SEEK_SET) >= 0 &&
		     read(fd, buf, 512) == 512;
		again += ok && !cc_same((const uint32_t *)buf, last, gen[last]);
	}
	ok = ok && fsync(fd) == 0;
	for (uint32_t k = 0; ok && k < CC_CLUSTERS; ++k) {
		ok = lseek(fd, (off_t)k * cl, SEEK_SET) >= 0 &&
		     read(fd, buf, cl) == (ssize_t)cl;
		for (uint32_t s = 0; ok && s < cs; ++s)
			lost += !cc_same((const uint32_t *)(buf + s * 512u),
					 k * cs + s, gen[k * cs + s]);
	}
	pt_log("card: clusters of %u KB, the data at sector %u, pages of %u sectors: %u of every %u clusters straddle a page%s",
	       (unsigned int)(cs / 2u), (unsigned int)ly.data_sector,
	       (unsigned int)ps, (unsigned int)straddles, (unsigned int)ps,
	       !ly.cluster_sectors ? " (the layout not known)" :
	       straddles	   ? "" :
				     " (so the next check cannot fail here)");
	check(ok, "card: the check's files written, read and synced");
	check(ok && stale == 0 && again == 0 && lost == 0,
	      "card: a cluster read after a write of its last sector reads that write (%u of %u clusters did not, first %d; %u read it stale again alone; %u sectors wrong after a sync)%s",
	      (unsigned int)stale, (unsigned int)(CC_CLUSTERS - 1u),
	      first == ~0u ? -1 : (int)first, (unsigned int)again,
	      (unsigned int)lost,
	      stale ? ": libdvm's cache reloaded a page it held (libdvm 2.1.0's dvm_cache.o linked, not wii/dvm_cache_fix.c?)" :
		      "");
	if (fd >= 0)
		close(fd);
	if (ev >= 0)
		close(ev);
	unlink(XI_WII_DIR "/pager_card.bin");
	unlink(XI_WII_DIR "/pager_evict.bin");
	free(buf);
	free(gen);
}

/* --- the ranges and the generations --- */
static uint32_t g_frames, g_pages, g_rounds, g_churn;
static uint32_t g_p0; /* BASE's page */
/* First pages of churn, race, stress, zeros, discard, straddle; the end. */
static uint32_t g_r0, g_r1, g_r2, g_rz, g_rd, g_r3, g_end;
/* By page - g_p0: the generation last written, 0 for never. */
static uint32_t *g_gen;
/* Read by every thread for its mismatch lines. */
static const char *g_phase = "init";

static inline uint32_t *gen_of(uint32_t page)
{
	return &g_gen[page - g_p0];
}

static inline uint32_t pat(uint32_t page, uint32_t gen, uint32_t k)
{
	uint32_t x = page * 0x9E3779B1u ^ gen * 0x85EBCA77u ^ k * 0xC2B2AE3Du;

	x ^= x >> 15;
	x *= 0x2C1B3C6Du;
	return x ^ (x >> 12);
}

static void fill_words(uint32_t *w, uint32_t page, uint32_t gen, uint32_t tag)
{
	wr(w, 0, page);
	wr(w, 1, gen);
	wr(w, 2, ~page);
	wr(w, 3, tag);
	for (uint32_t k = 4; k < PAGE / 4; ++k)
		wr(w, k, pat(page, gen, k));
}

/* The page's next generation. A zeros generation keeps its count. */
static inline uint32_t next_gen(uint32_t page)
{
	return (*gen_of(page) & ~GEN_ZERO) + 1u;
}

static void fill_page(uint32_t page, uint32_t tag)
{
	uint32_t g = next_gen(page);

	fill_words(page_ptr(page), page, g, tag);
	*gen_of(page) = g;
}

/* Makes the page all zeros: a changed page of zeros, for the pager. */
static void zero_page(uint32_t page)
{
	uint32_t *w = page_ptr(page);

	for (uint32_t k = 0; k < PAGE / 4; ++k)
		wr(w, k, 0);
	*gen_of(page) |= GEN_ZERO;
}

/* --- mismatches --- */
struct Bad {
	const char *phase;
	const char *who;
	uint32_t page, want_gen, got_page, got_gen, word, got, want;
	char holds[96];
};
/* Mismatches in all, and in this phase. Any thread adds to them. */
static uint32_t g_bad, g_bad_phase;
static struct Bad g_first;

static inline uint32_t nbad(void)
{
	return __atomic_load_n(&g_bad, __ATOMIC_RELAXED);
}

static void set_phase(const char *name)
{
	__atomic_store_n(&g_phase, name, __ATOMIC_RELAXED);
	__atomic_store_n(&g_bad_phase, 0, __ATOMIC_RELAXED);
}

static int whole_copy(const uint32_t *w, uint32_t page, uint32_t gen)
{
	if (rd(w, 0) != page || rd(w, 1) != gen || rd(w, 2) != ~page)
		return 0;
	for (uint32_t k = 4; k < PAGE / 4; ++k)
		if (rd(w, k) != pat(page, gen, k))
			return 0;
	return 1;
}

static void describe(const uint32_t *w, char *out, size_t n)
{
	uint32_t w0 = rd(w, 0);
	uint32_t w1 = rd(w, 1);
	uint32_t zero = 1;

	for (uint32_t k = 0; k < PAGE / 4 && zero; ++k)
		zero = rd(w, k) == 0;
	if (zero)
		snprintf(out, n, "zeros (a fresh frame's)");
	else if (w0 >= g_p0 && w0 < g_end && whole_copy(w, w0, w1))
		snprintf(out, n, "a whole copy of page %05x at gen %u%s",
			 (unsigned int)w0, (unsigned int)w1,
			 w1 == *gen_of(w0) ? " (that page's current bytes)" :
					     " (an older generation of it)");
	else
		snprintf(
			out, n,
			"words %08x %08x %08x %08x (not a page of this test, or torn)",
			(unsigned int)w0, (unsigned int)w1,
			(unsigned int)rd(w, 2), (unsigned int)rd(w, 3));
}

static void flag_text(uint32_t f, char *out)
{
	out[0] = f & XI_MMU_PF_DIRTY ? 'D' : '-';
	out[1] = f & XI_MMU_PF_SWAP ? 'S' : '-';
	out[2] = f & XI_MMU_PF_PIN ? 'P' : '-';
	out[3] = f & XI_MMU_PF_BUSY ? 'B' : '-';
	out[4] = f & XI_MMU_PF_CLEANING ? 'C' : '-';
	out[5] = 0;
}

static void log_page(const char *what, uint32_t page)
{
	struct XiMmuPage pi;

	xi_mmu_page_info(page * PAGE, &pi);
	char fl[6];

	flag_text(pi.flags, fl);
	pt_log("  %s page %05x: committed %u, frame %u (phys %08x), flags %s, slot %u, %u PTE(s): %08x %08x",
	       what, (unsigned int)page, (unsigned int)pi.committed,
	       (unsigned int)pi.frame, (unsigned int)pi.frame_phys, fl,
	       (unsigned int)pi.slot, (unsigned int)pi.ptes,
	       (unsigned int)pi.w1[0], (unsigned int)pi.w1[1]);
}

static void mismatch(const char *who, uint32_t page, uint32_t want_gen,
		     uint32_t word, uint32_t got, uint32_t want)
{
	uint32_t n = __atomic_add_fetch(&g_bad, 1u, __ATOMIC_SEQ_CST);

	if (__atomic_add_fetch(&g_bad_phase, 1u, __ATOMIC_SEQ_CST) > LOGGED)
		return;
	const uint32_t *w = page_ptr(page);
	struct Bad b;

	b.phase = __atomic_load_n(&g_phase, __ATOMIC_RELAXED);
	b.who = who;
	b.page = page;
	b.want_gen = want_gen;
	b.got_page = rd(w, 0);
	b.got_gen = rd(w, 1);
	b.word = word;
	b.got = got;
	b.want = want;
	describe(w, b.holds, sizeof(b.holds));
	if (n == 1)
		g_first = b;
	pt_log("MISMATCH #%u (%s, thread %s, %u ms): page %05x (ea %08x): expected gen %u%s, actual gen %u; word %u is %08x, want %08x; the page holds %s, last written by %04x",
	       (unsigned int)n, b.phase, who, (unsigned int)ms_now(),
	       (unsigned int)page, (unsigned int)(page * PAGE),
	       (unsigned int)(want_gen & ~GEN_ZERO),
	       want_gen & GEN_ZERO ? " (all zeros)" : "",
	       (unsigned int)b.got_gen, (unsigned int)word, (unsigned int)got,
	       (unsigned int)want, b.holds, (unsigned int)rd(w, 3));
	log_page("the pager's", page);
	if (b.got_page != page && b.got_page >= g_p0 && b.got_page < g_end)
		log_page("whose bytes it holds:", b.got_page);
}

/* Checks one word; logs a mismatch and returns 1 when it is wrong. */
static int check_word(const char *who, uint32_t page, uint32_t gen, uint32_t k,
		      uint32_t want)
{
	uint32_t v = rd(page_ptr(page), k);

	if (v == want)
		return 0;
	mismatch(who, page, gen, k, v, want);
	return 1;
}

/*
 * Returns 0 when the page holds (page, gen), or zeros for a zeros generation.
 * Otherwise logs one mismatch and returns 1.
 */
static int verify_page(uint32_t page, uint32_t gen, const char *who)
{
	if (gen & GEN_ZERO) {
		for (uint32_t k = 0; k < PAGE / 4; ++k)
			if (check_word(who, page, gen, k, 0))
				return 1;
		return 0;
	}
	if (check_word(who, page, gen, 0, page) ||
	    check_word(who, page, gen, 1, gen) ||
	    check_word(who, page, gen, 2, ~page))
		return 1;
	for (uint32_t k = 4; k < PAGE / 4; ++k)
		if (check_word(who, page, gen, k, pat(page, gen, k)))
			return 1;
	return 0;
}

/*
 * Checks another thread's page by word 0 only: the page number, which every
 * generation keeps.
 */
static int peek_page(uint32_t page, const char *who)
{
	uint32_t v = rd(page_ptr(page), 0);

	if (v == page)
		return 0;
	mismatch(who, page, *gen_of(page), 0, v, page);
	return 1;
}

static uint32_t verify_range(uint32_t lo, uint32_t hi, const char *who)
{
	uint32_t bad = 0;

	for (uint32_t p = lo; p < hi; ++p)
		bad += verify_page(p, *gen_of(p), who);
	return bad;
}

/* --- the pager's numbers --- */
static void log_mmu(const char *when)
{
	struct XiMmuStats s;

	xi_mmu_stats(&s);
	pt_log("mmu %s: %u of %u frames used, %u fast faults, %u slow, %u PTE evictions, %u refused; %u reclaimed, %u written in %u writes, %u read (+%u read ahead), %llu ms on the card; %u inserts over a PTE already there, %u DSIs on a mapped page (last DAR %08x); R %s, C %s",
	       when, (unsigned int)s.frames_used, (unsigned int)s.frames,
	       (unsigned int)s.faults, (unsigned int)s.slow,
	       (unsigned int)s.evictions, (unsigned int)s.refused,
	       (unsigned int)s.reclaimed, (unsigned int)s.written,
	       (unsigned int)s.writes, (unsigned int)s.read,
	       (unsigned int)s.prefetched,
	       (unsigned long long)(s.swap_ns / 1000000u),
	       (unsigned int)s.dup_pte, (unsigned int)s.dsi_mapped,
	       (unsigned int)s.last_dsi_mapped_dar,
	       s.hw_ref ? "kept" : "not kept",
	       s.hw_change ? "kept" : "not kept");
}

static uint32_t audit_bad(const struct XiMmuAudit *a)
{
	return a->duplicates + a->unframed + a->wrong_frame + a->uncommitted;
}

static void log_audit(const char *when, const struct XiMmuAudit *a)
{
	pt_log("audit %s: %u data PTEs; %u duplicates (%u to another frame), %u of pages with no frame, %u to the wrong frame, %u of uncommitted pages; first %08x (word 1 %08x, its page's frame %08x)",
	       when, (unsigned int)a->data_ptes, (unsigned int)a->duplicates,
	       (unsigned int)a->dup_other_frame, (unsigned int)a->unframed,
	       (unsigned int)a->wrong_frame, (unsigned int)a->uncommitted,
	       (unsigned int)(a->first_bad_ea & ~0xFFFu),
	       (unsigned int)a->first_bad_w1,
	       (unsigned int)a->first_bad_frame_phys);
}

/* --- threads at a priority of their own --- */
struct Worker {
	const char *name;
	int prio, index;
	void (*fn)(struct Worker *w);
	uint32_t rng, ops;
	pthread_t t;
};
static sem_t g_ready;

static uint32_t rnd(struct Worker *w)
{
	uint32_t x = w->rng;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	w->rng = x;
	return x;
}

static void *worker_entry(void *p)
{
	struct Worker *w = (struct Worker *)p;

	/* plat_file_read's host buffer is thread-local. */
	xi_tls_thread_init();
	LWP_SetThreadPriority(LWP_GetSelf(), (u32)w->prio);
	LWP_SemPost(g_ready);
	w->fn(w);
	xi_tls_thread_exit();
	return NULL;
}

static int worker_start(struct Worker *w)
{
	pthread_attr_t a;

	pthread_attr_init(&a);
	/* Room for the slow path's frame, then libfat and IOS under fread. */
	pthread_attr_setstacksize(&a, 128u << 10);
	int r = pthread_create(&w->t, &a, worker_entry, w);

	pthread_attr_destroy(&a);
	if (r != 0) {
		pt_log("FAIL a thread (%s) could not be made", w->name);
		++g_failed;
		return 0;
	}
	/*
	 * A pthread starts at the lowest priority. Wait until it has set its
	 * own.
	 */
	LWP_SemWait(g_ready);
	return 1;
}

/*
 * Reads the whole churn range, so every frame is reclaimed and handed out
 * again without anything written.
 */
static void churn(const char *who)
{
	for (uint32_t p = g_r0; p < g_r0 + g_churn; ++p)
		verify_page(p, *gen_of(p), who);
}

/* --- 2. the race --- */
static sem_t g_y_go, g_x_go;
/* Handed from X to Y; the semaphores order them. */
static uint32_t g_target, g_race_over;
static uint32_t g_raced, g_skipped, g_two_ptes, g_stale, g_aliased;

static void race_x(struct Worker *w)
{
	(void)w;
	for (uint32_t r = 0; r < g_rounds; ++r) {
		uint32_t p = g_r1 + r;

		/* Also takes back p's frame if a read-ahead gave it one. */
		churn("x-churn");
		struct XiMmuPage pi;

		xi_mmu_page_info(p * PAGE, &pi);
		if (pi.frame || pi.ptes || !(pi.flags & XI_MMU_PF_SWAP)) {
			if (++g_skipped <= 3)
				log_page(
					"race: skipped (not in the swap file alone)",
					p);
			continue;
		}
		struct XiMmuStats s0, s1;

		xi_mmu_stats(&s0);
		__atomic_store_n(&g_target, p, __ATOMIC_RELAXED);
		/* Y is ready, but runs only once X waits. */
		LWP_SemPost(g_y_go);
		/* A swap read in the slow path: X waits for the card. */
		(void)rd(page_ptr(p), 0);
		/* Generation 2, through the PTE X's fault made. */
		fill_page(p, TAG_X);
		/* Y waited for the slow path's lock, then mapped p. */
		LWP_SemWait(g_x_go);
		xi_mmu_stats(&s1);
		/* Both X's and Y's faults took the slow path. */
		int raced = s1.slow - s0.slow >= 2u;

		g_raced += (uint32_t)raced;
		xi_mmu_page_info(p * PAGE, &pi);
		if (pi.ptes > 1 && ++g_two_ptes <= 3) {
			pt_log("race round %u: page %05x has %u PTEs after two threads faulted it at once (%u inserts over a PTE so far)",
			       (unsigned int)r, (unsigned int)p,
			       (unsigned int)pi.ptes, (unsigned int)s1.dup_pte);
			log_page("race:", p);
		}
		verify_page(p, *gen_of(p), "x");
		/* Reclaim p's frame (one PTE dropped) for other pages. */
		churn("x-churn");
		xi_mmu_page_info(p * PAGE, &pi);
		if (!pi.frame && pi.ptes) {
			if (++g_stale <= 3) {
				pt_log("race round %u: page %05x lost its frame, yet %u PTE(s) still map it",
				       (unsigned int)r, (unsigned int)p,
				       (unsigned int)pi.ptes);
				log_page("race:", p);
			}
		}
		g_aliased +=
			(uint32_t)verify_page(p, *gen_of(p), "x-after-churn");
		if ((r & 7u) == 7u)
			pt_log("race: %u rounds, %u raced, %u left two PTEs, %u a PTE without a frame, %u read another page's bytes",
			       (unsigned int)(r + 1u), (unsigned int)g_raced,
			       (unsigned int)g_two_ptes, (unsigned int)g_stale,
			       (unsigned int)g_aliased);
	}
	__atomic_store_n(&g_race_over, 1, __ATOMIC_RELAXED);
	LWP_SemPost(g_y_go);
}

static void race_y(struct Worker *w)
{
	for (;;) {
		LWP_SemWait(g_y_go);
		if (__atomic_load_n(&g_race_over, __ATOMIC_RELAXED))
			break;
		/* Finds the page F_BUSY and waits for the slow path's lock. */
		peek_page(__atomic_load_n(&g_target, __ATOMIC_RELAXED),
			  w->name);
		LWP_SemPost(g_x_go);
	}
}

/* --- 4. the stress --- */
static uint32_t g_stop;
static uint32_t g_guestlock;
static mutex_t g_guest;
/*
 * The page each writer is at. Half the peeks go there, as a game object
 * sharing a page with a read buffer's tail would.
 */
static uint32_t g_cur[WORKERS];

static inline int stopped(void)
{
	return __atomic_load_n(&g_stop, __ATOMIC_RELAXED);
}

static uint32_t peek_target(struct Worker *w)
{
	uint32_t r = rnd(w);
	uint32_t c =
		__atomic_load_n(&g_cur[(r >> 1) % WORKERS], __ATOMIC_RELAXED);
	uint32_t t = (r & 1u) && c ? c : g_r2 + (r >> 3) % g_pages;

	/*
	 * Skip D's chunks, which may be decommitted, and a chunk's last page,
	 * which may be zeros. A peek needs the page number in word 0.
	 */
	if ((t - g_r2) / CHUNK % WORKERS == DECOMMITTER)
		t -= CHUNK;
	if ((t - g_r2) % CHUNK == CHUNK - 1u)
		t -= 1u;
	return t;
}

static uint32_t own_chunk(struct Worker *w)
{
	uint32_t chunks = g_pages / CHUNK;
	uint32_t mine = (chunks + WORKERS - 1u - (uint32_t)w->index) / WORKERS;
	/* Half from a hot few. */
	uint32_t pick = (rnd(w) & 1u) ? rnd(w) % (mine < 8u ? mine : 8u) :
					rnd(w) % mine;
	return pick * WORKERS + (uint32_t)w->index;
}

static void stress_worker(struct Worker *w)
{
	while (!stopped()) {
		if (g_guestlock)
			LWP_MutexLock(g_guest);
		for (int k = 0; k < 8 && !stopped(); ++k) {
			uint32_t p =
				g_r2 + own_chunk(w) * CHUNK + rnd(w) % CHUNK;

			__atomic_store_n(&g_cur[w->index], p, __ATOMIC_RELAXED);
			verify_page(p, *gen_of(p), w->name);
			uint32_t r = rnd(w);

			/* A changed page of zeros, for FFXI_WII_ZEROSKIP. */
			if ((r & 15u) == 1u && (p - g_r2) % CHUNK == CHUNK - 1u)
				zero_page(p);
			else if (r & 1u)
				fill_page(p, TAG_A + (uint32_t)w->index);
			for (int j = 0; j < 2; ++j)
				peek_page(peek_target(w), w->name);
			++w->ops;
		}
		if (g_guestlock)
			LWP_MutexUnlock(g_guest);
		if ((rnd(w) & 7u) == 0)
			plat_sleep_ms(1);
		else
			LWP_YieldThread();
	}
}

/*
 * The reader's DAT path, every other time: writes the bytes to pager_rf.dat
 * after `skew` bytes, opens it read only, and reads from `skew` into the
 * window, so both ends are part sectors. In the game's run this is
 * plat_posix.c's sector-direct read, unless FFXI_WII_DATDIRECT=0.
 */
static int64_t reader_dat(struct Worker *w, const uint8_t *buf, uint32_t n,
			  uint32_t p0)
{
	static const uint8_t pad[1024];
	uint32_t skew = rnd(w) % 1000u;
	int64_t got = -1;
	PlatFile *o = plat_file_open(XI_WII_DIR "/pager_rf.dat",
				     PLAT_WRITE | PLAT_CREATE | PLAT_TRUNCATE);
	if (!o)
		return -1;
	int ok = plat_file_write(o, pad, skew) == (int64_t)skew &&
		 plat_file_write(o, buf, n * PAGE) == (int64_t)(n * PAGE);
	plat_file_close(o);
	PlatFile *f =
		ok ? plat_file_open(XI_WII_DIR "/pager_rf.dat", PLAT_READ) :
		     NULL;
	if (f && plat_file_size(f) == (int64_t)(skew + n * PAGE) &&
	    plat_file_seek(f, skew, 0) == (int64_t)skew)
		got = plat_file_read(f, (void *)(uintptr_t)(p0 * PAGE),
				     n * PAGE);
	if (f)
		plat_file_close(f);
	return got;
}

/*
 * ReadFile's path: the bytes come from the card through plat_file_read's host
 * buffer and a memcpy into the window, without the guest lock.
 */
static void stress_reader(struct Worker *w)
{
	PlatFile *f = plat_file_open(XI_WII_DIR "/pager_rf.bin",
				     PLAT_READ | PLAT_WRITE | PLAT_CREATE |
					     PLAT_TRUNCATE);
	uint8_t *buf = (uint8_t *)memalign(32, CHUNK * PAGE);

	if (!f || !buf) {
		pt_log("FAIL the reader: no file (%s) or no buffer",
		       XI_WII_DIR "/pager_rf.bin");
		++g_failed;
		free(buf);
		if (f)
			plat_file_close(f);
		return;
	}
	while (!stopped()) {
		uint32_t p0 = g_r2 + own_chunk(w) * CHUNK;
		uint32_t n = 1u + rnd(w) % CHUNK;

		for (uint32_t i = 0; i < n; ++i) {
			verify_page(p0 + i, *gen_of(p0 + i), w->name);
			fill_words((uint32_t *)(buf + i * PAGE), p0 + i,
				   next_gen(p0 + i), TAG_R);
		}
		int64_t got = -1;

		/* A page the copy will write. */
		__atomic_store_n(&g_cur[w->index], p0 + rnd(w) % n,
				 __ATOMIC_RELAXED);
		if (w->ops & 1u)
			got = reader_dat(w, buf, n, p0);
		else if (plat_file_seek(f, 0, 0) == 0 &&
			 plat_file_write(f, buf, n * PAGE) ==
				 (int64_t)(n * PAGE) &&
			 plat_file_seek(f, 0, 0) == 0)
			got = plat_file_read(f, (void *)(uintptr_t)(p0 * PAGE),
					     n * PAGE);
		if (got != (int64_t)(n * PAGE)) {
			pt_log("FAIL the reader: a %u-page write and read of its file gave %lld",
			       (unsigned int)n, (long long)got);
			++g_failed;
			break;
		}
		for (uint32_t i = 0; i < n; ++i) {
			*gen_of(p0 + i) = next_gen(p0 + i);
			verify_page(p0 + i, *gen_of(p0 + i), w->name);
		}
		++w->ops;
		plat_sleep_ms(rnd(w) % 3u);
	}
	plat_file_close(f);
	free(buf);
}

/*
 * VirtualFree's decommit and VirtualAlloc's commit of one of D's chunks, under
 * the guest lock as k32's are. Its frames, copies and PTEs go while the others
 * fault and read ahead, and the pages come back as zeros, which gwin.c's fresh
 * blocks rely on.
 */
static void stress_decommit(struct Worker *w)
{
	while (!stopped()) {
		uint32_t p0 = g_r2 + own_chunk(w) * CHUNK;

		if (g_guestlock)
			LWP_MutexLock(g_guest);
		for (uint32_t i = 0; i < CHUNK; ++i)
			verify_page(p0 + i, *gen_of(p0 + i), w->name);
		int mode = xi_mmu_discard_mode();
		int freed = mode != XI_MMU_DISCARD_OFF && (w->ops & 1u);

		/*
		 * As a freed heap block: its header is in the page before, the
		 * next block's in the page after.
		 */
		if (freed) {
			xi_mmu_freed(p0 * PAGE, (p0 + CHUNK) * PAGE,
				     p0 * PAGE - 0x20u, (p0 + CHUNK) * PAGE);
		} else {
			xi_mmu_decommit(p0 * PAGE, CHUNK * PAGE);
			xi_mmu_commit(p0 * PAGE, CHUNK * PAGE);
		}
		for (uint32_t i = 0; i < CHUNK; ++i) {
			if (!freed || mode == XI_MMU_DISCARD_ON)
				*gen_of(p0 + i) |= GEN_ZERO;
			verify_page(p0 + i, *gen_of(p0 + i), w->name);
			if (rnd(w) & 1u)
				fill_page(p0 + i, TAG_D);
		}
		if (g_guestlock)
			LWP_MutexUnlock(g_guest);
		++w->ops;
		plat_sleep_ms(1u + rnd(w) % 4u);
	}
}

static void stress_mixer(struct Worker *w)
{
	while (!stopped()) {
		plat_sleep_ms(2);
		for (int j = 0; j < 8; ++j)
			peek_page(peek_target(w), w->name);
		++w->ops;
	}
}

/* --- 6. straddling accesses --- */
/* Shared with the probe thread. g_probe_done publishes g_probe_val. */
static uint32_t g_probe_ea, g_probe_val, g_probe_done, g_probe_stuck;

static void probe(struct Worker *w)
{
	(void)w;
	uint32_t ea = __atomic_load_n(&g_probe_ea, __ATOMIC_RELAXED);
	uint32_t v;

	__asm__ volatile("lwbrx %0,0,%1" : "=r"(v) : "r"(ea) : "memory");
	__atomic_store_n(&g_probe_val, v, __ATOMIC_RELAXED);
	__atomic_store_n(&g_probe_done, 1, __ATOMIC_RELEASE);
}

static inline int probe_done(void)
{
	return __atomic_load_n(&g_probe_done, __ATOMIC_ACQUIRE);
}

static void straddle_one(const char *what, uint32_t first)
{
	uint32_t ea = first * PAGE + PAGE - 2u;
	uint32_t second = first + 1u;
	/* The first page is mapped already. */
	uint32_t want_lo = rd8(ea) | rd8(ea + 1u) << 8;
	struct XiMmuStats s0, s1;
	struct XiMmuAudit a0, a1;

	xi_mmu_stats(&s0);
	xi_mmu_audit(&a0);
	log_page("straddle, before: first", first);
	log_page("straddle, before: second", second);
	pt_log("straddle (%s): an lwbrx at %08x (a crash here: the access is not done by the hardware)",
	       what, (unsigned int)ea);
	__atomic_store_n(&g_probe_ea, ea, __ATOMIC_RELAXED);
	__atomic_store_n(&g_probe_done, 0, __ATOMIC_RELAXED);
	/*
	 * Below the beat writer's 40, so a probe that spins cannot keep the
	 * beat lines off the card.
	 */
	struct Worker pw = { "probe", 30, 0, probe, 1, 0, 0 };

	if (!worker_start(&pw))
		return;
	uint32_t t0 = ms_now();

	while (!probe_done() && ms_now() - t0 < 3000u)
		plat_sleep_ms(10);
	int by_itself = probe_done() != 0;

	if (!by_itself) {
		/*
		 * Map the second page from here with an aligned access, whose
		 * DSI names it. That lets the probe's retry through.
		 */
		pt_log("straddle (%s): no progress in 3 s; the second page touched from another thread",
		       what);
		(void)rd(page_ptr(second), 0);
		t0 = ms_now();
		while (!probe_done() && ms_now() - t0 < 3000u)
			plat_sleep_ms(10);
	}
	if (probe_done()) {
		pthread_join(pw.t, NULL);
	} else {
		/*
		 * Still retrying: keep its pages committed, or its next DSI
		 * would end on libogc's crash screen.
		 */
		pt_log("FAIL straddle (%s): the probe is still stuck after the second page was touched; the straddle's pages are left committed",
		       what);
		g_probe_stuck = 1;
	}
	xi_mmu_stats(&s1);
	xi_mmu_audit(&a1);
	uint32_t want = want_lo | rd8(second * PAGE) << 16 |
			rd8(second * PAGE + 1u) << 24;
	uint32_t named_first = s1.dsi_mapped - s0.dsi_mapped;

	pt_log("INFO straddle (%s): %u DSI(s) on the mapped first page (last DAR %08x), %u fast faults, %u slow: the DSI's DAR names the %s page; the page table %u -> %u duplicates",
	       what, (unsigned int)named_first,
	       (unsigned int)s1.last_dsi_mapped_dar,
	       (unsigned int)(s1.faults - s0.faults),
	       (unsigned int)(s1.slow - s0.slow),
	       named_first ? "FIRST (already mapped)" : "second (missing)",
	       (unsigned int)a0.duplicates, (unsigned int)a1.duplicates);
	log_page("straddle, after: first", first);
	log_page("straddle, after: second", second);
	check(by_itself, "straddle (%s): the access completed by itself", what);
	uint32_t got = __atomic_load_n(&g_probe_val, __ATOMIC_RELAXED);

	check(probe_done() && got == want,
	      "straddle (%s): it finished and read %08x, want %08x", what,
	      (unsigned int)got, (unsigned int)want);
	check(a1.duplicates == a0.duplicates,
	      "straddle (%s): no duplicate PTE made", what);
}

/* --- the test --- */
/*
 * The stress (phase 4, and 4b with the cleaner on). Runs for `seconds` or
 * until `swapmb` MB went to the swap file, whichever comes first.
 */
static void stress_pass(const char *label, uint32_t seconds, uint32_t swapmb,
			uint32_t seed, uint32_t audit_every,
			uint32_t stop_at_bad)
{
	set_phase(label);
	uint32_t bad0 = nbad();
	struct Worker ws[6] = {
		{ "A", 66, 0, stress_worker, seed * 13u + 1u, 0, 0 },
		{ "B", 64, 1, stress_worker, seed * 17u + 1u, 0, 0 },
		{ "C", 62, 2, stress_worker, seed * 19u + 1u, 0, 0 },
		{ "R", 64, 3, stress_reader, seed * 23u + 1u, 0, 0 },
		{ "D", 63, (int)DECOMMITTER, stress_decommit, seed * 31u + 1u,
		  0, 0 },
		{ "M", 72, 0, stress_mixer, seed * 29u + 1u, 0, 0 },
	};
	int started[6] = { 0 };

	__atomic_store_n(&g_stop, 0, __ATOMIC_RELAXED);
	for (int i = 0; i < 6; ++i)
		started[i] = worker_start(&ws[i]);
	uint32_t t0 = ms_now();
	struct XiMmuStats s_start;

	/* swapmb counts from here, after the plat-test's own paging. */
	xi_mmu_stats(&s_start);
	struct PlatWiiFileStats fs_start;

	plat_wii_file_stats(&fs_start);
	struct XiMmuAudit au;
	uint32_t audit_seen = 0;
	uint32_t last_beat = 0;
	uint32_t last_audit = 0;

	for (;;) {
		plat_sleep_ms(1000);
		uint32_t secs = (ms_now() - t0) / 1000u;
		struct XiMmuStats s;

		xi_mmu_stats(&s);
		/* Interrupts go off for a few ms, so not every second. */
		if (audit_every && secs - last_audit >= audit_every) {
			last_audit = secs;
			xi_mmu_audit(&au);
			if (audit_bad(&au) != audit_seen) {
				audit_seen = audit_bad(&au);
				log_audit("(changed)", &au);
				if (au.first_bad_ea)
					log_page("audit's first:",
						 au.first_bad_ea / PAGE);
			}
		}
		if (secs - last_beat >= 5u) {
			last_beat = secs;
			pt_log("%s %u s: ops A %u B %u C %u R %u D %u M %u; %u mismatches; mmu %u slow, %u read, %u written, %u inserts over a PTE, %u zeros not written",
			       label, (unsigned int)secs,
			       (unsigned int)ws[0].ops, (unsigned int)ws[1].ops,
			       (unsigned int)ws[2].ops, (unsigned int)ws[3].ops,
			       (unsigned int)ws[4].ops, (unsigned int)ws[5].ops,
			       (unsigned int)(nbad() - bad0),
			       (unsigned int)s.slow, (unsigned int)s.read,
			       (unsigned int)s.written, (unsigned int)s.dup_pte,
			       (unsigned int)s.zero_skipped);
		}
		if (secs >= seconds ||
		    (uint64_t)(s.written - s_start.written) * PAGE >=
			    (uint64_t)swapmb << 20 ||
		    (stop_at_bad && nbad() != bad0))
			break;
	}
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	for (int i = 0; i < 6; ++i)
		if (started[i])
			pthread_join(ws[i].t, NULL);
	{
		struct PlatWiiFileStats fs_end;

		plat_wii_file_stats(&fs_end);
		pt_log("%s: the reader's files: %u reads sector-direct (%u KB, %u fell back to libfat), %u through libfat",
		       label,
		       (unsigned int)(fs_end.direct_reads -
				      fs_start.direct_reads),
		       (unsigned int)((fs_end.direct_bytes -
				       fs_start.direct_bytes) >>
				      10),
		       (unsigned int)(fs_end.direct_failed -
				      fs_start.direct_failed),
		       (unsigned int)(fs_end.libfat_reads -
				      fs_start.libfat_reads));
	}
	check(nbad() == bad0,
	      "%s: %u s, ops A %u B %u C %u R %u D %u M %u, no mismatch (%u)",
	      label, (unsigned int)((ms_now() - t0) / 1000u),
	      (unsigned int)ws[0].ops, (unsigned int)ws[1].ops,
	      (unsigned int)ws[2].ops, (unsigned int)ws[3].ops,
	      (unsigned int)ws[4].ops, (unsigned int)ws[5].ops,
	      (unsigned int)(nbad() - bad0));
	char when[48];

	snprintf(when, sizeof(when), "after the %s", label);
	log_mmu(when);
}

int xi_pager_test(int *passed, int *failed)
{
	g_passed = 0;
	g_failed = 0;
	LWP_MutexInit(&g_log_lock, false);
	LWP_MutexInit(&g_guest, false);
	LWP_SemInit(&g_ready, 0, 64);
	LWP_SemInit(&g_y_go, 0, 4);
	LWP_SemInit(&g_x_go, 0, 4);
	/* Above the workers, below the stream's 70 and the watchdog's 75. */
	LWP_SetThreadPriority(LWP_GetSelf(), 68);

	g_frames = opt_u("frames", 64);
	g_pages = opt_u("pages", 2048) / CHUNK * CHUNK;
	g_rounds = opt_u("rounds", 48);
	g_churn = opt_u("churn", 0);
	if (!g_churn)
		g_churn = g_frames * 4u > 256u ? g_frames * 4u : 256u;
	uint32_t seconds = opt_u("seconds", 60);
	uint32_t swapmb = opt_u("swapmb", 64);
	uint32_t seed = opt_u("seed", 1);
	uint32_t do_straddle = opt_u("straddle", 1);
	uint32_t stop_at_bad = opt_u("stop", 0);
	uint32_t audit_every = opt_u("audit", 5);

	g_guestlock = opt_u("guestlock", 1);
	const char *swap = opt_s("swap");

	if (!swap || !*swap)
		swap = getenv("FFXI_WII_SWAP");
	/* The kept swap file, as plat_posix.c's plat_window uses. */
	if (!swap || !*swap)
		swap = XI_WII_DIR "/swap.bin";
	g_frames = g_frames < 16u ? 16u : g_frames;
	if (g_churn > 1024u)
		g_churn = 1024u;
	if (g_rounds > 1024u)
		g_rounds = 1024u;
	if (g_pages < WORKERS * CHUNK * 2u)
		g_pages = WORKERS * CHUNK * 2u;
	if (g_pages > 0x8000u)
		g_pages = 0x8000u;
	g_p0 = BASE / PAGE;
	g_r0 = g_p0;
	g_r1 = g_p0 + 1024u;
	g_r2 = g_p0 + 2048u;
	g_rz = g_r2 + (g_pages + 255u) / 256u * 256u + 256u;
	g_rd = g_rz + ZPAGES + 256u;
	g_r3 = g_rd + DPAGES + 256u;
	g_end = g_r3 + 4u;
	g_probe_stuck = 0;
	pt_log("pager-test: %u frames (%u KB), %u churn pages, %u race rounds, %u stress pages for %u s (to %u MB of swap), guest lock %s, seed %u; swap %s",
	       (unsigned int)g_frames, (unsigned int)(g_frames * 4u),
	       (unsigned int)g_churn, (unsigned int)g_rounds,
	       (unsigned int)g_pages, (unsigned int)seconds,
	       (unsigned int)swapmb, g_guestlock ? "on" : "off",
	       (unsigned int)seed, swap);

	/* 0. The card's cache, before the pager is used. */
	if (opt_u("dvm", 1)) {
		set_phase("dvm");
		dc_run();
	}
	if (opt_u("card", 1)) {
		set_phase("card");
		card_check();
	}

	int held = 0;

	if (xi_mmu_ready()) {
		/*
		 * The plat-test's pool has every frame free by now. Cut it to
		 * frames= for the test, and give it back at the end.
		 */
		uint32_t usable = xi_mmu_test_hold(g_frames);

		held = 1;
		check(usable == g_frames,
		      "the pool cut to %u frames for the test (%u usable)",
		      (unsigned int)g_frames, (unsigned int)usable);
	} else if (!xi_mmu_init(g_frames * PAGE, swap)) {
		check(0, "xi_mmu_init with %u frames and a swap file",
		      (unsigned int)g_frames);
		*passed += g_passed;
		*failed += g_failed;
		return 1;
	}
	g_gen = (uint32_t *)calloc(g_end - g_p0, sizeof(*g_gen));
	int ok = g_gen && xi_mmu_commit(BASE, (g_end - g_p0) * PAGE);

	check(ok, "the test's %u pages committed at %08x",
	      (unsigned int)(g_end - g_p0), (unsigned int)BASE);
	if (!ok) {
		if (held)
			xi_mmu_test_hold(0);
		*passed += g_passed;
		*failed += g_failed;
		return 1;
	}
	log_mmu("at the start");

	/* 1. fill */
	set_phase("fill");
	uint32_t t0 = ms_now();
	uint32_t bad0 = nbad();

	for (uint32_t p = g_r0; p < g_r0 + g_churn; ++p)
		fill_page(p, TAG_FILL);
	for (uint32_t p = g_r1; p < g_r1 + g_rounds; ++p)
		fill_page(p, TAG_FILL);
	for (uint32_t p = g_r2; p < g_r2 + g_pages; ++p)
		fill_page(p, TAG_FILL);
	verify_range(g_r0, g_r0 + g_churn, "main");
	verify_range(g_r1, g_r1 + g_rounds, "main");
	verify_range(g_r2, g_r2 + g_pages, "main");
	check(nbad() == bad0,
	      "fill: %u pages written and read back through %u frames, one thread (%u ms)",
	      (unsigned int)(g_churn + g_rounds + g_pages),
	      (unsigned int)g_frames, (unsigned int)(ms_now() - t0));
	log_mmu("after the fill");

	/*
	 * 2. The race. X and Y run above this thread (68) but below the
	 * watchdog (FFXI_WII_WD_PRIO, 75), so a spinning pager cannot take the
	 * time limit, HOME and the beat lines with it.
	 */
	set_phase("race");
	bad0 = nbad();
	t0 = ms_now();
	const char *wd = getenv("FFXI_WII_WD_PRIO");
	int xp = (wd && atoi(wd) > 0 ? atoi(wd) : 75) - 1;

	xp = xp < 70 ? 70 : xp;
	struct Worker y = { "y", xp - 1, 0, race_y, seed * 7u + 1u, 0, 0 };
	struct Worker x = { "x", xp, 0, race_x, seed * 11u + 1u, 0, 0 };

	if (worker_start(&y) && worker_start(&x)) {
		pthread_join(x.t, NULL);
		pthread_join(y.t, NULL);
	}
	pt_log("race: %u rounds in %u ms, %u raced (the second thread waited for the first's slow path), %u skipped",
	       (unsigned int)g_rounds, (unsigned int)(ms_now() - t0),
	       (unsigned int)g_raced, (unsigned int)g_skipped);
	check(g_raced > 0,
	      "race: the second thread caught the first in the slow path (%u of %u rounds)",
	      (unsigned int)g_raced, (unsigned int)g_rounds);
	check(g_two_ptes == 0,
	      "race: one PTE per page after two threads fault it at once (%u of %u raced rounds left two)",
	      (unsigned int)g_two_ptes, (unsigned int)g_raced);
	check(g_stale == 0,
	      "race: no PTE left for a page whose frame was taken back (%u rounds left one)",
	      (unsigned int)g_stale);
	check(g_aliased == 0,
	      "race: every raced page reads its own bytes after its frame was reused (%u did not)",
	      (unsigned int)g_aliased);
	check(nbad() == bad0, "race: no mismatch (%u)",
	      (unsigned int)(nbad() - bad0));
	log_mmu("after the race");

	/*
	 * 3. Zeros: a changed page of zeros is not written, its copy is freed
	 * and F_SWAP cleared.
	 */
	set_phase("zeros");
	bad0 = nbad();
	{
		const char *zs = getenv("FFXI_WII_ZEROSKIP");
		int skip = !(zs && !strcmp(zs, "0"));
		struct XiMmuStats z0, z1;
		struct XiMmuPage pi;

		for (uint32_t p = g_rz; p < g_rz + ZPAGES; ++p)
			fill_page(p, TAG_FILL);
		/* Out to the swap file. */
		churn("main");
		/* Read back: each keeps its copy and F_SWAP. */
		verify_range(g_rz, g_rz + ZPAGES, "main");
		uint32_t with_copy = 0;

		/* Before the zeros: their faults may already reclaim some. */
		xi_mmu_stats(&z0);
		for (uint32_t p = g_rz; p < g_rz + ZPAGES; ++p) {
			xi_mmu_page_info(p * PAGE, &pi);
			with_copy += (pi.flags & XI_MMU_PF_SWAP) && pi.slot;
			zero_page(p);
		}
		/* Reclaim the changed zeros. */
		churn("main");
		xi_mmu_stats(&z1);
		uint32_t zd = z1.zero_dirty - z0.zero_dirty;
		uint32_t zk = z1.zero_skipped - z0.zero_skipped;
		uint32_t left = 0;
		uint32_t framed = 0;

		for (uint32_t p = g_rz; p < g_rz + ZPAGES; ++p) {
			xi_mmu_page_info(p * PAGE, &pi);
			framed += pi.frame != 0;
			left += (pi.flags & XI_MMU_PF_SWAP) || pi.slot;
		}
		pt_log("zeros: %u of %u pages had a copy in the swap file when made zeros; taken back %u changed pages of zeros, %u not written; %u still with a frame, %u with a copy (FFXI_WII_ZEROSKIP %s)",
		       (unsigned int)with_copy, (unsigned int)ZPAGES,
		       (unsigned int)zd, (unsigned int)zk, (unsigned int)framed,
		       (unsigned int)left, skip ? "on" : "=0");
		check(zd >= ZPAGES && zk == (skip ? zd : 0u),
		      "zeros: %u changed pages of zeros taken back (of %u), %u not written (want %s)",
		      (unsigned int)zd, (unsigned int)ZPAGES, (unsigned int)zk,
		      skip ? "all" : "none: FFXI_WII_ZEROSKIP=0");
		check(skip ? left == 0 : left == ZPAGES,
		      skip ? "zeros: none left a copy in the swap file (F_SWAP clear, no slot; %u did)" :
			     "zeros: each kept a copy in the swap file (FFXI_WII_ZEROSKIP=0; %u of them)",
		      (unsigned int)left);
		/*
		 * Let other pages' copies take the freed slots, then read the
		 * zeros. A zero page that still named a slot would read
		 * whatever page took it.
		 */
		uint32_t reuse = g_pages < 512u ? g_pages : 512u;

		for (uint32_t p = g_r2; p < g_r2 + reuse; ++p)
			fill_page(p, TAG_FILL);
		churn("main");
		uint32_t b0 = nbad();

		verify_range(g_rz, g_rz + ZPAGES, "main");
		verify_range(g_r2, g_r2 + reuse, "main");
		check(nbad() == b0,
		      "zeros: each read back as zeros after %u pages more went through the swap file (%u mismatches)",
		      (unsigned int)reuse, (unsigned int)(nbad() - b0));
		for (uint32_t p = g_rz; p < g_rz + ZPAGES; ++p)
			fill_page(p, TAG_FILL);
		churn("main");
		b0 = nbad();
		verify_range(g_rz, g_rz + ZPAGES, "main");
		check(nbad() == b0,
		      "zeros: filled again, through the swap file and read back (%u mismatches)",
		      (unsigned int)(nbad() - b0));
	}
	log_mmu("after the zeros");

	/* 3b. discard (FFXI_WII_DISCARD: xi_mmu_freed) */
	set_phase("discard");
	bad0 = nbad();
	{
		int mode = xi_mmu_discard_mode();
		const char *mname = mode == XI_MMU_DISCARD_ON	 ? "1" :
				    mode == XI_MMU_DISCARD_COUNT ? "count" :
				    mode == XI_MMU_DISCARD_CHECK ? "check" :
								   "0";
		struct XiMmuStats d0, d1;
		struct XiMmuPage pi;
		uint32_t lo = g_rd + 4u;
		uint32_t hi = g_rd + 36u;
		uint32_t pin = g_rd + 20u;

		for (uint32_t p = g_rd; p < g_rd + DPAGES; ++p)
			fill_page(p, TAG_FILL);
		/* Out to the swap file. */
		churn("main");
		/* Every other page back in a frame, unchanged. */
		for (uint32_t p = g_rd; p < g_rd + DPAGES; p += 2u)
			verify_page(p, *gen_of(p), "main");
		/* Some in a frame, changed. */
		for (uint32_t p = g_rd + 1u; p < g_rd + DPAGES; p += 4u)
			fill_page(p, TAG_FILL);
		xi_mmu_pin(pin * PAGE, PAGE);
		uint32_t framed = 0;
		uint32_t copies = 0;

		for (uint32_t p = lo; p < hi; ++p) {
			xi_mmu_page_info(p * PAGE, &pi);
			if (p != pin) {
				framed += pi.frame != 0;
				copies += pi.slot != 0;
			}
		}
		xi_mmu_stats(&d0);
		/*
		 * The block's header is at the end of page lo - 1, the next
		 * block's in page hi. Not merged.
		 */
		uint32_t head = (lo - 1u) * PAGE + 0x7E0u;
		uint32_t next = hi * PAGE + 0x100u;

		xi_mmu_freed(head + 0x20u, next, head, next);
		xi_mmu_stats(&d1);
		uint32_t ok_pages = 0;
		uint32_t kept = 0;

		for (uint32_t p = lo; p < hi; ++p) {
			xi_mmu_page_info(p * PAGE, &pi);
			if (p == pin)
				continue;
			if (mode == XI_MMU_DISCARD_ON)
				ok_pages += pi.committed && !pi.frame &&
					    !pi.slot &&
					    pi.flags == XI_MMU_PF_FREED;
			else if (mode != XI_MMU_DISCARD_OFF)
				ok_pages += pi.committed &&
					    (pi.flags & XI_MMU_PF_FREED) &&
					    pi.ptes == 0;
			else
				ok_pages += !(pi.flags & XI_MMU_PF_FREED);
		}
		xi_mmu_page_info(pin * PAGE, &pi);
		kept = !(pi.flags & XI_MMU_PF_FREED) && pi.frame;
		pt_log("discard (FFXI_WII_DISCARD=%s): %u pages of a freed block, %u in frames and %u with a swap copy (one pinned); %u as wanted; the pager: %u pages, %u frames, %u copies, %u skipped",
		       mname, (unsigned int)(hi - lo), (unsigned int)framed,
		       (unsigned int)copies, (unsigned int)ok_pages,
		       (unsigned int)(d1.freed_pages - d0.freed_pages),
		       (unsigned int)(d1.freed_frames - d0.freed_frames),
		       (unsigned int)(d1.freed_slots - d0.freed_slots),
		       (unsigned int)(d1.freed_skipped - d0.freed_skipped));
		check(ok_pages == hi - lo - 1u,
		      mode == XI_MMU_DISCARD_ON ?
			      "discard: every page of the block but the pinned one without a frame or a copy, committed, F_FREED alone" :
		      mode == XI_MMU_DISCARD_OFF ?
			      "discard: off, nothing marked" :
			      "discard: every page of the block but the pinned one marked, its PTE dropped");
		check(mode == XI_MMU_DISCARD_OFF ?
			      d1.freed_pages == d0.freed_pages :
			      d1.freed_pages - d0.freed_pages == hi - lo - 1u &&
				      d1.freed_skipped - d0.freed_skipped ==
					      1u &&
				      (mode != XI_MMU_DISCARD_ON ||
				       (d1.freed_frames - d0.freed_frames ==
						framed &&
					d1.freed_slots - d0.freed_slots ==
						copies &&
					d0.slots_live - d1.slots_live ==
						copies)),
		      "discard: the pager's counts (pages, the pinned one skipped, frames and copies given back, slots in use)");
		check(kept, "discard: the pinned page left as it was");
		/*
		 * The pages around and the pinned one are intact. The block's
		 * pages are zeros (1) or keep their bytes (count, check, 0).
		 */
		uint32_t b0 = nbad();

		xi_mmu_unpin(pin * PAGE, PAGE);
		verify_range(g_rd, lo, "main");
		verify_range(hi, g_rd + DPAGES, "main");
		verify_page(pin, *gen_of(pin), "main");
		check(nbad() == b0,
		      "discard: the pages holding the block's header and the next one's, the others around and the pinned one hold their bytes");
		for (uint32_t p = lo; p < hi; ++p)
			if (p != pin && mode == XI_MMU_DISCARD_ON)
				*gen_of(p) |= GEN_ZERO;
		xi_mmu_stats(&d0);
		b0 = nbad();
		verify_range(lo, hi, "main");
		xi_mmu_stats(&d1);
		check(nbad() == b0,
		      mode == XI_MMU_DISCARD_ON ?
			      "discard: the block's pages read back as zeros" :
			      "discard: the block's pages read back with their bytes");
		if (mode != XI_MMU_DISCARD_OFF)
			check(d1.freed_touched - d0.freed_touched ==
					      hi - lo - 1u &&
				      (mode != XI_MMU_DISCARD_CHECK ||
				       d1.freed_stale - d0.freed_stale ==
					       hi - lo - 1u),
			      mode == XI_MMU_DISCARD_CHECK ?
				      "discard: each page's first touch counted, a load of its bytes as stale" :
				      "discard: each page's first touch counted");
		/*
		 * Fill again and send through the swap file, where other pages'
		 * copies take the freed slots. Every page must be right.
		 */
		for (uint32_t p = lo; p < hi; ++p)
			fill_page(p, TAG_FILL);
		uint32_t reuse = g_pages < 512u ? g_pages : 512u;

		for (uint32_t p = g_r2; p < g_r2 + reuse; ++p)
			fill_page(p, TAG_FILL);
		churn("main");
		b0 = nbad();
		verify_range(g_rd, g_rd + DPAGES, "main");
		verify_range(g_r2, g_r2 + reuse, "main");
		verify_range(g_rz, g_rz + ZPAGES, "main");
		check(nbad() == b0,
		      "discard: filled again, through the swap file with others, every page right (%u mismatches)",
		      (unsigned int)(nbad() - b0));
		/*
		 * A free merged into a larger free block discards only the
		 * pages it gave back.
		 */
		if (mode == XI_MMU_DISCARD_ON) {
			/* Brings some of them into frames. */
			for (uint32_t p = g_rd; p < g_rd + DPAGES; ++p)
				verify_page(p, *gen_of(p), "main");
			uint32_t gave = (g_rd + 10u) * PAGE + 0x100u;
			uint32_t gave_end = (g_rd + 12u) * PAGE + 0x40u;
			uint32_t gone = 0;
			uint32_t left = 0;

			xi_mmu_freed(g_rd * PAGE + 0x20u,
				     (g_rd + DPAGES) * PAGE, gave, gave_end);
			for (uint32_t p = g_rd + 1u; p < g_rd + DPAGES; ++p) {
				xi_mmu_page_info(p * PAGE, &pi);
				int in = p >= g_rd + 10u && p <= g_rd + 12u;

				if (in) {
					gone += pi.flags == XI_MMU_PF_FREED &&
						!pi.frame && !pi.slot;
					*gen_of(p) |= GEN_ZERO;
				} else {
					left += !(pi.flags & XI_MMU_PF_FREED);
				}
			}
			b0 = nbad();
			verify_range(g_rd, g_rd + DPAGES, "main");
			check(gone == 3u && left == DPAGES - 4u && nbad() == b0,
			      "discard: merged into a larger free block, only the three pages it gave back went (%u; %u others kept)",
			      (unsigned int)gone, (unsigned int)left);
			for (uint32_t p = g_rd + 10u; p <= g_rd + 12u; ++p)
				fill_page(p, TAG_FILL);
		}
	}
	check(nbad() == bad0, "discard: no mismatch (%u)",
	      (unsigned int)(nbad() - bad0));
	log_mmu("after the discard");

	/* 4. the stress */
	stress_pass("stress", seconds, swapmb, seed, audit_every, stop_at_bad);
	bad0 = nbad();

	/*
	 * 4b. The stress with the write-behind cleaner (FFXI_WII_CLEAN) on.
	 * Skipped when the run had it on from the start, since every phase
	 * above then had it. clean=0 leaves it out; clean_n (the pool's frames)
	 * and clean_seconds (15) set it.
	 */
	if (opt_u("clean", 1)) {
		set_phase("clean");
		int had = xi_mmu_clean_get() != 0;
		uint32_t cn = opt_u("clean_n", g_frames);
		uint32_t cs = opt_u("clean_seconds", 15);

		cs = cs > seconds ? seconds : cs;
		if (!had && !xi_mmu_clean_set(cn)) {
			pt_log("clean: the cleaner cannot run here (the log says why): its phase left out");
		} else {
			struct XiMmuStats c0, c1;

			xi_mmu_stats(&c0);
			if (!had)
				stress_pass("cleanstress", cs, swapmb,
					    seed + 101u, audit_every,
					    stop_at_bad);
			xi_mmu_stats(&c1);
			uint32_t marked = 0;

			if (!had) {
				/* Returns once the batch in flight is done. */
				xi_mmu_clean_set(0);
				for (uint32_t p = g_r2; p < g_r2 + g_pages;
				     ++p) {
					struct XiMmuPage pi;

					xi_mmu_page_info(p * PAGE, &pi);
					marked += (pi.flags &
						   XI_MMU_PF_CLEANING) != 0;
				}
			}
			pt_log("clean: %u pages cleaned ahead in %u batches (%u write calls, %u KB, %u ms of card time, the longest call %u ms); wasted: %u changed again, %u lost, %u not written; reclaims %u waited on a write, %u found every victim clean; gave way %u, frozen %u; locked %u ms",
			       (unsigned int)(c1.clean_cleaned -
					      c0.clean_cleaned),
			       (unsigned int)(c1.clean_batches -
					      c0.clean_batches),
			       (unsigned int)(c1.clean_cmds - c0.clean_cmds),
			       (unsigned int)(c1.clean_kb - c0.clean_kb),
			       (unsigned int)((c1.clean_ns - c0.clean_ns) /
					      1000000u),
			       (unsigned int)c1.clean_cmd_max_ms,
			       (unsigned int)(c1.clean_dirtied -
					      c0.clean_dirtied),
			       (unsigned int)(c1.clean_lost - c0.clean_lost),
			       (unsigned int)(c1.clean_failed -
					      c0.clean_failed),
			       (unsigned int)(c1.reclaim_waited -
					      c0.reclaim_waited),
			       (unsigned int)(c1.reclaim_clean -
					      c0.reclaim_clean),
			       (unsigned int)(c1.clean_yields -
					      c0.clean_yields),
			       (unsigned int)(c1.clean_frozen -
					      c0.clean_frozen),
			       (unsigned int)((c1.clean_lock_ns -
					       c0.clean_lock_ns) /
					      1000000u));
			check(c1.clean_cleaned > c0.clean_cleaned || had,
			      "clean: pages were cleaned ahead (%u)",
			      (unsigned int)(c1.clean_cleaned -
					     c0.clean_cleaned));
			check(c1.clean_dead == 0,
			      "clean: the cleaner did not give up (%u)",
			      (unsigned int)c1.clean_dead);
			check(marked == 0,
			      "clean: no page left marked as being cleaned once it stopped (%u)",
			      (unsigned int)marked);
			check(nbad() == bad0, "clean: no mismatch (%u)",
			      (unsigned int)(nbad() - bad0));
		}
		bad0 = nbad();
	}

	/* 5. the final pass, and the page table */
	set_phase("final");
	bad0 = nbad();
	uint32_t b_churn = verify_range(g_r0, g_r0 + g_churn, "main");
	uint32_t b_race = verify_range(g_r1, g_r1 + g_rounds, "main");
	uint32_t b_stress = verify_range(g_r2, g_r2 + g_pages, "main") +
			    verify_range(g_rz, g_rz + ZPAGES, "main") +
			    verify_range(g_rd, g_rd + DPAGES, "main");
	check(b_churn + b_stress == 0,
	      "final: every churn, stress and zeros page holds its last generation (%u and %u do not)",
	      (unsigned int)b_churn, (unsigned int)b_stress);
	check(b_race == 0,
	      "final: every race page holds its last generation (%u do not)",
	      (unsigned int)b_race);
	struct XiMmuAudit au;

	xi_mmu_audit(&au);
	log_audit("at the end", &au);
	check(audit_bad(&au) == 0,
	      "the page table: one PTE per page, each to its page's own frame");
	log_mmu("at the end");
	pt_log("pager-test: results before the straddle: %d passed, %d failed, %u mismatches",
	       g_passed, g_failed, (unsigned int)nbad());

	/* 6. Straddling accesses, last: an alignment fault ends the run. */
	if (do_straddle) {
		set_phase("straddle");
		fill_page(g_r3, TAG_FILL);
		straddle_one("into a page never touched", g_r3);
		fill_page(g_r3 + 3u, TAG_FILL);
		/* r3 + 3 out to the swap file; r3 + 2 never touched. */
		churn("main");
		fill_page(g_r3 + 2u, TAG_FILL);
		struct XiMmuPage pi;

		xi_mmu_page_info((g_r3 + 3u) * PAGE, &pi);
		if (pi.frame || !(pi.flags & XI_MMU_PF_SWAP))
			log_page(
				"straddle: not in the swap file alone, so not the swap case:",
				g_r3 + 3u);
		straddle_one("into a page in the swap file", g_r3 + 2u);
		log_mmu("after the straddle");
	}

	if (nbad())
		pt_log("pager-test: the first mismatch: %s, thread %s: page %05x expected gen %u, actual gen %u (word 0 %05x; word %u %08x, want %08x): %s",
		       g_first.phase, g_first.who, (unsigned int)g_first.page,
		       (unsigned int)g_first.want_gen,
		       (unsigned int)g_first.got_gen,
		       (unsigned int)g_first.got_page,
		       (unsigned int)g_first.word, (unsigned int)g_first.got,
		       (unsigned int)g_first.want, g_first.holds);
	pt_log("pager-test: done, %d passed, %d failed, %u mismatches: %s",
	       g_passed, g_failed, (unsigned int)nbad(),
	       g_failed ? "FAILED" : "ALL PASSED");
	/*
	 * Give back the range and the pool: the plat-test's last check wants
	 * every frame free. A probe still stuck keeps the straddle's pages.
	 */
	xi_mmu_decommit(BASE, ((g_probe_stuck ? g_r3 : g_end) - g_p0) * PAGE);
	free(g_gen);
	g_gen = NULL;
	if (held)
		xi_mmu_test_hold(0);
	*passed += g_passed;
	*failed += g_failed;
	return g_failed ? 1 : 0;
}
