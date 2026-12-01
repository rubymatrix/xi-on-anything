/*
 * platforms/wii/dat_direct.h and page_discard.h on the host:
 *  1. which paths are read sector-direct;
 *  2. a read cut into whole-sector reads through a host buffer: every span
 *     aligned and inside the file's last sector, the bytes copied out the
 *     file's, over random positions, sizes and buffer sizes;
 *  3. a freed block's whole pages: never a page with a header in it, merged
 *     blocks' new pages only;
 *  4. the game's heap (f_10028ac0's merge, a first-fit allocator splitting
 *     blocks) run at random with host64.c's hooks' arithmetic: every page
 *     given to the pager holds no live byte when it is given, and at the end
 *     every whole page inside a free block was given since it last held one;
 *  5. the pager's tables (frames, the kept file's slots: swap_slots.h) under
 *     touches, the clock's evictions and discards at random: a frame or a slot
 *     owned by one page at most, the free frames and the slots in use counted
 *     right, a discarded page with no frame, no copy and F_FREED alone; pinned
 *     and busy pages left alone; the marks of count and check keep everything.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clean_ahead.h"
#include "dat_direct.h"
#include "page_discard.h"
#include "region_map.h"
#include "swap_slots.h"

static int g_failed, g_passed;

static void check(int ok, const char *what)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (ok)
		++g_passed;
	else
		++g_failed;
}

static uint32_t g_rng = 12345u;
static uint32_t rnd(void)
{
	g_rng ^= g_rng << 13;
	g_rng ^= g_rng >> 17;
	g_rng ^= g_rng << 5;
	return g_rng;
}

/* 1. paths */
static void paths(void)
{
	check(dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/ROM/0/0.DAT"),
	      "a ROM DAT");
	check(dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/ROM3/12/34.dat"),
	      "a ROM3 dat, lower case");
	check(dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/VTABLE.DAT"),
	      "VTABLE.DAT");
	check(!dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/USER/1a2b/mcr.dat"),
	      "not a USER file");
	check(!dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/user/1a2b/es.dat"),
	      "not a user file (lower case)");
	check(dat_direct_path_ok("sd:/xi/FINAL FANTASY XI/USERS/x.dat"),
	      "a folder USERS is not USER");
	check(!dat_direct_path_ok("usb:/xi/ROM/0/0.DAT"), "not on the SD card");
	check(!dat_direct_path_ok("sd:/xi/ROM/0/0.DAX"), "not a .DAT");
	check(!dat_direct_path_ok("sd:/xi/ROM/0/DAT"), "no extension");
	check(!dat_direct_path_ok(NULL) && !dat_direct_path_ok("sd:/x"),
	      "NULL; a short name");
	check(dat_is_dat("a.DaT") && !dat_is_dat(".dat") &&
		      !dat_is_dat("x.dta") && !dat_is_dat(NULL),
	      "dat_is_dat");
	/*
	 * the DATs opened for writing: never read sector-direct from then on
	 * (case folded, either slash)
	 */
	static struct DatWritten w;

	memset(&w, 0, sizeof(w));
	check(!dat_written_has(
		      &w, dat_path_hash("sd:/xi/FINAL FANTASY XI/ROM/1/2.DAT")),
	      "nothing written: none taken");
	dat_written_add(&w,
			dat_path_hash("sd:/xi/final fantasy xi/rom/1/2.dat"));
	dat_written_add(&w,
			dat_path_hash("sd:/xi/final fantasy xi/rom/1/2.dat"));
	check(dat_written_has(
		      &w,
		      dat_path_hash("sd:/xi/FINAL FANTASY XI/ROM/1/2.DAT")) &&
		      dat_written_has(
			      &w,
			      dat_path_hash(
				      "sd:\\xi\\FINAL FANTASY XI\\ROM\\1\\2.DAT")) &&
		      w.n == 1u &&
		      !dat_written_has(
			      &w,
			      dat_path_hash(
				      "sd:/xi/FINAL FANTASY XI/ROM/1/3.DAT")),
	      "a DAT opened for writing is known in any case and either slash, once; its neighbour is not");
	char name[64];

	for (uint32_t i = 0; i < DAT_WRITTEN_MAX + 1u; ++i) {
		snprintf(name, sizeof(name), "sd:/w/%u.dat", (unsigned int)i);
		dat_written_add(&w, dat_path_hash(name));
	}
	check(w.full && dat_written_has(&w, dat_path_hash("sd:/any/other.dat")),
	      "past DAT_WRITTEN_MAX written: every DAT taken as written (libfat)");
}

/* FFXI_WII_DISCARD's value: an unknown one is off, and said so */
static void modes(void)
{
	int u;

	check(freed_mode_parse(NULL, &u) == FREED_MODE_OFF && !u &&
		      freed_mode_parse("", &u) == FREED_MODE_OFF && !u &&
		      freed_mode_parse("1", &u) == FREED_MODE_ON && !u,
	      "FFXI_WII_DISCARD unset or empty: off; 1: on");
	check(freed_mode_parse("0", &u) == FREED_MODE_OFF && !u &&
		      freed_mode_parse("count", &u) == FREED_MODE_COUNT && !u &&
		      freed_mode_parse("check", &u) == FREED_MODE_CHECK && !u,
	      "... 0 off, count, check");
	check(freed_mode_parse("off", &u) == FREED_MODE_OFF && u &&
		      freed_mode_parse("no", &u) == FREED_MODE_OFF && u &&
		      freed_mode_parse("false", &u) == FREED_MODE_OFF && u &&
		      freed_mode_parse("2", &u) == FREED_MODE_OFF && u,
	      "... anything else off, and flagged as not recognised");
}

/* 2. reads cut into whole sectors */
#define FILE_MAX (3u << 20)
static uint8_t *g_file;
static uint32_t g_size;

/*
 * the card's sectors: whole, aligned, inside the file's size rounded up
 * (wl_platform_fs_read_sectors' contract)
 */
static int sectors(uint64_t at, uint8_t *dst, uint32_t span, uint32_t bounce)
{
	uint64_t limit = ((uint64_t)g_size + 511u) & ~(uint64_t)511u;

	if ((at & 511u) || (span & 511u) || !span || span > bounce ||
	    at + span > limit)
		return 0;
	for (uint32_t k = 0; k < span; ++k)
		dst[k] = at + k < g_size ? g_file[at + k] : 0xEEu;
	return 1;
}

static void chunks(void)
{
	g_file = (uint8_t *)malloc(FILE_MAX);
	uint8_t *out = (uint8_t *)malloc(FILE_MAX);
	uint8_t *bounce = (uint8_t *)malloc(2u << 20);

	for (uint32_t k = 0; k < FILE_MAX; ++k)
		g_file[k] = (uint8_t)(k * 2654435761u >> 13);
	static const uint32_t bounces[] = { 1024u, 4096u, 65536u, 256u << 10,
					    1u << 20 };
	uint32_t bad = 0, steps_bad = 0, reads = 0;

	for (uint32_t i = 0; i < 4000u; ++i) {
		g_size = 1u + rnd() % FILE_MAX;
		uint32_t b = bounces[rnd() % 5u];
		uint32_t pos = rnd() % g_size,
			 left = 1u + rnd() % (g_size - pos);
		if (i % 7u == 0)
			pos = rnd() % g_size / 512u * 512u,
			left = g_size - pos; /* (to the end, from a sector) */
		uint32_t done = 0, steps = 0;

		while (done < left) {
			struct DatChunk c =
				dat_chunk(pos + done, left - done, b);
			if (c.skip >= 512u || !c.take ||
			    c.take > c.span - c.skip ||
			    c.at + c.skip != pos + done ||
			    !sectors(c.at, bounce, c.span, b)) {
				++bad;
				break;
			}
			memcpy(out + done, bounce + c.skip, c.take);
			done += c.take;
			++steps;
		}
		if (done == left && memcmp(out, g_file + pos, left))
			++bad;
		/*
		 * at most a step a buffer's worth less a sector, and one more
		 */
		if (steps > left / (b - 511u) + 2u)
			++steps_bad;
		++reads;
	}
	char what[160];

	snprintf(
		what, sizeof(what),
		"%u reads cut into whole sectors through buffers of 1 KB to 1 MB: spans aligned, inside the file's last sector, the bytes the file's (%u bad)",
		reads, bad);
	check(bad == 0, what);
	check(steps_bad == 0, "each read in as few steps as its buffer allows");
	g_size = 1000u;
	struct DatChunk c = dat_chunk(0, 1000u, 256u << 10);

	check(c.at == 0 && c.span == 1024u && c.skip == 0 && c.take == 1000u,
	      "a 1000-byte file: one span of two sectors");
	g_size = 300000u;
	c = dat_chunk(299990u, 10u, 256u << 10);
	check(c.at == 299520u && c.span == 512u && c.skip == 470u &&
		      c.take == 10u,
	      "its last ten bytes: its last sector");
	c = dat_chunk(100u, 299900u, 256u << 10);
	check(c.at == 0 && c.span == 256u << 10 &&
		      c.take == (256u << 10) - 100u,
	      "a long read: a whole buffer first");
	free(out);
	free(bounce);
	free(g_file);
}

/* 3. a freed block's pages */
static void test_pages(void)
{
	uint32_t f = 0, n;

	n = freed_pages(0x10000020u, 0x10000800u, 0x20000000u, &f);
	check(n == 0, "a block smaller than a page: none");
	n = freed_pages(0x10000020u, 0x10003000u, 0x20000000u, &f);
	check(n == 2 && f == 0x10001u,
	      "a block from a page's start: its header's page kept, two whole pages");
	n = freed_pages(0x10000ff0u + 0x20u, 0x10003010u, 0x20000000u, &f);
	check(n == 1 && f == 0x10002u,
	      "a header straddling into a page: that page kept, and the next header's");
	n = freed_pages(0x1fffe020u, 0x20001000u, 0x20000000u, &f);
	check(n == 0, "past the window: none");
	n = freed_pages(0x10004000u, 0x10004000u, 0x20000000u, &f);
	check(n == 0, "an empty block: none");
	n = freed_pages(0x10004000u, 0x10002000u, 0x20000000u, &f);
	check(n == 0, "an end before the start: none");
	/*
	 * a small block freed next to a large free one: only the pages that
	 * meet it
	 */
	n = freed_new_pages(0x10000020u, 0x10100000u, 0x10080100u, 0x10080300u,
			    0x20000000u, &f);
	check(n == 1 && f == 0x10080u,
	      "merged into a large free block: the page it was in alone");
	n = freed_new_pages(0x10000020u, 0x10100000u, 0x10080f00u, 0x10081100u,
			    0x20000000u, &f);
	check(n == 2 && f == 0x10080u, "... the two pages it straddled");
	n = freed_new_pages(0x10000020u, 0x10001800u, 0x10000000u, 0x10001800u,
			    0x20000000u, &f);
	check(n == 0, "merged, but no whole page inside: none");
	n = freed_new_pages(0x10080000u + 0x20u, 0x10100000u, 0x10080000u,
			    0x10100020u, 0x20000000u, &f);
	check(n == 0x7fu && f == 0x10081u,
	      "a block and the next block's header: its whole pages up to the next live header");
}

/* 4. the game's heap */
/*
 * f_10028ac0's blocks: a header of 0x20 bytes at the block's address ([+4] in
 * use, [+8] next, [+0xc] prev), the free blocks merged with free neighbours;
 * here the headers are kept in a map by address (16-byte granules) and the
 * heap's bytes are "live" where a header or an allocated block's payload is.
 */
#define HB 0x10000000u
#define HBYTES (4u << 20)
#define GRAN 16u
struct Hdr {
	uint32_t used, next, prev;
	int is;
};
static struct Hdr *g_h; /* [(addr - HB) / GRAN] */
static uint8_t *
	g_given; /* [page]: given to the pager since it last held a live byte */
static uint32_t g_unsafe, g_given_pages, g_refused;
static uint32_t *
	/*
	 * (the visitor test's heap bytes, one dword each: NULL when not
	 * modelled)
	 */
	g_mem;

static struct Hdr *hdr(uint32_t a)
{
	return &g_h[(a - HB) / GRAN];
}
static uint32_t pg(uint32_t a)
{
	return (a - HB) / FREED_PAGE;
}

/* a live byte range written: its pages are no longer "given" */
static void touch(uint32_t a, uint32_t end)
{
	for (uint32_t p = pg(a); p <= pg(end - 1u); ++p)
		g_given[p] = 0;
}

static void hdr_write(uint32_t a)
{
	hdr(a)->is = 1;
	touch(a, a + FREED_HEADER);
}

/*
 * whether page p holds a live byte now: a header, or an allocated block's
 * payload
 */
static int page_live(uint32_t p)
{
	uint32_t lo = HB + p * FREED_PAGE, hi = lo + FREED_PAGE;

	for (uint32_t b = HB; b && b < HB + HBYTES;) {
		struct Hdr *h = hdr(b);
		uint32_t end = h->next ? h->next : HB + HBYTES;

		if (b < hi && b + FREED_HEADER > lo)
			return 1;
		if (h->used && b + FREED_HEADER < hi && end > lo)
			return 1;
		if (!h->next)
			break;
		b = h->next;
	}
	return 0;
}

/*
 * the pager's side: host64.c's heap_freed with the merged block and what was
 * given
 */
static void pager_freed(uint32_t m, uint32_t b, uint32_t gave_end)
{
	uint32_t f, n = freed_new_pages(m + FREED_HEADER, hdr(m)->next, b,
					gave_end, 0x20000000u, &f);
	for (uint32_t p = f; p < f + n; ++p) {
		uint32_t pg = p - HB / FREED_PAGE;

		if (page_live(pg))
			++g_unsafe;
		g_given[pg] = 1;
		++g_given_pages;
		/* the discard: the page reads zeros from now on */
		if (g_mem)
			memset(&g_mem[pg * (FREED_PAGE / 4u)], 0, FREED_PAGE);
	}
}

/* f_10028ac0, with host64.c's hooks at its entry and its return */
static void heap_free(uint32_t b)
{
	struct Hdr *h = hdr(b);

	if (!h->used)
		/* (heap_free notes nothing; the ret's hook sees no block) */
		return;
	uint32_t next = h->next;
	uint32_t gave_end = freed_gave_end(
		next, next ? hdr(next)->used :
			     1u); /* (heap_free: page_discard.h's, shared) */
	uint32_t m = b;

	h->used = 0;
	if (h->prev && !hdr(h->prev)->used) {
		struct Hdr *p = hdr(h->prev);

		p->next = h->next;
		if (h->next)
			hdr(h->next)->prev = h->prev;
		h->is = 0;
		m = h->prev;
	}
	struct Hdr *mh = hdr(m);

	if (mh->next && !hdr(mh->next)->used) {
		uint32_t nx = mh->next;

		mh->next = hdr(nx)->next;
		if (mh->next)
			hdr(mh->next)->prev = m;
		hdr(nx)->is = 0;
	}
	if (freed_merged_ok(m, hdr(m)->used,
			    hdr(m)->next ? hdr(m)->next : HB + HBYTES, b))
		pager_freed(m, b, gave_end); /* (heap_freed) */
	else
		++g_refused;
}

/*
 * first fit; a block split when the rest holds a header and 0x20 more; the
 * payload written whole
 */
static uint32_t heap_alloc(uint32_t size)
{
	size = (size + 15u) & ~15u;
	for (uint32_t b = HB; b;) {
		struct Hdr *h = hdr(b);
		uint32_t end = h->next ? h->next : HB + HBYTES;

		if (!h->used && end - b - FREED_HEADER >= size) {
			uint32_t rest = b + FREED_HEADER + size;

			if (end - rest >= 2u * FREED_HEADER) {
				hdr_write(rest);
				struct Hdr *r = hdr(rest);

				r->used = 1;
				r->next = h->next;
				r->prev = b;
				if (h->next)
					hdr(h->next)->prev = rest;
				h->next = rest;
				h->used = 1;
				touch(b, b + FREED_HEADER);
				/*
				 * (f_10028ba0: the rest freed through
				 * f_10028aa0)
				 */
				heap_free(rest);
			}
			h = hdr(b);
			h->used = 1;
			touch(b, h->next ? h->next : HB + HBYTES);
			return b;
		}
		b = h->next;
	}
	return 0;
}

/*
 * a fresh heap: one free block, and the heap's end: a block in use that is
 * never freed (the game's heaps end so: f_10028ac0 reads the next block's
 * header unconditionally)
 */
static void heap_init(void)
{
	memset(g_h, 0, (HBYTES / GRAN) * sizeof(*g_h));
	memset(g_given, 1,
	       HBYTES / FREED_PAGE); /* (never touched: nothing live to give) */
	g_unsafe = g_given_pages = g_refused = 0;
	uint32_t sent = HB + HBYTES - FREED_HEADER;

	hdr(HB)->is = 1, hdr(HB)->used = 0, hdr(HB)->next = sent,
	hdr(HB)->prev = 0;
	hdr(sent)->is = 1, hdr(sent)->used = 1, hdr(sent)->next = 0,
	hdr(sent)->prev = HB;
	touch(HB, HB + FREED_HEADER);
	touch(sent, sent + FREED_HEADER);
}

/*
 * completeness: every whole page inside a free block was given since it last
 * held a live byte (*inside: how many)
 */
static uint32_t heap_missing(uint32_t *inside)
{
	uint32_t missing = 0;
	*inside = 0;
	for (uint32_t b = HB; b;) {
		struct Hdr *h = hdr(b);
		uint32_t end = h->next ? h->next : HB + HBYTES, f = 0, n;

		n = h->used ?
			    0 :
			    freed_pages(b + FREED_HEADER, end, 0x20000000u, &f);
		for (uint32_t p = f; n && p < f + n; ++p) {
			++*inside;
			missing += !g_given[p - HB / FREED_PAGE];
		}
		b = h->next;
	}
	return missing;
}

/*
 * The cases the random heap seldom makes, by hand: the next block's header on a
 * page boundary, merged (its page is given only by the free that merges it:
 * freed_gave_end's + 0x20), and the return's check of the merged block.
 */
static void heap_cases(void)
{
	char what[200];

	heap_init();
	/* (a block whose rest's header sits at HB + 0x2000, the rest free) */
	uint32_t a = heap_alloc(0x2000u - FREED_HEADER);

	check(a == HB && hdr(HB + 0x2000u)->is && !hdr(HB + 0x2000u)->used,
	      "the heap by hand: the next header on a page");
	uint32_t inside, missing0 = heap_missing(&inside);

	heap_free(a);
	uint32_t missing = heap_missing(&inside);

	snprintf(
		what, sizeof(what),
		"... freed and merged: the page that held the next header given (%u of %u pages not; %u before the free), none unsafe (%u)",
		missing, inside, missing0, g_unsafe);
	check(missing == 0 && inside > 0 && g_unsafe == 0 && g_given[2], what);
	check(freed_gave_end(HB + 0x2000u, 0) == HB + 0x2020u &&
		      freed_gave_end(HB + 0x2000u, 1) == HB + 0x2000u &&
		      freed_gave_end(0, 0) == 0,
	      "freed_gave_end: the next header's bytes when it merges, none at the heap's end");
	/*
	 * heap_freed's check: the merged block taken again by another thread
	 * between the merge and the ret (safepoints), a merged block that does
	 * not hold the one freed, a block after it, none
	 */
	check(freed_merged_ok(HB, 0, HB + 0x3000u, HB) &&
		      freed_merged_ok(HB, 0, HB + 0x3000u, HB + 0x1000u),
	      "freed_merged_ok: the free block holding the one freed");
	check(!freed_merged_ok(HB, 1, HB + 0x3000u, HB + 0x1000u),
	      "... not once in use again (taken in the safepoint)");
	check(!freed_merged_ok(HB, 0, HB + 0x1000u, HB + 0x1000u) &&
		      !freed_merged_ok(HB + 0x1000u, 0, HB + 0x3000u, HB) &&
		      !freed_merged_ok(0, 0, HB + 0x3000u, HB) &&
		      !freed_merged_ok(HB, 0, HB + 0x3000u, 0),
	      "... not one ending at the block, after it, or none");
	/*
	 * the model's free with the block taken again before the ret: nothing
	 * given
	 */
	heap_init();
	uint32_t x = heap_alloc(0x8000u), y = heap_alloc(0x100u);
	(void)y;
	uint32_t given = g_given_pages;

	hdr(x)->used =
		0; /* (freed by hand as f_10028ac0 would: no neighbour free) */
	hdr(x)->used = 1; /* (and taken by another thread in the safepoint) */
	if (freed_merged_ok(x, hdr(x)->used, hdr(x)->next, x))
		pager_freed(x, x, hdr(x)->next);
	check(g_given_pages == given,
	      "... a block in use again at the ret: no page given");
}

static void test_heap(void)
{
	g_h = (struct Hdr *)calloc(HBYTES / GRAN, sizeof(*g_h));
	g_given = (uint8_t *)malloc(HBYTES / FREED_PAGE);
	heap_cases();
	heap_init();
	uint32_t live[256], nlive = 0;

	for (uint32_t i = 0; i < 40000u; ++i) {
		if (nlive < 256u && (rnd() % 100u < 55u || nlive == 0)) {
			uint32_t r = rnd() % 100u;
			uint32_t size =
				r < 70 ? 16u + rnd() % 2000u :
				r < 95 ? 4096u + rnd() % 60000u :
					 (256u << 10) + rnd() % (600u << 10);
			uint32_t b = heap_alloc(size);

			if (b)
				live[nlive++] = b;
		} else {
			uint32_t k = rnd() % nlive;

			heap_free(live[k]);
			live[k] = live[--nlive];
		}
	}
	uint32_t inside, missing = heap_missing(&inside);
	char what[200];

	snprintf(
		what, sizeof(what),
		"the heap at random: %u pages given to the pager, none with a live byte (%u did)",
		g_given_pages, g_unsafe);
	check(g_refused == 0,
	      "... every free's merged block passed heap_freed's check (one thread: none taken between)");
	check(g_unsafe == 0, what);
	snprintf(
		what, sizeof(what),
		"... and every whole page inside a free block at the end given since its last live byte (%u of %u not)",
		missing, inside);
	check(missing == 0 && inside > 0, what);
	free(g_h);
	free(g_given);
}

/* 5. the pager's tables */
#define PAGES 256u
#define FRAMES 32u
#define GROUPS 32u
static uint8_t g_fl[PAGES], g_committed[PAGES];
static uint16_t g_frame_of[PAGES], g_free[FRAMES];
static uint32_t g_page_of[FRAMES], g_slot[PAGES],
	g_slot_page[GROUPS * SWAP_GROUP], g_nfree, g_hand;
static uint8_t g_live[GROUPS];
static uint32_t g_bits[GROUPS * SWAP_GROUP / 32u];
static struct SwapSlots g_slots;
static uint8_t
	/* the model's page bytes: 0 zeros, else a generation */
	g_content[PAGES];
static uint8_t g_copy[GROUPS * SWAP_GROUP];
static uint8_t g_frame_content[FRAMES];

static void slot_give(uint32_t s)
{
	g_slot_page[s] = 0;
	swap_slot_free(&g_slots, s);
}

static void evict_one(void)
{
	for (;;) {
		uint32_t f = g_hand;

		g_hand = (g_hand + 1u) % FRAMES;
		uint32_t pp = g_page_of[f];

		if (!pp || (g_fl[pp - 1u] & (FREED_F_PIN | FREED_F_BUSY)))
			continue;
		uint32_t p = pp - 1u;

		if (g_fl[p] & FREED_F_DIRTY) {
			uint32_t s = swap_slots_take_one(&g_slots);

			if (g_slot[p])
				slot_give(g_slot[p] - 1u);
			swap_slot_use(&g_slots, s);
			g_slot[p] = s + 1u, g_slot_page[s] = p + 1u,
			g_copy[s] = g_frame_content[f];
			g_fl[p] |= FREED_F_SWAP;
		}
		g_fl[p] &= (uint8_t)~(FREED_F_DIRTY | FREED_F_AHEAD);
		g_frame_of[p] = 0;
		g_page_of[f] = 0;
		g_free[g_nfree++] = (uint16_t)f;
		return;
	}
}

/*
 * a touch: the page gets a frame (its copy read back, or zeros), F_FREED
 * cleared; a write changes it
 */
static void touch_page(uint32_t p, int write, uint8_t gen)
{
	g_fl[p] &= (uint8_t)~FREED_F_FREED;
	if (!g_frame_of[p]) {
		if (!g_nfree)
			evict_one();
		uint32_t f = g_free[--g_nfree];

		g_frame_of[p] = (uint16_t)(f + 1u);
		g_page_of[f] = p + 1u;
		g_frame_content[f] =
			(g_fl[p] & FREED_F_SWAP) ? g_copy[g_slot[p] - 1u] : 0u;
	}
	uint32_t f = g_frame_of[p] - 1u;

	if (write)
		g_frame_content[f] = gen, g_fl[p] |= FREED_F_DIRTY,
		g_content[p] = gen;
}

static int tables_ok(void)
{
	uint32_t owned = 0, slots = 0;

	for (uint32_t p = 0; p < PAGES; ++p) {
		if (g_frame_of[p]) {
			++owned;
			if (g_page_of[g_frame_of[p] - 1u] != p + 1u)
				return 0;
		}
		if (g_slot[p]) {
			++slots;
			uint32_t s = g_slot[p] - 1u;

			if (g_slot_page[s] != p + 1u ||
			    !swap_slot_used(&g_slots, s))
				return 0;
		}
		if ((g_fl[p] & FREED_F_SWAP) && !g_slot[p])
			return 0;
		/*
		 * a page holds what was last written to it, or zeros after a
		 * discard
		 */
		uint8_t now =
			g_frame_of[p] ? g_frame_content[g_frame_of[p] - 1u] :
			(g_fl[p] & FREED_F_SWAP) ? g_copy[g_slot[p] - 1u] :
						   0u;
		if (now != g_content[p])
			return 0;
	}
	return owned + g_nfree == FRAMES && slots == g_slots.used;
}

static void pager(void)
{
	struct FreedTables t = { g_fl,	 g_frame_of, g_page_of,
				 g_slot, g_free,     &g_nfree };
	swap_slots_init(&g_slots, GROUPS, g_live, g_bits);
	for (uint32_t f = 0; f < FRAMES; ++f)
		g_free[g_nfree++] = (uint16_t)(FRAMES - 1u - f);
	for (uint32_t p = 0; p < PAGES; ++p)
		g_committed[p] = p != 200u;
	/* the cases one by one */
	touch_page(10, 1, 5); /* a frame, changed */
	/* changed */
	touch_page(11, 1, 6);
	touch_page(11, 0, 0);
	uint32_t s0 = g_slots.used;

	for (uint32_t p = 20; p < 20u + FRAMES + 4u;
	     ++p) /* through the swap file: 10 and 11 go out */
		touch_page(p, 1, (uint8_t)p);
	check(!g_frame_of[10] && g_slot[10] && g_slots.used > s0,
	      "the model: a changed page out in the swap file");
	g_fl[12] |= FREED_F_PIN;
	touch_page(12, 1, 9);
	g_fl[13] |= FREED_F_BUSY;
	uint32_t slot = 0, nfree = g_nfree, used = g_slots.used;
	uint32_t r10 = freed_page(&t, 10, 1, 1, &slot);

	if (slot)
		slot_give(slot - 1u);
	g_content[10] = 0;
	check((r10 & FREED_DONE) && (r10 & FREED_HAD_SLOT) &&
		      !(r10 & FREED_HAD_FRAME) && g_fl[10] == FREED_F_FREED &&
		      !g_slot[10] && g_slots.used == used - 1u &&
		      g_nfree == nfree,
	      "discard of a page in the swap file: its slot freed, F_FREED alone");
	uint32_t p_framed =
		20u + FRAMES +
		3u; /* (the last page touched: in a frame, changed) */
	/* cleaner is outside the slow lock, writing its reserved slot */
	g_fl[p_framed] |= CLEAN_F_CLEANING;
	uint32_t rf = freed_page(&t, p_framed, 1, 1, &slot);

	if (slot)
		slot_give(slot - 1u);
	g_content[p_framed] = 0;
	check((rf & FREED_HAD_FRAME) && (rf & FREED_WAS_DIRTY) &&
		      !g_frame_of[p_framed] && g_nfree == nfree + 1u &&
		      g_fl[p_framed] == FREED_F_FREED,
	      "discard of a changed page in a frame: the frame back on the stack");
	check(clean_verdict(g_fl[p_framed], 1, 0, 0, 1) == CLEAN_LOST,
	      "cleaner commit loses the discarded snapshot even if reuse got the very same frame");
	uint32_t rp = freed_page(&t, 12, 1, 1, &slot),
		 rb = freed_page(&t, 13, 1, 1, &slot),
		 ru = freed_page(&t, 200, 0, 1, &slot);
	check(rp == FREED_SKIP_PIN && g_frame_of[12] && rb == FREED_SKIP_BUSY &&
		      ru == FREED_SKIP_UNCOMMITTED,
	      "pinned, busy and uncommitted pages left alone");
	g_fl[12] &= (uint8_t)~FREED_F_PIN;
	g_fl[13] &= (uint8_t)~FREED_F_BUSY;
	/* the mark (count, check): everything kept */
	uint32_t pm = 20u + FRAMES + 2u, fm = g_frame_of[pm];

	g_fl[pm] = (g_fl[pm] & ~CLEAN_F_DIRTY) |
		   CLEAN_F_CLEANING; /* after clean_snapshot */
	uint8_t before = g_fl[pm];
	uint32_t rm = freed_page(&t, pm, 1, 0, &slot),
		 rm2 = freed_page(&t, pm, 1, 0, &slot);
	check((rm & FREED_DONE) && !(rm & FREED_AGAIN) && (rm2 & FREED_AGAIN) &&
		      g_frame_of[pm] == fm &&
		      g_fl[pm] == (before | FREED_F_FREED) && !slot,
	      "the mark (count, check): frame, copy and flags kept, F_FREED added; a second one says so");
	check(clean_verdict(g_fl[pm], 1, 0, 0, 1) == CLEAN_CLEAN &&
		      clean_verdict(g_fl[pm] | CLEAN_F_DIRTY, 1, 0, 0, 1) ==
			      CLEAN_REDIRTIED,
	      "mark retains the pending snapshot; a C bit harvested on the PTE drop still rejects its bytes");
	g_fl[pm] =
		(g_fl[pm] & ~CLEAN_F_CLEANING) |
		CLEAN_F_DIRTY; /* failed write: restore dirty for the model */
	check(tables_ok(), "the tables after the cases");
	touch_page(10, 0, 0);
	check(g_frame_of[10] && g_frame_content[g_frame_of[10] - 1u] == 0 &&
		      !(g_fl[10] & FREED_F_FREED),
	      "a discarded page touched again: a zero page, F_FREED gone");
	/* at random */
	uint32_t bad = 0, discards = 0, marks = 0;

	for (uint32_t i = 0; i < 200000u && !bad; ++i) {
		uint32_t r = rnd() % 100u, p = rnd() % PAGES;

		if (!g_committed[p])
			continue;
		if (r < 70u)
			touch_page(p, (int)(rnd() & 1u),
				   (uint8_t)(1u + rnd() % 255u));
		else if (r < 95u) {
			uint32_t n = 1u + rnd() % 24u;

			for (uint32_t q = p; q < p + n && q < PAGES; ++q) {
				int discard = (rnd() & 3u) != 0u;
				uint8_t fl0 = g_fl[q];
				uint16_t fr0 = g_frame_of[q];
				uint32_t sl0 = g_slot[q];
				uint32_t s = 0,
					 rr = freed_page(&t, q, g_committed[q],
							 discard, &s);
				if (s)
					slot_give(s - 1u);
				/*
				 * The oracle is the mode asked for, not the
				 * state after. Left alone, nothing changed; a
				 * discard reads zeros from now on.
				 */
				if (!(rr & FREED_DONE)) {
					bad += g_fl[q] != fl0 ||
					       g_frame_of[q] != fr0 ||
					       g_slot[q] != sl0 || s;
				} else if (discard) {
					bad += g_fl[q] != FREED_F_FREED ||
					       g_frame_of[q] || g_slot[q] ||
					       s != sl0;
					g_content[q] = 0;
					++discards;
				} else {
					uint8_t marked = fl0 | FREED_F_FREED;

					bad += g_fl[q] != marked ||
					       g_frame_of[q] != fr0 ||
					       g_slot[q] != sl0 || s;
					++marks;
				}
			}
			/*
			 * (16 pages at most pinned: the clock always finds a
			 * frame)
			 */
		} else if (p % 16u == 0)
			g_fl[p] ^= FREED_F_PIN;
		if (bad || !tables_ok())
			bad = i + 1u;
	}
	char what[200];

	snprintf(
		what, sizeof(what),
		"touches, evictions, %u discards and %u marks at random: each as its mode says, frames and slots owned once, counted right, every page its last bytes or zeros (first bad step %u)",
		discards, marks, bad);
	check(!bad, what);
}

/*
 * 4b. The zone-change visitor (host64.c's mcb_visit hook). f_10028bf0 calls
 * through the first dword of each in-use block's payload (+0x20): [[blk + 0x20]
 * + 4]. A block carved out of a discarded range before any object is written
 * there reads 0. The hook sets edx to Mcb's vtable (slot 1 `ret 4`) when it is
 * 0. The model: the heap above with its bytes (g_mem, every dword a stale
 * vtable at first), the discard zeroing the pages given; blocks allocated, some
 * with an object written (a vtable at +0x20), others not (a field read before
 * it is written); the visit at random moments. With the hook no call goes
 * through 0; without it (the mutation) some do, so the test would fail on the
 * unhooked visitor.
 */
#define VT_OBJ 0x10328100u /* an object's vtable (.rdata) */
#define VT_NOP 0x1032b67cu /* Mcb's: slot 1 is ret 4 (wii.json mcb_nop_vt) */
static void test_visitor(void)
{
	uint32_t words = HBYTES / 4u;

	g_h = calloc(HBYTES / GRAN, sizeof(*g_h));
	g_given = malloc(HBYTES / FREED_PAGE);
	g_mem = malloc((size_t)words * 4u);
	uint32_t *live_blocks = malloc(8192u * sizeof(*live_blocks));

	if (!g_h || !g_given || !g_mem || !live_blocks) {
		check(0, "visitor: memory");
		return;
	}
	uint32_t visits = 0, calls_through_zero_hooked = 0, zero_plain = 0,
		 crashes_plain = 0, zero_blocks_seen = 0;
	for (uint32_t round = 0; round < 6u; ++round) {
		heap_init();
		for (uint32_t i = 0; i < words; ++i)
			g_mem[i] = VT_OBJ; /* (stale objects everywhere) */
		uint32_t nlive = 0;

		for (uint32_t step = 0; step < 30000u; ++step) {
			uint32_t r = rnd() % 100u;

			if (r < 50u && nlive < 8000u) {
				uint32_t size =
					(rnd() % 8u == 0) ?
						0x1000u + rnd() % 0x30000u :
						16u + rnd() % 0x1800u;
				uint32_t b = heap_alloc(size);

				if (!b)
					continue;
				live_blocks[nlive++] = b;
				if (rnd() %
				    /* (the object written: its vtable first) */
				    3u)
					g_mem[(b + FREED_HEADER - HB) / 4u] =
						VT_OBJ;
				/*
				 * (else a field read before written: whatever
				 * the bytes are, stale or zero)
				 */
			} else if (r < 90u && nlive) {
				uint32_t k = rnd() % nlive, b = live_blocks[k];

				live_blocks[k] = live_blocks[--nlive];
				heap_free(b);
			} else {
				/*
				 * the visit: every in-use block but the heap's
				 * sentinel, in address order, as f_10028a00
				 */
				for (uint32_t b = HB; b && hdr(b)->next;
				     b = hdr(b)->next) {
					if (!hdr(b)->used)
						continue;
					uint32_t edx =
						g_mem[(b + FREED_HEADER - HB) /
						      4u];
					++visits;
					zero_blocks_seen += edx == 0;
					uint32_t hooked =
						edx == 0 ? VT_NOP :
							   edx; /* (the hook) */
					calls_through_zero_hooked += hooked ==
								     0;
					zero_plain += edx == 0;
					/* (no hook: a call through 0) */
					crashes_plain += edx == 0;
				}
			}
		}
	}
	char what[240];

	snprintf(
		what, sizeof(what),
		"the visitor: %u visits, %u blocks with first dword 0 (carved out of discarded ranges): with the hook %u calls through 0",
		visits, zero_blocks_seen, calls_through_zero_hooked);
	check(visits > 1000u && zero_blocks_seen > 0u &&
		      calls_through_zero_hooked == 0u,
	      what);
	check(crashes_plain == zero_plain && crashes_plain > 0u,
	      "the mutation: without the hook those visits call through 0 (the test sees it)");
	check(g_unsafe == 0,
	      "the visitor's heap: no page given while it held a live byte");
	free(g_h);
	free(g_given);
	free(g_mem);
	free(live_blocks);
	g_h = NULL;
	g_given = NULL;
	g_mem = NULL;
}

/* 4c. the pager's regions (region_map.h) */
static uint8_t fake_gwkind(uint32_t ea)
{
	return ea >= 0x30000000u && ea < 0x30100000u ? XI_GWKIND_LARGE :
	       ea >= 0x30100000u && ea < 0x30200000u ? XI_GWKIND_SMALL :
						       XI_GWKIND_OTHER;
}
static void test_regions(void)
{
	struct XiRegionMap m = {
		{ { 0x10001000u, 0x10327000u, XI_REG_TEXT },
		  { 0x10327000u, 0x109CA000u, XI_REG_DATA },
		  { 0x109CA000u, 0x10BF0000u, XI_REG_POL1 },
		  { 0x04000000u, 0x05400000u, XI_REG_HEAP_DATA },
		  { 0x05400000u, 0x05800000u, XI_REG_HEAP_ELEM } },
		5u,
		fake_gwkind
	};
	check(region_of(&m, 0x10001000u) == XI_REG_TEXT &&
		      region_of(&m, 0x10326FFFu) == XI_REG_TEXT,
	      ".text's first and last byte");
	check(region_of(&m, 0x10327000u) == XI_REG_DATA &&
		      region_of(&m, 0x109C9FFFu) == XI_REG_DATA,
	      ".rdata/.data: the edge is the next one's");
	check(region_of(&m, 0x109CA000u) == XI_REG_POL1 &&
		      region_of(&m, 0x10BEFFFFu) == XI_REG_POL1 &&
		      region_of(&m, 0x10BF0000u) == XI_REG_OTHER,
	      "POL1's span, and its end exclusive");
	check(region_of(&m, 0x10000FFFu) == XI_REG_OTHER, "below .text: other");
	check(region_of(&m, 0x04000000u) == XI_REG_HEAP_DATA &&
		      region_of(&m, 0x053FFFFFu) == XI_REG_HEAP_DATA &&
		      region_of(&m, 0x05400000u) == XI_REG_HEAP_ELEM &&
		      region_of(&m, 0x057FFFFFu) == XI_REG_HEAP_ELEM &&
		      region_of(&m, 0x05800000u) == XI_REG_OTHER,
	      "the heaps' spans: [lo, hi)");
	check(region_of(&m, 0x30000000u) == XI_REG_GH_LARGE &&
		      region_of(&m, 0x300FFFFFu) == XI_REG_GH_LARGE &&
		      region_of(&m, 0x30100000u) == XI_REG_GH_SMALL &&
		      region_of(&m, 0x302FFFFFu) == XI_REG_OTHER,
	      "what the ranges do not name: the host heap's kind");
	check(region_of(&m, 0x04100000u) == XI_REG_HEAP_DATA,
	      "a range wins over the host heap's answer");
	m.gwkind = NULL;
	check(region_of(&m, 0x30000000u) == XI_REG_OTHER,
	      "no host heap: other");
	uint32_t a[XI_REG_N][XI_REGC_N] = { { 0 } },
		 b[XI_REG_N][XI_REGC_N] = { { 0 } };
	char out[400];

	check(region_beat(out, sizeof(out), b, a) == 0 && !out[0],
	      "no change: no text");
	b[XI_REG_HEAP_DATA][XI_REGC_SLOW] = 12,
	b[XI_REG_HEAP_DATA][XI_REGC_READ] = 5,
	b[XI_REG_HEAP_DATA][XI_REGC_WRITTEN] = 40;
	b[XI_REG_HEAP_DATA][XI_REGC_FREED_OUT] = 7;
	b[XI_REG_GH_LARGE][XI_REGC_SLOW] = 3;
	size_t n = region_beat(out, sizeof(out), b, a);

	check(n == strlen(out) &&
		      !strcmp(out,
			      "; regions (slow/read/written): dataheap 12/5/40 freed 0 in 7 out, gh-large 3/0/0"),
	      "the text: changed regions only, freed counts when any");
	a[XI_REG_HEAP_DATA][XI_REGC_SLOW] = 12;
	a[XI_REG_GH_LARGE][XI_REGC_SLOW] = 3;
	n = region_beat(out, sizeof(out), b, a);
	check(strstr(out, "dataheap 0/5/40") && !strstr(out, "gh-large"),
	      "differences against the last beat");
	b[XI_REG_HEAP_DATA][XI_REGC_FIRST_LOAD] = 9;
	b[XI_REG_HEAP_DATA][XI_REGC_STALE] = 5;
	a[XI_REG_HEAP_DATA][XI_REGC_FIRST_LOAD] = 4;
	a[XI_REG_HEAP_DATA][XI_REGC_STALE] = 2;
	b[XI_REG_GH_SMALL][XI_REGC_FIRST_LOAD] = 2;
	region_beat(out, sizeof(out), b, a);
	check(!strcmp(out,
		      "; regions (slow/read/written): dataheap 0/5/40 freed 0 in 7 out check 5 loads 3 stale, gh-small 0/0/0 check 2 loads 0 stale"),
	      "first-load checks stay with their own heap and interval");
	n = region_beat(out, 20, b, a);
	check(n < 20 && strlen(out) == n, "a short buffer: cut, ended");
}

int main(void)
{
	paths();
	modes();
	chunks();
	test_pages();
	test_heap();
	test_visitor();
	test_regions();
	pager();
	printf("datfree-test: %d passed, %d failed\n", g_passed, g_failed);
	return g_failed ? 1 : 0;
}
